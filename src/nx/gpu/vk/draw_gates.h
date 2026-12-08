/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Whether a device takes each of the two parts of a Maxwell draw that move its setup into its programs at a cost in
   GPU time, and the line that says so or why not (pipeline.c). Each costs some devices and not others, by what their
   compilers make of it, so each is decided alone, from what the device does, never from its name:
   - the vertex fetch (ShCaps.vertex_fetch): a vertex program loads its own attributes by address, so draws of other
     formats and streams join one run. In one open world it cost an RX 6700 XT 3.1 ms a present, and an RTX 4090
     nothing;
   - the banks' words from the draw's block (ShCaps.cb_address), which a fragment program finds by a varying: about
     1.1 ms a present on both.
   Both pay only where draws do join runs. With guest memory read in place each import is a buffer of its own, a draw
   of another index buffer ends the run, and the draws stayed at 1.9 a call (6.1 through the GPU mirror). A run needs
   the block, and nothing else does: a draw that continues the one before it pushes its words (render.c's cont_draw).
   So the fetch needs the block too */
#ifndef SNX_VK_DRAW_GATES_H
#define SNX_VK_DRAW_GATES_H
#include <stddef.h>
#include <stdio.h>

/* a part whose form the probe timed is taken where it took at most this many times its bound form's time */
#define SNX_VK_GATE_RATIO 1.25

enum { SNX_VK_GATE_FETCH = 1, SNX_VK_GATE_BLOCK = 2 };
typedef struct {
    int in_place; /* the GPU reads guest memory in place (no GPU mirror): draws of other buffers join no run */
    /* the probe's time of each part's form over its bound form's: a vertex program that fetches its attributes over
       one that takes vertex input, a fragment program that reads a bank's words from the block over one that reads
       them pushed. 0 for a form that was not timed: with unrun NULL no probe times it, and the runs alone decide;
       else unrun is why the probe could not, and the part is left */
    double fetch, block;
    const char* unrun;
} SnxVkDrawGatesDevice;

/* a part's second condition: 1 where its form was timed cheap, or no probe times it; and its words into out */
static inline int snx_vk_draw_gate_cost(char* out, size_t n, const char* form, const char* bound, double ratio,
                                        const char* unrun) {
    if (ratio > 0)
        snprintf(out, n, "%s took %.2f times %s in the probe (taken up to %.2f)", form, ratio, bound,
                 SNX_VK_GATE_RATIO);
    else if (unrun)
        snprintf(out, n, "%s could not be timed (%s)", form, unrun);
    else
        snprintf(out, n, "no probe times %s against %s yet", form, bound);
    return ratio > 0 ? ratio <= SNX_VK_GATE_RATIO : !unrun;
}
/* the parts the device takes (SNX_VK_GATE_*), and two lines for the log into out, a part each, each with its two
   conditions: whether draws join runs, and what the probe timed */
static inline int snx_vk_draw_gates_say(char* out, size_t n, const SnxVkDrawGatesDevice* d) {
    char by_block[240], by_fetch[240];
    const int block_cheap = snx_vk_draw_gate_cost(by_block, sizeof by_block, "reads from the block", "pushed words'",
                                                  d->block, d->unrun),
              fetch_cheap =
                  snx_vk_draw_gate_cost(by_fetch, sizeof by_fetch, "the fetch", "vertex input's", d->fetch, d->unrun);
    const int block = !d->in_place && block_cheap, fetch = block && fetch_cheap;
    const int gates = (fetch ? SNX_VK_GATE_FETCH : 0) | (block ? SNX_VK_GATE_BLOCK : 0);
    if (!n) return gates;
    const char* const runs = d->in_place ? "guest memory is read in place, so a draw of another buffer ends a run, and "
                                           "only runs pay for it"
                                         : "draws join runs (guest memory is not read in place)";
    snprintf(out, n,
             "vulkan: draw path: banks' words %s: %s; %s\n"
             "vulkan: draw path: Maxwell vertex attributes %s: %s; %s%s",
             block ? "read from the draw's block" : "pushed, not read from a block", runs, by_block,
             fetch ? "fetched by the vertex program" : "through vertex input", runs, by_fetch,
             !d->in_place && !block_cheap ? ", and runs need the block, which is off" : "");
    return gates;
}

#endif
