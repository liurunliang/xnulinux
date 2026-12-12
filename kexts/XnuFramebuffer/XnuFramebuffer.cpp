// SPDX-License-Identifier: APSL-2.0
// XnuFramebuffer: Intel x86_64 IOFramebuffer driver backed by the host-reserved
// boot_args.Video framebuffer (xnu.ko fb_width/fb_height/fb_dump).
//
// Exposes the linear 32-bit BGRA framebuffer to Apple's IOGraphicsFamily
// (IODisplayWrangler, IODisplayConnect, AppleDisplay, IOFramebufferUserClient)
// with a synthetic VESA EDID 1.3 block and a 60 Hz VBL timer interrupt so
// CoreGraphics / SkyLight / userspace IOKit clients can map and render directly
// into the host-visible framebuffer with zero copies.

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/graphics/IODisplay.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/graphics/IOGraphicsInterfaceTypes.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <linux64/linux64_abi.h>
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
OSObject *ioSurfaceCopyValue(const IOSurface *, const char *, uint32_t *)
    __asm("__ZNK9IOSurface9copyValueEPKcPj");
int ioSurfaceSetValue(IOSurface *, const char *, const OSMetaClassBase *, uint32_t *)
    __asm("__ZN9IOSurface8setValueEPKcPK15OSMetaClassBasePj");

extern "C" {
typedef void (*linux64_event_handler_t)(unsigned int events, void *arg);
int linux64_event_register(unsigned int bit, linux64_event_handler_t handler, void *arg);
void linux64_event_unregister(unsigned int bit);
void linux64_shm_notify(uint32_t slot, uint64_t arg0, uint64_t arg1);
int linux64_shm_register(uint32_t slot, uint64_t gpa, uint64_t size, uint64_t meta0, uint64_t meta1);
void linux64_shm_unregister(uint32_t slot);
int linux64_bus_backlight_get(struct linux64_bus_backlight *out);
int linux64_bus_backlight_set(uint32_t val, uint32_t max_scale);
int linux64_bus_display_get(uint32_t unit, struct linux64_bus_display *out);
long linux64_bus_op(struct linux64_bus_req *q);
int linux64_bus_display_present(uint32_t unit, uint32_t width, uint32_t height,
                                uint32_t surf_id, uint32_t stride);
}

namespace {

constexpr IODisplayModeID kXnuModeID = 1;
constexpr uint32_t kDefaultRefreshHz = 60;
constexpr uint32_t kDefaultClearBGRA = 0xff1a1d24U;
constexpr uint32_t kMaxModes = 12;
constexpr uint32_t kMaxDisplays = LINUX64_MAX_DISPLAYS;
constexpr uint32_t kMaxDisplaySurfaces = 16;

constexpr uint32_t kCursorShmMagic = 0x58435552U;   // 'XCUR'
constexpr uint32_t kCursorShmVersion = 1U;
constexpr uint32_t kCursorMaxDim = 256U;
constexpr uint32_t kCursorHdrPageSize = 4096U;
constexpr size_t kCursorPlanePixels = static_cast<size_t>(kCursorMaxDim) * kCursorMaxDim;
constexpr size_t kCursorPlaneBytes = kCursorPlanePixels * sizeof(uint32_t);
constexpr size_t kCursorShmBytes =
    kCursorHdrPageSize + static_cast<size_t>(kMaxDisplays) * kCursorPlaneBytes;

struct XnuCursorUnitHdr {
  uint32_t magic;
  uint32_t version;
  uint32_t pos_seq;
  uint32_t img_seq;
  int32_t x;
  int32_t y;
  uint32_t visible;
  uint32_t width;
  uint32_t height;
  uint32_t hot_x;
  uint32_t hot_y;
  uint32_t fb_width;
  uint32_t fb_height;
  uint32_t reserved[3];
};
static_assert(sizeof(XnuCursorUnitHdr) == 64U, "XnuCursorUnitHdr must stay 64 bytes");

struct HostBacklightInfo {
  uint32_t present;
  uint32_t currentVal;
  uint32_t maxVal;
  uint32_t reserved;
};

bool queryHostBacklight(HostBacklightInfo *out)
{
  if (!out)
    return false;
  struct linux64_bus_backlight raw;
  memset(&raw, 0, sizeof(raw));
  if (linux64_bus_backlight_get(&raw) != 0)
    return false;
  out->present = raw.present;
  out->currentVal = raw.current_val;
  out->maxVal = raw.max_val;
  out->reserved = raw.generation;
  return out->present != 0 && out->maxVal > 0;
}

void setHostBacklight(uint32_t val, uint32_t maxScale)
{
  (void)linux64_bus_backlight_set(val, maxScale);
}

struct XnuDisplayMode {
  IODisplayModeID id;
  UInt32 width;
  UInt32 height;
  UInt32 refreshHz;
  UInt32 flags;
};

void notifyHostFramebuffer(uint32_t unit, uint32_t w, uint32_t h, uint32_t stride)
{
  if (unit >= kMaxDisplays)
    return;
  linux64_shm_notify(LINUX64_SHM_FB_UNIT(unit),
                     (static_cast<uint64_t>(w) << 32) | static_cast<uint64_t>(h),
                     static_cast<uint64_t>(stride));
}

void buildDisplayIdExt(uint8_t ext[128], uint32_t w, uint32_t h, uint32_t hz)
{
  memset(ext, 0, 128);
  ext[0] = 0x70;  // DisplayID extension tag
  ext[1] = 0x12;  // DisplayID 1.2/1.3
  ext[2] = 23;    // section bytes (3-byte block header + 20-byte Type I timing)
  ext[3] = 0x00;  // display product type
  ext[4] = 0x00;  // extension count

  // Type I Detailed Timing Data Block (tag 0x03, rev 0, len 20)
  uint8_t *b = ext + 5;
  b[0] = 0x03;
  b[1] = 0x00;
  b[2] = 20;

  uint32_t hBlank = 160;
  uint32_t vBlank = 30;
  uint64_t pclkHz = static_cast<uint64_t>(w + hBlank) * (h + vBlank) * hz;
  uint32_t pclk10k = static_cast<uint32_t>((pclkHz + 5000ULL) / 10000ULL);
  if (pclk10k > 0) pclk10k -= 1;

  uint8_t *t = b + 3;
  t[0] = static_cast<uint8_t>(pclk10k & 0xff);
  t[1] = static_cast<uint8_t>((pclk10k >> 8) & 0xff);
  t[2] = static_cast<uint8_t>((pclk10k >> 16) & 0xff);
  t[3] = 0x80;  // preferred timing
  uint32_t ha = w - 1;
  uint32_t hb = hBlank - 1;
  uint32_t hso = 48 - 1;
  uint32_t hsw = 32 - 1;
  uint32_t va = h - 1;
  uint32_t vb = vBlank - 1;
  uint32_t vso = 3 - 1;
  uint32_t vsw = 6 - 1;
  t[4] = static_cast<uint8_t>(ha & 0xff);
  t[5] = static_cast<uint8_t>((ha >> 8) & 0xff);
  t[6] = static_cast<uint8_t>(hb & 0xff);
  t[7] = static_cast<uint8_t>((hb >> 8) & 0xff);
  t[8] = static_cast<uint8_t>(hso & 0xff);
  t[9] = static_cast<uint8_t>(((hso >> 8) & 0x7f) | 0x80);  // +hsync
  t[10] = static_cast<uint8_t>(hsw & 0xff);
  t[11] = static_cast<uint8_t>((hsw >> 8) & 0xff);
  t[12] = static_cast<uint8_t>(va & 0xff);
  t[13] = static_cast<uint8_t>((va >> 8) & 0xff);
  t[14] = static_cast<uint8_t>(vb & 0xff);
  t[15] = static_cast<uint8_t>((vb >> 8) & 0xff);
  t[16] = static_cast<uint8_t>(vso & 0xff);
  t[17] = static_cast<uint8_t>(((vso >> 8) & 0x7f) | 0x80);  // +vsync
  t[18] = static_cast<uint8_t>(vsw & 0xff);
  t[19] = static_cast<uint8_t>((vsw >> 8) & 0xff);

  // DisplayID section checksum (bytes 1..27 -> byte 28)
  uint8_t dsum = 0;
  for (int i = 1; i < 28; i++)
    dsum = static_cast<uint8_t>(dsum + ext[i]);
  ext[28] = static_cast<uint8_t>(0 - dsum);

  // Outer EDID extension block checksum
  uint8_t sum = 0;
  for (int i = 0; i < 127; i++)
    sum = static_cast<uint8_t>(sum + ext[i]);
  ext[127] = static_cast<uint8_t>(0 - sum);
}

void buildEdid13(uint8_t edid[128], uint32_t unit, uint32_t w, uint32_t h, uint32_t hz,
                 uint32_t hMm, uint32_t vMm, bool hidpi, bool hasExt)
{
  memset(edid, 0, 128);
  // Fixed header
  static const uint8_t hdr[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
  memcpy(edid, hdr, 8);

  // Manufacturer "XNU" (24, 14, 21) -> DisplayVendorID-61d5, unique product 0x2600 + unit
  edid[8] = 0x61;
  edid[9] = 0xd5;
  edid[10] = static_cast<uint8_t>(unit & 0xffU);
  edid[11] = 0x26;
  edid[12] = static_cast<uint8_t>(unit + 1U);
  edid[16] = 1;
  edid[17] = 36;
  // EDID version 1.3
  edid[18] = 1;
  edid[19] = 3;
  // Digital input, physical size in cm, gamma 2.2, RGB + preferred timing
  if (hMm < 100) hMm = 100;
  if (vMm < 100) vMm = 100;
  uint32_t hCm = (hMm + 5) / 10;
  uint32_t vCm = (vMm + 5) / 10;
  if (hCm > 255) hCm = 255;
  if (vCm > 255) vCm = 255;
  edid[20] = 0x80;
  edid[21] = static_cast<uint8_t>(hCm);
  edid[22] = static_cast<uint8_t>(vCm);
  edid[23] = 120;
  edid[24] = 0x0a;

  // sRGB / Display P3-compatible chromaticity coordinates
  static const uint8_t chroma[10] = {0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54};
  memcpy(edid + 25, chroma, 10);
  // Unused standard timings (0x01 0x01 x 8)
  for (int i = 38; i < 54; i++)
    edid[i] = 0x01;

  // Detailed Timing Descriptor #1 (bytes 54..71); clamp to 12-bit EDID 1.3 max
  // when >4K (DisplayID extension block carries the full >4K timing).
  uint32_t dw = w > 4095 ? 3840 : w;
  uint32_t dh = h > 4095 ? 2160 : h;
  uint32_t dhz = hz;
  uint32_t hBlank = 160;
  uint32_t vBlank = 30;
  uint32_t hSyncOff = 48;
  uint32_t hSyncPulse = 32;
  uint32_t vSyncOff = 3;
  uint32_t vSyncPulse = 6;
  uint64_t pclkHz = static_cast<uint64_t>(dw + hBlank) * (dh + vBlank) * dhz;
  uint32_t pclk10k = static_cast<uint32_t>((pclkHz + 5000ULL) / 10000ULL);
  if (pclk10k > 0xffffU) pclk10k = 0xffffU;

  uint8_t *d = edid + 54;
  d[0] = static_cast<uint8_t>(pclk10k & 0xff);
  d[1] = static_cast<uint8_t>((pclk10k >> 8) & 0xff);
  d[2] = static_cast<uint8_t>(dw & 0xff);
  d[3] = static_cast<uint8_t>(hBlank & 0xff);
  d[4] = static_cast<uint8_t>(((dw >> 4) & 0xf0) | ((hBlank >> 8) & 0x0f));
  d[5] = static_cast<uint8_t>(dh & 0xff);
  d[6] = static_cast<uint8_t>(vBlank & 0xff);
  d[7] = static_cast<uint8_t>(((dh >> 4) & 0xf0) | ((vBlank >> 8) & 0x0f));
  d[8] = static_cast<uint8_t>(hSyncOff & 0xff);
  d[9] = static_cast<uint8_t>(hSyncPulse & 0xff);
  d[10] = static_cast<uint8_t>(((vSyncOff & 0x0f) << 4) | (vSyncPulse & 0x0f));
  d[11] = static_cast<uint8_t>((((hSyncOff >> 8) & 3) << 6) | (((hSyncPulse >> 8) & 3) << 4) |
                               (((vSyncOff >> 4) & 3) << 2) | ((vSyncPulse >> 4) & 3));
  uint32_t dMmW = hMm > 4095 ? 4095 : hMm;
  uint32_t dMmH = vMm > 4095 ? 4095 : vMm;
  d[12] = static_cast<uint8_t>(dMmW & 0xff);
  d[13] = static_cast<uint8_t>(dMmH & 0xff);
  d[14] = static_cast<uint8_t>(((dMmW >> 4) & 0xf0) | ((dMmH >> 8) & 0x0f));
  d[15] = 0;
  d[16] = 0;
  d[17] = 0x1e;  // digital separate, +hsync, +vsync

  // Monitor Range Limits descriptor (bytes 72..89)
  uint8_t minV = hz < 48 ? static_cast<uint8_t>(hz) : 48;
  uint8_t maxV = hz > 75 ? (hz > 240 ? 240 : static_cast<uint8_t>(hz)) : 75;
  uint8_t maxPclk10M = static_cast<uint8_t>((pclkHz / 10000000ULL) + 2ULL);
  if (maxPclk10M < 30) maxPclk10M = 30;
  const uint8_t rangeDesc[18] = {
    0x00, 0x00, 0x00, 0xfd, 0x00,
    minV, maxV, 30, 255, maxPclk10M, 0x00, 0x0a,
    0x20, 0x20, 0x20, 0x20, 0x20, 0x20
  };
  memcpy(edid + 72, rangeDesc, 18);

  // Monitor Name descriptor (bytes 90..107), distinct per display unit.
  uint8_t nameDesc[18] = {
    0x00, 0x00, 0x00, 0xfc, 0x00,
    'x', 'n', 'u', 'l', 'i', 'n', 'u', 'x', ' ', 'F', 'B', '\n', ' '
  };
  if (unit > 0) {
    static const uint8_t extTmpl[18] = {
      0x00, 0x00, 0x00, 0xfc, 0x00,
      'X', 'n', 'u', 'D', 'i', 's', 'p', 'l', 'a', 'y', ' ', '2', '\n'
    };
    memcpy(nameDesc, extTmpl, 18);
    nameDesc[16] = static_cast<uint8_t>('1' + (unit % 9));
  } else if (hidpi) {
    static const uint8_t nameRetina[18] = {
      0x00, 0x00, 0x00, 0xfc, 0x00,
      'X', 'n', 'u', 'R', 'e', 't', 'i', 'n', 'a', ' ', 'F', 'B', '\n'
    };
    memcpy(nameDesc, nameRetina, 18);
  }
  memcpy(edid + 90, nameDesc, 18);

  // Dummy descriptor (bytes 108..125)
  edid[111] = 0x10;

  // Extension block count
  edid[126] = hasExt ? 1 : 0;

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

class XnuBacklightHandler : public IODisplayParameterHandler {
  OSDeclareDefaultStructors(XnuBacklightHandler)
  IODisplay *fDisplay = nullptr;
  uint32_t fCur = 0;
  uint32_t fMax = 1024;
  bool fPresent = false;

public:
  bool start(IOService *provider) override;
  bool setDisplay(IODisplay *display) override;
  bool doIntegerSet(OSDictionary *params, const OSSymbol *paramName, UInt32 value) override;
  bool doDataSet(const OSSymbol *paramName, OSData *value) override;
  bool doUpdate(void) override;
};

// Dedicated provider nub matched on IOResources when a host framebuffer is configured.
// Keeps IOResources unopened exclusively while giving IOFramebuffer a dedicated provider.
class XnuDisplayNub : public IOService {
  OSDeclareDefaultStructors(XnuDisplayNub)

public:
  bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(XnuDisplayNub, IOService)

static XnuDisplayNub *gXnuDisplayNub = nullptr;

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
  char gpuModel[64] = {};
  uint32_t gpuVramMb = 0;
  if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
    if (OSData *md = OSDynamicCast(OSData, chosen->getProperty("xnu-gpu-model"))) {
      size_t len = md->getLength();
      if (len > 1) {
        if (len >= sizeof(gpuModel)) len = sizeof(gpuModel) - 1;
        memcpy(gpuModel, md->getBytesNoCopy(), len);
        gpuModel[len] = '\0';
      }
    }
    if (OSData *vd = OSDynamicCast(OSData, chosen->getProperty("xnu-gpu-vendor"))) {
      uint32_t v = 0;
      if (vd->getLength() >= sizeof(v)) {
        memcpy(&v, vd->getBytesNoCopy(), sizeof(v));
        if (v != 0 && v != 0x106bU)
          vendorId = v;
      }
    }
    if (OSData *vr = OSDynamicCast(OSData, chosen->getProperty("xnu-gpu-vram-mb"))) {
      if (vr->getLength() >= sizeof(gpuVramMb))
        memcpy(&gpuVramMb, vr->getBytesNoCopy(), sizeof(gpuVramMb));
    }
    chosen->release();
  }
  setProperty("class-code", &classCode, sizeof(classCode));
  // ANGLE's Metal backend refuses a Mac whose ancestor carries NVIDIA vendor-id (0x10de),
  // forcing Chrome to fall back to software rendering; omit vendor-id for NVIDIA hosts.
  if (vendorId != 0x10deU)
    setProperty("vendor-id", &vendorId, sizeof(vendorId));
  setProperty("device-id", &deviceId, sizeof(deviceId));
  if (gpuModel[0])
    setProperty("model", gpuModel, static_cast<unsigned>(strlen(gpuModel) + 1));
  if (gpuVramMb > 0) {
    uint64_t vramBytes = static_cast<uint64_t>(gpuVramMb) << 20;
    setProperty("VRAM,totalsize", &vramBytes, sizeof(vramBytes));
    setProperty("VRAM,totalMB", static_cast<uint64_t>(gpuVramMb), 32);
  }
  setProperty("XnuDisplayDirect", kOSBooleanFalse);
  gXnuDisplayNub = this;
  registerService();

  // Publish XnuAGDC (AppleGraphicsDeviceControl) as the child of XnuDisplayNub
  // and parent of both XnuFramebuffer and XnuCpuMetalAccelerator so:
  //   - AppleGPUWrangler groups gpuc + fb + accel into a single GPU entry
  //     (no 60 s GPUWranglerWaitForPublish timeout for an orphaned gpuc).
  //   - IOPresentment walks up recursively to XnuDisplayNub (class-code 0x030000)
  //     and associates XnuAGDC, XnuFramebuffer, and XnuCpuMetalAccelerator.
  if (OSObject *obj = OSMetaClass::allocClassWithName("XnuAGDC")) {
    if (IOService *agdc = OSDynamicCast(IOService, obj)) {
      if (agdc->init()) {
        if (gpuModel[0])
          agdc->setProperty("model", gpuModel, static_cast<unsigned>(strlen(gpuModel) + 1));
        if (vendorId != 0x10deU)
          agdc->setProperty("vendor-id", &vendorId, sizeof(vendorId));
        if (agdc->attach(this)) {
          if (!agdc->start(this))
            agdc->detach(this);
        }
      }
    }
    obj->release();
  }
  return true;
}

// Dedicated per-pipe provider nub under XnuAGDC so up to kMaxDisplays (4)
// XnuIntelFramebuffer instances can each open their provider exclusively.
class XnuDisplayPipeNub : public IOService {
  OSDeclareDefaultStructors(XnuDisplayPipeNub)
};

OSDefineMetaClassAndStructors(XnuDisplayPipeNub, IOService)

class XnuIntelFramebuffer;
class IOAccelDisplayPipeUserClient2;
// Named XnuIntelFramebuffer so CoreDisplay's GetSystemGPUVendors substring check
// for "Intel" enables both IsIOPEnabled=1 and IsMetalUsed=1 on x86_64.
static XnuIntelFramebuffer *gXnuFramebuffers[kMaxDisplays] = {};
static constexpr uint32_t kMaxPipeClients = 16;
static IOAccelDisplayPipeUserClient2 *gPipeClients[kMaxPipeClients] = {};
static IOLock *gFbLock = nullptr;
static void notifyPipeFlipDone(uint32_t unit);
static uint32_t gDisplaySurfIDs[kMaxDisplaySurfaces] = {};
static uint32_t gDisplaySurfNext = 0;
static uint32_t gDisplaySurfCount = 0;
static uint32_t gDisplayDirectMask = 0;
static IOBufferMemoryDescriptor *gCursorShmBuf = nullptr;
static uint8_t *gCursorShmPtr = nullptr;
static bool gCursorShmRegistered = false;

static void syncDisplayNubDirectProp()
{
  if (!gXnuDisplayNub)
    return;
  gXnuDisplayNub->setProperty("XnuDisplayDirect",
                              gDisplayDirectMask ? kOSBooleanTrue : kOSBooleanFalse);
}

static void recordDisplaySurface(uint32_t surfID)
{
  if (!surfID || !gFbLock)
    return;
  bool added = false;
  uint32_t snap[kMaxDisplaySurfaces] = {};
  uint32_t count = 0;
  IOLockLock(gFbLock);
  bool found = false;
  for (uint32_t i = 0; i < gDisplaySurfCount; i++) {
    if (gDisplaySurfIDs[i] == surfID) {
      found = true;
      break;
    }
  }
  if (!found) {
    if (gDisplaySurfCount < kMaxDisplaySurfaces) {
      gDisplaySurfIDs[gDisplaySurfCount++] = surfID;
    } else {
      gDisplaySurfIDs[gDisplaySurfNext % kMaxDisplaySurfaces] = surfID;
      gDisplaySurfNext++;
    }
    count = gDisplaySurfCount;
    memcpy(snap, gDisplaySurfIDs, count * sizeof(uint32_t));
    added = true;
  }
  IOLockUnlock(gFbLock);
  if (added && gXnuDisplayNub) {
    if (OSData *d = OSData::withBytes(snap, count * sizeof(uint32_t))) {
      gXnuDisplayNub->setProperty("XnuDisplaySurfaces", d);
      d->release();
    }
  }
}

class XnuIntelFramebuffer : public IOFramebuffer {
  OSDeclareDefaultStructors(XnuIntelFramebuffer)

  using super = IOFramebuffer;

  uint32_t fUnit = 0;
  bool fConnected = false;
  bool fBuiltin = true;
  bool fDirectScanout = false;
  uint32_t fHostDispGen = 0;
  uint32_t fHostFlipSeq = 0;

  IOBufferMemoryDescriptor *fDynBuf = nullptr;
  bool fDynShmRegistered = false;
  IODeviceMemory *fVram = nullptr;
  IOMemoryMap *fVramMap = nullptr;
  uint8_t *fVramPtr = nullptr;
  IOPhysicalAddress fPhysAddr = 0;
  IOByteCount fVramSize = 0;
  UInt32 fNativeWidth = 0;
  UInt32 fNativeHeight = 0;
  UInt32 fWidth = 0;
  UInt32 fHeight = 0;
  UInt32 fRowBytes = 0;
  UInt32 fRefreshHz = kDefaultRefreshHz;
  UInt32 fVblPeriodUs = 16667;
  UInt32 fPhysMmW = 0;
  UInt32 fPhysMmH = 0;
  bool fHiDpi = false;
  bool fHasEdidExt = false;
  IODisplayModeID fCurrentMode = kXnuModeID;
  UInt32 fModeCount = 0;
  XnuDisplayMode fModes[kMaxModes] = {};
  UInt32 fPowerState = 1;
  uint8_t fEdid[128] = {};
  uint8_t fEdidExt[128] = {};
  uint64_t fPipeFrames = 0;
  uint64_t fDirectFrames = 0;

  static constexpr uint32_t kMaxSurfaceMaps = 4;
  struct SurfaceMap {
    IOSurface *surface;
    IOMemoryDescriptor *memory;
    IOMemoryMap *map;
    uint64_t used;
  };
  SurfaceMap fSurfaceMaps[kMaxSurfaceMaps] = {};
  uint64_t fSurfaceMapClock = 0;
  uint64_t fSurfaceMapHits = 0;
  uint64_t fSurfaceMapMisses = 0;
  IOSurface *fLastPresentedSurf = nullptr;
  uint8_t *fCursorConvBuf = nullptr;

  IOTimerEventSource *fVblTimer = nullptr;
  IOWorkLoop *fVblWorkLoop = nullptr;   // owned only if getWorkLoop() was null
  IOWorkLoop *fVblOwnerWL = nullptr;    // non-owning workloop fVblTimer is attached to
  uint64_t fNextVblAbs = 0;
  uint64_t fLastHostVblankAbs = 0;
  XnuInterruptRec fVblIntr = {};
  XnuInterruptRec fConnectIntr = {};

  IOTimerEventSource *ensureVblTimer();
  void scheduleNextVbl(bool resetAnchor);
  void teardownVblTimer();
  static void vblTimerFired(OSObject *owner, IOTimerEventSource *sender);
  void handleVblTick(IOTimerEventSource *sender);
  void buildModeTable();
  void rebuildEdidAndModes();
  bool ensureSecondaryVram(IOByteCount needBytes, bool registerShm);
  void releaseSecondaryVram();
  const XnuDisplayMode *findMode(IODisplayModeID displayMode) const;
  const uint8_t *mapSurfaceLocked(IOSurface *surf, IOMemoryDescriptor *md);

public:
  uint32_t unit() const { return fUnit; }
  bool isConnected() const { return fConnected; }
  UInt32 width() const { return fWidth; }
  UInt32 height() const { return fHeight; }
  UInt32 refreshHz() const { return fRefreshHz; }
  UInt32 vblPeriodUs() const { return fVblPeriodUs; }
  bool presentIOSurface(IOSurface *surf, uint32_t surfID, bool forceLog = false,
                        bool *outDirect = nullptr);
  bool blitIOSurface(IOSurface *surf, bool forceLog = false);
  void applyHostDisplay(const struct linux64_bus_display &d);
  void releaseSurfaceMaps();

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
  IOReturn setCursorImage(void *cursorImage) override;
  IOReturn setCursorState(SInt32 x, SInt32 y, bool visible) override;
};

OSDefineMetaClassAndStructors(XnuIntelFramebuffer, IOFramebuffer)

IOTimerEventSource *XnuIntelFramebuffer::ensureVblTimer()
{
  if (fVblTimer)
    return fVblTimer;
  // IOFramebuffer::getWorkLoop() returns null during enableController() because
  // IOFramebuffer allocates its controller workloop afterwards; attach lazily here.
  IOWorkLoop *wl = getWorkLoop();
  if (!wl) {
    if (!fVblWorkLoop)
      fVblWorkLoop = IOWorkLoop::workLoop();
    wl = fVblWorkLoop;
  }
  if (!wl)
    return nullptr;
  IOTimerEventSource *timer = IOTimerEventSource::timerEventSource(this, vblTimerFired);
  if (!timer)
    return nullptr;
  if (wl->addEventSource(timer) != kIOReturnSuccess) {
    timer->release();
    return nullptr;
  }
  fVblTimer = timer;
  fVblOwnerWL = wl;
  return fVblTimer;
}

void XnuIntelFramebuffer::teardownVblTimer()
{
  if (fVblTimer) {
    fVblTimer->cancelTimeout();
    if (fVblOwnerWL)
      fVblOwnerWL->removeEventSource(fVblTimer);
    fVblTimer->release();
    fVblTimer = nullptr;
    fVblOwnerWL = nullptr;
  }
  if (fVblWorkLoop) {
    fVblWorkLoop->release();
    fVblWorkLoop = nullptr;
  }
  fNextVblAbs = 0;
}

void XnuIntelFramebuffer::scheduleNextVbl(bool resetAnchor)
{
  IOTimerEventSource *timer = ensureVblTimer();
  if (!timer)
    return;
  uint32_t hz = fRefreshHz ? fRefreshHz : kDefaultRefreshHz;
  uint64_t periodNs = 1000000000ULL / hz;
  uint64_t periodAbs = 0;
  nanoseconds_to_absolutetime(periodNs, &periodAbs);
  if (periodAbs == 0)
    periodAbs = 1;
  uint64_t now = mach_absolute_time();
  if (resetAnchor || fNextVblAbs == 0 || fNextVblAbs + periodAbs <= now) {
    fNextVblAbs = now + periodAbs;
  } else {
    uint64_t step = periodAbs;
    uint64_t hostAbs = __atomic_load_n(&fLastHostVblankAbs, __ATOMIC_RELAXED);
    if (hostAbs != 0 && now >= hostAbs && (now - hostAbs) < periodAbs * 4ULL) {
      // Gently steer synthetic VBL phase toward recent host DRM VBlank (~3% max per tick).
      uint64_t maxAdj = periodAbs >> 5;
      uint64_t rem = (now - hostAbs) % periodAbs;
      if (rem <= periodAbs / 2ULL) {
        step = periodAbs - (rem < maxAdj ? rem : maxAdj);
      } else {
        uint64_t early = periodAbs - rem;
        step = periodAbs + (early < maxAdj ? early : maxAdj);
      }
    }
    fNextVblAbs += step;
    if (fNextVblAbs <= now)
      fNextVblAbs = now + periodAbs;
  }
  timer->wakeAtTime(kIOTimeOptionsWithLeeway, fNextVblAbs, 0);
}

void XnuIntelFramebuffer::vblTimerFired(OSObject *owner, IOTimerEventSource *sender)
{
  if (auto *self = OSDynamicCast(XnuIntelFramebuffer, owner))
    self->handleVblTick(sender);
}

void XnuIntelFramebuffer::handleVblTick(IOTimerEventSource *)
{
  if (fVblIntr.enabled && fVblIntr.proc)
    fVblIntr.proc(fVblIntr.target, fVblIntr.ref);
  if (fVblIntr.enabled)
    scheduleNextVbl(false);
}

const XnuDisplayMode *XnuIntelFramebuffer::findMode(IODisplayModeID displayMode) const
{
  for (UInt32 i = 0; i < fModeCount; i++) {
    if (fModes[i].id == displayMode)
      return &fModes[i];
  }
  return nullptr;
}

void XnuIntelFramebuffer::buildModeTable()
{
  fModeCount = 0;
  auto addMode = [&](UInt32 w, UInt32 h, UInt32 flags) {
    if (fModeCount >= kMaxModes || w < 640 || h < 480)
      return;
    if (w > fNativeWidth || h > fNativeHeight)
      return;
    if (static_cast<IOByteCount>(w) * 4ULL * h > fVramSize)
      return;
    for (UInt32 i = 0; i < fModeCount; i++) {
      if (fModes[i].width == w && fModes[i].height == h)
        return;
    }
    IODisplayModeID id = static_cast<IODisplayModeID>(fModeCount + 1);
    fModes[fModeCount++] = {id, w, h, fRefreshHz, flags};
  };

  UInt32 nativeFlags = kDisplayModeValidFlag | kDisplayModeSafeFlag |
                       kDisplayModeDefaultFlag | kDisplayModeAlwaysShowFlag |
                       kDisplayModeNativeFlag | kDisplayModeAcceleratorBackedFlag |
                       kDisplayModeValidForHiResFlag | kDisplayModeBuiltInFlag;
  addMode(fNativeWidth, fNativeHeight, nativeFlags);

  // Exact 1/2 physical dimensions: direct 2x HiDPI logical partner when native >= 1600x1000.
  UInt32 scaledBase = kDisplayModeValidFlag | kDisplayModeSafeFlag |
                      kDisplayModeAlwaysShowFlag | kDisplayModeAcceleratorBackedFlag |
                      kDisplayModeBuiltInFlag;
  if (fNativeWidth >= 1600 && fNativeHeight >= 1000 &&
      (fNativeWidth % 2) == 0 && (fNativeHeight % 2) == 0) {
    addMode(fNativeWidth / 2, fNativeHeight / 2, scaledBase | kDisplayModeValidForHiResFlag);
  }

  // Standard aspect-compatible scaled modes so System Settings -> Displays offers
  // clean Retina / scaled choices without distortion.
  static const struct { UInt32 w, h; } kPresets[] = {
    {5120, 2880}, {3840, 2160}, {3008, 1692}, {2880, 1800},
    {2560, 1600}, {2560, 1440}, {2304, 1440}, {2048, 1152},
    {1920, 1200}, {1920, 1080}, {1680, 1050}, {1600, 900},
    {1440, 900},  {1280, 800},  {1280, 720},
  };
  for (const auto &p : kPresets) {
    if (p.w > fNativeWidth || p.h > fNativeHeight)
      continue;
    // Match aspect ratio within ~3%: |p.w * fNativeHeight - fNativeWidth * p.h| * 33 <= fNativeWidth * p.h
    uint64_t lhs = static_cast<uint64_t>(p.w) * fNativeHeight;
    uint64_t rhs = static_cast<uint64_t>(fNativeWidth) * p.h;
    uint64_t diff = lhs > rhs ? (lhs - rhs) : (rhs - lhs);
    if (diff * 33ULL > rhs)
      continue;
    UInt32 fl = scaledBase;
    if (p.w >= 1280)
      fl |= kDisplayModeValidForHiResFlag;
    addMode(p.w, p.h, fl);
  }
}

bool XnuIntelFramebuffer::start(IOService *provider)
{
  if (!provider)
    return false;

  fUnit = 0;
  if (OSNumber *un = OSDynamicCast(OSNumber, provider->getProperty("XnuDisplayUnit"))) {
    uint32_t u = un->unsigned32BitValue();
    if (u >= kMaxDisplays)
      return false;
    fUnit = u;
  }

  // CoreDisplay / WindowServer requires IOFBDependentID & IOFBDependentIndex
  // (matching AppleVirtualGraphics / AppleBochVGAFB) to bind an IOFramebuffer,
  // and IOAccelTypes / IOAccelIndex / IOAccelRevision for IOAccelFindAccelerator()
  // to associate our XnuCpuMetalAccelerator with this display for Metal compositing.
  IOService *depParent = provider->getProvider();
  setProperty("IOFBDependentID",
              static_cast<uint64_t>((depParent ? depParent : provider)->getRegistryEntryID()), 64);
  setProperty("IOFBDependentIndex", static_cast<uint64_t>(fUnit), 32);
  setProperty("XnuDisplayUnit", static_cast<uint64_t>(fUnit), 32);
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
    gXnuFramebuffers[fUnit] = this;
    if (fDirectScanout)
      gDisplayDirectMask |= (1U << fUnit);
    IOLockUnlock(gFbLock);
  }
  struct linux64_bus_display hostDisp;
  memset(&hostDisp, 0, sizeof(hostDisp));
  if (linux64_bus_display_get(fUnit, &hostDisp) == 0 && hostDisp.generation != 0)
    applyHostDisplay(hostDisp);
  else
    syncDisplayNubDirectProp();
  registerService();
  return true;
}

const uint8_t *XnuIntelFramebuffer::mapSurfaceLocked(IOSurface *surf, IOMemoryDescriptor *md)
{
  SurfaceMap *slot = &fSurfaceMaps[0];
  for (SurfaceMap &entry : fSurfaceMaps) {
    if (entry.surface == surf && entry.memory == md) {
      entry.used = ++fSurfaceMapClock;
      fSurfaceMapHits++;
      return reinterpret_cast<const uint8_t *>(entry.map->getVirtualAddress());
    }
    if (entry.used < slot->used)
      slot = &entry;
  }
  if (slot->surface) {
    slot->map->release();
    slot->memory->complete(kIODirectionOut);
    slot->memory->release();
    reinterpret_cast<OSObject *>(slot->surface)->release();
    *slot = {};
  }
  if (md->prepare(kIODirectionOut) != kIOReturnSuccess)
    return nullptr;
  IOMemoryMap *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
  if (!map) {
    md->complete(kIODirectionOut);
    return nullptr;
  }
  md->retain();
  reinterpret_cast<OSObject *>(surf)->retain();
  *slot = {surf, md, map, ++fSurfaceMapClock};
  fSurfaceMapMisses++;
  return reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
}

void XnuIntelFramebuffer::releaseSurfaceMaps()
{
  for (SurfaceMap &entry : fSurfaceMaps) {
    if (!entry.surface)
      continue;
    entry.map->release();
    entry.memory->complete(kIODirectionOut);
    entry.memory->release();
    reinterpret_cast<OSObject *>(entry.surface)->release();
    entry = {};
  }
  if (fLastPresentedSurf) {
    reinterpret_cast<OSObject *>(fLastPresentedSurf)->release();
    fLastPresentedSurf = nullptr;
  }
}

static void markSurfaceFenced(IOSurface *surf)
{
  if (!surf)
    return;
  uint32_t unused = 0;
  OSObject *val = ioSurfaceCopyValue(surf, "XnuDisplayFence", &unused);
  const bool already = (val == kOSBooleanTrue);
  OSSafeReleaseNULL(val);
  if (!already)
    ioSurfaceSetValue(surf, "XnuDisplayFence", kOSBooleanTrue, &unused);
}

static void clearSurfacePending(IOSurface *surf)
{
  if (!surf)
    return;
  uint32_t unused = 0;
  OSObject *val = ioSurfaceCopyValue(surf, "XnuDisplayPending", &unused);
  const bool pending = (val == kOSBooleanTrue);
  OSSafeReleaseNULL(val);
  if (pending)
    ioSurfaceSetValue(surf, "XnuDisplayPending", kOSBooleanFalse, &unused);
}

static void waitSurfaceFencePending(IOSurface *surf)
{
  if (!surf)
    return;
  uint32_t unused = 0;
  for (int i = 0; i < 100; i++) {
    OSObject *val = ioSurfaceCopyValue(surf, "XnuDisplayPending", &unused);
    const bool pending = (val == kOSBooleanTrue);
    OSSafeReleaseNULL(val);
    if (!pending)
      break;
    IOSleep(1);
  }
}

static uint64_t readSurfaceWriteSeq(IOSurface *surf)
{
  if (!surf)
    return 0;
  uint32_t unused = 0;
  OSObject *val = ioSurfaceCopyValue(surf, "XnuWriteSeq", &unused);
  uint64_t seq = 0;
  if (OSNumber *num = OSDynamicCast(OSNumber, val))
    seq = num->unsigned64BitValue();
  OSSafeReleaseNULL(val);
  return seq;
}

static int presentDirectWithSeq(uint32_t unit, uint32_t width, uint32_t height,
                                uint32_t surfID, uint32_t stride, uint64_t writeSeq)
{
  struct linux64_bus_req q = {};
  q.op = LINUX64_BUS_OP_DISPLAY_PRESENT;
  q.unit = unit;
  q.arg0 = (static_cast<uint64_t>(width) << 32) | static_cast<uint64_t>(height);
  q.arg1 = (static_cast<uint64_t>(surfID) << 32) | static_cast<uint64_t>(stride);
  q.len = writeSeq;
  return static_cast<int>(linux64_bus_op(&q));
}

bool XnuIntelFramebuffer::presentIOSurface(IOSurface *surf, uint32_t surfID,
                                           bool forceLog, bool *outDirect)
{
  if (outDirect)
    *outDirect = false;
  if (!surf || !fConnected || !fWidth || !fHeight)
    return false;
  if (fDirectScanout && surfID != 0) {
    uint32_t sw = static_cast<uint32_t>(ioSurfaceWidth(surf));
    uint32_t sh = static_cast<uint32_t>(ioSurfaceHeight(surf));
    uint32_t sbpr = static_cast<uint32_t>(ioSurfaceBytesPerRow(surf));
    uint64_t writeSeq = readSurfaceWriteSeq(surf);
    if (sw && sh && presentDirectWithSeq(fUnit, sw, sh, surfID, sbpr, writeSeq) > 0) {
      if (fDirectFrames == 0 || forceLog) {
        IOLog("XnuFramebuffer[%u]: DisplayPipe DMA-BUF zero-copy active (surf=0x%x %ux%u seq=%llu)\n",
              static_cast<unsigned>(fUnit), static_cast<unsigned>(surfID),
              static_cast<unsigned>(sw), static_cast<unsigned>(sh),
              static_cast<unsigned long long>(writeSeq));
      }
      fDirectFrames++;
      fPipeFrames++;
      if (fDirectFrames == 1 || forceLog || (fDirectFrames & 0x3f) == 0) {
        setProperty("XnuDirectFrames", fDirectFrames, 64);
        setProperty("XnuPipeFrames", fPipeFrames, 64);
      }
      if (outDirect)
        *outDirect = true;
      return true;
    }
  }
  markSurfaceFenced(surf);
  if (fLastPresentedSurf != surf) {
    if (fLastPresentedSurf) {
      clearSurfacePending(fLastPresentedSurf);
      reinterpret_cast<OSObject *>(fLastPresentedSurf)->release();
    }
    reinterpret_cast<OSObject *>(surf)->retain();
    fLastPresentedSurf = surf;
  }
  return blitIOSurface(surf, forceLog);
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

  if (const uint8_t *mappedBase = mapSurfaceLocked(surf, md)) {
    const uint8_t *src = mappedBase + sbase;
    uint8_t *dst = fVramPtr;
    if (sw == fWidth && sh == fHeight) {
      size_t rowCopy = static_cast<size_t>(sw * 4ULL);
      if (rowCopy > fRowBytes) rowCopy = fRowBytes;
      if (rowCopy > sbpr) rowCopy = static_cast<size_t>(sbpr);
      if (sbpr == fRowBytes && rowCopy == fRowBytes) {
        memcpy(dst, src, static_cast<size_t>(fRowBytes) * fHeight);
      } else {
        for (uint64_t y = 0; y < fHeight; y++)
          memcpy(dst + y * fRowBytes, src + y * sbpr, rowCopy);
      }
    } else if (sw == static_cast<uint64_t>(fWidth) * 2ULL &&
               sh == static_cast<uint64_t>(fHeight) * 2ULL) {
      // Exact 2x HiDPI supersample -> physical panel: crisp 2x2 box filter.
      for (uint32_t y = 0; y < fHeight; y++) {
        const uint32_t *s0 = reinterpret_cast<const uint32_t *>(src + (static_cast<uint64_t>(y) * 2ULL) * sbpr);
        const uint32_t *s1 = reinterpret_cast<const uint32_t *>(src + (static_cast<uint64_t>(y) * 2ULL + 1ULL) * sbpr);
        uint32_t *d = reinterpret_cast<uint32_t *>(dst + static_cast<uint64_t>(y) * fRowBytes);
        for (uint32_t x = 0; x < fWidth; x++) {
          uint32_t p00 = s0[x * 2];
          uint32_t p01 = s0[x * 2 + 1];
          uint32_t p10 = s1[x * 2];
          uint32_t p11 = s1[x * 2 + 1];
          uint32_t rb = (p00 & 0x00ff00ffU) + (p01 & 0x00ff00ffU) +
                        (p10 & 0x00ff00ffU) + (p11 & 0x00ff00ffU) + 0x00020002U;
          uint32_t g  = (p00 & 0x0000ff00U) + (p01 & 0x0000ff00U) +
                        (p10 & 0x0000ff00U) + (p11 & 0x0000ff00U) + 0x00000200U;
          d[x] = 0xff000000U | ((rb >> 2) & 0x00ff00ffU) | ((g >> 2) & 0x0000ff00U);
        }
      }
    } else {
      // Fractional scaled HiDPI (e.g. 5120x2880 -> 3840x2160): integer bilinear filter.
      uint64_t stepX = (sw << 16) / fWidth;
      uint64_t stepY = (sh << 16) / fHeight;
      uint64_t maxSx = sw - 1;
      uint64_t maxSy = sh - 1;
      for (uint32_t y = 0; y < fHeight; y++) {
        uint64_t fy = (static_cast<uint64_t>(y) * stepY);
        uint64_t sy0 = fy >> 16;
        uint64_t sy1 = (sy0 < maxSy) ? (sy0 + 1) : maxSy;
        uint32_t wy = static_cast<uint32_t>((fy >> 8) & 0xffU);
        uint32_t iwy = 256U - wy;
        const uint32_t *s0 = reinterpret_cast<const uint32_t *>(src + sy0 * sbpr);
        const uint32_t *s1 = reinterpret_cast<const uint32_t *>(src + sy1 * sbpr);
        uint32_t *d = reinterpret_cast<uint32_t *>(dst + static_cast<uint64_t>(y) * fRowBytes);
        uint64_t fx = 0;
        for (uint32_t x = 0; x < fWidth; x++, fx += stepX) {
          uint64_t sx0 = fx >> 16;
          uint64_t sx1 = (sx0 < maxSx) ? (sx0 + 1) : maxSx;
          uint32_t wx = static_cast<uint32_t>((fx >> 8) & 0xffU);
          uint32_t iwx = 256U - wx;
          uint32_t p00 = s0[sx0], p01 = s0[sx1];
          uint32_t p10 = s1[sx0], p11 = s1[sx1];
          uint32_t rb0 = (((p00 & 0x00ff00ffU) * iwx + (p01 & 0x00ff00ffU) * wx) >> 8) & 0x00ff00ffU;
          uint32_t rb1 = (((p10 & 0x00ff00ffU) * iwx + (p11 & 0x00ff00ffU) * wx) >> 8) & 0x00ff00ffU;
          uint32_t g0  = (((p00 & 0x0000ff00U) * iwx + (p01 & 0x0000ff00U) * wx) >> 8) & 0x0000ff00U;
          uint32_t g1  = (((p10 & 0x0000ff00U) * iwx + (p11 & 0x0000ff00U) * wx) >> 8) & 0x0000ff00U;
          uint32_t rb  = ((rb0 * iwy + rb1 * wy) >> 8) & 0x00ff00ffU;
          uint32_t g   = ((g0  * iwy + g1  * wy) >> 8) & 0x0000ff00U;
          d[x] = 0xff000000U | rb | g;
        }
      }
    }
  } else {
    if (md->prepare(kIODirectionOut) != kIOReturnSuccess)
      return false;
    uint64_t copyW = sw < fWidth ? sw : fWidth;
    uint64_t copyH = sh < fHeight ? sh : fHeight;
    size_t rowCopy = static_cast<size_t>(copyW * 4ULL);
    if (rowCopy > fRowBytes) rowCopy = fRowBytes;
    if (rowCopy > sbpr) rowCopy = static_cast<size_t>(sbpr);
    for (uint64_t y = 0; y < copyH; y++)
      md->readBytes(sbase + y * sbpr, fVramPtr + y * fRowBytes, rowCopy);
    md->complete(kIODirectionOut);
  }

  // Wake Linux /dev/fki-bus (and /dev/xnu-fb alias) DRM/KMS readers immediately after frame commit.
  notifyHostFramebuffer(fUnit, fWidth, fHeight, fRowBytes);

  if (fPipeFrames == 0 || forceLog) {
    IOLog("XnuFramebuffer[%u]: DisplayPipe frame #%llu blitted (%llux%llu -> %ux%u bpr=%llu fmt=0x%x)\n",
          static_cast<unsigned>(fUnit),
          static_cast<unsigned long long>(fPipeFrames + 1),
          static_cast<unsigned long long>(sw), static_cast<unsigned long long>(sh),
          static_cast<unsigned>(fWidth), static_cast<unsigned>(fHeight),
          static_cast<unsigned long long>(sbpr), static_cast<unsigned>(fmt));
  }
  fPipeFrames++;
  if (fPipeFrames == 1 || forceLog || (fPipeFrames & 0x3f) == 0) {
    setProperty("XnuPipeFrames", fPipeFrames, 64);
    setProperty("XnuSurfaceMapHits", fSurfaceMapHits, 64);
    setProperty("XnuSurfaceMapMisses", fSurfaceMapMisses, 64);
  }
  return true;
}

void XnuIntelFramebuffer::rebuildEdidAndModes()
{
  uint64_t pclkHz = static_cast<uint64_t>(fNativeWidth + 160) * (fNativeHeight + 30) * fRefreshHz;
  fHasEdidExt = (fNativeWidth > 4095 || fNativeHeight > 4095 || ((pclkHz + 5000ULL) / 10000ULL) > 0xffffULL);
  buildEdid13(fEdid, fUnit, fNativeWidth, fNativeHeight, fRefreshHz, fPhysMmW, fPhysMmH, fHiDpi, fHasEdidExt);
  if (fHasEdidExt)
    buildDisplayIdExt(fEdidExt, fNativeWidth, fNativeHeight, fRefreshHz);
  buildModeTable();
  fCurrentMode = kXnuModeID;
  setProperty("IOFBMemorySize", static_cast<uint64_t>(fVramSize), 64);
  setProperty("IOFBWidth", static_cast<uint64_t>(fWidth), 32);
  setProperty("IOFBHeight", static_cast<uint64_t>(fHeight), 32);
  setProperty("XnuRefreshHz", static_cast<uint64_t>(fRefreshHz), 32);
  setProperty("XnuHiDPI", fHiDpi ? kOSBooleanTrue : kOSBooleanFalse);
}

void XnuIntelFramebuffer::releaseSecondaryVram()
{
  if (fUnit == 0)
    return;
  if (fDynShmRegistered) {
    linux64_shm_unregister(LINUX64_SHM_FB_UNIT(fUnit));
    fDynShmRegistered = false;
  }
  fVramPtr = nullptr;
  if (fVramMap) {
    fVramMap->release();
    fVramMap = nullptr;
  }
  if (fVram) {
    fVram->release();
    fVram = nullptr;
  }
  if (fDynBuf) {
    fDynBuf->complete();
    fDynBuf->release();
    fDynBuf = nullptr;
  }
  fPhysAddr = 0;
  fVramSize = 0;
}

bool XnuIntelFramebuffer::ensureSecondaryVram(IOByteCount needBytes, bool registerShm)
{
  if (fUnit == 0)
    return fVram != nullptr;
  IOByteCount aligned = (needBytes + 4095ULL) & ~4095ULL;
  if (aligned < 4096ULL)
    aligned = 4096ULL;
  if (fDynBuf && fVramSize >= aligned) {
    if (registerShm && !fDynShmRegistered && fPhysAddr) {
      uint64_t m0 = (static_cast<uint64_t>(fWidth) << 32) | fHeight;
      uint64_t m1 = (static_cast<uint64_t>(fRowBytes) << 32) |
                    (static_cast<uint64_t>(fHiDpi ? 2U : 1U) << 16) | (fRefreshHz & 0xffffU);
      if (linux64_shm_register(LINUX64_SHM_FB_UNIT(fUnit), fPhysAddr, fVramSize, m0, m1) == 0)
        fDynShmRegistered = true;
    }
    return true;
  }

  releaseSecondaryVram();
  IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
      kernel_task,
      static_cast<IOOptionBits>(kIODirectionInOut) |
          static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
      aligned, 0ULL);
  if (!buf)
    return false;
  if (buf->prepare() != kIOReturnSuccess) {
    buf->release();
    return false;
  }
  IOByteCount segLen = 0;
  IOPhysicalAddress gpa = buf->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
  if (!gpa || segLen < aligned) {
    buf->complete();
    buf->release();
    return false;
  }
  IODeviceMemory *mem = IODeviceMemory::withRange(gpa, aligned);
  if (!mem) {
    buf->complete();
    buf->release();
    return false;
  }
  fDynBuf = buf;
  fVram = mem;
  fPhysAddr = gpa;
  fVramSize = aligned;
  fVramPtr = static_cast<uint8_t *>(buf->getBytesNoCopy());
  if (fVramPtr)
    memset(fVramPtr, 0, aligned);

  if (registerShm) {
    uint64_t m0 = (static_cast<uint64_t>(fWidth) << 32) | fHeight;
    uint64_t m1 = (static_cast<uint64_t>(fRowBytes) << 32) |
                  (static_cast<uint64_t>(fHiDpi ? 2U : 1U) << 16) | (fRefreshHz & 0xffffU);
    if (linux64_shm_register(LINUX64_SHM_FB_UNIT(fUnit), fPhysAddr, fVramSize, m0, m1) == 0)
      fDynShmRegistered = true;
  }
  return true;
}

void XnuIntelFramebuffer::applyHostDisplay(const struct linux64_bus_display &d)
{
  bool wantDirect = (d.flags & LINUX64_DISPLAY_FLAG_DMABUF) != 0;
  bool wantConn = (d.connected != 0) && d.width >= 640 && d.height >= 480;
  bool wantBuiltin = (d.flags & LINUX64_DISPLAY_FLAG_BUILTIN) != 0;
  bool fireConnect = false;
  IOFBInterruptProc connProc = nullptr;
  OSObject *connTarget = nullptr;
  void *connRef = nullptr;

  if (gFbLock)
    IOLockLock(gFbLock);

  uint32_t prevDirectMask = gDisplayDirectMask;
  fDirectScanout = wantDirect;
  if (wantDirect)
    gDisplayDirectMask |= (1U << fUnit);
  else
    gDisplayDirectMask &= ~(1U << fUnit);
  bool directMaskChanged = (gDisplayDirectMask != prevDirectMask);

  bool flipDone = (d.flip_seq != fHostFlipSeq);
  if (flipDone) {
    fHostFlipSeq = d.flip_seq;
    __atomic_store_n(&fLastHostVblankAbs, mach_absolute_time(), __ATOMIC_RELAXED);
  }

  if (d.generation != fHostDispGen) {
    fHostDispGen = d.generation;
    if (fUnit > 0) {
      fBuiltin = wantBuiltin;
      if (wantConn) {
        bool geomChanged = (!fConnected || d.width != fNativeWidth || d.height != fNativeHeight ||
                            (d.refresh_hz >= 24 && d.refresh_hz <= 240 && d.refresh_hz != fRefreshHz));
        if (geomChanged) {
          releaseSurfaceMaps();
          fNativeWidth = d.width;
          fNativeHeight = d.height;
          fWidth = d.width;
          fHeight = d.height;
          fRowBytes = d.width * 4U;
          fRefreshHz = (d.refresh_hz >= 24 && d.refresh_hz <= 240) ? d.refresh_hz : kDefaultRefreshHz;
          fVblPeriodUs = (1000000U + fRefreshHz / 2U) / fRefreshHz;
          fHiDpi = (d.flags & LINUX64_DISPLAY_FLAG_HIDPI) != 0;
          fPhysMmW = d.mm_width >= 100 ? d.mm_width : (fNativeWidth * 254U) / (fHiDpi ? 2200U : 960U);
          fPhysMmH = d.mm_height >= 100 ? d.mm_height : (fNativeHeight * 254U) / (fHiDpi ? 2200U : 960U);
          if (ensureSecondaryVram(static_cast<IOByteCount>(fRowBytes) * fHeight, true)) {
            rebuildEdidAndModes();
            fConnected = true;
            fireConnect = true;
            IOLog("XnuFramebuffer[%u]: hotplug connected %ux%u@%uHz (hidpi=%d, dmabuf=%d)\n",
                  static_cast<unsigned>(fUnit), static_cast<unsigned>(fWidth),
                  static_cast<unsigned>(fHeight), static_cast<unsigned>(fRefreshHz),
                  fHiDpi ? 1 : 0, fDirectScanout ? 1 : 0);
          } else {
            fConnected = false;
            IOLog("XnuFramebuffer[%u]: failed to allocate secondary VRAM for %ux%u\n",
                  static_cast<unsigned>(fUnit), static_cast<unsigned>(fWidth),
                  static_cast<unsigned>(fHeight));
          }
        }
      } else if (fConnected) {
        releaseSurfaceMaps();
        fConnected = false;
        (void)ensureSecondaryVram(4096ULL, false);
        fireConnect = true;
        IOLog("XnuFramebuffer[%u]: hotplug disconnected\n", static_cast<unsigned>(fUnit));
      }
    } else if (wantConn) {
      fBuiltin = wantBuiltin;
    }
  }

  if (fireConnect && fConnectIntr.enabled && fConnectIntr.proc) {
    connProc = fConnectIntr.proc;
    connTarget = fConnectIntr.target;
    connRef = fConnectIntr.ref;
  }
  if (gFbLock)
    IOLockUnlock(gFbLock);

  if (directMaskChanged)
    syncDisplayNubDirectProp();
  if (flipDone)
    notifyPipeFlipDone(fUnit);
  if (connProc)
    connProc(connTarget, connRef);
}

static bool ensureCursorShm()
{
  if (__atomic_load_n(&gCursorShmPtr, __ATOMIC_ACQUIRE) &&
      __atomic_load_n(&gCursorShmRegistered, __ATOMIC_ACQUIRE))
    return true;
  if (!gFbLock)
    gFbLock = IOLockAlloc();
  if (!gFbLock)
    return false;
  IOLockLock(gFbLock);
  if (!gCursorShmPtr) {
    IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) |
            static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        kCursorShmBytes, 0ULL);
    if (buf && buf->prepare() == kIOReturnSuccess) {
      IOByteCount segLen = 0;
      IOPhysicalAddress gpa = buf->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
      uint8_t *ptr = static_cast<uint8_t *>(buf->getBytesNoCopy());
      if (gpa && segLen >= kCursorShmBytes && ptr) {
        memset(ptr, 0, kCursorShmBytes);
        for (uint32_t u = 0; u < kMaxDisplays; u++) {
          auto *hdr = reinterpret_cast<XnuCursorUnitHdr *>(ptr + u * sizeof(XnuCursorUnitHdr));
          hdr->magic = kCursorShmMagic;
          hdr->version = kCursorShmVersion;
        }
        gCursorShmBuf = buf;
        __atomic_store_n(&gCursorShmPtr, ptr, __ATOMIC_RELEASE);
      } else {
        buf->complete();
        buf->release();
      }
    } else if (buf) {
      buf->release();
    }
  }
  if (gCursorShmPtr && !gCursorShmRegistered) {
    IOByteCount segLen = 0;
    IOPhysicalAddress gpa = gCursorShmBuf->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    if (gpa && segLen >= kCursorShmBytes &&
        linux64_shm_register(LINUX64_SHM_CURSOR, gpa, kCursorShmBytes,
                             kCursorShmMagic, kMaxDisplays) == 0) {
      __atomic_store_n(&gCursorShmRegistered, true, __ATOMIC_RELEASE);
    }
  }
  bool ok = (gCursorShmPtr != nullptr && gCursorShmRegistered);
  IOLockUnlock(gFbLock);
  return ok;
}

IOReturn XnuIntelFramebuffer::enableController()
{
  if (fVram)
    return kIOReturnSuccess;

  struct linux64_bus_display hostDisp;
  memset(&hostDisp, 0, sizeof(hostDisp));
  bool haveHostDisp = (linux64_bus_display_get(fUnit, &hostDisp) == 0 && hostDisp.generation != 0);

  if (fUnit > 0) {
    fPowerState = 1;
    fDirectScanout = haveHostDisp && ((hostDisp.flags & LINUX64_DISPLAY_FLAG_DMABUF) != 0);
    fBuiltin = haveHostDisp && ((hostDisp.flags & LINUX64_DISPLAY_FLAG_BUILTIN) != 0);
    fHostDispGen = haveHostDisp ? hostDisp.generation : 0;
    if (haveHostDisp && hostDisp.connected && hostDisp.width >= 640 && hostDisp.height >= 480) {
      fNativeWidth = hostDisp.width;
      fNativeHeight = hostDisp.height;
      fWidth = hostDisp.width;
      fHeight = hostDisp.height;
      fRowBytes = fWidth * 4U;
      fRefreshHz = (hostDisp.refresh_hz >= 24 && hostDisp.refresh_hz <= 240)
                       ? hostDisp.refresh_hz : kDefaultRefreshHz;
      fVblPeriodUs = (1000000U + fRefreshHz / 2U) / fRefreshHz;
      fHiDpi = (hostDisp.flags & LINUX64_DISPLAY_FLAG_HIDPI) != 0;
      fPhysMmW = hostDisp.mm_width >= 100 ? hostDisp.mm_width : (fNativeWidth * 254U) / (fHiDpi ? 2200U : 960U);
      fPhysMmH = hostDisp.mm_height >= 100 ? hostDisp.mm_height : (fNativeHeight * 254U) / (fHiDpi ? 2200U : 960U);
      if (!ensureSecondaryVram(static_cast<IOByteCount>(fRowBytes) * fHeight, true))
        return kIOReturnNoMemory;
      fConnected = true;
    } else {
      fNativeWidth = 1920;
      fNativeHeight = 1080;
      fWidth = 1920;
      fHeight = 1080;
      fRowBytes = fWidth * 4U;
      fRefreshHz = kDefaultRefreshHz;
      fVblPeriodUs = 16667;
      fHiDpi = false;
      fPhysMmW = 508;
      fPhysMmH = 286;
      if (!ensureSecondaryVram(4096ULL, false))
        return kIOReturnNoMemory;
      fConnected = false;
    }
    rebuildEdidAndModes();
    (void)ensureCursorShm();
    if (fConnected) {
      notifyHostFramebuffer(fUnit, fWidth, fHeight, fRowBytes);
      IOLog("XnuFramebuffer[%u]: secondary display ready (%ux%u@%uHz, dmabuf=%d)\n",
            static_cast<unsigned>(fUnit), static_cast<unsigned>(fWidth),
            static_cast<unsigned>(fHeight), static_cast<unsigned>(fRefreshHz),
            fDirectScanout ? 1 : 0);
    }
    return kIOReturnSuccess;
  }

  PE_Video v = {};
  IOPlatformExpert *pe = getPlatform();
  if (!pe || pe->getConsoleInfo(&v) != kIOReturnSuccess ||
      !v.v_baseAddr || !v.v_width || !v.v_height || !v.v_rowBytes)
    return kIOReturnUnsupported;

  fPhysAddr = static_cast<IOPhysicalAddress>(v.v_baseAddr);
  fNativeWidth = static_cast<UInt32>(v.v_width);
  fNativeHeight = static_cast<UInt32>(v.v_height);
  fWidth = fNativeWidth;
  fHeight = fNativeHeight;
  fRowBytes = static_cast<UInt32>(v.v_rowBytes);
  fVramSize = ((static_cast<IOByteCount>(fRowBytes) * fHeight) + 4095ULL) & ~4095ULL;
  fPowerState = 1;
  fConnected = true;
  fDirectScanout = haveHostDisp && ((hostDisp.flags & LINUX64_DISPLAY_FLAG_DMABUF) != 0);
  fBuiltin = haveHostDisp ? ((hostDisp.flags & LINUX64_DISPLAY_FLAG_BUILTIN) != 0) : true;
  fHostDispGen = haveHostDisp ? hostDisp.generation : 0;
  if (fDirectScanout) {
    gDisplayDirectMask |= 1U;
    syncDisplayNubDirectProp();
  }

  uint32_t hzArg = 0;
  if (PE_parse_boot_argn("xnu_fb_hz", &hzArg, sizeof(hzArg)) && hzArg >= 24 && hzArg <= 240)
    fRefreshHz = hzArg;
  else if (haveHostDisp && hostDisp.refresh_hz >= 24 && hostDisp.refresh_hz <= 240)
    fRefreshHz = hostDisp.refresh_hz;
  else
    fRefreshHz = kDefaultRefreshHz;
  fVblPeriodUs = (1000000U + fRefreshHz / 2U) / fRefreshHz;

  uint32_t hidpiArg = 0;
  bool hasHidpiArg = PE_parse_boot_argn("xnu_hidpi", &hidpiArg, sizeof(hidpiArg));
  fHiDpi = hasHidpiArg ? (hidpiArg != 0) : (fNativeWidth >= 2560);

  uint32_t mmW = 0, mmH = 0;
  PE_parse_boot_argn("xnu_fb_mm_w", &mmW, sizeof(mmW));
  PE_parse_boot_argn("xnu_fb_mm_h", &mmH, sizeof(mmH));
  if (fHiDpi) {
    bool realHighPpi = (mmW >= 100 && mmH >= 100 &&
                        (static_cast<uint64_t>(fNativeWidth) * 254ULL) / (static_cast<uint64_t>(mmW) * 10ULL) >= 150ULL);
    if (realHighPpi) {
      fPhysMmW = mmW;
      fPhysMmH = mmH;
    } else {
      fPhysMmW = (fNativeWidth * 254U) / 2200U;
      fPhysMmH = (fNativeHeight * 254U) / 2200U;
    }
  } else if (mmW >= 100 && mmH >= 100) {
    fPhysMmW = mmW;
    fPhysMmH = mmH;
  } else {
    fPhysMmW = (fNativeWidth * 254U) / 960U;
    fPhysMmH = (fNativeHeight * 254U) / 960U;
  }
  if (fPhysMmW < 100) fPhysMmW = 100;
  if (fPhysMmH < 100) fPhysMmH = 100;

  fVram = IODeviceMemory::withRange(fPhysAddr, fVramSize);
  if (!fVram)
    return kIOReturnNoMemory;

  rebuildEdidAndModes();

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

  // Attach native backlight parameter handler when host exposes /sys/class/backlight/*
  HostBacklightInfo blCheck;
  if (queryHostBacklight(&blCheck)) {
    setProperty("IODisplayHasBacklight", kOSBooleanTrue);
    if (XnuBacklightHandler *bl = OSTypeAlloc(XnuBacklightHandler)) {
      if (bl->init(nullptr) && bl->attach(this)) {
        if (!bl->start(this))
          bl->detach(this);
      }
      bl->release();
    }
  }

  (void)ensureCursorShm();
  notifyHostFramebuffer(0, fWidth, fHeight, fRowBytes);
  IOLog("XnuFramebuffer[0]: %ux%u@%uHz (hidpi=%d, dmabuf=%d, mm=%ux%u, modes=%u, %u bpr, %llu bytes) at GPA 0x%llx\n",
        static_cast<unsigned>(fWidth), static_cast<unsigned>(fHeight),
        static_cast<unsigned>(fRefreshHz), fHiDpi ? 1 : 0, fDirectScanout ? 1 : 0,
        static_cast<unsigned>(fPhysMmW), static_cast<unsigned>(fPhysMmH),
        static_cast<unsigned>(fModeCount),
        static_cast<unsigned>(fRowBytes),
        static_cast<unsigned long long>(fVramSize),
        static_cast<unsigned long long>(fPhysAddr));
  return kIOReturnSuccess;
}

void XnuIntelFramebuffer::stop(IOService *provider)
{
  if (gFbLock) {
    IOLockLock(gFbLock);
    releaseSurfaceMaps();
    if (fUnit < kMaxDisplays && gXnuFramebuffers[fUnit] == this)
      gXnuFramebuffers[fUnit] = nullptr;
    IOLockUnlock(gFbLock);
  } else {
    releaseSurfaceMaps();
  }
  teardownVblTimer();
  fVblIntr.enabled = false;
  fVblIntr.proc = nullptr;
  if (fUnit > 0)
    releaseSecondaryVram();
  if (fCursorConvBuf) {
    IOFreeData(fCursorConvBuf, kCursorPlaneBytes);
    fCursorConvBuf = nullptr;
  }
  super::stop(provider);
}

void XnuIntelFramebuffer::free()
{
  releaseSurfaceMaps();
  teardownVblTimer();
  if (fCursorConvBuf) {
    IOFreeData(fCursorConvBuf, kCursorPlaneBytes);
    fCursorConvBuf = nullptr;
  }
  if (fUnit > 0) {
    releaseSecondaryVram();
  } else {
    fVramPtr = nullptr;
    if (fVramMap) {
      fVramMap->release();
      fVramMap = nullptr;
    }
    if (fVram) {
      fVram->release();
      fVram = nullptr;
    }
  }
  super::free();
}

bool XnuIntelFramebuffer::isConsoleDevice()
{
  return fUnit == 0;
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
  return fModeCount ? fModeCount : 1;
}

IOReturn XnuIntelFramebuffer::getDisplayModes(IODisplayModeID *allDisplayModes)
{
  if (!allDisplayModes)
    return kIOReturnBadArgument;
  if (!fModeCount) {
    allDisplayModes[0] = kXnuModeID;
    return kIOReturnSuccess;
  }
  for (UInt32 i = 0; i < fModeCount; i++)
    allDisplayModes[i] = fModes[i].id;
  return kIOReturnSuccess;
}

IOReturn XnuIntelFramebuffer::getInformationForDisplayMode(IODisplayModeID displayMode,
                                                      IODisplayModeInformation *info)
{
  const XnuDisplayMode *m = findMode(displayMode);
  if (!m || !info)
    return kIOReturnBadArgument;
  memset(info, 0, sizeof(*info));
  info->nominalWidth = m->width;
  info->nominalHeight = m->height;
  info->refreshRate = m->refreshHz << 16;
  info->maxDepthIndex = 0;
  info->flags = m->flags;
  info->imageWidth = static_cast<UInt16>(fPhysMmW);
  info->imageHeight = static_cast<UInt16>(fPhysMmH);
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
  const XnuDisplayMode *m = findMode(displayMode);
  if (!m || depth != 0 || aperture != kIOFBSystemAperture || !pixelInfo)
    return kIOReturnBadArgument;
  memset(pixelInfo, 0, sizeof(*pixelInfo));
  pixelInfo->bytesPerRow = m->width * 4U;
  pixelInfo->bytesPerPlane = 0;
  pixelInfo->bitsPerPixel = 32;
  pixelInfo->pixelType = kIORGBDirectPixels;
  pixelInfo->componentCount = 3;
  pixelInfo->bitsPerComponent = 8;
  pixelInfo->componentMasks[0] = 0x00ff0000U;  // R
  pixelInfo->componentMasks[1] = 0x0000ff00U;  // G
  pixelInfo->componentMasks[2] = 0x000000ffU;  // B
  strlcpy(pixelInfo->pixelFormat, IO32BitDirectPixels, sizeof(pixelInfo->pixelFormat));
  pixelInfo->activeWidth = m->width;
  pixelInfo->activeHeight = m->height;
  return kIOReturnSuccess;
}

IOReturn XnuIntelFramebuffer::getCurrentDisplayMode(IODisplayModeID *displayMode,
                                               IOIndex *depth)
{
  if (displayMode) *displayMode = fCurrentMode;
  if (depth) *depth = 0;
  return kIOReturnSuccess;
}

IOReturn XnuIntelFramebuffer::setDisplayMode(IODisplayModeID displayMode, IOIndex depth)
{
  const XnuDisplayMode *m = findMode(displayMode);
  if (!m || depth != 0)
    return kIOReturnBadArgument;
  bool changed = (fCurrentMode != m->id || fWidth != m->width || fHeight != m->height);
  if (gFbLock)
    IOLockLock(gFbLock);
  if (changed)
    releaseSurfaceMaps();
  fCurrentMode = m->id;
  fWidth = m->width;
  fHeight = m->height;
  fRowBytes = m->width * 4U;
  if (gFbLock)
    IOLockUnlock(gFbLock);
  if (changed) {
    setProperty("IOFBWidth", static_cast<uint64_t>(fWidth), 32);
    setProperty("IOFBHeight", static_cast<uint64_t>(fHeight), 32);
    if (fConnected)
      notifyHostFramebuffer(fUnit, fWidth, fHeight, fRowBytes);
    IOLog("XnuFramebuffer[%u]: setDisplayMode(%d) -> %ux%u@%uHz\n",
          static_cast<unsigned>(fUnit), static_cast<int>(m->id),
          static_cast<unsigned>(fWidth), static_cast<unsigned>(fHeight),
          static_cast<unsigned>(m->refreshHz));
  }
  return kIOReturnSuccess;
}

IOReturn XnuIntelFramebuffer::getStartupDisplayMode(IODisplayModeID *displayMode,
                                               IOIndex *depth)
{
  if (displayMode) *displayMode = kXnuModeID;
  if (depth) *depth = 0;
  return kIOReturnSuccess;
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
  const XnuDisplayMode *m = findMode(displayMode);
  if (!m || !info)
    return kIOReturnBadArgument;
  memset(info, 0, sizeof(*info));
  info->appleTimingID = kIOTimingIDInvalid;
  info->flags = kIODetailedTimingValid;
  auto &dt = info->detailedInfo.v2;
  dt.horizontalActive = m->width;
  dt.horizontalBlanking = 160;
  dt.horizontalSyncOffset = 48;
  dt.horizontalSyncPulseWidth = 32;
  dt.verticalActive = m->height;
  dt.verticalBlanking = 30;
  dt.verticalSyncOffset = 3;
  dt.verticalSyncPulseWidth = 6;
  dt.pixelClock = static_cast<UInt64>(m->width + 160) * (m->height + 30) * m->refreshHz;
  dt.minPixelClock = dt.pixelClock;
  dt.maxPixelClock = dt.pixelClock;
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
    *value = ensureCursorShm() ? 1 : 0;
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
    if (value) *value = fConnected ? 1 : 0;
    return kIOReturnSuccess;
  case kConnectionFlags:
    if (value) *value = (fConnected && fBuiltin) ? kIOConnectionBuiltIn : 0;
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
  const XnuDisplayMode *m = findMode(displayMode);
  if (connectIndex != 0 || !m || !flags)
    return kIOReturnBadArgument;
  *flags = m->flags;
  return kIOReturnSuccess;
}

bool XnuIntelFramebuffer::hasDDCConnect(IOIndex connectIndex)
{
  return connectIndex == 0 && fConnected;
}

IOReturn XnuIntelFramebuffer::getDDCBlock(IOIndex connectIndex, UInt32 blockNumber,
                                     IOSelect blockType, IOOptionBits,
                                     UInt8 *data, IOByteCount *length)
{
  if (!fConnected)
    return kIOReturnNotReady;
  if (connectIndex != 0 || blockType != kIODDCBlockTypeEDID ||
      !data || !length || *length < 128)
    return kIOReturnBadArgument;
  if (blockNumber == 1) {
    memcpy(data, fEdid, 128);
    *length = 128;
    return kIOReturnSuccess;
  }
  if (blockNumber == 2 && fHasEdidExt) {
    memcpy(data, fEdidExt, 128);
    *length = 128;
    return kIOReturnSuccess;
  }
  return kIOReturnBadArgument;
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
    scheduleNextVbl(true);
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
    fNextVblAbs = 0;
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
    if (fVblIntr.enabled) {
      scheduleNextVbl(true);
    } else {
      fNextVblAbs = 0;
      if (fVblTimer)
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

IOReturn XnuIntelFramebuffer::setCursorImage(void *cursorImage)
{
  // IOFramebuffer::_setCursorImage(frame) passes (void *)(uintptr_t)frame (nullptr for frame 0).
  if (fUnit >= kMaxDisplays || !ensureCursorShm())
    return kIOReturnUnsupported;
  if (!fCursorConvBuf) {
    fCursorConvBuf = static_cast<uint8_t *>(IOMallocData(kCursorPlaneBytes));
    if (!fCursorConvBuf)
      return kIOReturnNoMemory;
  }
  memset(fCursorConvBuf, 0, kCursorPlaneBytes);

  IOHardwareCursorDescriptor desc;
  memset(&desc, 0, sizeof(desc));
  desc.majorVersion = kHardwareCursorDescriptorMajorVersion;
  desc.minorVersion = kHardwareCursorDescriptorMinorVersion;
  desc.width = kCursorMaxDim;
  desc.height = kCursorMaxDim;
  desc.bitDepth = kIO32ARGBPixelFormat;
  desc.supportedSpecialEncodings = kInvertingEncodedPixel;
  desc.specialEncodings[kInvertingEncoding] = 0xff000000U;

  IOHardwareCursorInfo info;
  memset(&info, 0, sizeof(info));
  info.majorVersion = kHardwareCursorInfoMajorVersion;
  info.minorVersion = kHardwareCursorInfoMinorVersion;
  info.hardwareCursorData = fCursorConvBuf;

  if (!convertCursorImage(cursorImage, &desc, &info))
    return kIOReturnUnsupported;

  uint32_t cw = info.cursorWidth <= kCursorMaxDim ? info.cursorWidth : kCursorMaxDim;
  uint32_t ch = info.cursorHeight <= kCursorMaxDim ? info.cursorHeight : kCursorMaxDim;

  uint8_t *base = __atomic_load_n(&gCursorShmPtr, __ATOMIC_ACQUIRE);
  if (!base)
    return kIOReturnNotReady;
  auto *hdr = reinterpret_cast<XnuCursorUnitHdr *>(base + fUnit * sizeof(XnuCursorUnitHdr));
  auto *dst = reinterpret_cast<uint32_t *>(base + kCursorHdrPageSize + fUnit * kCursorPlaneBytes);
  const auto *src = reinterpret_cast<const uint32_t *>(fCursorConvBuf);

  uint32_t seq = __atomic_load_n(&hdr->img_seq, __ATOMIC_RELAXED);
  if (seq & 1U)
    seq++;
  __atomic_store_n(&hdr->img_seq, seq + 1U, __ATOMIC_RELEASE);

  // convertCursorImage emits unpremultiplied 0xAARRGGBB; DRM AR24 cursor scanout expects premultiplied alpha.
  memset(dst, 0, kCursorPlaneBytes);
  for (uint32_t y = 0; y < ch; y++) {
    const uint32_t *srow = src + static_cast<size_t>(y) * info.cursorWidth;
    uint32_t *drow = dst + static_cast<size_t>(y) * kCursorMaxDim;
    for (uint32_t x = 0; x < cw; x++) {
      uint32_t p = srow[x];
      uint32_t a = p >> 24;
      if (a == 0U) {
        drow[x] = 0U;
      } else if (a == 255U) {
        drow[x] = p;
      } else {
        uint32_t r = (((p >> 16) & 0xffU) * a + 127U) / 255U;
        uint32_t g = (((p >> 8) & 0xffU) * a + 127U) / 255U;
        uint32_t b = ((p & 0xffU) * a + 127U) / 255U;
        drow[x] = (a << 24) | (r << 16) | (g << 8) | b;
      }
    }
  }

  hdr->width = cw;
  hdr->height = ch;
  hdr->hot_x = info.cursorHotSpotX;
  hdr->hot_y = info.cursorHotSpotY;
  hdr->fb_width = fWidth;
  hdr->fb_height = fHeight;
  __atomic_store_n(&hdr->img_seq, seq + 2U, __ATOMIC_RELEASE);
  linux64_shm_notify(LINUX64_SHM_CURSOR, fUnit, 1ULL);
  return kIOReturnSuccess;
}

IOReturn XnuIntelFramebuffer::setCursorState(SInt32 x, SInt32 y, bool visible)
{
  if (fUnit >= kMaxDisplays)
    return kIOReturnBadArgument;
  uint8_t *base = __atomic_load_n(&gCursorShmPtr, __ATOMIC_ACQUIRE);
  if (!base)
    return kIOReturnNotReady;
  auto *hdr = reinterpret_cast<XnuCursorUnitHdr *>(base + fUnit * sizeof(XnuCursorUnitHdr));
  hdr->x = x;
  hdr->y = y;
  hdr->visible = visible ? 1U : 0U;
  hdr->fb_width = fWidth;
  hdr->fb_height = fHeight;
  __atomic_add_fetch(&hdr->pos_seq, 1U, __ATOMIC_RELEASE);
  linux64_shm_notify(LINUX64_SHM_CURSOR, fUnit, 0ULL);
  return kIOReturnSuccess;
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

  XnuDisplayPipeNub *fPipeNubs[kMaxDisplays] = {};
  bool fRegisteredEvent = false;

  void refreshDisplays();
  static void onDisplayEvent(unsigned int events, void *arg);

public:
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  void free() override;
  IOReturn vendor_doDeviceAttribute(uint32_t attribute,
                                    unsigned long *inData, size_t inSize,
                                    unsigned long *outData, size_t *outSize,
                                    AGDCClientState_t *clientState) override;
};

OSDefineMetaClassAndStructors(XnuAGDC, AppleGraphicsDeviceControl)

void XnuAGDC::refreshDisplays()
{
  for (uint32_t u = 0; u < kMaxDisplays; u++) {
    struct linux64_bus_display d;
    memset(&d, 0, sizeof(d));
    if (linux64_bus_display_get(u, &d) != 0)
      continue;
    XnuIntelFramebuffer *fb = nullptr;
    if (gFbLock) {
      IOLockLock(gFbLock);
      fb = gXnuFramebuffers[u];
      if (fb)
        fb->retain();
      IOLockUnlock(gFbLock);
    }
    if (fb) {
      fb->applyHostDisplay(d);
      fb->release();
    }
  }
}

void XnuAGDC::onDisplayEvent(unsigned int /*events*/, void *arg)
{
  if (XnuAGDC *self = static_cast<XnuAGDC *>(arg))
    self->refreshDisplays();
}

bool XnuAGDC::start(IOService *provider)
{
  if (!AppleGraphicsDeviceControl::start(provider))
    return false;
  registerService();

  for (uint32_t u = 0; u < kMaxDisplays; u++) {
    XnuDisplayPipeNub *nub = OSTypeAlloc(XnuDisplayPipeNub);
    if (!nub)
      continue;
    if (nub->init()) {
      char name[16];
      snprintf(name, sizeof(name), "display%u", static_cast<unsigned>(u));
      nub->setName(name);
      nub->setLocation(name + 7);
      nub->setProperty("XnuDisplayUnit", static_cast<uint64_t>(u), 32);
      if (nub->attach(this)) {
        if (nub->start(this)) {
          nub->registerService();
          fPipeNubs[u] = nub;
          continue;
        }
        nub->detach(this);
      }
    }
    nub->release();
  }

  if (linux64_event_register(LINUX64_EVENT_BIT_DISPLAY, &XnuAGDC::onDisplayEvent, this) == 0)
    fRegisteredEvent = true;

  IOLog("XnuFramebuffer: XnuAGDC (AppleGraphicsDeviceControl) ready (%u display pipes)\n",
        static_cast<unsigned>(kMaxDisplays));
  return true;
}

void XnuAGDC::stop(IOService *provider)
{
  if (fRegisteredEvent) {
    linux64_event_unregister(LINUX64_EVENT_BIT_DISPLAY);
    fRegisteredEvent = false;
  }
  for (uint32_t u = 0; u < kMaxDisplays; u++) {
    if (fPipeNubs[u]) {
      fPipeNubs[u]->terminate();
      fPipeNubs[u]->release();
      fPipeNubs[u] = nullptr;
    }
  }
  AppleGraphicsDeviceControl::stop(provider);
}

void XnuAGDC::free()
{
  if (fRegisteredEvent) {
    linux64_event_unregister(LINUX64_EVENT_BIT_DISPLAY);
    fRegisteredEvent = false;
  }
  for (uint32_t u = 0; u < kMaxDisplays; u++) {
    if (fPipeNubs[u]) {
      fPipeNubs[u]->release();
      fPipeNubs[u] = nullptr;
    }
  }
  AppleGraphicsDeviceControl::free();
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
    uint16_t agdcVendor = 0x1002;
    if (OSData *vd = OSDynamicCast(OSData, getProperty("vendor-id"))) {
      uint32_t v = 0;
      if (vd->getLength() >= sizeof(v)) {
        memcpy(&v, vd->getBytesNoCopy(), sizeof(v));
        if (v != 0 && v != 0x106bU)
          agdcVendor = static_cast<uint16_t>(v & 0xffffU);
      }
    }
    *reinterpret_cast<uint16_t *>(out + 0x24) = agdcVendor;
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
    IORegistryEntry *fbEntries[kMaxDisplays] = {};
    uint32_t fbCount = 0;
    if (gFbLock) {
      IOLockLock(gFbLock);
      for (uint32_t i = 0; i < kMaxDisplays; i++) {
        if (gXnuFramebuffers[i])
          fbEntries[fbCount++] = gXnuFramebuffers[i];
      }
      IOLockUnlock(gFbLock);
    }
    *reinterpret_cast<uint32_t *>(out + 0x30) = fbCount;
    for (uint32_t i = 0; i < fbCount; i++) {
      memcpy(out + 0x3c + i * sizeof(IORegistryEntry *),
             &fbEntries[i], sizeof(IORegistryEntry *));
    }
    *outSize = 0xdc;
    return kIOReturnSuccess;
  }
  case 0x921: {  // kAGDCLogicalDeviceCapabilities (in 0xb0, out up to 0x3fc)
    if (!out || outSz < 0xb0)
      return kIOReturnBadArgument;
    uint32_t reqIdx = 0;
    if (inData && inSize >= 4)
      reqIdx = *reinterpret_cast<const uint32_t *>(inData);
    uint32_t w = 1280, h = 800, hz = kDefaultRefreshHz;
    if (gFbLock) {
      IOLockLock(gFbLock);
      XnuIntelFramebuffer *fb = (reqIdx < kMaxDisplays && gXnuFramebuffers[reqIdx])
                                    ? gXnuFramebuffers[reqIdx]
                                    : gXnuFramebuffers[0];
      if (fb) {
        w = fb->width();
        h = fb->height();
        hz = fb->refreshHz();
      }
      IOLockUnlock(gFbLock);
    }
    memset(out, 0, outSz);
    if (inData && inSize >= 4)
      *reinterpret_cast<uint32_t *>(out + 0x00) = reqIdx;
    *reinterpret_cast<uint32_t *>(out + 0x08) = 0;  // no external link caps query needed
    *reinterpret_cast<uint64_t *>(out + 0x2c) =
        static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * static_cast<uint64_t>(hz);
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
    if (pipeIdx >= kMaxDisplays)
      return kIOReturnBadArgument;
    if (queryType != 0x01 && queryType != 0x02 && queryType != 0x04 &&
        queryType != 0x10 && queryType != 0x8000)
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
    } else if (queryType == 0x8000) {
      // Hardware cursor capability on this display pipe (256x256 ARGB8888).
      // Bit 7 (0x80) signals CursorBlendIsPostSpatialScaler, which defers show_cursor.
      putU32(elem0 + 0x00, 0x05U);
      putU32(elem0 + 0x14, kCursorMaxDim);
      putU32(elem0 + 0x18, kCursorMaxDim);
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
  IOTimerEventSource *fTxWatchdog = nullptr;
  IOLock *fLock = nullptr;
  IOSurfaceRoot *fSurfaceRoot = nullptr;
  uint32_t fPipeIndex = 0;
  bool fPipeBound = false;
  uint32_t fNextTxID = 0;
  uint64_t fClientFrames = 0;
  uint64_t fLastVblNs = 0;
  uint64_t fLastHostVblankNs = 0;

  bool fHasVblNotify = false;
  io_user_reference_t fVblAsyncRef[kOSAsyncRef64Count] = {};
  uint64_t fVblRefcon0 = 0;
  uint64_t fVblRefcon1 = 0;

  bool fHasTxNotify = false;
  io_user_reference_t fTxAsyncRef[kOSAsyncRef64Count] = {};

  bool fHasPendingTx = false;
  uint64_t fPendingTxToken = 0;
  uint32_t fPendingTxID = 0;

  static void vblTimerFired(OSObject *owner, IOTimerEventSource *sender);
  static void txWatchdogFired(OSObject *owner, IOTimerEventSource *sender);
  void handleVblTimer();
  void completePendingTx();
  void sendTxComplete(uint64_t cbToken, uint32_t txID);
  uint32_t currentVblPeriodUs() const;
  void registerForPipe(uint32_t pipeIdx);
  void unregisterFromPipes();
  IOSurfaceRoot *getSurfaceRoot();

public:
  uint32_t pipeIndex() const { return fPipeIndex; }
  bool pipeBound() const { return fPipeBound; }
  bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override;
  bool start(IOService *provider) override;
  IOReturn clientClose() override;
  void free() override;
  void onHostFlipDone();
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                          IOExternalMethodDispatch *dispatch, OSObject *target,
                          void *reference) override;
};

OSDefineMetaClassAndStructors(IOAccelDisplayPipeUserClient2, IOUserClient)

static void notifyPipeFlipDone(uint32_t unit)
{
  if (unit >= kMaxDisplays || !gFbLock)
    return;
  IOAccelDisplayPipeUserClient2 *targets[kMaxPipeClients] = {};
  uint32_t n = 0;
  IOLockLock(gFbLock);
  for (uint32_t i = 0; i < kMaxPipeClients; i++) {
    IOAccelDisplayPipeUserClient2 *c = gPipeClients[i];
    if (c && c->pipeBound() && c->pipeIndex() == unit) {
      c->retain();
      targets[n++] = c;
    }
  }
  IOLockUnlock(gFbLock);
  for (uint32_t i = 0; i < n; i++) {
    targets[i]->onHostFlipDone();
    targets[i]->release();
  }
}

void IOAccelDisplayPipeUserClient2::registerForPipe(uint32_t pipeIdx)
{
  if (!gFbLock || pipeIdx >= kMaxDisplays)
    return;
  IOLockLock(gFbLock);
  fPipeIndex = pipeIdx;
  fPipeBound = true;
  bool present = false;
  int32_t freeSlot = -1;
  for (uint32_t i = 0; i < kMaxPipeClients; i++) {
    if (gPipeClients[i] == this) {
      present = true;
      break;
    }
    if (!gPipeClients[i] && freeSlot < 0)
      freeSlot = static_cast<int32_t>(i);
  }
  if (!present && freeSlot >= 0)
    gPipeClients[freeSlot] = this;
  IOLockUnlock(gFbLock);
}

void IOAccelDisplayPipeUserClient2::unregisterFromPipes()
{
  if (!gFbLock)
    return;
  IOLockLock(gFbLock);
  fPipeBound = false;
  for (uint32_t i = 0; i < kMaxPipeClients; i++) {
    if (gPipeClients[i] == this)
      gPipeClients[i] = nullptr;
  }
  IOLockUnlock(gFbLock);
}

uint32_t IOAccelDisplayPipeUserClient2::currentVblPeriodUs() const
{
  uint32_t periodUs = 16667;
  if (gFbLock) {
    IOLockLock(gFbLock);
    if (fPipeIndex < kMaxDisplays && gXnuFramebuffers[fPipeIndex])
      periodUs = gXnuFramebuffers[fPipeIndex]->vblPeriodUs();
    IOLockUnlock(gFbLock);
  }
  return periodUs ? periodUs : 16667;
}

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
    fTxWatchdog = IOTimerEventSource::timerEventSource(this, txWatchdogFired);
    if (fTxWatchdog)
      fWorkLoop->addEventSource(fTxWatchdog);
  }
  return true;
}

IOReturn IOAccelDisplayPipeUserClient2::clientClose()
{
  unregisterFromPipes();
  if (fVblTimer)
    fVblTimer->cancelTimeout();
  if (fTxWatchdog)
    fTxWatchdog->cancelTimeout();
  if (fLock) {
    IOLockLock(fLock);
    fHasVblNotify = false;
    fHasTxNotify = false;
    fHasPendingTx = false;
    IOLockUnlock(fLock);
  }
  if (gFbLock) {
    IOLockLock(gFbLock);
    if (fPipeIndex < kMaxDisplays && gXnuFramebuffers[fPipeIndex])
      gXnuFramebuffers[fPipeIndex]->releaseSurfaceMaps();
    IOLockUnlock(gFbLock);
  }
  terminate();
  return kIOReturnSuccess;
}

void IOAccelDisplayPipeUserClient2::free()
{
  unregisterFromPipes();
  if (fTxWatchdog) {
    fTxWatchdog->cancelTimeout();
    if (fWorkLoop)
      fWorkLoop->removeEventSource(fTxWatchdog);
    fTxWatchdog->release();
    fTxWatchdog = nullptr;
  }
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

void IOAccelDisplayPipeUserClient2::txWatchdogFired(OSObject *owner, IOTimerEventSource *)
{
  if (auto *self = OSDynamicCast(IOAccelDisplayPipeUserClient2, owner))
    self->completePendingTx();
}

void IOAccelDisplayPipeUserClient2::sendTxComplete(uint64_t cbToken, uint32_t txID)
{
  if (cbToken == 0 || !fLock)
    return;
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

void IOAccelDisplayPipeUserClient2::completePendingTx()
{
  if (!fLock)
    return;
  uint64_t tok = 0;
  uint32_t txID = 0;
  bool fire = false;
  IOLockLock(fLock);
  if (fHasPendingTx) {
    tok = fPendingTxToken;
    txID = fPendingTxID;
    fHasPendingTx = false;
    fPendingTxToken = 0;
    fPendingTxID = 0;
    fire = true;
  }
  IOLockUnlock(fLock);
  if (fire) {
    if (fTxWatchdog)
      fTxWatchdog->cancelTimeout();
    sendTxComplete(tok, txID);
  }
}

void IOAccelDisplayPipeUserClient2::onHostFlipDone()
{
  uint64_t nowNs = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
  uint32_t periodUs = currentVblPeriodUs();
  uint64_t periodNs = static_cast<uint64_t>(periodUs) * 1000ULL;

  bool shouldFireVbl = false;
  if (fLock) {
    IOLockLock(fLock);
    fLastHostVblankNs = nowNs;
    if (fHasVblNotify && (fLastVblNs == 0 || nowNs >= fLastVblNs + (periodNs / 2ULL)))
      shouldFireVbl = true;
    IOLockUnlock(fLock);
  }

  completePendingTx();
  if (shouldFireVbl) {
    if (fVblTimer)
      fVblTimer->cancelTimeout();
    handleVblTimer();
  }
}

void IOAccelDisplayPipeUserClient2::handleVblTimer()
{
  io_user_reference_t ref[kOSAsyncRef64Count] = {};
  uint64_t r0 = 0, r1 = 0;
  bool fire = false;
  uint64_t nowNs = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
  if (fLock) {
    IOLockLock(fLock);
    if (fHasVblNotify) {
      memcpy(ref, fVblAsyncRef, sizeof(ref));
      r0 = fVblRefcon0;
      r1 = fVblRefcon1;
      fHasVblNotify = false;
      fLastVblNs = nowNs;
      fire = true;
    }
    IOLockUnlock(fLock);
  }
  if (!fire)
    return;
  uint32_t periodUs = currentVblPeriodUs();
  uint64_t nextNs = nowNs + static_cast<uint64_t>(periodUs) * 1000ULL;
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
    uint64_t reqPipe = args->scalarInput[0];
    if (reqPipe >= kMaxDisplays)
      return kIOReturnBadArgument;
    uint32_t pipeIdx = static_cast<uint32_t>(reqPipe);
    bool exists = false;
    if (gFbLock) {
      IOLockLock(gFbLock);
      exists = (gXnuFramebuffers[pipeIdx] != nullptr);
      IOLockUnlock(gFbLock);
    }
    if (!exists)
      return kIOReturnBadArgument;
    registerForPipe(pipeIdx);
    args->scalarOutput[0] = pipeIdx + 1U;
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
      uint64_t anchorNs = fLastHostVblankNs ? fLastHostVblankNs : fLastVblNs;
      IOLockUnlock(fLock);
      if (fVblTimer) {
        uint32_t periodUs = currentVblPeriodUs();
        uint64_t periodNs = static_cast<uint64_t>(periodUs) * 1000ULL;
        uint32_t waitUs = periodUs;
        if (anchorNs != 0 && periodNs > 0) {
          uint64_t nowNs = 0;
          absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
          if (nowNs >= anchorNs) {
            uint64_t rem = (nowNs - anchorNs) % periodNs;
            uint64_t leftNs = periodNs - rem;
            if (leftNs < 1000000ULL)
              leftNs += periodNs;
            waitUs = static_cast<uint32_t>(leftNs / 1000ULL);
          }
        }
        fVblTimer->setTimeoutUS(waitUs);
      }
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
    if (!fPipeBound)
      registerForPipe(fPipeIndex);
    const uint8_t *in = static_cast<const uint8_t *>(args->structureInput);
    uint64_t dirtyBits = *reinterpret_cast<const uint64_t *>(in + 0x00);
    uint32_t txID = *reinterpret_cast<const uint32_t *>(in + 0x10);
    uint64_t cbToken = *reinterpret_cast<const uint64_t *>(in + 0x100);

    bool armedPending = false;
    if (cbToken != 0 && (dirtyBits & 1ULL) && fTxWatchdog && fLock) {
      // Arm pending completion BEFORE waking host DRM so a fast flip/modeset cannot race ahead of it.
      completePendingTx();
      IOLockLock(fLock);
      fHasPendingTx = true;
      fPendingTxToken = cbToken;
      fPendingTxID = txID;
      IOLockUnlock(fLock);
      armedPending = true;
    }

    bool usedDirect = false;
    if (dirtyBits & 1ULL) {
      uint32_t planeType = *reinterpret_cast<const uint32_t *>(in + 0x18);
      uint32_t surfID = *reinterpret_cast<const uint32_t *>(in + 0x20);
      if (planeType == 1 && surfID != 0) {
        recordDisplaySurface(surfID);
        if (IOSurfaceRoot *root = getSurfaceRoot()) {
          if (IOSurface *surf = ioSurfaceRootLookup(root, surfID, fTask)) {
            bool directPipe = false;
            if (gFbLock) {
              IOLockLock(gFbLock);
              directPipe = (gDisplayDirectMask & (1U << fPipeIndex)) != 0;
              IOLockUnlock(gFbLock);
            }
            if (!directPipe) {
              markSurfaceFenced(surf);
              waitSurfaceFencePending(surf);
            }
            if (gFbLock) {
              IOLockLock(gFbLock);
              if (fPipeIndex < kMaxDisplays && gXnuFramebuffers[fPipeIndex])
                gXnuFramebuffers[fPipeIndex]->presentIOSurface(surf, surfID, fClientFrames == 0,
                                                               &usedDirect);
              IOLockUnlock(gFbLock);
            }
            fClientFrames++;
            reinterpret_cast<OSObject *>(surf)->release();
          }
        }
      }
    }

    if (cbToken != 0) {
      if (armedPending && usedDirect) {
        // Host DRM on_page_flip completes this at exact hardware VBlank; 35ms watchdog prevents hangs.
        bool stillPending = false;
        IOLockLock(fLock);
        stillPending = fHasPendingTx;
        IOLockUnlock(fLock);
        if (stillPending)
          fTxWatchdog->setTimeoutMS(35);
      } else if (armedPending) {
        completePendingTx();
      } else {
        sendTxComplete(cbToken, txID);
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

OSDefineMetaClassAndStructors(XnuBacklightHandler, IODisplayParameterHandler)

bool XnuBacklightHandler::start(IOService *provider)
{
  if (!IODisplayParameterHandler::start(provider))
    return false;
  HostBacklightInfo bl;
  if (!queryHostBacklight(&bl))
    return false;
  fPresent = true;
  fMax = bl.maxVal;
  fCur = bl.currentVal > fMax ? fMax : bl.currentVal;
  setProperty("IODisplayHasBacklight", kOSBooleanTrue);
  registerService();
  IOLog("XnuBacklightHandler: host backlight ready (%u / %u)\n",
        static_cast<unsigned>(fCur), static_cast<unsigned>(fMax));
  return true;
}

bool XnuBacklightHandler::setDisplay(IODisplay *display)
{
  fDisplay = display;
  if (!display || !fPresent)
    return false;
  HostBacklightInfo bl;
  if (queryHostBacklight(&bl)) {
    fMax = bl.maxVal;
    fCur = bl.currentVal > fMax ? fMax : bl.currentVal;
  }
  OSDictionary *params = OSDynamicCast(OSDictionary, display->getProperty(gIODisplayParametersKey));
  bool owned = false;
  if (!params) {
    params = OSDictionary::withCapacity(4);
    owned = true;
  }
  if (params) {
    IODisplay::addParameter(params, gIODisplayBrightnessKey, 0, static_cast<SInt32>(fMax));
    IODisplay::setParameter(params, gIODisplayBrightnessKey, static_cast<SInt32>(fCur));
    IODisplay::addParameter(params, gIODisplayLinearBrightnessKey, 0, static_cast<SInt32>(fMax));
    IODisplay::setParameter(params, gIODisplayLinearBrightnessKey, static_cast<SInt32>(fCur));
    if (owned) {
      display->setProperty(gIODisplayParametersKey, params);
      params->release();
    }
  }
  display->setProperty("IODisplayHasBacklight", kOSBooleanTrue);
  return true;
}

bool XnuBacklightHandler::doIntegerSet(OSDictionary *params, const OSSymbol *paramName, UInt32 value)
{
  if (!fPresent || !paramName)
    return false;
  if (paramName == gIODisplayBrightnessKey || paramName == gIODisplayLinearBrightnessKey) {
    uint32_t clamped = value > fMax ? fMax : value;
    setHostBacklight(clamped, fMax);
    fCur = clamped;
    if (params) {
      IODisplay::setParameter(params, gIODisplayBrightnessKey, static_cast<SInt32>(fCur));
      IODisplay::setParameter(params, gIODisplayLinearBrightnessKey, static_cast<SInt32>(fCur));
    }
    return true;
  }
  return false;
}

bool XnuBacklightHandler::doDataSet(const OSSymbol *, OSData *)
{
  return false;
}

bool XnuBacklightHandler::doUpdate(void)
{
  if (!fPresent || !fDisplay)
    return false;
  HostBacklightInfo bl;
  if (!queryHostBacklight(&bl))
    return false;
  fMax = bl.maxVal;
  fCur = bl.currentVal > fMax ? fMax : bl.currentVal;
  if (OSDictionary *params = OSDynamicCast(OSDictionary, fDisplay->getProperty(gIODisplayParametersKey))) {
    IODisplay::setParameter(params, gIODisplayBrightnessKey, static_cast<SInt32>(fCur));
    IODisplay::setParameter(params, gIODisplayLinearBrightnessKey, static_cast<SInt32>(fCur));
  }
  return true;
}

#include <mach/kmod.h>
extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
