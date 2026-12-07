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
#include <linux/mm.h>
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

unsigned long fki_caps(void)
{
	/* Native Ring 0 x86_64: no EL0 host mode, no PAC, no hardware execute-only PTEs. */
	return 0;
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
		return NULL;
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
	fki_reserve();
	pr_info("fki: x86_64 Ring 0/3 backend ready (tsc_khz=%u, 4-level paging, FSGSBASE, RDTSCP, pcid=%d, ibt=%d, xsaveopt=%d, sysret=%d)\n",
		tsc_khz, fki_x86_pcid_active, fki_x86_ibt_active, fki_x86_xsaveopt_active, fki_x86_sysret_active);
	return 0;
}

void fki_arch_exit(void)
{
	if (resv_pg && !resv_used)
		p_cma_release(*p_cma_area, resv_pg, resv_cnt);
	fki_free_alt_stacks();
}
