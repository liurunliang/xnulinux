// SPDX-License-Identifier: APSL-2.0
// XnuDisk: the hosted macOS's internal disk, a block storage device whose blocks are a file on the Linux side.
//
// The file is a whole disk as macOS makes one: a GUID partition table and an APFS container (System and Data volumes),
// built on a macOS host with Apple's own tools (scripts/mk-macvm-disk.sh). IOStorageFamily's IOBlockStorageDriver takes
// this device, publishes its media, the GUID partition scheme finds the container partition and APFS mounts its volumes,
// as on a Mac's internal SSD. I/O goes through the host: xnu.ko disk=, LINUX64_CALL_DISK_RW and _SIZE in
// bsd/kern/linux64_host.c, done synchronously through a bounce buffer (the host reads and writes the file in Linux context).
// IOBlockStorageDevice.h declares some of its virtual methods (doLockUnlockMedia, reportLockability,
// reportPollRequirements, doDiscard) only under TARGET_OS_OSX; the collection's IOStorageFamily is the macOS one, so
// without it this class's vtable is three slots short of the family's and the family's calls land on the wrong methods
// (a PAC failure at the first, reportRemovability, from IOBlockStorageDriver::handleStart).
#include <TargetConditionals.h>
#undef TARGET_OS_OSX
#define TARGET_OS_OSX 1
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOBlockStorageDriver.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <kern/thread.h>

extern "C" uint64_t linux64_disk_size(void);
extern "C" long linux64_disk_rw(int write, void *buffer, unsigned long length, unsigned long offset);
extern "C" long linux64_disk_sync(void);
extern "C" unsigned long linux64_hook;

namespace {
constexpr UInt64 kBlockSize = 512;          // the partition table's LBA size as the host tools wrote it
constexpr IOByteCount kBounce = 1024 * 1024; // the largest piece one upcall moves
constexpr unsigned long kLinux64CallExtDiskState = 836UL;
constexpr unsigned long kLinux64CallExtDiskRw = 837UL;
constexpr unsigned long kLinux64CallExtDiskSync = 838UL;
constexpr unsigned long kLinux64CallExtDiskEject = 839UL;
constexpr unsigned long kLinux64CallDiskDiscard = 842UL;
constexpr unsigned long kLinux64CallExtDiskDiscard = 843UL;

struct ExtDiskState {
    uint64_t size;
    uint32_t present;
    uint32_t generation;
    uint32_t readonly;
    uint32_t reserved;
};

// Must match struct linux64_rw_req (xnu-patches/include/linux64_abi.h).
struct ExtDiskRwReq {
    uint64_t write;
    uint64_t off;
    uint64_t len;
    void *buf;
    int64_t result;
};

__attribute__((noinline)) void discardHostDisk(uint64_t off, uint64_t len)
{
    unsigned long hook = linux64_hook;
    if (!hook || !len)
        return;
    using HookFn = unsigned long (*)(unsigned long, unsigned long, unsigned long);
    reinterpret_cast<HookFn>(hook)(kLinux64CallDiskDiscard, static_cast<unsigned long>(off), static_cast<unsigned long>(len));
}

__attribute__((noinline)) void discardExtDisk(uint64_t off, uint64_t len)
{
    unsigned long hook = linux64_hook;
    if (!hook || !len)
        return;
    using HookFn = unsigned long (*)(unsigned long, unsigned long, unsigned long);
    reinterpret_cast<HookFn>(hook)(kLinux64CallExtDiskDiscard, static_cast<unsigned long>(off), static_cast<unsigned long>(len));
}

__attribute__((noinline)) bool queryExtDisk(ExtDiskState *st)
{
    unsigned long hook = linux64_hook;
    if (!hook || !st)
        return false;
    memset(st, 0, sizeof(*st));
    using HookFn = unsigned long (*)(unsigned long, unsigned long, unsigned long);
    reinterpret_cast<HookFn>(hook)(kLinux64CallExtDiskState, reinterpret_cast<unsigned long>(st), 0);
    return true;
}

__attribute__((noinline)) long rwExtDisk(int write, void *buf, unsigned long len, uint64_t off)
{
    unsigned long hook = linux64_hook;
    if (!hook)
        return -6;
    ExtDiskRwReq q = { static_cast<uint64_t>(write ? 1 : 0), off, len, buf, -6 };
    using HookFn = unsigned long (*)(unsigned long, unsigned long, unsigned long);
    reinterpret_cast<HookFn>(hook)(kLinux64CallExtDiskRw, reinterpret_cast<unsigned long>(&q), 0);
    return static_cast<long>(q.result);
}

__attribute__((noinline)) long syncExtDisk()
{
    unsigned long hook = linux64_hook;
    if (!hook)
        return -6;
    int64_t r = -6;
    using HookFn = unsigned long (*)(unsigned long, unsigned long, unsigned long);
    reinterpret_cast<HookFn>(hook)(kLinux64CallExtDiskSync, reinterpret_cast<unsigned long>(&r), 0);
    return static_cast<long>(r);
}

__attribute__((noinline)) void ejectExtDisk()
{
    unsigned long hook = linux64_hook;
    if (!hook)
        return;
    using HookFn = unsigned long (*)(unsigned long, unsigned long, unsigned long);
    reinterpret_cast<HookFn>(hook)(kLinux64CallExtDiskEject, 0, 0);
}
}

class XnuDisk : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(XnuDisk)
    UInt64 fBlocks = 0, fBlockSize = kBlockSize;
    IOLock *fLock = nullptr;
    uint8_t *fBounce = nullptr;
    char fVendor[8] = "Apple", fProduct[24] = "xnulinux Disk", fRevision[8] = "1.0", fInfo[4] = "";

public:
    bool start(IOService *provider) override;
    static void publishAfterBSD(void *self, wait_result_t);
    void free() override;
    IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
    IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
    UInt32 doGetFormatCapacities(UInt64 *capacities, UInt32 max) const override
    {
        if (capacities && max)
            capacities[0] = fBlocks * fBlockSize;
        return 1;
    }
    char *getVendorString() override { return fVendor; }
    char *getProductString() override { return fProduct; }
    char *getRevisionString() override { return fRevision; }
    char *getAdditionalDeviceInfoString() override { return fInfo; }
    IOReturn reportBlockSize(UInt64 *size) override { *size = fBlockSize; return kIOReturnSuccess; }
    IOReturn reportEjectability(bool *ejectable) override { *ejectable = false; return kIOReturnSuccess; }
    IOReturn reportMaxValidBlock(UInt64 *block) override { *block = fBlocks - 1; return kIOReturnSuccess; }
    IOReturn reportMediaState(bool *present, bool *changed) override
    {
        *present = true;
        if (changed)
            *changed = false;
        return kIOReturnSuccess;
    }
    IOReturn reportRemovability(bool *removable) override { *removable = false; return kIOReturnSuccess; }
    IOReturn reportWriteProtection(bool *protect) override { *protect = false; return kIOReturnSuccess; }
    IOReturn getWriteCacheState(bool *enabled) override { *enabled = false; return kIOReturnSuccess; }
    IOReturn setWriteCacheState(bool) override { return kIOReturnSuccess; }
    IOReturn doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions) override
    {
        long r = linux64_disk_sync();
        if (r < 0) {
            IOLog("XnuDisk: synchronize failed (%ld)\n", r);
            return kIOReturnIOError;
        }
        return kIOReturnSuccess;
    }
    IOReturn doDiscard(UInt64 block, UInt64 nblks) override
    {
        if (block + nblks > fBlocks)
            return kIOReturnBadArgument;
        if (nblks)
            discardHostDisk(block * fBlockSize, nblks * fBlockSize);
        return kIOReturnSuccess;
    }
    IOReturn doUnmap(IOBlockStorageDeviceExtent *extents, UInt32 extentsCount, IOStorageUnmapOptions) override
    {
        if (!extents)
            return kIOReturnBadArgument;
        for (UInt32 i = 0; i < extentsCount; i++) {
            UInt64 blk = extents[i].blockStart;
            UInt64 cnt = extents[i].blockCount;
            if (blk < fBlocks && cnt > 0) {
                if (blk + cnt > fBlocks)
                    cnt = fBlocks - blk;
                discardHostDisk(blk * fBlockSize, cnt * fBlockSize);
            }
        }
        return kIOReturnSuccess;
    }
    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks, IOStorageAttributes *attributes,
                              IOStorageCompletion *completion) override;
};

OSDefineMetaClassAndStructors(XnuDisk, IOBlockStorageDevice)

bool XnuDisk::start(IOService *provider)
{
    UInt64 bytes = linux64_disk_size();
    if (bytes < 2 * 4096 || !IOBlockStorageDevice::start(provider))
        return false;
    fLock = IOLockAlloc();
    fBounce = (uint8_t *)IOMallocData(kBounce);
    if (!fLock || !fBounce)
        return false;
    // ... or 4096, when the GPT header (LBA 1) is at byte 4096 and not at 512
    if (linux64_disk_rw(0, fBounce, 8, 4096) == 8 && !memcmp(fBounce, "EFI PART", 8) &&
        !(linux64_disk_rw(0, fBounce, 8, 512) == 8 && !memcmp(fBounce, "EFI PART", 8)))
        fBlockSize = 4096;
    fBlocks = bytes / fBlockSize;
    // an internal disk, as the Mac's own: APFS and the system treat the container on it as the boot disk's
    OSDictionary *protocol = OSDictionary::withCapacity(2);
    OSDictionary *device = OSDictionary::withCapacity(3);
    OSDictionary *features = OSDictionary::withCapacity(1);
    if (protocol && device && features) {
        OSString *virt = OSString::withCString(kIOPropertyPhysicalInterconnectTypeVirtual);
        OSString *internal = OSString::withCString(kIOPropertyInternalKey);
        OSString *product = OSString::withCString(fProduct);
        OSString *vendor = OSString::withCString(fVendor);
        OSString *ssd = OSString::withCString(kIOPropertyMediumTypeSolidStateKey);
        protocol->setObject(kIOPropertyPhysicalInterconnectTypeKey, virt);
        protocol->setObject(kIOPropertyPhysicalInterconnectLocationKey, internal);
        device->setObject(kIOPropertyProductNameKey, product);
        device->setObject(kIOPropertyVendorNameKey, vendor);
        device->setObject(kIOPropertyMediumTypeKey, ssd);
        features->setObject(kIOStorageFeatureUnmap, kOSBooleanTrue);
        setProperty(kIOPropertyProtocolCharacteristicsKey, protocol);
        setProperty(kIOPropertyDeviceCharacteristicsKey, device);
        setProperty(kIOStorageFeaturesKey, features);
        OSSafeReleaseNULL(virt);
        OSSafeReleaseNULL(internal);
        OSSafeReleaseNULL(product);
        OSSafeReleaseNULL(vendor);
        OSSafeReleaseNULL(ssd);
    }
    OSSafeReleaseNULL(protocol);
    OSSafeReleaseNULL(device);
    OSSafeReleaseNULL(features);
    /*
     * The disk is published once the IOBSD resource is (bsd_init's IOKitBSDInit publishes it, then waits for the root
     * disk). Published earlier, it can deadlock the boot: APFS starts the first container's volumes holding its lock and
     * waits there for IOBSD on IOResources, while IOResources' own matching (re-run when IOBSD is published) probes
     * an APFS personality that needs that lock; the main container is never probed and bsd_init waits for its root
     * volume forever (often, on one CPU). A Mac's internal disk sits under its PCIe controller and
     * appears in its own time; ours hangs off IOResources and appears at once.
     */
    thread_t thread;
    retain();
    if (kernel_thread_start(&XnuDisk::publishAfterBSD, this, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        release();
        registerService();
    }
    IOLog("XnuDisk: %llu blocks of %llu bytes (%llu MB)\n", fBlocks, fBlockSize, bytes >> 20);
    return true;
}

void XnuDisk::publishAfterBSD(void *arg, wait_result_t)
{
    XnuDisk *self = (XnuDisk *)arg;
    OSDictionary *match = IOService::resourceMatching("IOBSD");
    IOService *bsd = match ? IOService::waitForMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    OSSafeReleaseNULL(bsd);
    self->registerService();
    IOLog("XnuDisk: published after IOBSD\n");
    self->release();
    thread_terminate(current_thread());
}

void XnuDisk::free()
{
    if (fBounce)
        IOFreeData(fBounce, kBounce);
    if (fLock)
        IOLockFree(fLock);
    IOBlockStorageDevice::free();
}

IOReturn XnuDisk::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks, IOStorageAttributes *,
                                   IOStorageCompletion *completion)
{
    if (!buffer || block + nblks > fBlocks)
        return kIOReturnBadArgument;
    bool write = buffer->getDirection() == kIODirectionOut;
    IOByteCount total = nblks * fBlockSize, done = 0;
    IOReturn status = buffer->prepare();
    if (status == kIOReturnSuccess) {
        IOLockLock(fLock);
        while (done < total) {
            IOByteCount piece = total - done < kBounce ? total - done : kBounce;
            if (write && buffer->readBytes(done, fBounce, piece) != piece) {
                status = kIOReturnIOError;
                break;
            }
            long moved = linux64_disk_rw(write, fBounce, piece, block * fBlockSize + done);
            if (moved != (long)piece) {
                IOLog("XnuDisk: %s of %llu bytes at block %llu failed (%ld)\n", write ? "write" : "read", (UInt64)piece,
                      block + done / fBlockSize, moved);
                status = kIOReturnIOError;
                break;
            }
            if (!write && buffer->writeBytes(done, fBounce, piece) != piece) {
                status = kIOReturnIOError;
                break;
            }
            done += piece;
        }
        IOLockUnlock(fLock);
        buffer->complete();
    }
    IOStorage::complete(completion, status, status == kIOReturnSuccess ? total : done);
    return kIOReturnSuccess;
}

// ---------------------------------------------------------------------------
// XnuExtDisk: Hotplug external USB/removable storage device (/dev/xnu-extdisk)
// ---------------------------------------------------------------------------

class XnuExtDisk : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(XnuExtDisk)
    UInt64 fBlocks = 0, fBlockSize = kBlockSize;
    IOLock *fLock = nullptr;
    uint8_t *fBounce = nullptr;
    bool fPresent = false;
    bool fReadOnly = false;
    uint32_t fGen = 0;
    char fVendor[8] = "Apple", fProduct[24] = "xnulinux USB Disk", fRevision[8] = "1.0", fInfo[4] = "";

    static void pollThread(void *arg, wait_result_t);
    void refreshMedia(const ExtDiskState &st);

public:
    bool start(IOService *provider) override;
    void free() override;
    IOReturn doEjectMedia() override;
    IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
    UInt32 doGetFormatCapacities(UInt64 *capacities, UInt32 max) const override
    {
        if (capacities && max && fPresent)
            capacities[0] = fBlocks * fBlockSize;
        return fPresent ? 1 : 0;
    }
    char *getVendorString() override { return fVendor; }
    char *getProductString() override { return fProduct; }
    char *getRevisionString() override { return fRevision; }
    char *getAdditionalDeviceInfoString() override { return fInfo; }
    IOReturn reportBlockSize(UInt64 *size) override { *size = fBlockSize; return kIOReturnSuccess; }
    IOReturn reportEjectability(bool *ejectable) override { *ejectable = true; return kIOReturnSuccess; }
    IOReturn reportMaxValidBlock(UInt64 *block) override
    {
        *block = (fPresent && fBlocks > 0) ? (fBlocks - 1) : 0;
        return kIOReturnSuccess;
    }
    IOReturn reportMediaState(bool *present, bool *changed) override
    {
        if (present) *present = fPresent;
        if (changed) *changed = false;
        return kIOReturnSuccess;
    }
    IOReturn reportRemovability(bool *removable) override { *removable = true; return kIOReturnSuccess; }
    IOReturn reportWriteProtection(bool *protect) override { *protect = fReadOnly; return kIOReturnSuccess; }
    IOReturn getWriteCacheState(bool *enabled) override { *enabled = false; return kIOReturnSuccess; }
    IOReturn setWriteCacheState(bool) override { return kIOReturnSuccess; }
    IOReturn doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions) override
    {
        if (fPresent) {
            long r = syncExtDisk();
            if (r < 0) {
                IOLog("XnuExtDisk: synchronize failed (%ld)\n", r);
                return kIOReturnIOError;
            }
        }
        return kIOReturnSuccess;
    }
    IOReturn doDiscard(UInt64 block, UInt64 nblks) override
    {
        if (!fPresent)
            return kIOReturnNoMedia;
        if (fReadOnly)
            return kIOReturnLockedWrite;
        if (block + nblks > fBlocks)
            return kIOReturnBadArgument;
        if (nblks)
            discardExtDisk(block * fBlockSize, nblks * fBlockSize);
        return kIOReturnSuccess;
    }
    IOReturn doUnmap(IOBlockStorageDeviceExtent *extents, UInt32 extentsCount, IOStorageUnmapOptions) override
    {
        if (!fPresent)
            return kIOReturnNoMedia;
        if (fReadOnly)
            return kIOReturnLockedWrite;
        if (!extents)
            return kIOReturnBadArgument;
        for (UInt32 i = 0; i < extentsCount; i++) {
            UInt64 blk = extents[i].blockStart;
            UInt64 cnt = extents[i].blockCount;
            if (blk < fBlocks && cnt > 0) {
                if (blk + cnt > fBlocks)
                    cnt = fBlocks - blk;
                discardExtDisk(blk * fBlockSize, cnt * fBlockSize);
            }
        }
        return kIOReturnSuccess;
    }
    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks, IOStorageAttributes *attributes,
                              IOStorageCompletion *completion) override;
};

OSDefineMetaClassAndStructors(XnuExtDisk, IOBlockStorageDevice)

bool XnuExtDisk::start(IOService *provider)
{
    if (!IOBlockStorageDevice::start(provider))
        return false;
    fLock = IOLockAlloc();
    fBounce = (uint8_t *)IOMallocData(kBounce);
    if (!fLock || !fBounce)
        return false;

    OSDictionary *protocol = OSDictionary::withCapacity(2);
    OSDictionary *device = OSDictionary::withCapacity(2);
    if (protocol && device) {
        OSString *usb = OSString::withCString(kIOPropertyPhysicalInterconnectTypeUSB);
        OSString *ext = OSString::withCString(kIOPropertyExternalKey);
        OSString *product = OSString::withCString(fProduct);
        OSString *vendor = OSString::withCString(fVendor);
        protocol->setObject(kIOPropertyPhysicalInterconnectTypeKey, usb);
        protocol->setObject(kIOPropertyPhysicalInterconnectLocationKey, ext);
        device->setObject(kIOPropertyProductNameKey, product);
        device->setObject(kIOPropertyVendorNameKey, vendor);
        setProperty(kIOPropertyProtocolCharacteristicsKey, protocol);
        setProperty(kIOPropertyDeviceCharacteristicsKey, device);
        OSSafeReleaseNULL(usb);
        OSSafeReleaseNULL(ext);
        OSSafeReleaseNULL(product);
        OSSafeReleaseNULL(vendor);
    }
    OSSafeReleaseNULL(protocol);
    OSSafeReleaseNULL(device);

    registerService();
    thread_t thread;
    retain();
    if (kernel_thread_start(&XnuExtDisk::pollThread, this, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        release();
    }
    IOLog("XnuExtDisk: hotplug external USB disk controller ready\n");
    return true;
}

void XnuExtDisk::free()
{
    if (fBounce)
        IOFreeData(fBounce, kBounce);
    if (fLock)
        IOLockFree(fLock);
    IOBlockStorageDevice::free();
}

void XnuExtDisk::refreshMedia(const ExtDiskState &st)
{
    bool wasPresent = fPresent;
    if (wasPresent && (!st.present || st.generation != fGen)) {
        IOLockLock(fLock);
        fPresent = false;
        fBlocks = 0;
        fReadOnly = false;
        IOLockUnlock(fLock);
        messageClients(kIOMessageMediaStateHasChanged, (void *)kIOMediaStateOffline);
        IOLog("XnuExtDisk: media removed (gen=%u)\n", st.generation);
    }
    if (st.present && (!fPresent || st.generation != fGen)) {
        UInt64 bsz = kBlockSize;
        IOLockLock(fLock);
        if (rwExtDisk(0, fBounce, 8, 4096) == 8 && !memcmp(fBounce, "EFI PART", 8) &&
            !(rwExtDisk(0, fBounce, 8, 512) == 8 && !memcmp(fBounce, "EFI PART", 8)))
            bsz = 4096;
        fBlockSize = bsz;
        fBlocks = st.size / bsz;
        fReadOnly = (st.readonly != 0);
        fGen = st.generation;
        fPresent = (fBlocks > 0);
        IOLockUnlock(fLock);
        if (fPresent) {
            messageClients(kIOMessageMediaStateHasChanged, (void *)kIOMediaStateOnline);
            IOLog("XnuExtDisk: media attached (%llu blocks of %llu bytes, %llu MB, ro=%d, gen=%u)\n",
                  fBlocks, fBlockSize, st.size >> 20, fReadOnly ? 1 : 0, fGen);
        }
    } else {
        fGen = st.generation;
    }
}

void XnuExtDisk::pollThread(void *arg, wait_result_t)
{
    XnuExtDisk *self = (XnuExtDisk *)arg;
    for (;;) {
        ExtDiskState st;
        if (queryExtDisk(&st)) {
            if (st.present != (self->fPresent ? 1U : 0U) || st.generation != self->fGen)
                self->refreshMedia(st);
        }
        IOSleep(1000);
    }
}

IOReturn XnuExtDisk::doEjectMedia()
{
    if (fPresent) {
        syncExtDisk();
        ejectExtDisk();
        IOLockLock(fLock);
        fPresent = false;
        fBlocks = 0;
        IOLockUnlock(fLock);
        messageClients(kIOMessageMediaStateHasChanged, (void *)kIOMediaStateOffline);
        IOLog("XnuExtDisk: media ejected by macOS\n");
    }
    return kIOReturnSuccess;
}

IOReturn XnuExtDisk::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks, IOStorageAttributes *,
                                      IOStorageCompletion *completion)
{
    if (!fPresent) {
        IOStorage::complete(completion, kIOReturnNoMedia, 0);
        return kIOReturnSuccess;
    }
    if (!buffer || block + nblks > fBlocks)
        return kIOReturnBadArgument;
    bool write = buffer->getDirection() == kIODirectionOut;
    if (write && fReadOnly) {
        IOStorage::complete(completion, kIOReturnLockedWrite, 0);
        return kIOReturnSuccess;
    }
    IOByteCount total = nblks * fBlockSize, done = 0;
    IOReturn status = buffer->prepare();
    if (status == kIOReturnSuccess) {
        IOLockLock(fLock);
        while (done < total) {
            IOByteCount piece = total - done < kBounce ? total - done : kBounce;
            if (write && buffer->readBytes(done, fBounce, piece) != piece) {
                status = kIOReturnIOError;
                break;
            }
            long moved = rwExtDisk(write, fBounce, piece, block * fBlockSize + done);
            if (moved != (long)piece) {
                status = kIOReturnIOError;
                break;
            }
            if (!write && buffer->writeBytes(done, fBounce, piece) != piece) {
                status = kIOReturnIOError;
                break;
            }
            done += piece;
        }
        IOLockUnlock(fLock);
        buffer->complete();
    }
    IOStorage::complete(completion, status, status == kIOReturnSuccess ? total : done);
    return kIOReturnSuccess;
}

// Module start/stop for the collection's kext entry; the driver starts through IOKit matching.
#include <mach/kmod.h>
extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
