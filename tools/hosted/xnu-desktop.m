// SPDX-License-Identifier: GPL-2.0-only
// Native macOS x86_64 Aqua Desktop Host for zero-hypervisor xnulinux.
//
// Launched by /Library/LaunchDaemons/xnulinux.desktop.plist once WindowServer
// brings up XnuIntelFramebuffer + XnuAGDC + CompositorMetal. On genuine Intel
// Macs where Apple's loginwindow completes login (kCGSessionLoginDoneKey = 1),
// this daemon exits immediately. On non-Apple x86_64 PCs (where loginwindow's
// and SystemUIServer's SG_PROTECTED_VERSION_1 __TEXT cannot run without an
// Apple SMC), it hosts an authentic macOS desktop environment around Apple's
// real unencrypted system applications:
//   - Official macOS wallpaper from /System/Library/Desktop Pictures/ at
//     kCGDesktopWindowLevel behind real Apple Finder.app desktop icons
//   - Translucent NSVisualEffectView top menu bar at kCGMainMenuWindowLevel
//   - Translucent NSVisualEffectView floating Dock with real Apple app icons
//     (Finder, Terminal, TextEdit, Activity Monitor, Disk Utility, Preview,
//      Stickies, Chess, Font Book, System Information, About This Mac)
//   - XnuInput -> per-PID Unix datagram keyboard router delivering native
//     keyDown/keyUp + modifier shortcuts to every focused Apple application.

#import <Cocoa/Cocoa.h>
#import <ImageIO/ImageIO.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#import <Metal/Metal.h>
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <libproc.h>
#include <net/if.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <unistd.h>

extern char **environ;

static const CGFloat kMenuBarH = 26.0;
static const CGFloat kDockIconSize = 44.0;
static const CGFloat kDockHeight = 62.0;
static const uint32_t kXnuKbdMagic = 0x584B4244U;
static NSString *const kPreloginDylib = @"/Library/Application Support/xnulinux/libxnu_prelogin_win.dylib";

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t macKeyCode;
    uint8_t isDown;
    uint8_t isRepeat;
    uint32_t modifiers;
    uint8_t ch;
    uint8_t chNoMod;
    uint16_t reserved;
} XnuKbdPacket;

typedef struct {
    const char *title;
    const char *appBundle;
    const char *execPath;
    const char *procName;
    BOOL isFinder;
    BOOL isAbout;
} XnuDockItemSpec;

static const XnuDockItemSpec kDockSpecs[] = {
    { "Finder",             "/System/Library/CoreServices/Finder.app",
      "/System/Library/CoreServices/Finder.app/Contents/MacOS/Finder",
      "Finder", YES, NO },
    { "Terminal",           "/System/Applications/Utilities/Terminal.app",
      "/System/Applications/Utilities/Terminal.app/Contents/MacOS/Terminal",
      "Terminal", NO, NO },
    { "TextEdit",           "/System/Applications/TextEdit.app",
      "/System/Applications/TextEdit.app/Contents/MacOS/TextEdit",
      "TextEdit", NO, NO },
    { "Activity Monitor",   "/System/Applications/Utilities/Activity Monitor.app",
      "/System/Applications/Utilities/Activity Monitor.app/Contents/MacOS/Activity Monitor",
      "Activity Monitor", NO, NO },
    { "Disk Utility",       "/System/Applications/Utilities/Disk Utility.app",
      "/System/Applications/Utilities/Disk Utility.app/Contents/MacOS/Disk Utility",
      "Disk Utility", NO, NO },
    { "Preview",            "/System/Applications/Preview.app",
      "/System/Applications/Preview.app/Contents/MacOS/Preview",
      "Preview", NO, NO },
    { "Stickies",           "/System/Applications/Stickies.app",
      "/System/Applications/Stickies.app/Contents/MacOS/Stickies",
      "Stickies", NO, NO },
    { "Chess",              "/System/Applications/Chess.app",
      "/System/Applications/Chess.app/Contents/MacOS/Chess",
      "Chess", NO, NO },
    { "Font Book",          "/System/Applications/Font Book.app",
      "/System/Applications/Font Book.app/Contents/MacOS/Font Book",
      "Font Book", NO, NO },
    { "System Information", "/System/Applications/Utilities/System Information.app",
      "/System/Applications/Utilities/System Information.app/Contents/MacOS/System Information",
      "System Information", NO, NO },
    { "About This Mac",     NULL, NULL, NULL, NO, YES },
};
static const size_t kDockSpecCount = sizeof(kDockSpecs) / sizeof(kDockSpecs[0]);

static NSArray<NSString *> *kDefaultWallpapers(void)
{
    return @[
        @"/System/Library/Desktop Pictures/Radial Sky Blue.heic",
        @"/System/Library/Desktop Pictures/iMac Blue.heic",
        @"/System/Library/Desktop Pictures/Sonoma.heic",
        @"/System/Library/Desktop Pictures/Mac Blue.heic",
        @"/System/Library/Desktop Pictures/iMac Purple.heic",
        @"/System/Library/Desktop Pictures/Mac Pink.heic",
        @"/System/Library/Desktop Pictures/iMac Green.heic",
        @"/System/Library/Desktop Pictures/iMac Silver.heic",
    ];
}

// ---------------------------------------------------------------------------
// Process / session / system info helpers
// ---------------------------------------------------------------------------

static pid_t find_process_by_name(const char *target)
{
    if (!target || !target[0])
        return 0;
    int nbytes = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0);
    if (nbytes <= 0)
        return 0;
    size_t count = (size_t)nbytes / sizeof(pid_t) + 32;
    pid_t *pids = (pid_t *)calloc(count, sizeof(pid_t));
    if (!pids)
        return 0;
    int got = proc_listpids(PROC_ALL_PIDS, 0, pids, (int)(count * sizeof(pid_t)));
    pid_t found = 0;
    if (got > 0) {
        size_t n = (size_t)got / sizeof(pid_t);
        for (size_t i = 0; i < n; i++) {
            if (pids[i] <= 1)
                continue;
            char name[PROC_PIDPATHINFO_MAXSIZE];
            name[0] = '\0';
            if (proc_name(pids[i], name, (uint32_t)sizeof(name)) > 0 &&
                strcmp(name, target) == 0) {
                found = pids[i];
                break;
            }
        }
    }
    free(pids);
    return found;
}

static NSString *process_name_for_pid(pid_t pid)
{
    if (pid <= 1)
        return nil;
    char name[PROC_PIDPATHINFO_MAXSIZE];
    name[0] = '\0';
    if (proc_name(pid, name, (uint32_t)sizeof(name)) > 0 && name[0])
        return [NSString stringWithUTF8String:name];
    return nil;
}

static BOOL is_login_done(void)
{
    CFDictionaryRef cur = CGSessionCopyCurrentDictionary();
    if (!cur)
        return NO;
    id done = ((__bridge NSDictionary *)cur)[@"kCGSessionLoginDoneKey"];
    BOOL ok = done && [done boolValue];
    CFRelease(cur);
    return ok;
}

static NSString *sysctl_str(const char *name)
{
    char buf[256];
    size_t sz = sizeof(buf) - 1;
    if (sysctlbyname(name, buf, &sz, NULL, 0) == 0) {
        buf[sz] = '\0';
        return [NSString stringWithUTF8String:buf];
    }
    return @"unknown";
}

static uint64_t sysctl_u64(const char *name)
{
    uint64_t v = 0;
    size_t sz = sizeof(v);
    if (sysctlbyname(name, &v, &sz, NULL, 0) == 0)
        return v;
    return 0;
}

static NSString *en0_ipv4(void)
{
    struct ifaddrs *ifas = NULL;
    NSString *res = @"";
    if (getifaddrs(&ifas) != 0)
        return res;
    for (struct ifaddrs *p = ifas; p; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET)
            continue;
        if (strcmp(p->ifa_name, "en0") == 0) {
            char buf[INET_ADDRSTRLEN];
            struct sockaddr_in *sin = (struct sockaddr_in *)p->ifa_addr;
            if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) {
                res = [NSString stringWithUTF8String:buf];
                break;
            }
        }
    }
    freeifaddrs(ifas);
    return res;
}

// ---------------------------------------------------------------------------
// Linux evdev keycode -> macOS virtual keyCode + ASCII translation
// ---------------------------------------------------------------------------

typedef struct {
    uint16_t evdev;
    uint16_t mac;
    uint8_t norm;
    uint8_t shift;
} XnuKeyMap;

static const XnuKeyMap kEvdevKeyMap[] = {
    { 1,   53,  0x1b, 0x1b }, // ESC
    { 2,   18,  '1',  '!'  }, { 3,   19,  '2',  '@'  }, { 4,   20,  '3',  '#'  },
    { 5,   21,  '4',  '$'  }, { 6,   23,  '5',  '%'  }, { 7,   22,  '6',  '^'  },
    { 8,   26,  '7',  '&'  }, { 9,   28,  '8',  '*'  }, { 10,  25,  '9',  '('  },
    { 11,  29,  '0',  ')'  }, { 12,  27,  '-',  '_'  }, { 13,  24,  '=',  '+'  },
    { 14,  51,  0x7f, 0x7f }, // BACKSPACE
    { 15,  48,  '\t', '\t' }, // TAB
    { 16,  12,  'q',  'Q'  }, { 17,  13,  'w',  'W'  }, { 18,  14,  'e',  'E'  },
    { 19,  15,  'r',  'R'  }, { 20,  17,  't',  'T'  }, { 21,  16,  'y',  'Y'  },
    { 22,  32,  'u',  'U'  }, { 23,  34,  'i',  'I'  }, { 24,  31,  'o',  'O'  },
    { 25,  35,  'p',  'P'  }, { 26,  33,  '[',  '{'  }, { 27,  30,  ']',  '}'  },
    { 28,  36,  '\r', '\r' }, // ENTER
    { 30,  0,   'a',  'A'  }, { 31,  1,   's',  'S'  }, { 32,  2,   'd',  'D'  },
    { 33,  3,   'f',  'F'  }, { 34,  5,   'g',  'G'  }, { 35,  4,   'h',  'H'  },
    { 36,  38,  'j',  'J'  }, { 37,  40,  'k',  'K'  }, { 38,  37,  'l',  'L'  },
    { 39,  41,  ';',  ':'  }, { 40,  39,  '\'', '"'  }, { 41,  50,  '`',  '~'  },
    { 43,  42,  '\\', '|'  },
    { 44,  6,   'z',  'Z'  }, { 45,  7,   'x',  'X'  }, { 46,  8,   'c',  'C'  },
    { 47,  9,   'v',  'V'  }, { 48,  11,  'b',  'B'  }, { 49,  45,  'n',  'N'  },
    { 50,  46,  'm',  'M'  }, { 51,  43,  ',',  '<'  }, { 52,  47,  '.',  '>'  },
    { 53,  44,  '/',  '?'  }, { 57,  49,  ' ',  ' '  },
    { 96,  76,  '\r', '\r' }, // KPENTER
    { 102, 115, 0,    0    }, // HOME
    { 103, 126, 0,    0    }, // UP
    { 104, 116, 0,    0    }, // PAGEUP
    { 105, 123, 0,    0    }, // LEFT
    { 106, 124, 0,    0    }, // RIGHT
    { 107, 119, 0,    0    }, // END
    { 108, 125, 0,    0    }, // DOWN
    { 109, 121, 0,    0    }, // PAGEDOWN
    { 111, 117, 0,    0    }, // DELETE
};

static const XnuKeyMap *lookup_evdev_key(uint16_t code)
{
    for (size_t i = 0; i < sizeof(kEvdevKeyMap) / sizeof(kEvdevKeyMap[0]); i++) {
        if (kEvdevKeyMap[i].evdev == code)
            return &kEvdevKeyMap[i];
    }
    return NULL;
}

static void send_kbd_packet_to_pid(int sockfd, pid_t pid, const XnuKbdPacket *pkt)
{
    if (sockfd < 0 || pid <= 1 || !pkt)
        return;
    struct sockaddr_un sun = {};
    sun.sun_family = AF_UNIX;
    snprintf(sun.sun_path, sizeof(sun.sun_path), "/tmp/xnu-kbd-%d.sock", (int)pid);
    (void)sendto(sockfd, pkt, sizeof(*pkt), 0, (struct sockaddr *)&sun, sizeof(sun));
}

static pid_t read_focused_pid(void)
{
    FILE *f = fopen("/tmp/xnu-focus-pid", "r");
    if (!f)
        return 0;
    int pid = 0;
    if (fscanf(f, "%d", &pid) != 1)
        pid = 0;
    fclose(f);
    if (pid > 1 && kill((pid_t)pid, 0) == 0)
        return (pid_t)pid;
    return 0;
}

// ---------------------------------------------------------------------------
// Custom views: Wallpaper, MenuBar, Dock
// ---------------------------------------------------------------------------

@interface XnuWallpaperView : NSView
@property (strong) NSImage *wallpaperImage;
@end

@implementation XnuWallpaperView
- (void)drawRect:(NSRect)dirtyRect
{
    (void)dirtyRect;
    NSRect b = self.bounds;
    if (self.wallpaperImage && self.wallpaperImage.size.width > 0 && self.wallpaperImage.size.height > 0) {
        NSSize imgSz = self.wallpaperImage.size;
        CGFloat sx = b.size.width / imgSz.width;
        CGFloat sy = b.size.height / imgSz.height;
        CGFloat s = MAX(sx, sy);
        CGFloat dw = imgSz.width * s;
        CGFloat dh = imgSz.height * s;
        NSRect dst = NSMakeRect((b.size.width - dw) * 0.5, (b.size.height - dh) * 0.5, dw, dh);
        [self.wallpaperImage drawInRect:dst fromRect:NSZeroRect
                              operation:NSCompositingOperationCopy fraction:1.0];
    } else {
        NSGradient *g = [[NSGradient alloc] initWithColors:@[
            [NSColor colorWithSRGBRed:0.06 green:0.16 blue:0.32 alpha:1.0],
            [NSColor colorWithSRGBRed:0.13 green:0.32 blue:0.56 alpha:1.0],
            [NSColor colorWithSRGBRed:0.22 green:0.48 blue:0.72 alpha:1.0],
        ]];
        [g drawInRect:b angle:60.0];
    }
}
@end

@interface XnuPanelWindow : NSWindow
@end

@implementation XnuPanelWindow
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return YES; }
@end

@class XnuDesktopHost;

@interface XnuDockItemButton : NSButton
@property NSInteger specIndex;
@property BOOL appRunning;
@property (weak) XnuDesktopHost *host;
@end

@implementation XnuDockItemButton
- (void)drawRect:(NSRect)dirtyRect
{
    [super drawRect:dirtyRect];
    if (self.appRunning) {
        NSRect b = self.bounds;
        // NSButton uses a flipped coordinate system (y=0 at top, y=height at bottom).
        CGFloat dotY = self.isFlipped ? (b.size.height - 5.0) : 1.5;
        NSBezierPath *dot = [NSBezierPath bezierPathWithOvalInRect:
                             NSMakeRect((b.size.width - 4.0) * 0.5, dotY, 4.0, 4.0)];
        [[NSColor colorWithWhite:1.0 alpha:0.95] setFill];
        [dot fill];
    }
}
@end

// ---------------------------------------------------------------------------
// Main Desktop Host Controller
// ---------------------------------------------------------------------------

@interface XnuDesktopHost : NSObject <NSApplicationDelegate>
@property (strong) NSWindow *wallpaperWin;
@property (strong) XnuWallpaperView *wallpaperView;
@property (strong) XnuPanelWindow *menuBarWin;
@property (strong) XnuPanelWindow *dockWin;
@property (strong) NSWindow *aboutWin;

@property (strong) NSButton *activeAppBtn;
@property (strong) NSTextField *statusLabel;
@property (strong) NSTextField *clockLabel;
@property (strong) NSTextField *aboutMetalStatus;
@property (strong) NSMutableArray<XnuDockItemButton *> *dockButtons;

@property (strong) id<MTLDevice> metalDevice;
@property (copy) NSString *gpuShortName;
@property (copy) NSString *gpuFullName;
@property (copy) NSString *currentWallpaperPath;
@property int metalRunCount;

@property io_connect_t inputConn;
@property int kbdOutSock;
@property BOOL kbdShiftL;
@property BOOL kbdShiftR;
@property BOOL kbdCtrlL;
@property BOOL kbdCtrlR;
@property BOOL kbdAltL;
@property BOOL kbdAltR;
@property BOOL kbdMetaL;
@property BOOL kbdMetaR;
@property BOOL kbdCapsLock;

@property IOPMAssertionID displaySleepAssertion;
@property pid_t wsPid;
@property int noDisplayTicks;
@property int exitAfterSec;
@end

@implementation XnuDesktopHost

- (NSString *)shortGpuName:(NSString *)full
{
    if (!full || !full.length)
        return @"Metal";
    if ([full containsString:@"RX 580"])
        return @"RX 580 Metal";
    if ([full containsString:@"Radeon"])
        return @"Radeon Metal";
    if ([full containsString:@"NVIDIA"] || [full containsString:@"GeForce"])
        return @"GPU Metal";
    if (full.length > 22)
        return [[full substringToIndex:22] stringByAppendingString:@"..."];
    return full;
}

- (NSImage *)fastLoadImageAtPath:(NSString *)path maxPixel:(int)maxPx
{
    if (!path || ![[NSFileManager defaultManager] fileExistsAtPath:path])
        return nil;
    NSURL *url = [NSURL fileURLWithPath:path];
    CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)url, NULL);
    if (!src)
        return nil;
    NSDictionary *opts = @{
        (id)kCGImageSourceCreateThumbnailFromImageAlways: @YES,
        (id)kCGImageSourceThumbnailMaxPixelSize: @(maxPx),
        (id)kCGImageSourceCreateThumbnailWithTransform: @YES,
        (id)kCGImageSourceShouldCacheImmediately: @YES,
    };
    CGImageRef cg = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)opts);
    CFRelease(src);
    if (!cg)
        return nil;
    NSImage *img = [[NSImage alloc] initWithCGImage:cg size:NSMakeSize(CGImageGetWidth(cg), CGImageGetHeight(cg))];
    CGImageRelease(cg);
    return img;
}

- (void)loadWallpaperAtPath:(NSString *)path
{
    NSImage *img = [self fastLoadImageAtPath:path maxPixel:1600];
    if (img && img.size.width > 0) {
        self.currentWallpaperPath = path;
        self.wallpaperView.wallpaperImage = img;
        [self.wallpaperView setNeedsDisplay:YES];
        return;
    }
    for (NSString *cand in kDefaultWallpapers()) {
        img = [self fastLoadImageAtPath:cand maxPixel:1600];
        if (img && img.size.width > 0) {
            self.currentWallpaperPath = cand;
            self.wallpaperView.wallpaperImage = img;
            [self.wallpaperView setNeedsDisplay:YES];
            return;
        }
    }
    self.wallpaperView.wallpaperImage = nil;
    [self.wallpaperView setNeedsDisplay:YES];
}

- (pid_t)spawnNativeApp:(const char *)execPath
{
    if (!execPath || access(execPath, X_OK) != 0)
        return 0;

    // Build clean child environment with public canBecomeVisibleWithoutLogin
    // helper + user home/shell environment so Terminal/Finder/TextEdit work.
    NSMutableArray<NSString *> *envArr = [NSMutableArray new];
    for (char **ep = environ; ep && *ep; ep++) {
        NSString *s = [NSString stringWithUTF8String:*ep];
        if (!s) continue;
        if ([s hasPrefix:@"DYLD_INSERT_LIBRARIES="] ||
            [s hasPrefix:@"HOME="] ||
            [s hasPrefix:@"USER="] ||
            [s hasPrefix:@"LOGNAME="] ||
            [s hasPrefix:@"SHELL="] ||
            [s hasPrefix:@"TMPDIR="] ||
            [s hasPrefix:@"XPC_SERVICE_NAME="])
            continue;
        [envArr addObject:s];
    }
    [envArr addObject:[NSString stringWithFormat:@"DYLD_INSERT_LIBRARIES=%@", kPreloginDylib]];
    [envArr addObject:@"HOME=/Users/xnu"];
    [envArr addObject:@"USER=xnu"];
    [envArr addObject:@"LOGNAME=xnu"];
    [envArr addObject:@"SHELL=/bin/zsh"];
    [envArr addObject:@"TMPDIR=/tmp"];

    char **envp = (char **)calloc(envArr.count + 1, sizeof(char *));
    for (NSUInteger i = 0; i < envArr.count; i++)
        envp[i] = strdup(envArr[i].UTF8String);
    char *argv[] = { (char *)execPath, NULL };

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);

    pid_t child = 0;
    int rc = posix_spawn(&child, execPath, NULL, &attr, argv, envp);
    posix_spawnattr_destroy(&attr);
    for (NSUInteger i = 0; i < envArr.count; i++)
        free(envp[i]);
    free(envp);

    if (rc != 0) {
        fprintf(stderr, "xnu-desktop: posix_spawn(%s) failed: %d\n", execPath, rc);
        return 0;
    }
    return child;
}

- (void)openNewFinderWindow
{
    pid_t fpid = find_process_by_name("Finder");
    if (fpid <= 0) {
        [self spawnNativeApp:"/System/Library/CoreServices/Finder.app/Contents/MacOS/Finder"];
        return;
    }
    // Send Cmd+N to running Finder.app via our prelogin keyboard channel
    XnuKbdPacket pkt = {};
    pkt.magic = kXnuKbdMagic;
    pkt.macKeyCode = 45; // kVK_ANSI_N
    pkt.isDown = 1;
    pkt.modifiers = (uint32_t)NSEventModifierFlagCommand;
    pkt.ch = 'n';
    pkt.chNoMod = 'n';
    send_kbd_packet_to_pid(self.kbdOutSock, fpid, &pkt);
}

- (void)ensureFinderRunning
{
    if (find_process_by_name("Finder") <= 0)
        [self spawnNativeApp:"/System/Library/CoreServices/Finder.app/Contents/MacOS/Finder"];
}

- (void)launchDockSpecIndex:(NSInteger)idx
{
    if (idx < 0 || (size_t)idx >= kDockSpecCount)
        return;
    const XnuDockItemSpec *sp = &kDockSpecs[idx];
    if (sp->isAbout) {
        [self showAboutThisMac:nil];
        return;
    }
    if (sp->isFinder) {
        [self openNewFinderWindow];
        return;
    }
    if (sp->execPath) {
        // If Terminal or TextEdit is already running, spawn a fresh instance or send Cmd+N
        pid_t existing = sp->procName ? find_process_by_name(sp->procName) : 0;
        if (existing > 0 && sp->procName &&
            (strcmp(sp->procName, "Terminal") == 0 || strcmp(sp->procName, "TextEdit") == 0)) {
            XnuKbdPacket pkt = {};
            pkt.magic = kXnuKbdMagic;
            pkt.macKeyCode = 45; // Cmd+N -> new window/document
            pkt.isDown = 1;
            pkt.modifiers = (uint32_t)NSEventModifierFlagCommand;
            pkt.ch = 'n';
            pkt.chNoMod = 'n';
            send_kbd_packet_to_pid(self.kbdOutSock, existing, &pkt);
            return;
        }
        [self spawnNativeApp:sp->execPath];
    }
}

- (void)dockButtonClicked:(XnuDockItemButton *)sender
{
    [self launchDockSpecIndex:sender.specIndex];
}

// ---------------------------------------------------------------------------
// Menu Bar construction & popup menus
// ---------------------------------------------------------------------------

- (void)showPopupMenu:(NSMenu *)menu underButton:(NSButton *)btn
{
    if (!menu || !btn)
        return;
    [menu popUpMenuPositioningItem:nil atLocation:NSMakePoint(0, -4) inView:btn];
}

- (void)appleMenuClicked:(NSButton *)sender
{
    NSMenu *m = [[NSMenu alloc] initWithTitle:@"Apple"];
    [[m addItemWithTitle:@"About This Mac" action:@selector(showAboutThisMac:) keyEquivalent:@""] setTarget:self];
    [[m addItemWithTitle:@"System Information..." action:@selector(menuLaunchSysInfo:) keyEquivalent:@""] setTarget:self];
    [m addItem:[NSMenuItem separatorItem]];
    [[m addItemWithTitle:@"Activity Monitor" action:@selector(menuLaunchActivityMonitor:) keyEquivalent:@""] setTarget:self];
    [[m addItemWithTitle:@"Relaunch Finder" action:@selector(menuRelaunchFinder:) keyEquivalent:@""] setTarget:self];
    [m addItem:[NSMenuItem separatorItem]];

    NSMenuItem *wpItem = [m addItemWithTitle:@"Wallpaper" action:nil keyEquivalent:@""];
    NSMenu *wpMenu = [[NSMenu alloc] initWithTitle:@"Wallpaper"];
    for (NSString *path in kDefaultWallpapers()) {
        if (![[NSFileManager defaultManager] fileExistsAtPath:path])
            continue;
        NSString *label = [[path lastPathComponent] stringByDeletingPathExtension];
        NSMenuItem *it = [wpMenu addItemWithTitle:label action:@selector(menuPickWallpaper:) keyEquivalent:@""];
        it.target = self;
        it.representedObject = path;
        if ([path isEqualToString:self.currentWallpaperPath])
            it.state = NSControlStateValueOn;
    }
    wpItem.submenu = wpMenu;

    [m addItem:[NSMenuItem separatorItem]];
    [[m addItemWithTitle:@"Shut Down..." action:@selector(menuShutDown:) keyEquivalent:@""] setTarget:self];
    [self showPopupMenu:m underButton:sender];
}

- (void)fileMenuClicked:(NSButton *)sender
{
    NSMenu *m = [[NSMenu alloc] initWithTitle:@"File"];
    [[m addItemWithTitle:@"New Finder Window" action:@selector(menuNewFinderWindow:) keyEquivalent:@""] setTarget:self];
    [[m addItemWithTitle:@"New Terminal Window" action:@selector(menuLaunchTerminal:) keyEquivalent:@""] setTarget:self];
    [[m addItemWithTitle:@"New TextEdit Document" action:@selector(menuLaunchTextEdit:) keyEquivalent:@""] setTarget:self];
    [m addItem:[NSMenuItem separatorItem]];
    [[m addItemWithTitle:@"Open Preview" action:@selector(menuLaunchPreview:) keyEquivalent:@""] setTarget:self];
    [self showPopupMenu:m underButton:sender];
}

- (void)appsMenuClicked:(NSButton *)sender
{
    NSMenu *m = [[NSMenu alloc] initWithTitle:@"Applications"];
    for (size_t i = 0; i < kDockSpecCount; i++) {
        if (kDockSpecs[i].isAbout) continue;
        NSString *t = [NSString stringWithUTF8String:kDockSpecs[i].title];
        NSMenuItem *it = [m addItemWithTitle:t action:@selector(menuLaunchAppByTag:) keyEquivalent:@""];
        it.target = self;
        it.tag = (NSInteger)i;
    }
    [self showPopupMenu:m underButton:sender];
}

- (void)menuPickWallpaper:(NSMenuItem *)sender
{
    NSString *path = sender.representedObject;
    if ([path isKindOfClass:[NSString class]])
        [self loadWallpaperAtPath:path];
}

- (void)menuLaunchAppByTag:(NSMenuItem *)sender { [self launchDockSpecIndex:sender.tag]; }
- (void)menuNewFinderWindow:(id)s { (void)s; [self openNewFinderWindow]; }
- (void)menuLaunchTerminal:(id)s { (void)s; [self launchDockSpecIndex:1]; }
- (void)menuLaunchTextEdit:(id)s { (void)s; [self launchDockSpecIndex:2]; }
- (void)menuLaunchActivityMonitor:(id)s { (void)s; [self launchDockSpecIndex:3]; }
- (void)menuLaunchPreview:(id)s { (void)s; [self launchDockSpecIndex:5]; }
- (void)menuLaunchSysInfo:(id)s { (void)s; [self launchDockSpecIndex:9]; }
- (void)menuRelaunchFinder:(id)s {
    (void)s;
    pid_t fp = find_process_by_name("Finder");
    if (fp > 0) kill(fp, SIGTERM);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.6 * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{ [self ensureFinderRunning]; });
}
- (void)menuShutDown:(id)s { (void)s; system("halt -n -q"); }

- (NSButton *)makeMenuBarButton:(NSString *)title frame:(NSRect)f bold:(BOOL)bold action:(SEL)act
{
    NSButton *b = [[NSButton alloc] initWithFrame:f];
    b.title = title;
    b.bordered = NO;
    b.bezelStyle = NSBezelStyleRecessed;
    b.font = bold ? [NSFont boldSystemFontOfSize:13.0] : [NSFont systemFontOfSize:13.0 weight:NSFontWeightMedium];
    b.contentTintColor = [NSColor whiteColor];
    NSMutableAttributedString *attr = [[NSMutableAttributedString alloc] initWithString:title attributes:@{
        NSFontAttributeName: b.font,
        NSForegroundColorAttributeName: [NSColor colorWithWhite:1.0 alpha:0.96],
    }];
    b.attributedTitle = attr;
    b.target = self;
    b.action = act;
    return b;
}

- (void)buildMenuBarForScreen:(NSRect)scr
{
    NSRect barFrame = NSMakeRect(0, scr.size.height - kMenuBarH, scr.size.width, kMenuBarH);
    self.menuBarWin = [[XnuPanelWindow alloc] initWithContentRect:barFrame
                                                        styleMask:NSWindowStyleMaskBorderless
                                                          backing:NSBackingStoreBuffered
                                                            defer:NO];
    self.menuBarWin.canBecomeVisibleWithoutLogin = YES;
    self.menuBarWin.level = kCGMainMenuWindowLevel;
    self.menuBarWin.opaque = NO;
    self.menuBarWin.hasShadow = NO;
    self.menuBarWin.backgroundColor = [NSColor clearColor];

    NSVisualEffectView *ve = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, scr.size.width, kMenuBarH)];
    ve.material = NSVisualEffectMaterialMenu;
    ve.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    ve.state = NSVisualEffectStateActive;
    ve.appearance = [NSAppearance appearanceNamed:NSAppearanceNameVibrantDark];
    self.menuBarWin.contentView = ve;

    // Subtle top bar tint + bottom hairline
    NSView *hair = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, scr.size.width, 1.0)];
    hair.wantsLayer = YES;
    hair.layer.backgroundColor = [NSColor colorWithWhite:1.0 alpha:0.14].CGColor;
    hair.autoresizingMask = NSViewWidthSizable;
    [ve addSubview:hair];

    NSButton *appleBtn = [self makeMenuBarButton:@"\uF8FF" frame:NSMakeRect(10, 2, 28, 22)
                                            bold:YES action:@selector(appleMenuClicked:)];
    [ve addSubview:appleBtn];

    self.activeAppBtn = [self makeMenuBarButton:@"Finder" frame:NSMakeRect(42, 2, 70, 22)
                                           bold:YES action:@selector(appsMenuClicked:)];
    self.activeAppBtn.alignment = NSTextAlignmentLeft;
    [ve addSubview:self.activeAppBtn];

    NSButton *fileBtn = [self makeMenuBarButton:@"File" frame:NSMakeRect(114, 2, 40, 22)
                                           bold:NO action:@selector(fileMenuClicked:)];
    [ve addSubview:fileBtn];

    NSButton *appsBtn = [self makeMenuBarButton:@"Applications" frame:NSMakeRect(156, 2, 92, 22)
                                           bold:NO action:@selector(appsMenuClicked:)];
    [ve addSubview:appsBtn];

    self.clockLabel = [NSTextField labelWithString:@""];
    self.clockLabel.font = [NSFont systemFontOfSize:13.0 weight:NSFontWeightMedium];
    self.clockLabel.textColor = [NSColor colorWithWhite:1.0 alpha:0.96];
    self.clockLabel.alignment = NSTextAlignmentRight;
    self.clockLabel.frame = NSMakeRect(scr.size.width - 175, 4, 163, 18);
    self.clockLabel.autoresizingMask = NSViewMinXMargin;
    [ve addSubview:self.clockLabel];

    self.statusLabel = [NSTextField labelWithString:@""];
    self.statusLabel.font = [NSFont systemFontOfSize:11.5 weight:NSFontWeightRegular];
    self.statusLabel.textColor = [NSColor colorWithWhite:1.0 alpha:0.78];
    self.statusLabel.alignment = NSTextAlignmentRight;
    self.statusLabel.frame = NSMakeRect(scr.size.width - 445, 5, 260, 16);
    self.statusLabel.autoresizingMask = NSViewMinXMargin;
    [ve addSubview:self.statusLabel];

    [self.menuBarWin orderFrontRegardless];
}

// ---------------------------------------------------------------------------
// Floating Glass Dock with authentic Apple .icns icons
// ---------------------------------------------------------------------------

- (NSImage *)iconForDockSpec:(const XnuDockItemSpec *)sp
{
    if (sp->appBundle) {
        NSString *p = [NSString stringWithUTF8String:sp->appBundle];
        if ([[NSFileManager defaultManager] fileExistsAtPath:p]) {
            NSImage *img = [[NSWorkspace sharedWorkspace] iconForFile:p];
            if (img)
                return img;
        }
    }
    if (sp->isAbout) {
        NSString *imac = @"/System/Library/CoreServices/CoreTypes.bundle/Contents/Resources/com.apple.imac-2020.icns";
        if ([[NSFileManager defaultManager] fileExistsAtPath:imac]) {
            NSImage *img = [[NSImage alloc] initWithContentsOfFile:imac];
            if (img) return img;
        }
        return [NSImage imageNamed:NSImageNameComputer];
    }
    return [NSImage imageNamed:NSImageNameApplicationIcon];
}

- (void)buildDockForScreen:(NSRect)scr
{
    CGFloat slotW = 52.0;
    CGFloat padX = 14.0;
    CGFloat sepW = 14.0;
    CGFloat dockW = padX * 2.0 + (CGFloat)kDockSpecCount * slotW + sepW;
    NSRect dockFrame = NSMakeRect(floor((scr.size.width - dockW) * 0.5), 10.0, dockW, kDockHeight);

    self.dockWin = [[XnuPanelWindow alloc] initWithContentRect:dockFrame
                                                     styleMask:NSWindowStyleMaskBorderless
                                                       backing:NSBackingStoreBuffered
                                                         defer:NO];
    self.dockWin.canBecomeVisibleWithoutLogin = YES;
    self.dockWin.level = kCGDockWindowLevel;
    self.dockWin.opaque = NO;
    self.dockWin.hasShadow = YES;
    self.dockWin.backgroundColor = [NSColor clearColor];

    NSVisualEffectView *ve = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, dockW, kDockHeight)];
    ve.material = NSVisualEffectMaterialPopover;
    ve.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    ve.state = NSVisualEffectStateActive;
    ve.appearance = [NSAppearance appearanceNamed:NSAppearanceNameVibrantDark];
    ve.wantsLayer = YES;
    ve.layer.cornerRadius = 18.0;
    ve.layer.masksToBounds = YES;
    ve.layer.borderWidth = 1.0;
    ve.layer.borderColor = [NSColor colorWithWhite:1.0 alpha:0.24].CGColor;
    self.dockWin.contentView = ve;

    self.dockButtons = [NSMutableArray new];
    CGFloat x = padX;
    for (size_t i = 0; i < kDockSpecCount; i++) {
        const XnuDockItemSpec *sp = &kDockSpecs[i];
        if (sp->isAbout) {
            NSView *sep = [[NSView alloc] initWithFrame:NSMakeRect(x + 5.0, 14.0, 1.0, kDockHeight - 28.0)];
            sep.wantsLayer = YES;
            sep.layer.backgroundColor = [NSColor colorWithWhite:1.0 alpha:0.28].CGColor;
            [ve addSubview:sep];
            x += sepW;
        }
        XnuDockItemButton *btn = [[XnuDockItemButton alloc] initWithFrame:NSMakeRect(x, 4.0, slotW, kDockHeight - 6.0)];
        btn.specIndex = (NSInteger)i;
        btn.host = self;
        btn.bordered = NO;
        btn.imagePosition = NSImageOnly;
        btn.imageScaling = NSImageScaleProportionallyUpOrDown;
        NSImage *ic = [self iconForDockSpec:sp];
        ic.size = NSMakeSize(kDockIconSize, kDockIconSize);
        btn.image = ic;
        btn.toolTip = [NSString stringWithUTF8String:sp->title];
        btn.target = self;
        btn.action = @selector(dockButtonClicked:);
        [ve addSubview:btn];
        [self.dockButtons addObject:btn];
        x += slotW;
    }

    [self.dockWin orderFrontRegardless];
}

// ---------------------------------------------------------------------------
// Native Titled "About This Mac" Window (on-demand only)
// ---------------------------------------------------------------------------

- (void)runMetalBenchmark:(id)sender
{
    (void)sender;
    if (!self.metalDevice) {
        self.aboutMetalStatus.stringValue = @"Metal device unavailable";
        return;
    }
    self.metalRunCount++;
    CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
    id<MTLCommandQueue> q = [self.metalDevice newCommandQueue];
    id<MTLBuffer> src = [self.metalDevice newBufferWithLength:65536 options:MTLResourceStorageModeShared];
    id<MTLBuffer> dst = [self.metalDevice newBufferWithLength:65536 options:MTLResourceStorageModeShared];
    uint32_t *p = (uint32_t *)src.contents;
    for (uint32_t i = 0; i < 65536 / 4; i++)
        p[i] = 0x584E5500u ^ i ^ (uint32_t)self.metalRunCount;
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl copyFromBuffer:src sourceOffset:0 toBuffer:dst destinationOffset:0 size:65536];
    [bl endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    double ms = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
    BOOL ok = (cb.status == MTLCommandBufferStatusCompleted &&
               memcmp(src.contents, dst.contents, 65536) == 0);
    self.aboutMetalStatus.stringValue = [NSString stringWithFormat:
        @"Metal Blit 64 KiB #%d: %@ (%.2f ms)",
        self.metalRunCount, ok ? @"PASS" : @"FAIL", ms];
}

- (void)showAboutThisMac:(id)sender
{
    (void)sender;
    if (self.aboutWin && self.aboutWin.isVisible) {
        [self.aboutWin makeKeyAndOrderFront:nil];
        [self.aboutWin orderFrontRegardless];
        return;
    }
    NSRect scr = NSScreen.mainScreen ? NSScreen.mainScreen.frame : NSMakeRect(0, 0, 1280, 800);
    CGFloat w = 420.0, h = 340.0;
    NSRect f = NSMakeRect((scr.size.width - w) * 0.5, (scr.size.height - h) * 0.5 + 20.0, w, h);

    NSWindow *win = [[NSWindow alloc] initWithContentRect:f
                                                styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable)
                                                  backing:NSBackingStoreBuffered
                                                    defer:NO];
    win.title = @"About This Mac";
    win.canBecomeVisibleWithoutLogin = YES;
    win.level = NSNormalWindowLevel + 2;
    win.releasedWhenClosed = NO;

    NSVisualEffectView *ve = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, w, h)];
    ve.material = NSVisualEffectMaterialWindowBackground;
    ve.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    ve.state = NSVisualEffectStateActive;
    win.contentView = ve;

    NSImageView *iv = [[NSImageView alloc] initWithFrame:NSMakeRect((w - 76) * 0.5, h - 102, 76, 76)];
    iv.image = [self iconForDockSpec:&kDockSpecs[kDockSpecCount - 1]];
    [ve addSubview:iv];

    NSTextField *title = [NSTextField labelWithString:@"macOS 26.7.3 Tahoe"];
    title.font = [NSFont boldSystemFontOfSize:19.0];
    title.alignment = NSTextAlignmentCenter;
    title.frame = NSMakeRect(20, h - 134, w - 40, 26);
    [ve addSubview:title];

    struct utsname uts = {};
    uname(&uts);
    uint64_t memGB = (sysctl_u64("hw.memsize") + (512ULL << 20)) >> 30;
    uint64_t ncpu = sysctl_u64("hw.ncpu");
    NSString *cpu = sysctl_str("machdep.cpu.brand_string");
    NSString *osBuild = sysctl_str("kern.osversion");
    NSString *specs = [NSString stringWithFormat:
        @"Build %@  •  Darwin %s (%s)\n"
        @"Processor:  %@ (%llu cores)\n"
        @"Memory:  %llu GB\n"
        @"Graphics:  %@\n"
        @"Compositor:  CompositorMetal + IOAccelDisplayPipe",
        osBuild, uts.release, uts.machine, cpu, (unsigned long long)ncpu,
        (unsigned long long)memGB, self.gpuFullName ?: @"Metal"];
    NSTextField *info = [NSTextField wrappingLabelWithString:specs];
    info.font = [NSFont systemFontOfSize:12.0];
    info.textColor = [NSColor secondaryLabelColor];
    info.alignment = NSTextAlignmentCenter;
    info.frame = NSMakeRect(24, 92, w - 48, 108);
    [ve addSubview:info];

    self.aboutMetalStatus = [NSTextField labelWithString:@"Click below to verify Metal GPU compute/blit"];
    self.aboutMetalStatus.font = [NSFont monospacedSystemFontOfSize:11.0 weight:NSFontWeightMedium];
    self.aboutMetalStatus.textColor = [NSColor systemGreenColor];
    self.aboutMetalStatus.alignment = NSTextAlignmentCenter;
    self.aboutMetalStatus.frame = NSMakeRect(20, 62, w - 40, 20);
    [ve addSubview:self.aboutMetalStatus];

    NSButton *testBtn = [NSButton buttonWithTitle:@"Run Metal GPU Test" target:self action:@selector(runMetalBenchmark:)];
    testBtn.bezelStyle = NSBezelStyleRounded;
    testBtn.frame = NSMakeRect((w - 170) * 0.5, 22, 170, 30);
    [ve addSubview:testBtn];

    self.aboutWin = win;
    [self runMetalBenchmark:nil];
    [win makeKeyAndOrderFront:nil];
    [win orderFrontRegardless];
}

// ---------------------------------------------------------------------------
// XnuInput -> focused Apple app keyboard router
// ---------------------------------------------------------------------------

- (void)connectXnuInput
{
    self.kbdOutSock = socket(AF_UNIX, SOCK_DGRAM, 0);
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("XnuInput"));
    if (!svc)
        return;
    io_connect_t conn = 0;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || !conn)
        return;
    // Drain stale key events
    for (int i = 0; i < 64; i++) {
        uint64_t tmp[16];
        uint32_t cnt = 16;
        if (IOConnectCallScalarMethod(conn, 0, NULL, 0, tmp, &cnt) != KERN_SUCCESS || cnt == 0)
            break;
    }
    self.inputConn = conn;
}

- (void)pollXnuInputKeys
{
    if (!self.inputConn)
        return;

    pid_t targetPid = read_focused_pid();
    if (targetPid <= 0)
        targetPid = find_process_by_name("Terminal");
    if (targetPid <= 0)
        targetPid = find_process_by_name("TextEdit");
    if (targetPid <= 0)
        targetPid = find_process_by_name("Finder");

    for (int batch = 0; batch < 16; batch++) {
        uint64_t evs[16];
        uint32_t cnt = 16;
        if (IOConnectCallScalarMethod(self.inputConn, 0, NULL, 0, evs, &cnt) != KERN_SUCCESS || cnt == 0)
            break;
        for (uint32_t i = 0; i < cnt; i++) {
            uint16_t code = (uint16_t)(evs[i] >> 32);
            uint32_t val = (uint32_t)(evs[i] & 0xffffffffu);
            if (code == 42)  { self.kbdShiftL = (val != 0); continue; }
            if (code == 54)  { self.kbdShiftR = (val != 0); continue; }
            if (code == 29)  { self.kbdCtrlL  = (val != 0); continue; }
            if (code == 97)  { self.kbdCtrlR  = (val != 0); continue; }
            if (code == 56)  { self.kbdAltL   = (val != 0); continue; }
            if (code == 100) { self.kbdAltR   = (val != 0); continue; }
            if (code == 125) { self.kbdMetaL  = (val != 0); continue; }
            if (code == 126) { self.kbdMetaR  = (val != 0); continue; }
            if (code == 58)  { if (val) self.kbdCapsLock = !self.kbdCapsLock; continue; }

            const XnuKeyMap *km = lookup_evdev_key(code);
            if (!km || targetPid <= 0)
                continue;

            BOOL shift = self.kbdShiftL || self.kbdShiftR;
            BOOL ctrl  = self.kbdCtrlL  || self.kbdCtrlR;
            BOOL alt   = self.kbdAltL   || self.kbdAltR;
            BOOL cmd   = self.kbdMetaL  || self.kbdMetaR;

            uint32_t mods = 0;
            if (shift) mods |= (uint32_t)NSEventModifierFlagShift;
            if (ctrl)  mods |= (uint32_t)NSEventModifierFlagControl;
            if (alt)   mods |= (uint32_t)NSEventModifierFlagOption;
            if (cmd)   mods |= (uint32_t)NSEventModifierFlagCommand;
            if (self.kbdCapsLock) mods |= (uint32_t)NSEventModifierFlagCapsLock;

            uint8_t ch = km->norm;
            if (ch >= 'a' && ch <= 'z') {
                if (ctrl)
                    ch = (uint8_t)(ch - 'a' + 1);
                else if (shift ^ self.kbdCapsLock)
                    ch = km->shift;
            } else if (shift && km->shift) {
                ch = km->shift;
            }

            XnuKbdPacket pkt = {};
            pkt.magic = kXnuKbdMagic;
            pkt.macKeyCode = km->mac;
            pkt.isDown = (val != 0) ? 1 : 0;
            pkt.isRepeat = (val == 2) ? 1 : 0;
            pkt.modifiers = mods;
            pkt.ch = ch;
            pkt.chNoMod = km->norm;
            send_kbd_packet_to_pid(self.kbdOutSock, targetPid, &pkt);
        }
        if (cnt < 16)
            break;
    }
}

// ---------------------------------------------------------------------------
// Periodic status & running-dot updates
// ---------------------------------------------------------------------------

- (void)updateClockAndStatus
{
    NSDateFormatter *fmt = [[NSDateFormatter alloc] init];
    fmt.dateFormat = @"EEE MMM d  h:mm a";
    self.clockLabel.stringValue = [fmt stringFromDate:[NSDate date]];

    NSString *ip = en0_ipv4();
    if (ip.length > 0)
        self.statusLabel.stringValue = [NSString stringWithFormat:@"%@  •  %@", self.gpuShortName, ip];
    else
        self.statusLabel.stringValue = self.gpuShortName;

    pid_t fp = read_focused_pid();
    NSString *appName = process_name_for_pid(fp) ?: @"Finder";
    if (![self.activeAppBtn.title isEqualToString:appName]) {
        self.activeAppBtn.title = appName;
        NSMutableAttributedString *attr = [[NSMutableAttributedString alloc] initWithString:appName attributes:@{
            NSFontAttributeName: [NSFont boldSystemFontOfSize:13.0],
            NSForegroundColorAttributeName: [NSColor colorWithWhite:1.0 alpha:0.96],
        }];
        self.activeAppBtn.attributedTitle = attr;
    }

    for (XnuDockItemButton *btn in self.dockButtons) {
        const XnuDockItemSpec *sp = &kDockSpecs[btn.specIndex];
        BOOL running = NO;
        if (sp->isAbout)
            running = (self.aboutWin && self.aboutWin.isVisible);
        else if (sp->procName)
            running = (find_process_by_name(sp->procName) > 0);
        if (btn.appRunning != running) {
            btn.appRunning = running;
            [btn setNeedsDisplay:YES];
        }
    }
}

- (void)applicationDidChangeScreenParameters:(NSNotification *)n
{
    (void)n;
    if (!NSScreen.mainScreen)
        return;
    NSRect scr = NSScreen.mainScreen.frame;
    [self.wallpaperWin setFrame:scr display:YES];
    self.wallpaperView.frame = NSMakeRect(0, 0, scr.size.width, scr.size.height);
    [self.menuBarWin setFrame:NSMakeRect(0, scr.size.height - kMenuBarH, scr.size.width, kMenuBarH) display:YES];
    NSRect df = self.dockWin.frame;
    df.origin.x = floor((scr.size.width - df.size.width) * 0.5);
    df.origin.y = 10.0;
    [self.dockWin setFrame:df display:YES];
}

- (void)applicationWillTerminate:(NSNotification *)n
{
    (void)n;
    if (self.kbdOutSock >= 0) {
        close(self.kbdOutSock);
        self.kbdOutSock = -1;
    }
    if (self.displaySleepAssertion != 0) {
        IOPMAssertionRelease(self.displaySleepAssertion);
        self.displaySleepAssertion = 0;
    }
}

- (void)applicationDidFinishLaunching:(NSNotification *)n
{
    (void)n;
    NSRect scr = NSScreen.mainScreen ? NSScreen.mainScreen.frame : NSMakeRect(0, 0, 1280, 800);
    [NSApp setAppearance:[NSAppearance appearanceNamed:NSAppearanceNameAqua]];

    IOPMAssertionID aid = 0;
    if (IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleDisplaySleep,
                                    kIOPMAssertionLevelOn,
                                    CFSTR("xnulinux macOS desktop active"),
                                    &aid) == kIOReturnSuccess) {
        self.displaySleepAssertion = aid;
    }

    self.metalDevice = MTLCreateSystemDefaultDevice();
    self.gpuFullName = self.metalDevice ? self.metalDevice.name : @"Metal";
    self.gpuShortName = [self shortGpuName:self.gpuFullName];

    // 1. Official macOS Wallpaper at kCGDesktopWindowLevel (behind Finder desktop icons)
    self.wallpaperWin = [[NSWindow alloc] initWithContentRect:scr
                                                    styleMask:NSWindowStyleMaskBorderless
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
    self.wallpaperWin.canBecomeVisibleWithoutLogin = YES;
    self.wallpaperWin.level = kCGDesktopWindowLevel;
    self.wallpaperWin.opaque = YES;
    self.wallpaperWin.hasShadow = NO;
    self.wallpaperWin.ignoresMouseEvents = YES;
    self.wallpaperView = [[XnuWallpaperView alloc] initWithFrame:NSMakeRect(0, 0, scr.size.width, scr.size.height)];
    self.wallpaperWin.contentView = self.wallpaperView;
    [self loadWallpaperAtPath:nil];
    [self.wallpaperWin orderFrontRegardless];

    // 2. Translucent macOS Menu Bar + Floating Glass Dock with real Apple icons
    [self buildMenuBarForScreen:scr];
    [self buildDockForScreen:scr];
    [self connectXnuInput];
    [self updateClockAndStatus];

    // 3. Auto-launch real native Apple Finder.app so real macOS desktop icons appear
    [self ensureFinderRunning];

    [NSTimer scheduledTimerWithTimeInterval:0.016 repeats:YES block:^(NSTimer *t) {
        (void)t;
        [self pollXnuInputKeys];
    }];

    [NSTimer scheduledTimerWithTimeInterval:1.5 repeats:YES block:^(NSTimer *t) {
        (void)t;
        if (is_login_done()) {
            [NSApp terminate:nil];
            return;
        }
        CGDirectDisplayID ids[4];
        uint32_t cnt = 0;
        if (CGGetOnlineDisplayList(4, ids, &cnt) != kCGErrorSuccess || cnt == 0) {
            if (++self.noDisplayTicks >= 3) {
                printf("xnu-desktop: display lost, exiting for clean respawn\n");
                fflush(stdout);
                _exit(1);
            }
            return;
        }
        self.noDisplayTicks = 0;
        [self ensureFinderRunning];
        [self updateClockAndStatus];
    }];

    printf("xnu-desktop: native macOS desktop ready (%.0fx%.0f gpu=%s wsPid=%d)\n",
           scr.size.width, scr.size.height, self.gpuFullName.UTF8String, (int)self.wsPid);
    fflush(stdout);

    if (self.exitAfterSec > 0) {
        int sec = self.exitAfterSec;
        [NSTimer scheduledTimerWithTimeInterval:(double)sec repeats:NO block:^(NSTimer *t) {
            (void)t;
            printf("xnu-desktop: exit-after %ds reached, halting\n", sec);
            fflush(stdout);
            system("halt -n -q");
        }];
    }
}

@end

int main(int argc, char **argv)
{
    int exitAfter = 0;
    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], "--exit-after") == 0)
            exitAfter = atoi(argv[i + 1]);
    }
    @autoreleasepool {
        pid_t wsPid = 0;
        for (int i = 0; i < 60; i++) {
            wsPid = find_process_by_name("WindowServer");
            if (wsPid > 0)
                break;
            usleep(250000);
        }
        if (wsPid <= 0) {
            printf("xnu-desktop: WindowServer not running yet, retrying via launchd\n");
            fflush(stdout);
            return 1;
        }

        BOOL haveDisplay = NO;
        for (int i = 0; i < 10; i++) {
            if (is_login_done())
                return 0;
            if (find_process_by_name("WindowServer") != wsPid) {
                printf("xnu-desktop: WindowServer restarted during startup, retrying\n");
                fflush(stdout);
                return 1;
            }
            CGDirectDisplayID ids[4];
            uint32_t cnt = 0;
            if (CGGetOnlineDisplayList(4, ids, &cnt) == kCGErrorSuccess && cnt > 0) {
                haveDisplay = YES;
                break;
            }
            usleep(500000);
        }
        if (is_login_done())
            return 0;
        if (!haveDisplay) {
            printf("xnu-desktop: no online display yet, exiting for clean respawn\n");
            fflush(stdout);
            return 1;
        }

        system("pkill -9 -f 'Installer Progress' 2>/dev/null || true");

        static dispatch_source_t sWsWatch = nil;
        sWsWatch = dispatch_source_create(
            DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
            dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
        dispatch_source_set_timer(sWsWatch, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC),
                                  NSEC_PER_SEC, NSEC_PER_SEC / 4);
        dispatch_source_set_event_handler(sWsWatch, ^{
            pid_t curWs = find_process_by_name("WindowServer");
            if (curWs != wsPid) {
                printf("xnu-desktop: WindowServer PID changed (%d -> %d), exiting for clean reconnect\n",
                       (int)wsPid, (int)curWs);
                fflush(stdout);
                _exit(1);
            }
        });
        dispatch_resume(sWsWatch);

        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
        XnuDesktopHost *host = [XnuDesktopHost new];
        host.wsPid = wsPid;
        host.exitAfterSec = exitAfter;
        host.kbdOutSock = -1;
        app.delegate = host;
        [app run];
    }
    return 0;
}
