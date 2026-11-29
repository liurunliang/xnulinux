// SPDX-License-Identifier: APSL-2.0
/*
 * xnu.ko (x86_64): hosts an x86_64 XNU kernel image inside Linux (Ring 0).
 * Talks to Linux only through FKI (fki.h); <linux/module.h> provides the module ABI.
 *
 * mode=1 (M1): load, relocate/slide an x86_64 Mach-O XNU image, enter the XNU world
 *              through xnu_world_call(), invoke _strlen(_version) and _crc32(0, _version, len),
 *              and optionally verify an xnu_world_upcall() roundtrip.
 * mode=3 (M2b): map contiguous DRAM into Linux PML4[511] PDPT[0..443] (0xffffff8000000000+)
 *               at XNU's link address and prepare x86_64 boot_args (work in progress).
 */
#include <linux/module.h>
#include "../fki-ko/fki.h"
#include "xrt.h"
#include "macho.h"
#include "world_x86_64.h"
#include "../xnu-patches/include/linux64_abi.h"

static char *image = "xnu/kernel.macho";
module_param(image, charp, 0444);
static int mode = 1;
module_param(mode, int, 0444);
static int ram_mb = 256;
module_param(ram_mb, int, 0444);
static int cpus = 1;
module_param(cpus, int, 0444);

#define XNU_MAX_CPUS LINUX64_MAX_CPUS
struct xnu_world_x86 xnu_W;
static struct xnu_world_x86 worlds[XNU_MAX_CPUS];
struct xnu_world_x86 *xnu_worlds[LINUX64_CPU_SLOTS];

static struct xnu_image img;
static struct fki_region pdpage;
static unsigned long long *window_slot, *window_pdpt;
static unsigned char window_owned[512];
static void *blob;
static unsigned long upcall_count;

/* XNU x86_64 kernel window inside Linux PML4[511]: PDPT[0..443] (444 GiB, below EFI at 0xffffffef00000000). */
#define XNU_X86_VA_LO  0xffffff8000000000ULL
#define XNU_X86_VA_HI  0xffffffee00000000ULL
#define XNU_X86_PDPT_LAST 443

static void logs(const char *s) { fki_log(s, x_strlen(s)); }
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

static int setup_boot_world(void)
{
	int err = fki_bind_cpu(0);
	fki_u64 cpu_id = 0;

	if (err) {
		logkv("xnu: fki_bind_cpu(0) failed, err", (u64_t)err);
		return err;
	}
	err = fki_cpu_mpidr(0, &cpu_id);
	if (err || cpu_id >= LINUX64_CPU_SLOTS) {
		logkv("xnu: invalid boot CPU slot", cpu_id);
		return -22;
	}
	for (unsigned i = 0; i < LINUX64_CPU_SLOTS; i++)
		xnu_worlds[i] = 0;
	xnu_worlds[(unsigned)cpu_id] = &xnu_W;
	for (int c = 1; c < cpus && c < XNU_MAX_CPUS; c++) {
		fki_u64 cid = 0;
		if (!fki_cpu_mpidr(c, &cid) && cid < LINUX64_CPU_SLOTS && !xnu_worlds[(unsigned)cid])
			xnu_worlds[(unsigned)cid] = &worlds[c];
	}
	logkv("xnu: boot CPU slot (IA32_TSC_AUX)", cpu_id);
	logkv("xnu: host TSC frequency (Hz)", fki_counter_frequency());
	return 0;
}

/* Linux-world upcall handler called via xnu_world_upcall(). */
long xnu_hook(unsigned long call, unsigned long a1, unsigned long a2)
{
	upcall_count++;
	if (call == LINUX64_CALL_KPRINTF && a1) {
		logs((const char *)a1);
		return 0;
	}
	if (call == LINUX64_CALL_CONSOLE_WRITE && a1 && a2) {
		fki_log((const char *)a1, a2);
		return 0;
	}
	if (call == LINUX64_CALL_PANIC) {
		logs("xnu: XNU panic upcall");
		if (a1)
			logs((const char *)a1);
		return 1;
	}
	if (call == LINUX64_CALL_HALT) {
		logs("xnu: XNU halt upcall");
		return 1;
	}
	if (call == LINUX64_CALL_RANDOM && a1 && a2) {
		fki_random((void *)a1, a2);
		return 0;
	}
	logkv("xnu: unhandled x86_64 upcall", call);
	(void)a2;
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

	/* Invoke _strlen(_version) inside the XNU world switch. */
	long aborted = xnu_world_call(sl, v);
	if (aborted) {
		logs("xnu: _strlen aborted unexpectedly");
		return -5;
	}
	unsigned long len = (unsigned long)xnu_W.call_ret;

	/* Invoke _crc32(0, _version, len) inside the XNU world switch. */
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

	/* Optional M1 upcall roundtrip test symbol (present in synthetic M1 test images). */
	u64_t up = macho_sym(&img, "_xnu_m1_upcall_test");
	if (up) {
		upcall_count = 0;
		aborted = xnu_world_call(up, (unsigned long)xnu_world_upcall);
		logkv("xnu: upcall test aborted", (u64_t)aborted);
		logkv("xnu: upcall test count", upcall_count);
		logkv("xnu: upcall test return", xnu_W.call_ret);
	}
	return 0;
}

/* ---- M2b window validation (map into Linux PML4[511] PDPT[0..443] at exact link address) ---- */

#define XNU_WINDOW_BASE (img.vmlow & ~0x1fffffULL)

static int run_m2b_window_test(void)
{
	u64_t image_size = img.vmhigh - img.vmlow;

	if (img.vmlow < XNU_X86_VA_LO || img.vmhigh > XNU_X86_VA_HI) {
		logs("xnu: x86_64 link address outside Linux PML4[511] free window [0xffffff8000000000, 0xffffffee00000000)");
		return -22;
	}
	u64_t image_off = img.vmlow - XNU_WINDOW_BASE;
	u64_t want = image_off + image_size + 0x60000 + ((u64_t)ram_mb << 20);
	int err = fki_contig_alloc(want, &img.region);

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
		/* x86_64 2 MiB page: Present (0x1) | Read/Write (0x2) | PageSize (0x80) = 0x83, WB (PAT=0), Executable (NX=0) */
		pd[first + (o >> 21)] = (img.region.pa + o) | 0x83ULL;
	}

	unsigned long long *pdpt;
	fki_u64 pdpt_pa;

	err = fki_window_l1(XNU_WINDOW_BASE, &pdpt, &pdpt_pa);
	if (err) {
		logs("xnu: failed to locate Linux PML4[511] PDPT");
		return err;
	}
	unsigned idx = (unsigned)((XNU_WINDOW_BASE >> 30) & 511);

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
	/* PDPT entry pointing to our PD table: Present (0x1) | Read/Write (0x2) = 0x3 */
	fki_window_set(window_slot, pdpage.pa | 0x3ULL);
	logs("xnu: PML4[511] bootstrap window mapped at link address");

	err = macho_copy(&img, (char *)XNU_WINDOW_BASE + image_off);
	if (err) {
		logkv("xnu: macho_copy into PML4[511] window failed", (u64_t)err);
		return err;
	}
	img.slide = 0;
	return run_m1();
}

static void xnu_cleanup(void)
{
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
	if (mode == 3) {
		if (img.region.va)
			fki_contig_free(&img.region);
		if (pdpage.va)
			fki_contig_free(&pdpage);
	} else if (img.region.va) {
		fki_region_free(&img.region);
	}
	img.region.va = 0;
	img.region.handle = 0;
	pdpage.va = 0;
	pdpage.handle = 0;
	if (blob) {
		fki_blob_put(blob);
		blob = 0;
	}
}

static int __init xnu_init(void)
{
	const void *data;
	unsigned long size;
	int err;

	if (fki_version() != FKI_VERSION)
		return -22;
	err = setup_boot_world();
	if (err)
		return err;
	err = fki_random_wait();
	if (err)
		return err;
	err = fki_blob_get(image, &data, &size, &blob);
	if (err) {
		logkv("xnu: cannot read image, err", (u64_t)err);
		goto fail;
	}
	err = macho_load(&img, data, size, mode == 3 ? ~0UL : 0);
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
	if (mode != 3) {
		logkv("xnu: region at", (u64_t)img.region.va);
		logkv("xnu: slide", img.slide);
	}

	if (mode == 1)
		err = run_m1();
	else if (mode == 3)
		err = run_m2b_window_test();
	else {
		logs("xnu: x86_64 bring-up currently supports mode=1 (M1) and mode=3 (PML4[511] window test)");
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
