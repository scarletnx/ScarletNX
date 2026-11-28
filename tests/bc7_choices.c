/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The BC7 encoder's choices (gpu/vk/bc7_choices.c), without a GPU: a level's words are made zero, a strip's come back
   at its place, and a level of another count under the same key starts over. The game's file written at the exit,
   packed by zstd into less than its records, gives the same words back in the next run; a file of another encoder's
   version, one cut short and one whose frame is not zstd's are said with both values and read none. The levels are
   copied under the renderer's lock, as the exit's save runs beside the GPU thread. A run that kept none leaves the
   last run's file as it was */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "nx/gpu/vk/bc7_choices.c"

static char g_said[2048]; /* the lines logged, in turn */
void logf_(int lvl, const char* fmt, ...) {
    va_list ap;
    char line[1024];
    (void)lvl;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    fputs(line, stdout);
    strncat(g_said, line, sizeof g_said - strlen(g_said) - 1);
}

/* the renderer's lock, which the exit's save copies the levels under (its own thread beside the GPU thread's puts) */
static int g_locked, g_lock_calls, g_put_on_unlock;
void vk_lock(void) {
    g_locked++;
    g_lock_calls++;
}
void vk_unlock(void) {
    g_locked--;
    if (g_put_on_unlock) { /* the GPU thread's put the moment the save lets the lock go */
        g_put_on_unlock = 0;
        static const u64 late[2] = {9, 9};
        vk_bc7_choices_take(late, 3);
    }
}

/* the BC7 cache's bound, which the choices' cap is an eighth of (32 MiB at least) */
static u64 g_cache_max;
u64 vk_bc7_cache_max(void) { return g_cache_max; }

static unsigned checks;
#define CHECK(x)                                                                                                       \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(x)) {                                                                                                    \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                                                    \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

/* every level kept let go, as a new run starts with none */
static void forget_all(void) {
    for (u32 i = 0; i < g_bc7_choices.cap; i++) free(g_bc7_choices.map[i].words);
    free(g_bc7_choices.map);
    g_bc7_choices.map = NULL;
    g_bc7_choices.cap = g_bc7_choices.used = 0;
    g_bc7_choices.bytes = 0;
    g_bc7_choices.dropped_old = g_bc7_choices.dropped_cap = 0;
}

int main(void) {
    char dir[] = "/tmp/snx-bc7-choices-XXXXXX", path[256], tmp[300];
    CHECK(mkdtemp(dir) != NULL);
    snprintf(path, sizeof path, "%s/game.bc7choice", dir);
    const u64 a[2] = {1, 2}, b[2] = {3, 4};
    /* a level's words start zero; a strip's land at its place */
    u16* w = vk_bc7_choices_take(a, 100);
    CHECK(w && !w[0] && !w[99] && vk_bc7_choices_find(a, 100) == w && !vk_bc7_choices_find(b, 100));
    const u32 got[3] = {0x1006u, 0x3F1u, 0xA05u}; /* bits past the twelfth are not a choice's */
    vk_bc7_choices_put(a, 100, 40, got, 3);
    CHECK(w[39] == 0 && w[40] == 6 && w[41] == 0x3F1 && w[42] == 0xA05 && w[43] == 0);
    vk_bc7_choices_put(a, 100, 99, got, 3); /* past the level's end: nothing */
    CHECK(w[99] == 0);
    u16* w2 = vk_bc7_choices_take(b, 7);
    CHECK(w2);
    w2[6] = 0x123;
    /* another count under a key: another level, made again */
    CHECK(!vk_bc7_choices_find(a, 50));
    /* written at the exit, read as the next run starts: the same words */
    CHECK(vk_bc7_choices_load(path) == 0); /* no file yet: the first run */
    const int calls = g_lock_calls;
    g_put_on_unlock = 1; /* a level put while the save packs and writes: not in this file, nor in its head's count */
    vk_bc7_choices_save();
    CHECK(g_lock_calls > calls && g_locked == 0 && g_bc7_choices.used == 3); /* copied under the lock, let go */
    forget_all();
    CHECK(!vk_bc7_choices_find(a, 100));
    g_said[0] = 0;
    CHECK(vk_bc7_choices_load(path) == 2 && !strstr(g_said, "its head says"));
    CHECK(strstr(g_said, "choices of 2 levels ("));
    w = vk_bc7_choices_find(a, 100);
    w2 = vk_bc7_choices_find(b, 7);
    CHECK(w && w2 && w[40] == 6 && w[41] == 0x3F1 && w[42] == 0xA05 && !w[0] && w2[6] == 0x123);
    /* a run that kept none leaves the file as it was */
    forget_all();
    vk_bc7_choices_save();
    CHECK(vk_bc7_choices_load(path) == 2);
    /* a file of another encoder's version: not read, said with both */
    FILE* f = fopen(path, "r+b");
    CHECK(f);
    u64 other = VK_BC7_ENCODER_VERSION + 7;
    CHECK(fseek(f, 16, SEEK_SET) == 0 && fwrite(&other, 8, 1, f) == 1 && fclose(f) == 0);
    forget_all();
    g_said[0] = 0;
    CHECK(vk_bc7_choices_load(path) == 0 && !g_bc7_choices.used);
    char want[200];
    snprintf(want, sizeof want, "of BC7 encoder %llu, not this build's \"%s\" of encoder %u", (unsigned long long)other,
             BC7_CHOICES_MAGIC, (unsigned)VK_BC7_ENCODER_VERSION);
    CHECK(strstr(g_said, want));
    /* the file is the records packed: a level of repeated words takes far less than its 2 bytes a block */
    forget_all();
    w = vk_bc7_choices_take(a, 100000);
    for (u32 i = 0; i < 100000; i++) w[i] = (u16)(i % 7 + 1);
    vk_bc7_choices_save();
    FILE* sized = fopen(path, "rb");
    CHECK(sized && fseek(sized, 0, SEEK_END) == 0);
    const long whole = ftell(sized);
    CHECK(fclose(sized) == 0 && whole > 56 && whole < 100000 * 2 / 10);
    forget_all();
    CHECK(vk_bc7_choices_load(path) == 1 && (w = vk_bc7_choices_find(a, 100000)) && w[99999] == 99999 % 7 + 1);
    /* cut short: its head says more packed bytes than follow it, so nothing is read */
    snprintf(tmp, sizeof tmp, "%s", path);
    CHECK(truncate(tmp, whole - 3) == 0);
    forget_all();
    g_said[0] = 0;
    CHECK(vk_bc7_choices_load(path) == 0 && !g_bc7_choices.used);
    snprintf(want, sizeof want, "but %ld follow its head", whole - 3 - 56);
    CHECK(strstr(g_said, want));
    /* the frame's first bytes overwritten: zstd refuses it, and the line says so with both sizes */
    vk_bc7_choices_take(b, 7);
    vk_bc7_choices_save();
    f = fopen(path, "r+b");
    CHECK(f && fseek(f, 56, SEEK_SET) == 0 && fwrite("garbage!", 8, 1, f) == 1 && fclose(f) == 0);
    forget_all();
    g_said[0] = 0;
    CHECK(vk_bc7_choices_load(path) == 0 && !g_bc7_choices.used && strstr(g_said, "could not be unpacked to the"));
    /* runs: each save the next run's number; a level no run used in 8 goes, and the line says how many */
    forget_all();
    g_bc7_choices.run = 0;
    const u64 stale[2] = {5, 5}, fresh[2] = {6, 6};
    vk_bc7_choices_take(stale, 10);
    vk_bc7_choices_save(); /* run 0: the stale level used */
    for (u32 r = 1; r <= 8; r++) {
        forget_all();
        g_bc7_choices.reused = g_bc7_choices.made = 0;
        g_said[0] = 0;
        CHECK(vk_bc7_choices_load(path) >= 1 && g_bc7_choices.run == r);
        if (r == 8) CHECK(!vk_bc7_choices_find(stale, 10)); /* expired on load in RAM before save */
        vk_bc7_choices_take(fresh, 10);                     /* used every run: it stays */
        vk_bc7_choices_save();
        if (r < 8) CHECK(strstr(g_said, "0 no run used in 8 went"));
    }
    CHECK(strstr(g_said, "1 no run used in 8 went"));
    forget_all();
    CHECK(vk_bc7_choices_load(path) == 1 && vk_bc7_choices_find(fresh, 10) && !vk_bc7_choices_find(stale, 10));
    /* the cap: past it the levels of older runs go whole in RAM and in the file, and this run's keep the first met */
    forget_all();
    g_bc7_choices.run = 20;
    g_cache_max = 0; /* the cap at its floor, 32 MiB */
    CHECK(vk_bc7_choices_cap() == 32ull << 20);
    u64 key[2] = {100, 0};
    for (u32 i = 0; i < 10; i++, key[1]++) vk_bc7_choices_take(key, 1u << 20); /* 10 levels of 2 MiB, run 20 */
    vk_bc7_choices_save();
    forget_all();
    CHECK(vk_bc7_choices_load(path) == 10 && g_bc7_choices.run == 21);
    key[1] = 50;
    for (u32 i = 0; i < 10; i++, key[1]++) CHECK(vk_bc7_choices_take(key, 1u << 20) != NULL); /* 10 more in run 21 */
    /* run 20's levels already went in memory so RAM never grew past the 32 MiB cap */
    CHECK(g_bc7_choices.used == 10 && choices_mem_bytes() <= vk_bc7_choices_cap());
    key[1] = 0;
    CHECK(!vk_bc7_choices_find(key, 1u << 20));
    g_said[0] = 0;
    vk_bc7_choices_save();
    CHECK(strstr(g_said, "10 past the cap of 32 MB"));
    forget_all();
    CHECK(vk_bc7_choices_load(path) == 10);
    key[1] = 50;
    CHECK(vk_bc7_choices_find(key, 1u << 20)); /* run 21's stayed */
    key[1] = 0;
    CHECK(!vk_bc7_choices_find(key, 1u << 20)); /* run 20's went */
    /* one run alone past the cap: the first levels fit in RAM, the rest are refused instead of growing past it */
    forget_all();
    g_bc7_choices.run = 22;
    key[0] = 200;
    u32 kept_one = 0;
    for (u32 i = 0; i < 20; i++) {
        key[1] = i;
        if (vk_bc7_choices_take(key, 1u << 20)) kept_one++;
    }
    CHECK(kept_one == 15 && g_bc7_choices.used == 15 && choices_mem_bytes() <= vk_bc7_choices_cap());
    g_said[0] = 0;
    vk_bc7_choices_save();
    CHECK(strstr(g_said, "5 past the cap of 32 MB"));
    /* replacing an older run's key with a larger count counts the new size against this run's kept levels */
    forget_all();
    g_bc7_choices.run = 23;
    const u64 k_old[2] = {300, 1}, k_rep[2] = {300, 2}, k_new[2] = {300, 3};
    CHECK(vk_bc7_choices_take(k_old, 1u << 20) && vk_bc7_choices_take(k_rep, 5u << 20)); /* 2 MiB + 10 MiB, run 23 */
    vk_bc7_choices_save();
    forget_all();
    CHECK(vk_bc7_choices_load(path) == 2 && g_bc7_choices.run == 24);
    CHECK(vk_bc7_choices_take(k_new, 9u << 20) != NULL); /* +18 MiB in run 24: 30 MiB total fits */
    CHECK(!vk_bc7_choices_take(k_rep, 8u << 20));        /* 18 + 16 = 34 MiB > 32 MiB: refused, old k_rep stays */
    CHECK(vk_bc7_choices_find(k_rep, 5u << 20) && choices_mem_bytes() <= vk_bc7_choices_cap());
    CHECK(vk_bc7_choices_take(k_rep, 6u << 20) != NULL); /* 18 + 12 = 30 MiB: evicts run 23's k_old, replaces k_rep */
    CHECK(!vk_bc7_choices_find(k_old, 1u << 20) && vk_bc7_choices_find(k_new, 9u << 20) &&
          vk_bc7_choices_find(k_rep, 6u << 20) && choices_mem_bytes() <= vk_bc7_choices_cap());
    g_cache_max = 8ull * (64ull << 20); /* an eighth of the BC7 cache's bound when that is more */
    CHECK(vk_bc7_choices_cap() == 64ull << 20);
    remove(path);
    rmdir(dir);
    printf("PASS bc7_choices: %u checks\n", checks);
    return 0;
}
