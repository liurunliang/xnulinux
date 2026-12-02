// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnu-extdisk: Attach, detach, or query a hotplug external USB disk / image
 * on a running hosted macOS system via /dev/xnu-extdisk (fki-ko/fki_extdisk.c).
 *
 * Usage:
 *   xnu-extdisk attach [--ro] /dev/sdb    (or path/to/disk.img)
 *   xnu-extdisk detach
 *   xnu-extdisk status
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

#define XNU_EXTDISK_PATH_MAX	512

struct xnu_extdisk_attach {
	char path[XNU_EXTDISK_PATH_MAX];
	uint32_t readonly;
	uint32_t reserved;
};

struct xnu_extdisk_status {
	uint32_t present;
	uint32_t readonly;
	uint32_t generation;
	uint32_t reserved;
	uint64_t size;
	char path[XNU_EXTDISK_PATH_MAX];
};

#define XNU_EXTDISK_ATTACH	_IOW('D', 1, struct xnu_extdisk_attach)
#define XNU_EXTDISK_DETACH	_IO('D', 2)
#define XNU_EXTDISK_STATUS	_IOR('D', 3, struct xnu_extdisk_status)

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "Usage: %s attach [--ro] <path> | detach | status\n", argv[0]);
		return 2;
	}
	int fd = open("/dev/xnu-extdisk", O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "xnu-extdisk: cannot open /dev/xnu-extdisk: %s\n", strerror(errno));
		return 1;
	}
	if (strcmp(argv[1], "attach") == 0) {
		struct xnu_extdisk_attach req;
		memset(&req, 0, sizeof(req));
		int argi = 2;
		if (argi < argc && strcmp(argv[argi], "--ro") == 0) {
			req.readonly = 1;
			argi++;
		}
		if (argi >= argc) {
			fprintf(stderr, "Usage: %s attach [--ro] <path>\n", argv[0]);
			close(fd);
			return 2;
		}
		char resolved[PATH_MAX];
		const char *p = realpath(argv[argi], resolved);
		if (!p) p = argv[argi];
		if (strlen(p) >= sizeof(req.path)) {
			fprintf(stderr, "xnu-extdisk: path too long\n");
			close(fd);
			return 2;
		}
		strcpy(req.path, p);
		if (ioctl(fd, XNU_EXTDISK_ATTACH, &req) < 0) {
			fprintf(stderr, "xnu-extdisk: attach %s failed: %s\n", req.path, strerror(errno));
			close(fd);
			return 1;
		}
		printf("Attached %s%s -> XnuExtDisk (macOS will auto-mount within ~1s)\n",
		       req.path, req.readonly ? " (read-only)" : "");
	} else if (strcmp(argv[1], "detach") == 0) {
		if (ioctl(fd, XNU_EXTDISK_DETACH) < 0) {
			fprintf(stderr, "xnu-extdisk: detach failed: %s\n", strerror(errno));
			close(fd);
			return 1;
		}
		printf("Detached XnuExtDisk\n");
	} else if (strcmp(argv[1], "status") == 0) {
		struct xnu_extdisk_status st;
		memset(&st, 0, sizeof(st));
		if (ioctl(fd, XNU_EXTDISK_STATUS, &st) < 0) {
			fprintf(stderr, "xnu-extdisk: status failed: %s\n", strerror(errno));
			close(fd);
			return 1;
		}
		if (st.present) {
			printf("present=1 path=%s size=%llu (%llu MiB) ro=%u gen=%u\n",
			       st.path, (unsigned long long)st.size,
			       (unsigned long long)(st.size >> 20), st.readonly, st.generation);
		} else {
			printf("present=0 gen=%u\n", st.generation);
		}
	} else {
		fprintf(stderr, "Usage: %s attach [--ro] <path> | detach | status\n", argv[0]);
		close(fd);
		return 2;
	}
	close(fd);
	return 0;
}
