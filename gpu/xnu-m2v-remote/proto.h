// SPDX-License-Identifier: GPL-2.0-or-later
// libxnu_m2v's C interface (xnu_m2v.h) over a byte stream.
//
// A call is a message: struct xr_hdr, then its arguments in 8-byte slots (a handle is the id the caller gave the object
// when it made it, so making an object needs no answer), strings and structures padded to 8 bytes, and for some a raw
// tail. A message with req != 0 is answered: struct xr_ans with the same req, then the answer's bytes. The server also
// sends answers nobody asked for: req == XR_CALLBACK, a shared event's notification (token, value).
#ifndef XR_PROTO_H
#define XR_PROTO_H
#include <stdint.h>
#include "gen_ops.h"
struct xr_hdr { uint32_t op; uint32_t pad; uint64_t len; uint64_t req; };	// len: the bytes after the header
struct xr_ans { uint64_t req; uint64_t len; };
#define XR_CALLBACK (~0ull)
#define XR_PAGE 4096ull	// the unit a buffer's changes are found and sent in
#define XR_VERSION 12
#define XR_MAX_MSG ((4ull << 30) + (1 << 20))	// a buffer's first contents are one message, and a buffer is 4 GB at most
// A page's fingerprint: what changed since it was last sent is found by comparing these.
static inline uint64_t xr_hash(const uint8_t *p, uint64_t n) {
    uint64_t h0 = 0x9e3779b97f4a7c15ull, h1 = 0xc2b2ae3d27d4eb4full, h2 = 0x165667b19e3779f9ull, h3 = 0x27d4eb2f165667c5ull, v[4];
    while (n >= 32) {
        __builtin_memcpy(v, p, 32);
        h0 = (h0 ^ v[0]) * 0x9fb21c651e98df25ull; h0 ^= h0 >> 29;
        h1 = (h1 ^ v[1]) * 0x9fb21c651e98df25ull; h1 ^= h1 >> 29;
        h2 = (h2 ^ v[2]) * 0x9fb21c651e98df25ull; h2 ^= h2 >> 29;
        h3 = (h3 ^ v[3]) * 0x9fb21c651e98df25ull; h3 ^= h3 >> 29;
        p += 32; n -= 32;
    }
    while (n) { h0 = (h0 ^ *p++) * 0x100000001b3ull; n--; }
    h0 ^= h1 * 3 + (h2 << 7 | h2 >> 57) + (h3 << 19 | h3 >> 45);
    h0 ^= h0 >> 32; h0 *= 0xd6e8feb86659fd93ull; h0 ^= h0 >> 32;
    return h0;
}

// A region of a texture in the caller's memory: `rows` rows of `rowlen` bytes, `stride` apart, in each of `d` images
// `image` apart; the caller need have no more than up to the last row's end. On the wire the rows go packed
// (`packed` bytes). rowlen 0: the format's bytes are not known, and the region is taken to fill bytes_per_row * height
// (or bytes_per_image) * depth bytes, as the bridge takes its slice. `mem`: the bytes the bridge is handed.
struct xr_lay { uint64_t rowlen, rows, d, stride, image, packed, mem; };
static inline bool xr_layout(struct xr_lay *L, uint64_t bpr, uint64_t bpi, uint64_t h, uint64_t d, uint64_t rowlen, uint64_t rows) {
    const uint64_t lim = 1ull << 31;
    if (!h) h = 1;
    if (!d) d = 1;
    if (bpr > lim || bpi > lim || h > lim || d > lim || rowlen > lim || rows > lim) return false;
    uint64_t old = bpi ? bpi : bpr * h;
    if (old > lim || (old *= d) > lim) return false;
    L->d = d; L->rowlen = rowlen; L->rows = rowlen ? rows : 0; L->stride = bpr; L->image = bpi; L->packed = L->mem = old;
    if (!rowlen) return true;
    if (!rows || rows > h) return false;
    if (!bpr) L->stride = rowlen;
    if (rowlen > L->stride) return false;
    uint64_t one = (rows - 1) * L->stride + rowlen;
    if (!bpi) L->image = L->stride * rows;
    if (one > L->image || L->image > lim || L->image * d > lim) return false;
    L->packed = rowlen * rows * d;
    if (L->image * d > L->mem) L->mem = L->image * d;
    return true;
}
// The caller's memory is the packed form itself.
static inline bool xr_lay_dense(const struct xr_lay *L) { return !L->rowlen || (L->stride == L->rowlen && L->image == L->stride * L->rows); }
// The rows out of memory laid out as L (which may be `packed` itself), and back into it.
static inline void xr_lay_pack(const struct xr_lay *L, uint8_t *packed, const uint8_t *mem) {
    for (uint64_t z = 0; z < L->d; z++) for (uint64_t r = 0; r < L->rows; r++)
        __builtin_memmove(packed + (z * L->rows + r) * L->rowlen, mem + z * L->image + r * L->stride, L->rowlen);
}
static inline void xr_lay_unpack(const struct xr_lay *L, uint8_t *mem, const uint8_t *packed) {
    for (uint64_t z = 0; z < L->d; z++) for (uint64_t r = 0; r < L->rows; r++)
        __builtin_memcpy(mem + z * L->image + r * L->stride, packed + (z * L->rows + r) * L->rowlen, L->rowlen);
}
// n bytes at `off` of the packed form into memory laid out as L.
static inline void xr_lay_put(const struct xr_lay *L, uint8_t *mem, uint64_t off, const uint8_t *src, uint64_t n) {
    while (n) {
        uint64_t row = off / L->rowlen, in = off % L->rowlen, k = L->rowlen - in < n ? L->rowlen - in : n;
        __builtin_memcpy(mem + row / L->rows * L->image + row % L->rows * L->stride + in, src, k);
        off += k; src += k; n -= k;
    }
}
#endif
