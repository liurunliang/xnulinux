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
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <pexpert/pexpert.h>
#include <string.h>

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
  registerService();
  return true;
}

class XnuFramebuffer : public IOFramebuffer {
  OSDeclareDefaultStructors(XnuFramebuffer)

  using super = IOFramebuffer;

  IODeviceMemory *fVram = nullptr;
  IOPhysicalAddress fPhysAddr = 0;
  IOByteCount fVramSize = 0;
  UInt32 fWidth = 0;
  UInt32 fHeight = 0;
  UInt32 fRowBytes = 0;
  UInt32 fPowerState = 1;
  uint8_t fEdid[128] = {};

  IOTimerEventSource *fVblTimer = nullptr;
  XnuInterruptRec fVblIntr = {};
  XnuInterruptRec fConnectIntr = {};

  static void vblTimerFired(OSObject *owner, IOTimerEventSource *sender);
  void handleVblTick(IOTimerEventSource *sender);

public:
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

OSDefineMetaClassAndStructors(XnuFramebuffer, IOFramebuffer)

void XnuFramebuffer::vblTimerFired(OSObject *owner, IOTimerEventSource *sender)
{
  if (auto *self = OSDynamicCast(XnuFramebuffer, owner))
    self->handleVblTick(sender);
}

void XnuFramebuffer::handleVblTick(IOTimerEventSource *sender)
{
  if (fVblIntr.enabled && fVblIntr.proc)
    fVblIntr.proc(fVblIntr.target, fVblIntr.ref);
  if (fVblIntr.enabled && sender)
    sender->setTimeoutUS(kVblPeriodUs);
}

bool XnuFramebuffer::start(IOService *provider)
{
  if (!provider)
    return false;

  // CoreDisplay / WindowServer requires IOFBDependentID & IOFBDependentIndex
  // (matching AppleVirtualGraphics / AppleBochVGAFB) to bind an IOFramebuffer.
  setProperty("IOFBDependentID", static_cast<uint64_t>(provider->getRegistryEntryID()), 64);
  setProperty("IOFBDependentIndex", static_cast<uint64_t>(0), 32);

  if (enableController() != kIOReturnSuccess)
    return false;

  if (!super::start(provider))
    return false;

  setDisplayMode(kXnuModeID, 0);
  registerService();
  return true;
}

IOReturn XnuFramebuffer::enableController()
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

  // Clear the boot text cursor so the framebuffer starts on a clean slate.
  if (IOMemoryMap *m = fVram->map()) {
    uint32_t *px = reinterpret_cast<uint32_t *>(m->getVirtualAddress());
    size_t n = static_cast<size_t>(fRowBytes / 4) * fHeight;
    for (size_t i = 0; i < n; i++)
      px[i] = kDefaultClearBGRA;
    m->release();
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

void XnuFramebuffer::stop(IOService *provider)
{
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

void XnuFramebuffer::free()
{
  if (fVram) {
    fVram->release();
    fVram = nullptr;
  }
  super::free();
}

bool XnuFramebuffer::isConsoleDevice()
{
  return true;
}

IODeviceMemory *XnuFramebuffer::getApertureRange(IOPixelAperture aperture)
{
  if (aperture != kIOFBSystemAperture || !fVram)
    return nullptr;
  fVram->retain();
  return fVram;
}

IODeviceMemory *XnuFramebuffer::getVRAMRange()
{
  if (!fVram)
    return nullptr;
  fVram->retain();
  return fVram;
}

const char *XnuFramebuffer::getPixelFormats()
{
  static const char formats[] = IO32BitDirectPixels "\0\0";
  return formats;
}

IOItemCount XnuFramebuffer::getDisplayModeCount()
{
  return 1;
}

IOReturn XnuFramebuffer::getDisplayModes(IODisplayModeID *allDisplayModes)
{
  if (!allDisplayModes)
    return kIOReturnBadArgument;
  allDisplayModes[0] = kXnuModeID;
  return kIOReturnSuccess;
}

IOReturn XnuFramebuffer::getInformationForDisplayMode(IODisplayModeID displayMode,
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

UInt64 XnuFramebuffer::getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex)
{
  return 0;
}

IOReturn XnuFramebuffer::getPixelInformation(IODisplayModeID displayMode,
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

IOReturn XnuFramebuffer::getCurrentDisplayMode(IODisplayModeID *displayMode,
                                               IOIndex *depth)
{
  if (displayMode) *displayMode = kXnuModeID;
  if (depth) *depth = 0;
  return kIOReturnSuccess;
}

IOReturn XnuFramebuffer::setDisplayMode(IODisplayModeID displayMode, IOIndex depth)
{
  if (displayMode != kXnuModeID || depth != 0)
    return kIOReturnBadArgument;
  return kIOReturnSuccess;
}

IOReturn XnuFramebuffer::getStartupDisplayMode(IODisplayModeID *displayMode,
                                               IOIndex *depth)
{
  return getCurrentDisplayMode(displayMode, depth);
}

IOReturn XnuFramebuffer::setStartupDisplayMode(IODisplayModeID displayMode,
                                               IOIndex depth)
{
  return setDisplayMode(displayMode, depth);
}

IOReturn XnuFramebuffer::setCLUTWithEntries(IOColorEntry *, UInt32, UInt32, IOOptionBits)
{
  return kIOReturnSuccess;
}

IOReturn XnuFramebuffer::setGammaTable(UInt32, UInt32, UInt32, void *)
{
  return kIOReturnSuccess;
}

IOReturn XnuFramebuffer::getTimingInfoForDisplayMode(IODisplayModeID displayMode,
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

IOReturn XnuFramebuffer::setAttribute(IOSelect attribute, uintptr_t value)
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

IOReturn XnuFramebuffer::getAttribute(IOSelect attribute, uintptr_t *value)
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

IOItemCount XnuFramebuffer::getConnectionCount()
{
  return 1;
}

IOReturn XnuFramebuffer::setAttributeForConnection(IOIndex connectIndex,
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

IOReturn XnuFramebuffer::getAttributeForConnection(IOIndex connectIndex,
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

IOReturn XnuFramebuffer::connectFlags(IOIndex connectIndex,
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

bool XnuFramebuffer::hasDDCConnect(IOIndex connectIndex)
{
  return connectIndex == 0;
}

IOReturn XnuFramebuffer::getDDCBlock(IOIndex connectIndex, UInt32 blockNumber,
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

IOReturn XnuFramebuffer::registerForInterruptType(IOSelect interruptType,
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

IOReturn XnuFramebuffer::unregisterInterrupt(void *interruptRef)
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

IOReturn XnuFramebuffer::setInterruptState(void *interruptRef, UInt32 state)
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

#include <mach/kmod.h>
extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
