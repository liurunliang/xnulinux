// SPDX-License-Identifier: GPL-2.0-only
/*
 * Foreign kernel interface, version 1: native x86_64 (Ring 0) backend.
 */
#include "fki.h"
#include "fki_internal.h"
#include <linux/efi.h>
#include <linux/gfp.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/irqflags.h>
#include <linux/kprobes.h>
#include <linux/memory_hotplug.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/module.h>
#include <linux/preempt.h>
#include <linux/printk.h>
#include <linux/sched.h>
#include <linux/sched/task_stack.h>
#include <linux/smp.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <asm/cpufeature.h>
#include <asm/desc.h>
#include <asm/fpu/api.h>
#include <asm/fsgsbase.h>
#include <asm/msr.h>
#include <asm/nospec-branch.h>
#include <asm/page.h>
#include <asm/pgtable.h>
#include <asm/processor.h>
#include <asm/segment.h>
#include <asm/special_insns.h>
#include <asm/tlbflush.h>
#include <asm/tsc.h>

static int fki_has_carve_out(void);

unsigned long fki_caps(void)
{
	/* Native Ring 0 x86_64: no EL0 host mode, no PAC, no hardware execute-only PTEs. */
	return FKI_CAP_PMEM | (fki_has_carve_out() ? FKI_CAP_CARVE_OUT : 0UL);
}
EXPORT_SYMBOL(fki_caps);

int fki_cpu_id(void)
{
	return smp_processor_id();
}
EXPORT_SYMBOL(fki_cpu_id);

/*
 * Out-of-tree form: stock kernels do not export set_memory_x() / alloc_contig_pages() /
 * cma_alloc(). Resolve them once through kallsyms (via a kprobe), matching fki_arm64.c.
 */
typedef int (*set_memory_fn)(unsigned long addr, int numpages);
typedef struct page *(*alloc_contig_fn)(unsigned long nr_pages, gfp_t gfp, int nid, nodemask_t *nodemask);
typedef void (*free_contig_fn)(unsigned long pfn, unsigned long nr_pages);
static alloc_contig_fn p_alloc_contig;
static free_contig_fn p_free_contig;
struct cma;
static struct cma **p_cma_area;
static struct page *(*p_cma_alloc)(struct cma *, unsigned long, unsigned int, bool);
static bool (*p_cma_release)(struct cma *, const struct page *, unsigned long);
static set_memory_fn p_set_memory_x, p_set_memory_nx;
static unsigned long p_stext, p_end;
static int (*p_efi_mem_type)(unsigned long);

static int fki_resolve(void)
{
	static unsigned long (*lookup)(const char *);
	struct kprobe kp = { .symbol_name = "kallsyms_lookup_name" };

	if (p_set_memory_x)
		return 0;
	if (!lookup) {
		if (register_kprobe(&kp))
			return -ENOENT;
		lookup = (void *)kp.addr;
		unregister_kprobe(&kp);
	}
	p_set_memory_x = (set_memory_fn)lookup("set_memory_x");
	p_set_memory_nx = (set_memory_fn)lookup("set_memory_nx");
	p_alloc_contig = (alloc_contig_fn)lookup("alloc_contig_pages_noprof");
	if (!p_alloc_contig)
		p_alloc_contig = (alloc_contig_fn)lookup("alloc_contig_pages");
	p_free_contig = (free_contig_fn)lookup("free_contig_range");
	p_cma_area = (struct cma **)lookup("dma_contiguous_default_area");
	p_cma_alloc = (void *)lookup("cma_alloc");
	p_cma_release = (void *)lookup("cma_release");
	p_stext = lookup("_stext");
	p_end = lookup("_end");
	p_efi_mem_type = (void *)lookup("efi_mem_type");
	return p_set_memory_x && p_set_memory_nx ? 0 : -ENOENT;
}

int fki_region_alloc(unsigned long size, struct fki_region *r)
{
	unsigned long n = PAGE_ALIGN(size) >> PAGE_SHIFT;
	void *va;
	int err;

	err = fki_resolve();
	if (err)
		return err;
	va = vzalloc(n << PAGE_SHIFT);
	if (!va)
		return -ENOMEM;
	err = p_set_memory_x((unsigned long)va, (int)n);
	if (err) {
		vfree(va);
		return err;
	}
	r->va = va;
	r->pa = page_to_phys(vmalloc_to_page(va));
	r->size = n << PAGE_SHIFT;
	r->handle = NULL;
	return 0;
}
EXPORT_SYMBOL(fki_region_alloc);

void fki_region_free(struct fki_region *r)
{
	if (!r || !r->va)
		return;
	if (p_set_memory_nx)
		p_set_memory_nx((unsigned long)r->va, (int)(r->size >> PAGE_SHIFT));
	vfree(r->va);
}
EXPORT_SYMBOL(fki_region_free);

void fki_fpsimd_forget(void)
{
	/*
	 * Save any active Linux task FPU/SSE/AVX state back to memory and mark this CPU's
	 * FPU owner NULL so the foreign kernel can freely own the live FPU registers.
	 */
	if (irq_fpu_usable()) {
		kernel_fpu_begin();
		kernel_fpu_end();
	}
}

/* Forward declarations for Ring 3 user context caching. */
struct fki_x86_user_ctx;
static struct fki_x86_user_ctx *fki_user_ctx[NR_CPUS];
static int fki_x86_xsaveopt_active;
int fki_x86_sysret_active;
int fki_x86_ibt_active;
u64 fki_x86_linux_s_cet;
int fki_x86_pcid_active;
static inline void fki_x86_disarm_user_env(int cpu);

unsigned long fki_enter(const struct fki_pac_keys *foreign, struct fki_pac_keys *saved)
{
	unsigned long flags;
	int cpu;

	(void)foreign;
	(void)saved;
	fki_fpsimd_forget();
	preempt_disable();
	local_irq_save(flags);
	cpu = smp_processor_id();
	fki_x86_disarm_user_env(cpu);
#ifdef X86_FEATURE_IBT
	if (fki_x86_ibt_active)
		wrmsrl(MSR_IA32_S_CET, fki_x86_linux_s_cet & ~CET_ENDBR_EN);
#endif
	return flags;
}
EXPORT_SYMBOL(fki_enter);

void fki_leave(unsigned long cookie, const struct fki_pac_keys *saved)
{
	(void)saved;
	fki_x86_disarm_user_env(smp_processor_id());
#ifdef X86_FEATURE_IBT
	if (fki_x86_ibt_active)
		wrmsrl(MSR_IA32_S_CET, fki_x86_linux_s_cet);
#endif
	local_irq_restore(cookie);
	preempt_enable();
}
EXPORT_SYMBOL(fki_leave);

int fki_pac_swap(const struct fki_pac_keys *load, struct fki_pac_keys *save)
{
	(void)load;
	(void)save;
	return 0;
}
EXPORT_SYMBOL(fki_pac_swap);

fki_u64 fki_counter_frequency(void)
{
	return (fki_u64)tsc_khz * 1000ULL;
}
EXPORT_SYMBOL(fki_counter_frequency);

fki_u64 fki_counter(void)
{
	return rdtsc_ordered();
}
EXPORT_SYMBOL(fki_counter);

/* ---- foreign kernel faults ---- */

static unsigned long fki_fault_lo, fki_fault_hi;
static int (*fki_fault_handler)(unsigned long far, unsigned long esr, void *regs);

static int fki_fault_pre(struct kprobe *p, struct pt_regs *kregs)
{
	/* do_kern_addr_fault(struct pt_regs *regs, unsigned long hw_error_code, unsigned long address) */
	struct pt_regs *regs = (struct pt_regs *)kregs->di;
	unsigned long err_code = kregs->si;
	unsigned long far = kregs->dx;
	int (*h)(unsigned long, unsigned long, void *) = READ_ONCE(fki_fault_handler);

	if (!h || !regs || user_mode(regs))
		return 0;
	if ((far < fki_fault_lo || far >= fki_fault_hi) &&
	    (instruction_pointer(regs) < fki_fault_lo || instruction_pointer(regs) >= fki_fault_hi))
		return 0;
	if (h(far, err_code, regs))
		return 0;
	/* Skip do_kern_addr_fault by returning directly to its caller. */
	kregs->ip = *(unsigned long *)kregs->sp;
	kregs->sp += sizeof(unsigned long);
	return 1;
}
NOKPROBE_SYMBOL(fki_fault_pre);

unsigned long fki_regs_pc(void *regs) { return instruction_pointer((struct pt_regs *)regs); }
EXPORT_SYMBOL(fki_regs_pc);
unsigned long fki_regs_lr(void *regs) { return ((struct pt_regs *)regs)->bp; }
EXPORT_SYMBOL(fki_regs_lr);
unsigned long fki_regs_pstate(void *regs) { return ((struct pt_regs *)regs)->flags; }
EXPORT_SYMBOL(fki_regs_pstate);
void fki_regs_set_pc(void *regs, unsigned long pc) { instruction_pointer_set((struct pt_regs *)regs, pc); }
EXPORT_SYMBOL(fki_regs_set_pc);

static unsigned long *fki_x86_reg_ptr(struct pt_regs *r, unsigned int n)
{
	switch (n) {
	case 0: return &r->ax;
	case 1: return &r->bx;
	case 2: return &r->cx;
	case 3: return &r->dx;
	case 4: return &r->si;
	case 5: return &r->di;
	case 6: return &r->bp;
	case 7: return &r->sp;
	case 8: return &r->r8;
	case 9: return &r->r9;
	case 10: return &r->r10;
	case 11: return &r->r11;
	case 12: return &r->r12;
	case 13: return &r->r13;
	case 14: return &r->r14;
	case 15: return &r->r15;
	default: return NULL;
	}
}

void fki_regs_set_reg(void *regs, unsigned int n, unsigned long v)
{
	unsigned long *p = fki_x86_reg_ptr((struct pt_regs *)regs, n);

	if (p)
		*p = v;
}
EXPORT_SYMBOL(fki_regs_set_reg);

unsigned long fki_regs_reg(void *regs, unsigned int n)
{
	unsigned long *p = fki_x86_reg_ptr((struct pt_regs *)regs, n);

	return p ? *p : 0;
}
EXPORT_SYMBOL(fki_regs_reg);

static struct kprobe fki_fault_kp = { .symbol_name = "do_kern_addr_fault", .pre_handler = fki_fault_pre };
static int fki_fault_registered;

int fki_fault_register(unsigned long lo, unsigned long hi, int (*handler)(unsigned long far, unsigned long esr, void *regs))
{
	int err;

	if (fki_fault_registered)
		return -EBUSY;
	fki_fault_lo = lo;
	fki_fault_hi = hi;
	WRITE_ONCE(fki_fault_handler, handler);
	err = register_kprobe(&fki_fault_kp);
	if (err) {
		WRITE_ONCE(fki_fault_handler, NULL);
		return err;
	}
	fki_fault_registered = 1;
	return 0;
}
EXPORT_SYMBOL(fki_fault_register);

void fki_fault_unregister(void)
{
	if (!fki_fault_registered)
		return;
	unregister_kprobe(&fki_fault_kp);
	WRITE_ONCE(fki_fault_handler, NULL);
	fki_fault_registered = 0;
	memset(&fki_fault_kp, 0, sizeof(fki_fault_kp));
	fki_fault_kp.symbol_name = "do_kern_addr_fault";
	fki_fault_kp.pre_handler = fki_fault_pre;
}
EXPORT_SYMBOL(fki_fault_unregister);

fki_u64 fki_phys_peek(fki_u64 pa)
{
	if (!pfn_valid(PHYS_PFN(pa)))
		return ~0ULL;
	return READ_ONCE(*(u64 *)phys_to_virt(pa & ~7ULL));
}
EXPORT_SYMBOL(fki_phys_peek);

/* ---- contiguous memory and the PML4[511] PDPT foreign window ---- */

static unsigned long carve_base, carve_mb, reserve_mb;
module_param(carve_base, ulong, 0444);
module_param(carve_mb, ulong, 0444);
module_param(reserve_mb, ulong, 0444);
static struct page *resv_pg;
static unsigned long resv_cnt;
static bool resv_used, carve_used;

static void fki_reserve(void)
{
	unsigned long cnt = ALIGN(reserve_mb << 20, SZ_2M) >> PAGE_SHIFT;

	if (carve_mb)
		pr_info("fki: %lu MiB at %#lx for the foreign kernel's DRAM (outside the host's memory)\n",
			carve_mb, carve_base);
	if (!reserve_mb || fki_resolve() || !p_cma_area || !*p_cma_area || !p_cma_alloc)
		return;
	resv_pg = p_cma_alloc(*p_cma_area, cnt, get_order(SZ_2M), true);
	if (resv_pg)
		resv_cnt = cnt;
	pr_info("fki: %lu MiB for the foreign kernel's DRAM %s\n", reserve_mb, resv_pg ? "reserved" : "NOT reserved (CMA)");
}

static int fki_carve_check(unsigned long base, unsigned long len)
{
	unsigned long end = base + len;

	if (end < base) {
		pr_err("fki: carve-out [%#lx, %#lx) overflows physical address space\n", base, end);
		return -EINVAL;
	}
	if (p_efi_mem_type) {
		unsigned long a;

		for (a = base; a < end; a += SZ_2M) {
			int t = p_efi_mem_type(a);

			/*
			 * On x86_64 UEFI Linux, efi_free_boot_services() prunes efi.memmap to
			 * runtime/MMIO descriptors only, so efi_mem_type() returns -EINVAL (or
			 * -ENOTSUPP on BIOS) for conventional RAM. Reject any address covered
			 * by a live non-RAM EFI descriptor (runtime services, ACPI, MMIO, etc.).
			 */
			if (t >= 0 &&
			    t != EFI_LOADER_CODE && t != EFI_LOADER_DATA &&
			    t != EFI_BOOT_SERVICES_CODE && t != EFI_BOOT_SERVICES_DATA &&
			    t != EFI_CONVENTIONAL_MEMORY) {
				pr_err("fki: carve-out [%#lx, %#lx) overlaps non-RAM EFI descriptor (type %d at %#lx)\n",
				       base, end, t, a);
				return -EINVAL;
			}
		}
	}
	if (p_stext && p_end && p_stext >= __START_KERNEL_map) {
		unsigned long k_start = p_stext - __START_KERNEL_map + phys_base;
		unsigned long k_end = p_end - __START_KERNEL_map + phys_base;

		if (base < k_end && k_start < end) {
			pr_err("fki: carve-out [%#lx, %#lx) overlaps Linux kernel image [%#lx, %#lx)\n",
			       base, end, k_start, k_end);
			return -EBUSY;
		}
	}
	if (region_intersects(base, len, IORESOURCE_SYSTEM_RAM, IORES_DESC_NONE) != REGION_DISJOINT) {
		pr_err("fki: carve-out [%#lx, %#lx) overlaps IORESOURCE_SYSTEM_RAM (check memmap= and carve_base)\n",
		       base, end);
		return -EBUSY;
	}
	if (region_intersects(base, len, IORESOURCE_MEM, IORES_DESC_NONE) != REGION_DISJOINT) {
		/*
		 * On x86_64, booting with memmap=SIZE$BASE marks the carve-out as E820_TYPE_RESERVED
		 * (IORES_DESC_RESERVED) instead of omitting it from iomem_resource as mem= does.
		 * Permit an exact/fully-covered IORES_DESC_RESERVED range, while still refusing any
		 * mixed or non-reserved IORESOURCE_MEM (PCI BARs, ACPI tables, crashkernel, etc.).
		 */
		if (region_intersects(base, len, IORESOURCE_MEM, IORES_DESC_RESERVED) != REGION_INTERSECTS) {
			pr_err("fki: carve-out [%#lx, %#lx) overlaps busy/non-reserved IORESOURCE_MEM (check /proc/iomem)\n",
			       base, end);
			return -EBUSY;
		}
	}
	return 0;
}

static struct page *fki_alloc_contig_nodes(unsigned long cnt, gfp_t gfp)
{
	int cur = numa_node_id();
	int nid;
	struct page *pg;

	if (cur >= 0 && node_online(cur)) {
		pg = p_alloc_contig(cnt, gfp, cur, NULL);
		if (pg)
			return pg;
	}
	for_each_online_node(nid) {
		if (nid == cur)
			continue;
		pg = p_alloc_contig(cnt, gfp, nid, NULL);
		if (pg)
			return pg;
	}
	return NULL;
}

#ifndef MAX_ORDER_NR_PAGES
#define MAX_ORDER_NR_PAGES (1UL << (MAX_ORDER - 1))
#endif

static int fki_try_alloc_contig_range(unsigned long start_pfn, unsigned long end_pfn, gfp_t gfp)
{
#ifdef ACR_FLAGS_NONE
	return alloc_contig_range(start_pfn, end_pfn, ACR_FLAGS_NONE, gfp);
#else
	return alloc_contig_range(start_pfn, end_pfn, MIGRATE_MOVABLE, gfp);
#endif
}

static struct page *fki_alloc_contig_zone(struct zone *zone, int zidx, unsigned long cnt,
					  unsigned long step, gfp_t gfp)
{
	unsigned long alloc_cnt = ALIGN(cnt, step);
	unsigned long headroom = (zidx == ZONE_DMA32) ? (SZ_256M >> PAGE_SHIFT) : (SZ_128M >> PAGE_SHIFT);
	unsigned long z_end, start_pfn;

	if (!zone || !populated_zone(zone) || zone->spanned_pages < alloc_cnt)
		return NULL;
	if (zone_managed_pages(zone) < alloc_cnt + headroom)
		return NULL;

	start_pfn = max_t(unsigned long, ALIGN(zone->zone_start_pfn, step), step);
	z_end = zone_end_pfn(zone);
	while (start_pfn + alloc_cnt <= z_end) {
		unsigned long p, bad = 0;
		bool ok = true;

		cond_resched();
		for (p = start_pfn; p < start_pfn + alloc_cnt; p++) {
			struct page *pg = pfn_to_online_page(p);

			if (!pg || page_zone(pg) != zone || PageReserved(pg) || PageSlab(pg)) {
				ok = false;
				bad = p;
				break;
			}
			if (!PageBuddy(pg) && page_count(pg) != 0 && !PageLRU(pg)) {
				ok = false;
				bad = p;
				break;
			}
		}
		if (!ok) {
			unsigned long next = ALIGN(bad + 1, step);

			start_pfn = (next > start_pfn) ? next : (start_pfn + step);
			continue;
		}
		if (fki_try_alloc_contig_range(start_pfn, start_pfn + alloc_cnt, gfp) == 0) {
			if (alloc_cnt > cnt)
				free_contig_range(start_pfn + cnt, alloc_cnt - cnt);
			return pfn_to_page(start_pfn);
		}
		start_pfn += step;
	}
	return NULL;
}

static struct page *fki_alloc_contig_scan_node(int nid, unsigned long cnt,
					       unsigned long step, gfp_t gfp)
{
	struct pglist_data *pgdat;
	int zidx;

	if (nid < 0 || !node_online(nid))
		return NULL;
	pgdat = NODE_DATA(nid);
	if (!pgdat)
		return NULL;
	for (zidx = MAX_NR_ZONES - 1; zidx >= 0; zidx--) {
		struct page *pg;

#ifdef CONFIG_ZONE_DEVICE
		if (zidx == ZONE_DEVICE)
			continue;
#endif
#ifdef CONFIG_ZONE_DMA
		if (zidx == ZONE_DMA)
			continue;
#endif
		pg = fki_alloc_contig_zone(&pgdat->node_zones[zidx], zidx, cnt, step, gfp);
		if (pg)
			return pg;
	}
	return NULL;
}

static struct page *fki_alloc_contig_scan_nodes(unsigned long cnt, gfp_t gfp)
{
	const unsigned long step = max_t(unsigned long, MAX_ORDER_NR_PAGES, SZ_2M >> PAGE_SHIFT);
	int cur = numa_node_id();
	int nid;
	struct page *pg;

	pg = fki_alloc_contig_scan_node(cur, cnt, step, gfp);
	if (pg)
		return pg;
	for_each_online_node(nid) {
		if (nid == cur)
			continue;
		pg = fki_alloc_contig_scan_node(nid, cnt, step, gfp);
		if (pg)
			return pg;
	}
	return NULL;
}

static struct page *fki_alloc_contig_2m(unsigned long cnt)
{
	const unsigned long align_pages = SZ_2M >> PAGE_SHIFT;
	const gfp_t gfp = GFP_KERNEL | __GFP_RETRY_MAYFAIL | __GFP_NOWARN;
	struct page *pg;
	unsigned long pfn, aligned_pfn, head, tail;

	pg = fki_alloc_contig_nodes(cnt, gfp);
	if (pg && !(page_to_phys(pg) & (SZ_2M - 1)))
		return pg;
	if (pg)
		p_free_contig(page_to_pfn(pg), cnt);

	/* Defensive over-allocation path if pageblock alignment is < 2 MiB. */
	pg = fki_alloc_contig_nodes(cnt + align_pages, gfp);
	if (!pg)
		return fki_alloc_contig_scan_nodes(cnt, gfp);
	pfn = page_to_pfn(pg);
	aligned_pfn = ALIGN(pfn, align_pages);
	head = aligned_pfn - pfn;
	tail = align_pages - head;
	if (head)
		p_free_contig(pfn, head);
	if (tail)
		p_free_contig(aligned_pfn + cnt, tail);
	return pfn_to_page(aligned_pfn);
}

int fki_contig_alloc(unsigned long size, struct fki_region *r)
{
	unsigned long cnt;
	struct page *pg;
	int err = fki_resolve();

	if (err)
		return err;
	if (carve_mb && !carve_used && ALIGN(size, SZ_2M) <= carve_mb << 20 && !(carve_base & (SZ_2M - 1))) {
		unsigned long clen = ALIGN(size, SZ_2M);
		void *va;

		err = fki_carve_check(carve_base, clen);
		if (!err) {
			va = memremap(carve_base, clen, MEMREMAP_WB);
			if (va) {
				carve_used = true;
				r->va = va;
				r->size = clen;
				memset(r->va, 0, r->size);
				r->pa = carve_base;
				r->handle = (void *)4UL;
				fki_contig_note(r->va, r->size, 0);
				pr_info("fki: allocated %lu MiB contiguous DRAM via memmap carve-out at %#lx\n",
					clen >> 20, carve_base);
				return 0;
			}
			pr_warn("fki: carve-out at %#lx not mappable, falling back to dynamic allocation\n",
				carve_base);
		} else {
			pr_warn("fki: carve-out at %#lx unavailable (%d), falling back to dynamic allocation\n",
				carve_base, err);
		}
	}
	if (resv_pg && !resv_used && ALIGN(size, SZ_2M) >> PAGE_SHIFT <= resv_cnt) {
		resv_used = true;
		r->va = page_address(resv_pg);
		r->size = ALIGN(size, SZ_2M);
		memset(r->va, 0, r->size);
		r->pa = page_to_phys(resv_pg);
		r->handle = (void *)((unsigned long)resv_pg | 2);
		fki_contig_note(r->va, r->size, virt_addr_valid(r->va));
		pr_info("fki: allocated %lu MiB contiguous DRAM via reserved CMA at %#llx\n",
			(unsigned long)(r->size >> 20), (unsigned long long)r->pa);
		return 0;
	}
	if (size >= (64UL << 20) && p_cma_area && *p_cma_area && p_cma_alloc && p_cma_release) {
		cnt = ALIGN(size, SZ_2M) >> PAGE_SHIFT;

		pg = p_cma_alloc(*p_cma_area, cnt, get_order(SZ_2M), true);
		if (pg) {
			r->va = page_address(pg);
			memset(r->va, 0, cnt << PAGE_SHIFT);
			r->pa = page_to_phys(pg);
			r->size = cnt << PAGE_SHIFT;
			r->handle = (void *)((unsigned long)pg | 1);
			fki_contig_note(r->va, r->size, virt_addr_valid(r->va));
			pr_info("fki: allocated %lu MiB contiguous DRAM via CMA at %#llx\n",
				(unsigned long)(r->size >> 20), (unsigned long long)r->pa);
			return 0;
		}
	}
	if (!p_alloc_contig)
		return -ENOENT;
	if (size >= SZ_2M) {
		cnt = ALIGN(size, SZ_2M) >> PAGE_SHIFT;
		pg = fki_alloc_contig_2m(cnt);
		if (!pg) {
			pr_err("fki: dynamic alloc_contig_pages(%lu MiB) failed (try freeing page cache, smaller ram_mb=, or memmap=)\n",
			       cnt >> (20 - PAGE_SHIFT));
			return -ENOMEM;
		}
		r->va = page_address(pg);
		memset(r->va, 0, cnt << PAGE_SHIFT);
		r->pa = page_to_phys(pg);
		r->size = cnt << PAGE_SHIFT;
		r->handle = pg;
		fki_contig_note(r->va, r->size, virt_addr_valid(r->va));
		pr_info("fki: allocated %lu MiB contiguous DRAM dynamically (alloc_contig_pages) at %#llx\n",
			(unsigned long)(r->size >> 20), (unsigned long long)r->pa);
		return 0;
	}
	cnt = PAGE_ALIGN(size) >> PAGE_SHIFT;
	pg = p_alloc_contig(cnt, GFP_KERNEL | __GFP_NOWARN, numa_node_id(), NULL);
	if (!pg)
		return -ENOMEM;
	r->va = page_address(pg);
	memset(r->va, 0, cnt << PAGE_SHIFT);
	r->pa = page_to_phys(pg);
	r->size = cnt << PAGE_SHIFT;
	r->handle = pg;
	if (r->size >= SZ_2M)
		fki_contig_note(r->va, r->size, virt_addr_valid(r->va));
	return 0;
}
EXPORT_SYMBOL(fki_contig_alloc);

void fki_contig_free(struct fki_region *r)
{
	if (!r || !r->va)
		return;
	fki_contig_note(NULL, 0, 0);
	if ((unsigned long)r->handle == 4) {
		memunmap(r->va);
		carve_used = false;
		return;
	}
	if ((unsigned long)r->handle & 2) {
		resv_used = false;
		return;
	}
	if ((unsigned long)r->handle & 1) {
		p_cma_release(*p_cma_area, (struct page *)((unsigned long)r->handle & ~1UL), r->size >> PAGE_SHIFT);
		return;
	}
	if (p_free_contig)
		p_free_contig(page_to_pfn((struct page *)r->handle), r->size >> PAGE_SHIFT);
}
EXPORT_SYMBOL(fki_contig_free);

/*
 * Top foreign window on 4-level x86_64: the PDPT (L3 / 1 GiB entries) pointed to by PML4[(va >> 39) & 511].
 * For va in [0xffffff8000000000, 0xffffffeeffffffff], that is PML4[511] slots PDPT[0..443], which Linux leaves empty.
 */
int fki_window_l1(unsigned long va, unsigned long long **l1_va, fki_u64 *l1_pa)
{
	u64 cr3_pa = __read_cr3() & PHYSICAL_PAGE_MASK;
	u64 *pml4 = phys_to_virt(cr3_pa);
	u64 e = READ_ONCE(pml4[(va >> 39) & 511]);

	if (!(e & _PAGE_PRESENT) || (e & _PAGE_PSE))
		return -ENOENT;
	*l1_pa = e & PHYSICAL_PAGE_MASK;
	*l1_va = phys_to_virt(*l1_pa);
	return 0;
}
EXPORT_SYMBOL(fki_window_l1);

static void fki_tlb_flush_cpu(void *unused)
{
	(void)unused;
	__flush_tlb_all();
}

void fki_window_set(unsigned long long *slot, fki_u64 desc)
{
	WRITE_ONCE(*slot, desc);
	wmb();
	__flush_tlb_all();
	if (!irqs_disabled() && num_online_cpus() > 1)
		smp_call_function(fki_tlb_flush_cpu, NULL, 1);
}
EXPORT_SYMBOL(fki_window_set);

/* ---- Linux-compliant alternate stack & RFLAGS preservation ---- */

static void *fki_alt_stack[NR_CPUS];
#define FKI_ALT_STACK_ORDER get_order(2 * THREAD_SIZE)

asmlinkage __visible noinline void fki_stack_call(void (*fn)(void *), void *arg);
asmlinkage __visible noinline void fki_stack_call(void (*fn)(void *), void *arg)
{
	fn(arg);
}

/* Defined in fki_x86_64_asm.S */
void fki_run_on_stack(void (*fn)(void *), void *arg, void *top);

void fki_arch_linux_runs(void (*fn)(void *), void *arg)
{
	unsigned long flags;
	unsigned long sp;
	int cpu = smp_processor_id();

	local_save_flags(flags);
	fki_x86_disarm_user_env(cpu);
#ifdef X86_FEATURE_IBT
	if (fki_x86_ibt_active)
		wrmsrl(MSR_IA32_S_CET, fki_x86_linux_s_cet);
#endif
	asm volatile("movq %%rsp, %0" : "=r"(sp));
	if (object_is_on_stack((void *)sp))
		fn(arg);
	else
		fki_run_on_stack(fn, arg, (char *)fki_alt_stack[cpu] + (2 * THREAD_SIZE));
	local_irq_restore(flags);
#ifdef X86_FEATURE_IBT
	if (fki_x86_ibt_active && irqs_disabled_flags(flags))
		wrmsrl(MSR_IA32_S_CET, fki_x86_linux_s_cet & ~CET_ENDBR_EN);
#endif
}

void fki_wake_host(void (*fn)(void *), void *arg)
{
	unsigned long flags;
	unsigned long sp;
	int cpu = smp_processor_id();

	local_save_flags(flags);
#ifdef X86_FEATURE_IBT
	if (fki_x86_ibt_active)
		wrmsrl(MSR_IA32_S_CET, fki_x86_linux_s_cet);
#endif
	asm volatile("movq %%rsp, %0" : "=r"(sp));
	if (object_is_on_stack((void *)sp))
		fn(arg);
	else
		fki_run_on_stack(fn, arg, (char *)fki_alt_stack[cpu] + (2 * THREAD_SIZE));
	local_irq_restore(flags);
#ifdef X86_FEATURE_IBT
	if (fki_x86_ibt_active && irqs_disabled_flags(flags))
		wrmsrl(MSR_IA32_S_CET, fki_x86_linux_s_cet & ~CET_ENDBR_EN);
#endif
}

int fki_cpu_mpidr(int cpu, fki_u64 *mpidr)
{
	int lcpu = fki_cpu_map(cpu);

	if (lcpu < 0 || lcpu >= nr_cpu_ids || !cpu_online(lcpu))
		return -EINVAL;
	/* On x86_64, return the Linux logical CPU id (matching IA32_TSC_AUX & 0xfff from rdtscp). */
	*mpidr = (fki_u64)lcpu;
	return 0;
}
EXPORT_SYMBOL(fki_cpu_mpidr);

/* ---- FKI v1 EL0-host primitives (unsupported on native Ring 0 x86_64) ---- */

int fki_kmem_alloc(unsigned long size, unsigned long high_va, fki_u64 pa_base, struct fki_region *r) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_kmem_alloc);
int fki_kmem_alias(struct fki_region *r, unsigned long va, unsigned long size) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_kmem_alias);
void fki_kmem_free(struct fki_region *r) {}
EXPORT_SYMBOL(fki_kmem_free);
int fki_high_map(unsigned long va, fki_u64 xpa, unsigned long size, int prot) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_high_map);
void fki_high_unmap(unsigned long va, unsigned long size) {}
EXPORT_SYMBOL(fki_high_unmap);
void fki_high_flush(void) {}
EXPORT_SYMBOL(fki_high_flush);
int fki_high_txn_begin(unsigned long va, unsigned long size, void **handle_out)
{
	if (handle_out)
		*handle_out = NULL;
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL(fki_high_txn_begin);
void fki_high_txn_restore(void *txn) {}
EXPORT_SYMBOL(fki_high_txn_restore);
void fki_high_txn_end(void *txn) {}
EXPORT_SYMBOL(fki_high_txn_end);

int fki_high_read_u64x2(unsigned long va, fki_u64 *out0, fki_u64 *out1)
{
	fki_u64 pair[2];

	if (!out0 || !out1 || (va & 7UL) || va < 0xffffff8000000000UL || va > 0xffffffef00000000UL - sizeof(pair))
		return -EFAULT;
	if (copy_from_kernel_nofault(pair, (const void *)va, sizeof(pair)) != 0)
		return -EFAULT;
	*out0 = pair[0];
	*out1 = pair[1];
	return 0;
}
EXPORT_SYMBOL(fki_high_read_u64x2);

void fki_icache_flush(unsigned long va, unsigned long size)
{
	(void)va;
	(void)size;
	/* x86_64 has coherent I/D caches; serialize the pipeline. */
	sync_core();
}
EXPORT_SYMBOL(fki_icache_flush);

void *fki_as_create(void) { return NULL; }
EXPORT_SYMBOL(fki_as_create);
void fki_as_destroy(void *as) {}
EXPORT_SYMBOL(fki_as_destroy);
int fki_as_map(void *as, unsigned long va, fki_u64 xpa, unsigned long size, int prot) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_as_map);
void fki_as_unmap(void *as, unsigned long va, unsigned long size) {}
EXPORT_SYMBOL(fki_as_unmap);
void fki_as_flush(void *as) {}
EXPORT_SYMBOL(fki_as_flush);

void *fki_utcb_create(void *as) { return NULL; }
EXPORT_SYMBOL(fki_utcb_create);
void fki_utcb_destroy(void *utcb) {}
EXPORT_SYMBOL(fki_utcb_destroy);
int fki_utcb_set_as(void *utcb, void *as) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_utcb_set_as);
int fki_utcb_set_pac(void *utcb, const struct fki_pac_keys *keys) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_utcb_set_pac);
int fki_utcb_run(void *utcb, struct fki_utcb_regs *regs, struct fki_utcb_stop *stop) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_utcb_run);
int fki_utcb_resume(void *utcb, struct fki_utcb_regs *regs, struct fki_utcb_stop *stop) { return -ENOSYS; }
EXPORT_SYMBOL(fki_utcb_resume);
int fki_utcb_sync_regs(void *utcb, struct fki_utcb_regs *regs) { return -ENOSYS; }
EXPORT_SYMBOL(fki_utcb_sync_regs);
int fki_utcb_fpu_read(void *utcb, void *buf, unsigned long len) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_utcb_fpu_read);
int fki_utcb_fpu_write(void *utcb, const void *buf, unsigned long len) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_utcb_fpu_write);

/* ---- Native Ring 0 -> Ring 3 user execution (x86_64) ---- */

struct fki_x86_user_ctx {
	u8 trap_stack[0xe00];		/* 3.5 KiB Ring 0 trap landing stack (grows down from &self) */
	u64 self;			/* 0xe00: pointer to this struct; TSS.sp0 points here */
	u64 host_rsp;			/* 0xe08 */
	u64 regs_ptr;			/* 0xe10 */
	u64 stop_ptr;			/* 0xe18 */
	u64 linux_cr3;			/* 0xe20 */
	u64 linux_gsbase;		/* 0xe28 */
	u64 linux_fsbase;		/* 0xe30 */
	u64 linux_kgsbase;		/* 0xe38 */
	u64 linux_lstar;		/* 0xe40 */
	u64 linux_sp0;			/* 0xe48 */
	u64 linux_idt_table;		/* 0xe50 */
	u64 sp0_ptr;			/* 0xe58 */
	u64 tmp_user_rsp;		/* 0xe60 */
	u64 tmp_rax;			/* 0xe68 */
	u64 tmp_rdi;			/* 0xe70 */
	u64 tmp_rcx;			/* 0xe78 */
	u64 tmp_rdx;			/* 0xe80 */
	struct desc_ptr linux_idtr;	/* 0xe88 (10 bytes + 6 pad) */
	u8 _pad_linux_idtr[6];
	struct desc_ptr user_idtr;	/* 0xe98 (10 bytes + 6 pad) */
	u8 _pad_user_idtr[6];
	u64 user_cs;			/* 0xea8 */
	u64 user_ds;			/* 0xeb0 */
	u64 kern_cs;			/* 0xeb8 */
	u64 kern_ds;			/* 0xec0 */
	u64 user_env_armed;		/* 0xec8 */
	u64 xsaveopt_en;		/* 0xed0 */
};

extern int fki_x86_user_enter(struct fki_x86_user_ctx *ctx);
extern u8 fki_x86_idt_stubs[];

static gate_desc fki_x86_user_idt[257] __page_aligned_bss;
static struct desc_ptr fki_x86_user_idtr;

static inline void fki_x86_disarm_user_env(int cpu)
{
	struct fki_x86_user_ctx *ctx = (cpu >= 0 && cpu < NR_CPUS) ? fki_user_ctx[cpu] : NULL;

	if (ctx && ctx->user_env_armed) {
		*(u64 *)ctx->sp0_ptr = ctx->linux_sp0;
		wrmsrl(MSR_LSTAR, ctx->linux_lstar);
		wrmsrl(MSR_KERNEL_GS_BASE, ctx->linux_kgsbase);
		ctx->user_env_armed = 0;
	}
}

static void fki_x86_init_user_idt(void)
{
	int vec;

	for (vec = 0; vec < 256; vec++) {
		unsigned long addr = (unsigned long)(fki_x86_idt_stubs + vec * 16);
		gate_desc g = {
			.offset_low    = (u16)(addr & 0xffffUL),
			.segment       = __KERNEL_CS,
			.bits = {
				.ist  = 0,
				.zero = 0,
				.type = GATE_INTERRUPT,
				.dpl  = (vec == 3 || vec == 4) ? 3 : 0,
				.p    = 1,
			},
			.offset_middle = (u16)((addr >> 16) & 0xffffUL),
			.offset_high   = (u32)(addr >> 32),
			.reserved      = 0,
		};
		fki_x86_user_idt[vec] = g;
	}
	/*
	 * Encode XNU CPU 0 in IDTR.limit & 0xfff (= 0x1000 + cpu_number) so
	 * macOS userland _os_cpu_number() (sidt) reads CPU 0 on non-UMIP CPUs too.
	 */
	fki_x86_user_idtr.size = 0x1000;
	fki_x86_user_idtr.address = (unsigned long)fki_x86_user_idt;
}

int fki_x86_run_user(struct fki_x86_user_regs *regs, struct fki_x86_user_stop *stop)
{
	struct fki_x86_user_ctx *ctx;
	u64 user_rflags;
	int cpu;

	BUILD_BUG_ON(offsetof(struct fki_x86_user_ctx, self) != 0xe00);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_ctx, host_rsp) != 0xe08);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_ctx, regs_ptr) != 0xe10);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_ctx, stop_ptr) != 0xe18);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_ctx, linux_cr3) != 0xe20);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_ctx, linux_gsbase) != 0xe28);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_ctx, linux_fsbase) != 0xe30);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_ctx, linux_kgsbase) != 0xe38);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_ctx, linux_lstar) != 0xe40);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_ctx, linux_sp0) != 0xe48);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_ctx, linux_idt_table) != 0xe50);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_ctx, sp0_ptr) != 0xe58);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_ctx, tmp_user_rsp) != 0xe60);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_ctx, linux_idtr) != 0xe88);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_ctx, user_idtr) != 0xe98);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_ctx, user_cs) != 0xea8);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_ctx, user_ds) != 0xeb0);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_ctx, kern_cs) != 0xeb8);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_ctx, kern_ds) != 0xec0);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_ctx, user_env_armed) != 0xec8);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_ctx, xsaveopt_en) != 0xed0);
	BUILD_BUG_ON(sizeof(struct fki_x86_user_ctx) > PAGE_SIZE);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_regs, rip) != 0x80);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_regs, rflags) != 0x88);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_regs, fsbase) != 0x90);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_regs, gsbase) != 0x98);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_regs, cr3) != 0xa0);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_regs, fx_ptr) != 0xa8);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_regs, xsave_mask) != 0xb0);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_stop, kind) != 0x00);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_stop, vector) != 0x04);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_stop, err_code) != 0x08);
	BUILD_BUG_ON(offsetof(struct fki_x86_user_stop, cr2) != 0x10);

	if (!regs || !stop || !regs->cr3)
		return -EINVAL;
	if (!irqs_disabled())
		return -EINVAL;

	/* Guard iretq against non-canonical or kernel-half user RIP/RSP/TLS bases. */
	if (regs->rip >= 0x0000800000000000ULL || regs->rsp >= 0x0000800000000000ULL) {
		stop->kind = FKI_STOP_EXCEPTION;
		stop->vector = 13; /* #GP */
		stop->err_code = 0;
		stop->cr2 = 0;
		return 0;
	}
	if (regs->fsbase >= 0x0000800000000000ULL)
		regs->fsbase = 0;
	if (regs->gsbase >= 0x0000800000000000ULL)
		regs->gsbase = 0;
	if (regs->fx_ptr) {
		if (regs->xsave_mask) {
			if (!boot_cpu_has(X86_FEATURE_OSXSAVE) || (regs->fx_ptr & 63ULL))
				return -EINVAL;
		} else if (regs->fx_ptr & 15ULL) {
			return -EINVAL;
		}
	}

	cpu = smp_processor_id();
	ctx = fki_user_ctx[cpu];
	if (!ctx)
		return -ENOMEM;

	/* Sanitize user RFLAGS: preserve safe user flags, force IF=1 & bit1=1, clear IOPL/NT/VM/VIF/VIP. */
	user_rflags = (regs->rflags & 0x00250dd5ULL) | 0x202ULL;
	regs->rflags = user_rflags;

	ctx->regs_ptr = (u64)regs;
	ctx->stop_ptr = (u64)stop;
	ctx->linux_cr3 = __read_cr3();
	if (fki_x86_pcid_active) {
		u64 lpcid = ctx->linux_cr3 & 0xfffULL;

		/* Linux kernel dynamic ASIDs (1..6) are disjoint from XNU PCIDs (0, 16..2047). */
		if (lpcid >= 1ULL && lpcid < 16ULL)
			ctx->linux_cr3 |= X86_CR3_PCID_NOFLUSH;
	} else {
		/* Host CR4.PCIDE is off: strip PCID/NOFLUSH bits before hardware mov CR3. */
		regs->cr3 &= PHYSICAL_PAGE_MASK;
	}
	ctx->linux_gsbase = rdgsbase();
	ctx->linux_fsbase = rdfsbase();
	if (!ctx->user_env_armed) {
		rdmsrl(MSR_KERNEL_GS_BASE, ctx->linux_kgsbase);
		rdmsrl(MSR_LSTAR, ctx->linux_lstar);
		ctx->linux_sp0 = *(u64 *)ctx->sp0_ptr;
		store_idt(&ctx->linux_idtr);
		ctx->linux_idt_table = ctx->linux_idtr.address;
		/* Encode XNU logical CPU number in IDTR.limit & 0xfff for _os_cpu_number() (sidt). */
		ctx->user_idtr.size = (u16)(0x1000 + (fki_lcpu_to_xnu_cpu(cpu) & 0xfff));
	}

	return fki_x86_user_enter(ctx);
}
EXPORT_SYMBOL(fki_x86_run_user);

/* ---- Native Ring 0 XNU kernel #PF / #GP trap IDT ---- */

extern void fki_x86_kern_pf_entry(void);
extern void fki_x86_kern_gp_entry(void);
extern void fki_x86_kern_nmi_entry(void);
extern char fki_x86_kern_other_stubs[];

static gate_desc fki_x86_kern_idt[256] __page_aligned_bss;
struct desc_ptr fki_x86_kern_idtr;
struct desc_ptr fki_x86_linux_idtr;
int fki_x86_kern_idt_armed;
unsigned long fki_x86_kern_pf_cb;
unsigned long fki_x86_kern_gp_cb;

EXPORT_SYMBOL(fki_x86_kern_idt_load);
EXPORT_SYMBOL(fki_x86_linux_idt_load);

static void fki_x86_set_gate(gate_desc *idt, int vec, unsigned long addr)
{
	gate_desc g = {
		.offset_low    = (u16)(addr & 0xffffUL),
		.segment       = __KERNEL_CS,
		.bits = {
			.ist  = 0,
			.zero = 0,
			.type = GATE_INTERRUPT,
			.dpl  = 0,
			.p    = 1,
		},
		.offset_middle = (u16)((addr >> 16) & 0xffffUL),
		.offset_high   = (u32)(addr >> 32),
		.reserved      = 0,
	};
	idt[vec] = g;
}

void fki_x86_kern_trap_set(unsigned long pf_fn, unsigned long gp_fn)
{
	if (!pf_fn && !gp_fn) {
		WRITE_ONCE(fki_x86_kern_idt_armed, 0);
		WRITE_ONCE(fki_x86_kern_pf_cb, 0);
		WRITE_ONCE(fki_x86_kern_gp_cb, 0);
		return;
	}
	store_idt(&fki_x86_linux_idtr);
	memcpy(fki_x86_kern_idt, (const void *)fki_x86_linux_idtr.address,
	       min_t(size_t, sizeof(fki_x86_kern_idt), fki_x86_linux_idtr.size + 1));
	if (gp_fn) {
		int vec;

		for (vec = 0; vec < 256; vec++) {
			unsigned long stub = (unsigned long)fki_x86_kern_other_stubs + (unsigned long)vec * 16UL;

			fki_x86_set_gate(fki_x86_kern_idt, vec, stub);
		}
		fki_x86_set_gate(fki_x86_kern_idt, 13, (unsigned long)fki_x86_kern_gp_entry);
	}
	fki_x86_set_gate(fki_x86_kern_idt, 2, (unsigned long)fki_x86_kern_nmi_entry);
	if (pf_fn)
		fki_x86_set_gate(fki_x86_kern_idt, 14, (unsigned long)fki_x86_kern_pf_entry);
	fki_x86_kern_idtr.size = sizeof(fki_x86_kern_idt) - 1;
	fki_x86_kern_idtr.address = (unsigned long)fki_x86_kern_idt;
	WRITE_ONCE(fki_x86_kern_pf_cb, pf_fn);
	WRITE_ONCE(fki_x86_kern_gp_cb, gp_fn);
	wmb();
	WRITE_ONCE(fki_x86_kern_idt_armed, 1);
}
EXPORT_SYMBOL(fki_x86_kern_trap_set);

/* ---- Paged discontiguous guest RAM (fki_pmem) + shrinker ---- */

#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/sched/mm.h>
#include <linux/shrinker.h>
#include <linux/version.h>
#include <linux/vmalloc.h>

struct fki_pmem_priv {
	struct mutex lock;
	atomic64_t shrink_pending;
	atomic64_t auto_shrink_pending;
	unsigned long h2g_l2_pages;
	struct page *boot_pd;
	struct page *boot_pts[512];
};

static inline unsigned long fki_pmem_low_thresh(const struct fki_pmem *pm)
{
	return (unsigned long)(pm->host_reserve_pages + (pm->host_reserve_pages >> 2));
}

static inline void fki_pmem_sub_pending(atomic64_t *v, u64 freed)
{
	s64 cur = atomic64_read(v);

	while (cur > 0) {
		s64 next = (cur > (s64)freed) ? (cur - (s64)freed) : 0;

		if (atomic64_try_cmpxchg(v, &cur, next))
			break;
	}
}

static inline u64 fki_pmem_effective_pending(struct fki_pmem *pm, unsigned long avail)
{
	struct fki_pmem_priv *priv = pm->priv;
	s64 manual, auto_p;

	if (avail >= fki_pmem_low_thresh(pm) &&
	    atomic64_read(&priv->auto_shrink_pending) > 0)
		atomic64_set(&priv->auto_shrink_pending, 0);

	manual = atomic64_read(&priv->shrink_pending);
	auto_p = atomic64_read(&priv->auto_shrink_pending);
	if (auto_p > manual)
		manual = auto_p;
	return manual > 0 ? (u64)manual : 0ULL;
}

static DEFINE_MUTEX(fki_pmem_reg_lock);
static struct fki_pmem *fki_active_pmem;
static unsigned long reclaim_mb;

static int fki_has_carve_out(void)
{
	return carve_mb > 0;
}

static int fki_reclaim_mb_set(const char *val, const struct kernel_param *kp)
{
	unsigned long mb = 0;
	struct fki_pmem *pm;
	int ret;

	(void)kp;
	ret = kstrtoul(val, 0, &mb);
	if (ret)
		return ret;

	mutex_lock(&fki_pmem_reg_lock);
	reclaim_mb = mb;
	pm = fki_active_pmem;
	if (pm && pm->priv) {
		struct fki_pmem_priv *priv = pm->priv;

		if (mb == 0) {
			atomic64_set(&priv->shrink_pending, 0);
			atomic64_set(&priv->auto_shrink_pending, 0);
		} else {
			u64 backed = READ_ONCE(pm->backed_pages);
			u64 avail_reclaim = backed > pm->min_pages ? backed - pm->min_pages : 0;
			u64 req_pages = (u64)mb << (20 - PAGE_SHIFT);

			if (req_pages > avail_reclaim)
				req_pages = avail_reclaim;
			atomic64_set(&priv->shrink_pending, (s64)req_pages);
			if (req_pages > 0)
				fki_event_raise(FKI_EVENT_MEM);
		}
	}
	mutex_unlock(&fki_pmem_reg_lock);
	return 0;
}

static int fki_reclaim_mb_get(char *buffer, const struct kernel_param *kp)
{
	unsigned long pending_mb = 0;
	struct fki_pmem *pm;

	(void)kp;
	mutex_lock(&fki_pmem_reg_lock);
	pm = fki_active_pmem;
	if (pm && pm->priv) {
		u64 p = fki_pmem_effective_pending(pm, si_mem_available());

		if (p > 0)
			pending_mb = (unsigned long)((p + ((1ULL << (20 - PAGE_SHIFT)) - 1ULL)) >>
						     (20 - PAGE_SHIFT));
	} else {
		pending_mb = reclaim_mb;
	}
	mutex_unlock(&fki_pmem_reg_lock);
	return sysfs_emit(buffer, "%lu\n", pending_mb);
}

static const struct kernel_param_ops fki_reclaim_mb_ops = {
	.set = fki_reclaim_mb_set,
	.get = fki_reclaim_mb_get,
};
module_param_cb(reclaim_mb, &fki_reclaim_mb_ops, &reclaim_mb, 0644);
MODULE_PARM_DESC(reclaim_mb, "Request asynchronous guest RAM reclaim in MiB via FKI_EVENT_MEM");

static unsigned long fki_pmem_shrink_count(struct shrinker *s, struct shrink_control *sc)
{
	struct fki_pmem *pm;
	unsigned long avail, low_thresh, ret = SHRINK_EMPTY;
	u64 backed, reclaimable;

	(void)s;
	(void)sc;
	rcu_read_lock();
	pm = smp_load_acquire(&fki_active_pmem);
	if (!pm || !READ_ONCE(pm->priv))
		goto out;
	backed = READ_ONCE(pm->backed_pages);
	if (backed <= pm->min_pages)
		goto out;
	reclaimable = backed - pm->min_pages;
	avail = si_mem_available();
	low_thresh = fki_pmem_low_thresh(pm);
	if (avail >= low_thresh)
		goto out;
	ret = (unsigned long)min_t(u64, reclaimable, (u64)(low_thresh - avail));
out:
	rcu_read_unlock();
	return ret;
}

static unsigned long fki_pmem_shrink_scan(struct shrinker *s, struct shrink_control *sc)
{
	struct fki_pmem *pm;
	struct fki_pmem_priv *priv;
	unsigned long avail, low_thresh, want;
	u64 backed, reclaimable;
	s64 cur;

	(void)s;
	rcu_read_lock();
	pm = smp_load_acquire(&fki_active_pmem);
	if (!pm)
		goto out;
	priv = READ_ONCE(pm->priv);
	if (!priv)
		goto out;
	backed = READ_ONCE(pm->backed_pages);
	if (backed <= pm->min_pages)
		goto out;
	reclaimable = backed - pm->min_pages;
	avail = si_mem_available();
	low_thresh = fki_pmem_low_thresh(pm);
	if (avail >= low_thresh)
		goto out;

	want = max_t(unsigned long, sc->nr_to_scan, 4096UL);
	want = max_t(unsigned long, want, low_thresh - avail);
	if ((u64)want > reclaimable)
		want = (unsigned long)reclaimable;

	cur = atomic64_read(&priv->auto_shrink_pending);
	while (cur < (s64)want) {
		if (atomic64_try_cmpxchg(&priv->auto_shrink_pending, &cur, (s64)want))
			break;
	}
	fki_event_raise(FKI_EVENT_MEM);
out:
	rcu_read_unlock();
	return SHRINK_STOP;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 7, 0)
static struct shrinker *fki_pmem_shrinker;

static int fki_pmem_shrinker_init(void)
{
	fki_pmem_shrinker = shrinker_alloc(0, "fki-pmem");
	if (!fki_pmem_shrinker)
		return -ENOMEM;
	fki_pmem_shrinker->count_objects = fki_pmem_shrink_count;
	fki_pmem_shrinker->scan_objects = fki_pmem_shrink_scan;
	fki_pmem_shrinker->seeks = DEFAULT_SEEKS;
	shrinker_register(fki_pmem_shrinker);
	return 0;
}

static void fki_pmem_shrinker_exit(void)
{
	if (fki_pmem_shrinker) {
		shrinker_free(fki_pmem_shrinker);
		fki_pmem_shrinker = NULL;
	}
}
#else
static struct shrinker fki_pmem_shrinker = {
	.count_objects = fki_pmem_shrink_count,
	.scan_objects  = fki_pmem_shrink_scan,
	.seeks         = DEFAULT_SEEKS,
};
static int fki_pmem_shrinker_reg;

static int fki_pmem_shrinker_init(void)
{
	int err;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 0, 0)
	err = register_shrinker(&fki_pmem_shrinker, "fki-pmem");
#else
	err = register_shrinker(&fki_pmem_shrinker);
#endif
	if (!err)
		fki_pmem_shrinker_reg = 1;
	return err;
}

static void fki_pmem_shrinker_exit(void)
{
	if (fki_pmem_shrinker_reg) {
		unregister_shrinker(&fki_pmem_shrinker);
		fki_pmem_shrinker_reg = 0;
	}
}
#endif

static int fki_pmem_map_one(struct fki_pmem *pm, struct fki_pmem_priv *priv,
			    unsigned long gfn, struct page *pg)
{
	unsigned long hfn = page_to_pfn(pg);
	unsigned long l1, l2;
	fki_u32 *leaf;

	if (!hfn || hfn >= (1UL << (FKI_X86_HOST_PA_BITS - PAGE_SHIFT)))
		return -ERANGE;
	l1 = hfn >> FKI_X86_H2G_L2_SHIFT;
	l2 = hfn & FKI_X86_H2G_L2_MASK;
	leaf = READ_ONCE(pm->h2g_l1[l1]);
	if (!leaf) {
		struct page *l2_pg = alloc_page(GFP_KERNEL | __GFP_ZERO);

		if (!l2_pg)
			return -ENOMEM;
		leaf = page_address(l2_pg);
		smp_store_release(&pm->h2g_l1[l1], leaf);
		priv->h2g_l2_pages++;
	}
	if (WARN_ON_ONCE(leaf[l2] != 0))
		return -EBUSY;
	WRITE_ONCE(leaf[l2], (fki_u32)(gfn + 1UL));
	smp_wmb();
	WRITE_ONCE(pm->g2h_pfn[gfn], (fki_u32)hfn);
	WRITE_ONCE(pm->backed_pages, pm->backed_pages + 1ULL);
	return 0;
}

int fki_pmem_alloc(struct fki_pmem *pm, unsigned long max_pages,
		   unsigned long min_pages, unsigned long host_reserve_pages)
{
	struct fki_pmem_priv *priv;
	fki_u32 *g2h;
	fki_u32 **h2g;

	BUILD_BUG_ON(FKI_X86_H2G_L2_ENTRIES * sizeof(fki_u32) != PAGE_SIZE);

	if (!pm || irqs_disabled() || !max_pages || max_pages >= 0xffffffffUL ||
	    min_pages > max_pages)
		return -EINVAL;

	memset(pm, 0, sizeof(*pm));
	priv = kzalloc(sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	mutex_init(&priv->lock);
	atomic64_set(&priv->shrink_pending, 0);
	atomic64_set(&priv->auto_shrink_pending, 0);

	g2h = vzalloc(max_pages * sizeof(fki_u32));
	if (!g2h) {
		kfree(priv);
		return -ENOMEM;
	}
	h2g = vzalloc(FKI_X86_H2G_L1_ENTRIES * sizeof(fki_u32 *));
	if (!h2g) {
		vfree(g2h);
		kfree(priv);
		return -ENOMEM;
	}

	pm->max_pages = max_pages;
	pm->min_pages = min_pages;
	pm->host_reserve_pages = host_reserve_pages;
	pm->backed_pages = 0;
	pm->g2h_pfn = g2h;
	pm->h2g_l1 = h2g;
	pm->priv = priv;

	mutex_lock(&fki_pmem_reg_lock);
	smp_store_release(&fki_active_pmem, pm);
	reclaim_mb = 0;
	mutex_unlock(&fki_pmem_reg_lock);
	fki_pmem_note(1);
	return 0;
}
EXPORT_SYMBOL(fki_pmem_alloc);

int fki_pmem_build_boot_pd(struct fki_pmem *pm, unsigned int first_pde,
			   unsigned long map_pages, fki_u64 *pd_pa_out)
{
	struct fki_pmem_priv *priv;
	unsigned long n_pde, i, j;
	u64 *pd;
	int err = 0;

	if (!pm || !pm->priv || !pm->g2h_pfn || !pd_pa_out || irqs_disabled() ||
	    first_pde >= 512 || !map_pages || map_pages > pm->max_pages)
		return -EINVAL;

	n_pde = DIV_ROUND_UP(map_pages, 512UL);
	if (n_pde > 512UL - first_pde)
		return -EINVAL;

	priv = pm->priv;
	mutex_lock(&priv->lock);
	if (priv->boot_pd) {
		mutex_unlock(&priv->lock);
		return -EBUSY;
	}
	priv->boot_pd = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!priv->boot_pd) {
		mutex_unlock(&priv->lock);
		return -ENOMEM;
	}
	pd = page_address(priv->boot_pd);

	for (i = 0; i < n_pde; i++) {
		struct page *pt_pg = alloc_page(GFP_KERNEL | __GFP_ZERO);
		u64 *pt;

		if (!pt_pg) {
			err = -ENOMEM;
			break;
		}
		priv->boot_pts[i] = pt_pg;
		pt = page_address(pt_pg);
		for (j = 0; j < 512UL; j++) {
			unsigned long gfn = i * 512UL + j;
			fki_u32 hfn;

			if (gfn >= map_pages)
				break;
			hfn = READ_ONCE(pm->g2h_pfn[gfn]);
			if (!hfn) {
				err = -ENOENT;
				break;
			}
			pt[j] = ((u64)hfn << PAGE_SHIFT) | 0x3ULL;
		}
		if (err)
			break;
		pd[first_pde + i] = (u64)page_to_phys(pt_pg) | 0x3ULL;
	}

	if (err) {
		for (i = 0; i < 512; i++) {
			if (priv->boot_pts[i]) {
				__free_page(priv->boot_pts[i]);
				priv->boot_pts[i] = NULL;
			}
		}
		__free_page(priv->boot_pd);
		priv->boot_pd = NULL;
	} else {
		*pd_pa_out = (fki_u64)page_to_phys(priv->boot_pd);
	}
	mutex_unlock(&priv->lock);
	return err;
}
EXPORT_SYMBOL(fki_pmem_build_boot_pd);

void fki_pmem_free(struct fki_pmem *pm)
{
	struct fki_pmem_priv *priv;
	unsigned long i;
	int was_active = 0;

	if (!pm)
		return;

	mutex_lock(&fki_pmem_reg_lock);
	if (fki_active_pmem == pm) {
		WRITE_ONCE(fki_active_pmem, NULL);
		fki_pmem_note(0);
		was_active = 1;
	}
	mutex_unlock(&fki_pmem_reg_lock);
	if (was_active)
		synchronize_rcu();

	priv = pm->priv;
	if (priv) {
		for (i = 0; i < 512; i++) {
			if (priv->boot_pts[i]) {
				__free_page(priv->boot_pts[i]);
				priv->boot_pts[i] = NULL;
			}
		}
		if (priv->boot_pd) {
			__free_page(priv->boot_pd);
			priv->boot_pd = NULL;
		}
	}
	if (pm->g2h_pfn) {
		for (i = 0; i < pm->max_pages; i++) {
			fki_u32 hfn = pm->g2h_pfn[i];

			if (hfn) {
				pm->g2h_pfn[i] = 0;
				__free_page(pfn_to_page((unsigned long)hfn));
			}
		}
		vfree(pm->g2h_pfn);
	}
	if (pm->h2g_l1) {
		for (i = 0; i < FKI_X86_H2G_L1_ENTRIES; i++) {
			fki_u32 *leaf = pm->h2g_l1[i];

			if (leaf) {
				pm->h2g_l1[i] = NULL;
				free_page((unsigned long)leaf);
			}
		}
		vfree(pm->h2g_l1);
	}
	kfree(priv);
	memset(pm, 0, sizeof(*pm));
}
EXPORT_SYMBOL(fki_pmem_free);

struct pmem_pop_req {
	struct fki_pmem *pm;
	unsigned long gfn;
	unsigned long count;
	int zero;
	int err;
};

static void pmem_populate_work(void *arg)
{
	struct pmem_pop_req *r = arg;
	struct fki_pmem *pm = r->pm;
	struct fki_pmem_priv *priv = pm->priv;
	struct page *batch_pg = NULL;
	unsigned int batch_idx = 0, batch_cnt = 0;
	unsigned int nofs;
	unsigned long i;
	int err = 0;

	nofs = memalloc_nofs_save();
	mutex_lock(&priv->lock);
	for (i = 0; i < r->count; i++) {
		unsigned long gfn = r->gfn + i;
		struct page *one;

		if (READ_ONCE(pm->g2h_pfn[gfn]) != 0)
			continue;

		if (batch_idx >= batch_cnt) {
			unsigned long rem = r->count - i;
			gfp_t zflag = r->zero ? __GFP_ZERO : 0;
			gfp_t hi_gfp = (GFP_KERNEL | __GFP_NORETRY | __GFP_NOWARN | zflag) &
				       ~__GFP_COMP;
			struct page *pg = NULL;

			if (rem >= 512) {
				pg = alloc_pages(hi_gfp, 9);
				if (pg) {
					split_page(pg, 9);
					batch_pg = pg;
					batch_idx = 0;
					batch_cnt = 512;
				}
			}
			if (!pg && rem >= 16) {
				pg = alloc_pages(hi_gfp, 4);
				if (pg) {
					split_page(pg, 4);
					batch_pg = pg;
					batch_idx = 0;
					batch_cnt = 16;
				}
			}
			if (!pg) {
				pg = alloc_page(GFP_KERNEL | __GFP_NORETRY | __GFP_NOWARN | zflag);
				if (!pg) {
					err = -ENOMEM;
					break;
				}
				batch_pg = pg;
				batch_idx = 0;
				batch_cnt = 1;
			}
		}

		one = nth_page(batch_pg, batch_idx++);
		err = fki_pmem_map_one(pm, priv, gfn, one);
		if (err) {
			__free_page(one);
			break;
		}
	}
	while (batch_idx < batch_cnt)
		__free_page(nth_page(batch_pg, batch_idx++));
	mutex_unlock(&priv->lock);
	memalloc_nofs_restore(nofs);
	r->err = err;
}

static void pmem_populate_thunk(void *arg)
{
	struct pmem_pop_req *r = arg;
	struct pmem_pop_req local = *r;

	local_irq_enable();
	preempt_enable();
	pmem_populate_work(&local);
	preempt_disable();
	local_irq_disable();
	r->err = local.err;
}

int fki_pmem_populate_range(struct fki_pmem *pm, unsigned long gfn,
			    unsigned long count, int zero)
{
	struct pmem_pop_req req;

	if (!pm || !pm->priv || !pm->g2h_pfn || gfn > pm->max_pages ||
	    count > pm->max_pages - gfn)
		return -EINVAL;
	if (!count)
		return 0;

	req.pm = pm;
	req.gfn = gfn;
	req.count = count;
	req.zero = zero;
	req.err = -EINVAL;
	if (irqs_disabled())
		fki_linux_runs_ext(pmem_populate_thunk, &req);
	else
		pmem_populate_work(&req);
	return req.err;
}
EXPORT_SYMBOL(fki_pmem_populate_range);

struct pmem_vec_req {
	struct fki_pmem *pm;
	const fki_u64 *gfns;
	unsigned long count;
	long ret;
};

static void pmem_grow_work(void *arg)
{
	struct pmem_vec_req *r = arg;
	struct fki_pmem *pm = r->pm;
	struct fki_pmem_priv *priv = pm->priv;
	struct page *batch_pg = NULL;
	unsigned int batch_idx = 0, batch_cnt = 0;
	unsigned long done = 0, budget = 0, i;
	unsigned int nofs;
	int err = 0;

	nofs = memalloc_nofs_save();
	mutex_lock(&priv->lock);
	for (i = 0; i < r->count; i++) {
		unsigned long gfn = (unsigned long)r->gfns[i];
		struct page *one;

		if (budget == 0) {
			unsigned long avail = si_mem_available();

			if (fki_pmem_effective_pending(pm, avail) > 0)
				break;
			if (avail <= pm->host_reserve_pages)
				break;
			budget = min_t(unsigned long, 64UL,
				       avail - (unsigned long)pm->host_reserve_pages);
		} else if (atomic64_read(&priv->shrink_pending) > 0 ||
			   atomic64_read(&priv->auto_shrink_pending) > 0) {
			break;
		}
		if (gfn >= pm->max_pages) {
			err = -EINVAL;
			break;
		}
		if (READ_ONCE(pm->g2h_pfn[gfn]) != 0) {
			err = -EEXIST;
			break;
		}

		if (batch_idx >= batch_cnt) {
			unsigned long rem = min_t(unsigned long, r->count - i, budget);
			gfp_t hi_gfp = (GFP_KERNEL | __GFP_NORETRY | __GFP_NOWARN | __GFP_ZERO) &
				       ~__GFP_COMP;
			struct page *pg = NULL;

			if (rem >= 16) {
				pg = alloc_pages(hi_gfp, 4);
				if (pg) {
					split_page(pg, 4);
					batch_pg = pg;
					batch_idx = 0;
					batch_cnt = 16;
				}
			}
			if (!pg) {
				pg = alloc_page(GFP_KERNEL | __GFP_NORETRY | __GFP_NOWARN | __GFP_ZERO);
				if (!pg)
					break;
				batch_pg = pg;
				batch_idx = 0;
				batch_cnt = 1;
			}
		}

		one = nth_page(batch_pg, batch_idx++);
		err = fki_pmem_map_one(pm, priv, gfn, one);
		if (err) {
			__free_page(one);
			break;
		}
		done++;
		budget--;
	}
	while (batch_idx < batch_cnt)
		__free_page(nth_page(batch_pg, batch_idx++));
	mutex_unlock(&priv->lock);
	memalloc_nofs_restore(nofs);
	r->ret = done > 0 ? (long)done : (long)err;
}

static void pmem_shrink_work(void *arg);

static noinline void pmem_vec_thunk(void *arg, int is_grow)
{
	struct pmem_vec_req *r = arg;
	struct fki_pmem *pm = r->pm;
	const fki_u64 *src = r->gfns;
	unsigned long count = r->count;
	unsigned long off = 0;
	long total = 0;
	fki_u64 buf[64];

	while (off < count) {
		unsigned long n = min_t(unsigned long, count - off, 64UL);
		struct pmem_vec_req local = {
			.pm = pm,
			.gfns = buf,
			.count = n,
			.ret = -EINVAL,
		};

		memcpy(buf, src + off, n * sizeof(fki_u64));
		local_irq_enable();
		preempt_enable();
		if (is_grow)
			pmem_grow_work(&local);
		else
			pmem_shrink_work(&local);
		preempt_disable();
		local_irq_disable();
		if (local.ret < 0) {
			if (!total)
				total = local.ret;
			break;
		}
		total += local.ret;
		off += (unsigned long)local.ret;
		if ((unsigned long)local.ret < n)
			break;
	}
	r->ret = total;
}

static void pmem_grow_thunk(void *arg)
{
	pmem_vec_thunk(arg, 1);
}

static void pmem_shrink_thunk(void *arg)
{
	pmem_vec_thunk(arg, 0);
}

long fki_pmem_grow(struct fki_pmem *pm, const fki_u64 *gfns, unsigned long count)
{
	struct pmem_vec_req req;

	if (!pm || !pm->priv || !pm->g2h_pfn || (!gfns && count))
		return -EINVAL;
	if (!count)
		return 0;

	req.pm = pm;
	req.gfns = gfns;
	req.count = count;
	req.ret = -EINVAL;
	if (irqs_disabled())
		fki_linux_runs_ext(pmem_grow_thunk, &req);
	else
		pmem_grow_work(&req);
	return req.ret;
}
EXPORT_SYMBOL(fki_pmem_grow);

static void pmem_shrink_work(void *arg)
{
	struct pmem_vec_req *r = arg;
	struct fki_pmem *pm = r->pm;
	struct fki_pmem_priv *priv = pm->priv;
	unsigned long freed = 0, i;
	int err = 0;

	mutex_lock(&priv->lock);
	for (i = 0; i < r->count; i++) {
		unsigned long gfn = (unsigned long)r->gfns[i];
		unsigned long l1, l2;
		fki_u32 *leaf;
		fki_u32 hfn;

		if (pm->backed_pages <= pm->min_pages)
			break;
		if (gfn >= pm->max_pages) {
			err = -EINVAL;
			break;
		}
		hfn = READ_ONCE(pm->g2h_pfn[gfn]);
		if (!hfn) {
			err = -ENOENT;
			break;
		}
		l1 = (unsigned long)hfn >> FKI_X86_H2G_L2_SHIFT;
		l2 = (unsigned long)hfn & FKI_X86_H2G_L2_MASK;
		leaf = READ_ONCE(pm->h2g_l1[l1]);

		WRITE_ONCE(pm->g2h_pfn[gfn], 0);
		if (leaf)
			WRITE_ONCE(leaf[l2], 0);
		WRITE_ONCE(pm->backed_pages, pm->backed_pages - 1ULL);
		smp_wmb();
		__free_page(pfn_to_page((unsigned long)hfn));
		freed++;
	}
	if (freed > 0) {
		fki_pmem_sub_pending(&priv->shrink_pending, freed);
		fki_pmem_sub_pending(&priv->auto_shrink_pending, freed);
	}
	mutex_unlock(&priv->lock);
	r->ret = freed > 0 ? (long)freed : (long)err;
}

long fki_pmem_shrink(struct fki_pmem *pm, const fki_u64 *gfns, unsigned long count)
{
	struct pmem_vec_req req;

	if (!pm || !pm->priv || !pm->g2h_pfn || (!gfns && count))
		return -EINVAL;
	if (!count)
		return 0;

	req.pm = pm;
	req.gfns = gfns;
	req.count = count;
	req.ret = -EINVAL;
	if (irqs_disabled())
		fki_linux_runs_ext(pmem_shrink_thunk, &req);
	else
		pmem_shrink_work(&req);
	return req.ret;
}
EXPORT_SYMBOL(fki_pmem_shrink);

struct pmem_query_req {
	struct fki_pmem *pm;
	struct fki_pmem_stats stats;
};

static void pmem_query_work(void *arg)
{
	struct pmem_query_req *r = arg;
	struct fki_pmem *pm = r->pm;
	unsigned long avail = si_mem_available();
	u64 backed = READ_ONCE(pm->backed_pages);
	u64 pending = fki_pmem_effective_pending(pm, avail);
	u64 flags = FKI_PMEM_FLAG_PAGED;
	u64 target;

	if ((u64)avail < pm->host_reserve_pages) {
		u64 deficit = pm->host_reserve_pages - (u64)avail;

		flags |= FKI_PMEM_FLAG_LOW_HOST;
		if (deficit > pending)
			pending = deficit;
	}
	if (pending > 0) {
		target = (backed > pending) ? (backed - pending) : pm->min_pages;
	} else {
		u64 headroom = (u64)avail - pm->host_reserve_pages;

		target = backed + headroom;
	}
	if (target < pm->min_pages)
		target = pm->min_pages;
	if (target > pm->max_pages)
		target = pm->max_pages;

	r->stats.max_pages = pm->max_pages;
	r->stats.min_pages = pm->min_pages;
	r->stats.backed_pages = backed;
	r->stats.target_pages = target;
	r->stats.host_avail_pages = (u64)avail;
	r->stats.host_reserve_pages = pm->host_reserve_pages;
	r->stats.shrink_pending_pages = pending;
	r->stats.flags = flags;
}

static void pmem_query_thunk(void *arg)
{
	struct pmem_query_req *r = arg;
	struct pmem_query_req local = { .pm = r->pm };

	local_irq_enable();
	preempt_enable();
	pmem_query_work(&local);
	preempt_disable();
	local_irq_disable();
	r->stats = local.stats;
}

int fki_pmem_query(struct fki_pmem *pm, struct fki_pmem_stats *out)
{
	struct pmem_query_req req;

	if (!pm || !pm->priv || !out)
		return -EINVAL;

	req.pm = pm;
	memset(&req.stats, 0, sizeof(req.stats));
	if (irqs_disabled())
		fki_linux_runs_ext(pmem_query_thunk, &req);
	else
		pmem_query_work(&req);
	*out = req.stats;
	return 0;
}
EXPORT_SYMBOL(fki_pmem_query);

void *fki_pmem_kva(const struct fki_pmem *pm, unsigned long gfn)
{
	fki_u32 hfn;

	if (!pm || !pm->g2h_pfn || gfn >= pm->max_pages)
		return NULL;
	hfn = READ_ONCE(pm->g2h_pfn[gfn]);
	if (!hfn)
		return NULL;
	return page_address(pfn_to_page((unsigned long)hfn));
}
EXPORT_SYMBOL(fki_pmem_kva);

/* ---- arch init / exit ---- */

static void fki_free_alt_stacks(void)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		if (fki_alt_stack[cpu])
			free_pages((unsigned long)fki_alt_stack[cpu], FKI_ALT_STACK_ORDER);
		fki_alt_stack[cpu] = NULL;
		if (fki_user_ctx[cpu])
			free_page((unsigned long)fki_user_ctx[cpu]);
		fki_user_ctx[cpu] = NULL;
	}
}

int fki_arch_init(void)
{
	int cpu;

	if (pgtable_l5_enabled()) {
		pr_err("fki: 5-level paging (LA57) is enabled; XNU x86_64 requires 4-level paging (boot with no5lvl)\n");
		return -ENODEV;
	}
	fki_x86_ibt_active = 0;
	fki_x86_linux_s_cet = 0;
#ifdef X86_FEATURE_IBT
	if (cpu_feature_enabled(X86_FEATURE_IBT)) {
		rdmsrl(MSR_IA32_S_CET, fki_x86_linux_s_cet);
		if (fki_x86_linux_s_cet & CET_ENDBR_EN) {
			fki_x86_ibt_active = 1;
			pr_info("fki: hardware Kernel IBT (CET) active (S_CET=%#llx); toggling across XNU Ring 0\n",
				(unsigned long long)fki_x86_linux_s_cet);
		}
	}
#endif
	fki_x86_pcid_active = (__read_cr4() & X86_CR4_PCIDE) ? 1 : 0;
	fki_x86_xsaveopt_active = boot_cpu_has(X86_FEATURE_XSAVEOPT) ? 1 : 0;
	{
		u64 star = 0;

		rdmsrl(MSR_STAR, star);
		fki_x86_sysret_active = (((star >> 48) & 0xfffcUL) + 16 == (__USER_CS & ~3UL) &&
					 ((star >> 48) & 0xfffcUL) + 8 == (__USER_DS & ~3UL) &&
					 __USER_CS == 0x33 && __USER_DS == 0x2b) ? 1 : 0;
	}
	if (!cpu_feature_enabled(X86_FEATURE_FSGSBASE)) {
		pr_err("fki: CPU/kernel lacks FSGSBASE support required for fast GSBASE world switch\n");
		return -ENODEV;
	}
	if (!boot_cpu_has(X86_FEATURE_RDTSCP)) {
		pr_err("fki: CPU lacks RDTSCP (IA32_TSC_AUX) required for per-CPU world lookup\n");
		return -ENODEV;
	}
#ifdef X86_FEATURE_PTI
	if (static_cpu_has(X86_FEATURE_PTI))
		pr_info("fki: Linux KPTI active (kernel PGD + disjoint PCID space supported)\n");
#endif
	fki_x86_init_user_idt();
	for_each_possible_cpu(cpu) {
		struct page *pg = alloc_pages(GFP_KERNEL, FKI_ALT_STACK_ORDER);
		struct page *upg;
		struct fki_x86_user_ctx *ctx;

		if (!pg) {
			fki_free_alt_stacks();
			return -ENOMEM;
		}
		fki_alt_stack[cpu] = page_address(pg);

		upg = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!upg) {
			fki_free_alt_stacks();
			return -ENOMEM;
		}
		ctx = page_address(upg);
		ctx->self = (u64)ctx;
		ctx->sp0_ptr = (u64)&per_cpu(cpu_tss_rw, cpu).x86_tss.sp0;
		ctx->user_idtr = fki_x86_user_idtr;
		ctx->user_cs = __USER_CS;
		ctx->user_ds = __USER_DS;
		ctx->kern_cs = __KERNEL_CS;
		ctx->kern_ds = __KERNEL_DS;
		ctx->user_env_armed = 0;
		ctx->xsaveopt_en = (u64)fki_x86_xsaveopt_active;
		fki_user_ctx[cpu] = ctx;
	}
	{
		int err = fki_pmem_shrinker_init();

		if (err) {
			fki_free_alt_stacks();
			return err;
		}
	}
	fki_reserve();
	pr_info("fki: x86_64 Ring 0/3 backend ready (tsc_khz=%u, 4-level paging, FSGSBASE, RDTSCP, pcid=%d, ibt=%d, xsaveopt=%d, sysret=%d)\n",
		tsc_khz, fki_x86_pcid_active, fki_x86_ibt_active, fki_x86_xsaveopt_active, fki_x86_sysret_active);
	return 0;
}

void fki_arch_exit(void)
{
	fki_pmem_shrinker_exit();
	if (resv_pg && !resv_used)
		p_cma_release(*p_cma_area, resv_pg, resv_cnt);
	fki_free_alt_stacks();
}
