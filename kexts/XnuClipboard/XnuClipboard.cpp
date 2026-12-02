// SPDX-License-Identifier: APSL-2.0
// XnuClipboard: zero-copy shared-memory clipboard bridge for hosted macOS.
//
// Reads the 1 MiB shared clipboard buffer published by xnu.ko in DeviceTree
// /chosen/xnu-clip-shm and exposes it to the macOS clipboard LaunchAgent
// (xnu-clip-agent) via XnuClipboardUserClient::clientMemoryForType(0).
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSData.h>
#include <mach/kmod.h>

extern "C" unsigned long linux64_hook;

namespace {

constexpr unsigned long kLinux64CallClipWake = 835UL;

__attribute__((noinline)) void wakeHostClipboard()
{
  unsigned long hook = linux64_hook;
  if (!hook)
    return;
  using HookFn = unsigned long (*)(unsigned long, unsigned long, unsigned long);
  reinterpret_cast<HookFn>(hook)(kLinux64CallClipWake, 0, 0);
}

}  // namespace

class XnuClipboard : public IOService {
  OSDeclareDefaultStructors(XnuClipboard)

  IODeviceMemory *fShm = nullptr;
  IOPhysicalAddress fShmPhys = 0;
  IOByteCount fShmSize = 0;

public:
  bool start(IOService *provider) override;
  void free() override;
  IODeviceMemory *sharedMemory() const { return fShm; }
};

class XnuClipboardUserClient : public IOUserClient {
  OSDeclareDefaultStructors(XnuClipboardUserClient)

  XnuClipboard *fProvider = nullptr;

public:
  bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override;
  bool start(IOService *provider) override;
  IOReturn clientClose() override;
  IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
                               IOMemoryDescriptor **memory) override;
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                          IOExternalMethodDispatch *dispatch, OSObject *target,
                          void *reference) override;
};

OSDefineMetaClassAndStructors(XnuClipboard, IOService)
OSDefineMetaClassAndStructors(XnuClipboardUserClient, IOUserClient)

bool XnuClipboard::start(IOService *provider)
{
  if (!IOService::start(provider))
    return false;

  IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  if (!chosen)
    return false;
  OSData *shmProp = OSDynamicCast(OSData, chosen->getProperty("xnu-clip-shm"));
  if (!shmProp || shmProp->getLength() < 16) {
    chosen->release();
    return false;
  }
  const uint64_t *vals = static_cast<const uint64_t *>(shmProp->getBytesNoCopy());
  fShmPhys = static_cast<IOPhysicalAddress>(vals[0]);
  fShmSize = static_cast<IOByteCount>(vals[1]);
  chosen->release();

  if (!fShmPhys || fShmSize < 4096)
    return false;

  fShm = IODeviceMemory::withRange(fShmPhys, fShmSize);
  if (!fShm)
    return false;

  setProperty("IOUserClientClass", "XnuClipboardUserClient");
  setProperty("XnuClipboardShmSize", static_cast<uint64_t>(fShmSize), 64);
  registerService();
  IOLog("XnuClipboard: shared clipboard ready (%llu bytes at GPA 0x%llx)\n",
        static_cast<unsigned long long>(fShmSize),
        static_cast<unsigned long long>(fShmPhys));
  return true;
}

void XnuClipboard::free()
{
  if (fShm) {
    fShm->release();
    fShm = nullptr;
  }
  IOService::free();
}

bool XnuClipboardUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
  return IOUserClient::initWithTask(owningTask, securityID, type);
}

bool XnuClipboardUserClient::start(IOService *provider)
{
  if (!IOUserClient::start(provider))
    return false;
  fProvider = OSDynamicCast(XnuClipboard, provider);
  return fProvider != nullptr;
}

IOReturn XnuClipboardUserClient::clientClose()
{
  terminate();
  return kIOReturnSuccess;
}

IOReturn XnuClipboardUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                     IOMemoryDescriptor **memory)
{
  if (type != 0 || !fProvider || !memory)
    return kIOReturnBadArgument;
  IODeviceMemory *shm = fProvider->sharedMemory();
  if (!shm)
    return kIOReturnNotReady;
  shm->retain();
  *memory = shm;
  if (options)
    *options = 0;
  return kIOReturnSuccess;
}

IOReturn XnuClipboardUserClient::externalMethod(
    uint32_t selector, IOExternalMethodArguments *,
    IOExternalMethodDispatch *, OSObject *, void *)
{
  if (selector == 0) {
    wakeHostClipboard();
    return kIOReturnSuccess;
  }
  return kIOReturnUnsupported;
}

extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
