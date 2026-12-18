/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The mirror: guest memory in the GPU's memory, at the same offsets, for the storage buffers of the programs that log
   their writes (an Ounce game's compute programs, shader/write_log.c). Each such storage buffer is all of
   the memory mapped from its address, up to 16 MiB: made anew for each dispatch, with its input copied and its result
   copied back, it cost a game most of its CPU and GPU time and gigabytes of rings. In the mirror the programs read
   and write guest memory where it is, one dispatch after another, as on the console.

   - One sparse buffer as big as the guest's address space (vk_mirror_slice), memory bound in granules of MIR_G where
     bindings are, and a mask beside it, a bit for each byte. The programs' stores set bits in the dispatch's write
     log (SNX_VKB_WPAGES, SH_WLOG_*), and a pass after the dispatch ORs them into the mask (vk_mirror_fold). The log
     is in the GPU's memory, and cleared on the GPU after the pass (writelog.c's vk_wlog_get_gpu).
   - A shadow in host memory of the guest bytes the mirror was given. The pages the CPU wrote since a granule was
     last brought up to date (write tracking) are compared with it, and only the bytes the CPU changed are copied in:
     the bytes a program wrote there, which haven't landed yet, stay.
   - At each submit the pages written in it (their mask words) are copied into host memory with their bytes, and land
     in guest memory and in the shadow once it is done (vk_mirror_harvest, vk_mirror_done), but where the CPU wrote a
     byte after the submit: the CPU's stays (land_entry). The masks are cleared then.

   All under vk_lock. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "nx/gpu/gpu.h"
#include "nx/gpu/renderer.h"
#include "nx/memory/mem.h"
#include "nx/memory/own.h"
#include "nx/hle/services/nvdrv.h"
#include "nx/runtime/options.h"
#include "nx/runtime/platform/log.h"
#include "nx/gpu/vk/vk.h"
#include "common/platform/time.h"
#include "nx/gpu/vk/ledger.h"
#include "nx/gpu/vk/descriptors.h"
#include "nx/gpu/vk/pending_pages.h"
#include "common/utilities/bits.h"
#include "nx/runtime/platform/tracy.h"

#define MIR_G      (2ull << 20)   /* a granule: memory is bound and kept up to date a granule at a time */
#define MIR_PAGES  (MIR_G / 4096) /* its 4 KiB pages */
#define MIR_MASK_G (MIR_G / 8)    /* its mask's bytes */
#define MIR_REGIONS 1024u          /* the regions of one copy command */

typedef struct {
    u8* shadow;                /* the guest bytes the mirror was given, as the GPU holds them less its own writes */
    DevMem mem, mask;   /* bound into the mirror and its mask */
    _Atomic u64 valid[MIR_PAGES / 64]; /* the pages given guest memory's bytes: those bindings covered */
    /* the valid pages that had other owners' bytes when they were given theirs: own_stage left those out, so the shadow
       doesn't hold them, and land_entry doesn't compare such a page with it */
    u64 owned_at_fill[MIR_PAGES / 64];
    /* each valid page's write tracking clock before it was last brought up to date: only a binding's own pages are,
       as the others may not be mapped any more */
    u32 synced[MIR_PAGES];
    /* the pages [ck_lo, ck_hi) all valid and brought up to date in the stream's epoch ck_epoch (vk_ww_epoch), and
       with the GPU-side writes up to generation ck_gen (gpu_mem_generation): a binding inside them needs nothing more
       in that epoch while no GPU-side write lands there (vk_mirror_slice). Emptied when a page loses its shadow */
    u32 ck_epoch;
    _Atomic u32 ck_lo, ck_hi;
    u64 ck_gen;
    u32 used; /* the present a binding last took it at (vk_mirror_idle) */
} Gran;

/* the guest pages programs wrote in the mirror that haven't landed (vk_mirror_wrote to vk_mirror_done) */
static PendPages g_mir_pend = {.also = &g_pend_blk};
/* the pending pages gain or lose a write, and g_mir_any says whether any is left: a read of guest memory looks at the
   flag before it asks the mirror for anything (gpu.c's gmem_need) */
static void mir_pend_pages(u64 first, u64 last, int delta) {
    pend_add_pages(&g_mir_pend, first, last, delta);
    atomic_store_explicit(&g_mir_any, atomic_load_explicit(&g_mir_pend.total, memory_order_relaxed) != 0, memory_order_relaxed);
}
static struct {
    int on; /* -1 until vk_mirror_init has decided */
    VkBuffer buf, mask;
    u64 granules;
    Gran* _Atomic* gran; /* by granule, NULL where none is bound */
    u64 bound;   /* granules bound */
    u64 trim_at; /* where vk_mirror_trim looks next */
    u64 released; /* statistics: granules it let go */
} g_mir = {.on = -1};

int vk_mirror_on(void) {
    if (g_mir.on >= 0) return g_mir.on;
    g_mir.on = 0;
    /* the mirror is one buffer as big as the guest's address space: one past the device's maxBufferSize is invalid
       (the validation layer says so), yet RADV, whose maxBufferSize is 4 GiB, makes and runs it sparse, as feat/ounce
       does: vk_mirror_past_limit (on by default) makes it there, else its results land through the CPU. Never with the
       validation layer on, whose report would name it on every run, above the errors it is there to show */
    char big[128];
    snprintf(big, sizeof big, "buffers of %llu bytes at most, where the mirror is %llu",
             (unsigned long long)g_vk.max_buffer_size, (unsigned long long)AS_SIZE);
    /* with unified memory guest memory is read in place, but not on a discrete GPU with host imports: there what the
       GPU only reads is copied (uma.c's vk_uma_storage_copied), and its programs' writes across the bus cost more
       than the mirror's harvest of the pages they wrote */
    const char* why = vk_uma() && !vk_uma_storage_copied() ? "memory shared with the CPU: read in place"
                      : !g_vk.sparse                     ? "no sparse binding"
                      : !g_vk.feat.sparseResidencyBuffer ? "no sparse residency of buffers"
                      : g_vk.max_buffer_size < AS_SIZE && (!g_settings.gpu_mirror_past_limit || g_settings.vulkan_validation_layer) ? big
                      : g_vk.props.limits.sparseAddressSpaceSize < AS_SIZE + AS_SIZE / 8 ? "too small an address space"
                      : vk_written_since(g_mem + AS_BASE, 1, 0) < 0                      ? "no write tracking"
                                                                                         : NULL;
    if (why) {
        LOG("vulkan: storage buffers of the programs that log their writes are made for each dispatch (%s)\n", why);
        return 0;
    }
    u32 fam[2] = {g_vk.gfx_family, g_vk.compute_family};
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                              .flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT,
                              .size = AS_SIZE,
                              /* the programs' storage, and any read of their results that hasn't landed: draws bind
                                 it as their vertices, indices, constants or indirect arguments (buffer.c's buf_get) */
                              .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                       VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                       VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                       VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                                       /* SM86 programs' global memory read by address (gbuf_address), and the
                                          sync's indirect copies */
                                       (g_vk.has_gbuf_address || g_vk.has_copy_indirect || g_vk.cb_bda
                                            ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
                                            : 0),
                              .sharingMode = fam[0] != fam[1] ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
                              .queueFamilyIndexCount = fam[0] != fam[1] ? 2 : 0,
                              .pQueueFamilyIndices = fam};
    VkMemoryRequirements req[2];
    if (!VK_OK(vkCreateBuffer(g_vk.dev, &bci, NULL, &g_mir.buf))) return 0;
    g_vk_mir_buf = g_mir.buf;
    bci.size = AS_SIZE / 8;
    /* the mask: what the programs wrote, set by the folds (vk_mirror_fold) and read by the harvest; a copy source for
       the tests that check it */
    bci.usage =
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (!VK_OK(vkCreateBuffer(g_vk.dev, &bci, NULL, &g_mir.mask))) {
        vkDestroyBuffer(g_vk.dev, g_mir.buf, NULL);
        g_vk_mir_buf = VK_NULL_HANDLE;
        return 0;
    }
    vkGetBufferMemoryRequirements(g_vk.dev, g_mir.buf, &req[0]);
    vkGetBufferMemoryRequirements(g_vk.dev, g_mir.mask, &req[1]);
    if (MIR_G % req[0].alignment || MIR_MASK_G % req[1].alignment) {
        LOG("vulkan: storage buffers of the programs that log their writes are made for each dispatch (sparse blocks "
            "of %llu bytes)\n",
            (unsigned long long)req[0].alignment);
        vkDestroyBuffer(g_vk.dev, g_mir.buf, NULL);
        g_vk_mir_buf = VK_NULL_HANDLE;
        vkDestroyBuffer(g_vk.dev, g_mir.mask, NULL);
        return 0;
    }
    g_mir.granules = AS_SIZE / MIR_G;
    g_mir.gran = calloc(g_mir.granules, sizeof *g_mir.gran);
    if (!g_mir.gran) fatal("Out of memory for the GPU mirror's table");
    LOG("vulkan: storage buffers of the programs that log their writes are read and written in a mirror of guest "
        "memory (sparse, %llu GiB, granules of %llu MiB)%s\n",
        (unsigned long long)(AS_SIZE >> 30), (unsigned long long)(MIR_G >> 20),
        g_vk.max_buffer_size < AS_SIZE ? ", past the device's maxBufferSize (vk_mirror_past_limit=1)" : "");
    g_mir.on = 1;
    return 1;
}
VkBuffer g_vk_mir_buf;
VkBuffer vk_mirror_buffer(void) { return g_mir.buf; }
VkBuffer vk_mirror_mask(void) { return g_mir.mask; }

static u64 g_mir_system; /* granules that took system memory, the GPU's having none */
u64 vk_mirror_system(void) { return g_mir_system; }
/* the granules' binds signal one, the landings' submissions the other, each under vk_lock: a sparse bind is not
   ordered against a command buffer, so the two can't share a timeline */
static VkHostTimeline g_mir_bound, g_mir_landed;

/* The granules let go whose unbinds may still be to come: gran_release puts the unbind in the batch of sparse binds
   ahead of the next submission (memory.c), and gran_bind binds on the queue at once. A granule bound again before
   that batch ran lost its new memory to the old unbind, and the mirror read zeros there: a vertex stream that the
   mirror served drew from zeros, its granule let go and taken again in one submission (vk_memory=1 in the tests) */
#define MIR_GONE 64
static struct {
    u64 g, batch;
} g_mir_gone[MIR_GONE];
static u32 g_mir_ngone;
static void gone_add(u64 g, u64 batch) {
    if (g_mir_ngone == MIR_GONE) { /* those that the GPU did leave, else all wait */
        const u64 done = vk_sparse_batch_done();
        u32 k = 0;
        for (u32 i = 0; i < g_mir_ngone; i++)
            if (g_mir_gone[i].batch > done) g_mir_gone[k++] = g_mir_gone[i];
        g_mir_ngone = k;
    }
    if (g_mir_ngone == MIR_GONE) {
        u64 last = 0;
        for (u32 i = 0; i < g_mir_ngone; i++) last = g_mir_gone[i].batch > last ? g_mir_gone[i].batch : last;
        if (!vk_sparse_batch_wait(last)) fatal("vulkan: could not unbind a granule of the GPU mirror");
        g_mir_ngone = 0;
    }
    g_mir_gone[g_mir_ngone].g = g;
    g_mir_gone[g_mir_ngone++].batch = batch;
}
/* granule g's unbind done before it is bound again */
static void gone_wait(u64 g) {
    for (u32 i = 0; i < g_mir_ngone; i++) {
        if (g_mir_gone[i].g != g) continue;
        if (!vk_sparse_batch_wait(g_mir_gone[i].batch)) fatal("vulkan: could not unbind a granule of the GPU mirror");
        g_mir_gone[i] = g_mir_gone[--g_mir_ngone];
        return;
    }
}

/* memory for granule g bound into the mirror and its mask, the mask cleared; 0 out of memory */
static Gran* gran_bind(u64 g) {
    Gran* r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->shadow = malloc(MIR_G);
    VkMemoryRequirements req[2];
    vkGetBufferMemoryRequirements(g_vk.dev, g_mir.buf, &req[0]);
    vkGetBufferMemoryRequirements(g_vk.dev, g_mir.mask, &req[1]);
    req[0].size = MIR_G;
    req[1].size = MIR_MASK_G;
    DevMemWant aci = {.at = DM_DEVICE, .brief = 1}; /* granules come and go with the dispatches (DM_KIND_BRIEF) */
    DevMemInfo info[2];
    if (!r->shadow) goto fail;
    /* the GPU's memory, else system memory, where the programs read and write it over the bus: a granule that found
       none left its dispatches the slow way each time, under a frame a second for seconds in a racing game on a GPU
       of 2 GB. Its mask goes with it */
    int got = 0;
    for (int at = 0; at < 2 && !got; at++) {
        aci.at = at ? DM_SYSTEM : DM_DEVICE;
        if (vk_devmem_alloc(&req[0], &aci, &r->mem, &info[0]) != VK_SUCCESS) continue;
        if (vk_devmem_alloc(&req[1], &aci, &r->mask, &info[1]) != VK_SUCCESS) {
            vk_devmem_free(r->mem);
            continue;
        }
        got = 1;
        g_mir_system += at;
    }
    if (!got) goto fail;
    vk_mem_track(r->mem, VK_OWN_MIRROR);
    vk_mem_track(r->mask, VK_OWN_MIRROR);
    VkSparseMemoryBind b[2] = {
        {.resourceOffset = g * MIR_G, .size = MIR_G, .memory = info[0].memory, .memoryOffset = info[0].offset},
        {.resourceOffset = g * MIR_MASK_G,
         .size = MIR_MASK_G,
         .memory = info[1].memory,
         .memoryOffset = info[1].offset}};
    VkSparseBufferMemoryBindInfo bb[2] = {{g_mir.buf, 1, &b[0]}, {g_mir.mask, 1, &b[1]}};
    /* bound before any work that reads it is submitted: once a granule, so a wait is no cost */
    VkBindSparseInfo bi = {.sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, .bufferBindCount = 2, .pBufferBinds = bb};
    gone_wait(g);
    int ok = vk_host_bind_sparse(&g_mir_bound, &bi);
    if (!ok) fatal("vulkan: could not bind memory into the GPU mirror");
    /* the mask's new granule cleared in the upload command buffer, which the submission runs before the frame's: no
       command of the submission used the granule before this bind. A draw's setup can come here after its pass began
       (a continuation draw's bank lookup), and an end of the pass here left that draw to record with no pass open */
    rec_CmdFillBuffer(vk_cmd_upload(0), g_mir.mask, g * MIR_MASK_G, MIR_MASK_G, 0);
    g_mir.bound++;
    vk_ledger_heap(VK_OWN_MIRROR, (i64)MIR_G); /* its shadow */
    return r;
fail:
    free(r->shadow);
    free(r);
    return NULL;
}

/* The bytes to copy into the mirror: gathered in host memory first, so that staging takes their size alone, then
   copied from staging in one command */
typedef struct {
    VkBufferCopy* r; /* srcOffset: in data */
    u32 n, cap;
    u8* data;
    u64 used, dcap;
} Up;
static u8* up_bytes(Up* u, u64 dst, u64 n) {
    if (u->used + n > u->dcap) {
        u64 cap = u->dcap ? u->dcap : 65536;
        while (cap < u->used + n) cap *= 2;
        u8* grown = realloc(u->data, cap);
        if (!grown) fatal("Out of memory bringing the GPU mirror up to date");
        u->data = grown;
        u->dcap = cap;
    }
    if (u->n && u->r[u->n - 1].dstOffset + u->r[u->n - 1].size == dst &&
        u->r[u->n - 1].srcOffset + u->r[u->n - 1].size == u->used)
        u->r[u->n - 1].size += n; /* goes on from the last */
    else {
        if (u->n == u->cap) {
            u32 cap = u->cap ? u->cap * 2 : 256;
            VkBufferCopy* grown = realloc(u->r, (size_t)cap * sizeof *grown);
            if (!grown) fatal("Out of memory bringing the GPU mirror up to date");
            u->r = grown;
            u->cap = cap;
        }
        u->r[u->n++] = (VkBufferCopy){u->used, dst, n};
    }
    u8* p = u->data + u->used;
    u->used += n;
    return p;
}
/* the bytes gathered, into staging and recorded as one copy into the mirror; 0 when staging has no room */
static int up_end(Up* u) {
    int ok = 1;
    if (u->n) {
        VkBuffer sb;
        u64 so;
        u8* sp = vk_stream_upload(u->used, 16, &sb, &so); /* read by the copy recorded below, and no more */
        if (sp) {
            memcpy(sp, u->data, u->used);
            for (u32 i = 0; i < u->n; i++) u->r[i].srcOffset += so;
            VkMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                  .srcStageMask = vk_buffer_stages(), /* the mirror's readers and writers */
                                  .srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                  .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                                  .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT};
            VkDependencyInfo d = {
                .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &b};
            vk_render_end();
            rec_CmdPipelineBarrier2(vk_cmd(), &d);
            for (u32 i = 0; i < u->n; i += MIR_REGIONS) /* commands of a size the recording ring takes */
                rec_CmdCopyBuffer(vk_cmd(), sb, g_mir.buf, u->n - i < MIR_REGIONS ? u->n - i : MIR_REGIONS, u->r + i);
        } else
            ok = 0;
    }
    free(u->r);
    free(u->data);
    return ok;
}

/* whether the mirror owns a part of guest memory [cpu, cpu + n): its bytes there are the mirror's (own_entries) */
static int mirror_owns(u64 cpu, u64 n) {
    OwnRange o[16];
    if (!own_any()) return 0;
    u32 k = own_lookup(cpu, n, o, 16);
    for (u32 i = 0; i < k && i < 16; i++)
        if (((const VkOwnRes*)o[i].res)->buf == g_mir.buf) return 1;
    return 0;
}
/* the owned bytes of [cpu, cpu + n), copied on the GPU from their owners, after the copies from host memory, sixteen
   owners at a time. The mirror's own are where they belong. 1 when it recorded a copy */
static int up_owned(u64 cpu, u64 n) {
    OwnRange o[16];
    int copied = 0;
    if (!own_any()) return 0;
    for (u64 at = cpu, end = cpu + n; at < end;) {
        u32 k = own_lookup(at, end - at, o, 16);
        for (u32 i = 0; i < k && i < 16; i++) {
            if (((const VkOwnRes*)o[i].res)->buf == g_mir.buf) continue;
            VkBufferCopy c = {o[i].res_off, o[i].addr, o[i].size};
            vk_render_end();
            rec_CmdCopyBuffer(vk_cmd(), ((const VkOwnRes*)o[i].res)->buf, g_mir.buf, 1, &c);
            copied = 1;
        }
        if (k <= 16) break;
        at = o[15].addr + o[15].size;
    }
    return copied;
}

/* the work recorded before, writes of the owners' resources and of the mirror among it, before the copies recorded
   after: up_owned's copies read those resources and write the mirror */
static void copies_after_work(void) {
    VkMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                          .srcStageMask = vk_buffer_stages(),
                          .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                          .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                          .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &b};
    vk_render_end();
    rec_CmdPipelineBarrier2(vk_cmd(), &d);
}

typedef struct {
    Gran* r;
    u64 base, lo; /* the granule's guest address, and the page of it the runs count from */
    Up* u;
} Diff;
/* For the statistics (the GPU plan's M12m), under vk_lock: diff_run's nanoseconds; the pages it compared whole (no
   program's write pending) and those of them that changed and went whole; the pages it compared byte by byte, and
   the bytes and runs of them that went. What the compares saved is the pages and bytes that did not go */
typedef struct {
    u64 ns, whole, whole_sent, bytewise, bytes_sent, runs_sent, land_pages;
} MirDiff;
static MirDiff g_mir_diff;
/* the bytes of a run of written pages that differ from the shadow, those of valid pages, into the copy and the
   shadow */
static void diff_run(void* user, u64 at, u64 n) {
    const Diff* d = user;
    u64 t0 = plat_ns();
    for (u64 p = d->lo + (at >> 12); p < d->lo + ((at + n + 4095) >> 12); p++) {
        if (!(atomic_load_explicit(&d->r->valid[p / 64], memory_order_relaxed) >> (p % 64) & 1)) continue;
        /* read without touching a trapped page: a page written, then made GPU-owned, is copied from its owner
           instead (up_owned), so its owned bytes are taken as the shadow has them here */
        static u8 page[4096];
        OwnRange o[16];
        u8* sh = d->r->shadow + p * 4096;
        const u8* now = page;
        u64 a = d->base + p * 4096;
        u32 owned = own_stage(a, 4096, page, o, 16);
        for (u32 i = 0; i < owned && i < 16; i++) memcpy(page + (o[i].addr - a), sh + (o[i].addr - a), o[i].size);
        if (owned > 16) continue; /* too many to tell: left to the owners' copies */
        /* a page no program's write is pending on: whole, if anything changed, as nothing of the GPU's is there to
           keep. A page written on the CPU in scattered bytes made one region of each run, 194,545 in one copy */
        if (!pend_hit_pages(&g_mir_pend, a >> 12, a >> 12)) {
            g_mir_diff.whole++;
            if (memcmp(page, sh, 4096)) {
                memcpy(up_bytes(d->u, a, 4096), page, 4096);
                memcpy(sh, page, 4096);
                g_mir_diff.whole_sent++;
            }
            continue;
        }
        g_mir_diff.bytewise++;
        for (u32 k = 0; k < 4096;) {
            if (now[k] == sh[k]) { /* eight at a time where they agree */
                u64 x, y;
                if (!(k & 7) && k + 8 <= 4096) {
                    memcpy(&x, now + k, 8);
                    memcpy(&y, sh + k, 8);
                    if (x == y) {
                        k += 8;
                        continue;
                    }
                }
                k++;
                continue;
            }
            u32 e = k + 1;
            while (e < 4096 && now[e] != sh[e]) e++;
            memcpy(up_bytes(d->u, d->base + p * 4096 + k, e - k), now + k, e - k);
            memcpy(sh + k, now + k, e - k);
            g_mir_diff.bytes_sent += e - k;
            g_mir_diff.runs_sent++;
            k = e;
        }
    }
    g_mir_diff.ns += plat_ns() - t0;
}
void vk_mirror_diff_log(void) {
    vk_lock();
    if (g_mir_diff.whole || g_mir_diff.bytewise || g_mir_diff.land_pages)
        LOG("vulkan: the mirror's compares of CPU-written pages over the last 600 presents: %.2f ms; %llu pages "
            "whole (%llu of them changed and sent), %llu byte by byte (%.2f MB sent in %llu runs); %llu pages landed "
            "into it\n",
            (double)g_mir_diff.ns / 1e6, (unsigned long long)g_mir_diff.whole,
            (unsigned long long)g_mir_diff.whole_sent, (unsigned long long)g_mir_diff.bytewise,
            (double)g_mir_diff.bytes_sent / 1048576.0, (unsigned long long)g_mir_diff.runs_sent,
            (unsigned long long)g_mir_diff.land_pages);
    g_mir_diff = (MirDiff){0};
    vk_unlock();
}

/* the bits of word w of a granule's page mask that are pages [lo, hi) (w within them) */
static u64 span_bits(u64 w, u64 lo, u64 hi) {
    u64 a = w * 64, m = ~0ull;
    if (lo > a) m &= ~0ull << (lo - a);
    if (hi < a + 64) m &= (1ull << (hi - a)) - 1;
    return m;
}
/* a run of GPU-side writes by GPU address (gpu_mem_dirty_runs), compared as diff_run compares the tracking's runs:
   from the GPU address to the binding's guest bytes, then to the offset from the first page it checks */
typedef struct {
    Diff* d;
    u64 gva, cpu, first;
} LandedRuns;
static void landed_run(void* user, u64 at, u64 n) {
    const LandedRuns* lr = user;
    diff_run(lr->d, lr->cpu + (at - lr->gva) - lr->first, n);
}
/* A slice is a binding's granules, up to 16 MiB of them for each storage buffer of each draw and dispatch: their pages
   are looked at by the 64 of a mask word, as a loop over each page's bit was a fourteenth of one game's GPU thread */
int vk_mirror_slice(u64 gva, u64 len, VkBuffer* buf, u64* off) {
    u64 cpu = 0;
    if (!vk_mirror_on() || !len || gmmu_run(gva, len, &cpu) != len) return 0;
    return vk_mirror_slice_at(gva, cpu, len, buf, off);
}
int vk_mirror_slice_at(u64 gva, u64 cpu, u64 len, VkBuffer* buf, u64* off) {
    if (!vk_mirror_on() || !len || cpu + len > AS_SIZE) return 0;
    u32 now = vk_ww_now(), epoch = vk_ww_epoch(); /* before any byte is read */
    u64 gen = gpu_mem_generation();
    u64 g0 = cpu / MIR_G, g1 = (cpu + len - 1) / MIR_G;
    Up u = {0};
    int owners = 0, fresh = 0;
    for (u64 g = g0; g <= g1; g++) {
        Gran* r = atomic_load_explicit(&g_mir.gran[g], memory_order_relaxed);
        if (!r) {
            r = gran_bind(g);
            atomic_store_explicit(&g_mir.gran[g], r, memory_order_relaxed);
            if (!r) {
                up_end(&u);
                return 0;
            }
            fresh = 1; /* its mask cleared */
        }
        r->used = g_vk_present;
        u64 base = g * MIR_G;
        u64 lo = cpu > base ? (cpu - base) >> 12 : 0, hi = (cpu + len - base + 4095) >> 12;
        if (hi > MIR_PAGES) hi = MIR_PAGES;
        /* brought up to date in this epoch already: the CPU's writes since are a later submission's to see, as every
           cache that trusts a check for its epoch has them (vk_ww_epoch). A draw binds the same 16 MiB ranges as the
           draws before it, and the walks below over their 4096 pages, three of them at each binding, were 8% of an
           Ounce game's GPU thread */
        /* Nor do the renderer's own writes since the check: results of draws and dispatches outside the mirror land in
           guest memory in the middle of an epoch (gpu_mem_written), and the stream orders them before this binding.
           One game's particle programs share an allocation counter, some in the mirror and some not; the mirror's took
           the counter of before the others' results and handed out the same records again, and a list of them linked
           to itself, which the next pass over it walked until the GPU stopped */
        u64 a = base + lo * 4096 > cpu ? base + lo * 4096 : cpu;
        u64 b = base + hi * 4096 < cpu + len ? base + hi * 4096 : cpu + len;
        int landed = r->ck_gen && gpu_mem_dirty_since(r->ck_gen, gva + (a - cpu), b - a);
        if (r->ck_epoch == epoch && atomic_load_explicit(&r->ck_lo, memory_order_relaxed) <= lo &&
            hi <= atomic_load_explicit(&r->ck_hi, memory_order_relaxed) && !landed)
            continue;
        /* the binding's valid pages written since the oldest of them was brought up to date: the bytes the CPU
           changed, those that differ from the shadow (a page brought up to date later compares equal). Owned pages
           aren't watched: their owners are copied in below */
        /* the oldest by its age, as every clock taken is now or before it */
        u32 age = 0;
        int any = 0;
        for (u64 w = lo / 64; w < (hi + 63) / 64; w++) {
            u64 bits = atomic_load_explicit(&r->valid[w], memory_order_relaxed) & span_bits(w, lo, hi);
            const u32* at = r->synced + w * 64;
            if (!bits) continue;
            any = 1;
            if (bits == ~0ull)
                for (u32 k = 0; k < 64; k++) {
                    u32 a = now - at[k];
                    age = a > age ? a : age;
                }
            else
                for (; bits; bits &= bits - 1) {
                    u32 a = now - at[snx_ctz64(bits)];
                    age = a > age ? a : age;
                }
        }
        u32 oldest = now - age;
        int written = any ? vk_written_since(GP(base + lo * 4096), (hi - lo) * 4096, oldest) : 0;
        Diff d = {r, base, lo, &u};
        /* the runs those writes stamped, compared whatever the write tracking says of them: the stamps are the
           renderer's own record of its landings */
        if (landed && written >= 0) {
            LandedRuns lr = {&d, gva, cpu, base + lo * 4096};
            gpu_mem_dirty_runs(r->ck_gen, gva + (a - cpu), b - a, landed_run, &lr);
        }
        if (written) {
            if (written > 0)
                vk_written_runs(GP(base + lo * 4096), (hi - lo) * 4096, oldest, diff_run, &d);
            else /* pages the tracking doesn't watch: all of them compared */
                diff_run(&d, 0, (hi - lo) * 4096);
        }
        for (u64 p = lo; p < hi; p++) r->synced[p] = now;
        /* the binding's pages not given yet: whole, guest memory's bytes, an owned part's left for its owner. One the
           mirror owns has its bytes there already */
        int whole = 1; /* every page of [lo, hi) valid after this, or the mirror's own (below) */
        for (u64 w = lo / 64; w < (hi + 63) / 64; w++)
            for (u64 bits = ~atomic_load_explicit(&r->valid[w], memory_order_relaxed) & span_bits(w, lo, hi); bits;
                 bits &= bits - 1) {
                u64 p = w * 64 + snx_ctz64(bits), a = base + p * 4096;
                /* The mirror holds this page's newest bytes: it is filled at a binding after it lands. It leaves the
                   check whole all the same. What changes it later moves what a check asks: its landing or another
                   GPU-side write (landed, from ck_gen), or a CPU write in a new epoch. Taken as not whole, no check was
                   recorded while a page waited to land: each binding of the granule walked it, compared the runs
                   landed since an old ck_gen and tried the fill again, 50 to 130 us a draw in one game's first
                   scene for 40 s */
                if (mirror_owns(a, 4096)) continue;
                OwnRange o[16];
                u8* dst = up_bytes(&u, a, 4096);
                u64 pb = 1ull << (p % 64);
                if (own_stage(a, 4096, dst, o, 16)) {
                    owners = 1;
                    r->owned_at_fill[w] |= pb;
                } else
                    r->owned_at_fill[w] &= ~pb;
                memcpy(r->shadow + p * 4096, dst, 4096);
                /* atomic: a landing clears bits of this word without vk_lock (vk_mirror_landed) */
                atomic_fetch_or_explicit(&r->valid[w], pb, memory_order_relaxed);
            }
        if (whole && r->ck_epoch == epoch && lo <= atomic_load_explicit(&r->ck_hi, memory_order_relaxed) &&
            atomic_load_explicit(&r->ck_lo, memory_order_relaxed) <= hi) { /* touching this epoch's: one */
            /* its generation the older's, unless this binding checked all of it again */
            if (lo <= atomic_load_explicit(&r->ck_lo, memory_order_relaxed) &&
                atomic_load_explicit(&r->ck_hi, memory_order_relaxed) <= hi)
                r->ck_gen = gen;
            if (lo < atomic_load_explicit(&r->ck_lo, memory_order_relaxed))
                atomic_store_explicit(&r->ck_lo, (u32)lo, memory_order_relaxed);
            if (hi > atomic_load_explicit(&r->ck_hi, memory_order_relaxed))
                atomic_store_explicit(&r->ck_hi, (u32)hi, memory_order_relaxed);
        } else if (whole) {
            r->ck_epoch = epoch;
            atomic_store_explicit(&r->ck_lo, (u32)lo, memory_order_relaxed);
            atomic_store_explicit(&r->ck_hi, (u32)hi, memory_order_relaxed);
            r->ck_gen = gen;
        }
    }
    int copied = u.n != 0;
    if (!up_end(&u)) fatal("vulkan: no staging to bring the GPU mirror up to date");
    /* the owners' bytes over the binding, when there are any: copied each time, as an owner's resource changes with
       each write of its producer (own_hash would tell, at the cost of the walk) */
    if ((owners || own_hash(cpu, len, &(u64){0})) && up_owned(cpu, len)) copied = 1;
    *buf = g_mir.buf;
    *off = cpu;
    /* Nothing recorded: the mirror is up to date there, and the barrier after the last copies covers it. One for each
       binding ended the rendering pass at nearly every draw that reads the mirror: two thirds of the passes of one
       game's run on another GPU */
    if (!copied && !fresh) return 1;
    /* the copies, and a new granule's cleared mask, before the work that binds it */
    VkMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                          .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT,
                          .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                          .dstStageMask = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                          .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &b};
    vk_render_end();
    rec_CmdPipelineBarrier2(vk_cmd(), &d);
    return 1;
}

/* ---- what the programs wrote, back into guest memory ----
   A program's writable ranges in the mirror are pending from its dispatch on (vk_mirror_wrote): a read of guest memory
   there lands them first (vk_mirror_mem_need), as with any GPU result. At the submit, the pages the submit's programs
   wrote are copied into host memory with their masks (mirror_harvest.comp); once it is done they land, the bytes logged
   and no others, in guest memory and in the shadow (vk_mirror_done). The output's room is what the last submits wrote:
   pages past it are copied by a pass of their own then, which waits for the GPU, and the room grows */
#define MIR_ENTRY      1156u /* an output entry's words: the page, 3 unused, 128 mask words, 1024 words of bytes */
#define MIR_ENTRY_PAGE 132u  /* one without the bytes, for a page left GPU-owned in the mirror (own_traps) */
#define MIR_HEAD  4u
typedef struct {
    u64 first, end; /* pages [first, end) */
} MirRange;
typedef struct {
    u64 submit;
    MirRange* r;
    u32 n, room, entry;
    u64 pages;
    u32* out; /* in host memory, MIR_HEAD words then room entries then the pages left */
    DevMem mem;
} MirBatch;
static MirRange* g_mir_now; /* the ranges written in the submit being recorded */
static u32 g_mir_nnow, g_mir_capnow;
static MirBatch* g_mir_batch;
static u32 g_mir_nbatch, g_mir_capbatch;
/* the output's room: past it a page takes a pass of its own, which waits for the GPU; every page of room takes
   4.5 KiB of the readback ring at each submit that wrote any. Grown at once when a submit wrote more, and every
   MIR_SPAN submits set to twice the most of them since. Kept at the most it was, one game's harvests took 2.6 GB of
   the ring every 10 s for a few pages each */
#define MIR_ROOM_MIN 64u
#define MIR_SPAN     64u
static u32 g_mir_room = MIR_ROOM_MIN, g_mir_span_max, g_mir_span_n;
static struct {
    u64 harvests, pages, landed_bytes, overflows, owned_pages;
} g_mir_stats;

void vk_mirror_wrote(u64 cpu, u64 len) {
    if (!len) return;
    const MirRange r = {cpu >> 12, (cpu + len + 4095) >> 12};
    /* a range the submission's ranges hold already adds nothing: its pages are pending until that range's batch is
       done, and the harvest takes no page more. Counted all the same, every page of it gained a count here and lost it
       again when vk_mirror_harvest joined the ranges: one game's programs write the same windows of up to 16 MiB
       dispatch after dispatch, and half its ranges, half a billion page counts in a run, were such. Only the last
       ranges listed are looked at: those repeats follow each other, and a range that meets none of them is listed
       and counted, as before, with no walk over a submission's thousands */
    for (u32 i = g_mir_nnow, seen = 0; i-- > 0 && seen++ < 8;)
        if (g_mir_now[i].first <= r.first && r.end <= g_mir_now[i].end) return;
    if (g_mir_nnow == g_mir_capnow) {
        u32 cap = g_mir_capnow ? g_mir_capnow * 2 : 32;
        MirRange* grown = realloc(g_mir_now, (size_t)cap * sizeof *grown);
        if (!grown) fatal("Out of memory recording the GPU mirror's writes");
        g_mir_now = grown;
        g_mir_capnow = cap;
    }
    g_mir_now[g_mir_nnow++] = r;
    mir_pend_pages(r.first, r.end - 1, 1);
}
int vk_mirror_pending(u64 gva, u64 len) { return g_mir.on > 0 && len && pend_hit(&g_mir_pend, gva, len); }
/* the presents a CPU touch keeps a page's results landing with the submits after it, as compute.c's reads do */
#define MIR_HOT_PRESENTS 1200
int vk_mirror_holds(u64 gva, u64 len) {
    u64 cpu = 0;
    return g_mir.on > 0 && len && own_any() && gmmu_run(gva, len, &cpu) == len && mirror_owns(cpu, len);
}
int vk_mirror_holds_at(u64 cpu, u64 len) { return g_mir.on > 0 && len && own_any() && mirror_owns(cpu, len); }
int vk_mirror_owns_any(void) { return g_mir.on > 0 && own_any(); }

static int range_cmp(const void* a, const void* b) {
    u64 x = ((const MirRange*)a)->first, y = ((const MirRange*)b)->first;
    return (x > y) - (x < y);
}
/* the ranges sorted, those that meet joined: their count */
static u32 ranges_join(MirRange* r, u32 n) {
    qsort(r, n, sizeof *r, range_cmp);
    u32 k = 0;
    for (u32 i = 0; i < n; i++)
        if (k && r[i].first <= r[k - 1].end) {
            if (r[i].end > r[k - 1].end) r[k - 1].end = r[i].end;
        } else
            r[k++] = r[i];
    return k;
}

#include "nx/gpu/vk/mirror_harvest_spv.h" /* compiled from mirror_harvest.comp by the build (cmake/glsl.cmake) */
#include "nx/gpu/vk/mirror_fold_spv.h"    /* and mirror_fold.comp */
typedef struct {
    u32 first, room, left, entry;
} HarvestParams;
typedef struct {
    u32 flags, masks, base, shift, len;
} FoldParams;
/* a compute pipeline of the mirror's own: its storage buffers, bindings 0 on, and push constants */
typedef struct {
    VkDescriptorSetLayout ds;
    VkPipelineLayout layout;
    VkPipeline pipe;
} MirPipe;
static MirPipe g_hv, g_fold;
static void pipe_init(MirPipe* mp, const u32* code, u64 code_size, u32 nbind, u32 push_size, const char* what) {
    if (mp->pipe) return;
    VkDescriptorSetLayoutBinding b[3];
    for (u32 i = 0; i < nbind; i++)
        b[i] =
            (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo di = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = nbind, .pBindings = b};
    if (!VK_OK(vkCreateDescriptorSetLayout(g_vk.dev, &di, NULL, &mp->ds)))
        fatal("vulkan: cannot create the GPU mirror %s's descriptor layout", what);
    VkPushConstantRange push = {VK_SHADER_STAGE_COMPUTE_BIT, 0, push_size};
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                     .setLayoutCount = 1,
                                     .pSetLayouts = &mp->ds,
                                     .pushConstantRangeCount = 1,
                                     .pPushConstantRanges = &push};
    if (!VK_OK(vkCreatePipelineLayout(g_vk.dev, &li, NULL, &mp->layout)))
        fatal("vulkan: cannot create the GPU mirror %s's pipeline layout", what);
    if (!VK_OK(snx_vk_compute_pipeline(g_vk.dev, vk_pipeline_cache(), mp->layout, code, code_size, &mp->pipe)))
        fatal("vulkan: cannot create the GPU mirror %s's pipeline", what);
}
static void barrier(VkCommandBuffer cb, VkPipelineStageFlags2 ss, VkAccessFlags2 sa, VkPipelineStageFlags2 ds,
                    VkAccessFlags2 da) {
    VkMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                          .srcStageMask = ss,
                          .srcAccessMask = sa,
                          .dstStageMask = ds,
                          .dstAccessMask = da};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &b};
    rec_CmdPipelineBarrier2(cb, &d);
}
/* records into cb the harvest of the pages of ranges r (joined, sorted) into out (room entries, then the list of pages
   left, after the work that wrote them): 0 out of descriptors. The sets come from pool, or with none from the frame's
   (vk_desc_alloc), which starts the frame's command buffer: never inside a landing */
static int harvest_record(VkCommandBuffer cb, const MirRange* r, u32 n, VkBuffer out, u64 out_at, u64 out_size,
                          u32 room, u32 entry, VkDescriptorPool pool) {
    pipe_init(&g_hv, mirror_harvest_spv, mirror_harvest_spv_size, 3, sizeof(HarvestParams), "harvest");
    rec_CmdFillBuffer(cb, out, out_at, 16, 0);
    barrier(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT,
            VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_hv.pipe);
    for (u32 i = 0; i < n; i++) {
        u64 pages = r[i].end - r[i].first;
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (pool) {
            VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                              .descriptorPool = pool,
                                              .descriptorSetCount = 1,
                                              .pSetLayouts = &g_hv.ds};
            if (!VK_OK(vkAllocateDescriptorSets(g_vk.dev, &ai, &set))) return 0;
        } else if (!(set = vk_desc_alloc(g_hv.ds)))
            return 0;
        VkDescriptorBufferInfo info[3] = {{g_mir.mask, r[i].first * 512, pages * 512},
                                          {g_mir.buf, r[i].first * 4096, pages * 4096},
                                          {out, out_at, out_size}};
        VkWriteDescriptorSet w[3];
        for (u32 k = 0; k < 3; k++)
            w[k] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                          .dstSet = set,
                                          .dstBinding = k,
                                          .descriptorCount = 1,
                                          .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                          .pBufferInfo = &info[k]};
        vkUpdateDescriptorSets(g_vk.dev, 3, w, 0, NULL);
        HarvestParams p = {(u32)r[i].first, room, MIR_HEAD + room * entry, entry};
        rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_hv.layout, 0, 1, &set, 0, NULL);
        rec_CmdPushConstants(cb, g_hv.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
        vk_gpuprof_tag(VK_PROF_MIRROR_HARVEST);
        rec_CmdDispatch(cb, (u32)pages, 1, 1);
    }
    /* the output to the host; the masks cleared, before later programs set them again */
    barrier(cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_HOST_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    return 1;
}
static u64 out_bytes(u32 room, u64 pages, u32 entry) { return ((u64)MIR_HEAD + (u64)room * entry + pages) * 4; }

/* the programs' writes of the mirror recorded so far, a count: the GPU thread's */
u64 g_vk_mir_gen;
#define g_mir_gen g_vk_mir_gen
u64 vk_mirror_write_gen(void) { return g_mir_gen; }
u32 vk_mirror_fold(VkCommandBuffer cb, VkBuffer log, u64 log_size, const VkMirFold* f, u32 n) {
    u64 salign = g_vk.props.limits.minStorageBufferOffsetAlignment, mask_size = AS_SIZE / 8;
    u32 cleared = 0;
    if (salign < 4) salign = 4;
    pipe_init(&g_fold, mirror_fold_spv, mirror_fold_spv_size, 2, sizeof(FoldParams), "fold");
    /* the dispatch's stores (its log), and the folds before, before the ORs */
    barrier(cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_fold.pipe);
    for (u32 i = 0; i < n; i++) {
        /* the mask's binding at a byte the device binds at, before the buffer's first bit */
        u64 at = (f[i].cpu / 8) & ~(salign - 1), rel = f[i].cpu - at * 8;
        u64 range = ((rel + f[i].len + 31) / 32 + 1) * 4;
        if (range > mask_size - at) range = mask_size - at;
        VkDescriptorSet set = vk_desc_alloc(g_fold.ds);
        if (!set) fatal("vulkan: no descriptors to log the GPU mirror's writes"); /* the dispatch is recorded */
        VkDescriptorBufferInfo info[2] = {{log, 0, log_size}, {g_mir.mask, at, range}};
        VkWriteDescriptorSet w[2];
        for (u32 k = 0; k < 2; k++)
            w[k] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                          .dstSet = set,
                                          .dstBinding = k,
                                          .descriptorCount = 1,
                                          .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                          .pBufferInfo = &info[k]};
        vkUpdateDescriptorSets(g_vk.dev, 2, w, 0, NULL);
        u32 flags = f[i].part * SH_WLOG_PART;
        FoldParams p = {flags, flags + SH_WPAGE_SLOT, (u32)(rel / 32), (u32)(rel % 32), f[i].len};
        rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_fold.layout, 0, 1, &set, 0, NULL);
        rec_CmdPushConstants(cb, g_fold.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
        vk_gpuprof_tag(VK_PROF_MIRROR_FOLD);
        /* a workgroup for 128 of the part's windows, all of them: the shader reads and clears only the ones written */
        rec_CmdDispatch(cb, SH_WPAGE_SLOT / 128, 1, 1);
        cleared |= 1u << f[i].part;
    }
    for (u32 i = 0; i < n; i++) vk_mirror_wrote(f[i].cpu, f[i].len); /* pending until the submit's harvest */
    g_mir_gen++; /* a program wrote the mirror: the next read of it in place takes a barrier (vk_mirror_write_gen) */
    return cleared;
}

/* records into cb the harvest of ranges r (n, joined and sorted, which it copies), with entries of entry words, as a
   batch of submit's */
static void harvest_batch(VkCommandBuffer cb, u64 submit, const MirRange* r, u32 n, u32 entry) {
    SNX_ZONE(z_hv, "vk pres mirror harvest");
    MirRange* kept = malloc((size_t)n * sizeof *kept);
    if (!kept) fatal("Out of memory recording the GPU mirror's writes");
    memcpy(kept, r, (size_t)n * sizeof *kept);
    u64 pages = 0;
    for (u32 i = 0; i < n; i++) pages += r[i].end - r[i].first;
    u32 room = pages < g_mir_room ? (u32)pages : g_mir_room;
    VkBuffer out;
    u64 at;
    DevMem mem;
    u32* p = (u32*)(void*)vk_stage_back(out_bytes(room, pages, entry), &out, &at, &mem);
    if (!p || !harvest_record(cb, kept, n, out, at, out_bytes(room, pages, entry), room, entry, VK_NULL_HANDLE))
        fatal("vulkan: no memory to land the GPU mirror's writes in");
    /* The entry code says why: MIR_ENTRY_PAGE brings back only masks of pages the mirror still owns, MIR_ENTRY the
       bytes too. Pages past the room need a pass of their own when they land, which says why they are left here. The
       plot is the bytes of readback this harvest asks for. */
    SNX_ZONE_VALUE(z_hv, pages);
    SNX_ZONE_TEXT(z_hv, "entry %u, room %u, %llu pages past room: submit wrote more, own pass", entry, room,
                  (unsigned long long)(pages > g_mir_room ? pages - g_mir_room : 0));
    SNX_PLOT("vk pres mirror harvest bytes", (double)out_bytes(room, pages, entry));
    if (g_mir_nbatch == g_mir_capbatch) {
        u32 cap = g_mir_capbatch ? g_mir_capbatch * 2 : 16;
        MirBatch* grown = realloc(g_mir_batch, (size_t)cap * sizeof *grown);
        if (!grown) fatal("Out of memory recording the GPU mirror's writes");
        g_mir_batch = grown;
        g_mir_capbatch = cap;
    }
    g_mir_batch[g_mir_nbatch++] = (MirBatch){submit, kept, n, room, entry, pages, p, mem};
    g_mir_stats.harvests++;
}
void vk_mirror_harvest(VkCommandBuffer cb, u64 submit) {
    if (!g_mir_nnow) return;
    /* each range listed gave its pages a count (vk_mirror_wrote), and the batch takes one away from the pages of each
       joined range once it is done (vk_mirror_done). Where the ranges met, the joined ones take their own count first,
       then the written ones lose theirs, so a page never reads as not pending meanwhile. Without it the pages of two
       buffers that overlap stayed pending for good, and each CPU read of them waited for the GPU. The batch's ranges
       hold the written ones until then */
    u32 n0 = g_mir_nnow;
    MirRange* r = malloc((size_t)n0 * sizeof *r);
    if (!r) fatal("Out of memory recording the GPU mirror's writes");
    memcpy(r, g_mir_now, (size_t)n0 * sizeof *r);
    u32 n = ranges_join(g_mir_now, g_mir_nnow);
    if (n < n0) {
        for (u32 i = 0; i < n; i++) mir_pend_pages(g_mir_now[i].first, g_mir_now[i].end - 1, 1);
        for (u32 i = 0; i < n0; i++) mir_pend_pages(r[i].first, r[i].end - 1, -1);
    }
    free(r);
    if (!own_traps()) { /* no traps: every page lands with its bytes once done */
        harvest_batch(cb, submit, g_mir_now, n, MIR_ENTRY);
        g_mir_nnow = 0;
        return;
    }
    /* With traps, a page the CPU touched lately (a landing noted it: vk_own_cpu_read) comes back with its bytes and
       lands in guest memory once done, so that the CPU's next touch finds it there; the others stay GPU-owned in the
       mirror and only their masks come back (own_entries). Published again each submit, the pages one game's CPU
       writes beside its programs' results each frame were landed at its touch, about 180 times a second, each a copy
       and a wait for the GPU on the thread that touched them */
    u64 cap = 0; /* a piece for each granule at most */
    for (u32 i = 0; i < n; i++) cap += (g_mir_now[i].end - g_mir_now[i].first + 15) / 16 + 1;
    MirRange* hot = malloc((size_t)cap * sizeof *hot);
    MirRange* cold = malloc((size_t)cap * sizeof *cold);
    if (!hot || !cold) fatal("Out of memory recording the GPU mirror's writes");
    u32 nhot = 0, ncold = 0;
    for (u32 i = 0; i < n; i++)
        for (u64 a = g_mir_now[i].first, e; a < g_mir_now[i].end; a = e) {
            e = (a / 16 + 1) * 16; /* a granule of vk_own_cpu_read's, 64 KiB */
            if (e > g_mir_now[i].end) e = g_mir_now[i].end;
            int touched = vk_own_cpu_read(a << 12, (e - a) << 12, MIR_HOT_PRESENTS);
            MirRange* list = touched ? hot : cold;
            u32* nl = touched ? &nhot : &ncold;
            if (*nl && list[*nl - 1].end == a)
                list[*nl - 1].end = e;
            else
                list[(*nl)++] = (MirRange){a, e};
        }
    if (ncold) harvest_batch(cb, submit, cold, ncold, MIR_ENTRY_PAGE);
    if (nhot) harvest_batch(cb, submit, hot, nhot, MIR_ENTRY);
    free(hot);
    free(cold);
    g_mir_nnow = 0;
}

static int bit(const u32* m, u32 b) { return m[b / 32] >> (b % 32) & 1; }
/* the first clear bit of a page's mask from b on, 4096 for none: a word at a time. Found a bit at a time, the runs of
   the 24,000 pages one game's upscaler writes a frame took about 30 ms of their landing's 51 (a GPU without memory
   traps lands every page the mirror's programs write) */
static u32 run_end(const u32* m, u32 b) {
    while (b < 4096) {
        u32 clear = ~m[b / 32] >> (b % 32);
        if (clear) return b + snx_ctz32(clear);
        b = (b / 32 + 1) * 32;
    }
    return 4096;
}
/* entry e of an output, whose bytes are the GPU's: the bytes its mask gives into guest memory and the shadow. On a page
   with a shadow, a byte where guest memory no longer holds the shadow's keeps the CPU's: the shadow holds what the
   submission's checks saw, every CPU write from before it, so the CPU wrote that byte after the submission, while the
   GPU ran it or after. The game waited for that work before it wrote (a write during it is a race on the console too),
   so its byte is the newer. The shadow keeps its byte there, and the next binding copies the CPU's into the
   mirror. Landed over it, the CPU's writes were lost to guest memory and the mirror both, and no check could see them
   (one game's light lists, about 8,000 bytes a second, squares of wrong lighting on its characters) */
static void land_entry(const u32* e) {
    u64 cpu = (u64)e[0] << 12;
    const u32* mask = e + 4;
    const u8* data = (const u8*)(e + 132);
    u64 p = (cpu % MIR_G) >> 12;
    u32 any = 0;
    g_mir_diff.land_pages++;
    for (u32 w = 0; w < 128; w++) any |= mask[w];
    if (!any) {
        gpu_mem_written_cpu(cpu, 4096);
        return;
    }
    /* before the landings below: a GPU-side write they make, or one on another thread, stamps a later one */
    u64 gen = gpu_mem_generation();
    /* Once for the page, not for each run of it: own_acquire lands whole pages, and a pending render target over a
       run is over the page. Mostly none is, and each run asked through every GPU address that maps the page: one
       game's mirror landings made 43 million of those asks in about 100 s, and 612 found a target */
    own_acquire(cpu, 4096);
    const int targets = vk_rt_pending_cpu(cpu, 4096);
    Gran* r =
        cpu / MIR_G < g_mir.granules ? atomic_load_explicit(&g_mir.gran[cpu / MIR_G], memory_order_relaxed) : NULL;
    for (u32 a = 0; a < 4096;) {
        u32 rest = mask[a / 32] >> (a % 32);
        if (!rest) { /* none from a to the word's end */
            a = (a / 32 + 1) * 32;
            continue;
        }
        a += snx_ctz32(rest);
        u32 b = run_end(mask, a + 1);
        if (targets) { /* as before for each run: a target's write-back in one may change the page's owners */
            gen = gpu_mem_generation();
            own_acquire(cpu + a, b - a);
            vk_rt_before_write_cpu(cpu + a, b - a);
        }
        /* The shadow doesn't hold bytes either put into guest memory: an owner's landing lets go of it
           (vk_mirror_landed, so the valid bit is read after the landings above), and a render target's write-back
           stamps a generation (any GPU-side write does, here or on another thread). Nor does a page that had other owners when it was given its bytes hold theirs
           (own_stage), whose landing can also come just after the binding gave the page its shadow again. Compared
           with such a shadow, their bytes read as the CPU's and the program's went: those land as before, into the
           shadow too where the page has one, which it keeps (a binding's landed_run takes a write-back's bytes in):
           let go of, the next binding would fill the whole page from guest memory, over bytes later submits left
           pending there */
        int valid = r && (atomic_load_explicit(&r->valid[p / 64], memory_order_relaxed) >> (p % 64) & 1);
        u8 *g = GP(cpu + a), *s = valid ? r->shadow + p * 4096 + a : NULL;
        const u8* d = data + a;
        if (valid && gpu_mem_generation() == gen && !(r->owned_at_fill[p / 64] >> (p % 64) & 1)) {
            u32 k = 0;
            for (; k + 8 <= b - a; k += 8) { /* eight at a time where the CPU changed none */
                u64 x, y;
                memcpy(&x, g + k, 8);
                memcpy(&y, s + k, 8);
                if (x == y) {
                    memcpy(g + k, d + k, 8);
                    memcpy(s + k, d + k, 8);
                } else
                    for (u32 j = k; j < k + 8; j++)
                        if (g[j] == s[j]) g[j] = s[j] = d[j];
            }
            for (; k < b - a; k++)
                if (g[k] == s[k]) g[k] = s[k] = d[k];
        } else {
            memcpy(g, d, b - a);
            if (s) memcpy(s, d, b - a);
        }
        g_mir_stats.landed_bytes += b - a;
        a = b;
    }
    gpu_mem_written_cpu(cpu, 4096); /* caches built from the page take its new bytes */
}

static int u64_cmp(const void* a, const void* b) {
    u64 x = *(const u64*)a, y = *(const u64*)b;
    return (x > y) - (x < y);
}
/* the entries of the pages the mirror's programs wrote, once done, to be taken in and published (vk_mirror_publish):
   MIR_ENTRY_PAGE words each, as the harvest wrote them */
static u32* g_mir_q;
static u32 g_mir_nq, g_mir_capq;
/* The pages of an output of entries without bytes stay GPU-owned in the mirror (docs/platforms/nx/ounce.md), at the
   next point where nothing is being recorded (vk_mirror_publish), pending until then as before. Taking them in records:
   done here, in a landing, which runs where a command buffer is being begun (a frame's recycling, whose pool reset then
   dropped the copies and began the buffer again), a draw set up or a submission made, it crashed in the driver. Landing
   each page the programs wrote at every submit took most of the GPU thread in one game's menus, for pages the CPU
   mostly never read */
static void own_entries(const u32* out, u32 n) {
    if (!n) return;
    if (g_mir_nq + n > g_mir_capq) {
        u32 cap = (g_mir_nq + n) * 2;
        u32* grown = realloc(g_mir_q, (size_t)cap * MIR_ENTRY_PAGE * sizeof *grown);
        if (!grown) fatal("Out of memory keeping the GPU mirror's writes");
        g_mir_q = grown;
        g_mir_capq = cap;
    }
    memcpy(g_mir_q + (size_t)g_mir_nq * MIR_ENTRY_PAGE, out + MIR_HEAD, (size_t)n * MIR_ENTRY_PAGE * sizeof *out);
    g_mir_nq += n;
    for (u32 i = 0; i < n; i++) {
        u64 pg = out[MIR_HEAD + i * MIR_ENTRY_PAGE];
        mir_pend_pages(pg, pg, 1);
    }
}
/* First the CPU's changes to the pages since they were brought up to date go into the mirror: a byte both wrote keeps
   the CPU's, as a landing of the logged bytes keeps it (land_entry). Then each run of them is published over guest
   memory with the mirror as its owner, written by the submission holding those copies, made first. The CPU's first
   touch lands a page whole, which is exact: none of its bytes can change in between. Publishing can write a render
   target back, which can land again: the queue is taken first, and a publishing inside takes none */
static int g_mir_publishing; /* in vk_mirror_publish: a result over its pages lands after it (vk_buf_land_deferred) */
int vk_mirror_publishing(void) { return g_mir_publishing; }
void vk_mirror_publish(void) {
    int busy = g_mir_publishing;
    if (g_mir.on <= 0 || !g_mir_nq || busy || vk_rec_unsafe()) return;
    g_mir_publishing = 1;
    u32* q = g_mir_q;
    u32 n = g_mir_nq;
    g_mir_q = NULL;
    g_mir_nq = g_mir_capq = 0;
    u64* pages = malloc((size_t)n * sizeof *pages);
    if (!pages) fatal("Out of memory keeping the GPU mirror's writes");
    Up u = {0};
    int ordered = 0; /* the owners' copies after the work before them: once a publish */
    for (u32 i = 0; i < n; i++) {
        const u32* e = q + i * MIR_ENTRY_PAGE;
        const u32* mask = e + 4;
        u64 cpu = (u64)e[0] << 12, p = (cpu % MIR_G) >> 12;
        Gran* r =
            cpu / MIR_G < g_mir.granules ? atomic_load_explicit(&g_mir.gran[cpu / MIR_G], memory_order_relaxed) : NULL;
        pages[i] = cpu >> 12;
        if (!r || mirror_owns(cpu, 4096)) continue; /* the mirror's already: the CPU couldn't change it */
        static u8 page[4096];
        OwnRange o[16];
        /* a page landed since it was brought up to date has no shadow: every byte the program didn't log is guest
           memory's (sh at the page's own bytes compares none equal) */
        int valid = atomic_load_explicit(&r->valid[p / 64], memory_order_relaxed) >> (p % 64) & 1;
        const u8* sh = valid ? r->shadow + p * 4096 : NULL;
        u32 owned = own_stage(cpu, 4096, page, o, 16);
        if (owned > 16) continue; /* other owners' bytes all over it: theirs went into the mirror when it was bound */
        if (!valid) {
            /* every byte the program didn't log but the owned parts', which own_stage left in page as they were
               (another page's): their owners' bytes go in from the resources (up_owned), recorded now, before the
               copy of the bytes gathered here */
            for (u32 a = 0, k = 0; a < 4096;) {
                const u32 own_at = k < owned ? (u32)(o[k].addr - cpu) : 4096;
                if (a >= own_at) {
                    a = (u32)(o[k].addr + o[k].size - cpu);
                    k++;
                    continue;
                }
                if (bit(mask, a)) {
                    a++;
                    continue;
                }
                u32 b = a + 1;
                while (b < own_at && !bit(mask, b)) b++;
                memcpy(up_bytes(&u, cpu + a, b - a), page + a, b - a);
                a = b;
            }
            if (owned) {
                if (!ordered) copies_after_work();
                ordered = 1;
                up_owned(cpu, 4096);
            }
            continue;
        }
        for (u32 k = 0; k < owned; k++) memcpy(page + (o[k].addr - cpu), sh + (o[k].addr - cpu), o[k].size);
        /* a page that had other owners when it was given its bytes: the shadow may not hold theirs, so a byte the
           program logged keeps the program's, as with no shadow */
        const u32* logged = r->owned_at_fill[p / 64] >> (p % 64) & 1 ? mask : NULL;
        for (u32 a = 0; a < 4096;) {
            u64 x, y;
            if (!(a & 7)) { /* eight at a time where they agree */
                memcpy(&x, page + a, 8);
                memcpy(&y, sh + a, 8);
                if (x == y) {
                    a += 8;
                    continue;
                }
            }
            if (page[a] == sh[a] || (logged && bit(logged, a))) {
                a++;
                continue;
            }
            u32 b = a + 1;
            while (b < 4096 && page[b] != sh[b] && !(logged && bit(logged, b))) b++;
            memcpy(up_bytes(&u, cpu + a, b - a), page + a, b - a);
            memcpy(r->shadow + p * 4096 + a, page + a, b - a);
            a = b;
        }
    }
    if (!up_end(&u)) fatal("vulkan: no staging to bring the GPU mirror up to date");
    /* those copies before whatever reads the mirror next, a buffer's reader */
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                           .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           .dstStageMask = vk_buffer_stages(),
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vk_render_end();
    rec_CmdPipelineBarrier2(vk_cmd(), &d);
    vk_submit(VK_NULL_HANDLE, 0, VK_NULL_HANDLE);
    u64 submit = vk_last_submit();
    free(q);
    qsort(pages, n, sizeof *pages, u64_cmp);
    VkOwnRes* res = vk_own_res_borrow(g_mir.buf);
    if (!res) fatal("Out of memory keeping the GPU mirror's writes");
    atomic_store_explicit(&res->written, submit, memory_order_relaxed);
    for (u32 i = 0; i < n;) {
        u32 j = i + 1;
        while (j < n && pages[j] <= pages[j - 1] + 1) j++;
        u64 cpu = pages[i] << 12, len = (pages[j - 1] + 1 - pages[i]) << 12;
        /* where it can't own them, they land whole from the mirror now. Their shadow stays (the CPU can't change them
           while they are owned) until they land (vk_mirror_landed) */
        vk_own_publish_submitted(cpu, len, res, cpu);
        i = j;
    }
    for (u32 i = 0; i < n; i++) mir_pend_pages(pages[i], pages[i], -1);
    vk_own_res_unref(res);
    g_mir_stats.owned_pages += n;
    free(pages);
    g_mir_publishing = 0;
    vk_buf_land_deferred();
}
/* guest memory [cpu, cpu + size) landed from an owner, the mirror or another: its pages' shadow is let go of, and the
   next binding brings them up to date from guest memory whole, which holds what landed */
/* A landing calls it without vk_lock while the GPU copies (own.c's land_start): g_mir_land_lk keeps a granule from going
   meanwhile (gran_release, which holds vk_lock and takes it after). A binding under vk_lock that sets a page's bit
   again just after this clears it keeps the shadow it read before the landing. That costs one compare too few, never
   wrong bytes: the mirror holds the owner's bytes, which are the landed ones, and a later CPU write differs from the
   old shadow, so the next binding copies it. The page had the owner when the binding gave it its bytes, so neither
   land_entry nor vk_mirror_publish holds the program's bytes against that shadow (owned_at_fill) */
static PMutex g_mir_land_lk = PMUTEX_INIT;
void vk_mirror_landed(u64 cpu, u64 size) {
    if (g_mir.on <= 0 || !size) return;
    /* the sync's held pages there are dirty: the mirror holds the CPU's bytes of them, not the owner's (sync_first) */
    vk_mirror_runtime_wrote(cpu, size);
    pm_lock(&g_mir_land_lk);
    for (u64 pg = cpu >> 12, e = (cpu + size - 1) >> 12; pg <= e; pg++) {
        u64 g = (pg << 12) / MIR_G, p = ((pg << 12) % MIR_G) >> 12;
        Gran* r = g < g_mir.granules ? atomic_load_explicit(&g_mir.gran[g], memory_order_acquire) : NULL;
        if (!r) continue;
        atomic_fetch_and_explicit(&r->valid[p / 64], ~(1ull << (p % 64)), memory_order_relaxed);
        atomic_store_explicit(&r->ck_lo, 0, memory_order_relaxed);
        atomic_store_explicit(&r->ck_hi, 0, memory_order_relaxed);
    }
    pm_unlock(&g_mir_land_lk);
}
/* the pages an output couldn't take, copied by a pass of their own on a command buffer of the mirror's, waited for,
   and landed: the work that wrote them is done, and so is all that was submitted before */
static VkCommandPool g_mir_pool;
static VkCommandBuffer g_mir_cb;
static void harvest_left(const u32* left, u32 n) {
    /* Rare: the pages past the output's room need a pass of their own, which waits for the GPU. A message names the
       reason and a plot carries the wait's cost; no zone around a blocking wait. */
    SNX_MSG("vk pres: mirror harvest past its room, a pass of its own",
            sizeof("vk pres: mirror harvest past its room, a pass of its own") - 1);
    u64 t_left = snx_tracy_attached() ? plat_ns() : 0; /* a plot's alone */
    MirRange* r = malloc((size_t)n * sizeof *r);
    if (!r) fatal("Out of memory landing the GPU mirror's writes");
    for (u32 i = 0; i < n; i++) r[i] = (MirRange){left[i], (u64)left[i] + 1};
    u32 k = ranges_join(r, n);
    if (!g_mir_pool) {
        VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                      .queueFamilyIndex = g_vk.gfx_family};
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                          .commandBufferCount = 1};
        if (!VK_OK(vkCreateCommandPool(g_vk.dev, &pi, NULL, &g_mir_pool)))
            fatal("vulkan: no command pool for the GPU mirror");
        ai.commandPool = g_mir_pool;
        if (!VK_OK(vkAllocateCommandBuffers(g_vk.dev, &ai, &g_mir_cb)))
            fatal("vulkan: no command buffer for the GPU mirror");
    }
    u64 size = out_bytes(n, n, MIR_ENTRY);
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                              .size = size,
                              .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    DevMemWant aci = {.at = DM_CACHED, .mapped = 1};
    VkBuffer out;
    DevMem mem;
    DevMemInfo info;
    if (!VK_OK(vk_buffer_create(&bci, &aci, &out, &mem, &info)))
        fatal("vulkan: no memory to land the GPU mirror's writes in");
    /* its sets from a pool of its own, freed once it is done: it runs inside a landing (vk_mirror_done), where the
       frame's sets would start the frame's command buffer (vk_desc_alloc's vk_cmd). Started there, that command buffer
       outlived the present: the next frame's draws recorded into it after its slot came round again, past the
       recording thread, and bound their sets at once, which crashed in the driver */
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 * k};
    VkDescriptorPoolCreateInfo dpi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = k, .poolSizeCount = 1, .pPoolSizes = &ps};
    VkDescriptorPool dpool;
    if (!VK_OK(vkCreateDescriptorPool(g_vk.dev, &dpi, NULL, &dpool)))
        fatal("vulkan: no descriptor pool to land the GPU mirror's writes");
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_OK(vkBeginCommandBuffer(g_mir_cb, &bi));
    if (!harvest_record(g_mir_cb, r, k, out, 0, size, n, MIR_ENTRY, dpool))
        fatal("vulkan: no descriptor set left to land the GPU mirror's writes");
    VK_OK(vkEndCommandBuffer(g_mir_cb));
    vk_queue_lock(g_vk.gfx);
    u64 value = vk_host_next(&g_mir_landed); /* makes the semaphore at the first use */
    VkCommandBufferSubmitInfo ci = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = g_mir_cb};
    VkSemaphoreSubmitInfo done = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
                                  .semaphore = g_mir_landed.sem,
                                  .value = value,
                                  .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
                        .commandBufferInfoCount = 1,
                        .pCommandBufferInfos = &ci,
                        .signalSemaphoreInfoCount = 1,
                        .pSignalSemaphoreInfos = &done};
    int ok = value && VK_OK(vkQueueSubmit2(g_vk.gfx, 1, &si, VK_NULL_HANDLE));
    vk_queue_unlock(g_vk.gfx);
    ok = ok && vk_host_wait(&g_mir_landed, value);
    if (!ok || !VK_OK(vk_devmem_invalidate(mem, 0, VK_WHOLE_SIZE)))
        fatal("vulkan: could not land the GPU mirror's writes");
    vkDestroyDescriptorPool(g_vk.dev, dpool, NULL); /* its work is done */
    const u32* w = info.ptr;
    for (u32 i = 0; i < w[0] && i < n; i++) land_entry(w + MIR_HEAD + i * MIR_ENTRY);
    vk_devmem_buffer_destroy(out, mem);
    free(r);
    SNX_PLOT("vk pres mirror harvest wait ms", (double)(plat_ns() - t_left) / 1e6);
    SNX_PLOT("vk pres mirror harvest left pages", (double)n);
}

/* whether page lies in batch m's ranges, which are sorted and apart (harvest_batch) */
static int out_page_in(const MirBatch* m, u64 page) {
    u32 lo = 0, hi = m->n;
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;
        if (page < m->r[mid].first)
            hi = mid;
        else if (page >= m->r[mid].end)
            lo = mid + 1;
        else
            return 1;
    }
    return 0;
}
/* Whether batch m's output is one its harvest wrote (mirror_harvest.comp): n pages taken of its pages, n - room of them
   in the list of those left when they don't fit and none when they do, each a page of its ranges. A fault of the GPU's
   in the submission can leave the output as the staging ring had it before, other readbacks' bytes, while the driver
   counts the submission done and says the device is lost only later: one game landed pages terabytes past guest
   memory, and another read its list of those left past the buffer */
static int out_sane(const MirBatch* m) {
    const u32 n = m->out[0], left = m->out[1], take = n < m->room ? n : m->room;
    if (n > m->pages || left != (n > m->room ? n - m->room : 0)) return 0;
    for (u32 i = 0; i < take; i++)
        if (!out_page_in(m, m->out[MIR_HEAD + i * m->entry])) return 0;
    for (u32 i = 0; i < left; i++)
        if (!out_page_in(m, m->out[MIR_HEAD + m->room * m->entry + i])) return 0;
    return 1;
}
void vk_mirror_done(u64 done) {
    /* publishing a page can write a render target back, which can finish the commands and land through here again:
       a batch leaves the list before it is taken in, and a landing inside one takes none */
    static int busy;
    if (busy) return;
    busy = 1;
    u64 t_done = snx_tracy_attached() ? plat_ns() : 0, landed = 0; /* CPU time and pages of taking the harvests in */
    for (;;) {
        u32 b = 0;
        while (b < g_mir_nbatch && g_mir_batch[b].submit > done) b++;
        if (b == g_mir_nbatch) break;
        MirBatch batch = g_mir_batch[b], *m = &batch;
        memmove(g_mir_batch + b, g_mir_batch + b + 1, (size_t)(g_mir_nbatch - b - 1) * sizeof *g_mir_batch);
        g_mir_nbatch--;
        if (!VK_OK(vk_devmem_invalidate(m->mem, 0, VK_WHOLE_SIZE)))
            fatal("vulkan: could not read the GPU mirror's writes");
        if (!out_sane(m)) { /* landed, its words go to guest addresses it never had */
            char msg[200];
            snprintf(msg, sizeof msg,
                     "vulkan: the GPU mirror's results of submission %llu are not what its harvest writes: the GPU "
                     "faulted in that submission (driver reset or crash)",
                     (unsigned long long)m->submit);
            vk_lost_stop(msg);
        }
        u32 n = m->out[0], take = n < m->room ? n : m->room;
        vk_result_begin();
        if (m->entry == MIR_ENTRY_PAGE)
            own_entries(m->out, take);
        else
            for (u32 i = 0; i < take; i++) land_entry(m->out + MIR_HEAD + i * MIR_ENTRY);
        if (n > m->room) { /* the pages past its room: a pass of their own, which lands them, and more room */
            harvest_left(m->out + MIR_HEAD + m->room * m->entry, m->out[1]);
            while (g_mir_room < n * 2 && g_mir_room < (1u << 16)) g_mir_room *= 2;
            g_mir_stats.overflows++;
        }
        if (n > g_mir_span_max) g_mir_span_max = n;
        if (++g_mir_span_n == MIR_SPAN) {
            u32 room = MIR_ROOM_MIN;
            while (room < g_mir_span_max * 2 && room < (1u << 16)) room *= 2;
            g_mir_room = room;
            g_mir_span_max = g_mir_span_n = 0;
        }
        vk_result_end();
        g_mir_stats.pages += n;
        landed += n;
        for (u32 i = 0; i < m->n; i++) mir_pend_pages(m->r[i].first, m->r[i].end - 1, -1);
        free(m->r);
    }
    SNX_PLOT("vk pres mirror land ms", (double)(plat_ns() - t_done) / 1e6);
    SNX_PLOT("vk pres mirror land pages", (double)landed);
    busy = 0;
}

/* a read of guest memory over pending writes: they land first, as other results do (buffer.c's land_reason) */
static int mir_pending(u64 gva, u64 len) {
    return len == ~0ull ? g_mir_nnow || g_mir_nbatch : pend_hit(&g_mir_pend, gva, len); /* ~0: anywhere */
}
/* the newest submission of a batch whose programs wrote guest memory [gva, gva + len), 0 for none, ~0 when the
   commands being recorded wrote there. Anywhere (len ~0, as mir_pending) asks the batches alone: the walk below would
   go over the 2^64 bytes of it a page at a time, with vk_lock held */
static u64 mir_batch_over(u64 gva, u64 len) {
    u64 at = 0;
    if (len == ~0ull) {
        for (u32 b = 0; b < g_mir_nbatch; b++)
            if (g_mir_batch[b].submit > at) at = g_mir_batch[b].submit;
        return g_mir_nnow ? ~0ull : at;
    }
    for (u64 o = 0; o < len;) {
        u64 cpu = 0, n = gmmu_run(gva + o, len - o, &cpu);
        if (!n) {
            n = 0x1000 - ((gva + o) & 0xFFF);
            if (n > len - o) n = len - o;
            o += n;
            continue;
        }
        const u64 first = cpu >> 12, end = (cpu + n + 4095) >> 12;
        for (u32 i = 0; i < g_mir_nnow; i++)
            if (g_mir_now[i].first < end && first < g_mir_now[i].end) return ~0ull;
        for (u32 b = 0; b < g_mir_nbatch; b++)
            for (u32 i = 0; i < g_mir_batch[b].n; i++)
                if (g_mir_batch[b].r[i].first < end && first < g_mir_batch[b].r[i].end && g_mir_batch[b].submit > at)
                    at = g_mir_batch[b].submit;
        o += n;
    }
    return at;
}
void vk_mirror_mem_need(u64 gva, u64 len) {
    if (g_mir.on <= 0 || !len || !mir_pending(gva, len)) return;
    u64 t_need = snx_tracy_attached() ? plat_ns() : 0; /* a plot's alone */
    vk_lock();
    /* the submits the GPU has already finished are landed first, which hands over their pages with no wait at all: a
       finish submits what is being recorded and waits for every submission the game has open, and this game's pages
       are usually done by the time the CPU reads them */
    u64 submitted = 0, done = 0;
    vk_submit_progress(&submitted, &done);
    if (done) vk_land_through(done);
    /* pages harvested and only waiting for their publish need nothing of the GPU: published first. Then those of a
       batch submitted already: that submission waited for and landed, not every one the game has open, nor what is
       being recorded. In one game, a draw's writable range over such pages finished all the GPU's work about once in
       two presents, on the thread that records the draws */
    if (mir_pending(gva, len)) vk_mirror_publish();
    if (mir_pending(gva, len)) {
        const u64 at = mir_batch_over(gva, len);
        if (at && at != ~0ull && at <= submitted) {
            vk_wait_submit_letting_go(at);
            vk_land_through(at);
            vk_mirror_publish();
        }
    }
    /* a finish takes what is left in, and publishing them makes them the mirror's: the CPU's touch lands them. The GPU
       thread may record meanwhile: what it submits after is published below, and lands at the CPU's touch */
    if (mir_pending(gva, len)) {
        SNX_MSG("vk pres: a CPU read of pending mirror bytes needs a finish",
                sizeof("vk pres: a CPU read of pending mirror bytes needs a finish") - 1);
        vk_finish_letting_go(); /* the wait is outside any zone; only its total cost is plotted */
    }
    vk_mirror_publish();
    vk_unlock();
    SNX_PLOT("vk pres mirror mem need ms", (double)(plat_ns() - t_need) / 1e6);
}

/* Granule g's memory given back, in the batch of sparse binds ahead of the next submission, which waits for the
   work submitted before it (memory.c): no binding took the granule for MIR_IDLE presents, so no command being
   recorded reads it. 0 when it stays: a program's writes in it have not landed, or pages of it are published as the
   mirror's own, whose only bytes are here. Those land now, as the CPU's touch would land them, and the granule goes
   at a later call */
static void sync_granule_gone(u64 g);
static int gran_release(u64 g) {
    Gran* r = atomic_load_explicit(&g_mir.gran[g], memory_order_relaxed);
    const u64 base = g * MIR_G;
    if (pend_hit_pages(&g_mir_pend, base >> 12, (base + MIR_G - 1) >> 12)) return 0;
    if (own_any()) {
        OwnRange o[16];
        u32 k = own_lookup(base, MIR_G, o, 16);
        int own = k > 16; /* more owners than looked at: one of them may be the mirror */
        for (u32 i = 0; i < k && i < 16; i++) own |= ((const VkOwnRes*)o[i].res)->buf == g_mir.buf;
        if (own) {
            own_acquire(base, MIR_G);
            return 0;
        }
    }
    VkSparseMemoryBind b[2] = {{.resourceOffset = g * MIR_G, .size = MIR_G},
                               {.resourceOffset = g * MIR_MASK_G, .size = MIR_MASK_G}};
    if (!vk_buffer_sparse_bind(g_mir.buf, &b[0], r->mem, MIR_G, 1)) return 0; /* no batch to put it in: it stays */
    const u64 batch = vk_buffer_sparse_bind(g_mir.mask, &b[1], r->mask, MIR_MASK_G, 1); /* the later of the two */
    if (!batch) fatal("vulkan: could not unbind a granule of the GPU mirror's mask");
    gone_add(g, batch);
    pm_lock(&g_mir_land_lk); /* a landing without vk_lock may be in vk_mirror_landed */
    atomic_store_explicit(&g_mir.gran[g], NULL, memory_order_release);
    pm_unlock(&g_mir_land_lk);
    sync_granule_gone(g);
    free(r->shadow);
    free(r);
    g_mir.bound--;
    g_mir.released++;
    vk_ledger_heap(VK_OWN_MIRROR, -(i64)MIR_G); /* its shadow */
    return 1;
}
/* The mirror's granules that no binding took for MIR_IDLE presents give their memory back when the device's memory
   is short (four fifths of the budget in use, where owned.c starts to land kept results). A granule is 2 MiB of the
   device's memory, its mask, and 2 MiB of host memory for its shadow, and the mirror never let one go: in one game
   100 of its 117 granules, bound by the programs of its menus, took no binding through most of a race, 225 MB of the
   device's memory, while its textures were evicted for room. One bound again later takes guest memory's bytes
   whole, as a new one does. A few a call, each a part of the granules: a landing is a round trip to the GPU */
#define MIR_IDLE       600
#define MIR_IDLE_TIGHT 120 /* past nine tenths of the budget: a granule bound again takes system memory where the GPU's
                              has none, so letting it go sooner costs a copy of its bytes, not a stall */
#define MIR_RELEASE 8
void vk_mirror_trim(void) {
    if (g_mir.on <= 0 || !g_mir.bound || vk_rec_unsafe()) return;
    u64 usage, budget;
    vk_mem_use(&usage, &budget);
    if (usage < budget / 5 * 4) return;
    /* Rare maintenance: the device's memory is past four fifths of its budget, so idle mirror granules give their
       memory back. The tighter cut is a short reason for the shorter idle wait. */
    SNX_ZONE_T(z_trim, "vk pres mirror trim", "memory past four fifths of budget, idle %u%s",
               usage >= budget / 10 * 9 ? MIR_IDLE_TIGHT : MIR_IDLE,
               usage >= budget / 10 * 9 ? " (tight)" : "");
    const u32 idle = usage >= budget / 10 * 9 ? MIR_IDLE_TIGHT : MIR_IDLE;
    u32 done = 0;
    for (u64 n = 0; n < g_mir.granules / 8 && done < MIR_RELEASE; n++) {
        u64 g = g_mir.trim_at++ % g_mir.granules;
        const Gran* r = atomic_load_explicit(&g_mir.gran[g], memory_order_relaxed);
        if (r && (u32)(g_vk_present - r->used) >= idle) {
            gran_release(g);
            done++;
        }
    }
}
u64 vk_mirror_released(void) { return g_mir.released; }
u64 vk_mirror_idle(u32 presents) {
    u64 n = 0;
    for (u64 g = 0; g_mir.on > 0 && g < g_mir.granules; g++)
        n += atomic_load_explicit(&g_mir.gran[g], memory_order_relaxed) &&
             (u32)(g_vk_present - atomic_load_explicit(&g_mir.gran[g], memory_order_relaxed)->used) >= presents;
    return n;
}
void vk_mirror_stats(u64* granules, u64* harvests, u64* pages, u64* landed, u64* overflows, u32* room) {
    *granules = g_mir.bound;
    *harvests = g_mir_stats.harvests;
    *pages = g_mir_stats.pages;
    *landed = g_mir_stats.landed_bytes;
    *overflows = g_mir_stats.overflows;
    *room = g_mir_room;
}

/* ---- the sync at each submit on the GPU (docs/dev/gpu-draw-path.md step 1) ----
   The draws' bindings mark their pages held. At each submit the CPU names the held pages written since the last sync
   (the write tracking for the game's CPU, the write watch for the runtime's own writes) and the pages held for the
   first time. The CPU copies those pages whole into staging, with no compare and no shadow, as no program of these
   draws writes the mirror, and one vkCmdCopyMemoryIndirectKHR copies them into the mirror. A page that the GPU owns
   is left out: its landing is a write the watch sees. Imports of guest memory are not the source: the write
   tracking does not watch an import's pages (vk_written_since is -1 there), so a sync from imports copied every held
   page at each submit, and a draw that finds an import where imports are dear reads it in place over the bus. A run
   that made them for the sync ran at a seventh of its speed. The leaves are never freed, so the write watch reads
   them on any thread with no lock */
#include "nx/gpu/vk/mirror_check_spv.h" /* compiled from mirror_check.comp by the build (cmake/glsl.cmake) */
typedef struct {
    _Atomic u64 held[MIR_PAGES / 64];  /* pages a binding marked */
    _Atomic u64 dirty[MIR_PAGES / 64]; /* held pages to copy at the next sync: new ones, and those written (any thread) */
    /* dirty pages whose only writes since the sync are inline constant buffer words that cbver.c landed: the ring's
       word log holds those words, so a ring version of a bank there is the mirror's bytes with them over it */
    _Atomic u64 ldirty[MIR_PAGES / 64];
    /* held pages that the sync's scan found the CPU wrote since the last sync (sync_run), for sync_words: the sync
       thread alone */
    u64 cpuw[MIR_PAGES / 64];
    u64 synced[MIR_PAGES / 64];        /* held pages whose copy a sync recorded: the check compares only those */
    /* held pages that a binding asked for since the last sync. A synced page that the CPU wrote again with none is let
       go at the sync, not copied (vk_mirror_submit_sync) */
    _Atomic u64 bound[MIR_PAGES / 64];
    /* pages that a GPU result (g_pend_blk) covered at the last sync or gained or lost since: the bytes that the sync
       copied there may not be the result's, so a draw doesn't read the mirror there (vk_mirror_read). The pending
       pages' watch sets them (sync_pend_watch), and each sync sets them anew from the results left */
    _Atomic u64 pend[MIR_PAGES / 64];
    u32 clock;                         /* the write tracking's clock before the last sync */
    /* held pages the tracking found not written since clock, in epoch clean_epoch with that clock: a check that the
       lookups' caches also trust for its epoch (vk_ww_epoch) */
    u64 clean[MIR_PAGES / 64];
    u32 clean_epoch, clean_clock;
    /* held pages that the game's CPU wrote since clock, copied into the mirror before this submission's draws at a
       binding's ask (sync_early), in epoch early_epoch with that clock. The tracking takes a page in once an epoch, so
       no later write in the epoch shows: the copy holds for the epoch, as the clean bits do */
    u64 early[MIR_PAGES / 64];
    u32 early_epoch, early_clock;
    int listed;
    /* pages held anew since the last sync, or a scan that could not tell (-1): a sync with the tracking quiet scans
       this granule still. One granule over imported pages answered -1 at each sync, and kept 53 of 74 syncs a present
       from the quiet path while it stopped it for every granule */
    int rescan;
    u32 scan_clock; /* draw_state_check: the write tracking's clock before the last scan of submission scan_sub */
    u64 scan_sub;
    /* held pages made dirty since the last sync by a write other than the check's twin (cbver.c): another runtime
       write, a landing of inline writes, a new hold. The ring source (vk_mirror_ring_source) of a check run lets a
       page dirty from the twin's writes alone through, and no other */
    _Atomic u64 other[MIR_PAGES / 64];
    /* draw_state_check, under vk_lock: the held pages that the twin wrote since the last sync (vk_mirror_twin_begin),
       those that a write other than the twin's possibly changed (taint), and each one's bytes' hash after the twin's
       last write */
    u64 twin[MIR_PAGES / 64], taint[MIR_PAGES / 64];
    u64* twin_hash;
} SyncG;
#define SYNC_SLOTS 4096u
typedef struct {
    u32 words, ranges, last_lo, last_hi, flag[SYNC_SLOTS];
} SyncCounts; /* mirror_check.comp's Counts */
typedef struct {
    u64 guest, mirror, counts;
    u32 words, slot, gen, cpu_lo, cpu_hi;
} SyncCheckParams;
#define SYNC_SEEN 1024u
/* a compare's binding by its slot, for the report of those that differed: the range, the dispatch's generation, the
   sync's tracking clock and the epoch when it was recorded, and its kind (vk_mirror_track) */
typedef struct {
    u64 a, e;
    u32 gen, clock, epoch, sub;
    int kind;
} SyncRec;
/* the bindings asked of the mirror (vk_mirror_serve), of one kind: those it served, and why the others were not */
typedef struct {
    u64 asked, served, pending, align, fresh, dirty, written, owned;
    u64 entries; /* inline constant buffer writes there not copied into the mirror yet (cbver.c) */
    u64 early;   /* served: pages the CPU wrote since the sync, copied before the draws (sync_early) */
    u64 landed;  /* the ring's: dirty pages there only from landed inline words, which its word log holds */
} SyncServe;
typedef struct {
    u64 sync_first; /* pages the sync copied before the draws, of held_first (S1c-1) */
    u64 tracks, no_run, held_new, held_first, syncs, sync_ns, cmds, copies, bytes, cpu_pages, owned, unmapped, let_go;
    u64 quiet, visits; /* the syncs with the tracking quiet, and the granules that they visited */
    u64 checks, check_same, check_skip, check_unaligned;
    SyncServe serve[3];
    /* the ring's compares (vk_mirror_compare_ring): run, and of those read back when their slot came again, the ones
       that differed and the ones that did not; and the banks of the ring over the check's own writes, with the pages
       that the twin record refused by cause (k_twin) */
    u64 ring_checks, ring_diff, ring_same, ring_twin, twin_refused[4];
    u64 ring_landed; /* ring banks over pages dirty only from landed inline words (sync_gran's serve 2) */
} SyncStats;
static const char* const k_twin[4] = {"written before the first twin write", "changed in a twin write's window",
                                      "changed between twin writes", "another write since the sync"};
static struct {
    int on; /* -1 until decided */
    u64 mirror_addr;
    SyncG* _Atomic* leaf; /* by granule */
    u64* list;            /* the granules with a leaf */
    u32 nlist, caplist;
    u64* touched; /* the granules touched since the last sync, taken at its start (sync_touched_take) */
    u32 ntouched, captouched;
    /* the last sync that scanned every granule: the tracking's epoch and its clock after the scan, and whether it was
       made. The granules' clock since (list_clock) */
    u32 full_epoch, full_clock, list_clock;
    int full_made;
    u64 (*run)[2]; /* the guest runs of the next sync, [cpu, n] */
    u32 nrun, caprun;
    u64 run_bytes;
    VkCopyMemoryIndirectCommandKHR* cmd; /* their copies from staging */
    u32 ncmd, capcmd;
    /* the copies from staging of the pages held for the first time in this submission, staged as a binding held
       them (sync_first), which go before its draws (vk_mirror_submit_sync) */
    VkCopyMemoryIndirectCommandKHR* first;
    u32 nfirst, capfirst;
    /* the check (2): its pipeline, its counts in host memory, and the bindings compared in this submission */
    MirPipe pipe;
    VkBuffer cbuf;
    DevMem cmem;
    const volatile SyncCounts* counts;
    u64 counts_addr;
    u32 gen, words0, ranges0;
    u64 seen[SYNC_SEEN], seen_sub;
    int checked; /* a check was recorded in this submission */
    SyncRec rec[SYNC_SLOTS];
    SyncStats st;
    u64 banks; /* the constant banks served since the start (vk_mirror_banks_served): st's count starts at each report */
} g_sync = {.on = -1};
static _Atomic(SyncG* _Atomic*) g_sync_pub; /* g_sync.leaf once made, for the write watch on any thread */
_Atomic u64 g_vk_sync_wrote; /* the runtime's writes over held pages, any thread */
#define g_sync_wrote g_vk_sync_wrote
/* The granules that a binding, a runtime write, a twin write, a landing of inline writes or a pending result touched
   since the last sync: a bit a granule, and a bit a word of those (top). A sync with the tracking quiet visits only
   these (vk_mirror_submit_sync). Made before g_sync_pub is published, so the write watch on any thread finds them. A
   writer sets its bits after its dirty bit (release), and the sync takes them before it reads the dirty bits
   (acquire), so a write that the sync misses marks its granule for the next one */
static _Atomic u64* g_sync_touch;
static _Atomic u64* g_sync_touch_top;
static u32 g_sync_touch_tops;
static void sync_touch(u64 g) {
    const u64 bit = 1ull << (g % 64);
    if (atomic_load_explicit(&g_sync_touch[g / 64], memory_order_relaxed) & bit) return;
    atomic_fetch_or_explicit(&g_sync_touch[g / 64], bit, memory_order_release);
    atomic_fetch_or_explicit(&g_sync_touch_top[g / 4096], 1ull << (g / 64 % 64), memory_order_release);
}
u64 vk_mirror_address(void) { return g_sync.mirror_addr; }
u64 vk_mirror_sync_wrote(void) { return atomic_load_explicit(&g_sync_wrote, memory_order_relaxed); }
/* the events after which the mirror may answer a range otherwise: each sync (its clocks, its bits), each granule that
   goes, and each drop of pages from the copies. The draws' kept answers end at each (render.c's C1) */
_Atomic u64 g_vk_sync_events;
#define g_sync_events g_vk_sync_events
_Atomic u64 g_vk_srv_events; /* moves on non-quiet syncs, granule release, and page drops */
#define g_srv_events g_vk_srv_events
static u64 srv_events_now(void) { return atomic_load_explicit(&g_srv_events, memory_order_acquire); }
u64 vk_mirror_events(void) { return atomic_load_explicit(&g_vk_sync_events, memory_order_acquire); }

/* S1c-2 of the G2 design: the servable bits. One bit for each 4 KiB GPU page that a constant bank was served over:
   the mirror holds its guest page, synced, with no writer since but the game's CPU (copied before the draws, S1c-1)
   and inline words (the word log). D2 binds a bank with its bits set with no ask. A leaf covers a 2 MiB GPU granule,
   whatever guest runs it maps (one game's granules map many: one run would cover 12 % of the banks), and holds while
   the GPU MMU table, the owners and the writes in place are as at its gen (memo_gen). A served ask sets the bits (vk_lock held). An event that makes a
   guest page unservable clears them at each GPU address that maps it (gmmu_aliases, any thread): a runtime write that
   is no landing of inline words, a GPU result over the page, a page let go or dropped, a granule gone */
#define SRV_TOP (1u << 19) /* GPU addresses below 2^40, 2 MiB a leaf */
/* D2: cur, the pages of bits that a served ask set since the leaf's stamp (the mirror's events, the write tracking's
   epoch and g_srv_reset as at the ask): the memo's span. A bank with its cur bits set binds with no ask
   (vk_mirror_blind). A new inline write over a page clears them (vk_mirror_srv_inline), and so does a landing of
   inline words, as the ask refuses both until their words are in the mirror */
/* D2b: span, the pages that an ask in the same span served, or refused for inline words alone (its entries, or pages
   dirty only from landed inline words): the mirror's bytes and the submission's word log give the bank, so the GPU
   composes it (gmmu_resolve.comp). Cleared as the bits are, not by inline words */
typedef VkSrvLeaf SrvLeaf;
_Atomic u32 g_vk_srv_reset; /* vk_mirror_srv_new: the inline words copied into the mirror went with a granule */
#define g_srv_reset g_vk_srv_reset
_Atomic u64 g_vk_srv_cur_clears;
#define g_srv_cur_clears g_vk_srv_cur_clears
int g_vk_srv_ready, g_vk_mir_sync_on;
u64 g_vk_mir_memo_gmmu, g_vk_mir_memo_own, g_vk_srv_blind_extra, g_vk_srv_compose_extra, g_vk_srv_asked_extra;
u32 g_vk_mir_memo_gen;
VkSrvLeaf* _Atomic* _Atomic g_vk_srv; /* SRV_TOP leaves, made at the first served ask */
#define g_srv g_vk_srv
static struct {
    u64 same, miss, unsafe[8];
    u64 landed; /* the ask refused for landed inline words alone, which D2 takes from the word log */
    u64 blind, asked; /* D2: the banks bound with no ask, and the banks asked as their cur bits were not set */
    u64 compose;      /* D2b: the banks whose span bits were set, for the GPU to compose */
    u64 span_bad;     /* draw_state_check: span set where the ask refused for another cause than inline words */
    u64 cur_ok, cur_bad[8]; /* draw_state_check: cur set where the ask served, and where it refused, by cause */
} g_srv_st;
static u32 memo_gen(void);
/* the leaf of gva's granule as of gen, its bits cleared where gen changed (make); NULL where there is none */
static SrvLeaf* srv_leaf(u64 gva, u32 gen, int make) {
    if (gva >> 40) return NULL;
    SrvLeaf* _Atomic* top = atomic_load_explicit(&g_srv, memory_order_acquire);
    if (!top) {
        if (!make) return NULL;
        top = calloc(SRV_TOP, sizeof *top);
        if (!top) fatal("Out of memory for the GPU mirror's servable bits");
        atomic_store_explicit(&g_srv, top, memory_order_release);
        g_vk_srv_ready = 1;
    }
    SrvLeaf* l = atomic_load_explicit(&top[gva >> 21], memory_order_acquire);
    if (!l) {
        if (!make) return NULL;
        l = calloc(1, sizeof *l);
        if (!l) fatal("Out of memory for the GPU mirror's servable bits");
        atomic_store_explicit(&top[gva >> 21], l, memory_order_release);
    }
    if (l->gen != gen) {
        if (!make) return NULL;
        for (u32 w = 0; w < MIR_PAGES / 64; w++) {
            atomic_store_explicit(&l->bits[w], 0, memory_order_relaxed);
            atomic_store_explicit(&l->cur[w], 0, memory_order_relaxed);
            atomic_store_explicit(&l->span[w], 0, memory_order_relaxed);
        }
        l->gen = gen;
        l->events = 0;
        l->run_gva = l->run_end = l->run_delta = 0;
        l->run_partial = 0;
    }
    return l;
}
/* the bits of [gva, gva + len) in one leaf: 1 where all are set */
static int srv_test(u64 gva, u64 len, u32 gen) {
    if (!len || (gva >> 21) != ((gva + len - 1) >> 21)) return 0;
    const SrvLeaf* l = srv_leaf(gva, gen, 0);
    if (!l) return 0;
    const u64 lo = (gva >> 12) % MIR_PAGES, hi = ((gva + len - 1) >> 12) % MIR_PAGES + 1;
    for (u64 w = lo / 64; w < (hi + 63) / 64; w++) {
        const u64 want = span_bits(w, lo, hi);
        if ((atomic_load_explicit(&l->bits[w], memory_order_relaxed) & want) != want) return 0;
    }
    return 1;
}
/* whether leaf l's cur bits are of now: no mirror event, epoch or reset since they were set */
static int srv_cur_now_epoch(const SrvLeaf* l, u32 epoch) {
    return l->events == srv_events_now() && l->epoch == epoch &&
           l->reset == atomic_load_explicit(&g_srv_reset, memory_order_relaxed);
}
static int srv_cur_now(const SrvLeaf* l) { return srv_cur_now_epoch(l, vk_ww_epoch()); }
/* leaf l's cur and span bits of now: cleared where their stamp is old */
static void srv_stamp(SrvLeaf* l) {
    if (srv_cur_now(l)) return;
    for (u32 w = 0; w < MIR_PAGES / 64; w++) {
        atomic_store_explicit(&l->cur[w], 0, memory_order_relaxed);
        atomic_store_explicit(&l->span[w], 0, memory_order_relaxed);
    }
    l->events = srv_events_now();
    l->epoch = vk_ww_epoch();
    l->reset = atomic_load_explicit(&g_srv_reset, memory_order_relaxed);
}
/* D2b: the span bits alone, for a bank that the ask refused for inline words alone */
static void srv_set_span(u64 gva, u64 len, u32 gen) {
    if (!len || (gva >> 21) != ((gva + len - 1) >> 21)) return;
    SrvLeaf* l = srv_leaf(gva, gen, 1);
    if (!l) return;
    srv_stamp(l);
    l->used_present = g_vk_present;
    const u64 lo = (gva >> 12) % MIR_PAGES, hi = ((gva + len - 1) >> 12) % MIR_PAGES + 1;
    for (u64 w = lo / 64; w < (hi + 63) / 64; w++) {
        const u64 want = span_bits(w, lo, hi);
        if ((atomic_load_explicit(&l->span[w], memory_order_relaxed) & want) != want)
            atomic_fetch_or_explicit(&l->span[w], want, memory_order_relaxed);
    }
}
static void srv_set_run(u64 gva, u64 len, u64 cpu, u32 gen) {
    if (!len || (gva >> 21) != ((gva + len - 1) >> 21)) return;
    SrvLeaf* l = srv_leaf(gva, gen, 1);
    if (!l) return;
    srv_stamp(l);
    l->used_present = g_vk_present;
    const u64 lo = (gva >> 12) % MIR_PAGES, hi = ((gva + len - 1) >> 12) % MIR_PAGES + 1;
    for (u64 w = lo / 64; w < (hi + 63) / 64; w++) {
        const u64 want = span_bits(w, lo, hi);
        if ((atomic_load_explicit(&l->bits[w], memory_order_relaxed) & want) != want)
            atomic_fetch_or_explicit(&l->bits[w], want, memory_order_relaxed);
        if ((atomic_load_explicit(&l->cur[w], memory_order_relaxed) & want) != want)
            atomic_fetch_or_explicit(&l->cur[w], want, memory_order_relaxed);
        if ((atomic_load_explicit(&l->span[w], memory_order_relaxed) & want) != want)
            atomic_fetch_or_explicit(&l->span[w], want, memory_order_relaxed);
    }
    if (!(gva >= l->run_gva && gva + len <= l->run_end)) {
        const u64 gbase = gva & ~(u64)(MIR_G - 1);
        u64 cbase = 0;
        if (!l->run_partial && gmmu_run(gbase, MIR_G, &cbase) == MIR_G && cbase + MIR_G <= AS_SIZE) {
            l->run_gva = gbase;
            l->run_end = gbase + MIR_G;
            l->run_delta = cbase - gbase;
        } else {
            l->run_partial = 1;
            const u64 gp = gva & ~4095ull;
            u64 cp = 0;
            const u64 r = gmmu_run(gp, gbase + MIR_G - gp, &cp);
            if (r && gp + r >= gva + len && cp + r <= AS_SIZE) {
                l->run_gva = gp;
                l->run_end = gp + r;
                l->run_delta = cp - gp;
            } else {
                l->run_gva = gva;
                l->run_end = gva + len;
                l->run_delta = cpu - gva;
            }
        }
    }
}
static int srv_cur_cpu(u64 gva, u64 len, u64 align, u32 gen, u32 epoch, u64* cpu, SrvLeaf** out_l) {
    if (!len || (gva & (align - 1)) || (gva >> 21) != ((gva + len - 1) >> 21)) return 0;
    SrvLeaf* const l = srv_leaf(gva, gen, 0);
    if (!l || !srv_cur_now_epoch(l, epoch) || gva < l->run_gva || gva + len > l->run_end) return 0;
    const u64 lo = (gva >> 12) & (MIR_PAGES - 1), hi = ((gva + len - 1) >> 12) & (MIR_PAGES - 1);
    const u64 w0 = lo >> 6, w1 = hi >> 6;
    if (w0 == w1) {
        const u64 n = hi - lo + 1;
        const u64 want = (n == 64 ? ~0ull : ((1ull << n) - 1)) << (lo & 63);
        if ((atomic_load_explicit(&l->cur[w0], memory_order_relaxed) & want) != want) return 0;
    } else {
        for (u64 w = w0; w <= w1; w++) {
            const u64 want = span_bits(w, lo, hi + 1);
            if ((atomic_load_explicit(&l->cur[w], memory_order_relaxed) & want) != want) return 0;
        }
    }
    *cpu = gva + l->run_delta;
    if (out_l) *out_l = l;
    return 1;
}
/* the bits of [gva, gva + len) in one leaf, of now: 1 where all its cur bits are set, 2 where all its span bits are,
   else 0 */
static int srv_cur(u64 gva, u64 len, u32 gen) {
    if (!len || (gva >> 21) != ((gva + len - 1) >> 21)) return 0;
    const SrvLeaf* l = srv_leaf(gva, gen, 0);
    if (!l || !srv_cur_now(l)) return 0;
    const u64 lo = (gva >> 12) & (MIR_PAGES - 1), hi = ((gva + len - 1) >> 12) & (MIR_PAGES - 1);
    const u64 w0 = lo >> 6, w1 = hi >> 6;
    if (w0 == w1) {
        const u64 n = hi - lo + 1;
        const u64 want = (n == 64 ? ~0ull : ((1ull << n) - 1)) << (lo & 63);
        if ((atomic_load_explicit(&l->cur[w0], memory_order_relaxed) & want) == want) return 1;
        return (atomic_load_explicit(&l->span[w0], memory_order_relaxed) & want) == want ? 2 : 0;
    }
    int cur = 1;
    for (u64 w = w0; w <= w1; w++) {
        const u64 want = span_bits(w, lo, hi + 1);
        if (cur && (atomic_load_explicit(&l->cur[w], memory_order_relaxed) & want) != want) cur = 0;
        if (!cur && (atomic_load_explicit(&l->span[w], memory_order_relaxed) & want) != want) return 0;
    }
    return cur ? 1 : 2;
}
/* ctx: NULL clears the bits and cur, non-NULL cur alone */
static void srv_clear_run(void* ctx, u64 gva, u64 n) {
    SrvLeaf* _Atomic* top = atomic_load_explicit(&g_srv, memory_order_acquire);
    for (u64 pg = gva >> 12, pe = (gva + n - 1) >> 12; pg <= pe && (pg << 12) >> 40 == 0;) {
        const u64 gend = (pg / MIR_PAGES + 1) * MIR_PAGES;
        SrvLeaf* l = atomic_load_explicit(&top[pg / MIR_PAGES], memory_order_acquire);
        if (!l) {
            pg = gend;
            continue;
        }
        const u64 lo = pg % MIR_PAGES, hi = (pe < gend ? pe + 1 : gend) - pg / MIR_PAGES * MIR_PAGES;
        for (u64 w = lo / 64; w < (hi + 63) / 64; w++) {
            const u64 want = span_bits(w, lo, hi);
            if (!ctx && atomic_load_explicit(&l->bits[w], memory_order_relaxed) & want)
                atomic_fetch_and_explicit(&l->bits[w], ~want, memory_order_relaxed);
            if (!ctx && atomic_load_explicit(&l->span[w], memory_order_relaxed) & want)
                atomic_fetch_and_explicit(&l->span[w], ~want, memory_order_relaxed);
            if (atomic_load_explicit(&l->cur[w], memory_order_relaxed) & want) {
                atomic_fetch_and_explicit(&l->cur[w], ~want, memory_order_relaxed);
                atomic_fetch_add_explicit(&g_srv_cur_clears, 1, memory_order_release);
            }
        }
        pg = gend;
    }
}
/* guest pages [cpu, cpu + n) no longer servable, at every GPU address that maps them (any thread) */
static void srv_clear(u64 cpu, u64 n) {
    if (!n || !atomic_load_explicit(&g_srv, memory_order_acquire)) return;
    gmmu_aliases(cpu & ~4095ull, ((cpu + n + 4095) & ~4095ull) - (cpu & ~4095ull), srv_clear_run, NULL);
}
/* the same for the cur bits alone: the pages stay servable, but not with no ask until their words are in the mirror */
static void srv_clear_cur(u64 cpu, u64 n) {
    static int cur_only = 1;
    if (!n || !atomic_load_explicit(&g_srv, memory_order_acquire)) return;
    gmmu_aliases(cpu & ~4095ull, ((cpu + n + 4095) & ~4095ull) - (cpu & ~4095ull), srv_clear_run, &cur_only);
}
void vk_mirror_srv_inline(u64 cpu) { srv_clear_cur(cpu & ~4095ull, 4096); }
void vk_mirror_srv_new(void) { atomic_fetch_add_explicit(&g_srv_reset, 1, memory_order_relaxed); }
void vk_mirror_srv_clear(u64 cpu, u64 n) { srv_clear(cpu, n); }
/* the pages bits of word w of granule g, the same */
static void srv_clear_bits(u64 g, u64 w, u64 bits) {
    const u64 base = g * MIR_G + w * 64 * 4096;
    while (bits) {
        const u32 k = snx_ctz64(bits);
        u32 e = k;
        while (e < 64 && (bits >> e & 1)) e++;
        srv_clear(base + (u64)k * 4096, (u64)(e - k) * 4096);
        bits &= e == 64 ? 0 : ~0ull << e;
    }
}

/* pending_pages.c's watch: guest pages first to last gained or lost a result in g_pend_blk (vk_lock and pend_lock
   held). Their pages in the leaves made so far are pending until a sync finds no result over them. A page with no
   leaf yet gets its bits at the sync that first copies it, as its reads are fresh until then */
static void sync_pend_watch(u64 first, u64 last) {
    /* the inline constant buffer writes kept (cbver.c) are no GPU result of the mirror's: their words go into the
       mirror by their own copy, and vk_mirror_read asks whether it is recorded (vk_cbv_mirror_ready) */
    if (pend_watch_table() == vk_cbv_pend_table()) return;
    SyncG* _Atomic* leaf = atomic_load_explicit(&g_sync_pub, memory_order_acquire);
    const u64 end = g_mir.granules * MIR_PAGES;
    if (!leaf || first >= end) return;
    if (last >= end) last = end - 1;
    for (u64 g = first / MIR_PAGES; g <= last / MIR_PAGES; g++) {
        SyncG* s = atomic_load_explicit(&leaf[g], memory_order_acquire);
        if (!s) continue;
        const u64 base = g * MIR_PAGES, lo = first > base ? first - base : 0;
        const u64 hi = last - base >= MIR_PAGES ? MIR_PAGES : last - base + 1;
        for (u64 w = lo / 64; w < (hi + 63) / 64; w++)
            atomic_fetch_or_explicit(&s->pend[w], span_bits(w, lo, hi), memory_order_relaxed);
        srv_clear((base + lo) << 12, (hi - lo) << 12);
        sync_touch(g); /* the sync sets its pend bits anew from the results left */
    }
}
static int sync_on(void) {
    if (g_sync.on >= 0) return g_sync.on;
    g_sync.on = 0;
    if (!vk_mirror_on()) return 0;
    const char* why = !g_vk.has_copy_indirect ? "no VK_KHR_copy_memory_indirect" : NULL;
    if (why) {
        LOG("vulkan: the GPU mirror sync is off (%s)\n", why);
        return 0;
    }
    g_sync.leaf = calloc(g_mir.granules, sizeof *g_sync.leaf);
    g_sync_touch_tops = (u32)((g_mir.granules + 4095) / 4096);
    g_sync_touch = calloc((size_t)g_sync_touch_tops * 64, sizeof *g_sync_touch);
    g_sync_touch_top = calloc(g_sync_touch_tops, sizeof *g_sync_touch_top);
    if (!g_sync.leaf || !g_sync_touch || !g_sync_touch_top) fatal("Out of memory for the GPU mirror's sync table");
    g_vk_mir_addr = g_sync.mirror_addr = vk_buffer_address(g_mir.buf);
    if (g_settings.draw_state_check) {
        const VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                       .size = sizeof(SyncCounts),
                                       .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                       .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
        const DevMemWant want = {.at = DM_CACHED, .mapped = 1, .own = 1};
        DevMemInfo info;
        if (!VK_OK(vk_buffer_create(&bi, &want, &g_sync.cbuf, &g_sync.cmem, &info)) || !info.ptr)
            fatal("vulkan: no host memory for the GPU mirror's check");
        memset(info.ptr, 0, sizeof(SyncCounts));
        vk_devmem_flush(g_sync.cmem, 0, VK_WHOLE_SIZE);
        g_sync.counts = info.ptr;
        g_sync.counts_addr = vk_buffer_address(g_sync.cbuf);
        pipe_init(&g_sync.pipe, mirror_check_spv, mirror_check_spv_size, 0, sizeof(SyncCheckParams), "check");
    }
    LOG("vulkan: the GPU mirror sync: the pages the draws read are kept in the mirror, copied on the GPU at each "
        "submit%s\n",
        g_settings.draw_state_check ? ", the bindings it serves compared with their lookups (draw_state_check=1)"
                                    : ", and the draws bind it where it serves them");
    g_vk_mir_sync_on = g_sync.on = 1;
    atomic_store_explicit(&g_sync_pub, g_sync.leaf, memory_order_release);
    /* the runtime's writes: through uma.c's watch where guest memory has its page model, which calls this one */
    if (!vk_uma()) gpu_set_write_watch(vk_mirror_runtime_wrote);
    pend_set_any_watch(sync_pend_watch);
    return 1;
}
int vk_mirror_sync_on(void) { return sync_on(); }
static SyncG* sync_leaf(u64 g) {
    SyncG* s = atomic_load_explicit(&g_sync.leaf[g], memory_order_relaxed);
    if (!s) {
        s = calloc(1, sizeof *s);
        if (!s) fatal("Out of memory for the GPU mirror's sync table");
        atomic_store_explicit(&g_sync.leaf[g], s, memory_order_release);
    }
    if (!s->listed) {
        if (g_sync.nlist == g_sync.caplist) {
            u32 cap = g_sync.caplist ? g_sync.caplist * 2 : 256;
            u64* grown = realloc(g_sync.list, (size_t)cap * sizeof *grown);
            if (!grown) fatal("Out of memory for the GPU mirror's sync table");
            g_sync.list = grown;
            g_sync.caplist = cap;
        }
        g_sync.list[g_sync.nlist++] = g;
        s->listed = 1;
        s->clock = vk_ww_now(); /* before any byte of its pages is copied */
    }
    return s;
}
/* granule g goes (gran_release): its pages are held no more, so a granule bound there again copies them anew. It
   stays listed until the next sync */
static void sync_granule_gone(u64 g) {
    SyncG* s = g_sync.leaf ? atomic_load_explicit(&g_sync.leaf[g], memory_order_relaxed) : NULL;
    if (!s) return;
    atomic_fetch_add_explicit(&g_sync_events, 1, memory_order_release);
    atomic_fetch_add_explicit(&g_srv_events, 1, memory_order_release);
    srv_clear(g * MIR_G, MIR_G);
    for (u32 w = 0; w < MIR_PAGES / 64; w++) {
        atomic_store_explicit(&s->held[w], 0, memory_order_relaxed);
        atomic_store_explicit(&s->dirty[w], 0, memory_order_relaxed);
        atomic_store_explicit(&s->ldirty[w], 0, memory_order_relaxed);
        s->cpuw[w] = 0;
        atomic_store_explicit(&s->pend[w], 0, memory_order_relaxed);
        atomic_store_explicit(&s->bound[w], 0, memory_order_relaxed);
        atomic_store_explicit(&s->other[w], 0, memory_order_relaxed);
        s->twin[w] = s->taint[w] = 0;
        s->synced[w] = 0;
    }
}
/* guest pages [cpu, cpu + n) copied at the next sync */
static void sync_copy(u64 cpu, u64 n) {
    if (g_sync.nrun && g_sync.run[g_sync.nrun - 1][0] + g_sync.run[g_sync.nrun - 1][1] == cpu) {
        g_sync.run[g_sync.nrun - 1][1] += n;
    } else {
        if (g_sync.nrun == g_sync.caprun) {
            u32 cap = g_sync.caprun ? g_sync.caprun * 2 : 1024;
            u64(*grown)[2] = realloc(g_sync.run, (size_t)cap * sizeof *grown);
            if (!grown) fatal("Out of memory for the GPU mirror's sync");
            g_sync.run = grown;
            g_sync.caprun = cap;
        }
        g_sync.run[g_sync.nrun][0] = cpu;
        g_sync.run[g_sync.nrun++][1] = n;
    }
    g_sync.run_bytes += n;
}
/* pages bits of word w of granule g copied at the next sync, a run at a time */
static void sync_bits(u64 g, SyncG* s, u32 w, u64 bits) {
    const u64 base = g * MIR_G + (u64)w * 64 * 4096;
    s->synced[w] |= bits;
    while (bits) {
        const u32 k = snx_ctz64(bits);
        u32 e = k;
        while (e < 64 && (bits >> e & 1)) e++;
        sync_copy(base + (u64)k * 4096, (u64)(e - k) * 4096);
        bits &= e == 64 ? 0 : ~0ull << e;
    }
}
/* pages of [cpu, cpu + n) that the sync left out: not copied, so the check leaves them, and held no more where they
   are not mapped */
static void sync_drop(u64 cpu, u64 n, int unmapped) {
    atomic_fetch_add_explicit(&g_sync_events, 1, memory_order_release);
    atomic_fetch_add_explicit(&g_srv_events, 1, memory_order_release);
    srv_clear(cpu, n);
    for (u64 pg = cpu >> 12; pg < (cpu + n) >> 12; pg++) {
        SyncG* s = atomic_load_explicit(&g_sync.leaf[pg / MIR_PAGES], memory_order_relaxed);
        const u64 p = pg % MIR_PAGES, bit = 1ull << (p % 64);
        if (!s) continue;
        s->synced[p / 64] &= ~bit;
        if (unmapped) atomic_fetch_and_explicit(&s->held[p / 64], ~bit, memory_order_relaxed);
    }
    if (unmapped)
        g_sync.st.unmapped += n >> 12;
    else
        g_sync.st.owned += n >> 12;
}
/* a copy of staging at src into the mirror at cpu, bytes long, into the list *l of *n (*cap made), joined to the
   last where they meet */
static void copy_add(VkCopyMemoryIndirectCommandKHR** l, u32* n, u32* cap, u64 src, u64 cpu, u64 bytes) {
    const u64 dst = g_sync.mirror_addr + cpu;
    VkCopyMemoryIndirectCommandKHR* last = *n ? &(*l)[*n - 1] : NULL;
    if (last && last->srcAddress + last->size == src && last->dstAddress + last->size == dst) {
        last->size += bytes;
        return;
    }
    if (*n == *cap) {
        u32 c = *cap ? *cap * 2 : 1024;
        VkCopyMemoryIndirectCommandKHR* grown = realloc(*l, (size_t)c * sizeof *grown);
        if (!grown) fatal("Out of memory for the GPU mirror's sync");
        *l = grown;
        *cap = c;
    }
    (*l)[(*n)++] = (VkCopyMemoryIndirectCommandKHR){src, dst, bytes};
}
static void sync_cmd(u64 src, u64 cpu, u64 n) { copy_add(&g_sync.cmd, &g_sync.ncmd, &g_sync.capcmd, src, cpu, n); }
/* docs/dev/gpu-draw-path.md step 7a: the pages bits of word w of granule g that the mirror has no copy of, copied
   into staging now and into the mirror before the draws of this submission (vk_mirror_submit_sync), not at the next
   sync: the bits of those that went, which the mirror serves from now on. They are the pages a binding holds for the
   first time, and the pages a sync left out as the GPU owned bytes of them (sync_drop), whose result has landed
   since. In one game's world a result over about 10 pages landed between each two syncs, and each sync found the
   next one there: the mirror refused about 940 bindings a present over those pages, each then a lookup and a copy.
   The bytes are those of this binding's setup, as a lookup's copy has them. A write of the runtime after it, and the
   landing of an owner's bytes, mark the page dirty, which the mirror refuses until the next sync, as before. A page
   not mapped does not go: the sync copies it */
static u64 sync_first(u64 g, SyncG* s, u32 w, u64 bits) {
    if (g_settings.draw_state_check) return 0;
    const u64 base = g * MIR_G + (u64)w * 64 * 4096;
    /* the pages under a GPU result that has not landed do not go: the guest bytes there are not the result's. A new
       leaf, or a granule bound again, has no pend bits yet (sync_pend_watch marks only the leaves that exist), so
       they are set here, and the mirror refuses those pages until a sync finds no result over them */
    const u64 pend = pend_guest_group_beyond(&g_pend_blk, vk_cbv_pend_table(), g * (MIR_PAGES / 64) + w) & bits;
    if (pend) {
        atomic_fetch_or_explicit(&s->pend[w], pend, memory_order_relaxed);
        srv_clear_bits(g, w, pend);
    }
    bits &= ~pend;
    u64 went = 0;
    while (bits) {
        const u32 k = snx_ctz64(bits);
        u32 e = k;
        while (e < 64 && (bits >> e & 1)) e++;
        bits &= e == 64 ? 0 : ~0ull << e;
        const u64 cpu = base + (u64)k * 4096, n = (u64)(e - k) * 4096;
        VkBuffer sb;
        u64 so;
        OwnRange o[16];
        u8* sp = mem_mapped_run(cpu, n) == n ? vk_stage(n, 16, &sb, &so) : NULL;
        /* a run with bytes the GPU owns does not go: own_stage leaves those bytes in staging as they were, and the
           bits that went are synced, so the mirror served the old staging bytes until the owner landed (one game's
           vertices went wild, then the device was lost). The regular sync copies the run once the owner lands */
        if (!sp || own_stage(cpu, n, sp, o, 16)) continue;
        copy_add(&g_sync.first, &g_sync.nfirst, &g_sync.capfirst, vk_buffer_address(sb) + so, cpu, n);
        went |= (e == 64 ? ~0ull : (1ull << e) - 1) & ~((1ull << k) - 1);
    }
    s->synced[w] |= went;
    g_sync.st.held_first += snx_popcount64(went);
    return went;
}
/* S1a of the G2 design: the pages [lo, hi) of granule g, which the game's CPU wrote since the last sync, copied into
   staging now and into the mirror before this submission's draws (sync_first's list), once an epoch. The draws of the
   submission that were set up before read the bytes of the submit, newer than those of their setup: the rule of the
   reads in place on a shared-memory GPU, which the check counts apart ("newer than their epoch"). A page with another
   writer since the sync (the runtime's, an owner's landing, landed inline words: dirty or other) does not go, nor one
   under a GPU result (sync_first). 1 when every page of the range is in the mirror for the draws */
static int sync_early(u64 g, SyncG* s, u64 lo, u64 hi, u32 epoch) {
    if (g_settings.draw_state_check) return 0;
    if (s->early_epoch != epoch || s->early_clock != s->clock) {
        memset(s->early, 0, sizeof s->early);
        s->early_epoch = epoch;
        s->early_clock = s->clock;
    }
    for (u64 w = lo / 64; w < (hi + 63) / 64; w++) {
        const u64 want = span_bits(w, lo, hi);
        if ((atomic_load_explicit(&s->dirty[w], memory_order_relaxed) |
             atomic_load_explicit(&s->other[w], memory_order_relaxed)) & want)
            return 0;
        const u64 rest = want & ~s->early[w];
        if (!rest) continue;
        const u64 went = sync_first(g, s, w, rest);
        s->early[w] |= went;
        if (went != rest) return 0;
    }
    return 1;
}
/* page a into staging at p (src on the GPU), unless the GPU owns bytes of it: 1 when it went */
static int sync_page(u64 a, u8* p, u64 src) {
    OwnRange o[16];
    if (own_stage(a, 4096, p, o, 16)) {
        sync_drop(a, 4096, 0);
        return 0;
    }
    sync_cmd(src, a, 4096);
    return 1;
}
/* the runs of the sync into staging, whole, and their copies listed: a run with a page the GPU owns, or one not
   mapped, goes a page at a time, and such a page is left out */
static void sync_stage(void) {
    if (!g_sync.nrun) return;
    VkBuffer sb;
    u64 so;
    u8* sp = vk_stage(g_sync.run_bytes, 16, &sb, &so);
    if (!sp) fatal("vulkan: no staging for the GPU mirror's sync (%llu bytes)", (unsigned long long)g_sync.run_bytes);
    const u64 sa = vk_buffer_address(sb) + so;
    u64 at = 0;
    for (u32 i = 0; i < g_sync.nrun; i++) {
        const u64 cpu = g_sync.run[i][0], n = g_sync.run[i][1];
        OwnRange o[16];
        if (mem_mapped_run(cpu, n) == n && !own_stage(cpu, n, sp + at, o, 16)) {
            sync_cmd(sa + at, cpu, n);
            at += n;
            continue;
        }
        for (u64 a = cpu; a < cpu + n; a += 4096)
            if (mem_mapped_run(a, 4096) != 4096)
                sync_drop(a, 4096, 1);
            else if (sync_page(a, sp + at, sa + at))
                at += 4096;
    }
    g_sync.st.bytes += at;
    g_sync.nrun = 0;
    g_sync.run_bytes = 0;
}
/* this thread's writes that vk_mirror_runtime_wrote sees are cbver.c's landings of inline words (vk_mirror_cbv_landing) */
static _Thread_local int t_cbv_landing;
void vk_mirror_cbv_landing(int on) { t_cbv_landing = on; }
/* page bit of word w dirty from another write than a landing of inline words: no longer one that the ring takes */
static void ldirty_drop(SyncG* s, u64 w, u64 bits) {
    if (atomic_load_explicit(&s->ldirty[w], memory_order_relaxed) & bits)
        atomic_fetch_and_explicit(&s->ldirty[w], ~bits, memory_order_relaxed);
}
void vk_mirror_runtime_wrote(u64 cpu, u64 n) {
    SyncG* _Atomic* leaf = atomic_load_explicit(&g_sync_pub, memory_order_acquire);
    if (!leaf || !n || cpu + n > AS_SIZE) return;
    if (g_settings.draw_state_check) vk_gmmu_log_write(cpu, n);
    for (u64 pg = cpu >> 12, pe = (cpu + n - 1) >> 12; pg <= pe;) {
        const u64 g = pg / MIR_PAGES, gend = (g + 1) * MIR_PAGES;
        SyncG* s = atomic_load_explicit(&leaf[g], memory_order_acquire);
        if (!s) {
            pg = gend;
            continue;
        }
        int hit = 0;
        const u64 from = pg;
        for (; pg <= pe && pg < gend; pg++) {
            const u64 p = pg % MIR_PAGES, bit = 1ull << (p % 64);
            if (atomic_load_explicit(&s->held[p / 64], memory_order_relaxed) & bit) {
                /* a landing's page is ldirty only where no other write made it dirty first: the bit goes before the
                   dirty bit, and comes off where that was set already by another write (dirty and not ldirty: an
                   earlier landing's page stays ldirty). Another write takes it off after its own */
                if (t_cbv_landing) {
                    const u64 ld0 = atomic_fetch_or_explicit(&s->ldirty[p / 64], bit, memory_order_relaxed);
                    if (atomic_fetch_or_explicit(&s->dirty[p / 64], bit, memory_order_relaxed) & bit & ~ld0)
                        ldirty_drop(s, p / 64, bit);
                } else {
                    atomic_fetch_or_explicit(&s->dirty[p / 64], bit, memory_order_relaxed);
                    ldirty_drop(s, p / 64, bit);
                }
                /* the twin's own stamp aside: its window's bytes are checked whole (vk_mirror_twin_end) */
                if (!vk_cbv_twin()) atomic_fetch_or_explicit(&s->other[p / 64], bit, memory_order_relaxed);
                atomic_fetch_add_explicit(&g_sync_wrote, 1, memory_order_relaxed);
                hit = 1;
            }
        }
        if (hit) {
            if (!t_cbv_landing)
                srv_clear(from << 12, (pg - from) << 12);
            else
                srv_clear_cur(from << 12, (pg - from) << 12);
            sync_touch(g);
        }
    }
}
/* the held pages of a written run of a span, to the scan's fn */
typedef struct {
    SyncG* s;
    u64 base; /* the span's guest address */
    u64 first; /* its first page in the granule */
    void (*fn)(u64 cpu, u64 n);
} SyncScan;
static void scan_run(void* user, u64 at, u64 n) {
    SyncScan* r = user;
    for (u64 p = r->first + (at >> 12), e = r->first + ((at + n + 4095) >> 12); p < e && p < MIR_PAGES;) {
        if (!(atomic_load_explicit(&r->s->held[p / 64], memory_order_relaxed) >> (p % 64) & 1)) {
            p++;
            continue;
        }
        u64 q = p;
        while (q < e && q < MIR_PAGES && atomic_load_explicit(&r->s->held[q / 64], memory_order_relaxed) >> (q % 64) & 1)
            q++;
        r->fn(r->base + (p - r->first) * 4096, (q - p) * 4096);
        p = q;
    }
}
void vk_mirror_scan_range(u64 cpu, u64 len, void (*fn)(u64 cpu, u64 n)) {
    if (g_sync.on <= 0 || !len || cpu + len > AS_SIZE) return;
    const u64 sub = vk_submit_number();
    for (u64 a = cpu & ~4095ull, end = (cpu + len + 4095) & ~4095ull; a < end;) {
        const u64 g = a / MIR_G, gend = (g + 1) * MIR_G, n = (end < gend ? end : gend) - a;
        SyncG* s = atomic_load_explicit(&g_sync.leaf[g], memory_order_relaxed);
        if (s && atomic_load_explicit(&g_mir.gran[g], memory_order_relaxed)) {
            const u32 since = s->scan_sub == sub ? s->scan_clock : s->clock;
            SyncScan r = {s, a, (a - g * MIR_G) >> 12, fn};
            const int written = vk_written_since(GP(a), n, since);
            if (written > 0)
                vk_written_runs(GP(a), n, since, scan_run, &r);
            else if (written < 0)
                scan_run(&r, 0, n);
        }
        a += n;
    }
}
int vk_mirror_synced(u64 cpu, u64 len) {
    if (g_sync.on <= 0 || !len || cpu + len > AS_SIZE) return 0;
    for (u64 pg = cpu >> 12, pe = (cpu + len - 1) >> 12; pg <= pe; pg++) {
        const u64 p = pg % MIR_PAGES;
        const SyncG* s = atomic_load_explicit(&g_sync.leaf[pg / MIR_PAGES], memory_order_relaxed);
        if (!s || !(s->synced[p / 64] >> (p % 64) & 1)) return 0;
    }
    return 1;
}
void vk_mirror_scan_written(void (*fn)(u64 cpu, u64 n)) {
    if (g_sync.on <= 0) return;
    const u64 sub = vk_submit_number();
    const u32 now = vk_ww_now();
    for (u32 i = 0; i < g_sync.nlist; i++) {
        const u64 g = g_sync.list[i];
        SyncG* s = atomic_load_explicit(&g_sync.leaf[g], memory_order_relaxed);
        if (!s || !atomic_load_explicit(&g_mir.gran[g], memory_order_relaxed)) continue;
        const u32 since = s->scan_sub == sub ? s->scan_clock : s->clock;
        for (u32 w = 0; w < MIR_PAGES / 64;) {
            if (!atomic_load_explicit(&s->held[w], memory_order_relaxed)) {
                w++;
                continue;
            }
            u32 we = w;
            while (we < MIR_PAGES / 64 && atomic_load_explicit(&s->held[we], memory_order_relaxed)) we++;
            const u64 a = g * MIR_G + (u64)w * 64 * 4096, n = (u64)(we - w) * 64 * 4096;
            SyncScan r = {s, a, (u64)w * 64, fn};
            const int written = vk_written_since(GP(a), n, since);
            if (written > 0)
                vk_written_runs(GP(a), n, since, scan_run, &r);
            else if (written < 0)
                scan_run(&r, 0, n);
            w = we;
        }
        s->scan_clock = now;
        s->scan_sub = sub;
    }
}
/* the write tracking's runs of a span of held words: their held pages dirty */
typedef struct {
    SyncG* s;
    u64 first; /* the span's first page in its granule */
    u64 pages;
} SyncRuns;
static void sync_run(void* user, u64 at, u64 n) {
    SyncRuns* r = user;
    for (u64 p = r->first + (at >> 12), e = r->first + ((at + n + 4095) >> 12); p < e && p < MIR_PAGES; p++) {
        const u64 bit = 1ull << (p % 64);
        if (atomic_load_explicit(&r->s->held[p / 64], memory_order_relaxed) & bit &&
            !(atomic_fetch_or_explicit(&r->s->dirty[p / 64], bit, memory_order_relaxed) & bit))
            r->pages++;
        if (atomic_load_explicit(&r->s->held[p / 64], memory_order_relaxed) & bit) {
            ldirty_drop(r->s, p / 64, bit);
            r->s->cpuw[p / 64] |= bit;
        }
    }
}
/* the pages [lo, hi) of granule g at cpu..: held from now on, and whether the mirror holds them as the guest bytes of
   the last sync with no write since known (serve). Such a page was copied by the sync of an earlier submission (its
   copies come before this submission's work), not written by the runtime since (dirty), nor by the CPU since the
   sync's clock as the tracking tells. A CPU write that the tracking takes in only at a later epoch is not known here,
   as it is not to the lookups' caches. 0 when serve and the mirror can't, with the reason counted. Serve 2 is the ring's
   question (vk_mirror_ring_source): a page dirty only from landed inline words is no reason, as the word log has them */
static int sync_gran(u64 g, u64 lo, u64 hi, u64 cpu, u64 len, int serve, SyncServe* sv, u32 epoch) {
    Gran* r = atomic_load_explicit(&g_mir.gran[g], memory_order_relaxed);
    if (!r) {
        r = gran_bind(g);
        if (!r) return 0;
        atomic_store_explicit(&g_mir.gran[g], r, memory_order_relaxed);
    }
    r->used = g_vk_present;
    SyncG* s = sync_leaf(g);
    sync_touch(g); /* its bound bits, which the sync clears */
    int fresh = 0, pend = 0, dirty = 0, unclean = 0, ldirty = 1;
    for (u64 w = lo / 64; w < (hi + 63) / 64; w++) {
        const u64 want = span_bits(w, lo, hi);
        if ((atomic_load_explicit(&s->bound[w], memory_order_relaxed) & want) != want)
            atomic_fetch_or_explicit(&s->bound[w], want, memory_order_relaxed);
        const u64 held = atomic_load_explicit(&s->held[w], memory_order_relaxed), new_ = want & ~held;
        if (new_) {
            /* held, then those copied now (sync_first), then dirty for the rest: the watch marks only held pages, so a
               write after the copy marks its page dirty, and a held page whose copy did not go waits for the sync */
            atomic_fetch_or_explicit(&s->held[w], new_, memory_order_relaxed);
            s->rescan = 1;
            const u64 rest = new_ & ~(serve ? sync_first(g, s, w, new_) : 0);
            if (rest) {
                atomic_fetch_or_explicit(&s->dirty[w], rest, memory_order_relaxed);
                ldirty_drop(s, w, rest);
                atomic_fetch_or_explicit(&s->other[w], rest, memory_order_relaxed);
            }
            g_sync.st.held_new += snx_popcount64(new_);
        }
        if (!serve) continue;
        fresh |= (want & ~s->synced[w]) != 0;
        pend |= (want & atomic_load_explicit(&s->pend[w], memory_order_relaxed)) != 0;
        const u64 d = want & atomic_load_explicit(&s->dirty[w], memory_order_relaxed);
        dirty |= d != 0;
        if (d && d & ~atomic_load_explicit(&s->ldirty[w], memory_order_relaxed)) ldirty = 0;
        unclean |= (want & ~s->clean[w]) != 0;
    }
    if (!serve) return 1;
    if (fresh && !pend && !dirty) { /* the pages with no copy, copied now where they can be (sync_first) */
        fresh = 0;
        for (u64 w = lo / 64; w < (hi + 63) / 64; w++) {
            const u64 none = span_bits(w, lo, hi) & ~s->synced[w];
            if (none && sync_first(g, s, w, none) != none) fresh = 1;
        }
    }
    if (fresh) {
        sv->fresh++; /* its first copy is at this submission's end */
        return 0;
    }
    if (pend) {
        sv->pending++; /* under a GPU result, or one that landed since the sync */
        return 0;
    }
    if (dirty && serve == 2 && ldirty)
        sv->landed++;
    else if (dirty) {
        sv->dirty++;
        return 0;
    }
    if (s->clean_epoch != epoch || s->clean_clock != s->clock) {
        memset(s->clean, 0, sizeof s->clean);
        s->clean_epoch = epoch;
        s->clean_clock = s->clock;
        unclean = 1;
    }
    if (unclean) {
        const u64 base = g * MIR_G, a = base + lo * 4096 > cpu ? base + lo * 4096 : cpu;
        const u64 e = base + hi * 4096 < cpu + len ? base + hi * 4096 : cpu + len;
        if (vk_written_since(GP(a), e - a, s->clock) != 0) {
            if (sync_early(g, s, lo, hi, epoch)) {
                sv->early++;
                return 1; /* the clean bits stay: the pages are written since clock */
            }
            sv->written++;
            return 0;
        }
        for (u64 w = lo / 64; w < (hi + 63) / 64; w++) s->clean[w] |= span_bits(w, lo, hi);
    }
    return 1;
}
/* The memo of served constant banks and vertex streams. About 79% of the banks that a present's draws
   read are banks that an earlier draw of the same present read. A draw's vertex streams asked the check for each of
   their two or three ranges, about 180 ns a draw on the race. A bank that the check served keeps its answer while nothing it read
   changed: the GPU MMU table (gmmu_changes), the owners (own_adds), the writes in place (vk_uma_writes), the write
   tracking's epoch, and its granule's sync clock and its pages' synced, dirty and pending bits. Only a bank in one word
   of one granule's bits is kept. The renderer thread alone asks */
#define MEMO_BITS 14
typedef struct {
    u64 gva, cpu, mask, uma;
    u32 len, gen, epoch, clock;
    u32 g, w;
} BankMemo;
static struct {
    BankMemo e[1u << MEMO_BITS];
    u64 gmmu, own;
    u32 gen;
    u64 hits, misses, stale, wrong, kept, wide;
} g_memo;
static u32 memo_gen_at(u64 a) {
    const u64 b = own_adds();
    if (a != g_memo.gmmu || b != g_memo.own || !g_memo.gen) {
        g_vk_mir_memo_gmmu = g_memo.gmmu = a;
        g_vk_mir_memo_own = g_memo.own = b;
        if (!++g_memo.gen) g_memo.gen = 1; /* 0 is an empty entry's */
        g_vk_mir_memo_gen = g_memo.gen;
    }
    return g_memo.gen;
}
static u32 memo_gen(void) { return memo_gen_at(gmmu_changes()); }
static int memo_valid(const BankMemo* m, u32 epoch) {
    const SyncG* s = atomic_load_explicit(&g_sync.leaf[m->g], memory_order_relaxed);
    return s && m->epoch == epoch && s->clock == m->clock && (s->synced[m->w] & m->mask) == m->mask &&
           !((atomic_load_explicit(&s->dirty[m->w], memory_order_relaxed) |
              atomic_load_explicit(&s->pend[m->w], memory_order_relaxed)) &
             m->mask);
}
int vk_mirror_read(u64 gva, u64 len, u64 align, int kind, int ask, u64* cpu);
static int served_ask(u64 gva, u64 len, u64 align, int kind, u64* cpu);
/* the dirty pages of the guest runs under [gva, gva + len) are all ldirty: dirty from landed inline words alone, which
   the word log holds, so D2 may bind the bank there */
static int srv_ldirty_only(u64 gva, u64 len) {
    for (u64 at = 0; at < len;) {
        u64 c = 0;
        const u64 n = gmmu_run(gva + at, len - at, &c);
        if (!n) return 0;
        for (u64 pg = c >> 12, pe = (c + n - 1) >> 12; pg <= pe; pg++) {
            const SyncG* s = atomic_load_explicit(&g_sync.leaf[pg / MIR_PAGES], memory_order_relaxed);
            if (!s) return 0;
            const u64 p = pg % MIR_PAGES, bit = 1ull << (p % 64);
            if (atomic_load_explicit(&s->dirty[p / 64], memory_order_relaxed) & bit &&
                !(atomic_load_explicit(&s->ldirty[p / 64], memory_order_relaxed) & bit))
                return 0;
        }
        at += n;
    }
    return 1;
}
int vk_mirror_served(u64 gva, u64 len, int kind, u64* cpu) {
    if (kind || !sync_on()) return served_ask(gva, len, 4, kind, cpu);
    const u32 gen = memo_gen();
    const int bit = srv_test(gva, len, gen);
    const int st = g_settings.draw_state_check ? srv_cur(gva, len, gen) : 0, cur = st == 1;
    const SyncServe was = g_sync.st.serve[0];
    const int r = served_ask(gva, len, 4, kind, cpu);
    const SyncServe* v = &g_sync.st.serve[0];
    if (cur) { /* draw_state_check: D2 would have bound it with no ask */
        if (r)
            g_srv_st.cur_ok++;
        else {
            const u64 d[7] = {v->pending - was.pending, v->align - was.align,     v->fresh - was.fresh,
                              v->dirty - was.dirty,     v->written - was.written, v->owned - was.owned,
                              v->entries - was.entries};
            int any = 0;
            for (int i = 0; i < 7; i++)
                if (d[i]) g_srv_st.cur_bad[i]++, any = 1;
            if (!any) g_srv_st.cur_bad[7]++;
        }
    }
    if (!r) { /* D2b: a refusal for inline words alone sets the span bits */
        int other = 0, words = v->entries != was.entries;
        if (v->pending != was.pending || v->align != was.align || v->fresh != was.fresh ||
            v->written != was.written || v->owned != was.owned)
            other = 1;
        else if (v->dirty != was.dirty) {
            if (srv_ldirty_only(gva, len))
                words = 1;
            else
                other = 1;
        }
        if (!other && words) srv_set_span(gva, len, gen);
        if (st == 2 && (other || !words)) g_srv_st.span_bad++;
    }
    if (r) {
        g_srv_st.same += bit;
        g_srv_st.miss += !bit;
        srv_set_run(gva, len, *cpu, gen);
    } else if (bit) {
        /* the causes D2 takes on the GPU (inline writes, landed words: the word log) aside */
        const u64 d[8] = {v->pending - was.pending, v->align - was.align,     v->fresh - was.fresh,
                          v->dirty - was.dirty,     v->written - was.written, v->owned - was.owned,
                          v->entries - was.entries, 0};
        int any = 0, landed = 0;
        for (int i = 0; i < 6; i++)
            if (d[i]) {
                if (i == 3 && srv_ldirty_only(gva, len)) {
                    landed = 1;
                    continue;
                }
                g_srv_st.unsafe[i]++;
                any = 1;
            }
        g_srv_st.landed += landed && !any;
        if (!any && !landed && !d[6]) g_srv_st.unsafe[7]++; /* refused with no cause counted */
        g_srv_st.same += !any && d[6];
    }
    return r;
}
static int served_ask(u64 gva, u64 len, u64 align, int kind, u64* cpu) {
    const int memo = g_settings.draw_state_check ? 2 : 1; /* 2: the memo's answer checked against the full one */
    if (!sync_on() || !len || len > (64u << 20)) return 0;
    const u32 gen = memo_gen(), epoch = vk_ww_epoch();
    SrvLeaf* srv_l = NULL;
    if (memo == 1 && srv_cur_cpu(gva, len, align, gen, epoch, cpu, &srv_l)) {
        const u64 g0 = *cpu / MIR_G, g1 = (*cpu + len - 1) / MIR_G;
        for (u64 g = g0; g <= g1; g++) {
            Gran* r = atomic_load_explicit(&g_mir.gran[g], memory_order_relaxed);
            if (r && r->used != g_vk_present) r->used = g_vk_present;
        }
        if (srv_l && srv_l->used_present != g_vk_present) srv_l->used_present = g_vk_present;
        g_memo.hits++;
        g_sync.st.tracks++;
        g_sync.st.serve[kind].asked++;
        g_sync.st.serve[kind].served++;
        g_sync.banks += !kind;
        return 1;
    }
    BankMemo* m = &g_memo.e[(u32)(((gva ^ (u64)len << 44) * 0x9E3779B97F4A7C15ull) >> (64 - MEMO_BITS))];
    int hit = 0;
    int ent = 1; /* vk_cbv_mirror_ready's answer for the memo's range */
    if (m->gva == gva && m->len == len && m->gen == gen) {
        hit = memo_valid(m, epoch);
        if (hit) {
            const u64 uma_w = vk_uma_writes();
            if (m->uma != uma_w) {
                if (vk_uma_pending_cpu(m->cpu, len))
                    hit = 0;
                else
                    m->uma = uma_w;
            }
        }
        if (hit && atomic_load_explicit(&g_cbv_any, memory_order_relaxed)) hit = (ent = vk_cbv_mirror_ready(m->cpu, len)) != 0;
        if (!hit) g_memo.stale++;
        /* Only the inline writes over its pages are newer than the mirror's copy: the full read finds the same run, the
           same granules (the memo's clock and bits hold, and its draw already bound them this sync) and refuses for
           the entries too. About 8,000 asks a present in one game's world, each about 40 ns of a full read */
        if (!hit && !ent && memo == 1) {
            g_sync.st.tracks++;
            g_sync.st.serve[kind].asked++;
            g_sync.st.serve[kind].entries++;
            return 0;
        }
    }
    if (hit && memo == 1) {
        if (ent == 2) vk_cbv_mirror_served();
        g_memo.hits++;
        g_sync.st.tracks++;
        g_sync.st.serve[kind].asked++;
        g_sync.st.serve[kind].served++;
        g_sync.banks += !kind;
        Gran* r = atomic_load_explicit(&g_mir.gran[m->g], memory_order_relaxed);
        if (r && r->used != g_vk_present) r->used = g_vk_present;
        *cpu = m->cpu;
        return 1;
    }
    int ok = vk_mirror_read(gva, len, align, kind, 1, cpu);
    if (ok && vk_uma_pending(gva, len)) {
        vk_mirror_read_pending(kind);
        ok = 0;
    }
    if (!hit && !ent && ok) { /* draw_state_check=1: the refusal for the entries alone, which the check served */
        if (!g_memo.wrong++)
            WARN("vulkan: mirror memo: range %llx of kind %d (%u bytes) refused for its inline writes alone, the check "
                 "serves it at %llx\n",
                 (unsigned long long)gva, kind, m->len, (unsigned long long)*cpu);
    }
    if (hit) { /* draw_state_check=1: the memo's answer against the check's */
        if (!ok || *cpu != m->cpu) {
            if (!g_memo.wrong++)
                WARN("vulkan: mirror memo: range %llx of kind %d (%u bytes) kept as served at %llx, the check says %s at %llx\n",
                     (unsigned long long)gva, kind, m->len, (unsigned long long)m->cpu, ok ? "served" : "not served",
                     (unsigned long long)*cpu);
        } else
            g_memo.hits++;
    } else
        g_memo.misses++;
    if (!ok) {
        if (hit) m->gen = 0;
        return 0;
    }
    if (kind) srv_set_run(gva, len, *cpu, gen);
    if (hit) return 1;
    const u64 g = *cpu / MIR_G, p0 = *cpu % MIR_G >> 12, p1 = (*cpu + len - 1) % MIR_G >> 12;
    if ((*cpu + len - 1) / MIR_G != g || p0 / 64 != p1 / 64) {
        g_memo.wide++;
        return 1;
    }
    const SyncG* s = atomic_load_explicit(&g_sync.leaf[g], memory_order_relaxed);
    if (!s) return 1;
    const u64 hi = p1 % 64 == 63 ? ~0ull : (1ull << (p1 % 64 + 1)) - 1;
    *m = (BankMemo){.gva = gva,
                    .cpu = *cpu,
                    .mask = hi & ~((1ull << (p0 % 64)) - 1),
                    .uma = vk_uma_writes(),
                    .len = (u32)len,
                    .gen = gen,
                    .epoch = epoch,
                    .clock = s->clock,
                    .g = (u32)g,
                    .w = (u32)(p0 / 64)};
    g_memo.kept++;
    return 1;
}
int vk_mirror_served_align(u64 gva, u64 len, u64 align, int kind, u64* cpu) {
    if (kind || !sync_on()) return served_ask(gva, len, align, kind, cpu);
    return vk_mirror_served(gva, len, kind, cpu);
}
int vk_mirror_bank(u64 gva, u64 len, u64* cpu) { return vk_mirror_served(gva, len, 0, cpu); }
int vk_mirror_blind(u64 gva, u64 len) {
    if (g_settings.draw_state_check || !sync_on()) return 0;
    const int st = srv_cur(gva, len, memo_gen());
    if (st == 1) {
        g_srv_st.blind++;
        g_sync.banks++;
    } else if (st == 2)
        g_srv_st.compose++;
    else
        g_srv_st.asked++;
    return st;
}
u64 g_vk_mir_addr;
static void srv_blind_many_at(SrvLeaf* _Atomic* const top, const u64* gva, const u32* len, int* out, u32 n, u32 gen,
                              u32 epoch, u32 reset, u64 events) {
    u64 last_g = ~0ull;
    const SrvLeaf* last_l = NULL;
    u64 n_blind = 0, n_compose = 0, n_asked = 0;
    for (u32 k = 0; k < n; k++) {
        const u64 a = gva[k], lsz = len[k];
        int st = 0;
        if (lsz && !(a >> 40)) {
            const u64 g = a >> 21;
            if (g == ((a + lsz - 1) >> 21)) {
                const SrvLeaf* l;
                if (g == last_g)
                    l = last_l;
                else {
                    l = atomic_load_explicit(&top[g], memory_order_acquire);
                    if (l && (l->gen != gen || l->events != events || l->epoch != epoch || l->reset != reset))
                        l = NULL;
                    last_g = g;
                    last_l = l;
                }
                if (l) {
                    const u64 lo = (a >> 12) & (MIR_PAGES - 1), hi = ((a + lsz - 1) >> 12) & (MIR_PAGES - 1);
                    const u64 w0 = lo >> 6, w1 = hi >> 6;
                    if (w0 == w1) {
                        const u64 cnt = hi - lo + 1;
                        const u64 want = (cnt == 64 ? ~0ull : ((1ull << cnt) - 1)) << (lo & 63);
                        if ((atomic_load_explicit(&l->cur[w0], memory_order_relaxed) & want) == want)
                            st = 1;
                        else if ((atomic_load_explicit(&l->span[w0], memory_order_relaxed) & want) == want)
                            st = 2;
                    } else {
                        int cur = 1, ok = 1;
                        for (u64 w = w0; w <= w1; w++) {
                            const u64 want = span_bits(w, lo, hi + 1);
                            if (cur && (atomic_load_explicit(&l->cur[w], memory_order_relaxed) & want) != want)
                                cur = 0;
                            if (!cur && (atomic_load_explicit(&l->span[w], memory_order_relaxed) & want) != want) {
                                ok = 0;
                                break;
                            }
                        }
                        if (ok) st = cur ? 1 : 2;
                    }
                }
            }
        }
        out[k] = st;
        if (st == 1)
            n_blind++;
        else if (st == 2)
            n_compose++;
        else
            n_asked++;
    }
    g_srv_st.blind += n_blind;
    g_sync.banks += n_blind;
    g_srv_st.compose += n_compose;
    g_srv_st.asked += n_asked;
}
void vk_mirror_blind_many(const u64* gva, const u32* len, int* out, u32 n) {
    if (!n) return;
    if (g_settings.draw_state_check || !sync_on()) {
        memset(out, 0, n * sizeof *out);
        return;
    }
    SrvLeaf* _Atomic* const top = atomic_load_explicit(&g_srv, memory_order_acquire);
    if (!top) {
        memset(out, 0, n * sizeof *out);
        g_srv_st.asked += n;
        return;
    }
    const u32 gen = memo_gen(), epoch = vk_ww_epoch(), reset = atomic_load_explicit(&g_srv_reset, memory_order_relaxed);
    const u64 events = srv_events_now();
    srv_blind_many_at(top, gva, len, out, n, gen, epoch, reset, events);
}
int vk_mirror_blind_stamp(VkMirrorBlindStamp* out) {
    if (g_settings.draw_state_check || !sync_on() || !atomic_load_explicit(&g_srv, memory_order_acquire)) return 0;
    out->gen = memo_gen();
    out->epoch = vk_ww_epoch();
    out->reset = atomic_load_explicit(&g_srv_reset, memory_order_relaxed);
    out->events = srv_events_now();
    out->clears = atomic_load_explicit(&g_srv_cur_clears, memory_order_acquire);
    return 1;
}
int vk_mirror_blind_stamp_same_at(const VkMirrorBlindStamp* s, u32 count, u32 epoch, u64 gmmu) {
    if (g_settings.draw_state_check || !sync_on() || !atomic_load_explicit(&g_srv, memory_order_acquire)) return 0;
    if (atomic_load_explicit(&g_srv_cur_clears, memory_order_acquire) != s->clears ||
        atomic_load_explicit(&g_srv_reset, memory_order_relaxed) != s->reset || srv_events_now() != s->events ||
        epoch != s->epoch || memo_gen_at(gmmu) != s->gen)
        return 0;
    g_srv_st.blind += count;
    return 1;
}
int vk_mirror_blind_stamp_same(const VkMirrorBlindStamp* s, u32 count) {
    return vk_mirror_blind_stamp_same_at(s, count, vk_ww_epoch(), gmmu_changes());
}
int vk_mirror_blind_update_many_at(const VkMirrorBlindStamp* s, const u64* gva, const u32* len, int* out, u32 n,
                                   u32 epoch, u64 gmmu) {
    if (g_settings.draw_state_check || !sync_on()) return 0;
    SrvLeaf* _Atomic* const top = atomic_load_explicit(&g_srv, memory_order_acquire);
    if (!top) return 0;
    const u64 clears = atomic_load_explicit(&g_srv_cur_clears, memory_order_acquire);
    const u32 reset = atomic_load_explicit(&g_srv_reset, memory_order_relaxed);
    const u64 events = srv_events_now();
    if (clears != s->clears || reset != s->reset || events != s->events || epoch != s->epoch) return 0;
    const u32 gen = memo_gen_at(gmmu);
    if (gen != s->gen) return 0;
    if (n) srv_blind_many_at(top, gva, len, out, n, gen, epoch, reset, events);
    return 1;
}
int vk_mirror_blind_update_many(const VkMirrorBlindStamp* s, const u64* gva, const u32* len, int* out, u32 n) {
    return vk_mirror_blind_update_many_at(s, gva, len, out, n, vk_ww_epoch(), gmmu_changes());
}
u64 vk_mirror_banks_served(void) { return g_sync.banks; }
int vk_mirror_read(u64 gva, u64 len, u64 align, int kind, int ask, u64* cpu) {
    if (!sync_on() || !len || len > (64u << 20)) return 0;
    g_sync.st.tracks++;
    if (gmmu_run(gva, len, cpu) != len || *cpu + len > AS_SIZE) {
        g_sync.st.no_run++;
        return 0;
    }
    SyncServe* sv = &g_sync.st.serve[kind];
    int serve = ask;
    if (serve) {
        sv->asked++;
        if (align > 1 && *cpu % align) {
            sv->align++;
            serve = 0;
        }
    }
    const u32 epoch = vk_ww_epoch();
    for (u64 g = *cpu / MIR_G, g1 = (*cpu + len - 1) / MIR_G; g <= g1; g++) {
        const u64 base = g * MIR_G;
        const u64 lo = *cpu > base ? (*cpu - base) >> 12 : 0;
        const u64 hi = *cpu + len - base >= MIR_G ? MIR_PAGES : (*cpu + len - base + 4095) >> 12;
        if (!sync_gran(g, lo, hi, *cpu, len, serve, sv, epoch)) serve = 0;
    }
    if (!serve) return 0;
    if (own_any()) {
        OwnRange o[1];
        if (own_lookup(*cpu, len, o, 1)) {
            sv->owned++;
            return 0;
        }
    }
    /* inline constant buffer writes kept over the pages: served once a copy of their words into the mirror is
       recorded before this draw (vk_cbv_mirror_copy at a pass begin), with no write since */
    const int ent = atomic_load_explicit(&g_cbv_any, memory_order_relaxed) ? vk_cbv_mirror_ready(*cpu, len) : 1;
    if (!ent) {
        sv->entries++;
        return 0;
    }
    if (ent == 2) vk_cbv_mirror_served();
    sv->served++;
    g_sync.banks += !kind;
    return 1;
}
/* The check's twin (draw_state_check=1, cbver.c's cbv_write) writes the inline constant buffer words into guest
   memory too, as the path before did, and its stamp and the write tracking make the pages dirty and written. A run
   without the check has neither, so the ring takes those banks there. The twin record lets the ring source of a check
   run take them too, where the guest bytes are the mirror's (the last sync's) with the twin's words over them and
   nothing else: a page not dirty, not marked other and not written since the sync's clock at the first twin write, its
   bytes after each twin write those before it with the run's words over them (vk_mirror_twin_end), unchanged between
   (the hash), and no other write since the sync (other). The entries hold the twin's words, so the ring's copy is the
   guest bytes, the compare's reference. All of it under vk_lock: the twin holds it across its write, the sync and the
   draw setup hold it */
static SyncG* twin_leaf(u64 page, u64* bit, u64* w) {
    if (g_sync.on <= 0 || !g_settings.draw_state_check || page >= AS_SIZE >> 12) return NULL;
    SyncG* s = atomic_load_explicit(&g_sync.leaf[page / MIR_PAGES], memory_order_relaxed);
    if (!s) return NULL;
    const u64 p = page % MIR_PAGES;
    *bit = 1ull << (p % 64);
    *w = p / 64;
    if (!(atomic_load_explicit(&s->held[*w], memory_order_relaxed) & *bit)) return NULL;
    if (!s->twin_hash) {
        s->twin_hash = calloc(MIR_PAGES, sizeof *s->twin_hash);
        if (!s->twin_hash) fatal("Out of memory for the GPU mirror's check");
    }
    sync_touch(page / MIR_PAGES); /* its twin and taint bits, which the sync clears */
    return s;
}
void vk_mirror_twin_begin(u64 page) {
    u64 bit, w;
    SyncG* s = twin_leaf(page, &bit, &w);
    if (!s) return;
    if (!(s->twin[w] & bit)) {
        s->twin[w] |= bit;
        if ((atomic_load_explicit(&s->dirty[w], memory_order_relaxed) |
             atomic_load_explicit(&s->other[w], memory_order_relaxed)) & bit ||
            vk_written_since(GP(page << 12), 4096, s->clock) != 0) {
            s->taint[w] |= bit;
            g_sync.st.twin_refused[0]++;
        }
    } else if (!(s->taint[w] & bit) && vk_hash(GP(page << 12), 4096) != s->twin_hash[page % MIR_PAGES]) {
        s->taint[w] |= bit;
        g_sync.st.twin_refused[2]++;
    }
}
void vk_mirror_twin_end(u64 page, int changed) {
    u64 bit, w;
    SyncG* s = twin_leaf(page, &bit, &w);
    if (!s || !(s->twin[w] & bit)) return;
    if (changed && !(s->taint[w] & bit)) {
        s->taint[w] |= bit;
        g_sync.st.twin_refused[1]++;
    }
    s->twin_hash[page % MIR_PAGES] = vk_hash(GP(page << 12), 4096);
}
void vk_mirror_cbv_landed(u64 page) {
    if (page >= AS_SIZE >> 12 || !g_sync.leaf) return;
    SyncG* s = atomic_load_explicit(&g_sync.leaf[page / MIR_PAGES], memory_order_relaxed);
    const u64 p = page % MIR_PAGES, bit = 1ull << (p % 64);
    if (s && atomic_load_explicit(&s->held[p / 64], memory_order_relaxed) & bit) {
        atomic_fetch_or_explicit(&s->other[p / 64], bit, memory_order_relaxed);
        sync_touch(page / MIR_PAGES);
    }
}
/* whether the pages [lo, hi) of granule s at base, over [a, e), are the mirror's with the twin's words alone over
   them */
static int twin_ok(SyncG* s, u64 base, u64 lo, u64 hi, u64 a, u64 e) {
    if (!s->twin_hash || !vk_lock_held()) return 0;
    sync_touch(base / MIR_G); /* its taint bits, which the sync clears */
    for (u64 p = lo; p < hi; p++) {
        const u64 w = p / 64, bit = 1ull << (p % 64), pa = base + p * 4096;
        if (atomic_load_explicit(&s->other[w], memory_order_relaxed) & bit) {
            g_sync.st.twin_refused[3]++;
            return 0;
        }
        if (s->twin[w] & bit) {
            if (s->taint[w] & bit) return 0;
            if (vk_hash(GP(pa), 4096) != s->twin_hash[p]) {
                s->taint[w] |= bit;
                g_sync.st.twin_refused[2]++;
                return 0;
            }
            continue;
        }
        const u64 x = pa > a ? pa : a, y = pa + 4096 < e ? pa + 4096 : e;
        if (atomic_load_explicit(&s->dirty[w], memory_order_relaxed) & bit ||
            vk_written_since(GP(x), y - x, s->clock) != 0)
            return 0;
    }
    return 1;
}
/* vk_mirror_read's questions for a ring copy of a bank (cbver.c's part 3), the inline writes aside and with no
   count of the serve's: its own causes */
int vk_mirror_ring_source(u64 gva, u64 len, u64* cpu) {
    if (!sync_on() || !len || len > (64u << 20)) return VK_RING_FB_OFF + 1;
    if (gmmu_run(gva, len, cpu) != len || *cpu + len > AS_SIZE) return VK_RING_FB_UNMAPPED + 1;
    if ((*cpu | len) & 3) return VK_RING_FB_ALIGN + 1;
    SyncServe sv = {0};
    const u32 epoch = vk_ww_epoch();
    int twin = 0, landed = 0;
    for (u64 g = *cpu / MIR_G, g1 = (*cpu + len - 1) / MIR_G; g <= g1; g++) {
        const u64 base = g * MIR_G;
        const u64 lo = *cpu > base ? (*cpu - base) >> 12 : 0;
        const u64 hi = *cpu + len - base >= MIR_G ? MIR_PAGES : (*cpu + len - base + 4095) >> 12;
        sv = (SyncServe){0};
        if (sync_gran(g, lo, hi, *cpu, len, 2, &sv, epoch)) {
            landed |= sv.landed != 0;
            continue;
        }
        if ((sv.dirty || sv.written) && g_settings.draw_state_check &&
            twin_ok(sync_leaf(g), base, lo, hi, *cpu, *cpu + len)) {
            twin = 1;
            continue;
        }
        return (sv.fresh ? VK_RING_FB_FRESH : sv.pending ? VK_RING_FB_RESULT : sv.dirty ? VK_RING_FB_DIRTY
                                                                                       : VK_RING_FB_WRITTEN) + 1;
    }
    if (own_any()) {
        OwnRange o[1];
        if (own_lookup(*cpu, len, o, 1)) return VK_RING_FB_OWNED + 1;
    }
    if (vk_uma_pending(gva, len)) return VK_RING_FB_INPLACE + 1;
    g_sync.st.ring_twin += twin;
    g_sync.st.ring_landed += landed;
    return 0;
}
/* whether the mirror has memory bound under guest range [cpu, cpu + len) */
int vk_mirror_bound(u64 cpu, u64 len) {
    if (g_mir.on <= 0 || !len || cpu + len > g_mir.granules * MIR_G) return 0;
    for (u64 g = cpu / MIR_G, e = (cpu + len - 1) / MIR_G; g <= e; g++)
        if (!atomic_load_explicit(&g_mir.gran[g], memory_order_relaxed)) return 0;
    return 1;
}
/* cbver.c's copy of inline constant buffer words into the mirror, in cb outside a pass: n regions r[k] = {offset in
   staging from so, guest address, bytes} of staging buffer sb (host memory). One copy for all, after the work before
   it that reads or writes the mirror and before the work after it */
void vk_mirror_copy_in(VkCommandBuffer cb, VkBuffer sb, u64 so, const u64 (*r)[3], u32 n) {
    if (!n) return;
    if (g_vk.has_copy_indirect) {
        VkBuffer lb;
        u64 lo;
        const u64 size = (u64)n * sizeof(VkCopyMemoryIndirectCommandKHR);
        VkCopyMemoryIndirectCommandKHR* list = (VkCopyMemoryIndirectCommandKHR*)vk_stage(size, 16, &lb, &lo);
        if (!list) fatal("vulkan: no staging for the copy of constant buffer words (%u regions)", n);
        const u64 src = vk_buffer_address(sb) + so;
        for (u32 k = 0; k < n; k++)
            list[k] = (VkCopyMemoryIndirectCommandKHR){src + r[k][0], g_sync.mirror_addr + r[k][1], r[k][2]};
        barrier(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COPY_INDIRECT_BIT_KHR,
                VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
        const VkCopyMemoryIndirectInfoKHR ci = {
            .sType = VK_STRUCTURE_TYPE_COPY_MEMORY_INDIRECT_INFO_KHR,
            .srcCopyFlags = 0, /* staging, in host memory */
            .dstCopyFlags = VK_ADDRESS_COPY_SPARSE_BIT_KHR,
            .copyCount = n,
            .copyAddressRange = {vk_buffer_address(lb) + lo, size, sizeof *list}};
        rec_CmdCopyMemoryIndirectKHR(cb, &ci);
        barrier(cb, VK_PIPELINE_STAGE_2_COPY_INDIRECT_BIT_KHR, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
        return;
    }
    VkBufferCopy* c = (VkBufferCopy*)malloc((size_t)n * sizeof *c);
    if (!c) fatal("vulkan: out of memory for the copy of constant buffer words (%u regions)", n);
    for (u32 k = 0; k < n; k++) c[k] = (VkBufferCopy){so + r[k][0], r[k][1], r[k][2]};
    barrier(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    rec_CmdCopyBuffer(cb, sb, g_mir.buf, n, c);
    barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    free(c);
}
void vk_mirror_read_pending(int kind) {
    g_sync.st.serve[kind].served--;
    g_sync.st.serve[kind].pending++;
}
void vk_mirror_track(u64 gva, u64 len) {
    u64 cpu;
    vk_mirror_read(gva, len, 1, 0, 0, &cpu);
}
/* the check (2): a binding that the mirror serves, compared on the GPU with the bytes that its lookup bound (b at o),
   at the binding's place in the stream, once a submission: an eighth of them, the same ones each time */
static void compare_at(u64 cpu, u64 len, u64 at, u64 key, VkBuffer b, u64 o, int kind);
void vk_mirror_compare(u64 cpu, u64 len, VkBuffer b, u64 o, int kind) {
    compare_at(cpu, len, g_sync.mirror_addr + cpu, cpu ^ (len << 40), b, o, kind);
}
/* a ring slot is compared instead of the mirror: keyed by the slot, as each draw's version has its own */
void vk_mirror_compare_ring(u64 cpu, u64 len, u64 at, VkBuffer b, u64 o) {
    compare_at(cpu, len, at, at ^ (len << 40) ^ 1, b, o, 3);
}
/* the compare of the bytes at device address at (the mirror's at cpu, or a ring slot) with those b holds at o */
static void compare_at(u64 cpu, u64 len, u64 at, u64 key, VkBuffer b, u64 o, int kind) {
    /* its pipeline and counts are made with the mirror, where the setting was on by then: one turned on later (a test
       does) has none to dispatch with */
    if (g_sync.on <= 0 || !g_settings.draw_state_check || !g_sync.counts || !b || len < 4) return;
    const u64 sub = vk_submit_number();
    if (g_sync.seen_sub != sub) {
        memset(g_sync.seen, 0, sizeof g_sync.seen);
        g_sync.seen_sub = sub;
    }
    u64* seen = &g_sync.seen[(u32)((key * 0x9E3779B97F4A7C15ull) >> 54)];
    if (*seen == key) {
        g_sync.st.check_same++;
        return;
    }
    *seen = key;
    /* a compare ends the rendering pass, and all of them took the world to 9 frames a second */
    if ((key * 0x9E3779B97F4A7C15ull) >> 61) {
        g_sync.st.check_skip++;
        return;
    }
    /* the shader reads words: both addresses on a word, the bytes after the last whole word not compared */
    const u64 src = vk_buffer_address(b);
    if ((cpu | o | at) & 3 || !src) {
        g_sync.st.check_unaligned++;
        return;
    }
    const u64 a = cpu, e = cpu + (len & ~3ull);
    const SyncG* first = atomic_load_explicit(&g_sync.leaf[a / MIR_G], memory_order_relaxed);
    g_sync.st.checks++;
    g_sync.gen++;
    const SyncRec* old = &g_sync.rec[g_sync.gen % SYNC_SLOTS];
    if (old->gen && old->kind == 3) { /* a ring compare's slot again: its answer, once its submission is done */
        u64 dummy, done = 0;
        vk_submit_progress(&dummy, &done);
        if (old->sub <= done) {
            vk_devmem_invalidate(g_sync.cmem, 0, VK_WHOLE_SIZE);
            if (g_sync.counts->flag[g_sync.gen % SYNC_SLOTS] == old->gen)
                g_sync.st.ring_diff++;
            else
                g_sync.st.ring_same++;
        }
    }
    g_sync.st.ring_checks += kind == 3;
    g_sync.rec[g_sync.gen % SYNC_SLOTS] =
        (SyncRec){a, e, g_sync.gen, first->clock, vk_ww_epoch(), (u32)vk_submit_number(), kind};
    const u32 words = (u32)((e - a) / 4), groups = words / 64 + 1;
    const SyncCheckParams pc = {.guest = src + o,
                                .mirror = at,
                                .counts = g_sync.counts_addr,
                                .words = words,
                                .slot = g_sync.gen % SYNC_SLOTS,
                                .gen = g_sync.gen,
                                .cpu_lo = (u32)a,
                                .cpu_hi = (u32)(a >> 32)};
    vk_render_end();
    VkCommandBuffer cb = vk_cmd();
    /* the work before it, the sync's copies and the lookup's uploads among it, before its reads */
    barrier(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_sync.pipe.pipe);
    rec_CmdPushConstants(cb, g_sync.pipe.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    rec_CmdDispatch(cb, groups < 1024 ? groups : 1024, 1, 1);
    g_sync.checked = 1;
}
/* the CPU's writes since the last sync over the held pages of granule g, dirty. Where the tracking could not tell,
   every held page, and the granule stays to scan at each sync (rescan) */
static void sync_scan_cpu(u64 g, SyncG* s, u32 now) {
    int neg = 0;
    /* the CPU's writes since the last sync, over each span of words with held pages */
    for (u32 w = 0; w < MIR_PAGES / 64;) {
        if (!atomic_load_explicit(&s->held[w], memory_order_relaxed)) {
            w++;
            continue;
        }
        u32 we = w;
        while (we < MIR_PAGES / 64 && atomic_load_explicit(&s->held[we], memory_order_relaxed)) we++;
        const u64 a = g * MIR_G + (u64)w * 64 * 4096, n = (u64)(we - w) * 64 * 4096;
        SyncRuns runs = {s, (u64)w * 64, 0};
        const int written = vk_written_since(GP(a), n, s->clock);
        if (written > 0)
            vk_written_runs(GP(a), n, s->clock, sync_run, &runs);
        else if (written < 0) { /* the tracking can't tell: every held page */
            sync_run(&runs, 0, n);
            neg = 1;
        }
        g_sync.st.cpu_pages += runs.pages;
        w = we;
    }
    s->clock = now;
    s->rescan = neg;
}
/* granule g's dirty pages to copy or let go, its bound, twin and taint bits cleared, and its pend bits set anew from
   the results left: 1 where a pend bit stays, so the next sync sets them again */
static int sync_words(u64 g, SyncG* s, int blk) {
    for (u32 w = 0; w < MIR_PAGES / 64; w++) {
        const u64 bound = atomic_load_explicit(&s->bound[w], memory_order_relaxed)
                              ? atomic_exchange_explicit(&s->bound[w], 0, memory_order_relaxed)
                              : 0;
        const u64 d = atomic_exchange_explicit(&s->dirty[w], 0, memory_order_relaxed);
        if (atomic_load_explicit(&s->ldirty[w], memory_order_relaxed))
            atomic_store_explicit(&s->ldirty[w], 0, memory_order_relaxed);
        /* the pages that no writer but the game's CPU wrote since the last sync (S1c-1 below) */
        const u64 cpuw = s->cpuw[w] & d & ~atomic_load_explicit(&s->other[w], memory_order_relaxed);
        s->cpuw[w] = 0;
        /* the sync copies the guest bytes as they are now: the twin record starts again (under vk_lock, as the
           twin's writes are) */
        if (atomic_load_explicit(&s->other[w], memory_order_relaxed))
            atomic_store_explicit(&s->other[w], 0, memory_order_relaxed);
        s->twin[w] = s->taint[w] = 0;
        if (!d) continue;
        /* Pages that the sync copied before, that the CPU wrote again, and that no binding asked for since the
           last sync are let go, not copied. Their next binding holds them anew and copies them (sync_first), as
           it does a page that was never held. In one game's world, 94% of the pages that a sync copied were
           copied again with no binding between: the CPU rewrites them each frame. That was 45 MB a present from
           staging over the bus, at 71 syncs a present behind a barrier on all commands, and the passes after the
           syncs waited 3.2 ms a frame for them on an RTX 4090 */
        const u64 idle = d & s->synced[w] & ~bound;
        if (idle) {
            srv_clear_bits(g, w, idle);
            atomic_fetch_and_explicit(&s->held[w], ~idle, memory_order_relaxed);
            s->synced[w] &= ~idle;
            s->clean[w] &= ~idle;
            g_sync.st.let_go += (u64)snx_popcount64(idle);
        }
        /* S1c-1 of the G2 design: the pages that only the game's CPU wrote go before this submission's draws, in the
           first copies (sync_first), as S1a's do at a binding's ask. The draws set up before then read the bytes of
           the submit, newer than those of their setup: the rule of the reads in place on a shared-memory GPU. A page
           that inline words landed on in this submission stays at its end: those words are newer than the earlier
           draws, which read them from the word log where the stream has them (cbver.c). So does a page another
           writer wrote (other), or one under a GPU result (sync_first) */
        const u64 copy = d & ~idle;
        u64 early = cpuw & copy & ~atomic_load_explicit(&s->ldirty[w], memory_order_relaxed);
        for (u64 m = early; m; m &= m - 1) {
            const u64 b = (u64)snx_ctz64(m);
            if (vk_cbv_landed_page(g * MIR_PAGES + (u64)w * 64 + b)) early &= ~(1ull << b);
        }
        const u64 went = early ? sync_first(g, s, w, early) : 0;
        g_sync.st.sync_first += (u64)snx_popcount64(went);
        if (copy & ~went) sync_bits(g, s, w, copy & ~went);
    }
    /* the pages still under a result: the bytes copied there now are not the result's */
    u64 left = 0;
    for (u32 w = 0; w < MIR_PAGES / 64; w++) {
        const u64 p = blk ? pend_guest_group_beyond(&g_pend_blk, vk_cbv_pend_table(), g * (MIR_PAGES / 64) + w) : 0;
        if (p) srv_clear_bits(g, w, p);
        atomic_store_explicit(&s->pend[w], p, memory_order_relaxed);
        left |= p;
    }
    return left != 0;
}
/* the granules touched since the last sync into g_sync.touched, their bits cleared */
static void sync_touched_take(void) {
    g_sync.ntouched = 0;
    for (u32 t = 0; t < g_sync_touch_tops; t++) {
        for (u64 tb = atomic_exchange_explicit(&g_sync_touch_top[t], 0, memory_order_acquire); tb; tb &= tb - 1) {
            const u64 wi = (u64)t * 64 + snx_ctz64(tb);
            for (u64 b = atomic_exchange_explicit(&g_sync_touch[wi], 0, memory_order_acquire); b; b &= b - 1) {
                if (g_sync.ntouched == g_sync.captouched) {
                    const u32 cap = g_sync.captouched ? g_sync.captouched * 2 : 256;
                    u64* grown = realloc(g_sync.touched, (size_t)cap * sizeof *grown);
                    if (!grown) fatal("Out of memory for the GPU mirror's sync table");
                    g_sync.touched = grown;
                    g_sync.captouched = cap;
                }
                g_sync.touched[g_sync.ntouched++] = wi * 64 + snx_ctz64(b);
            }
        }
    }
}
void vk_mirror_submit_sync(void) {
    if (g_sync.on <= 0) return;
    vk_gmmu_resolve_submit();
    const u64 t0 = plat_ns();
    const u32 now = vk_ww_now(); /* before the copies read a byte */
    g_sync.st.syncs++;
    atomic_fetch_add_explicit(&g_sync_events, 1, memory_order_release);
    const int blk = !pend_empty(&g_pend_blk);
    const u32 epoch = vk_ww_epoch();
    sync_touched_take(); /* first: a write after it marks its granule for the next sync */
    /* The tracking quiet since the last full scan (the same epoch, no page stamped, no change waiting): no held page
       of an untouched granule was written since, so the sync visits only the touched granules. It scans the CPU's
       writes only where pages were held anew, or where the tracking could not tell (rescan). In one game's world the scan of
       every held granule at each sync was 1.5 ms a present of the 1.7 ms of the syncs: about 305 granules at 79 syncs
       a present, and the tracking has about 2 epochs a present */
    if (g_sync.full_made && vk_ww_quiet(g_sync.full_epoch, g_sync.full_clock)) {
        g_sync.st.quiet++;
        for (u32 i = 0; i < g_sync.ntouched; i++) {
            const u64 g = g_sync.touched[i];
            SyncG* s = atomic_load_explicit(&g_sync.leaf[g], memory_order_relaxed);
            /* a granule released stays listed until the next full scan, with nothing held */
            if (!s || !s->listed || !atomic_load_explicit(&g_mir.gran[g], memory_order_relaxed)) continue;
            g_sync.st.visits++;
            if (s->rescan) sync_scan_cpu(g, s, now);
            if (sync_words(g, s, blk) || s->rescan) sync_touch(g);
        }
        /* the other granules' clocks move as a full scan moves them: no page was stamped between */
        if (now != g_sync.list_clock) {
            for (u32 i = 0; i < g_sync.nlist; i++) {
                SyncG* s = atomic_load_explicit(&g_sync.leaf[g_sync.list[i]], memory_order_relaxed);
                if (s) s->clock = now;
            }
            g_sync.list_clock = now;
        }
        /* a scan of pages held anew that marked pages: the next sync scans every granule */
        if (vk_ww_now() != g_sync.full_clock) {
            g_sync.full_made = 0;
            atomic_fetch_add_explicit(&g_srv_events, 1, memory_order_release);
        }
    } else {
        atomic_fetch_add_explicit(&g_srv_events, 1, memory_order_release);
        for (u32 i = 0; i < g_sync.nlist;) {
            const u64 g = g_sync.list[i];
            SyncG* s = atomic_load_explicit(&g_sync.leaf[g], memory_order_relaxed);
            if (!atomic_load_explicit(&g_mir.gran[g], memory_order_relaxed)) { /* released (gran_release) */
                s->listed = 0;
                g_sync.list[i] = g_sync.list[--g_sync.nlist];
                continue;
            }
            g_sync.st.visits++;
            sync_scan_cpu(g, s, now);
            if (sync_words(g, s, blk) || s->rescan) sync_touch(g);
            i++;
        }
        g_sync.full_epoch = epoch;
        g_sync.full_clock = vk_ww_now();
        g_sync.full_made = 1;
        g_sync.list_clock = now;
    }
    if (g_sync.nfirst) { /* the pages held for the first time (sync_first), in the upload command buffer: before the draws */
        VkBuffer lb;
        u64 lo;
        const u64 size = (u64)g_sync.nfirst * sizeof *g_sync.first;
        u8* list = vk_stage(size, 16, &lb, &lo);
        if (!list) fatal("vulkan: no staging for the GPU mirror's sync (%u copies)", g_sync.nfirst);
        memcpy(list, g_sync.first, size);
        VkCommandBuffer up = vk_cmd_upload(1);
        /* the reads and writes of the mirror by earlier submissions before the copies */
        barrier(up, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COPY_INDIRECT_BIT_KHR,
                VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
        const VkCopyMemoryIndirectInfoKHR fi = {
            .sType = VK_STRUCTURE_TYPE_COPY_MEMORY_INDIRECT_INFO_KHR,
            .srcCopyFlags = 0, /* staging, in host memory */
            .dstCopyFlags = VK_ADDRESS_COPY_SPARSE_BIT_KHR,
            .copyCount = g_sync.nfirst,
            .copyAddressRange = {vk_buffer_address(lb) + lo, size, sizeof *g_sync.first}};
        rec_CmdCopyMemoryIndirectKHR(up, &fi);
        /* before the draws of the frame's command buffer read them */
        barrier(up, VK_PIPELINE_STAGE_2_COPY_INDIRECT_BIT_KHR, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
        g_sync.st.cmds++;
        g_sync.st.copies += g_sync.nfirst;
        g_sync.nfirst = 0;
    }
    vk_cbv_ring_flush(vk_cmd_upload(1)); /* the ring's bank copies read the mirror after the first copies */
    vk_gmmu_resolve_blocks(vk_cmd_upload(1)); /* after the first copies, before the draws */
    sync_stage();
    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (g_sync.ncmd) {
        VkBuffer lb;
        u64 lo;
        const u64 size = (u64)g_sync.ncmd * sizeof *g_sync.cmd;
        u8* list = vk_stage(size, 16, &lb, &lo);
        if (!list) fatal("vulkan: no staging for the GPU mirror's sync (%u copies)", g_sync.ncmd);
        memcpy(list, g_sync.cmd, size);
        cb = vk_cmd();
        /* the submission's reads and writes of guest memory and the mirror before the copies */
        barrier(cb, vk_buffer_stages(), VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COPY_INDIRECT_BIT_KHR,
                VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
        const VkCopyMemoryIndirectInfoKHR ci = {
            .sType = VK_STRUCTURE_TYPE_COPY_MEMORY_INDIRECT_INFO_KHR,
            .srcCopyFlags = 0, /* staging, in host memory */
            .dstCopyFlags = VK_ADDRESS_COPY_SPARSE_BIT_KHR,
            .copyCount = g_sync.ncmd,
            .copyAddressRange = {vk_buffer_address(lb) + lo, size, sizeof *g_sync.cmd}};
        rec_CmdCopyMemoryIndirectKHR(cb, &ci);
        /* before what reads the mirror after them */
        barrier(cb, VK_PIPELINE_STAGE_2_COPY_INDIRECT_BIT_KHR, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
        g_sync.st.cmds++;
        g_sync.st.copies += g_sync.ncmd;
        g_sync.ncmd = 0;
    }
    if (g_sync.checked) { /* the check's counts to the host */
        barrier(cb ? cb : vk_cmd(), VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
        g_sync.checked = 0;
    }
    g_sync.st.sync_ns += plat_ns() - t0;
}
void vk_mirror_sync_log(void) {
    vk_lock();
    if (g_sync.on > 0 && g_sync.st.tracks) {
        u64 held = 0;
        for (u32 i = 0; i < g_sync.nlist; i++) {
            const SyncG* s = atomic_load_explicit(&g_sync.leaf[g_sync.list[i]], memory_order_relaxed);
            for (u32 w = 0; w < MIR_PAGES / 64; w++)
                held += snx_popcount64(atomic_load_explicit(&s->held[w], memory_order_relaxed));
        }
        const double P = 600.0;
        const SyncStats* t = &g_sync.st;
        LOG("vulkan: mirror sync: a present: %.0f bindings (%.0f not one run), %.0f pages held anew, %.0f pages "
            "copied before the draws (%.0f of them the CPU's writes at the sync), %.1f syncs (%.1f with the tracking quiet, %.0f granules visited) in "
            "%.3f ms, %.1f copies of %.2f MB (%.0f pages the CPU wrote, %.0f owned by the GPU, %.0f unmapped, %.0f "
            "let go with no binding since the last sync); %u granules, %.0f MB held\n",
            (double)t->tracks / P, (double)t->no_run / P, (double)t->held_new / P, (double)t->held_first / P,
            (double)t->sync_first / P, (double)t->syncs / P, (double)t->quiet / P, (double)t->visits / P,
            (double)t->sync_ns / 1e6 / P, (double)t->copies / P, (double)t->bytes / 1048576.0 / P,
            (double)t->cpu_pages / P, (double)t->owned / P, (double)t->unmapped / P, (double)t->let_go / P,
            g_sync.nlist, (double)held * 4096.0 / 1048576.0);
        vk_gmmu_log(P);
        {
            LOG("vulkan: mirror memo: a present: %.0f banks from the memo, %.0f checked (%.0f kept, %.0f past one word "
                "of bits, %.0f changed since), %.0f the check served otherwise\n",
                (double)g_memo.hits / P, (double)g_memo.misses / P, (double)g_memo.kept / P, (double)g_memo.wide / P,
                (double)g_memo.stale / P, (double)g_memo.wrong / P);
            g_memo.hits = g_memo.misses = g_memo.stale = g_memo.wrong = g_memo.kept = g_memo.wide = 0;
        }
        static const char* const kinds[4] = {"constant banks", "vertices or indices", "read-only storage",
                                             "ring banks"};
        for (int k = 0; k < 3; k++) {
            const SyncServe* v = &t->serve[k];
            if (!v->asked) continue;
            LOG("vulkan: mirror serve: a present: %.0f of %.0f %s served (not: %.0f under a GPU result, %.0f off "
                "alignment, %.0f first copied at "
                "the submission's end, %.0f the runtime wrote since the sync, %.0f the CPU wrote since it, %.0f owned "
                "by the GPU, %.0f inline writes not copied yet; %.0f of the served the CPU wrote, copied before the "
                "draws)\n",
                (double)v->served / P, (double)v->asked / P, kinds[k], (double)v->pending / P, (double)v->align / P,
                (double)v->fresh / P, (double)v->dirty / P, (double)v->written / P, (double)v->owned / P,
                (double)v->entries / P, (double)v->early / P);
        }
        LOG("vulkan: mirror servable bits: a present: %.0f banks the ask served where the bits were set, %.0f where "
            "they were not; the bits set where the ask refused: under a GPU result %.1f, off alignment %.1f, first "
            "copied at the end %.1f, the runtime wrote %.1f, the CPU wrote %.1f, owned %.1f, no cause %.1f (and %.0f "
            "over landed inline words alone, which the word log holds)\n",
            (double)g_srv_st.same / P, (double)g_srv_st.miss / P, (double)g_srv_st.unsafe[0] / P,
            (double)g_srv_st.unsafe[1] / P, (double)g_srv_st.unsafe[2] / P, (double)g_srv_st.unsafe[3] / P,
            (double)g_srv_st.unsafe[4] / P, (double)g_srv_st.unsafe[5] / P, (double)g_srv_st.unsafe[7] / P,
            (double)g_srv_st.landed / P);
        if (g_srv_st.blind || g_vk_srv_blind_extra || g_srv_st.compose || g_vk_srv_compose_extra || g_srv_st.asked ||
            g_vk_srv_asked_extra)
            LOG("vulkan: mirror binds with no ask (D2): a present: %.0f banks bound with no ask, %.0f composed on "
                "the GPU (D2b), %.0f asked\n",
                (double)(g_srv_st.blind + g_vk_srv_blind_extra) / P,
                (double)(g_srv_st.compose + g_vk_srv_compose_extra) / P,
                (double)(g_srv_st.asked + g_vk_srv_asked_extra) / P);
        g_vk_srv_blind_extra = g_vk_srv_compose_extra = g_vk_srv_asked_extra = 0;
        if (g_settings.draw_state_check)
            LOG("vulkan: mirror banks composed on the GPU (D2b) checked: a present: %.1f with the span bits set where "
                "the ask refused for another cause than inline words\n",
                (double)g_srv_st.span_bad / P);
        if (g_srv_st.cur_ok || g_srv_st.cur_bad[7] || g_srv_st.cur_bad[0] || g_srv_st.cur_bad[3] ||
            g_srv_st.cur_bad[6])
            LOG("vulkan: mirror binds with no ask (D2) checked: a present: %.0f the ask served too; the ask refused: "
                "under a GPU result %.1f, off alignment %.1f, first copied at the end %.1f, dirty %.1f, the CPU "
                "wrote %.1f, owned %.1f, inline words %.1f, no cause %.1f\n",
                (double)g_srv_st.cur_ok / P, (double)g_srv_st.cur_bad[0] / P, (double)g_srv_st.cur_bad[1] / P,
                (double)g_srv_st.cur_bad[2] / P, (double)g_srv_st.cur_bad[3] / P, (double)g_srv_st.cur_bad[4] / P,
                (double)g_srv_st.cur_bad[5] / P, (double)g_srv_st.cur_bad[6] / P, (double)g_srv_st.cur_bad[7] / P);
        g_srv_st = (typeof(g_srv_st)){0};
        if (t->ring_landed)
            LOG("vulkan: mirror serve: a present: %.0f ring banks over pages dirty only from landed inline words, "
                "which the word log holds\n",
                (double)t->ring_landed / P);
        if (g_settings.draw_state_check) {
            vk_devmem_invalidate(g_sync.cmem, 0, VK_WHOLE_SIZE);
            const u32 words = g_sync.counts->words, ranges = g_sync.counts->ranges;
            const u64 last = (u64)g_sync.counts->last_lo | (u64)g_sync.counts->last_hi << 32;
            LOG("vulkan: mirror check: a present: %.0f served bindings compared with their lookups (%.0f not in the "
                "eighth, %.0f again in the submission, %.0f off a word); %.1f of them differed, in %.0f words, the "
                "last at %llx\n",
                (double)t->checks / P, (double)t->check_skip / P, (double)t->check_same / P,
                (double)t->check_unaligned / P, (double)(ranges - g_sync.ranges0) / P,
                (double)(words - g_sync.words0) / P, (unsigned long long)last);
            /* the compares of the last slots that differed, those whose submission is done: whether the tracking
               tells now of a write after the sync's clock (a write it took in only at a later epoch), or of none */
            u64 done = 0, dummy;
            vk_submit_progress(&dummy, &done);
            u32 later = 0, never = 0, named = 0;
            for (u32 k = 0; k < SYNC_SLOTS; k++) {
                const SyncRec* r = &g_sync.rec[k];
                if (!r->gen || g_sync.counts->flag[k] != r->gen || r->sub > done) continue;
                const int w = vk_written_since(GP(r->a), r->e - r->a, r->clock);
                if (w)
                    later++;
                else
                    never++;
                if (named++ < 8)
                    LOG("vulkan: mirror check: %llx+%llx (%s) differed; the tracking %s a write since the sync's clock "
                        "(epoch %u then, %u now)\n",
                        (unsigned long long)r->a, (unsigned long long)(r->e - r->a), kinds[r->kind],
                        w > 0 ? "tells of" : w < 0 ? "can't tell of" : "tells of no", r->epoch, vk_ww_epoch());
            }
            LOG("vulkan: mirror check: of the last %u compares, %u differed: %u written since (as the tracking tells "
                "now), %u not\n",
                SYNC_SLOTS, later + never, later, never);
            char tw[320];
            int at = 0;
            for (int i = 0; i < 4; i++)
                at += snprintf(tw + at, sizeof tw - (size_t)at, "%s %s %.0f", i ? "," : "", k_twin[i],
                               (double)t->twin_refused[i] / P);
            LOG("vulkan: mirror check: ring: a present: %.0f ring banks compared with their CPU versions; of those read "
                "back, %.0f differed and %.0f did not; %.0f ring banks over the check's own writes; pages the twin "
                "record refused:%s\n",
                (double)t->ring_checks / P, (double)t->ring_diff / P, (double)t->ring_same / P,
                (double)t->ring_twin / P, tw);
            g_sync.words0 = words;
            g_sync.ranges0 = ranges;
        }
        g_sync.st = (SyncStats){0};
    }
    vk_unlock();
}
