// SPDX-License-Identifier: APSL-2.0
// XnuPower: host AC adapter & battery telemetry exposed through IOPMPowerSource.
//
// Polls Linux /sys/class/power_supply/* via LINUX64_CALL_POWER_READ (833) so
// macOS powerd, pmset -g batt, System Settings -> Battery, and Menu Bar Battery
// reflect real host battery/AC status on laptops and clean AC power on desktops.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <string.h>

extern "C" unsigned long linux64_hook;

namespace {

constexpr unsigned long kLinux64CallPowerRead = 833UL;
constexpr uint32_t kPollMs = 5000;

struct XnuPowerInfo {
  uint32_t ac_online;
  uint32_t battery_present;
  uint32_t charging;
  uint32_t charged;
  uint32_t capacity_pct;
  uint32_t current_mah;
  uint32_t max_mah;
  uint32_t voltage_mv;
  int32_t amperage_ma;
  uint32_t cycle_count;
  int32_t time_remaining_min;
  uint32_t adapter_watts;
};

__attribute__((noinline)) bool readHostPower(XnuPowerInfo *out)
{
  unsigned long hook = linux64_hook;
  if (!hook || !out)
    return false;
  memset(out, 0, sizeof(*out));
  out->ac_online = 1;
  out->adapter_watts = 85;
  using HookFn = unsigned long (*)(unsigned long, unsigned long, unsigned long);
  reinterpret_cast<HookFn>(hook)(kLinux64CallPowerRead, reinterpret_cast<unsigned long>(out), 0);
  return true;
}

}  // namespace

class XnuPowerSource : public IOPMPowerSource {
  OSDeclareDefaultStructors(XnuPowerSource)

  const OSSymbol *fFullyChargedSym = nullptr;
  const OSSymbol *fAdapterDetailsSym = nullptr;
  const OSSymbol *fManufSym = nullptr;
  const OSSymbol *fModelSym = nullptr;

public:
  bool init() override;
  void free() override;
  void applyInfo(const XnuPowerInfo &info);
};

class XnuPower : public IOService {
  OSDeclareDefaultStructors(XnuPower)

  XnuPowerSource *fSource = nullptr;
  IOWorkLoop *fWorkLoop = nullptr;
  IOTimerEventSource *fTimer = nullptr;

  static void timerFired(OSObject *owner, IOTimerEventSource *sender);
  void pollOnce();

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

void XnuPowerSource::applyInfo(const XnuPowerInfo &info)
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

void XnuPower::timerFired(OSObject *owner, IOTimerEventSource *sender)
{
  if (auto *self = OSDynamicCast(XnuPower, owner)) {
    self->pollOnce();
    if (sender)
      sender->setTimeoutMS(kPollMs);
  }
}

void XnuPower::pollOnce()
{
  XnuPowerInfo info;
  if (fSource && readHostPower(&info))
    fSource->applyInfo(info);
}

bool XnuPower::start(IOService *provider)
{
  if (!IOService::start(provider))
    return false;

  XnuPowerInfo info;
  if (!readHostPower(&info))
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
  fSource->applyInfo(info);
  fSource->registerService();

  fWorkLoop = IOWorkLoop::workLoop();
  if (fWorkLoop) {
    fTimer = IOTimerEventSource::timerEventSource(this, timerFired);
    if (fTimer) {
      fWorkLoop->addEventSource(fTimer);
      fTimer->setTimeoutMS(kPollMs);
    }
  }
  registerService();
  IOLog("XnuPower: IOPMPowerSource ready (ac=%u, battery=%u, pct=%u%%, charging=%u)\n",
        info.ac_online, info.battery_present, info.capacity_pct, info.charging);
  return true;
}

void XnuPower::stop(IOService *provider)
{
  if (fTimer) {
    fTimer->cancelTimeout();
    if (fWorkLoop)
      fWorkLoop->removeEventSource(fTimer);
    OSSafeReleaseNULL(fTimer);
  }
  OSSafeReleaseNULL(fWorkLoop);
  if (fSource) {
    fSource->detach(this);
    OSSafeReleaseNULL(fSource);
  }
  IOService::stop(provider);
}

void XnuPower::free()
{
  OSSafeReleaseNULL(fTimer);
  OSSafeReleaseNULL(fWorkLoop);
  OSSafeReleaseNULL(fSource);
  IOService::free();
}

extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
