/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The work a submission holds for the question of whether an idle GPU gets it now (gpu/vk/submit_work.h): the draws
   recorded, or the pixels of the passes begun when those are more, and when the driver is asked */
#include <stdio.h>
#include "nx/gpu/vk/submit_work.h"

static int g_failures;
static void check(const char* what, uint64_t got, uint64_t expected) {
    if (got == expected) return;
    g_failures++;
    printf("FAIL %s: %llu, expected %llu\n", what, (unsigned long long)got, (unsigned long long)expected);
}

int main(void) {
    const uint64_t full_hd = 1920 * 1080;
    /* draws alone, as before the pixels counted */
    check("draws alone", snx_vk_submit_work(100, 0), 100);
    /* a pass of many draws stays at its draws: 128 draws over one 1600x900 pass (43 of work in pixels) */
    check("a pass of many draws", snx_vk_submit_work(128, 1600 * 900), 128);
    /* a frame's last passes, a draw each: two 1920x1080 passes are 126 of work, three 189, with 3 draws recorded */
    check("two full passes", snx_vk_submit_work(2, 2 * full_hd), 126);
    check("three full passes", snx_vk_submit_work(3, 3 * full_hd), 189);
    /* a small target's passes count for little: ten 208x112 passes are 7 */
    check("small passes", snx_vk_submit_work(10, 10 * 208 * 112), 10);
    /* more pixels than the count holds stay at its most */
    check("pixels past the count", snx_vk_submit_work(1, UINT64_MAX), UINT32_MAX);

    /* the ask: not under the floor, at the floor, then every 32 of work */
    check("under the floor", (uint64_t)snx_vk_submit_ask(127, 128, 0), 0);
    check("at the floor", (uint64_t)snx_vk_submit_ask(128, 128, 0), 1);
    check("just after an ask", (uint64_t)snx_vk_submit_ask(129, 128, 128), 0);
    check("31 after an ask", (uint64_t)snx_vk_submit_ask(159, 128, 128), 0);
    check("32 after an ask", (uint64_t)snx_vk_submit_ask(160, 128, 128), 1);
    /* a pass's pixels can step over the floor and over the 32: the ask still comes, once */
    check("stepped over the floor", (uint64_t)snx_vk_submit_ask(189, 128, 0), 1);
    check("stepped over the next ask", (uint64_t)snx_vk_submit_ask(252, 128, 189), 1);
    check("not again at once", (uint64_t)snx_vk_submit_ask(253, 128, 252), 0);
    if (!g_failures) printf("vk_submit_work: all checks passed\n");
    return g_failures != 0;
}
