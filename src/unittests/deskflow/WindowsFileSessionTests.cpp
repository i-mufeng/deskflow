/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Deskflow Contributors
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "deskflow/FileStream.h"
#include "deskflow/WindowsFileSession.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTest>
#include <QtEndian>

class WindowsFileSessionTests : public QObject
{
  Q_OBJECT

  using Selection = WindowsFileSession::Selection;
  static constexpr int offerSize = 41;
  static constexpr int framePrefix = 18;

private Q_SLOTS:
  void queryAndSelectionIdentity()
  {
    Selection local{0x01020304u, {}};
    WindowsFileSession session([&] { return local; });
    QCOMPARE(session.handle("Q"), QByteArray("-"));
    local.busy = true;
    QCOMPARE(session.handle("Q"), QByteArray("B"));

    local.busy = false;
    local.paths = {QStringLiteral("C:/test/folder \u6587\u4ef6"), QStringLiteral("C:/test/data.bin")};
    const auto offer = session.handle("Q");
    QCOMPARE(offer.size(), offerSize);
    QCOMPARE(offer.left(9), QByteArray::fromHex("460000000201020304"));
    QCOMPARE(session.handle("Q"), offer);
    WindowsFileSession other([&] { return local; });
    QCOMPARE(other.handle("Q"), offer);
    ++local.sequence;
    const auto changed = session.handle("Q");
    QCOMPARE(changed.size(), offerSize);
    QCOMPARE(changed.mid(5, 4), QByteArray::fromHex("01020305"));
    QCOMPARE(changed.mid(9), offer.mid(9));
    local.paths.swapItemsAt(0, 1);
    QVERIFY(session.handle("Q").mid(9) != offer.mid(9));
  }

  void staleOrUnavailableSelection()
  {
    const Selection original{72, {"C:/test/one.bin", "C:/test/two.bin"}};
    auto local = original;
    WindowsFileSession session([&] { return local; });
    const auto offer = session.handle("Q");
    QCOMPARE(offer.size(), offerSize);
    const auto start = QByteArray("S") + offer.mid(5);

    // Every start must re-read the selection, even in a process that
    // already answered a query. No rejected request may yield a file frame.
    const QList<Selection> stale{
        {original.sequence + 1, original.paths},
        {original.sequence, {"C:/test/one.bin", "C:/test/other.bin"}},
        {original.sequence, {"C:/test/one.bin"}},
        {original.sequence, {}},
        {original.sequence, original.paths, true}
    };
    for (const auto &selection : stale) {
      local = selection;
      QCOMPARE(session.handle(start), QByteArray("E"));
      QCOMPARE(session.handle("N"), QByteArray("E"));
      WindowsFileSession worker([&] { return local; });
      QCOMPARE(worker.handle(start), QByteArray("E"));
      QCOMPARE(worker.handle("N"), QByteArray("E"));
    }
  }

  void sequenceAndCountLimits()
  {
    Selection local{0, {"C:/test/selection.bin"}};
    WindowsFileSession session([&] { return local; });
    QCOMPARE(session.handle("Q"), QByteArray("-"));
    local.sequence = 1;
    for (int i = 1; i < 4096; ++i) {
      local.paths.append(QStringLiteral("C:/test/%1.bin").arg(i));
    }
    const auto offer = session.handle("Q");
    QCOMPARE(offer.size(), offerSize);
    QCOMPARE(offer.left(5), QByteArray::fromHex("4600001000"));
    local.paths.append(QStringLiteral("C:/test/extra.bin"));
    QCOMPARE(session.handle("Q"), QByteArray("-"));
    QCOMPARE(session.handle(QByteArray("S") + offer.mid(5)), QByteArray("E"));
    QCOMPARE(session.handle("N"), QByteArray("E"));
  }

  void invalidCommands()
  {
    const Selection local{0x12345678u, {"C:/test/source.bin"}};
    WindowsFileSession session([&] { return local; });
    const auto offer = session.handle("Q");
    QCOMPARE(offer.size(), offerSize);
    const auto start = QByteArray("S") + offer.mid(5);
    auto changed = start;
    changed[changed.size() - 1] = static_cast<char>(changed.back() ^ 1);

    const QList<QByteArray> invalid{
        {}, "?", "QQ", QByteArray("Q\0", 2), "N", "NN", "S", "Sbad", start.chopped(1), start + 'x', changed
    };
    for (const auto &command : invalid) {
      QCOMPARE(session.handle(command), QByteArray("E"));
      QCOMPARE(session.handle("N"), QByteArray("E"));
    }
    QCOMPARE(session.handle("Q"), offer);
  }

  void interruptedOrMissingSource()
  {
    QTemporaryDir source;
    QVERIFY(source.isValid());
    QFile file(source.filePath("temporary.bin"));
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write("data"), 4);
    file.close();
    const Selection local{7, {file.fileName()}};
    WindowsFileSession session([&] { return local; });
    const auto offer = session.handle("Q");
    QCOMPARE(offer.size(), offerSize);
    const auto start = QByteArray("S") + offer.mid(5);
    QCOMPARE(session.handle(start), QByteArray("Y"));
    QVERIFY(session.handle("N").startsWith('D'));
    QCOMPARE(session.handle("!"), QByteArray("E"));
    QCOMPARE(session.handle("N"), QByteArray("E"));

    QCOMPARE(session.handle(start), QByteArray("Y"));
    QVERIFY(file.remove());
    QCOMPARE(session.handle("N"), QByteArray("E"));
    QCOMPARE(session.handle("N"), QByteArray("E"));
  }

  void independentWorkerStreamsFiles()
  {
    QTemporaryDir source;
    QTemporaryDir destination;
    QVERIFY(source.isValid() && destination.isValid());
    const auto folder = QStringLiteral("folder \u6587\u4ef6");
    const auto name = folder + QStringLiteral("/sub/\u96ea.bin");
    QVERIFY(QDir(source.path()).mkpath(folder + "/sub/empty"));
    QByteArray bytes(2 * FileSender::MaxFrame + 137, '\0');
    for (qsizetype i = 0; i < bytes.size(); ++i) {
      bytes[i] = static_cast<char>(i % 256);
    }
    QFile file(source.filePath(name));
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(bytes), bytes.size());
    file.close();
    QFile empty(source.filePath("empty.txt"));
    QVERIFY(empty.open(QIODevice::WriteOnly));
    empty.close();

    const Selection local{0x10203040u, {source.filePath(folder), empty.fileName()}};
    WindowsFileSession query([&] { return local; });
    const auto offer = query.handle("Q");
    QCOMPARE(offer.size(), offerSize);
    QCOMPARE(offer.left(9), QByteArray::fromHex("460000000210203040"));

    // The worker is a new session with no prior Q, just the key supplied
    // by the controller and a fresh read of the same simulated selection.
    WindowsFileSession worker([&] { return local; });
    QCOMPARE(worker.handle(QByteArray("S") + offer.mid(5)), QByteArray("Y"));
    FileReceiver receiver(destination.path());
    int frames = 0;
    while (!receiver.done()) {
      QVERIFY(++frames <= 20);
      const auto reply = worker.handle("N");
      QVERIFY(reply.size() > framePrefix && reply.size() <= framePrefix + FileSender::MaxFrame);
      QCOMPARE(reply.at(0), 'D');
      const auto transferred = qFromBigEndian<quint64>(reply.constData() + 2);
      const auto total = qFromBigEndian<quint64>(reply.constData() + 10);
      QCOMPARE(total, static_cast<quint64>(bytes.size()));
      QVERIFY(receiver.paths().isEmpty());
      QVERIFY2(receiver.consume(reply.mid(framePrefix)), qPrintable(receiver.error()));
      QCOMPARE(transferred, static_cast<quint64>(receiver.transferred()));
      QCOMPARE(total, static_cast<quint64>(receiver.total()));
      QCOMPARE(reply.at(1), static_cast<char>(receiver.done()));
    }
    QCOMPARE(worker.handle("N"), QByteArray("E"));
    QCOMPARE(receiver.transferred(), bytes.size());
    QCOMPARE(receiver.paths().size(), 2);
    QCOMPARE(QFileInfo(receiver.paths().at(0)), QFileInfo(destination.filePath(folder)));
    QCOMPARE(QFileInfo(receiver.paths().at(1)), QFileInfo(destination.filePath("empty.txt")));
    QVERIFY(QFileInfo(destination.filePath(folder + "/sub/empty")).isDir());
    QVERIFY(QFileInfo(destination.filePath("empty.txt")).isFile());
    QCOMPARE(QFileInfo(destination.filePath("empty.txt")).size(), 0);
    QFile received(destination.filePath(name));
    QVERIFY(received.open(QIODevice::ReadOnly));
    QCOMPARE(received.readAll(), bytes);
  }
};

QTEST_APPLESS_MAIN(WindowsFileSessionTests)
#include "WindowsFileSessionTests.moc"
