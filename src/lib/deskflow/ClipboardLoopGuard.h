/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Deskflow Contributors
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#pragma once

#include "deskflow/OptionTypes.h"

#include <QByteArray>

#include <chrono>
#include <optional>

class IClipboard;

// One guard per physical pasteboard. Windows and macOS each expose a single
// pasteboard through two protocol IDs. Filter before either grab is emitted:
// a grab alone can empty the remote clipboard and invalidate the server cache.
class ClipboardLoopGuard
{
public:
  using Clock = std::chrono::steady_clock;

  void configure(const OptionsList &options);
  void remoteWrite(const IClipboard *source, Clock::time_point now = Clock::now());
  bool shouldReport(const IClipboard &local, Clock::time_point now = Clock::now());

private:
  struct Snapshot
  {
    QByteArray text;
    QByteArray html;
    QByteArray body;
    size_t breaks = 0;
  };

  static std::optional<Snapshot> read(const IClipboard &clipboard);
  bool observe(const IClipboard &clipboard, Clock::time_point now, bool remote);

  bool m_enabled = false;
  bool m_compareLast = false;
  std::optional<Snapshot> m_last;
  Clock::time_point m_lastSeen{};
  Clock::time_point m_burstStart{};
  unsigned m_changes = 0;
  unsigned m_doublings = 0;
  bool m_paused = false;
};
