/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* docs/dev/gpu-draw-path.md step 7f, A1 to A3: a copy of the GPU MMU's table that the GPU reads, and the compare of
   its answers with the CPU's.

   The table has two levels, as nvdrv.c's does: 65,536 first-level words, each the block of the second level that
   holds its 4,096 pages, or none, and the blocks, each page's guest page number, or none. It is in host memory that
   the GPU reads, written at each change of a GPU mapping (vk_gmmu_table_changed, under the renderer's lock). A page
   reads as gmmu_translate answers for it: a queued map's run where the table has no entry yet, and no page where
   guest memory under a mapping was freed.

   With draw_state_check=1, each bank that a draw reads by address (render.c's cb_address) is a record: its guest GPU
   range, the CPU's answer (the mirror's address that the draw took, or its copy's), and the count of the write log's
   entries before it. The log has the submission's writes over guest memory, each with its bytes:
   - the runtime's (vk_mirror_runtime_wrote);
   - the held pages that the game's CPU wrote since the last sync or the last scan, whole: at the first record of each
     epoch of the write tracking (vk_mirror_scan_written), and over a copied bank's pages at its record
     (vk_mirror_scan_range);
   - the parts of a write or of a copied bank that a GPU owner holds, from the owner's resource (own.c).
   The copy path keeps some banks (REC_*), and the resolve does not compare them. At each submit one dispatch
   resolves each record through the table and the log, and counts the answers that are the CPU's and those that are
   not. Nothing the draws read changes.

   A copied bank whose words differ goes to a ring (GtCounts.q), not to a count. The renderer records behind the
   guest, and a copy reads guest memory as it is at the record: the game's CPU may have written the bank's pages after
   the write tracking took them in for the record's epoch, for its next submission. The mirror and the log hold the
   bytes of the epoch, so that copy is newer than they are. The tracking takes a page in once an epoch, so a write
   after that take shows only in the next epoch. Once the renderer's epoch is past the newest epoch at the record, the
   tracking has taken in every write before the record, and the bank counts as newer than its epoch where its pages
   were written after the record's clock, and as differing where they were not (vk_gmmu_resolve_submit).

   The table is read while the submission runs, so a change of a mapping during it can show as a difference */
#include <stdlib.h>
#include <stddef.h>
#include <string.h>
#include "common/platform/thread.h"
#include "nx/memory/mem.h"
#include "nx/memory/own.h"
#include "nx/gpu/vk/vk.h"
#include "nx/gpu/vk/descriptors.h"
#include "nx/gpu/vk/devmem.h"
#include "nx/hle/hle.h"
#include "nx/hle/services/nvdrv.h"
#include "nx/runtime/options.h"
#include "nx/runtime/platform/log.h"
#include "nx/gpu/vk/gmmu_resolve_spv.h" /* compiled from gmmu_resolve.comp by the build (cmake/glsl.cmake) */

enum { GT_BLOCKS = 2048, GT_PAGES = GMMU_L2_ENTRIES };
enum { GT_Q = 8192 }; /* the ring of copied banks that differ (gmmu_resolve.comp's Q_N) */
#define GT_NONE 0xFFFFFFFFu

/* GtRec.flags (gmmu_resolve.comp): the copy path keeps the bank */
enum {
    REC_OWNED_MANY = 4, /* more parts that a GPU owner holds than the log takes */
    REC_NO_GUEST = 8,   /* a GPU page with no guest page: the mirror holds none of its pages, as vk_mirror_read stops
                           at gmmu_run, and the game's CPU writes them in the submission */
    REC_NO_COPY = 16,   /* a page that the mirror has no copy of yet: its first copy is at the submission's end, after
                           the resolve */
    REC_LATER = 32,     /* the mirror took words of a later inline write over the bank in the submission (cbver.c's
                           vk_cbv_mirror_copy), newer than the draw's bytes, which the log can't take back */
};
typedef VkGtRec GtRec;
/* GtCounts.q: a copied bank whose words differ */
enum { Q_CPU_LO, Q_CPU_HI, Q_SIZE, Q_CLOCK, Q_GVA_LO, Q_GVA_HI, Q_WORDS, Q_EPOCH, Q_SEQ, Q_WIDTH = 10 };
/* GtEnt.pad0 */
enum {
    ENT_SCANNED = 1, /* pages that the game's CPU wrote */
    ENT_OWNED = 2,   /* parts that a GPU owner holds follow it, and its own bytes there are not filled */
    ENT_DEVICE = 4,  /* src is a device address (an owner's resource), not an offset in the log's bytes */
};
/* a write of the log: its guest range, and its bytes at src (an offset in the log's bytes, or ENT_DEVICE) */
typedef struct {
    u64 cpu, src;
    u32 size, pad0;
    u64 pad1;
} GtEnt;
typedef struct {
    u32 same, differ, covered, cov_diff, comp_same, unaligned, kept, walked, last_lo, last_hi;
    u32 nq, q[GT_Q][Q_WIDTH]; /* the copied banks that differ: their count, and the ring (Q_SEQ is the count + 1) */
} GtCounts;
typedef struct {
    u64 l1, pool, recs, log, counts, mirror;
    u64 slots, wlog, wbytes; /* MODE_BLOCKS: the composed banks' slots and the inline write log (vk_cbv_compose_flush) */
    u32 mode, nrec;
} GtParams;
enum { MODE_COMPARE = 1, MODE_BLOCKS = 2 }; /* gmmu_resolve.comp */

static struct {
    int on; /* 0 not made yet, 1 made, -1 off */
    VkBuffer buf[3];
    DevMem mem[3];
    u32* l1;
    u32* pool;
    GtCounts* counts;
    u64 addr[3];
    u32 nblocks;
    u64 full; /* the first-level entries that found no block left */
    /* the write log, under lk: any thread writes guest memory */
    PMutex lk;
    GtEnt* ent;
    u32 nent, capent;
    u8* bytes;
    u64 nbytes, capbytes;
    u32 epoch;           /* the write tracking's epoch of the last scan, + 1 (0: none) */
    u64 logged, scanned; /* entries and bytes a present, for the log */
    VkPipelineLayout layout;
    VkPipeline pipe;
    GtCounts seen; /* the counts at the last log */
    u64 staged;    /* the device address of this submission's records in staging, for the blocks' dispatch */
    u32 nstaged;
    /* the copies of inline write words into the mirror in this submission (vk_gmmu_copy_in): each one's guest range
       and its number, and each copied record's guest CPU range and the copies before it (rcpu, rsize, rcin) */
    u64 (*cin)[3];
    u32 ncin, capcin, cins;
    u64* rcpu;
    u32* rsize;
    u32* rcin;
    u64 later; /* the records marked REC_LATER, for the log */
    /* the ring's entries classified (GtCounts.q), and what they were: differing, their words and the last one's GPU
       address, newer than their epoch, and lost (the ring went round before they were read) */
    u32 qseen;
    u64 qdiff, qwords, qlast, qnewer, qlost;
} g_gt = {.lk = PMUTEX_INIT};

/* first-level entry i's block again, from the CPU's table: made where the CPU has one and this none */
static void fill_block(u32 i) {
    if (!atomic_load_explicit(&g_hle.nvdrv.gmmu[i], memory_order_acquire)) {
        g_gt.l1[i] = GT_NONE;
        return;
    }
    if (g_gt.l1[i] == GT_NONE) {
        if (g_gt.nblocks == GT_BLOCKS) {
            g_gt.full++;
            return;
        }
        g_gt.l1[i] = g_gt.nblocks++;
    }
    u32* b = g_gt.pool + (u64)g_gt.l1[i] * GT_PAGES;
    for (u32 j = 0; j < GT_PAGES; j++) {
        const u64 cpu = gmmu_translate((u64)i << (GMMU_L2_BITS + GMMU_PAGE_BITS) | (u64)j << GMMU_PAGE_BITS);
        b[j] = cpu ? (u32)(cpu >> GMMU_PAGE_BITS) : GT_NONE;
    }
}
int g_vk_gmmu_on;
static int make(void) {
    if (g_gt.on) return g_gt.on > 0;
    g_gt.on = -1;
    const u64 size[3] = {(u64)NV_GMMU_L1 * 4, (u64)GT_BLOCKS * GT_PAGES * 4, sizeof(GtCounts)};
    void* ptr[3];
    for (int k = 0; k < 3; k++) {
        const VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                       .size = size[k],
                                       .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                       .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
        const DevMemWant want = {.at = DM_CACHED, .mapped = 1, .own = 1};
        DevMemInfo info;
        if (!VK_OK(vk_buffer_create(&bi, &want, &g_gt.buf[k], &g_gt.mem[k], &info)) || !info.ptr) {
            LOG("vulkan: the GPU resolve is off (no host memory for the GPU MMU's table)\n");
            return 0;
        }
        ptr[k] = info.ptr;
        g_gt.addr[k] = vk_buffer_address(g_gt.buf[k]);
    }
    g_gt.l1 = ptr[0];
    g_gt.pool = ptr[1];
    g_gt.counts = ptr[2];
    memset(g_gt.counts, 0, sizeof *g_gt.counts);
    for (u32 i = 0; i < NV_GMMU_L1; i++) g_gt.l1[i] = GT_NONE;
    for (u32 i = 0; i < NV_GMMU_L1; i++) fill_block(i);
    const VkPushConstantRange push = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(GtParams)};
    const VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                           .pushConstantRangeCount = 1,
                                           .pPushConstantRanges = &push};
    if (!VK_OK(vkCreatePipelineLayout(g_vk.dev, &li, NULL, &g_gt.layout)) ||
        !VK_OK(snx_vk_compute_pipeline(g_vk.dev, vk_pipeline_cache(), g_gt.layout, gmmu_resolve_spv,
                                       gmmu_resolve_spv_size, &g_gt.pipe)))
        fatal("vulkan: cannot make the GPU MMU table's resolve");
    LOG("vulkan: the GPU resolve: the GPU MMU's table on the GPU, %u blocks of %u\n", g_gt.nblocks, GT_BLOCKS);
    g_vk_gmmu_on = g_gt.on = 1;
    return 1;
}
void vk_gmmu_table_changed(u64 gva, u64 size) {
    if (g_gt.on <= 0 || !size) return;
    const u64 first = gva >> (GMMU_L2_BITS + GMMU_PAGE_BITS),
              last = (gva + size - 1) >> (GMMU_L2_BITS + GMMU_PAGE_BITS);
    for (u64 i = first; i <= last && i < NV_GMMU_L1; i++) fill_block((u32)i);
}
/* guest bytes [cpu, cpu + n) into the log, as they are now */
static void log_add(u64 cpu, u64 n, u32 scanned) {
    if (!n || n > (64u << 20) || mem_mapped_run(cpu, n) != n) return;
    pm_lock(&g_gt.lk);
    if (g_gt.nent == g_gt.capent) {
        const u32 c = g_gt.capent ? g_gt.capent * 2 : 1024;
        GtEnt* grown = realloc(g_gt.ent, (size_t)c * sizeof *grown);
        if (!grown) fatal("Out of memory for the GPU MMU table's write log");
        g_gt.ent = grown;
        g_gt.capent = c;
    }
    if (g_gt.nbytes + n > g_gt.capbytes) {
        u64 c = g_gt.capbytes ? g_gt.capbytes * 2 : 1u << 20;
        while (c < g_gt.nbytes + n) c *= 2;
        u8* grown = realloc(g_gt.bytes, c);
        if (!grown) fatal("Out of memory for the GPU MMU table's write log");
        g_gt.bytes = grown;
        g_gt.capbytes = c;
    }
    OwnRange o[16]; /* the bytes the GPU owns through the owner's copy (own_stage): a plain read of them traps */
    const u32 owned = own_stage(cpu, n, g_gt.bytes + g_gt.nbytes, o, 16);
    if (owned > 16) {
        pm_unlock(&g_gt.lk);
        return;
    }
    if (g_gt.nent + 1 + owned > g_gt.capent) {
        const u32 c = g_gt.capent * 2 + 32;
        GtEnt* grown = realloc(g_gt.ent, (size_t)c * sizeof *grown);
        if (!grown) fatal("Out of memory for the GPU MMU table's write log");
        g_gt.ent = grown;
        g_gt.capent = c;
    }
    g_gt.ent[g_gt.nent++] = (GtEnt){
        .cpu = cpu, .src = g_gt.nbytes, .size = (u32)n, .pad0 = (scanned ? ENT_SCANNED : 0) | (owned ? ENT_OWNED : 0)};
    /* the owned parts after it, from their producers' resources on the GPU */
    for (u32 k = 0; k < owned; k++)
        g_gt.ent[g_gt.nent++] = (GtEnt){.cpu = o[k].addr,
                                        .src = vk_own_address(o[k].res, o[k].res_off),
                                        .size = (u32)o[k].size,
                                        .pad0 = ENT_DEVICE};
    g_gt.nbytes += (n + 15) & ~15ull;
    g_gt.logged++;
    pm_unlock(&g_gt.lk);
}
void vk_gmmu_log_write(u64 cpu, u64 n) {
    if (g_gt.on > 0) log_add(cpu, n, 0);
}
static void log_scanned(u64 cpu, u64 n) {
    g_gt.scanned += n / 4096;
    log_add(cpu, n, 1);
}
int vk_gmmu_resolve_on(void) { return vk_mirror_sync_on() && make(); }
VkGtRec* g_vk_gt_rec;
u32 g_vk_gt_nrec, g_vk_gt_caprec;
static void rec_grow(void);
void vk_gmmu_rec_grow(u32 need) {
    while (g_vk_gt_nrec + need > g_vk_gt_caprec) rec_grow();
}
void vk_gmmu_rec_compose(u64 gva, u32 size, u64 slot, u32 seq, u64 block) {
    if (g_vk_gt_nrec == g_vk_gt_caprec) rec_grow();
    g_vk_gt_rec[g_vk_gt_nrec++] =
        (GtRec){.gva = gva, .expect = slot, .block = block, .size = size, .served = 2, .clock = seq};
}
static void rec_grow(void) {
    {
        const u32 c = g_vk_gt_caprec ? g_vk_gt_caprec * 2 : 4096;
        GtRec* grown = realloc(g_vk_gt_rec, (size_t)c * sizeof *grown);
        u64* rcpu = grown ? realloc(g_gt.rcpu, (size_t)c * sizeof *rcpu) : NULL;
        if (rcpu) g_gt.rcpu = rcpu;
        u32* rsize = rcpu ? realloc(g_gt.rsize, (size_t)c * sizeof *rsize) : NULL;
        if (rsize) g_gt.rsize = rsize;
        u32* rcin = rsize ? realloc(g_gt.rcin, (size_t)c * sizeof *rcin) : NULL;
        if (!rcin) fatal("Out of memory for the GPU MMU table's records");
        g_gt.rcin = rcin;
        g_vk_gt_rec = grown;
        g_vk_gt_caprec = c;
    }
}
void vk_gmmu_rec_blind_many(const u64* gva, const u32* size, const u64* block, u64 mirror_addr, u32 n) {
    if (!n || !vk_gmmu_resolve_on()) return;
    while (g_vk_gt_nrec + n > g_vk_gt_caprec) rec_grow();
    GtRec* dst = &g_vk_gt_rec[g_vk_gt_nrec];
    for (u32 k = 0; k < n; k++)
        dst[k] = (GtRec){.gva = gva[k], .expect = mirror_addr, .block = block[k], .size = size[k], .served = 1};
    g_vk_gt_nrec += n;
}
void vk_gmmu_rec(u64 gva, u32 size, u64 expect, int served, u64 block) {
    if (!vk_gmmu_resolve_on()) return;
    if (g_vk_gt_nrec == g_vk_gt_caprec) rec_grow();
    if (!g_settings.draw_state_check) { /* the address alone */
        g_vk_gt_rec[g_vk_gt_nrec++] =
            (GtRec){.gva = gva, .expect = expect, .block = block, .size = size, .served = served != 0};
        return;
    }
    if (g_gt.epoch != vk_ww_epoch() + 1) { /* the CPU's writes that this epoch's checks know of */
        g_gt.epoch = vk_ww_epoch() + 1;
        vk_mirror_scan_written(log_scanned);
    }
    /* a copied bank: its pages that the game's CPU wrote since the scan of this epoch (the tracking can know of them
       now), and its bytes that a GPU owner holds (the copy took them from the owner's resource, so the log takes them
       from there too, newest) */
    const u64 cpu = served ? 0 : gmmu_translate(gva);
    if (cpu && gmmu_run(gva, size, &(u64){0}) == size) vk_mirror_scan_range(cpu, size, log_scanned);
    OwnRange o[16];
    const u32 owned = cpu ? own_lookup(cpu, size, o, 16) : 0;
    pm_lock(&g_gt.lk);
    if (owned <= 16 && g_gt.nent + owned > g_gt.capent) {
        const u32 c = g_gt.capent * 2 + 32;
        GtEnt* grown = realloc(g_gt.ent, (size_t)c * sizeof *grown);
        if (!grown) fatal("Out of memory for the GPU MMU table's write log");
        g_gt.ent = grown;
        g_gt.capent = c;
    }
    for (u32 k = 0; owned <= 16 && k < owned; k++)
        g_gt.ent[g_gt.nent++] = (GtEnt){.cpu = o[k].addr,
                                        .src = vk_own_address(o[k].res, o[k].res_off),
                                        .size = (u32)o[k].size,
                                        .pad0 = ENT_DEVICE};
    const u32 log = g_gt.nent;
    pm_unlock(&g_gt.lk);
    u32 flags = owned > 16 ? REC_OWNED_MANY : 0;
    for (u64 pg = gva >> 12, pe = (gva + (size ? size : 1) - 1) >> 12; !served && !flags && pg <= pe; pg++)
        if (!gmmu_translate(pg << 12)) flags |= REC_NO_GUEST;
    if (!served && !(flags & REC_NO_GUEST) && !vk_mirror_synced(cpu, size)) flags |= REC_NO_COPY;
    g_gt.rcpu[g_vk_gt_nrec] = served || flags ? 0 : cpu;
    g_gt.rsize[g_vk_gt_nrec] = size;
    g_gt.rcin[g_vk_gt_nrec] = g_gt.cins;
    g_vk_gt_rec[g_vk_gt_nrec++] = (GtRec){.gva = gva,
                                    .expect = expect,
                                    .block = block,
                                    .size = size,
                                    .log = log,
                                    .served = served != 0,
                                    .flags = flags,
                                    .cpu = cpu && gmmu_run(gva, size, &(u64){0}) == size ? cpu : 0,
                                    .clock = vk_ww_now(),
                                    .epoch = vk_ww_epoch_newest()};
}
void vk_gmmu_copy_in(u64 cpu, u64 size) {
    if (g_gt.on <= 0 || !g_settings.draw_state_check || !size) return;
    if (g_gt.ncin == g_gt.capcin) {
        const u32 c = g_gt.capcin ? g_gt.capcin * 2 : 256;
        u64(*grown)[3] = realloc(g_gt.cin, (size_t)c * sizeof *grown);
        if (!grown) fatal("Out of memory for the GPU MMU table's copies of inline words");
        g_gt.cin = grown;
        g_gt.capcin = c;
    }
    g_gt.cin[g_gt.ncin][0] = cpu;
    g_gt.cin[g_gt.ncin][1] = size;
    g_gt.cin[g_gt.ncin++][2] = g_gt.cins + 1;
}
void vk_gmmu_copy_in_end(void) {
    if (g_gt.ncin && g_gt.cin[g_gt.ncin - 1][2] == g_gt.cins + 1) g_gt.cins++;
}
/* the copied records that a later copy of inline words into the mirror came over (REC_LATER): the mirror the resolve
   reads holds those words, which no log entry before the record can take back */
static void mark_later(void) {
    for (u32 i = 0; i < g_vk_gt_nrec && g_gt.ncin; i++) {
        const u64 a = g_gt.rcpu[i], e = a + g_gt.rsize[i];
        if (!a || g_vk_gt_rec[i].served || g_vk_gt_rec[i].flags) continue;
        for (u32 k = 0; k < g_gt.ncin; k++)
            if (g_gt.cin[k][2] > g_gt.rcin[i] && g_gt.cin[k][0] < e && a < g_gt.cin[k][0] + g_gt.cin[k][1]) {
                g_vk_gt_rec[i].flags |= REC_LATER;
                g_gt.later++;
                break;
            }
    }
    g_gt.ncin = 0;
    g_gt.cins = 0;
}
/* the ring's entries whose record's newest epoch the calling thread's checks are past: a bank whose pages the game's CPU wrote after its
   record's clock is newer than its epoch, any other differs. The tracking's answer -1 (it can't tell) counts as
   differing. The entries are in the order of their records, so the first one not ready stops it */
static void classify(void) {
    vk_devmem_invalidate(g_gt.mem[2], 0, VK_WHOLE_SIZE);
    const u32 n = g_gt.counts->nq, epoch = vk_ww_epoch();
    if (n - g_gt.qseen > GT_Q) { /* the ring went round: those entries are gone */
        g_gt.qlost += n - g_gt.qseen - GT_Q;
        g_gt.qseen = n - GT_Q;
    }
    for (; g_gt.qseen != n; g_gt.qseen++) {
        const u32* e = g_gt.counts->q[g_gt.qseen % GT_Q];
        if (e[Q_SEQ] != g_gt.qseen + 1 || (i32)(epoch - e[Q_EPOCH]) <= 0) break; /* not written yet, or too new */
        const u64 cpu = (u64)e[Q_CPU_HI] << 32 | e[Q_CPU_LO];
        if (cpu && vk_written_since(GP(cpu), e[Q_SIZE], e[Q_CLOCK]) > 0) {
            g_gt.qnewer++;
            continue;
        }
        g_gt.qdiff++;
        g_gt.qwords += e[Q_WORDS];
        g_gt.qlast = (u64)e[Q_GVA_HI] << 32 | e[Q_GVA_LO];
    }
}
void vk_gmmu_resolve_submit(void) {
    if (g_gt.on <= 0) return;
    if (g_settings.draw_state_check) {
        mark_later();
        classify();
    }
    pm_lock(&g_gt.lk);
    const u32 nent = g_gt.nent;
    const u64 nbytes = g_gt.nbytes;
    VkBuffer sb, eb = VK_NULL_HANDLE, bb = VK_NULL_HANDLE;
    u64 so, eo = 0, bo = 0;
    const u64 bytes = (u64)g_vk_gt_nrec * sizeof *g_vk_gt_rec;
    u8* p = g_vk_gt_nrec ? vk_stage(bytes, 16, &sb, &so) : NULL;
    u8* ep = p && nent ? vk_stage((u64)nent * sizeof *g_gt.ent, 16, &eb, &eo) : NULL;
    u8* bp = ep ? vk_stage(nbytes, 16, &bb, &bo) : NULL;
    if (p && (!nent || (ep && bp))) {
        memcpy(p, g_vk_gt_rec, bytes);
        if (nent) {
            memcpy(bp, g_gt.bytes, nbytes);
            const u64 at = vk_buffer_address(bb) + bo;
            GtEnt* e = (GtEnt*)ep;
            for (u32 i = 0; i < nent; i++) {
                e[i] = g_gt.ent[i];
                if (!(e[i].pad0 & ENT_DEVICE)) e[i].src += at;
            }
        }
    } else {
        p = NULL;
    }
    g_gt.nent = 0;
    g_gt.nbytes = 0;
    pm_unlock(&g_gt.lk);
    const u32 nrec = g_vk_gt_nrec;
    g_vk_gt_nrec = 0;
    g_gt.nstaged = 0;
    if (!p) {
        if (nrec) fatal("vulkan: no staging for the GPU resolve's %u records", nrec);
        return;
    }
    g_gt.staged = vk_buffer_address(sb) + so;
    g_gt.nstaged = nrec;
    if (!g_settings.draw_state_check) return;
    const GtParams pc = {.l1 = g_gt.addr[0],
                         .pool = g_gt.addr[1],
                         .recs = g_gt.staged,
                         .log = ep ? vk_buffer_address(eb) + eo : 0,
                         .counts = g_gt.addr[2],
                         .mirror = vk_mirror_address(),
                         .mode = MODE_COMPARE,
                         .nrec = nrec};
    VkCommandBuffer cb = vk_cmd();
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_gt.pipe);
    rec_CmdPushConstants(cb, g_gt.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    rec_CmdDispatch(cb, nrec < 65535 ? nrec : 65535, (nrec + 65534) / 65535, 1);
    const VkMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                                .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                                .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    const VkDependencyInfo d = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &b};
    rec_CmdPipelineBarrier2(cb, &d);
}
void vk_gmmu_resolve_blocks(VkCommandBuffer up) {
    if (g_gt.on <= 0 || !g_gt.nstaged) return;
    const u32 nrec = g_gt.nstaged;
    g_gt.nstaged = 0;
    u64 slots = 0, wlog = 0, wbytes = 0;
    vk_cbv_compose_params(&slots, &wlog, &wbytes);
    const GtParams pc = {.slots = slots,
                         .wlog = wlog,
                         .wbytes = wbytes,
                         .l1 = g_gt.addr[0],
                         .pool = g_gt.addr[1],
                         .recs = g_gt.staged,
                         .counts = g_gt.addr[2],
                         .mirror = vk_mirror_address(),
                         .mode = MODE_BLOCKS,
                         .nrec = nrec};
    /* the mirror's first copies before it: the table's and the records' host writes are visible at the submit */
    const VkMemoryBarrier2 before = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                     .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                     .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                                     .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                     .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT};
    const VkDependencyInfo db = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &before};
    rec_CmdPipelineBarrier2(up, &db);
    rec_CmdBindPipeline(up, VK_PIPELINE_BIND_POINT_COMPUTE, g_gt.pipe);
    rec_CmdPushConstants(up, g_gt.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    rec_CmdDispatch(up, nrec < 65535 ? nrec : 65535, (nrec + 65534) / 65535, 1);
    /* the draws' programs read the blocks' words */
    const VkMemoryBarrier2 after = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                    .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                    .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                                    .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                    .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
                                                     VK_ACCESS_2_UNIFORM_READ_BIT | VK_ACCESS_2_MEMORY_READ_BIT};
    const VkDependencyInfo da = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &after};
    rec_CmdPipelineBarrier2(up, &da);
}
void vk_gmmu_log(double presents) {
    if (g_gt.on <= 0) return;
    vk_devmem_invalidate(g_gt.mem[2], 0, VK_WHOLE_SIZE);
    GtCounts c, s = g_gt.seen; /* the counts alone, not the ring */
    memcpy(&c, g_gt.counts, offsetof(GtCounts, nq));
    g_gt.seen = c;
#define D(f) ((double)(c.f - s.f) / presents)
    LOG("vulkan: the GPU resolve check: a present: banks the mirror served: the same address %.0f, another %.0f, under a "
        "write of the log %.0f (of them composed with another word %.0f); banks copied: composed the same %.0f, "
        "differing %.0f (%.0f words), kept on the copy path %.0f, not compared %.0f, through the whole log %.0f (the "
        "last that differed at GPU 0x%llx); the log %.0f writes, %.0f pages the CPU wrote; %u table blocks, %llu "
        "entries found none left; %.0f kept for a later copy of inline words into the mirror; %.0f newer than their "
        "epoch (the game's CPU wrote their pages after the record; %llu in all since the last report), %.0f lost from the ring (counted as differing)\n",
        D(same), D(differ), D(covered), D(cov_diff), D(comp_same), (double)(g_gt.qdiff + g_gt.qlost) / presents,
        (double)g_gt.qwords / presents, D(kept), D(unaligned), D(walked),
        (unsigned long long)(g_gt.qlast ? g_gt.qlast : (u64)c.last_hi << 32 | c.last_lo),
        (double)g_gt.logged / presents, (double)g_gt.scanned / presents, g_gt.nblocks, (unsigned long long)g_gt.full,
        (double)g_gt.later / presents, (double)g_gt.qnewer / presents, (unsigned long long)g_gt.qnewer,
        (double)g_gt.qlost / presents);
#undef D
    g_gt.logged = g_gt.scanned = g_gt.later = 0;
    g_gt.qdiff = g_gt.qwords = g_gt.qnewer = g_gt.qlost = 0;
}
/* the check's last report as the game closes (vk_save): a new epoch, which this thread's checks see, so that the
   ring's entries that the GPU wrote are classified, and the counts of the presents since the last report */
void vk_gmmu_log_exit(void) {
    if (g_gt.on <= 0 || !g_settings.draw_state_check) return;
    vk_lock(); /* the renderer thread lets it go between its records */
    vk_ww_new_epoch();
    classify();
    const u32 presents = g_vk_present % 600 ? g_vk_present % 600 : 600;
    LOG("vulkan: the GPU resolve check as the game closes, over the last %u presents (%u banks in the ring not "
        "classified):\n",
        presents, g_gt.counts->nq - g_gt.qseen);
    vk_gmmu_log(presents);
    vk_unlock();
}
