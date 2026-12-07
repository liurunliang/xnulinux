// SPDX-License-Identifier: GPL-2.0-or-later
// xm2v-server: the renderer's end of proto.h. Takes libxnu_m2v's calls from connections and runs them on the real
// library, on this machine's Vulkan driver. Connections run on detached worker threads sharing one VkDevice (and its
// shader cache and memory pools), with per-connection handle tables and leak-free cleanup on disconnect.
//
// usage: xm2v-server [ADDRESS:]PORT|unix:PATH LOADER ICD_JSON [CACHE_DIR]
//
// It listens on 127.0.0.1 unless told an address or unix:PATH: whoever can connect draws on this machine's GPU and reads
// what the others' frames hold, and nothing on the way is encrypted. For local Linux hosts prefer unix:/run/xnu-m2v.sock
// (0600 permissions, no TCP loopback overhead).
//
// Each connection's calls execute in arrival order on its worker thread; the three that wait for the GPU
// (wait_until_completed, shared_event_wait_until, dmabuf_present) run on short-lived helper threads so what they
// wait for can arrive.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "xnu_m2v.h"
#include "proto.h"
#include "dmabuf_proto.h"
#include "shm_proto.h"

extern Xm2vDmaBuf *xm2v_host_dmabuf_new(Xm2vDevice *dev, uint32_t width, uint32_t height,
                                        uint32_t bytes_per_row, Xm2vDmaBufInfo *out_info);
extern bool xm2v_host_dmabuf_blit_texture(Xm2vDmaBuf *db, const Xm2vTexture *tex,
                                          uint32_t width, uint32_t height);
extern void xm2v_host_dmabuf_release(Xm2vDmaBuf *db);

/* ---- Shared process-wide state ---- */
static const char *loader, *icd, *cache = "/tmp/m2v-cache";
static bool stats;
static pthread_mutex_t g_dev_mu = PTHREAD_MUTEX_INITIALIZER;
static Xm2vDevice *g_dev = 0;
static uint32_t g_dmabuf_next_gen = 1;
static uint64_t g_next_conn_id = 1;

static unsigned long st_msgs, st_bytes, st_answers, st_op[OP_COUNT], st_fail, st_changed, st_whole;
static const uint8_t sv_zero[4096];

/* ---- Per-connection state ---- */
#define SV_DMABUF_SLOTS 16
#define SV_DMABUF_PAIR  2
struct sv_dmabuf_slot {
    uint32_t surface_id;
    uint32_t generation[SV_DMABUF_PAIR];
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t drm_format;
    uint32_t last_idx;
    uint64_t last_used;
    Xm2vDmaBuf *db[SV_DMABUF_PAIR];
};

struct sbuf { Xm2vBuffer *buf; uint8_t *mem; uint64_t len, opts, *hash, shm_handle; int refs; bool released, shared; };	// what the client has of a buffer
struct sarg { uint64_t buf_id, base; };	// an argument encoder's argument buffer

struct sv_iosurf_entry {
    struct sv_iosurf_entry *next;
    uint32_t sid;
    uint32_t plane;
    uint64_t width;
    uint64_t height;
    uint64_t depth;
    uint64_t canonical_fmt;
    uint64_t mipmap_level_count;
    uint64_t sample_count;
    uint64_t array_length;
    uint64_t est_bytes;
    uint64_t detach_seq;
    Xm2vTexture *master_tex;
    uint32_t refs;
    uint32_t ws_refs;
    uint32_t gpu_seed;
    bool gpu_written;
};

#define SV_IOSURF_CACHE_MAX_BYTES   (128ULL << 20)
#define SV_IOSURF_CACHE_MAX_ENTRIES 128U
static pthread_mutex_t g_iosurf_mu = PTHREAD_MUTEX_INITIALIZER;
static struct sv_iosurf_entry *g_iosurf_buckets[256];
static uint64_t g_iosurf_cache_bytes = 0;
static uint32_t g_iosurf_cache_count = 0;
static uint64_t g_iosurf_clock = 0;

static uint64_t sv_iosurf_est_bytes(uint64_t w, uint64_t h, uint64_t d,
                                    uint64_t arr, uint64_t samp, uint64_t cfmt) {
    uint64_t bpp = 4ULL;
    switch (cfmt) {
    case 1: case 10: case 11: case 12: case 13: case 14: case 253:
        bpp = 1ULL; break;
    case 20: case 22: case 23: case 24: case 25: case 30: case 31: case 32:
    case 33: case 34: case 40: case 41: case 42: case 43: case 250:
        bpp = 2ULL; break;
    case 120: case 121: case 122:
        bpp = 12ULL; break;
    case 103: case 104: case 105: case 110: case 112: case 113: case 114:
    case 115: case 552: case 553:
        bpp = 8ULL; break;
    case 123: case 124: case 125:
        bpp = 16ULL; break;
    default:
        bpp = 4ULL; break;
    }
    uint64_t px = (w ? w : 1ULL) * (h ? h : 1ULL);
    if (d > 1) px *= d;
    if (arr > 1) px *= arr;
    if (samp > 1) px *= samp;
    uint64_t bytes = px * bpp;
    return bytes < 4096ULL ? 4096ULL : bytes;
}

static inline uint32_t sv_iosurf_bucket(uint32_t sid, uint32_t plane) {
    return ((uint32_t)(sid * 2654435761u) ^ plane) & 255u;
}
static inline uint64_t sv_iosurf_canon_fmt(uint64_t fmt) {
    if (fmt == 81ULL) return 80ULL;   // BGRA8Unorm_sRGB -> BGRA8Unorm
    if (fmt == 71ULL) return 70ULL;   // RGBA8Unorm_sRGB -> RGBA8Unorm
    return fmt;
}
static struct sv_iosurf_entry *sv_iosurf_find_locked(uint32_t sid, uint32_t plane) {
    for (struct sv_iosurf_entry *e = g_iosurf_buckets[sv_iosurf_bucket(sid, plane)]; e; e = e->next) {
        if (e->sid == sid && e->plane == plane) return e;
    }
    return 0;
}

static void sv_iosurf_unlink_locked(struct sv_iosurf_entry *e) {
    uint32_t b = sv_iosurf_bucket(e->sid, e->plane);
    struct sv_iosurf_entry **pp = &g_iosurf_buckets[b];
    while (*pp) {
        if (*pp == e) { *pp = e->next; break; }
        pp = &(*pp)->next;
    }
}

static void sv_iosurf_cache_uncount_locked(struct sv_iosurf_entry *e) {
    if (g_iosurf_cache_count > 0) g_iosurf_cache_count--;
    if (g_iosurf_cache_bytes >= e->est_bytes) g_iosurf_cache_bytes -= e->est_bytes;
    else g_iosurf_cache_bytes = 0;
    e->detach_seq = 0;
}

static void sv_iosurf_trim_cache_locked(struct sv_iosurf_entry **free_head) {
    while (g_iosurf_cache_count > SV_IOSURF_CACHE_MAX_ENTRIES ||
           g_iosurf_cache_bytes > SV_IOSURF_CACHE_MAX_BYTES) {
        struct sv_iosurf_entry *best = 0;
        for (uint32_t b = 0; b < 256; b++) {
            for (struct sv_iosurf_entry *e = g_iosurf_buckets[b]; e; e = e->next) {
                if (e->refs == 0 && (!best || e->detach_seq < best->detach_seq)) {
                    best = e;
                }
            }
        }
        if (!best) break;
        sv_iosurf_unlink_locked(best);
        sv_iosurf_cache_uncount_locked(best);
        best->next = *free_head;
        *free_head = best;
    }
}

static void sv_iosurf_free_list(struct sv_iosurf_entry *head) {
    while (head) {
        struct sv_iosurf_entry *next = head->next;
        if (head->master_tex) xm2v_texture_release(head->master_tex);
        free(head);
        head = next;
    }
}

struct sv_conn {
    struct sv_conn *next;
    uint64_t id;
    int fd;
    int refs;
    bool dead;

    uint8_t *rbuf;
    size_t rpos, rlen;

    void **obj;
    uint8_t *obj_kind;
    struct sbuf **sbufs;
    struct sarg *sargs;
    struct sv_iosurf_entry **iosurf_refs;
    uint8_t *iosurf_ws;
    size_t nobj;

    uint8_t *end;
    bool bad;

    pthread_mutex_t wr_mu;	// answers & dead flag
    pthread_mutex_t buf_mu;	// buffers' contents and fingerprints
    pthread_mutex_t wait_mu;	// active_waits drain on disconnect
    pthread_cond_t wait_cv;
    int active_waits;

    pthread_mutex_t dmabuf_mu;	// serializes DMA-BUF slot/socket access across threads
    int dmabuf_sock;
    uint64_t dmabuf_retry_after_ns;
    uint64_t dmabuf_clock;
    struct sv_dmabuf_slot dmabuf_slots[SV_DMABUF_SLOTS];

    uint8_t *gbc_px, *gbc_out;
    uint64_t gbc_cap;
};

static pthread_mutex_t g_conns_mu = PTHREAD_MUTEX_INITIALIZER;
static struct sv_conn *g_conns = 0;

static __thread struct sv_conn *C = 0;
#define sv_end (C->end)
#define sv_bad (C->bad)

static void conn_ref(struct sv_conn *conn) {
    __atomic_add_fetch(&conn->refs, 1, __ATOMIC_RELAXED);
}

static void conn_unref(struct sv_conn *conn) {
    if (__atomic_sub_fetch(&conn->refs, 1, __ATOMIC_ACQ_REL) != 0) return;
    if (conn->fd >= 0) close(conn->fd);
    pthread_mutex_destroy(&conn->wr_mu);
    pthread_mutex_destroy(&conn->buf_mu);
    pthread_mutex_destroy(&conn->wait_mu);
    pthread_mutex_destroy(&conn->dmabuf_mu);
    pthread_cond_destroy(&conn->wait_cv);
    free(conn);
}

static void conn_register(struct sv_conn *conn) {
    pthread_mutex_lock(&g_conns_mu);
    conn->next = g_conns;
    g_conns = conn;
    pthread_mutex_unlock(&g_conns_mu);
}

static void conn_unregister(struct sv_conn *conn) {
    pthread_mutex_lock(&g_conns_mu);
    struct sv_conn **p = &g_conns;
    while (*p) {
        if (*p == conn) { *p = conn->next; break; }
        p = &(*p)->next;
    }
    conn->next = 0;
    pthread_mutex_unlock(&g_conns_mu);
}

static struct sv_conn *conn_find_and_ref(uint64_t id) {
    struct sv_conn *found = 0;
    pthread_mutex_lock(&g_conns_mu);
    for (struct sv_conn *p = g_conns; p; p = p->next) {
        if (p->id == id) { conn_ref(p); found = p; break; }
    }
    pthread_mutex_unlock(&g_conns_mu);
    return found;
}

static void conn_mark_dead(struct sv_conn *conn) {
    pthread_mutex_lock(&conn->wr_mu);
    if (!conn->dead) {
        conn->dead = true;
        if (conn->fd >= 0) shutdown(conn->fd, SHUT_RDWR);
    }
    pthread_mutex_unlock(&conn->wr_mu);
}

/* ---- Zero-copy DisplayPipe DMA-BUF export cache (per-connection, ping-pong) ---- */
static uint64_t dmabuf_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static bool dmabuf_slot_used(const struct sv_dmabuf_slot *sl) {
    return sl->db[0] != 0 || sl->db[1] != 0;
}

static uint32_t mtl_fmt_to_drm(uint64_t fmt) {
    switch (fmt) {
    case 80: case 81: return XM2V_DRM_FORMAT_XRGB8888;    /* BGRA8Unorm[_sRGB] */
    case 70: case 71: return XM2V_DRM_FORMAT_XBGR8888;    /* RGBA8Unorm[_sRGB] */
    case 90:          return XM2V_DRM_FORMAT_XRGB2101010; /* BGR10A2Unorm */
    default:          return 0;
    }
}

static void dmabuf_drop_all_local(void) {
    for (int i = 0; i < SV_DMABUF_SLOTS; i++) {
        for (int j = 0; j < SV_DMABUF_PAIR; j++) {
            if (C->dmabuf_slots[i].db[j]) xm2v_host_dmabuf_release(C->dmabuf_slots[i].db[j]);
        }
        memset(&C->dmabuf_slots[i], 0, sizeof C->dmabuf_slots[i]);
    }
}

static int dmabuf_ensure_sock(void) {
    if (C->dmabuf_sock >= 0) return C->dmabuf_sock;
    const char *path = getenv("XNUD_DMABUF_SOCK");
    if (!path || !path[0]) return -1;
    uint64_t now = dmabuf_now_ns();
    if (C->dmabuf_retry_after_ns && now < C->dmabuf_retry_after_ns) return -1;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof sa.sun_path) return -1;
    strncpy(sa.sun_path, path, sizeof sa.sun_path - 1);
    int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    if (connect(s, (struct sockaddr *)&sa, sizeof sa) < 0) {
        close(s);
        C->dmabuf_retry_after_ns = now + 500000000ULL; /* 500 ms backoff */
        return -1;
    }
    C->dmabuf_retry_after_ns = 0;
    C->dmabuf_sock = s;
    return C->dmabuf_sock;
}

/* Returns 0 on success, negative errno from peer, or -EPIPE on socket disconnect. */
static int dmabuf_rpc(const struct xm2v_dmabuf_msg *msg, int send_fd, struct xm2v_dmabuf_reply *out_rep) {
    int s = dmabuf_ensure_sock();
    if (s < 0) return -ENOTCONN;
    struct iovec iov = { .iov_base = (void *)msg, .iov_len = sizeof *msg };
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    union {
        char buf[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } cbuf;
    if (send_fd >= 0) {
        memset(&cbuf, 0, sizeof cbuf);
        mh.msg_control = cbuf.buf;
        mh.msg_controllen = sizeof cbuf.buf;
        struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &send_fd, sizeof(int));
    }
    ssize_t w;
    do { w = sendmsg(s, &mh, MSG_NOSIGNAL); } while (w < 0 && errno == EINTR);
    if (w != (ssize_t)sizeof *msg) {
        close(C->dmabuf_sock); C->dmabuf_sock = -1;
        C->dmabuf_retry_after_ns = 0; /* allow immediate reconnect after VT resume */
        return -EPIPE;
    }
    struct xm2v_dmabuf_reply rep;
    memset(&rep, 0, sizeof rep);
    ssize_t r;
    do { r = recv(s, &rep, sizeof rep, 0); } while (r < 0 && errno == EINTR);
    if (r != (ssize_t)sizeof rep || rep.magic != XM2V_DMABUF_MAGIC) {
        close(C->dmabuf_sock); C->dmabuf_sock = -1;
        C->dmabuf_retry_after_ns = 0;
        return -EPIPE;
    }
    if (out_rep) *out_rep = rep;
    return rep.status;
}

static void dmabuf_drop_slot(struct sv_dmabuf_slot *sl) {
    if (!dmabuf_slot_used(sl)) return;
    if (C->dmabuf_sock >= 0 && sl->surface_id) {
        struct xm2v_dmabuf_msg msg;
        memset(&msg, 0, sizeof msg);
        msg.magic = XM2V_DMABUF_MAGIC;
        msg.version = XM2V_DMABUF_VERSION;
        msg.op = XM2V_DMABUF_OP_UNREGISTER;
        msg.surface_id = sl->surface_id;
        msg.generation = 0; /* unregister all ping-pong buffers for this surface */
        (void)dmabuf_rpc(&msg, -1, 0);
    }
    for (int j = 0; j < SV_DMABUF_PAIR; j++) {
        if (sl->db[j]) xm2v_host_dmabuf_release(sl->db[j]);
    }
    memset(sl, 0, sizeof *sl);
}

static uint32_t dmabuf_alloc_gen(void) {
    uint32_t gen = __atomic_fetch_add(&g_dmabuf_next_gen, 1U, __ATOMIC_RELAXED);
    if (!gen) gen = __atomic_fetch_add(&g_dmabuf_next_gen, 1U, __ATOMIC_RELAXED);
    return gen;
}

static bool dmabuf_alloc_member(Xm2vDevice *dev, struct sv_dmabuf_slot *slot, int idx,
                                uint32_t sid, uint32_t w, uint32_t h, uint32_t drm_fmt,
                                bool pingpong) {
    Xm2vDmaBufInfo info;
    memset(&info, 0, sizeof info);
    info.fd = -1;
    Xm2vDmaBuf *db = xm2v_host_dmabuf_new(dev, w, h, w * 4U, &info);
    if (!db || info.fd < 0) {
        if (info.fd >= 0) close(info.fd);
        if (db) xm2v_host_dmabuf_release(db);
        return false;
    }
    uint32_t gen = dmabuf_alloc_gen();
    struct xm2v_dmabuf_msg msg;
    memset(&msg, 0, sizeof msg);
    msg.magic = XM2V_DMABUF_MAGIC;
    msg.version = XM2V_DMABUF_VERSION;
    msg.op = XM2V_DMABUF_OP_REGISTER;
    msg.surface_id = sid;
    msg.generation = gen;
    msg.width = info.width;
    msg.height = info.height;
    msg.stride = info.stride;
    msg.drm_format = drm_fmt;
    msg.flags = (info.dedicated ? XM2V_DMABUF_FLAG_DEDICATED : 0U) |
                (pingpong ? XM2V_DMABUF_FLAG_PINGPONG : 0U);
    msg.offset = info.offset;
    msg.alloc_size = info.alloc_size;
    msg.modifier = info.modifier;
    int rc = dmabuf_rpc(&msg, info.fd, 0);
    close(info.fd);
    if (rc != 0) {
        xm2v_host_dmabuf_release(db);
        if (rc == -EPIPE) dmabuf_drop_all_local();
        return false;
    }
    slot->surface_id = sid;
    slot->width = info.width;
    slot->height = info.height;
    slot->stride = info.stride;
    slot->drm_format = drm_fmt;
    slot->generation[idx] = gen;
    slot->db[idx] = db;
    return true;
}

static void sv_fail(uint32_t op);
static bool dmabuf_present_surface(Xm2vDevice *dev, const Xm2vTexture *tex,
                                   uint32_t sid, uint32_t w, uint32_t h, uint64_t fmt) {
    uint32_t drm_fmt = mtl_fmt_to_drm(fmt);
    if (!dev || !tex || !sid || !w || !h || !drm_fmt) return false;
    if (dmabuf_ensure_sock() < 0) return false;

    /* Query DRM busy generations first; also detects VT suspend/resume disconnect cleanly. */
    struct xm2v_dmabuf_msg qmsg;
    memset(&qmsg, 0, sizeof qmsg);
    qmsg.magic = XM2V_DMABUF_MAGIC;
    qmsg.version = XM2V_DMABUF_VERSION;
    qmsg.op = XM2V_DMABUF_OP_ACQUIRE;
    qmsg.surface_id = sid;
    struct xm2v_dmabuf_reply qrep;
    memset(&qrep, 0, sizeof qrep);
    int qrc = dmabuf_rpc(&qmsg, -1, &qrep);
    if (qrc == -EPIPE) {
        /* xnud released all DMA-BUFs (e.g. VT switch) and closed the socket: reset & reconnect once. */
        dmabuf_drop_all_local();
        if (dmabuf_ensure_sock() < 0) return false;
        qrc = dmabuf_rpc(&qmsg, -1, &qrep);
    }
    if (qrc != 0) return false;

    struct sv_dmabuf_slot *slot = 0, *free_sl = 0, *lru_sl = &C->dmabuf_slots[0];
    for (int i = 0; i < SV_DMABUF_SLOTS; i++) {
        if (dmabuf_slot_used(&C->dmabuf_slots[i]) && C->dmabuf_slots[i].surface_id == sid) {
            slot = &C->dmabuf_slots[i];
            break;
        }
        if (!dmabuf_slot_used(&C->dmabuf_slots[i]) && !free_sl) free_sl = &C->dmabuf_slots[i];
        if (C->dmabuf_slots[i].last_used < lru_sl->last_used) lru_sl = &C->dmabuf_slots[i];
    }
    if (slot && (slot->width != w || slot->height != h || slot->drm_format != drm_fmt)) {
        dmabuf_drop_slot(slot);
        free_sl = slot;
        slot = 0;
    }
    if (!slot) {
        slot = free_sl ? free_sl : lru_sl;
        if (dmabuf_slot_used(slot)) dmabuf_drop_slot(slot);
        if (!dmabuf_alloc_member(dev, slot, 0, sid, w, h, drm_fmt, false)) return false;
    }

    /* Choose an idle ping-pong buffer (neither actively scanning nor pending flip). */
    int idx = -1;
    int pref = (int)(slot->last_idx % SV_DMABUF_PAIR);
    for (int k = 0; k < SV_DMABUF_PAIR; k++) {
        int i = (pref + k) % SV_DMABUF_PAIR;
        if (slot->db[i] &&
            slot->generation[i] != qrep.active_gen &&
            slot->generation[i] != qrep.pending_gen) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        /* Current buffer is busy on DRM scanout/flip: lazily allocate its ping-pong sibling. */
        for (int i = 0; i < SV_DMABUF_PAIR; i++) {
            if (!slot->db[i]) {
                if (!dmabuf_alloc_member(dev, slot, i, sid, w, h, drm_fmt, true)) return false;
                idx = i;
                break;
            }
        }
    }
    if (idx < 0) {
        /* Both buffers busy (e.g. multi-output scanning two different gens): prefer non-active one. */
        idx = (slot->generation[0] != qrep.active_gen) ? 0 : 1;
    }

    slot->last_idx = (uint32_t)idx;
    slot->last_used = ++C->dmabuf_clock;
    if (!xm2v_host_dmabuf_blit_texture(slot->db[idx], tex, w, h)) {
        sv_fail(OP_xm2v_dmabuf_present);
        return false;
    }

    /* Publish completed generation to xnud so the next flip uses this exact BO. */
    struct xm2v_dmabuf_msg pmsg;
    memset(&pmsg, 0, sizeof pmsg);
    pmsg.magic = XM2V_DMABUF_MAGIC;
    pmsg.version = XM2V_DMABUF_VERSION;
    pmsg.op = XM2V_DMABUF_OP_PRESENT;
    pmsg.surface_id = sid;
    pmsg.generation = slot->generation[idx];
    int prc = dmabuf_rpc(&pmsg, -1, 0);
    if (prc == -EPIPE) {
        dmabuf_drop_all_local();
        return false;
    }
    return prc == 0;
}

/* ---- Zero-copy shared memfd buffers ($XNUD_SHM_SOCK -> xnud -> XnuDrm) ---- */
static pthread_mutex_t g_shm_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_shm_sock = -1;
static bool g_shm_disabled = false;
static uint64_t g_shm_retry_after_ns = 0;
static uint64_t g_shm_seq = 1;

static uint64_t shm_alloc_handle(void) {
    uint64_t seq = __atomic_fetch_add(&g_shm_seq, 1ULL, __ATOMIC_RELAXED);
    return (((uint64_t)(uint32_t)getpid() & 0xffffULL) << 48) | (seq & 0xffffffffffffULL);
}

static void shm_buf_dealloc(void *ptr, uint64_t length, void *ctx) {
    (void)ctx;
    uint64_t mem_len = (length + 4095ULL) & ~4095ULL;
    if (ptr && mem_len) munmap(ptr, (size_t)mem_len);
}

static int shm_ensure_sock_locked(void) {
    if (g_shm_disabled) return -ENOTCONN;
    if (g_shm_sock >= 0) return g_shm_sock;
    const char *path = getenv("XNUD_SHM_SOCK");
    if (!path || !path[0]) {
        g_shm_disabled = true;
        return -ENOTCONN;
    }
    uint64_t now = dmabuf_now_ns();
    if (g_shm_retry_after_ns && now < g_shm_retry_after_ns) return -EAGAIN;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof sa.sun_path) {
        g_shm_disabled = true;
        return -EINVAL;
    }
    strncpy(sa.sun_path, path, sizeof sa.sun_path - 1);
    int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (s < 0) return -errno;
    if (connect(s, (struct sockaddr *)&sa, sizeof sa) < 0) {
        int e = errno;
        close(s);
        g_shm_retry_after_ns = now + 500000000ULL;
        return (e == ECONNREFUSED || e == ENOENT) ? -ENOTCONN : -e;
    }
    g_shm_retry_after_ns = 0;
    g_shm_sock = s;
    return g_shm_sock;
}

static int shm_rpc_locked(const struct xm2v_shm_req *req, int send_fd, struct xm2v_shm_resp *out_resp) {
    int s = shm_ensure_sock_locked();
    if (s < 0) return s;
    struct iovec iov = { .iov_base = (void *)req, .iov_len = sizeof *req };
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    union {
        char buf[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } cbuf;
    if (send_fd >= 0) {
        memset(&cbuf, 0, sizeof cbuf);
        mh.msg_control = cbuf.buf;
        mh.msg_controllen = sizeof cbuf.buf;
        struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &send_fd, sizeof(int));
    }
    ssize_t w;
    do { w = sendmsg(s, &mh, MSG_NOSIGNAL); } while (w < 0 && errno == EINTR);
    if (w != (ssize_t)sizeof *req) {
        close(g_shm_sock); g_shm_sock = -1;
        g_shm_retry_after_ns = 0;
        return -EPIPE;
    }
    struct xm2v_shm_resp resp;
    memset(&resp, 0, sizeof resp);
    ssize_t r;
    do { r = recv(s, &resp, sizeof resp, 0); } while (r < 0 && errno == EINTR);
    if (r != (ssize_t)sizeof resp) {
        close(g_shm_sock); g_shm_sock = -1;
        g_shm_retry_after_ns = 0;
        return -EPIPE;
    }
    if (out_resp) *out_resp = resp;
    return resp.status;
}

static int shm_register_fd(uint64_t handle, uint64_t mem_len, int fd) {
    struct xm2v_shm_req req = {
        .magic = XM2V_SHM_MAGIC,
        .version = XM2V_SHM_VERSION,
        .op = XM2V_SHM_OP_REGISTER,
        .handle = handle,
        .size = mem_len,
    };
    pthread_mutex_lock(&g_shm_mu);
    int rc = shm_rpc_locked(&req, fd, 0);
    pthread_mutex_unlock(&g_shm_mu);
    return rc;
}

static void shm_unregister_handle(uint64_t handle) {
    if (!handle) return;
    struct xm2v_shm_req req = {
        .magic = XM2V_SHM_MAGIC,
        .version = XM2V_SHM_VERSION,
        .op = XM2V_SHM_OP_UNREGISTER,
        .handle = handle,
    };
    pthread_mutex_lock(&g_shm_mu);
    if (g_shm_sock >= 0 || !g_shm_disabled) (void)shm_rpc_locked(&req, -1, 0);
    pthread_mutex_unlock(&g_shm_mu);
}

/* ---- Wire framing & object table ---- */
#define SV_RBUF_SIZE (1U << 20)

static bool rd(void *p, size_t n) {
    while (n) {
        if (C->rpos < C->rlen) {
            size_t k = C->rlen - C->rpos < n ? C->rlen - C->rpos : n;
            memcpy(p, C->rbuf + C->rpos, k);
            C->rpos += k;
            p = (char *)p + k;
            n -= k;
            continue;
        }
        ssize_t r = n >= SV_RBUF_SIZE ? recv(C->fd, p, n, 0) : recv(C->fd, C->rbuf, SV_RBUF_SIZE, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { conn_mark_dead(C); return false; }
        __atomic_fetch_add(&st_bytes, (unsigned long)r, __ATOMIC_RELAXED);
        if (n >= SV_RBUF_SIZE) { p = (char *)p + r; n -= (size_t)r; }
        else { C->rpos = 0; C->rlen = (size_t)r; }
    }
    return true;
}

static void answer2_conn(struct sv_conn *conn, uint64_t req, const void *a, uint64_t an, const void *b, uint64_t bn) {
    struct xr_ans h = { req, an + bn };
    struct iovec iov[3];
    int niov = 0;
    iov[niov++] = (struct iovec){ &h, sizeof h };
    if (an) iov[niov++] = (struct iovec){ (void *)a, an };
    if (bn) iov[niov++] = (struct iovec){ (void *)b, bn };
    pthread_mutex_lock(&conn->wr_mu);
    if (conn->dead) { pthread_mutex_unlock(&conn->wr_mu); return; }
    int idx = 0;
    while (idx < niov) {
        struct msghdr mh = { .msg_iov = &iov[idx], .msg_iovlen = (size_t)(niov - idx) };
        ssize_t r = sendmsg(conn->fd, &mh, MSG_NOSIGNAL);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) {
            conn->dead = true;
            if (conn->fd >= 0) shutdown(conn->fd, SHUT_RDWR);
            pthread_mutex_unlock(&conn->wr_mu);
            return;
        }
        size_t sent = (size_t)r;
        while (idx < niov && sent >= iov[idx].iov_len) { sent -= iov[idx].iov_len; idx++; }
        if (idx < niov && sent) { iov[idx].iov_base = (char *)iov[idx].iov_base + sent; iov[idx].iov_len -= sent; }
    }
    __atomic_fetch_add(&st_answers, 1UL, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&conn->wr_mu);
}

static void sv_answer_conn(struct sv_conn *conn, uint64_t req, const void *p, uint64_t n) { answer2_conn(conn, req, p, n, 0, 0); }
static void sv_answer_u64_conn(struct sv_conn *conn, uint64_t req, uint64_t v) { sv_answer_conn(conn, req, &v, 8); }
static void answer2(uint64_t req, const void *a, uint64_t an, const void *b, uint64_t bn) { answer2_conn(C, req, a, an, b, bn); }
static void sv_answer(uint64_t req, const void *p, uint64_t n) { sv_answer_conn(C, req, p, n); }
static void sv_answer_u64(uint64_t req, uint64_t v) { sv_answer_u64_conn(C, req, v); }

// What a message holds is read through these: nothing past its end (sv_end). A message that is too short for what it
// says sets sv_bad, reads as zeroes, and its call is not made.
static uint64_t sv_left(uint8_t *m) { return (uint64_t)(sv_end - m); }
static void *sv_blob(uint8_t **m, uint64_t n) {
    uint64_t padded = (n + 7) & ~7ull;
    if (n > sv_left(*m)) { sv_bad = true; return n <= sizeof sv_zero ? (void *)sv_zero : 0; }
    void *p = *m; *m += padded <= sv_left(*m) ? padded : n; return p;
}
static uint64_t sv_u64(uint8_t **m) { uint64_t v = 0; if (sv_left(*m) < 8) { sv_bad = true; return 0; } memcpy(&v, *m, 8); *m += 8; return v; }
static double sv_f64(uint8_t **m) { double v = 0; if (sv_left(*m) < 8) { sv_bad = true; return 0; } memcpy(&v, *m, 8); *m += 8; return v; }
static const char *sv_str(uint8_t **m) {
    uint64_t n = sv_u64(m);
    if (n == ~0ull || sv_bad) return 0;
    if (!n || n > sv_left(*m) || (*m)[n - 1]) { sv_bad = true; return ""; }
    return sv_blob(m, n);
}
// A count of things of `each` bytes that the rest of the message can hold.
static uint64_t sv_count(uint8_t **m, uint64_t each) { uint64_t n = sv_u64(m); if (n > sv_left(*m) / each) { sv_bad = true; return 0; } return n; }
static void *sv_obj(uint64_t id) { return id < C->nobj ? C->obj[id] : 0; }
enum { SV_MAX_ID = 1 << 24 };	// the client reuses the ids of what it releases: more live objects than this is not a client
static void sv_set_kind(uint64_t id, void *p, uint8_t kind) {
    if (id >= SV_MAX_ID) { if (p) fprintf(stderr, "[c%llu] object id %llu\n", (unsigned long long)C->id, (unsigned long long)id); return; }
    if (id >= C->nobj) {
        size_t n = C->nobj ? C->nobj : 4096; while (n <= id) n *= 2;
        void **n_obj = realloc(C->obj, n * sizeof *n_obj);
        uint8_t *n_kind = realloc(C->obj_kind, n * sizeof *n_kind);
        struct sbuf **n_sbufs = realloc(C->sbufs, n * sizeof *n_sbufs);
        struct sarg *n_sargs = realloc(C->sargs, n * sizeof *n_sargs);
        struct sv_iosurf_entry **n_iref = realloc(C->iosurf_refs, n * sizeof *n_iref);
        uint8_t *n_iws = realloc(C->iosurf_ws, n * sizeof *n_iws);
        if (!n_obj || !n_kind || !n_sbufs || !n_sargs || !n_iref || !n_iws) {
            if (n_obj) C->obj = n_obj;
            if (n_kind) C->obj_kind = n_kind;
            if (n_sbufs) C->sbufs = n_sbufs;
            if (n_sargs) C->sargs = n_sargs;
            if (n_iref) C->iosurf_refs = n_iref;
            if (n_iws) C->iosurf_ws = n_iws;
            return;
        }
        C->obj = n_obj; C->obj_kind = n_kind; C->sbufs = n_sbufs; C->sargs = n_sargs;
        C->iosurf_refs = n_iref; C->iosurf_ws = n_iws;
        memset(C->obj + C->nobj, 0, (n - C->nobj) * sizeof *C->obj);
        memset(C->obj_kind + C->nobj, 0, (n - C->nobj) * sizeof *C->obj_kind);
        memset(C->sbufs + C->nobj, 0, (n - C->nobj) * sizeof *C->sbufs);
        memset(C->sargs + C->nobj, 0, (n - C->nobj) * sizeof *C->sargs);
        memset(C->iosurf_refs + C->nobj, 0, (n - C->nobj) * sizeof *C->iosurf_refs);
        memset(C->iosurf_ws + C->nobj, 0, (n - C->nobj) * sizeof *C->iosurf_ws);
        C->nobj = n;
    }
    C->obj[id] = p;
    C->obj_kind[id] = p ? kind : K_NONE;
}
static void sv_set(uint64_t id, void *p) { sv_set_kind(id, p, K_NONE); }
static void sv_iosurf_detach(struct sv_conn *conn, size_t id) {
    if (!conn || id >= conn->nobj || !conn->iosurf_refs) return;
    struct sv_iosurf_entry *e = conn->iosurf_refs[id];
    if (!e) return;
    bool was_ws = conn->iosurf_ws && conn->iosurf_ws[id] != 0;
    conn->iosurf_refs[id] = 0;
    if (conn->iosurf_ws) conn->iosurf_ws[id] = 0;
    struct sv_iosurf_entry *to_free = 0;
    pthread_mutex_lock(&g_iosurf_mu);
    if (was_ws && e->ws_refs > 0) e->ws_refs--;
    if (e->refs > 0) e->refs--;
    if (e->refs == 0) {
        if (e->master_tex && e->est_bytes <= (SV_IOSURF_CACHE_MAX_BYTES / 2)) {
            e->detach_seq = ++g_iosurf_clock;
            g_iosurf_cache_count++;
            g_iosurf_cache_bytes += e->est_bytes;
            sv_iosurf_trim_cache_locked(&to_free);
        } else {
            sv_iosurf_unlink_locked(e);
            e->next = to_free;
            to_free = e;
        }
    }
    pthread_mutex_unlock(&g_iosurf_mu);
    sv_iosurf_free_list(to_free);
}
static void sv_fail(uint32_t op) { if (__atomic_fetch_add(&st_fail, 1UL, __ATOMIC_RELAXED) < 200) fprintf(stderr, "[c%llu] %s failed: %s\n", (unsigned long long)C->id, op_names[op], xm2v_last_error()); }
static void sv_short(uint32_t op) { if (__atomic_fetch_add(&st_fail, 1UL, __ATOMIC_RELAXED) < 200) fprintf(stderr, "[c%llu] %s: the message is shorter than what it says\n", (unsigned long long)C->id, op_names[op]); }
static void sv_null(uint32_t op, int arg) { if (__atomic_fetch_add(&st_fail, 1UL, __ATOMIC_RELAXED) < 200) fprintf(stderr, "[c%llu] %s: argument %d is not an object\n", (unsigned long long)C->id, op_names[op], arg); }

static uint64_t pages(uint64_t len) { return (len + XR_PAGE - 1) / XR_PAGE; }
static uint64_t page_len(const struct sbuf *b, uint64_t p) { uint64_t o = p * XR_PAGE; return b->len - o < XR_PAGE ? b->len - o : XR_PAGE; }
static void sbuf_unref(struct sbuf *b) {	// with conn->buf_mu
    if (--b->refs > 0) return;
    if (b->released) {
        uint64_t sh = (b->shared && b->shm_handle) ? b->shm_handle : 0;
        xm2v_buffer_release(b->buf);
        free(b->hash);
        free(b);
        if (sh) shm_unregister_handle(sh);
    }
}
// Appends the pages of a buffer that are not what the client has: (id, offset, length, bytes).
static void changed_pages(uint64_t id, struct sbuf *b, uint8_t **out, size_t *n, size_t *cap) {
    if (!b->mem || b->shared) return;
    for (uint64_t i = 0, np = pages(b->len); i < np; i++) {
        uint64_t l = page_len(b, i), hsh = xr_hash(b->mem + i * XR_PAGE, l);
        if (hsh == b->hash[i]) continue;
        b->hash[i] = hsh;
        size_t need = 24 + ((l + 7) & ~7ull);
        if (*n + need > *cap) { *cap = (*cap + need) * 2; *out = realloc(*out, *cap); }
        uint64_t rec[3] = { id, i * XR_PAGE, l };
        memcpy(*out + *n, rec, 24); memcpy(*out + *n + 24, b->mem + i * XR_PAGE, l); memset(*out + *n + 24 + l, 0, -l & 7);
        *n += need;
    }
}
// The answer to a wait or a status: status, the error's text, the changed buffers.
// A status of one that is not done brings no buffers: the answer that says it is done will.
static void answer_status(struct sv_conn *conn, uint64_t req, Xm2vCommandBuffer *cb, uint64_t *ids, struct sbuf **bufs, uint64_t nb, bool waited) {
    uint64_t head[2 + 32] = { xm2v_command_buffer_status(cb), 0 };
    if (head[0] == 5) { char *e = (char *)(head + 2); size_t l = xm2v_command_buffer_error(cb, e, 250); head[1] = l < 249 ? l : 249; }
    uint8_t *out = 0; size_t n = 0, cap = 0;
    pthread_mutex_lock(&conn->buf_mu);
    for (uint64_t i = 0; i < nb; i++) { if (!bufs[i]->released && (waited || head[0] >= 4)) changed_pages(ids[i], bufs[i], &out, &n, &cap); sbuf_unref(bufs[i]); }
    pthread_mutex_unlock(&conn->buf_mu);
    answer2_conn(conn, req, head, 16 + ((head[1] + 7) & ~7ull), out, n);
    free(out);
}
struct wait_job {
    struct wait_job *next;
    struct sv_conn *conn;
    uint64_t req, timeout, nb, *ids;
    struct sbuf **bufs;
    Xm2vCommandBuffer *cb;
    const Xm2vSharedEvent *ev;
    uint64_t value;
    bool is_dmabuf;
    Xm2vDevice *dev;
    const Xm2vTexture *tex;
    uint32_t sid, w, h;
    uint64_t fmt;
};

#define SV_WAIT_MAX_IDLE 8U
static pthread_mutex_t g_wait_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_wait_pool_cv = PTHREAD_COND_INITIALIZER;
static struct wait_job *g_wait_head = 0, *g_wait_tail = 0;
static uint32_t g_wait_idle = 0, g_wait_queued = 0;

static void run_wait_job(struct wait_job *j) {
    struct sv_conn *conn = j->conn;
    if (j->is_dmabuf) {
        struct sv_conn *prev_c = C;
        C = conn;
        pthread_mutex_lock(&conn->dmabuf_mu);
        bool ok = dmabuf_present_surface(j->dev, j->tex, j->sid, j->w, j->h, j->fmt);
        pthread_mutex_unlock(&conn->dmabuf_mu);
        C = prev_c;
        sv_answer_u64_conn(conn, j->req, ok ? 1ULL : 0ULL);
    } else if (j->cb) {
        xm2v_command_buffer_wait_until_completed(j->cb, j->timeout);
        answer_status(conn, j->req, j->cb, j->ids, j->bufs, j->nb, true);
    } else {
        sv_answer_u64_conn(conn, j->req, xm2v_shared_event_wait_until(j->ev, j->value, j->timeout));
    }
    free(j->ids); free(j->bufs); free(j);
    pthread_mutex_lock(&conn->wait_mu);
    if (--conn->active_waits == 0) pthread_cond_broadcast(&conn->wait_cv);
    pthread_mutex_unlock(&conn->wait_mu);
    conn_unref(conn);
}

static void *wait_pool_worker(void *unused) {
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&g_wait_pool_mu);
        while (!g_wait_head) {
            if (g_wait_idle >= SV_WAIT_MAX_IDLE) {
                pthread_mutex_unlock(&g_wait_pool_mu);
                return 0;
            }
            g_wait_idle++;
            pthread_cond_wait(&g_wait_pool_cv, &g_wait_pool_mu);
            g_wait_idle--;
        }
        struct wait_job *j = g_wait_head;
        g_wait_head = j->next;
        if (!g_wait_head) g_wait_tail = 0;
        j->next = 0;
        if (g_wait_queued > 0) g_wait_queued--;
        pthread_mutex_unlock(&g_wait_pool_mu);
        run_wait_job(j);
    }
}

static void start_wait(struct sv_conn *conn, struct wait_job *j) {
    j->conn = conn;
    j->next = 0;
    conn_ref(conn);
    pthread_mutex_lock(&conn->wait_mu);
    conn->active_waits++;
    pthread_mutex_unlock(&conn->wait_mu);

    pthread_mutex_lock(&g_wait_pool_mu);
    if (g_wait_tail) g_wait_tail->next = j;
    else g_wait_head = j;
    g_wait_tail = j;
    g_wait_queued++;
    bool need_spawn = (g_wait_idle < g_wait_queued);
    pthread_cond_signal(&g_wait_pool_cv);
    pthread_mutex_unlock(&g_wait_pool_mu);
    if (!need_spawn) return;

    pthread_t t; pthread_attr_t a; pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 2U << 20);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&t, &a, wait_pool_worker, 0);
    pthread_attr_destroy(&a);
    if (rc != 0) {
        struct wait_job *run_sync = 0;
        pthread_mutex_lock(&g_wait_pool_mu);
        struct wait_job **pp = &g_wait_head, *prev = 0;
        while (*pp) {
            if (*pp == j) {
                *pp = j->next;
                if (g_wait_tail == j) g_wait_tail = prev;
                j->next = 0;
                if (g_wait_queued > 0) g_wait_queued--;
                run_sync = j;
                break;
            }
            prev = *pp;
            pp = &(*pp)->next;
        }
        pthread_mutex_unlock(&g_wait_pool_mu);
        if (run_sync) run_wait_job(run_sync);
    }
}
struct notify_ctx { uint64_t conn_id; uint64_t token; };
static void notified(void *raw, uint64_t value) {
    struct notify_ctx *nc = raw;
    if (!nc) return;
    uint64_t cid = nc->conn_id, tok = nc->token;
    free(nc);
    struct sv_conn *conn = conn_find_and_ref(cid);
    if (!conn) return;
    uint64_t d[2] = { tok, value };
    sv_answer_conn(conn, XR_CALLBACK, d, sizeof d);
    conn_unref(conn);
}
static Xm2vFunction **fn_list(uint8_t **m, uint32_t *n) {	// the caller's to free
    *n = (uint32_t)sv_count(m, 8);
    Xm2vFunction **f = calloc((size_t)*n + 1, sizeof *f);
    for (uint32_t i = 0; i < *n; i++) f[i] = sv_obj(sv_u64(m));
    return f;
}
static void *stats_thread(void *unused) {
    (void)unused;
    for (;;) {
        sleep(10);
        unsigned long msgs = __atomic_exchange_n(&st_msgs, 0UL, __ATOMIC_RELAXED);
        unsigned long bytes = __atomic_exchange_n(&st_bytes, 0UL, __ATOMIC_RELAXED);
        unsigned long ans = __atomic_exchange_n(&st_answers, 0UL, __ATOMIC_RELAXED);
        unsigned long chg = __atomic_exchange_n(&st_changed, 0UL, __ATOMIC_RELAXED);
        unsigned long whl = __atomic_exchange_n(&st_whole, 0UL, __ATOMIC_RELAXED);
        unsigned long ops[OP_COUNT];
        for (int i = 0; i < OP_COUNT; i++) ops[i] = __atomic_exchange_n(&st_op[i], 0UL, __ATOMIC_RELAXED);
        fprintf(stderr, "[stats] %lu messages, %lu bytes in, %lu answers:", msgs, bytes, ans);
        for (int k = 0; k < 12; k++) { int best = 0; for (int i = 1; i < OP_COUNT; i++) if (ops[i] > ops[best]) best = i; if (!ops[best]) break; fprintf(stderr, " %s %lu", op_names[best], ops[best]); ops[best] = 0; }
        if (whl) fprintf(stderr, "; read back %lu of %lu KB", chg >> 10, whl >> 10);
        fprintf(stderr, "\n");
    }
    return 0;
}

static void conn_cleanup(struct sv_conn *conn) {
    conn_unregister(conn);
    conn_mark_dead(conn);

    /* Unblock any wait_thread or notify listener waiting on this connection's shared events. */
    for (size_t id = 0; id < conn->nobj; id++) {
        if (conn->obj[id] && conn->obj_kind[id] == K_Xm2vSharedEvent)
            xm2v_shared_event_set_signaled_value(conn->obj[id], UINT64_MAX);
    }

    /* Wait until all in-flight wait_threads finish touching conn->obj / conn->sbufs. */
    pthread_mutex_lock(&conn->wait_mu);
    while (conn->active_waits > 0)
        pthread_cond_wait(&conn->wait_cv, &conn->wait_mu);
    pthread_mutex_unlock(&conn->wait_mu);

    /* Release DMA-BUF exports and disconnect from xnud. */
    for (int i = 0; i < SV_DMABUF_SLOTS; i++) {
        if (dmabuf_slot_used(&conn->dmabuf_slots[i]))
            dmabuf_drop_slot(&conn->dmabuf_slots[i]);
    }
    if (conn->dmabuf_sock >= 0) {
        close(conn->dmabuf_sock);
        conn->dmabuf_sock = -1;
    }

    /* Release client-owned Vulkan/Metal objects in dependency order (encoders -> CBs -> rest -> buffers).
     * Never release K_Xm2vDevice: g_dev is shared across all connections. */
    for (size_t id = 0; id < conn->nobj; id++) {
        void *o = conn->obj[id];
        if (!o) continue;
        switch (conn->obj_kind[id]) {
        case K_Xm2vComputeEncoder: xm2v_compute_encoder_end(o); conn->obj[id] = 0; conn->obj_kind[id] = K_NONE; break;
        case K_Xm2vRenderEncoder:  xm2v_render_encoder_end(o);  conn->obj[id] = 0; conn->obj_kind[id] = K_NONE; break;
        case K_Xm2vBlitEncoder:    xm2v_blit_encoder_end(o);    conn->obj[id] = 0; conn->obj_kind[id] = K_NONE; break;
        default: break;
        }
    }
    for (size_t id = 0; id < conn->nobj; id++) {
        void *o = conn->obj[id];
        if (!o || conn->obj_kind[id] != K_Xm2vCommandBuffer) continue;
        xm2v_command_buffer_release(o);
        conn->obj[id] = 0;
        conn->obj_kind[id] = K_NONE;
    }
    for (size_t id = 0; id < conn->nobj; id++) {
        void *o = conn->obj[id];
        if (!o) continue;
        switch (conn->obj_kind[id]) {
        case K_Xm2vQueue:             xm2v_queue_release(o); break;
        case K_Xm2vArgumentEncoder:   xm2v_argument_encoder_release(o); break;
        case K_Xm2vComputePipeline:   xm2v_compute_pipeline_release(o); break;
        case K_Xm2vRenderPipeline:    xm2v_render_pipeline_release(o); break;
        case K_Xm2vFunction:          xm2v_function_release(o); break;
        case K_Xm2vLibrary:           xm2v_library_release(o); break;
        case K_Xm2vTexture:           xm2v_texture_release(o); sv_iosurf_detach(conn, id); break;
        case K_Xm2vSampler:           xm2v_sampler_release(o); break;
        case K_Xm2vDepthStencil:      xm2v_depth_stencil_release(o); break;
        case K_Xm2vEvent:             xm2v_event_release(o); break;
        case K_Xm2vSharedEvent:       xm2v_shared_event_release(o); break;
        case K_Xm2vSharedEventHandle: xm2v_shared_event_handle_release(o); break;
        case K_Xm2vFence:             xm2v_fence_release(o); break;
        case K_Xm2vDevice:
        case K_Xm2vBuffer:
        default: continue;
        }
        conn->obj[id] = 0;
        conn->obj_kind[id] = K_NONE;
    }
    pthread_mutex_lock(&conn->buf_mu);
    for (size_t id = 0; id < conn->nobj; id++) {
        struct sbuf *s = conn->sbufs[id];
        if (s) {
            s->released = true;
            sbuf_unref(s);
            conn->sbufs[id] = 0;
        }
        conn->obj[id] = 0;
        conn->obj_kind[id] = K_NONE;
    }
    pthread_mutex_unlock(&conn->buf_mu);

    free(conn->obj); conn->obj = 0;
    free(conn->obj_kind); conn->obj_kind = 0;
    free(conn->sbufs); conn->sbufs = 0;
    free(conn->sargs); conn->sargs = 0;
    free(conn->iosurf_refs); conn->iosurf_refs = 0;
    free(conn->iosurf_ws); conn->iosurf_ws = 0;
    conn->nobj = 0;
    free(conn->gbc_px); conn->gbc_px = 0;
    free(conn->gbc_out); conn->gbc_out = 0;
    conn->gbc_cap = 0;
    free(conn->rbuf); conn->rbuf = 0;
#ifdef __GLIBC__
    malloc_trim(0);
#endif
}

static void serve(void) {
    size_t cap = 1 << 20;
    uint8_t *msg = aligned_alloc(64, cap);
    C->rbuf = malloc(SV_RBUF_SIZE);
    if (!msg || !C->rbuf) { free(msg); return; }
    for (;;) {
        struct xr_hdr h;
        if (!rd(&h, sizeof h)) break;
        if (h.len > XR_MAX_MSG) {
            fprintf(stderr, "[c%llu] a message of %llu bytes\n", (unsigned long long)C->id, (unsigned long long)h.len);
            break;
        }
        if (h.len + 16 > cap) {
            free(msg);
            cap = (h.len + 4096 + 63) & ~63ull;
            msg = aligned_alloc(64, cap);
            if (!msg) {
                fprintf(stderr, "[c%llu] a message of %lu bytes\n", (unsigned long long)C->id, (unsigned long)h.len);
                break;
            }
        }
        if (!rd(msg, h.len)) break;
        memset(msg + h.len, 0, 8);
        uint8_t *m = msg, *end = msg + h.len;
        sv_end = end; sv_bad = false;
        __atomic_fetch_add(&st_msgs, 1UL, __ATOMIC_RELAXED);
        if (h.op < OP_COUNT) __atomic_fetch_add(&st_op[h.op], 1UL, __ATOMIC_RELAXED);
        switch (h.op) {
        case OP_xm2v_device_open: {
            uint64_t nid = sv_u64(&m), ver = sv_u64(&m);
            Xm2vDevice *d = 0;
            if (ver == XR_VERSION && !sv_bad) {
                pthread_mutex_lock(&g_dev_mu);
                if (!g_dev) g_dev = xm2v_device_open(loader, icd, cache);
                d = g_dev;
                pthread_mutex_unlock(&g_dev_mu);
            }
            if (!d) fprintf(stderr, "[c%llu] device_open (client version %lu): %s\n", (unsigned long long)C->id, (unsigned long)ver, ver == XR_VERSION ? xm2v_last_error() : "version");
            sv_set_kind(nid, d, K_Xm2vDevice); sv_answer_u64(h.req, d != 0); break; }
        case OP_xm2v_device_release: {
            uint64_t id = sv_u64(&m);
            sv_set(id, 0); break; }
        case OP_xm2v_last_error: { const char *e = xm2v_last_error(); sv_answer(h.req, e, e ? strlen(e) : 0); break; }
        case OP_xm2v_device_name: case OP_xm2v_library_function_name_at: case OP_xm2v_library_extern_function_name_at: {
            void *o = sv_obj(sv_u64(&m)); uint64_t i = sv_u64(&m); char s[1024]; size_t l = 0;
            if (o) l = h.op == OP_xm2v_device_name ? xm2v_device_name(o, s, sizeof s) : h.op == OP_xm2v_library_function_name_at ? xm2v_library_function_name_at(o, i, s, sizeof s) : xm2v_library_extern_function_name_at(o, i, s, sizeof s);
            sv_answer(h.req, s, l < sizeof s ? l : sizeof s - 1); break; }
        case OP_xm2v_device_max_threads_per_threadgroup: { uint64_t r[4] = { 0 }; void *o = sv_obj(sv_u64(&m)); r[0] = o && xm2v_device_max_threads_per_threadgroup(o, r + 1); sv_answer(h.req, r, sizeof r); break; }
        case OP_xm2v_pixel_format_is_ycbcr: sv_answer_u64(h.req, xm2v_pixel_format_is_ycbcr(sv_u64(&m))); break;
        case OP_xm2v_buffer_gpu_address: { void *o = sv_obj(sv_u64(&m)); sv_answer_u64(h.req, o ? xm2v_buffer_gpu_address(o) : 0); break; }
        case OP_xm2v_texture_gpu_resource_id: { void *o = sv_obj(sv_u64(&m)); sv_answer_u64(h.req, o ? xm2v_texture_gpu_resource_id(o) : 0); break; }
        case OP_xm2v_sampler_gpu_resource_id: { void *o = sv_obj(sv_u64(&m)); sv_answer_u64(h.req, o ? xm2v_sampler_gpu_resource_id(o) : 0); break; }

        case OP_BUFFER_NEW_SHARED: {
            uint64_t nid = sv_u64(&m), dev = sv_u64(&m), len = sv_u64(&m), opts = sv_u64(&m), has = sv_u64(&m);
            void *d = sv_obj(dev);
            if (has && sv_left(m) < len) sv_bad = true;
            if (!d || sv_bad || nid >= SV_MAX_ID || len < 16384 || len > (1ULL << 30) || ((opts >> 4) & 15) == 2) {
                sv_answer_u64(h.req, 0);
                break;
            }
            const char *shm_env = getenv("XNUD_SHM_SOCK");
            if (!shm_env || !shm_env[0]) {
                sv_answer_u64(h.req, XM2V_SHM_UNSUPPORTED);
                break;
            }
            static int shm_hostmem_ok = 0; // 0 = unknown, 1 = supported, -1 = unsupported
            if (__atomic_load_n(&shm_hostmem_ok, __ATOMIC_ACQUIRE) < 0) {
                sv_answer_u64(h.req, XM2V_SHM_UNSUPPORTED);
                break;
            }
            uint64_t mem_len = (len + 4095ULL) & ~4095ULL;
            int mfd = memfd_create("xm2v-buf", MFD_CLOEXEC);
            if (mfd < 0) { sv_answer_u64(h.req, 0); break; }
            if (ftruncate(mfd, (off_t)mem_len) < 0) { close(mfd); sv_answer_u64(h.req, 0); break; }
            uint8_t *ptr = mmap(0, (size_t)mem_len, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
            if (ptr == MAP_FAILED) { close(mfd); sv_answer_u64(h.req, 0); break; }
            if (has) {
                memcpy(ptr, m, (size_t)len);
            } else {
                for (uint64_t off = 0; off < mem_len; off += 4096ULL)
                    ((volatile uint8_t *)ptr)[off] = 0;
            }
            Xm2vBuffer *b = xm2v_buffer_new_no_copy_dealloc(d, ptr, len, opts, shm_buf_dealloc, 0);
            if (!b || xm2v_buffer_contents(b) != ptr) {
                close(mfd);
                if (b) xm2v_buffer_release(b);
                else munmap(ptr, (size_t)mem_len);
                if (__atomic_load_n(&shm_hostmem_ok, __ATOMIC_RELAXED) == 0)
                    __atomic_store_n(&shm_hostmem_ok, -1, __ATOMIC_RELEASE);
                sv_answer_u64(h.req, __atomic_load_n(&shm_hostmem_ok, __ATOMIC_ACQUIRE) < 0 ? XM2V_SHM_UNSUPPORTED : 0);
                break;
            }
            if (__atomic_load_n(&shm_hostmem_ok, __ATOMIC_RELAXED) == 0)
                __atomic_store_n(&shm_hostmem_ok, 1, __ATOMIC_RELEASE);
            if (has && ((opts >> 4) & 15) == 1) xm2v_buffer_did_modify_range(b, 0, len);
            uint64_t sh = shm_alloc_handle();
            int rrc = shm_register_fd(sh, mem_len, mfd);
            close(mfd);
            if (rrc != 0) {
                xm2v_buffer_release(b);
                sv_answer_u64(h.req, (rrc == -ENOTCONN) ? XM2V_SHM_UNSUPPORTED : 0);
                break;
            }
            struct sbuf *s = calloc(1, sizeof *s);
            if (!s) {
                shm_unregister_handle(sh);
                xm2v_buffer_release(b);
                sv_answer_u64(h.req, 0);
                break;
            }
            s->buf = b; s->mem = ptr; s->len = len; s->opts = opts; s->refs = 1;
            s->shared = true; s->shm_handle = sh;
            sv_set_kind(nid, b, K_Xm2vBuffer);
            if (nid >= C->nobj || C->obj[nid] != b) {
                free(s);
                shm_unregister_handle(sh);
                xm2v_buffer_release(b);
                sv_answer_u64(h.req, 0);
                break;
            }
            C->sbufs[nid] = s;
            sv_answer_u64(h.req, sh);
            break; }
        case OP_xm2v_buffer_did_modify_range: {
            uint64_t id = sv_u64(&m), loc = sv_u64(&m), len = sv_u64(&m);
            void *b = sv_obj(id);
            if (!sv_bad && b) xm2v_buffer_did_modify_range(b, loc, len);
            break; }
        case OP_xm2v_buffer_new: {
            uint64_t nid = sv_u64(&m), dev = sv_u64(&m), len = sv_u64(&m), opts = sv_u64(&m), aligned = sv_u64(&m), has = sv_u64(&m);
            void *d = sv_obj(dev);
            if (has && sv_left(m) < len) sv_bad = true;
            Xm2vBuffer *b = !d || sv_bad || nid >= SV_MAX_ID ? 0 : aligned ? xm2v_buffer_new_page_aligned(d, len, opts, has ? m : 0) : xm2v_buffer_new(d, len, opts, has ? m : 0);
            sv_set_kind(nid, b, K_Xm2vBuffer);
            if (!b) { sv_fail(h.op); break; }
            struct sbuf *s = calloc(1, sizeof *s);
            s->buf = b; s->len = len; s->opts = opts; s->refs = 1; s->mem = ((opts >> 4) & 15) == 2 ? 0 : xm2v_buffer_contents(b);
            if (s->mem) {
                if (!has) memset(s->mem, 0, len);
                s->hash = malloc(pages(len) * 8);
                for (uint64_t i = 0, np = pages(len); i < np; i++) s->hash[i] = xr_hash(s->mem + i * XR_PAGE, page_len(s, i));
            }
            C->sbufs[nid] = s; break; }
        case OP_xm2v_buffer_release: {
            uint64_t id = sv_u64(&m); struct sbuf *s = id < C->nobj ? C->sbufs[id] : 0;
            if (!s) break;
            pthread_mutex_lock(&C->buf_mu); s->released = true; sbuf_unref(s); pthread_mutex_unlock(&C->buf_mu);
            C->sbufs[id] = 0; sv_set(id, 0); break; }
        case OP_BUFFER_WRITE: {
            uint64_t id = sv_u64(&m), off = sv_u64(&m), len = sv_u64(&m); struct sbuf *s = id < C->nobj ? C->sbufs[id] : 0;
            if (sv_bad || !s || !s->mem || off > s->len || len > s->len - off || sv_left(m) < len) { sv_null(h.op, 0); break; }
            pthread_mutex_lock(&C->buf_mu);
            memcpy(s->mem + off, m, len);
            if (s->hash) for (uint64_t p = off / XR_PAGE; p * XR_PAGE < off + len; p++) s->hash[p] = xr_hash(s->mem + p * XR_PAGE, page_len(s, p));
            pthread_mutex_unlock(&C->buf_mu);
            if (((s->opts >> 4) & 15) == 1) xm2v_buffer_did_modify_range(s->buf, off, len);
            break; }

        case OP_xm2v_texture_replace_region: {	// the region's rows packed (struct xr_lay), laid out for the bridge here
            uint64_t *a = sv_blob(&m, 104); void *t = sv_bad ? 0 : sv_obj(a[0]); struct xr_lay L;
            if (!t || !xr_layout(&L, a[9], a[10], a[5], a[6], a[11], a[12]) || sv_left(m) < L.packed) { sv_null(h.op, 0); break; }
            uint8_t *mem = L.mem == L.packed && xr_lay_dense(&L) ? m : calloc(1, L.mem + 8);
            if (!mem) { sv_null(h.op, 0); break; }
            if (mem != m) xr_lay_unpack(&L, mem, m);
            if (!xm2v_texture_replace_region(t, a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], mem, a[9], a[10])) sv_fail(h.op);
            if (mem != m) free(mem);
            break; }
        case OP_xm2v_texture_get_bytes: {
            uint64_t *a = sv_blob(&m, 104); void *t = sv_bad ? 0 : sv_obj(a[0]); uint64_t ok = 0; struct xr_lay L = { 0 };
            uint8_t *px = t && xr_layout(&L, a[1], a[2], a[7], a[8], a[11], a[12]) ? malloc(L.mem + 8) : 0;
            if (px) ok = xm2v_texture_get_bytes(t, px, a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10]);
            if (!ok) sv_fail(h.op);
            else if (L.rowlen) xr_lay_pack(&L, px, px);
            answer2(h.req, &ok, 8, px, ok ? L.packed : 0); free(px); break; }

        case OP_GET_BYTES_CHANGED: {	// the texture's bytes where they are not what the client says it has
            uint64_t *a = sv_blob(&m, 104); void *t = sv_bad ? 0 : sv_obj(a[0]); uint64_t ok = 0; struct xr_lay L;
            if (!t || !xr_layout(&L, a[1], a[2], a[7], a[8], a[11], a[12]) || !L.packed || sv_left(m) < (L.packed + XR_PAGE - 1) / XR_PAGE * 8) { sv_null(h.op, 0); sv_answer(h.req, &ok, 8); break; }
            uint64_t n = L.packed, np = (n + XR_PAGE - 1) / XR_PAGE;
            if (L.mem > C->gbc_cap) {
                free(C->gbc_px); free(C->gbc_out);
                C->gbc_cap = L.mem;
                C->gbc_px = malloc(C->gbc_cap + 8);
                C->gbc_out = malloc(C->gbc_cap + (C->gbc_cap / XR_PAGE + 1) * 24 + 64);
            }
            if (C->gbc_px && C->gbc_out) ok = xm2v_texture_get_bytes(t, C->gbc_px, a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10]);
            if (!ok) { sv_fail(h.op); sv_answer(h.req, &ok, 8); break; }
            if (L.rowlen) xr_lay_pack(&L, C->gbc_px, C->gbc_px);
            uint64_t on = 0, run = ~0ull; const uint64_t *have = (const uint64_t *)m;
            for (uint64_t i = 0; i <= np; i++) {
                uint64_t l = i < np ? (n - i * XR_PAGE < XR_PAGE ? n - i * XR_PAGE : XR_PAGE) : 0;
                if (i < np && xr_hash(C->gbc_px + i * XR_PAGE, l) != have[i]) { if (run == ~0ull) run = i; continue; }
                if (run == ~0ull) continue;
                uint64_t rec[2] = { run * XR_PAGE, (i < np ? i * XR_PAGE : n) - run * XR_PAGE };
                memcpy(C->gbc_out + on, rec, 16); memcpy(C->gbc_out + on + 16, C->gbc_px + rec[0], rec[1]); memset(C->gbc_out + on + 16 + rec[1], 0, -rec[1] & 7);
                on += 16 + ((rec[1] + 7) & ~7ull); run = ~0ull;
            }
            __atomic_fetch_add(&st_changed, (unsigned long)on, __ATOMIC_RELAXED);
            __atomic_fetch_add(&st_whole, (unsigned long)n, __ATOMIC_RELAXED);
            answer2(h.req, &ok, 8, C->gbc_out, on);
            if (C->gbc_cap > (8U << 20)) {
                free(C->gbc_px); free(C->gbc_out);
                C->gbc_px = 0; C->gbc_out = 0; C->gbc_cap = 0;
#ifdef __GLIBC__
                malloc_trim(0);
#endif
            }
            break; }

        case OP_xm2v_library_new_with_data: {
            uint64_t nid = sv_u64(&m); void *d = sv_obj(sv_u64(&m));
            void *l = d && !sv_bad ? xm2v_library_new_with_data(d, m, sv_left(m)) : 0;
            sv_set_kind(nid, l, K_Xm2vLibrary); if (!l) sv_fail(h.op);
            sv_answer_u64(h.req, l != 0); break; }
        case OP_xm2v_library_new_function_with_descriptor: {
            uint64_t nid = sv_u64(&m); void *lib = sv_obj(sv_u64(&m)); uint64_t variant = sv_u64(&m), options = sv_u64(&m), count = sv_count(&m, 32);
            const char *name = sv_str(&m), *special = sv_str(&m);
            Xm2vConstant *c = calloc(count + 1, sizeof *c);
            for (uint64_t i = 0; i < count; i++) { c[i].data_type = sv_u64(&m); c[i].index = (uint32_t)sv_u64(&m); c[i].name = sv_str(&m); c[i].length = sv_u64(&m); c[i].bytes = sv_blob(&m, c[i].length); if (!c[i].bytes) sv_bad = true; }
            void *f = !lib || sv_bad ? 0 : variant == 0 ? xm2v_library_new_function_specialized(lib, name, c, count) :
                      variant == 1 ? xm2v_library_new_function_specialized_zero_rest(lib, name, c, count) :
                                     xm2v_library_new_function_with_descriptor(lib, name, special, c, count, options);
            free(c); sv_set_kind(nid, f, K_Xm2vFunction); if (!f) sv_fail(h.op);
            sv_answer_u64(h.req, f != 0); break; }
        case OP_xm2v_compute_pipeline_new_with_linked: {
            uint64_t nid = sv_u64(&m); void *d = sv_obj(sv_u64(&m)), *fn = sv_obj(sv_u64(&m)); uint32_t nl, np;
            Xm2vFunction **l = fn_list(&m, &nl), **p = fn_list(&m, &np);
            void *o = d && fn && !sv_bad ? xm2v_compute_pipeline_new_with_linked(d, fn, l, nl, p, np) : 0;
            free(l); free(p); sv_set_kind(nid, o, K_Xm2vComputePipeline); if (!o) sv_fail(h.op);
            sv_answer_u64(h.req, o != 0); break; }
        case OP_xm2v_render_pipeline_new: {
            uint64_t nid = sv_u64(&m); void *d = sv_obj(sv_u64(&m));
            Xm2vRenderPipelineDesc *pd = sv_blob(&m, sizeof *pd);
            if (sv_bad) { sv_short(h.op); sv_set(nid, 0); sv_answer_u64(h.req, 0); break; }
            pd->vertex_function = sv_obj(sv_u64(&m)); pd->fragment_function = sv_obj(sv_u64(&m));
            Xm2vFunction **l0 = fn_list(&m, &pd->vertex_linked_function_count), **l1 = fn_list(&m, &pd->vertex_private_linked_function_count);
            Xm2vFunction **l2 = fn_list(&m, &pd->fragment_linked_function_count), **l3 = fn_list(&m, &pd->fragment_private_linked_function_count);
            pd->vertex_linked_functions = l0; pd->vertex_private_linked_functions = l1; pd->fragment_linked_functions = l2; pd->fragment_private_linked_functions = l3;
            pd->vertex_attribute_count = (uint32_t)sv_count(&m, sizeof(Xm2vVertexAttribute));
            pd->vertex_attributes = pd->vertex_attribute_count ? sv_blob(&m, pd->vertex_attribute_count * sizeof(Xm2vVertexAttribute)) : 0;
            pd->vertex_layout_count = (uint32_t)sv_count(&m, sizeof(Xm2vVertexLayout));
            pd->vertex_layouts = pd->vertex_layout_count ? sv_blob(&m, pd->vertex_layout_count * sizeof(Xm2vVertexLayout)) : 0;
            if (pd->color_attachment_count > 8) sv_bad = true;
            void *o = d && !sv_bad ? xm2v_render_pipeline_new(d, pd) : 0;
            free(l0); free(l1); free(l2); free(l3); sv_set_kind(nid, o, K_Xm2vRenderPipeline); if (!o) sv_fail(h.op);
            sv_answer_u64(h.req, o != 0); break; }

        case OP_xm2v_argument_encoder_set_argument_buffer: case OP_xm2v_argument_encoder_set_argument_buffer_array_element:
        case OP_xm2v_argument_encoder_set_buffer: case OP_xm2v_argument_encoder_set_texture: case OP_xm2v_argument_encoder_set_sampler:
        case OP_xm2v_argument_encoder_set_compute_pipeline: case OP_xm2v_argument_encoder_set_render_pipeline: {
            uint64_t eid = sv_u64(&m), a = sv_u64(&m), b = sv_u64(&m), c = sv_u64(&m), ok = 0; void *e = sv_obj(eid), *o = sv_obj(a);
            uint8_t *out = 0; size_t n = 0;
            if (e && (o || !a) && !sv_bad) {	// (a null handle unbinds, as the bridge takes it)
                uint64_t el = xm2v_argument_encoder_encoded_length(e);
                if (h.op == OP_xm2v_argument_encoder_set_argument_buffer && o) { C->sargs[eid].buf_id = a; C->sargs[eid].base = b; }
                if (h.op == OP_xm2v_argument_encoder_set_argument_buffer_array_element && o) { C->sargs[eid].buf_id = a; C->sargs[eid].base = b + c * el; }
                struct sbuf *s = C->sargs[eid].buf_id < C->nobj ? C->sbufs[C->sargs[eid].buf_id] : 0; uint64_t base = C->sargs[eid].base;
                bool span = s && !s->shared && s->mem && base + el <= s->len;
                uint8_t *before = span ? malloc(el + 1) : 0;
                if (before) memcpy(before, s->mem + base, el);
                switch (h.op) {
                case OP_xm2v_argument_encoder_set_argument_buffer: ok = xm2v_argument_encoder_set_argument_buffer(e, o, b); break;
                case OP_xm2v_argument_encoder_set_argument_buffer_array_element: ok = xm2v_argument_encoder_set_argument_buffer_array_element(e, o, b, c); break;
                case OP_xm2v_argument_encoder_set_buffer: ok = xm2v_argument_encoder_set_buffer(e, o, b, (uint32_t)c); break;
                case OP_xm2v_argument_encoder_set_texture: ok = xm2v_argument_encoder_set_texture(e, o, (uint32_t)b); break;
                case OP_xm2v_argument_encoder_set_sampler: ok = xm2v_argument_encoder_set_sampler(e, o, (uint32_t)b); break;
                case OP_xm2v_argument_encoder_set_compute_pipeline: ok = xm2v_argument_encoder_set_compute_pipeline(e, o, (uint32_t)b); break;
                default: ok = xm2v_argument_encoder_set_render_pipeline(e, o, (uint32_t)b); break;
                }
                if (before) {	// what the call wrote, by byte: the client has the rest of these pages
                    out = malloc(el * 4 + 64);
                    for (uint64_t i = 0; i < el; ) {
                        if (before[i] == s->mem[base + i]) { i++; continue; }
                        uint64_t j = i; while (j < el && (before[j] != s->mem[base + j] || (j + 8 < el && memcmp(before + j, s->mem + base + j, 8)))) j++;
                        uint64_t rec[3] = { C->sargs[eid].buf_id, base + i, j - i };
                        memcpy(out + n, rec, 24); memcpy(out + n + 24, s->mem + base + i, j - i); memset(out + n + 24 + (j - i), 0, -(j - i) & 7);
                        n += 24 + ((j - i + 7) & ~7ull); i = j;
                    }
                    free(before);
                }
            }
            if (!ok) sv_fail(h.op);
            answer2(h.req, &ok, 8, out, n); free(out); break; }
        case OP_xm2v_argument_encoder_constant_data: {
            uint64_t eid = sv_u64(&m), index = sv_u64(&m), r = 0; void *e = sv_obj(eid);
            struct sbuf *s = e && C->sargs[eid].buf_id < C->nobj ? C->sbufs[C->sargs[eid].buf_id] : 0;
            uint8_t *p = s && s->mem && !sv_bad ? xm2v_argument_encoder_constant_data(e, (uint32_t)index) : 0;
            if (p && p >= s->mem && p < s->mem + s->len) r = (uint64_t)(p - s->mem) + 1;
            sv_answer_u64(h.req, r); break; }

        case OP_xm2v_command_buffer_new: { uint64_t nid = sv_u64(&m); void *q = sv_obj(sv_u64(&m)); void *o = q && !sv_bad ? xm2v_command_buffer_new(q) : 0; sv_set_kind(nid, o, K_Xm2vCommandBuffer); if (!o) sv_fail(h.op); break; }
        case OP_xm2v_command_buffer_release: { uint64_t id = sv_u64(&m); void *o = sv_obj(id); if (o) xm2v_command_buffer_release(o); sv_set(id, 0); break; }
        case OP_xm2v_command_buffer_commit: { void *o = sv_obj(sv_u64(&m)); if (!o) sv_null(h.op, 0); else if (!xm2v_command_buffer_commit(o)) sv_fail(h.op); break; }
        case OP_xm2v_command_buffer_status: {
            void *o = sv_obj(sv_u64(&m)); uint64_t n = sv_count(&m, 8), nb = 0;
            if (!o || sv_bad) { uint64_t r[2] = { 5, 0 }; sv_answer(h.req, r, 16); break; }
            uint64_t *ids = malloc((n + 1) * 8); struct sbuf **bufs = malloc((n + 1) * sizeof *bufs);
            pthread_mutex_lock(&C->buf_mu);
            for (uint64_t i = 0; i < n; i++) { uint64_t id = sv_u64(&m); struct sbuf *b = id < C->nobj ? C->sbufs[id] : 0; if (b && b->mem && !b->shared) { b->refs++; ids[nb] = id; bufs[nb++] = b; } }
            pthread_mutex_unlock(&C->buf_mu);
            answer_status(C, h.req, o, ids, bufs, nb, false);
            free(ids); free(bufs); break; }
        case OP_xm2v_command_buffer_wait_until_completed: {
            struct wait_job *j = calloc(1, sizeof *j);
            j->req = h.req; j->cb = sv_obj(sv_u64(&m)); j->timeout = sv_u64(&m); uint64_t n = sv_count(&m, 8);
            if (!j->cb || sv_bad) { uint64_t r[2] = { 5, 0 }; sv_answer(h.req, r, 16); free(j); break; }
            j->ids = malloc((n + 1) * 8); j->bufs = malloc((n + 1) * sizeof *j->bufs);
            pthread_mutex_lock(&C->buf_mu);
            for (uint64_t i = 0; i < n; i++) { uint64_t id = sv_u64(&m); struct sbuf *s = id < C->nobj ? C->sbufs[id] : 0; if (s && s->mem && !s->shared) { s->refs++; j->ids[j->nb] = id; j->bufs[j->nb++] = s; } }
            pthread_mutex_unlock(&C->buf_mu);
            start_wait(C, j); break; }
        case OP_xm2v_shared_event_wait_until: {
            struct wait_job *j = calloc(1, sizeof *j);
            j->req = h.req; j->ev = sv_obj(sv_u64(&m)); j->value = sv_u64(&m); j->timeout = sv_u64(&m);
            if (!j->ev || sv_bad) { sv_answer_u64(h.req, 0); free(j); break; }
            start_wait(C, j); break; }
        case OP_xm2v_shared_event_notify: {
            void *ev = sv_obj(sv_u64(&m)); uint64_t value = sv_u64(&m), token = sv_u64(&m);
            if (!ev || sv_bad) { sv_fail(h.op); break; }
            struct notify_ctx *nc = malloc(sizeof *nc);
            if (!nc) { sv_fail(h.op); break; }
            nc->conn_id = C->id; nc->token = token;
            if (!xm2v_shared_event_notify(ev, value, notified, nc)) { free(nc); sv_fail(h.op); }
            break; }

        case OP_xm2v_render_encoder_new: {
            uint64_t nid = sv_u64(&m); void *cb = sv_obj(sv_u64(&m));
            Xm2vRenderPassDesc *d = sv_blob(&m, sizeof *d);
            if (sv_bad) { sv_short(h.op); sv_set(nid, 0); break; }
            for (int i = 0; i < 10; i++) {   // the colours, depth, stencil: each its texture and its resolve texture
                Xm2vRenderPassAttachment *a = i < 8 ? &d->color_attachments[i].at : i == 8 ? &d->depth : &d->stencil;
                a->texture = sv_obj(sv_u64(&m)); a->resolve_texture = sv_obj(sv_u64(&m));
            }
            d->visibility_result_buffer = sv_obj(sv_u64(&m));
            void *o = cb && !sv_bad && d->color_attachment_count <= 8 ? xm2v_render_encoder_new(cb, d) : 0;
            sv_set_kind(nid, o, K_Xm2vRenderEncoder); if (!o) sv_fail(h.op);
            break; }
        case OP_xm2v_render_encoder_set_viewports: case OP_xm2v_render_encoder_set_scissor_rects: {
            void *e = sv_obj(sv_u64(&m));
            uint64_t n = sv_count(&m, h.op == OP_xm2v_render_encoder_set_viewports ? sizeof(Xm2vViewport) : sizeof(Xm2vScissorRect));
            if (sv_bad || !e) { sv_null(h.op, 0); break; }
            if (!(h.op == OP_xm2v_render_encoder_set_viewports ? xm2v_render_encoder_set_viewports(e, (void *)m, n)
                                                               : xm2v_render_encoder_set_scissor_rects(e, (void *)m, n))) sv_fail(h.op);
            break; }
        case OP_xm2v_compute_encoder_set_bytes: case OP_xm2v_render_encoder_set_vertex_bytes: case OP_xm2v_render_encoder_set_fragment_bytes: {
            void *e = sv_obj(sv_u64(&m)); uint64_t index = sv_u64(&m), len = sv_u64(&m);
            if (sv_bad || !e || sv_left(m) < len) { sv_null(h.op, 0); break; }
            bool ok = h.op == OP_xm2v_compute_encoder_set_bytes ? xm2v_compute_encoder_set_bytes(e, m, len, (uint32_t)index) :
                      h.op == OP_xm2v_render_encoder_set_vertex_bytes ? xm2v_render_encoder_set_vertex_bytes(e, m, len, (uint32_t)index) :
                                                                        xm2v_render_encoder_set_fragment_bytes(e, m, len, (uint32_t)index);
            if (!ok) sv_fail(h.op);
            break; }

        case OP_xm2v_dmabuf_present: {
            void *dev = sv_obj(sv_u64(&m)), *tex = sv_obj(sv_u64(&m));
            uint64_t sid = sv_u64(&m), w = sv_u64(&m), h_px = sv_u64(&m), fmt = sv_u64(&m);
            if (sv_bad || !dev || !tex || !sid || !w || !h_px || !mtl_fmt_to_drm(fmt)) {
                sv_answer_u64(h.req, 0);
                break;
            }
            struct wait_job *j = calloc(1, sizeof *j);
            if (!j) { sv_answer_u64(h.req, 0); break; }
            j->req = h.req; j->is_dmabuf = true;
            j->dev = dev; j->tex = tex;
            j->sid = (uint32_t)sid; j->w = (uint32_t)w; j->h = (uint32_t)h_px; j->fmt = fmt;
            start_wait(C, j);
            break; }
        case OP_xm2v_dmabuf_release_surface: {
            (void)sv_u64(&m);
            uint32_t sid = (uint32_t)sv_u64(&m);
            if (!sv_bad && sid) {
                pthread_mutex_lock(&C->dmabuf_mu);
                for (int i = 0; i < SV_DMABUF_SLOTS; i++) {
                    if (dmabuf_slot_used(&C->dmabuf_slots[i]) && C->dmabuf_slots[i].surface_id == sid) {
                        dmabuf_drop_slot(&C->dmabuf_slots[i]);
                        break;
                    }
                }
                pthread_mutex_unlock(&C->dmabuf_mu);
            }
            break; }

        case OP_xm2v_texture_release: {
            uint64_t id = sv_u64(&m);
            void *o = sv_obj(id);
            if (o) xm2v_texture_release(o);
            sv_iosurf_detach(C, (size_t)id);
            sv_set(id, 0);
            break; }
        case OP_xm2v_texture_new_iosurface: {
            uint64_t nid = sv_u64(&m);
            void *d = sv_obj(sv_u64(&m));
            Xm2vTextureDesc *desc = sv_blob(&m, sizeof *desc);
            uint32_t sid = (uint32_t)sv_u64(&m);
            uint32_t plane = (uint32_t)sv_u64(&m);
            uint32_t flags = (uint32_t)sv_u64(&m);
            uint32_t seed_hint = (uint32_t)sv_u64(&m);
            if (!d || !desc || sv_bad || !sid || nid >= SV_MAX_ID) {
                if (sv_bad) sv_short(h.op); else sv_null(h.op, 0);
                sv_set(nid, 0);
                sv_answer_u64(h.req, 0);
                break;
            }
            uint64_t cfmt = sv_iosurf_canon_fmt(desc->pixel_format);
            uint64_t w = desc->width ? desc->width : 1;
            uint64_t hp = desc->height ? desc->height : 1;
            uint64_t dep = desc->depth ? desc->depth : 1;
            uint64_t mips = desc->mipmap_level_count ? desc->mipmap_level_count : 1;
            uint64_t samp = desc->sample_count ? desc->sample_count : 1;
            uint64_t arr = desc->array_length ? desc->array_length : 1;
            uint64_t nslices = (desc->texture_type == 5 || desc->texture_type == 6) ? (arr * 6) : arr;
            bool is_ws = (flags & XM2V_IOSURF_FLAG_COMPOSITOR) != 0;

            void *client_tex = 0;
            struct sv_iosurf_entry *attached = 0;
            struct sv_iosurf_entry *to_free = 0;
            uint32_t state_bits = 0;
            bool try_standalone = false;

            pthread_mutex_lock(&g_iosurf_mu);
            struct sv_iosurf_entry *e = sv_iosurf_find_locked(sid, plane);
            if (e) {
                bool dims_match = (e->width == w && e->height == hp && e->depth == dep &&
                                   e->canonical_fmt == cfmt && e->mipmap_level_count == mips &&
                                   e->sample_count == samp && e->array_length == arr && e->master_tex);
                if (!dims_match && e->refs == 0) {
                    sv_iosurf_unlink_locked(e);
                    sv_iosurf_cache_uncount_locked(e);
                    e->next = to_free;
                    to_free = e;
                    e = 0;
                }
            }
            if (e) {
                if (e->width == w && e->height == hp && e->depth == dep &&
                    e->canonical_fmt == cfmt && e->mipmap_level_count == mips &&
                    e->sample_count == samp && e->array_length == arr && e->master_tex) {
                    if (desc->swizzle && desc->swizzle != 0x05040302U) {
                        client_tex = xm2v_texture_new_view_with_swizzle(
                            e->master_tex, desc->pixel_format, desc->texture_type,
                            0, mips, 0, nslices, desc->swizzle);
                    } else {
                        client_tex = xm2v_texture_new_view(
                            e->master_tex, desc->pixel_format, desc->texture_type,
                            0, mips, 0, nslices);
                    }
                    if (client_tex) {
                        if (e->refs == 0) {
                            sv_iosurf_cache_uncount_locked(e);
                            state_bits |= 1U;
                        }
                        e->refs++;
                        if (is_ws) e->ws_refs++;
                        attached = e;
                        state_bits |= 8U;
                        if (e->gpu_written) {
                            state_bits |= 2U;
                            if (e->gpu_seed == seed_hint) state_bits |= 16U;
                        }
                        if (e->ws_refs > 0) state_bits |= 4U;
                    } else {
                        try_standalone = true;
                    }
                } else {
                    try_standalone = true;
                }
            }
            if (!e) {
                Xm2vTextureDesc mdesc = *desc;
                mdesc.pixel_format = cfmt;
                mdesc.swizzle = 0x05040302U;
                static const uint64_t try_usages[4] = { 0x17ULL, 0x15ULL, 0x11ULL, 0ULL };
                Xm2vTexture *master = 0;
                for (int ui = (samp > 1 ? 1 : 0); ui < 4 && !master; ui++) {
                    mdesc.usage = try_usages[ui] ? (desc->usage | try_usages[ui]) : desc->usage;
                    master = xm2v_texture_new(d, &mdesc);
                }
                if (master) {
                    if (desc->swizzle && desc->swizzle != 0x05040302U) {
                        client_tex = xm2v_texture_new_view_with_swizzle(
                            master, desc->pixel_format, desc->texture_type,
                            0, mips, 0, nslices, desc->swizzle);
                    } else {
                        client_tex = xm2v_texture_new_view(
                            master, desc->pixel_format, desc->texture_type,
                            0, mips, 0, nslices);
                    }
                    if (client_tex) {
                        e = calloc(1, sizeof *e);
                        if (e) {
                            e->sid = sid; e->plane = plane;
                            e->width = w; e->height = hp; e->depth = dep;
                            e->canonical_fmt = cfmt; e->mipmap_level_count = mips;
                            e->sample_count = samp; e->array_length = arr;
                            e->est_bytes = sv_iosurf_est_bytes(w, hp, dep, arr, samp, cfmt);
                            e->master_tex = master;
                            e->refs = 1;
                            if (is_ws) e->ws_refs = 1;
                            uint32_t b = sv_iosurf_bucket(sid, plane);
                            e->next = g_iosurf_buckets[b];
                            g_iosurf_buckets[b] = e;
                            attached = e;
                            state_bits |= 1U | 8U;
                            if (is_ws) state_bits |= 4U;
                        } else {
                            xm2v_texture_release(client_tex);
                            client_tex = 0;
                            xm2v_texture_release(master);
                        }
                    } else {
                        xm2v_texture_release(master);
                        try_standalone = true;
                    }
                } else if (cfmt != desc->pixel_format) {
                    try_standalone = true;
                }
            }
            pthread_mutex_unlock(&g_iosurf_mu);
            sv_iosurf_free_list(to_free);

            if (!client_tex && try_standalone) {
                client_tex = xm2v_texture_new(d, desc);
                if (client_tex) state_bits = 1U;
            }
            sv_set_kind(nid, client_tex, K_Xm2vTexture);
            if (client_tex && attached && nid < C->nobj && C->iosurf_refs) {
                C->iosurf_refs[nid] = attached;
                if (C->iosurf_ws) C->iosurf_ws[nid] = is_ws ? 1 : 0;
            }
            if (!client_tex) sv_fail(h.op);
            sv_answer_u64(h.req, client_tex ? (((uint64_t)state_bits << 1) | 1ULL) : 0ULL);
            break; }
        case OP_xm2v_iosurface_query: {
            void *d = sv_obj(sv_u64(&m));
            uint32_t sid = (uint32_t)sv_u64(&m);
            uint32_t plane = (uint32_t)sv_u64(&m);
            uint64_t res = 0;
            if (d && !sv_bad && sid) {
                pthread_mutex_lock(&g_iosurf_mu);
                struct sv_iosurf_entry *e = sv_iosurf_find_locked(sid, plane);
                if (e) {
                    res = ((uint64_t)e->gpu_seed << 32) |
                          (e->ws_refs ? 4ULL : 0ULL) |
                          (e->gpu_written ? 2ULL : 0ULL) | 1ULL;
                }
                pthread_mutex_unlock(&g_iosurf_mu);
            }
            sv_answer_u64(h.req, res);
            break; }
        case OP_xm2v_iosurface_mark_gpu_seed: {
            void *d = sv_obj(sv_u64(&m));
            uint32_t sid = (uint32_t)sv_u64(&m);
            uint32_t plane = (uint32_t)sv_u64(&m);
            uint32_t seed = (uint32_t)sv_u64(&m);
            bool req_comp = sv_u64(&m) != 0;
            uint64_t ok = 0;
            if (d && !sv_bad && sid) {
                pthread_mutex_lock(&g_iosurf_mu);
                struct sv_iosurf_entry *e = sv_iosurf_find_locked(sid, plane);
                if (e) {
                    e->gpu_seed = seed;
                    e->gpu_written = true;
                    ok = (!req_comp || e->ws_refs > 0) ? 1ULL : 0ULL;
                }
                pthread_mutex_unlock(&g_iosurf_mu);
            }
            if (h.req) sv_answer_u64(h.req, ok);
            break; }

#include "gen_server.inc"
        default:
            fprintf(stderr, "[c%llu] message %u is not a call\n", (unsigned long long)C->id, h.op);
            if (h.req) sv_answer_u64(h.req, 0);
        }
        if (cap > (4U << 20)) {
            free(msg);
            cap = 1U << 20;
            msg = aligned_alloc(64, cap);
            if (!msg) break;
#ifdef __GLIBC__
            malloc_trim(0);
#endif
        }
    }
    free(msg);
}

static void *conn_thread(void *p) {
    struct sv_conn *conn = p;
    C = conn;
    serve();
    conn_cleanup(conn);
    C = 0;
    conn_unref(conn);
    return 0;
}

int main(int argc, char **argv) {
#ifdef __GLIBC__
    /* Limit per-thread malloc arenas so shader-compile spikes return RSS promptly on tight hosts. */
    mallopt(M_ARENA_MAX, 2);
#endif
    if (argc < 4) { fprintf(stderr, "usage: %s [ADDRESS:]PORT|unix:PATH LOADER ICD_JSON [CACHE_DIR]\n", argv[0]); return 2; }
    loader = argv[2]; icd = argv[3];
    if (argc > 4) cache = argv[4];
    else if (getenv("M2V_CACHE_DIR")) cache = getenv("M2V_CACHE_DIR");
    if (cache && cache[0]) {
        mkdir(cache, 0700);
        if (access(cache, W_OK | X_OK) != 0) {
            fprintf(stderr, "xm2v-server: cache %s not writable; keeping shaders in memory\n", cache);
            cache = "";
        }
    }
    const char *cache_label = (cache && cache[0]) ? cache : "(in-memory)";
    stats = getenv("XM2V_STATS") != 0;
    signal(SIGPIPE, SIG_IGN);
    if (stats) {
        pthread_t st;
        if (pthread_create(&st, 0, stats_thread, 0) == 0) pthread_detach(st);
    }
    bool is_unix = strncmp(argv[1], "unix:", 5) == 0;
    int ls = -1, one = 1;
    if (is_unix) {
        const char *path = argv[1] + 5;
        struct sockaddr_un su = { .sun_family = AF_UNIX };
        if (!path[0] || strlen(path) >= sizeof su.sun_path) { fprintf(stderr, "invalid unix socket path: %s\n", path); return 2; }
        ls = socket(AF_UNIX, SOCK_STREAM, 0);
        if (ls < 0) { perror("socket"); return 1; }
        unlink(path);
        strncpy(su.sun_path, path, sizeof su.sun_path - 1);
        if (bind(ls, (void *)&su, sizeof su) || chmod(path, 0600) || listen(ls, 64)) { perror("bind"); return 1; }
        fprintf(stderr, "xm2v-server: unix:%s, %s (cache %s, shared-device)\n", path, icd, cache_label);
    } else {
        char addr[64] = "127.0.0.1"; const char *port = argv[1], *colon = strrchr(argv[1], ':');
        if (colon) { snprintf(addr, sizeof addr, "%.*s", (int)(colon - argv[1]), argv[1]); port = colon + 1; }
        ls = socket(AF_INET, SOCK_STREAM, 0);
        if (ls < 0) { perror("socket"); return 1; }
        setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(atoi(port)) };
        if (inet_pton(AF_INET, addr, &sa.sin_addr) != 1) { fprintf(stderr, "%s is not an IPv4 address\n", addr); return 2; }
        if (bind(ls, (void *)&sa, sizeof sa) || listen(ls, 64)) { perror("bind"); return 1; }
        fprintf(stderr, "xm2v-server: %s port %s, %s (cache %s, shared-device)\n", addr, port, icd, cache_label);
    }
    for (;;) {
        int cfd = accept(ls, 0, 0);
        if (cfd < 0) continue;
        if (!is_unix) setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        int sz = 8 << 20;
        setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz);
        setsockopt(cfd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz);

        struct sv_conn *conn = calloc(1, sizeof *conn);
        if (!conn) { close(cfd); continue; }
        conn->id = __atomic_fetch_add(&g_next_conn_id, 1ULL, __ATOMIC_RELAXED);
        conn->fd = cfd;
        conn->refs = 1;
        conn->dmabuf_sock = -1;
        pthread_mutex_init(&conn->wr_mu, 0);
        pthread_mutex_init(&conn->buf_mu, 0);
        pthread_mutex_init(&conn->wait_mu, 0);
        pthread_mutex_init(&conn->dmabuf_mu, 0);
        pthread_cond_init(&conn->wait_cv, 0);
        conn_register(conn);

        pthread_t t;
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setstacksize(&a, 8 << 20);
        pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&t, &a, conn_thread, conn) != 0) {
            conn_unregister(conn);
            conn_unref(conn);
        }
        pthread_attr_destroy(&a);
    }
}
