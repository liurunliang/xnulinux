// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnu-uki-stub.c: Minimal freestanding x86_64 UEFI UKI chainloader stub.
 *
 * Parses PE32+ sections embedded alongside this stub (.linux, .initrd,
 * .cmdline, .osrel), exposes .initrd over EFI_LOAD_FILE2_PROTOCOL on the
 * Linux LINUX_EFI_INITRD_MEDIA_GUID vendor device path, optionally appends
 * caller LoadOptions when UEFI Secure Boot is inactive, and chainloads the
 * host Linux kernel EFI stub via BootServices->LoadImage / StartImage.
 */

#include <stddef.h>
#include <stdint.h>

#define EFIAPI __attribute__((ms_abi))

typedef uint8_t  BOOLEAN;
typedef uint8_t  UINT8;
typedef uint16_t CHAR16;
typedef uint16_t UINT16;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef uint64_t UINTN;
typedef UINT64   EFI_STATUS;
typedef void    *EFI_HANDLE;
typedef void    *EFI_EVENT;
typedef UINT64   EFI_PHYSICAL_ADDRESS;
typedef UINT64   EFI_LBA;

#define EFI_SUCCESS               0ULL
#define EFI_ERROR_BIT             (1ULL << 63)
#define EFI_LOAD_ERROR            (EFI_ERROR_BIT | 1ULL)
#define EFI_INVALID_PARAMETER     (EFI_ERROR_BIT | 2ULL)
#define EFI_UNSUPPORTED           (EFI_ERROR_BIT | 3ULL)
#define EFI_BUFFER_TOO_SMALL      (EFI_ERROR_BIT | 5ULL)
#define EFI_NOT_FOUND             (EFI_ERROR_BIT | 14ULL)
#define EFI_ERROR(s)              (((int64_t)(s)) < 0)

#define EfiLoaderData             2U
#define EFI_NATIVE_INTERFACE      0U

typedef struct {
	UINT32 Data1;
	UINT16 Data2;
	UINT16 Data3;
	UINT8  Data4[8];
} EFI_GUID;

typedef struct {
	UINT64 Signature;
	UINT32 Revision;
	UINT32 HeaderSize;
	UINT32 CRC32;
	UINT32 Reserved;
} EFI_TABLE_HEADER;

typedef struct __attribute__((packed)) {
	UINT8  Type;
	UINT8  SubType;
	UINT16 Length;
} EFI_DEVICE_PATH_PROTOCOL;

typedef struct __attribute__((packed)) {
	EFI_DEVICE_PATH_PROTOCOL Header;
	EFI_GUID                 Guid;
} VENDOR_DEVICE_PATH;

typedef struct __attribute__((packed)) {
	EFI_DEVICE_PATH_PROTOCOL Header;
	UINT32                   MemoryType;
	UINT64                   StartingAddress;
	UINT64                   EndingAddress;
} MEMMAP_DEVICE_PATH;

typedef struct {
	VENDOR_DEVICE_PATH       Vendor;
	EFI_DEVICE_PATH_PROTOCOL End;
} INITRD_DEVICE_PATH;

typedef struct {
	MEMMAP_DEVICE_PATH       MemMap;
	EFI_DEVICE_PATH_PROTOCOL End;
} LINUX_DEVICE_PATH;

typedef struct _EFI_LOAD_FILE2_PROTOCOL EFI_LOAD_FILE2_PROTOCOL;
struct _EFI_LOAD_FILE2_PROTOCOL {
	EFI_STATUS (EFIAPI *LoadFile)(
		EFI_LOAD_FILE2_PROTOCOL  *This,
		EFI_DEVICE_PATH_PROTOCOL *FilePath,
		BOOLEAN                   BootPolicy,
		UINTN                    *BufferSize,
		void                     *Buffer
	);
};

typedef struct {
	EFI_TABLE_HEADER Hdr;
	void *GetTime;
	void *SetTime;
	void *GetWakeupTime;
	void *SetWakeupTime;
	void *SetVirtualAddressMap;
	void *ConvertPointer;
	EFI_STATUS (EFIAPI *GetVariable)(
		const CHAR16   *VariableName,
		const EFI_GUID *VendorGuid,
		UINT32         *Attributes,
		UINTN          *DataSize,
		void           *Data
	);
} EFI_RUNTIME_SERVICES;

typedef struct {
	EFI_TABLE_HEADER Hdr;
	void *RaiseTPL;
	void *RestoreTPL;
	void *AllocatePages;
	void *FreePages;
	void *GetMemoryMap;
	EFI_STATUS (EFIAPI *AllocatePool)(UINTN PoolType, UINTN Size, void **Buffer);
	EFI_STATUS (EFIAPI *FreePool)(void *Buffer);
	void *CreateEvent;
	void *SetTimer;
	void *WaitForEvent;
	void *SignalEvent;
	void *CloseEvent;
	void *CheckEvent;
	EFI_STATUS (EFIAPI *InstallProtocolInterface)(
		EFI_HANDLE     *Handle,
		const EFI_GUID *Protocol,
		UINTN           InterfaceType,
		void           *Interface
	);
	void *ReinstallProtocolInterface;
	EFI_STATUS (EFIAPI *UninstallProtocolInterface)(
		EFI_HANDLE      Handle,
		const EFI_GUID *Protocol,
		void           *Interface
	);
	EFI_STATUS (EFIAPI *HandleProtocol)(
		EFI_HANDLE      Handle,
		const EFI_GUID *Protocol,
		void          **Interface
	);
	void *Reserved;
	void *RegisterProtocolNotify;
	void *LocateHandle;
	void *LocateDevicePath;
	void *InstallConfigurationTable;
	EFI_STATUS (EFIAPI *LoadImage)(
		BOOLEAN                   BootPolicy,
		EFI_HANDLE                ParentImageHandle,
		const EFI_DEVICE_PATH_PROTOCOL *DevicePath,
		void                     *SourceBuffer,
		UINTN                     SourceSize,
		EFI_HANDLE               *ImageHandle
	);
	EFI_STATUS (EFIAPI *StartImage)(
		EFI_HANDLE  ImageHandle,
		UINTN      *ExitDataSize,
		CHAR16    **ExitData
	);
	void *Exit;
	void *UnloadImage;
	void *ExitBootServices;
} EFI_BOOT_SERVICES;

typedef struct {
	EFI_TABLE_HEADER      Hdr;
	CHAR16               *FirmwareVendor;
	UINT32                FirmwareRevision;
	EFI_HANDLE            ConsoleInHandle;
	void                 *ConIn;
	EFI_HANDLE            ConsoleOutHandle;
	void                 *ConOut;
	EFI_HANDLE            StandardErrorHandle;
	void                 *StdErr;
	EFI_RUNTIME_SERVICES *RuntimeServices;
	EFI_BOOT_SERVICES    *BootServices;
	UINTN                 NumberOfTableEntries;
	void                 *ConfigurationTable;
} EFI_SYSTEM_TABLE;

typedef struct {
	UINT32                    Revision;
	EFI_HANDLE                ParentHandle;
	EFI_SYSTEM_TABLE         *SystemTable;
	EFI_HANDLE                DeviceHandle;
	EFI_DEVICE_PATH_PROTOCOL *FilePath;
	void                     *Reserved;
	UINT32                    LoadOptionsSize;
	void                     *LoadOptions;
	void                     *ImageBase;
	UINT64                    ImageSize;
	UINT32                    ImageCodeType;
	UINT32                    ImageDataType;
	void                     *Unload;
} EFI_LOADED_IMAGE_PROTOCOL;

static const EFI_GUID kLoadedImageGuid = {
	0x5b1b31a1U, 0x9562U, 0x11d2U,
	{ 0x8e, 0x3f, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b }
};

static const EFI_GUID kDevicePathGuid = {
	0x09576e91U, 0x6d3fU, 0x11d2U,
	{ 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b }
};

static const EFI_GUID kLoadFile2Guid = {
	0x4006c0c1U, 0xfcb3U, 0x403eU,
	{ 0x99, 0x6d, 0x4a, 0x6c, 0x87, 0x24, 0xe0, 0x6d }
};

static const EFI_GUID kEfiGlobalVarGuid = {
	0x8be4df61U, 0x93caU, 0x11d2U,
	{ 0xaa, 0x0d, 0x00, 0xe0, 0x98, 0x03, 0x2b, 0x8c }
};

/* Freestanding intrinsics for -nodefaultlib builds. */
void *memcpy(void *dst, const void *src, size_t n)
{
	uint8_t *d = (uint8_t *)dst;
	const uint8_t *s = (const uint8_t *)src;
	for (size_t i = 0; i < n; i++)
		d[i] = s[i];
	return dst;
}

void *memset(void *dst, int c, size_t n)
{
	uint8_t *d = (uint8_t *)dst;
	uint8_t v = (uint8_t)c;
	for (size_t i = 0; i < n; i++)
		d[i] = v;
	return dst;
}

static UINT16 rd16(const uint8_t *p)
{
	return (UINT16)p[0] | ((UINT16)p[1] << 8);
}

static UINT32 rd32(const uint8_t *p)
{
	return (UINT32)p[0] | ((UINT32)p[1] << 8) |
	       ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

static int sect_name_eq(const uint8_t name[8], const char *target)
{
	for (size_t i = 0; i < 8; i++) {
		char c = target[i];
		if (!c) {
			for (; i < 8; i++) {
				if (name[i] != 0)
					return 0;
			}
			return 1;
		}
		if (name[i] != (uint8_t)c)
			return 0;
	}
	return target[8] == '\0';
}

struct pe_section_span {
	const uint8_t *ptr;
	UINT32 size;
};

static int find_pe_sections(const void *image_base,
			    struct pe_section_span *out_linux,
			    struct pe_section_span *out_initrd,
			    struct pe_section_span *out_cmdline)
{
	const uint8_t *base = (const uint8_t *)image_base;
	if (!base || base[0] != 'M' || base[1] != 'Z')
		return 0;

	UINT32 pe_off = rd32(base + 0x3c);
	if (pe_off > 0x10000U)
		return 0;
	const uint8_t *pe = base + pe_off;
	if (pe[0] != 'P' || pe[1] != 'E' || pe[2] != 0 || pe[3] != 0)
		return 0;

	UINT16 nsec = rd16(pe + 4 + 2);
	UINT16 opt_sz = rd16(pe + 4 + 16);
	const uint8_t *sec = pe + 24 + opt_sz;

	for (UINT16 i = 0; i < nsec; i++, sec += 40) {
		UINT32 vsize = rd32(sec + 8);
		UINT32 rva = rd32(sec + 12);
		UINT32 rsize = rd32(sec + 16);
		UINT32 sz = vsize ? vsize : rsize;
		if (!sz)
			continue;

		if (sect_name_eq(sec, ".linux")) {
			out_linux->ptr = base + rva;
			out_linux->size = sz;
		} else if (sect_name_eq(sec, ".initrd")) {
			out_initrd->ptr = base + rva;
			out_initrd->size = sz;
		} else if (sect_name_eq(sec, ".cmdline")) {
			out_cmdline->ptr = base + rva;
			out_cmdline->size = sz;
		}
	}
	return out_linux->ptr != NULL && out_linux->size > 0;
}

static const uint8_t *g_initrd_ptr;
static UINTN g_initrd_size;

static EFI_STATUS EFIAPI initrd_load_file(
	EFI_LOAD_FILE2_PROTOCOL  *This,
	EFI_DEVICE_PATH_PROTOCOL *FilePath,
	BOOLEAN                   BootPolicy,
	UINTN                    *BufferSize,
	void                     *Buffer)
{
	(void)This;
	(void)FilePath;
	if (BootPolicy)
		return EFI_UNSUPPORTED;
	if (!BufferSize || !g_initrd_ptr || g_initrd_size == 0)
		return EFI_INVALID_PARAMETER;
	if (!Buffer || *BufferSize < g_initrd_size) {
		*BufferSize = g_initrd_size;
		return EFI_BUFFER_TOO_SMALL;
	}
	memcpy(Buffer, g_initrd_ptr, (size_t)g_initrd_size);
	*BufferSize = g_initrd_size;
	return EFI_SUCCESS;
}

static BOOLEAN is_secure_boot_on(EFI_RUNTIME_SERVICES *rt)
{
	static const CHAR16 kVarName[] = u"SecureBoot";
	UINT8 val = 0;
	UINTN sz = sizeof(val);
	if (!rt || !rt->GetVariable)
		return 0;
	if (EFI_ERROR(rt->GetVariable(kVarName, &kEfiGlobalVarGuid, NULL, &sz, &val)))
		return 0;
	return val == 1;
}

static UINTN trim_cmdline_bytes(const uint8_t *buf, UINT32 raw_len)
{
	UINTN n = 0;
	while (n < raw_len && buf[n] != '\0')
		n++;
	while (n > 0 && (buf[n - 1] == '\r' || buf[n - 1] == '\n' ||
			 buf[n - 1] == ' ' || buf[n - 1] == '\t'))
		n--;
	return n;
}

static UINTN extra_load_options_wchars(const EFI_LOADED_IMAGE_PROTOCOL *self)
{
	if (!self || !self->LoadOptions || self->LoadOptionsSize < sizeof(CHAR16))
		return 0;
	const CHAR16 *opts = (const CHAR16 *)self->LoadOptions;
	UINTN max_chars = self->LoadOptionsSize / sizeof(CHAR16);
	UINTN len = 0;
	while (len < max_chars && opts[len] != 0) {
		if (opts[len] < 0x20U || opts[len] >= 0xfff0U)
			return 0;
		len++;
	}
	while (len > 0 && (opts[len - 1] == u' ' || opts[len - 1] == u'\r' ||
			   opts[len - 1] == u'\n'))
		len--;
	/* Reject UEFI path-style LoadOptions (no printable key=value parameters). */
	if (len == 0 || opts[0] == u'\\')
		return 0;
	return len;
}

static const INITRD_DEVICE_PATH kInitrdDp = {
	.Vendor = {
		.Header = { 4, 3, sizeof(VENDOR_DEVICE_PATH) },
		.Guid = {
			0x5568e427U, 0x68fcU, 0x4f3dU,
			{ 0xac, 0x74, 0xca, 0x55, 0x52, 0x31, 0xcc, 0x68 }
		},
	},
	.End = { 0x7f, 0xff, sizeof(EFI_DEVICE_PATH_PROTOCOL) },
};

static EFI_LOAD_FILE2_PROTOCOL g_initrd_lf2 = {
	.LoadFile = initrd_load_file,
};

EFI_STATUS EFIAPI efi_main(EFI_HANDLE image_handle, EFI_SYSTEM_TABLE *st)
{
	if (!st || !st->BootServices)
		return EFI_INVALID_PARAMETER;

	EFI_BOOT_SERVICES *bs = st->BootServices;
	EFI_LOADED_IMAGE_PROTOCOL *self = NULL;
	EFI_STATUS status = bs->HandleProtocol(image_handle, &kLoadedImageGuid, (void **)&self);
	if (EFI_ERROR(status) || !self)
		return status;

	struct pe_section_span sec_linux = { NULL, 0 };
	struct pe_section_span sec_initrd = { NULL, 0 };
	struct pe_section_span sec_cmdline = { NULL, 0 };
	if (!find_pe_sections(self->ImageBase, &sec_linux, &sec_initrd, &sec_cmdline))
		return EFI_NOT_FOUND;

	/* Convert embedded .cmdline (UTF-8/ASCII) to UTF-16LE for Linux EFI stub. */
	UINTN emb_chars = sec_cmdline.ptr ? trim_cmdline_bytes(sec_cmdline.ptr, sec_cmdline.size) : 0;
	UINTN extra_chars = 0;
	if (!is_secure_boot_on(st->RuntimeServices))
		extra_chars = extra_load_options_wchars(self);

	UINTN total_chars = emb_chars + (extra_chars ? ((emb_chars ? 1 : 0) + extra_chars) : 0);
	CHAR16 *cmdline16 = NULL;
	UINT32 cmdline16_bytes = 0;
	if (total_chars > 0) {
		cmdline16_bytes = (UINT32)((total_chars + 1U) * sizeof(CHAR16));
		status = bs->AllocatePool(EfiLoaderData, cmdline16_bytes, (void **)&cmdline16);
		if (EFI_ERROR(status))
			return status;
		UINTN pos = 0;
		for (UINTN i = 0; i < emb_chars; i++) {
			uint8_t c = sec_cmdline.ptr[i];
			cmdline16[pos++] = (c == '\r' || c == '\n') ? u' ' : (c < 0x80U ? (CHAR16)c : u'?');
		}
		if (extra_chars > 0) {
			if (emb_chars > 0)
				cmdline16[pos++] = u' ';
			const CHAR16 *extra = (const CHAR16 *)self->LoadOptions;
			for (UINTN i = 0; i < extra_chars; i++)
				cmdline16[pos++] = extra[i];
		}
		cmdline16[pos] = 0;
	}

	/* Expose .initrd via EFI_LOAD_FILE2_PROTOCOL on LINUX_EFI_INITRD_MEDIA_GUID. */
	EFI_HANDLE initrd_handle = NULL;
	if (sec_initrd.ptr && sec_initrd.size > 0) {
		g_initrd_ptr = sec_initrd.ptr;
		g_initrd_size = sec_initrd.size;
		status = bs->InstallProtocolInterface(&initrd_handle, &kDevicePathGuid,
						      EFI_NATIVE_INTERFACE, (void *)&kInitrdDp);
		if (!EFI_ERROR(status)) {
			status = bs->InstallProtocolInterface(&initrd_handle, &kLoadFile2Guid,
							      EFI_NATIVE_INTERFACE, &g_initrd_lf2);
			if (EFI_ERROR(status)) {
				bs->UninstallProtocolInterface(initrd_handle, &kDevicePathGuid,
							       (void *)&kInitrdDp);
				initrd_handle = NULL;
			}
		}
		if (EFI_ERROR(status)) {
			if (cmdline16)
				bs->FreePool(cmdline16);
			return status;
		}
	}

	LINUX_DEVICE_PATH linux_dp = {
		.MemMap = {
			.Header = { 1, 3, sizeof(MEMMAP_DEVICE_PATH) },
			.MemoryType = EfiLoaderData,
			.StartingAddress = (UINT64)(uintptr_t)sec_linux.ptr,
			.EndingAddress = (UINT64)(uintptr_t)sec_linux.ptr + sec_linux.size - 1ULL,
		},
		.End = { 0x7f, 0xff, sizeof(EFI_DEVICE_PATH_PROTOCOL) },
	};

	EFI_HANDLE kern_handle = NULL;
	status = bs->LoadImage(0, image_handle, &linux_dp.MemMap.Header,
			       (void *)sec_linux.ptr, sec_linux.size, &kern_handle);
	if (EFI_ERROR(status)) {
		status = bs->LoadImage(0, image_handle, NULL,
				       (void *)sec_linux.ptr, sec_linux.size, &kern_handle);
	}
	if (!EFI_ERROR(status) && kern_handle) {
		EFI_LOADED_IMAGE_PROTOCOL *kern_img = NULL;
		if (!EFI_ERROR(bs->HandleProtocol(kern_handle, &kLoadedImageGuid,
						  (void **)&kern_img)) && kern_img) {
			kern_img->DeviceHandle = self->DeviceHandle;
			kern_img->LoadOptions = cmdline16;
			kern_img->LoadOptionsSize = cmdline16_bytes;
		}
		status = bs->StartImage(kern_handle, NULL, NULL);
		if (bs->UnloadImage) {
			typedef EFI_STATUS (EFIAPI *unload_fn)(EFI_HANDLE);
			((unload_fn)bs->UnloadImage)(kern_handle);
		}
	}

	if (initrd_handle) {
		bs->UninstallProtocolInterface(initrd_handle, &kLoadFile2Guid, &g_initrd_lf2);
		bs->UninstallProtocolInterface(initrd_handle, &kDevicePathGuid, (void *)&kInitrdDp);
	}
	if (cmdline16)
		bs->FreePool(cmdline16);
	return status;
}
