// SPDX-License-Identifier: BSD-2-Clause-Patent
// XnuSmcNub: publishes an IOACPIPlatformDevice ("APP0001") for Apple's
// unmodified AppleSMC.kext, which selects the transport itself:
//
//   xnu_hw_smc=1  Pre-T2 Mac. Expose the physical SMC command window at I/O
//                 ports 0x300..0x31f; AppleSMC drives the motherboard chip
//                 through IOACPIPlatformDevice::ioRead8/ioWrite8 (inb/outb).
//   xnu_hw_smc=2  T2 Mac. The key interface lives in the T2 SMC MMIO window
//                 (xnu_hw_smc_mmio=<base>,<size>: data 0x0000, key 0x0078,
//                 command 0x007f, status 0x4005). Probe it with a read-only
//                 LDKN/#KEY handshake and, when the T2 firmware answers,
//                 expose it as device memory index 1 so AppleSMC enters MMIO
//                 mode. If the firmware refuses (old T2 machines on later
//                 bridgeOS refuse newer AppleSMC requests), fall back to the
//                 emulated SMC below.
//   xnu_hw_smc=3  Never touch hardware: use the emulated SMC.
//
// The emulated SMC serves the v1 PMIO byte protocol on 0x300, including
// OSK0/OSK1 for Dont_Steal_Mac_OS_X, and only exists as a fallback for T2
// machines whose SMC firmware does not serve AppleSMC. It fabricates keys;
// the two hardware modes above never do.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOInterruptController.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <linux64/linux64_abi.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" long linux64_bus_op(struct linux64_bus_req *q);
#if defined(__x86_64__)
extern "C" {
extern unsigned long linux64_hook;
}
#endif

static bool xnuSmcTagHostMmio(uint64_t base, uint64_t size, IOPhysicalAddress *out)
{
  if (!base || !size || base + size < base)
    return false;
#if defined(__x86_64__)
  if (linux64_hook) {
    if (base + size > LINUX64_X86_HOST_PA_LIMIT ||
        linux64_x86_is_guest_hpa_range(base, size))
      return false;
    *out = (IOPhysicalAddress)(base | LINUX64_X86_HOST_PA_TAG | LINUX64_X86_HOST_PA_UC);
    return true;
  }
#endif
  *out = (IOPhysicalAddress)base;
  return true;
}

union IOACPIAddress {
  UInt64 addr64;
};
typedef IOReturn (*IOACPIAddressSpaceHandler)(UInt32 operation, IOACPIAddress address,
                                              UInt64 *value, UInt32 bitWidth,
                                              UInt32 bitOffset, void *context);

// Minimal binary-compatible declaration matching com.apple.iokit.IOACPIFamily
// (inherits IOPlatformDevice; sizeof = 0xc8, 338 vtable slots).
class IOACPIPlatformDevice : public IOPlatformDevice {
  OSDeclareDefaultStructors(IOACPIPlatformDevice)

protected:
  uint8_t fAcpiReserved[0x38];

public:
  bool attachToParent(IORegistryEntry *parent, const IORegistryPlane *plane) override;
  void detachFromParent(IORegistryEntry *parent, const IORegistryPlane *plane) override;
  bool compareName(OSString *name, OSString **matched = nullptr) const override;
  bool getPathComponent(char *path, int *length, const IORegistryPlane *plane) const override;
  IOReturn getResources(void) override;
  IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;

  virtual void initACPIPowerManagement(IOService *platform);
  virtual void stopACPIPowerManagement(IOService *platform);
  virtual bool init(IOService *platform, void *node, OSDictionary *properties);
  virtual void *getDeviceHandle(void) const;
  virtual UInt32 getDeviceStatus(void) const;
  virtual UInt32 getDeviceType(void) const;
  virtual void setDeviceType(UInt32 type);
  virtual IOReturn validateObject(const OSSymbol *objectName);
  virtual IOReturn validateObject(const char *objectName);
  virtual IOReturn evaluateObject(const OSSymbol *objectName, OSObject **result = nullptr,
                                  OSObject *params[] = nullptr, IOItemCount paramCount = 0,
                                  IOOptionBits options = 0);
  virtual IOReturn evaluateObject(const char *objectName, OSObject **result = nullptr,
                                  OSObject *params[] = nullptr, IOItemCount paramCount = 0,
                                  IOOptionBits options = 0);
  virtual IOReturn evaluateInteger(const OSSymbol *objectName, UInt32 *resultInt32,
                                   OSObject *params[] = nullptr, IOItemCount paramCount = 0,
                                   IOOptionBits options = 0);
  virtual IOReturn evaluateInteger(const char *objectName, UInt32 *resultInt32,
                                   OSObject *params[] = nullptr, IOItemCount paramCount = 0,
                                   IOOptionBits options = 0);
  virtual IOReturn evaluateInteger(const OSSymbol *objectName, UInt64 *resultInt64,
                                   OSObject *params[] = nullptr, IOItemCount paramCount = 0,
                                   IOOptionBits options = 0);
  virtual IOReturn evaluateInteger(const char *objectName, UInt64 *resultInt64,
                                   OSObject *params[] = nullptr, IOItemCount paramCount = 0,
                                   IOOptionBits options = 0);
  virtual OSData *getACPITableData(const char *tableName, UInt32 tableInstance = 0) const;
  virtual IOReturn installInterruptForFixedEvent(UInt32 fixedEvent);
  virtual IOReturn installInterruptForGPE(UInt32 gpeNumber, void *gpeBlock = nullptr,
                                          IOOptionBits options = 0);
  virtual IOReturn acquireGlobalLock(UInt32 *lockToken, const mach_timespec_t *timeout = nullptr);
  virtual IOReturn releaseGlobalLock(UInt32 lockToken);
  virtual IOReturn registerAddressSpaceHandler(UInt32 spaceID, IOACPIAddressSpaceHandler handler,
                                               void *context, IOOptionBits options = 0);
  virtual IOReturn unregisterAddressSpaceHandler(UInt32 spaceID, IOACPIAddressSpaceHandler handler,
                                                 IOOptionBits options = 0);
  virtual IOReturn readAddressSpace(UInt64 *value, UInt32 spaceID, IOACPIAddress address,
                                    UInt32 bitWidth, UInt32 bitOffset, IOOptionBits options = 0);
  virtual IOReturn writeAddressSpace(UInt64 value, UInt32 spaceID, IOACPIAddress address,
                                     UInt32 bitWidth, UInt32 bitOffset, IOOptionBits options = 0);
  virtual bool hasSystemWakeCapability(void) const;
  virtual IOReturn setSystemWakeCapabilityEnable(bool enable);
  virtual bool hasACPIPowerStateSupport(UInt32 powerState) const;
  virtual IOReturn setACPIPowerManagementEnable(bool enable, UInt32 flags = 0, UInt32 extra = 0);
  virtual void ioWrite32(UInt16 offset, UInt32 value, IOMemoryMap *map = nullptr);
  virtual void ioWrite16(UInt16 offset, UInt16 value, IOMemoryMap *map = nullptr);
  virtual void ioWrite8(UInt16 offset, UInt8 value, IOMemoryMap *map = nullptr);
  virtual UInt32 ioRead32(UInt16 offset, IOMemoryMap *map = nullptr);
  virtual UInt16 ioRead16(UInt16 offset, IOMemoryMap *map = nullptr);
  virtual UInt8 ioRead8(UInt16 offset, IOMemoryMap *map = nullptr);

  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 0);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 1);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 2);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 3);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 4);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 5);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 6);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 7);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 8);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 9);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 10);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 11);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 12);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 13);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 14);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 15);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 16);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 17);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 18);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 19);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 20);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 21);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 22);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 23);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 24);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 25);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 26);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 27);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 28);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 29);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 30);
  OSMetaClassDeclareReservedUnused(IOACPIPlatformDevice, 31);
};
static_assert(sizeof(IOACPIPlatformDevice) == 0xc8, "IOACPIPlatformDevice size mismatch");

static inline uint8_t xnu_inb(uint16_t port)
{
  uint8_t val = 0xff;
  __asm__ volatile("inb %1, %0" : "=a"(val) : "Nd"(port));
  return val;
}

// The PMIO port window and the T2 MMIO key window share one layout: key data
// starts at 0x0000, and the key name/size/attributes/command block sits at
// 0x0078..0x007F (status registers at 0x4000, 0x4005). AppleSMC reads LDKN
// over MMIO to decide between the two transports; VirtualSMC emulates the same
// window, which is also what a T2 SMC exposes.
enum {
  kSmcPortBase = 0x300,
  kSmcPortSize = 0x20,
  kSmcPortOffsetData = 0x00,
  kSmcPortOffsetCommand = 0x04,
  kSmcPortOffsetStatus = 0x04,
  kSmcPortOffsetResult = 0x1e,
  kSmcPortOffsetEvent = 0x1f,

  kSmcMmioMinSize = 0x4006,
  kSmcMmioOffsetData = 0x0000,
  kSmcMmioOffsetKey = 0x0078,
  kSmcMmioOffsetDataSize = 0x007d,
  kSmcMmioOffsetKeyAttributes = 0x007e,
  kSmcMmioOffsetCommand = 0x007f,
  kSmcMmioOffsetEventStatus = 0x4000,
  kSmcMmioOffsetKeyStatus = 0x4005,
};

enum {
  kSmcCmdReadValue = 0x10,
  kSmcCmdWriteValue = 0x11,
  kSmcCmdGetKeyFromIndex = 0x12,
  kSmcCmdGetKeyInfo = 0x13,
  kSmcCmdReset = 0x14,
};

enum {
  kSmcStatusAwaitingData = 0x01,
  kSmcStatusBusy = 0x04,
  kSmcStatusGotCommand = 0x08,
  kSmcStatusKeyDone = 0x20,
  kSmcStatusReady = 0x40,
};

enum {
  kSmcResultSuccess = 0,
  kSmcResultCommCollision = 128,
  kSmcResultSpuriousData = 129,
  kSmcResultBadCommand = 130,
  kSmcResultNotFound = 132,
  kSmcResultNotReadable = 133,
  kSmcResultNotWritable = 134,
  kSmcResultSizeMismatch = 135,
  kSmcResultKeyIndexRange = 184,
};

enum {
  kSmcKeyAttrRead = 0x80,
  kSmcKeyAttrWrite = 0x40,
  kSmcKeyAttrFunction = 0x10,
};

struct XnuSmcKey {
  char name[5];
  char type[5];
  uint8_t size;
  uint8_t attr;
  uint8_t value[32];
};

// Dont_Steal_Mac_OS_X asks the SMC for this 64-byte key; OSK0 and OSK1 hold
// its halves. Only the emulated fallback serves it, never a hardware mode.
static const char kXnuSmcOsk[65] =
    "ourhardworkbythesewordsguardedpleasedontsteal(c)AppleComputerInc";

static XnuSmcKey gXnuSmcKeys[] = {
    {"#KEY", "ui32", 4, kSmcKeyAttrRead | kSmcKeyAttrFunction, {0}},
    {"OSK0", "ch8*", 32, kSmcKeyAttrRead, {0}},
    {"OSK1", "ch8*", 32, kSmcKeyAttrRead, {0}},
    {"LDKN", "ui8 ", 1, kSmcKeyAttrRead, {1}},
    {"REV ", "{rev", 6, kSmcKeyAttrRead, {0x02, 0x41, 0x0f, 0x00, 0x00, 0x01}},
    {"RPlt", "ch8*", 8, kSmcKeyAttrRead, {'j', '2', '9', '3', 't', '6', '7', 'f'}},
    {"NATJ", "ui8 ", 1, kSmcKeyAttrRead | kSmcKeyAttrWrite, {0}},
    {"NATi", "ui8 ", 1, kSmcKeyAttrRead | kSmcKeyAttrWrite, {0}},
    {"NTOK", "ui32", 4, kSmcKeyAttrRead | kSmcKeyAttrWrite, {0}},
    {"MSSD", "ui8 ", 1, kSmcKeyAttrRead | kSmcKeyAttrWrite, {1}},
    {"MSSP", "ui8 ", 1, kSmcKeyAttrRead | kSmcKeyAttrWrite, {0}},
    {"MSSW", "ui8 ", 1, kSmcKeyAttrRead | kSmcKeyAttrWrite, {0}},
    {"FS! ", "ui16", 2, kSmcKeyAttrRead | kSmcKeyAttrWrite, {0}},
    {"FNum", "ui8 ", 1, kSmcKeyAttrRead, {0}},
    {"F0Ac", "fpe2", 2, kSmcKeyAttrRead, {0x00, 0x00}},
    {"F0Mn", "fpe2", 2, kSmcKeyAttrRead, {0x0f, 0xa0}},
    {"F0Mx", "fpe2", 2, kSmcKeyAttrRead, {0x4e, 0x20}},
    {"F0ID", "{fds", 16, kSmcKeyAttrRead, {0, 0, 0, 0, 'E', 'x', 'h', 'a', 'u', 's', 't', ' ', ' ', ' ', ' ', ' '}},
    {"TC0P", "sp78", 2, kSmcKeyAttrRead, {0x28, 0x00}},
    {"TC0D", "sp78", 2, kSmcKeyAttrRead, {0x28, 0x00}},
    {"TC0E", "sp78", 2, kSmcKeyAttrRead, {0x28, 0x00}},
    {"TC0F", "sp78", 2, kSmcKeyAttrRead, {0x28, 0x00}},
    {"TCXC", "sp78", 2, kSmcKeyAttrRead, {0x28, 0x00}},
    {"TG0P", "sp78", 2, kSmcKeyAttrRead, {0x28, 0x00}},
    {"TG0D", "sp78", 2, kSmcKeyAttrRead, {0x28, 0x00}},
    {"TG0F", "sp78", 2, kSmcKeyAttrRead, {0x28, 0x00}},
    {"TB0T", "sp78", 2, kSmcKeyAttrRead, {0x1e, 0x00}},
    {"Ts0P", "sp78", 2, kSmcKeyAttrRead, {0x1e, 0x00}},
};

static inline void xnuSmcEncodeSp78(int32_t tempMc, uint8_t out[2])
{
  if (tempMc < -127000)
    tempMc = -127000;
  else if (tempMc > 127000)
    tempMc = 127000;
  int32_t fixed = (tempMc * 256) / 1000;
  out[0] = static_cast<uint8_t>((fixed >> 8) & 0xff);
  out[1] = static_cast<uint8_t>(fixed & 0xff);
}

static inline void xnuSmcEncodeFpe2(uint32_t rpm, uint8_t out[2])
{
  if (rpm > 16383U)
    rpm = 16383U;
  uint16_t raw = static_cast<uint16_t>(rpm << 2);
  out[0] = static_cast<uint8_t>(raw >> 8);
  out[1] = static_cast<uint8_t>(raw & 0xff);
}

static bool xnuSmcIsTelemetryKey(uint32_t key)
{
  switch (key) {
    case 0x464e756dU:  // 'FNum'
    case 0x46304163U:  // 'F0Ac'
    case 0x46304d6eU:  // 'F0Mn'
    case 0x46304d78U:  // 'F0Mx'
    case 0x54433050U:  // 'TC0P'
    case 0x54433044U:  // 'TC0D'
    case 0x54433045U:  // 'TC0E'
    case 0x54433046U:  // 'TC0F'
    case 0x54435843U:  // 'TCXC'
    case 0x54473050U:  // 'TG0P'
    case 0x54473044U:  // 'TG0D'
    case 0x54473046U:  // 'TG0F'
    case 0x54423054U:  // 'TB0T'
    case 0x54733050U:  // 'Ts0P'
      return true;
    default:
      return false;
  }
}

static void xnuSmcRefreshTelemetryKey(uint32_t key, uint8_t *dst, uint8_t size)
{
  struct linux64_bus_telemetry t;
  memset(&t, 0, sizeof(t));
  struct linux64_bus_req q;
  memset(&q, 0, sizeof(q));
  q.op = LINUX64_BUS_OP_TELEM_READ;
  q.buf = &t;
  q.len = sizeof(t);
  if (linux64_bus_op(&q) != 0 || t.generation == 0)
    return;

  switch (key) {
    case 0x464e756dU:  // 'FNum'
      if (size >= 1)
        dst[0] = static_cast<uint8_t>(t.fan_count > 2U ? 2U : t.fan_count);
      break;
    case 0x46304163U:  // 'F0Ac'
      if (size >= 2 && (t.valid_mask & LINUX64_TELEM_VALID_FAN0))
        xnuSmcEncodeFpe2(t.fan0_rpm, dst);
      break;
    case 0x46304d6eU:  // 'F0Mn'
      if (size >= 2 && (t.valid_mask & LINUX64_TELEM_VALID_FAN0))
        xnuSmcEncodeFpe2(t.fan0_min_rpm ? t.fan0_min_rpm : 1000U, dst);
      break;
    case 0x46304d78U:  // 'F0Mx'
      if (size >= 2 && (t.valid_mask & LINUX64_TELEM_VALID_FAN0))
        xnuSmcEncodeFpe2(t.fan0_max_rpm ? t.fan0_max_rpm : 5000U, dst);
      break;
    case 0x54433050U:  // 'TC0P'
    case 0x54433044U:  // 'TC0D'
    case 0x54433045U:  // 'TC0E'
    case 0x54433046U:  // 'TC0F'
    case 0x54435843U:  // 'TCXC'
      if (size >= 2 && (t.valid_mask & LINUX64_TELEM_VALID_CPU_TEMP))
        xnuSmcEncodeSp78(t.cpu_temp_mc, dst);
      break;
    case 0x54473050U:  // 'TG0P'
    case 0x54473044U:  // 'TG0D'
    case 0x54473046U:  // 'TG0F'
      if (size >= 2) {
        if (t.valid_mask & LINUX64_TELEM_VALID_GPU_TEMP)
          xnuSmcEncodeSp78(t.gpu_temp_mc, dst);
        else if (t.valid_mask & LINUX64_TELEM_VALID_CPU_TEMP)
          xnuSmcEncodeSp78(t.cpu_temp_mc, dst);
      }
      break;
    case 0x54423054U:  // 'TB0T'
    case 0x54733050U:  // 'Ts0P'
      if (size >= 2) {
        if (t.valid_mask & LINUX64_TELEM_VALID_AMB_TEMP)
          xnuSmcEncodeSp78(t.amb_temp_mc, dst);
        else if (t.valid_mask & LINUX64_TELEM_VALID_CPU_TEMP)
          xnuSmcEncodeSp78(t.cpu_temp_mc, dst);
      }
      break;
    default:
      break;
  }
}

static const size_t kXnuSmcKeyCount = sizeof(gXnuSmcKeys) / sizeof(gXnuSmcKeys[0]);

static void xnuSmcInitKeys(void)
{
  static bool initialised;
  if (initialised)
    return;
  initialised = true;
  uint32_t count = (uint32_t)kXnuSmcKeyCount;
  gXnuSmcKeys[0].value[0] = (uint8_t)(count >> 24);
  gXnuSmcKeys[0].value[1] = (uint8_t)(count >> 16);
  gXnuSmcKeys[0].value[2] = (uint8_t)(count >> 8);
  gXnuSmcKeys[0].value[3] = (uint8_t)count;
  memcpy(gXnuSmcKeys[1].value, kXnuSmcOsk, 32);
  memcpy(gXnuSmcKeys[2].value, kXnuSmcOsk + 32, 32);
}

static inline uint32_t xnuSmcPackKey(const uint8_t *bytes)
{
  return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) |
         ((uint32_t)bytes[2] << 8) | (uint32_t)bytes[3];
}

static inline uint8_t xnuSmcMmioRead8(volatile uint8_t *base, uint32_t offset)
{
  return *((volatile uint8_t *)((uintptr_t)base + offset));
}

static inline void xnuSmcMmioWrite8(volatile uint8_t *base, uint32_t offset, uint8_t value)
{
  *((volatile uint8_t *)((uintptr_t)base + offset)) = value;
}

static inline void xnuSmcMmioWrite32(volatile uint8_t *base, uint32_t offset, uint32_t value)
{
  *((volatile uint32_t *)((uintptr_t)base + offset)) = value;
}

// Read-only key fetch through the T2 SMC MMIO window, the same handshake
// Linux's t2smc driver uses: load the key, start the command, poll KeyDone.
static bool xnuSmcMmioReadKey(volatile uint8_t *base, const char *key,
                              uint8_t *out, uint8_t size)
{
  uint8_t name[4] = {(uint8_t)key[0], (uint8_t)key[1], (uint8_t)key[2], (uint8_t)key[3]};
  if (xnuSmcMmioRead8(base, kSmcMmioOffsetKeyStatus))
    xnuSmcMmioWrite8(base, kSmcMmioOffsetKeyStatus, 0);
  xnuSmcMmioWrite32(base, kSmcMmioOffsetKey, xnuSmcPackKey(name));
  xnuSmcMmioWrite8(base, kSmcMmioOffsetKeyAttributes, 0);
  xnuSmcMmioWrite8(base, kSmcMmioOffsetCommand, kSmcCmdReadValue);

  for (int ms = 0; ms < 1000; ms++) {
    if (xnuSmcMmioRead8(base, kSmcMmioOffsetKeyStatus) & kSmcStatusKeyDone) {
      if (xnuSmcMmioRead8(base, kSmcMmioOffsetCommand) != 0)
        return false;
      if (xnuSmcMmioRead8(base, kSmcMmioOffsetDataSize) != size)
        return false;
      for (uint8_t i = 0; i < size; i++)
        out[i] = xnuSmcMmioRead8(base, kSmcMmioOffsetData + i);
      return true;
    }
    IOSleep(1);
  }
  return false;
}

static bool xnuSmcParseHex(const char **cursor, uint64_t *out)
{
  const char *s = *cursor;
  if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
    s += 2;
  uint64_t value = 0;
  int digits = 0;
  for (;; s++, digits++) {
    int c = *s;
    int d;
    if (c >= '0' && c <= '9')
      d = c - '0';
    else if (c >= 'a' && c <= 'f')
      d = c - 'a' + 10;
    else if (c >= 'A' && c <= 'F')
      d = c - 'A' + 10;
    else
      break;
    value = (value << 4) | (uint64_t)d;
  }
  if (!digits)
    return false;
  *cursor = s;
  *out = value;
  return true;
}

// xnu_hw_smc_mmio=<base>,<size>, written by scripts/x86-boot.sh from the
// APP0001 _CRS memory32fixed entry.
static bool xnuSmcParseMmioArg(uint64_t *base, uint64_t *size)
{
  char buf[64];
  if (!PE_parse_boot_arg_str("xnu_hw_smc_mmio", buf, sizeof(buf)))
    return false;
  const char *cursor = buf;
  if (!xnuSmcParseHex(&cursor, base))
    return false;
  if (*cursor != ',' && *cursor != ':')
    return false;
  cursor++;
  return xnuSmcParseHex(&cursor, size);
}

static bool xnuSmcProbeT2(uint64_t base, uint64_t size, uint8_t *ldkn,
                          uint32_t *keyCount, const char **why)
{
  IOPhysicalAddress taggedBase = 0;
  if (!base || !size || size < kSmcMmioMinSize ||
      !xnuSmcTagHostMmio(base, size, &taggedBase)) {
    *why = "no usable MMIO window";
    return false;
  }
  IOMemoryDescriptor *desc =
      IOMemoryDescriptor::withPhysicalAddress(taggedBase, (IOByteCount)size, kIODirectionInOut);
  if (!desc) {
    *why = "MMIO descriptor allocation failed";
    return false;
  }
  IOMemoryMap *map = desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
  desc->release();
  if (!map) {
    *why = "MMIO mapping failed";
    return false;
  }
  volatile uint8_t *window = (volatile uint8_t *)map->getVirtualAddress();
  uint8_t count[4] = {};
  bool ok = false;
  if (xnuSmcMmioRead8(window, kSmcMmioOffsetKeyStatus) == 0xff) {
    *why = "SMC status reads 0xff";
  } else if (!xnuSmcMmioReadKey(window, "LDKN", ldkn, 1)) {
    *why = "LDKN read failed";
  } else if (*ldkn < 2) {
    *why = "LDKN is too old for AppleSMC MMIO";
  } else if (!xnuSmcMmioReadKey(window, "#KEY", count, 4)) {
    *why = "#KEY read failed";
  } else {
    *keyCount = xnuSmcPackKey(count);
    ok = true;
  }
  map->release();
  return ok;
}

class XnuSmcDevice : public IOACPIPlatformDevice {
  OSDeclareDefaultStructors(XnuSmcDevice)

  // Emulated SMC state (xnu_hw_smc=3, or the T2 fallback). Unused when the
  // device is backed by real hardware ports.
  bool fEmulated = false;
  uint8_t fStatus = kSmcStatusReady;
  uint8_t fResult = kSmcResultSuccess;
  uint8_t fCommand = 0;
  uint32_t fKey = 0;
  uint32_t fKeyIndex = 0;
  uint8_t fSize = 0;
  uint8_t fIn[32] = {};
  uint8_t fInLen = 0;
  uint8_t fOut[32] = {};
  uint8_t fOutLen = 0;
  uint8_t fOutIndex = 0;

  void smcResetState();
  void smcWriteCommand(uint8_t command);
  void smcWriteData(uint8_t value);
  uint8_t smcReadData();
  int smcFindKey(uint32_t key) const;
  void smcLoadValue();
  void smcLoadKeyName();
  void smcLoadKeyInfo();
  void smcStoreValue();

public:
  void setEmulated(bool emulated) { fEmulated = emulated; }
  void ioWrite8(UInt16 offset, UInt8 value, IOMemoryMap *map = nullptr) override;
  UInt8 ioRead8(UInt16 offset, IOMemoryMap *map = nullptr) override;

  bool attachToParent(IORegistryEntry *parent, const IORegistryPlane *plane) override;
  void detachFromParent(IORegistryEntry *parent, const IORegistryPlane *plane) override;
  bool compareName(OSString *name, OSString **matched = nullptr) const override;
  bool getPathComponent(char *path, int *length, const IORegistryPlane *plane) const override;
  IOReturn getResources(void) override;
  UInt32 getDeviceStatus(void) const override;
  IOReturn validateObject(const OSSymbol *objectName) override;
  IOReturn validateObject(const char *objectName) override;
  IOReturn evaluateObject(const OSSymbol *objectName, OSObject **result,
                          OSObject *params[], IOItemCount paramCount,
                          IOOptionBits options) override;
  IOReturn evaluateObject(const char *objectName, OSObject **result,
                          OSObject *params[], IOItemCount paramCount,
                          IOOptionBits options) override;
  IOReturn evaluateInteger(const OSSymbol *objectName, UInt32 *resultInt32,
                           OSObject *params[], IOItemCount paramCount,
                           IOOptionBits options) override;
  IOReturn evaluateInteger(const char *objectName, UInt32 *resultInt32,
                           OSObject *params[], IOItemCount paramCount,
                           IOOptionBits options) override;
  IOReturn evaluateInteger(const OSSymbol *objectName, UInt64 *resultInt64,
                           OSObject *params[], IOItemCount paramCount,
                           IOOptionBits options) override;
  IOReturn evaluateInteger(const char *objectName, UInt64 *resultInt64,
                           OSObject *params[], IOItemCount paramCount,
                           IOOptionBits options) override;
};

OSDefineMetaClassAndStructors(XnuSmcDevice, IOACPIPlatformDevice)

bool XnuSmcDevice::attachToParent(IORegistryEntry *parent, const IORegistryPlane *plane)
{
  return IOService::attachToParent(parent, plane);
}

void XnuSmcDevice::detachFromParent(IORegistryEntry *parent, const IORegistryPlane *plane)
{
  IOService::detachFromParent(parent, plane);
}

bool XnuSmcDevice::compareName(OSString *name, OSString **matched) const
{
  if (name && name->isEqualTo("APP0001")) {
    if (matched) {
      name->retain();
      *matched = name;
    }
    return true;
  }
  return IOService::compareName(name, matched);
}

bool XnuSmcDevice::getPathComponent(char *path, int *length, const IORegistryPlane *plane) const
{
  return IOService::getPathComponent(path, length, plane);
}

IOReturn XnuSmcDevice::getResources(void)
{
  return kIOReturnSuccess;
}

UInt32 XnuSmcDevice::getDeviceStatus(void) const
{
  return 0x0f; // ACPI STA: present | enabled | UI | functioning
}

IOReturn XnuSmcDevice::validateObject(const OSSymbol *) { return kIOReturnNotFound; }
IOReturn XnuSmcDevice::validateObject(const char *) { return kIOReturnNotFound; }
IOReturn XnuSmcDevice::evaluateObject(const OSSymbol *, OSObject **, OSObject *[], IOItemCount, IOOptionBits) { return kIOReturnUnsupported; }
IOReturn XnuSmcDevice::evaluateObject(const char *, OSObject **, OSObject *[], IOItemCount, IOOptionBits) { return kIOReturnUnsupported; }
IOReturn XnuSmcDevice::evaluateInteger(const OSSymbol *, UInt32 *, OSObject *[], IOItemCount, IOOptionBits) { return kIOReturnUnsupported; }
IOReturn XnuSmcDevice::evaluateInteger(const char *, UInt32 *, OSObject *[], IOItemCount, IOOptionBits) { return kIOReturnUnsupported; }
IOReturn XnuSmcDevice::evaluateInteger(const OSSymbol *, UInt64 *, OSObject *[], IOItemCount, IOOptionBits) { return kIOReturnUnsupported; }
IOReturn XnuSmcDevice::evaluateInteger(const char *, UInt64 *, OSObject *[], IOItemCount, IOOptionBits) { return kIOReturnUnsupported; }

// Emulated SMC: AppleSMC's v1 PMIO byte protocol. The host writes the command
// to 0x304, then the key/size payload (or the new value) to 0x300, and reads
// the status at 0x304, the result at 0x31E and the data back from 0x300.

void XnuSmcDevice::smcResetState()
{
  fStatus = kSmcStatusReady;
  fResult = kSmcResultSuccess;
  fCommand = 0;
  fKey = 0;
  fKeyIndex = 0;
  fSize = 0;
  fInLen = 0;
  fOutLen = 0;
  fOutIndex = 0;
  memset(fIn, 0, sizeof(fIn));
  memset(fOut, 0, sizeof(fOut));
}

int XnuSmcDevice::smcFindKey(uint32_t key) const
{
  for (size_t i = 0; i < kXnuSmcKeyCount; i++) {
    if (xnuSmcPackKey((const uint8_t *)gXnuSmcKeys[i].name) == key)
      return (int)i;
  }
  return -1;
}

void XnuSmcDevice::smcLoadValue()
{
  fOutIndex = 0;
  fOutLen = 0;
  memset(fOut, 0, sizeof(fOut));
  if (fSize > sizeof(fOut))
    fSize = (uint8_t)sizeof(fOut);

  int index = smcFindKey(fKey);
  if (index < 0) {
    fResult = kSmcResultNotFound;
  } else if (gXnuSmcKeys[index].size != fSize) {
    fResult = kSmcResultSizeMismatch;
  } else {
    memcpy(fOut, gXnuSmcKeys[index].value, fSize);
    if (fEmulated && xnuSmcIsTelemetryKey(fKey))
      xnuSmcRefreshTelemetryKey(fKey, fOut, fSize);
    fOutLen = fSize;
    fResult = kSmcResultSuccess;
  }
  if (fResult != kSmcResultSuccess) {
    // AppleSMC drains the size it asked for even when the read failed.
    fOutLen = fSize;
    memset(fOut, 0, sizeof(fOut));
  }
}

void XnuSmcDevice::smcLoadKeyName()
{
  fOutIndex = 0;
  memset(fOut, 0, sizeof(fOut));
  fOutLen = 4;
  if (fKeyIndex < kXnuSmcKeyCount) {
    memcpy(fOut, gXnuSmcKeys[fKeyIndex].name, 4);
    fResult = kSmcResultSuccess;
  } else {
    fResult = kSmcResultKeyIndexRange;
  }
}

void XnuSmcDevice::smcLoadKeyInfo()
{
  fOutIndex = 0;
  memset(fOut, 0, sizeof(fOut));
  fOutLen = 6;
  int index = smcFindKey(fKey);
  if (index < 0) {
    fResult = kSmcResultNotFound;
    return;
  }
  // AppleSMC v1 PMIO GetKeyInfo (0x13) wire layout: [size, type[0..3], attr].
  fOut[0] = gXnuSmcKeys[index].size;
  memcpy(fOut + 1, gXnuSmcKeys[index].type, 4);
  fOut[5] = gXnuSmcKeys[index].attr;
  fResult = kSmcResultSuccess;
}

void XnuSmcDevice::smcStoreValue()
{
  int index = smcFindKey(fKey);
  if (index < 0) {
    fResult = kSmcResultNotFound;
    return;
  }
  if (!(gXnuSmcKeys[index].attr & kSmcKeyAttrWrite)) {
    fResult = kSmcResultNotWritable;
    return;
  }
  if (fInLen != gXnuSmcKeys[index].size) {
    fResult = kSmcResultSizeMismatch;
    return;
  }
  memcpy(gXnuSmcKeys[index].value, fIn, fInLen);
  fResult = kSmcResultSuccess;
}

void XnuSmcDevice::smcWriteCommand(uint8_t command)
{
  if (fStatus == kSmcStatusKeyDone)
    fStatus = kSmcStatusReady;
  if (fStatus != kSmcStatusReady) {
    // AppleSMC recovers a wedged SMC by issuing a command; do the same.
    smcResetState();
    fResult = kSmcResultCommCollision;
    return;
  }
  smcResetState();
  switch (command) {
    case kSmcCmdReadValue:
    case kSmcCmdWriteValue:
    case kSmcCmdGetKeyFromIndex:
    case kSmcCmdGetKeyInfo:
    case kSmcCmdReset:
      fStatus = kSmcStatusReady | kSmcStatusBusy | kSmcStatusGotCommand;
      fCommand = command;
      break;
    default:
      fResult = kSmcResultBadCommand;
      break;
  }
}

void XnuSmcDevice::smcWriteData(uint8_t value)
{
  fStatus &= ~kSmcStatusGotCommand;
  if (fInLen >= sizeof(fIn)) {
    fResult = kSmcResultSpuriousData;
    return;
  }
  if (fStatus != (kSmcStatusReady | kSmcStatusBusy)) {
    fResult = kSmcResultCommCollision;
    return;
  }
  fIn[fInLen++] = value;

  switch (fCommand) {
    case kSmcCmdReadValue:
      if (fInLen == 5) {
        fKey = xnuSmcPackKey(fIn);
        fSize = fIn[4];
        smcLoadValue();
        fStatus |= kSmcStatusAwaitingData;
      }
      break;
    case kSmcCmdWriteValue:
      if (fSize == 0 && fInLen == 5) {
        fKey = xnuSmcPackKey(fIn);
        fSize = fIn[4];
        fInLen = 0;
        if (fSize == 0) {
          fStatus = kSmcStatusReady;
          fResult = kSmcResultSuccess;
        }
      } else if (fSize != 0 && fInLen == fSize) {
        smcStoreValue();
        fStatus = kSmcStatusReady;
      }
      break;
    case kSmcCmdGetKeyFromIndex:
      if (fInLen == 4) {
        fKeyIndex = xnuSmcPackKey(fIn);
        smcLoadKeyName();
        fStatus |= kSmcStatusAwaitingData;
      }
      break;
    case kSmcCmdGetKeyInfo:
      if (fInLen == 4) {
        fKey = xnuSmcPackKey(fIn);
        smcLoadKeyInfo();
        fStatus |= kSmcStatusAwaitingData;
      }
      break;
    case kSmcCmdReset:
      if (fInLen == 1) {
        fStatus = kSmcStatusReady;
        fResult = kSmcResultSuccess;
      }
      break;
    default:
      break;
  }
}

uint8_t XnuSmcDevice::smcReadData()
{
  fStatus &= ~kSmcStatusGotCommand;
  if (fOutIndex >= fOutLen) {
    fResult = kSmcResultSpuriousData;
    return 0;
  }
  uint8_t value = fOut[fOutIndex++];
  if (fStatus != (kSmcStatusReady | kSmcStatusAwaitingData | kSmcStatusBusy)) {
    fResult = kSmcResultCommCollision;
    return 0;
  }
  if (fOutIndex == fOutLen)
    fStatus = kSmcStatusReady;
  return value;
}

void XnuSmcDevice::ioWrite8(UInt16 offset, UInt8 value, IOMemoryMap *map)
{
  if (!fEmulated) {
    IOACPIPlatformDevice::ioWrite8(offset, value, map);
    return;
  }
  UInt16 relative = offset >= kSmcPortBase ? (UInt16)(offset - kSmcPortBase) : offset;
  if (relative >= kSmcPortSize)
    return;
  if (relative == kSmcPortOffsetCommand)
    smcWriteCommand(value);
  else if (relative == kSmcPortOffsetData)
    smcWriteData(value);
}

UInt8 XnuSmcDevice::ioRead8(UInt16 offset, IOMemoryMap *map)
{
  if (!fEmulated)
    return IOACPIPlatformDevice::ioRead8(offset, map);
  UInt16 relative = offset >= kSmcPortBase ? (UInt16)(offset - kSmcPortBase) : offset;
  if (relative >= kSmcPortSize)
    return 0xff;
  switch (relative) {
    case kSmcPortOffsetData:
      return smcReadData();
    case kSmcPortOffsetStatus:
      return fStatus;
    case kSmcPortOffsetResult:
      return fResult;
    case kSmcPortOffsetEvent:
      return 0;
    default:
      return 0;
  }
}

class XnuSmcInterruptController : public IOInterruptController {
  OSDeclareDefaultStructors(XnuSmcInterruptController)

public:
  IOReturn registerInterrupt(IOService *nub, int source, void *target,
                             IOInterruptHandler handler, void *refCon) override;
  IOReturn unregisterInterrupt(IOService *nub, int source) override;
  IOReturn getInterruptType(IOService *nub, int source, int *interruptType) override;
  IOReturn enableInterrupt(IOService *nub, int source) override;
  IOReturn disableInterrupt(IOService *nub, int source) override;
};

OSDefineMetaClassAndStructors(XnuSmcInterruptController, IOInterruptController)

IOReturn XnuSmcInterruptController::registerInterrupt(IOService *, int, void *,
                                                      IOInterruptHandler, void *)
{
  return kIOReturnSuccess;
}

IOReturn XnuSmcInterruptController::unregisterInterrupt(IOService *, int)
{
  return kIOReturnSuccess;
}

IOReturn XnuSmcInterruptController::getInterruptType(IOService *, int, int *interruptType)
{
  if (interruptType)
    *interruptType = kIOInterruptTypeEdge;
  return kIOReturnSuccess;
}

IOReturn XnuSmcInterruptController::enableInterrupt(IOService *, int)
{
  return kIOReturnSuccess;
}

IOReturn XnuSmcInterruptController::disableInterrupt(IOService *, int)
{
  return kIOReturnSuccess;
}

class XnuSmcNub : public IOService {
  OSDeclareDefaultStructors(XnuSmcNub)

private:
  XnuSmcInterruptController *fIntCtrl = nullptr;
  XnuSmcDevice *fSmcDev = nullptr;

public:
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
};

OSDefineMetaClassAndStructors(XnuSmcNub, IOService)

bool XnuSmcNub::start(IOService *provider)
{
  if (!IOService::start(provider))
    return false;

  uint32_t hwSmc = 0;
  if (!PE_parse_boot_argn("xnu_hw_smc", &hwSmc, sizeof(hwSmc)))
    return false;

  bool emulated = false;
  uint64_t mmioBase = 0;
  uint64_t mmioSize = 0;

  if (hwSmc == 1) {
    // Pre-T2 Mac: the command/status window at 0x300 must answer.
    uint8_t status = xnu_inb(kSmcPortBase + kSmcPortOffsetCommand);
    if (status == 0xff) {
      IOLog("XnuSmcNub: port 0x%x reads 0xff (no physical SMC responding), aborting\n",
            kSmcPortBase + kSmcPortOffsetCommand);
      return false;
    }
    IOLog("XnuSmcNub: PMIO SMC at 0x%x..0x%x (status=0x%02x)\n", kSmcPortBase,
          kSmcPortBase + kSmcPortSize - 1, status);
  } else if (hwSmc == 2) {
    uint8_t ldkn = 0;
    uint32_t keyCount = 0;
    const char *why = "no MMIO window from the host";
    if (xnuSmcParseMmioArg(&mmioBase, &mmioSize) &&
        xnuSmcProbeT2(mmioBase, mmioSize, &ldkn, &keyCount, &why)) {
      IOLog("XnuSmcNub: T2 SMC MMIO %#llx+%#llx answers (LDKN %u, %u keys)\n",
            mmioBase, mmioSize, ldkn, keyCount);
    } else {
      // Older T2 firmware refuses the requests newer AppleSMC issues, and
      // AppleSMC cannot fall back to PMIO on T2 hardware.
      emulated = true;
      IOLog("XnuSmcNub: T2 SMC unusable (%s), falling back to the emulated SMC\n", why);
    }
  } else if (hwSmc == 3) {
    emulated = true;
    IOLog("XnuSmcNub: emulated SMC requested\n");
  } else {
    IOLog("XnuSmcNub: unsupported xnu_hw_smc=%u\n", hwSmc);
    return false;
  }

  const OSSymbol *icName = OSSymbol::withCString("XnuSmcInterruptController");
  if (!icName)
    return false;

  fIntCtrl = OSTypeAlloc(XnuSmcInterruptController);
  if (!fIntCtrl || !fIntCtrl->init()) {
    IOLog("XnuSmcNub: failed to init interrupt controller\n");
    OSSafeReleaseNULL(fIntCtrl);
    icName->release();
    return false;
  }
  getPlatform()->registerInterruptController(const_cast<OSSymbol *>(icName), fIntCtrl);

  fSmcDev = OSTypeAlloc(XnuSmcDevice);
  if (!fSmcDev || !fSmcDev->IOService::init(static_cast<OSDictionary *>(nullptr))) {
    IOLog("XnuSmcNub: failed to init XnuSmcDevice\n");
    OSSafeReleaseNULL(fSmcDev);
    icName->release();
    return false;
  }

  // AppleSMC maps device memory index 0 as the PMIO port window and index 1 as
  // the SMC MMIO key window (VirtualSMC publishes the same pair), so only a
  // working T2 window is handed over; otherwise AppleSMC stays on PMIO and
  // the emulated protocol below answers on 0x300.
  IOPhysicalAddress taggedMmioBase = 0;
  bool haveMmio = !emulated && mmioBase &&
      xnuSmcTagHostMmio(mmioBase, mmioSize, &taggedMmioBase);
  IODeviceMemory *pmioMem = IODeviceMemory::withRange(kSmcPortBase, kSmcPortSize);
  IODeviceMemory *mmioMem = haveMmio
      ? IODeviceMemory::withRange(taggedMmioBase, (IOPhysicalLength)mmioSize)
      : nullptr;
  if (!pmioMem || (haveMmio && !mmioMem)) {
    IOLog("XnuSmcNub: failed to create device memory descriptions\n");
    if (pmioMem)
      pmioMem->release();
    if (mmioMem)
      mmioMem->release();
    OSSafeReleaseNULL(fSmcDev);
    icName->release();
    return false;
  }
  const OSObject *memObjs[2] = { pmioMem, mmioMem };
  OSArray *memArr = OSArray::withObjects(memObjs, haveMmio ? 2 : 1);
  pmioMem->release();
  if (mmioMem)
    mmioMem->release();
  if (!memArr) {
    OSSafeReleaseNULL(fSmcDev);
    icName->release();
    return false;
  }
  fSmcDev->setEmulated(emulated);
  xnuSmcInitKeys();
  fSmcDev->setDeviceMemory(memArr);
  memArr->release();

  // Provide interrupt specifier 0 (IRQ 6) so AppleSMC::smcInitInterruptEventSource succeeds.
  const OSObject *icObj = icName;
  OSArray *icArr = OSArray::withObjects(&icObj, 1);
  uint32_t irqSpec[2] = { 6, 0 };
  OSData *specData = OSData::withBytes(irqSpec, sizeof(irqSpec));
  const OSObject *specObj = specData;
  OSArray *specArr = specData ? OSArray::withObjects(&specObj, 1) : nullptr;
  if (icArr) {
    fSmcDev->setProperty(gIOInterruptControllersKey, icArr);
    icArr->release();
  }
  if (specArr) {
    fSmcDev->setProperty(gIOInterruptSpecifiersKey, specArr);
    specArr->release();
  }
  OSSafeReleaseNULL(specData);
  icName->release();

  fSmcDev->setName("SMC");
  fSmcDev->setProperty("IOName", "APP0001");
  OSData *hid = OSData::withBytes("APP0001", 8);
  if (hid) {
    fSmcDev->setProperty("name", hid);
    fSmcDev->setProperty("compatible", hid);
    hid->release();
  }

  if (!fSmcDev->attach(this)) {
    IOLog("XnuSmcNub: failed to attach XnuSmcDevice\n");
    OSSafeReleaseNULL(fSmcDev);
    return false;
  }

  fSmcDev->registerService();
  if (emulated)
    IOLog("XnuSmcNub: published APP0001 with the emulated SMC (v1 PMIO protocol)\n");
  else if (haveMmio)
    IOLog("XnuSmcNub: published APP0001 with the physical SMC (PMIO + T2 MMIO %#llx)\n",
          mmioBase);
  else
    IOLog("XnuSmcNub: published APP0001 with the physical SMC (PMIO only)\n");
  return true;
}

void XnuSmcNub::stop(IOService *provider)
{
  if (fSmcDev) {
    fSmcDev->detach(this);
    OSSafeReleaseNULL(fSmcDev);
  }
  OSSafeReleaseNULL(fIntCtrl);
  IOService::stop(provider);
}

extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
