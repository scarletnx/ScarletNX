/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors
   Ported from nxnative (MIT), Copyright (c) 2026 seedds: dm/gfx/nvn/hle_nvn.c */
/* nvn's queue, syncs and window. A submission goes to the GPU thread, which replays it (gpu/nvn/nvn_replay.c):
   its fences are syncpoint values the replay reaches. The display sets the pace, as on the console: a window texture
   comes free once the display has taken the frames before it, and no earlier than one period after its own present's
   slot (nxnative's pacer, on the display's refresh where the renderer knows it); the sync AcquireTexture hands out
   signals then, a queue that waits for that sync finishes its later work no earlier, and the fences after it signal
   then. A game waits for those as it waits for the GPU, never on the GPU thread, and in AcquireTexture only for a
   texture whose last present's slot hasn't come yet */
#include "common/utilities/bits.h"
#include "nx/gpu/nvn/nvn_object.h"
#include "nx/gpu/nvn/nvn_queue.h"
#include "nx/gpu/nvn/nvn_replay.h"
#include "nx/gpu/nvn/nvn_state.h"
#include "nx/gpu/nvn/nvn_tex.h"
#include "gpu/nvn/nvn.hook.h"
#include "nx/gpu/renderer.h"
#include "nx/runtime/platform/tracy.h"
#include "nx/hle/services/nvdrv.h"
#include "nx/hle/services/nvdrv_ctrl_gpu.h"
#include "nx/hle/kernel/kernel.h"
#include "nx/runtime/clock.h"
#include "nx/hle/services/vi.h"
#include "nx/runtime/main.h"
#include "nx/runtime/options.h"
#include "nx/runtime/platform/plat.h"
#include "nx/runtime/platform/log.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdatomic.h>

u64 nvn_now(void) { return plat_ns() + (u64)atomic_load_explicit(&g_nvn.queue.clock, memory_order_relaxed); }
/* a time on the pacer's clock as plat_ns tells it, for the renderer: 0 (unknown) for 0, or one before the process */
static u64 host_ns(u64 t) {
    i64 h = (i64)(t - (u64)atomic_load_explicit(&g_nvn.queue.clock, memory_order_relaxed));
    return t && h > 0 ? (u64)h : 0;
}

/* when the queue's work so far is done: its last wait, or now */
static u64 queue_ready(const NvnQueue* q) {
    u64 now = nvn_now();
    return q->ready > now ? q->ready : now;
}
/* a sync that signals once syncpoint syncpt reaches value (0: none), the presents' syncpoint reaches shown (0: none)
   and the pacer's clock reaches ready (a window texture's) */
static void fence_at(NvnSync* s, u32 syncpt, u32 value, u32 shown, u64 ready) {
    s->syncpt = syncpt;
    s->value = value;
    s->shown = shown;
    s->ready = ready;
    atomic_store_explicit(&s->fenced, 1, memory_order_release);
}

/* A message on the trace's timeline when a profiler is attached: the fences and presents a queue promises, by
   syncpoint and value, and the game's call that asked (its return address), which the waits' zones name too. One
   game waits on its queue's syncpoint for 40% of each frame, and the trace showed the wait, not the call or the
   fence it waits for */
/* the guest call's return address for a trace message; the tests call the queue functions with no CPU */
static unsigned long long caller(const CPU* c) { return c ? (unsigned long long)c->x[30] : 0; }
static void trace_msg(const char* fmt, ...) {
    if (!snx_tracy_attached()) return;
    char msg[128];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (n > 0 && n < (int)sizeof msg) SNX_MSG(msg, (size_t)n);
}
/* its arguments read only with a client too: a syncpoint's value or the caller for the text costs nothing without one */
#define trace_msg(...) (snx_tracy_attached() ? trace_msg(__VA_ARGS__) : (void)0)

/* The last NVN queue operation of this thread, as text. The replay zone and the present and wait messages add it.
   Build the text only while a profiler client is attached. vsnprintf caps it below NVN_QUEUE_CONTEXT_SIZE bytes. */
static _Thread_local char t_queue_context[NVN_QUEUE_CONTEXT_SIZE];

void(nvn_queue_context_set)(const char* fmt, ...) {
    if (!snx_tracy_attached()) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(t_queue_context, sizeof t_queue_context, fmt, ap);
    va_end(ap);
    if (n < 0) t_queue_context[0] = 0; /* a bad format leaves no text */
}

const char* nvn_queue_context(void) { return t_queue_context; }

/* ============================================================ queue */
#define QB(b) NVN_OBJ(NvnQueueBuilder, b)
void nvn_QueueBuilderSetDefaults(CPU* c, u64 b) {
    NvnQueueBuilder* o = QB(b);
    u64 device = o->device; /* SetDefaults keeps the device, as the game's driver does */
    (void)c;
    memset(o, 0, sizeof *o); /* guest memory: every byte the game sees */
    o->device = device;
    o->cmd_size = 65536; /* the device's defaults */
    o->compute_size = 262144;
    o->control_size = 16384;
    o->flush_threshold = 4096;
    o->priority = 100; /* the driver's default (NORMAL) */
}
/* kept for its getter: the replay runs every queue's submissions in order on one GPU thread, as they come */
void nvn_QueueBuilderSetQueuePriority(CPU* c, u64 b, i32 priority) {
    (void)c;
    QB(b)->priority = (u32)priority;
}
i32 nvn_QueueBuilderGetQueuePriority(CPU* c, u64 b) {
    (void)c;
    return (i32)QB(b)->priority;
}
void nvn_QueueBuilderSetDevice(CPU* c, u64 b, u64 d) {
    (void)c;
    QB(b)->device = d;
}
u64 nvn_QueueBuilderGetDevice(CPU* c, u64 b) {
    (void)c;
    return QB(b)->device;
}
/* the Ounce's primary queue (API 231+): a secondary queue's primary graphics queue */
void nvn_QueueBuilderSetPrimaryQueue(CPU* c, u64 b, u64 primary) {
    (void)c;
    QB(b)->primary = primary;
}
/* the Ounce's ray-tracing memory (API 231+): no ray tracing in the games the runtime runs yet */
void nvn_QueueBuilderSetRayTracingMemorySize(CPU* c, u64 b, u64 size) {
    (void)c, (void)b, (void)size;
}
u64 nvn_QueueBuilderGetRayTracingMemorySize(CPU* c, u64 b) {
    (void)c, (void)b;
    return 0;
}
u64 nvn_QueueGetTotalRayTracingMemoryUsed(CPU* c, u64 q) {
    (void)c, (void)q;
    return 0;
}
/* the sizes, 32 bits as the game's driver keeps them, each marked as set */
void nvn_QueueBuilderSetCommandMemorySize(CPU* c, u64 b, u64 size) {
    (void)c;
    QB(b)->cmd_size = (u32)size;
    QB(b)->set |= NVN_QB_SET_COMMAND;
}
void nvn_QueueBuilderSetControlMemorySize(CPU* c, u64 b, u64 size) {
    (void)c;
    QB(b)->control_size = (u32)size;
    QB(b)->set |= NVN_QB_SET_CONTROL;
}
void nvn_QueueBuilderSetCommandFlushThreshold(CPU* c, u64 b, u64 size) {
    (void)c;
    QB(b)->flush_threshold = (u32)size;
    QB(b)->set |= NVN_QB_SET_FLUSH;
}
void nvn_QueueBuilderSetFlags(CPU* c, u64 b, i32 flags) {
    (void)c;
    QB(b)->flags = (u32)flags;
}
void nvn_QueueBuilderSetComputeMemorySize(CPU* c, u64 b, u64 size) {
    (void)c;
    QB(b)->compute_size = (u32)size;
    QB(b)->set |= NVN_QB_SET_COMPUTE;
}
/* The getters of the sizes, as the game's driver answers: whether the game set the size, and in *size the size it set
   (0 when it set none: the driver's SetDefaults leaves them 0 and uses its defaults for them) */
static int qb_size(u64 b, u8 which, u32 v, u64 size) {
    int set = (QB(b)->set & which) != 0;
    gw32(size, set ? v : 0);
    return set;
}
int nvn_QueueBuilderGetCommandMemorySize(CPU* c, u64 b, u64 size) {
    (void)c;
    return qb_size(b, NVN_QB_SET_COMMAND, QB(b)->cmd_size, size);
}
int nvn_QueueBuilderGetComputeMemorySize(CPU* c, u64 b, u64 size) {
    (void)c;
    return qb_size(b, NVN_QB_SET_COMPUTE, QB(b)->compute_size, size);
}
int nvn_QueueBuilderGetControlMemorySize(CPU* c, u64 b, u64 size) {
    (void)c;
    return qb_size(b, NVN_QB_SET_CONTROL, QB(b)->control_size, size);
}
int nvn_QueueBuilderGetCommandFlushThreshold(CPU* c, u64 b, u64 size) {
    (void)c;
    return qb_size(b, NVN_QB_SET_FLUSH, QB(b)->flush_threshold, size);
}
i32 nvn_QueueBuilderGetFlags(CPU* c, u64 b) {
    (void)c;
    return (i32)QB(b)->flags;
}
u64 nvn_QueueBuilderGetMemory(CPU* c, u64 b) {
    (void)c;
    return QB(b)->memory;
}
u64 nvn_QueueBuilderGetMemorySize(CPU* c, u64 b) {
    (void)c;
    return QB(b)->memory_size;
}
/* The queue memory the game allocates, by the game's driver's rule (NVN 55.15's GetQueueMemorySize, read from its
   code): the command and control blocks, and an area of the driver's own. The area holds the fragment interlock
   buffer (1 KiB for each GPC and 4 bytes for each warp of each SM), the driver's state (more with separate samplers
   and textures), the ZCULL context and the compute memory, in blocks of 0x800 bytes (0xD00 with separate samplers).
   The GPU's shape is nvdrv's answers, which the driver reads into its device: GPCs and SMs, warps (characteristics),
   and the ZCULL context size (ZCULL_GET_CTX_SIZE), at the driver's alignment of 4 KiB. The driver's queue fails to
   initialize with less memory */
u64 nvn_QueueBuilderGetQueueMemorySize(CPU* c, u64 b) {
    const NvnQueueBuilder* o = QB(b);
    int separate = (nvn_device_flags() & NVN_DEVICE_FLAG_ENABLE_SEPARATE_SAMPLER_TEXTURE_SUPPORT) != 0;
    u64 block = separate ? 0xD00 : 0x800, area = 0;
    (void)c;
    if (!(o->flags & NVN_QUEUE_BUILDER_FLAGS_NO_FRAGMENT_INTERLOCK))
        area = snx_align_up(((u64)NVGPU_NUM_GPCS << 10) + (u64)NVGPU_SM_WARPS * NVGPU_NUM_SMS * 4, 0x100);
    area += separate ? 0x9400 : 0x7B00;
    if (!(o->flags & NVN_QUEUE_BUILDER_FLAGS_NO_ZCULL) && NVGPU_ZCULL_CTX_SIZE)
        area = snx_align_up(area, 0x1000) + snx_align_up(NVGPU_ZCULL_CTX_SIZE, 0x1000);
    area = snx_align_up(area, 0x100) + o->compute_size / block * block;
    return (u64)o->cmd_size + o->control_size + snx_align_up(area, 0x1000);
}
void nvn_QueueBuilderSetQueueMemory(CPU* c, u64 b, u64 memory, u64 size) {
    NvnQueueBuilder* o = QB(b);
    (void)c;
    o->memory = memory;
    o->memory_size = (u32)size;
}
int nvn_QueueInitialize(CPU* c, u64 q, u64 b) {
    NvnQueue o = {0};
    (void)c;
    (void)b;
    o.magic = NVN_MAGIC('Q', 'U', 'E', 'U');
    o.replay = nvn_replay_queue();
    memcpy(GP(q), &o, sizeof o);
    LOG("nvn: queue %llx initialized (replay %u)\n", (unsigned long long)q, o.replay);
    return 1;
}

/* the queue's work is done before its memory goes back to the game */
void nvn_QueueFinalize(CPU* c, u64 q) {
    NvnQueue* o = NVN_OBJ(NvnQueue, q);
    (void)c;
    if (o->magic != NVN_MAGIC('Q', 'U', 'E', 'U')) return;
    kthread_host_wait_begin();
    nvn_replay_queue_free(o->replay);
    kthread_host_wait_end();
    LOG("nvn: queue %llx finalized (replay %u)\n", (unsigned long long)q, o->replay);
    *o = (NvnQueue){0};
}
/* submissions go to the GPU thread as they are made: nothing to flush */
void nvn_QueueFlush(CPU* c, u64 q) {
    (void)c;
    (void)q;
}
/* the game may reuse every recording's memory after it */
void nvn_QueueFinish(CPU* c, u64 q) {
    (void)c;
    u32 replay = NVN_OBJ(NvnQueue, q)->replay;
    nvn_queue_context_set("finish q%u sp%u", replay, nvn_replay_syncpt(replay));
    /* no zone here: nvn_replay.c's retained "nvn queue finish" zone already names this on the trace */
    kthread_host_wait_begin();
    nvn_replay_finish(replay);
    kthread_host_wait_end();
}
/* the queue's later work waits on the GPU for the sync, so it is done no earlier than the sync signals */
static void wait_sync(NvnQueue* o, const NvnSync* s) {
    nvn_sync_hold(&o->ready, &o->shown, s);
    nvn_replay_wait(o->replay, s);
}
int nvn_QueueWaitSync(CPU* c, u64 q, u64 sync) {
    (void)c;
    NvnQueue* o = NVN_OBJ(NvnQueue, q);
    const NvnSync* s = NVN_OBJ(const NvnSync, sync);
    nvn_queue_context_set("wait q%u sp%u s%u=%u", o->replay, nvn_replay_syncpt(o->replay), s->syncpt, s->value);
    wait_sync(o, s);
    return 1;
}

/* the recordings go to the GPU thread, their fences promised now */
void nvn_QueueSubmitCommands(CPU* c, u64 q, i32 n, u64 handles) {
    NvnQueue* o = NVN_OBJ(NvnQueue, q);
    (void)c;
    nvn_queue_context_set("submit q%u sp%u", o->replay, nvn_replay_syncpt(o->replay));
    atomic_fetch_add_explicit(&g_nvn.queue.submits, 1, memory_order_relaxed);
    o->submits++;
    SNX_ZONE_V(z, "nvn submit", n > 0 ? (u64)n : 0);
    SNX_ZONE_TEXT(z, "queue %u, %d handles; %s", o->replay, n, nvn_queue_context());
    if (n > 0) {
        u64 ready = queue_ready(o);
        nvn_replay_submit(o->replay, (u32)n, handles, &ready, &o->shown);
        o->ready = ready;
    }
}
/* signals when the work submitted before it is replayed and done */
void nvn_QueueFenceSync(CPU* c, u64 q, u64 sync, i32 condition, i32 flags) {
    NvnQueue* o = NVN_OBJ(NvnQueue, q);
    const NvnSync* s = NVN_OBJ(const NvnSync, sync);
    (void)c;
    (void)condition;
    (void)flags;
    nvn_replay_fence(o->replay, sync, queue_ready(o), o->shown);
    nvn_queue_context_set("fence q%u sp%u s%u=%u", o->replay, nvn_replay_syncpt(o->replay), s->syncpt, s->value);
    trace_msg("nvn queue fence %u=%u from %llx: %s", s->syncpt, s->value, caller(c), nvn_queue_context());
}
/* A sync's present on the display, its shown value on the presents' syncpoint: waited for until the game's deadline
   (start + left, left < 0 for none), or two frame periods past the sync's ready time, after which the display counts
   as stuck (a covered window) and isn't waited for until it is found to have shown a present again, as present.c's
   pace does for vi. 0 when the game's deadline came first, else 1 (*waited set when it waited) */
static int shown_wait(const NvnSync* s, u64 start, i64 left, int* waited) {
    u32 id = nvn_replay_shown_syncpt();
    u64 now, bound, until;
    i64 wait;
    if (syncpt_wait(id, s->shown, 0)) {
        atomic_store_explicit(&g_nvn.queue.stuck, 0, memory_order_relaxed);
        return 1;
    }
    if (atomic_load_explicit(&g_nvn.queue.stuck, memory_order_relaxed)) return 1;
    now = nvn_now();
    bound = (s->ready > now ? s->ready : now) + 2 * atomic_load_explicit(&g_nvn.queue.period, memory_order_relaxed);
    until = left >= 0 && start + (u64)left < bound ? start + (u64)left : bound;
    wait = until > now ? (i64)(until - now) : 0;
    if (wait && syncpt_wait(id, s->shown, wait)) {
        *waited = 1;
        return 1;
    }
    if (until < bound) return 0;
    atomic_store_explicit(&g_nvn.queue.stuck, 1, memory_order_relaxed);
    LOG_LIMIT(8, "nvn: the display didn't show a frame in two periods: frames don't wait for it until it does\n");
    return 1;
}
/* A fenced sync signals once its syncpoint reaches its value (the replay reached it), the present it waits for is on
   the display (shown_wait) and the pacer's clock reaches its ready time: the wait blocks until all three, or for the
   timeout (nanoseconds, ~0 for good). One never fenced has nothing to wait for: the wait fails at once, whatever
   the timeout, as the game's driver answers it */
/* the wait's decision, as small bits for the wait's message: 1 the syncpoint, 2 the present on the display, 4 the
   pacer's ready time, 8 the timeout, 16 nothing fenced the sync */
enum { SYNC_W_SYNCPT = 1, SYNC_W_SHOWN = 2, SYNC_W_READY = 4, SYNC_W_TIMEOUT = 8, SYNC_W_UNFENCED = 16 };
/* *ns the wait's nanoseconds, for the trace: NULL reads no clock for it */
static i32 sync_wait(CPU* c, u64 sync, u64 timeout, u32* why, u64* ns) {
    const NvnSync* s = NVN_OBJ(const NvnSync, sync);
    /* start rolls to each phase for the timeout budget; entered stays at the call for the duration we report */
    u64 start = nvn_now(), entered = start, now, ready;
    i64 left = timeout > (u64)INT64_MAX ? -1 : (i64)timeout;
    int waited = 0;
    *why = 0;
    if (ns) *ns = 0;
    if (!atomic_load_explicit(&s->fenced, memory_order_acquire)) {
        LOG_LIMIT(8,
                  "nvn: sync %llx waited on before anything fenced it (timeout %llx, called from %llx): the wait "
                  "fails at once\n",
                  (unsigned long long)sync, (unsigned long long)timeout, caller(c));
        *why = SYNC_W_UNFENCED;
        return NVN_SYNC_WAIT_RESULT_FAILED;
    }
    if (s->syncpt && !syncpt_wait(s->syncpt, s->value, 0)) {
        *why |= SYNC_W_SYNCPT;
        if (!left || !syncpt_wait(s->syncpt, s->value, left)) {
            *why |= SYNC_W_TIMEOUT;
            if (ns) *ns = nvn_now() - entered;
            return NVN_SYNC_WAIT_RESULT_TIMEOUT_EXPIRED;
        }
        waited = 1;
    }
    if (s->shown) {
        now = nvn_now();
        if (left >= 0) left = (u64)left > now - start ? left - (i64)(now - start) : 0;
        start = now;
        *why |= SYNC_W_SHOWN;
        if (!shown_wait(s, start, left, &waited)) {
            *why |= SYNC_W_TIMEOUT;
            if (ns) *ns = nvn_now() - entered;
            return NVN_SYNC_WAIT_RESULT_TIMEOUT_EXPIRED;
        }
    }
    now = nvn_now();
    ready = s->ready;
    if (ready > now) {
        u64 used = now - start;
        *why |= SYNC_W_READY;
        if (left >= 0 && (u64)left - (used < (u64)left ? used : (u64)left) < ready - now) {
            if ((u64)left > used) plat_sleep_ns(left - (i64)used);
            *why |= SYNC_W_TIMEOUT;
            if (ns) *ns = nvn_now() - entered;
            return NVN_SYNC_WAIT_RESULT_TIMEOUT_EXPIRED;
        }
        plat_sleep_ns((i64)(ready - now));
        waited = 1;
    }
    if (ns) *ns = nvn_now() - entered;
    return waited ? NVN_SYNC_WAIT_RESULT_CONDITION_SATISFIED : NVN_SYNC_WAIT_RESULT_ALREADY_SIGNALED;
}
/* off the guest core while it waits (kthread_host_wait_begin); a poll (timeout 0) never waits */
i32 nvn_SyncWait(CPU* c, u64 sync, u64 timeout) {
    i32 r;
    u32 why = 0;
    u64 ns = 0;
    const NvnSync* s = NVN_OBJ(const NvnSync, sync);
    nvn_queue_context_set("wait s%u=%u", s->syncpt, s->value);
    if (!timeout) return sync_wait(c, sync, timeout, &why, NULL);
    /* kthread_host_wait_begin parks the fiber: a zone over the wait would show a parked thread as busy. No zone here;
       the plot carries the wait in microseconds, and the message carries why it ended and what it waited for */
    trace_msg("nvn sync wait %u=%u shown %u from %llx: %s", s->syncpt, s->value, s->shown, caller(c),
              nvn_queue_context());
    kthread_host_wait_begin();
    r = sync_wait(c, sync, timeout, &why, snx_tracy_attached() ? &ns : NULL); /* the trace's alone */
    kthread_host_wait_end();
    SNX_PLOT("nvn sync wait us", (double)(ns / 1000));
    trace_msg("nvn sync wait %u>%u at %u why %x %s %llu us: %s", s->syncpt, s->value,
              s->syncpt ? syncpt_read(s->syncpt) : 0, why,
              r == NVN_SYNC_WAIT_RESULT_TIMEOUT_EXPIRED ? "timeout"
                                                         : r == NVN_SYNC_WAIT_RESULT_FAILED ? "failed" : "met",
              (unsigned long long)(ns / 1000),
              nvn_queue_context());
    return r;
}

/* ============================================================ window */
#define WB(b) NVN_OBJ(NvnWindowBuilder, b)
void nvn_WindowBuilderSetDefaults(CPU* c, u64 b) {
    (void)c;
    memset(GP(b), 0, sizeof(NvnWindowBuilder)); /* guest memory: every byte the game sees */
    WB(b)->interval = 1;
    /* the Ounce's builder: the driver's defaults, the color space 0 and the metadata of Rec. 709 primaries with
       a D65 white point, 0.03 to 1000 nits, and content light levels of 200 and 60 (its rodata) */
    if (g_nvn.loader.api >= 231u << 16) {
        static const NvnWindowBuilderHdr hdr = {
            0, {0.64f, 0.33f, 0.3f, 0.6f, 0.15f, 0.06f, 0.3127f, 0.329f, 0.03f, 1000.0f, 200.0f, 60.0f}};
        *NVN_WB_HDR(b) = hdr;
    }
}
/* the device and the native window: one each, which SDK 5's 0x2c bytes of builder have no room for. The runtime has
   one device (nvn_device), and the native window is the last one a builder named (NvnQueueState) */
void nvn_WindowBuilderSetDevice(CPU* c, u64 b, u64 d) {
    (void)c;
    (void)b;
    (void)d;
}
void nvn_WindowBuilderSetNativeWindow(CPU* c, u64 b, u64 w) {
    (void)c;
    (void)b;
    atomic_store_explicit(&g_nvn.queue.native_window, w, memory_order_relaxed);
}
u64 nvn_WindowBuilderGetDevice(CPU* c, u64 b) {
    (void)c;
    (void)b;
    return nvn_device();
}
u64 nvn_WindowBuilderGetNativeWindow(CPU* c, u64 b) {
    (void)c;
    (void)b;
    return atomic_load_explicit(&g_nvn.queue.native_window, memory_order_relaxed);
}
void nvn_WindowBuilderSetTextures(CPU* c, u64 b, i32 n, u64 textures) {
    NvnWindowBuilder* o = WB(b);
    i32 i;
    (void)c;
    if (n < 0 || n > 4) {
        LOG("nvn: a window of %d textures: nvn keeps 4\n", n);
        n = n < 0 ? 0 : 4;
    }
    o->count = (i16)n;
    for (i = 0; i < n; i++) o->texture[i] = nvn_gptr(textures + nvn_ptr_bytes() * (u64)i);
}
void nvn_WindowFinalize(CPU* c, u64 w) {
    (void)c;
    NVN_OBJ(NvnWindow, w)->magic = 0;
}
void nvn_WindowBuilderSetPresentInterval(CPU* c, u64 b, i32 interval) {
    (void)c;
    WB(b)->interval = interval;
}
/* the textures the window takes in turn: its first n (0 or more than it has: all of them) */
void nvn_WindowBuilderSetNumActiveTextures(CPU* c, u64 b, i32 n) {
    (void)c;
    WB(b)->active = (i16)(n < 0 ? 0 : n > 0x7fff ? 0x7fff : n);
}
i32 nvn_WindowBuilderGetNumActiveTextures(CPU* c, u64 b) {
    (void)c;
    return WB(b)->active;
}
/* the textures in turn from the next acquire on, as the game's driver tells its native window */
void nvn_WindowSetNumActiveTextures(CPU* c, u64 w, i32 n) {
    (void)c;
    NVN_OBJ(NvnWindow, w)->active = n;
}
/* the textures the window takes in turn: the active ones, all when SetNumActiveTextures named none or too many */
static i32 window_active(const NvnWindow* o) { return o->active > 0 && o->active < o->count ? o->active : o->count; }
i32 nvn_WindowGetNumActiveTextures(CPU* c, u64 w) {
    (void)c;
    return window_active(NVN_OBJ(const NvnWindow, w));
}
i32 nvn_WindowGetNumTextures(CPU* c, u64 w) {
    (void)c;
    return NVN_OBJ(const NvnWindow, w)->count;
}
u64 nvn_WindowGetNativeWindow(CPU* c, u64 w) {
    (void)c;
    return NVN_OBJ(const NvnWindow, w)->native;
}
void nvn_WindowSetPresentInterval(CPU* c, u64 w, i32 interval) {
    NvnWindow* o = NVN_OBJ(NvnWindow, w);
    (void)c;
    if (o->interval != interval) LOG_LIMIT(8, "nvn: present interval %d\n", interval);
    o->interval = interval;
}
int nvn_WindowInitialize(CPU* c, u64 w, u64 b) {
    const NvnWindowBuilder* s = WB(b);
    NvnWindow o = {0};
    (void)c;
    o.magic = NVN_MAGIC('W', 'I', 'N', 'D');
    o.count = s->count;
    o.interval = s->interval;
    o.active = s->active;
    o.native = atomic_load_explicit(&g_nvn.queue.native_window, memory_order_relaxed);
    memcpy(o.texture, s->texture, sizeof o.texture);
    memcpy(GP(w), &o, sizeof o);
    if (g_nvn.loader.api >= 231u << 16) *NVN_WIN_HDR(w) = *NVN_WB_HDR(b);
    {
        static const char* const spaces[SNX_HDR_SPACES] = {"SDR", "HDR10 (PQ, BT.2020)",
                                                           "scRGB (linear, 1.0 at 80 nits)"};
        i32 format = o.count && o.texture[0] ? NVN_OBJ(NvnTexture, o.texture[0])->d.format : 0;
        LOG("nvn: window %llx: %d textures, first %dx%d format %#x, %s, present interval %d\n", (unsigned long long)w,
            o.count, o.count && o.texture[0] ? (int)NVN_OBJ(NvnTexture, o.texture[0])->d.width : 0,
            o.count && o.texture[0] ? (int)NVN_OBJ(NvnTexture, o.texture[0])->d.height : 0, format,
            spaces[nvn_window_space(g_nvn.loader.api, format)], o.interval);
    }
    return 1;
}
void nvn_WindowSetCrop(CPU* c, u64 w, i32 x, i32 y, i32 width, i32 height) {
    NvnWindow* o = NVN_OBJ(NvnWindow, w);
    (void)c;
    if (o->crop[0] != x || o->crop[1] != y || o->crop[2] != width || o->crop[3] != height)
        LOG_LIMIT(8, "nvn: window crop %d,%d %dx%d\n", x, y, width, height);
    o->crop[0] = x;
    o->crop[1] = y;
    o->crop[2] = width;
    o->crop[3] = height;
}
/* The Ounce's color space and HDR metadata (API 231). The color space is kept for its getter alone, as the console's
   driver keeps it: what a window's frames hold comes from its textures' format (nvn_obj.h nvn_window_space), and
   the metadata goes to the display with each present */
void nvn_WindowBuilderSetColorSpace(CPU* c, u64 b, i32 space) {
    (void)c;
    if (space)
        LOG_LIMIT(1,
                  "nvn: a window builder's color space %d is kept for its getter: the format of the window's "
                  "textures says what its frames hold\n",
                  space);
    NVN_WB_HDR(b)->color_space = space;
}
i32 nvn_WindowBuilderGetColorSpace(CPU* c, u64 b) {
    (void)c;
    return NVN_WB_HDR(b)->color_space;
}
static void hdr_display_set(f32* hdr, f32 rx, f32 ry, f32 gx, f32 gy, f32 bx, f32 by, f32 wx, f32 wy, f32 min,
                            f32 max) {
    const f32 v[10] = {rx, ry, gx, gy, bx, by, wx, wy, min, max};
    memcpy(hdr, v, sizeof v);
}
/* the getters' ten pointers, in the order of the setter's values */
static void hdr_display_get(const f32* hdr, u64 rx, u64 ry, u64 gx, u64 gy, u64 bx, u64 by, u64 wx, u64 wy, u64 min,
                            u64 max) {
    const u64 to[10] = {rx, ry, gx, gy, bx, by, wx, wy, min, max};
    for (u32 i = 0; i < 10; i++) memcpy(GP(to[i]), &hdr[i], sizeof hdr[i]);
}
void nvn_WindowBuilderSetHdrDisplayMetadata(CPU* c, u64 b, f32 rx, f32 ry, f32 gx, f32 gy, f32 bx, f32 by, f32 wx,
                                            f32 wy, f32 min, f32 max) {
    (void)c;
    hdr_display_set(NVN_WB_HDR(b)->hdr, rx, ry, gx, gy, bx, by, wx, wy, min, max);
}
void nvn_WindowBuilderGetHdrDisplayMetadata(CPU* c, u64 b, u64 rx, u64 ry, u64 gx, u64 gy, u64 bx, u64 by, u64 wx,
                                            u64 wy, u64 min, u64 max) {
    (void)c;
    hdr_display_get(NVN_WB_HDR(b)->hdr, rx, ry, gx, gy, bx, by, wx, wy, min, max);
}
void nvn_WindowBuilderSetHdrContentMetadata(CPU* c, u64 b, f32 max_cll, f32 max_fall) {
    (void)c;
    NVN_WB_HDR(b)->hdr[10] = max_cll;
    NVN_WB_HDR(b)->hdr[11] = max_fall;
}
void nvn_WindowBuilderGetHdrContentMetadata(CPU* c, u64 b, u64 max_cll, u64 max_fall) {
    (void)c;
    memcpy(GP(max_cll), &NVN_WB_HDR(b)->hdr[10], sizeof(f32));
    memcpy(GP(max_fall), &NVN_WB_HDR(b)->hdr[11], sizeof(f32));
}
void nvn_WindowSetHdrDisplayMetadata(CPU* c, u64 w, f32 rx, f32 ry, f32 gx, f32 gy, f32 bx, f32 by, f32 wx, f32 wy,
                                     f32 min, f32 max) {
    (void)c;
    hdr_display_set(NVN_WIN_HDR(w)->hdr, rx, ry, gx, gy, bx, by, wx, wy, min, max);
}
void nvn_WindowGetHdrDisplayMetadata(CPU* c, u64 w, u64 rx, u64 ry, u64 gx, u64 gy, u64 bx, u64 by, u64 wx, u64 wy,
                                     u64 min, u64 max) {
    (void)c;
    hdr_display_get(NVN_WIN_HDR(w)->hdr, rx, ry, gx, gy, bx, by, wx, wy, min, max);
}
void nvn_WindowSetHdrContentMetadata(CPU* c, u64 w, f32 max_cll, f32 max_fall) {
    (void)c;
    NVN_WIN_HDR(w)->hdr[10] = max_cll;
    NVN_WIN_HDR(w)->hdr[11] = max_fall;
}
void nvn_WindowGetHdrContentMetadata(CPU* c, u64 w, u64 max_cll, u64 max_fall) {
    (void)c;
    memcpy(GP(max_cll), &NVN_WIN_HDR(w)->hdr[10], sizeof(f32));
    memcpy(GP(max_fall), &NVN_WIN_HDR(w)->hdr[11], sizeof(f32));
}
/* A frame's time on the display: the window's interval in refreshes (0: no wait), or what fps_limit says. With the
   game's own pace, where the renderer learns when frames are displayed (renderer.h display_wait: a display clock,
   FIFO, frame_pacing on), the period goes onto the display's refresh as vi's does (present_display_period), and
   *paced says the window's textures also wait for the display to show the present after them */
static u64 present_period(const NvnWindow* o, int* paced) {
    int fps = atomic_load_explicit(&g_opt_fps, memory_order_relaxed);
    u64 period, refresh = 0;
    *paced = 0;
    if (!fps) return 0;
    if (fps != SNX_FPS_GAME) return 1000000000ull / (u64)fps;
    if (o->interval <= 0) return 0;
    period = (u64)o->interval * 1000000000ull / vi_refresh_hz();
    /* asked without waiting: whether the renderer can tell, and the refresh */
    if (!g_renderer->display_wait || gpu_renderer_now()->display_wait(0, &refresh) < 0) return period;
    *paced = 1;
    return present_display_period(period, refresh);
}
/* The next texture in turn, at once: the sync says when it is free, once the present that took it off the display is
   replayed, one period after its own present's slot, and once the display has taken the frames presented before, and
   the game waits for that on the CPU (SyncWait) or the GPU (QueueWaitSync), as on the console, where the display lets
   a texture go when the next one is shown, after the work before that present (one game waits for it before it
   records over its last frame's command memory). A game that renders a frame ahead keeps doing so, and the time it
   measures for a frame is its own work, not the display's pace.

   The renderer copies a texture to the display's own image as it presents it, so the display holds none of the
   game's: what the display decides is the pace. The frame is released once the frames presented before it are
   displayed but the last, so one is ready behind the display and none queues behind another, as vi's present_pace
   keeps it where frames are shown as they come. Where they are held until their refresh (frame_pacing 2), vi's pace
   waits for the last too, but a game whose frame takes it longer than a period from its release to its present (one
   that waits for its earlier frames' fences within the frame) then lost a refresh most frames: with the last frame
   left out, a frame has two periods to get to its refresh, and is held there.

   AcquireTexture waits for two things, as the game's driver takes the texture from the display's buffer queue there,
   which never hands back a buffer the display hasn't taken, so a game is never more than its window's textures ahead
   of the display. The first is the texture's last present's slot on the pacer's clock. A game that waits for its syncs
   isn't held there (one that renders a frame ahead acquires about a period before the texture's sync signals, after
   its present's slot), but one whose GPU alone waits for them (nvnCommandBufferWaitSync), and which never waits for
   the GPU on the CPU, ran on without it: one game presented 141 frames a second with an interval of 1, its presents'
   slots a minute ahead of the clock. The display's showing of the frame is the sync's (on_display), which such a game's
   queue carries to its fences.

   The second is the replay of the texture's last present (drawn): the display can't take a frame the GPU hasn't
   drawn. The pacer's clock runs on when the replay falls behind it, and one game that only polls its frame's fence
   (a timeout of 0) and goes on when it hasn't signalled ran ahead of the replay, its queue some hundred submissions
   long after a minute. It wrote its next frames' uniforms over the ones of frames still queued: a post-process pass
   read a scale and offset of another frame and drew rows of one texel. Its own present's replay, not the one after
   it, keeps the game's next frame and the replay of its last one at the same time */
static void slot_wait(const NvnWindow* o, i32 i) {
    u64 now = nvn_now();
    int drawn = !o->drawn_syncpt[i] || syncpt_wait(o->drawn_syncpt[i], o->drawn[i], 0);
    if (o->shown_at[i] <= now && drawn) return;
    u64 waited = snx_tracy_attached() ? plat_ns() : 0; /* the plot's and the message's alone */
    /* no zone over the wait: kthread_host_wait_begin parks the fiber, and a zone would show a parked thread as busy.
       The plot carries the wait in microseconds */
    kthread_host_wait_begin();
    if (o->shown_at[i] > now) plat_sleep_ns((i64)(o->shown_at[i] - now));
    if (!drawn) syncpt_wait(o->drawn_syncpt[i], o->drawn[i], -1); /* the present is queued: the replay reaches it */
    kthread_host_wait_end();
    u64 us = waited ? (plat_ns() - waited) / 1000 : 0;
    SNX_PLOT("nvn acquire wait us", (double)us);
    /* on the timeline, name what held the texture: its present's slot on the pacer, the replay of that present, or
       both. sync_wait and the replay's zone name the queue's sync waits */
    const char* reason = o->shown_at[i] > now ? (drawn ? "slot" : "slot and replay") : "replay";
    trace_msg("nvn acquire tex %d waited for %s, %llu us", i, reason, (unsigned long long)us);
}
static void acquire(NvnWindow* o, NvnSync* s, u64 index) {
    i32 n = window_active(o), i = n ? o->next % n : 0;
    o->next = n ? (i + 1) % n : 0;
    gw32(index, (u32)i);
    if (i < 4) {
        slot_wait(o, i);
        u64 now = nvn_now();
        o->released[i] = o->available[i] > now ? o->available[i] : now;
        fence_at(s, o->syncpt[i], o->value[i], o->on_display[1], o->available[i]);
    } else
        fence_at(s, 0, 0, 0, 0);
}
i32 nvn_WindowAcquireTexture(CPU* c, u64 w, u64 sync, u64 index) {
    NvnSync none = {0};
    (void)c;
    nvn_queue_context_set("acquire"); /* this call has no queue */
    acquire(NVN_OBJ(NvnWindow, w), sync ? NVN_OBJ(NvnSync, sync) : &none, index);
    return NVN_WINDOW_ACQUIRE_TEXTURE_RESULT_SUCCESS;
}
/* as the game's driver does it: the window's acquire fences a sync of the driver's own, which the queue then waits for
   (QueueWaitSync), its later work held back until the texture comes free */
i32 nvn_QueueAcquireTexture(CPU* c, u64 q, u64 w, u64 index) {
    NvnSync s = {0};
    NvnQueue* queue = NVN_OBJ(NvnQueue, q);
    (void)c;
    nvn_queue_context_set("acquire q%u sp%u", queue->replay, nvn_replay_syncpt(queue->replay));
    acquire(NVN_OBJ(NvnWindow, w), &s, index);
    wait_sync(queue, &s);
    return NVN_QUEUE_ACQUIRE_TEXTURE_RESULT_SUCCESS;
}
/* nxnative's pacer, as vsync: a present is shown one period after the one before. Early, it waits for its slot; late
   by less than a period, it is shown at once and keeps the cadence; later than that, the cadence starts again from
   now, with no burst to catch up. The slot of this present */
static u64 pace(NvnWindow* o, u64 now, u64 period) {
    u64 next;
    if (!period || !o->pace) return o->pace = now;
    next = o->pace + period;
    if (now <= next) return o->pace = next;
    return o->pace = now - next < period ? next : now;
}
/* the vi pixel format (Android's) of a window texture's NVN format, 0 for one vi doesn't show */
static u32 vi_format(u32 format) {
    switch (format) {
        case NVN_FORMAT_RGBA8:
        case NVN_FORMAT_RGBA8_SRGB: return 1; /* RGBA_8888 */
        case NVN_FORMAT_RGBX8:
        case NVN_FORMAT_RGBX8_SRGB: return 2; /* RGBX_8888 */
        case NVN_FORMAT_RGB565: return 4;
        case NVN_FORMAT_BGRA8:
        case NVN_FORMAT_BGRA8_SRGB: return 5; /* BGRA_8888 */
    }
    /* the Ounce's HDR windows, which the renderer shows from their render target alone (renderer.h present_buffer) */
    switch (nvn_window_space(g_nvn.loader.api, (i32)format)) {
        case SNX_HDR_SPACE_PQ: return RENDERER_FORMAT_RGBA_1010102;
        case SNX_HDR_SPACE_SCRGB: return RENDERER_FORMAT_RGBA_FP16;
    }
    return 0;
}
/* The frame is shown: the window's texture, once the replay has reached the present, the way vi shows a buffer (the
   render target over its memory, else its bytes). The present also ends the renderer's frame, which hands back what
   the engines that run without NVN (NVDEC's pictures, VIC's compositions of a movie) took in it: without one, a
   frame's staging grew by a fresh ring each time one filled, until about a minute into a movie the pictures stopped
   and the game, waiting on them, stopped presenting */
void nvn_QueuePresentTexture(CPU* c, u64 q, u64 w, i32 index) {
    NvnWindow* o = NVN_OBJ(NvnWindow, w);
    NvnQueue* queue = NVN_OBJ(NvnQueue, q);
    u64 tex = index >= 0 && index < 4 && index < o->count ? o->texture[index] : 0;
    NvnTexture t;
    u32 value, shown;
    int paced;
    u64 period = present_period(o, &paced), slot;
    (void)c;
    NvnReplayPresent p = {0};
    nvn_queue_context_set("present q%u sp%u %s", queue->replay, nvn_replay_syncpt(queue->replay),
                          paced ? "paced" : "immediate");
    if (o->crop[2] > 0 && o->crop[3] > 0) {
        p.crop[0] = o->crop[0];
        p.crop[1] = o->crop[1];
        p.crop[2] = o->crop[0] + o->crop[2];
        p.crop[3] = o->crop[1] + o->crop[3];
    }
    /* a lower left window's rows count up, so the game's driver queues its texture flipped (vi's FlipV, 2; NVN 55.12)
       and an upper left one's as it is */
    p.transform =
        atomic_load_explicit(&g_nvn.draw.origin, memory_order_relaxed) == NVN_WINDOW_ORIGIN_MODE_LOWER_LEFT ? 2 : 0;
    if (tex) memcpy(&t, GP(tex), sizeof t);
    if (tex && t.magic == NVN_MAGIC('T', 'E', 'X', 0)) {
        p.fmt = vi_format(t.d.format);
        if (!p.fmt) LOG_LIMIT(1, "nvn: a window texture of format %#x, which vi doesn't show\n", t.d.format);
        p.hdr.space = nvn_window_space(g_nvn.loader.api, t.d.format);
        if (p.hdr.space != SNX_HDR_SPACE_SRGB) memcpy(p.hdr.metadata, NVN_WIN_HDR(w)->hdr, sizeof p.hdr.metadata);
    }
    if (p.fmt) { /* else nothing vi shows: black */
        unsigned th = 0, td = 0;
        nvn_tex_level_tiles(&t.d, 0, &th, &td);
        p.gva = t.gpu;
        p.w = t.d.width;
        p.h = t.d.height;
        p.linear = (t.d.flags & NVN_TEX_LINEAR) != 0;
        p.bhl = th;
        p.pitch = t.d.stride ? t.d.stride : t.d.width * 4;
    }
    /* the game's pace for the renderer's holds, with interval 0 or fps_limit none, as vi's present_pace gives it */
    p.period_ns = atomic_load_explicit(&g_opt_fps, memory_order_relaxed) == SNX_FPS_GAME ? period : 0;
    p.released_ns = index >= 0 && index < 4 ? host_ns(o->released[index]) : 0;
    value = nvn_replay_present(queue->replay, &p, &shown);
    trace_msg("nvn present %u=%u shown %u tex %d from %llx: %s", nvn_replay_syncpt(queue->replay), value, shown, index,
              caller(c), nvn_queue_context());
    o->on_display[1] = o->on_display[0];
    o->on_display[0] = paced ? shown : 0;
    if (index >= 0 && index < 4) {
        u32 id = nvn_replay_syncpt(queue->replay);
        int i;
        /* this present takes the texture shown before off the display, and shows this one */
        for (i = 0; i < 4; i++)
            if (i == index || ((o->shown >> i) & 1)) {
                o->syncpt[i] = id;
                o->value[i] = value;
            }
        o->shown = 1u << index;
        o->drawn_syncpt[index] = id; /* its own present, drawn */
        o->drawn[index] = value;
    }
    if (!o->presents++) LOG("nvn: first present, texture %d of window %llx\n", index, (unsigned long long)w);
    if (!(o->presents % 1800)) {
        LOG("nvn: %llu presents, %llu submissions\n", (unsigned long long)o->presents,
            (unsigned long long)atomic_load_explicit(&g_nvn.queue.submits, memory_order_relaxed));
        nvn_draw_stats_log(1800);
    }
    atomic_store_explicit(&g_nvn.queue.period, period, memory_order_relaxed);
    slot = pace(o, queue_ready(queue), period);
    if (index >= 0 && index < 4) {
        o->available[index] = period ? slot + period : 0;
        o->shown_at[index] = period ? slot : 0;
    }
    atomic_fetch_add_explicit(&g_frames, 1, memory_order_relaxed);
    snx_frame_sample(); /* the one-second windows: an NVN game presents through this path, not present.c's */
    /* the frame on the trace's timeline: a game that presents through the queue (every NVN game) has no other
       frame marked, so the "Frames" set would hold only vi's few */
    SNX_FRAME_MARK();
    SNX_FRAME_MARK_NAMED("guest"); /* the queue's own set, alongside the unnamed one for the whole run */
}

/* ============================================================ window getters: what was set */
u64 nvn_WindowBuilderGetTexture(CPU* c, u64 b, i32 i) {
    (void)c;
    return i >= 0 && i < WB(b)->count && i < 4 ? WB(b)->texture[i] : 0;
}
i32 nvn_WindowBuilderGetNumTextures(CPU* c, u64 b) {
    (void)c;
    return WB(b)->count;
}
i32 nvn_WindowBuilderGetPresentInterval(CPU* c, u64 b) {
    (void)c;
    return WB(b)->interval;
}
i32 nvn_WindowGetPresentInterval(CPU* c, u64 w) {
    (void)c;
    return NVN_OBJ(const NvnWindow, w)->interval;
}
/* into an NVNrectangle: x, y, width, height */
void nvn_WindowGetCrop(CPU* c, u64 w, u64 rect) {
    const NvnWindow* o = NVN_OBJ(const NvnWindow, w);
    int i;
    (void)c;
    for (i = 0; i < 4; i++) gw32(rect + 4 * (u64)i, (u32)o->crop[i]);
}
/* The queue's own memory used since ResetMemoryUsageCounts (the game's driver's command, control and compute memory,
   which it writes its submissions' glue and compute state into): the replay writes none of the queue memory, so it
   used none of each */
u64 nvn_QueueGetTotalCommandMemoryUsed(CPU* c, u64 q) {
    (void)c;
    (void)q;
    return 0;
}
u64 nvn_QueueGetTotalControlMemoryUsed(CPU* c, u64 q) {
    (void)c;
    (void)q;
    return 0;
}
u64 nvn_QueueGetTotalComputeMemoryUsed(CPU* c, u64 q) {
    (void)c;
    (void)q;
    return 0;
}
void nvn_QueueResetMemoryUsageCounts(CPU* c, u64 q) {
    (void)c;
    (void)q;
}
/* no error: the replay's work has no channel of the GPU's that could fault (NVNqueueErrorInfo is only for errors) */
i32 nvn_QueueGetError(CPU* c, u64 q, u64 info) {
    (void)c;
    (void)q;
    (void)info;
    return NVN_QUEUE_GET_ERROR_RESULT_GPU_NO_ERROR;
}
