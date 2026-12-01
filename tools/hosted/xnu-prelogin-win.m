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
//   2. Raises clicked windows, tracks the focused app PID in /tmp/xnu-focus-pid,
//      and exports the app's real [NSApp mainMenu] to /tmp/xnu-menu-<pid>.json
//      so xnu-desktop renders the active app's native top menu bar.
//   3. Receives forwarded keyboard events, remote menu-item invocations, raise/
//      quit commands, and Light/Dark appearance updates over /tmp/xnu-kbd-<pid>.sock.
//   4. Watches WindowServer's PID so apps exit cleanly on WindowServer restart
//      instead of lingering on a dead WindowServer port.

#import <Cocoa/Cocoa.h>
#import <objc/runtime.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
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
static char g_menuJsonPath[128];
static int g_lastAppearance = -1; // -1 unset, 0 light, 1 dark
static volatile int g_menuExportScheduled = 0;

typedef struct __attribute__((packed)) {
    uint32_t magic;      // 'XKBD' | 'XMNU' | 'XRAI'
    uint16_t macKeyCode; // kVK_* for XKBD; menuIndex for XMNU
    uint8_t isDown;      // XKBD: 1=down,0=up,2=flags; XRAI: 0=raise,1=quit,2=appearance,3=exportMenu
    uint8_t isRepeat;
    uint32_t modifiers;  // NSEventModifierFlags
    uint8_t ch;          // ASCII character (with shift/ctrl applied), 0 if none
    uint8_t chNoMod;     // Unmodified ASCII character, 0 if none
    uint16_t reserved;   // itemIndex for XMNU
} XnuKbdPacket;

static const uint32_t kXnuKbdMagic   = 0x584B4244U; // 'XKBD'
static const uint32_t kXnuMenuMagic  = 0x584D4E55U; // 'XMNU'
static const uint32_t kXnuRaiseMagic = 0x58524149U; // 'XRAI'

static pid_t xnu_find_ws_pid(void)
{
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0};
    size_t sz = 0;
    if (sysctl(mib, 4, NULL, &sz, NULL, 0) != 0 || sz == 0)
        return 0;
    struct kinfo_proc *procs = (struct kinfo_proc *)malloc(sz);
    if (!procs)
        return 0;
    pid_t found = 0;
    if (sysctl(mib, 4, procs, &sz, NULL, 0) == 0) {
        size_t n = sz / sizeof(struct kinfo_proc);
        for (size_t i = 0; i < n; i++) {
            if (strcmp(procs[i].kp_proc.p_comm, "WindowServer") == 0) {
                found = procs[i].kp_proc.p_pid;
                break;
            }
        }
    }
    free(procs);
    return found;
}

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

static BOOL xnu_is_desktop_window(NSWindow *w)
{
    if (!w)
        return NO;
    // Finder's desktop icon window sits at kCGDesktopIconWindowLevel (~-2147483623).
    return [w level] < NSNormalWindowLevel - 10;
}

static void xnu_sync_appearance(void)
{
    if (!NSApp)
        return;
    FILE *f = fopen("/tmp/xnu-appearance", "r");
    if (!f)
        return;
    char buf[32] = {};
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (n == 0)
        return;
    int want = (strncmp(buf, "dark", 4) == 0) ? 1 : 0;
    if (want == g_lastAppearance)
        return;
    g_lastAppearance = want;
    NSAppearanceName name = want ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua;
    [NSApp setAppearance:[NSAppearance appearanceNamed:name]];
}

static void xnu_export_main_menu(BOOL allowDelegateUpdate)
{
    if (!NSApp || ![NSApp isRunning] || [NSApp modalWindow] != nil)
        return;
    NSMenu *mainMenu = [NSApp mainMenu];
    if (!mainMenu || mainMenu.itemArray.count == 0)
        return;

    NSString *appName = [[NSRunningApplication currentApplication] localizedName];
    if (!appName.length)
        appName = [[NSProcessInfo processInfo] processName] ?: @"App";

    NSMutableArray *menusArr = [NSMutableArray array];
    NSArray<NSMenuItem *> *topItems = mainMenu.itemArray;
    for (NSUInteger i = 0; i < topItems.count && i < 12; i++) {
        NSMenuItem *top = topItems[i];
        if (top.isHidden || !top.submenu)
            continue;
        NSMenu *sub = top.submenu;
        // Let dynamic menus update only when explicitly requested on a clean runloop turn
        if (allowDelegateUpdate && [sub.delegate respondsToSelector:@selector(menuNeedsUpdate:)]) {
            @try {
                [sub.delegate menuNeedsUpdate:sub];
            } @catch (NSException *ex) {
                (void)ex;
            }
        }
        NSString *title = sub.title.length ? sub.title : top.title;
        if (i == 0) {
            // macOS always displays the localized app name for menu index 0
            // (e.g., Terminal's nib names menu 0 "Terminal 2").
            title = appName;
        }
        if (!title.length)
            continue;

        NSMutableArray *itemsArr = [NSMutableArray array];
        NSArray<NSMenuItem *> *subItems = sub.itemArray;
        for (NSUInteger j = 0; j < subItems.count && j < 40; j++) {
            NSMenuItem *it = subItems[j];
            if (it.isHidden)
                continue;
            if (it.isSeparatorItem) {
                [itemsArr addObject:@{@"idx": @(j), @"sep": @YES}];
                continue;
            }
            NSString *itTitle = it.title ?: @"";
            if (!itTitle.length)
                continue;
            NSString *ke = it.keyEquivalent ?: @"";
            NSUInteger km = (NSUInteger)it.keyEquivalentModifierMask;
            BOOL enabled = it.isEnabled;
            [itemsArr addObject:@{
                @"idx": @(j),
                @"title": itTitle,
                @"key": ke,
                @"mods": @(km),
                @"enabled": @(enabled),
            }];
        }
        if (itemsArr.count > 0) {
            [menusArr addObject:@{
                @"idx": @(i),
                @"title": title,
                @"items": itemsArr,
            }];
        }
    }

    if (menusArr.count == 0)
        return;

    NSDictionary *payload = @{
        @"pid": @((int)getpid()),
        @"app": appName,
        @"menus": menusArr,
    };
    NSData *json = [NSJSONSerialization dataWithJSONObject:payload options:0 error:nil];
    if (!json)
        return;

    if (!g_menuJsonPath[0])
        snprintf(g_menuJsonPath, sizeof(g_menuJsonPath), "/tmp/xnu-menu-%d.json", (int)getpid());
    char tmp[160];
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_menuJsonPath);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) {
        (void)write(fd, json.bytes, json.length);
        close(fd);
        (void)chmod(tmp, 0666);
        (void)rename(tmp, g_menuJsonPath);
    }
}

static void xnu_schedule_menu_sync(BOOL allowDelegateUpdate)
{
    if (g_menuExportScheduled)
        return;
    g_menuExportScheduled = 1;
    dispatch_async(dispatch_get_main_queue(), ^{
        g_menuExportScheduled = 0;
        xnu_sync_appearance();
        xnu_export_main_menu(allowDelegateUpdate);
    });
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
    // Defer menu export & appearance sync off orderWindow:/sendEvent: call stacks
    // so we never re-enter Finder/AppKit window delegates mid-transition.
    xnu_schedule_menu_sync(NO);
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

static void xnu_trigger_new_window(void)
{
    NSTimeInterval ts = [[NSProcessInfo processInfo] systemUptime];
    NSEvent *ev = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                   location:NSMakePoint(0, 0)
                              modifierFlags:NSEventModifierFlagCommand
                                  timestamp:ts
                               windowNumber:0
                                    context:nil
                                 characters:@"n"
                charactersIgnoringModifiers:@"n"
                                  isARepeat:NO
                                    keyCode:45];
    if (ev && [NSApp mainMenu] && [[NSApp mainMenu] performKeyEquivalent:ev])
        return;
    if (![NSApp sendAction:@selector(newDocument:) to:nil from:nil] &&
        ![NSApp sendAction:@selector(newWindow:) to:nil from:nil]) {
        [NSApp sendAction:@selector(cmdNewWindow:) to:nil from:nil];
    }
}

static void xnu_dispatch_packet(XnuKbdPacket pkt)
{
    if (!NSApp)
        return;

    if (pkt.magic == kXnuRaiseMagic) {
        if (pkt.isDown == 1) {
            [NSApp terminate:nil];
            return;
        }
        if (pkt.isDown == 2) {
            xnu_sync_appearance();
            return;
        }
        if (pkt.isDown == 3) {
            xnu_export_main_menu(YES);
            return;
        }
        // Raise & focus normal windows (deminiaturize if minimized; open new if none visible)
        [NSApp unhideWithoutActivation];
        NSWindow *front = nil;
        for (NSWindow *w in [NSApp windows]) {
            if (xnu_is_desktop_window(w))
                continue;
            if (w.isMiniaturized)
                [w deminiaturize:nil];
            if (w.isVisible && w.canBecomeKeyWindow) {
                xnu_prep_window(w);
                [w orderFrontRegardless];
                front = w;
            }
        }
        if (front) {
            [front makeKeyWindow];
            xnu_claim_focus();
        } else {
            xnu_trigger_new_window();
            xnu_claim_focus();
        }
        return;
    }

    if (pkt.magic == kXnuMenuMagic) {
        NSMenu *mainMenu = [NSApp mainMenu];
        if (!mainMenu)
            return;
        NSArray<NSMenuItem *> *tops = mainMenu.itemArray;
        if (pkt.macKeyCode >= tops.count)
            return;
        NSMenu *sub = tops[pkt.macKeyCode].submenu;
        if (!sub || pkt.reserved >= sub.itemArray.count)
            return;
        NSWindow *win = xnu_target_window();
        if (win && ![win isKeyWindow] && [win canBecomeKeyWindow]) {
            [win orderFrontRegardless];
            [win makeKeyWindow];
        }
        @try {
            [sub performActionForItemAtIndex:pkt.reserved];
        } @catch (NSException *ex) {
            (void)ex;
        }
        xnu_schedule_menu_sync(NO);
        return;
    }

    if (pkt.magic != kXnuKbdMagic)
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
        if (k == 'm' || k == 'M') {
            if (win)
                [win performMiniaturize:nil];
            return;
        }
        if (k == 'n' || k == 'N') {
            xnu_trigger_new_window();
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

static void xnu_cleanup_ipc(void)
{
    if (g_kbdSock >= 0) {
        close(g_kbdSock);
        g_kbdSock = -1;
    }
    if (g_kbdSockPath[0])
        unlink(g_kbdSockPath);
    if (g_menuJsonPath[0])
        unlink(g_menuJsonPath);
}

static void xnu_start_services(void)
{
    snprintf(g_kbdSockPath, sizeof(g_kbdSockPath), "/tmp/xnu-kbd-%d.sock", (int)getpid());
    snprintf(g_menuJsonPath, sizeof(g_menuJsonPath), "/tmp/xnu-menu-%d.json", (int)getpid());
    unlink(g_kbdSockPath);
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd >= 0) {
        struct sockaddr_un sun = {};
        sun.sun_family = AF_UNIX;
        strlcpy(sun.sun_path, g_kbdSockPath, sizeof(sun.sun_path));
        if (bind(fd, (struct sockaddr *)&sun, sizeof(sun)) == 0) {
            (void)chmod(g_kbdSockPath, 0666);
            int fl = fcntl(fd, F_GETFL, 0);
            if (fl >= 0)
                (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
            g_kbdSock = fd;
            atexit(xnu_cleanup_ipc);

            static dispatch_source_t sKbdSrc = nil;
            sKbdSrc = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0,
                                             dispatch_get_main_queue());
            if (sKbdSrc) {
                dispatch_source_set_event_handler(sKbdSrc, ^{
                    for (int i = 0; i < 32; i++) {
                        XnuKbdPacket pkt = {};
                        ssize_t n = recv(fd, &pkt, sizeof(pkt), 0);
                        if (n != (ssize_t)sizeof(pkt))
                            break;
                        @autoreleasepool {
                            xnu_dispatch_packet(pkt);
                        }
                    }
                });
                dispatch_resume(sKbdSrc);
            }
        } else {
            close(fd);
            g_kbdSockPath[0] = '\0';
        }
    }

    // Export mainMenu & sync Light/Dark appearance once AppKit finishes launching
    [[NSNotificationCenter defaultCenter]
        addObserverForName:NSApplicationDidFinishLaunchingNotification
                    object:nil
                     queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification *n) {
                    (void)n;
                    xnu_sync_appearance();
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.3 * NSEC_PER_SEC)),
                                   dispatch_get_main_queue(), ^{
                        xnu_export_main_menu(NO);
                    });
                }];

    // Watch WindowServer PID so apps exit cleanly if WindowServer restarts
    pid_t initWs = xnu_find_ws_pid();
    if (initWs > 0) {
        static dispatch_source_t sWsTimer = nil;
        sWsTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
                                          dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
        if (sWsTimer) {
            dispatch_source_set_timer(sWsTimer, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC),
                                      2 * NSEC_PER_SEC, NSEC_PER_SEC / 2);
            dispatch_source_set_event_handler(sWsTimer, ^{
                pid_t cur = xnu_find_ws_pid();
                if (cur != initWs) {
                    xnu_cleanup_ipc();
                    _exit(0);
                }
            });
            dispatch_resume(sWsTimer);
        }
    }
}

static BOOL xnu_is_excluded_daemon(void)
{
    NSString *name = [[NSProcessInfo processInfo] processName];
    if (!name.length)
        return NO;
    static NSSet<NSString *> *sExcluded = nil;
    if (!sExcluded) {
        sExcluded = [NSSet setWithArray:@[
            @"WindowManager", @"Dock", @"Spotlight", @"WallpaperAgent",
            @"ControlCenter", @"SystemUIServer", @"loginwindow", @"xnu-desktop",
            @"quicklookd", @"QuickLookUIService", @"com.apple.quicklook.ThumbnailsAgent",
        ]];
    }
    return [sExcluded containsObject:name];
}

__attribute__((constructor))
static void xnu_prelogin_win_init(void)
{
    if (!xnu_is_prelogin() || xnu_is_excluded_daemon())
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

    xnu_start_services();
}
