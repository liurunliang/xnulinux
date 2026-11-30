// SPDX-License-Identifier: GPL-2.0-only
// Clean-room AppKit helper dylib for hosted x86_64 macOS pre-login GUI sessions.
//
// On non-Apple x86_64 hardware (no Apple SMC), Apple's loginwindow cannot run
// because its __TEXT is SG_PROTECTED_VERSION_1, leaving WindowServer in its
// pre-login state (kCGSessionLoginDoneKey = 0) where untagged windows are
// rejected. When injected via DYLD_INSERT_LIBRARIES into unencrypted macOS
// AppKit apps (Calculator, TextEdit, Terminal, Activity Monitor, etc.), this
// helper opts each NSWindow into Apple's public canBecomeVisibleWithoutLogin
// property so WindowServer composites them onto the live desktop.

#import <Cocoa/Cocoa.h>
#import <objc/runtime.h>

static IMP g_origInitWindow = NULL;
static IMP g_origOrderWindow = NULL;
static IMP g_origMakeKey = NULL;
static IMP g_origSetPolicy = NULL;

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

static void xnu_prep_window(NSWindow *w)
{
    if (!w)
        return;
    [w setCanBecomeVisibleWithoutLogin:YES];
    [w setHasShadow:NO];
    if ([w level] == NSNormalWindowLevel)
        [w setLevel:NSNormalWindowLevel + 1];
}

// On macOS 26 with CompositorSW (IOFramebuffer without IOAccelDisplayPipe),
// NSWindowStyleMaskTitled creates an NSThemeFrame/FlattenNode that triggers
// CA::OGL::Context::push_surface SIGABRT on redraw. Use borderless windows
// in pre-login CompositorSW sessions so apps stay crash-free.
static id xnu_initWindow(id self, SEL _cmd, NSRect rect, NSWindowStyleMask style,
                         NSBackingStoreType backing, BOOL defer)
{
    if (style & NSWindowStyleMaskTitled)
        style = NSWindowStyleMaskBorderless;
    id w = ((id (*)(id, SEL, NSRect, NSWindowStyleMask, NSBackingStoreType, BOOL))g_origInitWindow)(
        self, _cmd, rect, style, backing, defer);
    xnu_prep_window((NSWindow *)w);
    return w;
}

static void xnu_orderWindow(id self, SEL _cmd, NSWindowOrderingMode place, NSInteger otherWin)
{
    xnu_prep_window((NSWindow *)self);
    ((void (*)(id, SEL, NSWindowOrderingMode, NSInteger))g_origOrderWindow)(self, _cmd, place, otherWin);
}

static void xnu_makeKey(id self, SEL _cmd, id sender)
{
    NSWindow *w = (NSWindow *)self;
    xnu_prep_window(w);
    [w orderFrontRegardless];
    ((void (*)(id, SEL, id))g_origMakeKey)(self, _cmd, sender);
}

static BOOL xnu_setPolicy(id self, SEL _cmd, NSApplicationActivationPolicy pol)
{
    (void)pol;
    return ((BOOL (*)(id, SEL, NSApplicationActivationPolicy))g_origSetPolicy)(
        self, _cmd, NSApplicationActivationPolicyAccessory);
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
    Method m1 = class_getInstanceMethod(winCls, @selector(orderWindow:relativeTo:));
    if (m1)
        g_origOrderWindow = method_setImplementation(m1, (IMP)xnu_orderWindow);
    Method m2 = class_getInstanceMethod(winCls, @selector(makeKeyAndOrderFront:));
    if (m2)
        g_origMakeKey = method_setImplementation(m2, (IMP)xnu_makeKey);
    Method m3 = class_getInstanceMethod([NSApplication class], @selector(setActivationPolicy:));
    if (m3)
        g_origSetPolicy = method_setImplementation(m3, (IMP)xnu_setPolicy);
}
