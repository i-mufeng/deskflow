/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Deskflow Contributors
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "platform/FilePaste.h"

#include "base/Log.h"
#include "platform/MSWindowsClipboard.h"
#include "platform/MSWindowsHook.h"

#include <QCoreApplication>
#include <QDir>
#include <QScopeGuard>
#include <QTimer>

#include <ShlObj.h>

#include <cstring>
#include <utility>

namespace {
// WH_KEYBOARD_LL executes on the installing thread, here the Qt main thread.
// Do not open the clipboard, perform I/O or call the transfer engine inside it.
struct PasteState
{
  HHOOK hook = nullptr;
  QByteArray token;
  std::function<void()> request;
  HWND target = nullptr;
  QString title;
};
PasteState state;

QString windowTitle(HWND window)
{
  wchar_t title[1024]{};
  const int count = GetWindowTextW(window, title, 1024);
  return QString::fromWCharArray(title, count);
}

bool pressed(int key)
{
  return (GetAsyncKeyState(key) & 0x8000) != 0;
}

bool extraModifiers()
{
  return pressed(VK_MENU) || pressed(VK_SHIFT) || pressed(VK_LWIN) || pressed(VK_RWIN);
}

// Limit automatic pasting to Explorer windows and the desktop. Avoid the
// address bar, search box and rename controls.
bool isExplorer(HWND window)
{
  if (!window || window != GetForegroundWindow() || MSWindowsHook::isRelaying()) {
    return false;
  }
  wchar_t name[128]{};
  if (!GetClassNameW(window, name, 128) ||
      (wcscmp(name, L"CabinetWClass") && wcscmp(name, L"ExploreWClass") && wcscmp(name, L"Progman") &&
       wcscmp(name, L"WorkerW"))) {
    return false;
  }
  GUITHREADINFO gui{sizeof(GUITHREADINFO)};
  if (GetGUIThreadInfo(0, &gui) && gui.hwndFocus && GetClassNameW(gui.hwndFocus, name, 128) &&
      (!_wcsicmp(name, L"Edit") || !_wcsnicmp(name, L"RichEdit", 8))) {
    return false;
  }
  DWORD pid = 0;
  GetWindowThreadProcessId(window, &pid);
  const auto process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!process) {
    return false;
  }
  const auto close = qScopeGuard([process] { CloseHandle(process); });
  wchar_t path[MAX_PATH]{}, windows[MAX_PATH]{};
  DWORD length = MAX_PATH;
  const auto size = GetWindowsDirectoryW(windows, MAX_PATH);
  return size && size < MAX_PATH && QueryFullProcessImageNameW(process, 0, path, &length) &&
         QString::fromWCharArray(path).compare(
             QString::fromWCharArray(windows) + QStringLiteral("\\explorer.exe"), Qt::CaseInsensitive
         ) == 0;
}

LRESULT CALLBACK onKey(int code, WPARAM message, LPARAM data)
{
  if (code == HC_ACTION && message == WM_KEYDOWN && reinterpret_cast<KBDLLHOOKSTRUCT *>(data)->vkCode == 'V' &&
      state.request && !state.target && !MSWindowsHook::isRelaying() && pressed(VK_CONTROL) && !extraModifiers()) {
    const auto window = GetForegroundWindow();
    QMetaObject::invokeMethod(
        QCoreApplication::instance(),
        [window, token = state.token] {
          if (state.request && !state.target && state.token == token && isExplorer(window) && FilePaste::current(token)) {
            state.target = window;
            state.title = windowTitle(window);
            auto request = state.request;
            request();
          }
        },
        Qt::QueuedConnection
    );
  }
  // The pending clipboard contains only private data. Pass the original
  // shortcut through so normal typing is unaffected if the offer went stale.
  return CallNextHookEx(nullptr, code, message, data);
}

// Wait for release of the original shortcut before issuing a native paste.
// If focus or clipboard contents changed, leave the files ready for a manual
// paste instead of injecting keystrokes into another application.
void replay(HWND window, const QString &title, DWORD sequence, int retries)
{
  if (!isExplorer(window) || title != windowTitle(window) || !sequence || sequence != GetClipboardSequenceNumber() ||
      extraModifiers()) {
    return;
  }
  if (pressed('V') || pressed(VK_CONTROL)) {
    if (retries > 0) {
      QTimer::singleShot(50, QCoreApplication::instance(), [=] { replay(window, title, sequence, retries - 1); });
    }
    return;
  }
  INPUT keys[4]{};
  for (auto &key : keys) {
    key.type = INPUT_KEYBOARD;
  }
  keys[0].ki.wVk = keys[3].ki.wVk = VK_CONTROL;
  keys[1].ki.wVk = keys[2].ki.wVk = 'V';
  keys[2].ki.dwFlags = keys[3].ki.dwFlags = KEYEVENTF_KEYUP;
  if (SendInput(4, keys, sizeof(INPUT)) != 4) {
    LOG_WARN("file clipboard ready, automatic paste failed");
  }
}

HGLOBAL makeDrop(const QStringList &paths)
{
  if (paths.isEmpty()) {
    return nullptr;
  }
  std::wstring names;
  for (const auto &path : paths) {
    if (!QDir::isAbsolutePath(path) || path.contains(QChar::Null)) {
      return nullptr;
    }
    names += QDir::toNativeSeparators(path).toStdWString();
    names.push_back(L'\0');
  }
  // CF_HDROP stores a double-NUL-terminated UTF-16 list after DROPFILES.
  const auto bytes = (names.size() + 1) * sizeof(wchar_t);
  const auto memory = GlobalAlloc(GHND, sizeof(DROPFILES) + bytes);
  if (!memory) {
    return nullptr;
  }
  auto *drop = static_cast<DROPFILES *>(GlobalLock(memory));
  if (!drop) {
    GlobalFree(memory);
    return nullptr;
  }
  drop->pFiles = sizeof(DROPFILES);
  drop->fWide = TRUE;
  std::memcpy(drop + 1, names.c_str(), bytes);
  GlobalUnlock(memory);
  return memory;
}
} // namespace

namespace FilePaste {
void arm(const QByteArray &token, std::function<void()> paste)
{
  disarm();
  state.token = token;
  state.request = std::move(paste);
  state.hook = SetWindowsHookExW(WH_KEYBOARD_LL, onKey, nullptr, 0);
  if (!state.hook) {
    LOG_WARN("unable to watch Explorer file paste (%lu)", GetLastError());
  }
}

void disarm()
{
  if (state.hook) {
    UnhookWindowsHookEx(state.hook);
  }
  state = {};
}

bool sourceCurrent(const QStringList &absolutePaths)
{
  MSWindowsClipboard clipboard(nullptr);
  if (absolutePaths.isEmpty() || !clipboard.open(0)) {
    return false;
  }
  const auto close = qScopeGuard([&clipboard] { clipboard.close(); });
  return MSWindowsClipboard::filePaths() == absolutePaths;
}

bool current(const QByteArray &token)
{
  MSWindowsClipboard clipboard(nullptr);
  if (!clipboard.open(0)) {
    return false;
  }
  const auto close = qScopeGuard([&clipboard] { clipboard.close(); });
  return MSWindowsClipboard::hasFileOffer(token);
}

bool publish(const QByteArray &token, const QStringList &absolutePaths)
{
  auto memory = makeDrop(absolutePaths);
  if (!memory) {
    return false;
  }
  auto freeDrop = qScopeGuard([memory] { GlobalFree(memory); });
  // Preserve the Deskflow owner HWND. Check the marker and replace it under
  // one clipboard lock, so a newer copy cannot be overwritten in between.
  const auto owner = GetClipboardOwner();
  MSWindowsClipboard clipboard(owner);
  if (!owner || !clipboard.open(0)) {
    return false;
  }
  {
    const auto close = qScopeGuard([&clipboard] { clipboard.close(); });
    if (owner != GetClipboardOwner() || !MSWindowsClipboard::hasFileOffer(token) || !clipboard.empty() ||
        !SetClipboardData(CF_HDROP, memory)) {
      return false;
    }
    freeDrop.dismiss();
    const auto format = RegisterClipboardFormatW(L"Preferred DropEffect");
    if (auto effect = GlobalAlloc(GHND, sizeof(DWORD))) {
      if (auto *value = static_cast<DWORD *>(GlobalLock(effect))) {
        *value = DROPEFFECT_COPY;
        GlobalUnlock(effect);
        if (format && SetClipboardData(format, effect)) {
          effect = nullptr;
        }
      }
      if (effect) {
        GlobalFree(effect);
      }
    }
  }
  const auto target = state.target;
  const auto title = state.title;
  const auto sequence = GetClipboardSequenceNumber();
  QTimer::singleShot(80, QCoreApplication::instance(), [=] { replay(target, title, sequence, 30); });
  return true;
}
} // namespace FilePaste
