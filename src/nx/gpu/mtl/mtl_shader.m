/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Native Metal shader pipeline: Maxwell/NVN -> SPIR-V (shader_to_spirv / shader_compute_to_spirv) -> MSL via
   SPIRV-Cross C API -> cached MTLLibrary / MTLFunction with fastMathEnabled. */
#import "nx/gpu/mtl/mtl_internal.h"
#include "nx/gpu/vk/vk.h"
#include "common/utilities/ascii.h"
#include "nx/runtime/platform/plat.h"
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
    u64 xfb; /* 0, or the hash of the transform feedback layout */
    u32 ints;
    u32 sints;
    u32 clip_en;
    MtlFsVar fv;
    u64 head; /* hash of the code's first bytes when it was cached: the guest reuses code addresses */
    MtlShader* sh;
    u32 epoch; /* that hash was of the bytes in this epoch of the CPU's writes and this generation of the GPU's */
    u64 gen;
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
    /* Apple's GPUs convert each of the 2^32 floats to half as round to nearest even does, subnormals too (all of them
       compared on an M4 Max). Without this, each conversion is some 60 integer operations: one upscale pass of 1080p
       took 13 ms of a frame */
    g_spirv_translate.half_rounding = 1;
    g_spirv_translate.uniform_cbufs = 18;
    g_spirv_translate.texture_arrays = 0;
    g_spirv_translate.tex_table = 0;
    g_spirv_translate.cb_address = 0;
    g_spirv_translate.cb_windows = 0;
    g_spirv_translate.xfb_stores = 1;
    g_spirv_translate.unscaled = g_settings.resolution_scale == 1.0f;
}

int mtl_shader_init(void) {
    pthread_mutex_lock(&g_sh_lock);
    memset(g_sh_buckets, 0, sizeof g_sh_buckets);
    memset(g_sh_gva_cache, 0, sizeof g_sh_gva_cache);
    memset(g_host_shaders, 0, sizeof g_host_shaders);
    g_host_next_id = 1;
    configure_caps_for_metal();
    pthread_mutex_unlock(&g_sh_lock);
    mtl_text_open();
    return 1;
}

void mtl_shader_shutdown(void) {
    mtl_text_close();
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
    for (int i = 0; i < 18; i++) sh->binds.cb_bind[i] = UINT32_MAX;
    for (int i = 0; i < 16; i++) sh->binds.ssbo_bind[i] = UINT32_MAX;
    for (int i = 0; i < MTL_MAX_TEX_SLOTS; i++) {
        sh->binds.tex_bind[i] = UINT32_MAX;
        sh->binds.smp_bind[i] = UINT32_MAX;
    }
    for (int i = 0; i < 8; i++) sh->binds.img_bind[i] = UINT32_MAX;
    sh->binds.rs_bind = UINT32_MAX;
    sh->binds.smap_bind = UINT32_MAX;
    sh->binds.pc_bind = UINT32_MAX;
    sh->binds.ncb_active = 0;
    sh->binds.nssbo_active = 0;
    sh->binds.ntex_active = 0;
}

static void finalize_active_bindings(MtlShader* sh) {
    u8 n = 0;
    for (u32 i = 0; i < 18; i++) {
        if (sh->binds.cb_bind[i] != UINT32_MAX) sh->binds.cb_slots[n++] = (u8)i;
    }
    sh->binds.ncb_active = n;
    n = 0;
    for (u32 i = 0; i < 16; i++) {
        if (sh->binds.ssbo_bind[i] != UINT32_MAX) sh->binds.ssbo_slots[n++] = (u8)i;
    }
    sh->binds.nssbo_active = n;
    n = 0;
    for (u32 i = 0; i < MTL_MAX_TEX_SLOTS; i++) {
        if (sh->binds.tex_bind[i] != UINT32_MAX || sh->binds.smp_bind[i] != UINT32_MAX) {
            sh->binds.tex_slots[n++] = (u8)i;
        }
    }
    sh->binds.ntex_active = n;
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
            if (bind >= SNX_VKB_CB && bind < SNX_VKB_CB + 18) sh->binds.cb_bind[bind - SNX_VKB_CB] = msl_b;
            else if (bind == SNX_VKB_RS) sh->binds.rs_bind = msl_b;
        } else if (type == SPVC_RESOURCE_TYPE_PUSH_CONSTANT) {
            sh->binds.pc_bind = msl_b;
        } else if (type == SPVC_RESOURCE_TYPE_STORAGE_BUFFER) {
            if (bind >= SNX_VKB_SSBO && bind < SNX_VKB_SSBO + 16) sh->binds.ssbo_bind[bind - SNX_VKB_SSBO] = msl_b;
            else if (bind == SNX_VKB_SMAP) sh->binds.smap_bind = msl_b;
        } else if (type == SPVC_RESOURCE_TYPE_SAMPLED_IMAGE || type == SPVC_RESOURCE_TYPE_SEPARATE_IMAGE) {
            if (bind >= SNX_VKB_TEX && bind < SNX_VKB_TEX + MTL_MAX_TEX_SLOTS) {
                u32 slot = bind - SNX_VKB_TEX;
                sh->binds.tex_bind[slot] = msl_b;
                if (msl_s != UINT32_MAX) sh->binds.smp_bind[slot] = msl_s;
            }
        } else if (type == SPVC_RESOURCE_TYPE_STORAGE_IMAGE) {
            if (bind >= SNX_VKB_IMG && bind < SNX_VKB_IMG + 8) sh->binds.img_bind[bind - SNX_VKB_IMG] = msl_b;
        }
    }
}

/* A Maxwell BRA to itself after the program's end becomes a case that selects itself for ever ("case 1640u: { _186 =
   1640u; break; }"). This gives those the case that ends the loop. A regular expression did this in 0.8 s for the
   700 KB of a large shader, this takes one pass. */
static NSString* break_self_traps(const char* msl) {
    static const char end[] = "4294967295u";
    size_t cases = 0;
    for (const char* p = msl; (p = strstr(p, "case ")); p += 5) cases++;
    if (!cases) return [NSString stringWithUTF8String:msl];
    char* out = malloc(strlen(msl) + cases * sizeof end + 1);
    if (!out) return nil;
    size_t n = 0;
    const char* from = msl;
    for (const char* p = msl; (p = strstr(p, "case "));) {
        const char* num = p += 5;
        const size_t len = strspn(num, "0123456789");
        p = num + len;
        if (!len || strncmp(p, "u:", 2)) continue;
        p += 2;
        p += strspn(p, " \t\r\n");
        if (*p++ != '{') {
            p--;
            continue;
        }
        const char* stop = p + strcspn(p, "{}");
        for (const char* q = p; (q = memchr(q, '=', (size_t)(stop - q))); q++) {
            const char* v = q + 1 + strspn(q + 1, " ");
            if (strncmp(v, num, len) || strncmp(v + len, "u;", 2) || q[-1] != ' ') continue;
            memcpy(out + n, from, (size_t)(v - from));
            n += (size_t)(v - from);
            memcpy(out + n, end, sizeof end - 1);
            n += sizeof end - 1;
            from = v + len + 1;
            break;
        }
        p = stop;
    }
    strcpy(out + n, from);
    NSString* s = [NSString stringWithUTF8String:out];
    free(out);
    return s;
}

/* A loop whose end depends on data that is not there yet can run for ever, and Metal then ends the game's work after
   some seconds. Each loop gets 2048 turns, and all the loops of an invocation together 65536: a nest of three had
   2048 to the third */
static NSString* bound_loops(NSString* src) {
    const NSRange entry = [src rangeOfString:@" main0("];
    if (entry.location == NSNotFound || ![src containsString:@"for (;;)"]) return src;
    const NSRange body = [src rangeOfString:@"\n{" options:0 range:NSMakeRange(entry.location, src.length - entry.location)];
    if (body.location == NSNotFound) return src;
    NSMutableString* out = [src mutableCopy];
    const NSUInteger at = NSMaxRange(body);
    [out replaceOccurrencesOfString:@"for (;;)"
                         withString:@"for (uint _snx_g = 0u; _snx_g < 2048u && _snx_n++ < 65536u; _snx_g++)"
                            options:0
                              range:NSMakeRange(at, out.length - at)];
    [out replaceOccurrencesOfString:@"for (;;)"
                         withString:@"for (uint _snx_g = 0u; _snx_g < 2048u; _snx_g++)"
                            options:0
                              range:NSMakeRange(0, at)];
    const NSRange now = [out rangeOfString:@"\n{" options:0 range:NSMakeRange([out rangeOfString:@" main0("].location, 65536 < out.length - entry.location ? 65536 : out.length - entry.location)];
    if (now.location != NSNotFound) [out insertString:@"\n    uint _snx_n = 0u;" atIndex:NSMaxRange(now)];
    return out;
}

/* A Metal function has 16 sampler slots, and SPIRV-Cross gives one to each texture, also to those that the shader
   only reads with texel coordinates. This drops the samplers that nothing uses and numbers the others again. */
static NSString* pack_samplers(MtlShader* sh, NSString* src) {
    if (![src containsString:@"[[sampler(16)]]"]) return src;
    NSRegularExpression* re =
        [NSRegularExpression regularExpressionWithPattern:@",?\\s*sampler\\s+([A-Za-z0-9_]+)\\s*\\[\\[sampler\\(([0-9]+)\\)\\]\\]"
                                                  options:0
                                                    error:nil];
    /* the entry point's parameters, and how often the text names each sampler (one pass: a large shader has 700 KB) */
    const NSRange entry = [src rangeOfString:@" main0("];
    if (entry.location == NSNotFound) return src;
    const NSRange body = [src rangeOfString:@"\n{" options:0 range:NSMakeRange(entry.location, src.length - entry.location)];
    if (body.location == NSNotFound) return src;
    NSArray<NSTextCheckingResult*>* all = [re matchesInString:src options:0 range:NSMakeRange(entry.location, body.location - entry.location)];
    NSCountedSet<NSString*>* uses = [NSCountedSet set];
    const char* text = src.UTF8String;
    for (const char* p = text; (p = strstr(p, "Smplr")); p += 5) {
        const char* b = p;
        while (b > text && (b[-1] == '_' || snx_is_alnum(b[-1]))) b--;
        size_t len = (size_t)(p - b) + 5;
        while (b[len] == '_' || snx_is_alnum(b[len])) len++;
        [uses addObject:[[NSString alloc] initWithBytes:b length:len encoding:NSUTF8StringEncoding]];
    }
    NSMutableString* out = [src mutableCopy];
    u32 to[MTL_MAX_TEX_SLOTS];
    memset(to, 0xFF, sizeof to);
    u32 n = 0;
    NSString* first = nil;
    NSMutableArray<NSString*>* over = [NSMutableArray array];
    NSMutableArray<NSString*>* decl = [NSMutableArray arrayWithCapacity:all.count];
    for (NSTextCheckingResult* m in all) {
        NSString* name = [src substringWithRange:[m rangeAtIndex:1]];
        const u32 old = (u32)[src substringWithRange:[m rangeAtIndex:2]].intValue;
        if ([uses countForObject:name] <= 1) {
            [decl addObject:@""];
        } else if (n == 16) {
            [decl addObject:@""];
            [over addObject:name];
        } else {
            if (!first) first = name;
            if (old < MTL_MAX_TEX_SLOTS) to[old] = n;
            [decl addObject:[NSString stringWithFormat:@", sampler %@ [[sampler(%u)]]", name, n++]];
        }
    }
    for (NSUInteger i = all.count; i-- > 0;) [out replaceCharactersInRange:all[i].range withString:decl[i]];
    /* shortcut: past 16 used samplers the rest take the first one, argument buffers when a game needs more */
    for (NSString* name in over) {
        WARN_LIMIT(4, "mtl: shader %llx uses more than 16 samplers\n", (unsigned long long)sh->key);
        [out replaceOccurrencesOfString:name withString:first options:0 range:NSMakeRange(0, out.length)];
    }
    for (u32 i = 0; i < MTL_MAX_TEX_SLOTS; i++)
        if (sh->binds.smp_bind[i] != UINT32_MAX) sh->binds.smp_bind[i] = sh->binds.smp_bind[i] < MTL_MAX_TEX_SLOTS ? to[sh->binds.smp_bind[i]] : UINT32_MAX;
    return out;
}

/* the Metal text of a shader and its bindings (sh->binds), or nil */
static NSString* convert_spirv(MtlShader* sh, const u32* spv, size_t words) {
    const u64 cross_t0 = plat_ns();
    @autoreleasepool {
        spvc_context ctx = NULL;
        if (spvc_context_create(&ctx) != SPVC_SUCCESS) return nil;

        spvc_parsed_ir ir = NULL;
        if (spvc_context_parse_spirv(ctx, spv, words, &ir) != SPVC_SUCCESS) {
            spvc_context_destroy(ctx);
            return nil;
        }

        spvc_compiler compiler = NULL;
        if (spvc_context_create_compiler(ctx, SPVC_BACKEND_MSL, ir,
                                         SPVC_CAPTURE_MODE_TAKE_OWNERSHIP, &compiler) != SPVC_SUCCESS) {
            spvc_context_destroy(ctx);
            return nil;
        }

        /* Metal 3.2 is the first with coherent buffers and a fence without a control barrier */
        int coherent = 0;
        if (@available(macOS 15.0, iOS 18.0, *)) coherent = sh->stage == ST_CS;
        spvc_compiler_options opts = NULL;
        if (spvc_compiler_create_compiler_options(compiler, &opts) == SPVC_SUCCESS) {
            spvc_compiler_options_set_uint(opts, SPVC_COMPILER_OPTION_MSL_VERSION,
                                           coherent ? SPVC_MAKE_MSL_VERSION(3, 2, 0) : SPVC_MAKE_MSL_VERSION(2, 4, 0));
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
        if (coherent) {
            /* an invocation sees what another stored, as in global memory on the console: a culling program hands its
               nodes from one invocation to the next, and one that read an old node wrote over the indirect draws */
            spvc_resources res = NULL;
            const spvc_reflected_resource* ls = NULL;
            size_t n = 0;
            if (spvc_compiler_create_shader_resources(compiler, &res) == SPVC_SUCCESS &&
                spvc_resources_get_resource_list_for_type(res, SPVC_RESOURCE_TYPE_STORAGE_BUFFER, &ls, &n) == SPVC_SUCCESS)
                for (size_t k = 0; k < n; k++) spvc_compiler_set_decoration(compiler, ls[k].id, SpvDecorationCoherent, 1);
        }

        const char* msl_src = NULL;
        if (spvc_compiler_compile(compiler, &msl_src) != SPVC_SUCCESS || !msl_src) {
            WARN_LIMIT(16, "mtl: SPIRV-Cross MSL compile failed (stage=%d, key=%llx): %s\n",
                       sh->stage, (unsigned long long)sh->key, spvc_context_get_last_error_string(ctx));
            spvc_context_destroy(ctx);
            return nil;
        }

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
                u32* m = dir ? &sh->binds.out_loc_mask : &sh->binds.in_loc_mask;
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
        mtl_slow(MTL_SLOW_CROSS, cross_t0);
        const u64 text_t0 = plat_ns();
        NSString* src = break_self_traps(msl_src);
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
            src = bound_loops(src);
            src = pack_samplers(sh, src);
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
        mtl_slow(MTL_SLOW_TEXT, text_t0);
        return src;
    }
}

static int compile_spirv_to_mtl(MtlShader* sh, const u32* spv, size_t words, u64 code_gva) {
    @autoreleasepool {
        init_bindings(sh);
        if (!spv || !words || !g_mtl.device) return 0;
        u64 t0 = plat_ns();
        NSError* err = nil;
        const u64 key = mtl_text_key(spv, words, sh->stage);
        id<MTLLibrary> lib = mtl_text_find(key, sh->stage, &sh->binds);
        NSString* src = nil;
        if (!lib) {
            src = convert_spirv(sh, spv, words);
            if (!src) return 0;
            t0 = plat_ns();
            lib = mtl_text_compile(src, sh->stage, &err);
            if (lib) mtl_text_keep(key, sh->stage, &sh->binds, src);
        }
        mtl_slow(MTL_SLOW_COMPILE, t0);
        const u64 ms = (plat_ns() - t0) / 1000000;
        if (ms > 200)
            LOGV("mtl: shader %llx took %llu ms to compile (%lu characters)\n", (unsigned long long)sh->key,
                 (unsigned long long)ms, (unsigned long)src.length);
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
    const u64 xfb = xfb_on ? snx_fnv1a(SNX_FNV_BASIS, &ds->xfb, sizeof ds->xfb) | 1 : 0;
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
    const u64 gh = (code_gva * 0x9e3779b97f4a7c15ull) ^ ((u64)(stage + 1) * 0x517cc1b727220a95ull) ^ (u64)is_compute ^ ((u64)clip_en << 17) ^ xfb ^
                   (fv == &fv0 ? 0 : snx_fnv1a(SNX_FNV_BASIS, fv, sizeof *fv)); /* a draw looks up both forms */
    const u32 gc_idx = (u32)((gh >> 40) & (MTL_SH_GVA_CACHE_N - 1u));
    MtlShGvaCache* gc = &g_sh_gva_cache[gc_idx];
    MtlShader* gsh = gc->sh;
    if (gsh && gc->gva == code_gva && gc->stage == stage && gc->is_compute == is_compute &&
        gc->xfb == xfb && gc->ints == attr_ints && gc->sints == attr_sints && gc->clip_en == clip_en &&
        !memcmp(&gc->fv, fv, sizeof *fv)) {
        const u32 epoch = vk_ww_epoch();
        const u64 gen = gpu_mem_generation();
        if (gc->epoch == epoch && gc->gen == gen) return gsh->failed ? NULL : gsh;
        u8 head[MTL_SH_HEAD_BYTES];
        if (gmem_read(code_gva, head, sizeof head) == 0 && snx_fnv1a(SNX_FNV_BASIS, head, sizeof head) == gc->head) {
            gc->epoch = epoch;
            gc->gen = gen;
            return gsh->failed ? NULL : gsh;
        }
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
            g_sh_gva_cache[gc_idx] = (MtlShGvaCache){ code_gva, stage, is_compute, xfb, attr_ints, attr_sints, clip_en, *fv, head_hash, s };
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

    const u64 t0 = plat_ns();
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
    /* the key's fields, for the translators of both consoles */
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
        spv = shader_to_spirv(code_buf, xlate_bytes, eff_stage, &sh->si, &words,
                              SH_FTZ_NATIVE, 0, 0, is_compute ? 1 : 0);
        g_shader_cb_read = NULL;
        g_cb_ds = NULL;
        g_cb_cs = NULL;
        pthread_mutex_unlock(&g_cb_lock);
    } else {
        spv = shader_to_spirv(code_buf, xlate_bytes, eff_stage, &sh->si, &words,
                              SH_FTZ_NATIVE, 0, 0, is_compute ? 1 : 0);
    }
    free(code_buf);
    mtl_slow(MTL_SLOW_TRANSLATE, t0);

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
    g_sh_gva_cache[gc_idx] = (MtlShGvaCache){ code_gva, stage, is_compute, xfb, attr_ints, attr_sints, clip_en, *fv, head_hash, sh };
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
