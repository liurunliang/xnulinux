// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnu-extdisk: Attach, detach, or query multi-slot (0..7) hotplug external USB
 * disks / images on a running hosted macOS system via /dev/fki-bus (FKI v6).
 *
 * Usage:
 *   xnu-extdisk attach [--ro] [--slot N] <path>
 *   xnu-extdisk detach [--slot N]
 *   xnu-extdisk status [--slot N]
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "../../fki-ko/fki_bus_uapi.h"

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage:\n"
		"  %s attach [--ro] [--slot N] <path>\n"
		"  %s detach [--slot N]\n"
		"  %s status [--slot N]\n",
		prog, prog, prog);
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		usage(argv[0]);
		return 2;
	}
	int fd = open(FKI_BUS_DEV_PATH, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "xnu-extdisk: cannot open %s: %s\n",
			FKI_BUS_DEV_PATH, strerror(errno));
		return 1;
	}

	if (strcmp(argv[1], "attach") == 0) {
		struct fki_bus_uapi_extdisk_attach req;
		memset(&req, 0, sizeof(req));
		req.slot = FKI_BUS_AUTO_SLOT;
		int argi = 2;
		while (argi < argc) {
			if (strcmp(argv[argi], "--ro") == 0) {
				req.readonly = 1;
				argi++;
			} else if (strcmp(argv[argi], "--slot") == 0 && argi + 1 < argc) {
				req.slot = (uint32_t)strtoul(argv[argi + 1], NULL, 10);
				argi += 2;
			} else {
				break;
			}
		}
		if (argi >= argc) {
			usage(argv[0]);
			close(fd);
			return 2;
		}
		char resolved[PATH_MAX];
		const char *p = realpath(argv[argi], resolved);
		if (!p)
			p = argv[argi];
		if (strlen(p) >= sizeof(req.path)) {
			fprintf(stderr, "xnu-extdisk: path too long\n");
			close(fd);
			return 2;
		}
		strcpy(req.path, p);
		if (ioctl(fd, FKI_BUS_EXTDISK_ATTACH, &req) < 0) {
			fprintf(stderr, "xnu-extdisk: attach %s failed: %s\n",
				req.path, strerror(errno));
			close(fd);
			return 1;
		}
		printf("Attached %s%s -> XnuExtDisk[%u] (%llu MiB, gen=%u)\n",
		       req.path, req.readonly ? " (read-only)" : "",
		       req.slot, (unsigned long long)(req.size >> 20), req.generation);
	} else if (strcmp(argv[1], "detach") == 0) {
		int want = -1;
		if (argc >= 4 && strcmp(argv[2], "--slot") == 0)
			want = atoi(argv[3]);
		else if (argc == 3)
			want = atoi(argv[2]);

		__u32 first = (want >= 0) ? (__u32)want : 0U;
		__u32 last = (want >= 0) ? (__u32)want : (FKI_BUS_UAPI_EXTDISKS - 1U);
		if (first >= FKI_BUS_UAPI_EXTDISKS) {
			fprintf(stderr, "xnu-extdisk: invalid slot %u\n", first);
			close(fd);
			return 2;
		}
		for (__u32 s = first; s <= last; s++) {
			if (want < 0) {
				struct fki_bus_uapi_extdisk_status st = { .slot = s };
				if (ioctl(fd, FKI_BUS_EXTDISK_STATUS, &st) < 0 || !st.present)
					continue;
			}
			if (ioctl(fd, FKI_BUS_EXTDISK_DETACH, &s) < 0) {
				fprintf(stderr, "xnu-extdisk: detach slot %u failed: %s\n",
					s, strerror(errno));
				close(fd);
				return 1;
			}
			printf("Detached XnuExtDisk[%u]\n", s);
		}
	} else if (strcmp(argv[1], "status") == 0) {
		int want = -1;
		if (argc >= 4 && strcmp(argv[2], "--slot") == 0)
			want = atoi(argv[3]);
		__u32 first = (want >= 0) ? (__u32)want : 0U;
		__u32 last = (want >= 0) ? (__u32)want : (FKI_BUS_UAPI_EXTDISKS - 1U);
		int shown = 0;
		for (__u32 s = first; s <= last && s < FKI_BUS_UAPI_EXTDISKS; s++) {
			struct fki_bus_uapi_extdisk_status st = { .slot = s };
			if (ioctl(fd, FKI_BUS_EXTDISK_STATUS, &st) < 0)
				continue;
			if (st.present || want >= 0) {
				printf("slot=%u present=%u path=%s size=%llu (%llu MiB) ro=%u gen=%u ejected=%u\n",
				       s, st.present, st.present ? st.path : "-",
				       (unsigned long long)st.size,
				       (unsigned long long)(st.size >> 20),
				       st.readonly, st.generation, st.ejected);
				shown++;
			}
		}
		if (!shown)
			printf("present=0\n");
	} else {
		usage(argv[0]);
		close(fd);
		return 2;
	}
	close(fd);
	return 0;
}
