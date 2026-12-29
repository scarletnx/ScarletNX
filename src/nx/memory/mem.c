/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors
   Ported from Eden (src/core/hle/kernel/k_address_space_info.cpp, k_page_table_base.cpp):
   SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
   SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
   SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project */
/* the guest address space: the host reservation every guest address is an offset into, its regions, and the list of
   memory blocks with the state, permission and attributes QueryMemory reports */
#include "nx/memory/mem.h"
#include "common/utilities/common.h"
#include "nx/memory/own.h"
#include "nx/gpu/gpu.h"
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/plat.h"
#include "nx/runtime/nce/nce.h"
#include "nx/runtime/nce/nce_host.h"
#include "nx/runtime/platform/tracy.h"
#include "snx_settings.h"
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

#define GIB  (1ull << 30)
#define PAGE 0x1000ull

/* The 39-bit layout of a 64-bit application without ASLR, as Eden's KPageTableBase::InitializeForProcess lays it out
   from k_address_space_info.cpp's sizes: code at 0x8000000, then the 64 GiB alias region, the 8 GiB heap region and
   the 2 GiB stack region. The address space (the ASLR region of GetInfo 12 and 13) ends where the host reservation
   does, AS_SIZE: the console's 512 GiB where the host gives that much. The kernel map region, 64 GiB on the console,
   is the 1 GiB the kernel's own pages (TLS) need. The alias region starts at 4 GiB, which leaves the code below it up
   to 3.9 GiB, as the end of the code isn't known yet when the layout is made */
#define LAYOUT39                                                                                                       \
    {0x8000000ull, AS_MAX,          0x1100000000ull, 8 * GIB,         0x100000000ull,                                  \
     64 * GIB,     0x1300000000ull, 2 * GIB,         0x1380000000ull, 0x13C0000000ull, 0}
MemLayout g_layout = LAYOUT39;
u64 g_as_size = AS_MAX;
u8* g_mem;
#if !(defined(__APPLE__) && TARGET_OS_IOS)
static
#endif
u8* g_mem_seg[MEM_SEG_COUNT];
#if !(defined(__APPLE__) && TARGET_OS_IOS)
static
#endif
u64 g_mem_rev[MEM_REV_COUNT];
#if !(defined(__APPLE__) && TARGET_OS_IOS)
static
#endif
int g_mem_seg_on;
_Atomic u64 g_heap_size, g_phys_mapped;
u64 g_heap_max, g_code_memory, g_main_stack_size;
u64 g_pool_size = 64 * GIB; /* sparse: only the pages in use take memory */

#if defined(SNX_TRACY)
/* Guest mappings as Tracy events; g_events is kept under g_mem_lk. */
typedef struct {
    u64 addr, size;
} GuestEvent;
typedef struct {
    GuestEvent* v;
    u32 n, cap;
} GuestEvents;
static GuestEvents g_events;

static void ev_reserve(u32 n) {
    GuestEvent* v;
    u32 cap;
    if (n <= g_events.cap) return;
    cap = g_events.cap ? g_events.cap : 32;
    while (cap < n) cap *= 2;
    v = (GuestEvent*)realloc(g_events.v, sizeof *v * (size_t)cap);
    if (!v) fatal("Out of memory for the guest memory events");
    g_events.v = v;
    g_events.cap = cap;
}
static void ev_add(u64 addr, u64 size) {
    u32 i;
    if (!size) return;
    ev_reserve(g_events.n + 1);
    for (i = 0; i < g_events.n && g_events.v[i].addr < addr; i++) {}
    memmove(&g_events.v[i + 1], &g_events.v[i], sizeof *g_events.v * (size_t)(g_events.n - i));
    g_events.v[i] = (GuestEvent){addr, size};
    g_events.n++;
    SNX_MEM_ALLOC((const void*)(uintptr_t)addr, size, "guest");
}
static void ev_remove(u64 addr, u64 size) {
    GuestEvent* old = g_events.v;
    GuestEvent* out;
    u32 n = g_events.n, i, m = 0;
    u64 end = addr + size;
    if (!n || !size) return;
    /* n + 2: the range can split one allocation on each side. */
    out = (GuestEvent*)malloc(sizeof *out * (size_t)(n + 2));
    if (!out) fatal("Out of memory for the guest memory events");
    for (i = 0; i < n; i++) {
        u64 a = old[i].addr, e = a + old[i].size;
        if (e <= addr || a >= end) {
            out[m++] = old[i];
            continue;
        }
        SNX_MEM_FREE((const void*)(uintptr_t)a, "guest");
        if (a < addr) {
            out[m++] = (GuestEvent){a, addr - a};
            SNX_MEM_ALLOC((const void*)(uintptr_t)a, addr - a, "guest");
        }
        if (e > end) {
            out[m++] = (GuestEvent){end, e - end};
            SNX_MEM_ALLOC((const void*)(uintptr_t)end, e - end, "guest");
        }
    }
    free(old);
    g_events.v = out;
    g_events.n = m;
    g_events.cap = n + 2;
}
#else
#define ev_add(addr, size)   ((void)0)
#define ev_remove(addr, size) ((void)0)
#endif

/* NCE on Android moves the whole layout up (mem_reserve_identity): mem_moved is how far, 0 elsewhere */
static u64 g_mem_moved;
u64 mem_moved(void) { return g_mem_moved; }
void mem_layout_move(u64 by) {
    g_layout.base += by;
    g_layout.end += by;
    g_layout.heap += by;
    g_layout.alias += by;
    g_layout.stack += by;
    g_layout.kern += by;
    g_layout.kern_end += by;
    g_as_size = g_layout.end;
    g_mem_moved += by;
}
/* a layout of fixed addresses, which a moved address space cannot take: the game was recompiled for NCE elsewhere */
static void layout_fixed(const char* which) {
    if (g_mem_moved)
        fatal("NCE: the game's address space is %s, and the guest's addresses start at %#llx here, where NCE "
              "moved them. Recompile the game on this device, which makes its code ahead of time",
              which, (unsigned long long)g_layout.base);
}

/* The 36-bit layout of a 64-bit application built before 2.0, the NPDM's address space type 1 (Eden's
   "AddressSpace64BitDeprecated", Ryujinx's of the same name, the bit_width 36 entries of their
   k_address_space_info): the console's 64 GiB, the code region at a fixed 128 MiB (no ASLR moves it), the stack
   region its bounds, a 6 GiB alias region and an 8 GiB heap region above it, and the kernel's pages in the last GiB.
   What the layout has to guarantee is that every address the game holds fits in 36 bits: the SDK marshals an IPC
   buffer descriptor's address into 4 bits above 32 and 22 above 36 and drops the rest, so an address of the 39-bit
   layout comes back to the runtime as that address's low 36 bits, which nothing was ever mapped at. One
   open world game's main stack, at 78 GiB above, came back as 12 GiB and its first RomFS read wrote the header there */
void mem_layout36(void) {
    layout_fixed("the 36-bit one, which lies below 64 GiB with its code at 128 MiB");
    g_layout.base = 0x8000000ull;
    g_layout.end = AS36;
    g_layout.alias = 2 * GIB;
    g_layout.alias_size = 6 * GIB;
    g_layout.heap = 8 * GIB;
    g_layout.heap_size = 8 * GIB;
    g_layout.stack = 0x8000000ull; /* the console's stack region is the code region's for these */
    g_layout.stack_size = 2 * GIB - 0x8000000ull;
    g_layout.kern = AS36 - GIB;
    g_layout.kern_end = AS36;
}

void mem_layout_large_heap(void) {
    u64 extra = 4 * GIB;
    /* The console's regions (layout_for, from AS_MAX up, the reservation ending past them) place the kernel region
       right after the stack, so it moves too. Smaller layouts keep it at the high end of the reservation, with free
       space between them for this extension where there is room. */
    int kern_follows = g_layout.kern == g_layout.stack + g_layout.stack_size;
    if (g_as_size < 32 * GIB || g_layout.heap_size != 8 * GIB ||
        (kern_follows ? g_layout.kern_end + extra > g_layout.end
                      : g_layout.stack + g_layout.stack_size + extra > g_layout.kern))
        return;
    g_layout.heap_size += extra;
    g_layout.stack += extra;
    if (kern_follows) {
        g_layout.kern += extra;
        g_layout.kern_end += extra;
    }
}

/* An Ounce program's alias region: 128 GiB where the 39-bit layout's is 64, as GetInfo 3 answers a native program on
   that console (GetInfo 28, the alias region's extra, is 0 there). The SDK's virtual address memory takes its regions
   from the alias region, GetInfo 2 and 3 less GetInfo 28, and one game reserves 60 GiB there twice, at its startup
   and again in its main, and frees neither: 64 GiB can't hold both. A Switch 1 program on the Ounce reports the 64 GiB.
   The heap, stack and kernel regions move up past it, all within the 512 GiB reservation */
void mem_layout_ounce_alias(void) {
    u64 extra = 64 * GIB;
    if (g_as_size < AS_TOP || g_layout.alias_size != 64 * GIB || g_layout.kern_end + extra > g_layout.end) return;
    g_layout.alias_size += extra;
    g_layout.heap += extra;
    g_layout.stack += extra;
    g_layout.kern += extra;
    g_layout.kern_end += extra;
}

/* The 32-bit layouts (Eden's 32-bit entries in k_address_space_info.cpp): the code region from 2 MiB to 1 GiB, which
   is the stack region too, then from 1 GiB the 1 GiB alias region and the 1 GiB heap region, or a 2 GiB heap region
   without an alias region. The kernel's pages go in the last GiB, above both */
void mem_layout32(unsigned aspace) {
    layout_fixed("a 32-bit one, which lies below 4 GiB");
    g_layout.base = AS32_CODE_BASE;
    g_layout.end = 4 * GIB;
    g_layout.stack = AS32_CODE_BASE;
    g_layout.stack_size = GIB - AS32_CODE_BASE;
    g_layout.alias = GIB;
    if (aspace == 2) {
        g_layout.alias_size = 0;
        g_layout.heap = GIB;
        g_layout.heap_size = 2 * GIB;
    } else {
        g_layout.alias_size = GIB;
        g_layout.heap = 2 * GIB;
        g_layout.heap_size = GIB;
    }
    g_layout.kern = 3 * GIB;
    g_layout.kern_end = 4 * GIB;
}

/* ============================================================ the block list */
/* The blocks cover [0, AS_END) in address order, each a run of pages with one state, permission and attribute set,
   and no two neighbours alike. Free pages have no host memory behind them (decommitted), every other block has, but
   the host commits whole host pages (g_host_page): one larger than the Switch's 4 KiB also commits the free guest
   pages beside a mapped one, which then read zero (commit_nl, decommit_nl).
   Everything here is under g_mem_lk; a change of host memory also holds the renderer's memory lock around it
   (g_gpu_mapping_begin, taken first), which may query the list itself */
static PMutex g_mem_lk = PMUTEX_INIT;
/* The context SNX_LOCK_MARK needs is the one g_pm_tracy_snx makes through pm_tracy_make (tracy.c). thread.c keeps it
   in the PMutex, behind its PmNamed wrapper whose first word is that profiler context; read it as pm_named does. Null
   until the lock is announced (or a client starts), so a mark is a no-op then. */
[[maybe_unused]] static SnxTracyLock* mem_lock_context(void) {
    void* named = atomic_load_explicit(&g_mem_lk.tracy, memory_order_acquire);
    return named ? *(SnxTracyLock**)named : NULL;
}
static u64 g_host_page = PAGE; /* plat_vm_page: set by mem_init, before other threads */
static MemBlock* g_blk;
static u32 g_nblk, g_capblk;
/* bumped under g_mem_lk before guest pages lose their host memory or turn free or inaccessible, and by mem_init:
   until it moves, a run mem_mapped_run found mapped stays mapped, so each thread keeps the runs it found, one per
   megabyte granule of the address they were found for (direct mapped). The GPU thread asks this of every buffer and
   page run it touches, about two million times a second in one game, across more blocks than a few kept runs held:
   with one run kept, or a handful searched, it took g_mem_lk and searched the blocks for most of them. 64 slots
   (granules 64 MB apart shared one) left 6% of the renderer thread's 3.4 million lookups a second in another game's
   open world to the lock, nearly all of them from a shared slot; 1024 slots (1 GB apart) left 1.2%. But 1024 made
   t_mem 16 KiB alone, past the 16 KiB of thread-local storage that each thread's stack gives (runtime_tls), so 256
   slots (256 MB apart) */
static _Atomic u64 g_unmap_gen = 1;
#define MEM_RUNS 512
#define MEM_RUN_SLOT(a) (((u32)((a) >> 20) * 2654435761u) >> 23)
/* this thread's state */
static _Thread_local struct {
    /* whether this thread holds g_mem_lk: a crash inside mem.c is reported by the thread that holds it, and the
       report's queries (mem_query) read the list without taking the lock again */
    int held;
    struct {
        u32 lo[MEM_RUNS], hi[MEM_RUNS];
        u64 hot_lo[4], hot_hi[4], gen;
        u32 hot_next;
    } runs;
} t_mem;
static void runs_stale_nl(void) { atomic_fetch_add_explicit(&g_unmap_gen, 1, memory_order_release); }
u64 mem_unmap_gen(void) { return atomic_load_explicit(&g_unmap_gen, memory_order_acquire); }
static void mem_lock(void) {
    pm_lock(&g_mem_lk);
    SNX_LOCK_MARK(mem_lock_context()); /* held here, every other thread's read or write waits */
    t_mem.held = 1;
}
static void mem_unlock(void) {
    t_mem.held = 0;
    pm_unlock(&g_mem_lk);
}
int mem_lock_held(void) { return t_mem.held; }

static void (*g_code_invalidate)(u64, u64); /* the runtime's JIT: what was compiled in the range is stale now */
void mem_set_code_invalidate(void (*fn)(u64, u64)) { g_code_invalidate = fn; }
/* no memory lock held: the hook takes the JIT's */
static void code_invalidate(u64 addr, u64 size) {
    if (g_code_invalidate) g_code_invalidate(addr, size);
}

/* the renderer's: host pages under guest memory [a, a + size) are other pages now, or none (its imports of guest memory,
   gpu/vk/uma.c, hold the old ones). Called under g_mem_lk */
static void (*_Atomic g_pages_replaced)(u64, u64);
void mem_set_pages_replaced(void (*fn)(u64, u64)) {
    atomic_store_explicit(&g_pages_replaced, fn, memory_order_release);
}
static void pages_replaced_nl(u64 a, u64 size) {
    void (*fn)(u64, u64) = atomic_load_explicit(&g_pages_replaced, memory_order_acquire);
    if (fn) fn(a, size);
}
/* the renderer's GPU memory under the heap (mem_set_placed): set once, as the device is made, before the game's
   threads */
static const MemPlaced* g_placed;
void mem_set_placed(const MemPlaced* p) { g_placed = p; }
static int placed_nl(u64 a, u64 size) { return g_placed && size && g_placed->held(a, size); }
/* the end of the window of MEM_PLACED bytes a is in, or end when sooner */
static u64 window_end(u64 a, u64 end) {
    u64 hi = (a | (MEM_PLACED - 1)) + 1;
    return hi < end && hi > a ? hi : end;
}
static u64 blk_end(const MemBlock* b) { return b->addr + b->size; }
/* b follows a: they join when alike, the pool's pages continuing from a's when they are the pool's */
static int blk_same(const MemBlock* a, const MemBlock* b) {
    return a->state == b->state && a->perm == b->perm && a->attr == b->attr && a->ipc == b->ipc && a->dev == b->dev &&
           (a->pool ? b->pool == a->pool + a->size : !b->pool);
}
static void blk_reserve_nl(u32 n) {
    MemBlock* b;
    u32 cap;
    if (g_nblk + n <= g_capblk) return;
    cap = g_capblk ? g_capblk * 2 : 256;
    while (cap < g_nblk + n) cap *= 2;
    b = (MemBlock*)realloc(g_blk, sizeof *b * (size_t)cap);
    if (!b) fatal("Out of memory for the guest memory map");
    g_blk = b;
    g_capblk = cap;
}
/* the block holding a (below AS_END) */
static u32 blk_index_nl(u64 a) {
    u32 lo = 0, hi = g_nblk - 1;
    while (lo < hi) {
        u32 mid = lo + (hi - lo + 1) / 2;
        if (g_blk[mid].addr <= a)
            lo = mid;
        else
            hi = mid - 1;
    }
    return lo;
}
/* a block boundary at a: the index of the block starting there, g_nblk at AS_END */
static u32 blk_split_nl(u64 a) {
    u32 i;
    if (a >= AS_END) return g_nblk;
    i = blk_index_nl(a);
    if (g_blk[i].addr == a) return i;
    blk_reserve_nl(1);
    memmove(&g_blk[i + 2], &g_blk[i + 1], sizeof *g_blk * (size_t)(g_nblk - i - 1));
    g_blk[i + 1] = g_blk[i];
    g_blk[i + 1].addr = a;
    if (g_blk[i].pool) g_blk[i + 1].pool += a - g_blk[i].addr;
    g_blk[i + 1].size = blk_end(&g_blk[i]) - a;
    g_blk[i].size = a - g_blk[i].addr;
    g_nblk++;
    return i + 1;
}
/* joins the equal neighbours among the blocks lo - 1 to hi */
static void blk_merge_nl(u32 lo, u32 hi) {
    u32 r, w;
    if (lo) lo--;
    if (hi >= g_nblk) hi = g_nblk - 1;
    w = lo;
    for (r = lo + 1; r <= hi; r++) {
        if (blk_same(&g_blk[w], &g_blk[r]))
            g_blk[w].size += g_blk[r].size;
        else
            g_blk[++w] = g_blk[r];
    }
    if (w == hi) return;
    memmove(&g_blk[w + 1], &g_blk[hi + 1], sizeof *g_blk * (size_t)(g_nblk - hi - 1));
    g_nblk -= hi - w;
}
/* what blk_change_nl does to each block of a range: its state and permission (when set_state), the attribute bits
   of attr_mask set to attr's, and (when set_pool) the pool pages from pool (plus 1, 0 for none) behind it */
typedef struct {
    int set_state, set_perm, set_pool;
    u32 state, perm, attr_mask, attr;
    u64 pool;
} Change;
static void aliases_stale_nl(void);
static void blk_change_nl(u64 a, u64 size, const Change* c) {
    u32 i = blk_split_nl(a), j = blk_split_nl(a + size), k;
    int pooled = c->set_pool && c->pool; /* pool pages behind an address change: views may come or go */
    if (c->set_state && (c->state == MS_FREE || c->state == MS_INACCESSIBLE)) runs_stale_nl();
    for (k = i; k < j; k++) {
        MemBlock* b = &g_blk[k];
        if (b->pool && (c->set_pool || (c->set_state && c->state == MS_FREE))) pooled = 1;
        if (c->set_pool) b->pool = c->pool ? c->pool + (b->addr - a) : 0;
        if (c->set_state) {
            b->state = c->state;
            if (c->state == MS_FREE) b->ipc = b->dev = 0, b->pool = 0;
        }
        if (c->set_perm) b->perm = c->perm;
        b->attr = (b->attr & ~c->attr_mask) | (c->attr & c->attr_mask);
    }
    if (pooled) aliases_stale_nl();
    blk_merge_nl(i, j);
}
static void blk_set_nl(u64 a, u64 size, u32 state, u32 perm, u32 attr) {
    Change c;
    c.set_state = c.set_perm = c.set_pool = 1;
    c.pool = 0;
    c.state = state;
    c.perm = perm;
    c.attr_mask = ~0u;
    c.attr = attr;
    blk_change_nl(a, size, &c);
}
/* every block of [a, a + size) is in state with perm and attr (ANY: whatever it is) */
#define ANY 0xFFFFFFFFu
static int range_is_nl(u64 a, u64 size, u32 state, u32 perm, u32 attr) {
    u64 end = a + size;
    u32 i = blk_index_nl(a);
    for (; i < g_nblk && g_blk[i].addr < end; i++) {
        const MemBlock* b = &g_blk[i];
        if (b->state != state || (perm != ANY && b->perm != perm) || (attr != ANY && b->attr != attr)) return 0;
    }
    return 1;
}
/* a state whose pages hold the guest's data: code and its aliases are the code's, I/O and the kernel's aren't the
   guest's */
static int data_state(u32 st) {
    return st != MS_FREE && st != MS_CODE && st != MS_ALIASCODE && st != MS_SHAREDCODE && st != MS_GENCODE &&
           st != MS_CODEOUT && st != MS_IO && st != MS_KERNEL && st != MS_INACCESSIBLE && st != MS_TLS;
}
/* [a, a + size) is all the guest's data on the reservation's own pages: not the pool's, which other mappings share, nor
   a placed window's, which are the renderer's memory already */
static int movable_nl(u64 a, u64 size) {
    u64 end = a + size;
    u32 i;
    if (!g_nblk || placed_nl(a, size)) return 0;
    for (i = blk_index_nl(a); i < g_nblk && g_blk[i].addr < end; i++)
        if (g_blk[i].pool || !data_state(g_blk[i].state)) return 0;
    return 1;
}
/* Guest memory whose pages are a buffer a GPU shares (mem_migrate): runs sorted and disjoint, under g_mem_lk */
typedef struct {
    u64 a, b;
    u8* view; /* the byte at a in a mapping of the buffer's pages (mem_ext_read), or NULL */
} ExtRun;
static struct {
    ExtRun* run;
    u32 n, cap;
} g_ext;
/* room for more runs: 0, or -1 */
static int ext_room_nl(u32 more) {
    u32 cap = g_ext.cap ? g_ext.cap : 16;
    ExtRun* v;
    while (cap < g_ext.n + more) cap *= 2;
    if (cap == g_ext.cap) return 0;
    v = (ExtRun*)realloc(g_ext.run, sizeof *v * (size_t)cap);
    if (!v) return -1;
    g_ext.run = v;
    g_ext.cap = cap;
    return 0;
}
/* whether a page of [a, b) is a buffer's */
static int ext_meets_nl(u64 a, u64 b) {
    for (u32 i = 0; i < g_ext.n; i++)
        if (g_ext.run[i].a < b && a < g_ext.run[i].b) return 1;
    return 0;
}
/* [a, b) isn't a buffer's any more: the runs over it cut around it */
static void ext_cut_nl(u64 a, u64 b) {
    for (u32 i = 0; i < g_ext.n; i++) {
        ExtRun r = g_ext.run[i];
        if (r.b <= a || b <= r.a) continue;
        if (r.a < a && b < r.b) { /* split in two */
            if (ext_room_nl(1)) fatal("Out of memory noting guest memory a GPU shares");
            memmove(&g_ext.run[i + 2], &g_ext.run[i + 1], sizeof *g_ext.run * (size_t)(g_ext.n - i - 1));
            g_ext.run[i] = (ExtRun){r.a, a, r.view};
            g_ext.run[i + 1] = (ExtRun){b, r.b, r.view ? r.view + (b - r.a) : NULL};
            g_ext.n++;
            return;
        }
        if (r.a < a)
            g_ext.run[i].b = a;
        else if (b < r.b) {
            g_ext.run[i].a = b;
            if (r.view) g_ext.run[i].view = r.view + (b - r.a);
        } else {
            memmove(&g_ext.run[i], &g_ext.run[i + 1], sizeof *g_ext.run * (size_t)(g_ext.n - i - 1));
            g_ext.n--;
            i--;
        }
    }
}
/* [a, a + size) decommitted: where its pages are a buffer's, fresh inaccessible ones are mapped over them instead, as
   decommitting shared pages keeps their bytes */
static void decommit_range_nl(u64 a, u64 size) {
    if (!g_mem_seg_on) {
        plat_vm_decommit(GP(a), size);
        return;
    }
    for (u64 at = a, end = a + size; at < end;) {
        u64 seg_end = (at & ~MEM_SEG_MASK) + MEM_SEG_SIZE;
        u64 hi = seg_end < end ? seg_end : end;
        plat_vm_decommit(GP(at), hi - at);
        at = hi;
    }
}
static void give_back_nl(u64 a, u64 size) {
    u64 end = a + size, at = a;
    for (u32 i = 0; i < g_ext.n && at < end; i++) {
        u64 lo = g_ext.run[i].a > at ? g_ext.run[i].a : at, hi = g_ext.run[i].b < end ? g_ext.run[i].b : end;
        if (lo >= hi) continue;
        if (lo > at) decommit_range_nl(at, lo - at);
        if (plat_alias_unmap(GP(lo), hi - lo))
            fatal("Could not give back %llu KiB of guest memory a GPU shared", (unsigned long long)((hi - lo) >> 10));
        at = hi;
    }
    if (at < end) decommit_range_nl(at, end - at);
    ext_cut_nl(a, end);
}
static int seg_ensure_nl(u64 a, u64 size);
/* host memory under [a, a + size): the host pages it touches committed, whole */
static int commit_nl(u64 a, u64 size) {
    u64 mask = g_host_page - 1, lo = a & ~mask, hi = (a + size + mask) & ~mask;
    if (!g_mem_seg_on) return plat_vm_commit(GP(lo), hi - lo);
    if (seg_ensure_nl(lo, hi - lo)) return -1;
    for (u64 at = lo; at < hi;) {
        u64 seg_end = (at & ~MEM_SEG_MASK) + MEM_SEG_SIZE;
        u64 slice_hi = seg_end < hi ? seg_end : hi;
        if (plat_vm_commit(GP(at), slice_hi - at)) return -1;
        at = slice_hi;
    }
    return 0;
}
static void decommit_nl(u64 a, u64 size);
/* the heap's and physical memory's: the renderer's GPU memory where it takes the window (mem_set_placed), host pages
   elsewhere. Nothing of it stays committed when it fails */
static int commit_heap_nl(u64 a, u64 size) {
    const MemPlaced* p = g_placed;
    u64 end = a + size, at = a;
    if (!p) return commit_nl(a, size);
    while (at < end) {
        u64 hi = window_end(at, end), wlo = at & ~(MEM_PLACED - 1);
        if ((ext_meets_nl(wlo, wlo + MEM_PLACED) || p->commit(at, hi - at)) && commit_nl(at, hi - at)) {
            if (at > a) decommit_nl(a, at - a);
            return -1;
        }
        at = hi;
    }
    return 0;
}
/* [a, a + size), free in the block list now, given back: the host pages left with no mapped guest page decommitted,
   and in a host page a neighbour still maps, the range's part zeroed, as fresh pages read when mapped again */
static void decommit_host_nl(u64 a, u64 size);
static void decommit_nl(u64 a, u64 size) {
    runs_stale_nl();
    pages_replaced_nl(a, size);
    own_drop(a, size);
    if (placed_nl(a, size)) { /* the renderer's windows go back to it, the rest as host pages */
        const MemPlaced* p = g_placed;
        for (u64 at = a, end = a + size, hi; at < end; at = hi) {
            hi = window_end(at, end);
            if (!p->decommit(at, hi - at)) decommit_host_nl(at, hi - at);
        }
        return;
    }
    decommit_host_nl(a, size);
}
static void decommit_host_nl(u64 a, u64 size) {
    u64 mask = g_host_page - 1, end = a + size, first = a & ~mask, last = (end - 1) & ~mask, edge[2];
    int i, n = 0;
    if (!((a | end) & mask)) { /* whole host pages, all of them free */
        give_back_nl(a, size);
        return;
    }
    edge[n++] = first;
    if (last != first) edge[n++] = last;
    for (i = 0; i < n; i++) {
        u64 lo = edge[i] > a ? edge[i] : a, hi = edge[i] + g_host_page < end ? edge[i] + g_host_page : end;
        if (range_is_nl(edge[i], g_host_page, MS_FREE, ANY, ANY))
            give_back_nl(edge[i], g_host_page);
        else {
            own_acquire(edge[i], g_host_page); /* a neighbour's bytes the GPU holds land before the page is written */
            memset(GP(lo), 0, (size_t)(hi - lo));
        }
    }
    if (last > first + g_host_page) give_back_nl(first + g_host_page, last - first - g_host_page);
}
/* [a, a + size) widened to whole pages, inside the address space [AS_BASE, AS_END) and not empty: 0 when it can't be */
static int page_range(u64* a, u64* size) {
    u64 lo = *a & ~(PAGE - 1), end;
    if (!*size || *a < AS_BASE || *a >= AS_END || *size > AS_END - *a) return 0;
    end = (*a + *size + PAGE - 1) & ~(PAGE - 1);
    *a = lo;
    *size = end - lo;
    return 1;
}
/* guest memory [a, a + size) (size ~0: any of it) is about to change. only: the change lands or drops GPU-owned
   memory on the host pages of the range alone (own_drop, own_acquire), and the renderer may then let it go on without
   its lock where it holds nothing there (GPU_MAPPING_GUEST_ONLY) */
static void mapping_begin(u64 a, u64 size, int only) {
    if (g_gpu_mapping_begin) g_gpu_mapping_begin(a, size, only ? GPU_MAPPING_GUEST_ONLY : GPU_MAPPING_GUEST);
}
static void mapping_end(void) {
    if (g_gpu_mapping_end) g_gpu_mapping_end();
}
/* the lowest address from lo, aligned, where size bytes fit below hi with guard free bytes on either side */
static u64 find_free_nl(u64 lo, u64 hi, u64 size, u64 align, u64 guard) {
    u32 i;
    if (!align) align = PAGE;
    if (hi > AS_END) hi = AS_END;
    if (lo >= hi || !size) return 0;
    for (i = blk_index_nl(lo); i < g_nblk && g_blk[i].addr < hi; i++) {
        const MemBlock* b = &g_blk[i];
        u64 a, end = blk_end(b);
        if (b->state != MS_FREE || b->size < size + 2 * guard) continue;
        a = b->addr + guard > lo ? b->addr + guard : lo;
        if (a > ~(align - 1)) break;
        a = (a + align - 1) & ~(align - 1);
        if (a < end && size + guard <= end - a && size <= hi - a) return a;
    }
    return 0;
}

/* ============================================================ pages with two addresses */
/* Guest ranges whose pool pages another guest range maps too (a view and its source, shared memory mapped twice),
   by address, each with its pool offset: a write through one of them is a write at every other (mem_alias_peers),
   which the renderer's write tracking, reading each address's own pages, doesn't see by itself. Built from the
   blocks under g_mem_lk when their pool pages moved since (g_alias.gen moves with each such change, g_alias.built is
   it at the last build). The grains of address space they are on (g_alias.at) answer without the lock for the rest:
   a game's views are its thread stacks, a few pages each */
typedef struct {
    u64 addr, size, off;
} AliasRange;
#define ALIAS_GRAIN  22 /* 4 MiB */
#define ALIAS_GRAINS (AS_TOP >> ALIAS_GRAIN)
/* the map: its ranges (r, room for cap) and what is read without the lock. All of it written under g_mem_lk, when a
   mapping changes and at the next query's rebuild, so its atomics share a cache line */
static struct {
    AliasRange* r;
    u32 cap;
    _Atomic u32 n;                     /* atomic: the last build's ranges */
    _Atomic u64 gen;                   /* atomic: moves with every change of the pool pages behind an address */
    _Atomic u64 built;                 /* atomic: gen at the last build */
    _Atomic u64 at[ALIAS_GRAINS / 64]; /* atomic: a bit a grain, set where a range of the last build is */
} g_alias = {.gen = 1};
static void aliases_stale_nl(void) { atomic_fetch_add_explicit(&g_alias.gen, 1, memory_order_release); }
static int alias_by_off(const void* x, const void* y) {
    const AliasRange *a = (const AliasRange*)x, *b = (const AliasRange*)y;
    return a->off < b->off ? -1 : a->off > b->off;
}
static int alias_by_addr(const void* x, const void* y) {
    const AliasRange *a = (const AliasRange*)x, *b = (const AliasRange*)y;
    return a->addr < b->addr ? -1 : a->addr > b->addr;
}
/* the grains of [a, end) */
static void alias_grains(u64 a, u64 end, u64* g, u64* last) {
    *g = a >> ALIAS_GRAIN;
    *last = (end - 1) >> ALIAS_GRAIN;
    if (*last >= ALIAS_GRAINS) *last = ALIAS_GRAINS - 1;
}
/* g_alias from the blocks: every mapped run of pool pages, by offset, keeping those whose pages another run maps too
   (marked by the overlap's sweep), then by address, and their grains. A block is kept whole when any of its pages
   has two addresses. The release fence first: a reader that sees a grain this build changed sees g_alias.gen past
   g_alias.built too (alias_clear) */
static void aliases_build_nl(void) {
    u64 gen = atomic_load_explicit(&g_alias.gen, memory_order_acquire), g, last;
    u32 n = 0, i, j, k = 0;
    atomic_thread_fence(memory_order_release);
    for (i = 0; i < g_nblk; i++) n += g_blk[i].pool && g_blk[i].state != MS_FREE;
    if (n > g_alias.cap) {
        AliasRange* r = (AliasRange*)realloc(g_alias.r, sizeof *r * (size_t)n);
        if (!r) fatal("Out of memory for the alias pool's map of views (%u runs)", n);
        g_alias.r = r;
        g_alias.cap = n;
    }
    for (i = 0; i < atomic_load_explicit(&g_alias.n, memory_order_relaxed); i++) /* the last build's grains */
        for (alias_grains(g_alias.r[i].addr, g_alias.r[i].addr + g_alias.r[i].size, &g, &last); g <= last; g++)
            atomic_store_explicit(&g_alias.at[g >> 6], 0, memory_order_relaxed);
    n = 0;
    for (i = 0; i < g_nblk; i++)
        if (g_blk[i].pool && g_blk[i].state != MS_FREE)
            g_alias.r[n++] = (AliasRange){g_blk[i].addr, g_blk[i].size, g_blk[i].pool - 1};
    if (n) qsort(g_alias.r, n, sizeof *g_alias.r, alias_by_off);
    /* the size's top bit marks a run another one overlaps in the pool */
    for (i = 0; i < n; i++)
        for (j = i + 1; j < n && g_alias.r[j].off < g_alias.r[i].off + (g_alias.r[i].size & ~(1ull << 63)); j++) {
            g_alias.r[i].size |= 1ull << 63;
            g_alias.r[j].size |= 1ull << 63;
        }
    for (i = 0; i < n; i++)
        if (g_alias.r[i].size >> 63) {
            g_alias.r[k] = (AliasRange){g_alias.r[i].addr, g_alias.r[i].size & ~(1ull << 63), g_alias.r[i].off};
            for (alias_grains(g_alias.r[k].addr, g_alias.r[k].addr + g_alias.r[k].size, &g, &last); g <= last; g++)
                atomic_store_explicit(&g_alias.at[g >> 6],
                                      atomic_load_explicit(&g_alias.at[g >> 6], memory_order_relaxed) | 1ull
                                                                                                            << (g & 63),
                                      memory_order_relaxed);
            k++;
        }
    if (k) qsort(g_alias.r, k, sizeof *g_alias.r, alias_by_addr);
    atomic_store_explicit(&g_alias.n, k, memory_order_relaxed);
    atomic_store_explicit(&g_alias.built, gen, memory_order_release);
}
/* whether a page of [a, end) has another address too (a view's, its source's): g_alias built again first where the
   pool pages behind an address moved since, then searched by address, not a scan of every block for each block */
static int aliased_nl(u64 a, u64 end) {
    if (atomic_load_explicit(&g_alias.built, memory_order_relaxed) !=
        atomic_load_explicit(&g_alias.gen, memory_order_relaxed))
        aliases_build_nl();
    u32 lo = 0, hi = atomic_load_explicit(&g_alias.n, memory_order_relaxed);
    while (lo < hi) { /* the first aliased range ending past a */
        u32 mid = lo + (hi - lo) / 2;
        if (g_alias.r[mid].addr + g_alias.r[mid].size <= a)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < atomic_load_explicit(&g_alias.n, memory_order_relaxed) && g_alias.r[lo].addr < end;
}
/* whether no other address maps a page of [a, end), known without the lock: the last build is current, and none of
   its ranges is on the grains of [a, end). Read as a sequence lock: the build is checked current again after */
static int alias_clear(u64 a, u64 end) {
    u64 built = atomic_load_explicit(&g_alias.built, memory_order_acquire), g, last;
    if (built != atomic_load_explicit(&g_alias.gen, memory_order_acquire)) return 0;
    if (atomic_load_explicit(&g_alias.n, memory_order_relaxed))
        for (alias_grains(a, end, &g, &last); g <= last; g++) {
            u64 w = atomic_load_explicit(&g_alias.at[g >> 6], memory_order_relaxed);
            if (w >> (g & 63) & 1) return 0;
            if (!w) g |= 63; /* the word's other grains */
        }
    atomic_thread_fence(memory_order_acquire);
    return atomic_load_explicit(&g_alias.gen, memory_order_relaxed) == built;
}
int mem_alias_clear(u64 a, u64 size) { return size && a + size > a && alias_clear(a, a + size); }
int mem_alias_any(void) {
    return atomic_load_explicit(&g_alias.built, memory_order_acquire) !=
               atomic_load_explicit(&g_alias.gen, memory_order_acquire) ||
           atomic_load_explicit(&g_alias.n, memory_order_relaxed);
}
void mem_alias_peers(u64 a, u64 size, void (*fn)(void* user, u64 at, u64 n), void* user) {
    u64 end = a + size;
    u32 lo = 0, hi, i, j;
    int held = t_mem.held;
    if (!size || end < a || alias_clear(a, end)) return;
    if (!held) mem_lock();
    if (atomic_load_explicit(&g_alias.built, memory_order_relaxed) !=
        atomic_load_explicit(&g_alias.gen, memory_order_relaxed))
        aliases_build_nl();
    hi = atomic_load_explicit(&g_alias.n, memory_order_relaxed);
    while (lo < hi) { /* the first range ending past a */
        u32 mid = lo + (hi - lo) / 2;
        if (g_alias.r[mid].addr + g_alias.r[mid].size <= a)
            lo = mid + 1;
        else
            hi = mid;
    }
    for (i = lo; i < atomic_load_explicit(&g_alias.n, memory_order_relaxed) && g_alias.r[i].addr < end; i++) {
        const AliasRange* r = &g_alias.r[i];
        u64 at = r->addr > a ? r->addr : a, to = r->addr + r->size < end ? r->addr + r->size : end;
        u64 plo = r->off + (at - r->addr), phi = plo + (to - at);
        for (j = 0; j < atomic_load_explicit(&g_alias.n, memory_order_relaxed);
             j++) { /* every other range over those pool pages */
            const AliasRange* q = &g_alias.r[j];
            u64 olo = q->off > plo ? q->off : plo, ohi = q->off + q->size < phi ? q->off + q->size : phi;
            if (j == i || olo >= ohi) continue;
            fn(user, q->addr + (olo - q->off), ohi - olo);
        }
    }
    if (!held) mem_unlock();
}

/* ============================================================ the alias pool */
/* The pool's offsets in use (plat_alias_*), as runs in offset order with no two touching, under g_mem_lk. Shared
   memory owns its pages from its creation, a view's source from mem_alias_begin to mem_alias_end; a guest mapping of
   them (blocks with pool set) only borrows them, so unmapping one never frees pool pages */
typedef struct {
    u64 off, size;
} PoolRun;
static PoolRun* g_run;
static u32 g_nrun, g_caprun;
static int g_pool_on; /* plat_alias_init worked; set by mem_init, before other threads */

static void run_insert_nl(u32 i, u64 off, u64 size) {
    if (g_nrun == g_caprun) {
        u32 cap = g_caprun ? g_caprun * 2 : 64;
        PoolRun* r = (PoolRun*)realloc(g_run, sizeof *r * (size_t)cap);
        if (!r) fatal("Out of memory for the alias pool's map");
        g_run = r;
        g_caprun = cap;
    }
    memmove(&g_run[i + 1], &g_run[i], sizeof *g_run * (size_t)(g_nrun - i));
    g_run[i].off = off;
    g_run[i].size = size;
    g_nrun++;
}
static void run_remove_nl(u32 i) {
    memmove(&g_run[i], &g_run[i + 1], sizeof *g_run * (size_t)(g_nrun - i - 1));
    g_nrun--;
}
/* the lowest free offset with size bytes free: 0 with it in off, -1 when the pool is full */
static int pool_alloc_nl(u64 size, u64* off) {
    u64 at = 0;
    u32 i;
    for (i = 0; i < g_nrun && g_run[i].off - at < size; i++) at = g_run[i].off + g_run[i].size;
    if (at > g_pool_size || g_pool_size - at < size) return -1;
    *off = at;
    if (i && i < g_nrun && at + size == g_run[i].off) { /* fills the gap: one run with the next */
        g_run[i - 1].size += size + g_run[i].size;
        run_remove_nl(i);
    } else if (i) /* at is where the run before ends */
        g_run[i - 1].size += size;
    else if (i < g_nrun && at + size == g_run[i].off) {
        g_run[i].off = at;
        g_run[i].size += size;
    } else
        run_insert_nl(i, at, size);
    return 0;
}
/* gives back what pool_alloc_nl handed out (all or part of it); the pages read zero when handed out again */
static void pool_free_nl(u64 off, u64 size) {
    u64 end = off + size;
    u32 i;
    for (i = 0; i < g_nrun && g_run[i].off + g_run[i].size < end; i++) {
    }
    if (i == g_nrun || off < g_run[i].off) fatal("The alias pool freed pages it didn't hand out");
    if (off > g_run[i].off && end < g_run[i].off + g_run[i].size) {
        run_insert_nl(i + 1, end, g_run[i].off + g_run[i].size - end);
        g_run[i].size = off - g_run[i].off;
    } else if (off > g_run[i].off)
        g_run[i].size = off - g_run[i].off;
    else if (end < g_run[i].off + g_run[i].size) {
        g_run[i].size -= size;
        g_run[i].off = end;
    } else
        run_remove_nl(i);
    plat_alias_free(off, size);
}
u64 mem_pool_used(void) {
    u64 n = 0;
    u32 i;
    mem_lock();
    for (i = 0; i < g_nrun; i++) n += g_run[i].size;
    mem_unlock();
    return n;
}
/* the pool offset plus 1 of a when all of [a, a + size) is pool pages, in order; 0 when it isn't */
static u64 pool_run_nl(u64 a, u64 size) {
    u64 end = a + size, p;
    u32 i = blk_index_nl(a);
    if (!g_blk[i].pool) return 0;
    p = g_blk[i].pool + (a - g_blk[i].addr);
    for (i++; i < g_nblk && g_blk[i].addr < end; i++)
        if (g_blk[i].pool != p + (g_blk[i].addr - a)) return 0;
    return p;
}
static int any_pool_nl(u64 a, u64 size) {
    u64 end = a + size;
    u32 i;
    for (i = blk_index_nl(a); i < g_nblk && g_blk[i].addr < end; i++)
        if (g_blk[i].pool) return 1;
    return 0;
}
static void pool_set_nl(u64 a, u64 size, u64 pool) {
    Change c;
    c.set_state = c.set_perm = 0;
    c.set_pool = 1;
    c.state = c.perm = c.attr_mask = c.attr = 0;
    c.pool = pool;
    blk_change_nl(a, size, &c);
}
/* whatever is mapped in [a, a + size) goes: the pool's pages unmapped (they stay their owner's), the reservation's own
   decommitted, block by block with the guest's pages, else once the list is free there (decommit_nl) */
static void unmap_nl(u64 a, u64 size) {
    u64 end = a + size;
    u32 i;
    runs_stale_nl(); /* before the pages go, not with the state after them */
    pages_replaced_nl(a, size);
    own_drop(a, size); /* what the GPU held there goes with the mapping */
    for (i = blk_index_nl(a); i < g_nblk && g_blk[i].addr < end; i++) {
        const MemBlock* b = &g_blk[i];
        u64 lo = b->addr > a ? b->addr : a, hi = blk_end(b) < end ? blk_end(b) : end;
        if (b->state == MS_FREE) continue;
        if (b->pool) {
            if (plat_alias_unmap(GP(lo), hi - lo))
                fatal("Could not unmap %llu KiB of guest memory from the alias pool",
                      (unsigned long long)((hi - lo) >> 10));
        } else if (g_host_page == PAGE) {
            const MemPlaced* p = g_placed;
            if (!placed_nl(lo, hi - lo))
                give_back_nl(lo, hi - lo);
            else /* the renderer's windows go back to it */
                for (u64 at = lo, w; at < hi; at = w) {
                    w = window_end(at, hi);
                    if (!p->decommit(at, w - at)) give_back_nl(at, w - at);
                }
        }
    }
    blk_set_nl(a, size, MS_FREE, PERM_NONE, 0);
    if (g_host_page != PAGE) decommit_nl(a, size); /* no pool with larger pages (mem_init) */
}
/* [a, a + size) the reservation's own pages again: committed with the pool's contents from *off, or decommitted
   without off. Also what a failed MAP_FIXED needs, as it may have taken the old pages with it; a host that can't do
   even this leaves nothing to run on */
static void unpool_nl(u64 a, u64 size, const u64* off) {
    const char* step = NULL;
    runs_stale_nl();
    pages_replaced_nl(a, size);
    if (plat_alias_unmap(GP(a), size))
        step = "mapping the reservation's own pages there";
    else if (off && commit_nl(a, size))
        step = "making them writable";
    else if (off && plat_alias_read(*off, GP(a), size))
        step = "reading the pool's contents into them";
    if (!step) return;
    if (off)
        fatal(
            "Could not put %llu KiB of guest memory at %#llx back from offset %#llx of the alias pool: %s failed (%s)",
            (unsigned long long)(size >> 10), (unsigned long long)a, (unsigned long long)*off, step, strerror(errno));
    fatal("Could not put %llu KiB of guest memory at %#llx back from the alias pool: %s failed (%s)",
          (unsigned long long)(size >> 10), (unsigned long long)a, step, strerror(errno));
}
/* Moves mapped memory into the pool: its contents are copied there and the pool's pages mapped over it, so views of
   it can map them too. Memory that is pool pages already (a view of a view) stays as it is. Pool pages mapped here
   only (what an owner of GPU memory moved there, mem_own_prepare) move again with the rest, into one run, and their
   old pages are given back */
static int pool_mapped_elsewhere_nl(u64 off, u64 size, u64 a);
static int host_view_nl(u64 off, u64 size);
static int promote_nl(u64 a, u64 size) {
    u64 end = a + size, off;
    u32 i;
    /* the renderer's GPU memory stays where it is: views of it are copies, as without a pool */
    if (!g_pool_on || pool_run_nl(a, size) || placed_nl(a, size)) return 0;
    for (i = blk_index_nl(a); i < g_nblk && g_blk[i].addr < end; i++) {
        const MemBlock* b = &g_blk[i];
        u64 lo, hi, boff;
        if (b->state == MS_FREE) return MEM_BADSTATE;
        if (!b->pool) continue;
        lo = b->addr > a ? b->addr : a;
        hi = blk_end(b) < end ? blk_end(b) : end;
        boff = b->pool - 1 + (lo - b->addr);
        if (pool_mapped_elsewhere_nl(boff, hi - lo, lo) || host_view_nl(boff, hi - lo)) return MEM_BADSTATE;
    }
    /* the copy goes through the kernel, which can't wait on trapped pages: what the GPU holds there lands first (the
       caller holds the renderer's lock, which landing takes on this thread) */
    own_acquire(a, size);
    if (pool_alloc_nl(size, &off)) return MEM_NOMEM;
    if (plat_alias_write(off, GP(a), size)) {
        pool_free_nl(off, size);
        return MEM_NOMEM;
    }
    pages_replaced_nl(a, size); /* the pool's pages over the reservation's */
    ext_cut_nl(a, end);         /* and over a buffer's, or fresh ones when that fails */
    if (plat_alias_map(GP(a), off, size)) {
        unpool_nl(a, size, &off);
        pool_free_nl(off, size);
        return MEM_NOMEM;
    }
    for (i = blk_index_nl(a); i < g_nblk && g_blk[i].addr < end; i++) { /* the old pool pages, not mapped any more */
        const MemBlock* b = &g_blk[i];
        if (b->pool) {
            u64 lo = b->addr > a ? b->addr : a, hi = blk_end(b) < end ? blk_end(b) : end;
            pool_free_nl(b->pool - 1 + (lo - b->addr), hi - lo);
        }
    }
    pool_set_nl(a, size, off + 1);
    return 0;
}
/* promote_nl undone, once no other guest mapping of the pages is left: fresh pages of the reservation's own at a
   with the pool's contents, and the pool's pages freed. Memory that isn't the pool's stays as it is */
static void demote_nl(u64 a, u64 size) {
    u64 p = pool_run_nl(a, size), lo, hi;
    u32 i;
    if (!p) return;
    own_acquire(a, size); /* the pool's contents are read below, past any trap */
    lo = p - 1;
    hi = lo + size;
    for (i = 0; i < g_nblk; i++) {
        const MemBlock* b = &g_blk[i];
        /* a's own pages, in a block merged with a neighbour that is the source of another view: two stacks mapped
           one after the other get neighbouring pool pages and become one block, and keeping them here left pool
           pages in the heap that a later stack's view then overlapped (svcMapMemory failed, and nn::os aborted) */
        if (b->pool && b->addr + lo == a + (b->pool - 1)) continue;
        if (b->pool && (b->addr < a || blk_end(b) > a + size) && b->pool - 1 < hi && lo < b->pool - 1 + b->size)
            return; /* another mapping of them, or a block reaching past a's range (a view of part of a view) */
    }
    unpool_nl(a, size, &lo);
    pool_set_nl(a, size, 0);
    pool_free_nl(lo, size);
}
/* a view of src at free pages dst: the same pages when src is the pool's, a copy when it isn't */
static int alias_map_nl(u64 dst, u64 src, u64 size, u32 state, u32 perm) {
    u64 p;
    Change c;
    if (!range_is_nl(dst, size, MS_FREE, ANY, ANY)) return MEM_BADSTATE;
    own_acquire(src, size); /* owned memory has one mapping: what the GPU holds of src lands before it has two */
    p = pool_run_nl(src, size);
    if (p && plat_alias_map(GP(dst), p - 1, size)) {
        unpool_nl(dst, size, NULL);
        return MEM_NOMEM;
    }
    if (!p && placed_nl(src, size) && !g_placed->view(dst, src, size))
        ; /* the renderer's GPU memory, mapped at dst too */
    else if (!p) {
        if (commit_nl(dst, size)) return MEM_NOMEM;
        memcpy(GP(dst), GP(src), size);
    }
    c.set_state = c.set_perm = c.set_pool = 1;
    c.state = state;
    c.perm = perm;
    c.attr_mask = ~0u;
    c.attr = 0;
    c.pool = p;
    blk_change_nl(dst, size, &c);
    return 0;
}

/* The layout in size bytes of address space. From AS_MAX up, the console's regions, with the address space ending
   where the reservation does. Smaller: the alias and heap regions shrink, in the same order and below the stack, with
   the kernel's pages in the last GiB. The game finds the sizes it asks of GetInfo (the alias region 4 GiB to 32 GiB,
   the heap region 4 GiB to 8 GiB) */
static void layout_for(u64 size) {
    if (size >= AS_MAX) {
        static const MemLayout console = LAYOUT39;
        g_layout = console;
        g_layout.end = size;
        return;
    }
    g_layout.end = size;
    if (size >= 16 * GIB) {
        u64 alias = size >= 64 * GIB ? 32 * GIB : size >= 32 * GIB ? 16 * GIB : 4 * GIB;
        u64 heap = size >= 24 * GIB ? 8 * GIB : 4 * GIB;
        g_layout.alias = 4 * GIB;
        g_layout.alias_size = alias;
        g_layout.heap = g_layout.alias + alias;
        g_layout.heap_size = heap;
        g_layout.stack = g_layout.heap + heap;
        g_layout.stack_size = 2 * GIB;
        g_layout.kern = size - GIB;
    } else if (size >= 12 * GIB) {
        g_layout.alias = 4 * GIB;
        g_layout.alias_size = 2 * GIB;
        g_layout.heap = 6 * GIB;
        g_layout.heap_size = 4 * GIB;
        g_layout.stack = 10 * GIB;
        g_layout.stack_size = GIB;
        g_layout.kern = 11 * GIB;
    } else {
        /* under 12 GiB: no alias region (as a 32-bit layout without one), the heap region from 1 GiB, which leaves
           the code that room, then a 256 MiB stack and the kernel's 256 MiB */
        g_layout.alias = GIB;
        g_layout.alias_size = 0;
        g_layout.heap = GIB;
        g_layout.heap_size = size - GIB - GIB / 2;
        g_layout.stack = g_layout.heap + g_layout.heap_size;
        g_layout.stack_size = GIB / 4;
        g_layout.kern = size - GIB / 4;
    }
    g_layout.kern_end = size;
}
/* A game with a system resource size manages its address space itself (nn::os's VammManager): it takes the alias region
   the kernel reports and asks for 12 GiB of it, mapping pages in with svcMapPhysicalMemory as it grows. The console
   reports 64 GiB. Here the region is reported at that size and backed as far as the address space reaches: a game that
   maps past that is refused, and it has no more memory than the app is allowed in any case. Under 12 GiB the heap
   region (which that game never sets) shrinks to make the room, the alias region taking all that is left above the code */
static void seg_init_flat(void) {
    u32 i;
    g_mem_seg_on = 0;
    for (i = 0; i < MEM_SEG_COUNT; i++) g_mem_seg[i] = g_mem;
    for (i = 0; i < MEM_REV_COUNT; i++) g_mem_rev[i] = (u64)i << MEM_SEG_SHIFT;
}
static void seg_init_vamm(void) {
    u32 s, alias_lo = (u32)(g_layout.alias >> MEM_SEG_SHIFT), heap_lo = (u32)(g_layout.heap >> MEM_SEG_SHIFT);
    u32 total = (u32)(g_as_size >> MEM_SEG_SHIFT);
    g_mem_seg_on = 1;
    for (s = 0; s < MEM_SEG_COUNT; s++) {
        if (s < alias_lo || (s >= heap_lo && s < total))
            g_mem_seg[s] = g_mem;
        else
            g_mem_seg[s] = (u8*)(uintptr_t)(0ull - ((u64)s << MEM_SEG_SHIFT));
    }
    for (s = 0; s < MEM_REV_COUNT; s++) {
        if (s < alias_lo || (s >= heap_lo && s < total))
            g_mem_rev[s] = (u64)s << MEM_SEG_SHIFT;
        else
            g_mem_rev[s] = ~0ull;
    }
}
static u32 seg_host_of_nl(u32 s) {
    uintptr_t off = (uintptr_t)g_mem_seg[s] + ((u64)s << MEM_SEG_SHIFT) - (uintptr_t)g_mem;
    if ((u64)off >= g_as_size) return UINT32_MAX;
    return (u32)(off >> MEM_SEG_SHIFT);
}
static int seg_ensure_nl(u64 a, u64 size) {
    u32 first = (u32)(a >> MEM_SEG_SHIFT), last = (u32)((a + size - 1) >> MEM_SEG_SHIFT);
    u32 alias_lo = (u32)(g_layout.alias >> MEM_SEG_SHIFT), heap_lo = (u32)(g_layout.heap >> MEM_SEG_SHIFT);
    u32 s;
    for (s = first; s <= last; s++) {
        u32 h = UINT32_MAX, i;
        if (s >= MEM_SEG_COUNT) return -1;
        if (seg_host_of_nl(s) != UINT32_MAX) continue;
        if (s + 1 < MEM_SEG_COUNT) {
            u32 hn = seg_host_of_nl(s + 1);
            if (hn != UINT32_MAX && hn > alias_lo && g_mem_rev[hn - 1] == ~0ull) h = hn - 1;
        }
        if (h == UINT32_MAX && s > 0) {
            u32 hp = seg_host_of_nl(s - 1);
            if (hp != UINT32_MAX && hp + 1 < heap_lo && g_mem_rev[hp + 1] == ~0ull) h = hp + 1;
        }
        if (h == UINT32_MAX && s >= 32) {
            for (i = heap_lo; i > alias_lo; i--)
                if (g_mem_rev[i - 1] == ~0ull) {
                    h = i - 1;
                    break;
                }
        }
        if (h == UINT32_MAX) {
            for (i = alias_lo; i < heap_lo; i++)
                if (g_mem_rev[i] == ~0ull) {
                    h = i;
                    break;
                }
        }
        if (h == UINT32_MAX) return -1;
        g_mem_rev[h] = (u64)s << MEM_SEG_SHIFT;
        g_mem_seg[s] = (u8*)((uintptr_t)g_mem + ((u64)h << MEM_SEG_SHIFT) - ((u64)s << MEM_SEG_SHIFT));
    }
    return 0;
}
void mem_layout_vamm(void) {
    if (g_as_size >= 64 * GIB) return;
    g_layout.alias_virtual = 64 * GIB;
    if (g_as_size < 12 * GIB) {
        g_layout.alias = GIB;
        g_layout.kern = g_as_size - GIB / 4;
        g_layout.stack = g_layout.kern - GIB / 4;
        g_layout.stack_size = GIB / 4;
        g_layout.heap = g_layout.stack - GIB / 4;
        g_layout.heap_size = GIB / 4;
        g_layout.alias_size = g_layout.heap - g_layout.alias;
        g_layout.end = g_layout.alias + g_layout.alias_virtual;
        seg_init_vamm();
    }
}
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/vm_map.h>
/* The largest run of address space in the task that nothing maps, from its range (TASK_VM_INFO) and its regions
   (vm_region): what a reservation can be at most, whatever the system would say to a bigger one */
static u64 largest_hole(void) {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    vm_address_t at = 0;
    u64 lo = 0, hi = 0, end, best = 0, best_at = 0;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) == KERN_SUCCESS) {
        lo = info.min_address;
        hi = info.max_address;
    }
    end = lo;
    for (;;) {
        vm_size_t size = 0;
        vm_region_basic_info_data_64_t region;
        mach_msg_type_number_t n = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object;
        if (vm_region_64(mach_task_self(), &at, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&region, &n,
                         &object) != KERN_SUCCESS)
            break;
        {
            /* a run ends where the task's range does, not at a region past it */
            u64 stop = (u64)at < hi ? (u64)at : hi;
            if (stop > end && stop - end > best) best = stop - end, best_at = end;
        }
        end = (u64)at + size;
        at += size;
        if (end >= hi) break;
    }
    if (hi > end && hi - end > best) best = hi - end, best_at = end;
    LOG("memory: the task's address space is %#llx to %#llx, its largest free run %llu MiB at %#llx\n",
        (unsigned long long)lo, (unsigned long long)hi, (unsigned long long)(best >> 20), (unsigned long long)best_at);
    return best;
}
#else
/* elsewhere the reservation's own answer says whether a run that large is free */
static u64 largest_hole(void) { return UINT64_MAX; }
#endif
/* The largest of these the system gives is the guest's address space: the console's 512 GiB where it can, else a
   smaller layout (a kernel of 39 bits of address space, as a Raspberry Pi 4's, has less than that free; a process
   RLIMIT_AS holds to less; an iOS app without the extended virtual addressing entitlement). NCE's reservation takes
   them up to AS_MAX */
static const u64 tiers[] = {512 * GIB, 256 * GIB, 128 * GIB, 64 * GIB, 48 * GIB, 32 * GIB, 24 * GIB,
                            16 * GIB,  12 * GIB,  8 * GIB,   7 * GIB,  6 * GIB,  5 * GIB};
/* Windows makes the written-page tracking with the reservation (plat_vm_reserve), and a reservation without it leaves
   the caches comparing guest memory's contents: so every tier with it comes before any without. Elsewhere the tracking
   comes after the reservation (plat_vm_track), plat_vm_reserve_unwatched answers ENOSYS, and the first pass is all */
static u8* reserve_tiers(void) {
    u64 hole = largest_hole();
    for (int watched = 1; watched >= 0; watched--) {
        for (size_t i = 0; i < sizeof tiers / sizeof *tiers; ++i) {
            u8* p;
            if (tiers[i] > hole) {
                if (watched)
                    LOG("memory: %llu GiB of address space skipped: no free run that large\n",
                        (unsigned long long)(tiers[i] >> 30));
                continue;
            }
            p = watched ? plat_vm_reserve(tiers[i]) : plat_vm_reserve_unwatched(tiers[i]);
            if (!p) {
                if (!watched && errno == ENOSYS) return NULL;
                LOG("memory: %llu GiB of address space%s refused: %s\n", (unsigned long long)(tiers[i] >> 30),
                    watched ? "" : " without the write watch", strerror(errno));
                continue;
            }
            g_as_size = tiers[i];
            layout_for(tiers[i]);
            if (!watched)
                WARN("memory: %llu GiB of address space reserved without the write watch, as no tier from %llu GiB "
                     "down was given with it: the caches compare guest memory's contents to find what changed\n",
                     (unsigned long long)(tiers[i] >> 30), (unsigned long long)(tiers[0] >> 30));
            return p;
        }
    }
    return NULL;
}

/* NCE (runtime/nce/nce.h): the guest's code runs on the host's CPU, so the guest's addresses are the host's, and g_mem
   stays 0. The address space is reserved from the code region's base (each layout of a 64-bit game has it there),
   moved up by from or more. Linux: from is 0, the guest's own addresses: an executable that is position independent,
   and the libraries, lie far above them on a host with 39 bits of address space or more. Android: the app's process
   holds the low 4 GiB (ART's heap and boot image), so the whole layout moves to the first base from 64 GiB, in 2 MiB
   steps, where a tier is free, as Eden's host_memory.cpp takes its base above 36 bits. The tiers go up to the
   console's layout (AS_MAX), with its 64 GiB alias region, and the guest's addresses stay below AS_TOP, which the
   tables indexed by them are sized for: the console's layout fits from any base up to 384 GiB */
#define IDENTITY_LO   0x8000000ull
#define IDENTITY_STEP (2ull << 20)
static int g_mem_identity;
#if !defined(_WIN32)
int mem_reserve_identity(u64 from) {
    for (size_t i = 0; i < sizeof tiers / sizeof *tiers; ++i) {
        if (tiers[i] > AS_MAX || tiers[i] > AS_TOP - from) continue;
        for (u64 by = from; by <= AS_TOP - tiers[i]; by += IDENTITY_STEP) {
            if (plat_vm_reserve_at(by + IDENTITY_LO, tiers[i] - IDENTITY_LO)) {
                g_as_size = tiers[i];
                if (tiers[i] < AS_MAX) layout_for(tiers[i]);
                if (by) mem_layout_move(by);
                g_mem_identity = 1;
                LOG("memory: %llu GiB of address space reserved at the guest's own addresses, for NCE: the code region "
                    "from %#llx, the address space to %#llx\n",
                    (unsigned long long)(tiers[i] >> 30), (unsigned long long)AS_BASE, (unsigned long long)AS_END);
                return 1;
            }
            if (!from) break; /* the guest's own addresses, or none */
        }
    }
    WARN("memory: the guest's addresses from %#llx up are taken in the host's process (%s), so its code cannot run "
         "natively\n",
         (unsigned long long)(from + IDENTITY_LO), strerror(errno));
    return 0;
}
#endif
int mem_identity(void) { return g_mem_identity; }
void mem_place(const void* p, char* out, size_t size) {
    u64 a = (u64)(uintptr_t)p, lo, hi, game, origin; /* origin: where the console's address space would start */
    if (g_mem_identity)
        lo = IDENTITY_LO + g_mem_moved, hi = g_as_size, game = 0, origin = g_mem_moved;
    else if (g_mem)
        lo = game = origin = (u64)(uintptr_t)g_mem, hi = lo + g_as_size;
    else {
        snprintf(out, size, "%#llx: no address space is reserved for the game yet", (unsigned long long)a);
        return;
    }
    if (a < lo)
        snprintf(out, size, "%#llx lies below the game's address space, which starts at %#llx, by %#llx",
                 (unsigned long long)a, (unsigned long long)lo, (unsigned long long)(lo - a));
    else if (a >= hi && a - origin < AS_TOP) /* one the console's address space holds: the smaller layout's size */
        snprintf(out, size,
                 "%#llx lies past the end of the game's address space at %#llx, by %#llx: its layout holds %llu GiB, "
                 "the console's %llu",
                 (unsigned long long)a, (unsigned long long)hi, (unsigned long long)(a - hi),
                 (unsigned long long)((g_as_size - g_mem_moved) >> 30), (unsigned long long)(AS_TOP >> 30));
    else if (a >= hi) /* a host address no layout holds: the runtime's or a library's, not a game's */
        snprintf(out, size,
                 "%#llx lies past the end of the game's address space at %#llx, by %#llx, past the console's %llu GiB "
                 "too",
                 (unsigned long long)a, (unsigned long long)hi, (unsigned long long)(a - hi),
                 (unsigned long long)(AS_TOP >> 30));
    else
        snprintf(out, size, "%#llx lies in the game's address space, %#llx to %#llx: game address %#llx",
                 (unsigned long long)a, (unsigned long long)lo, (unsigned long long)hi, (unsigned long long)(a - game));
}
#if !defined(_WIN32)
/* plat_vm_foreign's own under NCE, where the guest's addresses are the host's: [a, b) within the runs of guest memory
   moved into a GPU's buffers (mem_migrate), whose files the maps name. Under the lock, which a crash report's thread
   may hold already (t_mem.held) */
static int foreign_own(u64 a, u64 b) {
    int held = t_mem.held;
    if (!held) mem_lock();
    for (u32 i = 0; i < g_ext.n && a < b; i++) /* sorted and disjoint: each one that holds a takes it to its end */
        if (g_ext.run[i].a <= a && a < g_ext.run[i].b) a = g_ext.run[i].b;
    if (!held) mem_unlock();
    return a >= b;
}
#endif
int mem_foreign(char* out, size_t size) {
#if !defined(_WIN32)
    if (g_mem_identity) return plat_vm_foreign(IDENTITY_LO + g_mem_moved, g_as_size, foreign_own, out, size);
#endif
    if (size) out[0] = 0;
    errno = ENOSYS;
    return -1;
}
/* where the written-page tracking starts (plat_vm_track): g_mem, or under NCE the code region's base */
static u8* tracked_base(void) { return g_mem_identity ? (u8*)(uintptr_t)(IDENTITY_LO + g_mem_moved) : g_mem; }
int mem_ww_probe(void (*cb)(u8* p, u64 size)) { return plat_ww_scan(tracked_base(), 4096, cb); }
int mem_reserved(void) { return g_mem || g_mem_identity; }

void mem_reserve(void) {
    if (mem_reserved()) return;
#if SNX_NCE_HOST
    if (nce_wanted() && mem_reserve_identity(SNX_NCE_MOVE_FROM)) return;
#endif
    g_mem = reserve_tiers();
    if (!g_mem) fatal("Could not reserve even 4 GiB of address space for the game's memory");
    seg_init_flat();
    if (g_as_size == AS_TOP)
        LOG("memory: %llu GiB of address space reserved, the console's\n", (unsigned long long)(g_as_size >> 30));
    else
        LOG("memory: %llu GiB of address space reserved, of the console's %llu: the game's address space ends "
            "there%s\n",
            (unsigned long long)(g_as_size >> 30), (unsigned long long)(AS_TOP >> 30),
            g_as_size < AS_MAX ? ", in a smaller layout" : "");
}

void mem_init(void) {
    pm_lock_announce(&g_mem_lk, "guest memory"); /* every thread's reads and writes of the game's memory */
    g_host_page = plat_vm_page();
    mem_reserve();
    /* the settings are read by now, which mem_reserve may have run before. NCE's reservation is the guest's own
       addresses, from the code region's base, which mem_layout_move moved up by g_mem_moved */
    plat_vm_track(tracked_base(), g_mem_identity ? g_as_size - IDENTITY_LO - g_mem_moved : g_as_size);
    mem_lock();
    blk_reserve_nl(1);
    memset(&g_blk[0], 0, sizeof *g_blk);
    g_blk[0].size = AS_END;
    g_nblk = 1;
    runs_stale_nl();
    aliases_stale_nl();
    mem_unlock();
    /* a view shares pages only at the same place in a host page as its source, which a game picking addresses in
       4 KiB steps leaves to chance with larger pages: they copy, as hosts without a pool do. Alias pool off asks for
       the copy path on a host that has a pool, as Windows runs it (tests, and a player's diagnosis) */
    g_pool_on = g_settings.alias_pool && g_host_page == PAGE && !plat_alias_init(g_pool_size);
    LOG("memory: %llu KiB host pages, %s\n", (unsigned long long)(g_host_page >> 10),
        g_pool_on ? "views share their source's pages (alias pool)" : "views are copies (no alias pool)");
}
/* the guest's pages in files (plat_vm_files), before the game commits any: not under NCE, whose reservation is the
   guest's own addresses and not g_mem's */
int mem_files_on(const char* dir) {
    int r;
    if (g_mem_identity || !g_mem) {
        errno = ENOTSUP;
        return -1;
    }
    mem_lock();
    r = g_nblk == 1 && g_blk[0].state == MS_FREE ? plat_vm_files(g_mem, g_as_size, dir) : (errno = EBUSY, -1);
    mem_unlock();
    return r;
}
int mem_files_room(const char* dir, u64 need, char* out, size_t size) {
    SnxU64 free_bytes = 0, total = 0;
    if (snx_disk_room(dir, &free_bytes, &total)) {
        snprintf(out, size, "the free space on the disk of %s could not be read: %s", dir, strerror(errno));
        return -1;
    }
    snprintf(out, size, "%llu MiB free on the disk of %s, %llu needed", (unsigned long long)(free_bytes >> 20), dir,
             (unsigned long long)(need >> 20));
    return free_bytes < need ? -1 : 0;
}

/* ============================================================ mapping */
int mem_map(u64 addr, u64 size, u32 state, u32 perm) {
    int r = 0;
    if (!page_range(&addr, &size)) return -1;
    mapping_begin(addr, size, 1);
    mem_lock();
    if (!range_is_nl(addr, size, MS_FREE, ANY, ANY))
        r = -1;
    else if (commit_nl(addr, size))
        r = -2;
    else {
        blk_set_nl(addr, size, state, perm, 0);
        ev_add(addr, size);
    }
    mem_unlock();
    mapping_end();
    return r;
}
/* whatever is mapped in the range goes, and reads as zero when mapped again */
int mem_unmap(u64 addr, u64 size) {
    if (!page_range(&addr, &size)) return -1;
    mapping_begin(addr, size, 1);
    mem_lock();
    unmap_nl(addr, size);
    ev_remove(addr, size);
    mem_unlock();
    mapping_end();
    code_invalidate(addr, size);
    gpu_mem_changed(addr, size);
    return 0;
}
/* the console reports everything from the end of the address space up as one inaccessible block */
void mem_query(u64 addr, MemBlock* out) {
    if (addr >= AS_END || !g_nblk) {
        memset(out, 0, sizeof *out);
        out->addr = AS_END;
        out->size = 0 - AS_END;
        out->state = MS_INACCESSIBLE;
        return;
    }
    if (t_mem.held) {
        *out = g_blk[blk_index_nl(addr)];
        return;
    }
    mem_lock();
    *out = g_blk[blk_index_nl(addr)];
    mem_unlock();
}
u64 mem_mapped_run(u64 addr, u64 size) {
    u64 end, lo, lim = addr, run, gen, cur_gen;
    u32 i;
    int mine = !t_mem.held; /* a crash report's queries come from the thread that holds the lock */
    if (!size) return 0;
    cur_gen = atomic_load_explicit(&g_unmap_gen, memory_order_acquire);
    i = MEM_RUN_SLOT(addr);
    if (cur_gen == t_mem.runs.gen) {
        for (u32 k = 0; k < 4; k++) {
            const u64 hlo = t_mem.runs.hot_lo[k], hhi = t_mem.runs.hot_hi[k];
            if (addr >= hlo && addr < hhi && size <= hhi - addr) return size;
        }
        u64 rlo = (u64)t_mem.runs.lo[i] << 12, rhi = (u64)t_mem.runs.hi[i] << 12;
        if (addr >= rlo && addr < rhi && size <= rhi - addr) {
            const u32 h = t_mem.runs.hot_next++ & 3u;
            t_mem.runs.hot_lo[h] = rlo;
            t_mem.runs.hot_hi[h] = rhi;
            return size;
        }
    }
    if (mine) mem_lock();
    gen = atomic_load_explicit(&g_unmap_gen, memory_order_relaxed);
    if (!g_nblk)
        run = size;
    else if (addr >= AS_END)
        run = 0;
    else {
        end = size < AS_END - addr ? addr + size : AS_END;
        /* the run kept goes on past the request over the mapped blocks after it (up to 512 MB more), where the next
           lookups of this granule usually land */
        u64 reach = end < AS_END - (512u << 20) ? end + (512u << 20) : AS_END;
        u32 b = blk_index_nl(addr);
        lo = g_blk[b].addr;
        for (; b < g_nblk && lim < reach; b++) {
            if (g_blk[b].state == MS_FREE || g_blk[b].state == MS_INACCESSIBLE) break;
            lim = blk_end(&g_blk[b]);
        }
        run = (lim < end ? lim : end) - addr;
        if (lim > addr) {
            if (t_mem.runs.gen != gen) { /* the runs kept are of an older generation */
                memset(&t_mem.runs, 0, sizeof t_mem.runs);
                t_mem.runs.gen = gen;
            }
            const u32 h = t_mem.runs.hot_next++ & 3u;
            t_mem.runs.hot_lo[h] = lo;
            t_mem.runs.hot_hi[h] = lim;
            if (!(lo & 0xFFFull) && !(lim & 0xFFFull) && lim <= (0xFFFFFFFFull << 12)) {
                t_mem.runs.lo[i] = (u32)(lo >> 12);
                t_mem.runs.hi[i] = (u32)(lim >> 12);
            }
        }
    }
    if (mine) mem_unlock();
    return run;
}
u64 mem_mapped_run_max(u64 addr, u64 min_size, u64 max_size) {
    if (!max_size) return 0;
    if (min_size > max_size) min_size = max_size;
    const u64 cur_gen = atomic_load_explicit(&g_unmap_gen, memory_order_acquire);
    if (cur_gen == t_mem.runs.gen) {
        for (u32 k = 0; k < 4; k++) {
            const u64 hlo = t_mem.runs.hot_lo[k], hhi = t_mem.runs.hot_hi[k];
            if (addr >= hlo && addr < hhi) {
                const u64 avail = hhi - addr;
                if (avail >= min_size) return avail < max_size ? avail : max_size;
            }
        }
        const u32 i = MEM_RUN_SLOT(addr);
        const u64 rlo = (u64)t_mem.runs.lo[i] << 12, rhi = (u64)t_mem.runs.hi[i] << 12;
        if (addr >= rlo && addr < rhi) {
            const u64 avail = rhi - addr;
            if (avail >= min_size) {
                const u32 h = t_mem.runs.hot_next++ & 3u;
                t_mem.runs.hot_lo[h] = rlo;
                t_mem.runs.hot_hi[h] = rhi;
                return avail < max_size ? avail : max_size;
            }
        }
    }
    const u64 r = mem_mapped_run(addr, min_size);
    if (r < min_size) return r;
    if (atomic_load_explicit(&g_unmap_gen, memory_order_relaxed) == t_mem.runs.gen) {
        const u32 last = (t_mem.runs.hot_next - 1u) & 3u;
        if (addr >= t_mem.runs.hot_lo[last] && addr < t_mem.runs.hot_hi[last]) {
            const u64 avail = t_mem.runs.hot_hi[last] - addr;
            return avail < max_size ? avail : max_size;
        }
    }
    return r;
}
int mem_user_mapped(u64 addr, u64 size) { return !size || mem_mapped_run(addr, size) == size; }
int mem_user_string(char* dst, u64 addr, u64 cap) {
    u64 i, n = mem_mapped_run(addr, cap);
    for (i = 0; i < n; i++)
        if (!(dst[i] = (char)*GP(addr + i))) return (int)(i + 1);
    return n < cap ? -1 : 0;
}
/* the state and permission of mapped memory (the loader's sections, ldr's code views, the memory SVCs) */
int mem_set_state(u64 addr, u64 size, u32 state, u32 perm) {
    int r = 0;
    Change c;
    if (!page_range(&addr, &size)) return -1;
    c.set_state = c.set_perm = 1;
    c.set_pool = 0;
    c.pool = 0;
    c.state = state;
    c.perm = perm;
    c.attr_mask = c.attr = 0;
    mem_lock();
    {
        u64 end = addr + size;
        u32 i;
        for (i = blk_index_nl(addr); i < g_nblk && g_blk[i].addr < end; i++)
            if (g_blk[i].state == MS_FREE) r = -1;
    }
    if (!r) blk_change_nl(addr, size, &c);
    mem_unlock();
    if (!r) code_invalidate(addr, size); /* the guest may write the range now and run it after */
    return r;
}
int mem_set_attr(u64 addr, u64 size, u32 mask, u32 attr) {
    Change c;
    if (!page_range(&addr, &size)) return -1;
    c.set_state = c.set_perm = c.set_pool = 0;
    c.state = c.perm = 0;
    c.pool = 0;
    c.attr_mask = mask;
    c.attr = attr;
    mem_lock();
    blk_change_nl(addr, size, &c);
    mem_unlock();
    return 0;
}
u64 mem_find_free(u64 lo, u64 hi, u64 size, u64 align) {
    u64 a;
    mem_lock();
    a = find_free_nl(lo, hi, size, align, 0);
    mem_unlock();
    return a;
}
/* The kernel's own pages (TLS), in the kernel map region, found and mapped in one hold of the lock with a free guard
   page on either side, so two allocations never share a page. Called with g_klock held, so it doesn't take the
   renderer's lock: nothing the renderer sees goes away, and no guest memory the GPU uses is ever here */
u64 kmem_alloc(u64 size, u32 state, u32 perm) {
    u64 a;
    size = (size + PAGE - 1) & ~(PAGE - 1);
    mem_lock();
    a = find_free_nl(KERN_BASE, KERN_END, size, PAGE, PAGE);
    if (a && !commit_nl(a, size)) {
        blk_set_nl(a, size, state, perm, 0);
        ev_add(a, size);
    } else {
        a = 0;
    }
    mem_unlock();
    if (!a) fatal("Out of guest memory for the kernel (%llu KiB)", (unsigned long long)(size >> 10));
    return a;
}

/* ============================================================ views and the pool's own pages */
/* whether a view of mapped memory shares its source's pages: the pool is on, so mem_alias_begin moved the source into
   it and mem_alias_map maps the same pages. Without the pool a view is a copy (mem_alias_unmap writes it back) */
int mem_pool_active(void) { return g_pool_on; }
/* All under the renderer's lock and g_mem_lk, as every change of host memory. A promotion or demotion copies the
   source while it is mapped again: a guest thread writing it meanwhile loses the write, as it would race the lock the
   caller is about to take on the console. The renderer is told of every range whose pages changed underneath */
int mem_alias_begin(u64 src, u64 size) {
    int r;
    if (!page_range(&src, &size)) return MEM_BADSTATE;
    mapping_begin(src, size, 0);
    own_acquire(src, size); /* owned memory has one mapping: what the GPU holds of src lands before views come */
    mem_lock();
    r = promote_nl(src, size);
    mem_unlock();
    mapping_end();
    if (!r) gpu_mem_changed(src, size);
    return r;
}
void mem_alias_end(u64 src, u64 size) {
    if (!page_range(&src, &size)) return;
    mapping_begin(src, size, 0);
    mem_lock();
    demote_nl(src, size);
    mem_unlock();
    mapping_end();
    gpu_mem_changed(src, size);
}
int mem_alias_map(u64 dst, u64 src, u64 size, u32 state, u32 perm) {
    int r;
    u64 n = size;
    if (!page_range(&dst, &size) || !page_range(&src, &n) || n != size) return MEM_BADSTATE;
    mapping_begin(dst, size, 0);
    mem_lock();
    r = alias_map_nl(dst, src, size, state, perm);
    mem_unlock();
    mapping_end();
    if (!r) gpu_mem_changed(dst, size);
    return r;
}
int mem_alias_unmap(u64 dst, u64 size, u64 back) {
    if (!page_range(&dst, &size) || (back && (back >= AS_END || size > AS_END - back))) return MEM_BADSTATE;
    mapping_begin(dst, size, 0);
    /* what the GPU holds of back lands before the copy writes it (an alias that is a copy leaves back mapped alone,
       so an engine may own it), with the producer's lock held but not mem.c's */
    if (back) own_acquire(back, size);
    if (back && !g_pool_on) own_acquire(dst, size); /* a copy's bytes, read below: the view may be owned too */
    mem_lock();
    if (back && !any_pool_nl(dst, size) && !placed_nl(dst, size)) memcpy(GP(back), GP(dst), size); /* a copy's */
    unmap_nl(dst, size);
    mem_unlock();
    mapping_end();
    code_invalidate(dst, size);
    if (back) code_invalidate(back, size); /* the write back may have changed the pages it went to */
    gpu_mem_changed(dst, size);
    return 0;
}
/* the pool's pages a service also maps outside the reservation (mem_pool_host): never GPU-owned, as the service's
   view of them can't be trapped. Runs of offsets as g_run's, under g_mem_lk */
static PoolRun* g_hostrun;
static u32 g_nhostrun, g_caphostrun;
static int host_view_nl(u64 off, u64 size) {
    u32 i;
    for (i = 0; i < g_nhostrun; i++)
        if (g_hostrun[i].off < off + size && off < g_hostrun[i].off + g_hostrun[i].size) return 1;
    return 0;
}
static void host_view_add_nl(u64 off, u64 size) {
    if (g_nhostrun == g_caphostrun) {
        u32 cap = g_caphostrun ? g_caphostrun * 2 : 16;
        PoolRun* r = (PoolRun*)realloc(g_hostrun, sizeof *r * (size_t)cap);
        if (!r) fatal("Out of memory for the alias pool's map");
        g_hostrun = r;
        g_caphostrun = cap;
    }
    g_hostrun[g_nhostrun].off = off;
    g_hostrun[g_nhostrun++].size = size;
}
static void host_view_remove_nl(u64 off) {
    u32 i;
    for (i = 0; i < g_nhostrun; i++)
        if (g_hostrun[i].off == off) {
            g_hostrun[i] = g_hostrun[--g_nhostrun];
            return;
        }
}
/* whether a guest mapping other than the one at a has any of the pool pages [off, off + size): a block mapping them
   with another translation from guest addresses to pool offsets than a's (off + x - a at x) */
static int pool_mapped_elsewhere_nl(u64 off, u64 size, u64 a) {
    u32 i;
    for (i = 0; i < g_nblk; i++) {
        const MemBlock* b = &g_blk[i];
        if (b->pool && b->pool - 1 < off + size && off < b->pool - 1 + b->size && b->pool - 1 - b->addr != off - a)
            return 1;
    }
    return 0;
}
int mem_own_prepare(u64 a, u64 size, MemPoolRun* runs, u32 max, u32* n) {
    u64 end = a + size, at;
    u32 i;
    int r = -1;
    *n = 0;
    if ((a | size) & (PAGE - 1) || !size || a < AS_BASE || end > AS_END) return -1;
    /* No pool (Windows, whose traps land in place: memory/own.c): the reservation's own pages of guest data, which no
       other address maps, as views are copies here. One run, its "pool offset" the address itself */
    if (!g_pool_on) {
        if (!max) return -1;
        mem_lock();
        if (movable_nl(a, size) && !ext_meets_nl(a, end)) {
            runs[0].addr = a;
            runs[0].size = size;
            runs[0].pool = a;
            *n = 1;
            r = 0;
        }
        mem_unlock();
        return r;
    }
    mem_lock();
    if (placed_nl(a, size)) goto out; /* the renderer's GPU memory isn't trapped: what it gets lands at once */
    /* pool pages of the range mapped here alone: a view of them at another address lands them first */
    if (aliased_nl(a, end)) goto out;
    for (i = blk_index_nl(a); i < g_nblk && g_blk[i].addr < end; i++) {
        const MemBlock* b = &g_blk[i];
        if (!data_state(b->state)) goto out;
        if (b->pool) {
            u64 lo = b->addr > a ? b->addr : a, hi = blk_end(b) < end ? blk_end(b) : end;
            u64 boff = b->pool - 1 + (lo - b->addr);
            if (host_view_nl(boff, hi - lo)) goto out;
        }
    }
    /* the parts that aren't pool pages yet moved there, each a run of its own: parts that are may be another owner's,
       trapped, and keep their pages. Writes to a part wait while it is copied (a neighbour's, on a page it shares) */
    for (at = a; at < end;) {
        u32 j = blk_index_nl(at);
        u64 lo = at, hi = at;
        if (g_blk[j].pool) {
            at = blk_end(&g_blk[j]) < end ? blk_end(&g_blk[j]) : end;
            continue;
        }
        while (hi < end && !g_blk[blk_index_nl(hi)].pool) {
            const MemBlock* b = &g_blk[blk_index_nl(hi)];
            hi = blk_end(b) < end ? blk_end(b) : end;
        }
        plat_freeze(GP(lo), hi - lo);
        r = promote_nl(lo, hi - lo);
        plat_thaw();
        if (r) {
            r = -1;
            goto out;
        }
        at = hi;
    }
    /* the runs of pool pages, in order: past max they are counted, not stored, so the caller can ask again with room
       for all of them */
    MemPoolRun last = {0};
    for (at = a; at < end;) {
        const MemBlock* b = &g_blk[blk_index_nl(at)];
        u64 hi = blk_end(b) < end ? blk_end(b) : end, off = b->pool - 1 + (at - b->addr);
        if (*n && last.addr + last.size == at && last.pool + last.size == off) {
            last.size += hi - at;
            if (*n <= max) runs[*n - 1].size = last.size;
        } else {
            last = (MemPoolRun){.addr = at, .size = hi - at, .pool = off};
            if (*n < max) runs[*n] = last;
            ++*n;
        }
        at = hi;
    }
    r = *n > max ? -1 : 0;
out:
    mem_unlock();
    return r;
}
/* the run of a GPU buffer's pages that holds guest address a, or g_ext.n (under the lock) */
static u32 ext_at_nl(u64 a) {
    u32 i = 0;
    while (i < g_ext.n && g_ext.run[i].b <= a) i++;
    return i < g_ext.n && g_ext.run[i].a <= a ? i : g_ext.n;
}
int mem_ext_runs(u64 a, u64 size, MemPoolRun* runs, u32 max, u32* n) {
    u64 end = a + size;
    int r = -1;
    *n = 0;
    if ((a | size) & (PAGE - 1) || !size || a < AS_BASE || end > AS_END) return -1;
    mem_lock();
    for (u32 i = blk_index_nl(a); i < g_nblk && g_blk[i].addr < end; i++)
        if (!data_state(g_blk[i].state) || g_blk[i].pool) goto out;
    /* the runs side by side, each with its view: a run without one has no place to read its CPU bytes from */
    for (u64 at = a; at < end;) {
        const u32 i = ext_at_nl(at);
        if (i == g_ext.n || !g_ext.run[i].view || *n == max) goto out;
        const u64 hi = g_ext.run[i].b < end ? g_ext.run[i].b : end;
        runs[*n] = (MemPoolRun){at, hi - at, (u64)(uintptr_t)(g_ext.run[i].view + (at - g_ext.run[i].a))};
        ++*n;
        at = hi;
    }
    r = 0;
out:
    if (r) *n = 0;
    mem_unlock();
    return r;
}
int mem_ext_is(u64 a, u64 size, const u8* view) {
    int r = 1;
    if (!size || !view || a + size < a) return 0;
    mem_lock();
    for (u64 at = a, end = a + size; at < end && r;) {
        const u32 i = ext_at_nl(at);
        r = i < g_ext.n && g_ext.run[i].view && g_ext.run[i].view + (at - g_ext.run[i].a) == view + (at - a);
        if (r) at = g_ext.run[i].b;
    }
    mem_unlock();
    return r;
}
int mem_ext_read(u64 a, void* dst, u64 size) {
    u8* d = (u8*)dst;
    int r = 0;
    if (!size || a + size < a) return -1;
    mem_lock();
    for (u64 at = a, end = a + size; at < end && !r;) {
        const u32 i = ext_at_nl(at);
        if (i == g_ext.n || !g_ext.run[i].view) {
            r = -1;
            break;
        }
        const u64 hi = g_ext.run[i].b < end ? g_ext.run[i].b : end;
        memcpy(d + (at - a), g_ext.run[i].view + (at - g_ext.run[i].a), (size_t)(hi - at));
        at = hi;
    }
    mem_unlock();
    return r;
}
/* what mem_migrate moves: the guest's data on the reservation's own pages, or on pool pages that this address alone
   maps. A GPU owner moves its pages into the pool to trap them (mem_own_prepare), and they stay there once it lets
   go: refused, they kept their memory from an import for good, and every read of them by the GPU was a copy. Not
   pool pages with a second address (a view, its source), a service's mapping outside the reservation
   (mem_pool_host), or shared memory's, whose pool pages are its object's, mapped again at its next map */
static int migratable_nl(u64 a, u64 size) {
    u64 end = a + size;
    if (!g_nblk || placed_nl(a, size) || (any_pool_nl(a, size) && aliased_nl(a, end))) return 0;
    for (u32 i = blk_index_nl(a); i < g_nblk && g_blk[i].addr < end; i++) {
        const MemBlock* b = &g_blk[i];
        if (!data_state(b->state)) return 0;
        if (b->pool) {
            u64 lo = b->addr > a ? b->addr : a, hi = blk_end(b) < end ? blk_end(b) : end;
            if (b->state == MS_SHARED || host_view_nl(b->pool - 1 + (lo - b->addr), hi - lo)) return 0;
        }
    }
    return 1;
}
/* what mem_migrate moves, with holes: the guest's data as migratable_nl takes it, between blocks that are free. A
   region is whole windows of 2 MiB (uma.c), and a window with a hole of unmapped pages in it was never moved: the
   storage buffers and windows in it were copied each time the GPU read them, about 1,200 lookups a present in one
   game's town. The free pages stay as they are, inaccessible, and the buffer's pages behind them unused.
   pool: a block of pool pages that another address maps too (a view's, its source's) stays where it is, a part of
   the region that the GPU's buffer takes from the pool's memfd (mem_region_parts); without it such a block refuses
   the range. In the same town, all of the windows the GPU read and could not have were refused for such pages alone.
   Its runs of data to move in *runs, *holes when a free block is among them. 0 when there is nothing to have, or a
   block of another kind */
static int aliased_block_nl(const MemBlock* b, u64 a, u64 end) {
    u64 lo = b->addr > a ? b->addr : a, hi = blk_end(b) < end ? blk_end(b) : end;
    return b->pool && aliased_nl(lo, hi);
}
static int migratable_holes_nl(u64 a, u64 size, int pool, u32* runs, int* holes) {
    u64 end = a + size;
    u32 n = 0;
    int in = 0, free_seen = 0, kept = 0;
    if (!g_nblk || placed_nl(a, size) || (!pool && any_pool_nl(a, size) && aliased_nl(a, end))) return 0;
    for (u32 i = blk_index_nl(a); i < g_nblk && g_blk[i].addr < end; i++) {
        const MemBlock* b = &g_blk[i];
        if (b->state == MS_FREE) {
            in = 0;
            free_seen = 1;
            continue;
        }
        if (!data_state(b->state)) return 0;
        if (b->pool) {
            u64 lo = b->addr > a ? b->addr : a, hi = blk_end(b) < end ? blk_end(b) : end;
            if (b->state == MS_SHARED || host_view_nl(b->pool - 1 + (lo - b->addr), hi - lo)) return 0;
            if (pool && aliased_block_nl(b, a, end)) {
                in = 0;
                kept = 1;
                continue;
            }
        }
        if (!in) n++;
        in = 1;
    }
    if (runs) *runs = n;
    if (holes) *holes = free_seen;
    return n != 0 || kept;
}
int mem_movable_holes(u64 a, u64 size, int pool, int* holes) {
    int r;
    if (!size || (a | size) & (g_host_page - 1) || a < AS_BASE || a + size > AS_END || a + size < a) return 0;
    mem_lock();
    r = migratable_holes_nl(a, size, pool, NULL, holes);
    mem_unlock();
    return r;
}
/* the parts of [a, a + size) side by side, as migratable_holes_nl with pool takes them: the pool's pages that stay
   (their offset plus 1), and the rest (0). -1 past max, with *n the count */
static int region_parts_nl(u64 a, u64 size, MemRegionPart* parts, u32 max, u32* n) {
    u64 end = a + size;
    *n = 0;
    for (u32 i = blk_index_nl(a); i < g_nblk && g_blk[i].addr < end; i++) {
        const MemBlock* b = &g_blk[i];
        u64 lo = b->addr > a ? b->addr : a, hi = blk_end(b) < end ? blk_end(b) : end;
        const u64 pool = aliased_block_nl(b, a, end) ? b->pool + (lo - b->addr) : 0;
        if (*n && *n <= max) {
            MemRegionPart* l = &parts[*n - 1];
            if (pool ? l->pool && l->pool + l->size == pool : !l->pool) {
                l->size += hi - lo;
                continue;
            }
        }
        if (*n < max) parts[*n] = (MemRegionPart){hi - lo, pool};
        ++*n;
    }
    return *n > max ? -1 : 0;
}
int mem_region_parts(u64 a, u64 size, MemRegionPart* parts, u32 max, u32* n) {
    int r = MEM_BADSTATE;
    *n = 0;
    if (!size || (a | size) & (g_host_page - 1) || a < AS_BASE || a + size > AS_END || a + size < a) return r;
    mem_lock();
    if (migratable_holes_nl(a, size, 1, NULL, NULL)) r = region_parts_nl(a, size, parts, max, n) ? MEM_NOMEM : 0;
    mem_unlock();
    return r;
}
int mem_movable(u64 a, u64 size) {
    int r;
    if (!size || (a | size) & (g_host_page - 1) || a < AS_BASE || a + size > AS_END || a + size < a) return 0;
    mem_lock();
    r = migratable_nl(a, size);
    mem_unlock();
    return r;
}
/* the pool pages of [a, a + size) given back, once other pages are mapped there: no other address maps them
   (migratable_nl), so nothing else holds their offsets */
static void pool_give_back_nl(u64 a, u64 size) {
    u64 end = a + size;
    int any = 0;
    for (u32 i = blk_index_nl(a); i < g_nblk && g_blk[i].addr < end; i++) {
        const MemBlock* b = &g_blk[i];
        if (!b->pool) continue;
        u64 lo = b->addr > a ? b->addr : a, hi = blk_end(b) < end ? blk_end(b) : end;
        pool_free_nl(b->pool - 1 + (lo - b->addr), hi - lo);
        any = 1;
    }
    if (any) pool_set_nl(a, size, 0);
}
/* [a, a + size) moves into fd's pages, each data run of it at its offset in the buffer (a hole of free pages stays as
   it is: migratable_holes_nl). With parts, the pool's pages there that another address maps stay too, and they must
   still be what mem_region_parts said. A run that can't move puts the ones before it back */
int mem_migrate(u64 a, u64 size, int fd, u8* view, const MemRegionPart* parts, u32 nparts) {
    u64 end = a + size;
    int r = 0, s;
    u32 nruns = 0, done = 0;
    u64(*runs)[2] = NULL;
    MemRegionPart* now = NULL;
    if (!size || (a | size) & (g_host_page - 1) || a < AS_BASE || end > AS_END || end < a) return MEM_BADSTATE;
    mem_lock();
    if (!migratable_holes_nl(a, size, parts != NULL, &nruns, NULL)) {
        r = MEM_BADSTATE;
        goto out;
    }
    if (parts) { /* the GPU's buffer has the pool's pages it was made with: they are the ones mapped here still */
        u32 n = 0;
        now = malloc(sizeof *now * nparts);
        if (!now) {
            r = MEM_NOMEM;
            goto out;
        }
        if (region_parts_nl(a, size, now, nparts, &n) || n != nparts || memcmp(now, parts, sizeof *now * nparts)) {
            r = MEM_BADSTATE;
            goto out;
        }
    }
    runs = malloc(sizeof *runs * (nruns ? nruns : 1));
    if (!runs || ext_room_nl(nruns + 1)) { /* a run cut in two, and these */
        r = MEM_NOMEM;
        goto out;
    }
    /* the runs first: giving their pool pages back changes the block list */
    u32 n = 0;
    for (u32 i = blk_index_nl(a); i < g_nblk && g_blk[i].addr < end; i++) {
        if (g_blk[i].state == MS_FREE || (parts && aliased_block_nl(&g_blk[i], a, end))) continue;
        u64 lo = g_blk[i].addr > a ? g_blk[i].addr : a, hi = blk_end(&g_blk[i]) < end ? blk_end(&g_blk[i]) : end;
        if (n && runs[n - 1][1] == lo)
            runs[n - 1][1] = hi;
        else
            runs[n][0] = lo, runs[n++][1] = hi;
    }
    for (; done < n; done++) {
        const u64 lo = runs[done][0], hi = runs[done][1];
        plat_freeze(GP(lo), hi - lo);
        s = plat_vm_share(GP(lo), fd, lo - a, hi - lo);
        plat_thaw();
        if (s == -2)
            fatal("Could not move %llu KiB of guest memory to a GPU's buffer", (unsigned long long)((hi - lo) >> 10));
        if (s == -3) pool_give_back_nl(lo, hi - lo); /* not moved, but on fresh pages of its own now */
        if (s) {
            r = MEM_NOMEM;
            break;
        }
        pool_give_back_nl(lo, hi - lo);
        ext_cut_nl(lo, hi); /* pages another buffer had are this one's now */
        u32 at;
        for (at = 0; at < g_ext.n && g_ext.run[at].a < lo; at++) {}
        memmove(&g_ext.run[at + 1], &g_ext.run[at], sizeof *g_ext.run * (size_t)(g_ext.n - at));
        g_ext.run[at] = (ExtRun){lo, hi, view ? view + (lo - a) : NULL};
        g_ext.n++;
    }
    for (u32 k = 0; r && k < done; k++) { /* the runs moved before the one that couldn't: back on pages of their own */
        const u64 lo = runs[k][0], hi = runs[k][1];
        plat_freeze(GP(lo), hi - lo);
        const int u = plat_vm_unshare(GP(lo), hi - lo);
        plat_thaw();
        if (u == -2)
            fatal("Could not move %llu KiB of guest memory back from a GPU's buffer", (unsigned long long)((hi - lo) >> 10));
        if (!u) ext_cut_nl(lo, hi);
    }
out:
    mem_unlock();
    free(runs);
    free(now);
    return r;
}
int mem_unmigrate(u64 a, u64 size, u64* moved) {
    u64 end = a + size, at = a, back = 0;
    int r = 0;
    mem_lock();
    for (;;) {
        u32 i = 0;
        while (i < g_ext.n && g_ext.run[i].b <= at) i++;
        if (i == g_ext.n || g_ext.run[i].a >= end) break;
        u64 lo = g_ext.run[i].a > at ? g_ext.run[i].a : at, hi = g_ext.run[i].b < end ? g_ext.run[i].b : end;
        /* the copy reads the pages, which a watch over them traps where they are (own_watch_in_place): a fault there
           waits for the trap thread, which can wait for the renderer's lock that the caller holds. What the GPU holds
           there lands first, as promote_nl's does (the caller publishes the targets pending there before:
           uma.c's imp_let_go) */
        own_acquire(lo, hi - lo);
        plat_freeze(GP(lo), hi - lo);
        int u = plat_vm_unshare(GP(lo), hi - lo);
        plat_thaw();
        if (u == -2)
            fatal("Could not move %llu KiB of guest memory back from a GPU's buffer",
                  (unsigned long long)((hi - lo) >> 10));
        if (u)
            r = MEM_NOMEM;
        else {
            ext_cut_nl(lo, hi);
            back += hi - lo;
        }
        at = hi;
    }
    mem_unlock();
    if (moved) *moved = back;
    return r;
}
int mem_pool_any(u64 a, u64 size) {
    int r;
    if (a >= AS_END) return 0;
    mem_lock();
    r = any_pool_nl(a, size);
    mem_unlock();
    return r;
}
u64 mem_pool_run(u64 a, u64 max, u64* off) {
    u64 n = 0;
    if (a >= AS_END || !max) return 0;
    if (max > AS_END - a) max = AS_END - a;
    mem_lock();
    u32 i = blk_index_nl(a);
    if (g_blk[i].pool) {
        *off = g_blk[i].pool - 1 + (a - g_blk[i].addr);
        for (; i < g_nblk && g_blk[i].addr < a + max && g_blk[i].pool; i++) {
            /* a block after a's: its pool pages must follow on from a's */
            if (g_blk[i].addr > a && g_blk[i].pool - 1 != *off + (g_blk[i].addr - a)) break;
            n = blk_end(&g_blk[i]) - a;
        }
        if (n > max) n = max;
    }
    mem_unlock();
    return n;
}
int mem_pool_offset(u64 a, u64* off) {
    int r = -1;
    u32 i;
    if (a >= AS_END) return -1;
    mem_lock();
    i = blk_index_nl(a);
    if (g_blk[i].pool) {
        *off = g_blk[i].pool - 1 + (a - g_blk[i].addr);
        r = 0;
    }
    mem_unlock();
    return r;
}
u8* mem_pool_host(u64 size, u64* off) {
    u8* p;
    int r;
    if (!g_pool_on || !size) return NULL;
    size = (size + PAGE - 1) & ~(PAGE - 1);
    mem_lock();
    r = pool_alloc_nl(size, off);
    mem_unlock();
    if (r) return NULL;
    p = plat_alias_host(*off, size);
    mem_lock();
    if (!p)
        pool_free_nl(*off, size);
    else
        host_view_add_nl(*off, size);
    mem_unlock();
    return p;
}
void mem_pool_host_free(u8* p, u64 off, u64 size) {
    size = (size + PAGE - 1) & ~(PAGE - 1);
    plat_alias_host_free(p, size);
    mem_lock();
    host_view_remove_nl(off);
    pool_free_nl(off, size);
    mem_unlock();
}
int mem_map_pool(u64 addr, u64 off, u64 size, u32 state, u32 perm) {
    int r = 0;
    if (!page_range(&addr, &size)) return MEM_BADSTATE;
    mapping_begin(addr, size, 0);
    mem_lock();
    if (!range_is_nl(addr, size, MS_FREE, ANY, ANY))
        r = MEM_BADSTATE;
    else if (plat_alias_map(GP(addr), off, size)) {
        unpool_nl(addr, size, NULL);
        r = MEM_NOMEM;
    } else {
        Change c;
        c.set_state = c.set_perm = c.set_pool = 1;
        c.state = state;
        c.perm = perm;
        c.attr_mask = ~0u;
        c.attr = 0;
        c.pool = off + 1;
        blk_change_nl(addr, size, &c);
        ev_add(addr, size);
    }
    mem_unlock();
    mapping_end();
    if (!r) gpu_mem_changed(addr, size);
    return r;
}
int mem_unmap_pool(u64 addr, u64 off, u64 size, u32 state) {
    int r = MEM_BADSTATE;
    if (!page_range(&addr, &size)) return r;
    mapping_begin(addr, size, 0);
    mem_lock();
    if (range_is_nl(addr, size, state, ANY, ANY) && pool_run_nl(addr, size) == off + 1) {
        unmap_nl(addr, size);
        ev_remove(addr, size);
        r = 0;
    }
    mem_unlock();
    mapping_end();
    if (!r) {
        code_invalidate(addr, size);
        gpu_mem_changed(addr, size);
    }
    return r;
}

/* ============================================================ the heap and physical memory */
/* SetHeapSize's mapping (the size checks are svc_mem.c's): growth charges only the new pages, against the budget the
   heap shares with physical memory, and fails without a change; shrinking needs every page that goes to be heap
   memory as SetHeapSize left it (normal, read-write, no attribute: not locked by ldr, a transfer memory or MapMemory) */
int mem_heap_set(u64 size, u64 budget) {
    u64 cur, lo = 0, n = 0;
    int r = 0;
    if (size == atomic_load_explicit(&g_heap_size, memory_order_acquire)) return 0;
    if (size > HEAP_SIZE) return MEM_NOMEM;
    mapping_begin(0, ~0ull, 0);
    mem_lock();
    cur = atomic_load_explicit(&g_heap_size, memory_order_relaxed);
    if (size > cur) {
        u64 a = HEAP_BASE + cur, grow = size - cur;
        if (size > budget || atomic_load_explicit(&g_phys_mapped, memory_order_relaxed) > budget - size)
            r = MEM_LIMIT;
        else if (!range_is_nl(a, grow, MS_FREE, ANY, ANY))
            r = MEM_BADSTATE;
        else if (commit_heap_nl(a, grow))
            r = MEM_NOMEM;
        else {
            blk_set_nl(a, grow, MS_NORMAL, PERM_RW, 0);
            ev_add(a, grow);
        }
    } else if (size < cur) {
        lo = HEAP_BASE + size;
        n = cur - size;
        if (!range_is_nl(lo, n, MS_NORMAL, PERM_RW, 0))
            r = MEM_BADSTATE;
        else {
            unmap_nl(lo, n);
            ev_remove(lo, n);
        }
    }
    if (!r) atomic_store_explicit(&g_heap_size, size, memory_order_release);
    mem_unlock();
    mapping_end();
    if (!r && n) gpu_mem_changed(lo, n);
    return r;
}
/* MapPhysicalMemory's mapping: the free pages of the range become normal memory, charged once against the budget; a
   page already mapped stays as it is. A host commit that fails undoes this call's earlier commits */
int mem_map_physical(u64 addr, u64 size, u64 budget) {
    u64 end = addr + size, add = 0, rolled = 0;
    u32 i;
    int r = 0;
    if (!size || addr >= AS_END || size > AS_END - addr) return MEM_BADSTATE;
    mapping_begin(addr, size, 1);
    mem_lock();
    for (i = blk_index_nl(addr); i < g_nblk && g_blk[i].addr < end; i++) {
        const MemBlock* b = &g_blk[i];
        u64 lo = b->addr > addr ? b->addr : addr, hi = blk_end(b) < end ? blk_end(b) : end;
        if (b->state == MS_FREE)
            add += hi - lo;
        else if (b->state != MS_NORMAL)
            r = MEM_BADSTATE;
    }
    if (!r && add &&
        (add > budget || atomic_load_explicit(&g_heap_size, memory_order_relaxed) > budget - add ||
         atomic_load_explicit(&g_phys_mapped, memory_order_relaxed) >
             budget - add - atomic_load_explicit(&g_heap_size, memory_order_relaxed)))
        r = MEM_LIMIT;
    if (!r && add) {
        u64 a = addr, done = addr;
        /* commit hole by hole, from the first; on a failure decommit the holes before it */
        while (a < end && !r) {
            u32 k = blk_index_nl(a);
            u64 hi = blk_end(&g_blk[k]) < end ? blk_end(&g_blk[k]) : end;
            if (g_blk[k].state == MS_FREE && commit_heap_nl(a, hi - a)) r = MEM_NOMEM;
            if (!r) done = hi;
            a = hi;
        }
        for (a = addr; a < done;) {
            u32 k = blk_index_nl(a);
            u64 hi = blk_end(&g_blk[k]) < done ? blk_end(&g_blk[k]) : done;
            if (g_blk[k].state == MS_FREE) {
                if (r) {
                    decommit_nl(a, hi - a);
                } else {
                    blk_set_nl(a, hi - a, MS_NORMAL, PERM_RW, 0);
                    ev_add(a, hi - a);
                }
            }
            a = hi;
        }
        if (!r)
            atomic_store_explicit(&g_phys_mapped, atomic_load_explicit(&g_phys_mapped, memory_order_relaxed) + add,
                                  memory_order_release);
        if (r && done > addr) rolled = done;
    }
    mem_unlock();
    mapping_end();
    if (rolled) gpu_mem_changed(addr, rolled - addr); /* the decommitted pages read as zero */
    return r;
}
/* UnmapPhysicalMemory's: every mapped page of the range must be unlocked normal memory (its permission may have
   changed); free pages in it are allowed. Nothing changes when one isn't */
int mem_unmap_physical(u64 addr, u64 size) {
    u64 end = addr + size, freed = 0;
    u32 i;
    int r = 0;
    if (!size || addr >= AS_END || size > AS_END - addr) return MEM_BADSTATE;
    mapping_begin(addr, size, 1);
    mem_lock();
    for (i = blk_index_nl(addr); i < g_nblk && g_blk[i].addr < end; i++) {
        const MemBlock* b = &g_blk[i];
        u64 lo = b->addr > addr ? b->addr : addr, hi = blk_end(b) < end ? blk_end(b) : end;
        u64 off = b->pool - 1 + lo - b->addr; /* lo's offset in the pool, read only for a block in it */
        if (b->state == MS_FREE) continue;
        /* GPU ownership promotes ordinary memory into the pool too. Only borrowed pages are aliases. */
        if (b->state != MS_NORMAL || b->attr ||
            (b->pool && (pool_mapped_elsewhere_nl(off, hi - lo, lo) || host_view_nl(off, hi - lo)))) {
            r = MEM_BADSTATE;
            break;
        }
    }
    if (!r) {
        own_drop(addr, size); /* Cancel pending GPU writes before releasing their backing pages. */
        for (i = blk_index_nl(addr); i < g_nblk && g_blk[i].addr < end; i++) {
            const MemBlock* b = &g_blk[i];
            u64 lo = b->addr > addr ? b->addr : addr, hi = blk_end(b) < end ? blk_end(b) : end;
            if (b->state != MS_FREE) freed += hi - lo;
            if (b->pool) pool_free_nl(b->pool - 1 + lo - b->addr, hi - lo);
        }
        unmap_nl(addr, size);
        ev_remove(addr, size);
        atomic_store_explicit(&g_phys_mapped,
                              freed < atomic_load_explicit(&g_phys_mapped, memory_order_relaxed)
                                  ? atomic_load_explicit(&g_phys_mapped, memory_order_relaxed) - freed
                                  : 0,
                              memory_order_release);
    }
    mem_unlock();
    mapping_end();
    if (!r && freed) {
        code_invalidate(addr, size);
        gpu_mem_changed(addr, size); /* the decommitted pages read as zero */
    }
    return r;
}

/* ============================================================ ldr:ro's code views */
/* the addresses kept for the code views whose caller names their base (mem_code_slots): none without one */
static struct {
    u64 lo, hi;
} g_code_slots;
void mem_code_slots(u64 lo, u64 hi) {
    mem_lock();
    g_code_slots.lo = lo;
    g_code_slots.hi = hi;
    mem_unlock();
}
/* a free range for a code view, with a free guard page on either side: anywhere in the address space outside the
   heap and alias regions (the console's CanContain for alias code), the kernel's pages and the addresses kept for the
   views that name their base, lowest first */
static u64 code_find_nl(u64 size) {
    u64 lo[4], hi[4], from = AS_BASE, a;
    int i, j, n = 0;
    lo[n] = HEAP_BASE, hi[n] = HEAP_BASE + HEAP_SIZE, n++;
    if (ALIAS_SIZE) lo[n] = ALIAS_BASE, hi[n] = ALIAS_BASE + ALIAS_SIZE, n++;
    lo[n] = KERN_BASE, hi[n] = KERN_END, n++;
    if (g_code_slots.hi > g_code_slots.lo) lo[n] = g_code_slots.lo, hi[n] = g_code_slots.hi, n++;
    for (i = 1; i < n; i++) /* in address order */
        for (j = i; j > 0 && lo[j] < lo[j - 1]; j--) {
            u64 l = lo[j], h = hi[j];
            lo[j] = lo[j - 1], hi[j] = hi[j - 1];
            lo[j - 1] = l, hi[j - 1] = h;
        }
    for (i = 0; i <= n; i++) {
        u64 to = i < n ? lo[i] : AS_END;
        if (to > from && (a = find_free_nl(from, to, size, PAGE, PAGE)) != 0) return a;
        if (i < n && hi[i] > from) from = hi[i];
    }
    return 0;
}
/* whether a code view of size bytes may go at base, an address its caller wants: free with a free guard page on either
   side, and outside the heap and alias regions and the kernel's pages, as the views code_find_nl places */
static int code_fits_nl(u64 base, u64 size) {
    u64 end = base + size;
    if ((base & (PAGE - 1)) || base < AS_BASE + PAGE || end < base || end > AS_END) return 0;
    if (base < HEAP_BASE + HEAP_SIZE && HEAP_BASE < end) return 0;
    if (ALIAS_SIZE && base < ALIAS_BASE + ALIAS_SIZE && ALIAS_BASE < end) return 0;
    if (base < KERN_END && KERN_BASE < end) return 0;
    return find_free_nl(base, end, size, PAGE, PAGE) == base;
}
/* heap memory a code view may copy: normal, read-write, no attribute, and neither IPC- nor device-mapped */
static int code_source_nl(u64 a, u64 size) {
    u64 end = a + size;
    u32 i;
    if (!range_is_nl(a, size, MS_NORMAL, PERM_RW, 0)) return 0;
    for (i = blk_index_nl(a); i < g_nblk && g_blk[i].addr < end; i++)
        if (g_blk[i].ipc || g_blk[i].dev) return 0;
    return 1;
}
/* the locked attribute and no permission on a code view's source, or read-write and unlocked again */
static void code_lock_nl(u64 a, u64 size, int lock) {
    Change c;
    if (!size) return;
    c.set_state = c.set_pool = 0;
    c.set_perm = 1;
    c.state = 0;
    c.perm = lock ? PERM_NONE : PERM_RW;
    c.attr_mask = 1;
    c.attr = lock ? 1 : 0;
    c.pool = 0;
    blk_change_nl(a, size, &c);
}
/* the view of the image and its BSS with the pool: both sources moved into it and mapped one after the other */
static int code_alias_nl(const MemCodeMap* m, u64 base) {
    int r = promote_nl(m->source, m->size);
    if (!r && m->bss_size && (r = promote_nl(m->bss, m->bss_size)) != 0) demote_nl(m->source, m->size);
    if (r) return r;
    r = alias_map_nl(base, m->source, m->size, MS_ALIASCODEDATA, PERM_RW);
    if (!r && m->bss_size && (r = alias_map_nl(base + m->size, m->bss, m->bss_size, MS_ALIASCODEDATA, PERM_RW)) != 0)
        unmap_nl(base, m->size);
    if (r) {
        demote_nl(m->source, m->size);
        if (m->bss_size) demote_nl(m->bss, m->bss_size);
    }
    return r;
}
/* The image (source) and its BSS, each at a page, are mapped one after the other at a new view, and locked (no
   permission, the locked attribute) until mem_unmap_code: the same pages with the alias pool, as the console maps
   them, else a copy that mem_unmap_code copies back. The view isn't charged: its pages are the heap's. A base the
   caller names is the view's or none is made (MEM_LIMIT, with the base left as given) */
int mem_map_code(MemCodeMap* m) {
    u64 total = m->size + m->bss_size, base = 0, want = m->base;
    int r = 0;
    if (!m->size || m->size > AS_END || m->source > AS_END - m->size || m->bss_size > AS_END ||
        m->bss > AS_END - m->bss_size || m->bss_size > ~m->size || (m->source & (PAGE - 1)) ||
        (m->bss_size && (m->bss & (PAGE - 1))))
        return MEM_BADSTATE;
    mapping_begin(0, ~0ull, 0);
    if (!g_pool_on) { /* copied below under the memory lock, where a trap can't be answered: what the GPU holds lands */
        own_acquire(m->source, m->size);
        if (m->bss_size) own_acquire(m->bss, m->bss_size);
    }
    mem_lock();
    if (!code_source_nl(m->source, m->size) ||
        (m->bss_size && (!code_source_nl(m->bss, m->bss_size) ||
                         (m->bss < m->source + m->size && m->source < m->bss + m->bss_size))))
        r = MEM_BADSTATE;
    else if ((base = want ? (code_fits_nl(want, total) ? want : 0) : code_find_nl(total)) == 0)
        r = MEM_LIMIT;
    else if (g_pool_on)
        r = code_alias_nl(m, base);
    else if (commit_nl(base, total))
        r = MEM_NOMEM;
    else {
        memcpy(GP(base), GP(m->source), m->size);
        if (m->bss_size) memcpy(GP(base + m->size), GP(m->bss), m->bss_size);
        blk_set_nl(base, total, MS_ALIASCODEDATA, PERM_RW, 0);
    }
    if (!r) {
        code_lock_nl(m->source, m->size, 1);
        code_lock_nl(m->bss, m->bss_size, 1);
        m->base = base;
    }
    mem_unlock();
    mapping_end();
    if (!r) gpu_mem_changed(base, total);
    return r;
}
int mem_unmap_code(const MemCodeMap* m) {
    u64 total = m->size + m->bss_size, end = m->base + total;
    u32 i;
    int r = 0;
    if (!m->base || m->base >= AS_END || total > AS_END - m->base) return MEM_BADSTATE;
    mapping_begin(0, ~0ull, 0);
    if (!g_pool_on) { /* the copy goes back under the memory lock: what the GPU holds of either side lands first */
        own_acquire(m->base, total);
        own_acquire(m->source, m->size);
        if (m->bss_size) own_acquire(m->bss, m->bss_size);
    }
    mem_lock();
    for (i = blk_index_nl(m->base); i < g_nblk && g_blk[i].addr < end; i++)
        if (g_blk[i].state != MS_ALIASCODE && g_blk[i].state != MS_ALIASCODEDATA) r = MEM_BADSTATE;
    if (!r && (!range_is_nl(m->source, m->size, MS_NORMAL, PERM_NONE, 1) ||
               (m->bss_size && !range_is_nl(m->bss, m->bss_size, MS_NORMAL, PERM_NONE, 1))))
        r = MEM_BADSTATE;
    if (!r) {
        if (!any_pool_nl(m->base, total)) {
            memcpy(GP(m->source), GP(m->base), m->size);
            if (m->bss_size) memcpy(GP(m->bss), GP(m->base + m->size), m->bss_size);
        }
        unmap_nl(m->base, total);
        demote_nl(m->source, m->size);
        if (m->bss_size) demote_nl(m->bss, m->bss_size);
        code_lock_nl(m->source, m->size, 0);
        code_lock_nl(m->bss, m->bss_size, 0);
    }
    mem_unlock();
    mapping_end();
    if (!r) {
        code_invalidate(m->base, total); /* the view goes: what ran there is stale */
        code_invalidate(m->source, m->size);
        if (m->bss_size) code_invalidate(m->bss, m->bss_size);
        gpu_mem_changed(m->base, total);
        gpu_mem_changed(m->source, m->size);
        if (m->bss_size) gpu_mem_changed(m->bss, m->bss_size);
    }
    return r;
}

/* ============================================================ save states */
u32 mem_blocks(MemBlock* out, u32 max) {
    u32 n;
    mem_lock();
    n = g_nblk;
    if (out) memcpy(out, g_blk, sizeof *out * (size_t)(n < max ? n : max));
    mem_unlock();
    return n;
}
/* each run of g_run cut where a host view begins or ends inside it, under g_mem_lk: the count, out filled up to max */
static u32 spans_nl(MemSpan* out, u32 max) {
    u32 i, k, n = 0;
    for (i = 0; i < g_nrun; i++) {
        u64 at = g_run[i].off, end = at + g_run[i].size;
        while (at < end) {
            u64 cut = end;
            int host = 0;
            for (k = 0; k < g_nhostrun; k++) {
                u64 lo = g_hostrun[k].off, hi = lo + g_hostrun[k].size;
                if (lo <= at && at < hi) {
                    host = 1;
                    cut = hi < cut ? hi : cut;
                } else if (lo > at && lo < cut)
                    cut = lo;
            }
            if (out && n < max) {
                out[n].off = at;
                out[n].size = cut - at;
                out[n].host = host;
            }
            n++;
            at = cut;
        }
    }
    return n;
}
u32 mem_spans(MemSpan* out, u32 max) {
    u32 n;
    mem_lock();
    n = spans_nl(out, max);
    mem_unlock();
    return n;
}
int mem_pool_read(u64 off, void* dst, u64 size) { return g_pool_on ? plat_alias_read(off, dst, size) : -1; }

int mem_restore_begin(void) {
    u32 i, n;
    MemSpan* s;
    OwnRange own[64];
    mapping_begin(0, ~0ull, 0);
    /* without landing: the state's bytes replace it all. Range by range: own_drop over the whole address space would
       let go of the traps on all of it, page by page */
    while ((n = own_lookup(AS_BASE, AS_END - AS_BASE, own, 64)) != 0)
        for (i = 0; i < n && i < 64; i++) own_drop(own[i].addr, own[i].size);
    own_unwatch(AS_BASE, AS_END - AS_BASE); /* own_lookup skips the watches */
    mem_lock();
    if (!g_pool_on) return -1;
    /* everything mapped goes but the modules' code, from the top so the indices below stay put */
    for (i = g_nblk; i-- > 0;)
        if (g_blk[i].state != MS_FREE && g_blk[i].state != MS_CODE) unmap_nl(g_blk[i].addr, g_blk[i].size);
    /* and the pool's pages but the services' host views */
    n = spans_nl(NULL, 0);
    s = (MemSpan*)malloc(sizeof *s * (size_t)(n ? n : 1));
    if (!s) return -1;
    spans_nl(s, n);
    for (i = 0; i < n; i++)
        if (!s[i].host) pool_free_nl(s[i].off, s[i].size);
    free(s);
    return 0;
}
u64 mem_restore_alloc(u64 size) {
    u64 off;
    return pool_alloc_nl(size, &off) ? ~0ull : off;
}
int mem_restore_write(u64 off, const void* p, u64 size) { return plat_alias_write(off, p, size) ? -1 : 0; }
/* the state's list covers the address space in order, and its code is the code mapped now: 0, or -1. Under the lock */
static int restore_check_nl(const MemBlock* blk, u32 n) {
    u32 i, k;
    u64 at = 0;
    for (i = 0; i < n; i++) {
        if (blk[i].addr != at || !blk[i].size || (blk[i].addr & (PAGE - 1)) || (blk[i].size & (PAGE - 1)) ||
            blk[i].size > AS_END - at)
            return -1;
        at += blk[i].size;
    }
    if (at != AS_END) return -1;
    for (i = 0, k = 0;;) {
        while (i < g_nblk && g_blk[i].state != MS_CODE) i++;
        while (k < n && blk[k].state != MS_CODE) k++;
        if ((i < g_nblk) != (k < n)) return -1;
        if (i == g_nblk) break;
        if (g_blk[i].addr != blk[k].addr || g_blk[i].size != blk[k].size || g_blk[i].perm != blk[k].perm) return -1;
        i++;
        k++;
    }
    return 0;
}
int mem_restore_check(const MemBlock* blk, u32 n) {
    int r;
    mem_lock();
    r = restore_check_nl(blk, n);
    mem_unlock();
    return r;
}
int mem_restore_blocks(const MemBlock* blk, u32 n) {
    u32 i;
    if (restore_check_nl(blk, n)) return -1;
    pages_replaced_nl(0, ~0ull);
    for (i = 0; i < n; i++) {
        const MemBlock* b = &blk[i];
        if (b->state == MS_FREE || b->state == MS_CODE) continue;
        if (b->pool ? plat_alias_map(GP(b->addr), b->pool - 1, b->size) != 0 : commit_nl(b->addr, b->size) != 0)
            return -1;
    }
    if (n > g_nblk) blk_reserve_nl(n - g_nblk);
    memcpy(g_blk, blk, sizeof *blk * (size_t)n);
    g_nblk = n;
    aliases_stale_nl();
    return 0;
}
void mem_restore_end(u64 heap_size, u64 phys_mapped) {
    MemBlock* b;
    u32 i, n;
    atomic_store_explicit(&g_heap_size, heap_size, memory_order_release);
    atomic_store_explicit(&g_phys_mapped, phys_mapped, memory_order_release);
    runs_stale_nl();
    n = g_nblk;
    b = (MemBlock*)malloc(sizeof *b * (size_t)n);
    if (b) memcpy(b, g_blk, sizeof *b * (size_t)n);
    mem_unlock();
    mapping_end();
    /* what the JIT compiled and the renderer keeps of every block is stale: not the modules' code, whose entries the
       game module filled in once (dispatch_init) */
    for (i = 0; b && i < n; i++)
        if (b[i].state != MS_FREE && b[i].state != MS_CODE) code_invalidate(b[i].addr, b[i].size);
    free(b);
    gpu_mem_changed(AS_BASE, AS_END - AS_BASE);
}
