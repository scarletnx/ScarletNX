/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Native Metal shader pipeline: Maxwell/NVN -> SPIR-V (shader_to_spirv / shader_compute_to_spirv) -> MSL via
   SPIRV-Cross C API -> cached MTLLibrary / MTLFunction with fastMathEnabled. */
#import "nx/gpu/mtl/mtl_internal.h"
#include "nx/gpu/shader/sm86.h"
#include <stdlib.h>
#include <string.h>
#include <spirv_cross_c.h>
#include "nx/runtime/platform/log.h"

#define MTL_SHADER_BUCKETS 512u
#define MTL_SHADER_MAX_BYTES (256u * 1024u)
#define MTL_SH_GVA_CACHE_N 16384u
#define MTL_SH_HEAD_BYTES 512u

typedef struct MtlShGvaCache {
    u64 gva;
    int stage;
    int is_compute;
    int xfb_on;
    u32 ints;
    u32 sints;
    u32 clip_en;
    MtlFsVar fv;
    u64 head; /* hash of the code's first bytes when it was cached: the guest reuses code addresses */
    MtlShader* sh;
} MtlShGvaCache;

static MtlShader* g_sh_buckets[MTL_SHADER_BUCKETS];
static MtlShGvaCache g_sh_gva_cache[MTL_SH_GVA_CACHE_N];
static MtlShader* g_host_shaders[256];
static u32 g_host_next_id = 1;
static pthread_mutex_t g_sh_lock = PTHREAD_MUTEX_INITIALIZER;

static void configure_caps_for_metal(void) {
    /* Configure conservative Apple Metal friendly caps on the shared SPIR-V translator */
    g_spirv_translate.float16 = 1;
    g_spirv_translate.float64 = 0;
    g_spirv_translate.uniform_cbufs = 18;
    g_spirv_translate.texture_arrays = 0;
    g_spirv_translate.tex_table = 0;
    g_spirv_translate.cb_address = 0;
    g_spirv_translate.cb_windows = 0;
    g_spirv_translate.xfb_stores = 1;
}

int mtl_shader_init(void) {
    pthread_mutex_lock(&g_sh_lock);
    memset(g_sh_buckets, 0, sizeof g_sh_buckets);
    memset(g_sh_gva_cache, 0, sizeof g_sh_gva_cache);
    memset(g_host_shaders, 0, sizeof g_host_shaders);
    g_host_next_id = 1;
    configure_caps_for_metal();
    pthread_mutex_unlock(&g_sh_lock);
    return 1;
}

void mtl_shader_shutdown(void) {
    pthread_mutex_lock(&g_sh_lock);
    for (u32 i = 0; i < MTL_SHADER_BUCKETS; i++) {
        MtlShader* s = g_sh_buckets[i];
        while (s) {
            MtlShader* n = s->next;
            s->fn = nil;
            s->lib = nil;
            free(s);
            s = n;
        }
        g_sh_buckets[i] = NULL;
    }
    for (u32 i = 0; i < 256; i++) {
        if (g_host_shaders[i]) {
            g_host_shaders[i]->fn = nil;
            g_host_shaders[i]->lib = nil;
            free(g_host_shaders[i]);
            g_host_shaders[i] = NULL;
        }
    }
    memset(g_sh_gva_cache, 0, sizeof g_sh_gva_cache);
    pthread_mutex_unlock(&g_sh_lock);
}

static void init_bindings(MtlShader* sh) {
    for (int i = 0; i < 18; i++) sh->cb_bind[i] = UINT32_MAX;
    for (int i = 0; i < 16; i++) sh->ssbo_bind[i] = UINT32_MAX;
    for (int i = 0; i < MTL_MAX_TEX_SLOTS; i++) {
        sh->tex_bind[i] = UINT32_MAX;
        sh->smp_bind[i] = UINT32_MAX;
    }
    for (int i = 0; i < 8; i++) sh->img_bind[i] = UINT32_MAX;
    sh->rs_bind = UINT32_MAX;
    sh->smap_bind = UINT32_MAX;
    sh->pc_bind = UINT32_MAX;
    sh->ncb_active = 0;
    sh->nssbo_active = 0;
    sh->ntex_active = 0;
}

static void finalize_active_bindings(MtlShader* sh) {
    u8 n = 0;
    for (u32 i = 0; i < 18; i++) {
        if (sh->cb_bind[i] != UINT32_MAX) sh->cb_slots[n++] = (u8)i;
    }
    sh->ncb_active = n;
    n = 0;
    for (u32 i = 0; i < 16; i++) {
        if (sh->ssbo_bind[i] != UINT32_MAX) sh->ssbo_slots[n++] = (u8)i;
    }
    sh->nssbo_active = n;
    n = 0;
    for (u32 i = 0; i < MTL_MAX_TEX_SLOTS; i++) {
        if (sh->tex_bind[i] != UINT32_MAX || sh->smp_bind[i] != UINT32_MAX) {
            sh->tex_slots[n++] = (u8)i;
        }
    }
    sh->ntex_active = n;
}

static void reflect_resource_bindings(spvc_compiler compiler, spvc_resources resources,
                                      spvc_resource_type type, MtlShader* sh) {
    const spvc_reflected_resource* list = NULL;
    size_t count = 0;
    if (spvc_resources_get_resource_list_for_type(resources, type, &list, &count) != SPVC_SUCCESS) return;
    for (size_t i = 0; i < count; i++) {
        u32 bind = spvc_compiler_get_decoration(compiler, list[i].id, SpvDecorationBinding);
        unsigned msl_b = spvc_compiler_msl_get_automatic_resource_binding(compiler, list[i].id);
        unsigned msl_s = spvc_compiler_msl_get_automatic_resource_binding_secondary(compiler, list[i].id);
        if (type == SPVC_RESOURCE_TYPE_UNIFORM_BUFFER) {
            if (bind >= SNX_VKB_CB && bind < SNX_VKB_CB + 18) sh->cb_bind[bind - SNX_VKB_CB] = msl_b;
            else if (bind == SNX_VKB_RS) sh->rs_bind = msl_b;
        } else if (type == SPVC_RESOURCE_TYPE_PUSH_CONSTANT) {
            sh->pc_bind = msl_b;
        } else if (type == SPVC_RESOURCE_TYPE_STORAGE_BUFFER) {
            if (bind >= SNX_VKB_SSBO && bind < SNX_VKB_SSBO + 16) sh->ssbo_bind[bind - SNX_VKB_SSBO] = msl_b;
            else if (bind == SNX_VKB_SMAP) sh->smap_bind = msl_b;
        } else if (type == SPVC_RESOURCE_TYPE_SAMPLED_IMAGE || type == SPVC_RESOURCE_TYPE_SEPARATE_IMAGE) {
            if (bind >= SNX_VKB_TEX && bind < SNX_VKB_TEX + MTL_MAX_TEX_SLOTS) {
                u32 slot = bind - SNX_VKB_TEX;
                sh->tex_bind[slot] = msl_b;
                if (msl_s != UINT32_MAX) sh->smp_bind[slot] = msl_s;
            }
        } else if (type == SPVC_RESOURCE_TYPE_STORAGE_IMAGE) {
            if (bind >= SNX_VKB_IMG && bind < SNX_VKB_IMG + 8) sh->img_bind[bind - SNX_VKB_IMG] = msl_b;
        }
    }
}

static int compile_spirv_to_mtl(MtlShader* sh, const u32* spv, size_t words, u64 code_gva) {
    @autoreleasepool {
        init_bindings(sh);
        if (!spv || !words || !g_mtl.device) return 0;

        spvc_context ctx = NULL;
        if (spvc_context_create(&ctx) != SPVC_SUCCESS) return 0;

        spvc_parsed_ir ir = NULL;
        if (spvc_context_parse_spirv(ctx, spv, words, &ir) != SPVC_SUCCESS) {
            spvc_context_destroy(ctx);
            return 0;
        }

        spvc_compiler compiler = NULL;
        if (spvc_context_create_compiler(ctx, SPVC_BACKEND_MSL, ir,
                                         SPVC_CAPTURE_MODE_TAKE_OWNERSHIP, &compiler) != SPVC_SUCCESS) {
            spvc_context_destroy(ctx);
            return 0;
        }

        spvc_compiler_options opts = NULL;
        if (spvc_compiler_create_compiler_options(compiler, &opts) == SPVC_SUCCESS) {
            spvc_compiler_options_set_uint(opts, SPVC_COMPILER_OPTION_MSL_VERSION,
                                           SPVC_MAKE_MSL_VERSION(2, 4, 0));
#if TARGET_OS_IPHONE
            spvc_compiler_options_set_uint(opts, SPVC_COMPILER_OPTION_MSL_PLATFORM, SPVC_MSL_PLATFORM_IOS);
            spvc_compiler_options_set_bool(opts, SPVC_COMPILER_OPTION_MSL_IOS_SUPPORT_BASE_VERTEX_INSTANCE, SPVC_TRUE);
            spvc_compiler_options_set_bool(opts, SPVC_COMPILER_OPTION_MSL_IOS_USE_SIMDGROUP_FUNCTIONS, SPVC_TRUE);
#else
            spvc_compiler_options_set_uint(opts, SPVC_COMPILER_OPTION_MSL_PLATFORM, SPVC_MSL_PLATFORM_MACOS);
#endif
            spvc_compiler_options_set_bool(opts, SPVC_COMPILER_OPTION_MSL_ENABLE_POINT_SIZE_BUILTIN, SPVC_FALSE);
            spvc_compiler_options_set_bool(opts, SPVC_COMPILER_OPTION_MSL_PAD_FRAGMENT_OUTPUT_COMPONENTS, SPVC_TRUE);
            spvc_compiler_options_set_bool(opts, SPVC_COMPILER_OPTION_MSL_TEXTURE_BUFFER_NATIVE, SPVC_TRUE);
            spvc_compiler_install_compiler_options(compiler, opts);
        }

        const char* msl_src = NULL;
        if (spvc_compiler_compile(compiler, &msl_src) != SPVC_SUCCESS || !msl_src) {
            WARN_LIMIT(16, "mtl: SPIRV-Cross MSL compile failed (stage=%d, key=%llx): %s\n",
                       sh->stage, (unsigned long long)sh->key, spvc_context_get_last_error_string(ctx));
            spvc_context_destroy(ctx);
            return 0;
        }

        /* PROBE-OVR: temporary, remove before any commit */
        {
            char ovr[512];
            snprintf(ovr, sizeof ovr, "%s/snx-lab/msl-override/%llx.metal", getenv("HOME"), (unsigned long long)sh->key);
            FILE* ovf = fopen(ovr, "rb");
            if (ovf) {
                static char ovbuf[1 << 20];
                size_t ovn = fread(ovbuf, 1, sizeof ovbuf - 1, ovf);
                ovbuf[ovn] = 0;
                fclose(ovf);
                msl_src = ovbuf;
                fprintf(stderr, "MSL override %llx (%zu bytes)\n", (unsigned long long)sh->key, ovn);
            }
        }
        /* PROBE-OVR end */
        spvc_resources resources = NULL;
        if (spvc_compiler_create_shader_resources(compiler, &resources) == SPVC_SUCCESS) {
            reflect_resource_bindings(compiler, resources, SPVC_RESOURCE_TYPE_UNIFORM_BUFFER, sh);
            reflect_resource_bindings(compiler, resources, SPVC_RESOURCE_TYPE_STORAGE_BUFFER, sh);
            reflect_resource_bindings(compiler, resources, SPVC_RESOURCE_TYPE_SAMPLED_IMAGE, sh);
            reflect_resource_bindings(compiler, resources, SPVC_RESOURCE_TYPE_SEPARATE_IMAGE, sh);
            reflect_resource_bindings(compiler, resources, SPVC_RESOURCE_TYPE_STORAGE_IMAGE, sh);
            reflect_resource_bindings(compiler, resources, SPVC_RESOURCE_TYPE_PUSH_CONSTANT, sh);
            for (int dir = 0; dir < 2; dir++) {
                const spvc_reflected_resource* ls = NULL;
                size_t nl = 0;
                u32* m = dir ? &sh->out_loc_mask : &sh->in_loc_mask;
                *m = 0;
                if (spvc_resources_get_resource_list_for_type(resources, dir ? SPVC_RESOURCE_TYPE_STAGE_OUTPUT : SPVC_RESOURCE_TYPE_STAGE_INPUT, &ls, &nl) != SPVC_SUCCESS) continue;
                for (size_t k = 0; k < nl; k++) {
                    if (!spvc_compiler_has_decoration(compiler, ls[k].id, SpvDecorationLocation)) continue;
                    u32 loc = spvc_compiler_get_decoration(compiler, ls[k].id, SpvDecorationLocation);
                    if (loc < 32) *m |= 1u << loc;
                }
            }
            finalize_active_bindings(sh);
        }

        /* Apple Silicon perf fix: SPIRV-Cross emits [[clang::optnone]] on spvFMul/spvFAdd/spvFSub
           for SPIR-V NoContraction, causing 10-30x GPU slowdown (87ms M4 / 870ms A16 on 438KB shaders). */
        NSString* src = [NSString stringWithUTF8String:msl_src];
        if (src) {
            src = [src stringByReplacingOccurrencesOfString:@"[[clang::optnone]] " withString:@""];
            if ([src containsString:@"65536u < "]) {
                NSRegularExpression* lre =
                    [NSRegularExpression regularExpressionWithPattern:@"\\(\\(65536u < (_[0-9]+)\\) && _[0-9]+\\)"
                                                            options:0
                                                              error:nil];
                if (lre) {
                    src = [lre stringByReplacingMatchesInString:src
                                                        options:0
                                                          range:NSMakeRange(0, src.length)
                                                   withTemplate:@"(1024u < $1)"];
                }
            }
            /* Break unreachable Maxwell SELF: BRA SELF traps (e.g. case 1640u: _186 = 1640u; break;) */
            NSRegularExpression* slre =
                [NSRegularExpression regularExpressionWithPattern:@"(case ([0-9]+u):\\s*\\{[^{}]*?)(_[0-9]+)\\s*=\\s*\\2;"
                                                        options:0
                                                          error:nil];
            if (slre) {
                src = [slre stringByReplacingMatchesInString:src
                                                     options:0
                                                       range:NSMakeRange(0, src.length)
                                                withTemplate:@"$1$3 = 4294967295u;"];
            }
            /* Safety guard on any remaining Metal GPU infinite for(;;) loops on A16 */
            if ([src containsString:@"for (;;)"]) {
                src = [src stringByReplacingOccurrencesOfString:@"for (;;)"
                                                     withString:@"for (uint _snx_g = 0u; _snx_g < 2048u; _snx_g++)"];
            }
            /* Apple Silicon Metal caps [[sampler(N)]] at 0..15; remap any sampler(16+) to sampler(0) */
            if ([src containsString:@"[[sampler(16)]]"]) {
                NSRegularExpression* s0re =
                    [NSRegularExpression regularExpressionWithPattern:@"sampler\\s+([A-Za-z0-9_]+)\\s*\\[\\[sampler\\(0\\)\\]\\]"
                                                            options:0
                                                              error:nil];
                NSTextCheckingResult* s0m = s0re ? [s0re firstMatchInString:src options:0 range:NSMakeRange(0, src.length)] : nil;
                NSString* first_smp = s0m ? [src substringWithRange:[s0m rangeAtIndex:1]] : nil;
                NSRegularExpression* overre =
                    [NSRegularExpression regularExpressionWithPattern:@",?\\s*sampler\\s+([A-Za-z0-9_]+)\\s*\\[\\[sampler\\((1[6-9]|[2-9][0-9])\\)\\]\\]"
                                                            options:0
                                                              error:nil];
                if (first_smp && overre) {
                    NSArray<NSTextCheckingResult*>* matches = [overre matchesInString:src options:0 range:NSMakeRange(0, src.length)];
                    NSMutableArray<NSString*>* names = [NSMutableArray arrayWithCapacity:matches.count];
                    for (NSTextCheckingResult* m in matches) {
                        [names addObject:[src substringWithRange:[m rangeAtIndex:1]]];
                    }
                    if (names.count > 0) {
                        src = [overre stringByReplacingMatchesInString:src
                                                               options:0
                                                                 range:NSMakeRange(0, src.length)
                                                          withTemplate:@""];
                        for (NSString* nm in names) {
                            src = [src stringByReplacingOccurrencesOfString:nm withString:first_smp];
                        }
                    }
                }
            }
            if ([src containsString:@"simd_min("]) {
                NSRegularExpression* re =
                    [NSRegularExpression regularExpressionWithPattern:@"\\(_[0-9]+\\s*\\?\\s*(_[0-9]+)\\s*:\\s*simd_min\\(_[0-9]+\\)\\)"
                                                            options:0
                                                              error:nil];
                if (re) {
                    src = [re stringByReplacingMatchesInString:src
                                                       options:0
                                                         range:NSMakeRange(0, src.length)
                                                  withTemplate:@"$1"];
                }
            }
        }
        spvc_context_destroy(ctx);
        if (!src) return 0;

        NSError* err = nil;
        MTLCompileOptions* mopts = [[MTLCompileOptions alloc] init];
        /* Maxwell shaders use infinities and NaNs (MUFU.LG2 of zero is -inf): fast math lets the compiler assume
           they never occur, which made black blocks and white edges. Safe keeps them */
        if (@available(macOS 15.0, iOS 18.0, *)) {
            mopts.mathMode = MTLMathModeSafe;
            mopts.mathFloatingPointFunctions = MTLMathFloatingPointFunctionsPrecise;
        } else {
            mopts.fastMathEnabled = NO;
        }
        id<MTLLibrary> lib = [g_mtl.device newLibraryWithSource:src options:mopts error:&err];
        if (!lib) {
            WARN_LIMIT(16, "mtl: MTLLibrary compile failed (stage=%d, gva=%llx, key=%llx): %s\n",
                       sh->stage, (unsigned long long)code_gva, (unsigned long long)sh->key,
                       err ? err.localizedDescription.UTF8String : "unknown");
            return 0;
        }
        NSString* entry_name = @"main0";
        id<MTLFunction> fn = [lib newFunctionWithName:entry_name];
        if (!fn) {
            NSArray<NSString*>* names = [lib functionNames];
            if (names.count > 0) {
                entry_name = names[0];
                fn = [lib newFunctionWithName:entry_name];
            }
        }
        if (fn && fn.functionConstantsDictionary.count > 0) {
            MTLFunctionConstantValues* fcv = [[MTLFunctionConstantValues alloc] init];
            NSError* fn_err = nil;
            id<MTLFunction> spec = [lib newFunctionWithName:entry_name constantValues:fcv error:&fn_err];
            if (spec) fn = spec;
            else WARN_LIMIT(8, "mtl: function specialization failed (stage=%d, key=%llx): %s\n",
                            sh->stage, (unsigned long long)sh->key,
                            fn_err ? fn_err.localizedDescription.UTF8String : "unknown");
        }
        if (!fn) {
            WARN_LIMIT(16, "mtl: no entry point found in MTLLibrary (stage=%d, key=%llx)\n",
                       sh->stage, (unsigned long long)sh->key);
            return 0;
        }

        sh->lib = lib;
        sh->fn = fn;
        return 1;
    }
}

static pthread_mutex_t g_cb_lock = PTHREAD_MUTEX_INITIALIZER;
static const DsState* g_cb_ds = NULL;
static const DispatchState* g_cb_cs = NULL;
static int g_cb_stage = 0;

static int mtl_cb_read(u32 bank, u32 off, u32* out) {
    if (!out) return 0;
    if (g_cb_cs) {
        if (bank >= DX_CBUFS) return 0;
        if (g_cb_cs->cb_inline[bank] != DS_CB_MEMORY) {
            DsCbBlock ib = dx_cb_inline(g_cb_cs, bank);
            if (ib.bytes && off + 4u <= ib.size) {
                *out = ds_inline_word(ib, off);
                return 1;
            }
            return 0;
        }
        if (g_cb_cs->cb_addr[bank]) {
            return gmem_read(g_cb_cs->cb_addr[bank] + off, out, 4) == 0;
        }
        return 0;
    }
    if (!g_cb_ds || bank >= DS_CBUFS) return 0;
    const DsBindings* bind = &g_cb_ds->bind;
    if (bind->cb_inline[g_cb_stage][bank] != DS_CB_MEMORY) {
        DsCbBlock ib = ds_cb_inline(g_cb_ds, g_cb_stage, bank);
        if (ib.bytes && off + 4u <= ib.size) {
            *out = ds_inline_word(ib, off);
            return 1;
        }
        return 0;
    }
    if (bind->cb_addr[g_cb_stage][bank]) {
        return gmem_read(bind->cb_addr[g_cb_stage][bank] + off, out, 4) == 0;
    }
    return 0;
}

static MtlShader* shader_lookup_or_create(u64 code_gva, int stage, u32 max_bytes, int is_compute,
                                          const DsState* ds, const DispatchState* cs, const MtlFsVar* fv_in) {
    const MtlFsVar fv0 = {0};
    const MtlFsVar* fv = fv_in && stage == ST_FS && !is_compute ? fv_in : &fv0;
    if (!code_gva) return NULL;
    if (!max_bytes || max_bytes > MTL_SHADER_MAX_BYTES) max_bytes = MTL_SHADER_MAX_BYTES;

    /* Fast-reject known unmapped shader GVAs so we don't retry gmem_read every draw */
    static u64 g_bad_gvas[256];
    static u32 g_bad_n = 0;
    const int xfb_on = (ds && ds->prog.xfb_on && stage == ST_VS) ? 1 : 0;
    u32 attr_ints = 0, attr_sints = 0;
    if (ds && stage == ST_VS) {
        for (u32 loc = 0; loc < DS_ATTRS && loc < 32; loc++) {
            if (ds->vfmt.type[loc] == 3) {
                attr_ints |= (1u << loc);
                attr_sints |= (1u << loc);
            } else if (ds->vfmt.type[loc] == 4) {
                attr_ints |= (1u << loc);
            }
        }
    }
    const u32 clip_en = (ds && !is_compute && stage == ST_VS && !ds->vp.transform_on)
        ? SNX_SH_WINDOW_XY : 0u;
    const u64 gh = (code_gva * 0x9e3779b97f4a7c15ull) ^ ((u64)(stage + 1) * 0x517cc1b727220a95ull) ^ (u64)is_compute ^ ((u64)clip_en << 17);
    const u32 gc_idx = (u32)((gh >> 40) & (MTL_SH_GVA_CACHE_N - 1u));
    MtlShGvaCache* gc = &g_sh_gva_cache[gc_idx];
    MtlShader* gsh = gc->sh;
    if (!xfb_on && gsh && gc->gva == code_gva && gc->stage == stage && gc->is_compute == is_compute &&
        gc->xfb_on == 0 && gc->ints == attr_ints && gc->sints == attr_sints && gc->clip_en == clip_en &&
        !memcmp(&gc->fv, fv, sizeof *fv)) {
        u8 head[MTL_SH_HEAD_BYTES];
        if (gmem_read(code_gva, head, sizeof head) == 0 && snx_fnv1a(SNX_FNV_BASIS, head, sizeof head) == gc->head)
            return gsh->failed ? NULL : gsh;
    }
    pthread_mutex_lock(&g_sh_lock);
    for (u32 i = 0; i < g_bad_n && i < 256; i++) {
        if (g_bad_gvas[i] == code_gva) {
            pthread_mutex_unlock(&g_sh_lock);
            return NULL;
        }
    }
    pthread_mutex_unlock(&g_sh_lock);

    const u32 hdr_pad = is_compute ? 80u : 0u;
    u8* code_buf = (u8*)calloc(1, max_bytes + hdr_pad);
    if (!code_buf) return NULL;
    u32 read_bytes = 0;
    int got = 0;
    if (gmem_read(code_gva, code_buf + hdr_pad, max_bytes) == 0) {
        read_bytes = max_bytes;
        got = 1;
    } else {
        /* Read cleanly in 4 KiB chunks up to the exact mapped region boundary so shaders aren't truncated
           to 1024/4096 bytes and fail with "missing exit" or "control stack target". */
        while (read_bytes < max_bytes) {
            u32 chunk = max_bytes - read_bytes;
            if (chunk > 4096u) chunk = 4096u;
            if (gmem_read(code_gva + read_bytes, code_buf + hdr_pad + read_bytes, chunk) != 0) break;
            read_bytes += chunk;
            got = 1;
        }
        /* Final sub-page tail (e.g. 256-byte chunks) in case shader sits near an unmapped boundary */
        if (read_bytes < max_bytes) {
            while (read_bytes + 256u <= max_bytes) {
                if (gmem_read(code_gva + read_bytes, code_buf + hdr_pad + read_bytes, 256u) != 0) break;
                read_bytes += 256u;
                got = 1;
            }
        }
    }
    read_bytes += hdr_pad;
    const u64 head_hash = got && read_bytes >= hdr_pad + MTL_SH_HEAD_BYTES ? snx_fnv1a(SNX_FNV_BASIS, code_buf + hdr_pad, MTL_SH_HEAD_BYTES) : 0;
    if (!got) {
        pthread_mutex_lock(&g_sh_lock);
        if (g_bad_n < 256) g_bad_gvas[g_bad_n++] = code_gva;
        pthread_mutex_unlock(&g_sh_lock);
        free(code_buf);
        return NULL;
    }

    u32 real_len = 0;
    u64 hash = 0;
    if (g_shader_sm86) {
        Sm86Program p;
        real_len = sm86_find_programs(code_buf, read_bytes, &p, 1) == 1 ? p.code + p.size : 0;
        u32 hlen = real_len ? real_len : (read_bytes < SM86_SPH_BYTES ? read_bytes : SM86_SPH_BYTES);
        hash = snx_fnv1a(SNX_FNV_BASIS, code_buf, hlen);
    } else if (ds) {
        pthread_mutex_lock(&g_cb_lock);
        g_cb_ds = ds;
        g_cb_stage = stage;
        g_shader_cb_read = mtl_cb_read;
        hash = shader_hash(code_buf, read_bytes, &real_len);
        g_shader_cb_read = NULL;
        g_cb_ds = NULL;
        pthread_mutex_unlock(&g_cb_lock);
    } else {
        hash = shader_hash(code_buf, read_bytes, &real_len);
    }
    u64 key = hash ^ ((u64)(stage + 1) * 0x9e3779b97f4a7c15ull) ^ ((u64)attr_ints << 32) ^ ((u64)attr_sints << 48) ^ ((u64)clip_en << 17);
    if (fv->rt_int | fv->rt_sint | fv->tex_int | fv->tex_sint | fv->in_unfed) key = snx_fnv1a(key, fv, sizeof *fv);
    if (xfb_on) key = snx_fnv1a(key, &ds->xfb, sizeof ds->xfb);
    u32 bucket = (u32)(key & (MTL_SHADER_BUCKETS - 1));

    pthread_mutex_lock(&g_sh_lock);
    for (MtlShader* s = g_sh_buckets[bucket]; s; s = s->next) {
        if (s->key == key && s->stage == stage) {
            if (!xfb_on) g_sh_gva_cache[gc_idx] = (MtlShGvaCache){ code_gva, stage, is_compute, 0, attr_ints, attr_sints, clip_en, *fv, head_hash, s };
            pthread_mutex_unlock(&g_sh_lock);
            free(code_buf);
            return s->failed ? NULL : s;
        }
    }
    pthread_mutex_unlock(&g_sh_lock);

    MtlShader* sh = (MtlShader*)calloc(1, sizeof *sh);
    if (!sh) {
        free(code_buf);
        return NULL;
    }
    sh->key = key;
    sh->stage = stage;

    size_t words = 0;
    u32* spv = NULL;
    const u32 xlate_bytes = read_bytes;
    const int eff_stage = is_compute ? ST_CS : stage;
    if (is_compute && cs) {
        sh->si.cs_local[0] = cs->block[0];
        sh->si.cs_local[1] = cs->block[1];
        sh->si.cs_local[2] = cs->block[2];
        sh->si.shared_size = (int)cs->shared;
    }
    if (g_shader_sm86) {
        Sm86Program p;
        u32 sph[SM86_SPH_BYTES / 4];
        if (sm86_find_programs(code_buf, xlate_bytes, &p, 1) != 1 || !p.complete) {
            snprintf(sh->si.first_unsupported, sizeof sh->si.first_unsupported,
                     "no complete SM86 program in %#x bytes (words %08x %08x %08x %08x)", xlate_bytes,
                     snx_ld_le32(code_buf), snx_ld_le32(code_buf + 4), snx_ld_le32(code_buf + 8),
                     snx_ld_le32(code_buf + 12));
            sh->si.unsupported = 1;
        } else if (eff_stage != ST_CS && p.code == p.header) {
            snprintf(sh->si.first_unsupported, sizeof sh->si.first_unsupported,
                     "an SM86 graphics program with no header");
            sh->si.unsupported = 1;
        } else {
            if (eff_stage != ST_CS) {
                for (u32 i = 0; i < SM86_SPH_BYTES / 4; i++) sph[i] = snx_ld_le32(code_buf + p.header + 4 * i);
            }
            if (ds || cs) {
                pthread_mutex_lock(&g_cb_lock);
                g_cb_ds = ds;
                g_cb_cs = cs;
                g_cb_stage = stage;
                g_shader_cb_read = mtl_cb_read;
                spv = sm86_to_spirv_ftz(code_buf + p.code, p.size, eff_stage, eff_stage == ST_CS ? NULL : sph, &sh->si,
                                        &words, SH_FTZ_NATIVE, SM86_LANES_WARP | SM86_LANES_QUAD);
                g_shader_cb_read = NULL;
                g_cb_ds = NULL;
                g_cb_cs = NULL;
                pthread_mutex_unlock(&g_cb_lock);
            } else {
                spv = sm86_to_spirv_ftz(code_buf + p.code, p.size, eff_stage, eff_stage == ST_CS ? NULL : sph, &sh->si,
                                        &words, SH_FTZ_NATIVE, SM86_LANES_WARP | SM86_LANES_QUAD);
            }
        }
    } else if (ds || cs) {
        pthread_mutex_lock(&g_cb_lock);
        g_cb_ds = ds;
        g_cb_cs = cs;
        g_cb_stage = stage;
        g_shader_cb_read = mtl_cb_read;
        if (ds && ds->prog.xfb_on && eff_stage == ST_VS) sh->si.xfb = ds->xfb;
        if (eff_stage == ST_FS) {
            sh->si.tex_int_mask = fv->tex_int;
            sh->si.tex_sint_mask = fv->tex_sint;
            sh->si.rt_int_mask = fv->rt_int;
            sh->si.rt_sint_mask = fv->rt_sint;
            sh->si.in_unfed_mask = fv->in_unfed;
        }
        if (eff_stage == ST_VS) {
            sh->si.attr_int_mask = attr_ints;
            sh->si.attr_sint_mask = attr_sints;
            sh->si.clip_enable = clip_en;
        }
        spv = shader_to_spirv(code_buf, xlate_bytes, eff_stage, &sh->si, &words,
                              SH_FTZ_NATIVE, 0, 0, is_compute ? 1 : 0);
        g_shader_cb_read = NULL;
        g_cb_ds = NULL;
        g_cb_cs = NULL;
        pthread_mutex_unlock(&g_cb_lock);
    } else {
        if (ds && ds->prog.xfb_on && eff_stage == ST_VS) sh->si.xfb = ds->xfb;
        if (eff_stage == ST_FS) {
            sh->si.tex_int_mask = fv->tex_int;
            sh->si.tex_sint_mask = fv->tex_sint;
            sh->si.rt_int_mask = fv->rt_int;
            sh->si.rt_sint_mask = fv->rt_sint;
        }
        if (eff_stage == ST_VS) {
            sh->si.attr_int_mask = attr_ints;
            sh->si.attr_sint_mask = attr_sints;
            sh->si.clip_enable = clip_en;
        }
        spv = shader_to_spirv(code_buf, xlate_bytes, eff_stage, &sh->si, &words,
                              SH_FTZ_NATIVE, 0, 0, is_compute ? 1 : 0);
    }
    free(code_buf);

    int ok = 0;
    if (spv && words) {
        ok = compile_spirv_to_mtl(sh, spv, words, code_gva);
        free(spv);
        if (ok) {
            /* compiled OK */
        }
    } else {
        LOG_LIMIT(16, "mtl: shader_to_spirv failed (stage=%d, gva=%llx, bytes=%u, pad=%u, unsupported=%d, why=%s)\n",
                  stage, (unsigned long long)code_gva, xlate_bytes, hdr_pad, sh->si.unsupported,
                  sh->si.first_unsupported[0] ? sh->si.first_unsupported : "?");
    }
    sh->failed = !ok;
    if (ok) atomic_fetch_add_explicit(&g_mtl.stat_shaders_ok, 1, memory_order_relaxed);
    else atomic_fetch_add_explicit(&g_mtl.stat_shaders_fail, 1, memory_order_relaxed);

    pthread_mutex_lock(&g_sh_lock);
    sh->next = g_sh_buckets[bucket];
    g_sh_buckets[bucket] = sh;
    if (!xfb_on) g_sh_gva_cache[gc_idx] = (MtlShGvaCache){ code_gva, stage, is_compute, 0, attr_ints, attr_sints, clip_en, *fv, head_hash, sh };
    pthread_mutex_unlock(&g_sh_lock);

    return ok ? sh : NULL;
}

MtlShader* mtl_shader_get_graphics_ds(u64 code_gva, int stage, u32 max_bytes, const DsState* ds) {
    if (code_gva & DS_HOST_PROGRAM) {
        return mtl_shader_get_host((u32)(code_gva & ~DS_HOST_PROGRAM));
    }
    return shader_lookup_or_create(code_gva, stage, max_bytes, 0, ds, NULL, NULL);
}

MtlShader* mtl_shader_get_fs_variant(u64 code_gva, const DsState* ds, const MtlFsVar* fv) {
    return shader_lookup_or_create(code_gva, ST_FS, 0, 0, ds, NULL, fv);
}

MtlShader* mtl_shader_get_graphics(u64 code_gva, int stage, u32 max_bytes) {
    return mtl_shader_get_graphics_ds(code_gva, stage, max_bytes, NULL);
}

MtlShader* mtl_shader_get_compute_ds(u64 code_gva, u32 max_bytes, const DispatchState* d) {
    return shader_lookup_or_create(code_gva, ST_CS, max_bytes, 1, NULL, d, NULL);
}

MtlShader* mtl_shader_get_compute(u64 code_gva, u32 max_bytes) {
    return shader_lookup_or_create(code_gva, ST_CS, max_bytes, 1, NULL, NULL, NULL);
}

u32 mtl_shader_host_program(int stage, const u32* spirv, size_t words, const ShaderInfo* si) {
    if (!spirv || !words) return 0;
    MtlShader* sh = (MtlShader*)calloc(1, sizeof *sh);
    if (!sh) return 0;
    sh->stage = stage;
    if (si) sh->si = *si;
    if (!compile_spirv_to_mtl(sh, spirv, words, 0)) {
        free(sh);
        return 0;
    }
    pthread_mutex_lock(&g_sh_lock);
    u32 id = (g_host_next_id < 256) ? g_host_next_id++ : 0;
    if (id) g_host_shaders[id] = sh;
    pthread_mutex_unlock(&g_sh_lock);
    if (!id) {
        sh->fn = nil;
        sh->lib = nil;
        free(sh);
    }
    return id;
}

MtlShader* mtl_shader_get_host(u32 id) {
    if (!id || id >= 256) return NULL;
    pthread_mutex_lock(&g_sh_lock);
    MtlShader* s = g_host_shaders[id];
    pthread_mutex_unlock(&g_sh_lock);
    return s;
}
