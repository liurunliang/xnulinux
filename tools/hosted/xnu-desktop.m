// SPDX-License-Identifier: GPL-2.0-only
// Native macOS x86_64 Aqua Desktop Host for zero-hypervisor xnulinux.
//
// Launched by /Library/LaunchDaemons/xnulinux.desktop.plist once WindowServer
// brings up XnuIntelFramebuffer + XnuAGDC + CompositorMetal. On genuine Intel
// Macs where Apple's loginwindow completes login (kCGSessionLoginDoneKey = 1),
// this daemon exits immediately. On non-Apple x86_64 PCs (where loginwindow's
// and SystemUIServer's SG_PROTECTED_VERSION_1 __TEXT cannot run without an
// Apple SMC), it hosts an authentic macOS desktop environment around Apple's
// real unencrypted system applications and LaunchDaemons:
//   - Official macOS wallpaper from /System/Library/Desktop Pictures/ at
//     kCGDesktopWindowLevel behind real Apple Finder.app desktop icons
//   - Translucent NSVisualEffectView top menu bar at kCGMainMenuWindowLevel
//     dynamically mirroring the focused Apple app's real [NSApp mainMenu]
//   - Frosted-glass Control Center popover (Network, Metal GPU, Light/Dark
//     appearance sync across all apps, CPU/RAM stats, quick Wallpaper picker)
//   - Cmd+Space Spotlight app & file launcher + Cmd+Tab Application Switcher HUD
//   - Translucent NSVisualEffectView floating Dock with real Apple app icons,
//     click-to-focus/launch, and right-click Dock context menus
//   - XnuInput -> per-PID Unix datagram keyboard & menu router delivering native
//     keyDown/keyUp, Cmd shortcuts, menu actions, and raise/quit commands.

#import <Cocoa/Cocoa.h>
#import <ImageIO/ImageIO.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#import <Metal/Metal.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <libproc.h>
#include <net/if.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <unistd.h>

extern char **environ;

static const CGFloat kMenuBarH = 26.0;
static const CGFloat kDockIconSize = 44.0;
static const CGFloat kDockHeight = 62.0;

static const uint32_t kXnuKbdMagic   = 0x584B4244U; // 'XKBD'
static const uint32_t kXnuMenuMagic  = 0x584D4E55U; // 'XMNU'
static const uint32_t kXnuRaiseMagic = 0x58524149U; // 'XRAI'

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

static NSString *app_bundle_for_pid(pid_t pid)
{
    if (pid <= 1)
        return nil;
    char path[PROC_PIDPATHINFO_MAXSIZE];
    path[0] = '\0';
    if (proc_pidpath(pid, path, (uint32_t)sizeof(path)) <= 0)
        return nil;
    NSString *s = [NSString stringWithUTF8String:path];
    NSRange r = [s rangeOfString:@".app/"];
    if (r.location != NSNotFound)
        return [s substringToIndex:r.location + 4];
    return nil;
}

static BOOL is_excluded_gui_name(NSString *name)
{
    if (!name.length)
        return YES;
    static NSSet<NSString *> *sEx = nil;
    if (!sEx) {
        sEx = [NSSet setWithArray:@[
            @"WindowManager", @"Dock", @"Spotlight", @"WallpaperAgent",
            @"ControlCenter", @"SystemUIServer", @"loginwindow", @"xnu-desktop",
            @"quicklookd", @"QuickLookUIService",
        ]];
    }
    return [sEx containsObject:name];
}

static void cleanup_stale_ipc_files(void)
{
    DIR *d = opendir("/tmp");
    if (!d)
        return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        int pid = 0;
        if ((sscanf(de->d_name, "xnu-kbd-%d.sock", &pid) == 1 ||
             sscanf(de->d_name, "xnu-menu-%d.json", &pid) == 1) && pid > 1) {
            if (kill((pid_t)pid, 0) != 0 || !app_bundle_for_pid((pid_t)pid)) {
                char stale[256];
                snprintf(stale, sizeof(stale), "/tmp/%s", de->d_name);
                unlink(stale);
            }
        }
    }
    closedir(d);
}

static BOOL is_user_gui_app_pid(pid_t pid)
{
    if (pid <= 1 || kill(pid, 0) != 0)
        return NO;
    char path[PROC_PIDPATHINFO_MAXSIZE];
    path[0] = '\0';
    if (proc_pidpath(pid, path, (uint32_t)sizeof(path)) <= 0)
        return NO;
    NSString *s = [NSString stringWithUTF8String:path];
    if (![s containsString:@".app/Contents/MacOS/"])
        return NO;
    if ([s containsString:@".xpc/"] ||
        [s containsString:@"/XPCServices/"] ||
        [s containsString:@"/PlugIns/"] ||
        [s containsString:@"/Frameworks/"] ||
        [s containsString:@"/Helpers/"] ||
        [s containsString:@"/Library/LoginItems/"] ||
        [s containsString:@"/Support/"] ||
        [s containsString:@"/Resources/"])
        return NO;
    NSString *pname = process_name_for_pid(pid);
    if (is_excluded_gui_name(pname))
        return NO;
    return YES;
}

static NSArray<NSNumber *> *list_hooked_gui_pids(void)
{
    NSMutableSet<NSNumber *> *seen = [NSMutableSet set];
    DIR *d = opendir("/tmp");
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            int pid = 0;
            if (sscanf(de->d_name, "xnu-kbd-%d.sock", &pid) == 1 && pid > 1) {
                if (is_user_gui_app_pid((pid_t)pid)) {
                    [seen addObject:@(pid)];
                } else if (kill((pid_t)pid, 0) != 0) {
                    char stale[256];
                    snprintf(stale, sizeof(stale), "/tmp/%s", de->d_name);
                    unlink(stale);
                }
            }
        }
        closedir(d);
    }

    // Also include sandboxed Apple GUI apps (e.g., Grapher, Digital Color Meter)
    // whose App Sandbox prevents binding /tmp/xnu-kbd-<pid>.sock.
    int nbytes = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0);
    if (nbytes > 0) {
        size_t count = (size_t)nbytes / sizeof(pid_t) + 32;
        pid_t *pids = (pid_t *)calloc(count, sizeof(pid_t));
        if (pids) {
            int got = proc_listpids(PROC_ALL_PIDS, 0, pids, (int)(count * sizeof(pid_t)));
            if (got > 0) {
                size_t n = (size_t)got / sizeof(pid_t);
                for (size_t i = 0; i < n; i++) {
                    if (is_user_gui_app_pid(pids[i]))
                        [seen addObject:@((int)pids[i])];
                }
            }
            free(pids);
        }
    }

    NSArray<NSNumber *> *sorted = [[seen allObjects] sortedArrayUsingSelector:@selector(compare:)];
    return sorted;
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

static void write_appearance_file(BOOL dark)
{
    int fd = open("/tmp/xnu-appearance", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) {
        const char *s = dark ? "dark\n" : "light\n";
        (void)write(fd, s, strlen(s));
        close(fd);
        (void)chmod("/tmp/xnu-appearance", 0666);
    }
}

// ---------------------------------------------------------------------------
// Data models for Spotlight & App Switcher
// ---------------------------------------------------------------------------

@interface XnuSpotlightEntry : NSObject
@property (copy) NSString *name;
@property (copy) NSString *subtitle;
@property (copy) NSString *path;
@property (copy) NSString *execPath;
@property (strong) NSImage *icon;
@property BOOL isApp;
@end

@implementation XnuSpotlightEntry
@end

// ---------------------------------------------------------------------------
// Custom views: Wallpaper, Panel Window, Dock Button (with right-click menu)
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

@interface XnuClickThroughButton : NSButton
@end

@implementation XnuClickThroughButton
- (BOOL)acceptsFirstMouse:(NSEvent *)event
{
    (void)event;
    return YES;
}
@end

@class XnuDesktopHost;

@interface XnuDockItemButton : XnuClickThroughButton
@property NSInteger specIndex; // >=0 for pinned kDockSpecs, -1 for dynamic running app
@property pid_t dynamicPid;
@property (copy) NSString *dynamicTitle;
@property BOOL appRunning;
@property (weak) XnuDesktopHost *host;
@end

@interface XnuDesktopHost : NSObject <NSApplicationDelegate>
@property (strong) NSWindow *wallpaperWin;
@property (strong) XnuWallpaperView *wallpaperView;
@property (strong) XnuPanelWindow *menuBarWin;
@property (strong) NSView *dynamicMenuContainer;
@property (strong) XnuPanelWindow *menuPopoverWin;
@property (strong) XnuPanelWindow *menuSubPopoverWin;
@property (strong) NSArray<NSMenuItem *> *menuPopoverItems;
@property (strong) NSArray<NSMenuItem *> *menuSubPopoverItems;
@property (weak) NSButton *menuPopoverAnchor;
@property (strong) XnuPanelWindow *dockWin;
@property (strong) NSVisualEffectView *dockContentView;
@property (strong) NSArray<NSNumber *> *dockDynamicPids;
@property (strong) NSWindow *aboutWin;
@property (strong) NSWindow *forceQuitWin;
@property (strong) NSView *forceQuitListView;
@property (strong) XnuPanelWindow *controlCenterWin;
@property (strong) XnuPanelWindow *spotlightWin;
@property (strong) XnuPanelWindow *switcherWin;
@property CFAbsoluteTime lastFinderSpawnTime;

@property (strong) NSTextField *statusLabel;
@property (strong) NSTextField *clockLabel;
@property (strong) NSTextField *aboutMetalStatus;
@property (strong) NSMutableArray<XnuDockItemButton *> *dockButtons;

// Dynamic app menu state
@property pid_t lastMenuPid;
@property time_t lastMenuMtime;
@property (strong) NSArray<NSDictionary *> *currentAppMenus;

// Control Center live labels
@property (strong) NSTextField *ccNetDetail;
@property (strong) NSTextField *ccAppearanceDetail;
@property (strong) NSTextField *ccSysDetail;
@property (strong) NSButton *ccAppearanceBtn;
@property BOOL darkMode;

// Spotlight state
@property (strong) NSArray<XnuSpotlightEntry *> *spotlightIndex;
@property (strong) NSArray<XnuSpotlightEntry *> *spotlightMatches;
@property (strong) NSMutableString *spotlightQuery;
@property NSInteger spotlightSelected;
@property (strong) NSTextField *spotlightQueryLabel;
@property (strong) NSView *spotlightResultsView;

// Cmd+Tab App Switcher state
@property BOOL switcherActive;
@property (strong) NSArray<NSNumber *> *switcherPids;
@property NSInteger switcherSelected;
@property (strong) NSView *switcherContentView;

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
@property (copy) NSString *desktopUser;
@property int noDisplayTicks;
@property int exitAfterSec;

- (void)showDockContextMenuForButton:(XnuDockItemButton *)btn;
@end

@implementation XnuDockItemButton
- (void)drawRect:(NSRect)dirtyRect
{
    [super drawRect:dirtyRect];
    if (self.appRunning) {
        NSRect b = self.bounds;
        CGFloat dotY = self.isFlipped ? (b.size.height - 5.0) : 1.5;
        NSBezierPath *dot = [NSBezierPath bezierPathWithOvalInRect:
                             NSMakeRect((b.size.width - 4.0) * 0.5, dotY, 4.0, 4.0)];
        [[NSColor colorWithWhite:1.0 alpha:0.95] setFill];
        [dot fill];
    }
}

- (void)rightMouseDown:(NSEvent *)event
{
    (void)event;
    [self.host showDockContextMenuForButton:self];
}
@end

// ---------------------------------------------------------------------------
// Main Desktop Host Controller
// ---------------------------------------------------------------------------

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
    [envArr addObject:[@"HOME=/Users/" stringByAppendingString:self.desktopUser]];
    [envArr addObject:[@"USER=" stringByAppendingString:self.desktopUser]];
    [envArr addObject:[@"LOGNAME=" stringByAppendingString:self.desktopUser]];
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

- (void)sendControlCode:(uint8_t)code toPid:(pid_t)pid
{
    if (pid <= 1)
        return;
    XnuKbdPacket pkt = {};
    pkt.magic = kXnuRaiseMagic;
    pkt.isDown = code;
    send_kbd_packet_to_pid(self.kbdOutSock, pid, &pkt);
}

- (void)sendCmdNToPid:(pid_t)pid
{
    if (pid <= 1)
        return;
    XnuKbdPacket pkt = {};
    pkt.magic = kXnuKbdMagic;
    pkt.macKeyCode = 45; // kVK_ANSI_N
    pkt.isDown = 1;
    pkt.modifiers = (uint32_t)NSEventModifierFlagCommand;
    pkt.ch = 'n';
    pkt.chNoMod = 'n';
    send_kbd_packet_to_pid(self.kbdOutSock, pid, &pkt);
}

- (void)dismissMenuPopovers
{
    if (self.menuSubPopoverWin && self.menuSubPopoverWin.isVisible)
        [self.menuSubPopoverWin orderOut:nil];
    if (self.menuPopoverWin && self.menuPopoverWin.isVisible)
        [self.menuPopoverWin orderOut:nil];
    self.menuPopoverAnchor = nil;
    self.menuPopoverItems = nil;
    self.menuSubPopoverItems = nil;
}

- (void)dismissPopovers
{
    [self dismissMenuPopovers];
    if (self.controlCenterWin && self.controlCenterWin.isVisible)
        [self.controlCenterWin orderOut:nil];
    if (self.spotlightWin && self.spotlightWin.isVisible)
        [self.spotlightWin orderOut:nil];
}

- (void)openNewFinderWindow
{
    [self dismissPopovers];
    pid_t fpid = find_process_by_name("Finder");
    if (fpid <= 0) {
        self.lastFinderSpawnTime = CFAbsoluteTimeGetCurrent();
        [self spawnNativeApp:"/System/Library/CoreServices/Finder.app/Contents/MacOS/Finder"];
        return;
    }
    [self sendCmdNToPid:fpid];
}

- (void)ensureFinderRunning
{
    if (find_process_by_name("Finder") > 0)
        return;
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    if (self.lastFinderSpawnTime > 0 && (now - self.lastFinderSpawnTime) < 4.0)
        return;
    self.lastFinderSpawnTime = now;
    [self spawnNativeApp:"/System/Library/CoreServices/Finder.app/Contents/MacOS/Finder"];
}

- (void)launchDockSpecIndex:(NSInteger)idx
{
    [self dismissPopovers];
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
        pid_t existing = sp->procName ? find_process_by_name(sp->procName) : 0;
        if (existing > 0) {
            // Bring running app to front (or open a new window if none visible)
            [self sendControlCode:0 toPid:existing];
            return;
        }
        [self spawnNativeApp:sp->execPath];
    }
}

- (void)dockButtonClicked:(XnuDockItemButton *)sender
{
    if (sender.specIndex < 0 && sender.dynamicPid > 1) {
        [self dismissPopovers];
        [self sendControlCode:0 toPid:sender.dynamicPid];
        return;
    }
    [self launchDockSpecIndex:sender.specIndex];
}

- (void)showDockContextMenuForButton:(XnuDockItemButton *)btn
{
    [self dismissPopovers];
    if (btn.specIndex < 0 && btn.dynamicPid > 1) {
        NSMenu *m = [[NSMenu alloc] initWithTitle:btn.dynamicTitle ?: @"App"];
        NSMenuItem *show = [m addItemWithTitle:@"Bring to Front" action:@selector(dockCtxRaise:) keyEquivalent:@""];
        show.target = self;
        show.tag = (NSInteger)btn.dynamicPid;
        NSMenuItem *neww = [m addItemWithTitle:@"New Window" action:@selector(dockCtxNewWin:) keyEquivalent:@""];
        neww.target = self;
        neww.tag = (NSInteger)btn.dynamicPid;
        [m addItem:[NSMenuItem separatorItem]];
        NSMenuItem *quit = [m addItemWithTitle:@"Quit" action:@selector(dockCtxQuit:) keyEquivalent:@""];
        quit.target = self;
        quit.tag = (NSInteger)btn.dynamicPid;
        [self showPopupMenu:m aboveButton:btn];
        return;
    }
    NSInteger idx = btn.specIndex;
    if (idx < 0 || (size_t)idx >= kDockSpecCount)
        return;
    const XnuDockItemSpec *sp = &kDockSpecs[idx];
    if (sp->isAbout) {
        [self showAboutThisMac:nil];
        return;
    }
    NSMenu *m = [[NSMenu alloc] initWithTitle:[NSString stringWithUTF8String:sp->title]];
    pid_t existing = sp->procName ? find_process_by_name(sp->procName) : 0;
    if (existing > 0) {
        NSMenuItem *show = [m addItemWithTitle:@"Bring to Front" action:@selector(dockCtxRaise:) keyEquivalent:@""];
        show.target = self;
        show.tag = (NSInteger)existing;

        NSMenuItem *neww = [m addItemWithTitle:@"New Window" action:@selector(dockCtxNewWin:) keyEquivalent:@""];
        neww.target = self;
        neww.tag = (NSInteger)existing;

        [m addItem:[NSMenuItem separatorItem]];
        NSMenuItem *quit = [m addItemWithTitle:@"Quit" action:@selector(dockCtxQuit:) keyEquivalent:@""];
        quit.target = self;
        quit.tag = (NSInteger)existing;
    } else {
        NSMenuItem *open = [m addItemWithTitle:@"Open" action:@selector(menuLaunchAppByTag:) keyEquivalent:@""];
        open.target = self;
        open.tag = idx;
    }
    [self showPopupMenu:m aboveButton:btn];
}

- (void)dockCtxRaise:(NSMenuItem *)sender { [self sendControlCode:0 toPid:(pid_t)sender.tag]; }
- (void)dockCtxNewWin:(NSMenuItem *)sender { [self sendCmdNToPid:(pid_t)sender.tag]; }
- (void)dockCtxQuit:(NSMenuItem *)sender { [self sendControlCode:1 toPid:(pid_t)sender.tag]; }

// ---------------------------------------------------------------------------
// Light / Dark appearance toggle (live broadcast to all hooked Apple apps)
// ---------------------------------------------------------------------------

- (void)applyDarkMode:(BOOL)dark
{
    self.darkMode = dark;
    write_appearance_file(dark);
    NSAppearanceName name = dark ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua;
    NSAppearance *app = [NSAppearance appearanceNamed:name];
    [NSApp setAppearance:app];
    if (self.aboutWin)
        self.aboutWin.appearance = app;
    if (self.forceQuitWin)
        self.forceQuitWin.appearance = app;
    for (NSNumber *n in list_hooked_gui_pids())
        [self sendControlCode:2 toPid:(pid_t)n.intValue];
    [self refreshControlCenterLabels];
}

- (void)toggleDarkMode:(id)sender
{
    (void)sender;
    [self applyDarkMode:!self.darkMode];
}

// ---------------------------------------------------------------------------
// Menu Bar construction & dynamic active-app menus
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Frosted-Glass Non-Blocking Menu Popover (works cleanly in pre-login sessions)
// ---------------------------------------------------------------------------

static NSString *format_shortcut_label(NSMenuItem *mi)
{
    NSString *ke = mi.keyEquivalent;
    if (!ke.length)
        return @"";
    NSEventModifierFlags m = mi.keyEquivalentModifierMask;
    NSMutableString *s = [NSMutableString string];
    if (m & NSEventModifierFlagControl) [s appendString:@"\u2303"];
    if (m & NSEventModifierFlagOption)  [s appendString:@"\u2325"];
    if (m & NSEventModifierFlagShift)   [s appendString:@"\u21E7"];
    if (m & NSEventModifierFlagCommand) [s appendString:@"\u2318"];
    unichar c = [ke characterAtIndex:0];
    if (c == '\b' || c == 0x7f)      [s appendString:@"\u232B"];
    else if (c == '\r' || c == '\n') [s appendString:@"\u21A9"];
    else if (c == 0x1b)              [s appendString:@"\u238B"];
    else if (c == '\t')              [s appendString:@"\u21E5"];
    else if (c >= 0x20 && c < 0x7f)  [s appendString:[ke uppercaseString]];
    return s;
}

- (XnuPanelWindow *)buildMenuPopoverWindowForMenu:(NSMenu *)menu
                                         atOrigin:(NSPoint)origin
                                          isSubmenu:(BOOL)isSub
{
    NSRect scr = NSScreen.mainScreen ? NSScreen.mainScreen.frame : NSMakeRect(0, 0, 1280, 800);
    NSArray<NSMenuItem *> *raw = menu.itemArray;
    NSMutableArray<NSMenuItem *> *visible = [NSMutableArray array];
    for (NSMenuItem *it in raw) {
        if (it.isHidden)
            continue;
        if (it.isSeparatorItem) {
            if (visible.count == 0 || visible.lastObject.isSeparatorItem)
                continue;
        }
        [visible addObject:it];
        if (visible.count >= 26)
            break;
    }
    while (visible.count > 0 && visible.lastObject.isSeparatorItem)
        [visible removeLastObject];
    if (visible.count == 0)
        return nil;

    CGFloat padY = 6.0;
    CGFloat rowH = 24.0;
    CGFloat sepH = 9.0;
    CGFloat maxTextW = 148.0;
    CGFloat totalH = padY * 2.0;
    NSFont *fnt = [NSFont systemFontOfSize:13.0 weight:NSFontWeightRegular];
    for (NSMenuItem *it in visible) {
        if (it.isSeparatorItem) {
            totalH += sepH;
        } else {
            totalH += rowH;
            CGFloat tw = ceil([it.title sizeWithAttributes:@{NSFontAttributeName: fnt}].width);
            NSString *sc = format_shortcut_label(it);
            CGFloat sw = sc.length ? ceil([sc sizeWithAttributes:@{NSFontAttributeName: fnt}].width) + 18.0 : 0.0;
            if (it.hasSubmenu)
                sw = MAX(sw, 20.0);
            maxTextW = MAX(maxTextW, tw + sw + 34.0);
        }
    }
    CGFloat w = MIN(310.0, MAX(190.0, maxTextW));
    CGFloat h = MIN(scr.size.height - kMenuBarH - 24.0, totalH);
    CGFloat x = MAX(6.0, MIN(scr.size.width - w - 6.0, origin.x));
    CGFloat y = MAX(12.0, MIN(scr.size.height - kMenuBarH - h - 2.0, origin.y));

    XnuPanelWindow *win = [[XnuPanelWindow alloc] initWithContentRect:NSMakeRect(x, y, w, h)
                                                            styleMask:NSWindowStyleMaskBorderless
                                                              backing:NSBackingStoreBuffered
                                                                defer:NO];
    win.canBecomeVisibleWithoutLogin = YES;
    win.level = kCGPopUpMenuWindowLevel + (isSub ? 3 : 2);
    win.opaque = NO;
    win.hasShadow = YES;
    win.backgroundColor = [NSColor clearColor];

    NSVisualEffectView *ve = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, w, h)];
    ve.material = NSVisualEffectMaterialPopover;
    ve.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    ve.state = NSVisualEffectStateActive;
    ve.appearance = [NSAppearance appearanceNamed:NSAppearanceNameVibrantDark];
    ve.wantsLayer = YES;
    ve.layer.cornerRadius = 11.0;
    ve.layer.masksToBounds = YES;
    ve.layer.borderWidth = 0.9;
    ve.layer.borderColor = [NSColor colorWithWhite:1.0 alpha:0.22].CGColor;
    win.contentView = ve;

    if (isSub)
        self.menuSubPopoverItems = visible;
    else
        self.menuPopoverItems = visible;

    CGFloat curY = h - padY;
    for (NSUInteger i = 0; i < visible.count; i++) {
        NSMenuItem *it = visible[i];
        if (it.isSeparatorItem) {
            curY -= sepH;
            NSView *line = [[NSView alloc] initWithFrame:NSMakeRect(12, curY + 4.0, w - 24, 1.0)];
            line.wantsLayer = YES;
            line.layer.backgroundColor = [NSColor colorWithWhite:1.0 alpha:0.16].CGColor;
            [ve addSubview:line];
            continue;
        }
        curY -= rowH;
        if (curY < 4.0)
            break;
        XnuClickThroughButton *row = [[XnuClickThroughButton alloc] initWithFrame:NSMakeRect(6, curY, w - 12, rowH)];
        row.bordered = NO;
        row.title = @"";
        row.tag = (NSInteger)i;
        row.enabled = (it.isEnabled || it.hasSubmenu);
        row.target = self;
        row.action = isSub ? @selector(menuSubPopoverRowClicked:) : @selector(menuPopoverRowClicked:);

        CGFloat alpha = (it.isEnabled || it.hasSubmenu) ? 0.95 : 0.36;
        if (it.state == NSControlStateValueOn) {
            NSTextField *chk = [NSTextField labelWithString:@"\u2713"];
            chk.font = [NSFont systemFontOfSize:12.0 weight:NSFontWeightBold];
            chk.textColor = [NSColor colorWithWhite:1.0 alpha:alpha];
            chk.frame = NSMakeRect(4, 3, 14, 17);
            [row addSubview:chk];
        }

        NSString *rightText = it.hasSubmenu ? @"\u25B8" : format_shortcut_label(it);
        CGFloat lblW = rightText.length > 0 ? (w - 76.0) : (w - 30.0);
        NSTextField *lbl = [NSTextField labelWithString:it.title ?: @""];
        lbl.font = fnt;
        lbl.textColor = [NSColor colorWithWhite:1.0 alpha:alpha];
        lbl.lineBreakMode = NSLineBreakByTruncatingTail;
        lbl.frame = NSMakeRect(18, 3, lblW, 17);
        [row addSubview:lbl];

        if (rightText.length > 0) {
            NSTextField *sc = [NSTextField labelWithString:rightText];
            sc.font = [NSFont systemFontOfSize:12.0];
            sc.textColor = [NSColor colorWithWhite:1.0 alpha:(alpha * 0.70)];
            sc.alignment = NSTextAlignmentRight;
            sc.frame = NSMakeRect(w - 72, 3, 52, 17);
            [row addSubview:sc];
        }

        [ve addSubview:row];
    }
    return win;
}

- (void)invokePopoverMenuItem:(NSMenuItem *)it fromRowButton:(NSButton *)rowBtn isSub:(BOOL)isSub
{
    if (!it)
        return;
    if (it.hasSubmenu && !isSub) {
        if (self.menuSubPopoverWin && self.menuSubPopoverWin.isVisible)
            [self.menuSubPopoverWin orderOut:nil];
        NSRect winF = self.menuPopoverWin.frame;
        NSRect rowInWin = [rowBtn convertRect:rowBtn.bounds toView:nil];
        CGFloat subX = winF.origin.x + winF.size.width + 4.0;
        CGFloat subY = winF.origin.y + rowInWin.origin.y - 80.0;
        XnuPanelWindow *subW = [self buildMenuPopoverWindowForMenu:it.submenu
                                                          atOrigin:NSMakePoint(subX, subY)
                                                         isSubmenu:YES];
        self.menuSubPopoverWin = subW;
        [subW orderFrontRegardless];
        return;
    }
    [self dismissMenuPopovers];
    if (it.action && it.target) {
        #pragma clang diagnostic push
        #pragma clang diagnostic ignored "-Warc-performSelector-leaks"
        [it.target performSelector:it.action withObject:it];
        #pragma clang diagnostic pop
    }
}

- (void)menuPopoverRowClicked:(NSButton *)sender
{
    NSInteger idx = sender.tag;
    if (idx >= 0 && (NSUInteger)idx < self.menuPopoverItems.count)
        [self invokePopoverMenuItem:self.menuPopoverItems[(NSUInteger)idx] fromRowButton:sender isSub:NO];
}

- (void)menuSubPopoverRowClicked:(NSButton *)sender
{
    NSInteger idx = sender.tag;
    if (idx >= 0 && (NSUInteger)idx < self.menuSubPopoverItems.count)
        [self invokePopoverMenuItem:self.menuSubPopoverItems[(NSUInteger)idx] fromRowButton:sender isSub:YES];
}

- (void)showPopupMenu:(NSMenu *)menu underButton:(NSButton *)btn
{
    if (!menu || !btn)
        return;
    if (self.menuPopoverWin && self.menuPopoverWin.isVisible && self.menuPopoverAnchor == btn) {
        [self dismissMenuPopovers];
        return;
    }
    [self dismissPopovers];
    NSRect rInWin = [btn convertRect:btn.bounds toView:nil];
    NSRect rOnScr = [btn.window convertRectToScreen:rInWin];
    XnuPanelWindow *w = [self buildMenuPopoverWindowForMenu:menu
                                                   atOrigin:NSMakePoint(rOnScr.origin.x, 0)
                                                  isSubmenu:NO];
    if (!w)
        return;
    NSRect wf = w.frame;
    wf.origin.y = MAX(12.0, rOnScr.origin.y - wf.size.height - 3.0);
    [w setFrame:wf display:NO];
    self.menuPopoverWin = w;
    self.menuPopoverAnchor = btn;
    [w orderFrontRegardless];
}

- (void)showPopupMenu:(NSMenu *)menu aboveButton:(NSButton *)btn
{
    if (!menu || !btn)
        return;
    [self dismissPopovers];
    NSRect rInWin = [btn convertRect:btn.bounds toView:nil];
    NSRect rOnScr = [btn.window convertRectToScreen:rInWin];
    XnuPanelWindow *w = [self buildMenuPopoverWindowForMenu:menu
                                                   atOrigin:NSMakePoint(rOnScr.origin.x, rOnScr.origin.y + rOnScr.size.height + 10.0)
                                                  isSubmenu:NO];
    if (!w)
        return;
    self.menuPopoverWin = w;
    self.menuPopoverAnchor = btn;
    [w orderFrontRegardless];
}

- (void)appleMenuClicked:(NSButton *)sender
{
    NSMenu *m = [[NSMenu alloc] initWithTitle:@"Apple"];
    [[m addItemWithTitle:@"About This Mac" action:@selector(showAboutThisMac:) keyEquivalent:@""] setTarget:self];
    [[m addItemWithTitle:@"System Information..." action:@selector(menuLaunchSysInfo:) keyEquivalent:@""] setTarget:self];
    [m addItem:[NSMenuItem separatorItem]];
    [[m addItemWithTitle:@"Control Center..." action:@selector(toggleControlCenter:) keyEquivalent:@""] setTarget:self];
    [[m addItemWithTitle:@"Spotlight Search..." action:@selector(toggleSpotlight:) keyEquivalent:@""] setTarget:self];
    [[m addItemWithTitle:self.darkMode ? @"Switch to Light Appearance" : @"Switch to Dark Appearance"
                  action:@selector(toggleDarkMode:) keyEquivalent:@""] setTarget:self];
    [m addItem:[NSMenuItem separatorItem]];
    [[m addItemWithTitle:@"Force Quit..." action:@selector(showForceQuitPanel:) keyEquivalent:@""] setTarget:self];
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

- (void)dynamicMenuButtonClicked:(NSButton *)sender
{
    NSInteger idx = sender.tag;
    if (idx < 0 || (NSUInteger)idx >= self.currentAppMenus.count || self.lastMenuPid <= 1)
        return;
    NSDictionary *md = self.currentAppMenus[(NSUInteger)idx];
    NSString *title = md[@"title"] ?: @"Menu";
    NSNumber *realMenuIdx = md[@"idx"] ?: @(idx);
    NSArray *items = md[@"items"];
    NSMenu *m = [[NSMenu alloc] initWithTitle:title];
    m.autoenablesItems = NO;
    for (NSDictionary *it in items) {
        if ([it[@"sep"] boolValue]) {
            [m addItem:[NSMenuItem separatorItem]];
            continue;
        }
        NSString *itTitle = it[@"title"] ?: @"";
        if (!itTitle.length)
            continue;
        NSString *ke = it[@"key"] ?: @"";
        NSMenuItem *mi = [m addItemWithTitle:itTitle action:@selector(invokeRemoteMenuItem:) keyEquivalent:ke];
        NSNumber *mods = it[@"mods"];
        if (mods && ke.length > 0)
            mi.keyEquivalentModifierMask = (NSEventModifierFlags)mods.unsignedIntegerValue;
        mi.target = self;
        mi.enabled = [it[@"enabled"] boolValue];
        mi.representedObject = @{
            @"pid": @(self.lastMenuPid),
            @"menuIdx": realMenuIdx,
            @"itemIdx": it[@"idx"] ?: @(0),
        };
    }
    [self showPopupMenu:m underButton:sender];
}

- (void)invokeRemoteMenuItem:(NSMenuItem *)sender
{
    NSDictionary *info = sender.representedObject;
    if (![info isKindOfClass:[NSDictionary class]])
        return;
    pid_t pid = (pid_t)[info[@"pid"] intValue];
    uint16_t menuIdx = (uint16_t)[info[@"menuIdx"] unsignedShortValue];
    uint16_t itemIdx = (uint16_t)[info[@"itemIdx"] unsignedShortValue];
    XnuKbdPacket pkt = {};
    pkt.magic = kXnuMenuMagic;
    pkt.macKeyCode = menuIdx;
    pkt.reserved = itemIdx;
    send_kbd_packet_to_pid(self.kbdOutSock, pid, &pkt);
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
    self.lastFinderSpawnTime = 0;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.6 * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{ [self ensureFinderRunning]; });
}
- (void)menuShutDown:(id)s { (void)s; system("halt -n -q"); }

- (NSButton *)makeMenuBarButton:(NSString *)title frame:(NSRect)f bold:(BOOL)bold action:(SEL)act
{
    XnuClickThroughButton *b = [[XnuClickThroughButton alloc] initWithFrame:f];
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

- (NSButton *)makeMenuBarSymbolButton:(NSString *)symbolName fallback:(NSString *)fallback
                                frame:(NSRect)f action:(SEL)act tooltip:(NSString *)tip
{
    XnuClickThroughButton *b = [[XnuClickThroughButton alloc] initWithFrame:f];
    b.bordered = NO;
    b.bezelStyle = NSBezelStyleRecessed;
    b.toolTip = tip;
    b.target = self;
    b.action = act;
    NSImage *img = [NSImage imageWithSystemSymbolName:symbolName accessibilityDescription:tip];
    if (img) {
        NSImageSymbolConfiguration *cfg = [NSImageSymbolConfiguration configurationWithPointSize:13.0 weight:NSFontWeightMedium];
        img = [img imageWithSymbolConfiguration:cfg] ?: img;
        img.template = YES;
        b.image = img;
        b.imagePosition = NSImageOnly;
        b.contentTintColor = [NSColor colorWithWhite:1.0 alpha:0.95];
    } else {
        b.title = fallback;
        b.font = [NSFont systemFontOfSize:13.0 weight:NSFontWeightMedium];
        b.contentTintColor = [NSColor whiteColor];
    }
    return b;
}

- (void)populateFallbackMenuBar:(NSString *)appName
{
    for (NSView *v in [self.dynamicMenuContainer.subviews copy])
        [v removeFromSuperview];
    self.currentAppMenus = nil;
    CGFloat x = 0;
    NSString *nm = appName.length ? appName : @"Finder";
    CGFloat w0 = ceil([nm sizeWithAttributes:@{NSFontAttributeName: [NSFont boldSystemFontOfSize:13.0]}].width) + 14.0;
    NSButton *b0 = [self makeMenuBarButton:nm frame:NSMakeRect(x, 2, w0, 22) bold:YES action:@selector(appsMenuClicked:)];
    [self.dynamicMenuContainer addSubview:b0];
    x += w0 + 2.0;

    NSButton *bFile = [self makeMenuBarButton:@"File" frame:NSMakeRect(x, 2, 40, 22) bold:NO action:@selector(fileMenuClicked:)];
    [self.dynamicMenuContainer addSubview:bFile];
    x += 42.0;

    NSButton *bApps = [self makeMenuBarButton:@"Applications" frame:NSMakeRect(x, 2, 92, 22) bold:NO action:@selector(appsMenuClicked:)];
    [self.dynamicMenuContainer addSubview:bApps];
}

- (void)refreshDynamicMenuBarForPid:(pid_t)fp
{
    if (fp <= 1)
        fp = find_process_by_name("Finder");
    NSString *fallbackName = process_name_for_pid(fp) ?: @"Finder";
    if (fp <= 1) {
        if (self.lastMenuPid != 0) {
            self.lastMenuPid = 0;
            self.lastMenuMtime = 0;
            [self populateFallbackMenuBar:fallbackName];
        }
        return;
    }

    char path[128];
    snprintf(path, sizeof(path), "/tmp/xnu-menu-%d.json", (int)fp);
    struct stat st = {};
    if (stat(path, &st) != 0) {
        if (self.lastMenuPid != fp) {
            self.lastMenuPid = fp;
            self.lastMenuMtime = 0;
            [self sendControlCode:3 toPid:fp]; // ask app to export menu JSON
            [self populateFallbackMenuBar:fallbackName];
        }
        return;
    }

    if (self.lastMenuPid == fp && self.lastMenuMtime == st.st_mtime)
        return;

    NSData *data = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:path]];
    if (!data)
        return;
    NSDictionary *obj = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    NSArray<NSDictionary *> *menus = obj[@"menus"];
    if (![menus isKindOfClass:[NSArray class]] || menus.count == 0) {
        self.lastMenuPid = fp;
        self.lastMenuMtime = st.st_mtime;
        [self populateFallbackMenuBar:fallbackName];
        return;
    }

    self.lastMenuPid = fp;
    self.lastMenuMtime = st.st_mtime;
    self.currentAppMenus = menus;

    for (NSView *v in [self.dynamicMenuContainer.subviews copy])
        [v removeFromSuperview];

    CGFloat maxX = self.dynamicMenuContainer.bounds.size.width;
    CGFloat x = 0;
    for (NSUInteger i = 0; i < menus.count && i < 9; i++) {
        NSString *t = menus[i][@"title"];
        if (!t.length)
            continue;
        BOOL bold = (i == 0);
        NSFont *fnt = bold ? [NSFont boldSystemFontOfSize:13.0] : [NSFont systemFontOfSize:13.0 weight:NSFontWeightMedium];
        CGFloat w = ceil([t sizeWithAttributes:@{NSFontAttributeName: fnt}].width) + 14.0;
        if (x + w > maxX - 90.0 && i > 0)
            break;
        NSButton *b = [self makeMenuBarButton:t frame:NSMakeRect(x, 2, w, 22)
                                         bold:bold action:@selector(dynamicMenuButtonClicked:)];
        b.tag = (NSInteger)i;
        [self.dynamicMenuContainer addSubview:b];
        x += w + 2.0;
    }

    if (x + 88.0 <= maxX) {
        NSButton *bApps = [self makeMenuBarButton:@"Apps" frame:NSMakeRect(x + 4.0, 2, 48, 22)
                                             bold:NO action:@selector(appsMenuClicked:)];
        [self.dynamicMenuContainer addSubview:bApps];
    }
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

    NSView *hair = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, scr.size.width, 1.0)];
    hair.wantsLayer = YES;
    hair.layer.backgroundColor = [NSColor colorWithWhite:1.0 alpha:0.14].CGColor;
    hair.autoresizingMask = NSViewWidthSizable;
    [ve addSubview:hair];

    NSButton *appleBtn = [self makeMenuBarButton:@"\uF8FF" frame:NSMakeRect(10, 2, 28, 22)
                                            bold:YES action:@selector(appleMenuClicked:)];
    [ve addSubview:appleBtn];

    CGFloat rightClusterW = 470.0;
    self.dynamicMenuContainer = [[NSView alloc] initWithFrame:NSMakeRect(40, 0, MAX(200.0, scr.size.width - rightClusterW - 44.0), kMenuBarH)];
    self.dynamicMenuContainer.autoresizingMask = NSViewWidthSizable;
    [ve addSubview:self.dynamicMenuContainer];
    [self populateFallbackMenuBar:@"Finder"];

    // Right side: status | Spotlight icon | Control Center icon | Clock
    self.clockLabel = [NSTextField labelWithString:@""];
    self.clockLabel.font = [NSFont systemFontOfSize:13.0 weight:NSFontWeightMedium];
    self.clockLabel.textColor = [NSColor colorWithWhite:1.0 alpha:0.96];
    self.clockLabel.alignment = NSTextAlignmentRight;
    self.clockLabel.frame = NSMakeRect(scr.size.width - 170, 4, 158, 18);
    self.clockLabel.autoresizingMask = NSViewMinXMargin;
    [ve addSubview:self.clockLabel];

    NSButton *ccBtn = [self makeMenuBarSymbolButton:@"switch.2" fallback:@"\u2630"
                                              frame:NSMakeRect(scr.size.width - 202, 2, 28, 22)
                                             action:@selector(toggleControlCenter:)
                                            tooltip:@"Control Center"];
    ccBtn.autoresizingMask = NSViewMinXMargin;
    [ve addSubview:ccBtn];

    NSButton *spotBtn = [self makeMenuBarSymbolButton:@"magnifyingglass" fallback:@"\u2315"
                                                frame:NSMakeRect(scr.size.width - 232, 2, 28, 22)
                                               action:@selector(toggleSpotlight:)
                                              tooltip:@"Spotlight Search (Cmd+Space)"];
    spotBtn.autoresizingMask = NSViewMinXMargin;
    [ve addSubview:spotBtn];

    self.statusLabel = [NSTextField labelWithString:@""];
    self.statusLabel.font = [NSFont systemFontOfSize:11.5 weight:NSFontWeightRegular];
    self.statusLabel.textColor = [NSColor colorWithWhite:1.0 alpha:0.78];
    self.statusLabel.alignment = NSTextAlignmentRight;
    self.statusLabel.frame = NSMakeRect(scr.size.width - 472, 5, 232, 16);
    self.statusLabel.autoresizingMask = NSViewMinXMargin;
    [ve addSubview:self.statusLabel];

    [self.menuBarWin orderFrontRegardless];
}

// ---------------------------------------------------------------------------
// Frosted-Glass Control Center Popover
// ---------------------------------------------------------------------------

- (NSView *)makeCCTileWithFrame:(NSRect)f
{
    NSView *v = [[NSView alloc] initWithFrame:f];
    v.wantsLayer = YES;
    v.layer.backgroundColor = [NSColor colorWithWhite:1.0 alpha:0.10].CGColor;
    v.layer.cornerRadius = 12.0;
    v.layer.borderWidth = 0.8;
    v.layer.borderColor = [NSColor colorWithWhite:1.0 alpha:0.16].CGColor;
    return v;
}

- (void)refreshControlCenterLabels
{
    if (!self.controlCenterWin)
        return;
    NSString *ip = en0_ipv4();
    self.ccNetDetail.stringValue = ip.length ? [NSString stringWithFormat:@"Connected • %@", ip] : @"No IPv4 address";
    self.ccAppearanceDetail.stringValue = self.darkMode ? @"Dark Mode (Active)" : @"Light Mode (Active)";
    self.ccAppearanceBtn.title = self.darkMode ? @"Light" : @"Dark";
    uint64_t memGB = sysctl_u64("hw.memsize") / (1024ULL * 1024ULL * 1024ULL);
    uint64_t cpus = sysctl_u64("hw.ncpu");
    NSUInteger apps = list_hooked_gui_pids().count;
    self.ccSysDetail.stringValue = [NSString stringWithFormat:@"%llu CPUs • %llu GB RAM • %lu GUI %@",
                                    (unsigned long long)cpus, (unsigned long long)memGB,
                                    (unsigned long)apps, apps == 1 ? @"app" : @"apps"];
}

- (void)ccWallpaperPreset:(NSButton *)sender
{
    NSArray<NSString *> *wps = kDefaultWallpapers();
    if (sender.tag >= 0 && (NSUInteger)sender.tag < wps.count)
        [self loadWallpaperAtPath:wps[(NSUInteger)sender.tag]];
}

- (void)toggleControlCenter:(id)sender
{
    (void)sender;
    [self dismissMenuPopovers];
    if (self.spotlightWin && self.spotlightWin.isVisible)
        [self.spotlightWin orderOut:nil];
    if (self.controlCenterWin && self.controlCenterWin.isVisible) {
        [self.controlCenterWin orderOut:nil];
        return;
    }
    if (!self.controlCenterWin) {
        NSRect scr = NSScreen.mainScreen ? NSScreen.mainScreen.frame : NSMakeRect(0, 0, 1280, 800);
        CGFloat w = 316.0, h = 342.0;
        NSRect f = NSMakeRect(scr.size.width - w - 10.0, scr.size.height - kMenuBarH - h - 8.0, w, h);
        XnuPanelWindow *win = [[XnuPanelWindow alloc] initWithContentRect:f
                                                                styleMask:NSWindowStyleMaskBorderless
                                                                  backing:NSBackingStoreBuffered
                                                                    defer:NO];
        win.canBecomeVisibleWithoutLogin = YES;
        win.level = kCGPopUpMenuWindowLevel;
        win.opaque = NO;
        win.hasShadow = YES;
        win.backgroundColor = [NSColor clearColor];

        NSVisualEffectView *ve = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, w, h)];
        ve.material = NSVisualEffectMaterialPopover;
        ve.blendingMode = NSVisualEffectBlendingModeBehindWindow;
        ve.state = NSVisualEffectStateActive;
        ve.appearance = [NSAppearance appearanceNamed:NSAppearanceNameVibrantDark];
        ve.wantsLayer = YES;
        ve.layer.cornerRadius = 18.0;
        ve.layer.masksToBounds = YES;
        ve.layer.borderWidth = 1.0;
        ve.layer.borderColor = [NSColor colorWithWhite:1.0 alpha:0.22].CGColor;
        win.contentView = ve;

        // Title
        NSTextField *hdr = [NSTextField labelWithString:@"Control Center"];
        hdr.font = [NSFont systemFontOfSize:13.0 weight:NSFontWeightSemibold];
        hdr.textColor = [NSColor colorWithWhite:1.0 alpha:0.92];
        hdr.frame = NSMakeRect(16, h - 30, 180, 18);
        [ve addSubview:hdr];

        // Tile 1: Network (en0)
        NSView *tNet = [self makeCCTileWithFrame:NSMakeRect(12, h - 88, w - 24, 50)];
        NSTextField *netT = [NSTextField labelWithString:@"Network (en0)"];
        netT.font = [NSFont systemFontOfSize:12.5 weight:NSFontWeightSemibold];
        netT.textColor = [NSColor whiteColor];
        netT.frame = NSMakeRect(12, 26, w - 48, 17);
        [tNet addSubview:netT];
        self.ccNetDetail = [NSTextField labelWithString:@""];
        self.ccNetDetail.font = [NSFont systemFontOfSize:11.5];
        self.ccNetDetail.textColor = [NSColor colorWithWhite:1.0 alpha:0.75];
        self.ccNetDetail.frame = NSMakeRect(12, 8, w - 48, 16);
        [tNet addSubview:self.ccNetDetail];
        [ve addSubview:tNet];

        // Tile 2: Display & GPU
        NSView *tGpu = [self makeCCTileWithFrame:NSMakeRect(12, h - 146, w - 24, 50)];
        NSTextField *gpuT = [NSTextField labelWithString:@"Display & Metal GPU"];
        gpuT.font = [NSFont systemFontOfSize:12.5 weight:NSFontWeightSemibold];
        gpuT.textColor = [NSColor whiteColor];
        gpuT.frame = NSMakeRect(12, 26, w - 48, 17);
        [tGpu addSubview:gpuT];
        NSTextField *gpuD = [NSTextField labelWithString:[NSString stringWithFormat:@"%@ • CompositorMetal 60Hz", self.gpuShortName]];
        gpuD.font = [NSFont systemFontOfSize:11.5];
        gpuD.textColor = [NSColor colorWithWhite:1.0 alpha:0.75];
        gpuD.frame = NSMakeRect(12, 8, w - 48, 16);
        [tGpu addSubview:gpuD];
        [ve addSubview:tGpu];

        // Tile 3: Appearance Toggle (Light / Dark)
        NSView *tApp = [self makeCCTileWithFrame:NSMakeRect(12, h - 204, w - 24, 50)];
        NSTextField *appT = [NSTextField labelWithString:@"Appearance"];
        appT.font = [NSFont systemFontOfSize:12.5 weight:NSFontWeightSemibold];
        appT.textColor = [NSColor whiteColor];
        appT.frame = NSMakeRect(12, 26, 170, 17);
        [tApp addSubview:appT];
        self.ccAppearanceDetail = [NSTextField labelWithString:@""];
        self.ccAppearanceDetail.font = [NSFont systemFontOfSize:11.5];
        self.ccAppearanceDetail.textColor = [NSColor colorWithWhite:1.0 alpha:0.75];
        self.ccAppearanceDetail.frame = NSMakeRect(12, 8, 180, 16);
        [tApp addSubview:self.ccAppearanceDetail];
        self.ccAppearanceBtn = [[XnuClickThroughButton alloc] initWithFrame:NSMakeRect(w - 24 - 76, 11, 66, 28)];
        self.ccAppearanceBtn.title = @"Dark";
        self.ccAppearanceBtn.target = self;
        self.ccAppearanceBtn.action = @selector(toggleDarkMode:);
        self.ccAppearanceBtn.bezelStyle = NSBezelStyleRounded;
        [tApp addSubview:self.ccAppearanceBtn];
        [ve addSubview:tApp];

        // Tile 4: System Summary + Wallpaper quick bar
        NSView *tSys = [self makeCCTileWithFrame:NSMakeRect(12, h - 290, w - 24, 78)];
        self.ccSysDetail = [NSTextField labelWithString:@""];
        self.ccSysDetail.font = [NSFont systemFontOfSize:11.5 weight:NSFontWeightMedium];
        self.ccSysDetail.textColor = [NSColor colorWithWhite:1.0 alpha:0.88];
        self.ccSysDetail.frame = NSMakeRect(12, 52, w - 48, 16);
        [tSys addSubview:self.ccSysDetail];

        NSArray<NSString *> *presetLabels = @[@"Sky", @"iMac", @"Sonoma", @"Blue"];
        CGFloat bw = (w - 24 - 24 - 18) / 4.0;
        for (NSUInteger i = 0; i < 4; i++) {
            XnuClickThroughButton *pb = [[XnuClickThroughButton alloc] initWithFrame:NSMakeRect(12 + (CGFloat)i * (bw + 6.0), 12, bw, 28)];
            pb.title = presetLabels[i];
            pb.target = self;
            pb.action = @selector(ccWallpaperPreset:);
            pb.bezelStyle = NSBezelStyleRecessed;
            pb.tag = (NSInteger)i;
            [tSys addSubview:pb];
        }
        [ve addSubview:tSys];

        // Bottom quick buttons
        XnuClickThroughButton *bSpot = [[XnuClickThroughButton alloc] initWithFrame:NSMakeRect(12, 12, 88, 28)];
        bSpot.title = @"Spotlight";
        bSpot.target = self;
        bSpot.action = @selector(toggleSpotlight:);
        bSpot.bezelStyle = NSBezelStyleRounded;
        [ve addSubview:bSpot];

        XnuClickThroughButton *bAct = [[XnuClickThroughButton alloc] initWithFrame:NSMakeRect(106, 12, 86, 28)];
        bAct.title = @"Activity";
        bAct.target = self;
        bAct.action = @selector(menuLaunchActivityMonitor:);
        bAct.bezelStyle = NSBezelStyleRounded;
        [ve addSubview:bAct];

        XnuClickThroughButton *bAbout = [[XnuClickThroughButton alloc] initWithFrame:NSMakeRect(198, 12, 106, 28)];
        bAbout.title = @"About Mac";
        bAbout.target = self;
        bAbout.action = @selector(showAboutThisMac:);
        bAbout.bezelStyle = NSBezelStyleRounded;
        [ve addSubview:bAbout];

        self.controlCenterWin = win;
    }
    [self refreshControlCenterLabels];
    [self.controlCenterWin orderFrontRegardless];
}

// ---------------------------------------------------------------------------
// Cmd+Space Spotlight Application & File Launcher
// ---------------------------------------------------------------------------

- (NSString *)execPathForAppBundle:(NSString *)bundlePath
{
    NSString *plistPath = [bundlePath stringByAppendingPathComponent:@"Contents/Info.plist"];
    NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:plistPath];
    id rawExec = [info isKindOfClass:[NSDictionary class]] ? info[@"CFBundleExecutable"] : nil;
    NSString *execName = [rawExec isKindOfClass:[NSString class]] ? (NSString *)rawExec : nil;
    if (!execName.length)
        execName = [[bundlePath lastPathComponent] stringByDeletingPathExtension];
    NSString *full = [[bundlePath stringByAppendingPathComponent:@"Contents/MacOS"] stringByAppendingPathComponent:execName];
    if (access(full.UTF8String, X_OK) == 0)
        return full;
    return nil;
}

- (void)buildSpotlightIndex
{
    NSMutableArray<XnuSpotlightEntry *> *entries = [NSMutableArray array];
    NSFileManager *fm = [NSFileManager defaultManager];
    NSMutableSet<NSString *> *seen = [NSMutableSet set];

    NSArray<NSString *> *appDirs = @[
        @"/System/Applications",
        @"/System/Applications/Utilities",
        @"/Applications",
    ];

    void (^addApp)(NSString *, NSString *) = ^(NSString *bundlePath, NSString *category) {
        if ([seen containsObject:bundlePath])
            return;
        NSString *exec = [self execPathForAppBundle:bundlePath];
        if (!exec)
            return;
        [seen addObject:bundlePath];
        XnuSpotlightEntry *e = [XnuSpotlightEntry new];
        e.name = [[bundlePath lastPathComponent] stringByDeletingPathExtension];
        e.subtitle = category;
        e.path = bundlePath;
        e.execPath = exec;
        // Load icons lazily only for the visible matches so indexing takes <5ms.
        e.icon = nil;
        e.isApp = YES;
        [entries addObject:e];
    };

    addApp(@"/System/Library/CoreServices/Finder.app", @"System");
    for (NSString *dir in appDirs) {
        NSArray<NSString *> *items = [fm contentsOfDirectoryAtPath:dir error:nil];
        for (NSString *item in items) {
            if (![item hasSuffix:@".app"])
                continue;
            // Skip known pre-login-incompatible Cryptex/SwiftUI apps from default launcher crashes
            if ([item isEqualToString:@"Safari.app"] || [item isEqualToString:@"Calculator.app"])
                continue;
            addApp([dir stringByAppendingPathComponent:item],
                   [dir hasSuffix:@"Utilities"] ? @"Utility" : @"Application");
        }
    }

    [entries sortUsingComparator:^NSComparisonResult(XnuSpotlightEntry *a, XnuSpotlightEntry *b) {
        return [a.name caseInsensitiveCompare:b.name];
    }];
    self.spotlightIndex = entries;
}

- (void)updateSpotlightResults
{
    NSString *q = [self.spotlightQuery stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
    self.spotlightQueryLabel.stringValue = q.length ? q : @"Spotlight Search — type an app name...";
    self.spotlightQueryLabel.textColor = q.length ? [NSColor whiteColor] : [NSColor colorWithWhite:1.0 alpha:0.48];

    NSMutableArray<XnuSpotlightEntry *> *matches = [NSMutableArray array];
    // Prefer prefix matches first, then substring matches
    if (q.length > 0) {
        for (XnuSpotlightEntry *e in self.spotlightIndex) {
            NSRange r = [e.name rangeOfString:q options:NSCaseInsensitiveSearch];
            if (r.location == 0) {
                [matches addObject:e];
                if (matches.count >= 7)
                    break;
            }
        }
        if (matches.count < 7) {
            for (XnuSpotlightEntry *e in self.spotlightIndex) {
                if ([matches containsObject:e])
                    continue;
                if ([e.name rangeOfString:q options:NSCaseInsensitiveSearch].location != NSNotFound) {
                    [matches addObject:e];
                    if (matches.count >= 7)
                        break;
                }
            }
        }
    } else {
        // Default curated top apps when query is empty
        NSArray<NSString *> *featured = @[@"Terminal", @"Finder", @"TextEdit", @"Activity Monitor",
                                          @"Disk Utility", @"Preview", @"System Information"];
        for (NSString *fn in featured) {
            for (XnuSpotlightEntry *e in self.spotlightIndex) {
                if ([e.name isEqualToString:fn]) {
                    [matches addObject:e];
                    break;
                }
            }
        }
        if (matches.count == 0) {
            for (XnuSpotlightEntry *e in self.spotlightIndex) {
                [matches addObject:e];
                if (matches.count >= 7)
                    break;
            }
        }
    }
    self.spotlightMatches = matches;
    if (self.spotlightSelected >= (NSInteger)matches.count)
        self.spotlightSelected = MAX(0, (NSInteger)matches.count - 1);

    for (NSView *v in [self.spotlightResultsView.subviews copy])
        [v removeFromSuperview];

    CGFloat rowH = 40.0;
    CGFloat w = self.spotlightResultsView.bounds.size.width;
    CGFloat topY = self.spotlightResultsView.bounds.size.height;

    for (NSUInteger i = 0; i < matches.count; i++) {
        XnuSpotlightEntry *e = matches[i];
        if (!e.icon && e.path.length)
            e.icon = [[NSWorkspace sharedWorkspace] iconForFile:e.path];
        CGFloat y = topY - ((CGFloat)i + 1.0) * rowH;
        XnuClickThroughButton *row = [[XnuClickThroughButton alloc] initWithFrame:NSMakeRect(8, y + 2, w - 16, rowH - 4)];
        row.bordered = NO;
        row.title = @"";
        row.wantsLayer = YES;
        row.layer.cornerRadius = 9.0;
        if ((NSInteger)i == self.spotlightSelected)
            row.layer.backgroundColor = [NSColor colorWithSRGBRed:0.16 green:0.46 blue:0.96 alpha:0.78].CGColor;
        else
            row.layer.backgroundColor = [NSColor clearColor].CGColor;
        row.tag = (NSInteger)i;
        row.target = self;
        row.action = @selector(spotlightRowClicked:);

        NSImageView *iv = [[NSImageView alloc] initWithFrame:NSMakeRect(10, 3, 28, 28)];
        iv.image = e.icon ?: [NSImage imageNamed:NSImageNameApplicationIcon];
        iv.imageScaling = NSImageScaleProportionallyUpOrDown;
        [row addSubview:iv];

        NSTextField *lbl = [NSTextField labelWithString:e.name];
        lbl.font = [NSFont systemFontOfSize:14.0 weight:NSFontWeightMedium];
        lbl.textColor = [NSColor whiteColor];
        lbl.frame = NSMakeRect(46, 9, w - 180, 18);
        [row addSubview:lbl];

        NSTextField *sub = [NSTextField labelWithString:e.subtitle ?: @""];
        sub.font = [NSFont systemFontOfSize:11.5];
        sub.textColor = [NSColor colorWithWhite:1.0 alpha:0.65];
        sub.alignment = NSTextAlignmentRight;
        sub.frame = NSMakeRect(w - 130, 10, 102, 16);
        [row addSubview:sub];

        [self.spotlightResultsView addSubview:row];
    }
}

- (void)launchSpotlightIndex:(NSInteger)idx
{
    if (idx < 0 || (NSUInteger)idx >= self.spotlightMatches.count)
        return;
    XnuSpotlightEntry *e = self.spotlightMatches[(NSUInteger)idx];
    [self.spotlightWin orderOut:nil];
    if ([e.name isEqualToString:@"Finder"]) {
        [self openNewFinderWindow];
        return;
    }
    pid_t existing = find_process_by_name(e.name.UTF8String);
    if (existing > 0) {
        [self sendControlCode:0 toPid:existing];
        return;
    }
    if (e.execPath.length)
        [self spawnNativeApp:e.execPath.UTF8String];
}

- (void)spotlightRowClicked:(NSButton *)sender
{
    [self launchSpotlightIndex:sender.tag];
}

- (void)toggleSpotlight:(id)sender
{
    (void)sender;
    @try {
        [self dismissMenuPopovers];
        if (self.controlCenterWin && self.controlCenterWin.isVisible)
            [self.controlCenterWin orderOut:nil];
        if (self.spotlightWin && self.spotlightWin.isVisible) {
            [self.spotlightWin orderOut:nil];
            return;
        }
        if (!self.spotlightIndex)
            [self buildSpotlightIndex];
        if (!self.spotlightQuery)
            self.spotlightQuery = [NSMutableString string];
        [self.spotlightQuery setString:@""];
        self.spotlightSelected = 0;

        if (!self.spotlightWin) {
            NSRect scr = NSScreen.mainScreen ? NSScreen.mainScreen.frame : NSMakeRect(0, 0, 1280, 800);
            CGFloat w = 580.0, h = 374.0;
            NSRect f = NSMakeRect(floor((scr.size.width - w) * 0.5), floor(scr.size.height * 0.56 - h * 0.5), w, h);
            XnuPanelWindow *win = [[XnuPanelWindow alloc] initWithContentRect:f
                                                                    styleMask:NSWindowStyleMaskBorderless
                                                                      backing:NSBackingStoreBuffered
                                                                        defer:NO];
            win.canBecomeVisibleWithoutLogin = YES;
            win.level = kCGPopUpMenuWindowLevel + 1;
            win.opaque = NO;
            win.hasShadow = YES;
            win.backgroundColor = [NSColor clearColor];

            NSVisualEffectView *ve = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, w, h)];
            ve.material = NSVisualEffectMaterialPopover;
            ve.blendingMode = NSVisualEffectBlendingModeBehindWindow;
            ve.state = NSVisualEffectStateActive;
            ve.appearance = [NSAppearance appearanceNamed:NSAppearanceNameVibrantDark];
            ve.wantsLayer = YES;
            ve.layer.cornerRadius = 16.0;
            ve.layer.masksToBounds = YES;
            ve.layer.borderWidth = 1.0;
            ve.layer.borderColor = [NSColor colorWithWhite:1.0 alpha:0.24].CGColor;
            win.contentView = ve;

            NSImageView *mag = [[NSImageView alloc] initWithFrame:NSMakeRect(18, h - 42, 22, 22)];
            NSImage *img = [NSImage imageWithSystemSymbolName:@"magnifyingglass" accessibilityDescription:@"Search"];
            if (img) {
                img.template = YES;
                mag.image = img;
                mag.contentTintColor = [NSColor colorWithWhite:1.0 alpha:0.85];
            }
            [ve addSubview:mag];

            self.spotlightQueryLabel = [NSTextField labelWithString:@""];
            self.spotlightQueryLabel.font = [NSFont systemFontOfSize:20.0 weight:NSFontWeightRegular];
            self.spotlightQueryLabel.textColor = [NSColor whiteColor];
            self.spotlightQueryLabel.frame = NSMakeRect(48, h - 44, w - 66, 28);
            [ve addSubview:self.spotlightQueryLabel];

            NSView *sep = [[NSView alloc] initWithFrame:NSMakeRect(12, h - 56, w - 24, 1.0)];
            sep.wantsLayer = YES;
            sep.layer.backgroundColor = [NSColor colorWithWhite:1.0 alpha:0.18].CGColor;
            [ve addSubview:sep];

            self.spotlightResultsView = [[NSView alloc] initWithFrame:NSMakeRect(0, 26, w, h - 88)];
            [ve addSubview:self.spotlightResultsView];

            NSTextField *hint = [NSTextField labelWithString:@"Up/Down Select   •   Return Open   •   Esc Dismiss"];
            hint.font = [NSFont systemFontOfSize:11.0];
            hint.textColor = [NSColor colorWithWhite:1.0 alpha:0.52];
            hint.alignment = NSTextAlignmentCenter;
            hint.frame = NSMakeRect(12, 7, w - 24, 15);
            [ve addSubview:hint];

            self.spotlightWin = win;
        }
        [self updateSpotlightResults];
        [self.spotlightWin orderFrontRegardless];
    } @catch (NSException *ex) {
        fprintf(stderr, "xnu-desktop: toggleSpotlight exception: %s (%s)\n",
                ex.name.UTF8String, ex.reason.UTF8String);
        fflush(stderr);
    }
}

// ---------------------------------------------------------------------------
// Cmd+Tab Application Switcher HUD
// ---------------------------------------------------------------------------

- (void)renderSwitcherHUD
{
    NSUInteger n = self.switcherPids.count;
    if (n == 0)
        return;
    CGFloat slot = 86.0;
    CGFloat pad = 18.0;
    CGFloat w = pad * 2.0 + (CGFloat)n * slot;
    CGFloat h = 114.0;
    NSRect scr = NSScreen.mainScreen ? NSScreen.mainScreen.frame : NSMakeRect(0, 0, 1280, 800);
    NSRect f = NSMakeRect(floor((scr.size.width - w) * 0.5), floor((scr.size.height - h) * 0.52), w, h);

    if (!self.switcherWin) {
        XnuPanelWindow *win = [[XnuPanelWindow alloc] initWithContentRect:f
                                                                styleMask:NSWindowStyleMaskBorderless
                                                                  backing:NSBackingStoreBuffered
                                                                    defer:NO];
        win.canBecomeVisibleWithoutLogin = YES;
        win.level = kCGPopUpMenuWindowLevel;
        win.opaque = NO;
        win.hasShadow = YES;
        win.backgroundColor = [NSColor clearColor];

        NSVisualEffectView *ve = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, w, h)];
        ve.material = NSVisualEffectMaterialPopover;
        ve.blendingMode = NSVisualEffectBlendingModeBehindWindow;
        ve.state = NSVisualEffectStateActive;
        ve.appearance = [NSAppearance appearanceNamed:NSAppearanceNameVibrantDark];
        ve.wantsLayer = YES;
        ve.layer.cornerRadius = 20.0;
        ve.layer.masksToBounds = YES;
        ve.layer.borderWidth = 1.0;
        ve.layer.borderColor = [NSColor colorWithWhite:1.0 alpha:0.25].CGColor;
        win.contentView = ve;
        self.switcherContentView = ve;
        self.switcherWin = win;
    } else {
        [self.switcherWin setFrame:f display:YES];
        self.switcherContentView.frame = NSMakeRect(0, 0, w, h);
    }

    for (NSView *v in [self.switcherContentView.subviews copy])
        [v removeFromSuperview];

    for (NSUInteger i = 0; i < n; i++) {
        pid_t pid = (pid_t)self.switcherPids[i].intValue;
        NSString *name = process_name_for_pid(pid) ?: @"App";
        NSString *bundle = app_bundle_for_pid(pid);
        NSImage *icon = bundle ? [[NSWorkspace sharedWorkspace] iconForFile:bundle]
                               : [NSImage imageNamed:NSImageNameApplicationIcon];

        NSView *card = [[NSView alloc] initWithFrame:NSMakeRect(pad + (CGFloat)i * slot, 12, slot - 4, h - 24)];
        card.wantsLayer = YES;
        card.layer.cornerRadius = 14.0;
        if ((NSInteger)i == self.switcherSelected) {
            card.layer.backgroundColor = [NSColor colorWithWhite:1.0 alpha:0.22].CGColor;
            card.layer.borderWidth = 1.5;
            card.layer.borderColor = [NSColor colorWithWhite:1.0 alpha:0.65].CGColor;
        }

        NSImageView *iv = [[NSImageView alloc] initWithFrame:NSMakeRect(13, 24, 56, 56)];
        iv.image = icon;
        iv.imageScaling = NSImageScaleProportionallyUpOrDown;
        [card addSubview:iv];

        NSTextField *lbl = [NSTextField labelWithString:name];
        lbl.font = [NSFont systemFontOfSize:11.0 weight:NSFontWeightMedium];
        lbl.textColor = [NSColor whiteColor];
        lbl.alignment = NSTextAlignmentCenter;
        lbl.lineBreakMode = NSLineBreakByTruncatingTail;
        lbl.frame = NSMakeRect(2, 4, slot - 8, 15);
        [card addSubview:lbl];

        [self.switcherContentView addSubview:card];
    }

    [self.switcherWin orderFrontRegardless];
}

- (void)stepAppSwitcherBackward:(BOOL)backward
{
    if (!self.switcherActive) {
        NSArray<NSNumber *> *pids = list_hooked_gui_pids();
        if (pids.count == 0)
            return;
        // Put currently focused PID first so first Cmd+Tab picks the second app
        pid_t cur = read_focused_pid();
        NSMutableArray<NSNumber *> *ordered = [NSMutableArray array];
        if (cur > 1 && [pids containsObject:@(cur)])
            [ordered addObject:@(cur)];
        for (NSNumber *p in pids) {
            if (p.intValue != cur)
                [ordered addObject:p];
        }
        self.switcherPids = ordered;
        self.switcherActive = YES;
        self.switcherSelected = (ordered.count > 1) ? (backward ? (NSInteger)ordered.count - 1 : 1) : 0;
    } else if (self.switcherPids.count > 0) {
        NSInteger n = (NSInteger)self.switcherPids.count;
        self.switcherSelected = (self.switcherSelected + (backward ? n - 1 : 1)) % n;
    }
    [self renderSwitcherHUD];
}

- (void)commitAppSwitcher
{
    if (!self.switcherActive)
        return;
    self.switcherActive = NO;
    [self.switcherWin orderOut:nil];
    if (self.switcherSelected >= 0 && (NSUInteger)self.switcherSelected < self.switcherPids.count) {
        pid_t target = (pid_t)self.switcherPids[(NSUInteger)self.switcherSelected].intValue;
        [self sendControlCode:0 toPid:target];
    }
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

- (BOOL)isPinnedProcName:(NSString *)name
{
    if (!name.length)
        return YES;
    for (size_t i = 0; i < kDockSpecCount; i++) {
        if (kDockSpecs[i].procName && strcmp(kDockSpecs[i].procName, name.UTF8String) == 0)
            return YES;
    }
    return NO;
}

- (void)populateDockWithDynamicPids:(NSArray<NSNumber *> *)dynPids
{
    NSRect scr = NSScreen.mainScreen ? NSScreen.mainScreen.frame : NSMakeRect(0, 0, 1280, 800);
    CGFloat slotW = 50.0;
    CGFloat padX = 14.0;
    CGFloat sepW = 14.0;
    NSUInteger dynCount = MIN(dynPids.count, (NSUInteger)6);
    NSUInteger sepCount = (dynCount > 0) ? 2 : 1;
    CGFloat dockW = padX * 2.0 + (CGFloat)(kDockSpecCount + dynCount) * slotW + (CGFloat)sepCount * sepW;
    NSRect dockFrame = NSMakeRect(floor((scr.size.width - dockW) * 0.5), 10.0, dockW, kDockHeight);

    if (!self.dockWin) {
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
        self.dockContentView = ve;
    } else {
        [self.dockWin setFrame:dockFrame display:YES];
        self.dockContentView.frame = NSMakeRect(0, 0, dockW, kDockHeight);
        for (NSView *v in [self.dockContentView.subviews copy])
            [v removeFromSuperview];
    }

    NSVisualEffectView *ve = self.dockContentView;
    self.dockButtons = [NSMutableArray new];
    self.dockDynamicPids = [dynPids subarrayWithRange:NSMakeRange(0, dynCount)];
    CGFloat x = padX;

    void (^addSep)(void) = ^{
        NSView *sep = [[NSView alloc] initWithFrame:NSMakeRect(x + 5.0, 14.0, 1.0, kDockHeight - 28.0)];
        sep.wantsLayer = YES;
        sep.layer.backgroundColor = [NSColor colorWithWhite:1.0 alpha:0.28].CGColor;
        [ve addSubview:sep];
    };

    // 1. Pinned apps (all non-About specs)
    for (size_t i = 0; i < kDockSpecCount; i++) {
        const XnuDockItemSpec *sp = &kDockSpecs[i];
        if (sp->isAbout)
            continue;
        XnuDockItemButton *btn = [[XnuDockItemButton alloc] initWithFrame:NSMakeRect(x, 4.0, slotW, kDockHeight - 6.0)];
        btn.specIndex = (NSInteger)i;
        btn.dynamicPid = 0;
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

    // 2. Dynamic running apps launched via Spotlight/Finder (not in pinned specs)
    if (dynCount > 0) {
        addSep();
        x += sepW;
        for (NSUInteger i = 0; i < dynCount; i++) {
            pid_t pid = (pid_t)dynPids[i].intValue;
            NSString *name = process_name_for_pid(pid) ?: @"App";
            NSString *bundle = app_bundle_for_pid(pid);
            NSImage *ic = bundle ? [[NSWorkspace sharedWorkspace] iconForFile:bundle]
                                 : [NSImage imageNamed:NSImageNameApplicationIcon];
            ic.size = NSMakeSize(kDockIconSize, kDockIconSize);
            XnuDockItemButton *btn = [[XnuDockItemButton alloc] initWithFrame:NSMakeRect(x, 4.0, slotW, kDockHeight - 6.0)];
            btn.specIndex = -1;
            btn.dynamicPid = pid;
            btn.dynamicTitle = name;
            btn.appRunning = YES;
            btn.host = self;
            btn.bordered = NO;
            btn.imagePosition = NSImageOnly;
            btn.imageScaling = NSImageScaleProportionallyUpOrDown;
            btn.image = ic;
            btn.toolTip = name;
            btn.target = self;
            btn.action = @selector(dockButtonClicked:);
            [ve addSubview:btn];
            [self.dockButtons addObject:btn];
            x += slotW;
        }
    }

    // 3. Divider + About This Mac icon
    addSep();
    x += sepW;
    for (size_t i = 0; i < kDockSpecCount; i++) {
        const XnuDockItemSpec *sp = &kDockSpecs[i];
        if (!sp->isAbout)
            continue;
        XnuDockItemButton *btn = [[XnuDockItemButton alloc] initWithFrame:NSMakeRect(x, 4.0, slotW, kDockHeight - 6.0)];
        btn.specIndex = (NSInteger)i;
        btn.dynamicPid = 0;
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

- (void)buildDockForScreen:(NSRect)scr
{
    (void)scr;
    [self populateDockWithDynamicPids:@[]];
}

- (void)syncDynamicDockApps
{
    NSMutableArray<NSNumber *> *extra = [NSMutableArray array];
    for (NSNumber *n in list_hooked_gui_pids()) {
        NSString *name = process_name_for_pid((pid_t)n.intValue);
        if (name.length && ![self isPinnedProcName:name])
            [extra addObject:n];
    }
    NSUInteger lim = MIN(extra.count, (NSUInteger)6);
    NSArray<NSNumber *> *trimmed = [extra subarrayWithRange:NSMakeRange(0, lim)];
    if (![trimmed isEqualToArray:(self.dockDynamicPids ?: @[])])
        [self populateDockWithDynamicPids:trimmed];
}

// ---------------------------------------------------------------------------
// Native "Force Quit Applications" Window (Cmd+Opt+Esc / Apple menu)
// ---------------------------------------------------------------------------

- (void)forceQuitActionClicked:(NSButton *)sender
{
    pid_t pid = (pid_t)sender.tag;
    if (pid <= 1)
        return;
    NSString *name = process_name_for_pid(pid);
    if ([name isEqualToString:@"Finder"]) {
        kill(pid, SIGTERM);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.6 * NSEC_PER_SEC)),
                       dispatch_get_main_queue(), ^{
            self.lastFinderSpawnTime = 0;
            [self ensureFinderRunning];
            [self refreshForceQuitList];
        });
    } else {
        kill(pid, SIGKILL);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.25 * NSEC_PER_SEC)),
                       dispatch_get_main_queue(), ^{
            [self refreshForceQuitList];
        });
    }
}

- (void)refreshForceQuitList
{
    if (!self.forceQuitListView)
        return;
    for (NSView *v in [self.forceQuitListView.subviews copy])
        [v removeFromSuperview];

    NSArray<NSNumber *> *pids = list_hooked_gui_pids();
    CGFloat w = self.forceQuitListView.bounds.size.width;
    CGFloat topY = self.forceQuitListView.bounds.size.height;
    CGFloat rowH = 38.0;

    if (pids.count == 0) {
        NSTextField *empty = [NSTextField labelWithString:@"No running GUI applications."];
        empty.font = [NSFont systemFontOfSize:13.0];
        empty.textColor = [NSColor secondaryLabelColor];
        empty.alignment = NSTextAlignmentCenter;
        empty.frame = NSMakeRect(16, topY * 0.5 - 10, w - 32, 20);
        [self.forceQuitListView addSubview:empty];
        return;
    }

    for (NSUInteger i = 0; i < pids.count && i < 6; i++) {
        pid_t pid = (pid_t)pids[i].intValue;
        NSString *name = process_name_for_pid(pid) ?: @"App";
        NSString *bundle = app_bundle_for_pid(pid);
        NSImage *icon = bundle ? [[NSWorkspace sharedWorkspace] iconForFile:bundle]
                               : [NSImage imageNamed:NSImageNameApplicationIcon];
        CGFloat y = topY - ((CGFloat)i + 1.0) * rowH;

        NSView *row = [[NSView alloc] initWithFrame:NSMakeRect(10, y + 2, w - 20, rowH - 4)];
        row.wantsLayer = YES;
        row.layer.cornerRadius = 8.0;
        row.layer.backgroundColor = [NSColor colorWithWhite:0.5 alpha:0.12].CGColor;

        NSImageView *iv = [[NSImageView alloc] initWithFrame:NSMakeRect(8, 4, 26, 26)];
        iv.image = icon;
        iv.imageScaling = NSImageScaleProportionallyUpOrDown;
        [row addSubview:iv];

        NSTextField *lbl = [NSTextField labelWithString:[NSString stringWithFormat:@"%@  (PID %d)", name, (int)pid]];
        lbl.font = [NSFont systemFontOfSize:13.0 weight:NSFontWeightMedium];
        lbl.lineBreakMode = NSLineBreakByTruncatingTail;
        lbl.frame = NSMakeRect(42, 8, w - 156, 18);
        [row addSubview:lbl];

        BOOL isFinder = [name isEqualToString:@"Finder"];
        NSButton *btn = [NSButton buttonWithTitle:(isFinder ? @"Relaunch" : @"Force Quit")
                                           target:self
                                           action:@selector(forceQuitActionClicked:)];
        btn.bezelStyle = NSBezelStyleRounded;
        btn.tag = (NSInteger)pid;
        btn.frame = NSMakeRect(w - 112, 4, 86, 26);
        [row addSubview:btn];

        [self.forceQuitListView addSubview:row];
    }
}

- (void)showForceQuitPanel:(id)sender
{
    (void)sender;
    [self dismissPopovers];
    if (!self.forceQuitWin) {
        NSRect scr = NSScreen.mainScreen ? NSScreen.mainScreen.frame : NSMakeRect(0, 0, 1280, 800);
        CGFloat w = 390.0, h = 300.0;
        NSRect f = NSMakeRect(floor((scr.size.width - w) * 0.5), floor((scr.size.height - h) * 0.55), w, h);
        NSWindow *win = [[NSWindow alloc] initWithContentRect:f
                                                    styleMask:(NSWindowStyleMaskTitled |
                                                               NSWindowStyleMaskClosable)
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
        win.title = @"Force Quit Applications";
        win.canBecomeVisibleWithoutLogin = YES;
        win.releasedWhenClosed = NO;
        win.level = NSNormalWindowLevel + 3;
        win.appearance = [NSAppearance appearanceNamed:(self.darkMode ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua)];

        NSVisualEffectView *ve = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, w, h)];
        ve.material = NSVisualEffectMaterialWindowBackground;
        ve.blendingMode = NSVisualEffectBlendingModeBehindWindow;
        ve.state = NSVisualEffectStateActive;
        win.contentView = ve;

        NSTextField *hdr = [NSTextField labelWithString:@"Select an application to force quit or relaunch:"];
        hdr.font = [NSFont systemFontOfSize:12.0];
        hdr.textColor = [NSColor secondaryLabelColor];
        hdr.frame = NSMakeRect(14, h - 52, w - 28, 16);
        [ve addSubview:hdr];

        self.forceQuitListView = [[NSView alloc] initWithFrame:NSMakeRect(0, 12, w, h - 70)];
        [ve addSubview:self.forceQuitListView];
        self.forceQuitWin = win;
    }
    [self refreshForceQuitList];
    [self.forceQuitWin orderFrontRegardless];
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
    [self dismissPopovers];
    if (self.aboutWin && self.aboutWin.isVisible) {
        [self.aboutWin orderFrontRegardless];
        return;
    }
    NSRect scr = NSScreen.mainScreen ? NSScreen.mainScreen.frame : NSMakeRect(0, 0, 1280, 800);
    CGFloat w = 430, h = 340;
    NSRect f = NSMakeRect(floor((scr.size.width - w) * 0.5), floor((scr.size.height - h) * 0.54), w, h);
    NSWindow *win = [[NSWindow alloc] initWithContentRect:f
                                                styleMask:(NSWindowStyleMaskTitled |
                                                           NSWindowStyleMaskClosable |
                                                           NSWindowStyleMaskFullSizeContentView)
                                                  backing:NSBackingStoreBuffered
                                                    defer:NO];
    win.title = @"About This Mac";
    win.titlebarAppearsTransparent = YES;
    win.canBecomeVisibleWithoutLogin = YES;
    win.releasedWhenClosed = NO;
    win.level = NSNormalWindowLevel + 2;
    win.appearance = [NSAppearance appearanceNamed:(self.darkMode ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua)];

    NSVisualEffectView *ve = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, w, h)];
    ve.material = NSVisualEffectMaterialWindowBackground;
    ve.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    ve.state = NSVisualEffectStateActive;
    win.contentView = ve;

    NSImageView *iconView = [[NSImageView alloc] initWithFrame:NSMakeRect((w - 72) * 0.5, h - 108, 72, 72)];
    iconView.image = [self iconForDockSpec:&kDockSpecs[kDockSpecCount - 1]];
    [ve addSubview:iconView];

    NSTextField *title = [NSTextField labelWithString:@"macOS Tahoe"];
    title.font = [NSFont systemFontOfSize:22.0 weight:NSFontWeightBold];
    title.alignment = NSTextAlignmentCenter;
    title.frame = NSMakeRect(20, h - 142, w - 40, 28);
    [ve addSubview:title];

    NSString *verStr = [NSString stringWithFormat:@"Version %@ (%@)",
                        sysctl_str("kern.osproductversion"), sysctl_str("kern.osversion")];
    NSTextField *sub = [NSTextField labelWithString:verStr];
    sub.font = [NSFont systemFontOfSize:12.5];
    sub.textColor = [NSColor secondaryLabelColor];
    sub.alignment = NSTextAlignmentCenter;
    sub.frame = NSMakeRect(20, h - 164, w - 40, 18);
    [ve addSubview:sub];

    struct utsname u = {};
    uname(&u);
    uint64_t memGB = sysctl_u64("hw.memsize") / (1024ULL * 1024ULL * 1024ULL);
    uint64_t cpus = sysctl_u64("hw.ncpu");
    NSString *ip = en0_ipv4();

    NSArray<NSArray<NSString *> *> *rows = @[
        @[@"Processor",   [NSString stringWithFormat:@"x86_64 (%llu Cores, Zero-Hypervisor)", (unsigned long long)cpus]],
        @[@"Graphics",    self.gpuFullName ?: @"Metal"],
        @[@"Compositor",  @"WindowServer CompositorMetal (DisplayPipe)"],
        @[@"Memory",      [NSString stringWithFormat:@"%llu GB", (unsigned long long)memGB]],
        @[@"Kernel",      [NSString stringWithFormat:@"%s %s (%s)", u.sysname, u.release, u.machine]],
        @[@"Network",     ip.length ? [NSString stringWithFormat:@"en0 (%@)", ip] : @"en0"],
    ];
    CGFloat ry = h - 194;
    for (NSArray<NSString *> *row in rows) {
        NSTextField *k = [NSTextField labelWithString:row[0]];
        k.font = [NSFont systemFontOfSize:11.5 weight:NSFontWeightSemibold];
        k.alignment = NSTextAlignmentRight;
        k.frame = NSMakeRect(16, ry, 86, 16);
        [ve addSubview:k];

        NSTextField *v = [NSTextField labelWithString:row[1]];
        v.font = [NSFont systemFontOfSize:11.5];
        v.textColor = [NSColor secondaryLabelColor];
        v.lineBreakMode = NSLineBreakByTruncatingTail;
        v.frame = NSMakeRect(110, ry, w - 126, 16);
        [ve addSubview:v];
        ry -= 20;
    }

    self.aboutMetalStatus = [NSTextField labelWithString:@"Metal GPU ready"];
    self.aboutMetalStatus.font = [NSFont monospacedSystemFontOfSize:11.0 weight:NSFontWeightMedium];
    self.aboutMetalStatus.alignment = NSTextAlignmentCenter;
    self.aboutMetalStatus.frame = NSMakeRect(20, 56, w - 40, 16);
    [ve addSubview:self.aboutMetalStatus];

    NSButton *testBtn = [NSButton buttonWithTitle:@"Run Metal GPU Test"
                                           target:self
                                           action:@selector(runMetalBenchmark:)];
    testBtn.bezelStyle = NSBezelStyleRounded;
    testBtn.frame = NSMakeRect((w - 170) * 0.5, 22, 170, 30);
    [ve addSubview:testBtn];

    self.aboutWin = win;
    [self runMetalBenchmark:nil];
    [win makeKeyAndOrderFront:nil];
    [win orderFrontRegardless];
}

// ---------------------------------------------------------------------------
// XnuInput -> Global Shortcuts (Cmd+Space, Cmd+Tab) & Focused App Router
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
            if (code == 125) {
                self.kbdMetaL = (val != 0);
                if (!self.kbdMetaL && !self.kbdMetaR && self.switcherActive)
                    [self commitAppSwitcher];
                continue;
            }
            if (code == 126) {
                self.kbdMetaR = (val != 0);
                if (!self.kbdMetaL && !self.kbdMetaR && self.switcherActive)
                    [self commitAppSwitcher];
                continue;
            }
            if (code == 58)  { if (val) self.kbdCapsLock = !self.kbdCapsLock; continue; }

            BOOL shift = self.kbdShiftL || self.kbdShiftR;
            BOOL ctrl  = self.kbdCtrlL  || self.kbdCtrlR;
            BOOL alt   = self.kbdAltL   || self.kbdAltR;
            BOOL cmd   = self.kbdMetaL  || self.kbdMetaR;

            // Global shortcut: Cmd+Space -> Spotlight Launcher
            if (cmd && code == 57 && val == 1) {
                [self toggleSpotlight:nil];
                continue;
            }
            // Global shortcut: Cmd+Opt+Esc -> Force Quit Applications
            if (cmd && alt && code == 1 && val == 1) {
                [self showForceQuitPanel:nil];
                continue;
            }
            // Global shortcut: Cmd+Tab -> Application Switcher HUD
            if (cmd && code == 15 && val != 0) {
                [self stepAppSwitcherBackward:shift];
                continue;
            }
            // Esc closes Menu Popovers / Control Center / Switcher / Spotlight
            if (code == 1 && val == 1) {
                if ((self.menuPopoverWin && self.menuPopoverWin.isVisible) ||
                    (self.menuSubPopoverWin && self.menuSubPopoverWin.isVisible)) {
                    [self dismissMenuPopovers];
                    continue;
                }
                if (self.switcherActive) {
                    self.switcherActive = NO;
                    [self.switcherWin orderOut:nil];
                    continue;
                }
                if (self.controlCenterWin && self.controlCenterWin.isVisible) {
                    [self.controlCenterWin orderOut:nil];
                    continue;
                }
            }

            // Route keyboard directly into Spotlight while Spotlight is open
            if (self.spotlightWin && self.spotlightWin.isVisible) {
                if (val == 0)
                    continue;
                if (code == 1) { // ESC
                    [self.spotlightWin orderOut:nil];
                } else if (code == 28 || code == 96) { // ENTER
                    [self launchSpotlightIndex:self.spotlightSelected];
                } else if (code == 108) { // DOWN
                    if (self.spotlightMatches.count > 0) {
                        self.spotlightSelected = (self.spotlightSelected + 1) % (NSInteger)self.spotlightMatches.count;
                        [self updateSpotlightResults];
                    }
                } else if (code == 103) { // UP
                    if (self.spotlightMatches.count > 0) {
                        NSInteger n = (NSInteger)self.spotlightMatches.count;
                        self.spotlightSelected = (self.spotlightSelected + n - 1) % n;
                        [self updateSpotlightResults];
                    }
                } else if (code == 14) { // BACKSPACE
                    if (self.spotlightQuery.length > 0) {
                        [self.spotlightQuery deleteCharactersInRange:NSMakeRange(self.spotlightQuery.length - 1, 1)];
                        self.spotlightSelected = 0;
                        [self updateSpotlightResults];
                    }
                } else {
                    const XnuKeyMap *km = lookup_evdev_key(code);
                    if (km && km->norm >= 0x20 && km->norm < 0x7f) {
                        uint8_t c = (shift && km->shift) ? km->shift : km->norm;
                        [self.spotlightQuery appendFormat:@"%c", (char)c];
                        self.spotlightSelected = 0;
                        [self updateSpotlightResults];
                    }
                }
                continue;
            }

            const XnuKeyMap *km = lookup_evdev_key(code);
            if (!km || targetPid <= 0)
                continue;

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
// Periodic status, dynamic menu bar & running-dot updates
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
    [self refreshDynamicMenuBarForPid:fp];
    if (self.controlCenterWin && self.controlCenterWin.isVisible)
        [self refreshControlCenterLabels];
    if (self.forceQuitWin && self.forceQuitWin.isVisible)
        [self refreshForceQuitList];

    [self syncDynamicDockApps];

    for (XnuDockItemButton *btn in self.dockButtons) {
        if (btn.specIndex < 0)
            continue;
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

- (void)postDisplayWakePokeForScreen:(NSRect)scr
{
    IOPMAssertionID wakeId = 0;
    (void)IOPMAssertionDeclareUserActivity(CFSTR("xnulinux desktop wake"),
                                           kIOPMUserActiveLocal, &wakeId);
    CGPoint pt = CGPointMake(floor(scr.size.width * 0.5), floor(scr.size.height * 0.5));
    CGWarpMouseCursorPosition(pt);
    CGEventRef ev = CGEventCreateMouseEvent(NULL, kCGEventMouseMoved, pt, kCGMouseButtonLeft);
    if (ev) {
        CGEventPost(kCGHIDEventTap, ev);
        CFRelease(ev);
    }
}

- (void)applicationDidFinishLaunching:(NSNotification *)n
{
    (void)n;
    cleanup_stale_ipc_files();
    NSRect scr = NSScreen.mainScreen ? NSScreen.mainScreen.frame : NSMakeRect(0, 0, 1280, 800);
    self.darkMode = NO;
    write_appearance_file(NO);
    [NSApp setAppearance:[NSAppearance appearanceNamed:NSAppearanceNameAqua]];

    // Prevent display sleep AND immediately declare local user activity so
    // WindowServer wakes the DisplayPipe on boot and after any WS restart
    // without waiting 30s in dark-wake black screen.
    IOPMAssertionID aid = 0;
    if (IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleDisplaySleep,
                                    kIOPMAssertionLevelOn,
                                    CFSTR("xnulinux macOS desktop active"),
                                    &aid) == kIOReturnSuccess) {
        self.displaySleepAssertion = aid;
    }
    [self postDisplayWakePokeForScreen:scr];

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
    [self buildSpotlightIndex];
    [self connectXnuInput];
    [self updateClockAndStatus];

    // 3. Auto-launch real native Apple Finder.app so real macOS desktop icons appear
    [self ensureFinderRunning];

    // Re-declare user activity at 0.5s and 1.5s in case WindowServer was still finishing display reconfig
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.5 * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{
        [self postDisplayWakePokeForScreen:scr];
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.5 * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{
        [self postDisplayWakePokeForScreen:scr];
    });

    [NSTimer scheduledTimerWithTimeInterval:0.016 repeats:YES block:^(NSTimer *t) {
        (void)t;
        [self pollXnuInputKeys];
    }];

    [NSTimer scheduledTimerWithTimeInterval:1.0 repeats:YES block:^(NSTimer *t) {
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

    printf("xnu-desktop: native macOS desktop ready (%.0fx%.0f gpu=%s wsPid=%d user=%s)\n",
           scr.size.width, scr.size.height, self.gpuFullName.UTF8String,
           (int)self.wsPid, self.desktopUser.UTF8String);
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
    const char *desktopUser = "xnu";
    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], "--exit-after") == 0)
            exitAfter = atoi(argv[++i]);
        else if (strcmp(argv[i], "--user") == 0)
            desktopUser = argv[++i];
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
        host.desktopUser = [NSString stringWithUTF8String:desktopUser] ?: @"xnu";
        host.exitAfterSec = exitAfter;
        host.kbdOutSock = -1;
        app.delegate = host;
        [app run];
    }
    return 0;
}
