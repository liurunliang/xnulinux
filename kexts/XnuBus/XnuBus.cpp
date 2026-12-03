// SPDX-License-Identifier: APSL-2.0
// XnuBus: Unified IOKit device bus backed by FKI-Bus (LINUX64_CALL_BUS +
// LINUX64_EVENT_BUS).
//
// Reads the host FKI-Bus Device Table on startup and whenever FKI_EVENT_BUS
// fires (zero polling). Dynamically publishes and withdraws XnuBusDevice child
// nubs — including multi-slot hotplug external disks (XnuBusType=5, units 0..7)
// gated on IOBSD to avoid early APFS matching deadlocks.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <linux64/linux64_abi.h>
#include <mach/kmod.h>
#include <string.h>

extern "C" {
typedef void (*linux64_event_handler_t)(unsigned int events, void *arg);
int linux64_event_register(unsigned int bit, linux64_event_handler_t handler, void *arg);
void linux64_event_unregister(unsigned int bit);
int linux64_bus_present(void);
long linux64_bus_read_table(struct linux64_bus_dev *devs, unsigned int max_devs, uint32_t *gen_out);
}

namespace {

constexpr uint32_t kXnuBusMessageChanged = 0xe0005801U;

const char *devTypeName(uint32_t type)
{
  switch (type) {
  case LINUX64_DEV_DISPLAY:   return "XnuDisplayNub";
  case LINUX64_DEV_GPU:       return "XnuGpuNub";
  case LINUX64_DEV_INPUT:     return "XnuInputNub";
  case LINUX64_DEV_AUDIO:     return "XnuAudioNub";
  case LINUX64_DEV_EXTDISK:   return "XnuExtDiskNub";
  case LINUX64_DEV_POWER:     return "XnuPowerNub";
  case LINUX64_DEV_HOSTCTL:   return "XnuHostCtlNub";
  case LINUX64_DEV_CONSOLE:   return "XnuConsoleNub";
  case LINUX64_DEV_CLIPBOARD: return "XnuClipboardNub";
  default:                    return "XnuBusDevice";
  }
}

}  // namespace

class XnuBusDevice : public IOService {
  OSDeclareDefaultStructors(XnuBusDevice)

public:
  bool initWithEntry(const struct linux64_bus_dev &ent);
  void updateFromEntry(const struct linux64_bus_dev &ent);
};

OSDefineMetaClassAndStructors(XnuBusDevice, IOService)

bool XnuBusDevice::initWithEntry(const struct linux64_bus_dev &ent)
{
  if (!IOService::init(nullptr))
    return false;
  char name[48];
  snprintf(name, sizeof(name), "%s%u", devTypeName(ent.type), ent.unit);
  setName(name);
  updateFromEntry(ent);
  return true;
}

void XnuBusDevice::updateFromEntry(const struct linux64_bus_dev &ent)
{
  setProperty("XnuBusType", static_cast<uint64_t>(ent.type), 32);
  setProperty("XnuBusUnit", static_cast<uint64_t>(ent.unit), 32);
  setProperty("XnuBusFlags", static_cast<uint64_t>(ent.flags), 32);
  setProperty("XnuBusGeneration", static_cast<uint64_t>(ent.generation), 32);
  setProperty("XnuBusShmSlot", static_cast<uint64_t>(ent.shm_slot), 32);
  setProperty("XnuBusChan", static_cast<uint64_t>(ent.chan), 32);
  setProperty("XnuBusArg0", ent.arg0, 64);
  setProperty("XnuBusArg1", ent.arg1, 64);
}

class XnuBus : public IOService {
  OSDeclareDefaultStructors(XnuBus)

  struct TrackedNub {
    uint32_t type = LINUX64_DEV_NONE;
    uint32_t unit = 0;
    uint32_t generation = 0;
    XnuBusDevice *nub = nullptr;
  };

  IOLock *fLock = nullptr;
  bool fBsdReady = false;
  bool fRegisteredEvent = false;
  uint32_t fTableGen = 0;
  TrackedNub fTracked[LINUX64_BUS_MAX_DEVS];
  struct linux64_bus_dev fScratch[LINUX64_BUS_MAX_DEVS];

  void syncDevices();
  int findTracked(uint32_t type, uint32_t unit) const;
  int allocTrackedSlot() const;
  static void onBusEvent(unsigned int events, void *arg);
  static void bsdWaitThread(void *arg, wait_result_t);

public:
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  void free() override;
};

OSDefineMetaClassAndStructors(XnuBus, IOService)

int XnuBus::findTracked(uint32_t type, uint32_t unit) const
{
  for (uint32_t i = 0; i < LINUX64_BUS_MAX_DEVS; i++) {
    if (fTracked[i].nub && fTracked[i].type == type && fTracked[i].unit == unit)
      return static_cast<int>(i);
  }
  return -1;
}

int XnuBus::allocTrackedSlot() const
{
  for (uint32_t i = 0; i < LINUX64_BUS_MAX_DEVS; i++) {
    if (!fTracked[i].nub)
      return static_cast<int>(i);
  }
  return -1;
}

void XnuBus::syncDevices()
{
  if (!fLock)
    return;

  // Collect terminate/publish actions outside fLock so IOKit matching never re-enters under lock.
  XnuBusDevice *toTerminate[LINUX64_BUS_MAX_DEVS];
  XnuBusDevice *toPublish[LINUX64_BUS_MAX_DEVS];
  XnuBusDevice *toNotify[LINUX64_BUS_MAX_DEVS];
  uint32_t nTerm = 0, nPub = 0, nNot = 0;

  IOLockLock(fLock);
  uint32_t gen = 0;
  long count = linux64_bus_read_table(fScratch, LINUX64_BUS_MAX_DEVS, &gen);
  if (count < 0) {
    IOLockUnlock(fLock);
    return;
  }
  fTableGen = gen;
  bool bsdReady = fBsdReady;

  bool seen[LINUX64_BUS_MAX_DEVS];
  memset(seen, 0, sizeof(seen));

  for (long i = 0; i < count; i++) {
    const struct linux64_bus_dev &ent = fScratch[i];
    if (ent.type == LINUX64_DEV_NONE)
      continue;
    // Defer external block storage nubs until IOBSD is up (matches XnuDisk deadlock avoidance).
    if (ent.type == LINUX64_DEV_EXTDISK && !bsdReady)
      continue;

    bool present = (ent.flags & LINUX64_DEV_FLAG_PRESENT) != 0;
    int tidx = findTracked(ent.type, ent.unit);

    if (!present) {
      if (tidx >= 0) {
        toTerminate[nTerm++] = fTracked[tidx].nub;
        fTracked[tidx].nub = nullptr;
        fTracked[tidx].type = LINUX64_DEV_NONE;
        fTracked[tidx].unit = 0;
        fTracked[tidx].generation = 0;
      }
      continue;
    }

    if (tidx >= 0) {
      seen[tidx] = true;
      if (fTracked[tidx].generation != ent.generation) {
        if (ent.type == LINUX64_DEV_EXTDISK) {
          // Media replaced in same extdisk slot: tear down old nub and publish a fresh one.
          toTerminate[nTerm++] = fTracked[tidx].nub;
          fTracked[tidx].nub = nullptr;
          fTracked[tidx].type = LINUX64_DEV_NONE;
          tidx = -1;
        } else {
          fTracked[tidx].generation = ent.generation;
          fTracked[tidx].nub->updateFromEntry(ent);
          fTracked[tidx].nub->retain();
          toNotify[nNot++] = fTracked[tidx].nub;
        }
      }
    }

    if (tidx < 0) {
      int slot = allocTrackedSlot();
      if (slot < 0)
        continue;
      XnuBusDevice *nub = OSTypeAlloc(XnuBusDevice);
      if (!nub)
        continue;
      if (!nub->initWithEntry(ent) || !nub->attach(this)) {
        nub->release();
        continue;
      }
      if (!nub->start(this)) {
        nub->detach(this);
        nub->release();
        continue;
      }
      fTracked[slot].type = ent.type;
      fTracked[slot].unit = ent.unit;
      fTracked[slot].generation = ent.generation;
      fTracked[slot].nub = nub;
      seen[slot] = true;
      nub->retain();
      toPublish[nPub++] = nub;
    }
  }

  // Withdraw any tracked nub that disappeared completely from the table.
  for (uint32_t i = 0; i < LINUX64_BUS_MAX_DEVS; i++) {
    if (fTracked[i].nub && !seen[i]) {
      toTerminate[nTerm++] = fTracked[i].nub;
      fTracked[i].nub = nullptr;
      fTracked[i].type = LINUX64_DEV_NONE;
      fTracked[i].unit = 0;
      fTracked[i].generation = 0;
    }
  }
  IOLockUnlock(fLock);

  setProperty("XnuBusTableGeneration", static_cast<uint64_t>(gen), 32);
  setProperty("XnuBusDeviceCount", static_cast<uint64_t>(count), 32);

  for (uint32_t i = 0; i < nTerm; i++) {
    toTerminate[i]->terminate(kIOServiceRequired);
    toTerminate[i]->release();
  }
  for (uint32_t i = 0; i < nPub; i++) {
    toPublish[i]->registerService();
    toPublish[i]->release();
  }
  for (uint32_t i = 0; i < nNot; i++) {
    toNotify[i]->messageClients(kXnuBusMessageChanged, toNotify[i]);
    toNotify[i]->release();
  }
}

void XnuBus::onBusEvent(unsigned int /*events*/, void *arg)
{
  XnuBus *self = static_cast<XnuBus *>(arg);
  if (self)
    self->syncDevices();
}

void XnuBus::bsdWaitThread(void *arg, wait_result_t)
{
  XnuBus *self = static_cast<XnuBus *>(arg);
  OSDictionary *match = IOService::resourceMatching("IOBSD");
  IOService *bsd = match ? IOService::waitForMatchingService(match) : nullptr;
  OSSafeReleaseNULL(match);
  OSSafeReleaseNULL(bsd);

  IOLockLock(self->fLock);
  self->fBsdReady = true;
  IOLockUnlock(self->fLock);
  self->syncDevices();
  self->release();
  thread_terminate(current_thread());
}

bool XnuBus::start(IOService *provider)
{
  if (!linux64_bus_present())
    return false;
  if (!IOService::start(provider))
    return false;

  fLock = IOLockAlloc();
  if (!fLock)
    return false;

  if (linux64_event_register(LINUX64_EVENT_BIT_BUS, &XnuBus::onBusEvent, this) == 0)
    fRegisteredEvent = true;

  setProperty("XnuBusVersion", static_cast<uint64_t>(1), 32);
  syncDevices();
  registerService();
  publishResource("XnuBus");

  thread_t th;
  retain();
  if (kernel_thread_start(&XnuBus::bsdWaitThread, this, &th) == KERN_SUCCESS) {
    thread_deallocate(th);
  } else {
    release();
    IOLockLock(fLock);
    fBsdReady = true;
    IOLockUnlock(fLock);
    syncDevices();
  }

  IOLog("XnuBus: FKI-Bus unified device bus ready (event-driven, gen=%u)\n", fTableGen);
  return true;
}

void XnuBus::stop(IOService *provider)
{
  if (fRegisteredEvent) {
    linux64_event_unregister(LINUX64_EVENT_BIT_BUS);
    fRegisteredEvent = false;
  }
  IOService::stop(provider);
}

void XnuBus::free()
{
  if (fRegisteredEvent) {
    linux64_event_unregister(LINUX64_EVENT_BIT_BUS);
    fRegisteredEvent = false;
  }
  for (uint32_t i = 0; i < LINUX64_BUS_MAX_DEVS; i++) {
    OSSafeReleaseNULL(fTracked[i].nub);
  }
  if (fLock) {
    IOLockFree(fLock);
    fLock = nullptr;
  }
  IOService::free();
}

extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
