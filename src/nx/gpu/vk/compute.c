/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Compute: the compute class's launches (QMD), on a compute queue of their own when the device has one (a queue of a
   compute-only family, or a second queue of the graphics family), else on the graphics queue. Each dispatch gets
   copies of its constant and storage buffers in a host-visible arena and is recorded into a batch. The batch is
   submitted and its results land in guest memory before anything could observe them: a read of that memory
   (gmem_read and gmem_ptr call cs_mem_need), anything after it in the stream the game can observe (semaphore releases
   and reports: gpu_signal_point), a GPU-side write of that memory, a syncpoint increment or a wait. A byte is written
   only where the shader changed it and guest memory still holds what the shader read, since on the console the GPU
   stores while it runs and a later CPU write wins.

   A queue of its own only waits for compute, so holding signals until results land costs a dispatch's run time,
   not the rendering backlog's (which made that ordering too slow under the old OpenGL renderer, an old roadmap phase).
   Dispatches that read textures run on the graphics queue, after everything recorded before them. */
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "nx/gpu/gpu.h"
#include "nx/gpu/maxwell/kepler_compute_regs.h"
#include "nx/gpu/shader/shader.h"
#include "nx/gpu/shader/sm86.h"
#include "common/utilities/spirv_emit.h" /* SPV_CAPABILITY_COOPERATIVE_MATRIX_KHR, the scanner's */
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/plat.h"
#include "nx/runtime/platform/tracy.h"
#include "common/platform/thread.h" /* plat_thread_note */
#include "nx/gpu/vk/lookup_ways.h"
#include "nx/gpu/vk/vk.h"
#include "nx/gpu/vk/ledger.h"
#include "nx/gpu/vk/descriptors.h"
#include "nx/gpu/renderer.h"
#include "nx/gpu/vk/backing.h"
#include "nx/gpu/vk/pending_pages.h"
#include "nx/gpu/vk/pipeline_stats.h"
#include "nx/memory/own.h"

typedef struct CsPipe {
    u64 key;
    VkPipeline p;
    ShaderInfo si;
    VkCbReads cbr; /* the constant buffer words translation read */
    int failed;
    int shared_past; /* failed: its shared memory accesses may reach past what the device gives a block */
    struct CsPipe* next;
    struct CsPipe* keyed; /* the program translated for the numeric types of the images last bound to it */
} CsPipe;
static CsPipe* g_csp[256];

/* the arena: inputs and outputs of the batch's dispatches, and what the outputs held before (org, host only) */
static VkBuffer g_ar;
static DevMem g_ar_mem;
static u8* g_ar_ptr;
static u8* g_org;
static u64 g_ar_cap, g_ar_used;
typedef struct {
    u64 addr;
    u64 off;
    u32 size;
    VkWriteLog* log; /* the write log whose part gives the bytes its dispatch wrote, with a reference; NULL: compared */
    u32 part, wseen; /* and the write tracking clock before its input was read */
} CsOut;
static CsOut g_out[256];
static int g_nout;
/* the guest pages every pending result covers, the current batch's and those put aside: a read or write of memory no
   result covers (most of them) is answered without checking each result, through the GMMU page by page */
static PendPages g_pages = {.also = &g_pend_blk};
static void outs_pages(const CsOut* out, int n, int delta) {
    for (int i = 0; i < n; i++) pend_add(&g_pages, out[i].addr, out[i].size, delta);
}

static VkCommandPool g_cpool;
static VkCommandBuffer g_ccb;
static VkDescriptorPool g_dpool;
static int g_recording, g_landing;
static int g_inflight; /* submitted and waited for in cs_land, results not landed yet */
/* Submitted batches whose results haven't landed, oldest first. A batch is submitted when it is full, or when a
   release, a draw or a reader needs its results, and lands when something needs them: the release thread once the
   batch is done, or a reader now. Landing each at its submit (with a fence wait) was 4 waits a frame in one game. Each
   keeps its command buffer, descriptor pool, arena and original bytes until it lands; the current batch (the globals
   above) records into others meanwhile. */
typedef struct {
    VkCommandBuffer cb;
    VkDescriptorPool dpool;
    VkBuffer ar;
    DevMem ar_mem;
    u8* ar_ptr;
    u8* org;
    u64 ar_cap, org_cap, cval;
    CsOut out[256];
    int nout, gfx;
    VkWriteLog** logs; /* its dispatches' own references to their logs, dropped once it is done */
    u32 nlogs, caplogs;
    GpOps ops;
    GpOp op[VK_GP_OPS];
} CsBatch;
#define CS_PENDING 3
static CsBatch g_pend[CS_PENDING];
static u32 g_phead, g_ptail; /* batches put aside, landed */
/* the current batch's dispatches' references to their logs (CsBatch.logs) */
static VkWriteLog** g_logs;
static u32 g_nlogs, g_caplogs;
static VkWriteLog* g_cs_spare; /* a log taken for a dispatch whose setup was abandoned: the next dispatch reuses it */
/* the spare made a log of parts parts, in the GPU's memory (gpu) or in host memory: NULL when none can be made */
static VkWriteLog* cs_log(u32 parts, int gpu) {
    if (g_cs_spare &&
        (vk_wlog_size(g_cs_spare) != (u64)parts * SH_WLOG_PART * 4 || vk_wlog_on_gpu(g_cs_spare) != !!gpu)) {
        vk_wlog_put(g_cs_spare);
        g_cs_spare = NULL;
    }
    if (!g_cs_spare) g_cs_spare = gpu ? vk_wlog_get_gpu(parts) : vk_wlog_get(parts);
    return g_cs_spare;
}
static void logs_unref(VkWriteLog** logs, u32* n) {
    for (u32 i = 0; i < *n; i++) vk_wlog_unref(logs[i]);
    *n = 0;
}
/* draws can read results on the GPU before they land (vk_compute_gpu_src): the batch signals g_vk_csem, the next
   graphics submit waits for g_vk_cs_wait_value, and the arena they read stays alive until that frame is done */
VkSemaphore g_vk_csem;
u64 g_vk_cs_wait_value;
static _Atomic u64 g_cval;
static int g_ar_gfx;
static u64 g_org_cap;
u64 g_vk_dispatches, g_vk_cs_batches;
_Atomic u64 g_vk_cs_wait_ns;
u64 g_vk_cs_open, g_vk_cs_left; /* vk.h */
u64 g_cs_standins;
/* A program's window: 80 zero bytes in place of a header, then the bytes of its code that cs_read_code reads, and zeros
   after them. It took as much code as a graphics program's window (pipeline.c's SH_CODE) before that grew for longer
   fragment programs: an Ounce game has a compute program of 256,160 bytes. In a window of 64 KiB that program had no end, and each of its dispatches was
   skipped as not translated */
#define CS_CODE   0x80000u
#define CS_WINDOW (CS_CODE + 80u)
#if defined(SNX_TRACY)
u64 g_vk_cs_cpu_reads; /* dispatches kept on the compute queue because the CPU reads what they write */
#endif
/* the dispatches skipped, by why: most reasons are logged once, so the counts show which one a game's dispatches keep
   hitting (a program that wasn't translated is skipped every time it is dispatched) */
enum {
    CS_SKIP_LIMITS,
    CS_SKIP_UNTRANSLATED,
    CS_SKIP_FEATURE,
    CS_SKIP_TEXTURE,
    CS_SKIP_STORAGE_IMAGE,
    CS_SKIP_BUFFER_IMAGE,
    CS_SKIP_STORAGE_BUFFER,
    CS_SKIP_RESOURCES,
    CS_SKIP_INPUTS_MOVED,
    CS_SKIP_SHARED,
    CS_SKIP_COUNT
};
static u64 g_cs_skips[CS_SKIP_COUNT];
static const char* const g_cs_skip_names[CS_SKIP_COUNT] = {
    "past the GPU's limits",        "not translated",
    "missing a device feature",     "a texture not bound",
    "a storage image not bound",    "a buffer image not bound",
    "a storage buffer not read",    "out of descriptors or staging",
    "inputs changed while binding", "shared memory past the GPU's"};
u64 vk_cs_skipped(char* why, size_t size) {
    u64 total = 0;
    size_t at = 0;
    int i;
    if (size) why[0] = 0;
    for (i = 0; i < CS_SKIP_COUNT; i++) {
        int n;
        if (!g_cs_skips[i]) continue;
        total += g_cs_skips[i];
        if (at >= size) continue;
        n = snprintf(why + at, size - at, "%s%llu %s", at ? ", " : " (", (unsigned long long)g_cs_skips[i],
                     g_cs_skip_names[i]);
        if (n > 0) at += (size_t)n;
    }
    if (at && at + 1 < size) {
        why[at] = ')';
        why[at + 1] = 0;
    }
    return total;
}

static u8 g_cb[QMD_NUM_CONST_BUFFERS][MAX_CONST_BUFFER_BYTES];
static u32 g_cbn[QMD_NUM_CONST_BUFFERS];
/* The constant buffers a pending write in place covers: g_cb doesn't hold them. The GPU copies them for the dispatch,
   after the write, and the CPU reads them, waiting for the submit, only for words a translation depends on. One game's
   dispatches bound 256 bytes of constants such a write covered once a frame, and the wait held the GPU thread for about
   18 ms of each frame with the GPU idle behind it */
static u32 g_cb_later;
static u64 g_cb_at[QMD_NUM_CONST_BUFFERS];
static int cs_cb_read(u32 idx, u32 off, u32* out) {
    if (idx < QMD_NUM_CONST_BUFFERS && off + 4 <= g_cbn[idx]) {
        if (g_cb_later >> idx & 1) {
            g_cb_later &= ~(1u << idx);
            gmem_read(g_cb_at[idx], g_cb[idx], g_cbn[idx]);
        }
        *out = snx_ld_le32(g_cb[idx] + off); /* g_cb keeps the guest's bytes, for the uniform buffers */
        return 1;
    }
    return 0;
}
/* The range constant buffer i binds: only the bytes the shader reads (cbuf_max), zeros after the guest's: reads past
   the range are zero with robustBufferAccess2, and stay in bounds, of undefined value, with robust buffer access alone.
   A whole checked step, within the limit (vk_cb_range), so it can pass the guest's bytes by more than the alignment the
   arena's space check adds to each binding: that check counts this range */
static u32 cs_cb_range(const CsPipe* p, u32 i) {
    u32 range = g_cbn[i];
    if (p->si.cbuf_max[i] && range > p->si.cbuf_max[i]) range = p->si.cbuf_max[i];
    return vk_cb_range(range);
}
/* a constant buffer word for the handles a program loads from memory (vk_memory_handles) */
static u32 cs_memh_cbuf(void* user, u32 bank, u32 off) {
    (void)user;
    u32 v = 0;
    cs_cb_read(bank, off, &v);
    return v;
}

static void cs_init(void) {
    if (g_cpool) return;
    VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                   .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                   .queueFamilyIndex = g_vk.compute_family};
    VK_OK(vkCreateCommandPool(g_vk.dev, &pci, NULL, &g_cpool));
    VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                      .commandPool = g_cpool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                      .commandBufferCount = 1};
    VK_OK(vkAllocateCommandBuffers(g_vk.dev, &ai, &g_ccb));
    VkSemaphoreTypeCreateInfo st = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                    .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
    VkSemaphoreCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &st};
    VK_OK(vkCreateSemaphore(g_vk.dev, &sci, NULL, &g_vk_csem));
    /* the dispatches of a batch: a batch that runs out lands, which resets the pool. Its sets are the compute
       layout's, which has no texture arrays */
    g_dpool = vk_desc_pool_new(0);
}

/* a bigger arena; only between batches, nothing points into it then */
static u64 g_ar_want = 8ull << 20; /* doubles when a batch fills the arena, up to 64 MB */
/* Arenas draws read from: reused once the frames that read them are done. They are kept by bytes, ARENA_KEEP or
   twice what a batch's arena is wanted at where that is more (128 MiB once the arenas grew to 64 MiB), and one at
   least: eight were kept whatever their size, up to 512 MiB of host memory after a burst. A game's frame takes
   three or four of 8 MiB in turn, which the bytes hold. One no batch took for ARENA_IDLE frames goes too */
#define ARENA_IDLE 600u
#define ARENA_KEEP (64ull << 20)
static struct {
    VkBuffer b;
    DevMem m;
    u8* p;
    u64 cap, frame;
} g_retired[8];
static int g_nretired;
static void retired_drop(int i) {
    vk_defer_buffer(g_retired[i].b, g_retired[i].m);
    memmove(g_retired + i, g_retired + i + 1, sizeof g_retired[0] * (size_t)(g_nretired - i - 1));
    g_nretired--;
}
/* the list within its bytes, its count and its age: the oldest go first, the newest stays */
static void retired_trim(void) {
    u64 bytes = 0;
    for (int i = 0; i < g_nretired; i++) bytes += g_retired[i].cap;
    const u64 keep = 2 * g_ar_want > ARENA_KEEP ? 2 * g_ar_want : ARENA_KEEP;
    while (g_nretired > 1 && (bytes > keep || g_nretired == 8)) {
        bytes -= g_retired[0].cap;
        retired_drop(0);
    }
    for (int i = 0; i < g_nretired - 1;)
        if (g_retired[i].frame + ARENA_IDLE <= vk_frame_id())
            retired_drop(i);
        else
            i++;
}
static void retired_add(VkBuffer b, DevMem m, u8* p, u64 cap, u64 frame) {
    if (g_nretired == 8) retired_drop(0); /* full: the oldest goes for good */
    g_retired[g_nretired++] = (typeof(g_retired[0])){b, m, p, cap, frame};
    retired_trim();
}
static void arena_retire(void) {
    if (!g_ar) return;
    retired_add(g_ar, g_ar_mem, g_ar_ptr, g_ar_cap, vk_frame_id());
    g_ar = VK_NULL_HANDLE;
}
/* the original bytes beside the arena, as big as it: batches put aside swap theirs with the current one's */
static int org_fit(void) {
    if (g_org_cap >= g_ar_cap) return 1;
    free(g_org);
    vk_ledger_heap(VK_OWN_ARENA, -(i64)g_org_cap);
    g_org = malloc(g_ar_cap);
    g_org_cap = g_org ? g_ar_cap : 0;
    vk_ledger_heap(VK_OWN_ARENA, (i64)g_org_cap);
    return g_org != NULL;
}
static int arena_fit(u64 need) {
    if (g_ar && g_ar_used <= g_ar_cap && need <= g_ar_cap - g_ar_used && g_ar_cap >= g_ar_want) return org_fit();
    vk_cmd(); /* frames older than VK_FRAMES are done once the current one has started */
    for (int i = 0; i < g_nretired; i++)
        if (g_retired[i].frame + VK_FRAMES <= vk_frame_id() && g_retired[i].cap >= need &&
            g_retired[i].cap >= g_ar_want) {
            if (g_ar) vk_defer_buffer(g_ar, g_ar_mem);
            g_ar = g_retired[i].b;
            g_ar_mem = g_retired[i].m;
            g_ar_ptr = g_retired[i].p;
            g_ar_cap = g_retired[i].cap;
            g_retired[i] = g_retired[--g_nretired];
            return org_fit();
        }
    if (g_ar) vk_defer_buffer(g_ar, g_ar_mem); /* draws may still read it */
    u64 cap = g_ar_want;
    while (cap < need) cap *= 2;
    /* no allocation is bigger than the driver gives (memory.c): an arena that holds the dispatch within that, not the
       next power of two, which found no memory */
    if (cap > g_vk.alloc_cap && need <= g_vk.alloc_cap) cap = g_vk.alloc_cap;
    u32 fam[2] = {g_vk.gfx_family, g_vk.compute_family};
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                              .size = cap,
                              .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                       VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                       VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT, /* an indirect dispatch's grid */
                              /* both queues use it, one at a time, without ownership transfers */
                              .sharingMode = fam[0] != fam[1] ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
                              .queueFamilyIndexCount = fam[0] != fam[1] ? 2 : 0,
                              .pQueueFamilyIndices = fam};
    DevMemWant aci = {.at = DM_CACHED, .mapped = 1};
    DevMemInfo info;
    g_ar = VK_NULL_HANDLE;
    g_ar_cap = 0;
    /* one the driver has no memory for in one allocation, though the heap has: again within what it gives, while
       that holds the dispatch (memory.c) */
    VkResult made;
    while ((made = vk_buffer_create(&bci, &aci, &g_ar, &g_ar_mem, &info)) != VK_SUCCESS) {
        if (!vk_alloc_cap_lower(cap) || need > g_vk.alloc_cap) {
            VK_OK(made); /* said, with what holds the memory */
            g_ar = VK_NULL_HANDLE;
            return 0;
        }
        bci.size = cap = g_vk.alloc_cap;
    }
    vk_mem_track(g_ar_mem, VK_OWN_ARENA);
    g_ar_ptr = info.ptr;
    g_ar_cap = cap;
    return org_fit();
}
static u64 arena_alloc(u64 size) {
    u64 al = vk_stage_align(), at = (g_ar_used + al - 1) & ~(al - 1);
    /* the dispatch's space check made room for every binding (vk_dispatch's need): one past the arena would be
       written over other memory */
    if (at + size > g_ar_cap)
        fatal("vulkan: a compute dispatch's binding of %llu bytes at %llu passes the arena's %llu bytes",
              (unsigned long long)size, (unsigned long long)at, (unsigned long long)g_ar_cap);
    g_ar_used = at + size;
    return at;
}
/* dispatches whose bindings took more of the arena than their space check counted (vk_cs_arena_short) */
static u64 g_cs_arena_short;
u64 vk_cs_arena_short(void) { return g_cs_arena_short; }

/* The storage buffers that hold the shared memory of programs that ask for more than the device gives
   (ShaderInfo.shared_spill), a dispatch's blocks' parts one after another: one for the dispatches recorded on the
   graphics queue's command buffer and one for the compute batch's, so the two queues never share one, each grown to the
   most a dispatch of its queue needed */
static struct {
    VkBuffer b;
    DevMem m;
    u64 cap;
} g_spill[2];

static void cs_land(void);
/* The buffer for a dispatch of the grid's blocks, each its program's shared_size in words, on queue gfx: 0 when it
   can't have one, an indirect dispatch's grid being the GPU's alone, or more than an allocation may be. A bigger one
   replaces the old once the work that may use it is done: the compute batch landed, the frames through
   vk_defer_buffer */
static int cs_spill(const CsPipe* p, int indirect, u32 gx, u32 gy, u32 gz, int gfx, VkDescriptorBufferInfo* out) {
    u64 block = ((u64)p->si.shared_size + 3) & ~3ull, need = (u64)gx * gy * gz * block;
    if (indirect) {
        LOG_LIMIT(4,
                  "vulkan: compute %016llx's shared memory is a storage buffer's, which an indirect dispatch can't "
                  "size (its grid is the GPU's): skipped\n",
                  (unsigned long long)p->key);
        return 0;
    }
    /* the descriptor's range is all of it: no more than the device binds as one storage buffer, nor allocates */
    u64 range = g_vk.props.limits.maxStorageBufferRange, most = range < g_vk.alloc_cap ? range : g_vk.alloc_cap;
    if (need > most) {
        LOG_LIMIT(4,
                  "vulkan: compute %016llx's shared memory for %ux%ux%u blocks of %llu bytes is %llu bytes, past the "
                  "%llu a storage buffer may be (maxStorageBufferRange %llu, an allocation %llu): skipped\n",
                  (unsigned long long)p->key, gx, gy, gz, (unsigned long long)block, (unsigned long long)need,
                  (unsigned long long)most, (unsigned long long)range, (unsigned long long)g_vk.alloc_cap);
        return 0;
    }
    if (need > g_spill[gfx].cap) {
        if (g_spill[gfx].b) {
            if (!gfx) cs_land(); /* the batch's dispatches that use it */
            vk_defer_buffer(g_spill[gfx].b, g_spill[gfx].m);
            g_spill[gfx].b = VK_NULL_HANDLE;
            g_spill[gfx].cap = 0;
        }
        u64 cap = 1ull << 20;
        while (cap < need) cap *= 2;
        if (cap > g_vk.alloc_cap) cap = need;
        u32 fam[2] = {g_vk.gfx_family, g_vk.compute_family};
        VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                  .size = cap,
                                  .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                  .sharingMode =
                                      fam[0] != fam[1] ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
                                  .queueFamilyIndexCount = fam[0] != fam[1] ? 2 : 0,
                                  .pQueueFamilyIndices = fam};
        DevMemWant aci = {.at = DM_DEVICE};
        if (!VK_OK(vk_buffer_create(&bci, &aci, &g_spill[gfx].b, &g_spill[gfx].m, NULL))) {
            g_spill[gfx].b = VK_NULL_HANDLE;
            LOG_LIMIT(
                4, "vulkan: no memory for %llu bytes of shared memory in a storage buffer: compute %016llx skipped\n",
                (unsigned long long)cap, (unsigned long long)p->key);
            return 0;
        }
        vk_mem_track(g_spill[gfx].m, VK_OWN_ARENA);
        g_spill[gfx].cap = cap;
    }
    *out = (VkDescriptorBufferInfo){g_spill[gfx].b, 0, need};
    return 1;
}

static GpOp g_op[VK_GP_OPS];
static GpOps g_ops = {.op = g_op, .cap = VK_GP_OPS, .queries = VK_GP_QUERIES};
/* a graphics timeline value the next batch waits for (vk_compute_after_gfx), 0 none */
static u64 g_after_gfx;
u64 vk_compute_submitted(void) { return g_vk_csem ? atomic_load_explicit(&g_cval, memory_order_relaxed) : 0; }
void vk_compute_after_gfx(u64 value) {
    if (value > g_after_gfx) g_after_gfx = value;
}
/* submits the batch without waiting; it signals g_vk_csem with the next value. A batch after a defrag's move of what
   its dispatches may read in place (vk_compute_after_gfx) waits for the graphics submission that copied it back */
static void cs_submit(void) {
    if (!g_recording) return;
    vk_devmem_flush(g_ar_mem, 0, VK_WHOLE_SIZE); /* the arena may not be host coherent */
    vk_gpuprof_compute_submit(&g_ops, g_ccb);
    VK_OK(vkEndCommandBuffer(g_ccb));
    VkCommandBufferSubmitInfo c = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = g_ccb};
    VkSemaphoreSubmitInfo sig = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
                                 .semaphore = g_vk_csem,
                                 .value = atomic_fetch_add_explicit(&g_cval, 1, memory_order_relaxed) + 1,
                                 .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    const VkSemaphoreSubmitInfo after = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
                                         .semaphore = vk_gfx_timeline(),
                                         .value = g_after_gfx,
                                         .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
                        .waitSemaphoreInfoCount = g_after_gfx ? 1 : 0,
                        .pWaitSemaphoreInfos = &after,
                        .commandBufferInfoCount = 1,
                        .pCommandBufferInfos = &c,
                        .signalSemaphoreInfoCount = 1,
                        .pSignalSemaphoreInfos = &sig};
    g_after_gfx = 0;
    vk_rec_queue(g_vk.compute); /* after the graphics submissions before it, when the queue is theirs too */
    vk_wait_foreground();
    vk_queue_lock(g_vk.compute);
    VkResult r = vkQueueSubmit2(g_vk.compute, 1, &si, VK_NULL_HANDLE);
    vk_queue_unlock(g_vk.compute);
    if (r == VK_ERROR_DEVICE_LOST) {
        vk_ck_report();
        fatal("vulkan: the GPU device was lost (driver reset or crash)");
    }
    g_recording = 0;
    g_inflight = 1;
    if (!VK_OK(r)) { /* never signaled by the GPU: the host signals it, so waits for it end */
        VkSemaphoreSignalInfo ss = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
                                    .semaphore = g_vk_csem,
                                    .value = atomic_load_explicit(&g_cval, memory_order_relaxed)};
        VK_OK(vkSignalSemaphore(g_vk.dev, &ss));
    }
}
/* The waits the compute thread makes, each with its own plot. A plot's name carries its one unit: milliseconds per
   wait, so a reader cannot take one for a total over a present */
enum { CS_WAIT_PENDING, CS_WAIT_LAND, CS_WAIT_GAME, CS_WAIT_N };
static const char* const cs_wait_plot[CS_WAIT_N] = {
    "vk pipe compute wait pending ms per wait",
    "vk pipe compute wait land ms per wait",
    "vk pipe compute wait game ms per wait",
};
/* why: the short reason from the caller. kind: the wait's plot kind */
static void cs_wait(u64 value, [[maybe_unused]] const char* why, int kind) {
    u64 t0 = plat_ns();
    SNX_ZONE_C(z, "vk compute wait", 0xb05252);
    SNX_ZONE_TEXT(z, "kind %u: %s, gate %llu", (unsigned)kind, why, (unsigned long long)value);
    SNX_ZONE_VALUE(z, value);
    gpu_wait_note("a compute batch", value);
    vk_wait_semaphore(g_vk_csem, value);
    gpu_wait_note(NULL, 0);
    u64 ns = plat_ns() - t0;
    atomic_fetch_add_explicit(&g_vk_cs_wait_ns, ns, memory_order_relaxed);
    SNX_PLOT(cs_wait_plot[kind], (double)ns / 1e6);
}
/* the arena's results into guest memory, after its batch is done: of a logged one the bytes its dispatch wrote, each
   of them and no other, its reference to the log dropped then; of another, the bytes that changed */
static VkRun* g_runs;
static u32 g_nruns, g_capruns;
static void run_add(void* user, u32 from, u32 to) {
    (void)user;
    if (g_nruns == g_capruns) {
        u32 cap = g_capruns ? g_capruns * 2 : 256;
        VkRun* grown = realloc(g_runs, (size_t)cap * sizeof *grown);
        if (!grown) fatal("Out of memory landing a compute result");
        g_runs = grown;
        g_capruns = cap;
    }
    g_runs[g_nruns++] = (VkRun){from, to};
}
static void cs_write_back(DevMem mem, const u8* ar, const u8* org, const CsOut* out, int nout) {
    vk_devmem_invalidate(mem, 0, VK_WHOLE_SIZE);
    for (int i = 0; i < nout; i++) {
        if (!out[i].log) {
            vk_write_changed(out[i].addr, ar + out[i].off, org + out[i].off, out[i].size);
            continue;
        }
        g_nruns = 0;
        vk_wlog_runs(out[i].log, out[i].part, out[i].size, run_add, NULL);
        vk_write_runs(out[i].addr, ar + out[i].off, g_runs, g_nruns, out[i].wseen);
        vk_wlog_unref(out[i].log);
    }
}
/* an arena whose batch has landed: draws that read it may still run (gfx), so it waits for their frame like the
   arenas draws read; one they didn't read is free now */
static void cs_arena_done(VkBuffer b, DevMem m, u8* p, u64 cap, int gfx) {
    retired_add(b, m, p, cap, gfx || vk_frame_id() < VK_FRAMES ? vk_frame_id() : vk_frame_id() - VK_FRAMES);
}
static void cs_any_update(void) {
    int any = g_nout > 0;
    for (u32 i = g_ptail; i != g_phead && !any; i++) any = g_pend[i % CS_PENDING].nout > 0;
    atomic_store_explicit(&g_cs_any, any, memory_order_relaxed);
    if (!any && !pend_empty(&g_pages)) /* a result lost pages through other mappings than it gained them through */
        WARN_LIMIT(1, "vulkan: compute results landed, but their guest pages are still counted\n");
}
/* the oldest batch put aside lands: it is done once g_vk_csem reaches its value */
static void cs_land_oldest(void) {
    CsBatch* b = &g_pend[g_ptail % CS_PENDING];
    int was = g_landing;
    cs_wait(b->cval, "the oldest pending batch has to land", CS_WAIT_PENDING);
    g_landing = 1;
    vk_gpuprof_compute_land(&b->ops);
    cs_write_back(b->ar_mem, b->ar_ptr, b->org, b->out, b->nout);
    logs_unref(b->logs, &b->nlogs);
    g_landing = was;
    outs_pages(b->out, b->nout, -1);
    vkResetDescriptorPool(g_vk.dev, b->dpool, 0);
    cs_arena_done(b->ar, b->ar_mem, b->ar_ptr, b->ar_cap, b->gfx);
    b->ar = VK_NULL_HANDLE;
    b->nout = 0;
    g_ptail++;
    g_vk_cs_batches++;
    cs_any_update();
}
/* submits the current batch and puts it aside to land later; the next batch records into the slot's command buffer
   and pool and a fresh arena */
static void cs_put_aside(void) {
    CsBatch* b;
    VkCommandBuffer cb;
    VkDescriptorPool dp;
    u8* org;
    u64 org_cap;
    VkQueryPool qp;
    if (!g_recording) return;
    SNX_ZONE(z, "vk compute put aside");
    cs_submit();
    if (g_phead - g_ptail == CS_PENDING) cs_land_oldest();
    b = &g_pend[g_phead % CS_PENDING];
    if (!b->cb) { /* first use of the slot: its own command buffer and pool for the batch that follows */
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                          .commandPool = g_cpool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                          .commandBufferCount = 1};
        VK_OK(vkAllocateCommandBuffers(g_vk.dev, &ai, &b->cb));
        b->ops.op = b->op;
        b->ops.cap = VK_GP_OPS;
        b->ops.queries = VK_GP_QUERIES;
        b->dpool = vk_desc_pool_new(0);
    }
    cb = b->cb;
    dp = b->dpool;
    org = b->org;
    org_cap = b->org_cap;
    qp = b->ops.pool;
    b->cb = g_ccb;
    b->dpool = g_dpool;
    b->ar = g_ar;
    b->ar_mem = g_ar_mem;
    b->ar_ptr = g_ar_ptr;
    b->ar_cap = g_ar_cap;
    b->org = g_org;
    b->org_cap = g_org_cap;
    b->cval = atomic_load_explicit(&g_cval, memory_order_relaxed);
    b->gfx = g_ar_gfx;
    /* its pool outlives the reset the next batch records */
    b->ops.pool = g_ops.pool;
    b->ops.used = g_ops.used;
    b->ops.nop = g_ops.nop;
    b->ops.span0 = g_ops.span0;
    b->ops.span1 = g_ops.span1;
    b->ops.span_ep = g_ops.span_ep;
    memcpy(b->op, g_op, (size_t)g_ops.nop * sizeof g_op[0]);
    g_ops.pool = qp;
    memcpy(b->out, g_out, (size_t)g_nout * sizeof g_out[0]);
    b->nout = g_nout;
    { /* the logs' references swap lists too: the batch's, empty since it landed, is the next one's */
        VkWriteLog** l = b->logs;
        u32 cap = b->caplogs;
        b->logs = g_logs;
        b->nlogs = g_nlogs;
        b->caplogs = g_caplogs;
        g_logs = l;
        g_nlogs = 0;
        g_caplogs = cap;
    }
    g_phead++;
    g_ccb = cb;
    g_dpool = dp;
    g_org = org;
    g_org_cap = org_cap;
    g_ar = VK_NULL_HANDLE; /* arena_fit gives the next batch one */
    g_ar_cap = g_ar_used = 0;
    g_nout = 0;
    g_ar_gfx = 0;
    g_inflight = 0;
    cs_any_update();
}
/* every batch lands, the current one submitted and waited for */
static void cs_land(void) {
    if (g_landing) return;
    SNX_ZONE(z, "vk compute land");
    while (g_ptail != g_phead) cs_land_oldest();
    if (!g_recording && !g_inflight) return;
    g_landing = 1;
    cs_submit();
    cs_wait(atomic_load_explicit(&g_cval, memory_order_relaxed), "landing the current batch", CS_WAIT_LAND);
    g_inflight = 0;
    vk_gpuprof_compute_land(&g_ops);
    cs_write_back(g_ar_mem, g_ar_ptr, g_org, g_out, g_nout);
    logs_unref(g_logs, &g_nlogs);
    outs_pages(g_out, g_nout, -1);
    /* only now: until the results are in memory, readers on other threads wait for this landing in
       vk_compute_mem_need */
    g_nout = 0;
    g_ar_used = 0;
    vkResetDescriptorPool(g_vk.dev, g_dpool, 0);
    if (g_ar_gfx) { /* draws read this arena: it waits until their frame is done, the next batch gets another */
        arena_retire();
        g_ar_gfx = 0;
    }
    g_vk_cs_batches++;
    g_landing = 0;
    cs_any_update();
}

/* The windows a dispatch binds for a pointer table in constant buffer bank (SH_GBUF_TABLE), base[w] and len[w] for
   each of windows: the bank's 64-bit words that map are its pointers, and so are the 64-bit words at the cells
   (ShaderInfo.table_cells, bit k: the 8 bytes at 8 * k) of the memory each of them points to, which the program loads
   pointers from. vk_pointer_windows makes the windows: copy_runs reads what isn't mapped between two runs it joined as
   zero. One game's culling programs keep 20 pointers in cbuf 4, in 11 runs over two stretches of about 2 MiB, and one
   of them has 9 buffer slots left for them. Four of those pointers are to records whose first 8 bytes point to the
   instances of a kind of plant, which the program reads through them */
static int u64_order(const void* a, const void* b) {
    u64 x = *(const u64*)a, y = *(const u64*)b;
    return x < y ? -1 : x > y;
}
static int table_pointer(u64 x) { return x && !(x & 3) && !(x >> 40); } /* the GPU's addresses have 40 bits */
typedef struct {
    u64 from, to;
    u32 parent, lo, hi; /* the group it is in (run_root), and a group's first and last runs */
} PtrRun;
typedef struct {
    u64 gap;
    u32 k;
} RunGap;
static int gap_order(const void* a, const void* b) {
    const RunGap *x = a, *y = b;
    return x->gap < y->gap ? -1 : x->gap > y->gap ? 1 : (x->k > y->k) - (x->k < y->k);
}
static u32 run_root(PtrRun* r, u32 k) {
    while (r[k].parent != k) k = r[k].parent = r[r[k].parent].parent;
    return k;
}
/* the runs and gaps of vk_pointer_windows, kept from call to call: its callers (a dispatch's and a draw's binding)
   hold vk_lock */
static void* g_ptr_scratch;
static size_t g_ptr_scratch_size;
u32 vk_pointer_windows(u64* v, u32 n, u32 windows, u32 reach, int whole, u64* base, u32* len) {
    u32 runs = 0, m = 0;
    for (u32 w = 0; w < windows; w++) base[w] = 0, len[w] = 16;
    for (u32 i = 0; i < n; i++)
        if (table_pointer(v[i])) v[m++] = v[i];
    if (!m) return 0;
    qsort(v, m, sizeof *v, u64_order);
    size_t need = (size_t)m * (sizeof(PtrRun) + sizeof(RunGap));
    if (need > g_ptr_scratch_size) {
        void* grown = realloc(g_ptr_scratch, need);
        if (!grown) return m;
        g_ptr_scratch = grown;
        g_ptr_scratch_size = need;
    }
    PtrRun* r = g_ptr_scratch;
    RunGap* gaps = (RunGap*)(r + m);
    reach = (reach + 3) & ~3u;
    for (u32 i = 0; i < m;) {
        u64 cpu = 0, run = gmmu_run(v[i], 16u << 20, &cpu) & ~3ull;
        if (!run) { /* no memory there: a word that is no pointer */
            i++;
            continue;
        }
        u64 end = v[i] + run;
        PtrRun* at = &r[runs];
        *at = (PtrRun){v[i], reach && reach < run ? v[i] + reach : end, runs, runs, runs};
        runs++;
        for (; i < m && v[i] < at->to; i++)
            if (reach && v[i] + reach > at->to) at->to = v[i] + reach < end ? v[i] + reach : end;
    }
    /* the closest runs joined first, as one window of at most 16 MiB (with whole, only over mapped memory), until
       they fit: each run a group, joined to its neighbour across the smallest gaps */
    u32 groups = runs;
    for (u32 k = 0; k + 1 < runs; k++) gaps[k] = (RunGap){r[k + 1].from - r[k].to, k};
    qsort(gaps, runs ? runs - 1 : 0, sizeof *gaps, gap_order);
    for (u32 g = 0; g + 1 < runs && groups > windows; g++) {
        u32 k = gaps[g].k, a = run_root(r, k), b = run_root(r, k + 1);
        u64 cpu = 0, span = r[r[b].hi].to - r[r[a].lo].from;
        if (span > (16u << 20) || (whole && gaps[g].gap && gmmu_run(r[k].to, gaps[g].gap, &cpu) < gaps[g].gap))
            continue;
        r[b].parent = a;
        r[a].hi = r[b].hi;
        groups--;
    }
    u32 w = 0;
    for (u32 k = 0; k < runs; k++) {
        u32 root = run_root(r, k);
        if (r[root].lo != k) continue; /* inside a group: its first run stands for it */
        if (w < windows) {
            base[w] = r[k].from;
            len[w] = (u32)(r[r[root].hi].to - r[k].from);
        }
        w++;
    }
    return groups > windows ? runs : 0;
}
static void table_windows(u32 bank, u32 cells, u32 windows, u64* base, u32* len) {
    u64 v[512];
    u32 n = 0, unused;
    for (u32 w = 0; w < windows; w++) base[w] = 0, len[w] = 16;
    if (bank >= QMD_NUM_CONST_BUFFERS) return;
    /* a bank a pending write in place covers isn't in g_cb yet (g_cb_later): the windows are made of its words, so it
       is read now, after the write, or they would be the table an earlier dispatch left there */
    cs_cb_read(bank, 0, &unused);
    for (u32 o = 0; o + 8 <= g_cbn[bank] && n < 512; o += 8) {
        u64 x = snx_ld_le32(g_cb[bank] + o) | (u64)snx_ld_le32(g_cb[bank] + o + 4) << 32;
        if (table_pointer(x)) v[n++] = x;
    }
    /* the pointers at the cells of what the bank's words point to, read as the program would: results pending there
       land first */
    for (u32 i = 0, words = n; cells && i < words; i++)
        for (u32 k = 0; k < 32 && n < 512; k++) {
            u32 q[2];
            u64 cpu = 0;
            if (!(cells >> k & 1) || gmmu_run(v[i] + 8 * k, 8, &cpu) < 8) continue;
            gmem_read(v[i] + 8 * k, q, 8);
            u64 x = snx_le32(q[0]) | (u64)snx_le32(q[1]) << 32;
            if (table_pointer(x)) v[n++] = x;
        }
    u32 runs = vk_pointer_windows(v, n, windows, 0, 0, base, len);
    if (runs)
        LOG_LIMIT(1,
                  "vulkan: a compute program's pointer table in constant buffer %u has %u runs of mapped memory "
                  "that its %u windows can't hold: the pointers in the others read 0\n",
                  bank, runs, windows);
}
/* A descriptor can fail after its inputs were copied into the arena. No command references those inputs yet. */
static void cs_abandon_binding(u8* originals[8]) {
    vk_buf_writable_abort(); /* a deferred dispatch's outputs, not recorded */
    for (int i = 0; i < 8; i++) free(originals[i]);
    if (g_recording || g_inflight) return;
    g_ar_used = 0;
    vkResetDescriptorPool(g_vk.dev, g_dpool, 0);
}
/* a draw reads [gva, gva + len), which one pending result covers: it reads it from the batch's arena, after the
   batch. Any other overlap lands the results now, so the caller's caches see them in memory */
int vk_compute_gpu_src(u64 gva, u64 len, VkBuffer* buf, u64* off) {
    u32 k;
    if (!atomic_load_explicit(&g_cs_any, memory_order_relaxed) || g_landing || !pend_hit(&g_pages, gva, len)) return 0;
    for (int i = 0; i < g_nout; i++) {
        CsOut* o = &g_out[i];
        if (gva >= o->addr + o->size || o->addr >= gva + len) {
            if (vk_backing_overlap(gva, len, o->addr, o->size))
                cs_land();
            else
                continue;
            return 0;
        }
        /* partly covered, or at an offset that suits no use of it (index, storage and uniform buffers): it lands */
        if (gva < o->addr || gva + len > o->addr + o->size || ((o->off + (gva - o->addr)) & (vk_stage_align() - 1))) {
            cs_land();
            return 0;
        }
        g_ar_gfx = 1;
        cs_put_aside();
        o = &g_pend[(g_phead - 1) % CS_PENDING].out[i];
        g_vk_cs_wait_value = atomic_load_explicit(&g_cval, memory_order_relaxed);
        *buf = g_pend[(g_phead - 1) % CS_PENDING].ar;
        *off = o->off + (gva - o->addr);
        return 1;
    }
    for (k = g_ptail; k != g_phead; k++) {
        CsBatch* b = &g_pend[k % CS_PENDING];
        for (int i = 0; i < b->nout; i++) {
            CsOut* o = &b->out[i];
            if (gva >= o->addr + o->size || o->addr >= gva + len) {
                if (vk_backing_overlap(gva, len, o->addr, o->size))
                    cs_land();
                else
                    continue;
                return 0;
            }
            if (gva < o->addr || gva + len > o->addr + o->size ||
                ((o->off + (gva - o->addr)) & (vk_stage_align() - 1))) {
                cs_land();
                return 0;
            }
            b->gfx = 1;
            if (g_vk_cs_wait_value < b->cval) g_vk_cs_wait_value = b->cval;
            *buf = b->ar;
            *off = o->off + (gva - o->addr);
            return 1;
        }
    }
    return 0;
}
void vk_compute_land(void) {
    vk_lock();
    cs_land();
    vk_unlock();
}
u64 vk_compute_put_aside(void) {
    u64 gate = 0;
    vk_lock();
    if (g_nout) cs_put_aside();
    if (g_ptail != g_phead) gate = g_pend[(g_phead - 1) % CS_PENDING].cval;
    vk_unlock();
    return gate;
}
void vk_compute_wait(u64 value) {
    if (value) cs_wait(value, "the game asked for a compute result", CS_WAIT_GAME);
}
u64 vk_compute_number(void) { return atomic_load_explicit(&g_cval, memory_order_relaxed) + (g_recording ? 1 : 0); }
void vk_compute_progress(u64* submitted, u64* done) {
    *submitted = atomic_load_explicit(&g_cval, memory_order_relaxed);
    *done = 0;
    if (g_vk_csem) VK_OK(vkGetSemaphoreCounterValue(g_vk.dev, g_vk_csem, done));
}
void vk_compute_land_through(u64 value) {
    vk_lock();
    while (g_ptail != g_phead && g_pend[g_ptail % CS_PENDING].cval <= value) cs_land_oldest();
    vk_unlock();
}
/* the front end writes guest memory (size > 0) or reaches a point the game can observe (size 0) */
void vk_compute_before_write(u64 gva, u64 size) {
    if (!size)
        vk_compute_land();
    else if (atomic_load_explicit(&g_cs_any, memory_order_relaxed))
        vk_compute_mem_need(gva, size);
}
/* a read of guest memory: results for it have to be there first. Called from any thread that reads guest memory while
   g_cs_any is set: the pending results are looked at under vk_lock, which recording and landing them hold, so a
   reader waits for a landing in progress on another thread. The landing thread itself passes (g_landing). A result of
   a batch put aside lands that batch and those before it */
static void cs_mem_need(u64 a, u64 n) {
    u32 k, last = g_ptail;
    int found = 0;
    if (!g_landing) {
        for (k = g_ptail; k != g_phead; k++) {
            const CsBatch* b = &g_pend[k % CS_PENDING];
            for (int i = 0; i < b->nout && !(found && last == k + 1); i++)
                if (vk_backing_overlap(a, n, b->out[i].addr, b->out[i].size)) {
                    found = 1;
                    last = k + 1;
                }
        }
        while (found && g_ptail != last) cs_land_oldest();
        for (int i = 0; i < g_nout; i++)
            if (vk_backing_overlap(a, n, g_out[i].addr, g_out[i].size)) {
                cs_land();
                break;
            }
    }
}
void vk_compute_mem_need(u64 a, u64 n) {
    vk_lock();
    if (pend_hit(&g_pages, a, n)) cs_mem_need(a, n);
    vk_unlock();
}
u64 vk_compute_adds(void) { return atomic_load_explicit(&g_pages.adds, memory_order_relaxed); }
/* vk_compute_pending for a caller under vk_lock, or under the renderer thread's hold that it borrows (prep.c) */
int vk_compute_pending_held(u64 a, u64 n) { return pend_hit(&g_pages, a, n); }
int vk_compute_pending(u64 a, u64 n) {
    int hit;
    vk_lock();
    hit = pend_hit(&g_pages, a, n);
    vk_unlock();
    return hit;
}
/* the GMMU is about to change [a, a + n): every result there lands with the mappings it covered its pages through,
   including one that overlaps it only on GPU pages that weren't mapped, which covered no page */
void vk_compute_mem_need_map(u64 a, u64 n) {
    vk_lock();
    cs_mem_need(a, n);
    vk_unlock();
}

/* the pipeline of a program (80 zero bytes, then the code), by its code and launch parameters, and by the constant
   buffer words its translation read */
/* A program is translated for the numeric types of its sampled and storage images. Image masks select float,
   unsigned or signed stores independently of the graphics stage's parameters. Atomics retain R32ui declarations. */
typedef struct {
    u64 tex_int, tex_sint, tex_rect;
    u32 image, image_sint;
    u8 query[SH_MAXTEX]; /* the dimension of each texture only a TXQ names (ShaderInfo.tex_query_hint) */
    u64 tex_dc; /* color textures sampled with a depth compare, and their functions (ShaderInfo.tex_dc_color_*) */
    u32 tex_dc_funcs;
    u64 tex_minmax, tex_minmax_max; /* min/max reductions the program takes (ShaderInfo.tex_minmax_*) */
} CsKey;
static CsPipe g_cs_alloc_failed = {.failed = 1}; /* out of memory: not cached, retried */
/* the key of a program (code, its window as cs_read_code makes it), its launch parameters and its variant, its BRX
   tables read through read; *blen: the bytes of the window the program takes */
static u64 cs_key(const u8* code, u32 flow_base, u32 lx, u32 ly, u32 lz, u32 shm, const CsKey* k, VkCbReader read,
                  u32* blen) {
    u64 key = vk_shader_hash(code, CS_WINDOW, blen, read) ^ ((u64)lx << 40) ^ ((u64)ly << 48) ^ ((u64)lz << 56) ^
              ((u64)shm << 20) ^ ((u64)k->image << 32) ^ (u64)k->tex_int * 0x9E3779B97F4A7C15ull ^
              (u64)k->tex_sint * 0xC2B2AE3D27D4EB4Full ^ (u64)k->image_sint * 0xA24BAED4963EE407ull ^
              (u64)k->tex_rect * 0x165667B19E3779F9ull ^ (u64)k->tex_dc * 0x27D4EB2F165667C5ull ^
              (u64)k->tex_dc_funcs * 0x94D049BB133111EBull ^ k->tex_minmax * 0xFF51AFD7ED558CCDull ^
              k->tex_minmax_max * 0xC4CEB9FE1A85EC53ull;
    if (shader_absolute_flow(code, CS_WINDOW)) key ^= (u64)flow_base * 0xD6E8FEB86659FD93ull;
    for (u32 q = 0; q < SH_MAXTEX; q++) key ^= (u64)k->query[q] * (0x9E3779B97F4A7C15ull + 2 * q + 1) << (q & 15);
    return key;
}
static CsPipe* cs_make(const u8* code, u32 blen, u64 key, u32 flow_base, u32 lx, u32 ly, u32 lz, u32 shm, CsKey k,
                       VkCbReader read);
static int cs_replay_read(u32 idx, u32 off, u32* out);
/* Whether a translation reads other lanes: a GroupNonUniform capability (61 to 68), or CooperativeMatrixKHR (6022:
   sm86_translate.c's hmma_coop, whose 16x16 matrices take a subgroup of 32 lanes), among those the module starts
   with. Its lanes are a warp's 32, which the translation finds as its own 32 of a subgroup of 32 or 64; in a
   subgroup of 64 a lane's read of another is a full-wave permute, which RADV makes of two LDS permutes, a permlane64
   and a save and restore of exec for each (GFX10 to 11.5), where a subgroup of 32 takes one. One game's video
   upscaler, whose matrix multiplies (HMMA) gather 16 words a lane each, has blocks of 32x2 and 32x4 that RADV ran in
   wave64 */
static int cs_reads_lanes(const u32* spv, size_t words) {
    for (size_t at = 5; at < words;) {
        u32 width = spv[at] >> 16;
        if (!width || at + width > words || (spv[at] & 0xffffu) != SPV_OP_CAPABILITY)
            break; /* past the OpCapability ones */
        if (width == 2 && ((spv[at + 1] >= SPV_CAPABILITY_GROUP_NON_UNIFORM &&
                            spv[at + 1] <= SPV_CAPABILITY_GROUP_NON_UNIFORM_QUAD) ||
                           spv[at + 1] == SPV_CAPABILITY_COOPERATIVE_MATRIX_KHR))
            return 1;
        at += width;
    }
    return 0;
}
/* whether a translation has shared memory: an OpVariable (59) of the Workgroup storage class (4), which the
   translation declares when the program addresses shared memory (sm86_translate.c's shared_var) */
static int cs_uses_shared(const u32* spv, size_t words) {
    for (size_t at = 5; at < words;) {
        u32 width = spv[at] >> 16;
        if (!width || at + width > words) break;
        if ((spv[at] & 0xffffu) == SPV_OP_VARIABLE && width >= 4 && spv[at + 3] == SPV_STORAGE_WORKGROUP) return 1;
        if ((spv[at] & 0xffffu) == SPV_OP_FUNCTION) break; /* OpFunction: the variables of the module come before */
        at += width;
    }
    return 0;
}
/* p, made from code (blen bytes of its window), kept in the pipeline file for the next run, which makes it before the
   game asks (vk_cs_pipe_load): the window's bytes the translation reads, with the words after them that a lookahead
   past its last instruction would read, as a graphics shader's source is kept (pipeline.c) */
static void cs_keep(const CsPipe* p, const u8* code, u32 blen, u32 flow_base, u32 lx, u32 ly, u32 lz, u32 shm,
                    const CsKey* k) {
    const u32 launch[5] = {lx, ly, lz, shm, flow_base};
    u32 n = ((blen + 7u) & ~7u) + 64u;
    if (n > CS_WINDOW) n = CS_WINDOW;
    vk_pf_cspipe(p->key, launch, &p->cbr, k, sizeof *k, code, n);
}
static CsPipe* cs_pipe(const u8* code, u32 flow_base, u32 lx, u32 ly, u32 lz, u32 shm, CsKey k) {
    u32 blen;
    u64 key = cs_key(code, flow_base, lx, ly, lz, shm, &k, cs_cb_read, &blen);
    CsPipe* p = g_csp[key & 255];
    while (p && (p->key != key || !vk_cb_reads_hold(&p->cbr, cs_cb_read))) p = p->next;
    if (p) return p;
    /* Made with vk_lock let go: the translation and the driver's compile need nothing it guards (the pipeline file's
       thread makes these with no hold, vk_cs_pipe_load). One took 235 ms in a racing game, and every thread that
       landed GPU results waited for it. The table, g_cb and the code window are the dispatching thread's alone. Not
       while a constant buffer is still to be read (g_cb_later): a read of it can land results */
    int paused = !g_cb_later && vk_lock_pause();
    p = cs_make(code, blen, key, flow_base, lx, ly, lz, shm, k, cs_cb_read);
    vk_lock_resume(paused);
    if (!p) return &g_cs_alloc_failed;
    p->next = g_csp[key & 255];
    g_csp[key & 255] = p;
    if (!p->failed) cs_keep(p, code, blen, flow_base, lx, ly, lz, shm, &k);
    return p;
}
/* the pipeline of a program, made but not in the table: NULL when out of memory */
static CsPipe* cs_make(const u8* code, u32 blen, u64 key, u32 flow_base, u32 lx, u32 ly, u32 lz, u32 shm, CsKey k,
                       VkCbReader read) {
    CsPipe* p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->key = key;
    p->si.flow_base = flow_base;
    p->si.cs_local[0] = lx;
    p->si.cs_local[1] = ly;
    p->si.cs_local[2] = lz;
    /* An Ounce program's shared memory is the size its control section declares (nvn_section.h's 0x64), as the
       console's driver puts it in the QMD, rounded up to the 256 bytes the console allocates in: an access past the
       declared size would still land in the block's own allocation there. The translation clamps an access past the
       array to its last word (sm86_translate.c's mem_ptr). One game's video upscaler declares 0x5460 bytes and
       addresses exactly that; with the 16 KiB a program without a size got before, its tiles folded onto that last
       word and raced there, and its frames came out as strips of other tiles' bytes. A program that declares 0 and
       still addresses shared memory gets the translation's 16 KiB, and a log line below says so */
    if (shm && g_shader_sm86) shm = (shm + 255u) & ~255u;
    p->si.shared_size = (int)shm;
    /* A block may ask for more shared memory than the device gives (48 KiB on the console, 32 KiB on Adreno 6xx to
       8xx, Bifrost's PanVK and lavapipe). The program then gets the device's size when no access of it can reach past
       that, and otherwise its shared memory goes to a storage buffer (ShaderInfo.shared_spill, cs_spill), a block's
       part at its place in the grid: an access past the array would read and write another word */
    u32 shared_max = g_vk.props.limits.maxComputeSharedMemorySize, shared, reach;
    if (shm > shared_max) {
        if (!shader_shared_fit(code, CS_WINDOW, p->si.cs_local, shm, shared_max, &shared, &reach)) {
            char upto[48];
            if (reach == SH_SHARED_ANY)
                snprintf(upto, sizeof upto, "an address it can't bound");
            else
                snprintf(upto, sizeof upto, "%u bytes", reach);
            LOG("vulkan: compute %016llx asks for %u bytes of shared memory, past this GPU's %u, and its accesses may "
                "reach %s: its shared memory is a storage buffer's, %u bytes for each block of a dispatch\n",
                (unsigned long long)key, shm, shared_max, upto, (shm + 3u) & ~3u);
            p->si.shared_spill = 1;
            p->shared_past = 1; /* a translation that can't spill it is skipped under that reason */
        } else {
            LOG("vulkan: compute %016llx asks for %u bytes of shared memory, past this GPU's %u; its accesses reach %u "
                "bytes at most, so it gets %u\n",
                (unsigned long long)key, shm, shared_max, reach, shared);
            p->si.shared_size = (int)shared;
        }
    }
    p->si.img_int_mask = k.image;
    p->si.img_sint_mask = k.image_sint;
    p->si.tex_int_mask = k.tex_int;
    p->si.tex_sint_mask = k.tex_sint;
    p->si.tex_rect_mask = k.tex_rect;
    p->si.tex_dc_color_mask = k.tex_dc;
    p->si.tex_dc_color_funcs = k.tex_dc_funcs;
    p->si.tex_minmax_mask = k.tex_minmax;
    p->si.tex_minmax_max = k.tex_minmax_max;
    memcpy(p->si.tex_query_hint, k.query, sizeof p->si.tex_query_hint);
    const char* corpus = vk_corpus_dir();
    if (corpus) shader_corpus_save(corpus, code, blen, CS_WINDOW, ST_CS, &p->si, key);
    size_t nw = 0;
    u32* spv = vk_translate_spirv(code, CS_WINDOW, ST_CS, &p->si, &nw, read, &p->cbr);
    if (!spv || p->si.unsupported) {
        p->failed = 1;
        LOG("vulkan: compute %016llx not translated: %s%s\n", (unsigned long long)key,
            p->si.first_unsupported[0] ? p->si.first_unsupported : "unsupported feature or shader",
            vk_lane_note((char[32]){0}, &p->si));
        return p;
    }
    /* not for a pipeline of an earlier run (vk_cs_pipe_load): one saved before the size was read has 0 in its key */
    if (!shm && g_shader_sm86 && read != cs_replay_read && cs_uses_shared(spv, nw))
        LOG_LIMIT(8,
                  "vulkan: compute %016llx declares no shared memory and addresses it: it gets the translation's 16 "
                  "KiB\n",
                  (unsigned long long)key);
    u32 image_slots = g_vk.props.limits.maxPerStageDescriptorStorageImages;
    if (image_slots > g_vk.props.limits.maxDescriptorSetStorageImages)
        image_slots = g_vk.props.limits.maxDescriptorSetStorageImages;
    /* compared unsigned: a driver with no limit reports 0xFFFFFFFF, which as an int is -1 and refused every program */
    if ((u32)p->si.nimg > image_slots) {
        LOG_LIMIT(4, "vulkan: compute image count exceeds this GPU's descriptor limit (skipped)\n");
        free(spv);
        p->failed = 1;
        return p;
    }
    /* subgroups of 32 for one that reads other lanes (cs_reads_lanes), whole where the block's x is whole subgroups (as
       Vulkan asks of the flag) */
    int warp = g_vk.has_cs_warp32 && cs_reads_lanes(spv, nw);
    /* the crash report's note while the driver compiles it (plat_thread_note) */
    plat_thread_note("making the compute pipeline %016llx (%zu KB of SPIR-V, a block of %ux%ux%u, %u bytes of shared "
                     "memory)",
                     (unsigned long long)key, nw / 256, lx, ly, lz, (unsigned)p->si.shared_size);
    if (!VK_OK(snx_vk_compute_pipeline_flags(g_vk.dev, vk_pipeline_cache(), g_vk.cs_playout, spv, (size_t)nw * 4,
                                             warp ? 32 : 0, warp && lx % 32 == 0, vk_pipeline_stats_flags(), &p->p)))
        p->failed = 1;
    else
        vk_pipeline_stats_write_compute(p->p, key);
    plat_thread_note_clear();
    free(spv);
    /* as a draw's program says it (pipeline.c): the textures a compute program samples as none */
    if (!p->failed && p->si.memh_none)
        LOG_LIMIT(64, "vulkan: compute %016llx samples %u texture%s as none, whose handles no dispatch gives (%s)\n",
                  (unsigned long long)key, p->si.memh_none, p->si.memh_none == 1 ? "" : "s", p->si.memh_why);
    if (!p->failed && p->si.flow_why[0])
        LOG_LIMIT(64, "vulkan: compute %016llx runs its control flow in a dispatch loop: %s\n", (unsigned long long)key,
                  p->si.flow_why);
    if (!p->failed)
        LOG_LIMIT(12, "vulkan: compute %016llx ready: block %ux%ux%u, %d global buffers, %d textures, %d images\n",
                  (unsigned long long)key, lx, ly, lz, p->si.ngbuf, p->si.ntex, p->si.nimg);
    return p;
}

/* a pipeline that isn't in the table, gone */
static void cs_free(CsPipe* p) {
    if (p->p) vkDestroyPipeline(g_vk.dev, p->p, NULL);
    free(p->cbr.r);
    free(p);
}
static int cs_reads_same(const VkCbReads* a, const VkCbReads* b);
/* the compute pipelines of the pipeline file, made on its reading thread (vk_cs_pipe_load) */
static struct {
    PMutex lock;             /* list's */
    CsPipe* list;            /* made, for the next dispatch to put in the table (cs_take_loaded) */
    _Atomic int any;         /* list holds one: read by every dispatch without the lock, written rarely */
    const VkCbReads* replay; /* the reads of the one being made, which translating it again answers from */
} g_cs_load = {.lock = PMUTEX_INIT};
/* vk_lock held: the loaded pipelines in the table, but those a dispatch made meanwhile (a game started without waiting
   for the shaders) */
static void cs_take_loaded(void) {
    if (!atomic_load_explicit(&g_cs_load.any, memory_order_acquire)) return;
    pm_lock(&g_cs_load.lock);
    CsPipe* list = g_cs_load.list;
    g_cs_load.list = NULL;
    atomic_store_explicit(&g_cs_load.any, 0, memory_order_relaxed);
    pm_unlock(&g_cs_load.lock);
    while (list) {
        CsPipe *p = list, *q;
        list = p->next;
        for (q = g_csp[p->key & 255]; q && (q->key != p->key || !cs_reads_same(&q->cbr, &p->cbr)); q = q->next) {}
        if (q) {
            cs_free(p);
            continue;
        }
        p->next = g_csp[p->key & 255];
        g_csp[p->key & 255] = p;
    }
}
/* a read of a kept pipeline's translation, answered from the reads it was translated with (vk_cs_pipe_load's thread
   alone). A read it didn't make answers that the buffer isn't bound; a dispatch whose buffers hold more then makes its
   own (cs_pipe checks every read) */
static int cs_replay_read(u32 idx, u32 off, u32* out) {
    const VkCbReads* r = g_cs_load.replay;
    for (u32 i = 0; i < r->n; i++)
        if (r->r[i].idx == idx && r->r[i].off == off) {
            *out = r->r[i].v;
            return (int)r->r[i].ok;
        }
    return 0;
}
static int cs_reads_same(const VkCbReads* a, const VkCbReads* b) {
    return a->n == b->n && (!a->n || !memcmp(a->r, b->r, a->n * sizeof *a->r));
}
int vk_cs_pipe_load(const u32 launch[5], const u32* cbr, u32 ncbr, const u8* vkey, u32 nkey, const u8* code, u32 ncode,
                    int record) {
    CsKey k;
    if (nkey != sizeof k || ncode > CS_WINDOW) return 0;
    memcpy(&k, vkey, sizeof k);
    u8* window = calloc(1, CS_WINDOW);
    VkCbRead* reads = ncbr ? malloc(ncbr * sizeof *reads) : NULL;
    if (!window || (ncbr && !reads)) {
        free(window);
        free(reads);
        return 0;
    }
    memcpy(window, code, ncode);
    if (ncbr) memcpy(reads, cbr, ncbr * sizeof *reads);
    VkCbReads replay = {reads, ncbr};
    u32 blen;
    g_cs_load.replay = &replay;
    u64 key = cs_key(window, launch[4], launch[0], launch[1], launch[2], launch[3], &k, cs_replay_read, &blen);
    CsPipe* p = cs_make(window, blen, key, launch[4], launch[0], launch[1], launch[2], launch[3], k, cs_replay_read);
    g_cs_load.replay = NULL;
    int made = p && !p->failed;
    if (made) {
        if (record) cs_keep(p, window, blen, launch[4], launch[0], launch[1], launch[2], launch[3], &k);
        /* queued for the next dispatch to put in the table (cs_take_loaded): this thread holds the file's lock, which
           a dispatch recording a pipeline takes under vk_lock, so it can't take vk_lock itself */
        pm_lock(&g_cs_load.lock);
        p->next = g_cs_load.list;
        g_cs_load.list = p;
        atomic_store_explicit(&g_cs_load.any, 1, memory_order_release);
        pm_unlock(&g_cs_load.lock);
        p = NULL;
    }
    if (p) cs_free(p);
    free(window);
    free(reads);
    return made;
}

int vk_buffer_image(const u32* tic, int kind, VkBufImg* out) {
    u32 hv = (tic[2] >> 21) & 7, type = (tic[4] >> 23) & 0xF;
    u64 gva;
    u64 texels;
    VkFmt f;
    VkFormat fmt;
    u64 bytes;
    u32 element;
    VkFormatProperties fp;
    VkFormatFeatureFlags want;
    if (hv != 0 || type != 6) return 0;
    gva = ((u64)(tic[2] & 0xFFFF) << 32) | tic[1];
    texels = (((u64)(tic[3] & 0xFFFF) << 16) | (tic[4] & 0xFFFF)) + 1;
    f = vk_tic_format(tic[0], 0);
    if (!gva || !f.bpp || f.bw != 1 || !f.raw || f.depth) return 0;
    fmt = f.vk;
    if (kind == 1)
        fmt = VK_FORMAT_R32_UINT;
    else if (kind == 2 && !f.is_int)
        fmt = fmt == VK_FORMAT_R32_SFLOAT            ? VK_FORMAT_R32_UINT
              : fmt == VK_FORMAT_R32G32_SFLOAT       ? VK_FORMAT_R32G32_UINT
              : fmt == VK_FORMAT_R32G32B32A32_SFLOAT ? VK_FORMAT_R32G32B32A32_UINT
                                                     : VK_FORMAT_UNDEFINED;
    else if (kind == 2 && f.sint) /* the shader's image is unsigned: the same bits viewed as such */
        fmt = fmt == VK_FORMAT_R32_SINT            ? VK_FORMAT_R32_UINT
              : fmt == VK_FORMAT_R32G32_SINT       ? VK_FORMAT_R32G32_UINT
              : fmt == VK_FORMAT_R32G32B32A32_SINT ? VK_FORMAT_R32G32B32A32_UINT
              : fmt == VK_FORMAT_R16G16B16A16_SINT ? VK_FORMAT_R16G16B16A16_UINT
              : fmt == VK_FORMAT_R16G16_SINT       ? VK_FORMAT_R16G16_UINT
              : fmt == VK_FORMAT_R16_SINT          ? VK_FORMAT_R16_UINT
              : fmt == VK_FORMAT_R8G8B8A8_SINT     ? VK_FORMAT_R8G8B8A8_UINT
              : fmt == VK_FORMAT_R8G8_SINT         ? VK_FORMAT_R8G8_UINT
              : fmt == VK_FORMAT_R8_SINT           ? VK_FORMAT_R8_UINT
                                                   : VK_FORMAT_UNDEFINED;
    else if ((kind == 0 && f.is_int) || (kind == 3 && !f.sint))
        fmt = VK_FORMAT_UNDEFINED;
    if (fmt == VK_FORMAT_UNDEFINED) return 0;
    bytes = texels * f.bpp;
    element = kind == 1 ? 4 : f.bpp;
    if (bytes > (64ull << 20) || bytes / element > g_vk.props.limits.maxTexelBufferElements) return 0;
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, fmt, &fp);
    want = VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT |
           (kind == 1 ? VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_ATOMIC_BIT : 0);
    if ((fp.bufferFeatures & want) != want) return 0;
    out->gva = gva;
    out->bytes = (u32)(bytes / element * element);
    out->fmt = fmt;
    return 1;
}

void vk_null_buffer_image(int kind, VkBufImg* out) {
    /* storage texel buffers of these formats, and atomics on R32_UINT, every Vulkan device has */
    out->gva = 0;
    out->bytes = 16;
    out->fmt = kind == 1   ? VK_FORMAT_R32_UINT
               : kind == 2 ? VK_FORMAT_R32G32B32A32_UINT
               : kind == 3 ? VK_FORMAT_R32G32B32A32_SINT
                           : VK_FORMAT_R32G32B32A32_SFLOAT;
}

/* whether [pa, pa + len) of code is as it was when the write-tracking clock read wseen and the GPU's writes were at
   generation gw, page by page: a window's pages need not follow each other in host memory. 0 when it can't tell */
static int cs_code_unchanged(u64 pa, u32 len, u64 gw, u32 wseen, u64 own_hash) {
    static u8 bytes[CS_CODE];
    int compare = 0;
    gmem_need(pa, len); /* pending results over the code land first, as the write tracking then sees them */
    if (gpu_mem_dirty_since(gw, pa, len)) return 0;
    for (u64 a = pa, end = pa + len; a < end;) {
        u64 n = 0x1000 - (a & 0xFFF);
        if (n > end - a) n = end - a;
        int w = vk_written_since(gmem_host(a, n), n, wseen);
        if (w > 0) return 0;
        compare |= w < 0;
        a += n;
    }
    if (!compare) return 1;
    /* a page write tracking can't tell of (one an import holds with unified memory, uma.c, or none tracked): the
       program's own bytes against their hash when it was read. Taken as changed, one battle's dispatches read, hashed
       and walked a program's window again at one in six, nearly all of them the same code */
    return gmem_read_code_cpu(pa, bytes, len) == len && vk_hash(bytes, len) == own_hash;
}
/* Both the initial translation and format specialization use the same bounded program, in the window dst (CS_WINDOW
   bytes). bytes: the program's code bytes as its front end knows them (DispatchState.code_bytes), 0 when it doesn't.
   *used: how far dst held bytes other than zero after the last read into it, which only this function sets. Returns
   the bytes of guest memory it read from pa */
static u32 cs_read_code(u64 pa, u32 bytes, u8* dst, u32* used) {
    /* NVN puts a header with its program size 0x100 bytes before compute code. Bounded by it, a BRX whose
       targets aren't resolved can't scan into the unrelated programs that follow in the same window. Some games'
       headers have the magic but a size of 0: such a program can be longer than 64 KiB (one game's lighting program
       had an SSY target past it), so it gets the whole window, cut at the header of the program after it. An Ounce
       program has no header: its control section gives its size (bytes). Other clients keep 64 KiB. A program
       longer than CS_CODE stays cut, and is not translated */
    u32 code_size = !bytes ? 0x10000 : bytes < CS_CODE ? bytes : CS_CODE;
    int unsized = 0;
    u8 header[8];
    if (pa >= 0x100 && gmem_read_code_cpu(pa - 0x100, header, 8) == 8 && snx_ld_le32(header) == 0x12345679) {
        u32 declared = snx_ld_le32(header + 4);
        if (declared >= 0x80 && declared <= CS_CODE && !(declared & 7) && gmem_host(pa, declared))
            code_size = declared;
        else if (!declared && !bytes) {
            code_size = CS_CODE;
            unsized = 1;
        }
    }
    /* the reads below write all of [80, 80 + code_size), zeros past what they find: only what an earlier, longer
       program left past that is cleared, not the whole window (8 times the old 64 KiB) at every read */
    if (*used > 80 + code_size) memset(dst + 80 + code_size, 0, *used - (80 + code_size));
    *used = 80 + code_size;
    /* what the GPU holds in the window lands only when the program may reach it (gmem_code_cut) */
    u64 cpu = gmem_read_code_cpu(pa, dst + 80, code_size);
    if (cpu < code_size) {
        u32 len;
        vk_shader_hash(dst, CS_WINDOW, &len, cs_cb_read);
        if (gmem_code_cut(len, 80 + cpu, 80 + code_size)) gmem_read_code(pa, dst + 80, code_size);
    }
    /* NVN aligns programs to 0x100 bytes: the next program's header (the magic, then a zero word where code has an
       instruction) ends this one */
    for (u32 at = 0x100; unsized && at + 16 <= code_size; at += 0x100)
        if (snx_ld_le32(dst + 80 + at) == 0x12345679 && !snx_ld_le64(dst + 80 + at + 8)) {
            memset(dst + 80 + at, 0, code_size - at);
            code_size = at;
            break;
        }
    return code_size;
}

/* Storage buffers kept on the GPU (the model of Citron Neo's buffer cache, buffer_cache.h's
   BindHostComputeStorageBuffers and MarkWrittenBuffer, Copyright 2022 yuzu Emulator Project and 2025 citron Emulator
   Project, GPL-3.0-or-later), on the ownership ScarletNX's engines already use (docs/layers/gpu/ownership.md), so that the
   guest's own pages are trapped and land only when the CPU touches them, not at a sync point. A range one resource
   holds whole is bound where it is. Any other is copied, the CPU's bytes by the CPU and the GPU's by the GPU
   (vk_guest_read_device): into staging when it is only read, into a resource of its own when it is written, which then
   holds those bytes (res_publish). Nothing is waited for, compared or written back */
/* how recently the CPU must have made a written range land for a dispatch writing it to run on the compute queue */
#define CS_CPU_READ_PRESENTS 1200
static int res_bind(u64 gva, u64 len, int written, VkBuffer* buf, u64* off, VkOwnRes** made) {
    OwnRange o[2];
    u64 cpu = 0;
    *made = NULL;
    if (!gva) return vk_buf_copy(0, len, buf, off);
    if (gmmu_run(gva, len, &cpu) == len && own_lookup(cpu, len, o, 2) == 1 && o[0].addr == cpu && o[0].size == len &&
        !(o[0].res_off & (vk_stage_align() - 1))) {
        *buf = ((const VkOwnRes*)o[0].res)->buf;
        *off = o[0].res_off;
        return 1;
    }
    /* one only read takes the buffer cache's copy, which is copied again only when its bytes change (written, by the
       CPU through the write tracking or by the GPU): Citron Neo's SynchronizeBuffer uploads only the pages the CPU
       changed. Copied whole at every dispatch, the inputs were nearly all of one game's GPU thread (its passes read
       four buffers for every one they write) */
    if (!written) return vk_buf_get_strict(gva, len, buf, off);
    vk_render_end(); /* the copies happen outside rendering passes */
    VkOwnRes* r = vk_own_res_new(len, VK_OWN_BY_COMPUTE);
    if (!r) return 0;
    if (!vk_guest_read_device(gva, len, r->buf, 0)) { /* straight into it: the GPU's bytes stay on the GPU */
        vk_own_res_unref(r);
        return 0;
    }
    *buf = r->buf;
    *off = 0;
    *made = r;
    return 1;
}
/* r's bytes are [gva, gva + len)'s from now on, GPU-owned run by run of guest memory, as a DMA copy's destination */
static void res_publish(u64 gva, u64 len, VkOwnRes* r) {
    for (u64 at = 0; at < len;) {
        u64 cpu = 0, n = gmmu_run(gva + at, len - at, &cpu);
        if (!n) { /* an unmapped page takes no write */
            n = 0x1000 - ((gva + at) & 0xFFF);
            if (n > len - at) n = len - at;
        } else
            vk_own_publish(cpu, n, r, at);
        at += n;
    }
}
/* a dispatch wrote [gva, gva + len) where it is owned already (res_bind bound the owner in place, or a binding of the
   same range did): no publish follows, so the owners take the submission that records the write themselves. A landing
   of the range waits for it (owned.c own_land) */
static void res_wrote(u64 gva, u64 len) {
    for (u64 at = 0; at < len;) {
        u64 cpu = 0, n = gmmu_run(gva + at, len - at, &cpu);
        if (!n) { /* an unmapped page takes no write */
            n = 0x1000 - ((gva + at) & 0xFFF);
            if (n > len - at) n = len - at;
        } else {
            OwnRange o[4];
            u32 k = own_lookup(cpu, n, o, 4);
            for (u32 j = 0; j < k && j < 4; j++) vk_own_res_wrote((VkOwnRes*)o[j].res);
        }
        at += n;
    }
}
static void res_unref_all(VkOwnRes** made, int n) {
    for (int i = 0; i < n; i++)
        if (made[i]) {
            vk_own_res_unref(made[i]);
            made[i] = NULL;
        }
}

/* Whether a program that logs its writes reads and writes its storage buffers in the GPU mirror (mirror.c): each one
   run of guest memory, at an offset the device binds a storage buffer at. cpu[i]: each buffer's guest address. An
   Ounce program's buffer is all of the memory mapped from its address, up to 16 MiB (vk_gbuf_desc): made anew for each
   dispatch, with its input copied in on the CPU and composed over the results before it, the copies took most of one
   game's GPU thread (hundreds of 16 MiB bindings a frame, at addresses a few KiB apart).
   A Switch program logs its writes too (shader/write_log.c), but its buffers have the size the game binds, and it
   doesn't take the mirror: with it, one Switch game's props (a table's umbrella, plants, a wall's glow) vanished for
   one frame in 3 to 9 of 250 shots in each of three runs, and in none of 250 without it (two runs) or with it where the
   host doesn't trap guest memory (memory_traps=2). What of the mirror's GPU-owned pages (vk_mirror_publish) loses
   them is not found yet */
static int mirror_plan(const CsPipe* p, int ng, const u64* sa, const u32* ss, u64* cpu) {
    u64 align = g_vk.props.limits.minStorageBufferOffsetAlignment;
    int marked = 0;
    if (!p->si.nmarks || !g_shader_sm86 || !vk_mirror_on()) return 0;
    for (int i = 0; i < ng; i++) {
        cpu[i] = 0;
        if (!sa[i]) continue;
        if (gmmu_run(sa[i], ss[i], &cpu[i]) != ss[i] || (cpu[i] & (align - 1))) return 0;
        /* a buffer written without a log would never land from the mirror: the harvest lands only the bytes logged */
        if ((p->si.gbuf_wmask >> i & 1) && !p->si.gbuf_mark[i]) return 0;
        marked |= p->si.gbuf_mark[i] != 0;
    }
    return marked;
}
/* the results other than the mirror's pending over [gva, gva + len) land, as a read of guest memory has them: the
   mirror's own are where it reads them */
static void mirror_need_others(u64 gva, u64 len) {
    if (atomic_load_explicit(&g_cs_any, memory_order_relaxed)) vk_compute_mem_need(gva, len);
    vk_buf_mem_need(gva, len);
    vk_gfx_image_mem_need(gva, len);
    vk_release_need(gva, len);
}

/* ------------------------------------------------------------ the tensor core's networks */
/* Whether the program at code, bytes of it, multiplies with the tensor core's matrices (sm86_uses_hmma), kept by the
   program's address: a program's code is the same at every one of its dispatches, and reading it replies.
   Only a game whose shaders are SM86 is asked. A Maxwell program has no tensor core, and read as SM86 its words can
   match an HMMA or an LDSM opcode: three of a Maxwell title's compute dumps, 4112 words each, held none, but the
   chance is not zero and a pass stood in by mistake drops the game's own work */
#define TENSOR_MEMO 64
/* v: 0 not a network's pass, 1 it is, 2 it is and its translation has no storage image, so nothing it writes is
   reached by anything of the game's and the dispatch can go before a binding of it is even asked for. The last is
   only known once the program has been translated, which the first dispatch of it does: one dispatch a program pays
   for it, and the tens of them a frame that follow pay for a lookup.
   Another program can be loaded at the same address and size (two programs over one scratch), so the entry is only
   good while the bytes are: the write tracking's clock (wseen), the GPU's generation (gw) and the code's hash answer
   that, and a read that the tracking cannot speak for is compared byte for byte. Under vk_lock, as the dispatch is */
typedef struct {
    u64 code, hash;
    u64 gw;           /* the GPU's memory generation when the code was read */
    u32 bytes;
    int v;
    u32 wseen;        /* the write tracking's clock when the code was read */
    signed char live; /* the answer tensor_entry_live gave: -1 cannot tell, 0 written, 1 unchanged */
    u32 live_epoch;   /* the write tracking epoch that answer was given in */
    u64 live_gw;      /* and the GPU's generation then */
} TensorMemo;
static TensorMemo g_tensor[TENSOR_MEMO];
static u32 g_tensor_next;
static TensorMemo* tensor_find(u64 code, u32 bytes) {
    if (!code || !bytes) return NULL;
    for (u32 i = 0; i < TENSOR_MEMO; i++)
        if (g_tensor[i].code == code && g_tensor[i].bytes == bytes) return &g_tensor[i];
    return NULL;
}
/* whether the code at code is still the bytes hashed, read whole: only asked where write tracking cannot tell (an
   import holds the pages, uma.c), which is where a memo entry would otherwise be trusted blind */
static int tensor_code_is(u64 code, u32 bytes, u64 hash) {
    u8* buf = malloc(bytes);
    int same = buf && gmem_read_code_cpu(code, buf, bytes) == bytes && vk_hash(buf, bytes) == hash;
    free(buf);
    return same;
}
/* whether the entry still describes the code there: 1 yes, 0 no, -1 the tracking cannot tell. An answer holds for
   the rest of the write tracking epoch (vk_ww_epoch), as vk_written_since's does, so a program's dispatches in one
   epoch cost one answer: a scan at an epoch's first, a lookup after */
static int tensor_entry_live(TensorMemo* m) {
    const u32 epoch = vk_ww_epoch();
    const u64 gw = gpu_mem_generation();
    if (m->live && m->live_epoch == epoch && m->live_gw == gw) return m->live;
    int w = 1; /* a GPU write of those bytes since the read leaves another program there: written */
    if (!gpu_mem_dirty_since(m->gw, m->code, m->bytes)) {
        u8* host = gmem_host(m->code, m->bytes);
        if (host) w = vk_written_since(host, m->bytes, m->wseen);
        else w = -1;
    }
    m->live = (signed char)(w < 0 ? -1 : w == 0 ? 1 : 0), m->live_epoch = epoch, m->live_gw = gw;
    return m->live;
}
static int cs_tensor_program(u64 code, u32 bytes) {
    TensorMemo* m = g_shader_sm86 ? tensor_find(code, bytes) : NULL;
    if (m) {
        int live = tensor_entry_live(m);
        if (live > 0 || (live < 0 && tensor_code_is(code, bytes, m->hash))) return m->v != 0;
    }
    u32 wseen = vk_ww_now();      /* both before the read: a write that lands during it is still one since */
    u64 gw = gpu_mem_generation(); /* and a GPU write of it is after this generation */
    u8* buf = malloc(bytes);
    if (!buf) return 0;
    gmem_read_code(code, buf, bytes); /* the bytes the GPU will run, as the game left them */
    int v = sm86_uses_hmma(buf, bytes);
    u64 hash = vk_hash(buf, bytes);
    free(buf);
    if (!m) { /* a free slot, the oldest ring entry's */
        m = &g_tensor[g_tensor_next];
        g_tensor_next = (g_tensor_next + 1) % TENSOR_MEMO;
    }
    *m = (TensorMemo){.code = code, .hash = hash, .gw = gw, .bytes = bytes, .v = v, .wseen = wseen};
    return v;
}
/* whether a dispatch of this program can go at once: it is a network's pass and its translation saves no image */
static int cs_tensor_skippable(u64 code, u32 bytes) {
    TensorMemo* m = tensor_find(code, bytes);
    if (!m || m->v != 2) return 0;
    int live = tensor_entry_live(m);
    /* the tracking proves it unchanged, or cannot tell and the bytes agree: either way it is the program that was
       translated. Anything else is translated again (cs_tensor_program), which is the safe way round */
    return live > 0 || (live < 0 && tensor_code_is(code, bytes, m->hash));
}
static void cs_tensor_mark_skippable(u64 code, u32 bytes) {
    TensorMemo* m = tensor_find(code, bytes);
    if (!m) return;
    m->v = 2; /* the clock stays the one of the read the translation was made from */
}
/* an image's pixels as the GPU has them: a render target's own size, else its guest size */
static u64 cs_img_pixels(const Surf* t) { return (u64)(t->sw ? t->sw : t->w) * (t->sh ? t->sh : t->h); }
/* The largest of the images a program stores to, or NULL: a network's pass saves its picture in one */
static Surf* cs_largest_image(Surf* const* images, int n) {
    Surf* out = NULL;
    for (int i = 0; i < n; i++)
        if (images[i] && (!out || cs_img_pixels(images[i]) > cs_img_pixels(out))) out = images[i];
    return out;
}
/* whether out is the only image the program stores to: the stand-in writes that one, and any other would be left with
   the bytes of an earlier pass */
static int cs_image_is_only(const Surf* out, Surf* const* images, int n) {
    for (int i = 0; i < n; i++)
        if (images[i] && images[i] != out) return 0;
    return 1;
}
/* whether the program stores to no buffer image: those are bound as buffer views, not in images[], so the stand-in
   replaces nothing of them */
static int cs_no_buffer_image(const ShaderInfo* si) {
    for (int i = 0; i < si->nimg; i++)
        if (si->img[i].type == 1) return 0;
    return 1;
}

void vk_dispatch(const DispatchState* d) {
    u32 gx = d->grid[0], gy = d->grid[1], gz = d->grid[2], lx = d->block[0], ly = d->block[1], lz = d->block[2],
        shm = d->shared;
    CsKey ck = {0};
    u32 tcb_key;
    u64 tic_key_base;
    VkBufImg bimg[8] = {0};
    u64 bimg_at[8] = {0}; /* the buffer images' headers: where, their handles and words 0, for the log */
    u32 bimg_h[8] = {0}, bimg_w0[8] = {0};
    int i;
    SNX_ZONE_TV(z_dispatch, "vk: dispatch", (u64)gx * gy * gz * lx * ly * lz,
                 "grid %ux%ux%u block %ux%ux%u shared %u%s", gx, gy, gz, lx, ly, lz, shm,
                 d->indirect ? " indirect" : "");
    vk_frame_check();
    vk_own_room();
    if (d->indirect) gx = gy = gz = 1; /* the GPU's: these only say there is a grid */
    if (!gx || !gy || !gz || !lx || !ly || !lz) return;
    const VkPhysicalDeviceLimits* lim = &g_vk.props.limits;
    if (gx > lim->maxComputeWorkGroupCount[0] || gy > lim->maxComputeWorkGroupCount[1] ||
        gz > lim->maxComputeWorkGroupCount[2] || lx > lim->maxComputeWorkGroupSize[0] ||
        ly > lim->maxComputeWorkGroupSize[1] || lz > lim->maxComputeWorkGroupSize[2] ||
        (u64)lx * ly * lz > lim->maxComputeWorkGroupInvocations) {
        LOG_LIMIT(1, "vulkan: a dispatch of %ux%ux%u blocks of %ux%ux%u is past this GPU's limits (skipped)\n", gx, gy,
                  gz, lx, ly, lz);
        g_cs_skips[CS_SKIP_LIMITS]++;
        return;
    }
    /* A network's pass that saves no image (setting tensor_standin), known from its code alone once it has been
       translated: it goes here, before its constant buffers are read and its code checked. A title's upscaler is tens
       of these a frame, and what each still cost there was 4 ms of the frame */
    if (g_settings.tensor_standin && cs_tensor_skippable(d->code, d->code_bytes)) {
        g_cs_standins++;
        g_vk_dispatches++;
        LOG_LIMIT(1, "vulkan: a network's pass goes at once: it saves no image (setting tensor_standin)\n");
        return;
    }
    cs_init();
    cs_take_loaded();
    /* the constant buffers bound (reading them lands results they overlap), or the dispatch's inline blocks */
    g_cb_later = 0;
    for (u32 i = 0; i < QMD_NUM_CONST_BUFFERS; i++) {
        g_cbn[i] = 0;
        if (!(d->cb_on >> i & 1)) continue;
        DsCbBlock in = dx_cb_inline(d, i);
        if (in.bytes) {
            memcpy(g_cb[i], in.bytes, in.size);
            g_cbn[i] = in.size;
            continue;
        }
        u32 sz = d->cb_size[i];
        if (!sz || sz > sizeof g_cb[i]) sz = sizeof g_cb[i];
        g_cbn[i] = sz;
        if (vk_uma_pending(d->cb_addr[i], sz)) {
            g_cb_later |= 1u << i;
            g_cb_at[i] = d->cb_addr[i];
            continue;
        }
        gmem_read(d->cb_addr[i], g_cb[i], sz);
    }
    /* Recheck code at a new submit or instruction invalidation, as vk_shader_get does: unchanged by write tracking
       since it was read, or else by the hash of the window read again. Read and hashed at every submit and every
       shader invalidation, the windows took 8% of one game's GPU thread, and another invalidated before most of its
       dispatches */
    struct cs_fast {
        u64 addr;
        u64 shader_generation;
        u64 code_hash; /* of the code window cs_pipe translated */
        u64 gw;        /* gpu_mem_generation() when the window was read */
        u32 epoch, lx, ly, lz, shm;
        u32 wseen, code_len; /* vk_ww_now() then, and the bytes of the window */
        u64 own_hash;        /* of the code_len bytes at addr, for a check write tracking can't make */
        CsPipe* p;
    };
    /* by the program's address (lookup_ways.h). An Ounce game dispatches a few hundred programs a frame: in 64 entries
       they put each other out, and almost every dispatch read, hashed and walked its program again (up to 512 KiB,
       CS_WINDOW) */
    static struct cs_fast fc[VK_CSF_SETS * VK_CSF_WAYS];
    u64 pa = d->code;
    u32 epoch = vk_ww_epoch(); /* before the code is checked or read */
    struct cs_fast *ways = &fc[vk_csf_set(pa) * VK_CSF_WAYS], *fe = NULL;
    for (u32 w = 0; w < VK_CSF_WAYS && !fe; w++)
        if (ways[w].p && ways[w].addr == pa && ways[w].lx == lx && ways[w].ly == ly && ways[w].lz == lz &&
            ways[w].shm == shm)
            fe = &ways[w];
    if (!fe) { /* an empty way, else the one used longest ago */
        fe = &ways[0];
        for (u32 w = 1; w < VK_CSF_WAYS && fe->p; w++)
            if (!ways[w].p || (i32)(ways[w].epoch - fe->epoch) < 0) fe = &ways[w];
    }
    CsPipe* p = fe->p;
    int same = p && fe->addr == pa && fe->lx == lx && fe->ly == ly && fe->lz == lz && fe->shm == shm &&
               vk_cb_reads_hold(&p->cbr, cs_cb_read);
    if (same && (fe->shader_generation != g_vk.shader_generation || fe->epoch != epoch)) {
        if (cs_code_unchanged(pa, fe->code_len, fe->gw, fe->wseen, fe->own_hash)) {
            fe->shader_generation = g_vk.shader_generation;
            fe->epoch = epoch;
            fe->wseen = vk_ww_now();
            fe->gw = gpu_mem_generation();
        }
    }
    if (!same || fe->shader_generation != g_vk.shader_generation || fe->epoch != epoch) {
        static u8 code_buf[CS_WINDOW]; /* compute programs have no header: 80 zero bytes stand in for one */
        static u32 code_used;
        CsKey unkeyed = {0};
        u32 wseen = vk_ww_now();
        u64 gw = gpu_mem_generation(); /* both before the bytes are read */
        u32 code_len = cs_read_code(pa, d->code_bytes, code_buf, &code_used), reach;
        /* same window and cbuf reads: same program, so skip vk_shader_hash's walk (5% of one game's GPU thread). The
           window's zeros past what was read are left out */
        u64 h = vk_hash(code_buf, 80 + (u64)code_len);
        /* the program's own bytes, which its translation reaches: what follows it in the window can change freely */
        vk_shader_hash(code_buf, sizeof code_buf, &reach, cs_cb_read);
        if (reach > 80 && reach - 80 < code_len) code_len = reach - 80;
        if (!same || h != fe->code_hash) {
            p = cs_pipe(code_buf, (u32)(pa - 80), lx, ly, lz, shm, unkeyed);
            fe->code_hash = h;
        }
        fe->addr = pa;
        fe->shader_generation = g_vk.shader_generation;
        fe->epoch = epoch;
        fe->wseen = wseen;
        fe->gw = gw;
        fe->code_len = code_len;
        fe->own_hash = vk_hash(code_buf + 80, code_len);
        fe->lx = lx;
        fe->ly = ly;
        fe->lz = lz;
        fe->shm = shm;
        fe->p = p == &g_cs_alloc_failed ? NULL : p;
    }
    /* A network's pass that saves no image and writes no buffer of the game's (setting tensor_standin): it only makes
       the network's own pictures, which nothing of the game's sees, so the pass is left out before a binding of it is
       resolved. Its descriptors, its textures' headers and its buffer's copies are most of a pass's cost, and a title's
       upscaler is 61 of them a frame. A pass that does save somewhere runs as it is, and a network of images gets its
       picture from tensor.c as before */
    if (g_settings.tensor_standin && !p->failed && p->si.nimg == 0 && !p->si.gbuf_wmask &&
        cs_tensor_program(d->code, d->code_bytes)) {
        cs_tensor_mark_skippable(d->code, d->code_bytes);
        g_cs_standins++;
        g_vk_dispatches++;
        LOG_LIMIT(8, "vulkan: program %016llx multiplies with the tensor core's matrices and saves no image: left out "
                     "before its bindings (setting tensor_standin)\n",
                  (unsigned long long)p->key);
        return;
    }
    /* Stores default to unsigned for bindless images and float for bound ones. Descriptors of another class,
       signed stores, and integer sampled textures select a variant keyed on their numeric types. */
    tcb_key = d->tex_bank;
    tic_key_base = d->tex_pool;
    u32 dc_slots = 0;
    if (!p->failed)
        for (i = 0; i < p->si.ntex && i < SH_MAXTEX; i++) {
            ShTex* st = &p->si.tex[i];
            u32 h = 0, h2 = 0, tic[8];
            int num;
            if (st->flags) continue; /* raw, multisample and indexed textures are declared on their own */
            if (!cs_cb_read(st->bindless ? (st->bl_cbuf & 7) : tcb_key, st->cbuf_off * 4, &h)) continue;
            if (st->bindless && st->bl2 && st->bl2_cbuf == SH_HANDLE_IMM)
                h |= st->bl2_off;
            else if (st->bindless && st->bl2 && cs_cb_read(st->bl2_cbuf & 7, st->bl2_off * 4, &h2))
                h |= h2;
            vk_gmem_words(tic_key_base + (h & 0xFFFFF) * 32ull, tic, 8);
            if (vk_tic_unnormalized(tic) == 1) ck.tex_rect |= 1ull << i;
            /* a texture only a TXQ names: translated as a 2D query until the header says what it is (a 3D
               query answers its depth, which a 2D slot can't) */
            if (p->si.tex_query_mask >> i & 1) ck.query[i] = vk_tic_query_hint(tic);
            if (st->shadow) {
                /* a depth compare of a color texture compares its first component, which Vulkan's compare samplers
                   can't do on a color image: the program samples it and compares (the TSC's function, LEQUAL when it
                   has none), as a draw's fragment program does (render.c's fs_key). By the header, as the texture is
                   resolved only when bound; a depth surface there, sampled plainly, gives its depth to compare. A
                   header with no format the renderer has binds no texture, which reads as the farthest depth. The
                   SM86 translator compares only through compare samplers */
                VkFmt f = vk_tic_format(tic[0], 0);
                if (g_shader_sm86 || !f.bpp || f.depth || f.is_int || vk_tic_reads_stencil(tic)) continue;
                u32 tsc0 = 0;
                vk_gmem_words(d->smp_pool + (u64)texture_handle_tsc_id(h) * TEXTURE_POOL_ENTRY_BYTES, &tsc0, 1);
                u32 func = (tsc0 >> 9) & 1 ? (tsc0 >> 10) & 7 : 3;
                ck.tex_dc |= 1ull << i;
                if (dc_slots < SH_DC_COLOR_MAX) ck.tex_dc_funcs |= func << (3 * dc_slots);
                dc_slots++;
                continue;
            }
            /* by the header alone: textures are resolved only when bound, a color texture's surface has its header's
               number type, and depth isn't sampled here */
            num = vk_tex_num(tic, NULL);
            if (num) ck.tex_int |= 1ull << i;
            if (num == 2) ck.tex_sint |= 1ull << i;
            /* a min/max reduction the device's sampler can't take, which the program takes of the texels itself:
               by the header and the sampler, as above */
            u32 tsc[8];
            vk_gmem_words(d->smp_pool + (u64)texture_handle_tsc_id(h) * TEXTURE_POOL_ENTRY_BYTES, tsc, 8);
            int reduce = vk_tex_minmax_in_program_tic(tsc, tic, vk_tex_view_type(st), num);
            if (reduce && p->si.tex_query_mask) { /* whose keyed variant may number its slots otherwise */
                LOG_LIMIT(1,
                          "vulkan: a compute program's texture %u averages the texels its sampler asks the %s of: a "
                          "program with a texture only a TXQ names doesn't take them itself\n",
                          i, reduce == 1 ? "least" : "greatest");
                reduce = 0;
            }
            if (reduce) ck.tex_minmax |= 1ull << i;
            if (reduce == 2) ck.tex_minmax_max |= 1ull << i;
        }
    if (!p->failed)
        for (i = 0; i < p->si.nimg && i < 8; i++) {
            u32 h = 0, tic[8];
            if (!vk_image_keyable(&p->si, i)) continue;
            if (!cs_cb_read(p->si.img[i].bindless ? (p->si.img[i].bl_cbuf & 7) : tcb_key, p->si.img[i].cbuf_off * 4,
                            &h))
                continue;
            vk_gmem_words(tic_key_base + (h & 0xFFFFF) * 32ull, tic, 8);
            if (vk_image_key(&p->si, i, tic)) ck.image |= 1u << i;
            if (vk_tex_num(tic, NULL) == 2) ck.image_sint |= 1u << i;
        }
    int queried = 0;
    for (i = 0; i < SH_MAXTEX; i++) queried |= ck.query[i] != 0;
    if (ck.tex_int || ck.image || ck.image_sint || ck.tex_rect || ck.tex_dc || ck.tex_minmax || queried) {
        if (!p->keyed || p->keyed->si.img_int_mask != ck.image || p->keyed->si.tex_int_mask != ck.tex_int ||
            p->keyed->si.tex_sint_mask != ck.tex_sint || p->keyed->si.img_sint_mask != ck.image_sint ||
            p->keyed->si.tex_rect_mask != ck.tex_rect || p->keyed->si.tex_dc_color_mask != ck.tex_dc ||
            p->keyed->si.tex_dc_color_funcs != ck.tex_dc_funcs || p->keyed->si.tex_minmax_mask != ck.tex_minmax ||
            p->keyed->si.tex_minmax_max != ck.tex_minmax_max ||
            memcmp(p->keyed->si.tex_query_hint, ck.query, sizeof ck.query) != 0) {
            static u8 keyed_code[CS_WINDOW];
            static u32 keyed_used;
            cs_read_code(pa, d->code_bytes, keyed_code, &keyed_used);
            p->keyed = cs_pipe(keyed_code, (u32)(pa - 80), lx, ly, lz, shm, ck);
        }
        p = p->keyed;
    }
    if (p->failed) {
        g_cs_skips[p->shared_past ? CS_SKIP_SHARED : CS_SKIP_UNTRANSLATED]++;
        return;
    }
    int needs_unformatted_image = 0;
    for (i = 0; i < p->si.nimg; i++) needs_unformatted_image |= p->si.img[i].kind != 1;
    if (needs_unformatted_image && !g_vk.feat.shaderStorageImageWriteWithoutFormat) {
        LOG_LIMIT(1, "vulkan: storage image writes need shaderStorageImageWriteWithoutFormat (skipped)\n");
        g_cs_skips[CS_SKIP_FEATURE]++;
        return;
    }
    /* storage buffers: {address, size} in constant buffer 0, or a bare address in the constant buffer the key names
       (SH_GBUF_*) */
    u64 sa[16];
    u32 ss[16];
    int ng = p->si.ngbuf > 16 ? 16 : p->si.ngbuf;
    /* the arena's space check: each binding's bytes as the arena takes them below, its range rounded to the device's
       checked steps, and the alignment before it (arena_alloc) */
    u64 need = 0;
    int tables = 0;
    u32 table_bank = ~0u; /* the bank whose windows tw_base and tw_len hold */
    u64 tw_base[SH_GBUF_TABLE_MAX];
    u32 tw_len[SH_GBUF_TABLE_MAX];
    for (int i = 0; i < ng; i++) {
        if (SH_GBUF_TABLE(p->si.gbuf_cbuf_off[i])) { /* a pointer table's window, whose base the program reads */
            u32 bank = SH_GBUF_BANK(p->si.gbuf_cbuf_off[i]), w = SH_GBUF_TABLE_WINDOW(p->si.gbuf_cbuf_off[i]);
            if (bank != table_bank) {
                u32 windows = 0;
                for (int j = 0; j < ng; j++)
                    windows += SH_GBUF_TABLE(p->si.gbuf_cbuf_off[j]) && SH_GBUF_BANK(p->si.gbuf_cbuf_off[j]) == bank;
                table_windows(bank, p->si.table_cells, windows < SH_GBUF_TABLE_MAX ? windows : SH_GBUF_TABLE_MAX,
                              tw_base, tw_len);
                table_bank = bank;
            }
            sa[i] = tw_base[w];
            ss[i] = tw_len[w];
            need += vk_sb_round(ss[i]) + vk_stage_align();
            tables = 1;
            continue;
        }
        u32 v[3] = {0, 0, 0}, bank = SH_GBUF_BANK(p->si.gbuf_cbuf_off[i]), off = SH_GBUF_OFFSET(p->si.gbuf_cbuf_off[i]);
        /* the address's words: an indirect buffer's are its parent's, which vk_gbuf_desc follows to the pointer */
        for (u32 w = 0; w < (bank ? 2u : 3u); w++) cs_cb_read(bank, off + 4 * w, &v[w]);
        ss[i] = vk_gbuf_desc(ST_CS, p->si.gbuf_cbuf_off[i], v, &sa[i]);
        need += vk_sb_round(ss[i]) + vk_stage_align();
    }
    for (u32 i = 0; i < 8; i++)
        if (p->si.cbuf_mask & (1u << i)) need += cs_cb_range(p, i) + vk_stage_align();
    if (p->si.root_max) need += vk_cb_range(p->si.root_max) + vk_stage_align();
    /* buffer images: their headers from the compute engine's texture pool, handles from its texture bank */
    for (i = 0; i < p->si.nimg && i < 8; i++) {
        u64 tic_base;
        u32 h = 0, tic[8];
        if (p->si.img[i].type != 1) continue;
        tic_base = d->tex_pool;
        if ((u32)i >= g_vk_buffer_image_slots ||
            !cs_cb_read(p->si.img[i].bindless ? (p->si.img[i].bl_cbuf & 7) : d->tex_bank, p->si.img[i].cbuf_off * 4,
                        &h)) {
            g_cs_skips[CS_SKIP_BUFFER_IMAGE]++;
            return;
        }
        bimg_at[i] = tic_base + (h & 0xFFFFF) * 32ull;
        bimg_h[i] = h;
        vk_gmem_words(bimg_at[i], tic, 8);
        bimg_w0[i] = tic[0];
        /* a header that names no texture: a texel of zeros of its own (gva 0), as a draw's */
        if (vk_tic_names_none(tic))
            vk_null_buffer_image(p->si.img[i].kind, &bimg[i]);
        else if (!vk_buffer_image(tic, p->si.img[i].kind, &bimg[i])) {
            LOG_LIMIT(4, "vulkan: unsupported compute buffer image (header word 0 %08x, skipped)\n", tic[0]);
            g_cs_skips[CS_SKIP_BUFFER_IMAGE]++;
            return;
        }
        need += bimg[i].bytes + vk_stage_align();
    }
    need += sizeof(i32) * 320 + vk_stage_align(); /* optional format data */
    if (tables) need += 16 * 16 + vk_stage_align(); /* the windows' bases (SNX_VKB_MBASE) */
    /* dispatches that read textures run on the graphics queue, after what was recorded before them. Inputs that
       pending compute results overlap land those first, before anything is put in the arena. With unified memory every
       dispatch does: its storage buffers are read and written in place (uma.c), in order with the draws on one queue,
       with nothing to land, as #690 has it. Not where storage is copied under unified memory (a discrete GPU with
       host imports, vk_uma_storage_copied): there a dispatch's writable storage is a staged result as on the copies'
       path (buffer.c's copy_writable), and the compute queue's batches run it alongside the draws, as there */
    int gfx = (vk_uma() && !vk_uma_storage_copied()) || p->si.ntex > 0 || p->si.nimg > 0, overlap = 0, retries = 0;
    /* so does an indirect one: its grid is read where the graphics queue's buffers hold guest memory (vk_buf_get) */
    gfx = gfx || d->indirect != 0;
    /* and one whose storage buffers are in the GPU mirror, which the graphics queue's submits bring up to date and
       land (mirror.c, mirror_plan) */
    u64 mcpu[16];
    int mir = mirror_plan(p, ng, sa, ss, mcpu);
    /* but not one a buffer of which a draw's result still pending covers: the mirror takes its bytes from guest
       memory, where that result has to land first, and for a draw being recorded that lands it by finishing all the
       GPU's work (one game: one a present, about 0.9 ms of the thread that records the draws). Its buffers take the
       copies, on the graphics queue below, which read a pending result where it is on the GPU. The copies know nothing
       of the bytes that only the mirror has, though, and the mirror nothing of the pending result: a dispatch that
       reads a buffer with both stays in the mirror, and the result lands first */
    int leaves = 0;
    for (i = 0; i < ng && mir && !leaves; i++) leaves = sa[i] && vk_buf_pending(sa[i], ss[i]);
    for (i = 0; i < ng && leaves; i++)
        if (sa[i] && ((p->si.gbuf_rmask >> i) & 1) &&
            (vk_mirror_pending(sa[i], ss[i]) || vk_mirror_holds(sa[i], ss[i])))
            leaves = 0;
    if (leaves) mir = 0;
    gfx = gfx || mir;
    VkBuffer grid_buf = VK_NULL_HANDLE, cb0_buf = VK_NULL_HANDLE;
    u64 grid_off = 0, cb0_off = 0;
    u32 cb0_range = 0;
    /* so does one whose storage buffers a draw's pending result covers: on the graphics queue, after that draw, it
       reads the result on the GPU instead of the compute queue waiting for it to land (one game: three a frame) */
    for (i = 0; i < ng && !gfx; i++) gfx = sa[i] && vk_buf_pending(sa[i], ss[i]);
    /* one of storage buffers alone, where the host traps guest memory, keeps them on the GPU (res_bind). On the compute
       queue each landed at the next dispatch that read it: one game's passes update the same buffers dispatch after
       dispatch, and waited for the GPU at nearly every one, about 14 frames a second on any machine */
    int resident = !gfx && own_traps();
    /* but not one that writes a range the CPU has made land lately: kept on the GPU, each read of it by the CPU trapped
       and waited for the GPU, and one game reads its compute results every frame (34,000 landings in two minutes, its
       frame rate down from 54 to 39). Such a dispatch runs on the compute queue as before, alongside the draws, its
       results landing where they are read. One whose results only later dispatches and draws read stays resident */
    for (int i = 0; i < ng && resident; i++) {
        u64 cpu = 0, run;
        if (!((p->si.gbuf_wmask >> i) & 1) || !sa[i]) continue;
        if ((run = gmmu_run(sa[i], ss[i], &cpu)) && vk_own_cpu_read(cpu, run, CS_CPU_READ_PRESENTS)) {
            resident = 0;
#if defined(SNX_TRACY)
            g_vk_cs_cpu_reads++; /* the loop exits with it: one a dispatch */
#endif
        }
    }
    /* One that isn't kept so runs on the graphics queue too where it reads a buffer on pages where the GPU owns bytes or
       watches them (memory/own.c, vk_buf_owned). On the compute queue, its read into the arena (gmem_read) copies the
       CPU's bytes on this thread, through the pool's mirror where a page is trapped, and first lands what the GPU owns.
       On the graphics queue the buffer cache reads it as it does for a draw, and copies owned bytes from their owner on
       the GPU. In one game, the CPU reads the compute results every frame, so they aren't resident, and every dispatch
       reads such a buffer: about 21 MB a present went into the arena that way. A buffer counts as read when a read
       below would copy it in: the program reads it, or writes it without a log */
    for (i = 0; i < ng && !gfx && !resident; i++)
        gfx = sa[i] && (((p->si.gbuf_rmask >> i) & 1) || !(p->si.nmarks && p->si.gbuf_mark[i])) &&
              vk_buf_owned(sa[i], ss[i]);
    /* A graphics-queue dispatch binds like a draw: staged inputs, results pending in staging (buffer.c's GfxOut),
       landed when the guest needs them or once their submit is done. Landing each one at once took a vk_finish per
       dispatch, about 9 a frame in one game. Its storage images are published over their guest bytes, GPU-owned
       (vk_surf_publish), and land at once only where they can't be */
    int deferred = gfx || resident;
    VkOwnRes* made[16] = {0};
    /* shared memory in a storage buffer: the one of the queue it records on, before the batch's chains are worked out
       (a bigger buffer for the compute queue lands the batch first) */
    VkDescriptorBufferInfo spill = {0};
    if (p->si.shared_spill && !cs_spill(p, d->indirect != 0, gx, gy, gz, gfx || resident, &spill)) {
        g_cs_skips[CS_SKIP_SHARED]++;
        return;
    }
    /* a read-only input inside a pending result of this batch is read from the arena on the GPU, after a barrier
       (multi-pass skinning reads what the pass before wrote); any other overlap lands the results first */
    i64 chain[16];
    for (int i = 0; i < ng; i++) {
        chain[i] = -1;
        if (!pend_hit(&g_pages, sa[i], ss[i])) continue;
        for (int k = 0; k < g_nout && !overlap; k++) {
            CsOut* o = &g_out[k];
            if (sa[i] >= o->addr + o->size || o->addr >= sa[i] + ss[i]) {
                if (vk_backing_overlap(sa[i], ss[i], o->addr, o->size)) overlap = 1;
                continue;
            }
            if (!((p->si.gbuf_wmask >> i) & 1) && g_recording && sa[i] >= o->addr && sa[i] + ss[i] <= o->addr + o->size)
                chain[i] = (i64)(o->off + (sa[i] - o->addr));
            else
                overlap = 1;
        }
    }
    if (deferred)
        for (int i = 0; i < ng; i++) chain[i] = -1; /* inputs come through vk_buf_get, which finds pending results */
    else {
        if (g_recording && g_ar_used + need > g_ar_cap && g_ar_want < (64ull << 20))
            g_ar_want *= 2; /* fewer, bigger batches */
        if (gfx || overlap || g_inflight) {
            cs_land();
            for (int i = 0; i < ng; i++) chain[i] = -1; /* the results are in memory now */
        } else if (g_nout + ng > 256 || g_ar_used + need > g_ar_cap) {
            cs_put_aside(); /* full: it runs while the next one records, and lands when its results are needed */
            for (int i = 0; i < ng; i++) chain[i] = -1; /* a new arena */
        }
        if (!g_recording && !arena_fit(need)) {
            g_cs_skips[CS_SKIP_RESOURCES]++;
            return;
        }
    }
    const u64 ar_from = g_ar_used; /* where the bindings start in the arena */

    VkDescriptorSet set;
    u64 setup_sub;
rebind:
    setup_sub = vk_submit_number();
    if (deferred) {
        vk_buf_writable_abort();
        set = vk_desc_alloc(g_vk.cs_dslayout);
        if (!set) {
            g_cs_skips[CS_SKIP_RESOURCES]++;
            return;
        }
    } else {
        VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                           .descriptorPool = g_dpool,
                                           .descriptorSetCount = 1,
                                           .pSetLayouts = &g_vk.cs_dslayout};
        if (vkAllocateDescriptorSets(g_vk.dev, &dai, &set) != VK_SUCCESS) {
            cs_land();
            if (!VK_OK(vkAllocateDescriptorSets(g_vk.dev, &dai, &set))) {
                g_cs_skips[CS_SKIP_RESOURCES]++;
                return;
            }
        }
    }
    VkWriteDescriptorSet w[SNX_VKB_END];
    VkDescriptorBufferInfo bi[80];
    VkDescriptorImageInfo ii[SH_MAXTEX + 8];
    Surf* images[8] = {0};
    Surf* biggest_tex = NULL; /* the largest image the program samples: a network's pass's picture, for its stand-in */
    u8* originals[8] = {0};
    VkBufferView bufimg_view[8] = {0};
    VkBuffer bufimg_buf[8] = {0};
    u64 bufimg_off[8] = {0};
    u32 nw = 0;
    for (int i = 0; i < 8; i++)
        if (p->si.cbuf_mask & (1u << i)) {
            u32 range = cs_cb_range(p, (u32)i), n = g_cbn[i] < range ? g_cbn[i] : range; /* the tail zeroed below */
            VkBuffer cbuf = g_ar;
            u64 o;
            u8* dst;
            if (deferred) {
                dst = vk_stage(range, vk_stage_align(), &cbuf, &o);
                if (!dst) {
                    g_cs_skips[CS_SKIP_RESOURCES]++;
                    return;
                }
            } else {
                o = arena_alloc(range);
                dst = g_ar_ptr + o;
            }
            if (g_cb_later >> i & 1 && deferred) {
                vk_render_end(); /* copies happen outside rendering passes */
                vk_guest_read(g_cb_at[i], n, dst, cbuf, o);
            } else {
                u32 unused;
                if (g_cb_later >> i & 1) cs_cb_read((u32)i, 0, &unused); /* the arena isn't a copy's target */
                memcpy(dst, g_cb[i], n);
            }
            memset(dst + n, 0, range - n);
            if (!i) {
                cb0_buf = cbuf;
                cb0_off = o;
                cb0_range = range;
            }
            bi[nw] = (VkDescriptorBufferInfo){cbuf, o, range};
            w[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                           .dstSet = set,
                                           .dstBinding = SNX_VKB_CB + i,
                                           .descriptorCount = 1,
                                           .descriptorType = vk_cbuf_type((u32)i),
                                           .pBufferInfo = &bi[nw]};
            nw++;
        }
    if (p->si.root_max) { /* an Ounce program's root tables, the bytes it reads (SNX_VKB_ROOT) */
        u32 range = vk_cb_range(p->si.root_max); /* a uniform buffer: the same checked step as a constant buffer */
        VkBuffer rbuf = g_ar;
        u64 o;
        u8* dst;
        if (deferred) {
            dst = vk_stage(range, vk_stage_align(), &rbuf, &o);
            if (!dst) {
                g_cs_skips[CS_SKIP_RESOURCES]++;
                return;
            }
        } else {
            o = arena_alloc(range);
            dst = g_ar_ptr + o;
        }
        memcpy(dst, d->root, p->si.root_max); /* only the real bytes; the rest of the step is zeroed, not read past */
        memset(dst + p->si.root_max, 0, range - p->si.root_max);
        bi[nw] = (VkDescriptorBufferInfo){rbuf, o, range};
        w[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                       .dstSet = set,
                                       .dstBinding = SNX_VKB_ROOT,
                                       .descriptorCount = 1,
                                       .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                       .pBufferInfo = &bi[nw]};
        nw++;
    }
    /* the program's write log (ShaderInfo.gbuf_mark): a deferred dispatch's written buffers land only the bytes the
       log gives, and every dispatch that marks must bind it, or the stores' atomic OR reads an unwritten descriptor
       (Xid 13). Part p is SH_WLOG_PART words, its flags first, at the program's own place in the log. In the mirror
       only the GPU reads it (vk_mirror_fold): in the GPU's memory (writelog.c) */
    VkWriteLog* log = NULL;
    if (p->si.nmarks && !(log = cs_log(p->si.nmarks, mir))) {
        g_cs_skips[CS_SKIP_RESOURCES]++;
        return;
    }
    u32 wseen = vk_ww_now(); /* before the inputs are read */
    /* in the mirror, brought up to date: what other work has pending there lands first. Where it can't be (no memory
       to bind there), the buffers take the copies, as without the mirror */
    VkBuffer mbuf[16];
    u64 moff[16];
    if (mir) {
        for (int i = 0; i < ng; i++)
            if (sa[i]) mirror_need_others(sa[i], ss[i]);
        for (int i = 0; i < ng && mir; i++)
            if (sa[i]) mir = vk_mirror_slice(sa[i], ss[i], &mbuf[i], &moff[i]);
        /* the copies' path reads the log on the CPU (land_logged): one in host memory */
        if (!mir && log && !(log = cs_log(p->si.nmarks, 0))) {
            g_cs_skips[CS_SKIP_RESOURCES]++;
            return;
        }
    }
    u64 so[16];
    VkBuffer bi_buf[16];
    int chained = 0;
    for (int i = 0; i < ng; i++) {
        VkBuffer sbuf = g_ar;
        u64 o;
        u32 srange = ss[i]; /* the bound range: a whole storage step where the arena zero-fills the tail below */
        int alias = -1;
        for (int k = 0; k < i && resident && alias < 0; k++)
            if (sa[k] && sa[k] == sa[i] && ss[k] == ss[i]) alias = k; /* one range bound twice names one buffer */
        if (mir) {
            if (sa[i]) {
                sbuf = mbuf[i];
                o = moff[i];
            } else if (!vk_buf_copy(0, ss[i], &sbuf, &o)) {
                vk_buf_writable_abort();
                g_cs_skips[CS_SKIP_STORAGE_BUFFER]++;
                return;
            }
            so[i] = o;
        } else if (resident && alias >= 0) {
            sbuf = bi_buf[alias];
            o = so[alias];
            so[i] = o;
        } else if (resident) {
            if (!res_bind(sa[i], ss[i], (p->si.gbuf_wmask >> i) & 1, &sbuf, &o, &made[i])) {
                res_unref_all(made, ng);
                g_cs_skips[CS_SKIP_STORAGE_BUFFER]++;
                return;
            }
            so[i] = o;
        } else if (deferred) {
            /* written: a pending result of its own, from its original bytes; read: the bytes draws would read,
               which may be an earlier draw's or dispatch's result on the GPU */
            int ok = (p->si.gbuf_wmask >> i) & 1
                         ? log && p->si.gbuf_mark[i]
                               ? vk_buf_copy_writable_logged(sa[i], ss[i], &sbuf, &o, 1, log, p->si.gbuf_mark[i] - 1u,
                                                             !((p->si.gbuf_rmask >> i) & 1))
                               : vk_buf_copy_writable(sa[i], ss[i], &sbuf, &o, 1)
                     : sa[i] ? vk_buf_get_strict(sa[i], ss[i], &sbuf, &o)
                             : vk_buf_copy(0, ss[i], &sbuf, &o);
            if (!ok) {
                vk_buf_writable_abort();
                g_cs_skips[CS_SKIP_STORAGE_BUFFER]++;
                return;
            }
            so[i] = o;
        } else {
            if (chain[i] >= 0) chained = 1;
            /* a chained buffer reads an earlier dispatch's in place: its range stays ss[i]. A fresh one spans a whole
               checked step, the tail zeroed, so reads past ss[i] in it are zero, not a neighbour's in the arena */
            if (chain[i] < 0) srange = vk_sb_round(ss[i]);
            o = so[i] = chain[i] >= 0 ? (u64)chain[i] : arena_alloc(srange);
            if (chain[i] >= 0)
                ; /* written by an earlier dispatch of the batch, read in place */
            /* read: its bytes copied in. So are those of one written and not logged: its result is what differs from
               them after the dispatch, and a store of the bytes zeroed in their place would differ from nothing */
            else if (sa[i] && (((p->si.gbuf_rmask >> i) & 1) || !(log && p->si.gbuf_mark[i]))) {
                gmem_read(sa[i], g_ar_ptr + o, ss[i]);
                memset(g_ar_ptr + o + ss[i], 0, srange - ss[i]);
            } else {
                if (sa[i]) gmem_need(sa[i], ss[i]); /* write-only: results pending there land, but nothing is read */
                memset(g_ar_ptr + o, 0, srange);
            }
        }
        bi_buf[i] = sbuf;
        bi[nw] = (VkDescriptorBufferInfo){sbuf, o, srange}; /* outputs still write back ss[i] bytes (g_out) */
        w[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                       .dstSet = set,
                                       .dstBinding = SNX_VKB_SSBO + i,
                                       .descriptorCount = 1,
                                       .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                       .pBufferInfo = &bi[nw]};
        nw++;
    }
    if (log) {
        /* the write log's buffer: the part each global buffer uses is in the program (gbuf_mark), so only this
           binding and no MBASE */
        bi[nw] = (VkDescriptorBufferInfo){vk_wlog_buffer(log), 0, vk_wlog_size(log)};
        w[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                       .dstSet = set,
                                       .dstBinding = SNX_VKB_WPAGES,
                                       .descriptorCount = 1,
                                       .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                       .pBufferInfo = &bi[nw]};
        nw++;
    }
    if (tables) {
        /* each pointer table window's base and length, at its buffer's slot: 16 vec4 of words (SNX_VKB_MBASE) */
        u32 mb[64] = {0};
        for (int i = 0; i < ng; i++)
            if (SH_GBUF_TABLE(p->si.gbuf_cbuf_off[i])) {
                mb[4 * i] = (u32)sa[i];
                mb[4 * i + 1] = (u32)(sa[i] >> 32);
                mb[4 * i + 2] = ss[i];
            }
        VkBuffer mbase = g_ar;
        u64 o = 0;
        u8* dst;
        if (deferred)
            dst = vk_stage(sizeof mb, vk_stage_align(), &mbase, &o);
        else {
            o = arena_alloc(sizeof mb);
            dst = g_ar_ptr + o;
        }
        if (!dst) {
            res_unref_all(made, ng);
            g_cs_skips[CS_SKIP_RESOURCES]++;
            cs_abandon_binding(originals);
            return;
        }
        memcpy(dst, mb, sizeof mb);
        snx_le32_array(dst, sizeof mb / 4); /* the shader reads the words little-endian */
        bi[nw] = (VkDescriptorBufferInfo){mbase, o, sizeof mb};
        w[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                       .dstSet = set,
                                       .dstBinding = SNX_VKB_MBASE,
                                       .descriptorCount = 1,
                                       .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                       .pBufferInfo = &bi[nw]};
        nw++;
    }
    VkCommandBuffer cb;
    if (gfx) {
        /* textures from the compute engine's headers; texture handles from its texture constant buffer bank. Their
           number types are what the program was keyed on (vk_tex_num). A depth target is sampled as a draw samples
           it, its depth (or with a compare, the comparison) through a view of its depth aspect: one game's fog
           lighting samples its sun's shadow cascades and another depth target, which read 0 as no texture */
        u64 tic_base = d->tex_pool, tsc_base = d->smp_pool;
        u32 tcb = d->tex_bank;
        int fmt_used = 0;
        i32 fmt[320] = {0}; /* SNX_FMT, std140: snx_ic[8] snx_tc[32] snx_ib[8] snx_tb[32], 16 bytes each */
        u32 memh[SH_MAXTEX] = {0}; /* the handles the program loads from memory */
        for (int i = 0; i < p->si.ntex && i < SH_MAXTEX; i++)
            if (p->si.tex[i].flags & SNX_TEX_MEMORY) {
                Sm86EvalIo io = {NULL, cs_memh_cbuf, vk_memh_mem};
                vk_memory_handles(&p->si, &io, memh);
                break;
            }
        for (int i = 0; i < p->si.ntex && i < SH_MAXTEX; i++) {
            ShTex* st = &p->si.tex[i];
            ShTex plain;
            if (st->shadow && (p->si.tex_dc_color_mask >> i & 1)) { /* compared in the program: a plain sampler */
                plain = *st;
                plain.shadow = 0;
                st = &plain;
            }
            u32 h = 0, h2 = 0;
            if (st->flags & SNX_TEX_MEMORY)
                h = memh[i];
            else {
                cs_cb_read(st->bindless ? (st->bl_cbuf & 7) : tcb, st->cbuf_off * 4, &h);
                if (st->bindless && st->bl2 && st->bl2_cbuf == SH_HANDLE_IMM)
                    h |= st->bl2_off;
                else if (st->bindless && st->bl2 && cs_cb_read(st->bl2_cbuf & 7, st->bl2_off * 4, &h2))
                    h |= h2;
            }
            u32 tic[8] = {0}, tsc[8] = {0};
            const u64 tic_at = tic_base + (u64)texture_handle_tic_id(h) * TEXTURE_POOL_ENTRY_BYTES;
            /* a handle from memory the program alone makes (SH_PROBE_NONE) names no header: no texture */
            const int headed = !(st->flags & SNX_TEX_MEMORY) || st->cbuf_off != SH_PROBE_NONE;
            if (headed) {
                vk_gmem_words(tic_at, tic, 8);
                vk_gmem_words(tsc_base + (u64)texture_handle_tsc_id(h) * TEXTURE_POOL_ENTRY_BYTES, tsc, 8);
            }
            VkImageViewType want = vk_tex_view_type(st);
            Surf* t = vk_tex_from_tic_guest(tic, st->flags & 1);
            /* a header that names no texture by itself reads the null texture, a raw load's too, and the dispatch goes
               on, as a draw's does */
            const int none = !t && headed && vk_tic_names_none(tic);
            /* a program fetching samples (flags bit 1) reads a multisampled image, others a single-sampled one: an
               image of other samples reads zeros, as a missing texture does */
            int ms = (st->flags & 2) != 0;
            if (t && ms != (t->msaa != 0)) t = NULL;
            if ((st->flags & 1) && !t && !none) {
                LOG_LIMIT(4,
                          "vulkan: a raw surface load's header %08x %08x %08x names no texture of 4-, 8- or 16-byte "
                          "color texels stored as they are: the dispatch is skipped\n",
                          tic[0], tic[2], tic[4]);
                g_cs_skips[CS_SKIP_TEXTURE]++;
                cs_abandon_binding(originals);
                return;
            }
            int num = st->flags & 1                      ? 1
                      : !((p->si.tex_int_mask >> i) & 1) ? 0
                      : ((p->si.tex_sint_mask >> i) & 1) ? 2
                                                         : 1;
            VkImageView v = t ? vk_tex_bind_view(t, want, tic, tsc, num) : VK_NULL_HANDLE;
            if (v && st->shadow && !t->f.depth)
                LOG_LIMIT(4,
                          "vulkan: compute %016llx compares texture %d (header format %02x) through a sampler on a "
                          "%ux%u surface of VkFormat %d, which has no depth: the compare's result is the driver's\n",
                          (unsigned long long)p->key, i, tic[0] & 0x7F, t->w, t->h, (int)t->f.vk);
            VkImageLayout sampled_layout =
                p->si.nimg ? VK_IMAGE_LAYOUT_GENERAL : VK_LAYOUT(SHADER_READ_ONLY_OPTIMAL);
            const Surf* sampled = v ? t : NULL; /* the texture whose own view is bound, for the sampler */
            if (v)
                vk_surf_use(vk_cmd(), t, sampled_layout, VK_SAMPLED_STAGES, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            else {
                v = vk_null_view(want, st->shadow ? 3 : num, ms); /* a compare's: the farthest depth, as a draw's */
                sampled_layout = VK_LAYOUT(SHADER_READ_ONLY_OPTIMAL);
            }
            if (t && v && (!biggest_tex || (u64)t->w * t->h > (u64)biggest_tex->w * biggest_tex->h)) biggest_tex = t;
            VkSampler smp =
                vk_tex_bind_sampler(tsc, tic, st, num, sampled, want, (int)(p->si.tex_minmax_mask >> i & 1));
            if (!v || !smp) { /* before any output is recorded: nothing of this dispatch lands */
                g_cs_skips[CS_SKIP_TEXTURE]++;
                cs_abandon_binding(originals);
                return;
            }
            if (none && !sampled && vk_null_header_first(tic_at))
                LOG("vulkan: compute %016llx texture %d (handle %08x) names %s at %llx (word 0 %08x): it reads the "
                    "null texture, %s, and the dispatch goes on\n",
                    (unsigned long long)p->key, i, h,
                    vk_tic_empty(tic) ? "an empty header" : "a header of no Vulkan format", (unsigned long long)tic_at,
                    tic[0], st->shadow ? "a depth of 1.0 to compare" : "zeros");
            ii[i] = (VkDescriptorImageInfo){smp, v, sampled_layout};
            w[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                             .dstSet = set,
                                             .dstBinding = SNX_VKB_TEX + i,
                                             .descriptorCount = 1,
                                             .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                             .pImageInfo = &ii[i]};
            fmt[(8 + i) * 4] = t ? (t->f.vk == VK_FORMAT_R16G16B16A16_SFLOAT || t->f.vk == VK_FORMAT_R16G16_SFLOAT ||
                                            t->f.vk == VK_FORMAT_R16_SFLOAT
                                        ? 1
                                    : t->f.bpp == 4 && !t->f.is_int ? 2
                                                                    : 0)
                                 : 0;
            fmt[(48 + i) * 4] = t && t->f.bpp ? t->f.bpp : 4;
            fmt_used = 1;
        }
        for (int i = 0; i < p->si.nimg; i++) {
            if (p->si.img[i].type == 1) continue; /* buffer images are bound below */
            const u32 off = p->si.img[i].cbuf_off;
            u32 h = 0, tic[8];
            if (!cs_cb_read(p->si.img[i].bindless ? (p->si.img[i].bl_cbuf & 7) : tcb, off * 4, &h)) {
                g_cs_skips[CS_SKIP_STORAGE_IMAGE]++;
                cs_abandon_binding(originals);
                return;
            }
            vk_gmem_words(tic_base + (h & 0xFFFFF) * 32ull, tic, 8);
            /* a slot with nothing bound (an empty header): a null descriptor (vk_null_descriptors), or else an empty
               image, which nothing writes back. One game's program that makes a texture's levels from its first has
               seven image slots, one for each level, and the game leaves those past the texture's last level empty
               (images 4 to 6 of a texture of 4 levels). Skipped whole for them, the dispatch left levels 1 to 3 zero,
               and the trilinear lookups of the texture drew a dark square under the game's kart */
            VkImageView null_view = VK_NULL_HANDLE;
            int null_slot = vk_tic_empty(tic) && vk_null_descriptors();
            Surf* null_image = vk_tic_empty(tic) && !null_slot
                                   ? vk_null_storage(vk_storage_image_type(&p->si, i), p->si.img[i].kind, &null_view)
                                   : NULL;
            if (null_image || null_slot) {
                if (null_image)
                    vk_surf_use(vk_cmd(), null_image, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                VK_STORAGE_IMAGE_ACCESS);
                ii[p->si.ntex + i] = (VkDescriptorImageInfo){VK_NULL_HANDLE, null_view, VK_IMAGE_LAYOUT_GENERAL};
                w[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                                 .dstSet = set,
                                                 .dstBinding = SNX_VKB_IMG + i,
                                                 .descriptorCount = 1,
                                                 .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                                 .pImageInfo = &ii[p->si.ntex + i]};
                continue;
            }
            Surf* t = vk_tex_from_tic_storage(tic);
            u64 image_bytes;
            VkImageView view = vk_storage_image_view(t, &p->si, i, &image_bytes);
            if (!view) {
                LOG_LIMIT(4, "vulkan: unsupported compute storage image (header word 0 %08x, kind %d, skipped)\n",
                          tic[0], p->si.img[i].kind);
                g_cs_skips[CS_SKIP_STORAGE_IMAGE]++;
                cs_abandon_binding(originals);
                return;
            }
            int seen = 0;
            for (int k = 0; k < i; k++)
                if (images[k] == t) {
                    seen = 1;
                    break;
                }
            if (!seen && !deferred) { /* a published image keeps no merge: its owner takes the span whole */
                originals[i] = malloc(image_bytes);
                if (!originals[i]) {
                    g_cs_skips[CS_SKIP_RESOURCES]++;
                    cs_abandon_binding(originals);
                    return;
                }
                gmem_read(t->gva, originals[i], image_bytes);
            }
            vk_surf_use(vk_cmd(), t, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                        VK_STORAGE_IMAGE_ACCESS);
            images[i] = t;
            ii[p->si.ntex + i] = (VkDescriptorImageInfo){VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
            w[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                             .dstSet = set,
                                             .dstBinding = SNX_VKB_IMG + i,
                                             .descriptorCount = 1,
                                             .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                             .pImageInfo = &ii[p->si.ntex + i]};
        }
        for (i = 0; i < p->si.nimg && i < 8; i++) {
            int alias;
            int k;
            VkBufferViewCreateInfo vci;
            if (p->si.img[i].type != 1) continue;
            /* the slots of one buffer (its loads and atomics, and its stores) view one copy, so each sees the
               others' writes as the console's would */
            alias = -1;
            for (k = 0; k < i && alias < 0; k++)
                if (bufimg_view[k] && bimg[k].gva == bimg[i].gva) alias = k;
            if (alias >= 0) {
                bufimg_off[i] = bufimg_off[alias];
                bufimg_buf[i] = bufimg_buf[alias];
                if (bimg[i].bytes > bimg[alias].bytes) bimg[i].bytes = bimg[alias].bytes;
            } else if (!bimg[i].gva) { /* zeros of its own, which land nowhere */
                u8* zeros;
                if (deferred)
                    zeros = vk_stage(bimg[i].bytes, vk_stage_align(), &bufimg_buf[i], &bufimg_off[i]);
                else {
                    bufimg_off[i] = arena_alloc(bimg[i].bytes);
                    bufimg_buf[i] = g_ar;
                    zeros = g_ar_ptr + bufimg_off[i];
                }
                if (!zeros) {
                    for (k = 0; k < i; k++)
                        if (bufimg_view[k]) vk_defer_buffer_view(bufimg_view[k]);
                    g_cs_skips[CS_SKIP_BUFFER_IMAGE]++;
                    cs_abandon_binding(originals);
                    return;
                }
                memset(zeros, 0, bimg[i].bytes);
            } else if (deferred) { /* a pending result, like a written storage buffer */
                if (!vk_buf_copy_writable(bimg[i].gva, (u32)bimg[i].bytes, &bufimg_buf[i], &bufimg_off[i], 1)) {
                    for (k = 0; k < i; k++)
                        if (bufimg_view[k]) vk_defer_buffer_view(bufimg_view[k]);
                    g_cs_skips[CS_SKIP_BUFFER_IMAGE]++;
                    cs_abandon_binding(originals);
                    return;
                }
            } else {
                bufimg_off[i] = arena_alloc(bimg[i].bytes);
                bufimg_buf[i] = g_ar;
                gmem_read(bimg[i].gva, g_ar_ptr + bufimg_off[i], bimg[i].bytes);
            }
            memset(&vci, 0, sizeof vci);
            vci.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO;
            vci.buffer = bufimg_buf[i];
            vci.format = bimg[i].fmt;
            vci.offset = bufimg_off[i];
            vci.range = bimg[i].bytes;
            if (!VK_OK(vkCreateBufferView(g_vk.dev, &vci, NULL, &bufimg_view[i]))) {
                for (k = 0; k < i; k++)
                    if (bufimg_view[k]) vk_defer_buffer_view(bufimg_view[k]); /* a draw may still use the set */
                g_cs_skips[CS_SKIP_BUFFER_IMAGE]++;
                cs_abandon_binding(originals);
                return;
            }
            memset(&w[nw], 0, sizeof w[nw]);
            w[nw].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[nw].dstSet = set;
            w[nw].dstBinding = SNX_VKB_IMGBUF + i;
            w[nw].descriptorCount = 1;
            w[nw].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
            w[nw].pTexelBufferView = &bufimg_view[i];
            nw++;
            if (!bimg[i].gva && vk_null_header_first(bimg_at[i]))
                LOG("vulkan: compute %016llx buffer image %d (handle %08x) names %s at %llx (word 0 %08x): it reads "
                    "zeros and its stores land nowhere, and the dispatch goes on\n",
                    (unsigned long long)p->key, i, bimg_h[i],
                    bimg_w0[i] ? "a header of no Vulkan format" : "an empty header", (unsigned long long)bimg_at[i],
                    bimg_w0[i]);
        }
        if (fmt_used) {
            VkBuffer fbuf = g_ar;
            u64 o;
            u8* dst;
            if (deferred) {
                dst = vk_stage(sizeof fmt, vk_stage_align(), &fbuf, &o);
                if (!dst) {
                    for (i = 0; i < p->si.nimg && i < 8; i++)
                        if (bufimg_view[i]) vk_defer_buffer_view(bufimg_view[i]);
                    g_cs_skips[CS_SKIP_RESOURCES]++;
                    cs_abandon_binding(originals);
                    return;
                }
            } else {
                o = arena_alloc(sizeof fmt);
                dst = g_ar_ptr + o;
            }
            memcpy(dst, fmt, sizeof fmt);
            snx_le32_array(dst, sizeof fmt / 4); /* the shader reads the words little-endian */
            bi[nw] = (VkDescriptorBufferInfo){fbuf, o, sizeof fmt};
            w[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                           .dstSet = set,
                                           .dstBinding = SNX_VKB_FMT,
                                           .descriptorCount = 1,
                                           .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                           .pBufferInfo = &bi[nw]};
            nw++;
        }
    }
    /* an indirect dispatch's grid, as the GPU holds it (a compute program's results that haven't landed where they
       are) */
    if (d->indirect && ((d->indirect & 3) || !vk_buf_get_at(d->indirect, 12, 4, &grid_buf, &grid_off))) {
        LOG_LIMIT(4, "vulkan: an indirect dispatch's grid at %llx can't be read\n", (unsigned long long)d->indirect);
        vk_buf_writable_abort();
        res_unref_all(made, ng);
        g_cs_skips[CS_SKIP_INPUTS_MOVED]++;
        return;
    }
    /* reading an input landed results and submitted: what was read before may be stale, as in a draw's setup */
    if (deferred && setup_sub != vk_submit_number()) {
        for (i = 0; i < p->si.nimg && i < 8; i++)
            if (bufimg_view[i]) {
                vk_defer_buffer_view(bufimg_view[i]);
                bufimg_view[i] = VK_NULL_HANDLE;
            }
        vk_buf_writable_abort();
        res_unref_all(made, ng);
        if (++retries < 4) goto rebind;
        g_cs_skips[CS_SKIP_INPUTS_MOVED]++;
        return;
    }
    /* the bindings within what the space check counted: more is a binding it missed, which at the arena's end
       would pass it (arena_alloc) */
    if (!deferred && g_ar_used > ar_from + need) {
        g_cs_arena_short++;
        LOG_LIMIT(4,
                  "vulkan: a compute dispatch's bindings took %llu bytes of the arena, where its space check counted "
                  "%llu\n",
                  (unsigned long long)(g_ar_used - ar_from), (unsigned long long)need);
    }
    /* the outputs, once every input is read (an input can alias another storage buffer's output) */
    for (int i = 0; i < ng && !deferred; i++)
        if (((p->si.gbuf_wmask >> i) & 1) && sa[i]) {
            /* a logged result needs no original bytes: its log gives what its dispatch wrote */
            VkWriteLog* l = log && p->si.gbuf_mark[i] ? log : NULL;
            if (l)
                vk_wlog_ref(l);
            else
                memcpy(g_org + so[i], g_ar_ptr + so[i], ss[i]);
            g_out[g_nout++] = (CsOut){sa[i], so[i], ss[i], l, l ? p->si.gbuf_mark[i] - 1u : 0, wseen};
            pend_add(&g_pages, sa[i], ss[i], 1);
        }
    /* buffer images land like storage buffers: only the bytes the dispatch changed are written back */
    for (i = 0; i < p->si.nimg && i < 8 && !deferred; i++) {
        int alias = 0;
        int k;
        for (k = 0; k < i; k++) alias |= bufimg_view[k] && bufimg_off[k] == bufimg_off[i];
        if (bufimg_view[i] && bimg[i].gva && !alias && g_nout < 256) {
            memcpy(g_org + bufimg_off[i], g_ar_ptr + bufimg_off[i], bimg[i].bytes);
            g_out[g_nout].addr = bimg[i].gva;
            g_out[g_nout].off = bufimg_off[i];
            g_out[g_nout].size = bimg[i].bytes;
            g_out[g_nout].log = NULL;
            g_nout++;
            pend_add(&g_pages, bimg[i].gva, bimg[i].bytes, 1);
        }
    }
    if (spill.buffer) {
        bi[nw] = spill;
        w[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                       .dstSet = set,
                                       .dstBinding = SNX_VKB_SSBO + SH_SHARED_SPILL,
                                       .descriptorCount = 1,
                                       .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                       .pBufferInfo = &bi[nw]};
        nw++;
    }
    if (gfx || resident) {
        vk_render_end();
        cb = vk_cmd();
    } else {
        if (!g_recording) {
            VkCommandBufferBeginInfo b = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                          .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            VK_OK(vkBeginCommandBuffer(g_ccb, &b));
            g_recording = 1;
            vk_gpuprof_compute_begin(&g_ops, g_ccb);
        }
        cb = g_ccb;
    }
    vkUpdateDescriptorSets(g_vk.dev, nw, w, 0, NULL);
    if (resident)
        vk_all_barrier_by(VK_BAR_COMPUTE, cb); /* the copies into its buffers, and earlier work on them, before it */
    /* its queue's shared memory buffer, after the dispatch before that used it */
    if (spill.buffer) {
        VkMemoryBarrier2 smb = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
        VkDependencyInfo sdi = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &smb};
        rec_CmdPipelineBarrier2(cb, &sdi);
    }
    if (chained) {
        VkMemoryBarrier2 cmb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                                .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT};
        VkDependencyInfo cdi = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &cmb};
        rec_CmdPipelineBarrier2(cb, &cdi);
    }
    if (d->indirect && cb0_buf && cb0_range >= 0x20c) {
        /* the grid into bank 0's dispatch size too, on the GPU, after whatever wrote it */
        VkBufferCopy gc = {grid_off, cb0_off + 0x200, 12};
        vk_all_barrier_by(VK_BAR_COMPUTE, cb);
        rec_CmdCopyBuffer(cb, grid_buf, cb0_buf, 1, &gc);
        vk_all_barrier_by(VK_BAR_COMPUTE, cb);
    }
    if (mir) { /* after the earlier programs' writes of the mirror, which it may read or write again */
        VkMemoryBarrier2 mmb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                                .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                .dstAccessMask =
                                    VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
        VkDependencyInfo mdi = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mmb};
        rec_CmdPipelineBarrier2(cb, &mdi);
    }
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->p);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_vk.cs_playout, 0, 1, &set, 0, NULL);
    /* A network's pass, stood in for (setting tensor_standin): the picture the network sampled, filtered into the
       image this pass would save, and no dispatch at all for the passes whose arithmetic only makes more of the
       network's own pictures. Its ten passes of a frame are 40 ms of a title's */
    int skip = 0;
    if (g_settings.tensor_standin && !mir && cs_tensor_program(d->code, d->code_bytes)) {
        Surf* out = cs_largest_image(images, p->si.nimg);
        if (biggest_tex) vk_tensor_remember(biggest_tex); /* the pass that samples the picture carries it on */
        /* The stand-in replaces the pass only where it can write every image the pass would: one image, and no buffer
           of the game's (a counter, an indirect grid, a semaphore the guest waits on). Anything else runs as it is,
           and so does a pass the copy could not be recorded for */
        int stood = 0;
        if (out && !d->indirect && !p->si.gbuf_wmask && cs_image_is_only(out, images, p->si.nimg) &&
            cs_no_buffer_image(&p->si))
            stood = vk_tensor_standin(cb, out);
        skip = stood != 0;
        if (skip) g_cs_standins++;
        LOG_LIMIT(16,
                  "vulkan: program %016llx multiplies with the tensor core's matrices (a network's pass), its input "
                  "%dx%d of %d and the image it saves %dx%d of %d: %s\n",
                  (unsigned long long)p->key, biggest_tex ? (int)biggest_tex->w : 0,
                  biggest_tex ? (int)biggest_tex->h : 0, biggest_tex ? (int)biggest_tex->f.vk : -1,
                  out ? (int)out->w : 0, out ? (int)out->h : 0, out ? (int)out->f.vk : -1,
                  skip ? "the picture it would make, in one pass" : "the pass runs as it is: its copy was not made");
    }
    if (!skip) {
        if (d->indirect) {
            rec_CmdDispatchIndirectKey(cb, grid_buf, grid_off, p->key, pa);
        } else {
            vk_ck(cb, VK_CK_DISPATCH, gx, gy, gz, 0);
            rec_CmdDispatchKey(cb, gx, gy, gz, p->key, pa);
        }
    }
    if (mir) { /* the bytes its log gives into the mirror's mask, for the submit's harvest to land */
        VkMirFold f[16];
        u32 nf = 0;
        for (int i = 0; i < ng; i++)
            if (p->si.gbuf_mark[i] && sa[i]) f[nf++] = (VkMirFold){mcpu[i], ss[i], p->si.gbuf_mark[i] - 1u};
        u32 cleared = vk_mirror_fold(cb, vk_wlog_buffer(log), vk_wlog_size(log), f, nf);
        vk_wlog_clear(cb, log, cleared); /* in the GPU's memory (cs_log): the folds were its only readers */
        vk_wlog_ready(log);     /* clear again from here on in this queue's commands: the next dispatch's too */
    }
    if (log) { /* recorded: the dispatch's reference goes with the work that writes the log */
        g_cs_spare = NULL;
        if (gfx || resident)
            vk_buf_log_retire(log);
        else {
            if (g_nlogs == g_caplogs) {
                u32 cap = g_caplogs ? g_caplogs * 2 : 64;
                VkWriteLog** grown = realloc(g_logs, (size_t)cap * sizeof *grown);
                if (!grown) fatal("Out of memory keeping a write log");
                g_logs = grown;
                g_caplogs = cap;
            }
            g_logs[g_nlogs++] = log;
        }
    }
    if (resident) {
        vk_all_barrier_by(VK_BAR_COMPUTE, cb); /* its writes before what reads them next */
        for (int i = 0; i < ng; i++) {
            if (!(((p->si.gbuf_wmask >> i) & 1) && sa[i])) continue;
            if (made[i])
                res_publish(sa[i], ss[i], made[i]);
            else
                res_wrote(sa[i], ss[i]);
            /* what is built from these bytes (buffers, textures) takes the new ones */
            gpu_mem_written_by(sa[i], ss[i], GPU_WRITE_COMPUTE, 0, 0);
        }
        res_unref_all(made, ng);
        g_vk_dispatches++;
        return;
    }
    if (deferred) {
        /* pending from here: the submit copies them where the host reads them (vk_buf_host_barrier). Submitted at
           once, the GPU runs it while the stream goes on, and a reader of its results waits for that submit alone,
           not for the draws recorded after it: one game writes command lists with a dispatch and fetches
           them a little later (a GPFIFO entry with SYNC), once a frame */
        const u64 staged_before = vk_buf_commits_staged();
        vk_uma_writer(p->key);
        vk_buf_writable_commit();
        vk_uma_writer(0);
        const int staged = vk_buf_commits_staged() != staged_before;
        for (i = 0; i < p->si.nimg && i < 8; i++)
            if (bufimg_view[i]) vk_defer_buffer_view(bufimg_view[i]);
        /* the storage images' texels over their guest bytes, after the dispatch on the GPU */
        for (i = 0; i < p->si.nimg && i < 8; i++) {
            int seen = 0;
            for (int k = 0; k < i && !seen; k++) seen = images[k] == images[i];
            if (!images[i] || seen) continue;
            vk_surf_wrote(images[i]);
            if (!vk_surf_publish(images[i]))
                vk_surf_flush(images[i], NULL);
            else
                vk_surf_stored(images[i]); /* a texture over its memory takes its texels on the GPU */
        }
        g_vk_dispatches++;
        /* Not one in the GPU mirror: its results land only where the CPU first touches them, and that read submits
           what is open (vk_mirror_mem_need's finish). Submitted each, one game's Ounce programs made about 300
           submissions a present, each with a harvest of the mirror, and the GPU idled between them */
        if (mir) return;
        /* On unified memory a dispatch with nothing staged for the host waits in the submission being recorded for
           the end of the game's GPU submission (vk_release_submit) or whatever submits first, as the console's GPU
           runs what a flush handed it. Submitted each, one game's battle map made 350 to 390 submissions a present
           by the GPU profiler, and 22 to 24 so. A program a CPU reader waited for while its writes were still
           unsubmitted (vk_uma_read_soon) is submitted at once, as above. A draw's result pending in that submission
           is no reason to submit: what reads one on the GPU copies it there (owned.c's pending_gpu_read). Submitted
           for them, another game's battle made about 70 submissions a present, with the GPU idle between them.
           Where guest memory is copied, a dispatch that staged no result for the host waits the same way: its storage
           images are published over their guest bytes, GPU-owned, and a CPU access to them submits what is open
           first (owned.c's own_wait). Submitted each, a scene that fills its compute textures a level a dispatch made
           129 submissions a present on a discrete GPU, the graphics queue idle 2.4 ms a present between them. Where
           unified memory stages storage as the copies' path does (vk_uma_storage_copied), a dispatch that staged a
           result submits as there: held for the next, one game's world submitted on the 1 ms timer, with the GPU idle
           2.25 ms a present waiting for those commands, and ran at 74 frames a second against 85 */
        if (((vk_uma() && !vk_uma_storage_copied()) || !staged) && !vk_uma_read_soon(p->key)) {
            g_vk_cs_open = vk_submit_number();
            g_vk_cs_left++;
            return;
        }
        vk_submit(VK_NULL_HANDLE, 0, VK_NULL_HANDLE);
        return;
    }
    /* results visible to the host */
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                           .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                           .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    rec_CmdPipelineBarrier2(cb, &di);
    g_vk_dispatches++;
    if (gfx) {
        /* everything before it on the graphics queue runs first; then its results land at once */
        vk_devmem_flush(g_ar_mem, 0, VK_WHOLE_SIZE); /* the arena may not be host coherent */
        vk_finish();
        vk_devmem_invalidate(g_ar_mem, 0, VK_WHOLE_SIZE);
        g_landing = 1;
        cs_write_back(g_ar_mem, g_ar_ptr, g_org, g_out, g_nout); /* a logged result has no original bytes in g_org */
        logs_unref(g_logs, &g_nlogs);
        outs_pages(g_out, g_nout, -1);
        for (i = 0; i < p->si.nimg && i < 8; i++)
            if (bufimg_view[i]) vkDestroyBufferView(g_vk.dev, bufimg_view[i], NULL);
        for (int i = 0; i < p->si.nimg; i++) {
            if (!images[i]) continue; /* a buffer image, landed with the outputs */
            int seen = 0;
            for (int k = 0; k < i; k++)
                if (images[k] == images[i]) {
                    seen = 1;
                    break;
                }
            if (seen) continue;
            vk_surf_wrote(images[i]);
            vk_surf_flush(images[i], originals[i]);
        }
        for (int i = 0; i < p->si.nimg; i++) free(originals[i]);
        g_nout = 0;
        g_ar_used = 0;
        vkResetDescriptorPool(g_vk.dev, g_dpool, 0);
        g_landing = 0;
        return;
    }
    cs_any_update();
}
