/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Deskflow Contributors
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "base/Log.h"
#include "deskflow/Clipboard.h"
#include "deskflow/ClipboardLoopGuard.h"

#include <QTest>

using namespace std::chrono_literals;

class ClipboardLoopGuardTests : public QObject
{
  Q_OBJECT

private:
  Log m_log;
  Clipboard m_clip;
  ClipboardLoopGuard m_guard;
  const ClipboardLoopGuard::Clock::time_point m_start{};

  void copy(const std::string &text, const std::string &html = {}, const std::string &bitmap = {})
  {
    QVERIFY(m_clip.open(0));
    QVERIFY(m_clip.empty());
    m_clip.add(IClipboard::Format::Text, text);
    if (!html.empty()) {
      m_clip.add(IClipboard::Format::HTML, html);
    }
    if (!bitmap.empty()) {
      m_clip.add(IClipboard::Format::Bitmap, bitmap);
    }
    m_clip.close();
  }

private Q_SLOTS:
  void init()
  {
    m_guard.configure({kOptionClipboardSharing, 1, kOptionClipboardSharingSize, 1024});
  }

  void remoteEchoThenRealCopy()
  {
    copy("A\nB");
    m_guard.remoteWrite(&m_clip, m_start);
    m_guard.remoteWrite(&m_clip, m_start); // second protocol ID
    for (int i = 1; i <= 30; ++i) {
      QVERIFY(!m_guard.shouldReport(m_clip, m_start + std::chrono::seconds(i)));
    }
    copy("A\nC");
    QVERIFY(m_guard.shouldReport(m_clip, m_start + 31s));
    QVERIFY(!m_guard.shouldReport(m_clip, m_start + 32s));
    QVERIFY(m_guard.shouldReport(m_clip, m_start + 37s));
  }

  void ownershipChangeAllowsFreshCopy()
  {
    copy("same");
    QVERIFY(m_guard.shouldReport(m_clip, m_start));
    m_guard.remoteWrite(nullptr, m_start + 1s);
    QVERIFY(m_guard.shouldReport(m_clip, m_start + 2s));
  }

  void growthAcrossGrabsAndRecovery()
  {
    copy("A\nB");
    m_guard.remoteWrite(&m_clip, m_start);
    copy("A\n\nB");
    QVERIFY(m_guard.shouldReport(m_clip, m_start + 1s));
    m_guard.remoteWrite(nullptr, m_start + 1500ms);
    copy("A\n\n\n\nB");
    QVERIFY(!m_guard.shouldReport(m_clip, m_start + 2s));
    copy("A" + std::string(512, '\n') + "B");
    QVERIFY(!m_guard.shouldReport(m_clip, m_start + 3s));
    QVERIFY(m_guard.shouldReport(m_clip, m_start + 9s));
  }

  void repeatedGrabsWithoutPayloadAreBounded()
  {
    copy("same");
    QVERIFY(m_guard.shouldReport(m_clip, m_start));
    for (int i = 1; i <= 10; ++i) {
      const auto now = m_start + std::chrono::seconds(2 * i);
      m_guard.remoteWrite(nullptr, now);
      QCOMPARE(m_guard.shouldReport(m_clip, now), i < 5);
    }
    copy("fresh");
    QVERIFY(m_guard.shouldReport(m_clip, m_start + 21s));
  }

  void isolatedBlankLineEditsArePreserved()
  {
    copy("A\nB");
    QVERIFY(m_guard.shouldReport(m_clip, m_start));
    copy("A\n\nB");
    QVERIFY(m_guard.shouldReport(m_clip, m_start + 1s));
    copy("A\n\nB\n");
    QVERIFY(m_guard.shouldReport(m_clip, m_start + 2s));
    copy("A\nB");
    QVERIFY(m_guard.shouldReport(m_clip, m_start + 3s));
  }

  void richTextRewritesAreBounded()
  {
    for (int i = 0; i <= 6; ++i) {
      copy("hello", i % 2 ? "<b>hello</b>" : "");
      QCOMPARE(m_guard.shouldReport(m_clip, m_start + std::chrono::seconds(i)), i < 5);
    }
    // Different text must pass immediately, even with the same length.
    copy("there");
    QVERIFY(m_guard.shouldReport(m_clip, m_start + 6100ms));
  }

  void ordinaryCopiesAndImages()
  {
    for (int i = 0; i < 100; ++i) {
      copy(std::to_string(i));
      QVERIFY(m_guard.shouldReport(m_clip, m_start + std::chrono::milliseconds(i)));
    }
    copy("caption", {}, "first bitmap");
    QVERIFY(m_guard.shouldReport(m_clip, m_start + 1s));
    copy("caption", {}, "second bitmap");
    QVERIFY(m_guard.shouldReport(m_clip, m_start + 2s));
  }

  void disabledOrZeroLimitSkipsFiltering()
  {
    copy("unchanged");
    for (const OptionsList &options : {OptionsList{kOptionClipboardSharing, 0},
                                      OptionsList{kOptionClipboardSharingSize, 0}}) {
      m_guard.configure(options);
      m_guard.remoteWrite(&m_clip, m_start);
      QVERIFY(m_guard.shouldReport(m_clip, m_start + 1s));
      QVERIFY(m_guard.shouldReport(m_clip, m_start + 2s));
    }
  }
};

QTEST_APPLESS_MAIN(ClipboardLoopGuardTests)
#include "ClipboardLoopGuardTests.moc"
