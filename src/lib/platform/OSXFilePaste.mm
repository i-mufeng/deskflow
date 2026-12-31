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
#include <utility>

namespace {
// Accessed exclusively on the Qt main run loop, including the Quartz tap.
struct FinderTarget
{
  pid_t pid = 0;
  std::shared_ptr<const void> window;
  std::shared_ptr<const void> document;
};

struct PasteState
{
  QByteArray token;
  std::function<void()> paste;
  CFMachPortRef tap = nullptr;
  CFRunLoopSourceRef source = nullptr;
  FinderTarget target;
};
PasteState state;

pid_t frontFinder()
{
  NSRunningApplication *app = NSWorkspace.sharedWorkspace.frontmostApplication;
  return [app.bundleIdentifier isEqualToString:@"com.apple.finder"] ? app.processIdentifier : 0;
}

FinderTarget focusedTarget(pid_t pid)
{
  AXUIElementRef app = AXUIElementCreateApplication(pid);
  if (!app)
    return {};
  const auto release = qScopeGuard([app] { CFRelease(app); });
  AXUIElementSetMessagingTimeout(app, 0.2f);
  CFTypeRef window = nullptr;
  const auto error = AXUIElementCopyAttributeValue(app, kAXFocusedWindowAttribute, &window);
  if (error == kAXErrorNoValue)
    return {pid, {}, {}}; // Finder desktop
  if (error != kAXErrorSuccess || !window)
    return {};

  FinderTarget result;
  result.window.reset(window, CFRelease);
  auto element = static_cast<AXUIElementRef>(window);
  AXUIElementSetMessagingTimeout(element, 0.2f);
  CFTypeRef document = nullptr;
  // Also detect a tab or directory change in the same Finder window.
  if (AXUIElementCopyAttributeValue(element, kAXDocumentAttribute, &document) != kAXErrorSuccess)
    AXUIElementCopyAttributeValue(element, kAXTitleAttribute, &document);
  if (document) {
    result.document.reset(document, CFRelease);
    result.pid = pid;
  }
  return result;
}

bool stillFocused(const FinderTarget &target)
{
  if (!target.pid || target.pid != frontFinder())
    return false;
  const auto now = focusedTarget(target.pid);
  if (now.pid != target.pid || bool(now.window) != bool(target.window))
    return false;
  return !now.window ||
         (CFEqual(now.window.get(), target.window.get()) && CFEqual(now.document.get(), target.document.get()));
}

CGEventRef onKey(CGEventTapProxy, CGEventType type, CGEventRef event, void *)
{
  if (type == kCGEventTapDisabledByTimeout && state.tap) {
    CGEventTapEnable(state.tap, true);
    return event;
  }
  const auto modifiers = kCGEventFlagMaskCommand | kCGEventFlagMaskAlternate |
                         kCGEventFlagMaskControl | kCGEventFlagMaskShift;
  if (type != kCGEventKeyDown || CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode) != kVK_ANSI_V ||
      (CGEventGetFlags(event) & modifiers) != kCGEventFlagMaskCommand)
    return event;

  @autoreleasepool {
    const pid_t pid = frontFinder();
    if (!pid || !FilePaste::current(state.token))
      return event;
    if (state.paste && !CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat)) {
      // AX lookups and file requests must not block the keyboard event tap.
      auto start = [pid, token = state.token, paste = std::exchange(state.paste, {})] {
        if (token != state.token || !FilePaste::current(token))
          return;
        state.target = pid == frontFinder() ? focusedTarget(pid) : FinderTarget{};
        paste();
      };
      QMetaObject::invokeMethod(QCoreApplication::instance(), std::move(start), Qt::QueuedConnection);
    }
    return nullptr;
  }
}

void pasteToFinder(pid_t pid)
{
  // Target Finder directly. Posting globally can paste into another app if
  // the user changes focus while these events are in transit.
  for (const bool down : {true, false}) {
    CGEventRef key = CGEventCreateKeyboardEvent(nullptr, kVK_ANSI_V, down);
    if (key) {
      CGEventSetFlags(key, kCGEventFlagMaskCommand);
      CGEventPostToPid(pid, key);
      CFRelease(key);
    }
  }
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
  state.tap = CGEventTapCreate(
      kCGSessionEventTap, kCGTailAppendEventTap, kCGEventTapOptionDefault, CGEventMaskBit(kCGEventKeyDown), onKey, nullptr
  );
  if (state.tap)
    state.source = CFMachPortCreateRunLoopSource(nullptr, state.tap, 0);
  if (!state.source) {
    LOG_WARN("Finder file paste requires Accessibility permission for Deskflow");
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
    if (stillFocused(state.target) && board.changeCount == change && frontFinder() == state.target.pid)
      pasteToFinder(state.target.pid);
    else
      LOG_INFO("Finder target changed; files are ready to paste manually");
    return true;
  }
}
} // namespace FilePaste
