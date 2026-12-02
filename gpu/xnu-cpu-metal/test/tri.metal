// SPDX-License-Identifier: GPL-2.0-or-later
#include <metal_stdlib>
using namespace metal;

struct VOut {
    float4 pos [[position]];
    float4 color;
};

vertex VOut tri_vertex(uint vid [[vertex_id]]) {
    const float2 pos[3] = {
        float2(-0.8, -0.8),
        float2( 0.8, -0.8),
        float2( 0.0,  0.8),
    };
    VOut o;
    o.pos = float4(pos[vid], 0.0, 1.0);
    o.color = float4(1.0, 0.2, 0.0, 1.0); // bright orange-red
    return o;
}

fragment float4 tri_fragment(VOut in [[stage_in]]) {
    return in.color;
}

// The same triangle in green, for a draw that must win or lose against the orange one
fragment float4 tri_fragment_green(VOut in [[stage_in]]) {
    return float4(0.0, 1.0, 0.0, 1.0);
}

// One thread per element of a grid of one axis: the thread's position in the grid, written where it is
kernel void fill_index(uint idx [[thread_position_in_grid]], device uint *out [[buffer(0)]]) {
    out[idx] = idx * 2 + 1;
}

// The triangle in what one texture holds at its middle
fragment float4 tri_fragment_texture(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    return t.sample(s, float2(0.5, 0.5));
}

// A texture and its sampler, kept together by address
struct TextureEnv {
    thread texture2d<float> *texture;
    thread sampler *sampler;
};

// The triangle in the sum of two textures, each taken from an array of such pairs at a run-time index
fragment float4 tri_fragment_pairs(VOut in [[stage_in]],
                                   texture2d<float> t0 [[texture(0)]], sampler s0 [[sampler(0)]],
                                   texture2d<float> t1 [[texture(1)]], sampler s1 [[sampler(1)]]) {
    TextureEnv env[2];
    env[0].texture = &t0; env[0].sampler = &s0;
    env[1].texture = &t1; env[1].sampler = &s1;
    float4 c = float4(0.0);
    for (int i = 1; i < 3; ++i) {
        volatile bool progress = true;
        if (c.x > 255.0) { c.x = 255.0; break; }
        c += env[i - 1].texture->sample(*env[i - 1].sampler, float2(0.5, 0.5));
    }
    return c;
}
