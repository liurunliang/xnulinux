// SPDX-License-Identifier: GPL-2.0-or-later
#include <os/lock.h>
#include <objc/message.h>
// XnuCpuMetal.bundle — Pure-CPU Metal plugin for xnulinux (macOS 27).
// Principal class: XnuCpuMetalDevice (subclass of IOGPUMetalDevice).
// Backend: libxnu_m2v.dylib (steelbrain/metal2vulkan) -> libvulkan.1.dylib -> Mesa lavapipe (libvulkan_lvp.dylib).

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurfaceRef.h>
#import <IOKit/IOKitLib.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <os/log.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>
#include <atomic>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <deque>
#include <algorithm>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "xnu_m2v.h"
#include "XnuCpuMetalShim.h"

@interface IOGPUMetalDevice : NSObject
@end

@protocol XcmOriginalStitching
- (NSString *)newDagStringWithGraphs:(NSArray<MTLFunctionStitchingGraph *> *)graphs;
@end

@interface MTLFunctionConstantValues (XcmPrivateAccess)
- (NSArray *)newIndexedConstantArray;
- (NSArray *)newNamedConstantArray;
@end

@protocol XcmPrivateConstantValue
- (NSUInteger)dataType;
- (void *)data;
- (NSUInteger)index;
- (NSString *)name;
@end

static bool xcmTraceOn() { static bool on = getenv("XNU_CPU_METAL_TRACE") != nullptr; return on; }

static NSError *xcmError(NSString *domain, NSInteger code, const char *fallback) {
    const char *msg = xm2v_last_error();
    NSString *desc = (msg && msg[0]) ? [NSString stringWithUTF8String:msg]
                                     : [NSString stringWithUTF8String:(fallback ?: "XnuCpuMetal error")];
    return [NSError errorWithDomain:domain code:code userInfo:@{NSLocalizedDescriptionKey: desc}];
}

static uint64_t xcmConstantBytes(uint64_t type) {
    switch (type) {
        case 3: case 29: case 33: return 4;
        case 4: case 30: case 34: return 8;
        case 5: case 31: case 35: return 12;
        case 6: case 32: case 36: return 16;
        case 16: case 37: case 41: case 121: return 2;
        case 17: case 38: case 42: case 122: return 4;
        case 18: case 39: case 43: case 123: return 6;
        case 19: case 40: case 44: case 124: return 8;
        case 45: case 49: case 53: return 1;
        case 46: case 50: case 54: return 2;
        case 47: case 51: case 55: return 3;
        case 48: case 52: case 56: return 4;
        case 81: case 85: return 8;
        case 82: case 86: return 16;
        case 83: case 87: return 24;
        case 84: case 88: return 32;
        default: return 0;
    }
}

/* ======================== MTLCompiler CodeGen (Stitched Libraries) ======================== */

typedef void (^XcmCodeGenReply)(int32_t status, const void *reply, size_t length, const char *message);

static void *xcmRunBlock(void *block) {
    @autoreleasepool { ((__bridge void (^)(void))block)(); }
    return nullptr;
}

static void xcmOnLargeStack(void (^body)(void)) {
    pthread_attr_t attr;
    pthread_t thread;
    if (pthread_attr_init(&attr)) { body(); return; }
    bool made = !pthread_attr_setstacksize(&attr, 16u << 20) &&
                !pthread_create(&thread, &attr, xcmRunBlock, (__bridge void *)body);
    pthread_attr_destroy(&attr);
    if (made) pthread_join(thread, nullptr);
    else body();
}

static NSData *xcmCodeGenRequest(uint32_t type, const std::vector<uint8_t> &request, NSString **failure) {
    static void *service = nullptr;
    static void (*build)(void *, void *, uint32_t, const void *, size_t, XcmCodeGenReply) = nullptr;
    static dispatch_once_t once;
    static std::mutex lock;
    dispatch_once(&once, ^{
        static const char kFramework[] = "/System/Library/PrivateFrameworks/MTLCompiler.framework";
        std::string path = std::string(kFramework) + "/MTLCompiler";
        void *lib = dlopen(path.c_str(), RTLD_NOW);
        if (!lib) {
            static const char kPrefix[] = "/System/Library/PrivateFrameworks/MTLCompiler.framework/Versions/";
            for (uint32_t i = 0, n = _dyld_image_count(); i < n && !lib; i++) {
                const char *name = _dyld_get_image_name(i);
                if (!name || !strstr(name, "/Metal.framework/") || strcmp(strrchr(name, '/'), "/Metal")) continue;
                unsigned long size = 0;
                const char *strings = (const char *)getsectiondata(
                    (const struct mach_header_64 *)_dyld_get_image_header(i), "__TEXT", "__cstring", &size);
                for (unsigned long at = 0; strings && at + sizeof(kPrefix) < size;) {
                    const char *text = strings + at;
                    size_t len = strnlen(text, size - at);
                    if (!strncmp(text, kPrefix, sizeof(kPrefix) - 1) && len > sizeof(kPrefix) &&
                        !strcmp(text + len - 12, "/MTLCompiler")) {
                        path.assign(text, len);
                        lib = dlopen(path.c_str(), RTLD_NOW);
                        break;
                    }
                    at += len + 1;
                }
            }
        }
        if (!lib) {
            path = std::string(kFramework) + "/Versions/Current/MTLCompiler";
            lib = dlopen(path.c_str(), RTLD_NOW);
        }
        if (!lib) {
            unsigned long highest = 0;
            for (NSString *entry in [[NSFileManager defaultManager]
                     contentsOfDirectoryAtPath:[@(kFramework) stringByAppendingString:@"/Versions"] error:nil]) {
                unsigned long ver = strtoul(entry.UTF8String, nullptr, 10);
                if (ver > highest && [entry isEqualToString:[NSString stringWithFormat:@"%lu", ver]]) highest = ver;
            }
            if (highest) {
                path = std::string(kFramework) + "/Versions/" + std::to_string(highest) + "/MTLCompiler";
                lib = dlopen(path.c_str(), RTLD_NOW);
            }
        }
        auto create = lib ? (void *(*)(const char *))dlsym(lib, "MTLCodeGenServiceCreate") : nullptr;
        build = lib ? (void (*)(void *, void *, uint32_t, const void *, size_t, XcmCodeGenReply))
                          dlsym(lib, "MTLCodeGenServiceBuildRequest")
                    : nullptr;
        service = (create && build) ? create("xnu-cpu-metal") : nullptr;
    });
    if (!service) {
        if (failure) *failure = @"MTLCompiler.framework not available";
        return nil;
    }
    __block NSData *metallib = nil;
    __block NSString *message = nil;
    __block bool called = false;
    {
        std::lock_guard<std::mutex> guard(lock);
        xcmOnLargeStack(^{
            build(service, nullptr, type, request.data(), request.size(),
                  ^(int32_t status, const void *reply, size_t length, const char *why) {
                      called = true;
                      uint32_t hdr = 0, warn = 0;
                      if (reply && length >= 16) {
                          memcpy(&hdr, (const uint8_t *)reply + 8, 4);
                          memcpy(&warn, (const uint8_t *)reply + 12, 4);
                      }
                      if (status || !reply || length < 16 || (uint64_t)hdr + warn > length) {
                          message = (why && *why) ? @(why)
                                                  : [NSString stringWithFormat:@"MTLCompiler failed (status %d)", status];
                          return;
                      }
                      metallib = [NSData dataWithBytes:(const uint8_t *)reply + hdr + warn
                                                length:length - hdr - warn];
                  });
        });
    }
    if (!called) message = @"MTLCompiler did not respond";
    if (failure) *failure = message;
    return metallib;
}

/* ======================== Base Object ======================== */

@interface XcmObject : NSObject
@property (nonatomic, copy) NSString *label;
@end
@implementation XcmObject
- (uint64_t)globalTraceObjectID { return 0; }
@end

/* ======================== Buffer ======================== */

static std::atomic<uint64_t> gNoCopyAliased{0};
static std::atomic<uint64_t> gNoCopyFallbackNoDeallocator{0};
static std::atomic<uint64_t> gNoCopyFallbackUnaligned{0};
static std::atomic<uint64_t> gNoCopyFallbackReadOnly{0};
static std::atomic<uint64_t> gNoCopyFallbackRemapErr{0};
static std::atomic<uint64_t> gNoCopyCommitSyncCopies{0};
static std::atomic<uint64_t> gNoCopyCommitSyncBytes{0};
static std::atomic<uint64_t> gNoCopyMaxAliasedLen{0};
static std::atomic<uint64_t> gNoCopyMaxNoDeallocLen{0};
static std::atomic<uint64_t> gNoCopyLastLogNs{0};

static void xcmAtomicMax(std::atomic<uint64_t> &slot, uint64_t val) {
    uint64_t cur = slot.load(std::memory_order_relaxed);
    while (val > cur && !slot.compare_exchange_weak(cur, val, std::memory_order_relaxed)) {}
}

static void xcmMaybeLogNoCopyStats(void) {
    uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    uint64_t prev = gNoCopyLastLogNs.load(std::memory_order_relaxed);
    if (prev != 0 && now - prev < 15ULL * 1000000000ULL) return;
    if (!gNoCopyLastLogNs.compare_exchange_strong(prev, now, std::memory_order_relaxed)) return;
    os_log_info(OS_LOG_DEFAULT,
                "XnuCpuMetal: NoCopy stats aliased=%llu(max=%llu) noDealloc=%llu(max=%llu) ro=%llu unal=%llu remapErr=%llu commitSyncCopies=%llu commitSyncBytes=%llu",
                (unsigned long long)gNoCopyAliased.load(std::memory_order_relaxed),
                (unsigned long long)gNoCopyMaxAliasedLen.load(std::memory_order_relaxed),
                (unsigned long long)gNoCopyFallbackNoDeallocator.load(std::memory_order_relaxed),
                (unsigned long long)gNoCopyMaxNoDeallocLen.load(std::memory_order_relaxed),
                (unsigned long long)gNoCopyFallbackReadOnly.load(std::memory_order_relaxed),
                (unsigned long long)gNoCopyFallbackUnaligned.load(std::memory_order_relaxed),
                (unsigned long long)gNoCopyFallbackRemapErr.load(std::memory_order_relaxed),
                (unsigned long long)gNoCopyCommitSyncCopies.load(std::memory_order_relaxed),
                (unsigned long long)gNoCopyCommitSyncBytes.load(std::memory_order_relaxed));
}

static BOOL xcmRangeIsFullyWritable(void *ptr, size_t len) {
    if (!ptr || len == 0) return NO;
    mach_vm_address_t cur = (mach_vm_address_t)ptr;
    mach_vm_address_t end = cur + (mach_vm_size_t)len;
    if (end < cur) return NO;
    while (cur < end) {
        mach_vm_address_t regAddr = cur;
        mach_vm_size_t regSize = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj = MACH_PORT_NULL;
        kern_return_t kr = mach_vm_region(mach_task_self(), &regAddr, &regSize,
                                          VM_REGION_BASIC_INFO_64,
                                          (vm_region_info_t)&info, &count, &obj);
        if (obj != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), obj);
        if (kr != KERN_SUCCESS || regSize == 0 || regAddr > cur) return NO;
        if ((info.protection & VM_PROT_WRITE) == 0) return NO;
        mach_vm_address_t next = regAddr + regSize;
        if (next <= cur) return NO;
        cur = next;
    }
    return YES;
}

typedef struct Xm2vDevice Xm2vDevice;
static Xm2vDevice *xcmDeviceHandle();
static uint64_t xcmDev_recommendedMaxWorkingSetSize(id self, SEL);
static std::atomic<int64_t> gCurrentAllocatedBytes{0};
static std::mutex gVolatileMu;
static std::vector<__weak id> gVolatileResources;

static inline void xcmAddAllocatedBytes(uint64_t n) {
    if (n) gCurrentAllocatedBytes.fetch_add((int64_t)n, std::memory_order_relaxed);
}
static inline void xcmSubAllocatedBytes(uint64_t n) {
    if (n) gCurrentAllocatedBytes.fetch_sub((int64_t)n, std::memory_order_relaxed);
}
static void xcmRegisterVolatileResource(id obj) {
    if (!obj) return;
    std::lock_guard<std::mutex> lk(gVolatileMu);
    if (gVolatileResources.size() > 256) {
        gVolatileResources.erase(
            std::remove_if(gVolatileResources.begin(), gVolatileResources.end(),
                           [](__weak id &w) { return (id)w == nil; }),
            gVolatileResources.end());
    }
    gVolatileResources.push_back(obj);
}

@protocol XcmEvictable <NSObject>
- (uint64_t)xcmVolatileSinceNs;
- (uint64_t)xcmEvictIfVolatile:(uint64_t)minAgeNs now:(uint64_t)nowNs;
@end

static uint64_t xcmEvictVolatileResources(uint64_t bytesNeeded, uint64_t minAgeNs = 0) {
    std::vector<id<XcmEvictable>> candidates;
    {
        std::lock_guard<std::mutex> lk(gVolatileMu);
        for (size_t i = 0; i < gVolatileResources.size();) {
            id obj = gVolatileResources[i];
            if (!obj) {
                gVolatileResources[i] = gVolatileResources.back();
                gVolatileResources.pop_back();
                continue;
            }
            if ([obj conformsToProtocol:@protocol(XcmEvictable)]) {
                candidates.push_back((id<XcmEvictable>)obj);
            }
            i++;
        }
    }
    if (candidates.empty()) return 0;
    std::sort(candidates.begin(), candidates.end(),
              [](const id<XcmEvictable> &a, const id<XcmEvictable> &b) {
                  return [a xcmVolatileSinceNs] < [b xcmVolatileSinceNs];
              });
    uint64_t nowNs = minAgeNs ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
    uint64_t freed = 0;
    for (id<XcmEvictable> c : candidates) {
        freed += [c xcmEvictIfVolatile:minAgeNs now:nowNs];
        if (bytesNeeded && freed >= bytesNeeded) break;
    }
    if (freed) {
        std::lock_guard<std::mutex> lk(gVolatileMu);
        gVolatileResources.erase(
            std::remove_if(gVolatileResources.begin(), gVolatileResources.end(),
                           [](__weak id &w) { return (id)w == nil; }),
            gVolatileResources.end());
    }
    return freed;
}

static void xcmEnsureBudgetForBytes(id dev, uint64_t reqBytes) {
    if (!reqBytes) return;
    int64_t cur = gCurrentAllocatedBytes.load(std::memory_order_relaxed);
    if (cur <= 0) return;
    uint64_t budget = xcmDev_recommendedMaxWorkingSetSize(dev, nullptr);
    if (budget && (uint64_t)cur + reqBytes > budget) {
        uint64_t over = (uint64_t)cur + reqBytes - budget;
        // Never proactively evict hot render-target pools within 2s of becoming volatile.
        xcmEvictVolatileResources(over, 2000000000ULL);
    }
}

@interface XcmBuffer : XcmObject <XcmEvictable> {
@public
    Xm2vBuffer *_handle;
    id _device;
    MTLResourceOptions _options;
    uint64_t _length;
    MTLPurgeableState _purgeable;
    std::atomic<uint32_t> _inFlightCount;
    std::atomic<uint64_t> _volatileSinceNs;
    BOOL _countedAlloc;
    uint64_t _countedBytes;
    BOOL _evicted;
    BOOL _inVolatileList;
    void (^_fallbackDeallocator)(void *, NSUInteger);
    void *_fallbackPtr;
    NSUInteger _fallbackLen;
    BOOL _fallbackAliased;
    BOOL _fallbackReadOnly;
    BOOL _contentsAccessed;
}
- (instancetype)initWithHandle:(Xm2vBuffer *)h device:(id)dev options:(MTLResourceOptions)opts;
- (void)syncFromFallbackHostMemory;
- (Xm2vBuffer *)ensureHandle;
@end

@implementation XcmBuffer
- (instancetype)initWithHandle:(Xm2vBuffer *)h device:(id)dev options:(MTLResourceOptions)opts {
    if ((self = [super init])) {
        _handle = h;
        _device = dev;
        _options = opts;
        _length = xm2v_buffer_length(h);
        _purgeable = MTLPurgeableStateNonVolatile;
        if (_length) {
            _countedAlloc = YES;
            _countedBytes = _length;
            xcmAddAllocatedBytes(_length);
        }
    }
    return self;
}
- (void)dealloc {
    if (_fallbackAliased && _fallbackDeallocator && _fallbackPtr && _fallbackLen) {
        // Detach caller's VA from the GPU blob's physical pages BEFORE releasing _handle
        // (XnuDrm::doUnmap releases the Linux physical pages immediately on XNUDRM_UNMAP).
        // Aliasing is only enabled when `_fallbackDeallocator != nil`, so the Metal NoCopy
        // contract guarantees `_fallbackPtr` remains mapped and exclusively owned by this
        // buffer until `_fallbackDeallocator` is invoked below.
        mach_vm_address_t addr = (mach_vm_address_t)_fallbackPtr;
        if (xcmRangeIsFullyWritable(_fallbackPtr, _fallbackLen)) {
            mach_vm_allocate(mach_task_self(), &addr, (mach_vm_size_t)_fallbackLen,
                             VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE);
        }
        _fallbackAliased = NO;
    }
    if (_handle) { xm2v_buffer_release(_handle); _handle = nullptr; }
    if (_countedAlloc) { _countedAlloc = NO; xcmSubAllocatedBytes(_countedBytes); _countedBytes = 0; }
    if (_fallbackDeallocator) {
        void (^d)(void *, NSUInteger) = _fallbackDeallocator;
        _fallbackDeallocator = nil;
        d(_fallbackPtr, (NSUInteger)_length);
    }
}
- (void)syncFromFallbackHostMemory {
    // True physical-page alias & read-only buffers never need per-commit host copies.
    if (_fallbackAliased || _fallbackReadOnly || !_fallbackPtr || !_fallbackLen || _contentsAccessed) return;
    Xm2vBuffer *h = [self ensureHandle];
    if (!h) return;
    void *dst = xm2v_buffer_contents(h);
    if (dst && dst != _fallbackPtr) {
        memcpy(dst, _fallbackPtr, _fallbackLen);
        gNoCopyCommitSyncCopies.fetch_add(1, std::memory_order_relaxed);
        gNoCopyCommitSyncBytes.fetch_add((uint64_t)_fallbackLen, std::memory_order_relaxed);
        xcmMaybeLogNoCopyStats();
        if (self.storageMode == MTLStorageModeManaged) {
            xm2v_buffer_did_modify_range(h, 0, _fallbackLen);
        }
    }
}
- (Xm2vBuffer *)ensureHandle {
    if (__builtin_expect(_handle != nullptr, 1)) return _handle;
    @synchronized(self) {
        if (!_handle && _evicted && !_fallbackAliased && !_fallbackDeallocator && _length > 0) {
            if (Xm2vDevice *dev = xcmDeviceHandle()) {
                xcmEnsureBudgetForBytes(_device, _length);
                _handle = xm2v_buffer_new(dev, _length, _options, _fallbackPtr);
                if (!_handle && xcmEvictVolatileResources(_length) > 0) {
                    _handle = xm2v_buffer_new(dev, _length, _options, _fallbackPtr);
                }
                if (_handle) {
                    _evicted = NO;
                    if (!_countedAlloc) {
                        _countedAlloc = YES;
                        _countedBytes = _length;
                        xcmAddAllocatedBytes(_length);
                    }
                }
            }
        }
        return _handle;
    }
}
- (uint64_t)xcmVolatileSinceNs {
    return _volatileSinceNs.load(std::memory_order_acquire);
}
- (uint64_t)xcmEvictIfVolatile:(uint64_t)minAgeNs now:(uint64_t)nowNs {
    @synchronized(self) {
        if (_purgeable != MTLPurgeableStateVolatile || !_handle ||
            _fallbackAliased || _fallbackDeallocator ||
            _inFlightCount.load(std::memory_order_acquire) != 0) {
            return 0;
        }
        if (minAgeNs > 0) {
            uint64_t since = _volatileSinceNs.load(std::memory_order_relaxed);
            if (since == 0 || nowNs < since || (nowNs - since) < minAgeNs) {
                return 0;
            }
        }
        xm2v_buffer_release(_handle);
        _handle = nullptr;
        _evicted = YES;
        _purgeable = MTLPurgeableStateEmpty;
        _volatileSinceNs.store(0, std::memory_order_release);
        uint64_t freed = 0;
        if (_countedAlloc) {
            freed = _countedBytes;
            _countedAlloc = NO;
            xcmSubAllocatedBytes(freed);
            _countedBytes = 0;
        }
        return freed;
    }
}
- (id<MTLDevice>)device { return _device; }
- (void *)contents {
    if (_fallbackAliased) return _fallbackPtr;
    _contentsAccessed = YES;
    Xm2vBuffer *h = [self ensureHandle];
    return h ? xm2v_buffer_contents(h) : nullptr;
}
- (NSUInteger)length { return (NSUInteger)_length; }
- (uint64_t)gpuAddress {
    Xm2vBuffer *h = [self ensureHandle];
    return h ? xm2v_buffer_gpu_address(h) : 0;
}
- (void)didModifyRange:(NSRange)range {
    [self syncFromFallbackHostMemory];
    if (Xm2vBuffer *h = [self ensureHandle]) xm2v_buffer_did_modify_range(h, range.location, range.length);
}
- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)((_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift); }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)((_options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift); }
- (MTLHazardTrackingMode)hazardTrackingMode { return (MTLHazardTrackingMode)((_options & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift); }
- (NSUInteger)allocatedSize { return (NSUInteger)_length; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    BOOL needReg = NO;
    MTLPurgeableState prev;
    @synchronized(self) {
        prev = _purgeable;
        if (state == MTLPurgeableStateKeepCurrent || prev == MTLPurgeableStateEmpty) {
            return prev;
        }
        _purgeable = state;
        if (state == MTLPurgeableStateVolatile) {
            _volatileSinceNs.store(clock_gettime_nsec_np(CLOCK_UPTIME_RAW), std::memory_order_release);
        } else {
            _volatileSinceNs.store(0, std::memory_order_release);
        }
        if (state == MTLPurgeableStateEmpty) {
            if (_handle && !_fallbackAliased && !_fallbackDeallocator &&
                _inFlightCount.load(std::memory_order_acquire) == 0) {
                xm2v_buffer_release(_handle);
                _handle = nullptr;
                _evicted = YES;
                if (_countedAlloc) {
                    xcmSubAllocatedBytes(_countedBytes);
                    _countedAlloc = NO;
                    _countedBytes = 0;
                }
            }
        } else if (state == MTLPurgeableStateVolatile &&
                   !_fallbackAliased && !_fallbackDeallocator && !_inVolatileList) {
            _inVolatileList = YES;
            needReg = YES;
        }
    }
    if (needReg) xcmRegisterVolatileResource(self);
    return prev;
}
@end

/* ======================== Texture (with IOSurface bidirectional sync) ======================== */

static Xm2vDevice *xcmDeviceHandle();

@interface XcmTexture : XcmObject <XcmEvictable> {
@public
    Xm2vTexture *_handle;
    id _device;
    MTLTextureType _textureType;
    MTLPixelFormat _pixelFormat;
    NSUInteger _width, _height, _depth, _mipLevels, _sampleCount, _arrayLength;
    MTLTextureUsage _usage;
    MTLTextureSwizzleChannels _swizzle;
    MTLResourceOptions _options;
    MTLPurgeableState _purgeable;
    std::atomic<uint32_t> _inFlightCount;
    std::atomic<uint64_t> _volatileSinceNs;
    BOOL _countedAlloc;
    uint64_t _countedBytes;
    BOOL _evicted;
    BOOL _inVolatileList;
    BOOL _sharedIOSurface;
    IOSurfaceRef _iosurface;
    NSUInteger _iosurfacePlane;
    uint32_t _iosurfaceSeed;
    BOOL _iosurfaceSyncedIn;
    BOOL _iosurfaceIsYCbCrBacking;
    BOOL _isView;
    XcmTexture *_parentTex;
    BOOL _dmabufPresented;
    BOOL _displayFenced;
    BOOL _displayFenceFallback;
    uint64_t _displayFenceChecked;
    uint64_t _displayPendingStuckSinceNs;
    XcmBuffer *_buffer;
    NSUInteger _bufferOffset;
    NSUInteger _bufferBytesPerRow;
}
- (instancetype)initWithHandle:(Xm2vTexture *)h device:(id)dev descriptor:(MTLTextureDescriptor *)desc;
- (void)xcmMarkAllocatedBytes:(uint64_t)bytes;
- (Xm2vTexture *)ensureHandle;
- (void)syncFromIOSurfaceIfNeeded;
- (void)syncToIOSurface;
- (void)markDmaBufPresented;
- (BOOL)displayFenced;
- (void)displayWritePending;
- (void)displayWriteDone;
@end

// MTLTextureSwizzleChannels as xnu_m2v.h takes it: a byte each, red lowest
static uint32_t xcmSwizzleWord(MTLTextureSwizzleChannels c) {
    return (uint32_t)c.red | (uint32_t)c.green << 8 | (uint32_t)c.blue << 16 | (uint32_t)c.alpha << 24;
}

static bool xcmIsDirectDisplaySurface(uint32_t sid);

@implementation XcmTexture
- (instancetype)initWithHandle:(Xm2vTexture *)h device:(id)dev descriptor:(MTLTextureDescriptor *)desc {
    if ((self = [super init])) {
        _handle = h;
        _device = dev;
        _textureType = desc.textureType;
        _pixelFormat = desc.pixelFormat;
        _width = desc.width;
        _height = desc.height;
        _depth = desc.depth;
        _mipLevels = desc.mipmapLevelCount;
        _sampleCount = desc.sampleCount;
        _arrayLength = desc.arrayLength;
        _usage = desc.usage;
        _swizzle = desc.swizzle;
        _options = desc.resourceOptions;
        _purgeable = MTLPurgeableStateNonVolatile;
    }
    return self;
}
- (void)xcmMarkAllocatedBytes:(uint64_t)bytes {
    if (!bytes) return;
    @synchronized(self) {
        if (!_countedAlloc) {
            _countedAlloc = YES;
            _countedBytes = bytes;
            xcmAddAllocatedBytes(bytes);
        }
    }
}
- (void)dealloc {
    if (_dmabufPresented && !_isView && _iosurface) {
        uint32_t sid = IOSurfaceGetID(_iosurface);
        if (sid && !xcmIsDirectDisplaySurface(sid)) {
            if (Xm2vDevice *dev = xcmDeviceHandle()) {
                xm2v_dmabuf_release_surface(dev, sid);
            }
        }
        _dmabufPresented = NO;
    }
    if (_parentTex) {
        _parentTex->_inFlightCount.fetch_sub(1, std::memory_order_acq_rel);
        _parentTex = nil;
    }
    if (_handle) { xm2v_texture_release(_handle); _handle = nullptr; }
    if (_countedAlloc) { _countedAlloc = NO; xcmSubAllocatedBytes(_countedBytes); _countedBytes = 0; }
    if (_iosurface) { CFRelease(_iosurface); _iosurface = nullptr; }
}
static std::mutex gIOSurfaceWriterLock;
static std::unordered_map<uint32_t, __weak id> gIOSurfaceLastWriter;
static std::unordered_map<uint32_t, __weak id> gIOSurfaceLastWrittenTexture;
// A surface's writers before its last one that may not have written their pixels back yet: a frame that is not waited
// for (-waitUntilScheduled) is still in flight when the next writer of its surface registers.
static std::unordered_map<uint32_t, std::vector<__weak id>> gIOSurfaceEarlierWriters;
// One copy between a surface's memory and a texture at a time (-syncToIOSurface, -syncFromIOSurfaceIfNeeded).
static std::mutex gIOSurfaceCopyLock;

static void xcmRecordIOSurfaceWriter(IOSurfaceRef surf, id cmdBuf, id texture) {
    if (!surf || !cmdBuf) return;
    uint32_t sid = IOSurfaceGetID(surf);
    if (!sid) return;
    std::lock_guard<std::mutex> lk(gIOSurfaceWriterLock);
    if (gIOSurfaceLastWriter.size() > 256) {
        for (auto it = gIOSurfaceLastWriter.begin(); it != gIOSurfaceLastWriter.end(); ) {
            id w = it->second;
            if (!w) it = gIOSurfaceLastWriter.erase(it);
            else ++it;
        }
        for (auto it = gIOSurfaceLastWrittenTexture.begin(); it != gIOSurfaceLastWrittenTexture.end(); ) {
            id t = it->second;
            if (!t) it = gIOSurfaceLastWrittenTexture.erase(it);
            else ++it;
        }
    }
    id previous = gIOSurfaceLastWriter[sid];
    if (previous && previous != cmdBuf) {
        auto &earlier = gIOSurfaceEarlierWriters[sid];
        for (auto it = earlier.begin(); it != earlier.end(); ) {
            id w = *it;
            if (!w) it = earlier.erase(it);
            else ++it;
        }
        if (earlier.size() >= 4) earlier.erase(earlier.begin());
        earlier.push_back(previous);
    }
    gIOSurfaceLastWriter[sid] = cmdBuf;
    gIOSurfaceLastWrittenTexture[sid] = texture;
}

// The command buffer that last drew into `surf` through `texture`, nil when the surface's last writer drew through another
// texture (or none did).
static id xcmIOSurfaceWriterThrough(IOSurfaceRef surf, id texture) {
    uint32_t sid = surf ? IOSurfaceGetID(surf) : 0;
    if (!sid) return nil;
    std::lock_guard<std::mutex> lk(gIOSurfaceWriterLock);
    auto t = gIOSurfaceLastWrittenTexture.find(sid);
    if (t == gIOSurfaceLastWrittenTexture.end()) return nil;
    id last = t->second;
    if (last != texture) return nil;
    auto w = gIOSurfaceLastWriter.find(sid);
    return w == gIOSurfaceLastWriter.end() ? nil : (id)w->second;
}

static BOOL xcmCommandBufferFlushedIOSurfaces(id cmdBuf);

static void xcmFlushIOSurfaceWriter(IOSurfaceRef surf) {
    if (!surf) return;
    uint32_t sid = IOSurfaceGetID(surf);
    if (!sid) return;
    NSMutableArray *writers = [NSMutableArray array];   // the earlier ones first
    {
        std::lock_guard<std::mutex> lk(gIOSurfaceWriterLock);
        auto e = gIOSurfaceEarlierWriters.find(sid);
        if (e != gIOSurfaceEarlierWriters.end()) {
            for (auto &weak : e->second) {
                id w = weak;
                if (w) [writers addObject:w];
            }
        }
        auto it = gIOSurfaceLastWriter.find(sid);
        if (it != gIOSurfaceLastWriter.end()) {
            id w = it->second;
            if (w) [writers addObject:w];
        }
    }
    for (id writer in writers) {
        if ([writer respondsToSelector:@selector(waitUntilCompleted)] &&
            [(id<MTLCommandBuffer>)writer status] >= MTLCommandBufferStatusCommitted) {
            [(id<MTLCommandBuffer>)writer waitUntilCompleted];
        }
    }
    if (writers.count > 1) {
        std::lock_guard<std::mutex> lk(gIOSurfaceWriterLock);
        auto e = gIOSurfaceEarlierWriters.find(sid);
        if (e != gIOSurfaceEarlierWriters.end()) {
            auto &earlier = e->second;
            for (auto it = earlier.begin(); it != earlier.end(); ) {
                id w = *it;
                if (!w || xcmCommandBufferFlushedIOSurfaces(w)) it = earlier.erase(it);
                else ++it;
            }
            if (earlier.empty()) gIOSurfaceEarlierWriters.erase(e);
        }
    }
}

static NSUInteger xcmPixelFormatBpp(MTLPixelFormat fmt) {
    switch (fmt) {
        case MTLPixelFormatA8Unorm: case MTLPixelFormatR8Unorm: case MTLPixelFormatR8Snorm:
        case MTLPixelFormatR8Uint: case MTLPixelFormatR8Sint: case MTLPixelFormatStencil8:
            return 1;
        case MTLPixelFormatR16Unorm: case MTLPixelFormatR16Snorm: case MTLPixelFormatR16Uint:
        case MTLPixelFormatR16Sint: case MTLPixelFormatR16Float: case MTLPixelFormatRG8Unorm:
        case MTLPixelFormatRG8Snorm: case MTLPixelFormatRG8Uint: case MTLPixelFormatRG8Sint:
        case MTLPixelFormatDepth16Unorm:
        case MTLPixelFormatGBGR422: case MTLPixelFormatBGRG422:
            return 2;
        case MTLPixelFormatRGBA16Unorm: case MTLPixelFormatRGBA16Snorm: case MTLPixelFormatRGBA16Uint:
        case MTLPixelFormatRGBA16Sint: case MTLPixelFormatRGBA16Float:
        case MTLPixelFormatRG32Uint: case MTLPixelFormatRG32Sint: case MTLPixelFormatRG32Float:
        case MTLPixelFormatDepth32Float_Stencil8:
        case MTLPixelFormatBGRA10_XR: case MTLPixelFormatBGRA10_XR_sRGB:
            return 8;
        case MTLPixelFormatRGBA32Uint: case MTLPixelFormatRGBA32Sint: case MTLPixelFormatRGBA32Float:
            return 16;
        default:
            return 4;
    }
}

// Resolve linear base pointer and bytes-per-row for an IOSurface plane (while locked),
// treating '&'-prefixed lossless-compressed formats (&BGA, &b3a, &RhA, &R10, etc.) as linear
// uncompressed rows and computing 64-byte aligned planes for 2-plane b3a8/&b3a when bpr==0.
static bool xcmIOSurfacePlaneLayout(IOSurfaceRef surf, NSUInteger plane, NSUInteger width, NSUInteger height,
                                    MTLPixelFormat fmt, void **outBase, size_t *outBpr) {
    if (!surf || !width || !height) return false;
    void *rootBase = IOSurfaceGetBaseAddress(surf);
    size_t allocSz = IOSurfaceGetAllocSize(surf);
    size_t planeCount = IOSurfaceGetPlaneCount(surf);
    bool usePlane = (planeCount > 0 && plane < planeCount);
    void *base = usePlane ? IOSurfaceGetBaseAddressOfPlane(surf, plane) : rootBase;
    size_t bpr = usePlane ? IOSurfaceGetBytesPerRowOfPlane(surf, plane) : IOSurfaceGetBytesPerRow(surf);

    if (bpr == 0) {
        uint32_t pf = IOSurfaceGetPixelFormat(surf);
        // 2-plane RGB10A8_2P_XR10 ('b3a8' or compressed '&b3a') reporting 0 plane row bytes.
        if ((pf == 0x62336138u || pf == 0x26623361u) && plane < 2 && rootBase) {
            size_t sw = IOSurfaceGetWidth(surf), sh = IOSurfaceGetHeight(surf);
            size_t row0 = (sw * 4 + 63) & ~(size_t)63;
            size_t row1 = (sw + 63) & ~(size_t)63;
            if (sw && sh && row0 * sh + row1 * sh <= allocSz) {
                base = (uint8_t *)rootBase + (plane == 0 ? 0 : row0 * sh);
                bpr = (plane == 0) ? row0 : row1;
            }
        }
        if (bpr == 0) {
            if (!base) base = rootBase;
            bpr = IOSurfaceGetBytesPerRow(surf);
        }
        if (bpr == 0) {
            bpr = ((size_t)width * xcmPixelFormatBpp(fmt) + 63) & ~(size_t)63;
        }
    }
    if (!base || bpr == 0) return false;
    if (rootBase && allocSz > 0) {
        uintptr_t r = (uintptr_t)rootBase, b = (uintptr_t)base;
        if (b < r || (b - r) + bpr * (size_t)height > allocSz) {
            // Clamp to unaligned width*bpp if padded bpr slightly exceeds allocSz on last row.
            size_t minBpr = (size_t)width * xcmPixelFormatBpp(fmt);
            if (b < r || (b - r) + minBpr * (size_t)height > allocSz) return false;
        }
    }
    *outBase = base;
    *outBpr = bpr;
    return true;
}

static std::mutex gDmaBufSeedLock;
static std::unordered_map<uint32_t, uint32_t> gDmaBufSurfaceSeed;

- (Xm2vTexture *)ensureHandle {
    if (__builtin_expect(_handle != nullptr, 1)) return _handle;
    @synchronized(self) {
        if (!_handle && _evicted && !_isView && !_buffer && !_iosurface) {
            if (Xm2vDevice *dev = xcmDeviceHandle()) {
                Xm2vTextureDesc td = {};
                td.texture_type = (uint64_t)_textureType;
                td.pixel_format = (uint64_t)_pixelFormat;
                td.width = _width;
                td.height = _height;
                td.depth = _depth;
                td.mipmap_level_count = _mipLevels;
                td.sample_count = _sampleCount;
                td.array_length = _arrayLength;
                td.resource_options = (uint64_t)_options;
                td.usage = (uint64_t)_usage;
                td.swizzle = xcmSwizzleWord(_swizzle);
                uint64_t est = (uint64_t)[self allocatedSize];
                xcmEnsureBudgetForBytes(_device, est);
                _handle = xm2v_texture_new(dev, &td);
                if (!_handle && xcmEvictVolatileResources(est) > 0) {
                    _handle = xm2v_texture_new(dev, &td);
                }
                if (_handle) {
                    _evicted = NO;
                    _iosurfaceSyncedIn = NO;
                    if (!_countedAlloc && est) {
                        _countedAlloc = YES;
                        _countedBytes = est;
                        xcmAddAllocatedBytes(est);
                    }
                }
            }
        }
        return _handle;
    }
}
- (uint64_t)xcmVolatileSinceNs {
    return _volatileSinceNs.load(std::memory_order_acquire);
}
- (uint64_t)xcmEvictIfVolatile:(uint64_t)minAgeNs now:(uint64_t)nowNs {
    @synchronized(self) {
        if (_purgeable != MTLPurgeableStateVolatile || !_handle ||
            _iosurface || _isView || _buffer ||
            _inFlightCount.load(std::memory_order_acquire) != 0) {
            return 0;
        }
        if (minAgeNs > 0) {
            uint64_t since = _volatileSinceNs.load(std::memory_order_relaxed);
            if (since == 0 || nowNs < since || (nowNs - since) < minAgeNs) {
                return 0;
            }
        }
        xm2v_texture_release(_handle);
        _handle = nullptr;
        _evicted = YES;
        _purgeable = MTLPurgeableStateEmpty;
        _volatileSinceNs.store(0, std::memory_order_release);
        uint64_t freed = 0;
        if (_countedAlloc) {
            freed = _countedBytes;
            _countedAlloc = NO;
            xcmSubAllocatedBytes(freed);
            _countedBytes = 0;
        }
        return freed;
    }
}
- (void)syncFromIOSurfaceIfNeeded {
    Xm2vTexture *h = [self ensureHandle];
    if (!_iosurface || !h) return;
    // The surface's last writer drew through this texture and has not written the pixels back yet: the texture is ahead of
    // the surface, there is nothing to take from it and no reason to wait for the GPU.
    id writer = xcmIOSurfaceWriterThrough(_iosurface, self);
    if (writer && !xcmCommandBufferFlushedIOSurfaces(writer)) return;
    xcmFlushIOSurfaceWriter(_iosurface);
    @synchronized(self) {
        h = [self ensureHandle];
        if (!_iosurface || !h) return;
        uint32_t seed = IOSurfaceGetSeed(_iosurface);
        if (_iosurfaceSyncedIn && seed == _iosurfaceSeed) return;
        uint32_t sid = IOSurfaceGetID(_iosurface);
        if (sid) {
            std::lock_guard<std::mutex> lk(gDmaBufSeedLock);
            auto it = gDmaBufSurfaceSeed.find(sid);
            if (it != gDmaBufSurfaceSeed.end()) {
                if (it->second == seed) {
                    // Presented via DMA-BUF with no intervening CPU write: guest CPU memory is stale, keep GPU contents.
                    _iosurfaceSeed = seed;
                    _iosurfaceSyncedIn = YES;
                    return;
                }
                gDmaBufSurfaceSeed.erase(it);
            }
        }
        if (_sharedIOSurface && sid && !_iosurfaceIsYCbCrBacking) {
            if (Xm2vDevice *dev = xcmDeviceHandle()) {
                uint64_t q = xm2v_iosurface_query(dev, sid, (uint32_t)_iosurfacePlane);
                if ((q & 3ULL) == 3ULL && (uint32_t)(q >> 32) == seed) {
                    // Shared VkImage already contains live GPU output for this seed; skip CPU upload.
                    _iosurfaceSeed = seed;
                    _iosurfaceSyncedIn = YES;
                    return;
                }
            }
        }
        if (IOSurfaceLock(_iosurface, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess) {
            if (_iosurfaceIsYCbCrBacking && _buffer) {
                Xm2vBuffer *bh = [_buffer ensureHandle];
                if (bh) {
                    void *src = IOSurfaceGetBaseAddress(_iosurface);
                    size_t allocSz = IOSurfaceGetAllocSize(_iosurface);
                    void *dst = xm2v_buffer_contents(bh);
                    size_t copySz = allocSz < (size_t)_buffer->_length ? allocSz : (size_t)_buffer->_length;
                    if (src && dst && copySz > 0) memcpy(dst, src, copySz);
                }
            } else {
                void *base = nullptr;
                size_t bpr = 0;
                if (xcmIOSurfacePlaneLayout(_iosurface, _iosurfacePlane, _width, _height, _pixelFormat, &base, &bpr)) {
                    std::lock_guard<std::mutex> copy(gIOSurfaceCopyLock);
                    xm2v_texture_replace_region(h, 0, 0, 0, _width, _height, 1, 0, 0, base, bpr, 0);
                }
            }
            IOSurfaceUnlock(_iosurface, kIOSurfaceLockReadOnly, nullptr);
            _iosurfaceSeed = seed;
            _iosurfaceSyncedIn = YES;
            if (_sharedIOSurface && sid && !_iosurfaceIsYCbCrBacking) {
                if (Xm2vDevice *dev = xcmDeviceHandle()) {
                    xm2v_iosurface_mark_gpu_seed(dev, sid, (uint32_t)_iosurfacePlane, seed, false);
                }
            }
        }
    }
}
static bool xcmIsCompositorProcess(void) {
    static int sIsCompositor = -1;
    int cached = __atomic_load_n(&sIsCompositor, __ATOMIC_ACQUIRE);
    if (cached >= 0) return cached != 0;
    const char *prog = getprogname();
    bool isComp = (getuid() == 88) || (prog && strcmp(prog, "WindowServer") == 0);
    __atomic_store_n(&sIsCompositor, isComp ? 1 : 0, __ATOMIC_RELEASE);
    return isComp;
}
static std::mutex gDirectDisplayLock;
static io_service_t gDirectDisplaySvc = IO_OBJECT_NULL;
static bool gDirectDisplayEnabled = false;
static uint64_t gDirectDisplayLastPollNs = 0;
static uint32_t gDirectDisplaySurfs[32] = {};
static uint32_t gDirectDisplaySurfCount = 0;

static bool xcmDirectDisplayHasSurfaceLocked(uint32_t sid) {
    for (uint32_t i = 0; i < gDirectDisplaySurfCount; i++) {
        if (gDirectDisplaySurfs[i] == sid) return true;
    }
    return false;
}

static void xcmRefreshDirectDisplayLocked(uint64_t nowNs) {
    gDirectDisplayLastPollNs = nowNs;
    if (!gDirectDisplaySvc) {
        gDirectDisplaySvc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("XnuDisplayNub"));
    }
    if (!gDirectDisplaySvc) {
        gDirectDisplayEnabled = false;
        gDirectDisplaySurfCount = 0;
        return;
    }
    CFTypeRef dirProp = IORegistryEntryCreateCFProperty(gDirectDisplaySvc, CFSTR("XnuDisplayDirect"), kCFAllocatorDefault, 0);
    if (!dirProp) {
        IOObjectRelease(gDirectDisplaySvc);
        gDirectDisplaySvc = IO_OBJECT_NULL;
        gDirectDisplayEnabled = false;
        gDirectDisplaySurfCount = 0;
        return;
    }
    bool enabled = (CFGetTypeID(dirProp) == CFBooleanGetTypeID() &&
                    CFBooleanGetValue((CFBooleanRef)dirProp));
    CFRelease(dirProp);
    gDirectDisplayEnabled = enabled;
    gDirectDisplaySurfCount = 0;
    CFTypeRef surfsProp = IORegistryEntryCreateCFProperty(gDirectDisplaySvc, CFSTR("XnuDisplaySurfaces"), kCFAllocatorDefault, 0);
    if (surfsProp && CFGetTypeID(surfsProp) == CFDataGetTypeID()) {
        CFIndex len = CFDataGetLength((CFDataRef)surfsProp);
        uint32_t n = (uint32_t)(len / (CFIndex)sizeof(uint32_t));
        if (n > 32) n = 32;
        if (n > 0) {
            memcpy(gDirectDisplaySurfs, CFDataGetBytePtr((CFDataRef)surfsProp), n * sizeof(uint32_t));
            gDirectDisplaySurfCount = n;
        }
    }
    if (surfsProp) CFRelease(surfsProp);
}

static bool xcmIsDisplaySurface(uint32_t sid) {
    if (!sid) return false;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    std::lock_guard<std::mutex> lk(gDirectDisplayLock);
    bool hit = xcmDirectDisplayHasSurfaceLocked(sid);
    uint64_t interval = 250000000ull;
    if (gDirectDisplayLastPollNs == 0 || (now - gDirectDisplayLastPollNs) >= interval) {
        xcmRefreshDirectDisplayLocked(now);
        hit = xcmDirectDisplayHasSurfaceLocked(sid);
    }
    return hit;
}

static bool xcmIsDirectDisplayActive(void) {
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    std::lock_guard<std::mutex> lk(gDirectDisplayLock);
    uint64_t interval = 250000000ull;
    if (gDirectDisplayLastPollNs == 0 || (now - gDirectDisplayLastPollNs) >= interval) {
        xcmRefreshDirectDisplayLocked(now);
    }
    return gDirectDisplayEnabled;
}

static bool xcmIsDirectDisplaySurface(uint32_t sid) {
    if (!sid) return false;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    std::lock_guard<std::mutex> lk(gDirectDisplayLock);
    bool hit = gDirectDisplayEnabled && xcmDirectDisplayHasSurfaceLocked(sid);
    uint64_t interval = hit ? 250000000ull : 16000000ull;
    if (gDirectDisplayLastPollNs == 0 || (now - gDirectDisplayLastPollNs) >= interval) {
        xcmRefreshDirectDisplayLocked(now);
        hit = gDirectDisplayEnabled && xcmDirectDisplayHasSurfaceLocked(sid);
    }
    return hit;
}

static std::atomic<uint64_t> gDirectWriteSeq{0};

static uint64_t xcmNextDirectWriteSeq(void) {
    return gDirectWriteSeq.fetch_add(1, std::memory_order_relaxed) + 1;
}

static bool xcmIsDirectDisplayTexture(XcmTexture *tex, uint32_t *outSid) {
    if (!tex || !tex->_iosurface || tex->_iosurfacePlane != 0 || tex->_iosurfaceIsYCbCrBacking)
        return false;
    if (tex->_pixelFormat != MTLPixelFormatBGRA8Unorm &&
        tex->_pixelFormat != MTLPixelFormatBGRA8Unorm_sRGB &&
        tex->_pixelFormat != MTLPixelFormatRGBA8Unorm &&
        tex->_pixelFormat != MTLPixelFormatRGBA8Unorm_sRGB)
        return false;
    uint32_t sid = IOSurfaceGetID(tex->_iosurface);
    if (!sid || !xcmIsDirectDisplaySurface(sid)) return false;
    if (outSid) *outSid = sid;
    return true;
}

static void xcmSetSurfaceWriteSeq(IOSurfaceRef surf, uint64_t seq) {
    if (!surf) return;
    int64_t v = (int64_t)seq;
    CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &v);
    if (num) {
        IOSurfaceSetValue(surf, CFSTR("XnuWriteSeq"), num);
        CFRelease(num);
    }
}

- (void)markDmaBufPresented {
    @synchronized(self) {
        if (!_iosurface) return;
        uint32_t sid = IOSurfaceGetID(_iosurface);
        uint32_t curSeed = IOSurfaceGetSeed(_iosurface);
        {
            std::lock_guard<std::mutex> lk(gDmaBufSeedLock);
            gDmaBufSurfaceSeed[sid] = curSeed;
        }
        _dmabufPresented = YES;
        _iosurfaceSeed = curSeed;
        _iosurfaceSyncedIn = YES;
        if (_sharedIOSurface) {
            if (Xm2vDevice *dev = xcmDeviceHandle()) {
                xm2v_iosurface_mark_gpu_seed(dev, sid, (uint32_t)_iosurfacePlane, curSeed, false);
            }
        }
    }
}
- (void)syncToIOSurface {
    @synchronized(self) {
        Xm2vTexture *h = [self ensureHandle];
        if (!_iosurface || !h) return;
        uint32_t sid = IOSurfaceGetID(_iosurface);
        if (xcmIsDirectDisplayTexture(self, &sid)) {
            if (Xm2vDevice *dev = xcmDeviceHandle()) {
                uint64_t wseq = xcmNextDirectWriteSeq();
                xm2v_present_mark(nullptr, dev, h, sid, wseq,
                                  (uint32_t)_width, (uint32_t)_height,
                                  (uint64_t)_pixelFormat);
                xcmSetSurfaceWriteSeq(_iosurface, wseq);
                [self markDmaBufPresented];
                return;
            }
            _dmabufPresented = NO;
        }
        if (sid) {
            std::lock_guard<std::mutex> lk(gDmaBufSeedLock);
            gDmaBufSurfaceSeed.erase(sid);
        }
        if (IOSurfaceLock(_iosurface, 0, nullptr) == kIOReturnSuccess) {
            void *base = nullptr;
            size_t bpr = 0;
            if (xcmIOSurfacePlaneLayout(_iosurface, _iosurfacePlane, _width, _height, _pixelFormat, &base, &bpr)) {
                bool ok;
                {
                    std::lock_guard<std::mutex> copy(gIOSurfaceCopyLock);
                    ok = xm2v_texture_get_bytes(h, base, bpr, 0, 0, 0, 0, _width, _height, 1, 0, 0);
                }
                if (!ok) {
                    static int sSyncFailLogs = 0;
                    if (sSyncFailLogs < 10) {
                        sSyncFailLogs++;
                        os_log_error(OS_LOG_DEFAULT,
                                     "XnuCpuMetal: syncToIOSurface failed (sid=0x%x surfFmt=0x%x fmt=%lu %lux%lu bpr=%zu): %{public}s",
                                     IOSurfaceGetID(_iosurface), IOSurfaceGetPixelFormat(_iosurface),
                                     (unsigned long)_pixelFormat, (unsigned long)_width, (unsigned long)_height,
                                     bpr, xm2v_last_error() ?: "?");
                    }
                }
                if (xcmTraceOn() || !ok) {
                    const uint8_t *p = (const uint8_t *)base;
                    size_t nz = 0;
                    for (size_t i = 0; i < bpr * _height; i++) if (p[i]) nz++;
                    fprintf(stderr, "XCM syncToIOSurface(%p surf=%p fmt=%lu %lux%lu bpr=%zu) ok=%d nz=%zu/%zu err=%s\n",
                            (__bridge void *)self, _iosurface, (unsigned long)_pixelFormat,
                            (unsigned long)_width, (unsigned long)_height, bpr, ok, nz, bpr * _height,
                            ok ? "ok" : xm2v_last_error());
                }
            }
            IOSurfaceUnlock(_iosurface, 0, nullptr);
            _iosurfaceSeed = IOSurfaceGetSeed(_iosurface);
            _iosurfaceSyncedIn = YES;
            if (_sharedIOSurface && sid && !_iosurfaceIsYCbCrBacking) {
                if (Xm2vDevice *dev = xcmDeviceHandle()) {
                    xm2v_iosurface_mark_gpu_seed(dev, sid, (uint32_t)_iosurfacePlane, _iosurfaceSeed, false);
                }
            }
        }
    }
}
// The count is the surface's, not this object's: two textures of one surface can each have a frame in flight, and the
// surface is pending until the last of them is written back.
static std::mutex gDisplayPendingLock;
static std::unordered_map<uint32_t, int> gDisplayPending;   // by surface id; absent: none
// XnuFramebuffer / XnuDisplay shows a framebuffer it is swapped only once the frame's pixels are in the surface,
// and says so on the surfaces it has been swapped ("XnuDisplayFence"): the frame that draws one need not be waited
// for. Enabled for both DRM direct-scanout and viewer modes, falling back if XnuDisplayPending stays stuck.
- (BOOL)displayFenced {
    if (!_iosurface || _displayFenceFallback) return NO;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    // To compare: while the file /var/tmp/xnu-cpu-metal-wait-frames exists, every frame is waited for as before.
    static std::atomic<uint64_t> sFileChecked{0};
    static std::atomic<bool> sWaitFrames{false};
    if (now - sFileChecked.load(std::memory_order_relaxed) > 250000000ull) {
        sFileChecked.store(now, std::memory_order_relaxed);
        sWaitFrames.store(access("/var/tmp/xnu-cpu-metal-wait-frames", F_OK) == 0, std::memory_order_relaxed);
    }
    if (sWaitFrames.load(std::memory_order_relaxed)) return NO;
    if (_displayFenced) {
        uint32_t sid = IOSurfaceGetID(_iosurface);
        bool localPending = false;
        if (sid) {
            std::lock_guard<std::mutex> lk(gDisplayPendingLock);
            auto it = gDisplayPending.find(sid);
            localPending = (it != gDisplayPending.end() && it->second > 0);
        }
        if (!localPending && now - _displayFenceChecked >= 34000000ull) {
            _displayFenceChecked = now;
            CFTypeRef pend = IOSurfaceCopyValue(_iosurface, CFSTR("XnuDisplayPending"));
            bool stillPending = (pend == kCFBooleanTrue);
            if (pend) CFRelease(pend);
            if (stillPending) {
                if (!_displayPendingStuckSinceNs) {
                    _displayPendingStuckSinceNs = now;
                } else if (now - _displayPendingStuckSinceNs >= 34000000ull) {
                    _displayFenceFallback = YES;
                    _displayFenced = NO;
                    return NO;
                }
            } else {
                _displayPendingStuckSinceNs = 0;
            }
        } else if (localPending) {
            _displayPendingStuckSinceNs = 0;
        }
        return YES;
    }
    if (_displayFenceChecked && now - _displayFenceChecked < 250000000ull) return NO;
    _displayFenceChecked = now;
    CFTypeRef value = IOSurfaceCopyValue(_iosurface, CFSTR("XnuDisplayFence"));
    if (value) {
        _displayFenced = (value == kCFBooleanTrue);
        CFRelease(value);
    }
    return _displayFenced;
}
- (void)displayWritePending {
    if (!_iosurface) return;
    std::lock_guard<std::mutex> lk(gDisplayPendingLock);
    if (gDisplayPending[IOSurfaceGetID(_iosurface)]++ == 0) IOSurfaceSetValue(_iosurface, CFSTR("XnuDisplayPending"), kCFBooleanTrue);
}
- (void)displayWriteDone {
    if (!_iosurface) return;
    std::lock_guard<std::mutex> lk(gDisplayPendingLock);
    auto it = gDisplayPending.find(IOSurfaceGetID(_iosurface));
    if (it == gDisplayPending.end()) return;
    if (--it->second > 0) return;
    gDisplayPending.erase(it);
    IOSurfaceSetValue(_iosurface, CFSTR("XnuDisplayPending"), kCFBooleanFalse);
}
- (id<MTLDevice>)device { return _device; }
- (MTLTextureType)textureType { return _textureType; }
- (MTLPixelFormat)pixelFormat { return _pixelFormat; }
- (NSUInteger)width { return _width; }
- (NSUInteger)height { return _height; }
- (NSUInteger)depth { return _depth; }
- (NSUInteger)mipmapLevelCount { return _mipLevels; }
- (NSUInteger)sampleCount { return _sampleCount; }
- (NSUInteger)arrayLength { return _arrayLength; }
- (MTLTextureUsage)usage { return _usage; }
- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)((_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift); }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)((_options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift); }
- (MTLHazardTrackingMode)hazardTrackingMode { return (MTLHazardTrackingMode)((_options & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift); }
- (BOOL)isFramebufferOnly { return NO; }
- (BOOL)allowGPUOptimizedContents { return YES; }
- (BOOL)isDrawable { return NO; }
- (NSUInteger)protectionOptions { return 0; }
- (NSUInteger)allocatedSize {
    NSUInteger bpp = xcmPixelFormatBpp(_pixelFormat);
    NSUInteger sz = MAX(1ul, _width) * MAX(1ul, _height) * MAX(1ul, _depth) * MAX(1ul, _arrayLength) * MAX(1ul, _sampleCount) * bpp;
    return (sz + 255ul) & ~255ul;
}
- (id<MTLTexture>)parentTexture { return (id<MTLTexture>)_parentTex; }
- (id<MTLBuffer>)buffer { return (id<MTLBuffer>)_buffer; }
- (NSUInteger)bufferOffset { return _bufferOffset; }
- (NSUInteger)bufferBytesPerRow { return _bufferBytesPerRow; }
- (IOSurfaceRef)iosurface { return _iosurface; }
- (NSUInteger)iosurfacePlane { return _iosurfacePlane; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    BOOL needReg = NO;
    MTLPurgeableState prev;
    @synchronized(self) {
        prev = _purgeable;
        if (state == MTLPurgeableStateKeepCurrent || prev == MTLPurgeableStateEmpty) {
            return prev;
        }
        _purgeable = state;
        bool standalone = (!_iosurface && !_isView && !_buffer);
        if (state == MTLPurgeableStateVolatile && standalone) {
            _volatileSinceNs.store(clock_gettime_nsec_np(CLOCK_UPTIME_RAW), std::memory_order_release);
        } else {
            _volatileSinceNs.store(0, std::memory_order_release);
        }
        if (state == MTLPurgeableStateEmpty && standalone && _handle &&
            _inFlightCount.load(std::memory_order_acquire) == 0) {
            xm2v_texture_release(_handle);
            _handle = nullptr;
            _evicted = YES;
            if (_countedAlloc) {
                xcmSubAllocatedBytes(_countedBytes);
                _countedAlloc = NO;
                _countedBytes = 0;
            }
        } else if (state == MTLPurgeableStateVolatile && standalone && !_inVolatileList) {
            _inVolatileList = YES;
            needReg = YES;
        }
    }
    if (needReg) xcmRegisterVolatileResource(self);
    return prev;
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
            withBytes:(const void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage {
    Xm2vTexture *h = [self ensureHandle];
    if (!h) return;
    if (_iosurface && !_iosurfaceIsYCbCrBacking && level == 0 && slice == 0 && region.size.depth <= 1) {
        [self syncFromIOSurfaceIfNeeded];
        xm2v_texture_replace_region(h,
            region.origin.x, region.origin.y, region.origin.z,
            region.size.width, region.size.height, region.size.depth,
            level, slice, pixelBytes, bytesPerRow, bytesPerImage);
        if (region.size.width > 0 && region.size.height > 0 && pixelBytes &&
            IOSurfaceLock(_iosurface, 0, nullptr) == kIOReturnSuccess) {
            void *base = nullptr;
            size_t surfBpr = 0;
            if (xcmIOSurfacePlaneLayout(_iosurface, _iosurfacePlane, _width, _height, _pixelFormat, &base, &surfBpr)) {
                NSUInteger bpp = xcmPixelFormatBpp(_pixelFormat);
                NSUInteger rowBytes = region.size.width * bpp;
                NSUInteger srcBpr = bytesPerRow ? bytesPerRow : rowBytes;
                if (region.origin.x + region.size.width <= _width &&
                    region.origin.y + region.size.height <= _height &&
                    rowBytes <= surfBpr && rowBytes <= srcBpr) {
                    const uint8_t *src = (const uint8_t *)pixelBytes;
                    uint8_t *dst = (uint8_t *)base + region.origin.y * surfBpr + region.origin.x * bpp;
                    for (NSUInteger r = 0; r < region.size.height; r++) {
                        memcpy(dst + r * surfBpr, src + r * srcBpr, rowBytes);
                    }
                }
            }
            IOSurfaceUnlock(_iosurface, 0, nullptr);
            uint32_t newSeed = IOSurfaceGetSeed(_iosurface);
            _iosurfaceSeed = newSeed;
            _iosurfaceSyncedIn = YES;
            uint32_t sid = IOSurfaceGetID(_iosurface);
            if (_sharedIOSurface && sid) {
                if (Xm2vDevice *dev = xcmDeviceHandle()) {
                    xm2v_iosurface_mark_gpu_seed(dev, sid, (uint32_t)_iosurfacePlane, newSeed, false);
                }
            }
        }
        return;
    }
    if (_iosurface && level == 0 && slice == 0) [self syncFromIOSurfaceIfNeeded];
    xm2v_texture_replace_region(h,
        region.origin.x, region.origin.y, region.origin.z,
        region.size.width, region.size.height, region.size.depth,
        level, slice, pixelBytes, bytesPerRow, bytesPerImage);
    if (_iosurface && level == 0 && slice == 0) [self syncToIOSurface];
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level
            withBytes:(const void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow {
    [self replaceRegion:region mipmapLevel:level slice:0 withBytes:pixelBytes bytesPerRow:bytesPerRow bytesPerImage:0];
}
- (void)getBytes:(void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage
      fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice {
    Xm2vTexture *h = [self ensureHandle];
    if (h) {
        if (_iosurface && level == 0 && slice == 0) [self syncFromIOSurfaceIfNeeded];
        xm2v_texture_get_bytes(h, pixelBytes, bytesPerRow, bytesPerImage,
            region.origin.x, region.origin.y, region.origin.z,
            region.size.width, region.size.height, region.size.depth,
            level, slice);
    }
}
- (void)getBytes:(void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow
      fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level {
    [self getBytes:pixelBytes bytesPerRow:bytesPerRow bytesPerImage:0 fromRegion:region mipmapLevel:level slice:0];
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                    textureType:(MTLTextureType)textureType
                                         levels:(NSRange)levelRange
                                         slices:(NSRange)sliceRange {
    return [self xcmViewWithPixelFormat:pixelFormat textureType:textureType levels:levelRange slices:sliceRange swizzle:nullptr];
}
// A view without a swizzle of its own (nullptr) reads through this texture's
- (id<MTLTexture>)xcmViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                             textureType:(MTLTextureType)textureType
                                  levels:(NSRange)levelRange
                                  slices:(NSRange)sliceRange
                                 swizzle:(const MTLTextureSwizzleChannels *)swizzle {
    Xm2vTexture *h = [self ensureHandle];
    if (!h) return nil;
    Xm2vTexture *vh = swizzle
        ? xm2v_texture_new_view_with_swizzle(h, (uint64_t)pixelFormat, (uint64_t)textureType,
                                             levelRange.location, levelRange.length,
                                             sliceRange.location, sliceRange.length, xcmSwizzleWord(*swizzle))
        : xm2v_texture_new_view(h, (uint64_t)pixelFormat, (uint64_t)textureType,
                                levelRange.location, levelRange.length,
                                sliceRange.location, sliceRange.length);
    if (!vh) return nil;
    MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
    desc.textureType = textureType;
    desc.pixelFormat = pixelFormat;
    desc.width = MAX(1ul, _width >> levelRange.location);
    desc.height = MAX(1ul, _height >> levelRange.location);
    desc.depth = MAX(1ul, _depth >> levelRange.location);
    desc.mipmapLevelCount = levelRange.length;
    desc.sampleCount = _sampleCount;
    // arrayLength counts cubes for a cube type, and a cube is six of the slices
    bool cubes = textureType == MTLTextureTypeCube || textureType == MTLTextureTypeCubeArray;
    desc.arrayLength = cubes ? MAX(1ul, sliceRange.length / 6) : sliceRange.length;
    desc.usage = _usage;
    desc.swizzle = swizzle ? *swizzle : _swizzle;
    desc.resourceOptions = _options;
    XcmTexture *view = [[XcmTexture alloc] initWithHandle:vh device:_device descriptor:desc];
    if (view) {
        view->_isView = YES;
        view->_parentTex = self;
        _inFlightCount.fetch_add(1, std::memory_order_acq_rel);
    }
    if (view && _iosurface && levelRange.location == 0 && sliceRange.location == 0) {
        CFRetain(_iosurface);
        view->_iosurface = _iosurface;
        view->_iosurfacePlane = _iosurfacePlane;
        view->_iosurfaceSeed = _iosurfaceSeed;
        view->_iosurfaceSyncedIn = _iosurfaceSyncedIn;
        view->_sharedIOSurface = _sharedIOSurface;
        view->_iosurfaceIsYCbCrBacking = _iosurfaceIsYCbCrBacking;
    }
    if (view && _buffer && levelRange.location == 0 && sliceRange.location == 0) {
        view->_buffer = _buffer;
        view->_bufferOffset = _bufferOffset;
        view->_bufferBytesPerRow = _bufferBytesPerRow;
    }
    return (id<MTLTexture>)view;
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat {
    bool cubes = _textureType == MTLTextureTypeCube || _textureType == MTLTextureTypeCubeArray;   // six slices each
    return [self newTextureViewWithPixelFormat:pixelFormat textureType:_textureType
                                        levels:NSMakeRange(0, _mipLevels)
                                        slices:NSMakeRange(0, cubes ? _arrayLength * 6 : _arrayLength)];
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                    textureType:(MTLTextureType)textureType
                                         levels:(NSRange)levelRange
                                         slices:(NSRange)sliceRange
                                        swizzle:(MTLTextureSwizzleChannels)swizzle {
    return [self xcmViewWithPixelFormat:pixelFormat textureType:textureType levels:levelRange slices:sliceRange swizzle:&swizzle];
}
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (BOOL)isAliasable { return NO; }
- (MTLTextureSwizzleChannels)swizzle { return _swizzle; }
- (MTLResourceID)gpuResourceID {
    Xm2vTexture *h = [self ensureHandle];
    MTLResourceID rid = { h ? xm2v_texture_gpu_resource_id(h) : 0 };
    return rid;
}
@end

static void xcmFillTextureDesc(MTLTextureDescriptor *desc, Xm2vTextureDesc &td) {
    td = {};
    td.texture_type = (uint64_t)desc.textureType;
    td.pixel_format = (uint64_t)desc.pixelFormat;
    td.width = desc.width;
    td.height = desc.height;
    td.depth = desc.depth;
    td.mipmap_level_count = desc.mipmapLevelCount;
    td.sample_count = desc.sampleCount;
    td.array_length = desc.arrayLength;
    td.resource_options = (uint64_t)desc.resourceOptions;
    td.usage = (uint64_t)desc.usage;
    td.swizzle = xcmSwizzleWord(desc.swizzle);
}

@implementation XcmBuffer (LinearTextures)
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow {
    Xm2vBuffer *bh = [self ensureHandle];
    if (!bh || !desc) return nil;
    [self syncFromFallbackHostMemory];
    Xm2vTextureDesc td;
    xcmFillTextureDesc(desc, td);
    Xm2vTexture *t = xm2v_buffer_new_texture(bh, &td, offset, bytesPerRow);
    if (!t) {
        const char *err = xm2v_last_error();
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: buffer newTexture failed (fmt=%lu %lux%lu off=%lu bpr=%lu len=%llu): %{public}s",
                     (unsigned long)desc.pixelFormat, (unsigned long)desc.width, (unsigned long)desc.height,
                     (unsigned long)offset, (unsigned long)bytesPerRow, (unsigned long long)_length, err ?: "?");
        return nil;
    }
    XcmTexture *tex = [[XcmTexture alloc] initWithHandle:t device:_device descriptor:desc];
    if (tex) {
        tex->_buffer = self;
        tex->_bufferOffset = offset;
        tex->_bufferBytesPerRow = bytesPerRow;
    }
    return (id<MTLTexture>)tex;
}
- (id<MTLTexture>)newTiledTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow {
    return [self newTextureWithDescriptor:desc offset:offset bytesPerRow:bytesPerRow];
}
- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage {
    Xm2vBuffer *bh = [self ensureHandle];
    if (!bh || !desc) return nil;
    [self syncFromFallbackHostMemory];
    Xm2vTextureDesc td;
    xcmFillTextureDesc(desc, td);
    Xm2vTexture *t = xm2v_buffer_new_linear_texture(bh, &td, offset, bytesPerRow, bytesPerImage);
    if (!t) {
        const char *err = xm2v_last_error();
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: buffer newLinearTexture failed (fmt=%lu %lux%lu off=%lu bpr=%lu bpi=%lu len=%llu): %{public}s",
                     (unsigned long)desc.pixelFormat, (unsigned long)desc.width, (unsigned long)desc.height,
                     (unsigned long)offset, (unsigned long)bytesPerRow, (unsigned long)bytesPerImage,
                     (unsigned long long)_length, err ?: "?");
        return nil;
    }
    XcmTexture *tex = [[XcmTexture alloc] initWithHandle:t device:_device descriptor:desc];
    if (tex) {
        tex->_buffer = self;
        tex->_bufferOffset = offset;
        tex->_bufferBytesPerRow = bytesPerRow;
    }
    return (id<MTLTexture>)tex;
}
@end

/* ======================== Function & Library ======================== */

@class XcmLibrary;

@interface XcmArgumentEncoder : XcmObject {
@public
    Xm2vArgumentEncoder *_handle;
    id _device;
    id _argumentBuffer;
}
- (instancetype)initWithHandle:(Xm2vArgumentEncoder *)h device:(id)dev;
@end

@interface XcmFunction : XcmObject {
@public
    Xm2vFunction *_handle;
    id _device;
    XcmLibrary *_library;
    NSString *_name;
    NSString *_sourceName;
    MTLFunctionType _functionType;
    MTLFunctionConstantValues *_constantValues;
}
- (instancetype)initWithHandle:(Xm2vFunction *)h device:(id)dev library:(XcmLibrary *)lib name:(NSString *)name type:(MTLFunctionType)type;
@end

@implementation XcmFunction
- (instancetype)initWithHandle:(Xm2vFunction *)h device:(id)dev library:(XcmLibrary *)lib name:(NSString *)name type:(MTLFunctionType)type {
    if ((self = [super init])) {
        _handle = h;
        _device = dev;
        _library = lib;
        _name = [name copy];
        _sourceName = [name copy];
        _functionType = h ? (MTLFunctionType)xm2v_function_type(h) : type;
    }
    return self;
}
- (void)dealloc {
    if (_handle) { xm2v_function_release(_handle); _handle = nullptr; }
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)name { return _name; }
- (MTLFunctionType)functionType { return _functionType; }
- (NSArray *)vertexAttributes { return @[]; }
- (NSArray *)stageInputAttributes { return @[]; }
- (NSDictionary *)functionConstantsDictionary { return @{}; }
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex {
    if (!_handle) return nil;
    Xm2vArgumentEncoder *enc = xm2v_function_new_argument_encoder(_handle, (uint32_t)bufferIndex);
    if (!enc) {
        if (xcmTraceOn()) fprintf(stderr, "XCM newArgumentEncoderWithBufferIndex:%lu (%s) FAILED: %s\n",
                                  (unsigned long)bufferIndex, _name.UTF8String ?: "?", xm2v_last_error());
        return nil;
    }
    return (id<MTLArgumentEncoder>)[[XcmArgumentEncoder alloc] initWithHandle:enc device:_device];
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex
                                                 reflection:(MTLAutoreleasedArgument *)reflection {
    if (reflection) *reflection = nil;
    return [self newArgumentEncoderWithBufferIndex:bufferIndex];
}
@end

@interface XcmLibrary : XcmObject {
@public
    Xm2vLibrary *_handle;
    id _device;
    NSData *_metallibData;
}
- (instancetype)initWithHandle:(Xm2vLibrary *)h device:(id)dev data:(NSData *)data;
@end

static bool xcmForEachMetallibEntry(NSData *data, const std::function<bool(const std::string &, int)> &visit) {
    if (!data || data.length < 88) return false;
    const uint8_t *file = (const uint8_t *)data.bytes;
    size_t length = data.length;
    if (memcmp(file, "MTLB", 4) != 0) return false;
    uint64_t listAt = 0;
    memcpy(&listAt, file + 24, 8);
    if (listAt > length - 4) return false;
    uint32_t count = 0;
    memcpy(&count, file + listAt, 4);
    size_t at = listAt + 4;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t size = 0;
        if (at > length - 4) return false;
        memcpy(&size, file + at, 4);
        if (size < 8 || size > length - at) return false;
        size_t end = at + size;
        std::string entry;
        int type = -1;
        for (size_t t = at + 4; t + 4 <= end && memcmp(file + t, "ENDT", 4) != 0;) {
            if (t + 6 > end) return false;
            uint16_t n = 0;
            memcpy(&n, file + t + 4, 2);
            const uint8_t *v = file + t + 6;
            if (n > end - (t + 6)) return false;
            if (!memcmp(file + t, "NAME", 4)) entry.assign((const char *)v, strnlen((const char *)v, n));
            else if (!memcmp(file + t, "TYPE", 4) && n >= 1) type = v[0];
            t += 6 + n;
        }
        if (!visit(entry, type)) return true;
        at = end;
    }
    return true;
}

static NSData *xcmExtractFunctionBitcode(XcmFunction *fn) {
    if (!fn || !fn->_library || !fn->_library->_metallibData) return nil;
    NSData *data = fn->_library->_metallibData;
    const uint8_t *file = (const uint8_t *)data.bytes;
    size_t length = data.length;
    const char *wanted = (fn->_sourceName ?: fn->_name).UTF8String;
    if (!file || !wanted || length < 88 || memcmp(file, "MTLB", 4) != 0) return nil;
    uint64_t listAt = 0, bitcodeAt = 0, bitcodeSize = 0;
    memcpy(&listAt, file + 24, 8);
    memcpy(&bitcodeAt, file + 72, 8);
    memcpy(&bitcodeSize, file + 80, 8);
    if (listAt > length - 4 || bitcodeAt > length || bitcodeSize > length - bitcodeAt) return nil;
    uint32_t count = 0;
    memcpy(&count, file + listAt, 4);
    size_t at = listAt + 4;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t size = 0;
        if (at > length - 4) return nil;
        memcpy(&size, file + at, 4);
        if (size < 8 || size > length - at) return nil;
        size_t end = at + size;
        std::string name;
        uint64_t bytes = 0, offset = 0;
        bool sized = false, placed = false;
        for (size_t t = at + 4; t + 4 <= end && memcmp(file + t, "ENDT", 4) != 0;) {
            if (t + 6 > end) return nil;
            uint16_t n = 0;
            memcpy(&n, file + t + 4, 2);
            const uint8_t *v = file + t + 6;
            if (n > end - (t + 6)) return nil;
            if (!memcmp(file + t, "NAME", 4)) name.assign((const char *)v, strnlen((const char *)v, n));
            else if (!memcmp(file + t, "MDSZ", 4) && n >= 8) { memcpy(&bytes, v, 8); sized = true; }
            else if (!memcmp(file + t, "OFFT", 4) && n >= 24) { memcpy(&offset, v + 16, 8); placed = true; }
            t += 6 + n;
        }
        if (name == wanted) {
            if (!sized || !placed || offset > bitcodeSize || bytes > bitcodeSize - offset) return nil;
            return [NSData dataWithBytes:file + bitcodeAt + offset length:(NSUInteger)bytes];
        }
        at = end;
    }
    return nil;
}

static XcmFunction *xcmLookupCIKernelFunction(XcmLibrary *lib, NSString *name) {
    if (!lib || !lib->_metallibData || !name || lib->_metallibData.length < 88) return nil;
    const uint8_t *file = (const uint8_t *)lib->_metallibData.bytes;
    if (file[10] != 1) return nil; // file_type 1 = CoreImage / dynamic kernel library
    const char *wanted = name.UTF8String;
    if (!wanted) return nil;
    XcmFunction *found = nil;
    xcmForEachMetallibEntry(lib->_metallibData, [&](const std::string &entry, int type) {
        if (entry != wanted) return true;
        if (type == 5) {
            found = [[XcmFunction alloc] initWithHandle:nullptr device:lib->_device library:lib name:name type:(MTLFunctionType)4];
        }
        return false;
    });
    return found;
}

@implementation XcmLibrary
- (instancetype)initWithHandle:(Xm2vLibrary *)h device:(id)dev data:(NSData *)data {
    if ((self = [super init])) {
        _handle = h;
        _device = dev;
        _metallibData = data;
    }
    return self;
}
- (void)dealloc {
    if (_handle) { xm2v_library_release(_handle); _handle = nullptr; }
}
- (id<MTLDevice>)device { return _device; }
- (MTLLibraryType)type { return MTLLibraryTypeExecutable; }
- (NSString *)installName { return nil; }
- (NSArray<NSString *> *)functionNames {
    NSMutableArray<NSString *> *arr = [NSMutableArray array];
    if (!_handle) return arr;
    size_t count = xm2v_library_function_count(_handle);
    char buf[512];
    for (size_t i = 0; i < count; i++) {
        size_t len = xm2v_library_function_name_at(_handle, i, buf, sizeof(buf));
        if (len > 0) [arr addObject:[NSString stringWithUTF8String:buf]];
    }
    return arr;
}
- (NSArray<NSString *> *)externFunctionNames {
    NSMutableArray<NSString *> *arr = [NSMutableArray array];
    if (_handle) {
        size_t count = xm2v_library_extern_function_count(_handle);
        char buf[512];
        for (size_t i = 0; i < count; i++) {
            size_t len = xm2v_library_extern_function_name_at(_handle, i, buf, sizeof(buf));
            if (len > 0) [arr addObject:[NSString stringWithUTF8String:buf]];
        }
    }
    if (arr.count == 0 && _metallibData) {
        xcmForEachMetallibEntry(_metallibData, [&](const std::string &entry, int type) {
            if (type == 5 && !entry.empty()) [arr addObject:@(entry.c_str())];
            return true;
        });
    }
    return arr;
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName {
    if (!functionName) return nil;
    if (XcmFunction *ciFn = xcmLookupCIKernelFunction(self, functionName))
        return (id<MTLFunction>)ciFn;
    if (!_handle) return nil;
    Xm2vFunction *fn = xm2v_library_new_function(_handle, functionName.UTF8String);
    if (!fn) fn = xm2v_library_new_extern_function(_handle, functionName.UTF8String);
    if (!fn) return nil;
    return (id<MTLFunction>)[[XcmFunction alloc] initWithHandle:fn device:_device library:self name:functionName type:MTLFunctionTypeKernel];
}
static void xcmExtractConstants(MTLFunctionConstantValues *constantValues,
                                std::vector<Xm2vConstant> &constants,
                                std::deque<std::string> &nameStorage,
                                std::deque<std::vector<uint8_t>> &byteStorage) {
    if (!constantValues) return;
    MTLFunctionConstantValues *snap = [constantValues copy];
    NSArray *indexed = [snap respondsToSelector:@selector(newIndexedConstantArray)] ? [snap newIndexedConstantArray] : nil;
    NSArray *named = [snap respondsToSelector:@selector(newNamedConstantArray)] ? [snap newNamedConstantArray] : nil;
    for (int grp = 0; grp < 2; grp++) {
        for (id<XcmPrivateConstantValue> v in (grp ? named : indexed)) {
            uint64_t dt = v.dataType;
            uint64_t sz = xcmConstantBytes(dt);
            void *ptr = v.data;
            if (!sz || !ptr) continue;
            byteStorage.emplace_back((const uint8_t *)ptr, (const uint8_t *)ptr + (size_t)sz);
            Xm2vConstant c = {};
            c.data_type = dt;
            if (grp == 0) {
                c.index = (uint32_t)v.index;
                c.name = nullptr;
            } else {
                nameStorage.emplace_back(v.name.UTF8String ?: "");
                c.name = nameStorage.back().c_str();
            }
            c.bytes = byteStorage.back().data();
            c.length = (size_t)sz;
            constants.push_back(c);
        }
    }
}

- (id<MTLFunction>)newFunctionWithName:(NSString *)name
                        constantValues:(MTLFunctionConstantValues *)constantValues
                                 error:(NSError **)error {
    if (!name) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorFunctionNotFound, "Nil function name");
        return nil;
    }
    if (XcmFunction *ciFn = xcmLookupCIKernelFunction(self, name)) {
        if (error) *error = nil;
        return (id<MTLFunction>)ciFn;
    }
    if (!_handle) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorInternal, "Null library");
        return nil;
    }
    std::vector<Xm2vConstant> constants;
    std::deque<std::string> nameStorage;
    std::deque<std::vector<uint8_t>> byteStorage;
    xcmExtractConstants(constantValues, constants, nameStorage, byteStorage);
    Xm2vFunction *fn = constants.empty()
        ? xm2v_library_new_function(_handle, name.UTF8String)
        : xm2v_library_new_function_specialized(_handle, name.UTF8String, constants.data(), (uint32_t)constants.size());
    if (!fn) fn = xm2v_library_new_extern_function(_handle, name.UTF8String);
    if (!fn) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorFunctionNotFound, "Function not found");
        return nil;
    }
    if (error) *error = nil;
    XcmFunction *out = [[XcmFunction alloc] initWithHandle:fn device:_device library:self name:name type:MTLFunctionTypeKernel];
    if (constantValues) out->_constantValues = [constantValues copy];
    return (id<MTLFunction>)out;
}
- (void)newFunctionWithName:(NSString *)name
             constantValues:(MTLFunctionConstantValues *)constantValues
          completionHandler:(void (^)(id<MTLFunction>, NSError *))completionHandler {
    NSError *err = nil;
    id<MTLFunction> fn = [self newFunctionWithName:name constantValues:constantValues error:&err];
    if (completionHandler) completionHandler(fn, err);
}
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)d error:(NSError **)error {
    if (!d || !d.name) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorFunctionNotFound, "Missing function name");
        return nil;
    }
    if (XcmFunction *ciFn = xcmLookupCIKernelFunction(self, d.name)) {
        if (d.specializedName) ciFn->_name = [d.specializedName copy];
        if (error) *error = nil;
        return (id<MTLFunction>)ciFn;
    }
    if (!_handle) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorInternal, "Null library");
        return nil;
    }
    std::vector<Xm2vConstant> constants;
    std::deque<std::string> nameStorage;
    std::deque<std::vector<uint8_t>> byteStorage;
    xcmExtractConstants(d.constantValues, constants, nameStorage, byteStorage);
    Xm2vFunction *fn = xm2v_library_new_function_with_descriptor(
        _handle,
        d.name.UTF8String,
        d.specializedName ? d.specializedName.UTF8String : nullptr,
        constants.empty() ? nullptr : constants.data(),
        (uint32_t)constants.size(),
        (uint64_t)d.options);
    if (!fn) fn = xm2v_library_new_extern_function(_handle, d.name.UTF8String);
    if (!fn) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorFunctionNotFound, "Function not found");
        return nil;
    }
    if (error) *error = nil;
    XcmFunction *out = [[XcmFunction alloc] initWithHandle:fn device:_device library:self name:d.name type:MTLFunctionTypeKernel];
    if (d.specializedName) out->_name = [d.specializedName copy];
    if (d.constantValues) out->_constantValues = [d.constantValues copy];
    return (id<MTLFunction>)out;
}
- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)d
                completionHandler:(void (^)(id<MTLFunction>, NSError *))completionHandler {
    NSError *err = nil;
    id<MTLFunction> fn = [self newFunctionWithDescriptor:d error:&err];
    if (completionHandler) completionHandler(fn, err);
}
@end

/* ======================== Pipelines & States ======================== */

@interface XcmComputePipeline : XcmObject {
@public
    Xm2vComputePipeline *_handle;
    id _device;
}
- (instancetype)initWithHandle:(Xm2vComputePipeline *)h device:(id)dev;
@end

@implementation XcmComputePipeline
- (instancetype)initWithHandle:(Xm2vComputePipeline *)h device:(id)dev {
    if ((self = [super init])) { _handle = h; _device = dev; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_compute_pipeline_release(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return _handle ? (NSUInteger)xm2v_compute_pipeline_max_threads(_handle) : 64; }
- (NSUInteger)threadExecutionWidth { return _handle ? (NSUInteger)xm2v_compute_pipeline_thread_width(_handle) : 4; }
- (NSUInteger)staticThreadgroupMemoryLength { return _handle ? (NSUInteger)xm2v_compute_pipeline_static_tg_mem(_handle) : 0; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
@end

@interface XcmRenderPipeline : XcmObject {
@public
    Xm2vRenderPipeline *_handle;
    id _device;
    NSString *_vName;
    NSString *_fName;
    BOOL _blendEnabled;
    uint64_t _writeMask;
}
- (instancetype)initWithHandle:(Xm2vRenderPipeline *)h device:(id)dev;
@end

@implementation XcmRenderPipeline
- (instancetype)initWithHandle:(Xm2vRenderPipeline *)h device:(id)dev {
    if ((self = [super init])) { _handle = h; _device = dev; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_render_pipeline_release(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
@end

@interface XcmSampler : XcmObject {
@public
    Xm2vSampler *_handle;
    id _device;
}
- (instancetype)initWithHandle:(Xm2vSampler *)h device:(id)dev;
@end
@implementation XcmSampler
- (instancetype)initWithHandle:(Xm2vSampler *)h device:(id)dev {
    if ((self = [super init])) { _handle = h; _device = dev; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_sampler_release(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
- (MTLResourceID)gpuResourceID {
    MTLResourceID rid = { _handle ? xm2v_sampler_gpu_resource_id(_handle) : 0 };
    return rid;
}
@end

@implementation XcmArgumentEncoder
- (instancetype)initWithHandle:(Xm2vArgumentEncoder *)h device:(id)dev {
    if ((self = [super init])) { _handle = h; _device = dev; }
    return self;
}
- (void)dealloc {
    if (_handle) { xm2v_argument_encoder_release(_handle); _handle = nullptr; }
}
- (id<MTLDevice>)device { return _device; }
- (NSUInteger)encodedLength { return _handle ? (NSUInteger)xm2v_argument_encoder_encoded_length(_handle) : 0; }
- (NSUInteger)alignment { return _handle ? (NSUInteger)xm2v_argument_encoder_alignment(_handle) : 1; }
- (void)setArgumentBuffer:(id<MTLBuffer>)argumentBuffer offset:(NSUInteger)offset {
    if (!_handle) return;
    _argumentBuffer = argumentBuffer;
    Xm2vBuffer *bh = (argumentBuffer && [argumentBuffer isKindOfClass:[XcmBuffer class]])
        ? [(XcmBuffer *)argumentBuffer ensureHandle] : nullptr;
    if (!xm2v_argument_encoder_set_argument_buffer(_handle, bh, offset) && xcmTraceOn())
        fprintf(stderr, "XCM argEnc setArgumentBuffer:offset:%lu FAILED: %s\n", (unsigned long)offset, xm2v_last_error());
}
- (void)setArgumentBuffer:(id<MTLBuffer>)argumentBuffer startOffset:(NSUInteger)startOffset arrayElement:(NSUInteger)arrayElement {
    if (!_handle) return;
    _argumentBuffer = argumentBuffer;
    Xm2vBuffer *bh = (argumentBuffer && [argumentBuffer isKindOfClass:[XcmBuffer class]])
        ? [(XcmBuffer *)argumentBuffer ensureHandle] : nullptr;
    if (!xm2v_argument_encoder_set_argument_buffer_array_element(_handle, bh, startOffset, arrayElement) && xcmTraceOn())
        fprintf(stderr, "XCM argEnc setArgumentBuffer:startOffset:%lu:arrayElement:%lu FAILED: %s\n",
                (unsigned long)startOffset, (unsigned long)arrayElement, xm2v_last_error());
}
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vBuffer *bh = (buffer && [buffer isKindOfClass:[XcmBuffer class]]) ? [(XcmBuffer *)buffer ensureHandle] : nullptr;
    xm2v_argument_encoder_set_buffer(_handle, bh, offset, (uint32_t)index);
}
- (void)setBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vTexture *th = nullptr;
    if (texture && [texture isKindOfClass:[XcmTexture class]]) {
        XcmTexture *xt = (XcmTexture *)texture;
        [xt syncFromIOSurfaceIfNeeded];
        th = [xt ensureHandle];
    }
    xm2v_argument_encoder_set_texture(_handle, th, (uint32_t)index);
}
- (void)setTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setTexture:textures[i] atIndex:range.location + i];
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vSampler *sh = (sampler && [sampler isKindOfClass:[XcmSampler class]]) ? ((XcmSampler *)sampler)->_handle : nullptr;
    xm2v_argument_encoder_set_sampler(_handle, sh, (uint32_t)index);
}
- (void)setSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipeline atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vComputePipeline *ph = (pipeline && [pipeline isKindOfClass:[XcmComputePipeline class]]) ? ((XcmComputePipeline *)pipeline)->_handle : nullptr;
    xm2v_argument_encoder_set_compute_pipeline(_handle, ph, (uint32_t)index);
}
- (void)setComputePipelineStates:(const id<MTLComputePipelineState> *)pipelines withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setComputePipelineState:pipelines[i] atIndex:range.location + i];
}
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vRenderPipeline *ph = (pipeline && [pipeline isKindOfClass:[XcmRenderPipeline class]]) ? ((XcmRenderPipeline *)pipeline)->_handle : nullptr;
    xm2v_argument_encoder_set_render_pipeline(_handle, ph, (uint32_t)index);
}
- (void)setRenderPipelineStates:(const id<MTLRenderPipelineState> *)pipelines withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setRenderPipelineState:pipelines[i] atIndex:range.location + i];
}
- (void *)constantDataAtIndex:(NSUInteger)index {
    return _handle ? xm2v_argument_encoder_constant_data(_handle, (uint32_t)index) : nullptr;
}
- (id<MTLArgumentEncoder>)newArgumentEncoderForBufferAtIndex:(NSUInteger)index {
    if (!_handle) return nil;
    Xm2vArgumentEncoder *nested = xm2v_argument_encoder_new_nested(_handle, (uint32_t)index);
    return nested ? (id<MTLArgumentEncoder>)[[XcmArgumentEncoder alloc] initWithHandle:nested device:_device] : nil;
}
@end

@interface XcmDepthStencil : XcmObject {
@public
    Xm2vDepthStencil *_handle;
    id _device;
}
- (instancetype)initWithHandle:(Xm2vDepthStencil *)h device:(id)dev;
@end
@implementation XcmDepthStencil
- (instancetype)initWithHandle:(Xm2vDepthStencil *)h device:(id)dev {
    if ((self = [super init])) { _handle = h; _device = dev; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_depth_stencil_release(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
@end

@interface XcmEvent : XcmObject {
@public
    Xm2vEvent *_handle;
    id _device;
}
- (instancetype)initWithHandle:(Xm2vEvent *)h device:(id)dev;
@end
@implementation XcmEvent
- (instancetype)initWithHandle:(Xm2vEvent *)h device:(id)dev {
    if ((self = [super init])) { _handle = h; _device = dev; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_event_release(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
@end

@interface XcmSharedEventHandle : NSObject {
@public
    Xm2vSharedEventHandle *_handle;
    NSString *_label;
}
- (instancetype)initWithHandle:(Xm2vSharedEventHandle *)h label:(NSString *)label;
@end

@implementation XcmSharedEventHandle
- (instancetype)initWithHandle:(Xm2vSharedEventHandle *)h label:(NSString *)label {
    if ((self = [super init])) { _handle = h; _label = [label copy]; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_shared_event_handle_release(_handle); _handle = nullptr; } }
- (NSString *)label { return _label; }
@end

@interface XcmSharedEvent : XcmObject {
@public
    Xm2vSharedEvent *_handle;
}
- (instancetype)initWithHandle:(Xm2vSharedEvent *)h;
@end

static void xcmSharedEventNotified(void *context, uint64_t value) {
    NSArray *job = (__bridge_transfer NSArray *)context;
    id<MTLSharedEvent> event = job[0];
    dispatch_queue_t queue = job[1];
    MTLSharedEventNotificationBlock block = job[2];
    dispatch_async(queue, ^{ block(event, value); });
}

@implementation XcmSharedEvent
- (instancetype)initWithHandle:(Xm2vSharedEvent *)h {
    if ((self = [super init])) { _handle = h; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_shared_event_release(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return nil; }
- (uint64_t)signaledValue { return _handle ? xm2v_shared_event_signaled_value(_handle) : 0; }
- (void)setSignaledValue:(uint64_t)value {
    if (_handle) xm2v_shared_event_set_signaled_value(_handle, value);
}
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds {
    return _handle ? (xm2v_shared_event_wait_until(_handle, value, milliseconds) ? YES : NO) : NO;
}
- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block {
    if (!_handle || !block) return;
    dispatch_queue_t queue = listener.dispatchQueue ?: dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    NSArray *job = @[self, queue, [block copy]];
    void *ctx = (__bridge_retained void *)job;
    if (!xm2v_shared_event_notify(_handle, value, xcmSharedEventNotified, ctx)) {
        (void)(__bridge_transfer NSArray *)ctx;
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: shared event notifyListener failed: %{public}s", xm2v_last_error() ?: "?");
    }
}
- (MTLSharedEventHandle *)newSharedEventHandle {
    if (!_handle) return nil;
    Xm2vSharedEventHandle *h = xm2v_shared_event_new_handle(_handle);
    return h ? (MTLSharedEventHandle *)[[XcmSharedEventHandle alloc] initWithHandle:h label:self.label] : nil;
}
@end

@interface XcmFence : XcmObject {
@public
    Xm2vFence *_handle;
    id _device;
}
- (instancetype)initWithHandle:(Xm2vFence *)h device:(id)dev;
@end
@implementation XcmFence
- (instancetype)initWithHandle:(Xm2vFence *)h device:(id)dev {
    if ((self = [super init])) { _handle = h; _device = dev; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_fence_release(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
@end

@interface XcmHeap : XcmObject {
@public
    id _device;
    NSUInteger _size;
    MTLStorageMode _storageMode;
    MTLCPUCacheMode _cpuCacheMode;
    MTLHazardTrackingMode _hazardTrackingMode;
    MTLHeapType _type;
    MTLPurgeableState _purgeable;
}
- (instancetype)initWithDevice:(id)dev descriptor:(MTLHeapDescriptor *)desc;
@end

@implementation XcmHeap
- (instancetype)initWithDevice:(id)dev descriptor:(MTLHeapDescriptor *)desc {
    if ((self = [super init])) {
        _device = dev;
        _size = desc.size;
        _storageMode = desc.storageMode;
        _cpuCacheMode = desc.cpuCacheMode;
        _hazardTrackingMode = desc.hazardTrackingMode;
        _type = desc.type;
        _purgeable = MTLPurgeableStateNonVolatile;
    }
    return self;
}
- (id<MTLDevice>)device { return _device; }
- (NSUInteger)size { return _size; }
- (NSUInteger)usedSize { return 0; }
- (NSUInteger)currentAllocatedSize { return _size; }
- (MTLStorageMode)storageMode { return _storageMode; }
- (MTLCPUCacheMode)cpuCacheMode { return _cpuCacheMode; }
- (MTLHazardTrackingMode)hazardTrackingMode { return _hazardTrackingMode; }
- (MTLResourceOptions)resourceOptions {
    return ((MTLResourceOptions)_storageMode << MTLResourceStorageModeShift) |
           ((MTLResourceOptions)_cpuCacheMode << MTLResourceCPUCacheModeShift) |
           ((MTLResourceOptions)_hazardTrackingMode << MTLResourceHazardTrackingModeShift);
}
- (MTLHeapType)type { return _type; }
- (NSUInteger)protectionOptions { return 0; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment { (void)alignment; return _size; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    MTLPurgeableState prev = _purgeable;
    if (state != MTLPurgeableStateKeepCurrent) _purgeable = state;
    return prev;
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    return [_device newBufferWithLength:length options:options];
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset {
    (void)offset;
    return [_device newBufferWithLength:length options:options];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    return [_device newTextureWithDescriptor:desc];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset {
    (void)offset;
    return [_device newTextureWithDescriptor:desc];
}
@end

/* ======================== Forward declaration for CommandBuffer ======================== */

@interface XcmCommandBuffer : XcmObject {
@public
    Xm2vCommandBuffer *_handle;
    id _device;
    id _queue;
    NSMutableArray<MTLCommandBufferHandler> *_scheduledHandlers;
    NSMutableArray<MTLCommandBufferHandler> *_completedHandlers;
    NSMutableArray<XcmTexture *> *_dirtyIOSurfaceTextures;
    NSMutableSet *_retainedResources;
    dispatch_group_t _handlersGroup;
    dispatch_group_t _scheduledGroup;
    dispatch_group_t _waitGroup;
    pthread_t _handlersThread;
    pthread_t _scheduledThread;
    BOOL _committed;
    BOOL _waitClaimed;
    BOOL _scheduledFired;
    BOOL _handlersFired;
    BOOL _iosurfaceFlushed;
    BOOL _retainedReleased;
    BOOL _directMarked;  // every dirty IOSurface was marked via OP_present_mark at commit
    BOOL _displayOnly;   // non-direct SHM path: every surface it draws uses XnuDisplayFence
    BOOL _pureOffscreen;
    BOOL _swapchainOnly; // every dirty IOSurface is shared with WindowServer (ws_refs > 0) for depth-2 pipelining
    NSMutableSet<XcmTexture *> *_directMarkedTextures;
    NSUInteger _protectionOptions;
}
- (instancetype)initWithHandle:(Xm2vCommandBuffer *)h device:(id)dev queue:(id)q;
- (void)markDirtyIOSurfaceTexture:(XcmTexture *)tex;
- (void)retainResource:(id)obj;
@end

/* ======================== Encoders ======================== */

@interface XcmComputeEncoder : XcmObject {
@public
    Xm2vComputeEncoder *_handle;
    id _device;
    XcmCommandBuffer *_cmdBuf;
    NSMutableArray *_retained;
    id _boundBuffers[31];
}
- (instancetype)initWithHandle:(Xm2vComputeEncoder *)h device:(id)dev commandBuffer:(XcmCommandBuffer *)cb;
@end

@implementation XcmComputeEncoder
- (instancetype)initWithHandle:(Xm2vComputeEncoder *)h device:(id)dev commandBuffer:(XcmCommandBuffer *)cb {
    if ((self = [super init])) {
        _handle = h;
        _device = dev;
        _cmdBuf = cb;
        _retained = [NSMutableArray array];
    }
    return self;
}
- (void)dealloc {
    if (_handle) { xm2v_compute_encoder_end(_handle); _handle = nullptr; }
}
- (id<MTLDevice>)device { return _device; }
- (void)setComputePipelineState:(id<MTLComputePipelineState>)state {
    if (!_handle || !state || ![(id)state isKindOfClass:[XcmComputePipeline class]]) return;
    [_cmdBuf retainResource:state];
    xm2v_compute_encoder_set_pipeline(_handle, ((XcmComputePipeline *)state)->_handle);
}
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_handle) return;
    if (index < 31) _boundBuffers[index] = buffer;
    Xm2vBuffer *bh = nullptr;
    if (buffer && [(id)buffer isKindOfClass:[XcmBuffer class]]) {
        [_cmdBuf retainResource:buffer];
        bh = [(XcmBuffer *)buffer ensureHandle];
    }
    xm2v_compute_encoder_set_buffer(_handle, bh, offset, (uint32_t)index);
}
- (void)setBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index < 31 && _boundBuffers[index])
        [self setBuffer:_boundBuffers[index] offset:offset atIndex:index];
}
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (_handle) xm2v_compute_encoder_set_bytes(_handle, bytes, length, (uint32_t)index);
}
- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vTexture *th = nullptr;
    if (texture && [texture isKindOfClass:[XcmTexture class]]) {
        XcmTexture *xt = (XcmTexture *)texture;
        [_cmdBuf retainResource:xt];
        [xt syncFromIOSurfaceIfNeeded];
        if (xt->_iosurface && (xt->_usage & MTLTextureUsageShaderWrite))
            [_cmdBuf markDirtyIOSurfaceTexture:xt];
        th = [xt ensureHandle];
    }
    xm2v_compute_encoder_set_texture(_handle, th, (uint32_t)index);
}
- (void)setTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setTexture:textures[i] atIndex:range.location + i];
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vSampler *sh = nullptr;
    if (sampler && [(id)sampler isKindOfClass:[XcmSampler class]]) {
        [_cmdBuf retainResource:sampler];
        sh = ((XcmSampler *)sampler)->_handle;
    }
    xm2v_compute_encoder_set_sampler(_handle, sh, (uint32_t)index);
}
- (void)setSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (_handle) xm2v_compute_encoder_set_threadgroup_memory_length(_handle, (uint32_t)length, (uint32_t)index);
}
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage {
    if (!_handle || !resource) return;
    [_cmdBuf retainResource:resource];
    if ([resource isKindOfClass:[XcmBuffer class]]) {
        xm2v_compute_encoder_use_buffer(_handle, [(XcmBuffer *)resource ensureHandle], (uint64_t)usage);
    } else if ([resource isKindOfClass:[XcmTexture class]]) {
        XcmTexture *xt = (XcmTexture *)resource;
        if (usage & (MTLResourceUsageRead | MTLResourceUsageSample)) [xt syncFromIOSurfaceIfNeeded];
        if ((usage & MTLResourceUsageWrite) && xt->_iosurface) [_cmdBuf markDirtyIOSurfaceTexture:xt];
        xm2v_compute_encoder_use_texture(_handle, [xt ensureHandle], (uint64_t)usage);
    }
}
- (void)useResources:(const id<MTLResource> *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage {
    for (NSUInteger i = 0; i < count; i++)
        [self useResource:resources[i] usage:usage];
}
- (void)useHeap:(id<MTLHeap>)heap { (void)heap; }
- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)count { (void)heaps; (void)count; }
- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset
                         threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    if (!_handle || ![(id)indirectBuffer isKindOfClass:[XcmBuffer class]]) return;
    [_cmdBuf retainResource:indirectBuffer];
    if (!xm2v_compute_encoder_dispatch_threadgroups_indirect(_handle, [(XcmBuffer *)indirectBuffer ensureHandle], indirectBufferOffset,
            threadsPerThreadgroup.width, threadsPerThreadgroup.height, threadsPerThreadgroup.depth))
        fprintf(stderr, "XCM dispatchThreadgroups(indirect) FAILED: %s\n", xm2v_last_error());
}
- (void)dispatchThreadgroups:(MTLSize)threadgroupsPerGrid threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    if (_handle) {
        xm2v_compute_encoder_dispatch_threadgroups(_handle,
            threadgroupsPerGrid.width, threadgroupsPerGrid.height, threadgroupsPerGrid.depth,
            threadsPerThreadgroup.width, threadsPerThreadgroup.height, threadsPerThreadgroup.depth);
    }
}
- (void)dispatchThreads:(MTLSize)threadsPerGrid threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    if (_handle) {
        xm2v_compute_encoder_dispatch_threads(_handle,
            threadsPerGrid.width, threadsPerGrid.height, threadsPerGrid.depth,
            threadsPerThreadgroup.width, threadsPerThreadgroup.height, threadsPerThreadgroup.depth);
    }
}
- (void)updateFence:(id<MTLFence>)fence {
    if (!_handle || !fence || ![(id)fence isKindOfClass:[XcmFence class]]) return;
    [_cmdBuf retainResource:fence];
    xm2v_compute_encoder_update_fence(_handle, ((XcmFence *)fence)->_handle);
}
- (void)waitForFence:(id<MTLFence>)fence {
    if (!_handle || !fence || ![(id)fence isKindOfClass:[XcmFence class]]) return;
    [_cmdBuf retainResource:fence];
    xm2v_compute_encoder_wait_fence(_handle, ((XcmFence *)fence)->_handle);
}
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope {
    if (_handle && scope) xm2v_compute_encoder_memory_barrier_with_scope(_handle, (uint64_t)scope);
}
- (void)memoryBarrierWithResources:(const id<MTLResource> *)resources count:(NSUInteger)count {
    if (!_handle || !resources || !count) return;
    MTLBarrierScope scope = 0;
    for (NSUInteger i = 0; i < count; i++) {
        id r = resources[i];
        if ([r isKindOfClass:[XcmBuffer class]]) scope |= MTLBarrierScopeBuffers;
        else if ([r isKindOfClass:[XcmTexture class]]) scope |= MTLBarrierScopeTextures;
    }
    if (!scope) scope = MTLBarrierScopeBuffers | MTLBarrierScopeTextures;
    xm2v_compute_encoder_memory_barrier_with_scope(_handle, (uint64_t)scope);
}
- (void)endEncoding {
    if (_handle) { xm2v_compute_encoder_end(_handle); _handle = nullptr; }
    [_retained removeAllObjects];
}
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }
@end

@interface XcmRenderEncoder : XcmObject {
@public
    Xm2vRenderEncoder *_handle;
    id _device;
    XcmCommandBuffer *_cmdBuf;
    NSMutableArray *_retained;
    NSMutableDictionary *_vbufs, *_fbufs;   // slot -> bound buffer (for set*BufferOffset:atIndex:)
    BOOL _hasPipeline;
    XcmRenderPipeline *_curPso;
    uint32_t _tVbufMask, _tFbufMask, _tFtexMask, _tFsampMask;
    NSUInteger _tFbytesLen;
    uint32_t _tFbytesSlot;
    uint8_t _tFbytesHead[16];
    BOOL _tHasVp, _tHasScissor;
    MTLViewport _tVp;
    MTLScissorRect _tScissor;
}
- (instancetype)initWithHandle:(Xm2vRenderEncoder *)h device:(id)dev commandBuffer:(XcmCommandBuffer *)cb;
@end

@implementation XcmRenderEncoder
- (instancetype)initWithHandle:(Xm2vRenderEncoder *)h device:(id)dev commandBuffer:(XcmCommandBuffer *)cb {
    if ((self = [super init])) { _handle = h; _device = dev; _cmdBuf = cb; _retained = [NSMutableArray array]; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_render_encoder_end(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipelineState {
    if (!_handle) return;
    if (!pipelineState || ![pipelineState isKindOfClass:[XcmRenderPipeline class]] || !((XcmRenderPipeline *)pipelineState)->_handle) {
        _hasPipeline = NO;
        _curPso = nil;
        return;
    }
    _hasPipeline = YES;
    _curPso = (XcmRenderPipeline *)pipelineState;
    [_cmdBuf retainResource:pipelineState];
    bool ok = xm2v_render_encoder_set_pipeline(_handle, _curPso->_handle);
    if (!ok) fprintf(stderr, "XCM setRenderPipelineState FAILED: %s\n", xm2v_last_error());
}
- (void)setDepthStencilState:(id<MTLDepthStencilState>)depthStencilState {
    if (!_handle) return;
    Xm2vDepthStencil *h = nullptr;
    if (depthStencilState && [(id)depthStencilState isKindOfClass:[XcmDepthStencil class]]) {
        [_cmdBuf retainResource:depthStencilState];
        h = ((XcmDepthStencil *)depthStencilState)->_handle;
    }
    if (xcmTraceOn()) fprintf(stderr, "XCM setDepthStencil(%p)\n", (void *)h);
    xm2v_render_encoder_set_depth_stencil(_handle, h);
}
- (void)setViewport:(MTLViewport)vp {
    if (xcmTraceOn()) { _tHasVp = YES; _tVp = vp; }
    if (_handle) xm2v_render_encoder_set_viewport(_handle, vp.originX, vp.originY, vp.width, vp.height, vp.znear, vp.zfar);
}
- (void)setScissorRect:(MTLScissorRect)r {
    if (xcmTraceOn()) { _tHasScissor = YES; _tScissor = r; }
    if (_handle) xm2v_render_encoder_set_scissor(_handle, r.x, r.y, r.width, r.height);
}
- (void)setCullMode:(MTLCullMode)cullMode {
    if (_handle) if (xcmTraceOn()) fprintf(stderr, "XCM setCullMode(%lu)\n", (unsigned long)cullMode);
    xm2v_render_encoder_set_cull_mode(_handle, (uint64_t)cullMode);
}
- (void)setFrontFacingWinding:(MTLWinding)winding {
    if (_handle) xm2v_render_encoder_set_front_facing_winding(_handle, (uint64_t)winding);
}
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_handle) return;
    if (!_vbufs) _vbufs = [NSMutableDictionary dictionary];
    if (buffer) _vbufs[@(index)] = buffer; else [_vbufs removeObjectForKey:@(index)];
    Xm2vBuffer *bh = nullptr;
    if (buffer && [(id)buffer isKindOfClass:[XcmBuffer class]]) {
        [_cmdBuf retainResource:buffer];
        bh = [(XcmBuffer *)buffer ensureHandle];
    }
    if (xcmTraceOn() && index < 32) { if (bh) _tVbufMask |= (1u << index); else _tVbufMask &= ~(1u << index); }
    xm2v_render_encoder_set_vertex_buffer(_handle, bh, offset, (uint32_t)index);
}
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (xcmTraceOn() && index < 32) _tVbufMask |= (1u << index);
    if (_handle) xm2v_render_encoder_set_vertex_bytes(_handle, bytes, length, (uint32_t)index);
}
- (void)setVertexTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vTexture *th = nullptr;
    if (texture && [texture isKindOfClass:[XcmTexture class]]) {
        [_cmdBuf retainResource:texture];
        [(XcmTexture *)texture syncFromIOSurfaceIfNeeded];
        th = [(XcmTexture *)texture ensureHandle];
    }
    xm2v_render_encoder_set_vertex_texture(_handle, th, (uint32_t)index);
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vSampler *sh = nullptr;
    if (sampler && [(id)sampler isKindOfClass:[XcmSampler class]]) {
        [_cmdBuf retainResource:sampler];
        sh = ((XcmSampler *)sampler)->_handle;
    }
    xm2v_render_encoder_set_vertex_sampler(_handle, sh, (uint32_t)index);
}
- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_handle) return;
    if (!_fbufs) _fbufs = [NSMutableDictionary dictionary];
    if (buffer) _fbufs[@(index)] = buffer; else [_fbufs removeObjectForKey:@(index)];
    Xm2vBuffer *bh = nullptr;
    if (buffer && [(id)buffer isKindOfClass:[XcmBuffer class]]) {
        [_cmdBuf retainResource:buffer];
        bh = [(XcmBuffer *)buffer ensureHandle];
    }
    if (xcmTraceOn() && index < 32) { if (bh) _tFbufMask |= (1u << index); else _tFbufMask &= ~(1u << index); }
    if (!xm2v_render_encoder_set_fragment_buffer(_handle, bh, offset, (uint32_t)index))
        fprintf(stderr, "XCM setFragmentBuffer(%lu) FAILED: %s\n", (unsigned long)index, xm2v_last_error());
}
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (xcmTraceOn()) {
        if (index < 32) _tFbufMask |= (1u << index);
        _tFbytesSlot = (uint32_t)index;
        _tFbytesLen = length;
        memset(_tFbytesHead, 0, sizeof(_tFbytesHead));
        if (bytes && length) memcpy(_tFbytesHead, bytes, length < 16 ? length : 16);
    }
    if (_handle) xm2v_render_encoder_set_fragment_bytes(_handle, bytes, length, (uint32_t)index);
}
- (void)setFragmentTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vTexture *th = nullptr;
    if (texture && [texture isKindOfClass:[XcmTexture class]]) {
        [_cmdBuf retainResource:texture];
        [(XcmTexture *)texture syncFromIOSurfaceIfNeeded];
        th = [(XcmTexture *)texture ensureHandle];
    }
    if (xcmTraceOn() && index < 32) { if (th) _tFtexMask |= (1u << index); else _tFtexMask &= ~(1u << index); }
    if (!xm2v_render_encoder_set_fragment_texture(_handle, th, (uint32_t)index))
        fprintf(stderr, "XCM setFragmentTexture(%lu) FAILED: %s\n", (unsigned long)index, xm2v_last_error());
}
- (void)setFragmentTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setFragmentTexture:textures[i] atIndex:range.location + i];
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vSampler *sh = nullptr;
    if (sampler && [(id)sampler isKindOfClass:[XcmSampler class]]) {
        [_cmdBuf retainResource:sampler];
        sh = ((XcmSampler *)sampler)->_handle;
    }
    if (xcmTraceOn() && index < 32) { if (sh) _tFsampMask |= (1u << index); else _tFsampMask &= ~(1u << index); }
    xm2v_render_encoder_set_fragment_sampler(_handle, sh, (uint32_t)index);
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setFragmentSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setFragmentTexture:(id<MTLTexture>)texture atTextureIndex:(NSUInteger)texIdx
              samplerState:(id<MTLSamplerState>)sampler atSamplerIndex:(NSUInteger)sampIdx {
    [self setFragmentTexture:texture atIndex:texIdx];
    [self setFragmentSamplerState:sampler atIndex:sampIdx];
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vSampler *sh = nullptr;
    if (sampler && [(id)sampler isKindOfClass:[XcmSampler class]]) {
        [_cmdBuf retainResource:sampler];
        sh = ((XcmSampler *)sampler)->_handle;
    }
    if (xcmTraceOn() && index < 32) { if (sh) _tFsampMask |= (1u << index); else _tFsampMask &= ~(1u << index); }
    xm2v_render_encoder_set_fragment_sampler_lod(_handle, sh, lodMin, lodMax, (uint32_t)index);
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vSampler *sh = nullptr;
    if (sampler && [(id)sampler isKindOfClass:[XcmSampler class]]) {
        [_cmdBuf retainResource:sampler];
        sh = ((XcmSampler *)sampler)->_handle;
    }
    xm2v_render_encoder_set_vertex_sampler_lod(_handle, sh, lodMin, lodMax, (uint32_t)index);
}
- (void)setFragmentTexture:(id<MTLTexture>)texture atTextureIndex:(NSUInteger)texIdx
              samplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax
            atSamplerIndex:(NSUInteger)sampIdx {
    [self setFragmentTexture:texture atIndex:texIdx];
    [self setFragmentSamplerState:sampler lodMinClamp:lodMin lodMaxClamp:lodMax atIndex:sampIdx];
}
- (void)setVertexTexture:(id<MTLTexture>)texture atTextureIndex:(NSUInteger)texIdx
            samplerState:(id<MTLSamplerState>)sampler atSamplerIndex:(NSUInteger)sampIdx {
    [self setVertexTexture:texture atIndex:texIdx];
    [self setVertexSamplerState:sampler atIndex:sampIdx];
}
- (void)setVertexTexture:(id<MTLTexture>)texture atTextureIndex:(NSUInteger)texIdx
            samplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax
          atSamplerIndex:(NSUInteger)sampIdx {
    [self setVertexTexture:texture atIndex:texIdx];
    [self setVertexSamplerState:sampler lodMinClamp:lodMin lodMaxClamp:lodMax atIndex:sampIdx];
}
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    id b = _vbufs[@(index)]; if (b) [self setVertexBuffer:b offset:offset atIndex:index];
}
- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    id b = _fbufs[@(index)]; if (b) [self setFragmentBuffer:b offset:offset atIndex:index];
}
- (void)setVertexBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setVertexBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setFragmentBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setFragmentBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setVertexTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setVertexTexture:textures[i] atIndex:range.location + i];
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setVertexSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count {
    if (count == 1) { [self setViewport:viewports[0]]; return; }
    static_assert(sizeof(MTLViewport) == sizeof(Xm2vViewport), "MTLViewport is six doubles");
    if (_handle && !xm2v_render_encoder_set_viewports(_handle, (const Xm2vViewport *)viewports, count))
        fprintf(stderr, "XCM setViewports(%lu) FAILED: %s\n", (unsigned long)count, xm2v_last_error());
}
- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count {
    if (count == 1) { [self setScissorRect:rects[0]]; return; }
    static_assert(sizeof(MTLScissorRect) == sizeof(Xm2vScissorRect), "MTLScissorRect is four words");
    if (_handle && !xm2v_render_encoder_set_scissor_rects(_handle, (const Xm2vScissorRect *)rects, count))
        fprintf(stderr, "XCM setScissorRects(%lu) FAILED: %s\n", (unsigned long)count, xm2v_last_error());
}
// State the CPU backend keeps at its defaults (fill, clip, bias, blend constant, stencil reference) and residency hints.
- (void)setTriangleFillMode:(MTLTriangleFillMode)mode {
    if (_handle && !xm2v_render_encoder_set_triangle_fill_mode(_handle, (uint64_t)mode))
        fprintf(stderr, "XCM setTriangleFillMode(%lu) FAILED: %s\n", (unsigned long)mode, xm2v_last_error());
}
- (void)setDepthClipMode:(MTLDepthClipMode)mode {
    if (_handle && !xm2v_render_encoder_set_depth_clip_mode(_handle, (uint64_t)mode))
        fprintf(stderr, "XCM setDepthClipMode(%lu) FAILED: %s\n", (unsigned long)mode, xm2v_last_error());
}
- (void)setDepthBias:(float)b slopeScale:(float)s clamp:(float)c {
    if (_handle && !xm2v_render_encoder_set_depth_bias(_handle, b, s, c))
        fprintf(stderr, "XCM setDepthBias FAILED: %s\n", xm2v_last_error());
}
- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)index {
    if (_handle && !xm2v_render_encoder_set_color_store_action(_handle, (uint64_t)action, index))
        fprintf(stderr, "XCM setColorStoreAction(%lu, %lu) FAILED: %s\n", (unsigned long)action, (unsigned long)index, xm2v_last_error());
}
- (void)setDepthStoreAction:(MTLStoreAction)action {
    if (_handle && !xm2v_render_encoder_set_depth_store_action(_handle, (uint64_t)action))
        fprintf(stderr, "XCM setDepthStoreAction(%lu) FAILED: %s\n", (unsigned long)action, xm2v_last_error());
}
- (void)setStencilStoreAction:(MTLStoreAction)action {
    if (_handle && !xm2v_render_encoder_set_stencil_store_action(_handle, (uint64_t)action))
        fprintf(stderr, "XCM setStencilStoreAction(%lu) FAILED: %s\n", (unsigned long)action, xm2v_last_error());
}
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType indirectBuffer:(id<MTLBuffer>)indirectBuffer
  indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (!_handle || !_hasPipeline || ![(id)indirectBuffer isKindOfClass:[XcmBuffer class]]) return;
    [_cmdBuf retainResource:indirectBuffer];
    if (!xm2v_render_encoder_draw_primitives_indirect(_handle, (uint64_t)primitiveType, [(XcmBuffer *)indirectBuffer ensureHandle],
                                                      indirectBufferOffset))
        fprintf(stderr, "XCM drawPrimitives(indirect) FAILED: %s\n", xm2v_last_error());
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)indexBufferOffset
               indirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (!_handle || !_hasPipeline || ![(id)indexBuffer isKindOfClass:[XcmBuffer class]] ||
        ![(id)indirectBuffer isKindOfClass:[XcmBuffer class]]) return;
    [_cmdBuf retainResource:indexBuffer]; [_cmdBuf retainResource:indirectBuffer];
    if (!xm2v_render_encoder_draw_indexed_primitives_indirect(_handle, (uint64_t)primitiveType, (uint64_t)indexType,
            [(XcmBuffer *)indexBuffer ensureHandle], indexBufferOffset, [(XcmBuffer *)indirectBuffer ensureHandle], indirectBufferOffset))
        fprintf(stderr, "XCM drawIndexedPrimitives(indirect) FAILED: %s\n", xm2v_last_error());
}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
    if (_handle) xm2v_render_encoder_set_blend_color(_handle, r, g, b, a);
}
- (void)setStencilReferenceValue:(uint32_t)v {
    if (_handle) xm2v_render_encoder_set_stencil_reference_values(_handle, v, v);
}
- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b {
    if (_handle) xm2v_render_encoder_set_stencil_reference_values(_handle, f, b);
}
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset {
    if (_handle && !xm2v_render_encoder_set_visibility_result_mode(_handle, (uint64_t)mode, offset))
        fprintf(stderr, "XCM setVisibilityResultMode(%lu, %lu) FAILED: %s\n", (unsigned long)mode, (unsigned long)offset, xm2v_last_error());
}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u stages:(MTLRenderStages)st {
    if (!_handle || !r) return;
    [_cmdBuf retainResource:r];
    if ([r isKindOfClass:[XcmBuffer class]]) {
        xm2v_render_encoder_use_buffer(_handle, [(XcmBuffer *)r ensureHandle], (uint64_t)u, (uint64_t)st);
    } else if ([r isKindOfClass:[XcmTexture class]]) {
        XcmTexture *xt = (XcmTexture *)r;
        if (u & (MTLResourceUsageRead | MTLResourceUsageSample)) [xt syncFromIOSurfaceIfNeeded];
        if ((u & MTLResourceUsageWrite) && xt->_iosurface) [_cmdBuf markDirtyIOSurfaceTexture:xt];
        xm2v_render_encoder_use_texture(_handle, [xt ensureHandle], (uint64_t)u, (uint64_t)st);
    }
}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u {
    [self useResource:r usage:u stages:(MTLRenderStageVertex | MTLRenderStageFragment)];
}
- (void)useResources:(const id<MTLResource> *)r count:(NSUInteger)n usage:(MTLResourceUsage)u stages:(MTLRenderStages)st {
    for (NSUInteger i = 0; i < n; i++) [self useResource:r[i] usage:u stages:st];
}
- (void)useResources:(const id<MTLResource> *)r count:(NSUInteger)n usage:(MTLResourceUsage)u {
    [self useResources:r count:n usage:u stages:(MTLRenderStageVertex | MTLRenderStageFragment)];
}
- (void)useHeap:(id<MTLHeap>)h { (void)h; }
- (void)useHeap:(id<MTLHeap>)h stages:(MTLRenderStages)st { (void)h; (void)st; }
- (void)useHeaps:(const id<MTLHeap> *)h count:(NSUInteger)n { (void)h; (void)n; }
- (void)useHeaps:(const id<MTLHeap> *)h count:(NSUInteger)n stages:(MTLRenderStages)st { (void)h; (void)n; (void)st; }
- (void)textureBarrier {
    if (_handle) {
        xm2v_render_encoder_memory_barrier_with_scope(
            _handle, (uint64_t)MTLBarrierScopeRenderTargets,
            (uint64_t)MTLRenderStageFragment, (uint64_t)MTLRenderStageFragment);
    }
}
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
    if (_handle && scope && after && before) {
        xm2v_render_encoder_memory_barrier_with_scope(_handle, (uint64_t)scope, (uint64_t)after, (uint64_t)before);
    }
}
- (void)memoryBarrierWithResources:(const id<MTLResource> *)resources count:(NSUInteger)count afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
    if (!_handle || !resources || !count || !after || !before) return;
    MTLBarrierScope scope = 0;
    for (NSUInteger i = 0; i < count; i++) {
        id r = resources[i];
        if ([r isKindOfClass:[XcmBuffer class]]) scope |= MTLBarrierScopeBuffers;
        else if ([r isKindOfClass:[XcmTexture class]]) scope |= (MTLBarrierScopeTextures | MTLBarrierScopeRenderTargets);
    }
    if (!scope) scope = MTLBarrierScopeBuffers | MTLBarrierScopeTextures | MTLBarrierScopeRenderTargets;
    xm2v_render_encoder_memory_barrier_with_scope(_handle, (uint64_t)scope, (uint64_t)after, (uint64_t)before);
}
- (void)_traceDraw:(const char *)kind prim:(MTLPrimitiveType)prim start:(NSUInteger)start count:(NSUInteger)count inst:(NSUInteger)inst {
    if (!xcmTraceOn()) return;
    char fbHex[40] = "-";
    if (_tFbytesLen > 0) {
        size_t n = _tFbytesLen < 16 ? _tFbytesLen : 16;
        char *p = fbHex;
        for (size_t i = 0; i < n; i++) p += snprintf(p, 4, "%02x", _tFbytesHead[i]);
    }
    fprintf(stderr, "XCM %s(prim=%lu start=%lu cnt=%lu inst=%lu pso=%s/%s blend=%d mask=0x%llx vb=0x%x fb=0x%x ft=0x%x fs=0x%x fbytes[%u]=%lu:%s vp=%.0f,%.0f,%.0fx%.0f sc=%lu,%lu,%lux%lu)\n",
            kind, (unsigned long)prim, (unsigned long)start, (unsigned long)count, (unsigned long)inst,
            _curPso && _curPso->_vName ? _curPso->_vName.UTF8String : "?",
            _curPso && _curPso->_fName ? _curPso->_fName.UTF8String : "?",
            _curPso ? (int)_curPso->_blendEnabled : -1,
            _curPso ? (unsigned long long)_curPso->_writeMask : 0ull,
            _tVbufMask, _tFbufMask, _tFtexMask, _tFsampMask,
            _tFbytesSlot, (unsigned long)_tFbytesLen, fbHex,
            _tHasVp ? _tVp.originX : -1.0, _tHasVp ? _tVp.originY : -1.0,
            _tHasVp ? _tVp.width : 0.0, _tHasVp ? _tVp.height : 0.0,
            _tHasScissor ? (unsigned long)_tScissor.x : 0ul,
            _tHasScissor ? (unsigned long)_tScissor.y : 0ul,
            _tHasScissor ? (unsigned long)_tScissor.width : 0ul,
            _tHasScissor ? (unsigned long)_tScissor.height : 0ul);
}
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount instanceCount:(NSUInteger)instanceCount
          baseInstance:(NSUInteger)baseInstance {
    if (_handle && _hasPipeline) {
        [self _traceDraw:"draw" prim:primitiveType start:vertexStart count:vertexCount inst:instanceCount];
        bool ok = xm2v_render_encoder_draw_primitives(_handle, (uint64_t)primitiveType, vertexStart, vertexCount, instanceCount, baseInstance);
        if (!ok) fprintf(stderr, "XCM drawPrimitives FAILED: %s\n", xm2v_last_error());
    }
}
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType vertexStart:(NSUInteger)vertexStart vertexCount:(NSUInteger)vertexCount {
    [self drawPrimitives:primitiveType vertexStart:vertexStart vertexCount:vertexCount instanceCount:1 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset instanceCount:(NSUInteger)instanceCount
                   baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)baseInstance {
    if (!_handle || !_hasPipeline || !indexBuffer || ![(id)indexBuffer isKindOfClass:[XcmBuffer class]]) return;
    [self _traceDraw:"drawIdx" prim:primitiveType start:indexBufferOffset count:indexCount inst:instanceCount];
    [_cmdBuf retainResource:indexBuffer];
    bool ok = xm2v_render_encoder_draw_indexed_primitives(_handle, (uint64_t)primitiveType, indexCount, (uint64_t)indexType,
        [(XcmBuffer *)indexBuffer ensureHandle], indexBufferOffset, instanceCount, baseVertex, baseInstance);
    if (!ok) fprintf(stderr, "XCM drawIndexedPrimitives FAILED: %s\n", xm2v_last_error());
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset {
    [self drawIndexedPrimitives:primitiveType indexCount:indexCount indexType:indexType
                    indexBuffer:indexBuffer indexBufferOffset:indexBufferOffset
                  instanceCount:1 baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset instanceCount:(NSUInteger)instanceCount {
    [self drawIndexedPrimitives:primitiveType indexCount:indexCount indexType:indexType
                    indexBuffer:indexBuffer indexBufferOffset:indexBufferOffset
                  instanceCount:instanceCount baseVertex:0 baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount instanceCount:(NSUInteger)instanceCount {
    [self drawPrimitives:primitiveType vertexStart:vertexStart vertexCount:vertexCount instanceCount:instanceCount baseInstance:0];
}
- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages {
    if (!_handle || !fence || ![(id)fence isKindOfClass:[XcmFence class]]) return;
    [_cmdBuf retainResource:fence];
    xm2v_render_encoder_update_fence(_handle, ((XcmFence *)fence)->_handle, (uint64_t)stages);
}
- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages {
    if (!_handle || !fence || ![(id)fence isKindOfClass:[XcmFence class]]) return;
    [_cmdBuf retainResource:fence];
    xm2v_render_encoder_wait_fence(_handle, ((XcmFence *)fence)->_handle, (uint64_t)stages);
}
- (void)endEncoding {
    if (_handle) {
        bool ok = xm2v_render_encoder_end(_handle);
        if (!ok) fprintf(stderr, "XCM render endEncoding FAILED: %s\n", xm2v_last_error());
        _handle = nullptr;
    }
    [_retained removeAllObjects];
}
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }
@end

@interface XcmBlitEncoder : XcmObject {
@public
    Xm2vBlitEncoder *_handle;
    id _device;
    XcmCommandBuffer *_cmdBuf;
    NSMutableArray *_retained;
}
- (instancetype)initWithHandle:(Xm2vBlitEncoder *)h device:(id)dev commandBuffer:(XcmCommandBuffer *)cb;
@end

@implementation XcmBlitEncoder
- (instancetype)initWithHandle:(Xm2vBlitEncoder *)h device:(id)dev commandBuffer:(XcmCommandBuffer *)cb {
    if ((self = [super init])) { _handle = h; _device = dev; _cmdBuf = cb; _retained = [NSMutableArray array]; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_blit_encoder_end(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff
              toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dstOff size:(NSUInteger)size {
    if (!_handle || !src || !dst || ![(id)src isKindOfClass:[XcmBuffer class]] || ![(id)dst isKindOfClass:[XcmBuffer class]]) return;
    [_cmdBuf retainResource:src]; [_cmdBuf retainResource:dst];
    xm2v_blit_encoder_copy_buffer_to_buffer(_handle, [(XcmBuffer *)src ensureHandle], srcOff, [(XcmBuffer *)dst ensureHandle], dstOff, size);
}
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff
     sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi
            sourceSize:(MTLSize)sz toTexture:(id<MTLTexture>)dst
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin {
    [self copyFromBuffer:src sourceOffset:srcOff sourceBytesPerRow:bpr sourceBytesPerImage:bpi sourceSize:sz toTexture:dst
        destinationSlice:slice destinationLevel:level destinationOrigin:origin options:MTLBlitOptionNone];
}
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff
     sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi
            sourceSize:(MTLSize)sz toTexture:(id<MTLTexture>)dst
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin
               options:(MTLBlitOption)options {
    if (!_handle || !src || !dst || ![(id)src isKindOfClass:[XcmBuffer class]] || ![(id)dst isKindOfClass:[XcmTexture class]]) return;
    [_cmdBuf retainResource:src]; [_cmdBuf retainResource:dst];
    if (((XcmTexture *)dst)->_iosurface) {
        [(XcmTexture *)dst syncFromIOSurfaceIfNeeded];   // the copy may cover a part; the write-back covers all
        [_cmdBuf markDirtyIOSurfaceTexture:(XcmTexture *)dst];
    }
    xm2v_blit_encoder_copy_buffer_to_texture(_handle, [(XcmBuffer *)src ensureHandle], srcOff, bpr, bpi,
        sz.width, sz.height, sz.depth, [(XcmTexture *)dst ensureHandle], slice, level, origin.x, origin.y, origin.z, options);
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)sz toBuffer:(id<MTLBuffer>)dst
      destinationOffset:(NSUInteger)dstOff destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi {
    [self copyFromTexture:src sourceSlice:slice sourceLevel:level sourceOrigin:origin sourceSize:sz toBuffer:dst
        destinationOffset:dstOff destinationBytesPerRow:bpr destinationBytesPerImage:bpi options:MTLBlitOptionNone];
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)sz toBuffer:(id<MTLBuffer>)dst
      destinationOffset:(NSUInteger)dstOff destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi
                options:(MTLBlitOption)options {
    if (!_handle || !src || !dst || ![(id)src isKindOfClass:[XcmTexture class]] || ![(id)dst isKindOfClass:[XcmBuffer class]]) return;
    [_cmdBuf retainResource:src]; [_cmdBuf retainResource:dst];
    [(XcmTexture *)src syncFromIOSurfaceIfNeeded];
    xm2v_blit_encoder_copy_texture_to_buffer(_handle, [(XcmTexture *)src ensureHandle], slice, level,
        origin.x, origin.y, origin.z, sz.width, sz.height, sz.depth, [(XcmBuffer *)dst ensureHandle], dstOff, bpr, bpi, options);
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl
           sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz toTexture:(id<MTLTexture>)dst
       destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)do_ {
    if (!_handle || !src || !dst || ![(id)src isKindOfClass:[XcmTexture class]] || ![(id)dst isKindOfClass:[XcmTexture class]]) return;
    [_cmdBuf retainResource:src]; [_cmdBuf retainResource:dst];
    [(XcmTexture *)src syncFromIOSurfaceIfNeeded];
    if (((XcmTexture *)dst)->_iosurface) {
        [(XcmTexture *)dst syncFromIOSurfaceIfNeeded];   // the copy may cover a part; the write-back covers all
        [_cmdBuf markDirtyIOSurfaceTexture:(XcmTexture *)dst];
    }
    xm2v_blit_encoder_copy_texture_to_texture(_handle, [(XcmTexture *)src ensureHandle], ss, sl,
        so.x, so.y, so.z, sz.width, sz.height, sz.depth, [(XcmTexture *)dst ensureHandle], ds, dl, do_.x, do_.y, do_.z);
}
// Source and destination of a texture copy
- (BOOL)copyTakes:(id<MTLTexture>)src to:(id<MTLTexture>)dst {
    if (!_handle || !src || !dst || ![(id)src isKindOfClass:[XcmTexture class]] || ![(id)dst isKindOfClass:[XcmTexture class]]) return NO;
    [_cmdBuf retainResource:src]; [_cmdBuf retainResource:dst];
    [(XcmTexture *)src syncFromIOSurfaceIfNeeded];
    if (((XcmTexture *)dst)->_iosurface) {
        [(XcmTexture *)dst syncFromIOSurfaceIfNeeded];   // the copy may cover a part; the write-back covers all
        [_cmdBuf markDirtyIOSurfaceTexture:(XcmTexture *)dst];
    }
    return YES;
}
- (void)copyFromTexture:(id<MTLTexture>)src toTexture:(id<MTLTexture>)dst {
    if (![self copyTakes:src to:dst]) return;
    xm2v_blit_encoder_copy_texture(_handle, [(XcmTexture *)src ensureHandle], [(XcmTexture *)dst ensureHandle]);
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl
              toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl
             sliceCount:(NSUInteger)sliceCount levelCount:(NSUInteger)levelCount {
    if (![self copyTakes:src to:dst]) return;
    xm2v_blit_encoder_copy_texture_slices(_handle, [(XcmTexture *)src ensureHandle], ss, sl, [(XcmTexture *)dst ensureHandle], ds, dl,
        sliceCount, levelCount);
}
// Hints about who reads a texture next: the contents stay what they are
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture {
    if (!_handle || !texture || ![(id)texture isKindOfClass:[XcmTexture class]]) return;
    [_cmdBuf retainResource:texture];
    xm2v_blit_encoder_optimize_contents(_handle, [(XcmTexture *)texture ensureHandle], true);
}
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    if (!_handle || !texture || ![(id)texture isKindOfClass:[XcmTexture class]]) return;
    [_cmdBuf retainResource:texture];
    xm2v_blit_encoder_optimize_contents_slice_level(_handle, [(XcmTexture *)texture ensureHandle], slice, level, true);
}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture {
    if (!_handle || !texture || ![(id)texture isKindOfClass:[XcmTexture class]]) return;
    [_cmdBuf retainResource:texture];
    xm2v_blit_encoder_optimize_contents(_handle, [(XcmTexture *)texture ensureHandle], false);
}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    if (!_handle || !texture || ![(id)texture isKindOfClass:[XcmTexture class]]) return;
    [_cmdBuf retainResource:texture];
    xm2v_blit_encoder_optimize_contents_slice_level(_handle, [(XcmTexture *)texture ensureHandle], slice, level, false);
}
- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value {
    if (!_handle || !buffer || ![(id)buffer isKindOfClass:[XcmBuffer class]]) return;
    [_cmdBuf retainResource:buffer];
    xm2v_blit_encoder_fill_buffer(_handle, [(XcmBuffer *)buffer ensureHandle], range.location, range.length, value);
}
- (void)generateMipmapsForTexture:(id<MTLTexture>)texture {
    if (!_handle || !texture || ![(id)texture isKindOfClass:[XcmTexture class]]) return;
    [_cmdBuf retainResource:texture];
    [(XcmTexture *)texture syncFromIOSurfaceIfNeeded];
    xm2v_blit_encoder_generate_mipmaps(_handle, [(XcmTexture *)texture ensureHandle]);
}
- (void)synchronizeResource:(id<MTLResource>)resource {
    if (!_handle || !resource) return;
    [_cmdBuf retainResource:resource];
    if ([resource isKindOfClass:[XcmBuffer class]])
        xm2v_blit_encoder_synchronize_buffer(_handle, [(XcmBuffer *)resource ensureHandle]);
    else if ([resource isKindOfClass:[XcmTexture class]])
        xm2v_blit_encoder_synchronize_texture(_handle, [(XcmTexture *)resource ensureHandle]);
}
- (void)synchronizeTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    if (!_handle || !texture || ![(id)texture isKindOfClass:[XcmTexture class]]) return;
    [_cmdBuf retainResource:texture];
    xm2v_blit_encoder_synchronize_texture_slice_level(_handle, [(XcmTexture *)texture ensureHandle], slice, level);
}
- (void)updateFence:(id<MTLFence>)fence {
    if (!_handle || !fence || ![(id)fence isKindOfClass:[XcmFence class]]) return;
    [_cmdBuf retainResource:fence];
    xm2v_blit_encoder_update_fence(_handle, ((XcmFence *)fence)->_handle);
}
- (void)waitForFence:(id<MTLFence>)fence {
    if (!_handle || !fence || ![(id)fence isKindOfClass:[XcmFence class]]) return;
    [_cmdBuf retainResource:fence];
    xm2v_blit_encoder_wait_fence(_handle, ((XcmFence *)fence)->_handle);
}
- (void)endEncoding {
    if (_handle) { xm2v_blit_encoder_end(_handle); _handle = nullptr; }
    [_retained removeAllObjects];
}
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }
@end

/* ======================== CommandBuffer & Queue ======================== */

// The last two committed command buffers for non-direct SHM display surfaces, pure-offscreen, and swapchain depth-2 pipelining.
static std::mutex gDisplayFrameLock;
static XcmCommandBuffer *gDisplayLast, *gDisplayPrevious;
static XcmCommandBuffer *gOffscreenLast, *gOffscreenPrevious;
static XcmCommandBuffer *gSwapchainLast, *gSwapchainPrevious;

static BOOL xcmCommandBufferFlushedIOSurfaces(id cmdBuf) {
    if (![cmdBuf isKindOfClass:[XcmCommandBuffer class]]) return YES;
    XcmCommandBuffer *cb = (XcmCommandBuffer *)cmdBuf;
    @synchronized(cb) { return cb->_iosurfaceFlushed; }
}

@implementation XcmCommandBuffer
- (instancetype)initWithHandle:(Xm2vCommandBuffer *)h device:(id)dev queue:(id)q {
    if ((self = [super init])) {
        _handle = h;
        _device = dev;
        _queue = q;
        _scheduledHandlers = [NSMutableArray array];
        _completedHandlers = [NSMutableArray array];
        _dirtyIOSurfaceTextures = [NSMutableArray array];
        _retainedResources = [NSMutableSet set];
        _handlersGroup = dispatch_group_create();
        _scheduledGroup = dispatch_group_create();
        _waitGroup = dispatch_group_create();
    }
    return self;
}
- (void)dealloc {
    [self _releaseRetainedResourcesOnce];
    if (_handle) { xm2v_command_buffer_release(_handle); _handle = nullptr; }
}
- (void)retainResource:(id)obj {
    if (!obj) return;
    @synchronized(self) {
        if (!_retainedReleased && ![_retainedResources containsObject:obj]) {
            [_retainedResources addObject:obj];
            if ([obj isKindOfClass:[XcmBuffer class]]) {
                ((XcmBuffer *)obj)->_inFlightCount.fetch_add(1, std::memory_order_acq_rel);
            } else if ([obj isKindOfClass:[XcmTexture class]]) {
                XcmTexture *xt = (XcmTexture *)obj;
                xt->_inFlightCount.fetch_add(1, std::memory_order_acq_rel);
                if (xt->_parentTex) xt->_parentTex->_inFlightCount.fetch_add(1, std::memory_order_acq_rel);
            }
        }
    }
}
- (void)markDirtyIOSurfaceTexture:(XcmTexture *)tex {
    if (!tex || !tex->_iosurface) return;
    BOOL added = NO;
    @synchronized(self) {
        if (!_iosurfaceFlushed && ![_dirtyIOSurfaceTextures containsObject:tex]) {
            [_dirtyIOSurfaceTextures addObject:tex];
            added = YES;
        }
    }
    if (added) xcmRecordIOSurfaceWriter(tex->_iosurface, self, tex);
}
- (id<MTLDevice>)device { return _device; }
- (id<MTLCommandQueue>)commandQueue { return _queue; }
- (BOOL)retainedReferences { return YES; }
- (NSUInteger)protectionOptions { return _protectionOptions; }
- (void)setProtectionOptions:(NSUInteger)opts { _protectionOptions = opts; }
- (CFTimeInterval)GPUStartTime { return 0.0; }
- (CFTimeInterval)GPUEndTime { return 0.0; }
- (CFTimeInterval)kernelStartTime { return 0.0; }
- (CFTimeInterval)kernelEndTime { return 0.0; }
- (MTLCommandBufferStatus)status {
    return _handle ? (MTLCommandBufferStatus)xm2v_command_buffer_status(_handle) : MTLCommandBufferStatusError;
}
- (NSError *)error {
    if (self.status == MTLCommandBufferStatusError) {
        // This command buffer's own text. Not xcmError: it prefers the thread's last bridge error, which is whatever
        // call failed last on this thread (a function a library does not have, long ago), not this failure.
        char buf[512] = {};
        NSString *text = nil;
        if (_handle && xm2v_command_buffer_error(_handle, buf, sizeof(buf)) > 0) {
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: command buffer error (cb=%p): %{public}s", (__bridge void *)self, buf);
            text = [NSString stringWithUTF8String:buf];
        }
        return [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
                               userInfo:@{NSLocalizedDescriptionKey: text ?: @"Command buffer failed"}];
    }
    return nil;
}
- (void)enqueue {}
- (void)addScheduledHandler:(MTLCommandBufferHandler)block {
    if (!block) return;
    @synchronized(self) {
        if (!_scheduledFired) [_scheduledHandlers addObject:[block copy]];
    }
}
- (void)addCompletedHandler:(MTLCommandBufferHandler)block {
    if (!block) return;
    @synchronized(self) {
        if (!_handlersFired) [_completedHandlers addObject:[block copy]];
    }
}
- (void)_waitHandleOnce {
    BOOL doWait = NO;
    @synchronized(self) {
        if (!_waitClaimed) {
            _waitClaimed = YES;
            doWait = YES;
            dispatch_group_enter(_waitGroup);
        }
    }
    if (doWait) {
        if (_handle) {
            bool wok = xm2v_command_buffer_wait_until_completed(_handle, 0);
            if (!wok || xcmTraceOn()) {
                uint32_t st = xm2v_command_buffer_status(_handle);
                char ebuf[256] = {};
                if (!wok) xm2v_command_buffer_error(_handle, ebuf, sizeof(ebuf));
                fprintf(stderr, "XCM cb-done cb=%p wok=%d status=%u err=%s\n",
                        (__bridge void *)self, wok, st, ebuf[0] ? ebuf : (wok ? "ok" : xm2v_last_error()));
            }
        }
        dispatch_group_leave(_waitGroup);
    } else {
        dispatch_group_wait(_waitGroup, DISPATCH_TIME_FOREVER);
    }
}
- (void)_flushIOSurfacesOnce {
    @synchronized(self) {
        if (_iosurfaceFlushed) return;
        _iosurfaceFlushed = YES;
        for (XcmTexture *tex in _dirtyIOSurfaceTextures) {
            if (_directMarkedTextures && [_directMarkedTextures containsObject:tex]) {
                continue;
            }
            uint32_t sid = tex->_iosurface ? IOSurfaceGetID(tex->_iosurface) : 0;
            if (!xcmIsCompositorProcess() &&
                tex->_sharedIOSurface && !tex->_iosurfaceIsYCbCrBacking && sid &&
                !xcmIsDisplaySurface(sid)) {
                if (Xm2vDevice *dev = xcmDeviceHandle()) {
                    uint64_t q = xm2v_iosurface_query(dev, sid, (uint32_t)tex->_iosurfacePlane);
                    if ((q & 4ULL) != 0) {
                        uint32_t curSeed = IOSurfaceGetSeed(tex->_iosurface);
                        @synchronized(tex) {
                            tex->_iosurfaceSeed = curSeed;
                            tex->_iosurfaceSyncedIn = YES;
                        }
                        if (_displayOnly) [tex displayWriteDone];
                        continue;
                    }
                }
            }
            [tex syncToIOSurface];
            if (_displayOnly) [tex displayWriteDone];
        }
        [_dirtyIOSurfaceTextures removeAllObjects];
        [_directMarkedTextures removeAllObjects];
    }
}
- (void)_fireScheduledHandlersOnce {
    NSArray<MTLCommandBufferHandler> *sched = nil;
    BOOL shouldRun = NO;
    @synchronized(self) {
        if (!_scheduledFired) {
            _scheduledFired = YES;
            sched = [_scheduledHandlers copy];
            [_scheduledHandlers removeAllObjects];
            if (sched.count) {
                shouldRun = YES;
                _scheduledThread = pthread_self();
                dispatch_group_enter(_scheduledGroup);
            }
        }
    }
    if (shouldRun) {
        for (MTLCommandBufferHandler h in sched) h((id<MTLCommandBuffer>)self);
        @synchronized(self) {
            _scheduledThread = nullptr;
        }
        dispatch_group_leave(_scheduledGroup);
    } else {
        BOOL isSameThread = NO;
        @synchronized(self) {
            isSameThread = (_scheduledThread != nullptr && pthread_equal(_scheduledThread, pthread_self()) != 0);
        }
        if (!isSameThread) {
            dispatch_group_wait(_scheduledGroup, DISPATCH_TIME_FOREVER);
        }
    }
}
- (void)_fireCompletedHandlersOnce {
    [self _fireScheduledHandlersOnce];
    NSArray<MTLCommandBufferHandler> *comp = nil;
    BOOL shouldRun = NO;
    @synchronized(self) {
        if (!_handlersFired) {
            _handlersFired = YES;
            comp = [_completedHandlers copy];
            [_completedHandlers removeAllObjects];
            if (comp.count) {
                shouldRun = YES;
                _handlersThread = pthread_self();
                dispatch_group_enter(_handlersGroup);
            }
        }
    }
    if (shouldRun) {
        for (MTLCommandBufferHandler h in comp) h((id<MTLCommandBuffer>)self);
        @synchronized(self) {
            _handlersThread = nullptr;
        }
        dispatch_group_leave(_handlersGroup);
    } else {
        BOOL isSameThread = NO;
        @synchronized(self) {
            isSameThread = (_handlersThread != nullptr && pthread_equal(_handlersThread, pthread_self()) != 0);
        }
        if (!isSameThread) {
            dispatch_group_wait(_handlersGroup, DISPATCH_TIME_FOREVER);
        }
    }
}
- (void)_releaseRetainedResourcesOnce {
    NSSet *toRelease = nil;
    @synchronized(self) {
        if (_retainedReleased) return;
        _retainedReleased = YES;
        toRelease = [_retainedResources copy];
        [_retainedResources removeAllObjects];
    }
    if (toRelease.count && _handle &&
        (MTLCommandBufferStatus)xm2v_command_buffer_status(_handle) == MTLCommandBufferStatusError) {
        char ebuf[256] = {};
        if (xm2v_command_buffer_error(_handle, ebuf, sizeof(ebuf)) > 0 &&
            (strstr(ebuf, "GpuHang") || strstr(ebuf, "DeviceLost"))) {
            // Driver may still be executing in-flight draws on a parked device; keep resources alive
            // rather than running fallback deallocators or freeing backing memory under lavapipe.
            static NSMutableArray *gParkedResources;
            static dispatch_once_t once;
            dispatch_once(&once, ^{ gParkedResources = [NSMutableArray array]; });
            @synchronized(gParkedResources) { [gParkedResources addObjectsFromArray:toRelease.allObjects]; }
            return;
        }
    }
    for (id obj in toRelease) {
        if ([obj isKindOfClass:[XcmBuffer class]]) {
            ((XcmBuffer *)obj)->_inFlightCount.fetch_sub(1, std::memory_order_acq_rel);
        } else if ([obj isKindOfClass:[XcmTexture class]]) {
            XcmTexture *xt = (XcmTexture *)obj;
            xt->_inFlightCount.fetch_sub(1, std::memory_order_acq_rel);
            if (xt->_parentTex) xt->_parentTex->_inFlightCount.fetch_sub(1, std::memory_order_acq_rel);
        }
    }
}
- (void)commit {
    BOOL needsWait = NO;
    NSUInteger nSched = 0, nComp = 0, nDirty = 0, nRet = 0;
    NSSet *retSnapshot = nil;
    NSArray<XcmTexture *> *dirtySnap = nil;
    @synchronized(self) {
        if (_committed) return;
        _committed = YES;
        nSched = _scheduledHandlers.count;
        nComp = _completedHandlers.count;
        nDirty = _dirtyIOSurfaceTextures.count;
        _pureOffscreen = (nDirty == 0);
        if (nDirty) dirtySnap = [_dirtyIOSurfaceTextures copy];
        _displayOnly = nDirty > 0;
        for (XcmTexture *tex in _dirtyIOSurfaceTextures) {
            if (xcmIsDirectDisplayTexture(tex, nullptr) || ![tex displayFenced]) {
                _displayOnly = NO;
                break;
            }
        }
        if (_displayOnly) {
            for (XcmTexture *tex in _dirtyIOSurfaceTextures) [tex displayWritePending];
        }
        nRet = _retainedResources.count;
        if (nRet) retSnapshot = [_retainedResources copy];
        needsWait = (nComp || nDirty || nRet);
    }
    for (id res in retSnapshot) {
        if ([res isKindOfClass:[XcmBuffer class]]) {
            [(XcmBuffer *)res syncFromFallbackHostMemory];
        } else if ([res isKindOfClass:[XcmTexture class]]) {
            XcmBuffer *b = ((XcmTexture *)res)->_buffer;
            if (b) [b syncFromFallbackHostMemory];
        }
    }
    if (xcmTraceOn()) fprintf(stderr, "XCM commit cb=%p sched=%lu comp=%lu dirty=%lu ret=%lu\n",
                              (__bridge void *)self, (unsigned long)nSched,
                              (unsigned long)nComp, (unsigned long)nDirty, (unsigned long)nRet);
    if (_handle) {
        bool ok = xm2v_command_buffer_commit(_handle);
        if (!ok) fprintf(stderr, "XCM commit FAILED cb=%p err=%s\n", (__bridge void *)self, xm2v_last_error());
    }
    NSMutableSet<XcmTexture *> *markedDirect = nil;
    if (dirtySnap.count && _handle) {
        Xm2vDevice *dev = xcmDeviceHandle();
        if (dev) {
            for (XcmTexture *tex in dirtySnap) {
                uint32_t sid = 0;
                if (!xcmIsDirectDisplayTexture(tex, &sid)) continue;
                Xm2vTexture *th = [tex ensureHandle];
                if (!th) continue;
                uint64_t wseq = xcmNextDirectWriteSeq();
                xm2v_present_mark(_handle, dev, th, sid, wseq,
                                  (uint32_t)tex->_width, (uint32_t)tex->_height,
                                  (uint64_t)tex->_pixelFormat);
                xcmSetSurfaceWriteSeq(tex->_iosurface, wseq);
                [tex markDmaBufPresented];
                if (!markedDirect) markedDirect = [NSMutableSet setWithCapacity:dirtySnap.count];
                [markedDirect addObject:tex];
            }
        }
    }
    BOOL allDirectMarked = (markedDirect && markedDirect.count == dirtySnap.count && dirtySnap.count > 0);
    if (markedDirect) {
        @synchronized(self) {
            _directMarkedTextures = markedDirect;
            _directMarked = allDirectMarked;
            if (allDirectMarked && !nComp && !nRet) {
                _iosurfaceFlushed = YES;
                [_dirtyIOSurfaceTextures removeAllObjects];
                [_directMarkedTextures removeAllObjects];
                needsWait = NO;
            }
        }
    }
    BOOL swapchainPipeline = NO;
    if (dirtySnap.count && !allDirectMarked) {
        std::vector<XcmTexture *> sharedToMark;
        sharedToMark.reserve(dirtySnap.count);
        BOOL allSharedOrFenced = (!_displayOnly && !_pureOffscreen);
        for (XcmTexture *tex in dirtySnap) {
            if (markedDirect && [markedDirect containsObject:tex]) continue;
            uint32_t sid = tex->_iosurface ? IOSurfaceGetID(tex->_iosurface) : 0;
            if (tex->_sharedIOSurface && !tex->_iosurfaceIsYCbCrBacking && sid &&
                !xcmIsDirectDisplaySurface(sid)) {
                sharedToMark.push_back(tex);
            } else if (![tex displayFenced]) {
                allSharedOrFenced = NO;
            }
        }
        if (sharedToMark.empty())
            allSharedOrFenced = NO;
        if (!sharedToMark.empty()) {
            if (Xm2vDevice *dev = xcmDeviceHandle()) {
                for (size_t i = 0; i < sharedToMark.size(); i++) {
                    XcmTexture *tex = sharedToMark[i];
                    uint32_t sid = IOSurfaceGetID(tex->_iosurface);
                    uint32_t curSeed = IOSurfaceGetSeed(tex->_iosurface);
                    bool barrier = allSharedOrFenced || (i + 1 == sharedToMark.size());
                    if (!xm2v_iosurface_mark_gpu_seed(dev, sid, (uint32_t)tex->_iosurfacePlane, curSeed, barrier)) {
                        allSharedOrFenced = NO;
                    }
                    @synchronized(tex) {
                        tex->_iosurfaceSeed = curSeed;
                        tex->_iosurfaceSyncedIn = YES;
                    }
                }
                swapchainPipeline = allSharedOrFenced;
            }
        }
    }
    if (swapchainPipeline) {
        @synchronized(self) { _swapchainOnly = YES; }
    }
    [self _fireScheduledHandlersOnce];
    if (_displayOnly) {
        std::lock_guard<std::mutex> lk(gDisplayFrameLock);
        gDisplayPrevious = gDisplayLast;
        gDisplayLast = self;
    } else if (_pureOffscreen) {
        std::lock_guard<std::mutex> lk(gDisplayFrameLock);
        gOffscreenPrevious = gOffscreenLast;
        gOffscreenLast = self;
    } else if (swapchainPipeline) {
        std::lock_guard<std::mutex> lk(gDisplayFrameLock);
        gSwapchainPrevious = gSwapchainLast;
        gSwapchainLast = self;
    }
    if (needsWait) {
        static dispatch_queue_t waitQ;
        static dispatch_once_t once;
        dispatch_once(&once, ^{ waitQ = dispatch_queue_create("xcm.cb.wait", DISPATCH_QUEUE_CONCURRENT); });
        dispatch_async(waitQ, ^{
            [self _waitHandleOnce];
            [self _flushIOSurfacesOnce];
            [self _fireCompletedHandlersOnce];
            [self _releaseRetainedResourcesOnce];
        });
    }
}
- (void)commitAndWaitUntilSubmitted {
    [self commit];
}
// WindowServer asks this of each frame before it swaps the framebuffer.
// Direct-scanout frames use explicit write_seq + GPU sync_file fences + 3-BO backpressure on the host,
// so waitUntilScheduled returns immediately. Non-direct SHM display, pure-offscreen, and swapchain CBs
// keep depth-2 pipelining by waiting on the previous frame.
- (void)waitUntilScheduled {
    BOOL directMarked = NO, displayOnly = NO, pureOffscreen = NO, swapchainOnly = NO;
    @synchronized(self) {
        directMarked = _committed && _directMarked;
        displayOnly = _committed && _displayOnly;
        pureOffscreen = _committed && _pureOffscreen;
        swapchainOnly = _committed && _swapchainOnly;
    }
    if (directMarked) {
        [self _fireScheduledHandlersOnce];
        return;
    }
    if (displayOnly) {
        [self _fireScheduledHandlersOnce];
        XcmCommandBuffer *previous = nil;
        {
            std::lock_guard<std::mutex> lk(gDisplayFrameLock);
            if (gDisplayLast == self) previous = gDisplayPrevious;
        }
        if (previous) [previous waitUntilCompleted];
        return;
    }
    if (pureOffscreen) {
        [self _fireScheduledHandlersOnce];
        XcmCommandBuffer *previous = nil;
        {
            std::lock_guard<std::mutex> lk(gDisplayFrameLock);
            if (gOffscreenLast == self) previous = gOffscreenPrevious;
        }
        if (previous) [previous waitUntilCompleted];
        return;
    }
    if (swapchainOnly) {
        [self _fireScheduledHandlersOnce];
        XcmCommandBuffer *previous = nil;
        {
            std::lock_guard<std::mutex> lk(gDisplayFrameLock);
            if (gSwapchainLast == self) previous = gSwapchainPrevious;
        }
        if (previous) [previous waitUntilCompleted];
        return;
    }
    [self waitUntilCompleted];
}
- (void)waitUntilCompleted {
    [self _waitHandleOnce];
    [self _flushIOSurfacesOnce];
    [self _fireCompletedHandlersOnce];
    [self _releaseRetainedResourcesOnce];
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
    if (!_handle) return nil;
    Xm2vComputeEncoder *eh = xm2v_compute_encoder_new(_handle);
    if (xcmTraceOn()) fprintf(stderr, "XCM computeCommandEncoder -> %p\n", (void *)eh);
    return eh ? (id<MTLComputeCommandEncoder>)[[XcmComputeEncoder alloc] initWithHandle:eh device:_device commandBuffer:self] : nil;
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)dispatchType {
    (void)dispatchType;
    return [self computeCommandEncoder];
}
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)desc {
    if (!_handle || !desc) return nil;
    Xm2vRenderPassDesc rd = {};
    rd.color_attachment_count = 8;
    // One attachment; NO where it has no texture of this device
    auto attach = [&](MTLRenderPassAttachmentDescriptor *a, Xm2vRenderPassAttachment &out) -> BOOL {
        if (!a || !a.texture || ![a.texture isKindOfClass:[XcmTexture class]]) return NO;
        XcmTexture *xt = (XcmTexture *)a.texture;
        [self retainResource:xt];
        if (a.loadAction == MTLLoadActionLoad) [xt syncFromIOSurfaceIfNeeded];
        if (xt->_iosurface && a.storeAction != MTLStoreActionDontCare) [self markDirtyIOSurfaceTexture:xt];
        out.texture = [xt ensureHandle];
        out.level = a.level;
        out.slice = a.slice;
        out.depth_plane = a.depthPlane;
        if (a.resolveTexture && [a.resolveTexture isKindOfClass:[XcmTexture class]]) {
            XcmTexture *rt = (XcmTexture *)a.resolveTexture;
            [self retainResource:rt];
            if (rt->_iosurface) {
                [rt syncFromIOSurfaceIfNeeded];   // the pass may cover a part; the write-back covers all
                [self markDirtyIOSurfaceTexture:rt];
            }
            out.resolve_texture = [rt ensureHandle];
            out.resolve_level = a.resolveLevel;
            out.resolve_slice = a.resolveSlice;
            out.resolve_depth_plane = a.resolveDepthPlane;
        }
        out.load_action = (uint64_t)a.loadAction;
        out.store_action = (uint64_t)a.storeAction;
        out.store_action_options = (uint64_t)a.storeActionOptions;
        return YES;
    };
    for (int i = 0; i < 8; i++) {
        MTLRenderPassColorAttachmentDescriptor *ca = desc.colorAttachments[i];
        if (attach(ca, rd.color_attachments[i].at)) {
            rd.color_attachments[i].clear_r = ca.clearColor.red;
            rd.color_attachments[i].clear_g = ca.clearColor.green;
            rd.color_attachments[i].clear_b = ca.clearColor.blue;
            rd.color_attachments[i].clear_a = ca.clearColor.alpha;
        }
    }
    if (attach(desc.depthAttachment, rd.depth)) {
        rd.clear_depth = desc.depthAttachment.clearDepth;
        rd.depth_resolve_filter = (uint64_t)desc.depthAttachment.depthResolveFilter;
    }
    if (attach(desc.stencilAttachment, rd.stencil)) {
        rd.clear_stencil = desc.stencilAttachment.clearStencil;
        rd.stencil_resolve_filter = (uint64_t)desc.stencilAttachment.stencilResolveFilter;
    }
    if (desc.visibilityResultBuffer && [(id)desc.visibilityResultBuffer isKindOfClass:[XcmBuffer class]]) {
        [self retainResource:desc.visibilityResultBuffer];
        rd.visibility_result_buffer = [(XcmBuffer *)desc.visibilityResultBuffer ensureHandle];
    }
    rd.render_target_array_length = desc.renderTargetArrayLength;
    rd.render_target_width = desc.renderTargetWidth;
    rd.render_target_height = desc.renderTargetHeight;
    rd.default_raster_sample_count = desc.defaultRasterSampleCount;
    Xm2vRenderEncoder *eh = xm2v_render_encoder_new(_handle, &rd);
    if (!eh) fprintf(stderr, "XCM renderCommandEncoderWithDescriptor FAILED: %s\n", xm2v_last_error());
    if (xcmTraceOn()) {
        MTLRenderPassColorAttachmentDescriptor *ca0 = desc.colorAttachments[0];
        id t0 = ca0 ? ca0.texture : nil;
        fprintf(stderr, "XCM renderEncoder -> %p c0=%p(%lux%lu load=%lu store=%lu clear=%.2f,%.2f,%.2f,%.2f) d=%p s=%p\n",
                (void *)eh, (__bridge void *)t0,
                t0 ? (unsigned long)[t0 width] : 0ul, t0 ? (unsigned long)[t0 height] : 0ul,
                ca0 ? (unsigned long)ca0.loadAction : 0ul, ca0 ? (unsigned long)ca0.storeAction : 0ul,
                ca0 ? ca0.clearColor.red : 0.0, ca0 ? ca0.clearColor.green : 0.0,
                ca0 ? ca0.clearColor.blue : 0.0, ca0 ? ca0.clearColor.alpha : 0.0, (__bridge void *)desc.depthAttachment.texture, (__bridge void *)desc.stencilAttachment.texture);
    }
    return eh ? (id<MTLRenderCommandEncoder>)[[XcmRenderEncoder alloc] initWithHandle:eh device:_device commandBuffer:self] : nil;
}
- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
    if (!_handle) return nil;
    Xm2vBlitEncoder *eh = xm2v_blit_encoder_new(_handle);
    return eh ? (id<MTLBlitCommandEncoder>)[[XcmBlitEncoder alloc] initWithHandle:eh device:_device commandBuffer:self] : nil;
}
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!_handle || !event) return;
    [self retainResource:event];
    if ([event isKindOfClass:[XcmSharedEvent class]]) {
        if (!xm2v_command_buffer_encode_signal_shared_event(_handle, ((XcmSharedEvent *)event)->_handle, value))
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: encodeSignalEvent(shared) failed: %{public}s", xm2v_last_error() ?: "?");
    } else if ([event isKindOfClass:[XcmEvent class]]) {
        if (!xm2v_command_buffer_encode_signal_event(_handle, ((XcmEvent *)event)->_handle, value))
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: encodeSignalEvent failed: %{public}s", xm2v_last_error() ?: "?");
    }
}
- (void)encodeSignalEventScheduled:(id<MTLEvent>)event value:(uint64_t)value {
    if (!_handle || !event) return;
    [self retainResource:event];
    if ([event isKindOfClass:[XcmSharedEvent class]]) {
        xm2v_command_buffer_encode_signal_shared_event_scheduled(_handle, ((XcmSharedEvent *)event)->_handle, value);
    } else if ([event isKindOfClass:[XcmEvent class]]) {
        xm2v_command_buffer_encode_signal_event_scheduled(_handle, ((XcmEvent *)event)->_handle, value);
    }
}
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!_handle || !event) return;
    [self retainResource:event];
    if ([event isKindOfClass:[XcmSharedEvent class]]) {
        if (!xm2v_command_buffer_encode_wait_shared_event(_handle, ((XcmSharedEvent *)event)->_handle, value))
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: encodeWaitForEvent(shared) failed: %{public}s", xm2v_last_error() ?: "?");
    } else if ([event isKindOfClass:[XcmEvent class]]) {
        if (!xm2v_command_buffer_encode_wait_event(_handle, ((XcmEvent *)event)->_handle, value))
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: encodeWaitForEvent failed: %{public}s", xm2v_last_error() ?: "?");
    }
}
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
@end

@interface XcmQueue : XcmObject {
@public
    Xm2vQueue *_handle;
    id _device;
    NSUInteger _gpuPriority;
    NSUInteger _bgGpuPriority;
    dispatch_queue_t _submissionQueue;
    dispatch_queue_t _completionQueue;
}
- (instancetype)initWithHandle:(Xm2vQueue *)h device:(id)dev;
@end

@implementation XcmQueue
- (instancetype)initWithHandle:(Xm2vQueue *)h device:(id)dev {
    if ((self = [super init])) { _handle = h; _device = dev; _gpuPriority = 1; _bgGpuPriority = 2; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_queue_release(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
- (void)setSubmissionQueue:(dispatch_queue_t)q { _submissionQueue = q; }
- (void)setCompletionQueue:(dispatch_queue_t)q { _completionQueue = q; }
- (NSUInteger)getGPUPriority { return _gpuPriority; }
- (NSUInteger)getBackgroundGPUPriority { return _bgGpuPriority; }
- (BOOL)setGPUPriority:(NSUInteger)p { _gpuPriority = p; return YES; }
- (BOOL)setGPUPriority:(NSUInteger)p offset:(unsigned short)o { (void)o; _gpuPriority = p; return YES; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)p { _bgGpuPriority = p; return YES; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)p offset:(unsigned short)o { (void)o; _bgGpuPriority = p; return YES; }
- (BOOL)_setGPUPriority:(NSUInteger)p backgroundPriority:(NSUInteger)b { _gpuPriority = p; _bgGpuPriority = b; return YES; }
- (id<MTLCommandBuffer>)commandBuffer {
    if (!_handle) return nil;
    Xm2vCommandBuffer *cb = xm2v_command_buffer_new(_handle);
    return cb ? (id<MTLCommandBuffer>)[[XcmCommandBuffer alloc] initWithHandle:cb device:_device queue:self] : nil;
}
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences { return [self commandBuffer]; }
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)desc {
    (void)desc;
    return [self commandBuffer];
}
@end

/* ======================== Dynamic _MTLDevice Subclass ======================== */

// The bridge's device. A process that finds what the device can do in the registry (XcmCaps, below) gets its Metal device
// at once and opens this one behind it, on another thread: whoever needs the handle first waits for it there. Metal
// makes the device while the application's first window waits for it, and what the open takes (a Vulkan instance and
// a device made on the host: 0.6 s on an NVIDIA host) is time the main thread has work for. An open that fails there
// ends the process (initWithAcceleratorPort).
static Xm2vDevice *gXm2vDeviceOpened = nullptr;
static std::atomic<bool> gDeviceOpening{false};
static dispatch_group_t gDeviceOpenGroup;
static Xm2vDevice *xcmDeviceHandle() {
    if (__builtin_expect(gDeviceOpening.load(std::memory_order_acquire), 0))
        dispatch_group_wait(gDeviceOpenGroup, DISPATCH_TIME_FOREVER);
    return gXm2vDeviceOpened;
}
#define gXm2vDevice xcmDeviceHandle()

// What Metal asks of a device before it draws with it. The first process that opens the GPU after a boot (WindowServer)
// leaves this on the accelerator's registry entry (kexts/XnuDrm: the property "XnuMetalCaps", written once), and later
// processes answer from it while their own device is still opening. In memory only: a new boot asks the device again.
struct XcmCaps {
    uint32_t magic, version;            // 'XCAP', 3
    char backend[16];                   // "venus" or "remote": the driver the answers are of
    char name[128];
    uint64_t maxBufferLength, threads[3];
    uint32_t nFamilies, sampleCountMask; // sampleCountMask: bit (1u << c) for c in {1,2,4,8,16}; 0 = uncached
    uint32_t hasUnifiedMemory, workingSetMiB;
    struct { int64_t family; uint64_t yes; } families[32];
};
static const uint32_t kXcmCapsMagic = 0x58434150, kXcmCapsVersion = 3;
static const int64_t kXcmCapsFamilies[] = { 1001, 1002, 1003, 1004, 1005, 1006, 1007, 1008, 1009, 1010,   // Apple1..
                                            2001, 2002, 3001, 3002, 3003, 4001, 4002, 5001, 5002 };  // Mac, Common, MacCatalyst, Metal3, Metal4
static XcmCaps gCaps;
static bool gCapsKnown;     // set before the device object is made, never changed after
static uint64_t gRegistryID = 0x584e554350550001ULL;
static id gSingletonDevice = nil;

static NSString *xcmDev_name(id, SEL) {
    if (gCapsKnown && gCaps.name[0]) return [NSString stringWithUTF8String:gCaps.name];
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    static const void *cachedDev = nullptr;
    static NSString *cachedName = nil;
    const void *d = gXm2vDevice;
    if (!d) return @"XnuMetal";
    os_unfair_lock_lock(&lock);
    if (cachedDev == d && cachedName) {
        NSString *res = cachedName;
        os_unfair_lock_unlock(&lock);
        return res;
    }
    os_unfair_lock_unlock(&lock);
    char buf[256] = {};
    NSString *name = (xm2v_device_name((const Xm2vDevice *)d, buf, sizeof(buf)) > 0 && buf[0])
        ? [NSString stringWithUTF8String:buf]
        : @"XnuMetal";
    os_unfair_lock_lock(&lock);
    if (gXm2vDeviceOpened == d) { cachedDev = d; cachedName = name; }
    os_unfair_lock_unlock(&lock);
    return name;
}
static uint64_t xcmDev_registryID(id, SEL) { return gRegistryID; }
static BOOL xcmDev_isLowPower(id, SEL) { return NO; }
static BOOL xcmDev_isHeadless(id, SEL) { return NO; }
static BOOL xcmDev_isRemovable(id, SEL) { return NO; }
static BOOL xcmDev_hasUnifiedMemory(id, SEL) {
    if (gCapsKnown) return gCaps.hasUnifiedMemory ? YES : NO;
    static std::atomic<int> cached{-1};
    int v = cached.load(std::memory_order_acquire);
    if (v >= 0) return v ? YES : NO;
    const void *d = gXm2vDevice;
    if (!d) return YES;
    int real = xm2v_device_has_unified_memory((const Xm2vDevice *)d) ? 1 : 0;
    cached.store(real, std::memory_order_release);
    return real ? YES : NO;
}
static NSUInteger xcmDev_maxBufferLength(id, SEL) {
    if (gCapsKnown && gCaps.maxBufferLength) return (NSUInteger)gCaps.maxBufferLength;
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    static const void *cachedDev = nullptr;
    static NSUInteger cachedMax = 0;
    const void *d = gXm2vDevice;
    if (!d) return 256 * 1024 * 1024;
    os_unfair_lock_lock(&lock);
    if (cachedDev == d && cachedMax) {
        NSUInteger v = cachedMax;
        os_unfair_lock_unlock(&lock);
        return v;
    }
    os_unfair_lock_unlock(&lock);
    NSUInteger v = (NSUInteger)xm2v_device_max_buffer_length((const Xm2vDevice *)d);
    if (!v) v = 256 * 1024 * 1024;
    os_unfair_lock_lock(&lock);
    if (gXm2vDeviceOpened == d) { cachedDev = d; cachedMax = v; }
    os_unfair_lock_unlock(&lock);
    return v;
}
static uint64_t xcmDev_recommendedMaxWorkingSetSize(id self, SEL) {
    static std::atomic<uint64_t> cached{0};
    uint64_t c = cached.load(std::memory_order_acquire);
    if (c) return c;

    uint64_t rawWs = 0;
    if (gCapsKnown && gCaps.workingSetMiB > 0) {
        rawWs = (uint64_t)gCaps.workingSetMiB << 20;
    } else if (Xm2vDevice *d = gXm2vDevice) {
        rawWs = xm2v_device_recommended_working_set_size(d);
    }
    if (!rawWs) {
        uint64_t mem = 0;
        size_t sz = sizeof(mem);
        if (sysctlbyname("hw.memsize", &mem, &sz, nullptr, 0) != 0 || mem == 0)
            mem = 2ULL << 30;
        rawWs = mem / 2;
    }

    const char *prog = getprogname();
    bool isCompositor = (getuid() == 88) || (prog && strcmp(prog, "WindowServer") == 0);
    uint64_t ws = 0;
    if (isCompositor) {
        ws = (rawWs <= (2048ULL << 20))
            ? MIN((rawWs * 2) / 3, 1024ULL << 20)
            : MIN((rawWs * 2) / 3, 4096ULL << 20);
        if (ws < (384ULL << 20)) ws = 384ULL << 20;
    } else {
        ws = (rawWs <= (2048ULL << 20))
            ? MIN(rawWs / 3, 512ULL << 20)
            : MIN(rawWs / 3, 2048ULL << 20);
        if (ws < (192ULL << 20)) ws = 192ULL << 20;
    }

    if (gCapsKnown || gXm2vDeviceOpened) cached.store(ws, std::memory_order_release);
    return ws;
}
static NSUInteger xcmDev_currentAllocatedSize(id, SEL) {
    int64_t cur = gCurrentAllocatedBytes.load(std::memory_order_relaxed);
    return cur > 0 ? (NSUInteger)cur : 0;
}
static MTLSize xcmDev_maxThreadsPerThreadgroup(id, SEL) {
    if (gCapsKnown) return MTLSizeMake((NSUInteger)gCaps.threads[0], (NSUInteger)gCaps.threads[1], (NSUInteger)gCaps.threads[2]);
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    static const void *cachedDev = nullptr;
    static MTLSize cachedSize = {256, 256, 256};
    const void *d = gXm2vDevice;
    if (!d) return MTLSizeMake(256, 256, 256);
    os_unfair_lock_lock(&lock);
    if (cachedDev == d) {
        MTLSize s = cachedSize;
        os_unfair_lock_unlock(&lock);
        return s;
    }
    os_unfair_lock_unlock(&lock);
    uint64_t v[3] = {256, 256, 256};
    xm2v_device_max_threads_per_threadgroup((const Xm2vDevice *)d, v);
    MTLSize s = MTLSizeMake((NSUInteger)v[0], (NSUInteger)v[1], (NSUInteger)v[2]);
    os_unfair_lock_lock(&lock);
    if (gXm2vDeviceOpened == d) { cachedDev = d; cachedSize = s; }
    os_unfair_lock_unlock(&lock);
    return s;
}
static NSUInteger xcmDev_maxTex2D(id, SEL) { return 16384; }
static NSUInteger xcmDev_maxTex3D(id, SEL) { return 2048; }
static NSUInteger xcmDev_maxTexLayers(id, SEL) { return 2048; }
static NSUInteger xcmDev_maxColorAtt(id, SEL) { return 8; }
static NSUInteger xcmDev_maxTGMem(id, SEL) { return 32768; }
static NSUInteger xcmDev_minLinearAlign(id, SEL, MTLPixelFormat) { return 16; }
static NSUInteger xcmDev_minTileAlign(id, SEL, MTLPixelFormat) { return 16; }
static NSUInteger xcmDev_align16(id, SEL) { return 16; }
static NSUInteger xcmDev_rwTexTier(id, SEL) { return MTLReadWriteTextureTier2; }
static BOOL xcmDev_yes(id, SEL) { return YES; }
// The device's own answer: the counts its textures take as render targets and as multisample textures in a shader
static BOOL xcmDev_supportsSampleCount(id, SEL, NSUInteger c) {
    if (c == 0) return NO;
    if (gCapsKnown && gCaps.sampleCountMask)
        return (c < 32) ? ((gCaps.sampleCountMask & (1u << c)) != 0) : NO;
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    static const void *cachedDev = nullptr;
    static uint32_t cachedKnown = 0, cachedYes = 0;
    const void *d = gXm2vDevice;
    if (!d) return NO;
    if (c < 32) {
        uint32_t bit = 1u << c;
        os_unfair_lock_lock(&lock);
        if (cachedDev == d && (cachedKnown & bit)) {
            BOOL yes = (cachedYes & bit) != 0;
            os_unfair_lock_unlock(&lock);
            return yes;
        }
        os_unfair_lock_unlock(&lock);
        bool yes = xm2v_device_supports_texture_sample_count((const Xm2vDevice *)d, c);
        os_unfair_lock_lock(&lock);
        if (gXm2vDeviceOpened == d) {
            if (cachedDev != d) { cachedDev = d; cachedKnown = 0; cachedYes = 0; }
            cachedKnown |= bit;
            if (yes) cachedYes |= bit;
        }
        os_unfair_lock_unlock(&lock);
        return yes ? YES : NO;
    }
    return xm2v_device_supports_texture_sample_count((const Xm2vDevice *)d, c) ? YES : NO;
}
static BOOL xcmDev_supportsFeatureSet(id, SEL, NSUInteger) { return YES; }
// A device's families do not change, and the bridge audits its whole format table to answer for one. Metal asks
// several times for every MTLPixelFormatGetInfoForDevice, which CoreAnimation calls for each surface it makes: half of
// WindowServer's time in a display update went there. Each answer is kept (per device, a handful of families).
static bool xcmBridgeSupportsFamily(int64_t family) {
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    static const void *dev;
    static struct { int64_t family; bool yes; } known[32];
    static unsigned n;
    if (gCapsKnown) {
        for (uint32_t i = 0; i < gCaps.nFamilies; i++) if (gCaps.families[i].family == family) return gCaps.families[i].yes != 0;
    }
    const void *d = gXm2vDevice;
    if (!d) return false;
    os_unfair_lock_lock(&lock);
    if (dev != d) { dev = d; n = 0; }
    for (unsigned i = 0; i < n; i++) {
        if (known[i].family == family) { bool yes = known[i].yes; os_unfair_lock_unlock(&lock); return yes; }
    }
    os_unfair_lock_unlock(&lock);
    bool yes = xm2v_device_supports_family(gXm2vDevice, family);
    os_unfair_lock_lock(&lock);
    if (dev == d && n < sizeof(known) / sizeof(known[0])) { known[n].family = family; known[n].yes = yes; n++; }
    os_unfair_lock_unlock(&lock);
    return yes;
}
static BOOL xcmDev_supportsFamily(id, SEL, MTLGPUFamily family) {
    if (xcmBridgeSupportsFamily((int64_t)family)) return YES;
    // Report Apple1/Apple2, Mac1/Mac2, Common1..3 so QuartzCore enables framebuffer fetch (programmable blending)
    // and standard macOS/Apple GPU paths that lavapipe + metal2vulkan support.
    switch ((int64_t)family) {
        case 1001: case 1002:             // MTLGPUFamilyApple1..Apple2
        case 2001: case 2002:             // MTLGPUFamilyMac1..Mac2
        case 3001: case 3002: case 3003:  // MTLGPUFamilyCommon1..Common3
            return YES;
        default:
            return NO;
    }
}

static id xcmDev_newCommandQueue(id self, SEL) NS_RETURNS_RETAINED;
static id xcmDev_newCommandQueueMax(id self, SEL, NSUInteger) NS_RETURNS_RETAINED;
static id xcmDev_newBufferLen(id self, SEL, NSUInteger, MTLResourceOptions) NS_RETURNS_RETAINED;
static id xcmDev_newBufferBytes(id self, SEL, const void *, NSUInteger, MTLResourceOptions) NS_RETURNS_RETAINED;
static id xcmDev_newBufferNoCopy(id self, SEL, void *, NSUInteger, MTLResourceOptions, void (^)(void *, NSUInteger)) NS_RETURNS_RETAINED;
static id xcmDev_newTexture(id self, SEL, MTLTextureDescriptor *) NS_RETURNS_RETAINED;
static id xcmDev_newTextureIOSurface(id self, SEL, MTLTextureDescriptor *, IOSurfaceRef, NSUInteger) NS_RETURNS_RETAINED;
static id xcmDev_newTextureIOSurfaceSlice(id self, SEL, MTLTextureDescriptor *, IOSurfaceRef, NSUInteger, NSUInteger) NS_RETURNS_RETAINED;
static id xcmDev_newDefaultLibrary(id self, SEL) NS_RETURNS_RETAINED;
static id xcmDev_newDefaultLibraryWithBundle(id self, SEL, NSBundle *, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newLibraryWithSource(id self, SEL, NSString *, MTLCompileOptions *, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newLibraryWithData(id self, SEL, dispatch_data_t, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newLibraryWithURL(id self, SEL, NSURL *, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newLibraryWithFile(id self, SEL, NSString *, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newLibraryWithStitched(id self, SEL, MTLStitchedLibraryDescriptor *, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newLibraryWithStitchedArchive(id self, SEL, MTLStitchedLibraryDescriptor *, id, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newComputePSO(id self, SEL, id<MTLFunction>, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newComputePSOOpts(id self, SEL, id<MTLFunction>, MTLPipelineOption, MTLComputePipelineReflection **, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newComputePSODesc(id self, SEL, MTLComputePipelineDescriptor *, MTLPipelineOption, MTLComputePipelineReflection **, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newComputePSODescSimple(id self, SEL, MTLComputePipelineDescriptor *, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newRenderPSO(id self, SEL, MTLRenderPipelineDescriptor *, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newRenderPSOOpts(id self, SEL, MTLRenderPipelineDescriptor *, MTLPipelineOption, MTLRenderPipelineReflection **, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newSampler(id self, SEL, MTLSamplerDescriptor *) NS_RETURNS_RETAINED;
static id xcmDev_newDepthStencil(id self, SEL, MTLDepthStencilDescriptor *) NS_RETURNS_RETAINED;
static id xcmDev_newEvent(id self, SEL) NS_RETURNS_RETAINED;
static id xcmDev_newSharedEvent(id self, SEL) NS_RETURNS_RETAINED;
static id xcmDev_newSharedEventOpts(id self, SEL, NSUInteger) NS_RETURNS_RETAINED;
static id xcmDev_newSharedEventWithHandle(id self, SEL, MTLSharedEventHandle *) NS_RETURNS_RETAINED;
static id xcmDev_newFence(id self, SEL) NS_RETURNS_RETAINED;
static id xcmDev_newHeap(id self, SEL, MTLHeapDescriptor *) NS_RETURNS_RETAINED;

static id xcmDev_newCommandQueue(id self, SEL) {
    if (!gXm2vDevice) return nil;
    Xm2vQueue *q = xm2v_queue_new(gXm2vDevice);
    return q ? [[XcmQueue alloc] initWithHandle:q device:self] : nil;
}
static id xcmDev_newCommandQueueMax(id self, SEL, NSUInteger) {
    return xcmDev_newCommandQueue(self, nullptr);
}
static id xcmDev_newBufferLen(id self, SEL, NSUInteger length, MTLResourceOptions opts) {
    if (!gXm2vDevice || length == 0) return nil;
    xcmEnsureBudgetForBytes(self, (uint64_t)length);
    Xm2vBuffer *b = xm2v_buffer_new(gXm2vDevice, length, opts, nullptr);
    if (!b && xcmEvictVolatileResources((uint64_t)length) > 0) {
        b = xm2v_buffer_new(gXm2vDevice, length, opts, nullptr);
    }
    if (xcmTraceOn()) fprintf(stderr, "XCM newBufferLen(%lu, 0x%lx) -> %p\n", (unsigned long)length, (unsigned long)opts, (void *)b);
    return b ? [[XcmBuffer alloc] initWithHandle:b device:self options:opts] : nil;
}
static id xcmDev_newBufferBytes(id self, SEL, const void *pointer, NSUInteger length, MTLResourceOptions opts) {
    if (!gXm2vDevice || !pointer || length == 0) return nil;
    xcmEnsureBudgetForBytes(self, (uint64_t)length);
    Xm2vBuffer *b = xm2v_buffer_new(gXm2vDevice, length, opts, pointer);
    if (!b && xcmEvictVolatileResources((uint64_t)length) > 0) {
        b = xm2v_buffer_new(gXm2vDevice, length, opts, pointer);
    }
    return b ? [[XcmBuffer alloc] initWithHandle:b device:self options:opts] : nil;
}
static void xcmBufferDeallocCallback(void *ptr, uint64_t length, void *ctx) {
    if (!ctx) return;
    void (^block)(void *, NSUInteger) = (__bridge_transfer void (^)(void *, NSUInteger))ctx;
    block(ptr, (NSUInteger)length);
}
static NSDictionary *xcmDev_noCopyStats(id, SEL) {
    return @{
        @"aliased": @(gNoCopyAliased.load(std::memory_order_relaxed)),
        @"fallbackNoDeallocator": @(gNoCopyFallbackNoDeallocator.load(std::memory_order_relaxed)),
        @"fallbackUnaligned": @(gNoCopyFallbackUnaligned.load(std::memory_order_relaxed)),
        @"fallbackReadOnly": @(gNoCopyFallbackReadOnly.load(std::memory_order_relaxed)),
        @"fallbackRemapErr": @(gNoCopyFallbackRemapErr.load(std::memory_order_relaxed)),
        @"commitSyncCopies": @(gNoCopyCommitSyncCopies.load(std::memory_order_relaxed)),
        @"commitSyncBytes": @(gNoCopyCommitSyncBytes.load(std::memory_order_relaxed)),
        @"maxAliasedLen": @(gNoCopyMaxAliasedLen.load(std::memory_order_relaxed)),
        @"maxNoDeallocLen": @(gNoCopyMaxNoDeallocLen.load(std::memory_order_relaxed)),
    };
}
static id xcmDev_newBufferNoCopy(id self, SEL, void *pointer, NSUInteger length, MTLResourceOptions opts, void (^deallocator)(void *, NSUInteger)) {
    // Match real macOS Metal: NULL pointer or 0 length returns nil without invoking deallocator.
    if (!gXm2vDevice || !pointer || length == 0) return nil;
    static int sForceNoCopyFallback = -1;
    if (sForceNoCopyFallback < 0) {
        const char *e = getenv("XNU_CPU_METAL_FORCE_NOCOPY_FALLBACK");
        sForceNoCopyFallback = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    // Only import caller memory directly via VK_EXT_external_memory_host when the
    // caller supplies a deallocator (transferring exclusive ownership until dealloc).
    // With deallocator == nil, callers such as CoreAnimation can unmap `pointer`
    // while in-flight command buffers are still executing in lavapipe (causing
    // EXC_BAD_ACCESS in util_copy_box).
    xcmEnsureBudgetForBytes(self, (uint64_t)length);
    void *ctx = (!sForceNoCopyFallback && deallocator) ? (__bridge_retained void *)[deallocator copy] : nullptr;
    Xm2vBuffer *b = (sForceNoCopyFallback || !deallocator) ? nullptr :
        xm2v_buffer_new_no_copy_dealloc(gXm2vDevice, pointer, length, opts,
                                        ctx ? xcmBufferDeallocCallback : nullptr, ctx);
    if (!b) {
        if (ctx) (void)(__bridge_transfer id)ctx;
        size_t pageSz = (size_t)vm_page_size;
        bool callerAligned = (pageSz > 0) &&
                             (((uintptr_t)pointer & (pageSz - 1)) == 0) &&
                             ((length & (pageSz - 1)) == 0);
        b = callerAligned
            ? xm2v_buffer_new_page_aligned(gXm2vDevice, length, opts, pointer)
            : xm2v_buffer_new(gXm2vDevice, length, opts, pointer);
        if (!b && xcmEvictVolatileResources((uint64_t)length) > 0) {
            b = callerAligned
                ? xm2v_buffer_new_page_aligned(gXm2vDevice, length, opts, pointer)
                : xm2v_buffer_new(gXm2vDevice, length, opts, pointer);
        }
        if (!b) return nil;
        XcmBuffer *buf = [[XcmBuffer alloc] initWithHandle:b device:self options:opts];
        if (!buf) return nil;
        buf->_fallbackPtr = pointer;
        buf->_fallbackLen = length;
        if (deallocator) buf->_fallbackDeallocator = [deallocator copy];

        // True zero-copy physical-page aliasing: only when caller supplies a deallocator
        // (transferring exclusive VA ownership until dealloc). With deallocator == nil,
        // callers such as CoreAnimation can unmap `pointer` concurrently with async
        // buffer release, which would cause VM_FLAGS_OVERWRITE in dealloc to hit
        // EXC_GUARD / GUARD_TYPE_VIRT_MEMORY / DEALLOC_GAP or clobber a reused VA.
        void *gpuPtr = xm2v_buffer_contents(b);
        bool aligned = callerAligned &&
                       (gpuPtr != nullptr) &&
                       (((uintptr_t)gpuPtr & (pageSz - 1)) == 0);
        if (!deallocator) {
            gNoCopyFallbackNoDeallocator.fetch_add(1, std::memory_order_relaxed);
            xcmAtomicMax(gNoCopyMaxNoDeallocLen, (uint64_t)length);
            if (aligned && !xcmRangeIsFullyWritable(pointer, length)) {
                buf->_fallbackReadOnly = YES;
                gNoCopyFallbackReadOnly.fetch_add(1, std::memory_order_relaxed);
            }
            xcmMaybeLogNoCopyStats();
        } else if (!aligned) {
            uint64_t n = gNoCopyFallbackUnaligned.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 5 || (n % 256) == 0) {
                os_log_info(OS_LOG_DEFAULT,
                            "XnuCpuMetal: NoCopy alias skipped (unaligned, count=%llu ptr=%p len=%lu gpu=%p page=%zu)",
                            (unsigned long long)n, pointer, (unsigned long)length, gpuPtr, pageSz);
            }
        } else if (!xcmRangeIsFullyWritable(pointer, length)) {
            buf->_fallbackReadOnly = YES;
            uint64_t n = gNoCopyFallbackReadOnly.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 5 || (n % 256) == 0) {
                os_log_info(OS_LOG_DEFAULT,
                            "XnuCpuMetal: NoCopy alias skipped (read-only mapping, count=%llu ptr=%p len=%lu)",
                            (unsigned long long)n, pointer, (unsigned long)length);
            }
        } else {
            mach_vm_address_t target = (mach_vm_address_t)pointer;
            vm_prot_t curProt = 0, maxProt = 0;
            kern_return_t kr = mach_vm_remap(
                mach_task_self(),
                &target,
                (mach_vm_size_t)length,
                0,
                VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                mach_task_self(),
                (mach_vm_address_t)gpuPtr,
                FALSE,
                &curProt,
                &maxProt,
                VM_INHERIT_NONE);
            if (kr == KERN_SUCCESS && target == (mach_vm_address_t)pointer && (curProt & VM_PROT_WRITE)) {
                buf->_fallbackAliased = YES;
                xcmAtomicMax(gNoCopyMaxAliasedLen, (uint64_t)length);
                uint64_t n = gNoCopyAliased.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n == 1) {
                    os_log_info(OS_LOG_DEFAULT,
                                "XnuCpuMetal: newBufferWithBytesNoCopy using mach_vm_remap physical-page aliasing (page=%zu)",
                                pageSz);
                }
                xcmMaybeLogNoCopyStats();
            } else {
                uint64_t n = gNoCopyFallbackRemapErr.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 10 || (n % 256) == 0) {
                    os_log_info(OS_LOG_DEFAULT,
                                "XnuCpuMetal: NoCopy mach_vm_remap failed (kr=%d curProt=0x%x count=%llu ptr=%p len=%lu gpu=%p), using bounded fallback",
                                kr, curProt, (unsigned long long)n, pointer, (unsigned long)length, gpuPtr);
                }
            }
        }
        return buf;
    }
    return [[XcmBuffer alloc] initWithHandle:b device:self options:opts];
}
static NSUInteger xcmEstimateTextureSize(MTLTextureDescriptor *desc) {
    if (!desc) return 0;
    NSUInteger bpp = xcmPixelFormatBpp(desc.pixelFormat);
    NSUInteger sz = MAX(1ul, desc.width) * MAX(1ul, desc.height) * MAX(1ul, desc.depth) *
                    MAX(1ul, desc.arrayLength) * MAX(1ul, desc.sampleCount) * bpp;
    return (sz + 255ul) & ~255ul;
}
static id xcmDev_newTexture(id self, SEL, MTLTextureDescriptor *desc) {
    if (!gXm2vDevice || !desc) return nil;
    Xm2vTextureDesc td;
    xcmFillTextureDesc(desc, td);
    NSUInteger estBytes = xcmEstimateTextureSize(desc);
    xcmEnsureBudgetForBytes(self, (uint64_t)estBytes);
    Xm2vTexture *t = xm2v_texture_new(gXm2vDevice, &td);
    if (!t && xcmEvictVolatileResources(estBytes > 0 ? (uint64_t)estBytes : (1ULL << 20)) > 0) {
        t = xm2v_texture_new(gXm2vDevice, &td);
    }
    if (!t) {
        const char *err = xm2v_last_error() ?: "?";
        static int sNewTexFailLogs = 0;
        if (sNewTexFailLogs < 20) {
            sNewTexFailLogs++;
            os_log_error(OS_LOG_DEFAULT,
                         "XnuCpuMetal: newTexture failed (fmt=%lu type=%lu %lux%lux%lu mip=%lu samp=%lu arr=%lu usage=0x%lx opts=0x%lx): %{public}s",
                         (unsigned long)desc.pixelFormat, (unsigned long)desc.textureType,
                         (unsigned long)desc.width, (unsigned long)desc.height, (unsigned long)desc.depth,
                         (unsigned long)desc.mipmapLevelCount, (unsigned long)desc.sampleCount,
                         (unsigned long)desc.arrayLength, (unsigned long)desc.usage,
                         (unsigned long)desc.resourceOptions, err);
        }
        fprintf(stderr, "XCM newTexture -> %p fmt=%lu type=%lu %lux%lux%lu mip=%lu usage=0x%lx opts=0x%lx err=%s\n",
                (void *)t, (unsigned long)desc.pixelFormat, (unsigned long)desc.textureType,
                (unsigned long)desc.width, (unsigned long)desc.height, (unsigned long)desc.depth,
                (unsigned long)desc.mipmapLevelCount, (unsigned long)desc.usage, (unsigned long)desc.resourceOptions, err);
        return nil;
    }
    if (xcmTraceOn()) {
        fprintf(stderr, "XCM newTexture -> %p fmt=%lu type=%lu %lux%lux%lu mip=%lu usage=0x%lx opts=0x%lx err=ok\n",
                (void *)t, (unsigned long)desc.pixelFormat, (unsigned long)desc.textureType,
                (unsigned long)desc.width, (unsigned long)desc.height, (unsigned long)desc.depth,
                (unsigned long)desc.mipmapLevelCount, (unsigned long)desc.usage, (unsigned long)desc.resourceOptions);
    }
    XcmTexture *tex = [[XcmTexture alloc] initWithHandle:t device:self descriptor:desc];
    if (tex) [tex xcmMarkAllocatedBytes:[tex allocatedSize]];
    return tex;
}
static id xcmDev_newTextureIOSurface(id self, SEL, MTLTextureDescriptor *desc, IOSurfaceRef surface, NSUInteger plane) {
    if (xcmTraceOn()) fprintf(stderr, "XCM enter newTextureIOSurface desc=%p surf=%p plane=%lu\n", (__bridge void *)desc, surface, (unsigned long)plane);
    if (!gXm2vDevice || !desc) return nil;
    // Two-plane YCbCr IOSurface formats (YCBCR8_420_2P, YCBCR10_420_2P, etc.) are created over
    // a shared backing buffer via metal2vulkan-runtime's IoSurfacePlane + IoSurfaceYCbCr path.
    if (surface && xm2v_pixel_format_is_ycbcr((uint64_t)desc.pixelFormat)) {
        if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess) {
            void *rootBase = IOSurfaceGetBaseAddress(surface);
            size_t allocSz = IOSurfaceGetAllocSize(surface);
            size_t planeCount = IOSurfaceGetPlaneCount(surface);
            uint32_t surfFmt = IOSurfaceGetPixelFormat(surface);
            uint64_t surfW = IOSurfaceGetWidth(surface);
            uint64_t surfH = IOSurfaceGetHeight(surface);
            bool planar = (planeCount > 1);
            void *lumaBase = (planeCount > 0 && plane < planeCount) ? IOSurfaceGetBaseAddressOfPlane(surface, plane) : rootBase;
            uint64_t lumaBpr = (planeCount > 0 && plane < planeCount) ? IOSurfaceGetBytesPerRowOfPlane(surface, plane) : IOSurfaceGetBytesPerRow(surface);
            uint64_t lumaOff = (rootBase && lumaBase && (uintptr_t)lumaBase >= (uintptr_t)rootBase)
                ? (uint64_t)((uint8_t *)lumaBase - (uint8_t *)rootBase) : 0;
            uint64_t chromaOff = 0, chromaBpr = 0;
            if (planeCount > 1) {
                void *chromaBase = IOSurfaceGetBaseAddressOfPlane(surface, 1);
                chromaBpr = IOSurfaceGetBytesPerRowOfPlane(surface, 1);
                if (rootBase && chromaBase && (uintptr_t)chromaBase >= (uintptr_t)rootBase) {
                    chromaOff = (uint64_t)((uint8_t *)chromaBase - (uint8_t *)rootBase);
                }
            }
            char matBuf[64] = {};
            CFTypeRef matRef = IOSurfaceCopyValue(surface, CFSTR("IOSurfaceYCbCrMatrix"));
            if (matRef) {
                if (CFGetTypeID(matRef) == CFStringGetTypeID()) {
                    CFStringGetCString((CFStringRef)matRef, matBuf, sizeof(matBuf), kCFStringEncodingUTF8);
                }
                CFRelease(matRef);
            }
            uint32_t seed = IOSurfaceGetSeed(surface);
            Xm2vBuffer *bh = (rootBase && allocSz > 0)
                ? xm2v_buffer_new(gXm2vDevice, allocSz, MTLResourceStorageModeShared, rootBase)
                : nullptr;
            IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
            if (bh) {
                XcmBuffer *backingBuf = [[XcmBuffer alloc] initWithHandle:bh device:self options:MTLResourceStorageModeShared];
                MTLTextureDescriptor *copy = [desc copy];
                copy.storageMode = MTLStorageModeShared;
                Xm2vTextureDesc td;
                xcmFillTextureDesc(copy, td);
                Xm2vTexture *t = xm2v_buffer_new_texture_with_iosurface_ycbcr(
                    bh, &td, lumaOff, lumaBpr, planar, surfFmt, plane, surfW, surfH,
                    chromaOff, chromaBpr, matBuf[0] ? matBuf : nullptr);
                if (t) {
                    XcmTexture *tex = [[XcmTexture alloc] initWithHandle:t device:self descriptor:copy];
                    if (tex) {
                        CFRetain(surface);
                        tex->_buffer = backingBuf;
                        tex->_iosurface = surface;
                        tex->_iosurfacePlane = plane;
                        tex->_iosurfaceSeed = seed;
                        tex->_iosurfaceSyncedIn = YES;
                        tex->_iosurfaceIsYCbCrBacking = YES;
                    }
                    return tex;
                } else {
                    static int sYcbcrFailLogs = 0;
                    if (sYcbcrFailLogs < 10) {
                        sYcbcrFailLogs++;
                        os_log_error(OS_LOG_DEFAULT,
                                     "XnuCpuMetal: newTextureIOSurface YCbCr failed (sid=0x%x surfFmt=0x%x plane=%lu descFmt=%lu %lux%lu luma=(%llu,%llu) chroma=(%llu,%llu) mat=%{public}s): %{public}s",
                                     IOSurfaceGetID(surface), surfFmt, (unsigned long)plane,
                                     (unsigned long)desc.pixelFormat, (unsigned long)desc.width, (unsigned long)desc.height,
                                     (unsigned long long)lumaOff, (unsigned long long)lumaBpr,
                                     (unsigned long long)chromaOff, (unsigned long long)chromaBpr,
                                     matBuf[0] ? matBuf : "(none)", xm2v_last_error() ?: "?");
                    }
                }
            }
        }
    }
    // Force Shared storage internally so replaceRegion/getBytes sync with IOSurface directly.
    MTLTextureDescriptor *copy = [desc copy];
    copy.storageMode = MTLStorageModeShared;
    XcmTexture *tex = nil;
    uint32_t sid = surface ? IOSurfaceGetID(surface) : 0;
    if (sid != 0) {
        bool isCompositor = xcmIsCompositorProcess();
        uint32_t flags = isCompositor ? XM2V_IOSURF_FLAG_COMPOSITOR : 0;
        uint32_t curSeed = IOSurfaceGetSeed(surface);
        uint32_t state = curSeed;
        Xm2vTextureDesc td;
        xcmFillTextureDesc(copy, td);
        NSUInteger estBytes = xcmEstimateTextureSize(copy);
        if (estBytes > 0) xcmEnsureBudgetForBytes(self, (uint64_t)estBytes);
        Xm2vTexture *t = xm2v_texture_new_iosurface(gXm2vDevice, &td, sid, (uint32_t)plane, flags, &state);
        if (!t) {
            const char *err = xm2v_last_error();
            if (err && strstr(err, "only supported by xm2v-remote")) {
                tex = xcmDev_newTexture(self, nullptr, copy);
                if (tex && surface) {
                    CFRetain(surface);
                    tex->_iosurface = surface;
                    tex->_iosurfacePlane = plane;
                }
                return tex;
            }
            if (xcmEvictVolatileResources(estBytes > 0 ? (uint64_t)estBytes : (1ULL << 20)) > 0) {
                state = curSeed;
                t = xm2v_texture_new_iosurface(gXm2vDevice, &td, sid, (uint32_t)plane, flags, &state);
            }
        }
        if (t) {
            tex = [[XcmTexture alloc] initWithHandle:t device:self descriptor:copy];
            if (tex) {
                if ((state & 1U) != 0) {
                    [tex xcmMarkAllocatedBytes:[tex allocatedSize]];
                }
                CFRetain(surface);
                tex->_iosurface = surface;
                tex->_iosurfacePlane = plane;
                tex->_sharedIOSurface = ((state & 8U) != 0);
                if (tex->_sharedIOSurface && (state & 16U) != 0) {
                    tex->_iosurfaceSeed = curSeed;
                    tex->_iosurfaceSyncedIn = YES;
                }
            }
            if (xcmTraceOn()) fprintf(stderr, "XCM newTextureIOSurface -> %p surf=%p plane=%lu state=0x%x\n",
                                      (__bridge void *)tex, surface, (unsigned long)plane, state);
            return tex;
        }
    } else {
        tex = xcmDev_newTexture(self, nullptr, copy);
    }
    if (!tex) {
        static int sIosFailLogs = 0;
        if (sIosFailLogs < 20) {
            sIosFailLogs++;
            uint32_t pf = surface ? IOSurfaceGetPixelFormat(surface) : 0;
            os_log_error(OS_LOG_DEFAULT,
                         "XnuCpuMetal: newTextureIOSurface failed (sid=0x%x surfFmt=0x%x plane=%lu descFmt=%lu %lux%lu usage=0x%lx origOpts=0x%lx)",
                         sid, pf, (unsigned long)plane, (unsigned long)desc.pixelFormat,
                         (unsigned long)desc.width, (unsigned long)desc.height,
                         (unsigned long)desc.usage, (unsigned long)desc.resourceOptions);
        }
    }
    if (xcmTraceOn()) fprintf(stderr, "XCM newTextureIOSurface -> %p surf=%p plane=%lu\n", (__bridge void *)tex, surface, (unsigned long)plane);
    if (tex && surface) {
        CFRetain(surface);
        tex->_iosurface = surface;
        tex->_iosurfacePlane = plane;
        // Sync lazily when read/sampled/loaded so render targets cleared on GPU skip full-frame uploads.
    }
    return tex;
}
static id xcmDev_newTextureIOSurfaceSlice(id self, SEL, MTLTextureDescriptor *desc, IOSurfaceRef surface, NSUInteger plane, NSUInteger slice) {
    (void)slice;
    return xcmDev_newTextureIOSurface(self, nullptr, desc, surface, plane);
}
static id xcmDev_newLibraryFromNSData(id self, NSData *nsdata, const char *origin, NSError **error) {
    if (!gXm2vDevice || !nsdata || nsdata.length == 0) {
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: newLibrary empty (origin=%{public}s data=%p len=%lu)",
                     origin ?: "?", (__bridge void *)nsdata, (unsigned long)nsdata.length);
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorInternal, "empty library data");
        return nil;
    }
    Xm2vLibrary *lib = xm2v_library_new_with_data(gXm2vDevice, nsdata.bytes, nsdata.length);
    if (!lib) {
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: xm2v_library_new_with_data failed (origin=%{public}s len=%lu): %{public}s",
                     origin ?: "?", (unsigned long)nsdata.length, xm2v_last_error() ?: "?");
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, "Library load failed");
        return nil;
    }
    return [[XcmLibrary alloc] initWithHandle:lib device:self data:nsdata];
}
static id xcmDev_newLibraryWithData(id self, SEL, dispatch_data_t data, NSError **error) {
    if (!gXm2vDevice || !data) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorInternal, "Null library data");
        return nil;
    }
    const void *buf = nullptr;
    size_t len = 0;
    dispatch_data_t contig = dispatch_data_create_map(data, &buf, &len);
    NSData *nsdata = nil;
    if (contig && buf && len > 0) {
        // dispatch_data_t is toll-free bridged to NSData; avoid copying 187 MB default.metallib into dirty heap.
        nsdata = (NSData *)contig;
    } else {
        size_t total = dispatch_data_get_size(data);
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: newLibraryWithData map returned empty (data=%p cls=%{public}s total=%zu buf=%p len=%zu)",
                     (__bridge void *)data, object_getClassName((id)data), total, buf, len);
        if (total > 0) {
            NSMutableData *flat = [NSMutableData dataWithCapacity:total];
            if (flat) {
                dispatch_data_apply(data, ^bool(dispatch_data_t, size_t, const void *ptr, size_t sz) {
                    [flat appendBytes:ptr length:sz];
                    return true;
                });
                nsdata = flat;
            }
        }
    }
    return xcmDev_newLibraryFromNSData(self, nsdata, "dispatch_data", error);
}
static id xcmDev_newLibraryWithURL(id self, SEL, NSURL *url, NSError **error) {
    if (!url) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorFileNotFound, "Nil library URL");
        return nil;
    }
    NSData *nsdata = [NSData dataWithContentsOfURL:url options:NSDataReadingMappedIfSafe error:error];
    if (!nsdata) {
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: newLibraryWithURL read failed (url=%{public}s): %{public}s",
                     url.path.UTF8String ?: "?", (error && *error) ? (*error).localizedDescription.UTF8String : "?");
        return nil;
    }
    return xcmDev_newLibraryFromNSData(self, nsdata, url.path.UTF8String ?: "url", error);
}
static id xcmDev_newLibraryWithFile(id self, SEL, NSString *filepath, NSError **error) {
    return xcmDev_newLibraryWithURL(self, nullptr, [NSURL fileURLWithPath:filepath], error);
}
static NSString *xcmQuoteArg(NSString *text) {
    if ([text rangeOfCharacterFromSet:[NSCharacterSet characterSetWithCharactersInString:@" \t\"\\'"]].location == NSNotFound)
        return text;
    NSString *escaped = [[text stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"]
        stringByReplacingOccurrencesOfString:@"\"" withString:@"\\\""];
    return [NSString stringWithFormat:@"\"%@\"", escaped];
}

static NSString *xcmCompileArguments(MTLCompileOptions *options) {
    // -w: warnings are not reported
    NSMutableArray<NSString *> *args = [NSMutableArray arrayWithObjects:@"--driver-mode=metal", @"-x", @"metal", @"-w", nil];
    NSUInteger version = (options && options.languageVersion) ? (NSUInteger)options.languageVersion : (NSUInteger)MTLLanguageVersion3_1;
    unsigned major = (unsigned)(version >> 16), minor = (unsigned)(version & 0xffff);
    [args addObject:[NSString stringWithFormat:(major >= 3 ? @"-std=metal%u.%u" : @"-std=macos-metal%u.%u"), major, minor]];
    SEL modeSel = sel_registerName("mathMode"), fnSel = sel_registerName("mathFloatingPointFunctions");
    NSString *modeName = nil, *fnName = nil;
    if (options && [options respondsToSelector:modeSel] && [options respondsToSelector:fnSel]) {
        switch (((NSInteger (*)(id, SEL))objc_msgSend)(options, modeSel)) {
            case MTLMathModeSafe: modeName = @"safe"; break;
            case MTLMathModeRelaxed: modeName = @"relaxed"; break;
            case MTLMathModeFast: modeName = @"fast"; break;
        }
        switch (((NSInteger (*)(id, SEL))objc_msgSend)(options, fnSel)) {
            case MTLMathFloatingPointFunctionsFast: fnName = @"fast"; break;
            case MTLMathFloatingPointFunctionsPrecise: fnName = @"precise"; break;
        }
    }
    if (modeName && fnName) {
        [args addObject:[@"-fmetal-math-mode=" stringByAppendingString:modeName]];
        [args addObject:[@"-fmetal-math-fp32-functions=" stringByAppendingString:fnName]];
    } else {
        BOOL fast = options ? ((BOOL (*)(id, SEL))objc_msgSend)(options, sel_registerName("fastMathEnabled")) : YES;
        [args addObject:fast ? @"-ffast-math" : @"-fno-fast-math"];
    }
    if (options.preserveInvariance) [args addObject:@"-fpreserve-invariance"];
    if (options.optimizationLevel == MTLLibraryOptimizationLevelSize) [args addObject:@"-Os"];
    [options.preprocessorMacros enumerateKeysAndObjectsUsingBlock:^(NSString *name, NSObject *value, BOOL *) {
        [args addObject:xcmQuoteArg([NSString stringWithFormat:@"-D%@=%@", name, value])];
    }];
    [args addObject:xcmQuoteArg([@"-fmodules-cache-path=" stringByAppendingString:[NSTemporaryDirectory() stringByAppendingPathComponent:@"xcm-msl"]])];
    return [args componentsJoinedByString:@" "];
}

static id xcmDev_newDefaultLibraryWithBundle(id self, SEL, NSBundle *bundle, NSError **error) {
    NSURL *url = [bundle URLForResource:@"default" withExtension:@"metallib"];
    if (!url) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorFileNotFound, "Bundle has no default.metallib");
        return nil;
    }
    return xcmDev_newLibraryWithURL(self, nullptr, url, error);
}
static id xcmDev_newDefaultLibrary(id self, SEL) {
    return xcmDev_newDefaultLibraryWithBundle(self, nullptr, [NSBundle mainBundle], nil);
}
static id xcmDev_newLibraryWithSource(id self, SEL, NSString *source, MTLCompileOptions *options, NSError **error) {
    if (!source) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, "Nil source");
        return nil;
    }
    NSData *text = [source dataUsingEncoding:NSUTF8StringEncoding];
    NSString *argStr = xcmCompileArguments(options);
    const char *argC = argStr.UTF8String ?: "";
    uint64_t sourceBytes = (text.length + 1 + 3) & ~uint64_t(3);
    uint64_t optionBytes = strlen(argC) + 1;
    std::vector<uint8_t> req(16 + sourceBytes + optionBytes, 0);
    memcpy(req.data(), &sourceBytes, 8);
    memcpy(req.data() + 8, &optionBytes, 8);
    memcpy(req.data() + 16, text.bytes, text.length);
    memcpy(req.data() + 16 + sourceBytes, argC, optionBytes);
    NSString *failure = nil;
    NSData *metallib = xcmCodeGenRequest(13, req, &failure);
    if (!metallib) {
        if (xcmTraceOn()) fprintf(stderr, "XCM newLibraryWithSource failed: %s\n", failure.UTF8String ?: "?");
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
                                            userInfo:@{NSLocalizedDescriptionKey: failure ?: @"Metal source compilation failed"}];
        return nil;
    }
    // A source that compiles leaves `error` nil, warnings or not, as a Mac's own device does
    return xcmDev_newLibraryFromNSData(self, metallib, "source", error);
}
static void xcmDev_newLibraryWithSourceAsync(id self, SEL, NSString *source, MTLCompileOptions *options, MTLNewLibraryCompletionHandler handler) {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        id<MTLLibrary> lib = xcmDev_newLibraryWithSource(self, nullptr, source, options, &err);
        if (handler) handler(lib, err);
    });
}
static id xcmDev_newLibraryWithStitched(id self, SEL, MTLStitchedLibraryDescriptor *d, NSError **error) {
    NSArray<MTLFunctionStitchingGraph *> *graphs = d.functionGraphs;
    NSArray<id<MTLFunction>> *functions = d.functions;
    if (!graphs.count || !functions.count) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, "Stitched library needs graphs and functions");
        return nil;
    }
    NSString *dag = [(id<XcmOriginalStitching>)self newDagStringWithGraphs:graphs];
    if (!dag.length) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, "Empty stitching DAG text");
        return nil;
    }
    std::vector<uint8_t> req;
    auto pushWord = [&](uint32_t v) {
        const uint8_t *b = (const uint8_t *)&v;
        req.insert(req.end(), b, b + 4);
    };
    const char *text = dag.UTF8String;
    pushWord(0x64616720); // 'dag '
    req.insert(req.end(), text, text + strlen(text) + 1);
    pushWord(0x6e756d66); // 'numf'
    pushWord((uint32_t)functions.count);
    for (id fn in functions) {
        NSData *bc = [fn isKindOfClass:[XcmFunction class]] ? xcmExtractFunctionBitcode((XcmFunction *)fn) : nil;
        if (!bc) {
            if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, "Missing bitcode for stitched function");
            return nil;
        }
        pushWord(0x62697463); // 'bitc'
        pushWord((uint32_t)bc.length);
        const uint8_t *b = (const uint8_t *)bc.bytes;
        req.insert(req.end(), b, b + bc.length);
    }
    // macOS 27 MTLCompilerObject::stitchFunctionDag trailing slots
    pushWord(0x6e756d73); pushWord(0); // 'nums'
    pushWord(0x7074666d); pushWord(0); // 'ptfm'
    pushWord(0x61726964); pushWord(0); // 'arid'

    NSString *failure = nil;
    NSData *metallib = xcmCodeGenRequest(14, req, &failure);
    if (!metallib) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                                code:MTLLibraryErrorCompileFailure
                                            userInfo:@{NSLocalizedDescriptionKey: failure ?: @"Stitched library compilation failed"}];
        return nil;
    }
    return xcmDev_newLibraryFromNSData(self, metallib, "stitched", error);
}
static id xcmDev_newLibraryWithStitchedArchive(id self, SEL, MTLStitchedLibraryDescriptor *d, id, NSError **error) {
    return xcmDev_newLibraryWithStitched(self, nullptr, d, error);
}
static void xcmDev_newLibraryWithStitchedAsync(id self, SEL, MTLStitchedLibraryDescriptor *d, MTLNewLibraryCompletionHandler handler) {
    NSError *err = nil;
    id<MTLLibrary> lib = xcmDev_newLibraryWithStitched(self, nullptr, d, &err);
    if (handler) handler(lib, err);
}
static id xcmDev_newComputePSO(id self, SEL, id<MTLFunction> fn, NSError **error) {
    if (!gXm2vDevice || ![fn isKindOfClass:[XcmFunction class]] || !((XcmFunction *)fn)->_handle) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorInternal, "Invalid function");
        return nil;
    }
    Xm2vComputePipeline *pso = xm2v_compute_pipeline_new(gXm2vDevice, ((XcmFunction *)fn)->_handle);
    if (!pso) {
        static int sCpsoFailLogs = 0;
        if (sCpsoFailLogs < 20) {
            sCpsoFailLogs++;
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: newComputePSO failed (fn=%{public}s): %{public}s",
                         fn.name.UTF8String ?: "?", xm2v_last_error() ?: "?");
        }
    }
    if (xcmTraceOn() || !pso) {
        fprintf(stderr, "XCM newComputePSO(%s) -> %p err=%s\n",
                fn.name.UTF8String ?: "?", (void *)pso, pso ? "ok" : xm2v_last_error());
    }
    if (!pso) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, "Compute PSO failed");
        return nil;
    }
    return [[XcmComputePipeline alloc] initWithHandle:pso device:self];
}
static id xcmDev_newComputePSOOpts(id self, SEL, id<MTLFunction> fn, MTLPipelineOption, MTLComputePipelineReflection **refl, NSError **error) {
    if (refl) *refl = nil;
    return xcmDev_newComputePSO(self, nullptr, fn, error);
}
static void xcmCollectLinkedFunctions(MTLLinkedFunctions *linked,
                                      std::vector<Xm2vFunction *> &pubOut,
                                      std::vector<Xm2vFunction *> &privOut) {
    if (!linked) return;
    auto push = [](NSArray<id<MTLFunction>> *arr, std::vector<Xm2vFunction *> &dst) {
        for (id fn in arr) {
            if ([fn isKindOfClass:[XcmFunction class]] && ((XcmFunction *)fn)->_handle)
                dst.push_back(((XcmFunction *)fn)->_handle);
        }
    };
    push(linked.functions, pubOut);
    push(linked.binaryFunctions, pubOut);
    push(linked.privateFunctions, privOut);
}

static id xcmDev_newComputePSODesc(id self, SEL, MTLComputePipelineDescriptor *desc, MTLPipelineOption opts, MTLComputePipelineReflection **refl, NSError **error) {
    (void)opts;
    if (refl) *refl = nil;
    if (!gXm2vDevice || !desc || ![desc.computeFunction isKindOfClass:[XcmFunction class]] || !((XcmFunction *)desc.computeFunction)->_handle) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorInternal, "Invalid compute pipeline descriptor");
        return nil;
    }
    std::vector<Xm2vFunction *> pubLinked, privLinked;
    xcmCollectLinkedFunctions(desc.linkedFunctions, pubLinked, privLinked);
    Xm2vComputePipeline *pso = (pubLinked.empty() && privLinked.empty())
        ? xm2v_compute_pipeline_new(gXm2vDevice, ((XcmFunction *)desc.computeFunction)->_handle)
        : xm2v_compute_pipeline_new_with_linked(
              gXm2vDevice, ((XcmFunction *)desc.computeFunction)->_handle,
              pubLinked.empty() ? nullptr : pubLinked.data(), (uint32_t)pubLinked.size(),
              privLinked.empty() ? nullptr : privLinked.data(), (uint32_t)privLinked.size());
    if (!pso) {
        static int sCpsoDescFailLogs = 0;
        if (sCpsoDescFailLogs < 20) {
            sCpsoDescFailLogs++;
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: newComputePSODesc failed (fn=%{public}s): %{public}s",
                         desc.computeFunction.name.UTF8String ?: "?", xm2v_last_error() ?: "?");
        }
    }
    if (xcmTraceOn() || !pso) {
        fprintf(stderr, "XCM newComputePSODesc(%s, linked=%zu+%zu) -> %p err=%s\n",
                desc.computeFunction.name.UTF8String ?: "?", pubLinked.size(), privLinked.size(),
                (void *)pso, pso ? "ok" : xm2v_last_error());
    }
    if (!pso) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, "Compute PSO failed");
        return nil;
    }
    return [[XcmComputePipeline alloc] initWithHandle:pso device:self];
}
static id xcmDev_newComputePSODescSimple(id self, SEL, MTLComputePipelineDescriptor *desc, NSError **error) {
    return xcmDev_newComputePSODesc(self, nullptr, desc, 0, nullptr, error);
}
static void xcmDev_newComputePSOAsync(id self, SEL, id<MTLFunction> fn, void (^handler)(id<MTLComputePipelineState>, NSError *)) {
    NSError *err = nil;
    id pso = xcmDev_newComputePSO(self, nullptr, fn, &err);
    if (handler) handler(pso, err);
}
static void xcmDev_newComputePSODescAsync(id self, SEL, MTLComputePipelineDescriptor *desc, MTLPipelineOption opts, void (^handler)(id<MTLComputePipelineState>, MTLComputePipelineReflection *, NSError *)) {
    MTLComputePipelineReflection *refl = nil;
    NSError *err = nil;
    id pso = xcmDev_newComputePSODesc(self, nullptr, desc, opts, &refl, &err);
    if (handler) handler(pso, refl, err);
}
static void xcmDev_newComputePSOOptsAsync(id self, SEL, id<MTLFunction> fn, MTLPipelineOption opts, void (^handler)(id<MTLComputePipelineState>, MTLComputePipelineReflection *, NSError *)) {
    MTLComputePipelineReflection *refl = nil;
    NSError *err = nil;
    id pso = xcmDev_newComputePSOOpts(self, nullptr, fn, opts, &refl, &err);
    if (handler) handler(pso, refl, err);
}
static id xcmDev_newRenderPSO(id self, SEL, MTLRenderPipelineDescriptor *desc, NSError **error) {
    if (!gXm2vDevice || !desc || ![desc.vertexFunction isKindOfClass:[XcmFunction class]] || !((XcmFunction *)desc.vertexFunction)->_handle) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorInternal, "Invalid render pipeline descriptor");
        return nil;
    }
    Xm2vRenderPipelineDesc rd = {};
    rd.vertex_function = ((XcmFunction *)desc.vertexFunction)->_handle;
    if (desc.fragmentFunction && [desc.fragmentFunction isKindOfClass:[XcmFunction class]])
        rd.fragment_function = ((XcmFunction *)desc.fragmentFunction)->_handle;
    std::vector<Xm2vFunction *> vPub, vPriv, fPub, fPriv;
    xcmCollectLinkedFunctions(desc.vertexLinkedFunctions, vPub, vPriv);
    xcmCollectLinkedFunctions(desc.fragmentLinkedFunctions, fPub, fPriv);
    rd.vertex_linked_functions = vPub.empty() ? nullptr : vPub.data();
    rd.vertex_linked_function_count = (uint32_t)vPub.size();
    rd.vertex_private_linked_functions = vPriv.empty() ? nullptr : vPriv.data();
    rd.vertex_private_linked_function_count = (uint32_t)vPriv.size();
    rd.fragment_linked_functions = fPub.empty() ? nullptr : fPub.data();
    rd.fragment_linked_function_count = (uint32_t)fPub.size();
    rd.fragment_private_linked_functions = fPriv.empty() ? nullptr : fPriv.data();
    rd.fragment_private_linked_function_count = (uint32_t)fPriv.size();
    rd.color_attachment_count = 8;
    for (int i = 0; i < 8; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = desc.colorAttachments[i];
        if (ca && ca.pixelFormat != MTLPixelFormatInvalid) {
            rd.color_attachments[i].pixel_format = (uint64_t)ca.pixelFormat;
            rd.color_attachments[i].blending_enabled = ca.isBlendingEnabled;
            rd.color_attachments[i].rgb_blend_op = (uint64_t)ca.rgbBlendOperation;
            rd.color_attachments[i].alpha_blend_op = (uint64_t)ca.alphaBlendOperation;
            rd.color_attachments[i].src_rgb_blend = (uint64_t)ca.sourceRGBBlendFactor;
            rd.color_attachments[i].dst_rgb_blend = (uint64_t)ca.destinationRGBBlendFactor;
            rd.color_attachments[i].src_alpha_blend = (uint64_t)ca.sourceAlphaBlendFactor;
            rd.color_attachments[i].dst_alpha_blend = (uint64_t)ca.destinationAlphaBlendFactor;
            rd.color_attachments[i].write_mask = (uint64_t)ca.writeMask;
        }
    }
    rd.depth_attachment_pixel_format = (uint64_t)desc.depthAttachmentPixelFormat;
    rd.stencil_attachment_pixel_format = (uint64_t)desc.stencilAttachmentPixelFormat;
    rd.sample_count = desc.rasterSampleCount;
    rd.alpha_to_coverage = desc.isAlphaToCoverageEnabled;
    rd.alpha_to_one = desc.isAlphaToOneEnabled;
    rd.rasterization_enabled = desc.isRasterizationEnabled;
    rd.input_primitive_topology = (uint64_t)desc.inputPrimitiveTopology;
    std::vector<Xm2vVertexAttribute> vattrs;
    std::vector<Xm2vVertexLayout> vlayouts;
    if (MTLVertexDescriptor *vd = desc.vertexDescriptor) {
        for (NSUInteger i = 0; i < 31; i++) {
            MTLVertexAttributeDescriptor *a = vd.attributes[i];
            if (a && a.format != MTLVertexFormatInvalid) {
                Xm2vVertexAttribute xa = {};
                xa.index = (uint32_t)i;
                xa.format = (uint64_t)a.format;
                xa.offset = (uint32_t)a.offset;
                xa.buffer_index = (uint32_t)a.bufferIndex;
                vattrs.push_back(xa);
            }
            MTLVertexBufferLayoutDescriptor *l = vd.layouts[i];
            if (l && (l.stride != 0 || l.stride == MTLBufferLayoutStrideDynamic)) {
                Xm2vVertexLayout xl = {};
                xl.index = (uint32_t)i;
                xl.dynamic_stride = (l.stride == MTLBufferLayoutStrideDynamic);
                xl.stride = xl.dynamic_stride ? 0 : (uint64_t)l.stride;
                xl.step_function = (uint64_t)l.stepFunction;
                xl.step_rate = (uint32_t)l.stepRate;
                vlayouts.push_back(xl);
            }
        }
    }
    rd.vertex_attributes = vattrs.empty() ? nullptr : vattrs.data();
    rd.vertex_attribute_count = (uint32_t)vattrs.size();
    rd.vertex_layouts = vlayouts.empty() ? nullptr : vlayouts.data();
    rd.vertex_layout_count = (uint32_t)vlayouts.size();
    Xm2vRenderPipeline *pso = xm2v_render_pipeline_new(gXm2vDevice, &rd);
    if (!pso) {
        // Retry once with unspecified declared function constants defaulted to zero
        // (QuartzCore/RenderBox omit default-false constants that gate stage_in attributes / color inputs).
        auto rebuildZeroRest = [](id fnObj) -> Xm2vFunction * {
            if (!fnObj || ![fnObj isKindOfClass:[XcmFunction class]]) return nullptr;
            XcmFunction *xf = (XcmFunction *)fnObj;
            if (!xf->_library || !xf->_library->_handle) return nullptr;
            NSString *srcName = xf->_sourceName ?: xf->_name;
            if (!srcName) return nullptr;
            std::vector<Xm2vConstant> constants;
            std::deque<std::string> nameStorage;
            std::deque<std::vector<uint8_t>> byteStorage;
            xcmExtractConstants(xf->_constantValues, constants, nameStorage, byteStorage);
            return xm2v_library_new_function_specialized_zero_rest(
                xf->_library->_handle, srcName.UTF8String,
                constants.empty() ? nullptr : constants.data(), (uint32_t)constants.size());
        };
        Xm2vFunction *zv = rebuildZeroRest(desc.vertexFunction);
        Xm2vFunction *zf = desc.fragmentFunction ? rebuildZeroRest(desc.fragmentFunction) : nullptr;
        if (zv || zf) {
            Xm2vRenderPipelineDesc rd2 = rd;
            if (zv) rd2.vertex_function = zv;
            if (zf) rd2.fragment_function = zf;
            pso = xm2v_render_pipeline_new(gXm2vDevice, &rd2);
            if (xcmTraceOn()) {
                fprintf(stderr, "XCM newRenderPSO zeroRest retry(v=%s,f=%s) -> %p err=%s\n",
                        desc.vertexFunction.name.UTF8String ?: "?",
                        desc.fragmentFunction.name.UTF8String ?: "-",
                        (void *)pso, pso ? "ok" : xm2v_last_error());
            }
            if (zv) xm2v_function_release(zv);
            if (zf) xm2v_function_release(zf);
        }
    }
    // If Metal's vertex/fragment shader declares a stage_in attribute or color input attachment
    // that the descriptor omitted (e.g. QuartzCore Vfx unused attribute 4, or sparse RenderBox
    // color attachments), fill the missing slot with a safe default and retry.
    for (int attempt = 0; !pso && attempt < 8; attempt++) {
        const char *err = xm2v_last_error();
        if (!err) break;
        unsigned missingIdx = 0;
        if (const char *va = strstr(err, "InvalidDescriptor(VertexAttribute { attribute: ")) {
            if (sscanf(va, "InvalidDescriptor(VertexAttribute { attribute: %u", &missingIdx) == 1 && missingIdx < 31) {
                bool exists = false;
                for (const auto &a : vattrs) if (a.index == missingIdx) { exists = true; break; }
                if (exists) break;
                uint32_t bufIdx = vlayouts.empty() ? 0 : vlayouts[0].index;
                if (vlayouts.empty()) {
                    Xm2vVertexLayout xl = {};
                    xl.index = 0; xl.stride = 16; xl.step_function = (uint64_t)MTLVertexStepFunctionConstant; xl.step_rate = 0;
                    vlayouts.push_back(xl);
                }
                Xm2vVertexAttribute xa = {};
                xa.index = missingIdx;
                xa.format = (uint64_t)MTLVertexFormatFloat4;
                xa.offset = 0;
                xa.buffer_index = bufIdx;
                vattrs.push_back(xa);
                rd.vertex_attributes = vattrs.data();
                rd.vertex_attribute_count = (uint32_t)vattrs.size();
                rd.vertex_layouts = vlayouts.data();
                rd.vertex_layout_count = (uint32_t)vlayouts.size();
                pso = xm2v_render_pipeline_new(gXm2vDevice, &rd);
                if (xcmTraceOn()) fprintf(stderr, "XCM newRenderPSO missing-vattr(%u) retry -> %p err=%s\n", missingIdx, (void *)pso, pso ? "ok" : xm2v_last_error());
                continue;
            }
        }
        if (const char *ca = strstr(err, "InvalidDescriptor(ColorAttachment { index: ")) {
            if (sscanf(ca, "InvalidDescriptor(ColorAttachment { index: %u", &missingIdx) == 1 && missingIdx < 8) {
                if (rd.color_attachments[missingIdx].pixel_format != 0) break;
                uint64_t fallbackFmt = rd.color_attachments[0].pixel_format ? rd.color_attachments[0].pixel_format : (uint64_t)MTLPixelFormatRGBA16Float;
                rd.color_attachments[missingIdx].pixel_format = fallbackFmt;
                rd.color_attachments[missingIdx].write_mask = (uint64_t)MTLColorWriteMaskAll;
                pso = xm2v_render_pipeline_new(gXm2vDevice, &rd);
                if (xcmTraceOn()) fprintf(stderr, "XCM newRenderPSO missing-color(%u) retry -> %p err=%s\n", missingIdx, (void *)pso, pso ? "ok" : xm2v_last_error());
                continue;
            }
        }
        break;
    }
    if (!pso) {
        static int sPsoFailLogs = 0;
        if (sPsoFailLogs < 20) {
            sPsoFailLogs++;
            os_log_error(OS_LOG_DEFAULT,
                         "XnuCpuMetal: newRenderPSO failed (v=%{public}s f=%{public}s fmt0=%llu): %{public}s",
                         desc.vertexFunction.name.UTF8String ?: "?",
                         desc.fragmentFunction.name.UTF8String ?: "-",
                         (unsigned long long)rd.color_attachments[0].pixel_format,
                         xm2v_last_error() ?: "?");
        }
    }
    if (xcmTraceOn() || !pso) {
        const auto &c0 = rd.color_attachments[0];
        fprintf(stderr, "XCM newRenderPSO(v=%s,f=%s, fmt0=%llu blend=%d[op=%llu/%llu rgb=%llu,%llu a=%llu,%llu] mask=0x%llx, vl=%zu+%zu, fl=%zu+%zu) -> %p err=%s\n",
                desc.vertexFunction.name.UTF8String ?: "?",
                desc.fragmentFunction.name.UTF8String ?: "-",
                (unsigned long long)c0.pixel_format, (int)c0.blending_enabled,
                (unsigned long long)c0.rgb_blend_op, (unsigned long long)c0.alpha_blend_op,
                (unsigned long long)c0.src_rgb_blend, (unsigned long long)c0.dst_rgb_blend,
                (unsigned long long)c0.src_alpha_blend, (unsigned long long)c0.dst_alpha_blend,
                (unsigned long long)c0.write_mask,
                vPub.size(), vPriv.size(), fPub.size(), fPriv.size(),
                (void *)pso, pso ? "ok" : xm2v_last_error());
        if (!pso && !vattrs.empty()) {
            fprintf(stderr, "  vattrs(%zu):", vattrs.size());
            for (const auto &a : vattrs) fprintf(stderr, " [idx=%u fmt=%llu off=%u buf=%u]", a.index, a.format, a.offset, a.buffer_index);
            fprintf(stderr, "\n  vlayouts(%zu):", vlayouts.size());
            for (const auto &l : vlayouts) fprintf(stderr, " [idx=%u stride=%llu dyn=%d step=%llu rate=%u]", l.index, l.stride, l.dynamic_stride, l.step_function, l.step_rate);
            fprintf(stderr, "\n");
        }
        if (!pso && desc.fragmentLinkedFunctions) {
            MTLLinkedFunctions *fl = desc.fragmentLinkedFunctions;
            fprintf(stderr, "  fl.functions=%lu binary=%lu private=%lu groups=%lu\n",
                    (unsigned long)fl.functions.count, (unsigned long)fl.binaryFunctions.count,
                    (unsigned long)fl.privateFunctions.count, (unsigned long)fl.groups.count);
            for (id fn in fl.functions)
                fprintf(stderr, "    fn: %s (%s)\n", object_getClassName(fn), [fn respondsToSelector:@selector(name)] ? [[fn name] UTF8String] : "?");
            for (id fn in fl.privateFunctions)
                fprintf(stderr, "    priv: %s (%s)\n", object_getClassName(fn), [fn respondsToSelector:@selector(name)] ? [[fn name] UTF8String] : "?");
            for (id fn in fl.binaryFunctions)
                fprintf(stderr, "    bin: %s (%s)\n", object_getClassName(fn), [fn respondsToSelector:@selector(name)] ? [[fn name] UTF8String] : "?");
        }
    }
    if (!pso) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, "Render PSO failed");
        return nil;
    }
    XcmRenderPipeline *rp = [[XcmRenderPipeline alloc] initWithHandle:pso device:self];
    if (rp) {
        rp->_vName = [desc.vertexFunction.name copy];
        rp->_fName = [desc.fragmentFunction.name copy];
        rp->_blendEnabled = rd.color_attachments[0].blending_enabled ? YES : NO;
        rp->_writeMask = rd.color_attachments[0].write_mask;
    }
    return rp;
}
static id xcmDev_newRenderPSOOpts(id self, SEL, MTLRenderPipelineDescriptor *desc, MTLPipelineOption, MTLRenderPipelineReflection **refl, NSError **error) {
    if (refl) *refl = nil;
    return xcmDev_newRenderPSO(self, nullptr, desc, error);
}
static id xcmDev_newSampler(id self, SEL, MTLSamplerDescriptor *desc) {
    if (!gXm2vDevice || !desc) return nil;
    Xm2vSamplerDesc sd = {};
    sd.min_filter = (uint64_t)desc.minFilter;
    sd.mag_filter = (uint64_t)desc.magFilter;
    sd.mip_filter = (uint64_t)desc.mipFilter;
    sd.s_address_mode = (uint64_t)desc.sAddressMode;
    sd.t_address_mode = (uint64_t)desc.tAddressMode;
    sd.r_address_mode = (uint64_t)desc.rAddressMode;
    sd.max_anisotropy = desc.maxAnisotropy;
    sd.compare_function = (uint64_t)desc.compareFunction;
    sd.lod_min_clamp = desc.lodMinClamp;
    sd.lod_max_clamp = desc.lodMaxClamp;
    sd.normalized_coordinates = desc.normalizedCoordinates;
    Xm2vSampler *s = xm2v_sampler_new(gXm2vDevice, &sd);
    return s ? [[XcmSampler alloc] initWithHandle:s device:self] : nil;
}
static id xcmDev_newDepthStencil(id self, SEL, MTLDepthStencilDescriptor *desc) {
    if (!gXm2vDevice || !desc) return nil;
    Xm2vDepthStencilDesc dsd = {};
    dsd.depth_compare_function = (uint64_t)desc.depthCompareFunction;
    dsd.depth_write_enabled = desc.isDepthWriteEnabled;
    auto fillStencil = [](MTLStencilDescriptor *s, Xm2vStencilDesc &dst) {
        if (!s) return;
        dst.enabled = true;
        dst.stencil_compare_function = (uint64_t)s.stencilCompareFunction;
        dst.stencil_failure_operation = (uint64_t)s.stencilFailureOperation;
        dst.depth_failure_operation = (uint64_t)s.depthFailureOperation;
        dst.depth_stencil_pass_operation = (uint64_t)s.depthStencilPassOperation;
        dst.read_mask = s.readMask;
        dst.write_mask = s.writeMask;
    };
    fillStencil(desc.frontFaceStencil, dsd.front_face_stencil);
    fillStencil(desc.backFaceStencil, dsd.back_face_stencil);
    Xm2vDepthStencil *ds = xm2v_depth_stencil_new(gXm2vDevice, &dsd);
    return ds ? [[XcmDepthStencil alloc] initWithHandle:ds device:self] : nil;
}
static id xcmDev_newEvent(id self, SEL) {
    if (!gXm2vDevice) return nil;
    Xm2vEvent *ev = xm2v_event_new(gXm2vDevice);
    return ev ? [[XcmEvent alloc] initWithHandle:ev device:self] : nil;
}
static id xcmDev_newSharedEvent(id self, SEL) {
    (void)self;
    if (!gXm2vDevice) return nil;
    Xm2vSharedEvent *ev = xm2v_shared_event_new(gXm2vDevice);
    return ev ? [[XcmSharedEvent alloc] initWithHandle:ev] : nil;
}
static id xcmDev_newSharedEventOpts(id self, SEL, NSUInteger options) {
    (void)options;
    return xcmDev_newSharedEvent(self, nullptr);
}
static id xcmDev_newSharedEventWithHandle(id self, SEL, MTLSharedEventHandle *handle) {
    (void)self;
    if (!gXm2vDevice || !handle || ![(id)handle isKindOfClass:[XcmSharedEventHandle class]]) return nil;
    Xm2vSharedEvent *ev = xm2v_shared_event_new_with_handle(gXm2vDevice, ((XcmSharedEventHandle *)handle)->_handle);
    return ev ? [[XcmSharedEvent alloc] initWithHandle:ev] : nil;
}
static id xcmDev_newFence(id self, SEL) {
    if (!gXm2vDevice) return nil;
    Xm2vFence *f = xm2v_fence_new(gXm2vDevice);
    return f ? [[XcmFence alloc] initWithHandle:f device:self] : nil;
}
static id xcmDev_newHeap(id self, SEL, MTLHeapDescriptor *desc) {
    if (xcmTraceOn()) fprintf(stderr, "XCM newHeap(size=%lu storage=%lu)\n", (unsigned long)(desc ? desc.size : 0), (unsigned long)(desc ? desc.storageMode : 0));
    if (!desc) return nil;
    return [[XcmHeap alloc] initWithDevice:self descriptor:desc];
}
static MTLSizeAndAlign xcmDev_heapTexSizeAndAlign(id, SEL, MTLTextureDescriptor *desc) {
    NSUInteger w = desc ? MAX(1ul, desc.width) : 1;
    NSUInteger h = desc ? MAX(1ul, desc.height) : 1;
    NSUInteger d = desc ? MAX(1ul, desc.depth) : 1;
    NSUInteger sz = ((w * h * d * 16 + 255) & ~255ul);
    return MTLSizeAndAlign{sz, 256};
}
static MTLSizeAndAlign xcmDev_heapBufSizeAndAlign(id, SEL, NSUInteger len, MTLResourceOptions) { return MTLSizeAndAlign{len, 256}; }

// Metal's loader picks a slice of a binary archive / fat metallib by [device targetDeviceArchitecture] (cpuType, cpuSubtype);
// nil asserts in +[MTLLoader sliceIDForDevice:...]. This device runs AIR (through metal2vulkan), so it names the AIR type.
static id xcmDev_targetDeviceArchitecture(id, SEL) {
    static id arch;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        int type = 0x01000017, subtype = 0;
        if (const char *e = getenv("XNU_CPU_METAL_ARCH_TYPE")) type = (int)strtol(e, nullptr, 0);
        if (const char *e = getenv("XNU_CPU_METAL_ARCH_SUBTYPE")) subtype = (int)strtol(e, nullptr, 0);
        // Metal's internal MTLTargetDeviceArchitecture (cpuType, subType, driverVersion), not the public MTLArchitecture.
        Class c = objc_getClass("MTLTargetDeviceArchitecture");
        if (c) {
            arch = [[c alloc] init];
            ((void (*)(id, SEL, unsigned))objc_msgSend)(arch, sel_registerName("setCpuType:"), (unsigned)type);
            ((void (*)(id, SEL, unsigned))objc_msgSend)(arch, sel_registerName("setSubType:"), (unsigned)subtype);
            unsigned long long dv = 0;
            if (const char *e = getenv("XNU_CPU_METAL_DRIVER_VERSION")) dv = strtoull(e, nullptr, 0);
            ((void (*)(id, SEL, unsigned long long))objc_msgSend)(arch, sel_registerName("setDriverVersion:"), dv);
        }
        if (xcmTraceOn()) fprintf(stderr, "XCM targetDeviceArchitecture -> %p (0x%x/%d)\n", (__bridge void *)arch, type, subtype);
    });
    return arch;
}

static MTLArgumentBuffersTier xcmDev_argBufTier(id, SEL) { return MTLArgumentBuffersTier2; }
static BOOL xcmDev_no(id, SEL) { return NO; }
static void xcmDev_noop(id, SEL) {}
static void xcmDev_noopBool(id, SEL, BOOL) {}
static void xcmDev_noopReserve(id, SEL, NSUInteger, NSUInteger *, NSUInteger) {}
static NSUInteger xcmDev_zeroU(id, SEL) { return 0; }
static NSUInteger xcmDev_zeroU1(id, SEL, NSUInteger) { return 0; }
static NSUInteger xcmDev_singleFPConfig(id, SEL) { return 0x54; }
static NSUInteger xcmDev_halfFPConfig(id, SEL) { return 0xe; }
static NSUInteger xcmDev_maxViewportCount(id, SEL) { return 16; }
static NSUInteger xcmDev_maxArgBufSamplers(id, SEL) { return 16; }
static MTLSize xcmDev_sparseTileSize(id, SEL, MTLTextureType, MTLPixelFormat, NSUInteger) { return MTLSizeMake(0, 0, 0); }
static MTLSize xcmDev_sparseTileSizePage(id, SEL, MTLTextureType, MTLPixelFormat, NSUInteger, NSInteger) { return MTLSizeMake(0, 0, 0); }
static MTLSize xcmDev_tileSizeSparse(id, SEL, NSInteger, MTLTextureType, MTLPixelFormat, NSUInteger) { return MTLSizeMake(0, 0, 0); }
static id xcmDev_nil1(id, SEL, id) { return nil; }
static id xcmDev_nilPtr1(id, SEL, void *) { return nil; }
static id xcmDev_nil2(id, SEL, id, BOOL) { return nil; }
static id xcmDev_nilResGrp(id, SEL, const id *, NSUInteger) { return nil; }
static id xcmDev_nilICB(id, SEL, id, NSUInteger, MTLResourceOptions) { return nil; }
static id xcmDev_nilTexNoCopy(id, SEL, void *, NSUInteger, id, id) { return nil; }
static BOOL xcmDev_noMapSample(id, SEL, void *, NSUInteger, NSUInteger) { return NO; }
static id xcmDev_newTilePSO(id, SEL, id, NSError **error) {
    if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorUnsupported, "Tile render pipelines not supported on CPU device");
    return nil;
}
static void xcmDev_newTilePSOAsync(id self, SEL, id desc, void (^handler)(id, NSError *)) {
    NSError *err = nil;
    id pso = xcmDev_newTilePSO(self, nullptr, desc, &err);
    if (handler) handler(pso, err);
}
static id xcmDev_newBufferWithDescriptor(id self, SEL, id desc) NS_RETURNS_RETAINED;
static id xcmDev_newBufferWithDescriptor(id self, SEL, id desc) {
    if (!gXm2vDevice || !desc) return nil;
    NSUInteger len = [desc respondsToSelector:@selector(length)] ? ((NSUInteger (*)(id, SEL))objc_msgSend)(desc, @selector(length)) : 0;
    if (len == 0) return nil;
    MTLResourceOptions opts = [desc respondsToSelector:@selector(resourceOptions)]
        ? ((MTLResourceOptions (*)(id, SEL))objc_msgSend)(desc, @selector(resourceOptions)) : MTLResourceStorageModeShared;
    void *contents = [desc respondsToSelector:@selector(contents)] ? ((void *(*)(id, SEL))objc_msgSend)(desc, @selector(contents)) : nullptr;
    BOOL noCopy = [desc respondsToSelector:@selector(noCopy)] ? ((BOOL (*)(id, SEL))objc_msgSend)(desc, @selector(noCopy)) : NO;
    if (contents && noCopy) {
        typedef void (^XcmBufDealloc)(void *, NSUInteger);
        XcmBufDealloc dealloc = nil;
        if ([desc respondsToSelector:@selector(deallocator)])
            dealloc = ((XcmBufDealloc (*)(id, SEL))objc_msgSend)(desc, @selector(deallocator));
        return xcmDev_newBufferNoCopy(self, nullptr, contents, len, opts, dealloc);
    }
    if (contents) return xcmDev_newBufferBytes(self, nullptr, contents, len, opts);
    return xcmDev_newBufferLen(self, nullptr, len, opts);
}

static void fillBaseLimits(id device);

#if defined(__x86_64__)
// On x86_64 macOS 15, MTLAddDevice invokes -[_MTLDevice initLimits], which populates
// _limits from [self featureProfile] and asserts _limits.maxColorAttachments > 0.
// Return MTLFeatureProfileMac_GPUFamily2_v1 (10002) to match MTLGPUFamilyMac2, then
// reapply fillBaseLimits so our bridge-specific limit overrides remain in place.
static NSUInteger xcmDev_featureProfile(id, SEL) { return 10002; }
static void xcmDev_initLimits(id self, SEL _cmd) {
    Class base = objc_getClass("_MTLDevice");
    Method orig = base ? class_getInstanceMethod(base, _cmd) : nullptr;
    if (orig) ((void (*)(id, SEL))method_getImplementation(orig))(self, _cmd);
    fillBaseLimits(self);
}
#endif

static Class createBackendDeviceClass(void) {
    static Class cls = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Class base = objc_getClass("_MTLDevice");
        if (!base) base = [NSObject class];
        cls = objc_allocateClassPair(base, "XcmBackendDevice", 0);
        if (!cls) { cls = objc_getClass("XcmBackendDevice"); return; }

        struct Entry { const char *sel; IMP imp; const char *types; };
        static const Entry entries[] = {
#if defined(__x86_64__)
            {"featureProfile", (IMP)xcmDev_featureProfile, "Q16@0:8"},
            {"initLimits", (IMP)xcmDev_initLimits, "v16@0:8"},
#endif
            {"name", (IMP)xcmDev_name, "@16@0:8"},
            {"model", (IMP)xcmDev_name, "@16@0:8"},
            {"productName", (IMP)xcmDev_name, "@16@0:8"},
            {"targetDeviceArchitecture", (IMP)xcmDev_targetDeviceArchitecture, "@16@0:8"},
            {"registryID", (IMP)xcmDev_registryID, "Q16@0:8"},
            {"isLowPower", (IMP)xcmDev_isLowPower, "B16@0:8"},
            {"isHeadless", (IMP)xcmDev_isHeadless, "B16@0:8"},
            {"isRemovable", (IMP)xcmDev_isRemovable, "B16@0:8"},
            {"hasUnifiedMemory", (IMP)xcmDev_hasUnifiedMemory, "B16@0:8"},
            {"recommendedMaxWorkingSetSize", (IMP)xcmDev_recommendedMaxWorkingSetSize, "Q16@0:8"},
            {"currentAllocatedSize", (IMP)xcmDev_currentAllocatedSize, "Q16@0:8"},
            {"maxBufferLength", (IMP)xcmDev_maxBufferLength, "Q16@0:8"},
            {"maxThreadsPerThreadgroup", (IMP)xcmDev_maxThreadsPerThreadgroup, "{?=QQQ}16@0:8"},
            {"maxTextureWidth2D", (IMP)xcmDev_maxTex2D, "Q16@0:8"},
            {"maxTextureHeight2D", (IMP)xcmDev_maxTex2D, "Q16@0:8"},
            {"maxTextureWidth1D", (IMP)xcmDev_maxTex2D, "Q16@0:8"},
            {"maxTextureWidth3D", (IMP)xcmDev_maxTex3D, "Q16@0:8"},
            {"maxTextureHeight3D", (IMP)xcmDev_maxTex3D, "Q16@0:8"},
            {"maxTextureDepth3D", (IMP)xcmDev_maxTex3D, "Q16@0:8"},
            {"maxTextureLayers", (IMP)xcmDev_maxTexLayers, "Q16@0:8"},
            {"maxColorAttachments", (IMP)xcmDev_maxColorAtt, "Q16@0:8"},
            {"maxViewportCount", (IMP)xcmDev_maxViewportCount, "Q16@0:8"},
            {"maxArgumentBufferSamplerCount", (IMP)xcmDev_maxArgBufSamplers, "Q16@0:8"},
            {"maxThreadgroupMemoryLength", (IMP)xcmDev_maxTGMem, "Q16@0:8"},
            {"minimumLinearTextureAlignmentForPixelFormat:", (IMP)xcmDev_minLinearAlign, "Q24@0:8Q16"},
            {"minimumTextureBufferAlignmentForPixelFormat:", (IMP)xcmDev_minTileAlign, "Q24@0:8Q16"},
            {"linearTextureAlignmentBytes", (IMP)xcmDev_align16, "Q16@0:8"},
            {"iosurfaceTextureAlignmentBytes", (IMP)xcmDev_align16, "Q16@0:8"},
            {"iosurfaceReadOnlyTextureAlignmentBytes", (IMP)xcmDev_align16, "Q16@0:8"},
            {"deviceLinearTextureAlignmentBytes", (IMP)xcmDev_align16, "Q16@0:8"},
            {"deviceLinearReadOnlyTextureAlignmentBytes", (IMP)xcmDev_align16, "Q16@0:8"},
            {"readWriteTextureSupport", (IMP)xcmDev_rwTexTier, "Q16@0:8"},
            {"argumentBuffersSupport", (IMP)xcmDev_argBufTier, "Q16@0:8"},
            {"supportsSharedStorageTextures", (IMP)xcmDev_yes, "B16@0:8"},
            {"supportsRenderToLinearTextures", (IMP)xcmDev_yes, "B16@0:8"},
            {"supportsLinearTextureFromSharedBuffer", (IMP)xcmDev_yes, "B16@0:8"},
            {"supportsTextureSwizzle", (IMP)xcmDev_yes, "B16@0:8"},
            {"supportsNonPrivateDepthStencilTextures", (IMP)xcmDev_yes, "B16@0:8"},
            {"supportsUnalignedVertexFetch", (IMP)xcmDev_yes, "B16@0:8"},
            {"supportsBaseVertexInstanceDrawing", (IMP)xcmDev_yes, "B16@0:8"},
            {"supportsDepthClipMode", (IMP)xcmDev_yes, "B16@0:8"},
            {"supportsTextureCubeArray", (IMP)xcmDev_yes, "B16@0:8"},
            {"supportsNonUniformThreadgroupSize", (IMP)xcmDev_yes, "B16@0:8"},
            {"supportsProgrammableBlending", (IMP)xcmDev_yes, "B16@0:8"},
            {"isFramebufferReadSupported", (IMP)xcmDev_yes, "B16@0:8"},
            {"isDepth24Stencil8PixelFormatSupported", (IMP)xcmDev_no, "B16@0:8"},
            {"sparseTileSizeWithTextureType:pixelFormat:sampleCount:", (IMP)xcmDev_sparseTileSize, "{?=QQQ}40@0:8Q16Q24Q32"},
            {"sparseTileSizeWithTextureType:pixelFormat:sampleCount:sparsePageSize:", (IMP)xcmDev_sparseTileSizePage, "{?=QQQ}48@0:8Q16Q24Q32q40"},
            {"tileSizeWithSparsePageSize:textureType:pixelFormat:sampleCount:", (IMP)xcmDev_tileSizeSparse, "{?=QQQ}48@0:8q16Q24Q32Q40"},
            {"supportsTextureSampleCount:", (IMP)xcmDev_supportsSampleCount, "B24@0:8Q16"},
            {"supportsSampleCount:", (IMP)xcmDev_supportsSampleCount, "B24@0:8Q16"},
            {"supportsFeatureSet:", (IMP)xcmDev_supportsFeatureSet, "B24@0:8Q16"},
            {"supportsFamily:", (IMP)xcmDev_supportsFamily, "B24@0:8q16"},
            {"singleFPConfig", (IMP)xcmDev_singleFPConfig, "Q16@0:8"},
            {"doubleFPConfig", (IMP)xcmDev_zeroU, "Q16@0:8"},
            {"halfFPConfig", (IMP)xcmDev_halfFPConfig, "Q16@0:8"},
            {"metalAssertionsEnabled", (IMP)xcmDev_no, "B16@0:8"},
            {"setMetalAssertionsEnabled:", (IMP)xcmDev_noopBool, "v20@0:8B16"},
            {"copyIOSurfaceSharedTextureProperties:", (IMP)xcmDev_nil1, "@24@0:8@16"},
            {"mapShaderSampleBufferWithBuffer:capacity:size:", (IMP)xcmDev_noMapSample, "B40@0:8^{?=III}16Q24Q32"},
            {"unmapShaderSampleBuffer", (IMP)xcmDev_noop, "v16@0:8"},
            {"newBufferWithDescriptor:", (IMP)xcmDev_newBufferWithDescriptor, "@24@0:8@16"},
            {"newBufferWithIOSurface:", (IMP)xcmDev_nilPtr1, "@24@0:8^{__IOSurface=}16"},
            {"newIndirectCommandBufferWithDescriptor:maxCount:options:", (IMP)xcmDev_nilICB, "@40@0:8@16Q24Q32"},
            {"newIndirectComputeCommandEncoderWithBuffer:", (IMP)xcmDev_nil1, "@24@0:8@16"},
            {"newIndirectRenderCommandEncoderWithBuffer:", (IMP)xcmDev_nil1, "@24@0:8@16"},
            {"newRenderPipelineStateWithTileDescriptor:error:", (IMP)xcmDev_newTilePSO, "@32@0:8@16^@24"},
            {"newRenderPipelineStateWithTileDescriptor:completionHandler:", (IMP)xcmDev_newTilePSOAsync, "v32@0:8@16@?24"},
            {"newResourceGroupFromResources:count:", (IMP)xcmDev_nilResGrp, "@32@0:8r^@16Q24"},
            {"newTextureLayoutWithDescriptor:isHeapOrBufferBacked:", (IMP)xcmDev_nil2, "@28@0:8@16B24"},
            {"newTextureWithBytesNoCopy:length:descriptor:deallocator:", (IMP)xcmDev_nilTexNoCopy, "@48@0:8^v16Q24@32@?40"},
            {"newVisibleFunctionTableWithDescriptor:", (IMP)xcmDev_nil1, "@24@0:8@16"},
            {"reserveResourceIndicesForResourceType:indices:indexCount:", (IMP)xcmDev_noopReserve, "v40@0:8Q16^Q24Q32"},
            {"resourcePatchingTypeForResourceType:", (IMP)xcmDev_zeroU1, "Q24@0:8Q16"},
            {"newCommandQueue", (IMP)xcmDev_newCommandQueue, "@16@0:8"},
            {"newCommandQueueWithMaxCommandBufferCount:", (IMP)xcmDev_newCommandQueueMax, "@24@0:8Q16"},
            {"newBufferWithLength:options:", (IMP)xcmDev_newBufferLen, "@32@0:8Q16Q24"},
            {"newBufferWithBytes:length:options:", (IMP)xcmDev_newBufferBytes, "@40@0:8^v16Q24Q32"},
            {"newBufferWithBytesNoCopy:length:options:deallocator:", (IMP)xcmDev_newBufferNoCopy, "@48@0:8^v16Q24Q32@?40"},
            {"xcmNoCopyStats", (IMP)xcmDev_noCopyStats, "@16@0:8"},
            {"newTextureWithDescriptor:", (IMP)xcmDev_newTexture, "@24@0:8@16"},
            {"newTextureWithDescriptor:iosurface:plane:", (IMP)xcmDev_newTextureIOSurface, "@40@0:8@16^{__IOSurface=}24Q32"},
            {"newTextureWithDescriptor:iosurface:plane:slice:", (IMP)xcmDev_newTextureIOSurfaceSlice, "@48@0:8@16^{__IOSurface=}24Q32Q40"},
            {"newDefaultLibrary", (IMP)xcmDev_newDefaultLibrary, "@16@0:8"},
            {"newDefaultLibraryWithBundle:error:", (IMP)xcmDev_newDefaultLibraryWithBundle, "@32@0:8@16^@24"},
            {"newLibraryWithSource:options:error:", (IMP)xcmDev_newLibraryWithSource, "@40@0:8@16@24^@32"},
            {"newLibraryWithSource:options:completionHandler:", (IMP)xcmDev_newLibraryWithSourceAsync, "v40@0:8@16@24@?32"},
            {"newLibraryWithData:error:", (IMP)xcmDev_newLibraryWithData, "@32@0:8@16^@24"},
            {"newLibraryWithURL:error:", (IMP)xcmDev_newLibraryWithURL, "@32@0:8@16^@24"},
            {"newLibraryWithFile:error:", (IMP)xcmDev_newLibraryWithFile, "@32@0:8@16^@24"},
            {"newLibraryWithStitchedDescriptor:error:", (IMP)xcmDev_newLibraryWithStitched, "@32@0:8@16^@24"},
            {"newLibraryWithStitchedDescriptor:destinationBinaryArchive:error:", (IMP)xcmDev_newLibraryWithStitchedArchive, "@40@0:8@16@24^@32"},
            {"newLibraryWithStitchedDescriptor:completionHandler:", (IMP)xcmDev_newLibraryWithStitchedAsync, "v32@0:8@16@?24"},
            {"newComputePipelineStateWithFunction:error:", (IMP)xcmDev_newComputePSO, "@32@0:8@16^@24"},
            {"newComputePipelineStateWithFunction:options:reflection:error:", (IMP)xcmDev_newComputePSOOpts, "@48@0:8@16Q24^@32^@40"},
            {"newComputePipelineStateWithDescriptor:error:", (IMP)xcmDev_newComputePSODescSimple, "@32@0:8@16^@24"},
            {"newComputePipelineStateWithDescriptor:options:reflection:error:", (IMP)xcmDev_newComputePSODesc, "@48@0:8@16Q24^@32^@40"},
            {"newComputePipelineStateWithFunction:completionHandler:", (IMP)xcmDev_newComputePSOAsync, "v32@0:8@16@?24"},
            {"newComputePipelineStateWithFunction:options:completionHandler:", (IMP)xcmDev_newComputePSOOptsAsync, "v40@0:8@16Q24@?32"},
            {"newComputePipelineStateWithDescriptor:options:completionHandler:", (IMP)xcmDev_newComputePSODescAsync, "v40@0:8@16Q24@?32"},
            {"newRenderPipelineStateWithDescriptor:error:", (IMP)xcmDev_newRenderPSO, "@32@0:8@16^@24"},
            {"newRenderPipelineStateWithDescriptor:options:reflection:error:", (IMP)xcmDev_newRenderPSOOpts, "@48@0:8@16Q24^@32^@40"},
            {"newSamplerStateWithDescriptor:", (IMP)xcmDev_newSampler, "@24@0:8@16"},
            {"newDepthStencilStateWithDescriptor:", (IMP)xcmDev_newDepthStencil, "@24@0:8@16"},
            {"newEvent", (IMP)xcmDev_newEvent, "@16@0:8"},
            {"newSharedEvent", (IMP)xcmDev_newSharedEvent, "@16@0:8"},
            {"newSharedEventWithOptions:", (IMP)xcmDev_newSharedEventOpts, "@24@0:8Q16"},
            {"newSharedEventWithHandle:", (IMP)xcmDev_newSharedEventWithHandle, "@24@0:8@16"},
            {"newFence", (IMP)xcmDev_newFence, "@16@0:8"},
            {"newHeapWithDescriptor:", (IMP)xcmDev_newHeap, "@24@0:8@16"},
            {"heapTextureSizeAndAlignWithDescriptor:", (IMP)xcmDev_heapTexSizeAndAlign, "{?=QQ}24@0:8@16"},
            {"heapBufferSizeAndAlignWithLength:options:", (IMP)xcmDev_heapBufSizeAndAlign, "{?=QQ}32@0:8Q16Q24"},
        };
        for (const auto &e : entries)
            class_addMethod(cls, sel_registerName(e.sel), e.imp, e.types);
        Protocol *mtlDevProto = objc_getProtocol("MTLDevice");
        if (mtlDevProto) class_addProtocol(cls, mtlDevProto);
        // MTLAddDevice asserts [newDevice conformsToProtocol:@protocol(MTLDeviceSPI)] (Metal's own device list).
        Protocol *mtlDevSPI = objc_getProtocol("MTLDeviceSPI");
        if (!mtlDevSPI) fprintf(stderr, "XnuCpuMetal: no MTLDeviceSPI protocol in the runtime\n");
        if (mtlDevSPI) class_addProtocol(cls, mtlDevSPI);
        objc_registerClassPair(cls);
    });
    return cls;
}

static void fillBaseLimits(id device) {
    Class base = objc_getClass("_MTLDevice");
    SEL limitsSel = sel_registerName("limits");
    if (!base || !device || ![device isKindOfClass:base] || !class_getInstanceMethod(base, limitsSel)) return;
    uint8_t *limits = ((uint8_t *(*)(id, SEL))objc_msgSend)(device, limitsSel);
    ptrdiff_t at = limits - (uint8_t *)(__bridge void *)device;
    ptrdiff_t instance = (ptrdiff_t)class_getInstanceSize(base);
    if (!limits || at <= 0 || at >= instance) return;
    ptrdiff_t end = instance;
    bool found = false;
    unsigned count = 0;
    Ivar *ivars = class_copyIvarList(base, &count);
    for (unsigned i = 0; i < count; i++) {
        ptrdiff_t off = ivar_getOffset(ivars[i]);
        if (off == at) found = true;
        else if (off > at && off < end) end = off;
    }
    free(ivars);
    if (!found || end - at < 8) return;
    size_t size = (size_t)(end - at);
    struct LimitVal { const char *sel; uint64_t val; };
    const LimitVal kLimits[] = {
        {"maxTextureWidth1D", 16384},
        {"maxTextureWidth2D", 16384},
        {"maxTextureHeight2D", 16384},
        {"maxTextureWidth3D", 2048},
        {"maxTextureHeight3D", 2048},
        {"maxTextureDepth3D", 2048},
        {"maxTextureLayers", 2048},
        {"maxColorAttachments", 8},
        {"maxThreadgroupMemoryLength", 32768},
        {"maxBufferLength", xcmDev_maxBufferLength(device, nullptr)},
        {"maxFramebufferStorageBits", 512},
        {"maxTotalComputeThreadsPerThreadgroup", 1024},
        {"maxComputeSamplers", 16},
        {"maxFragmentSamplers", 16},
        {"maxVertexSamplers", 16},
        {"maxComputeTextures", 128},
        {"maxFragmentTextures", 128},
        {"maxVertexTextures", 128},
        {"maxComputeBuffers", 31},
        {"maxFragmentBuffers", 31},
        {"maxVertexBuffers", 31},
        {"maxVertexAttributes", 31},
        {"maxInterpolants", 32},
        {"maxViewports", 16},
        {"maxCustomSamplePositions", 0},
        {"linearTextureAlignmentBytes", 64},
        {"linearTextureArrayAlignmentBytes", 16},
        {"linearTextureArrayAlignmentSlice", 128},
        {"minConstantBufferAlignmentBytes", 4},
        {"minBufferNoCopyAlignmentBytes", 4096},
        {"maxComputeThreadgroupMemoryAlignmentBytes", 16},
    };
    for (const auto &lv : kLimits) {
        SEL s = sel_registerName(lv.sel);
        Method orig = class_getInstanceMethod(base, s);
        if (!orig || method_getNumberOfArguments(orig) != 2) continue;
        char ret = method_getTypeEncoding(orig)[0];
        if (ret != 'Q' && ret != 'I') continue;
        auto getter = (NSUInteger (*)(id, SEL))method_getImplementation(orig);
        for (size_t off = 0; off + 4 <= size; off += 4) {
            uint32_t saved;
            memcpy(&saved, limits + off, 4);
            uint32_t marker = 0x5a17c000u | (uint32_t)(off & 0xfff);
            memcpy(limits + off, &marker, 4);
            NSUInteger seen = getter(device, s);
            memcpy(limits + off, &saved, 4);
            if ((uint32_t)seen != marker || (seen >> 32) != 0) continue;
            bool wide = false;
            if (off + 8 <= size) {
                uint32_t next, one = 1;
                memcpy(&next, limits + off + 4, 4);
                memcpy(limits + off, &marker, 4);
                memcpy(limits + off + 4, &one, 4);
                wide = (getter(device, s) >> 32) == 1;
                memcpy(limits + off, &saved, 4);
                memcpy(limits + off + 4, &next, 4);
            }
            if (wide) {
                memcpy(limits + off, &lv.val, 8);
            } else {
                uint32_t narrow = lv.val > UINT32_MAX ? UINT32_MAX : (uint32_t)lv.val;
                memcpy(limits + off, &narrow, 4);
            }
            break;
        }
    }
}

static void *xcmLoadDirectDriver(const std::string &dylibPath) {
    if (dylibPath.empty()) return nullptr;
    void *handle = dlopen(dylibPath.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        const char *err = dlerror();
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: dlopen(%{public}s) failed: %{public}s",
                     dylibPath.c_str(), err ?: "?");
        return nullptr;
    }
    // VK_LUNARG_direct_driver_loading requires ICD loader interface version >= 7
    // (Mesa lavapipe and Venus support v7; older ICDs like MoltenVK 1.4.2 report v5
    // and fall back to manifest-based loading).
    uint32_t ver = 7;
    auto negotiate = (int32_t (*)(uint32_t *))dlsym(handle, "vk_icdNegotiateLoaderICDInterfaceVersion");
    if (!negotiate || negotiate(&ver) != 0 || ver < 7) {
        return nullptr;
    }
    void *pfn = dlsym(handle, "vk_icdGetInstanceProcAddr");
    if (!pfn) {
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: dlsym(vk_icdGetInstanceProcAddr) in %{public}s failed",
                     dylibPath.c_str());
        return nullptr;
    }
    return pfn;
}

static std::string xcmResolveIcdLibraryPath(const std::string &icdJsonPath) {
    if (icdJsonPath.empty() || icdJsonPath.find(':') != std::string::npos) return {};
    NSData *data = [NSData dataWithContentsOfFile:@(icdJsonPath.c_str())];
    if (!data) return {};
    id obj = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    if (![obj isKindOfClass:[NSDictionary class]]) return {};
    id icd = ((NSDictionary *)obj)[@"ICD"];
    if (![icd isKindOfClass:[NSDictionary class]]) return {};
    id libPath = ((NSDictionary *)icd)[@"library_path"];
    if (![libPath isKindOfClass:[NSString class]] || [(NSString *)libPath length] == 0) return {};
    NSString *lp = (NSString *)libPath;
    if ([lp hasPrefix:@"/"]) return lp.fileSystemRepresentation;
    NSString *dir = [@(icdJsonPath.c_str()) stringByDeletingLastPathComponent];
    NSString *full = [[dir stringByAppendingPathComponent:lp] stringByStandardizingPath];
    return full.fileSystemRepresentation;
}

static id xcmMakeDeviceObject(unsigned port);

// What the registry has of the device, when it is of the driver this process would open (gCaps, gCapsKnown).
static bool xcmCapsFromRegistry(unsigned port, const char *backend) {
    if (!port) return false;
    CFTypeRef p = IORegistryEntryCreateCFProperty(port, CFSTR("XnuMetalCaps"), kCFAllocatorDefault, 0);
    if (!p) return false;
    bool ok = false;
    if (CFGetTypeID(p) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)p) == (CFIndex)sizeof(XcmCaps)) {
        XcmCaps c;
        memcpy(&c, CFDataGetBytePtr((CFDataRef)p), sizeof(c));
        c.backend[sizeof(c.backend) - 1] = 0; c.name[sizeof(c.name) - 1] = 0;
        if (c.magic == kXcmCapsMagic && c.version == kXcmCapsVersion && !strcmp(c.backend, backend) &&
            c.nFamilies <= sizeof(c.families) / sizeof(c.families[0])) {
            gCaps = c;
            ok = true;
        }
    }
    CFRelease(p);
    return ok;
}

// The open device's answers to the registry, for the processes that start later. Once a boot, and only WindowServer's
// user or root may (the kext checks): any other process leaves it to them.
static void xcmCapsToRegistry(unsigned port, const char *backend) {
    if (!port || (getuid() != 0 && getuid() != 88)) return;
    CFTypeRef have = IORegistryEntryCreateCFProperty(port, CFSTR("XnuMetalCaps"), kCFAllocatorDefault, 0);
    if (have) { CFRelease(have); return; }
    XcmCaps c = {};
    c.magic = kXcmCapsMagic; c.version = kXcmCapsVersion;
    strlcpy(c.backend, backend, sizeof(c.backend));
    if (xm2v_device_name(gXm2vDeviceOpened, c.name, sizeof(c.name)) <= 0) c.name[0] = 0;
    c.maxBufferLength = xm2v_device_max_buffer_length(gXm2vDeviceOpened);
    c.threads[0] = c.threads[1] = c.threads[2] = 256;
    xm2v_device_max_threads_per_threadgroup(gXm2vDeviceOpened, c.threads);
    for (int64_t f : kXcmCapsFamilies) {
        c.families[c.nFamilies].family = f;
        c.families[c.nFamilies].yes = xm2v_device_supports_family(gXm2vDeviceOpened, f);
        c.nFamilies++;
    }
    uint32_t scMask = 0;
    for (NSUInteger sc : { (NSUInteger)1, (NSUInteger)2, (NSUInteger)4, (NSUInteger)8, (NSUInteger)16 }) {
        if (xm2v_device_supports_texture_sample_count(gXm2vDeviceOpened, sc))
            scMask |= (1u << sc);
    }
    c.sampleCountMask = scMask;
    c.hasUnifiedMemory = xm2v_device_has_unified_memory(gXm2vDeviceOpened) ? 1u : 0u;
    c.workingSetMiB = (uint32_t)(xm2v_device_recommended_working_set_size(gXm2vDeviceOpened) >> 20);
    io_connect_t conn = IO_OBJECT_NULL;
    if (IOServiceOpen(port, mach_task_self(), 0x584e4452 /* 'XNDR': the bridge's user client */, &conn) != KERN_SUCCESS) return;
    kern_return_t kr = IOConnectCallStructMethod(conn, 3, &c, sizeof(c), nullptr, nullptr);
    IOServiceClose(conn);
    if (kr != KERN_SUCCESS) os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: the device's capabilities were not taken by the kernel (%#x)", kr);
}

extern "C" id xnu_cpu_metal_open_device_direct(const char *loader, void *direct_driver_pfn,
                                               const char *icd_json, const char *cache_dir, unsigned port) {
    if (gSingletonDevice) return gSingletonDevice;
    gXm2vDeviceOpened = xm2v_device_open_direct(loader, direct_driver_pfn, icd_json, cache_dir);
    if (!gXm2vDeviceOpened) {
        const char *err = xm2v_last_error();
        fprintf(stderr, "XnuCpuMetal: xm2v_device_open failed (cache=%s): %s\n", cache_dir ?: "(null)", err ?: "?");
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: xm2v_device_open failed (prog=%{public}s uid=%u cache=%{public}s): %{public}s",
                     getprogname(), (unsigned)getuid(), cache_dir ?: "(null)", err ?: "?");
        return nil;
    }
    return xcmMakeDeviceObject(port);
}

// The Metal device object. The bridge's device is open, or is being opened and its answers are in gCaps.
static id xcmMakeDeviceObject(unsigned port) {
    if (port) {
        uint64_t rid = 0;
        if (IORegistryEntryGetRegistryEntryID(port, &rid) == KERN_SUCCESS && rid != 0)
            gRegistryID = rid;
    }
    Class cls = createBackendDeviceClass();
    id dev = [[cls alloc] init];
    fillBaseLimits(dev);
    xcm_iogpu::install(dev, port);
    gSingletonDevice = dev;
    return dev;
}

extern "C" id xnu_cpu_metal_open_device(const char *loader, const char *icd_json, const char *cache_dir, unsigned port) {
    return xnu_cpu_metal_open_device_direct(loader, nullptr, icd_json, cache_dir, port);
}

/* ======================== Bundle Principal Class ======================== */

@interface XnuCpuMetalDevice : IOGPUMetalDevice
- (id)initWithAcceleratorPort:(unsigned)port;
- (id)initWithAcceleratorPort:(unsigned)port options:(unsigned long long)options;
@end

@implementation XnuCpuMetalDevice

- (id)initWithAcceleratorPort:(unsigned)port options:(unsigned long long)options {
    (void)options;
    return [self initWithAcceleratorPort:port];
}

- (id)initWithAcceleratorPort:(unsigned)port {
    static NSMutableArray *kept;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ kept = [NSMutableArray array]; });
    @synchronized(kept) { [kept addObject:self]; }

    // One device a process, whichever thread asks first: a second one waits here and gets the first one's.
    static std::mutex openLock;
    std::lock_guard<std::mutex> opening(openLock);
    if (gSingletonDevice) return gSingletonDevice;

    Dl_info info = {};
    std::string contentsDir;
    if (dladdr((const void *)&xnu_cpu_metal_open_device, &info) && info.dli_fname) {
        std::string execPath(info.dli_fname);
        size_t pos = execPath.rfind("/MacOS/");
        if (pos != std::string::npos) contentsDir = execPath.substr(0, pos);
    }

    std::string loader = contentsDir.empty() ? "libvulkan.1.dylib" : (contentsDir + "/Frameworks/libvulkan.1.dylib");
    std::string lvpIcd = contentsDir.empty() ? "" : (contentsDir + "/Resources/lvp_icd.aarch64.json");
    std::string venusIcd = contentsDir.empty() ? "" : (contentsDir + "/Resources/virtio_icd.aarch64.json");
    std::string lvpDylib = contentsDir.empty() ? "" : (contentsDir + "/Frameworks/libvulkan_lvp.dylib");
    std::string venusDylib = contentsDir.empty() ? "" : (contentsDir + "/Frameworks/libvulkan_virtio.dylib");

    // The overrides name code to load into the process: never honoured where the environment is not the process's own
    // (set-id programs), as dyld ignores DYLD_* there.
    auto xcmEnv = [](const char *name) -> const char * { return issetugid() ? nullptr : getenv(name); };
    const char *envLoader = xcmEnv("XNU_CPU_METAL_LOADER");
    if (envLoader && envLoader[0]) loader = envLoader;
    const char *envDriver = xcmEnv("XNU_CPU_METAL_DRIVER");
    const char *envIcd = xcmEnv("XNU_CPU_METAL_ICD");
    const char *envBackend = xcmEnv("XNU_CPU_METAL_BACKEND");

    bool useVenus = false;
    bool forcedBackend = false;
    bool customDriver = (envDriver && envDriver[0]) || (envIcd && envIcd[0]);
    std::string directDylib;
    std::string icdJson;
    if (envDriver && envDriver[0]) {
        directDylib = envDriver;
    } else if (envIcd && envIcd[0]) {
        icdJson = envIcd;
        // Single-ICD JSON: resolve library_path and load via VK_LUNARG_direct_driver_loading
        // (works in secure mode and avoids scanning icd.d). Multi-ICD colon lists fall back to env.
        directDylib = xcmResolveIcdLibraryPath(icdJson);
    } else {
        if (envBackend && strcasecmp(envBackend, "venus") == 0) {
            useVenus = true;
            forcedBackend = true;
        } else if (envBackend && strcasecmp(envBackend, "lavapipe") == 0) {
            useVenus = false;
            forcedBackend = true;
        } else {
            io_service_t drmSvc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("XnuDrm"));
            if (drmSvc) {
                IOObjectRelease(drmSvc);
                struct stat st = {};
                if (!venusDylib.empty() && stat(venusDylib.c_str(), &st) == 0) useVenus = true;
            }
        }
        directDylib = useVenus ? venusDylib : lvpDylib;
        icdJson = useVenus ? venusIcd : lvpIcd;
    }

    // IOSurfaces read/written by this Metal device must be linear uncompressed rows (WindowServer/QuartzCore).
    // Use in-memory NSRegistrationDomain (never persisted to any app's plist on disk).
    [[NSUserDefaults standardUserDefaults] registerDefaults:@{@"CAEnableIOSurfaceCompression": @NO}];

    char cacheDir[512] = {};
    auto tryCacheDir = [&](const char *path) -> bool {
        if (!path || !path[0]) return false;
        mkdir(path, 0700);
        // Verify actual file-creation permission (matches metal2vulkan ShaderCache write probe;
        // prevents WindowServer uid=88 from failing on root-owned or sandboxed directories).
        char probe[560];
        snprintf(probe, sizeof(probe), "%s/.xcm_probe_%d", path, (int)getpid());
        int fd = open(probe, O_CREAT | O_WRONLY | O_TRUNC, 0600);
        if (fd >= 0) {
            close(fd);
            unlink(probe);
            strlcpy(cacheDir, path, sizeof(cacheDir));
            return true;
        }
        return false;
    };
    const char *envCache = getenv("XNU_CPU_METAL_CACHE_DIR");
    if (!tryCacheDir(envCache)) {
        char darwinCache[512] = {};
        bool ok = false;
        if (confstr(_CS_DARWIN_USER_CACHE_DIR, darwinCache, sizeof(darwinCache) - 32) > 0) {
            strlcat(darwinCache, "xnu-cpu-metal-m2v", sizeof(darwinCache));
            ok = tryCacheDir(darwinCache);
        }
        if (!ok && confstr(_CS_DARWIN_USER_TEMP_DIR, darwinCache, sizeof(darwinCache) - 32) > 0) {
            strlcat(darwinCache, "xnu-cpu-metal-m2v", sizeof(darwinCache));
            ok = tryCacheDir(darwinCache);
        }
        if (!ok) {
            NSString *tmp = NSTemporaryDirectory();
            if (tmp.length > 0) {
                snprintf(darwinCache, sizeof(darwinCache), "%s/xnu-cpu-metal-%u", tmp.fileSystemRepresentation, (unsigned)getuid());
                ok = tryCacheDir(darwinCache);
            }
        }
        if (!ok) {
            char fallback[128];
            snprintf(fallback, sizeof(fallback), "/var/tmp/xnu-cpu-metal-%u", (unsigned)getuid());
            ok = tryCacheDir(fallback);
        }
        if (!ok) {
            char fallback[128];
            snprintf(fallback, sizeof(fallback), "/tmp/xnu-cpu-metal-%u", (unsigned)getuid());
            tryCacheDir(fallback);
        }
    }
    // None takes a write (a sandboxed process): the shaders are kept in memory alone
    if (!cacheDir[0])
        fprintf(stderr, "XnuCpuMetal: %s[%d]: no directory takes the shader cache: shaders are kept in memory alone\n",
                getprogname(), (int)getpid());

    auto configureLavapipeEnv = [&]() {
        // Configure Mesa lavapipe LLVM JIT disk cache (bounded, overridable by caller).
        if (cacheDir[0]) {
            char mesaCache[544];
            snprintf(mesaCache, sizeof(mesaCache), "%s/mesa", cacheDir);
            mkdir(mesaCache, 0700);
            setenv("MESA_SHADER_CACHE_DIR", mesaCache, 0);
        }
        setenv("MESA_SHADER_CACHE_MAX_SIZE", "256M", 0);

        // Multi-VM safe lavapipe thread default: 0 (inline, no worker threads) on 1-CPU hosts,
        // capped at 2 on multi-core hosts; always overridable via LP_NUM_THREADS.
        if (!getenv("LP_NUM_THREADS")) {
            int ncpu = 1;
            size_t sz = sizeof(ncpu);
            if (sysctlbyname("hw.ncpu", &ncpu, &sz, nullptr, 0) != 0 || ncpu < 1) ncpu = 1;
            int lpThreads = (ncpu <= 1) ? 0 : (ncpu > 2 ? 2 : ncpu);
            char buf[16];
            snprintf(buf, sizeof(buf), "%d", lpThreads);
            setenv("LP_NUM_THREADS", buf, 0);
        }
    };

    // Diagnostics (XNU_CPU_METAL_TRACE, metal2vulkan's METAL2VULKAN_* logs, Mesa's) go to stderr, which launchd gives a
    // daemon as /dev/null: XNU_CPU_METAL_STDERR=<path> appends them to <path>.<pid> instead.
    if (const char *path = xcmEnv("XNU_CPU_METAL_STDERR"); path && path[0]) {
        char file[600];
        int n = snprintf(file, sizeof(file), "%s.%d", path, (int)getpid());
        if (n > 0 && (size_t)n < sizeof(file)) {
            int fd = open(file, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
            if (fd >= 0) {
                fflush(stderr);
                if (dup2(fd, STDERR_FILENO) >= 0) setvbuf(stderr, nullptr, _IOLBF, 0);
                if (fd != STDERR_FILENO) close(fd);
            }
        }
    }

    bool useRemote = (xcmEnv("XM2V_REMOTE") != nullptr);
    if (!useRemote) {
        char bargs[1024] = {};
        size_t blen = sizeof(bargs) - 1;
        if (sysctlbyname("kern.bootargs", bargs, &blen, nullptr, 0) == 0) {
            const char *p = strstr(bargs, "xm2v-remote=");
            useRemote = p && (p == bargs || p[-1] == ' ') && p[12] != '0';
        }
    }

    if (!customDriver && !useVenus && !useRemote) configureLavapipeEnv();

    // The driver this process opens by itself (no override names another), where its device is one to open behind the
    // Metal device: what the registry's answers must be of. Venus and xm2v-remote wait on the host and load no image
    // behind the Metal device; lavapipe's open builds LLVM's JIT which acquires dyld's lock.
    const char *backend = nullptr;
    if (!customDriver && !forcedBackend && !(envLoader && envLoader[0])) {
        if (useRemote) backend = "remote";
        else if (useVenus) backend = "venus";
    }

    void *directPfn = (useRemote || directDylib.empty()) ? nullptr : xcmLoadDirectDriver(directDylib);

    // Behind the Metal device nothing is loaded: the caller may be inside an image's initializer under a dlopen, where
    // dyld lets no other thread load an image until the initializer returns, and a thread that loads one behind a
    // caller waiting for the device would wait for the caller. In remote mode libxnu_m2v is already linked and loads no
    // Vulkan driver; in Venus mode both driver and Vulkan loader are loaded on the caller's thread (patches/metal2vulkan/0005).
    bool readyBehind = useRemote || (directPfn && dlopen(loader.c_str(), RTLD_NOW | RTLD_LOCAL));
    if (backend && readyBehind && xcmCapsFromRegistry(port, backend)) {
        gCapsKnown = true;
        gDeviceOpenGroup = dispatch_group_create();
        dispatch_group_enter(gDeviceOpenGroup);
        gDeviceOpening.store(true, std::memory_order_release);
        std::string cache(cacheDir);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
            Xm2vDevice *d = xm2v_device_open_direct(loader.c_str(), directPfn, icdJson.c_str(), cache.c_str());
            if (!d) {
                // Metal has this process's device already, with the answers of the device WindowServer opened: no other
                // driver can stand in for it now (lavapipe's limits are not the bridge's), and a device that makes
                // nothing would fail later, somewhere else. The process stops here and says why.
                const char *err = xm2v_last_error();
                fprintf(stderr, "XnuCpuMetal: the %s device did not open behind its Metal device: %s\n", backend, err ?: "?");
                os_log_fault(OS_LOG_DEFAULT, "XnuCpuMetal: the %{public}s device did not open behind its Metal device (prog=%{public}s uid=%u): %{public}s",
                             backend, getprogname(), (unsigned)getuid(), err ?: "?");
                abort();
            }
            gXm2vDeviceOpened = d;
            gDeviceOpening.store(false, std::memory_order_release);
            dispatch_group_leave(gDeviceOpenGroup);
        });
        return xcmMakeDeviceObject(port);
    }

    id dev = nil;
    if (useRemote || directPfn || !icdJson.empty()) {
        dev = xnu_cpu_metal_open_device_direct(loader.c_str(), directPfn, icdJson.c_str(), cacheDir, port);
        if (dev && backend) xcmCapsToRegistry(port, backend);
    }
    if (!dev && useVenus && !forcedBackend && !customDriver && !lvpDylib.empty()) {
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: Venus backend open failed (%{public}s), falling back to lavapipe",
                     xm2v_last_error() ?: "?");
        configureLavapipeEnv();
        void *lvpPfn = xcmLoadDirectDriver(lvpDylib);
        dev = xnu_cpu_metal_open_device_direct(loader.c_str(), lvpPfn, lvpIcd.c_str(), cacheDir, port);
    }
    return dev;
}

@end
