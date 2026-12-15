/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
#include "nx/runtime/main.h"
#include "nx/runtime/platform/plat.h"
#include <stdint.h>

/* The one-second windows of a run, so a report can say how many reached 20 fps. Wall time, from the first present. */
#define SNX_FPS_WINDOWS 4096
static u32 g_fps_window[SNX_FPS_WINDOWS];
static u64 g_fps_t0;
void snx_frame_sample(void) {
    u64 now = plat_ns();
    if (!g_fps_t0) g_fps_t0 = now;
    u64 s = (now - g_fps_t0) / 1000000000ull;
    if (s >= SNX_FPS_WINDOWS) s = SNX_FPS_WINDOWS - 1;
    __atomic_add_fetch(&g_fps_window[s], 1, __ATOMIC_RELAXED);
}
/* s: the windows that had a frame, w: those at 20 fps or more, best: the fastest window */
void snx_frame_windows(int* s, int* w, int* best) {
    int secs = 0, good = 0, top = 0;
    for (int i = 0; i < SNX_FPS_WINDOWS; i++) {
        u32 n = __atomic_load_n(&g_fps_window[i], __ATOMIC_RELAXED);
        if (!n) continue;
        secs++;
        if ((int)n >= 20) good++;
        if ((int)n > top) top = (int)n;
    }
    *s = secs;
    *w = good;
    *best = top;
}
