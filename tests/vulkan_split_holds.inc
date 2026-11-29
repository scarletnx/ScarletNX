/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* A split run's worker (draw_batches=2) records under the renderer thread's hold of vk_lock, lent to it (vk_lock_lend):
   none of its own ends, so a result its texture load reads in place (owned.c res_hold) stays held on it. It hands its
   holds over at the end of its half (vk_own_held_hand), the renderer thread takes them at the join, once the worker's
   commands are spliced in (vk_own_held_take), and the end of the split's hold lets them go. Kept on the worker, a racing
   game's render targets held 7 to 8 GB of results by a minute and a half, until device memory ran out */

#define SWH_CPU  (HEAP_BASE + 0x3fc00000)
#define SWH_GVA  0xe40000000ull
#define SWH_SIZE 0x10000u

static struct {
    VkBuffer sb;
    u64 so;
    u8* host;
    u32 runs;
    VkOwnHeld held;
} g_swh;
/* the worker's half: a read in place under the lent hold, its holds handed over at its end */
static void swh_worker(void) {
    VkInRun runs[4];
    vk_lock_lend(1);
    g_swh.runs = vk_guest_read_inplace(SWH_GVA, SWH_SIZE, g_swh.host, g_swh.sb, g_swh.so, runs, 4);
    vk_own_held_hand(&g_swh.held);
    vk_lock_lend(0);
}
static u32 swh_refs(VkOwnRes* r) { return atomic_load_explicit(&r->refs, memory_order_relaxed); }

static int check_split_worker_holds(void) {
    if (!own_traps()) {
        puts("skip: split worker holds: no traps to own guest memory by");
        return 0;
    }
    if (!g_vk.has_inplace_loads) {
        puts("skip: split worker holds: no texture loads in place on this device");
        return 0;
    }
    CHECK(mem_map(SWH_CPU, SWH_SIZE, MS_NORMAL, PERM_RW) == 0);
    gmmu_map(SWH_GVA, SWH_CPU, SWH_SIZE);
    memset(GP(SWH_CPU), 0x11, SWH_SIZE);
    g_renderer->mem_may_have_changed();
    vk_lock();
    vk_finish();
    VkOwnRes* r = vk_own_res_new(SWH_SIZE, VK_OWN_BY_TARGET);
    CHECK(r);
    CHECK(!owned_test_fill(r->buf, 0, SWH_SIZE, 0x3c));
    vk_own_publish_owned(SWH_CPU, SWH_SIZE, r, 0);
    vk_finish();
    const u32 refs = swh_refs(r);
    g_swh.host = vk_stage_upload(SWH_SIZE, 16, &g_swh.sb, &g_swh.so);
    CHECK(g_swh.host);

    /* the split: this thread holds vk_lock as the renderer thread does, the worker reads the result in place */
    vk_share_active(1);
    CHECK(!lw_start_on(0, swh_worker));
    CHECK(lw_done_on(0, 10000));
    if (g_swh.runs != 1 || swh_refs(r) != refs + 1 || g_swh.held.n != 1)
        fprintf(stderr,
                "split worker holds: the worker's read noted %u runs, handed %u holds; the result has %u "
                "references, not %u\n",
                g_swh.runs, g_swh.held.n, swh_refs(r), refs + 1);
    CHECK(g_swh.runs == 1 && swh_refs(r) == refs + 1 && g_swh.held.n == 1);

    /* a hold of this thread's inside the split ends: the worker's commands aren't spliced in yet, so it stays held */
    vk_lock();
    vk_unlock();
    CHECK(swh_refs(r) == refs + 1);

    /* the join takes the worker's holds after the splice, and the end of the split's hold lets them go */
    vk_share_active(0);
    vk_own_held_take(&g_swh.held);
    CHECK(g_swh.held.n == 0 && swh_refs(r) == refs + 1);
    vk_unlock();
    vk_lock();
    if (swh_refs(r) != refs)
        fprintf(stderr, "split worker holds: after the split's hold ended the result has %u references, not %u\n",
                swh_refs(r), refs);
    CHECK(swh_refs(r) == refs);

    own_acquire(SWH_CPU, SWH_SIZE);
    vk_own_res_unref(r);
    vk_finish();
    vk_unlock();
    free(g_swh.held.r);
    g_swh.held = (VkOwnHeld){0};
    puts("split worker holds: a result the worker read in place held through the split, let go after the join");
    return 0;
}
