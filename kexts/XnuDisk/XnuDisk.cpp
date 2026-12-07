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
#include <libkern/c++/OSNumber.h>
#include <linux64/linux64_abi.h>

extern "C" {
uint64_t linux64_disk_size(void);
long linux64_disk_rw(int write, void *buffer, unsigned long length, unsigned long offset);
long linux64_disk_sync(void);
void linux64_disk_discard(uint64_t off, uint64_t len);
long linux64_bus_op(struct linux64_bus_req *q);
int linux64_bus_extdisk_state(uint32_t slot, struct linux64_bus_extdisk *out);
long linux64_bus_extdisk_rw(uint32_t slot, int write, void *buf, unsigned long len, uint64_t off);
long linux64_bus_extdisk_sync(uint32_t slot);
long linux64_bus_extdisk_eject(uint32_t slot);
long linux64_bus_extdisk_discard(uint32_t slot, uint64_t off, uint64_t len);
}

namespace {
constexpr UInt64 kBlockSize = 512;          // the partition table's LBA size as the host tools wrote it
constexpr IOByteCount kBounce = 1024 * 1024; // the largest piece one upcall moves

// Scatter-gather I/O translating IOMemoryDescriptor segments to GPAs without
// acquiring fLock or bouncing through fBounce. Returns 0 on full transfer,
// -38 (-ENOSYS) if host lacks FKI_BUS_OP_DISK_SG, -22 if unmapped, or -5 on I/O error.
long doScatterGatherIO(UInt32 unit, bool write, IOMemoryDescriptor *buffer,
                       UInt64 byteOff, IOByteCount total, IOByteCount *doneOut)
{
    IOByteCount done = 0;
    while (done < total) {
        struct linux64_disk_sg_seg segs[LINUX64_DISK_SG_MAX];
        UInt32 n = 0;
        IOByteCount batchBytes = 0;

        while (n < LINUX64_DISK_SG_MAX && done + batchBytes < total) {
            IOByteCount segLen = 0;
            addr64_t gpa = buffer->getPhysicalSegment(done + batchBytes, &segLen, kIOMemoryMapperNone);
            if (!segLen) {
                *doneOut = done;
                return -22;
            }
            IOByteCount rem = total - (done + batchBytes);
            if (segLen > rem)
                segLen = rem;
            if (segLen > 0x40000000ULL)
                segLen = 0x40000000ULL;

            if (n > 0 &&
                segs[n - 1].addr + segs[n - 1].len == gpa &&
                (UInt64)segs[n - 1].len + segLen <= 0x7fffffffULL) {
                segs[n - 1].len += static_cast<uint32_t>(segLen);
            } else {
                segs[n].addr = gpa;
                segs[n].len = static_cast<uint32_t>(segLen);
                segs[n].reserved = 0;
                n++;
            }
            batchBytes += segLen;
        }

        struct linux64_bus_req req = {};
        req.op = LINUX64_BUS_OP_DISK_SG;
        req.unit = unit;
        req.flags = write ? LINUX64_DISK_SG_WRITE : 0U;
        req.arg0 = byteOff + done;
        req.buf = segs;
        req.len = static_cast<uint64_t>(n) * sizeof(segs[0]);
        long moved = linux64_bus_op(&req);
        if (moved < 0) {
            *doneOut = done;
            return moved;
        }
        done += static_cast<IOByteCount>(moved);
        if (static_cast<IOByteCount>(moved) < batchBytes) {
            *doneOut = done;
            return -5;
        }
    }
    *doneOut = done;
    return 0;
}

IOReturn doBounceFallbackIO(UInt32 unit, bool extdisk, IOLock *lock, uint8_t *bounce,
                            bool write, IOMemoryDescriptor *buffer, UInt64 byteOff,
                            IOByteCount total, IOByteCount *doneOut)
{
    IOReturn status = kIOReturnSuccess;
    IOByteCount done = 0;
    IOLockLock(lock);
    while (done < total) {
        IOByteCount piece = total - done < kBounce ? total - done : kBounce;
        if (write && buffer->readBytes(done, bounce, piece) != piece) {
            status = kIOReturnIOError;
            break;
        }
        long moved = extdisk ? linux64_bus_extdisk_rw(unit, write, bounce, piece, byteOff + done)
                             : linux64_disk_rw(write, bounce, piece, byteOff + done);
        if (moved != (long)piece) {
            if (!extdisk)
                IOLog("XnuDisk: %s of %llu bytes at offset %llu failed (%ld)\n",
                      write ? "write" : "read", (UInt64)piece, byteOff + done, moved);
            status = kIOReturnIOError;
            break;
        }
        if (!write && buffer->writeBytes(done, bounce, piece) != piece) {
            status = kIOReturnIOError;
            break;
        }
        done += piece;
    }
    IOLockUnlock(lock);
    *doneOut = done;
    return status;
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
            linux64_disk_discard(block * fBlockSize, nblks * fBlockSize);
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
                linux64_disk_discard(blk * fBlockSize, cnt * fBlockSize);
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
        long sgErr = doScatterGatherIO(LINUX64_BUS_NONE, write, buffer, block * fBlockSize, total, &done);
        if (sgErr != 0) {
            if (done == 0 && (sgErr == -38 || sgErr == -22)) {
                status = doBounceFallbackIO(0, false, fLock, fBounce, write, buffer,
                                            block * fBlockSize, total, &done);
            } else {
                IOLog("XnuDisk: sg %s of %llu bytes at block %llu failed (%ld)\n",
                      write ? "write" : "read", (UInt64)total, block, sgErr);
                status = kIOReturnIOError;
            }
        }
        buffer->complete();
    }
    IOStorage::complete(completion, status, status == kIOReturnSuccess ? total : done);
    return kIOReturnSuccess;
}

// ---------------------------------------------------------------------------
// XnuExtDisk: Event-driven multi-slot (0..7) hotplug external USB storage
// device matching XnuBusDevice (XnuBusType = LINUX64_DEV_EXTDISK = 5).
// Zero polling: instances are dynamically created and terminated by XnuBus
// in response to FKI_EVENT_BUS notifications.
// ---------------------------------------------------------------------------

class XnuExtDisk : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(XnuExtDisk)
    uint32_t fSlot = 0;
    UInt64 fBlocks = 0, fBlockSize = kBlockSize;
    IOLock *fLock = nullptr;
    uint8_t *fBounce = nullptr;
    bool fPresent = false;
    bool fReadOnly = false;
    uint32_t fGen = 0;
    char fVendor[20] = "Apple", fProduct[36] = "xnulinux USB Disk", fRevision[8] = "1.0", fInfo[4] = "";

public:
    bool start(IOService *provider) override;
    bool willTerminate(IOService *provider, IOOptionBits options) override;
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
            long r = linux64_bus_extdisk_sync(fSlot);
            if (r < 0) {
                IOLog("XnuExtDisk[%u]: synchronize failed (%ld)\n", fSlot, r);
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
            (void)linux64_bus_extdisk_discard(fSlot, block * fBlockSize, nblks * fBlockSize);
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
                (void)linux64_bus_extdisk_discard(fSlot, blk * fBlockSize, cnt * fBlockSize);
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
    if (!provider || !IOBlockStorageDevice::start(provider))
        return false;

    if (OSNumber *unitNum = OSDynamicCast(OSNumber, provider->getProperty("XnuBusUnit")))
        fSlot = unitNum->unsigned32BitValue();
    else
        fSlot = 0;

    if (fSlot >= LINUX64_EXTDISK_SLOTS)
        return false;

    struct linux64_bus_extdisk st;
    memset(&st, 0, sizeof(st));
    struct linux64_bus_req req;
    memset(&req, 0, sizeof(req));
    req.op = LINUX64_BUS_OP_EXTDISK_STATE;
    req.unit = fSlot;
    req.buf = &st;
    req.len = sizeof(st);
    if (linux64_bus_op(&req) <= 0 || !st.present || st.size < 8192)
        return false;

    fLock = IOLockAlloc();
    fBounce = (uint8_t *)IOMallocData(kBounce);
    if (!fLock || !fBounce)
        return false;

    UInt64 bsz = kBlockSize;
    if (linux64_bus_extdisk_rw(fSlot, 0, fBounce, 8, 4096) == 8 && !memcmp(fBounce, "EFI PART", 8) &&
        !(linux64_bus_extdisk_rw(fSlot, 0, fBounce, 8, 512) == 8 && !memcmp(fBounce, "EFI PART", 8)))
        bsz = 4096;

    fBlockSize = bsz;
    fBlocks = st.size / bsz;
    fReadOnly = (st.readonly != 0);
    fGen = st.generation;
    fPresent = (fBlocks > 0);
    if (!fPresent)
        return false;

    st.vendor[sizeof(st.vendor) - 1] = '\0';
    st.model[sizeof(st.model) - 1] = '\0';
    if (st.vendor[0])
        snprintf(fVendor, sizeof(fVendor), "%s", st.vendor);
    else
        snprintf(fVendor, sizeof(fVendor), "Apple");
    if (st.model[0])
        snprintf(fProduct, sizeof(fProduct), "%s", st.model);
    else
        snprintf(fProduct, sizeof(fProduct), "xnulinux USB Disk %u", fSlot);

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
    setProperty("XnuBusUnit", static_cast<uint64_t>(fSlot), 32);

    registerService();
    IOLog("XnuExtDisk[%u]: media attached (%llu blocks of %llu bytes, %llu MB, ro=%d, gen=%u, event-driven)\n",
          fSlot, fBlocks, fBlockSize, st.size >> 20, fReadOnly ? 1 : 0, fGen);
    return true;
}

bool XnuExtDisk::willTerminate(IOService *provider, IOOptionBits options)
{
    bool wasPresent = false;
    if (fLock) {
        IOLockLock(fLock);
        wasPresent = fPresent;
        fPresent = false;
        fBlocks = 0;
        IOLockUnlock(fLock);
    } else {
        wasPresent = fPresent;
        fPresent = false;
        fBlocks = 0;
    }
    if (wasPresent) {
        messageClients(kIOMessageMediaStateHasChanged, (void *)kIOMediaStateOffline);
        IOLog("XnuExtDisk[%u]: media removed (gen=%u)\n", fSlot, fGen);
    }
    return IOBlockStorageDevice::willTerminate(provider, options);
}

void XnuExtDisk::free()
{
    if (fBounce)
        IOFreeData(fBounce, kBounce);
    if (fLock)
        IOLockFree(fLock);
    IOBlockStorageDevice::free();
}

IOReturn XnuExtDisk::doEjectMedia()
{
    bool wasPresent = false;
    if (fLock) {
        IOLockLock(fLock);
        wasPresent = fPresent;
        fPresent = false;
        fBlocks = 0;
        IOLockUnlock(fLock);
    }
    if (wasPresent) {
        (void)linux64_bus_extdisk_sync(fSlot);
        (void)linux64_bus_extdisk_eject(fSlot);
        messageClients(kIOMessageMediaStateHasChanged, (void *)kIOMediaStateOffline);
        IOLog("XnuExtDisk[%u]: media ejected by macOS\n", fSlot);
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
        long sgErr = doScatterGatherIO(fSlot, write, buffer, block * fBlockSize, total, &done);
        if (sgErr != 0) {
            if (done == 0 && (sgErr == -38 || sgErr == -22)) {
                status = doBounceFallbackIO(fSlot, true, fLock, fBounce, write, buffer,
                                            block * fBlockSize, total, &done);
            } else {
                status = kIOReturnIOError;
            }
        }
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
