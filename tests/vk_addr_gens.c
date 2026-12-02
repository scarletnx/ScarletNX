/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The generations by address (gpu/vk/addr_gens.c): a write's bump of ADDR_GENS_WRITE and of its share of
   ADDR_GENS_TEX is left out for a slot that no read summed since the slot's last bump, and never where a reader
   would miss a write. One thread: the order of a read's mark and a write's take is the code's, which the file's own
   comment argues */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nx/gpu/vk/addr_gens.c"

#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "vk_addr_gens:%d: %s\n", __LINE__, #c);                                                    \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (0)

#define GRANULE (1ull << ADDR_GENS_SHIFT)

/* a write to a slot nobody summed since its last bump bumps nothing, in the space and in ADDR_GENS_TEX; one that a
   read summed bumps once, whatever the writes after it */
static int skips_case(void) {
    const u64 a = 37 * GRANULE, other = 911 * GRANULE; /* two granules of other slots */
    u32 w0 = 0, t0 = 0, w = 0, t = 0;
    u64 done0, left0, done, left;
    CHECK(slot_of(a >> ADDR_GENS_SHIFT) != slot_of(other >> ADDR_GENS_SHIFT));
    addr_gens_write_counts(&done0, &left0);
    /* no read yet: the uploads' case, a write over a granule that no texture's sum reads */
    for (u32 k = 0; k < 1000; k++) addr_gens_bump(ADDR_GENS_WRITE, other, 256);
    addr_gens_write_counts(&done, &left);
    if (done != done0 || left != left0 + 1000)
        fprintf(stderr, "1000 writes to a slot no read summed: %llu bumps and %llu left out (0 and 1000 expected)\n",
                (unsigned long long)(done - done0), (unsigned long long)(left - left0));
    CHECK(done == done0 && left == left0 + 1000);
    /* a read, then three writes: the first bumps, and the sum has moved by one in both spaces */
    CHECK(addr_gens_read(ADDR_GENS_WRITE, a, 16, &w0) && addr_gens_read(ADDR_GENS_TEX, a, 16, &t0));
    for (u32 k = 0; k < 3; k++) addr_gens_bump(ADDR_GENS_WRITE, a + 8 * k, 4);
    addr_gens_write_counts(&done, &left);
    CHECK(done == done0 + 1 && left == left0 + 1002);
    CHECK(addr_gens_read(ADDR_GENS_WRITE, a, 16, &w) && addr_gens_read(ADDR_GENS_TEX, a, 16, &t));
    if (w != w0 + 1 || t != t0 + 1)
        fprintf(stderr, "three writes after a read: the sums moved by %u and %u (1 and 1 expected)\n", w - w0, t - t0);
    CHECK(w == w0 + 1 && t == t0 + 1);
    /* that read asked again: the next write bumps again */
    addr_gens_bump(ADDR_GENS_WRITE, a, 4);
    CHECK(addr_gens_read(ADDR_GENS_WRITE, a, 16, &w) && w == w0 + 2);
    CHECK(addr_gens_read(ADDR_GENS_TEX, a, 16, &t) && t == t0 + 2);
    /* a reader of ADDR_GENS_TEX alone: the write bumps its sum, and nothing in ADDR_GENS_WRITE, which no one asked */
    u32 wq = 0;
    addr_gens_write_counts(&done0, &left0);
    CHECK(addr_gens_read(ADDR_GENS_TEX, other, 16, &t0));
    addr_gens_bump(ADDR_GENS_WRITE, other, 4);
    addr_gens_write_counts(&done, &left);
    CHECK(addr_gens_read(ADDR_GENS_TEX, other, 16, &t) && t == t0 + 1 && done == done0 && left == left0 + 1);
    /* the other spaces bump as before, read or not, and ADDR_GENS_TEX with them */
    CHECK(addr_gens_read(ADDR_GENS_TEX, a, 16, &t0));
    addr_gens_bump(ADDR_GENS_TAKE, a, 4);
    addr_gens_bump(ADDR_GENS_TAKE, a, 4);
    addr_gens_bump(ADDR_GENS_GPU, a, 4);
    CHECK(addr_gens_read(ADDR_GENS_TEX, a, 16, &t) && t == t0 + 3);
    CHECK(addr_gens_read(ADDR_GENS_TAKE, a, 16, &wq) && wq >= 2);
    puts("address generations: 1000 writes to a slot that no read summed bump nothing, a write after a read bumps "
         "once in its space and in the textures' sum, the other spaces as before");
    return 0;
}

static u32 test_random(void) {
    static u64 seed = 0x243F6A8885A308D3ull;
    seed = seed * 6364136223846793005ull + 1442695040888963407ull;
    return (u32)(seed >> 33);
}
/* The property the readers lean on, over random reads and writes: a reader that kept a range's sum finds another sum
   whenever a write touched a granule of the range since it read. A sum may also move with no write of the range (two
   granules in one slot), which only costs a check */
static int sound_case(void) {
    enum { READERS = 64, STEPS = 200000 };
    struct {
        u64 a, size;
        u32 sum;
        int space, written;
    } r[READERS];
    u64 stale = 0, moved = 0;
#define NEXT() test_random()
    for (u32 i = 0; i < READERS; i++) {
        const u32 g = NEXT(), in = NEXT(), len = NEXT();
        r[i].a = (u64)(g % 4096) * GRANULE + in % GRANULE;
        r[i].size = 1 + len % (3 * GRANULE);
        r[i].space = NEXT() & 1 ? ADDR_GENS_WRITE : ADDR_GENS_TEX;
        r[i].written = 0;
        CHECK(addr_gens_read(r[i].space, r[i].a, r[i].size, &r[i].sum));
    }
    for (u32 s = 0; s < STEPS; s++) {
        const u32 i = NEXT() % READERS;
        if (NEXT() % 4) { /* a write, near a reader's range more often than not */
            const u32 near = NEXT() & 1, where = NEXT(), len = NEXT();
            const u64 a = near ? r[i].a + where % r[i].size : (u64)(where % 4096) * GRANULE,
                      size = 1 + len % (2 * GRANULE);
            addr_gens_bump(ADDR_GENS_WRITE, a, size);
            const u64 f = a >> ADDR_GENS_SHIFT, l = (a + size - 1) >> ADDR_GENS_SHIFT;
            for (u32 k = 0; k < READERS; k++) {
                const u64 rf = r[k].a >> ADDR_GENS_SHIFT, rl = (r[k].a + r[k].size - 1) >> ADDR_GENS_SHIFT;
                if (f <= rl && rf <= l) r[k].written = 1;
            }
            continue;
        }
        u32 sum = 0;
        CHECK(addr_gens_read(r[i].space, r[i].a, r[i].size, &sum));
        if (r[i].written && sum == r[i].sum) {
            fprintf(
                stderr,
                "step %u: a reader of %s over [%llx, +%llx) finds the sum it kept, %u, after a write to its range\n", s,
                r[i].space == ADDR_GENS_WRITE ? "ADDR_GENS_WRITE" : "ADDR_GENS_TEX", (unsigned long long)r[i].a,
                (unsigned long long)r[i].size, sum);
            return 1;
        }
        stale += r[i].written != 0;
        moved += sum != r[i].sum;
        r[i].sum = sum;
        r[i].written = 0;
    }
#undef NEXT
    u64 done, left;
    addr_gens_write_counts(&done, &left);
    CHECK(stale && moved >= stale && left);
    printf("address generations: %llu reads after a write to their range all found another sum (%llu sums moved); "
           "%llu bumps of a slot made and %llu left out\n",
           (unsigned long long)stale, (unsigned long long)moved, (unsigned long long)done, (unsigned long long)left);
    return 0;
}

/* with the log on, its reader keeps entries by slot and sums nothing: every write is logged, and bumps the textures'
   sum, read or not */
static void log_count(u32 slot, u32 kind, void* ctx) {
    (void)slot;
    u32* n = ctx;
    n[kind < 3 ? kind : 2]++;
}
static int log_case(void) {
    const u64 a = 2500 * GRANULE;
    u32 t0 = 0, t = 0, n[3] = {0};
    addr_gens_log_start();
    const u64 tail = addr_gens_log_head();
    CHECK(addr_gens_read(ADDR_GENS_TEX, a, 16, &t0));
    for (u32 k = 0; k < 5; k++) addr_gens_bump(ADDR_GENS_WRITE, a, 4);
    CHECK(addr_gens_log_drain(tail, log_count, n) == tail + 5 && n[ADDR_GENS_LOG_OTHER] == 5 && !n[ADDR_GENS_LOG_ALL]);
    CHECK(addr_gens_read(ADDR_GENS_TEX, a, 16, &t) && t == t0 + 5);
    puts("address generations: with the log on, five writes of one slot are five entries and five bumps of the "
         "textures' sum");
    return 0;
}

int main(void) {
    if (skips_case() || sound_case() || log_case()) return 1; /* the log's case last: the log stays on */
    return 0;
}
