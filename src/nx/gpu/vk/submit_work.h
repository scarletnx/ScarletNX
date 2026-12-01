/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The work recorded since the last submission, for cmd.c's question of whether a GPU about to run out of work gets
   it now (gpu_starved) */
#ifndef SNX_VK_SUBMIT_WORK_H
#define SNX_VK_SUBMIT_WORK_H
#include <stdint.h>

/* The pixels of a rendering pass that count as one draw of work. A frame's last passes fill whole targets with a
   draw or two each: by their draws alone they never reached the quarter of vk_submit_every that sends recorded work
   to a GPU about to idle, so all of them went with the frame's last submission. One open-world game's GPU then ran
   0.9 ms of them after the present while the game waited for the frame's fence. A quarter of the default 512 is
   4 MiP of passes: two passes of a 1920x1080 target, or the pixels that 128 draws of that game's main pass covered */
enum { SNX_VK_WORK_PX = 32768 };

/* The work for that question: the draws, dispatches and copy bands recorded, or the passes' pixels (px, the area of
   every pass begun) when those are more. Not their sum: a pass of many draws stays at its draws, as before */
static inline uint32_t snx_vk_submit_work(uint32_t draws, uint64_t px) {
    const uint64_t fill = px / SNX_VK_WORK_PX;
    return fill > UINT32_MAX ? UINT32_MAX : fill > draws ? (uint32_t)fill : draws;
}

/* Whether to ask the driver now if the GPU is about to run out of work (a kernel call on Linux): from floor work on,
   and then again only once 32 more came since the last ask (asked, 0 for none since the last submission) */
static inline int snx_vk_submit_ask(uint32_t work, uint32_t floor, uint32_t asked) {
    return work >= floor && (!asked || work - asked >= 32);
}
#endif
