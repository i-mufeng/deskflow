// SPDX-FileCopyrightText: (C) 2026 Deskflow Contributors
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

#pragma once

#include <QDialog>

class QLabel;
class QProgressBar;
class QScreen;

// One non-modal window per transfer. The lifetime of the transfer belongs
// to the controller, not to the visible or minimized state of this window.
class FileProgressDialog final : public QDialog
{
public:
  explicit FileProgressDialog(bool receiving);
  void setProgress(qint64 bytes, qint64 total);
  static QPoint bottomRight(const QRect &available, const QSize &frame);

private:
  void present();
  void place(QScreen *target);

  QLabel *m_percent;
  QLabel *m_amount;
  QProgressBar *m_bar;
  QString m_caption;
};
