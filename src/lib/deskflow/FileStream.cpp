/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Deskflow Contributors
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "deskflow/FileStream.h"

#include <QDir>
#include <QFileInfo>
#include <QStorageInfo>
#include <QtEndian>

#include <algorithm>
#include <filesystem>
#include <utility>

#ifdef Q_OS_WIN
#include <QtCore/qt_windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {
// H + entry count (u32) + total size (i64)
// D/F + parent index (u32, 0 = root) + size (i64) + UTF-8 basename
// B + raw file bytes, repeated until the declared length is reached
// Z + SHA-256 of all preceding length-prefixed frames
constexpr int headerSize = 13;
constexpr quint32 maxEntries = 100000;
constexpr qint64 maxTotal = 16LL << 40;

QByteArray header(char type, quint32 number, qint64 size)
{
  QByteArray data(headerSize, '\0');
  data[0] = type;
  qToBigEndian(number, data.data() + 1);
  qToBigEndian(size, data.data() + 5);
  return data;
}

// Use the stricter common subset on both platforms. Do not normalize, strip,
// or replace invalid characters: that could silently merge distinct entries.
bool validName(const QString &name)
{
  if (name.isEmpty() || name.size() > 255 || name.endsWith('.') || name.endsWith(' ') ||
      QString::fromUtf8(name.toUtf8()) != name) {
    return false;
  }
  for (QChar c : name) {
    if (c.unicode() < 32 || QStringLiteral("/\\:*?\"<>|").contains(c)) {
      return false;
    }
  }

  const auto stem = name.section('.', 0, 0).trimmed().toUpper();
  if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL" || stem == "CONIN$" || stem == "CONOUT$") {
    return false;
  }
  return !(stem.size() == 4 && (stem.startsWith("COM") || stem.startsWith("LPT")) &&
           QStringLiteral("0123456789\u00b9\u00b2\u00b3").contains(stem.back()));
}

QString localPath(const QString &input)
{
  auto path = QDir::fromNativeSeparators(input);
#ifdef Q_OS_MACOS
  // Darwin's system temporary directories have a fixed /private prefix.
  if (path.startsWith("/var/") || path.startsWith("/tmp/")) {
    path.prepend("/private");
  }
#endif
  return path;
}

#ifdef Q_OS_WIN
std::wstring nativePath(const QString &path)
{
  return (QStringLiteral("\\\\?\\") + QDir::toNativeSeparators(path)).toStdWString();
}
#endif

// This check includes every ancestor. On Windows junctions, device paths,
// alternate streams and network shares must never become clipboard sources.
bool localObject(const QString &path)
{
  if (path.isEmpty() || path.size() > 4096 || path.contains(QChar::Null) || path != QDir::cleanPath(path)) {
    return false;
  }
#ifdef Q_OS_WIN
  if (path.size() < 4 || !path[0].isLetter() || path.mid(1, 2) != ":/" || path.indexOf(':', 2) != -1) {
    return false;
  }
  const auto drive = GetDriveTypeW(QDir::toNativeSeparators(path.left(3)).toStdWString().c_str());
  if (drive != DRIVE_FIXED && drive != DRIVE_REMOVABLE && drive != DRIVE_RAMDISK) {
    return false;
  }
  const int start = 3;
#else
  if (!path.startsWith('/') || path.startsWith("//") || path.size() < 2) {
    return false;
  }
  const int start = 1;
#endif
  for (auto part = qsizetype(start); part < path.size();) {
    auto end = path.indexOf('/', part);
    if (end < 0) {
      end = path.size();
    }
#ifdef Q_OS_WIN
    const auto attrs = GetFileAttributesW(nativePath(path.left(end)).c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
      return false;
    }
#else
    struct stat st{};
    if (::lstat(QFile::encodeName(path.left(end)).constData(), &st) != 0 ||
        (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode))) {
      return false;
    }
#endif
    part = end + 1;
  }
  return true;
}

// Re-check before streaming and validate the opened object itself. A file
// replaced with a link since discovery must never redirect the reader.
bool openSource(QFile &file, const QString &path)
{
  if (!localObject(path)) {
    return false;
  }
#ifdef Q_OS_WIN
  const auto expected = nativePath(path);
  HANDLE handle = CreateFileW(
      expected.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
      FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr
  );
  if (handle == INVALID_HANDLE_VALUE) {
    return false;
  }
  // GetTempPath may contain DOS 8.3 components while an opened handle
  // reports their long forms. Compare equivalent normalized names.
  BY_HANDLE_FILE_INFORMATION info{};
  const auto capacity = GetLongPathNameW(expected.c_str(), nullptr, 0);
  std::wstring expanded(capacity, L'\0');
  std::wstring actual(capacity, L'\0');
  if (!GetFileInformationByHandle(handle, &info) ||
      (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) ||
      capacity < 2 || GetLongPathNameW(expected.c_str(), expanded.data(), capacity) != capacity - 1 ||
      GetFinalPathNameByHandleW(handle, actual.data(), capacity, 0) != capacity - 1 ||
      _wcsicmp(actual.c_str(), expanded.c_str()) != 0) {
    CloseHandle(handle);
    return false;
  }
  const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_RDONLY | _O_BINARY);
  if (fd < 0) {
    CloseHandle(handle);
    return false;
  }
#else
  int flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK;
#ifdef O_NOFOLLOW_ANY
  flags |= O_NOFOLLOW_ANY;
#else
  flags |= O_NOFOLLOW;
#endif
  const int fd = ::open(QFile::encodeName(path).constData(), flags);
  if (fd < 0) {
    return false;
  }
  struct stat st{};
  if (::fstat(fd, &st) || !S_ISREG(st.st_mode)) {
    ::close(fd);
    return false;
  }
#endif
  if (file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
    return true;
  }
#ifdef Q_OS_WIN
  _close(fd);
#else
  ::close(fd);
#endif
  return false;
}
} // namespace

bool FileStreamState::fail(const QString &message)
{
  m_file.close();
  m_error = message;
  return false;
}

bool FileStreamState::rememberPath(const QString &path)
{
  m_pathChars += path.size();
  return path.size() <= 4096 && m_pathChars <= 32 * 1024 * 1024;
}

void FileStreamState::hashFrame(const QByteArray &frame)
{
  const auto length = qToBigEndian(static_cast<quint32>(frame.size()));
  m_hash.addData(QByteArrayView(reinterpret_cast<const char *>(&length), sizeof(length)));
  m_hash.addData(frame);
}

FileSender::FileSender(const QStringList &paths, std::function<bool()> cancelled)
    : m_roots(paths), m_cancelled(std::move(cancelled))
{
}

bool FileSender::append(const QString &path, quint32 parent)
{
  if (m_cancelled && m_cancelled()) {
    return fail("File transfer cancelled");
  }
  if (m_entries.size() >= maxEntries || !rememberPath(path)) {
    return fail("File list is too large");
  }
  const QFileInfo info(path);
  if (!validName(info.fileName()) || !localObject(path) || info.isSymLink() || (!info.isFile() && !info.isDir())) {
    return fail("Unsupported file name, file type or link");
  }
  qint64 size = -1;
  if (info.isFile()) {
    size = info.size();
    if (size < 0 || size > maxTotal - m_total) {
      return fail("File transfer is too large");
    }
    m_total += size;
  }
  m_entries.append(Entry{path, parent, size});
  return true;
}

bool FileSender::discover()
{
  if (m_roots.isEmpty() || m_roots.size() > maxEntries) {
    return fail("Invalid file selection");
  }
  for (const auto &root : std::as_const(m_roots)) {
    if (!append(localPath(root), 0)) {
      return false;
    }
  }

  // Parent-first traversal, without recursive stack growth. Directory read
  // failures must abort the transfer, never produce a silently empty folder.
  for (qsizetype i = 0; i < m_entries.size(); ++i) {
    if (m_entries.at(i).size >= 0) {
      continue;
    }
    const auto path = m_entries.at(i).path;
    if (!localObject(path)) {
      return fail("Source folder changed during transfer");
    }
    std::error_code ec;
    std::filesystem::directory_iterator it(QFile(path).filesystemFileName(), ec), end;
    for (; !ec && it != end; it.increment(ec)) {
      const auto child = it->path().filename();
#ifdef Q_OS_WIN
      const auto name = QString::fromStdWString(child.native());
#else
      // APFS may preserve composed or decomposed UTF-8. Validate before
      // Qt's platform-native conversion normalizes the filename.
      const auto name = QString::fromUtf8(child.c_str());
      if (name.toUtf8().toStdString() != child.native()) {
        return fail("Unsupported file name encoding");
      }
#endif
      if (!append(path + '/' + name, static_cast<quint32>(i + 1))) {
        return false;
      }
    }
    if (ec) {
      return fail("Cannot read source folder");
    }
  }
  return true;
}

bool FileSender::next(QByteArray &frame)
{
  frame.clear();
  if (m_done || !m_error.isEmpty()) {
    return false;
  }
  if (m_cancelled && m_cancelled()) {
    return fail("File transfer cancelled");
  }
  if (m_entries.isEmpty()) {
    if (!discover()) {
      return false;
    }
    frame = header('H', static_cast<quint32>(m_entries.size()), m_total);
  } else if (m_remaining > 0) {
    const auto length = std::min<qint64>(MaxFrame - 1, m_remaining);
    frame.resize(length + 1);
    frame[0] = 'B';
    if (m_file.read(frame.data() + 1, length) != length) {
      return fail("Cannot read source file");
    }
    m_remaining -= length;
    m_transferred += length;
    if (m_remaining == 0) {
      if (m_file.size() != m_entries.at(m_index - 1).size) {
        return fail("Source size changed during transfer");
      }
      m_file.close();
    }
  } else if (m_index < m_entries.size()) {
    const auto &entry = m_entries.at(m_index++);
    if (entry.size < 0) {
      frame = header('D', entry.parent, 0);
    } else {
      if (!openSource(m_file, entry.path) || m_file.size() != entry.size) {
        return fail("Source file changed or is inaccessible");
      }
      m_remaining = entry.size;
      if (!m_remaining) {
        m_file.close();
      }
      frame = header('F', entry.parent, entry.size);
    }
    frame.append(QFileInfo(entry.path).fileName().toUtf8());
  } else {
    frame = QByteArray("Z") + m_hash.result();
    m_done = true;
    return true;
  }
  hashFrame(frame);
  return true;
}

FileReceiver::FileReceiver(const QString &emptyPrivateRoot)
{
  const auto root = localPath(emptyPrivateRoot);
  if (!localObject(root) || !QFileInfo(root).isDir() ||
      !QDir(root).isEmpty(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot)) {
    fail("Expected a private empty transfer directory");
    return;
  }
  m_directories.append(root);
}

bool FileReceiver::finishFile()
{
  if (!m_file.flush()) {
    return fail("Cannot finish writing received file");
  }
  m_file.close();
  return true;
}

bool FileReceiver::createEntry(const QByteArray &frame)
{
  if (frame.size() <= headerSize || frame.size() > headerSize + 1020 || m_directories.size() > m_count) {
    return fail("Invalid file entry");
  }
  const auto parent = qFromBigEndian<quint32>(frame.constData() + 1);
  const auto size = qFromBigEndian<qint64>(frame.constData() + 5);
  const auto bytes = frame.mid(headerSize);
  const auto name = QString::fromUtf8(bytes);
  const bool isDir = frame.at(0) == 'D';
  if (parent >= m_directories.size() || m_directories.at(parent).isEmpty() || size < 0 ||
      size > m_total - m_transferred || (isDir && size != 0) || name.toUtf8() != bytes || !validName(name)) {
    return fail("Invalid file name, parent or size");
  }

  const auto &dir = m_directories.at(parent);
  const auto path = dir + '/' + name;
  if (!rememberPath(path) || !localObject(dir)) {
    return fail("Invalid destination folder");
  }
  // The parent must have been created by this receiver. Exclusive creation
  // rejects duplicate names and case/normalization collisions on the target.
  if (isDir) {
    if (!QDir(dir).mkdir(name)) {
      return fail("Cannot create received directory");
    }
    m_directories.append(path);
  } else {
    m_file.setFileName(path);
    if (!m_file.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
      return fail("Cannot create received file");
    }
    m_remaining = size;
    if (!m_remaining && !finishFile()) {
      return false;
    }
    m_directories.append(QString());
  }
  if (!parent) {
    m_paths.append(path);
  }
  return true;
}

bool FileReceiver::consume(const QByteArray &frame)
{
  if (m_done || !m_error.isEmpty()) {
    return false;
  }
  if (frame.isEmpty() || frame.size() > MaxFrame) {
    return fail("Invalid file frame length");
  }
  const auto type = frame.at(0);
  if (!m_count) {
    if (type != 'H' || frame.size() != headerSize) {
      return fail("Missing file stream header");
    }
    m_count = qFromBigEndian<quint32>(frame.constData() + 1);
    m_total = qFromBigEndian<qint64>(frame.constData() + 5);
    if (!m_count || m_count > maxEntries || m_total < 0 || m_total > maxTotal) {
      return fail("Invalid file stream size");
    }
    const auto available = QStorageInfo(m_directories.first()).bytesAvailable();
    if (available >= 0 && m_total > available) {
      return fail("Not enough free space to receive files");
    }
  } else if (m_remaining) {
    const auto size = frame.size() - 1;
    if (type != 'B' || !size || size > m_remaining) {
      return fail("Invalid file data");
    }
    if (m_file.write(frame.constData() + 1, size) != size) {
      return fail("Cannot write received file");
    }
    m_remaining -= size;
    m_transferred += size;
    if (!m_remaining && !finishFile()) {
      return false;
    }
  } else if (type == 'D' || type == 'F') {
    if (!createEntry(frame)) {
      return false;
    }
  } else if (type == 'Z') {
    if (m_directories.size() != m_count + 1 || m_total != m_transferred || frame.mid(1) != m_hash.result()) {
      return fail("Incomplete file stream or checksum mismatch");
    }
    m_done = true;
    return true;
  } else {
    return fail("Unexpected file frame");
  }
  hashFrame(frame);
  return true;
}
