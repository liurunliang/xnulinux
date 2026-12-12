// SPDX-License-Identifier: GPL-2.0-or-later
// What a caller of libxnu_m2v may do that the remote one got wrong (the real library passes all of it):
//   t3 LOADER ICD t2.metallib [SERVER_PID]
// 1. a status asked before the wait: the buffer the GPU wrote is still read
// 2. a read-back of part of a texture's rows changes those bytes and no others; a compressed upload reads its blocks only
// 3. a command buffer made right after another was released is its own (not done before its commit)
// 4. a texture is unbound with a null handle (the server's log must not say "is not an object")
// 5. with SERVER_PID: the renderer dies, and a committed command buffer's status becomes an error
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "xnu_m2v.h"
static int fails;
#define CK(x) do { if (!(x)) { fprintf(stderr, "FAILED: %s: %s\n", #x, xm2v_last_error()); return 1; } } while (0)
#define EXPECT(x, ...) do { if (!(x)) { fails++; printf("WRONG: %s: ", #x); printf(__VA_ARGS__); printf("\n"); } else printf("ok: %s\n", #x); } while (0)
static sigjmp_buf fault_to;
static void fault(int sig) { (void)sig; siglongjmp(fault_to, 1); }
// X, or "WRONG" when it reaches into memory that is not the caller's
#define GUARDED(what, X) do { if (sigsetjmp(fault_to, 1)) { fails++; printf("WRONG: %s: the call read or wrote past the caller's memory\n", what); } else { X; } } while (0)
static void ms(int n) { struct timespec t = { n / 1000, (n % 1000) * 1000000l }; nanosleep(&t, 0); }

int main(int argc, char **argv) {
    setvbuf(stdout, 0, _IONBF, 0); signal(SIGSEGV, fault); signal(SIGBUS, fault);
    Xm2vDevice *dev = xm2v_device_open(argv[1], argv[2], "/tmp/m2v-cache"); CK(dev);
    FILE *f = fopen(argv[3], "rb"); CK(f); static unsigned char lb[1 << 20]; size_t ln = fread(lb, 1, sizeof lb, f); fclose(f);
    Xm2vLibrary *lib = xm2v_library_new_with_data(dev, lb, ln); CK(lib);
    Xm2vQueue *q = xm2v_queue_new(dev); CK(q);
    enum { N = 100000 };
    Xm2vFunction *kf = xm2v_library_new_function(lib, "vecadd"); CK(kf);
    Xm2vComputePipeline *cp = xm2v_compute_pipeline_new(dev, kf); CK(cp);
    Xm2vBuffer *a = xm2v_buffer_new(dev, N * 4, 0, 0), *b = xm2v_buffer_new(dev, N * 4, 0, 0), *o = xm2v_buffer_new(dev, N * 4, 0, 0); CK(a && b && o);
    float *pa = xm2v_buffer_contents(a), *pb = xm2v_buffer_contents(b), *po = xm2v_buffer_contents(o);
    for (int i = 0; i < N; i++) { pa[i] = i; pb[i] = 2 * i; }
#define COMPUTE(cb) do { \
        Xm2vComputeEncoder *e_ = xm2v_compute_encoder_new(cb); CK(e_); CK(xm2v_compute_encoder_set_pipeline(e_, cp)); \
        CK(xm2v_compute_encoder_set_buffer(e_, a, 0, 0)); CK(xm2v_compute_encoder_set_buffer(e_, b, 0, 1)); CK(xm2v_compute_encoder_set_buffer(e_, o, 0, 2)); \
        CK(xm2v_compute_encoder_dispatch_threads(e_, N, 1, 1, 64, 1, 1)); CK(xm2v_compute_encoder_end(e_)); } while (0)

    // 1. status, then wait
    {
        Xm2vCommandBuffer *cb = xm2v_command_buffer_new(q); CK(cb);
        COMPUTE(cb);
        CK(xm2v_command_buffer_commit(cb));
        uint32_t st = 0;
        for (int i = 0; i < 300 && (st = xm2v_command_buffer_status(cb)) < 4; i++) ms(10);
        EXPECT(st == 4, "status after 3 s of asking: %u", st);
        EXPECT(xm2v_command_buffer_wait_until_completed(cb, 0), "the wait failed");
        int bad = 0; for (int i = 0; i < N; i++) if (po[i] != 3.0f * i) bad++;
        EXPECT(bad == 0, "after status then wait, %d of %d sums are not there (out[1]=%g, wanted 3)", bad, N, po[1]);
        xm2v_command_buffer_release(cb);
    }

    // 3. a new command buffer right after a release, with a status of the old one on its way
    {
        Xm2vCommandBuffer *cb = xm2v_command_buffer_new(q); CK(cb);
        COMPUTE(cb);
        CK(xm2v_command_buffer_commit(cb));
        xm2v_command_buffer_status(cb);
        xm2v_command_buffer_release(cb);
        Xm2vCommandBuffer *cb2 = xm2v_command_buffer_new(q); CK(cb2);
        ms(300);
        uint32_t st = xm2v_command_buffer_status(cb2);
        EXPECT(st == 0, "a command buffer that was never committed has status %u", st);
        pa[1] = 10;
        COMPUTE(cb2);
        CK(xm2v_command_buffer_commit(cb2));
        EXPECT(xm2v_command_buffer_wait_until_completed(cb2, 0), "the wait failed");
        EXPECT(po[1] == 12, "the new command buffer's result: out[1]=%g, wanted 12", po[1]);
        xm2v_command_buffer_release(cb2);
    }

    // 2. part of a texture's rows
    enum { W = 256, H = 256 };
    Xm2vFunction *vs = xm2v_library_new_function(lib, "vb_vertex"), *fs = xm2v_library_new_function(lib, "vb_fragment"); CK(vs && fs);
    Xm2vVertexAttribute at[2] = { { 0, 29, 0, 1 }, { 1, 30, 8, 1 } };
    Xm2vVertexLayout lay[1] = { { 1, 20, 1, 1, false } };
    Xm2vRenderPipelineDesc pd; memset(&pd, 0, sizeof pd);
    pd.vertex_function = vs; pd.fragment_function = fs; pd.color_attachment_count = 1;
    pd.color_attachments[0].pixel_format = 80; pd.color_attachments[0].write_mask = 15; pd.sample_count = 1; pd.rasterization_enabled = true;
    pd.vertex_attributes = at; pd.vertex_attribute_count = 2; pd.vertex_layouts = lay; pd.vertex_layout_count = 1;
    Xm2vRenderPipeline *pso = xm2v_render_pipeline_new(dev, &pd); CK(pso);
    Xm2vTextureDesc td = { 2, 80, W, H, 1, 1, 1, 1, 16, 5, XM2V_SWIZZLE_DEFAULT };
    Xm2vTexture *target = xm2v_texture_new(dev, &td); CK(target);
    Xm2vTextureDesc sd = { 2, 80, 4, 4, 1, 1, 1, 1, 16, 1, XM2V_SWIZZLE_DEFAULT };
    Xm2vTexture *src = xm2v_texture_new(dev, &sd); CK(src);
    unsigned char texel[4 * 4 * 4]; for (int i = 0; i < 16; i++) { texel[i * 4] = 64; texel[i * 4 + 1] = 0; texel[i * 4 + 2] = 0; texel[i * 4 + 3] = 0; }
    CK(xm2v_texture_replace_region(src, 0, 0, 0, 4, 4, 1, 0, 0, texel, 16, 0));
    Xm2vSamplerDesc smd; memset(&smd, 0, sizeof smd); smd.max_anisotropy = 1; smd.lod_max_clamp = 1000; smd.normalized_coordinates = true;
    Xm2vSampler *samp = xm2v_sampler_new(dev, &smd); CK(samp);
    Xm2vBuffer *vb = xm2v_buffer_new(dev, 3 * 20, 0, 0), *ub = xm2v_buffer_new(dev, 16, 0, 0); CK(vb && ub);
    float verts[15] = { -1, -1, 1, 1, 1,   3, -1, 1, 1, 1,   -1, 3, 1, 1, 1 };
    memcpy(xm2v_buffer_contents(vb), verts, sizeof verts);
    float *tint = xm2v_buffer_contents(ub); tint[0] = 0.5f; tint[1] = 0; tint[2] = 0; tint[3] = 1;
    {
        Xm2vCommandBuffer *cb = xm2v_command_buffer_new(q); CK(cb);
        Xm2vRenderPassDesc rp; memset(&rp, 0, sizeof rp);
        rp.color_attachment_count = 1; rp.color_attachments[0].at.texture = target; rp.color_attachments[0].at.load_action = 2; rp.color_attachments[0].at.store_action = 1;
        Xm2vRenderEncoder *e = xm2v_render_encoder_new(cb, &rp); CK(e);
        CK(xm2v_render_encoder_set_pipeline(e, pso)); CK(xm2v_render_encoder_set_viewport(e, 0, 0, W, H, 0, 1));
        CK(xm2v_render_encoder_set_vertex_buffer(e, vb, 0, 1)); CK(xm2v_render_encoder_set_fragment_buffer(e, ub, 0, 0));
        // 4. bound, unbound with a null handle, bound again
        CK(xm2v_render_encoder_set_fragment_texture(e, src, 0));
        CK(xm2v_render_encoder_set_fragment_texture(e, 0, 0));
        CK(xm2v_render_encoder_set_fragment_texture(e, src, 0)); CK(xm2v_render_encoder_set_fragment_sampler(e, samp, 0));
        CK(xm2v_render_encoder_draw_primitives(e, 3, 0, 3, 1, 0));
        CK(xm2v_render_encoder_end(e)); CK(xm2v_command_buffer_commit(cb));
        CK(xm2v_command_buffer_wait_until_completed(cb, 0));
        xm2v_command_buffer_release(cb);
    }
    // 16 pixels of each of `rows` rows into rows 1024 bytes apart: 64 bytes a row are the texture's, the rest stays
    for (int rows = 8; rows <= 120; rows += 112) {
        enum { BPR = 1024, RW = 16 };
        size_t need = (size_t)(rows - 1) * BPR + RW * 4, all = 128 * 1024;
        unsigned char *m = mmap(0, all + 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); CK(m != MAP_FAILED);
        memset(m, 0x77, all);
        CK(xm2v_texture_get_bytes(target, m, BPR, 0, 8, 8, 0, RW, rows, 1, 0, 0));
        size_t outside = 0, inside_wrong = 0;
        for (size_t i = 0; i < all; i++) {
            int in = i < need && i % BPR < RW * 4;
            if (!in && m[i] != 0x77) outside++;
            if (in && i % 4 == 0 && !(abs(m[i] - 64) <= 2 && m[i + 1] == 0 && abs(m[i + 2] - 128) <= 2)) inside_wrong++;
        }
        EXPECT(outside == 0, "%d rows: %zu bytes outside the rows read were changed", rows, outside);
        EXPECT(inside_wrong == 0, "%d rows: %zu pixels of the rows read are not the texture's (first bgra %d %d %d %d)", rows, inside_wrong, m[0], m[1], m[2], m[3]);
        // the same rows into memory that ends with the last pixel
        unsigned char *e = m + all - need; memset(m, 0x77, all); mprotect(m + all, 4096, PROT_NONE);
        GUARDED("rows into memory that ends with them", CK(xm2v_texture_get_bytes(target, e, BPR, 0, 8, 8, 0, RW, rows, 1, 0, 0)));
        EXPECT(abs(e[need - 4] - 64) <= 2 && abs(e[need - 2] - 128) <= 2, "%d rows into memory that ends with them: last pixel bgr %d %d %d", rows, e[need - 4], e[need - 3], e[need - 2]);
        munmap(m, all + 4096);
    }
    // a BC1 texture's 16 rows of 16 blocks (8 bytes each) from memory that ends with the last block
    {
        Xm2vTextureDesc cd = { 2, 130, 64, 64, 1, 1, 1, 1, 16, 1, XM2V_SWIZZLE_DEFAULT };
        Xm2vTexture *ct = xm2v_texture_new(dev, &cd); CK(ct);
        size_t len = 16 * 16 * 8, all = 16384;
        unsigned char *m = mmap(0, all + 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); CK(m != MAP_FAILED);
        mprotect(m + all, 4096, PROT_NONE);
        unsigned char *blocks = m + all - len;
        for (size_t i = 0; i < len; i += 8) { blocks[i] = 0x1f; blocks[i + 1] = 0; blocks[i + 2] = 0x1f; blocks[i + 3] = 0; memset(blocks + i + 4, 0, 4); }	// blue
        GUARDED("a BC1 upload from memory that ends with its blocks", EXPECT(xm2v_texture_replace_region(ct, 0, 0, 0, 64, 64, 1, 0, 0, blocks, 16 * 8, 0), "the upload of a BC1 texture: %s", xm2v_last_error()));
        memset(blocks, 0, len);
        volatile bool got = false;
        GUARDED("a BC1 read into memory that ends with its blocks", got = xm2v_texture_get_bytes(ct, blocks, 16 * 8, 0, 0, 0, 0, 64, 64, 1, 0, 0));
        EXPECT(got && blocks[0] == 0x1f && blocks[len - 8] == 0x1f, "the BC1 blocks read back: %d, first bytes %02x %02x, last block %02x", got, blocks[0], blocks[1], blocks[len - 8]);
        munmap(m, all + 4096);
        xm2v_texture_release(ct);
    }

    // 4b. an invalid texture creation (unknown pixel format) fails either immediately (local) or when used by a command buffer (remote async)
    {
        Xm2vTextureDesc bad = { 2, 999999, 16, 16, 1, 1, 1, 1, 16, 5, XM2V_SWIZZLE_DEFAULT };
        Xm2vTexture *bt = xm2v_texture_new(dev, &bad);
        if (bt) {
            Xm2vCommandBuffer *cb = xm2v_command_buffer_new(q); CK(cb);
            Xm2vRenderPassDesc rp; memset(&rp, 0, sizeof rp);
            rp.color_attachment_count = 1; rp.color_attachments[0].at.texture = bt;
            rp.color_attachments[0].at.load_action = 2; rp.color_attachments[0].at.store_action = 1;
            Xm2vRenderEncoder *e = xm2v_render_encoder_new(cb, &rp);
            if (e) xm2v_render_encoder_end(e);
            xm2v_command_buffer_commit(cb);
            bool wok = xm2v_command_buffer_wait_until_completed(cb, 0);
            uint32_t st = xm2v_command_buffer_status(cb);
            char ebuf[256] = {0};
            size_t elen = xm2v_command_buffer_error(cb, ebuf, sizeof ebuf);
            EXPECT(!wok && st == 5 && elen > 0, "async failed texture in render pass: wok=%d st=%u err='%s'", wok, st, ebuf);
            xm2v_command_buffer_release(cb);
            xm2v_texture_release(bt);
        } else {
            EXPECT(bt == 0, "local sync failed texture returned NULL");
        }
    }

    // 5. the renderer dies
    if (argc > 4) {
        Xm2vCommandBuffer *cb = xm2v_command_buffer_new(q); CK(cb);
        COMPUTE(cb);
        CK(xm2v_command_buffer_commit(cb));
        kill(atoi(argv[4]), SIGKILL); if (system("pkill -9 -f xm2v-server.t3")) {}
        uint32_t st = 0;
        for (int i = 0; i < 300 && ((st = xm2v_command_buffer_status(cb)) == 2 || st == 3); i++) ms(10);
        EXPECT(st == 5 || st == 4, "3 s after the renderer died a committed command buffer's status is %u", st);
        Xm2vCommandBuffer *cb2 = xm2v_command_buffer_new(q);
        if (cb2) {
            xm2v_command_buffer_commit(cb2);
            for (int i = 0; i < 100 && ((st = xm2v_command_buffer_status(cb2)) == 2 || st == 3); i++) ms(10);
            EXPECT(st == 5, "one committed after the renderer died: status %u", st);
        }
    }
    printf(fails ? "%d WRONG\n" : "all as expected\n", fails);
    return fails != 0;
}
