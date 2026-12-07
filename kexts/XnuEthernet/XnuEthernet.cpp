// SPDX-License-Identifier: BSD-2-Clause-Patent
// XnuEthernet: en0 of the hosted macOS, an IOEthernetController whose frames go through the host. It follows DroidVMEthernet of
// Droid-VM/macOS-DroidVM (overlay/kext/DroidVMEthernet.cpp, BSD-2-Clause-Patent) without its virtio-net: the transport is the
// hosted kernel's (bsd/kern/linux64_host.c, LINUX64_CALL_NET_SEND/RECV to the Linux netdev xnu0, where Linux routes, NATs and answers DHCP).
//
// Why a driver and not only the kernel's own ifnet: IOTimeSyncClockManager takes the TimeSync clock identifier from a built-in
// IOEthernetInterface's MAC, once, at its start; without one it never registers, clocksyncd waits for it and WindowServer
// (QuartzCore's TimeSync clock) waits on clocksyncd. The collection gates IOTimeSyncRootService on the resource published here.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"   // the family's headers mix anonymous enums
#define __PRIVATE_SPI__   // the shipped family uses IONetworkController's reserved slots 2-5 (outputStart ... networkInterfaceNotification)
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#include <IOKit/network/IOOutputQueue.h>   // kIOReturnOutputSuccess, kIOReturnOutputDropped
#pragma clang diagnostic pop
#include <kern/thread.h>
#include <linux64/linux64_abi.h>
#include <net/ethernet.h>

// bsd/kern/linux64_host.c (the xnulinux kernel patch): one frame to the host, the next frame from it (bytes, 0 when none waits).
extern "C" {
long linux64_net_send(const void *frame, unsigned long length);
long linux64_net_recv(void *buffer, unsigned long size);
long linux64_bus_op(struct linux64_bus_req *q);
int linux64_bus_present(void);
typedef void (*linux64_event_handler_t)(unsigned int events, void *arg);
int linux64_event_register(unsigned int bit, linux64_event_handler_t handler, void *arg);
void linux64_event_unregister(unsigned int bit);
}

namespace {
constexpr unsigned frameBytes = 1514;       // a full ethernet frame without the FCS
constexpr unsigned kBatchMax = LINUX64_NET_BATCH_MAX;
constexpr unsigned kSlotStride = 1536;
constexpr size_t kArenaBytes = kBatchMax * kSlotStride;
constexpr unsigned fastPollMs = 1, idlePollMs = 10, fastPollTicks = 1000;   // 1 ms polls for a second after any traffic
constexpr UInt64 linkSpeed = 1000 * 1000000ULL;
}

class XnuEthernet : public IOEthernetController {
    OSDeclareDefaultStructors(XnuEthernet)

    IOEthernetInterface *fInterface = nullptr;
    IONetworkStats *fStats = nullptr;   // the interface's counts of packets and errors sent: the driver keeps them (netstat's Opkts, Oerrs)
    IOEthernetAddress fAddress = {{0x02, 0x58, 0x4e, 0x55, 0x00, 0x01}};   // locally administered, "XNU" (the kernel's en0 had it)
    IOLock *fTxLock = nullptr;
    IOLock *fRxLock = nullptr;
    bool fRxWake = false;
    bool fEventDriven = false;
    bool fBatchUnsupported = false;
    uint8_t *fTxArena = nullptr;
    uint8_t *fRxArena = nullptr;
    uint8_t fTx[frameBytes + 64], fRx[frameBytes + 64];
    volatile bool fEnabled = false, fActive = false, fStopping = false;
    UInt64 fRxPackets = 0, fTxPackets = 0, fRxDrops = 0, fTxDrops = 0;

    void wakeRx();
    static void onNetRxEvent(unsigned int events, void *self);
    void pollReceive();
    static void pollThread(void *self, wait_result_t);

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn getHardwareAddress(IOEthernetAddress *address) override;
    IOReturn enable(IONetworkInterface *interface) override;
    IOReturn disable(IONetworkInterface *interface) override;
    // IOBSD is up (our IOResourceMatch); the family's wait for it from start() needs IOResources matched, which it is not while
    // IOResources' own matching starts us (DroidVMEthernet)
    UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait; }
    UInt32 outputPacket(mbuf_t packet, void *param) override;
    IOReturn setPromiscuousMode(bool active) override { return kIOReturnSuccess; }
    IOReturn setMulticastMode(bool active) override { return kIOReturnSuccess; }
    IOReturn setMulticastList(IOEthernetAddress *addresses, UInt32 count) override { return kIOReturnSuccess; }
};

OSDefineMetaClassAndStructors(XnuEthernet, IOEthernetController)

bool XnuEthernet::start(IOService *provider)
{
    if (!IOEthernetController::start(provider))
        return false;
    fTxLock = IOLockAlloc();
    fRxLock = IOLockAlloc();
    fTxArena = static_cast<uint8_t *>(IOMallocData(kArenaBytes));
    fRxArena = static_cast<uint8_t *>(IOMallocData(kArenaBytes));
    if (!fTxLock || !fRxLock || !fTxArena || !fRxArena)
        return false;
    OSDictionary *media = OSDictionary::withCapacity(1);
    IONetworkMedium *medium = IONetworkMedium::medium(IOMediumType(kIOMediumEthernetAuto) | IOMediumType(kIOMediumOptionFullDuplex), linkSpeed);
    if (!media || !medium || !IONetworkMedium::addMedium(media, medium) || !publishMediumDictionary(media)) {
        OSSafeReleaseNULL(media);
        OSSafeReleaseNULL(medium);
        IOLog("XnuEthernet: cannot publish the medium\n");
        return false;
    }
    media->release();
    setSelectedMedium(medium);
    setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive, medium, linkSpeed);
    medium->release();
    if (!attachInterface(reinterpret_cast<IONetworkInterface **>(&fInterface), false)) {
        IOLog("XnuEthernet: cannot attach the interface\n");
        return false;
    }
    if (IONetworkData *data = fInterface->getNetworkData(kIONetworkStatsKey))
        fStats = static_cast<IONetworkStats *>(const_cast<void *>(data->getBuffer()));
    // IOTimeSyncClockManager takes the clock identifier from the built-in interfaces only and looks once, at its start
    fInterface->setProperty(kIOBuiltin, true);
    fInterface->registerService(kIOServiceSynchronous);
    publishResource("XnuEthernet");
    if (linux64_bus_present() &&
        linux64_event_register(LINUX64_EVENT_BIT_NET, &XnuEthernet::onNetRxEvent, this) == 0)
        fEventDriven = true;
    thread_t thread;
    if (kernel_thread_start(pollThread, this, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
    const uint8_t *m = fAddress.bytes;
    IOLog("XnuEthernet: en0 through the host's xnu0, MAC %02x:%02x:%02x:%02x:%02x:%02x (%s)\n",
          m[0], m[1], m[2], m[3], m[4], m[5], fEventDriven ? "event-driven" : "poll");
    return true;
}

void XnuEthernet::wakeRx()
{
    if (!fRxLock)
        return;
    IOLockLock(fRxLock);
    fRxWake = true;
    IOLockWakeup(fRxLock, &fRxWake, true);
    IOLockUnlock(fRxLock);
}

void XnuEthernet::onNetRxEvent(unsigned int /*events*/, void *self)
{
    if (auto *eth = static_cast<XnuEthernet *>(self))
        eth->wakeRx();
}

void XnuEthernet::stop(IOService *provider)
{
    fStopping = true;
    if (fEventDriven) {
        linux64_event_unregister(LINUX64_EVENT_BIT_NET);
        fEventDriven = false;
    }
    if (fRxLock) {
        IOLockLock(fRxLock);
        fRxWake = true;
        IOLockWakeup(fRxLock, &fRxWake, false);
        IOLockUnlock(fRxLock);
    }
    if (fInterface) {
        detachInterface(fInterface);
        OSSafeReleaseNULL(fInterface);
    }
    IOEthernetController::stop(provider);
}

void XnuEthernet::free()
{
    if (fRxArena)
        IOFreeData(fRxArena, kArenaBytes);
    fRxArena = nullptr;
    if (fTxArena)
        IOFreeData(fTxArena, kArenaBytes);
    fTxArena = nullptr;
    if (fRxLock)
        IOLockFree(fRxLock);
    fRxLock = nullptr;
    if (fTxLock)
        IOLockFree(fTxLock);
    fTxLock = nullptr;
    IOEthernetController::free();
}

IOReturn XnuEthernet::getHardwareAddress(IOEthernetAddress *address)
{
    *address = fAddress;
    return kIOReturnSuccess;
}

IOReturn XnuEthernet::enable(IONetworkInterface *interface)
{
    fEnabled = true;
    return kIOReturnSuccess;
}

IOReturn XnuEthernet::disable(IONetworkInterface *interface)
{
    fEnabled = false;
    return kIOReturnSuccess;
}

// No output queue: the interface calls in from the stack's threads, so the one transmit buffer is taken under a lock.
// The return value goes to the stack as if_output's errno (IONetworkInterface::if_output): a frame dropped here is lost like one
// dropped on the wire, 0; an output queue's kIOReturnOutputDropped (1) would be EPERM to the sender.
UInt32 XnuEthernet::outputPacket(mbuf_t packet, void *param)
{
    (void)param;
    if (!fEnabled) {
        for (mbuf_t m = packet; m;) {
            mbuf_t next = mbuf_nextpkt(m);
            mbuf_setnextpkt(m, nullptr);
            ++fTxDrops;
            freePacket(m);
            m = next;
        }
        return kIOReturnOutputSuccess;
    }

    bool anySent = false;
    IOLockLock(fTxLock);
    for (mbuf_t m = packet; m;) {
        struct linux64_net_frame_desc descs[kBatchMax];
        unsigned count = 0;
        size_t arenaOff = 0;
        unsigned invalid = 0;

        while (m && count < kBatchMax) {
            mbuf_t cur = m;
            m = mbuf_nextpkt(cur);
            mbuf_setnextpkt(cur, nullptr);
            size_t length = mbuf_pkthdr_len(cur);
            if (length < ETHER_HDR_LEN || length > frameBytes) {
                ++invalid;
                freePacket(cur);
                continue;
            }
            if (!fBatchUnsupported) {
                size_t alignedLen = (length + 7U) & ~size_t(7U);
                if (arenaOff + alignedLen <= kArenaBytes &&
                    mbuf_copydata(cur, 0, length, fTxArena + arenaOff) == 0) {
                    descs[count].offset = static_cast<uint32_t>(arenaOff);
                    descs[count].len = static_cast<uint32_t>(length);
                    arenaOff += alignedLen;
                    ++count;
                } else {
                    ++invalid;
                }
            } else {
                long sent = mbuf_copydata(cur, 0, length, fTx) == 0
                            ? linux64_net_send(fTx, length) : 0;
                if (sent > 0) {
                    ++fTxPackets;
                    anySent = true;
                    if (fStats)
                        ++fStats->outputPackets;
                } else {
                    ++fTxDrops;
                    if (fStats)
                        ++fStats->outputErrors;
                }
            }
            freePacket(cur);
        }

        if (invalid)
            fTxDrops += invalid;

        if (count > 0) {
            struct linux64_bus_req req = {};
            req.op = LINUX64_BUS_OP_NET_TX_BATCH;
            req.arg0 = reinterpret_cast<uint64_t>(descs);
            req.arg1 = count;
            req.buf = fTxArena;
            req.len = arenaOff;
            long sent = linux64_bus_op(&req);
            if (sent == -38) {
                fBatchUnsupported = true;
                sent = 0;
                for (unsigned i = 0; i < count; i++) {
                    if (linux64_net_send(fTxArena + descs[i].offset, descs[i].len) > 0)
                        ++sent;
                }
            }
            unsigned ok = (sent > 0) ? static_cast<unsigned>(sent) : 0U;
            unsigned fail = (ok <= count) ? (count - ok) : 0U;
            fTxPackets += ok;
            fTxDrops += fail;
            if (ok > 0)
                anySent = true;
            if (fStats) {
                fStats->outputPackets += ok;
                fStats->outputErrors += fail;
            }
        }
    }
    IOLockUnlock(fTxLock);

    if (!anySent)
        return kIOReturnOutputSuccess;
    fActive = true;
    // Legacy hosts without event-driven RX wake need a TX->RX poll nudge; FKI-Bus
    // hosts raise FKI_EVENT_NET from fki_net_xmit() directly.
    if (!fEventDriven && fRxLock) {
        IOLockLock(fRxLock);
        fRxWake = true;
        IOLockWakeup(fRxLock, &fRxWake, true);
        IOLockUnlock(fRxLock);
    }
    return kIOReturnOutputSuccess;
}

// Takes batched frames from the host and enqueues them onto the interface queue.
void XnuEthernet::pollReceive()
{
    if (!fBatchUnsupported) {
        for (unsigned round = 0; round < 4; round++) {
            struct linux64_net_frame_desc descs[kBatchMax];
            struct linux64_bus_req req = {};
            req.op = LINUX64_BUS_OP_NET_RX_BATCH;
            req.arg0 = reinterpret_cast<uint64_t>(descs);
            req.arg1 = kBatchMax;
            req.buf = fRxArena;
            req.len = kArenaBytes;
            long got = linux64_bus_op(&req);
            if (got == -38) {
                fBatchUnsupported = true;
                break;
            }
            if (got <= 0)
                return;
            bool queued = false;
            for (long i = 0; i < got; i++) {
                uint32_t off = descs[i].offset;
                uint32_t length = descs[i].len;
                mbuf_t packet = nullptr;
                int copied = -1;
                if (fEnabled && fInterface && length >= ETHER_HDR_LEN && length <= frameBytes &&
                    off <= kArenaBytes && length <= kArenaBytes - off &&
                    (packet = allocatePacket(length)) &&
                    (copied = mbuf_copyback(packet, 0, length, fRxArena + off, MBUF_DONTWAIT)) == 0) {
                    fInterface->inputPacket(packet, length, IONetworkInterface::kInputOptionQueuePacket);
                    queued = true;
                    ++fRxPackets;
                } else {
                    if (packet)
                        freePacket(packet);
                    if (++fRxDrops <= 3 && fEnabled)
                        IOLog("XnuEthernet: frame of %u bytes dropped (packet %p, copyback %d)\n",
                              length, packet, copied);
                }
                fActive = true;
            }
            if (queued && fInterface)
                fInterface->flushInputQueue();
            if (got < static_cast<long>(kBatchMax))
                return;
        }
        if (!fBatchUnsupported)
            return;
    }

    for (unsigned n = 0; n < 256; n++) {
        long length = linux64_net_recv(fRx, sizeof(fRx));
        if (length < ETHER_HDR_LEN)
            return;
        mbuf_t packet = nullptr;
        int copied = -1;
        if (fEnabled && fInterface && length <= frameBytes && (packet = allocatePacket(static_cast<UInt32>(length))) &&
            (copied = mbuf_copyback(packet, 0, static_cast<size_t>(length), fRx, MBUF_DONTWAIT)) == 0) {
            fInterface->inputPacket(packet, static_cast<UInt32>(length));
            ++fRxPackets;
        } else {
            if (packet)
                freePacket(packet);
            if (++fRxDrops <= 3 && fEnabled)   // frames before the interface is enabled (boot) are dropped as expected
                IOLog("XnuEthernet: frame of %ld bytes dropped (packet %p, copyback %d)\n", length, packet, copied);
        }
        fActive = true;
    }
}

// Event-driven on FKI-Bus hosts (zero idle polling); falls back to 1ms/10ms poll on legacy hosts.
void XnuEthernet::pollThread(void *self, wait_result_t)
{
    XnuEthernet *ethernet = static_cast<XnuEthernet *>(self);
    for (unsigned quiet = fastPollTicks; !ethernet->fStopping;) {
        if (ethernet->fEventDriven) {
            IOLockLock(ethernet->fRxLock);
            ethernet->fRxWake = false;
            IOLockUnlock(ethernet->fRxLock);
        }
        ethernet->pollReceive();
        if (ethernet->fActive) {
            ethernet->fActive = false;
            quiet = 0;
        } else if (quiet < fastPollTicks) {
            ++quiet;
        }
        IOLockLock(ethernet->fRxLock);
        if (!ethernet->fStopping && !ethernet->fRxWake) {
            if (ethernet->fEventDriven) {
                IOLockSleep(ethernet->fRxLock, &ethernet->fRxWake, THREAD_UNINT);
            } else {
                unsigned sleepMs = (quiet < fastPollTicks) ? fastPollMs : idlePollMs;
                AbsoluteTime deadline;
                clock_interval_to_deadline(sleepMs, kMillisecondScale, &deadline);
                IOLockSleepDeadline(ethernet->fRxLock, &ethernet->fRxWake, deadline, THREAD_UNINT);
            }
        }
        ethernet->fRxWake = false;
        IOLockUnlock(ethernet->fRxLock);
    }
}

// Module start/stop for the collection's kext entry; the driver starts through IOKit matching.
#include <mach/kmod.h>
extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
