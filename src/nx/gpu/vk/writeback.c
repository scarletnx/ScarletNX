/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Reconcile a shader's mapped output with guest memory. The host may have written the guest range while the GPU was
   running: shader-changed bytes land only where the guest still holds the value the shader originally read. */
#include <stdlib.h>
#include <string.h>
#include "nx/gpu/gpu.h"
#include "nx/memory/mem.h"
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/plat.h"
#include "nx/runtime/platform/tracy.h"
#include "nx/gpu/vk/vk.h"
#include "common/utilities/bits.h"

/* Nested because a result can flush an overlapping render target while landing. */
static _Thread_local unsigned t_result_depth;
void vk_result_begin(void) { t_result_depth++; }
void vk_result_end(void) { t_result_depth--; }
int vk_result_landing(void) { return t_result_depth != 0; }

/* temporary writeback cost diagnosis: bytes compared (memcmp) vs bytes actually changed and written back */
static u64 g_wb_cmp_bytes, g_wb_chg_bytes;
void vk_writeback_diag(u64* cmp, u64* chg) {
    *cmp = g_wb_cmp_bytes;
    *chg = g_wb_chg_bytes;
}
/* draw_timing=1 (docs/dev/named-draws.md step 11): the nanoseconds of the landings' parts, the target flush before the
   first write, the writes, the page stamps, and the stamps' count and pages */
static u64 g_wbp_ns[3], g_wbp_stamps, g_wbp_stamp_pages;
void vk_writeback_parts(u64 ns[3], u64* stamps, u64* pages) {
    memcpy(ns, g_wbp_ns, sizeof g_wbp_ns);
    *stamps = g_wbp_stamps;
    *pages = g_wbp_stamp_pages;
    memset(g_wbp_ns, 0, sizeof g_wbp_ns);
    g_wbp_stamps = g_wbp_stamp_pages = 0;
}
static u64 wbp_now(void) { return g_settings.draw_timing ? plat_ns() : 0; }

/* whether [p, p + n) overlaps the guest's address space, where pages the GPU holds fault when read. From AS_BASE:
   under NCE g_mem is 0, and on Android what lies below the moved layout is the app's own (mem.c) */
static int in_guest(const u8* p, u32 n) {
    uintptr_t a = (uintptr_t)p;
    return a < (uintptr_t)GP(AS_SIZE) && a + n > (uintptr_t)GP(AS_BASE);
}

/* the bytes of [k, k + w) where res and org differ (w at most 8): eight at a time when there are eight */
static int granule_differs(const u8* res, const u8* org, u32 k, u32 w) {
    u64 a, b;
    if (w < 8) return memcmp(res + k, org + k, w) != 0;
    memcpy(&a, res + k, 8);
    memcpy(&b, org + k, 8);
    return a != b;
}

/* 0xFF in each byte of x that isn't zero, 0 in the others: each byte's low bit becomes the OR of its bits */
static u64 nonzero_bytes(u64 x) {
    x |= x >> 4;
    x |= x >> 2;
    x |= x >> 1;
    return (x & 0x0101010101010101ull) * 0xFF;
}

/* the bytes a result lands, in runs that go on across granules: [ws, we) is written when a byte after it is not */
typedef struct {
    u64 addr;
    const u8* res;
    u8* dst; /* guest memory in place, or NULL to write through gmem_write */
    u32 ws, we;
    u64 sa, sb; /* the run of pages written and not stamped yet, [sa, sb) */
} Landing;
/* other GPU virtual addresses can alias these guest pages: the pages written are stamped, a run of them at a time, as
   vk_write_runs stamps its runs. The whole range, up to 16 MiB for a 4-byte change, moved the generation of every
   texture over it: with guest memory copied (vk_memory=1), one game's textures took about 1,000 full checks a frame
   for a GPU write on their granules, and 94 with it imported */
static void land_stamp(Landing* l) {
    if (l->sb > l->sa) {
        const u64 t = wbp_now();
        gpu_mem_written_shader(l->sa, l->sb - l->sa);
        if (t) {
            g_wbp_ns[2] += plat_ns() - t;
            g_wbp_stamps++;
            g_wbp_stamp_pages += ((l->sb - 1) >> 12) - (l->sa >> 12) + 1;
        }
    }
    l->sa = l->sb = 0;
}
static void land_flush(Landing* l) {
    if (l->we == l->ws) return;
    g_wb_chg_bytes += l->we - l->ws;
    const u64 t = wbp_now();
    if (l->dst)
        memcpy(l->dst + l->ws, l->res + l->ws, l->we - l->ws);
    else
        gmem_write(l->addr + l->ws, l->res + l->ws, l->we - l->ws);
    if (t) g_wbp_ns[1] += plat_ns() - t;
    /* the pages written, for the stamp: a run on the stamp's last page or the next one goes on with it */
    const u64 a = l->addr + l->ws, b = l->addr + l->we;
    if (l->sb > l->sa && (a >> 12) <= ((l->sb - 1) >> 12) + 1)
        l->sb = b;
    else {
        land_stamp(l);
        l->sa = a, l->sb = b;
    }
}
static void land_add(Landing* l, u32 from, u32 to) {
    if (l->we != from) { /* not where the pending run ends: it is written, and a new one starts */
        land_flush(l);
        l->ws = from;
    }
    l->we = to;
}

void vk_write_changed_runs(u64 addr, const u8* res, const u8* org, u32 size, VkChangedRun run, void* user) {
    /* res and org are host copies: the shader's output read back into host-cached memory, and the bytes it started
       from, snapshotted when it was bound (buffer.c, compute.c, surface.c). Comparing them reads no guest page, so it
       can't fault on one the GPU holds. Only cur below reads guest memory, after vk_rt_before_write, which the first
       change takes: a result that changed nothing reads no guest memory, allocates and flushes nothing */
    u8* tmp = NULL;
    const u8* cur = NULL;
    u32 run_from = 0, run_to = 0; /* the run of changed granules */
    Landing l = {addr, res, NULL, 0, 0, 0, 0};
    int begun = 0, changed = 0;
    if (!size) return;
    /* A shader result lands only where its bytes differ from the snapshot taken when it was bound. The zone's time is
       the compare and land, its value the bytes; its text at the end says whether the shader changed any. */
    SNX_ZONE_V(z_wb, "vk pres writeback", size);
    if (in_guest(res, size) || in_guest(org, size)) fatal("vulkan: a storage result compared in guest memory");
    SNX_PLOT("vk pres writeback bytes", (double)size);
    g_wb_cmp_bytes += size;
    for (u32 i = 0; i < size;) {
        u32 end = size - i < 1024 ? size - i : 1024;
        end += i;
        /* Large storage bindings often change only a few bytes: the host's vectorized comparison of the two host
           copies skips their unchanged ranges, and guest memory is read only where the shader changed a byte */
        if (!memcmp(res + i, org + i, end - i)) {
            i = end;
            continue;
        }
        for (u32 k = i; k < end; k += 8) { /* i is a multiple of 1024, so granules start at multiples of 8 */
            u32 w = end - k < 8 ? end - k : 8;
            if (!granule_differs(res, org, k, w)) continue;
            if (run && run_to == k && run_to)
                run_to = k + w;
            else {
                if (run && run_to) run(user, run_from, run_to);
                run_from = k;
                run_to = k + w;
            }
            if (!begun) {
                begun = 1;
                vk_result_begin();
                /* the granules that changed land, not every byte of the range: a target there keeps its pixels */
                const u64 t = wbp_now();
                vk_rt_before_write(addr, size, 0);
                if (t) g_wbp_ns[0] += plat_ns() - t;
                l.dst = gmem_ptr(addr, size);
                cur = l.dst;
                if (!cur) {
                    tmp = malloc(size);
                    if (!tmp) fatal("Out of memory landing a shader storage buffer");
                    gmem_read(addr, tmp, size);
                    cur = tmp;
                }
            }
            /* the bytes the shader changed where guest memory still holds what it started from. A granule on one
               guest page is taken from the mask of those bytes: whole when all of them are (the shader's own outputs
               mostly change every byte: byte by byte, the merge was a tenth of one game's GPU thread), else a run of
               the mask at a time. A value that changes keeps some of its bytes (a float's exponent, a small integer's
               high bytes): those granules, byte by byte, were 3% of one game's renderer thread. One across a page
               the GPU may hold, byte by byte */
            if (w == 8 && ((addr + k) & 0xFFF) <= 0xFF8) {
                u64 a, b, c;
                memcpy(&a, res + k, 8);
                memcpy(&b, org + k, 8);
                memcpy(&c, cur + k, 8);
                u64 take = nonzero_bytes(a ^ b) & ~nonzero_bytes(c ^ b);
                if (take) changed = 1;
                while (take) { /* each run of taken bytes: from the lowest, to the first byte not taken after it */
                    u32 from = snx_ctz64(take) >> 3;
                    u32 to = from + (snx_ctz64(~(take >> (from * 8))) >> 3);
                    land_add(&l, k + from, k + to);
                    take = to < 8 ? take & (~0ull << (to * 8)) : 0;
                }
                continue;
            }
            for (u32 b = k; b < k + w; b++) {
                if (res[b] == org[b] || cur[b] != org[b]) continue;
                land_add(&l, b, b + 1);
                changed = 1;
            }
        }
        i = end;
    }
    if (run && run_to) run(user, run_from, run_to);
    land_flush(&l);
    land_stamp(&l);
    free(tmp);
    if (!changed) SNX_MSG("vk pres: a writeback changed no bytes", sizeof("vk pres: a writeback changed no bytes") - 1);
    SNX_ZONE_TEXT(z_wb, "%s, %u bytes compared", changed ? "shader changed bytes since its snapshot" : "shader changed no bytes", size);
    if (begun) vk_result_end();
}
void vk_write_changed(u64 addr, const u8* res, const u8* org, u32 size) {
    vk_write_changed_runs(addr, res, org, size, NULL, NULL);
}
void vk_write_changed_into(u8* cur, const u8* res, const u8* org, u32 size) {
    u32 k = 0;
    for (; k + 8 <= size; k += 8) { /* the take of vk_write_changed_runs, eight bytes at a time */
        u64 a, b, c;
        memcpy(&a, res + k, 8);
        memcpy(&b, org + k, 8);
        memcpy(&c, cur + k, 8);
        const u64 take = nonzero_bytes(a ^ b) & ~nonzero_bytes(c ^ b);
        c = (c & ~take) | (a & take);
        memcpy(cur + k, &c, 8);
    }
    for (; k < size; k++)
        if (res[k] != org[k] && cur[k] == org[k]) cur[k] = res[k];
}

u32 vk_write_runs(u64 addr, const u8* res, const VkRun* runs, u32 n, u32 since) {
    u32 conflicts = 0;
    if (!n) return 0;
    /* Why these runs land: a shader wrote them, and since tells whether the CPU wrote over them meanwhile. */
    SNX_ZONE_TV(z_wr, "vk pres writeback runs", runs[n - 1].to, "%s, %u runs, %u bytes",
                since ? "the CPU wrote over a shader result" : "shader result runs", n, runs[n - 1].to);
    SNX_PLOT("vk pres writeback bytes", (double)runs[n - 1].to);
    if (in_guest(res, runs[n - 1].to)) fatal("vulkan: a storage result landed from guest memory");
    /* first, before any of them writes a page: the runs the CPU wrote over since the shader's input was taken. On
       the console the GPU's store and the CPU's both reached memory, in an order the program left open; here the
       GPU's bytes land last. A run of bytes the CPU wrote and the shader did not is not touched */
    if (since)
        for (u32 i = 0; i < n; i++) {
            const u8* host = gmem_host(addr + runs[i].from, runs[i].to - runs[i].from);
            conflicts += host && vk_written_since(host, runs[i].to - runs[i].from, since) > 0;
        }
    vk_result_begin();
    for (u32 i = 0; i < n; i++) {
        u64 a = addr + runs[i].from, len = runs[i].to - runs[i].from;
        vk_rt_before_write(a, len, 1); /* the run is written whole */
        u8* dst = gmem_ptr(a, len);
        if (dst)
            memcpy(dst, res + runs[i].from, len);
        else
            gmem_write(a, res + runs[i].from, len);
    }
    /* other GPU virtual addresses can alias these guest pages: stamped once for each run of pages written. The runs
       are sorted and apart, and nothing here changes them: a landing inside this one rewrote them once, and a run that
       ended before it began was a stamp of 2^64 bytes, a walk of minutes under vk_lock (cmd.c's land_through) */
    for (u32 i = 0; i < n; i++)
        if (runs[i].to < runs[i].from || (i && runs[i].from < runs[i - 1].to))
            fatal("vulkan: a storage result's write runs changed while they landed (run %u: %u to %u)", i, runs[i].from,
                  runs[i].to);
    for (u32 i = 0; i < n;) {
        u64 a = addr + runs[i].from, b = addr + runs[i].to;
        for (i++; i < n && ((addr + runs[i].from) >> 12) <= ((b - 1) >> 12) + 1; i++) b = addr + runs[i].to;
        gpu_mem_written_shader(a, b - a);
    }
    vk_result_end();
    return conflicts;
}
