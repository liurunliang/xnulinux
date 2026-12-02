// SPDX-License-Identifier: GPL-2.0-or-later
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <CoreImage/CoreImage.h>
#import <objc/runtime.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include <fcntl.h>
#include <sandbox.h>

@interface NSObject (XnuCpuMetalPlugin)
- (id)initWithAcceleratorPort:(unsigned)port;
@end

static int run_render_pass_test(id<MTLDevice> dev, NSString *triMetallibPath) {
    printf("\n=== [Test A] Render Pass (clear blue + orange triangle -> 64x64 RGBA8) ===\n");
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:triMetallibPath] error:&err];
    if (!lib) {
        fprintf(stderr, "Render: newLibraryWithURL failed: %s\n", err.localizedDescription.UTF8String);
        return 1;
    }
    id<MTLFunction> vfn = [lib newFunctionWithName:@"tri_vertex"];
    id<MTLFunction> ffn = [lib newFunctionWithName:@"tri_fragment"];
    if (!vfn || !ffn) {
        fprintf(stderr, "Render: missing vertex/fragment function\n");
        return 1;
    }

    MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
    rpd.vertexFunction = vfn;
    rpd.fragmentFunction = ffn;
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!pso) {
        fprintf(stderr, "Render: newRenderPipelineState failed: %s\n", err.localizedDescription.UTF8String);
        return 1;
    }

    const NSUInteger W = 64, H = 64;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [dev newTextureWithDescriptor:td];
    id<MTLBuffer> readback = [dev newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared];
    if (!target || !readback) {
        fprintf(stderr, "Render: texture or readback buffer alloc failed\n");
        return 1;
    }

    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 1.0, 1.0);

    id<MTLCommandQueue> q = [dev newCommandQueue];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> renc = [cb renderCommandEncoderWithDescriptor:pass];
    [renc setRenderPipelineState:pso];
    [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [renc endEncoding];

    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:target sourceSlice:0 sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
                 toBuffer:readback destinationOffset:0 destinationBytesPerRow:W * 4 destinationBytesPerImage:W * H * 4];
    [blit endEncoding];

    [cb commit];
    [cb waitUntilCompleted];

    const uint8_t *px = (const uint8_t *)readback.contents;
    const uint8_t *center = px + (32 * W + 32) * 4;
    const uint8_t *corner = px + (2 * W + 2) * 4;
    int triPixels = 0, bluePixels = 0, otherPixels = 0;
    for (NSUInteger i = 0; i < W * H; i++) {
        const uint8_t *p = px + i * 4;
        if (p[0] > 240 && p[1] >= 45 && p[1] <= 57 && p[2] < 10 && p[3] == 255) triPixels++;
        else if (p[0] == 0 && p[1] == 0 && p[2] == 255 && p[3] == 255) bluePixels++;
        else otherPixels++;
    }
    printf("Render pass status=%lu: center=(%u,%u,%u,%u) corner=(%u,%u,%u,%u) triPx=%d bluePx=%d otherPx=%d\n",
           (unsigned long)cb.status,
           center[0], center[1], center[2], center[3],
           corner[0], corner[1], corner[2], corner[3],
           triPixels, bluePixels, otherPixels);

    bool ok = (cb.status == MTLCommandBufferStatusCompleted) &&
              (center[0] > 240 && center[2] < 10) &&
              (corner[0] == 0 && corner[2] == 255) &&
              (triPixels > 800 && bluePixels > 2000 && otherPixels == 0);
    printf("Render pass verdict: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

static bool render_ci_blur(id<MTLDevice> dev, const uint8_t *srcBytes, size_t W, size_t H, uint8_t *outBytes) {
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    NSData *srcData = [NSData dataWithBytes:srcBytes length:W * H * 4];
    CIImage *input = [CIImage imageWithBitmapData:srcData
                                      bytesPerRow:W * 4
                                             size:CGSizeMake(W, H)
                                           format:kCIFormatRGBA8
                                       colorSpace:cs];
    CIFilter *blur = [CIFilter filterWithName:@"CIGaussianBlur"];
    [blur setValue:input forKey:kCIInputImageKey];
    [blur setValue:@(4.0) forKey:kCIInputRadiusKey];
    CIImage *output = blur.outputImage;

    NSDictionary *opts = @{
        kCIContextWorkingFormat: @(kCIFormatRGBAh),
        kCIContextCacheIntermediates: @NO,
    };
    CIContext *ctx = [CIContext contextWithMTLDevice:dev options:opts];
    if (!ctx || !output) {
        CGColorSpaceRelease(cs);
        return false;
    }

    memset(outBytes, 0x55, W * H * 4);
    NSError *err = nil;
    CIRenderDestination *dest = [[CIRenderDestination alloc] initWithBitmapData:outBytes
                                                                          width:W
                                                                         height:H
                                                                    bytesPerRow:W * 4
                                                                         format:kCIFormatRGBA8];
    dest.colorSpace = cs;
    CIRenderTask *task = [ctx startTaskToRender:output
                                       fromRect:CGRectMake(0, 0, W, H)
                                  toDestination:dest
                                        atPoint:CGPointZero
                                          error:&err];
    bool ok = false;
    if (!task) {
        fprintf(stderr, "CoreImage(%s) startTaskToRender failed: %s\n",
                dev.name.UTF8String, err.localizedDescription.UTF8String ?: "(nil)");
    } else {
        CIRenderInfo *info = [task waitUntilCompletedAndReturnError:&err];
        if (!info) {
            fprintf(stderr, "CoreImage(%s) waitUntilCompleted failed: %s\n",
                    dev.name.UTF8String, err.localizedDescription.UTF8String ?: "(nil)");
        } else {
            ok = true;
        }
    }
    CGColorSpaceRelease(cs);
    return ok;
}

static int run_coreimage_blur_test(id<MTLDevice> cpuDev) {
    printf("\n=== [Test B] CoreImage CIContext(mtlDevice:) + CIGaussianBlur (CPU Metal vs Native GPU) ===\n");
    const size_t W = 64, H = 64;
    uint8_t srcBytes[W * H * 4];
    memset(srcBytes, 0, sizeof(srcBytes));
    // White 16x16 square in center [24..40), alpha=255 everywhere
    for (size_t y = 0; y < H; y++) {
        for (size_t x = 0; x < W; x++) {
            uint8_t *p = srcBytes + (y * W + x) * 4;
            bool inside = (x >= 24 && x < 40 && y >= 24 && y < 40);
            p[0] = inside ? 255 : 0;
            p[1] = inside ? 255 : 0;
            p[2] = inside ? 255 : 0;
            p[3] = 255;
        }
    }

    uint8_t cpuOut[W * H * 4];
    uint8_t gpuOut[W * H * 4];

    if (!render_ci_blur(cpuDev, srcBytes, W, H, cpuOut)) {
        printf("CoreImage CIGaussianBlur verdict: FAIL (CPU Metal render failed)\n");
        return 1;
    }

    id<MTLDevice> nativeDev = MTLCreateSystemDefaultDevice();
    if (!nativeDev || !render_ci_blur(nativeDev, srcBytes, W, H, gpuOut)) {
        printf("CoreImage CIGaussianBlur verdict: FAIL (Native GPU reference render failed)\n");
        return 1;
    }

    int maxErr = 0;
    double sumErr = 0.0;
    size_t nonZeroDiff = 0;
    for (size_t i = 0; i < W * H * 4; i++) {
        int d = abs((int)cpuOut[i] - (int)gpuOut[i]);
        if (d > maxErr) maxErr = d;
        if (d > 0) nonZeroDiff++;
        sumErr += (double)d;
    }
    double meanErr = sumErr / (double)(W * H * 4);

    const uint8_t *cc = cpuOut + (32 * W + 32) * 4;
    const uint8_t *ce = cpuOut + (22 * W + 32) * 4;
    const uint8_t *co = cpuOut + (2 * W + 2) * 4;
    const uint8_t *gc = gpuOut + (32 * W + 32) * 4;
    const uint8_t *ge = gpuOut + (22 * W + 32) * 4;
    const uint8_t *go = gpuOut + (2 * W + 2) * 4;

    printf("CPU Metal (%s): center=(%u,%u,%u,%u) edge_2px_out=(%u,%u,%u,%u) corner=(%u,%u,%u,%u)\n",
           cpuDev.name.UTF8String,
           cc[0], cc[1], cc[2], cc[3], ce[0], ce[1], ce[2], ce[3], co[0], co[1], co[2], co[3]);
    printf("Native GPU (%s): center=(%u,%u,%u,%u) edge_2px_out=(%u,%u,%u,%u) corner=(%u,%u,%u,%u)\n",
           nativeDev.name.UTF8String,
           gc[0], gc[1], gc[2], gc[3], ge[0], ge[1], ge[2], ge[3], go[0], go[1], go[2], go[3]);
    printf("Pixel diff (64x64x4=%zu channels): maxErr=%d, meanErr=%.4f, nonZeroDiff=%zu\n",
           W * H * 4, maxErr, meanErr, nonZeroDiff);

    bool ok = (cc[0] > 180) && (ce[0] > 20 && ce[0] < cc[0]) && (co[0] < 10) && (maxErr <= 20) && (meanErr < 4.0);
    printf("CoreImage CIGaussianBlur verdict: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

// What a browser's GPU process asks of the device (ANGLE, Dawn and Skia Graphite over Metal), each read back
static int run_browser_pass_test(id<MTLDevice> dev, NSString *triMetallibPath) {
    printf("\n=== [Test C] What a browser's GPU process asks ===\n");
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:triMetallibPath] error:&err];
    id<MTLFunction> vfn = [lib newFunctionWithName:@"tri_vertex"];
    id<MTLFunction> orange = [lib newFunctionWithName:@"tri_fragment"];
    id<MTLFunction> green = [lib newFunctionWithName:@"tri_fragment_green"];
    id<MTLFunction> kernel = [lib newFunctionWithName:@"fill_index"];
    if (!vfn || !orange || !green || !kernel) { fprintf(stderr, "C: a function is missing from the library\n"); return 1; }
    const NSUInteger W = 64, H = 64;
    id<MTLCommandQueue> q = [dev newCommandQueue];
    int failed = 0;
    #define CHECK(cond, ...) do { if (!(cond)) { failed++; printf("  FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

    auto texture = [&](MTLPixelFormat f, NSUInteger samples, MTLTextureUsage usage) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:W height:H mipmapped:NO];
        td.usage = usage;
        td.storageMode = MTLStorageModePrivate;
        if (samples > 1) { td.textureType = MTLTextureType2DMultisample; td.sampleCount = samples; }
        return [dev newTextureWithDescriptor:td];
    };
    auto pipeline = [&](id<MTLFunction> frag, NSUInteger samples) {
        MTLRenderPipelineDescriptor *d = [[MTLRenderPipelineDescriptor alloc] init];
        d.vertexFunction = vfn;
        d.fragmentFunction = frag;
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        d.rasterSampleCount = samples;
        NSError *e = nil;
        id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:d error:&e];
        if (!p) fprintf(stderr, "C: pipeline: %s\n", e.localizedDescription.UTF8String);
        return p;
    };
    // The texels of `t`, through a copy with options to a buffer
    auto read = [&](id<MTLTexture> t) {
        id<MTLBuffer> b = [dev newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
                     toBuffer:b destinationOffset:0 destinationBytesPerRow:W * 4 destinationBytesPerImage:W * H * 4
                      options:MTLBlitOptionNone];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        return b;
    };
    auto at = [&](id<MTLBuffer> b, NSUInteger x, NSUInteger y) { return (const uint8_t *)b.contents + (y * W + x) * 4; };
    auto isOrange = [](const uint8_t *p) { return p[0] > 240 && p[1] >= 45 && p[1] <= 57 && p[2] < 10; };
    auto isGreen = [](const uint8_t *p) { return p[0] < 10 && p[1] > 240 && p[2] < 10; };
    auto isBlue = [](const uint8_t *p) { return p[0] == 0 && p[1] == 0 && p[2] == 255; };
    auto pass = [&](id<MTLTexture> color, id<MTLTexture> resolve, MTLStoreAction store, id<MTLTexture> depth) {
        MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
        d.colorAttachments[0].texture = color;
        d.colorAttachments[0].resolveTexture = resolve;
        d.colorAttachments[0].loadAction = MTLLoadActionClear;
        d.colorAttachments[0].storeAction = store;
        d.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 1.0, 1.0);
        if (depth) {
            d.depthAttachment.texture = depth;
            d.depthAttachment.loadAction = MTLLoadActionClear;
            d.depthAttachment.storeAction = MTLStoreActionDontCare;
            d.depthAttachment.clearDepth = 1.0;
        }
        return d;
    };
    const MTLTextureUsage kTarget = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;

    // 1. The sample counts: the device's own answer, and four samples resolved into a texture
    CHECK([dev supportsTextureSampleCount:1], "supportsTextureSampleCount:1 is NO");
    CHECK(![dev supportsTextureSampleCount:3], "supportsTextureSampleCount:3 is YES");
    if ([dev supportsTextureSampleCount:4]) {
        id<MTLTexture> ms = texture(MTLPixelFormatRGBA8Unorm, 4, MTLTextureUsageRenderTarget);
        id<MTLTexture> resolved = texture(MTLPixelFormatRGBA8Unorm, 1, kTarget);
        id<MTLRenderPipelineState> p4 = pipeline(orange, 4);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass(ms, resolved, MTLStoreActionMultisampleResolve, nil)];
        [enc setRenderPipelineState:p4];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        id<MTLBuffer> b = read(resolved);
        int partly = 0;   // texels on the triangle's edge hold some of both colours
        for (NSUInteger i = 0; i < W * H; i++) {
            const uint8_t *px = (const uint8_t *)b.contents + i * 4;
            if (px[0] > 20 && px[0] < 235 && px[2] > 20 && px[2] < 235) partly++;
        }
        CHECK(isOrange(at(b, 32, 32)), "resolve: the centre is (%u,%u,%u), not the triangle", at(b, 32, 32)[0], at(b, 32, 32)[1], at(b, 32, 32)[2]);
        CHECK(isBlue(at(b, 2, 2)), "resolve: the corner is (%u,%u,%u), not the clear colour", at(b, 2, 2)[0], at(b, 2, 2)[1], at(b, 2, 2)[2]);
        CHECK(partly > 20, "resolve: %d texels between the two colours (the edges are not resolved from samples)", partly);
        printf("  four samples resolved: %d edge texels between the colours\n", partly);
    } else {
        printf("  the device takes no 4-sample textures: the resolve is not run\n");
    }

    // 2. A store action left unknown by the descriptor and set by the encoder
    {
        id<MTLTexture> t = texture(MTLPixelFormatRGBA8Unorm, 1, kTarget);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass(t, nil, MTLStoreActionUnknown, nil)];
        [enc setRenderPipelineState:pipeline(orange, 1)];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setColorStoreAction:MTLStoreActionStore atIndex:0];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "store action set by the encoder: status %lu", (unsigned long)cb.status);
        CHECK(isOrange(at(read(t), 32, 32)), "store action set by the encoder: the triangle was not kept");
    }

    // 3. Depth bias: a second triangle at the same depth passes `greater` only with a bias
    for (int biased = 0; biased < 2; biased++) {
        id<MTLTexture> t = texture(MTLPixelFormatRGBA8Unorm, 1, kTarget);
        id<MTLTexture> depth = texture(MTLPixelFormatDepth16Unorm, 1, MTLTextureUsageRenderTarget);
        MTLDepthStencilDescriptor *dsd = [[MTLDepthStencilDescriptor alloc] init];
        dsd.depthCompareFunction = MTLCompareFunctionAlways;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> always = [dev newDepthStencilStateWithDescriptor:dsd];
        dsd.depthCompareFunction = MTLCompareFunctionGreater;
        id<MTLDepthStencilState> greater = [dev newDepthStencilStateWithDescriptor:dsd];
        auto withDepth = [&](id<MTLFunction> frag) {
            MTLRenderPipelineDescriptor *d = [[MTLRenderPipelineDescriptor alloc] init];
            d.vertexFunction = vfn;
            d.fragmentFunction = frag;
            d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            d.depthAttachmentPixelFormat = MTLPixelFormatDepth16Unorm;
            return [dev newRenderPipelineStateWithDescriptor:d error:nil];
        };
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass(t, nil, MTLStoreActionStore, depth)];
        [enc setDepthStencilState:always];
        [enc setRenderPipelineState:withDepth(orange)];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setDepthStencilState:greater];
        if (biased) [enc setDepthBias:16.0f slopeScale:0.0f clamp:0.0f];
        [enc setRenderPipelineState:withDepth(green)];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        const uint8_t *c = at(read(t), 32, 32);
        if (biased) CHECK(isGreen(c), "depth bias: the triangle pushed further did not pass, centre (%u,%u,%u)", c[0], c[1], c[2]);
        else CHECK(isOrange(c), "no depth bias: the second triangle at the same depth passed, centre (%u,%u,%u)", c[0], c[1], c[2]);
    }

    // 4. Lines for triangles: the outline, not the inside
    {
        id<MTLTexture> t = texture(MTLPixelFormatRGBA8Unorm, 1, kTarget);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass(t, nil, MTLStoreActionStore, nil)];
        [enc setRenderPipelineState:pipeline(orange, 1)];
        [enc setTriangleFillMode:MTLTriangleFillModeLines];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        id<MTLBuffer> b = read(t);
        int drawn = 0;
        for (NSUInteger i = 0; i < W * H; i++) if (isOrange((const uint8_t *)b.contents + i * 4)) drawn++;
        CHECK(isBlue(at(b, 32, 32)), "fill mode lines: the inside of the triangle was filled");
        CHECK(drawn > 60 && drawn < 600, "fill mode lines: %d texels drawn, not an outline", drawn);
    }

    // 5. A draw whose counts are in a buffer
    {
        id<MTLTexture> t = texture(MTLPixelFormatRGBA8Unorm, 1, kTarget);
        MTLDrawPrimitivesIndirectArguments args = {3, 1, 0, 0};
        id<MTLBuffer> indirect = [dev newBufferWithBytes:&args length:sizeof(args) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass(t, nil, MTLStoreActionStore, nil)];
        [enc setRenderPipelineState:pipeline(orange, 1)];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:indirect indirectBufferOffset:0];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(isOrange(at(read(t), 32, 32)), "indirect draw: no triangle");
    }

    // 6. The samples that passed, counted into the pass's visibility buffer
    {
        id<MTLTexture> t = texture(MTLPixelFormatRGBA8Unorm, 1, kTarget);
        id<MTLBuffer> counts = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        memset(counts.contents, 0, 16);
        MTLRenderPassDescriptor *d = pass(t, nil, MTLStoreActionStore, nil);
        d.visibilityResultBuffer = counts;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:d];
        [enc setRenderPipelineState:pipeline(orange, 1)];
        [enc setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:8];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        const uint64_t *n = (const uint64_t *)counts.contents;
        CHECK(n[0] == 0 && n[1] > 800 && n[1] < 2000, "visibility: %llu and %llu samples counted (the triangle is about 1350)",
              (unsigned long long)n[0], (unsigned long long)n[1]);
    }

    // 7. Copies: a buffer into a texture with options, and one whole texture into another
    {
        id<MTLBuffer> src = [dev newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared];
        uint8_t *bytes = (uint8_t *)src.contents;
        for (NSUInteger i = 0; i < W * H; i++) { bytes[i * 4] = (uint8_t)i; bytes[i * 4 + 1] = (uint8_t)(i >> 8); bytes[i * 4 + 2] = 0x5a; bytes[i * 4 + 3] = 0xff; }
        id<MTLTexture> a = texture(MTLPixelFormatRGBA8Unorm, 1, MTLTextureUsageShaderRead);
        id<MTLTexture> b = texture(MTLPixelFormatRGBA8Unorm, 1, MTLTextureUsageShaderRead);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:src sourceOffset:0 sourceBytesPerRow:W * 4 sourceBytesPerImage:W * H * 4 sourceSize:MTLSizeMake(W, H, 1)
                   toTexture:a destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0) options:MTLBlitOptionNone];
        [blit copyFromTexture:a toTexture:b];
        [blit optimizeContentsForGPUAccess:b];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(memcmp(read(b).contents, src.contents, W * H * 4) == 0, "copies: the texels that came back are not the bytes sent");
    }

    // 8. A kernel over a grid of one axis whose threadgroups do not divide it
    {
        id<MTLComputePipelineState> cp = [dev newComputePipelineStateWithFunction:kernel error:&err];
        if (!cp) { failed++; printf("  FAIL: compute pipeline: %s\n", err.localizedDescription.UTF8String); }
        else {
            const NSUInteger n = 100003;
            id<MTLBuffer> out = [dev newBufferWithLength:n * 4 options:MTLResourceStorageModeShared];
            memset(out.contents, 0, n * 4);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cp];
            [enc setBuffer:out offset:0 atIndex:0];
            [enc dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(cp.threadExecutionWidth, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            const uint32_t *v = (const uint32_t *)out.contents;
            NSUInteger wrong = 0, first = 0;
            for (NSUInteger i = 0; i < n; i++) if (v[i] != i * 2 + 1 && !wrong++) first = i;
            CHECK(wrong == 0, "kernel over %lu threads (%lu a threadgroup): %lu wrong, the first at %lu", (unsigned long)n,
                  (unsigned long)cp.threadExecutionWidth, (unsigned long)wrong, (unsigned long)first);
        }
    }
    // 9. Texels through the CPU: padded rows, and blocks of a compressed format
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        const NSUInteger pitch = 48, rows = 8, len = pitch * (rows - 1) + 8 * 4;   // 16 bytes of padding after each row but the last
        uint8_t *in = (uint8_t *)malloc(len), *out = (uint8_t *)malloc(len);
        for (NSUInteger i = 0; i < len; i++) in[i] = (uint8_t)(i * 7 + 1);
        memset(out, 0xee, len);
        [t replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 slice:0 withBytes:in bytesPerRow:pitch bytesPerImage:0];
        [t getBytes:out bytesPerRow:pitch bytesPerImage:0 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 slice:0];
        bool same = true;
        for (NSUInteger y = 0; y < rows; y++) same = same && !memcmp(in + y * pitch, out + y * pitch, 32);
        CHECK(same, "texels through the CPU: rows %lu bytes apart did not come back", (unsigned long)pitch);
        free(in); free(out);
        if ([dev supportsBCTextureCompression]) {
            MTLTextureDescriptor *bd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBC1_RGBA width:8 height:8 mipmapped:NO];
            id<MTLTexture> bc = [dev newTextureWithDescriptor:bd];
            uint8_t blocks[32], back[32];   // two rows of two blocks of eight bytes
            for (int i = 0; i < 32; i++) blocks[i] = (uint8_t)(i * 13 + 5);
            memset(back, 0, sizeof back);
            [bc replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 slice:0 withBytes:blocks bytesPerRow:16 bytesPerImage:0];
            [bc getBytes:back bytesPerRow:16 bytesPerImage:0 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 slice:0];
            CHECK(!memcmp(blocks, back, 32), "texels through the CPU: the blocks of a BC1 texture did not come back");
        } else {
            printf("  the device takes no BC textures: their blocks are not sent\n");
        }
    }

    // 11. Swizzled textures and views, and a texture and sampler taken from an array at a run-time index
    {
        id<MTLFunction> sample = [lib newFunctionWithName:@"tri_fragment_texture"];
        id<MTLFunction> pairs = [lib newFunctionWithName:@"tri_fragment_pairs"];
        CHECK(sample && pairs, "the texture functions are missing from the library");
        id<MTLSamplerState> nearest = [dev newSamplerStateWithDescriptor:[[MTLSamplerDescriptor alloc] init]];
        auto solid = [&](uint8_t r, uint8_t g, uint8_t b, uint8_t a, const MTLTextureSwizzleChannels *sw) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4 mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
            if (sw) td.swizzle = *sw;
            id<MTLTexture> t = [dev newTextureWithDescriptor:td];
            uint8_t px[4 * 4 * 4];
            for (int i = 0; i < 16; i++) { px[i * 4] = r; px[i * 4 + 1] = g; px[i * 4 + 2] = b; px[i * 4 + 3] = a; }
            [t replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:px bytesPerRow:16];
            return t;
        };
        // The centre of a triangle drawn with `frag` over textures `t0` and `t1`
        auto drawn = [&](id<MTLFunction> frag, id<MTLTexture> t0, id<MTLTexture> t1) {
            id<MTLTexture> target = texture(MTLPixelFormatRGBA8Unorm, 1, kTarget);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass(target, nil, MTLStoreActionStore, nil)];
            id<MTLRenderPipelineState> p = pipeline(frag, 1);
            if (p) {
                [enc setRenderPipelineState:p];
                [enc setFragmentTexture:t0 atIndex:0];
                [enc setFragmentSamplerState:nearest atIndex:0];
                if (t1) { [enc setFragmentTexture:t1 atIndex:1]; [enc setFragmentSamplerState:nearest atIndex:1]; }
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            return at(read(target), 32, 32);
        };
        auto is = [](const uint8_t *p, int r, int g, int b, int a) {
            return abs(p[0] - r) <= 1 && abs(p[1] - g) <= 1 && abs(p[2] - b) <= 1 && abs(p[3] - a) <= 1;
        };
        #define SHOWN(p) p[0], p[1], p[2], p[3]

        MTLTextureSwizzleChannels bgr1 = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleOne);
        id<MTLTexture> swizzled = solid(10, 20, 30, 40, &bgr1);
        MTLTextureSwizzleChannels has = swizzled.swizzle;
        CHECK(has.red == MTLTextureSwizzleBlue && has.alpha == MTLTextureSwizzleOne, "swizzle: the texture does not say the one it was made with");
        const uint8_t *px = drawn(sample, swizzled, nil);
        CHECK(is(px, 30, 20, 10, 255), "swizzle of a descriptor: (10,20,30,40) through (blue,green,red,one) is (%u,%u,%u,%u)", SHOWN(px));

        id<MTLTexture> plain = solid(10, 20, 30, 40, nullptr);
        MTLTextureSwizzleChannels zr1a = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleZero, MTLTextureSwizzleRed, MTLTextureSwizzleOne, MTLTextureSwizzleAlpha);
        id<MTLTexture> view = [plain newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                           levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1) swizzle:zr1a];
        CHECK(view != nil, "swizzle of a view: no view");
        if (view) {
            px = drawn(sample, view, nil);
            CHECK(is(px, 0, 10, 255, 40), "swizzle of a view: (10,20,30,40) through (zero,red,one,alpha) is (%u,%u,%u,%u)", SHOWN(px));
            // a view made without one reads through its texture's
            id<MTLTexture> again = [view newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
            px = drawn(sample, again, nil);
            CHECK(is(px, 0, 10, 255, 40), "a view of a swizzled view: (%u,%u,%u,%u)", SHOWN(px));
        }
        px = drawn(sample, plain, nil);
        CHECK(is(px, 10, 20, 30, 40), "the texture under a swizzled view: (%u,%u,%u,%u)", SHOWN(px));

        // A depth texture cleared to a half, read as a colour through (red, zero, zero, one): GLES 3's (d, 0, 0, 1)
        {
            id<MTLTexture> depth = texture(MTLPixelFormatDepth32Float, 1, kTarget);
            id<MTLTexture> unused = texture(MTLPixelFormatRGBA8Unorm, 1, kTarget);
            MTLRenderPassDescriptor *d = pass(unused, nil, MTLStoreActionDontCare, depth);
            d.depthAttachment.clearDepth = 0.5;
            d.depthAttachment.storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            [[cb renderCommandEncoderWithDescriptor:d] endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            MTLTextureSwizzleChannels r001 = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleZero, MTLTextureSwizzleZero, MTLTextureSwizzleOne);
            id<MTLTexture> dv = [depth newTextureViewWithPixelFormat:MTLPixelFormatDepth32Float textureType:MTLTextureType2D
                                                              levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1) swizzle:r001];
            CHECK(dv != nil, "swizzle of a depth texture: no view");
            if (dv) {
                px = drawn(sample, dv, nil);
                CHECK(is(px, 128, 0, 0, 255), "swizzle of a depth texture: depth 0.5 through (red,zero,zero,one) is (%u,%u,%u,%u)", SHOWN(px));
            }
        }

        // (64,0,0,255) and (0,128,0,255), each through its own sampler: their sum
        px = drawn(pairs, solid(64, 0, 0, 255, nullptr), solid(0, 128, 0, 255, nullptr));
        CHECK(is(px, 64, 128, 0, 255), "a texture and sampler from an array at a computed index: the sum is (%u,%u,%u,%u)", SHOWN(px));
        #undef SHOWN
        printf("  swizzles and texture pairs at a computed index: read\n");
    }
    #undef CHECK
    printf("Browser passes verdict: %s\n", failed ? "FAIL" : "PASS");
    return failed ? 1 : 0;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc < 3) {
            fprintf(stderr, "Usage: %s <XnuCpuMetal.bundle> <tri.metallib> [no-write]\n", argv[0]);
            return 2;
        }
        // "no-write": the process may write no file from here on
        bool noWrite = argc > 3 && !strcmp(argv[3], "no-write");
        if (noWrite) {
            char *why = nullptr;
            if (sandbox_init("(version 1)(allow default)(deny file-write*)", 0, &why) != 0) {
                fprintf(stderr, "sandbox_init: %s\n", why ?: "?");
                return 1;
            }
            int fd = open("/tmp/test_render_ci.probe", O_CREAT | O_WRONLY, 0600);
            if (fd >= 0) { fprintf(stderr, "the sandbox still lets the process write a file\n"); return 1; }
        }
        NSBundle *bundle = [NSBundle bundleWithPath:[NSString stringWithUTF8String:argv[1]]];
        NSError *loadErr = nil;
        if (!bundle || ![bundle loadAndReturnError:&loadErr]) {
            fprintf(stderr, "Failed to load bundle: %s\n", loadErr.localizedDescription.UTF8String);
            return 1;
        }
        id<MTLDevice> dev = [[[bundle principalClass] alloc] initWithAcceleratorPort:0];
        if (!dev) {
            fprintf(stderr, "initWithAcceleratorPort returned nil\n");
            return 1;
        }
        printf("Loaded device: %s\n", dev.name.UTF8String);
        int rc1 = run_render_pass_test(dev, [NSString stringWithUTF8String:argv[2]]);
        int rc3 = run_browser_pass_test(dev, [NSString stringWithUTF8String:argv[2]]);
        // (the comparison with the Mac's own GPU is not this device's business under the sandbox)
        int rc2 = noWrite ? 0 : run_coreimage_blur_test(dev);
        return (rc1 == 0 && rc2 == 0 && rc3 == 0) ? 0 : 1;
    }
}
