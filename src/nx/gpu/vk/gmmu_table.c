/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* docs/dev/gpu-draw-path.md step 7f, A1 and A2: a copy of the GPU MMU's table that the GPU reads, and the compare of
   its answers with the CPU's.

   The table has two levels, as nvdrv.c's does: 65,536 first-level words, each the block of the second level that
   holds its 4,096 pages, or none, and the blocks, each page's guest page number, or none. It is in host memory that
   the GPU reads, written at each change of a GPU mapping (vk_gmmu_table_changed, under the renderer's lock). A page
   reads as gmmu_translate answers for it: a queued map's run where the table has no entry yet, and no page where
   guest memory under a mapping was freed.

   With gpu_resolve_check=1, each bank that a draw reads by address (render.c's cb_address) is a record: its guest GPU
   range and the CPU's answer, the mirror's address that the draw took, or 0 for a copy. At each submit one dispatch
   resolves each record through the table, and counts the answers that are the CPU's and those that are not. Nothing
   the draws read changes. The table is read while the submission runs, so a change of a mapping during it can show as
   a difference */
#include <stdlib.h>
#include <string.h>
#include "nx/gpu/vk/vk.h"
#include "nx/gpu/vk/descriptors.h"
#include "nx/gpu/vk/devmem.h"
#include "nx/hle/hle.h"
#include "nx/hle/services/nvdrv.h"
#include "nx/runtime/options.h"
#include "nx/runtime/platform/log.h"
#include "nx/gpu/vk/gmmu_resolve_spv.h" /* compiled from gmmu_resolve.comp by the build (cmake/glsl.cmake) */

enum { GT_BLOCKS = 2048, GT_PAGES = GMMU_L2_ENTRIES };
#define GT_NONE 0xFFFFFFFFu

typedef struct {
    u64 gva, expect;
    u32 size, pad;
} GtRec;
typedef struct {
    u32 same, differ, run, no_run, last_lo, last_hi, got_lo, got_hi;
} GtCounts;
typedef struct {
    u64 l1, pool, recs, counts, mirror;
    u32 n, pad;
} GtParams;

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
    GtRec* rec;
    u32 nrec, caprec;
    VkPipelineLayout layout;
    VkPipeline pipe;
    GtCounts seen; /* the counts at the last log */
} g_gt;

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
            LOG("vulkan: gpu_resolve_check is off (no host memory for the GPU MMU's table)\n");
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
    LOG("vulkan: gpu_resolve_check: the GPU MMU's table on the GPU, %u blocks of %u\n", g_gt.nblocks, GT_BLOCKS);
    g_gt.on = 1;
    return 1;
}
void vk_gmmu_table_changed(u64 gva, u64 size) {
    if (g_gt.on <= 0 || !size) return;
    const u64 first = gva >> (GMMU_L2_BITS + GMMU_PAGE_BITS), last = (gva + size - 1) >> (GMMU_L2_BITS + GMMU_PAGE_BITS);
    for (u64 i = first; i <= last && i < NV_GMMU_L1; i++) fill_block((u32)i);
}
void vk_gmmu_rec(u64 gva, u32 size, u64 expect) {
    if (!g_settings.gpu_resolve_check || !make()) return;
    if (g_gt.nrec == g_gt.caprec) {
        const u32 c = g_gt.caprec ? g_gt.caprec * 2 : 4096;
        GtRec* grown = realloc(g_gt.rec, (size_t)c * sizeof *grown);
        if (!grown) fatal("Out of memory for the GPU MMU table's records");
        g_gt.rec = grown;
        g_gt.caprec = c;
    }
    g_gt.rec[g_gt.nrec++] = (GtRec){.gva = gva, .expect = expect, .size = size};
}
void vk_gmmu_resolve_submit(void) {
    if (g_gt.on <= 0 || !g_gt.nrec) return;
    VkBuffer sb;
    u64 so;
    const u64 bytes = (u64)g_gt.nrec * sizeof *g_gt.rec;
    u8* p = vk_stage(bytes, 16, &sb, &so);
    if (!p) {
        g_gt.nrec = 0;
        return;
    }
    memcpy(p, g_gt.rec, bytes);
    const GtParams pc = {.l1 = g_gt.addr[0],
                         .pool = g_gt.addr[1],
                         .recs = vk_buffer_address(sb) + so,
                         .counts = g_gt.addr[2],
                         .mirror = vk_mirror_address(),
                         .n = g_gt.nrec};
    VkCommandBuffer cb = vk_cmd();
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_gt.pipe);
    rec_CmdPushConstants(cb, g_gt.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    rec_CmdDispatch(cb, (g_gt.nrec + 63) / 64, 1, 1);
    const VkMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                                .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                                .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    const VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &b};
    rec_CmdPipelineBarrier2(cb, &d);
    g_gt.nrec = 0;
}
void vk_gmmu_log(double presents) {
    if (g_gt.on <= 0) return;
    vk_devmem_invalidate(g_gt.mem[2], 0, VK_WHOLE_SIZE);
    const GtCounts c = *g_gt.counts, s = g_gt.seen;
    g_gt.seen = c;
    LOG("vulkan: gpu_resolve_check: a present: banks the mirror served %.0f, the resolve's address the same %.0f, "
        "another %.0f (the last at GPU 0x%llx, resolved 0x%llx); banks refused %.0f, one run %.0f; %u table blocks, "
        "%llu entries found none left\n",
        (double)(c.same - s.same + c.differ - s.differ) / presents, (double)(c.same - s.same) / presents,
        (double)(c.differ - s.differ) / presents, (unsigned long long)c.last_hi << 32 | c.last_lo,
        (unsigned long long)c.got_hi << 32 | c.got_lo, (double)(c.run - s.run + c.no_run - s.no_run) / presents,
        (double)(c.run - s.run) / presents, g_gt.nblocks, (unsigned long long)g_gt.full);
}
