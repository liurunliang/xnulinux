// SPDX-License-Identifier: APSL-2.0
// XnuAudio: zero-copy shared-memory audio bridge for hosted macOS.
//
// Reads the physically contiguous shared audio ring region published by xnu.ko
// in DeviceTree /chosen/xnu-audio-shm and exposes it to macOS coreaudiod's
// XnuAudio.driver AudioServerPlugIn via IOAudioEngineUserClient::clientMemoryForType(0).
//
// Naming the user client class IOAudioEngineUserClient (free because no Apple
// IOAudioFamily kext is in the hosted collection) matches coreaudiod's stock
// sandbox profile without any sandbox modification.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSData.h>
#include <mach/kmod.h>

extern "C" unsigned long linux64_hook;

namespace {

constexpr unsigned long kLinux64CallAudioWake = 832UL;

__attribute__((noinline)) void wakeHostAudio()
{
  unsigned long hook = linux64_hook;
  if (!hook)
    return;
  using HookFn = unsigned long (*)(unsigned long, unsigned long, unsigned long);
  reinterpret_cast<HookFn>(hook)(kLinux64CallAudioWake, 0, 0);
}

}  // namespace

class XnuAudio : public IOService {
  OSDeclareDefaultStructors(XnuAudio)

  IODeviceMemory *fShm = nullptr;
  IOPhysicalAddress fShmPhys = 0;
  IOByteCount fShmSize = 0;

public:
  bool start(IOService *provider) override;
  void free() override;
  IODeviceMemory *sharedMemory() const { return fShm; }
  IOByteCount sharedMemorySize() const { return fShmSize; }
};

class IOAudioEngineUserClient : public IOUserClient {
  OSDeclareDefaultStructors(IOAudioEngineUserClient)

  XnuAudio *fProvider = nullptr;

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

OSDefineMetaClassAndStructors(XnuAudio, IOService)
OSDefineMetaClassAndStructors(IOAudioEngineUserClient, IOUserClient)

bool XnuAudio::start(IOService *provider)
{
  if (!IOService::start(provider))
    return false;

  IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  if (!chosen)
    return false;
  OSData *shmProp = OSDynamicCast(OSData, chosen->getProperty("xnu-audio-shm"));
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

  setProperty("IOUserClientClass", "IOAudioEngineUserClient");
  setProperty("XnuAudioShmSize", static_cast<uint64_t>(fShmSize), 64);
  registerService();
  IOLog("XnuAudio: shared audio ring ready (%llu bytes at GPA 0x%llx)\n",
        static_cast<unsigned long long>(fShmSize),
        static_cast<unsigned long long>(fShmPhys));
  return true;
}

void XnuAudio::free()
{
  if (fShm) {
    fShm->release();
    fShm = nullptr;
  }
  IOService::free();
}

bool IOAudioEngineUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
  return IOUserClient::initWithTask(owningTask, securityID, type);
}

bool IOAudioEngineUserClient::start(IOService *provider)
{
  if (!IOUserClient::start(provider))
    return false;
  fProvider = OSDynamicCast(XnuAudio, provider);
  return fProvider != nullptr;
}

IOReturn IOAudioEngineUserClient::clientClose()
{
  terminate();
  return kIOReturnSuccess;
}

IOReturn IOAudioEngineUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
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

IOReturn IOAudioEngineUserClient::externalMethod(
    uint32_t selector, IOExternalMethodArguments *,
    IOExternalMethodDispatch *, OSObject *, void *)
{
  if (selector == 0) {
    wakeHostAudio();
    return kIOReturnSuccess;
  }
  return kIOReturnUnsupported;
}

extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
