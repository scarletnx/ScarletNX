/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* g_nvn, nvn's state, its initialization (gpu/nvn/nvn_state.h) */
#include "nx/gpu/nvn/nvn_state.h"
#include "nx/gpu/gpu.h" /* gpu_set_coop_range */

/* zero, in .bss: nvn_init sets what starts out non-zero */
Nvn g_nvn;

void nvn_init(void) {
    /* every lock: PMUTEX_INIT's value isn't all zero on every platform */
    pm_init(&g_nvn.loader.lock);
    pm_init(&g_nvn.object.xfb_lock);
    pm_init(&g_nvn.cmd.lock);
    pm_init(&g_nvn.replay.lock);
    pm_init(&g_nvn.copy.read_lock);
    /* the cooperative calls a state recreates: its jobs, which the save skips and a load queues again */
    gpu_set_coop_range(&g_nvn.replay.jobs[0], &g_nvn.replay.jobs[NVN_JOBS]);
}
