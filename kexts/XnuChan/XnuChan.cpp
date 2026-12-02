// SPDX-License-Identifier: APSL-2.0
// XnuChan: /dev/xnuchan1, the hosted system's end of the host's byte channel 1 (on the Linux side, fki's /dev/xnu-chan1).
//
// A character device for one user process: owner uid 501, mode 0600, and one open at a time. While it is open another
// open(2) fails with EBUSY, whoever asks: no second process of the same user reads the first one's bytes or writes its own
// among them. (Descriptors the opener hands on, to a child or over a socket, are the opener's business.)
//
// The channel is a ring of bytes each way in the host's memory (LINUX64_CALL_CHAN, bsd/kern/linux64_host.c). A read or a
// write here moves what waits or fits and never waits in the host; with nothing to do it sleeps until the host's event for
// the channel says to look again (chanEvent, in a thread call). No thread polls, and an idle channel costs nothing.
//
// It is a stream, as a pipe is one:
//   read    what waits, blocking for the first byte; 0 at the end of the stream (the host's process had the device open and
//           closed it, and what it wrote before is read). Before that process has opened it there is no end: only nothing yet.
//   write   all of it, blocking for room; what fits when the descriptor does not block. EPIPE (and SIGPIPE, as on a pipe:
//           F_SETNOSIGPIPE) while the host's device is not open, and once the stream is over.
//   select, poll and kqueue: readable with bytes or at the end of the stream; writable with room, or when a write would
//           fail because the stream is over.
// A stream that is over stays over for this opener, whoever opens the host's device meanwhile: it closes and opens again
// for the next one, and the host's new process waits for that before its bytes go (no frame of one stream follows half a
// frame of another). An opener starts with nothing to read: what the host wrote before the open is dropped there. The
// bytes are the two ends' own (their frames, their handshake); this driver only moves them.
//
// kqueue reaches a character device through its select entry, as XNU has it for devices that say whether there is
// something and not how much (bsd/miscfs/specfs: spec_filtops). So EVFILT_READ and EVFILT_WRITE want NOTE_LOWAT with a
// data of 1, as libdispatch's sources ask for them, and are refused (EINVAL) without it or with another watermark: the
// host says when a ring stops being empty or full, not how full it is, and a wait for more than that would not be woken.
// (Nor is a watermark to be raised above 1 later, with another kevent for the same registration: XNU looks at it only when
// the registration is made.)
// poll(2) registers without a watermark and so answers POLLNVAL here, as for XNU's other devices of this kind: select(2)
// or a kevent is the way to wait. The end of the stream is a readable event whose read returns 0; EV_EOF is not this
// filter's to set. With EV_CLEAR an event comes at each such change, so a reader reads until EAGAIN before it waits again.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <libkern/OSAtomic.h>
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/filio.h>
#include <sys/proc.h>
#include <sys/select.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <linux64/linux64_abi.h>

extern "C" {
typedef void (*linux64_chan_handler_t)(void *arg);
int linux64_chan_open(unsigned int chan, linux64_chan_handler_t handler, void *arg);
void linux64_chan_close(unsigned int chan);
long linux64_chan_read(unsigned int chan, void *buffer, unsigned long size);
long linux64_chan_write(unsigned int chan, const void *bytes, unsigned long length);
unsigned int linux64_chan_state(unsigned int chan, unsigned long *in, unsigned long *out);
}

namespace {
constexpr unsigned int kChan = 1;            // the host's channel, and the device's minor number
constexpr unsigned long kBounce = 64 * 1024; // the largest piece one call into the host moves
constexpr uid_t kOwner = 501;                // the first user account
constexpr gid_t kGroup = 20;                 // staff

volatile UInt32 gOpen;      // 1 while the device is open
// One thread at a time in the channel (the ring has one reader and one writer), in the bounce buffer, and between finding
// nothing to do and sleeping or being recorded for select: chanEvent takes the lock to wake, so it cannot come in between.
// It is also the lock selrecord and selwakeup want held around them for kqueue (the selinfo's knotes).
IOLock *gLock;
int gEvent;                 // what readers and writers sleep on (its address)
uint8_t *gBounce;
struct selinfo gReadSel, gWriteSel;

// The host's errors are Linux's numbers; the ones a channel gives (EBADF, EBUSY, ENODEV, EINVAL, EPIPE) are the same here.
int hostError(long result)
{
    return result < 0 && result >= -EPIPE ? (int)-result : EIO;
}

// The host's event for the channel: bytes after there were none, room after there was none, its device opened or closed.
void chanEvent(void *)
{
    IOLockLock(gLock);
    IOLockWakeup(gLock, &gEvent, false);
    selwakeup(&gReadSel);
    selwakeup(&gWriteSel);
    IOLockUnlock(gLock);
}

int chanOpen(dev_t dev, int, int, proc_t)
{
    if (minor(dev) != kChan)
        return ENXIO;
    if (!OSCompareAndSwap(0, 1, &gOpen))
        return EBUSY;
    int err = linux64_chan_open(kChan, chanEvent, nullptr);
    if (err) {
        OSCompareAndSwap(1, 0, &gOpen);
        return hostError(err);
    }
    return 0;
}

// The last close of the one open: no read, write or select of it is in progress.
int chanClose(dev_t, int, int, proc_t)
{
    linux64_chan_close(kChan);   // (without gLock: it waits for chanEvent, which takes it)
    IOLockLock(gLock);
    selthreadclear(&gReadSel);   // what a select or a kevent recorded is let go with the device
    selthreadclear(&gWriteSel);
    IOLockUnlock(gLock);
    OSCompareAndSwap(1, 0, &gOpen);
    return 0;
}

int chanRead(dev_t, struct uio *uio, int ioflag)
{
    int err = 0;

    IOLockLock(gLock);
    while (uio_resid(uio) > 0) {
        unsigned long want = (unsigned long)uio_resid(uio), in, out;
        long n = linux64_chan_read(kChan, gBounce, want < kBounce ? want : kBounce);
        if (n > 0) {
            err = uiomove((const char *)gBounce, (int)n, uio);
            break;
        }
        if (n < 0) {
            err = hostError(n);
            break;
        }
        unsigned int state = linux64_chan_state(kChan, &in, &out);
        if (in)
            continue;   // (they came between the two calls)
        if (state & LINUX64_CHAN_HUP)
            break;      // the end of the stream
        if (ioflag & IO_NDELAY) {
            err = EAGAIN;
            break;
        }
        if (IOLockSleep(gLock, &gEvent, THREAD_ABORTSAFE) != THREAD_AWAKENED) {
            err = EINTR;
            break;
        }
    }
    IOLockUnlock(gLock);
    return err;
}

// An error after some of it was written: the system call returns what was written for EAGAIN and EINTR, the error otherwise.
int chanWrite(dev_t, struct uio *uio, int ioflag)
{
    int err = 0;

    IOLockLock(gLock);
    while (uio_resid(uio) > 0) {
        unsigned long left = (unsigned long)uio_resid(uio), in, out;
        unsigned int state = linux64_chan_state(kChan, &in, &out);
        if (!(state & LINUX64_CHAN_OPEN) || (state & LINUX64_CHAN_HUP)) {
            err = EPIPE;
            break;
        }
        if (!out) {
            if (ioflag & IO_NDELAY) {
                err = EAGAIN;
                break;
            }
            if (IOLockSleep(gLock, &gEvent, THREAD_ABORTSAFE) != THREAD_AWAKENED) {
                err = EINTR;
                break;
            }
            continue;
        }
        // the room is this writer's (no other is in the channel) and only grows: what is copied in now is taken whole
        unsigned long n = left < out ? left : out;
        if (n > kBounce)
            n = kBounce;
        err = uiomove((const char *)gBounce, (int)n, uio);
        if (err)
            break;
        long done = linux64_chan_write(kChan, gBounce, n);
        if (done != (long)n) {   // the host's device closed meanwhile
            err = done < 0 ? hostError(done) : EIO;
            break;
        }
    }
    IOLockUnlock(gLock);
    return err;
}

// Ready: the bytes that wait, or the room; 1 where a read or a write returns at once without them (the end of the stream).
// Recorded ready or not, under the lock chanEvent takes before it wakes: select(2) ignores a record it does not need, and a
// kevent is on the selinfo's list only by being recorded here (filt_spec_common), which a later event of an EV_CLEAR one
// depends on, its last look having found the device ready.
int chanSelect(dev_t, int which, void *wql, proc_t p)
{
    unsigned long in, out, ready = 0;

    IOLockLock(gLock);
    unsigned int state = linux64_chan_state(kChan, &in, &out);
    if (which == FREAD) {
        ready = in ? in : (state & LINUX64_CHAN_HUP) ? 1 : 0;
        selrecord(p, &gReadSel, wql);
    } else if (which == FWRITE) {
        ready = out ? out : (state & LINUX64_CHAN_HUP) ? 1 : 0;
        selrecord(p, &gWriteSel, wql);
    }
    IOLockUnlock(gLock);
    return ready < INT_MAX ? (int)ready : INT_MAX;
}

// fcntl(F_SETFL) asks the device with FIONBIO and FIOASYNC and fails when it refuses: a descriptor is made non-blocking
// that way. (The flag itself is the file's: reads and writes get it as IO_NDELAY.)
int chanIoctl(dev_t, u_long cmd, caddr_t data, int, proc_t)
{
    unsigned long in, out;

    switch (cmd) {
    case FIONBIO:
        return 0;
    case FIOASYNC:
        return *(int *)data ? ENOTTY : 0;   // no SIGIO from here
    case FIONREAD:
        IOLockLock(gLock);   // (not beside a read, which moves what is counted)
        linux64_chan_state(kChan, &in, &out);
        IOLockUnlock(gLock);
        *(int *)data = in < INT_MAX ? (int)in : INT_MAX;
        return 0;
    }
    return ENOTTY;
}

const struct cdevsw gCdevsw = {
    .d_open = chanOpen,
    .d_close = chanClose,
    .d_read = chanRead,
    .d_write = chanWrite,
    .d_ioctl = chanIoctl,
    .d_stop = eno_stop,
    .d_reset = eno_reset,
    .d_ttys = nullptr,
    .d_select = chanSelect,
    .d_mmap = eno_mmap,
    .d_strategy = eno_strat,
    .d_reserved_1 = eno_getc,
    .d_reserved_2 = eno_putc,
    .d_type = 0,
};
}

class XnuChan : public IOService {
    OSDeclareDefaultStructors(XnuChan)

public:
    bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(XnuChan, IOService)

// Matched on the IOBSD resource: devfs is there. The device stays for the system's life.
bool XnuChan::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    gLock = IOLockAlloc();
    gBounce = (uint8_t *)IOMallocData(kBounce);
    if (!gLock || !gBounce) {
        IOLog("XnuChan: no memory\n");
        return false;
    }
    int major = cdevsw_add(-1, &gCdevsw);
    if (major < 0) {
        IOLog("XnuChan: no character device slot\n");
        return false;
    }
    if (!devfs_make_node(makedev(major, kChan), DEVFS_CHAR, kOwner, kGroup, 0600, "xnuchan%u", kChan)) {
        IOLog("XnuChan: no /dev/xnuchan%u\n", kChan);
        cdevsw_remove(major, &gCdevsw);
        return false;
    }
    registerService();
    IOLog("XnuChan: /dev/xnuchan%u (host channel %u)\n", kChan, kChan);
    return true;
}

// Module start/stop for the collection's kext entry; the driver starts through IOKit matching.
#include <mach/kmod.h>
extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
