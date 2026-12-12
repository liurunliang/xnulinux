// SPDX-License-Identifier: GPL-2.0-only
/*
 * fki's byte channels in user space: ../../fki_chan.c as it is, on host.h's stand-in for what it uses of Linux. The
 * test is both ends of a channel: the process that has its device open (the file operations, called as the VFS calls
 * them) and the foreign kernel (fki_chan_*), which calls with "interrupts off" where a case says so. What fki_chan.c
 * tells the other side is counted: wakeups of the device's wait queue (and where they ran), host events.
 *
 * Every case starts and ends with both ends of every channel closed. The last ones have threads: a reader or a writer
 * of the device that sleeps and is woken, and bytes streaming both ways at once.
 */
#include "host.h"
#include <sched.h>
#include <unistd.h>

int host_signal, host_irqs_off;
static const void *host_bad;			/* a user address that faults */
static void (*host_copying)(void);		/* what happens while the device copies a write's bytes in */
static int runs;				/* wakeups made on a stack of Linux's: fki_linux_runs_ext's calls */
static unsigned int events;			/* host events raised and not looked at yet */
static int raised;				/* fki_event_raise's calls */
static struct miscdevice *registered[32];
static int nregistered;

unsigned long copy_to_user(void *to, const void *from, unsigned long n)
{
	if (to == host_bad) return n;
	memcpy(to, from, n);
	return 0;
}
unsigned long copy_from_user(void *to, const void *from, unsigned long n)
{
	if (from == host_bad) return n;
	memcpy(to, from, n);
	if (host_copying) host_copying();
	return 0;
}
int misc_register(struct miscdevice *m) { registered[nregistered++] = m; m->this_device = m; return 0; }
void misc_deregister(struct miscdevice *m) { nregistered--; }

#include "../../fki_chan.c"

void fki_linux_runs_ext(void (*fn)(void *), void *arg) { runs++; fn(arg); }
void fki_wake_host(void (*fn)(void *), void *arg) { runs++; fn(arg); }
void fki_event_raise(unsigned int e) { __atomic_or_fetch(&events, e, __ATOMIC_SEQ_CST); __atomic_add_fetch(&raised, 1, __ATOMIC_SEQ_CST); }

static int bad;
#define CK(ok, ...) do { if (!(ok)) { printf("test: "); printf(__VA_ARGS__); printf("\n"); bad = 1; } } while (0)

/* ---- the device's opener ---- */
static struct inode ino;
static struct file dev[FKI_CHANNELS];
static int dev_open_as(struct file *f, unsigned int n, unsigned int flags)
{
	f->private_data = &chans[n].dev;	/* as misc_open() leaves it */
	f->f_flags = flags;
	return chan_fops.open(&ino, f);
}
static int dev_open(unsigned int n, unsigned int flags) { return dev_open_as(&dev[n], n, flags); }
static void dev_close(unsigned int n) { chan_fops.release(&ino, &dev[n]); }
static int dev_again(unsigned int n, unsigned int flags) { dev_close(n); return dev_open(n, flags); }	/* as a process that read the end of its stream */
static long dev_read(unsigned int n, void *buf, size_t len) { return chan_fops.read(&dev[n], buf, len, 0); }
static long dev_write(unsigned int n, const void *buf, size_t len) { return chan_fops.write(&dev[n], buf, len, 0); }
static unsigned int dev_poll(unsigned int n) { return chan_fops.poll(&dev[n], 0); }	/* a look: no entry left on the queue */
static void dev_poller(unsigned int n) { poll_table pt; chan_fops.poll(&dev[n], &pt); }	/* an epoll set has the device */

static int wakes(unsigned int n) { return chans[n].wait.wakes; }
static unsigned int took_events(void) { unsigned int e = events; events = 0; raised = 0; return e; }
static void quiet(void) { for (unsigned int n = 0; n < FKI_CHANNELS; n++) chans[n].wait.wakes = 0; runs = 0; events = 0; raised = 0; }
static void both(unsigned int n, unsigned int flags)	/* both ends open, nothing said yet */
{
	CK(dev_open(n, flags) == 0 && fki_chan_open(n) == 0, "channel %u: its ends do not open", n);
	quiet();
}
static void neither(unsigned int n)
{
	dev_close(n); fki_chan_close(n);
	chans[n].wait.polled = 0;
	CK(chans[n].state == 0, "channel %u: state %#x with both ends closed", n, chans[n].state);
	quiet();
}
/* the stream's bytes: its i-th is seq(i), so that any piece of it can be told from any other */
static unsigned char seq(unsigned long i) { return (unsigned char)(i * 131 + (i >> 8) * 7 + (i >> 16)); }
static void fill(unsigned char *b, unsigned long at, unsigned long n) { for (unsigned long i = 0; i < n; i++) b[i] = seq(at + i); }
static int is_seq(const unsigned char *b, unsigned long at, unsigned long n)
{
	for (unsigned long i = 0; i < n; i++) if (b[i] != seq(at + i)) return 0;
	return 1;
}

/* ---- the cases ---- */

static void c_devices(void)
{
	CK(nregistered == FKI_CHANNELS, "%d devices registered, not %d", nregistered, FKI_CHANNELS);
	for (int n = 0; n < nregistered; n++) {
		char name[32];

		snprintf(name, sizeof(name), "xnu-chan%d", n);
		CK(!strcmp(registered[n]->name, name) && registered[n]->mode == 0600 && registered[n]->fops == &chan_fops,
		    "device %d is %s with mode %o", n, registered[n]->name, registered[n]->mode);
	}
}

static void c_one_open(void)
{
	struct file second = { 0 };

	CK(dev_open(1, 0) == 0, "the device does not open");
	CK(dev_open_as(&second, 1, 0) == -EBUSY, "a second open of the device is not refused with -EBUSY");
	CK(dev_open_as(&second, 0, 0) == 0, "with channel 1's device open, channel 0's does not open");
	chan_fops.release(&ino, &second);
	dev_close(1);
	CK(dev_open(1, 0) == 0, "closed, the device does not open again");
	CK(fki_chan_open(1) == 0, "the foreign end does not open");
	CK(fki_chan_open(1) == -EBUSY, "a second open of the foreign end is not -EBUSY");
	CK(fki_chan_open(FKI_CHANNELS) == -ENODEV, "a channel that is not there is not -ENODEV");
	fki_chan_close(1);
	CK(fki_chan_open(1) == 0, "closed, the foreign end does not open again");
	neither(1);
}

/* 600 KB each way in pieces of every size up to 9 KB, each ring going round twice */
static void c_stream(void)
{
	static unsigned char out[9000], in[9000];
	unsigned long sent = 0, got = 0;
	long n;

	both(0, O_NONBLOCK);
	for (unsigned long piece = 1; sent < 600000; piece = piece * 7 % 8999 + 1) {
		fill(out, sent, piece);
		CK((n = dev_write(0, out, piece)) == (long)piece, "the device's write of %lu at %lu: %ld", piece, sent, n);
		sent += piece;
		while (got < sent) {	/* in pieces of another size */
			n = fki_chan_read(0, in, piece / 3 + 1);
			CK(n > 0 && is_seq(in, got, (unsigned long)n), "the foreign read at %lu: %ld, or not the bytes written", got, n);
			if (n <= 0) return;
			got += (unsigned long)n;
		}
		CK(fki_chan_read(0, in, sizeof(in)) == 0, "a foreign read with none waiting is not 0");
	}
	for (sent = got = 0; sent < 600000;) {
		unsigned long piece = sent % 8999 + 1;

		fill(out, sent, piece);
		CK((n = fki_chan_write(0, out, piece)) == (long)piece, "the foreign write of %lu at %lu: %ld", piece, sent, n);
		sent += piece;
		while (got < sent) {
			n = dev_read(0, in, piece / 2 + 1);
			CK(n > 0 && is_seq(in, got, (unsigned long)n), "the device's read at %lu: %ld, or not the bytes written", got, n);
			if (n <= 0) return;
			got += (unsigned long)n;
		}
		CK(dev_read(0, in, sizeof(in)) == -EAGAIN, "a read of the device with none waiting is not -EAGAIN");
	}
	CK(dev_read(0, in, 0) == 0 && dev_write(0, out, 0) == 0, "a read or a write of no bytes is not 0");
	neither(0);
}

/* A full ring takes the part of a write that fits, then nothing; a byte read makes room for a byte */
static void c_full(void)
{
	unsigned char *big = malloc(CHAN_RING + 100), one;
	unsigned long in, out;
	long n;

	both(1, O_NONBLOCK);
	fill(big, 0, CHAN_RING + 100);
	CK((n = dev_write(1, big, CHAN_RING + 100)) == CHAN_RING, "the device's write of the ring and 100 bytes: %ld, not the ring's size", n);
	CK((n = dev_write(1, big, 100)) == -EAGAIN, "its write into the full ring: %ld, not -EAGAIN", n);
	CK(!(dev_poll(1) & EPOLLOUT), "the device polls writable with its ring full");
	fki_chan_state(1, &in, &out);
	CK(in == CHAN_RING && out == CHAN_RING, "the foreign end sees %lu to read and room for %lu", in, out);
	CK(fki_chan_read(1, &one, 1) == 1 && one == seq(0), "the first byte does not come out");
	CK((dev_poll(1) & EPOLLOUT) && (n = dev_write(1, big + CHAN_RING, 100)) == 1, "after one byte read, a write of 100: %ld, not 1", n);
	CK((n = fki_chan_write(1, big, CHAN_RING + 100)) == CHAN_RING, "the foreign write of the ring and 100 bytes: %ld", n);
	CK((n = fki_chan_write(1, big, 100)) == 0, "its write into the full ring: %ld, not 0", n);
	fki_chan_state(1, &in, &out);
	CK(out == 0, "room for %lu in a full ring", out);
	CK(dev_read(1, &one, 1) == 1 && one == seq(0) && (n = fki_chan_write(1, big + CHAN_RING, 100)) == 1,
	    "after one byte read by the device, a foreign write of 100: %ld, not 1", n);
	free(big);
	neither(1);
}

/* Writes are refused without the other end; a call on an end that is not open is refused too */
static void c_refused(void)
{
	char b[4];
	unsigned long in = 1, out = 1;

	CK(dev_open(1, O_NONBLOCK) == 0, "the device does not open");
	CK(dev_write(1, "abc", 3) == -EPIPE, "the device's write with no foreign end is not -EPIPE");
	CK(fki_chan_read(1, b, 4) == -EBADF && fki_chan_write(1, "abc", 3) == -EBADF, "the foreign end, not open, reads or writes");
	CK(fki_chan_state(1, &in, &out) == 0 && !in && !out, "the state of a foreign end that is not open is not nothing");
	CK(fki_chan_read(FKI_CHANNELS, b, 4) == -ENODEV && fki_chan_write(FKI_CHANNELS, b, 4) == -ENODEV, "a channel that is not there reads or writes");
	dev_close(1);
	CK(fki_chan_open(1) == 0, "the foreign end does not open");
	CK(fki_chan_write(1, "abc", 3) == -EPIPE, "the foreign write with the device not open is not -EPIPE");
	CK(fki_chan_state(1, &in, &out) == 0 && !out, "with the device not open: state not 0, or room for %lu", out);
	CK(dev_open(1, O_NONBLOCK) == 0, "the device does not open");
	host_bad = b;
	CK(dev_write(1, b, 4) == -EFAULT && dev_read(1, b, 4) == -EAGAIN, "a write from an address that faults is not -EFAULT, or left bytes");
	CK(fki_chan_write(1, "abc", 3) == 3 && dev_read(1, b, 4) == -EFAULT, "a read to an address that faults is not -EFAULT");
	host_bad = 0;
	CK(dev_read(1, b, 4) == 3 && !memcmp(b, "abc", 3), "... or lost the bytes it could not deliver");
	neither(1);
}

/*
 * The end of the stream: an end reads it once the other, having been open with it, has closed, and after what the
 * other wrote. Before the other end was open there is none (nothing to read yet). It stays the end when the other end
 * is open again, whose writes find no room meanwhile: until the end that read it closes and opens, or (the foreign
 * kernel's) begins again in one step.
 */
static void c_hup(void)
{
	char b[8];
	unsigned long in, out;

	CK(dev_open(0, O_NONBLOCK) == 0, "the device does not open");
	CK(dev_read(0, b, 8) == -EAGAIN && !(dev_poll(0) & (EPOLLHUP | EPOLLIN | EPOLLOUT)),
	    "before the foreign end was open: the device reads the end of the stream, or polls %#x", dev_poll(0));
	CK(fki_chan_open(0) == 0, "the foreign end does not open");
	CK(dev_poll(0) == (EPOLLOUT | EPOLLWRNORM), "both ends open, nothing written: the device polls %#x", dev_poll(0));
	CK(fki_chan_write(0, "bye", 3) == 3, "the foreign write");
	fki_chan_close(0);
	CK(dev_poll(0) == (EPOLLIN | EPOLLRDNORM | EPOLLHUP), "the foreign end closed with 3 bytes unread: the device polls %#x", dev_poll(0));
	CK(dev_write(0, "x", 1) == -EPIPE, "a write to the closed foreign end is not -EPIPE");
	CK(dev_read(0, b, 8) == 3 && !memcmp(b, "bye", 3), "what the foreign end wrote before it closed is not read");
	CK(dev_read(0, b, 8) == 0 && dev_poll(0) == EPOLLHUP, "then: not the end of the stream (0 bytes), or polls %#x", dev_poll(0));
	CK(fki_chan_open(0) == 0, "the foreign end does not open again");
	CK(dev_read(0, b, 8) == 0 && dev_poll(0) == EPOLLHUP && dev_write(0, "x", 1) == -EPIPE,
	    "the foreign end back: the device's stream is no longer over (it polls %#x)", dev_poll(0));
	CK(fki_chan_state(0, &in, &out) == FKI_CHAN_OPEN && out == 0 && fki_chan_write(0, "new", 3) == 0,
	    "... or the new foreign end's write goes before the device has left the stream that is over (room for %lu)", out);
	CK(dev_again(0, O_NONBLOCK) == 0 && dev_read(0, b, 8) == -EAGAIN && dev_poll(0) == (EPOLLOUT | EPOLLWRNORM),
	    "the device closed and open again: it polls %#x", dev_poll(0));
	CK(fki_chan_state(0, &in, &out) == FKI_CHAN_OPEN && out == CHAN_RING && fki_chan_write(0, "new", 3) == 3 && dev_read(0, b, 8) == 3 && !memcmp(b, "new", 3),
	    "... and the two are not in a new stream (the foreign end's state %#x, room for %lu)", fki_chan_state(0, &in, &out), out);
	/* and the foreign end's view of the device */
	CK(dev_write(0, "ls\n", 3) == 3, "the device's write");
	dev_close(0);	/* as `printf 'ls\n' > /dev/xnu-chan0` leaves it */
	CK(fki_chan_state(0, &in, &out) == FKI_CHAN_HUP && in == 3 && out == 0, "the device closed with 3 bytes unread: state %#x, %lu to read",
	    fki_chan_state(0, &in, &out), in);
	CK(dev_open(0, O_NONBLOCK) == 0, "the device does not open again");	/* the next process, before the end of the first one's stream is read */
	CK(fki_chan_state(0, &in, &out) == (FKI_CHAN_OPEN | FKI_CHAN_HUP) && in == 3 && out == 0, "the device back: state %#x, %lu to read, room for %lu",
	    fki_chan_state(0, &in, &out), in, out);
	CK(dev_write(0, "ps\n", 3) == -EAGAIN && !(dev_poll(0) & (EPOLLOUT | EPOLLHUP)), "its write goes into a stream that is over (it polls %#x)", dev_poll(0));
	CK(fki_chan_read(0, b, 8) == 3 && !memcmp(b, "ls\n", 3), "what the device wrote before it closed is not read");
	CK(fki_chan_state(0, &in, &out) == (FKI_CHAN_OPEN | FKI_CHAN_HUP) && in == 0, "then: not the end of the stream");
	CK(fki_chan_write(0, "x", 1) == -EPIPE, "a foreign write into its stream that is over is not -EPIPE");
	CK(fki_chan_reopen(0) == 0 && fki_chan_state(0, &in, &out) == FKI_CHAN_OPEN && in == 0 && out == CHAN_RING,
	    "the foreign end begins again: state %#x, room for %lu", fki_chan_state(0, &in, &out), out);
	CK(dev_poll(0) == (EPOLLOUT | EPOLLWRNORM) && dev_write(0, "ps\n", 3) == 3 && fki_chan_read(0, b, 8) == 3 && !memcmp(b, "ps\n", 3),
	    "... and the device's write does not go, or arrive");
	CK(dev_write(0, "zz", 2) == 2 && fki_chan_reopen(0) == 0 && fki_chan_read(0, b, 8) == 0, "the foreign end begins again in the middle of a stream: it reads what was written before");
	CK(dev_read(0, b, 8) == 0 && dev_poll(0) == EPOLLHUP, "... or the stream is not over for the device");
	CK(fki_chan_reopen(FKI_CHANNELS) == -ENODEV, "a channel that is not there begins again");
	fki_chan_close(0);
	CK(fki_chan_reopen(0) == -EBADF, "a foreign end that is not open begins again");
	CK(fki_chan_open(0) == 0 && fki_chan_state(0, &in, &out) == FKI_CHAN_OPEN, "the foreign end reopened with the device open: not just open");
	dev_close(0);
	CK(fki_chan_state(0, &in, &out) == 0, "the device, never in a stream with this foreign end, closed: state %#x, not 0 (no end of a stream)",
	    fki_chan_state(0, &in, &out));
	fki_chan_close(0);
	CK(fki_chan_open(0) == 0 && fki_chan_state(0, &in, &out) == 0, "a foreign end opened with the device closed: state %#x, not 0 (no end of a stream)",
	    fki_chan_state(0, &in, &out));
	neither(0);
}

/*
 * An end that opens has nothing to read: what was written to it before is dropped, whoever opens what in between. A
 * write whose reader closes while its bytes are copied in is refused then, and none of it is read later: not by a
 * reader that is open again before the copy is over either.
 */
static void foreign_closes(void) { fki_chan_close(1); }
static void foreign_closes_and_opens(void) { fki_chan_close(1); fki_chan_open(1); }
static void c_reopen(void)
{
	char b[8];
	unsigned long in, out;

	both(1, O_NONBLOCK);
	CK(dev_write(1, "old", 3) == 3 && fki_chan_write(1, "OLD", 3) == 3, "the writes");
	fki_chan_close(1);
	CK(fki_chan_open(1) == 0 && fki_chan_read(1, b, 8) == 0, "the foreign end, opened again, reads what was written to the one before");
	fki_chan_state(1, &in, &out);
	CK(in == 0 && out == 0, "... or sees %lu to read, room for %lu (the device has the end of its stream to read first)", in, out);
	CK(dev_again(1, O_NONBLOCK) == 0 && dev_read(1, b, 8) == -EAGAIN, "the device, opened again, reads what was written to the one before");
	CK(dev_write(1, "new", 3) == 3 && fki_chan_read(1, b, 8) == 3 && !memcmp(b, "new", 3), "the new session's bytes do not arrive");
	host_copying = foreign_closes;
	CK(dev_write(1, "late", 4) == -EPIPE, "a write whose reader closed while it was copied in is not -EPIPE");
	host_copying = 0;
	CK(fki_chan_open(1) == 0 && fki_chan_read(1, b, 8) == 0, "... or the next opener reads it");
	CK(dev_again(1, O_NONBLOCK) == 0 && dev_write(1, "ok", 2) == 2 && fki_chan_read(1, b, 8) == 2, "a new stream's bytes do not arrive");
	host_copying = foreign_closes_and_opens;
	CK(dev_write(1, "late", 4) == -EPIPE, "a write whose reader closed and opened again while it was copied in is not -EPIPE");
	host_copying = 0;
	fki_chan_state(1, &in, &out);
	CK(fki_chan_read(1, b, 8) == 0 && in == 0, "... or the new opener reads it (%lu bytes wait)", in);
	CK(dev_read(1, b, 8) == 0 && dev_poll(1) == EPOLLHUP, "... or the stream is not over for the writer");
	neither(1);
}

/* The foreign kernel is told (a host event) when it may be waiting for what the device's side did, and not otherwise */
static void c_events(void)
{
	static unsigned char big[CHAN_RING];
	char b[8];

	CK(dev_open(1, O_NONBLOCK) == 0, "the device does not open");
	dev_close(1);
	CK(dev_open(1, O_NONBLOCK) == 0 && !raised, "the device opened and closed with no foreign end: %d events", raised);
	CK(fki_chan_open(1) == 0 && !raised, "the foreign end's own open is an event to itself");
	CK(dev_write(1, "a", 1) == 1 && raised == 1 && took_events() == FKI_EVENT_CHAN(1), "a write into the empty ring: not the channel's event, once");
	CK(dev_write(1, "b", 1) == 1 && !raised, "a write into a ring with bytes in it: an event");
	CK(fki_chan_read(1, b, 8) == 2 && dev_write(1, "c", 1) == 1 && took_events() == FKI_EVENT_CHAN(1), "a write into the ring emptied again: no event");
	CK(fki_chan_write(1, "x", 1) == 1 && dev_read(1, b, 1) == 1 && !raised, "a read from a ring that was not full: an event");
	CK(fki_chan_write(1, big, CHAN_RING) == CHAN_RING && dev_read(1, b, 1) == 1 && took_events() == FKI_EVENT_CHAN(1),
	    "a read from the full ring: no event");
	CK(dev_read(1, b, 1) == 1 && !raised, "the next read: an event");
	dev_close(1);
	CK(took_events() == FKI_EVENT_CHAN(1), "the device's close: no event");
	CK(dev_open(1, O_NONBLOCK) == 0 && took_events() == FKI_EVENT_CHAN(1), "the device's open: no event");
	CK(dev_open(0, O_NONBLOCK) == 0 && !raised, "channel 0's device opens: an event, with its foreign end not open");
	dev_close(0);
	neither(1);
}

/*
 * The device's sleepers are woken when they may be waiting for what the foreign kernel did, and not otherwise; from
 * inside fki_enter() (interrupts off) on a stack of Linux's.
 */
static void c_wakes(void)
{
	static unsigned char big[CHAN_RING];
	char b[8];

	both(1, O_NONBLOCK);
	CK(fki_chan_write(1, "a", 1) == 1 && !wakes(1), "nobody sleeps or polls, and the queue is woken");
	CK(dev_read(1, b, 8) == 1, "the read");
	dev_poller(1);
	host_irqs_off = 1;
	CK(fki_chan_write(1, "a", 1) == 1 && wakes(1) == 1 && runs == 1, "a write into the empty ring: %d wakeups, %d on a stack of Linux's", wakes(1), runs);
	CK(fki_chan_write(1, "b", 1) == 1 && wakes(1) == 1, "a write into a ring with bytes in it: a wakeup");
	CK(dev_read(1, b, 8) == 2 && fki_chan_write(1, "c", 1) == 1 && wakes(1) == 2 && runs == 2, "a write into the ring emptied again: no wakeup");
	CK(dev_write(1, "x", 1) == 1 && fki_chan_read(1, b, 1) == 1 && wakes(1) == 2, "a read from a ring that was not full: a wakeup");
	CK(dev_write(1, big, CHAN_RING) == CHAN_RING && fki_chan_read(1, b, 1) == 1 && wakes(1) == 3 && runs == 3, "a read from the full ring: no wakeup");
	CK(fki_chan_read(1, b, 1) == 1 && wakes(1) == 3, "the next read: a wakeup");
	fki_chan_close(1);
	CK(wakes(1) == 4 && runs == 4, "the foreign end's close: no wakeup");
	host_irqs_off = 0;	/* xnu.ko's own end, opened from its init: ordinary Linux context */
	CK(fki_chan_open(1) == 0 && wakes(1) == 5 && runs == 4, "the foreign end's open, interrupts on: %d wakeups, %d on another stack", wakes(1), runs);
	CK(!wakes(0), "channel 0's queue was woken for channel 1");
	neither(1);
}

/*
 * A poll beside a read or a write of the same file reads a ring's two indices while one of them moves: it is told
 * there is something (never more than the ring holds), not a number that wrapped.
 */
static void c_beside(void)
{
	struct chan_ring r = { .head = CHAN_RING + 5, .tail = 0 };	/* a tail from before the reader took more */

	CK(ring_bytes(&r) == CHAN_RING, "bytes with an old tail: %u, not the ring's size", ring_bytes(&r));
	r = (struct chan_ring){ .head = 0, .tail = 5 };			/* a head from before the writer added more */
	CK(ring_room(&r) == CHAN_RING, "room with an old head: %u, not the ring's size", ring_room(&r));
	r = (struct chan_ring){ .head = 0xfffffff0u + 100, .tail = 0xfffffff0u };	/* the indices run free, round the u32 */
	CK(ring_bytes(&r) == 100 && ring_room(&r) == CHAN_RING - 100, "100 bytes across the indices' wrap: %u, room for %u", ring_bytes(&r), ring_room(&r));
}

/* ---- with threads ---- */

static void until(const int *what, int is) { while (__atomic_load_n(what, __ATOMIC_SEQ_CST) != is) sched_yield(); }

struct io { unsigned int n; int write; unsigned char *buf; size_t len; long result; };
static void *io_thread(void *p)
{
	struct io *io = p;

	io->result = io->write ? dev_write(io->n, io->buf, io->len) : dev_read(io->n, io->buf, io->len);
	return 0;
}

/* A read or a write of the device that has to wait sleeps, until the foreign kernel gives it what it waits for */
static void c_sleep(void)
{
	static unsigned char big[CHAN_RING + 10], in[CHAN_RING];
	struct io io = { 1, 0, in, sizeof(in), 0 };
	pthread_t t;

	both(1, 0);
	host_irqs_off = 1;
	pthread_create(&t, 0, io_thread, &io); until(&chans[1].wait.sleepers, 1);
	CK(fki_chan_write(1, "wake", 4) == 4, "the foreign write");
	pthread_join(t, 0);
	CK(io.result == 4 && !memcmp(in, "wake", 4), "a read that slept on the empty ring: %ld, not the 4 bytes then written", io.result);

	fill(big, 0, sizeof(big));
	io = (struct io){ 1, 1, big, sizeof(big), 0 };	/* 10 bytes more than fit */
	pthread_create(&t, 0, io_thread, &io); until(&chans[1].wait.sleepers, 1);
	CK(fki_chan_read(1, in, 4) == 4, "the foreign read");	/* room for 4 of the 10: it sleeps again */
	until(&chans[1].wait.sleepers, 1);
	CK(fki_chan_read(1, in + 4, sizeof(in) - 4) == CHAN_RING - 4, "the foreign read of the rest of the ring");
	pthread_join(t, 0);
	CK(io.result == (long)sizeof(big), "a write that slept on the full ring: %ld, not all %zu bytes", io.result, sizeof(big));
	CK(is_seq(in, 0, CHAN_RING) && fki_chan_read(1, in, sizeof(in)) == 10 && is_seq(in, CHAN_RING, 10), "... or not its bytes, in order");

	io = (struct io){ 1, 0, in, sizeof(in), 0 };
	pthread_create(&t, 0, io_thread, &io); until(&chans[1].wait.sleepers, 1);
	fki_chan_close(1);
	pthread_join(t, 0);
	CK(io.result == 0, "a read asleep when the foreign end closes: %ld, not the end of the stream", io.result);
	CK(fki_chan_open(1) == 0 && dev_again(1, 0) == 0 && dev_write(1, big, CHAN_RING) == CHAN_RING, "the ring filled again");
	io = (struct io){ 1, 1, big, 10, 0 };
	pthread_create(&t, 0, io_thread, &io); until(&chans[1].wait.sleepers, 1);
	fki_chan_close(1);
	pthread_join(t, 0);
	CK(io.result == -EPIPE, "a write asleep when the foreign end closes: %ld, not -EPIPE", io.result);

	/* the next process's write, the foreign end not yet at the end of the stream before: asleep until that end begins again */
	CK(fki_chan_open(1) == 0 && dev_again(1, 0) == 0 && dev_again(1, 0) == 0, "the ends do not open");
	io = (struct io){ 1, 1, big, 10, 0 };
	pthread_create(&t, 0, io_thread, &io); until(&chans[1].wait.sleepers, 1);
	CK(fki_chan_read(1, in, sizeof(in)) == 0 && fki_chan_reopen(1) == 0, "the foreign end reads bytes of the stream that is over, or does not begin again");
	pthread_join(t, 0);
	CK(io.result == 10 && fki_chan_read(1, in, sizeof(in)) == 10 && is_seq(in, 0, 10), "a write asleep until the foreign end began again: %ld, not its 10 bytes", io.result);

	CK(dev_again(1, 0) == 0 && fki_chan_reopen(1) == 0, "the ends do not begin again");
	io = (struct io){ 1, 0, in, sizeof(in), 0 };
	pthread_create(&t, 0, io_thread, &io); until(&chans[1].wait.sleepers, 1);
	__atomic_store_n(&host_signal, 1, __ATOMIC_SEQ_CST); wake_up_interruptible(&chans[1].wait);
	pthread_join(t, 0);
	host_signal = 0;
	CK(io.result == -ERESTARTSYS, "a read asleep when a signal comes: %ld, not -ERESTARTSYS", io.result);
	host_irqs_off = 0;
	neither(1);
}

/*
 * 16 MB each way at once: a thread writes the device and another reads it (both sleeping when they must), this one is
 * the foreign kernel, which never waits. Every byte arrives once, in order.
 */
#define FLOW (16UL << 20)
static void *flow_writer(void *p)
{
	static unsigned char b[70000];
	unsigned long sent = 0;

	while (sent < FLOW) {
		unsigned long piece = min(sent % 69997 + 1, FLOW - sent);

		fill(b, sent, piece);
		if (dev_write(1, b, piece) != (long)piece) return "the device's write did not take all of a piece";
		sent += piece;
	}
	return 0;
}
static void *flow_reader(void *p)
{
	static unsigned char b[50000];
	unsigned long got = 0;

	while (got < FLOW) {
		long n = dev_read(1, b, sizeof(b));

		if (n <= 0 || !is_seq(b, got, (unsigned long)n)) return "the device read an error, or not the bytes written, in order";
		got += (unsigned long)n;
	}
	return 0;
}
static void c_flow(void)
{
	static unsigned char in[30011], out[40009];
	unsigned long got = 0, sent = 0;
	pthread_t w, r;
	void *we, *re;

	both(1, 0);
	host_irqs_off = 1;
	pthread_create(&w, 0, flow_writer, 0); pthread_create(&r, 0, flow_reader, 0);
	while (got < FLOW || sent < FLOW) {
		long n = fki_chan_read(1, in, got % sizeof(in) + 1);

		if (n < 0 || !is_seq(in, got, (unsigned long)n)) { CK(0, "the foreign read at %lu: %ld, or not the bytes written", got, n); break; }
		got += (unsigned long)n;
		if (sent < FLOW) {
			unsigned long piece = min(sent % sizeof(out) + 1, FLOW - sent);

			fill(out, sent, piece);
			n = fki_chan_write(1, out, piece);
			if (n < 0) { CK(0, "the foreign write at %lu: %ld", sent, n); break; }
			sent += (unsigned long)n;
		}
	}
	if (bad) exit(1);	/* the threads would wait for good */
	pthread_join(w, &we); pthread_join(r, &re);
	CK(!we && !re, "%s", we ? (char *)we : (char *)re);
	CK(wakes(1) > 0 && wakes(1) == runs, "%d wakeups, %d of them on a stack of Linux's: the foreign kernel's are all there", wakes(1), runs);
	host_irqs_off = 0;
	neither(1);
}

static const struct { const char *what; void (*run)(void); } cases[] = {
	{ "the devices: /dev/xnu-chan0 and /dev/xnu-chan1, root's", c_devices },
	{ "one open of each end at a time: -EBUSY for another", c_one_open },
	{ "bytes each way in pieces of any size, in order, round the ring", c_stream },
	{ "a full ring takes the part that fits, then nothing (the device: -EAGAIN, the foreign kernel: 0)", c_full },
	{ "a write without the other end is -EPIPE; an end that is not open, a channel that is not there, an address that faults", c_refused },
	{ "the end of the stream: after the other end closed and its last bytes, not before it was ever open, kept until this end leaves it", c_hup },
	{ "an end that opens has nothing to read, not what a writer was still copying in when it opened either", c_reopen },
	{ "a ring read by another thread than its reader or writer: something, never a wrapped number", c_beside },
	{ "host events: bytes into an empty ring, room in a full one, the device's open and close; none otherwise", c_events },
	{ "wakeups of the device's sleepers: the same on the other side, on a stack of Linux's from inside fki_enter()", c_wakes },
	{ "a read or a write of the device sleeps until the foreign kernel gives it bytes, room, its close, a new stream, or a signal comes", c_sleep },
	{ "16 MB each way at once, the device's reader and writer sleeping, the foreign kernel never: every byte once, in order", c_flow },
};

int main(void)
{
	unsigned failed = 0;

	alarm(600);	/* a sleeper that is never woken would wait for good: the test ends there, killed */
	if (fki_chan_init()) { printf("fki_chan_init failed\n"); return 2; }
	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		bad = 0;
		cases[i].run();
		printf("%s %u - %s\n", bad ? "not ok" : "ok", i + 1, cases[i].what);
		failed += bad;
		fflush(stdout);
	}
	fki_chan_exit();
	if (nregistered) { printf("test: %d devices still registered after the exit\n", nregistered); failed++; }
	if (failed) printf("fki channels: %u cases FAILED\n", failed);
	else printf("fki channels: pass\n");
	return failed != 0;
}
