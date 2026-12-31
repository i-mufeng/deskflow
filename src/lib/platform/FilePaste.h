// SPDX-FileCopyrightText: (C) 2026 Deskflow Contributors
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

#pragma once

#include <QByteArray>
#include <QStringList>
#include <functional>

// All calls run on the QApplication thread. Never consume an ordinary paste.
namespace FilePaste {
void arm(const QByteArray &token, std::function<void()> paste);
void disarm();
bool current(const QByteArray &token);
bool sourceCurrent(const QStringList &absolutePaths);
bool publish(const QByteArray &token, const QStringList &absolutePaths);
} // namespace FilePaste
