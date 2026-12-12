// SPDX-License-Identifier: APSL-2.0
/*
 * xnu.ko (x86_64): hosts an x86_64 XNU kernel image inside Linux (Ring 0).
 * Talks to Linux only through FKI (fki.h); <linux/module.h> provides the module ABI.
 *
 * mode=1 (M1): load, relocate/slide an x86_64 Mach-O XNU image, enter the XNU world
 *              through xnu_world_call(), invoke _strlen(_version) and _crc32(0, _version, len),
 *              and optionally verify an xnu_world_upcall() roundtrip.
 * mode=3 (M1-win): map contiguous DRAM into Linux PML4[511] PDPT[0] at XNU's unmodified
 *                  link address (0xffffff8000100000+, slide=0) and run the M1 checks.
 * mode=4 (M2): build x86_64 boot_args + EFI memory map + Apple DeviceTree in carve-out DRAM,
 *              wire _linux64_* globals, and boot XNU via _linux64_i386_init().
 */
#include <linux/module.h>
#include "../fki-ko/fki.h"
#include "xrt.h"
#include "adt.h"
#include "macho.h"
#include "world_x86_64.h"
#include "../xnu-patches/include/linux64_abi.h"

static char *image = "xnu/kernel.macho";
module_param(image, charp, 0444);
static int mode = 1;
module_param(mode, int, 0444);
static int ram_mb = 512;
module_param(ram_mb, int, 0444);
static int paged_mem = -1;	/* -1 = auto, 0 = contiguous/carve-out, 1 = paged fki_pmem */
module_param(paged_mem, int, 0444);
static int ram_init_mb = 0;	/* 0 = auto initial backed RAM (MiB) in paged_mem mode */
module_param(ram_init_mb, int, 0444);
static int ram_min_mb = 0;	/* 0 = auto hard balloon floor (MiB) in paged_mem mode */
module_param(ram_min_mb, int, 0444);
static int host_reserve_mb = 512;
module_param(host_reserve_mb, int, 0444);
static unsigned long ram_backed_mb;
module_param(ram_backed_mb, ulong, 0444);
static int cpus = 1;
module_param(cpus, int, 0444);
static int kmax = 0;
module_param(kmax, int, 0444);
static int idle_max = 64;
module_param(idle_max, int, 0444);
static int assert_fatal = 1;
module_param(assert_fatal, int, 0444);
static char *boot_args = "debug=0x14e serial=3 -v cpus=1 startup_debug=1";
module_param(boot_args, charp, 0444);
static char *hostdisk;
module_param(hostdisk, charp, 0444);
static int hostdisk_rw;
module_param(hostdisk_rw, int, 0444);
static char *disk;
module_param(disk, charp, 0444);
static char *root_uuid;
module_param(root_uuid, charp, 0444);
static char *boot_uuid;
module_param(boot_uuid, charp, 0444);
static char *preboot_uuid;
module_param(preboot_uuid, charp, 0444);
static char *trustcache;
module_param(trustcache, charp, 0444);
static char *console_in;
module_param(console_in, charp, 0444);
static char *input_in;
module_param(input_in, charp, 0444);
static char *keystore;
module_param(keystore, charp, 0444);
static char *nvram;
module_param(nvram, charp, 0444);
static char *model = "iMac20,1";
module_param(model, charp, 0444);
static char *serial = "XNULINUX0001";
module_param(serial, charp, 0444);
static char *system_id;
module_param(system_id, charp, 0444);
static char *gpu_model;
module_param(gpu_model, charp, 0444);
static unsigned int gpu_vendor;
module_param(gpu_vendor, uint, 0444);
static unsigned int gpu_vram_mb;
module_param(gpu_vram_mb, uint, 0444);
static int fb_width;
module_param(fb_width, int, 0444);
static int fb_height;
module_param(fb_height, int, 0444);
static int fb_hz = 60;
module_param(fb_hz, int, 0444);
static int fb_scale;
module_param(fb_scale, int, 0444);
static char *fb_dump;
module_param(fb_dump, charp, 0444);
static int fb_dump_ms = 500;
module_param(fb_dump_ms, int, 0444);
static int trace_user;
module_param(trace_user, int, 0444);
static int perf;		/* writing 1 prints 2s hostcall rate & FKI-Bus op stats */
module_param(perf, int, 0644);

#define XNU_MAX_CPUS LINUX64_MAX_CPUS
struct xnu_world_x86 xnu_W;
static struct xnu_world_x86 worlds[XNU_MAX_CPUS];
struct xnu_world_x86 *xnu_worlds[LINUX64_CPU_SLOTS];

static struct xnu_image img;
static struct fki_region pdpage;
static struct fki_pmem xnu_pmem;
static int xnu_pmem_on;
static unsigned long boot_pinned_pages;
static unsigned long long *window_slot, *window_pdpt;
static unsigned char window_owned[512];
static void *blob;
static void *tc_blob;
static const void *tc_data;
static unsigned long tc_size;
static void *hd_file;
static fki_u64 hd_size;
static void *dk_file;
static fki_u64 dk_size;
static void *ci_file;
static fki_u64 ci_off;
static int ci_lock;
static void *in_file;
static fki_u64 in_off;
static int in_lock;
static void *ks_file;
static fki_u64 ks_size;
static void *nv_file;
static fki_u64 nv_size;
static unsigned char *nv_dt_ptr;
static void *fb_thread;
static void *perf_thread;
static u64_t fb_off;
static u64_t fb_bytes;
static u64_t audio_off;
static u64_t audio_bytes;
static u64_t clip_off;
static u64_t clip_bytes;
static int cons_lock;
static int tables_lock;
static int ncpus_active = 1;
static int slot_to_xnu_cpu[LINUX64_CPU_SLOTS];
static unsigned int xnu_cpu_to_slot[XNU_MAX_CPUS];
static void *cpu_threads[XNU_MAX_CPUS];
static volatile unsigned long cpu_start_arg[XNU_MAX_CPUS];
static volatile int cpu_running[XNU_MAX_CPUS];
static int stop_run;		/* writing 1 ends the run at XNU's next host call */
module_param(stop_run, int, 0644);
static int stop_logged;
static u64_t a_slave_init;
static volatile unsigned int *xnu_ipi_pending;
static volatile unsigned int *xnu_host_events;
#define CONSOLE_CHAN 0
static int console_open;
static volatile unsigned int xnu_chans;
_Static_assert(FKI_CHANNELS == LINUX64_CHANNELS && FKI_EVENT_CHAN(1) == LINUX64_EVENT_CHAN(1) &&
	       FKI_CHAN_OPEN == LINUX64_CHAN_OPEN && FKI_CHAN_HUP == LINUX64_CHAN_HUP &&
	       FKI_EVENT_BUS_MASK == LINUX64_EVENT_BUS_MASK,
	       "fki channels and events must match linux64_abi.h");
_Static_assert(sizeof(struct fki_bus_req) == sizeof(struct linux64_bus_req) &&
	       sizeof(struct fki_bus_dev) == sizeof(struct linux64_bus_dev) &&
	       sizeof(struct fki_bus_power) == sizeof(struct linux64_bus_power) &&
	       sizeof(struct fki_bus_backlight) == sizeof(struct linux64_bus_backlight) &&
	       sizeof(struct fki_bus_extdisk) == sizeof(struct linux64_bus_extdisk) &&
	       sizeof(struct fki_bus_telemetry) == sizeof(struct linux64_bus_telemetry) &&
	       sizeof(struct fki_bus_display) == sizeof(struct linux64_bus_display) &&
	       (int)FKI_BUS_OP_TELEM_READ == (int)LINUX64_BUS_OP_TELEM_READ &&
	       (int)FKI_BUS_OP_GPU_TAKE_READY == (int)LINUX64_BUS_OP_GPU_TAKE_READY &&
	       (int)FKI_BUS_OP_DISK_SG == (int)LINUX64_BUS_OP_DISK_SG &&
	       FKI_DISK_SG_MAX == LINUX64_DISK_SG_MAX &&
	       sizeof(struct fki_disk_sg_seg) == sizeof(struct linux64_disk_sg_seg) &&
	       (int)FKI_BUS_OP_NET_TX_BATCH == (int)LINUX64_BUS_OP_NET_TX_BATCH &&
	       (int)FKI_BUS_OP_NET_RX_BATCH == (int)LINUX64_BUS_OP_NET_RX_BATCH &&
	       FKI_NET_BATCH_MAX == LINUX64_NET_BATCH_MAX &&
	       sizeof(struct fki_net_frame_desc) == sizeof(struct linux64_net_frame_desc) &&
	       (int)FKI_BUS_OP_MEM_POPULATE == (int)LINUX64_BUS_OP_MEM_POPULATE &&
	       (int)FKI_BUS_OP_MEM_GROW == (int)LINUX64_BUS_OP_MEM_GROW &&
	       (int)FKI_BUS_OP_MEM_SHRINK == (int)LINUX64_BUS_OP_MEM_SHRINK &&
	       (int)FKI_BUS_OP_MEM_QUERY == (int)LINUX64_BUS_OP_MEM_QUERY &&
	       sizeof(struct fki_pmem_stats) == sizeof(struct linux64_mem_stats) &&
	       (int)FKI_EVENT_MEM == (int)LINUX64_EVENT_MEM,
	       "fki bus ABI must match linux64_abi.h");

_Static_assert(__builtin_offsetof(struct linux64_x86_user_req, rax) == 0 &&
	       __builtin_offsetof(struct linux64_x86_user_req, xsave_mask) ==
		       __builtin_offsetof(struct fki_x86_user_regs, xsave_mask) &&
	       sizeof(struct fki_x86_user_regs) ==
		       __builtin_offsetof(struct linux64_x86_user_req, stop_kind) &&
	       (__builtin_offsetof(struct linux64_x86_user_req, cr2) -
		__builtin_offsetof(struct linux64_x86_user_req, stop_kind)) ==
		       __builtin_offsetof(struct fki_x86_user_stop, cr2),
	       "linux64_x86_user_req must match fki_x86_user_regs + fki_x86_user_stop in-place");

#define ACCT_N 64
#define ACCT_BUS_OPS 25
static unsigned long acct_ticks_slot[LINUX64_CPU_SLOTS][ACCT_N];
static unsigned long acct_calls_slot[LINUX64_CPU_SLOTS][ACCT_N];
static unsigned long acct_bus_slot[LINUX64_CPU_SLOTS][ACCT_BUS_OPS];
static unsigned long upcalls_slot[LINUX64_CPU_SLOTS];
static unsigned long idle_slot[LINUX64_CPU_SLOTS];
static unsigned long user_run_slot[LINUX64_CPU_SLOTS];
static volatile unsigned long kcount;
static int tables_installed;
static char cons_line[1000];
static unsigned cons_len;
static u64_t diag_boot_args_va;
static u64_t diag_version_va;
static u64_t diag_macho_va;

/* XNU x86_64 kernel window inside Linux PML4[511]: PDPT[0..443] (444 GiB, below EFI at 0xffffffef00000000). */
#define XNU_X86_VA_LO     0xffffff8000000000ULL
#define XNU_X86_VA_HI     0xffffffef00000000ULL
#define XNU_X86_PDPT_LAST 443

static int has_rdpid;

static inline unsigned this_slot(void)
{
	if (__builtin_expect(has_rdpid, 1)) {
		unsigned long aux64;

		__asm__ volatile (".byte 0xf3, 0x0f, 0xc7, 0xf8" : "=a"(aux64));
		return (unsigned)aux64 & (LINUX64_CPU_SLOTS - 1);
	}
	unsigned int aux;

	__asm__ volatile ("rdtscp" : "=c"(aux) :: "rax", "rdx");
	return aux & (LINUX64_CPU_SLOTS - 1);
}

static inline struct xnu_world_x86 *this_world(void)
{
	struct xnu_world_x86 *w = xnu_worlds[this_slot()];

	return w ? w : &xnu_W;
}

static inline void xnu_spin_lock(int *lk)
{
	while (__atomic_exchange_n(lk, 1, __ATOMIC_ACQUIRE) != 0)
		__builtin_ia32_pause();
}

static inline void xnu_spin_unlock(int *lk)
{
	__atomic_store_n(lk, 0, __ATOMIC_RELEASE);
}

static void trigger_stop_all(void)
{
	int me_slot = (int)this_slot();

	__atomic_store_n(&stop_logged, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&stop_run, 1, __ATOMIC_RELEASE);
	for (int c = 0; c < ncpus_active; c++) {
		unsigned int s = xnu_cpu_to_slot[c];

		if (xnu_ipi_pending && s < LINUX64_CPU_SLOTS)
			__atomic_store_n(&xnu_ipi_pending[s], 1U, __ATOMIC_RELEASE);
		if ((int)s != me_slot && (c == 0 || __atomic_load_n(&cpu_running[c], __ATOMIC_ACQUIRE)))
			fki_kick_cpu(c);
	}
}

/* ---- x86_64 XNU boot_args / EFI memory map (pexpert/pexpert/i386/boot.h) ---- */

enum {
	XNU_EFI_RESERVED_MEM      = 0,
	XNU_EFI_CONVENTIONAL_MEM  = 7,
};

struct xnu_efi_mem_range {
	unsigned int Type;
	unsigned int Pad;
	u64_t PhysicalStart;
	u64_t VirtualStart;
	u64_t NumberOfPages;
	u64_t Attribute;
};
_Static_assert(sizeof(struct xnu_efi_mem_range) == 40, "EfiMemoryRange size");

struct xnu_boot_video_v1 {
	unsigned int v_baseAddr;
	unsigned int v_display;
	unsigned int v_rowBytes;
	unsigned int v_width;
	unsigned int v_height;
	unsigned int v_depth;
};

struct xnu_boot_video {
	unsigned int v_display;
	unsigned int v_rowBytes;
	unsigned int v_width;
	unsigned int v_height;
	unsigned int v_depth;
	unsigned char v_rotate;
	unsigned char v_resv_byte[3];
	unsigned int v_resv[6];
	u64_t v_baseAddr;
};
_Static_assert(sizeof(struct xnu_boot_video) == 56, "Boot_Video size");

struct xnu_boot_args_x86 {
	unsigned short Revision;
	unsigned short Version;
	unsigned char efiMode;
	unsigned char debugMode;
	unsigned short flags;
	char CommandLine[1024];
	unsigned int MemoryMap;
	unsigned int MemoryMapSize;
	unsigned int MemoryMapDescriptorSize;
	unsigned int MemoryMapDescriptorVersion;
	struct xnu_boot_video_v1 VideoV1;
	unsigned int deviceTreeP;
	unsigned int deviceTreeLength;
	unsigned int kaddr;
	unsigned int ksize;
	unsigned int efiRuntimeServicesPageStart;
	unsigned int efiRuntimeServicesPageCount;
	u64_t efiRuntimeServicesVirtualPageStart;
	unsigned int efiSystemTable;
	unsigned int kslide;
	unsigned int performanceDataStart;
	unsigned int performanceDataSize;
	unsigned int keyStoreDataStart;
	unsigned int keyStoreDataSize;
	u64_t bootMemStart;
	u64_t bootMemSize;
	u64_t PhysicalMemorySize;
	u64_t FSBFrequency;
	u64_t pciConfigSpaceBaseAddress;
	unsigned int pciConfigSpaceStartBusNumber;
	unsigned int pciConfigSpaceEndBusNumber;
	unsigned int csrActiveConfig;
	unsigned int csrCapabilities;
	unsigned int boot_SMC_plimit;
	unsigned short bootProgressMeterStart;
	unsigned short bootProgressMeterEnd;
	struct xnu_boot_video Video;
	unsigned int apfsDataStart;
	unsigned int apfsDataSize;
	u64_t KC_hdrs_vaddr;
	u64_t arvRootHashStart;
	u64_t arvRootHashSize;
	u64_t arvManifestStart;
	u64_t arvManifestSize;
	u64_t bsARVRootHashStart;
	u64_t bsARVRootHashSize;
	u64_t bsARVManifestStart;
	u64_t bsARVManifestSize;
	unsigned int __reserved4[692];
};
_Static_assert(sizeof(struct xnu_boot_args_x86) == 4096, "x86_64 boot_args size must be 4096");

static void logs(const char *s) { fki_log(s, x_strlen(s)); }
static void logs_alert(const char *s) { fki_log_alert(s, x_strlen(s)); }
static void logkv(const char *k, u64_t v)
{
	char buf[128];
	char *p = buf;

	while (*k && p < buf + sizeof(buf) - 20)
		*p++ = *k++;
	*p++ = ' ';
	*p++ = '0';
	*p++ = 'x';
	for (int i = 60; i >= 0; i -= 4)
		*p++ = "0123456789abcdef"[(v >> i) & 15];
	*p = 0;
	logs(buf);
}

static void x_zero(void *dst, unsigned long n)
{
	unsigned char *p = dst;

	while (n--)
		*p++ = 0;
}

static int setup_boot_world(void)
{
	int err = fki_bind_cpu(0);
	fki_u64 cpu_id = 0;
	int avail = fki_num_cpus();
	int want = cpus > 0 ? cpus : 1;

	if (err) {
		logkv("xnu: fki_bind_cpu(0) failed, err", (u64_t)err);
		return err;
	}
	err = fki_cpu_mpidr(0, &cpu_id);
	if (err || cpu_id >= LINUX64_CPU_SLOTS) {
		logkv("xnu: invalid boot CPU slot", cpu_id);
		return -22;
	}
	if (want > XNU_MAX_CPUS)
		want = XNU_MAX_CPUS;
	if (avail > 0 && want > avail)
		want = avail;
	x_zero(&xnu_W, sizeof(xnu_W));
	for (unsigned i = 0; i < LINUX64_CPU_SLOTS; i++) {
		xnu_worlds[i] = 0;
		slot_to_xnu_cpu[i] = -1;
	}
	xnu_worlds[(unsigned)cpu_id] = &xnu_W;
	slot_to_xnu_cpu[(unsigned)cpu_id] = 0;
	xnu_cpu_to_slot[0] = (unsigned int)cpu_id;
	ncpus_active = 1;
	for (int c = 1; c < want; c++) {
		fki_u64 cid = 0;

		x_zero(&worlds[c], sizeof(worlds[c]));
		if (!fki_cpu_mpidr(c, &cid) && cid < LINUX64_CPU_SLOTS && !xnu_worlds[(unsigned)cid]) {
			xnu_worlds[(unsigned)cid] = &worlds[c];
			slot_to_xnu_cpu[(unsigned)cid] = c;
			xnu_cpu_to_slot[c] = (unsigned int)cid;
			ncpus_active++;
		} else {
			break;
		}
	}
	logkv("xnu: boot CPU slot (IA32_TSC_AUX)", cpu_id);
	logkv("xnu: active host CPUs for XNU", (u64_t)ncpus_active);
	logkv("xnu: host TSC frequency (Hz)", fki_counter_frequency());
	return 0;
}

/*
 * Handle LINUX64_CALL_KERNEL_TABLES(IdlePML4_va, IdlePDPT_va).
 *
 * 1. On initial setup (Idle_PTs_init):
 *    - Mirror Linux's kernel PML4[256..509] into empty slots of XNU's IdlePML4[256..509]
 *      so Linux kernel, direct map, vmalloc, vmemmap, and cpu_entry_area (PML4[508]) stay
 *      mapped while XNU's CR3 is active. Refuse any PML4 slot collision.
 *    - Leave IdlePML4[510] alone so XNU owns the kext basement slot cleanly.
 *    - Mirror Linux's PML4[511] PDPT[444..511] (EFI, Linux text/modules, fixmap) into
 *      XNU's IdlePDPT[444..511].
 * 2. On initial setup and every pmap_expand_pdpt() growth:
 *    - Mirror present entries of XNU's IdlePDPT[0..443] into Linux's PML4[511] PDPT[0..443]
 *      so Linux (xnu.ko) can read XNU kernel pointers directly on every upcall.
 */
static long handle_kernel_tables(unsigned long pml4_va, unsigned long pdpt_va)
{
	static u64_t pdpt_copy[512];
	long ret = 0;

	if (!window_pdpt || !pml4_va || !pdpt_va) {
		logs("xnu: KERNEL_TABLES missing window_pdpt or table pointers");
		return 1;
	}
	xnu_spin_lock(&tables_lock);
	/* Copy IdlePDPT before modifying window_pdpt[0], which currently maps IdlePDPT! */
	x_memcpy(pdpt_copy, (const void *)pdpt_va, sizeof(pdpt_copy));

	if (!tables_installed) {
		u64_t *xnu_pml4 = (u64_t *)pml4_va;
		u64_t *xnu_pdpt = (u64_t *)pdpt_va;
		u64_t linux_pml4_pa = xnu_W.linux_cr3 & ~0xfffULL;
		int mirrored_pml4 = 0, mirrored_pdpt = 0;

		if (!linux_pml4_pa) {
			logs("xnu: KERNEL_TABLES: linux_cr3 is zero");
			ret = 1;
			goto out;
		}
		/* Mirror Linux PML4[256..509] into empty slots of XNU's IdlePML4. */
		for (int i = 256; i <= 509; i++) {
			u64_t le = fki_phys_peek(linux_pml4_pa + (u64_t)i * 8ULL);
			if (le == ~0ULL) {
				logkv("xnu: fki_phys_peek failed for Linux PML4 slot", (u64_t)i);
				ret = 1;
				goto out;
			}
			if (!(le & 1ULL))
				continue;
			if (xnu_pml4[i] & 1ULL) {
				logkv("xnu: PML4 collision with Linux at slot", (u64_t)i);
				logkv("xnu:   Linux PML4 entry", le);
				logkv("xnu:   XNU   PML4 entry", xnu_pml4[i]);
				ret = 1;
				goto out;
			}
			xnu_pml4[i] = le;
			mirrored_pml4++;
		}
		/* Mirror Linux PML4[511] PDPT[444..511] into XNU's IdlePDPT. */
		for (int i = XNU_X86_PDPT_LAST + 1; i < 512; i++) {
			u64_t le = window_pdpt[i];
			if (!(le & 1ULL))
				continue;
			if (xnu_pdpt[i] & 1ULL) {
				logkv("xnu: PML4[511] PDPT collision with Linux at slot", (u64_t)i);
				ret = 1;
				goto out;
			}
			xnu_pdpt[i] = le;
			mirrored_pdpt++;
		}
		logkv("xnu: mirrored Linux PML4 slots into IdlePML4", (u64_t)mirrored_pml4);
		logkv("xnu: mirrored Linux PDPT[444..511] into IdlePDPT", (u64_t)mirrored_pdpt);
	}

	/* Install XNU's IdlePDPT[0..443] into Linux's PML4[511] PDPT[0..443]. */
	int n = 0, last = -1;
	for (int i = 0; i <= XNU_X86_PDPT_LAST; i++) {
		if (!(pdpt_copy[i] & 1ULL))
			continue;
		if (window_pdpt[i] && !window_owned[i]) {
			logkv("xnu: Linux PML4[511] PDPT slot occupied, refusing:", (u64_t)i);
			ret = 1;
			goto out;
		}
		if (window_pdpt[i] != pdpt_copy[i]) {
			window_pdpt[i] = pdpt_copy[i];
			window_owned[i] = 1;
			last = i;
			n++;
		}
	}
	if (last >= 0)
		fki_window_set(&window_pdpt[last], pdpt_copy[last]);

	if (!tables_installed) {
		tables_installed = 1;
		logkv("xnu: installed XNU IdlePDPT entries into Linux PML4[511]", (u64_t)n);
		if (diag_macho_va)
			logkv("xnu: probe Mach-O magic via XNU PT", *(volatile unsigned int *)diag_macho_va);
		if (diag_boot_args_va) {
			volatile struct xnu_boot_args_x86 *ba = (volatile void *)diag_boot_args_va;
			logkv("xnu: probe boot_args Version via XNU PT", ba->Version);
		}
		if (diag_version_va)
			logs((const char *)diag_version_va);
	}
out:
	xnu_spin_unlock(&tables_lock);
	return ret;
}

static void flush_console_line_locked(void)
{
	if (!cons_len)
		return;
	char m[1024];
	static const char pfx[] = "xnu-cons] ";
	unsigned j = 0;

	for (unsigned i = 0; pfx[i]; i++)
		m[j++] = pfx[i];
	for (unsigned i = 0; i < cons_len && j < sizeof(m) - 1; i++)
		m[j++] = cons_line[i];
	m[j] = 0;
	cons_len = 0;
	logs(m);
}

static void flush_console_line(void)
{
	xnu_spin_lock(&cons_lock);
	flush_console_line_locked();
	xnu_spin_unlock(&cons_lock);
}

/* Secondary CPU kthread: waits for LINUX64_CALL_CPU_START, runs XNU in its own world. */
static int cpu_fn(void *arg)
{
	int c = (int)(unsigned long)arg;

	fki_thread_wait(&cpu_start_arg[c]);
	unsigned long start_val = __atomic_load_n(&cpu_start_arg[c], __ATOMIC_ACQUIRE);
	if (!start_val || __atomic_load_n(&stop_run, __ATOMIC_ACQUIRE)) {
		__atomic_store_n(&cpu_running[c], 0, __ATOMIC_RELEASE);
		while (!fki_thread_should_stop())
			fki_msleep(10);
		return 0;
	}
	unsigned long cpu_num = start_val & 0xffffUL;
	logkv("xnu: secondary XNU CPU starting, id", cpu_num);
	long r = xnu_world_call(a_slave_init, cpu_num);
	if (!r)
		logkv("xnu: _linux64_i386_slave_init returned unexpectedly on CPU", cpu_num);
	trigger_stop_all();
	__atomic_store_n(&cpu_running[c], 0, __ATOMIC_RELEASE);
	while (!fki_thread_should_stop())
		fki_msleep(10);
	return 0;
}

static void host_events_post(unsigned slot)
{
	unsigned int ev;

	if (slot_to_xnu_cpu[slot] != 0)
		return;
	ev = fki_events() & (xnu_chans | FKI_EVENT_BUS_MASK);
	if (!ev || !xnu_host_events)
		return;
	__atomic_fetch_or(xnu_host_events, ev, __ATOMIC_RELEASE);
	if (xnu_ipi_pending)
		__atomic_store_n(&xnu_ipi_pending[slot], 1, __ATOMIC_RELEASE);
}

static void xnu_bus_reset(void)
{
	struct fki_bus_req q;

	x_zero(&q, sizeof(q));
	q.op = FKI_BUS_OP_RESET;
	(void)fki_bus_op(&q);
}

static inline unsigned acct_bucket(unsigned long call)
{
	return (call >= 800 && call < 800 + ACCT_N - 1) ? (unsigned)(call - 800) : (ACCT_N - 1);
}

static char *put_str(char *p, char *end, const char *s)
{
	while (*s && p < end)
		*p++ = *s++;
	return p;
}

static char *put_dec(char *p, char *end, unsigned long v)
{
	char tmp[24];
	int n = 0;

	do {
		tmp[n++] = (char)('0' + (v % 10));
		v /= 10;
	} while (v && n < (int)sizeof(tmp));
	while (n-- > 0 && p < end)
		*p++ = tmp[n];
	return p;
}

static int perf_fn(void *arg)
{
	u64_t last_t = 0;
	static unsigned long last_ticks[ACCT_N];
	static unsigned long last_calls[ACCT_N];
	static unsigned long last_bus[ACCT_BUS_OPS];

	(void)arg;
	x_zero(last_ticks, sizeof(last_ticks));
	x_zero(last_calls, sizeof(last_calls));
	x_zero(last_bus, sizeof(last_bus));

	while (!fki_thread_should_stop()) {
		fki_msleep(2000);
		if (fki_thread_should_stop())
			break;
		if (!__atomic_load_n(&perf, __ATOMIC_RELAXED)) {
			last_t = 0;
			continue;
		}
		u64_t now = fki_counter();
		u64_t freq = fki_counter_frequency();
		if (!last_t || now <= last_t || !freq) {
			last_t = now;
			for (unsigned b = 0; b < ACCT_N; b++) {
				unsigned long t = 0, c = 0;
				for (unsigned s = 0; s < LINUX64_CPU_SLOTS; s++) {
					t += __atomic_load_n(&acct_ticks_slot[s][b], __ATOMIC_RELAXED);
					c += __atomic_load_n(&acct_calls_slot[s][b], __ATOMIC_RELAXED);
				}
				last_ticks[b] = t;
				last_calls[b] = c;
			}
			for (unsigned op = 0; op < ACCT_BUS_OPS; op++) {
				unsigned long c = 0;
				for (unsigned s = 0; s < LINUX64_CPU_SLOTS; s++)
					c += __atomic_load_n(&acct_bus_slot[s][op], __ATOMIC_RELAXED);
				last_bus[op] = c;
			}
			continue;
		}
		u64_t dt = now - last_t;
		last_t = now;
		char buf[640];
		char *p = buf;
		char *end = buf + sizeof(buf) - 1;
		p = put_str(p, end, "xnu: perf ms=");
		p = put_dec(p, end, (unsigned long)((dt * 1000ULL) / freq));
		for (unsigned b = 0; b < ACCT_N && p < end - 40; b++) {
			unsigned long t = 0, c = 0, dn, dtk;
			for (unsigned s = 0; s < LINUX64_CPU_SLOTS; s++) {
				t += __atomic_load_n(&acct_ticks_slot[s][b], __ATOMIC_RELAXED);
				c += __atomic_load_n(&acct_calls_slot[s][b], __ATOMIC_RELAXED);
			}
			dtk = t - last_ticks[b];
			dn = c - last_calls[b];
			last_ticks[b] = t;
			last_calls[b] = c;
			if (!dn)
				continue;
			if (b == ACCT_N - 1) {
				p = put_str(p, end, " other=");
			} else {
				p = put_str(p, end, " c");
				p = put_dec(p, end, 800UL + b);
				p = put_str(p, end, "=");
			}
			p = put_dec(p, end, (unsigned long)(((u64_t)dtk * 1000ULL) / dt));
			p = put_str(p, end, "pm/");
			p = put_dec(p, end, dn);
		}
		/* Report key polling-sensitive counts explicitly (even when 0). */
		{
			static const char *const bnames[ACCT_BUS_OPS] = {
				"rst", "tbl", "in", "pwr", "blg", "bls",
				"xst", "xrw", "xsy", "xej", "xds", "shm",
				"dgt", "dpr", "srg", "sun", "tlm", "gpu",
				"dsg", "ntx", "nrx", "mpop", "mgrow", "mshr",
				"mqry"
			};
			unsigned long bdelta[ACCT_BUS_OPS];
			for (unsigned op = 0; op < ACCT_BUS_OPS; op++) {
				unsigned long c = 0;
				for (unsigned s = 0; s < LINUX64_CPU_SLOTS; s++)
					c += __atomic_load_n(&acct_bus_slot[s][op], __ATOMIC_RELAXED);
				bdelta[op] = c - last_bus[op];
				last_bus[op] = c;
			}
			p = put_str(p, end, " bus[in=");
			p = put_dec(p, end, bdelta[FKI_BUS_OP_INPUT_READ]);
			p = put_str(p, end, ",pwr=");
			p = put_dec(p, end, bdelta[FKI_BUS_OP_POWER_READ]);
			p = put_str(p, end, ",ext=");
			p = put_dec(p, end, bdelta[FKI_BUS_OP_EXTDISK_STATE] + bdelta[FKI_BUS_OP_EXTDISK_RW]);
			p = put_str(p, end, ",shm=");
			p = put_dec(p, end, bdelta[FKI_BUS_OP_SHM_NOTIFY]);
			for (unsigned op = 0; op < ACCT_BUS_OPS && p < end - 20; op++) {
				if (op == FKI_BUS_OP_INPUT_READ || op == FKI_BUS_OP_POWER_READ ||
				    op == FKI_BUS_OP_EXTDISK_STATE || op == FKI_BUS_OP_EXTDISK_RW ||
				    op == FKI_BUS_OP_SHM_NOTIFY)
					continue;
				if (bdelta[op]) {
					p = put_str(p, end, ",");
					p = put_str(p, end, bnames[op]);
					p = put_str(p, end, "=");
					p = put_dec(p, end, bdelta[op]);
				}
			}
			p = put_str(p, end, "]");
		}
		*p = '\0';
		logs(buf);
	}
	return 0;
}

static long console_chan_input(void *buf, unsigned long len)
{
	unsigned long in, out;
	long n;

	if (!console_open)
		return 0;
	n = fki_chan_read(CONSOLE_CHAN, buf, len);
	if (n == 0 && (fki_chan_state(CONSOLE_CHAN, &in, &out) & FKI_CHAN_HUP) && !in)
		fki_chan_reopen(CONSOLE_CHAN);
	return n;
}

static long xnu_chan(struct linux64_chan_req *q)
{
	unsigned int n = q->chan, bit;
	unsigned long in = 0, out = 0;
	long r;

	if (n >= FKI_CHANNELS)
		return -19;
	bit = 1U << n;
	if (q->op == LINUX64_CHAN_OP_OPEN) {
		if (xnu_chans & bit)
			return -16;
		xnu_chans |= bit;
		r = fki_chan_open(n);
		if (r)
			xnu_chans &= ~bit;
		return r;
	}
	if (!(xnu_chans & bit))
		return -9;
	switch (q->op) {
	case LINUX64_CHAN_OP_CLOSE:
		fki_chan_close(n);
		xnu_chans &= ~bit;
		return 0;
	case LINUX64_CHAN_OP_READ:
		return fki_chan_read(n, q->buf, (unsigned long)q->len);
	case LINUX64_CHAN_OP_WRITE:
		return fki_chan_write(n, q->buf, (unsigned long)q->len);
	case LINUX64_CHAN_OP_STATE:
		r = fki_chan_state(n, &in, &out);
		q->in = in;
		q->out = out;
		return r;
	}
	return -22;
}

static inline void xnu_pmem_sync_backed_mb(void)
{
	if (xnu_pmem_on) {
		fki_u64 pages = __atomic_load_n(&xnu_pmem.backed_pages, __ATOMIC_RELAXED);
		__atomic_store_n(&ram_backed_mb, (unsigned long)((pages + 255ULL) >> 8), __ATOMIC_RELAXED);
	}
}

static int xnu_shm_reg_guest(unsigned int sl, u64_t gpa, u64_t sz, u64_t m0, u64_t m1)
{
	if (!sz || (gpa & 4095ULL) || (sz & 4095ULL) ||
	    gpa >= img.region.size || sz > img.region.size - gpa)
		return -22;
	if (xnu_pmem_on) {
		unsigned long gfn = (unsigned long)(gpa >> 12);
		unsigned long npages = (unsigned long)(sz >> 12);
		int r = fki_pmem_populate_range(&xnu_pmem, gfn, npages, 0);

		xnu_pmem_sync_backed_mb();
		if (r)
			return r;
		return fki_shm_register_pfns(sl, &xnu_pmem.g2h_pfn[gfn], npages, m0, m1);
	}
	if (!img.region.pa)
		return -22;
	return fki_shm_register(sl, img.region.pa + gpa, (unsigned long)sz, m0, m1);
}

static noinline long xnu_disk_sg_flush(const struct linux64_bus_req *q,
				       struct fki_disk_sg_seg *ksegs, unsigned int used,
				       u64_t file_off, unsigned slot)
{
	struct fki_bus_req fq;

	x_zero(&fq, sizeof(fq));
	fq.op = FKI_BUS_OP_DISK_SG;
	fq.unit = q->unit;
	fq.flags = (q->flags & LINUX64_DISK_SG_WRITE) | FKI_DISK_SG_KVA |
		   (q->unit == LINUX64_BUS_NONE ? FKI_DISK_SG_FILE : 0U);
	fq.arg0 = file_off;
	fq.arg1 = (q->unit == LINUX64_BUS_NONE) ? (fki_u64)(unsigned long)dk_file : 0ULL;
	fq.buf = ksegs;
	fq.len = (fki_u64)used * sizeof(ksegs[0]);
	fq.result = -6;
	if (__builtin_expect(__atomic_load_n(&perf, __ATOMIC_RELAXED), 0))
		acct_bus_slot[slot][FKI_BUS_OP_DISK_SG]++;
	fki_bus_op(&fq);
	return fq.result;
}

static noinline void xnu_bus_disk_sg(struct linux64_bus_req *q, unsigned slot)
{
	struct fki_disk_sg_seg ksegs[FKI_DISK_SG_MAX];
	const struct linux64_disk_sg_seg *in;
	unsigned int i, nr, used = 0;
	u64_t rem = ~0ULL;
	u64_t cur_file_off;
	unsigned long batch_bytes = 0;
	long total_done = 0;

	if ((q->flags & (LINUX64_DISK_SG_KVA | LINUX64_DISK_SG_FILE)) ||
	    !q->buf || !q->len || (q->len % sizeof(*in)) != 0 ||
	    !img.region.size || (xnu_pmem_on ? !xnu_pmem.g2h_pfn : !img.region.va)) {
		q->result = -22;
		return;
	}
	nr = (unsigned int)(q->len / sizeof(*in));
	if (!nr || nr > FKI_DISK_SG_MAX) {
		q->result = -22;
		return;
	}
	if (q->unit == LINUX64_BUS_NONE) {
		if (!dk_file) {
			q->result = -6;
			return;
		}
		if (q->arg0 >= dk_size) {
			q->result = 0;
			return;
		}
		rem = dk_size - q->arg0;
	}
	in = (const struct linux64_disk_sg_seg *)q->buf;
	cur_file_off = q->arg0;

	if (!xnu_pmem_on) {
		for (i = 0; i < nr; i++) {
			u64_t gpa = in[i].addr;
			fki_u32 slen = in[i].len;

			if (!slen || gpa >= img.region.size || slen > img.region.size - gpa) {
				q->result = -22;
				return;
			}
			if (q->unit == LINUX64_BUS_NONE) {
				if (!rem)
					break;
				if ((u64_t)slen > rem)
					slen = (fki_u32)rem;
				rem -= slen;
			}
			ksegs[used].addr = (fki_u64)(unsigned long)((char *)img.region.va + gpa);
			ksegs[used].len = slen;
			ksegs[used].reserved = 0;
			used++;
		}
		q->result = used ? xnu_disk_sg_flush(q, ksegs, used, cur_file_off, slot) : 0;
		return;
	}

	for (i = 0; i < nr; i++) {
		u64_t cgpa = in[i].addr;
		u64_t left = in[i].len;

		if (!left || cgpa >= img.region.size || left > img.region.size - cgpa) {
			q->result = total_done ? total_done : -22;
			return;
		}
		if (q->unit == LINUX64_BUS_NONE) {
			if (!rem)
				break;
			if (left > rem)
				left = rem;
			rem -= left;
		}
		while (left > 0) {
			unsigned long gfn = (unsigned long)(cgpa >> 12);
			unsigned long pg_off = (unsigned long)(cgpa & 4095ULL);
			unsigned long chunk = 4096UL - pg_off;
			void *kva;
			fki_u64 kaddr;

			if (chunk > left)
				chunk = (unsigned long)left;
			kva = fki_pmem_kva(&xnu_pmem, gfn);
			if (!kva) {
				q->result = total_done ? total_done : -14;
				return;
			}
			kaddr = (fki_u64)(unsigned long)((unsigned char *)kva + pg_off);
			if (used > 0 && ksegs[used - 1].addr + ksegs[used - 1].len == kaddr) {
				ksegs[used - 1].len += (fki_u32)chunk;
			} else {
				if (used == FKI_DISK_SG_MAX) {
					long r = xnu_disk_sg_flush(q, ksegs, used, cur_file_off, slot);
					if (r < 0) {
						q->result = total_done ? total_done : r;
						return;
					}
					total_done += r;
					cur_file_off += (u64_t)r;
					if ((unsigned long)r < batch_bytes) {
						q->result = total_done;
						return;
					}
					used = 0;
					batch_bytes = 0;
				}
				ksegs[used].addr = kaddr;
				ksegs[used].len = (fki_u32)chunk;
				ksegs[used].reserved = 0;
				used++;
			}
			batch_bytes += chunk;
			cgpa += chunk;
			left -= chunk;
		}
	}
	if (used > 0) {
		long r = xnu_disk_sg_flush(q, ksegs, used, cur_file_off, slot);
		if (r < 0)
			q->result = total_done ? total_done : r;
		else
			q->result = total_done + r;
	} else {
		q->result = total_done;
	}
}

static noinline void xnu_bus_mem_op(struct linux64_bus_req *q, unsigned slot)
{
	if (!xnu_pmem_on) {
		q->result = -95;
		return;
	}
	if (q->op == LINUX64_BUS_OP_MEM_POPULATE) {
		if (__builtin_expect(__atomic_load_n(&perf, __ATOMIC_RELAXED), 0))
			acct_bus_slot[slot][q->op]++;
		q->result = fki_pmem_populate_range(&xnu_pmem, (unsigned long)q->arg0,
						    (unsigned long)q->arg1, 1);
		xnu_pmem_sync_backed_mb();
		return;
	}
	if (q->op == LINUX64_BUS_OP_MEM_QUERY) {
		struct fki_pmem_stats st;

		if (!q->buf || q->len < sizeof(st)) {
			q->result = -22;
			return;
		}
		if (__builtin_expect(__atomic_load_n(&perf, __ATOMIC_RELAXED), 0))
			acct_bus_slot[slot][q->op]++;
		q->result = fki_pmem_query(&xnu_pmem, &st);
		if (q->result == 0)
			x_memcpy(q->buf, &st, sizeof(st));
		xnu_pmem_sync_backed_mb();
		return;
	}

	{
		unsigned long cnt = (unsigned long)q->arg0;
		const fki_u64 *src = (const fki_u64 *)q->buf;
		fki_u64 k_gfns[64];
		unsigned long off = 0;
		long total = 0;

		if (cnt > 256UL || (cnt && (!src || q->len < (fki_u64)cnt * sizeof(fki_u64)))) {
			q->result = -22;
			return;
		}
		if (q->op == LINUX64_BUS_OP_MEM_SHRINK) {
			for (unsigned long i = 0; i < cnt; i++) {
				if (src[i] < boot_pinned_pages) {
					q->result = -16;
					return;
				}
			}
		}
		if (__builtin_expect(__atomic_load_n(&perf, __ATOMIC_RELAXED), 0))
			acct_bus_slot[slot][q->op]++;
		while (off < cnt) {
			unsigned long n = cnt - off;
			long r;

			if (n > 64UL)
				n = 64UL;
			x_memcpy(k_gfns, &src[off], n * sizeof(fki_u64));
			r = (q->op == LINUX64_BUS_OP_MEM_GROW)
				? fki_pmem_grow(&xnu_pmem, k_gfns, n)
				: fki_pmem_shrink(&xnu_pmem, k_gfns, n);
			if (r < 0) {
				if (!total)
					total = r;
				break;
			}
			total += r;
			off += (unsigned long)r;
			if ((unsigned long)r < n)
				break;
		}
		xnu_pmem_sync_backed_mb();
		q->result = total;
	}
}

/* Linux-world upcall handler called via xnu_world_upcall(). */
static long xnu_hook_body(unsigned long call, unsigned long a1, unsigned long a2, unsigned slot)
{
	upcalls_slot[slot]++;
	if (call == LINUX64_CALL_X86_USER_RUN && a1) {
		struct linux64_x86_user_req *q = (struct linux64_x86_user_req *)a1;
		struct fki_x86_user_regs *regs = (struct fki_x86_user_regs *)&q->rax;
		struct fki_x86_user_stop *stop = (struct fki_x86_user_stop *)&q->stop_kind;
		int err;

		user_run_slot[slot]++;
		q->stop_kind = 0;
		q->vector    = 0;
		q->err_code  = 0;
		q->cr2       = 0;

		err = fki_x86_run_user(regs, stop);
		q->result = err;
		if (trace_user > 0 && user_run_slot[slot] >= (unsigned long)trace_user &&
		    user_run_slot[slot] < (unsigned long)trace_user + 60) {
			logkv("xnu: ustop #", user_run_slot[slot]);
			logkv("xnu:   kind|vec", ((u64_t)(unsigned int)stop->kind << 32) | (unsigned int)stop->vector);
			logkv("xnu:   rax", q->rax);
			logkv("xnu:   rdi", q->rdi);
			logkv("xnu:   rip", q->rip);
			if (stop->kind == LINUX64_STOP_PAGEFAULT || stop->kind == LINUX64_STOP_EXCEPTION) {
				logkv("xnu:   cr2", stop->cr2);
				logkv("xnu:   err", stop->err_code);
			}
		}
		return 0;
	}
	if (call == LINUX64_CALL_IPI) {
		unsigned target_slot = (unsigned)(a1 & (LINUX64_CPU_SLOTS - 1));
		int tc = slot_to_xnu_cpu[target_slot];

		if (tc >= 0 && tc < ncpus_active)
			fki_kick_cpu(tc);
		return 0;
	}
	if (call == LINUX64_CALL_CPU_START) {
		unsigned target_slot = (unsigned)(a1 & (LINUX64_CPU_SLOTS - 1));
		int tc = slot_to_xnu_cpu[target_slot];

		if (tc <= 0 || tc >= ncpus_active || !cpu_threads[tc] || !a_slave_init) {
			logkv("xnu: CPU_START invalid target slot", a1);
			return 0;
		}
		__atomic_store_n(&cpu_running[tc], 1, __ATOMIC_RELEASE);
		__atomic_store_n(&cpu_start_arg[tc], (a2 & 0xffffUL) | 0x10000UL, __ATOMIC_RELEASE);
		fki_thread_wake(cpu_threads[tc]);
		return 0;
	}
	if (call == LINUX64_CALL_USER_ENTER) {
		logkv("xnu: first entry into x86_64 Ring 3 user space at rip", a1);
		return 0;
	}
	if (call == LINUX64_CALL_CONSOLE_READ) {
		struct linux64_buf_req *q = (struct linux64_buf_req *)a1;
		long n;
		if (!q)
			return 0;
		q->result = 0;
		n = q->len ? fki_console_read(q->buf, (unsigned long)q->len) : 0;
		if (n <= 0 && q->len)
			n = console_chan_input(q->buf, (unsigned long)q->len);
		if (n > 0) {
			q->result = n;
		} else if (ci_file && __atomic_exchange_n(&ci_lock, 1, __ATOMIC_ACQUIRE) == 0) {
			n = fki_file_rw(ci_file, 0, q->buf, (unsigned long)q->len, ci_off);
			if (n > 0) {
				ci_off += (fki_u64)n;
				q->result = n;
			}
			__atomic_store_n(&ci_lock, 0, __ATOMIC_RELEASE);
		}
		return 0;
	}
	if (call == LINUX64_CALL_CHAN) {
		struct linux64_chan_req *q = (struct linux64_chan_req *)a1;
		if (q)
			q->result = xnu_chan(q);
		return 0;
	}
	if (call == LINUX64_CALL_RAMDISK_SIZE) {
		if (a1)
			*(u64_t *)a1 = hd_file ? hd_size : 0;
		return 0;
	}
	if (call == LINUX64_CALL_RAMDISK_RW) {
		struct linux64_rw_req *q = (struct linux64_rw_req *)a1;
		if (!q)
			return 0;
		if (!hd_file)
			q->result = -6;
		else if (q->write && !hostdisk_rw)
			q->result = -30;
		else
			q->result = fki_file_rw(hd_file, (int)q->write, q->buf, (unsigned long)q->len, q->off);
		return 0;
	}
	if (call == LINUX64_CALL_DISK_SIZE) {
		if (a1)
			*(u64_t *)a1 = dk_file ? dk_size : 0;
		return 0;
	}
	if (call == LINUX64_CALL_DISK_RW) {
		struct linux64_rw_req *q = (struct linux64_rw_req *)a1;
		if (q)
			q->result = dk_file ? fki_file_rw(dk_file, (int)q->write, q->buf, (unsigned long)q->len, q->off) : -6;
		return 0;
	}
	if (call == LINUX64_CALL_NET_SEND || call == LINUX64_CALL_NET_RECV) {
		struct linux64_buf_req *q = (struct linux64_buf_req *)a1;
		if (!q)
			return 0;
		q->result = call == LINUX64_CALL_NET_SEND
		    ? fki_net_send(q->buf, (unsigned long)q->len)
		    : fki_net_recv(q->buf, (unsigned long)q->len);
		return 0;
	}
	if (call == LINUX64_CALL_INPUT_READ) {
		struct linux64_buf_req *q = (struct linux64_buf_req *)a1;
		unsigned long want;
		long n;
		if (!q)
			return 0;
		q->result = 0;
		if (fb_width <= 0 && !in_file) {
			/* Headless boot with no input source: let XnuInput stay idle. */
			q->result = -19;
			return 0;
		}
		want = (unsigned long)(q->len & ~7ULL);
		if (want) {
			struct fki_bus_req bq;
			x_zero(&bq, sizeof(bq));
			bq.op = FKI_BUS_OP_INPUT_READ;
			bq.buf = q->buf;
			bq.len = want;
			n = fki_bus_op(&bq);
			if (__builtin_expect(__atomic_load_n(&perf, __ATOMIC_RELAXED), 0))
				acct_bus_slot[slot][FKI_BUS_OP_INPUT_READ]++;
		} else {
			n = 0;
		}
		if (n >= 8) {
			q->result = n;
		} else if (in_file && __atomic_exchange_n(&in_lock, 1, __ATOMIC_ACQUIRE) == 0) {
			n = want ? fki_file_rw(in_file, 0, q->buf, want, in_off) : 0;
			if (n > 0) {
				n &= ~7L;
				in_off += (fki_u64)n;
			}
			q->result = n;
			__atomic_store_n(&in_lock, 0, __ATOMIC_RELEASE);
		}
		return 0;
	}
	if (call == LINUX64_CALL_BUS && a1) {
		struct linux64_bus_req *q = (struct linux64_bus_req *)a1;
		struct fki_bus_req fq;

		if (q->op == LINUX64_BUS_OP_SHM_REGISTER) {
			/* Dynamic guest-allocated SHM slots (FB1..FB3, CURSOR). */
			unsigned int sl = q->unit;
			u64_t gpa = q->arg0;
			u64_t sz = q->arg1;
			u64_t m0 = 0, m1 = 0;
			int valid_slot = (sl >= FKI_SHM_FB1 && sl < FKI_SHM_FB1 + (FKI_MAX_DISPLAYS - 1U)) ||
					 (sl == FKI_SHM_CURSOR);

			if (!valid_slot) {
				q->result = -22;
				return 0;
			}
			if (q->buf && q->len >= 16) {
				const u64_t *meta = (const u64_t *)q->buf;
				m0 = meta[0];
				m1 = meta[1];
			}
			q->result = xnu_shm_reg_guest(sl, gpa, sz, m0, m1);
			return 0;
		}
		if (q->op == LINUX64_BUS_OP_SHM_UNREGISTER) {
			unsigned int sl = q->unit;
			int valid_slot = (sl >= FKI_SHM_FB1 && sl < FKI_SHM_FB1 + (FKI_MAX_DISPLAYS - 1U)) ||
					 (sl == FKI_SHM_CURSOR);

			if (!valid_slot) {
				q->result = -22;
				return 0;
			}
			fki_shm_unregister(sl);
			q->result = 0;
			return 0;
		}
		if (q->op == LINUX64_BUS_OP_MEM_POPULATE ||
		    q->op == LINUX64_BUS_OP_MEM_GROW ||
		    q->op == LINUX64_BUS_OP_MEM_SHRINK ||
		    q->op == LINUX64_BUS_OP_MEM_QUERY) {
			xnu_bus_mem_op(q, slot);
			return 0;
		}

		if (q->op == LINUX64_BUS_OP_DISK_SG) {
			xnu_bus_disk_sg(q, slot);
			return 0;
		}

		fq.op = q->op;
		fq.unit = q->unit;
		fq.flags = q->flags;
		fq.reserved = q->reserved;
		fq.arg0 = q->arg0;
		fq.arg1 = q->arg1;
		fq.buf = q->buf;
		fq.len = q->len;
		fq.result = -6;
		if (__builtin_expect(__atomic_load_n(&perf, __ATOMIC_RELAXED), 0) && fq.op < ACCT_BUS_OPS)
			acct_bus_slot[slot][fq.op]++;
		fki_bus_op(&fq);
		q->arg0 = fq.arg0;
		q->arg1 = fq.arg1;
		q->result = fq.result;
		return 0;
	}
	if (call == LINUX64_CALL_KEYSTORE_RW) {
		struct linux64_rw_req *q = (struct linux64_rw_req *)a1;
		if (q)
			q->result = ks_file ? fki_file_rw(ks_file, (int)q->write, q->buf, (unsigned long)q->len, q->off) : -6;
		return 0;
	}
	if (call == LINUX64_CALL_HOSTCALL) {
		struct linux64_hostcall_req *q = (struct linux64_hostcall_req *)a1;
		if (q)
			q->result = fki_hostcall(q->req, (unsigned long)q->len, q->reply, (unsigned long)q->max);
		return 0;
	}
	if (call == LINUX64_CALL_DISK_SYNC) {
		long r = -6;
		if (dk_file) {
			r = fki_file_sync(dk_file);
			if (hd_file && hostdisk_rw) {
				long hr = fki_file_sync(hd_file);
				if (r == 0 && hr < 0)
					r = hr;
			}
		} else if (hd_file && hostdisk_rw) {
			r = fki_file_sync(hd_file);
		}
		if (a1)
			*(long long *)a1 = r;
		return 0;
	}
	if (call == LINUX64_CALL_DISK_DISCARD) {
		if (dk_file)
			fki_file_discard(dk_file, a1, a2);
		else if (hd_file && hostdisk_rw)
			fki_file_discard(hd_file, a1, a2);
		return 0;
	}
	if (call == LINUX64_CALL_KPRINTF) {
		char m[280];
		const char *f = (const char *)a1;
		unsigned i = 0, j = 0;
		unsigned long kc;

		m[j++] = 'x'; m[j++] = 'n'; m[j++] = 'u'; m[j++] = ']'; m[j++] = ' ';
		while (f && f[i] && j < sizeof(m) - 1) {
			if (f[i] != '\n' && f[i] != '\r')
				m[j++] = f[i];
			i++;
		}
		m[j] = 0;
		kc = __atomic_add_fetch(&kcount, 1, __ATOMIC_RELAXED);
		if (!(f && !x_strncmp(f, "kernel_startup_initialize_upto[", 31)))
			logs(m);
		if (kmax && kc >= (unsigned long)kmax) {
			logs("xnu: kprintf budget reached");
			return 1;
		}
		return 0;
	}
	if (call == LINUX64_CALL_CONSOLE_WRITE && a1 && a2) {
		const char *b = (const char *)a1;
		fki_console_write(b, a2);
		xnu_spin_lock(&cons_lock);
		for (unsigned long i = 0; i < a2; i++) {
			char c = b[i];
			if (c == '\r')
				continue;
			if (c != '\n')
				cons_line[cons_len++] = c;
			if (c == '\n' || cons_len >= sizeof(cons_line) - 1)
				flush_console_line_locked();
		}
		xnu_spin_unlock(&cons_lock);
		return 0;
	}
	if (call == LINUX64_CALL_KERNEL_TABLES)
		return handle_kernel_tables(a1, a2);
	if (call == LINUX64_CALL_IDLE) {
		unsigned long ic = ++idle_slot[slot];

		if (slot_to_xnu_cpu[slot] == 0 && (ic & (ic - 1)) == 0)
			logkv("xnu: XNU idle, count", ic);
		if (!a1) {
			fki_yield();
		} else {
			u64_t ns = a1 < 20000000ULL ? a1 : 20000000ULL;
			u64_t freq = fki_counter_frequency();
			fki_idle_until(fki_counter() + (ns * (freq / 1000ULL)) / 1000000ULL,
			    ns, (const volatile unsigned int *)a2);
		}
		return slot_to_xnu_cpu[slot] == 0 && idle_max && ic >= (unsigned long)idle_max;
	}
	if (call == LINUX64_CALL_PREEMPTED) {
		fki_yield();
		return 0;
	}
	if (call == LINUX64_CALL_WALLCLOCK && a1) {
		fki_u64 *t = (fki_u64 *)a1;
		fki_realtime(&t[0], &t[1]);
		return 0;
	}
	if (call == LINUX64_CALL_RANDOM && a1 && a2) {
		fki_random((void *)a1, a2);
		return 0;
	}
	if (call == LINUX64_CALL_ASSERT && a1) {
		const struct linux64_assert_info *a = (const void *)a1;
		char m[260];
		unsigned j = 0, i;
		const char *parts[3] = { "xnu: XNU assert failed: ", a->file, ": " };

		for (int p = 0; p < 3; p++)
			for (i = 0; parts[p] && parts[p][i] && j < sizeof(m) - 1; i++)
				m[j++] = parts[p][i];
		for (i = 0; a->expr && a->expr[i] && j < sizeof(m) - 1; i++)
			m[j++] = a->expr[i];
		m[j] = 0;
		logs_alert(m);
		logkv("xnu:   at line", (u64_t)a->line);
		return assert_fatal;
	}
	if (call == LINUX64_CALL_PANIC) {
		flush_console_line();
		char m[512];
		const char *f = (const char *)a1;
		unsigned i = 0;

		while (f && f[i] && i < sizeof(m) - 1) {
			m[i] = f[i];
			i++;
		}
		m[i] = 0;
		logs_alert("xnu: XNU panic:");
		logs_alert(m);
		logkv("xnu: panic caller", a2);
		logkv("xnu: panic CPU slot", (u64_t)slot);
		/* Walk saved XNU RBP chain safely via fki_high_read_u64x2. */
		unsigned long fp = (unsigned long)this_world()->xnu_regs[1]; /* saved XNU %rbp */
		for (int k = 0; k < 20 && fp >= XNU_X86_VA_LO && fp + 16 <= XNU_X86_VA_HI && !(fp & 7UL); k++) {
			fki_u64 next_fp = 0, ret_rip = 0;
			if (fki_high_read_u64x2(fp, &next_fp, &ret_rip) != 0)
				break;
			logkv("xnu:   frame", ret_rip);
			if (next_fp <= fp || next_fp - fp > 0x100000ULL)
				break;
			fp = (unsigned long)next_fp;
		}
		return 1;
	}
	if (call == LINUX64_CALL_HALT) {
		flush_console_line();
		logs(a1 ? "xnu: hosted system asked for restart: run ended" : "xnu: hosted system halted: run ended");
		return 1;
	}
	logkv("xnu: unhandled x86_64 upcall", call);
	return 0;
}

long xnu_hook(unsigned long call, unsigned long a1, unsigned long a2)
{
	unsigned slot = this_slot();
	int do_perf = __builtin_expect(__atomic_load_n(&perf, __ATOMIC_RELAXED), 0);
	u64_t t0 = do_perf ? fki_counter() : 0;

	if (__atomic_load_n(&stop_run, __ATOMIC_ACQUIRE)) {
		if (!__atomic_exchange_n(&stop_logged, 1, __ATOMIC_ACQ_REL))
			logs("xnu: run stopped by the host (stop_run)");
		return 1;
	}
	long r = xnu_hook_body(call, a1, a2, slot);
	if (do_perf) {
		unsigned b = acct_bucket(call);
		acct_ticks_slot[slot][b] += fki_counter() - t0;
		acct_calls_slot[slot][b]++;
	}
	if (r) {
		trigger_stop_all();
		return 1;
	}
	if (__atomic_load_n(&stop_run, __ATOMIC_ACQUIRE)) {
		if (!__atomic_exchange_n(&stop_logged, 1, __ATOMIC_ACQ_REL))
			logs("xnu: run stopped by the host (stop_run)");
		return 1;
	}
	host_events_post(slot);
	return 0;
}

/* ---- M1: smoke test in Ring 0 via xnu_world_call ---- */

static int run_m1(void)
{
	int n = macho_rebase(&img);

	logkv("xnu: x86_64 relocations applied", (u64_t)n);
	if (n < 0)
		return n;

	u64_t v = macho_sym(&img, "_version");
	u64_t sl = macho_sym(&img, "_strlen");
	u64_t cr = macho_sym(&img, "_crc32");

	if (!v || !sl || !cr) {
		logs("xnu: symbols missing (_version / _strlen / _crc32)");
		return -2;
	}
	logkv("xnu: _version at", v);
	logkv("xnu: _strlen  at", sl);
	logkv("xnu: _crc32   at", cr);

	long aborted = xnu_world_call(sl, v);
	if (aborted) {
		logs("xnu: _strlen aborted unexpectedly");
		return -5;
	}
	unsigned long len = (unsigned long)xnu_W.call_ret;

	aborted = xnu_world_call3(cr, 0, v, len);
	if (aborted) {
		logs("xnu: _crc32 aborted unexpectedly");
		return -5;
	}
	unsigned int crc = (unsigned int)xnu_W.call_ret;

	logs("xnu: x86_64 XNU code ran natively inside Linux Ring 0; version string:");
	if (len > 0 && len < 512)
		fki_log((const char *)v, len);
	logkv("xnu: strlen(version) computed by XNU", len);
	logkv("xnu: crc32(version) computed by XNU", crc);

	u64_t up = macho_sym(&img, "_xnu_m1_upcall_test");
	if (up) {
		unsigned s0 = this_slot();
		upcalls_slot[s0] = 0;
		stop_run = 0;
	stop_logged = 0;
		aborted = xnu_world_call(up, (unsigned long)xnu_world_upcall);
		logkv("xnu: upcall test aborted", (u64_t)aborted);
		logkv("xnu: upcall test count", upcalls_slot[s0]);
		logkv("xnu: upcall test return", xnu_W.call_ret);
	}
	return 0;
}

/* ---- Shared PML4[511] contiguous DRAM + bootstrap PDPT[0] setup ---- */

#define XNU_WINDOW_BASE (img.vmlow & ~0x1fffffULL)

static int map_pml4_511_dram(u64_t want_bytes, u64_t *image_off_out)
{
	u64_t image_size = img.vmhigh - img.vmlow;
	u64_t image_off;
	unsigned long caps = fki_caps();
	unsigned long long *pdpt;
	fki_u64 pdpt_pa;
	unsigned idx = (unsigned)((XNU_WINDOW_BASE >> 30) & 511);
	int err;

	if (img.vmlow < XNU_X86_VA_LO || img.vmhigh > XNU_X86_VA_HI) {
		logs("xnu: x86_64 link address outside Linux PML4[511] free window [0xffffff8000000000, 0xffffffee00000000)");
		return -22;
	}
	image_off = img.vmlow - XNU_WINDOW_BASE;
	if (want_bytes < image_off + image_size + 0x2000000ULL)
		want_bytes = image_off + image_size + 0x2000000ULL;

	xnu_pmem_on = (paged_mem > 0) ||
		      (paged_mem < 0 && (caps & FKI_CAP_PMEM) && !(caps & FKI_CAP_CARVE_OUT));

	if (xnu_pmem_on) {
		u64_t dram_bytes = (want_bytes + 0x1fffffULL) & ~0x1fffffULL;
		u64_t fb_est = (fb_width > 0 && fb_height > 0)
			? (u64_t)(unsigned int)fb_width * (u64_t)(unsigned int)fb_height * 4ULL
			: 0ULL;
		u64_t pt_overhead = (dram_bytes >> 9) + fb_est + 0x10000000ULL;
		u64_t need_bytes = image_off + image_size + pt_overhead;
		unsigned long max_pages = (unsigned long)(dram_bytes >> 12);
		unsigned long min_pages, init_pages, resv_pages, boot_map_pages;
		u64_t boot_map, max_slot;
		unsigned first = (unsigned)((XNU_WINDOW_BASE >> 21) & 511);
		fki_u64 boot_pd_pa = 0;

		if (ram_min_mb > 0)
			min_pages = (unsigned long)ram_min_mb << 8;
		else
			min_pages = (max_pages > (1024UL << 8)) ? (1024UL << 8) : max_pages;
		if (min_pages > max_pages)
			min_pages = max_pages;

		if (ram_init_mb > 0) {
			init_pages = (unsigned long)ram_init_mb << 8;
		} else {
			unsigned long floor_pages = (min_pages > (1408UL << 8)) ? min_pages : (1408UL << 8);
			init_pages = (max_pages < floor_pages) ? max_pages : floor_pages;
		}
		if (need_bytes < dram_bytes && ((u64_t)init_pages << 12) < need_bytes)
			init_pages = (unsigned long)((need_bytes + 0xfffULL) >> 12);
		if (init_pages < min_pages)
			init_pages = min_pages;
		if (init_pages > max_pages)
			init_pages = max_pages;

		resv_pages = (host_reserve_mb > 0) ? ((unsigned long)host_reserve_mb << 8) : 0UL;
		err = fki_pmem_alloc(&xnu_pmem, max_pages, min_pages, resv_pages);
		if (err) {
			logkv("xnu: fki_pmem_alloc failed, err", (u64_t)err);
			xnu_pmem_on = 0;
			return err;
		}
		err = fki_pmem_populate_range(&xnu_pmem, 0, init_pages, 1);
		xnu_pmem_sync_backed_mb();
		if (err) {
			logkv("xnu: fki_pmem_populate_range failed, err", (u64_t)err);
			fki_pmem_free(&xnu_pmem);
			xnu_pmem_on = 0;
			return err;
		}
		img.region.va = 0;
		img.region.pa = 0;
		img.region.size = dram_bytes;
		img.region.handle = 0;

		max_slot = (u64_t)(512 - first) << 21;
		boot_map = (u64_t)init_pages << 12;
		if (boot_map > max_slot)
			boot_map = max_slot;
		boot_map_pages = (unsigned long)(boot_map >> 12);
		err = fki_pmem_build_boot_pd(&xnu_pmem, first, boot_map_pages, &boot_pd_pa);
		if (err) {
			logkv("xnu: fki_pmem_build_boot_pd failed, err", (u64_t)err);
			fki_pmem_free(&xnu_pmem);
			xnu_pmem_on = 0;
			return err;
		}
		err = fki_window_l1(XNU_WINDOW_BASE, &pdpt, &pdpt_pa);
		if (err) {
			logs("xnu: failed to locate Linux PML4[511] PDPT");
			fki_pmem_free(&xnu_pmem);
			xnu_pmem_on = 0;
			return err;
		}
		if (idx > XNU_X86_PDPT_LAST) {
			logs("xnu: PDPT slot enters Linux EFI/kernel area");
			fki_pmem_free(&xnu_pmem);
			xnu_pmem_on = 0;
			return -22;
		}
		if (pdpt[idx]) {
			logkv("xnu: PDPT slot already occupied by Linux:", pdpt[idx]);
			fki_pmem_free(&xnu_pmem);
			xnu_pmem_on = 0;
			return -16;
		}
		window_slot = &pdpt[idx];
		window_pdpt = pdpt;
		window_owned[idx] = 1;
		fki_window_set(window_slot, boot_pd_pa | 0x3ULL);
		logkv("xnu: paged guest RAM max_mb", dram_bytes >> 20);
		logkv("xnu: paged guest RAM init_backed_mb", (u64_t)xnu_pmem.backed_pages >> 8);
		logkv("xnu: paged guest RAM min_mb", (u64_t)xnu_pmem.min_pages >> 8);
	} else {
		err = fki_contig_alloc(want_bytes, &img.region);
		if (err) {
			logkv("xnu: contiguous allocation failed, err", (u64_t)err);
			return err;
		}
		if (img.region.pa & 0x1fffffULL) {
			logs("xnu: contiguous DRAM not 2 MiB aligned");
			return -22;
		}
		logkv("xnu: contiguous DRAM at phys", img.region.pa);
		logkv("xnu: contiguous DRAM size", img.region.size);

		err = fki_contig_alloc(4096, &pdpage);
		if (err)
			return err;
		unsigned long long *pd = pdpage.va;
		unsigned first = (unsigned)((XNU_WINDOW_BASE >> 21) & 511);
		u64_t boot_map = img.region.size;
		u64_t max_slot = (u64_t)(512 - first) << 21;

		if (boot_map > max_slot)
			boot_map = max_slot;
		for (u64_t o = 0; o < boot_map; o += 0x200000ULL) {
			/* 2 MiB RWX page: Present (0x1) | Read/Write (0x2) | PageSize (0x80) = 0x83 */
			pd[first + (o >> 21)] = (img.region.pa + o) | 0x83ULL;
		}

		err = fki_window_l1(XNU_WINDOW_BASE, &pdpt, &pdpt_pa);
		if (err) {
			logs("xnu: failed to locate Linux PML4[511] PDPT");
			return err;
		}
		logkv("xnu: PML4[511] PDPT phys", pdpt_pa);
		logkv("xnu: PDPT slot", idx);
		if (idx > XNU_X86_PDPT_LAST) {
			logs("xnu: PDPT slot enters Linux EFI/kernel area");
			return -22;
		}
		if (pdpt[idx]) {
			logkv("xnu: PDPT slot already occupied by Linux:", pdpt[idx]);
			return -16;
		}
		window_slot = &pdpt[idx];
		window_pdpt = pdpt;
		window_owned[idx] = 1;
		fki_window_set(window_slot, pdpage.pa | 0x3ULL);
		logs("xnu: PML4[511] bootstrap window mapped at link address");
	}

	err = macho_copy(&img, (char *)XNU_WINDOW_BASE + image_off);
	if (err) {
		logkv("xnu: macho_copy into PML4[511] window failed", (u64_t)err);
		return err;
	}
	img.slide = 0;
	*image_off_out = image_off;
	return 0;
}

static int run_m2b_window_test(void)
{
	u64_t image_off = 0;
	u64_t want = (img.vmhigh - (img.vmlow & ~0x1fffffULL)) + 0x60000 + ((u64_t)ram_mb << 20);
	int err;

	/* Keep M1 window test modest so 512 MiB carve-out easily holds it. */
	if (ram_mb >= 512)
		want = (u64_t)ram_mb << 20;
	err = map_pml4_511_dram(want, &image_off);
	if (err)
		return err;
	return run_m1();
}

/* ---- M2: Full x86_64 hosted XNU boot (linux64_i386_init -> i386_init -> kernel_bootstrap) ---- */

static int parse_hex_nibble(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static int parse_uuid16(const char *s, unsigned char out[16])
{
	unsigned int idx = 0;

	if (!s || !s[0])
		return 0;
	while (*s && idx < 16) {
		if (*s == '-') {
			s++;
			continue;
		}
		int hi = parse_hex_nibble(s[0]);
		int lo = s[1] ? parse_hex_nibble(s[1]) : -1;
		if (hi < 0 || lo < 0)
			return 0;
		out[idx++] = (unsigned char)((hi << 4) | lo);
		s += 2;
	}
	return idx == 16;
}

static int build_x86_adt(void *buf, unsigned long cap, u64_t tc_gpa,
			 u64_t audio_gpa, u64_t audio_sz,
			 u64_t clip_gpa, u64_t clip_sz, unsigned long *out_len)
{
	struct adt a;
	unsigned char seed[64];
	char compat[80];
	const char *mdl = (model && model[0]) ? model : "iMac20,1";
	const char *ser = (serial && serial[0]) ? serial : "XNULINUX0001";
	unsigned long mlen = x_strlen(mdl);
	u64_t tsc_hz = fki_counter_frequency();
	u64_t art_hz = 24000000ULL;
	u64_t init_tsc = fki_counter();

	if (mlen > 64)
		mlen = 64;
	x_memcpy(compat, mdl, mlen);
	compat[mlen] = '\0';
	x_memcpy(compat + mlen + 1, "ACPI", 5);

	fki_random(seed, sizeof(seed));
	adt_init(&a, buf, cap);

	/* Root node: 4 props, 4 children (chosen, product, options, efi) */
	adt_node(&a, 4, 4);
	adt_prop_str(&a, "name", "device-tree");
	adt_prop_str(&a, "model", mdl);
	adt_prop(&a, "compatible", compat, (unsigned)(mlen + 1 + 5));
	adt_prop_str(&a, "serial-number", ser);

	/* /chosen: 6 (+ optional UUID/shm props), 3 children (memory-map, manifest-properties, asmb) */
	{
		char root_matching[256] = "";
		int has_boot = (boot_uuid && boot_uuid[0]) ? 1 : 0;
		int has_preboot = (preboot_uuid && preboot_uuid[0]) ? 1 : 0;
		int has_root = 0;

		int has_audio = (audio_sz > 0) ? 1 : 0;
		int has_clip = (clip_sz > 0) ? 1 : 0;
		int has_gpu_model = (gpu_model && gpu_model[0]) ? 1 : 0;
		int has_gpu_vendor = (gpu_vendor != 0) ? 1 : 0;
		int has_gpu_vram = (gpu_vram_mb != 0) ? 1 : 0;

		if (root_uuid && x_strlen(root_uuid) == 36) {
			static const char pre[] = "<dict><key>IOProviderClass</key><string>IOMedia</string><key>IOPropertyMatch</key>"
			    "<dict><key>UUID</key><string>";
			static const char post[] = "</string></dict></dict>";
			x_memcpy(root_matching, pre, sizeof(pre) - 1);
			x_memcpy(root_matching + sizeof(pre) - 1, root_uuid, 36);
			x_memcpy(root_matching + sizeof(pre) - 1 + 36, post, sizeof(post));
			has_root = 1;
		}
		adt_node(&a, 6 + has_root + has_boot + has_preboot + has_audio + has_clip +
			 has_gpu_model + has_gpu_vendor + has_gpu_vram, 3);
		if (has_root)
			adt_prop_str(&a, "root-matching", root_matching);
		if (has_boot)
			adt_prop_str(&a, "boot-uuid", boot_uuid);
		if (has_preboot)
			adt_prop_str(&a, "apfs-preboot-uuid", preboot_uuid);
		if (has_audio) {
			u64_t ash[2] = { audio_gpa, audio_sz };
			adt_prop(&a, "xnu-audio-shm", ash, sizeof(ash));
		}
		if (has_clip) {
			u64_t csh[2] = { clip_gpa, clip_sz };
			adt_prop(&a, "xnu-clip-shm", csh, sizeof(csh));
		}
		if (has_gpu_model)
			adt_prop_str(&a, "xnu-gpu-model", gpu_model);
		if (has_gpu_vendor)
			adt_prop_u32(&a, "xnu-gpu-vendor", gpu_vendor);
		if (has_gpu_vram)
			adt_prop_u32(&a, "xnu-gpu-vram-mb", gpu_vram_mb);
		adt_prop_str(&a, "name", "chosen");
		adt_prop(&a, "random-seed", seed, sizeof(seed));
		{
			static unsigned char nvram_buf[0x10000];
			x_zero(nvram_buf, sizeof(nvram_buf));
			if (nv_file)
				fki_file_pread(nv_file, nvram_buf, sizeof(nvram_buf), 0);
			adt_prop_u32(&a, "nvram-bank-size", sizeof(nvram_buf));
			adt_prop_u32(&a, "nvram-bank-count", 1);
			adt_prop_u32(&a, "nvram-current-bank", 0);
			/* Record the live DT location of nvram-proxy-data so shutdown can persist updates. */
			nv_dt_ptr = a.p + 36;
			adt_prop(&a, "nvram-proxy-data", nvram_buf, sizeof(nvram_buf));
		}
	}

	/* /chosen/memory-map */
	adt_node(&a, 1 + (tc_size ? 1 : 0), 0);
	adt_prop_str(&a, "name", "memory-map");
	if (tc_size) {
		u64_t tc[2] = { tc_gpa, (u64_t)tc_size + 8ULL };
		adt_prop(&a, "TrustCache", tc, sizeof(tc));
	}

	/* /chosen/manifest-properties */
	adt_node(&a, 1, 0);
	adt_prop_str(&a, "name", "manifest-properties");

	/* /chosen/asmb (SIP configuration for csr_bootstrap) */
	adt_node(&a, 3, 0);
	adt_prop_str(&a, "name", "asmb");
	adt_prop_u64(&a, "lp-sip0", 0x2ULL);
	adt_prop_u32(&a, "lp-sip1", 1U);

	/* /product: 2 props, 0 children */
	adt_node(&a, 2, 0);
	adt_prop_str(&a, "name", "product");
	adt_prop_str(&a, "product-name", mdl);

	/* /options: 1 prop, 0 children (IODTNVRAM node required by kernelmanagerd and AppleImage4) */
	adt_node(&a, 1, 0);
	adt_prop_str(&a, "name", "options");

	/* /efi: 1 prop, 1 child (platform) */
	adt_node(&a, 1, 1);
	adt_prop_str(&a, "name", "efi");

	/* /efi/platform: 5 props, 0 children */
	adt_node(&a, 5, 0);
	adt_prop_str(&a, "name", "platform");
	adt_prop_u64(&a, "FSBFrequency", tsc_hz);
	adt_prop_u64(&a, "ARTFrequency", art_hz);
	adt_prop_u64(&a, "InitialTSC", init_tsc);
	{
		unsigned char sysid[16] = {
			0x58, 0x4e, 0x55, 0x4c, 0x49, 0x4e, 0x55, 0x58,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01
		};
		parse_uuid16(system_id, sysid);
		adt_prop(&a, "system-id", sysid, sizeof(sysid));
	}

	if (a.err)
		return -28;
	*out_len = adt_size(&a);
	return 0;
}

/* Write one framebuffer snapshot with an 8-byte little-endian seqlock counter at offset fb_bytes
 * (odd while writing, even when complete) so readers mapping fb_dump can reject torn frames
 * without breaking tools that read only 0..fb_bytes (such as fb2png.py). */
static void fb_dump_write(void *f, u64_t *seq)
{
	(*seq)++;
	fki_file_pwrite(f, seq, sizeof(*seq), fb_bytes);
	__sync_synchronize();
	if (xnu_pmem_on) {
		for (u64_t off = 0; off < fb_bytes; ) {
			unsigned long gfn = (unsigned long)((fb_off + off) >> 12);
			unsigned long pg_off = (unsigned long)((fb_off + off) & 4095ULL);
			unsigned long chunk = 4096UL - pg_off;
			void *kva = fki_pmem_kva(&xnu_pmem, gfn);

			if (chunk > fb_bytes - off)
				chunk = (unsigned long)(fb_bytes - off);
			if (kva)
				fki_file_pwrite(f, (unsigned char *)kva + pg_off, chunk, off);
			off += chunk;
		}
	} else {
		fki_file_pwrite(f, (unsigned char *)img.region.va + fb_off, (unsigned long)fb_bytes, 0);
	}
	__sync_synchronize();
	(*seq)++;
	fki_file_pwrite(f, seq, sizeof(*seq), fb_bytes);
}

static int fb_fn(void *arg)
{
	void *f = fki_file_open(fb_dump, 1, 0);
	u64_t seq = 0;
	(void)arg;
	if (!f) {
		logs("xnu: cannot open fb_dump (create the file first)");
		return 0;
	}
	fb_dump_write(f, &seq);
	while (!fki_thread_should_stop()) {
		fki_msleep(fb_dump_ms);
		if (fki_thread_should_stop())
			break;
		fb_dump_write(f, &seq);
	}
	fb_dump_write(f, &seq);
	fki_file_close(f);
	return 0;
}

static int run_m2_boot(void)
{
	u64_t image_off = 0;
	u64_t want = (u64_t)ram_mb << 20;
	int err;

	if (XNU_WINDOW_BASE != XNU_X86_VA_LO) {
		logkv("xnu: expected XNU_WINDOW_BASE == 0xffffff8000000000, got", XNU_WINDOW_BASE);
		return -22;
	}
	err = map_pml4_511_dram(want, &image_off);
	if (err)
		return err;

	/* Locate hosted entry & LINUX64 control globals inside the loaded XNU image. */
	u64_t s_entry = macho_sym(&img, "_linux64_i386_init");
	u64_t s_hook  = macho_sym(&img, "_linux64_hook");
	u64_t s_pbase = macho_sym(&img, "_linux64_phys_base");
	u64_t s_msize = macho_sym(&img, "_linux64_mem_size");
	u64_t s_tsc   = macho_sym(&img, "_linux64_tsc_hz");
	u64_t s_ncpus = macho_sym(&img, "_linux64_ncpus");

	if (!s_entry || !s_hook || !s_pbase || !s_msize || !s_tsc || !s_ncpus) {
		logs("xnu: missing _linux64_* hosted symbols (rebuild XNU with xnu-patches-x86_64)");
		logkv("xnu:   _linux64_i386_init", s_entry);
		logkv("xnu:   _linux64_hook", s_hook);
		logkv("xnu:   _linux64_phys_base", s_pbase);
		logkv("xnu:   _linux64_mem_size", s_msize);
		logkv("xnu:   _linux64_tsc_hz", s_tsc);
		logkv("xnu:   _linux64_ncpus", s_ncpus);
		return -2;
	}

	/* Place boot_args, EfiMemoryRange[], and flattened DeviceTree right after the kernel image. */
	u64_t cursor = (img.vmhigh - XNU_X86_VA_LO + 0xfffULL) & ~0xfffULL;
	u64_t ba_gpa = cursor;
	cursor += 0x1000ULL;
	u64_t mmap_gpa = cursor;
	cursor += 0x1000ULL;
	u64_t dt_gpa = cursor;
	u64_t dt_cap = 0x20000ULL;
	cursor += dt_cap;
	u64_t tc_gpa = cursor;
	if (tc_size)
		cursor = (cursor + (u64_t)tc_size + 8ULL + 0xfffULL) & ~0xfffULL;
	fb_off = 0;
	fb_bytes = 0;
	audio_off = 0;
	audio_bytes = 0;
	if (fb_width > 0 && fb_height > 0) {
		u64_t fbsz = (u64_t)(unsigned int)fb_width * (u64_t)(unsigned int)fb_height * 4ULL;
		if (fbsz <= (128ULL << 20)) {
			fb_off = cursor;
			fb_bytes = fbsz;
			cursor = (cursor + fbsz + 0xfffULL) & ~0xfffULL;
		}
	}
	/* Reserve 256 KiB physically contiguous shared audio ring buffer (exposed via /dev/xnu-audio). */
	audio_off = cursor;
	audio_bytes = 256ULL * 1024ULL;
	cursor = (cursor + audio_bytes + 0xfffULL) & ~0xfffULL;
	/* Reserve 1 MiB physically contiguous shared clipboard buffer (exposed via /dev/xnu-clip). */
	clip_off = cursor;
	clip_bytes = 1024ULL * 1024ULL;
	cursor = (cursor + clip_bytes + 0xfffULL) & ~0xfffULL;
	u64_t top_gpa = cursor;
	u64_t backed_limit = xnu_pmem_on ? ((u64_t)xnu_pmem.backed_pages << 12) : img.region.size;
	u64_t max_boot_win = (u64_t)(512U - (unsigned)((XNU_WINDOW_BASE >> 21) & 511U)) << 21;

	if (top_gpa + 0x2000000ULL > backed_limit || top_gpa > max_boot_win) {
		logs("xnu: initial guest DRAM too small for kernel + boot data");
		return -12;
	}
	boot_pinned_pages = (unsigned long)((top_gpa + 0xfffULL) >> 12);

	struct xnu_boot_args_x86 *ba = (struct xnu_boot_args_x86 *)(XNU_X86_VA_LO + ba_gpa);
	struct xnu_efi_mem_range *mm = (struct xnu_efi_mem_range *)(XNU_X86_VA_LO + mmap_gpa);
	void *dt = (void *)(XNU_X86_VA_LO + dt_gpa);
	unsigned long dt_len = 0;

	x_zero(ba, sizeof(*ba));
	x_zero(mm, 0x1000);
	x_zero(dt, dt_cap);
	if (tc_size) {
		u32_t *tc_hdr = (u32_t *)(XNU_X86_VA_LO + tc_gpa);
		tc_hdr[0] = 1;
		tc_hdr[1] = 8;
		x_memcpy((unsigned char *)tc_hdr + 8, tc_data, tc_size);
		logkv("xnu: static trustcache placed at GPA", tc_gpa);
	}

	x_zero((void *)(XNU_X86_VA_LO + audio_off), audio_bytes);
	x_zero((void *)(XNU_X86_VA_LO + clip_off), clip_bytes);
	err = build_x86_adt(dt, dt_cap, tc_gpa, audio_off, audio_bytes, clip_off, clip_bytes, &dt_len);
	if (err) {
		logs("xnu: build_x86_adt failed");
		return err;
	}

	/*
	 * Guest-relative EFI memory map (GPAs 0 .. region.size):
	 *   [0x00000000 .. 0x00100000): reserved (avoids low 1 MiB BIOS/ISA quirks)
	 *   [0x00100000 .. region.size): conventional memory (i386_vm_init splits at first_avail)
	 */
	mm[0].Type = XNU_EFI_RESERVED_MEM;
	mm[0].PhysicalStart = 0;
	mm[0].VirtualStart = 0;
	mm[0].NumberOfPages = 0x100ULL; /* 1 MiB */
	mm[0].Attribute = 0xfULL;

	mm[1].Type = XNU_EFI_CONVENTIONAL_MEM;
	mm[1].PhysicalStart = 0x100000ULL;
	mm[1].VirtualStart = 0;
	mm[1].NumberOfPages = (img.region.size - 0x100000ULL) >> 12;
	mm[1].Attribute = 0xfULL;

	ba->Revision = (img.filetype == MH_FILESET && img.kc_hdr_va) ? 1 : 0;
	ba->Version = 2;
	ba->efiMode = 64;
	ba->debugMode = 0;
	ba->flags = 0;
	if (img.filetype == MH_FILESET && img.kc_hdr_va) {
		ba->KC_hdrs_vaddr = img.kc_hdr_va - XNU_X86_VA_LO;
		logkv("xnu: MH_FILESET KC header GPA", ba->KC_hdrs_vaddr);
	}
	if (boot_args) {
		unsigned long bl = x_strlen(boot_args);
		if (bl >= sizeof(ba->CommandLine))
			bl = sizeof(ba->CommandLine) - 1;
		x_memcpy(ba->CommandLine, boot_args, bl);
		ba->CommandLine[bl] = 0;
	}
	ba->MemoryMap = (unsigned int)mmap_gpa;
	ba->MemoryMapSize = (unsigned int)(2 * sizeof(struct xnu_efi_mem_range));
	ba->MemoryMapDescriptorSize = (unsigned int)sizeof(struct xnu_efi_mem_range);
	ba->MemoryMapDescriptorVersion = 1;
	ba->deviceTreeP = (unsigned int)dt_gpa;
	ba->deviceTreeLength = (unsigned int)dt_len;
	ba->kaddr = (unsigned int)image_off;
	ba->ksize = (unsigned int)(top_gpa - image_off);
	ba->kslide = 0;
	ba->PhysicalMemorySize = img.region.size;
	ba->FSBFrequency = fki_counter_frequency();
	if (fb_bytes) {
		u32_t *pix = (u32_t *)(XNU_X86_VA_LO + fb_off);
		for (u64_t i = 0; i < fb_bytes / 4ULL; i++)
			pix[i] = 0xff1a1d24U;
		ba->Video.v_baseAddr = fb_off;
		ba->Video.v_display  = 0;
		ba->Video.v_rowBytes = (unsigned int)fb_width * 4U;
		ba->Video.v_width    = (unsigned int)fb_width;
		ba->Video.v_height   = (unsigned int)fb_height;
		ba->Video.v_depth    = 32;
		ba->VideoV1.v_baseAddr = (fb_off < 0x100000000ULL) ? (unsigned int)fb_off : 0U;
		ba->VideoV1.v_display  = 0;
		ba->VideoV1.v_rowBytes = (unsigned int)fb_width * 4U;
		ba->VideoV1.v_width    = (unsigned int)fb_width;
		ba->VideoV1.v_height   = (unsigned int)fb_height;
		ba->VideoV1.v_depth    = 32;
		logkv("xnu: framebuffer GPA", fb_off);
		logkv("xnu: framebuffer bytes", fb_bytes);
	}

	/* Wire hosted XNU control globals before entering linux64_i386_init. */
	*(volatile unsigned long *)s_hook  = (unsigned long)xnu_world_upcall;
	*(volatile unsigned long *)s_tsc   = (unsigned long)fki_counter_frequency();
	*(volatile unsigned int *)s_ncpus  = (unsigned int)ncpus_active;
	if (xnu_pmem_on) {
		u64_t s_g2h    = macho_sym(&img, "_linux64_g2h_pfn");
		u64_t s_g2h_pg = macho_sym(&img, "_linux64_g2h_pages");
		u64_t s_h2g    = macho_sym(&img, "_linux64_h2g_l1");
		u64_t s_mmin   = macho_sym(&img, "_linux64_mem_min_pages");
		u64_t s_mbinit = macho_sym(&img, "_linux64_mem_backed_init");

		if (!s_g2h || !s_g2h_pg || !s_h2g) {
			logs("xnu: XNU kernel lacks _linux64_g2h_pfn/_linux64_h2g_l1 for paged mode (rebuild kernel or boot with paged_mem=0 / memmap=)");
			return -22;
		}
		*(volatile unsigned long *)s_pbase = 0;
		*(volatile unsigned long *)s_msize = (unsigned long)img.region.size;
		*(void * volatile *)s_g2h = (void *)xnu_pmem.g2h_pfn;
		*(volatile unsigned long *)s_g2h_pg = (unsigned long)xnu_pmem.max_pages;
		*(void * volatile *)s_h2g = (void *)xnu_pmem.h2g_l1;
		if (s_mmin)
			*(volatile unsigned long *)s_mmin = (unsigned long)xnu_pmem.min_pages;
		if (s_mbinit)
			*(volatile unsigned long *)s_mbinit = (unsigned long)xnu_pmem.backed_pages;
	} else {
		*(volatile unsigned long *)s_pbase = (unsigned long)img.region.pa;
		*(volatile unsigned long *)s_msize = (unsigned long)img.region.size;
	}
	{
		u64_t s_hpbase = macho_sym(&img, "_linux64_host_physmap_base");
		if (s_hpbase) {
			if (xnu_pmem_on) {
				void *va0 = fki_pmem_kva(&xnu_pmem, 0);
				if (va0 && xnu_pmem.g2h_pfn && xnu_pmem.g2h_pfn[0]) {
					unsigned long pa0 = (unsigned long)xnu_pmem.g2h_pfn[0] << 12;
					if ((unsigned long)va0 > pa0)
						*(volatile unsigned long *)s_hpbase = (unsigned long)va0 - pa0;
				}
			} else if (pdpage.va && (unsigned long)pdpage.va > (unsigned long)pdpage.pa) {
				*(volatile unsigned long *)s_hpbase = (unsigned long)pdpage.va - (unsigned long)pdpage.pa;
			}
		}
	}

	u64_t s_cslots = macho_sym(&img, "_linux64_cpu_slots");
	if (s_cslots) {
		volatile unsigned int *cs = (volatile unsigned int *)s_cslots;
		for (int c = 0; c < ncpus_active && c < XNU_MAX_CPUS; c++)
			cs[c] = xnu_cpu_to_slot[c];
	}
	a_slave_init = macho_sym(&img, "_linux64_i386_slave_init");
	u64_t s_ipi = macho_sym(&img, "_linux64_ipi_pending");
	xnu_ipi_pending = s_ipi ? (volatile unsigned int *)s_ipi : 0;
	u64_t s_ev = macho_sym(&img, "_linux64_host_events");
	xnu_host_events = s_ev ? (volatile unsigned int *)s_ev : 0;

	diag_boot_args_va = (u64_t)ba;
	diag_version_va = macho_sym(&img, "_version");
	diag_macho_va = macho_sym(&img, "__mh_execute_header");
	u64_t s_kpf = macho_sym(&img, "_linux64_x86_kernel_pf");
	u64_t s_kgp = macho_sym(&img, "_linux64_x86_kernel_gp");
	if (s_kpf || s_kgp) {
		logkv("xnu: arming Ring 0 #PF/#GP trap hooks, pf", s_kpf);
		fki_x86_kern_trap_set((unsigned long)s_kpf, (unsigned long)s_kgp);
	}
	tables_installed = 0;
	stop_run = 0;
	stop_logged = 0;
	kcount = 0;
	cons_len = 0;
	x_zero(upcalls_slot, sizeof(upcalls_slot));
	x_zero(idle_slot, sizeof(idle_slot));
	x_zero(user_run_slot, sizeof(user_run_slot));
	for (int c = 1; c < XNU_MAX_CPUS; c++) {
		cpu_start_arg[c] = 0;
		cpu_running[c] = 0;
		cpu_threads[c] = 0;
	}
	if (ncpus_active > 1 && a_slave_init) {
		for (int c = 1; c < ncpus_active; c++) {
			char tname[16];
			tname[0] = 'x'; tname[1] = 'n'; tname[2] = 'u'; tname[3] = '-';
			if (c >= 10) {
				tname[4] = (char)('0' + c / 10);
				tname[5] = (char)('0' + c % 10);
				tname[6] = 0;
			} else {
				tname[4] = (char)('0' + c);
				tname[5] = 0;
			}
			cpu_threads[c] = fki_thread_start(cpu_fn, (void *)(unsigned long)c, c, tname);
			if (!cpu_threads[c]) {
				logkv("xnu: failed to start secondary thread for CPU", (u64_t)c);
				ncpus_active = c;
				*(volatile unsigned int *)s_ncpus = (unsigned int)ncpus_active;
				break;
			}
		}
		logkv("xnu: secondary CPU threads ready", (u64_t)(ncpus_active - 1));
	}

	if (audio_bytes && (xnu_pmem_on || img.region.va)) {
		if (xnu_shm_reg_guest(FKI_SHM_AUDIO, audio_off, audio_bytes, 0, 0) == 0)
			logkv("xnu: FKI_SHM_AUDIO registered, gpa", audio_off);
	}
	if (clip_bytes && (xnu_pmem_on || img.region.va)) {
		if (xnu_shm_reg_guest(FKI_SHM_CLIP, clip_off, clip_bytes, 0, 0) == 0)
			logkv("xnu: FKI_SHM_CLIP registered, gpa", clip_off);
	}
	if (fb_bytes && (xnu_pmem_on || img.region.va)) {
		unsigned int hz = (fb_hz >= 24 && fb_hz <= 240) ? (unsigned int)fb_hz : 60U;
		unsigned int sc = (fb_scale >= 0 && fb_scale <= 2) ? (unsigned int)fb_scale : 0U;
		fki_u64 meta0 = ((fki_u64)(unsigned int)fb_width << 32) | (fki_u64)(unsigned int)fb_height;
		fki_u64 meta1 = ((fki_u64)((unsigned int)fb_width * 4U) << 32) | ((fki_u64)sc << 16) | (fki_u64)hz;

		if (xnu_shm_reg_guest(FKI_SHM_FB, fb_off, fb_bytes, meta0, meta1) == 0)
			logkv("xnu: FKI_SHM_FB registered, gpa", fb_off);
	}
	if (fb_bytes && fb_dump && fb_dump[0] && fb_dump_ms > 0 && (xnu_pmem_on || img.region.va)) {
		int fcpu = (ncpus_active < fki_num_cpus()) ? ncpus_active : 0;
		fb_thread = fki_thread_start(fb_fn, 0, fcpu, "xnu-fb");
		if (fb_thread)
			logkv("xnu: fb_dump thread started on cpu", (u64_t)fcpu);
	}
	{
		int pcpu = (ncpus_active < fki_num_cpus()) ? ncpus_active : 0;
		x_zero(acct_ticks_slot, sizeof(acct_ticks_slot));
		x_zero(acct_calls_slot, sizeof(acct_calls_slot));
		x_zero(acct_bus_slot, sizeof(acct_bus_slot));
		perf_thread = fki_thread_start(perf_fn, 0, pcpu, "xnu-perf");
	}

	xnu_bus_reset();
	fki_console_reset();
	logkv("xnu: entering _linux64_i386_init at", s_entry);
	logkv("xnu:   boot_args VA", (u64_t)ba);
	logkv("xnu:   boot_args GPA", ba_gpa);
	logkv("xnu:   kaddr", ba->kaddr);
	logkv("xnu:   ksize", ba->ksize);
	logkv("xnu:   ADT len", dt_len);

	long aborted = xnu_world_call(s_entry, (unsigned long)ba_gpa);
	trigger_stop_all();
	if (perf_thread) {
		fki_thread_stop(perf_thread);
		perf_thread = 0;
	}
	if (fb_thread) {
		fki_thread_stop(fb_thread);
		fb_thread = 0;
	}
	fki_shm_unregister(FKI_SHM_FB);
	fki_shm_unregister(FKI_SHM_FB1);
	fki_shm_unregister(FKI_SHM_FB2);
	fki_shm_unregister(FKI_SHM_FB3);
	fki_shm_unregister(FKI_SHM_AUDIO);
	fki_shm_unregister(FKI_SHM_CLIP);
	fki_shm_unregister(FKI_SHM_CURSOR);
	xnu_bus_reset();
	fki_console_reset();
	if (nv_file && nv_dt_ptr) {
		fki_file_pwrite(nv_file, nv_dt_ptr, 0x10000, 0);
		nv_dt_ptr = 0;
	}
	for (int c = 1; c < XNU_MAX_CPUS; c++) {
		if (cpu_threads[c]) {
			fki_thread_wake(cpu_threads[c]);
			fki_thread_stop(cpu_threads[c]);
			cpu_threads[c] = 0;
		}
		worlds[c].xnu_cr3 = 0;
		worlds[c].xnu_gsbase = 0;
		worlds[c].xnu_fsbase = 0;
	}
	xnu_ipi_pending = 0;
	fki_x86_kern_trap_set(0, 0);
	flush_console_line();
	unsigned long tot_up = 0, tot_idle = 0, tot_user = 0;
	for (int c = 0; c < ncpus_active; c++) {
		unsigned s = xnu_cpu_to_slot[c];
		tot_up += upcalls_slot[s];
		tot_idle += idle_slot[s];
		tot_user += user_run_slot[s];
	}
	logkv("xnu: _linux64_i386_init returned, aborted", (u64_t)aborted);
	logkv("xnu:   upcalls", tot_up);
	logkv("xnu:   kprintf lines", kcount);
	logkv("xnu:   idle calls", tot_idle);
	logkv("xnu:   user runs", tot_user);
	if (ncpus_active > 1) {
		for (int c = 0; c < ncpus_active; c++) {
			unsigned s = xnu_cpu_to_slot[c];
			logkv("xnu:   cpu user runs", ((u64_t)(unsigned)c << 48) | (user_run_slot[s] & 0xffffffffffffULL));
		}
	}
	if (in_file)
		logkv("xnu:   input bytes", in_off);
	return 0;
}

static void xnu_cleanup(void)
{
	fki_x86_kern_trap_set(0, 0);
	flush_console_line();
	if (hd_file) {
		fki_file_close(hd_file);
		hd_file = 0;
		hd_size = 0;
	}
	if (dk_file) {
		fki_file_close(dk_file);
		dk_file = 0;
		dk_size = 0;
	}
	if (perf_thread) {
		fki_thread_stop(perf_thread);
		perf_thread = 0;
	}
	if (fb_thread) {
		fki_thread_stop(fb_thread);
		fb_thread = 0;
	}
	fki_shm_unregister(FKI_SHM_FB);
	fki_shm_unregister(FKI_SHM_FB1);
	fki_shm_unregister(FKI_SHM_FB2);
	fki_shm_unregister(FKI_SHM_FB3);
	fki_shm_unregister(FKI_SHM_AUDIO);
	fki_shm_unregister(FKI_SHM_CLIP);
	fki_shm_unregister(FKI_SHM_CURSOR);
	xnu_bus_reset();
	fki_console_reset();
	if (nv_file && nv_dt_ptr) {
		fki_file_pwrite(nv_file, nv_dt_ptr, 0x10000, 0);
		nv_dt_ptr = 0;
	}
	fb_off = 0;
	fb_bytes = 0;
	audio_off = 0;
	audio_bytes = 0;
	if (ci_file) {
		fki_file_close(ci_file);
		ci_file = 0;
		ci_off = 0;
	}
	for (unsigned int ch = 0; ch < FKI_CHANNELS; ch++) {
		if (xnu_chans & (1U << ch))
			fki_chan_close(ch);
	}
	xnu_chans = 0;
	if (console_open) {
		fki_chan_close(CONSOLE_CHAN);
		console_open = 0;
	}
	xnu_host_events = 0;
	if (in_file) {
		fki_file_close(in_file);
		in_file = 0;
		in_off = 0;
	}
	if (ks_file) {
		fki_file_close(ks_file);
		ks_file = 0;
		ks_size = 0;
	}
	if (nv_file) {
		fki_file_close(nv_file);
		nv_file = 0;
		nv_size = 0;
		nv_dt_ptr = 0;
	}
	clip_off = 0;
	clip_bytes = 0;
	xnu_W.xnu_cr3 = 0;
	xnu_W.xnu_gsbase = 0;
	xnu_W.xnu_fsbase = 0;
	tables_installed = 0;
	if (window_pdpt) {
		int last = -1;
		for (int i = 0; i < 512; i++) {
			if (window_owned[i]) {
				window_pdpt[i] = 0;
				window_owned[i] = 0;
				last = i;
			}
		}
		if (last >= 0)
			fki_window_set(&window_pdpt[last], 0);
		window_pdpt = 0;
		window_slot = 0;
	}
	boot_pinned_pages = 0;
	if (mode == 3 || mode == 4) {
		if (xnu_pmem_on) {
			fki_pmem_free(&xnu_pmem);
			xnu_pmem_on = 0;
			__atomic_store_n(&ram_backed_mb, 0, __ATOMIC_RELAXED);
		}
		if (img.region.va)
			fki_contig_free(&img.region);
		if (pdpage.va)
			fki_contig_free(&pdpage);
	} else if (img.region.va) {
		fki_region_free(&img.region);
	}
	img.region.va = 0;
	img.region.pa = 0;
	img.region.size = 0;
	img.region.handle = 0;
	pdpage.va = 0;
	pdpage.handle = 0;
	if (blob) {
		fki_blob_put(blob);
		blob = 0;
	}
	if (tc_blob) {
		fki_blob_put(tc_blob);
		tc_blob = 0;
		tc_data = 0;
		tc_size = 0;
	}
}

static int __init xnu_init(void)
{
	const void *data;
	unsigned long size;
	int err;

	if (fki_version() != FKI_VERSION)
		return -22;
	{
		unsigned int max_leaf = 0, ebx = 0, ecx = 0, edx = 0;

		__asm__ volatile ("cpuid" : "=a"(max_leaf), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0), "c"(0));
		if (max_leaf >= 7) {
			unsigned int eax7 = 7;

			__asm__ volatile ("cpuid" : "=a"(eax7), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(eax7), "c"(0));
			if (ecx & (1U << 22))
				has_rdpid = 1;
		}
	}
	err = setup_boot_world();
	if (err)
		return err;
	err = fki_random_wait();
	if (err)
		return err;
	if (fki_chan_open(CONSOLE_CHAN) == 0)
		console_open = 1;
	if (hostdisk) {
		hd_file = fki_file_open(hostdisk, hostdisk_rw, &hd_size);
		if (!hd_file) {
			logs("xnu: cannot open hostdisk");
			err = -2;
			goto fail;
		}
		logkv("xnu: hostdisk opened, size", hd_size);
	}
	if (disk) {
		dk_file = fki_file_open(disk, 1, &dk_size);
		if (!dk_file) {
			logs("xnu: cannot open disk");
			err = -2;
			goto fail;
		}
		logkv("xnu: disk opened, size", dk_size);
	}
	if (console_in) {
		fki_u64 ci_sz = 0;
		ci_file = fki_file_open(console_in, 0, &ci_sz);
		ci_off = 0;
		if (!ci_file) {
			logs("xnu: cannot open console_in");
			err = -2;
			goto fail;
		}
		logkv("xnu: console_in opened, size", ci_sz);
	}
	if (input_in) {
		fki_u64 in_sz = 0;
		in_file = fki_file_open(input_in, 0, &in_sz);
		in_off = in_sz;
		if (!in_file) {
			logs("xnu: cannot open input_in");
			err = -2;
			goto fail;
		}
		logkv("xnu: input_in opened, offset", in_off);
	}
	if (keystore) {
		ks_file = fki_file_open(keystore, 1, &ks_size);
		if (!ks_file) {
			logs("xnu: cannot open keystore");
			err = -2;
			goto fail;
		}
		logkv("xnu: keystore opened, size", ks_size);
	}
	if (nvram) {
		nv_file = fki_file_open(nvram, 1, &nv_size);
		if (!nv_file) {
			logs("xnu: cannot open nvram");
			err = -2;
			goto fail;
		}
		logkv("xnu: nvram opened, size", nv_size);
	}
	if (trustcache) {
		err = fki_blob_get(trustcache, &tc_data, &tc_size, &tc_blob);
		if (err) {
			logkv("xnu: cannot read trustcache, err", (u64_t)err);
			goto fail;
		}
		logkv("xnu: trustcache loaded, size", tc_size);
	}
	err = fki_blob_get(image, &data, &size, &blob);
	if (err) {
		logkv("xnu: cannot read image, err", (u64_t)err);
		goto fail;
	}
	err = macho_load(&img, data, size, (mode == 3 || mode == 4) ? ~0UL : 0);
	if (err) {
		logkv("xnu: macho_load failed, err", (u64_t)err);
		goto fail;
	}
	if (img.cputype != CPU_TYPE_X86_64) {
		logkv("xnu: expected x86_64 Mach-O (0x01000007), got cputype", img.cputype);
		err = -8;
		goto fail;
	}
	logkv("xnu: image vmlow", img.vmlow);
	logkv("xnu: image size", img.vmhigh - img.vmlow);
	if (mode != 3 && mode != 4) {
		logkv("xnu: region at", (u64_t)img.region.va);
		logkv("xnu: slide", img.slide);
	}

	if (mode == 1)
		err = run_m1();
	else if (mode == 3)
		err = run_m2b_window_test();
	else if (mode == 4)
		err = run_m2_boot();
	else {
		logs("xnu: x86_64 supports mode=1 (M1), mode=3 (PML4[511] smoke), mode=4 (M2 boot)");
		err = -22;
	}
	if (err)
		goto fail;
	return 0;

fail:
	xnu_cleanup();
	return err;
}

static void __exit xnu_exit(void)
{
	xnu_cleanup();
}

module_init(xnu_init);
module_exit(xnu_exit);
MODULE_LICENSE("Proprietary");
MODULE_DESCRIPTION("XNU personality for x86_64 (bring-up)");
