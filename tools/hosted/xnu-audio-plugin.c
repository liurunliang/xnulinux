// SPDX-License-Identifier: GPL-2.0-only
/*
 * XnuAudio.driver: macOS CoreAudio HAL AudioServerPlugIn for xnulinux.
 *
 * Runs inside Apple's unmodified coreaudiod (/Library/Audio/Plug-Ins/HAL/XnuAudio.driver)
 * and maps the zero-copy shared-memory audio ring exposed by kexts/XnuAudio
 * (IOAudioEngineUserClient).
 *
 * Exposes each host Linux audio playback and capture device published in the
 * shared-memory catalog (Built-in Analog, HDMI, DisplayPort, hotplugged USB
 * headsets/DACs) as a native macOS CoreAudio AudioDevice in Control Center and
 * System Settings -> Sound, with event-driven hotplug via XnuAudio async Mach
 * notifications (zero polling). Falls back cleanly to a single combo device
 * when connected to a legacy daemon without a catalog.
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "xnu_audio_shm.h"

#define kManufacturer     "xnulinux"
#define kLegacyDeviceUID  "org.xnulinux.audio.device"
#define kLegacyModelUID   "org.xnulinux.audio.model"
#define kLegacyDeviceName "xnulinux Audio"

enum {
	kObjectID_PlugIn = kAudioObjectPlugInObject,
	kDevObjBase      = 16,
	kDevObjStride    = 8,

	kSub_Device      = 0,
	kSub_OutStream   = 1,
	kSub_InStream    = 2,
	kSub_OutVolume   = 3,
	kSub_OutMute     = 4,
	kSub_InVolume    = 5,
	kSub_InMute      = 6,
};

#define kMaxDynamicDevs (XNU_AUDIO_MAX_OUT_DEVS + XNU_AUDIO_MAX_IN_DEVS)
#define kLegacySlot     kMaxDynamicDevs
#define kTotalSlots     (kMaxDynamicDevs + 1U)

struct audio_dev_slot {
	bool present;
	bool has_out;
	bool has_in;
	bool is_default;
	uint32_t slot_id;
	uint32_t transport;
	char alsa_id[32];
	char name[64];
	char uid[96];
	char model_uid[64];

	UInt32 io_users;
	UInt64 anchor_host_time;
	UInt64 timestamp_seed;

	Float32 out_volume;
	UInt32 out_mute;
	Float32 in_volume;
	UInt32 in_mute;
};

static const Float64 kSampleRate = (Float64)XNU_AUDIO_SAMPLE_RATE;
static const UInt32  kRingFrames = XNU_AUDIO_RING_FRAMES;
static const Float32 kMinDB      = -60.0f;
static const Float32 kMaxDB      = 0.0f;

static pthread_mutex_t gStateLock = PTHREAD_MUTEX_INITIALIZER;
static AudioServerPlugInHostRef gHost = NULL;
static UInt32 gRefCount = 0;

static io_connect_t gAudioConn = IO_OBJECT_NULL;
static IONotificationPortRef gNotifyPort = NULL;
static dispatch_queue_t gNotifyQueue = NULL;
static uint64_t gLastEventGen = 0;

static struct xnu_audio_shm_hdr *gShm = NULL;
static mach_vm_size_t gShmSize = 0;
static Float64 gHostTicksPerFrame = 0.0;

static struct audio_dev_slot gDevs[kTotalSlots];
static uint32_t gSeenCatalogGen = 0;

static UInt32 gOutIOUsers = 0;
static UInt32 gInIOUsers = 0;
static AudioObjectID gActiveOutDevID = kAudioObjectUnknown;
static AudioObjectID gActiveInDevID = kAudioObjectUnknown;

static inline AudioObjectID slot_obj_id(uint32_t slot, uint32_t sub)
{
	return (AudioObjectID)(kDevObjBase + slot * kDevObjStride + sub);
}

static inline bool decode_obj_id(AudioObjectID obj, uint32_t *slot_out, uint32_t *sub_out)
{
	if (obj < kDevObjBase)
		return false;
	uint32_t rel = (uint32_t)(obj - kDevObjBase);
	uint32_t slot = rel / kDevObjStride;
	uint32_t sub = rel % kDevObjStride;
	if (slot >= kTotalSlots || sub > kSub_InMute)
		return false;
	*slot_out = slot;
	*sub_out = sub;
	return true;
}

static bool obj_valid_locked(uint32_t slot, uint32_t sub)
{
	if (slot >= kTotalSlots || !gDevs[slot].present)
		return false;
	switch (sub) {
	case kSub_Device:
		return true;
	case kSub_OutStream:
	case kSub_OutVolume:
	case kSub_OutMute:
		return gDevs[slot].has_out;
	case kSub_InStream:
	case kSub_InVolume:
	case kSub_InMute:
		return gDevs[slot].has_in;
	default:
		return false;
	}
}

static UInt32 coreaudio_transport(uint32_t t)
{
	switch (t) {
	case XNU_AUDIO_TRANSPORT_HDMI: return kAudioDeviceTransportTypeHDMI;
	case XNU_AUDIO_TRANSPORT_USB:  return kAudioDeviceTransportTypeUSB;
	case XNU_AUDIO_TRANSPORT_DP:   return kAudioDeviceTransportTypeDisplayPort;
	default:                       return kAudioDeviceTransportTypeBuiltIn;
	}
}

static UInt32 coreaudio_terminal(uint32_t t, bool is_input)
{
	if (is_input)
		return kAudioStreamTerminalTypeMicrophone;
	switch (t) {
	case XNU_AUDIO_TRANSPORT_HDMI: return kAudioStreamTerminalTypeHDMI;
	case XNU_AUDIO_TRANSPORT_DP:   return kAudioStreamTerminalTypeDisplayPort;
	default:                       return kAudioStreamTerminalTypeSpeaker;
	}
}

static Float32 scalar_to_db(Float32 s)
{
	if (s <= 0.0f) return kMinDB;
	if (s >= 1.0f) return kMaxDB;
	return kMinDB + s * (kMaxDB - kMinDB);
}

static Float32 db_to_scalar(Float32 db)
{
	if (db <= kMinDB) return 0.0f;
	if (db >= kMaxDB) return 1.0f;
	return (db - kMinDB) / (kMaxDB - kMinDB);
}

static Float32 scalar_to_gain(Float32 s, UInt32 mute)
{
	if (mute || s <= 0.0001f)
		return 0.0f;
	if (s >= 0.9999f)
		return 1.0f;
	return powf(10.0f, scalar_to_db(s) / 20.0f);
}

static void init_shm_header(struct xnu_audio_shm_hdr *hdr)
{
	if (!hdr)
		return;
	if (__atomic_load_n(&hdr->magic, __ATOMIC_ACQUIRE) != XNU_AUDIO_SHM_MAGIC ||
	    hdr->version != XNU_AUDIO_SHM_VERSION) {
		hdr->version = XNU_AUDIO_SHM_VERSION;
		hdr->sample_rate = XNU_AUDIO_SAMPLE_RATE;
		hdr->channels = XNU_AUDIO_CHANNELS;
		hdr->ring_frames = XNU_AUDIO_RING_FRAMES;
		hdr->out_volume_q16 = 65536U;
		hdr->out_mute = 0;
		hdr->in_volume_q16 = 65536U;
		hdr->in_mute = 0;
		__atomic_store_n(&hdr->play_write_pos, 0ULL, __ATOMIC_RELEASE);
		__atomic_store_n(&hdr->play_read_pos, 0ULL, __ATOMIC_RELEASE);
		__atomic_store_n(&hdr->cap_write_pos, 0ULL, __ATOMIC_RELEASE);
		__atomic_store_n(&hdr->cap_read_pos, 0ULL, __ATOMIC_RELEASE);
		__atomic_store_n(&hdr->magic, XNU_AUDIO_SHM_MAGIC, __ATOMIC_RELEASE);
	}
}

static void wake_host_audio(void)
{
	if (gAudioConn != IO_OBJECT_NULL)
		IOConnectCallScalarMethod(gAudioConn, 0, NULL, 0, NULL, NULL);
}

static void sync_dev_controls_to_shm_locked(const struct audio_dev_slot *d)
{
	if (!gShm || !d)
		return;
	if (d->has_out) {
		__atomic_store_n(&gShm->out_volume_q16,
				 (uint32_t)(d->out_volume * 65536.0f + 0.5f), __ATOMIC_RELEASE);
		__atomic_store_n(&gShm->out_mute, d->out_mute, __ATOMIC_RELEASE);
	}
	if (d->has_in) {
		__atomic_store_n(&gShm->in_volume_q16,
				 (uint32_t)(d->in_volume * 65536.0f + 0.5f), __ATOMIC_RELEASE);
		__atomic_store_n(&gShm->in_mute, d->in_mute, __ATOMIC_RELEASE);
	}
}

static void init_legacy_slot_locked(void)
{
	struct audio_dev_slot *d = &gDevs[kLegacySlot];
	if (d->present)
		return;
	memset(d, 0, sizeof(*d));
	d->present = true;
	d->has_out = true;
	d->has_in = true;
	d->is_default = true;
	d->slot_id = 0;
	d->transport = XNU_AUDIO_TRANSPORT_BUILTIN;
	snprintf(d->name, sizeof(d->name), "%s", kLegacyDeviceName);
	snprintf(d->uid, sizeof(d->uid), "%s", kLegacyDeviceUID);
	snprintf(d->model_uid, sizeof(d->model_uid), "%s", kLegacyModelUID);
	d->out_volume = 1.0f;
	d->in_volume = 1.0f;
	d->timestamp_seed = 1;
}

static int find_dynamic_slot_by_id_locked(uint32_t slot_id, bool is_input)
{
	if (!slot_id)
		return -1;
	for (uint32_t i = 0; i < kMaxDynamicDevs; i++) {
		if (gDevs[i].present && gDevs[i].slot_id == slot_id &&
		    (is_input ? gDevs[i].has_in : gDevs[i].has_out))
			return (int)i;
	}
	return -1;
}

static int alloc_dynamic_slot_locked(void)
{
	for (uint32_t i = 0; i < kMaxDynamicDevs; i++) {
		if (!gDevs[i].present)
			return (int)i;
	}
	return -1;
}

static bool upsert_catalog_entry_locked(const struct xnu_audio_dev_entry *e, bool is_input,
					bool keep_mask[kMaxDynamicDevs])
{
	if (!e || !e->slot_id)
		return false;
	bool list_changed = false;
	int idx = find_dynamic_slot_by_id_locked(e->slot_id, is_input);
	if (idx < 0) {
		idx = alloc_dynamic_slot_locked();
		if (idx < 0)
			return false;
		struct audio_dev_slot *d = &gDevs[idx];
		memset(d, 0, sizeof(*d));
		d->present = true;
		d->has_out = !is_input;
		d->has_in = is_input;
		d->slot_id = e->slot_id;
		d->out_volume = 1.0f;
		d->in_volume = 1.0f;
		d->timestamp_seed = 1;
		list_changed = true;
	}

	keep_mask[idx] = true;
	struct audio_dev_slot *d = &gDevs[idx];
	bool is_def = (e->flags & XNU_AUDIO_DEV_FLAG_DEFAULT) != 0;
	char new_name[64];
	char new_uid[96];
	char new_model[64];

	snprintf(new_name, sizeof(new_name), "%.*s", (int)(sizeof(new_name) - 1),
		 e->name[0] ? e->name : (is_input ? "Host Microphone" : "Host Audio"));
	if (e->id[0]) {
		snprintf(new_uid, sizeof(new_uid), "org.xnulinux.audio.%s.%.*s",
			 is_input ? "in" : "out", (int)(sizeof(e->id) - 1), e->id);
	} else {
		snprintf(new_uid, sizeof(new_uid), "org.xnulinux.audio.%s.%08x",
			 is_input ? "in" : "out", e->slot_id);
	}
	snprintf(new_model, sizeof(new_model), "org.xnulinux.audio.model.%u", e->transport);

	if (d->transport != e->transport ||
	    d->is_default != is_def ||
	    strcmp(d->name, new_name) != 0 ||
	    strcmp(d->uid, new_uid) != 0 ||
	    strcmp(d->alsa_id, e->id) != 0) {
		d->transport = e->transport;
		d->is_default = is_def;
		snprintf(d->alsa_id, sizeof(d->alsa_id), "%.*s", (int)(sizeof(d->alsa_id) - 1), e->id);
		snprintf(d->name, sizeof(d->name), "%s", new_name);
		snprintf(d->uid, sizeof(d->uid), "%s", new_uid);
		snprintf(d->model_uid, sizeof(d->model_uid), "%s", new_model);
		list_changed = true;
	}
	return list_changed;
}

static bool reload_catalog_locked(void)
{
	if (!gShm) {
		bool was = gDevs[kLegacySlot].present;
		init_legacy_slot_locked();
		return !was;
	}

	uint32_t cgen = __atomic_load_n(&gShm->catalog_gen, __ATOMIC_ACQUIRE);
	if (cgen == 0) {
		bool had_dyn = false;
		for (uint32_t i = 0; i < kMaxDynamicDevs; i++) {
			if (gDevs[i].present) {
				gDevs[i].present = false;
				had_dyn = true;
			}
		}
		bool was_leg = gDevs[kLegacySlot].present;
		init_legacy_slot_locked();
		return had_dyn || !was_leg;
	}

	if (cgen == gSeenCatalogGen)
		return false;
	gSeenCatalogGen = cgen;

	uint32_t nout = __atomic_load_n(&gShm->out_count, __ATOMIC_ACQUIRE);
	uint32_t nin = __atomic_load_n(&gShm->in_count, __ATOMIC_ACQUIRE);
	if (nout > XNU_AUDIO_MAX_OUT_DEVS) nout = XNU_AUDIO_MAX_OUT_DEVS;
	if (nin > XNU_AUDIO_MAX_IN_DEVS) nin = XNU_AUDIO_MAX_IN_DEVS;

	if (nout == 0 && nin == 0) {
		bool changed = false;
		for (uint32_t i = 0; i < kMaxDynamicDevs; i++) {
			if (gDevs[i].present) {
				gDevs[i].present = false;
				changed = true;
			}
		}
		if (!gDevs[kLegacySlot].present) {
			init_legacy_slot_locked();
			changed = true;
		}
		return changed;
	}

	bool changed = false;
	if (gDevs[kLegacySlot].present) {
		gDevs[kLegacySlot].present = false;
		changed = true;
	}

	bool keep[kMaxDynamicDevs];
	memset(keep, 0, sizeof(keep));

	for (uint32_t i = 0; i < nout; i++) {
		struct xnu_audio_dev_entry e = gShm->out_devs[i];
		if (upsert_catalog_entry_locked(&e, false, keep))
			changed = true;
	}
	for (uint32_t i = 0; i < nin; i++) {
		struct xnu_audio_dev_entry e = gShm->in_devs[i];
		if (upsert_catalog_entry_locked(&e, true, keep))
			changed = true;
	}

	for (uint32_t i = 0; i < kMaxDynamicDevs; i++) {
		if (gDevs[i].present && !keep[i]) {
			AudioObjectID devID = slot_obj_id(i, kSub_Device);
			if (gActiveOutDevID == devID)
				gActiveOutDevID = kAudioObjectUnknown;
			if (gActiveInDevID == devID)
				gActiveInDevID = kAudioObjectUnknown;
			gDevs[i].present = false;
			changed = true;
		}
	}
	return changed;
}

static void arm_async_notify(void);

static void on_audio_catalog_async(void *refcon, IOReturn result, void **args, uint32_t numArgs)
{
	(void)refcon;
	if (result != kIOReturnSuccess)
		return;

	bool changed = false;
	AudioServerPlugInHostRef host = NULL;

	pthread_mutex_lock(&gStateLock);
	if (numArgs >= 1 && args)
		gLastEventGen = (uint64_t)(uintptr_t)args[0];
	else
		gLastEventGen++;
	changed = reload_catalog_locked();
	host = gHost;
	pthread_mutex_unlock(&gStateLock);

	arm_async_notify();

	if (changed && host) {
		static const AudioObjectPropertyAddress addrs[2] = {
			{ kAudioPlugInPropertyDeviceList,   kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
			{ kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
		};
		host->PropertiesChanged(host, kObjectID_PlugIn, 2, addrs);
	}
}

static void arm_async_notify(void)
{
	if (gAudioConn == IO_OBJECT_NULL || !gNotifyPort)
		return;
	io_user_reference_t asyncRef[kOSAsyncRef64Count];
	memset(asyncRef, 0, sizeof(asyncRef));
	asyncRef[kIOAsyncCalloutFuncIndex] = (io_user_reference_t)(uintptr_t)on_audio_catalog_async;
	asyncRef[kIOAsyncCalloutRefconIndex] = 0;
	uint64_t inScalar = 0;
	pthread_mutex_lock(&gStateLock);
	inScalar = gLastEventGen;
	pthread_mutex_unlock(&gStateLock);
	(void)IOConnectCallAsyncScalarMethod(gAudioConn, 1,
					     IONotificationPortGetMachPort(gNotifyPort),
					     asyncRef, kOSAsyncRef64Count,
					     &inScalar, 1, NULL, NULL);
}

static void ensure_iokit_connected_locked(void)
{
	if (gShm != NULL)
		return;
	io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("XnuAudio"));
	if (svc == IO_OBJECT_NULL)
		return;
	io_connect_t conn = IO_OBJECT_NULL;
	kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
	IOObjectRelease(svc);
	if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL)
		return;
	mach_vm_address_t addr = 0;
	mach_vm_size_t sz = 0;
	kr = IOConnectMapMemory64(conn, 0, mach_task_self(), &addr, &sz, kIOMapAnywhere);
	if (kr != KERN_SUCCESS || !addr || sz < XNU_AUDIO_SHM_SIZE) {
		IOServiceClose(conn);
		return;
	}
	gAudioConn = conn;
	gShm = (struct xnu_audio_shm_hdr *)(uintptr_t)addr;
	gShmSize = sz;
	init_shm_header(gShm);
}

/* Collect present device IDs ordered: default outputs, other outputs, default inputs, other inputs. */
static UInt32 collect_device_ids_locked(AudioObjectID *out, UInt32 max_out)
{
	UInt32 n = 0;
	if (gDevs[kLegacySlot].present) {
		if (n < max_out)
			out[n] = slot_obj_id(kLegacySlot, kSub_Device);
		return 1;
	}
	for (int pass = 0; pass < 4; pass++) {
		bool want_in = (pass >= 2);
		bool want_def = (pass % 2 == 0);
		for (uint32_t i = 0; i < kMaxDynamicDevs; i++) {
			if (!gDevs[i].present)
				continue;
			bool is_in = gDevs[i].has_in && !gDevs[i].has_out;
			if (is_in != want_in || gDevs[i].is_default != want_def)
				continue;
			if (out && n < max_out)
				out[n] = slot_obj_id(i, kSub_Device);
			n++;
		}
	}
	return n;
}

/* ---- COM / IUnknown methods ---- */

static AudioServerPlugInDriverInterface gDriverInterface;
static AudioServerPlugInDriverInterface *gDriverInterfacePtr = &gDriverInterface;

static HRESULT STDMETHODCALLTYPE XnuAudio_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface)
{
	if (!outInterface)
		return kAudioHardwareBadObjectError;
	CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
	Boolean match = CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID);
	CFRelease(req);
	if (!match) {
		*outInterface = NULL;
		return E_NOINTERFACE;
	}
	__atomic_add_fetch(&gRefCount, 1, __ATOMIC_RELAXED);
	*outInterface = inDriver;
	return S_OK;
}

static ULONG STDMETHODCALLTYPE XnuAudio_AddRef(void *inDriver)
{
	(void)inDriver;
	return __atomic_add_fetch(&gRefCount, 1, __ATOMIC_RELAXED);
}

static ULONG STDMETHODCALLTYPE XnuAudio_Release(void *inDriver)
{
	(void)inDriver;
	UInt32 v = __atomic_load_n(&gRefCount, __ATOMIC_RELAXED);
	if (v > 0)
		v = __atomic_sub_fetch(&gRefCount, 1, __ATOMIC_RELAXED);
	return v;
}

/* ---- Basic PlugIn lifecycle ---- */

static OSStatus STDMETHODCALLTYPE XnuAudio_Initialize(AudioServerPlugInDriverRef inDriver,
						      AudioServerPlugInHostRef inHost)
{
	(void)inDriver;
	pthread_mutex_lock(&gStateLock);
	gHost = inHost;
	mach_timebase_info_data_t tb = {0, 0};
	mach_timebase_info(&tb);
	Float64 ticksPerSec = 1e9 * (Float64)tb.denom / (Float64)(tb.numer ? tb.numer : 1);
	gHostTicksPerFrame = ticksPerSec / kSampleRate;

	if (!gNotifyQueue)
		gNotifyQueue = dispatch_queue_create("org.xnulinux.audio.notify", DISPATCH_QUEUE_SERIAL);
	if (!gNotifyPort && gNotifyQueue) {
		gNotifyPort = IONotificationPortCreate(kIOMainPortDefault);
		if (gNotifyPort)
			IONotificationPortSetDispatchQueue(gNotifyPort, gNotifyQueue);
	}

	ensure_iokit_connected_locked();
	(void)reload_catalog_locked();
	pthread_mutex_unlock(&gStateLock);

	arm_async_notify();
	return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE XnuAudio_CreateDevice(AudioServerPlugInDriverRef inDriver,
							CFDictionaryRef inDescription,
							const AudioServerPlugInClientInfo *inClientInfo,
							AudioObjectID *outDeviceObjectID)
{
	(void)inDriver; (void)inDescription; (void)inClientInfo; (void)outDeviceObjectID;
	return kAudioHardwareUnsupportedOperationError;
}

static OSStatus STDMETHODCALLTYPE XnuAudio_DestroyDevice(AudioServerPlugInDriverRef inDriver,
							 AudioObjectID inDeviceObjectID)
{
	(void)inDriver; (void)inDeviceObjectID;
	return kAudioHardwareUnsupportedOperationError;
}

static OSStatus STDMETHODCALLTYPE XnuAudio_AddDeviceClient(AudioServerPlugInDriverRef inDriver,
							   AudioObjectID inDeviceObjectID,
							   const AudioServerPlugInClientInfo *inClientInfo)
{
	(void)inDriver; (void)inDeviceObjectID; (void)inClientInfo;
	return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE XnuAudio_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver,
							      AudioObjectID inDeviceObjectID,
							      const AudioServerPlugInClientInfo *inClientInfo)
{
	(void)inDriver; (void)inDeviceObjectID; (void)inClientInfo;
	return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE XnuAudio_PerformDeviceConfigurationChange(
	AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
	UInt64 inChangeAction, void *inChangeInfo)
{
	(void)inDriver; (void)inDeviceObjectID; (void)inChangeAction; (void)inChangeInfo;
	return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE XnuAudio_AbortDeviceConfigurationChange(
	AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
	UInt64 inChangeAction, void *inChangeInfo)
{
	(void)inDriver; (void)inDeviceObjectID; (void)inChangeAction; (void)inChangeInfo;
	return kAudioHardwareNoError;
}

/* ---- Property helpers ---- */

static void fill_stream_asbd(AudioStreamBasicDescription *asbd)
{
	memset(asbd, 0, sizeof(*asbd));
	asbd->mSampleRate = kSampleRate;
	asbd->mFormatID = kAudioFormatLinearPCM;
	asbd->mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
	asbd->mBytesPerPacket = sizeof(Float32) * XNU_AUDIO_CHANNELS;
	asbd->mFramesPerPacket = 1;
	asbd->mBytesPerFrame = sizeof(Float32) * XNU_AUDIO_CHANNELS;
	asbd->mChannelsPerFrame = XNU_AUDIO_CHANNELS;
	asbd->mBitsPerChannel = 32;
}

static Boolean has_prop_plugin(const AudioObjectPropertyAddress *addr)
{
	switch (addr->mSelector) {
	case kAudioObjectPropertyBaseClass:
	case kAudioObjectPropertyClass:
	case kAudioObjectPropertyOwner:
	case kAudioObjectPropertyManufacturer:
	case kAudioObjectPropertyOwnedObjects:
	case kAudioPlugInPropertyDeviceList:
	case kAudioPlugInPropertyTranslateUIDToDevice:
	case kAudioPlugInPropertyResourceBundle:
		return true;
	default:
		return false;
	}
}

static Boolean has_prop_device(const AudioObjectPropertyAddress *addr)
{
	switch (addr->mSelector) {
	case kAudioObjectPropertyBaseClass:
	case kAudioObjectPropertyClass:
	case kAudioObjectPropertyOwner:
	case kAudioObjectPropertyName:
	case kAudioObjectPropertyManufacturer:
	case kAudioObjectPropertyOwnedObjects:
	case kAudioDevicePropertyDeviceUID:
	case kAudioDevicePropertyModelUID:
	case kAudioDevicePropertyTransportType:
	case kAudioDevicePropertyRelatedDevices:
	case kAudioDevicePropertyClockDomain:
	case kAudioDevicePropertyDeviceIsAlive:
	case kAudioDevicePropertyDeviceIsRunning:
	case kAudioDevicePropertyDeviceCanBeDefaultDevice:
	case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
	case kAudioDevicePropertyLatency:
	case kAudioDevicePropertyStreams:
	case kAudioObjectPropertyControlList:
	case kAudioDevicePropertySafetyOffset:
	case kAudioDevicePropertyNominalSampleRate:
	case kAudioDevicePropertyAvailableNominalSampleRates:
	case kAudioDevicePropertyIsHidden:
	case kAudioDevicePropertyZeroTimeStampPeriod:
	case kAudioDevicePropertyPreferredChannelsForStereo:
	case kAudioDevicePropertyPreferredChannelLayout:
		return true;
	default:
		return false;
	}
}

static Boolean has_prop_stream(const AudioObjectPropertyAddress *addr)
{
	switch (addr->mSelector) {
	case kAudioObjectPropertyBaseClass:
	case kAudioObjectPropertyClass:
	case kAudioObjectPropertyOwner:
	case kAudioObjectPropertyOwnedObjects:
	case kAudioStreamPropertyIsActive:
	case kAudioStreamPropertyDirection:
	case kAudioStreamPropertyTerminalType:
	case kAudioStreamPropertyStartingChannel:
	case kAudioStreamPropertyLatency:
	case kAudioStreamPropertyVirtualFormat:
	case kAudioStreamPropertyPhysicalFormat:
	case kAudioStreamPropertyAvailableVirtualFormats:
	case kAudioStreamPropertyAvailablePhysicalFormats:
		return true;
	default:
		return false;
	}
}

static Boolean has_prop_control(uint32_t sub, const AudioObjectPropertyAddress *addr)
{
	bool is_vol = (sub == kSub_OutVolume || sub == kSub_InVolume);
	switch (addr->mSelector) {
	case kAudioObjectPropertyBaseClass:
	case kAudioObjectPropertyClass:
	case kAudioObjectPropertyOwner:
	case kAudioObjectPropertyOwnedObjects:
	case kAudioControlPropertyScope:
	case kAudioControlPropertyElement:
		return true;
	case kAudioLevelControlPropertyScalarValue:
	case kAudioLevelControlPropertyDecibelValue:
	case kAudioLevelControlPropertyDecibelRange:
	case kAudioLevelControlPropertyConvertScalarToDecibels:
	case kAudioLevelControlPropertyConvertDecibelsToScalar:
		return is_vol;
	case kAudioBooleanControlPropertyValue:
		return !is_vol;
	default:
		return false;
	}
}

static Boolean STDMETHODCALLTYPE XnuAudio_HasProperty(
	AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientPID,
	const AudioObjectPropertyAddress *inAddress)
{
	(void)inDriver; (void)inClientPID;
	if (!inAddress)
		return false;
	if (inObjectID == kObjectID_PlugIn)
		return has_prop_plugin(inAddress);

	uint32_t slot = 0, sub = 0;
	if (!decode_obj_id(inObjectID, &slot, &sub))
		return false;
	pthread_mutex_lock(&gStateLock);
	bool valid = obj_valid_locked(slot, sub);
	pthread_mutex_unlock(&gStateLock);
	if (!valid)
		return false;

	switch (sub) {
	case kSub_Device:
		return has_prop_device(inAddress);
	case kSub_OutStream:
	case kSub_InStream:
		return has_prop_stream(inAddress);
	case kSub_OutVolume:
	case kSub_OutMute:
	case kSub_InVolume:
	case kSub_InMute:
		return has_prop_control(sub, inAddress);
	default:
		return false;
	}
}

static OSStatus STDMETHODCALLTYPE XnuAudio_IsPropertySettable(
	AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientPID,
	const AudioObjectPropertyAddress *inAddress, Boolean *outIsSettable)
{
	(void)inDriver; (void)inClientPID;
	if (!inAddress || !outIsSettable)
		return kAudioHardwareIllegalOperationError;
	*outIsSettable = false;
	if (inObjectID == kObjectID_PlugIn)
		return kAudioHardwareNoError;

	uint32_t slot = 0, sub = 0;
	if (!decode_obj_id(inObjectID, &slot, &sub))
		return kAudioHardwareBadObjectError;

	pthread_mutex_lock(&gStateLock);
	bool valid = obj_valid_locked(slot, sub);
	pthread_mutex_unlock(&gStateLock);
	if (!valid)
		return kAudioHardwareBadObjectError;

	if ((sub == kSub_OutVolume || sub == kSub_InVolume) &&
	    (inAddress->mSelector == kAudioLevelControlPropertyScalarValue ||
	     inAddress->mSelector == kAudioLevelControlPropertyDecibelValue)) {
		*outIsSettable = true;
	} else if ((sub == kSub_OutMute || sub == kSub_InMute) &&
		   inAddress->mSelector == kAudioBooleanControlPropertyValue) {
		*outIsSettable = true;
	}
	return kAudioHardwareNoError;
}

static UInt32 dev_scope_streams_count(const struct audio_dev_slot *d, AudioObjectPropertyScope scope)
{
	UInt32 n = 0;
	if (d->has_out && (scope == kAudioObjectPropertyScopeOutput || scope == kAudioObjectPropertyScopeGlobal))
		n++;
	if (d->has_in && (scope == kAudioObjectPropertyScopeInput || scope == kAudioObjectPropertyScopeGlobal))
		n++;
	return n;
}

static UInt32 dev_scope_controls_count(const struct audio_dev_slot *d, AudioObjectPropertyScope scope)
{
	return dev_scope_streams_count(d, scope) * 2U;
}

static OSStatus STDMETHODCALLTYPE XnuAudio_GetPropertyDataSize(
	AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientPID,
	const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize,
	const void *inQualifierData, UInt32 *outDataSize)
{
	(void)inDriver; (void)inClientPID; (void)inQualifierDataSize; (void)inQualifierData;
	if (!inAddress || !outDataSize)
		return kAudioHardwareIllegalOperationError;

	pthread_mutex_lock(&gStateLock);
	if (inObjectID == kObjectID_PlugIn) {
		OSStatus st = kAudioHardwareNoError;
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
		case kAudioObjectPropertyClass:
		case kAudioObjectPropertyOwner:
		case kAudioPlugInPropertyTranslateUIDToDevice:
			*outDataSize = sizeof(AudioObjectID);
			break;
		case kAudioObjectPropertyOwnedObjects:
		case kAudioPlugInPropertyDeviceList: {
			UInt32 n = collect_device_ids_locked(NULL, 0);
			*outDataSize = n * (UInt32)sizeof(AudioObjectID);
			break;
		}
		case kAudioObjectPropertyManufacturer:
		case kAudioPlugInPropertyResourceBundle:
			*outDataSize = sizeof(CFStringRef);
			break;
		default:
			st = kAudioHardwareUnknownPropertyError;
			break;
		}
		pthread_mutex_unlock(&gStateLock);
		return st;
	}

	uint32_t slot = 0, sub = 0;
	if (!decode_obj_id(inObjectID, &slot, &sub) || !obj_valid_locked(slot, sub)) {
		pthread_mutex_unlock(&gStateLock);
		return kAudioHardwareBadObjectError;
	}
	const struct audio_dev_slot *d = &gDevs[slot];
	OSStatus st = kAudioHardwareNoError;

	switch (sub) {
	case kSub_Device:
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
		case kAudioObjectPropertyClass:
		case kAudioObjectPropertyOwner:
		case kAudioDevicePropertyTransportType:
		case kAudioDevicePropertyClockDomain:
		case kAudioDevicePropertyDeviceIsAlive:
		case kAudioDevicePropertyDeviceIsRunning:
		case kAudioDevicePropertyDeviceCanBeDefaultDevice:
		case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
		case kAudioDevicePropertyLatency:
		case kAudioDevicePropertySafetyOffset:
		case kAudioDevicePropertyIsHidden:
		case kAudioDevicePropertyZeroTimeStampPeriod:
			*outDataSize = sizeof(UInt32);
			break;
		case kAudioObjectPropertyName:
		case kAudioObjectPropertyManufacturer:
		case kAudioDevicePropertyDeviceUID:
		case kAudioDevicePropertyModelUID:
			*outDataSize = sizeof(CFStringRef);
			break;
		case kAudioDevicePropertyRelatedDevices:
			*outDataSize = sizeof(AudioObjectID);
			break;
		case kAudioObjectPropertyOwnedObjects: {
			UInt32 ns = dev_scope_streams_count(d, inAddress->mScope);
			UInt32 nc = dev_scope_controls_count(d, inAddress->mScope);
			*outDataSize = (ns + nc) * (UInt32)sizeof(AudioObjectID);
			break;
		}
		case kAudioDevicePropertyStreams:
			*outDataSize = dev_scope_streams_count(d, inAddress->mScope) * (UInt32)sizeof(AudioObjectID);
			break;
		case kAudioObjectPropertyControlList:
			*outDataSize = dev_scope_controls_count(d, inAddress->mScope) * (UInt32)sizeof(AudioObjectID);
			break;
		case kAudioDevicePropertyNominalSampleRate:
			*outDataSize = sizeof(Float64);
			break;
		case kAudioDevicePropertyAvailableNominalSampleRates:
			*outDataSize = sizeof(AudioValueRange);
			break;
		case kAudioDevicePropertyPreferredChannelsForStereo:
			*outDataSize = 2 * sizeof(UInt32);
			break;
		case kAudioDevicePropertyPreferredChannelLayout:
			*outDataSize = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) +
						2 * sizeof(AudioChannelDescription));
			break;
		default:
			st = kAudioHardwareUnknownPropertyError;
			break;
		}
		break;

	case kSub_OutStream:
	case kSub_InStream:
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
		case kAudioObjectPropertyClass:
		case kAudioObjectPropertyOwner:
		case kAudioStreamPropertyIsActive:
		case kAudioStreamPropertyDirection:
		case kAudioStreamPropertyTerminalType:
		case kAudioStreamPropertyStartingChannel:
		case kAudioStreamPropertyLatency:
			*outDataSize = sizeof(UInt32);
			break;
		case kAudioObjectPropertyOwnedObjects:
			*outDataSize = 0;
			break;
		case kAudioStreamPropertyVirtualFormat:
		case kAudioStreamPropertyPhysicalFormat:
			*outDataSize = sizeof(AudioStreamBasicDescription);
			break;
		case kAudioStreamPropertyAvailableVirtualFormats:
		case kAudioStreamPropertyAvailablePhysicalFormats:
			*outDataSize = sizeof(AudioStreamRangedDescription);
			break;
		default:
			st = kAudioHardwareUnknownPropertyError;
			break;
		}
		break;

	case kSub_OutVolume:
	case kSub_OutMute:
	case kSub_InVolume:
	case kSub_InMute:
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
		case kAudioObjectPropertyClass:
		case kAudioObjectPropertyOwner:
		case kAudioControlPropertyScope:
		case kAudioControlPropertyElement:
		case kAudioBooleanControlPropertyValue:
			*outDataSize = sizeof(UInt32);
			break;
		case kAudioObjectPropertyOwnedObjects:
			*outDataSize = 0;
			break;
		case kAudioLevelControlPropertyScalarValue:
		case kAudioLevelControlPropertyDecibelValue:
		case kAudioLevelControlPropertyConvertScalarToDecibels:
		case kAudioLevelControlPropertyConvertDecibelsToScalar:
			*outDataSize = sizeof(Float32);
			break;
		case kAudioLevelControlPropertyDecibelRange:
			*outDataSize = sizeof(AudioValueRange);
			break;
		default:
			st = kAudioHardwareUnknownPropertyError;
			break;
		}
		break;

	default:
		st = kAudioHardwareBadObjectError;
		break;
	}

	pthread_mutex_unlock(&gStateLock);
	return st;
}

static OSStatus STDMETHODCALLTYPE XnuAudio_GetPropertyData(
	AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientPID,
	const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize,
	const void *inQualifierData, UInt32 inDataSize, UInt32 *outDataSize, void *outData)
{
	(void)inDriver; (void)inClientPID;
	if (!inAddress || !outDataSize || !outData)
		return kAudioHardwareIllegalOperationError;

	pthread_mutex_lock(&gStateLock);

	if (inObjectID == kObjectID_PlugIn) {
		OSStatus st = kAudioHardwareNoError;
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
			*(AudioClassID *)outData = kAudioObjectClassID;
			*outDataSize = sizeof(AudioClassID);
			break;
		case kAudioObjectPropertyClass:
			*(AudioClassID *)outData = kAudioPlugInClassID;
			*outDataSize = sizeof(AudioClassID);
			break;
		case kAudioObjectPropertyOwner:
			*(AudioObjectID *)outData = kAudioObjectUnknown;
			*outDataSize = sizeof(AudioObjectID);
			break;
		case kAudioObjectPropertyManufacturer:
			*(CFStringRef *)outData = CFSTR(kManufacturer);
			*outDataSize = sizeof(CFStringRef);
			break;
		case kAudioObjectPropertyOwnedObjects:
		case kAudioPlugInPropertyDeviceList: {
			UInt32 cap = inDataSize / (UInt32)sizeof(AudioObjectID);
			UInt32 n = collect_device_ids_locked((AudioObjectID *)outData, cap);
			if (n > cap)
				n = cap;
			*outDataSize = n * (UInt32)sizeof(AudioObjectID);
			break;
		}
		case kAudioPlugInPropertyTranslateUIDToDevice: {
			AudioObjectID id = kAudioObjectUnknown;
			if (inQualifierDataSize >= sizeof(CFStringRef) && inQualifierData) {
				CFStringRef uid = *(const CFStringRef *)inQualifierData;
				char ubuf[128];
				if (uid && CFStringGetCString(uid, ubuf, sizeof(ubuf), kCFStringEncodingUTF8)) {
					for (uint32_t i = 0; i < kTotalSlots; i++) {
						if (gDevs[i].present && strcmp(gDevs[i].uid, ubuf) == 0) {
							id = slot_obj_id(i, kSub_Device);
							break;
						}
					}
				}
			}
			*(AudioObjectID *)outData = id;
			*outDataSize = sizeof(AudioObjectID);
			break;
		}
		case kAudioPlugInPropertyResourceBundle:
			*(CFStringRef *)outData = CFSTR("");
			*outDataSize = sizeof(CFStringRef);
			break;
		default:
			st = kAudioHardwareUnknownPropertyError;
			break;
		}
		pthread_mutex_unlock(&gStateLock);
		return st;
	}

	uint32_t slot = 0, sub = 0;
	if (!decode_obj_id(inObjectID, &slot, &sub) || !obj_valid_locked(slot, sub)) {
		pthread_mutex_unlock(&gStateLock);
		return kAudioHardwareBadObjectError;
	}
	const struct audio_dev_slot *d = &gDevs[slot];
	OSStatus st = kAudioHardwareNoError;

	switch (sub) {
	case kSub_Device:
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
			*(AudioClassID *)outData = kAudioObjectClassID;
			*outDataSize = sizeof(AudioClassID);
			break;
		case kAudioObjectPropertyClass:
			*(AudioClassID *)outData = kAudioDeviceClassID;
			*outDataSize = sizeof(AudioClassID);
			break;
		case kAudioObjectPropertyOwner:
			*(AudioObjectID *)outData = kObjectID_PlugIn;
			*outDataSize = sizeof(AudioObjectID);
			break;
		case kAudioObjectPropertyName:
			*(CFStringRef *)outData = CFStringCreateWithCString(NULL, d->name, kCFStringEncodingUTF8);
			*outDataSize = sizeof(CFStringRef);
			break;
		case kAudioObjectPropertyManufacturer:
			*(CFStringRef *)outData = CFSTR(kManufacturer);
			*outDataSize = sizeof(CFStringRef);
			break;
		case kAudioDevicePropertyDeviceUID:
			*(CFStringRef *)outData = CFStringCreateWithCString(NULL, d->uid, kCFStringEncodingUTF8);
			*outDataSize = sizeof(CFStringRef);
			break;
		case kAudioDevicePropertyModelUID:
			*(CFStringRef *)outData = CFStringCreateWithCString(NULL, d->model_uid, kCFStringEncodingUTF8);
			*outDataSize = sizeof(CFStringRef);
			break;
		case kAudioDevicePropertyTransportType:
			*(UInt32 *)outData = coreaudio_transport(d->transport);
			*outDataSize = sizeof(UInt32);
			break;
		case kAudioDevicePropertyRelatedDevices:
			*(AudioObjectID *)outData = inObjectID;
			*outDataSize = sizeof(AudioObjectID);
			break;
		case kAudioDevicePropertyClockDomain:
			*(UInt32 *)outData = 0;
			*outDataSize = sizeof(UInt32);
			break;
		case kAudioDevicePropertyDeviceIsAlive:
			*(UInt32 *)outData = 1;
			*outDataSize = sizeof(UInt32);
			break;
		case kAudioDevicePropertyDeviceIsRunning:
			*(UInt32 *)outData = (d->io_users > 0) ? 1 : 0;
			*outDataSize = sizeof(UInt32);
			break;
		case kAudioDevicePropertyDeviceCanBeDefaultDevice:
			if (inAddress->mScope == kAudioObjectPropertyScopeOutput)
				*(UInt32 *)outData = d->has_out ? 1 : 0;
			else if (inAddress->mScope == kAudioObjectPropertyScopeInput)
				*(UInt32 *)outData = d->has_in ? 1 : 0;
			else
				*(UInt32 *)outData = 1;
			*outDataSize = sizeof(UInt32);
			break;
		case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
			if (inAddress->mScope == kAudioObjectPropertyScopeInput)
				*(UInt32 *)outData = 0;
			else
				*(UInt32 *)outData = d->has_out ? 1 : 0;
			*outDataSize = sizeof(UInt32);
			break;
		case kAudioDevicePropertyLatency:
			*(UInt32 *)outData = 0;
			*outDataSize = sizeof(UInt32);
			break;
		case kAudioDevicePropertySafetyOffset:
			*(UInt32 *)outData = 64;
			*outDataSize = sizeof(UInt32);
			break;
		case kAudioDevicePropertyIsHidden:
			*(UInt32 *)outData = 0;
			*outDataSize = sizeof(UInt32);
			break;
		case kAudioDevicePropertyZeroTimeStampPeriod:
			*(UInt32 *)outData = kRingFrames;
			*outDataSize = sizeof(UInt32);
			break;
		case kAudioDevicePropertyNominalSampleRate:
			*(Float64 *)outData = kSampleRate;
			*outDataSize = sizeof(Float64);
			break;
		case kAudioDevicePropertyAvailableNominalSampleRates: {
			AudioValueRange *r = (AudioValueRange *)outData;
			r->mMinimum = kSampleRate;
			r->mMaximum = kSampleRate;
			*outDataSize = sizeof(AudioValueRange);
			break;
		}
		case kAudioDevicePropertyStreams: {
			AudioObjectID *ids = (AudioObjectID *)outData;
			UInt32 cap = inDataSize / (UInt32)sizeof(AudioObjectID);
			UInt32 n = 0;
			if (d->has_out && (inAddress->mScope == kAudioObjectPropertyScopeOutput ||
					   inAddress->mScope == kAudioObjectPropertyScopeGlobal)) {
				if (n < cap) ids[n++] = slot_obj_id(slot, kSub_OutStream);
			}
			if (d->has_in && (inAddress->mScope == kAudioObjectPropertyScopeInput ||
					  inAddress->mScope == kAudioObjectPropertyScopeGlobal)) {
				if (n < cap) ids[n++] = slot_obj_id(slot, kSub_InStream);
			}
			*outDataSize = n * (UInt32)sizeof(AudioObjectID);
			break;
		}
		case kAudioObjectPropertyControlList: {
			AudioObjectID *ids = (AudioObjectID *)outData;
			UInt32 cap = inDataSize / (UInt32)sizeof(AudioObjectID);
			UInt32 n = 0;
			if (d->has_out && (inAddress->mScope == kAudioObjectPropertyScopeOutput ||
					   inAddress->mScope == kAudioObjectPropertyScopeGlobal)) {
				if (n < cap) ids[n++] = slot_obj_id(slot, kSub_OutVolume);
				if (n < cap) ids[n++] = slot_obj_id(slot, kSub_OutMute);
			}
			if (d->has_in && (inAddress->mScope == kAudioObjectPropertyScopeInput ||
					  inAddress->mScope == kAudioObjectPropertyScopeGlobal)) {
				if (n < cap) ids[n++] = slot_obj_id(slot, kSub_InVolume);
				if (n < cap) ids[n++] = slot_obj_id(slot, kSub_InMute);
			}
			*outDataSize = n * (UInt32)sizeof(AudioObjectID);
			break;
		}
		case kAudioObjectPropertyOwnedObjects: {
			AudioObjectID *ids = (AudioObjectID *)outData;
			UInt32 cap = inDataSize / (UInt32)sizeof(AudioObjectID);
			UInt32 n = 0;
			if (d->has_out && (inAddress->mScope == kAudioObjectPropertyScopeOutput ||
					   inAddress->mScope == kAudioObjectPropertyScopeGlobal)) {
				if (n < cap) ids[n++] = slot_obj_id(slot, kSub_OutStream);
				if (n < cap) ids[n++] = slot_obj_id(slot, kSub_OutVolume);
				if (n < cap) ids[n++] = slot_obj_id(slot, kSub_OutMute);
			}
			if (d->has_in && (inAddress->mScope == kAudioObjectPropertyScopeInput ||
					  inAddress->mScope == kAudioObjectPropertyScopeGlobal)) {
				if (n < cap) ids[n++] = slot_obj_id(slot, kSub_InStream);
				if (n < cap) ids[n++] = slot_obj_id(slot, kSub_InVolume);
				if (n < cap) ids[n++] = slot_obj_id(slot, kSub_InMute);
			}
			*outDataSize = n * (UInt32)sizeof(AudioObjectID);
			break;
		}
		case kAudioDevicePropertyPreferredChannelsForStereo: {
			UInt32 *ch = (UInt32 *)outData;
			ch[0] = 1;
			ch[1] = 2;
			*outDataSize = 2 * sizeof(UInt32);
			break;
		}
		case kAudioDevicePropertyPreferredChannelLayout: {
			UInt32 sz = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) +
					     2 * sizeof(AudioChannelDescription));
			if (inDataSize < sz) {
				st = kAudioHardwareBadPropertySizeError;
				break;
			}
			AudioChannelLayout *acl = (AudioChannelLayout *)outData;
			memset(acl, 0, sz);
			acl->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
			acl->mNumberChannelDescriptions = 2;
			acl->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
			acl->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
			*outDataSize = sz;
			break;
		}
		default:
			st = kAudioHardwareUnknownPropertyError;
			break;
		}
		break;

	case kSub_OutStream:
	case kSub_InStream: {
		bool is_in = (sub == kSub_InStream);
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
			*(AudioClassID *)outData = kAudioObjectClassID;
			*outDataSize = sizeof(AudioClassID);
			break;
		case kAudioObjectPropertyClass:
			*(AudioClassID *)outData = kAudioStreamClassID;
			*outDataSize = sizeof(AudioClassID);
			break;
		case kAudioObjectPropertyOwner:
			*(AudioObjectID *)outData = slot_obj_id(slot, kSub_Device);
			*outDataSize = sizeof(AudioObjectID);
			break;
		case kAudioObjectPropertyOwnedObjects:
			*outDataSize = 0;
			break;
		case kAudioStreamPropertyIsActive:
			*(UInt32 *)outData = 1;
			*outDataSize = sizeof(UInt32);
			break;
		case kAudioStreamPropertyDirection:
			*(UInt32 *)outData = is_in ? 1 : 0; /* 0 = output, 1 = input */
			*outDataSize = sizeof(UInt32);
			break;
		case kAudioStreamPropertyTerminalType:
			*(UInt32 *)outData = coreaudio_terminal(d->transport, is_in);
			*outDataSize = sizeof(UInt32);
			break;
		case kAudioStreamPropertyStartingChannel:
			*(UInt32 *)outData = 1;
			*outDataSize = sizeof(UInt32);
			break;
		case kAudioStreamPropertyLatency:
			*(UInt32 *)outData = 0;
			*outDataSize = sizeof(UInt32);
			break;
		case kAudioStreamPropertyVirtualFormat:
		case kAudioStreamPropertyPhysicalFormat:
			fill_stream_asbd((AudioStreamBasicDescription *)outData);
			*outDataSize = sizeof(AudioStreamBasicDescription);
			break;
		case kAudioStreamPropertyAvailableVirtualFormats:
		case kAudioStreamPropertyAvailablePhysicalFormats: {
			AudioStreamRangedDescription *rd = (AudioStreamRangedDescription *)outData;
			fill_stream_asbd(&rd->mFormat);
			rd->mSampleRateRange.mMinimum = kSampleRate;
			rd->mSampleRateRange.mMaximum = kSampleRate;
			*outDataSize = sizeof(AudioStreamRangedDescription);
			break;
		}
		default:
			st = kAudioHardwareUnknownPropertyError;
			break;
		}
		break;
	}

	case kSub_OutVolume:
	case kSub_OutMute:
	case kSub_InVolume:
	case kSub_InMute: {
		bool is_in = (sub == kSub_InVolume || sub == kSub_InMute);
		bool is_vol = (sub == kSub_OutVolume || sub == kSub_InVolume);
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
			*(AudioClassID *)outData = is_vol ? kAudioLevelControlClassID : kAudioBooleanControlClassID;
			*outDataSize = sizeof(AudioClassID);
			break;
		case kAudioObjectPropertyClass:
			*(AudioClassID *)outData = is_vol ? kAudioVolumeControlClassID : kAudioMuteControlClassID;
			*outDataSize = sizeof(AudioClassID);
			break;
		case kAudioObjectPropertyOwner:
			*(AudioObjectID *)outData = slot_obj_id(slot, kSub_Device);
			*outDataSize = sizeof(AudioObjectID);
			break;
		case kAudioObjectPropertyOwnedObjects:
			*outDataSize = 0;
			break;
		case kAudioControlPropertyScope:
			*(AudioObjectPropertyScope *)outData = is_in ? kAudioObjectPropertyScopeInput
								     : kAudioObjectPropertyScopeOutput;
			*outDataSize = sizeof(AudioObjectPropertyScope);
			break;
		case kAudioControlPropertyElement:
			*(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain;
			*outDataSize = sizeof(AudioObjectPropertyElement);
			break;
		case kAudioLevelControlPropertyScalarValue:
			*(Float32 *)outData = is_in ? d->in_volume : d->out_volume;
			*outDataSize = sizeof(Float32);
			break;
		case kAudioLevelControlPropertyDecibelValue:
			*(Float32 *)outData = scalar_to_db(is_in ? d->in_volume : d->out_volume);
			*outDataSize = sizeof(Float32);
			break;
		case kAudioLevelControlPropertyDecibelRange: {
			AudioValueRange *r = (AudioValueRange *)outData;
			r->mMinimum = kMinDB;
			r->mMaximum = kMaxDB;
			*outDataSize = sizeof(AudioValueRange);
			break;
		}
		case kAudioLevelControlPropertyConvertScalarToDecibels:
			*(Float32 *)outData = scalar_to_db(*(Float32 *)outData);
			*outDataSize = sizeof(Float32);
			break;
		case kAudioLevelControlPropertyConvertDecibelsToScalar:
			*(Float32 *)outData = db_to_scalar(*(Float32 *)outData);
			*outDataSize = sizeof(Float32);
			break;
		case kAudioBooleanControlPropertyValue:
			*(UInt32 *)outData = is_in ? d->in_mute : d->out_mute;
			*outDataSize = sizeof(UInt32);
			break;
		default:
			st = kAudioHardwareUnknownPropertyError;
			break;
		}
		break;
	}

	default:
		st = kAudioHardwareBadObjectError;
		break;
	}

	pthread_mutex_unlock(&gStateLock);
	return st;
}

static OSStatus STDMETHODCALLTYPE XnuAudio_SetPropertyData(
	AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientPID,
	const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize,
	const void *inQualifierData, UInt32 inDataSize, const void *inData)
{
	(void)inDriver; (void)inClientPID; (void)inQualifierDataSize; (void)inQualifierData;
	if (!inAddress || !inData)
		return kAudioHardwareIllegalOperationError;

	uint32_t slot = 0, sub = 0;
	if (!decode_obj_id(inObjectID, &slot, &sub))
		return kAudioHardwareBadObjectError;

	Boolean changed = false;
	AudioObjectPropertyAddress notify[2];
	UInt32 nnotify = 0;
	AudioServerPlugInHostRef host = NULL;

	pthread_mutex_lock(&gStateLock);
	if (!obj_valid_locked(slot, sub)) {
		pthread_mutex_unlock(&gStateLock);
		return kAudioHardwareBadObjectError;
	}
	struct audio_dev_slot *d = &gDevs[slot];
	host = gHost;

	if ((sub == kSub_OutVolume || sub == kSub_InVolume) && inDataSize >= sizeof(Float32)) {
		Float32 v = *(const Float32 *)inData;
		if (inAddress->mSelector == kAudioLevelControlPropertyDecibelValue)
			v = db_to_scalar(v);
		else if (inAddress->mSelector != kAudioLevelControlPropertyScalarValue) {
			pthread_mutex_unlock(&gStateLock);
			return kAudioHardwareUnsupportedOperationError;
		}
		if (v < 0.0f) v = 0.0f;
		if (v > 1.0f) v = 1.0f;
		Float32 *dst = (sub == kSub_InVolume) ? &d->in_volume : &d->out_volume;
		if (fabsf(*dst - v) > 1e-5f) {
			*dst = v;
			if ((sub == kSub_OutVolume && slot_obj_id(slot, kSub_Device) == gActiveOutDevID) ||
			    (sub == kSub_InVolume && slot_obj_id(slot, kSub_Device) == gActiveInDevID))
				sync_dev_controls_to_shm_locked(d);
			changed = true;
			notify[nnotify++] = (AudioObjectPropertyAddress){
				kAudioLevelControlPropertyScalarValue,
				kAudioObjectPropertyScopeGlobal,
				kAudioObjectPropertyElementMain,
			};
			notify[nnotify++] = (AudioObjectPropertyAddress){
				kAudioLevelControlPropertyDecibelValue,
				kAudioObjectPropertyScopeGlobal,
				kAudioObjectPropertyElementMain,
			};
		}
	} else if ((sub == kSub_OutMute || sub == kSub_InMute) &&
		   inAddress->mSelector == kAudioBooleanControlPropertyValue &&
		   inDataSize >= sizeof(UInt32)) {
		UInt32 v = (*(const UInt32 *)inData) ? 1 : 0;
		UInt32 *dst = (sub == kSub_InMute) ? &d->in_mute : &d->out_mute;
		if (*dst != v) {
			*dst = v;
			if ((sub == kSub_OutMute && slot_obj_id(slot, kSub_Device) == gActiveOutDevID) ||
			    (sub == kSub_InMute && slot_obj_id(slot, kSub_Device) == gActiveInDevID))
				sync_dev_controls_to_shm_locked(d);
			changed = true;
			notify[nnotify++] = (AudioObjectPropertyAddress){
				kAudioBooleanControlPropertyValue,
				kAudioObjectPropertyScopeGlobal,
				kAudioObjectPropertyElementMain,
			};
		}
	} else {
		pthread_mutex_unlock(&gStateLock);
		return kAudioHardwareUnsupportedOperationError;
	}
	pthread_mutex_unlock(&gStateLock);

	if (changed && host && nnotify)
		host->PropertiesChanged(host, inObjectID, nnotify, notify);
	return kAudioHardwareNoError;
}

/* ---- IO lifecycle & real-time audio callback ---- */

static OSStatus STDMETHODCALLTYPE XnuAudio_StartIO(
	AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID)
{
	(void)inDriver; (void)inClientID;
	uint32_t slot = 0, sub = 0;
	if (!decode_obj_id(inDeviceObjectID, &slot, &sub) || sub != kSub_Device)
		return kAudioHardwareBadObjectError;

	pthread_mutex_lock(&gStateLock);
	ensure_iokit_connected_locked();
	if (!obj_valid_locked(slot, kSub_Device)) {
		pthread_mutex_unlock(&gStateLock);
		return kAudioHardwareBadObjectError;
	}
	struct audio_dev_slot *d = &gDevs[slot];
	if (d->io_users == 0) {
		d->anchor_host_time = mach_absolute_time();
		d->timestamp_seed++;
	}
	d->io_users++;

	bool should_wake = false;
	if (d->has_out) {
		bool first_out = (gOutIOUsers == 0);
		gOutIOUsers++;
		gActiveOutDevID = inDeviceObjectID;
		if (gShm) {
			if (first_out) {
				uint64_t pw = __atomic_load_n(&gShm->play_write_pos, __ATOMIC_ACQUIRE);
				__atomic_store_n(&gShm->play_read_pos, pw, __ATOMIC_RELEASE);
			}
			if (d->slot_id &&
			    __atomic_load_n(&gShm->req_out_slot, __ATOMIC_ACQUIRE) != d->slot_id) {
				__atomic_store_n(&gShm->req_out_slot, d->slot_id, __ATOMIC_RELEASE);
				__atomic_add_fetch(&gShm->req_gen, 1U, __ATOMIC_ACQ_REL);
			}
			sync_dev_controls_to_shm_locked(d);
			__atomic_store_n(&gShm->play_active, 1U, __ATOMIC_RELEASE);
			should_wake = true;
		}
	}
	if (d->has_in) {
		bool first_in = (gInIOUsers == 0);
		gInIOUsers++;
		gActiveInDevID = inDeviceObjectID;
		if (gShm) {
			if (first_in) {
				uint64_t cw = __atomic_load_n(&gShm->cap_write_pos, __ATOMIC_ACQUIRE);
				__atomic_store_n(&gShm->cap_read_pos, cw, __ATOMIC_RELEASE);
			}
			if (d->slot_id &&
			    __atomic_load_n(&gShm->req_in_slot, __ATOMIC_ACQUIRE) != d->slot_id) {
				__atomic_store_n(&gShm->req_in_slot, d->slot_id, __ATOMIC_RELEASE);
				__atomic_add_fetch(&gShm->req_gen, 1U, __ATOMIC_ACQ_REL);
			}
			sync_dev_controls_to_shm_locked(d);
			__atomic_store_n(&gShm->cap_active, 1U, __ATOMIC_RELEASE);
			should_wake = true;
		}
	}
	pthread_mutex_unlock(&gStateLock);

	if (should_wake)
		wake_host_audio();
	return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE XnuAudio_StopIO(
	AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID)
{
	(void)inDriver; (void)inClientID;
	uint32_t slot = 0, sub = 0;
	if (!decode_obj_id(inDeviceObjectID, &slot, &sub) || sub != kSub_Device)
		return kAudioHardwareBadObjectError;

	bool should_wake = false;
	pthread_mutex_lock(&gStateLock);
	struct audio_dev_slot *d = &gDevs[slot];
	if (d->io_users > 0)
		d->io_users--;

	if (d->has_out && gOutIOUsers > 0) {
		gOutIOUsers--;
		if (gOutIOUsers == 0) {
			gActiveOutDevID = kAudioObjectUnknown;
			if (gShm) {
				__atomic_store_n(&gShm->play_active, 0U, __ATOMIC_RELEASE);
				should_wake = true;
			}
		} else if (gActiveOutDevID == inDeviceObjectID) {
			gActiveOutDevID = kAudioObjectUnknown;
			for (uint32_t i = 0; i < kTotalSlots; i++) {
				if (gDevs[i].present && gDevs[i].has_out && gDevs[i].io_users > 0) {
					gActiveOutDevID = slot_obj_id(i, kSub_Device);
					if (gShm && gDevs[i].slot_id) {
						__atomic_store_n(&gShm->req_out_slot, gDevs[i].slot_id, __ATOMIC_RELEASE);
						__atomic_add_fetch(&gShm->req_gen, 1U, __ATOMIC_ACQ_REL);
						should_wake = true;
					}
					break;
				}
			}
		}
	}
	if (d->has_in && gInIOUsers > 0) {
		gInIOUsers--;
		if (gInIOUsers == 0) {
			gActiveInDevID = kAudioObjectUnknown;
			if (gShm) {
				__atomic_store_n(&gShm->cap_active, 0U, __ATOMIC_RELEASE);
				should_wake = true;
			}
		} else if (gActiveInDevID == inDeviceObjectID) {
			gActiveInDevID = kAudioObjectUnknown;
			for (uint32_t i = 0; i < kTotalSlots; i++) {
				if (gDevs[i].present && gDevs[i].has_in && gDevs[i].io_users > 0) {
					gActiveInDevID = slot_obj_id(i, kSub_Device);
					if (gShm && gDevs[i].slot_id) {
						__atomic_store_n(&gShm->req_in_slot, gDevs[i].slot_id, __ATOMIC_RELEASE);
						__atomic_add_fetch(&gShm->req_gen, 1U, __ATOMIC_ACQ_REL);
						should_wake = true;
					}
					break;
				}
			}
		}
	}
	pthread_mutex_unlock(&gStateLock);

	if (should_wake)
		wake_host_audio();
	return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE XnuAudio_GetZeroTimeStamp(
	AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID,
	Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed)
{
	(void)inDriver; (void)inClientID;
	uint32_t slot = 0, sub = 0;
	if (!decode_obj_id(inDeviceObjectID, &slot, &sub) || sub != kSub_Device)
		return kAudioHardwareBadObjectError;
	UInt64 anchor = __atomic_load_n(&gDevs[slot].anchor_host_time, __ATOMIC_RELAXED);
	UInt64 seed = __atomic_load_n(&gDevs[slot].timestamp_seed, __ATOMIC_RELAXED);
	UInt64 now = mach_absolute_time();
	Float64 hostTicksPerPeriod = gHostTicksPerFrame * (Float64)kRingFrames;
	UInt64 periods = (now > anchor && hostTicksPerPeriod > 0.0)
			     ? (UInt64)((Float64)(now - anchor) / hostTicksPerPeriod)
			     : 0;
	*outSampleTime = (Float64)(periods * kRingFrames);
	*outHostTime = anchor + (UInt64)((Float64)periods * hostTicksPerPeriod);
	*outSeed = seed ? seed : 1;
	return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE XnuAudio_WillDoIOOperation(
	AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID,
	UInt32 inOperationID, Boolean *outWillDo, Boolean *outWillDoInPlace)
{
	(void)inDriver; (void)inClientID;
	uint32_t slot = 0, sub = 0;
	bool will = false;
	if (decode_obj_id(inDeviceObjectID, &slot, &sub) && sub == kSub_Device && gDevs[slot].present) {
		if (inOperationID == kAudioServerPlugInIOOperationWriteMix && gDevs[slot].has_out)
			will = true;
		else if (inOperationID == kAudioServerPlugInIOOperationReadInput && gDevs[slot].has_in)
			will = true;
	}
	if (outWillDo) *outWillDo = will;
	if (outWillDoInPlace) *outWillDoInPlace = true;
	return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE XnuAudio_BeginIOOperation(
	AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID,
	UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo)
{
	(void)inDriver; (void)inDeviceObjectID; (void)inClientID;
	(void)inOperationID; (void)inIOBufferFrameSize; (void)inIOCycleInfo;
	return kAudioHardwareNoError;
}

static inline int16_t f32_to_s16(Float32 x)
{
	if (x > 1.0f) x = 1.0f;
	else if (x < -1.0f) x = -1.0f;
	return (int16_t)(x * 32767.0f);
}

static OSStatus STDMETHODCALLTYPE XnuAudio_DoIOOperation(
	AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
	AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID,
	UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo,
	void *ioMainBuffer, void *ioSecondaryBuffer)
{
	(void)inDriver; (void)inStreamObjectID;
	(void)inClientID; (void)inIOCycleInfo; (void)ioSecondaryBuffer;
	if (!ioMainBuffer || !inIOBufferFrameSize)
		return kAudioHardwareNoError;

	uint32_t slot = 0, sub = 0;
	if (!decode_obj_id(inDeviceObjectID, &slot, &sub) || sub != kSub_Device)
		return kAudioHardwareBadObjectError;

	struct xnu_audio_shm_hdr *shm = gShm;
	Float32 *buf = (Float32 *)ioMainBuffer;

	if (inOperationID == kAudioServerPlugInIOOperationWriteMix) {
		if (!shm || __atomic_load_n(&gActiveOutDevID, __ATOMIC_RELAXED) != inDeviceObjectID)
			return kAudioHardwareNoError;
		Float32 gain = scalar_to_gain(gDevs[slot].out_volume, gDevs[slot].out_mute);
		uint64_t wpos = __atomic_load_n(&shm->play_write_pos, __ATOMIC_RELAXED);
		uint64_t rpos = __atomic_load_n(&shm->play_read_pos, __ATOMIC_ACQUIRE);
		uint64_t used = wpos - rpos;
		/* If host fell far behind (or paused), drop stale buffer cleanly */
		if (used + inIOBufferFrameSize > XNU_AUDIO_RING_FRAMES) {
			rpos = wpos;
			__atomic_store_n(&shm->play_read_pos, rpos, __ATOMIC_RELEASE);
			used = 0;
		}
		int16_t *ring = xnu_audio_play_ring(shm);
		for (UInt32 i = 0; i < inIOBufferFrameSize; i++) {
			uint32_t idx = (uint32_t)((wpos + i) & XNU_AUDIO_RING_MASK) * 2U;
			ring[idx]     = f32_to_s16(buf[i * 2U]     * gain);
			ring[idx + 1] = f32_to_s16(buf[i * 2U + 1] * gain);
		}
		__atomic_store_n(&shm->play_write_pos, wpos + inIOBufferFrameSize, __ATOMIC_RELEASE);
		if (used == 0)
			wake_host_audio();
	} else if (inOperationID == kAudioServerPlugInIOOperationReadInput) {
		if (!shm || __atomic_load_n(&gActiveInDevID, __ATOMIC_RELAXED) != inDeviceObjectID) {
			memset(buf, 0, (size_t)inIOBufferFrameSize * 2U * sizeof(Float32));
			return kAudioHardwareNoError;
		}
		Float32 gain = scalar_to_gain(gDevs[slot].in_volume, gDevs[slot].in_mute);
		uint64_t wpos = __atomic_load_n(&shm->cap_write_pos, __ATOMIC_ACQUIRE);
		uint64_t rpos = __atomic_load_n(&shm->cap_read_pos, __ATOMIC_RELAXED);
		uint64_t avail = (wpos > rpos) ? (wpos - rpos) : 0;
		if (avail > XNU_AUDIO_RING_FRAMES) {
			rpos = wpos - inIOBufferFrameSize;
			avail = inIOBufferFrameSize;
		}
		UInt32 take = (avail < inIOBufferFrameSize) ? (UInt32)avail : inIOBufferFrameSize;
		int16_t *ring = xnu_audio_cap_ring(shm);
		const Float32 inv = gain / 32768.0f;
		for (UInt32 i = 0; i < take; i++) {
			uint32_t idx = (uint32_t)((rpos + i) & XNU_AUDIO_RING_MASK) * 2U;
			buf[i * 2U]     = (Float32)ring[idx]     * inv;
			buf[i * 2U + 1] = (Float32)ring[idx + 1] * inv;
		}
		if (take < inIOBufferFrameSize) {
			memset(buf + take * 2U, 0, (size_t)(inIOBufferFrameSize - take) * 2U * sizeof(Float32));
		}
		__atomic_store_n(&shm->cap_read_pos, rpos + take, __ATOMIC_RELEASE);
	}
	return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE XnuAudio_EndIOOperation(
	AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID,
	UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo)
{
	(void)inDriver; (void)inDeviceObjectID; (void)inClientID;
	(void)inOperationID; (void)inIOBufferFrameSize; (void)inIOCycleInfo;
	return kAudioHardwareNoError;
}

static AudioServerPlugInDriverInterface gDriverInterface = {
	._reserved                      = NULL,
	.QueryInterface                 = XnuAudio_QueryInterface,
	.AddRef                         = XnuAudio_AddRef,
	.Release                        = XnuAudio_Release,
	.Initialize                     = XnuAudio_Initialize,
	.CreateDevice                   = XnuAudio_CreateDevice,
	.DestroyDevice                  = XnuAudio_DestroyDevice,
	.AddDeviceClient                = XnuAudio_AddDeviceClient,
	.RemoveDeviceClient             = XnuAudio_RemoveDeviceClient,
	.PerformDeviceConfigurationChange = XnuAudio_PerformDeviceConfigurationChange,
	.AbortDeviceConfigurationChange = XnuAudio_AbortDeviceConfigurationChange,
	.HasProperty                    = XnuAudio_HasProperty,
	.IsPropertySettable             = XnuAudio_IsPropertySettable,
	.GetPropertyDataSize            = XnuAudio_GetPropertyDataSize,
	.GetPropertyData                = XnuAudio_GetPropertyData,
	.SetPropertyData                = XnuAudio_SetPropertyData,
	.StartIO                        = XnuAudio_StartIO,
	.StopIO                         = XnuAudio_StopIO,
	.GetZeroTimeStamp               = XnuAudio_GetZeroTimeStamp,
	.WillDoIOOperation              = XnuAudio_WillDoIOOperation,
	.BeginIOOperation               = XnuAudio_BeginIOOperation,
	.DoIOOperation                  = XnuAudio_DoIOOperation,
	.EndIOOperation                 = XnuAudio_EndIOOperation,
};

__attribute__((visibility("default")))
void *XnuAudio_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID)
{
	(void)inAllocator;
	if (!inRequestedTypeUUID || !CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID))
		return NULL;
	__atomic_add_fetch(&gRefCount, 1, __ATOMIC_RELAXED);
	return &gDriverInterfacePtr;
}
