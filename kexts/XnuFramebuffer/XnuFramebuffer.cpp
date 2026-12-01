// SPDX-License-Identifier: APSL-2.0
// XnuFramebuffer: Intel x86_64 IOFramebuffer driver backed by the host-reserved
// boot_args.Video framebuffer (xnu.ko fb_width/fb_height/fb_dump).
//
// Exposes the linear 32-bit BGRA framebuffer to Apple's IOGraphicsFamily
// (IODisplayWrangler, IODisplayConnect, AppleDisplay, IOFramebufferUserClient)
// with a synthetic VESA EDID 1.3 block and a 60 Hz VBL timer interrupt so
// CoreGraphics / SkyLight / userspace IOKit clients can map and render directly
// into the host-visible framebuffer with zero copies.

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <libkern/c++/OSSerialize.h>
#include <pexpert/pexpert.h>
#include <string.h>

class IOSurface;
class IOSurfaceRoot;

// Kernel KPIs exported by com.apple.iokit.IOSurface (BootKernelExtensions.kc).
IOSurface *ioSurfaceRootLookup(IOSurfaceRoot *root, uint32_t surfaceID, task_t task)
    __asm("__ZN13IOSurfaceRoot13lookupSurfaceEjP4task");
uint64_t ioSurfaceWidth(const IOSurface *) __asm("__ZNK9IOSurface8getWidthEv");
uint64_t ioSurfaceHeight(const IOSurface *) __asm("__ZNK9IOSurface9getHeightEv");
uint64_t ioSurfaceBytesPerRow(const IOSurface *) __asm("__ZNK9IOSurface14getBytesPerRowEv");
uint64_t ioSurfaceBaseOffset(const IOSurface *) __asm("__ZNK9IOSurface13getBaseOffsetEv");
uint32_t ioSurfacePixelFormat(const IOSurface *) __asm("__ZNK9IOSurface14getPixelFormatEv");
IOMemoryDescriptor *ioSurfaceMemory(const IOSurface *) __asm("__ZNK9IOSurface19getMemoryDescriptorEv");

namespace {

constexpr IODisplayModeID kXnuModeID = 1;
constexpr uint32_t kVblPeriodUs = 16667;  // ~60 Hz
constexpr uint32_t kDefaultClearBGRA = 0xff1a1d24U;

void buildEdid13(uint8_t edid[128], uint32_t w, uint32_t h)
{
  memset(edid, 0, 128);
  // Fixed header
  static const uint8_t hdr[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
  memcpy(edid, hdr, 8);

  // Manufacturer "XNU" (24, 14, 21), product 0x2600, serial 1, week 1, year 2026 (36)
  edid[8] = 0x61;
  edid[9] = 0xd5;
  edid[10] = 0x00;
  edid[11] = 0x26;
  edid[12] = 0x01;
  edid[16] = 1;
  edid[17] = 36;
  // EDID version 1.3
  edid[18] = 1;
  edid[19] = 3;
  // Digital input, physical size in cm (~96 DPI), gamma 2.2, RGB + preferred timing
  uint32_t hMm = (w * 254U) / 960U;
  uint32_t vMm = (h * 254U) / 960U;
  if (hMm < 100) hMm = 100;
  if (vMm < 100) vMm = 100;
  edid[20] = 0x80;
  edid[21] = static_cast<uint8_t>((hMm + 5) / 10);
  edid[22] = static_cast<uint8_t>((vMm + 5) / 10);
  edid[23] = 120;
  edid[24] = 0x0a;

  // sRGB chromaticity coordinates
  static const uint8_t chroma[10] = {0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54};
  memcpy(edid + 25, chroma, 10);
  // Unused standard timings (0x01 0x01 x 8)
  for (int i = 38; i < 54; i++)
    edid[i] = 0x01;

  // Detailed Timing Descriptor #1 (bytes 54..71) for w x h @ 60 Hz
  uint32_t hBlank = 160;
  uint32_t vBlank = 30;
  uint32_t hSyncOff = 48;
  uint32_t hSyncPulse = 32;
  uint32_t vSyncOff = 3;
  uint32_t vSyncPulse = 6;
  uint64_t pclkHz = static_cast<uint64_t>(w + hBlank) * (h + vBlank) * 60ULL;
  uint32_t pclk10k = static_cast<uint32_t>((pclkHz + 5000ULL) / 10000ULL);
  if (pclk10k > 0xffffU) pclk10k = 0xffffU;

  uint8_t *d = edid + 54;
  d[0] = static_cast<uint8_t>(pclk10k & 0xff);
  d[1] = static_cast<uint8_t>((pclk10k >> 8) & 0xff);
  d[2] = static_cast<uint8_t>(w & 0xff);
  d[3] = static_cast<uint8_t>(hBlank & 0xff);
  d[4] = static_cast<uint8_t>(((w >> 4) & 0xf0) | ((hBlank >> 8) & 0x0f));
  d[5] = static_cast<uint8_t>(h & 0xff);
  d[6] = static_cast<uint8_t>(vBlank & 0xff);
  d[7] = static_cast<uint8_t>(((h >> 4) & 0xf0) | ((vBlank >> 8) & 0x0f));
  d[8] = static_cast<uint8_t>(hSyncOff & 0xff);
  d[9] = static_cast<uint8_t>(hSyncPulse & 0xff);
  d[10] = static_cast<uint8_t>(((vSyncOff & 0x0f) << 4) | (vSyncPulse & 0x0f));
  d[11] = static_cast<uint8_t>((((hSyncOff >> 8) & 3) << 6) | (((hSyncPulse >> 8) & 3) << 4) |
                               (((vSyncOff >> 4) & 3) << 2) | ((vSyncPulse >> 4) & 3));
  d[12] = static_cast<uint8_t>(hMm & 0xff);
  d[13] = static_cast<uint8_t>(vMm & 0xff);
  d[14] = static_cast<uint8_t>(((hMm >> 4) & 0xf0) | ((vMm >> 8) & 0x0f));
  d[15] = 0;
  d[16] = 0;
  d[17] = 0x1e;  // digital separate, +hsync, +vsync

  // Monitor Range Limits descriptor (bytes 72..89)
  static const uint8_t rangeDesc[18] = {
    0x00, 0x00, 0x00, 0xfd, 0x00,
    50, 75, 30, 120, 30, 0x00, 0x0a,
    0x20, 0x20, 0x20, 0x20, 0x20, 0x20
  };
  memcpy(edid + 72, rangeDesc, 18);

  // Monitor Name descriptor (bytes 90..107): "xnulinux FB"
  static const uint8_t nameDesc[18] = {
    0x00, 0x00, 0x00, 0xfc, 0x00,
    'x', 'n', 'u', 'l', 'i', 'n', 'u', 'x', ' ', 'F', 'B', '\n', ' '
  };
  memcpy(edid + 90, nameDesc, 18);

  // Dummy descriptor (bytes 108..125)
  edid[111] = 0x10;

  // Checksum
  uint8_t sum = 0;
  for (int i = 0; i < 127; i++)
    sum = static_cast<uint8_t>(sum + edid[i]);
  edid[127] = static_cast<uint8_t>(0 - sum);
}

struct XnuInterruptRec {
  IOSelect type;
  IOFBInterruptProc proc;
  OSObject *target;
  void *ref;
  bool enabled;
};

}  // namespace

// Dedicated provider nub matched on IOResources when a host framebuffer is configured.
// Keeps IOResources unopened exclusively while giving IOFramebuffer a dedicated provider.
class XnuDisplayNub : public IOService {
  OSDeclareDefaultStructors(XnuDisplayNub)

public:
  bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(XnuDisplayNub, IOService)

bool XnuDisplayNub::start(IOService *provider)
{
  if (!IOService::start(provider))
    return false;

  PE_Video v = {};
  IOPlatformExpert *pe = getPlatform();
  if (!pe || pe->getConsoleInfo(&v) != kIOReturnSuccess ||
      !v.v_baseAddr || !v.v_width || !v.v_height || !v.v_rowBytes)
    return false;

  setProperty("device_type", "display");
  setProperty("IOName", "display");
  // PCI Display Controller class-code (0x030000) so IOPresentment's
  // ioPresentmentGetNodeMap groups XnuFramebuffer, XnuCpuMetalAccelerator,
  // and AppleGraphicsDeviceControl under this shared parent node.
  uint32_t classCode = 0x00030000U;
  uint32_t vendorId = 0x1002U;
  uint32_t deviceId = 0x67dfU;
  setProperty("class-code", &classCode, sizeof(classCode));
  setProperty("vendor-id", &vendorId, sizeof(vendorId));
  setProperty("device-id", &deviceId, sizeof(deviceId));
  registerService();

  // Publish XnuAGDC (AppleGraphicsDeviceControl) as the child of XnuDisplayNub
  // and parent of both XnuFramebuffer and XnuCpuMetalAccelerator so:
  //   - AppleGPUWrangler groups gpuc + fb + accel into a single GPU entry
  //     (no 60 s GPUWranglerWaitForPublish timeout for an orphaned gpuc).
  //   - IOPresentment walks up recursively to XnuDisplayNub (class-code 0x030000)
  //     and associates XnuAGDC, XnuFramebuffer, and XnuCpuMetalAccelerator.
  if (OSObject *obj = OSMetaClass::allocClassWithName("XnuAGDC")) {
    if (IOService *agdc = OSDynamicCast(IOService, obj)) {
      if (agdc->init() && agdc->attach(this)) {
        if (!agdc->start(this))
          agdc->detach(this);
      }
    }
    obj->release();
  }
  return true;
}

class XnuIntelFramebuffer;
// Named XnuIntelFramebuffer so CoreDisplay's GetSystemGPUVendors substring check
// for "Intel" enables both IsIOPEnabled=1 and IsMetalUsed=1 on x86_64.
static XnuIntelFramebuffer *gXnuFramebuffer = nullptr;
static IOLock *gFbLock = nullptr;

class XnuIntelFramebuffer : public IOFramebuffer {
  OSDeclareDefaultStructors(XnuIntelFramebuffer)

  using super = IOFramebuffer;

  IODeviceMemory *fVram = nullptr;
  IOMemoryMap *fVramMap = nullptr;
  uint8_t *fVramPtr = nullptr;
  IOPhysicalAddress fPhysAddr = 0;
  IOByteCount fVramSize = 0;
  UInt32 fWidth = 0;
  UInt32 fHeight = 0;
  UInt32 fRowBytes = 0;
  UInt32 fPowerState = 1;
  uint8_t fEdid[128] = {};
  uint64_t fPipeFrames = 0;

  IOTimerEventSource *fVblTimer = nullptr;
  XnuInterruptRec fVblIntr = {};
  XnuInterruptRec fConnectIntr = {};

  static void vblTimerFired(OSObject *owner, IOTimerEventSource *sender);
  void handleVblTick(IOTimerEventSource *sender);

public:
  UInt32 width() const { return fWidth; }
  UInt32 height() const { return fHeight; }
  bool blitIOSurface(IOSurface *surf, bool forceLog = false);

  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  void free() override;

  IOReturn enableController() override;
  bool isConsoleDevice() override;
  IODeviceMemory *getApertureRange(IOPixelAperture aperture) override;
  IODeviceMemory *getVRAMRange() override;

  const char *getPixelFormats() override;
  IOItemCount getDisplayModeCount() override;
  IOReturn getDisplayModes(IODisplayModeID *allDisplayModes) override;
  IOReturn getInformationForDisplayMode(IODisplayModeID displayMode,
                                        IODisplayModeInformation *info) override;
  UInt64 getPixelFormatsForDisplayMode(IODisplayModeID displayMode,
                                       IOIndex depth) override;
  IOReturn getPixelInformation(IODisplayModeID displayMode, IOIndex depth,
                               IOPixelAperture aperture,
                               IOPixelInformation *pixelInfo) override;
  IOReturn getCurrentDisplayMode(IODisplayModeID *displayMode,
                                 IOIndex *depth) override;
  IOReturn setDisplayMode(IODisplayModeID displayMode, IOIndex depth) override;
  IOReturn getStartupDisplayMode(IODisplayModeID *displayMode,
                                 IOIndex *depth) override;
  IOReturn setStartupDisplayMode(IODisplayModeID displayMode,
                                 IOIndex depth) override;
  IOReturn setCLUTWithEntries(IOColorEntry *colors, UInt32 index,
                              UInt32 numEntries, IOOptionBits options) override;
  IOReturn setGammaTable(UInt32 channelCount, UInt32 dataCount,
                         UInt32 dataWidth, void *data) override;

  IOReturn getTimingInfoForDisplayMode(IODisplayModeID displayMode,
                                       IOTimingInformation *info) override;
  IOReturn setAttribute(IOSelect attribute, uintptr_t value) override;
  IOReturn getAttribute(IOSelect attribute, uintptr_t *value) override;
  IOItemCount getConnectionCount() override;
  IOReturn setAttributeForConnection(IOIndex connectIndex, IOSelect attribute,
                                     uintptr_t value) override;
  IOReturn getAttributeForConnection(IOIndex connectIndex, IOSelect attribute,
                                     uintptr_t *value) override;
  IOReturn connectFlags(IOIndex connectIndex, IODisplayModeID displayMode,
                        IOOptionBits *flags) override;
  bool hasDDCConnect(IOIndex connectIndex) override;
  IOReturn getDDCBlock(IOIndex connectIndex, UInt32 blockNumber,
                       IOSelect blockType, IOOptionBits options,
                       UInt8 *data, IOByteCount *length) override;

  IOReturn registerForInterruptType(IOSelect interruptType,
                                    IOFBInterruptProc proc, OSObject *target,
                                    void *ref, void **interruptRef) override;
  IOReturn unregisterInterrupt(void *interruptRef) override;
  IOReturn setInterruptState(void *interruptRef, UInt32 state) override;
};

OSDefineMetaClassAndStructors(XnuIntelFramebuffer, IOFramebuffer)

void XnuIntelFramebuffer::vblTimerFired(OSObject *owner, IOTimerEventSource *sender)
{
  if (auto *self = OSDynamicCast(XnuIntelFramebuffer, owner))
    self->handleVblTick(sender);
}

void XnuIntelFramebuffer::handleVblTick(IOTimerEventSource *sender)
{
  if (fVblIntr.enabled && fVblIntr.proc)
    fVblIntr.proc(fVblIntr.target, fVblIntr.ref);
  if (fVblIntr.enabled && sender)
    sender->setTimeoutUS(kVblPeriodUs);
}

bool XnuIntelFramebuffer::start(IOService *provider)
{
  if (!provider)
    return false;

  // CoreDisplay / WindowServer requires IOFBDependentID & IOFBDependentIndex
  // (matching AppleVirtualGraphics / AppleBochVGAFB) to bind an IOFramebuffer,
  // and IOAccelTypes / IOAccelIndex / IOAccelRevision for IOAccelFindAccelerator()
  // to associate our XnuCpuMetalAccelerator with this display for Metal compositing.
  setProperty("IOFBDependentID", static_cast<uint64_t>(provider->getRegistryEntryID()), 64);
  setProperty("IOFBDependentIndex", static_cast<uint64_t>(0), 32);
  setProperty("IOAccelTypes", "IOService:/IOResources/XnuDisplayNub/XnuAGDC/XnuCpuMetalAccelerator");
  setProperty("IOAccelIndex", static_cast<uint64_t>(0), 32);
  setProperty("IOAccelRevision", static_cast<uint64_t>(2), 32);

  if (enableController() != kIOReturnSuccess)
    return false;

  if (!super::start(provider))
    return false;

  setDisplayMode(kXnuModeID, 0);
  if (!gFbLock)
    gFbLock = IOLockAlloc();
  if (gFbLock) {
    IOLockLock(gFbLock);
    gXnuFramebuffer = this;
    IOLockUnlock(gFbLock);
  }
  registerService();
  return true;
}

bool XnuIntelFramebuffer::blitIOSurface(IOSurface *surf, bool forceLog)
{
  if (!surf || !fVramPtr || !fWidth || !fHeight || !fRowBytes)
    return false;
  IOMemoryDescriptor *md = ioSurfaceMemory(surf);
  if (!md)
    return false;

  uint64_t sw = ioSurfaceWidth(surf);
  uint64_t sh = ioSurfaceHeight(surf);
  uint64_t sbpr = ioSurfaceBytesPerRow(surf);
  uint64_t sbase = ioSurfaceBaseOffset(surf);
  uint32_t fmt = ioSurfacePixelFormat(surf);
  if (!sw || !sh || !sbpr)
    return false;

  uint64_t copyW = sw < fWidth ? sw : fWidth;
  uint64_t copyH = sh < fHeight ? sh : fHeight;
  size_t rowCopy = static_cast<size_t>(copyW * 4ULL);
  if (rowCopy > fRowBytes)
    rowCopy = fRowBytes;
  if (rowCopy > sbpr)
    rowCopy = static_cast<size_t>(sbpr);

  if (md->prepare(kIODirectionOut) != kIOReturnSuccess)
    return false;
  IOMemoryMap *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
  if (map) {
    const uint8_t *src = reinterpret_cast<const uint8_t *>(map->getVirtualAddress()) + sbase;
    uint8_t *dst = fVramPtr;
    if (sbpr == fRowBytes && rowCopy == fRowBytes && copyH == fHeight) {
      memcpy(dst, src, static_cast<size_t>(fRowBytes) * copyH);
    } else {
      for (uint64_t y = 0; y < copyH; y++)
        memcpy(dst + y * fRowBytes, src + y * sbpr, rowCopy);
    }
    map->release();
  } else {
    for (uint64_t y = 0; y < copyH; y++)
      md->readBytes(sbase + y * sbpr, fVramPtr + y * fRowBytes, rowCopy);
  }
  md->complete(kIODirectionOut);

  if (fPipeFrames == 0 || forceLog) {
    IOLog("XnuFramebuffer: DisplayPipe frame #%llu blitted (%llux%llu bpr=%llu fmt=0x%x)\n",
          static_cast<unsigned long long>(fPipeFrames + 1),
          static_cast<unsigned long long>(sw), static_cast<unsigned long long>(sh),
          static_cast<unsigned long long>(sbpr), static_cast<unsigned>(fmt));
  }
  fPipeFrames++;
  if (fPipeFrames == 1 || forceLog || (fPipeFrames & 0x3f) == 0)
    setProperty("XnuPipeFrames", fPipeFrames, 64);
  return true;
}

IOReturn XnuIntelFramebuffer::enableController()
{
  if (fVram)
    return kIOReturnSuccess;

  PE_Video v = {};
  IOPlatformExpert *pe = getPlatform();
  if (!pe || pe->getConsoleInfo(&v) != kIOReturnSuccess ||
      !v.v_baseAddr || !v.v_width || !v.v_height || !v.v_rowBytes)
    return kIOReturnUnsupported;

  fPhysAddr = static_cast<IOPhysicalAddress>(v.v_baseAddr);
  fWidth = static_cast<UInt32>(v.v_width);
  fHeight = static_cast<UInt32>(v.v_height);
  fRowBytes = static_cast<UInt32>(v.v_rowBytes);
  fVramSize = ((static_cast<IOByteCount>(fRowBytes) * fHeight) + 4095ULL) & ~4095ULL;
  fPowerState = 1;

  fVram = IODeviceMemory::withRange(fPhysAddr, fVramSize);
  if (!fVram)
    return kIOReturnNoMemory;

  buildEdid13(fEdid, fWidth, fHeight);

  // Keep a persistent kernel mapping to VRAM for fast DisplayPipe IOSurface blits,
  // and clear the boot text cursor so the framebuffer starts on a clean slate.
  fVramMap = fVram->map();
  if (fVramMap) {
    fVramPtr = reinterpret_cast<uint8_t *>(fVramMap->getVirtualAddress());
    uint32_t *px = reinterpret_cast<uint32_t *>(fVramPtr);
    size_t n = static_cast<size_t>(fRowBytes / 4) * fHeight;
    for (size_t i = 0; i < n; i++)
      px[i] = kDefaultClearBGRA;
  }

  setProperty("IOFBMemorySize", static_cast<uint64_t>(fVramSize), 64);
  setProperty("IOFBWidth", static_cast<uint64_t>(fWidth), 32);
  setProperty("IOFBHeight", static_cast<uint64_t>(fHeight), 32);

  if (!fVblTimer) {
    if (IOWorkLoop *wl = getWorkLoop()) {
      fVblTimer = IOTimerEventSource::timerEventSource(this, vblTimerFired);
      if (fVblTimer)
        wl->addEventSource(fVblTimer);
    }
  }

  IOLog("XnuFramebuffer: %ux%u (%u bpr, %llu bytes) at GPA 0x%llx\n",
        static_cast<unsigned>(fWidth), static_cast<unsigned>(fHeight),
        static_cast<unsigned>(fRowBytes),
        static_cast<unsigned long long>(fVramSize),
        static_cast<unsigned long long>(fPhysAddr));
  return kIOReturnSuccess;
}

void XnuIntelFramebuffer::stop(IOService *provider)
{
  if (gFbLock) {
    IOLockLock(gFbLock);
    if (gXnuFramebuffer == this)
      gXnuFramebuffer = nullptr;
    IOLockUnlock(gFbLock);
  }
  if (fVblTimer) {
    fVblTimer->cancelTimeout();
    if (IOWorkLoop *wl = getWorkLoop())
      wl->removeEventSource(fVblTimer);
    fVblTimer->release();
    fVblTimer = nullptr;
  }
  fVblIntr.enabled = false;
  fVblIntr.proc = nullptr;
  super::stop(provider);
}

void XnuIntelFramebuffer::free()
{
  fVramPtr = nullptr;
  if (fVramMap) {
    fVramMap->release();
    fVramMap = nullptr;
  }
  if (fVram) {
    fVram->release();
    fVram = nullptr;
  }
  super::free();
}

bool XnuIntelFramebuffer::isConsoleDevice()
{
  return true;
}

IODeviceMemory *XnuIntelFramebuffer::getApertureRange(IOPixelAperture aperture)
{
  if (aperture != kIOFBSystemAperture || !fVram)
    return nullptr;
  fVram->retain();
  return fVram;
}

IODeviceMemory *XnuIntelFramebuffer::getVRAMRange()
{
  if (!fVram)
    return nullptr;
  fVram->retain();
  return fVram;
}

const char *XnuIntelFramebuffer::getPixelFormats()
{
  static const char formats[] = IO32BitDirectPixels "\0\0";
  return formats;
}

IOItemCount XnuIntelFramebuffer::getDisplayModeCount()
{
  return 1;
}

IOReturn XnuIntelFramebuffer::getDisplayModes(IODisplayModeID *allDisplayModes)
{
  if (!allDisplayModes)
    return kIOReturnBadArgument;
  allDisplayModes[0] = kXnuModeID;
  return kIOReturnSuccess;
}

IOReturn XnuIntelFramebuffer::getInformationForDisplayMode(IODisplayModeID displayMode,
                                                      IODisplayModeInformation *info)
{
  if (displayMode != kXnuModeID || !info)
    return kIOReturnBadArgument;
  memset(info, 0, sizeof(*info));
  info->nominalWidth = fWidth;
  info->nominalHeight = fHeight;
  info->refreshRate = 60U << 16;
  info->maxDepthIndex = 0;
  info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag |
                kDisplayModeDefaultFlag | kDisplayModeAlwaysShowFlag |
                kDisplayModeNativeFlag;
  info->imageWidth = static_cast<UInt16>((fWidth * 254U) / 960U);
  info->imageHeight = static_cast<UInt16>((fHeight * 254U) / 960U);
  return kIOReturnSuccess;
}

UInt64 XnuIntelFramebuffer::getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex)
{
  return 0;
}

IOReturn XnuIntelFramebuffer::getPixelInformation(IODisplayModeID displayMode,
                                             IOIndex depth,
                                             IOPixelAperture aperture,
                                             IOPixelInformation *pixelInfo)
{
  if (displayMode != kXnuModeID || depth != 0 ||
      aperture != kIOFBSystemAperture || !pixelInfo)
    return kIOReturnBadArgument;
  memset(pixelInfo, 0, sizeof(*pixelInfo));
  pixelInfo->bytesPerRow = fRowBytes;
  pixelInfo->bytesPerPlane = 0;
  pixelInfo->bitsPerPixel = 32;
  pixelInfo->pixelType = kIORGBDirectPixels;
  pixelInfo->componentCount = 3;
  pixelInfo->bitsPerComponent = 8;
  pixelInfo->componentMasks[0] = 0x00ff0000U;  // R
  pixelInfo->componentMasks[1] = 0x0000ff00U;  // G
  pixelInfo->componentMasks[2] = 0x000000ffU;  // B
  strlcpy(pixelInfo->pixelFormat, IO32BitDirectPixels, sizeof(pixelInfo->pixelFormat));
  pixelInfo->activeWidth = fWidth;
  pixelInfo->activeHeight = fHeight;
  return kIOReturnSuccess;
}

IOReturn XnuIntelFramebuffer::getCurrentDisplayMode(IODisplayModeID *displayMode,
                                               IOIndex *depth)
{
  if (displayMode) *displayMode = kXnuModeID;
  if (depth) *depth = 0;
  return kIOReturnSuccess;
}

IOReturn XnuIntelFramebuffer::setDisplayMode(IODisplayModeID displayMode, IOIndex depth)
{
  if (displayMode != kXnuModeID || depth != 0)
    return kIOReturnBadArgument;
  return kIOReturnSuccess;
}

IOReturn XnuIntelFramebuffer::getStartupDisplayMode(IODisplayModeID *displayMode,
                                               IOIndex *depth)
{
  return getCurrentDisplayMode(displayMode, depth);
}

IOReturn XnuIntelFramebuffer::setStartupDisplayMode(IODisplayModeID displayMode,
                                               IOIndex depth)
{
  return setDisplayMode(displayMode, depth);
}

IOReturn XnuIntelFramebuffer::setCLUTWithEntries(IOColorEntry *, UInt32, UInt32, IOOptionBits)
{
  return kIOReturnSuccess;
}

IOReturn XnuIntelFramebuffer::setGammaTable(UInt32, UInt32, UInt32, void *)
{
  return kIOReturnSuccess;
}

IOReturn XnuIntelFramebuffer::getTimingInfoForDisplayMode(IODisplayModeID displayMode,
                                                     IOTimingInformation *info)
{
  if (displayMode != kXnuModeID || !info)
    return kIOReturnBadArgument;
  memset(info, 0, sizeof(*info));
  info->appleTimingID = kIOTimingIDInvalid;
  info->flags = kIODetailedTimingValid;
  auto &dt = info->detailedInfo.v2;
  dt.horizontalActive = fWidth;
  dt.horizontalBlanking = 160;
  dt.horizontalSyncOffset = 48;
  dt.horizontalSyncPulseWidth = 32;
  dt.verticalActive = fHeight;
  dt.verticalBlanking = 30;
  dt.verticalSyncOffset = 3;
  dt.verticalSyncPulseWidth = 6;
  dt.pixelClock = static_cast<UInt64>(fWidth + 160) * (fHeight + 30) * 60ULL;
  dt.horizontalSyncConfig = 1;
  dt.verticalSyncConfig = 1;
  return kIOReturnSuccess;
}

IOReturn XnuIntelFramebuffer::setAttribute(IOSelect attribute, uintptr_t value)
{
  if (attribute == kIOPowerAttribute) {
    UInt32 next = value ? 1U : 0U;
    handleEvent(next ? kIOFBNotifyWillPowerOn : kIOFBNotifyWillPowerOff);
    fPowerState = next;
    handleEvent(next ? kIOFBNotifyDidPowerOn : kIOFBNotifyDidPowerOff);
    return kIOReturnSuccess;
  }
  return super::setAttribute(attribute, value);
}

IOReturn XnuIntelFramebuffer::getAttribute(IOSelect attribute, uintptr_t *value)
{
  if (!value)
    return kIOReturnBadArgument;
  switch (attribute) {
  case kIOHardwareCursorAttribute:
    *value = 0;
    return kIOReturnSuccess;
  case kIOPowerAttribute:
    *value = fPowerState;
    return kIOReturnSuccess;
  default:
    return super::getAttribute(attribute, value);
  }
}

IOItemCount XnuIntelFramebuffer::getConnectionCount()
{
  return 1;
}

IOReturn XnuIntelFramebuffer::setAttributeForConnection(IOIndex connectIndex,
                                                   IOSelect attribute,
                                                   uintptr_t value)
{
  if (connectIndex != 0)
    return kIOReturnBadArgument;
  switch (attribute) {
  case kConnectionEnable:
  case kConnectionPower:
  case kConnectionSyncEnable:
  case kConnectionProbe:
    return kIOReturnSuccess;
  default:
    return super::setAttributeForConnection(connectIndex, attribute, value);
  }
}

IOReturn XnuIntelFramebuffer::getAttributeForConnection(IOIndex connectIndex,
                                                   IOSelect attribute,
                                                   uintptr_t *value)
{
  if (connectIndex != 0)
    return kIOReturnBadArgument;
  switch (attribute) {
  case kConnectionEnable:
  case kConnectionCheckEnable:
    if (value) *value = 1;
    return kIOReturnSuccess;
  case kConnectionFlags:
    if (value) *value = kIOConnectionBuiltIn;
    return kIOReturnSuccess;
  case kConnectionSupportsHLDDCSense:
    return kIOReturnSuccess;
  case kConnectionSupportsAppleSense:
    return kIOReturnUnsupported;
  case kConnectionSyncEnable:
    if (value) *value = 0;
    return kIOReturnSuccess;
  case kConnectionPower:
    if (value) *value = fPowerState;
    return kIOReturnSuccess;
  default:
    return super::getAttributeForConnection(connectIndex, attribute, value);
  }
}

IOReturn XnuIntelFramebuffer::connectFlags(IOIndex connectIndex,
                                      IODisplayModeID displayMode,
                                      IOOptionBits *flags)
{
  if (connectIndex != 0 || displayMode != kXnuModeID || !flags)
    return kIOReturnBadArgument;
  *flags = kDisplayModeValidFlag | kDisplayModeSafeFlag |
           kDisplayModeDefaultFlag | kDisplayModeAlwaysShowFlag |
           kDisplayModeNativeFlag;
  return kIOReturnSuccess;
}

bool XnuIntelFramebuffer::hasDDCConnect(IOIndex connectIndex)
{
  return connectIndex == 0;
}

IOReturn XnuIntelFramebuffer::getDDCBlock(IOIndex connectIndex, UInt32 blockNumber,
                                     IOSelect blockType, IOOptionBits,
                                     UInt8 *data, IOByteCount *length)
{
  if (connectIndex != 0 || blockNumber != 1 || blockType != kIODDCBlockTypeEDID ||
      !data || !length || *length < 128)
    return kIOReturnBadArgument;
  memcpy(data, fEdid, 128);
  *length = 128;
  return kIOReturnSuccess;
}

IOReturn XnuIntelFramebuffer::registerForInterruptType(IOSelect interruptType,
                                                  IOFBInterruptProc proc,
                                                  OSObject *target, void *ref,
                                                  void **interruptRef)
{
  if (!interruptRef)
    return kIOReturnBadArgument;
  if (interruptType == kIOFBVBLInterruptType) {
    fVblIntr = {interruptType, proc, target, ref, true};
    *interruptRef = &fVblIntr;
    if (fVblTimer)
      fVblTimer->setTimeoutUS(kVblPeriodUs);
    return kIOReturnSuccess;
  }
  if (interruptType == kIOFBConnectInterruptType) {
    fConnectIntr = {interruptType, proc, target, ref, true};
    *interruptRef = &fConnectIntr;
    return kIOReturnSuccess;
  }
  return kIOReturnUnsupported;
}

IOReturn XnuIntelFramebuffer::unregisterInterrupt(void *interruptRef)
{
  if (interruptRef == &fVblIntr) {
    fVblIntr.enabled = false;
    fVblIntr.proc = nullptr;
    if (fVblTimer)
      fVblTimer->cancelTimeout();
    return kIOReturnSuccess;
  }
  if (interruptRef == &fConnectIntr) {
    fConnectIntr.enabled = false;
    fConnectIntr.proc = nullptr;
    return kIOReturnSuccess;
  }
  return kIOReturnBadArgument;
}

IOReturn XnuIntelFramebuffer::setInterruptState(void *interruptRef, UInt32 state)
{
  if (interruptRef == &fVblIntr) {
    fVblIntr.enabled = (state != 0);
    if (fVblTimer) {
      if (fVblIntr.enabled)
        fVblTimer->setTimeoutUS(kVblPeriodUs);
      else
        fVblTimer->cancelTimeout();
    }
    return kIOReturnSuccess;
  }
  if (interruptRef == &fConnectIntr) {
    fConnectIntr.enabled = (state != 0);
    return kIOReturnSuccess;
  }
  return kIOReturnBadArgument;
}

// ---------------------------------------------------------------------------
// Clean-room XnuAGDC (AppleGraphicsDeviceControl subclass) +
// IOAccelDisplayPipeUserClient2
//
// CoreDisplay / IOPresentment discovers Intel display pipes by:
//   1. Matching an AppleGraphicsDeviceControl sibling under the same
//      class-code=0x030000 parent (XnuDisplayNub) and querying VendorInfo (0x1),
//      GPUCapability (0x980), LogicalDeviceCapabilities (0x921), and
//      DisplayPipelineCapabilities (0x711 query 0x10 = planes).
//   2. Opening type=4 (IOAccelDisplayPipeUserClient2) on XnuCpuMetalAccelerator,
//      enabling IOSurface swapchain presentation via CompositorMetal instead of
//      raw-framebuffer CompositorSW.
// ---------------------------------------------------------------------------

struct AGDCClientState_t;

class AppleGraphicsDeviceControl : public IOService {
  OSDeclareAbstractStructors(AppleGraphicsDeviceControl)
  uint8_t fAgdcReserved[0x110 - sizeof(IOService)];

public:
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  bool terminate(IOOptionBits options = 0) override;
  IOReturn message(UInt32 type, IOService *provider, void *argument = 0) override;
  IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                         OSDictionary *properties, IOUserClient **handler) override;
  // macOS 26 IOService adds handleRegisterPowerDriver at vtable slot 266 (+0x850),
  // ahead of AppleGraphicsDeviceControl::vendor_doDeviceAttribute at slot 267 (+0x858).
  virtual IOReturn _xnuPadIOService266() { return kIOReturnUnsupported; }
  virtual IOReturn vendor_doDeviceAttribute(uint32_t attribute,
                                            unsigned long *inData, size_t inSize,
                                            unsigned long *outData, size_t *outSize,
                                            AGDCClientState_t *clientState);
  virtual void _RESERVEDAppleGraphicsDeviceControl0();
  virtual void _RESERVEDAppleGraphicsDeviceControl1();
  virtual void _RESERVEDAppleGraphicsDeviceControl2();
  virtual void _RESERVEDAppleGraphicsDeviceControl3();
  virtual void _RESERVEDAppleGraphicsDeviceControl4();
  virtual void _RESERVEDAppleGraphicsDeviceControl5();
  virtual void _RESERVEDAppleGraphicsDeviceControl6();
  virtual void _RESERVEDAppleGraphicsDeviceControl7();
};

class XnuAGDC : public AppleGraphicsDeviceControl {
  OSDeclareDefaultStructors(XnuAGDC)
public:
  bool start(IOService *provider) override;
  IOReturn vendor_doDeviceAttribute(uint32_t attribute,
                                    unsigned long *inData, size_t inSize,
                                    unsigned long *outData, size_t *outSize,
                                    AGDCClientState_t *clientState) override;
};

OSDefineMetaClassAndStructors(XnuAGDC, AppleGraphicsDeviceControl)

bool XnuAGDC::start(IOService *provider)
{
  if (!AppleGraphicsDeviceControl::start(provider))
    return false;
  registerService();
  IOLog("XnuFramebuffer: XnuAGDC (AppleGraphicsDeviceControl) ready\n");
  return true;
}

IOReturn XnuAGDC::vendor_doDeviceAttribute(
    uint32_t attribute, unsigned long *inData, size_t inSize,
    unsigned long *outData, size_t *outSize, AGDCClientState_t *)
{
  uint8_t *out = reinterpret_cast<uint8_t *>(outData);
  size_t outSz = outSize ? *outSize : 0;

  switch (attribute) {
  case 0x1: {  // kAGDCVendorInfo (0x2c bytes)
    if (!out || outSz < 0x2c)
      return kIOReturnBadArgument;
    memset(out, 0, 0x2c);
    *reinterpret_cast<uint32_t *>(out + 0x00) = 1;
    memcpy(out + 0x04, "XnuLinux", 9);
    // Non-0x106b vendor passes ioPresentmentValidatePlatformID() without Apple board-id gate.
    *reinterpret_cast<uint16_t *>(out + 0x24) = 0x1002;
    *reinterpret_cast<uint32_t *>(out + 0x28) = 1;
    *outSize = 0x2c;
    return kIOReturnSuccess;
  }
  case 0x980: {  // kAGDCGPUCapability (0xdc bytes)
    if (!out || outSz < 0xdc)
      return kIOReturnBadArgument;
    memset(out, 0, 0xdc);
    // AppleGraphicsDeviceControl::doDeviceAttribute translates the IORegistryEntry*
    // pointers at +0x34 and +0x3c[0..7] into registryEntryIDs via getRegistryEntryID()
    // before copying the struct out to userspace.
    IORegistryEntry *fbEntry = nullptr;
    if (gFbLock) {
      IOLockLock(gFbLock);
      fbEntry = gXnuFramebuffer;
      IOLockUnlock(gFbLock);
    }
    if (fbEntry) {
      *reinterpret_cast<uint32_t *>(out + 0x30) = 1;           // framebuffer count
      *reinterpret_cast<IORegistryEntry **>(out + 0x3c) = fbEntry;
    }
    *outSize = 0xdc;
    return kIOReturnSuccess;
  }
  case 0x921: {  // kAGDCLogicalDeviceCapabilities (in 0xb0, out up to 0x3fc)
    if (!out || outSz < 0xb0)
      return kIOReturnBadArgument;
    uint32_t w = 1280, h = 800;
    if (gFbLock) {
      IOLockLock(gFbLock);
      if (gXnuFramebuffer) {
        w = gXnuFramebuffer->width();
        h = gXnuFramebuffer->height();
      }
      IOLockUnlock(gFbLock);
    }
    memset(out, 0, outSz);
    if (inData && inSize >= 4)
      *reinterpret_cast<uint32_t *>(out + 0x00) = *reinterpret_cast<const uint32_t *>(inData);
    *reinterpret_cast<uint32_t *>(out + 0x08) = 0;  // no external link caps query needed
    *reinterpret_cast<uint64_t *>(out + 0x2c) =
        static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 60ULL;
    *reinterpret_cast<uint32_t *>(out + 0x44) = w;  // h_active
    *reinterpret_cast<uint32_t *>(out + 0x54) = h;  // v_active
    *reinterpret_cast<uint16_t *>(out + 0x98) = 8;  // max_bpc
    *reinterpret_cast<uint16_t *>(out + 0x9a) = 8;  // min_bpc
    *outSize = 0xb0;
    return kIOReturnSuccess;
  }
  case 0x711: {  // kAGDCDisplayPipelineCapabilities (0x196c bytes)
    if (!inData || inSize < 12 || !out || outSz < 0x196c)
      return kIOReturnBadArgument;
    const uint8_t *in = reinterpret_cast<const uint8_t *>(inData);
    uint32_t pipeIdx = *reinterpret_cast<const uint32_t *>(in + 0x00);
    uint32_t queryType = *reinterpret_cast<const uint32_t *>(in + 0x04);
    if (queryType != 0x01 && queryType != 0x02 && queryType != 0x04 && queryType != 0x10)
      return kIOReturnUnsupported;
    memset(out, 0, 0x196c);
    *reinterpret_cast<uint32_t *>(out + 0x00) = pipeIdx;
    *reinterpret_cast<uint32_t *>(out + 0x04) = queryType;
    *reinterpret_cast<uint32_t *>(out + 0x08) = 1;  // 1 entry for plane 0
    uint8_t *elem0 = out + 0x0c;
    auto putU32 = [](uint8_t *p, uint32_t v) { memcpy(p, &v, sizeof(v)); };
    auto putU64 = [](uint8_t *p, uint64_t v) { memcpy(p, &v, sizeof(v)); };
    if (queryType == 0x10) {
      // Plane 0: RGB primary plane supporting 'BGRA' + 'BGRX' (32-bit 8bpc).
      // IOPresentment converts AGDC format bits via 0xdff2: (val & 0x30003) << 32.
      // 0x00010001 -> IOP 0x00010001_00000000 ('BGRA' + 'BGRX').
      putU32(elem0 + 0x00, 0x1U);         // flags: enabled/primary
      putU32(elem0 + 0x04, 0x1U);         // plane type: RGB
      putU64(elem0 + 0x1c, 1ULL);         // 1 pixel format group
      putU32(elem0 + 0x34, 0x00010001U);  // BGRA + BGRX
    } else if (queryType == 0x01) {
      // CSC (color space conversion matrix) on plane 0.
      putU32(elem0 + 0x00, 0x5U);         // flags: enabled (0x1) + supported/bypass (0x4)
      putU64(elem0 + 0x04, 1ULL);         // planeMask: plane 0
      putU32(elem0 + 0x10, 0x1U);         // AGDCCSCType: 3x3 matrix
      putU32(elem0 + 0x14, 0x1U);         // fixedFormat
      putU64(elem0 + 0x18, 9ULL);         // numElements (3x3)
      putU32(elem0 + 0x20, 0x00010001U);  // pixelFormats: BGRA + BGRX
      putU32(elem0 + 0x24, 0xc0000000U);  // minVal = -2.0f
      putU32(elem0 + 0x28, 0x40000000U);  // maxVal = +2.0f
    } else if (queryType == 0x02) {
      // Post-CSC Gamma LUT on plane 0 (type 0x10 matches CoreDisplay 0x3d0 mask).
      putU32(elem0 + 0x00, 0x5U);         // flags: enabled (0x1) + supported (0x4)
      putU64(elem0 + 0x04, 1ULL);         // planeMask: plane 0
      putU32(elem0 + 0x10, 0x10U);        // AGDCGammaType: 3-channel LUT
      putU32(elem0 + 0x14, 0x1U);         // fixedFormat
      putU64(elem0 + 0x18, 256ULL);       // numElements
      putU32(elem0 + 0x20, 0x00000000U);  // minVal = 0.0f
      putU32(elem0 + 0x24, 0x3f800000U);  // maxVal = 1.0f
      putU64(elem0 + 0x28, 8ULL);
    } else {
      // queryType == 0x04: Pre-CSC Linearization LUT on plane 0.
      putU32(elem0 + 0x00, 0x5U);         // flags: enabled (0x1) + supported (0x4)
      putU64(elem0 + 0x04, 1ULL);         // planeMask: plane 0
      putU32(elem0 + 0x10, 0x1U);         // AGDCLinearizationType
      putU32(elem0 + 0x14, 0x1U);         // fixedFormat
      putU64(elem0 + 0x18, 256ULL);       // numElements
      putU32(elem0 + 0x20, 0x00000000U);  // minVal = 0.0f
      putU32(elem0 + 0x24, 0x3f800000U);  // maxVal = 1.0f
      putU64(elem0 + 0x28, 8ULL);
    }
    *outSize = 0x196c;
    return kIOReturnSuccess;
  }
  default:
    return kIOReturnUnsupported;
  }
}

class IOAccelDisplayPipeUserClient2 : public IOUserClient {
  OSDeclareDefaultStructors(IOAccelDisplayPipeUserClient2)

  task_t fTask = nullptr;
  IOWorkLoop *fWorkLoop = nullptr;
  IOTimerEventSource *fVblTimer = nullptr;
  IOLock *fLock = nullptr;
  IOSurfaceRoot *fSurfaceRoot = nullptr;
  uint32_t fPipeIndex = 0;
  uint32_t fNextTxID = 0;
  uint64_t fClientFrames = 0;

  bool fHasVblNotify = false;
  io_user_reference_t fVblAsyncRef[kOSAsyncRef64Count] = {};
  uint64_t fVblRefcon0 = 0;
  uint64_t fVblRefcon1 = 0;

  bool fHasTxNotify = false;
  io_user_reference_t fTxAsyncRef[kOSAsyncRef64Count] = {};

  static void vblTimerFired(OSObject *owner, IOTimerEventSource *sender);
  void handleVblTimer();
  IOSurfaceRoot *getSurfaceRoot();

public:
  bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override;
  bool start(IOService *provider) override;
  IOReturn clientClose() override;
  void free() override;
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                          IOExternalMethodDispatch *dispatch, OSObject *target,
                          void *reference) override;
};

OSDefineMetaClassAndStructors(IOAccelDisplayPipeUserClient2, IOUserClient)

bool IOAccelDisplayPipeUserClient2::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
  if (!IOUserClient::initWithTask(owningTask, securityID, type))
    return false;
  fTask = owningTask;
  fLock = IOLockAlloc();
  return fLock != nullptr;
}

bool IOAccelDisplayPipeUserClient2::start(IOService *provider)
{
  if (!IOUserClient::start(provider))
    return false;
  fWorkLoop = IOWorkLoop::workLoop();
  if (fWorkLoop) {
    fVblTimer = IOTimerEventSource::timerEventSource(this, vblTimerFired);
    if (fVblTimer)
      fWorkLoop->addEventSource(fVblTimer);
  }
  return true;
}

IOReturn IOAccelDisplayPipeUserClient2::clientClose()
{
  if (fVblTimer)
    fVblTimer->cancelTimeout();
  if (fLock) {
    IOLockLock(fLock);
    fHasVblNotify = false;
    fHasTxNotify = false;
    IOLockUnlock(fLock);
  }
  terminate();
  return kIOReturnSuccess;
}

void IOAccelDisplayPipeUserClient2::free()
{
  if (fVblTimer) {
    fVblTimer->cancelTimeout();
    if (fWorkLoop)
      fWorkLoop->removeEventSource(fVblTimer);
    fVblTimer->release();
    fVblTimer = nullptr;
  }
  if (fWorkLoop) {
    fWorkLoop->release();
    fWorkLoop = nullptr;
  }
  if (fSurfaceRoot) {
    reinterpret_cast<OSObject *>(fSurfaceRoot)->release();
    fSurfaceRoot = nullptr;
  }
  if (fLock) {
    IOLockFree(fLock);
    fLock = nullptr;
  }
  IOUserClient::free();
}

IOSurfaceRoot *IOAccelDisplayPipeUserClient2::getSurfaceRoot()
{
  if (fSurfaceRoot)
    return fSurfaceRoot;
  OSDictionary *match = IOService::serviceMatching("IOSurfaceRoot");
  if (!match)
    return nullptr;
  OSIterator *iter = IOService::getMatchingServices(match);
  match->release();
  if (!iter)
    return nullptr;
  OSObject *obj = iter->getNextObject();
  if (obj) {
    obj->retain();
    fSurfaceRoot = reinterpret_cast<IOSurfaceRoot *>(obj);
  }
  iter->release();
  return fSurfaceRoot;
}

void IOAccelDisplayPipeUserClient2::vblTimerFired(OSObject *owner, IOTimerEventSource *)
{
  if (auto *self = OSDynamicCast(IOAccelDisplayPipeUserClient2, owner))
    self->handleVblTimer();
}

void IOAccelDisplayPipeUserClient2::handleVblTimer()
{
  io_user_reference_t ref[kOSAsyncRef64Count] = {};
  uint64_t r0 = 0, r1 = 0;
  bool fire = false;
  if (fLock) {
    IOLockLock(fLock);
    if (fHasVblNotify) {
      memcpy(ref, fVblAsyncRef, sizeof(ref));
      r0 = fVblRefcon0;
      r1 = fVblRefcon1;
      fHasVblNotify = false;
      fire = true;
    }
    IOLockUnlock(fLock);
  }
  if (!fire)
    return;
  uint64_t nowNs = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
  uint64_t nextNs = nowNs + static_cast<uint64_t>(kVblPeriodUs) * 1000ULL;
  io_user_reference_t asyncArgs[6] = {
      r1,
      r0,
      static_cast<uint32_t>(nowNs & 0xffffffffULL),
      static_cast<uint32_t>(nowNs >> 32),
      static_cast<uint32_t>(nextNs & 0xffffffffULL),
      static_cast<uint32_t>(nextNs >> 32),
  };
  sendAsyncResult64(ref, kIOReturnSuccess, asyncArgs, 6);
}

IOReturn IOAccelDisplayPipeUserClient2::externalMethod(
    uint32_t selector, IOExternalMethodArguments *args,
    IOExternalMethodDispatch *, OSObject *, void *)
{
  if (!args)
    return kIOReturnBadArgument;

  switch (selector) {
  case 0: {  // setPipeIndex(pipeIdx) -> (deviceID)
    if (args->scalarInputCount < 1 || args->scalarOutputCount < 1)
      return kIOReturnBadArgument;
    if (args->scalarInput[0] != 0)
      return kIOReturnBadArgument;
    fPipeIndex = 0;
    args->scalarOutput[0] = 1;
    return kIOReturnSuccess;
  }
  case 1:  // getDisplayModeScaler
    return kIOReturnUnsupported;
  case 2: {  // getCapabilitiesData -> XML plist (caller passes 0x4000 -> structureOutputDescriptor)
    // Note: XNU's is_io_connect_method always sets args->structureOutput to the
    // MIG inband buffer (non-null) with structureOutputSize == 0 when an OOL
    // structureOutputDescriptor is provided, so check the descriptor first.
    bool useDesc = (args->structureOutputDescriptor != nullptr);
    uint32_t outCap = useDesc
        ? args->structureOutputDescriptorSize
        : (args->structureOutput ? args->structureOutputSize : 0);
    if (outCap == 0)
      return kIOReturnBadArgument;
    OSDictionary *dict = OSDictionary::withCapacity(2);
    if (!dict)
      return kIOReturnNoMemory;
    // IOPresentment reads DisplayPipeSupported and TransactionsSupported via
    // CFNumberGetValue(..., kCFNumberSInt8Type, ...), so they must be OSNumbers.
    if (OSNumber *one = OSNumber::withNumber(1ULL, 32)) {
      dict->setObject("DisplayPipeSupported", one);
      dict->setObject("TransactionsSupported", one);
      one->release();
    }
    OSSerialize *s = OSSerialize::withCapacity(outCap);
    if (!s) {
      dict->release();
      return kIOReturnNoMemory;
    }
    bool ok = dict->serialize(s);
    dict->release();
    if (!ok) {
      s->release();
      return kIOReturnUnsupported;
    }
    uint32_t len = s->getLength();
    if (len > outCap) {
      s->release();
      return kIOReturnNoSpace;
    }
    if (useDesc) {
      IOReturn pr = args->structureOutputDescriptor->prepare(kIODirectionIn);
      if (pr != kIOReturnSuccess) {
        s->release();
        return pr;
      }
      args->structureOutputDescriptor->writeBytes(0, s->text(), len);
      args->structureOutputDescriptor->complete(kIODirectionIn);
      args->structureOutputDescriptorSize = len;
    } else {
      memcpy(args->structureOutput, s->text(), len);
      args->structureOutputSize = len;
    }
    s->release();
    return kIOReturnSuccess;
  }
  case 3: {  // requestNotify(asyncRef, struct[0x18])
    if (!args->asyncReference || !args->structureInput || args->structureInputSize < 0x18)
      return kIOReturnBadArgument;
    const uint8_t *in = static_cast<const uint8_t *>(args->structureInput);
    uint64_t r0 = *reinterpret_cast<const uint64_t *>(in + 0x00);
    uint64_t r1 = *reinterpret_cast<const uint64_t *>(in + 0x08);
    uint32_t notifyType = *reinterpret_cast<const uint32_t *>(in + 0x10);
    if (notifyType > 1)
      return kIOReturnBadArgument;

    IOLockLock(fLock);
    if (notifyType == 0) {
      memcpy(fVblAsyncRef, args->asyncReference, sizeof(fVblAsyncRef));
      fVblRefcon0 = r0;
      fVblRefcon1 = r1;
      fHasVblNotify = true;
      IOLockUnlock(fLock);
      if (fVblTimer)
        fVblTimer->setTimeoutUS(kVblPeriodUs);
    } else {
      memcpy(fTxAsyncRef, args->asyncReference, sizeof(fTxAsyncRef));
      fHasTxNotify = true;
      IOLockUnlock(fLock);
    }
    return kIOReturnSuccess;
  }
  case 4: {  // transactionBegin() -> (txID)
    if (args->scalarOutputCount < 1)
      return kIOReturnBadArgument;
    IOLockLock(fLock);
    uint32_t id = ++fNextTxID;
    if (id == 0) id = ++fNextTxID;
    IOLockUnlock(fLock);
    args->scalarOutput[0] = id;
    return kIOReturnSuccess;
  }
  case 5:   // transactionSetPlaneGammaTable
  case 6:   // transactionSetPipePreGammaTable
  case 7:   // transactionSetPipePostGammaTable
  case 10:  // transactionSetPipePreCSCLinearizationVID
  case 11:  // transactionSetPipePostCSCGammaVID
    return kIOReturnSuccess;
  case 8: {  // transactionEnd(struct[0x118])
    if (!args->structureInput || args->structureInputSize < 0x118)
      return kIOReturnBadArgument;
    const uint8_t *in = static_cast<const uint8_t *>(args->structureInput);
    uint64_t dirtyBits = *reinterpret_cast<const uint64_t *>(in + 0x00);
    uint32_t txID = *reinterpret_cast<const uint32_t *>(in + 0x10);
    uint64_t cbToken = *reinterpret_cast<const uint64_t *>(in + 0x100);

    if (dirtyBits & 1ULL) {
      uint32_t planeType = *reinterpret_cast<const uint32_t *>(in + 0x18);
      uint32_t surfID = *reinterpret_cast<const uint32_t *>(in + 0x20);
      if (planeType == 1 && surfID != 0) {
        if (IOSurfaceRoot *root = getSurfaceRoot()) {
          if (IOSurface *surf = ioSurfaceRootLookup(root, surfID, fTask)) {
            if (gFbLock) {
              IOLockLock(gFbLock);
              if (gXnuFramebuffer)
                gXnuFramebuffer->blitIOSurface(surf, fClientFrames == 0);
              IOLockUnlock(gFbLock);
            }
            fClientFrames++;
            reinterpret_cast<OSObject *>(surf)->release();
          }
        }
      }
    }

    if (cbToken != 0) {
      io_user_reference_t txRef[kOSAsyncRef64Count] = {};
      bool hasTx = false;
      IOLockLock(fLock);
      if (fHasTxNotify) {
        memcpy(txRef, fTxAsyncRef, sizeof(txRef));
        hasTx = true;
      }
      IOLockUnlock(fLock);
      if (hasTx) {
        uint64_t now = mach_absolute_time();
        io_user_reference_t doneArgs[11] = {};
        doneArgs[0] = cbToken;
        doneArgs[1] = static_cast<uint64_t>(txID) << 32;  // low32 = status (0), high32 = txID
        doneArgs[2] = now;
        doneArgs[3] = now;
        doneArgs[8] = 1;  // completed
        sendAsyncResult64(txRef, kIOReturnSuccess, doneArgs, 11);
      }
    }
    return kIOReturnSuccess;
  }
  case 9:   // transactionWait(struct[0xc])
  case 12:  // copySurface
    return kIOReturnSuccess;
  case 13:  // triage
    if (args->structureOutputDescriptor)
      args->structureOutputDescriptorSize = 0;
    else
      args->structureOutputSize = 0;
    return kIOReturnSuccess;
  default:
    return kIOReturnUnsupported;
  }
}

#include <mach/kmod.h>
extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
