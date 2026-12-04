// SPDX-License-Identifier: APSL-2.0
// XnuChan: character devices for the hosted system's ends of FKI byte channels:
//   - /dev/xnuchan1 (channel 1, uid 501, mode 0600): host control bridge (XnuHostBar)
//   - /dev/cu.BLTH  (channel 2, root:wheel, mode 0600): Bluetooth HCI H4 UART transport for bluetoothd
//
// Each device allows one open at a time (EBUSY while open).
//
// Each channel is a ring of bytes each way in the host's memory (LINUX64_CALL_CHAN, bsd/kern/linux64_host.c). A read or a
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
#include <sys/ioccom.h>
#include <sys/proc.h>
#include <sys/select.h>
#include <sys/termios.h>
#include <sys/ttycom.h>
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
constexpr unsigned long kBounce = 64 * 1024; // the largest piece one call into the host moves
constexpr unsigned long kIOSSIOSPEED = _IOW('T', 2, speed_t);

struct ChanSlot {
    unsigned int chan;
    const char *devName;
    uid_t owner;
    gid_t group;
    int mode;
    bool isTty;

    volatile UInt32 open;
    IOLock *lock;
    int event;
    uint8_t *bounce;
    struct selinfo readSel, writeSel;
    struct termios tio;
};

ChanSlot gSlots[] = {
    { 1, "xnuchan1", 501, 20, 0600, false, 0, nullptr, 0, nullptr, {}, {}, {} },
    { 2, "cu.BLTH",  0,   0,  0600, true,  0, nullptr, 0, nullptr, {}, {}, {} },
};
constexpr size_t kNumSlots = sizeof(gSlots) / sizeof(gSlots[0]);

ChanSlot *slotForDev(dev_t dev)
{
    unsigned int m = (unsigned int)minor(dev);
    for (size_t i = 0; i < kNumSlots; i++) {
        if (gSlots[i].chan == m)
            return &gSlots[i];
    }
    return nullptr;
}

void initDefaultTermios(struct termios *tio)
{
    bzero(tio, sizeof(*tio));
    tio->c_cflag = CS8 | CREAD | CLOCAL | CRTSCTS;
    tio->c_cc[VMIN] = 1;
    tio->c_ispeed = B115200;
    tio->c_ospeed = B115200;
}

// The host's errors are Linux's numbers; the ones a channel gives (EBADF, EBUSY, ENODEV, EINVAL, EPIPE) are the same here.
int hostError(long result)
{
    return result < 0 && result >= -EPIPE ? (int)-result : EIO;
}

// The host's event for the channel: bytes after there were none, room after there was none, its device opened or closed.
void chanEvent(void *arg)
{
    ChanSlot *s = (ChanSlot *)arg;
    IOLockLock(s->lock);
    IOLockWakeup(s->lock, &s->event, false);
    selwakeup(&s->readSel);
    selwakeup(&s->writeSel);
    IOLockUnlock(s->lock);
}

int chanOpen(dev_t dev, int, int, proc_t)
{
    ChanSlot *s = slotForDev(dev);
    if (!s)
        return ENXIO;
    if (!OSCompareAndSwap(0, 1, &s->open))
        return EBUSY;
    int err = linux64_chan_open(s->chan, chanEvent, s);
    if (err) {
        OSCompareAndSwap(1, 0, &s->open);
        return hostError(err);
    }
    if (s->isTty) {
        IOLockLock(s->lock);
        initDefaultTermios(&s->tio);
        IOLockUnlock(s->lock);
    }
    return 0;
}

// The last close of the one open: no read, write or select of it is in progress.
int chanClose(dev_t dev, int, int, proc_t)
{
    ChanSlot *s = slotForDev(dev);
    if (!s)
        return ENXIO;
    linux64_chan_close(s->chan);   // (without s->lock: it waits for chanEvent, which takes it)
    IOLockLock(s->lock);
    selthreadclear(&s->readSel);   // what a select or a kevent recorded is let go with the device
    selthreadclear(&s->writeSel);
    IOLockUnlock(s->lock);
    OSCompareAndSwap(1, 0, &s->open);
    return 0;
}

int chanRead(dev_t dev, struct uio *uio, int ioflag)
{
    ChanSlot *s = slotForDev(dev);
    if (!s)
        return ENXIO;
    int err = 0;

    IOLockLock(s->lock);
    while (uio_resid(uio) > 0) {
        unsigned long want = (unsigned long)uio_resid(uio), in, out;
        long n = linux64_chan_read(s->chan, s->bounce, want < kBounce ? want : kBounce);
        if (n > 0) {
            err = uiomove((const char *)s->bounce, (int)n, uio);
            break;
        }
        if (n < 0) {
            err = hostError(n);
            break;
        }
        unsigned int state = linux64_chan_state(s->chan, &in, &out);
        if (in)
            continue;   // (they came between the two calls)
        if (state & LINUX64_CHAN_HUP)
            break;      // the end of the stream
        if (ioflag & IO_NDELAY) {
            err = EAGAIN;
            break;
        }
        if (IOLockSleep(s->lock, &s->event, THREAD_ABORTSAFE) != THREAD_AWAKENED) {
            err = EINTR;
            break;
        }
    }
    IOLockUnlock(s->lock);
    return err;
}

// An error after some of it was written: the system call returns what was written for EAGAIN and EINTR, the error otherwise.
int chanWrite(dev_t dev, struct uio *uio, int ioflag)
{
    ChanSlot *s = slotForDev(dev);
    if (!s)
        return ENXIO;
    int err = 0;

    IOLockLock(s->lock);
    while (uio_resid(uio) > 0) {
        unsigned long left = (unsigned long)uio_resid(uio), in, out;
        unsigned int state = linux64_chan_state(s->chan, &in, &out);
        if (!(state & LINUX64_CHAN_OPEN) || (state & LINUX64_CHAN_HUP)) {
            err = EPIPE;
            break;
        }
        if (!out) {
            if (ioflag & IO_NDELAY) {
                err = EAGAIN;
                break;
            }
            if (IOLockSleep(s->lock, &s->event, THREAD_ABORTSAFE) != THREAD_AWAKENED) {
                err = EINTR;
                break;
            }
            continue;
        }
        // the room is this writer's (no other is in the channel) and only grows: what is copied in now is taken whole
        unsigned long n = left < out ? left : out;
        if (n > kBounce)
            n = kBounce;
        err = uiomove((const char *)s->bounce, (int)n, uio);
        if (err)
            break;
        long done = linux64_chan_write(s->chan, s->bounce, n);
        if (done != (long)n) {   // the host's device closed meanwhile
            err = done < 0 ? hostError(done) : EIO;
            break;
        }
    }
    IOLockUnlock(s->lock);
    return err;
}

// Ready: the bytes that wait, or the room; 1 where a read or a write returns at once without them (the end of the stream).
// Recorded ready or not, under the lock chanEvent takes before it wakes: select(2) ignores a record it does not need, and a
// kevent is on the selinfo's list only by being recorded here (filt_spec_common), which a later event of an EV_CLEAR one
// depends on, its last look having found the device ready.
int chanSelect(dev_t dev, int which, void *wql, proc_t p)
{
    ChanSlot *s = slotForDev(dev);
    if (!s)
        return 1;
    unsigned long in, out, ready = 0;

    IOLockLock(s->lock);
    unsigned int state = linux64_chan_state(s->chan, &in, &out);
    if (which == FREAD) {
        ready = in ? in : (state & LINUX64_CHAN_HUP) ? 1 : 0;
        selrecord(p, &s->readSel, wql);
    } else if (which == FWRITE) {
        ready = out ? out : (state & LINUX64_CHAN_HUP) ? 1 : 0;
        selrecord(p, &s->writeSel, wql);
    }
    IOLockUnlock(s->lock);
    return ready < INT_MAX ? (int)ready : INT_MAX;
}

// fcntl(F_SETFL) asks the device with FIONBIO and FIOASYNC and fails when it refuses: a descriptor is made non-blocking
// that way. (The flag itself is the file's: reads and writes get it as IO_NDELAY.)
// TTY-mode channels (/dev/cu.BLTH) also accept POSIX termios and serial ioctls used by bluetoothd's H4 UART transport.
int chanIoctl(dev_t dev, u_long cmd, caddr_t data, int, proc_t)
{
    ChanSlot *s = slotForDev(dev);
    if (!s)
        return ENXIO;
    unsigned long in, out;

    switch (cmd) {
    case FIONBIO:
        return 0;
    case FIOASYNC:
        return *(int *)data ? ENOTTY : 0;   // no SIGIO from here
    case FIONREAD:
        IOLockLock(s->lock);   // (not beside a read, which moves what is counted)
        linux64_chan_state(s->chan, &in, &out);
        IOLockUnlock(s->lock);
        *(int *)data = in < INT_MAX ? (int)in : INT_MAX;
        return 0;
    }

    if (!s->isTty)
        return ENOTTY;

    switch (cmd) {
    case TIOCGETA:
        IOLockLock(s->lock);
        bcopy(&s->tio, data, sizeof(s->tio));
        IOLockUnlock(s->lock);
        return 0;
    case TIOCSETA:
    case TIOCSETAW:
    case TIOCSETAF:
        IOLockLock(s->lock);
        bcopy(data, &s->tio, sizeof(s->tio));
        IOLockUnlock(s->lock);
        return 0;
    case TIOCEXCL:
    case TIOCNXCL:
    case TIOCFLUSH:
    case TIOCSDTR:
    case TIOCCDTR:
    case TIOCMSET:
    case TIOCMBIS:
    case TIOCMBIC:
    case kIOSSIOSPEED:
        return 0;
    case TIOCMGET:
        *(int *)data = TIOCM_CAR | TIOCM_CTS | TIOCM_DSR | TIOCM_DTR | TIOCM_RTS;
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

// Matched on the IOBSD resource: devfs is there. The devices stay for the system's life.
bool XnuChan::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    for (size_t i = 0; i < kNumSlots; i++) {
        gSlots[i].lock = IOLockAlloc();
        gSlots[i].bounce = (uint8_t *)IOMallocData(kBounce);
        initDefaultTermios(&gSlots[i].tio);
        if (!gSlots[i].lock || !gSlots[i].bounce) {
            IOLog("XnuChan: no memory for channel %u\n", gSlots[i].chan);
            return false;
        }
    }
    int major = cdevsw_add(-1, &gCdevsw);
    if (major < 0) {
        IOLog("XnuChan: no character device slot\n");
        return false;
    }
    for (size_t i = 0; i < kNumSlots; i++) {
        ChanSlot *s = &gSlots[i];
        if (!devfs_make_node(makedev(major, s->chan), DEVFS_CHAR, s->owner, s->group, s->mode, "%s", s->devName)) {
            IOLog("XnuChan: no /dev/%s\n", s->devName);
            cdevsw_remove(major, &gCdevsw);
            return false;
        }
        IOLog("XnuChan: /dev/%s (host channel %u)\n", s->devName, s->chan);
    }
    registerService();
    return true;
}

// Module start/stop for the collection's kext entry; the driver starts through IOKit matching.
#include <mach/kmod.h>
extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
