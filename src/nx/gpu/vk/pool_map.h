/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The pool map of bindless textures that programs read on the GPU (pool_map_gpu.c, the setting pool_map) */
#ifndef SNX_VK_POOL_MAP_H
#define SNX_VK_POOL_MAP_H
#include "nx/gpu/vk/vk.h"

/* The pool map that SM86 programs read (pool_map_gpu.c, the setting pool_map). vk_pool_gpu_draw at a draw's first
   stage that reads it: the pages, directories and header of the draw's pools as the draw's records hold them, written
   into this frame's arena where they changed, with the arena's address and the header's word index; 0 where it has
   no map (the arena full, no memory), and the draw's slots take their words. vk_pool_gpu_take: whether the record of
   the handle holds view in class cls and smp (shadow: the depth compare sampler), as the draw's map does, with view's
   slot; vk_pool_gpu_learn: the record holds them from now, for later draws. vk_pool_gpu_empty: the empty map, which a
   draw that reads none names */
enum {
    VK_POOL_GPU_MAP,     /* a slot through the map */
    VK_POOL_GPU_MISS,    /* its own word: the record did not hold its view and sampler, or the draw changed it */
    VK_POOL_GPU_HANDLE,  /* a handle from memory or an indexed table (the program reads its word) */
    VK_POOL_GPU_VIEW,    /* a view of another surface (a copy, a feedback loop) or another layout */
    VK_POOL_GPU_PAST,    /* a handle past a pool's limit */
    VK_POOL_GPU_COMPARE, /* a depth compare of a colour texture, which the program takes with the plain sampler */
    VK_POOL_GPU_NONE,    /* no map for the draw */
    VK_POOL_GPU_WHY_N
};
typedef struct {
    u64 why[VK_POOL_GPU_WHY_N];
    u64 learned, conflicts, forgotten, pages_written, words_written, versions, full, switches, gpu_bytes;
} VkPoolGpuCounts;
typedef struct {
    VkImageView view[SH_MAP_CLASSES];
    u16 slot[SH_MAP_CLASSES];
    u8 any;
} VkPoolGpuTic;
typedef struct {
    VkSampler smp[2];
    u16 slot[2];
} VkPoolGpuTsc;
typedef struct {
    int made, null_written, stale;
    _Atomic u32 gone_any;
    u64 frame, full_frame, gen;
    u64 address[VK_FRAMES];
    u32 slot, header;
    VkPoolGpuTic* const* tic;
    VkPoolGpuTsc* const* tsc;
    const u8* tic_dirty;
    const u8* tsc_dirty;
    VkPoolGpuCounts n;
} VkPoolGpuPub;
extern VkPoolGpuPub g_vk_pg_pub;
static inline int vk_pool_gpu_same_fast(u64 frame, u64 address, u32 header) {
    return g_vk_pg_pub.made > 0 && g_vk_pg_pub.null_written && !g_vk_pg_pub.stale &&
           !atomic_load_explicit(&g_vk_pg_pub.gone_any, memory_order_acquire) && g_vk_pg_pub.frame == frame &&
           g_vk_pg_pub.full_frame != frame + 1 && g_vk_pg_pub.address[g_vk_pg_pub.slot] == address &&
           g_vk_pg_pub.header == header;
}
static inline int vk_pool_gpu_take_fast(u32 handle, u32 cls, int shadow, VkImageView view, VkSampler smp,
                                        u32* image_slot) {
    if (atomic_load_explicit(&g_vk_pg_pub.gone_any, memory_order_acquire) || !g_vk_pg_pub.tic) return 0;
    const u32 tic = handle & 0xFFFFFu, tsc = (handle >> 20) & 0xFFFu;
    const u32 tp = tic >> SH_MAP_PAGE_SHIFT, sp = tsc >> SH_MAP_PAGE_SHIFT;
    const VkPoolGpuTic* page = g_vk_pg_pub.tic[tp];
    const VkPoolGpuTsc* spage = g_vk_pg_pub.tsc[sp];
    if (!page || !spage || g_vk_pg_pub.tic_dirty[tp] || g_vk_pg_pub.tsc_dirty[sp]) return 0;
    const VkPoolGpuTic* r = &page[tic & ((1u << SH_MAP_PAGE_SHIFT) - 1)];
    const VkPoolGpuTsc* s = &spage[tsc & ((1u << SH_MAP_PAGE_SHIFT) - 1)];
    if (r->view[cls] != view || !r->slot[cls] || s->smp[shadow] != smp || !s->slot[shadow]) return 0;
    *image_slot = r->slot[cls];
    return 1;
}
static inline u64 vk_pool_gpu_gen_fast(void) {
    return atomic_load_explicit(&g_vk_pg_pub.gone_any, memory_order_acquire) ? 0 : g_vk_pg_pub.gen + 1;
}
static inline void vk_pool_gpu_count_fast(int why) {
    if (why >= 0 && why < VK_POOL_GPU_WHY_N) g_vk_pg_pub.n.why[why]++;
}
int vk_pool_gpu_draw(u64 tex_pool, u32 tex_max, u64 smp_pool, u32 smp_max, u64* address, u32* header);
int vk_pool_gpu_same(u64 frame, u64 address, u32 header);
int vk_pool_gpu_take(u32 handle, u32 cls, int shadow, VkImageView view, VkSampler smp, u32* image_slot);
void vk_pool_gpu_learn(u32 handle, u32 cls, int shadow, VkImageView view, VkSampler smp, u32 image_slot,
                       u32 sampler_slot);
u64 vk_pool_gpu_empty(u32* header);
void vk_pool_gpu_view_gone(VkImageView v);
void vk_pool_gpu_count(int why);
/* a number that moves with each change that can change a take's outcome (vk_pool_gpu_take): a record, a page's dirty
   mark, the frame's map. 0 while views that went wait to be taken in, where no take holds */
u64 vk_pool_gpu_gen(void);
void vk_pool_gpu_counts(VkPoolGpuCounts* c);
void vk_pool_gpu_forget(void);
void vk_pool_gpu_log(u64 presents);
#endif
