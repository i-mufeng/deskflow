// SPDX-FileCopyrightText: (C) 2026 Deskflow Contributors
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

#pragma once

#include <QByteArray>
#include <atomic>
#include <memory>

// One owner thread. A failed transfer invalidates both halves of the stream.
class MSWindowsUserProcess
{
public:
  MSWindowsUserProcess();
  ~MSWindowsUserProcess();

  static bool required();
  bool start();
  bool running() const;
  bool write(const QByteArray &bytes, int timeoutMs);
  bool read(char *out, int size, int timeoutMs, const std::atomic_bool *cancelled = nullptr);
  void stop();

private:
  struct Process;
  std::unique_ptr<Process> m_process;
};
