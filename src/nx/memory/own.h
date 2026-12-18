/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Guest memory the GPU holds (own.c, docs/layers/gpu/ownership.md): what a GPU engine wrote stays in its GPU copy, and the
   guest's own pages under it are trapped, so a CPU access lands the copy first */
#ifndef SNX_MEMORY_OWN_H
#define SNX_MEMORY_OWN_H
#include "common/cpu/aarch64/cpu.h"
#include "common/platform/thread.h"
#include <stdatomic.h>

/* guest bytes [addr, addr + size) whose contents are in the producer's resource res, from res_off on */
typedef struct {
    u64 addr, size;
    void* res;
    u64 res_off;
} OwnRange;

/* the producer's side (the renderer's): what owning, landing and letting go of a resource does */
typedef struct {
    /* the n ranges' contents from their resources written to dst[i] (host memory that isn't trapped), done when it
       returns: it waits for the GPU. Called with the producer's lock held (lock) and none of own.c's, on any thread.
       by is what asked for the landing (OWN_BY_*): a guest access says the CPU uses those bytes, the runtime's own
       access says nothing about the CPU */
    void (*land)(const OwnRange* r, u8* const* dst, u32 n, int by);
    void (*retain)(void* res);
    void (*release)(void* res); /* may take the producer's lock */
    /* the thread (plat_tid) holding the producer's lock, or 0: its fault on an owned page can't be answered (the
       landing needs that lock), and ends the process; one on a page no entry is on any more goes on */
    u32 (*busy_tid)(void);
    /* the producer's lock (the renderer's vk_lock), reentrant: a landing takes it before it marks its entries, and
       every own_begin and own_drop caller holds it */
    void (*lock)(void);
    void (*unlock)(void);
    /* the host pages [addr, addr + size) of a landing, whose bytes (size of them) are as it left them, read before
       the pages are let go of: the write tracking, which takes pages it watches again for written, can tell a later
       write from them. Called with the producer's lock held, or with no lock after a landing in two steps
       (land_start), and then it must not take the producer's lock. Optional */
    void (*landed)(u64 addr, u64 size, const u8* bytes);
    /* before a landing takes the producer's lock: writer(res) of each entry it would land (called under own.c's
       lock), and wait(the largest of them) with no lock held, which may wait for the GPU. The landing is done under
       the producer's lock as before, and finds that work done. Optional */
    u64 (*writer)(void* res);
    void (*wait)(u64 writer);
    /* a CPU access of a watched page [addr, addr + size) (own_watch): the producer publishes what it holds of those
       bytes over them now (own_begin), and the access then lands that. Called with the producer's lock held and no lock
       or mark of own.c's, on a thread that did not hold the producer's lock before. The watches left over the bytes
       after it go. Optional: without it, a watch only goes */
    void (*resolve)(u64 addr, u64 size);
    /* [addr, addr + size) of an own_drop, its owners cut with no landing: what the producer keeps of those bytes
       beside guest memory is stale. Called with the producer's lock held and none of own.c's. Optional */
    void (*dropped)(u64 addr, u64 size);
    /* a CPU access of pages [addr, addr + size) that owners are on: the producer publishes what it holds of those
       bytes that is newer than their owners (own_begin), and the access then lands that. A render target drawn
       again since its publish is such a holder: it is not published at each release (vk/surface.c's rt_watch).
       Called as resolve, once for a landing of owners, before any of them is marked. Optional */
    void (*refresh)(u64 addr, u64 size);
    /* a landing of the host pages [lo, hi), once it holds the producer's lock and before it looks for their entries:
       the producer publishes over them what it held back from them (a storage image the guest released, which nothing
       read since), so the landing finds those bytes. Called with the producer's lock held and none of own.c's.
       Optional */
    void (*claim)(u64 lo, u64 hi);
    /* A landing in two steps, so that the producer's lock is let go while the GPU copies. Optional, both or neither.
       land_start does what land does up to the wait for the copy, with the producer's lock held and none of own.c's,
       and gives a handle. NULL: it landed the ranges itself, as land does (an early copy had them, or a copy too big
       for one step), and the landing goes on with the producer's lock let go, as after land_end. land_end(handle)
       waits for the copy and puts the bytes in dst[], with no lock held. It never takes the producer's lock, because
       a thread that holds that lock can wait for this landing's marks */
    void* (*land_start)(const OwnRange* r, u8* const* dst, u32 n, int by);
    void (*land_end)(void* handle);
    /* a watch over the host pages [lo, hi) of a GPU's buffer (own_watch_in_place) goes with no landing: the producer has
       it go, by go(ctx), once, before it returns. The pages then read as written to plat_ww_scan, and nothing wrote
       them: the producer tells what a woken thread writes from that by their bytes, which it reads through bytes (lo's
       place in the buffer's view, never trapped) before go, while no thread can write them. Called with no lock of
       own.c's, on any thread, with the producer's lock or mem.c's held or not. Optional: without it the watch goes, and
       its pages read as written */
    void (*open)(u64 lo, u64 hi, const u8* bytes, void (*go)(void* ctx), void* ctx);
} OwnHooks;

/* 0 when the host can trap guest memory (plat_trap_init): own_begin can work from then on. -1: producers land their
   results in guest memory at their own fence */
int own_init(const OwnHooks* h);
/* [addr, addr + size) is res's from res_off on, from now on: older owners of those bytes let go of them. 0, or -1
   when the range can't be trapped (no traps, memory that isn't mapped or is mapped somewhere else too): the producer
   then lands it itself. The caller holds the producer's lock (the renderer's, which host memory changes take) */
int own_begin(u64 addr, u64 size, void* res, u64 res_off);
/* A watch over [addr, addr + size): its pages are trapped as an owner's, but no resource holds the bytes. The producer
   holds a result for them that it did not publish yet (a render target drawn since the last release). The first CPU
   access asks the producer for it (OwnHooks' resolve), and lands what it publishes. A watch holds no bytes: own_lookup
   and own_stage skip it, and its CPU bytes stay readable through the mirror (or, in place, a shadow of each page). It
   never cuts a real owner: it goes into the gaps between them, over older watches. A thread that held the producer's
   lock before it touched a watched page drops the watch and goes on with the CPU's bytes: it cannot wait for a publish.
   The watch's bytes are owed then (own_owed_take). 0, or -1 as own_begin. The caller holds the producer's lock */
int own_watch(u64 addr, u64 size);
/* own_watch over the pages of a GPU's buffer that guest memory moved into (mem_migrate), trapped where they are: a
   dma-buf of them keeps the same pages for the GPU, and the CPU's bytes read through the buffer's view (mem_ext_read).
   -1 when [addr, addr + size)'s pages are not all such pages */
int own_watch_in_place(u64 addr, u64 size);
/* Watched bytes whose watch a thread that held the producer's lock dropped with no publish: the producer watches them
   again before that thread lets go of its lock, so the next CPU access still asks it for its result. 1, with one
   owed span in [*addr, *addr + *size) taken from the list, or 0 when none is owed */
int own_owed_take(u64* addr, u64* size);
/* 1 when watches cover every byte of [addr, addr + size) */
int own_watched(u64 addr, u64 size);
/* 1 when owners and watches together cover every byte of [addr, addr + size), none of them being landed: every page
   of it is trapped, and own_watch there would arm nothing */
int own_covered(u64 addr, u64 size);
/* the watches over [addr, addr + size) go (clipped to it), and their pages open where no entry is left. Nothing lands.
   The caller holds the producer's lock */
void own_unwatch(u64 addr, u64 size);
/* 1 when an owner or a watch is on a host page of [addr, addr + size), or a landing in two steps that has not let go
   of its traps yet: the pages are trapped, and a direct read of them faults. own_lookup counts only owners, and only
   their bytes */
int own_trapped(u64 addr, u64 size);
/* the first byte of [addr, addr + size) on a host page that an owner or a watch is on (own_trapped), or addr + size
   when there is none */
u64 own_first_trapped(u64 addr, u64 size);
/* the owned parts of [addr, addr + size), in address order and clipped to it, into out: how many there are (more
   than max when they didn't all fit). With the producer's lock held, as the resources live while it is */
u32 own_lookup(u64 addr, u64 size, OwnRange* out, u32 max);
/* the changes that added owners so far: a cache of lookups that found no owner holds while the count stays */
extern _Atomic u64 g_own_adds;
u64 own_adds(void);
#define own_adds_fast() atomic_load_explicit(&g_own_adds, memory_order_acquire)
/* the CPU's bytes of [addr, addr + size) copied to dst without touching a trapped page (read through the pool's
   mirror), and its owned parts (clipped, in address order) in out, whose bytes in dst are left as they were: the
   caller copies them from their resources over dst there. How many owned parts there are; more than max when they didn't fit, and
   nothing was copied then. With the producer's lock held, as own_lookup */
u32 own_stage(u64 addr, u64 size, u8* dst, OwnRange* out, u32 max);
/* change detection over [addr, addr + size) without touching it: 1 when GPU-owned bytes are on its pages, which must
   then not be read (they are trapped), with the owners' identity (and the watches') mixed into *h (FNV-1a steps). A new owner changes
   it, and so does the CPU touching the bytes (which ends the ownership). 0, *h unchanged, when nothing is owned there */
int own_hash(u64 addr, u64 size, u64* h);
/* the CPU is about to touch [addr, addr + size): what the GPU holds of the pages it is on lands now, and they are the
   CPU's again. The runtime's own code calls it before it hands guest memory to the kernel (a system call fails on
   trapped pages) and on any thread that holds the producer's lock */
void own_acquire(u64 addr, u64 size);
/* [addr, addr + size)'s GPU contents don't matter any more (unmapped, or about to be overwritten whole): let go of
   without landing */
void own_drop(u64 addr, u64 size);
/* landings so far (each a wait for the GPU: the statistics count them), and whether own_init found traps */
u64 own_landings(void);
u64 own_gen(void); /* moves each time some pages become owned by the GPU: a holder of a read asks its own pages then */
/* the same by what asked for them: the runtime's own access (own_acquire, own_stage), a read of the game's CPU code
   that faulted on an owned page, or a write of it */
enum { OWN_BY_RUNTIME, OWN_BY_READ, OWN_BY_WRITE, OWN_BY_N };
void own_landings_by(u64 by[OWN_BY_N]);
/* for the statistics, by what asked: the bytes landed, and the nanoseconds of the wait for the GPU, of the producer's
   copy and of the copy into the trapped pages (own.c's g_own.by_bytes and the rest) */
/* own_begin's calls so far, the refusals of mem_own_prepare, their bytes, and those of more than 16 runs */
void own_begin_stats(u64* begins, u64* refused, u64* refused_bytes, u64* many_runs);
/* own_stage's looks so far at the entries (one under g_own.lk each) and at the pool (one under mem.c's lock each) */
void own_stage_stats(u64* looks, u64* pool_looks);
void own_land_times(u64 bytes[OWN_BY_N], u64 wait_ns[OWN_BY_N], u64 copy_ns[OWN_BY_N], u64 fill_ns[OWN_BY_N]);
/* by what asked: the landings whose result the GPU had done when they began (g_own.ready) */
void own_land_ready(u64 ready[OWN_BY_N]);
int own_traps(void);
u64 own_faults(void);
u64 own_land_bytes(void);
/* own.c's state. Other files read only nown (own_any) */
typedef struct {
    u64 lo, hi;  /* guest bytes */
    u64 pool;    /* the pool offset of lo; with in_place, lo's address in the view of the buffer */
    void* res;   /* the producer's copy, lo at res_off: NULL for a watch (own_watch) */
    u64 res_off;
    int landing; /* being landed by some thread: the others wait */
    int in_place; /* a watch over a GPU's buffer (own_watch_in_place) */
} Own;
/* The CPU's bytes of a trapped page, where there is no mirror to read them through: its bytes as they were when it was
   first armed with CPU bytes on it (an owner's edge page, or a watch's page). While the page is armed no CPU write can
   change them: a write lands it first. They go when it is let go. The bytes are slots of one slab, a page each, and an
   entry names its slot: a watch arms tens of pages at once, and an allocation for each page took a heap call per page
   and a page fault on Windows for each new one. A slot let go goes on the free list for the next. The slab moves when
   it grows, so its bytes are read under trap_lk only, and it goes when no shadow is left */
#define OWN_SHADOW_LEAF_SHIFT 10 /* a leaf of OwnState's shadow: the entries of 1024 pages */
/* A buffer kept for the next use: a fresh allocation of megabytes takes a page fault per page on Windows. Its users run
   one at a time under the producer's lock, but a test's may not: a second one at once gets an allocation of its own */
typedef struct {
    u8* p;
    u64 cap;
    _Atomic int busy; /* atomic */
} Scratch;
typedef struct {
    OwnHooks hooks;
    int traps;  /* own_init found traps */
    u64 page;   /* the host's page, which traps are armed in */
    u8* mirror; /* the pool's mirror, which landings write through; NULL where they land in place */
    _Atomic u64 lands; /* atomic: landings so far, for the statistics */
    char own_pad_lands[64];
    _Atomic u64 lands_by[3]; /* atomic: the same by what asked for them (OWN_BY_*) */
    char own_pad_lands_by[64];
    _Atomic u64 faults; /* atomic: the faults that landed */
    char own_pad_faults[64];
    _Atomic u64 land_bytes; /* atomic: the bytes landed */
    /* atomic: for the statistics, by what asked (OWN_BY_*), the bytes landed and the nanoseconds of the parts of a
       landing: the wait for the GPU's work on the entries (OwnHooks' wait), the producer's copy (land, or land_start
       to land_end), the copy of the bytes into the trapped pages (no mirror) */
    _Atomic u64 by_bytes[OWN_BY_N], wait_ns[OWN_BY_N], copy_ns[OWN_BY_N], fill_ns[OWN_BY_N];
    /* atomic: for the statistics, by what asked, the landings whose wait for the GPU took under OWN_READY_NS: the
       GPU had done the result already, so a lander that ran when it was done would have come first */
    _Atomic u64 ready[OWN_BY_N];
    /* atomic: for the statistics, own_begin's calls, those that mem_own_prepare refused and their bytes, and the ones
       of more runs of pool pages than own_begin keeps room for (own_runs) */
    _Atomic u64 begins, refused, refused_bytes, many_runs;
    /* atomic: for the statistics, own_stage's looks at the entries under lk and at the pool for a block's run */
    _Atomic u64 stage_looks, stage_pool_looks;
    PMutex lk;  /* the entries' lock */
    /* arming pages and the check that lets them go, one at a time: a page let go just as an entry lands on it stays
       trapped (taken before lk) */
    PMutex trap_lk;
    PCond cv; /* a landing's marks let go */
    Own* ent; /* the entries, sorted by lo, apart, under lk */
    _Atomic u32 nown; /* how many: changed under lk with atomic_store_explicit, and read without it (own_any) */
    u32 capown;
    /* The entries on each 64 KiB region of guest memory, changed with them under lk and read without it: the GPU
       thread reads guest memory through copy_runs, which asked under the lock whether any entry was on each run it
       read, and with storage buffers kept on the GPU there almost always is one somewhere. Those lock round trips were
       about 2% of the GPU thread in one game's underground scene. A count of 0 answers for the region without the
       lock; a reader racing an entry being made finds it or not, as one taking the lock first or second would. NULL:
       the lock always. With 4 MiB regions, a run of game-0f645a44's world took the lock in own_hash about 2,230 times
       a present, and 98% of those found no entry; with 64 KiB regions, 580 times. 2 M regions for the 128 GiB address
       space, 8 MiB */
    _Atomic u32* region;
    u64 nregion;
    /* The shadows by page, under trap_lk: leaves of 1 << OWN_SHADOW_LEAF_SHIFT pages, each entry a page's slot + 1 (0 for
       none), made on first use and kept, with the number of shadows in each leaf (shadow_n), so a drop skips the empty
       ones. A page's lookup, add and drop touch its own entry: one game keeps some 144,000 shadows, and a sorted array
       of them, merged at each add and moved at each drop, took about 2 ms of its GPU thread a frame */
    u32** shadow;
    u32* shadow_n;
    u64 shadow_leaves; /* the leaves shadow and shadow_n have room for: the address space's pages */
    u32 nshadow;
    u8* slab; /* nslot slots of page bytes */
    u32 nslot;
    u32 slot_top;   /* slots [0, slot_top) were handed out at least once */
    u32* slot_free; /* the free ones of those, nslot of room */
    u32 nfree;
    Scratch stage;       /* a landing's staging copy, in place */
    Scratch snap;        /* the pages own_watch and own_begin copy into shadows */
    Scratch held;        /* own_begin's and own_watch's: the pages an entry was on before theirs (arm_new) */
    _Atomic int said_unshadowed; /* atomic: a trapped page with no shadow was read as zero, and the log said so once */
#define OWN_OWED_MAX 8
    u64 owed[OWN_OWED_MAX][2]; /* the owed spans [lo, hi) (own_owed_take), under lk */
    _Atomic u32 nowed;         /* how many: changed under lk with atomic_store_explicit, and read without it */
    /* The host pages [lo, hi) of the landings that let go of the producer's lock while the GPU copies (land_start), under
       lk. No new owner or watch comes on them until that landing is done: in place, a landing opens and fills its pages,
       and an owner that came on one meanwhile would be opened with them */
#define OWN_INFLIGHT_MAX 32
    u64 inflight[OWN_INFLIGHT_MAX][2];
    _Atomic u32 ninflight;
    _Atomic u64 gen; /* moves each time pages become owned (cover_nl), under lk; read without it (own_gen) */
} OwnState;
extern OwnState g_own;
/* whether anything is owned: the common case's test, without a lock */
static inline int own_any(void) { return atomic_load_explicit(&g_own.nown, memory_order_acquire) != 0; }
/* whether a span is owed (own_owed_take): the test of each outermost vk_unlock, without a lock */
static inline int own_owed_any(void) { return atomic_load_explicit(&g_own.nowed, memory_order_acquire) != 0; }
static inline u64 own_gen_fast(void) { return atomic_load_explicit(&g_own.gen, memory_order_acquire); }

#endif
