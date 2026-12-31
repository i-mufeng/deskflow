/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Deskflow Contributors
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "deskflow/FileStream.h"

#include <QDir>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <QTest>
#include <QtEndian>

#ifndef Q_OS_WIN
#include <unistd.h>
#endif

namespace {
QByteArray metadata(char type, quint32 number, qint64 size, const QByteArray &name = {})
{
  QByteArray frame(13, '\0');
  frame[0] = type;
  qToBigEndian(number, frame.data() + 1);
  qToBigEndian(size, frame.data() + 5);
  return frame + name;
}

void writeFile(const QString &path, const QByteArray &contents)
{
  QFile file(path);
  QVERIFY(file.open(QIODevice::WriteOnly));
  QCOMPARE(file.write(contents), contents.size());
}
} // namespace

class FileStreamTests : public QObject
{
  Q_OBJECT

private Q_SLOTS:
  void multipleFilesAndDirectories()
  {
    QTemporaryDir source;
    QTemporaryDir target;
    QVERIFY(source.isValid() && target.isValid());
    const auto folder = QStringLiteral("folder \u6587\u4ef6");
    const auto child = folder + QStringLiteral("/sub/\u96ea.bin");
    QVERIFY(QDir(source.path()).mkpath(folder + "/sub/empty"));
    QByteArray data(3 * FileSender::MaxFrame + 180, '\0');
    for (int i = 0; i < data.size(); ++i) {
      data[i] = static_cast<char>(i % 256);
    }
    writeFile(source.filePath(child), data);
    writeFile(source.filePath("empty.txt"), {});
    writeFile(source.filePath(folder + "/.hidden"), "hidden");

    FileSender sender({source.filePath(folder), source.filePath("empty.txt")});
    FileReceiver receiver(target.path());
    QByteArray frame;
    int count = 0;
    while (!sender.done()) {
      QVERIFY(++count < 30);
      QVERIFY2(sender.next(frame), qPrintable(sender.error()));
      QVERIFY(!frame.isEmpty() && frame.size() <= 65536);
      QVERIFY(!frame.contains(source.path().toUtf8()));
      QVERIFY(receiver.paths().isEmpty());
      QVERIFY2(receiver.consume(frame), qPrintable(receiver.error()));
      QCOMPARE(sender.total(), data.size() + 6);
      QCOMPARE(receiver.total(), sender.total());
      QCOMPARE(receiver.transferred(), sender.transferred());
    }
    QVERIFY(receiver.done());
    QCOMPARE(receiver.transferred(), receiver.total());
    QCOMPARE(receiver.paths().size(), 2);
    QCOMPARE(QFileInfo(receiver.paths().at(0)), QFileInfo(target.filePath(folder)));
    QCOMPARE(QFileInfo(receiver.paths().at(1)), QFileInfo(target.filePath("empty.txt")));
    QVERIFY(QFileInfo(target.filePath(folder + "/sub/empty")).isDir());
    QVERIFY(QFileInfo(target.filePath("empty.txt")).isFile());
    QCOMPARE(QFileInfo(target.filePath("empty.txt")).size(), 0);
    QCOMPARE(QFileInfo(target.filePath(folder + "/.hidden")).size(), 6);
    QFile received(target.filePath(child));
    QVERIFY(received.open(QIODevice::ReadOnly));
    QCOMPARE(received.readAll(), data);
    QVERIFY(!sender.next(frame));
    QVERIFY(!receiver.consume("Bextra"));
  }

  void zeroByteTransfer()
  {
    QTemporaryDir source;
    QTemporaryDir target;
    QVERIFY(source.isValid() && target.isValid());
    writeFile(source.filePath("empty"), {});
    FileSender sender({source.filePath("empty")});
    FileReceiver receiver(target.path());
    for (int i = 0; i < 3; ++i) {
      QByteArray frame;
      QVERIFY2(sender.next(frame), qPrintable(sender.error()));
      QVERIFY2(receiver.consume(frame), qPrintable(receiver.error()));
    }
    QVERIFY(sender.done() && receiver.done());
    QCOMPARE(receiver.total(), 0);
    QCOMPARE(receiver.paths().size(), 1);
  }

  void sizesDoNotWrapAtFourGiB()
  {
    QTemporaryDir target;
    QVERIFY(target.isValid());
    constexpr qint64 bytes = (1LL << 32) + 1;
    FileReceiver receiver(target.path());
    const auto available = QStorageInfo(target.path()).bytesAvailable();
    if (available >= 0 && available < bytes) {
      QVERIFY(!receiver.consume(metadata('H', 1, bytes)));
      return;
    }
    QVERIFY(receiver.consume(metadata('H', 1, bytes)));
    QCOMPARE(receiver.total(), bytes);
    QVERIFY(receiver.consume(metadata('F', 0, bytes, "large")));
    QVERIFY(receiver.consume("Ba"));
    QVERIFY(receiver.consume("Bb"));
    QCOMPARE(receiver.transferred(), 2);
    QVERIFY(receiver.paths().isEmpty());
  }

  void malformedEntries()
  {
    const QList<QByteArray> badNames{
        "", ".", "..", "../outside", "a/../b", "/tmp", "a\\b", "C:bad", "X.txt:stream", "foo.", "space ",
        "CON", "NUL.txt", "com1", "LPT9.TXT", "a\nb", QByteArray("a\0b", 3), QByteArray("\xc0\xaf", 2),
        QByteArray(256, 'x')
    };
    for (const auto &name : badNames) {
      QTemporaryDir target;
      QVERIFY(target.isValid());
      FileReceiver receiver(target.path());
      QVERIFY(receiver.consume(metadata('H', 1, 0)));
      QVERIFY2(!receiver.consume(metadata('F', 0, 0, name)), name.constData());
      QVERIFY(!receiver.error().isEmpty());
      QVERIFY(receiver.paths().isEmpty());
      QVERIFY(QDir(target.path()).isEmpty(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot));
    }
  }

  void malformedFrames()
  {
    const QList<QByteArray> bad{
        {}, "H", QByteArray(65537, 'B'), metadata('H', 0, 0), metadata('H', 100001, 0),
        metadata('H', 1, -1), metadata('H', 1, 1LL << 60), metadata('F', 0, 0, "test")
    };
    for (const auto &frame : bad) {
      QTemporaryDir target;
      FileReceiver receiver(target.path());
      QVERIFY(!receiver.consume(frame));
      QVERIFY(!receiver.consume(metadata('H', 1, 0)));
    }
    const QList<QByteArray> outOfOrder{
        "B", "X", "Z", metadata('D', 0, 1, "bad"), metadata('F', 9, 0, "bad"),
        metadata('F', 0, -1, "bad"), metadata('F', 0, 2, "bad")
    };
    for (const auto &frame : outOfOrder) {
      QTemporaryDir target;
      FileReceiver receiver(target.path());
      QVERIFY(receiver.consume(metadata('H', 1, 1)));
      QVERIFY(!receiver.consume(frame));
      QVERIFY(!receiver.done());
    }
  }

  void incompleteAndCorrupted()
  {
    QTemporaryDir source;
    QVERIFY(source.isValid());
    writeFile(source.filePath("data"), "abcd");
    FileSender sender({source.filePath("data")});
    QByteArray h, f, b, z;
    QVERIFY(sender.next(h) && sender.next(f) && sender.next(b) && sender.next(z));
    QVERIFY(sender.done());
    const QList<QByteArray> invalid{"B", "Babcde", z, f};
    for (const auto &frame : invalid) {
      QTemporaryDir target;
      FileReceiver receiver(target.path());
      QVERIFY(receiver.consume(h) && receiver.consume(f));
      QVERIFY(!receiver.consume(frame));
      QVERIFY(receiver.paths().isEmpty());
    }
    QTemporaryDir target;
    FileReceiver receiver(target.path());
    QVERIFY(receiver.consume(h) && receiver.consume(f));
    b[1] = 'X';
    QVERIFY(receiver.consume(b));
    QVERIFY(!receiver.consume(z));
    QVERIFY(!receiver.done());
    QVERIFY(receiver.paths().isEmpty());
  }

  void neverOverwrite()
  {
    QTemporaryDir target;
    QVERIFY(target.isValid());
    FileReceiver receiver(target.path());
    QVERIFY(receiver.consume(metadata('H', 2, 1)));
    QVERIFY(receiver.consume(metadata('F', 0, 1, "same")));
    QVERIFY(receiver.consume("Ba"));
    QVERIFY(!receiver.consume(metadata('F', 0, 0, "same")));
    FileReceiver another(target.path());
    QVERIFY(!another.error().isEmpty());
    QFile file(target.filePath("same"));
    QVERIFY(file.open(QIODevice::ReadOnly));
    QCOMPARE(file.readAll(), "a");
  }

  void cancellationAndSourceChanges()
  {
    QTemporaryDir source;
    QVERIFY(source.isValid());
    auto path = source.filePath("change");
    writeFile(path, "one");
    bool cancel = false;
    FileSender sender({path}, [&cancel] { return cancel; });
    QByteArray frame;
    QVERIFY(sender.next(frame));
    cancel = true;
    QVERIFY(!sender.next(frame));
    QVERIFY(!sender.error().isEmpty());
    FileSender changed({path});
    QVERIFY(changed.next(frame));
    writeFile(path, "longer");
    QVERIFY(!changed.next(frame));
    QVERIFY(!changed.done());
    QVERIFY(!changed.error().isEmpty());
  }

#ifndef Q_OS_WIN
  void noLinkTraversal()
  {
    QTemporaryDir source;
    QTemporaryDir other;
    QVERIFY(source.isValid() && other.isValid());
    const auto file = source.filePath("original");
    writeFile(file, "1234");
    const auto replacement = other.filePath("other");
    writeFile(replacement, "5678");
    FileSender sender({file});
    QByteArray frame;
    QVERIFY(sender.next(frame));
    QVERIFY(QFile::remove(file));
    QVERIFY(::symlink(QFile::encodeName(replacement).constData(), QFile::encodeName(file).constData()) == 0);
    QVERIFY(!sender.next(frame));
    FileSender folder({source.path()});
    QVERIFY(!folder.next(frame));
  }
#endif
};

QTEST_APPLESS_MAIN(FileStreamTests)
#include "FileStreamTests.moc"
