/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors
   Ported from Eden (src/core/hle/kernel/svc/svc_memory.cpp, svc_info.cpp, svc_physical_memory.cpp,
   svc_shared_memory.cpp, svc_transfer_memory.cpp, svc_code_memory.cpp, svc_query_memory.cpp, k_page_table_base.cpp,
   k_memory_block.h):
   SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
   SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
   SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project */
/* the memory SVCs (heap, physical memory, permissions and attributes, MapMemory, shared, transfer and code memory,
   QueryMemory), the process's memory accounting, and GetInfo */
#include "nx/hle/kernel/kernel_int.h"
#include "nx/hle/hle.h"
#include "nx/runtime/clock.h"
#include "nx/runtime/main.h"
#include "nx/runtime/platform/tracy.h"
#include <stdatomic.h>

#define MIB          (1ull << 20)

/* the MemoryState flags the checks below test (k_memory_block.h, Switchbrew's MemoryState) */
#define MSF_CAN_REPROTECT   (1u << 8)
#define MSF_CODE            (1u << 14)
#define MSF_CAN_ALIAS       (1u << 15)
#define MSF_CAN_TRANSFER    (1u << 17)
#define MSF_CAN_MAP_PROCESS (1u << 23)
#define MSF_CAN_CHANGE_ATTR (1u << 24)
#define MSF_CAN_CODE_MEMORY (1u << 25)

/* ============================================================ helpers */
static int in_region(u64 a, u64 size, u64 base, u64 rsize) { return a >= base && size <= rsize && a - base <= rsize - size; }
static int overlaps(u64 a, u64 size, u64 base, u64 rsize) { return rsize && a < base + rsize && base < a + size; }
/* the console's KPageTableBase::CanContain, for the states mapped here: normal memory in the heap region, the stack
   state in the stack region, the rest (shared, generated code, code out) anywhere in the address space outside the
   heap and alias regions */
static int can_contain(u64 a, u64 size, u32 state) {
    if (state == MS_NORMAL) return in_region(a, size, HEAP_BASE, HEAP_SIZE);
    if (state == MS_STACK) return in_region(a, size, STACK_BASE, STACK_SIZE);
    return in_region(a, size, AS_BASE, AS_END - AS_BASE) && !overlaps(a, size, HEAP_BASE, HEAP_SIZE) &&
           !overlaps(a, size, ALIAS_BASE, ALIAS_SIZE);
}
/* every block of [a, a + size) has the state flag (state itself, with flag 0), the permission perm (ANY: any) and,
   of the attributes in attr_mask, exactly attr */
#define ANY 0xFFFFFFFFu
static int range_ok(u64 a, u64 size, u32 state, u32 flag, u32 perm, u32 attr_mask, u32 attr) {
    u64 end = a + size;
    while (a < end) {
        MemBlock b;
        mem_query(a, &b);
        if (b.addr > a || b.addr + b.size <= a) return 0;
        if (flag ? !(b.state & flag) : b.state != state) return 0;
        if ((perm != ANY && b.perm != perm) || (b.attr & attr_mask) != attr) return 0;
        a = b.addr + b.size;
    }
    return 1;
}
/* the permission of each block of the range, keeping its state */
static void set_perm(u64 a, u64 size, u32 perm) {
    u64 end = a + size;
    while (a < end) {
        MemBlock b;
        u64 hi;
        mem_query(a, &b);
        hi = b.addr + b.size < end ? b.addr + b.size : end;
        if (b.state != MS_FREE) mem_set_state(a, hi - a, b.state, perm);
        a = hi;
    }
}
/* the argument checks every mapping SVC makes first: InvalidAddress, InvalidSize, then InvalidCurrentMemory for a
   range that wraps around */
static u32 check_range(u64 a, u64 size) {
    R_UNLESS(!(a & 0xFFF), SNX_RC_SVC_INVALID_ADDRESS);
    R_UNLESS(size && !(size & 0xFFF), SNX_RC_SVC_INVALID_SIZE);
    R_UNLESS(a + size > a, SNX_RC_SVC_INVALID_CURRENT_MEMORY);
    R_SUCCEED();
}
/* guest memory the kernel writes for the game (QueryMemory's info, a thread context): mapped and writable */
static int user_writable(u64 a, u64 size) {
    u64 end = a + size;
    if (a >= AS_END || size > AS_END - a) return 0;
    while (a < end) {
        MemBlock b;
        mem_query(a, &b);
        if (b.state == MS_FREE || !(b.perm & PERM_W)) return 0;
        a = b.addr + b.size;
    }
    return 1;
}

/* ============================================================ accounting */
/* The application pool for each memory_gb (Mesosphere's KSystemControl application pool sizes for the 4, 6 and 8 GiB
   boards; 12, an experimental 10 GiB budget), and an Ounce program's, 9152 MiB, as GetInfo 6 answers a native program
   on that console (and 21 the same less its 16 MiB of system resource), see docs/platforms/nx/memory-accounting.md */
#define OUNCE_POOL (9152 * MIB)
static int large(void) { return g_settings.memory_gb >= 12 || g_ounce; }
static u64 pool_of(int memory_gb) {
    if (g_ounce) return OUNCE_POOL;
    if (memory_gb >= 12) return 10ull << 30;
    if (memory_gb >= 8) return 6964 * MIB;
    if (memory_gb >= 6) return 4916 * MIB;
    return 3285 * MIB;
}
static u64 pool(void) { return pool_of(g_settings.memory_gb); }
u64 mem_total(void) {
    u64 total = pool();
    return g_hle.svcmem.fit && g_hle.svcmem.fit < total ? g_hle.svcmem.fit : total;
}
/* the most memory a process may have: Mesosphere's m_max_process_memory, the heap region's size. A 32-bit process
   gets 2 GiB without an alias region and 1 GiB with one, however large the application pool is; a game that asks
   GetInfo for the total and sets its heap to nearly all of it would otherwise ask for more than its heap region */
static u64 reach(u64 total) { return total < HEAP_SIZE ? total : HEAP_SIZE; }
/* The most memory a process may have, never below what it already holds: no console reports a process that used more
   than its total, and a game that subtracts the two (the SDK does, at its start, for the heap's size) would take the
   difference as an unsigned size. The Auto fit can measure less than the process's own system resource, which made
   the difference negative and the heap request a wrapped u64 that the console's own limit refused. */
static u64 process_memory_total(void) {
    u64 total = reach(mem_total()), used = used_memory();
    return total > used ? total : used;
}
/* what the game may have of what the process can reach: the rest takes the runtime as it is now and the graphics'
   first allocations, never less than a phone's run measured, and the game keeps a GiB however little is left */
#define FIT_GRAPHICS    (256 * MIB)
#define FIT_OTHER_LEAST (700 * MIB)
#define FIT_LEAST       (1024 * MIB)
static u64 fit_other(u64 footprint) {
    u64 other = footprint + FIT_GRAPHICS;
    return other < FIT_OTHER_LEAST ? FIT_OTHER_LEAST : other;
}
u64 mem_fit_budget(u64 available, u64 footprint) {
    u64 limit = available + footprint, other = fit_other(footprint);
    return limit > other + FIT_LEAST ? limit - other : FIT_LEAST;
}
/* Auto tells no less than the console's own pool (an Ounce game's included): a device with less meets the system's
   kill, as with Off, rather than a game that stops once the smaller amount it was told runs out. Only what memory_gb
   adds above the console's is trimmed to the measure */
void mem_fit(int measured, u64 available, u64 footprint) {
    u64 budget, console = pool_of(4);
    g_hle.svcmem.fit = g_hle.svcmem.fit_available = g_hle.svcmem.fit_footprint = 0;
    if (!measured) {
        LOG("memory: memory_fit_mode=0 (Auto), but this system tells neither what it can still give nor what the process holds: "
            "the game is told the console's %llu MiB\n",
            (unsigned long long)(process_memory_total() >> 20));
        return;
    }
    budget = mem_fit_budget(available, footprint);
    g_hle.svcmem.fit = budget > console ? budget : console;
    g_hle.svcmem.fit_available = available;
    g_hle.svcmem.fit_footprint = footprint;
    if (budget < console) {
        LOG("memory: memory_fit_mode=0 (Auto): the game is told %llu MiB, as Auto tells no less than the console's %llu, "
            "where the measure leaves %llu (the system can still give %llu MiB, the process holds %llu)\n",
            (unsigned long long)(process_memory_total() >> 20), (unsigned long long)(console >> 20),
            (unsigned long long)(budget >> 20), (unsigned long long)(available >> 20),
            (unsigned long long)(footprint >> 20));
        return;
    }
    LOG("memory: memory_fit_mode=0 (Auto): the game is told %llu MiB, the console's being %llu (the system can still give %llu MiB, "
        "the process holds %llu)\n",
        (unsigned long long)(process_memory_total() >> 20), (unsigned long long)(reach(pool()) >> 20),
        (unsigned long long)(available >> 20), (unsigned long long)(footprint >> 20));
}
void mem_gb_said(void) {
    if (g_ounce && g_settings.memory_gb)
        LOG("memory: memory_gb=%d does not change an Ounce game's memory: it is told %llu MiB\n", g_settings.memory_gb,
            (unsigned long long)(process_memory_total() >> 20));
}
int mem_short_hint(char* out, size_t size) {
    u64 told = process_memory_total(), console = reach(pool()), fit = g_hle.svcmem.fit;
    u64 available = g_hle.svcmem.fit_available;
    out[0] = 0;
    if (fit && fit < console) {
        /* the least the system has to give for mem_fit_budget to reach the console's amount, rounded up */
        u64 enough = console + fit_other(g_hle.svcmem.fit_footprint) - g_hle.svcmem.fit_footprint + MIB - 1;
        snprintf(out, size,
                 "It was told %llu MiB of the console's %llu: memory_fit_mode=0 (Auto) measured %llu MiB the system "
                 "could still give as the game started. memory_fit_mode=1 (Off) in its .ini tells it %llu MiB whatever "
                 "the system can give, and Auto does once the system can still give %llu MiB",
                 (unsigned long long)(told >> 20), (unsigned long long)(console >> 20),
                 (unsigned long long)(available >> 20), (unsigned long long)(console >> 20),
                 (unsigned long long)(enough >> 20));
        return 1;
    }
    if (g_settings.memory_gb < 6) {
        u64 six = reach(pool_of(6)), with_six = fit && fit < six ? fit : six;
        if (with_six <= told) return 0; /* an Ounce game's pool, or a 32-bit process's heap region, is the same at 6 */
        if (with_six < six)
            snprintf(out, size,
                     "It was told %llu MiB (memory_gb=%d): memory_gb=6 in its .ini tells it %llu MiB of its %llu, as "
                     "memory_fit_mode=0 (Auto) measured %llu MiB the system could still give as the game started",
                     (unsigned long long)(told >> 20), g_settings.memory_gb, (unsigned long long)(with_six >> 20),
                     (unsigned long long)(six >> 20), (unsigned long long)(available >> 20));
        else
            snprintf(out, size, "It was told %llu MiB (memory_gb=%d): memory_gb=6 in its .ini tells it %llu MiB",
                     (unsigned long long)(told >> 20), g_settings.memory_gb, (unsigned long long)(six >> 20));
        return 1;
    }
    return 0;
}
/* the loaded images, the main thread's stack, the heap, physical memory and the system resource, charged once */
u64 used_memory(void) {
    return g_code_memory + g_main_stack_size + atomic_load_explicit(&g_heap_size, memory_order_acquire) +
           atomic_load_explicit(&g_phys_mapped, memory_order_acquire) + g_hle.kernel.sysres_size;
}
/* what the heap and physical memory may use between them */
static u64 heap_budget(void) {
    u64 fixed = g_code_memory + g_main_stack_size + g_hle.kernel.sysres_size, total = mem_total();
    return fixed < total ? total - fixed : 0;
}
static u32 mem_result(int r) {
    return r == MEM_LIMIT      ? SNX_RC_SVC_LIMIT_REACHED
           : r == MEM_NOMEM    ? SNX_RC_SVC_OUT_OF_MEMORY
           : r == MEM_BADSTATE ? SNX_RC_SVC_INVALID_CURRENT_MEMORY
                               : 0;
}
/* for the crash report: read without the memory lock, which the crashed thread may hold */
void mem_report(char* out, int n) {
    snprintf(out, (size_t)n, "heap %llu MiB, physical %llu MiB, code %llu MiB, %llu of %llu MiB used",
             (unsigned long long)(atomic_load_explicit(&g_heap_size, memory_order_relaxed) >> 20),
             (unsigned long long)(atomic_load_explicit(&g_phys_mapped, memory_order_relaxed) >> 20),
             (unsigned long long)(g_code_memory >> 20), (unsigned long long)(used_memory() >> 20),
             (unsigned long long)(mem_total() >> 20));
}

/* ============================================================ the heap and physical memory */
/* svcSetHeapSize: 2 MiB steps below 8 GiB, or 12 GiB with the experimental larger heap (InvalidSize), within what
   the heap region leaves beside the process's own memory and within heap_max_mb (OutOfMemory), then the resource limit
   (LimitReached). Each request is logged: a refused one is often why a game stops at boot */
u32 svc_set_heap_size(u64 size) {
    u64 proc = g_code_memory + g_main_stack_size;
    u32 r;
    SNX_ZONE_TV(z_heap, "kern set heap", (u64)(size >> 20), "%llu MiB", (unsigned long long)(size >> 20));
    if ((size & 0x1FFFFF) || size >= ((large() ? 12ull : 8ull) << 30))
        r = SNX_RC_SVC_INVALID_SIZE;
    else if (proc > HEAP_SIZE || size > HEAP_SIZE - proc || (g_heap_max && size > g_heap_max))
        r = SNX_RC_SVC_OUT_OF_MEMORY;
    else
        r = mem_result(mem_heap_set(size, heap_budget()));
    LOG("heap: %llu MB requested%s (result %x)\n", (unsigned long long)(size >> 20), R_FAILED(r) ? ", refused" : "",
        r);
    if (r) SNX_ZONE_TEXT(z_heap, "refused %x", r);
    return r;
}
/* svcMapPhysicalMemory and svcUnmapPhysicalMemory: page-aligned (InvalidAddress), whole pages (InvalidSize), no wrap
   (InvalidMemoryRegion), a process with a system resource (InvalidState), inside the alias region
   (InvalidMemoryRegion) */
static u32 check_physical(u64 addr, u64 size) {
    R_UNLESS(!(addr & 0xFFF), SNX_RC_SVC_INVALID_ADDRESS);
    R_UNLESS(size && !(size & 0xFFF), SNX_RC_SVC_INVALID_SIZE);
    R_UNLESS(addr + size > addr, SNX_RC_SVC_INVALID_MEMORY_REGION);
    R_UNLESS(g_hle.kernel.sysres_size, SNX_RC_SVC_INVALID_STATE);
    R_UNLESS(in_region(addr, size, ALIAS_BASE, ALIAS_SIZE), SNX_RC_SVC_INVALID_MEMORY_REGION);
    R_SUCCEED();
}
u32 svc_map_physical(u64 addr, u64 size) {
    R_TRY(check_physical(addr, size));
    return mem_result(mem_map_physical(addr, size, heap_budget()));
}
u32 svc_unmap_physical(u64 addr, u64 size) {
    R_TRY(check_physical(addr, size));
    return mem_result(mem_unmap_physical(addr, size));
}

/* ============================================================ permissions, attributes, MapMemory */
/* svcSetMemoryPermission: none, read or read-write, on memory whose state may be reprotected and has no attribute */
u32 svc_set_mem_perm(u64 addr, u64 size, u32 perm) {
    u32 r;
    SNX_ZONE_TV(z_perm, "kern set perm", (u64)size, "perm %x, %llx bytes at %llx", perm, (unsigned long long)size,
                (unsigned long long)addr);
    R_TRY(check_range(addr, size));
    if (perm != PERM_NONE && perm != PERM_R && perm != PERM_RW) R_THROW(SNX_RC_SVC_INVALID_NEW_MEMORY_PERMISSION);
    pm_lock(&g_host.svcmem.map_lk);
    if (!in_region(addr, size, 0, AS_END) || !range_ok(addr, size, 0, MSF_CAN_REPROTECT, ANY, ~0u, 0))
        r = SNX_RC_SVC_INVALID_CURRENT_MEMORY;
    else {
        set_perm(addr, size, perm);
        r = 0;
    }
    pm_unlock(&g_host.svcmem.map_lk);
    if (r) SNX_ZONE_TEXT(z_perm, "refused %x", r);
    return r;
}
/* the first block of [addr, addr + size) that svcSetMemoryAttribute can't change: 1 and b when there is one, 0 when
   the whole range allows the change */
static int attr_blocked(u64 addr, u64 size, MemBlock* b) {
    u64 end = addr + size;
    while (addr < end) {
        mem_query(addr, b);
        if (b->addr > addr || b->addr + b->size <= addr) return 1;
        if (!(b->state & MSF_CAN_CHANGE_ATTR) || (b->attr & ~(MA_SET_MASK | MA_GPU_SHARABLE))) return 1;
        addr = b->addr + b->size;
    }
    return 0;
}
/* ============================================================ the owners of a lock */
/* svcMapProcessCodeMemory's view: the code states its dst has, and svcSetProcessMemoryPermission's read-write form */
static int code_view(u32 state) { return state == MS_ALIASCODE || state == MS_ALIASCODEDATA; }
/* whether [a, a + size) is a whole code view, no gap, whose attribute has nothing outside attr_mask (the console's
   CheckMemoryStateContiguous for FlagCanCodeAlias: every block AliasCode or AliasCodeData). The unmap takes
   PermissionLocked and nothing else, and a view whose attribute changed is still a view whose source is locked */
static int code_view_ok(u64 a, u64 size, u32 attr_mask) {
    u64 end = a + size;
    while (a < end) {
        MemBlock b;
        mem_query(a, &b);
        if (b.addr > a || b.addr + b.size <= a || !code_view(b.state) || (b.attr & ~attr_mask)) return 0;
        a = b.addr + b.size;
    }
    return 1;
}
/* A view's dst is mapped in the stack state, or in normal memory inside the alias region (check_map_memory's choice),
   or as a code view (svcMapProcessCodeMemory's) */
static u32 view_state(u64 dst, u64 size) {
    if (can_contain(dst, size, MS_STACK)) return MS_STACK;
    if (ALIAS_SIZE && in_region(dst, size, ALIAS_BASE, ALIAS_SIZE)) return MS_NORMAL;
    return 0;
}
/* whether a view's dst is still mapped as it was: a view whose dst is gone is stale, and its source's lock has no
   owner left */
static int view_live(const KMapView* v) {
    u32 state = view_state(v->dst, v->size);
    /* a code view keeps its source's lock whatever attribute it takes (svcSetMemoryAttribute's Uncached on code data),
       as the console's page table does: the lock is not the attribute's to give up */
    return (state && range_ok(v->dst, v->size, state, 0, ANY, ~0u, 0)) || code_view_ok(v->dst, v->size, ~0u);
}
/* forget the views whose dst is no longer mapped: an unmap that got as far as the dst but not as far as its source's
   lock leaves one behind */
static void views_prune(void) {
    u32 i;
    for (i = 0; i < KMAPVIEW_MAX; i++) {
        KMapView* v = &g_hle.svcmem.maps[i];
        if (v->size && !view_live(v)) {
            LOG("kernel: the view of %llx at %llx is no longer mapped: its source's lock has no owner now\n",
                (unsigned long long)v->src, (unsigned long long)v->dst);
            memset(v, 0, sizeof *v);
        }
    }
}
/* the nth free slot for a view, under map_lk, stale views' taken before one past the end is reported: -1 when none
   is */
static int map_view_slot_nth(int nth) {
    int k = 0;
    for (u32 i = 0; i < KMAPVIEW_MAX; i++)
        if (!g_hle.svcmem.maps[i].size && k++ == nth) return (int)i;
    views_prune();
    k = 0;
    for (u32 i = 0; i < KMAPVIEW_MAX; i++)
        if (!g_hle.svcmem.maps[i].size && k++ == nth) return (int)i;
    return -1;
}
static int map_view_slot(void) { return map_view_slot_nth(0); }
/* the view of src at dst in a slot map_view_slot gave, under map_lk */
static void map_view_set(int i, u64 dst, u64 src, u64 size) {
    g_hle.svcmem.maps[i].dst = dst;
    g_hle.svcmem.maps[i].src = src;
    g_hle.svcmem.maps[i].size = size;
}
static void map_view_add(u64 dst, u64 src, u64 size) {
    int i = map_view_slot();
    if (i < 0) {
        WARN_LIMIT(4, "kernel: more than %d MapMemory views at once: their sources' locks have no owner to name\n",
                   KMAPVIEW_MAX);
        return;
    }
    map_view_set(i, dst, src, size);
}
static void map_view_del(u64 dst) {
    u32 i;
    for (i = 0; i < KMAPVIEW_MAX; i++)
        if (g_hle.svcmem.maps[i].size && g_hle.svcmem.maps[i].dst == dst) {
            memset(&g_hle.svcmem.maps[i], 0, sizeof g_hle.svcmem.maps[i]);
            return;
        }
}
/* Whether the views this runtime made say that [dst, dst + size) is the same pages as [src, src + size): the entry
   that covers each page names the source the page at that offset has. The console compares page groups, so a range
   can be part of a view, or span the parts a partial unmap left */
static int code_pages_owned(u64 dst, u64 src, u64 size) {
    u64 end = dst + size;
    for (u64 at = dst; at < end; at += 0x1000) {
        int found = 0;
        for (u32 i = 0; i < KMAPVIEW_MAX && !found; i++) {
            const KMapView* v = &g_hle.svcmem.maps[i];
            if (!v->size || at < v->dst || at - v->dst >= v->size) continue;
            if (v->src + (at - v->dst) == src + (at - dst)) found = 1;
        }
        if (!found) return 0;
    }
    return 1;
}
/* The slots a view cut in the middle takes, found before the unmap changes anything, under map_lk: the entries of
   [dst, dst + size) that reach past both ends. An interval this contiguous cuts at most the first and the last entry
   in the middle. slots holds up to 2; answers how many, or -1 when the table has no room */
static int map_view_cut_slots(u64 dst, u64 size, int slots[2]) {
    u64 end = dst + size;
    int n = 0;
    for (u32 i = 0; i < KMAPVIEW_MAX; i++) {
        const KMapView* v = &g_hle.svcmem.maps[i];
        if (!v->size || v->dst >= end || dst >= v->dst + v->size || v->dst >= dst || end >= v->dst + v->size) continue;
        if (n == 2) return -1;
        slots[n] = map_view_slot_nth(n);
        if (slots[n] < 0) return -1;
        n++;
    }
    return n;
}
/* the view entries' parts of [dst, dst + size) go, the rest of each entry stays, under map_lk. slots are the ones
   map_view_cut_slots found, for the entries the range cuts in the middle */
static void map_view_cut(u64 dst, u64 size, const int* slots) {
    u64 end = dst + size;
    int k = 0;
    for (u32 i = 0; i < KMAPVIEW_MAX; i++) {
        KMapView* v = &g_hle.svcmem.maps[i];
        if (!v->size) continue;
        u64 vend = v->dst + v->size;
        if (vend <= dst || end <= v->dst) continue;
        if (v->dst < dst && end < vend) { /* the middle: the lower part stays, the upper goes to a slot */
            KMapView* u = &g_hle.svcmem.maps[slots[k++]];
            u->dst = end;
            u->src = v->src + (end - v->dst);
            u->size = vend - end;
            v->size = dst - v->dst;
        } else if (v->dst < dst) { /* the range covers the entry's end */
            v->size = dst - v->dst;
        } else if (end < vend) { /* the range covers the entry's start */
            v->src += end - v->dst;
            v->size = vend - end;
            v->dst = end;
        } else /* the whole entry */
            memset(v, 0, sizeof *v);
    }
}
/* Clear the Locked attribute of the parts of [addr, addr + size) that no live view, transfer memory or code memory
   owns. The console never keeps such a lock: one here is this runtime's, left behind by an unmap that did not finish,
   and the console's SetMemoryAttribute would be refused over it for good. Answers how many bytes it unlocked. Under
   map_lk; takes the pool's lock before mem.c's, which no path takes the other way round */
static u64 release_unowned(u64 addr, u64 size) {
    u64 at = addr, end = addr + size, cleared = 0;
    u32 i;
    views_prune();
    pm_lock(&g_host.kernel.pool_lk);
    while (at < end) {
        u64 next = at, gap = end;
        for (i = 0; i < KMAPVIEW_MAX; i++) {
            const KMapView* v = &g_hle.svcmem.maps[i];
            u64 e = v->size ? v->src + v->size : 0;
            if (!v->size) continue;
            if (v->src <= at && at < e) {
                if (e > next) next = e;
            } else if (v->src > at && v->src < gap)
                gap = v->src;
        }
        for (i = 0; i < KHANDLED_MAX; i++) {
            const KTmem* m = &g_hle.svcmem.tmems[i];
            const KCodeMem* c = &g_hle.svcmem.codemems[i];
            u64 a = m->o.type == KO_TMEM ? m->addr : c->o.type == KO_CODEMEM ? c->addr : 0;
            u64 n = m->o.type == KO_TMEM ? m->size : c->o.type == KO_CODEMEM ? c->size : 0;
            if (!n) continue;
            if (a <= at && at < a + n) {
                if (a + n > next) next = a + n;
            } else if (a > at && a < gap)
                gap = a;
        }
        if (next > at) {
            at = next < end ? next : end;
            continue;
        }
        if (gap > end) gap = end;
        mem_set_attr(at, gap - at, MA_LOCKED, 0);
        cleared += gap - at;
        at = gap;
    }
    pm_unlock(&g_host.kernel.pool_lk);
    if (cleared)
        WARN_LIMIT(8, "kernel: unlocked %llx bytes at %llx that no view, transfer memory or code memory owns\n",
                   (unsigned long long)cleared, (unsigned long long)addr);
    return cleared;
}
/* whether a mapping of the memory holds it: MapMemory, a transfer memory or a code memory locks its source, and the
   console's page table keeps such memory pinned, so nvmap's FREE reports no memory for it and the SDK changes no
   attribute over a locked block */
int svc_mem_range_locked(u64 addr, u64 size) {
    u64 end = addr + size;
    MemBlock b;
    if (!size || addr >= AS_END || size > AS_END - addr) return 0;
    while (addr < end) {
        mem_query(addr, &b);
        if (b.addr > addr || b.addr + b.size <= addr) return 0;
        if (b.attr & MA_LOCKED) return 1;
        addr = b.addr + b.size;
    }
    return 0;
}
/* svcSetMemoryAttribute: mask names the attributes that change (a superset of attr), only Uncached and
   PermissionLocked; the memory's state must allow it and it must be neither locked nor shared with a device */
static u32 set_mem_attr_locked(u64 addr, u64 size, u32 mask, u32 attr) {
    MemBlock b;
    if (!in_region(addr, size, 0, AS_END) ||
        !range_ok(addr, size, 0, MSF_CAN_CHANGE_ATTR, ANY, ~(MA_SET_MASK | MA_GPU_SHARABLE), 0)) {
        /* a lock with no owner is this runtime's alone: the console would never have it, so release it and try once
           more before refusing as the console would */
        if (in_region(addr, size, 0, AS_END) && release_unowned(addr, size) &&
            range_ok(addr, size, 0, MSF_CAN_CHANGE_ATTR, ANY, ~(MA_SET_MASK | MA_GPU_SHARABLE), 0)) {
            mem_set_attr(addr, size, mask, attr);
            SNX_MSG("kern attr: released a lock with no owner", sizeof("kern attr: released a lock with no owner") - 1);
            R_SUCCEED();
        }
        if (!in_region(addr, size, 0, AS_END))
            WARN_LIMIT(4, "svcSetMemoryAttribute(%llx, %llx, mask %x, attr %x): outside the address space\n",
                       (unsigned long long)addr, (unsigned long long)size, mask, attr);
        else if (attr_blocked(addr, size, &b))
            WARN_LIMIT(4,
                       "svcSetMemoryAttribute(%llx, %llx, mask %x, attr %x): the block at %llx of %llx is state %x, "
                       "attr %x, perm %x\n",
                       (unsigned long long)addr, (unsigned long long)size, mask, attr, (unsigned long long)b.addr,
                       (unsigned long long)b.size, b.state, b.attr, b.perm);
        R_THROW(SNX_RC_SVC_INVALID_CURRENT_MEMORY);
    }
    mem_set_attr(addr, size, mask, attr);
    R_SUCCEED();
}
u32 svc_set_mem_attr(u64 addr, u64 size, u32 mask, u32 attr) {
    u32 r;
    SNX_ZONE_TV(z_attr, "kern set attr", (u64)size, "mask %x attr %x, %llx bytes at %llx", mask, attr,
                (unsigned long long)size, (unsigned long long)addr);
    R_TRY(check_range(addr, size));
    R_UNLESS((mask | attr) == mask && (mask | attr | MA_SET_MASK) == MA_SET_MASK, SNX_RC_SVC_INVALID_COMBINATION);
    pm_lock(&g_host.svcmem.map_lk);
    r = set_mem_attr_locked(addr, size, mask, attr);
    pm_unlock(&g_host.svcmem.map_lk);
    if (r) SNX_ZONE_TEXT(z_attr, "refused %x", r);
    return r;
}
/* The Ounce's GPU attribute SVC makes already mapped memory available to GSV. Keep its bits separate from
   SetMemoryAttribute, which only accepts Uncached and PermissionLocked. */
u32 svc_set_gpu_mem_attr(u64 addr, u64 size, u32 mask, u32 attr) {
    u32 r = 0;
    const u32 gpu_mask = MA_GPU_SHARABLE | MA_GPU_SHARED;
    SNX_ZONE_TV(z_gattr, "kern gpu attr", (u64)size, "mask %x attr %x, %llx bytes", mask, attr,
                (unsigned long long)size);
    R_TRY(check_range(addr, size));
    R_UNLESS((mask | attr) == mask && (mask | gpu_mask) == gpu_mask, SNX_RC_SVC_INVALID_COMBINATION);
    pm_lock(&g_host.svcmem.map_lk);
    if (!in_region(addr, size, 0, AS_END) ||
        !range_ok(addr, size, 0, MSF_CAN_CHANGE_ATTR, ANY, ~(MA_SET_MASK | gpu_mask), 0))
        r = SNX_RC_SVC_INVALID_CURRENT_MEMORY;
    else
        mem_set_attr(addr, size, mask, attr);
    pm_unlock(&g_host.svcmem.map_lk);
    return r;
}
/* svcMapMemory: a view of src at dst, in the stack region (in the stack state) or, as the first firmwares had it,
   the alias region (as normal memory), src locked meanwhile (no permission, locked). The view and src are the same
   pages with the alias pool (mem_alias_begin); without it the view is a copy that svcUnmapMemory copies back */
static u32 check_map_memory(u64 dst, u64 src, u64 size, u32* state) {
    R_UNLESS(!((dst | src) & 0xFFF), SNX_RC_SVC_INVALID_ADDRESS);
    R_UNLESS(size && !(size & 0xFFF), SNX_RC_SVC_INVALID_SIZE);
    R_UNLESS(dst + size > dst && src + size > src, SNX_RC_SVC_INVALID_CURRENT_MEMORY);
    R_UNLESS(in_region(src, size, 0, AS_END), SNX_RC_SVC_INVALID_CURRENT_MEMORY);
    if (can_contain(dst, size, MS_STACK))
        *state = MS_STACK;
    else if (ALIAS_SIZE && in_region(dst, size, ALIAS_BASE, ALIAS_SIZE))
        *state = MS_NORMAL;
    else
        R_THROW(SNX_RC_SVC_INVALID_MEMORY_REGION);
    R_SUCCEED();
}
static u32 svc_map_memory_impl(u64 dst, u64 src, u64 size) {
    u32 state, r;
    R_TRY(check_map_memory(dst, src, size, &state));
    R_UNLESS(range_ok(src, size, 0, MSF_CAN_ALIAS, PERM_RW, ~0u, 0), SNX_RC_SVC_INVALID_CURRENT_MEMORY);
    R_TRY(mem_result(mem_alias_begin(src, size)));
    r = mem_result(mem_alias_map(dst, src, size, state, PERM_RW));
    if (R_FAILED(r)) {
        mem_alias_end(src, size);
        R_THROW(r);
    }
    set_perm(src, size, PERM_NONE);
    mem_set_attr(src, size, MA_LOCKED, MA_LOCKED);
    R_SUCCEED();
}
u32 svc_map_memory(u64 dst, u64 src, u64 size) {
    u32 r;
    SNX_ZONE_TV(z_mmap, "kern map memory", (u64)size, "%llx bytes, %llx -> %llx", (unsigned long long)size,
                (unsigned long long)src, (unsigned long long)dst);
    pm_lock(&g_host.svcmem.map_lk);
    r = svc_map_memory_impl(dst, src, size);
    if (R_SUCCEEDED(r)) map_view_add(dst, src, size);
    pm_unlock(&g_host.svcmem.map_lk);
    if (r) SNX_ZONE_TEXT(z_mmap, "refused %x", r);
    return r;
}
static u32 svc_unmap_memory_impl(u64 dst, u64 src, u64 size) {
    u32 state, r;
    R_TRY(check_map_memory(dst, src, size, &state));
    R_UNLESS(range_ok(src, size, 0, MSF_CAN_ALIAS, PERM_NONE, ~0u, MA_LOCKED) &&
                 range_ok(dst, size, state, 0, ANY, MA_LOCKED, 0),
             SNX_RC_SVC_INVALID_CURRENT_MEMORY);
    r = mem_result(mem_alias_unmap(dst, size, src));
    if (R_FAILED(r)) R_THROW(r); /* dst is still mapped and src still locked: the view stands */
    mem_alias_end(src, size);
    mem_set_attr(src, size, MA_LOCKED, 0);
    set_perm(src, size, PERM_RW);
    R_SUCCEED();
}
u32 svc_unmap_memory(u64 dst, u64 src, u64 size) {
    u32 r;
    SNX_ZONE_TV(z_munmap, "kern unmap memory", (u64)size, "%llx bytes at %llx", (unsigned long long)size,
                (unsigned long long)dst);
    pm_lock(&g_host.svcmem.map_lk);
    r = svc_unmap_memory_impl(dst, src, size);
    if (R_SUCCEEDED(r)) map_view_del(dst);
    pm_unlock(&g_host.svcmem.map_lk);
    if (r) SNX_ZONE_TEXT(z_munmap, "refused %x", r);
    return r;
}

/* svcMapProcessMemory: a view of a process's memory at dst, shared code read and written, src staying as it is. The
   one process here is the caller's own, which mods for Atmosphère map their code through to patch it (exlaunch's
   RwPages): the view and the code are the same pages with the alias pool, and a copy written back at the unmap
   without. Either way the code compiled from src is stale once the view goes (mem_alias_unmap) */
static u32 check_process_memory(u64 dst, u32 process, u64 src, u64 size) {
    KObj* p;
    R_UNLESS(!((dst | src) & 0xFFF), SNX_RC_SVC_INVALID_ADDRESS);
    R_UNLESS(size && !(size & 0xFFF), SNX_RC_SVC_INVALID_SIZE);
    R_UNLESS(dst + size > dst && src + size > src, SNX_RC_SVC_INVALID_CURRENT_MEMORY);
    p = h_get_ref(process, KO_PROCESS);
    R_UNLESS(p, SNX_RC_SVC_INVALID_HANDLE);
    kobj_unref(p);
    R_UNLESS(can_contain(dst, size, MS_SHAREDCODE), SNX_RC_SVC_INVALID_MEMORY_REGION);
    R_UNLESS(in_region(src, size, 0, AS_END), SNX_RC_SVC_INVALID_CURRENT_MEMORY);
    R_SUCCEED();
}
u32 svc_map_process_memory(u64 dst, u32 process, u64 src, u64 size) {
    u32 r;
    int i;
    SNX_ZONE_TV(z_mp, "kern map process", (u64)size, "%llx bytes, %llx -> %llx", (unsigned long long)size,
                (unsigned long long)src, (unsigned long long)dst);
    R_TRY(check_process_memory(dst, process, src, size));
    R_UNLESS(range_ok(src, size, 0, MSF_CAN_MAP_PROCESS, ANY, ~0u, 0), SNX_RC_SVC_INVALID_CURRENT_MEMORY);
    R_UNLESS(range_ok(dst, size, MS_FREE, 0, ANY, ~0u, 0), SNX_RC_SVC_INVALID_CURRENT_MEMORY);
    R_TRY(mem_result(mem_alias_begin(src, size)));
    r = mem_result(mem_alias_map(dst, src, size, MS_SHAREDCODE, PERM_RW));
    if (R_FAILED(r)) {
        mem_alias_end(src, size);
        return r;
    }
    /* the view of code keeps src as it is now, before anything is written through it (svc_code_line) */
    pm_lock(&g_host.svcmem.views_lk);
    for (i = 0; i < KCODEVIEW_MAX && g_hle.svcmem.views[i].size; i++) {}
    if (i < KCODEVIEW_MAX) {
        KCodeView* v = &g_hle.svcmem.views[i];
        v->dst = dst;
        v->src = src;
        v->size = size;
        v->snap = (u8*)malloc((size_t)size);
        if (v->snap) memcpy(v->snap, GP(src), (size_t)size);
    } else
        WARN_LIMIT(1, "kernel: more than %d views of code at once: their flushes recompile what they cover\n",
                   KCODEVIEW_MAX);
    pm_unlock(&g_host.svcmem.views_lk);
    SNX_ZONE_TEXT(z_mp, i < KCODEVIEW_MAX ? "a code view is kept" : "no view slot, flushes recompile");
    R_SUCCEED();
}
u32 svc_unmap_process_memory(u64 dst, u32 process, u64 src, u64 size) {
    int i;
    SNX_ZONE_TV(z_up, "kern unmap process", (u64)size, "%llx bytes at %llx", (unsigned long long)size,
                (unsigned long long)dst);
    R_TRY(check_process_memory(dst, process, src, size));
    R_UNLESS(range_ok(dst, size, MS_SHAREDCODE, 0, PERM_RW, ~0u, 0), SNX_RC_SVC_INVALID_CURRENT_MEMORY);
    R_UNLESS(range_ok(src, size, 0, MSF_CAN_MAP_PROCESS, ANY, ~0u, 0), SNX_RC_SVC_INVALID_CURRENT_MEMORY);
    mem_alias_unmap(dst, size, src);
    SNX_ZONE_TEXT(z_up, "compiled code from %llx is stale", (unsigned long long)src);
    mem_alias_end(src, size);
    pm_lock(&g_host.svcmem.views_lk);
    for (i = 0; i < KCODEVIEW_MAX; i++)
        if (g_hle.svcmem.views[i].size && g_hle.svcmem.views[i].dst == dst) {
            free(g_hle.svcmem.views[i].snap);
            memset(&g_hle.svcmem.views[i], 0, sizeof g_hle.svcmem.views[i]);
            break;
        }
    pm_unlock(&g_host.svcmem.views_lk);
    R_SUCCEED();
}

/* ============================================================ code memory of the process */
/* svcSetProcessMemoryPermission, svcMapProcessCodeMemory and svcUnmapProcessCodeMemory (0x73, 0x77 and 0x78), the
   trio a JIT uses. MapProcessCodeMemory makes an AliasCode view of the caller's own normal read-write memory and
   locks the source, as the console's KPageTable::MapCodeMemory does: the source becomes kernel-read and unmapped to
   the guest, the view is unmapped until SetProcessMemoryPermission gives it read-execute, and UnmapProcessCodeMemory
   puts the source back to read-write. The view is the source's same pages with the alias pool (a copy of them without
   one, written back at the unmap), so no guard page is needed around it: the console maps exactly the range it was
   given, where ldr:ro's mem_map_code keeps one on each side */
/* the permission SetProcessMemoryPermission takes: none, read, read-write and read-execute, as the console's
   IsValidProcessMemoryPermission has them (execute alone and write alone are not among them) */
static int code_perm(u32 perm) { return perm == PERM_NONE || perm == PERM_R || perm == PERM_RW || perm == PERM_RX; }
/* the state of a code block that takes the permission perm: a read-write one is code data, and the console's FlagCode
   is gone from it, so the call sets execute once per mapping (map, unmap, write, map again) */
static u32 code_state(u32 state, u32 perm) {
    if (!(perm & PERM_W)) return state;
    return state == MS_CODE ? MS_CODEDATA : MS_ALIASCODEDATA;
}
/* the permission of each code block of [a, a + size), and read-write the state its data form */
static void set_code_perm(u64 a, u64 size, u32 perm) {
    u64 end = a + size;
    while (a < end) {
        MemBlock b;
        mem_query(a, &b);
        u64 hi = b.addr + b.size < end ? b.addr + b.size : end;
        mem_set_state(a, hi - a, code_state(b.state, perm), perm);
        a = hi;
    }
}
/* a code view may go anywhere the process's address space leaves free outside the heap, the alias region and the
   kernel's pages, as the console's CanContain(AliasCode) has it */
static int can_contain_code(u64 a, u64 size) {
    return can_contain(a, size, MS_ALIASCODE) && !overlaps(a, size, KERN_BASE, KERN_END - KERN_BASE);
}
/* both addresses page-aligned, the size whole pages, neither range wrapping (InvalidAddress, InvalidSize,
   InvalidCurrentMemory) */
static u32 check_code_range(u64 dst, u64 src, u64 size) {
    R_UNLESS(!((dst | src) & 0xFFF), SNX_RC_SVC_INVALID_ADDRESS);
    R_UNLESS(size && !(size & 0xFFF), SNX_RC_SVC_INVALID_SIZE);
    R_UNLESS(dst + size > dst && src + size > src, SNX_RC_SVC_INVALID_CURRENT_MEMORY);
    R_SUCCEED();
}
/* svcSetProcessMemoryPermission: none, read, read-write or read-execute on the process's code, whose blocks
   must carry FlagCode and no attribute (the console checks the state and the attribute; a read-write result is code
   data, and no longer takes this call) */
u32 svc_set_process_mem_perm(u32 process, u64 addr, u64 size, u32 perm) {
    KObj* p;
    u32 r = 0;
    R_TRY(check_range(addr, size));
    R_UNLESS(code_perm(perm), SNX_RC_SVC_INVALID_NEW_MEMORY_PERMISSION);
    p = h_get_ref(process, KO_PROCESS);
    R_UNLESS(p, SNX_RC_SVC_INVALID_HANDLE);
    kobj_unref(p);
    pm_lock(&g_host.svcmem.map_lk);
    if (!in_region(addr, size, 0, AS_END) || !range_ok(addr, size, 0, MSF_CODE, ANY, ~0u, 0))
        r = SNX_RC_SVC_INVALID_CURRENT_MEMORY;
    else
        set_code_perm(addr, size, perm);
    pm_unlock(&g_host.svcmem.map_lk);
    return r;
}
/* svcMapProcessCodeMemory: the process's normal read-write memory at src becomes the AliasCode view at dst, with no
   permission, and src is locked and unmapped to the guest until the view goes. The dst must be free, in the address
   space outside the heap, the alias region and the kernel's pages; src keeps the view's pages (the alias pool). The
   views a run keeps at once are this runtime's table (KMAPVIEW_MAX): past it the call is refused rather than made
   with nothing to record its source */
u32 svc_map_process_code_memory(u32 process, u64 dst, u64 src, u64 size) {
    KObj* p;
    u32 r = 0;
    R_TRY(check_code_range(dst, src, size));
    p = h_get_ref(process, KO_PROCESS);
    R_UNLESS(p, SNX_RC_SVC_INVALID_HANDLE);
    kobj_unref(p);
    pm_lock(&g_host.svcmem.map_lk);
    int slot = map_view_slot();
    /* the console's order: the source is in the address space, the destination's region takes code, the source is
       normal read-write memory, and the destination is free */
    if (!in_region(src, size, 0, AS_END))
        r = SNX_RC_SVC_INVALID_CURRENT_MEMORY;
    else if (!can_contain_code(dst, size)) /* the SVC's own check, InvalidCurrentMemory, before the page table's */
        r = SNX_RC_SVC_INVALID_CURRENT_MEMORY;
    else if (!range_ok(src, size, MS_NORMAL, 0, PERM_RW, ~0u, 0))
        r = SNX_RC_SVC_INVALID_CURRENT_MEMORY;
    else if (!range_ok(dst, size, MS_FREE, 0, ANY, ~0u, 0))
        r = SNX_RC_SVC_INVALID_CURRENT_MEMORY;
    else if (slot < 0) {
        WARN_LIMIT(4,
                   "svcMapProcessCodeMemory: all %d views are in use, the game gets OutOfResource (%#x): a code view "
                   "would have no source to give its pages back to\n",
                   KMAPVIEW_MAX, SNX_RC_SVC_OUT_OF_RESOURCE);
        r = SNX_RC_SVC_OUT_OF_RESOURCE;
    } else {
        r = mem_result(mem_alias_begin(src, size));
        if (!r) {
            r = mem_result(mem_alias_map(dst, src, size, MS_ALIASCODE, PERM_NONE));
            if (r) mem_alias_end(src, size);
        }
        if (!r) {
            set_perm(src, size, PERM_NONE);
            mem_set_attr(src, size, MA_LOCKED, MA_LOCKED);
            map_view_set(slot, dst, src, size);
        }
    }
    pm_unlock(&g_host.svcmem.map_lk);
    return r;
}
/* svcUnmapProcessCodeMemory: the view at dst goes, and src goes back to read-write and unlocked. Every page of dst
   must be one of src's, which the runtime keeps from the map (the console compares the page group); src keeps what
   was written through the view when the host has no pool, as the console's same pages would */
u32 svc_unmap_process_code_memory(u32 process, u64 dst, u64 src, u64 size) {
    KObj* p;
    int slots[2] = {-1, -1};
    u32 r = 0;
    R_TRY(check_code_range(dst, src, size));
    p = h_get_ref(process, KO_PROCESS);
    R_UNLESS(p, SNX_RC_SVC_INVALID_HANDLE);
    kobj_unref(p);
    pm_lock(&g_host.svcmem.map_lk);
    /* the console's order: the source is in the address space, the destination's region takes code, the source is
       the locked normal memory of a view, the destination is a code view, and the view's pages are the source's. A
       range can be part of a view: the console unmaps what it is given */
    if (!in_region(src, size, 0, AS_END))
        r = SNX_RC_SVC_INVALID_CURRENT_MEMORY;
    else if (!can_contain_code(dst, size)) /* the SVC's own check, InvalidCurrentMemory, before the page table's */
        r = SNX_RC_SVC_INVALID_CURRENT_MEMORY;
    else if (!range_ok(src, size, MS_NORMAL, 0, PERM_NONE, ~0u, MA_LOCKED))
        r = SNX_RC_SVC_INVALID_CURRENT_MEMORY;
    else if (!code_view_ok(dst, size, MA_PERMISSION_LOCKED))
        r = SNX_RC_SVC_INVALID_CURRENT_MEMORY;
    else if (!code_pages_owned(dst, src, size))
        r = SNX_RC_SVC_INVALID_MEMORY_REGION;
    else if (map_view_cut_slots(dst, size, slots) < 0) {
        WARN_LIMIT(4,
                   "svcUnmapProcessCodeMemory: all %d views are in use, the game gets OutOfResource (%#x): the "
                   "view's remaining part would have no entry\n",
                   KMAPVIEW_MAX, SNX_RC_SVC_OUT_OF_RESOURCE);
        r = SNX_RC_SVC_OUT_OF_RESOURCE;
    } else {
        r = mem_result(mem_alias_unmap(dst, size, src));
        if (!r) {
            mem_alias_end(src, size);
            mem_set_attr(src, size, MA_LOCKED, 0);
            set_perm(src, size, PERM_RW);
            map_view_cut(dst, size, slots);
        }
    }
    pm_unlock(&g_host.svcmem.map_lk);
    return r;
}

/* A line a flush names through a view or in the code it shows changed when its bytes differ from a view's
   snapshot. A mod may flush its whole view after a few writes (exlaunch's RwPages), as a cache line that didn't
   change costs the console nothing: here such a line keeps its compiled code.

   Several views can show the same code at once: exlaunch keeps a view of each module's whole code, and maps one more
   page of it for each hook it writes. On the console they are all the same pages. Without the pool each view is a
   copy, so a write through one of them is in that copy only: every view of the line is read, the bytes each of them
   changed go into the code, and then every copy and snapshot gets the code as it is now, as one page would show
   it */
int svc_code_line(u64 addr, u64* code) {
    int i, j, r = 0, found = 0, copies = !mem_pool_active();
    u64 line;
    addr &= ~(u64)63;
    line = addr;
    pm_lock(&g_host.svcmem.views_lk);
    for (i = 0; i < KCODEVIEW_MAX; i++) { /* the line in the code, when the flush names it through a view */
        const KCodeView* v = &g_hle.svcmem.views[i];
        if (v->size && addr - v->dst < v->size) {
            line = v->src + (addr - v->dst);
            break;
        }
    }
    *code = line;
    /* views are whole pages, so a view that shows any of the line shows all 64 bytes of it */
    if (copies) {
        u8* to = GP(line);
        u8 before[64];
        for (i = 0; i < KCODEVIEW_MAX; i++) { /* the bytes each copy wrote go into the code */
            const KCodeView* v = &g_hle.svcmem.views[i];
            u64 at = line - v->src;
            const u8 *view, *kept;
            if (!v->size || at >= v->size) continue;
            if (!found) memcpy(before, to, 64);
            found = 1;
            view = GP(v->dst + at);
            /* nothing kept to compare with: what differs from the code as the flush found it, so a stale copy doesn't
               undo what another view wrote */
            kept = v->snap ? v->snap + at : before;
            /* by byte, as two copies may each change a part of the line before one flush */
            for (j = 0; j < 64; j++)
                if (view[j] != kept[j]) to[j] = view[j];
        }
    }
    for (i = 0; i < KCODEVIEW_MAX; i++) { /* the code against what each view kept, and each copy made the code */
        KCodeView* v = &g_hle.svcmem.views[i];
        u64 at = line - v->src;
        const u8* src = GP(line);
        if (!v->size || at >= v->size) continue;
        found = 1;
        if (!v->snap) { /* nothing kept to compare with: it may have changed */
            r = 1;
        } else if (memcmp(v->snap + at, src, 64)) {
            memcpy(v->snap + at, src, 64); /* what is there to run */
            r = 1;
        }
        if (copies) memcpy(GP(v->dst + at), src, 64);
    }
    pm_unlock(&g_host.svcmem.views_lk);
    return found ? r : -1; /* a line no view knows: it may have changed */
}

/* ============================================================ QueryMemory */
/* svcQueryMemory: the block at addr as the console's MemoryInfo (base, size, the state's low byte, attributes,
   permission, IPC and device reference counts), into info */
u32 svc_query(u64 info, u64 addr) {
    MemBlock b;
    u32 w[6];
    R_UNLESS(user_writable(info, 0x28), SNX_RC_SVC_INVALID_POINTER);
    mem_query(addr, &b);
    w[0] = b.state & 0xFF;
    w[1] = b.attr;
    w[2] = b.perm;
    w[3] = b.ipc;
    w[4] = b.dev;
    w[5] = 0;
    snx_le32_array(w, 6);
    gw64(info, b.addr);
    gw64(info + 8, b.size);
    memcpy(GP(info + 16), w, sizeof w);
    R_SUCCEED();
}

/* ============================================================ shared memory */
/* A service's shared memory is pages of the alias pool from its creation: the service writes them through host, and
   each guest mapping maps the same pages, as many at once as the game makes, each holding a reference to the object
   until it is unmapped (as the console's process does). Without the pool (Windows) host is memory of its own until
   the game maps it, once: the mapping is a copy, kshmem_ptr gives the service the guest's pages while it lasts, and
   unmapping copies them back */
static u64 shm_whole(const KShmem* s) { return (s->size + 0xFFF) & ~0xFFFull; }
void kshmem_destroy(KObj* o) {
    KShmem* s = (KShmem*)o;
    if (s->pool)
        mem_pool_host_free(s->host, s->pool - 1, shm_whole(s));
    else
        free(s->host);
    pm_lock(&g_host.kernel.pool_lk);
    POOL_PUT(s);
    pm_unlock(&g_host.kernel.pool_lk);
}
/* with no reference: the first handle takes one, or the service that keeps it. The object is from g_hle.svcmem.shmems
   (KSHMEM_MAX), its pages (host) of the size the service asks for its own */
KShmem* kshmem_new(u64 size, const char* name) {
    KShmem* s;
    u64 off;
    pm_lock(&g_host.kernel.pool_lk);
    s = (KShmem*)POOL_TAKE(g_hle.svcmem.shmems, g_hle.svcmem.shmem_next, "shared memories");
    s->o.type = KO_SHMEM;
    pm_unlock(&g_host.kernel.pool_lk);
    s->size = size;
    if ((s->host = mem_pool_host(shm_whole(s), &off)) != NULL)
        s->pool = off + 1;
    else if (!(s->host = (u8*)calloc(1, (size_t)shm_whole(s))))
        fatal("Out of memory for the shared memory %s", name);
    kobj_set_name(&s->o, name);
    s->perm = PERM_RW;
    return s;
}
u8* kshmem_ptr(KShmem* s) {
    u64 a;
    if (s->pool) return s->host;
    a = atomic_load_explicit(&s->gaddr, memory_order_acquire);
    return a ? GP(a) : s->host;
}
/* a mapping of the pool's pages, and of plain shared pages past the object for a larger size; the reference it
   holds is the one h_get_ref took */
static u32 shm_map_pool(KShmem* s, u64 addr, u64 size, u32 perm) {
    u64 whole = shm_whole(s);
    int m;
    R_TRY(mem_result(mem_map_pool(addr, s->pool - 1, whole, MS_SHARED, perm)));
    if (size > whole && (m = mem_map(addr + whole, size - whole, MS_SHARED, perm)) != 0) {
        mem_unmap(addr, whole);
        R_THROW(mem_result(m));
    }
    R_SUCCEED();
}
/* svcMapSharedMemory: read or read-write within what its owner allows (InvalidNewMemoryPermission), where shared
   memory may go (InvalidMemoryRegion), on free pages. The console wants the object's own size (InvalidSize); the
   runtime's sizes are its own guesses at the services', so another size is logged and the mapping covers at least the
   whole object. Without the pool, one mapping at a time (InvalidState for a second): the game maps each once. The
   services' side moves from the host copy to the guest's pages under g_klock, where they are published */
/* svcCreateSharedMemory: an object the game makes for itself and maps with svcMapSharedMemory. The size is a multiple
   of the page, and the owner's permission is the one a mapping is held to, because nothing here is another process */
u32 svc_shm_new(u64 size, u32 owner_perm, u32 remote_perm, KShmem** out) {
    KShmem* s;
    (void)remote_perm;
    *out = NULL;
    if (!size || (size & 0xFFF)) return SNX_RC_SVC_INVALID_SIZE;
    if (owner_perm != PERM_R && owner_perm != PERM_RW) return SNX_RC_SVC_INVALID_NEW_MEMORY_PERMISSION;
    s = kshmem_new(size, "svcCreateSharedMemory");
    s->perm = owner_perm;
    *out = s;
    return 0;
}
u32 svc_map_shm(u32 h, u64 addr, u64 size, u32 perm) {
    u32 r = check_range(addr, size);
    KShmem* s;
    u64 none = 0, whole;
    int m;
    if (r) return r;
    if (perm != PERM_R && perm != PERM_RW) R_THROW(SNX_RC_SVC_INVALID_NEW_MEMORY_PERMISSION);
    s = (KShmem*)h_get_ref(h, KO_SHMEM);
    R_UNLESS(s, SNX_RC_SVC_INVALID_HANDLE);
    whole = shm_whole(s);
    if (size != whole) {
        WARN_LIMIT(4, "kernel: the game maps the shared memory %s as 0x%llx bytes, which is 0x%llx: mapping 0x%llx\n",
                   s->o.name, (unsigned long long)size, (unsigned long long)whole,
                   (unsigned long long)(size > whole ? size : whole));
        if (size < whole) size = whole;
    }
    if (!can_contain(addr, size, MS_SHARED))
        r = SNX_RC_SVC_INVALID_MEMORY_REGION;
    else if ((perm & ~s->perm) != 0)
        r = SNX_RC_SVC_INVALID_NEW_MEMORY_PERMISSION;
    else if (s->pool) {
        r = shm_map_pool(s, addr, size, perm);
        if (R_SUCCEEDED(r)) return r; /* the mapping keeps the reference */
    } else if (!atomic_compare_exchange_strong_explicit(&s->gsize, &none, size, memory_order_acq_rel,
                                                        memory_order_acquire))
        r = SNX_RC_SVC_INVALID_STATE;
    else if ((m = mem_map(addr, size, MS_SHARED, perm)) != 0) {
        r = m == -2 ? SNX_RC_SVC_OUT_OF_MEMORY : SNX_RC_SVC_INVALID_CURRENT_MEMORY;
        atomic_store_explicit(&s->gsize, 0, memory_order_release);
    } else {
        pm_lock(&g_host.kernel.klock);
        memcpy(GP(addr), s->host, (size_t)s->size);
        atomic_store_explicit(&s->gaddr, addr, memory_order_release);
        pm_unlock(&g_host.kernel.klock);
    }
    kobj_unref(&s->o);
    return r;
}
/* A shared memory mapped for the runtime's native SDK (nn/), as the SDK's own nn::os::MapSharedMemory would map it:
   at free pages where shared memory may go (outside the heap and alias regions), through svcMapSharedMemory with a
   handle that lives for the call. Another thread can take the pages between the search and the map, so a refusal
   for them searches again. The guest address, or 0 */
u64 kshmem_map_free(KShmem* s, u32 perm) {
    u64 size = (s->size + 0xFFF) & ~0xFFFull; /* the object's whole pages */
    /* the address space less the heap and alias regions: the gaps before, between and after them */
    int heap_first = HEAP_BASE < ALIAS_BASE;
    u64 first = heap_first ? HEAP_BASE : ALIAS_BASE, first_end = first + (heap_first ? HEAP_SIZE : ALIAS_SIZE);
    u64 second = heap_first ? ALIAS_BASE : HEAP_BASE, second_end = second + (heap_first ? ALIAS_SIZE : HEAP_SIZE);
    const u64 lo[3] = {AS_BASE, first_end, second_end}, hi[3] = {first, second, AS_END};
    u32 h = h_new(&s->o);
    if (!h) return 0;
    u64 at = 0;
    for (int tries = 0; tries < 8 && !at; tries++)
        for (int i = 0; i < 3 && !at; i++) {
            if (hi[i] <= lo[i] || hi[i] - lo[i] < size) continue;
            u64 a = mem_find_free(lo[i], hi[i], size, 0x1000);
            if (a && R_SUCCEEDED(svc_map_shm(h, a, size, perm))) at = a;
        }
    h_close(h);
    return at;
}
/* svcUnmapSharedMemory: only where the object is mapped (InvalidCurrentMemory elsewhere), all of what was mapped.
   With the pool, a mapping larger than the object goes with the size the game gives (at least the object's) */
u32 svc_unmap_shm(u32 h, u64 addr, u64 size) {
    u32 r = check_range(addr, size);
    KShmem* s;
    if (r) return r;
    s = (KShmem*)h_get_ref(h, KO_SHMEM);
    R_UNLESS(s, SNX_RC_SVC_INVALID_HANDLE);
    if (!can_contain(addr, size, MS_SHARED))
        r = SNX_RC_SVC_INVALID_MEMORY_REGION;
    else if (s->pool) {
        u64 whole = shm_whole(s), n = size > whole ? size : whole;
        /* the object's pages are checked and unmapped at once, so two threads can't both drop the mapping's
           reference */
        if ((n > whole && !range_ok(addr + whole, n - whole, MS_SHARED, 0, ANY, 0, 0)) ||
            mem_unmap_pool(addr, s->pool - 1, whole, MS_SHARED))
            r = SNX_RC_SVC_INVALID_CURRENT_MEMORY;
        else {
            if (n > whole) mem_unmap(addr + whole, n - whole);
            kobj_unref(&s->o); /* the mapping's */
        }
    } else if (atomic_load_explicit(&s->gaddr, memory_order_acquire) != addr)
        r = SNX_RC_SVC_INVALID_CURRENT_MEMORY;
    else {
        pm_lock(&g_host.kernel.klock);
        memcpy(s->host, GP(addr), (size_t)s->size);
        atomic_store_explicit(&s->gaddr, 0, memory_order_release);
        pm_unlock(&g_host.kernel.klock);
        mem_unmap(addr, atomic_load_explicit(&s->gsize, memory_order_acquire));
        atomic_store_explicit(&s->gsize, 0, memory_order_release);
    }
    kobj_unref(&s->o);
    return r;
}

/* ============================================================ transfer memory */
/* svcCreateTransferMemory: the source stays where it is, its permission lowered to perm and locked, until the
   object goes (tmem_destroy). A service reads it in place */
static u32 svc_tmem_new_impl(u64 addr, u64 size, u32 perm, KTmem** out) {
    KTmem* m;
    R_TRY(check_range(addr, size));
    if (perm != PERM_NONE && perm != PERM_R && perm != PERM_RW) R_THROW(SNX_RC_SVC_INVALID_NEW_MEMORY_PERMISSION);
    if (!in_region(addr, size, 0, AS_END) || !range_ok(addr, size, 0, MSF_CAN_TRANSFER, PERM_RW, ~0u, 0))
        R_THROW(SNX_RC_SVC_INVALID_CURRENT_MEMORY);
    pm_lock(&g_host.kernel.pool_lk);
    m = (KTmem*)POOL_TRY(g_hle.svcmem.tmems, g_hle.svcmem.tmem_next);
    if (m) m->o.type = KO_TMEM;
    pm_unlock(&g_host.kernel.pool_lk);
    if (!m) {
        WARN_LIMIT(4,
                   "svcCreateTransferMemory: all %d transfer memories are in use, the game gets OutOfResource (%#x)\n",
                   KHANDLED_MAX, SNX_RC_SVC_OUT_OF_RESOURCE);
        R_THROW(SNX_RC_SVC_OUT_OF_RESOURCE);
    }
    kobj_set_name(&m->o, "transfer memory");
    m->addr = addr;
    m->size = size;
    m->perm = perm;
    set_perm(addr, size, perm);
    mem_set_attr(addr, size, MA_LOCKED, MA_LOCKED);
    *out = m;
    R_SUCCEED();
}
u32 svc_tmem_new(u64 addr, u64 size, u32 perm, KTmem** out) {
    return svc_tmem_new_impl(addr, size, perm, out);
}
void tmem_destroy(KObj* o) {
    KTmem* m = (KTmem*)o;
    mem_set_attr(m->addr, m->size, MA_LOCKED, 0);
    set_perm(m->addr, m->size, PERM_RW);
    pm_lock(&g_host.kernel.pool_lk);
    POOL_PUT(m);
    pm_unlock(&g_host.kernel.pool_lk);
}

/* ============================================================ code memory */
/* svcCreateCodeMemory and svcControlCodeMemory, for games with a JIT: the source is locked, and the owner (read-write)
   and slave (executable) mappings are views of it, as MapMemory's is: with the alias pool all three are the same
   pages, so code the game writes through the owner is in the slave at once. Without the pool they are copies, the
   slave of the owner when it is mapped, and code written after the slave is mapped doesn't reach it. A KCodeMem, from
   g_hle.svcmem.codemems (KHANDLED_MAX) */
void kcodemem_destroy(KObj* o) {
    KCodeMem* c = (KCodeMem*)o;
    if (c->owner) mem_alias_unmap(c->owner, c->size, c->addr);
    if (c->slave) mem_alias_unmap(c->slave, c->size, 0);
    mem_alias_end(c->addr, c->size);
    mem_set_attr(c->addr, c->size, MA_LOCKED, 0);
    set_perm(c->addr, c->size, PERM_RW);
    pm_lock(&g_host.kernel.pool_lk);
    POOL_PUT(c);
    pm_unlock(&g_host.kernel.pool_lk);
}
static u32 svc_codemem_new_impl(u64 addr, u64 size, KObj** out) {
    KCodeMem* c;
    R_TRY(check_range(addr, size));
    if (!in_region(addr, size, 0, AS_END) || !range_ok(addr, size, 0, MSF_CAN_CODE_MEMORY, PERM_RW, ~0u, 0))
        R_THROW(SNX_RC_SVC_INVALID_CURRENT_MEMORY);
    R_TRY(mem_result(mem_alias_begin(addr, size)));
    pm_lock(&g_host.kernel.pool_lk);
    c = (KCodeMem*)POOL_TRY(g_hle.svcmem.codemems, g_hle.svcmem.codemem_next);
    if (c) c->o.type = KO_CODEMEM;
    pm_unlock(&g_host.kernel.pool_lk);
    if (!c) {
        WARN_LIMIT(4, "svcCreateCodeMemory: all %d code memories are in use, the game gets OutOfResource (%#x)\n",
                   KHANDLED_MAX, SNX_RC_SVC_OUT_OF_RESOURCE);
        mem_alias_end(addr, size);
        R_THROW(SNX_RC_SVC_OUT_OF_RESOURCE);
    }
    kobj_set_name(&c->o, "code memory");
    c->addr = addr;
    c->size = size;
    set_perm(addr, size, PERM_NONE);
    mem_set_attr(addr, size, MA_LOCKED, MA_LOCKED);
    *out = &c->o;
    R_SUCCEED();
}
u32 svc_codemem_new(u64 addr, u64 size, KObj** out) {
    return svc_codemem_new_impl(addr, size, out);
}
/* op 0 MapOwner (read-write), 1 MapSlave (read or read-execute), 2 UnmapOwner, 3 UnmapSlave */
u32 svc_codemem_control(KObj* o, u32 op, u64 addr, u64 size, u32 perm) {
    KCodeMem* c = (KCodeMem*)o;
    u64* at;
    u32 state;
    SNX_ZONE_TV(z_code, "kern code memory", (u64)op, "op %u, %llx bytes at %llx", op, (unsigned long long)size,
                (unsigned long long)addr);
    R_TRY(check_range(addr, size));
    R_UNLESS(op <= 3, SNX_RC_SVC_INVALID_ENUM_VALUE);
    state = op & 1 ? MS_CODEOUT : MS_GENCODE;
    at = op & 1 ? &c->slave : &c->owner;
    if (op == 0 && perm != PERM_RW) R_THROW(SNX_RC_SVC_INVALID_NEW_MEMORY_PERMISSION);
    if (op == 1 && perm != PERM_R && perm != PERM_RX) R_THROW(SNX_RC_SVC_INVALID_NEW_MEMORY_PERMISSION);
    R_UNLESS(can_contain(addr, size, state), SNX_RC_SVC_INVALID_MEMORY_REGION);
    R_UNLESS(size == c->size, SNX_RC_SVC_INVALID_SIZE);
    if (op < 2) {
        R_UNLESS(!*at, SNX_RC_SVC_INVALID_STATE);
        R_TRY(mem_result(mem_alias_map(addr, op == 1 && c->owner ? c->owner : c->addr, size, state, perm)));
        *at = addr;
        R_SUCCEED();
    }
    R_UNLESS(*at == addr, SNX_RC_SVC_INVALID_CURRENT_MEMORY);
    mem_alias_unmap(addr, size, op == 2 ? c->addr : 0);
    SNX_ZONE_TEXT(z_code, op == 3 ? "slave unmapped, code invalidated" : "owner unmapped");
    *at = 0;
    R_SUCCEED();
}

/* ============================================================ GetInfo */
/* RandomEntropy: four words fixed for the run, from the clock at their first use (splitmix64) */
static u64 entropy(u32 i) {
    u64* e = g_hle.svcmem.entropy;
    _Atomic int* made = &g_hle.svcmem.entropy_made;
    if (!atomic_load_explicit(made, memory_order_acquire)) {
        u64 s = plat_ns() ^ 0x9E3779B97F4A7C15ull, v[4];
        int k;
        for (k = 0; k < 4; k++) {
            u64 z = (s += 0x9E3779B97F4A7C15ull);
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
            v[k] = (z ^ (z >> 31)) | 1;
        }
        pm_lock(&g_host.kernel.klock);
        if (!atomic_load_explicit(&(*made), memory_order_relaxed)) {
            memcpy(e, v, sizeof v);
            atomic_store_explicit(made, 1, memory_order_release);
        }
        pm_unlock(&g_host.kernel.klock);
    }
    return e[i];
}
/* UserExceptionContextAddress: the process's local region, a kernel page of its own, made on first use */
static u64 process_local_region(void) {
    _Atomic u64* a = &g_hle.svcmem.local_region;
    u64 v = atomic_load_explicit(a, memory_order_acquire), none = 0;
    if (v) return v;
    v = kmem_alloc(0x1000, MS_TLS, PERM_RW);
    if (!atomic_compare_exchange_strong_explicit(a, &none, v, memory_order_acq_rel, memory_order_acquire)) {
        mem_unmap(v, 0x1000);
        v = none;
    }
    return v;
}
/* svcGetInfo (Eden's svc_info.cpp), the ids that ask about the process: subtype 0 (InvalidEnumValue otherwise) and
   the process's handle (InvalidHandle) */
static u32 process_info(u32 id, u64* out) {
    switch (id) {
        case 0: *out = g_hle.svcmem.core_mask; R_SUCCEED();
        case 1: *out = g_hle.svcmem.prio_mask; R_SUCCEED();
        case 2: *out = ALIAS_BASE; R_SUCCEED();
        case 3: *out = ALIAS_SIZE; R_SUCCEED();
        case 4: *out = HEAP_BASE; R_SUCCEED();
        case 5: *out = HEAP_SIZE; R_SUCCEED();
        case 6: *out = process_memory_total(); R_SUCCEED();
        case 7: *out = used_memory(); R_SUCCEED();
        case 12: *out = AS_BASE; R_SUCCEED();
        case 13: *out = AS_END - AS_BASE; R_SUCCEED();
        case 14: *out = STACK_BASE; R_SUCCEED();
        case 15: *out = STACK_SIZE; R_SUCCEED();
        case 16: *out = g_hle.kernel.sysres_size; R_SUCCEED();
        case 17: { /* no slab allocator here: the page tables the mapped memory would take, within the resource */
            u64 used = (used_memory() - g_hle.kernel.sysres_size) / 512;
            used = (used + 0xFFFF) & ~0xFFFFull;
            *out = used < g_hle.kernel.sysres_size ? used : g_hle.kernel.sysres_size;
            R_SUCCEED();
        }
        case 18: *out = g_hle.kernel.title_id; R_SUCCEED();
        case 20: *out = process_local_region(); R_SUCCEED();
        case 21: *out = process_memory_total() - g_hle.kernel.sysres_size; R_SUCCEED();
        case 22: *out = used_memory() - g_hle.kernel.sysres_size; R_SUCCEED();
        case 23: *out = 1; R_SUCCEED(); /* IsApplication */
        case 24: {                   /* FreeThreadCount */
            int live = kthread_live_count();
            *out = live < THREAD_MAX ? (u64)(THREAD_MAX - live) : 0;
            R_SUCCEED();
        }
        case 28: *out = 0; R_SUCCEED(); /* AliasRegionExtraSize: no extra alias region */
        /* No remote region or remote allocations in this runtime. */
        case 29:
        case 30:
        case 31:
        case 32: *out = 0; R_SUCCEED();
        case 33: *out = 0x1000; R_SUCCEED(); /* ProcessPageSize: guest pages, independent of host pages */
        case 36: *out = AS_END - AS_BASE; R_SUCCEED(); /* AddressSpaceSize: the process's whole address space */
        /* No shadow stack: the NPDM does not enable one, so the region is empty, at 0 with size 0 */
        case 37:
        case 38: *out = 0; R_SUCCEED();
        default: R_THROW(SNX_RC_SVC_INVALID_ENUM_VALUE);
    }
}
/* The rest of svcGetInfo; ResourceLimit (9), which makes a handle, is svc.c's */
u32 svc_get_info(u32 id0, u32 h, u64 id1, u64* out) {
    switch (id0) {
        case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 7: case 12: case 13: case 14: case 15: case 16:
        case 17:
        case 18:
        case 20:
        case 21:
        case 22:
        case 23:
        case 24:
        case 28:
        case 29:
        case 30:
        case 31:
        case 32:
        case 33:
        case 36:
        case 37:
        case 38: {
            KObj* p;
            R_UNLESS(!id1, SNX_RC_SVC_INVALID_ENUM_VALUE);
            if (h != H_CUR_PROC) {
                p = h_get_ref(h, KO_PROCESS);
                R_UNLESS(p, SNX_RC_SVC_INVALID_HANDLE);
                kobj_unref(p);
            }
            return process_info(id0, out);
        }
        case 8: *out = 0; R_SUCCEED(); /* DebuggerAttached */
        case 10:                    /* IdleTickCount: a core, or -1 for all of them */
            if (id1 != ~0ull && id1 >= NCORES) R_THROW(SNX_RC_SVC_INVALID_COMBINATION);
            R_UNLESS(!h, SNX_RC_SVC_INVALID_HANDLE);
            *out = 0;
            R_SUCCEED();
        case 11: /* RandomEntropy */
            R_UNLESS(!h, SNX_RC_SVC_INVALID_HANDLE);
            R_UNLESS(id1 < 4, SNX_RC_SVC_INVALID_COMBINATION);
            *out = entropy((u32)id1);
            R_SUCCEED();
        case 19: /* InitialProcessIdRange: the kernel's own processes */
            R_UNLESS(!h, SNX_RC_SVC_INVALID_HANDLE);
            R_UNLESS(id1 <= 1, SNX_RC_SVC_INVALID_COMBINATION);
            *out = id1 ? 0x50 : 1;
            R_SUCCEED();
        case 25:
        case 0xF0000002: { /* ThreadTickCount (0xF0000002 before 13.0.0): -1 for the thread's total, or a core's */
            KObj* t;
            if (id1 != ~0ull && id1 >= NCORES) R_THROW(SNX_RC_SVC_INVALID_COMBINATION);
            t = h_get_ref(h, KO_THREAD);
            R_UNLESS(t, SNX_RC_SVC_INVALID_HANDLE);
            kobj_unref(t);
            /* no per-thread CPU time is kept: the system tick stands in for it, the total and each core's */
            *out = guest_ticks();
            R_SUCCEED();
        }
        case 26: /* IsSvcPermitted: SynchronizePreemptionState (0x36) is the one SVC the call asks about */
            R_UNLESS(!h, SNX_RC_SVC_INVALID_HANDLE);
            R_UNLESS(id1 == 0x36, SNX_RC_SVC_INVALID_COMBINATION);
            *out = 1;
            R_SUCCEED();
        default:
            WARN_LIMIT(16, "svcGetInfo %x (sub-id %llx): unknown, InvalidEnumValue\n", id0, (unsigned long long)id1);
            R_THROW(SNX_RC_SVC_INVALID_ENUM_VALUE);
    }
}
