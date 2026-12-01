/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Constant buffer slots (draw_slots, gpu/vk/render.c cb_table_slots): a slot keeps the device address of a bank, and
   events end it. A fragment program stores c[1][0], c[1][4] and c[2][0] through a global store (STG) to the result
   buffer that c[0][0x130] names. The CPU writes banks 0 and 1 between two submissions at the same addresses, so the
   slots' inputs stay the same and only the bytes change: the second submission's draw must read the new bytes, as the
   console's GPU reads the memory when it runs a draw. Then two draws in one submission, bank 0 at another address with
   another result buffer: the second draw keeps the slots of banks 1 and 2 (the count of kept slots grows). Then bank 1
   at another address: the third draw reads its bytes. No extracted shaders or game data are used */
#define CBS_SIDE 4
#define CBS_WORDS 3u

static int cbs_program(u64 address) {
    const u64 ops[] = {cba_mov_c(6, 0, 0x130), cba_mov_c(7, 0, 0x134), cba_mov_c(10, 1, 0x0),  cba_stg(0, 10),
                       cba_mov_c(10, 1, 0x4),  cba_stg(1, 10),          cba_mov_c(10, 2, 0x0), cba_stg(2, 10),
                       0xE30000000007000Full};
    const u32 n = sizeof ops / sizeof *ops;
    u64 code[40] = {0};
    u32 at = 10;
    code[3] = 0xff; /* screen-linear RGBA input */
    code[9] = 15;
    for (u32 i = 0; i < n; i++) {
        if (!(i % 3)) code[at++] = 0x001f8000fc0007e0ull;
        code[at++] = ops[i];
    }
    CHECK(at <= sizeof code / sizeof *code);
    u8 bytes[sizeof code];
    for (u32 i = 0; i < at; i++) snx_st_le64(bytes + i * 8, code[i]);
    CHECK(!gmem_write(address, bytes, (u64)at * 8));
    return 0;
}

/* the guest's mapping of the GPU window: the banks are written as the guest's CPU writes them, through its own
   memory, not the runtime's writes of the front end (gmem_write), whose pages a read in place does not take */
static u64 g_cbs_gpu, g_cbs_cpu;
static void cbs_words(u64 gva, const u32* words, u32 n) {
    for (u32 i = 0; i < n; i++) snx_st_le32(GP(g_cbs_cpu + (gva - g_cbs_gpu)) + 4 * i, words[i]);
}
/* bank 0 at c0 names the result buffer at results; bank 1 at b1 holds v0 and v1 */
/* and the guest's queue submission after the writes, which starts an epoch of write tracking (as LIFE_CPU does) */
static void cbs_banks(u64 c0, u64 results, u64 b1, u32 v0, u32 v1) {
    const u32 desc[3] = {(u32)results, (u32)(results >> 32), CBS_WORDS * 4};
    cbs_words(c0 + 0x130, desc, 3);
    const u32 words[2] = {v0, v1};
    cbs_words(b1, words, 2);
    vk_ww_new_epoch();
}

static int cbs_draw(GpuChannel* channel, DsState* state, u64 c0, u64 b1, u64 b2) {
    const u64 at[3] = {c0, b1, b2};
    for (u32 bank = 0; bank < 3; bank++) {
        state->bind.cb_addr[ST_FS][bank] = at[bank];
        state->bind.cb_size[ST_FS][bank] = 0x200;
    }
    state->gen[DS_BIND] = ds_generation_next();
    u64 drawn = vk_drawn(), skipped = g_vk_skipped;
    DrawCall draw = {.topology = 4, .count = 3, .instances = 1};
    vk_render_draw(state, &draw, &channel->owner);
    if (vk_drawn() != drawn + 1 || g_vk_skipped != skipped) {
        fprintf(stderr, "constant buffer slots: a draw was skipped\n");
        return 1;
    }
    (void)channel;
    return 0;
}

static int cbs_expect(const char* what, const u8* got, u32 v0, u32 v1, u32 v2) {
    const u32 want[CBS_WORDS] = {v0, v1, v2};
    int wrong = 0;
    for (u32 k = 0; k < CBS_WORDS; k++) {
        const u32 v = snx_ld_le32(got + 4 * k);
        if (v == want[k]) continue;
        fprintf(stderr, "constant buffer slots: %s: word %u read %#x, expected %#x\n", what, k, v, want[k]);
        wrong = 1;
    }
    return wrong;
}

static int check_cb_slots(void) {
    if (!g_settings.draw_slots || !g_spirv_translate.cb_bda) {
        puts("SKIP constant buffer slots: draw_slots is off, or constant buffers are not read by device address here");
        return 0;
    }
    if (!g_vk.feat.fragmentStoresAndAtomics) {
        puts("SKIP constant buffer slots: the device has no stores in fragment programs");
        return 0;
    }
    const u64 gpu = 0x8ef000000ull, cpu = HEAP_BASE + 0x13800000;
    const u64 fs = 0x1000, stream = gpu + 0x8000, target = gpu + 0x50000;
    const u64 c0 = gpu + 0x3000, c0b = gpu + 0x3800, b1 = gpu + 0x10000, b1b = gpu + 0x11000, b2 = gpu + 0x12000;
    const u64 res[4] = {gpu + 0x48000, gpu + 0x48100, gpu + 0x48200, gpu + 0x48300};
    /* a whole 2 MiB window, which a region of guest memory in place takes whole (uma.c) */
    CHECK(mem_map(cpu, 0x200000, MS_NORMAL, PERM_RW) == 0);
    gmmu_map(gpu, cpu, 0x200000);
    g_renderer->mem_may_have_changed();
    g_cbs_gpu = gpu;
    g_cbs_cpu = cpu;
    GpuChannel* channel = calloc(1, sizeof *channel);
    CHECK(channel);
    channel->id = 161;
    const u64 vertex[] = {0xefd9ff800807ff00ull, 0xeff1ff800707ff00ull, 0xe30000000007000full};
    const float position[12] = {-1, -1, 0, 1, 1, -1, 0, 1, -1, 1, 0, 1};
    CHECK(!gmem_write(stream, position, sizeof position));
    CHECK(mesh_program(gpu, vertex, sizeof vertex / sizeof *vertex, 0));
    CHECK(!cbs_program(gpu + fs));
    static u8 unset[0x400];
    memset(unset, 0xa5, sizeof unset);
    CHECK(!gmem_write(res[0], unset, sizeof unset));
    cbs_banks(c0, res[0], b1, 0x11110000, 0x11110004);
    const u32 w2 = 0x22220000;
    cbs_words(b2, &w2, 1);
    u32* r = channel->r3d;
    r[0x582] = (u32)(gpu >> 32);
    r[0x583] = (u32)gpu;
    r[0x810] = r[0x850] = 1;
    r[0x851] = fs;
    r[0x64b] = 1;
    r[0x286] = 0x6420;
    r[0x3fd] = r[0x3fe] = CBS_SIDE << 16;
    r[0x680] = 0x1111;
    r[MAXWELL3D_RASTERIZE_ENABLE] = 1;
    all_samples(r);
    const float transform[6] = {CBS_SIDE / 2, CBS_SIDE / 2, 0.5f, CBS_SIDE / 2, CBS_SIDE / 2, 0.5f};
    memcpy(r + 0x280, transform, sizeof transform);
    r[0x458] = 1u << 21 | 7u << 27;
    r[0x700] = 0x1000 | 16;
    r[0x701] = (u32)(stream >> 32);
    r[0x702] = (u32)stream;
    r[0x7c0] = (u32)((stream + sizeof position - 1) >> 32);
    r[0x7c1] = (u32)(stream + sizeof position - 1);
    g_renderer->method_barrier(5);
    vk_lock();
    rt_clear_format(channel, target, CBS_SIDE, CBS_SIDE, 0, 0, 0xc0); /* RGBA32F */
    channel->r3d_dirty = ~0u;
    mx_draw_state_sync(channel);
    DsState* state = &channel->ds;
    state->blend.en[0] = 0;
    state->blend.mask[0] = 15;
    /* a draw's read of the window in place makes the region over it (as check_uma_texture_region does), which the
       slots read in: where guest memory is copied, or no region is made, slots are looked up at each draw */
    VkBuffer rb;
    u64 ro;
    const int place = vk_uma() && !vk_uma_imports_dear() && vk_buf_get_input(b1, 256, 4, &rb, &ro) &&
                      vk_uma_read(b1, 0x200, 16, &rb, &ro);
    u64 before[40], after[40];
    vk_render_slot_counts(before);
    int bad = cbs_draw(channel, state, c0, b1, b2);
    vk_render_end();
    vk_finish();
    vk_unlock();
    /* the CPU writes banks 0 and 1 at the same addresses between the submissions */
    CHECK(!bad);
    cbs_banks(c0, res[1], b1, 0x33330000, 0x33330004);
    vk_lock();
    bad = cbs_draw(channel, state, c0, b1, b2);
    vk_render_end();
    vk_finish();
    vk_unlock();
    CHECK(!bad);
    /* two draws in one submission: bank 0 elsewhere for the second, with its own result buffer */
    cbs_banks(c0b, res[2], b1, 0x33330000, 0x33330004);
    vk_lock();
    bad = cbs_draw(channel, state, c0, b1, b2) || cbs_draw(channel, state, c0b, b1, b2);
    vk_render_end();
    vk_finish();
    vk_unlock();
    CHECK(!bad);
    vk_render_slot_counts(after);
    const u64 kept = after[0] - before[0];
    /* bank 1 at another address */
    cbs_banks(c0, res[3], b1b, 0x44440000, 0x44440004);
    vk_lock();
    bad = cbs_draw(channel, state, c0, b1b, b2);
    vk_render_end();
    vk_finish();
    vk_unlock();
    CHECK(!bad);
    const u8* base = GP(cpu);
    int wrong = cbs_expect("the first submission", base + (res[0] - gpu), 0x11110000, 0x11110004, w2) +
                cbs_expect("the second, after the CPU's writes", base + (res[1] - gpu), 0x33330000, 0x33330004, w2) +
                cbs_expect("the second draw of one submission", base + (res[2] - gpu), 0x33330000, 0x33330004, w2) +
                cbs_expect("bank 1 at another address", base + (res[3] - gpu), 0x44440000, 0x44440004, w2);
    vk_render_slot_counts(after);
    if (place && !kept) fprintf(stderr, "constant buffer slots: the second draw of a submission kept no slot\n");
    if (after[7] != before[7])
        fprintf(stderr, "constant buffer slots: draw_state_check found %llu slots wrong\n",
                (unsigned long long)(after[7] - before[7]));
    CHECK(!wrong && (kept || !place) && after[7] == before[7]);
    /* where guest memory is copied and the GPU mirror keeps it, a bank that no one wrote since the mirror's last sync
       (bank 2, from the second submission on) is taken at the mirror's address, not looked up and copied again */
    const u64 mirrored = after[VK_SLOT_N_TEST_MIRROR] - before[VK_SLOT_N_TEST_MIRROR];
    const int mirror = !place && !g_settings.draw_state_check && vk_mirror_on();
    if (mirror && !mirrored)
        fprintf(stderr,
                "constant buffer slots: the GPU mirror is on and served 0 banks of %llu looked up at the draw\n",
                (unsigned long long)(after[3] - before[3]));
    CHECK(!mirror || mirrored);
    free(channel);
    CHECK(mem_unmap(cpu, 0x200000) == 0); /* the window back for the checks after this one */
    printf("PASS constant buffer slots: the CPU's writes between submissions read, %s, %llu slots kept in a "
           "submission, %llu read in place, %llu served by the GPU mirror, %llu looked up at the draw\n",
           place ? "guest memory in a region" : "guest memory copied (no slot kept)", (unsigned long long)kept,
           (unsigned long long)(after[1] - before[1]), (unsigned long long)mirrored,
           (unsigned long long)(after[3] - before[3]));
    return 0;
}

/* The events of a slot read in place (draw_slots=2, gpu/vk/render.c in_slot_try), on one slot of the tests: kept while
   nothing moved and past a write in place over other pages. A write in place over its pages keeps it, but its stamps
   are made again, with the barrier that orders the read after the write (uma.c's order). A new submission keeps it,
   with its stamps made again for that submission. The pages mapped again end it (the mappings change) */
static int check_slot_events(void) {
    if (g_settings.draw_slots < 2 || !vk_uma() || vk_uma_imports_dear()) {
        puts("SKIP slot events: draw_slots is under 2, or guest memory is not read in place here");
        return 0;
    }
    const u64 gpu = 0x8f1000000ull, cpu = HEAP_BASE + 0x12e00000, at = gpu + 0x4000, len = 0x400;
    VkBuffer b, wb;
    u64 o, wo;
    CHECK(mem_map(cpu, 0x200000, MS_NORMAL, PERM_RW) == 0);
    gmmu_map(gpu, cpu, 0x200000);
    memset(GP(cpu), 0x5a, 0x10000);
    g_renderer->mem_may_have_changed();
    vk_lock();
    vk_render_end();
    CHECK(vk_buf_get_input(at, 256, 4, &b, &o)); /* a draw reads it in place: a region over the window */
    vk_finish();
    int got[8], k = 0;
    got[k++] = vk_render_slot_probe(at, len, &b, &o); /* 1: read */
    got[k++] = vk_render_slot_probe(at, len, &b, &o); /* 2: kept */
    CHECK(vk_uma_write(gpu + 0x8000, 0x100, 4, 1, &wb, &wo)); /* a write in place elsewhere */
    rec_CmdFillBuffer(vk_cmd(), wb, wo, 0x100, 0x11111111u);
    vk_uma_writes_commit();
    got[k++] = vk_render_slot_probe(at, len, &b, &o); /* 2: kept */
    CHECK(vk_uma_write(at + 0x100, 0x100, 4, 1, &wb, &wo)); /* a write in place over its pages */
    rec_CmdFillBuffer(vk_cmd(), wb, wo, 0x100, 0x22222222u);
    vk_uma_writes_commit();
    const u64 barriers = vk_uma_barrier_count();
    got[k++] = vk_render_slot_probe(at, len, &b, &o); /* 2: kept, its stamps made again after a barrier */
    const int ordered = vk_uma_barrier_count() != barriers;
    got[k++] = vk_render_slot_probe(at, len, &b, &o); /* 2: kept */
    vk_finish();
    got[k++] = vk_render_slot_probe(at, len, &b, &o); /* 2: a new submission, its stamps made again */
    vk_unlock();
    CHECK(mem_unmap(cpu, 0x200000) == 0 && mem_map(cpu, 0x200000, MS_NORMAL, PERM_RW) == 0);
    g_renderer->mem_may_have_changed();
    vk_lock();
    const int after_map = vk_render_slot_probe(at, len, &b, &o); /* not kept: 1 or 0 (no region yet) */
    vk_finish();
    vk_unlock();
    static const int want[6] = {1, 2, 2, 2, 2, 2};
    int wrong = after_map == 2 || !ordered;
    if (!ordered) fprintf(stderr, "slot events: no barrier before the read kept past a write in place over it\n");
    for (int i = 0; i < k; i++)
        if (got[i] != want[i]) {
            fprintf(stderr, "slot events: probe %d gave %d, expected %d\n", i, got[i], want[i]);
            wrong = 1;
        }
    if (after_map == 2) fprintf(stderr, "slot events: the slot held past the pages mapped again\n");
    CHECK(!wrong);
    CHECK(mem_unmap(cpu, 0x200000) == 0);
    printf("PASS slot events: kept while nothing moved, past a write in place elsewhere, past one over its pages (with "
           "a barrier) and past a new submission; ended by the pages mapped again\n");
    return 0;
}

/* A translation that holds constant buffer words (a BRX's jump table, read when it is translated: VkSh.cbr), kept by
   its draw's fold seal (draw_slots=3, gpu/vk/render.c fold_seal_holds). The fragment program loads entry 0 of a table
   in bank 1 and jumps through it: entry 0 = 0 jumps to a store of 0xa, 48 to a store of 0xb, through the result buffer
   that c[0][0x130] names. Three draws in one epoch, each with its store a result added, which ends a seal. Then the CPU writes 48 into
   the table, a new epoch takes the write in, and the next draw must store 0xb */
static int fold_program(u64 address) {
    const u64 ops[] = {cba_mov_c(6, 0, 0x130), cba_mov_c(7, 0, 0x134),
                       0xEF94000000070000ull | 1ull << 36 | 0xffull << 8 | 13, /* LDC.B32 R13, c[1][RZ] */
                       0x50B0000000070F00ull,                                  /* NOP */
                       0xE250000000070D0Full,                                  /* BRX R13 */
                       0x010000000007100Aull | 0xaull << 20,                   /* MOV32I R10, 0xa */
                       cba_stg(0, 10), 0xE30000000007000Full, 0x50B0000000070F00ull,
                       0x010000000007100Aull | 0xbull << 20, /* MOV32I R10, 0xb */
                       cba_stg(0, 10), 0xE30000000007000Full};
    const u32 n = sizeof ops / sizeof *ops;
    u64 code[40] = {0};
    u32 at = 10;
    code[3] = 0xff;
    code[9] = 15;
    for (u32 i = 0; i < n; i++) {
        if (!(i % 3)) code[at++] = 0x001f8000fc0007e0ull;
        code[at++] = ops[i];
    }
    u8 bytes[sizeof code];
    for (u32 i = 0; i < at; i++) snx_st_le64(bytes + i * 8, code[i]);
    CHECK(!gmem_write(address, bytes, (u64)at * 8));
    return 0;
}
static int check_fold_seal(void) {
    if (g_settings.draw_slots < 3 || !g_vk.feat.fragmentStoresAndAtomics) {
        puts("SKIP fold seals: draw_slots is under 3, or the device has no stores in fragment programs");
        return 0;
    }
    const u64 gpu = 0x8f3000000ull, cpu = HEAP_BASE + 0x13a00000;
    const u64 fs = 0x1000, stream = gpu + 0x8000, target = gpu + 0x50000, c0 = gpu + 0x3000, table = gpu + 0x10000,
              res = gpu + 0x48000;
    CHECK(mem_map(cpu, 0x200000, MS_NORMAL, PERM_RW) == 0);
    gmmu_map(gpu, cpu, 0x200000);
    g_renderer->mem_may_have_changed();
    g_cbs_gpu = gpu;
    g_cbs_cpu = cpu;
    GpuChannel* channel = calloc(1, sizeof *channel);
    CHECK(channel);
    channel->id = 163;
    const u64 vertex[] = {0xefd9ff800807ff00ull, 0xeff1ff800707ff00ull, 0xe30000000007000full};
    const float position[12] = {-1, -1, 0, 1, 1, -1, 0, 1, -1, 1, 0, 1};
    CHECK(!gmem_write(stream, position, sizeof position));
    CHECK(mesh_program(gpu, vertex, sizeof vertex / sizeof *vertex, 0));
    CHECK(!fold_program(gpu + fs));
    const u32 desc[3] = {(u32)res, (u32)(res >> 32), 4}, entries[2] = {0, 0x7ffffff8u};
    cbs_words(c0 + 0x130, desc, 3);
    cbs_words(table, entries, 2);
    vk_ww_new_epoch();
    u32* r = channel->r3d;
    r[0x582] = (u32)(gpu >> 32);
    r[0x583] = (u32)gpu;
    r[0x810] = r[0x850] = 1;
    r[0x851] = fs;
    r[0x64b] = 1;
    r[0x286] = 0x6420;
    r[0x3fd] = r[0x3fe] = CBS_SIDE << 16;
    r[0x680] = 0x1111;
    r[MAXWELL3D_RASTERIZE_ENABLE] = 1;
    all_samples(r);
    const float transform[6] = {CBS_SIDE / 2, CBS_SIDE / 2, 0.5f, CBS_SIDE / 2, CBS_SIDE / 2, 0.5f};
    memcpy(r + 0x280, transform, sizeof transform);
    r[0x458] = 1u << 21 | 7u << 27;
    r[0x700] = 0x1000 | 16;
    r[0x701] = (u32)(stream >> 32);
    r[0x702] = (u32)stream;
    r[0x7c0] = (u32)((stream + sizeof position - 1) >> 32);
    r[0x7c1] = (u32)(stream + sizeof position - 1);
    g_renderer->method_barrier(5);
    vk_lock();
    rt_clear_format(channel, target, CBS_SIDE, CBS_SIDE, 0, 0, 0xc0);
    channel->r3d_dirty = ~0u;
    mx_draw_state_sync(channel);
    DsState* state = &channel->ds;
    state->blend.en[0] = 0;
    state->blend.mask[0] = 15;
    u64 before[40], mid[40], after[40];
    vk_render_slot_counts(before);
    const u64 kept0 = g_vk_draw_kept;
    /* the first draw makes the kept entry, the second reads the words and seals them. Each draw's store is a result
       added, which ends the seal: the later draws read the words again */
    int bad = 0;
    for (int k = 0; k < 3; k++) bad |= cbs_draw(channel, state, c0, table, table);
    vk_render_end();
    vk_finish();
    vk_render_slot_counts(mid);
    vk_unlock();
    const u32 first = snx_ld_le32(GP(cpu + (res - gpu)));
    const u32 jump_b = 48;
    cbs_words(table, &jump_b, 1);
    vk_ww_new_epoch(); /* the guest's submission after the write */
    vk_lock();
    bad |= cbs_draw(channel, state, c0, table, table);
    vk_render_end();
    vk_finish();
    vk_render_slot_counts(after);
    vk_unlock();
    const u32 second = snx_ld_le32(GP(cpu + (res - gpu)));
    const u64 held = mid[VK_SLOT_N_TEST_SEAL_KEPT] - before[VK_SLOT_N_TEST_SEAL_KEPT],
              read = mid[VK_SLOT_N_TEST_SEAL_KEPT + 1] - before[VK_SLOT_N_TEST_SEAL_KEPT + 1],
              wrong = after[VK_SLOT_N_TEST_WRONG] - before[VK_SLOT_N_TEST_WRONG];
    if (first != 0xa || second != 0xb)
        fprintf(stderr, "fold seals: the draws stored %#x and %#x, expected 0xa and 0xb\n", first, second);
    if (!read) fprintf(stderr, "fold seals: the kept draws read no words (%llu kept)\n",
                       (unsigned long long)(g_vk_draw_kept - kept0));
    CHECK(!bad && first == 0xa && second == 0xb && read && !wrong);
    free(channel);
    CHECK(mem_unmap(cpu, 0x200000) == 0);
    printf("PASS fold seals: the CPU's write of the jump table taken at the next epoch (%llu seals held, %llu words "
           "read: each draw's store is a result, which ends a seal)\n",
           (unsigned long long)held, (unsigned long long)read);
    return 0;
}
