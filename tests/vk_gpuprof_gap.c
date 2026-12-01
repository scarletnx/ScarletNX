/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* A gap of the graphics queue split as vk_gpu_profile reports it (gpu/vk/gpuprof_gap.h): the GPU idle before the
   submit, after it, and the part a submission's commands waited recorded and not submitted, up to its GPU time; and
   the frame's tail: a span's part after the present's submit, and a span by the millisecond around it */
#include <stdio.h>
#include "nx/gpu/vk/gpuprof_gap.h"

static int g_failures;
static void check(const char* what, VkGpGap g, uint64_t before, uint64_t queued, uint64_t fill) {
    if (g.before == before && g.queued == queued && g.fill == fill) return;
    g_failures++;
    printf("FAIL %s: before %llu queued %llu fill %llu, expected %llu %llu %llu\n", what, (unsigned long long)g.before,
           (unsigned long long)g.queued, (unsigned long long)g.fill, (unsigned long long)before,
           (unsigned long long)queued, (unsigned long long)fill);
}

static void check_u64(const char* what, uint64_t got, uint64_t expected) {
    if (got == expected) return;
    g_failures++;
    printf("FAIL %s: %llu, expected %llu\n", what, (unsigned long long)got, (unsigned long long)expected);
}

int main(void) {
    /* last end 100; begun 120, submitted 150, ran 160-200: idle 50 before the submit, 10 queued, 30 of it recorded */
    check("begun inside the gap", vk_gpuprof_gap(100, 120, 150, 160, 200), 50, 10, 30);
    /* begun before the last one ended: the whole gap before the submit held commands */
    check("begun before the gap", vk_gpuprof_gap(100, 40, 150, 160, 220), 50, 10, 50);
    /* begun after its submit can't be (the clocks): no fill, the gap still split */
    check("begun at the submit", vk_gpuprof_gap(100, 150, 150, 160, 200), 50, 10, 0);
    /* the fill is held to the submission's own GPU time: 5 */
    check("fill up to its GPU time", vk_gpuprof_gap(100, 40, 150, 160, 165), 50, 10, 5);
    /* submitted before the last end: all queued, nothing recorded waited */
    check("submitted before the last end", vk_gpuprof_gap(100, 40, 90, 130, 200), 0, 30, 0);
    /* the submit on the CPU's clock after the GPU's start (calibration): held to the start */
    check("submit after the start", vk_gpuprof_gap(100, 110, 170, 160, 200), 60, 0, 40);
    /* no gap: started at the last end, or no last end yet */
    check("no gap", vk_gpuprof_gap(100, 40, 150, 100, 200), 0, 0, 0);
    check("no last end", vk_gpuprof_gap(0, 40, 150, 160, 200), 0, 0, 0);
    /* an empty submission (no GPU time) fills nothing */
    check("no GPU time", vk_gpuprof_gap(100, 40, 150, 160, 160), 50, 10, 0);
    /* the part of a span after t: all of it, the part past t, none of it, and an empty span */
    check_u64("a span after t", vk_gpuprof_after(100, 120, 150), 30);
    check_u64("a span over t", vk_gpuprof_after(100, 80, 150), 50);
    check_u64("a span before t", vk_gpuprof_after(100, 20, 90), 0);
    check_u64("a span that ends at t", vk_gpuprof_after(100, 20, 100), 0);
    check_u64("an empty span", vk_gpuprof_after(100, 150, 150), 0);
    {
        /* t at 30 ms: a span from 27.5 to 31.25 ms puts 0.5 ms in the third millisecond before t, 1 ms in each of
           the two before it and 0.25 ms in the first after it */
        const uint64_t ms = 1000000, t = 30 * ms;
        uint64_t bins[VK_GP_BINS] = {0}, sum = 0;
        vk_gpuprof_bins(bins, t, t - 5 * ms / 2, t + ms / 4);
        check_u64("bins: 3 ms before", bins[VK_GP_BINS_BEFORE - 3], ms / 2);
        check_u64("bins: 2 ms before", bins[VK_GP_BINS_BEFORE - 2], ms);
        check_u64("bins: 1 ms before", bins[VK_GP_BINS_BEFORE - 1], ms);
        check_u64("bins: the first after", bins[VK_GP_BINS_BEFORE], ms / 4);
        for (int i = 0; i < VK_GP_BINS; i++) sum += bins[i];
        check_u64("bins: the span's sum", sum, 11 * ms / 4);
        /* what lies past the bins lands in the first and the last: 4 ms before the first bin's start with its own
           1 ms, and 3 ms past the last one's start */
        uint64_t far[VK_GP_BINS] = {0};
        const uint64_t u = 100 * ms, first = u - (uint64_t)VK_GP_BINS_BEFORE * ms,
                       last = u + (uint64_t)(VK_GP_BINS - 1 - VK_GP_BINS_BEFORE) * ms;
        vk_gpuprof_bins(far, u, first - 4 * ms, first + ms);
        check_u64("bins: before the first", far[0], 5 * ms);
        check_u64("bins: nothing in the second", far[1], 0);
        vk_gpuprof_bins(far, u, last - ms, last + 3 * ms);
        check_u64("bins: the one before the last", far[VK_GP_BINS - 2], ms);
        check_u64("bins: past the last", far[VK_GP_BINS - 1], 3 * ms);
        /* a t nearer 0 than the bins reach: the bins before 0 stay empty, the span is still whole */
        uint64_t low[VK_GP_BINS] = {0};
        sum = 0;
        vk_gpuprof_bins(low, 2 * ms, 0, 3 * ms);
        for (int i = 0; i < VK_GP_BINS; i++) sum += low[i];
        check_u64("bins: t near 0, 2 ms before", low[VK_GP_BINS_BEFORE - 2], ms);
        check_u64("bins: t near 0, the first after", low[VK_GP_BINS_BEFORE], ms);
        check_u64("bins: t near 0, the sum", sum, 3 * ms);
    }
    if (!g_failures) printf("vk_gpuprof_gap: all checks passed\n");
    return g_failures != 0;
}
