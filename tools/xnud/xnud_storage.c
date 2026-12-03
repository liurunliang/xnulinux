// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnud_storage.c: Multi-slot (0..7) external USB storage hotplug controller
 * for xnud over /dev/fki-bus (FKI v6).
 *
 * Bridges NETLINK_KOBJECT_UEVENT block add/remove events and manual ctl
 * commands onto FKI-Bus extdisk slots 0..7 with multi-layer host-disk safety
 * checks (USB transport required, never attaches mounted, swap, root, /boot,
 * or macOS ROOTFS backing disks) and instant event-driven Finder Eject sync.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include "../../fki-ko/fki_bus_uapi.h"
#include "xnud.h"

#define MAX_USB_DISKS 16

struct usb_disk_entry {
	char devname[64];     /* e.g. "sdc" */
	char devpath[128];    /* e.g. "/dev/sdc" */
	bool user_ejected;    /* ejected in macOS Finder; do not re-attach until replugged */
	int slot;             /* 0..7 when attached, -1 when queued */
};

struct xnud_storage {
	pthread_mutex_t mu;
	char bus_dev[128];
	bool auto_usb;
	dev_t excl_root;
	dev_t excl_boot;
	dev_t excl_rootfs;
	struct usb_disk_entry disks[MAX_USB_DISKS];
	int ndisks;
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

	char size_path[PATH_MAX], size_buf[64];
	snprintf(size_path, sizeof(size_path), "%s/%s/size", sys_block_dir, devname);
	if (!read_line_file(size_path, size_buf, sizeof(size_buf)))
		return false;
	unsigned long long sectors = strtoull(size_buf, NULL, 10);
	if (sectors < 16ULL)
		return false;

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

	if (disk_listed_in_table(proc_mounts, devname))
		return false;
	if (disk_listed_in_table(proc_swaps, devname))
		return false;

	return true;
}

static int bus_extdisk_status(const struct xnud_storage *st, uint32_t slot,
			      struct fki_bus_uapi_extdisk_status *out)
{
	memset(out, 0, sizeof(*out));
	out->slot = slot;
	int fd = open(st->bus_dev, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	int r = ioctl(fd, FKI_BUS_EXTDISK_STATUS, out) < 0 ? -errno : 0;
	close(fd);
	return r;
}

static void normalize_sysfs_string(char *s)
{
	size_t r = 0, w = 0;
	bool prev_sp = true;
	while (s[r]) {
		unsigned char c = (unsigned char)s[r++];
		if (c < 0x20 || c == 0x7f)
			c = ' ';
		if (c == ' ') {
			if (!prev_sp) {
				s[w++] = ' ';
				prev_sp = true;
			}
		} else {
			s[w++] = (char)c;
			prev_sp = false;
		}
	}
	if (w > 0 && s[w - 1] == ' ')
		w--;
	s[w] = '\0';
}

void xnud_storage_probe_name_paths(const char *sys_block_dir, const char *devname,
				   char *vendor, size_t vcap, char *model, size_t mcap)
{
	if (vendor && vcap)
		vendor[0] = '\0';
	if (model && mcap)
		model[0] = '\0';
	if (!sys_block_dir || !devname || !devname[0] || strchr(devname, '/') || strstr(devname, ".."))
		return;

	char p[PATH_MAX], tmp[64];
	if (vendor && vcap) {
		int pn = snprintf(p, sizeof(p), "%s/%s/device/vendor", sys_block_dir, devname);
		if (pn > 0 && (size_t)pn < sizeof(p) && read_line_file(p, tmp, sizeof(tmp))) {
			normalize_sysfs_string(tmp);
			snprintf(vendor, vcap, "%.*s", (int)(vcap - 1), tmp);
		}
	}
	if (model && mcap) {
		int pn = snprintf(p, sizeof(p), "%s/%s/device/model", sys_block_dir, devname);
		if (pn > 0 && (size_t)pn < sizeof(p) && read_line_file(p, tmp, sizeof(tmp))) {
			normalize_sysfs_string(tmp);
			snprintf(model, mcap, "%.*s", (int)(mcap - 1), tmp);
		}
	}
}

static int bus_extdisk_attach(const struct xnud_storage *st, uint32_t want_slot,
			      const char *path, bool ro, uint32_t *slot_out)
{
	struct fki_bus_uapi_extdisk_attach req;
	memset(&req, 0, sizeof(req));
	if (strlen(path) >= sizeof(req.path))
		return -ENAMETOOLONG;
	req.slot = want_slot;
	req.readonly = ro ? 1U : 0U;
	strcpy(req.path, path);
	if (strncmp(path, "/dev/", 5) == 0 && !strchr(path + 5, '/')) {
		xnud_storage_probe_name_paths("/sys/block", path + 5,
					      req.vendor, sizeof(req.vendor),
					      req.model, sizeof(req.model));
	}

	int fd = open(st->bus_dev, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	int r = ioctl(fd, FKI_BUS_EXTDISK_ATTACH, &req) < 0 ? -errno : 0;
	close(fd);
	if (r == 0 && slot_out)
		*slot_out = req.slot;
	return r;
}

static int bus_extdisk_detach(const struct xnud_storage *st, uint32_t slot)
{
	int fd = open(st->bus_dev, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	__u32 s = slot;
	int r = ioctl(fd, FKI_BUS_EXTDISK_DETACH, &s) < 0 ? -errno : 0;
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

static void promote_queued_usb_disks(struct xnud_storage *st)
{
	if (!st || !st->auto_usb)
		return;
	for (int i = 0; i < st->ndisks; i++) {
		struct usb_disk_entry *e = &st->disks[i];
		if (e->slot >= 0 || e->user_ejected)
			continue;
		if (!xnud_storage_is_safe_usb_disk_paths(e->devname, "/sys/block",
							 "/proc/mounts", "/proc/swaps",
							 st->excl_root, st->excl_boot,
							 st->excl_rootfs))
			continue;
		uint32_t assigned = 0;
		int r = bus_extdisk_attach(st, FKI_BUS_AUTO_SLOT, e->devpath, false, &assigned);
		if (r == 0) {
			e->slot = (int)assigned;
			xnud_log("storage", "auto-attached USB disk %s -> XnuExtDisk[%u]",
				 e->devpath, assigned);
		} else if (r == -ENOSPC) {
			break; /* all 8 FKI-Bus extdisk slots occupied */
		} else {
			xnud_log("storage", "could not attach USB disk %s: %s",
				 e->devpath, strerror(-r));
		}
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
		e->slot = -1;
	}
	promote_queued_usb_disks(st);
}

static void remove_usb_disk(struct xnud_storage *st, const char *devname)
{
	int idx = find_disk_index(st, devname);
	if (idx < 0)
		return;

	int slot = st->disks[idx].slot;
	char devpath[128];
	snprintf(devpath, sizeof(devpath), "%s", st->disks[idx].devpath);

	for (int i = idx; i + 1 < st->ndisks; i++)
		st->disks[i] = st->disks[i + 1];
	st->ndisks--;

	if (slot >= 0) {
		struct fki_bus_uapi_extdisk_status cur;
		if (bus_extdisk_status(st, (uint32_t)slot, &cur) == 0 && cur.present &&
		    strcmp(cur.path, devpath) == 0) {
			(void)bus_extdisk_detach(st, (uint32_t)slot);
		}
		xnud_log("storage", "USB disk %s unplugged, detached XnuExtDisk[%d]", devpath, slot);
		promote_queued_usb_disks(st);
	}
}

struct xnud_storage *xnud_storage_create(const struct xnud_config *cfg)
{
	struct xnud_storage *st = calloc(1, sizeof(*st));
	if (!st)
		return NULL;
	pthread_mutex_init(&st->mu, NULL);
	snprintf(st->bus_dev, sizeof(st->bus_dev), "%s",
		 (cfg && cfg->bus_dev_path) ? cfg->bus_dev_path : FKI_BUS_DEV_PATH);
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
	if (!st)
		return;
	pthread_mutex_destroy(&st->mu);
	free(st);
}

void xnud_storage_initial_scan(struct xnud_storage *st)
{
	if (!st || !st->auto_usb)
		return;
	pthread_mutex_lock(&st->mu);
	DIR *d = opendir("/sys/block");
	if (d) {
		struct dirent *de;
		while ((de = readdir(d)) != NULL) {
			if (de->d_name[0] == '.')
				continue;
			add_usb_disk(st, de->d_name);
		}
		closedir(d);
	}
	pthread_mutex_unlock(&st->mu);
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

	pthread_mutex_lock(&st->mu);
	if (strcmp(ev->action, "add") == 0 || strcmp(ev->action, "change") == 0)
		add_usb_disk(st, name);
	else if (strcmp(ev->action, "remove") == 0)
		remove_usb_disk(st, name);
	pthread_mutex_unlock(&st->mu);
}

void xnud_storage_on_bus_event(struct xnud_storage *st)
{
	if (!st)
		return;
	pthread_mutex_lock(&st->mu);
	bool any_freed = false;
	for (int i = 0; i < st->ndisks; i++) {
		struct usb_disk_entry *e = &st->disks[i];
		if (e->slot < 0)
			continue;
		struct fki_bus_uapi_extdisk_status cur;
		if (bus_extdisk_status(st, (uint32_t)e->slot, &cur) == 0 && !cur.present) {
			xnud_log("storage", "USB disk %s (slot %d) ejected by macOS Finder",
				 e->devpath, e->slot);
			e->slot = -1;
			e->user_ejected = true;
			any_freed = true;
		}
	}
	if (any_freed)
		promote_queued_usb_disks(st);
	pthread_mutex_unlock(&st->mu);
}

int xnud_storage_attach_manual(struct xnud_storage *st, const char *path, bool ro,
			       uint32_t *slot_out, char *errbuf, size_t errcap)
{
	if (!st || !path || !path[0]) {
		snprintf(errbuf, errcap, "missing disk path");
		return -EINVAL;
	}
	char resolved[PATH_MAX];
	const char *p = realpath(path, resolved);
	if (!p)
		p = path;
	pthread_mutex_lock(&st->mu);
	uint32_t assigned = 0;
	int r = bus_extdisk_attach(st, FKI_BUS_AUTO_SLOT, p, ro, &assigned);
	pthread_mutex_unlock(&st->mu);
	if (r < 0) {
		snprintf(errbuf, errcap, "attach %s failed: %s", p, strerror(-r));
		return r;
	}
	if (slot_out)
		*slot_out = assigned;
	xnud_log("storage", "manually attached %s%s -> XnuExtDisk[%u]",
		 p, ro ? " (ro)" : "", assigned);
	return 0;
}

int xnud_storage_detach_manual(struct xnud_storage *st, int slot, char *errbuf, size_t errcap)
{
	if (!st)
		return -EINVAL;
	if (slot >= (int)FKI_BUS_UAPI_EXTDISKS) {
		snprintf(errbuf, errcap, "invalid slot %d (must be 0..%u)",
			 slot, FKI_BUS_UAPI_EXTDISKS - 1U);
		return -EINVAL;
	}

	pthread_mutex_lock(&st->mu);
	uint32_t first = (slot >= 0) ? (uint32_t)slot : 0U;
	uint32_t last = (slot >= 0) ? (uint32_t)slot : (FKI_BUS_UAPI_EXTDISKS - 1U);
	for (uint32_t s = first; s <= last; s++) {
		struct fki_bus_uapi_extdisk_status cur;
		if (slot < 0 && (bus_extdisk_status(st, s, &cur) != 0 || !cur.present))
			continue;
		int r = bus_extdisk_detach(st, s);
		if (r < 0) {
			pthread_mutex_unlock(&st->mu);
			snprintf(errbuf, errcap, "detach slot %u failed: %s", s, strerror(-r));
			return r;
		}
		for (int i = 0; i < st->ndisks; i++) {
			if (st->disks[i].slot == (int)s) {
				st->disks[i].slot = -1;
				st->disks[i].user_ejected = true;
			}
		}
		xnud_log("storage", "detached XnuExtDisk[%u]", s);
	}
	pthread_mutex_unlock(&st->mu);
	return 0;
}

int xnud_storage_list_attached(struct xnud_storage *st, struct xnud_disk_info *out, size_t max_out)
{
	if (!st || !out || !max_out)
		return 0;
	pthread_mutex_lock(&st->mu);
	size_t n = 0;
	for (uint32_t s = 0; s < FKI_BUS_UAPI_EXTDISKS && n < max_out; s++) {
		struct fki_bus_uapi_extdisk_status cur;
		if (bus_extdisk_status(st, s, &cur) == 0 && cur.present) {
			struct xnud_disk_info *d = &out[n++];
			memset(d, 0, sizeof(*d));
			d->slot = s;
			d->size_mb = cur.size >> 20;
			d->readonly = cur.readonly != 0;
			snprintf(d->path, sizeof(d->path), "%.*s",
				 (int)(sizeof(d->path) - 1), cur.path);
			snprintf(d->vendor, sizeof(d->vendor), "%.*s",
				 (int)(sizeof(d->vendor) - 1), cur.vendor);
			snprintf(d->model, sizeof(d->model), "%.*s",
				 (int)(sizeof(d->model) - 1), cur.model);
		}
	}
	pthread_mutex_unlock(&st->mu);
	return (int)n;
}

void xnud_storage_format_status(struct xnud_storage *st, char *buf, size_t cap)
{
	if (!st) {
		snprintf(buf, cap, "disabled");
		return;
	}
	char slots_desc[384];
	size_t off = 0;
	int active = 0;
	slots_desc[0] = '\0';

	pthread_mutex_lock(&st->mu);
	for (uint32_t s = 0; s < FKI_BUS_UAPI_EXTDISKS; s++) {
		struct fki_bus_uapi_extdisk_status cur;
		if (bus_extdisk_status(st, s, &cur) == 0 && cur.present) {
			active++;
			int n = snprintf(slots_desc + off, sizeof(slots_desc) - off,
					 "%s%u:%s(%lluMiB,%s,g%u)",
					 off ? " " : "", s, cur.path,
					 (unsigned long long)(cur.size >> 20),
					 cur.readonly ? "ro" : "rw", cur.generation);
			if (n > 0 && (size_t)n < sizeof(slots_desc) - off)
				off += (size_t)n;
		}
	}
	int ndisks = st->ndisks;
	bool auto_usb = st->auto_usb;
	pthread_mutex_unlock(&st->mu);

	if (active > 0) {
		snprintf(buf, cap, "auto_usb=%d present=%d slots=[%s] queued_usb=%d",
			 auto_usb ? 1 : 0, active, slots_desc, ndisks);
	} else {
		snprintf(buf, cap, "auto_usb=%d present=0 queued_usb=%d",
			 auto_usb ? 1 : 0, ndisks);
	}
}
