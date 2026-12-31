// SPDX-FileCopyrightText: (C) 2026 Deskflow Contributors
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

#include "deskflow/WindowsFileSession.h"

#include <QtEndian>

#include <utility>

namespace {
// A local key binds the service's opaque DFF1 offer to both the contents
// and the generation of this selection. It never crosses the network.
QByteArray selectionKey(const WindowsFileSession::Selection &selection)
{
  QCryptographicHash hash(QCryptographicHash::Sha256);
  for (const auto &path : selection.paths) {
    const auto length = qToBigEndian(static_cast<quint32>(path.size()));
    hash.addData(QByteArrayView(reinterpret_cast<const char *>(&length), sizeof(length)));
    hash.addData(QByteArrayView(reinterpret_cast<const char *>(path.utf16()), path.size() * 2));
  }
  QByteArray key(4, '\0');
  qToBigEndian(selection.sequence, key.data());
  return key + hash.result();
}
} // namespace

WindowsFileSession::WindowsFileSession(std::function<Selection()> readClipboard) : m_read(std::move(readClipboard))
{
}

QByteArray WindowsFileSession::handle(const QByteArray &command)
{
  if (command == "N" && m_sender) {
    QByteArray frame;
    if (!m_sender->next(frame)) {
      m_sender.reset();
      return "E";
    }
    QByteArray result(frameHeader, '\0');
    result[0] = 'D';
    result[1] = m_sender->done() ? 1 : 0;
    qToBigEndian(m_sender->transferred(), result.data() + 2);
    qToBigEndian(m_sender->total(), result.data() + 10);
    if (m_sender->done())
      m_sender.reset();
    return result + frame;
  }

  m_sender.reset();
  const bool query = command == "Q";
  if (!query && (command.size() != 1 + keySize || command[0] != 'S'))
    return "E";
  const auto selection = m_read();
  if (selection.busy)
    return query ? "B" : "E";
  if (selection.paths.isEmpty() || !selection.sequence || selection.paths.size() > 4096)
    return query ? "-" : "E";
  const auto key = selectionKey(selection);
  if (query) {
    QByteArray result(5, '\0');
    result[0] = 'F';
    qToBigEndian(static_cast<quint32>(selection.paths.size()), result.data() + 1);
    return result + key;
  }
  if (command.sliced(1) != key)
    return "E";
  m_sender = std::make_unique<FileSender>(selection.paths);
  return "Y";
}
