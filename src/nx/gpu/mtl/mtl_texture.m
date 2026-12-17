/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Native Metal render target & texture cache: NVN/Maxwell RT/zeta format codes -> MTLPixelFormat, private GPU
   render targets with ShaderRead|ShaderWrite|RenderTarget usage, and lookup by guest VA. */
#import "nx/gpu/mtl/mtl_internal.h"
#include "nx/gpu/mtl/mtl_bcn.h"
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
    __unsafe_unretained id<MTLTexture> tex;
} MtlHandleCache;
static MtlHandleCache g_handle_cache[MTL_HANDLE_CACHE_N];
static pthread_mutex_t g_tex_lock = PTHREAD_MUTEX_INITIALIZER;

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
                t->tex = nil;
                free(t);
            } else {
                pp = &t->next;
            }
        }
    }
    pthread_mutex_unlock(&g_tex_lock);
}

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
id<MTLSamplerState> mtl_sampler_for_tsc(u64 pool, u32 max, u32 idx) {
    u32 tsc[8];
    if (!pool || idx > max || gmem_read(pool + (u64)idx * 32u, tsc, sizeof tsc) != 0) return g_default_sampler;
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
        const int is_srgb_fmt = (fmt == MTLPixelFormatRGBA8Unorm_sRGB || fmt == MTLPixelFormatBGRA8Unorm_sRGB);
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead |
                   ((is_depth || is_srgb_fmt) ? 0 : MTLTextureUsageShaderWrite);

        id<MTLTexture> tex = [g_mtl.device newTextureWithDescriptor:td];
        if (!tex) {
            WARN_LIMIT(8, "mtl: failed to create RT texture %ux%u fmt=%#x\n", w, h, s->format);
            return NULL;
        }
        tex.label = [NSString stringWithFormat:@"snx_rt_%llx_%ux%u", (unsigned long long)s->gva, w, h];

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
#if !TARGET_OS_IPHONE
    return 1;
#else
    static int cached = -1;
    if (cached < 0) {
        if (@available(iOS 16.4, *)) {
            cached = (g_mtl.device && [g_mtl.device supportsBCTextureCompression]) ? 1 : 0;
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
static u32 mtl_fmt_bytes(MTLPixelFormat f) {
    switch (f) {
    case MTLPixelFormatR8Unorm: return 1;
    case MTLPixelFormatRGBA16Float: return 8;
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
        td.usage = bt.usage | MTLTextureUsagePixelFormatView;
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

id<MTLTexture> mtl_tex_for_handle_ex(u64 tex_pool, u32 tex_max, u32 handle, int* out_scaled) {
    if (out_scaled) *out_scaled = 0;
    u32 idx = handle & 0xFFFFFu;
    if (!tex_pool || idx > tex_max || !g_mtl.device) return g_fallback_tex;

    const u32 hidx = (u32)(((tex_pool >> 8) ^ (handle * 0x9e3779b9u)) & (MTL_HANDLE_CACHE_N - 1u));
    const u32 cur_f = g_mtl.frame_idx;
    if (g_handle_cache[hidx].frame == cur_f && g_handle_cache[hidx].pool == tex_pool &&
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
        g_handle_cache[hidx] = (MtlHandleCache){ tex_pool, handle, cur_f, 0, g_fallback_tex };
        return g_fallback_tex;
    }

    /* Fast path: if a render target or uploaded texture already lives at this address, reuse it */
    const u32 fmt7 = f.format & 0x7Fu;
    MtlTex* existing = mtl_tex_find_by_gva(f.address, f.width, f.height);
    if (!existing) existing = mtl_tex_find_by_gva(f.address, 0, 0);
    if (existing && existing->tex) {
        existing->last_used_frame = g_mtl.frame_idx;
        if (f.type == 5 && f.depth > 1u && f.header == 3) {
            id<MTLTexture> arr = mtl_tex_rt_array(existing, f.depth, f.block_h);
            if (arr) {
                if (out_scaled) *out_scaled = 0;
                g_handle_cache[hidx] = (MtlHandleCache){ tex_pool, handle, cur_f, 0, arr };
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
                    g_handle_cache[hidx] = (MtlHandleCache){ tex_pool, handle, cur_f, sc, existing->stencil_f32_tex };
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
                g_handle_cache[hidx] = (MtlHandleCache){ tex_pool, handle, cur_f, 0, s_zero };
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
                g_handle_cache[hidx] = (MtlHandleCache){ tex_pool, handle, cur_f, sc, dv };
                return dv;
            }
        }
        if (out_scaled) *out_scaled = sc;
        g_handle_cache[hidx] = (MtlHandleCache){ tex_pool, handle, cur_f, sc, existing->tex };
        return existing->tex;
    }

    /* Support 2D (1,7), 3D (2), Cube (3), and 2D Array (5) */
    const int is_3d = (f.type == 2);
    const int is_cube = (f.type == 3);
    const int is_arr = (f.type == 5);
    if (f.type != 1 && f.type != 7 && !is_3d && !is_cube && !is_arr) {
        LOG_LIMIT(16, "mtl: tex-skip type=%u fmt=%#x hdr=%u %ux%u\n", f.type, fmt7, f.header, f.width, f.height);
        g_handle_cache[hidx] = (MtlHandleCache){ tex_pool, handle, cur_f, 0, g_fallback_tex };
        return g_fallback_tex;
    }
    if (f.header != 2 && f.header != 3) {
        LOG_LIMIT(16, "mtl: tex-skip hdr=%u type=%u fmt=%#x %ux%u\n", f.header, f.type, fmt7, f.width, f.height);
        g_handle_cache[hidx] = (MtlHandleCache){ tex_pool, handle, cur_f, 0, g_fallback_tex };
        return g_fallback_tex;
    }
    const u32 layers = is_cube ? 6u : is_arr ? f.depth : 1u;
    const u32 d3 = is_3d ? f.depth : 1u;
    if ((fmt7 == 0x29u || fmt7 == 0x0Eu) && f.width >= 1280u) {
        g_handle_cache[hidx] = (MtlHandleCache){ tex_pool, handle, cur_f, 0, g_fallback_tex };
        return g_fallback_tex;
    }
    if (f.width > 4096 || f.height > 4096 || d3 > 512 || layers > 256 || !layers || !d3) {
        return g_fallback_tex;
    }

    u32 bpp = 4, bw = 1, bh = 1;
    int ios_bcn = 0;
#if TARGET_OS_IPHONE
    if (!mtl_supports_bc() &&
        (fmt7 == 0x24 || fmt7 == 0x25 || fmt7 == 0x26 || fmt7 == 0x27 || fmt7 == 0x28 || fmt7 == 0x17)) {
        ios_bcn = 1;
        bw = 4;
        bh = 4;
        bpp = (fmt7 == 0x24 || fmt7 == 0x27) ? 8 : 16;
    }
#endif
    MTLPixelFormat pfmt = ios_bcn
        ? ((fmt7 == 0x27) ? MTLPixelFormatR8Unorm
           : (fmt7 == 0x28) ? MTLPixelFormatRG8Unorm
           : (f.srgb ? MTLPixelFormatRGBA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm))
        : tic_fmt_to_mtl(f.format, f.srgb, &bpp, &bw, &bh);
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
    if (is_cube && f.header == 3 && !is_3d && !ios_bcn && f.levels > 1u) {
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
    if (gmem_read(f.address, src, src_bytes) != 0) {
        LOG_LIMIT(16, "mtl: tex-skip gmem_read fail addr=%llx sz=%zu type=%u %ux%u\n",
                  (unsigned long long)f.address, src_bytes, f.type, f.width, f.height);
        free(src);
        return g_fallback_tex;
    }

    const size_t lin_slice_bytes = (size_t)row_bytes * blocks_h * d3;
    u8* linear = src;
    u8* tmp = NULL;
    u8* dec = NULL;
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
    if (fmt7 == 0x0Eu || fmt7 == 0x29u || fmt7 == 0x2Au || fmt7 == 0x2Bu) {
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
#if TARGET_OS_IPHONE
    if (ios_bcn) {
        const u32 out_bpp = (fmt7 == 0x27) ? 1u : (fmt7 == 0x28) ? 2u : 4u;
        const size_t dec_slice = (size_t)f.width * f.height * out_bpp;
        const size_t dec_bytes = dec_slice * layers * d3;
        dec = (u8*)malloc(dec_bytes);
        if (!dec) {
            free(tmp);
            free(src);
            return g_fallback_tex;
        }
        for (u32 l = 0; l < layers * d3; l++) {
            const u8* lsrc = linear + (size_t)l * row_bytes * blocks_h;
            u8* ldst = dec + (size_t)l * dec_slice;
            switch (fmt7) {
            case 0x24: bcn_decode_bc1_to_rgba8(ldst, lsrc, f.width, f.height); break;
            case 0x25: bcn_decode_bc2_to_rgba8(ldst, lsrc, f.width, f.height); break;
            case 0x26: bcn_decode_bc3_to_rgba8(ldst, lsrc, f.width, f.height); break;
            case 0x27: bcn_decode_bc4_to_r8(ldst, lsrc, f.width, f.height); break;
            case 0x28: bcn_decode_bc5_to_rg8(ldst, lsrc, f.width, f.height); break;
            case 0x17: bcn_decode_bc7_to_rgba8(ldst, lsrc, f.width, f.height); break;
            }
        }
        linear = dec;
        upload_pitch = f.width * out_bpp;
        upload_bytes = dec_bytes;
    }
#endif

    @autoreleasepool {
        MTLTextureType texType = is_3d ? MTLTextureType3D
                               : is_cube ? MTLTextureTypeCube
                               : is_arr ? MTLTextureType2DArray
                               : MTLTextureType2D;
        MTLTextureDescriptor* td = [[MTLTextureDescriptor alloc] init];
        td.textureType = texType;
        td.pixelFormat = pfmt;
        td.width = f.width;
        td.height = f.height;
        td.depth = d3;
        td.arrayLength = is_arr ? layers : 1u;
        td.mipmapLevelCount = upload_levels;
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [g_mtl.device newTextureWithDescriptor:td];
        if (!tex) {
            free(dec);
            free(tmp);
            free(src);
            return g_fallback_tex;
        }
        if (is_3d) {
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
            const size_t slice_lin = (size_t)upload_pitch * (ios_bcn ? f.height : blocks_h);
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
        free(dec);
        free(tmp);
        free(src);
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
        if (sx != 2 || sy != 3 || sz != 4 || sw != 5) {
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
                                                            levels:NSMakeRange(0, upload_levels)
                                                            slices:NSMakeRange(0, layers)
                                                           swizzle:swz];
            if (view) tex = view;
        }
        atomic_fetch_add_explicit(&g_tex_upload_bytes, upload_bytes, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_tex_cache_misses, 1, memory_order_relaxed);

        MtlTex* entry = skip_bucket_cache ? NULL : (MtlTex*)calloc(1, sizeof *entry);
        if (entry) {
            entry->gva = f.address;
            entry->w = f.width;
            entry->h = f.height;
            entry->nvn_fmt = f.format;
            entry->mtl_fmt = pfmt;
            entry->tex = tex;
            entry->last_used_frame = g_mtl.frame_idx;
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
