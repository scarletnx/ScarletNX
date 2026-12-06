/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* nvn's replay: a queue's submitted recordings run on the GPU thread, in submission order, as a GPFIFO
   submission's methods do (neutral_draw_state's 4f: never at record time, since a recording may be submitted many
   times and what it reads changes between). Each queue keeps the state its commands set (gpu/nvn/nvn_draw.c), which
   makes the renderer's draw state of it as maxwell/draw_state.c makes a channel's, for the draws and clears.

   What the CPU sees happens in order too: counter reports and event writes through the renderer's ordered releases,
   fences as increments of the queue's syncpoint. A sync is fenced at submission with the syncpoint value its point
   will reach, and signals when the GPU thread has replayed up to it and the renderer's work before it is done (the
   stream increment gpu.c makes after a GPFIFO job's work). A window present shows the presented texture once the
   work before it is replayed, and its point on the presents' own syncpoint is reached once the display shows it (the
   renderer learns when, renderer.h present_buffer's shown_syncpt) */
#include "nx/gpu/nvn/nvn_replay.h"
#include "nx/gpu/nvn/nvn_queue.h"
#include "nx/gpu/nvn/nvn_state.h"
#include "nx/gpu/nvn/nvn_copy.h"
#include "nx/gpu/nvn/nvn_draw.h"
#include "nx/gpu/nvn/nvn_trace.h"
#include "nx/gpu/gpu.h"
#include "nx/gpu/gpu_queue.h"
#include "nx/gpu/nvn/nvn_object.h"
#include "nx/hle/pool.h"
#include "nx/runtime/options.h"
#include "nx/gpu/renderer.h"
#include "nx/memory/own.h"
#include "nx/hle/services/nvdrv.h"
#include "nx/runtime/clock.h"
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/plat.h"
#include "nx/runtime/platform/tracy.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

/* What the CPU sees of a submission: a fence's syncpoint increment, or bytes the stream writes (counter reports, event
   writes, an event's add of v to what is there) */
enum { FX_FENCE, FX_WRITE, FX_ADD };

enum { JOB_SUBMIT, JOB_FENCE, JOB_PRESENT, JOB_DESTROY, JOB_WAIT, JOB_SETTLE, JOB_WRITE };

u32 nvn_replay_queue(void) {
    u32 i;
    pm_lock(&g_nvn.replay.lock);
    for (i = 0; i < NVN_QUEUES && g_nvn.replay.q[i].syncpt; i++) {}
    if (i == NVN_QUEUES) fatal("nvn: more than %d live queues", NVN_QUEUES);
    if (!g_nvn.replay.shown) g_nvn.replay.shown = syncpt_alloc();
    nvn_draw_init(&g_nvn.replay.q[i].d, 0x80000000u | i); /* renderer.h: the NVN replay's queues from 0x80000000 */
    nvn_trace_start();                                    /* gpu_hook_trace's settings, once (before any replay) */
    g_nvn.replay.q[i].syncpt = syncpt_alloc();
    pm_unlock(&g_nvn.replay.lock);
    return i + 1;
}
u32 nvn_replay_syncpt(u32 queue) { return queue ? g_nvn.replay.q[queue - 1].syncpt : 0; }
u32 nvn_replay_shown_syncpt(void) { return g_nvn.replay.shown; }

/* ---- the records */
typedef void (*RecordFn)(void* ctx, u32 op, u64 payload, u32 size);
/* each record of the recording at p, in order: a JUMP continues in another segment, a CALL runs another recording,
   the recording's last record (or the empty recording's END) returns */
/* own_acquire for a record header at p, once for each 4 KiB page a pass reads (*page, ~0 at its start): what the GPU
   holds of a page lands at the first header the pass reads there, and the headers after it on the same page took
   own.c's locks again for nothing, while other threads took the same locks to stage guest memory (own_stage) */
static void acquire_header(u64 p, u64* page) {
    if (!own_any()) return;
    u64 at = p & ~(u64)4095;
    if (at == *page && ((p + sizeof(NvnRecHdr) - 1) & ~(u64)4095) == at) return;
    own_acquire(p, sizeof(NvnRecHdr));
    *page = ((p + sizeof(NvnRecHdr) - 1) & ~(u64)4095) == at ? at : ~(u64)0;
}
static void walk(u64 p, RecordFn fn, void* ctx, int depth, int sync_only) {
    if (depth > 8) fatal("nvn: recordings call each other more than 8 deep (at %llx)", (unsigned long long)p);
    u32 prev = OP_BEGIN;
    u64 start = p, piece = p; /* piece: where the records walked now start, its handle or the last JUMP's target */
    u64 page = ~(u64)0;
    for (;;) {
        NvnRecHdr h;
        u32 op;
        /* the submitting game thread, without the renderer's lock: what the GPU holds of the record lands first */
        acquire_header(p, &page);
        memcpy(&h, GP(p), sizeof h);
        atomic_thread_fence(memory_order_acquire); /* a JUMP's target is written before its header (nvn_cmd.c) */
        op = NVN_REC_OP(h.op);
        if (op >= OP_COUNT_ || h.size < 8 || (h.size & 7)) {
            char where[512];
            nvn_cmd_describe(piece, where, sizeof where);
            fatal("nvn: a command record at %llx (after a record of op %u) has op %u and size %u, which nvn "
                  "never writes%s",
                  (unsigned long long)p, prev, op, h.size, where);
        }
        prev = op;
        if (op == OP_END) return;
        if (op == OP_JUMP || op == OP_CALL) {
            u64 to = gr64(p + 8);
            /* A game may record over a recording while another of its threads still submits it: the console's GPU
               then runs the commands both left there. Past a jump into a piece still cut from, or to where no record
               can start (a record the new one is writing now), nothing is final */
            if (!to || (to & 7) || (op == OP_JUMP && nvn_cmd_unfinished(to))) {
                LOG_LIMIT(4,
                          "nvn: the submitted recording %llx goes on in records its command buffer is writing now "
                          "(%s to %llx): the game records over a recording it submits, which ends there\n",
                          (unsigned long long)start, op == OP_JUMP ? "a jump" : "a call", (unsigned long long)to);
                return;
            }
            if (op == OP_JUMP) {
                p = piece = to;
                continue;
            }
            walk(to, fn, ctx, depth + 1, sync_only);
        } else if (!sync_only || op == OP_WAIT_SYNC || op == OP_WAIT_EVENT || op == OP_FENCE_SYNC)
            fn(ctx, op, p + 8, h.size - 8);
        if (h.op & NVN_REC_LAST) return;
        p += h.size;
    }
}

void nvn_sync_hold(u64* ready, u32* shown, const NvnSync* s) {
    if (!atomic_load_explicit(&s->fenced, memory_order_acquire)) return;
    if (s->ready > *ready) *ready = s->ready;
    if (!*shown || (s->shown && (i32)(s->shown - *shown) > 0)) *shown = s->shown;
}

/* At submission each fence gets its promised value. Capture waits in record order: another fence can reuse the
   same guest sync object before replay reaches the wait. Only submissions with waits retain command bytes. */
typedef struct {
    u32 syncpt, shown;
    u64 ready;
    NvnReplayWait* waits;
    u32 nwaits, capacity;
    int has_wait;
} Promise;
static void promise(void* ctx, u32 op, u64 payload, u32 size) {
    Promise* pr = (Promise*)ctx;
    NvnSync* s;
    (void)size;
    if (op == OP_WAIT_EVENT) {
        pr->has_wait = 1;
        return;
    }
    if (op == OP_WAIT_SYNC) {
        s = NVN_OBJ(NvnSync, gr64(payload));
        int fenced = atomic_load_explicit(&s->fenced, memory_order_acquire);
        if (!fenced)
            LOG_LIMIT(4, "nvn: a recording waits for sync %llx, which nothing fenced before its submission\n",
                      (unsigned long long)gr64(payload));
        nvn_sync_hold(&pr->ready, &pr->shown, s);
        if (pr->nwaits == pr->capacity) {
            u32 capacity = pr->capacity ? pr->capacity * 2 : 8;
            if (capacity < pr->capacity || capacity > UINT32_MAX / sizeof *pr->waits) fatal("nvn: too many sync waits");
            NvnReplayWait* grown = realloc(pr->waits, capacity * sizeof *grown);
            if (!grown) fatal("nvn: no memory for sync waits");
            pr->waits = grown;
            pr->capacity = capacity;
        }
        pr->waits[pr->nwaits++] = fenced ? (NvnReplayWait){s->syncpt, s->value} : (NvnReplayWait){0};
        pr->has_wait = 1;
        return;
    }
    if (op != OP_FENCE_SYNC) return;
    s = NVN_OBJ(NvnSync, gr64(payload));
    s->syncpt = pr->syncpt;
    s->value = syncpt_promise(pr->syncpt, 1);
    if (snx_tracy_attached()) { /* the fences a recording promises, for the waits' zones (nvn_queue.c trace_msg) */
        char msg[64];
        int n = snprintf(msg, sizeof msg, "nvn recorded fence %u=%u", s->syncpt, s->value);
        if (n > 0 && n < (int)sizeof msg) SNX_MSG(msg, (size_t)n);
    }
    s->ready = pr->ready;
    s->shown = pr->shown;
    atomic_store_explicit(&s->fenced, 1, memory_order_release);
}

/* Fences before a wait must be able to signal. Retain these submissions before publishing a fence, so command
   memory can be reused without invalidating a suspended cursor. Flatten CALL/JUMP records in their execution order;
   resource addresses in payloads still refer to guest memory and are read at execution time. */
typedef struct {
    u8* data;
    size_t size, capacity;
    const NvnReplayWait* waits;
    u32 wait, nwaits;
} Snapshot;
static void snapshot(void* ctx, u32 op, u64 payload, u32 size) {
    Snapshot* s = ctx;
    size_t record_size = (size_t)size + sizeof(NvnRecHdr);
    if (s->size > SIZE_MAX - record_size) fatal("nvn: command snapshot is too large");
    size_t end = s->size + record_size;
    if (end > s->capacity) {
        size_t capacity = s->capacity ? s->capacity : 4096;
        while (capacity < end) {
            if (capacity > SIZE_MAX / 2) {
                capacity = end;
                break;
            }
            capacity *= 2;
        }
        u64 old = (u64)(uintptr_t)s->data - (u64)(uintptr_t)g_mem;
        u8* grown = realloc(s->data, capacity);
        if (!grown) fatal("nvn: no memory for waiting command snapshot");
        s->data = grown;
        s->capacity = capacity;
        u64 base = (u64)(uintptr_t)grown - (u64)(uintptr_t)g_mem;
        if (base != old)
            for (size_t at = 0; at < s->size;) {
                NvnRecHdr h;
                memcpy(&h, grown + at, sizeof h);
                nvn_record_relocate(base + at, old + at, h.op, h.size);
                at += h.size;
            }
    }
    NvnRecHdr h = {op, (u32)record_size};
    memcpy(s->data + s->size, &h, sizeof h);
    if (op == OP_WAIT_SYNC) {
        if (size < sizeof(NvnReplayWait) || s->wait >= s->nwaits) fatal("nvn: invalid sync wait snapshot");
        memcpy(s->data + s->size + sizeof h, &s->waits[s->wait++], sizeof(NvnReplayWait));
    } else if (size)
        memcpy(s->data + s->size + sizeof h, GP(payload), size);
    nvn_record_relocate((u64)(uintptr_t)(s->data + s->size) - (u64)(uintptr_t)g_mem, payload - sizeof h, op, h.size);
    s->size = end;
}

/* a record's promise, then its copy: one walk for both, the waits captured before the copy takes them */
typedef struct {
    Promise* p;
    Snapshot* s;
} PromiseSnapshot;
static void promise_snapshot(void* ctx, u32 op, u64 payload, u32 size) {
    PromiseSnapshot* b = ctx;
    if (op == OP_WAIT_SYNC || op == OP_WAIT_EVENT || op == OP_FENCE_SYNC) promise(b->p, op, payload, size);
    b->s->waits = b->p->waits;
    b->s->nwaits = b->p->nwaits;
    snapshot(b->s, op, payload, size);
}

/* a syncpoint increment once the renderer's work before it is done (gpu.c's stream_incr) */
static void stream_incr(u32 id) {
    if (g_renderer->stream_incr)
        gpu_stream_incr(id);
    else
        syncpt_incr(id);
}

/* on the GPU thread: a record's work */
typedef struct {
    NvnReplayQueue* q;
} Replay;

/* A sync signals, an event is written, once the work before it is done, and the game may then take back the memory
   of the recordings it covers. The walk still reads records after them (at least the END), which on the console the
   GPU had fetched by then: what the CPU sees of a submission happens once all of it is read, in order, after its
   work, which is later than the console but never earlier */
static void effect(u32 kind, u64 gva, const void* data, u32 len) {
    NvnReplayState* st = &g_nvn.replay;
    if (st->nfx == NVN_EFFECTS)
        fatal("nvn: a submission signals more than %u fences and events, which nvn holds", NVN_EFFECTS);
    NvnEffect* e = &st->fx[st->nfx++];
    e->kind = kind;
    e->gva = gva;
    e->len = len;
    if (len) memcpy(e->data, data, len);
}
static void effects(NvnReplayQueue* q) {
    NvnReplayState* st = &g_nvn.replay;
    u32 i;
    for (i = 0; i < st->nfx; i++) {
        NvnEffect* e = &st->fx[i];
        if (e->kind == FX_FENCE) {
            stream_incr(q->syncpt);
            continue;
        }
        if (e->kind == FX_ADD) { /* what is there as the stream sees it, past the releases queued before (gmem_read): an
                                    event's 32-bit value, which the game's CPU waits on */
            u32 v;
            memcpy(&v, e->data, 4);
            v += gmem_r32(e->gva);
            memcpy(e->data, &v, 4);
        }
        gpu_release_write(e->gva, e->data, e->len);
    }
    st->nfx = 0;
}
static void replay(void* ctx, u32 op, u64 payload, u32 size) {
    NvnReplayQueue* q = ((Replay*)ctx)->q;
    if (g_nvn_trace_live) nvn_trace_record(&q->d, op, payload); /* gpu_hook_trace (nvn_trace.h): off, one test */
    switch (op) {
        case OP_FENCE_SYNC: effect(FX_FENCE, 0, NULL, 0); break;
        case OP_REPORT_COUNTER: {
            /* {counter, timestamp}, written in order with the stream, as the 3D engine's reports are (a render enable
               later in the same submission reads it, maxwell/engines.c): samples passed as the renderer counts the
               queue's draws, else a made-up count where it can't count; the timestamp types put 0 in the counter, as
               the game's driver writes them (a report of payload 0). One game makes each conditional clear of a target
               run once a frame that way: it sets the counter to 1, clears when it differs from the word 16 bytes on,
               and then reports a timestamp over it. A timestamp type's time is the host GPU's (vk/stamp.c): a game
               times its frame with two of them and sizes its rendering by the span */
            const NvnPReportCounter* r = NVN_OBJ(const NvnPReportCounter, payload);
            u8 v[16];
            if (r->type == NVN_COUNTER_TYPE_SAMPLES_PASSED && nvn_draw_samples(&q->d, r->address)) break;
            snx_st_le64(v, r->type == NVN_COUNTER_TYPE_SAMPLES_PASSED ? 1000 : 0);
            if (r->type == NVN_COUNTER_TYPE_TIMESTAMP || r->type == NVN_COUNTER_TYPE_TIMESTAMP_TOP) {
                snx_st_le64(v + 8, guest_gpu_ticks()); /* one thread's: a queued report's are read as its record runs */
                gpu_release_stamp(r->address, v, r->type == NVN_COUNTER_TYPE_TIMESTAMP_TOP);
            } else
                gpu_release_write_stamped(r->address, v);
            break;
        }
        case OP_SIGNAL_EVENT: {
            const NvnPSignalEvent* e = NVN_OBJ(const NvnPSignalEvent, payload);
            effect(e->mode == NVN_EVENT_SIGNAL_MODE_ADD ? FX_ADD : FX_WRITE, e->value, &e->v, sizeof e->v);
            break;
        }
        default:
            if (!nvn_draw_record(&q->d, op, payload, size) && !nvn_copy_record(op, payload, size, q->stride) &&
                op < 128 && !(g_nvn.replay.unknown[op / 64] >> op % 64 & 1)) {
                g_nvn.replay.unknown[op / 64] |= 1ull << op % 64; /* each once */
                LOG("nvn: records of op %u aren't replayed yet\n", op);
            }
            break;
    }
}

/* whether the sync wait w is over: its syncpoint reached its value (no syncpoint: nothing to wait for) */
static int sync_over(const NvnReplayWait* w) { return !w->syncpt || (i32)(syncpt_read(w->syncpt) - w->value) >= 0; }
/* whether the wait record of op at pc (size bytes, header included) of j's submission is over. *sync gets a sync
   wait's syncpoint and value, zeros for an event wait */
static int wait_over(const NvnJob* j, u32 op, u64 pc, u32 size, NvnReplayWait* sync) {
    *sync = (NvnReplayWait){0};
    if (op == OP_WAIT_SYNC) {
        if (!j->snapshot || size < sizeof(NvnRecHdr) + sizeof *sync) fatal("nvn: invalid captured sync wait");
        if (own_any()) own_acquire(pc + 8, sizeof *sync);
        memcpy(sync, GP(pc + 8), sizeof *sync);
        return sync_over(sync);
    }
    if (size < sizeof(NvnRecHdr) + sizeof(NvnPWaitEvent)) fatal("nvn: truncated event wait");
    NvnPWaitEvent event;
    if (own_any()) own_acquire(pc + 8, sizeof event);
    memcpy(&event, GP(pc + 8), sizeof event);
    /* A preceding signal in this recording must be submitted before its wait can see it. Other NVN
       queues can then signal the event while this job stays at its cursor. */
    u32 current = gmem_r32(event.address);
    return event.mode == NVN_EVENT_WAIT_MODE_EQUAL
               ? current == event.value
               : event.mode == NVN_EVENT_WAIT_MODE_GEQUAL_WRAP && (i32)(current - event.value) >= 0;
}

/* Replay resumes at an unmet event or captured sync wait. Waiting submissions retain flattened command records;
   direct submissions keep CALL cursors so nested recordings do not repeat earlier draws. */
/* build_ns, when given, collects the time building draws and copies (op != a wait); the walk is the rest of the
   time in this function, and run() times the land. Only a trace sets build_ns, so no clock is read without one */
static int replay_records(NvnJob* j, NvnReplayQueue* q, u32* cmds, u32* wait_kind, u64* build_ns) {
    Replay replay_context = {.q = q};
    u64 page = ~(u64)0; /* acquire_header's page for this pass */
    while (j->handle < j->n) {
        if (!j->depth) {
            j->cursor[0].pc = j->cursor[0].piece = j->handles[j->handle];
            j->cursor[0].previous = OP_BEGIN;
            j->depth = 1;
        }
        while (j->depth) {
            u32 level = j->depth - 1;
            u64 pc = j->cursor[level].pc;
            if (!pc) {
                j->depth--;
                continue;
            }
            NvnRecHdr h;
            acquire_header(pc, &page);
            memcpy(&h, GP(pc), sizeof h);
            atomic_thread_fence(memory_order_acquire);
            u32 op = NVN_REC_OP(h.op);
            (*cmds)++; /* one command record walked, for the replay zone's count */
            if (op >= OP_COUNT_ || h.size < 8 || (h.size & 7))
                fatal("nvn: invalid resumed record at %llx: op %u size %u after %u", (unsigned long long)pc, op, h.size,
                      j->cursor[level].previous);
            if (op == OP_WAIT_EVENT || op == OP_WAIT_SYNC) {
                if (g_nvn_trace_live) nvn_trace_flush(&q->d);
                effects(q);
                NvnReplayWait sync;
                int over = wait_over(j, op, pc, h.size, &sync);
                /* A wait for this queue's own fence, whose increment is already in the stream: the GPU runs the
                   stream in its order, so a barrier of all the work before it is the wait, and the replay goes on.
                   Stopped here, the replay waited for the GPU to finish the work and the release to come back, once
                   a frame and about 2.7 ms each in one game */
                if (!over && !j->waiting && op == OP_WAIT_SYNC && sync.syncpt && sync.syncpt == q->syncpt &&
                    g_renderer->release_value && g_renderer->method_barrier &&
                    (i32)(gpu_release_value(sync.syncpt) - sync.value) >= 0) {
                    gpu_method_barrier(4);
                    over = 1;
                }
                if (!over && !j->waiting && g_renderer->stream_end) gpu_stream_end();
                if (!over) {
                    j->waiting = 1;
                    *wait_kind = op == OP_WAIT_EVENT ? 1u : 2u; /* 1 an event, 2 a sync */
                    gpu_poll_why(op == OP_WAIT_EVENT ? GPU_POLL_EVENT : GPU_POLL_SYNC);
                    return 0;
                }
                atomic_thread_fence(memory_order_acquire);
                j->waiting = 0;
                /* What released the wait came after the CPU's writes it covers: a stream's signal after its submission
                   (or its own wait), or a CPU signal, which starts an epoch before it (gpu_cpu_signal). The epochs so
                   far hold them, and the checks after the wait take them in. A new epoch at each wait had the write
                   tracking scan the game's memory again 31 times a frame in one game, the GPU thread a fifth of its
                   time */
                gpu_mem_seen();
            }
            j->cursor[level].previous = op;
            j->cursor[level].pc = h.op & NVN_REC_LAST ? 0 : pc + h.size;
            if (op == OP_END) {
                j->depth--;
                continue;
            }
            if (op == OP_JUMP || op == OP_CALL) {
                u64 to = gr64(pc + 8);
                if (!to || (to & 7) || (op == OP_JUMP && nvn_cmd_unfinished(to))) {
                    LOG_LIMIT(4, "nvn: a recording reaches unfinished command memory at %llx\n",
                              (unsigned long long)to);
                    j->depth--;
                    continue;
                }
                if (op == OP_CALL) {
                    if (j->depth == 9) fatal("nvn: recordings call each other more than 9 deep");
                    level = j->depth++;
                }
                j->cursor[level].pc = j->cursor[level].piece = to;
                j->cursor[level].previous = OP_BEGIN;
            } else if (op != OP_WAIT_EVENT && op != OP_WAIT_SYNC) {
                u64 t = build_ns ? plat_ns() : 0;
                replay(&replay_context, op, pc + 8, h.size - 8);
                if (build_ns) *build_ns += plat_ns() - t; /* building a draw or copy, apart from the walk */
            }
        }
        j->handle++;
    }
    return 1;
}
/* JOB_SETTLE's look. The GPU thread starts its pass again after any work that ran (gpu.c's run_pass), so it comes
   here only once all the work queued before stayed where it was: none left, or what is left behind a queue's wait.
   1 when none of those waits ends without the game. 0 while one can: a wait that is over by now (an event that work
   later in the pass signalled, a syncpoint the renderer incremented since the pass looked: the pass runs again at
   once), or a sync wait that the increments the renderer still holds will end (it looks again as they happen:
   syncpt_add kicks the GPU thread). Only the first work of a queue's lane is ever found waiting: one a queue at most */
static int settled(void) {
    NvnReplayState* st = &g_nvn.replay;
    const NvnJob* waits[NVN_QUEUES];
    u32 n = 0, i;
    pm_lock(&st->lock); /* the pool's slots are taken under it */
    for (i = 0; i < NVN_JOBS; i++) {
        if (!st->jobs[i].queue || !st->jobs[i].waiting) continue;
        if (n == NVN_QUEUES) fatal("nvn: more than %d queues' work is stopped at a wait at once", NVN_QUEUES);
        waits[n++] = &st->jobs[i];
    }
    pm_unlock(&st->lock);
    for (i = 0; i < n; i++) {
        const NvnJob* w = waits[i];
        NvnReplayWait sync = w->wait;
        int over;
        if (w->kind == JOB_WAIT)
            over = sync_over(&sync);
        else {
            u64 pc = w->cursor[w->depth - 1].pc;
            NvnRecHdr h;
            if (own_any()) own_acquire(pc, sizeof h);
            memcpy(&h, GP(pc), sizeof h);
            over = wait_over(w, NVN_REC_OP(h.op), pc, h.size, &sync);
        }
        if (over) {
            gpu_kick();
            return 0;
        }
        if (sync.syncpt && g_renderer->release_value && (i32)(gpu_release_value(sync.syncpt) - sync.value) >= 0)
            return 0;
    }
    return 1;
}
/* With gpu_split, a window present is a record: the renderer thread presents after the work queued before it, then
   increments the syncpoint that frees the window's texture. The front end goes on to the next frame at once. A direct
   present drained the queue first, and the renderer thread then sat idle until the front end queued the next frame */
typedef struct {
    NvnReplayPresent p;
    u64 cpu;
    u32 shown, syncpt;
} PresentCall;
static void present_run(const void* arg, u64 bytes) {
    PresentCall c;
    (void)bytes;
    memcpy(&c, arg, sizeof c);
    const NvnReplayPresent* p = &c.p;
    if (c.cpu) {
        if (g_renderer->present_hdr) g_renderer->present_hdr(&p->hdr);
        g_renderer->present_buffer(c.cpu, p->w, p->h, p->pitch, p->linear ? 0 : 3, p->bhl, p->fmt, p->crop, p->transform,
                                   p->released_ns, p->period_ns, c.shown);
    } else
        g_renderer->present_buffer(0, 0, 0, 0, 0, 0, 0, p->crop, 0, p->released_ns, p->period_ns, c.shown);
    if (g_renderer->stream_incr)
        g_renderer->stream_incr(c.syncpt);
    else
        syncpt_incr(c.syncpt);
}
/* a write's bytes into guest memory, as the game wrote them, recorded for the renderer's kept descriptors as
   nvn_object.c's write did. On the GPU thread: memory the GPU owns there lands first (own_acquire), as a fault on it
   would wait for the renderer's lock */
static void write_land(u64 gva, const u8* data, u32 len) {
    if (own_any()) own_acquire(gva, len);
    gpu_mem_will_write_cpu(gva, len); /* held inline constant buffer writes there are older */
    memcpy(GP(gva), data, len);
    gpu_mem_written_cpu(gva, len);
}
/* each lane's work stopped at a wait (under g_nvn.replay.lock): its seq by queue (1 up), 0 where none waits. Only a
   lane's first work waits. One pass over the work */
static void lanes_stopped(u64 stop[NVN_QUEUES + 2]) {
    for (u32 i = 0; i < NVN_QUEUES + 2; i++) stop[i] = 0;
    for (u32 i = 0; i < NVN_JOBS; i++) {
        const NvnJob* c = &g_nvn.replay.jobs[i];
        if (c->queue && c->queue < NVN_QUEUES + 2 && c->waiting) stop[c->queue] = c->seq;
    }
}
/* whether group g's writes may land (under the lock): each lane reached its JOB_WRITE, or stopped at a wait before it,
   after which the console's GPU reads what the CPU wrote meanwhile (a game registers a sampler between a recording's
   event wait and that event's signal) */
static int group_ready(u64 g) {
    u64 stop[NVN_QUEUES + 2];
    lanes_stopped(stop);
    for (u32 i = 0; i < NVN_JOBS; i++) {
        const NvnJob* c = &g_nvn.replay.jobs[i];
        if (c->queue && c->kind == JOB_WRITE && c->handles[0] == g && !c->applied &&
            !(c->queue < NVN_QUEUES + 2 && stop[c->queue] && stop[c->queue] < c->seq))
            return 0;
    }
    return 1;
}
/* the groups that may land, oldest first (GPU thread) */
static void writes_land(void) {
    NvnReplayState* st = &g_nvn.replay;
    for (;;) {
        u8 data[64][32];
        u64 at[64], gpu[64];
        u32 len[64], n = 0;
        pm_lock(&st->lock);
        if (!st->wq_count || !group_ready(st->wq[st->wq_head].group)) {
            pm_unlock(&st->lock);
            return;
        }
        const u64 g = st->wq[st->wq_head].group;
        if (st->group_open == g) st->group_open = 0; /* it takes no more writes */
        while (st->wq_count && st->wq[st->wq_head].group == g && n < 64) {
            at[n] = st->wq[st->wq_head].gva;
            gpu[n] = st->wq[st->wq_head].gpu;
            len[n] = st->wq[st->wq_head].len;
            memcpy(data[n], st->wq[st->wq_head].data, len[n]);
            n++;
            st->wq_head = (st->wq_head + 1) % NVN_WRITES;
            st->wq_count--;
        }
        const int whole = !st->wq_count || st->wq[st->wq_head].group != g;
        pm_unlock(&st->lock);
        /* a copy that this thread queued before the writes (nvn_copy.c's launch) and that reads or writes the same
           bytes runs first, as the console's GPU ran it before the CPU's write landed */
        for (u32 k = 0; k < n; k++) {
            if (gpu[k]) gq_read_wait(gpu[k], len[k]);
            write_land(at[k], data[k], len[k]);
        }
        atomic_fetch_sub_explicit(&st->writes, n, memory_order_release);
        if (whole) {
            pm_lock(&st->lock);
            st->group_landed = g;
            pm_unlock(&st->lock);
        }
    }
}
static int run(void* arg) {
    NvnJob* j = (NvnJob*)arg;
    NvnReplayQueue* q = j->kind == JOB_SETTLE ? NULL : &g_nvn.replay.q[j->queue - 1]; /* JOB_SETTLE is no queue's */
    switch (j->kind) {
        case JOB_SUBMIT: {
            SNX_ZONE(z_replay, "nvn replay");
            u32 cmds = 0, wait_kind = 0;
            int trace = snx_tracy_attached();
            u64 build_ns = 0, walk_ns = 0, land_ns = 0, t = 0;
            if (g_renderer->stream_run) gpu_stream_run(1);
            if (trace) t = plat_ns();
            int done = replay_records(j, q, &cmds, &wait_kind, trace ? &build_ns : NULL);
            if (done && g_nvn_trace_live) nvn_trace_flush(&q->d);
            if (trace) walk_ns = plat_ns() - t - build_ns;
            if (trace) t = plat_ns();
            effects(q);
            if (trace) land_ns = plat_ns() - t;
            if (g_renderer->stream_run) gpu_stream_run(0);
            /* The replay continues the game's submit on this thread. Name it with its queue, syncpoint and record
               count, as the wait and present messages name theirs. No zone is added around a wait. */
            nvn_queue_context_set("submit q%u sp%u %u records", j->queue, q->syncpt, cmds);
            /* the zone's span is the whole replay. Its value and text say how much work it was (records and handles)
               and which of the walk, the build or the land took most of the span, so a long zone says why it was long */
            [[maybe_unused]] const char* dom = walk_ns >= build_ns && walk_ns >= land_ns ? "walk"
                              : build_ns >= land_ns                     ? "build"
                                                                        : "land";
            SNX_ZONE_VALUE(z_replay, cmds);
            SNX_ZONE_TEXT(z_replay, "q%u %uh %ur %s %lluus w%llu b%llu l%llu %s; %s", j->queue, j->n, cmds, dom,
                          (unsigned long long)((walk_ns + build_ns + land_ns) / 1000),
                          (unsigned long long)(walk_ns / 1000), (unsigned long long)(build_ns / 1000),
                          (unsigned long long)(land_ns / 1000),
                          done ? "done" : (wait_kind == 1 ? "event" : "sync"), nvn_queue_context());
            SNX_PLOT("gpu nvn replay records", (double)cmds);
            if (trace) {
                SNX_PLOT("gpu nvn replay walk us", (double)(walk_ns / 1000));
                SNX_PLOT("gpu nvn replay build us", (double)(build_ns / 1000));
                SNX_PLOT("gpu nvn replay land us", (double)(land_ns / 1000));
            }
            if (!done) {
                if (j->waiting) writes_land(); /* its lane's writes behind the wait may land now */
                return 0;
            }
            break;
        }
        case JOB_WAIT:
            if (!sync_over(&j->wait)) {
                if (!j->waiting && g_renderer->stream_end) gpu_stream_end();
                j->waiting = 1;
                writes_land();
                gpu_poll_why(GPU_POLL_SYNC);
                return 0;
            }
            break;
        case JOB_FENCE: stream_incr(q->syncpt); break;
        case JOB_WRITE: { /* the lane's later work waits until its group lands */
            const u64 g = j->handles[0];
            pm_lock(&g_nvn.replay.lock);
            j->applied = 1;
            int landed = g_nvn.replay.group_landed >= g;
            pm_unlock(&g_nvn.replay.lock);
            if (!landed) {
                writes_land();
                pm_lock(&g_nvn.replay.lock);
                landed = g_nvn.replay.group_landed >= g;
                pm_unlock(&g_nvn.replay.lock);
            }
            if (!landed) {
                gpu_poll_why(GPU_POLL_SETTLE);
                return 0;
            }
            break;
        }
        case JOB_SETTLE:
            if (!settled()) {
                gpu_poll_why(GPU_POLL_SETTLE);
                return 0;
            }
            stream_incr(g_nvn.replay.settled);
            break;
        case JOB_DESTROY:
            nvn_draw_free(&q->d);
            stream_incr(q->syncpt);
            break;
        case JOB_PRESENT: {
            if (j->present_order != g_nvn.replay.present_walked + 1) {
                gpu_poll_why(GPU_POLL_PRESENT);
                return 0;
            }
            const NvnReplayPresent* p = &j->present;
            u64 cpu = p->gva ? gmmu_translate(p->gva) : 0;
            if (g_renderer_up && gq_queues()) {
                PresentCall c = {*p, cpu, g_nvn.replay.shown, q->syncpt};
                gq_call(present_run, &c, sizeof c);
                g_nvn.replay.present_walked = j->present_order;
                break;
            }
            if (g_renderer_up && cpu) {
                if (g_renderer->present_hdr) gpu_renderer_now()->present_hdr(&p->hdr);
                gpu_renderer_now()->present_buffer(cpu, p->w, p->h, p->pitch, p->linear ? 0 : 3, p->bhl, p->fmt, p->crop,
                                           p->transform, p->released_ns, p->period_ns, g_nvn.replay.shown);
            } else if (g_renderer_up) /* nothing to show: black, which still ends the renderer's frame */
                gpu_renderer_now()->present_buffer(0, 0, 0, 0, 0, 0, 0, p->crop, 0, p->released_ns, p->period_ns,
                                           g_nvn.replay.shown);
            else /* no display to reach */
                syncpt_incr(g_nvn.replay.shown);
            /* shown: the window's texture comes free (nvn_WindowAcquireTexture). The present's drain left the queue
               empty, so the renderer's increment runs here, in the same order, without one more hand-off to its
               thread before the game has its texture again */
            if (g_renderer->stream_incr)
                gpu_renderer_now()->stream_incr(q->syncpt);
            else
                syncpt_incr(q->syncpt);
            g_nvn.replay.present_walked = j->present_order;
            nvn_trace_present();
            break;
        }
    }
    /* the stream stops here, as gpu.c's job_end: the renderer holds a stream's releases (its increments and writes)
       until then (release.c), and the game may now look at them */
    if (g_renderer->stream_end) gpu_stream_end();
    free(j->snapshot);
    j->snapshot = NULL;
    pm_lock(&g_nvn.replay.lock);
    j->serial = 0;
    POOL_PUT(j);
    /* A later queue can finish while an older one waits. Reclaim command spill memory only through the first
       unfinished submission, never by the number of jobs that happened to complete out of order. */
    u64 frontier = atomic_load_explicit(&g_nvn.replay.submitted, memory_order_relaxed);
    for (u32 i = 0; i < NVN_JOBS; i++) {
        u64 serial = g_nvn.replay.jobs[i].serial;
        if (serial && serial <= frontier) frontier = serial - 1;
    }
    atomic_store_explicit(&g_nvn.replay.walked, frontier, memory_order_release);
    pm_unlock(&g_nvn.replay.lock);
    return 1;
}

/* work for the GPU thread, from the pool (under g_nvn.replay.lock): non-zero before the lock is let go, as its queue
   is 1 up */
static NvnJob* job(u32 queue, u32 kind, u32 n) {
    if (n > NVN_JOB_HANDLES)
        fatal("nvn: a submission of %u command handles, more than the %u nvn holds", n, NVN_JOB_HANDLES);
    NvnJob* j = POOL_TAKE(g_nvn.replay.jobs, g_nvn.replay.next_job, "NVN jobs");
    if (!j)
        fatal("nvn: more than %u submissions, fences and presents queued for the GPU thread at once, which nvn "
              "holds",
              NVN_JOBS);
    j->queue = queue;
    j->kind = kind;
    j->n = n;
    j->seq = ++g_nvn.replay.job_seq;
    return j;
}
void nvn_replay_submit(u32 queue, u32 n, u64 handles, u64* ready, u32* shown) {
    pm_lock(&g_nvn.replay.lock);
    NvnJob* j = job(queue, JOB_SUBMIT, n);
    pm_unlock(&g_nvn.replay.lock);
    Promise p = {0};
    u32 i;
    p.syncpt = nvn_replay_syncpt(queue);
    p.shown = *shown;
    p.ready = *ready;
    for (i = 0; i < n; i++) j->handles[i] = gr64(handles + 8 * (u64)i);
    /* what the CPU wrote before the submission is for its work to see: the renderer's caches check guest memory
       again (gpu.c does the same before a GPFIFO job) */
    if (g_renderer->mem_may_have_changed) gpu_renderer_now()->mem_may_have_changed();
    pm_lock(&g_nvn.replay.lock);
    /* Every header and nested call is still read: the guest can rewrite command memory between submissions.
       Only waits and fences affect promises, so ordinary records need no callback in the first pass, and a
       submission with a wait is walked again for its copy. When the queue's last submission waited, one walk takes
       both, and the copy is dropped if this one has no wait: two walks were most of the submitting thread's time in
       one game, about 2.4 ms a frame before the GPU thread could start the submission */
    NvnReplayQueue* rq = &g_nvn.replay.q[queue - 1];
    Snapshot s = {0};
    if (rq->waited) {
        PromiseSnapshot b = {&p, &s};
        for (i = 0; i < n; i++) walk(j->handles[i], promise_snapshot, &b, 0, 0);
        if (!p.has_wait) {
            free(s.data);
            s = (Snapshot){0};
        }
    } else {
        for (i = 0; i < n; i++) walk(j->handles[i], promise, &p, 0, 1);
        if (p.has_wait) {
            s = (Snapshot){.waits = p.waits, .nwaits = p.nwaits};
            for (i = 0; i < n; i++) walk(j->handles[i], snapshot, &s, 0, 0);
        }
    }
    rq->waited = p.has_wait;
    if (p.has_wait) {
        s.waits = p.waits;
        s.nwaits = p.nwaits;
        snapshot(&s, OP_END, 0, 0);
        if (s.wait != p.nwaits) fatal("nvn: command memory changed its sync waits during submission");
        j->snapshot = s.data;
        j->handles[0] = (u64)(uintptr_t)s.data - (u64)(uintptr_t)g_mem;
        j->n = 1;
    }
    free(p.waits);
    j->serial = (atomic_fetch_add_explicit(&g_nvn.replay.submitted, 1, memory_order_release) + 1);
    gpu_call_poll(run, j, queue - 1);
    pm_unlock(&g_nvn.replay.lock);
    *ready = p.ready;
    *shown = p.shown;
}
u64 nvn_replay_submitted(void) { return atomic_load_explicit(&g_nvn.replay.submitted, memory_order_acquire); }
u32 nvn_replay_writes_pending(void) { return atomic_load_explicit(&g_nvn.replay.writes, memory_order_acquire); }
int nvn_replay_write(u64 gva, u64 gpu, const void* data, u32 len) {
    NvnReplayState* st = &g_nvn.replay;
    if (len > sizeof st->wq[0].data) return 0;
    pm_lock(&st->lock);
    u32 lanes[NVN_QUEUES], live = 0;
    for (u32 i = 0; i < NVN_QUEUES; i++)
        if (st->q[i].syncpt) lanes[live++] = i;
    /* nothing queued: no work reads it before, and every live lane is idle or stopped at a wait, behind which it reads
       what the CPU wrote meanwhile. The write lands at once */
    int now = !st->wq_count;
    if (now) {
        u64 stop[NVN_QUEUES + 2];
        lanes_stopped(stop);
        for (u32 k = 0; k < live && now; k++)
            if (!stop[lanes[k] + 1] && gpu_lane_busy(lanes[k])) now = 0;
    }
    /* unless a queued copy that has not run (nvn_copy.c's launch) reads or writes these bytes: it runs first, so the
       write waits in the queue for writes_land. Asked after the lanes, as a lane puts its copies in the ring before it
       goes idle. With no live lane no JOB_WRITE would land it: the caller waits for those copies (nvn_copy_wait_over)
       and writes it */
    const int over = gpu && nvn_copy_queued_over(gpu, len);
    if (over && !live) {
        pm_unlock(&st->lock);
        return 0;
    }
    if (over) now = 0;
    if (now) {
        pm_unlock(&st->lock);
        write_land(gva, data, len);
        return 1;
    }
    if (st->wq_count == NVN_WRITES) {
        pm_unlock(&st->lock);
        return 0;
    }
    u64 g = st->group_open;
    if (!g || st->group_open_seq != st->job_seq) { /* work was queued since the open group's markers: a new group */
        NvnJob* taken[NVN_QUEUES];
        u32 n = 0;
        while (n < live && (taken[n] = POOL_TRY(st->jobs, st->next_job))) taken[n++]->queue = ~0u; /* held */
        if (n < live) {
            while (n) POOL_PUT(taken[--n]);
            pm_unlock(&st->lock);
            return 0;
        }
        g = ++st->group_next;
        for (u32 k = 0; k < live; k++) {
            NvnJob* m = taken[k];
            m->queue = lanes[k] + 1;
            m->kind = JOB_WRITE;
            m->seq = ++st->job_seq;
            m->handles[0] = g;
            gpu_call_poll(run, m, lanes[k]);
        }
        st->group_open = g;
        st->group_open_seq = st->job_seq;
    }
    u32 at = (st->wq_head + st->wq_count++) % NVN_WRITES;
    st->wq[at].gva = gva;
    st->wq[at].gpu = gpu;
    st->wq[at].group = g;
    st->wq[at].len = len;
    memcpy(st->wq[at].data, data, len);
    atomic_fetch_add_explicit(&st->writes, 1, memory_order_relaxed);
    pm_unlock(&st->lock);
    return 1;
}
u64 nvn_replay_walked(void) { return atomic_load_explicit(&g_nvn.replay.walked, memory_order_acquire); }
void nvn_replay_wait(u32 queue, const NvnSync* s) {
    if (!atomic_load_explicit(&s->fenced, memory_order_acquire) || !s->syncpt) return;
    pm_lock(&g_nvn.replay.lock);
    NvnJob* j = job(queue, JOB_WAIT, 0);
    j->wait = (NvnReplayWait){s->syncpt, s->value};
    gpu_call_poll(run, j, queue - 1);
    pm_unlock(&g_nvn.replay.lock);
}
void nvn_replay_fence(u32 queue, u64 sync, u64 ready, u32 shown) {
    NvnSync* s = NVN_OBJ(NvnSync, sync);
    pm_lock(&g_nvn.replay.lock);
    s->syncpt = nvn_replay_syncpt(queue);
    s->value = syncpt_promise(s->syncpt, 1);
    s->ready = ready;
    s->shown = shown;
    atomic_store_explicit(&s->fenced, 1, memory_order_release);
    gpu_call_poll(run, job(queue, JOB_FENCE, 0), queue - 1);
    pm_unlock(&g_nvn.replay.lock);
}
void nvn_replay_queue_free(u32 queue) {
    u32 id = nvn_replay_syncpt(queue), value;
    pm_lock(&g_nvn.replay.lock);
    value = syncpt_promise(id, 1);
    gpu_call_poll(run, job(queue, JOB_DESTROY, 0), queue - 1);
    pm_unlock(&g_nvn.replay.lock);
    syncpt_wait(id, value, -1);
    pm_lock(&g_nvn.replay.lock);
    syncpt_free(id);
    g_nvn.replay.q[queue - 1] = (NvnReplayQueue){0};
    pm_unlock(&g_nvn.replay.lock);
}
void nvn_replay_finish(u32 queue) {
    SNX_ZONE(z, "nvn queue finish");
    u32 id = nvn_replay_syncpt(queue), value;
    pm_lock(&g_nvn.replay.lock);
    value = syncpt_promise(id, 1);
    SNX_ZONE_TEXT(z, "queue %u sync %u=%u", queue, id, value);
    gpu_call_poll(run, job(queue, JOB_FENCE, 0), queue - 1);
    pm_unlock(&g_nvn.replay.lock);
    syncpt_wait(id, value, -1);
}
/* A single piece of work behind every queue's, in a lane of its own (NVN_QUEUES, past the queues' lanes; its queue
   NVN_QUEUES + 1), which counts on a syncpoint of its own once settled() lets it. A fence in each queue
   (nvn_replay_finish's way) would never come for a queue stopped at an event that the calling thread signals later:
   one game registers a sampler between a recording's event wait and that event's signal */
void nvn_replay_finish_all(void) {
    NvnReplayState* st = &g_nvn.replay;
    u32 i, id, value;
    pm_lock(&st->lock);
    for (i = 0; i < NVN_QUEUES && !st->q[i].syncpt; i++) {}
    if (i == NVN_QUEUES) { /* no queue: no work */
        pm_unlock(&st->lock);
        return;
    }
    if (!st->settled) st->settled = syncpt_alloc();
    id = st->settled;
    value = syncpt_promise(id, 1);
    gpu_call_poll(run, job(NVN_QUEUES + 1, JOB_SETTLE, 0), NVN_QUEUES);
    pm_unlock(&st->lock);
    syncpt_wait(id, value, -1);
}
u32 nvn_replay_present(u32 queue, const NvnReplayPresent* p, u32* shown) {
    u32 value;
    pm_lock(&g_nvn.replay.lock);
    NvnJob* j = job(queue, JOB_PRESENT, 0);
    j->present = *p;
    j->present_order = ++g_nvn.replay.present_submitted;
    value = syncpt_promise(nvn_replay_syncpt(queue), 1);
    *shown = syncpt_promise(g_nvn.replay.shown, 1); /* the presents reach the display in the order queued here */
    gpu_call_poll(run, j, queue - 1);
    pm_unlock(&g_nvn.replay.lock);
    return value;
}
