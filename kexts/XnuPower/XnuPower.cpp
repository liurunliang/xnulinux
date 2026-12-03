// SPDX-License-Identifier: APSL-2.0
// XnuPower: host AC adapter, battery & lid telemetry exposed through
// IOPMPowerSource.
//
// Event-driven via FKI-Bus (LINUX64_EVENT_POWER + linux64_bus_power_read):
// zero timers and zero idle hostcalls. Host power state is pushed by xnud
// on startup and on Linux power_supply/acpi uevent changes.
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <linux64/linux64_abi.h>
#include <mach/kmod.h>
#include <string.h>

extern "C" {
typedef void (*linux64_event_handler_t)(unsigned int events, void *arg);
int linux64_event_register(unsigned int bit, linux64_event_handler_t handler, void *arg);
void linux64_event_unregister(unsigned int bit);
int linux64_bus_power_read(struct linux64_bus_power *out);
}

class XnuPowerSource : public IOPMPowerSource {
  OSDeclareDefaultStructors(XnuPowerSource)

  const OSSymbol *fFullyChargedSym = nullptr;
  const OSSymbol *fAdapterDetailsSym = nullptr;
  const OSSymbol *fManufSym = nullptr;
  const OSSymbol *fModelSym = nullptr;

public:
  bool init() override;
  void free() override;
  void applyInfo(const struct linux64_bus_power &info);
};

class XnuPower : public IOService {
  OSDeclareDefaultStructors(XnuPower)

  XnuPowerSource *fSource = nullptr;
  IOWorkLoop *fWorkLoop = nullptr;
  IOCommandGate *fGate = nullptr;
  bool fRegisteredEvent = false;
  uint32_t fLastGen = 0xffffffffU;

  static void onPowerEvent(unsigned int events, void *arg);
  static IOReturn refreshAction(OSObject *owner, void *, void *, void *, void *);
  void refreshState();

public:
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  void free() override;
};

OSDefineMetaClassAndStructors(XnuPowerSource, IOPMPowerSource)
OSDefineMetaClassAndStructors(XnuPower, IOService)

bool XnuPowerSource::init()
{
  if (!IOPMPowerSource::init())
    return false;
  fFullyChargedSym = OSSymbol::withCString("FullyCharged");
  fAdapterDetailsSym = OSSymbol::withCString("AdapterDetails");
  fManufSym = OSSymbol::withCString("xnulinux");
  fModelSym = OSSymbol::withCString("HostPower");
  if (fManufSym)
    setManufacturer(const_cast<OSSymbol *>(fManufSym));
  if (fModelSym)
    setModel(const_cast<OSSymbol *>(fModelSym));
  return true;
}

void XnuPowerSource::free()
{
  OSSafeReleaseNULL(fFullyChargedSym);
  OSSafeReleaseNULL(fAdapterDetailsSym);
  OSSafeReleaseNULL(fManufSym);
  OSSafeReleaseNULL(fModelSym);
  IOPMPowerSource::free();
}

void XnuPowerSource::applyInfo(const struct linux64_bus_power &info)
{
  bool ac = (info.ac_online != 0);
  bool hasBat = (info.battery_present != 0);
  bool chg = (info.charging != 0);
  bool full = (info.charged != 0) || (hasBat && info.capacity_pct >= 100);

  setExternalConnected(ac);
  setExternalChargeCapable(ac && hasBat);
  setBatteryInstalled(hasBat);
  setIsCharging(hasBat && chg);

  if (hasBat) {
    unsigned int cap = info.capacity_pct <= 100 ? info.capacity_pct : 100;
    setCurrentCapacity(info.current_mah ? info.current_mah : cap * 50U);
    setMaxCapacity(info.max_mah ? info.max_mah : 5000U);
    setVoltage(info.voltage_mv ? info.voltage_mv : 11400U);
    setAmperage(info.amperage_ma);
    setCycleCount(info.cycle_count);
    setTimeRemaining(info.time_remaining_min);
    setAtWarnLevel(!ac && cap <= 15);
    setAtCriticalLevel(!ac && cap <= 5);
  } else {
    setCurrentCapacity(0);
    setMaxCapacity(0);
    setVoltage(0);
    setAmperage(0);
    setCycleCount(0);
    setTimeRemaining(-1);
    setAtWarnLevel(false);
    setAtCriticalLevel(false);
  }

  setAdapterInfo(static_cast<int>(info.adapter_watts ? info.adapter_watts : 85U));

  if (fFullyChargedSym)
    setPSProperty(fFullyChargedSym, full ? kOSBooleanTrue : kOSBooleanFalse);

  if (ac && fAdapterDetailsSym) {
    if (OSDictionary *ad = OSDictionary::withCapacity(3)) {
      if (OSNumber *watts = OSNumber::withNumber(info.adapter_watts ? info.adapter_watts : 85ULL, 32)) {
        ad->setObject("Watts", watts);
        watts->release();
      }
      if (OSString *name = OSString::withCString("AC Power Adapter")) {
        ad->setObject("Name", name);
        name->release();
      }
      setPSProperty(fAdapterDetailsSym, ad);
      ad->release();
    }
  }
  updateStatus();
}

IOReturn XnuPower::refreshAction(OSObject *owner, void *, void *, void *, void *)
{
  if (auto *self = OSDynamicCast(XnuPower, owner))
    self->refreshState();
  return kIOReturnSuccess;
}

void XnuPower::onPowerEvent(unsigned int /*events*/, void *arg)
{
  XnuPower *self = static_cast<XnuPower *>(arg);
  if (self && self->fGate)
    self->fGate->runAction(&XnuPower::refreshAction);
}

void XnuPower::refreshState()
{
  struct linux64_bus_power info;
  memset(&info, 0, sizeof(info));
  info.ac_online = 1;
  info.adapter_watts = 85;
  if (!fSource || linux64_bus_power_read(&info) != 0)
    return;
  if (info.generation == fLastGen)
    return;
  fLastGen = info.generation;
  fSource->applyInfo(info);
  setProperty("AppleClamshellState", info.lid_closed ? kOSBooleanTrue : kOSBooleanFalse);
}

bool XnuPower::start(IOService *provider)
{
  if (!IOService::start(provider))
    return false;

  struct linux64_bus_power info;
  memset(&info, 0, sizeof(info));
  info.ac_online = 1;
  info.adapter_watts = 85;
  if (linux64_bus_power_read(&info) != 0)
    return false;

  fSource = OSTypeAlloc(XnuPowerSource);
  if (!fSource || !fSource->init()) {
    OSSafeReleaseNULL(fSource);
    return false;
  }
  if (!fSource->attach(this)) {
    OSSafeReleaseNULL(fSource);
    return false;
  }

  fWorkLoop = IOWorkLoop::workLoop();
  if (fWorkLoop) {
    fGate = IOCommandGate::commandGate(this);
    if (fGate)
      fWorkLoop->addEventSource(fGate);
  }

  // Register event handler BEFORE initial apply so no host push can be missed.
  if (linux64_event_register(LINUX64_EVENT_BIT_POWER, &XnuPower::onPowerEvent, this) == 0)
    fRegisteredEvent = true;

  fLastGen = info.generation;
  fSource->applyInfo(info);
  setProperty("AppleClamshellState", info.lid_closed ? kOSBooleanTrue : kOSBooleanFalse);
  fSource->registerService();
  registerService();

  // Re-check once in case host pushed while starting.
  if (fGate)
    fGate->runAction(&XnuPower::refreshAction);

  IOLog("XnuPower: IOPMPowerSource ready (event-driven, ac=%u, battery=%u, pct=%u%%, charging=%u)\n",
        info.ac_online, info.battery_present, info.capacity_pct, info.charging);
  return true;
}

void XnuPower::stop(IOService *provider)
{
  if (fRegisteredEvent) {
    linux64_event_unregister(LINUX64_EVENT_BIT_POWER);
    fRegisteredEvent = false;
  }
  if (fGate && fWorkLoop)
    fWorkLoop->removeEventSource(fGate);
  OSSafeReleaseNULL(fGate);
  OSSafeReleaseNULL(fWorkLoop);
  if (fSource) {
    fSource->detach(this);
    OSSafeReleaseNULL(fSource);
  }
  IOService::stop(provider);
}

void XnuPower::free()
{
  if (fRegisteredEvent) {
    linux64_event_unregister(LINUX64_EVENT_BIT_POWER);
    fRegisteredEvent = false;
  }
  OSSafeReleaseNULL(fGate);
  OSSafeReleaseNULL(fWorkLoop);
  OSSafeReleaseNULL(fSource);
  IOService::free();
}

extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
