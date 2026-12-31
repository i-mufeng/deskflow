/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Deskflow Contributors
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "deskflow/ClipboardLoopGuard.h"

#include "base/Log.h"
#include "deskflow/IClipboard.h"

#include <QCryptographicHash>
#include <QScopeGuard>

#include <algorithm>
#include <string>
#include <utility>

namespace {
using namespace std::chrono_literals;
constexpr auto quietPeriod = 5s;
constexpr auto burstPeriod = 12s;

QByteArray digest(const std::string &data)
{
  const QByteArrayView bytes(data.data(), static_cast<qsizetype>(data.size()));
  return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
}
} // namespace

void ClipboardLoopGuard::configure(const OptionsList &options)
{
  bool sharing = true;
  bool hasCapacity = true;
  for (size_t i = 0; i + 1 < options.size(); i += 2) {
    if (options[i] == kOptionClipboardSharing) {
      sharing = options[i + 1] != 0;
    } else if (options[i] == kOptionClipboardSharingSize) {
      hasCapacity = options[i + 1] != 0;
    }
  }
  m_enabled = sharing && hasCapacity;
  m_last.reset();
}

std::optional<ClipboardLoopGuard::Snapshot> ClipboardLoopGuard::read(const IClipboard &clipboard)
{
  using enum IClipboard::Format;
  if (!clipboard.open(0)) {
    return std::nullopt;
  }
  std::string text;
  std::optional<std::string> html;
  {
    const auto close = qScopeGuard([&clipboard] { clipboard.close(); });
    // Avoid rendering large images or discarding a new image with an old caption.
    if (!clipboard.has(Text) || clipboard.has(Bitmap)) {
      return std::nullopt;
    }
    text = clipboard.get(Text);
    if (text.empty()) {
      return std::nullopt;
    }
    if (clipboard.has(HTML)) {
      html = clipboard.get(HTML);
    }
  }

  // Text has already been converted to the wire format (UTF-8, LF).
  // Only fixed-size digests and counters survive this call.
  Snapshot snapshot;
  snapshot.text = digest(text);
  if (html) {
    snapshot.html = digest(*html);
  }
  snapshot.breaks = std::erase(text, '\n');
  snapshot.body = snapshot.breaks ? digest(text) : snapshot.text;
  return snapshot;
}

void ClipboardLoopGuard::remoteWrite(const IClipboard *source, Clock::time_point now)
{
  if (!source) {
    // A remote ownership change allows the user to copy the same text
    // again. Retain burst history across grabs until actual data arrives.
    m_compareLast = false;
  } else if (m_enabled) {
    observe(*source, now, true);
  }
}

bool ClipboardLoopGuard::shouldReport(const IClipboard &local, Clock::time_point now)
{
  return !m_enabled || observe(local, now, false);
}

bool ClipboardLoopGuard::observe(const IClipboard &clipboard, Clock::time_point now, bool remote)
{
  auto current = read(clipboard);
  if (!current) {
    m_last.reset();
    return true;
  }

  // Never throttle an unrelated copy, even in the middle of a burst.
  const bool related = m_last && now - m_lastSeen < quietPeriod && current->body == m_last->body;
  const bool identical = related && current->text == m_last->text && current->html == m_last->html;
  const bool echo = identical && m_compareLast;
  if (!related || (!m_paused && now - m_burstStart >= burstPeriod)) {
    m_burstStart = now;
    m_changes = m_doublings = 0;
    m_paused = false;
  } else if (!m_paused && (!identical || (!remote && !m_compareLast))) {
    // Catch 1 -> 2 -> 4 newlines, and format-only feedback (e.g. HTML
    // repeatedly added/removed) without collapsing intentional blank lines.
    // Count local reacquisitions after empty grabs too: a competing sync
    // service may write before the peer sends any clipboard payload.
    const bool doubled = m_last->breaks && current->breaks / 2 >= m_last->breaks;
    m_doublings = doubled ? m_doublings + 1 : 0;
    if (++m_changes >= 5 || m_doublings >= 2) {
      m_paused = true;
      LOG_WARN("clipboard feedback detected, pausing repeats of this text until quiet");
    }
  }
  m_last = std::move(current);
  m_compareLast = true;
  m_lastSeen = now;
  if (!remote && echo) {
    LOG_DEBUG("ignored clipboard rewrite with identical content");
  }
  return !echo && !m_paused;
}
