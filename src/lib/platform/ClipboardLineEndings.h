/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Deskflow Developers
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#pragma once

#include <string>
#include <string_view>

namespace deskflow::clipboard {

// A clipboard manager can write another platform's line endings verbatim.
// Consume CRLF as one break and preserve adjacent or trailing breaks.
inline std::string convertLineEndings(std::string_view text, std::string_view newline)
{
  std::string result;
  result.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '\r' && text[i] != '\n') {
      result += text[i];
      continue;
    }
    if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') {
      ++i;
    }
    result += newline;
  }
  return result;
}

} // namespace deskflow::clipboard
