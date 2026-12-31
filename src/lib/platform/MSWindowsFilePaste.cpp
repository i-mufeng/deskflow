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
#include <QCryptographicHash>
#include <QDir>
#include <QScopeGuard>
#include <QTimer>

#include <ShlObj.h>
#include <UIAutomation.h>
#include <wrl/client.h>

#include <cstring>
#include <optional>
#include <utility>

namespace {
struct Target
{
  HWND window = nullptr;
  HWND focus = nullptr;
  DWORD process = 0;
  DWORD focusProcess = 0;
  QByteArray titleHash;
  bool allowReplay = true;

  bool operator==(const Target &) const = default;
};

// WH_KEYBOARD_LL executes on the installing thread, here the Qt main thread.
// Do not open the clipboard, perform I/O or call the transfer engine inside it.
struct PasteState
{
  HHOOK hook = nullptr;
  HHOOK mouse = nullptr;
  QByteArray token;
  std::function<void()> request;
  Target target;
  bool interrupted = false;
  DWORD sequence = 0;
};
PasteState state;

void reset()
{
  if (state.hook)
    UnhookWindowsHookEx(state.hook);
  if (state.mouse)
    UnhookWindowsHookEx(state.mouse);
  state = {};
}

bool pressed(int key)
{
  return (GetAsyncKeyState(key) & 0x8000) != 0;
}

bool extraModifiers()
{
  return pressed(VK_MENU) || pressed(VK_SHIFT) || pressed(VK_LWIN) || pressed(VK_RWIN);
}

// The core can run as SYSTEM. Restrict automatic paste to applications
// belonging to the signed-in shell user, including their elevated windows.
bool userApplication(DWORD pid)
{
  DWORD session = 0, local = 0;
  if (!pid || pid == GetCurrentProcessId() || !ProcessIdToSessionId(pid, &session) || !session ||
      !ProcessIdToSessionId(GetCurrentProcessId(), &local) || session != local) {
    return false;
  }
  const auto process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!process) {
    return false;
  }
  const auto close = qScopeGuard([process] { CloseHandle(process); });
  HANDLE token = nullptr;
  if (!OpenProcessToken(process, TOKEN_QUERY, &token)) {
    return false;
  }
  const auto closeToken = qScopeGuard([token] { CloseHandle(token); });
  DWORD size = 0;
  alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
  if (!GetTokenInformation(token, TokenUser, user, sizeof(user), &size)) {
    return false;
  }
  const auto sid = reinterpret_cast<TOKEN_USER *>(user)->User.Sid;
  if (IsWellKnownSid(sid, WinLocalSystemSid) || IsWellKnownSid(sid, WinLocalServiceSid) ||
      IsWellKnownSid(sid, WinNetworkServiceSid)) {
    return false;
  }
  DWORD shellPid = 0;
  GetWindowThreadProcessId(GetShellWindow(), &shellPid);
  if (pid != shellPid) {
    const auto shell = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, shellPid);
    if (!shell)
      return false;
    const auto closeShell = qScopeGuard([shell] { CloseHandle(shell); });
    HANDLE desktop = nullptr;
    if (!OpenProcessToken(shell, TOKEN_QUERY, &desktop))
      return false;
    const auto closeDesktop = qScopeGuard([desktop] { CloseHandle(desktop); });
    alignas(TOKEN_USER) BYTE other[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
    if (!GetTokenInformation(desktop, TokenUser, other, sizeof(other), &size) ||
        !EqualSid(sid, reinterpret_cast<TOKEN_USER *>(other)->User.Sid)) {
      return false;
    }
  }
  wchar_t path[1024]{};
  DWORD length = 1024;
  if (!QueryFullProcessImageNameW(process, 0, path, &length)) {
    return false;
  }
  const auto app = QString::fromWCharArray(path, length).section(u'\\', -1).toLower();
  static const QStringList excluded{
      "cmd.exe", "powershell.exe", "powershell_ise.exe", "pwsh.exe", "conhost.exe", "openconsole.exe", "wt.exe",
      "wsl.exe", "mintty.exe", "putty.exe", "kitty.exe", "alacritty.exe", "wezterm-gui.exe", "tabby.exe",
      "warp.exe", "hyper.exe", "securecrt.exe", "xshell.exe", "mobaxterm.exe", "conemu.exe", "conemu64.exe",
      "credentialuibroker.exe", "logonui.exe", "consent.exe", "mstsc.exe", "keeper.exe", "bitwarden.exe",
      "dashlane.exe", "roboform.exe", "passwordsafe.exe", "pwsafe.exe", "enpass.exe"
  };
  return !excluded.contains(app) && !app.contains("terminal") && !app.contains("password") &&
         !app.contains("keepass") && !app.contains("lastpass") && !app.contains("nordpass") &&
         !app.contains("protonpass") && !app.contains("proton pass");
}

// A browser or Electron application can paint its own password field in an
// ordinary window. Ask only for the focused element's password flag, never
// the content of a control. A missing provider permits only manual paste.
std::optional<bool> passwordField()
{
  using Microsoft::WRL::ComPtr;
  const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  if (FAILED(init) && init != RPC_E_CHANGED_MODE)
    return std::nullopt;
  const auto uninit = qScopeGuard([init] {
    if (SUCCEEDED(init))
      CoUninitialize();
  });
  ComPtr<IUIAutomation2> automation;
  if (FAILED(CoCreateInstance(__uuidof(CUIAutomation8), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&automation))))
    return std::nullopt;
  automation->put_ConnectionTimeout(250);
  automation->put_TransactionTimeout(250);
  ComPtr<IUIAutomationElement> element;
  BOOL masked = TRUE;
  if (FAILED(automation->GetFocusedElement(&element)) || !element || FAILED(element->get_CurrentIsPassword(&masked)))
    return std::nullopt;
  return masked != FALSE;
}

Target foreground()
{
  Target target;
  target.window = GetForegroundWindow();
  GUITHREADINFO gui{sizeof(GUITHREADINFO)};
  if (!target.window || MSWindowsHook::isRelaying() || !GetGUIThreadInfo(0, &gui) || gui.hwndActive != target.window ||
      !gui.hwndFocus || (gui.hwndFocus != target.window && !IsChild(target.window, gui.hwndFocus)) ||
      (gui.flags & (GUI_INMENUMODE | GUI_INMOVESIZE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE))) {
    return {};
  }
  target.focus = gui.hwndFocus;
  GetWindowThreadProcessId(target.window, &target.process);
  GetWindowThreadProcessId(target.focus, &target.focusProcess);
  if (!userApplication(target.process) ||
      (target.focusProcess != target.process && !userApplication(target.focusProcess))) {
    return {};
  }
  wchar_t name[256]{}, focus[256]{};
  if (!GetClassNameW(target.window, name, 256) || !GetClassNameW(target.focus, focus, 256)) {
    return {};
  }
  const auto top = QString::fromWCharArray(name).toLower();
  const auto field = QString::fromWCharArray(focus).toLower();
  const bool explorer = top == "cabinetwclass" || top == "explorewclass" || top == "progman" || top == "workerw";
  if (top == "consolewindowclass" || top == "cascadia_hosting_window_class" || top == "mintty" ||
      top == "putty" || top.contains("password") || field.contains("password") || field.contains("terminal") ||
      (field.contains("edit") && (explorer || (GetWindowLongPtrW(target.focus, GWL_STYLE) & ES_PASSWORD)))) {
    return {};
  }
  wchar_t title[1024]{};
  SetLastError(ERROR_SUCCESS);
  const int count = GetWindowTextW(target.window, title, 1024);
  if ((!count && GetLastError() != ERROR_SUCCESS) || count == 1023) {
    return {};
  }
  target.titleHash = QCryptographicHash::hash(
      QByteArrayView(reinterpret_cast<const char *>(title), count * sizeof(wchar_t)), QCryptographicHash::Sha256
  );
  if (!explorer) {
    const auto masked = passwordField();
    if (masked.value_or(false))
      return {};
    target.allowReplay = masked.has_value();
  }
  if (target.window != GetForegroundWindow()) {
    return {};
  }
  return target;
}

// Only record whether something intervened. Never store key codes, mouse
// coordinates, selected text or the name of the conversation.
LRESULT CALLBACK onMouse(int code, WPARAM message, LPARAM data)
{
  if (code == HC_ACTION && state.target.window && message != WM_MOUSEMOVE)
    state.interrupted = true;
  return CallNextHookEx(nullptr, code, message, data);
}

LRESULT CALLBACK onKey(int code, WPARAM message, LPARAM data)
{
  if (code == HC_ACTION && state.target.window && (message == WM_KEYDOWN || message == WM_SYSKEYDOWN)) {
    state.interrupted = true;
  } else if (code == HC_ACTION && message == WM_KEYDOWN && reinterpret_cast<KBDLLHOOKSTRUCT *>(data)->vkCode == 'V' &&
             state.request && !MSWindowsHook::isRelaying() && pressed(VK_CONTROL) && !extraModifiers()) {
    state.target.window = GetForegroundWindow();
    state.interrupted = !state.mouse;
    QMetaObject::invokeMethod(
        QCoreApplication::instance(),
        [window = state.target.window, token = state.token] {
          const auto target = foreground();
          if (!state.request || state.token != token || state.target.window != window)
            return;
          if (!target.window || target.window != window || !FilePaste::current(token)) {
            state.target = {};
            return;
          }
          state.target = target;
          auto request = state.request;
          request();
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
void replay(DWORD sequence, int retries)
{
  if (sequence != state.sequence)
    return; // Superseded by another offer.
  const bool held = pressed('V') || pressed(VK_CONTROL);
  if (held && !state.interrupted && retries > 0) {
    QTimer::singleShot(50, QCoreApplication::instance(), [=] { replay(sequence, retries - 1); });
    return;
  }
  const auto target = state.target;
  const bool safe = !held && !state.interrupted && target.window && target.allowReplay && foreground() == target;
  if (sequence != state.sequence)
    return;
  if (!safe || state.interrupted || extraModifiers() || MSWindowsHook::isRelaying() ||
      sequence != GetClipboardSequenceNumber() || !MSWindowsClipboard::isOwnedByDeskflow() ||
      GetForegroundWindow() != target.window) {
    reset();
    LOG_INFO("file clipboard ready, automatic paste was unsafe, paste manually");
    return;
  }
  reset();
  INPUT keys[4]{};
  for (auto &key : keys) {
    key.type = INPUT_KEYBOARD;
  }
  keys[0].ki.wVk = keys[3].ki.wVk = VK_CONTROL;
  keys[1].ki.wVk = keys[2].ki.wVk = 'V';
  keys[2].ki.dwFlags = keys[3].ki.dwFlags = KEYEVENTF_KEYUP;
  if (SendInput(4, keys, sizeof(INPUT)) != 4) {
    LOG_WARN("file clipboard ready, automatic paste failed, paste manually");
  } else {
    LOG_INFO("file clipboard ready, replayed Ctrl+V");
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
  reset();
  state.token = token;
  state.request = std::move(paste);
  state.hook = SetWindowsHookExW(WH_KEYBOARD_LL, onKey, nullptr, 0);
  if (!state.hook) {
    LOG_WARN("unable to watch file paste (%lu)", GetLastError());
  } else {
    state.mouse = SetWindowsHookExW(WH_MOUSE_LL, onMouse, nullptr, 0);
  }
}

void disarm()
{
  // The engine disarms immediately after publish. Retain the interruption
  // guards until the scheduled paste to cover the final key-release delay.
  if (state.sequence) {
    state.request = {};
    state.token.clear();
  } else {
    reset();
  }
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
  const auto sequence = GetClipboardSequenceNumber();
  if (sequence && state.token == token && state.target.window) {
    state.sequence = sequence;
    QTimer::singleShot(80, QCoreApplication::instance(), [sequence] { replay(sequence, 30); });
  } else {
    LOG_INFO("file clipboard ready, paste manually");
  }
  return true;
}
} // namespace FilePaste
