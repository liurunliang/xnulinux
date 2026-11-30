// SPDX-License-Identifier: GPL-2.0-only
// Native macOS x86_64 Cocoa/AppKit desktop shell for zero-hypervisor xnulinux.
//
// Launched by /Library/LaunchDaemons/xnulinux.desktop.plist once WindowServer
// brings up XnuFramebuffer. On genuine Intel Macs where loginwindow completes
// login (kCGSessionLoginDoneKey = 1), this daemon exits immediately. On
// non-Apple x86_64 PCs (where loginwindow's SG_PROTECTED_VERSION_1 __TEXT
// cannot run without an Apple SMC), it provides an interactive native AppKit +
// Metal desktop (wallpaper, menu bar, Dock launcher, draggable About Mac &
// live /bin/sh Terminal windows) composited by WindowServer on the host Vulkan
// GPU via XnuCpuMetal.bundle.
//
// Renders the entire desktop inside a single borderless opaque NSWindow with
// zero subviews (a single flat backing surface) so CoreAnimation never creates
// a FlattenNode, avoiding macOS 26 Tahoe's CompositorSW push_surface assertion
// on IOFramebuffer displays without an Apple IOAccelDisplayPipe.

#import <Cocoa/Cocoa.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#import <Metal/Metal.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <libproc.h>
#include <math.h>
#include <net/if.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/utsname.h>
#include <unistd.h>

static const CGFloat kMenuBarH = 28.0;
static const CGFloat kTitleBarH = 30.0;

static pid_t current_windowserver_pid(void)
{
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
                strcmp(name, "WindowServer") == 0) {
                found = pids[i];
                break;
            }
        }
    }
    free(pids);
    return found;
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
    NSString *res = @"no-ip";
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

typedef NS_ENUM(NSInteger, XnuWinId) {
    XnuWinNone = 0,
    XnuWinInfo = 1,
    XnuWinTerm = 2,
    XnuWinCalc = 3,
    XnuWinNotes = 4,
};

typedef NS_ENUM(NSInteger, XnuBtnId) {
    XnuBtnNone = 0,
    XnuBtnMetalTest,
    XnuBtnTermRun,
    XnuBtnNotesSave,
    XnuBtnNotesClear,
    XnuBtnDockTerminal,
    XnuBtnDockAbout,
    XnuBtnDockMetal,
    XnuBtnDockCalc,
    XnuBtnDockNotes,
    XnuBtnDockShutdown,
    XnuBtnCalcBase = 100, // 100..118 for 19 calculator keys
};

@class XnuDesktopApp;

@interface XnuDesktopWindow : NSWindow
@end

@implementation XnuDesktopWindow
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return YES; }
@end

@interface XnuDesktopCanvasView : NSView
@property (weak) XnuDesktopApp *app;
@end

@interface XnuDesktopApp : NSObject <NSApplicationDelegate>
@property (strong) XnuDesktopWindow *desktopWin;
@property (strong) XnuDesktopCanvasView *canvas;
@property (strong) id<MTLDevice> metalDevice;

@property (copy) NSString *gpuName;
@property (copy) NSString *specsText;
@property (copy) NSString *clockText;
@property (copy) NSString *metalStatusText;
@property int metalRunCount;

@property NSRect infoRect;
@property NSRect termRect;
@property NSRect calcRect;
@property NSRect notesRect;
@property NSRect dockRect;
@property BOOL infoVisible;
@property BOOL termVisible;
@property BOOL calcVisible;
@property BOOL notesVisible;
@property (strong) NSMutableArray<NSNumber *> *winOrder;
@property XnuWinId frontWin;
@property XnuWinId dragWin;
@property NSPoint dragStartPt;
@property NSPoint dragStartOrigin;
@property XnuBtnId pressedBtn;

@property (strong) NSMutableString *calcDisplay;
@property (copy) NSString *calcExpr;
@property double calcAccum;
@property char calcPendingOp;
@property BOOL calcFreshEntry;

@property (strong) NSMutableString *notesBuf;
@property (copy) NSString *notesStatus;

@property (strong) NSMutableArray<NSString *> *termLines;
@property NSInteger scrollLinesFromBottom;
@property (strong) NSMutableString *inputBuf;
@property (strong) NSMutableArray<NSString *> *cmdHistory;
@property NSInteger historyIdx;
@property BOOL cursorBlinkOn;

@property (strong) NSTask *shellTask;
@property (strong) NSPipe *shellInPipe;
@property (strong) NSPipe *shellOutPipe;
@property io_connect_t inputConn;
@property IOPMAssertionID displaySleepAssertion;
@property pid_t wsPid;
@property int noDisplayTicks;
@property BOOL kbdShiftL;
@property BOOL kbdShiftR;
@property BOOL kbdCtrlL;
@property BOOL kbdCtrlR;
@property BOOL kbdCapsLock;
@property int exitAfterSec;

- (NSRect)rectForButton:(XnuBtnId)btn;
- (void)drawDesktopInRect:(NSRect)bounds;
- (void)handleMouseDown:(NSPoint)pt;
- (void)handleMouseDragged:(NSPoint)pt;
- (void)handleMouseUp:(NSPoint)pt;
- (void)handleScrollDeltaY:(CGFloat)dy;
- (void)handleText:(NSString *)chars keyCode:(uint16_t)kc;
- (void)handleKeyEvent:(NSEvent *)ev;
@end

@implementation XnuDesktopCanvasView
- (BOOL)isOpaque { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }

- (void)drawRect:(NSRect)dirty
{
    (void)dirty;
    [self.app drawDesktopInRect:self.bounds];
}

- (void)mouseDown:(NSEvent *)event
{
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    [self.app handleMouseDown:pt];
}

- (void)mouseDragged:(NSEvent *)event
{
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    [self.app handleMouseDragged:pt];
}

- (void)mouseUp:(NSEvent *)event
{
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    [self.app handleMouseUp:pt];
}

- (void)scrollWheel:(NSEvent *)event
{
    [self.app handleScrollDeltaY:event.scrollingDeltaY];
}

- (void)keyDown:(NSEvent *)event
{
    [self.app handleKeyEvent:event];
}

- (BOOL)performKeyEquivalent:(NSEvent *)event
{
    if (event.type == NSEventTypeKeyDown) {
        [self.app handleKeyEvent:event];
        return YES;
    }
    return [super performKeyEquivalent:event];
}
@end

static void draw_rounded_button(NSRect r, NSString *title, BOOL pressed, BOOL accent)
{
    NSBezierPath *p = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(r, 0.5, 0.5) xRadius:8.0 yRadius:8.0];
    if (pressed) {
        [[NSColor colorWithSRGBRed:0.25 green:0.52 blue:0.86 alpha:1.0] setFill];
    } else if (accent) {
        [[NSColor colorWithSRGBRed:0.17 green:0.42 blue:0.74 alpha:1.0] setFill];
    } else {
        [[NSColor colorWithSRGBRed:0.20 green:0.24 blue:0.33 alpha:1.0] setFill];
    }
    [p fill];
    [[NSColor colorWithSRGBRed:1.0 green:1.0 blue:1.0 alpha:(pressed ? 0.45 : 0.22)] setStroke];
    p.lineWidth = 1.0;
    [p stroke];

    NSMutableParagraphStyle *ps = [NSMutableParagraphStyle new];
    ps.alignment = NSTextAlignmentCenter;
    ps.lineBreakMode = NSLineBreakByTruncatingTail;
    NSDictionary *attrs = @{
        NSFontAttributeName: [NSFont systemFontOfSize:13.0 weight:NSFontWeightMedium],
        NSForegroundColorAttributeName: [NSColor whiteColor],
        NSParagraphStyleAttributeName: ps,
    };
    NSRect tr = NSMakeRect(r.origin.x + 4.0, r.origin.y + (r.size.height - 17.0) / 2.0, r.size.width - 8.0, 18.0);
    [title drawInRect:tr withAttributes:attrs];
}

static void draw_window_frame(NSRect r, NSString *title, BOOL active)
{
    // Soft drop shadow
    NSBezierPath *shadow = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(r.origin.x + 4.0, r.origin.y - 6.0, r.size.width, r.size.height)
                                                           xRadius:12.0 yRadius:12.0];
    [[NSColor colorWithSRGBRed:0.0 green:0.0 blue:0.0 alpha:0.38] setFill];
    [shadow fill];

    // Main window card
    NSBezierPath *card = [NSBezierPath bezierPathWithRoundedRect:r xRadius:12.0 yRadius:12.0];
    [[NSColor colorWithSRGBRed:0.11 green:0.13 blue:0.18 alpha:0.98] setFill];
    [card fill];

    // Titlebar band clipped to card
    [NSGraphicsContext saveGraphicsState];
    [card addClip];
    NSRect tb = NSMakeRect(r.origin.x, NSMaxY(r) - kTitleBarH, r.size.width, kTitleBarH);
    if (active)
        [[NSColor colorWithSRGBRed:0.16 green:0.20 blue:0.28 alpha:1.0] setFill];
    else
        [[NSColor colorWithSRGBRed:0.13 green:0.16 blue:0.22 alpha:1.0] setFill];
    NSRectFill(tb);
    [[NSColor colorWithSRGBRed:1.0 green:1.0 blue:1.0 alpha:0.12] setFill];
    NSRectFill(NSMakeRect(r.origin.x, NSMaxY(r) - kTitleBarH, r.size.width, 1.0));
    [NSGraphicsContext restoreGraphicsState];

    // Traffic lights
    CGFloat cy = NSMaxY(r) - kTitleBarH / 2.0 - 6.0;
    NSColor *dots[3] = {
        [NSColor colorWithSRGBRed:1.00 green:0.37 blue:0.34 alpha:1.0],
        [NSColor colorWithSRGBRed:1.00 green:0.74 blue:0.18 alpha:1.0],
        [NSColor colorWithSRGBRed:0.15 green:0.79 blue:0.25 alpha:1.0],
    };
    for (int i = 0; i < 3; i++) {
        NSRect dr = NSMakeRect(r.origin.x + 14.0 + i * 20.0, cy, 12.0, 12.0);
        [dots[i] setFill];
        [[NSBezierPath bezierPathWithOvalInRect:dr] fill];
    }

    // Centered window title
    NSMutableParagraphStyle *ps = [NSMutableParagraphStyle new];
    ps.alignment = NSTextAlignmentCenter;
    ps.lineBreakMode = NSLineBreakByTruncatingTail;
    NSDictionary *attrs = @{
        NSFontAttributeName: [NSFont systemFontOfSize:13.0 weight:NSFontWeightSemibold],
        NSForegroundColorAttributeName: [NSColor colorWithSRGBRed:0.92 green:0.95 blue:1.0 alpha:0.95],
        NSParagraphStyleAttributeName: ps,
    };
    NSRect tr = NSMakeRect(r.origin.x + 76.0, NSMaxY(r) - kTitleBarH + 6.0, r.size.width - 152.0, 18.0);
    [title drawInRect:tr withAttributes:attrs];

    // Outer border
    [[NSColor colorWithSRGBRed:1.0 green:1.0 blue:1.0 alpha:(active ? 0.24 : 0.14)] setStroke];
    card.lineWidth = 1.0;
    [card stroke];
}

@implementation XnuDesktopApp

- (void)redraw
{
    [self.canvas setNeedsDisplay:YES];
}

- (void)appendTerminalText:(NSString *)text
{
    if (!text.length)
        return;
    NSString *clean = [text stringByReplacingOccurrencesOfString:@"\r" withString:@""];
    NSArray<NSString *> *parts = [clean componentsSeparatedByString:@"\n"];
    if (parts.count > 0) {
        NSUInteger last = self.termLines.count - 1;
        self.termLines[last] = [self.termLines[last] stringByAppendingString:parts[0]];
        for (NSUInteger i = 1; i < parts.count; i++)
            [self.termLines addObject:parts[i]];
        while (self.termLines.count > 600)
            [self.termLines removeObjectAtIndex:0];
    }
    self.scrollLinesFromBottom = 0;
    [self redraw];
}

- (void)startTerminalShell
{
    self.shellInPipe = [NSPipe pipe];
    self.shellOutPipe = [NSPipe pipe];

    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@"/bin/sh"];
    task.arguments = @[@"-s"];
    task.currentDirectoryURL = [NSURL fileURLWithPath:@"/Users/xnu"];
    task.environment = @{
        @"HOME": @"/Users/xnu",
        @"USER": @"xnu",
        @"TERM": @"dumb",
        @"PATH": @"/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin",
    };
    task.standardInput = self.shellInPipe;
    task.standardOutput = self.shellOutPipe;
    task.standardError = self.shellOutPipe;

    __weak XnuDesktopApp *weakSelf = self;
    self.shellOutPipe.fileHandleForReading.readabilityHandler = ^(NSFileHandle *fh) {
        NSData *data = fh.availableData;
        if (!data.length) {
            fh.readabilityHandler = nil;
            return;
        }
        NSString *chunk = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
        if (!chunk)
            chunk = [[NSString alloc] initWithData:data encoding:NSISOLatin1StringEncoding];
        dispatch_async(dispatch_get_main_queue(), ^{
            [weakSelf appendTerminalText:chunk];
        });
    };

    NSError *err = nil;
    if (![task launchAndReturnError:&err]) {
        [self appendTerminalText:[NSString stringWithFormat:@"[xnu-desktop] shell launch failed: %@\n", err]];
        return;
    }
    self.shellTask = task;

    [self appendTerminalText:@"Last login: xnulinux zero-hypervisor x86_64 desktop\n"];
    [self sendCommandToShell:@"sw_vers; uname -srm; echo \"User: $(id -un)  Host: $(hostname)\""];
}

- (void)sendCommandToShell:(NSString *)cmd
{
    if (!self.shellInPipe || !cmd)
        return;
    printf("xnu-desktop: shell exec: %s\n", cmd.UTF8String);
    fflush(stdout);
    [self appendTerminalText:[NSString stringWithFormat:@"xnu@macos %% %@\n", cmd]];
    NSString *line = [cmd stringByAppendingString:@"\n"];
    NSData *d = [line dataUsingEncoding:NSUTF8StringEncoding];
    if (d.length > 0) {
        @try {
            [self.shellInPipe.fileHandleForWriting writeData:d];
        } @catch (NSException *ex) {
            (void)ex;
        }
    }
}

- (void)runCurrentCommand
{
    NSString *cmd = [self.inputBuf copy];
    [self.inputBuf setString:@""];
    if (cmd.length > 0) {
        [self.cmdHistory addObject:cmd];
        self.historyIdx = (NSInteger)self.cmdHistory.count;
        [self sendCommandToShell:cmd];
    }
    [self redraw];
}

- (void)runMetalBenchmark
{
    id<MTLDevice> dev = self.metalDevice ?: MTLCreateSystemDefaultDevice();
    if (!dev) {
        self.metalStatusText = @"Metal GPU: unavailable";
        [self redraw];
        return;
    }
    self.metalDevice = dev;
    id<MTLCommandQueue> q = [dev newCommandQueue];
    id<MTLBuffer> buf = [dev newBufferWithLength:65536 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit fillBuffer:buf range:NSMakeRange(0, 65536) value:0x5A];
    [blit endEncoding];
    CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
    [cb commit];
    [cb waitUntilCompleted];
    double ms = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
    uint32_t *p = (uint32_t *)buf.contents;
    BOOL ok = (cb.status == MTLCommandBufferStatusCompleted && p[0] == 0x5A5A5A5Au && p[16383] == 0x5A5A5A5Au);
    self.metalRunCount++;
    self.metalStatusText = [NSString stringWithFormat:@"Metal Blit 64 KiB #%d: %@ (%.2f ms, status=%lu)",
                            self.metalRunCount, ok ? @"PASS" : @"FAIL", ms, (unsigned long)cb.status];
    printf("xnu-desktop: Metal blit test #%d %s (%.2f ms)\n", self.metalRunCount, ok ? "PASS" : "FAIL", ms);
    fflush(stdout);
    [self redraw];
}

static const char *const kCalcKeys[19] = {
    "C", "+/-", "%", "/",
    "7", "8",   "9", "*",
    "4", "5",   "6", "-",
    "1", "2",   "3", "+",
    "0", ".",   "=",
};

- (BOOL)isWindowVisible:(XnuWinId)wid
{
    switch (wid) {
        case XnuWinInfo:  return self.infoVisible;
        case XnuWinTerm:  return self.termVisible;
        case XnuWinCalc:  return self.calcVisible;
        case XnuWinNotes: return self.notesVisible;
        default:          return NO;
    }
}

- (void)setWindow:(XnuWinId)wid visible:(BOOL)vis
{
    switch (wid) {
        case XnuWinInfo:  self.infoVisible = vis; break;
        case XnuWinTerm:  self.termVisible = vis; break;
        case XnuWinCalc:  self.calcVisible = vis; break;
        case XnuWinNotes: self.notesVisible = vis; break;
        default:          break;
    }
}

- (NSRect)rectForWindow:(XnuWinId)wid
{
    switch (wid) {
        case XnuWinInfo:  return self.infoRect;
        case XnuWinTerm:  return self.termRect;
        case XnuWinCalc:  return self.calcRect;
        case XnuWinNotes: return self.notesRect;
        default:          return NSZeroRect;
    }
}

- (void)setRect:(NSRect)r forWindow:(XnuWinId)wid
{
    switch (wid) {
        case XnuWinInfo:  self.infoRect = r; break;
        case XnuWinTerm:  self.termRect = r; break;
        case XnuWinCalc:  self.calcRect = r; break;
        case XnuWinNotes: self.notesRect = r; break;
        default:          break;
    }
}

- (void)bringWindowToFront:(XnuWinId)wid
{
    NSNumber *num = @(wid);
    [self.winOrder removeObject:num];
    [self.winOrder addObject:num];
    self.frontWin = wid;
}

- (void)syncFrontWindow
{
    for (NSInteger i = (NSInteger)self.winOrder.count - 1; i >= 0; i--) {
        XnuWinId wid = (XnuWinId)self.winOrder[(NSUInteger)i].integerValue;
        if ([self isWindowVisible:wid]) {
            self.frontWin = wid;
            return;
        }
    }
    self.frontWin = XnuWinNone;
}

static NSString *format_calc_num(double v)
{
    if (!isfinite(v))
        return @"Error";
    if (fabs(v) < 1e-12)
        v = 0.0;
    char buf[64];
    snprintf(buf, sizeof(buf), "%.10g", v);
    return [NSString stringWithUTF8String:buf];
}

- (void)calcPressKey:(const char *)k
{
    if (!k || !k[0])
        return;
    if (strcmp(k, "C") == 0) {
        [self.calcDisplay setString:@"0"];
        self.calcExpr = @"";
        self.calcAccum = 0.0;
        self.calcPendingOp = 0;
        self.calcFreshEntry = YES;
        [self redraw];
        return;
    }
    if ((k[0] >= '0' && k[0] <= '9' && k[1] == '\0') || strcmp(k, ".") == 0) {
        if (self.calcFreshEntry) {
            [self.calcDisplay setString:(k[0] == '.' ? @"0." : [NSString stringWithUTF8String:k])];
            self.calcFreshEntry = NO;
        } else {
            if (k[0] == '.' && [self.calcDisplay rangeOfString:@"."].location != NSNotFound)
                return;
            if ([self.calcDisplay isEqualToString:@"0"] && k[0] != '.')
                [self.calcDisplay setString:[NSString stringWithUTF8String:k]];
            else if (self.calcDisplay.length < 16)
                [self.calcDisplay appendString:[NSString stringWithUTF8String:k]];
        }
        [self redraw];
        return;
    }
    double cur = strtod(self.calcDisplay.UTF8String, NULL);
    if (strcmp(k, "+/-") == 0) {
        [self.calcDisplay setString:format_calc_num(-cur)];
        [self redraw];
        return;
    }
    if (strcmp(k, "%") == 0) {
        [self.calcDisplay setString:format_calc_num(cur / 100.0)];
        self.calcFreshEntry = YES;
        [self redraw];
        return;
    }
    char op = k[0];
    if (op == '+' || op == '-' || op == '*' || op == '/' || op == '=') {
        if (self.calcPendingOp && !self.calcFreshEntry) {
            double res = self.calcAccum;
            if (self.calcPendingOp == '+') res += cur;
            else if (self.calcPendingOp == '-') res -= cur;
            else if (self.calcPendingOp == '*') res *= cur;
            else if (self.calcPendingOp == '/') res = (cur == 0.0) ? NAN : (res / cur);
            self.calcAccum = res;
            [self.calcDisplay setString:format_calc_num(res)];
        } else if (op != '=') {
            self.calcAccum = cur;
        }
        if (op == '=') {
            self.calcExpr = @"";
            self.calcPendingOp = 0;
        } else {
            self.calcPendingOp = op;
            const char *sym = (op == '*') ? "×" : (op == '/') ? "÷" : (op == '-') ? "−" : "+";
            self.calcExpr = [NSString stringWithFormat:@"%@ %s", format_calc_num(self.calcAccum), sym];
        }
        self.calcFreshEntry = YES;
        [self redraw];
    }
}

- (void)loadNotesFile
{
    NSString *path = @"/Users/xnu/Desktop/Notes.txt";
    NSError *err = nil;
    NSString *s = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:&err];
    if (s) {
        [self.notesBuf setString:s];
        self.notesStatus = @"Loaded ~/Desktop/Notes.txt";
    } else {
        [self.notesBuf setString:@"xnulinux macOS 26.7.3 Notes\n\nType here when this window is active.\nClick Save (or Ctrl+S) to write ~/Desktop/Notes.txt.\n"];
        self.notesStatus = @"Unsaved scratchpad";
    }
}

- (void)saveNotesFile
{
    NSString *dir = @"/Users/xnu/Desktop";
    [[NSFileManager defaultManager] createDirectoryAtPath:dir
                              withIntermediateDirectories:YES
                                               attributes:nil
                                                    error:nil];
    NSString *path = [dir stringByAppendingPathComponent:@"Notes.txt"];
    NSError *err = nil;
    if ([self.notesBuf writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:&err]) {
        self.notesStatus = [NSString stringWithFormat:@"Saved %lu chars -> ~/Desktop/Notes.txt",
                            (unsigned long)self.notesBuf.length];
    } else {
        self.notesStatus = [NSString stringWithFormat:@"Save error: %@", err.localizedDescription ?: @"failed"];
    }
    [self redraw];
}

- (void)updateClock
{
    NSDateFormatter *df = [NSDateFormatter new];
    df.dateFormat = @"EEE HH:mm:ss";
    self.clockText = [NSString stringWithFormat:@"en0: %@   |   %@", en0_ipv4(), [df stringFromDate:[NSDate date]]];
    self.cursorBlinkOn = !self.cursorBlinkOn;
    [self redraw];
}

- (NSRect)rectForButton:(XnuBtnId)btn
{
    if (btn >= XnuBtnCalcBase && btn < XnuBtnCalcBase + 19) {
        int idx = (int)(btn - XnuBtnCalcBase);
        NSRect r = self.calcRect;
        CGFloat pad = 14.0, gap = 8.0;
        CGFloat cellW = (r.size.width - pad * 2.0 - gap * 3.0) / 4.0;
        CGFloat cellH = 44.0;
        int row = idx / 4;
        int col = idx % 4;
        CGFloat baseY = r.origin.y + pad + (4 - row) * (cellH + gap);
        if (idx == 16) { // wide '0'
            return NSMakeRect(r.origin.x + pad, baseY, cellW * 2.0 + gap, cellH);
        }
        if (idx == 17) col = 2; // '.'
        if (idx == 18) col = 3; // '='
        return NSMakeRect(r.origin.x + pad + col * (cellW + gap), baseY, cellW, cellH);
    }
    switch (btn) {
        case XnuBtnMetalTest:
            return NSMakeRect(self.infoRect.origin.x + 22.0, self.infoRect.origin.y + 46.0, 210.0, 38.0);
        case XnuBtnTermRun:
            return NSMakeRect(NSMaxX(self.termRect) - 96.0, self.termRect.origin.y + 12.0, 84.0, 32.0);
        case XnuBtnNotesSave:
            return NSMakeRect(NSMaxX(self.notesRect) - 180.0, self.notesRect.origin.y + 12.0, 78.0, 30.0);
        case XnuBtnNotesClear:
            return NSMakeRect(NSMaxX(self.notesRect) - 94.0, self.notesRect.origin.y + 12.0, 80.0, 30.0);
        case XnuBtnDockTerminal:
        case XnuBtnDockAbout:
        case XnuBtnDockMetal:
        case XnuBtnDockCalc:
        case XnuBtnDockNotes:
        case XnuBtnDockShutdown: {
            NSInteger idx = (NSInteger)(btn - XnuBtnDockTerminal);
            return NSMakeRect(self.dockRect.origin.x + 18.0 + idx * 110.0,
                              self.dockRect.origin.y + 11.0, 102.0, 36.0);
        }
        default:
            return NSZeroRect;
    }
}

- (void)drawInfoWindow
{
    NSRect r = self.infoRect;
    draw_window_frame(r, @"About xnulinux macOS", self.frontWin == XnuWinInfo);

    NSDictionary *heroAttrs = @{
        NSFontAttributeName: [NSFont boldSystemFontOfSize:21.0],
        NSForegroundColorAttributeName: [NSColor whiteColor],
    };
    [@"macOS 26.7.3 (25G342)\nZero-Hypervisor x86_64 Linux"
        drawInRect:NSMakeRect(r.origin.x + 22.0, NSMaxY(r) - kTitleBarH - 84.0, r.size.width - 44.0, 62.0)
        withAttributes:heroAttrs];

    NSDictionary *specAttrs = @{
        NSFontAttributeName: [NSFont monospacedSystemFontOfSize:11.5 weight:NSFontWeightRegular],
        NSForegroundColorAttributeName: [NSColor colorWithSRGBRed:0.78 green:0.86 blue:0.96 alpha:1.0],
    };
    [self.specsText
        drawInRect:NSMakeRect(r.origin.x + 22.0, NSMaxY(r) - kTitleBarH - 294.0, r.size.width - 44.0, 195.0)
        withAttributes:specAttrs];

    NSDictionary *metalAttrs = @{
        NSFontAttributeName: [NSFont monospacedSystemFontOfSize:12.0 weight:NSFontWeightMedium],
        NSForegroundColorAttributeName: [NSColor colorWithSRGBRed:0.35 green:0.95 blue:0.65 alpha:1.0],
    };
    [self.metalStatusText
        drawInRect:NSMakeRect(r.origin.x + 22.0, r.origin.y + 104.0, r.size.width - 44.0, 44.0)
        withAttributes:metalAttrs];

    draw_rounded_button([self rectForButton:XnuBtnMetalTest], @"Run Metal GPU Test",
                        self.pressedBtn == XnuBtnMetalTest, YES);
}

- (void)drawTermWindow
{
    NSRect r = self.termRect;
    draw_window_frame(r, @"Terminal — xnu@macos (/bin/sh)", self.frontWin == XnuWinTerm);

    CGFloat tw = r.size.width;
    CGFloat th = r.size.height - kTitleBarH;
    NSRect tv = NSMakeRect(r.origin.x + 12.0, r.origin.y + 54.0, tw - 24.0, th - 66.0);

    // Console output pane
    [[NSColor colorWithSRGBRed:0.06 green:0.08 blue:0.11 alpha:1.0] setFill];
    NSRectFill(tv);
    [[NSColor colorWithSRGBRed:1.0 green:1.0 blue:1.0 alpha:0.10] setStroke];
    [NSBezierPath strokeRect:NSInsetRect(tv, 0.5, 0.5)];

    [NSGraphicsContext saveGraphicsState];
    [NSBezierPath clipRect:NSInsetRect(tv, 4.0, 4.0)];
    NSDictionary *termAttrs = @{
        NSFontAttributeName: [NSFont monospacedSystemFontOfSize:12.5 weight:NSFontWeightRegular],
        NSForegroundColorAttributeName: [NSColor colorWithSRGBRed:0.86 green:0.94 blue:0.89 alpha:1.0],
    };
    CGFloat lineH = 17.0;
    CGFloat padX = 10.0, padY = 8.0;
    NSInteger visible = MAX(1, (NSInteger)((tv.size.height - padY * 2.0) / lineH));
    NSInteger total = (NSInteger)self.termLines.count;
    if (total > 1 && self.termLines[(NSUInteger)(total - 1)].length == 0)
        total--;
    NSInteger endIdx = MAX(0, total - self.scrollLinesFromBottom);
    NSInteger startIdx = MAX(0, endIdx - visible);

    CGFloat y = NSMaxY(tv) - padY - lineH;
    for (NSInteger i = startIdx; i < endIdx && y >= tv.origin.y + padY - 2.0; i++) {
        [self.termLines[(NSUInteger)i] drawAtPoint:NSMakePoint(tv.origin.x + padX, y) withAttributes:termAttrs];
        y -= lineH;
    }
    [NSGraphicsContext restoreGraphicsState];

    // Command input bar
    NSRect inBox = NSMakeRect(r.origin.x + 12.0, r.origin.y + 13.0, tw - 116.0, 30.0);
    NSBezierPath *inPath = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(inBox, 0.5, 0.5) xRadius:6.0 yRadius:6.0];
    [[NSColor colorWithSRGBRed:0.09 green:0.11 blue:0.16 alpha:1.0] setFill];
    [inPath fill];
    [[NSColor colorWithSRGBRed:0.35 green:0.75 blue:0.98 alpha:0.60] setStroke];
    inPath.lineWidth = 1.0;
    [inPath stroke];

    NSString *prompt = [NSString stringWithFormat:@"xnu@macos %% %@%s",
                        self.inputBuf, self.cursorBlinkOn ? "_" : " "];
    NSDictionary *inAttrs = @{
        NSFontAttributeName: [NSFont monospacedSystemFontOfSize:12.5 weight:NSFontWeightRegular],
        NSForegroundColorAttributeName: (self.inputBuf.length > 0
            ? [NSColor colorWithSRGBRed:0.95 green:0.98 blue:1.0 alpha:1.0]
            : [NSColor colorWithSRGBRed:0.65 green:0.78 blue:0.90 alpha:1.0]),
    };
    [NSGraphicsContext saveGraphicsState];
    [NSBezierPath clipRect:NSInsetRect(inBox, 6.0, 2.0)];
    [prompt drawAtPoint:NSMakePoint(inBox.origin.x + 8.0, inBox.origin.y + 7.0) withAttributes:inAttrs];
    [NSGraphicsContext restoreGraphicsState];

    draw_rounded_button([self rectForButton:XnuBtnTermRun], @"Run",
                        self.pressedBtn == XnuBtnTermRun, NO);
}

- (void)drawCalcWindow
{
    NSRect r = self.calcRect;
    draw_window_frame(r, @"Calculator", self.frontWin == XnuWinCalc);

    // Numeric display panel
    NSRect disp = NSMakeRect(r.origin.x + 14.0, NSMaxY(r) - kTitleBarH - 96.0, r.size.width - 28.0, 82.0);
    NSBezierPath *dp = [NSBezierPath bezierPathWithRoundedRect:disp xRadius:8.0 yRadius:8.0];
    [[NSColor colorWithSRGBRed:0.06 green:0.08 blue:0.11 alpha:1.0] setFill];
    [dp fill];
    [[NSColor colorWithSRGBRed:1.0 green:1.0 blue:1.0 alpha:0.12] setStroke];
    dp.lineWidth = 1.0;
    [dp stroke];

    NSMutableParagraphStyle *rps = [NSMutableParagraphStyle new];
    rps.alignment = NSTextAlignmentRight;
    rps.lineBreakMode = NSLineBreakByTruncatingHead;
    if (self.calcExpr.length > 0) {
        [self.calcExpr drawInRect:NSMakeRect(disp.origin.x + 10.0, NSMaxY(disp) - 24.0, disp.size.width - 20.0, 18.0)
                   withAttributes:@{
                       NSFontAttributeName: [NSFont monospacedDigitSystemFontOfSize:13.0 weight:NSFontWeightRegular],
                       NSForegroundColorAttributeName: [NSColor colorWithSRGBRed:0.65 green:0.75 blue:0.88 alpha:0.9],
                       NSParagraphStyleAttributeName: rps,
                   }];
    }
    [self.calcDisplay drawInRect:NSMakeRect(disp.origin.x + 10.0, disp.origin.y + 10.0, disp.size.width - 20.0, 40.0)
                  withAttributes:@{
                      NSFontAttributeName: [NSFont monospacedDigitSystemFontOfSize:30.0 weight:NSFontWeightSemibold],
                      NSForegroundColorAttributeName: [NSColor whiteColor],
                      NSParagraphStyleAttributeName: rps,
                  }];

    static NSString *const kCalcLabels[19] = {
        @"C", @"±", @"%", @"÷",
        @"7", @"8", @"9", @"×",
        @"4", @"5", @"6", @"−",
        @"1", @"2", @"3", @"+",
        @"0", @".", @"=",
    };
    for (int i = 0; i < 19; i++) {
        XnuBtnId bid = (XnuBtnId)(XnuBtnCalcBase + i);
        BOOL isOp = (i == 3 || i == 7 || i == 11 || i == 15 || i == 18);
        draw_rounded_button([self rectForButton:bid], kCalcLabels[i],
                            self.pressedBtn == bid, isOp);
    }
}

- (void)drawNotesWindow
{
    NSRect r = self.notesRect;
    draw_window_frame(r, @"Notes — ~/Desktop/Notes.txt", self.frontWin == XnuWinNotes);

    NSRect body = NSMakeRect(r.origin.x + 12.0, r.origin.y + 52.0, r.size.width - 24.0, r.size.height - kTitleBarH - 64.0);
    [[NSColor colorWithSRGBRed:0.08 green:0.09 blue:0.13 alpha:1.0] setFill];
    NSRectFill(body);
    [[NSColor colorWithSRGBRed:1.0 green:1.0 blue:1.0 alpha:0.12] setStroke];
    [NSBezierPath strokeRect:NSInsetRect(body, 0.5, 0.5)];

    [NSGraphicsContext saveGraphicsState];
    [NSBezierPath clipRect:NSInsetRect(body, 6.0, 6.0)];
    NSString *shown = (self.frontWin == XnuWinNotes && self.cursorBlinkOn)
        ? [self.notesBuf stringByAppendingString:@"_"]
        : self.notesBuf;
    NSDictionary *attrs = @{
        NSFontAttributeName: [NSFont monospacedSystemFontOfSize:13.0 weight:NSFontWeightRegular],
        NSForegroundColorAttributeName: [NSColor colorWithSRGBRed:0.93 green:0.95 blue:0.99 alpha:1.0],
    };
    [shown drawInRect:NSInsetRect(body, 10.0, 10.0) withAttributes:attrs];
    [NSGraphicsContext restoreGraphicsState];

    [self.notesStatus drawInRect:NSMakeRect(r.origin.x + 14.0, r.origin.y + 18.0, r.size.width - 204.0, 18.0)
                  withAttributes:@{
                      NSFontAttributeName: [NSFont systemFontOfSize:11.5 weight:NSFontWeightRegular],
                      NSForegroundColorAttributeName: [NSColor colorWithSRGBRed:0.65 green:0.75 blue:0.88 alpha:0.95],
                  }];

    draw_rounded_button([self rectForButton:XnuBtnNotesSave], @"Save",
                        self.pressedBtn == XnuBtnNotesSave, YES);
    draw_rounded_button([self rectForButton:XnuBtnNotesClear], @"Clear",
                        self.pressedBtn == XnuBtnNotesClear, NO);
}

- (void)drawDesktopInRect:(NSRect)bounds
{
    CGFloat W = bounds.size.width, H = bounds.size.height;

    // 1. Wallpaper gradient
    NSGradient *grad = [[NSGradient alloc] initWithColors:@[
        [NSColor colorWithSRGBRed:0.04 green:0.08 blue:0.17 alpha:1.0],
        [NSColor colorWithSRGBRed:0.08 green:0.18 blue:0.34 alpha:1.0],
        [NSColor colorWithSRGBRed:0.16 green:0.10 blue:0.28 alpha:1.0],
    ]];
    [grad drawInRect:bounds angle:32.0];

    // 2. Top macOS menu bar
    NSRect mb = NSMakeRect(0, H - kMenuBarH, W, kMenuBarH);
    [[NSColor colorWithSRGBRed:0.07 green:0.09 blue:0.14 alpha:0.96] setFill];
    NSRectFill(mb);
    [[NSColor colorWithSRGBRed:1.0 green:1.0 blue:1.0 alpha:0.12] setFill];
    NSRectFill(NSMakeRect(0, H - kMenuBarH, W, 1.0));

    [@"macOS 26.7.3 Tahoe   |   xnulinux x86_64 (Zero Hypervisor)"
        drawAtPoint:NSMakePoint(14.0, H - kMenuBarH + 6.0)
        withAttributes:@{
            NSFontAttributeName: [NSFont systemFontOfSize:13.0 weight:NSFontWeightSemibold],
            NSForegroundColorAttributeName: [NSColor whiteColor],
        }];

    [[NSString stringWithFormat:@"Metal: %@", self.gpuName]
        drawAtPoint:NSMakePoint(440.0, H - kMenuBarH + 7.0)
        withAttributes:@{
            NSFontAttributeName: [NSFont monospacedSystemFontOfSize:11.5 weight:NSFontWeightMedium],
            NSForegroundColorAttributeName: [NSColor colorWithSRGBRed:0.40 green:0.95 blue:0.68 alpha:1.0],
        }];

    NSMutableParagraphStyle *rps = [NSMutableParagraphStyle new];
    rps.alignment = NSTextAlignmentRight;
    [self.clockText
        drawInRect:NSMakeRect(W - 340.0, H - kMenuBarH + 5.0, 326.0, 18.0)
        withAttributes:@{
            NSFontAttributeName: [NSFont monospacedDigitSystemFontOfSize:12.5 weight:NSFontWeightMedium],
            NSForegroundColorAttributeName: [NSColor colorWithSRGBRed:0.90 green:0.93 blue:0.98 alpha:1.0],
            NSParagraphStyleAttributeName: rps,
        }];

    // 3. Windows in Z-order (back first, front on top)
    for (NSNumber *num in self.winOrder) {
        XnuWinId wid = (XnuWinId)num.integerValue;
        if (![self isWindowVisible:wid])
            continue;
        switch (wid) {
            case XnuWinInfo:  [self drawInfoWindow]; break;
            case XnuWinTerm:  [self drawTermWindow]; break;
            case XnuWinCalc:  [self drawCalcWindow]; break;
            case XnuWinNotes: [self drawNotesWindow]; break;
            default: break;
        }
    }

    // 4. Floating Dock pill (bottom center)
    NSBezierPath *dkShadow = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(self.dockRect.origin.x + 2.0, self.dockRect.origin.y - 4.0, self.dockRect.size.width, self.dockRect.size.height)
                                                             xRadius:14.0 yRadius:14.0];
    [[NSColor colorWithSRGBRed:0.0 green:0.0 blue:0.0 alpha:0.35] setFill];
    [dkShadow fill];

    NSBezierPath *dk = [NSBezierPath bezierPathWithRoundedRect:self.dockRect xRadius:14.0 yRadius:14.0];
    [[NSColor colorWithSRGBRed:0.10 green:0.13 blue:0.20 alpha:0.96] setFill];
    [dk fill];
    [[NSColor colorWithSRGBRed:1.0 green:1.0 blue:1.0 alpha:0.20] setStroke];
    dk.lineWidth = 1.0;
    [dk stroke];

    NSArray<NSString *> *dockTitles = @[@"Terminal", @"About Mac", @"Metal Test", @"Calculator", @"Notes", @"Shut Down"];
    for (NSInteger i = 0; i < 6; i++) {
        XnuBtnId bid = (XnuBtnId)(XnuBtnDockTerminal + i);
        draw_rounded_button([self rectForButton:bid], dockTitles[(NSUInteger)i],
                            self.pressedBtn == bid, NO);
    }
}

- (XnuBtnId)hitTestButton:(NSPoint)pt
{
    for (int i = 0; i < 6; i++) {
        XnuBtnId bid = (XnuBtnId)(XnuBtnDockTerminal + i);
        if (NSPointInRect(pt, [self rectForButton:bid]))
            return bid;
    }
    for (NSInteger i = (NSInteger)self.winOrder.count - 1; i >= 0; i--) {
        XnuWinId wid = (XnuWinId)self.winOrder[(NSUInteger)i].integerValue;
        if (![self isWindowVisible:wid] || !NSPointInRect(pt, [self rectForWindow:wid]))
            continue;
        if (wid == XnuWinInfo) {
            return NSPointInRect(pt, [self rectForButton:XnuBtnMetalTest]) ? XnuBtnMetalTest : XnuBtnNone;
        }
        if (wid == XnuWinTerm) {
            return NSPointInRect(pt, [self rectForButton:XnuBtnTermRun]) ? XnuBtnTermRun : XnuBtnNone;
        }
        if (wid == XnuWinCalc) {
            for (int k = 0; k < 19; k++) {
                XnuBtnId bid = (XnuBtnId)(XnuBtnCalcBase + k);
                if (NSPointInRect(pt, [self rectForButton:bid]))
                    return bid;
            }
            return XnuBtnNone;
        }
        if (wid == XnuWinNotes) {
            if (NSPointInRect(pt, [self rectForButton:XnuBtnNotesSave]))
                return XnuBtnNotesSave;
            if (NSPointInRect(pt, [self rectForButton:XnuBtnNotesClear]))
                return XnuBtnNotesClear;
            return XnuBtnNone;
        }
        return XnuBtnNone;
    }
    return XnuBtnNone;
}

- (void)activateButton:(XnuBtnId)btn
{
    if (btn >= XnuBtnCalcBase && btn < XnuBtnCalcBase + 19) {
        [self bringWindowToFront:XnuWinCalc];
        [self calcPressKey:kCalcKeys[btn - XnuBtnCalcBase]];
        return;
    }
    switch (btn) {
        case XnuBtnMetalTest:
        case XnuBtnDockMetal:
            [self runMetalBenchmark];
            break;
        case XnuBtnTermRun:
            [self runCurrentCommand];
            break;
        case XnuBtnNotesSave:
            [self saveNotesFile];
            break;
        case XnuBtnNotesClear:
            [self.notesBuf setString:@""];
            self.notesStatus = @"Cleared";
            [self redraw];
            break;
        case XnuBtnDockTerminal:
            self.termVisible = !self.termVisible;
            if (self.termVisible) [self bringWindowToFront:XnuWinTerm];
            else [self syncFrontWindow];
            [self redraw];
            break;
        case XnuBtnDockAbout:
            self.infoVisible = !self.infoVisible;
            if (self.infoVisible) [self bringWindowToFront:XnuWinInfo];
            else [self syncFrontWindow];
            [self redraw];
            break;
        case XnuBtnDockCalc:
            self.calcVisible = !self.calcVisible;
            if (self.calcVisible) [self bringWindowToFront:XnuWinCalc];
            else [self syncFrontWindow];
            [self redraw];
            break;
        case XnuBtnDockNotes:
            self.notesVisible = !self.notesVisible;
            if (self.notesVisible) [self bringWindowToFront:XnuWinNotes];
            else [self syncFrontWindow];
            [self redraw];
            break;
        case XnuBtnDockShutdown:
            system("sync; halt -q &");
            break;
        default:
            break;
    }
}

- (void)handleMouseDown:(NSPoint)pt
{
    printf("xnu-desktop: mouseDown (%.0f,%.0f) active=%d key=%d\n",
           pt.x, pt.y, [NSApp isActive] ? 1 : 0, self.desktopWin.isKeyWindow ? 1 : 0);
    fflush(stdout);
    [NSApp activateIgnoringOtherApps:YES];
    [self.desktopWin makeKeyWindow];
    [self.desktopWin makeFirstResponder:self.canvas];
    self.dragWin = XnuWinNone;
    self.pressedBtn = XnuBtnNone;

    XnuBtnId btn = [self hitTestButton:pt];
    if (btn != XnuBtnNone) {
        self.pressedBtn = btn;
        [self redraw];
        return;
    }

    for (NSInteger i = (NSInteger)self.winOrder.count - 1; i >= 0; i--) {
        XnuWinId wid = (XnuWinId)self.winOrder[(NSUInteger)i].integerValue;
        NSRect r = [self rectForWindow:wid];
        if (![self isWindowVisible:wid] || !NSPointInRect(pt, r))
            continue;
        [self bringWindowToFront:wid];
        if (pt.y >= NSMaxY(r) - kTitleBarH) {
            if (pt.x >= r.origin.x + 8.0 && pt.x <= r.origin.x + 30.0) {
                [self setWindow:wid visible:NO];
                [self syncFrontWindow];
                [self redraw];
                return;
            }
            self.dragWin = wid;
            self.dragStartPt = pt;
            self.dragStartOrigin = r.origin;
        }
        [self redraw];
        return;
    }
}

- (void)handleMouseDragged:(NSPoint)pt
{
    if (self.dragWin == XnuWinNone)
        return;
    NSRect scr = self.canvas.bounds;
    CGFloat nx = self.dragStartOrigin.x + (pt.x - self.dragStartPt.x);
    CGFloat ny = self.dragStartOrigin.y + (pt.y - self.dragStartPt.y);
    NSRect r = [self rectForWindow:self.dragWin];
    r.origin.x = MAX(0.0, MIN(scr.size.width - r.size.width, nx));
    r.origin.y = MAX(90.0, MIN(scr.size.height - kMenuBarH - r.size.height, ny));
    [self setRect:r forWindow:self.dragWin];
    [self redraw];
}

- (void)handleMouseUp:(NSPoint)pt
{
    self.dragWin = XnuWinNone;
    XnuBtnId btn = self.pressedBtn;
    self.pressedBtn = XnuBtnNone;
    if (btn != XnuBtnNone && [self hitTestButton:pt] == btn) {
        [self activateButton:btn];
    } else if (btn != XnuBtnNone) {
        [self redraw];
    }
}

- (void)handleScrollDeltaY:(CGFloat)dy
{
    if (!self.termVisible || dy == 0.0)
        return;
    NSInteger delta = (dy > 0.0) ? 3 : -3;
    NSInteger next = self.scrollLinesFromBottom + delta;
    NSInteger maxScroll = MAX(0, (NSInteger)self.termLines.count - 10);
    if (next < 0) next = 0;
    if (next > maxScroll) next = maxScroll;
    if (next != self.scrollLinesFromBottom) {
        self.scrollLinesFromBottom = next;
        [self redraw];
    }
}

static char evdev_code_to_ascii(uint16_t code, BOOL shift, BOOL caps)
{
    static const char *const kRow1  = "1234567890-=";
    static const char *const kRow1S = "!@#$%^&*()_+";
    if (code >= 2 && code <= 13)
        return shift ? kRow1S[code - 2] : kRow1[code - 2];

    static const char *const kRow2  = "qwertyuiop[]";
    static const char *const kRow2S = "QWERTYUIOP{}";
    if (code >= 16 && code <= 27) {
        BOOL alpha = (code <= 25);
        BOOL up = alpha ? (shift ^ caps) : shift;
        return up ? kRow2S[code - 16] : kRow2[code - 16];
    }

    static const char *const kRow3  = "asdfghjkl;'`";
    static const char *const kRow3S = "ASDFGHJKL:\"~";
    if (code >= 30 && code <= 41) {
        BOOL alpha = (code <= 38);
        BOOL up = alpha ? (shift ^ caps) : shift;
        return up ? kRow3S[code - 30] : kRow3[code - 30];
    }
    if (code == 43)
        return shift ? '|' : '\\';

    static const char *const kRow4  = "zxcvbnm,./";
    static const char *const kRow4S = "ZXCVBNM<>?";
    if (code >= 44 && code <= 53) {
        BOOL alpha = (code <= 50);
        BOOL up = alpha ? (shift ^ caps) : shift;
        return up ? kRow4S[code - 44] : kRow4[code - 44];
    }
    if (code == 57)
        return ' ';
    return 0;
}

- (void)connectXnuInput
{
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("XnuInput"));
    if (!svc)
        return;
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL) {
        printf("xnu-desktop: XnuInput user client open kr=0x%x\n", kr);
        fflush(stdout);
        return;
    }
    // Drain any keys queued before desktop startup
    uint64_t tmp[16];
    for (int i = 0; i < 16; i++) {
        uint32_t cnt = 16;
        if (IOConnectCallScalarMethod(conn, 0, NULL, 0, tmp, &cnt) != KERN_SUCCESS || cnt == 0)
            break;
    }
    self.inputConn = conn;
    printf("xnu-desktop: XnuInput keyboard channel connected\n");
    fflush(stdout);
}

- (void)pollXnuInputKeys
{
    if (!self.inputConn)
        return;
    uint64_t evs[16];
    uint32_t cnt = 16;
    if (IOConnectCallScalarMethod(self.inputConn, 0, NULL, 0, evs, &cnt) != KERN_SUCCESS || cnt == 0)
        return;
    for (uint32_t i = 0; i < cnt; i++) {
        uint16_t code = (uint16_t)(evs[i] >> 32);
        uint32_t val = (uint32_t)(evs[i] & 0xffffffffu);
        if (code == 42) { self.kbdShiftL = (val != 0); continue; }
        if (code == 54) { self.kbdShiftR = (val != 0); continue; }
        if (code == 29) { self.kbdCtrlL = (val != 0); continue; }
        if (code == 97) { self.kbdCtrlR = (val != 0); continue; }
        if (code == 58) { if (val) self.kbdCapsLock = !self.kbdCapsLock; continue; }
        if (val == 0)
            continue;

        BOOL shift = self.kbdShiftL || self.kbdShiftR;
        BOOL ctrl = self.kbdCtrlL || self.kbdCtrlR;
        if (code == 28 || code == 96) {
            [self handleText:@"\n" keyCode:36];
        } else if (code == 14) {
            [self handleText:@"" keyCode:51];
        } else if (code == 103) {
            [self handleText:@"" keyCode:126];
        } else if (code == 108) {
            [self handleText:@"" keyCode:125];
        } else if (ctrl && code == 46) {
            if (self.frontWin == XnuWinTerm) {
                [self.inputBuf setString:@""];
                [self redraw];
            }
        } else if (ctrl && code == 31 && self.frontWin == XnuWinNotes && self.notesVisible) {
            [self saveNotesFile];
        } else {
            char ch = evdev_code_to_ascii(code, shift, self.kbdCapsLock);
            if (ch != 0)
                [self handleText:[NSString stringWithFormat:@"%c", ch] keyCode:0];
        }
    }
}

- (void)handleText:(NSString *)chars keyCode:(uint16_t)kc
{
    // Route keyboard input to Calculator or Notes when frontmost
    if (self.frontWin == XnuWinCalc && self.calcVisible) {
        if (kc == 36 || kc == 76) { [self calcPressKey:"="]; return; }
        if (kc == 51) {
            if (!self.calcFreshEntry && self.calcDisplay.length > 1) {
                [self.calcDisplay deleteCharactersInRange:NSMakeRange(self.calcDisplay.length - 1, 1)];
            } else {
                [self.calcDisplay setString:@"0"];
                self.calcFreshEntry = YES;
            }
            [self redraw];
            return;
        }
        if (chars.length > 0) {
            unichar ch = [chars characterAtIndex:0];
            if (ch == '\r' || ch == '\n' || ch == '=') { [self calcPressKey:"="]; return; }
            if (ch == 'c' || ch == 'C') { [self calcPressKey:"C"]; return; }
            if ((ch >= '0' && ch <= '9') || ch == '.' || ch == '+' || ch == '-' || ch == '*' || ch == '/' || ch == '%') {
                char s[2] = {(char)ch, 0};
                [self calcPressKey:s];
            }
        }
        return;
    }

    if (self.frontWin == XnuWinNotes && self.notesVisible) {
        if (kc == 36 || kc == 76) {
            [self.notesBuf appendString:@"\n"];
            self.notesStatus = @"Modified (unsaved)";
            [self redraw];
            return;
        }
        if (kc == 51) {
            if (self.notesBuf.length > 0) {
                [self.notesBuf deleteCharactersInRange:NSMakeRange(self.notesBuf.length - 1, 1)];
                self.notesStatus = @"Modified (unsaved)";
                [self redraw];
            }
            return;
        }
        if (!chars.length)
            return;
        unichar ch = [chars characterAtIndex:0];
        if (ch == '\r' || ch == '\n') {
            [self.notesBuf appendString:@"\n"];
            self.notesStatus = @"Modified (unsaved)";
            [self redraw];
        } else if (ch == 0x7f || ch == 0x08) {
            if (self.notesBuf.length > 0) {
                [self.notesBuf deleteCharactersInRange:NSMakeRange(self.notesBuf.length - 1, 1)];
                self.notesStatus = @"Modified (unsaved)";
                [self redraw];
            }
        } else if (ch >= 0x20 && ch != 0x7f) {
            [self.notesBuf appendString:chars];
            self.notesStatus = @"Modified (unsaved)";
            [self redraw];
        }
        return;
    }

    if (!self.termVisible)
        return;
    if (kc == 36 || kc == 76) {
        [self runCurrentCommand];
        return;
    }
    if (kc == 51) {
        if (self.inputBuf.length > 0) {
            [self.inputBuf deleteCharactersInRange:NSMakeRange(self.inputBuf.length - 1, 1)];
            [self redraw];
        }
        return;
    }
    if (kc == 126 && self.cmdHistory.count > 0) {
        if (self.historyIdx > 0) self.historyIdx--;
        [self.inputBuf setString:self.cmdHistory[(NSUInteger)self.historyIdx]];
        [self redraw];
        return;
    }
    if (kc == 125 && self.cmdHistory.count > 0) {
        if (self.historyIdx + 1 < (NSInteger)self.cmdHistory.count) {
            self.historyIdx++;
            [self.inputBuf setString:self.cmdHistory[(NSUInteger)self.historyIdx]];
        } else {
            self.historyIdx = (NSInteger)self.cmdHistory.count;
            [self.inputBuf setString:@""];
        }
        [self redraw];
        return;
    }
    if (!chars.length)
        return;
    unichar ch = [chars characterAtIndex:0];
    if (ch == '\r' || ch == '\n') {
        [self runCurrentCommand];
    } else if (ch == 0x7f || ch == 0x08) {
        if (self.inputBuf.length > 0) {
            [self.inputBuf deleteCharactersInRange:NSMakeRange(self.inputBuf.length - 1, 1)];
            [self redraw];
        }
    } else if (ch >= 0x20 && ch != 0x7f) {
        [self.inputBuf appendString:chars];
        [self redraw];
    }
}

- (void)handleKeyEvent:(NSEvent *)ev
{
    if (!ev)
        return;
    if (self.inputConn)
        return; // Avoid duplicate input when XnuInput keyboard channel is active
    [self handleText:(ev.characters ?: @"") keyCode:ev.keyCode];
}

- (void)applicationDidChangeScreenParameters:(NSNotification *)n
{
    (void)n;
    if (!NSScreen.mainScreen || !self.desktopWin)
        return;
    NSRect scr = NSScreen.mainScreen.frame;
    [self.desktopWin setFrame:scr display:YES];
    self.canvas.frame = NSMakeRect(0, 0, scr.size.width, scr.size.height);
    CGFloat dockW = 690.0, dockH = 58.0;
    self.dockRect = NSMakeRect((scr.size.width - dockW) / 2.0, 22.0, dockW, dockH);
    [self.desktopWin orderFrontRegardless];
    [self redraw];
}

- (void)applicationWillTerminate:(NSNotification *)n
{
    (void)n;
    if (self.displaySleepAssertion != 0) {
        IOPMAssertionRelease(self.displaySleepAssertion);
        self.displaySleepAssertion = 0;
    }
}

- (void)applicationDidFinishLaunching:(NSNotification *)n
{
    (void)n;
    NSRect scr = NSScreen.mainScreen ? NSScreen.mainScreen.frame : NSMakeRect(0, 0, 1280, 800);
    CGFloat W = scr.size.width, H = scr.size.height;
    [NSApp setAppearance:[NSAppearance appearanceNamed:NSAppearanceNameDarkAqua]];

    // Prevent macOS pre-login idle display sleep from blanking the framebuffer
    IOPMAssertionID aid = 0;
    if (IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleDisplaySleep,
                                    kIOPMAssertionLevelOn,
                                    CFSTR("xnulinux hosted desktop active"),
                                    &aid) == kIOReturnSuccess) {
        self.displaySleepAssertion = aid;
    }

    self.termLines = [NSMutableArray arrayWithObject:@""];
    self.inputBuf = [NSMutableString new];
    self.cmdHistory = [NSMutableArray new];
    self.historyIdx = 0;
    self.cursorBlinkOn = YES;

    self.calcDisplay = [NSMutableString stringWithString:@"0"];
    self.calcExpr = @"";
    self.calcAccum = 0.0;
    self.calcPendingOp = 0;
    self.calcFreshEntry = YES;

    self.notesBuf = [NSMutableString new];
    [self loadNotesFile];

    self.metalDevice = MTLCreateSystemDefaultDevice();
    self.gpuName = self.metalDevice ? self.metalDevice.name : @"Software Framebuffer";

    struct utsname uts = {};
    uname(&uts);
    uint64_t memMB = sysctl_u64("hw.memsize") / (1024ULL * 1024ULL);
    uint64_t ncpu = sysctl_u64("hw.ncpu");
    NSString *cpuBrand = sysctl_str("machdep.cpu.brand_string");
    NSString *osVer = sysctl_str("kern.osversion");
    self.specsText = [NSString stringWithFormat:
                      @"Kernel:   %s %s (%s)\n"
                      @"Build:    %@\n"
                      @"CPU:      %@\n"
                      @"Cores:    %llu SMP host threads (0 hypervisor)\n"
                      @"Memory:   %llu MiB contiguous DRAM\n"
                      @"Display:  %.0f x %.0f (XnuFramebuffer)\n"
                      @"GPU:      %@\n"
                      @"Stack:    WindowServer + AppleGPUWrangler\n"
                      @"          XnuCpuMetal -> XnuDrm -> Vulkan",
                      uts.sysname, uts.release, uts.machine,
                      osVer, cpuBrand, (unsigned long long)ncpu,
                      (unsigned long long)memMB, W, H, self.gpuName];
    self.metalStatusText = @"Running initial Metal GPU test...";

    self.infoRect = NSMakeRect(28.0, 114.0, 512.0, H - 172.0);
    self.termRect = NSMakeRect(560.0, 114.0, W - 588.0, H - 172.0);
    self.calcRect = NSMakeRect(190.0, MAX(114.0, (H - 396.0) / 2.0), 292.0, 396.0);
    self.notesRect = NSMakeRect(530.0, MAX(114.0, (H - 400.0) / 2.0), 480.0, 400.0);
    CGFloat dockW = 690.0, dockH = 58.0;
    self.dockRect = NSMakeRect((W - dockW) / 2.0, 22.0, dockW, dockH);
    self.infoVisible = YES;
    self.termVisible = YES;
    self.calcVisible = NO;
    self.notesVisible = NO;
    self.winOrder = [NSMutableArray arrayWithObjects:@(XnuWinInfo), @(XnuWinCalc), @(XnuWinNotes), @(XnuWinTerm), nil];
    self.frontWin = XnuWinTerm;

    // Single flat borderless opaque window with 0 subviews -> never flattened by QuartzCore
    self.desktopWin = [[XnuDesktopWindow alloc] initWithContentRect:scr
                                                          styleMask:NSWindowStyleMaskBorderless
                                                            backing:NSBackingStoreBuffered
                                                              defer:NO];
    self.desktopWin.canBecomeVisibleWithoutLogin = YES;
    self.desktopWin.hasShadow = NO;
    self.desktopWin.opaque = YES;
    self.desktopWin.level = NSNormalWindowLevel;
    self.desktopWin.backgroundColor = [NSColor blackColor];

    self.canvas = [[XnuDesktopCanvasView alloc] initWithFrame:NSMakeRect(0, 0, W, H)];
    self.canvas.app = self;
    self.desktopWin.contentView = self.canvas;

    [self updateClock];
    [self.desktopWin makeKeyAndOrderFront:nil];
    [self.desktopWin orderFrontRegardless];
    [self.desktopWin makeFirstResponder:self.canvas];
    [NSApp activateIgnoringOtherApps:YES];

    [self runMetalBenchmark];
    [self startTerminalShell];
    [self connectXnuInput];

    [NSTimer scheduledTimerWithTimeInterval:0.02 repeats:YES block:^(NSTimer *t) {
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
        [self updateClock];
    }];

    printf("xnu-desktop: ready (display=%.0fx%.0f gpu=%s wsPid=%d assertion=%u)\n",
           W, H, self.gpuName.UTF8String, (int)self.wsPid, (unsigned)self.displaySleepAssertion);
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
        // Wait for WindowServer process BEFORE touching CoreGraphics so SkyLight
        // never caches a failed Mach bootstrap connection on early boot/restart.
        pid_t wsPid = 0;
        for (int i = 0; i < 60; i++) {
            wsPid = current_windowserver_pid();
            if (wsPid > 0)
                break;
            usleep(250000);
        }
        if (wsPid <= 0) {
            printf("xnu-desktop: WindowServer not running yet, retrying via launchd\n");
            fflush(stdout);
            return 1;
        }

        // Brief wait for WindowServer to bring XnuFramebuffer online. Never fall
        // through into [NSApp run] without an online display (otherwise AppKit
        // stalls forever on a dead connection and leaves the screen black).
        BOOL haveDisplay = NO;
        for (int i = 0; i < 8; i++) {
            if (is_login_done())
                return 0;
            if (current_windowserver_pid() != wsPid) {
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

        // Monitor WindowServer PID on a background GCD queue so even if AppKit/HIToolbox
        // blocks before or after launch on a dead WindowServer Mach port, we exit cleanly
        // and launchd (KeepAlive + ThrottleInterval=2) respawns us on the new WindowServer.
        static dispatch_source_t sWsWatch = nil;
        sWsWatch = dispatch_source_create(
            DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
            dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
        dispatch_source_set_timer(sWsWatch, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC),
                                  NSEC_PER_SEC, NSEC_PER_SEC / 4);
        dispatch_source_set_event_handler(sWsWatch, ^{
            pid_t curWs = current_windowserver_pid();
            if (curWs != wsPid) {
                printf("xnu-desktop: WindowServer PID changed (%d -> %d), exiting for clean reconnect\n",
                       (int)wsPid, (int)curWs);
                fflush(stdout);
                _exit(1);
            }
        });
        dispatch_resume(sWsWatch);

        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        XnuDesktopApp *app = [XnuDesktopApp new];
        app.exitAfterSec = exitAfter;
        app.wsPid = wsPid;
        [NSApp setDelegate:app];
        [NSApp run];
    }
    return 0;
}
