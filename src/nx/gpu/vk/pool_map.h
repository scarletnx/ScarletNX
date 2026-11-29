/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The pool map of bindless textures in shadow mode (docs/dev/draw-cost.md, item 7, step 3; the setting
   pool_map_shadow). A record for each TIC index of a texture pool, a sampler record for each TSC index of a sampler
   pool, each with a valid bit. A slot's resolve fills an invalid record. Events clear a record: its header written (by
   the CPU, by the GPU, or a result pending over it), the surface table changed at its texture's address or at the target
   it crops (surf_changed, which a freed surface moves too), a new draw to the target it crops, the scale, an image swap
   of its texture and a view of its record destroyed. The renderer still draws through its resolves: the map only
   compares a valid record with each resolve, and counts what agrees and what does not, by cause. All on the CPU, under
   vk_lock. With the setting off, the renderer calls none of this in a draw, and the events return at once */
#ifndef SNX_VK_POOL_MAP_H
#define SNX_VK_POOL_MAP_H
#include "nx/gpu/vk/vk.h"

/* what today's resolve gave a slot */
typedef struct {
    const Surf* t;          /* the texture, NULL for none */
    const u32* tic;         /* its two headers, 8 words each */
    const u32* tsc;
    const Surf* over;       /* the target the texture crops or copies (render.c TexOver), NULL for none */
    u32 over_wgen;          /* that target's write generation then */
    int keepable;           /* the texture memo keeps it: a record may hold it */
    VkImageView view;       /* the view the slot binds of t itself, VK_NULL_HANDLE for none or another surface's */
    u32 view_kind;          /* how the slot reads it (view type and number kind): another kind compares no view */
} PoolSlot;
/* why a record and a resolve differ, or why a record was cleared */
enum { POOL_DIFF_SURFACE, POOL_DIFF_HEADER, POOL_DIFF_SAMPLER, POOL_DIFF_OVER, POOL_DIFF_VIEW, POOL_DIFF_N };
enum { POOL_CLEAR_HEADER, POOL_CLEAR_SURFACE, POOL_CLEAR_DRAWN, POOL_CLEAR_SCALE, POOL_CLEAR_SWAP, POOL_CLEAR_VIEW,
       POOL_CLEAR_N };
typedef struct {
    u64 agree, samplers_agree; /* valid records the resolve agreed with */
    u64 differ[POOL_DIFF_N];
    u64 filled, unkept, past; /* records filled, resolves no record may hold, handles past a pool's limit */
    u64 cleared[POOL_CLEAR_N];
} PoolMapCounts;

/* slot's resolve of handle, with the draw's pools and their limits: compared with the valid records, or filled into
   them (vk_lock held, the setting on) */
void vk_pool_map_slot(u64 tex_pool, u32 tex_max, u64 smp_pool, u32 smp_max, u32 handle, const PoolSlot* slot);
/* events from outside a draw (they return at once with the setting off) */
void vk_pool_map_swapped(const Surf* t);    /* t's image is another one now: its views are gone */
void vk_pool_map_view_gone(VkImageView v);  /* v is destroyed */
void vk_pool_map_counts(PoolMapCounts* c);
void vk_pool_map_log(u64 presents);         /* the counts since the last line, with vk_render_stats_log */
/* tests: whether the record of TIC index of the texture pool at tex_pool is valid now (the events taken in first) */
int vk_pool_map_valid(u64 tex_pool, u32 index);
void vk_pool_map_forget(void);              /* every record cleared and every pool forgotten */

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
int vk_pool_gpu_draw(u64 tex_pool, u32 tex_max, u64 smp_pool, u32 smp_max, u64* address, u32* header);
int vk_pool_gpu_take(u32 handle, u32 cls, int shadow, VkImageView view, VkSampler smp, u32* image_slot);
/* t: the texture the slot's view is of, which the record vouches for (pool_map_skip) */
void vk_pool_gpu_learn(u32 handle, u32 cls, int num, int shadow, VkImageView view, VkSampler smp, u32 image_slot,
                       u32 sampler_slot, const Surf* t);
/* pool_map_skip, the shadow of a valid record's skip: what cleared a record, and why a claim was wrong */
enum {
    POOL_SKIP_EV_NONE,    /* never valid */
    POOL_SKIP_EV_GPU,     /* a GPU-side write over its texture or header (the watch by GPU address, a draw, a copy) */
    POOL_SKIP_EV_SURFACE, /* a surface made or freed there */
    POOL_SKIP_EV_PENDING, /* a result pending there, or the pages under results remapped */
    POOL_SKIP_EV_CPU,     /* a CPU write, at a new write epoch */
    POOL_SKIP_EV_VIEW,    /* its view destroyed */
    POOL_SKIP_EV_SWAP,    /* its texture's image swapped (moved, hosted, made again in another format) */
    POOL_SKIP_EV_ALL,     /* every record: the page tables changed, the queue ran over, an event too wide */
    POOL_SKIP_EV_N
};
enum {
    POOL_SKIP_WRONG_UNTAKEN, /* the record did not hold the slot's view and sampler */
    POOL_SKIP_WRONG_TEXTURE, /* the slot resolved another texture */
    POOL_SKIP_WRONG_LOADED,  /* the same texture loaded again, or another image or lowest level */
    POOL_SKIP_WRONG_TAKEN,   /* a drawn target taken into it */
    POOL_SKIP_WRONG_N
};
typedef struct {
    u64 right, wrong[POOL_SKIP_WRONG_N], unclaimed[POOL_SKIP_EV_N], cleared[POOL_SKIP_EV_N];
    u64 events, epochs, asked, ask_full, take_ns, ask_ns;
} PoolSkipCounts;
/* t's image is another one now (vk_pool_map_swapped): the records over its memory are cleared at once, as the swap
   can come in a draw's own resolve, after the draw took the events in. Under vk_lock */
void vk_pool_gpu_swapped(const Surf* t);
/* an event over [gva, gva + n) by GPU address (POOL_SKIP_EV_*), from any thread: taken in at the next draw */
void vk_pool_gpu_event(u64 gva, u64 n, u32 why);
/* a mapped slot's own outcome (took: through the map, with texture t), against what its valid record claimed */
void vk_pool_gpu_judge(u32 handle, u32 cls, int num, int shadow, VkImageView view, VkSampler smp, int took,
                       const Surf* t);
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
