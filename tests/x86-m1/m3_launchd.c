// SPDX-License-Identifier: APSL-2.0
/*
 * Minimal freestanding static x86_64 macOS 26 Mach-O /sbin/launchd for M3a verification.
 * Runs natively in Ring 3 under hosted XNU (no hypervisor) via mockfs + host-file md0,
 * exercising:
 *   1. BSD syscalls: open("/dev/console"), write(), getpid(), gettimeofday(), mmap(), munmap(), reboot()
 *   2. Mach traps: task_self_trap(), thread_self_trap()
 *   3. Machdep syscall + TLS: thread_fast_set_cthread_self64() + %gs:0 read
 *   4. Demand-zero Ring 3 #PF handling across BSS and mmap'd pages
 *   5. SSE/XMM register preservation across syscalls and live Linux timer IRQ preemptions
 */
typedef unsigned long long uint64_t;
typedef long long int64_t;
typedef unsigned int uint32_t;
typedef int int32_t;
typedef unsigned short uint16_t;
typedef unsigned char uint8_t;
typedef unsigned long size_t;
typedef unsigned long uintptr_t;

#define SYSCALL_UNIX(n)    (0x2000000ULL | (uint64_t)(n))
#define SYSCALL_MACH(n)    (0x1000000ULL | (uint64_t)(n))
#define SYSCALL_MDEP(n)    (0x3000000ULL | (uint64_t)(n))

#define SYS_write          4
#define SYS_open           5
#define SYS_getpid         20
#define SYS_reboot         55
#define SYS_munmap         73
#define SYS_gettimeofday   116
#define SYS_mmap           197

#define MACH_thread_self   27
#define MACH_task_self     28
#define MDEP_set_cthread64 3

#define O_RDWR             2
#define PROT_READ          1
#define PROT_WRITE         2
#define MAP_PRIVATE        0x0002
#define MAP_ANON           0x1000
#define RB_NOSYNC          0x0004
#define RB_HALT            0x0008

struct timeval64 {
	int64_t tv_sec;
	int32_t tv_usec;
	int32_t _pad;
};

static inline int64_t
syscall6(uint64_t num, uint64_t a0, uint64_t a1, uint64_t a2,
         uint64_t a3, uint64_t a4, uint64_t a5, int *is_err)
{
	uint64_t ret = num;
	uint8_t cf = 0;
	register uint64_t r10 __asm__("r10") = a3;
	register uint64_t r8  __asm__("r8")  = a4;
	register uint64_t r9  __asm__("r9")  = a5;

	__asm__ volatile (
		"syscall\n\t"
		"setc %1\n\t"
		: "+a"(ret), "=q"(cf)
		: "D"(a0), "S"(a1), "d"(a2), "r"(r10), "r"(r8), "r"(r9)
		: "rcx", "r11", "memory", "cc"
	);
	if (is_err)
		*is_err = (int)cf;
	return (int64_t)ret;
}

static size_t
my_strlen(const char *s)
{
	size_t n = 0;
	while (s[n])
		n++;
	return n;
}

static void
cons_write(int fd, const char *s)
{
	int err = 0;
	syscall6(SYSCALL_UNIX(SYS_write), (uint64_t)fd, (uint64_t)s, my_strlen(s), 0, 0, 0, &err);
}

static void
cons_hex(int fd, uint64_t v)
{
	char buf[19];
	buf[0] = '0';
	buf[1] = 'x';
	for (int i = 0; i < 16; i++)
		buf[2 + i] = "0123456789abcdef"[(v >> (60 - i * 4)) & 0xf];
	buf[18] = '\0';
	cons_write(fd, buf);
}

static void
cons_dec(int fd, uint64_t v)
{
	char buf[24];
	int i = 23;
	buf[i] = '\0';
	if (v == 0) {
		buf[--i] = '0';
	} else {
		while (v && i > 0) {
			buf[--i] = (char)('0' + (v % 10));
			v /= 10;
		}
	}
	cons_write(fd, &buf[i]);
}

static inline uint64_t
read_tsc(void)
{
	uint32_t lo, hi;
	__asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
	return ((uint64_t)hi << 32) | lo;
}

/* 64 KiB BSS buffer (16 pages) to exercise Ring 3 demand-zero #PF handling. */
static volatile uint64_t bss_buf[8192];
static uint64_t tls_block[8] __attribute__((aligned(64)));

void m3_main(void);

__attribute__((naked)) void
_start(void)
{
	__asm__ volatile (
		"andq $-16, %%rsp\n\t"
		"call _m3_main\n\t"
		"ud2\n\t"
		::: "memory"
	);
}

void
m3_main(void)
{
	int err = 0;
	int fd = (int)syscall6(SYSCALL_UNIX(SYS_open), (uint64_t)"/dev/console", O_RDWR, 0, 0, 0, 0, &err);
	if (err || fd < 0)
		fd = 1;

	cons_write(fd, "=== [M3a] Hello from macOS 26 x86_64 Ring 3 /sbin/launchd (NO HYPERVISOR)! ===\n");

	/* 1. BSD getpid() */
	int64_t pid = syscall6(SYSCALL_UNIX(SYS_getpid), 0, 0, 0, 0, 0, 0, &err);
	cons_write(fd, "[M3a] getpid() = ");
	cons_dec(fd, (uint64_t)pid);
	cons_write(fd, err ? " (ERR)\n" : " (OK)\n");

	/* 2. BSD gettimeofday() -> exercises copyout() + PEGetUTCTimeOfDay() */
	struct timeval64 tv = { 0, 0, 0 };
	uint64_t abs_t = 0;
	int64_t gtod = syscall6(SYSCALL_UNIX(SYS_gettimeofday), (uint64_t)&tv, 0, (uint64_t)&abs_t, 0, 0, 0, &err);
	cons_write(fd, "[M3a] gettimeofday() rc=");
	cons_dec(fd, (uint64_t)gtod);
	cons_write(fd, " sec=");
	cons_dec(fd, (uint64_t)tv.tv_sec);
	cons_write(fd, " usec=");
	cons_dec(fd, (uint64_t)(uint32_t)tv.tv_usec);
	cons_write(fd, "\n");

	/* 3. Mach traps: task_self_trap() and thread_self_trap() */
	int64_t task_port = syscall6(SYSCALL_MACH(MACH_task_self), 0, 0, 0, 0, 0, 0, 0);
	int64_t thr_port  = syscall6(SYSCALL_MACH(MACH_thread_self), 0, 0, 0, 0, 0, 0, 0);
	cons_write(fd, "[M3a] mach_task_self()=");
	cons_hex(fd, (uint64_t)task_port);
	cons_write(fd, " mach_thread_self()=");
	cons_hex(fd, (uint64_t)thr_port);
	cons_write(fd, "\n");

	/* 4. Machdep syscall: thread_fast_set_cthread_self64() + Ring 3 %gs:0 TLS read */
	tls_block[0] = 0x584e553236544c53ULL; /* "XNU26TLS" */
	tls_block[1] = 0xdeadbeefcafebabeULL;
	int64_t md_rc = syscall6(SYSCALL_MDEP(MDEP_set_cthread64), (uint64_t)&tls_block[0], 0, 0, 0, 0, 0, 0);
	uint64_t gs0 = 0, gs8 = 0;
	__asm__ volatile ("movq %%gs:0, %0\n\tmovq %%gs:8, %1" : "=r"(gs0), "=r"(gs8));
	cons_write(fd, "[M3a] machdep set_cthread64 rc=");
	cons_dec(fd, (uint64_t)md_rc);
	cons_write(fd, " %gs:0=");
	cons_hex(fd, gs0);
	cons_write(fd, " %gs:8=");
	cons_hex(fd, gs8);
	cons_write(fd, (gs0 == tls_block[0] && gs8 == tls_block[1]) ? " (TLS OK)\n" : " (TLS FAIL)\n");

	/* 5. Demand-zero #PF across 16 BSS pages */
	uint64_t bss_sum = 0;
	for (size_t i = 0; i < 8192; i += 64)
		bss_buf[i] = 0x100000ULL + i;
	for (size_t i = 0; i < 8192; i += 64)
		bss_sum += bss_buf[i];
	cons_write(fd, "[M3a] BSS 16-page demand-fault sum=");
	cons_hex(fd, bss_sum);
	cons_write(fd, "\n");

	/* 6. mmap() 64 KiB anonymous RW, fault all 16 pages, verify, munmap() */
	int64_t map_va = syscall6(SYSCALL_UNIX(SYS_mmap), 0, 65536, PROT_READ | PROT_WRITE,
	                          MAP_PRIVATE | MAP_ANON, (uint64_t)-1LL, 0, &err);
	int mmap_ok = (!err && map_va > 0);
	if (mmap_ok) {
		volatile uint64_t *p = (volatile uint64_t *)(uintptr_t)map_va;
		for (size_t pg = 0; pg < 16; pg++)
			p[pg * 512] = 0x26000000ULL | pg;
		for (size_t pg = 0; pg < 16; pg++) {
			if (p[pg * 512] != (0x26000000ULL | pg))
				mmap_ok = 0;
		}
		syscall6(SYSCALL_UNIX(SYS_munmap), (uint64_t)map_va, 65536, 0, 0, 0, 0, &err);
	}
	cons_write(fd, "[M3a] mmap/fault/munmap va=");
	cons_hex(fd, (uint64_t)map_va);
	cons_write(fd, mmap_ok ? " (MMAP OK)\n" : " (MMAP FAIL)\n");

	/* 7. SSE/XMM preservation across syscalls AND live Linux timer IRQ preemptions (~30ms spin) */
	uint64_t xmm_in[2] __attribute__((aligned(16))) = { 0x0123456789abcdefULL, 0xfedcba9876543210ULL };
	uint64_t xmm_out[2] __attribute__((aligned(16))) = { 0, 0 };
	uint64_t t0 = read_tsc();
	__asm__ volatile ("movdqa %0, %%xmm7" :: "m"(xmm_in));
	/* Spin ~80M TSC cycles (~25-30ms) so multiple host APIC timer IRQs preempt Ring 3! */
	while ((read_tsc() - t0) < 80000000ULL) {
		__asm__ volatile ("pause" ::: "memory");
	}
	/* Also issue a syscall while %xmm7 is live! */
	(void)syscall6(SYSCALL_UNIX(SYS_getpid), 0, 0, 0, 0, 0, 0, &err);
	__asm__ volatile ("movdqa %%xmm7, %0" : "=m"(xmm_out));
	uint64_t t1 = read_tsc();
	int sse_ok = (xmm_out[0] == xmm_in[0] && xmm_out[1] == xmm_in[1]);
	cons_write(fd, "[M3a] SSE XMM7 across IRQ+syscall: ");
	cons_write(fd, sse_ok ? "OK" : "FAIL");
	cons_write(fd, " (dt_tsc=");
	cons_dec(fd, t1 - t0);
	cons_write(fd, ")\n");

	int all_ok = (pid == 1) && (tv.tv_sec > 1700000000LL) &&
	             (task_port > 0) && (thr_port > 0) &&
	             (gs0 == tls_block[0] && gs8 == tls_block[1]) &&
	             mmap_ok && sse_ok;

	cons_write(fd, all_ok
	    ? "=== [M3a] ALL RING 3 CHECKS PASSED! Calling reboot(RB_HALT) ===\n"
	    : "=== [M3a] SOME CHECKS FAILED! Calling reboot(RB_HALT) ===\n");

	syscall6(SYSCALL_UNIX(SYS_reboot), RB_HALT | RB_NOSYNC, 0, 0, 0, 0, 0, &err);
	for (;;)
		__asm__ volatile ("pause");
}
