/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Deskflow Contributors
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "deskflow/FileProgressDialog.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QEvent>
#include <QLabel>
#include <QProgressBar>
#include <QPushButton>
#include <QSignalSpy>
#include <QTest>

namespace {
// A transient show followed by a hide would be invisible to isVisible().
class ShowObserver final : public QObject
{
public:
  ShowObserver() { clock.start(); }
  qint64 firstShow = -1;

protected:
  bool eventFilter(QObject *, QEvent *event) override
  {
    if (event->type() == QEvent::Show && firstShow < 0)
      firstShow = clock.elapsed();
    return false;
  }

private:
  QElapsedTimer clock;
};
} // namespace

class FileProgressDialogTests final : public QObject
{
  Q_OBJECT

private Q_SLOTS:
  void placementInLogicalCoordinates()
  {
    // Use synthetic work areas. The offscreen plugin may offer a smaller
    // logical desktop than the actual dialog at a 2x scale factor.
    const QRect left(-1920, -180, 1920, 1080);
    const QSize frame(380, 136);
    QCOMPARE(FileProgressDialog::bottomRight(left, frame), QPoint(-396, 748));

    // A 3840x2160 display at 2x exposes 1920x1080 logical pixels. Leave
    // 16 logical pixels on each edge, without scaling the coordinates again.
    const QRect highDpi(160, 90, 1920, 1080);
    const QRect placed(FileProgressDialog::bottomRight(highDpi, frame), frame);
    QCOMPARE(highDpi.right() - placed.right(), 16);
    QCOMPARE(highDpi.bottom() - placed.bottom(), 16);

    const QRect small(-340, 80, 320, 240);
    QCOMPARE(FileProgressDialog::bottomRight(small, QSize(430, 290)), small.topLeft());
    QCOMPARE(FileProgressDialog::bottomRight(small, QSize(430, 100)), QPoint(-340, 204));
    QCOMPARE(FileProgressDialog::bottomRight(small, QSize(150, 290)), QPoint(-186, 80));
  }

  void shortTransferDoesNotFlash()
  {
    ShowObserver observer;
    {
      FileProgressDialog dialog(false);
      dialog.installEventFilter(&observer);
      QVERIFY(!dialog.isVisible());
      dialog.setProgress(0, 0);
      dialog.setProgress(1, 2);
      dialog.setProgress(2, 2);
      QCoreApplication::processEvents();
      QVERIFY(!dialog.isVisible());
      // The controller destroys the progress window when the job finishes.
    }
    QTest::qWait(600);
    QCOMPARE(observer.firstShow, -1);
  }

  void delayedNonModalProgress_data()
  {
    QTest::addColumn<bool>("receiving");
    QTest::newRow("sending") << false;
    QTest::newRow("receiving") << true;
  }

  void delayedNonModalProgress()
  {
    QFETCH(bool, receiving);
    ShowObserver observer;
    FileProgressDialog dialog(receiving);
    dialog.installEventFilter(&observer);
    QSignalSpy rejected(&dialog, &QDialog::rejected);
    QVERIFY(!dialog.isVisible());
    dialog.setProgress(1LL << 32, 1LL << 34);
    QTRY_VERIFY_WITH_TIMEOUT(dialog.isVisible(), 4000);
    // Allow for Qt's coarse timer rounding and loaded CI workers.
    QVERIFY(observer.firstShow >= 450);
    QVERIFY(!dialog.isModal());
    // Offscreen QPA has no desktop window manager to report activation.
    QVERIFY(dialog.testAttribute(Qt::WA_ShowWithoutActivating) ||
            dialog.windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus));
    auto *bar = dialog.findChild<QProgressBar *>();
    QVERIFY(bar);
    QCOMPARE(bar->minimum(), 0);
    QCOMPARE(bar->maximum(), 1000);
    QCOMPARE(bar->value(), 250);
    dialog.setProgress(1LL << 34, 1LL << 34);
    QCOMPARE(bar->value(), 1000);
    QCOMPARE(rejected.count(), 0);
  }

#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
  void progressContinuesWithoutRestoringOrCancelling()
  {
    FileProgressDialog dialog(true);
    QSignalSpy rejected(&dialog, &QDialog::rejected);
    dialog.setProgress(1, 4);
    QTRY_VERIFY_WITH_TIMEOUT(dialog.isVisible(), 4000);
    auto *bar = dialog.findChild<QProgressBar *>();
    auto *cancel = dialog.findChild<QPushButton *>("cancel");
    QVERIFY(bar && bar->isVisible());
    QVERIFY(cancel && cancel->isVisible());
#ifdef Q_OS_WIN
    QVERIFY(dialog.windowFlags().testFlag(Qt::WindowMinimizeButtonHint));
    dialog.showMinimized();
    QTRY_VERIFY_WITH_TIMEOUT(dialog.isMinimized(), 2000);
#else
    auto *collapse = dialog.findChild<QPushButton *>("collapse");
    QVERIFY(collapse && collapse->isVisible());
    collapse->click();
    QVERIFY(bar->isHidden());
    QVERIFY(cancel->isHidden());
#endif

    dialog.setProgress(2, 4);
    dialog.setProgress(3, 4);
    // A restarted 500 ms show timer would unexpectedly restore the window.
    QTest::qWait(600);
    QCOMPARE(rejected.count(), 0);
    QVERIFY(dialog.windowTitle().contains(QStringLiteral("75%")));
#ifdef Q_OS_WIN
    QVERIFY(dialog.isMinimized());
    QCOMPARE(bar->value(), 750);
    dialog.showNormal();
    QTRY_VERIFY_WITH_TIMEOUT(!dialog.isMinimized(), 2000);
#else
    QVERIFY(dialog.isVisible());
    QVERIFY(collapse->isVisible());
    QVERIFY(bar->isHidden());
    QVERIFY(cancel->isHidden());
    int visibleLabels = 0;
    bool showsPercent = false;
    for (auto *label : dialog.findChildren<QLabel *>()) {
      if (label->isVisible() && !label->text().isEmpty()) {
        ++visibleLabels;
        showsPercent |= label->text() == QStringLiteral("75%");
      }
    }
    QVERIFY(visibleLabels >= 2);
    QVERIFY(showsPercent);
    collapse->click();
#endif
    QVERIFY(bar->isVisible());
    QVERIFY(cancel->isVisible());
    QCOMPARE(bar->value(), 750);
    QCOMPARE(rejected.count(), 0);
  }
#endif

  void explicitCancellation_data()
  {
    QTest::addColumn<bool>("closeWindow");
    QTest::newRow("cancel button") << false;
    QTest::newRow("close window") << true;
  }

  void explicitCancellation()
  {
    QFETCH(bool, closeWindow);
    FileProgressDialog dialog(false);
    QSignalSpy rejected(&dialog, &QDialog::rejected);
    dialog.setProgress(1, 4);
    QTRY_VERIFY_WITH_TIMEOUT(dialog.isVisible(), 4000);
    if (closeWindow) {
      dialog.close();
    } else {
      auto *cancel = dialog.findChild<QPushButton *>("cancel");
      QVERIFY(cancel && cancel->isVisible());
      cancel->click();
    }
    QCoreApplication::processEvents();
    QCOMPARE(rejected.count(), 1);
    QVERIFY(!dialog.isVisible());
  }
};

int main(int argc, char **argv)
{
  // Keep direct invocations headless too, independent of the CI environment.
  qputenv("QT_QPA_PLATFORM", "offscreen");
  qputenv("QT_SCALE_FACTOR", "2");
  QApplication app(argc, argv);
  app.setQuitOnLastWindowClosed(false);
  FileProgressDialogTests tests;
  return QTest::qExec(&tests, argc, argv);
}

#include "FileProgressDialogTests.moc"
