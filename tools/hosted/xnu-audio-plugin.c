// SPDX-License-Identifier: GPL-2.0-only
/*
 * XnuAudio.driver: macOS CoreAudio HAL AudioServerPlugIn for xnulinux.
 *
 * Runs inside Apple's unmodified coreaudiod (/Library/Audio/Plug-Ins/HAL/XnuAudio.driver)
 * and maps the zero-copy shared-memory audio ring exposed by kexts/XnuAudio
 * (IOAudioEngineUserClient). Exposes a native built-in 48 kHz stereo output +
 * microphone input device with master volume and mute controls.
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>

#include "xnu_audio_shm.h"

#define kDevice_UID       "org.xnulinux.audio.device"
#define kDevice_ModelUID  "org.xnulinux.audio.model"
#define kDevice_Name      "xnulinux Audio"
#define kManufacturer     "xnulinux"

enum {
	kObjectID_PlugIn        = kAudioObjectPlugInObject,
	kObjectID_Device        = 2,
	kObjectID_Stream_Output = 3,
	kObjectID_Stream_Input  = 4,
	kObjectID_Volume_Output = 5,
	kObjectID_Mute_Output   = 6,
	kObjectID_Volume_Input  = 7,
	kObjectID_Mute_Input    = 8,
};

static const Float64 kSampleRate = (Float64)XNU_AUDIO_SAMPLE_RATE;
static const UInt32  kRingFrames = XNU_AUDIO_RING_FRAMES;
static const Float32 kMinDB      = -60.0f;
static const Float32 kMaxDB      = 0.0f;

static pthread_mutex_t gStateLock = PTHREAD_MUTEX_INITIALIZER;
static AudioServerPlugInHostRef gHost = NULL;
static UInt32 gRefCount = 0;

static io_connect_t gAudioConn = IO_OBJECT_NULL;
static struct xnu_audio_shm_hdr *gShm = NULL;
static mach_vm_size_t gShmSize = 0;

static UInt32 gIOUsers = 0;
static UInt64 gAnchorHostTime = 0;
static Float64 gHostTicksPerFrame = 0.0;
static UInt64 gTimeStampSeed = 1;

static Float32 gOutVolume = 1.0f;
static UInt32  gOutMute   = 0;
static Float32 gInVolume  = 1.0f;
static UInt32  gInMute    = 0;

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

static void ensure_iokit_connected(void)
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

static void sync_controls_to_shm(void)
{
	if (!gShm)
		return;
	__atomic_store_n(&gShm->out_volume_q16, (uint32_t)(gOutVolume * 65536.0f + 0.5f), __ATOMIC_RELEASE);
	__atomic_store_n(&gShm->out_mute, gOutMute, __ATOMIC_RELEASE);
	__atomic_store_n(&gShm->in_volume_q16, (uint32_t)(gInVolume * 65536.0f + 0.5f), __ATOMIC_RELEASE);
	__atomic_store_n(&gShm->in_mute, gInMute, __ATOMIC_RELEASE);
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
	ensure_iokit_connected();
	sync_controls_to_shm();
	pthread_mutex_unlock(&gStateLock);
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

static Boolean has_prop_control(AudioObjectID obj, const AudioObjectPropertyAddress *addr)
{
	bool is_vol = (obj == kObjectID_Volume_Output || obj == kObjectID_Volume_Input);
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
	if (!inAddress) return false;
	switch (inObjectID) {
	case kObjectID_PlugIn:
		return has_prop_plugin(inAddress);
	case kObjectID_Device:
		return has_prop_device(inAddress);
	case kObjectID_Stream_Output:
	case kObjectID_Stream_Input:
		return has_prop_stream(inAddress);
	case kObjectID_Volume_Output:
	case kObjectID_Mute_Output:
	case kObjectID_Volume_Input:
	case kObjectID_Mute_Input:
		return has_prop_control(inObjectID, inAddress);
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
	if ((inObjectID == kObjectID_Volume_Output || inObjectID == kObjectID_Volume_Input) &&
	    (inAddress->mSelector == kAudioLevelControlPropertyScalarValue ||
	     inAddress->mSelector == kAudioLevelControlPropertyDecibelValue)) {
		*outIsSettable = true;
	} else if ((inObjectID == kObjectID_Mute_Output || inObjectID == kObjectID_Mute_Input) &&
		   inAddress->mSelector == kAudioBooleanControlPropertyValue) {
		*outIsSettable = true;
	}
	return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE XnuAudio_GetPropertyDataSize(
	AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientPID,
	const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize,
	const void *inQualifierData, UInt32 *outDataSize)
{
	(void)inDriver; (void)inClientPID; (void)inQualifierDataSize; (void)inQualifierData;
	if (!inAddress || !outDataSize)
		return kAudioHardwareIllegalOperationError;

	switch (inObjectID) {
	case kObjectID_PlugIn:
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
		case kAudioObjectPropertyClass:
		case kAudioObjectPropertyOwner:
		case kAudioObjectPropertyOwnedObjects:
		case kAudioPlugInPropertyDeviceList:
		case kAudioPlugInPropertyTranslateUIDToDevice:
			*outDataSize = sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyManufacturer:
		case kAudioPlugInPropertyResourceBundle:
			*outDataSize = sizeof(CFStringRef);
			return kAudioHardwareNoError;
		default:
			return kAudioHardwareUnknownPropertyError;
		}
	case kObjectID_Device:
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
			return kAudioHardwareNoError;
		case kAudioObjectPropertyName:
		case kAudioObjectPropertyManufacturer:
		case kAudioDevicePropertyDeviceUID:
		case kAudioDevicePropertyModelUID:
			*outDataSize = sizeof(CFStringRef);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyRelatedDevices:
			*outDataSize = sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwnedObjects:
			if (inAddress->mScope == kAudioObjectPropertyScopeOutput ||
			    inAddress->mScope == kAudioObjectPropertyScopeInput)
				*outDataSize = 3 * sizeof(AudioObjectID);
			else
				*outDataSize = 6 * sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyStreams:
			if (inAddress->mScope == kAudioObjectPropertyScopeOutput ||
			    inAddress->mScope == kAudioObjectPropertyScopeInput)
				*outDataSize = sizeof(AudioObjectID);
			else
				*outDataSize = 2 * sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyControlList:
			if (inAddress->mScope == kAudioObjectPropertyScopeOutput ||
			    inAddress->mScope == kAudioObjectPropertyScopeInput)
				*outDataSize = 2 * sizeof(AudioObjectID);
			else
				*outDataSize = 4 * sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyNominalSampleRate:
			*outDataSize = sizeof(Float64);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyAvailableNominalSampleRates:
			*outDataSize = sizeof(AudioValueRange);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyPreferredChannelsForStereo:
			*outDataSize = 2 * sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyPreferredChannelLayout:
			*outDataSize = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) +
						2 * sizeof(AudioChannelDescription));
			return kAudioHardwareNoError;
		default:
			return kAudioHardwareUnknownPropertyError;
		}
	case kObjectID_Stream_Output:
	case kObjectID_Stream_Input:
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
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwnedObjects:
			*outDataSize = 0;
			return kAudioHardwareNoError;
		case kAudioStreamPropertyVirtualFormat:
		case kAudioStreamPropertyPhysicalFormat:
			*outDataSize = sizeof(AudioStreamBasicDescription);
			return kAudioHardwareNoError;
		case kAudioStreamPropertyAvailableVirtualFormats:
		case kAudioStreamPropertyAvailablePhysicalFormats:
			*outDataSize = sizeof(AudioStreamRangedDescription);
			return kAudioHardwareNoError;
		default:
			return kAudioHardwareUnknownPropertyError;
		}
	case kObjectID_Volume_Output:
	case kObjectID_Mute_Output:
	case kObjectID_Volume_Input:
	case kObjectID_Mute_Input:
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
		case kAudioObjectPropertyClass:
		case kAudioObjectPropertyOwner:
		case kAudioControlPropertyScope:
		case kAudioControlPropertyElement:
		case kAudioBooleanControlPropertyValue:
			*outDataSize = sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwnedObjects:
			*outDataSize = 0;
			return kAudioHardwareNoError;
		case kAudioLevelControlPropertyScalarValue:
		case kAudioLevelControlPropertyDecibelValue:
		case kAudioLevelControlPropertyConvertScalarToDecibels:
		case kAudioLevelControlPropertyConvertDecibelsToScalar:
			*outDataSize = sizeof(Float32);
			return kAudioHardwareNoError;
		case kAudioLevelControlPropertyDecibelRange:
			*outDataSize = sizeof(AudioValueRange);
			return kAudioHardwareNoError;
		default:
			return kAudioHardwareUnknownPropertyError;
		}
	default:
		return kAudioHardwareBadObjectError;
	}
}

static OSStatus STDMETHODCALLTYPE XnuAudio_GetPropertyData(
	AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientPID,
	const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize,
	const void *inQualifierData, UInt32 inDataSize, UInt32 *outDataSize, void *outData)
{
	(void)inDriver; (void)inClientPID;
	if (!inAddress || !outDataSize || !outData)
		return kAudioHardwareIllegalOperationError;

	switch (inObjectID) {
	case kObjectID_PlugIn:
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
			*(AudioClassID *)outData = kAudioObjectClassID;
			*outDataSize = sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyClass:
			*(AudioClassID *)outData = kAudioPlugInClassID;
			*outDataSize = sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwner:
			*(AudioObjectID *)outData = kAudioObjectUnknown;
			*outDataSize = sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyManufacturer:
			*(CFStringRef *)outData = CFSTR(kManufacturer);
			*outDataSize = sizeof(CFStringRef);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwnedObjects:
		case kAudioPlugInPropertyDeviceList:
			*(AudioObjectID *)outData = kObjectID_Device;
			*outDataSize = sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioPlugInPropertyTranslateUIDToDevice: {
			AudioObjectID id = kAudioObjectUnknown;
			if (inQualifierDataSize >= sizeof(CFStringRef) && inQualifierData) {
				CFStringRef uid = *(const CFStringRef *)inQualifierData;
				if (uid && CFEqual(uid, CFSTR(kDevice_UID)))
					id = kObjectID_Device;
			}
			*(AudioObjectID *)outData = id;
			*outDataSize = sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		}
		case kAudioPlugInPropertyResourceBundle:
			*(CFStringRef *)outData = CFSTR("");
			*outDataSize = sizeof(CFStringRef);
			return kAudioHardwareNoError;
		default:
			return kAudioHardwareUnknownPropertyError;
		}

	case kObjectID_Device:
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
			*(AudioClassID *)outData = kAudioObjectClassID;
			*outDataSize = sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyClass:
			*(AudioClassID *)outData = kAudioDeviceClassID;
			*outDataSize = sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwner:
			*(AudioObjectID *)outData = kObjectID_PlugIn;
			*outDataSize = sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyName:
			*(CFStringRef *)outData = CFSTR(kDevice_Name);
			*outDataSize = sizeof(CFStringRef);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyManufacturer:
			*(CFStringRef *)outData = CFSTR(kManufacturer);
			*outDataSize = sizeof(CFStringRef);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyDeviceUID:
			*(CFStringRef *)outData = CFSTR(kDevice_UID);
			*outDataSize = sizeof(CFStringRef);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyModelUID:
			*(CFStringRef *)outData = CFSTR(kDevice_ModelUID);
			*outDataSize = sizeof(CFStringRef);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyTransportType:
			*(UInt32 *)outData = kAudioDeviceTransportTypeBuiltIn;
			*outDataSize = sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyRelatedDevices:
			*(AudioObjectID *)outData = kObjectID_Device;
			*outDataSize = sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyClockDomain:
			*(UInt32 *)outData = 0;
			*outDataSize = sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyDeviceIsAlive:
			*(UInt32 *)outData = 1;
			*outDataSize = sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyDeviceIsRunning:
			*(UInt32 *)outData = (__atomic_load_n(&gIOUsers, __ATOMIC_ACQUIRE) > 0) ? 1U : 0U;
			*outDataSize = sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyDeviceCanBeDefaultDevice:
			*(UInt32 *)outData = 1;
			*outDataSize = sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
			*(UInt32 *)outData = (inAddress->mScope == kAudioObjectPropertyScopeInput) ? 0U : 1U;
			*outDataSize = sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyLatency:
			*(UInt32 *)outData = 256;
			*outDataSize = sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioDevicePropertySafetyOffset:
			*(UInt32 *)outData = 128;
			*outDataSize = sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyIsHidden:
			*(UInt32 *)outData = 0;
			*outDataSize = sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyZeroTimeStampPeriod:
			*(UInt32 *)outData = kRingFrames;
			*outDataSize = sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwnedObjects: {
			AudioObjectID *dst = (AudioObjectID *)outData;
			UInt32 cap = inDataSize / sizeof(AudioObjectID);
			AudioObjectID items[6];
			UInt32 cnt = 0;
			if (inAddress->mScope == kAudioObjectPropertyScopeOutput) {
				items[cnt++] = kObjectID_Stream_Output;
				items[cnt++] = kObjectID_Volume_Output;
				items[cnt++] = kObjectID_Mute_Output;
			} else if (inAddress->mScope == kAudioObjectPropertyScopeInput) {
				items[cnt++] = kObjectID_Stream_Input;
				items[cnt++] = kObjectID_Volume_Input;
				items[cnt++] = kObjectID_Mute_Input;
			} else {
				items[cnt++] = kObjectID_Stream_Output;
				items[cnt++] = kObjectID_Stream_Input;
				items[cnt++] = kObjectID_Volume_Output;
				items[cnt++] = kObjectID_Mute_Output;
				items[cnt++] = kObjectID_Volume_Input;
				items[cnt++] = kObjectID_Mute_Input;
			}
			UInt32 n = cnt < cap ? cnt : cap;
			memcpy(dst, items, n * sizeof(AudioObjectID));
			*outDataSize = n * sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		}
		case kAudioDevicePropertyStreams: {
			AudioObjectID *dst = (AudioObjectID *)outData;
			UInt32 cap = inDataSize / sizeof(AudioObjectID);
			AudioObjectID items[2];
			UInt32 cnt = 0;
			if (inAddress->mScope == kAudioObjectPropertyScopeOutput) {
				items[cnt++] = kObjectID_Stream_Output;
			} else if (inAddress->mScope == kAudioObjectPropertyScopeInput) {
				items[cnt++] = kObjectID_Stream_Input;
			} else {
				items[cnt++] = kObjectID_Stream_Output;
				items[cnt++] = kObjectID_Stream_Input;
			}
			UInt32 n = cnt < cap ? cnt : cap;
			memcpy(dst, items, n * sizeof(AudioObjectID));
			*outDataSize = n * sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		}
		case kAudioObjectPropertyControlList: {
			AudioObjectID *dst = (AudioObjectID *)outData;
			UInt32 cap = inDataSize / sizeof(AudioObjectID);
			AudioObjectID items[4];
			UInt32 cnt = 0;
			if (inAddress->mScope == kAudioObjectPropertyScopeOutput) {
				items[cnt++] = kObjectID_Volume_Output;
				items[cnt++] = kObjectID_Mute_Output;
			} else if (inAddress->mScope == kAudioObjectPropertyScopeInput) {
				items[cnt++] = kObjectID_Volume_Input;
				items[cnt++] = kObjectID_Mute_Input;
			} else {
				items[cnt++] = kObjectID_Volume_Output;
				items[cnt++] = kObjectID_Mute_Output;
				items[cnt++] = kObjectID_Volume_Input;
				items[cnt++] = kObjectID_Mute_Input;
			}
			UInt32 n = cnt < cap ? cnt : cap;
			memcpy(dst, items, n * sizeof(AudioObjectID));
			*outDataSize = n * sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		}
		case kAudioDevicePropertyNominalSampleRate:
			*(Float64 *)outData = kSampleRate;
			*outDataSize = sizeof(Float64);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyAvailableNominalSampleRates: {
			AudioValueRange r = { kSampleRate, kSampleRate };
			*(AudioValueRange *)outData = r;
			*outDataSize = sizeof(AudioValueRange);
			return kAudioHardwareNoError;
		}
		case kAudioDevicePropertyPreferredChannelsForStereo: {
			UInt32 *ch = (UInt32 *)outData;
			ch[0] = 1;
			ch[1] = 2;
			*outDataSize = 2 * sizeof(UInt32);
			return kAudioHardwareNoError;
		}
		case kAudioDevicePropertyPreferredChannelLayout: {
			AudioChannelLayout *acl = (AudioChannelLayout *)outData;
			UInt32 need = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) +
					       2 * sizeof(AudioChannelDescription));
			if (inDataSize < need)
				return kAudioHardwareBadPropertySizeError;
			memset(acl, 0, need);
			acl->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
			acl->mNumberChannelDescriptions = 2;
			acl->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
			acl->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
			*outDataSize = need;
			return kAudioHardwareNoError;
		}
		default:
			return kAudioHardwareUnknownPropertyError;
		}

	case kObjectID_Stream_Output:
	case kObjectID_Stream_Input: {
		bool is_in = (inObjectID == kObjectID_Stream_Input);
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
			*(AudioClassID *)outData = kAudioObjectClassID;
			*outDataSize = sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyClass:
			*(AudioClassID *)outData = kAudioStreamClassID;
			*outDataSize = sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwner:
			*(AudioObjectID *)outData = kObjectID_Device;
			*outDataSize = sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwnedObjects:
			*outDataSize = 0;
			return kAudioHardwareNoError;
		case kAudioStreamPropertyIsActive:
			*(UInt32 *)outData = 1;
			*outDataSize = sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioStreamPropertyDirection:
			*(UInt32 *)outData = is_in ? 1U : 0U;
			*outDataSize = sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioStreamPropertyTerminalType:
			*(UInt32 *)outData = is_in ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker;
			*outDataSize = sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioStreamPropertyStartingChannel:
			*(UInt32 *)outData = 1;
			*outDataSize = sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioStreamPropertyLatency:
			*(UInt32 *)outData = 0;
			*outDataSize = sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioStreamPropertyVirtualFormat:
		case kAudioStreamPropertyPhysicalFormat:
			fill_stream_asbd((AudioStreamBasicDescription *)outData);
			*outDataSize = sizeof(AudioStreamBasicDescription);
			return kAudioHardwareNoError;
		case kAudioStreamPropertyAvailableVirtualFormats:
		case kAudioStreamPropertyAvailablePhysicalFormats: {
			AudioStreamRangedDescription *rd = (AudioStreamRangedDescription *)outData;
			fill_stream_asbd(&rd->mFormat);
			rd->mSampleRateRange.mMinimum = kSampleRate;
			rd->mSampleRateRange.mMaximum = kSampleRate;
			*outDataSize = sizeof(AudioStreamRangedDescription);
			return kAudioHardwareNoError;
		}
		default:
			return kAudioHardwareUnknownPropertyError;
		}
	}

	case kObjectID_Volume_Output:
	case kObjectID_Mute_Output:
	case kObjectID_Volume_Input:
	case kObjectID_Mute_Input: {
		bool is_vol = (inObjectID == kObjectID_Volume_Output || inObjectID == kObjectID_Volume_Input);
		bool is_in  = (inObjectID == kObjectID_Volume_Input  || inObjectID == kObjectID_Mute_Input);
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
			*(AudioClassID *)outData = is_vol ? kAudioLevelControlClassID : kAudioBooleanControlClassID;
			*outDataSize = sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyClass:
			*(AudioClassID *)outData = is_vol ? kAudioVolumeControlClassID : kAudioMuteControlClassID;
			*outDataSize = sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwner:
			*(AudioObjectID *)outData = kObjectID_Device;
			*outDataSize = sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwnedObjects:
			*outDataSize = 0;
			return kAudioHardwareNoError;
		case kAudioControlPropertyScope:
			*(AudioObjectPropertyScope *)outData = is_in ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput;
			*outDataSize = sizeof(AudioObjectPropertyScope);
			return kAudioHardwareNoError;
		case kAudioControlPropertyElement:
			*(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain;
			*outDataSize = sizeof(AudioObjectPropertyElement);
			return kAudioHardwareNoError;
		case kAudioLevelControlPropertyScalarValue:
			*(Float32 *)outData = is_in ? gInVolume : gOutVolume;
			*outDataSize = sizeof(Float32);
			return kAudioHardwareNoError;
		case kAudioLevelControlPropertyDecibelValue:
			*(Float32 *)outData = scalar_to_db(is_in ? gInVolume : gOutVolume);
			*outDataSize = sizeof(Float32);
			return kAudioHardwareNoError;
		case kAudioLevelControlPropertyDecibelRange: {
			AudioValueRange r = { kMinDB, kMaxDB };
			*(AudioValueRange *)outData = r;
			*outDataSize = sizeof(AudioValueRange);
			return kAudioHardwareNoError;
		}
		case kAudioLevelControlPropertyConvertScalarToDecibels:
			*(Float32 *)outData = scalar_to_db(*(Float32 *)outData);
			*outDataSize = sizeof(Float32);
			return kAudioHardwareNoError;
		case kAudioLevelControlPropertyConvertDecibelsToScalar:
			*(Float32 *)outData = db_to_scalar(*(Float32 *)outData);
			*outDataSize = sizeof(Float32);
			return kAudioHardwareNoError;
		case kAudioBooleanControlPropertyValue:
			*(UInt32 *)outData = is_in ? gInMute : gOutMute;
			*outDataSize = sizeof(UInt32);
			return kAudioHardwareNoError;
		default:
			return kAudioHardwareUnknownPropertyError;
		}
	}

	default:
		return kAudioHardwareBadObjectError;
	}
}

static OSStatus STDMETHODCALLTYPE XnuAudio_SetPropertyData(
	AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientPID,
	const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize,
	const void *inQualifierData, UInt32 inDataSize, const void *inData)
{
	(void)inDriver; (void)inClientPID; (void)inQualifierDataSize; (void)inQualifierData;
	if (!inAddress || !inData)
		return kAudioHardwareIllegalOperationError;

	bool changed = false;
	AudioObjectPropertyAddress notify[2];
	UInt32 nnotify = 0;

	pthread_mutex_lock(&gStateLock);
	if ((inObjectID == kObjectID_Volume_Output || inObjectID == kObjectID_Volume_Input) &&
	    inDataSize >= sizeof(Float32)) {
		Float32 s = (inAddress->mSelector == kAudioLevelControlPropertyDecibelValue)
				? db_to_scalar(*(const Float32 *)inData)
				: *(const Float32 *)inData;
		if (s < 0.0f) s = 0.0f;
		if (s > 1.0f) s = 1.0f;
		Float32 *slot = (inObjectID == kObjectID_Volume_Input) ? &gInVolume : &gOutVolume;
		if (*slot != s) {
			*slot = s;
			changed = true;
			sync_controls_to_shm();
			notify[nnotify++] = (AudioObjectPropertyAddress){
				kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal,
				kAudioObjectPropertyElementMain
			};
			notify[nnotify++] = (AudioObjectPropertyAddress){
				kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal,
				kAudioObjectPropertyElementMain
			};
		}
	} else if ((inObjectID == kObjectID_Mute_Output || inObjectID == kObjectID_Mute_Input) &&
		   inDataSize >= sizeof(UInt32)) {
		UInt32 m = (*(const UInt32 *)inData != 0) ? 1U : 0U;
		UInt32 *slot = (inObjectID == kObjectID_Mute_Input) ? &gInMute : &gOutMute;
		if (*slot != m) {
			*slot = m;
			changed = true;
			sync_controls_to_shm();
			notify[nnotify++] = (AudioObjectPropertyAddress){
				kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal,
				kAudioObjectPropertyElementMain
			};
		}
	} else {
		pthread_mutex_unlock(&gStateLock);
		return kAudioHardwareUnsupportedOperationError;
	}
	pthread_mutex_unlock(&gStateLock);

	if (changed && gHost && nnotify)
		gHost->PropertiesChanged(gHost, inObjectID, nnotify, notify);
	return kAudioHardwareNoError;
}

/* ---- IO lifecycle & real-time audio callback ---- */

static OSStatus STDMETHODCALLTYPE XnuAudio_StartIO(
	AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID)
{
	(void)inDriver; (void)inClientID;
	if (inDeviceObjectID != kObjectID_Device)
		return kAudioHardwareBadObjectError;
	pthread_mutex_lock(&gStateLock);
	ensure_iokit_connected();
	if (gIOUsers == 0) {
		gAnchorHostTime = mach_absolute_time();
		gTimeStampSeed++;
		if (gShm) {
			/* Align read/write pointers cleanly on start to avoid stale audio bursts. */
			uint64_t pw = __atomic_load_n(&gShm->play_write_pos, __ATOMIC_ACQUIRE);
			__atomic_store_n(&gShm->play_read_pos, pw, __ATOMIC_RELEASE);
			uint64_t cw = __atomic_load_n(&gShm->cap_write_pos, __ATOMIC_ACQUIRE);
			__atomic_store_n(&gShm->cap_read_pos, cw, __ATOMIC_RELEASE);
			__atomic_store_n(&gShm->play_active, 1U, __ATOMIC_RELEASE);
			__atomic_store_n(&gShm->cap_active, 1U, __ATOMIC_RELEASE);
			wake_host_audio();
		}
	}
	__atomic_add_fetch(&gIOUsers, 1, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&gStateLock);
	return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE XnuAudio_StopIO(
	AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID)
{
	(void)inDriver; (void)inClientID;
	if (inDeviceObjectID != kObjectID_Device)
		return kAudioHardwareBadObjectError;
	pthread_mutex_lock(&gStateLock);
	if (gIOUsers > 0) {
		UInt32 rem = __atomic_sub_fetch(&gIOUsers, 1, __ATOMIC_ACQ_REL);
		if (rem == 0 && gShm) {
			__atomic_store_n(&gShm->play_active, 0U, __ATOMIC_RELEASE);
			__atomic_store_n(&gShm->cap_active, 0U, __ATOMIC_RELEASE);
			wake_host_audio();
		}
	}
	pthread_mutex_unlock(&gStateLock);
	return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE XnuAudio_GetZeroTimeStamp(
	AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID,
	Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed)
{
	(void)inDriver; (void)inClientID;
	if (inDeviceObjectID != kObjectID_Device)
		return kAudioHardwareBadObjectError;
	UInt64 now = mach_absolute_time();
	Float64 hostTicksPerPeriod = gHostTicksPerFrame * (Float64)kRingFrames;
	UInt64 periods = (now > gAnchorHostTime && hostTicksPerPeriod > 0.0)
			     ? (UInt64)((Float64)(now - gAnchorHostTime) / hostTicksPerPeriod)
			     : 0;
	*outSampleTime = (Float64)(periods * kRingFrames);
	*outHostTime = gAnchorHostTime + (UInt64)((Float64)periods * hostTicksPerPeriod);
	*outSeed = gTimeStampSeed;
	return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE XnuAudio_WillDoIOOperation(
	AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID,
	UInt32 inOperationID, Boolean *outWillDo, Boolean *outWillDoInPlace)
{
	(void)inDriver; (void)inDeviceObjectID; (void)inClientID;
	bool will = (inOperationID == kAudioServerPlugInIOOperationWriteMix ||
		     inOperationID == kAudioServerPlugInIOOperationReadInput);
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
	(void)inDriver; (void)inDeviceObjectID; (void)inStreamObjectID;
	(void)inClientID; (void)inIOCycleInfo; (void)ioSecondaryBuffer;
	if (!ioMainBuffer || !inIOBufferFrameSize)
		return kAudioHardwareNoError;

	struct xnu_audio_shm_hdr *shm = gShm;
	Float32 *buf = (Float32 *)ioMainBuffer;

	if (inOperationID == kAudioServerPlugInIOOperationWriteMix) {
		if (!shm)
			return kAudioHardwareNoError;
		Float32 gain = scalar_to_gain(gOutVolume, gOutMute);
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
		if (!shm) {
			memset(buf, 0, (size_t)inIOBufferFrameSize * 2U * sizeof(Float32));
			return kAudioHardwareNoError;
		}
		Float32 gain = scalar_to_gain(gInVolume, gInMute);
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
