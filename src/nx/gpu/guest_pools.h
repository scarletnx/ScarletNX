/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The guest's memory pools, as a front end that has them makes them (NVN's memory pools): each one's range of GPU
   addresses. The renderer has no part in a pool's life, and reads them here to measure how much of each its draws
   bind as buffers. A front end without pools (a game that writes its own command buffers) adds none. */
#ifndef SNX_GPU_GUEST_POOLS_H
#define SNX_GPU_GUEST_POOLS_H
#include <stdatomic.h>
#include "common/cpu/aarch64/cpu.h"

typedef struct {
    u64 gva, size;
    int virtual; /* it reserves its addresses only: mapping requests fill it */
} GpuPool;

/* a pool made at gva, and the pool at gva gone. From any thread */
void gpu_pool_add(u64 gva, u64 size, int virtual);
void gpu_pool_remove(u64 gva);
/* the live pools copied to out, cap at most, in no order: how many there are */
u32 gpu_pools(GpuPool* out, u32 cap);

/* The generation of the GPU's mappings: it moves at the end of each change of the GMMU or of guest memory that a GPU
   mapping shows (the renderer's mapping_end, under vk_lock), never 0. A translation made while it had a value holds
   while it has the same value. From any thread */
extern _Atomic u32 g_gpu_map_gen;
u32 gpu_map_gen(void);
static inline u32 gpu_map_gen_fast(void) { return atomic_load_explicit(&g_gpu_map_gen, memory_order_acquire); }
void gpu_map_changed(void);

/* The guest (CPU) address of [gva, gva + len) where those bytes map to one run of guest memory, 0 where they do not,
   and the generation of the mappings it holds for in *gen (option B of docs/dev/draw-path-rewrite.md: a front end's
   binds translated at the bind). It asks an index of the pools by GPU address first: each pool whose whole range is
   one run, made again when a pool is made or gone or the mappings change. Else it walks the GMMU. *how: 1 the index,
   2 the GMMU, 0 neither. Each thread has its own index */
u64 gpu_pool_cpu(u64 gva, u64 len, u32* gen, int* how);
#endif
