/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* BCn textures for a GPU that does not sample them (the iPhones), encoded again on the GPU as they load by the shader
   of the Vulkan renderer (gpu/texture/texconv.comp, vk/texconv.c): BC1, BC2, BC3 and BC7 as ASTC 4x4, BC4 and BC5 as
   EAC, and BC6H as half floats. native_bc=0 takes this path on a GPU that samples BCn too, to compare the two. */
#import "nx/gpu/mtl/mtl_internal.h"
#include "nx/gpu/texture/texconv_modes.glsl"
#include "nx/gpu/texture/texconv_spv.h" /* compiled from texconv.comp by the build (cmake/glsl.cmake) */
#include "nx/runtime/platform/log.h"
#include <spirv_cross_c.h>

/* texconv.comp's push constants, member for member */
typedef struct {
    u32 mode, units, rows, in_pitch, out_pitch, st_pitch, in_bias, out_bias, st_bias, zfloat;
    u32 remap, const_a, const_b, line_out;
} TcParams;

enum { TC_PLAIN, TC_ETC2, TC_ASTC_A, TC_ASTC_B, TC_ASTC_C, TC_PIPES };
typedef struct {
    id<MTLComputePipelineState> pso;
    u32 slot[4]; /* the Metal buffer indices of Src, Dst, Work and the push constants */
    int tried;
} TcPipe;
static TcPipe g_tc_pipe[TC_PIPES];
/* the last conversion that the GPU ended: at most TC_IN_FLIGHT are under way, as the memory of a phone holds their
   buffers. An event and not a completion handler, because a draw converts with g_mtl.lock, which the handlers take */
static id<MTLSharedEvent> g_tc_done;
static u64 g_tc_last;
#define TC_IN_FLIGHT 8
#define TC_WORK_HEAD 32u

static const TcPipe* tc_pipe(int which) {
    static const u32* const code[TC_PIPES] = {texconv_spv, texconv_etc2_spv, texconv_astc_spv, texconv_astc_b_spv,
                                              texconv_astc_c_spv};
    static const u64* const size[TC_PIPES] = {&texconv_spv_size, &texconv_etc2_spv_size, &texconv_astc_spv_size,
                                              &texconv_astc_b_spv_size, &texconv_astc_c_spv_size};
    TcPipe* p = &g_tc_pipe[which];
    if (p->tried) return p->pso ? p : NULL;
    p->tried = 1;
    for (u32 i = 0; i < 4; i++) p->slot[i] = UINT32_MAX;
    spvc_context ctx = NULL;
    if (spvc_context_create(&ctx) != SPVC_SUCCESS) return NULL;
    spvc_parsed_ir ir = NULL;
    spvc_compiler comp = NULL;
    spvc_compiler_options opts = NULL;
    const char* msl = NULL;
    NSString* src = nil;
    if (spvc_context_parse_spirv(ctx, code[which], (size_t)*size[which] / 4, &ir) == SPVC_SUCCESS &&
        spvc_context_create_compiler(ctx, SPVC_BACKEND_MSL, ir, SPVC_CAPTURE_MODE_TAKE_OWNERSHIP, &comp) == SPVC_SUCCESS &&
        spvc_compiler_create_compiler_options(comp, &opts) == SPVC_SUCCESS) {
        spvc_compiler_options_set_uint(opts, SPVC_COMPILER_OPTION_MSL_VERSION, SPVC_MAKE_MSL_VERSION(2, 4, 0));
        spvc_compiler_install_compiler_options(comp, opts);
        if (spvc_compiler_compile(comp, &msl) == SPVC_SUCCESS && msl) {
            src = [NSString stringWithUTF8String:msl];
            spvc_resources res = NULL;
            const spvc_reflected_resource* l = NULL;
            size_t n = 0;
            if (spvc_compiler_create_shader_resources(comp, &res) == SPVC_SUCCESS) {
                if (spvc_resources_get_resource_list_for_type(res, SPVC_RESOURCE_TYPE_STORAGE_BUFFER, &l, &n) == SPVC_SUCCESS)
                    for (size_t i = 0; i < n; i++) {
                        const u32 b = spvc_compiler_get_decoration(comp, l[i].id, SpvDecorationBinding);
                        if (b < 3) p->slot[b] = spvc_compiler_msl_get_automatic_resource_binding(comp, l[i].id);
                    }
                if (spvc_resources_get_resource_list_for_type(res, SPVC_RESOURCE_TYPE_PUSH_CONSTANT, &l, &n) == SPVC_SUCCESS && n)
                    p->slot[3] = spvc_compiler_msl_get_automatic_resource_binding(comp, l[0].id);
            }
        }
    }
    NSError* err = nil;
    id<MTLLibrary> lib = src ? [g_mtl.device newLibraryWithSource:src options:nil error:&err] : nil;
    id<MTLFunction> fn = [lib newFunctionWithName:@"main0"];
    if (fn) p->pso = [g_mtl.device newComputePipelineStateWithFunction:fn error:&err];
    if (!p->pso)
        WARN("mtl: no texture conversion pipeline %d: %s\n", which,
             err ? err.localizedDescription.UTF8String : spvc_context_get_last_error_string(ctx));
    spvc_context_destroy(ctx);
    return p->pso ? p : NULL;
}

/* the conversion of the BCn format fmt7 (a TIC's), its components' type ctype (1: signed). 0 when it has none */
static u32 tc_kind(u32 fmt7, u32 ctype) {
    switch (fmt7) {
    case 0x24: return TC_BC1;
    case 0x25: return TC_BC2;
    case 0x26: return TC_BC3;
    case 0x27: return ctype == 1 ? TC_BC4_SNORM : TC_BC4;
    case 0x28: return ctype == 1 ? TC_BC5_SNORM : TC_BC5;
    case 0x10: return TC_BC6H_SF;
    case 0x11: return TC_BC6H_UF;
    case 0x17: return TC_BC7;
    default: return 0;
    }
}

MTLPixelFormat mtl_tc_format(u32 fmt7, u32 ctype, u32 srgb, u32* block_bytes) {
    const u32 k = tc_kind(fmt7, ctype);
    *block_bytes = k == TC_BC1 || k == TC_BC4 || k == TC_BC4_SNORM ? 8 : 16;
    switch (k) {
    case 0: return MTLPixelFormatInvalid;
    case TC_BC4: return MTLPixelFormatEAC_R11Unorm;
    case TC_BC4_SNORM: return MTLPixelFormatEAC_R11Snorm;
    case TC_BC5: return MTLPixelFormatEAC_RG11Unorm;
    case TC_BC5_SNORM: return MTLPixelFormatEAC_RG11Snorm;
    case TC_BC6H_SF:
    case TC_BC6H_UF: return MTLPixelFormatRGBA16Float;
    default: return srgb ? MTLPixelFormatASTC_4x4_sRGB : MTLPixelFormatASTC_4x4_LDR;
    }
}

int mtl_tc_upload(id<MTLTexture> tex, u32 fmt7, u32 ctype, id<MTLBuffer> in, const MtlTcLevel* lv, u32 n) {
    const u32 k = tc_kind(fmt7, ctype);
    const int half = k == TC_BC6H_SF || k == TC_BC6H_UF, eac = k >= TC_BC4 && k <= TC_BC5_SNORM, astc = !half && !eac;
    const TcPipe* pipe[3] = {tc_pipe(half ? TC_PLAIN : eac ? TC_ETC2 : TC_ASTC_A), astc ? tc_pipe(TC_ASTC_B) : NULL,
                             astc ? tc_pipe(TC_ASTC_C) : NULL};
    if (!k || !n || !pipe[0] || (astc && (!pipe[1] || !pipe[2]))) return 0;
    const u32 in_block = k == TC_BC1 || k == TC_BC4 || k == TC_BC4_SNORM ? 8 : 16;
    const u32 out_block = half ? 128 : astc ? 16 : in_block; /* a block's bytes out: 16 texels of 8 for BC6H */
    size_t out_size = 0, work_size = 0;
    for (u32 i = 0; i < n; i++) {
        const size_t blocks = (size_t)((lv[i].w + 3) / 4) * ((lv[i].h + 3) / 4);
        out_size += (blocks * out_block + 255) & ~(size_t)255;
        work_size += (TC_WORK_HEAD + blocks * 8 + 255) & ~(size_t)255;
    }
    id<MTLBuffer> out = [g_mtl.device newBufferWithLength:out_size options:MTLResourceStorageModePrivate];
    id<MTLBuffer> work = astc ? [g_mtl.device newBufferWithLength:work_size options:MTLResourceStorageModeShared] : nil;
    if (!out || (astc && !work)) return 0;
    if (!g_tc_done) g_tc_done = [g_mtl.device newSharedEvent];
    if (g_tc_last >= TC_IN_FLIGHT) [g_tc_done waitUntilSignaledValue:g_tc_last - TC_IN_FLIGHT + 1 timeoutMS:2000];
    id<MTLCommandBuffer> cb = [g_mtl.queue commandBuffer];
    cb.label = @"snx_mtl_texconv";
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    size_t out_at = 0, work_at = 0;
    for (u32 i = 0; i < n; i++) {
        const u32 bw = (lv[i].w + 3) / 4, bh = (lv[i].h + 3) / 4;
        const size_t blocks = (size_t)bw * bh;
        const TcParams p = {.mode = astc ? k - TC_BC1 + TC_BCN_ASTC : eac ? k - TC_BC1 + TC_BCN_ETC2 : k,
                            .units = bw,
                            .rows = bh,
                            .in_pitch = bw * in_block / 4,
                            .out_pitch = half ? bw * 8 : bw * out_block / 4, /* a row of texels, or of blocks */
                            .const_a = astc ? (u32)blocks : 0};
        if (astc) { /* both lists empty: 0 x 1 x 1 workgroups for the later passes, which the earlier ones raise */
            static const u32 head[TC_WORK_HEAD / 4] = {0, 1, 1, 0, 0, 1, 1, 0};
            memcpy((u8*)work.contents + work_at, head, sizeof head);
        }
        for (u32 pass = 0; pass < (astc ? 3u : 1u); pass++) {
            const TcPipe* tp = pipe[pass];
            [enc setComputePipelineState:tp->pso];
            if (tp->slot[0] != UINT32_MAX) [enc setBuffer:in offset:lv[i].at atIndex:tp->slot[0]];
            if (tp->slot[1] != UINT32_MAX) [enc setBuffer:out offset:out_at atIndex:tp->slot[1]];
            if (tp->slot[2] != UINT32_MAX) [enc setBuffer:work offset:work_at atIndex:tp->slot[2]];
            if (tp->slot[3] != UINT32_MAX) [enc setBytes:&p length:sizeof p atIndex:tp->slot[3]];
            if (pass == 0)
                [enc dispatchThreadgroups:MTLSizeMake((bw + 63) / 64, bh, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            else
                [enc dispatchThreadgroupsWithIndirectBuffer:work
                                       indirectBufferOffset:work_at + (pass - 1) * 16
                                      threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        }
        out_at += (blocks * out_block + 255) & ~(size_t)255;
        work_at += (TC_WORK_HEAD + blocks * 8 + 255) & ~(size_t)255;
    }
    [enc endEncoding];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    out_at = 0;
    for (u32 i = 0; i < n; i++) {
        const u32 bw = (lv[i].w + 3) / 4, bh = (lv[i].h + 3) / 4;
        const u32 row = half ? bw * 32 : bw * out_block;
        [blit copyFromBuffer:out
                   sourceOffset:out_at
              sourceBytesPerRow:row
            sourceBytesPerImage:(NSUInteger)row * bh * (half ? 4 : 1)
                     sourceSize:MTLSizeMake(lv[i].w, lv[i].h, 1)
                      toTexture:tex
               destinationSlice:lv[i].slice
               destinationLevel:lv[i].level
              destinationOrigin:MTLOriginMake(0, 0, lv[i].z)];
        out_at += ((size_t)bw * bh * out_block + 255) & ~(size_t)255;
    }
    [blit endEncoding];
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        if (done.error) LOG_LIMIT(4, "mtl: a texture conversion failed: %s\n", done.error.localizedDescription.UTF8String);
    }];
    /* before the frame's own command buffer, which samples the texture and is not committed yet */
    [cb encodeSignalEvent:g_tc_done value:++g_tc_last];
    [cb commit];
    return 1;
}
