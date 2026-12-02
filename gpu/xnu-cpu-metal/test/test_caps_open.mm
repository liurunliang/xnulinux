// SPDX-License-Identifier: GPL-2.0-or-later
// The Metal device of a process that finds the device's answers in the registry ("XnuMetalCaps", XnuCpuMetalPlugin.mm).
// Verifies:
// 1. The Metal device is there before its Vulkan device is opened: the open is a block handed to another thread.
// 2. What Metal asks of the device first (name, maxBufferLength, maxThreadsPerThreadgroup, supportsFamily:) is answered
//    from the registry, and no answer waits for the open.
// 3. The first use of the device itself waits for the open, and then has a device that works.
// 4. That first use may be inside an image's initializer under dlopen, where dyld lets no other thread load an image:
//    the open loads none.
//
// Nothing here depends on when a thread runs. The registry's answer, the block of the open and the wait for it pass
// through the test (test_caps_open_hooks.mm): the open is held until the first wait for it, and starts from there.
//
// Usage: test_caps_open <bundle> venus <first-use image>   (scripts/test-caps-open.sh; needs a Venus host)

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "test_caps_open.h"

@interface XcmBundleDeviceStub : NSObject
- (id)initWithAcceleratorPort:(unsigned)port;
@end

// Answers no driver gives, so one that came from the device and not from the registry shows
static const char *const kName = "the registry's device";
static const uint64_t kMaxBufferLength = 0x12345000;
static const uint64_t kThreads[3] = {17, 19, 23};

static id<MTLDevice> gDevice;
static id<MTLBuffer> gFirstBuffer;

// The first use of the device, called by the first-use image's initializer
extern "C" __attribute__((visibility("default"))) void xcm_test_first_use(void) {
    gFirstBuffer = [gDevice newBufferWithLength:256 options:MTLResourceStorageModeShared];
}

#define FAIL(...) do { fprintf(stderr, "FAIL: " __VA_ARGS__); fprintf(stderr, "\n"); return 1; } while (0)

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 4) {
            fprintf(stderr, "Usage: %s <bundle_path> venus <first-use image>\n", argv[0]);
            return 2;
        }
        // A wait that never ends (the open waiting for a thread that waits for it) is this test's failure, not a hang
        alarm(60);

        gCaps.magic = 0x58434150;
        gCaps.version = 1;
        strlcpy(gCaps.backend, argv[2], sizeof(gCaps.backend));
        strlcpy(gCaps.name, kName, sizeof(gCaps.name));
        gCaps.maxBufferLength = kMaxBufferLength;
        memcpy(gCaps.threads, kThreads, sizeof(kThreads));
        gCaps.nFamilies = 2;
        gCaps.families[0].family = MTLGPUFamilyApple9;      // no driver's device is one, and the registry says it is
        gCaps.families[0].yes = 1;
        gCaps.families[1].family = MTLGPUFamilyMetal3;      // the registry says it is not
        gCaps.families[1].yes = 0;

        NSBundle *b = [NSBundle bundleWithPath:@(argv[1])];
        if (!b || ![b load]) FAIL("failed to load bundle %s", argv[1]);
        Class cls = [b principalClass];
        if (!cls) FAIL("no principalClass");

        io_registry_entry_t port = IORegistryGetRootEntry(kIOMainPortDefault);   // any entry: its property is ours
        gHolding = true;
        gDevice = (id<MTLDevice>)[(XcmBundleDeviceStub *)[cls alloc] initWithAcceleratorPort:port];
        gHolding = false;
        if (!gDevice) FAIL("initWithAcceleratorPort: returned nil");
        if (gHeldTotal != 1) FAIL("%u blocks handed to another thread while the device '%s' was made (the open is one)", gHeldTotal, gDevice.name.UTF8String);

        if (strcmp(gDevice.name.UTF8String ?: "", kName)) FAIL("name '%s', the registry's is '%s'", gDevice.name.UTF8String, kName);
        if (gDevice.maxBufferLength != kMaxBufferLength) FAIL("maxBufferLength %lu", (unsigned long)gDevice.maxBufferLength);
        MTLSize t = gDevice.maxThreadsPerThreadgroup;
        if (t.width != kThreads[0] || t.height != kThreads[1] || t.depth != kThreads[2])
            FAIL("maxThreadsPerThreadgroup %lu %lu %lu", (unsigned long)t.width, (unsigned long)t.height, (unsigned long)t.depth);
        if (![gDevice supportsFamily:MTLGPUFamilyApple9]) FAIL("supportsFamily:Apple9 is NO, the registry's is YES");
        if ([gDevice supportsFamily:MTLGPUFamilyMetal3]) FAIL("supportsFamily:Metal3 is YES, the registry's is NO");
        if (gWaits) FAIL("%u waits before the device was used", gWaits);
        if (gHeldNow != 1) FAIL("the open ran before the device was used");

        // The first use, in an initializer under dlopen
        if (!dlopen(argv[3], RTLD_NOW)) FAIL("dlopen(%s): %s", argv[3], dlerror());
        if (gWaitsThatStartedTheOpen != 1) FAIL("the first use of the device did not wait for the open");
        if (!gFirstBuffer) FAIL("the first buffer is nil");

        id<MTLCommandQueue> q = [gDevice newCommandQueue];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit fillBuffer:gFirstBuffer range:NSMakeRange(0, 256) value:0x5A];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) FAIL("blit fill status=%lu", (unsigned long)cb.status);
        const uint8_t *p = (const uint8_t *)gFirstBuffer.contents;
        for (int i = 0; i < 256; i++)
            if (p[i] != 0x5A) FAIL("buf[%d]=0x%02x != 0x5A", i, p[i]);

        printf("PASS: answers from the registry without a wait; the open started at the first use (in an initializer), blitFill=OK\n");
        return 0;
    }
}
