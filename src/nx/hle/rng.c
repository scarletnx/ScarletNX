/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The game's random service draws from one generator for the process (hle/services/misc.c). Its whole state is one word,
   which is what lets a save state carry it (`state_random`) so a load continues the sequence the saving run would have
   drawn.

   splitmix64: one word of state, fast, and good enough for a game's draws. It is not a cryptographic generator and must not
   be used as one. */
#include "nx/hle/rng.h"

#define RNG_GAMMA 0x9e3779b97f4a7c15ull

static uint64_t g_state;
static int g_ready;

static uint64_t mix(uint64_t z) {
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

/* A named seed mixes into a state, so two nearby seeds do not give nearby sequences. Seed 0 means "no seed": the state
   starts at 1, never at 0, because a state of 0 has no defence against a run that forgot to seed it */
void snx_rng_seed(uint64_t seed) {
    uint64_t s = seed ? mix(seed * RNG_GAMMA) : 1u;
    g_state = s ? s : 1u; /* a state of 0 is the "no state" the accessors report, so it is never a state */
    g_ready = 1;
}

int snx_rng_seeded(void) { return g_ready; }

uint64_t snx_rng_next(void) {
    if (!g_ready) snx_rng_seed(0);
    g_state += RNG_GAMMA;
    return mix(g_state);
}

uint64_t snx_rng_state(void) { return g_ready ? g_state : 0u; }

/* The state is put back exactly as it was: masking a bit here would silently diverge from the run that saved it */
void snx_rng_state_set(uint64_t state) {
    g_state = state ? state : 1u;
    g_ready = 1;
}
