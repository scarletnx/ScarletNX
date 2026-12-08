/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Logged storage results (buffer.c's land_logged, writelog.c): a result whose writers log the bytes they write lands
   those bytes, and no others, with no original bytes kept. The writers here are copies on the GPU standing in for a
   compute program's stores: each copies its value into the result and its bits into the write log, as
   sm86_translate.c's mark_written has a store do */

/* part 0 of log: the bytes [from, from + n) of a binding written, as the GPU would log them (shader.h's SH_WLOG_*): the
   flag of each window they are in, and a bit a byte in that window's mask */
static int logged_mark(VkWriteLog* log, u32 from, u32 n) {
    static u32 masks[SH_WLOG_MASK];
    for (u32 w = from / 4096; n && w <= (from + n - 1) / 4096; w++) {
        memset(masks, 0, sizeof masks);
        for (u32 b = from; b < from + n; b++)
            if (b / 4096 == w) masks[b % 4096 / 32] |= 1u << (b % 32);
        /* the flag and the mask, copied from staging into the log: the flag first, the mask 16 bytes on. The flag is
           also the window's coarse word */
        VkBuffer src;
        u64 at;
        u8* data = vk_stage_upload(16 + sizeof masks, 16, &src, &at);
        CHECK(data);
        const u32 one = 1;
        memcpy(data, &one, 4);
        memcpy(data + 16, masks, sizeof masks);
        VkBufferCopy copy[3] = {{at, (u64)w * 4, 4},
                                {at + 16, ((u64)SH_WPAGE_SLOT + (u64)w * SH_WLOG_MASK) * 4, sizeof masks},
                                {at, ((u64)SH_WPAGE_SLOT * (1u + SH_WLOG_MASK) + w / 64) * 4, 4}};
        rec_CmdCopyBuffer(vk_cmd(), src, vk_wlog_buffer(log), 3, copy);
    }
    return 0;
}
/* a logged writer of [gva, gva + len): bound, committed, its value copied into [from, from + n) of the binding and
   those bytes logged; logged_n bytes from from are logged, which may be fewer than it changes */
static int logged_write(u64 gva, u32 len, u32 from, u32 n, u32 logged_n, u8 value, VkBuffer* out, u64* at) {
    VkWriteLog* log = vk_wlog_get(1);
    CHECK(log);
    CHECK(vk_buf_copy_writable_logged(gva, len, out, at, 1, log, 0, 0));
    vk_buf_writable_commit();
    if (n) CHECK(!owned_test_fill(*out, *at + from, n, value));
    if (logged_n) CHECK(!logged_mark(log, from, logged_n));
    vk_buf_log_retire(log);
    return 0;
}
static void logged_count(void* user, u32 from, u32 to) { *(u32*)user += to - from; }
static int logged_expect(const u8* mem, const u8* before, u32 len, const u32* from, const u32* n, const u8* value,
                         u32 runs) {
    for (u32 i = 0; i < len; i++) {
        u8 want = before[i];
        for (u32 k = 0; k < runs; k++)
            if (i >= from[k] && i < from[k] + n[k]) want = value[k];
        if (mem[i] != want) {
            fprintf(stderr, "vulkan_headless: logged results: byte %#x is %#x, not %#x\n", i, mem[i], want);
            return 1;
        }
    }
    return 0;
}

static int check_storage_logged(void) {
    const u64 cpu = HEAP_BASE + 0x760000, gva = 0xa400000, a = gva + 0x100, alen = 0x1000;
    static u8 before[0x3000];
    if (vk_uma()) return 0; /* written in place there (uma.c): nothing lands */
    gmmu_map(gva, cpu, 0x3000);
    vk_lock();
    vk_finish();
    results_copied(cpu, 0x3000); /* a logged result lands its log's bytes */
    u32 validation = g_vk_validation_messages;
    VkBuffer out, out2;
    u64 at, at2;
    VkSemaphore gate;

    /* the bytes logged land and no others: the result changes [0x10, 0x50) of its binding, its log gives [0x10,
       0x40) and four bytes at 0x800 it wrote with the value they had. Meanwhile the CPU writes a byte at 0x900, which
       nothing logged, and one at 0x800: the GPU's store lands last */
    for (u32 i = 0; i < 0x3000; i++) GP(cpu)[i] = (u8)(i * 7 + 1);
    memcpy(before, GP(cpu), sizeof before);
    CHECK(!logged_write(a, alen, 0x10, 0x40, 0x30, 0x22, &out, &at));
    {
        VkWriteLog* log = vk_wlog_get(1); /* the four bytes at 0x800, by a second writer of the same draw */
        CHECK(log);
        CHECK(vk_buf_copy_writable_logged(a, alen, &out2, &at2, 1, log, 0, 0));
        vk_buf_writable_commit();
        CHECK(out2 == out && at2 == at);
        CHECK(!logged_mark(log, 0x800, 4));
        vk_buf_log_retire(log);
    }
    GP(cpu)[0x100 + 0x900] = 0x77;
    GP(cpu)[0x100 + 0x801] = 0x99;
    vk_finish();
    {
        const u32 from[2] = {0x110, 0xa00}, n[2] = {0x30, 1};
        const u8 value[2] = {0x22, 0x77};
        CHECK(!logged_expect(GP(cpu), before, 0x3000, from, n, value, 2));
    }

    /* two logged writers in two submits, the second writing a suffix of the first's result in place: both land */
    for (u32 i = 0; i < 0x3000; i++) GP(cpu)[i] = (u8)(i * 5 + 3);
    memcpy(before, GP(cpu), sizeof before);
    CHECK(!logged_write(a, alen, 0, 0x10, 0x10, 0x33, &out, &at));
    CHECK(!suffix_gate(&gate));
    CHECK(!logged_write(a + 0x40, alen - 0x40, 0x20, 0x10, 0x10, 0x44, &out2, &at2));
    if (!(0x40 % g_vk.props.limits.minStorageBufferOffsetAlignment)) CHECK(out2 == out && at2 == at + 0x40);
    CHECK(!suffix_open(gate));
    {
        const u32 from[2] = {0x100, 0x160}, n[2] = {0x10, 0x10};
        const u8 value[2] = {0x33, 0x44};
        CHECK(!logged_expect(GP(cpu), before, 0x3000, from, n, value, 2));
    }

    /* a writer that logs nothing over a logged result that is pending: not in place, as the logged one has no
       original bytes to compare with, but composed over it in a result of its own, which lands after it */
    for (u32 i = 0; i < 0x3000; i++) GP(cpu)[i] = (u8)(i * 3 + 5);
    memcpy(before, GP(cpu), sizeof before);
    CHECK(!logged_write(a, alen, 0, 0x10, 0x10, 0x55, &out, &at));
    CHECK(!suffix_gate(&gate));
    CHECK(vk_buf_copy_writable(a, alen, &out2, &at2, 1));
    CHECK(!(out2 == out && at2 == at));
    vk_buf_writable_commit();
    CHECK(!owned_test_fill(out2, at2 + 0x20, 0x10, 0x66));
    CHECK(!suffix_open(gate));
    {
        const u32 from[2] = {0x100, 0x120}, n[2] = {0x10, 0x10};
        const u8 value[2] = {0x55, 0x66};
        CHECK(!logged_expect(GP(cpu), before, 0x3000, from, n, value, 2));
    }

    /* and joining one being set up, in the same draw: the result takes its original bytes then and compares, so the
       bytes the logging writer changed land too */
    for (u32 i = 0; i < 0x3000; i++) GP(cpu)[i] = (u8)(i * 11 + 7);
    memcpy(before, GP(cpu), sizeof before);
    {
        VkWriteLog* log = vk_wlog_get(1);
        CHECK(log);
        CHECK(vk_buf_copy_writable_logged(a, alen, &out, &at, 1, log, 0, 0));
        CHECK(vk_buf_copy_writable(a, alen, &out2, &at2, 1));
        CHECK(out2 == out && at2 == at);
        vk_buf_writable_commit();
        CHECK(!owned_test_fill(out, at + 0x30, 0x10, 0x88));
        CHECK(!logged_mark(log, 0x30, 8)); /* fewer than it changed: compared, all 16 land */
        vk_buf_log_retire(log);
    }
    vk_finish();
    {
        const u32 from[1] = {0x130}, n[1] = {0x10};
        const u8 value[1] = {0x88};
        CHECK(!logged_expect(GP(cpu), before, 0x3000, from, n, value, 1));
    }

    /* the logs went back to the pool clear: the next one has no window written */
    {
        VkWriteLog* log = vk_wlog_get(1);
        CHECK(log);
        vk_finish();
        u32 bytes = 0;
        CHECK(vk_wlog_runs(log, 0, SH_WPAGE_SLOT * 4096u, logged_count, &bytes) == 0 && bytes == 0);
        vk_wlog_put(log);
    }
    CHECK(g_vk_validation_messages == validation);
    vk_unlock();
    puts("Logged storage results land the bytes their writers logged and no others, with no original bytes kept");
    return 0;
}

/* A logged result composed over an earlier pending one, which the CPU then writes into before a draw reads it: merged
   on the GPU (buffer.c's rebase_composed_logged), with no landing and no wait for the GPU. The gate holds the earlier
   result's submission, so a landing would wait for it. The draw reads, and guest memory then holds, the CPU's byte over
   the earlier result's, the logged writer's byte over the CPU's, and the CPU's byte where nothing else wrote */
static int buffer_read(VkBuffer src, u64 from, u32 len, u8* out); /* vulkan_mirror.inc */
static int check_storage_logged_composed(void) {
    const u64 cpu = HEAP_BASE + 0x7a0000, gva = 0xa600000, a = gva + 0x100, alen = 0x1000;
    const u64 sa = g_vk.props.limits.minStorageBufferOffsetAlignment;
    static u8 before[0x3000], seen[0x1000];
    if (vk_uma()) return 0; /* written in place there (uma.c): nothing is composed */
    gmmu_map(gva, cpu, 0x3000);
    vk_lock();
    vk_finish();
    results_copied(cpu, 0x3000);
    u32 validation = g_vk_validation_messages;
    for (u32 i = 0; i < 0x3000; i++) GP(cpu)[i] = (u8)(i * 13 + 9);
    memcpy(before, GP(cpu), sizeof before);
    VkBuffer out_a, out_b, out_l, rd;
    u64 at_a, at_b, at_l, rd_at;
    VkSemaphore gate;
    /* two earlier results side by side: a logged writer over one alone takes it in place, over both it composes */
    CHECK(vk_buf_copy_writable(a, alen / 2, &out_a, &at_a, 1));
    vk_buf_writable_commit();
    CHECK(!owned_test_fill(out_a, at_a + 0x20, 0x10, 0x66));
    CHECK(vk_buf_copy_writable(a + alen / 2, alen / 2, &out_b, &at_b, 1));
    vk_buf_writable_commit();
    CHECK(!owned_test_fill(out_b, at_b + 0x10, 0x10, 0x44));
    CHECK(!suffix_gate(&gate));
    CHECK(!logged_write(a, alen, 0x40, 0x10, 0x10, 0x55, &out_l, &at_l));
    CHECK(!(out_l == out_a && at_l == at_a)); /* composed over the earlier ones, in a result of its own */
    GP(cpu)[0x100 + 0x24] = 0x99;  /* over the earlier result's byte */
    GP(cpu)[0x100 + 0x44] = 0x88;  /* over the logged writer's byte */
    GP(cpu)[0x100 + 0x500] = 0x77; /* where nothing else wrote */
    vk_ww_new_epoch();
    CHECK(vk_buf_get_input(a, alen, sa, &rd, &rd_at));
    CHECK(rd == out_l && rd_at == at_l); /* bound where it is, after the merge */
    CHECK(vk_buf_pending(a, alen));      /* nothing landed */
    VkSemaphoreSignalInfo signal = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = gate, .value = 1};
    CHECK(VK_OK(vkSignalSemaphore(g_vk.dev, &signal)));
    CHECK(!buffer_read(rd, rd_at, (u32)alen, seen));
    vkDestroySemaphore(g_vk.dev, gate, NULL);
    for (u32 i = 0; i < 0x3000; i++) {
        u8 want = before[i];
        if (i >= 0x120 && i < 0x130) want = 0x66;
        if (i >= 0x140 && i < 0x150) want = 0x55;
        if (i >= 0x910 && i < 0x920) want = 0x44;
        if (i == 0x124) want = 0x99;
        if (i == 0x600) want = 0x77;
        if (GP(cpu)[i] != want) {
            fprintf(stderr, "vulkan_headless: composed logged result: guest byte %#x is %#x, not %#x\n", i, GP(cpu)[i],
                    want);
            return 1;
        }
        if (i >= 0x100 && i < 0x1100 && seen[i - 0x100] != want) {
            fprintf(stderr, "vulkan_headless: composed logged result: the draw read %#x at %#x, not %#x\n",
                    seen[i - 0x100], i, want);
            return 1;
        }
    }
    CHECK(g_vk_validation_messages == validation);
    vk_unlock();
    puts("A logged result composed over a pending one is merged on the GPU with the CPU's writes, with no landing");
    return 0;
}

/* Whether results are pending over guest memory is asked without vk_lock first: a dispatch on the GPU thread asks it of
   each of its buffers, and waited for the lock another thread held, to find none there (45 us a buffer in one game) */
static _Atomic int g_lock_holder; /* 1 holding vk_lock, 2 asked to let go, 3 let go */
static void hold_vk_lock(void* arg) {
    (void)arg;
    vk_lock();
    atomic_store_explicit(&g_lock_holder, 1, memory_order_seq_cst);
    u64 t0 = plat_ns();
    while (atomic_load_explicit(&g_lock_holder, memory_order_seq_cst) != 2 && plat_ns() - t0 < 2000000000ull)
        plat_yield();
    vk_unlock();
    atomic_store_explicit(&g_lock_holder, 3, memory_order_seq_cst);
}
static _Atomic int g_asked; /* the asking thread's answer came */
static void ask_unpending(void* arg) {
    vk_buf_mem_need(*(const u64*)arg, 0x1000);
    atomic_store_explicit(&g_asked, 1, memory_order_seq_cst);
}
static int check_need_unlocked(void) {
    const u64 cpu = HEAP_BASE + 0x7e0000, gva = 0xa800000;
    static u64 other;
    VkBuffer out;
    u64 at;
    if (vk_uma()) return 0;
    gmmu_map(gva, cpu, 0x3000);
    vk_lock();
    CHECK(vk_buf_copy_writable(gva, 0x1000, &out, &at, 1)); /* a result pending on the first page */
    vk_buf_writable_commit();
    CHECK(vk_buf_pending(gva, 0x1000) && !vk_buf_pending(gva + 0x2000, 0x1000));
    vk_unlock();
    CHECK(!plat_thread(hold_vk_lock, NULL, 0));
    while (atomic_load_explicit(&g_lock_holder, memory_order_seq_cst) != 1) plat_yield();
    /* another thread asks about the third page, where nothing is: answered while the lock is held */
    other = gva + 0x2000;
    CHECK(!plat_thread(ask_unpending, &other, 0));
    u64 t0 = plat_ns();
    while (!atomic_load_explicit(&g_asked, memory_order_seq_cst) && plat_ns() - t0 < 1000000000ull) plat_yield();
    int in_time = atomic_load_explicit(&g_asked, memory_order_seq_cst);
    atomic_store_explicit(&g_lock_holder, 2, memory_order_seq_cst);
    while (atomic_load_explicit(&g_lock_holder, memory_order_seq_cst) != 3) plat_yield();
    while (!atomic_load_explicit(&g_asked, memory_order_seq_cst)) plat_yield();
    CHECK(in_time);
    vk_buf_mem_need(gva, 0x1000); /* the pending one lands */
    CHECK(!vk_buf_pending(gva, 0x1000));
    puts("Whether results are pending over guest memory is asked without the renderer's lock");
    return 0;
}
