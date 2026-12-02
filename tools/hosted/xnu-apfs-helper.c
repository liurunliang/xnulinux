// SPDX-License-Identifier: GPL-2.0-only
/*
 * Offline APFS Volume Group & native Firmlink helper for scripts/x86-mk-apfs.py.
 *
 * Runs transiently inside single-user hosted XNU during image construction
 * (where DiskArbitration / diskutil are unavailable) to:
 *   1. Pair System + Data volumes into a native Apple APFS Volume Group via
 *      AppleAPFSUserClient selector 41 (methodContainerVolumeGroupAdd).
 *   2. Create and verify native APFS firmlinks (SF_FIRMLINK + com.apple.fs.firmlink)
 *      via fsctl(APFSIOC_FIRMLINK_CTL = 0xc4084a3c).
 *
 * Never installed into the output macOS disk image.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

#define APFS_UC_SEL_VOLUME_GROUP_ADD 41u

#define APFSIOC_FIRMLINK_CTL 0xc4084a3cUL

struct apfs_firmlink_ctl {
	char target[MAXPATHLEN];
	uint32_t op;     /* 0 = SET, 1 = GET */
	uint32_t enable; /* for SET: 1 = set firmlink, 0 = remove */
};

static int mkdir_p(const char *path, mode_t mode)
{
	char tmp[MAXPATHLEN];
	size_t len = strlen(path);
	if (len == 0 || len >= sizeof(tmp)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	memcpy(tmp, path, len + 1);
	while (len > 1 && tmp[len - 1] == '/')
		tmp[--len] = '\0';
	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			if (mkdir(tmp, mode) != 0 && errno != EEXIST)
				return -1;
			*p = '/';
		}
	}
	if (mkdir(tmp, mode) != 0 && errno != EEXIST)
		return -1;
	return 0;
}

static io_service_t find_apfs_container(const char *bsd_name)
{
	const char *short_name = bsd_name;
	if (strncmp(short_name, "/dev/", 5) == 0)
		short_name += 5;

	CFMutableDictionaryRef match = IOBSDNameMatching(kIOMainPortDefault, 0, short_name);
	if (!match)
		return IO_OBJECT_NULL;

	io_service_t obj = IOServiceGetMatchingService(kIOMainPortDefault, match);
	if (!obj)
		return IO_OBJECT_NULL;

	if (IOObjectConformsTo(obj, "AppleAPFSContainer"))
		return obj;

	/* On Apple APFS, IOMedia ("diskN") is the parent of AppleAPFSContainer. */
	io_iterator_t children = IO_OBJECT_NULL;
	if (IORegistryEntryGetChildIterator(obj, kIOServicePlane, &children) == KERN_SUCCESS) {
		io_registry_entry_t child;
		while ((child = IOIteratorNext(children)) != IO_OBJECT_NULL) {
			if (IOObjectConformsTo(child, "AppleAPFSContainer")) {
				IOObjectRelease(children);
				IOObjectRelease(obj);
				return child;
			}
			IOObjectRelease(child);
		}
		IOObjectRelease(children);
	}

	/* If passed a volume BSD name (e.g. diskNs1), walk up to AppleAPFSContainer. */
	while (obj) {
		io_registry_entry_t parent = IO_OBJECT_NULL;
		kern_return_t kr = IORegistryEntryGetParentEntry(obj, kIOServicePlane, &parent);
		IOObjectRelease(obj);
		if (kr != KERN_SUCCESS)
			return IO_OBJECT_NULL;
		if (IOObjectConformsTo(parent, "AppleAPFSContainer"))
			return parent;
		obj = parent;
	}
	return IO_OBJECT_NULL;
}

static int cmd_group(int argc, char **argv)
{
	if (argc < 4) {
		fprintf(stderr, "usage: xnu-apfs-helper group <container_bsd> <idx0> <idx1> [...]\n");
		return 2;
	}
	const char *container_bsd = argv[1];
	int count = argc - 2;
	if (count <= 0 || count > 16) {
		fprintf(stderr, "xnu-apfs-helper: invalid volume count %d\n", count);
		return 2;
	}

	io_service_t container = find_apfs_container(container_bsd);
	if (!container) {
		fprintf(stderr, "xnu-apfs-helper: AppleAPFSContainer not found for %s\n", container_bsd);
		return 1;
	}

	io_connect_t conn = IO_OBJECT_NULL;
	kern_return_t kr = IOServiceOpen(container, mach_task_self(), 0, &conn);
	IOObjectRelease(container);
	if (kr != KERN_SUCCESS) {
		fprintf(stderr, "xnu-apfs-helper: IOServiceOpen(AppleAPFSContainer) failed: 0x%x\n", kr);
		return 1;
	}

	struct {
		uint8_t count;
		uint8_t pad[7];
		uint8_t indices[16];
	} req;
	memset(&req, 0, sizeof(req));
	req.count = (uint8_t)count;
	for (int i = 0; i < count; i++) {
		unsigned long idx = strtoul(argv[2 + i], NULL, 0);
		if (idx > 99) {
			fprintf(stderr, "xnu-apfs-helper: invalid fs_index %lu\n", idx);
			IOServiceClose(conn);
			return 2;
		}
		req.indices[i] = (uint8_t)idx;
	}

	uint8_t group_uuid[16];
	memset(group_uuid, 0, sizeof(group_uuid));
	size_t out_sz = sizeof(group_uuid);
	kr = IOConnectCallStructMethod(
	    conn, APFS_UC_SEL_VOLUME_GROUP_ADD, &req, (size_t)(8 + count), group_uuid, &out_sz);
	IOServiceClose(conn);
	if (kr != KERN_SUCCESS) {
		fprintf(stderr, "xnu-apfs-helper: VolumeGroupAdd failed: 0x%x\n", kr);
		return 1;
	}

	printf("VOLUME_GROUP_UUID=%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X\n",
	       group_uuid[0], group_uuid[1], group_uuid[2], group_uuid[3],
	       group_uuid[4], group_uuid[5],
	       group_uuid[6], group_uuid[7],
	       group_uuid[8], group_uuid[9],
	       group_uuid[10], group_uuid[11], group_uuid[12], group_uuid[13], group_uuid[14], group_uuid[15]);
	return 0;
}

static int set_firmlink_one(const char *sys_path, const char *data_rel)
{
	struct apfs_firmlink_ctl ctl;
	memset(&ctl, 0, sizeof(ctl));
	if (strlen(data_rel) >= sizeof(ctl.target)) {
		fprintf(stderr, "xnu-apfs-helper: target too long: %s\n", data_rel);
		return -1;
	}
	strcpy(ctl.target, data_rel);
	ctl.op = 0;
	ctl.enable = 1;

	if (fsctl(sys_path, APFSIOC_FIRMLINK_CTL, &ctl, 0) != 0) {
		if (errno == EALREADY)
			return 0;
		fprintf(stderr, "xnu-apfs-helper: fsctl SET firmlink %s -> %s failed: %s (%d)\n",
		        sys_path, data_rel, strerror(errno), errno);
		return -1;
	}
	return 0;
}

static int get_firmlink_one(const char *sys_path, char *out_buf, size_t out_cap)
{
	struct apfs_firmlink_ctl ctl;
	memset(&ctl, 0, sizeof(ctl));
	ctl.op = 1;
	ctl.enable = 3;
	if (fsctl(sys_path, APFSIOC_FIRMLINK_CTL, &ctl, 0) != 0)
		return -1;
	ctl.target[sizeof(ctl.target) - 1] = '\0';
	snprintf(out_buf, out_cap, "%s", ctl.target);
	return 0;
}

static int cmd_firmlink(int argc, char **argv)
{
	if (argc != 3) {
		fprintf(stderr, "usage: xnu-apfs-helper firmlink <sys_dir> <data_rel_target>\n");
		return 2;
	}
	if (set_firmlink_one(argv[1], argv[2]) != 0)
		return 1;
	char verify[MAXPATHLEN];
	if (get_firmlink_one(argv[1], verify, sizeof(verify)) == 0)
		printf("FIRMLINK_OK %s -> %s\n", argv[1], verify);
	else
		printf("FIRMLINK_SET %s -> %s\n", argv[1], argv[2]);
	return 0;
}

static int cmd_firmlink_get(int argc, char **argv)
{
	if (argc != 2) {
		fprintf(stderr, "usage: xnu-apfs-helper firmlink-get <sys_dir>\n");
		return 2;
	}
	char target[MAXPATHLEN];
	if (get_firmlink_one(argv[1], target, sizeof(target)) != 0) {
		fprintf(stderr, "xnu-apfs-helper: firmlink-get %s failed: %s (%d)\n",
		        argv[1], strerror(errno), errno);
		return 1;
	}
	printf("%s -> %s\n", argv[1], target);
	return 0;
}

static int cmd_firmlink_table(int argc, char **argv)
{
	if (argc != 4) {
		fprintf(stderr, "usage: xnu-apfs-helper firmlink-table <sys_root> <data_root> <firmlinks_file>\n");
		return 2;
	}
	const char *sys_root = argv[1];
	const char *data_root = argv[2];
	const char *table_path = argv[3];

	FILE *fp = fopen(table_path, "r");
	if (!fp) {
		fprintf(stderr, "xnu-apfs-helper: cannot open %s: %s\n", table_path, strerror(errno));
		return 1;
	}

	char line[2048];
	int count = 0;
	int failed = 0;
	while (fgets(line, sizeof(line), fp)) {
		char *nl = strpbrk(line, "\r\n");
		if (nl)
			*nl = '\0';
		if (line[0] == '\0' || line[0] == '#')
			continue;
		char *tab = strchr(line, '\t');
		if (!tab)
			continue;
		*tab = '\0';
		const char *src = line;
		const char *dst = tab + 1;
		while (*dst == '\t' || *dst == ' ')
			dst++;
		if (src[0] != '/' || dst[0] == '\0')
			continue;

		char sys_full[MAXPATHLEN];
		char data_full[MAXPATHLEN];
		snprintf(sys_full, sizeof(sys_full), "%s%s", sys_root, src);
		snprintf(data_full, sizeof(data_full), "%s/%s", data_root, dst);

		if (mkdir_p(sys_full, 0755) != 0) {
			fprintf(stderr, "xnu-apfs-helper: mkdir %s failed: %s\n", sys_full, strerror(errno));
			failed++;
			continue;
		}
		if (mkdir_p(data_full, 0755) != 0) {
			fprintf(stderr, "xnu-apfs-helper: mkdir %s failed: %s\n", data_full, strerror(errno));
			failed++;
			continue;
		}
		if (set_firmlink_one(sys_full, dst) != 0) {
			failed++;
			continue;
		}
		count++;
	}
	fclose(fp);
	printf("FIRMLINKS_APPLIED count=%d failed=%d\n", count, failed);
	return failed ? 1 : 0;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: xnu-apfs-helper <group|firmlink|firmlink-get|firmlink-table> ...\n");
		return 2;
	}
	if (strcmp(argv[1], "group") == 0)
		return cmd_group(argc - 1, argv + 1);
	if (strcmp(argv[1], "firmlink") == 0)
		return cmd_firmlink(argc - 1, argv + 1);
	if (strcmp(argv[1], "firmlink-get") == 0)
		return cmd_firmlink_get(argc - 1, argv + 1);
	if (strcmp(argv[1], "firmlink-table") == 0)
		return cmd_firmlink_table(argc - 1, argv + 1);
	fprintf(stderr, "xnu-apfs-helper: unknown command '%s'\n", argv[1]);
	return 2;
}
