/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The Metal text of a game's shaders, kept for the next run. SPIRV-Cross and the passes over its text took 50 ms for a
   shader, on the thread that draws, and a scene that brings 50 of them stopped for two seconds. The file holds each
   text by the hash of its SPIR-V, with the bindings that the conversion found. At the start of a run, threads compile
   all of them, so a draw finds its library made */
#import "nx/gpu/mtl/mtl_internal.h"
#include <dispatch/dispatch.h>
#include <stdlib.h>
#include <string.h>
#include "common/gpu/vk/prepared.h"
#include "common/utilities/bits.h"
#include "nx/runtime/main.h"
#include "nx/runtime/options.h"
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/plat.h"

enum { TEXT_BUCKETS = 4096, TEXT_RECORD = 1 };
typedef struct {
    u64 key;
    u32 stage, pad;
    MtlBinds binds;
} TextHead;
typedef struct Text {
    struct Text* next;
    TextHead head;
    NSString* src;
    id<MTLLibrary> lib;
    int state; /* 0: a thread or a draw may compile it, 1: one does, 2: done */
} Text;
static struct {
    SnxPrepFile file;
    Text* bucket[TEXT_BUCKETS];
    Text** list; /* in the file's order, the order of their first draws */
    u32 count, room;
    pthread_mutex_t lock;
    pthread_cond_t made;
    dispatch_group_t group;
    _Atomic u32 next, done;
    _Atomic int stop;
} g_text = {.lock = PTHREAD_MUTEX_INITIALIZER, .made = PTHREAD_COND_INITIALIZER};

id<MTLLibrary> mtl_text_compile(NSString* src, int stage, NSError** err) {
    MTLCompileOptions* o = [[MTLCompileOptions alloc] init];
    /* Maxwell shaders use infinities and NaNs (MUFU.LG2 of zero is -inf). Fast math lets the compiler assume that they
       never occur, which made black blocks and white edges. Relaxed keeps them and lets it fuse and reorder. A
       vertex shader stays Safe: a depth pass and the pass that tests for equal depths must give the same position */
    if (@available(macOS 15.0, iOS 18.0, *)) {
        if (stage == ST_CS) o.languageVersion = MTLLanguageVersion3_2;
        const int vertex = stage != ST_FS && stage != ST_CS;
        o.mathMode = vertex ? MTLMathModeSafe : MTLMathModeRelaxed;
        o.mathFloatingPointFunctions =
            vertex ? MTLMathFloatingPointFunctionsPrecise : MTLMathFloatingPointFunctionsFast;
    } else {
        o.fastMathEnabled = NO;
    }
    return [g_mtl.device newLibraryWithSource:src options:o error:err];
}

static Text* text_add(const TextHead* h, NSString* src) {
    if (g_text.count == g_text.room) {
        const u32 room = g_text.room ? g_text.room * 2 : 256;
        Text** list = realloc(g_text.list, room * sizeof *list);
        if (!list) return NULL;
        g_text.list = list;
        g_text.room = room;
    }
    Text* t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->head = *h;
    t->src = src;
    t->next = g_text.bucket[h->key % TEXT_BUCKETS];
    g_text.bucket[h->key % TEXT_BUCKETS] = t;
    g_text.list[g_text.count++] = t;
    return t;
}
static bool text_read(void* ctx, u32 type, const u8* p, u32 len) {
    (void)ctx;
    TextHead h;
    if (type != TEXT_RECORD || len <= sizeof h) return false;
    memcpy(&h, p, sizeof h);
    /* the record is padded with zeros to 8 */
    NSString* src = [[NSString alloc] initWithBytes:p + sizeof h
                                             length:strnlen((const char*)p + sizeof h, len - sizeof h)
                                           encoding:NSUTF8StringEncoding];
    return src && text_add(&h, src);
}
/* t's library, made by this thread, or by the one that has it now. The caller holds the lock */
static id<MTLLibrary> text_library(Text* t) {
    while (t->state == 1) pthread_cond_wait(&g_text.made, &g_text.lock);
    if (t->state == 0) {
        t->state = 1;
        pthread_mutex_unlock(&g_text.lock);
        id<MTLLibrary> lib = mtl_text_compile(t->src, (int)t->head.stage, nil);
        pthread_mutex_lock(&g_text.lock);
        t->lib = lib;
        t->src = nil;
        t->state = 2;
        pthread_cond_broadcast(&g_text.made);
    }
    return t->lib;
}

void mtl_text_open(void) {
    char dir[1100], path[1200];
    snprintf(dir, sizeof dir, "%sshader_cache", g_cachedir);
    plat_mkdir(dir);
    snprintf(path, sizeof path, "%s/%s.mtlshaders", dir, g_exename);
    g_text.file.who = "mtl";
    g_text.file.pack = g_settings.compress_prepared_shaders != 0;
    const u64 t0 = plat_ns();
    @autoreleasepool {
        snx_prep_open(&g_text.file, path, "SNXMTLS\n", 1, "text=" SNX_MTL_TEXT, text_read, NULL);
    }
    const u32 count = g_text.count;
    LOG("mtl: %u shaders of earlier runs read in %.0f ms\n", count, (double)(plat_ns() - t0) / 1e6);
    if (!count || !g_settings.prepare_shaders) {
        atomic_store_explicit(&g_text.done, count, memory_order_relaxed);
        return;
    }
    if (@available(macOS 13.3, *)) {
#if !TARGET_OS_IPHONE
        g_mtl.device.shouldMaximizeConcurrentCompilation = YES;
#endif
    }
    g_text.group = dispatch_group_create();
    for (int i = MAX(plat_cpu_count() - 2, 1); i > 0; i--)
        dispatch_group_async(g_text.group, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            u32 at;
            while (!atomic_load_explicit(&g_text.stop, memory_order_relaxed) &&
                   (at = atomic_fetch_add_explicit(&g_text.next, 1, memory_order_relaxed)) < count) {
                @autoreleasepool {
                    pthread_mutex_lock(&g_text.lock);
                    (void)text_library(g_text.list[at]);
                    pthread_mutex_unlock(&g_text.lock);
                }
                if (atomic_fetch_add_explicit(&g_text.done, 1, memory_order_relaxed) + 1 == count)
                    LOG("mtl: their libraries were made in %.0f ms\n", (double)(plat_ns() - t0) / 1e6);
            }
        });
}
void mtl_text_close(void) {
    atomic_store_explicit(&g_text.stop, 1, memory_order_relaxed);
    if (g_text.group) dispatch_group_wait(g_text.group, DISPATCH_TIME_FOREVER);
    snx_prep_close(&g_text.file);
}
u64 mtl_text_key(const u32* spv, size_t words, int stage) {
    return snx_fnv1a(SNX_FNV_BASIS ^ (u64)stage, spv, words * sizeof *spv);
}
id<MTLLibrary> mtl_text_find(u64 key, int stage, MtlBinds* binds) {
    id<MTLLibrary> lib = nil;
    pthread_mutex_lock(&g_text.lock);
    for (Text* t = g_text.bucket[key % TEXT_BUCKETS]; t && !lib; t = t->next)
        if (t->head.key == key && t->head.stage == (u32)stage && (lib = text_library(t))) *binds = t->head.binds;
    pthread_mutex_unlock(&g_text.lock);
    return lib;
}
void mtl_text_keep(u64 key, int stage, const MtlBinds* binds, NSString* src) {
    const TextHead h = {.key = key, .stage = (u32)stage, .binds = *binds};
    const char* text = src.UTF8String;
    if (!text) return;
    pthread_mutex_lock(&g_text.lock);
    (void)snx_prep_add(&g_text.file, TEXT_RECORD, &h, sizeof h, text, strlen(text));
    pthread_mutex_unlock(&g_text.lock);
}
void mtl_prepare(RendererPrepare* p) {
    *p = (RendererPrepare){.loaded = 1, .shaders = g_text.count, .pipes = g_text.count};
    p->pipes_made = atomic_load_explicit(&g_text.done, memory_order_relaxed);
    p->done = p->pipes_made >= p->pipes;
}
