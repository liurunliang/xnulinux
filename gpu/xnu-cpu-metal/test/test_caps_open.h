// SPDX-License-Identifier: GPL-2.0-or-later
// Shared by test_caps_open.mm and its interposing library (test_caps_open_hooks.mm).
#pragma once
#include <stdbool.h>
#include <stdint.h>

// As XnuCpuMetalPlugin.mm has it
struct XcmCaps {
    uint32_t magic, version;
    char backend[16];
    char name[128];
    uint64_t maxBufferLength, threads[3];
    uint32_t nFamilies, pad;
    struct { int64_t family; uint64_t yes; } families[32];
};

#ifdef __cplusplus
extern "C" {
#endif
extern struct XcmCaps gCaps;        // what the registry answers for "XnuMetalCaps"
extern bool gHolding;               // while the Metal device is being made: the open's block is kept, not run
extern unsigned gHeldNow, gHeldTotal, gWaits, gWaitsThatStartedTheOpen;
#ifdef __cplusplus
}
#endif
