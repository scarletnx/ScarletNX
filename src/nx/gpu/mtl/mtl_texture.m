/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Native Metal render target & texture cache: NVN/Maxwell RT/zeta format codes -> MTLPixelFormat, private GPU
   render targets with ShaderRead|ShaderWrite|RenderTarget usage, and lookup by guest VA. */
#import "nx/gpu/mtl/mtl_internal.h"
#include "nx/gpu/vk/vk.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "common/utilities/bits.h"
#include "nx/gpu/texture/blocklinear.h"
#include "nx/gpu/texture/descriptor.h"
#include "nx/hle/services/nvdrv.h"
#include "nx/runtime/options.h"
#include "nx/runtime/platform/log.h"

#define MTL_TEX_BUCKETS 256u

static MtlTex* g_tex_buckets[MTL_TEX_BUCKETS];
static id<MTLSamplerState> g_default_sampler;
static id<MTLTexture> g_fallback_tex;
static id<MTLTexture> g_fallback_tex_3d;
static id<MTLTexture> g_fallback_tex_cube;
#define MTL_HANDLE_CACHE_N 4096u
typedef struct MtlHandleCache {
    u64 pool;
    u32 handle;
    u32 frame;
    u8 is_scaled;
    id<MTLTexture> tex;
} MtlHandleCache;
static _Atomic u64 g_tex_restale; /* textures made again as guest memory changed */
static MtlHandleCache g_handle_cache[MTL_HANDLE_CACHE_N];
static u32 g_handle_cache_frame = UINT32_MAX;

static u32 g_targets_made; /* counts the render targets made */
static void hc_put(u32 idx, u64 pool, u32 handle, u32 frame, u8 scaled, id<MTLTexture> tex) {
    MtlHandleCache* e = &g_handle_cache[idx];
    e->pool = pool;
    e->handle = handle;
    e->frame = frame;
    e->is_scaled = scaled;
    e->tex = tex;
}

static void hc_begin_frame(u32 frame) {
    if (g_handle_cache_frame == frame) return;
    g_handle_cache_frame = frame;
    for (u32 i = 0; i < MTL_HANDLE_CACHE_N; i++) {
        MtlHandleCache* e = &g_handle_cache[i];
        if (e->tex && (u32)(frame - e->frame) >= MTL_FRAMES_IN_FLIGHT) {
            e->tex = nil;
            e->pool = 0;
            e->handle = 0;
            e->frame = 0;
            e->is_scaled = 0;
        }
    }
}
static pthread_mutex_t g_tex_lock = PTHREAD_MUTEX_INITIALIZER;

static u32 mtl_fmt_bytes(MTLPixelFormat f);
/* A new private texture holds what the memory held before. A program that reads a target before the game writes it must
   not see that: one walks a list of texels in it, and garbage made a loop with no end. The command buffer is its own,
   and goes before the frame's, which is not committed yet */
static void tex_zero(id<MTLTexture> tex) {
    const u32 bpp = mtl_fmt_bytes(tex.pixelFormat);
    if (!bpp) return;
    const NSUInteger row = tex.width * bpp, size = row * tex.height;
    id<MTLBuffer> zero = [g_mtl.device newBufferWithLength:size options:MTLResourceStorageModePrivate];
    id<MTLCommandBuffer> cb = zero ? [g_mtl.queue commandBuffer] : nil;
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    if (!blit) return;
    [blit fillBuffer:zero range:NSMakeRange(0, size) value:0];
    for (NSUInteger s = 0; s < tex.arrayLength; s++)
        for (NSUInteger z = 0; z < tex.depth; z++)
            [blit copyFromBuffer:zero
                       sourceOffset:0
                  sourceBytesPerRow:row
                sourceBytesPerImage:size
                         sourceSize:MTLSizeMake(tex.width, tex.height, 1)
                          toTexture:tex
                   destinationSlice:s
                   destinationLevel:0
                  destinationOrigin:MTLOriginMake(0, 0, z)];
    [blit endEncoding];
    [cb commit];
}

int mtl_pixel_format_int_class(MTLPixelFormat f) {
    switch (f) {
    case MTLPixelFormatR8Uint: case MTLPixelFormatRG8Uint: case MTLPixelFormatRGBA8Uint:
    case MTLPixelFormatR16Uint: case MTLPixelFormatRG16Uint: case MTLPixelFormatRGBA16Uint:
    case MTLPixelFormatR32Uint: case MTLPixelFormatRG32Uint: case MTLPixelFormatRGBA32Uint:
    case MTLPixelFormatRGB10A2Uint: return 1;
    case MTLPixelFormatR8Sint: case MTLPixelFormatRG8Sint: case MTLPixelFormatRGBA8Sint:
    case MTLPixelFormatR16Sint: case MTLPixelFormatRG16Sint: case MTLPixelFormatRGBA16Sint:
    case MTLPixelFormatR32Sint: case MTLPixelFormatRG32Sint: case MTLPixelFormatRGBA32Sint: return 2;
    default: return 0;
    }
}

MTLPixelFormat mtl_rt_pixel_format(u32 nvn_fmt, int* out_is_depth) {
    if (out_is_depth) *out_is_depth = 0;
    /* Maxwell 3D engine color & zeta format codes — matched exactly to src/nx/gpu/vk/format.c */
    switch (nvn_fmt) {
    case 0xC0:
    case 0xC3: return MTLPixelFormatRGBA32Float;
    case 0xC1:
    case 0xC4: return MTLPixelFormatRGBA32Sint;
    case 0xC2:
    case 0xC5: return MTLPixelFormatRGBA32Uint;
    case 0xC6: return MTLPixelFormatRGBA16Unorm;
    case 0xC7: return MTLPixelFormatRGBA16Snorm;
    case 0xC8: return MTLPixelFormatRGBA16Sint;
    case 0xC9: return MTLPixelFormatRGBA16Uint;
    case 0xCA:
    case 0xCE: return MTLPixelFormatRGBA16Float;
    case 0xCB: return MTLPixelFormatRG32Float;
    case 0xCC: return MTLPixelFormatRG32Sint;
    case 0xCD: return MTLPixelFormatRG32Uint;
    case 0xCF:
    case 0xE6: return MTLPixelFormatBGRA8Unorm;
    case 0xD0:
    case 0xE7: return MTLPixelFormatBGRA8Unorm_sRGB;
    case 0xD1: return MTLPixelFormatRGB10A2Unorm;
    case 0xD2: return MTLPixelFormatRGB10A2Uint;
    case 0xD5:
    case 0xF9: return MTLPixelFormatRGBA8Unorm;
    case 0xD6:
    case 0xFA: return MTLPixelFormatRGBA8Unorm_sRGB;
    case 0xD7: return MTLPixelFormatRGBA8Snorm;
    case 0xD8: return MTLPixelFormatRGBA8Sint;
    case 0xD9: return MTLPixelFormatRGBA8Uint;
    case 0xDA: return MTLPixelFormatRG16Unorm;
    case 0xDB: return MTLPixelFormatRG16Snorm;
    case 0xDC: return MTLPixelFormatRG16Sint;
    case 0xDD: return MTLPixelFormatRG16Uint;
    case 0xDE: return MTLPixelFormatRG16Float;
    case 0xDF: return MTLPixelFormatBGR10A2Unorm;
    case 0xE0: return MTLPixelFormatRG11B10Float;
    case 0xE3: return MTLPixelFormatR32Sint;
    case 0xE4: return MTLPixelFormatR32Uint;
    case 0xE5: return MTLPixelFormatR32Float;
    case 0xE8: return MTLPixelFormatB5G6R5Unorm;
    case 0xE9:
    case 0xF8: return MTLPixelFormatBGR5A1Unorm;
    case 0xEA: return MTLPixelFormatRG8Unorm;
    case 0xEB: return MTLPixelFormatRG8Snorm;
    case 0xEC: return MTLPixelFormatRG8Sint;
    case 0xED: return MTLPixelFormatRG8Uint;
    case 0xEE: return MTLPixelFormatR16Unorm;
    case 0xEF: return MTLPixelFormatR16Snorm;
    case 0xF0: return MTLPixelFormatR16Sint;
    case 0xF1: return MTLPixelFormatR16Uint;
    case 0xF2: return MTLPixelFormatR16Float;
    case 0xF3: return MTLPixelFormatR8Unorm;
    case 0xF4: return MTLPixelFormatR8Snorm;
    case 0xF5: return MTLPixelFormatR8Sint;
    case 0xF6: return MTLPixelFormatR8Uint;
    case 0x0A:
        if (out_is_depth) *out_is_depth = 1;
        return MTLPixelFormatDepth32Float;
    case 0x13:
        if (out_is_depth) *out_is_depth = 1;
        return MTLPixelFormatDepth16Unorm;
    case 0x14:
    case 0x15:
    case 0x16:
    case 0x17:
    case 0x18:
    case 0x19:
        if (out_is_depth) *out_is_depth = 1;
        return MTLPixelFormatDepth32Float_Stencil8;
    default:
        return MTLPixelFormatRGBA8Unorm;
    }
}

int mtl_tex_init(void) {
    pthread_mutex_lock(&g_tex_lock);
    memset(g_tex_buckets, 0, sizeof g_tex_buckets);
    pthread_mutex_unlock(&g_tex_lock);
    @autoreleasepool {
        MTLSamplerDescriptor* smp = [[MTLSamplerDescriptor alloc] init];
        smp.minFilter = MTLSamplerMinMagFilterLinear;
        smp.magFilter = MTLSamplerMinMagFilterLinear;
        smp.mipFilter = MTLSamplerMipFilterLinear;
        smp.sAddressMode = MTLSamplerAddressModeClampToEdge;
        smp.tAddressMode = MTLSamplerAddressModeClampToEdge;
        smp.rAddressMode = MTLSamplerAddressModeClampToEdge;
        g_default_sampler = [g_mtl.device newSamplerStateWithDescriptor:smp];
        MTLTextureDescriptor* fd =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                               width:1
                                                              height:1
                                                           mipmapped:NO];
        fd.storageMode = MTLStorageModeShared;
        fd.usage = MTLTextureUsageShaderRead;
        g_fallback_tex = [g_mtl.device newTextureWithDescriptor:fd];
        const u32 black = 0x00000000u;
        if (g_fallback_tex) {
            [g_fallback_tex replaceRegion:MTLRegionMake2D(0, 0, 1, 1)
                              mipmapLevel:0
                                withBytes:&black
                              bytesPerRow:4];
        }
        MTLTextureDescriptor* fd3 = [[MTLTextureDescriptor alloc] init];
        fd3.textureType = MTLTextureType3D;
        fd3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        fd3.width = 32;
        fd3.height = 32;
        fd3.depth = 32;
        fd3.mipmapLevelCount = 1;
        fd3.storageMode = MTLStorageModeShared;
        fd3.usage = MTLTextureUsageShaderRead;
        g_fallback_tex_3d = [g_mtl.device newTextureWithDescriptor:fd3];
        if (g_fallback_tex_3d) {
            u8* lut = (u8*)malloc(32u * 32u * 32u * 4u);
            if (lut) {
                /* Inverse ACEScct/log2 tone curve matching Z-A's tonemap LUT domain (4326bd630)
                   + Narkowicz ACES filmic rolloff so shadows aren't lifted to flat gray. */
                for (u32 z = 0; z < 32u; z++) {
                    for (u32 y = 0; y < 32u; y++) {
                        for (u32 x = 0; x < 32u; x++) {
                            size_t idx = ((size_t)z * 32u * 32u + (size_t)y * 32u + x) * 4u;
                            u32 cs[3] = { x, y, z };
                            for (int ch = 0; ch < 3; ch++) {
                                float t = (float)cs[ch] / 31.0f;
                                float lin = (powf(2.0f, (t - 0.386036f) / 0.072905534f) - 0.047996f) / 5.555556f;
                                if (lin < 0.0f) lin = 0.0f;
                                float tm = (lin * (2.51f * lin + 0.03f)) / (lin * (2.43f * lin + 0.59f) + 0.14f);
                                if (tm < 0.0f) tm = 0.0f;
                                if (tm > 1.0f) tm = 1.0f;
                                lut[idx + ch] = (u8)(tm * 255.0f + 0.5f);
                            }
                            lut[idx + 3] = 255u;
                        }
                    }
                }
                [g_fallback_tex_3d replaceRegion:MTLRegionMake3D(0, 0, 0, 32, 32, 32)
                                     mipmapLevel:0
                                           slice:0
                                       withBytes:lut
                                     bytesPerRow:32u * 4u
                                   bytesPerImage:32u * 32u * 4u];
                free(lut);
            }
        }
        MTLTextureDescriptor* fdc =
            [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                  size:1
                                                             mipmapped:NO];
        fdc.storageMode = MTLStorageModeShared;
        fdc.usage = MTLTextureUsageShaderRead;
        g_fallback_tex_cube = [g_mtl.device newTextureWithDescriptor:fdc];
        if (g_fallback_tex_cube) {
            const u32 neutral = 0xFF404040u;
            for (NSUInteger face = 0; face < 6; face++) {
                [g_fallback_tex_cube replaceRegion:MTLRegionMake2D(0, 0, 1, 1)
                                       mipmapLevel:0
                                             slice:face
                                         withBytes:&neutral
                                       bytesPerRow:4
                                     bytesPerImage:4];
            }
        }
    }
    return 1;
}

void mtl_tex_invalidate(u64 gva) {
    if (!gva) return;
    pthread_mutex_lock(&g_tex_lock);
    for (u32 i = 0; i < MTL_TEX_BUCKETS; i++) {
        MtlTex** pp = &g_tex_buckets[i];
        while (*pp) {
            MtlTex* t = *pp;
            if (t->gva == gva && !t->is_depth) {
                id<MTLTexture> dead = t->tex;
                for (u32 h = 0; h < MTL_HANDLE_CACHE_N; h++) {
                    if (g_handle_cache[h].tex == dead) {
                        g_handle_cache[h].tex = nil;
                        g_handle_cache[h].frame = 0;
                    }
                }
                *pp = t->next;
                if (t->crop) t->crop->tex = nil, free(t->crop);
                t->tex = nil;
                free(t);
            } else {
                pp = &t->next;
            }
        }
    }
    pthread_mutex_unlock(&g_tex_lock);
}

static void tex_parts_clear(void);
void mtl_tex_shutdown(void) {
    for (u32 i = 0; i < MTL_HANDLE_CACHE_N; i++) {
        g_handle_cache[i].tex = nil;
        g_handle_cache[i].pool = 0;
        g_handle_cache[i].frame = 0;
    }
    pthread_mutex_lock(&g_tex_lock);
    for (u32 i = 0; i < MTL_TEX_BUCKETS; i++) {
        MtlTex* t = g_tex_buckets[i];
        while (t) {
            MtlTex* n = t->next;
            t->tex = nil;
            t->stencil_view = nil;
            t->stencil_f32_tex = nil;
            free(t);
            t = n;
        }
        g_tex_buckets[i] = NULL;
    }
    pthread_mutex_unlock(&g_tex_lock);
    g_default_sampler = nil;
    g_fallback_tex = nil;
    tex_parts_clear();
    g_fallback_tex_3d = nil;
}

id<MTLTexture> mtl_tex_fallback(void) {
    return g_fallback_tex;
}

id<MTLTexture> mtl_tex_fallback_3d(void) {
    return g_fallback_tex_3d ? g_fallback_tex_3d : g_fallback_tex;
}

id<MTLTexture> mtl_tex_fallback_cube(void) {
    return g_fallback_tex_cube ? g_fallback_tex_cube : g_fallback_tex;
}

id<MTLSamplerState> mtl_tex_default_sampler(void) {
    return g_default_sampler;
}

static MTLSamplerAddressMode mtl_wrap(u32 m) {
    switch (m) {
        case 0: return MTLSamplerAddressModeRepeat;
        case 1: return MTLSamplerAddressModeMirrorRepeat;
        case 3:
        case 6: return MTLSamplerAddressModeClampToBorderColor;
        case 5:
        case 7: return MTLSamplerAddressModeMirrorClampToEdge;
        default: return MTLSamplerAddressModeClampToEdge;
    }
}

/* VkCompareOp order, as the TSC stores it */
static const MTLCompareFunction k_tsc_cmp[8] = {
    MTLCompareFunctionNever,    MTLCompareFunctionLess,     MTLCompareFunctionEqual,        MTLCompareFunctionLessEqual,
    MTLCompareFunctionGreater,  MTLCompareFunctionNotEqual, MTLCompareFunctionGreaterEqual, MTLCompareFunctionAlways};

enum { MTL_SMP_TAB = 4096 };
typedef struct {
    u32 tsc[8];
    id<MTLSamplerState> s;
} MtlSmpSlot;
static MtlSmpSlot g_smp_tab[MTL_SMP_TAB];
static pthread_mutex_t g_smp_lock = PTHREAD_MUTEX_INITIALIZER;

/* The sampler state of the TSC entry idx of the pool at the GPU VA pool, kept for good by its 32 bytes */
id<MTLSamplerState> mtl_sampler_for_tsc(u64 pool, u32 max, u32 idx, int shadow) {
    u32 tsc[8];
    if (!pool || idx > max || gmem_read(pool + (u64)idx * 32u, tsc, sizeof tsc) != 0) return g_default_sampler;
    /* the compare mode is what the shader declares (vk_tex_bind_sampler): a shadow sampler compares with LEQUAL when
       its TSC names no function, any other sampler does not compare */
    if (shadow) {
        if (!((tsc[0] >> 9) & 1)) tsc[0] = (tsc[0] & ~(7u << 10)) | 1u << 9 | 3u << 10;
    } else
        tsc[0] &= ~(1u << 9);
    u32 j = (u32)snx_fnv1a(SNX_FNV_BASIS, tsc, sizeof tsc) & (MTL_SMP_TAB - 1);
    pthread_mutex_lock(&g_smp_lock);
    for (u32 probe = 0; probe < MTL_SMP_TAB && g_smp_tab[j].s; probe++, j = (j + 1) & (MTL_SMP_TAB - 1)) {
        if (!memcmp(g_smp_tab[j].tsc, tsc, sizeof tsc)) {
            id<MTLSamplerState> hit = g_smp_tab[j].s;
            pthread_mutex_unlock(&g_smp_lock);
            return hit;
        }
    }
    id<MTLSamplerState> out = g_default_sampler;
    if (!g_smp_tab[j].s) {
        TscFields sf;
        tsc_decode(tsc, &sf);
        static const float aniso_lut[8] = {1, 2, 4, 6, 8, 10, 12, 16};
        MTLSamplerDescriptor* sd = [[MTLSamplerDescriptor alloc] init];
        sd.magFilter = sf.mag == 2 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        sd.minFilter = sf.min == 2 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        sd.mipFilter = sf.mip == 3 ? MTLSamplerMipFilterLinear
                     : sf.mip == 2 ? MTLSamplerMipFilterNearest
                                   : MTLSamplerMipFilterNotMipmapped;
        sd.sAddressMode = mtl_wrap(sf.wrap_u);
        sd.tAddressMode = mtl_wrap(sf.wrap_v);
        sd.rAddressMode = mtl_wrap(sf.wrap_p);
        float minl = (float)sf.min_lod / 256.f, maxl = (float)sf.max_lod / 256.f;
        sd.lodMinClamp = minl;
        sd.lodMaxClamp = sf.mip <= 1 ? minl + 0.25f : (maxl < minl ? minl : maxl);
        if (sf.mip >= 2 && sf.anisotropy && !sf.compare) sd.maxAnisotropy = (NSUInteger)aniso_lut[sf.anisotropy];
        if (sf.compare) sd.compareFunction = k_tsc_cmp[sf.compare_op & 7];
        /* Metal has three border colors: the nearest of them to the TSC's */
        float bc[4];
        memcpy(bc, sf.border, sizeof bc);
        if (!(bc[3] >= 0.5f)) sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        else if ((bc[0] + bc[1] + bc[2]) / 3.f >= 0.5f) sd.borderColor = MTLSamplerBorderColorOpaqueWhite;
        else sd.borderColor = MTLSamplerBorderColorOpaqueBlack;
        id<MTLSamplerState> s = [g_mtl.device newSamplerStateWithDescriptor:sd];
        if (s) {
            memcpy(g_smp_tab[j].tsc, tsc, sizeof tsc);
            g_smp_tab[j].s = s;
            out = s;
        }
    } else {
        LOG_LIMIT(1, "mtl: more than %d sampler states: the others use the default one\n", MTL_SMP_TAB);
    }
    pthread_mutex_unlock(&g_smp_lock);
    return out;
}

static id<MTLComputePipelineState> g_stencil_copy_pso;

void mtl_tex_sync_stencil(MtlTex* mt) {
    if (!mt || !mt->is_depth || !mt->tex || !mt->stencil_dirty || !mt->stencil_f32_tex || !mt->stencil_view)
        return;
    if (!g_stencil_copy_pso && g_mtl.device) {
        NSString* src = @"#include <metal_stdlib>\n"
                        @"using namespace metal;\n"
                        @"kernel void copy_s8_to_r32f(texture2d<uint, access::read> src [[texture(0)]],\n"
                        @"                            texture2d<float, access::write> dst [[texture(1)]],\n"
                        @"                            uint2 gid [[thread_position_in_grid]]) {\n"
                        @"    if (gid.x >= dst.get_width() || gid.y >= dst.get_height()) return;\n"
                        @"    uint s = src.read(gid).x;\n"
                        @"    dst.write(float4(as_type<float>(s), 0.0f, 0.0f, 1.0f), gid);\n"
                        @"}\n";
        NSError* err = nil;
        id<MTLLibrary> lib = [g_mtl.device newLibraryWithSource:src options:nil error:&err];
        id<MTLFunction> fn = lib ? [lib newFunctionWithName:@"copy_s8_to_r32f"] : nil;
        if (fn) g_stencil_copy_pso = [g_mtl.device newComputePipelineStateWithFunction:fn error:&err];
    }
    if (!g_stencil_copy_pso) return;
    id<MTLCommandBuffer> cb = mtl_cmd_get();
    id<MTLComputeCommandEncoder> ce = cb ? [cb computeCommandEncoder] : nil;
    if (!ce) return;
    const u32 w = (u32)mt->stencil_f32_tex.width, h = (u32)mt->stencil_f32_tex.height;
    [ce setComputePipelineState:g_stencil_copy_pso];
    [ce setTexture:mt->stencil_view atIndex:0];
    [ce setTexture:mt->stencil_f32_tex atIndex:1];
    [ce dispatchThreadgroups:MTLSizeMake((w + 15u) / 16u, (h + 15u) / 16u, 1)
       threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
    [ce endEncoding];
    mt->stencil_dirty = 0;
}

MtlTex* mtl_tex_get_rt(const DsSurf* s) {
    if (!s || !s->gva || !s->width || !s->height || !g_mtl.device) return NULL;
    u32 w = s->width;
    u32 h = s->height;
    /* Pitch-linear color target stores pitch in bytes in width */
    if ((s->mem & (1u << 12)) && w > 4096) w /= 4;
    if (w > 8192) w = 8192;
    if (h > 8192) h = 8192;
    const u32 orig_w = w;
    const u32 orig_h = h;
    float rs = g_settings.resolution_scale;
    if (rs < 0.25f || rs > 4.0f) rs = 1.0f;
    if (rs != 1.0f && w >= 64 && h >= 64) {
        w = (u32)((float)w * rs + 0.5f);
        h = (u32)((float)h * rs + 0.5f);
        if (w < 1) w = 1;
        if (h < 1) h = 1;
    }

    int is_depth = 0;
    MTLPixelFormat fmt = mtl_rt_pixel_format(s->format, &is_depth);
    u64 key = s->gva ^ ((u64)w << 20) ^ ((u64)h << 8) ^ (u64)s->format;
    u32 bucket = (u32)((s->gva >> 12) & (MTL_TEX_BUCKETS - 1));

    pthread_mutex_lock(&g_tex_lock);
    for (MtlTex* t = g_tex_buckets[bucket]; t; t = t->next) {
        if (t->gva == s->gva && t->w == w && t->h == h && t->nvn_fmt == s->format) {
            t->last_used_frame = g_mtl.frame_idx;
            pthread_mutex_unlock(&g_tex_lock);
            return t;
        }
    }
    (void)key;
    pthread_mutex_unlock(&g_tex_lock);

    @autoreleasepool {
        MTLTextureDescriptor* td =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        /* no ShaderWrite: the GPU keeps a target with it uncompressed. mtl_tex_image adds it to one that needs it */
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;

        id<MTLTexture> tex = [g_mtl.device newTextureWithDescriptor:td];
        if (!tex) {
            WARN_LIMIT(8, "mtl: failed to create RT texture %ux%u fmt=%#x\n", w, h, s->format);
            return NULL;
        }
        tex.label = [NSString stringWithFormat:@"snx_rt_%llx_%ux%u", (unsigned long long)s->gva, w, h];
        if (!is_depth) tex_zero(tex);

        MtlTex* entry = (MtlTex*)calloc(1, sizeof *entry);
        if (!entry) return NULL;
        entry->gva = s->gva;
        entry->w = w;
        entry->h = h;
        entry->orig_w = orig_w;
        entry->orig_h = orig_h;
        entry->nvn_fmt = s->format;
        entry->is_depth = (u32)is_depth;
        entry->mtl_fmt = fmt;
        entry->tex = tex;
        entry->last_used_frame = g_mtl.frame_idx;

        pthread_mutex_lock(&g_tex_lock);
        entry->next = g_tex_buckets[bucket];
        g_tex_buckets[bucket] = entry;
        g_targets_made++;
        pthread_mutex_unlock(&g_tex_lock);
        atomic_fetch_add_explicit(&g_tex_cache_misses, 1, memory_order_relaxed);
        return entry;
    }
}

MtlTex* mtl_tex_find_by_gva(u64 gva, u32 w, u32 h) {
    if (!gva) return NULL;
    u32 bucket = (u32)((gva >> 12) & (MTL_TEX_BUCKETS - 1));
    pthread_mutex_lock(&g_tex_lock);
    for (MtlTex* t = g_tex_buckets[bucket]; t; t = t->next) {
        if (t->gva == gva && (!w || t->w == w || t->orig_w == w) && (!h || t->h == h || t->orig_h == h)) {
            pthread_mutex_unlock(&g_tex_lock);
            return t;
        }
    }
    pthread_mutex_unlock(&g_tex_lock);
    return NULL;
}

typedef struct MtlRtCpuQ {
    u64 gva[16];
    u32 n;
} MtlRtCpuQ;

static void mtl_rt_cpu_at(void* ctx, u64 gva, u64 n) {
    (void)n;
    MtlRtCpuQ* q = (MtlRtCpuQ*)ctx;
    if (q->n < 16) q->gva[q->n++] = gva;
}

MtlTex* mtl_tex_for_cpu(u64 cpu_addr, u32 w, u32 h) {
    if (!cpu_addr) return NULL;
    MtlRtCpuQ q = { .n = 0 };
    gmmu_aliases(cpu_addr, 1, mtl_rt_cpu_at, &q);

    pthread_mutex_lock(&g_tex_lock);
    MtlTex* best = NULL;
    int best_exact = 0;
    for (u32 i = 0; i < q.n; i++) {
        u32 bucket = (u32)((q.gva[i] >> 12) & (MTL_TEX_BUCKETS - 1));
        for (MtlTex* t = g_tex_buckets[bucket]; t; t = t->next) {
            if (t->is_depth || t->gva != q.gva[i]) continue;
            if (gmmu_translate(t->gva) != cpu_addr) continue;
            if (g_mtl.frame_idx == 600) {
                LOG_LIMIT(24, "mtl: rt-alias gva=%llx %ux%u fmt=%#x draws=%d last=%llu\n",
                          (unsigned long long)t->gva, t->w, t->h, t->nvn_fmt,
                          t->has_draws, (unsigned long long)t->last_used_frame);
            }
            int exact = (t->w == w && t->h == h);
            int score = (t->has_draws ? 2 : 0) + (exact ? 1 : 0);
            int best_score = best ? ((best->has_draws ? 2 : 0) + (best_exact ? 1 : 0)) : -1;
            if (!best || score > best_score || (score == best_score && t->last_used_frame > best->last_used_frame)) {
                best = t;
                best_exact = exact;
            }
        }
    }
    if (!best) {
        for (u32 i = 0; i < MTL_TEX_BUCKETS; i++) {
            for (MtlTex* t = g_tex_buckets[i]; t; t = t->next) {
                if (t->is_depth) continue;
                if (gmmu_translate(t->gva) == cpu_addr) {
                    int exact = (t->w == w && t->h == h);
                    if (!best || (exact && !best_exact) || (exact == best_exact && t->last_used_frame > best->last_used_frame)) {
                        best = t;
                        best_exact = exact;
                    }
                }
            }
        }
    }
    pthread_mutex_unlock(&g_tex_lock);
    return best;
}

static void unswizzle_tex_bl_3d(u8* dst, const u8* src, u32 row_bytes, u32 h, u32 d, u32 bhl, u32 bdl) {
    u32 gy = (h + 7u) / 8u;
    while (bhl > 0 && gy <= (1u << (bhl - 1))) bhl--;
    while (bdl > 0 && d <= (1u << (bdl - 1))) bdl--;
    const u64 gobs_x = bl_gobs_x(row_bytes);
    const u64 block_gobs_y = 1ull << bhl;
    const u64 block_rows = bl_block_rows(h, bhl);
    const u64 block_bytes = bl_block_size(bhl, bdl);
    const u64 slab_bytes = block_rows * gobs_x * block_bytes;
    const size_t slice_bytes = (size_t)h * row_bytes;
    for (u32 z = 0; z < d; z++) {
        const u64 slab = z >> bdl;
        const u64 in_bz = z & ((1ull << bdl) - 1ull);
        u8* zdst = dst + (size_t)z * slice_bytes;
        for (u32 y = 0; y < h; y++) {
            const u32 gob_y = y >> GOB_SIZE_Y_SHIFT;
            const u32 in_gob_y = y & (GOB_SIZE_Y - 1);
            const u64 block_row = gob_y >> bhl;
            const u64 in_block_y = gob_y & (block_gobs_y - 1);
            const u32 gob_y_off = gob_y_offset(in_gob_y);
            u8* drow = zdst + (size_t)y * row_bytes;
            for (u32 x = 0; x < row_bytes; x += GOB_RUN) {
                const u32 chunk = (row_bytes - x < GOB_RUN) ? (row_bytes - x) : GOB_RUN;
                const u64 gob_x = x >> GOB_SIZE_X_SHIFT;
                const u32 in_gob_x = x & (GOB_SIZE_X - 1);
                const u64 off = slab * slab_bytes +
                                (block_row * gobs_x + gob_x) * block_bytes +
                                (((in_bz << bhl) + in_block_y) << GOB_SIZE_SHIFT) +
                                gob_y_off + gob_x_offset(in_gob_x);
                memcpy(drow + x, src + off, chunk);
            }
        }
    }
}

static size_t mtl_bl_layer_bytes(u32 w, u32 h, u32 d, u32 bw, u32 bh_blk, u32 bpp,
                                 u32 bh, u32 bd, u32 tile_w, u32 levels, size_t* out_offs) {
    u64 sz = 0;
    for (u32 l = 0; l < levels; l++) {
        if (out_offs) out_offs[l] = (size_t)sz;
        u32 lw = (w >> l) ? (w >> l) : 1u;
        u32 lh = (h >> l) ? (h >> l) : 1u;
        u32 ld = (d >> l) ? (d >> l) : 1u;
        u32 tw = (lw + bw - 1u) / bw;
        u32 th = (lh + bh_blk - 1u) / bh_blk;
        u32 gx = (tw * bpp + 63u) / 64u;
        if (tile_w && tw * bpp >= (64u << tile_w) && th >= (8u << bh) && ld >= (1u << bd)) {
            u32 n = 1u << tile_w;
            gx = (gx + n - 1u) / n * n;
        }
        u32 gy = (th + 7u) / 8u;
        u32 b = bh, bdd = bd;
        u32 gy0 = ((h + bh_blk - 1u) / bh_blk + 7u) / 8u;
        while (b > 0 && gy0 <= (1u << (b - 1))) b--;
        for (u32 k = 1; k <= l; k++) {
            u32 gyk = (((h >> k ? h >> k : 1u) + bh_blk - 1u) / bh_blk + 7u) / 8u;
            while (b > 0 && gyk <= (1u << (b - 1))) b--;
            u32 ldk = (d >> k) ? (d >> k) : 1u;
            while (bdd > 0 && ldk <= (1u << (bdd - 1))) bdd--;
        }
        u64 gys = ((gy + (1u << b) - 1u) >> b) << b;
        u64 lds = ((ld + (1u << bdd) - 1u) >> bdd) << bdd;
        sz += (u64)gx * gys * lds * 512ull;
    }
    u32 gy0 = ((h + bh_blk - 1u) / bh_blk + 7u) / 8u;
    u32 b0 = bh, bd0 = bd;
    if (!tile_w) {
        while (b0 > 0 && gy0 <= (1u << (b0 - 1))) b0--;
        while (bd0 > 0 && d <= (1u << (bd0 - 1))) bd0--;
    }
    u64 al = 512ull << (tile_w + b0 + bd0);
    return (size_t)((sz + al - 1ull) / al * al);
}

static int mtl_supports_bc(void) {
    if (!g_settings.native_bc) return 0;
#if !TARGET_OS_IPHONE
    return 1;
#else
    static int cached = -1;
    if (cached < 0) {
        if (@available(iOS 16.4, *)) {
            cached = (g_mtl.device && [g_mtl.device supportsBCTextureCompression]) ? 1 : 0;
        } else {
            cached = 0;
        }
    }
    return cached;
#endif
}

static MTLPixelFormat tic_bc_fmt_to_mtl(u32 f, u32 w0, u32 srgb, u32* out_bpp, u32* out_bw, u32* out_bh) {
    if (!mtl_supports_bc()) return MTLPixelFormatInvalid;
#if TARGET_OS_IPHONE
    if (@available(iOS 16.4, *)) {
#endif
        switch (f) {
        case 0x24:
            if (out_bpp) *out_bpp = 8;
            if (out_bw) *out_bw = 4;
            if (out_bh) *out_bh = 4;
            return srgb ? MTLPixelFormatBC1_RGBA_sRGB : MTLPixelFormatBC1_RGBA;
        case 0x25:
            if (out_bpp) *out_bpp = 16;
            if (out_bw) *out_bw = 4;
            if (out_bh) *out_bh = 4;
            return srgb ? MTLPixelFormatBC2_RGBA_sRGB : MTLPixelFormatBC2_RGBA;
        case 0x26:
            if (out_bpp) *out_bpp = 16;
            if (out_bw) *out_bw = 4;
            if (out_bh) *out_bh = 4;
            return srgb ? MTLPixelFormatBC3_RGBA_sRGB : MTLPixelFormatBC3_RGBA;
        case 0x27:
            if (out_bpp) *out_bpp = 8;
            if (out_bw) *out_bw = 4;
            if (out_bh) *out_bh = 4;
            return ((w0 >> 7) & 7u) == 1 ? MTLPixelFormatBC4_RSnorm : MTLPixelFormatBC4_RUnorm;
        case 0x28:
            if (out_bpp) *out_bpp = 16;
            if (out_bw) *out_bw = 4;
            if (out_bh) *out_bh = 4;
            return ((w0 >> 7) & 7u) == 1 ? MTLPixelFormatBC5_RGSnorm : MTLPixelFormatBC5_RGUnorm;
        case 0x10:
            if (out_bpp) *out_bpp = 16;
            if (out_bw) *out_bw = 4;
            if (out_bh) *out_bh = 4;
            return MTLPixelFormatBC6H_RGBFloat;
        case 0x11:
            if (out_bpp) *out_bpp = 16;
            if (out_bw) *out_bw = 4;
            if (out_bh) *out_bh = 4;
            return MTLPixelFormatBC6H_RGBUfloat;
        case 0x17:
            if (out_bpp) *out_bpp = 16;
            if (out_bw) *out_bw = 4;
            if (out_bh) *out_bh = 4;
            return srgb ? MTLPixelFormatBC7_RGBAUnorm_sRGB : MTLPixelFormatBC7_RGBAUnorm;
        default:
            break;
        }
#if TARGET_OS_IPHONE
    }
#endif
    return MTLPixelFormatInvalid;
}

static MTLPixelFormat tic_fmt_to_mtl(u32 w0, u32 srgb, u32* out_bpp, u32* out_bw, u32* out_bh) {
    const u32 f = w0 & 0x7Fu;
    const u32 ct = (w0 >> 7) & 7u;
    const int flt = (ct == 7);
    const int ui = (ct == 4), sg = (ct == 3);
    if (out_bpp) *out_bpp = 4;
    if (out_bw) *out_bw = 1;
    if (out_bh) *out_bh = 1;
#define ASTC(BW, BH, FMT_LDR, FMT_SRGB) \
    do { \
        if (out_bpp) *out_bpp = 16; \
        if (out_bw) *out_bw = (BW); \
        if (out_bh) *out_bh = (BH); \
        return srgb ? (FMT_SRGB) : (FMT_LDR); \
    } while (0)
    switch (f) {
    case 0x01:
        if (out_bpp) *out_bpp = 16;
        return flt ? MTLPixelFormatRGBA32Float : MTLPixelFormatRGBA32Uint;
    case 0x03:
        if (out_bpp) *out_bpp = 8;
        return flt ? MTLPixelFormatRGBA16Float : ui ? MTLPixelFormatRGBA16Uint : sg ? MTLPixelFormatRGBA16Sint : MTLPixelFormatRGBA16Unorm;
    case 0x04:
        if (out_bpp) *out_bpp = 8;
        return flt ? MTLPixelFormatRG32Float : MTLPixelFormatRG32Uint;
    case 0x07:
    case 0x08:
        if (ui) return MTLPixelFormatRGBA8Uint;
        if (sg) return MTLPixelFormatRGBA8Sint;
        return srgb ? MTLPixelFormatRGBA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm;
    case 0x09:
        return MTLPixelFormatRGB10A2Unorm;
    case 0x0C:
        return flt ? MTLPixelFormatRG16Float : ui ? MTLPixelFormatRG16Uint : sg ? MTLPixelFormatRG16Sint : MTLPixelFormatRG16Unorm;
    case 0x0E:
    case 0x29:
    case 0x2A:
    case 0x2B:
        return MTLPixelFormatR32Float;
    case 0x0F:
        return flt ? MTLPixelFormatR32Float : sg ? MTLPixelFormatR32Sint : MTLPixelFormatR32Uint;
    case 0x18:
        if (out_bpp) *out_bpp = 2;
        return ui ? MTLPixelFormatRG8Uint : sg ? MTLPixelFormatRG8Sint : MTLPixelFormatRG8Unorm;
    case 0x1B:
        if (out_bpp) *out_bpp = 2;
        return flt ? MTLPixelFormatR16Float : ui ? MTLPixelFormatR16Uint : sg ? MTLPixelFormatR16Sint : MTLPixelFormatR16Unorm;
    case 0x1C:
    case 0x1D:
        if (out_bpp) *out_bpp = 1;
        return ui ? MTLPixelFormatR8Uint : sg ? MTLPixelFormatR8Sint : MTLPixelFormatR8Unorm;
    case 0x20:
        return MTLPixelFormatRGB9E5Float;
    case 0x21:
        return MTLPixelFormatRG11B10Float;
    /* Native hardware BC1..BC7 on macOS and iOS 16.4+ Metal */
    case 0x24:
    case 0x25:
    case 0x26:
    case 0x27:
    case 0x28:
    case 0x10:
    case 0x11:
    case 0x17:
        return tic_bc_fmt_to_mtl(f, w0, srgb, out_bpp, out_bw, out_bh);
#if TARGET_OS_IPHONE
    /* Native hardware ASTC decoding on Apple A16 GPU */
    case 0x40: ASTC(4, 4, MTLPixelFormatASTC_4x4_LDR, MTLPixelFormatASTC_4x4_sRGB);
    case 0x50: ASTC(5, 4, MTLPixelFormatASTC_5x4_LDR, MTLPixelFormatASTC_5x4_sRGB);
    case 0x41: ASTC(5, 5, MTLPixelFormatASTC_5x5_LDR, MTLPixelFormatASTC_5x5_sRGB);
    case 0x51: ASTC(6, 5, MTLPixelFormatASTC_6x5_LDR, MTLPixelFormatASTC_6x5_sRGB);
    case 0x42: ASTC(6, 6, MTLPixelFormatASTC_6x6_LDR, MTLPixelFormatASTC_6x6_sRGB);
    case 0x55: ASTC(8, 5, MTLPixelFormatASTC_8x5_LDR, MTLPixelFormatASTC_8x5_sRGB);
    case 0x52: ASTC(8, 6, MTLPixelFormatASTC_8x6_LDR, MTLPixelFormatASTC_8x6_sRGB);
    case 0x44: ASTC(8, 8, MTLPixelFormatASTC_8x8_LDR, MTLPixelFormatASTC_8x8_sRGB);
    case 0x56: ASTC(10, 5, MTLPixelFormatASTC_10x5_LDR, MTLPixelFormatASTC_10x5_sRGB);
    case 0x57: ASTC(10, 6, MTLPixelFormatASTC_10x6_LDR, MTLPixelFormatASTC_10x6_sRGB);
    case 0x53: ASTC(10, 8, MTLPixelFormatASTC_10x8_LDR, MTLPixelFormatASTC_10x8_sRGB);
    case 0x45: ASTC(10, 10, MTLPixelFormatASTC_10x10_LDR, MTLPixelFormatASTC_10x10_sRGB);
    case 0x54: ASTC(12, 10, MTLPixelFormatASTC_12x10_LDR, MTLPixelFormatASTC_12x10_sRGB);
    case 0x46: ASTC(12, 12, MTLPixelFormatASTC_12x12_LDR, MTLPixelFormatASTC_12x12_sRGB);
#endif
    default:
        return MTLPixelFormatInvalid;
    }
#undef ASTC
}

/* A 2D array texture over render targets: a guest array (one TIC, layers a fixed stride apart) is drawn as one 2D
   target for each layer, and sampled as one array. Gives the array texture and makes each layer's target a slice of
   it; later passes then draw straight into the slices. NULL when the texels' size is not known. */
static u32 align_up32(u32 v, u32 a) { return (v + a - 1) & ~(a - 1); }
static u32 mtl_fmt_bytes(MTLPixelFormat f) {
    switch (f) {
    case MTLPixelFormatR8Unorm: return 1;
    case MTLPixelFormatR16Unorm:
    case MTLPixelFormatR16Float:
    case MTLPixelFormatDepth16Unorm:
    case MTLPixelFormatRG8Unorm: return 2;
    case MTLPixelFormatRGBA16Unorm:
    case MTLPixelFormatRG32Float:
    case MTLPixelFormatRGBA16Float: return 8;
    case MTLPixelFormatRGBA32Float: return 16;
    case MTLPixelFormatRG16Unorm:
    case MTLPixelFormatRG16Snorm:
    case MTLPixelFormatRG16Float:
    case MTLPixelFormatRGB10A2Unorm:
    case MTLPixelFormatRGB9E5Float:
    case MTLPixelFormatDepth32Float:
    case MTLPixelFormatDepth32Float_Stencil8:
    case MTLPixelFormatRGBA8Unorm:
    case MTLPixelFormatRGBA8Unorm_sRGB:
    case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatBGRA8Unorm_sRGB:
    case MTLPixelFormatRG11B10Float:
    case MTLPixelFormatR32Float: return 4;
    default: return 0;
    }
}

static id<MTLTexture> mtl_tex_rt_array(MtlTex* base, u32 layers, u32 block_log2) {
    id<MTLTexture> bt = base->tex;
    if (bt.parentTexture && bt.parentTexture.textureType == MTLTextureType2DArray &&
        bt.parentTexture.arrayLength == layers)
        return bt.parentTexture;
    if (bt.textureType != MTLTextureType2D || layers < 2 || layers > 64) return nil;
    const u32 bpp = mtl_fmt_bytes(base->mtl_fmt);
    if (!bpp) return nil;
    const u64 pitch = ((u64)base->orig_w * bpp + 63u) & ~63ull;
    const u64 rows = ((u64)base->orig_h + (8ull << block_log2) - 1) & ~((8ull << block_log2) - 1);
    const u64 stride = pitch * rows;
    @autoreleasepool {
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:bt.pixelFormat
                                                                                       width:bt.width
                                                                                      height:bt.height
                                                                                   mipmapped:NO];
        td.textureType = MTLTextureType2DArray;
        td.arrayLength = layers;
        td.storageMode = MTLStorageModePrivate;
        td.usage = bt.usage | (base->is_depth ? 0 : MTLTextureUsageShaderWrite);
        id<MTLTexture> arr = [g_mtl.device newTextureWithDescriptor:td];
        if (!arr) return nil;
        arr.label = [NSString stringWithFormat:@"snx_rt_array_%llx_x%u", (unsigned long long)base->gva, layers];
        for (u32 k = 0; k < layers; k++) {
            const u64 gva = base->gva + (u64)k * stride;
            id<MTLTexture> view = [arr newTextureViewWithPixelFormat:bt.pixelFormat
                                                         textureType:MTLTextureType2D
                                                              levels:NSMakeRange(0, 1)
                                                              slices:NSMakeRange(k, 1)];
            if (!view) return nil;
            MtlTex* e = k == 0 ? base : mtl_tex_find_by_gva(gva, base->w, base->h);
            if (e && e->tex && e->tex.width == bt.width && e->tex.pixelFormat == bt.pixelFormat) {
                for (u32 h = 0; h < MTL_HANDLE_CACHE_N; h++)
                    if (g_handle_cache[h].tex == e->tex) { g_handle_cache[h].tex = nil; g_handle_cache[h].frame = 0; }
                e->tex = view;
                e->stencil_view = nil;
                e->stencil_f32_tex = nil;
                continue;
            }
            MtlTex* n = (MtlTex*)calloc(1, sizeof *n);
            if (!n) continue;
            *n = *base;
            n->gva = gva;
            n->tex = view;
            n->stencil_view = nil;
            n->stencil_f32_tex = nil;
            n->has_draws = 0;
            u32 bucket = (u32)((gva >> 12) & (MTL_TEX_BUCKETS - 1));
            pthread_mutex_lock(&g_tex_lock);
            n->next = g_tex_buckets[bucket];
            g_tex_buckets[bucket] = n;
            pthread_mutex_unlock(&g_tex_lock);
        }
        return arr;
    }
}

static int tic_is_block_format(u32 fmt7) {
    return fmt7 == 0x10u || fmt7 == 0x11u || fmt7 == 0x17u || (fmt7 >= 0x24u && fmt7 <= 0x28u) || fmt7 >= 0x40u;
}

/* The cached texture that the TIC names: a render target at its address whose texels can be read in the TIC's format,
   or a texture made from guest memory by the same TIC fields. The newest entry is the first in its bucket. */
/* A texture of layers or levels that the game draws one by one, each a target of its own at the address of its part of
   the layout: a cube of reflections, a face and a level in each frame. The texture is made from guest memory, and the
   targets are copied over their parts before a pass that samples it (tex_parts_update). Without this, a shader read
   the first face alone, which is no cube, and the walls of a cave had no light from around them */
#define TEX_PARTS_N   4096u
#define TEX_PARTS_MAX 96u
typedef struct {
    u32 tic[8];
    u32 targets_made; /* g_targets_made when the parts were looked for */
    u32 n;            /* 0: no part of it is a target */
    id<MTLTexture> tex;
    struct TexPart {
        u64 gva;
        u32 version;
        u16 w, h, layer, level;
    }* part; /* TEX_PARTS_MAX of them, once there is one */
} TexParts;
static TexParts g_tex_parts[TEX_PARTS_N];
static int g_guest_only; /* mtl_tex_for_handle_ex makes the texture from guest memory: no target serves */
static void tex_parts_clear(void) {
    for (u32 i = 0; i < TEX_PARTS_N; i++) {
        free(g_tex_parts[i].part);
        g_tex_parts[i] = (TexParts){0};
    }
}
static TexParts* tex_parts_slot(const u32 tic[8]) { /* the entry of a descriptor, or the one it can take */
    const u32 h = (u32)snx_fnv1a(SNX_FNV_BASIS, tic, 32);
    for (u32 k = 0; k < 8; k++) {
        TexParts* tp = &g_tex_parts[(h + k) & (TEX_PARTS_N - 1)];
        if (!memcmp(tp->tic, tic, sizeof tp->tic) || !(tp->tic[0] | tp->tic[1])) return tp;
    }
    return &g_tex_parts[(h + (h >> 16) % 8) & (TEX_PARTS_N - 1)];
}

static MtlTex* tex_find_for_tic(const TicFields* f) {
    const u32 fmt7 = f->format & 0x7Fu, bucket = (u32)((f->address >> 12) & (MTL_TEX_BUCKETS - 1));
    const int block = tic_is_block_format(fmt7);
    u32 bytes = 0;
    if (tic_fmt_to_mtl(f->format, 0, &bytes, NULL, NULL) == MTLPixelFormatInvalid) bytes = 0;
    MtlTex* other_size = NULL;
    pthread_mutex_lock(&g_tex_lock);
    for (MtlTex* t = g_tex_buckets[bucket]; t; t = t->next) {
        if (t->gva != f->address || !t->tex) continue;
        const int same_size = (t->w == f->width || t->orig_w == f->width) && (t->h == f->height || t->orig_h == f->height);
        if (t->uploaded) {
            if (!same_size || t->nvn_fmt != f->format || t->up_type != f->type || t->up_depth != f->depth ||
                t->up_levels != f->levels || t->up_view != (f->base_level | f->max_level << 4))
                continue;
        } else if (g_guest_only || block || (bytes && mtl_fmt_bytes(t->mtl_fmt) && mtl_fmt_bytes(t->mtl_fmt) != bytes))
            continue; /* a target that the game freed: its memory holds another texture now */
        else if (!same_size) {
            if (!other_size) other_size = t;
            continue;
        }
        pthread_mutex_unlock(&g_tex_lock);
        return t;
    }
    pthread_mutex_unlock(&g_tex_lock);
    return other_size;
}

/* Whether guest memory changed since the texture was made from it. Each epoch of the CPU's writes asks once. */
static int tex_upload_is_stale(MtlTex* t) {
    const u32 epoch = vk_ww_epoch();
    if (t->up_epoch == epoch && gpu_mem_generation() == t->up_gen) return 0;
    if (gpu_mem_dirty_since(t->up_gen, t->gva, t->up_size)) return 1;
    if (t->up_host) {
        vk_lock();
        const int written = vk_written_since(t->up_host, t->up_size, t->up_written);
        vk_unlock();
        if (written > 0) return 1;
    }
    t->up_epoch = epoch;
    return 0;
}

/* The crop of the target t that the descriptor f samples, or NULL where it samples t itself. A crop is only for a width
   that the padding of a row to a GOB explains: the 3D engine takes a target's width with the padding, and a shader's
   normalized coordinates count from the width without it. One game keeps its exposure in a texture of 2x1 of 16 bytes
   each. Its tone map read past both texels of a 4x1 target, found no exposure, and drew a character in plain white */
static MtlTex* tex_crop_of(MtlTex* t, const TicFields* f) {
    if (!t || !t->tex || t->uploaded || (f->type != 1 && f->type != 7) || (f->format & 0x7Fu) == 0x0Eu) return NULL;
    const u32 bpp = mtl_fmt_bytes(t->mtl_fmt);
    if (!bpp || f->width >= t->orig_w || f->height > t->orig_h || align_up32(f->width * bpp, 64) != t->orig_w * bpp) return NULL;
    if (t->crop && t->crop->orig_w == f->width && t->crop->orig_h == f->height) return t->crop;
    if (!t->crop) t->crop = calloc(1, sizeof *t->crop);
    MtlTex* c = t->crop;
    if (!c) return NULL;
    MTLTextureDescriptor* td = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:t->tex.pixelFormat
                                     width:MAX((u64)f->width * t->w / t->orig_w, 1)
                                    height:MAX((u64)f->height * t->h / t->orig_h, 1)
                                 mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead;
    *c = (MtlTex){.gva = t->gva, .w = (u32)td.width, .h = (u32)td.height, .orig_w = f->width, .orig_h = f->height,
                  .nvn_fmt = t->nvn_fmt, .is_depth = t->is_depth, .mtl_fmt = t->mtl_fmt, .has_draws = 1,
                  .crop_version = t->version - 1};
    c->tex = [g_mtl.device newTextureWithDescriptor:td];
    return c->tex ? c : NULL;
}
/* Brings the crop that the handle samples up to date. Called before the draw's pass or the dispatch's encoder opens: the
   copy ends the pass that is open. */
/* the target that is part of the texture f: at gva, of w by h texels, its rows possibly padded to a GOB */
static MtlTex* tex_part_target(u64 gva, u32 w, u32 h, u32 bpp, MTLPixelFormat fmt) {
    MtlTex* hit = NULL;
    pthread_mutex_lock(&g_tex_lock);
    for (MtlTex* t = g_tex_buckets[(u32)((gva >> 12) & (MTL_TEX_BUCKETS - 1))]; t && !hit; t = t->next)
        if (t->gva == gva && !t->uploaded && t->tex && t->w == t->orig_w && t->tex.pixelFormat == fmt &&
            t->tex.textureType == MTLTextureType2D && t->h == h && (t->w == w || t->w == align_up32(w * bpp, 64) / bpp))
            hit = t;
    pthread_mutex_unlock(&g_tex_lock);
    return hit;
}
static void tex_parts_update(const u32 tic[8], const TicFields* f, u64 pool, u32 max, u32 handle) {
    u32 bpp, bw, bh;
    if (f->header != 3 || f->type == 2 || f->type == 7 || f->type == 0 || f->tile_w ||
        !(f->levels > 1 || f->type == 3 || f->type == 8)) /* layers alone: mtl_tex_rt_array */
        return;
    TexParts* tp = tex_parts_slot(tic);
    const int same = !memcmp(tp->tic, tic, sizeof tp->tic);
    if (!same || tp->targets_made != g_targets_made) {
        const MTLPixelFormat fmt = tic_fmt_to_mtl(f->format, f->srgb, &bpp, &bw, &bh);
        const u32 layers = f->type == 3 ? 6 : f->type == 5 ? f->depth : f->type == 8 ? 6 * f->depth : 1;
        const u32 levels = MIN(f->levels, 16u);
        size_t off[16] = {0};
        if (!same) {
            free(tp->part);
            *tp = (TexParts){0};
            memcpy(tp->tic, tic, sizeof tp->tic);
        }
        tp->targets_made = g_targets_made;
        if (fmt == MTLPixelFormatInvalid || bw != 1 || bh != 1) return;
        const size_t stride = mtl_bl_layer_bytes(f->width, f->height, 1, 1, 1, bpp, f->block_h, f->block_d, 0, levels, off);
        u32 n = 0, beyond = 0; /* beyond: parts other than the first, which alone is the target of a plain texture */
        for (u32 l = 0; l < layers; l++)
            for (u32 m = 0; m < levels && n < TEX_PARTS_MAX; m++) {
                const u32 w = MAX(f->width >> m, 1u), h = MAX(f->height >> m, 1u);
                const u64 gva = f->address + l * stride + off[m];
                if (!tex_part_target(gva, w, h, bpp, fmt)) continue;
                if (!tp->part && !(tp->part = calloc(TEX_PARTS_MAX, sizeof *tp->part))) return;
                if (n >= tp->n || tp->part[n].gva != gva) tp->part[n].version = ~0u; /* no target's: it is copied */
                tp->part[n].gva = gva;
                tp->part[n].w = (u16)w, tp->part[n].h = (u16)h, tp->part[n].layer = (u16)l, tp->part[n].level = (u16)m;
                n++;
                beyond |= l | m;
            }
        tp->n = beyond ? n : 0;
        if (tp->n && !tp->tex) {
            g_guest_only = 1;
            id<MTLTexture> made = mtl_tex_for_handle_ex(pool, max, handle, NULL);
            g_guest_only = 0;
            const MTLTextureType want = f->type == 3   ? MTLTextureTypeCube
                                        : f->type == 5 ? MTLTextureType2DArray
                                        : f->type == 8 ? MTLTextureTypeCubeArray
                                                       : MTLTextureType2D;
            tp->tex = made.textureType == want && made.pixelFormat == fmt ? made : nil;
            LOG("mtl: a texture of %u layers and %u levels at %llx has %u parts that are targets%s\n", layers, levels,
                (unsigned long long)f->address, tp->n, tp->tex ? "" : ", but it could not be made");
        }
    }
    if (!tp->n || !tp->tex) return;
    id<MTLTexture> full = tp->tex.parentTexture ? tp->tex.parentTexture : tp->tex;
    id<MTLBlitCommandEncoder> blit = nil;
    tic_fmt_to_mtl(f->format, f->srgb, &bpp, &bw, &bh);
    for (u32 k = 0; k < tp->n; k++) {
        MtlTex* t = tex_part_target(tp->part[k].gva, tp->part[k].w, tp->part[k].h, bpp, full.pixelFormat);
        if (!t || t->version == tp->part[k].version || tp->part[k].level >= full.mipmapLevelCount) continue;
        if (!blit) {
            mtl_render_end();
            blit = [mtl_cmd_get() blitCommandEncoder];
        }
        [blit copyFromTexture:t->tex
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(tp->part[k].w, tp->part[k].h, 1)
                    toTexture:full
             destinationSlice:tp->part[k].layer
             destinationLevel:tp->part[k].level
            destinationOrigin:MTLOriginMake(0, 0, 0)];
        tp->part[k].version = t->version;
    }
    [blit endEncoding];
}

void mtl_tex_crop(u64 tex_pool, u32 tex_max, u32 handle) {
    const u32 idx = handle & 0xFFFFFu;
    u32 tic[8];
    if (!handle || !tex_pool || idx > tex_max || gmem_read(tex_pool + (u64)idx * 32u, tic, sizeof tic) != 0) return;
    TicFields f;
    tic_decode(tic, &f);
    if (!f.address || !f.width || !f.height) return;
    pthread_mutex_lock(&g_mtl.lock);
    tex_parts_update(tic, &f, tex_pool, tex_max, handle);
    MtlTex* t = tex_find_for_tic(&f);
    MtlTex* c = tex_crop_of(t, &f);
    if (c && c->crop_version != t->version) {
        mtl_render_end();
        id<MTLBlitCommandEncoder> blit = [mtl_cmd_get() blitCommandEncoder];
        [blit copyFromTexture:t->tex
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(c->w, c->h, 1)
                    toTexture:c->tex
             destinationSlice:0
             destinationLevel:0
            destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
        c->crop_version = t->version;
    }
    pthread_mutex_unlock(&g_mtl.lock);
}

static void tex_drop(MtlTex* t) {
    pthread_mutex_lock(&g_tex_lock);
    MtlTex** pp = &g_tex_buckets[(u32)((t->gva >> 12) & (MTL_TEX_BUCKETS - 1))];
    while (*pp && *pp != t) pp = &(*pp)->next;
    if (*pp) *pp = t->next;
    pthread_mutex_unlock(&g_tex_lock);
    if (t->crop) t->crop->tex = nil, free(t->crop);
    t->tex = nil;
    free(t);
}

static MTLTextureSwizzleChannels tic_swizzle(u32 format) {
    static const u8 map[8] = {MTLTextureSwizzleZero,  MTLTextureSwizzleZero, MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
                              MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha, MTLTextureSwizzleOne, MTLTextureSwizzleOne};
    return MTLTextureSwizzleChannelsMake(map[format >> 19 & 7], map[format >> 22 & 7], map[format >> 25 & 7],
                                         map[format >> 28 & 7]);
}
/* A buffer texture (a descriptor of header 0): texels of guest memory with no layout, which the shader fetches from a 2D
   image with rows of 2^SH_TEXEL_ROW_SHIFT texels (shader.h). A linear texture over the buffer that holds the memory shows
   them with no copy. nil when the handle is not one. int_typed: the shader reads integers. A shader that reads floats
   takes 32-bit integers as their bits. The caller holds g_mtl.lock */
id<MTLTexture> mtl_tex_texels(u64 tex_pool, u32 tex_max, u32 handle, int int_typed) {
    enum { SEEN = 256 };
    static struct { id<MTLBuffer> buf; size_t off; u32 width, format; int ints; id<MTLTexture> tex; } seen[SEEN];
    const u32 idx = handle & 0xFFFFFu;
    u32 tic[8], bpp, bw, bh;
    if (!tex_pool || idx > tex_max || gmem_read(tex_pool + (u64)idx * 32u, tic, sizeof tic) != 0) return nil;
    TicFields f;
    tic_decode(tic, &f);
    if (f.header != 0 || !f.address) return nil;
    MTLPixelFormat fmt = tic_fmt_to_mtl(f.format, 0, &bpp, &bw, &bh);
    if (!int_typed) {
        if (fmt == MTLPixelFormatR32Uint || fmt == MTLPixelFormatR32Sint) fmt = MTLPixelFormatR32Float;
        if (fmt == MTLPixelFormatRG32Uint) fmt = MTLPixelFormatRG32Float;
        if (fmt == MTLPixelFormatRGBA32Uint) fmt = MTLPixelFormatRGBA32Float;
    }
    if (fmt == MTLPixelFormatInvalid || bw != 1 || bh != 1) {
        LOG_LIMIT(8, "mtl: a buffer texture of format %#x reads as zero\n", f.format & 0xFFFFu);
        return nil;
    }
    const u32 row = 1u << SH_TEXEL_ROW_SHIFT, rows = MIN((f.buffer_width + row - 1) >> SH_TEXEL_ROW_SHIFT, 16384u);
    const u32 width = MIN(f.buffer_width, row);
    /* one row takes the length of its texels, and more rows each take a whole one */
    const size_t align = [g_mtl.device minimumLinearTextureAlignmentForPixelFormat:fmt];
    const size_t stride = align_up32(width * bpp, (u32)align), len = stride * rows;
    size_t off = 0;
    id<MTLBuffer> buf = mtl_mem_gpu_buf(f.address, len, 0, &off);
    if (!buf || off % align || off + len > buf.length) buf = mtl_mem_stage_guest(g_mtl.frame_idx % MTL_FRAMES_IN_FLIGHT, f.address, len, align, &off);
    if (!buf) return nil;
    const u32 at = (u32)((off >> 4) * 31 + width + f.format) % SEEN;
    if (seen[at].buf == buf && seen[at].off == off && seen[at].width == f.buffer_width && seen[at].format == f.format &&
        seen[at].ints == int_typed)
        return seen[at].tex;
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:width height:rows mipmapped:NO];
    td.storageMode = buf.storageMode;
    td.usage = MTLTextureUsageShaderRead;
    td.swizzle = tic_swizzle(f.format);
    id<MTLTexture> tex = [buf newTextureWithDescriptor:td offset:off bytesPerRow:stride];
    seen[at].buf = buf, seen[at].off = off, seen[at].width = f.buffer_width, seen[at].format = f.format, seen[at].ints = int_typed;
    seen[at].tex = tex;
    return tex;
}

id<MTLTexture> mtl_tex_for_handle_ex(u64 tex_pool, u32 tex_max, u32 handle, int* out_scaled) {
    if (out_scaled) *out_scaled = 0;
    u32 idx = handle & 0xFFFFFu;
    if (!tex_pool || idx > tex_max || !g_mtl.device) return g_fallback_tex;

    const u32 hidx = (u32)(((tex_pool >> 8) ^ (handle * 0x9e3779b9u)) & (MTL_HANDLE_CACHE_N - 1u));
    const u32 cur_f = g_mtl.frame_idx;
    hc_begin_frame(cur_f);
    if (!g_guest_only && g_handle_cache[hidx].frame == cur_f && g_handle_cache[hidx].pool == tex_pool &&
        g_handle_cache[hidx].handle == handle && g_handle_cache[hidx].tex) {
        if (out_scaled) *out_scaled = g_handle_cache[hidx].is_scaled;
        return g_handle_cache[hidx].tex;
    }

    u32 tic[8];
    if (gmem_read(tex_pool + (u64)idx * 32u, tic, sizeof tic) != 0) {
        return g_fallback_tex;
    }
    TicFields f;
    tic_decode(tic, &f);
    if (!f.address || !f.width || !f.height) {
        hc_put(hidx, tex_pool, handle, cur_f, 0, g_fallback_tex);
        return g_fallback_tex;
    }

    if (!g_guest_only && (f.levels > 1 || f.type == 3 || f.type == 8)) {
        const TexParts* tp = tex_parts_slot(tic);
        if (tp->n && tp->tex && !memcmp(tp->tic, tic, sizeof tic)) {
            hc_put(hidx, tex_pool, handle, cur_f, 0, tp->tex);
            return tp->tex;
        }
    }

    /* Fast path: if a render target or uploaded texture already lives at this address, reuse it */
    const u32 fmt7 = f.format & 0x7Fu;
    MtlTex* existing = tex_find_for_tic(&f);
    if (existing && existing->uploaded && tex_upload_is_stale(existing)) {
        atomic_fetch_add_explicit(&g_tex_restale, 1, memory_order_relaxed);
        tex_drop(existing);
        existing = NULL;
    }
    if (existing && existing->tex) {
        existing->last_used_frame = g_mtl.frame_idx;
        MtlTex* crop = tex_crop_of(existing, &f);
        if (crop && crop->crop_version == existing->version) existing = crop;
        if (!existing->uploaded && f.type == 5 && f.depth > 1u && f.header == 3) {
            id<MTLTexture> arr = mtl_tex_rt_array(existing, f.depth, f.block_h);
            if (arr) {
                if (out_scaled) *out_scaled = 0;
                hc_put(hidx, tex_pool, handle, cur_f, 0, arr);
                return arr;
            }
        }
        atomic_fetch_add_explicit(&g_tex_cache_hits, 1, memory_order_relaxed);
        const u8 sc = (existing->orig_w && existing->orig_w != existing->w) ? 1 : 0;
        if (existing->is_depth && fmt7 == 0x0Eu) {
            if (existing->mtl_fmt == MTLPixelFormatDepth32Float_Stencil8) {
                if (!existing->stencil_view) {
                    existing->stencil_view = [existing->tex newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8];
                }
                if (!existing->stencil_f32_tex) {
                    MTLTextureDescriptor* sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float
                                                                                                  width:existing->tex.width
                                                                                                 height:existing->tex.height
                                                                                              mipmapped:NO];
                    sd.storageMode = MTLStorageModePrivate;
                    sd.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
                    existing->stencil_f32_tex = [g_mtl.device newTextureWithDescriptor:sd];
                    existing->stencil_dirty = 1;
                }
                if (existing->stencil_f32_tex) {
                    if (out_scaled) *out_scaled = sc;
                    hc_put(hidx, tex_pool, handle, cur_f, sc, existing->stencil_f32_tex);
                    return existing->stencil_f32_tex;
                }
            }
            static id<MTLTexture> s_zero = nil;
            if (!s_zero) {
                MTLTextureDescriptor* zd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:1 height:1 mipmapped:NO];
                zd.storageMode = MTLStorageModeShared;
                zd.usage = MTLTextureUsageShaderRead;
                s_zero = [g_mtl.device newTextureWithDescriptor:zd];
                const u32 z = 0u;
                if (s_zero) [s_zero replaceRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0 withBytes:&z bytesPerRow:4];
            }
            if (s_zero) {
                hc_put(hidx, tex_pool, handle, cur_f, 0, s_zero);
                return s_zero;
            }
        }
        if (existing->is_depth && fmt7 == 0x29u && ((f.format >> 19) & 7u) == 3u) {
            id<MTLTexture> dv = [existing->tex newTextureViewWithPixelFormat:existing->mtl_fmt
                                                                textureType:MTLTextureType2D
                                                                     levels:NSMakeRange(0, 1)
                                                                     slices:NSMakeRange(0, 1)
                                                                    swizzle:MTLTextureSwizzleChannelsMake(
                                                                        MTLTextureSwizzleRed,
                                                                        MTLTextureSwizzleZero,
                                                                        MTLTextureSwizzleZero,
                                                                        MTLTextureSwizzleOne)];
            if (dv) {
                if (out_scaled) *out_scaled = sc;
                hc_put(hidx, tex_pool, handle, cur_f, sc, dv);
                return dv;
            }
        }
        if (out_scaled) *out_scaled = sc;
        hc_put(hidx, tex_pool, handle, cur_f, sc, existing->tex);
        return existing->tex;
    }

    /* 2D (1, 7), 3D (2), cube (3), 2D array (5) and cube array (8) */
    const int is_3d = (f.type == 2);
    const int is_cubes = (f.type == 8); /* an array of cubes: depth counts the cubes */
    const int is_cube = (f.type == 3 || is_cubes);
    const int is_arr = (f.type == 5);
    if (f.type != 1 && f.type != 7 && !is_3d && !is_cube && !is_arr) {
        LOG_LIMIT(16, "mtl: tex-skip type=%u fmt=%#x hdr=%u %ux%u\n", f.type, fmt7, f.header, f.width, f.height);
        hc_put(hidx, tex_pool, handle, cur_f, 0, g_fallback_tex);
        return g_fallback_tex;
    }
    if (f.header != 2 && f.header != 3) {
        LOG_LIMIT(16, "mtl: tex-skip hdr=%u type=%u fmt=%#x %ux%u\n", f.header, f.type, fmt7, f.width, f.height);
        hc_put(hidx, tex_pool, handle, cur_f, 0, g_fallback_tex);
        return g_fallback_tex;
    }
    const u32 layers = is_cubes ? 6u * f.depth : is_cube ? 6u : is_arr ? f.depth : 1u;
    const u32 d3 = is_3d ? f.depth : 1u;
    if ((fmt7 == 0x29u || fmt7 == 0x0Eu) && f.width >= 1280u) {
        hc_put(hidx, tex_pool, handle, cur_f, 0, g_fallback_tex);
        return g_fallback_tex;
    }
    if (f.width > 4096 || f.height > 4096 || d3 > 512 || layers > 256 || !layers || !d3) {
        return g_fallback_tex;
    }

    const u64 t0 = plat_ns();
    u32 bpp = 4, bw = 1, bh = 1;
    const u32 ctype = (f.format >> 7) & 7u;
    u32 tc_bytes = 0;
    MTLPixelFormat pfmt = mtl_supports_bc() ? MTLPixelFormatInvalid : mtl_tc_format(fmt7, ctype, f.srgb, &tc_bytes);
    const int tc = pfmt != MTLPixelFormatInvalid;
    if (tc) {
        bw = bh = 4;
        bpp = tc_bytes;
    } else {
        pfmt = tic_fmt_to_mtl(f.format, f.srgb, &bpp, &bw, &bh);
    }
    if (pfmt == MTLPixelFormatInvalid) {
        LOG_LIMIT(4, "mtl: tex-skip unsupported fmt=%#x srgb=%u w0=%08x %ux%u hdr=%u\n",
                  fmt7, f.srgb, f.format, f.width, f.height, f.header);
        return g_fallback_tex;
    }

    const u32 blocks_w = (f.width + bw - 1u) / bw;
    const u32 blocks_h = (f.height + bh - 1u) / bh;
    const u32 row_bytes = blocks_w * bpp;
    u32 bhl = f.block_h, bdl = is_3d ? f.block_d : 0u;
    if (f.header == 3) {
        u32 gy = (blocks_h + 7u) / 8u;
        while (bhl > 0 && gy <= (1u << (bhl - 1))) bhl--;
        while (bdl > 0 && d3 <= (1u << (bdl - 1))) bdl--;
    }
    const size_t slice_src_bytes = (f.header == 3)
        ? (size_t)bl_gobs_x(row_bytes) * bl_block_rows(blocks_h, bhl) *
          (((size_t)d3 + (1ull << bdl) - 1ull) >> bdl) * bl_block_size(bhl, bdl)
        : (size_t)(f.pitch ? f.pitch : row_bytes) * blocks_h * d3;
    u32 upload_levels = 1u;
    size_t mip_offs[16] = {0};
    const int unpacked = fmt7 == 0x0Eu || fmt7 == 0x29u || fmt7 == 0x2Au || fmt7 == 0x2Bu; /* below, level 0 alone */
    if (f.type != 7 && f.header == 3 && !is_3d && !unpacked && f.levels > 1u) {
        u32 md = (f.width > f.height) ? f.width : f.height;
        u32 mm = 1u;
        while ((1u << mm) <= md && mm < 16u) mm++;
        upload_levels = (f.levels <= mm) ? f.levels : mm;
    }
    const size_t layer_stride = (layers > 1u || upload_levels > 1u)
        ? (f.header == 3
           ? mtl_bl_layer_bytes(f.width, f.height, d3, bw, bh, bpp, f.block_h, f.block_d, f.tile_w,
                                upload_levels > 1u ? upload_levels : f.levels,
                                upload_levels > 1u ? mip_offs : NULL)
           : slice_src_bytes)
        : slice_src_bytes;
    const size_t src_bytes = (upload_levels > 1u)
        ? ((size_t)layers * layer_stride)
        : (layers > 1u)
        ? ((size_t)(layers - 1u) * layer_stride + slice_src_bytes)
        : slice_src_bytes;
    if (!src_bytes || src_bytes > 64u * 1024u * 1024u) return g_fallback_tex;

    u8* src = (u8*)malloc(src_bytes);
    if (!src) return g_fallback_tex;
    /* all before the bytes are read: a write from here on makes the next check find the texture old */
    const u8* up_host = gmem_cpu_bytes(f.address, src_bytes);
    const u64 up_gen = gpu_mem_generation();
    vk_lock();
    if (up_host) (void)vk_ww_take(up_host, src_bytes);
    const u32 up_epoch = vk_ww_epoch(), up_written = vk_ww_now();
    vk_unlock();
    if (gmem_read(f.address, src, src_bytes) != 0) /* an unmapped page reads as zero: the rest is still the texture */
        LOG_LIMIT(16, "mtl: texture runs past its mapping addr=%llx sz=%zu type=%u %ux%u\n",
                  (unsigned long long)f.address, src_bytes, f.type, f.width, f.height);

    const size_t lin_slice_bytes = (size_t)row_bytes * blocks_h * d3;
    u8* linear = src;
    u8* tmp = NULL;
    u32 upload_pitch = f.pitch ? f.pitch : row_bytes;
    u64 upload_bytes = (u64)lin_slice_bytes * layers;
    if (f.header == 3 || layers > 1u) {
        tmp = (u8*)malloc(lin_slice_bytes * layers);
        if (!tmp) {
            free(src);
            return g_fallback_tex;
        }
        for (u32 l = 0; l < layers; l++) {
            const u8* lsrc = src + (size_t)l * layer_stride;
            u8* ldst = tmp + (size_t)l * lin_slice_bytes;
            if (f.header == 3) {
                if (upload_levels <= 1u) {
                    unswizzle_tex_bl_3d(ldst, lsrc, row_bytes, blocks_h, d3, f.block_h, is_3d ? f.block_d : 0u);
                }
            } else {
                const u32 sp = f.pitch ? f.pitch : row_bytes;
                for (u32 y = 0; y < blocks_h * d3; y++) {
                    memcpy(ldst + (size_t)y * row_bytes, lsrc + (size_t)y * sp, row_bytes);
                }
            }
        }
        linear = tmp;
        upload_pitch = row_bytes;
    }
    if (unpacked) {
        const size_t ntexels = (size_t)f.width * f.height * d3 * layers;
        u32* words = (u32*)linear;
        float* fdst = (float*)linear;
        const int hi24 = (fmt7 == 0x0Eu || fmt7 == 0x29u);
        for (size_t i = 0; i < ntexels; i++) {
            u32 v = words[i];
            u32 z24 = hi24 ? (v >> 8) : (v & 0xFFFFFFu);
            fdst[i] = (float)z24 / 16777215.0f;
        }
    }

    @autoreleasepool {
        MTLTextureType texType = is_3d ? MTLTextureType3D
                               : is_cubes ? MTLTextureTypeCubeArray
                               : is_cube ? MTLTextureTypeCube
                               : is_arr ? MTLTextureType2DArray
                               : MTLTextureType2D;
        MTLTextureDescriptor* td = [[MTLTextureDescriptor alloc] init];
        td.textureType = texType;
        td.pixelFormat = pfmt;
        td.width = f.width;
        td.height = f.height;
        td.depth = d3;
        td.arrayLength = is_arr ? layers : is_cubes ? f.depth : 1u;
        td.mipmapLevelCount = upload_levels;
        td.storageMode = tc ? MTLStorageModePrivate : MTLStorageModeShared;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [g_mtl.device newTextureWithDescriptor:td];
        if (!tex) {
            free(tmp);
            free(src);
            return g_fallback_tex;
        }
        if (tc) {
            const u32 n = is_3d ? d3 : layers * upload_levels;
            size_t total = 0;
            MtlTcLevel* lv = calloc(n, sizeof *lv);
            for (u32 i = 0; lv && i < n; i++) {
                const u32 m = is_3d ? 0 : i % upload_levels;
                lv[i] = (MtlTcLevel){.at = total, .w = MAX(f.width >> m, 1u), .h = MAX(f.height >> m, 1u),
                                     .slice = is_3d ? 0 : i / upload_levels, .level = m, .z = is_3d ? i : 0};
                total += ((size_t)((lv[i].w + 3u) / 4u) * ((lv[i].h + 3u) / 4u) * bpp + 255u) & ~(size_t)255u;
            }
            id<MTLBuffer> in = lv ? [g_mtl.device newBufferWithLength:total options:MTLResourceStorageModeShared] : nil;
            for (u32 i = 0; in && i < n; i++) {
                const u32 rb = (lv[i].w + 3u) / 4u * bpp, rows = (lv[i].h + 3u) / 4u;
                u8* to = (u8*)in.contents + lv[i].at;
                if (upload_levels > 1u) {
                    unswizzle_tex_bl_3d(to, src + (size_t)lv[i].slice * layer_stride + mip_offs[lv[i].level], rb, rows, 1u,
                                        f.block_h, 0u);
                } else {
                    const u8* from = linear + (size_t)i * upload_pitch * blocks_h;
                    for (u32 y = 0; y < rows; y++) memcpy(to + (size_t)y * rb, from + (size_t)y * upload_pitch, rb);
                }
            }
            if (!in || !mtl_tc_upload(tex, fmt7, ctype, in, lv, n))
                LOG_LIMIT(4, "mtl: a texture of format %#x was not converted\n", fmt7);
            free(lv);
        } else if (is_3d) {
            [tex replaceRegion:MTLRegionMake3D(0, 0, 0, f.width, f.height, d3)
                   mipmapLevel:0
                         slice:0
                     withBytes:linear
                   bytesPerRow:upload_pitch
                 bytesPerImage:(NSUInteger)upload_pitch * blocks_h];
        } else if (upload_levels > 1u) {
            for (u32 l = 0; l < layers; l++) {
                for (u32 m = 0; m < upload_levels; m++) {
                    const u32 mw = (f.width >> m) ? (f.width >> m) : 1u;
                    const u32 mh = (f.height >> m) ? (f.height >> m) : 1u;
                    const u32 mbw = (mw + bw - 1u) / bw;
                    const u32 mbh = (mh + bh - 1u) / bh;
                    const u32 mrb = mbw * bpp;
                    const u8* msrc = src + (size_t)l * layer_stride + mip_offs[m];
                    unswizzle_tex_bl_3d(tmp, msrc, mrb, mbh, 1u, f.block_h, 0u);
                    [tex replaceRegion:MTLRegionMake2D(0, 0, mw, mh)
                           mipmapLevel:m
                                 slice:l
                             withBytes:tmp
                           bytesPerRow:mrb
                         bytesPerImage:0];
                }
            }
        } else {
            const size_t slice_lin = (size_t)upload_pitch * blocks_h;
            for (u32 l = 0; l < layers; l++) {
                [tex replaceRegion:MTLRegionMake2D(0, 0, f.width, f.height)
                       mipmapLevel:0
                             slice:l
                         withBytes:linear + (size_t)l * slice_lin
                       bytesPerRow:upload_pitch
                     bytesPerImage:0];
            }
        }
        int skip_bucket_cache = 0;
        if (f.header == 2 && !is_3d && !is_cube && !is_arr && upload_bytes >= 4096u) {
            if (pfmt == MTLPixelFormatR8Unorm) {
                skip_bucket_cache = 1;
            } else {
                int any_nz = 0;
                for (size_t k = 0; k < upload_bytes; k += 256u) {
                    if (linear[k]) { any_nz = 1; break; }
                }
                if (!any_nz) skip_bucket_cache = 1;
            }
        }
        free(tmp);
        free(src);
        mtl_slow(MTL_SLOW_TEXTURE, t0);
        if (is_3d || is_cube || is_arr) {
            LOG_LIMIT(16, "mtl: tex-3d/cube type=%u fmt=%#x(pfmt=%lu) hdr=%u %ux%ux%u layers=%u bl=(%u,%u) base=%u\n",
                      f.type, fmt7, (unsigned long)pfmt, f.header, f.width, f.height, d3, layers,
                      f.block_h, f.block_d, f.base_level);
        }
        /* Apply Maxwell TIC component swizzle (bits 19..30 of word 0) */
        u32 sx = (f.format >> 19) & 7u;
        u32 sy = (f.format >> 22) & 7u;
        u32 sz = (f.format >> 25) & 7u;
        u32 sw = (f.format >> 28) & 7u;
        if (fmt7 == 0x0Eu || fmt7 == 0x29u) {
            /* Depth was unpacked into R of R32Float; map TIC G (depth) -> R */
            if (sx == 3u) sx = 2u;
            if (sy == 3u) sy = 2u;
            if (sz == 3u) sz = 2u;
            if (sw == 3u) sw = 2u;
        }
        /* the levels that the view shows: a texture that the game streams names the ones that are in memory */
        const u32 lv0 = MIN(f.base_level, upload_levels - 1u), lv1 = MIN(MAX(f.max_level, lv0), upload_levels - 1u);
        if (sx != 2 || sy != 3 || sz != 4 || sw != 5 || lv0 || lv1 + 1u != upload_levels) {
            static const MTLTextureSwizzle map[8] = {
                MTLTextureSwizzleZero,  /* 0: ZERO */
                MTLTextureSwizzleZero,  /* 1: ZERO (unused/int) */
                MTLTextureSwizzleRed,   /* 2: R */
                MTLTextureSwizzleGreen, /* 3: G */
                MTLTextureSwizzleBlue,  /* 4: B */
                MTLTextureSwizzleAlpha, /* 5: A */
                MTLTextureSwizzleOne,   /* 6: ONE_INT */
                MTLTextureSwizzleOne    /* 7: ONE_FLOAT */
            };
            MTLTextureSwizzleChannels swz = MTLTextureSwizzleChannelsMake(map[sx], map[sy], map[sz], map[sw]);
            id<MTLTexture> view = [tex newTextureViewWithPixelFormat:pfmt
                                                       textureType:texType
                                                            levels:NSMakeRange(lv0, lv1 - lv0 + 1u)
                                                            slices:NSMakeRange(0, layers)
                                                           swizzle:swz];
            if (view) tex = view;
        }
        atomic_fetch_add_explicit(&g_tex_upload_bytes, upload_bytes, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_tex_cache_misses, 1, memory_order_relaxed);
        hc_put(hidx, tex_pool, handle, cur_f, 0, tex);

        MtlTex* entry = skip_bucket_cache ? NULL : (MtlTex*)calloc(1, sizeof *entry);
        if (entry) {
            entry->gva = f.address;
            entry->w = f.width;
            entry->h = f.height;
            entry->nvn_fmt = f.format;
            entry->mtl_fmt = pfmt;
            entry->tex = tex;
            entry->last_used_frame = g_mtl.frame_idx;
            entry->uploaded = 1;
            entry->up_type = f.type;
            entry->up_depth = f.depth;
            entry->up_levels = f.levels;
            entry->up_view = f.base_level | f.max_level << 4;
            entry->up_written = up_written;
            entry->up_epoch = up_epoch;
            entry->up_gen = up_gen;
            entry->up_size = src_bytes;
            entry->up_host = up_host;
            u32 bucket = (u32)((f.address >> 12) & (MTL_TEX_BUCKETS - 1));
            pthread_mutex_lock(&g_tex_lock);
            entry->next = g_tex_buckets[bucket];
            g_tex_buckets[bucket] = entry;
            pthread_mutex_unlock(&g_tex_lock);
        }
        return tex;
    }
}

id<MTLTexture> mtl_tex_for_handle(u64 tex_pool, u32 tex_max, u32 handle) {
    return mtl_tex_for_handle_ex(tex_pool, tex_max, handle, NULL);
}

/* A render target that a program writes: the same pixels in a texture with ShaderWrite, which takes its place. A
   draw and a dispatch ask for their images before they open an encoder, so the open pass here is an earlier one's */
static void made_writable(MtlTex* t) {
    mtl_render_end();
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:t->tex.pixelFormat
                                                                                   width:t->tex.width
                                                                                  height:t->tex.height
                                                                               mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = t->tex.usage | MTLTextureUsageShaderWrite;
    id<MTLTexture> to = [g_mtl.device newTextureWithDescriptor:td];
    if (!to) return;
    id<MTLBlitCommandEncoder> blit = [mtl_cmd_get() blitCommandEncoder];
    [blit copyFromTexture:t->tex toTexture:to];
    [blit endEncoding];
    for (u32 i = 0; i < MTL_HANDLE_CACHE_N; i++)
        if (g_handle_cache[i].tex == t->tex) g_handle_cache[i].tex = nil;
    t->tex = to;
}

/* The texture that a program writes as a storage image: one for the address, size and format of the TIC, which later
   samples of the same address find (tex_find_for_tic). It starts at zero: guest memory's bytes are not read into it.
   nil for a kind that Metal has no writable texture for. */
id<MTLTexture> mtl_tex_image(u64 tex_pool, u32 tex_max, u32 handle) {
    const u32 idx = handle & 0xFFFFFu;
    u32 tic[8];
    if (!tex_pool || !handle || idx > tex_max || gmem_read(tex_pool + (u64)idx * 32u, tic, sizeof tic) != 0) return nil;
    TicFields f;
    tic_decode(tic, &f);
    const int is_3d = f.type == 2, is_arr = f.type == 5;
    if (!f.address || !f.width || !f.height || (!is_3d && !is_arr && f.type != 1 && f.type != 7)) {
        LOG_LIMIT(4, "mtl: a storage image of type %u is not written\n", f.type);
        return nil;
    }
    u32 bpp, bw, bh;
    const MTLPixelFormat fmt = tic_fmt_to_mtl(f.format, 0, &bpp, &bw, &bh);
    if (fmt == MTLPixelFormatInvalid || bw != 1 || bh != 1) {
        LOG_LIMIT(4, "mtl: a storage image of format %#x is not written\n", f.format & 0x7Fu);
        return nil;
    }
    const MTLTextureType type = is_3d ? MTLTextureType3D : is_arr ? MTLTextureType2DArray : MTLTextureType2D;
    const u32 bucket = (u32)((f.address >> 12) & (MTL_TEX_BUCKETS - 1));
    id<MTLTexture> found = nil;
    MtlTex* target = NULL;
    pthread_mutex_lock(&g_tex_lock);
    for (MtlTex* t = g_tex_buckets[bucket]; t && !found; t = t->next)
        if (t->gva == f.address && !t->uploaded && t->w == f.width && t->h == f.height && t->mtl_fmt == fmt && t->tex &&
            t->tex.textureType == type &&
            (is_3d ? t->tex.depth : t->tex.arrayLength) >= (is_3d || is_arr ? f.depth : 1u)) {
            t->last_used_frame = g_mtl.frame_idx;
            found = t->tex;
            target = t;
        }
    pthread_mutex_unlock(&g_tex_lock);
    if (found && !(found.usage & MTLTextureUsageShaderWrite)) {
        made_writable(target);
        found = target->tex;
    }
    if (found) return found;
    @autoreleasepool {
        MTLTextureDescriptor* td = [[MTLTextureDescriptor alloc] init];
        td.textureType = type;
        td.pixelFormat = fmt;
        td.width = f.width;
        td.height = f.height;
        td.depth = is_3d ? f.depth : 1u;
        td.arrayLength = is_arr ? f.depth : 1u;
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        if (!is_3d && !is_arr) td.usage |= MTLTextureUsageRenderTarget;
        id<MTLTexture> tex = [g_mtl.device newTextureWithDescriptor:td];
        if (tex) tex_zero(tex);
        MtlTex* e = tex ? (MtlTex*)calloc(1, sizeof *e) : NULL;
        if (!e) return nil;
        LOG_LIMIT(16, "mtl: storage image %llx %ux%ux%u type=%u fmt=%#x\n", (unsigned long long)f.address, f.width, f.height,
                  f.depth, f.type, f.format & 0x7Fu);
        e->gva = f.address;
        e->w = e->orig_w = f.width;
        e->h = e->orig_h = f.height;
        e->nvn_fmt = f.format;
        e->mtl_fmt = fmt;
        e->tex = tex;
        e->last_used_frame = g_mtl.frame_idx;
        pthread_mutex_lock(&g_tex_lock);
        e->next = g_tex_buckets[bucket];
        g_tex_buckets[bucket] = e;
        pthread_mutex_unlock(&g_tex_lock);
        /* samples of this frame that found guest memory's copy look again */
        for (u32 i = 0; i < MTL_HANDLE_CACHE_N; i++)
            if (g_handle_cache[i].pool == tex_pool && (g_handle_cache[i].handle & 0xFFFFFu) == idx) g_handle_cache[i].tex = nil;
        return tex;
    }
}
