// SPDX-License-Identifier: GPL-2.0-or-later
// What test_caps_open.mm puts between the plugin and the system: the registry's answer, the block of the open and the
// wait for it. A library the test links with, because dyld takes interposing from the libraries a program starts
// with and not from the program itself.

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include "test_caps_open.h"

#define EXPORT extern "C" __attribute__((visibility("default")))
EXPORT struct XcmCaps gCaps = {};
EXPORT bool gHolding = false;
EXPORT unsigned gHeldNow = 0, gHeldTotal = 0, gWaits = 0, gWaitsThatStartedTheOpen = 0;
static NSMutableArray *gHeld;       // [queue, block] pairs

static CFTypeRef test_IORegistryEntryCreateCFProperty(io_registry_entry_t entry, CFStringRef key, CFAllocatorRef allocator,
                                                      IOOptionBits options) {
    if (key && CFEqual(key, CFSTR("XnuMetalCaps"))) return CFDataCreate(allocator, (const UInt8 *)&gCaps, sizeof(gCaps));
    return IORegistryEntryCreateCFProperty(entry, key, allocator, options);
}

static void test_dispatch_async(dispatch_queue_t queue, dispatch_block_t block) {
    if (gHolding && queue == dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0)) {
        if (!gHeld) gHeld = [NSMutableArray array];
        [gHeld addObject:@[queue, [block copy]]];
        gHeldNow++;
        gHeldTotal++;
        return;
    }
    dispatch_async(queue, block);
}

static intptr_t test_dispatch_group_wait(dispatch_group_t group, dispatch_time_t timeout) {
    gWaits++;
    if (gHeldNow) {
        gWaitsThatStartedTheOpen++;
        for (NSArray *pair in gHeld) dispatch_async(pair[0], pair[1]);
        [gHeld removeAllObjects];
        gHeldNow = 0;
    }
    return dispatch_group_wait(group, timeout);
}

#define INTERPOSE(replacement, original)                                                                      \
    __attribute__((used, section("__DATA,__interpose"))) static const struct { const void *r, *o; }           \
        interpose_##original = {(const void *)(replacement), (const void *)(original)};
INTERPOSE(test_IORegistryEntryCreateCFProperty, IORegistryEntryCreateCFProperty)
INTERPOSE(test_dispatch_async, dispatch_async)
INTERPOSE(test_dispatch_group_wait, dispatch_group_wait)
