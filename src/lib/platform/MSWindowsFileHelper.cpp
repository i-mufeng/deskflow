// SPDX-FileCopyrightText: (C) 2026 Deskflow Contributors
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

#include "platform/MSWindowsFileHelper.h"

#include "base/Log.h"
#include "deskflow/WindowsFileSession.h"
#include "platform/MSWindowsClipboard.h"

#include <QtEndian>

#include <chrono>

namespace {
using namespace std::chrono_literals;

WindowsFileSession::Selection readSelection()
{
  WindowsFileSession::Selection result;
  result.sequence = GetClipboardSequenceNumber();
  if (!result.sequence || !IsClipboardFormatAvailable(CF_HDROP) || MSWindowsClipboard::isOwnedByDeskflow())
    return result;
  if (!OpenClipboard(nullptr)) {
    result.busy = true;
    return result;
  }
  result.paths = MSWindowsClipboard::filePaths();
  CloseClipboard();
  result.busy = result.paths.isEmpty() || GetClipboardSequenceNumber() != result.sequence;
  return result;
}

bool pipeIo(HANDLE pipe, char *bytes, DWORD length, bool write)
{
  while (length) {
    DWORD n = 0;
    const auto ok = write ? WriteFile(pipe, bytes, length, &n, nullptr) : ReadFile(pipe, bytes, length, &n, nullptr);
    if (!ok || !n)
      return false;
    bytes += n;
    length -= n;
  }
  return true;
}

// Never interpret strings, paths or commands supplied by a child. The largest
// valid response is one bounded stream frame and two progress counters.
QByteArray exchange(
    MSWindowsUserProcess &child, const QByteArray &command, const std::atomic_bool &cancelled, int timeout = 1500
)
{
  if (cancelled || (!child.running() && !child.start()))
    return {};
  QByteArray request(4, '\0');
  qToBigEndian(static_cast<quint32>(command.size()), request.data());
  quint32 length = 0;
  if (child.write(request + command, 1000) &&
      child.read(reinterpret_cast<char *>(&length), sizeof(length), timeout, &cancelled)) {
    length = qFromBigEndian(length);
    if (length && length <= WindowsFileSession::maxReply) {
      QByteArray reply(length, Qt::Uninitialized);
      if (child.read(reply.data(), static_cast<int>(length), timeout, &cancelled))
        return reply;
    }
  }
  child.stop();
  return {};
}
} // namespace

int runWindowsFileHelper()
{
  const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
  const HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
  if (MSWindowsUserProcess::required() || GetFileType(input) != FILE_TYPE_PIPE ||
      GetFileType(output) != FILE_TYPE_PIPE)
    return 2;

  WindowsFileSession session(readSelection);
  for (;;) {
    quint32 length = 0;
    if (!pipeIo(input, reinterpret_cast<char *>(&length), sizeof(length), false))
      return 0;
    length = qFromBigEndian(length);
    if (!length || length > 1 + WindowsFileSession::keySize)
      return 3;
    QByteArray command(length, Qt::Uninitialized);
    if (!pipeIo(input, command.data(), length, false))
      return 0;
    const auto body = command == "P" ? QByteArray("P") : session.handle(command);
    QByteArray reply(4, '\0');
    qToBigEndian(static_cast<quint32>(body.size()), reply.data());
    reply += body;
    if (!pipeIo(output, reply.data(), static_cast<DWORD>(reply.size()), true))
      return 0;
  }
}

MSWindowsFileMonitor::MSWindowsFileMonitor(HWND window) : m_window(window), m_worker([this] { run(); })
{
}

MSWindowsFileMonitor::~MSWindowsFileMonitor()
{
  {
    std::lock_guard lock(m_mutex);
    m_stopping = true;
  }
  m_changed.notify_one();
  m_worker.join();
}

std::optional<MSWindowsFileMonitor::Result> MSWindowsFileMonitor::lookup(DWORD sequence)
{
  std::lock_guard lock(m_mutex);
  if (!sequence)
    return {};
  if (sequence == m_result.sequence)
    return m_result;
  m_requested = sequence;
  m_changed.notify_one();
  return {};
}

void MSWindowsFileMonitor::run()
{
  MSWindowsUserProcess child;
  // Confirm the user process is available without reading the clipboard.
  if (exchange(child, "P", m_stopping) != "P")
    LOG_WARN("file clipboard helper unavailable, will retry on copy");
  else
    LOG_INFO("signed-in user's file clipboard helper ready");

  std::unique_lock lock(m_mutex);
  while (!m_stopping) {
    m_changed.wait(lock, [&] { return m_stopping || m_requested != m_result.sequence; });
    if (m_stopping)
      break;
    const DWORD seq = m_requested;
    lock.unlock();
    Result result{seq};
    QByteArray reply;
    for (int attempt = 0; attempt < 10 && !m_stopping && GetClipboardSequenceNumber() == seq; ++attempt) {
      reply = exchange(child, "Q", m_stopping);
      if (reply != "B" && !reply.isEmpty())
        break;
      if (reply.isEmpty() && attempt >= 1)
        break;
      std::this_thread::sleep_for(25ms * (attempt + 1));
    }
    if (reply.size() == 5 + WindowsFileSession::keySize && reply[0] == 'F' &&
        qFromBigEndian<quint32>(reply.constData() + 5) == seq) {
      const auto count = qFromBigEndian<quint32>(reply.constData() + 1);
      if (count && count <= 4096) {
        result.count = count;
        result.key = reply.mid(5);
      }
    }
    lock.lock();
    if (!m_stopping && m_requested == seq) {
      // Delayed rendering can advance the clipboard generation during Q.
      // Recheck it even if Windows has coalesced the update notifications.
      const auto current = GetClipboardSequenceNumber();
      if (current && current != seq) {
        m_requested = current;
        continue;
      }
      if (reply == "-" || result.count) {
        m_result = result;
        PostMessageW(m_window, updated, seq, 0);
      } else {
        // An unavailable helper or a clipboard lock is not an empty
        // selection. A later screen switch can retry the same generation.
        m_requested = 0;
        m_result = {};
        LOG_WARN("user file clipboard unavailable, retry on next copy or screen switch");
      }
    }
  }
}

MSWindowsFileReader::MSWindowsFileReader(const QByteArray &key, const std::atomic_bool &cancelled)
    : m_cancelled(cancelled)
{
  if (key.size() != WindowsFileSession::keySize ||
      exchange(m_child, QByteArray("S") + key, m_cancelled) != "Y")
    m_error = QStringLiteral("User file clipboard changed or is unavailable");
}

bool MSWindowsFileReader::next(QByteArray &frame)
{
  if (m_done || !m_error.isEmpty())
    return false;
  auto reply = exchange(m_child, "N", m_cancelled, 90000);
  if (reply.size() <= WindowsFileSession::frameHeader || reply[0] != 'D' ||
      (reply[1] != 0 && reply[1] != 1)) {
    if (!m_cancelled)
      m_error = QStringLiteral("Could not read the selected files as the signed-in user");
    return false;
  }
  m_done = reply[1] == 1;
  m_transferred = qFromBigEndian<qint64>(reply.constData() + 2);
  m_total = qFromBigEndian<qint64>(reply.constData() + 10);
  if (m_transferred < 0 || m_total < m_transferred || m_total > (16LL << 40)) {
    m_error = QStringLiteral("Invalid file progress");
    return false;
  }
  frame = reply.mid(WindowsFileSession::frameHeader);
  return true;
}
