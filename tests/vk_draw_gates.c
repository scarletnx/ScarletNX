/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Which of the two parts of a Maxwell draw that move its setup into its programs a device takes
   (gpu/vk/draw_gates.h), each part both ways, and the lines that say why, each with its two conditions: the block
   where draws join runs and its reads are not timed dear, the vertex fetch where the block is on and the fetch is
   not timed dear; neither where guest memory is read in place, nor for a form that a probe could not time */
#include "nx/gpu/vk/draw_gates.h"
#include <stdio.h>
#include <string.h>

static int g_failed;
#define CHECK(c, what)                                                                                                 \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            printf("FAIL line %d: %s\n", __LINE__, what);                                                              \
            g_failed++;                                                                                                \
        }                                                                                                              \
    } while (0)

static int said(const char* lines, const char* want) {
    if (strstr(lines, want)) return 1;
    printf("said: %s\nwant in it: %s\n", lines, want);
    return 0;
}

int main(void) {
    char lines[1600];
    const int both = SNX_VK_GATE_FETCH | SNX_VK_GATE_BLOCK;
    static const char runs[] = "draws join runs (guest memory is not read in place)";
    static const char no_runs[] =
        "guest memory is read in place, so a draw of another buffer ends a run, and only runs pay for it";
    char want[400];
    /* no probe yet, and a GPU mirror: both parts, on the runs alone, and the lines say the cost is not timed */
    const SnxVkDrawGatesDevice mirror = {0};
    CHECK(snx_vk_draw_gates_say(lines, sizeof lines, &mirror) == both, "a mirror and no probe: both parts");
    snprintf(want, sizeof want,
             "banks' words read from the draw's block: %s; no probe times reads from the block "
             "against pushed words' yet",
             runs);
    CHECK(said(lines, want), "the block's line gives both conditions");
    snprintf(want, sizeof want,
             "Maxwell vertex attributes fetched by the vertex program: %s; no probe times the "
             "fetch against vertex input's yet",
             runs);
    CHECK(said(lines, want), "the fetch's line gives both conditions");
    /* guest memory read in place: neither part, whatever the probe timed */
    const SnxVkDrawGatesDevice in_place = {.in_place = 1, .fetch = 1.00, .block = 1.00};
    CHECK(snx_vk_draw_gates_say(lines, sizeof lines, &in_place) == 0, "in place: neither part");
    snprintf(want, sizeof want,
             "banks' words pushed, not read from a block: %s; reads from the block took 1.00 "
             "times pushed words' in the probe (taken up to 1.25)",
             no_runs);
    CHECK(said(lines, want), "the block's line says why runs do not form, and the probe's ratio");
    snprintf(want, sizeof want, "Maxwell vertex attributes through vertex input: %s; the fetch took 1.00 times",
             no_runs);
    CHECK(said(lines, want), "the fetch's line says the same");
    const SnxVkDrawGatesDevice in_place_bare = {.in_place = 1};
    CHECK(snx_vk_draw_gates_say(lines, sizeof lines, &in_place_bare) == 0, "in place and no probe: neither part");
    /* both forms timed as cheap as their bound forms, and a GPU mirror: both parts */
    const SnxVkDrawGatesDevice cheap = {.fetch = 1.02, .block = 1.10};
    CHECK(snx_vk_draw_gates_say(lines, sizeof lines, &cheap) == both, "cheap forms take both parts");
    snprintf(want, sizeof want,
             "banks' words read from the draw's block: %s; reads from the block took 1.10 times "
             "pushed words' in the probe (taken up to 1.25)",
             runs);
    CHECK(said(lines, want), "the block's line gives its ratio and the limit");
    snprintf(want, sizeof want,
             "Maxwell vertex attributes fetched by the vertex program: %s; the fetch took 1.02 "
             "times vertex input's in the probe (taken up to 1.25)",
             runs);
    CHECK(said(lines, want), "the fetch's line gives its ratio and the limit");
    /* the fetch dear (2.60 times), the block cheap: the block alone */
    const SnxVkDrawGatesDevice dear_fetch = {.fetch = 2.60, .block = 1.00};
    CHECK(snx_vk_draw_gates_say(lines, sizeof lines, &dear_fetch) == SNX_VK_GATE_BLOCK,
          "a dear fetch: the block alone");
    snprintf(want, sizeof want,
             "Maxwell vertex attributes through vertex input: %s; the fetch took 2.60 times vertex "
             "input's in the probe (taken up to 1.25)",
             runs);
    CHECK(said(lines, want), "the fetch's line names its ratio");
    CHECK(said(lines, "banks' words read from the draw's block: "), "the block stays on");
    /* the block dear (1.90 times), the fetch cheap: neither, as a run needs the block */
    const SnxVkDrawGatesDevice dear_block = {.fetch = 1.00, .block = 1.90};
    CHECK(snx_vk_draw_gates_say(lines, sizeof lines, &dear_block) == 0, "a dear block: neither part");
    snprintf(want, sizeof want,
             "banks' words pushed, not read from a block: %s; reads from the block took 1.90 "
             "times pushed words' in the probe (taken up to 1.25)",
             runs);
    CHECK(said(lines, want), "the block's line names its ratio");
    CHECK(said(lines, "the fetch took 1.00 times vertex input's in the probe (taken up to 1.25), and runs need the "
                      "block, which is off"),
          "the fetch's line says the block is off");
    /* a probe that could not run: neither part, and the lines give its reason */
    const SnxVkDrawGatesDevice unrun = {.unrun = "the compute queue writes no timestamps"};
    CHECK(snx_vk_draw_gates_say(lines, sizeof lines, &unrun) == 0, "a probe that could not run: neither part");
    snprintf(want, sizeof want,
             "banks' words pushed, not read from a block: %s; reads from the block could not be "
             "timed (the compute queue writes no timestamps)",
             runs);
    CHECK(said(lines, want), "the block's line gives the probe's reason");
    /* the block timed and the fetch not: the block alone, and the fetch's line gives the reason */
    const SnxVkDrawGatesDevice half = {.block = 1.05, .unrun = "the fetch's pipeline was not made"};
    CHECK(snx_vk_draw_gates_say(lines, sizeof lines, &half) == SNX_VK_GATE_BLOCK, "an untimed fetch stays off");
    CHECK(said(lines, "the fetch could not be timed (the fetch's pipeline was not made)"),
          "the fetch's line gives the reason");
    /* at the limit a part is taken, just past it not */
    const SnxVkDrawGatesDevice at = {.fetch = 1.25, .block = 1.25}, past = {.fetch = 1.26, .block = 1.25};
    CHECK(snx_vk_draw_gates_say(lines, sizeof lines, &at) == both, "1.25 is taken");
    CHECK(snx_vk_draw_gates_say(lines, sizeof lines, &past) == SNX_VK_GATE_BLOCK, "1.26 is not");
    /* no room for the lines: the answer alone */
    CHECK(snx_vk_draw_gates_say(NULL, 0, &cheap) == both, "the answer with no line");
    if (g_failed) {
        printf("vk_draw_gates: %d checks failed\n", g_failed);
        return 1;
    }
    puts("vk_draw_gates: each part taken and left, by runs, by its probe ratio and by a probe that could not run");
    return 0;
}
