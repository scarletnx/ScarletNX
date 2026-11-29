/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The native audio renderer (src/nx/nn/audio_renderer.c), its handlers called as the hooks call them, on a stand-in
   CPU over a guest buffer, with audren.c's renderers over a stand-in DSP and a stand-in SDK: the managers
   RequestUpdateAudioRenderer runs are functions of the test's, found by their class and method under the names four
   SDKs give them (0.12, 1.3, 3.5 and 20.5), which write and read sections of known sizes. Checked: the parameters
   the renderer is opened with for each layout, the handle of two words and of one and what its functions answer,
   the update's header, sections and order for each way an SDK writes it, the answer's sections and the frames'
   count, each failure's result, audio_renderer.hook's table by SDK version, and a 32-bit game of each 32-bit SDK
   read through its table's adapters */
#include "nx/hle/services/services_int.h"
#include <stdarg.h>

#include "nx/nn/audio_renderer.c"
#include "nx/hle/services/audren.c"
#include "nx/hle/services/audio_host.c"
#include "nx/hle/hle.c"
#include "nn/hooks.hook.inc" /* audio_renderer.hook's table and adapters */
#include "support/hook32_read.h"

u8* g_mem;
u64 g_as_size = AS_MAX; /* the reservation's size, mem.c's, which this test does not link */
static unsigned test_checks;
static void test_fail(const char* expression, int line) {
    fprintf(stderr, "nn_audio_renderer.c:%d: check failed: %s\n", line, expression);
    exit(1);
}
#define CHECK(expr)                                                                                                    \
    do {                                                                                                               \
        test_checks++;                                                                                                 \
        if (!(expr)) test_fail(#expr, __LINE__);                                                                       \
    } while (0)

void pm_init(PMutex* m) { (void)m; }
void pm_lock(PMutex* m) { (void)m; }
void pm_unlock(PMutex* m) { (void)m; }
void pm_lock_announce(PMutex* m, const char* name) { (void)m, (void)name; }
static char test_last_log[256]; /* the last warning */
void logf_(int level, const char* format, ...) {
    va_list ap;
    if (level) return;
    va_start(ap, format);
    vsnprintf(test_last_log, sizeof test_last_log, format, ap);
    va_end(ap);
}
struct PAudio {
    int unused;
};
PAudio* plat_audio_open(u32 rate, u32 channels) {
    (void)rate, (void)channels;
    return NULL;
}
void plat_audio_close(PAudio* a) { (void)a; }
int plat_audio_queue(PAudio* a, const void* samples, u32 bytes) {
    (void)a, (void)samples, (void)bytes;
    return 1;
}
u32 plat_audio_queued(PAudio* a) {
    (void)a;
    return 0;
}
void plat_audio_start(PAudio* a, int started) { (void)a, (void)started; }
void plat_audio_volume(PAudio* a, float volume) { (void)a, (void)volume; }
u32 ev_handle(u32 ev) { return ev == 0x77 ? 7 : 0; }

/* ---- the stand-in DSP: the parameters a renderer was made with, the update it was given, and its answer */
static u8 test_params[0x34];
static int test_refuse, test_update_result;
static unsigned test_states, test_updates;
static u64 test_in_size, test_out_size;
static u8 test_in[0x400];
ARState* audren_state_new(const u8* params) {
    ARState* s;
    memcpy(test_params, params, sizeof test_params);
    if (test_refuse) return NULL;
    s = calloc(1, sizeof *s);
    CHECK(s != NULL);
    test_states++;
    return s;
}
void audren_state_free(ARState* s) {
    if (s) test_states--;
    free(s);
}
/* the answer's section sizes, as its header gives them: memory pool, voice, effect, sink, performance, behavior */
static u32 test_answer[6] = {0x20, 0x30, 0x10, 0x40, 0x10, 0xb0};
#define ANSWER_TOTAL (0x40 + 0x20 + 0x30 + 0x10 + 0x40 + 0x10 + 0xb0 + 0x10)
int audren_state_update(ARState* s, const u8* in, u64 in_size, u8* out, u64 out_size) {
    static const u8 word[6] = {0x08, 0x0c, 0x14, 0x1c, 0x20, 0x04};
    u32 at = 0x40;
    (void)s;
    test_updates++;
    test_in_size = in_size;
    test_out_size = out_size;
    CHECK(in_size <= sizeof test_in);
    memcpy(test_in, in, (size_t)in_size);
    if (test_update_result) return test_update_result;
    memset(out, 0, 0x40);
    for (int i = 0; i < 6; i++) {
        snx_st_le32(out + word[i], test_answer[i]);
        at += test_answer[i];
    }
    snx_st_le32(out + 0x28, 0x10);
    snx_st_le64(out + at, 0x123456789ull); /* the frames rendered so far */
    snx_st_le32(out + 0x3c, at + 0x10);
    return 0;
}
int audren_revision(u32 rev) { return (int)(rev >> 24) - '0'; }
int audren_frame(ARState* s, i16* stereo) {
    (void)s, (void)stereo;
    return 0;
}

/* ---- the stand-in SDK: each manager's method at its own address, named as SDK 3.5, 20.5, 1.3 or 0.12 names it. An
   SDK from 3 on writes the voices' sections with UpdateVoiceRelatedParameters; the two before it with a method each,
   and SDK 0 has no SplitterInfoManager. NULL: a method the stand-in doesn't export */
#define SDK_FN(k)  (0x9000u + 0x10u * (u32)(k))
#define SDK_CREATE 0xa000u
#define SDK_SIGNAL 0xa010u
#define SDK_3      0
#define SDK_20     1
#define SDK_1      2
#define SDK_0      3
static const char* const test_names[4][M_COUNT] = {
    {"_ZNK2nn5audio15BehaviorManager17UpdateInParameterEPv", "_ZN2nn5audio17MemoryPoolManager17UpdateInParameterEPv",
     "_ZN2nn5audio16VoiceInfoManager28UpdateVoiceRelatedParametersEPvPmS3_",
     "_ZN2nn5audio13EffectManager24UpdateEffectsInParameterEPv",
     "_ZN2nn5audio19SplitterInfoManager17UpdateInParameterEPv", "_ZN2nn5audio10MixManager20UpdateMixInParameterEPv",
     "_ZN2nn5audio11SinkManager21UpdateSinkInParameterEPNS0_6common15SinkInParameterE",
     "_ZN2nn5audio24PerformanceBufferManager17UpdateInParameterEPv",
     "_ZN2nn5audio17MemoryPoolManager15UpdateOutStatusEPv",
     "_ZN2nn5audio16VoiceInfoManager20UpdateVoiceOutStatusEPNS0_9VoiceInfo9OutStatusE",
     "_ZN2nn5audio13EffectManager21UpdateEffectOutStatusEPNS0_10EffectInfo9OutStatusE",
     "_ZN2nn5audio11SinkManager19UpdateSinkOutStatusEPNS0_6common13SinkOutStatusE",
     "_ZN2nn5audio24PerformanceBufferManager15UpdateOutStatusEPKv",
     "_ZN2nn5audio15BehaviorManager15UpdateOutStatusEPKv", "_ZNK2nn5audio15BehaviorManager11GetRevisionEv",
     "_ZN2nn5audio15BehaviorManager11CheckErrorsEv"},
    {"_ZNK2nn5audio15BehaviorManager17UpdateInParameterEPNS0_8renderer3ipc8Behavior10UpdateDataILi0EEE",
     "_ZN2nn5audio17MemoryPoolManager17UpdateInParameterEPNS0_8renderer3ipc10MemoryPool10UpdateDataILi0EEE",
     "_ZN2nn5audio16VoiceInfoManager28UpdateVoiceRelatedParametersEPvPmS3_",
     "_ZN2nn5audio13EffectManager24UpdateEffectsInParameterEPNS0_8renderer3ipc6Effect10UpdateDataILi2EEE",
     "_ZN2nn5audio19SplitterInfoManager17UpdateInParameterEPv", "_ZN2nn5audio10MixManager20UpdateMixInParameterEPv",
     "_ZN2nn5audio11SinkManager21UpdateSinkInParameterEPNS0_8renderer3ipc4Sink10UpdateDataILi0EEE",
     "_ZN2nn5audio24PerformanceBufferManager17UpdateInParameterEPNS0_8renderer3ipc18PerformanceMetrics10UpdateDataILi0EEE",
     "_ZN2nn5audio17MemoryPoolManager15UpdateOutStatusEPKNS0_8renderer3ipc10MemoryPool10StatusDataILi0EEE",
     "_ZN2nn5audio16VoiceInfoManager20UpdateVoiceOutStatusEPKNS0_8renderer3ipc5Voice10StatusDataILi0EEE",
     "_ZN2nn5audio13EffectManager21UpdateEffectOutStatusEPKNS0_8renderer3ipc6Effect10StatusDataILi1EEE",
     "_ZN2nn5audio11SinkManager19UpdateSinkOutStatusEPKNS0_8renderer3ipc4Sink10StatusDataILi0EEE",
     "_ZN2nn5audio24PerformanceBufferManager15UpdateOutStatusEPKNS0_8renderer3ipc18PerformanceMetrics10StatusDataILi0EEE",
     "_ZN2nn5audio15BehaviorManager15UpdateOutStatusEPKNS0_8renderer3ipc8Behavior10StatusDataILi0EEE",
     "_ZNK2nn5audio15BehaviorManager11GetRevisionEv", "_ZN2nn5audio15BehaviorManager11CheckErrorsEv"},
    {"_ZNK2nn5audio15BehaviorManager17UpdateInParameterEPv", "_ZN2nn5audio17MemoryPoolManager17UpdateInParameterEPv",
     NULL, "_ZN2nn5audio13EffectManager24UpdateEffectsInParameterEPv",
     "_ZN2nn5audio19SplitterInfoManager17UpdateInParameterEPv", "_ZN2nn5audio10MixManager20UpdateMixInParameterEPv",
     "_ZN2nn5audio11SinkManager21UpdateSinkInParameterEPNS0_6common15SinkInParameterE",
     "_ZN2nn5audio24PerformanceBufferManager17UpdateInParameterEPv",
     "_ZN2nn5audio17MemoryPoolManager15UpdateOutStatusEPv",
     "_ZN2nn5audio16VoiceInfoManager20UpdateVoiceOutStatusEPNS0_9VoiceInfo9OutStatusE",
     "_ZN2nn5audio13EffectManager21UpdateEffectOutStatusEPNS0_10EffectInfo9OutStatusE",
     "_ZN2nn5audio11SinkManager19UpdateSinkOutStatusEPNS0_6common13SinkOutStatusE",
     "_ZN2nn5audio24PerformanceBufferManager15UpdateOutStatusEPKv",
     "_ZN2nn5audio15BehaviorManager15UpdateOutStatusEPKv", "_ZNK2nn5audio15BehaviorManager11GetRevisionEv",
     "_ZN2nn5audio15BehaviorManager11CheckErrorsEv",
     "_ZN2nn5audio16VoiceInfoManager37UpdateVoiceChannelResourceInParameterEPNS0_20VoiceChannelResource11InParameterE",
     "_ZN2nn5audio16VoiceInfoManager22UpdateVoiceInParameterEPNS0_9VoiceInfo11InParameterE"},
    {"_ZNK2nn5audio15BehaviorManager17UpdateInParameterEPv", "_ZN2nn5audio17MemoryPoolManager17UpdateInParameterEPv",
     NULL, "_ZN2nn5audio13EffectManager24UpdateEffectsInParameterEPv", NULL,
     "_ZN2nn5audio10MixManager20UpdateMixInParameterEPv",
     "_ZN2nn5audio11SinkManager21UpdateSinkInParameterEPNS0_6common15SinkInParameterE",
     "_ZN2nn5audio24PerformanceBufferManager17UpdateInParameterEPv",
     "_ZN2nn5audio17MemoryPoolManager15UpdateOutStatusEPv",
     "_ZN2nn5audio16VoiceInfoManager20UpdateVoiceOutStatusEPNS0_9VoiceInfo9OutStatusE",
     "_ZN2nn5audio13EffectManager21UpdateEffectOutStatusEPNS0_10EffectInfo9OutStatusE",
     "_ZN2nn5audio11SinkManager19UpdateSinkOutStatusEPNS0_6common13SinkOutStatusE",
     "_ZN2nn5audio24PerformanceBufferManager15UpdateOutStatusEPKv",
     "_ZN2nn5audio15BehaviorManager15UpdateOutStatusEPKv", "_ZNK2nn5audio15BehaviorManager11GetRevisionEv",
     "_ZN2nn5audio15BehaviorManager11CheckErrorsEv",
     "_ZN2nn5audio16VoiceInfoManager37UpdateVoiceChannelResourceInParameterEPNS0_20VoiceChannelResource11InParameterE",
     "_ZN2nn5audio16VoiceInfoManager22UpdateVoiceInParameterEPNS0_9VoiceInfo11InParameterE"}};
static int test_sdk, test_missing = -1, test_no_os;
int kernel_symbol(u32 i, u64* addr, const char** name) {
    if (i == 0) { /* a function of another library's first, and one with no name */
        *addr = 0x8000, *name = "_ZN2nn2os9LockMutexEPNS0_9MutexTypeE";
        return 1;
    }
    if (i == 1) {
        *addr = 0x8010, *name = NULL;
        return 1;
    }
    if (i - 2 >= M_COUNT) return 0;
    *addr = SDK_FN(i - 2);
    *name = test_names[test_sdk][i - 2];
    if ((int)(i - 2) == test_missing || !*name) *name = "_ZN2nn5audio9SomethingEv";
    return 1;
}
u64 kernel_find_symbol_exact(const char* name) {
    if (test_no_os) return 0;
    if (!strcmp(name, "_ZN2nn2os17CreateSystemEventEPNS0_15SystemEventTypeENS0_14EventClearModeEb")) return SDK_CREATE;
    if (!strcmp(name, "_ZN2nn2os17SignalSystemEventEPNS0_15SystemEventTypeE")) return SDK_SIGNAL;
    return 0;
}
static u64 test_attached_to;
static unsigned test_attached;
static int test_no_attach;
int hook_attach_handle(CPU* c, u64 event, u32 handle) {
    (void)c;
    if (test_no_attach || !handle) return 0;
    CHECK(handle == 7);
    test_attached_to = event;
    test_attached++;
    return 1;
}

/* the game's thread as the runtime holds it (KThread): its CPU and, for a 32-bit game, its registers in one object,
   each found from the other by its place, as arm.c finds them. An adapter takes the registers through a restrict
   pointer, so a handler's way to them has to start at that pointer. The module is set while the test plays a 32-bit
   game */
typedef struct {
    CPU cpu;
    SnxArmCPU arm;
} Thread32;
static Thread32 thread;
static const SnxArmModule test_arm_module;
const SnxArmModule* g_arm_mod;
SnxArmCPU* arm_cpu(CPU* c) { return &((Thread32*)(void*)((char*)c - offsetof(Thread32, cpu)))->arm; }
CPU* hook_a32_cpu(SnxArmCPU* a) { return &((Thread32*)(void*)((char*)a - offsetof(Thread32, arm)))->cpu; }
#define T_CONFIG       0x1000u /* the game's AudioRendererConfig: its managers at 0x100 * (place / 8 + 1) */
#define T_HANDLE       0x1800u
#define T_PARAM        0x1900u
#define T_EVENT        0x1a00u
#define T_FRAMES       0x1b00u /* where the SDK keeps the rendered frames' count */
#define T_IN           0x2000u
#define T_OUT          0x3000u
#define T_STACK        0x7000u
#define MANAGER(place) (0x100u * ((u32)(place) / 8 + 1) + 0x4000u)
/* the sections the stand-in managers write: behavior, memory pool, voice (two sizes), effect, splitter, mix, sink,
   performance */
static const u32 test_section[8] = {0x18, 0x40, 0x60, 0x08, 0x20, 0x28, 0x30, 0x10};
#define VOICE_RESOURCE 0x50u
#define UPDATE_TOTAL   (0x40u + 0x18 + 0x40 + 0x60 + VOICE_RESOURCE + 0x08 + 0x20 + 0x28 + 0x30 + 0x10)
static int test_calls[64], test_ncalls, test_wrong_section = -1, test_check_errors;
static u64 test_created, test_signaled, test_cursor;
static void test_guest_call(CPU* c, u64 fn, u64 a0, u64 a1, u64 a2, u64 a3) {
    int m;
    if (fn == SDK_CREATE) {
        CHECK(a1 == 1 && a2 == 0); /* auto clear, not shared between processes */
        test_created = a0;
        return;
    }
    if (fn == SDK_SIGNAL) {
        test_signaled = a0;
        return;
    }
    m = (int)((fn - SDK_FN(0)) / 0x10);
    CHECK(fn >= SDK_FN(0) && m < M_COUNT && test_ncalls < 64);
    test_calls[test_ncalls++] = m;
    /* the manager the config holds for the method: a 32-bit game's config holds a 4-byte pointer each */
    CHECK(a0 == MANAGER(g_methods[m].manager));
    /* the handler's two words are above the callee's frames, when the voices' sizes come back through them: sp, or
       a 32-bit game's r13 */
    CHECK((g_arm_mod ? arm_cpu(c)->r[13] : c->x[31]) == (g_hle.audio.ren_fn[M_VOICE_IN] ? T_STACK - 0x20 : T_STACK));
    if (m == M_VOICE_RESOURCE_IN || m == M_VOICE_INFO_IN) { /* each of the voices' sections, its size the result */
        u32 size = m == M_VOICE_INFO_IN ? test_section[M_VOICE_IN] : VOICE_RESOURCE;
        CHECK(a1 == test_cursor);
        memset(GP(a1), m == M_VOICE_INFO_IN ? 0xA0 + M_VOICE_IN : 0xB0, size);
        test_cursor += size;
        c->x[0] = size;
    } else if (m <= M_PERFORMANCE_IN) {
        CHECK(a1 == test_cursor); /* each section where the one before ended */
        memset(GP(a1), 0xA0 + m, test_section[m]);
        test_cursor += test_section[m];
        if (m == M_VOICE_IN) { /* its two size_t, of 4 bytes in a 32-bit game */
            CHECK(a2 == T_STACK - 0x20 && a3 == T_STACK - (g_arm_mod ? 0x1c : 0x18));
            memset(GP(a1 + test_section[m]), 0xB0, VOICE_RESOURCE);
            if (g_arm_mod) {
                snx_st_le32(GP(a2), test_section[m]);
                snx_st_le32(GP(a3), VOICE_RESOURCE);
            } else {
                snx_st_le64(GP(a2), test_section[m]);
                snx_st_le64(GP(a3), VOICE_RESOURCE);
            }
            test_cursor += VOICE_RESOURCE;
            c->x[0] = 0xdead; /* its sizes come back through its pointers */
        } else
            c->x[0] = test_section[m];
    } else if (m <= M_BEHAVIOR_OUT) {
        if (m == M_POOL_OUT) test_cursor = T_OUT + 0x40; /* the answer's sections start after its header */
        CHECK(a1 == test_cursor);
        c->x[0] = test_answer[m - M_POOL_OUT] + (m == test_wrong_section ? 8 : 0);
        test_cursor += c->x[0];
    } else if (m == M_REVISION)
        c->x[0] = 0x38564552; /* "REV8" */
    else
        c->x[0] = (u64)test_check_errors;
}

/* a 32-bit game's function leaves its result in r0, and nothing the handler may read in x0 */
void hook_guest_call(CPU* c, u64 fn, u64 a0, u64 a1, u64 a2, u64 a3) {
    test_guest_call(c, fn, a0, a1, a2, a3);
    if (g_arm_mod) {
        arm_cpu(c)->r[0] = (u32)c->x[0]; /* through the handler's CPU, as the handler reads it */
        c->x[0] = 0xbad0bad0bad0ull;
    }
}

static void config(const HookLayout_nn_audio_AudioRendererConfig* L, u64 in_size, u64 out_size) {
    memset(GP(T_CONFIG), 0, 0x100);
    for (u32 place = 0; place < 0x40; place += 8) snx_st_le64(GP(T_CONFIG + place), MANAGER(place));
    if (L->in.offset > 0x40) snx_st_le64(GP(T_CONFIG + 0x40), T_FRAMES);
    hook_put_addr(&thread.cpu, L->in, T_CONFIG, T_IN);
    hook_put_u64(&thread.cpu, L->in_size, T_CONFIG, in_size);
    hook_put_addr(&thread.cpu, L->out, T_CONFIG, T_OUT);
    hook_put_u64(&thread.cpu, L->out_size, T_CONFIG, out_size);
    memset(GP(T_IN), 0xEE, 0x400);
    memset(GP(T_OUT), 0xEE, 0x400);
    snx_st_le64(GP(T_FRAMES), 0);
    test_ncalls = 0;
    test_cursor = T_IN + 0x40;
    thread.cpu.x[31] = T_STACK;
}
/* a public AudioRendererParameter: 48 kHz, 240 samples, 6 mix buffers, 2 submixes, 24 voices, 1 sink, 4 effects, 3
   performance frames, voice drop, 2 splitters of 8 channels, the rendering device and execution mode, and the
   revision where the layout has it */
static void parameter(const HookLayout_nn_audio_AudioRendererParameter* L, u32 device, u32 mode, u32 revision) {
    static const u32 counts[8] = {48000, 240, 6, 2, 24, 1, 4, 3};
    memset(GP(T_PARAM), 0, 0x40);
    for (u32 i = 0; i < 8; i++) snx_st_le32(GP(T_PARAM + 4 * i), counts[i]);
    GP(T_PARAM)[0x20] = 1;
    snx_st_le32(GP(T_PARAM + 0x24), 2);
    snx_st_le32(GP(T_PARAM + 0x28), 8);
    snx_st_le32(GP(T_PARAM + 0x2c), device);
    if (L->revision.offset > 0x30) snx_st_le32(GP(T_PARAM + 0x30), mode);
    if (L->revision.offset > 0x34) snx_st_le32(GP(T_PARAM + 0x34), 0x1234); /* the external context's size */
    hook_put_u32(&thread.cpu, L->revision, T_PARAM, revision);
}

/* A 32-bit game (SDK 0.12.16), through its table's adapters (audio_renderer.hook's a32): a handle of one 4-byte word,
   a config of 4-byte managers and buffers, each method's result from r0, the size_t functions under their own
   symbols with the stack's argument, and no hook for a 32-bit SDK that was not read */
static u32 call32(u32 sdk, const char* symbol, u32 r0, u32 r1, u32 r2, u32 r3, u32 stack) {
    u32 versions[HOOK_KEYS] = {0};
    int first, k;
    versions[HOOK_SDK] = sdk;
    k = hook_select(&hook32_table, symbol, versions, &first);
    if (k < 0) return 0xffffffffu;
    thread.arm.r[0] = r0, thread.arm.r[1] = r1, thread.arm.r[2] = r2, thread.arm.r[3] = r3, thread.arm.r[13] = T_STACK,
    thread.arm.r[14] = 0x8000;
    snx_st_le32(GP(T_STACK), stack);
    hook32_fn[k](&thread.arm);
    CHECK(thread.arm.r[15] == 0x8000 && thread.arm.r[13] == T_STACK);
    return thread.arm.r[0];
}
static void test_a32(void) {
    static const char open[] =
        "_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleERKNS0_22AudioRendererParameterEPvj";
    static const char open_event[] =
        "_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleEPNS_2os11SystemEventERKNS0_22"
        "AudioRendererParameterEPvj";
    static const char update[] =
        "_ZN2nn5audio26RequestUpdateAudioRendererENS0_19AudioRendererHandleEPKNS0_19AudioRendererConfigE";
    static const char limit[] = "_ZN2nn5audio34SetAudioRendererRenderingTimeLimitENS0_19AudioRendererHandleEi";
    static const char work[] = "_ZN2nn5audio30GetAudioRendererWorkBufferSizeERKNS0_22AudioRendererParameterE";
    static const HookLayout_nn_audio_AudioRendererParameter P30 = {0x34, {0x30}};
    const u32 sdk = 0x000c10; /* 0.12.16 */
    unsigned attached = test_attached, before;
    u32 id, total = UPDATE_TOTAL - 0x20;
    thread.arm.mem = g_mem, thread.arm.mem_size = 0x10000;
    g_arm_mod = &test_arm_module;
    test_sdk = SDK_0;
    g_hle.audio.ren_fn_found = 0;
    memset(g_hle.audio.ren_fn, 0, sizeof g_hle.audio.ren_fn);
    /* a range for each SDK read, where the 64-bit SDKs keep one layout: below 1.0.0 0.12.16's 13 functions, the limit's
       setter under its two declarations; from 4.0.0 below 6.0.0 4.4.0's, those and the execution, SDK 3 on's
       declarations of the handle's; and from 9.0.0 below 11.0.0 10.6.0's, with its own update. None for 1 to 3, 6 to 8
       or past 10.x */
    CHECK(HOOK32_COUNT == 44 && hook32_count_at(HOOK32_SDK_0) == 14 && hook32_count_at(HOOK32_SDK_4) == 15 &&
          hook32_count_at(0x050400) == 15 && hook32_count_at(HOOK32_SDK_10) == 15 && hook32_count_at(0x090300) == 15);
    CHECK(hook32_count_at(0x010000) == 0 && hook32_count_at(0x030500) == 0 && hook32_count_at(0x070000) == 0 &&
          hook32_count_at(HOOK32_SDK_11) == 0);
    parameter(&P30, 0, 0, 0x31564552);
    CHECK(call32(sdk, work, T_PARAM, 0, 0, 0, 0) ==
          (u32)nnaudio_get_renderer_work_buffer_size(&thread.cpu, &P30, T_PARAM));
    /* the handle: 4 bytes, the 4 after them the game's */
    memset(GP(T_HANDLE), 0xCC, 0x18);
    CHECK(call32(sdk, open, T_HANDLE, T_PARAM, 0x5000, 0x10000, 0) == 0);
    id = snx_ld_le32(GP(T_HANDLE));
    CHECK(audren_at(id) && GP(T_HANDLE)[4] == 0xCC && !memcmp(test_params, GP(T_PARAM), 0x34));
    CHECK(call32(sdk, "_ZN2nn5audio26GetAudioRendererSampleRateENS0_19AudioRendererHandleE", id, 0xdead, 0, 0, 0) ==
          48000);
    CHECK(call32(sdk, "_ZN2nn5audio18StartAudioRendererENS0_19AudioRendererHandleE", id, 0xdead, 0, 0, 0) == 0);
    CHECK(call32(sdk, "_ZN2nn5audio21GetAudioRendererStateENS0_19AudioRendererHandleE", id, 0xdead, 0, 0, 0) == 0);
    call32(sdk, limit, id, 45, 0xdead, 0, 0);
    CHECK(audren_at(id)->limit == 45);
    CHECK(call32(sdk, "_ZN2nn5audio29QueryAudioRendererSystemEventEPNS0_19AudioRendererHandleEPNS_2os11SystemEventE",
                 T_HANDLE, T_EVENT, 0, 0, 0) == 0);
    CHECK(test_attached == attached + 1 && test_attached_to == T_EVENT);
    /* the update: the config's managers and buffers in 4-byte fields, where the 32-bit SDK has them */
    memset(GP(T_CONFIG), 0, 0x100);
    for (u32 place = 0; place < 0x38; place += 8) snx_st_le32(GP(T_CONFIG + place / 2), MANAGER(place));
    snx_st_le32(GP(T_CONFIG + 0x2c), T_IN);
    snx_st_le32(GP(T_CONFIG + 0x30), 0x400);
    snx_st_le32(GP(T_CONFIG + 0x34), T_OUT);
    snx_st_le32(GP(T_CONFIG + 0x38), ANSWER_TOTAL);
    memset(GP(T_IN), 0xEE, 0x400);
    memset(GP(T_OUT), 0xEE, 0x400);
    test_ncalls = 0;
    test_cursor = T_IN + 0x40;
    thread.cpu.x[31] = T_STACK;
    before = test_updates;
    CHECK(call32(sdk, update, id, T_CONFIG, 0xdead, 0, 0) == 0 && test_updates == before + 1);
    CHECK(test_ncalls == 16 && test_calls[3] == M_VOICE_RESOURCE_IN && test_calls[4] == M_VOICE_INFO_IN);
    CHECK(test_in_size == total && test_out_size == ANSWER_TOTAL && snx_ld_le32(test_in + 0x3c) == total);
    CHECK(snx_ld_le32(test_in) == 0x38564552 && snx_ld_le32(test_in + 0x24) == 0 && test_in[total - 1] == 0xA7);
    /* what CheckErrors left in r0 is the result */
    test_ncalls = 0;
    test_cursor = T_IN + 0x40;
    test_check_errors = 0x1234;
    CHECK(call32(sdk, update, id, T_CONFIG, 0, 0, 0) == 0x1234);
    test_check_errors = 0;
    call32(sdk, "_ZN2nn5audio18CloseAudioRendererENS0_19AudioRendererHandleE", id, 0xdead, 0, 0, 0);
    CHECK(audren_at(id) == NULL && test_states == 0);
    /* with the game's SystemEvent: the size is the stack's word, the event the second register's */
    CHECK(call32(sdk, open_event, T_HANDLE, T_EVENT + 0x40, T_PARAM, 0x5000, 0x10000) == 0);
    CHECK(test_attached == attached + 2 && test_attached_to == T_EVENT + 0x40);
    call32(sdk, "_ZN2nn5audio18CloseAudioRendererENS0_19AudioRendererHandleE", snx_ld_le32(GP(T_HANDLE)), 0, 0, 0, 0);
    CHECK(test_states == 0);
    /* a 32-bit SDK that was not read has no open and no update; the 64-bit symbols of a size_t are not its */
    CHECK(call32(0x010301, open, T_HANDLE, T_PARAM, 0, 0, 0) == 0xffffffffu);
    CHECK(call32(0x010301, update, 1, T_CONFIG, 0, 0, 0) == 0xffffffffu);
    CHECK(call32(sdk, "_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleERKNS0_22AudioRendererParameterEPvm",
                 T_HANDLE, T_PARAM, 0, 0, 0) == 0xffffffffu);
    g_arm_mod = NULL;
}
/* A 32-bit game of SDK 4.4.0, as SDK 3 to 5's: the parameter's revision at 0x34, a handle of two 4-byte words (r0 and
   r1), a config of 4-byte managers with its buffers at 0x28, and the voices' sizes through two 4-byte words below
   r13; none for a 32-bit SDK between the two read */
static void test_a32_440(void) {
    static const char open[] =
        "_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleERKNS0_22AudioRendererParameterEPvj";
    static const char update[] =
        "_ZN2nn5audio26RequestUpdateAudioRendererENS0_19AudioRendererHandleEPKNS0_19AudioRendererConfigE";
    static const char work[] = "_ZN2nn5audio30GetAudioRendererWorkBufferSizeERKNS0_22AudioRendererParameterE";
    static const HookLayout_nn_audio_AudioRendererParameter P34 = {0x38, {0x34}};
    const u32 sdk = 0x040400;
    u32 id;
    unsigned before;
    thread.arm.mem = g_mem, thread.arm.mem_size = 0x10000;
    g_arm_mod = &test_arm_module;
    test_sdk = SDK_3;
    g_hle.audio.ren_fn_found = 0;
    memset(g_hle.audio.ren_fn, 0, sizeof g_hle.audio.ren_fn);
    parameter(&P34, 0, 0, 0x34564552);
    CHECK(call32(sdk, work, T_PARAM, 0, 0, 0, 0) ==
          (u32)nnaudio_get_renderer_work_buffer_size(&thread.cpu, &P34, T_PARAM));
    /* the handle: two words of 4 bytes, the renderer's and a context of 0, the 4 after them the game's */
    memset(GP(T_HANDLE), 0xCC, 0x18);
    CHECK(call32(sdk, open, T_HANDLE, T_PARAM, 0x5000, 0x10000, 0) == 0);
    id = snx_ld_le32(GP(T_HANDLE));
    CHECK(audren_at(id) && snx_ld_le32(GP(T_HANDLE + 4)) == 0 && GP(T_HANDLE)[8] == 0xCC);
    CHECK(call32(sdk, "_ZN2nn5audio26GetAudioRendererSampleRateENS0_19AudioRendererHandleE", id, 0, 0, 0, 0) == 48000);
    CHECK(call32(sdk, "_ZN2nn5audio18StartAudioRendererENS0_19AudioRendererHandleE", id, 0, 0, 0, 0) == 0);
    call32(sdk, "_ZN2nn5audio34SetAudioRendererRenderingTimeLimitENS0_19AudioRendererHandleEi", id, 0, 70, 0, 0);
    CHECK(audren_at(id)->limit == 70);
    /* the update: the config in r2, the managers at half their 64-bit places, the buffers at 0x28 to 0x34 */
    memset(GP(T_CONFIG), 0, 0x100);
    for (u32 place = 0; place < 0x40; place += 8) snx_st_le32(GP(T_CONFIG + place / 2), MANAGER(place));
    snx_st_le32(GP(T_CONFIG + 0x28), T_IN);
    snx_st_le32(GP(T_CONFIG + 0x2c), 0x400);
    snx_st_le32(GP(T_CONFIG + 0x30), T_OUT);
    snx_st_le32(GP(T_CONFIG + 0x34), ANSWER_TOTAL);
    memset(GP(T_IN), 0xEE, 0x400);
    memset(GP(T_OUT), 0xEE, 0x400);
    test_ncalls = 0;
    test_cursor = T_IN + 0x40;
    before = test_updates;
    CHECK(call32(sdk, update, id, 0, T_CONFIG, 0, 0) == 0 && test_updates == before + 1);
    CHECK(test_ncalls == 16 && test_calls[3] == M_VOICE_IN && test_calls[5] == M_SPLITTER_IN);
    CHECK(test_in_size == UPDATE_TOTAL && test_out_size == ANSWER_TOTAL && snx_ld_le32(test_in + 0x3c) == UPDATE_TOTAL);
    CHECK(snx_ld_le32(test_in + HEADER_VOICE_RESOURCE) == VOICE_RESOURCE && snx_ld_le32(test_in + 0x0c) == 0x60);
    call32(sdk, "_ZN2nn5audio18CloseAudioRendererENS0_19AudioRendererHandleE", id, 0, 0, 0, 0);
    CHECK(audren_at(id) == NULL && test_states == 0);
    /* a 32-bit SDK between the two read: no open, no update */
    CHECK(call32(0x030500, open, T_HANDLE, T_PARAM, 0, 0, 0) == 0xffffffffu);
    CHECK(call32(0x030500, update, 1, 0, T_CONFIG, 0, 0) == 0xffffffffu);
    g_arm_mod = NULL;
    g_hle.audio.ren_fn_found = 0;
    memset(g_hle.audio.ren_fn, 0, sizeof g_hle.audio.ren_fn);
}

/* A 32-bit game of SDK 10.6.0, through its table's adapters: SDK 9 on's parameter (its revision at 0x34), the handle
   two words, the managers at half their 64-bit places, the buffers at 0x2c to 0x38 and, at 0x20, the 4-byte address
   the render info's 16 bytes go to */
static void test_a32_1060(void) {
    static const char open[] =
        "_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleERKNS0_22AudioRendererParameterEPvj";
    static const char update[] =
        "_ZN2nn5audio26RequestUpdateAudioRendererENS0_19AudioRendererHandleEPKNS0_19AudioRendererConfigE";
    static const char work[] = "_ZN2nn5audio30GetAudioRendererWorkBufferSizeERKNS0_22AudioRendererParameterE";
    static const HookLayout_nn_audio_AudioRendererParameter P34 = {0x38, {0x34}};
    const u32 sdk = 0x0a0600;
    u32 versions[HOOK_KEYS] = {0}, id;
    int first;
    unsigned before;
    thread.arm.mem = g_mem, thread.arm.mem_size = 0x10000;
    g_arm_mod = &test_arm_module;
    test_sdk = SDK_3;
    g_hle.audio.ren_fn_found = 0;
    memset(g_hle.audio.ren_fn, 0, sizeof g_hle.audio.ren_fn);
    versions[HOOK_SDK] = sdk;
    CHECK(!strcmp(hook32_handler[hook_select(&hook32_table, update, versions, &first)],
                  "nnaudio_request_update_frames32"));
    parameter(&P34, 0, 0, 0x38564552);
    CHECK(call32(sdk, work, T_PARAM, 0, 0, 0, 0) ==
          (u32)nnaudio_get_renderer_work_buffer_size(&thread.cpu, &P34, T_PARAM));
    memset(GP(T_HANDLE), 0xCC, 0x18);
    CHECK(call32(sdk, open, T_HANDLE, T_PARAM, 0x5000, 0x10000, 0) == 0);
    id = snx_ld_le32(GP(T_HANDLE));
    CHECK(audren_at(id) && snx_ld_le32(GP(T_HANDLE + 4)) == 0 && GP(T_HANDLE)[8] == 0xCC);
    CHECK(call32(sdk, "_ZN2nn5audio18StartAudioRendererENS0_19AudioRendererHandleE", id, 0, 0, 0, 0) == 0);
    memset(GP(T_CONFIG), 0, 0x100);
    for (u32 place = 0; place < 0x40; place += 8) snx_st_le32(GP(T_CONFIG + place / 2), MANAGER(place));
    snx_st_le32(GP(T_CONFIG + 0x20), T_FRAMES);
    snx_st_le32(GP(T_CONFIG + 0x2c), T_IN);
    snx_st_le32(GP(T_CONFIG + 0x30), 0x400);
    snx_st_le32(GP(T_CONFIG + 0x34), T_OUT);
    snx_st_le32(GP(T_CONFIG + 0x38), ANSWER_TOTAL);
    memset(GP(T_IN), 0xEE, 0x400);
    memset(GP(T_OUT), 0xEE, 0x400);
    memset(GP(T_FRAMES), 0xCC, 0x18);
    test_ncalls = 0;
    test_cursor = T_IN + 0x40;
    before = test_updates;
    CHECK(call32(sdk, update, id, 0, T_CONFIG, 0, 0) == 0 && test_updates == before + 1);
    CHECK(test_ncalls == 16 && test_calls[3] == M_VOICE_IN && test_calls[5] == M_SPLITTER_IN);
    CHECK(test_in_size == UPDATE_TOTAL && test_out_size == ANSWER_TOTAL && snx_ld_le32(test_in + 0x3c) == UPDATE_TOTAL);
    /* the render info's 16 bytes, the frames' count and the 8 after it, as the answer has them, and nothing past */
    CHECK(snx_ld_le64(GP(T_FRAMES)) == 0x123456789ull && GP(T_FRAMES)[8] == 0xEE && GP(T_FRAMES)[15] == 0xEE &&
          GP(T_FRAMES)[16] == 0xCC);
    call32(sdk, "_ZN2nn5audio18CloseAudioRendererENS0_19AudioRendererHandleE", id, 0, 0, 0, 0);
    CHECK(audren_at(id) == NULL && test_states == 0);
    /* a 32-bit SDK of 6 to 8, between the ranges: no open, no update */
    CHECK(call32(0x070000, open, T_HANDLE, T_PARAM, 0, 0, 0) == 0xffffffffu);
    CHECK(call32(0x070000, update, 1, 0, T_CONFIG, 0, 0) == 0xffffffffu);
    g_arm_mod = NULL;
    g_hle.audio.ren_fn_found = 0;
    memset(g_hle.audio.ren_fn, 0, sizeof g_hle.audio.ren_fn);
}

int main(void) {
    static const HookLayout_nn_audio_AudioRendererParameter P34 = {0x38, {0x34}}, P38 = {0x3c, {0x38}},
                                                            P30 = {0x34, {0x30}};
    static const HookLayout_nn_audio_AudioRendererConfig C3 = {0x70, {0x50}, {0x58}, {0x60}, {0x68}},
                                                         C4 = {0x60, {0x40}, {0x48}, {0x50}, {0x58}},
                                                         C10 = {0x68, {0x48}, {0x50}, {0x58}, {0x60}};
    CPU* c = &thread.cpu;
    hle_init();
    g_mem = calloc(1, 0x10000);
    CHECK(g_mem != NULL);
    thread.cpu.mem = g_mem;
    g_hle.audio.ev = 0x77;

    /* OpenAudioRenderer: the parameters as the session took them, for each layout; the handle is the renderer's name
       and nothing */
    parameter(&P34, 0, 0, 0x38564552);
    memset(GP(T_HANDLE), 0xCC, 0x18);
    CHECK(nnaudio_open_renderer(c, &P34, T_HANDLE, T_PARAM, 0x5000, 0x10000) == 0);
    u64 id = snx_ld_le64(GP(T_HANDLE));
    CHECK(id == 1 && snx_ld_le64(GP(T_HANDLE + 8)) == 0 && GP(T_HANDLE)[0x10] == 0xCC && test_states == 1);
    CHECK(!memcmp(test_params, GP(T_PARAM), 0x20) && test_params[0x20] == 1 && test_params[0x22] == 0);
    CHECK(snx_ld_le32(test_params + 0x24) == 2 && snx_ld_le32(test_params + 0x28) == 8);
    CHECK(snx_ld_le32(test_params + 0x2c) == 0 && snx_ld_le32(test_params + 0x30) == 0x38564552);
    /* what the handle's functions answer: the parameters, stopped until Start, the limit and the voice drop as set */
    CHECK(nnaudio_get_renderer_sample_rate(c, id, 0) == 48000 && nnaudio_get_renderer_sample_count(c, id, 0) == 240);
    CHECK(nnaudio_get_renderer_mix_buffer_count(c, id, 0) == 6 && nnaudio_get_renderer_state(c, id, 0) == 1);
    CHECK(nnaudio_start_renderer(c, id, 0) == 0 && nnaudio_get_renderer_state(c, id, 0) == 0);
    nnaudio_stop_renderer(c, id, 0);
    CHECK(nnaudio_get_renderer_state(c, id, 0) == 1 && nnaudio_get_renderer_time_limit(c, id, 0) == 100);
    nnaudio_set_renderer_time_limit(c, id, 0, 75);
    CHECK(nnaudio_get_renderer_time_limit(c, id, 0) == 75 && nnaudio_get_renderer_voice_drop(c, id, 0) == 1.0f);
    nnaudio_set_renderer_voice_drop(c, id, 0, 0.5f);
    CHECK(nnaudio_get_renderer_voice_drop(c, id, 0) == 0.5f && nnaudio_get_renderer_execution_mode(c, id, 0) == 0);
    CHECK(nnaudio_get_renderer_rendering_device(c, id, 0) == 0);
    /* QueryAudioRendererSystemEvent: the clock's event attached to the game's SystemEvent */
    CHECK(nnaudio_query_renderer_event(c, T_HANDLE, T_EVENT) == 0 && test_attached == 1 && test_attached_to == T_EVENT);
    /* a handle that names no renderer: each call named in the log, and the answers of a stopped one */
    test_last_log[0] = 0;
    CHECK(nnaudio_start_renderer(c, 9, 0) == RC(153, 1536) && strstr(test_last_log, "StartAudioRenderer") &&
          strstr(test_last_log, "0x9"));
    CHECK(nnaudio_get_renderer_state(c, 0, 0) == 1 && nnaudio_get_renderer_sample_rate(c, 0x1234567, 0) == 0);
    nnaudio_close_renderer(c, id, 0);
    CHECK(test_states == 0 && audren_at(1) == NULL);

    /* the layout of SDK 6.5 and 8.2: the revision one word later, the word before it the external context's size.
       With the game's SystemEvent: the renderer's event attached */
    parameter(&P38, 0, 0, 0x37564552);
    CHECK(nnaudio_open_renderer_event(c, &P38, T_HANDLE, T_EVENT + 0x40, T_PARAM, 0x5000, 0x10000) == 0);
    CHECK(snx_ld_le32(test_params + 0x2c) == 0x1234 && snx_ld_le32(test_params + 0x30) == 0x37564552);
    CHECK(test_attached == 2 && test_attached_to == T_EVENT + 0x40 && !test_created);
    nnaudio_close_renderer(c, snx_ld_le64(GP(T_HANDLE)), 0);
    /* the layout before SDK 2: the session's own struct, handed over as it is, and a handle of one word, the word
       after it left alone. Its limit is set by the second argument */
    parameter(&P30, 0x4321, 0, 0x32564552);
    memset(GP(T_HANDLE), 0xCC, 0x18);
    CHECK(nnaudio_open_renderer_word(c, &P30, T_HANDLE, T_PARAM, 0x5000, 0x10000) == 0);
    id = snx_ld_le64(GP(T_HANDLE));
    CHECK(audren_at((u32)id) && GP(T_HANDLE)[8] == 0xCC && !memcmp(test_params, GP(T_PARAM), 0x34));
    CHECK(snx_ld_le32(test_params + 0x2c) == 0x4321 && snx_ld_le32(test_params + 0x30) == 0x32564552);
    nnaudio_set_renderer_time_limit_word(c, id, 40);
    CHECK(nnaudio_get_renderer_time_limit(c, id, 0xabcdef) == 40);
    nnaudio_close_renderer(c, id, 0xabcdef);
    memset(GP(T_HANDLE), 0xCC, 0x18);
    CHECK(nnaudio_open_renderer_event_word(c, &P30, T_HANDLE, T_EVENT + 0x80, T_PARAM, 0x5000, 0x10000) == 0);
    CHECK(GP(T_HANDLE)[8] == 0xCC && test_attached == 3 && test_attached_to == T_EVENT + 0x80);
    nnaudio_close_renderer(c, snx_ld_le64(GP(T_HANDLE)), 0);
    test_attached = 2;
    /* a renderer the game executes itself, on the device that says so: the game's SystemEvent is made by the SDK, and
       signaled after each ExecuteAudioRendererRendering; no event of the clock's for it */
    parameter(&P34, 1, 1, 0x38564552);
    CHECK(nnaudio_open_renderer_event(c, &P34, T_HANDLE, T_EVENT, T_PARAM, 0x5000, 0x10000) == 0);
    id = snx_ld_le64(GP(T_HANDLE));
    CHECK(test_params[0x22] == 1 && test_params[0x23] == 1 && test_created == T_EVENT && test_attached == 2);
    CHECK(nnaudio_get_renderer_execution_mode(c, id, 0) == 1 && nnaudio_get_renderer_rendering_device(c, id, 0) == 1);
    CHECK(nnaudio_query_renderer_event(c, T_HANDLE, T_EVENT) == RC(153, 513));
    CHECK(nnaudio_execute_renderer(c, id, 0) == 0 && test_signaled == T_EVENT);
    nnaudio_close_renderer(c, id, 0);
    CHECK(nnaudio_execute_renderer(c, id, 0) == RC(153, 1536));
    /* refused: a revision past the newest understood, and parameters the DSP makes no renderer with; the handle is
       left as it was and the log names the numbers */
    parameter(&P34, 0, 0, 0x41564552); /* REVA: 17 */
    memset(GP(T_HANDLE), 0xCC, 0x10);
    test_last_log[0] = 0;
    CHECK(nnaudio_open_renderer(c, &P34, T_HANDLE, T_PARAM, 0x5000, 0x10000) == RC(153, 1537));
    CHECK(GP(T_HANDLE)[0] == 0xCC && strstr(test_last_log, "17") && strstr(test_last_log, "16"));
    parameter(&P34, 0, 0, 0x38564552);
    test_refuse = 1;
    test_last_log[0] = 0;
    CHECK(nnaudio_open_renderer(c, &P34, T_HANDLE, T_PARAM, 0x5000, 0x10000) == RC(153, 2) && GP(T_HANDLE)[0] == 0xCC);
    CHECK(strstr(test_last_log, "24 voices") && strstr(test_last_log, "48000 Hz") && test_states == 0);
    test_refuse = 0;
    /* GetAudioRendererWorkBufferSize: a whole number of pages that grows with the voices */
    u64 small = nnaudio_get_renderer_work_buffer_size(c, &P34, T_PARAM);
    snx_st_le32(GP(T_PARAM + 16), 96);
    CHECK(small && !(small & 0xfff) && nnaudio_get_renderer_work_buffer_size(c, &P34, T_PARAM) > small);

    /* RequestUpdateAudioRenderer, for the config of each SDK read and the managers' names of each way an SDK writes
       the update: the voices' sections by one method (the voices first, then their channel resources, as the
       stand-in writes them) or by two (the channel resources first), and no splitter section in SDK 0 */
    enum { PLAIN, FRAMES, WORD, FIRST };
    static const HookLayout_nn_audio_AudioRendererConfig C0 = {0x68, {0x48}, {0x50}, {0x58}, {0x60}};
    static const struct {
        const HookLayout_nn_audio_AudioRendererConfig* layout;
        int kind, sdk;
    } cases[6] = {{&C3, PLAIN, SDK_3},    {&C4, PLAIN, SDK_3}, {&C3, FRAMES, SDK_3},
                  {&C10, FRAMES, SDK_20}, {&C3, WORD, SDK_1},  {&C0, FIRST, SDK_0}};
    static const int order[] = {M_REVISION,       M_BEHAVIOR_IN,     M_POOL_IN,      M_VOICE_IN,
                                M_EFFECT_IN,      M_SPLITTER_IN,     M_MIX_IN,       M_SINK_IN,
                                M_PERFORMANCE_IN, M_POOL_OUT,        M_VOICE_OUT,    M_EFFECT_OUT,
                                M_SINK_OUT,       M_PERFORMANCE_OUT, M_BEHAVIOR_OUT, M_CHECK_ERRORS};
    static const int order_word[] = {
        M_REVISION,    M_BEHAVIOR_IN, M_POOL_IN,         M_VOICE_RESOURCE_IN, M_VOICE_INFO_IN, M_EFFECT_IN,
        M_SPLITTER_IN, M_MIX_IN,      M_SINK_IN,         M_PERFORMANCE_IN,    M_POOL_OUT,      M_VOICE_OUT,
        M_EFFECT_OUT,  M_SINK_OUT,    M_PERFORMANCE_OUT, M_BEHAVIOR_OUT,      M_CHECK_ERRORS};
    static const int order_first[] = {M_REVISION,       M_BEHAVIOR_IN,     M_POOL_IN,      M_VOICE_RESOURCE_IN,
                                      M_VOICE_INFO_IN,  M_EFFECT_IN,       M_MIX_IN,       M_SINK_IN,
                                      M_PERFORMANCE_IN, M_POOL_OUT,        M_VOICE_OUT,    M_EFFECT_OUT,
                                      M_SINK_OUT,       M_PERFORMANCE_OUT, M_BEHAVIOR_OUT, M_CHECK_ERRORS};
    parameter(&P34, 0, 0, 0x38564552);
    CHECK(nnaudio_open_renderer(c, &P34, T_HANDLE, T_PARAM, 0x5000, 0x10000) == 0);
    id = snx_ld_le64(GP(T_HANDLE));
    for (int i = 0; i < 6; i++) {
        const HookLayout_nn_audio_AudioRendererConfig* L = cases[i].layout;
        int kind = cases[i].kind, split = kind == WORD || kind == FIRST;
        u32 splitter = kind == FIRST ? 0 : 0x20, total = UPDATE_TOTAL - 0x20 + splitter, rc;
        u32 voices = 0x40 + 0x18 + 0x40; /* where the voices' sections start */
        unsigned before = test_updates;
        test_sdk = cases[i].sdk;
        g_hle.audio.ren_fn_found = 0; /* another game's SDK: its managers looked for again */
        memset(g_hle.audio.ren_fn, 0, sizeof g_hle.audio.ren_fn);
        config(L, 0x400, ANSWER_TOTAL);
        rc = kind == PLAIN    ? nnaudio_request_update(c, L, id, 0, T_CONFIG)
             : kind == FRAMES ? nnaudio_request_update_frames(c, L, id, 0, T_CONFIG)
             : kind == WORD   ? nnaudio_request_update_word(c, L, id, T_CONFIG)
                              : nnaudio_request_update_first(c, L, id, T_CONFIG);
        CHECK(rc == 0 && test_updates == before + 1 && thread.cpu.x[31] == T_STACK);
        if (kind == WORD)
            CHECK(test_ncalls == 17 && !memcmp(test_calls, order_word, sizeof order_word));
        else if (kind == FIRST)
            CHECK(test_ncalls == 16 && !memcmp(test_calls, order_first, sizeof order_first));
        else
            CHECK(test_ncalls == 16 && !memcmp(test_calls, order, sizeof order));
        /* the update: the revision, each section's size in its word, the total, and the sections one after another */
        CHECK(test_in_size == total && test_out_size == ANSWER_TOTAL);
        CHECK(snx_ld_le32(test_in) == 0x38564552 && snx_ld_le32(test_in + 0x04) == 0x18);
        CHECK(snx_ld_le32(test_in + 0x08) == 0x40 && snx_ld_le32(test_in + 0x0c) == 0x60);
        CHECK(snx_ld_le32(test_in + 0x10) == VOICE_RESOURCE && snx_ld_le32(test_in + 0x14) == 0x08);
        CHECK(snx_ld_le32(test_in + 0x18) == 0x28 && snx_ld_le32(test_in + 0x1c) == 0x30);
        CHECK(snx_ld_le32(test_in + 0x20) == 0x10 && snx_ld_le32(test_in + 0x24) == splitter);
        CHECK(snx_ld_le32(test_in + 0x28) == 0 && snx_ld_le32(test_in + 0x3c) == total);
        CHECK(test_in[0x40] == 0xA0 && test_in[0x40 + 0x18] == 0xA1);
        CHECK(test_in[voices] == (split ? 0xB0 : 0xA2));
        CHECK(test_in[voices + (split ? VOICE_RESOURCE : 0x60)] == (split ? 0xA2 : 0xB0));
        CHECK(test_in[voices + 0x60 + VOICE_RESOURCE] == 0xA3); /* the effects, after both */
        CHECK(test_in[voices + 0x60 + VOICE_RESOURCE + 0x08] == (kind == FIRST ? 0xA5 : 0xA4));
        CHECK(test_in[total - 1] == 0xA7 && GP(T_IN)[total] == 0xEE);
        /* the frames rendered, where the config says, for an SDK that keeps them */
        CHECK(snx_ld_le64(GP(T_FRAMES)) == (kind == FRAMES ? 0x123456789ull : 0));
    }
    test_sdk = SDK_20;
    g_hle.audio.ren_fn_found = 0;
    memset(g_hle.audio.ren_fn, 0, sizeof g_hle.audio.ren_fn);
    /* what BehaviorManager::CheckErrors gives is the result */
    config(&C10, 0x400, ANSWER_TOTAL);
    test_check_errors = 0x1234;
    CHECK(nnaudio_request_update_frames(c, &C10, id, 0, T_CONFIG) == 0x1234);
    test_check_errors = 0;
    /* the renderer's InvalidUpdateInfo: the SDK reads the errors and gives the result; InsufficientBuffer and any
       other failure are given as they are */
    config(&C10, 0x400, ANSWER_TOTAL);
    test_update_result = -41;
    CHECK(nnaudio_request_update_frames(c, &C10, id, 0, T_CONFIG) == RC(153, 41));
    CHECK(test_ncalls == 10 && test_calls[9] == M_CHECK_ERRORS && thread.cpu.x[31] == T_STACK);
    config(&C10, 0x400, ANSWER_TOTAL);
    test_update_result = -4;
    CHECK(nnaudio_request_update_frames(c, &C10, id, 0, T_CONFIG) == RC(153, 4) && test_ncalls == 9);
    test_update_result = 0;
    /* an update longer than the config's buffer: InvalidUpdateInfo before the renderer sees it, both sizes named */
    unsigned before = test_updates;
    config(&C10, UPDATE_TOTAL - 1, ANSWER_TOTAL);
    test_last_log[0] = 0;
    CHECK(nnaudio_request_update_frames(c, &C10, id, 0, T_CONFIG) == RC(153, 41) && test_updates == before);
    {
        char total[16], room[16];
        snprintf(total, sizeof total, "%u bytes", UPDATE_TOTAL);
        snprintf(room, sizeof room, "of %u", UPDATE_TOTAL - 1);
        CHECK(strstr(test_last_log, total) && strstr(test_last_log, room) && thread.cpu.x[31] == T_STACK);
    }
    /* a config with no room for a header, and an answer whose buffer is not its size or whose section is not the
       size its header says */
    config(&C10, 0x3f, ANSWER_TOTAL);
    CHECK(nnaudio_request_update_frames(c, &C10, id, 0, T_CONFIG) == RC(153, 41) && test_ncalls == 0);
    config(&C10, 0x400, ANSWER_TOTAL + 8);
    CHECK(nnaudio_request_update_frames(c, &C10, id, 0, T_CONFIG) == RC(153, 41));
    config(&C10, 0x400, ANSWER_TOTAL);
    test_wrong_section = M_EFFECT_OUT;
    CHECK(nnaudio_request_update_frames(c, &C10, id, 0, T_CONFIG) == RC(153, 41) &&
          test_calls[test_ncalls - 1] == M_EFFECT_OUT);
    test_wrong_section = -1;
    /* a handle that names no renderer */
    config(&C10, 0x400, ANSWER_TOTAL);
    CHECK(nnaudio_request_update_frames(c, &C10, 7, 0, T_CONFIG) == RC(153, 1536) && test_ncalls == 0);
    /* an SDK that exports one manager's method under no name the handler knows: OperationFailed, said once, with
       the method's name and the result */
    g_hle.audio.ren_fn_found = 0;
    memset(g_hle.audio.ren_fn, 0, sizeof g_hle.audio.ren_fn);
    test_missing = M_MIX_IN;
    config(&C10, 0x400, ANSWER_TOTAL);
    test_last_log[0] = 0;
    CHECK(nnaudio_request_update_frames(c, &C10, id, 0, T_CONFIG) == RC(153, 2) && test_ncalls == 0);
    CHECK(strstr(test_last_log, "10MixManager20UpdateMixInParameterE") && strstr(test_last_log, "0x499"));
    test_last_log[0] = 0;
    CHECK(nnaudio_request_update_frames(c, &C10, id, 0, T_CONFIG) == RC(153, 2) && !test_last_log[0]);
    test_missing = -1;
    /* an SDK that writes the voices' sections by one method, asked for an update by two: the log names the first of
       the two it doesn't export. The other way, an SDK of two methods has no UpdateVoiceRelatedParameters */
    g_hle.audio.ren_fn_found = 0;
    memset(g_hle.audio.ren_fn, 0, sizeof g_hle.audio.ren_fn);
    config(&C3, 0x400, ANSWER_TOTAL);
    test_last_log[0] = 0;
    CHECK(nnaudio_request_update_word(c, &C3, id, T_CONFIG) == RC(153, 2) && test_ncalls == 0);
    CHECK(strstr(test_last_log, "16VoiceInfoManager22UpdateVoiceInParameterE"));
    test_sdk = SDK_1;
    g_hle.audio.ren_fn_found = 0;
    memset(g_hle.audio.ren_fn, 0, sizeof g_hle.audio.ren_fn);
    config(&C3, 0x400, ANSWER_TOTAL);
    test_last_log[0] = 0;
    CHECK(nnaudio_request_update(c, &C3, id, 0, T_CONFIG) == RC(153, 2) && test_ncalls == 0);
    CHECK(strstr(test_last_log, "16VoiceInfoManager28UpdateVoiceRelatedParametersE"));
    test_sdk = SDK_20;
    g_hle.audio.ren_fn_found = 0;
    memset(g_hle.audio.ren_fn, 0, sizeof g_hle.audio.ren_fn);
    nnaudio_close_renderer(c, id, 0);
    CHECK(test_states == 0);
    /* an SDK with no AttachReadableHandleToSystemEvent, or no CreateSystemEvent: the renderer opens with no event,
       and the log says which function is missing */
    parameter(&P34, 0, 0, 0x38564552);
    test_no_attach = 1;
    test_last_log[0] = 0;
    CHECK(nnaudio_open_renderer_event(c, &P34, T_HANDLE, T_EVENT, T_PARAM, 0x5000, 0x10000) == 0);
    CHECK(strstr(test_last_log, "AttachReadableHandleToSystemEvent"));
    CHECK(nnaudio_query_renderer_event(c, T_HANDLE, T_EVENT) == RC(153, 2));
    test_no_attach = 0;
    nnaudio_close_renderer(c, snx_ld_le64(GP(T_HANDLE)), 0);
    parameter(&P34, 1, 1, 0x38564552);
    test_no_os = 1;
    test_created = 0;
    test_last_log[0] = 0;
    CHECK(nnaudio_open_renderer_event(c, &P34, T_HANDLE, T_EVENT, T_PARAM, 0x5000, 0x10000) == 0 && !test_created);
    CHECK(strstr(test_last_log, "CreateSystemEvent"));
    test_no_os = 0;
    nnaudio_close_renderer(c, snx_ld_le64(GP(T_HANDLE)), 0);
    CHECK(test_states == 0);

    /* audio_renderer.hook: the layouts and handlers for each SDK read, and none for the one that was not */
    static const struct {
        u32 sdk, revision, in;
        int words, stand_in, calls;
        const char* update;
    } read[] = {{0x000c0e, 0x30, 0x48, 1, SDK_0, 16, "nnaudio_request_update_first"},
                {0x010301, 0x30, 0x50, 1, SDK_1, 17, "nnaudio_request_update_word"},
                {0x030500, 0x34, 0x50, 2, SDK_3, 16, "nnaudio_request_update"},
                {0x040400, 0x34, 0x40, 2, SDK_3, 16, "nnaudio_request_update"},
                {0x040500, 0x34, 0x40, 2, SDK_3, 16, "nnaudio_request_update"},
                {0x0504b4, 0x34, 0x40, 2, SDK_3, 16, "nnaudio_request_update"},
                {0x060500, 0x38, 0x50, 2, SDK_3, 16, "nnaudio_request_update_frames"},
                {0x070302, 0x38, 0x50, 2, SDK_3, 16, "nnaudio_request_update_frames"},
                {0x080201, 0x38, 0x50, 2, SDK_3, 16, "nnaudio_request_update_frames"},
                {0x090300, 0x34, 0x48, 2, SDK_20, 16, "nnaudio_request_update_frames"},
                {0x0a0400, 0x34, 0x48, 2, SDK_20, 16, "nnaudio_request_update_frames"},
                {0x0b0400, 0x34, 0x48, 2, SDK_20, 16, "nnaudio_request_update_frames"},
                {0x0c0307, 0x34, 0x48, 2, SDK_20, 16, "nnaudio_request_update_frames"},
                {0x0d0302, 0x34, 0x48, 2, SDK_20, 16, "nnaudio_request_update_frames"},
                {0x0e0300, 0x34, 0x48, 2, SDK_20, 16, "nnaudio_request_update_frames"},
                {0x0f0301, 0x34, 0x48, 2, SDK_20, 16, "nnaudio_request_update_frames"},
                {0x100200, 0x34, 0x48, 2, SDK_20, 16, "nnaudio_request_update_frames"},
                {0x110503, 0x34, 0x48, 2, SDK_20, 16, "nnaudio_request_update_frames"},
                {0x120302, 0x34, 0x48, 2, SDK_20, 16, "nnaudio_request_update_frames"},
                {0x130303, 0x34, 0x48, 2, SDK_20, 16, "nnaudio_request_update_frames"},
                {0x140511, 0x34, 0x48, 2, SDK_20, 16, "nnaudio_request_update_frames"}};
    static const char open_symbol[] =
        "_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleERKNS0_22AudioRendererParameterEPvm";
    static const char update_symbol[] =
        "_ZN2nn5audio26RequestUpdateAudioRendererENS0_19AudioRendererHandleEPKNS0_19AudioRendererConfigE";
    static const char limit_symbol[] = "_ZN2nn5audio34SetAudioRendererRenderingTimeLimitENS0_19AudioRendererHandleEi";
    static const u32 unread[] = {0x020000, 0x020300, 0x02ffff};
    int first, k;
    for (unsigned i = 0; i < sizeof read / sizeof read[0]; i++) {
        u32 versions[HOOK_KEYS] = {0};
        versions[HOOK_SDK] = read[i].sdk;
        test_sdk = read[i].stand_in;
        g_hle.audio.ren_fn_found = 0;
        memset(g_hle.audio.ren_fn, 0, sizeof g_hle.audio.ren_fn);
        /* through the adapters: the open reads the revision where that SDK has it and fills a handle of that SDK's
           words, the update reads the buffers, and the limit comes after the handle's words */
        k = hook_select(&hook_table, open_symbol, versions, &first);
        CHECK(k >= 0 &&
              !strcmp(hook_handler[k], read[i].words == 1 ? "nnaudio_open_renderer_word" : "nnaudio_open_renderer"));
        memset(GP(T_PARAM), 0, 0x40);
        snx_st_le32(GP(T_PARAM), 32000);
        snx_st_le32(GP(T_PARAM + read[i].revision), 0x36564552);
        memset(GP(T_HANDLE), 0xCC, 0x18);
        c->x[0] = T_HANDLE, c->x[1] = T_PARAM, c->x[2] = 0x5000, c->x[3] = 0x10000, c->x[30] = 0x1234, c->pc = 0;
        hook_fn[k](c, 0);
        CHECK((u32)c->x[0] == 0 && c->pc == 0x1234 && snx_ld_le32(test_params + 0x30) == 0x36564552);
        CHECK(GP(T_HANDLE)[8] == (read[i].words == 1 ? 0xCC : 0) && GP(T_HANDLE)[16] == 0xCC);
        id = snx_ld_le64(GP(T_HANDLE));
        k = hook_select(&hook_table, update_symbol, versions, &first);
        CHECK(k >= 0 && !strcmp(hook_handler[k], read[i].update));
        HookLayout_nn_audio_AudioRendererConfig L = {
            0, {read[i].in}, {read[i].in + 8}, {read[i].in + 16}, {read[i].in + 24}};
        config(&L, 0x400, ANSWER_TOTAL);
        c->x[0] = id, c->x[30] = 0x1234, c->pc = 0;
        if (read[i].words == 1)
            c->x[1] = T_CONFIG, c->x[2] = 0xdead;
        else
            c->x[1] = 0, c->x[2] = T_CONFIG;
        hook_fn[k](c, 0);
        CHECK((u32)c->x[0] == 0 && c->pc == 0x1234 && test_ncalls == read[i].calls);
        CHECK(test_in_size == UPDATE_TOTAL - (read[i].stand_in == SDK_0 ? 0x20 : 0));
        k = hook_select(&hook_table, limit_symbol, versions, &first);
        CHECK(k >= 0 && !strcmp(hook_handler[k], read[i].words == 1 ? "nnaudio_set_renderer_time_limit_word"
                                                                    : "nnaudio_set_renderer_time_limit"));
        c->x[0] = id, c->x[30] = 0x1234, c->pc = 0;
        if (read[i].words == 1)
            c->x[1] = 60, c->x[2] = 0xdead;
        else
            c->x[1] = 0xabc, c->x[2] = 60;
        hook_fn[k](c, 0);
        CHECK(c->pc == 0x1234 && audren_at((u32)id)->limit == 60);
        nnaudio_close_renderer(c, id, 0);
    }
    for (unsigned i = 0; i < sizeof unread / sizeof unread[0]; i++) {
        u32 versions[HOOK_KEYS] = {0};
        versions[HOOK_SDK] = unread[i];
        CHECK(hook_select(&hook_table, open_symbol, versions, &first) == -2);
        CHECK(hook_select(&hook_table, update_symbol, versions, &first) == -2);
        CHECK(hook_select(&hook_table, limit_symbol, versions, &first) == -2);
    }
    /* the handle's functions with nothing after it, in every SDK read: a second word is not read. Not in SDK 2, whose
       own OpenAudioRenderer fills the handle: a handler would find no renderer of ours there */
    static const char* const handle_fns[] = {
        "_ZN2nn5audio18CloseAudioRendererENS0_19AudioRendererHandleE",
        "_ZN2nn5audio18StartAudioRendererENS0_19AudioRendererHandleE",
        "_ZN2nn5audio17StopAudioRendererENS0_19AudioRendererHandleE",
        "_ZN2nn5audio21GetAudioRendererStateENS0_19AudioRendererHandleE",
        "_ZN2nn5audio26GetAudioRendererSampleRateENS0_19AudioRendererHandleE",
        "_ZN2nn5audio27GetAudioRendererSampleCountENS0_19AudioRendererHandleE",
        "_ZN2nn5audio30GetAudioRendererMixBufferCountENS0_19AudioRendererHandleE",
        "_ZN2nn5audio34GetAudioRendererRenderingTimeLimitENS0_19AudioRendererHandleE",
        "_ZN2nn5audio34SetAudioRendererVoiceDropParameterENS0_19AudioRendererHandleEf",
        "_ZN2nn5audio34GetAudioRendererVoiceDropParameterENS0_19AudioRendererHandleE",
        "_ZN2nn5audio29GetAudioRendererExecutionModeENS0_19AudioRendererHandleE",
        "_ZN2nn5audio31GetAudioRendererRenderingDeviceENS0_19AudioRendererHandleE",
        "_ZN2nn5audio29QueryAudioRendererSystemEventEPNS0_19AudioRendererHandleEPNS_2os11SystemEventE",
        "_ZN2nn5audio29ExecuteAudioRendererRenderingENS0_19AudioRendererHandleE"};
    static const u32 with_handle[] = {0x000c0e, 0x010301, 0x030500, 0x090300, 0x140511};
    for (unsigned f = 0; f < sizeof handle_fns / sizeof handle_fns[0]; f++) {
        u32 versions[HOOK_KEYS] = {0};
        for (unsigned i = 0; i < sizeof with_handle / sizeof with_handle[0]; i++) {
            versions[HOOK_SDK] = with_handle[i];
            CHECK(hook_select(&hook_table, handle_fns[f], versions, &first) >= 0);
        }
        for (unsigned i = 0; i < sizeof unread / sizeof unread[0]; i++) {
            versions[HOOK_SDK] = unread[i];
            CHECK(hook_select(&hook_table, handle_fns[f], versions, &first) == -2);
        }
    }
    {
        u32 versions[HOOK_KEYS] = {0};
        versions[HOOK_SDK] = 0x140511;
        parameter(&P34, 0, 0, 0x38564552);
        CHECK(nnaudio_open_renderer(c, &P34, T_HANDLE, T_PARAM, 0x5000, 0x10000) == 0);
        id = snx_ld_le64(GP(T_HANDLE));
        k = hook_select(&hook_table, handle_fns[0], versions, &first);
        CHECK(k >= 0 && hook_key[k] == HOOK_SDK);
        c->x[0] = id, c->x[1] = 0xabc, c->x[30] = 0x1234, c->pc = 0;
        hook_fn[k](c, 0);
        CHECK(audren_at((u32)id) == NULL && test_states == 0);
    }
    test_a32();
    test_a32_440();
    test_a32_1060();
    printf("nn_audio_renderer: %u checks\n", test_checks);
    free(g_mem);
    return 0;
}
