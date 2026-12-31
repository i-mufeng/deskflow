// SPDX-FileCopyrightText: (C) 2026 Deskflow Contributors
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

#include "deskflow/FileProgressDialog.h"

#include <QCursor>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QLocale>
#include <QProgressBar>
#include <QPushButton>
#include <QScreen>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>

namespace {
Qt::WindowFlags progressFlags()
{
#ifdef Q_OS_MACOS
  // Deskflow's core is a background application without a Dock icon.
  // A collapsible panel always leaves a visible way to expand it again.
  return Qt::Tool | Qt::WindowDoesNotAcceptFocus | Qt::WindowStaysOnTopHint |
         Qt::CustomizeWindowHint | Qt::WindowTitleHint | Qt::WindowCloseButtonHint;
#else
  // Tool windows and non-activatable windows can disappear from the Windows
  // taskbar. A normal top-level window allows native minimize and restore.
  return Qt::Window | Qt::WindowStaysOnTopHint | Qt::CustomizeWindowHint | Qt::WindowTitleHint |
         Qt::WindowSystemMenuHint | Qt::WindowMinimizeButtonHint | Qt::WindowCloseButtonHint;
#endif
}
} // namespace

FileProgressDialog::FileProgressDialog(bool receiving) : QDialog(nullptr, progressFlags())
{
  const bool zh = QLocale::system().language() == QLocale::Chinese;
  m_caption = receiving ? (zh ? QStringLiteral("正在接收文件") : QStringLiteral("Receiving files"))
                        : (zh ? QStringLiteral("正在发送文件") : QStringLiteral("Sending files"));
  setWindowTitle(QStringLiteral("Deskflow"));
  setAttribute(Qt::WA_ShowWithoutActivating);
#ifdef Q_OS_MACOS
  setAttribute(Qt::WA_MacAlwaysShowToolWindow);
#endif
  setAttribute(Qt::WA_QuitOnClose, false);
  setWindowModality(Qt::NonModal);

  auto *layout = new QVBoxLayout(this);
  layout->setContentsMargins(16, 12, 16, 12);
  layout->setSpacing(9);
  auto *header = new QHBoxLayout;
  auto *title = new QLabel(m_caption, this);
  auto heading = title->font();
  heading.setWeight(QFont::DemiBold);
  title->setFont(heading);
  m_percent = new QLabel(this);
  m_percent->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
  m_percent->setMinimumWidth(m_percent->fontMetrics().horizontalAdvance(QStringLiteral("100%")));
  header->addWidget(title);
  header->addStretch();
  header->addWidget(m_percent);
  layout->addLayout(header);

  m_bar = new QProgressBar(this);
  m_bar->setRange(0, 0);
  m_bar->setTextVisible(false);
  m_bar->setAccessibleName(m_caption);
  m_bar->setMinimumWidth(296);
  m_bar->setFixedHeight(8);
  layout->addWidget(m_bar);

  auto *footer = new QHBoxLayout;
  m_amount = new QLabel(zh ? QStringLiteral("准备中…") : QStringLiteral("Preparing…"), this);
  const auto sample = QLocale().formattedDataSize(1023LL * 1024 * 1024, 2);
  m_amount->setMinimumWidth(m_amount->fontMetrics().horizontalAdvance(sample + " / " + sample));
  auto *cancel = new QPushButton(zh ? QStringLiteral("取消") : QStringLiteral("Cancel"), this);
  cancel->setObjectName(QStringLiteral("cancel"));
  cancel->setAutoDefault(false);
  connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
  footer->addWidget(m_amount);
  footer->addStretch();
  footer->addWidget(cancel);
  layout->addLayout(footer);

#ifdef Q_OS_MACOS
  auto *toggle = new QPushButton(zh ? QStringLiteral("收起") : QStringLiteral("Collapse"), this);
  toggle->setObjectName(QStringLiteral("collapse"));
  toggle->setAutoDefault(false);
  toggle->setCheckable(true);
  header->addWidget(toggle);
  connect(toggle, &QPushButton::toggled, this, [this, toggle, cancel, zh](bool compact) {
    toggle->setText(compact ? (zh ? QStringLiteral("展开") : QStringLiteral("Expand"))
                            : (zh ? QStringLiteral("收起") : QStringLiteral("Collapse")));
    m_amount->setVisible(!compact);
    cancel->setVisible(!compact);
    m_bar->setVisible(!compact);
    this->layout()->activate();
    place(screen());
  });
#endif

  layout->setSizeConstraint(QLayout::SetFixedSize);
  // Small transfers finish before a window is needed. This timer is never
  // restarted by progress changes or by minimizing an already visible window.
  auto *delay = new QTimer(this);
  delay->setSingleShot(true);
  connect(delay, &QTimer::timeout, this, &FileProgressDialog::present);
  connect(this, &QDialog::finished, delay, &QTimer::stop);
  delay->start(500);
}

QPoint FileProgressDialog::bottomRight(const QRect &available, const QSize &frame)
{
  constexpr int inset = 16;
  return available.topLeft() + QPoint(
      std::max(0, available.width() - frame.width() - inset),
      std::max(0, available.height() - frame.height() - inset)
  );
}

void FileProgressDialog::place(QScreen *target)
{
  if (target && !isMinimized())
    move(bottomRight(target->availableGeometry(), frameGeometry().size()));
}

void FileProgressDialog::present()
{
  auto *target = QGuiApplication::screenAt(QCursor::pos());
  if (!target)
    target = QGuiApplication::primaryScreen();
  if (target)
    setScreen(target);
  ensurePolished();
  layout()->activate();
  // Account for the native title bar before mapping the window. The first
  // show can still change the frame margins on mixed-DPI desktops.
  winId();
  place(target);
  show();
  place(target);
}

void FileProgressDialog::setProgress(qint64 bytes, qint64 total)
{
  if (total <= 0)
    return;
  const auto progress = static_cast<int>(1000.0 * std::clamp<qint64>(bytes, 0, total) / total);
  if (m_bar->maximum() != 1000)
    m_bar->setRange(0, 1000);
  m_bar->setValue(progress);
  const auto percent = QString::number(progress / 10) + '%';
  if (m_percent->text() != percent) {
    m_percent->setText(percent);
    setWindowTitle(QStringLiteral("Deskflow · %1").arg(percent));
  }
  m_amount->setText(QStringLiteral("%1 / %2").arg(QLocale().formattedDataSize(bytes), QLocale().formattedDataSize(total)));
}
