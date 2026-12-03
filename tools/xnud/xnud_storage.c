// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnud_storage.c: External USB storage hotplug controller for xnud.
 *
 * Bridges NETLINK_KOBJECT_UEVENT block add/remove events and manual ctl
 * commands onto /dev/xnu-extdisk (fki-ko/fki_extdisk.c), with multi-layer
 * host-disk safety checks (USB transport required, never attaches mounted,
 * swap, root, /boot, or macOS ROOTFS backing disks), multi-disk queuing,
 * and Finder Eject tracking.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include "xnud.h"

#define XNU_EXTDISK_PATH_MAX 512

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

#define XNU_EXTDISK_ATTACH _IOW('D', 1, struct xnu_extdisk_attach)
#define XNU_EXTDISK_DETACH _IO('D', 2)
#define XNU_EXTDISK_STATUS _IOR('D', 3, struct xnu_extdisk_status)

#define MAX_USB_DISKS 16

struct usb_disk_entry {
	char devname[64];     /* e.g. "sdc" */
	char devpath[128];    /* e.g. "/dev/sdc" */
	bool user_ejected;    /* ejected in macOS Finder; do not re-attach until replugged */
	bool active;
};

struct xnud_storage {
	char extdisk_dev[128];
	bool auto_usb;
	dev_t excl_root;
	dev_t excl_boot;
	dev_t excl_rootfs;
	struct usb_disk_entry disks[MAX_USB_DISKS];
	int ndisks;
	bool manual_active;
	uint32_t active_gen;
};

static bool read_line_file(const char *path, char *buf, size_t cap)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	ssize_t n = read(fd, buf, cap - 1);
	close(fd);
	if (n <= 0)
		return false;
	buf[n] = '\0';
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
		buf[--n] = '\0';
	return true;
}

static bool parse_dev_majmin(const char *path, dev_t *out)
{
	char buf[32];
	if (!read_line_file(path, buf, sizeof(buf)))
		return false;
	unsigned int maj = 0, min = 0;
	if (sscanf(buf, "%u:%u", &maj, &min) != 2)
		return false;
	*out = makedev(maj, min);
	return true;
}

static bool dev_matches_excluded(dev_t d, dev_t excl_root, dev_t excl_boot, dev_t excl_rootfs)
{
	if (!d)
		return false;
	return (excl_root && d == excl_root) ||
	       (excl_boot && d == excl_boot) ||
	       (excl_rootfs && d == excl_rootfs);
}

static bool token_matches_disk(const char *dev_col, const char *devname)
{
	if (strncmp(dev_col, "/dev/", 5) != 0)
		return false;
	const char *rest = dev_col + 5;
	size_t nlen = strlen(devname);
	if (strncmp(rest, devname, nlen) != 0)
		return false;
	char next = rest[nlen];
	/* Match whole disk (/dev/sdc) or its partitions (/dev/sdc1, /dev/mmcblk0p1). */
	return next == '\0' || isdigit((unsigned char)next) || next == 'p';
}

static bool disk_listed_in_table(const char *table_path, const char *devname)
{
	if (!table_path)
		return false;
	FILE *f = fopen(table_path, "re");
	if (!f)
		return false;
	char line[1024];
	bool found = false;
	while (fgets(line, sizeof(line), f)) {
		char col0[256];
		if (sscanf(line, "%255s", col0) == 1 && token_matches_disk(col0, devname)) {
			found = true;
			break;
		}
	}
	fclose(f);
	return found;
}

static bool disk_is_virtual_or_optical(const char *devname)
{
	static const char *const deny[] = {
		"loop", "ram", "zram", "dm-", "md", "sr", "nbd", "fd", NULL
	};
	for (int i = 0; deny[i]; i++) {
		if (strncmp(devname, deny[i], strlen(deny[i])) == 0)
			return true;
	}
	return false;
}

bool xnud_storage_is_safe_usb_disk_paths(const char *devname, const char *sys_block_dir,
					 const char *proc_mounts, const char *proc_swaps,
					 dev_t excl_root, dev_t excl_boot, dev_t excl_rootfs)
{
	if (!devname || !devname[0] || !sys_block_dir)
		return false;
	if (strchr(devname, '/') || strstr(devname, ".."))
		return false;
	if (disk_is_virtual_or_optical(devname))
		return false;

	char block_path[PATH_MAX];
	char resolved[PATH_MAX];
	snprintf(block_path, sizeof(block_path), "%s/%s", sys_block_dir, devname);

	bool on_usb = false;
	if (realpath(block_path, resolved) && strstr(resolved, "/usb") != NULL)
		on_usb = true;
	if (!on_usb) {
		char dev_link[PATH_MAX];
		snprintf(dev_link, sizeof(dev_link), "%s/%s/device", sys_block_dir, devname);
		if (realpath(dev_link, resolved) && strstr(resolved, "/usb") != NULL)
			on_usb = true;
	}
	if (!on_usb)
		return false;

	/* Require non-empty media (>= 8192 bytes, matching fki_extdisk.c). */
	char size_path[PATH_MAX], size_buf[64];
	snprintf(size_path, sizeof(size_path), "%s/%s/size", sys_block_dir, devname);
	if (!read_line_file(size_path, size_buf, sizeof(size_buf)))
		return false;
	unsigned long long sectors = strtoull(size_buf, NULL, 10);
	if (sectors < 16ULL)
		return false;

	/* Never touch a disk whose whole device or any partition backs /, /boot, or ROOTFS. */
	char dev_attr[PATH_MAX];
	dev_t disk_dev = 0;
	snprintf(dev_attr, sizeof(dev_attr), "%s/%s/dev", sys_block_dir, devname);
	if (parse_dev_majmin(dev_attr, &disk_dev) &&
	    dev_matches_excluded(disk_dev, excl_root, excl_boot, excl_rootfs))
		return false;

	DIR *d = opendir(block_path);
	if (d) {
		size_t nlen = strlen(devname);
		struct dirent *de;
		bool excluded = false;
		while ((de = readdir(d)) != NULL) {
			if (strncmp(de->d_name, devname, nlen) != 0 || de->d_name[nlen] == '\0')
				continue;
			char pdev_attr[PATH_MAX];
			dev_t part_dev = 0;
			int pn = snprintf(pdev_attr, sizeof(pdev_attr), "%s/%s/dev",
					  block_path, de->d_name);
			if (pn > 0 && (size_t)pn < sizeof(pdev_attr) &&
			    parse_dev_majmin(pdev_attr, &part_dev) &&
			    dev_matches_excluded(part_dev, excl_root, excl_boot, excl_rootfs)) {
				excluded = true;
				break;
			}
		}
		closedir(d);
		if (excluded)
			return false;
	}

	/* Never touch a disk with any mounted partition or active swap area on Linux. */
	if (disk_listed_in_table(proc_mounts, devname))
		return false;
	if (disk_listed_in_table(proc_swaps, devname))
		return false;

	return true;
}

static int extdisk_ioctl_status(const struct xnud_storage *st, struct xnu_extdisk_status *out)
{
	memset(out, 0, sizeof(*out));
	int fd = open(st->extdisk_dev, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	int r = ioctl(fd, XNU_EXTDISK_STATUS, out) < 0 ? -errno : 0;
	close(fd);
	return r;
}

static int extdisk_ioctl_attach(const struct xnud_storage *st, const char *path, bool ro)
{
	struct xnu_extdisk_attach req;
	memset(&req, 0, sizeof(req));
	if (strlen(path) >= sizeof(req.path))
		return -ENAMETOOLONG;
	strcpy(req.path, path);
	req.readonly = ro ? 1U : 0U;

	int fd = open(st->extdisk_dev, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	int r = ioctl(fd, XNU_EXTDISK_ATTACH, &req) < 0 ? -errno : 0;
	close(fd);
	return r;
}

static int extdisk_ioctl_detach(const struct xnud_storage *st)
{
	int fd = open(st->extdisk_dev, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	int r = ioctl(fd, XNU_EXTDISK_DETACH) < 0 ? -errno : 0;
	close(fd);
	return r;
}

static int find_disk_index(const struct xnud_storage *st, const char *devname)
{
	for (int i = 0; i < st->ndisks; i++) {
		if (strcmp(st->disks[i].devname, devname) == 0)
			return i;
	}
	return -1;
}

static void promote_next_usb_disk(struct xnud_storage *st)
{
	if (!st->auto_usb || st->manual_active)
		return;

	struct xnu_extdisk_status cur;
	if (extdisk_ioctl_status(st, &cur) == 0 && cur.present)
		return;

	for (int i = 0; i < st->ndisks; i++) {
		struct usb_disk_entry *e = &st->disks[i];
		if (e->active || e->user_ejected)
			continue;
		if (!xnud_storage_is_safe_usb_disk_paths(e->devname, "/sys/block",
							 "/proc/mounts", "/proc/swaps",
							 st->excl_root, st->excl_boot,
							 st->excl_rootfs)) {
			continue;
		}
		int r = extdisk_ioctl_attach(st, e->devpath, false);
		if (r == 0) {
			e->active = true;
			if (extdisk_ioctl_status(st, &cur) == 0)
				st->active_gen = cur.generation;
			xnud_log("storage", "auto-attached USB disk %s -> XnuExtDisk", e->devpath);
			return;
		}
		xnud_log("storage", "could not attach USB disk %s: %s", e->devpath, strerror(-r));
	}
}

static void add_usb_disk(struct xnud_storage *st, const char *devname)
{
	if (!st->auto_usb)
		return;
	if (!xnud_storage_is_safe_usb_disk_paths(devname, "/sys/block",
						 "/proc/mounts", "/proc/swaps",
						 st->excl_root, st->excl_boot, st->excl_rootfs))
		return;

	int idx = find_disk_index(st, devname);
	if (idx >= 0) {
		st->disks[idx].user_ejected = false;
	} else if (st->ndisks < MAX_USB_DISKS) {
		struct usb_disk_entry *e = &st->disks[st->ndisks++];
		memset(e, 0, sizeof(*e));
		snprintf(e->devname, sizeof(e->devname), "%s", devname);
		snprintf(e->devpath, sizeof(e->devpath), "/dev/%s", devname);
	}
	promote_next_usb_disk(st);
}

static void remove_usb_disk(struct xnud_storage *st, const char *devname)
{
	int idx = find_disk_index(st, devname);
	if (idx < 0)
		return;

	bool was_active = st->disks[idx].active;
	char devpath[128];
	snprintf(devpath, sizeof(devpath), "%s", st->disks[idx].devpath);

	for (int i = idx; i + 1 < st->ndisks; i++)
		st->disks[i] = st->disks[i + 1];
	st->ndisks--;

	if (was_active) {
		struct xnu_extdisk_status cur;
		if (extdisk_ioctl_status(st, &cur) == 0 && cur.present &&
		    strcmp(cur.path, devpath) == 0) {
			(void)extdisk_ioctl_detach(st);
		}
		xnud_log("storage", "USB disk %s unplugged, detached XnuExtDisk", devpath);
		promote_next_usb_disk(st);
	}
}

struct xnud_storage *xnud_storage_create(const struct xnud_config *cfg)
{
	struct xnud_storage *st = calloc(1, sizeof(*st));
	if (!st)
		return NULL;
	snprintf(st->extdisk_dev, sizeof(st->extdisk_dev), "%s",
		 (cfg && cfg->extdisk_dev) ? cfg->extdisk_dev : "/dev/xnu-extdisk");
	st->auto_usb = cfg ? cfg->auto_usb_disk : true;

	struct stat sb;
	if (stat("/", &sb) == 0)
		st->excl_root = sb.st_dev;
	if (stat("/boot", &sb) == 0)
		st->excl_boot = sb.st_dev;
	if (cfg && cfg->rootfs_path && cfg->rootfs_path[0] && stat(cfg->rootfs_path, &sb) == 0)
		st->excl_rootfs = sb.st_dev;

	return st;
}

void xnud_storage_destroy(struct xnud_storage *st)
{
	free(st);
}

void xnud_storage_initial_scan(struct xnud_storage *st)
{
	if (!st || !st->auto_usb)
		return;
	DIR *d = opendir("/sys/block");
	if (!d)
		return;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		add_usb_disk(st, de->d_name);
	}
	closedir(d);
}

void xnud_storage_on_uevent(struct xnud_storage *st, const struct xnud_uevent *ev)
{
	if (!st || !ev || strcmp(ev->subsystem, "block") != 0)
		return;
	if (ev->devtype[0] && strcmp(ev->devtype, "disk") != 0)
		return;
	if (!ev->devname[0])
		return;

	const char *name = ev->devname;
	if (strncmp(name, "/dev/", 5) == 0)
		name += 5;

	if (strcmp(ev->action, "add") == 0 || strcmp(ev->action, "change") == 0)
		add_usb_disk(st, name);
	else if (strcmp(ev->action, "remove") == 0)
		remove_usb_disk(st, name);
}

void xnud_storage_on_timer(struct xnud_storage *st)
{
	if (!st)
		return;
	int active_idx = -1;
	for (int i = 0; i < st->ndisks; i++) {
		if (st->disks[i].active) {
			active_idx = i;
			break;
		}
	}
	if (active_idx < 0 && !st->manual_active)
		return;

	struct xnu_extdisk_status cur;
	if (extdisk_ioctl_status(st, &cur) != 0)
		return;
	if (!cur.present) {
		if (st->manual_active) {
			st->manual_active = false;
			xnud_log("storage", "manual external disk ejected by macOS");
		}
		if (active_idx >= 0) {
			st->disks[active_idx].active = false;
			st->disks[active_idx].user_ejected = true;
			xnud_log("storage", "USB disk %s ejected by macOS Finder",
				 st->disks[active_idx].devpath);
		}
		promote_next_usb_disk(st);
	}
}

bool xnud_storage_has_active_usb(const struct xnud_storage *st)
{
	if (!st)
		return false;
	if (st->manual_active)
		return true;
	for (int i = 0; i < st->ndisks; i++) {
		if (st->disks[i].active)
			return true;
	}
	return false;
}

int xnud_storage_attach_manual(struct xnud_storage *st, const char *path, bool ro,
			       char *errbuf, size_t errcap)
{
	if (!st || !path || !path[0]) {
		snprintf(errbuf, errcap, "missing disk path");
		return -EINVAL;
	}
	char resolved[PATH_MAX];
	const char *p = realpath(path, resolved);
	if (!p)
		p = path;
	int r = extdisk_ioctl_attach(st, p, ro);
	if (r < 0) {
		snprintf(errbuf, errcap, "attach %s failed: %s", p, strerror(-r));
		return r;
	}
	for (int i = 0; i < st->ndisks; i++)
		st->disks[i].active = false;
	st->manual_active = true;
	xnud_log("storage", "manually attached %s%s", p, ro ? " (ro)" : "");
	return 0;
}

int xnud_storage_detach_manual(struct xnud_storage *st, char *errbuf, size_t errcap)
{
	if (!st)
		return -EINVAL;
	int r = extdisk_ioctl_detach(st);
	if (r < 0) {
		snprintf(errbuf, errcap, "detach failed: %s", strerror(-r));
		return r;
	}
	st->manual_active = false;
	for (int i = 0; i < st->ndisks; i++) {
		if (st->disks[i].active) {
			st->disks[i].active = false;
			st->disks[i].user_ejected = true;
		}
	}
	xnud_log("storage", "detached XnuExtDisk");
	return 0;
}

void xnud_storage_format_status(struct xnud_storage *st, char *buf, size_t cap)
{
	if (!st) {
		snprintf(buf, cap, "disabled");
		return;
	}
	struct xnu_extdisk_status cur;
	if (extdisk_ioctl_status(st, &cur) == 0 && cur.present) {
		snprintf(buf, cap, "auto_usb=%d present=1 path=%s size_mib=%llu ro=%u gen=%u queued_usb=%d",
			 st->auto_usb ? 1 : 0, cur.path,
			 (unsigned long long)(cur.size >> 20), cur.readonly,
			 cur.generation, st->ndisks);
	} else {
		snprintf(buf, cap, "auto_usb=%d present=0 queued_usb=%d",
			 st->auto_usb ? 1 : 0, st->ndisks);
	}
}
