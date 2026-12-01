/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* One gap of the graphics queue split by what the CPU was doing in it (gpuprof.c's idle report), on the CPU's clock */
#ifndef SNX_VK_GPUPROF_GAP_H
#define SNX_VK_GPUPROF_GAP_H
#include <stdint.h>

typedef struct {
    uint64_t before; /* from the last end until the submit: the GPU had nothing to do */
    uint64_t queued; /* from the submit until the start: semaphores, the recording thread */
    /* the part of before after the submission's begin, up to its own GPU time: the GPU idled while commands it could
       have run were recorded and not submitted, what submitting them as they were recorded could have run */
    uint64_t fill;
} VkGpGap;

/* The gap before a submission that began recording at cpu0, was submitted at cpu and ran on the GPU from b to e, the
   last one having ended at last_end. All zero when it started before last_end (no gap) */
static inline VkGpGap vk_gpuprof_gap(uint64_t last_end, uint64_t cpu0, uint64_t cpu, uint64_t b, uint64_t e) {
    VkGpGap g = {0, 0, 0};
    if (!last_end || b <= last_end) return g;
    const uint64_t cut = cpu < last_end ? last_end : cpu > b ? b : cpu, from = cpu0 > last_end ? cpu0 : last_end;
    g.before = cut - last_end;
    g.queued = b - cut;
    g.fill = cut > from ? cut - from : 0;
    if (e > b && g.fill > e - b) g.fill = e - b;
    if (e <= b) g.fill = 0;
    return g;
}

/* The part of a span of the GPU's, [b, e), after t */
static inline uint64_t vk_gpuprof_after(uint64_t t, uint64_t b, uint64_t e) {
    return e <= b || e <= t ? 0 : e - (b > t ? b : t);
}

/* A span of the GPU's by the millisecond around t: bins[VK_GP_BINS_BEFORE] takes its nanoseconds in the millisecond
   that starts at t, the one before it the millisecond that ends there. What lies before the first bin goes into it,
   what lies after the last into that one, so the bins always sum to the span */
enum { VK_GP_BINS_BEFORE = 26, VK_GP_BINS = 32 };
static inline void vk_gpuprof_bins(uint64_t bins[VK_GP_BINS], uint64_t t, uint64_t b, uint64_t e) {
    const uint64_t ms = 1000000;
    for (int i = 0; i < VK_GP_BINS && b < e; i++) {
        /* the bin ends k ms after t, the last one past any span; a t under the bins' reach starts them at 0 */
        const int k = i + 1 - VK_GP_BINS_BEFORE;
        const uint64_t back = k < 0 ? (uint64_t)-k * ms : 0;
        const uint64_t end = i == VK_GP_BINS - 1 ? e : k < 0 ? (t > back ? t - back : 0) : t + (uint64_t)k * ms;
        if (end <= b) continue;
        bins[i] += (end < e ? end : e) - b;
        b = end < e ? end : e;
    }
}
#endif
