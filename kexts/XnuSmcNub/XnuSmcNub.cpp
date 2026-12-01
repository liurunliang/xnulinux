// SPDX-License-Identifier: BSD-2-Clause-Patent
// XnuSmcNub: publishes an IOACPIPlatformDevice ("APP0001") backed by the
// physical Apple SMC I/O ports (0x300..0x31f) when hosted on genuine Intel
// Mac hardware (signaled by xnu_hw_smc=1 after the Linux host confirms
// ACPI APP0001 and releases its applesmc driver).
//
// Never emulates or fakes SMC keys: Apple's own unmodified AppleSMC.kext
// and Dont_Steal_Mac_OS_X.kext talk directly to the physical motherboard SMC
// via IOACPIPlatformDevice::ioRead8/ioWrite8 (Ring 0 inb/outb).
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOInterruptController.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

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

class XnuSmcDevice : public IOACPIPlatformDevice {
  OSDeclareDefaultStructors(XnuSmcDevice)

public:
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
  if (!PE_parse_boot_argn("xnu_hw_smc", &hwSmc, sizeof(hwSmc)) || hwSmc != 1)
    return false;

  // Non-destructive hardware presence sanity check on SMC command/status port 0x304.
  uint8_t status = xnu_inb(0x304);
  if (status == 0xff) {
    IOLog("XnuSmcNub: port 0x304 reads 0xff (no physical SMC responding), aborting\n");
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

  // Expose ONLY index 0 = PMIO range 0x300..0x31f so AppleSMC selects PMIO mode
  // and issues ioRead8/ioWrite8 directly against the motherboard's Apple SMC chip.
  IODeviceMemory *ioMem = IODeviceMemory::withRange(0x300, 0x20);
  if (!ioMem) {
    IOLog("XnuSmcNub: failed to create IODeviceMemory(0x300, 0x20)\n");
    OSSafeReleaseNULL(fSmcDev);
    icName->release();
    return false;
  }
  const OSObject *memObj = ioMem;
  OSArray *memArr = OSArray::withObjects(&memObj, 1);
  ioMem->release();
  if (!memArr) {
    OSSafeReleaseNULL(fSmcDev);
    icName->release();
    return false;
  }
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
  IOLog("XnuSmcNub: published real hardware AppleSMC APP0001 at 0x300..0x31f (status=0x%02x)\n",
        status);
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
