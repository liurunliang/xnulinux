// SPDX-License-Identifier: APSL-2.0
// XnuWifi: Native macOS IO80211Family + IOSkywalkFamily Wi-Fi controller and
// infrastructure interface for xnulinux x86_64.
//
// Bridges Apple's unmodified IO80211Family, IOSkywalkFamily, corecapture, and
// /usr/libexec/airportd (System Settings -> Wi-Fi, Control Center -> Wi-Fi)
// over FKI byte channel 3 (linux64_chan_*, event-driven zero idle polling) to
// xnud's host Wi-Fi proxy (xnud_wifi.c).
//
// License boundary: reaches Linux only through the kernel's linux64_chan_*
// symbols (no Linux headers, no GPL code).
#include <IOKit/IOEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <linux64/linux64_abi.h>
#include <mach/kmod.h>
#include <net/ethernet.h>
#include <string.h>

extern "C" {
typedef void (*linux64_chan_handler_t)(void *arg);
int linux64_chan_open(unsigned int chan, linux64_chan_handler_t handler, void *arg);
void linux64_chan_close(unsigned int chan);
long linux64_chan_read(unsigned int chan, void *buffer, unsigned long size);
long linux64_chan_write(unsigned int chan, const void *bytes, unsigned long length);
unsigned int linux64_chan_state(unsigned int chan, unsigned long *in, unsigned long *out);
}

// ============================================================================
// Binary-exact minimal declarations for Apple's corecapture, IOSkywalkFamily,
// and IO80211Family (verified against macOS 26.7.3 x86_64 BootKernelExtensions).
// Unridden vtable slots are inherited verbatim from Apple's rebound base
// vtables at link time via scripts/x86-kclink.py (inherit_base: true).
// ============================================================================

struct IOEthernetAddress {
    uint8_t bytes[6];
};

// ---- corecapture ----
struct CCPipeOptions {
    uint8_t raw[0x350];
};
struct CCStreamOptions {
    uint8_t raw[0x358];
};
class CCPipe : public IOService {
public:
    static CCPipe *withOwnerNameCapacity(IOService *owner, const char *ownerName,
                                         const char *pipeName, const CCPipeOptions *opts);
    bool startPipe();
    void stopPipe();
};
class CCStream : public OSObject {};
class CCDataStream : public CCStream {
public:
    static CCDataStream *withPipeAndName(CCPipe *pipe, const char *name, const CCStreamOptions *opts);
};
class CCLogStream : public CCStream {
public:
    static CCLogStream *withPipeAndName(CCPipe *pipe, const char *name, const CCStreamOptions *opts);
};
class CCFaultReporter : public OSObject {
public:
    static CCFaultReporter *withStreamWorkloop(CCDataStream *stream, IOWorkLoop *workloop);
};
class IO80211FaultReporter : public OSObject {
public:
    static IO80211FaultReporter *allocWithParams(CCFaultReporter *ccReporter);
};

// ---- IOSkywalkFamily ----
class IOSkywalkPacketQueue;
class IOSkywalkPacket : public OSObject {
public:
    uint32_t getPacketBufferCount() const;
    void *getDataVirtualAddress() const;
    uint16_t getDataOffset() const;
    uint32_t getDataLength() const;
    IOReturn setDataOffsetAndLength(uint16_t offset, uint32_t length);
    IOReturn prepareWithQueue(IOSkywalkPacketQueue *queue, uint32_t direction, uint32_t options);
};

class IOSkywalkPacketBufferPool : public OSObject {
public:
    struct PoolOptions {
        uint32_t packetCount;          // +0x00 -> kbi_packets
        uint32_t bufferCount;          // +0x04 -> kbi_buflets
        uint32_t bufferSize;           // +0x08 -> kbi_bufsize
        uint32_t maxBuffersPerPacket;  // +0x0c -> kbi_max_frags
        uint32_t memorySegmentSize;    // +0x10 -> kbi_buf_seg_size (0 = default)
        uint32_t poolFlags;            // +0x14 (bit 12 = 0x1000 -> KBIF_VIRTUAL_DEVICE)
        uint64_t reserved[4];          // +0x18..0x37
    };
    static IOSkywalkPacketBufferPool *withName(const char *name, OSObject *owner,
                                               uint32_t packetType, const PoolOptions *opts);
    IOReturn allocatePacket(IOSkywalkPacket **packet, uint32_t options);
    void deallocatePacket(IOSkywalkPacket *packet);
};

class IOSkywalkPacketQueue : public IOEventSource {};

class IOSkywalkTxSubmissionQueue : public IOSkywalkPacketQueue {
public:
    typedef uint32_t (*DequeueAction)(OSObject *target, IOSkywalkTxSubmissionQueue *queue,
                                      IOSkywalkPacket * const *packets, uint32_t count,
                                      void *refCon);
    static IOSkywalkTxSubmissionQueue *withPool(IOSkywalkPacketBufferPool *pool,
                                                uint32_t capacity, uint32_t queueId,
                                                OSObject *target, DequeueAction action,
                                                void *refCon, uint32_t options);
};

class IOSkywalkTxCompletionQueue : public IOSkywalkPacketQueue {
public:
    typedef uint32_t (*CompleteAction)(OSObject *target, IOSkywalkTxCompletionQueue *queue,
                                       IOSkywalkPacket **packets, uint32_t count, void *refCon);
    static IOSkywalkTxCompletionQueue *withPool(IOSkywalkPacketBufferPool *pool,
                                                uint32_t capacity, uint32_t queueId,
                                                OSObject *target, CompleteAction action,
                                                void *refCon, uint32_t options);
    IOReturn enqueuePackets(IOSkywalkPacket * const *packets, uint32_t count, uint32_t options);
};

class IOSkywalkRxCompletionQueue : public IOSkywalkPacketQueue {
public:
    typedef uint32_t (*CompleteAction)(OSObject *target, IOSkywalkRxCompletionQueue *queue,
                                       IOSkywalkPacket **packets, uint32_t count, void *refCon);
    static IOSkywalkRxCompletionQueue *withPool(IOSkywalkPacketBufferPool *pool,
                                                uint32_t capacity, uint32_t queueId,
                                                OSObject *target, CompleteAction action,
                                                void *refCon, uint32_t options);
    IOReturn enqueuePackets(IOSkywalkPacket * const *packets, uint32_t count, uint32_t options);
};

class IOSkywalkEthernetInterface : public IOService {
    OSDeclareAbstractStructors(IOSkywalkEthernetInterface)
public:
    struct RegistrationInfo {
        uint8_t raw[0x130];
    };
    bool initRegistrationInfo(RegistrationInfo *info, uint32_t version, size_t size);
};

// ---- IO80211Family structs & classes ----
class IO80211WorkQueue : public IOWorkLoop {
public:
    static IO80211WorkQueue *workQueue();
};

class IO80211Controller;

class IO80211SkywalkInterface : public IOSkywalkEthernetInterface {
    OSDeclareAbstractStructors(IO80211SkywalkInterface)
public:
    IOReturn setInterfaceId(uint32_t id);
    IOReturn setInterfaceRole(uint32_t role);
    // Slots 268..269
    virtual IOReturn enable(uint32_t flags);
    virtual IOReturn disable(uint32_t flags);
};

class IO80211InfraInterface : public IO80211SkywalkInterface {
    OSDeclareAbstractStructors(IO80211InfraInterface)
public:
    bool init() override;
    void free() override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn registerInfraEthernetInterface(
        IOSkywalkEthernetInterface::RegistrationInfo *info,
        IOSkywalkPacketQueue **queues, uint32_t queueCount,
        IOSkywalkPacketBufferPool *txPool, IOSkywalkPacketBufferPool *rxPool);
};

// Apple 802.11 ioctl / event structures (little-endian x86_64)
struct apple80211_version_data {
    uint32_t version;
    uint16_t string_len;
    char     string[384];
};

struct apple80211_capability_data {
    uint32_t version;
#ifdef XNU_MACOS15
    uint8_t  capabilities[20];
#else
    uint8_t  capabilities[24];
#endif
};
#ifdef XNU_MACOS15
static_assert(sizeof(apple80211_capability_data) == 0x18, "capability_data must be 24 bytes on macOS 15");
#else
static_assert(sizeof(apple80211_capability_data) == 0x1c, "capability_data must be 28 bytes");
#endif

struct apple80211_power_data {
    uint32_t version;
    uint32_t num_radios;
    uint32_t power_state[4];
};

struct apple80211_country_code_data {
    uint32_t version;
    char     cc[3];
    uint8_t  pad;
};

struct apple80211_channel {
    uint32_t version;
    uint32_t channel;
    uint32_t flags;
};

struct apple80211_channel_data {
    uint32_t version;
    apple80211_channel channel;
};

struct apple80211_powersave_data {
    uint32_t version;
    uint32_t powersave_level;
};

struct apple80211_txpower_data {
    uint32_t version;
    uint32_t txpower_unit;
    int32_t  txpower;
};

struct apple80211_rate_data {
    uint32_t version;
    uint32_t num_radios;
    uint32_t rate[4];
};

struct apple80211_opmode_data {
    uint32_t version;
    uint32_t op_mode;
};

struct apple80211_rssi_data {
    uint32_t version;
    uint32_t num_radios;
    uint32_t rssi_unit;
    int32_t  rssi[4];
    int32_t  aggregate_rssi;
    int32_t  rssi_ext[4];
    int32_t  aggregate_rssi_ext;
};

struct apple80211_sup_channel_data {
    uint32_t version;
    uint32_t num_channels;
    apple80211_channel supported_channels[400];
};

struct apple80211_mcs_data {
    uint32_t version;
    uint32_t index;
};

struct apple80211_nss_data {
    uint32_t version;
    uint32_t nss;
};

struct apple80211_hw_mac_address {
    uint32_t version;
    uint8_t  mac[6];
    uint8_t  pad[2];
};

struct __attribute__((packed)) apple80211_beacon_meta {
    uint32_t ie_len;           // +0x00
    uint16_t apple_chanspec;   // +0x04 -> IO80211BSSBeacon::getChanSWSpec() (+0x29f)
    uint8_t  ssid[32];         // +0x06
    uint8_t  ssid_len;         // +0x26
    uint8_t  channel;          // +0x27 -> IO80211BSSBeacon::getChannel() (+0x29e)
    uint8_t  pad0;             // +0x28
    uint8_t  bssid[6];         // +0x29
    uint8_t  pad1;             // +0x2f
    int32_t  rssi;             // +0x30
    int16_t  noise;            // +0x34
    uint16_t snr;              // +0x36
    uint16_t beacon_interval;  // +0x38 -> IO80211BSSBeacon::getBeaconPeriod() (+0x29c)
    uint16_t cap_info;         // +0x3a -> IO80211BSSBeacon::getCapabilities() (+0x2a2)
    uint32_t pad2;             // +0x3c
    uint32_t flags;            // +0x40
};
static_assert(sizeof(apple80211_beacon_meta) == 0x44, "BeaconMetaData must be 0x44 bytes");

struct __attribute__((packed)) apple80211_beacon_msg {
    apple80211_beacon_meta meta;
    uint8_t ies[512];
};

struct __attribute__((packed)) apple80211_wcl_channel_entry {
    uint16_t apple_chanspec;
    uint8_t  txpwr[4];
    uint8_t  max_ant;
    uint8_t  flags;
};
static_assert(sizeof(apple80211_wcl_channel_entry) == 8, "WCL channel entry must be 8 bytes");

struct __attribute__((packed)) apple80211ChannelInfo {
    apple80211_wcl_channel_entry entries[400]; // 0x000..0xc7f
    uint16_t count;                            // 0xc80
    char     cc[3];                            // 0xc82
    uint8_t  is_6e_supported;                  // 0xc85
};
static_assert(sizeof(apple80211ChannelInfo) == 0xc86, "apple80211ChannelInfo must be 0xc86 bytes");

struct __attribute__((packed)) apple80211_key {
    uint32_t version;         // +0x00
    uint32_t key_len;         // +0x04
    uint32_t key_cipher_type; // +0x08
    uint16_t key_flags;       // +0x0c
    uint16_t key_index;       // +0x0e
    uint8_t  key[64];         // +0x10
    uint32_t key_rsc_len;     // +0x50
    uint8_t  key_rsc[8];      // +0x54
    uint8_t  key_ea[6];       // +0x5c
    uint8_t  pad[2];          // +0x62
};

struct __attribute__((packed)) apple80211_assoc_event {
    uint16_t status;        // +0x00 (0 = success)
    uint16_t reason;        // +0x02 (0 = success)
    uint8_t  is_auth;       // +0x04 (1=auth complete, 0=assoc complete)
    uint8_t  bssid[6];      // +0x05
    uint8_t  pad0;          // +0x0b
    uint32_t auth_status;   // +0x0c (0 = success; copied to WCLJoinCandidate+0x10)
    uint32_t auth_reason;   // +0x10 (0 = success)
    uint32_t assoc_status;  // +0x14 (0 = success; copied to WCLJoinCandidate+0x18)
    uint32_t assoc_reason;  // +0x18 (0 = success)
};
static_assert(sizeof(apple80211_assoc_event) == 0x1c, "assoc_event must be 28 bytes");

struct __attribute__((packed)) apple80211_first_beacon_event {
    uint16_t status;    // +0x00
    uint16_t reason;    // +0x02
    uint8_t  bssid[6];  // +0x04
    uint8_t  pad0[2];   // +0x0a
    uint64_t ts;        // +0x0c
};
static_assert(sizeof(apple80211_first_beacon_event) == 0x14, "first_beacon_event must be 20 bytes");

struct __attribute__((packed)) apple80211_connect_cand_result {
    uint8_t  bssid[6];  // +0x00
    uint8_t  pad0[2];   // +0x06
    uint32_t status;    // +0x08 (0 = success)
    uint32_t reason;    // +0x0c (0 = success)
};
static_assert(sizeof(apple80211_connect_cand_result) == 0x10, "cand_result must be 16 bytes");

struct __attribute__((packed)) apple80211_connect_complete_event {
    uint16_t status;    // +0x00 (0 = success)
    uint16_t reason;    // +0x02 (0 = success)
    apple80211_connect_cand_result results[10]; // +0x04..+0xa3 (10 * 16 bytes)
};
static_assert(sizeof(apple80211_connect_complete_event) == 0xa4, "connect_complete must be 164 bytes");

struct __attribute__((packed)) apple80211_link_status_ind {
    uint8_t  bssid[6];  // +0x00
    uint8_t  link_up;   // +0x06
    uint8_t  pad0;      // +0x07
    uint32_t reason;    // +0x08
    uint32_t extra;     // +0x0c
};
static_assert(sizeof(apple80211_link_status_ind) == 0x10, "link_status_ind must be 16 bytes");

struct __attribute__((packed)) apple80211_supplicant_event {
    uint8_t  head[8];
    uint32_t status;
    uint8_t  tail[0x28 - 12];
};
static_assert(sizeof(apple80211_supplicant_event) == 0x28, "supplicant_event must be 40 bytes");

struct __attribute__((packed)) apple80211_rate_entry {
    uint32_t version; // +0x00
    uint32_t rate;    // +0x04 (Mbps)
    uint32_t flags;   // +0x08 (1 = basic rate)
};
static_assert(sizeof(apple80211_rate_entry) == 12, "rate_entry must be 12 bytes");

struct __attribute__((packed)) apple80211_rate_set_data {
    uint32_t version;                  // +0x00
    uint16_t num_rates;                // +0x04
    uint16_t pad;                      // +0x06
    apple80211_rate_entry rates[15];   // +0x08..+0xbb
};
static_assert(sizeof(apple80211_rate_set_data) == 0xbc, "rate_set_data must be 0xbc bytes");

struct __attribute__((packed)) apple80211_mcs_index_set_data {
    uint32_t version;                  // +0x00
    uint8_t  mcs_set_map[10];          // +0x04
    uint8_t  pad[2];                   // +0x0e
};
static_assert(sizeof(apple80211_mcs_index_set_data) == 0x10, "mcs_index_set_data must be 0x10 bytes");

struct __attribute__((packed)) apple80211_vht_mcs_index_set_data {
    uint32_t version;                  // +0x00
    uint16_t vht_mcs_map;              // +0x04
    uint16_t pad;                      // +0x06
};
static_assert(sizeof(apple80211_vht_mcs_index_set_data) == 0x08, "vht_mcs_index_set_data must be 8 bytes");

struct __attribute__((packed)) apple80211_he_mcs_index_set_data {
    uint32_t version;                  // +0x00
    uint16_t he_mcs_map;               // +0x04
    uint16_t pad;                      // +0x06
};
static_assert(sizeof(apple80211_he_mcs_index_set_data) == 0x08, "he_mcs_index_set_data must be 8 bytes");

struct __attribute__((packed)) apple80211_extended_bss_info {
    apple80211_rate_set_data          rate_set;          // +0x00..+0xbb
    apple80211_mcs_index_set_data     ht_mcs;            // +0xbc..+0xcb
    apple80211_vht_mcs_index_set_data vht_mcs;           // +0xcc..+0xd3
    apple80211_he_mcs_index_set_data  he_mcs;            // +0xd4..+0xdb
    uint8_t                           mlo_context[0x37]; // +0xdc..+0x112
    uint8_t                           assoc_rsn_ie[0x101]; // +0x113..+0x213
};
static_assert(sizeof(apple80211_extended_bss_info) == 0x214, "extended_bss_info must be 0x214 bytes");
static_assert(offsetof(apple80211_extended_bss_info, assoc_rsn_ie) == 0x113, "assoc_rsn_ie offset mismatch");

struct __attribute__((packed)) apple80211_wcl_traffic_counters {
    uint64_t counters[7]; // 0x38 bytes
};
static_assert(sizeof(apple80211_wcl_traffic_counters) == 0x38, "traffic_counters must be 0x38 bytes");

struct __attribute__((packed)) apple80211_beacon_info_t {
    uint32_t len;          // +0x00 (total 802.11 Beacon frame len, >= 0x25, <= 0x800)
    uint8_t  frame[0x800]; // +0x04 (24B MAC hdr + 12B fixed beacon body + IEs)
    uint8_t  is_6ghz;      // +0x804
};
static_assert(sizeof(apple80211_beacon_info_t) == 0x805, "beacon_info_t must be 0x805 bytes");

// Helper macros to keep exact vtable slot numbering auditable at a glance.
#define PAD1(p, n) virtual void __pad_##p##_##n();
#define PAD2(p, a, b) PAD1(p, a) PAD1(p, b)
#define PAD4(p, a, b, c, d) PAD2(p, a, b) PAD2(p, c, d)
#define PAD5(p, a, b, c, d, e) PAD4(p, a, b, c, d) PAD1(p, e)
#define PAD8(p, a, b, c, d, e, f, g, h) PAD4(p, a, b, c, d) PAD4(p, e, f, g, h)
#define PAD10(p, a, b, c, d, e, f, g, h, i, j) PAD5(p, a, b, c, d, e) PAD5(p, f, g, h, i, j)

// Exact 465-slot (0..464), 0x128-byte IO80211Controller base stub.
class IO80211Controller : public IOService {
    OSDeclareAbstractStructors(IO80211Controller)
protected:
    uint8_t fIo80211Pad[0x128 - sizeof(IOService)];
public:
    bool init(OSDictionary *dict = nullptr) override;
    void free() override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;

    bool postMessage(IO80211SkywalkInterface *iface, uint32_t msgType,
                     void *data, size_t dataLen, bool sync);

    // Slots 268..269
    PAD2(c, 268, 269)
    // Slot 270
    virtual UInt32 getFeatures() const;
    // Slots 271..357 (87 slots)
    PAD10(c, 271, 272, 273, 274, 275, 276, 277, 278, 279, 280)
    PAD10(c, 281, 282, 283, 284, 285, 286, 287, 288, 289, 290)
    PAD10(c, 291, 292, 293, 294, 295, 296, 297, 298, 299, 300)
    PAD10(c, 301, 302, 303, 304, 305, 306, 307, 308, 309, 310)
    PAD10(c, 311, 312, 313, 314, 315, 316, 317, 318, 319, 320)
    PAD10(c, 321, 322, 323, 324, 325, 326, 327, 328, 329, 330)
    PAD10(c, 331, 332, 333, 334, 335, 336, 337, 338, 339, 340)
    PAD10(c, 341, 342, 343, 344, 345, 346, 347, 348, 349, 350)
    PAD5(c, 351, 352, 353, 354, 355)
    PAD2(c, 356, 357)
    // Slot 358
    virtual IOReturn getHardwareAddress(IOEthernetAddress *address);
    // Slots 359..395 (37 slots)
    PAD10(c, 359, 360, 361, 362, 363, 364, 365, 366, 367, 368)
    PAD10(c, 369, 370, 371, 372, 373, 374, 375, 376, 377, 378)
    PAD10(c, 379, 380, 381, 382, 383, 384, 385, 386, 387, 388)
    PAD5(c, 389, 390, 391, 392, 393)
    PAD2(c, 394, 395)
    // Slot 396..399
    virtual int isCommandProhibited(int cmd);
    virtual bool createWorkQueue();
    PAD1(c, 398)
    virtual IO80211WorkQueue *getWorkQueue() const;
    // Slots 400..404
    PAD5(c, 400, 401, 402, 403, 404)
    // Slot 405
    virtual IOReturn handleCardSpecific(IO80211SkywalkInterface *iface, unsigned long cmd,
                                        void *data, bool isSet);
    // Slots 406..409
    PAD4(c, 406, 407, 408, 409)
    // Slots 410..417
    virtual IOReturn getDRIVER_VERSION(IO80211SkywalkInterface *iface, apple80211_version_data *data);
    virtual IOReturn getHARDWARE_VERSION(IO80211SkywalkInterface *iface, apple80211_version_data *data);
    virtual IOReturn getCARD_CAPABILITIES(IO80211SkywalkInterface *iface, apple80211_capability_data *data);
    virtual IOReturn getPOWER(IO80211SkywalkInterface *iface, apple80211_power_data *data);
    virtual IOReturn setPOWER(IO80211SkywalkInterface *iface, apple80211_power_data *data);
    virtual IOReturn getCOUNTRY_CODE(IO80211SkywalkInterface *iface, apple80211_country_code_data *data);
    virtual IOReturn setCOUNTRY_CODE(IO80211SkywalkInterface *iface, apple80211_country_code_data *data);
    virtual IOReturn setGET_DEBUG_INFO(IO80211SkywalkInterface *iface, void *data);
    // Slots 418..425
    PAD8(c, 418, 419, 420, 421, 422, 423, 424, 425)
    // Slot 426
    virtual CCLogStream *getLogger() const;
    // Slots 427..433
    PAD5(c, 427, 428, 429, 430, 431)
    PAD2(c, 432, 433)
    // Slot 434
    virtual IO80211FaultReporter *getFaultReporterFromDriver();
    // Slots 435..442
    PAD8(c, 435, 436, 437, 438, 439, 440, 441, 442)
    // Slot 443 (inherited concrete IO80211Controller::attachInterface)
    virtual bool attachInterface(OSObject *iface, IOService *provider);
    // Slots 444..463 (20 slots)
    PAD10(c, 444, 445, 446, 447, 448, 449, 450, 451, 452, 453)
    PAD10(c, 454, 455, 456, 457, 458, 459, 460, 461, 462, 463)
    // Slot 464
    virtual IOReturn setMulticastList(const ether_addr *addrs, uint32_t count);
};
static_assert(sizeof(IO80211Controller) == 0x128, "IO80211Controller size mismatch");

// Helper macro for pure virtual slots in IO80211InfraProtocol (470..669).
#define PV1(n) virtual IOReturn __pv_##n(void *);
#define PV2(a, b) PV1(a) PV1(b)
#define PV4(a, b, c, d) PV2(a, b) PV2(c, d)
#define PV5(a, b, c, d, e) PV4(a, b, c, d) PV1(e)
#define PV8(a, b, c, d, e, f, g, h) PV4(a, b, c, d) PV4(e, f, g, h)
#define PV10(a, b, c, d, e, f, g, h, i, j) PV5(a, b, c, d, e) PV5(f, g, h, i, j)

#define UNSUP1(n) IOReturn __pv_##n(void *) override { return kIOReturnUnsupported; }
#define UNSUP2(a, b) UNSUP1(a) UNSUP1(b)
#define UNSUP4(a, b, c, d) UNSUP2(a, b) UNSUP2(c, d)
#define UNSUP5(a, b, c, d, e) UNSUP4(a, b, c, d) UNSUP1(e)
#define UNSUP8(a, b, c, d, e, f, g, h) UNSUP4(a, b, c, d) UNSUP4(e, f, g, h)
#define UNSUP10(a, b, c, d, e, f, g, h, i, j) UNSUP5(a, b, c, d, e) UNSUP5(f, g, h, i, j)

#define OK1(n) IOReturn __pv_##n(void *) override { return kIOReturnSuccess; }

#ifdef XNU_MACOS15
// Exact 657-slot (0..656), 0x130-byte IO80211InfraProtocol base stub (macOS 15 Sequoia).
class IO80211InfraProtocol : public IO80211InfraInterface {
    OSDeclareAbstractStructors(IO80211InfraProtocol)
protected:
    uint8_t fInfraPad[0x130 - sizeof(IOService)];
public:
    // Slots 268..269 inherited from IO80211SkywalkInterface (enable / disable).
    // Slots 270..374 (105 slots)
    PAD10(i, 270, 271, 272, 273, 274, 275, 276, 277, 278, 279)
    PAD10(i, 280, 281, 282, 283, 284, 285, 286, 287, 288, 289)
    PAD10(i, 290, 291, 292, 293, 294, 295, 296, 297, 298, 299)
    PAD10(i, 300, 301, 302, 303, 304, 305, 306, 307, 308, 309)
    PAD10(i, 310, 311, 312, 313, 314, 315, 316, 317, 318, 319)
    PAD10(i, 320, 321, 322, 323, 324, 325, 326, 327, 328, 329)
    PAD10(i, 330, 331, 332, 333, 334, 335, 336, 337, 338, 339)
    PAD10(i, 340, 341, 342, 343, 344, 345, 346, 347, 348, 349)
    PAD10(i, 350, 351, 352, 353, 354, 355, 356, 357, 358, 359)
    PAD10(i, 360, 361, 362, 363, 364, 365, 366, 367, 368, 369)
    PAD5(i, 370, 371, 372, 373, 374)
    // Slot 375
    virtual IO80211Controller *getController();
    // Slots 376..409 (34 slots)
    PAD10(i, 376, 377, 378, 379, 380, 381, 382, 383, 384, 385)
    PAD10(i, 386, 387, 388, 389, 390, 391, 392, 393, 394, 395)
    PAD10(i, 396, 397, 398, 399, 400, 401, 402, 403, 404, 405)
    PAD4(i, 406, 407, 408, 409)
    // Slot 410
    virtual int isCommandProhibited(int cmd);
    // Slots 411..416 (6 slots)
    PAD5(i, 411, 412, 413, 414, 415)
    PAD1(i, 416)
    // Slot 417 (pure virtual in IO80211InfraProtocol on macOS 15)
    virtual IOReturn setMacAddress(void *mloAddrs);
    // Slot 418
    PAD1(i, 418)
    // Slot 419
    virtual CCLogStream *getLogger() const;
    // Slots 420..424 (5 slots)
    PAD5(i, 420, 421, 422, 423, 424)
    // Slots 425..426
    virtual uint32_t getTxQueueDepth();
    virtual uint32_t getRxQueueCapacity();
    // Slots 427..430 (4 slots)
    PAD4(i, 427, 428, 429, 430)
    // Slots 431..439
    virtual uint32_t getTxHeadroom();
    virtual IOSkywalkRxCompletionQueue *getRxCompQueue();
    virtual IOSkywalkTxCompletionQueue *getTxCompQueue();
    virtual IOSkywalkTxSubmissionQueue *getTxSubQueue(uint32_t ac);
    virtual IOSkywalkPacketBufferPool *getTxPacketPool();
    virtual IOSkywalkPacketBufferPool *getRxPacketPool();
    virtual IOReturn enableDatapath();
    virtual IOReturn disableDatapath();
    virtual uint32_t getNumTxQueues();
    // Slots 440..466 (27 slots)
    PAD10(i, 440, 441, 442, 443, 444, 445, 446, 447, 448, 449)
    PAD10(i, 450, 451, 452, 453, 454, 455, 456, 457, 458, 459)
    PAD5(i, 460, 461, 462, 463, 464)
    PAD2(i, 465, 466)

    // Pure virtual protocol slots 467..656 (190 slots)
    virtual IOReturn getCHANNEL(apple80211_channel_data *data);             // 467
    virtual IOReturn getPOWERSAVE(apple80211_powersave_data *data);         // 468
    virtual IOReturn getTXPOWER(apple80211_txpower_data *data);             // 469
    virtual IOReturn getRATE(apple80211_rate_data *data);                   // 470
    virtual IOReturn getOP_MODE(apple80211_opmode_data *data);              // 471
    virtual IOReturn getRSSI(apple80211_rssi_data *data);                   // 472
    virtual IOReturn getSUPPORTED_CHANNELS(apple80211_sup_channel_data *d); // 473
    PV1(474)
    virtual IOReturn getMCS(apple80211_mcs_data *data);                     // 475
    PV8(476, 477, 478, 479, 480, 481, 482, 483)
    PV1(484)
    virtual IOReturn getCOUNTRY_CHANNELS(apple80211_sup_channel_data *d);   // 485
    PV5(486, 487, 488, 489, 490)
    PV1(491)
    virtual IOReturn getHW_SUPPORTED_CHANNELS(apple80211_sup_channel_data *d); // 492
    PV10(493, 494, 495, 496, 497, 498, 499, 500, 501, 502)
    PV1(503)
    virtual IOReturn getBEACON_INFO(apple80211_beacon_info_t *data);        // 504
    PV1(505)
    virtual IOReturn getNSS(apple80211_nss_data *data);                     // 506
    virtual IOReturn getHW_ADDR(apple80211_hw_mac_address *data);           // 507
    PV10(508, 509, 510, 511, 512, 513, 514, 515, 516, 517)
    PV2(518, 519)
    PV1(520)
    virtual IOReturn getWCL_LOW_LATENCY_INFO(void *data);                   // 521
    virtual IOReturn getWCL_BSS_INFO(apple80211_beacon_msg *data);          // 522
    virtual IOReturn getWCL_TRAFFIC_COUNTERS(apple80211_wcl_traffic_counters *data); // 523
    PV2(524, 525)
    virtual IOReturn getWCL_CHANNELS_INFO(apple80211ChannelInfo *data);     // 526
    PV2(527, 528)
    PV1(529)
    virtual IOReturn getWCL_EXTENDED_BSS_INFO(apple80211_extended_bss_info *data); // 530
    PV5(531, 532, 533, 534, 535)
    PV2(536, 537)
    virtual IOReturn setCIPHER_KEY(apple80211_key *data);                   // 538
    PV1(539)
    PV1(540) // setPOWERSAVE
    PV5(541, 542, 543, 544, 545)
    PV1(546)
    PV1(547) // setCLEAR_PMKSA_CACHE
    PV10(548, 549, 550, 551, 552, 553, 554, 555, 556, 557)
    PV10(558, 559, 560, 561, 562, 563, 564, 565, 566, 567)
    PV10(568, 569, 570, 571, 572, 573, 574, 575, 576, 577)
    PV5(578, 579, 580, 581, 582)
    virtual IOReturn setWCL_LEAVE_NETWORK(void *data);                      // 583
    PV2(584, 585)
    PV2(586, 587) // setWCL_LEGACY_ROAM_PROFILE_CONFIG, setWCL_ROAM_PROFILE_CONFIG
    PV1(588)
    virtual IOReturn setWCL_SCAN_ABORT(void *data);                         // 589
    PV2(590, 591) // setWCL_REAL_TIME_MODE, setWCL_ARP_MODE
    virtual IOReturn setWCL_JOIN_ABORT(void *data);                         // 592
    PV1(593) // setWCL_TRIGGER_CC
    virtual IOReturn setWCL_SCAN_REQ(void *data);                           // 594
    virtual IOReturn setWCL_ASSOCIATE(void *data);                          // 595
    PV1(596) // setWCL_QOS_PARAMS
    virtual IOReturn setWCL_LINK_UP_DONE(void *data);                       // 597
    PV1(598) // setWCL_SET_SCAN_HOME_AWAY_TIME
    PV10(599, 600, 601, 602, 603, 604, 605, 606, 607, 608)
    PV5(609, 610, 611, 612, 613)
    PV2(614, 615)
    PV1(616) // setINTERFACE_SETTING
    PV2(617, 618)
    PV1(619) // setIPV4_PARAMS
    PV10(620, 621, 622, 623, 624, 625, 626, 627, 628, 629)
    PV1(630)
    PV1(631) // setIPV6_PARAMS
    PV1(632) // setINFRA_ENUMERATED
    PV10(633, 634, 635, 636, 637, 638, 639, 640, 641, 642)
    PV10(643, 644, 645, 646, 647, 648, 649, 650, 651, 652)
    PV4(653, 654, 655, 656)
};
#else
// Exact 670-slot (0..669), 0x130-byte IO80211InfraProtocol base stub.
class IO80211InfraProtocol : public IO80211InfraInterface {
    OSDeclareAbstractStructors(IO80211InfraProtocol)
protected:
    uint8_t fInfraPad[0x130 - sizeof(IOService)];
public:
    // Slots 268..269 inherited from IO80211SkywalkInterface (enable / disable).
    // Slots 270..374 (105 slots)
    PAD10(i, 270, 271, 272, 273, 274, 275, 276, 277, 278, 279)
    PAD10(i, 280, 281, 282, 283, 284, 285, 286, 287, 288, 289)
    PAD10(i, 290, 291, 292, 293, 294, 295, 296, 297, 298, 299)
    PAD10(i, 300, 301, 302, 303, 304, 305, 306, 307, 308, 309)
    PAD10(i, 310, 311, 312, 313, 314, 315, 316, 317, 318, 319)
    PAD10(i, 320, 321, 322, 323, 324, 325, 326, 327, 328, 329)
    PAD10(i, 330, 331, 332, 333, 334, 335, 336, 337, 338, 339)
    PAD10(i, 340, 341, 342, 343, 344, 345, 346, 347, 348, 349)
    PAD10(i, 350, 351, 352, 353, 354, 355, 356, 357, 358, 359)
    PAD10(i, 360, 361, 362, 363, 364, 365, 366, 367, 368, 369)
    PAD5(i, 370, 371, 372, 373, 374)
    // Slot 375
    virtual IO80211Controller *getController();
    // Slots 376..410 (35 slots)
    PAD10(i, 376, 377, 378, 379, 380, 381, 382, 383, 384, 385)
    PAD10(i, 386, 387, 388, 389, 390, 391, 392, 393, 394, 395)
    PAD10(i, 396, 397, 398, 399, 400, 401, 402, 403, 404, 405)
    PAD5(i, 406, 407, 408, 409, 410)
    // Slot 411
    virtual int isCommandProhibited(int cmd);
    // Slots 412..418 (7 slots)
    PAD5(i, 412, 413, 414, 415, 416)
    PAD2(i, 417, 418)
    // Slot 419
    virtual CCLogStream *getLogger() const;
    // Slots 420..424 (5 slots)
    PAD5(i, 420, 421, 422, 423, 424)
    // Slots 425..426
    virtual uint32_t getTxQueueDepth();
    virtual uint32_t getRxQueueCapacity();
    // Slots 427..430 (4 slots)
    PAD4(i, 427, 428, 429, 430)
    // Slots 431..439
    virtual uint32_t getTxHeadroom();
    virtual IOSkywalkRxCompletionQueue *getRxCompQueue();
    virtual IOSkywalkTxCompletionQueue *getTxCompQueue();
    virtual IOSkywalkTxSubmissionQueue *getTxSubQueue(uint32_t ac);
    virtual IOSkywalkPacketBufferPool *getTxPacketPool();
    virtual IOSkywalkPacketBufferPool *getRxPacketPool();
    virtual IOReturn enableDatapath();
    virtual IOReturn disableDatapath();
    virtual uint32_t getNumTxQueues();
    // Slots 440..469 (30 slots; includes concrete slot 468 setWCL_LINK_STATE_UPDATE)
    PAD10(i, 440, 441, 442, 443, 444, 445, 446, 447, 448, 449)
    PAD10(i, 450, 451, 452, 453, 454, 455, 456, 457, 458, 459)
    PAD10(i, 460, 461, 462, 463, 464, 465, 466, 467, 468, 469)

    // Pure virtual protocol slots 470..669 (200 slots)
    virtual IOReturn setMacAddress(void *mloAddrs);                         // 470
    virtual IOReturn getCHANNEL(apple80211_channel_data *data);             // 471
    virtual IOReturn getPOWERSAVE(apple80211_powersave_data *data);         // 472
    virtual IOReturn getTXPOWER(apple80211_txpower_data *data);             // 473
    virtual IOReturn getRATE(apple80211_rate_data *data);                   // 474
    virtual IOReturn getOP_MODE(apple80211_opmode_data *data);              // 475
    virtual IOReturn getRSSI(apple80211_rssi_data *data);                   // 476
    virtual IOReturn getSUPPORTED_CHANNELS(apple80211_sup_channel_data *d); // 477
    PV1(478)
    virtual IOReturn getMCS(apple80211_mcs_data *data);                     // 479
    PV8(480, 481, 482, 483, 484, 485, 486, 487)
    PV1(488)
    virtual IOReturn getCOUNTRY_CHANNELS(apple80211_sup_channel_data *d);   // 489
    PV5(490, 491, 492, 493, 494)
    PV1(495)
    virtual IOReturn getHW_SUPPORTED_CHANNELS(apple80211_sup_channel_data *d); // 496
    PV10(497, 498, 499, 500, 501, 502, 503, 504, 505, 506)
    PV1(507)
    virtual IOReturn getBEACON_INFO(apple80211_beacon_info_t *data);        // 508
    PV1(509)
    virtual IOReturn getNSS(apple80211_nss_data *data);                     // 510
    virtual IOReturn getHW_ADDR(apple80211_hw_mac_address *data);           // 511
    PV10(512, 513, 514, 515, 516, 517, 518, 519, 520, 521)
    PV2(522, 523)
    PV1(524)
    virtual IOReturn getWCL_LOW_LATENCY_INFO(void *data);                   // 525
    virtual IOReturn getWCL_BSS_INFO(apple80211_beacon_msg *data);          // 526
    virtual IOReturn getWCL_TRAFFIC_COUNTERS(apple80211_wcl_traffic_counters *data); // 527
    PV1(528)
    PV1(529)
    virtual IOReturn getWCL_CHANNELS_INFO(apple80211ChannelInfo *data);     // 530
    PV2(531, 532)
    virtual IOReturn getWCL_EXTENDED_BSS_INFO(apple80211_extended_bss_info *data); // 533
    PV5(534, 535, 536, 537, 538)
    PV2(539, 540)
    PV5(541, 542, 543, 544, 545)
    PV2(546, 547)
    virtual IOReturn setCIPHER_KEY(apple80211_key *data);                   // 548
    PV1(549)
    PV1(550) // setPOWERSAVE
    PV5(551, 552, 553, 554, 555)
    PV1(556)
    PV1(557) // setCLEAR_PMKSA_CACHE
    PV10(558, 559, 560, 561, 562, 563, 564, 565, 566, 567)
    PV10(568, 569, 570, 571, 572, 573, 574, 575, 576, 577)
    PV10(578, 579, 580, 581, 582, 583, 584, 585, 586, 587)
    PV4(588, 589, 590, 591)
    virtual IOReturn setWCL_LEAVE_NETWORK(void *data);                      // 592
    PV2(593, 594)
    PV2(595, 596) // setWCL_LEGACY_ROAM_PROFILE_CONFIG, setWCL_ROAM_PROFILE_CONFIG
    PV1(597)
    virtual IOReturn setWCL_SCAN_ABORT(void *data);                         // 598
    PV2(599, 600) // setWCL_REAL_TIME_MODE, setWCL_ARP_MODE
    virtual IOReturn setWCL_JOIN_ABORT(void *data);                         // 601
    PV1(602)
    virtual IOReturn setWCL_SCAN_REQ(void *data);                           // 603
    virtual IOReturn setWCL_ASSOCIATE(void *data);                          // 604
    PV1(605) // setWCL_QOS_PARAMS
    virtual IOReturn setWCL_LINK_UP_DONE(void *data);                       // 606
    PV1(607) // setWCL_SET_SCAN_HOME_AWAY_TIME
    PV10(608, 609, 610, 611, 612, 613, 614, 615, 616, 617)
    PV5(618, 619, 620, 621, 622)
    PV1(623)
    PV1(624) // setINTERFACE_SETTING
    PV2(625, 626)
    PV1(627) // setIPV4_PARAMS
    PV10(628, 629, 630, 631, 632, 633, 634, 635, 636, 637)
    PV1(638)
    PV1(639) // setIPV6_PARAMS
    PV1(640) // setINFRA_ENUMERATED
    PV10(641, 642, 643, 644, 645, 646, 647, 648, 649, 650)
    PV10(651, 652, 653, 654, 655, 656, 657, 658, 659, 660)
    PV8(661, 662, 663, 664, 665, 666, 667, 668)
    PV1(669)
};
#endif
static_assert(sizeof(IO80211InfraProtocol) == 0x130, "IO80211InfraProtocol size mismatch");

// ============================================================================
// Wire protocol over FKI byte channel 3 (length-prefixed little-endian frames)
// ============================================================================
namespace {

constexpr unsigned int kWifiChan = 3;
constexpr uint32_t kWifiNotAssociated = 0xe0822403U;

constexpr uint32_t kMsgPowerChanged          = 0x01;
constexpr uint32_t kMsgCountryCodeChanged    = 0x0b;
constexpr uint32_t kMsgLqmEvent              = 0x27;
constexpr uint32_t kMsgResetInterface        = 0x31;
constexpr uint32_t kMsgDriverAvailable       = 0x37;
constexpr uint32_t kMsgSupplicantEvent       = 0x4c;
constexpr uint32_t kMsgWclScanResult         = 0xc9;
constexpr uint32_t kMsgWclAuthAssocComplete  = 0xd3;
constexpr uint32_t kMsgWclFirstBeacon        = 0xd4;
constexpr uint32_t kMsgWclConnectComplete    = 0xd5;
constexpr uint32_t kMsgWclJoinAbortComplete  = 0xd6;
constexpr uint32_t kMsgWclLinkStatusInd      = 0xd8;
constexpr uint32_t kMsgWclScanDone           = 0xed;

constexpr uint16_t kWireInitReq   = 0x0001;
constexpr uint16_t kWireSetPower  = 0x0002;
constexpr uint16_t kWireScanReq   = 0x0003;
constexpr uint16_t kWireJoinReq   = 0x0004;
constexpr uint16_t kWireLeaveReq  = 0x0005;
constexpr uint16_t kWireEthTx     = 0x0006;

constexpr uint16_t kWireInitRsp   = 0x0081;
constexpr uint16_t kWirePowerRsp  = 0x0082;
constexpr uint16_t kWireScanAp    = 0x0083;
constexpr uint16_t kWireScanDone  = 0x0084;
constexpr uint16_t kWireJoinRsp   = 0x0085;
constexpr uint16_t kWireLinkInd   = 0x0086;
constexpr uint16_t kWireEthRx     = 0x0087;

constexpr uint8_t kSecSecured    = 0x01;
constexpr uint8_t kSecHasPmk     = 0x02;
constexpr uint8_t kSecWpa3       = 0x04;
constexpr uint8_t kSecWpa3Only   = 0x08;

struct __attribute__((packed)) WireHdr {
    uint16_t type;
    uint16_t len;
};

struct __attribute__((packed)) WireJoinReq {
    uint8_t  ssid_len;
    uint8_t  sec_flags;
    uint8_t  key_len;
    uint8_t  reserved;
    uint8_t  bssid[6];
    uint16_t channel;
    uint8_t  ssid[32];
    uint8_t  key[64];
};

struct __attribute__((packed)) WireInitRsp {
    uint8_t  mac[6];
    uint8_t  power;
    uint8_t  connected;
    char     cc[2];
    uint8_t  ssid_len;
    uint8_t  sec_flags;
    uint8_t  bssid[6];
    uint16_t channel;
    int16_t  rssi;
    uint16_t rate_mbps;
    uint8_t  ssid[32];
};

struct __attribute__((packed)) WireScanAp {
    uint8_t  bssid[6];
    uint8_t  ssid_len;
    uint8_t  sec_flags;
    uint16_t channel;
    int16_t  rssi;
    uint16_t rate_mbps;
    uint8_t  reserved[2];
    uint8_t  ssid[32];
};

struct __attribute__((packed)) WireJoinRsp {
    uint32_t status;
    uint8_t  bssid[6];
    uint8_t  ssid_len;
    uint8_t  sec_flags;
    uint16_t channel;
    int16_t  rssi;
    uint16_t rate_mbps;
    uint8_t  reserved[2];
    uint8_t  ssid[32];
};

struct __attribute__((packed)) WireLinkInd {
    uint8_t  up;
    uint8_t  ssid_len;
    uint8_t  sec_flags;
    uint8_t  reserved;
    uint8_t  bssid[6];
    uint16_t channel;
    int16_t  rssi;
    uint16_t rate_mbps;
    uint8_t  ssid[32];
};

constexpr uint16_t kSupportedChannels[] = {
    1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
    36, 40, 44, 48, 52, 56, 60, 64,
    100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
    149, 153, 157, 161, 165,
};
constexpr size_t kNumSupportedChannels = sizeof(kSupportedChannels) / sizeof(kSupportedChannels[0]);

inline uint16_t channelToAppleChanspec(uint16_t ch)
{
    if (ch <= 14)
        return (uint16_t)(0x1000U | (ch & 0xffU)); // 2.4 GHz, 20 MHz
    return (uint16_t)(0xd000U | (ch & 0xffU));     // 5 GHz, 20 MHz
}

inline uint32_t channelToAppleFlags(uint16_t ch)
{
    // 0x02 = 20 MHz, 0x08 = 2.4 GHz, 0x10 = 5 GHz, 0x80 = active, 0x200 = infra
    return (ch <= 14) ? (0x02U | 0x08U | 0x80U | 0x200U)
                      : (0x02U | 0x10U | 0x80U | 0x200U);
}

// Write an IEEE 802.11 RSN IE (0x30) matching secFlags. When forAssoc is true,
// emit the STA's negotiated single-AKM RSN IE (SAE for WPA3/transitional, PSK for WPA2).
size_t writeRsnIe(uint8_t *dst, uint8_t secFlags, bool forAssoc)
{
    if (!(secFlags & kSecSecured))
        return 0;
    if ((secFlags & kSecWpa3Only) || (forAssoc && (secFlags & kSecWpa3))) {
        static const uint8_t kRsnWpa3Only[] = {
            0x01, 0x00,             // RSN version 1
            0x00, 0x0f, 0xac, 0x04, // Group cipher: CCMP
            0x01, 0x00,             // Pairwise cipher count: 1
            0x00, 0x0f, 0xac, 0x04, // Pairwise cipher: CCMP
            0x01, 0x00,             // AKM count: 1
            0x00, 0x0f, 0xac, 0x08, // AKM: SAE (WPA3-Personal)
            0xcc, 0x00,             // RSN capabilities: MFPC=1 | MFPR=1 | PTKSA=16
            0x00, 0x00,             // PMKID count: 0
            0x00, 0x0f, 0xac, 0x06, // Group Management Cipher: BIP-CMAC-128
        };
        dst[0] = 0x30;
        dst[1] = sizeof(kRsnWpa3Only);
        memcpy(dst + 2, kRsnWpa3Only, sizeof(kRsnWpa3Only));
        return 2 + sizeof(kRsnWpa3Only);
    }
    if (secFlags & kSecWpa3) {
        static const uint8_t kRsnWpa2Wpa3[] = {
            0x01, 0x00,             // RSN version 1
            0x00, 0x0f, 0xac, 0x04, // Group cipher: CCMP
            0x01, 0x00,             // Pairwise cipher count: 1
            0x00, 0x0f, 0xac, 0x04, // Pairwise cipher: CCMP
            0x02, 0x00,             // AKM count: 2
            0x00, 0x0f, 0xac, 0x02, // AKM 1: PSK (WPA2-Personal)
            0x00, 0x0f, 0xac, 0x08, // AKM 2: SAE (WPA3-Personal)
            0x8c, 0x00,             // RSN capabilities: MFPC=1 | MFPR=0 | PTKSA=16
            0x00, 0x00,             // PMKID count: 0
            0x00, 0x0f, 0xac, 0x06, // Group Management Cipher: BIP-CMAC-128
        };
        dst[0] = 0x30;
        dst[1] = sizeof(kRsnWpa2Wpa3);
        memcpy(dst + 2, kRsnWpa2Wpa3, sizeof(kRsnWpa2Wpa3));
        return 2 + sizeof(kRsnWpa2Wpa3);
    }
    static const uint8_t kRsnWpa2[] = {
        0x01, 0x00,             // RSN version 1
        0x00, 0x0f, 0xac, 0x04, // Group cipher: CCMP
        0x01, 0x00,             // Pairwise cipher count: 1
        0x00, 0x0f, 0xac, 0x04, // Pairwise cipher: CCMP
        0x01, 0x00,             // AKM count: 1
        0x00, 0x0f, 0xac, 0x02, // AKM: PSK (WPA2-Personal)
        0x0c, 0x00,             // RSN capabilities
    };
    dst[0] = 0x30;
    dst[1] = sizeof(kRsnWpa2);
    memcpy(dst + 2, kRsnWpa2, sizeof(kRsnWpa2));
    return 2 + sizeof(kRsnWpa2);
}

// Synthesize an Apple BeaconMetaData + IEEE 802.11 Information Elements payload.
size_t buildBeaconMsg(apple80211_beacon_msg *out, const uint8_t ssid[32], uint8_t ssidLen,
                      const uint8_t bssid[6], uint16_t channel, int16_t rssi, uint8_t secFlags)
{
    bzero(out, sizeof(*out));
    if (ssidLen > 32)
        ssidLen = 32;
    if (channel == 0)
        channel = 6;
    if (rssi == 0)
        rssi = -50;
    const int16_t noise = -92;
    uint16_t snr = (rssi > noise) ? (uint16_t)(rssi - noise) : 10;

    out->meta.apple_chanspec = channelToAppleChanspec(channel);
    if (ssidLen > 0)
        memcpy(out->meta.ssid, ssid, ssidLen);
    out->meta.ssid_len = ssidLen;
    out->meta.channel = (uint8_t)(channel & 0xffU);
    memcpy(out->meta.bssid, bssid, 6);
    out->meta.rssi = rssi;
    out->meta.noise = noise;
    out->meta.snr = snr;
    out->meta.beacon_interval = 100;
    out->meta.cap_info = (secFlags & kSecSecured) ? 0x0411U : 0x0401U;
    out->meta.flags = 0x00007007U;

    uint8_t *p = out->ies;
    // IE 0: SSID
    *p++ = 0x00;
    *p++ = ssidLen;
    if (ssidLen > 0) {
        memcpy(p, ssid, ssidLen);
        p += ssidLen;
    }
    // IE 1: Supported Rates (6..54 Mbps or 1..54 Mbps)
    static const uint8_t kRates2g[] = { 0x82, 0x84, 0x8b, 0x96, 0x24, 0x30, 0x48, 0x6c };
    static const uint8_t kRates5g[] = { 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c };
    *p++ = 0x01;
    *p++ = 8;
    memcpy(p, (channel <= 14) ? kRates2g : kRates5g, 8);
    p += 8;

    // IE 3: DS Parameter Set (current channel)
    if (channel <= 14) {
        *p++ = 0x03;
        *p++ = 1;
        *p++ = (uint8_t)channel;
    }

    // IE 45 (0x2d): HT Capabilities (26 bytes)
    *p++ = 0x2d;
    *p++ = 26;
    uint8_t htCap[26];
    bzero(htCap, sizeof(htCap));
    htCap[0] = 0x2d; // LDPC + Short GI 20 + RX STBC
    htCap[1] = 0x01;
    htCap[2] = 0x17; // A-MPDU params
    htCap[3] = 0xff; // MCS 0..7
    htCap[4] = 0xff; // MCS 8..15
    memcpy(p, htCap, sizeof(htCap));
    p += sizeof(htCap);

    // IE 61 (0x3d): HT Operation (22 bytes)
    *p++ = 0x3d;
    *p++ = 22;
    uint8_t htOp[22];
    bzero(htOp, sizeof(htOp));
    htOp[0] = (uint8_t)(channel & 0xffU);
    memcpy(p, htOp, sizeof(htOp));
    p += sizeof(htOp);

    // IE 48 (0x30): RSN IE matching AP's real security (WPA2-PSK, WPA2/WPA3 transitional, or WPA3-SAE)
    p += writeRsnIe(p, secFlags, false);

    uint32_t ieLen = (uint32_t)(p - out->ies);
    out->meta.ie_len = ieLen;
    return sizeof(apple80211_beacon_meta) + ieLen;
}

} // namespace

class XnuWifiInterface;

// ============================================================================
// XnuWifiNub : IOService
//
// Owns the shared IO80211WorkQueue and exposes it via getWorkLoop(), mirroring
// Apple's BusInterface -> Core architecture: IO80211WorkQueue::getThread()
// intentionally returns NULL, so IONetworkController::start() skips
// ml_thread_policy(workLoop->getThread()) only when controller->getWorkLoop()
// matches provider->getWorkLoop().
// ============================================================================
class XnuWifiNub : public IOService {
    OSDeclareDefaultStructors(XnuWifiNub)

    IO80211WorkQueue *fWorkQueue = nullptr;

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOWorkLoop *getWorkLoop() const override { return fWorkQueue; }
    IO80211WorkQueue *getWifiWorkQueue() const { return fWorkQueue; }
};

// ============================================================================
// XnuWifiController : IO80211Controller
// ============================================================================
class XnuWifiController : public IO80211Controller {
    OSDeclareDefaultStructors(XnuWifiController)

    friend class XnuWifiInterface;

    IO80211WorkQueue     *fWorkQueue = nullptr;
    CCPipe               *fCCPipe = nullptr;
    CCPipe               *fCCDataPipe = nullptr;
    CCDataStream         *fFaultStream = nullptr;
    CCLogStream          *fLogger = nullptr;
    CCFaultReporter      *fCCFaultReporter = nullptr;
    IO80211FaultReporter *fFaultReporter = nullptr;
    XnuWifiInterface *fInterface = nullptr;

    IOLock *fStateLock = nullptr;
    IOLock *fChanLock = nullptr;
    IOLock *fTxLock = nullptr;
    int fChanEvent = 0;
    volatile bool fStopping = false;
    bool fChanOpened = false;
    bool fInitReceived = false;

    uint8_t  fMac[6] = { 0x02, 0x58, 0x4e, 0x55, 0x00, 0x02 };
    char     fCountryCode[3] = { 'U', 'S', '\0' };
    bool     fPower = true;
    bool     fAssociated = false;
    uint8_t  fCurSsid[32] = {};
    uint8_t  fCurSsidLen = 0;
    uint8_t  fCurBssid[6] = {};
    uint8_t  fCurSecFlags = 0;
    uint16_t fCurChannel = 36;
    int16_t  fCurRssi = -48;
    uint16_t fCurRateMbps = 433;
    uint8_t  fCachedPmk[32] = {};
    uint8_t  fCachedPmkLen = 0;
    bool     fJoinPending = false;
    apple80211_beacon_msg fCurBeacon = {};
    size_t   fCurBeaconLen = 0;

    uint8_t  fRxBuf[4096] = {};
    size_t   fRxLen = 0;
    uint8_t  fTxScratch[2048] = {};

    static void onChanEvent(void *arg);
    static void workerThread(void *arg, wait_result_t);
    static IOReturn postMessageGatedAction(OSObject *target, void *arg0, void *, void *, void *);
    void postMessageGated(IO80211SkywalkInterface *iface, uint32_t msgType,
                          void *data, size_t dataLen, bool routeToWcl);
    bool sendWireMsg(uint16_t type, const void *payload, uint16_t len);
    void handleWireMsg(uint16_t type, const uint8_t *payload, uint16_t len);
    void createAndRegisterInterface();
    void postLqmUpdate(int16_t rssi);
    void postJoinSuccessEvents(const uint8_t bssid[6], uint8_t secFlags);
    void postJoinFailEvents(const uint8_t bssid[6]);
    void postLinkDownEvent(IO80211SkywalkInterface *iface, const uint8_t bssid[6], uint32_t reason);

public:
    bool init(OSDictionary *dict = nullptr) override;
    void free() override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOWorkLoop *getWorkLoop() const override { return fWorkQueue; }

    UInt32 getFeatures() const override { return 1; } // kIONetworkFeatureNoBSDWait
    IOReturn getHardwareAddress(IOEthernetAddress *address) override;

    int isCommandProhibited(int cmd) override { return 0; }
    bool createWorkQueue() override;
    IO80211WorkQueue *getWorkQueue() const override { return fWorkQueue; }
    IOReturn handleCardSpecific(IO80211SkywalkInterface *iface, unsigned long cmd,
                                void *data, bool isSet) override { return kIOReturnUnsupported; }
    IOReturn getDRIVER_VERSION(IO80211SkywalkInterface *iface, apple80211_version_data *data) override;
    IOReturn getHARDWARE_VERSION(IO80211SkywalkInterface *iface, apple80211_version_data *data) override;
    IOReturn getCARD_CAPABILITIES(IO80211SkywalkInterface *iface, apple80211_capability_data *data) override;
    IOReturn getPOWER(IO80211SkywalkInterface *iface, apple80211_power_data *data) override;
    IOReturn setPOWER(IO80211SkywalkInterface *iface, apple80211_power_data *data) override;
    IOReturn getCOUNTRY_CODE(IO80211SkywalkInterface *iface, apple80211_country_code_data *data) override;
    IOReturn setCOUNTRY_CODE(IO80211SkywalkInterface *iface, apple80211_country_code_data *data) override;
    IOReturn setGET_DEBUG_INFO(IO80211SkywalkInterface *iface, void *data) override { return kIOReturnUnsupported; }
    CCLogStream *getLogger() const override { return fLogger; }
    IO80211FaultReporter *getFaultReporterFromDriver() override { return fFaultReporter; }
    IOReturn setMulticastList(const ether_addr *addrs, uint32_t count) override { return kIOReturnSuccess; }
};

// ============================================================================
// XnuWifiInterface : IO80211InfraProtocol
// ============================================================================
class XnuWifiInterface : public IO80211InfraProtocol {
    OSDeclareDefaultStructors(XnuWifiInterface)

    XnuWifiController          *fController = nullptr;
    IOSkywalkPacketBufferPool  *fTxPool = nullptr;
    IOSkywalkPacketBufferPool  *fRxPool = nullptr;
    IOSkywalkTxSubmissionQueue *fTxSubQueue = nullptr;
    IOSkywalkTxCompletionQueue *fTxCompQueue = nullptr;
    IOSkywalkRxCompletionQueue *fRxCompQueue = nullptr;
    volatile bool               fDatapathUp = false;

    static uint32_t onTxDequeue(OSObject *target, IOSkywalkTxSubmissionQueue *queue,
                                IOSkywalkPacket * const *packets, uint32_t count, void *refCon);

public:
    void setControllerPtr(XnuWifiController *ctrl) { fController = ctrl; }
    void deliverRxEthernetFrame(const uint8_t *frame, size_t len);

    bool init() override;
    void free() override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;

    IOReturn enable(uint32_t flags) override;
    IOReturn disable(uint32_t flags) override;
    IO80211Controller *getController() override { return fController; }
    int isCommandProhibited(int cmd) override { return 0; }
    CCLogStream *getLogger() const override { return fController ? fController->getLogger() : nullptr; }
    uint32_t getTxQueueDepth() override { return 128; }
    uint32_t getRxQueueCapacity() override { return 128; }
    uint32_t getTxHeadroom() override { return 0; }
    IOSkywalkRxCompletionQueue *getRxCompQueue() override { return fRxCompQueue; }
    IOSkywalkTxCompletionQueue *getTxCompQueue() override { return fTxCompQueue; }
    IOSkywalkTxSubmissionQueue *getTxSubQueue(uint32_t ac) override { return fTxSubQueue; }
    IOSkywalkPacketBufferPool *getTxPacketPool() override { return fTxPool; }
    IOSkywalkPacketBufferPool *getRxPacketPool() override { return fRxPool; }
    IOReturn enableDatapath() override;
    IOReturn disableDatapath() override;
    uint32_t getNumTxQueues() override { return 1; }

#ifdef XNU_MACOS15
    // Implemented IO80211InfraProtocol slots (macOS 15 Sequoia, 657-slot layout)
    IOReturn setMacAddress(void *mloAddrs) override { return kIOReturnSuccess; }
    IOReturn getCHANNEL(apple80211_channel_data *data) override;
    IOReturn getPOWERSAVE(apple80211_powersave_data *data) override;
    IOReturn getTXPOWER(apple80211_txpower_data *data) override;
    IOReturn getRATE(apple80211_rate_data *data) override;
    IOReturn getOP_MODE(apple80211_opmode_data *data) override;
    IOReturn getRSSI(apple80211_rssi_data *data) override;
    IOReturn getSUPPORTED_CHANNELS(apple80211_sup_channel_data *data) override;
    UNSUP1(474)
    IOReturn getMCS(apple80211_mcs_data *data) override;
    UNSUP8(476, 477, 478, 479, 480, 481, 482, 483)
    UNSUP1(484)
    IOReturn getCOUNTRY_CHANNELS(apple80211_sup_channel_data *data) override;
    UNSUP5(486, 487, 488, 489, 490)
    UNSUP1(491)
    IOReturn getHW_SUPPORTED_CHANNELS(apple80211_sup_channel_data *data) override;
    UNSUP10(493, 494, 495, 496, 497, 498, 499, 500, 501, 502)
    UNSUP1(503)
    IOReturn getBEACON_INFO(apple80211_beacon_info_t *data) override;
    UNSUP1(505)
    IOReturn getNSS(apple80211_nss_data *data) override;
    IOReturn getHW_ADDR(apple80211_hw_mac_address *data) override;
    UNSUP10(508, 509, 510, 511, 512, 513, 514, 515, 516, 517)
    UNSUP2(518, 519)
    UNSUP1(520)
    IOReturn getWCL_LOW_LATENCY_INFO(void *data) override { if (data) bzero(data, 4); return kIOReturnSuccess; }
    IOReturn getWCL_BSS_INFO(apple80211_beacon_msg *data) override;
    IOReturn getWCL_TRAFFIC_COUNTERS(apple80211_wcl_traffic_counters *data) override;
    UNSUP2(524, 525)
    IOReturn getWCL_CHANNELS_INFO(apple80211ChannelInfo *data) override;
    UNSUP2(527, 528)
    UNSUP1(529)
    IOReturn getWCL_EXTENDED_BSS_INFO(apple80211_extended_bss_info *data) override;
    UNSUP5(531, 532, 533, 534, 535)
    UNSUP2(536, 537)
    IOReturn setCIPHER_KEY(apple80211_key *data) override;
    UNSUP1(539)
    OK1(540) // setPOWERSAVE
    UNSUP5(541, 542, 543, 544, 545)
    UNSUP1(546)
    OK1(547) // setCLEAR_PMKSA_CACHE
    UNSUP2(548, 549)
    OK1(550) // setOFFLOAD_ARP
    UNSUP5(551, 552, 553, 554, 555)
    UNSUP2(556, 557)
    UNSUP10(558, 559, 560, 561, 562, 563, 564, 565, 566, 567)
    UNSUP5(568, 569, 570, 571, 572)
    UNSUP1(573)
    OK1(574) // setBSS_BLACKLIST
    UNSUP2(575, 576)
    OK1(577) // setPM_MODE
    UNSUP5(578, 579, 580, 581, 582)
    IOReturn setWCL_LEAVE_NETWORK(void *data) override;
    UNSUP1(584)
    OK1(585) // setWCL_SET_ROAM_LOCK
    OK1(586) // setWCL_LEGACY_ROAM_PROFILE_CONFIG
    OK1(587) // setWCL_ROAM_PROFILE_CONFIG
    UNSUP1(588)
    IOReturn setWCL_SCAN_ABORT(void *data) override;
    OK1(590) // setWCL_REAL_TIME_MODE
    OK1(591) // setWCL_ARP_MODE
    IOReturn setWCL_JOIN_ABORT(void *data) override;
    OK1(593) // setWCL_TRIGGER_CC
    IOReturn setWCL_SCAN_REQ(void *data) override;
    IOReturn setWCL_ASSOCIATE(void *data) override;
    OK1(596) // setWCL_QOS_PARAMS
    IOReturn setWCL_LINK_UP_DONE(void *data) override;
    OK1(598) // setWCL_SET_SCAN_HOME_AWAY_TIME
    UNSUP10(599, 600, 601, 602, 603, 604, 605, 606, 607, 608)
    UNSUP4(609, 610, 611, 612)
    OK1(613) // setWCL_CONFIG_BG_PARAMS
    UNSUP2(614, 615)
    OK1(616) // setINTERFACE_SETTING
    UNSUP2(617, 618)
    OK1(619) // setIPV4_PARAMS
    UNSUP5(620, 621, 622, 623, 624)
    UNSUP2(625, 626)
    OK1(627) // setWCL_UPDATE_FAST_LANE
    UNSUP2(628, 629)
    UNSUP1(630)
    OK1(631) // setIPV6_PARAMS
    OK1(632) // setINFRA_ENUMERATED
    UNSUP10(633, 634, 635, 636, 637, 638, 639, 640, 641, 642)
    UNSUP10(643, 644, 645, 646, 647, 648, 649, 650, 651, 652)
    UNSUP4(653, 654, 655, 656)
#else
    // Implemented IO80211InfraProtocol slots
    IOReturn setMacAddress(void *mloAddrs) override { return kIOReturnSuccess; }
    IOReturn getCHANNEL(apple80211_channel_data *data) override;
    IOReturn getPOWERSAVE(apple80211_powersave_data *data) override;
    IOReturn getTXPOWER(apple80211_txpower_data *data) override;
    IOReturn getRATE(apple80211_rate_data *data) override;
    IOReturn getOP_MODE(apple80211_opmode_data *data) override;
    IOReturn getRSSI(apple80211_rssi_data *data) override;
    IOReturn getSUPPORTED_CHANNELS(apple80211_sup_channel_data *data) override;
    UNSUP1(478)
    IOReturn getMCS(apple80211_mcs_data *data) override;
    UNSUP8(480, 481, 482, 483, 484, 485, 486, 487)
    UNSUP1(488)
    IOReturn getCOUNTRY_CHANNELS(apple80211_sup_channel_data *data) override;
    UNSUP5(490, 491, 492, 493, 494)
    UNSUP1(495)
    IOReturn getHW_SUPPORTED_CHANNELS(apple80211_sup_channel_data *data) override;
    UNSUP10(497, 498, 499, 500, 501, 502, 503, 504, 505, 506)
    UNSUP1(507)
    IOReturn getBEACON_INFO(apple80211_beacon_info_t *data) override;
    UNSUP1(509)
    IOReturn getNSS(apple80211_nss_data *data) override;
    IOReturn getHW_ADDR(apple80211_hw_mac_address *data) override;
    UNSUP10(512, 513, 514, 515, 516, 517, 518, 519, 520, 521)
    UNSUP2(522, 523)
    UNSUP1(524)
    IOReturn getWCL_LOW_LATENCY_INFO(void *data) override { if (data) bzero(data, 4); return kIOReturnSuccess; }
    IOReturn getWCL_BSS_INFO(apple80211_beacon_msg *data) override;
    IOReturn getWCL_TRAFFIC_COUNTERS(apple80211_wcl_traffic_counters *data) override;
    UNSUP1(528)
    UNSUP1(529)
    IOReturn getWCL_CHANNELS_INFO(apple80211ChannelInfo *data) override;
    UNSUP2(531, 532)
    IOReturn getWCL_EXTENDED_BSS_INFO(apple80211_extended_bss_info *data) override;
    UNSUP5(534, 535, 536, 537, 538)
    UNSUP2(539, 540)
    UNSUP5(541, 542, 543, 544, 545)
    UNSUP2(546, 547)
    IOReturn setCIPHER_KEY(apple80211_key *data) override;
    UNSUP1(549)
    OK1(550) // setPOWERSAVE
    UNSUP5(551, 552, 553, 554, 555)
    UNSUP1(556)
    OK1(557) // setCLEAR_PMKSA_CACHE
    UNSUP2(558, 559)
    OK1(560) // setOFFLOAD_ARP
    UNSUP5(561, 562, 563, 564, 565)
    UNSUP2(566, 567)
    UNSUP10(568, 569, 570, 571, 572, 573, 574, 575, 576, 577)
    UNSUP5(578, 579, 580, 581, 582)
    UNSUP1(583)
    OK1(584) // setBSS_BLACKLIST
    UNSUP2(585, 586)
    OK1(587) // setPM_MODE
    UNSUP4(588, 589, 590, 591)
    IOReturn setWCL_LEAVE_NETWORK(void *data) override;
    UNSUP1(593)
    OK1(594) // setWCL_SET_ROAM_LOCK
    OK1(595) // setWCL_LEGACY_ROAM_PROFILE_CONFIG
    OK1(596) // setWCL_ROAM_PROFILE_CONFIG
    UNSUP1(597)
    IOReturn setWCL_SCAN_ABORT(void *data) override;
    OK1(599) // setWCL_REAL_TIME_MODE
    OK1(600) // setWCL_ARP_MODE
    IOReturn setWCL_JOIN_ABORT(void *data) override;
    OK1(602) // setWCL_TRIGGER_CC
    IOReturn setWCL_SCAN_REQ(void *data) override;
    IOReturn setWCL_ASSOCIATE(void *data) override;
    OK1(605) // setWCL_QOS_PARAMS
    IOReturn setWCL_LINK_UP_DONE(void *data) override;
    OK1(607) // setWCL_SET_SCAN_HOME_AWAY_TIME
    UNSUP10(608, 609, 610, 611, 612, 613, 614, 615, 616, 617)
    UNSUP2(618, 619)
    UNSUP1(620)
    OK1(621) // setWCL_CONFIG_BG_PARAMS
    UNSUP1(622)
    UNSUP1(623)
    OK1(624) // setINTERFACE_SETTING
    UNSUP2(625, 626)
    OK1(627) // setIPV4_PARAMS
    UNSUP5(628, 629, 630, 631, 632)
    UNSUP2(633, 634)
    OK1(635) // setWCL_UPDATE_FAST_LANE
    UNSUP2(636, 637)
    UNSUP1(638)
    OK1(639) // setIPV6_PARAMS
    OK1(640) // setINFRA_ENUMERATED
    UNSUP10(641, 642, 643, 644, 645, 646, 647, 648, 649, 650)
    UNSUP10(651, 652, 653, 654, 655, 656, 657, 658, 659, 660)
    UNSUP8(661, 662, 663, 664, 665, 666, 667, 668)
    UNSUP1(669)
#endif
};

OSDefineMetaClassAndStructors(XnuWifiNub, IOService)
OSDefineMetaClassAndStructors(XnuWifiController, IO80211Controller)
OSDefineMetaClassAndStructors(XnuWifiInterface, IO80211InfraProtocol)

// ============================================================================
// XnuWifiNub Implementation
// ============================================================================

bool XnuWifiNub::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    fWorkQueue = IO80211WorkQueue::workQueue();
    if (!fWorkQueue) {
        IOLog("XnuWifiNub: IO80211WorkQueue::workQueue() failed\n");
        return false;
    }
    registerService();
    return true;
}

void XnuWifiNub::stop(IOService *provider)
{
    IOService::stop(provider);
}

void XnuWifiNub::free()
{
    OSSafeReleaseNULL(fWorkQueue);
    IOService::free();
}

// ============================================================================
// XnuWifiController Implementation
// ============================================================================

bool XnuWifiController::init(OSDictionary *dict)
{
    if (!IO80211Controller::init(dict))
        return false;
    fStateLock = IOLockAlloc();
    fChanLock  = IOLockAlloc();
    fTxLock    = IOLockAlloc();
    return fStateLock && fChanLock && fTxLock;
}

void XnuWifiController::free()
{
    OSSafeReleaseNULL(fFaultReporter);
    OSSafeReleaseNULL(fCCFaultReporter);
    OSSafeReleaseNULL(fLogger);
    OSSafeReleaseNULL(fFaultStream);
    OSSafeReleaseNULL(fCCDataPipe);
    OSSafeReleaseNULL(fCCPipe);
    OSSafeReleaseNULL(fWorkQueue);
    if (fTxLock)    { IOLockFree(fTxLock);    fTxLock = nullptr; }
    if (fChanLock)  { IOLockFree(fChanLock);  fChanLock = nullptr; }
    if (fStateLock) { IOLockFree(fStateLock); fStateLock = nullptr; }
    IO80211Controller::free();
}

bool XnuWifiController::createWorkQueue()
{
    if (!fWorkQueue)
        fWorkQueue = IO80211WorkQueue::workQueue();
    return fWorkQueue != nullptr;
}

bool XnuWifiController::start(IOService *provider)
{
    // Share the provider nub's IO80211WorkQueue so controller->getWorkLoop() ==
    // provider->getWorkLoop() (matching Apple's BusInterface -> Core invariant).
    if (auto *nub = OSDynamicCast(XnuWifiNub, provider)) {
        fWorkQueue = nub->getWifiWorkQueue();
        if (fWorkQueue)
            fWorkQueue->retain();
    }
    if (!createWorkQueue()) {
        IOLog("XnuWifi: failed to obtain IO80211WorkQueue\n");
        return false;
    }

    CCPipeOptions pipeOpts;
    bzero(&pipeOpts, sizeof(pipeOpts));
    uint64_t cap = 0x10000ULL, thresh = 0x6666ULL, flags = 0x200200000ULL;
    uint32_t fsz = 1000;
    memcpy(pipeOpts.raw + 0x10, &cap, sizeof(cap));
    memcpy(pipeOpts.raw + 0x18, &thresh, sizeof(thresh));
    memcpy(pipeOpts.raw + 0x20, &fsz, sizeof(fsz));
    strlcpy((char *)(pipeOpts.raw + 0x24),  "XnuWifi", 256);
    strlcpy((char *)(pipeOpts.raw + 0x124), "XnuWifi", 256);
    memcpy(pipeOpts.raw + 0x224, &flags, sizeof(flags));
    strlcpy((char *)(pipeOpts.raw + 0x244), "WiFi", 256);

    // Pipe type 0 -> CCLogPipe (for CCLogStream), pipe type 1 -> CCDataPipe (for CCDataStream / CCFaultReporter).
    uint32_t pipeTypeLog = 0;
    memcpy(pipeOpts.raw + 0x00, &pipeTypeLog, sizeof(pipeTypeLog));
    fCCPipe = CCPipe::withOwnerNameCapacity(this, "org.xnulinux.driver.XnuWifi", "XnuWifiLog", &pipeOpts);

    CCPipeOptions dataPipeOpts;
    bzero(&dataPipeOpts, sizeof(dataPipeOpts));
    uint32_t pipeTypeData = 1, dataOpts = 2;
    uint64_t dataCap = 0x80ULL; // Max queued blobs (matches AppleBCMWLANLogger)
    IOService *pipeOwner = this;
    memcpy(dataPipeOpts.raw + 0x00, &pipeTypeData, sizeof(pipeTypeData));
    memcpy(dataPipeOpts.raw + 0x04, &dataOpts, sizeof(dataOpts));
    memcpy(dataPipeOpts.raw + 0x10, &dataCap, sizeof(dataCap));
    strlcpy((char *)(dataPipeOpts.raw + 0x24),  "XnuWifiData", 256);
    strlcpy((char *)(dataPipeOpts.raw + 0x124), "XnuWifiData", 256);
    memcpy(dataPipeOpts.raw + 0x230, &pipeOwner, sizeof(pipeOwner));
    strlcpy((char *)(dataPipeOpts.raw + 0x244), "WiFi", 256);
    fCCDataPipe = CCPipe::withOwnerNameCapacity(this, "org.xnulinux.driver.XnuWifi", "XnuWifiData", &dataPipeOpts);
    if (!fCCPipe || !fCCDataPipe) {
        IOLog("XnuWifi: CCPipe::withOwnerNameCapacity failed (%p/%p)\n", fCCPipe, fCCDataPipe);
        return false;
    }
    // Start both CoreCapture pipes so CCLogPipe::start() / CCDataPipe::start()
    // allocate their IOTimerEventSource on fWorkQueue (otherwise CCDataPipe::enqueueBlob
    // dereferences a NULL notifyTimer if CCFaultReporter completes a report).
    if (!fCCPipe->startPipe() || !fCCDataPipe->startPipe()) {
        IOLog("XnuWifi: CCPipe::startPipe failed\n");
        return false;
    }

    CCStreamOptions streamOpts;
    bzero(&streamOpts, sizeof(streamOpts));
    uint64_t logLevel = 0xffffffffffffffffULL;
    IOService *owner = this;
    memcpy(streamOpts.raw + 0x08, &logLevel, sizeof(logLevel));
    memcpy(streamOpts.raw + 0x30, &owner, sizeof(owner));
    strlcpy((char *)(streamOpts.raw + 0x58), "XnuWifiFaults", 240);
    fFaultStream = CCDataStream::withPipeAndName(fCCDataPipe, "XnuWifiFaults", &streamOpts);

    strlcpy((char *)(streamOpts.raw + 0x58), "XnuWifiLog", 240);
    fLogger = CCLogStream::withPipeAndName(fCCPipe, "XnuWifiLog", &streamOpts);

    if (fFaultStream)
        fCCFaultReporter = CCFaultReporter::withStreamWorkloop(fFaultStream, fWorkQueue);
    if (fCCFaultReporter)
        fFaultReporter = IO80211FaultReporter::allocWithParams(fCCFaultReporter);
    if (!fFaultReporter || !fLogger) {
        IOLog("XnuWifi: failed to create CoreCapture logger/faultReporter (%p/%p/%p/%p)\n",
              fLogger, fFaultStream, fCCFaultReporter, fFaultReporter);
        return false;
    }

    if (!IO80211Controller::start(provider)) {
        IOLog("XnuWifi: IO80211Controller::start failed\n");
        return false;
    }

    int err = linux64_chan_open(kWifiChan, &XnuWifiController::onChanEvent, this);
    if (err == 0) {
        fChanOpened = true;
    } else {
        IOLog("XnuWifi: linux64_chan_open(%u) returned %d (continuing without host channel)\n",
              kWifiChan, err);
    }

    // Spawn worker thread: performs initial INIT handshake with xnud_wifi,
    // registers XnuWifiInterface (outside IOResources matching thread to avoid
    // any IOBSD wait deadlock), and pumps event-driven channel 3 frames.
    thread_t th;
    if (kernel_thread_start(&XnuWifiController::workerThread, this, &th) == KERN_SUCCESS)
        thread_deallocate(th);

    registerService();
    IOLog("XnuWifi: controller started (channel %u %s)\n",
          kWifiChan, fChanOpened ? "open" : "unavailable");
    return true;
}

void XnuWifiController::stop(IOService *provider)
{
    fStopping = true;
    if (fChanOpened) {
        linux64_chan_close(kWifiChan);
        fChanOpened = false;
    }
    if (fChanLock) {
        IOLockLock(fChanLock);
        IOLockWakeup(fChanLock, &fChanEvent, false);
        IOLockUnlock(fChanLock);
    }
    if (fInterface) {
        fInterface->stop(this);
        fInterface->detach(this);
        OSSafeReleaseNULL(fInterface);
    }
    if (fCCDataPipe)
        fCCDataPipe->stopPipe();
    if (fCCPipe)
        fCCPipe->stopPipe();
    IO80211Controller::stop(provider);
}

void XnuWifiController::onChanEvent(void *arg)
{
    auto *self = static_cast<XnuWifiController *>(arg);
    if (!self || !self->fChanLock)
        return;
    IOLockLock(self->fChanLock);
    IOLockWakeup(self->fChanLock, &self->fChanEvent, false);
    IOLockUnlock(self->fChanLock);
}

bool XnuWifiController::sendWireMsg(uint16_t type, const void *payload, uint16_t len)
{
    if (!fChanOpened || !fTxLock || len > 1900)
        return false;
    IOLockLock(fTxLock);
    unsigned long in = 0, out = 0;
    unsigned int st = linux64_chan_state(kWifiChan, &in, &out);
    if (!(st & LINUX64_CHAN_OPEN) || (st & LINUX64_CHAN_HUP) || out < (unsigned long)(sizeof(WireHdr) + len)) {
        IOLockUnlock(fTxLock);
        return false;
    }
    WireHdr hdr = { type, len };
    memcpy(fTxScratch, &hdr, sizeof(hdr));
    if (len > 0 && payload)
        memcpy(fTxScratch + sizeof(hdr), payload, len);
    long w = linux64_chan_write(kWifiChan, fTxScratch, sizeof(hdr) + len);
    IOLockUnlock(fTxLock);
    return w == (long)(sizeof(hdr) + len);
}

struct XnuWifiPostMsgArgs {
    IO80211SkywalkInterface *iface;
    uint32_t msgType;
    void    *data;
    size_t   dataLen;
    bool     routeToWcl;
};

IOReturn XnuWifiController::postMessageGatedAction(OSObject *target, void *arg0, void *, void *, void *)
{
    auto *self = static_cast<XnuWifiController *>(target);
    auto *a = static_cast<XnuWifiPostMsgArgs *>(arg0);
    if (!self || !a || !a->iface)
        return kIOReturnBadArgument;
    self->postMessage(a->iface, a->msgType, a->data, a->dataLen, a->routeToWcl);
    return kIOReturnSuccess;
}

void XnuWifiController::postMessageGated(IO80211SkywalkInterface *iface, uint32_t msgType,
                                         void *data, size_t dataLen, bool routeToWcl)
{
    if (!iface || !fWorkQueue)
        return;
    if (fWorkQueue->inGate()) {
        postMessage(iface, msgType, data, dataLen, routeToWcl);
        return;
    }
    XnuWifiPostMsgArgs args = { iface, msgType, data, dataLen, routeToWcl };
    fWorkQueue->runAction(&XnuWifiController::postMessageGatedAction, this, &args);
}

void XnuWifiController::postLqmUpdate(int16_t rssi)
{
    if (!fInterface)
        return;
    if (rssi == 0)
        rssi = -48;
    int16_t noise = -92;
    uint16_t snr = (rssi > noise) ? (uint16_t)(rssi - noise) : 10;

    // Binary-verified apple80211_lqm_event_data (0x1dc bytes) consumed by
    // WCLNetManager::handleLqmUpdate() to refresh beacon/rx freshness timers
    // (+0x150 and +0x158) so the 60s missed-beacon watchdog never trips.
    uint8_t lqm[0x1dc];
    bzero(lqm, sizeof(lqm));
    int32_t rssi32 = rssi;
    uint32_t txFail = 0, rxFrames = 10, rxOk = 10, bcnRecv = 10;
    lqm[0x00] = 1; // rssi valid
    memcpy(lqm + 0x04, &rssi32, sizeof(rssi32));
    lqm[0x0b] = 1; // noise valid
    memcpy(lqm + 0x0c, &noise, sizeof(noise));
    lqm[0x0e] = 1; // snr valid
    memcpy(lqm + 0x10, &snr, sizeof(snr));
    lqm[0x12] = 1; // link quality valid
    lqm[0x13] = 100;
    memcpy(lqm + 0x14, &txFail, sizeof(txFail));
    memcpy(lqm + 0x1c, &rxFrames, sizeof(rxFrames));
    memcpy(lqm + 0x24, &rxOk, sizeof(rxOk));
    memcpy(lqm + 0x28, &bcnRecv, sizeof(bcnRecv));
    lqm[0x30] = 1;  // beacon count valid
    lqm[0x1d8] = 1; // LQM payload valid
    lqm[0x1d9] = 1; // beacon freshness valid
    postMessageGated(fInterface, kMsgLqmEvent, lqm, sizeof(lqm), true);
}

void XnuWifiController::postJoinSuccessEvents(const uint8_t bssid[6], uint8_t secFlags)
{
    if (!fInterface)
        return;
    uint64_t now = mach_absolute_time();

    // 1. Auth complete (is_auth = 1, all status/reason fields 0)
    apple80211_assoc_event evAuth;
    bzero(&evAuth, sizeof(evAuth));
    evAuth.is_auth = 1;
    memcpy(evAuth.bssid, bssid, 6);
    postMessageGated(fInterface, kMsgWclAuthAssocComplete, &evAuth, sizeof(evAuth), true);

    // 2. Assoc complete (is_auth = 0, all status/reason fields 0)
    apple80211_assoc_event evAssoc;
    bzero(&evAssoc, sizeof(evAssoc));
    evAssoc.is_auth = 0;
    memcpy(evAssoc.bssid, bssid, 6);
    postMessageGated(fInterface, kMsgWclAuthAssocComplete, &evAssoc, sizeof(evAssoc), true);

    // 3. First beacon received
    apple80211_first_beacon_event evBcn;
    bzero(&evBcn, sizeof(evBcn));
    memcpy(evBcn.bssid, bssid, 6);
    evBcn.ts = now;
    postMessageGated(fInterface, kMsgWclFirstBeacon, &evBcn, sizeof(evBcn), true);

    // 4. Link status UP — MUST precede connectComplete so WCLNetManager::firstLinkUp
    // sees WCLJoinManager active (joinIsBusy==1) and calls WCLNetManager::linkUp()
    // instead of tearing down the link with "join out of sync".
    apple80211_link_status_ind evLink;
    bzero(&evLink, sizeof(evLink));
    memcpy(evLink.bssid, bssid, 6);
    evLink.link_up = 1;
    postMessageGated(fInterface, kMsgWclLinkStatusInd, &evLink, sizeof(evLink), true);

    // 5. Supplicant 4-way handshake complete (when secured)
    if (secFlags & kSecSecured) {
        apple80211_supplicant_event evSup;
        bzero(&evSup, sizeof(evSup));
        evSup.status = 0;
        postMessageGated(fInterface, kMsgSupplicantEvent, &evSup, sizeof(evSup), true);
    }

    // 6. Connect complete (0xa4 bytes: overall status/reason + per-candidate results)
    apple80211_connect_complete_event evConn;
    bzero(&evConn, sizeof(evConn));
    memcpy(evConn.results[0].bssid, bssid, 6);
    postMessageGated(fInterface, kMsgWclConnectComplete, &evConn, sizeof(evConn), true);

    // 7. Initial LQM update so WCLNetManager beacon freshness timestamps are primed.
    IOLockLock(fStateLock);
    int16_t curRssi = fCurRssi;
    IOLockUnlock(fStateLock);
    postLqmUpdate(curRssi);
}

void XnuWifiController::postLinkDownEvent(IO80211SkywalkInterface *iface,
                                          const uint8_t bssid[6], uint32_t reason)
{
    if (!iface)
        return;
    apple80211_link_status_ind evLink;
    bzero(&evLink, sizeof(evLink));
    if (bssid)
        memcpy(evLink.bssid, bssid, 6);
    evLink.link_up = 0;
    evLink.reason = reason;
    postMessageGated(iface, kMsgWclLinkStatusInd, &evLink, sizeof(evLink), true);
}

void XnuWifiController::postJoinFailEvents(const uint8_t bssid[6])
{
    if (!fInterface)
        return;
    apple80211_connect_complete_event evConn;
    bzero(&evConn, sizeof(evConn));
    evConn.status = 1;
    evConn.reason = 1;
    memcpy(evConn.results[0].bssid, bssid, 6);
    evConn.results[0].status = 1;
    evConn.results[0].reason = 1;
    postMessageGated(fInterface, kMsgWclConnectComplete, &evConn, sizeof(evConn), true);

    postLinkDownEvent(fInterface, bssid, 1);
}

void XnuWifiController::handleWireMsg(uint16_t type, const uint8_t *payload, uint16_t len)
{
    switch (type) {
    case kWireInitRsp: {
        if (len < sizeof(WireInitRsp))
            return;
        WireInitRsp rsp;
        memcpy(&rsp, payload, sizeof(rsp));
        IOLockLock(fStateLock);
        bool macNonZero = false;
        for (int i = 0; i < 6; i++)
            if (rsp.mac[i] != 0) macNonZero = true;
        if (macNonZero)
            memcpy(fMac, rsp.mac, 6);
        fPower = (rsp.power != 0);
        if (rsp.cc[0] >= 'A' && rsp.cc[0] <= 'Z' && rsp.cc[1] >= 'A' && rsp.cc[1] <= 'Z') {
            fCountryCode[0] = rsp.cc[0];
            fCountryCode[1] = rsp.cc[1];
            fCountryCode[2] = '\0';
        }
        /* Always start in unassociated WCL S0(LINK_DOWN) at boot; airportd associates cleanly
         * via setWCL_ASSOCIATE -> kWireJoinRsp (instant no-op join on already_conn hosts). */
        fAssociated = false;
        fJoinPending = false;
        fCurSsidLen = 0;
        fCurBeaconLen = 0;
        fCurChannel = rsp.channel ? rsp.channel : 36;
        fCurRssi = rsp.rssi ? rsp.rssi : -48;
        fCurRateMbps = rsp.rate_mbps ? rsp.rate_mbps : 433;
        fInitReceived = true;
        IOLockUnlock(fStateLock);
        IOLog("XnuWifi: host init MAC=%02x:%02x:%02x:%02x:%02x:%02x power=%d cc=%s assoc=%d ch=%u\n",
              fMac[0], fMac[1], fMac[2], fMac[3], fMac[4], fMac[5],
              fPower ? 1 : 0, fCountryCode, fAssociated ? 1 : 0, fCurChannel);
        break;
    }
    case kWirePowerRsp: {
        if (len < 1)
            return;
        bool pwr = (payload[0] != 0);
        bool wasAssociated = false;
        uint8_t prevBssid[6] = {};
        IOLockLock(fStateLock);
        wasAssociated = fAssociated;
        memcpy(prevBssid, fCurBssid, 6);
        fPower = pwr;
        if (!pwr) {
            fAssociated = false;
            fJoinPending = false;
            fCurSsidLen = 0;
            fCurBeaconLen = 0;
        }
        IOLockUnlock(fStateLock);
        if (fInterface) {
            if (!pwr && wasAssociated)
                postLinkDownEvent(fInterface, prevBssid, 3); // WLAN_REASON_DEAUTH_LEAVING
            postMessageGated(fInterface, kMsgPowerChanged, nullptr, 0, true);
        }
        break;
    }
    case kWireScanAp: {
        if (len < sizeof(WireScanAp) || !fInterface)
            return;
        WireScanAp ap;
        memcpy(&ap, payload, sizeof(ap));
        apple80211_beacon_msg bcn;
        size_t blen = buildBeaconMsg(&bcn, ap.ssid, ap.ssid_len, ap.bssid,
                                     ap.channel, ap.rssi, ap.sec_flags);
        postMessageGated(fInterface, kMsgWclScanResult, &bcn, blen, true);
        break;
    }
    case kWireScanDone: {
        uint32_t status = 0;
        if (len >= 4)
            memcpy(&status, payload, 4);
        if (fInterface)
            postMessageGated(fInterface, kMsgWclScanDone, &status, sizeof(status), true);
        break;
    }
    case kWireJoinRsp: {
        if (len < sizeof(WireJoinRsp))
            return;
        WireJoinRsp rsp;
        memcpy(&rsp, payload, sizeof(rsp));
        IOLockLock(fStateLock);
        fJoinPending = false;
        if (rsp.status == 0) {
            fAssociated = true;
            fCurSsidLen = rsp.ssid_len <= 32 ? rsp.ssid_len : 32;
            memcpy(fCurSsid, rsp.ssid, fCurSsidLen);
            memcpy(fCurBssid, rsp.bssid, 6);
            fCurSecFlags = rsp.sec_flags;
            fCurChannel = rsp.channel ? rsp.channel : 36;
            fCurRssi = rsp.rssi ? rsp.rssi : -48;
            fCurRateMbps = rsp.rate_mbps ? rsp.rate_mbps : 433;
            fCurBeaconLen = buildBeaconMsg(&fCurBeacon, fCurSsid, fCurSsidLen,
                                           fCurBssid, fCurChannel, fCurRssi, fCurSecFlags);
        } else {
            fAssociated = false;
            fCurSsidLen = 0;
            fCurBeaconLen = 0;
        }
        IOLockUnlock(fStateLock);
        IOLog("XnuWifi: join %s ssid='%.*s' ch=%u rssi=%d sec=0x%02x\n",
              rsp.status == 0 ? "OK" : "FAIL",
              (int)fCurSsidLen, (const char *)fCurSsid, fCurChannel, fCurRssi, rsp.sec_flags);
        if (rsp.status == 0)
            postJoinSuccessEvents(rsp.bssid, rsp.sec_flags);
        else
            postJoinFailEvents(rsp.bssid);
        break;
    }
    case kWireLinkInd: {
        if (len < sizeof(WireLinkInd))
            return;
        WireLinkInd ind;
        memcpy(&ind, payload, sizeof(ind));
        bool wasAssociated = false;
        uint8_t prevBssid[6] = {};
        IOLockLock(fStateLock);
        wasAssociated = fAssociated;
        memcpy(prevBssid, fCurBssid, 6);
        fAssociated = (ind.up != 0);
        if (fAssociated) {
            if (ind.ssid_len > 0) {
                fCurSsidLen = ind.ssid_len <= 32 ? ind.ssid_len : 32;
                memcpy(fCurSsid, ind.ssid, fCurSsidLen);
            }
            memcpy(fCurBssid, ind.bssid, 6);
            fCurSecFlags = ind.sec_flags;
            if (ind.channel) fCurChannel = ind.channel;
            if (ind.rssi)    fCurRssi = ind.rssi;
            if (ind.rate_mbps) fCurRateMbps = ind.rate_mbps;
            fCurBeaconLen = buildBeaconMsg(&fCurBeacon, fCurSsid, fCurSsidLen,
                                           fCurBssid, fCurChannel, fCurRssi, fCurSecFlags);
        } else {
            fJoinPending = false;
            fCurSsidLen = 0;
            fCurBeaconLen = 0;
        }
        IOLockUnlock(fStateLock);
        if (fInterface) {
            if (ind.up != 0) {
                apple80211_link_status_ind ev;
                bzero(&ev, sizeof(ev));
                memcpy(ev.bssid, ind.bssid, 6);
                ev.link_up = 1;
                postMessageGated(fInterface, kMsgWclLinkStatusInd, &ev, sizeof(ev), true);
            } else if (wasAssociated) {
                bool indBssidValid = false;
                for (int i = 0; i < 6; i++) {
                    if (ind.bssid[i] != 0)
                        indBssidValid = true;
                }
                postLinkDownEvent(fInterface, indBssidValid ? ind.bssid : prevBssid, 3);
            }
        }
        break;
    }
    case kWireEthRx: {
        if (fInterface && len >= ETHER_HDR_LEN)
            fInterface->deliverRxEthernetFrame(payload, len);
        break;
    }
    default:
        break;
    }
}

void XnuWifiController::createAndRegisterInterface()
{
    auto *iface = new XnuWifiInterface;
    if (!iface || !iface->init()) {
        OSSafeReleaseNULL(iface);
        IOLog("XnuWifi: failed to allocate/init XnuWifiInterface\n");
        return;
    }
    iface->setControllerPtr(this);
    iface->setInterfaceId(0);
    iface->setInterfaceRole(1); // Primary infra station interface (en1)

    if (!iface->attach(this)) {
        OSSafeReleaseNULL(iface);
        IOLog("XnuWifi: iface->attach failed\n");
        return;
    }
    if (!attachInterface(iface, this)) {
        IOLog("XnuWifi: controller->attachInterface returned false (continuing)\n");
    }
    if (!iface->start(this)) {
        iface->detach(this);
        OSSafeReleaseNULL(iface);
        IOLog("XnuWifi: iface->start failed\n");
        return;
    }
    fInterface = iface;
    IOLog("XnuWifi: infrastructure Skywalk interface registered\n");

    // Announce driver availability (APPLE80211_M_DRIVER_AVAILABLE, 0xf8 bytes)
    // and firmware ready (APPLE80211_M_RESET_INTERFACE, uint32_t = 1) so
    // IO80211ControllerMonitor sets isDriverAvailable=1 and WCLSystemStateManager
    // transitions from DEFER -> CAN_SEND_NOTIFICATION and loads WCL channels.
    uint8_t avail[0xf8];
    bzero(avail, sizeof(avail));
    uint32_t one = 1;
    memcpy(avail + 0x00, &one, sizeof(one));
    memcpy(avail + 0x08, &one, sizeof(one));
    postMessageGated(fInterface, kMsgDriverAvailable, avail, sizeof(avail), true);

    uint32_t fwLoaded = 1;
    postMessageGated(fInterface, kMsgResetInterface, &fwLoaded, sizeof(fwLoaded), true);
    postMessageGated(fInterface, kMsgCountryCodeChanged, nullptr, 0, true);
    postMessageGated(fInterface, kMsgPowerChanged, nullptr, 0, true);
}

void XnuWifiController::workerThread(void *arg, wait_result_t)
{
    auto *self = static_cast<XnuWifiController *>(arg);
    bool initSent = false;
    bool ifaceCreated = false;
    uint64_t startNs = 0;
    clock_get_uptime(&startNs);
    uint64_t waitLimitNs = 0, lqmIntervalNs = 0, lastLqmNs = 0;
    nanoseconds_to_absolutetime(1500ULL * 1000000ULL, &waitLimitNs);
    nanoseconds_to_absolutetime(15000ULL * 1000000ULL, &lqmIntervalNs);

    while (!self->fStopping) {
        if (self->fChanOpened) {
            unsigned long in = 0, out = 0;
            unsigned int st = linux64_chan_state(kWifiChan, &in, &out);

            if ((st & LINUX64_CHAN_HUP) && !(st & LINUX64_CHAN_OPEN)) {
                // Host restarted xnud: reopen channel cleanly to accept new stream.
                linux64_chan_close(kWifiChan);
                self->fRxLen = 0;
                initSent = false;
                if (linux64_chan_open(kWifiChan, &XnuWifiController::onChanEvent, self) != 0)
                    self->fChanOpened = false;
            } else if ((st & LINUX64_CHAN_OPEN) && !initSent) {
                if (self->sendWireMsg(kWireInitReq, nullptr, 0))
                    initSent = true;
            }

            // Drain available bytes and dispatch complete framed messages
            for (;;) {
                size_t room = sizeof(self->fRxBuf) - self->fRxLen;
                if (room == 0) {
                    self->fRxLen = 0;
                    room = sizeof(self->fRxBuf);
                }
                long n = linux64_chan_read(kWifiChan, self->fRxBuf + self->fRxLen, room);
                if (n <= 0)
                    break;
                self->fRxLen += (size_t)n;
                while (self->fRxLen >= sizeof(WireHdr)) {
                    WireHdr hdr;
                    memcpy(&hdr, self->fRxBuf, sizeof(hdr));
                    size_t total = sizeof(WireHdr) + hdr.len;
                    if (total > sizeof(self->fRxBuf)) {
                        self->fRxLen = 0;
                        break;
                    }
                    if (self->fRxLen < total)
                        break;
                    self->handleWireMsg(hdr.type, self->fRxBuf + sizeof(WireHdr), hdr.len);
                    size_t rem = self->fRxLen - total;
                    if (rem > 0)
                        memmove(self->fRxBuf, self->fRxBuf + total, rem);
                    self->fRxLen = rem;
                }
            }
        }

        if (!ifaceCreated) {
            uint64_t now = 0;
            clock_get_uptime(&now);
            if (self->fInitReceived || !self->fChanOpened || (now - startNs) >= waitLimitNs) {
                self->createAndRegisterInterface();
                ifaceCreated = true;
            }
        }

        bool associated = false;
        int16_t curRssi = -48;
        IOLockLock(self->fStateLock);
        associated = self->fAssociated;
        curRssi = self->fCurRssi;
        IOLockUnlock(self->fStateLock);

        if (ifaceCreated && associated) {
            uint64_t now = 0;
            clock_get_uptime(&now);
            if (lastLqmNs == 0 || (now - lastLqmNs) >= lqmIntervalNs) {
                self->postLqmUpdate(curRssi);
                lastLqmNs = now;
            }
        } else {
            lastLqmNs = 0;
        }

        // Sleep until channel event arrives (zero idle polling when disconnected;
        // 15s LQM heartbeat deadline while associated to keep beacon watchdog happy).
        IOLockLock(self->fChanLock);
        unsigned long in = 0, out = 0;
        unsigned int st = self->fChanOpened ? linux64_chan_state(kWifiChan, &in, &out) : 0;
        bool hasWork = (in > 0) || ((st & LINUX64_CHAN_OPEN) && !initSent);
        if (!self->fStopping && !hasWork) {
            if (!ifaceCreated) {
                AbsoluteTime deadline;
                clock_interval_to_deadline(100, kMillisecondScale, &deadline);
                IOLockSleepDeadline(self->fChanLock, &self->fChanEvent, deadline, THREAD_UNINT);
            } else if (associated) {
                AbsoluteTime deadline;
                clock_interval_to_deadline(15000, kMillisecondScale, &deadline);
                IOLockSleepDeadline(self->fChanLock, &self->fChanEvent, deadline, THREAD_UNINT);
            } else {
                IOLockSleep(self->fChanLock, &self->fChanEvent, THREAD_UNINT);
            }
        }
        IOLockUnlock(self->fChanLock);
    }
}

IOReturn XnuWifiController::getHardwareAddress(IOEthernetAddress *address)
{
    if (!address)
        return kIOReturnBadArgument;
    IOLockLock(fStateLock);
    memcpy(address->bytes, fMac, 6);
    IOLockUnlock(fStateLock);
    return kIOReturnSuccess;
}

IOReturn XnuWifiController::getDRIVER_VERSION(IO80211SkywalkInterface *, apple80211_version_data *data)
{
    if (!data)
        return kIOReturnBadArgument;
    static const char kVer[] = "XnuWifi 1.0.0";
    data->version = 1;
    data->string_len = (uint16_t)(sizeof(kVer) - 1);
    memcpy(data->string, kVer, sizeof(kVer));
    return kIOReturnSuccess;
}

IOReturn XnuWifiController::getHARDWARE_VERSION(IO80211SkywalkInterface *, apple80211_version_data *data)
{
    if (!data)
        return kIOReturnBadArgument;
    static const char kHw[] = "XnuWifi Virtual 802.11ac/ax";
    data->version = 1;
    data->string_len = (uint16_t)(sizeof(kHw) - 1);
    memcpy(data->string, kHw, sizeof(kHw));
    return kIOReturnSuccess;
}

IOReturn XnuWifiController::getCARD_CAPABILITIES(IO80211SkywalkInterface *, apple80211_capability_data *data)
{
    if (!data)
        return kIOReturnBadArgument;
    bzero(data, sizeof(*data));
    data->version = 1;
    data->capabilities[0]  = 0x6f; // WEP, TKIP, AES, WPA, WPA2, ShortSlot
    data->capabilities[1]  = 0xe6; // RSN, 11n/HT, PowerSave
    data->capabilities[2]  = 0x73; // WCL / Skywalk infra capabilities
    data->capabilities[5]  = 0x41; // VHT / 5GHz
    data->capabilities[6]  = 0x10; // MFP / 802.11w PMF (AppleBCMWLANCore flag 0x26)
    data->capabilities[8]  = 0x01;
    data->capabilities[9]  = 0x0a; // Base + WPA3-SAE (AppleBCMWLANCore flag 0x41 -> +0x0d |= 0x08)
    data->capabilities[12] = 0x08; // SAE-H2E (AppleBCMWLANCore flag 0x64 -> +0x10 |= 0x08)
#ifndef XNU_MACOS15
    data->capabilities[20] = 0x01; // Extended RSN AKMs (IO80211BSSBeacon::setCardCap +0x18)
#endif
    return kIOReturnSuccess;
}

IOReturn XnuWifiController::getPOWER(IO80211SkywalkInterface *, apple80211_power_data *data)
{
    if (!data)
        return kIOReturnBadArgument;
    bzero(data, sizeof(*data));
    data->version = 1;
    data->num_radios = 1;
    IOLockLock(fStateLock);
    data->power_state[0] = fPower ? 1U : 0U;
    IOLockUnlock(fStateLock);
    return kIOReturnSuccess;
}

IOReturn XnuWifiController::setPOWER(IO80211SkywalkInterface *iface, apple80211_power_data *data)
{
    if (!data)
        return kIOReturnBadArgument;
    bool newPwr = (data->power_state[0] != 0);
    bool wasAssociated = false;
    uint8_t prevBssid[6] = {};
    IOLockLock(fStateLock);
    wasAssociated = fAssociated;
    memcpy(prevBssid, fCurBssid, 6);
    fPower = newPwr;
    if (!newPwr) {
        fAssociated = false;
        fJoinPending = false;
        fCurSsidLen = 0;
        fCurBeaconLen = 0;
    }
    IOLockUnlock(fStateLock);

    uint8_t p = newPwr ? 1 : 0;
    sendWireMsg(kWireSetPower, &p, sizeof(p));
    if (iface) {
        if (!newPwr && wasAssociated)
            postLinkDownEvent(iface, prevBssid, 3);
        postMessageGated(iface, kMsgPowerChanged, nullptr, 0, true);
    }
    return kIOReturnSuccess;
}

IOReturn XnuWifiController::getCOUNTRY_CODE(IO80211SkywalkInterface *, apple80211_country_code_data *data)
{
    if (!data)
        return kIOReturnBadArgument;
    bzero(data, sizeof(*data));
    data->version = 1;
    IOLockLock(fStateLock);
    data->cc[0] = fCountryCode[0];
    data->cc[1] = fCountryCode[1];
    data->cc[2] = '\0';
    IOLockUnlock(fStateLock);
    return kIOReturnSuccess;
}

IOReturn XnuWifiController::setCOUNTRY_CODE(IO80211SkywalkInterface *iface, apple80211_country_code_data *data)
{
    if (!data)
        return kIOReturnBadArgument;
    if (data->cc[0] >= 'A' && data->cc[0] <= 'Z' && data->cc[1] >= 'A' && data->cc[1] <= 'Z') {
        IOLockLock(fStateLock);
        fCountryCode[0] = data->cc[0];
        fCountryCode[1] = data->cc[1];
        fCountryCode[2] = '\0';
        IOLockUnlock(fStateLock);
        if (iface)
            postMessageGated(iface, kMsgCountryCodeChanged, nullptr, 0, true);
    }
    return kIOReturnSuccess;
}

// ============================================================================
// XnuWifiInterface Implementation
// ============================================================================

bool XnuWifiInterface::init()
{
    return IO80211InfraInterface::init();
}

void XnuWifiInterface::free()
{
    OSSafeReleaseNULL(fTxSubQueue);
    OSSafeReleaseNULL(fTxCompQueue);
    OSSafeReleaseNULL(fRxCompQueue);
    OSSafeReleaseNULL(fTxPool);
    OSSafeReleaseNULL(fRxPool);
    IO80211InfraInterface::free();
}

bool XnuWifiInterface::start(IOService *provider)
{
    if (!fController)
        fController = OSDynamicCast(XnuWifiController, provider);
    if (!fController || !fController->fWorkQueue)
        return false;

    if (!IO80211InfraInterface::start(provider)) {
        IOLog("XnuWifiInterface: IO80211InfraInterface::start failed\n");
        return false;
    }

    IOSkywalkPacketBufferPool::PoolOptions poolOpts;
    bzero(&poolOpts, sizeof(poolOpts));
    poolOpts.packetCount = 128;
    poolOpts.bufferCount = 128;
    poolOpts.bufferSize = 2048;
    poolOpts.maxBuffersPerPacket = 1;
    poolOpts.memorySegmentSize = 0;
    poolOpts.poolFlags = 0x1000; // KBIF_VIRTUAL_DEVICE (no hardware DMA)
    // packetType = 1 (kIOSkywalkPacketTypeNetwork -> NEXUS_META_TYPE_PACKET)
    fTxPool = IOSkywalkPacketBufferPool::withName("XnuWifiTxPool", this, 1, &poolOpts);
    fRxPool = IOSkywalkPacketBufferPool::withName("XnuWifiRxPool", this, 1, &poolOpts);
    if (!fTxPool || !fRxPool) {
        IOLog("XnuWifiInterface: packet pool creation failed (%p/%p)\n", fTxPool, fRxPool);
        return false;
    }

    fTxSubQueue  = IOSkywalkTxSubmissionQueue::withPool(fTxPool, 128, 0, this, &XnuWifiInterface::onTxDequeue, this, 0);
    fTxCompQueue = IOSkywalkTxCompletionQueue::withPool(fTxPool, 128, 1, this, nullptr, nullptr, 0);
    fRxCompQueue = IOSkywalkRxCompletionQueue::withPool(fRxPool, 128, 2, this, nullptr, nullptr, 0);
    if (!fTxSubQueue || !fTxCompQueue || !fRxCompQueue) {
        IOLog("XnuWifiInterface: Skywalk queue creation failed\n");
        return false;
    }

    fController->fWorkQueue->addEventSource(fTxSubQueue);
    fController->fWorkQueue->addEventSource(fTxCompQueue);
    fController->fWorkQueue->addEventSource(fRxCompQueue);

    IOSkywalkEthernetInterface::RegistrationInfo regInfo;
    bzero(&regInfo, sizeof(regInfo));
    initRegistrationInfo(&regInfo, 1, sizeof(regInfo));
    uint32_t v3 = 3, v1 = 1, v2 = 2, depth = 128, headroom = 0;
    memcpy(regInfo.raw + 0x0c, &v3, 4);
    memcpy(regInfo.raw + 0x10, &v1, 4);
    memcpy(regInfo.raw + 0x14, &v2, 4);
    memcpy(regInfo.raw + 0x24, &depth, 4);
    memcpy(regInfo.raw + 0x28, &depth, 4);
    memcpy(regInfo.raw + 0x3c, &headroom, 4);
    IOLockLock(fController->fStateLock);
    memcpy(regInfo.raw + 0x108, fController->fMac, 6);
    IOLockUnlock(fController->fStateLock);

    IOSkywalkPacketQueue *queues[3] = { fTxSubQueue, fTxCompQueue, fRxCompQueue };
    IOReturn ret = registerInfraEthernetInterface(&regInfo, queues, 3, fTxPool, fRxPool);
    if (ret != kIOReturnSuccess) {
        IOLog("XnuWifiInterface: registerInfraEthernetInterface failed (0x%x)\n", ret);
        return false;
    }

    setProperty("IOBuiltin", true);
    registerService(kIOServiceSynchronous);
    return true;
}

void XnuWifiInterface::stop(IOService *provider)
{
    fDatapathUp = false;
    if (fController && fController->fWorkQueue) {
        if (fTxSubQueue)  fController->fWorkQueue->removeEventSource(fTxSubQueue);
        if (fTxCompQueue) fController->fWorkQueue->removeEventSource(fTxCompQueue);
        if (fRxCompQueue) fController->fWorkQueue->removeEventSource(fRxCompQueue);
    }
    IO80211InfraInterface::stop(provider);
}

IOReturn XnuWifiInterface::enable(uint32_t flags)
{
    IOReturn ret = IO80211SkywalkInterface::enable(flags);
    if (ret != kIOReturnSuccess) {
        IOLog("XnuWifiInterface: IO80211SkywalkInterface::enable(0x%x) failed (0x%x)\n", flags, ret);
        return ret;
    }
    return enableDatapath();
}

IOReturn XnuWifiInterface::disable(uint32_t flags)
{
    disableDatapath();
    return IO80211SkywalkInterface::disable(flags);
}

IOReturn XnuWifiInterface::enableDatapath()
{
    if (fTxSubQueue)  fTxSubQueue->enable();
    if (fTxCompQueue) fTxCompQueue->enable();
    if (fRxCompQueue) fRxCompQueue->enable();
    fDatapathUp = true;
    IOLog("XnuWifiInterface: datapath enabled\n");
    return kIOReturnSuccess;
}

IOReturn XnuWifiInterface::disableDatapath()
{
    fDatapathUp = false;
    if (fTxSubQueue)  fTxSubQueue->disable();
    if (fTxCompQueue) fTxCompQueue->disable();
    if (fRxCompQueue) fRxCompQueue->disable();
    return kIOReturnSuccess;
}

uint32_t XnuWifiInterface::onTxDequeue(OSObject *target, IOSkywalkTxSubmissionQueue *,
                                       IOSkywalkPacket * const *packets, uint32_t count, void *)
{
    auto *self = static_cast<XnuWifiInterface *>(target);
    if (!self || !self->fController || !packets || count == 0)
        return count;

    for (uint32_t i = 0; i < count; i++) {
        IOSkywalkPacket *pkt = packets[i];
        if (!pkt || pkt->getPacketBufferCount() == 0)
            continue;
        uint8_t *base = static_cast<uint8_t *>(pkt->getDataVirtualAddress());
        uint16_t off = pkt->getDataOffset();
        uint32_t len = pkt->getDataLength();
        if (self->fDatapathUp && base && len >= ETHER_HDR_LEN && len <= 1518)
            self->fController->sendWireMsg(kWireEthTx, base + off, (uint16_t)len);
    }
    if (self->fTxCompQueue)
        self->fTxCompQueue->enqueuePackets(packets, count, 0);
    return count;
}

void XnuWifiInterface::deliverRxEthernetFrame(const uint8_t *frame, size_t len)
{
    if (!fDatapathUp || !fRxPool || !fRxCompQueue || !frame || len < ETHER_HDR_LEN || len > 1518)
        return;
    IOSkywalkPacket *pkt = nullptr;
    if (fRxPool->allocatePacket(&pkt, 0) != kIOReturnSuccess || !pkt)
        return;
    // Populate IOSkywalkPacket::_buffers[0] from the packet's buflet before
    // accessing virtual address (kIODirectionIn = 2, no source submission queue).
    if (pkt->prepareWithQueue(nullptr, 2, 0) != kIOReturnSuccess || pkt->getPacketBufferCount() == 0) {
        fRxPool->deallocatePacket(pkt);
        return;
    }
    void *va = pkt->getDataVirtualAddress();
    if (!va) {
        fRxPool->deallocatePacket(pkt);
        return;
    }
    memcpy(va, frame, len);
    pkt->setDataOffsetAndLength(0, (uint32_t)len);
    IOSkywalkPacket *arr[1] = { pkt };
    if (fRxCompQueue->enqueuePackets(arr, 1, 0) != kIOReturnSuccess)
        fRxPool->deallocatePacket(pkt);
}

IOReturn XnuWifiInterface::getCHANNEL(apple80211_channel_data *data)
{
    if (!data || !fController)
        return kIOReturnBadArgument;
    IOLockLock(fController->fStateLock);
    uint16_t ch = fController->fCurChannel ? fController->fCurChannel : 36;
    IOLockUnlock(fController->fStateLock);
    data->version = 1;
    data->channel.version = 1;
    data->channel.channel = ch;
    data->channel.flags = channelToAppleFlags(ch);
    return kIOReturnSuccess;
}

IOReturn XnuWifiInterface::getPOWERSAVE(apple80211_powersave_data *data)
{
    if (!data)
        return kIOReturnBadArgument;
    data->version = 1;
    data->powersave_level = 0;
    return kIOReturnSuccess;
}

IOReturn XnuWifiInterface::getTXPOWER(apple80211_txpower_data *data)
{
    if (!data)
        return kIOReturnBadArgument;
    data->version = 1;
    data->txpower_unit = 1; // dBm
    data->txpower = 20;
    return kIOReturnSuccess;
}

IOReturn XnuWifiInterface::getRATE(apple80211_rate_data *data)
{
    if (!data || !fController)
        return kIOReturnBadArgument;
    IOLockLock(fController->fStateLock);
    bool assoc = fController->fAssociated;
    uint16_t rate = fController->fCurRateMbps ? fController->fCurRateMbps : 433;
    IOLockUnlock(fController->fStateLock);
    if (!assoc)
        return kWifiNotAssociated;
    bzero(data, sizeof(*data));
    data->version = 1;
    data->num_radios = 1;
    data->rate[0] = rate;
    return kIOReturnSuccess;
}

IOReturn XnuWifiInterface::getOP_MODE(apple80211_opmode_data *data)
{
    if (!data)
        return kIOReturnBadArgument;
    data->version = 1;
    data->op_mode = 1; // APPLE80211_M_STA
    return kIOReturnSuccess;
}

IOReturn XnuWifiInterface::getRSSI(apple80211_rssi_data *data)
{
    if (!data || !fController)
        return kIOReturnBadArgument;
    IOLockLock(fController->fStateLock);
    bool assoc = fController->fAssociated;
    int16_t rssi = fController->fCurRssi ? fController->fCurRssi : -48;
    IOLockUnlock(fController->fStateLock);
    if (!assoc)
        return kWifiNotAssociated;
    bzero(data, sizeof(*data));
    data->version = 1;
    data->num_radios = 1;
    data->rssi_unit = 1; // dBm
    data->rssi[0] = rssi;
    data->aggregate_rssi = rssi;
    return kIOReturnSuccess;
}

IOReturn XnuWifiInterface::getSUPPORTED_CHANNELS(apple80211_sup_channel_data *data)
{
    if (!data)
        return kIOReturnBadArgument;
    data->version = 1;
    data->num_channels = (uint32_t)kNumSupportedChannels;
    for (size_t i = 0; i < kNumSupportedChannels; i++) {
        data->supported_channels[i].version = 1;
        data->supported_channels[i].channel = kSupportedChannels[i];
        data->supported_channels[i].flags = channelToAppleFlags(kSupportedChannels[i]);
    }
    return kIOReturnSuccess;
}

IOReturn XnuWifiInterface::getCOUNTRY_CHANNELS(apple80211_sup_channel_data *data)
{
    return getSUPPORTED_CHANNELS(data);
}

IOReturn XnuWifiInterface::getHW_SUPPORTED_CHANNELS(apple80211_sup_channel_data *data)
{
    return getSUPPORTED_CHANNELS(data);
}

IOReturn XnuWifiInterface::getBEACON_INFO(apple80211_beacon_info_t *data)
{
    if (!data || !fController)
        return kIOReturnBadArgument;
    apple80211_beacon_msg bcn;
    bool assoc = false;
    IOLockLock(fController->fStateLock);
    assoc = fController->fAssociated && fController->fCurBeaconLen >= sizeof(apple80211_beacon_meta);
    if (assoc)
        memcpy(&bcn, &fController->fCurBeacon, sizeof(bcn));
    IOLockUnlock(fController->fStateLock);
    if (!assoc)
        return kWifiNotAssociated;

    uint32_t ieLen = bcn.meta.ie_len;
    if (ieLen > sizeof(bcn.ies))
        ieLen = sizeof(bcn.ies);
    if (36U + ieLen > sizeof(data->frame))
        ieLen = (uint32_t)(sizeof(data->frame) - 36U);

    bzero(data, sizeof(*data));
    uint8_t *f = data->frame;
    // 24-byte IEEE 802.11 Beacon management frame header
    f[0] = 0x80; // Management, subtype Beacon
    f[1] = 0x00;
    memset(f + 4, 0xff, 6);                // DA: broadcast
    memcpy(f + 10, bcn.meta.bssid, 6);     // SA: BSSID
    memcpy(f + 16, bcn.meta.bssid, 6);     // BSSID
    // 12-byte fixed Beacon body: timestamp(8) + interval(2) + cap_info(2)
    uint64_t ts = mach_absolute_time();
    uint16_t interval = bcn.meta.beacon_interval ? bcn.meta.beacon_interval : 100;
    uint16_t cap = bcn.meta.cap_info;
    memcpy(f + 24, &ts, sizeof(ts));
    memcpy(f + 32, &interval, sizeof(interval));
    memcpy(f + 34, &cap, sizeof(cap));
    if (ieLen > 0)
        memcpy(f + 36, bcn.ies, ieLen);
    data->len = 36U + ieLen;
    data->is_6ghz = 0;
    return kIOReturnSuccess;
}

IOReturn XnuWifiInterface::getMCS(apple80211_mcs_data *data)
{
    if (!data)
        return kIOReturnBadArgument;
    data->version = 1;
    data->index = 9;
    return kIOReturnSuccess;
}

IOReturn XnuWifiInterface::getNSS(apple80211_nss_data *data)
{
    if (!data)
        return kIOReturnBadArgument;
    data->version = 1;
    data->nss = 2;
    return kIOReturnSuccess;
}

IOReturn XnuWifiInterface::getHW_ADDR(apple80211_hw_mac_address *data)
{
    if (!data || !fController)
        return kIOReturnBadArgument;
    bzero(data, sizeof(*data));
    data->version = 1;
    IOLockLock(fController->fStateLock);
    memcpy(data->mac, fController->fMac, 6);
    IOLockUnlock(fController->fStateLock);
    return kIOReturnSuccess;
}

IOReturn XnuWifiInterface::getWCL_BSS_INFO(apple80211_beacon_msg *data)
{
    if (!data || !fController)
        return kIOReturnBadArgument;
    IOLockLock(fController->fStateLock);
    bool assoc = fController->fAssociated && fController->fCurBeaconLen >= sizeof(apple80211_beacon_meta);
    if (assoc)
        memcpy(data, &fController->fCurBeacon, fController->fCurBeaconLen);
    IOLockUnlock(fController->fStateLock);
    return assoc ? kIOReturnSuccess : kWifiNotAssociated;
}

IOReturn XnuWifiInterface::getWCL_TRAFFIC_COUNTERS(apple80211_wcl_traffic_counters *data)
{
    if (!data)
        return kIOReturnBadArgument;
    bzero(data, sizeof(*data));
    return kIOReturnSuccess;
}

IOReturn XnuWifiInterface::getWCL_EXTENDED_BSS_INFO(apple80211_extended_bss_info *data)
{
    if (!data || !fController)
        return kIOReturnBadArgument;
    IOLockLock(fController->fStateLock);
    bool assoc = fController->fAssociated;
    uint16_t ch = fController->fCurChannel ? fController->fCurChannel : 36;
    uint8_t secFlags = fController->fCurSecFlags;
    IOLockUnlock(fController->fStateLock);
    if (!assoc)
        return kWifiNotAssociated;

    bzero(data, sizeof(*data));

    static const uint32_t kRates2g[8] = { 1, 2, 5, 11, 18, 24, 36, 54 };
    static const uint32_t kBasic2g[8] = { 1, 1, 1,  1,  0,  0,  0,  0 };
    static const uint32_t kRates5g[8] = { 6, 9, 12, 18, 24, 36, 48, 54 };
    static const uint32_t kBasic5g[8] = { 1, 0,  1,  0,  1,  0,  0,  0 };
    const uint32_t *rates = (ch <= 14) ? kRates2g : kRates5g;
    const uint32_t *basic = (ch <= 14) ? kBasic2g : kBasic5g;

    data->rate_set.version = 1;
    data->rate_set.num_rates = 8;
    for (uint16_t i = 0; i < 8; i++) {
        data->rate_set.rates[i].version = 1;
        data->rate_set.rates[i].rate = rates[i];
        data->rate_set.rates[i].flags = basic[i];
    }

    data->ht_mcs.version = 1;
    data->ht_mcs.mcs_set_map[0] = 0xff; // HT MCS 0..7
    data->ht_mcs.mcs_set_map[1] = 0xff; // HT MCS 8..15

    data->vht_mcs.version = 1;
    data->vht_mcs.vht_mcs_map = 0xfffa; // 2x2 VHT MCS 0..9

    data->he_mcs.version = 1;
    data->he_mcs.he_mcs_map = 0xffff;   // Non-HE

    writeRsnIe(data->assoc_rsn_ie, secFlags, true);
    return kIOReturnSuccess;
}

IOReturn XnuWifiInterface::getWCL_CHANNELS_INFO(apple80211ChannelInfo *data)
{
    if (!data || !fController)
        return kIOReturnBadArgument;
    bzero(data, sizeof(*data));
    data->count = (uint16_t)kNumSupportedChannels;
    IOLockLock(fController->fStateLock);
    data->cc[0] = fController->fCountryCode[0];
    data->cc[1] = fController->fCountryCode[1];
    data->cc[2] = '\0';
    IOLockUnlock(fController->fStateLock);
    data->is_6e_supported = 0;
    for (size_t i = 0; i < kNumSupportedChannels; i++) {
        data->entries[i].apple_chanspec = channelToAppleChanspec(kSupportedChannels[i]);
        data->entries[i].txpwr[0] = 20;
        data->entries[i].max_ant = 2;
        data->entries[i].flags = 0;
    }
    return kIOReturnSuccess;
}

IOReturn XnuWifiInterface::setCIPHER_KEY(apple80211_key *data)
{
    if (!data || !fController)
        return kIOReturnSuccess;
    // Cache 32-byte PMK when macOS installs it ahead of association.
    if (data->key_len == 32 && (data->key_cipher_type == 7 || data->key_cipher_type == 0)) {
        IOLockLock(fController->fStateLock);
        memcpy(fController->fCachedPmk, data->key, 32);
        fController->fCachedPmkLen = 32;
        IOLockUnlock(fController->fStateLock);
    }
    return kIOReturnSuccess;
}

IOReturn XnuWifiInterface::setWCL_SCAN_REQ(void *)
{
    if (!fController)
        return kIOReturnError;
    if (!fController->sendWireMsg(kWireScanReq, nullptr, 0)) {
        uint32_t status = 0;
        fController->postMessageGated(this, kMsgWclScanDone, &status, sizeof(status), true);
    }
    return kIOReturnSuccess;
}

IOReturn XnuWifiInterface::setWCL_SCAN_ABORT(void *)
{
    if (fController) {
        uint32_t status = 0;
        fController->postMessageGated(this, kMsgWclScanDone, &status, sizeof(status), true);
    }
    return kIOReturnSuccess;
}

IOReturn XnuWifiInterface::setWCL_JOIN_ABORT(void *)
{
    if (fController) {
        IOLockLock(fController->fStateLock);
        fController->fJoinPending = false;
        IOLockUnlock(fController->fStateLock);
        fController->postMessageGated(this, kMsgWclJoinAbortComplete, nullptr, 0, true);
    }
    return kIOReturnSuccess;
}

IOReturn XnuWifiInterface::setWCL_ASSOCIATE(void *rawData)
{
    if (!rawData || !fController)
        return kIOReturnBadArgument;

    // Parse verified apple80211AssocCandidates offsets (AppleBCMWLANCore::setWCL_ASSOCIATE
    // and AppleBCMWLANJoinAdapter::performJoin):
    //   +0x10 uint32_t authLower
    //   +0x14 uint32_t authUpper
    //   +0x1c uint32_t ssidLen, +0x20 uint8_t ssid[32]
    //   +0x40 apple80211_key (key_len at +0x44, key_cipher_type at +0x48, key[64] at +0x50)
    //         key_cipher_type 6/7/8 = 32-byte raw PMK; 10 (0xa) = plaintext WPA3-SAE passphrase
    //   +0x1ec uint32_t altKeyLen, +0x1f0 uint8_t altKey[32]
    //   +0x214 uint32_t numCandidates, cand[0] bssid at +0x21c, chanspec at +0x228
    const uint8_t *p = static_cast<const uint8_t *>(rawData);
    uint32_t authUpper = 0, ssidLen = 0, keyLen = 0, keyCipherType = 0, altKeyLen = 0, numCands = 0;
    memcpy(&authUpper,     p + 0x14, 4);
    memcpy(&ssidLen,       p + 0x1c, 4);
    memcpy(&keyLen,        p + 0x44, 4);
    memcpy(&keyCipherType, p + 0x48, 4);
    memcpy(&altKeyLen,     p + 0x1ec, 4);
    memcpy(&numCands,      p + 0x214, 4);

    if (ssidLen > 32)
        ssidLen = 32;

    WireJoinReq req;
    bzero(&req, sizeof(req));
    req.ssid_len = (uint8_t)ssidLen;
    if (ssidLen > 0)
        memcpy(req.ssid, p + 0x20, ssidLen);
    if (authUpper > 1)
        req.sec_flags |= kSecSecured;

    if (keyLen > 0 && keyLen <= 64) {
        req.key_len = (uint8_t)keyLen;
        memcpy(req.key, p + 0x50, keyLen);
        req.sec_flags |= kSecSecured;
        // Cipher type 10 (0xa) is a plaintext passphrase (WPA3-SAE); 6/7/8 is a raw 32-byte PMK.
        if (keyCipherType != 10 && keyLen == 32)
            req.sec_flags |= kSecHasPmk;
    } else if (altKeyLen > 0 && altKeyLen <= 32) {
        req.key_len = (uint8_t)altKeyLen;
        memcpy(req.key, p + 0x1f0, altKeyLen);
        req.sec_flags |= kSecSecured;
        if (altKeyLen == 32)
            req.sec_flags |= kSecHasPmk;
    } else {
        IOLockLock(fController->fStateLock);
        if (fController->fCachedPmkLen == 32 && (req.sec_flags & kSecSecured)) {
            req.key_len = 32;
            memcpy(req.key, fController->fCachedPmk, 32);
            req.sec_flags |= kSecHasPmk;
        }
        IOLockUnlock(fController->fStateLock);
    }

    if (numCands > 0) {
        memcpy(req.bssid, p + 0x21c, 6);
        uint16_t chspec = 0;
        memcpy(&chspec, p + 0x228, 2);
        req.channel = chspec & 0xffU;
    }

    IOLockLock(fController->fStateLock);
    fController->fJoinPending = true;
    IOLockUnlock(fController->fStateLock);

    IOLog("XnuWifi: associate ssid='%.*s' ch=%u auth=0x%x sec=0x%02x cipher=%u key_len=%u\n",
          (int)req.ssid_len, (const char *)req.ssid, req.channel, authUpper,
          req.sec_flags, keyCipherType, req.key_len);

    if (!fController->sendWireMsg(kWireJoinReq, &req, sizeof(req))) {
        fController->postJoinFailEvents(req.bssid);
        return kIOReturnNotReady;
    }
    return kIOReturnSuccess;
}

IOReturn XnuWifiInterface::setWCL_LEAVE_NETWORK(void *)
{
    if (!fController)
        return kIOReturnSuccess;
    uint8_t bssid[6];
    IOLockLock(fController->fStateLock);
    memcpy(bssid, fController->fCurBssid, 6);
    fController->fAssociated = false;
    fController->fJoinPending = false;
    fController->fCurSsidLen = 0;
    fController->fCurBeaconLen = 0;
    IOLockUnlock(fController->fStateLock);

    IOLog("XnuWifi: leave network\n");
    fController->sendWireMsg(kWireLeaveReq, nullptr, 0);
    fController->postLinkDownEvent(this, bssid, 3);
    return kIOReturnSuccess;
}

IOReturn XnuWifiInterface::setWCL_LINK_UP_DONE(void *)
{
    IOLog("XnuWifi: link up done\n");
    return kIOReturnSuccess;
}

// Module start/stop for the collection's kext entry; the driver starts through IOKit matching.
extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
