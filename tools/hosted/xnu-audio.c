// SPDX-License-Identifier: GPL-2.0-only
// XnuAudio.driver: lightweight CoreAudio AudioServerPlugIn for hosted macOS on XNULinux.
// Exposes a 48 kHz stereo output device ("XNULinux Audio") with volume + mute controls
// and streams mixed 16-bit signed LE stereo PCM over UDP to the Linux host PipeWire sink
// (192.168.77.1:4713 by default, configurable via /etc/xnu-audio.conf).

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <arpa/inet.h>
#include <errno.h>
#include <mach/mach_time.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

// Factory UUID matching Info.plist CFPlugInFactories / CFPlugInTypes
// 7A1B3C5D-9E2F-4A8B-B1C2-D3E4F5061728
#define kXnuAudioFactoryUUID CFUUIDGetConstantUUIDWithBytes(NULL, \
    0x7A, 0x1B, 0x3C, 0x5D, 0x9E, 0x2F, 0x4A, 0x8B, \
    0xB1, 0xC2, 0xD3, 0xE4, 0xF5, 0x06, 0x17, 0x28)

enum {
    kObjectID_PlugIn        = kAudioObjectPlugInObject, // 1
    kObjectID_Device        = 2,
    kObjectID_Stream_Out    = 3,
    kObjectID_Volume_Out    = 4,
    kObjectID_Mute_Out      = 5,
};

#define SAMPLE_RATE         48000.0
#define NUM_CHANNELS        2
#define RING_FRAMES         16384U
#define MAX_UDP_FRAMES      256U   // 256 * 2 * 2 = 1024 bytes (< 1500 MTU, zero fragmentation)
#define MIN_DB              (-96.0f)
#define MAX_DB              0.0f

static pthread_mutex_t          g_state_mu = PTHREAD_MUTEX_INITIALIZER;
static AudioServerPlugInHostRef g_host = NULL;
static UInt32                   g_refcount = 1;
static UInt32                   g_io_clients = 0;

static Float64                  g_host_ticks_per_frame = 0.0;
static UInt64                   g_anchor_host_time = 0;
static UInt64                   g_number_time_stamps = 0;

static Float32                  g_volume_scalar = 1.0f;
static Boolean                  g_muted = false;

static int                      g_sock = -1;
static struct sockaddr_in       g_dst;
static int                      g_dst_valid = 0;
static int                      g_logged_err = 0;

static void xnu_log(const char *msg)
{
    FILE *f = fopen("/tmp/xnu-audio.log", "a");
    if (f) {
        fprintf(f, "XnuAudio: %s\n", msg);
        fclose(f);
    }
}

static void init_udp_target(void)
{
    char host[64] = "192.168.77.1";
    int port = 4713;

    FILE *f = fopen("/etc/xnu-audio.conf", "r");
    if (f) {
        char line[128];
        if (fgets(line, sizeof(line), f)) {
            char *nl = strpbrk(line, "\r\n");
            if (nl) *nl = '\0';
            char *colon = strchr(line, ':');
            if (colon) {
                *colon = '\0';
                int p = atoi(colon + 1);
                if (p > 0 && p < 65536) port = p;
            }
            if (line[0]) {
                strncpy(host, line, sizeof(host) - 1);
                host[sizeof(host) - 1] = '\0';
            }
        }
        fclose(f);
    }

    if (g_sock >= 0) {
        close(g_sock);
        g_sock = -1;
    }
    g_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_sock < 0) {
        char buf[128];
        snprintf(buf, sizeof(buf), "socket() failed: errno=%d (%s)", errno, strerror(errno));
        xnu_log(buf);
        g_dst_valid = 0;
        return;
    }
    int sndbuf = 262144;
    setsockopt(g_sock, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    memset(&g_dst, 0, sizeof(g_dst));
    g_dst.sin_family = AF_INET;
    g_dst.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &g_dst.sin_addr) == 1) {
        g_dst_valid = 1;
        char buf[128];
        snprintf(buf, sizeof(buf), "UDP target ready -> %s:%d", host, port);
        xnu_log(buf);
    } else {
        g_dst_valid = 0;
    }
}

static Float32 scalar_to_db(Float32 s)
{
    if (s <= 0.0f) return MIN_DB;
    if (s >= 1.0f) return MAX_DB;
    // Perceptual cubic taper
    Float32 gain = s * s * s;
    Float32 db = 20.0f * log10f(gain);
    if (db < MIN_DB) db = MIN_DB;
    if (db > MAX_DB) db = MAX_DB;
    return db;
}

static Float32 db_to_scalar(Float32 db)
{
    if (db <= MIN_DB) return 0.0f;
    if (db >= MAX_DB) return 1.0f;
    Float32 gain = powf(10.0f, db / 20.0f);
    return cbrtf(gain);
}

static Float32 current_gain(void)
{
    if (g_muted || g_volume_scalar <= 0.0f) return 0.0f;
    Float32 s = g_volume_scalar;
    return s * s * s;
}

static AudioStreamBasicDescription make_asbd(void)
{
    AudioStreamBasicDescription d;
    memset(&d, 0, sizeof(d));
    d.mSampleRate       = SAMPLE_RATE;
    d.mFormatID         = kAudioFormatLinearPCM;
    d.mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    d.mBytesPerPacket   = NUM_CHANNELS * sizeof(Float32);
    d.mFramesPerPacket  = 1;
    d.mBytesPerFrame    = NUM_CHANNELS * sizeof(Float32);
    d.mChannelsPerFrame = NUM_CHANNELS;
    d.mBitsPerChannel   = 32;
    return d;
}

// Forward declaration of COM vtable
static AudioServerPlugInDriverInterface g_driver_iface;
static AudioServerPlugInDriverInterface *g_driver_ptr = &g_driver_iface;

static HRESULT Xnu_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface)
{
    (void)inDriver;
    if (!outInterface) return kAudioHardwareIllegalOperationError;
    CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    Boolean match = CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(req);
    if (match) {
        __sync_fetch_and_add(&g_refcount, 1);
        *outInterface = &g_driver_ptr;
        return S_OK;
    }
    *outInterface = NULL;
    return E_NOINTERFACE;
}

static ULONG Xnu_AddRef(void *inDriver)
{
    (void)inDriver;
    return __sync_add_and_fetch(&g_refcount, 1);
}

static ULONG Xnu_Release(void *inDriver)
{
    (void)inDriver;
    UInt32 c = __sync_sub_and_fetch(&g_refcount, 1);
    return c;
}

static OSStatus Xnu_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost)
{
    (void)inDriver;
    pthread_mutex_lock(&g_state_mu);
    g_host = inHost;
    struct mach_timebase_info tb;
    mach_timebase_info(&tb);
    Float64 host_freq = ((Float64)tb.denom / (Float64)tb.numer) * 1000000000.0;
    g_host_ticks_per_frame = host_freq / SAMPLE_RATE;
    init_udp_target();
    pthread_mutex_unlock(&g_state_mu);
    xnu_log("Initialize() complete");
    return kAudioHardwareNoError;
}

static OSStatus Xnu_CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc,
                                 const AudioServerPlugInClientInfo *ci, AudioObjectID *outID)
{
    (void)d; (void)desc; (void)ci; (void)outID;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus Xnu_DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID id)
{
    (void)d; (void)id;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus Xnu_AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID id, const AudioServerPlugInClientInfo *ci)
{
    (void)d; (void)id; (void)ci;
    return kAudioHardwareNoError;
}

static OSStatus Xnu_RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID id, const AudioServerPlugInClientInfo *ci)
{
    (void)d; (void)id; (void)ci;
    return kAudioHardwareNoError;
}

static OSStatus Xnu_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID id,
                                                     UInt64 action, void *info)
{
    (void)d; (void)id; (void)action; (void)info;
    return kAudioHardwareNoError;
}

static OSStatus Xnu_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID id,
                                                   UInt64 action, void *info)
{
    (void)d; (void)id; (void)action; (void)info;
    return kAudioHardwareNoError;
}

// ---------------------------------------------------------------------------
// Property dispatch: PlugIn / Device / Stream / Volume / Mute
// ---------------------------------------------------------------------------

static Boolean has_prop_plugin(const AudioObjectPropertyAddress *a)
{
    switch (a->mSelector) {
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

static Boolean has_prop_device(const AudioObjectPropertyAddress *a)
{
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioObjectPropertyName:
    case kAudioObjectPropertyManufacturer:
    case kAudioObjectPropertyOwnedObjects:
    case kAudioObjectPropertyControlList:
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
    case kAudioDevicePropertySafetyOffset:
    case kAudioDevicePropertyNominalSampleRate:
    case kAudioDevicePropertyAvailableNominalSampleRates:
    case kAudioDevicePropertyIsHidden:
    case kAudioDevicePropertyPreferredChannelsForStereo:
    case kAudioDevicePropertyPreferredChannelLayout:
    case kAudioDevicePropertyZeroTimeStampPeriod:
        return true;
    default:
        return false;
    }
}

static Boolean has_prop_stream(const AudioObjectPropertyAddress *a)
{
    switch (a->mSelector) {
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
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyPhysicalFormat:
    case kAudioStreamPropertyAvailablePhysicalFormats:
        return true;
    default:
        return false;
    }
}

static Boolean has_prop_volume(const AudioObjectPropertyAddress *a)
{
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioObjectPropertyOwnedObjects:
    case kAudioControlPropertyScope:
    case kAudioControlPropertyElement:
    case kAudioLevelControlPropertyScalarValue:
    case kAudioLevelControlPropertyDecibelValue:
    case kAudioLevelControlPropertyDecibelRange:
    case kAudioLevelControlPropertyConvertScalarToDecibels:
    case kAudioLevelControlPropertyConvertDecibelsToScalar:
        return true;
    default:
        return false;
    }
}

static Boolean has_prop_mute(const AudioObjectPropertyAddress *a)
{
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioObjectPropertyOwnedObjects:
    case kAudioControlPropertyScope:
    case kAudioControlPropertyElement:
    case kAudioBooleanControlPropertyValue:
        return true;
    default:
        return false;
    }
}

static Boolean Xnu_HasProperty(AudioServerPlugInDriverRef d, AudioObjectID id, pid_t pid,
                               const AudioObjectPropertyAddress *a)
{
    (void)d; (void)pid;
    if (!a) return false;
    switch (id) {
    case kObjectID_PlugIn:     return has_prop_plugin(a);
    case kObjectID_Device:     return has_prop_device(a);
    case kObjectID_Stream_Out: return has_prop_stream(a);
    case kObjectID_Volume_Out: return has_prop_volume(a);
    case kObjectID_Mute_Out:   return has_prop_mute(a);
    default:                   return false;
    }
}

static OSStatus Xnu_IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID id, pid_t pid,
                                       const AudioObjectPropertyAddress *a, Boolean *outSettable)
{
    (void)d; (void)pid;
    if (!a || !outSettable) return kAudioHardwareIllegalOperationError;
    *outSettable = false;
    if (id == kObjectID_Volume_Out &&
        (a->mSelector == kAudioLevelControlPropertyScalarValue ||
         a->mSelector == kAudioLevelControlPropertyDecibelValue)) {
        *outSettable = true;
    } else if (id == kObjectID_Mute_Out && a->mSelector == kAudioBooleanControlPropertyValue) {
        *outSettable = true;
    }
    return kAudioHardwareNoError;
}

static OSStatus Xnu_GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID id, pid_t pid,
                                        const AudioObjectPropertyAddress *a, UInt32 qSize,
                                        const void *qData, UInt32 *outSize)
{
    (void)d; (void)pid; (void)qSize; (void)qData;
    if (!a || !outSize) return kAudioHardwareIllegalOperationError;
    *outSize = 0;

    if (id == kObjectID_PlugIn) {
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioPlugInPropertyTranslateUIDToDevice:
            *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioObjectPropertyManufacturer:
        case kAudioPlugInPropertyResourceBundle:
            *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
            *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (id == kObjectID_Device) {
        switch (a->mSelector) {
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
            *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:
            *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioDevicePropertyRelatedDevices:
            *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
            if (a->mScope == kAudioObjectPropertyScopeInput) *outSize = 0;
            else *outSize = 3 * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyControlList:
            if (a->mScope == kAudioObjectPropertyScopeInput) *outSize = 0;
            else *outSize = 2 * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyStreams:
            if (a->mScope == kAudioObjectPropertyScopeInput) *outSize = 0;
            else *outSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyNominalSampleRate:
            *outSize = sizeof(Float64); return kAudioHardwareNoError;
        case kAudioDevicePropertyAvailableNominalSampleRates:
            *outSize = sizeof(AudioValueRange); return kAudioHardwareNoError;
        case kAudioDevicePropertyPreferredChannelsForStereo:
            *outSize = 2 * sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyPreferredChannelLayout:
            *outSize = offsetof(AudioChannelLayout, mChannelDescriptions) + 2 * sizeof(AudioChannelDescription);
            return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (id == kObjectID_Stream_Out) {
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioStreamPropertyIsActive:
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency:
            *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
            *outSize = 0; return kAudioHardwareNoError;
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
            *outSize = sizeof(AudioStreamBasicDescription); return kAudioHardwareNoError;
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            *outSize = sizeof(AudioStreamRangedDescription); return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (id == kObjectID_Volume_Out) {
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
            *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
            *outSize = 0; return kAudioHardwareNoError;
        case kAudioLevelControlPropertyScalarValue:
        case kAudioLevelControlPropertyDecibelValue:
        case kAudioLevelControlPropertyConvertScalarToDecibels:
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            *outSize = sizeof(Float32); return kAudioHardwareNoError;
        case kAudioLevelControlPropertyDecibelRange:
            *outSize = sizeof(AudioValueRange); return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (id == kObjectID_Mute_Out) {
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioBooleanControlPropertyValue:
            *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
            *outSize = 0; return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    return kAudioHardwareBadObjectError;
}

static OSStatus Xnu_GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID id, pid_t pid,
                                    const AudioObjectPropertyAddress *a, UInt32 qSize,
                                    const void *qData, UInt32 inDataSize, UInt32 *outDataSize,
                                    void *outData)
{
    (void)d; (void)pid;
    if (!a || !outDataSize || !outData) return kAudioHardwareIllegalOperationError;

    if (id == kObjectID_PlugIn) {
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioObjectClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioPlugInClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kAudioObjectUnknown; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioObjectPropertyManufacturer:
            *(CFStringRef *)outData = CFSTR("XNULinux"); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioPlugInPropertyResourceBundle:
            *(CFStringRef *)outData = CFSTR(""); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
            if (inDataSize >= sizeof(AudioObjectID)) {
                *(AudioObjectID *)outData = kObjectID_Device;
                *outDataSize = sizeof(AudioObjectID);
            } else *outDataSize = 0;
            return kAudioHardwareNoError;
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            AudioObjectID dev = kAudioObjectUnknown;
            if (qSize == sizeof(CFStringRef) && qData && *(CFStringRef *)qData &&
                CFEqual(*(CFStringRef *)qData, CFSTR("org.xnulinux.audio.device"))) {
                dev = kObjectID_Device;
            }
            *(AudioObjectID *)outData = dev;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        }
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (id == kObjectID_Device) {
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioObjectClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioDeviceClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kObjectID_PlugIn; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioObjectPropertyName:
            *(CFStringRef *)outData = CFSTR("XNULinux Audio"); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioObjectPropertyManufacturer:
            *(CFStringRef *)outData = CFSTR("XNULinux"); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceUID:
            *(CFStringRef *)outData = CFSTR("org.xnulinux.audio.device"); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioDevicePropertyModelUID:
            *(CFStringRef *)outData = CFSTR("org.xnulinux.audio.model"); *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioDevicePropertyTransportType:
            *(UInt32 *)outData = kAudioDeviceTransportTypeVirtual; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyRelatedDevices:
            *(AudioObjectID *)outData = kObjectID_Device; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioDevicePropertyClockDomain:
            *(UInt32 *)outData = 0; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceIsAlive:
            *(UInt32 *)outData = 1; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceIsRunning:
            pthread_mutex_lock(&g_state_mu);
            *(UInt32 *)outData = (g_io_clients > 0) ? 1 : 0;
            pthread_mutex_unlock(&g_state_mu);
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            *(UInt32 *)outData = (a->mScope == kAudioObjectPropertyScopeInput) ? 0 : 1;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyLatency:
            *(UInt32 *)outData = 0; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertySafetyOffset:
            *(UInt32 *)outData = 256; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyIsHidden:
            *(UInt32 *)outData = 0; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyZeroTimeStampPeriod:
            *(UInt32 *)outData = RING_FRAMES; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyNominalSampleRate:
            *(Float64 *)outData = SAMPLE_RATE; *outDataSize = sizeof(Float64); return kAudioHardwareNoError;
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            AudioValueRange r = { SAMPLE_RATE, SAMPLE_RATE };
            *(AudioValueRange *)outData = r;
            *outDataSize = sizeof(AudioValueRange);
            return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyStreams:
            if (a->mScope == kAudioObjectPropertyScopeInput) {
                *outDataSize = 0;
            } else {
                *(AudioObjectID *)outData = kObjectID_Stream_Out;
                *outDataSize = sizeof(AudioObjectID);
            }
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
            if (a->mScope == kAudioObjectPropertyScopeInput) {
                *outDataSize = 0;
            } else {
                AudioObjectID objs[3] = { kObjectID_Stream_Out, kObjectID_Volume_Out, kObjectID_Mute_Out };
                UInt32 n = inDataSize / sizeof(AudioObjectID);
                if (n > 3) n = 3;
                memcpy(outData, objs, n * sizeof(AudioObjectID));
                *outDataSize = n * sizeof(AudioObjectID);
            }
            return kAudioHardwareNoError;
        case kAudioObjectPropertyControlList:
            if (a->mScope == kAudioObjectPropertyScopeInput) {
                *outDataSize = 0;
            } else {
                AudioObjectID objs[2] = { kObjectID_Volume_Out, kObjectID_Mute_Out };
                UInt32 n = inDataSize / sizeof(AudioObjectID);
                if (n > 2) n = 2;
                memcpy(outData, objs, n * sizeof(AudioObjectID));
                *outDataSize = n * sizeof(AudioObjectID);
            }
            return kAudioHardwareNoError;
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            UInt32 *ch = (UInt32 *)outData;
            ch[0] = 1;
            ch[1] = 2;
            *outDataSize = 2 * sizeof(UInt32);
            return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
            AudioChannelLayout *cl = (AudioChannelLayout *)outData;
            UInt32 need = offsetof(AudioChannelLayout, mChannelDescriptions) + 2 * sizeof(AudioChannelDescription);
            memset(cl, 0, need);
            cl->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            cl->mNumberChannelDescriptions = 2;
            cl->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
            cl->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
            *outDataSize = need;
            return kAudioHardwareNoError;
        }
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (id == kObjectID_Stream_Out) {
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioObjectClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioStreamClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kObjectID_Device; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
            *outDataSize = 0; return kAudioHardwareNoError;
        case kAudioStreamPropertyIsActive:
            *(UInt32 *)outData = 1; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioStreamPropertyDirection:
            *(UInt32 *)outData = 0; /* 0 = output */ *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioStreamPropertyTerminalType:
            *(UInt32 *)outData = kAudioStreamTerminalTypeSpeaker; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioStreamPropertyStartingChannel:
            *(UInt32 *)outData = 1; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioStreamPropertyLatency:
            *(UInt32 *)outData = 0; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
            *(AudioStreamBasicDescription *)outData = make_asbd();
            *outDataSize = sizeof(AudioStreamBasicDescription);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            AudioStreamRangedDescription rd;
            rd.mFormat = make_asbd();
            rd.mSampleRateRange.mMinimum = SAMPLE_RATE;
            rd.mSampleRateRange.mMaximum = SAMPLE_RATE;
            *(AudioStreamRangedDescription *)outData = rd;
            *outDataSize = sizeof(AudioStreamRangedDescription);
            return kAudioHardwareNoError;
        }
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (id == kObjectID_Volume_Out) {
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioLevelControlClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioVolumeControlClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kObjectID_Device; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
            *outDataSize = 0; return kAudioHardwareNoError;
        case kAudioControlPropertyScope:
            *(AudioObjectPropertyScope *)outData = kAudioObjectPropertyScopeOutput; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioControlPropertyElement:
            *(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioLevelControlPropertyScalarValue:
            pthread_mutex_lock(&g_state_mu);
            *(Float32 *)outData = g_volume_scalar;
            pthread_mutex_unlock(&g_state_mu);
            *outDataSize = sizeof(Float32);
            return kAudioHardwareNoError;
        case kAudioLevelControlPropertyDecibelValue:
            pthread_mutex_lock(&g_state_mu);
            *(Float32 *)outData = scalar_to_db(g_volume_scalar);
            pthread_mutex_unlock(&g_state_mu);
            *outDataSize = sizeof(Float32);
            return kAudioHardwareNoError;
        case kAudioLevelControlPropertyDecibelRange: {
            AudioValueRange r = { MIN_DB, MAX_DB };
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
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (id == kObjectID_Mute_Out) {
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioBooleanControlClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioMuteControlClassID; *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kObjectID_Device; *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
            *outDataSize = 0; return kAudioHardwareNoError;
        case kAudioControlPropertyScope:
            *(AudioObjectPropertyScope *)outData = kAudioObjectPropertyScopeOutput; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioControlPropertyElement:
            *(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain; *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioBooleanControlPropertyValue:
            pthread_mutex_lock(&g_state_mu);
            *(UInt32 *)outData = g_muted ? 1 : 0;
            pthread_mutex_unlock(&g_state_mu);
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    return kAudioHardwareBadObjectError;
}

static OSStatus Xnu_SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID id, pid_t pid,
                                    const AudioObjectPropertyAddress *a, UInt32 qSize,
                                    const void *qData, UInt32 inDataSize, const void *inData)
{
    (void)d; (void)pid; (void)qSize; (void)qData;
    if (!a || !inData) return kAudioHardwareIllegalOperationError;

    if (id == kObjectID_Volume_Out && inDataSize == sizeof(Float32)) {
        Float32 v = *(const Float32 *)inData;
        pthread_mutex_lock(&g_state_mu);
        if (a->mSelector == kAudioLevelControlPropertyScalarValue) {
            if (v < 0.0f) v = 0.0f;
            if (v > 1.0f) v = 1.0f;
            g_volume_scalar = v;
        } else if (a->mSelector == kAudioLevelControlPropertyDecibelValue) {
            g_volume_scalar = db_to_scalar(v);
        }
        pthread_mutex_unlock(&g_state_mu);
        if (g_host) {
            AudioObjectPropertyAddress chg[2] = {
                { kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
                { kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
            };
            g_host->PropertiesChanged(g_host, kObjectID_Volume_Out, 2, chg);
        }
        return kAudioHardwareNoError;
    }

    if (id == kObjectID_Mute_Out && a->mSelector == kAudioBooleanControlPropertyValue && inDataSize == sizeof(UInt32)) {
        pthread_mutex_lock(&g_state_mu);
        g_muted = (*(const UInt32 *)inData) != 0;
        pthread_mutex_unlock(&g_state_mu);
        if (g_host) {
            AudioObjectPropertyAddress chg = {
                kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
            };
            g_host->PropertiesChanged(g_host, kObjectID_Mute_Out, 1, &chg);
        }
        return kAudioHardwareNoError;
    }

    return kAudioHardwareUnsupportedOperationError;
}

// ---------------------------------------------------------------------------
// IO lifecycle & UDP PCM streaming
// ---------------------------------------------------------------------------

static OSStatus Xnu_StartIO(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 clientID)
{
    (void)d; (void)clientID;
    if (id != kObjectID_Device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&g_state_mu);
    if (g_io_clients == 0) {
        g_anchor_host_time = mach_absolute_time();
        g_number_time_stamps = 0;
        if (g_sock < 0) init_udp_target();
        xnu_log("StartIO()");
    }
    g_io_clients++;
    pthread_mutex_unlock(&g_state_mu);
    return kAudioHardwareNoError;
}

static OSStatus Xnu_StopIO(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 clientID)
{
    (void)d; (void)clientID;
    if (id != kObjectID_Device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&g_state_mu);
    if (g_io_clients > 0) g_io_clients--;
    pthread_mutex_unlock(&g_state_mu);
    return kAudioHardwareNoError;
}

static OSStatus Xnu_GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 clientID,
                                     Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed)
{
    (void)d; (void)clientID;
    if (id != kObjectID_Device) return kAudioHardwareBadObjectError;
    UInt64 now = mach_absolute_time();
    Float64 ticks_per_ring = g_host_ticks_per_frame * (Float64)RING_FRAMES;
    UInt64 cycles = 0;
    if (now >= g_anchor_host_time && ticks_per_ring > 0.0) {
        cycles = (UInt64)((Float64)(now - g_anchor_host_time) / ticks_per_ring);
    }
    g_number_time_stamps = cycles;
    *outSampleTime = (Float64)(cycles * (UInt64)RING_FRAMES);
    *outHostTime = g_anchor_host_time + (UInt64)((Float64)cycles * ticks_per_ring);
    *outSeed = 1;
    return kAudioHardwareNoError;
}

static OSStatus Xnu_WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 clientID,
                                      UInt32 opID, Boolean *outWillDo, Boolean *outWillDoInPlace)
{
    (void)d; (void)id; (void)clientID;
    if (opID == kAudioServerPlugInIOOperationWriteMix) {
        *outWillDo = true;
        *outWillDoInPlace = true;
    } else {
        *outWillDo = false;
        *outWillDoInPlace = true;
    }
    return kAudioHardwareNoError;
}

static OSStatus Xnu_BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 clientID,
                                       UInt32 opID, UInt32 frames, const AudioServerPlugInIOCycleInfo *info)
{
    (void)d; (void)id; (void)clientID; (void)opID; (void)frames; (void)info;
    return kAudioHardwareNoError;
}

static OSStatus Xnu_DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID id, AudioObjectID streamID,
                                    UInt32 clientID, UInt32 opID, UInt32 frames,
                                    const AudioServerPlugInIOCycleInfo *info,
                                    void *ioMainBuffer, void *ioSecondaryBuffer)
{
    (void)d; (void)id; (void)streamID; (void)clientID; (void)info; (void)ioSecondaryBuffer;
    if (opID != kAudioServerPlugInIOOperationWriteMix || !ioMainBuffer || frames == 0) {
        return kAudioHardwareNoError;
    }
    if (g_sock < 0 || !g_dst_valid) {
        return kAudioHardwareNoError;
    }

    const Float32 *src = (const Float32 *)ioMainBuffer;
    Float32 gain = current_gain();
    int16_t pcm[MAX_UDP_FRAMES * NUM_CHANNELS];

    UInt32 offset = 0;
    while (offset < frames) {
        UInt32 chunk = frames - offset;
        if (chunk > MAX_UDP_FRAMES) chunk = MAX_UDP_FRAMES;
        UInt32 samples = chunk * NUM_CHANNELS;
        const Float32 *in = src + (offset * NUM_CHANNELS);
        int nonzero = 0;

        for (UInt32 i = 0; i < samples; i++) {
            Float32 s = in[i] * gain;
            if (s > 1.0f) s = 1.0f;
            else if (s < -1.0f) s = -1.0f;
            int32_t v = (int32_t)lrintf(s * 32767.0f);
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            pcm[i] = (int16_t)v;
            if (v != 0) nonzero = 1;
        }
        (void)nonzero;

        ssize_t r = sendto(g_sock, pcm, samples * sizeof(int16_t), 0,
                           (const struct sockaddr *)&g_dst, sizeof(g_dst));
        if (r < 0 && !g_logged_err) {
            g_logged_err = 1;
            char buf[128];
            snprintf(buf, sizeof(buf), "sendto() failed: errno=%d (%s)", errno, strerror(errno));
            xnu_log(buf);
        }
        offset += chunk;
    }
    return kAudioHardwareNoError;
}

static OSStatus Xnu_EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 clientID,
                                     UInt32 opID, UInt32 frames, const AudioServerPlugInIOCycleInfo *info)
{
    (void)d; (void)id; (void)clientID; (void)opID; (void)frames; (void)info;
    return kAudioHardwareNoError;
}

static AudioServerPlugInDriverInterface g_driver_iface = {
    NULL,
    Xnu_QueryInterface,
    Xnu_AddRef,
    Xnu_Release,
    Xnu_Initialize,
    Xnu_CreateDevice,
    Xnu_DestroyDevice,
    Xnu_AddDeviceClient,
    Xnu_RemoveDeviceClient,
    Xnu_PerformDeviceConfigurationChange,
    Xnu_AbortDeviceConfigurationChange,
    Xnu_HasProperty,
    Xnu_IsPropertySettable,
    Xnu_GetPropertyDataSize,
    Xnu_GetPropertyData,
    Xnu_SetPropertyData,
    Xnu_StartIO,
    Xnu_StopIO,
    Xnu_GetZeroTimeStamp,
    Xnu_WillDoIOOperation,
    Xnu_BeginIOOperation,
    Xnu_DoIOOperation,
    Xnu_EndIOOperation,
};

__attribute__((visibility("default")))
void *XnuAudioCreate(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID)
{
    (void)inAllocator;
    if (inRequestedTypeUUID && CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID)) {
        return &g_driver_ptr;
    }
    return NULL;
}
