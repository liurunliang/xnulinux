// SPDX-License-Identifier: GPL-2.0-only
/*
 * User-space ASan + UBSan unit tests for FKI v6 fki_shm.c and fki_bus.c.
 */
#define _GNU_SOURCE
#include "host.h"

int host_irqs_off;
u64 host_mono_ns = 10000000000ULL;
static unsigned int host_events;
static int host_event_raises;
static int host_runs_ext;
static struct miscdevice *registered[16];
static int nregistered;
static unsigned long last_mmap_pfn;
static unsigned long last_mmap_size;
static struct {
	unsigned long addr;
	unsigned long pfn;
	unsigned long size;
} mmap_log[32];
static unsigned int mmap_log_n;
static int host_fsyncs;
static int host_discards;

unsigned long copy_to_user(void *to, const void *from, unsigned long n)
{
	memcpy(to, from, n);
	return 0;
}
unsigned long copy_from_user(void *to, const void *from, unsigned long n)
{
	memcpy(to, from, n);
	return 0;
}
int misc_register(struct miscdevice *m)
{
	registered[nregistered++] = m;
	m->this_device = m;
	return 0;
}
void misc_deregister(struct miscdevice *m)
{
	m->this_device = NULL;
	nregistered--;
}
int remap_pfn_range(struct vm_area_struct *vma, unsigned long addr, unsigned long pfn,
		    unsigned long size, unsigned long prot)
{
	(void)vma; (void)prot;
	last_mmap_pfn = pfn;
	last_mmap_size = size;
	if (mmap_log_n < 32) {
		mmap_log[mmap_log_n].addr = addr;
		mmap_log[mmap_log_n].pfn = pfn;
		mmap_log[mmap_log_n].size = size;
		mmap_log_n++;
	}
	return 0;
}
struct file *filp_open(const char *path, int flags, int mode)
{
	int fd = open(path, flags, mode);
	struct stat st;
	struct file *f;

	if (fd < 0)
		return ERR_PTR(-errno);
	if (fstat(fd, &st) < 0) {
		int e = errno;
		close(fd);
		return ERR_PTR(-e);
	}
	f = calloc(1, sizeof(*f));
	if (!f) {
		close(fd);
		return ERR_PTR(-ENOMEM);
	}
	f->fd = fd;
	f->ino.size = st.st_size;
	f->mapping.host = &f->ino;
	f->f_mapping = &f->mapping;
	return f;
}
int filp_close(struct file *f, void *id)
{
	(void)id;
	if (!f)
		return 0;
	close(f->fd);
	free(f);
	return 0;
}
loff_t i_size_read(const struct inode *ino) { return ino->size; }
ssize_t kernel_read(struct file *f, void *buf, size_t count, loff_t *pos)
{
	ssize_t r = pread(f->fd, buf, count, *pos);
	if (r < 0) return -errno;
	*pos += r;
	return r;
}
ssize_t kernel_write(struct file *f, const void *buf, size_t count, loff_t *pos)
{
	ssize_t r = pwrite(f->fd, buf, count, *pos);
	if (r < 0) return -errno;
	*pos += r;
	return r;
}
int vfs_fsync(struct file *f, int datasync)
{
	(void)datasync;
	host_fsyncs++;
	return fsync(f->fd) < 0 ? -errno : 0;
}
int vfs_fallocate(struct file *f, int mode, loff_t offset, loff_t len)
{
	(void)f; (void)mode; (void)offset; (void)len;
	host_discards++;
	return 0;
}

void fki_linux_runs_ext(void (*fn)(void *), void *arg)
{
	int saved = host_irqs_off;
	host_runs_ext++;
	fn(arg);
	host_irqs_off = saved;
}
void fki_wake_host(void (*fn)(void *), void *arg)
{
	fki_linux_runs_ext(fn, arg);
}
void fki_event_raise(unsigned int e)
{
	__atomic_or_fetch(&host_events, e, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&host_event_raises, 1, __ATOMIC_SEQ_CST);
}

#include "../../fki_shm.c"
#include "../../fki_bus.c"

long fki_file_rw_unlocked(void *file, int write, void *buf, unsigned long len, fki_u64 off)
{
	struct file *f = file;
	loff_t pos = (loff_t)off;
	ssize_t r;

	if (!f)
		return -EBADF;
	if (!len)
		return 0;
	r = write ? kernel_write(f, buf, len, &pos) : kernel_read(f, buf, len, &pos);
	return (long)r;
}

long fki_file_rw_sg_unlocked(void *file, int write, const struct fki_disk_sg_seg *segs,
			     unsigned int nr_segs, fki_u64 off)
{
	unsigned long done = 0;
	long ret = 0;

	for (unsigned int i = 0; i < nr_segs; i++) {
		long r = fki_file_rw_unlocked(file, write, (void *)(unsigned long)segs[i].addr,
					      segs[i].len, off + done);
		if (r < 0) {
			ret = r;
			break;
		}
		done += (unsigned long)r;
		if ((unsigned long)r < segs[i].len)
			break;
	}
	return (ret < 0 && !done) ? ret : (long)done;
}

#define TEST_NET_Q 128
static struct {
	uint8_t data[TEST_NET_Q][1600];
	unsigned int len[TEST_NET_Q];
	unsigned int head, tail, count;
	int alloc_fail_next;
} test_rxq, test_txq;

static void test_net_reset(void)
{
	memset(&test_rxq, 0, sizeof(test_rxq));
	memset(&test_txq, 0, sizeof(test_txq));
}

long fki_net_tx_batch(const struct fki_net_frame_desc *descs, unsigned int count,
		      const void *arena, unsigned long arena_len)
{
	unsigned int sent = 0;

	if (!descs || !arena || !arena_len || !count || count > FKI_NET_BATCH_MAX)
		return -EINVAL;
	host_runs_ext++;
	for (unsigned int i = 0; i < count; i++) {
		uint32_t off = descs[i].offset, flen = descs[i].len;
		if (flen < 14 || flen > 1518 || (unsigned long)off > arena_len ||
		    (unsigned long)flen > arena_len - (unsigned long)off)
			continue;
		if (test_txq.count >= TEST_NET_Q)
			break;
		unsigned int idx = (test_txq.tail++) % TEST_NET_Q;
		memcpy(test_txq.data[idx], (const uint8_t *)arena + off, flen);
		test_txq.len[idx] = flen;
		test_txq.count++;
		sent++;
	}
	return sent ? (long)sent : -EINVAL;
}

long fki_net_rx_batch(struct fki_net_frame_desc *descs, unsigned int max_frames,
		      void *arena, unsigned long arena_len)
{
	unsigned long off = 0;
	unsigned int got = 0;

	if (!descs || !arena || !arena_len || !max_frames || max_frames > FKI_NET_BATCH_MAX)
		return -EINVAL;
	if (test_rxq.count == 0)
		return 0; /* lockless empty fastpath: does not bump host_runs_ext */
	host_runs_ext++;
	while (got < max_frames && test_rxq.count > 0) {
		unsigned int idx = test_rxq.head % TEST_NET_Q;
		unsigned int flen = test_rxq.len[idx];
		if (off >= arena_len || (unsigned long)flen > arena_len - off) {
			if (got == 0) {
				test_rxq.head++;
				test_rxq.count--;
				return -EMSGSIZE;
			}
			break; /* preserve remaining frame at head */
		}
		memcpy((uint8_t *)arena + off, test_rxq.data[idx], flen);
		descs[got].offset = (fki_u32)off;
		descs[got].len = flen;
		got++;
		off = (off + flen + 7UL) & ~7UL;
		test_rxq.head++;
		test_rxq.count--;
	}
	return (long)got;
}

static int bad;
#define CK(ok, ...) do { if (!(ok)) { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); bad = 1; } } while (0)

static unsigned int take_events(void)
{
	unsigned int e = host_events;
	host_events = 0;
	host_event_raises = 0;
	return e;
}

static struct inode dummy_ino;

static void make_tmp_disk(char *path, size_t cap, size_t sz, uint8_t fill)
{
	snprintf(path, cap, "/tmp/fki-bus-test-XXXXXX");
	int fd = mkstemp(path);
	CK(fd >= 0, "mkstemp failed");
	uint8_t buf[4096];
	memset(buf, fill, sizeof(buf));
	size_t done = 0;
	while (done < sz) {
		size_t n = sz - done < sizeof(buf) ? sz - done : sizeof(buf);
		ssize_t w = write(fd, buf, n);
		CK(w == (ssize_t)n, "write tmp disk failed");
		done += n;
	}
	close(fd);
}

static void t_devices_and_table(void)
{
	struct file bf = {};
	struct fki_bus_uapi_info info = {};
	struct fki_bus_uapi_dev_list list = {};
	struct fki_bus_dev guest_devs[FKI_BUS_MAX_DEVS];
	struct fki_bus_req req = {};

	CK(nregistered == 6, "expected 6 miscdevices (fki-bus, xnu-input, xnu-fb, xnu-audio, xnu-clip, xnu-cursor), got %d", nregistered);
	CK(bus_fops.open(&dummy_ino, &bf) == 0, "open /dev/fki-bus failed");
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_GET_INFO, (unsigned long)&info) == 0, "GET_INFO failed");
	CK(info.fki_version == 6 && info.max_extdisks == 8 && info.max_chans == 16 && info.max_shm_slots == 8,
	   "unexpected info v=%u ext=%u ch=%u shm=%u", info.fki_version, info.max_extdisks, info.max_chans, info.max_shm_slots);

	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_DEV_LIST, (unsigned long)&list) == 0, "DEV_LIST failed");
	CK(list.count >= 5, "expected >=5 initial device table entries, got %u", list.count);

	/* Dynamic custom device registration (no fki.h changes needed for future devices). */
	take_events();
	struct fki_bus_uapi_dev cam = {
		.type = 10, .unit = 0, .flags = FKI_DEV_FLAG_PRESENT,
		.shm_slot = 4, .chan = 4, .arg0 = 1280, .arg1 = 720,
	};
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_DEV_SET, (unsigned long)&cam) == 0, "DEV_SET cam failed");
	CK((take_events() & FKI_EVENT_BUS) != 0, "DEV_SET did not raise FKI_EVENT_BUS");
	/* Idempotent re-set must NOT raise spurious guest wakeup. */
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_DEV_SET, (unsigned long)&cam) == 0, "repeat DEV_SET failed");
	CK(take_events() == 0, "idempotent DEV_SET raised spurious event");

	/* Guest reads Device Table via fki_bus_op. */
	req.op = FKI_BUS_OP_TABLE_READ;
	req.buf = guest_devs;
	req.len = sizeof(guest_devs);
	long n = fki_bus_op(&req);
	CK(n == (long)(list.count + 1), "TABLE_READ returned %ld, expected %u", n, list.count + 1);
	int found_cam = 0;
	for (long i = 0; i < n; i++) {
		if (guest_devs[i].type == 10 && guest_devs[i].arg0 == 1280)
			found_cam = 1;
	}
	CK(found_cam, "guest TABLE_READ missing registered custom device");

	bus_fops.release(&dummy_ino, &bf);
}

static void t_shm_unified_and_aliases(void)
{
	struct file bf = {}, fb_alias = {}, aud_alias = {};
	__u32 slot = FKI_BUS_SHM_FB;
	struct fki_bus_uapi_shm_info sh = {};
	struct xnu_fb_info legacy_fb = {};
	struct xnu_simple_shm_info legacy_aud = {};
	poll_table pt = {};
	struct vm_area_struct vma = {};

	take_events();
	fki_u64 meta0 = (1920ULL << 32) | 1080ULL;
	fki_u64 meta1 = ((1920ULL * 4ULL) << 32) | (2ULL << 16) | 60ULL;
	CK(fki_shm_register(FKI_SHM_FB, 0x200000000ULL, 1920 * 1080 * 4, meta0, meta1) == 0, "FB register failed");
	CK(fki_shm_register(FKI_SHM_AUDIO, 0x201000000ULL, 256 * 1024, 0, 0) == 0, "AUDIO register failed");
	CK((take_events() & FKI_EVENT_BUS) != 0, "SHM register should raise FKI_EVENT_BUS");

	/* Bind /dev/fki-bus fd to FB SHM slot and mmap + poll. */
	CK(bus_fops.open(&dummy_ino, &bf) == 0, "open bus failed");
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_BIND_SHM, (unsigned long)&slot) == 0, "BIND_SHM failed");
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_SHM_INFO, (unsigned long)&sh) == 0, "SHM_INFO failed");
	CK((sh.flags & FKI_SHM_FLAG_ACTIVE) && !(sh.flags & FKI_SHM_FLAG_NOTIFIED), "initial flags %#x", sh.flags);
	CK(sh.meta0 == meta0 && sh.init_meta0 == meta0, "meta0 mismatch");

	vma.vm_start = 0x10000;
	vma.vm_end = 0x10000 + 4096;
	vma.vm_pgoff = 0;
	CK(bus_fops.mmap(&bf, &vma) == 0 && last_mmap_pfn == (0x200000000ULL >> 12), "FB mmap failed");

	/* Poll before notify is quiet; guest notify from IRQs-off sets NOTIFIED and wakes poll. */
	CK(bus_fops.poll(&bf, &pt) == 0, "poll should be 0 before notify");
	host_irqs_off = 1;
	host_runs_ext = 0;
	struct fki_bus_req nreq = {
		.op = FKI_BUS_OP_SHM_NOTIFY,
		.unit = FKI_SHM_FB,
		.arg0 = (2560ULL << 32) | 1440ULL,
		.arg1 = 2560ULL * 4ULL,
	};
	CK(fki_bus_op(&nreq) == 0, "SHM_NOTIFY failed");
	host_irqs_off = 0;
	CK(host_runs_ext == 1, "IRQs-off SHM_NOTIFY must wake via fki_linux_runs_ext");
	CK((bus_fops.poll(&bf, NULL) & EPOLLIN) != 0, "poll should report EPOLLIN after notify");

	/* Legacy /dev/xnu-fb and /dev/xnu-audio compat ioctls still work identically. */
	fb_alias.private_data = &shm_alias_devs[FKI_SHM_FB];
	CK(shm_alias_fops.open(&dummy_ino, &fb_alias) == 0, "open legacy fb failed");
	CK(shm_alias_fops.unlocked_ioctl(&fb_alias, XNU_FB_GET_INFO, (unsigned long)&legacy_fb) == 0, "XNU_FB_GET_INFO failed");
	CK(legacy_fb.width == 2560 && legacy_fb.height == 1440 && legacy_fb.native_width == 1920 &&
	   legacy_fb.native_height == 1080 && legacy_fb.scale_hint == 2 && legacy_fb.refresh_hz == 60 &&
	   (legacy_fb.flags & 3U) == 3U, "legacy fb info mismatch");

	aud_alias.private_data = &shm_alias_devs[FKI_SHM_AUDIO];
	CK(shm_alias_fops.open(&dummy_ino, &aud_alias) == 0, "open legacy audio failed");
	CK(shm_alias_fops.unlocked_ioctl(&aud_alias, XNU_AUDIO_GET_INFO, (unsigned long)&legacy_aud) == 0, "AUDIO_GET_INFO failed");
	CK(legacy_aud.size == 256 * 1024 && (legacy_aud.flags & 1U), "legacy audio info mismatch");

	fki_shm_unregister(FKI_SHM_FB);
	CK(bus_fops.poll(&bf, NULL) == EPOLLHUP, "unregistered SHM must poll EPOLLHUP");
	fki_shm_unregister(FKI_SHM_AUDIO);
	shm_alias_fops.release(&dummy_ino, &fb_alias);
	shm_alias_fops.release(&dummy_ino, &aud_alias);
	bus_fops.release(&dummy_ino, &bf);
}

static void t_input_event_driven(void)
{
	struct file bf = {};
	struct { uint16_t type, code; int32_t value; } evs[3] = {
		{ 1, 30, 1 }, { 0, 0, 0 }, { 1, 30, 0 }
	}, out[4] = {};
	struct fki_bus_uapi_input wr = {
		.events_ptr = (uint64_t)(uintptr_t)evs,
		.count = 3,
	};
	struct fki_bus_req rd = {
		.op = FKI_BUS_OP_INPUT_READ,
		.buf = out,
		.len = sizeof(out),
	};

	CK(bus_fops.open(&dummy_ino, &bf) == 0, "open bus failed");
	take_events();
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_INPUT_WRITE, (unsigned long)&wr) == 0, "INPUT_WRITE failed");
	CK(wr.written == 3, "expected 3 events written, got %u", wr.written);
	CK((take_events() & FKI_EVENT_INPUT) != 0, "INPUT_WRITE must raise FKI_EVENT_INPUT");

	CK(fki_bus_op(&rd) == 24 && out[0].code == 30 && out[0].value == 1 && out[2].value == 0,
	   "INPUT_READ mismatch (ret=%lld)", (long long)rd.result);
	CK(fki_bus_op(&rd) == 0, "empty input ring must return 0");

	/* Alias /dev/xnu-input write also raises FKI_EVENT_INPUT. */
	take_events();
	CK(input_alias_fops.write(&bf, (const char *)evs, 16, NULL) == 16, "alias write failed");
	CK((take_events() & FKI_EVENT_INPUT) != 0, "alias write must raise FKI_EVENT_INPUT");

	struct fki_bus_req rst = { .op = FKI_BUS_OP_RESET };
	CK(fki_bus_op(&rst) == 0 && fki_bus_op(&rd) == 0, "RESET must clear input ring");
	bus_fops.release(&dummy_ino, &bf);
}

static void t_power_and_backlight_push(void)
{
	struct file bf = {};
	struct fki_bus_uapi_power p = {
		.ac_online = 0, .battery_present = 1, .charging = 0, .charged = 0,
		.capacity_pct = 73, .current_mah = 3650, .max_mah = 5000,
		.voltage_mv = 11400, .amperage_ma = -900, .cycle_count = 42,
		.time_remaining_min = 240, .adapter_watts = 0, .lid_closed = 1,
	};
	struct fki_bus_power gout = {};
	struct fki_bus_req req = { .op = FKI_BUS_OP_POWER_READ, .buf = &gout, .len = sizeof(gout) };

	CK(bus_fops.open(&dummy_ino, &bf) == 0, "open bus failed");
	/* Default state before push is AC online, no battery. */
	CK(fki_bus_op(&req) == 0 && gout.ac_online == 1 && gout.battery_present == 0, "default power mismatch");

	take_events();
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_POWER_SET, (unsigned long)&p) == 0, "POWER_SET failed");
	CK((take_events() & (FKI_EVENT_POWER | FKI_EVENT_BUS)) == (FKI_EVENT_POWER | FKI_EVENT_BUS),
	   "POWER_SET must raise FKI_EVENT_POWER | FKI_EVENT_BUS");
	/* Repeating identical power state must NOT wake guest. */
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_POWER_SET, (unsigned long)&p) == 0, "repeat POWER_SET failed");
	CK(take_events() == 0, "identical POWER_SET raised spurious event");

	CK(fki_bus_op(&req) == 0 && gout.ac_online == 0 && gout.battery_present == 1 &&
	   gout.capacity_pct == 73 && gout.lid_closed == 1 && gout.amperage_ma == -900,
	   "guest POWER_READ mismatch");

	/* Backlight bidirectional flow: host pushes initial, guest requests change -> wakes host poll. */
	struct fki_bus_uapi_backlight bl = { .present = 1, .current_val = 500, .max_val = 1000 };
	poll_table pt = {};
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_BACKLIGHT_SET, (unsigned long)&bl) == 0, "BACKLIGHT_SET failed");
	CK(bus_fops.poll(&bf, &pt) == 0, "bus poll should be quiet before guest backlight req");

	host_irqs_off = 1;
	struct fki_bus_req blset = { .op = FKI_BUS_OP_BACKLIGHT_SET, .arg0 = 256, .arg1 = 1024 };
	CK(fki_bus_op(&blset) == 0, "guest BACKLIGHT_SET failed");
	host_irqs_off = 0;

	CK((bus_fops.poll(&bf, NULL) & EPOLLIN) != 0, "guest BACKLIGHT_SET must wake /dev/fki-bus poll");
	struct fki_bus_uapi_info info = {};
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_GET_INFO, (unsigned long)&info) == 0, "GET_INFO failed");
	CK((info.host_events & FKI_BUS_HOST_EV_BACKLIGHT) != 0, "missing HOST_EV_BACKLIGHT");
	struct fki_bus_uapi_backlight_req breq = {};
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_BACKLIGHT_TAKE_REQ, (unsigned long)&breq) == 0, "TAKE_REQ failed");
	CK(breq.pending == 1 && breq.val == 256 && breq.max_scale == 1024, "unexpected backlight req");

	struct fki_bus_backlight gbl = {};
	struct fki_bus_req blget = { .op = FKI_BUS_OP_BACKLIGHT_GET, .buf = &gbl, .len = sizeof(gbl) };
	CK(fki_bus_op(&blget) == 0 && gbl.present == 1 && gbl.current_val == 250 && gbl.max_val == 1000,
	   "optimistic backlight update mismatch (%u/%u)", gbl.current_val, gbl.max_val);

	bus_fops.release(&dummy_ino, &bf);
}

static void t_extdisk_multislot(void)
{
	struct file bf = {};
	char p0[128], p1[128];
	make_tmp_disk(p0, sizeof(p0), 65536, 0xA5);
	make_tmp_disk(p1, sizeof(p1), 32768, 0x5A);

	CK(bus_fops.open(&dummy_ino, &bf) == 0, "open bus failed");
	poll_table pt = {};
	bus_fops.poll(&bf, &pt);

	/* Auto-assign slot 0 and slot 1 simultaneously! */
	struct fki_bus_uapi_extdisk_attach a0 = { .slot = FKI_BUS_AUTO_SLOT, .readonly = 0 };
	struct fki_bus_uapi_extdisk_attach a1 = { .slot = FKI_BUS_AUTO_SLOT, .readonly = 1 };
	strcpy(a0.path, p0);
	strcpy(a1.path, p1);

	take_events();
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_EXTDISK_ATTACH, (unsigned long)&a0) == 0, "attach 0 failed");
	CK(a0.slot == 0 && a0.size == 65536 && a0.generation >= 1, "a0 slot=%u sz=%llu", a0.slot, (unsigned long long)a0.size);
	CK((take_events() & (FKI_EVENT_BUS | FKI_EVENT_EXTDISK)) == (FKI_EVENT_BUS | FKI_EVENT_EXTDISK), "attach 0 events");

	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_EXTDISK_ATTACH, (unsigned long)&a1) == 0, "attach 1 failed");
	CK(a1.slot == 1 && a1.readonly == 1 && a1.size == 32768, "a1 slot=%u ro=%u", a1.slot, a1.readonly);
	CK((take_events() & (FKI_EVENT_BUS | FKI_EVENT_EXTDISK)) == (FKI_EVENT_BUS | FKI_EVENT_EXTDISK), "attach 1 events");

	/* Guest reads slot 0 & slot 1 independently, writes slot 0, fails write on readonly slot 1. */
	uint8_t buf[512];
	struct fki_bus_req r0 = { .op = FKI_BUS_OP_EXTDISK_RW, .unit = 0, .flags = 0, .arg0 = 0, .buf = buf, .len = 512 };
	struct fki_bus_req r1 = { .op = FKI_BUS_OP_EXTDISK_RW, .unit = 1, .flags = 0, .arg0 = 0, .buf = buf, .len = 512 };
	host_irqs_off = 1;
	CK(fki_bus_op(&r0) == 512 && buf[0] == 0xA5 && buf[511] == 0xA5, "slot 0 read mismatch");
	CK(fki_bus_op(&r1) == 512 && buf[0] == 0x5A && buf[511] == 0x5A, "slot 1 read mismatch");

	memset(buf, 0xCC, sizeof(buf));
	struct fki_bus_req w0 = { .op = FKI_BUS_OP_EXTDISK_RW, .unit = 0, .flags = 1, .arg0 = 4096, .buf = buf, .len = 512 };
	struct fki_bus_req w1 = { .op = FKI_BUS_OP_EXTDISK_RW, .unit = 1, .flags = 1, .arg0 = 0, .buf = buf, .len = 512 };
	CK(fki_bus_op(&w0) == 512, "slot 0 write failed");
	CK(fki_bus_op(&w1) < 0, "readonly slot 1 write must fail");

	/* Verify sync & discard on slot 0. */
	struct fki_bus_req sy = { .op = FKI_BUS_OP_EXTDISK_SYNC, .unit = 0 };
	struct fki_bus_req ds = { .op = FKI_BUS_OP_EXTDISK_DISCARD, .unit = 0, .arg0 = 0, .arg1 = 4096 };
	host_fsyncs = host_discards = 0;
	CK(fki_bus_op(&sy) == 0 && host_fsyncs == 1, "slot 0 sync failed");
	CK(fki_bus_op(&ds) == 0 && host_discards == 1, "slot 0 discard failed");

	/* Guest ejects slot 0 -> wakes host poll + sets ejected=1, slot 1 stays untouched! */
	struct fki_bus_req ej = { .op = FKI_BUS_OP_EXTDISK_EJECT, .unit = 0 };
	CK(fki_bus_op(&ej) == 0, "slot 0 eject failed");
	host_irqs_off = 0;

	CK((bus_fops.poll(&bf, NULL) & EPOLLIN) != 0, "guest eject must wake /dev/fki-bus poll");
	struct fki_bus_uapi_extdisk_status st0 = { .slot = 0 }, st1 = { .slot = 1 };
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_EXTDISK_STATUS, (unsigned long)&st0) == 0, "status 0 failed");
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_EXTDISK_STATUS, (unsigned long)&st1) == 0, "status 1 failed");
	CK(st0.present == 0 && st0.ejected == 1, "slot 0 should be ejected");
	CK(st1.present == 1 && st1.ejected == 0 && st1.size == 32768, "slot 1 must remain attached");

	__u32 s1 = 1;
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_EXTDISK_DETACH, (unsigned long)&s1) == 0, "detach 1 failed");
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_EXTDISK_STATUS, (unsigned long)&st1) == 0 && st1.present == 0, "slot 1 should be detached");

	bus_fops.release(&dummy_ino, &bf);
	unlink(p0);
	unlink(p1);
}

static void t_multidisplay_and_dmabuf(void)
{
	struct file bf = {};

	CK(bus_fops.open(&dummy_ino, &bf) == 0, "open /dev/fki-bus");
	take_events();

	/* Host pushes Display 0 (1080p built-in + DMA-BUF active) & Display 1 (4K external). */
	struct fki_bus_uapi_display d0 = {
		.unit = 0, .connected = 1, .width = 1920, .height = 1080, .refresh_hz = 60,
		.mm_width = 344, .mm_height = 194,
		.flags = FKI_BUS_DISPLAY_FLAG_BUILTIN | FKI_BUS_DISPLAY_FLAG_DMABUF,
	};
	struct fki_bus_uapi_display d1 = {
		.unit = 1, .connected = 1, .width = 3840, .height = 2160, .refresh_hz = 60,
		.mm_width = 600, .mm_height = 340,
		.flags = FKI_BUS_DISPLAY_FLAG_HIDPI | FKI_BUS_DISPLAY_FLAG_DMABUF,
	};
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_DISPLAY_SET, (unsigned long)&d0) == 0, "display 0 set");
	CK((take_events() & (FKI_EVENT_DISPLAY | FKI_EVENT_BUS)) == (FKI_EVENT_DISPLAY | FKI_EVENT_BUS), "display 0 event");
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_DISPLAY_SET, (unsigned long)&d1) == 0, "display 1 set");
	CK((take_events() & (FKI_EVENT_DISPLAY | FKI_EVENT_BUS)) == (FKI_EVENT_DISPLAY | FKI_EVENT_BUS), "display 1 event");

	/* Guest reads both display descriptors via FKI_BUS_OP_DISPLAY_GET. */
	struct fki_bus_display gd = {};
	struct fki_bus_req g0 = { .op = FKI_BUS_OP_DISPLAY_GET, .unit = 0, .buf = &gd, .len = sizeof(gd) };
	CK(fki_bus_op(&g0) == 0 && gd.connected == 1 && gd.width == 1920 && gd.height == 1080 &&
	   (gd.flags & FKI_DISPLAY_FLAG_DMABUF), "guest display 0 read");
	struct fki_bus_req g1 = { .op = FKI_BUS_OP_DISPLAY_GET, .unit = 1, .buf = &gd, .len = sizeof(gd) };
	CK(fki_bus_op(&g1) == 0 && gd.connected == 1 && gd.width == 3840 && gd.height == 2160 &&
	   (gd.flags & FKI_DISPLAY_FLAG_HIDPI), "guest display 1 read");

	/* Before DMA-BUF registration, FKI_BUS_OP_DISPLAY_PRESENT returns 0 (SHM fallback). */
	struct fki_bus_req p0 = {
		.op = FKI_BUS_OP_DISPLAY_PRESENT, .unit = 0,
		.arg0 = (1920ULL << 32) | 1080ULL,
		.arg1 = (0x1234ULL << 32) | (1920U * 4U),
		.len = 42ULL,
	};
	CK(fki_bus_op(&p0) == 0, "unregistered surf must return 0 (SHM fallback)");

	/* Host registers DMA-BUF surface 0x1234 -> present returns 1 and wakes host poll! */
	struct fki_bus_uapi_dmabuf_state db = { .surface_id = 0x1234, .present = 1, .width = 1920, .height = 1080 };
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_DMABUF_STATE, (unsigned long)&db) == 0, "dmabuf state set");
	(void)bus_fops.poll(&bf, NULL); /* drain prior seq */

	host_irqs_off = 1;
	CK(fki_bus_op(&p0) == 1, "registered dmabuf surf must return 1 (direct scanout)");
	host_irqs_off = 0;

	CK((bus_fops.poll(&bf, NULL) & EPOLLIN) != 0, "dmabuf present must wake /dev/fki-bus poll");
	struct fki_bus_uapi_display_present dp = {};
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_DISPLAY_TAKE_PRESENT, (unsigned long)&dp) == 0, "take present");
	CK(dp.pending_mask == 1U && dp.surf_id[0] == 0x1234U && dp.width[0] == 1920U && dp.seq[0] == 42ULL,
	   "take present mismatch: mask=0x%x surf=0x%x seq=%llu",
	   dp.pending_mask, dp.surf_id[0], (unsigned long long)dp.seq[0]);

	/* Guest present with write_seq=0 (no GPU write) propagates seq=0. */
	p0.len = 0ULL;
	CK(fki_bus_op(&p0) == 1, "write_seq=0 present must succeed");
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_DISPLAY_TAKE_PRESENT, (unsigned long)&dp) == 0 &&
	   dp.pending_mask == 1U && dp.seq[0] == 0ULL,
	   "write_seq=0 must propagate as 0");

	/* Second take must be empty. */
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_DISPLAY_TAKE_PRESENT, (unsigned long)&dp) == 0 && dp.pending_mask == 0,
	   "second take present must be cleared");

	/* Secondary display SHM slot FB1 works identically to FB0. */
	CK(fki_shm_register(FKI_SHM_FB1, 0x30000000ULL, 16384, (3840ULL << 32) | 2160ULL, 60ULL) == 0, "FB1 register");
	fki_shm_notify(FKI_SHM_FB1, (3840ULL << 32) | 2160ULL, 3840U * 4U);
	struct fki_bus_uapi_shm_info sh = { .slot = FKI_BUS_SHM_FB1 };
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_SHM_INFO, (unsigned long)&sh) == 0 &&
	   (sh.flags & (FKI_SHM_FLAG_ACTIVE | FKI_SHM_FLAG_NOTIFIED)) == (FKI_SHM_FLAG_ACTIVE | FKI_SHM_FLAG_NOTIFIED),
	   "FB1 shm info");
	fki_shm_unregister(FKI_SHM_FB1);

	/* Hardware cursor plane SHM slot. */
	CK(fki_shm_register(FKI_SHM_CURSOR, 0x31000000ULL, 4096U + 4U * 256U * 256U * 4U, 0x58435552ULL, 4ULL) == 0,
	   "CURSOR register");
	fki_shm_notify(FKI_SHM_CURSOR, 0ULL, 1ULL);
	struct fki_bus_uapi_shm_info csh = { .slot = FKI_BUS_SHM_CURSOR };
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_SHM_INFO, (unsigned long)&csh) == 0 &&
	   (csh.flags & (FKI_SHM_FLAG_ACTIVE | FKI_SHM_FLAG_NOTIFIED)) == (FKI_SHM_FLAG_ACTIVE | FKI_SHM_FLAG_NOTIFIED) &&
	   csh.size == 4096ULL + 4ULL * 256ULL * 256ULL * 4ULL,
	   "CURSOR shm info");
	{
		struct file cur_w = { .private_data = &shm_alias_devs[3], .f_flags = O_RDWR };
		struct file cur_r = { .private_data = &shm_alias_devs[3], .f_flags = O_RDONLY };
		struct xnu_simple_shm_info cinfo = {};
		struct vm_area_struct cvma = { .vm_start = 0, .vm_end = 4096, .vm_flags = VM_WRITE | VM_MAYWRITE };
		CK(shm_alias_fops.open(&dummy_ino, &cur_w) == -EACCES, "cursor open O_RDWR must fail");
		CK(shm_alias_fops.open(&dummy_ino, &cur_r) == 0, "cursor open O_RDONLY must succeed");
		CK(shm_alias_fops.unlocked_ioctl(&cur_r, XNU_CURSOR_GET_INFO, (unsigned long)&cinfo) == 0 &&
		   cinfo.size == csh.size, "XNU_CURSOR_GET_INFO size mismatch");
		CK(shm_alias_fops.mmap(&cur_r, &cvma) == -EACCES, "cursor writable mmap must fail");
		cvma.vm_flags = VM_MAYWRITE;
		CK(shm_alias_fops.mmap(&cur_r, &cvma) == 0 && !(cvma.vm_flags & VM_MAYWRITE),
		   "cursor read-only mmap must clear VM_MAYWRITE");
		shm_alias_fops.release(&dummy_ino, &cur_r);
	}
	fki_shm_unregister(FKI_SHM_CURSOR);

	/* Hot-unplug display 1. */
	d1.connected = 0;
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_DISPLAY_SET, (unsigned long)&d1) == 0, "display 1 disconnect");
	CK(fki_bus_op(&g1) == 0 && gd.connected == 0, "guest sees display 1 disconnected");

	/* Clear dmabuf table -> present falls back to 0 again. */
	db.surface_id = 0;
	db.present = 0;
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_DMABUF_STATE, (unsigned long)&db) == 0, "dmabuf clear");
	CK(fki_bus_op(&p0) == 0, "cleared dmabuf must return 0");

	/* Flip completion bumps flip_seq without changing topology generation and raises FKI_EVENT_DISPLAY. */
	struct fki_bus_display gd0 = {};
	struct fki_bus_req gf = { .op = FKI_BUS_OP_DISPLAY_GET, .unit = 0, .buf = &gd0, .len = sizeof(gd0) };
	CK(fki_bus_op(&gf) == 0, "display 0 get before flip");
	u32 gen_before = gd0.generation;
	u32 flip_before = gd0.flip_seq;
	take_events();
	__u32 fu = 0;
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_DISPLAY_FLIP_DONE, (unsigned long)&fu) == 0, "display 0 flip done");
	CK((take_events() & FKI_EVENT_DISPLAY) == FKI_EVENT_DISPLAY, "flip done raises FKI_EVENT_DISPLAY");
	CK(fki_bus_op(&gf) == 0 && gd0.generation == gen_before && gd0.flip_seq == flip_before + 1U,
	   "flip done increments flip_seq without bumping topology generation");

	bus_fops.release(&dummy_ino, &bf);
}

static void t_audio_telem_and_disk_names(void)
{
	struct file bf = {};
	struct inode dummy_ino = {};
	CK(bus_fops.open(&dummy_ino, &bf) == 0, "open bus");
	take_events();

	/* 1. FKI_BUS_AUDIO_NOTIFY raises FKI_EVENT_AUDIO */
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_AUDIO_NOTIFY, 0) == 0, "audio notify ioctl");
	CK((take_events() & FKI_EVENT_AUDIO) == FKI_EVENT_AUDIO, "FKI_EVENT_AUDIO raised");

	/* 2. On-demand telemetry refresh & 2-second throttle */
	host_mono_ns = 10000000000ULL;
	struct fki_bus_telemetry gt = {};
	struct fki_bus_req tr = { .op = FKI_BUS_OP_TELEM_READ, .buf = &gt, .len = sizeof(gt) };
	CK(fki_bus_op(&tr) == 0 && gt.generation == 0, "initial empty telem read");
	struct fki_bus_uapi_info bi = {};
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_GET_INFO, (unsigned long)&bi) == 0 &&
	   (bi.host_events & FKI_BUS_HOST_EV_TELEM) != 0,
	   "stale telem read must raise FKI_BUS_HOST_EV_TELEM");

	/* Host pushes telemetry -> clears FKI_BUS_HOST_EV_TELEM */
	struct fki_bus_uapi_telemetry ut = {
		.valid_mask = FKI_BUS_TELEM_VALID_CPU_TEMP | FKI_BUS_TELEM_VALID_GPU_TEMP | FKI_BUS_TELEM_VALID_FAN0,
		.cpu_temp_mc = 61500,
		.gpu_temp_mc = 54000,
		.amb_temp_mc = 38250,
		.fan_count = 1,
		.fan0_rpm = 2450,
		.fan0_min_rpm = 1200,
		.fan0_max_rpm = 5400,
	};
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_TELEM_SET, (unsigned long)&ut) == 0, "telem set");
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_GET_INFO, (unsigned long)&bi) == 0 &&
	   (bi.host_events & FKI_BUS_HOST_EV_TELEM) == 0,
	   "telem set must clear FKI_BUS_HOST_EV_TELEM");

	/* Read within 2s returns fresh values WITHOUT re-waking host */
	host_mono_ns += 500000000ULL;
	CK(fki_bus_op(&tr) == 0 && gt.generation == 1 && gt.cpu_temp_mc == 61500 &&
	   gt.fan_count == 1 && gt.fan0_rpm == 2450, "fresh telem values");
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_GET_INFO, (unsigned long)&bi) == 0 &&
	   (bi.host_events & FKI_BUS_HOST_EV_TELEM) == 0,
	   "fresh telem read must not wake host");

	/* Advance 2.5s -> read wakes host once */
	host_mono_ns += 2500000000ULL;
	CK(fki_bus_op(&tr) == 0, "stale telem read after 2.5s");
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_GET_INFO, (unsigned long)&bi) == 0 &&
	   (bi.host_events & FKI_BUS_HOST_EV_TELEM) != 0,
	   "stale telem read after 2.5s must wake host");

	/* 3. Extdisk vendor/model roundtrip + 24-byte legacy compat */
	char img[] = "/tmp/fki-bus-name-XXXXXX";
	int fd = mkstemp(img);
	CK(fd >= 0 && ftruncate(fd, 16384) == 0, "create temp disk");
	close(fd);
	struct fki_bus_uapi_extdisk_attach att = { .slot = 2, .readonly = 0 };
	snprintf(att.path, sizeof(att.path), "%s", img);
	snprintf(att.vendor, sizeof(att.vendor), "SanDisk");
	snprintf(att.model, sizeof(att.model), "Extreme Portable SSD");
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_EXTDISK_ATTACH, (unsigned long)&att) == 0, "attach named disk");

	/* Legacy 24-byte caller succeeds */
	struct fki_bus_extdisk ed_short = {};
	struct fki_bus_req rs = {
		.op = FKI_BUS_OP_EXTDISK_STATE, .unit = 2,
		.buf = &ed_short, .len = offsetof(struct fki_bus_extdisk, vendor),
	};
	CK(fki_bus_op(&rs) == 1 && ed_short.present == 1 && ed_short.size == 16384ULL, "legacy 24-byte extdisk state");

	/* Full 72-byte caller receives vendor and model */
	struct fki_bus_extdisk ed_full = {};
	struct fki_bus_req rf = {
		.op = FKI_BUS_OP_EXTDISK_STATE, .unit = 2,
		.buf = &ed_full, .len = sizeof(ed_full),
	};
	CK(fki_bus_op(&rf) == 1 && strcmp(ed_full.vendor, "SanDisk") == 0 &&
	   strcmp(ed_full.model, "Extreme Portable SSD") == 0,
	   "full extdisk state vendor='%s' model='%s'", ed_full.vendor, ed_full.model);

	/* UAPI status also reports vendor/model */
	struct fki_bus_uapi_extdisk_status st = { .slot = 2 };
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_EXTDISK_STATUS, (unsigned long)&st) == 0 &&
	   strcmp(st.vendor, "SanDisk") == 0 && strcmp(st.model, "Extreme Portable SSD") == 0,
	   "uapi extdisk status vendor/model");

	__u32 dslot = 2;
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_EXTDISK_DETACH, (unsigned long)&dslot) == 0, "detach named disk");
	unlink(img);
	bus_fops.release(&dummy_ino, &bf);
}

static void t_gpu_ready(void)
{
	struct file bf = {};
	struct inode dummy_ino = {};
	CK(bus_fops.open(&dummy_ino, &bf) == 0, "open /dev/fki-bus");

	/* Reset clears any stale GPU ready bits. */
	struct fki_bus_req rrst = { .op = FKI_BUS_OP_RESET };
	CK(fki_bus_op(&rrst) == 0, "bus reset");
	take_events();

	__u32 cid = 5;
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_GPU_READY, (unsigned long)&cid) == 0, "gpu ready cid=5");
	CK((take_events() & FKI_EVENT_GPU) == FKI_EVENT_GPU, "cid=5 raises FKI_EVENT_GPU");

	cid = 1023;
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_GPU_READY, (unsigned long)&cid) == 0, "gpu ready cid=1023");
	CK((take_events() & FKI_EVENT_GPU) == FKI_EVENT_GPU, "cid=1023 raises FKI_EVENT_GPU");

	cid = 1024;
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_GPU_READY, (unsigned long)&cid) == -EINVAL, "cid=1024 rejected with -EINVAL");
	CK(take_events() == 0, "invalid cid raises no event");

	u32 bits[FKI_BUS_GPU_READY_WORDS];
	memset(bits, 0xaa, sizeof(bits));
	struct fki_bus_req rt = { .op = FKI_BUS_OP_GPU_TAKE_READY, .buf = bits, .len = sizeof(bits) };
	CK(fki_bus_op(&rt) == 0, "take gpu ready bitmap");
	for (unsigned i = 0; i < FKI_BUS_GPU_READY_WORDS; i++) {
		u32 exp = 0;
		if (i == (5U >> 5))
			exp |= (1U << (5U & 31U));
		if (i == (1023U >> 5))
			exp |= (1U << (1023U & 31U));
		CK(bits[i] == exp, "word %u expected 0x%08x got 0x%08x", i, exp, bits[i]);
	}

	/* Second take returns all zeros. */
	memset(bits, 0xaa, sizeof(bits));
	CK(fki_bus_op(&rt) == 0, "second take gpu ready bitmap");
	for (unsigned i = 0; i < FKI_BUS_GPU_READY_WORDS; i++)
		CK(bits[i] == 0, "second take word %u expected 0 got 0x%08x", i, bits[i]);

	bus_fops.release(&dummy_ino, &bf);
}

static void t_disk_sg(void)
{
	struct file bf = {};
	char p0[128], p1[128], p2[128];
	uint8_t s0[512], s1[1536], s2[2048], s3[512];
	uint8_t d0[512], d1[1536], d2[2048], d3[512];
	struct fki_disk_sg_seg wsegs[4] = {
		{ .addr = (fki_u64)(uintptr_t)s0, .len = sizeof(s0) },
		{ .addr = (fki_u64)(uintptr_t)s1, .len = sizeof(s1) },
		{ .addr = (fki_u64)(uintptr_t)s2, .len = sizeof(s2) },
		{ .addr = (fki_u64)(uintptr_t)s3, .len = sizeof(s3) },
	};
	struct fki_disk_sg_seg rsegs[4] = {
		{ .addr = (fki_u64)(uintptr_t)d0, .len = sizeof(d0) },
		{ .addr = (fki_u64)(uintptr_t)d1, .len = sizeof(d1) },
		{ .addr = (fki_u64)(uintptr_t)d2, .len = sizeof(d2) },
		{ .addr = (fki_u64)(uintptr_t)d3, .len = sizeof(d3) },
	};
	struct fki_disk_sg_seg toomany[FKI_DISK_SG_MAX + 1U] = {};

	make_tmp_disk(p0, sizeof(p0), 32768, 0x11);
	make_tmp_disk(p1, sizeof(p1), 8192, 0x22);
	make_tmp_disk(p2, sizeof(p2), 16384, 0x33);
	CK(bus_fops.open(&dummy_ino, &bf) == 0, "open bus failed");

	struct fki_bus_uapi_extdisk_attach a0 = { .slot = 0, .readonly = 0 };
	struct fki_bus_uapi_extdisk_attach a1 = { .slot = 1, .readonly = 1 };
	strcpy(a0.path, p0);
	strcpy(a1.path, p1);
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_EXTDISK_ATTACH, (unsigned long)&a0) == 0, "sg attach 0");
	CK(bus_fops.unlocked_ioctl(&bf, FKI_BUS_EXTDISK_ATTACH, (unsigned long)&a1) == 0, "sg attach 1");

	/* Validation checks. */
	struct fki_bus_req bad1 = {
		.op = FKI_BUS_OP_DISK_SG, .unit = 0, .flags = FKI_DISK_SG_WRITE,
		.buf = wsegs, .len = sizeof(wsegs),
	};
	CK(fki_bus_op(&bad1) == -EINVAL, "DISK_SG without KVA must fail");

	struct fki_bus_req bad2 = {
		.op = FKI_BUS_OP_DISK_SG, .unit = 0, .flags = FKI_DISK_SG_KVA,
		.buf = wsegs, .len = sizeof(wsegs[0]) + 3,
	};
	CK(fki_bus_op(&bad2) == -EINVAL, "DISK_SG misaligned len must fail");

	struct fki_bus_req bad3 = {
		.op = FKI_BUS_OP_DISK_SG, .unit = 0, .flags = FKI_DISK_SG_KVA,
		.buf = toomany, .len = sizeof(toomany),
	};
	CK(fki_bus_op(&bad3) == -EINVAL, "DISK_SG >64 segs must fail");

	struct fki_bus_req bad4 = {
		.op = FKI_BUS_OP_DISK_SG, .unit = FKI_BUS_NONE, .flags = FKI_DISK_SG_KVA,
		.buf = wsegs, .len = sizeof(wsegs),
	};
	CK(fki_bus_op(&bad4) == -EINVAL, "DISK_SG FKI_BUS_NONE without FILE must fail");

	/* Multi-segment write & read on extdisk slot 0. */
	memset(s0, 0xA1, sizeof(s0));
	memset(s1, 0xB2, sizeof(s1));
	memset(s2, 0xC3, sizeof(s2));
	memset(s3, 0xD4, sizeof(s3));
	memset(d0, 0, sizeof(d0));
	memset(d1, 0, sizeof(d1));
	memset(d2, 0, sizeof(d2));
	memset(d3, 0, sizeof(d3));

	host_irqs_off = 1;
	struct fki_bus_req wr = {
		.op = FKI_BUS_OP_DISK_SG, .unit = 0,
		.flags = FKI_DISK_SG_WRITE | FKI_DISK_SG_KVA,
		.arg0 = 4096, .buf = wsegs, .len = sizeof(wsegs),
	};
	CK(fki_bus_op(&wr) == 4608, "sg write expected 4608 got %lld", (long long)wr.result);

	struct fki_bus_req rd = {
		.op = FKI_BUS_OP_DISK_SG, .unit = 0,
		.flags = FKI_DISK_SG_KVA,
		.arg0 = 4096, .buf = rsegs, .len = sizeof(rsegs),
	};
	CK(fki_bus_op(&rd) == 4608, "sg read expected 4608 got %lld", (long long)rd.result);
	CK(memcmp(d0, s0, sizeof(s0)) == 0 && memcmp(d1, s1, sizeof(s1)) == 0 &&
	   memcmp(d2, s2, sizeof(s2)) == 0 && memcmp(d3, s3, sizeof(s3)) == 0,
	   "sg roundtrip data mismatch");

	/* Readonly slot rejection and EOF clamp. */
	struct fki_bus_req ro_wr = {
		.op = FKI_BUS_OP_DISK_SG, .unit = 1,
		.flags = FKI_DISK_SG_WRITE | FKI_DISK_SG_KVA,
		.arg0 = 0, .buf = wsegs, .len = sizeof(wsegs),
	};
	CK(fki_bus_op(&ro_wr) == -ENXIO, "sg write to ro slot expected -ENXIO got %lld", (long long)ro_wr.result);

	struct fki_bus_req eof_rd = {
		.op = FKI_BUS_OP_DISK_SG, .unit = 0,
		.flags = FKI_DISK_SG_KVA,
		.arg0 = 32768 - 512, .buf = rsegs, .len = sizeof(rsegs),
	};
	CK(fki_bus_op(&eof_rd) == 512, "sg eof clamp expected 512 got %lld", (long long)eof_rd.result);

	/* Main disk mode (unit == FKI_BUS_NONE + FKI_DISK_SG_FILE). */
	struct file *mainf = filp_open(p2, O_RDWR | O_LARGEFILE, 0);
	CK(!IS_ERR(mainf), "filp_open main tmp disk");
	memset(d0, 0, sizeof(d0));
	memset(d1, 0, sizeof(d1));
	memset(d2, 0, sizeof(d2));
	memset(d3, 0, sizeof(d3));
	struct fki_bus_req mwr = {
		.op = FKI_BUS_OP_DISK_SG, .unit = FKI_BUS_NONE,
		.flags = FKI_DISK_SG_WRITE | FKI_DISK_SG_KVA | FKI_DISK_SG_FILE,
		.arg0 = 2048, .arg1 = (fki_u64)(uintptr_t)mainf,
		.buf = wsegs, .len = sizeof(wsegs),
	};
	CK(fki_bus_op(&mwr) == 4608, "main sg write expected 4608 got %lld", (long long)mwr.result);
	struct fki_bus_req mrd = {
		.op = FKI_BUS_OP_DISK_SG, .unit = FKI_BUS_NONE,
		.flags = FKI_DISK_SG_KVA | FKI_DISK_SG_FILE,
		.arg0 = 2048, .arg1 = (fki_u64)(uintptr_t)mainf,
		.buf = rsegs, .len = sizeof(rsegs),
	};
	CK(fki_bus_op(&mrd) == 4608, "main sg read expected 4608 got %lld", (long long)mrd.result);
	CK(memcmp(d0, s0, sizeof(s0)) == 0 && memcmp(d1, s1, sizeof(s1)) == 0 &&
	   memcmp(d2, s2, sizeof(s2)) == 0 && memcmp(d3, s3, sizeof(s3)) == 0,
	   "main sg roundtrip data mismatch");
	host_irqs_off = 0;
	filp_close(mainf, NULL);

	__u32 ds0 = 0, ds1 = 1;
	bus_fops.unlocked_ioctl(&bf, FKI_BUS_EXTDISK_DETACH, (unsigned long)&ds0);
	bus_fops.unlocked_ioctl(&bf, FKI_BUS_EXTDISK_DETACH, (unsigned long)&ds1);
	bus_fops.release(&dummy_ino, &bf);
	unlink(p0);
	unlink(p1);
	unlink(p2);
}

static void t_net_batch(void)
{
	uint8_t arena[4096];
	struct fki_net_frame_desc descs[FKI_NET_BATCH_MAX];
	struct fki_bus_req req;

	test_net_reset();

	/* Empty RX batch must short-circuit cleanly without invoking runtime switch. */
	int before_runs = host_runs_ext;
	req = (struct fki_bus_req){
		.op = FKI_BUS_OP_NET_RX_BATCH,
		.arg0 = (fki_u64)(uintptr_t)descs,
		.arg1 = FKI_NET_BATCH_MAX,
		.buf = arena,
		.len = sizeof(arena),
	};
	CK(fki_bus_op(&req) == 0, "empty RX batch must return 0");
	CK(host_runs_ext == before_runs, "empty RX batch must stay lockless");

	/* Validation checks. */
	struct fki_bus_req bad_cnt = {
		.op = FKI_BUS_OP_NET_TX_BATCH,
		.arg0 = (fki_u64)(uintptr_t)descs,
		.arg1 = FKI_NET_BATCH_MAX + 1U,
		.buf = arena,
		.len = sizeof(arena),
	};
	CK(fki_bus_op(&bad_cnt) == -EINVAL, "TX count >64 must fail with -EINVAL");

	/* TX batch of 4 varied-size Ethernet frames. */
	size_t off = 0;
	static const unsigned tx_lens[4] = { 60, 128, 300, 1024 };
	for (unsigned i = 0; i < 4; i++) {
		memset(arena + off, (int)(0x40 + i), tx_lens[i]);
		descs[i].offset = (fki_u32)off;
		descs[i].len = tx_lens[i];
		off = (off + tx_lens[i] + 7U) & ~7U;
	}
	req = (struct fki_bus_req){
		.op = FKI_BUS_OP_NET_TX_BATCH,
		.arg0 = (fki_u64)(uintptr_t)descs,
		.arg1 = 4,
		.buf = arena,
		.len = sizeof(arena),
	};
	CK(fki_bus_op(&req) == 4 && test_txq.count == 4, "TX batch expected 4 frames got %lld", (long long)req.result);
	for (unsigned i = 0; i < 4; i++)
		CK(test_txq.len[i] == tx_lens[i] && test_txq.data[i][0] == (uint8_t)(0x40 + i),
		   "TX frame %u payload mismatch", i);

	/* RX batch with small 1500B arena: pushes 5x 400B frames, delivers 3 first, preserves last 2 in order! */
	for (unsigned i = 0; i < 5; i++) {
		unsigned idx = (test_rxq.tail++) % TEST_NET_Q;
		memset(test_rxq.data[idx], (int)(0x80 + i), 400);
		test_rxq.len[idx] = 400;
		test_rxq.count++;
	}
	uint8_t small_arena[1500];
	req = (struct fki_bus_req){
		.op = FKI_BUS_OP_NET_RX_BATCH,
		.arg0 = (fki_u64)(uintptr_t)descs,
		.arg1 = FKI_NET_BATCH_MAX,
		.buf = small_arena,
		.len = sizeof(small_arena),
	};
	CK(fki_bus_op(&req) == 3, "first RX batch expected 3 frames got %lld", (long long)req.result);
	for (unsigned i = 0; i < 3; i++)
		CK(descs[i].len == 400 && small_arena[descs[i].offset] == (uint8_t)(0x80 + i),
		   "RX batch 1 frame %u mismatch", i);

	CK(fki_bus_op(&req) == 2, "second RX batch expected 2 remaining frames got %lld", (long long)req.result);
	for (unsigned i = 0; i < 2; i++)
		CK(descs[i].len == 400 && small_arena[descs[i].offset] == (uint8_t)(0x83 + i),
		   "RX batch 2 frame %u order mismatch", i);
	CK(fki_bus_op(&req) == 0, "third RX batch expected empty");
}

static void t_shm_pfn_vec_coalesce(void)
{
	static const fki_u32 pfns[6] = { 0x100, 0x101, 0x250, 0x300, 0x301, 0x302 };
	static const fki_u32 zero_pfns[2] = { 0x100, 0 };
	struct vm_area_struct vma;
	int saved_irqs;

	CK(fki_shm_register_pfns(FKI_SHM_SLOTS, pfns, 6, 0, 0) == -EINVAL,
	   "bad slot must fail");
	CK(fki_shm_register_pfns(FKI_SHM_FB, NULL, 6, 0, 0) == -EINVAL,
	   "NULL pfns must fail");
	CK(fki_shm_register_pfns(FKI_SHM_FB, pfns, 0, 0, 0) == -EINVAL,
	   "zero npages must fail");
	CK(fki_shm_register_pfns(FKI_SHM_FB, zero_pfns, 2, 0, 0) == -EINVAL,
	   "zero pfn entry must fail");

	/* Register discontiguous PFN vector under irqs_disabled() to test IRQ-safe alloc. */
	saved_irqs = host_irqs_off;
	host_irqs_off = 1;
	CK(fki_shm_register_pfns(FKI_SHM_FB, pfns, 6, 0xabcULL, 0xdefULL) == 0,
	   "register_pfns failed");
	host_irqs_off = saved_irqs;

	mmap_log_n = 0;
	memset(&vma, 0, sizeof(vma));
	vma.vm_start = 0x70000000UL;
	vma.vm_end = vma.vm_start + 6UL * 4096UL;
	vma.vm_pgoff = 0;
	CK(fki_shm_mmap_slot(FKI_SHM_FB, &vma) == 0, "full mmap_slot failed");
	CK(mmap_log_n == 3, "expected 3 coalesced remap runs got %u", mmap_log_n);
	CK(mmap_log[0].addr == 0x70000000UL && mmap_log[0].pfn == 0x100 && mmap_log[0].size == 8192,
	   "run 0 mismatch");
	CK(mmap_log[1].addr == 0x70002000UL && mmap_log[1].pfn == 0x250 && mmap_log[1].size == 4096,
	   "run 1 mismatch");
	CK(mmap_log[2].addr == 0x70003000UL && mmap_log[2].pfn == 0x300 && mmap_log[2].size == 12288,
	   "run 2 mismatch");

	/* Partial sub-range mmap starting mid-run (page 1..2 -> pfn 0x101 + pfn 0x250). */
	mmap_log_n = 0;
	vma.vm_start = 0x80000000UL;
	vma.vm_end = vma.vm_start + 2UL * 4096UL;
	vma.vm_pgoff = 1;
	CK(fki_shm_mmap_slot(FKI_SHM_FB, &vma) == 0, "sub-range mmap_slot failed");
	CK(mmap_log_n == 2, "expected 2 sub-range runs got %u", mmap_log_n);
	CK(mmap_log[0].addr == 0x80000000UL && mmap_log[0].pfn == 0x101 && mmap_log[0].size == 4096,
	   "sub-range run 0 mismatch");
	CK(mmap_log[1].addr == 0x80001000UL && mmap_log[1].pfn == 0x250 && mmap_log[1].size == 4096,
	   "sub-range run 1 mismatch");

	/* Unaligned or OOB range must return -EINVAL. */
	vma.vm_end = vma.vm_start + 4095UL;
	CK(fki_shm_mmap_slot(FKI_SHM_FB, &vma) == -EINVAL, "unaligned mmap must fail");

	/* IRQ-disabled unregister frees vector cleanly. */
	host_irqs_off = 1;
	fki_shm_unregister(FKI_SHM_FB);
	host_irqs_off = saved_irqs;
	vma.vm_end = vma.vm_start + 4096UL;
	vma.vm_pgoff = 0;
	CK(fki_shm_mmap_slot(FKI_SHM_FB, &vma) == -ENODEV, "mmap after unregister must fail");
}

int main(void)
{
	static const struct { const char *name; void (*fn)(void); } cases[] = {
		{ "devices & table", t_devices_and_table },
		{ "shm unified & aliases", t_shm_unified_and_aliases },
		{ "shm pfn vector & coalesce", t_shm_pfn_vec_coalesce },
		{ "input event-driven", t_input_event_driven },
		{ "power & backlight push", t_power_and_backlight_push },
		{ "extdisk multi-slot 0..7", t_extdisk_multislot },
		{ "multi-display & dmabuf direct present", t_multidisplay_and_dmabuf },
		{ "audio notify, telemetry & disk names", t_audio_telem_and_disk_names },
		{ "gpu readiness bitmap & event", t_gpu_ready },
		{ "disk scatter-gather", t_disk_sg },
		{ "network tx/rx batch", t_net_batch },
	};
	int passed = 0;

	CK(fki_bus_init() == 0 && fki_shm_init() == 0, "init failed");
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		int before = bad;
		cases[i].fn();
		if (bad == before) {
			printf("PASS %s\n", cases[i].name);
			passed++;
		}
	}
	fki_shm_exit();
	fki_bus_exit();
	CK(nregistered == 0, "leaked %d miscdevices on exit", nregistered);
	printf("fki-bus tests: %d/%zu passed\n", passed, sizeof(cases) / sizeof(cases[0]));
	return bad ? 1 : 0;
}
