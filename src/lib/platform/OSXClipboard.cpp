/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2012 - 2016 Synergy App Ltd
 * SPDX-FileCopyrightText: (C) 2004 Chris Schoeneman
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "platform/OSXClipboard.h"

#include "arch/ArchException.h"
#include "base/Log.h"
#include "deskflow/FileTransfer.h"
#include "platform/OSXClipboardBMPConverter.h"
#include "platform/OSXClipboardHTMLConverter.h"
#include "platform/OSXClipboardTextConverter.h"
#include "platform/OSXClipboardUTF16Converter.h"
#include "platform/OSXClipboardUTF8Converter.h"

#include <QCryptographicHash>
#include <QScopeGuard>
#include <QUrl>

namespace {
bool hasFlavor(PasteboardRef board, PasteboardItemID item, CFStringRef type)
{
  PasteboardFlavorFlags flags;
  return PasteboardGetItemFlavorFlags(board, item, type, &flags) == noErr;
}

bool hasFileMarker(PasteboardRef board, PasteboardItemID item)
{
  return hasFlavor(board, item, OSXClipboard::pendingFileType()) ||
         hasFlavor(board, item, OSXClipboard::stagedFileType());
}

QStringList filePaths(PasteboardRef board)
{
  ItemCount count = 0;
  if (PasteboardGetItemCount(board, &count) != noErr)
    return {};
  if (count > 4096) {
    LOG_WARN("too many files selected for clipboard sharing");
    return {};
  }

  QStringList paths;
  for (ItemCount i = 1; i <= count; ++i) {
    PasteboardItemID item;
    CFDataRef data = nullptr;
    if (PasteboardGetItemIdentifier(board, i, &item) != noErr || hasFileMarker(board, item) ||
        PasteboardCopyItemFlavorData(board, item, CFSTR("public.file-url"), &data) != noErr || !data)
      return {};
    const auto release = qScopeGuard([data] { CFRelease(data); });
    const auto path = OSXClipboard::filePath(data);
    if (path.isEmpty())
      return {};
    paths.push_back(path);
  }
  return paths;
}
} // namespace

QString OSXClipboard::filePath(CFDataRef urlData)
{
  if (!urlData || CFDataGetLength(urlData) == 0 || CFDataGetLength(urlData) > 65536)
    return {};
  const auto bytes =
      QByteArray::fromRawData(reinterpret_cast<const char *>(CFDataGetBytePtr(urlData)), CFDataGetLength(urlData));
  auto url = QUrl::fromEncoded(bytes, QUrl::StrictMode);
  if (!url.isValid() || !url.isLocalFile() || (!url.host().isEmpty() && url.host() != QStringLiteral("localhost")))
    return {};
  url.setHost(QString());
  auto path = url.toLocalFile();
  if (path.size() > 4096 || !path.startsWith(QLatin1Char('/')) || path.contains(QChar::Null))
    return {};
  // Directory URLs usually end in '/', which QFileInfo treats as an empty basename.
  while (path.endsWith(QLatin1Char('/')))
    path.chop(1);
  return path;
}

//
// OSXClipboard
//

OSXClipboard::OSXClipboard() : m_time(0), m_pboard(nullptr)
{
  m_converters.push_back(new OSXClipboardHTMLConverter);
  m_converters.push_back(new OSXClipboardBMPConverter);
  m_converters.push_back(new OSXClipboardUTF8Converter);
  m_converters.push_back(new OSXClipboardUTF16Converter);
  m_converters.push_back(new OSXClipboardTextConverter);

  OSStatus createErr = PasteboardCreate(kPasteboardClipboard, &m_pboard);
  if (createErr != noErr) {
    LOG_WARN("failed to create clipboard reference: error %i", createErr);
    LOG_ERR("unable to connect to pasteboard, clipboard sharing disabled", createErr);
    m_pboard = nullptr;
    return;
  }

  OSStatus syncErr = PasteboardSynchronize(m_pboard);
  if (syncErr != noErr) {
    LOG_WARN("failed to syncronize clipboard: error %i", syncErr);
  }
}

OSXClipboard::~OSXClipboard()
{
  clearConverters();
}

bool OSXClipboard::empty()
{
  LOG_DEBUG("emptying clipboard");
  if (m_pboard == nullptr)
    return false;

  OSStatus err = PasteboardClear(m_pboard);
  if (err != noErr) {
    LOG_WARN("failed to clear clipboard: error %i", err);
    return false;
  }

  return true;
}

bool OSXClipboard::synchronize()
{
  if (m_pboard == nullptr)
    return false;

  PasteboardSyncFlags flags = PasteboardSynchronize(m_pboard);
  LOG_VERBOSE("flags: %x", flags);

  if (!(flags & kPasteboardModified))
    return false;

  PasteboardItemID item;
  return PasteboardGetItemIdentifier(m_pboard, 1, &item) != noErr || !hasFileMarker(m_pboard, item);
}

void OSXClipboard::add(Format format, const std::string &data)
{
  if (m_pboard == nullptr)
    return;

  if (format == Format::Files) {
    if (!FileTransfer::valid(data))
      return;
    // Clipboard history utilities can retain custom pasteboard types. Don't
    // give them the request token itself.
    const auto digest = QCryptographicHash::hash(QByteArray::fromStdString(data), QCryptographicHash::Sha256);
    CFDataRef marker = CFDataCreate(nullptr, reinterpret_cast<const UInt8 *>(digest.constData()), digest.size());
    if (!marker)
      return;
    const auto status = PasteboardPutItemFlavor(m_pboard, this, pendingFileType(), marker, kPasteboardFlavorNoFlags);
    CFRelease(marker);
    if (status == noErr)
      FileTransfer::accept(data);
    else
      LOG_WARN("could not set file clipboard marker (%d)", status);
    return;
  }

  LOG_DEBUG("add %d bytes to clipboard format: %d", data.size(), format);
  if (format == IClipboard::Format::Text) {
    LOG_DEBUG("format of data to be added to clipboard was kText");
  } else if (format == IClipboard::Format::Bitmap) {
    LOG_DEBUG("format of data to be added to clipboard was kBitmap");
  } else if (format == IClipboard::Format::HTML) {
    LOG_DEBUG("format of data to be added to clipboard was kHTML");
  }

  for (ConverterList::const_iterator index = m_converters.begin(); index != m_converters.end(); ++index) {

    IOSXClipboardConverter *converter = *index;

    // skip converters for other formats
    if (converter->getFormat() == format) {
      std::string osXData = converter->fromIClipboard(data);
      CFStringRef flavorType = converter->getOSXFormat();
      CFDataRef dataRef = CFDataCreate(kCFAllocatorDefault, (uint8_t *)osXData.data(), osXData.size());
      PasteboardItemID itemID = 0;

      if (dataRef) {
        PasteboardPutItemFlavor(m_pboard, itemID, flavorType, dataRef, kPasteboardFlavorNoFlags);

        CFRelease(dataRef);
        LOG_DEBUG("added %d bytes to clipboard format: %d", data.size(), format);
      }
    }
  }
}

bool OSXClipboard::open(Time time) const
{
  if (m_pboard == nullptr)
    return false;

  LOG_DEBUG("opening clipboard");
  m_time = time;
  return true;
}

void OSXClipboard::close() const
{
  LOG_DEBUG("closing clipboard");
  /* not needed */
}

IClipboard::Time OSXClipboard::getTime() const
{
  return m_time;
}

bool OSXClipboard::has(Format format) const
{
  if (m_pboard == nullptr)
    return false;

  PasteboardItemID item;
  if (PasteboardGetItemIdentifier(m_pboard, (CFIndex)1, &item) != noErr) {
    return false;
  }

  if (hasFileMarker(m_pboard, item))
    return false;
  // Finder offers names, previews and URLs for the same selection. Export
  // only the file offer, never the path as text or the preview bitmap.
  if (hasFlavor(m_pboard, item, CFSTR("public.file-url")))
    return format == Format::Files;

  for (ConverterList::const_iterator index = m_converters.begin(); index != m_converters.end(); ++index) {
    IOSXClipboardConverter *converter = *index;
    if (converter->getFormat() == format) {
      PasteboardFlavorFlags flags;
      CFStringRef type = converter->getOSXFormat();

      OSStatus res;

      if ((res = PasteboardGetItemFlavorFlags(m_pboard, item, type, &flags)) == noErr) {
        return true;
      }
    }
  }

  return false;
}

std::string OSXClipboard::get(Format format) const
{
  CFStringRef type;
  PasteboardItemID item;
  std::string result;

  if (m_pboard == nullptr)
    return result;

  if (format == Format::Files) {
    const auto paths = filePaths(m_pboard);
    return paths.isEmpty() ? std::string{} : FileTransfer::offer(paths);
  }

  if (PasteboardGetItemIdentifier(m_pboard, (CFIndex)1, &item) != noErr) {
    return {};
  }

  // find the converter for the first clipboard format we can handle
  IOSXClipboardConverter *converter = nullptr;
  for (ConverterList::const_iterator index = m_converters.begin(); index != m_converters.end(); ++index) {
    converter = *index;

    PasteboardFlavorFlags flags;
    type = converter->getOSXFormat();

    if (converter->getFormat() == format && PasteboardGetItemFlavorFlags(m_pboard, item, type, &flags) == noErr) {
      break;
    }
    converter = nullptr;
  }

  // if no converter then we don't recognize any formats
  if (converter == nullptr) {
    LOG_DEBUG("unable to find converter for data");
    return result;
  }

  // get the clipboard data.
  CFDataRef buffer = nullptr;
  try {
    OSStatus err = PasteboardCopyItemFlavorData(m_pboard, item, type, &buffer);

    if (err != noErr) {
      throw err;
    }

    result = std::string((char *)CFDataGetBytePtr(buffer), CFDataGetLength(buffer));
  } catch (OSStatus err) {
    LOG_DEBUG("exception thrown in OSXClipboard::get MacError (%d)", err);
  } catch (...) {
    LOG_DEBUG("unknown exception in OSXClipboard::get");
    RETHROW_THREADEXCEPTION
  }

  if (buffer != nullptr)
    CFRelease(buffer);

  return converter->toIClipboard(result);
}

void OSXClipboard::clearConverters()
{
  if (m_pboard == nullptr)
    return;

  for (ConverterList::iterator index = m_converters.begin(); index != m_converters.end(); ++index) {
    delete *index;
  }
  m_converters.clear();
}
