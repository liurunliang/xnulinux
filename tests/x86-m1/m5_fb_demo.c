// SPDX-License-Identifier: GPL-2.0-only
// Native macOS x86_64 userspace verification client for XnuFramebuffer (M5b).
// Opens XnuFramebuffer via IOKit kIOFBServerConnectType, maps kIOFBVRAMMemory (110)
// directly into Ring 3 via IOConnectMapMemory, reads the AppleDisplay EDID from
// IORegistry, and renders a live frame using Apple CoreGraphics directly into
// the host-visible framebuffer.

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/utsname.h>
#include <unistd.h>

/* Matches gpu/xnu-drm/xnudrm_proto.h (XnuDrm <-> xm2v-relay protocol). */
#define XNUDRM_MAGIC        0x4d52444eu
#define XNUDRM_CONNECT_TYPE 0x584e4452u /* 'XNDR' */
#define XNUDRM_IOCTL        3u

struct xnudrm_hdr {
	uint32_t magic;
	uint32_t op;
	uint32_t client;
	int32_t status;
	uint64_t arg0;
	uint64_t arg1;
	uint32_t payload_len;
	uint32_t pad;
};

static int test_drm_relay(void)
{
	io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
						       IOServiceMatching("XnuDrm"));
	if (!svc) {
		fprintf(stderr, "m5_fb_demo: XnuDrm service not found\n");
		return 10;
	}
	io_connect_t conn = IO_OBJECT_NULL;
	kern_return_t kr = IOServiceOpen(svc, mach_task_self(), XNUDRM_CONNECT_TYPE, &conn);
	if (kr != KERN_SUCCESS) {
		fprintf(stderr, "m5_fb_demo: XnuDrm IOServiceOpen('XNDR') failed: 0x%x\n", kr);
		IOObjectRelease(svc);
		return 11;
	}

	static const char msg[] = "XNULINUX_X86_XM2V_OK";
	const size_t msglen = sizeof(msg) - 1;
	uint8_t inbuf[sizeof(struct xnudrm_hdr) + 64];
	uint8_t outbuf[sizeof(struct xnudrm_hdr) + 64];
	memset(inbuf, 0, sizeof(inbuf));
	memset(outbuf, 0, sizeof(outbuf));

	struct xnudrm_hdr *ih = (struct xnudrm_hdr *)inbuf;
	ih->magic = XNUDRM_MAGIC;
	ih->op = XNUDRM_IOCTL;
	ih->arg0 = 1; /* xm2v-relay send */
	ih->payload_len = (uint32_t)msglen;
	memcpy(inbuf + sizeof(*ih), msg, msglen);

	uint64_t args[4] = {
		(uint64_t)(uintptr_t)inbuf,
		(uint64_t)(sizeof(*ih) + msglen),
		(uint64_t)(uintptr_t)outbuf,
		(uint64_t)sizeof(outbuf),
	};
	uint64_t outlen = 0;
	uint32_t outcnt = 1;
	kr = IOConnectCallScalarMethod(conn, 0, args, 4, &outlen, &outcnt);
	struct xnudrm_hdr *oh = (struct xnudrm_hdr *)outbuf;
	if (kr != KERN_SUCCESS || outlen < sizeof(*oh) || oh->status != 0) {
		fprintf(stderr, "m5_fb_demo: XnuDrm send failed: kr=0x%x outlen=%llu status=%d\n",
			kr, (unsigned long long)outlen, oh->status);
		IOServiceClose(conn);
		IOObjectRelease(svc);
		return 12;
	}

	char echoed[64];
	size_t got = 0;
	memset(echoed, 0, sizeof(echoed));
	for (int tries = 0; tries < 200 && got < msglen; tries++) {
		memset(inbuf, 0, sizeof(*ih));
		memset(outbuf, 0, sizeof(outbuf));
		ih->magic = XNUDRM_MAGIC;
		ih->op = XNUDRM_IOCTL;
		ih->arg0 = 2; /* xm2v-relay recv */
		ih->arg1 = (uint64_t)(sizeof(echoed) - 1 - got);
		args[0] = (uint64_t)(uintptr_t)inbuf;
		args[1] = (uint64_t)sizeof(*ih);
		args[2] = (uint64_t)(uintptr_t)outbuf;
		args[3] = (uint64_t)sizeof(outbuf);
		outlen = 0;
		outcnt = 1;
		kr = IOConnectCallScalarMethod(conn, 0, args, 4, &outlen, &outcnt);
		if (kr != KERN_SUCCESS || outlen < sizeof(*oh) || oh->status != 0) {
			fprintf(stderr, "m5_fb_demo: XnuDrm recv failed: kr=0x%x outlen=%llu status=%d\n",
				kr, (unsigned long long)outlen, oh->status);
			IOServiceClose(conn);
			IOObjectRelease(svc);
			return 13;
		}
		if (oh->payload_len > 0) {
			size_t take = oh->payload_len;
			if (got + take > sizeof(echoed) - 1)
				take = sizeof(echoed) - 1 - got;
			memcpy(echoed + got, outbuf + sizeof(*oh), take);
			got += take;
		} else {
			usleep(10000);
		}
	}

	IOServiceClose(conn);
	IOObjectRelease(svc);

	if (got != msglen || memcmp(echoed, msg, msglen) != 0) {
		fprintf(stderr, "m5_fb_demo: XnuDrm echo mismatch: got=%zu '%s'\n", got, echoed);
		return 14;
	}
	printf("M5B_DRM_RELAY_OK client_echo='%s' bytes=%zu\n", echoed, got);
	fflush(stdout);
	return 0;
}

static uint32_t read_u32_prop(io_service_t svc, CFStringRef key, uint32_t def)
{
	CFTypeRef ref = IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0);
	uint32_t val = def;
	if (ref) {
		if (CFGetTypeID(ref) == CFNumberGetTypeID())
			CFNumberGetValue((CFNumberRef)ref, kCFNumberSInt32Type, &val);
		CFRelease(ref);
	}
	return val;
}

static void read_edid_monitor_name(io_service_t svc, char *out, size_t cap)
{
	snprintf(out, cap, "n/a");
	CFTypeRef ref = IORegistryEntrySearchCFProperty(
		svc, kIOServicePlane, CFSTR("IODisplayEDID"),
		kCFAllocatorDefault, kIORegistryIterateRecursively);
	if (!ref)
		return;
	if (CFGetTypeID(ref) == CFDataGetTypeID()) {
		CFIndex len = CFDataGetLength((CFDataRef)ref);
		const uint8_t *b = CFDataGetBytePtr((CFDataRef)ref);
		for (int off = 54; off + 18 <= len && off <= 108; off += 18) {
			if (b[off] == 0 && b[off + 1] == 0 && b[off + 2] == 0 && b[off + 3] == 0xfc) {
				size_t j = 0;
				for (int k = 5; k < 18 && j + 1 < cap; k++) {
					if (b[off + k] == '\n' || b[off + k] == 0)
						break;
					out[j++] = (char)b[off + k];
				}
				while (j > 0 && out[j - 1] == ' ')
					j--;
				out[j] = 0;
				break;
			}
		}
	}
	CFRelease(ref);
}

static CGFontRef load_system_cgfont(const char **loaded_path)
{
	static const char *paths[] = {
		"/System/Library/Fonts/SFNS.ttf",
		"/System/Library/Fonts/SFNSMono.ttf",
		"/System/Library/Fonts/Helvetica.ttc",
		"/System/Library/Fonts/HelveticaNeue.ttc",
		"/System/Library/Fonts/Geneva.ttf",
		"/System/Library/Fonts/Monaco.ttf",
		"/System/Library/Fonts/Supplemental/Arial.ttf",
		NULL,
	};
	for (int i = 0; paths[i]; i++) {
		CGDataProviderRef prov = CGDataProviderCreateWithFilename(paths[i]);
		if (!prov)
			continue;
		CGFontRef gf = CGFontCreateWithDataProvider(prov);
		CGDataProviderRelease(prov);
		if (gf) {
			if (loaded_path)
				*loaded_path = paths[i];
			return gf;
		}
	}
	return NULL;
}

static void draw_rounded_rect(CGContextRef ctx, CGRect r, CGFloat rad)
{
	CGFloat x0 = CGRectGetMinX(r), y0 = CGRectGetMinY(r);
	CGFloat x1 = CGRectGetMaxX(r), y1 = CGRectGetMaxY(r);
	CGContextBeginPath(ctx);
	CGContextMoveToPoint(ctx, x0 + rad, y0);
	CGContextAddLineToPoint(ctx, x1 - rad, y0);
	CGContextAddArcToPoint(ctx, x1, y0, x1, y0 + rad, rad);
	CGContextAddLineToPoint(ctx, x1, y1 - rad);
	CGContextAddArcToPoint(ctx, x1, y1, x1 - rad, y1, rad);
	CGContextAddLineToPoint(ctx, x0 + rad, y1);
	CGContextAddArcToPoint(ctx, x0, y1, x0, y1 - rad, rad);
	CGContextAddLineToPoint(ctx, x0, y0 + rad);
	CGContextAddArcToPoint(ctx, x0, y0, x0 + rad, y0, rad);
	CGContextClosePath(ctx);
}

static void draw_text(CGContextRef ctx, CGFontRef gf, const char *utf8,
		      CGFloat x, CGFloat y, CGFloat size,
		      CGFloat r, CGFloat g, CGFloat b)
{
	if (!gf)
		return;
	CTFontRef font = CTFontCreateWithGraphicsFont(gf, size, NULL, NULL);
	if (!font)
		return;
	CFStringRef s = CFStringCreateWithCString(kCFAllocatorDefault, utf8, kCFStringEncodingUTF8);
	CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
	CGFloat comps[4] = { r, g, b, 1.0 };
	CGColorRef col = CGColorCreate(cs, comps);

	const void *keys[2] = { kCTFontAttributeName, kCTForegroundColorAttributeName };
	const void *vals[2] = { font, col };
	CFDictionaryRef attrs = CFDictionaryCreate(
		kCFAllocatorDefault, keys, vals, 2,
		&kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFAttributedStringRef astr = CFAttributedStringCreate(kCFAllocatorDefault, s, attrs);
	CTLineRef line = CTLineCreateWithAttributedString(astr);

	CGContextSetTextPosition(ctx, x, y);
	CTLineDraw(line, ctx);

	CFRelease(line);
	CFRelease(astr);
	CFRelease(attrs);
	CGColorRelease(col);
	CGColorSpaceRelease(cs);
	CFRelease(s);
	CFRelease(font);
}

int main(int argc, char **argv)
{
	int hold_sec = 3;
	int do_drm = 0;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--test-drm") == 0)
			do_drm = 1;
		else
			hold_sec = atoi(argv[i]);
	}
	if (hold_sec < 1)
		hold_sec = 1;

	io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
						       IOServiceMatching("XnuIntelFramebuffer"));
	if (!svc) {
		fprintf(stderr, "m5_fb_demo: XnuFramebuffer service not found\n");
		return 1;
	}

	io_connect_t conn = IO_OBJECT_NULL;
	kern_return_t kr = IOServiceOpen(svc, mach_task_self(), kIOFBServerConnectType, &conn);
	if (kr != KERN_SUCCESS) {
		fprintf(stderr, "m5_fb_demo: IOServiceOpen failed: 0x%x\n", kr);
		IOObjectRelease(svc);
		return 2;
	}

	/* kIOFBVRAMMemory (110) maps IOFramebuffer::getVRAMRange() into Ring 3. */
	const uint32_t kVRAMMemory = 110;
	mach_vm_address_t vram_addr = 0;
	mach_vm_size_t vram_size = 0;
	kr = IOConnectMapMemory(conn, kVRAMMemory, mach_task_self(),
				&vram_addr, &vram_size, kIOMapAnywhere);
	if (kr != KERN_SUCCESS || !vram_addr || !vram_size) {
		fprintf(stderr, "m5_fb_demo: IOConnectMapMemory failed: kr=0x%x addr=0x%llx size=0x%llx\n",
			kr, (unsigned long long)vram_addr, (unsigned long long)vram_size);
		IOServiceClose(conn);
		IOObjectRelease(svc);
		return 3;
	}

	uint32_t w = read_u32_prop(svc, CFSTR("IOFBWidth"), 1280);
	uint32_t h = read_u32_prop(svc, CFSTR("IOFBHeight"), 800);
	uint32_t bpr = w * 4;
	char edid_info[64];
	read_edid_monitor_name(svc, edid_info, sizeof(edid_info));
	printf("m5_fb_demo: mapped VRAM 0x%llx (%llu bytes) %ux%u edid='%s'\n",
	       (unsigned long long)vram_addr, (unsigned long long)vram_size, w, h, edid_info);
	fflush(stdout);

	CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
	CGContextRef ctx = CGBitmapContextCreate(
		(void *)(uintptr_t)vram_addr, w, h, 8, bpr, cs,
		kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst);
	if (!ctx) {
		fprintf(stderr, "m5_fb_demo: CGBitmapContextCreate failed\n");
		CGColorSpaceRelease(cs);
		IOConnectUnmapMemory(conn, kVRAMMemory, mach_task_self(), vram_addr);
		IOServiceClose(conn);
		IOObjectRelease(svc);
		return 4;
	}
	printf("m5_fb_demo: CGBitmapContext ready (%ux%u)\n", w, h);
	fflush(stdout);

	/* 1. Wallpaper gradient */
	CGFloat grad_cols[] = {
		0.07, 0.11, 0.22, 1.0,
		0.14, 0.26, 0.46, 1.0,
		0.08, 0.13, 0.25, 1.0,
	};
	CGFloat locs[] = { 0.0, 0.55, 1.0 };
	CGGradientRef grad = CGGradientCreateWithColorComponents(cs, grad_cols, locs, 3);
	CGContextDrawLinearGradient(ctx, grad, CGPointMake(0, h), CGPointMake(w, 0), 0);
	CGGradientRelease(grad);

	/* 2. Top macOS menu bar */
	CGContextSetRGBFillColor(ctx, 0.07, 0.09, 0.14, 0.90);
	CGContextFillRect(ctx, CGRectMake(0, h - 36, w, 36));

	/* 3. Centered macOS window card */
	CGFloat cw = w * 0.74, ch = h * 0.64;
	CGFloat cx = (w - cw) * 0.5, cy = (h - ch) * 0.5 - 12;
	CGRect card = CGRectMake(cx, cy, cw, ch);

	CGFloat sh_comps[4] = { 0.0, 0.0, 0.0, 0.55 };
	CGColorRef sh_col = CGColorCreate(cs, sh_comps);
	CGContextSaveGState(ctx);
	CGContextSetShadowWithColor(ctx, CGSizeMake(0, -10), 28, sh_col);
	draw_rounded_rect(ctx, card, 18);
	CGContextSetRGBFillColor(ctx, 0.11, 0.13, 0.18, 0.97);
	CGContextFillPath(ctx);
	CGContextRestoreGState(ctx);
	CGColorRelease(sh_col);

	draw_rounded_rect(ctx, card, 18);
	CGContextSetRGBStrokeColor(ctx, 0.36, 0.48, 0.70, 0.70);
	CGContextSetLineWidth(ctx, 1.5);
	CGContextStrokePath(ctx);

	/* Title bar divider & macOS traffic lights */
	CGFloat ty = cy + ch - 26;
	CGContextSetRGBStrokeColor(ctx, 0.25, 0.30, 0.40, 0.65);
	CGContextSetLineWidth(ctx, 1.0);
	CGContextMoveToPoint(ctx, cx, cy + ch - 48);
	CGContextAddLineToPoint(ctx, cx + cw, cy + ch - 48);
	CGContextStrokePath(ctx);

	CGFloat dots[3][3] = { { 1.0, 0.37, 0.34 }, { 1.0, 0.74, 0.18 }, { 0.15, 0.79, 0.25 } };
	for (int i = 0; i < 3; i++) {
		CGContextSetRGBFillColor(ctx, dots[i][0], dots[i][1], dots[i][2], 1.0);
		CGContextFillEllipseInRect(ctx, CGRectMake(cx + 22 + i * 24, ty - 7, 14, 14));
	}

	/* 4. Color calibration bar inside card bottom (verifies BGRA -> RGB channel order) */
	CGFloat sw_cols[6][3] = {
		{ 0.95, 0.25, 0.25 }, { 0.20, 0.82, 0.35 }, { 0.22, 0.52, 0.98 },
		{ 0.20, 0.85, 0.90 }, { 0.90, 0.32, 0.85 }, { 0.98, 0.82, 0.20 },
	};
	const char *sw_lbl[6] = { "R", "G", "B", "C", "M", "Y" };
	CGFloat sw_w = (cw - 72 - 5 * 10) / 6.0;
	for (int i = 0; i < 6; i++) {
		CGFloat sx = cx + 36 + i * (sw_w + 10);
		CGRect sr = CGRectMake(sx, cy + 36, sw_w, 48);
		draw_rounded_rect(ctx, sr, 8);
		CGContextSetRGBFillColor(ctx, sw_cols[i][0], sw_cols[i][1], sw_cols[i][2], 1.0);
		CGContextFillPath(ctx);
	}

	/* 5. Load system font directly from file (no fontd/cfprefsd XPC) and draw CoreText */
	const char *font_path = "none";
	CGFontRef gf = load_system_cgfont(&font_path);
	printf("m5_fb_demo: loaded CGFont from %s\n", font_path);
	fflush(stdout);

	struct utsname uts;
	memset(&uts, 0, sizeof(uts));
	uname(&uts);
	int ncpu = 0;
	size_t ncpu_sz = sizeof(ncpu);
	sysctlbyname("hw.ncpu", &ncpu, &ncpu_sz, NULL, 0);
	char osvers[64] = "unknown";
	size_t osvers_sz = sizeof(osvers);
	sysctlbyname("kern.osversion", osvers, &osvers_sz, NULL, 0);

	char line1[256], line2[256], line3[256], line4[256];
	snprintf(line1, sizeof(line1), "macOS 26.7.3 (Build %s) - Native Ring 0 / Ring 3 on Linux", osvers);
	snprintf(line2, sizeof(line2), "Kernel: %s %s (%s)   |   SMP: %d CPUs",
		 uts.sysname, uts.release, uts.machine, ncpu);
	snprintf(line3, sizeof(line3), "Display: XnuFramebuffer + IOGraphicsFamily (%ux%u @ 60 Hz, %llu KiB VRAM)",
		 w, h, (unsigned long long)(vram_size / 1024));
	snprintf(line4, sizeof(line4), "Monitor EDID: %s   |   Renderer: CoreGraphics + CoreText", edid_info);

	draw_text(ctx, gf, "xnulinux   macOS 26.7.3 (Tahoe)   Intel x86_64   Zero Hypervisor",
		  20, h - 24, 15, 0.94, 0.96, 1.0);
	draw_text(ctx, gf, "About This xnulinux x86_64 Mac", cx + 104, ty - 5, 15, 0.84, 0.89, 0.96);
	draw_text(ctx, gf, "xnulinux x86_64", cx + 36, cy + ch - 110, 40, 0.98, 0.99, 1.0);
	draw_text(ctx, gf, line1, cx + 36, cy + ch - 156, 19, 0.56, 0.85, 1.0);
	draw_text(ctx, gf, line2, cx + 36, cy + ch - 208, 17, 0.88, 0.91, 0.96);
	draw_text(ctx, gf, line3, cx + 36, cy + ch - 242, 17, 0.88, 0.91, 0.96);
	draw_text(ctx, gf, line4, cx + 36, cy + ch - 276, 17, 0.72, 0.95, 0.78);
	for (int i = 0; i < 6; i++) {
		CGFloat sx = cx + 36 + i * (sw_w + 10);
		draw_text(ctx, gf, sw_lbl[i], sx + sw_w * 0.5 - 6, cy + 53, 18, 0.08, 0.09, 0.12);
	}
	if (gf)
		CGFontRelease(gf);

	CGContextFlush(ctx);
	printf("M5B_RENDER_OK width=%u height=%u vram_bytes=%llu edid=%s font=%s\n",
	       w, h, (unsigned long long)vram_size, edid_info, font_path);
	fflush(stdout);

	int drm_rc = do_drm ? test_drm_relay() : 0;

	sleep((unsigned)hold_sec);

	CGContextRelease(ctx);
	CGColorSpaceRelease(cs);
	IOConnectUnmapMemory(conn, kVRAMMemory, mach_task_self(), vram_addr);
	IOServiceClose(conn);
	IOObjectRelease(svc);
	return drm_rc;
}
