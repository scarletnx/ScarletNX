/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The game's random service (hle/services/misc.c) draws from this generator, and a save state can carry its state so a load
   continues the same sequence. See rng.c for what it is and is not. It uses only stdint, so a test can compile it alone. */
#ifndef SNX_NX_HLE_RNG_H
#define SNX_NX_HLE_RNG_H

#include <stdint.h>

/* A seed a run named (random_seed), or 0 to start from a state of 1: call it once, before the first draw */
void snx_rng_seed(uint64_t seed);
int snx_rng_seeded(void);

/* The next 64 bits. The first call seeds the generator to 1 when nothing seeded it */
uint64_t snx_rng_next(void);

/* The whole state, one word. 0 when nothing was drawn or set yet. A state put back draws exactly what the run that saved
   it would have drawn next */
uint64_t snx_rng_state(void);
void snx_rng_state_set(uint64_t state);

#endif
