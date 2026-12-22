/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The GPU front end's cooperative-call range, for a test that compiles nvn_state.c without the front end: a state
   recreates those calls, and a fixture that never saves has nothing to record */
void gpu_set_coop_range(const void* lo, const void* hi) { (void)lo, (void)hi; }
