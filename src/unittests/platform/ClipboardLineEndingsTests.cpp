/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Deskflow Developers
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "platform/ClipboardLineEndings.h"

#if defined(_WIN32)
#include "platform/MSWindowsClipboardUTF16Converter.h"
#include <QScopeGuard>
#elif defined(__APPLE__)
#include "platform/OSXClipboardUTF8Converter.h"
#endif

#include <QTest>

using deskflow::clipboard::convertLineEndings;

class ClipboardLineEndingsTests : public QObject
{
  Q_OBJECT

private Q_SLOTS:
  void preservesBreaks()
  {
    QCOMPARE(convertLineEndings("", "\n"), "");
    QCOMPARE(convertLineEndings("no newline", "\r\n"), "no newline");
    QCOMPARE(convertLineEndings("\r\nA\rB\nC\r\r\n", "\n"), "\nA\nB\nC\n\n");
    QCOMPARE(convertLineEndings("A\r\n\r\nB\n\r", "\r\n"), "A\r\n\r\nB\r\n\r\n");
    QCOMPARE(convertLineEndings("A\r\n\r\nB\n\r", "\r"), "A\r\rB\r\r");
  }

  void repeatedTransfersPreserveText()
  {
    // A second sync service copies native Windows bytes directly to the Mac.
    const std::string original = "\xe7\x94\xb2\r\n\r\n\xe4\xb9\x99\r\n";
    std::string windows = original;
    for (int round = 0; round < 100; ++round) {
      const auto wire = convertLineEndings(windows, "\n");
      QCOMPARE(wire, "\xe7\x94\xb2\n\n\xe4\xb9\x99\n");
      windows = convertLineEndings(wire, "\r\n");
      QCOMPARE(windows, original);
      const auto mac = convertLineEndings(wire, "\r");
      QCOMPARE(convertLineEndings(mac, "\n"), wire);
      QCOMPARE(convertLineEndings(windows, "\r\n"), windows);
    }
  }

#if defined(_WIN32)
  void nativeWindowsText()
  {
    MSWindowsClipboardUTF16Converter converter;
    const auto handle = converter.fromIClipboard("A\r\nB\rC\n\n");
    QVERIFY(handle);
    const auto cleanup = qScopeGuard([handle] { GlobalFree(handle); });
    const auto *data = static_cast<const wchar_t *>(GlobalLock(handle));
    QVERIFY(data);
    const auto text = QString::fromWCharArray(data);
    GlobalUnlock(handle);
    QCOMPARE(text, QStringLiteral("A\r\nB\r\nC\r\n\r\n"));
    QCOMPARE(converter.toIClipboard(handle), "A\nB\nC\n\n");
  }
#elif defined(__APPLE__)
  void nativeMacText()
  {
    OSXClipboardUTF8Converter converter;
    QCOMPARE(converter.toIClipboard("A\r\nB\rC\n\n"), "A\nB\nC\n\n");
    QCOMPARE(converter.fromIClipboard("A\r\nB\rC\n\n"), "A\rB\rC\r\r");
  }
#endif
};

QTEST_APPLESS_MAIN(ClipboardLineEndingsTests)
#include "ClipboardLineEndingsTests.moc"
