/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The game's random generator, which a save state can carry (state_random): the property that matters is that a state put
   back draws exactly what the run that saved it would have drawn next. A regression here would make a state look harmless
   while it silently diverges from the run it came from, which is exactly the trap the state rules warn about. */
#include "nx/hle/rng.h"

#include <stdio.h>
#include <string.h>

static int fails;

static void expect(int cond, const char *what) {
    if (!cond) {
        printf("FAIL: %s\n", what);
        fails++;
    }
}

int main(void) {
    uint64_t a[16], b[16], c[16];
    uint64_t saved;
    unsigned i;

    /* nothing drawn yet: the state is 0, so a state file never claims a generator it does not have */
    expect(snx_rng_state() == 0, "an untouched generator has no state");
    expect(snx_rng_seeded() == 0, "an untouched generator is not seeded");

    /* one seed, one sequence */
    snx_rng_seed(12345);
    for (i = 0; i < 16; i++) a[i] = snx_rng_next();
    snx_rng_seed(12345);
    for (i = 0; i < 16; i++) b[i] = snx_rng_next();
    expect(memcmp(a, b, sizeof a) == 0, "the same seed draws the same numbers");
    expect(snx_rng_seeded() == 1, "a seeded generator says so");

    /* another seed, another sequence, and the draws are not all equal */
    snx_rng_seed(12346);
    for (i = 0; i < 16; i++) c[i] = snx_rng_next();
    expect(memcmp(a, c, sizeof a) != 0, "another seed draws other numbers");
    expect(memcmp(&c[0], &c[15], sizeof c[0]) != 0, "the draws are not a constant");

    /* the state round trip: what follows a restore is what followed the save */
    snx_rng_seed(7);
    for (i = 0; i < 5; i++) (void)snx_rng_next();
    saved = snx_rng_state();
    expect(saved != 0, "a seeded generator has a state");
    for (i = 0; i < 16; i++) a[i] = snx_rng_next();
    snx_rng_state_set(saved);
    expect(snx_rng_state() == saved, "a state put back reads as it was");
    for (i = 0; i < 16; i++) b[i] = snx_rng_next();
    expect(memcmp(a, b, sizeof a) == 0, "a restored state draws the same continuation");

    /* a state of 0 is never used: it would make every unseeded run draw the same first word */
    snx_rng_state_set(0);
    expect(snx_rng_state() == 1, "a state of 0 comes back as 1");

    if (fails) {
        printf("rng: %d check(s) failed\n", fails);
        return 1;
    }
    printf("rng: the generator is reproducible from a seed and from its state\n");
    return 0;
}
