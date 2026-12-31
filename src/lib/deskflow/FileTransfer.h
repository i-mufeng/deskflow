// SPDX-FileCopyrightText: (C) 2026 Deskflow Contributors
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

#pragma once

#include "deskflow/OptionTypes.h"

#include <QByteArray>
#include <QStringList>
#include <memory>
#include <string>

class IEventQueue;
namespace deskflow {
class IStream;
}

namespace FileTransfer {
void start();
void stop();

// Called on the core event thread when native clipboard ownership changes.
bool available();
void localChange(bool files);
bool localFiles();

// Native clipboard adapters. File paths are never serialized here.
std::string offer(const QStringList &absolutePaths);
#ifdef Q_OS_WIN
std::string offerUserFiles(const QByteArray &key, quint32 count);
#endif
bool valid(const std::string &token);
void accept(const std::string &token);

struct Link;
class Channel
{
public:
  Channel(IEventQueue *events, deskflow::IStream *stream, bool server);
  ~Channel();
  Channel(const Channel &) = delete;
  Channel &operator=(const Channel &) = delete;

  bool configure(const OptionsList &options);
  bool receive();

private:
  std::shared_ptr<Link> m_link;
};
} // namespace FileTransfer
