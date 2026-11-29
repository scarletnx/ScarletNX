/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Save states. A save pauses the game (pause.c), lands what the GPU holds of guest memory, and writes the address
   space, g_hle, the services' heap memory, the GPU's state and the runtime's NVN (g_nvn, gpu/nvn/nvn_save.c) into a
   state file (state_file.c). A load, in the same process, reads and checks all of it first, then ends every guest
   thread where it stopped (kernel_retire), puts the state's memory, g_hle, GPU and NVN in place of the running ones,
   makes the host's side of the services again for what the state holds, and starts each guest thread again as it
   stopped (kthread_resume).

   g_hle is written as it is (tests/hle_flat.c keeps it free of the host's objects), less the fields this file
   rewrites: pointers into g_hle become offsets from it, and functions and the service objects' names their names
   (state_fns.h, the NAMES section), so any build with the same layout reads them back wherever it was loaded. Heap
   memory a member owns goes into the HEAP section beside it, and what the host's side keeps of the game (caches, the
   file tree, the decoders) stays the running process's. */
#include "nx/runtime/state.h"
#include "common/utilities/bits.h"
#include "common/utilities/build_info.h"
#include "common/utilities/endian.h"
#include "nx/gpu/gpu.h"
#include "nx/gpu/nvn/nvn_loader.h"
#include "nx/gpu/nvn/nvn_state.h"
#include "nx/gpu/renderer.h"
#include "nx/gpu/video/host1x.h"
#include "nx/hle/hle.h"
#include "nx/hle/hle_walk.h"
#include "nx/hle/rng.h"
#include "nx/hle/services/audren_dsp.h"
#include "nx/hle/services/services.h"
#include "nx/memory/mem.h"
#include "nx/memory/own.h"
#include "nx/runtime/clock.h"
#include "nx/gpu/gvk/gvk.h"
#include "nx/runtime/main.h"
#include "nx/runtime/pause.h"
#include "nx/runtime/platform/backend.h"
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/overlay.h"
#include "nx/runtime/platform/plat.h"
#include "nx/runtime/platform/tracy.h"
#include "nx/runtime/platform/ui.h"
#include "nx/runtime/platform/unattended.h"
#include "nx/runtime/platform/wait_screen.h"
#include "nx/runtime/options.h"
#include "nx/runtime/state_fns.h"
#include "common/utilities/state_io.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdatomic.h>

typedef char state_pointers_are_8_bytes[sizeof(void*) == 8 ? 1 : -1]; /* pointer fields hold the numbers below */
static_assert(SNX_UI_IMAGE_W == SNX_STATE_THUMB_W && SNX_UI_IMAGE_H == SNX_STATE_THUMB_H,
              "a state's thumbnail is the menu's picture, on every console");

/* ============================================================ streams */
/* a stream in memory: a section read whole before a load changes anything, or one written before it goes out */
typedef struct {
    u8* p;
    u64 n, at, cap;
} Buf;
static int buf_put(void* ctx, const void* p, u64 n) {
    Buf* b = (Buf*)ctx;
    if (b->n + n > b->cap) {
        u64 cap = b->cap ? b->cap * 2 : 1 << 16;
        u8* q;
        while (cap < b->n + n) cap *= 2;
        if (!(q = (u8*)realloc(b->p, (size_t)cap))) return -1;
        b->p = q;
        b->cap = cap;
    }
    if (n) memcpy(b->p + b->n, p, (size_t)n);
    b->n += n;
    return 0;
}
static int buf_get(void* ctx, void* p, u64 n) {
    Buf* b = (Buf*)ctx;
    if (n > b->n - b->at) return -1;
    if (n) memcpy(p, b->p + b->at, (size_t)n);
    b->at += n;
    return 0;
}
static StateIo buf_io(Buf* b) {
    StateIo io = {b, buf_put, buf_get};
    return io;
}
/* a section of the reader read whole into b: 0, or -1 when the state has none or it is damaged */
static int section_read(StateReader* r, const char* tag, u64* schema, Buf* b) {
    u64 n;
    SNX_ZONE_T(z_read, "state section read", "%s", tag);
    if (sr_begin(r, tag, schema)) return -1;
    n = sr_left(r);
    b->p = (u8*)malloc(n ? (size_t)n : 1);
    b->n = b->cap = n;
    b->at = 0;
    return b->p && !sr_get(r, b->p, n) ? 0 : -1;
}
static int section_write(StateWriter* w, const char* tag, u64 schema, const Buf* b) {
    /* no zone here: sw_put can wait for a compression worker, and a wait does not belong in a zone */
    return sw_begin(w, tag, schema) || sw_put(w, b->p, b->n) || sw_end(w) ? -1 : 0;
}

/* ============================================================ the schema */
/* instances of the types written raw outside g_hle, for their walk */
static const GpuChannel z_chan;
static const ARState z_ar;
static const ARVoice z_voice;
static const ARChannel z_archan;
static const ARMix z_mix;
static const AREffect z_effect;
static const ARSink z_sink;
static const ARSplitter z_split;
static const ARDest z_dest;
static const GMap z_gmap;
static const GRun z_grun;
static const VaRange z_va;
static const MemBlock z_blk;
/* A hash of the names and types of every field g_hle holds, and of the other types the state holds as raw bytes, from
   Clang's walk of each struct (hle_walk.h, snx_state_schema_out) */
static u64 state_schema(void) {
    static u64 hash;
    u64 h = 0xCBF29CE484222325ull ^ sizeof(Hle);
    if (hash) return hash; /* the types don't change while the runtime runs */
#define SCHEMA_WALK(name, obj)                                                                                         \
    snx_state_schema_name(&h, #name);                                                                                  \
    __builtin_dump_struct(&(obj), snx_state_schema_out, &h);
    HLE_WALKS(SCHEMA_WALK, g_hle)
    SCHEMA_WALK(GpuChannel, z_chan)
    SCHEMA_WALK(ARState, z_ar)
    SCHEMA_WALK(ARVoice, z_voice)
    SCHEMA_WALK(ARChannel, z_archan)
    SCHEMA_WALK(ARMix, z_mix)
    SCHEMA_WALK(AREffect, z_effect)
    SCHEMA_WALK(ARSink, z_sink)
    SCHEMA_WALK(ARSplitter, z_split)
    SCHEMA_WALK(ARDest, z_dest)
    SCHEMA_WALK(GMap, z_gmap)
    SCHEMA_WALK(GRun, z_grun)
    SCHEMA_WALK(VaRange, z_va)
    SCHEMA_WALK(MemBlock, z_blk)
#undef SCHEMA_WALK
    gpu_state_schema(snx_state_schema_out, &h);
    return hash = h;
}
/* the NVN section's: g_nvn's layout and that of the types it writes raw, which a game whose NVN the runtime runs has */
static u64 nvn_schema(void) {
    u64 h = 0xCBF29CE484222325ull ^ sizeof(Nvn);
    nvn_state_schema(snx_state_schema_out, &h);
    return h;
}

/* ============================================================ the header */
/* the game's update and mods as its recompile stamped them (<exename>.abi beside the game module) */
static void game_stamp(char* out, size_t size) {
    char path[sizeof g_exedir + sizeof g_exename];
    snprintf(path, sizeof path, "%s%s", g_exedir, g_exename);
    snx_state_stamp(path, out, size);
}
static void header_make(SnxStateHeader* h) {
    memset(h, 0, sizeof *h);
    h->format = SNX_STATE_FORMAT;
    h->abi = SNX_ABI;
    h->title_id = g_hle.kernel.title_id;
    h->created = (u64)time(NULL);
    h->guest_ns = guest_ns();
    snprintf(h->runtime, sizeof h->runtime, "%s", snx_build_info());
    game_stamp(h->stamp, sizeof h->stamp);
    snprintf(h->game, sizeof h->game, "%s", g_gamename);
}
static int state_gvk_refused(char* why, size_t whysize) {
    if (!gvk_active()) return 0;
    snprintf(why, whysize, "the game draws with the host's Vulkan (guest_vulkan), whose objects states don't hold");
    return 1;
}
int state_check(const SnxStateHeader* h, char* why, size_t whysize) {
    char stamp[sizeof h->stamp];
    if (hook_states_refused(why, whysize)) return -1;
    if (state_gvk_refused(why, whysize)) return -1;
    game_stamp(stamp, sizeof stamp);
    return snx_state_fits(h, g_hle.kernel.title_id, stamp, why, whysize);
}
void state_path(char* out, size_t size, const char* slot) {
    snprintf(out, size, "%sstates/%s.%s" SNX_STATE_EXT, g_exedir, g_exename, slot);
}

/* ============================================================ guest memory */
/* Pages go in groups of 64 behind a bitmap of those that aren't all zero: only those follow. A fresh mapping and the
   pool's fresh pages read zero, so a load writes only the others (and all of a shared memory's, whose pages are
   reused) */
#define GROUP 64
#define PAGE  0x1000ull /* the guest's page, as mem.c's */
static int page_zero(const u8* p) {
    const u64* q = (const u64*)(const void*)p;
    u32 i;
    for (i = 0; i < PAGE / 8; i++)
        if (q[i]) return 0;
    return 1;
}
static int put_pages(StateWriter* w, const u8* p, u64 size) {
    u64 at;
    for (at = 0; at < size; at += GROUP * PAGE) {
        u32 n = (size - at) / PAGE < GROUP ? (u32)((size - at) / PAGE) : GROUP, k;
        u64 bits = 0;
        for (k = 0; k < n; k++)
            if (!page_zero(p + at + (u64)k * PAGE)) bits |= 1ull << k;
        if (sw_put(w, &bits, sizeof bits)) return -1;
        for (k = 0; k < n; k++)
            if (((bits >> k) & 1) && sw_put(w, p + at + (u64)k * PAGE, PAGE)) return -1;
    }
    return 0;
}
/* a group's pages into out (GROUP * PAGE bytes), those all zero cleared or left as they are, its bitmap in *bits:
   0, or -1 on a read error */
static int get_group(StateReader* r, u8* out, u32 n, int clear, u64* bits) {
    u32 k;
    if (sr_get(r, bits, sizeof *bits)) return -1;
    for (k = 0; k < n; k++)
        if ((*bits >> k) & 1) {
            if (sr_get(r, out + (u64)k * PAGE, PAGE)) return -1;
        } else if (clear)
            memset(out + (u64)k * PAGE, 0, PAGE);
    return 0;
}

/* the shared memory a span of host view pages belongs to: its slot plus 1, 0 for none */
static u32 shmem_of(u64 off) {
    u32 i;
    for (i = 0; i < KSHMEM_MAX; i++) {
        const KShmem* s = &g_hle.svcmem.shmems[i];
        if (s->o.type == KO_SHMEM && s->pool && s->pool - 1 == off) return i + 1;
    }
    return 0;
}
/* MEMORY: the heap's and physical memory's sizes, the blocks, the pool's spans (a host view's with its shared memory),
   then each span's pages and each mapped block's that isn't pool pages or the modules' code */
static int save_memory(StateWriter* w, char* why, size_t whysize) {
    u32 nblk = mem_blocks(NULL, 0), nspan = mem_spans(NULL, 0), i;
    MemBlock* blk = (MemBlock*)malloc(sizeof *blk * (nblk + 1));
    MemSpan* span = (MemSpan*)malloc(sizeof *span * (nspan + 1));
    u8* buf = (u8*)malloc(GROUP * PAGE);
    u64 hdr[2] = {atomic_load_explicit(&g_heap_size, memory_order_acquire),
                  atomic_load_explicit(&g_phys_mapped, memory_order_acquire)};
    int r = -1;
    if (!blk || !span || !buf) goto out;
    nblk = mem_blocks(blk, nblk);
    nspan = mem_spans(span, nspan);
    if (sw_begin(w, "MEMORY", 1) || sw_put(w, hdr, sizeof hdr) || sw_put(w, &nblk, 4) || sw_put(w, &nspan, 4) ||
        sw_put(w, blk, sizeof *blk * nblk))
        goto out;
    for (i = 0; i < nspan; i++) {
        u32 rec[2] = {(u32)span[i].host, span[i].host ? shmem_of(span[i].off) : 0};
        if (span[i].host && !rec[1]) {
            snprintf(why, whysize, "a service's shared memory has no object");
            goto out;
        }
        if (sw_put(w, &span[i].off, 8) || sw_put(w, &span[i].size, 8) || sw_put(w, rec, sizeof rec)) goto out;
    }
    for (i = 0; i < nspan; i++) {
        u64 at;
        for (at = 0; at < span[i].size; at += GROUP * PAGE) {
            u64 n = span[i].size - at < GROUP * PAGE ? span[i].size - at : GROUP * PAGE;
            if (mem_pool_read(span[i].off + at, buf, n) || put_pages(w, buf, n)) goto out;
        }
    }
    for (i = 0; i < nblk; i++)
        if (blk[i].state != MS_FREE && blk[i].state != MS_CODE && !blk[i].pool &&
            put_pages(w, GP(blk[i].addr), blk[i].size))
            goto out;
    r = sw_end(w);
out:
    if (r && !why[0]) snprintf(why, whysize, "guest memory couldn't be written");
    free(blk);
    free(span);
    free(buf);
    return r;
}

/* A load's first pass over MEMORY, while the game still runs: the spans and the block table checked as load_memory and
   mem_restore_blocks will take them, and every page group read, so that zstd checks each frame's checksum before
   anything changes. 0, or -1 with why */
static int check_memory(StateReader* r, char* why, size_t whysize) {
    u64 hdr[2], *span_off = NULL, *span_size = NULL;
    u32 nblk = 0, nspan = 0, i, k, rec[2];
    MemBlock* blk = NULL;
    u8* buf = (u8*)malloc(GROUP * PAGE);
    int ok = 0;
    SNX_ZONE_CS(z_check_mem, "state memory check", 0);
    if (!buf || sr_begin(r, "MEMORY", NULL) || sr_get(r, hdr, sizeof hdr) || sr_get(r, &nblk, 4) ||
        sr_get(r, &nspan, 4) || nblk > (1u << 24) || nspan > (1u << 24))
        goto out;
    SNX_ZONE_VALUE(z_check_mem, nblk);
    SNX_ZONE_TEXT(z_check_mem, "%u blocks, %u spans", nblk, nspan);
    blk = (MemBlock*)malloc(sizeof *blk * (nblk + 1));
    span_off = (u64*)malloc(8 * (nspan + 1));
    span_size = (u64*)malloc(8 * (nspan + 1));
    if (!blk || !span_off || !span_size || sr_get(r, blk, sizeof *blk * nblk)) goto out;
    for (i = 0; i < nspan; i++) {
        if (sr_get(r, &span_off[i], 8) || sr_get(r, &span_size[i], 8) || sr_get(r, rec, sizeof rec)) goto out;
        if (!span_size[i] || ((span_off[i] | span_size[i]) & (PAGE - 1)) || span_size[i] > (1ull << 40) ||
            span_off[i] > (1ull << 40) || rec[0] > 1 || (rec[0] && (!rec[1] || rec[1] > KSHMEM_MAX)))
            goto out;
    }
    if (mem_restore_check(blk, nblk)) goto out;
    for (i = 0; i < nblk; i++) { /* a block of pool pages lies inside one span */
        u64 o;
        if (!blk[i].pool) continue;
        o = blk[i].pool - 1;
        for (k = 0; k < nspan && !(span_off[k] <= o && o < span_off[k] + span_size[k]); k++) {}
        if (k == nspan || blk[i].size > span_off[k] + span_size[k] - o) goto out;
    }
    for (i = 0; i < nspan; i++) {
        u64 at, bits;
        for (at = 0; at < span_size[i]; at += GROUP * PAGE)
            if (get_group(r, buf, (u32)((span_size[i] - at < GROUP * PAGE ? span_size[i] - at : GROUP * PAGE) / PAGE),
                          0, &bits))
                goto out;
    }
    for (i = 0; i < nblk; i++) {
        u64 at, bits;
        if (blk[i].state == MS_FREE || blk[i].state == MS_CODE || blk[i].pool) continue;
        for (at = 0; at < blk[i].size; at += GROUP * PAGE)
            if (get_group(r, buf, (u32)((blk[i].size - at < GROUP * PAGE ? blk[i].size - at : GROUP * PAGE) / PAGE), 0,
                          &bits))
                goto out;
    }
    ok = !sr_left(r);
out:
    if (!ok) snprintf(why, whysize, "its guest memory is damaged");
    free(buf);
    free(blk);
    free(span_off);
    free(span_size);
    return ok ? 0 : -1;
}

/* A load's guest memory. The state's shared memories keep their pages where the running process's are, when a live
   shared memory has the slot and size (the services make theirs at startup, the same in every run); one that has
   none gets new host view pages here, before the memory lock is taken, and is told of them after g_hle is in place.
   Every other span gets new pool pages, and the blocks' pool offsets move with them */
typedef struct {
    u8* host[KSHMEM_MAX]; /* the host view each saved shared memory's pages are at now */
    u64 off[KSHMEM_MAX];
    u8 made[KSHMEM_MAX]; /* made for the load: the running process had none */
    u64 addr[KSHMEM_MAX]; /* copying: the guest address its pages were written at, the host view then */
    u8* cur[KSHMEM_MAX]; /* the running process's view of the slot, and its size, which a copy keeps */
    u64 cur_size[KSHMEM_MAX];
    u8 keep[KSHMEM_MAX]; /* the load kept the running view: a copy's shared memory has no other */
} ShmPlan;
static void shm_plan_undo(ShmPlan* plan, const u64* size) {
    u32 i;
    for (i = 0; i < KSHMEM_MAX; i++)
        if (plan->made[i]) mem_pool_host_free(plan->host[i], plan->off[i], size[i]);
}
static int load_memory(StateReader* r, ShmPlan* plan, char* why, size_t whysize) {
    u64 hdr[2], *span_off = NULL, *new_off = NULL, *span_size = NULL, shm_size[KSHMEM_MAX];
    u32 nblk, nspan, i, *span_rec = NULL;
    MemBlock* blk = NULL;
    u8* buf = (u8*)malloc(GROUP * PAGE);
    int r_ = -1, begun = 0;
    SNX_ZONE_CS(z_load_mem, "state memory load", 0);
    memset(shm_size, 0, sizeof shm_size); /* plan comes zeroed from its caller, which filled cur before this */
    if (!buf || sr_begin(r, "MEMORY", NULL) || sr_get(r, hdr, sizeof hdr) || sr_get(r, &nblk, 4) ||
        sr_get(r, &nspan, 4) || nblk > (1u << 24) || nspan > (1u << 24))
        goto bad;
    SNX_ZONE_VALUE(z_load_mem, nblk);
    SNX_ZONE_TEXT(z_load_mem, "%u blocks, %u spans", nblk, nspan);
    blk = (MemBlock*)malloc(sizeof *blk * (nblk + 1));
    span_off = (u64*)malloc(8 * (nspan + 1));
    span_size = (u64*)malloc(8 * (nspan + 1));
    new_off = (u64*)malloc(8 * (nspan + 1));
    span_rec = (u32*)malloc(8 * (nspan + 1));
    if (!blk || !span_off || !span_size || !new_off || !span_rec || sr_get(r, blk, sizeof *blk * nblk)) goto bad;
    for (i = 0; i < nspan; i++)
        if (sr_get(r, &span_off[i], 8) || sr_get(r, &span_size[i], 8) || sr_get(r, &span_rec[2 * i], 8)) goto bad;
    /* the shared memories' pages */
    for (i = 0; i < nspan; i++) {
        u32 slot = span_rec[2 * i + 1];
        const KShmem* s;
        if (!span_rec[2 * i]) continue;
        if (!slot || slot > KSHMEM_MAX) goto bad;
        s = &g_hle.svcmem.shmems[slot - 1];
        shm_size[slot - 1] = span_size[i];
        if (!mem_pool_active()) {
            /* copying: a shared memory's pages are written at its guest address like any other span */
            new_off[i] = plan->addr[slot - 1] = span_off[i];
            continue;
        }
        if (s->o.type == KO_SHMEM && s->pool && ((s->size + PAGE - 1) & ~(u64)(PAGE - 1)) == span_size[i]) {
            SNX_ZONE_T(z_shm, "state shmem", "reused slot %u", slot - 1);
            plan->host[slot - 1] = s->host;
            plan->off[slot - 1] = s->pool - 1;
        } else {
            SNX_ZONE_T(z_shm, "state shmem", "made slot %u", slot - 1);
            plan->host[slot - 1] = mem_pool_host(span_size[i], &plan->off[slot - 1]);
            plan->made[slot - 1] = 1;
            if (!plan->host[slot - 1]) {
                plan->made[slot - 1] = 0;
                snprintf(why, whysize, "there is no room for its shared memory");
                goto undo;
            }
        }
        new_off[i] = plan->off[slot - 1];
    }
    /* past here, the running game's memory is gone */
    begun = 1;
    if (mem_restore_begin()) goto fatal;
    for (i = 0; i < nspan; i++) {
        u64 at;
        int host = span_rec[2 * i] != 0;
        if (!host && (new_off[i] = mem_restore_alloc(span_size[i], span_off[i])) == ~0ull) goto fatal;
        for (at = 0; at < span_size[i]; at += GROUP * PAGE) {
            u32 n = (u32)((span_size[i] - at < GROUP * PAGE ? span_size[i] - at : GROUP * PAGE) / PAGE), k;
            u64 bits;
            /* a copy writes over the running game's pages, which must read zero where the state has nothing */
            if (!mem_pool_active() && !host) memset(GP(new_off[i] + at), 0, (size_t)n * PAGE);
            if (get_group(r, buf, n, host, &bits)) goto fatal;
            for (k = 0; k < n; k++)
                if ((host || ((bits >> k) & 1)) &&
                    mem_restore_write(new_off[i] + at + (u64)k * PAGE, buf + (u64)k * PAGE, PAGE))
                    goto fatal;
        }
    }
    /* the blocks' pool pages where their spans went */
    for (i = 0; i < nblk; i++) {
        u64 o;
        u32 k;
        if (!blk[i].pool) continue;
        o = blk[i].pool - 1;
        for (k = 0; k < nspan && !(span_off[k] <= o && o < span_off[k] + span_size[k]); k++) {}
        if (k == nspan) goto fatal;
        blk[i].pool = new_off[k] + (o - span_off[k]) + 1;
    }
    if (mem_restore_blocks(blk, nblk)) goto fatal;
    for (i = 0; i < nblk; i++) {
        u64 at;
        if (blk[i].state == MS_FREE || blk[i].state == MS_CODE || blk[i].pool) continue;
        for (at = 0; at < blk[i].size; at += GROUP * PAGE) {
            u32 n = (u32)((blk[i].size - at < GROUP * PAGE ? blk[i].size - at : GROUP * PAGE) / PAGE);
            u64 bits;
            /* the state keeps only the pages that are not zero. A pool hands out pages that read zero, and a copy
               writes over what the running game left, so it is zeroed first: otherwise a page the state says nothing
               about keeps the loading run's bytes, and the game reads what the saving run never had */
            if (!mem_pool_active()) memset(GP(blk[i].addr + at), 0, (size_t)n * PAGE);
            if (get_group(r, GP(blk[i].addr + at), n, 0, &bits)) goto fatal;
        }
    }
    mem_restore_end(hdr[0], hdr[1]);
    r_ = 0;
    goto out;
fatal:
    if (begun) fatal("The save state's guest memory couldn't be put in place, and the game can't go on");
bad:
    snprintf(why, whysize, "its guest memory is damaged");
undo:
    shm_plan_undo(plan, shm_size);
out:
    free(buf);
    free(blk);
    free(span_off);
    free(span_size);
    free(new_off);
    free(span_rec);
    return r_;
}

/* ============================================================ g_hle */
/* The names a state's g_hle holds functions and strings by, in the NAMES section: each a kind byte (NAME_FN, a
   function of state_fns.h, or NAME_STR, a string) and the name. A load reads them before anything changes, and finds
   each function in this build or refuses the state */
enum { NAME_FN = 1, NAME_STR = 2 };
typedef struct {
    char** name;
    u8* kind;
    void** ptr; /* a load's: what each names in this process */
    u32 n, cap;
    int bad; /* a save met a pointer it can't name: it is refused */
} Names;
static u32 names_add(Names* t, int kind, const char* s) {
    u32 i;
    for (i = 0; i < t->n; i++)
        if (t->kind[i] == kind && !strcmp(t->name[i], s)) return i;
    if (t->n == t->cap) {
        u32 cap = t->cap ? t->cap * 2 : 64;
        char** nn = (char**)realloc(t->name, sizeof *nn * cap);
        u8* kk;
        if (nn) t->name = nn;
        kk = nn ? (u8*)realloc(t->kind, cap) : NULL;
        if (kk) t->kind = kk;
        if (!nn || !kk) {
            t->bad = 1;
            return 0;
        }
        t->cap = cap;
    }
    if (!(t->name[t->n] = (char*)malloc(strlen(s) + 1))) {
        t->bad = 1;
        return 0;
    }
    strcpy(t->name[t->n], s);
    t->kind[t->n] = (u8)kind;
    return t->n++;
}
static void names_free(Names* t) {
    u32 i;
    for (i = 0; i < t->n; i++) free(t->name[i]);
    free(t->name);
    free(t->kind);
    free(t->ptr);
    memset(t, 0, sizeof *t);
}
static int names_write(StateWriter* w, const Names* t) {
    u32 i;
    if (sw_begin(w, "NAMES", 1) || sw_put(w, &t->n, 4)) return -1;
    for (i = 0; i < t->n; i++) {
        u32 len = (u32)strlen(t->name[i]);
        if (sw_put(w, &t->kind[i], 1) || sw_put(w, &len, 4) || sw_put(w, t->name[i], len)) return -1;
    }
    return sw_end(w);
}
/* A string kept for the process: a loaded service object's name, which IPC's crash ring may keep past the object.
   One copy of each, however many loads name it */
typedef struct Interned {
    struct Interned* next;
    char s[1];
} Interned;
static Interned* g_interned;
static const char* intern(const char* s) {
    Interned* i;
    for (i = g_interned; i; i = i->next)
        if (!strcmp(i->s, s)) return i->s;
    if (!(i = (Interned*)malloc(sizeof *i + strlen(s)))) return NULL;
    strcpy(i->s, s);
    i->next = g_interned;
    g_interned = i;
    return i->s;
}
/* NAMES read, each name found in this process: 0, or -1 with the reason when this build lacks a function */
static int names_read(StateReader* r, Names* t, char* why, size_t whysize) {
    u32 n, i;
    if (sr_begin(r, "NAMES", NULL) || sr_get(r, &n, 4) || n > 1u << 20) goto bad;
    if (!(t->name = (char**)calloc(n ? n : 1, sizeof *t->name)) || !(t->kind = (u8*)calloc(n ? n : 1, 1)) ||
        !(t->ptr = (void**)calloc(n ? n : 1, sizeof *t->ptr)))
        goto bad;
    t->n = t->cap = n;
    for (i = 0; i < n; i++) {
        u32 len;
        if (sr_get(r, &t->kind[i], 1) || sr_get(r, &len, 4) || len > 4096 ||
            !(t->name[i] = (char*)malloc((size_t)len + 1)) || sr_get(r, t->name[i], len))
            goto bad;
        t->name[i][len] = 0;
        if (t->kind[i] == NAME_FN) {
            StateFnPtr f = state_fn_find(t->name[i]);
            memcpy(&t->ptr[i], &f, sizeof f);
            if (!f) {
                snprintf(why, whysize, "it needs %s, which this ScarletNX doesn't have", t->name[i]);
                return -1;
            }
        } else if (t->kind[i] != NAME_STR || !(t->ptr[i] = (void*)(uintptr_t)intern(t->name[i])))
            goto bad;
    }
    return 0;
bad:
    snprintf(why, whysize, "it is damaged");
    return -1;
}
/* A pointer field of the saved copy holds a number, the kind in its top two bits: a pointer into g_hle as its offset
   (1), a function or a string as its index in NAMES (2 and 3) */
#define HLE_LO ((uintptr_t)&g_hle)
#define HLE_HI ((uintptr_t)&g_hle + sizeof g_hle)
static u64 swz(Names* t, const void* p) {
    uintptr_t a = (uintptr_t)p;
    if (!p) return 0;
    if (a >= HLE_LO && a < HLE_HI) return (1ull << 62) | (u64)(a - HLE_LO);
    WARN("state: a pointer of g_hle to %p, outside it, can't be saved\n", p);
    t->bad = 1;
    return 0;
}
static u64 swz_fn(Names* t, StateFnPtr f) {
    const char* name;
    if (!f) return 0;
    if (!(name = state_fn_name(f))) {
        WARN("state: the function at %p has no name in state_fns.h's tables, and can't be saved\n", (void*)(uintptr_t)f);
        t->bad = 1;
        return 0;
    }
    return (2ull << 62) | names_add(t, NAME_FN, name);
}
static u64 swz_str(Names* t, const char* s) {
    uintptr_t a = (uintptr_t)s;
    if (!s) return 0;
    if (a >= HLE_LO && a < HLE_HI) return (1ull << 62) | (u64)(a - HLE_LO); /* a stand-in's, in g_hle */
    return (3ull << 62) | names_add(t, NAME_STR, s);
}
static void* unswz(const Names* t, u64 v) {
    u64 x = v & ((1ull << 62) - 1);
    switch (v >> 62) {
        case 1: return x < sizeof g_hle ? (void*)(HLE_LO + (uintptr_t)x) : NULL;
        case 2:
        case 3: return x < t->n && t->kind[x] == (v >> 62 == 2 ? NAME_FN : NAME_STR) ? t->ptr[x] : NULL;
        default: return NULL;
    }
}
/* the field's pointer as a number, through its bytes (a function pointer converts as an object pointer does): one into
   g_hle, a function's, a string's */
#define SWZ_AS(field, how)                                                                                             \
    do {                                                                                                               \
        u64 v_ = (how);                                                                                                \
        memcpy(&(field), &v_, sizeof v_);                                                                              \
    } while (0)
#define SWZ(field)     SWZ_AS(field, swz(names, (const void*)(field)))
#define SWZ_FN(field)  SWZ_AS(field, swz_fn(names, (StateFnPtr)(field)))
#define SWZ_STR(field) SWZ_AS(field, swz_str(names, (field)))
#define UNSWZ(field)                                                                                                   \
    do {                                                                                                               \
        u64 v_;                                                                                                        \
        void* p_;                                                                                                      \
        memcpy(&v_, &(field), sizeof v_);                                                                              \
        p_ = unswz(names, v_);                                                                                         \
        memcpy(&(field), &p_, sizeof p_);                                                                              \
    } while (0)
#define NIL(field) memset(&(field), 0, sizeof(field))

/* the heap memory g_hle's members own, beside it in HEAP: records of a kind, a slot and a size */
enum {
    HEAP_END,
    HEAP_STORAGE,
    HEAP_NRR,
    HEAP_AUDREN,
    HEAP_GMMU,
    HEAP_GMAPS,
    HEAP_GRUNS,
    HEAP_VAFREE,
    HEAP_FS,
    HEAP_VIEW,
    HEAP_EVENTFD /* a bsd eventfd, slot its session * BSD_MAX_FD + its fd: its count, semaphore and non-blocking */
};
#define EVENTFD_BYTES 16
static int heap_put(StateIo* io, u32 kind, u32 slot, const void* p, u64 n) {
    return io_put32(io, kind) | io_put32(io, slot) | io_put64(io, n) | io_put(io, p, n);
}

/* what the state can't hold: a game with these going is refused a save, as nothing could make them again */
static int savable(char* why, size_t whysize) {
    u32 i, k;
    if (hook_states_refused(why, whysize)) return -1;
    for (i = 0; i < BSD_MAX; i++)
        for (k = 0; k < BSD_MAX_FD; k++)
            if (g_hle.bsd.bsds[i].fd[k].s) {
                /* an eventfd is a counter the runtime keeps, which a load makes again (HEAP_EVENTFD): one game's
                   socket thread polls one with no connection open, and no state of it could be saved */
                u64 count;
                int semaphore;
                if (!g_hle.bsd.bsds[i].fd[k].bcast &&
                    !snx_socket_event_get(g_hle.bsd.bsds[i].fd[k].s, &count, &semaphore))
                    continue;
                snprintf(why, whysize, "the game has a network connection open");
                return -1;
            }
    for (i = 0; i < LDN_MAX; i++)
        if (g_hle.ldn.ldn[i].lan) {
            snprintf(why, whysize, "the game is playing locally with others");
            return -1;
        }
    for (i = 0; i < SSL_CONN_MAX; i++)
        if (g_hle.ssl.conns[i].obj) {
            snprintf(why, whysize, "the game has a secure connection open");
            return -1;
        }
    for (i = 0; i < RO_STATES; i++)
        for (k = 0; k < RO_LIMIT; k++)
            if (g_hle.ldr.states[i].nro[k].map.base) {
                snprintf(why, whysize, "the game has loaded code modules (NROs), which states don't hold yet");
                return -1;
            }
    return 0;
}

/* The host's fields of a copy of g_hle cleared: what kthread_resume, the load's plan and the running process set
   again, and what the services make again for the state. A save writes them cleared, and a load clears them in the
   state's copy whatever the file held, before it fills any */
static void nil_host(Hle* c) {
    u32 i;
    for (i = 0; i < KTHREAD_MAX; i++) {
        KThread* t = &c->thread.threads[i];
        NIL(t->cpu.mem);
        NIL(t->cpu.disp);
        NIL(t->cpu.rt);
        NIL(t->cpu.thread);
        NIL(t->arm.mem);
        NIL(t->arm.rt);
        NIL(t->arm.io);
    }
    for (i = 0; i < KSHMEM_MAX; i++) NIL(c->svcmem.shmems[i].host);
    for (i = 0; i < KCODEVIEW_MAX; i++) NIL(c->svcmem.views[i].snap);
    for (i = 0; i < AM_STORAGES; i++) NIL(c->am.storages[i].d);
    for (i = 0; i < AUDOUT_MAX; i++) NIL(c->audio.outs_pool[i].output);
    for (i = 0; i < HWOPUS_POOL; i++) {
        HwOpus* h = &c->audio.opus[i];
#ifndef SNX_NO_H264
        NIL(h->dec);
        NIL(h->pkt);
        NIL(h->frame);
#endif
        NIL(h->queue);
        NIL(h->taps);
        NIL(h->hist);
        NIL(h->lk);
    }
    for (i = 0; i < SNX_AUDREN_MAX; i++) {
        NIL(c->audren.rens[i].s);
        NIL(c->audren.rens[i].out);
        c->audren.rens[i].out_failed = c->audren.rens[i].out_started = 0;
    }
    for (i = 0; i < RO_STATES * RO_LIMIT; i++) NIL(c->ldr.states[i / RO_LIMIT].nrr[i % RO_LIMIT].hashes);
    for (i = 0; i < NV_GMMU_L1; i++) NIL(c->nvdrv.gmmu[i]);
    NIL(c->nvdrv.gmaps);
    NIL(c->nvdrv.gruns);
    NIL(c->nvdrv.vafree);
    NIL(c->nvdrv.alias);
    for (i = 0; i < NV_FDS; i++) NIL(c->nvdrv.nvf[i].h1x);
    for (i = 0; i < FS_FS_MAX; i++) NIL(c->fs.fss[i].root);
    for (i = 0; i < FS_FILE_MAX; i++) {
        NIL(c->fs.files[i].f);
        NIL(c->fs.files[i].node);
    }
    for (i = 0; i < FS_DIR_MAX; i++) NIL(c->fs.dirs[i].node);
    NIL(c->ipc.reg);
    NIL(c->ipc.ring);
    NIL(c->debug.syms);
    NIL(c->am.nacp);
    NIL(c->bsd.room);
    NIL(c->ssl.roots);
    NIL(c->ssl.bio);
    for (i = 0; i < SSL_CONTEXT_MAX; i++) {
        SslContext* x = &c->ssl.ctxs[i];
        NIL(x->ctx);
        NIL(x->store);
        NIL(x->client_key);
        NIL(x->client_cert);
        NIL(x->client_chain);
        NIL(x->lk);
    }
    for (i = 0; i < BSD_MAX; i++) {
        NIL(c->bsd.bsds[i].lk);
        for (u32 k = 0; k < BSD_MAX_FD; k++) {
            NIL(c->bsd.bsds[i].fd[k].s); /* an eventfd's in HEAP_EVENTFD, made again at a load */
            NIL(c->bsd.bsds[i].fd[k].bcast);
        }
    }
    for (i = 0; i < LDN_MAX; i++) NIL(c->ldn.ldn[i].lk);
}
/* HLE (g_hle, its pointers numbers) and HEAP (what its members own) into the buffers, the names its numbers stand for
   in names */
static int save_hle(Buf* hle, Buf* heap, Names* names) {
    Hle* c = (Hle*)malloc(sizeof *c);
    StateIo io = buf_io(heap);
    u32 i, k;
    int r = 0;
    if (!c) return -1;
    memcpy(c, &g_hle, sizeof *c);
    /* IPC: the objects' functions and names, their data and the sessions' and domains' objects */
    for (i = 0; i < SVCOBJ_MAX; i++) {
        SvcObj* o = &c->ipc.svcobjs[i];
        SWZ_STR(o->name);
        SWZ_FN(o->dispatch);
        SWZ_FN(o->destroy);
        SWZ(o->data);
    }
    for (i = 0; i < SESSION_MAX; i++) {
        SWZ(c->ipc.sessions[i].obj);
        /* _Atomic: read with its order named, as every access to it is */
        SWZ_AS(c->ipc.sessions[i].domain,
               swz(names, (const void*)atomic_load_explicit(&c->ipc.sessions[i].domain, memory_order_relaxed)));
    }
    for (i = 0; i < DOMAIN_MAX; i++)
        for (k = 0; k < DOMAIN_OBJECTS; k++) SWZ(c->ipc.domains[i].obj[k]);
    /* am: the storages' bytes */
    for (i = 0; i < AM_STORAGES; i++) {
        StorageData* s = &c->am.storages[i];
        if (s->obj && s->d) r |= heap_put(&io, HEAP_STORAGE, i, s->d, s->size ? s->size : 1);
    }
    for (i = 0; i < AM_ACCESSORS; i++) SWZ(c->am.accessors[i].storage);
    for (i = 0; i < AM_APPLETS; i++) {
        for (k = 0; k < AM_IN_DATA; k++) SWZ(c->am.applets[i].in[k]);
        for (k = 0; k < AM_OUT_DATA; k++) SWZ(c->am.applets[i].out[k]);
    }
    for (i = 0; i < AM_USER_CHANNEL; i++) SWZ(c->am.user_channel[i]);
    /* audren: each renderer's state as its bytes */
    for (i = 0; i < SNX_AUDREN_MAX; i++) {
        ARRen* a = &c->audren.rens[i];
        if (a->used && a->s) {
            u64 n = audren_state_size(a->s);
            u8* b = (u8*)malloc((size_t)n);
            if (!b) {
                r = -1;
                break;
            }
            audren_state_pack(a->s, b);
            r |= heap_put(&io, HEAP_AUDREN, i, b, n);
            free(b);
        }
    }
    /* ldr: the NRRs' hashes */
    for (i = 0; i < RO_STATES; i++)
        for (k = 0; k < RO_LIMIT; k++) {
            RoNrr* n = &c->ldr.states[i].nrr[k];
            if (n->hashes) r |= heap_put(&io, HEAP_NRR, i * RO_LIMIT + k, n->hashes, (u64)n->count * 32);
        }
    /* svcmem: the views of code's snapshots */
    for (i = 0; i < KCODEVIEW_MAX; i++) {
        const KCodeView* v = &c->svcmem.views[i];
        if (v->size && v->snap) r |= heap_put(&io, HEAP_VIEW, i, v->snap, v->size);
    }
    /* nvdrv: the GPU's page table, its mappings and runs, and the VA allocator's free ranges */
    for (i = 0; i < NV_GMMU_L1; i++)
        if (atomic_load_explicit(&c->nvdrv.gmmu[i], memory_order_relaxed))
            r |= heap_put(&io, HEAP_GMMU, i, atomic_load_explicit(&c->nvdrv.gmmu[i], memory_order_relaxed), 4096 * 8);
    if (c->nvdrv.gmaps) r |= heap_put(&io, HEAP_GMAPS, 0, c->nvdrv.gmaps, (u64)c->nvdrv.ngmaps * sizeof(GMap));
    if (c->nvdrv.gruns) r |= heap_put(&io, HEAP_GRUNS, 0, c->nvdrv.gruns, (u64)c->nvdrv.ngruns * sizeof(GRun));
    if (c->nvdrv.vafree) r |= heap_put(&io, HEAP_VAFREE, 0, c->nvdrv.vafree, (u64)c->nvdrv.nvafree * sizeof(VaRange));
    /* fs: the open file systems, files and folders by path */
    {
        Buf paths = {0};
        StateIo pio = buf_io(&paths);
        if (fs_state_save(&pio))
            r = -1;
        else
            r |= heap_put(&io, HEAP_FS, 0, paths.p, paths.n);
        free(paths.p);
    }
    NIL(c->fs);
    memcpy(c->fs.fss, g_hle.fs.fss, sizeof c->fs.fss);
    memcpy(c->fs.files, g_hle.fs.files, sizeof c->fs.files);
    memcpy(c->fs.dirs, g_hle.fs.dirs, sizeof c->fs.dirs);
    c->fs.fs_next = g_hle.fs.fs_next;
    c->fs.file_next = g_hle.fs.file_next;
    c->fs.dir_next = g_hle.fs.dir_next;
    SWZ(c->bsd.client);
    /* bsd's eventfds (savable lets no other socket through) */
    for (i = 0; i < BSD_MAX; i++)
        for (k = 0; k < BSD_MAX_FD; k++) {
            SnxSocket* s = c->bsd.bsds[i].fd[k].s;
            u64 count;
            int semaphore;
            u8 rec[EVENTFD_BYTES];
            if (!s || snx_socket_event_get(s, &count, &semaphore)) continue;
            snx_st_le64(rec, count);
            snx_st_le32(rec + 8, (u32)semaphore);
            snx_st_le32(rec + 12, (u32)snx_socket_nonblocking(s));
            r |= heap_put(&io, HEAP_EVENTFD, i * BSD_MAX_FD + k, rec, sizeof rec);
        }
    /* the rest of the host's side: the running process keeps its own, or the load makes it again */
    nil_host(c);
    r |= io_put32(&io, HEAP_END);
    r |= buf_put(hle, c, sizeof *c);
    free(c);
    return r || names->bad ? -1 : 0;
}

/* The host's side of the running game that a load lets go of before g_hle is overwritten: the services' heap memory,
   the decoders and streams, the open files. What it owned goes with the old g_hle */
static void drop_host(void) {
    u32 i, k;
    audio_state_drop();
    audren_state_drop();
    fs_state_drop();
    for (i = 0; i < AM_STORAGES; i++)
        if (g_hle.am.storages[i].obj) free(g_hle.am.storages[i].d);
    for (i = 0; i < KCODEVIEW_MAX; i++) free(g_hle.svcmem.views[i].snap);
    for (i = 0; i < RO_STATES; i++)
        for (k = 0; k < RO_LIMIT; k++) free(g_hle.ldr.states[i].nrr[k].hashes);
    for (i = 0; i < NV_GMMU_L1; i++) free(atomic_load_explicit(&g_hle.nvdrv.gmmu[i], memory_order_relaxed));
    free(g_hle.nvdrv.gmaps);
    free(g_hle.nvdrv.gruns);
    free(g_hle.nvdrv.vafree);
    for (i = 0; i < NV_FDS; i++)
        if (g_hle.nvdrv.nvf[i].h1x) host1x_close(g_hle.nvdrv.nvf[i].h1x);
}

/* The state's copy of g_hle checked before the running game is touched (comments in review: a state file may come from
   another player, so what indexes the runtime's own tables is checked, not trusted): the kernel objects its ids name
   exist and are of their type, the threads' indices and counts are in range, and every pointer it holds lands on an
   element of the array it points into. Guest memory and the values the game reads are its own business, as a save
   file's are */
static const KObj* obj_in(const Hle* h, u32 id) {
    u32 slot = id & 0xFFFFFF;
#define OBJ_IN(pool) (slot < sizeof(pool) / sizeof *(pool) ? &(pool)[slot].o : NULL)
    switch (id >> 24) {
        case KO_EVENT: return OBJ_IN(h->kernel.events);
        case KO_THREAD: return OBJ_IN(h->thread.threads);
        case KO_SESSION: return OBJ_IN(h->ipc.sessions);
        case KO_SHMEM: return OBJ_IN(h->svcmem.shmems);
        case KO_TMEM: return OBJ_IN(h->svcmem.tmems);
        case KO_CODEMEM: return OBJ_IN(h->svcmem.codemems);
        case KO_WEVENT: return OBJ_IN(h->svc.wevents);
        case KO_PROCESS: return slot ? NULL : &h->kernel.process;
        case KO_RESLIMIT: return slot ? NULL : &h->svc.reslimit;
        default: return NULL;
    }
#undef OBJ_IN
}
/* 0, or an object of type (any for 0) that exists in h */
static int id_ok(const Hle* h, u32 id, int type) {
    const KObj* o;
    if (!id) return 1;
    o = obj_in(h, id);
    return o && o->type == (int)(id >> 24) && (!type || o->type == type);
}
/* NULL, or an element of the array arr (in g_hle, where the copy goes) */
#define ELEM_OK(p, arr)                                                                                                \
    (!(p) ||                                                                                                           \
     ((uintptr_t)(p) >= (uintptr_t)(arr) && (uintptr_t)(p) < (uintptr_t)((arr) + sizeof(arr) / sizeof *(arr)) &&       \
      ((uintptr_t)(p) - (uintptr_t)(arr)) % sizeof *(arr) == 0))
static int hle_check(const Hle* h) {
    u32 i, k;
    /* the handle table */
    if (h->kernel.htop < 0 || h->kernel.htop > H_MAX || h->kernel.hfree < -1 || h->kernel.hfree >= H_MAX) return -1;
    for (i = 0; i < H_MAX; i++)
        if (!id_ok(h, h->kernel.htab[i].obj, 0) || h->kernel.htab[i].next < -1 || h->kernel.htab[i].next >= H_MAX)
            return -1;
    /* the threads, their waits and the lists they are in */
    for (i = 0; i < KTHREAD_MAX; i++) {
        const KThread* t = &h->thread.threads[i];
        if (t->o.type != KO_THREAD) continue;
        if (t->nwaits < 0 || t->nwaits > (int)(sizeof t->waits / sizeof *t->waits) || t->core < 0 ||
            t->core >= NCORES || atomic_load_explicit(&t->ideal_core, memory_order_relaxed) < -1 ||
            atomic_load_explicit(&t->ideal_core, memory_order_relaxed) >= NCORES ||
            atomic_load_explicit(&t->core_next, memory_order_relaxed) > KTHREAD_MAX || t->next_waiter > KTHREAD_MAX ||
            t->lock_owner > KTHREAD_MAX || !id_ok(h, t->req_session, KO_SESSION) || t->req_nvfd > NV_FDS ||
            t->park < PARK_RUN || t->park > PARK_SERVICE || t->wait_svc < WAIT_SVC_SLEEP ||
            t->wait_svc > WAIT_SVC_SETTLE || t->state < 0 || t->state > 2)
            return -1;
        /* a request made again from the svc instruction before the pc: a thread outside an SVC has none there. Builds
           before kthread_wait knew it parked an NVN call's syncpoint wait so, and its load ran the game on from a
           stale pc */
        if (t->state == 1 && t->park == PARK_SERVICE && !atomic_load_explicit(&t->in_svc, memory_order_relaxed))
            return -1;
        for (k = 0; k < (u32)t->nwaits; k++)
            if (!t->waits[k] || !id_ok(h, t->waits[k], 0)) return -1;
    }
    if (h->sync.mwait > KTHREAD_MAX) return -1;
    for (i = 0; i < WAIT_BUCKETS; i++)
        if (h->sync.cvwait[i] > KTHREAD_MAX || h->sync.arbwait[i] > KTHREAD_MAX) return -1;
    for (i = 0; i < KHANDLED_MAX; i++)
        if (h->svc.wevents[i].o.type == KO_WEVENT && (!h->svc.wevents[i].r || !id_ok(h, h->svc.wevents[i].r, KO_EVENT)))
            return -1;
    /* the shared memories the services write into */
    if (!id_ok(h, h->hid.shm, KO_SHMEM) || !id_ok(h, h->hid.xpad_shm, KO_SHMEM) ||
        !id_ok(h, h->hid.six_shm, KO_SHMEM) || !id_ok(h, h->hid.joysix_shm, KO_SHMEM) ||
        !id_ok(h, h->pl.shm, KO_SHMEM) || !id_ok(h, h->misc.irs_shm, KO_SHMEM))
        return -1;
    /* the pointers, as unswz made them */
    for (i = 0; i < SVCOBJ_MAX; i++) {
        const SvcObj* o = &h->ipc.svcobjs[i];
        if (atomic_load_explicit(&o->refs, memory_order_relaxed) > 0 && !o->dispatch) return -1;
        if (o->data) { /* a slot of its service's pool, whose first u32 names it (svcobj_new_data) */
            uintptr_t off = (uintptr_t)o->data - HLE_LO;
            u32 id;
            if ((uintptr_t)o->data < HLE_LO || o->datasize < 4 || o->datasize > sizeof(Hle) ||
                off > sizeof(Hle) - o->datasize)
                return -1;
            memcpy(&id, (const u8*)h + off, 4);
            if (id != i + 1) return -1;
        }
    }
    for (i = 0; i < SESSION_MAX; i++)
        if (!ELEM_OK(h->ipc.sessions[i].obj, g_hle.ipc.svcobjs) ||
            !ELEM_OK(atomic_load_explicit(&h->ipc.sessions[i].domain, memory_order_relaxed), g_hle.ipc.domains))
            return -1;
    for (i = 0; i < DOMAIN_MAX; i++)
        for (k = 0; k < DOMAIN_OBJECTS; k++)
            if (!ELEM_OK(h->ipc.domains[i].obj[k], g_hle.ipc.svcobjs)) return -1;
    for (i = 0; i < AM_ACCESSORS; i++)
        if (!ELEM_OK(h->am.accessors[i].storage, g_hle.ipc.svcobjs)) return -1;
    for (i = 0; i < AM_APPLETS; i++) {
        for (k = 0; k < AM_IN_DATA; k++)
            if (!ELEM_OK(h->am.applets[i].in[k], g_hle.ipc.svcobjs)) return -1;
        for (k = 0; k < AM_OUT_DATA; k++)
            if (!ELEM_OK(h->am.applets[i].out[k], g_hle.ipc.svcobjs)) return -1;
    }
    for (i = 0; i < AM_USER_CHANNEL; i++)
        if (!ELEM_OK(h->am.user_channel[i], g_hle.ipc.svcobjs)) return -1;
    if (!ELEM_OK(h->bsd.client, g_hle.ipc.svcobjs)) return -1;
    return 0;
}
/* what staging filled in the state's copy, when the load is refused */
static void staged_free(Hle* ld) {
    u32 i;
    for (i = 0; i < AM_STORAGES; i++) free(ld->am.storages[i].d);
    for (i = 0; i < KCODEVIEW_MAX; i++) free(ld->svcmem.views[i].snap);
    for (i = 0; i < RO_STATES * RO_LIMIT; i++) free(ld->ldr.states[i / RO_LIMIT].nrr[i % RO_LIMIT].hashes);
    for (i = 0; i < SNX_AUDREN_MAX; i++) free(ld->audren.rens[i].s);
    for (i = 0; i < NV_GMMU_L1; i++) free(atomic_load_explicit(&ld->nvdrv.gmmu[i], memory_order_relaxed));
    free(ld->nvdrv.gmaps);
    free(ld->nvdrv.gruns);
    free(ld->nvdrv.vafree);
    for (i = 0; i < BSD_MAX * BSD_MAX_FD; i++) snx_socket_unref(ld->bsd.bsds[i / BSD_MAX_FD].fd[i % BSD_MAX_FD].s);
    nil_host(ld);
}
/* The state's copy of g_hle made whole while the game still runs: its host fields cleared, its pointers back, its heap
   memory from HEAP (fs_paths: where the open files' paths are), then checked. 0, or -1 with what it holds freed */
static int stage_hle(Hle* ld, Buf* heap, const Names* names, Buf* fs_paths) {
    StateIo io = buf_io(heap);
    u32 i, k, kind, slot;
    u64 n;
    nil_host(ld);
    for (i = 0; i < SVCOBJ_MAX; i++) {
        SvcObj* o = &ld->ipc.svcobjs[i];
        UNSWZ(o->name);
        UNSWZ(o->dispatch);
        UNSWZ(o->destroy);
        UNSWZ(o->data);
    }
    for (i = 0; i < SESSION_MAX; i++) {
        UNSWZ(ld->ipc.sessions[i].obj);
        UNSWZ(ld->ipc.sessions[i].domain);
    }
    for (i = 0; i < DOMAIN_MAX; i++)
        for (k = 0; k < DOMAIN_OBJECTS; k++) UNSWZ(ld->ipc.domains[i].obj[k]);
    for (i = 0; i < AM_ACCESSORS; i++) UNSWZ(ld->am.accessors[i].storage);
    for (i = 0; i < AM_APPLETS; i++) {
        for (k = 0; k < AM_IN_DATA; k++) UNSWZ(ld->am.applets[i].in[k]);
        for (k = 0; k < AM_OUT_DATA; k++) UNSWZ(ld->am.applets[i].out[k]);
    }
    for (i = 0; i < AM_USER_CHANNEL; i++) UNSWZ(ld->am.user_channel[i]);
    UNSWZ(ld->bsd.client);
    if (hle_check(ld)) goto bad;
    /* the heap memory */
    for (;;) {
        u8* p;
        if (io_get32(&io, &kind)) goto bad;
        if (kind == HEAP_END) break;
        if (io_get32(&io, &slot) || io_get64(&io, &n) || n > heap->n - heap->at) goto bad;
        p = heap->p + heap->at;
        heap->at += n;
        switch (kind) {
            case HEAP_STORAGE:
                /* its bytes, as many as the storage says it holds (one for an empty one, as they were written) */
                if (slot >= AM_STORAGES || ld->am.storages[slot].d ||
                    n != (ld->am.storages[slot].size ? ld->am.storages[slot].size : 1) ||
                    !(ld->am.storages[slot].d = (u8*)malloc((size_t)(n ? n : 1))))
                    goto bad;
                memcpy(ld->am.storages[slot].d, p, (size_t)n);
                break;
            case HEAP_NRR: {
                RoNrr* nrr;
                if (slot >= RO_STATES * RO_LIMIT) goto bad;
                nrr = &ld->ldr.states[slot / RO_LIMIT].nrr[slot % RO_LIMIT];
                if (nrr->hashes || n != (u64)nrr->count * 32 || !(nrr->hashes = (u8*)malloc((size_t)(n ? n : 1))))
                    goto bad;
                memcpy(nrr->hashes, p, (size_t)n);
                break;
            }
            case HEAP_AUDREN:
                if (slot >= SNX_AUDREN_MAX || ld->audren.rens[slot].s ||
                    !(ld->audren.rens[slot].s = audren_state_unpack(p, n)))
                    goto bad;
                break;
            case HEAP_GMMU: {
                if (slot >= NV_GMMU_L1 || n != 4096 * 8 ||
                    atomic_load_explicit(&ld->nvdrv.gmmu[slot], memory_order_relaxed))
                    goto bad;
                _Atomic u64* table = malloc((size_t)n);
                if (!table) goto bad;
                memcpy(table, p, (size_t)n);
                atomic_store_explicit(&ld->nvdrv.gmmu[slot], table, memory_order_relaxed);
                break;
            }
            case HEAP_GMAPS:
                if (ld->nvdrv.gmaps || n != (u64)ld->nvdrv.ngmaps * sizeof(GMap) ||
                    !(ld->nvdrv.gmaps = (GMap*)malloc((size_t)(n ? n : 1))))
                    goto bad;
                memcpy(ld->nvdrv.gmaps, p, (size_t)n);
                ld->nvdrv.capgmaps = ld->nvdrv.ngmaps;
                break;
            case HEAP_GRUNS:
                if (ld->nvdrv.gruns || n != (u64)ld->nvdrv.ngruns * sizeof(GRun) ||
                    !(ld->nvdrv.gruns = (GRun*)malloc((size_t)(n ? n : 1))))
                    goto bad;
                memcpy(ld->nvdrv.gruns, p, (size_t)n);
                ld->nvdrv.capgruns = ld->nvdrv.ngruns;
                break;
            case HEAP_VAFREE:
                if (ld->nvdrv.vafree || n != (u64)ld->nvdrv.nvafree * sizeof(VaRange) ||
                    !(ld->nvdrv.vafree = (VaRange*)malloc((size_t)(n ? n : 1))))
                    goto bad;
                memcpy(ld->nvdrv.vafree, p, (size_t)n);
                ld->nvdrv.capvafree = ld->nvdrv.nvafree;
                break;
            case HEAP_VIEW: {
                KCodeView* v;
                if (slot >= KCODEVIEW_MAX) goto bad;
                v = &ld->svcmem.views[slot];
                if (v->snap || !v->size || n != v->size || !(v->snap = (u8*)malloc((size_t)n))) goto bad;
                memcpy(v->snap, p, (size_t)n);
                break;
            }
            case HEAP_EVENTFD: {
                BsdFd* f;
                SnxSocket* sock;
                if (slot >= BSD_MAX * BSD_MAX_FD || n != EVENTFD_BYTES) goto bad;
                f = &ld->bsd.bsds[slot / BSD_MAX_FD].fd[slot % BSD_MAX_FD];
                if (f->s || snx_socket_eventfd(&sock, snx_ld_le64(p), snx_ld_le32(p + 8) != 0)) goto bad;
                snx_socket_set_nonblocking(sock, snx_ld_le32(p + 12) != 0);
                f->s = sock;
                break;
            }
            case HEAP_FS:
                fs_paths->p = p;
                fs_paths->n = n;
                fs_paths->at = 0;
                break;
            default: goto bad;
        }
    }
    if (!ld->nvdrv.gmaps) ld->nvdrv.capgmaps = ld->nvdrv.ngmaps = 0;
    if (!ld->nvdrv.gruns) ld->nvdrv.capgruns = ld->nvdrv.ngruns = 0;
    if (!ld->nvdrv.vafree) ld->nvdrv.capvafree = ld->nvdrv.nvafree = 0;
    return 0;
bad:
    staged_free(ld);
    return -1;
}
/* The staged copy put in place of g_hle, the running game gone: the host's fields as the running process has them,
   the shared memories where the plan put their pages */
static void install_hle(Hle* ld, ShmPlan* plan) {
    u32 i;
    memcpy(ld->thread.host_cpu, g_hle.thread.host_cpu, sizeof ld->thread.host_cpu);
    ld->thread.host_ncpu = g_hle.thread.host_ncpu;
    memcpy(ld->thread.pin_said, g_hle.thread.pin_said, sizeof ld->thread.pin_said);
    atomic_store_explicit(&ld->thread.hold, 1, memory_order_relaxed); /* the game is held until the load lets it go */
    memset(ld->thread.core_owner, 0, sizeof ld->thread.core_owner);
    memset(ld->thread.core_wait, 0, sizeof ld->thread.core_wait);
    for (i = 0; i < NCORES; i++) ld->thread.core_best[i] = 64;
    memcpy(ld->ipc.reg, g_hle.ipc.reg, sizeof ld->ipc.reg);
    ld->ipc.reg_next = g_hle.ipc.reg_next;
    memcpy(ld->ipc.ring, g_hle.ipc.ring, sizeof ld->ipc.ring);
    atomic_store_explicit(&ld->ipc.ring_n, atomic_load_explicit(&g_hle.ipc.ring_n, memory_order_relaxed),
                          memory_order_relaxed);
    ld->debug.syms = g_hle.debug.syms;
    ld->debug.nsyms = g_hle.debug.nsyms;
    ld->am.nacp = g_hle.am.nacp;
    ld->am.nacp_size = g_hle.am.nacp_size;
    ld->am.nacp_read = g_hle.am.nacp_read;
    ld->audio.hold = g_hle.audio.hold;
    ld->audio.held = g_hle.audio.held;
    ld->bsd.room = g_hle.bsd.room;
    ld->ssl.roots = g_hle.ssl.roots;
    ld->ssl.bio = g_hle.ssl.bio;
    ld->nvdrv.alias = g_hle.nvdrv.alias;
    ld->nvdrv.alias.stale = 1;     /* built again from the state's runs */
    ld->nvdrv.alias.edges_ok = 0;  /* and their edges sorted again */
    ld->hid.pad1 = g_hle.hid.pad1; /* the players' input as the host reads it now */
    memcpy(ld->hid.pad_extra, g_hle.hid.pad_extra, sizeof ld->hid.pad_extra);
    ld->hid.touch = g_hle.hid.touch;
    {
        HleFs fs = g_hle.fs; /* the file tree, the RomFS and the dumps, with the state's objects */
        memcpy(fs.fss, ld->fs.fss, sizeof fs.fss);
        memcpy(fs.files, ld->fs.files, sizeof fs.files);
        memcpy(fs.dirs, ld->fs.dirs, sizeof fs.dirs);
        fs.fs_next = ld->fs.fs_next;
        fs.file_next = ld->fs.file_next;
        fs.dir_next = ld->fs.dir_next;
        memset(fs.openf, 0, sizeof fs.openf);
        ld->fs = fs;
    }
    for (i = 0; i < KSHMEM_MAX; i++)
        if (ld->svcmem.shmems[i].o.type == KO_SHMEM) {
            KShmem* s = &ld->svcmem.shmems[i];
            /* A state carries a shared memory's pages, never the view they are read through. With the alias pool
               the plan names the view. Without one, on a host whose pages are not the guest's, the pages live in the
               view the running process made, so that view is kept: a reader of it (HID's controllers among them)
               dereferences it, and a NULL view there is the fault this avoids. A state of another size keeps nothing */
            u64 whole = (s->size + PAGE - 1) & ~(u64)(PAGE - 1);
            int keep = !plan->host[i] && !plan->addr[i] && plan->cur[i] && plan->cur_size[i] >= whole;
            s->host = plan->host[i] ? plan->host[i] : (plan->addr[i] ? GP(plan->addr[i]) : keep ? plan->cur[i] : NULL);
            s->pool = mem_pool_active() ? plan->off[i] + 1 : 0;
            plan->keep[i] = (u8)keep;
        }
    /* the running game's sockets go with it: the state's eventfds are made already, and it holds no other */
    for (i = 0; i < BSD_MAX * BSD_MAX_FD; i++) {
        BsdFd* f = &g_hle.bsd.bsds[i / BSD_MAX_FD].fd[i % BSD_MAX_FD];
        snx_socket_unref(f->s);
        snx_socket_unref(f->bcast);
    }
    memcpy(&g_hle, ld, sizeof g_hle);
}

/* The services' shared memories on a host with no pool. Their pages are host buffers outside the guest's address
   space, which the memory section's spans do not reach, so the state carries one that can be loaded on such a host: a
   record of each object that has one, slot by slot. A host with the pool keeps them in its spans and writes nothing
   here. Called by a save only, never by a load */
static int shm_save(StateWriter* w, char* why, size_t whysize) {
    u32 i, n = 0;
    for (i = 0; i < KSHMEM_MAX; i++) {
        const KShmem* s = &g_hle.svcmem.shmems[i];
        if (s->o.type == KO_SHMEM && !s->pool && s->host) n++;
    }
    if (sw_begin(w, "SHM", 1) || sw_put(w, &n, 4)) goto bad;
    for (i = 0; i < KSHMEM_MAX; i++) {
        const KShmem* s = &g_hle.svcmem.shmems[i];
        u64 whole = (s->size + PAGE - 1) & ~(u64)(PAGE - 1);
        u32 rec[2];
        if (s->o.type != KO_SHMEM || s->pool || !s->host) continue;
        rec[0] = i + 1;
        rec[1] = (u32)whole;
        if (sw_put(w, rec, sizeof rec) || put_pages(w, s->host, whole)) goto bad;
    }
    return sw_end(w);
bad:
    snprintf(why, whysize, "a shared memory's pages couldn't be written");
    return -1;
}
/* The same records, into the views the running process has for those slots, before install_hle takes the state's
   objects. A slot the running process has no view for keeps nothing: the service makes it again, and the game maps it
   again. Pages the state leaves out are zeroed, as the memory section's are */
static int shm_restore(Buf* b) {
    StateIo io = buf_io(b);
    u8* tmp;
    u32 n, k;
    if (io_get(&io, &n, 4) || n > KSHMEM_MAX) return -1;
    if (!(tmp = (u8*)malloc(GROUP * PAGE))) return -1;
    for (k = 0; k < n; k++) {
        u32 rec[2], at;
        KShmem* s;
        int usable;
        if (io_get(&io, rec, sizeof rec) || !rec[0] || rec[0] > KSHMEM_MAX) goto bad;
        s = &g_hle.svcmem.shmems[rec[0] - 1];
        usable = s->o.type == KO_SHMEM && !s->pool && s->host &&
                 (u32)((s->size + PAGE - 1) & ~(u64)(PAGE - 1)) == rec[1];
        for (at = 0; at < rec[1]; at += GROUP * PAGE) {
            u32 m = (rec[1] - at < GROUP * PAGE ? rec[1] - at : GROUP * PAGE) / PAGE;
            u64 bits;
            u32 j;
            if (io_get(&io, &bits, 8)) goto bad;
            for (j = 0; j < m; j++) {
                if ((bits >> j) & 1) {
                    if (io_get(&io, tmp + (u64)j * PAGE, PAGE)) goto bad;
                } else
                    memset(tmp + (u64)j * PAGE, 0, PAGE);
            }
            if (usable) memcpy(s->host + at, tmp, (u64)m * PAGE);
        }
    }
    free(tmp);
    return 0;
bad:
    free(tmp);
    return -1;
}

/* ============================================================ save and load */
/* what the GPU owns of guest memory lands, range by range: own_acquire over the whole address space would let go of
   the traps on all of it, page by page, at each landing. The renderer's lock is held (g_gpu_mapping_begin) */
static void own_land_all(void) {
    OwnRange r[64];
    u32 n, i;
    while ((n = own_lookup(AS_BASE, AS_END - AS_BASE, r, 64)) != 0)
        for (i = 0; i < n && i < 64; i++) own_acquire(r[i].addr, r[i].size);
    own_unwatch(AS_BASE, AS_END - AS_BASE); /* the targets' pixels under watches stay the renderer's, as without them */
}
/* VIDEO: host1x's IOVA table, then each open NVDEC or VIC fd's channel after its index + 1, and 0 */
static int video_save(StateIo* io) {
    u32 i, n = 0;
    int r = host1x_iova_save(io);
    for (i = 0; i < NV_FDS && !r; i++)
        if (g_hle.nvdrv.nvf[i].h1x) {
            r = io_put32(io, i + 1) | host1x_channel_save(g_hle.nvdrv.nvf[i].h1x, io);
            n++;
        }
    if (n) LOG("state: %u NVDEC and VIC channels saved\n", n);
    return r | io_put32(io, 0);
}
/* VIDEO read before the running game is touched: the IOVA table, and a channel opened for each of the state's video
   fds, put in place once the state's g_hle is, or closed when the load is refused */
typedef struct {
    H1Iova* iova;
    H1Ch* ch[NV_FDS];
} VideoStaged;
static void video_unstage(VideoStaged* v) {
    u32 i;
    host1x_iova_free(v->iova);
    for (i = 0; i < NV_FDS; i++) host1x_channel_discard(v->ch[i]);
    memset(v, 0, sizeof *v);
}
static int video_stage(StateIo* io, VideoStaged* v) {
    u32 fd;
    memset(v, 0, sizeof *v);
    if (!(v->iova = host1x_iova_parse(io))) return -1;
    while (!io_get32(io, &fd)) {
        if (!fd) return 0;
        if (fd > NV_FDS || v->ch[fd - 1] || !(v->ch[fd - 1] = host1x_channel_load(io))) break;
    }
    video_unstage(v);
    return -1;
}
static void video_install(VideoStaged* v) {
    u32 i;
    host1x_iova_install(v->iova);
    for (i = 0; i < NV_FDS; i++) g_hle.nvdrv.nvf[i].h1x = v->ch[i];
    memset(v, 0, sizeof *v);
}
/* the state file's counts as the profiler's plots, and its workers named for it */
static void state_plot(const char* name, double value) { SNX_PLOT(name, value); }
static void state_thread(const char* name) { SNX_THREAD_NAME(name); }
void state_profiler(void) {
    static const SnxStateFileProfiler profiler = {state_plot, state_thread};
    snx_state_file_profiler(&profiler);
}
int state_save(const char* path, char* why, size_t whysize) {
    SnxStateHeader h;
    StateWriter* w;
    Buf hle = {0}, heap = {0}, gpu = {0}, surf = {0}, video = {0}, temp = {0}, nvn = {0}, rng = {0};
    StateIo gio = buf_io(&gpu), sio = buf_io(&surf), vio = buf_io(&video), tio = buf_io(&temp), nio = buf_io(&nvn);
    StateIo rio = buf_io(&rng);
    Names names = {0};
    char folder[sizeof g_exedir + 16];
    u64 t0 = plat_ns(), t_land = 0, t_gather = 0, t_memory = 0;
    u8* thumb = NULL;
    int r = -1, has_nvn = nvn_loader_active();
    SNX_SECTION_SCOPED_C(snx_save_state, "save state", 3);
    SNX_FRAME_SCOPED(f_state, "state"); /* save and load each frame one discontinuous set */
    why[0] = 0;
    if (state_gvk_refused(why, whysize)) {
        WARN("state: %s wasn't saved: %s\n", path, why);
        return -1;
    }
    if (game_pause()) {
        snprintf(why, whysize, "the game didn't stop to be saved");
        WARN("state: %s wasn't saved: %s\n", path, why);
        return -1;
    }
    if (savable(why, whysize) || (has_nvn && nvn_state_save(&nio, why, whysize))) {
        SNX_ZONE_T(z_nosave, "state save refused", "%s", why[0] ? why : "can't be saved");
        goto resume;
    }
    /* the frame the player sees, the game held: what the menu and the launcher show of the state */
    thumb = (u8*)malloc((size_t)SNX_UI_IMAGE_W * SNX_UI_IMAGE_H * 4);
    if (thumb && (!g_renderer->thumbnail || g_renderer->thumbnail(thumb, SNX_UI_IMAGE_W, SNX_UI_IMAGE_H))) {
        free(thumb);
        thumb = NULL;
    }
    /* what the GPU holds of guest memory lands, and stays landed while the state is written: the GPU is held */
    if (g_renderer->flush_targets) g_renderer->flush_targets();
    if (g_gpu_mapping_begin) g_gpu_mapping_begin(0, ~0ull, 1);
    own_land_all();
    t_land = plat_ns();
    header_make(&h);
    h.thumb_w = SNX_UI_IMAGE_W;
    h.thumb_h = SNX_UI_IMAGE_H;
    /* the random generator's position, which a load continues from: a test instrument, and no section at all for a run
       that has not drawn yet, because a state of 0 is not a generator */
    if (g_settings.state_carries_the_random_state) {
        u64 pos = snx_rng_state();
        if (pos) io_put64(&rio, pos);
    }
    {
        SNX_ZONE(z_gather, "state gather");
        SNX_ZONE_VALUE(z_gather, 0); /* 0 gathered, 1 refused */
        if (save_hle(&hle, &heap, &names) || gpu_state_save(&gio) || video_save(&vio) || fs_state_temp_save(&tio) ||
            (g_renderer->save_targets && g_renderer->save_targets(&sio))) {
            SNX_ZONE_VALUE(z_gather, 1);
            snprintf(why, whysize, "the game's state couldn't be gathered (the log says what)");
            SNX_ZONE_TEXT(z_gather, "refused: %s", why);
            goto end;
        }
    }
    t_gather = plat_ns();
    SNX_PLOT("rt state gather bytes", (double)(hle.n + heap.n + gpu.n + surf.n + video.n + temp.n + nvn.n));
    snprintf(folder, sizeof folder, "%sstates", g_exedir);
    plat_mkdir(folder);
    w = sw_open(path, &h, thumb, why, whysize);
    if (!w) goto end;
    /* no zone over the writes: sw_put can wait for a compression worker; the sections' bytes are plots at the end */
    if (section_write(w, "HLE", state_schema(), &hle) || names_write(w, &names) ||
        section_write(w, "HEAP", 1, &heap) || section_write(w, "GPU", 1, &gpu) ||
        section_write(w, "VIDEO", 1, &video) || (has_nvn && section_write(w, "NVN", nvn_schema(), &nvn)) ||
        (surf.n && section_write(w, "SURF", 1, &surf)) ||
        (g_settings.state_carries_the_random_state && rng.n && section_write(w, "RVAR", 1, &rng)) ||
        section_write(w, "TEMP", 1, &temp) ||
        (t_memory = plat_ns(), save_memory(w, why, whysize)) ||
        (!mem_pool_active() && shm_save(w, why, whysize))) {
        sw_abort(w); /* waits for the workers: outside any zone */
        SNX_ZONE_T(z_nowrite, "state write refused", "%s", why[0] ? why : "a section failed");
        if (!why[0]) snprintf(why, whysize, "the file couldn't be written");
        goto end;
    }
    r = sw_finish(w, why, whysize);
    /* the file is whole: a movie in flight holds a picture and packets that it cannot take, so they are dropped now, and
       the game takes the next one. The last step of a save that worked, because a save that does not work must leave
       the game as it was */
    if (!r) native_video_drop_pending();
end:
    if (g_gpu_mapping_end) g_gpu_mapping_end();
resume:
    game_resume();
    names_free(&names);
    free(thumb);
    free(hle.p);
    free(heap.p);
    free(gpu.p);
    free(surf.p);
    free(video.p);
    free(temp.p);
    free(rng.p);
    free(nvn.p);
    SNX_PLOT("rt state save ms", (double)(plat_ns() - t0) / 1e6);
    if (r)
        WARN("state: %s wasn't saved: %s\n", path, why);
    else
        LOG("state: saved %s at guest time %.3f s (frame %d) in %.0f ms (GPU written back %.0f, gathered %.0f, "
            "sections %.0f, guest memory %.0f)\n",
            path, (double)h.guest_ns / 1e9, atomic_load_explicit(&g_frames, memory_order_relaxed),
            (double)(plat_ns() - t0) / 1e6, (double)(t_land - t0) / 1e6, (double)(t_gather - t_land) / 1e6,
            (double)(t_memory - t_gather) / 1e6, (double)(plat_ns() - t_memory) / 1e6);
    return r;
}

int state_load(const char* path, char* why, size_t whysize) {
    SnxStateHeader h;
    StateReader* r;
    Buf hle = {0}, heap = {0}, gpu = {0}, fs_paths = {0}, surf = {0}, video = {0}, temp = {0}, nvn = {0}, rng = {0};
    Buf shm = {0};
    StateIo gio = buf_io(&gpu), sio = buf_io(&surf), vio = buf_io(&video), tio = buf_io(&temp), nio = buf_io(&nvn), fio;
    Names names = {0};
    /* the load's plan: the caller fills the running process's views into cur before load_memory, which fills the rest,
       so it is zeroed here and nowhere else */
    ShmPlan plan = {0};
    GpuStaged* gs = NULL;
    NvnStaged* ns = NULL;
    FsStaged* fss = NULL;
    VideoStaged vs;
    u8* cur_host[KSHMEM_MAX];
    u8 cur_pooled[KSHMEM_MAX];
    u64 cur_off[KSHMEM_MAX], cur_size[KSHMEM_MAX], schema = 0, t0 = plat_ns(), t_checked;
    u32 i;
    int staged = 0, has_temp, has_nvn;
    SNX_SECTION_SCOPED_C(snx_load_state, "load state", 3);
    SNX_FRAME_SCOPED(f_state, "state");
    why[0] = 0;
    memset(&vs, 0, sizeof vs);
    r = sr_open(path, &h, why, whysize);
    if (!r) return -1;
    /* Everything that can refuse the state, before the running game is touched: the header, every section read and
       its frames' checksums checked, the state's g_hle made whole and checked, its GPU and video state read, the files
       it had open found and opened, and its guest memory read through once */
    if (state_check(&h, why, whysize)) goto refuse;
    if (section_read(r, "HLE", &schema, &hle) || hle.n != sizeof(Hle) || schema != state_schema()) {
        snprintf(why, whysize, "it holds the game's state in another layout, or is damaged");
        goto refuse;
    }
    if (names_read(r, &names, why, whysize)) goto refuse;
    if (section_read(r, "HEAP", NULL, &heap) || section_read(r, "GPU", NULL, &gpu) ||
        section_read(r, "VIDEO", NULL, &video)) {
        snprintf(why, whysize, "it is damaged");
        goto refuse;
    }
    /* the depth targets' pixels, which a state without depth targets doesn't have */
    if (section_read(r, "SURF", NULL, &surf)) {
        free(surf.p);
        memset(&surf, 0, sizeof surf);
    }
    /* the random generator's position, when the state carries it and this build wants it: read here, applied with the
       rest of the install, because a load refused after this point must leave the running sequence alone */
    u64 rng_pos = 0;
    int has_rng_pos = 0;
    if (g_settings.state_carries_the_random_state) {
        u64 rv_schema = 0;
        /* the section's own schema and its one word. A state of 0 is a run that had not drawn, and its sequence came
           from the host's entropy as the saving run's would have, so nothing is put back */
        if (!section_read(r, "RVAR", &rv_schema, &rng) && rv_schema == 1 && rng.n == 8) {
            rng_pos = snx_ld_le64(rng.p);
            has_rng_pos = rng_pos != 0;
        }
    }
    free(rng.p);
    /* the game's temporary storage, which a state from before states held it doesn't have */
    has_temp = !sr_begin(r, "TEMP", NULL);
    if (has_temp && section_read(r, "TEMP", NULL, &temp)) {
        snprintf(why, whysize, "it is damaged");
        goto refuse;
    }
    if (stage_hle((Hle*)hle.p, &heap, &names, &fs_paths)) {
        snprintf(why, whysize, "its game state is damaged");
        goto refuse;
    }
    staged = 1;
    if (!(gs = gpu_state_parse(&gio))) {
        snprintf(why, whysize, "its GPU state is damaged");
        goto refuse;
    }
    if (video_stage(&vio, &vs)) {
        snprintf(why, whysize, "its video state is damaged");
        goto refuse;
    }
    /* the runtime's NVN, which a game whose NVN the runtime runs has in its states, from the states that hold it on */
    has_nvn = !sr_begin(r, "NVN", &schema);
    if (has_nvn != nvn_loader_active()) {
        snprintf(why, whysize,
                 has_nvn ? "it holds NVN state, and this game's NVN doesn't run in the runtime"
                         : "it was saved without the game's NVN state, by a ScarletNX from before states held it");
        goto refuse;
    }
    if (has_nvn && schema != nvn_schema()) {
        snprintf(why, whysize, "it holds the game's NVN state in another layout");
        goto refuse;
    }
    if (has_nvn && (section_read(r, "NVN", NULL, &nvn) || !(ns = nvn_state_parse(&nio)))) {
        snprintf(why, whysize, "its NVN state is damaged");
        goto refuse;
    }
    fio = buf_io(&fs_paths);
    if ((fs_paths.n || has_temp) &&
        !(fss = fs_state_resolve(fs_paths.n ? &fio : NULL, has_temp ? &tio : NULL, &((Hle*)hle.p)->fs, why, whysize)))
        goto refuse;
    if (check_memory(r, why, whysize)) goto refuse;
    /* the services' shared memories' pages, when this host has no pool to hold them: a state from before this section
       has none, and keeps the running process's, which is what it did before */
    if (!mem_pool_active() && section_read(r, "SHM", NULL, &shm)) {
        Buf* b = &shm;
        memset(b, 0, sizeof *b);
        if (!sr_begin(r, "SHM", NULL)) { /* there, and damaged */
            snprintf(why, whysize, "its shared memories' pages are damaged");
            goto refuse;
        }
    }
    t_checked = plat_ns();
    SNX_PLOT("rt state load bytes", (double)(hle.n + heap.n + gpu.n + surf.n + video.n + temp.n + nvn.n));
    SNX_PLOT("rt state load check ms", (double)(t_checked - t0) / 1e6);
    if (game_pause()) {
        snprintf(why, whysize, "the game didn't stop to be loaded over");
        goto refuse;
    }
    /* past here, nothing of the running game is kept: only putting the state in place is left, and a failure ends the
       game (a thread that won't stop, no host memory or mappings left) */
    if (kernel_retire(3000)) fatal("The game's threads didn't stop for the save state to be loaded");
    for (i = 0; i < KSHMEM_MAX; i++) {
        const KShmem* s = &g_hle.svcmem.shmems[i];
        int has = s->o.type == KO_SHMEM;
        /* a shared memory's view: pages of the pool, or the pages the services made for it where there is no pool */
        cur_host[i] = plan.cur[i] = has ? s->host : NULL;
        cur_pooled[i] = (u8)(has && s->pool != 0);
        cur_off[i] = cur_pooled[i] ? s->pool - 1 : 0;
        cur_size[i] = plan.cur_size[i] = has ? (s->size + PAGE - 1) & ~(PAGE - 1) : 0;
    }
    drop_host();
    if (load_memory(r, &plan, why, whysize)) fatal("The save state's guest memory couldn't be loaded: %s", why);
    /* into the views the running process has, before install_hle takes the state's objects and their views */
    if (shm.n && shm_restore(&shm))
        fatal("The save state's shared memories' pages couldn't be put in place, and the game can't go on");
    free(shm.p);
    shm.p = NULL;
    install_hle((Hle*)hle.p, &plan);
    native_video_state_loaded(); /* after install_hle: it reads the codecs the state restored, not the ones it replaces */
    kernel_waiters_rebuild(); /* from the threads' waits: the state holds those, not the mask */
    for (i = 0; i < KSHMEM_MAX; i++) /* the running game's shared memories the state has no use for */
        if (cur_host[i] && cur_host[i] != plan.host[i] && !plan.keep[i]) {
            if (cur_pooled[i]) mem_pool_host_free(cur_host[i], cur_off[i], cur_size[i]);
            else free(cur_host[i]); /* the pages the services made for it, on a host with no pool */
        }
    fs_state_install(fss);
    audio_state_rebuild();
    am_state_loaded();
    video_install(&vs);
    /* the renderer forgets the old memory, and the state's channels and queue take the old ones' place */
    if (g_renderer->reset) g_renderer->reset();
    if (surf.n && g_renderer->load_targets && g_renderer->load_targets(&sio))
        WARN("state: the save state's depth targets couldn't be read: they start empty\n");
    gpu_mem_written_all();
    if (g_renderer->mem_may_have_changed) g_renderer->mem_may_have_changed();
    gpu_state_install(gs);
    if (ns) nvn_state_install(ns); /* its queues' renderer side and work went with the reset and the GPU's queue */
    clock_set(h.guest_ns);
    if (has_rng_pos) snx_rng_state_set(rng_pos); /* the sequence continues where the saving run stopped */
    for (i = 0; i < KTHREAD_MAX; i++) {
        KThread* t = &g_hle.thread.threads[i];
        if (t->o.type == KO_THREAD && t->state == 1) kthread_resume(t);
    }
    game_resume();
    sr_close(r);
    names_free(&names);
    free(hle.p);
    free(heap.p);
    free(gpu.p);
    free(surf.p);
    free(video.p);
    free(temp.p);
    free(nvn.p);
    free(shm.p);
    SNX_PLOT("rt state load ms", (double)(plat_ns() - t0) / 1e6);
    LOG("state: loaded %s (guest time %.3f s) at frame %d in %.0f ms (checked %.0f)\n", path, (double)h.guest_ns / 1e9,
        atomic_load_explicit(&g_frames, memory_order_relaxed), (double)(plat_ns() - t0) / 1e6,
        (double)(t_checked - t0) / 1e6);
    return 0;
refuse:;
    SNX_ZONE_T(z_noload, "state load refused", "%s", why[0] ? why : "refused");
    SNX_PLOT("rt state load ms", (double)(plat_ns() - t0) / 1e6);
    sr_close(r);
    if (staged) staged_free((Hle*)hle.p);
    gpu_state_staged_free(gs);
    nvn_state_staged_free(ns);
    video_unstage(&vs);
    fs_state_staged_free(fss);
    names_free(&names);
    free(hle.p);
    free(heap.p);
    free(gpu.p);
    free(surf.p);
    free(video.p);
    free(temp.p);
    free(nvn.p);
    free(shm.p);
    WARN("state: %s wasn't loaded: %s\n", path, why);
    return -1;
}

/* ============================================================ unattended runs */
/* the setting's entry i as at:slot, 0 when there are fewer */
static int row_get(const char* p, int i, u64* at, char* slot, size_t size) {
    for (;;) {
        char* e;
        unsigned long long a = strtoull(p, &e, 10);
        size_t n;
        if (e == p || *e != ':') return 0;
        p = e + 1;
        n = strcspn(p, ",");
        if (!i--) {
            *at = a;
            snprintf(slot, size, "%.*s", (int)(n < size ? n : size - 1), p);
            return n > 0;
        }
        if (!p[n]) return 0;
        p += n + 1;
    }
}
/* a slot's file, or the file itself when the row names one (the launcher's Play from a state) */
static void row_path(char* out, size_t size, const char* slot) {
    if (strchr(slot, '/') || strchr(slot, '\\'))
        snprintf(out, size, "%s", slot);
    else
        state_path(out, size, slot);
}
/* A round trip (the state_check setting): the game held, saved into the check slot, its guest memory hashed, the state
   loaded back over it and hashed again; the same hash and guest time, or the log says what differs. The slot's file
   goes after */
static void state_roundtrip(void) {
    char path[sizeof g_exedir + sizeof g_exename + 64], why[256];
    u64 before, after, bytes0, bytes1, t0, t1;
    if (state_gvk_refused(why, sizeof why)) {
        WARN("state: check: not saved: %s\n", why);
        return;
    }
    state_path(path, sizeof path, "check");
    if (game_pause()) {
        WARN("state: check: the game didn't stop\n");
        return;
    }
    if (state_save(path, why, sizeof why)) {
        WARN("state: check: not saved: %s\n", why);
        game_resume();
        return;
    }
    before = pause_memory_hash(&bytes0); /* after the save: what the GPU held of memory has landed */
    t0 = guest_ns();
    if (state_load(path, why, sizeof why)) {
        WARN("state: check: not loaded: %s\n", why);
        game_resume();
        return;
    }
    after = pause_memory_hash(&bytes1);
    t1 = guest_ns();
    game_resume();
    remove(path);
    if (before == after && bytes0 == bytes1 && t0 == t1)
        LOG("state: check: guest memory (%llu MB, hash %016llx) and guest time (%.3f s) came back the same\n",
            (unsigned long long)(bytes0 >> 20), (unsigned long long)before, (double)t0 / 1e9);
    else
        WARN("state: check: guest memory or time came back different: %llu bytes hash %016llx at %.3f s before, %llu "
             "bytes hash %016llx at %.3f s after\n",
             (unsigned long long)bytes0, (unsigned long long)before, (double)t0 / 1e9, (unsigned long long)bytes1,
             (unsigned long long)after, (double)t1 / 1e9);
}
static void state_unattended(void) {
    static int saves, loads, checks;
    char slot[512], path[sizeof g_exedir + sizeof g_exename + 512], why[256];
    u64 at, ms = unattended_ms();
    if (row_get(g_settings.state_saves, saves, &at, slot, sizeof slot) && ms >= at) {
        saves++;
        row_path(path, sizeof path, slot);
        state_save(path, why, sizeof why);
    }
    if (row_get(g_settings.state_loads, loads, &at, slot, sizeof slot) && ms >= at) {
        loads++;
        row_path(path, sizeof path, slot);
        state_load(path, why, sizeof why);
    }
    { /* state_check: at, at, ... */
        const char* p = g_settings.state_checks;
        int i;
        for (i = 0; i < checks && *p; i++) p += strcspn(p, ",") + (p[strcspn(p, ",")] == ',');
        if (*p && strtoull(p, NULL, 10) <= ms) {
            checks++;
            state_roundtrip();
        }
    }
}

/* ============================================================ the player's: hotkeys and the menu */
/* a load the player asked for (loading_begin): when it began, the slot's words for its box, whether the box shows, and
   its thread's: ticking, told it is over, and gone */
static struct {
    struct {
        u64 began_ms;
        char slot[24];
        int shown, ticking;
        _Atomic int over, gone;
    } loading;
} g_state;
static int g_slot = 1;        /* the slot F7 and F8 use, 1 to state_slots */
static int g_ask, g_ask_slot; /* a save, load or delete asked for, done at the next pass */
static int g_menu_pause;      /* the save states' pages hold the game: 1 paused, -1 it didn't stop */

static void toast(const char* fmt, ...) {
    char text[OVERLAY_COLS_MAX + 1];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    ui_lock();
    overlay_state_toast(text, plat_ns());
    ui_unlock();
}
/* the slots the menu lists, read from their files' headers and thumbnails */
static void slots_list(void) {
    OverlaySlot list[OVERLAY_SLOTS_MAX];
    int n = g_settings.save_state_slots + 1, i;
    if (n > OVERLAY_SLOTS_MAX) n = OVERLAY_SLOTS_MAX;
    memset(list, 0, sizeof list);
    for (i = 0; i < n; i++) {
        char name[16], path[sizeof g_exedir + sizeof g_exename + 64], why[256];
        SnxStateHeader h;
        u8* thumb = NULL;
        snx_state_slot_name(name, sizeof name, i);
        state_path(path, sizeof path, name);
        if (snx_state_peek(path, &h, &thumb, why, sizeof why)) continue;
        snx_state_slot_when(list[i].when, sizeof list[i].when, &h);
        if (state_check(&h, why, sizeof why)) snprintf(list[i].why, sizeof list[i].why, "It can't load: %s.", why);
        if (thumb && h.thumb_w == SNX_UI_IMAGE_W && h.thumb_h == SNX_UI_IMAGE_H)
            list[i].thumb = thumb;
        else
            free(thumb);
    }
    ui_lock();
    overlay_slots_set(list, n);
    ui_unlock();
}
void state_ask(int op, int slot) {
    g_ask = op;
    g_ask_slot = slot < 0 ? g_slot : slot;
}
void state_slot_next(void) {
    char name[16], path[sizeof g_exedir + sizeof g_exename + 64], why[256], when[32];
    SnxStateHeader h;
    g_slot = g_slot % g_settings.save_state_slots + 1;
    snx_state_slot_name(name, sizeof name, g_slot);
    state_path(path, sizeof path, name);
    if (snx_state_peek(path, &h, NULL, why, sizeof why))
        toast("Slot %d: empty", g_slot);
    else {
        snx_state_slot_when(when, sizeof when, &h);
        toast("Slot %d: %s", g_slot, when);
    }
}
/* A load the player asked for (F8, the menu's Load) that takes long: a box over the game greyed out
   (overlay_loading) from SNX_WAIT_LOADING_MS on, shown by a thread of its own as this one is busy with the load,
   until it ends: then it goes with the state's first frame, or at once when the load failed, whose notification
   follows. The presses that came meanwhile are dropped, as they did nothing; the log says how long it took and
   whether the box showed */
static void loading_tick(void* unused) {
    (void)unused;
    while (!atomic_load_explicit(&g_state.loading.over, memory_order_acquire)) {
        if (!g_state.loading.shown && snx_loading_shows(g_state.loading.began_ms, plat_ns() / 1000000u)) {
            ui_lock();
            overlay_loading(g_state.loading.slot, plat_ns());
            ui_unlock();
            g_state.loading.shown = 1;
        }
        if (g_state.loading.shown && g_renderer->refresh) g_renderer->refresh();
        plat_sleep_ns(16000000);
    }
    atomic_store_explicit(&g_state.loading.gone, 1, memory_order_release);
}
static void loading_begin(const char* slot) {
    g_state.loading.began_ms = plat_ns() / 1000000u;
    g_state.loading.shown = 0;
    g_state.loading.ticking = 0;
    snprintf(g_state.loading.slot, sizeof g_state.loading.slot, "%s", slot);
    atomic_store_explicit(&g_state.loading.over, 0, memory_order_relaxed);
    atomic_store_explicit(&g_state.loading.gone, 0, memory_order_relaxed);
    if (!backend_window_shown()) return; /* nothing to show it in */
    if (plat_thread(loading_tick, NULL, 0)) {
        char why[256];
        WARN("state: no thread for the load's box (%s): the load shows none\n", snx_os_error(why, sizeof why));
        return;
    }
    g_state.loading.ticking = 1;
}
static void loading_over(int failed) {
    atomic_store_explicit(&g_state.loading.over, 1, memory_order_release);
    while (g_state.loading.ticking && !atomic_load_explicit(&g_state.loading.gone, memory_order_acquire))
        plat_sleep_ns(1000000);
    if (g_state.loading.shown) {
        ui_lock();
        if (failed)
            overlay_loading_end();
        else
            overlay_loading_done();
        ui_unlock();
    }
    backend_presses_drop();
    LOG("state: the load took %llu ms with the player waiting, %s\n",
        (unsigned long long)(plat_ns() / 1000000u - g_state.loading.began_ms),
        g_state.loading.shown ? "its box shown" : "too quick for its box");
}
/* what was asked, done, and said */
static void ask_do(int op, int slot) {
    char name[16], label[24], start[24], path[sizeof g_exedir + sizeof g_exename + 64], why[256];
    SnxStateHeader h;
    snx_state_slot_name(name, sizeof name, slot);
    snx_state_slot_label(label, sizeof label, slot, 0);
    snx_state_slot_label(start, sizeof start, slot, 1);
    state_path(path, sizeof path, name);
    if (op == STATE_SAVE) {
        int over = snx_is_file(path); /* a state there, replaced: said so, F7 asking nothing */
        if (!slot) return;            /* only a load saves there */
        if (state_save(path, why, sizeof why))
            toast("Not saved: %s", why);
        else {
            ui_lock();
            overlay_state_saved(label, over, plat_ns());
            ui_unlock();
        }
        return;
    }
    if (snx_state_peek(path, &h, NULL, why, sizeof why)) {
        toast("%s is empty", start);
        return;
    }
    if (op == STATE_DELETE) {
        if (remove(path))
            toast("%s couldn't be deleted", start);
        else {
            LOG("state: deleted %s\n", path);
            toast("Deleted %s", label);
        }
        return;
    }
    if (state_check(&h, why, sizeof why)) {
        toast("Not loaded: %s", why);
        WARN("state: %s wasn't loaded: %s\n", path, why);
        return;
    }
    loading_begin(start);
    /* the game as it was, kept to go back to: a load of the auto slot itself keeps that one */
    if (g_settings.save_state_backup && slot) {
        char back[sizeof path], bwhy[256];
        state_path(back, sizeof back, "auto");
        if (state_save(back, bwhy, sizeof bwhy)) WARN("state: no auto slot before the load: %s\n", bwhy);
    }
    const int failed = state_load(path, why, sizeof why);
    loading_over(failed);
    if (failed)
        toast("Not loaded: %s", why);
    else
        toast("Loaded %s", label);
}
void state_poll(void) {
    int want = overlay_states_shown(), op = g_ask;
    state_unattended();
    /* the save states' pages hold the game while they show: their thumbnails are what the player sees */
    if (want && !g_menu_pause)
        g_menu_pause = game_pause() ? -1 : 1;
    else if (!want && g_menu_pause) {
        if (g_menu_pause > 0) game_resume();
        g_menu_pause = 0;
    }
    if (op) {
        g_ask = 0;
        ask_do(op, g_ask_slot);
    }
    if (want && (op || overlay_states_stale())) slots_list();
}
