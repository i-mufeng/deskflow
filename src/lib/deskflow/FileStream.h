/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Deskflow Contributors
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#pragma once

#include <QCryptographicHash>
#include <QFile>
#include <QStringList>

#include <functional>

// Single-use, worker-thread streams. Only the manifest and one file at a time
// are kept open. No absolute path is ever serialized.
class FileStreamState
{
public:
  static constexpr int MaxFrame = 64 * 1024;
  bool done() const { return m_done; }
  qint64 transferred() const { return m_transferred; }
  qint64 total() const { return m_total; }
  QString error() const { return m_error; }

protected:
  bool fail(const QString &message);
  bool rememberPath(const QString &path);
  void hashFrame(const QByteArray &frame);

  QFile m_file;
  qint64 m_remaining = 0;
  qint64 m_total = 0;
  qint64 m_transferred = 0;
  QCryptographicHash m_hash{QCryptographicHash::Sha256};
  bool m_done = false;
  QString m_error;

private:
  qsizetype m_pathChars = 0;
};

class FileSender final : public FileStreamState
{
public:
  explicit FileSender(const QStringList &paths, std::function<bool()> cancelled = {});
  // First call discovers the tree. Last successful call returns the digest.
  bool next(QByteArray &frame);

private:
  struct Entry
  {
    QString path;
    quint32 parent;
    qint64 size; // -1 for directories
  };

  bool discover();
  bool append(const QString &path, quint32 parent);

  QStringList m_roots;
  std::function<bool()> m_cancelled;
  QList<Entry> m_entries;
  qsizetype m_index = 0;
};

class FileReceiver final : public FileStreamState
{
public:
  // Caller owns this fresh, private directory and removes it on failure.
  explicit FileReceiver(const QString &emptyPrivateRoot);
  bool consume(const QByteArray &frame);
  QStringList paths() const { return m_done ? m_paths : QStringList{}; }

private:
  bool createEntry(const QByteArray &frame);
  bool finishFile();

  quint32 m_count = 0;
  QStringList m_directories;
  QStringList m_paths;
};
