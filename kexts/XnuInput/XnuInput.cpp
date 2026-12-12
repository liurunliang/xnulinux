// SPDX-License-Identifier: BSD-2-Clause-Patent
// XnuInput: keyboard, absolute tablet, relative mouse, and Consumer Control media keys
// for hosted macOS, as IOHIDDevices whose reports IOHIDFamily turns into native macOS events.
// Follows DroidVMInput of Droid-VM/macOS-DroidVM (overlay/kext/DroidVMInput/DroidVMInput.cpp,
// BSD-2-Clause-Patent), extended with:
//   - Relative USB Mouse (5 buttons + rel X/Y + vertical & horizontal AC Pan wheel)
//   - HID Consumer Control (Volume Up/Down/Mute, Play/Pause, Next/Prev, Brightness Up/Down, Stop, Eject, Search)
//   - Horizontal scroll (AC Pan) on both tablet and relative mouse
//   - Admin-only XnuInputUserClient key ring for pre-login desktop shells
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <kern/thread.h>
#include <linux64/linux64_abi.h>

extern "C" {
long linux64_input_read(void *buffer, unsigned long size);
int linux64_bus_present(void);
typedef void (*linux64_event_handler_t)(unsigned int events, void *arg);
int linux64_event_register(unsigned int bit, linux64_event_handler_t handler, void *arg);
void linux64_event_unregister(unsigned int bit);
}

namespace {

enum : uint16_t { evSyn = 0, evKey = 1, evRel = 2, evAbs = 3, synReport = 0 };
enum : uint16_t {
  relX = 0x00, relY = 0x01, relHWheel = 0x06, relWheel = 0x08,
  absX = 0x00, absY = 0x01,
  btnLeft = 0x110, btnRight = 0x111, btnMiddle = 0x112, btnSide = 0x113, btnExtra = 0x114,
  keyMute = 113, keyVolDown = 114, keyVolUp = 115,
  keyEject = 161, keyNextSong = 163, keyPlayPause = 164, keyPrevSong = 165, keyStopCd = 166,
  keySearch = 217, keyBrightDown = 224, keyBrightUp = 225,
};
enum class Kind : uint8_t { keyboard, tablet, mouse, consumer };
constexpr unsigned fastPollMs = 1, idlePollMs = 8, fastPollTicks = 500;

// usb_kbd_keycode of Linux (drivers/hid/usbhid/usbkbd.c): HID usage -> Linux key code; inverted at start (DroidVMInput's table).
// Note: Mute/VolUp/VolDown (113/114/115) and media/brightness keys are handled by Consumer Control below.
const uint8_t hidToLinux[256] = {
    0,  0,  0,  0, 30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38,
   50, 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44,  2,  3,
    4,  5,  6,  7,  8,  9, 10, 11, 28,  1, 14, 15, 57, 12, 13, 26,
   27, 43, 43, 39, 40, 41, 51, 52, 53, 58, 59, 60, 61, 62, 63, 64,
   65, 66, 67, 68, 87, 88, 99, 70,119,110,102,104,111,107,109,106,
  105,108,103, 69, 98, 55, 74, 78, 96, 79, 80, 81, 75, 76, 77, 71,
   72, 73, 82, 83, 86,127,116,117,183,184,185,186,187,188,189,190,
  191,192,193,194,134,138,130,132,128,129,131,137,133,135,136,  0,
    0,  0,  0,  0,  0,121,  0, 89, 93,124, 92, 94, 95,  0,  0,  0,
  122,123, 90, 91, 85,  0,  0,  0,  0,  0,  0,  0,111,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
   29, 42, 56,125, 97, 54,100,126,  0,  0,  0,  0,  0,  0,  0,  0,
  150,158,159,128,136,177,178,176,142,152,173,140,
};
uint8_t linuxToHid[256];

uint16_t consumerBitForKey(uint16_t code)
{
  switch (code) {
  case keyVolUp:      return 1U << 0;
  case keyVolDown:    return 1U << 1;
  case keyMute:       return 1U << 2;
  case keyPlayPause:  return 1U << 3;
  case keyNextSong:   return 1U << 4;
  case keyPrevSong:   return 1U << 5;
  case keyBrightUp:   return 1U << 6;
  case keyBrightDown: return 1U << 7;
  case keyStopCd:     return 1U << 8;
  case keyEject:      return 1U << 9;
  case keySearch:     return 1U << 10;
  default:            return 0;
  }
}

// QEMU hw/input/hid.c / dev-hid.c report descriptors (as DroidVMInput).
const uint8_t keyboardDescriptor[] = {
  0x05, 0x01, 0x09, 0x06, 0xa1, 0x01,
  0x75, 0x01, 0x95, 0x08, 0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01, 0x81, 0x02,
  0x95, 0x01, 0x75, 0x08, 0x81, 0x01,
  0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02,
  0x95, 0x01, 0x75, 0x03, 0x91, 0x01,
  0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x26, 0xff, 0x00, 0x05, 0x07, 0x19, 0x00, 0x2a, 0xff, 0x00, 0x81, 0x00,
  0xc0,
};

const uint8_t tabletDescriptor[] = {
  0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00,
  0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02,
  0x95, 0x01, 0x75, 0x05, 0x81, 0x01,
  0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x00, 0x26, 0xff, 0x7f, 0x35, 0x00, 0x46, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x02,
  0x81, 0x02,
  0x05, 0x01, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x35, 0x00, 0x45, 0x00, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
  0x05, 0x0c, 0x0a, 0x38, 0x02, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
  0xc0, 0xc0,
};

// Standard relative USB mouse (5 buttons + rel X/Y + vertical wheel + AC Pan horizontal wheel = 5 bytes).
const uint8_t mouseDescriptor[] = {
  0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00,
  0x05, 0x09, 0x19, 0x01, 0x29, 0x05, 0x15, 0x00, 0x25, 0x01, 0x95, 0x05, 0x75, 0x01, 0x81, 0x02,
  0x95, 0x01, 0x75, 0x03, 0x81, 0x01,
  0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x03, 0x81, 0x06,
  0x05, 0x0c, 0x0a, 0x38, 0x02, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
  0xc0, 0xc0,
};

// Consumer Control media & brightness keys (11 bits + 5 padding bits = 2 bytes).
const uint8_t consumerDescriptor[] = {
  0x05, 0x0c,        // Usage Page (Consumer)
  0x09, 0x01,        // Usage (Consumer Control)
  0xa1, 0x01,        // Collection (Application)
  0x15, 0x00,        //   Logical Minimum (0)
  0x25, 0x01,        //   Logical Maximum (1)
  0x75, 0x01,        //   Report Size (1)
  0x95, 0x0b,        //   Report Count (11)
  0x09, 0xe9,        //   Volume Increment
  0x09, 0xea,        //   Volume Decrement
  0x09, 0xe2,        //   Mute
  0x09, 0xcd,        //   Play/Pause
  0x09, 0xb5,        //   Scan Next Track
  0x09, 0xb6,        //   Scan Previous Track
  0x09, 0x6f,        //   Display Brightness Increment
  0x09, 0x70,        //   Display Brightness Decrement
  0x09, 0xb7,        //   Stop
  0x09, 0xb8,        //   Eject
  0x0a, 0x21, 0x02,  //   AC Search
  0x81, 0x02,        //   Input (Data,Var,Abs)
  0x75, 0x05,        //   Report Size (5)
  0x95, 0x01,        //   Report Count (1)
  0x81, 0x01,        //   Input (Const,Array,Abs)
  0xc0,              // End Collection
};

struct Event { uint16_t type, code; int32_t value; };
static_assert(sizeof(Event) == 8, "evdev record");

int8_t clamp8(int32_t v) { return static_cast<int8_t>(v < -127 ? -127 : v > 127 ? 127 : v); }
uint16_t clamp15(int32_t v) { return static_cast<uint16_t>(v < 0 ? 0 : v > 0x7fff ? 0x7fff : v); }

}  // namespace

class XnuHIDDevice : public IOHIDDevice {
  OSDeclareDefaultStructors(XnuHIDDevice)

public:
  Kind fKind = Kind::keyboard;

  IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
  OSString *newTransportString() const override { return OSString::withCString("Virtual"); }
  OSString *newManufacturerString() const override { return OSString::withCString("xnulinux"); }
  OSString *newProductString() const override
  {
    switch (fKind) {
    case Kind::keyboard: return OSString::withCString("xnulinux Keyboard");
    case Kind::tablet:   return OSString::withCString("xnulinux Tablet");
    case Kind::mouse:    return OSString::withCString("xnulinux Mouse");
    case Kind::consumer: return OSString::withCString("xnulinux Media Keys");
    }
    return OSString::withCString("xnulinux HID");
  }
  OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(0x1209, 32); }
  OSNumber *newProductIDNumber() const override
  {
    switch (fKind) {
    case Kind::keyboard: return OSNumber::withNumber(0x5801, 32);
    case Kind::tablet:   return OSNumber::withNumber(0x5802, 32);
    case Kind::mouse:    return OSNumber::withNumber(0x5803, 32);
    case Kind::consumer: return OSNumber::withNumber(0x5804, 32);
    }
    return OSNumber::withNumber(0x5800, 32);
  }
  OSNumber *newLocationIDNumber() const override
  {
    switch (fKind) {
    case Kind::keyboard: return OSNumber::withNumber(0x58550001, 32);
    case Kind::tablet:   return OSNumber::withNumber(0x58550002, 32);
    case Kind::mouse:    return OSNumber::withNumber(0x58550003, 32);
    case Kind::consumer: return OSNumber::withNumber(0x58550004, 32);
    }
    return OSNumber::withNumber(0x58550000, 32);
  }
  OSNumber *newPrimaryUsagePageNumber() const override
  {
    return OSNumber::withNumber(fKind == Kind::consumer ? kHIDPage_Consumer : kHIDPage_GenericDesktop, 32);
  }
  OSNumber *newPrimaryUsageNumber() const override
  {
    switch (fKind) {
    case Kind::keyboard: return OSNumber::withNumber(kHIDUsage_GD_Keyboard, 32);
    case Kind::tablet:
    case Kind::mouse:    return OSNumber::withNumber(kHIDUsage_GD_Mouse, 32);
    case Kind::consumer: return OSNumber::withNumber(kHIDUsage_Csmr_ConsumerControl, 32);
    }
    return OSNumber::withNumber(kHIDUsage_GD_Mouse, 32);
  }
};

OSDefineMetaClassAndStructors(XnuHIDDevice, IOHIDDevice)

IOReturn XnuHIDDevice::newReportDescriptor(IOMemoryDescriptor **descriptor) const
{
  const uint8_t *bytes = keyboardDescriptor;
  size_t length = sizeof(keyboardDescriptor);
  if (fKind == Kind::tablet) {
    bytes = tabletDescriptor;
    length = sizeof(tabletDescriptor);
  } else if (fKind == Kind::mouse) {
    bytes = mouseDescriptor;
    length = sizeof(mouseDescriptor);
  } else if (fKind == Kind::consumer) {
    bytes = consumerDescriptor;
    length = sizeof(consumerDescriptor);
  }
  *descriptor = IOBufferMemoryDescriptor::withBytes(bytes, length, kIODirectionNone);
  return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
}

class XnuInput : public IOService {
  OSDeclareDefaultStructors(XnuInput)

  XnuHIDDevice *fKeyboard = nullptr, *fTablet = nullptr, *fMouse = nullptr, *fConsumer = nullptr;
  uint8_t fModifiers = 0, fKeys[6] = {}, fLastKeyboard[8] = {};
  uint16_t fConsumerBits = 0, fLastConsumerBits = 0;
  int32_t fX = 0, fY = 0, fRelX = 0, fRelY = 0, fWheel = 0, fHWheel = 0;
  uint8_t fButtons = 0, fLastTablet[7] = {}, fLastMouseBtns = 0;
  bool fFirstTablet = true;
  bool fLastPointerRel = false;
  Event fEvents[64];

  IOLock *fKeyLock = nullptr;
  IOLock *fDrainLock = nullptr;
  bool fEventDriven = false;
  bool fDirty = false;
  bool fButtonsOrKeysDirty = false;
  IOBufferMemoryDescriptor *fKbdReport = nullptr;
  IOBufferMemoryDescriptor *fCsmrReport = nullptr;
  IOBufferMemoryDescriptor *fMouseReport = nullptr;
  IOBufferMemoryDescriptor *fTabletReport = nullptr;
  static constexpr uint32_t kKeyRingSize = 128;
  uint64_t fKeyRing[kKeyRingSize] = {};
  uint32_t fKeyHead = 0, fKeyTail = 0;

  XnuHIDDevice *makeDevice(Kind kind);
  void emitReport(XnuHIDDevice *device, IOBufferMemoryDescriptor *desc, const void *data, size_t len);
  void flushPending();
  void event(const Event &e, bool batchMode = false);
  void report();
  void pushKey(uint16_t code, uint32_t value);
  void drainEvents();
  static void onInputEvent(unsigned int events, void *self);
  static void pollThread(void *self, wait_result_t);

public:
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  void free() override;
  uint32_t popKeys(uint64_t *out, uint32_t maxCount);
};

class XnuInputUserClient : public IOUserClient {
  OSDeclareDefaultStructors(XnuInputUserClient)
  XnuInput *fProvider = nullptr;

public:
  bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override;
  bool start(IOService *provider) override;
  IOReturn clientClose() override;
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                          IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;
};

OSDefineMetaClassAndStructors(XnuInput, IOService)
OSDefineMetaClassAndStructors(XnuInputUserClient, IOUserClient)

bool XnuInputUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
  if (!IOUserClient::initWithTask(owningTask, securityID, type))
    return false;
  return clientHasPrivilege(owningTask, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
}

bool XnuInputUserClient::start(IOService *provider)
{
  if (!IOUserClient::start(provider))
    return false;
  fProvider = OSDynamicCast(XnuInput, provider);
  return fProvider != nullptr;
}

IOReturn XnuInputUserClient::clientClose()
{
  terminate();
  return kIOReturnSuccess;
}

IOReturn XnuInputUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                                            IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
  (void)dispatch;
  (void)target;
  (void)reference;
  if (selector != 0 || !fProvider || !arguments || !arguments->scalarOutput)
    return kIOReturnBadArgument;
  uint32_t maxCount = arguments->scalarOutputCount;
  if (maxCount > 16)
    maxCount = 16;
  arguments->scalarOutputCount = fProvider->popKeys(arguments->scalarOutput, maxCount);
  return kIOReturnSuccess;
}

void XnuInput::stop(IOService *provider)
{
  if (fEventDriven) {
    linux64_event_unregister(LINUX64_EVENT_BIT_INPUT);
    fEventDriven = false;
  }
  IOService::stop(provider);
}

void XnuInput::free()
{
  if (fEventDriven) {
    linux64_event_unregister(LINUX64_EVENT_BIT_INPUT);
    fEventDriven = false;
  }
  if (fTabletReport) {
    fTabletReport->release();
    fTabletReport = nullptr;
  }
  if (fMouseReport) {
    fMouseReport->release();
    fMouseReport = nullptr;
  }
  if (fCsmrReport) {
    fCsmrReport->release();
    fCsmrReport = nullptr;
  }
  if (fKbdReport) {
    fKbdReport->release();
    fKbdReport = nullptr;
  }
  if (fDrainLock) {
    IOLockFree(fDrainLock);
    fDrainLock = nullptr;
  }
  if (fKeyLock) {
    IOLockFree(fKeyLock);
    fKeyLock = nullptr;
  }
  IOService::free();
}

void XnuInput::pushKey(uint16_t code, uint32_t value)
{
  if (!fKeyLock)
    return;
  IOLockLock(fKeyLock);
  uint32_t next = (fKeyHead + 1) % kKeyRingSize;
  if (next == fKeyTail)
    fKeyTail = (fKeyTail + 1) % kKeyRingSize;
  fKeyRing[fKeyHead] = (static_cast<uint64_t>(code) << 32) | (value ? 1ULL : 0ULL);
  fKeyHead = next;
  IOLockUnlock(fKeyLock);
}

uint32_t XnuInput::popKeys(uint64_t *out, uint32_t maxCount)
{
  if (!fKeyLock || !out || !maxCount)
    return 0;
  uint32_t n = 0;
  IOLockLock(fKeyLock);
  while (n < maxCount && fKeyTail != fKeyHead) {
    out[n++] = fKeyRing[fKeyTail];
    fKeyTail = (fKeyTail + 1) % kKeyRingSize;
  }
  IOLockUnlock(fKeyLock);
  return n;
}

XnuHIDDevice *XnuInput::makeDevice(Kind kind)
{
  XnuHIDDevice *device = OSTypeAlloc(XnuHIDDevice);
  if (!device)
    return nullptr;
  device->fKind = kind;
  if (!device->init(nullptr) || !device->attach(this)) {
    device->release();
    return nullptr;
  }
  if (!device->start(this)) {
    device->detach(this);
    device->release();
    return nullptr;
  }
  return device;
}

bool XnuInput::start(IOService *provider)
{
  if (!IOService::start(provider))
    return false;
  for (unsigned usage = 0; usage < 256; usage++)
    if (hidToLinux[usage] && !linuxToHid[hidToLinux[usage]])
      linuxToHid[hidToLinux[usage]] = static_cast<uint8_t>(usage);
  fKeyLock = IOLockAlloc();
  fDrainLock = IOLockAlloc();
  fKbdReport = IOBufferMemoryDescriptor::withCapacity(8, kIODirectionNone);
  fCsmrReport = IOBufferMemoryDescriptor::withCapacity(2, kIODirectionNone);
  fMouseReport = IOBufferMemoryDescriptor::withCapacity(5, kIODirectionNone);
  fTabletReport = IOBufferMemoryDescriptor::withCapacity(7, kIODirectionNone);
  fKeyboard = makeDevice(Kind::keyboard);
  fTablet = makeDevice(Kind::tablet);
  fMouse = makeDevice(Kind::mouse);
  fConsumer = makeDevice(Kind::consumer);
  if (!fKeyLock || !fDrainLock || !fKbdReport || !fCsmrReport || !fMouseReport || !fTabletReport ||
      !fKeyboard || !fTablet || !fMouse || !fConsumer) {
    IOLog("XnuInput: cannot start HID devices (kbd %p, tab %p, mouse %p, csmr %p)\n",
          fKeyboard, fTablet, fMouse, fConsumer);
    return false;
  }
  setProperty("IOUserClientClass", "XnuInputUserClient");
  registerService();

  if (linux64_bus_present() &&
      linux64_event_register(LINUX64_EVENT_BIT_INPUT, &XnuInput::onInputEvent, this) == 0) {
    fEventDriven = true;
    drainEvents();
    IOLog("XnuInput: keyboard, tablet, relative mouse, and media keys ready (event-driven, zero polling)\n");
    return true;
  }

  thread_t thread;
  if (kernel_thread_start(pollThread, this, &thread) != KERN_SUCCESS)
    return false;
  thread_deallocate(thread);
  IOLog("XnuInput: keyboard, tablet, relative mouse, and media keys ready (poll fallback)\n");
  return true;
}

void XnuInput::emitReport(XnuHIDDevice *device, IOBufferMemoryDescriptor *desc, const void *data, size_t len)
{
  if (!device || !desc || !data || len == 0)
    return;
  desc->setLength(len);
  void *buf = desc->getBytesNoCopy();
  if (!buf)
    return;
  memcpy(buf, data, len);
  device->handleReport(desc);
}

void XnuInput::flushPending()
{
  if (!fDirty)
    return;
  fDirty = false;
  fButtonsOrKeysDirty = false;
  report();
  for (int i = 0; i < 3 && (fRelX || fRelY || fWheel || fHWheel); i++)
    report();
}

void XnuInput::event(const Event &e, bool batchMode)
{
  if (e.type == evSyn) {
    if (e.code == synReport && !batchMode) {
      fDirty = true;
      flushPending();
    }
    return;
  }
  if (e.type == evKey && e.code < 0x100) {
    if (e.value == 2)   // autorepeat: macOS repeats on its own
      return;
    if (batchMode && fButtonsOrKeysDirty)
      flushPending();
    uint16_t cbit = consumerBitForKey(e.code);
    if (cbit) {
      fConsumerBits = e.value ? static_cast<uint16_t>(fConsumerBits | cbit)
                              : static_cast<uint16_t>(fConsumerBits & ~cbit);
      fDirty = true;
      fButtonsOrKeysDirty = true;
      return;
    }
    pushKey(e.code, static_cast<uint32_t>(e.value));
    uint8_t usage = linuxToHid[e.code];
    if (usage >= 0xe0) {
      uint8_t mask = static_cast<uint8_t>(1 << (usage - 0xe0));
      fModifiers = e.value ? fModifiers | mask : fModifiers & ~mask;
    } else if (usage) {
      for (auto &key : fKeys)
        if (key == usage)
          key = 0;
      for (auto &key : fKeys)
        if (e.value && !key) {
          key = usage;
          break;
        }
    }
    fDirty = true;
    fButtonsOrKeysDirty = true;
  } else if (e.type == evKey) {
    uint8_t mask = 0;
    if (e.code == btnLeft) mask = 1;
    else if (e.code == btnRight) mask = 2;
    else if (e.code == btnMiddle) mask = 4;
    else if (e.code == btnSide) mask = 8;
    else if (e.code == btnExtra) mask = 16;
    if (mask) {
      if (batchMode && fButtonsOrKeysDirty)
        flushPending();
      fButtons = e.value ? fButtons | mask : fButtons & ~mask;
      fDirty = true;
      fButtonsOrKeysDirty = true;
    }
  } else if (e.type == evAbs) {
    if (batchMode && fDirty && fLastPointerRel)
      flushPending();
    if (e.code == absX) {
      fX = e.value;
      fLastPointerRel = false;
      fDirty = true;
    } else if (e.code == absY) {
      fY = e.value;
      fLastPointerRel = false;
      fDirty = true;
    }
  } else if (e.type == evRel) {
    if (e.code == relX || e.code == relY) {
      if (batchMode && fDirty && !fLastPointerRel)
        flushPending();
      if (e.code == relX)
        fRelX += e.value;
      else
        fRelY += e.value;
      fLastPointerRel = true;
      fDirty = true;
    } else if (e.code == relWheel) {
      fWheel += e.value;
      fDirty = true;
    } else if (e.code == relHWheel) {
      fHWheel += e.value;
      fDirty = true;
    }
  }
}

// At the end of a frame: emit HID reports for each device whose state changed.
void XnuInput::report()
{
  uint8_t keyboard[8] = {fModifiers, 0};
  memcpy(keyboard + 2, fKeys, sizeof(fKeys));
  if (memcmp(keyboard, fLastKeyboard, sizeof(keyboard))) {
    memcpy(fLastKeyboard, keyboard, sizeof(keyboard));
    emitReport(fKeyboard, fKbdReport, keyboard, sizeof(keyboard));
  }

  if (fConsumerBits != fLastConsumerBits) {
    fLastConsumerBits = fConsumerBits;
    uint8_t csmr[2] = {
      static_cast<uint8_t>(fConsumerBits & 0xffU),
      static_cast<uint8_t>((fConsumerBits >> 8) & 0xffU),
    };
    emitReport(fConsumer, fCsmrReport, csmr, sizeof(csmr));
  }

  int8_t wheel = clamp8(fWheel);
  int8_t hwheel = clamp8(fHWheel);
  fWheel -= wheel;
  fHWheel -= hwheel;

  if (fLastPointerRel) {
    int8_t dx = clamp8(fRelX);
    int8_t dy = clamp8(fRelY);
    fRelX -= dx;
    fRelY -= dy;
    uint8_t mouseBtns = static_cast<uint8_t>(fButtons & 0x1fU);
    if (dx || dy || wheel || hwheel || mouseBtns != fLastMouseBtns) {
      fLastMouseBtns = mouseBtns;
      uint8_t mouse[5] = {
        mouseBtns,
        static_cast<uint8_t>(dx),
        static_cast<uint8_t>(dy),
        static_cast<uint8_t>(wheel),
        static_cast<uint8_t>(hwheel),
      };
      emitReport(fMouse, fMouseReport, mouse, sizeof(mouse));
    }
  } else {
    uint16_t x = clamp15(fX), y = clamp15(fY);
    uint8_t tabBtns = static_cast<uint8_t>(fButtons & 0x07U);
    uint8_t tablet[7] = {
      tabBtns,
      static_cast<uint8_t>(x), static_cast<uint8_t>(x >> 8),
      static_cast<uint8_t>(y), static_cast<uint8_t>(y >> 8),
      static_cast<uint8_t>(wheel), static_cast<uint8_t>(hwheel),
    };
    if (fFirstTablet || wheel || hwheel || memcmp(tablet, fLastTablet, sizeof(tablet))) {
      fFirstTablet = false;
      memcpy(fLastTablet, tablet, sizeof(tablet));
      emitReport(fTablet, fTabletReport, tablet, sizeof(tablet));
    }
  }
}

void XnuInput::drainEvents()
{
  if (!fDrainLock)
    return;
  IOLockLock(fDrainLock);
  for (unsigned iter = 0; iter < 64; iter++) {
    long bytes = linux64_input_read(fEvents, sizeof(fEvents));
    if (bytes < 8)
      break;
    for (long i = 0; i + 8 <= bytes; i += 8)
      event(fEvents[i / 8], true);
    if (bytes < static_cast<long>(sizeof(fEvents)))
      break;
  }
  flushPending();
  IOLockUnlock(fDrainLock);
}

void XnuInput::onInputEvent(unsigned int /*events*/, void *self)
{
  if (auto *input = static_cast<XnuInput *>(self))
    input->drainEvents();
}

void XnuInput::pollThread(void *self, wait_result_t)
{
  constexpr long kHostENoDev = -19; // Linux's ENODEV (no host input source)
  XnuInput *input = static_cast<XnuInput *>(self);
  for (unsigned quiet = fastPollTicks;;) {
    long bytes = linux64_input_read(input->fEvents, sizeof(input->fEvents));
    if (bytes == kHostENoDev) {
      IOLog("XnuInput: no host input source; polling stopped\n");
      return;
    }
    for (long i = 0; i + 8 <= bytes; i += 8)
      input->event(input->fEvents[i / 8], true);
    if (bytes >= 8) {
      quiet = 0;
      if (bytes >= static_cast<long>(sizeof(input->fEvents)))
        continue;
    } else if (quiet < fastPollTicks) {
      ++quiet;
    }
    input->flushPending();
    IOSleep(quiet < fastPollTicks ? fastPollMs : idlePollMs);
  }
}

// Module start/stop for the collection's kext entry; the driver starts through IOKit matching.
#include <mach/kmod.h>
extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
