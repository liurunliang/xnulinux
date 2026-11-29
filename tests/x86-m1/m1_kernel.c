// SPDX-License-Identifier: APSL-2.0
/*
 * Minimal freestanding x86_64 Mach-O image for M1 smoke-testing xnu.ko + fki.ko on x86_64 Linux:
 * exports _version, _strlen, _crc32, and _xnu_m1_upcall_test (exercises data pointer relocation
 * plus a live xnu_world_upcall() roundtrip back to Linux).
 */
typedef unsigned long size_t;
typedef unsigned int uint32_t;
typedef unsigned long long uint64_t;
typedef long (*upcall_fn)(unsigned long stage, unsigned long a1, unsigned long a2);

const char version[] = "Darwin Kernel Version 25.0.0: x86_64-xnulinux-m1-smoke-test; xnu-12377/X86_64";

/* Global pointer in __DATA to verify x86_64 Mach-O relocation/rebasing when slid in mode=1. */
const char *volatile version_ptr = version;
static const char upcall_msg[] = "xnu-m1-guest: hello from x86_64 Mach-O inside Linux Ring 0 via xnu_world_upcall!";

size_t strlen(const char *s)
{
	const char *p = s;

	while (*p)
		p++;
	return (size_t)(p - s);
}

uint32_t crc32(uint32_t crc, const void *buf, size_t len)
{
	const unsigned char *p = (const unsigned char *)buf;
	uint32_t c = ~crc;

	for (size_t i = 0; i < len; i++) {
		c ^= p[i];
		for (int b = 0; b < 8; b++)
			c = (c >> 1) ^ (0xedb88320U & (uint32_t)-(int)(c & 1));
	}
	return ~c;
}

uint64_t xnu_m1_upcall_test(upcall_fn hook)
{
	/* Verify relocated static data pointer matches live _version address. */
	if (version_ptr != version)
		return 0xbad00001ULL;
	/* Perform a live upcall through xnu_world_upcall -> xnu_hook(LINUX64_CALL_KPRINTF=998). */
	long r = hook(998UL, (unsigned long)upcall_msg, 0UL);
	if (r != 0)
		return 0xbad00002ULL;
	return 0x600dcafeULL;
}

/* Dummy entry point for Mach-O LC_UNIXTHREAD / -e _xnu_m1_entry. */
void xnu_m1_entry(void)
{
	for (;;)
		__asm__ volatile("pause");
}
