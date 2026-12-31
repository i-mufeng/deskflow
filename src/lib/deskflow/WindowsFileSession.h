// SPDX-FileCopyrightText: (C) 2026 Deskflow Contributors
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

#pragma once

#include "deskflow/FileStream.h"

#include <functional>
#include <memory>

// Private to the two ends of the Windows helper pipe. No command accepts
// paths. The sender can only read the selection still on the clipboard.
class WindowsFileSession final
{
public:
  struct Selection
  {
    quint32 sequence = 0;
    QStringList paths;
    bool busy = false;
  };
  static constexpr int keySize = 36;
  static constexpr int frameHeader = 18;
  static constexpr int maxReply = FileSender::MaxFrame + frameHeader;
  explicit WindowsFileSession(std::function<Selection()> readClipboard);
  QByteArray handle(const QByteArray &command);

private:
  std::function<Selection()> m_read;
  std::unique_ptr<FileSender> m_sender;
};
