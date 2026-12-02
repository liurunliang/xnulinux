// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnu-clip-agent: macOS bidirectional clipboard LaunchAgent for xnulinux.
 *
 * Maps the 1 MiB zero-copy shared clipboard buffer via kexts/XnuClipboard
 * and synchronizes UTF-8 text between macOS NSPasteboard and Linux xnu-clipd.
 */
#import <AppKit/AppKit.h>
#import <IOKit/IOKitLib.h>
#include <stdint.h>
#include <string.h>

#include "xnu_clip_shm.h"

static io_connect_t gConn = IO_OBJECT_NULL;
static struct xnu_clip_shm_hdr *gShm = NULL;
static NSInteger gLastChangeCount = -1;
static uint64_t gLastHostSeq = 0;

static BOOL connect_clipboard_shm(void)
{
	if (gShm != NULL)
		return YES;
	io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("XnuClipboard"));
	if (svc == IO_OBJECT_NULL)
		return NO;
	io_connect_t conn = IO_OBJECT_NULL;
	kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
	IOObjectRelease(svc);
	if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL)
		return NO;
	mach_vm_address_t addr = 0;
	mach_vm_size_t sz = 0;
	kr = IOConnectMapMemory64(conn, 0, mach_task_self(), &addr, &sz, kIOMapAnywhere);
	if (kr != KERN_SUCCESS || !addr || sz < XNU_CLIP_SHM_SIZE) {
		IOServiceClose(conn);
		return NO;
	}
	gConn = conn;
	gShm = (struct xnu_clip_shm_hdr *)(uintptr_t)addr;
	if (__atomic_load_n(&gShm->magic, __ATOMIC_ACQUIRE) != XNU_CLIP_SHM_MAGIC) {
		gShm->version = XNU_CLIP_SHM_VERSION;
		__atomic_store_n(&gShm->magic, XNU_CLIP_SHM_MAGIC, __ATOMIC_RELEASE);
	}
	__atomic_store_n(&gShm->guest_ready, 1U, __ATOMIC_RELEASE);
	gLastHostSeq = __atomic_load_n(&gShm->host_seq, __ATOMIC_ACQUIRE) & ~1ULL;
	return YES;
}

static void push_guest_text(NSString *str)
{
	if (!gShm || !str)
		return;
	NSData *utf8 = [str dataUsingEncoding:NSUTF8StringEncoding];
	if (!utf8 || utf8.length == 0 || utf8.length > XNU_CLIP_MAX_DATA)
		return;
	uint64_t seq = __atomic_load_n(&gShm->guest_seq, __ATOMIC_RELAXED);
	seq = (seq & ~1ULL) + 1ULL;
	__atomic_store_n(&gShm->guest_seq, seq, __ATOMIC_RELEASE);
	memcpy(xnu_clip_guest_buf(gShm), utf8.bytes, utf8.length);
	gShm->guest_len = (uint32_t)utf8.length;
	gShm->guest_mime = 0;
	__atomic_store_n(&gShm->guest_seq, seq + 1ULL, __ATOMIC_RELEASE);
	if (gConn != IO_OBJECT_NULL)
		IOConnectCallScalarMethod(gConn, 0, NULL, 0, NULL, NULL);
}

static void pull_host_text(NSPasteboard *pb)
{
	if (!gShm)
		return;
	for (int attempt = 0; attempt < 4; attempt++) {
		uint64_t s1 = __atomic_load_n(&gShm->host_seq, __ATOMIC_ACQUIRE);
		if ((s1 & 1ULL) || s1 == gLastHostSeq)
			return;
		uint32_t len = gShm->host_len;
		if (len == 0 || len > XNU_CLIP_MAX_DATA) {
			gLastHostSeq = s1;
			return;
		}
		void *copy = malloc(len);
		if (!copy)
			return;
		memcpy(copy, xnu_clip_host_buf(gShm), len);
		uint64_t s2 = __atomic_load_n(&gShm->host_seq, __ATOMIC_ACQUIRE);
		if (s1 != s2) {
			free(copy);
			continue;
		}
		gLastHostSeq = s2;
		NSString *str = [[NSString alloc] initWithBytesNoCopy:copy
							       length:len
							     encoding:NSUTF8StringEncoding
							 freeWhenDone:YES];
		if (str) {
			[pb clearContents];
			[pb setString:str forType:NSPasteboardTypeString];
			gLastChangeCount = pb.changeCount;
		}
		return;
	}
}

int main(void)
{
	@autoreleasepool {
		NSPasteboard *pb = [NSPasteboard generalPasteboard];
		gLastChangeCount = pb.changeCount;
		connect_clipboard_shm();

		[NSTimer scheduledTimerWithTimeInterval:0.2
						repeats:YES
						  block:^(NSTimer * _Nonnull timer) {
			(void)timer;
			if (!connect_clipboard_shm())
				return;
			pull_host_text(pb);
			NSInteger cc = pb.changeCount;
			if (cc != gLastChangeCount) {
				gLastChangeCount = cc;
				NSString *s = [pb stringForType:NSPasteboardTypeString];
				if (s.length > 0)
					push_guest_text(s);
			}
		}];
		[[NSRunLoop currentRunLoop] run];
	}
	return 0;
}
