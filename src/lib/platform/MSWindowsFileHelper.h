// SPDX-FileCopyrightText: (C) 2026 Deskflow Contributors
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

#pragma once

#include "platform/MSWindowsUserProcess.h"

#include <QByteArray>
#include <QString>
#include <QtCore/qt_windows.h>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>

int runWindowsFileHelper();

// The desktop event thread never waits for Explorer to render a CF_HDROP,
// for a clipboard lock or for the user process to start.
class MSWindowsFileMonitor final
{
public:
  static constexpr UINT updated = WM_APP + 0x317;
  struct Result
  {
    DWORD sequence = 0;
    quint32 count = 0;
    QByteArray key;
  };

  explicit MSWindowsFileMonitor(HWND window);
  ~MSWindowsFileMonitor();
  std::optional<Result> lookup(DWORD sequence);

private:
  void run();
  HWND m_window;
  std::mutex m_mutex;
  std::condition_variable m_changed;
  DWORD m_requested = 0;
  Result m_result;
  std::atomic_bool m_stopping{false};
  std::thread m_worker;
};

// Used only by a sending job, independently of clipboard notifications.
class MSWindowsFileReader final
{
public:
  MSWindowsFileReader(const QByteArray &key, const std::atomic_bool &cancelled);
  bool next(QByteArray &frame);
  bool done() const { return m_done; }
  qint64 transferred() const { return m_transferred; }
  qint64 total() const { return m_total; }
  QString error() const { return m_error; }

private:
  MSWindowsUserProcess m_child;
  const std::atomic_bool &m_cancelled;
  QString m_error;
  bool m_done = false;
  qint64 m_transferred = 0, m_total = 0;
};
