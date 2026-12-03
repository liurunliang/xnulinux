// SPDX-License-Identifier: APSL-2.0
// XnuAudio: zero-copy shared-memory audio bridge for hosted macOS.
//
// Reads the physically contiguous shared audio ring region published by xnu.ko
// in DeviceTree /chosen/xnu-audio-shm and exposes it to macOS coreaudiod's
// XnuAudio.driver AudioServerPlugIn via IOAudioEngineUserClient::clientMemoryForType(0).
//
// Event-driven catalog updates: subscribes to LINUX64_EVENT_BIT_AUDIO (raised by
// xnud via FKI_BUS_AUDIO_NOTIFY on ALSA/USB/HDMI sound hotplug) and delivers an
// async Mach notification to registered IOAudioEngineUserClient clients with
// zero guest polling.
//
// Naming the user client class IOAudioEngineUserClient (free because no Apple
// IOAudioFamily kext is in the hosted collection) matches coreaudiod's stock
// sandbox profile without any sandbox modification.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSData.h>
#include <linux64/linux64_abi.h>
#include <mach/kmod.h>
#include <string.h>

extern "C" {
typedef void (*linux64_event_handler_t)(unsigned int events, void *arg);
int linux64_event_register(unsigned int bit, linux64_event_handler_t handler, void *arg);
void linux64_event_unregister(unsigned int bit);
void linux64_shm_notify(uint32_t slot, uint64_t arg0, uint64_t arg1);
}

namespace {

constexpr unsigned int kMaxAudioClients = 4;

inline void wakeHostAudio()
{
  linux64_shm_notify(LINUX64_SHM_AUDIO, 0, 0);
}

}  // namespace

class IOAudioEngineUserClient;

class XnuAudio : public IOService {
  OSDeclareDefaultStructors(XnuAudio)

  IODeviceMemory *fShm = nullptr;
  IOPhysicalAddress fShmPhys = 0;
  IOByteCount fShmSize = 0;
  IOLock *fClientLock = nullptr;
  IOAudioEngineUserClient *fClients[kMaxAudioClients] = {};
  uint64_t fEventGen = 0;
  bool fRegisteredEvent = false;

  static void onAudioEvent(unsigned int events, void *arg);
  void notifyCatalogChanged();

public:
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  void free() override;
  IODeviceMemory *sharedMemory() const { return fShm; }
  IOByteCount sharedMemorySize() const { return fShmSize; }
  uint64_t eventGeneration() const;
  void addClient(IOAudioEngineUserClient *c);
  void removeClient(IOAudioEngineUserClient *c);
};

class IOAudioEngineUserClient : public IOUserClient {
  OSDeclareDefaultStructors(IOAudioEngineUserClient)

  XnuAudio *fProvider = nullptr;
  IOLock *fAsyncLock = nullptr;
  OSAsyncReference64 fAsyncRef = {};
  bool fHasAsyncNotify = false;

public:
  bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override;
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  void free() override;
  IOReturn clientClose() override;
  IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
                               IOMemoryDescriptor **memory) override;
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                          IOExternalMethodDispatch *dispatch, OSObject *target,
                          void *reference) override;
  void fireAsyncNotify(uint64_t gen);
};

OSDefineMetaClassAndStructors(XnuAudio, IOService)
OSDefineMetaClassAndStructors(IOAudioEngineUserClient, IOUserClient)

void XnuAudio::onAudioEvent(unsigned int /*events*/, void *arg)
{
  XnuAudio *self = static_cast<XnuAudio *>(arg);
  if (self)
    self->notifyCatalogChanged();
}

uint64_t XnuAudio::eventGeneration() const
{
  uint64_t g = 0;
  if (fClientLock) {
    IOLockLock(fClientLock);
    g = fEventGen;
    IOLockUnlock(fClientLock);
  }
  return g;
}

void XnuAudio::addClient(IOAudioEngineUserClient *c)
{
  if (!c || !fClientLock)
    return;
  IOLockLock(fClientLock);
  for (unsigned int i = 0; i < kMaxAudioClients; i++) {
    if (fClients[i] == c) {
      IOLockUnlock(fClientLock);
      return;
    }
  }
  for (unsigned int i = 0; i < kMaxAudioClients; i++) {
    if (!fClients[i]) {
      fClients[i] = c;
      break;
    }
  }
  IOLockUnlock(fClientLock);
}

void XnuAudio::removeClient(IOAudioEngineUserClient *c)
{
  if (!c || !fClientLock)
    return;
  IOLockLock(fClientLock);
  for (unsigned int i = 0; i < kMaxAudioClients; i++) {
    if (fClients[i] == c)
      fClients[i] = nullptr;
  }
  IOLockUnlock(fClientLock);
}

void XnuAudio::notifyCatalogChanged()
{
  if (!fClientLock)
    return;
  IOAudioEngineUserClient *snap[kMaxAudioClients] = {};
  unsigned int n = 0;
  uint64_t gen = 0;

  IOLockLock(fClientLock);
  gen = ++fEventGen;
  for (unsigned int i = 0; i < kMaxAudioClients; i++) {
    if (fClients[i]) {
      fClients[i]->retain();
      snap[n++] = fClients[i];
    }
  }
  IOLockUnlock(fClientLock);

  for (unsigned int i = 0; i < n; i++) {
    snap[i]->fireAsyncNotify(gen);
    snap[i]->release();
  }
}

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

  fClientLock = IOLockAlloc();
  if (!fClientLock) {
    OSSafeReleaseNULL(fShm);
    return false;
  }

  if (linux64_event_register(LINUX64_EVENT_BIT_AUDIO, &XnuAudio::onAudioEvent, this) == 0)
    fRegisteredEvent = true;

  setProperty("IOUserClientClass", "IOAudioEngineUserClient");
  setProperty("XnuAudioShmSize", static_cast<uint64_t>(fShmSize), 64);
  registerService();
  IOLog("XnuAudio: shared audio ring ready (%llu bytes at GPA 0x%llx, event=%d)\n",
        static_cast<unsigned long long>(fShmSize),
        static_cast<unsigned long long>(fShmPhys),
        fRegisteredEvent ? 1 : 0);
  return true;
}

void XnuAudio::stop(IOService *provider)
{
  if (fRegisteredEvent) {
    linux64_event_unregister(LINUX64_EVENT_BIT_AUDIO);
    fRegisteredEvent = false;
  }
  IOService::stop(provider);
}

void XnuAudio::free()
{
  if (fRegisteredEvent) {
    linux64_event_unregister(LINUX64_EVENT_BIT_AUDIO);
    fRegisteredEvent = false;
  }
  if (fClientLock) {
    IOLockFree(fClientLock);
    fClientLock = nullptr;
  }
  if (fShm) {
    fShm->release();
    fShm = nullptr;
  }
  IOService::free();
}

bool IOAudioEngineUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
  if (!IOUserClient::initWithTask(owningTask, securityID, type))
    return false;
  fAsyncLock = IOLockAlloc();
  return fAsyncLock != nullptr;
}

bool IOAudioEngineUserClient::start(IOService *provider)
{
  if (!IOUserClient::start(provider))
    return false;
  fProvider = OSDynamicCast(XnuAudio, provider);
  if (!fProvider)
    return false;
  fProvider->addClient(this);
  return true;
}

void IOAudioEngineUserClient::stop(IOService *provider)
{
  if (fProvider) {
    fProvider->removeClient(this);
    fProvider = nullptr;
  }
  if (fAsyncLock) {
    IOLockLock(fAsyncLock);
    fHasAsyncNotify = false;
    IOLockUnlock(fAsyncLock);
  }
  IOUserClient::stop(provider);
}

void IOAudioEngineUserClient::free()
{
  if (fProvider) {
    fProvider->removeClient(this);
    fProvider = nullptr;
  }
  if (fAsyncLock) {
    IOLockFree(fAsyncLock);
    fAsyncLock = nullptr;
  }
  IOUserClient::free();
}

IOReturn IOAudioEngineUserClient::clientClose()
{
  if (fProvider)
    fProvider->removeClient(this);
  if (fAsyncLock) {
    IOLockLock(fAsyncLock);
    fHasAsyncNotify = false;
    IOLockUnlock(fAsyncLock);
  }
  terminate();
  return kIOReturnSuccess;
}

void IOAudioEngineUserClient::fireAsyncNotify(uint64_t gen)
{
  OSAsyncReference64 ref = {};
  bool fire = false;
  if (fAsyncLock) {
    IOLockLock(fAsyncLock);
    if (fHasAsyncNotify) {
      memcpy(ref, fAsyncRef, sizeof(ref));
      fHasAsyncNotify = false;
      fire = true;
    }
    IOLockUnlock(fAsyncLock);
  }
  if (!fire)
    return;
  io_user_reference_t args[1] = { static_cast<io_user_reference_t>(gen) };
  sendAsyncResult64(ref, kIOReturnSuccess, args, 1);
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
    uint32_t selector, IOExternalMethodArguments *arguments,
    IOExternalMethodDispatch *, OSObject *, void *)
{
  if (selector == 0) {
    wakeHostAudio();
    return kIOReturnSuccess;
  }
  if (selector == 1) {
    if (!arguments || !arguments->asyncReference || !fProvider || !fAsyncLock)
      return kIOReturnBadArgument;
    uint64_t seenGen = (arguments->scalarInputCount >= 1) ? arguments->scalarInput[0] : 0;
    uint64_t curGen = fProvider->eventGeneration();
    if (curGen != seenGen) {
      OSAsyncReference64 ref = {};
      memcpy(ref, arguments->asyncReference, sizeof(ref));
      io_user_reference_t outArgs[1] = { static_cast<io_user_reference_t>(curGen) };
      sendAsyncResult64(ref, kIOReturnSuccess, outArgs, 1);
      return kIOReturnSuccess;
    }
    IOLockLock(fAsyncLock);
    memcpy(fAsyncRef, arguments->asyncReference, sizeof(fAsyncRef));
    fHasAsyncNotify = true;
    IOLockUnlock(fAsyncLock);
    return kIOReturnSuccess;
  }
  return kIOReturnUnsupported;
}

extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
