/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Deskflow Developers
 * SPDX-FileCopyrightText: (C) 2012 - 2016 Synergy App Ltd
 * SPDX-FileCopyrightText: (C) 2002 Chris Schoeneman
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "platform/MSWindowsClipboard.h"

#include "base/Log.h"
#include "deskflow/FileTransfer.h"
#include "platform/MSWindowsClipboardBitmapConverter.h"
#include "platform/MSWindowsClipboardFacade.h"
#include "platform/MSWindowsClipboardHTMLConverter.h"
#include "platform/MSWindowsClipboardUTF16Converter.h"

#include <QCryptographicHash>
#include <QDir>

#include <shellapi.h>

#include <cstring>

namespace {
UINT fileOfferFormat()
{
  static const UINT format = RegisterClipboardFormatW(L"Deskflow File Offer v1");
  return format;
}

// Keep the actual offer token out of the system clipboard and clipboard history.
bool setFileOffer(const QByteArray &token)
{
  const auto digest = QCryptographicHash::hash(token, QCryptographicHash::Sha256);
  const auto size = static_cast<SIZE_T>(digest.size());
  const auto memory = GlobalAlloc(GHND, size);
  if (!memory) {
    return false;
  }
  if (auto *bytes = GlobalLock(memory)) {
    std::memcpy(bytes, digest.constData(), size);
    GlobalUnlock(memory);
    if (fileOfferFormat() && SetClipboardData(fileOfferFormat(), memory)) {
      return true;
    }
  }
  GlobalFree(memory);
  return false;
}
} // namespace

MSWindowsClipboard::MSWindowsClipboard(HWND window)
    : m_window(window),
      m_time(0),
      m_facade(new MSWindowsClipboardFacade()),
      m_deleteFacade(true)
{
  // add converters, most desired first
  m_converters.push_back(new MSWindowsClipboardUTF16Converter);
  m_converters.push_back(new MSWindowsClipboardBitmapConverter);
  m_converters.push_back(new MSWindowsClipboardHTMLConverter);
}

MSWindowsClipboard::~MSWindowsClipboard()
{
  clearConverters();

  // dependency injection causes confusion over ownership, so we need
  // logic to decide whether or not we delete the facade. there must
  // be a more elegant way of doing this.
  if (m_deleteFacade)
    delete m_facade;
}

void MSWindowsClipboard::setFacade(IMSWindowsClipboardFacade &facade)
{
  delete m_facade;
  m_facade = &facade;
  m_deleteFacade = false;
}

bool MSWindowsClipboard::emptyUnowned()
{
  LOG_DEBUG("empty clipboard");

  // empty the clipboard (and take ownership)
  if (!EmptyClipboard()) {
    // unable to cause this in integ tests, but this error has never
    // actually been reported by users.
    LOG_WARN("failed to grab clipboard");
    return false;
  }

  return true;
}

bool MSWindowsClipboard::empty()
{
  if (!emptyUnowned()) {
    return false;
  }

  // mark clipboard as being owned by deskflow
  HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE | GMEM_DDESHARE, 1);
  if (nullptr == SetClipboardData(getOwnershipFormat(), data)) {
    LOG_WARN("failed to set clipboard data");
    GlobalFree(data);
    return false;
  }

  return true;
}

void MSWindowsClipboard::add(Format format, const std::string &data)
{
  // exit early if there is no data to prevent spurious "failed to convert clipboard data" errors
  if (data.empty()) {
    LOG_DEBUG("not adding 0 bytes to clipboard format: %d", format);
    return;
  }
  if (format == Format::Files) {
    if (!FileTransfer::valid(data)) {
      return;
    }
    if (setFileOffer(QByteArray::fromStdString(data))) {
      FileTransfer::accept(data);
    } else {
      LOG_WARN("failed to publish file offer");
    }
    return;
  }
  bool isSucceeded = false;
  // convert data to win32 form
  for (ConverterList::const_iterator index = m_converters.begin(); index != m_converters.end(); ++index) {
    IMSWindowsClipboardConverter *converter = *index;

    // skip converters for other formats
    if (converter->getFormat() == format) {
      HANDLE win32Data = converter->fromIClipboard(data);
      if (win32Data != nullptr) {
        LOG_DEBUG("add %d bytes to clipboard format: %d", data.size(), format);
        m_facade->write(win32Data, converter->getWin32Format());
        isSucceeded = true;
        break;
      } else {
        LOG_DEBUG("failed to convert clipboard data to platform format");
      }
    }
  }

  if (!isSucceeded) {
    LOG_DEBUG("missed clipboard data convert for format: %d", format);
  }
}

bool MSWindowsClipboard::open(Time time) const
{
  LOG_DEBUG("open clipboard");

  // The clipboard is a global mutex on Windows. We aren't always going to
  // get the lock on the first try, so try a few times before giving up.
  // Based on Chromium's ScopedClipboard::Acquire() retry loop.
  static const int kMaxRetries = 5;
  static const int kRetryDelayMs = 5;

  for (int i = 0; i < kMaxRetries; ++i) {
    if (OpenClipboard(m_window)) {
      std::scoped_lock lock{m_mutex};
      m_time = time;
      return true;
    }

    if (i < kMaxRetries - 1) {
      LOG_DEBUG("failed to open clipboard (attempt %d/%d, error=%d), retrying", i + 1, kMaxRetries, GetLastError());
      Sleep(kRetryDelayMs);
    }
  }

  LOG_WARN("failed to open clipboard after %d attempts: %d", kMaxRetries, GetLastError());
  return false;
}

void MSWindowsClipboard::close() const
{
  LOG_DEBUG("close clipboard");
  CloseClipboard();
}

IClipboard::Time MSWindowsClipboard::getTime() const
{
  std::scoped_lock lock{m_mutex};
  return m_time;
}

bool MSWindowsClipboard::has(Format format) const
{
  // Explorer may offer thumbnails or a text representation alongside the
  // files. Do not render those, or send back files we just staged ourselves.
  if (IsClipboardFormatAvailable(CF_HDROP)) {
    return format == Format::Files && !isOwnedByDeskflow();
  }
  for (ConverterList::const_iterator index = m_converters.begin(); index != m_converters.end(); ++index) {
    IMSWindowsClipboardConverter *converter = *index;
    if (converter->getFormat() == format) {
      if (IsClipboardFormatAvailable(converter->getWin32Format())) {
        return true;
      }
    }
  }
  return false;
}

std::string MSWindowsClipboard::get(Format format) const
{
  if (format == Format::Files) {
    const auto paths = filePaths();
    return paths.isEmpty() ? std::string{} : FileTransfer::offer(paths);
  }
  // find the converter for the first clipboard format we can handle
  IMSWindowsClipboardConverter *converter = nullptr;
  for (ConverterList::const_iterator index = m_converters.begin(); index != m_converters.end(); ++index) {

    converter = *index;
    if (converter->getFormat() == format) {
      break;
    }
    converter = nullptr;
  }

  // if no converter then we don't recognize any formats
  if (converter == nullptr) {
    LOG_WARN("no converter for format %d", format);
    return std::string();
  }

  // get a handle to the clipboard data
  HANDLE win32Data = GetClipboardData(converter->getWin32Format());
  if (win32Data == nullptr) {
    // nb: can't cause this using integ tests; this is only caused when
    // the selected converter returns an invalid format -- which you
    // cannot cause using public functions.
    return std::string();
  }

  // convert
  return converter->toIClipboard(win32Data);
}

void MSWindowsClipboard::clearConverters()
{
  for (ConverterList::iterator index = m_converters.begin(); index != m_converters.end(); ++index) {
    delete *index;
  }
  m_converters.clear();
}

bool MSWindowsClipboard::isOwnedByDeskflow()
{
  return (IsClipboardFormatAvailable(getOwnershipFormat()) != 0);
}

UINT MSWindowsClipboard::getOwnershipFormat()
{
  static const UINT format = RegisterClipboardFormatW(L"Deskflow Ownership");
  return format;
}

bool MSWindowsClipboard::hasFileOffer(const QByteArray &token)
{
  DWORD owner = 0;
  GetWindowThreadProcessId(GetClipboardOwner(), &owner);
  if (owner != GetCurrentProcessId() || !isOwnedByDeskflow() || token.isEmpty()) {
    return false;
  }
  const auto memory = GetClipboardData(fileOfferFormat());
  const auto digest = QCryptographicHash::hash(token, QCryptographicHash::Sha256);
  const auto size = static_cast<SIZE_T>(digest.size());
  if (!memory || GlobalSize(memory) < size) {
    return false;
  }
  const auto *bytes = GlobalLock(memory);
  if (!bytes) {
    return false;
  }
  const bool matches = std::memcmp(bytes, digest.constData(), size) == 0;
  GlobalUnlock(memory);
  return matches;
}

QStringList MSWindowsClipboard::filePaths()
{
  if (isOwnedByDeskflow() || !IsClipboardFormatAvailable(CF_HDROP)) {
    return {};
  }
  const auto drop = static_cast<HDROP>(GetClipboardData(CF_HDROP));
  if (!drop) {
    return {};
  }
  const UINT count = DragQueryFileW(drop, 0xffffffff, nullptr, 0);
  // DragQueryFile scans the list for each item. Bound work done while the
  // system clipboard is open. Directories are traversed later, on demand.
  if (count > 4096) {
    LOG_WARN("too many files selected for clipboard sharing");
    return {};
  }
  QStringList paths;
  for (UINT i = 0; i < count; ++i) {
    const UINT length = DragQueryFileW(drop, i, nullptr, 0);
    if (length < 3 || length >= 32768) {
      return {};
    }
    std::wstring buffer(length + 1, L'\0');
    if (DragQueryFileW(drop, i, buffer.data(), length + 1) != length) {
      return {};
    }
    // A file offer must refer to a local drive, never a UNC or device path.
    const auto path = QDir::fromNativeSeparators(QString::fromWCharArray(buffer.data(), length));
    if (!path[0].isLetter() || path[1] != u':' || path[2] != u'/' || path.indexOf(u':', 2) != -1) {
      return {};
    }
    paths.append(path);
  }
  return paths;
}
