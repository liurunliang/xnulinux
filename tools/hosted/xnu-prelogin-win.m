// SPDX-License-Identifier: GPL-2.0-only
// Clean-room AppKit helper dylib for hosted x86_64 macOS pre-login GUI sessions.
//
// On non-Apple x86_64 hardware (no Apple SMC), Apple's loginwindow cannot run
// because its __TEXT is SG_PROTECTED_VERSION_1, leaving WindowServer in its
// pre-login state (kCGSessionLoginDoneKey = 0) where untagged windows are
// rejected and HID keyboard events have no frontmost LaunchServices session.
// When loaded into unencrypted macOS AppKit apps (Finder, Terminal, TextEdit,
// Activity Monitor, Disk Utility, Preview, System Information, Stickies, Chess,
// Font Book, etc.), this helper:
//   1. Opts each NSWindow into Apple's public canBecomeVisibleWithoutLogin
//      property while preserving full native titled windows & shadows under
//      hardware-accelerated CompositorMetal.
//   2. Raises clicked windows and tracks the focused app PID in /tmp/xnu-focus-pid.
//   3. Receives forwarded keyboard events from xnu-desktop over a per-PID Unix
//      datagram socket (/tmp/xnu-kbd-<pid>.sock) and dispatches native NSEvents
//      to [NSApp sendEvent:] so full keyboard input and Cmd shortcuts work.

#import <Cocoa/Cocoa.h>
#import <objc/runtime.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static IMP g_origInitWindow = NULL;
static IMP g_origInitWindowScreen = NULL;
static IMP g_origOrderWindow = NULL;
static IMP g_origMakeKey = NULL;
static IMP g_origSetTitle = NULL;
static IMP g_origSetPolicy = NULL;
static IMP g_origSendEvent = NULL;

static int g_kbdSock = -1;
static char g_kbdSockPath[128];

typedef struct __attribute__((packed)) {
    uint32_t magic;      // 'XKBD' = 0x584B4244
    uint16_t macKeyCode; // macOS virtual keyCode (HIToolbox kVK_*)
    uint8_t isDown;      // 1 = keyDown, 0 = keyUp, 2 = flagsChanged
    uint8_t isRepeat;
    uint32_t modifiers;  // NSEventModifierFlags
    uint8_t ch;          // ASCII character (with shift/ctrl applied), 0 if none
    uint8_t chNoMod;     // Unmodified ASCII character, 0 if none
    uint16_t reserved;
} XnuKbdPacket;

static const uint32_t kXnuKbdMagic = 0x584B4244U;

static BOOL xnu_is_prelogin(void)
{
    CFDictionaryRef cur = CGSessionCopyCurrentDictionary();
    if (!cur)
        return YES;
    id done = ((__bridge NSDictionary *)cur)[@"kCGSessionLoginDoneKey"];
    BOOL pre = !done || ![done boolValue];
    CFRelease(cur);
    return pre;
}

static void xnu_claim_focus(void)
{
    char tmp[64];
    snprintf(tmp, sizeof(tmp), "/tmp/xnu-focus-pid.%d", (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) {
        char buf[32];
        int n = snprintf(buf, sizeof(buf), "%d\n", (int)getpid());
        if (n > 0)
            (void)write(fd, buf, (size_t)n);
        close(fd);
        (void)chmod(tmp, 0666);
        (void)rename(tmp, "/tmp/xnu-focus-pid");
    }
}

static BOOL xnu_is_desktop_window(NSWindow *w)
{
    if (!w)
        return NO;
    // Finder's desktop icon window sits at kCGDesktopIconWindowLevel (~-2147483623).
    return [w level] < NSNormalWindowLevel - 10;
}

static void xnu_prep_window(NSWindow *w)
{
    if (!w)
        return;
    [w setCanBecomeVisibleWithoutLogin:YES];
    if ([w level] == NSNormalWindowLevel)
        [w setLevel:NSNormalWindowLevel + 1];
}

static id xnu_initWindow(id self, SEL _cmd, NSRect rect, NSWindowStyleMask style,
                         NSBackingStoreType backing, BOOL defer)
{
    id w = ((id (*)(id, SEL, NSRect, NSWindowStyleMask, NSBackingStoreType, BOOL))g_origInitWindow)(
        self, _cmd, rect, style, backing, defer);
    xnu_prep_window((NSWindow *)w);
    return w;
}

static id xnu_initWindowScreen(id self, SEL _cmd, NSRect rect, NSWindowStyleMask style,
                               NSBackingStoreType backing, BOOL defer, NSScreen *screen)
{
    id w = ((id (*)(id, SEL, NSRect, NSWindowStyleMask, NSBackingStoreType, BOOL, NSScreen *))g_origInitWindowScreen)(
        self, _cmd, rect, style, backing, defer, screen);
    xnu_prep_window((NSWindow *)w);
    return w;
}

static void xnu_orderWindow(id self, SEL _cmd, NSWindowOrderingMode place, NSInteger otherWin)
{
    NSWindow *w = (NSWindow *)self;
    xnu_prep_window(w);
    ((void (*)(id, SEL, NSWindowOrderingMode, NSInteger))g_origOrderWindow)(self, _cmd, place, otherWin);
    if (place != NSWindowOut && !xnu_is_desktop_window(w) && [w canBecomeKeyWindow])
        xnu_claim_focus();
}

static void xnu_makeKey(id self, SEL _cmd, id sender)
{
    NSWindow *w = (NSWindow *)self;
    xnu_prep_window(w);
    if (!xnu_is_desktop_window(w)) {
        [w orderFrontRegardless];
        xnu_claim_focus();
    }
    ((void (*)(id, SEL, id))g_origMakeKey)(self, _cmd, sender);
}

static void xnu_setTitle(id self, SEL _cmd, NSString *title)
{
    if (!title)
        title = @"";
    ((void (*)(id, SEL, NSString *))g_origSetTitle)(self, _cmd, title);
}

static BOOL xnu_setPolicy(id self, SEL _cmd, NSApplicationActivationPolicy pol)
{
    (void)pol;
    return ((BOOL (*)(id, SEL, NSApplicationActivationPolicy))g_origSetPolicy)(
        self, _cmd, NSApplicationActivationPolicyAccessory);
}

static void xnu_sendEvent(id self, SEL _cmd, NSEvent *event)
{
    if (event && event.type == NSEventTypeLeftMouseDown) {
        NSWindow *w = event.window;
        if (w && !xnu_is_desktop_window(w)) {
            xnu_prep_window(w);
            [w orderFrontRegardless];
            if ([w canBecomeKeyWindow]) {
                [w makeKeyWindow];
                xnu_claim_focus();
            }
        } else if (w && xnu_is_desktop_window(w)) {
            xnu_claim_focus();
        }
    }
    ((void (*)(id, SEL, NSEvent *))g_origSendEvent)(self, _cmd, event);
}

static NSString *xnu_chars_for_packet(const XnuKbdPacket *pkt, BOOL ignoreMods)
{
    // Special keys that AppKit expects as Unicode private-use function characters
    switch (pkt->macKeyCode) {
    case 126: { unichar u = NSUpArrowFunctionKey; return [NSString stringWithCharacters:&u length:1]; }
    case 125: { unichar u = NSDownArrowFunctionKey; return [NSString stringWithCharacters:&u length:1]; }
    case 123: { unichar u = NSLeftArrowFunctionKey; return [NSString stringWithCharacters:&u length:1]; }
    case 124: { unichar u = NSRightArrowFunctionKey; return [NSString stringWithCharacters:&u length:1]; }
    case 117: { unichar u = NSDeleteFunctionKey; return [NSString stringWithCharacters:&u length:1]; }
    case 115: { unichar u = NSHomeFunctionKey; return [NSString stringWithCharacters:&u length:1]; }
    case 119: { unichar u = NSEndFunctionKey; return [NSString stringWithCharacters:&u length:1]; }
    case 116: { unichar u = NSPageUpFunctionKey; return [NSString stringWithCharacters:&u length:1]; }
    case 121: { unichar u = NSPageDownFunctionKey; return [NSString stringWithCharacters:&u length:1]; }
    case 36:
    case 76:  return @"\r";
    case 48:  return @"\t";
    case 51:  return @"\x7f";
    case 53:  return @"\x1b";
    default:  break;
    }
    uint8_t c = ignoreMods ? pkt->chNoMod : pkt->ch;
    if (!c)
        c = pkt->ch;
    if (!c)
        return @"";
    char s[2] = {(char)c, 0};
    return [NSString stringWithUTF8String:s] ?: @"";
}

static NSWindow *xnu_target_window(void)
{
    NSWindow *w = [NSApp keyWindow];
    if (w && w.isVisible && !xnu_is_desktop_window(w))
        return w;
    for (NSWindow *cand in [NSApp orderedWindows]) {
        if (cand.isVisible && !xnu_is_desktop_window(cand) && cand.canBecomeKeyWindow)
            return cand;
    }
    for (NSWindow *cand in [NSApp windows]) {
        if (cand.isVisible && !xnu_is_desktop_window(cand) && cand.canBecomeKeyWindow)
            return cand;
    }
    return w;
}

static void xnu_dispatch_kbd_packet(XnuKbdPacket pkt)
{
    if (pkt.magic != kXnuKbdMagic || !NSApp)
        return;

    NSWindow *win = xnu_target_window();
    if (win && ![win isKeyWindow] && [win canBecomeKeyWindow]) {
        [win orderFrontRegardless];
        [win makeKeyWindow];
    }

    NSEventModifierFlags mods = (NSEventModifierFlags)pkt.modifiers;
    NSEventType evType = (pkt.isDown == 2) ? NSEventTypeFlagsChanged
                       : (pkt.isDown ? NSEventTypeKeyDown : NSEventTypeKeyUp);
    NSString *chars = xnu_chars_for_packet(&pkt, NO);
    NSString *charsNoMod = xnu_chars_for_packet(&pkt, YES);
    NSInteger winNum = win ? [win windowNumber] : 0;
    NSTimeInterval ts = [[NSProcessInfo processInfo] systemUptime];
    NSEvent *ev = [NSEvent keyEventWithType:evType
                                   location:NSMakePoint(0, 0)
                              modifierFlags:mods
                                  timestamp:ts
                               windowNumber:winNum
                                    context:nil
                                 characters:chars
                charactersIgnoringModifiers:charsNoMod
                                  isARepeat:(pkt.isRepeat != 0)
                                    keyCode:pkt.macKeyCode];

    // Dispatch Cmd shortcuts through the app's real NSMenu (Finder Cmd+N,
    // Terminal Cmd+T/Cmd+N, TextEdit Cmd+S/Cmd+C/Cmd+V, etc.) first.
    if (pkt.isDown == 1 && (mods & NSEventModifierFlagCommand)) {
        if (ev && [NSApp mainMenu] && [[NSApp mainMenu] performKeyEquivalent:ev])
            return;
        uint8_t k = pkt.chNoMod;
        if (k == 'q' || k == 'Q') {
            [NSApp terminate:nil];
            return;
        }
        if (k == 'w' || k == 'W') {
            if (win)
                [win performClose:nil];
            return;
        }
        if (k == 'n' || k == 'N') {
            if ([NSApp sendAction:@selector(newDocument:) to:nil from:nil] ||
                [NSApp sendAction:@selector(newWindow:) to:nil from:nil] ||
                [NSApp sendAction:@selector(cmdNewWindow:) to:nil from:nil])
                return;
        }
        if (k == 'c' || k == 'C') { if ([NSApp sendAction:@selector(copy:) to:nil from:nil]) return; }
        if (k == 'v' || k == 'V') { if ([NSApp sendAction:@selector(paste:) to:nil from:nil]) return; }
        if (k == 'x' || k == 'X') { if ([NSApp sendAction:@selector(cut:) to:nil from:nil]) return; }
        if (k == 'a' || k == 'A') { if ([NSApp sendAction:@selector(selectAll:) to:nil from:nil]) return; }
        if (k == 'z' || k == 'Z') {
            SEL sel = (mods & NSEventModifierFlagShift) ? @selector(redo:) : @selector(undo:);
            if ([NSApp sendAction:sel to:nil from:nil]) return;
        }
    }

    if (ev)
        [NSApp sendEvent:ev];
}

static void xnu_cleanup_kbd_sock(void)
{
    if (g_kbdSock >= 0) {
        close(g_kbdSock);
        g_kbdSock = -1;
    }
    if (g_kbdSockPath[0])
        unlink(g_kbdSockPath);
}

static void xnu_start_kbd_receiver(void)
{
    snprintf(g_kbdSockPath, sizeof(g_kbdSockPath), "/tmp/xnu-kbd-%d.sock", (int)getpid());
    unlink(g_kbdSockPath);
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0)
        return;
    struct sockaddr_un sun = {};
    sun.sun_family = AF_UNIX;
    strlcpy(sun.sun_path, g_kbdSockPath, sizeof(sun.sun_path));
    if (bind(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0) {
        close(fd);
        g_kbdSockPath[0] = '\0';
        return;
    }
    (void)chmod(g_kbdSockPath, 0666);
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0)
        (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    g_kbdSock = fd;
    atexit(xnu_cleanup_kbd_sock);

    static dispatch_source_t sKbdSrc = nil;
    sKbdSrc = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0,
                                     dispatch_get_main_queue());
    if (!sKbdSrc)
        return;
    dispatch_source_set_event_handler(sKbdSrc, ^{
        for (int i = 0; i < 32; i++) {
            XnuKbdPacket pkt = {};
            ssize_t n = recv(fd, &pkt, sizeof(pkt), 0);
            if (n != (ssize_t)sizeof(pkt))
                break;
            @autoreleasepool {
                xnu_dispatch_kbd_packet(pkt);
            }
        }
    });
    dispatch_resume(sKbdSrc);
}

__attribute__((constructor))
static void xnu_prelogin_win_init(void)
{
    if (!xnu_is_prelogin())
        return;
    Class winCls = [NSWindow class];
    Method m0 = class_getInstanceMethod(winCls, @selector(initWithContentRect:styleMask:backing:defer:));
    if (m0)
        g_origInitWindow = method_setImplementation(m0, (IMP)xnu_initWindow);
    Method m0s = class_getInstanceMethod(winCls, @selector(initWithContentRect:styleMask:backing:defer:screen:));
    if (m0s)
        g_origInitWindowScreen = method_setImplementation(m0s, (IMP)xnu_initWindowScreen);
    Method m1 = class_getInstanceMethod(winCls, @selector(orderWindow:relativeTo:));
    if (m1)
        g_origOrderWindow = method_setImplementation(m1, (IMP)xnu_orderWindow);
    Method m2 = class_getInstanceMethod(winCls, @selector(makeKeyAndOrderFront:));
    if (m2)
        g_origMakeKey = method_setImplementation(m2, (IMP)xnu_makeKey);
    Method m2b = class_getInstanceMethod(winCls, @selector(setTitle:));
    if (m2b)
        g_origSetTitle = method_setImplementation(m2b, (IMP)xnu_setTitle);
    Method m3 = class_getInstanceMethod([NSApplication class], @selector(setActivationPolicy:));
    if (m3)
        g_origSetPolicy = method_setImplementation(m3, (IMP)xnu_setPolicy);
    Method m4 = class_getInstanceMethod([NSApplication class], @selector(sendEvent:));
    if (m4)
        g_origSendEvent = method_setImplementation(m4, (IMP)xnu_sendEvent);

    xnu_start_kbd_receiver();
}
