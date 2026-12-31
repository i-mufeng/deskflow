/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Deskflow Contributors
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "platform/FilePaste.h"

#include "base/Log.h"
#include "platform/OSXClipboard.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QScopeGuard>

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>

#include <cstring>
#include <memory>
#include <optional>
#include <utility>

namespace {
// Accessed exclusively on the Qt main run loop, including the Quartz tap.
using Attribute = std::shared_ptr<const void>;
struct PasteTarget
{
  pid_t pid = 0;
  Attribute window;
  Attribute title;
  Attribute document;
  Attribute focus;
};

struct PasteState
{
  QByteArray token;
  std::function<void()> paste;
  CFMachPortRef tap = nullptr;
  CFRunLoopSourceRef source = nullptr;
  pid_t requested = 0;
  CGEventFlags modifiers = 0;
  bool waitingForRelease = false;
  bool interrupted = false;
  PasteTarget target;
};
PasteState state;

pid_t eligibleApp()
{
  NSRunningApplication *app = NSWorkspace.sharedWorkspace.frontmostApplication;
  NSString *bundle = app.bundleIdentifier.lowercaseString;
  if (!bundle.length || app.activationPolicy != NSApplicationActivationPolicyRegular || IsSecureEventInputEnabled())
    return 0;

  // A terminal may interpret a paste as commands. Keep these apps and
  // credential stores out of both transfer requests and automatic replay.
  for (NSString *part in @[
         @"terminal", @"iterm", @"termius", @"ghostty", @"wezterm", @"alacritty", @"kitty", @"dev.warp.",
         @"co.zeit.hyper", @"tabby", @"electerm", @"securecrt", @"windterm", @"shellfish", @"panic.prompt",
         @"password", @"keychain", @"bitwarden", @"agilebits", @"keepass", @"dashlane", @"enpass", @"lastpass",
         @"protonpass", @"proton.pass", @"passbolt", @"roboform", @"strongbox", @"keepersecurity", @"securityagent",
         @"org.deskflow."
       ]) {
    if ([bundle containsString:part])
      return 0;
  }
  return app.processIdentifier;
}

Attribute attribute(AXUIElementRef element, CFStringRef key, AXError &error)
{
  CFTypeRef value = nullptr;
  error = AXUIElementCopyAttributeValue(element, key, &value);
  return value ? Attribute(value, CFRelease) : Attribute{};
}

// nullopt rejects a sensitive destination. An empty target allows a file
// transfer but requires a second, manual paste when focus cannot be verified.
std::optional<PasteTarget> focusedTarget(pid_t pid)
{
  const bool finder =
      [NSWorkspace.sharedWorkspace.frontmostApplication.bundleIdentifier isEqualToString:@"com.apple.finder"];
  AXUIElementRef app = AXUIElementCreateApplication(pid);
  if (!app)
    return PasteTarget{};
  const auto release = qScopeGuard([app] { CFRelease(app); });
  // Initializing accessibility in Chromium and other custom UI toolkits
  // can take longer than subsequent reads. These calls run outside the tap.
  AXUIElementSetMessagingTimeout(app, 0.2f);
  AXError error;
  PasteTarget result;
  result.focus = attribute(app, kAXFocusedUIElementAttribute, error);
  if (result.focus) {
    if (CFGetTypeID(result.focus.get()) != AXUIElementGetTypeID())
      return PasteTarget{};
    const auto focus = static_cast<AXUIElementRef>(result.focus.get());
    AXUIElementSetMessagingTimeout(focus, 0.15f);
    const auto subrole = attribute(focus, kAXSubroleAttribute, error);
    if (subrole && CFEqual(subrole.get(), kAXSecureTextFieldSubrole))
      return std::nullopt;
    if (error == kAXErrorCannotComplete)
      return PasteTarget{};
  } else if (error != kAXErrorNoValue && error != kAXErrorAttributeUnsupported) {
    return PasteTarget{};
  }

  result.window = attribute(app, kAXFocusedWindowAttribute, error);
  if (finder && error == kAXErrorNoValue) {
    result.pid = pid; // Finder desktop
    return result;
  }
  if (!result.window || CFGetTypeID(result.window.get()) != AXUIElementGetTypeID())
    return PasteTarget{};
  const auto window = static_cast<AXUIElementRef>(result.window.get());
  AXUIElementSetMessagingTimeout(window, 0.15f);
  // Compare both when available: a browser tab, Finder directory or
  // conversation can change in place. Never read the editor's value.
  result.document = attribute(window, kAXDocumentAttribute, error);
  if (error == kAXErrorCannotComplete)
    return PasteTarget{};
  result.title = attribute(window, kAXTitleAttribute, error);
  if (error != kAXErrorCannotComplete && (result.document || result.title || result.focus))
    result.pid = pid;
  return result;
}

bool same(const Attribute &a, const Attribute &b)
{
  return (!a && !b) || (a && b && CFEqual(a.get(), b.get()));
}

bool stillFocused(const PasteTarget &target)
{
  if (state.interrupted || !target.pid || target.pid != eligibleApp())
    return false;
  const auto now = focusedTarget(target.pid);
  return now && now->pid == target.pid && same(now->window, target.window) && same(now->focus, target.focus) &&
         same(now->document, target.document) && same(now->title, target.title);
}

void startRequest()
{
  @autoreleasepool {
    const auto pid = state.requested;
    if (!state.paste || !pid || pid != eligibleApp() || !FilePaste::current(state.token)) {
      state.requested = 0;
      return;
    }
    const auto target = focusedTarget(pid);
    if (!target || pid != eligibleApp()) {
      state.requested = 0;
      return;
    }
    state.target = *target;
    auto paste = std::exchange(state.paste, {});
    paste();
  }
}

CGEventRef onInput(CGEventTapProxy, CGEventType type, CGEventRef event, void *)
{
  if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
    state.interrupted = true;
    if (state.waitingForRelease) {
      state.waitingForRelease = false;
      state.requested = 0;
    }
    if (type == kCGEventTapDisabledByTimeout && state.tap)
      CGEventTapEnable(state.tap, true);
    return event;
  }
  const auto modifiers = kCGEventFlagMaskCommand | kCGEventFlagMaskAlternate |
                         kCGEventFlagMaskControl | kCGEventFlagMaskShift;
  if (type == kCGEventFlagsChanged) {
    // Releasing the original Command key is expected. A new modifier
    // press, for example the start of Command+Tab, invalidates replay.
    const auto next = CGEventGetFlags(event) & modifiers;
    if (state.requested && (next & ~state.modifiers))
      state.interrupted = true;
    state.modifiers = next;
    return event;
  }
  const bool vKey = (type == kCGEventKeyDown || type == kCGEventKeyUp) &&
                    CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode) == kVK_ANSI_V;
  const bool repeat = vKey && type == kCGEventKeyDown && CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat);
  if (state.waitingForRelease && type == kCGEventKeyDown && !repeat) {
    // A screen switch can drop a key-up. Never let a later, unrelated V
    // release trigger a stale request.
    state.waitingForRelease = false;
    state.requested = 0;
  }
  if (state.requested) {
    if (state.waitingForRelease && type == kCGEventKeyUp && vKey) {
      // Wait for the original V release. The original shortcut sees only
      // the private marker. AX queries and file I/O stay out of this tap.
      state.waitingForRelease = false;
      QMetaObject::invokeMethod(QCoreApplication::instance(), [token = state.token] {
        if (token == state.token)
          startRequest();
      }, Qt::QueuedConnection);
    } else if (type != kCGEventKeyUp && !repeat) {
      // A click, scroll, or any later key may select another conversation
      // without changing the window or accessibility element.
      state.interrupted = true;
    }
    return event;
  }

  if (!state.paste || type != kCGEventKeyDown || !vKey || repeat ||
      (CGEventGetFlags(event) & modifiers) != kCGEventFlagMaskCommand)
    return event;

  @autoreleasepool {
    if (const auto pid = eligibleApp()) {
      state.requested = pid;
      state.modifiers = kCGEventFlagMaskCommand;
      state.waitingForRelease = true;
      state.interrupted = false;
    }
  }
  return event;
}

bool pasteToTarget(pid_t pid)
{
  // Target the original process directly so a global event can't reach
  // another app if the user changes focus while it's in transit.
  CGEventRef down = CGEventCreateKeyboardEvent(nullptr, kVK_ANSI_V, true);
  CGEventRef up = CGEventCreateKeyboardEvent(nullptr, kVK_ANSI_V, false);
  const bool valid = down && up;
  if (valid) {
    for (auto key : {down, up}) {
      CGEventSetFlags(key, kCGEventFlagMaskCommand);
      CGEventPostToPid(pid, key);
    }
  }
  if (down)
    CFRelease(down);
  if (up)
    CFRelease(up);
  return valid;
}
} // namespace

namespace FilePaste {
void disarm()
{
  if (state.source) {
    CFRunLoopRemoveSource(CFRunLoopGetMain(), state.source, kCFRunLoopCommonModes);
    CFRelease(state.source);
  }
  if (state.tap) {
    CFMachPortInvalidate(state.tap);
    CFRelease(state.tap);
  }
  state = {};
}

void arm(const QByteArray &token, std::function<void()> paste)
{
  disarm();
  state.token = token;
  state.paste = std::move(paste);
  // Session events include both the Mac keyboard and Deskflow's injected
  // HID events. A primary's off-screen events have already been swallowed.
  const auto mask = CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp) |
                    CGEventMaskBit(kCGEventLeftMouseDown) | CGEventMaskBit(kCGEventRightMouseDown) |
                    CGEventMaskBit(kCGEventOtherMouseDown) | CGEventMaskBit(kCGEventScrollWheel) |
                    CGEventMaskBit(kCGEventFlagsChanged);
  state.tap = CGEventTapCreate(
      kCGSessionEventTap, kCGTailAppendEventTap, kCGEventTapOptionListenOnly, mask, onInput, nullptr
  );
  if (state.tap)
    state.source = CFMachPortCreateRunLoopSource(nullptr, state.tap, 0);
  if (!state.source) {
    LOG_WARN("file paste requires permission to observe keyboard input for Deskflow");
    disarm();
    return;
  }
  CFRunLoopAddSource(CFRunLoopGetMain(), state.source, kCFRunLoopCommonModes);
  CGEventTapEnable(state.tap, true);
}

bool current(const QByteArray &token)
{
  @autoreleasepool {
    NSData *data = [NSPasteboard.generalPasteboard dataForType:(__bridge NSString *)OSXClipboard::pendingFileType()];
    const auto digest = QCryptographicHash::hash(token, QCryptographicHash::Sha256);
    return !token.isEmpty() && data.length == static_cast<NSUInteger>(digest.size()) &&
           std::memcmp(data.bytes, digest.constData(), digest.size()) == 0;
  }
}

bool sourceCurrent(const QStringList &absolutePaths)
{
  // Don't touch the core thread's Carbon pasteboard on the Qt thread.
  @autoreleasepool {
    NSPasteboard *board = NSPasteboard.generalPasteboard;
    const auto change = board.changeCount;
    NSArray<NSPasteboardItem *> *items = board.pasteboardItems;
    if (absolutePaths.isEmpty() || items.count != static_cast<NSUInteger>(absolutePaths.size()))
      return false;
    qsizetype i = 0;
    for (NSPasteboardItem *item in items) {
      NSData *url = [item dataForType:NSPasteboardTypeFileURL];
      if ([item.types containsObject:(__bridge NSString *)OSXClipboard::stagedFileType()] ||
          OSXClipboard::filePath((__bridge CFDataRef)url) != absolutePaths.at(i++))
        return false;
    }
    return board.changeCount == change;
  }
}

bool publish(const QByteArray &token, const QStringList &absolutePaths)
{
  @autoreleasepool {
    if (absolutePaths.isEmpty() || token != state.token)
      return false;
    NSMutableArray *items = [NSMutableArray arrayWithCapacity:absolutePaths.size()];
    NSData *marker = [NSData dataWithBytes:"1" length:1];
    for (const auto &path : absolutePaths) {
      NSURL *url = [NSURL fileURLWithPath:path.toNSString()];
      NSPasteboardItem *item = [[NSPasteboardItem alloc] init];
      [items addObject:item];
#if !__has_feature(objc_arc)
      [item release];
#endif
      if (![item setString:url.absoluteString forType:NSPasteboardTypeFileURL] ||
          ![item setData:marker forType:(__bridge NSString *)OSXClipboard::stagedFileType()])
        return false;
    }
    if (!current(token))
      return false;
    NSPasteboard *board = NSPasteboard.generalPasteboard;
    [board prepareForNewContentsWithOptions:NSPasteboardContentsCurrentHostOnly];
    if (![board writeObjects:items])
      return false;
    const auto change = board.changeCount;
    if (stillFocused(state.target) && board.changeCount == change && !state.interrupted &&
        eligibleApp() == state.target.pid && pasteToTarget(state.target.pid))
      LOG_INFO("file paste sent Command+V to the original target");
    else
      LOG_INFO("file paste target changed or uncertain; files are ready to paste manually");
    return true;
  }
}
} // namespace FilePaste
