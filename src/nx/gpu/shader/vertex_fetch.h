/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
#ifndef SNX_VERTEX_FETCH_H
#define SNX_VERTEX_FETCH_H
#include "common/utilities/spirv_emit.h"
#include "common/cpu/aarch64/cpu.h"

/* A vertex program's own fetch of its generic attributes by device address (ShCaps.vertex_fetch), which the SM86 and
   the Maxwell translators both emit. The words of each attribute in the stage's record (SH_RECORD_ATTR) give the
   address of its first element, the bytes from there to its stream's end, its format in the SH_ATTR_ fields
   (vk/render.c's fetch_plan) and its divisor. Each translator emits the switch on the size code with its own flow
   instructions, and these the code inside it */

/* the writer and the types the code takes: t_u64 is the 64-bit unsigned type, made before */
typedef struct {
    SpvEmitter* e;
    u32 t_bool, t_u32, t_i32, t_f32, t_v2f, t_u64, glsl;
    u32 zero; /* the u32 constant 0 */
} VfTypes;

/* The size codes a vertex program fetches: the attribute's bytes, the bytes of each component (0 for a packed
   format), and its components */
typedef struct {
    u8 code, bytes, comp, n;
} VfSize;
extern const VfSize g_vf_sizes[];
enum { VF_SIZES = 14 };

/* the n aligned words from address al on, each 0 where it starts at or past lim, the stream's end: robustness doesn't
   cover addresses, so such a word's load reads the record's scratch word */
void vf_words(const VfTypes* t, u32 al, u32 lim, u32 scratch, u32 n, u32* w);
/* the first m words of the attribute's bytes, which start sh bits into w[0] (sh 0, 8, 16 or 24) */
void vf_align(const VfTypes* t, const u32* w, u32 n, u32 sh, u32 m, u32* aw);
/* the raw bits (zero-extended) and width in bits of component k of size f (an index of g_vf_sizes) from aw */
void vf_component(const VfTypes* t, u32 f, const u32* aw, u32 k, u32* r, u32* wd);
/* component k of an attribute as the program reads it, from its bits r of wd bits (0: the format has no such
   component) and the attribute's type: an integer attribute its integer's bits, else a float. A missing component
   is 0, and 1 as the last */
u32 vf_decode(const VfTypes* t, u32 r, u32 wd, u32 type, u32 k, int integer);
/* word j from address al on, 0 where it starts at or past lim (vf_words for one word) */
u32 vf_word(const VfTypes* t, u32 al, u32 lim, u32 scratch, u32 j);
/* component k's raw bits r and width wd when the size is known only as the program runs: cb bytes a component (0
   for a packed format), pk the packed format (1 A2B10G10R10, 2 B10G11R11, else 0) and nc the components, as values;
   wd is 0 for a component the format lacks */
void vf_component_dyn(const VfTypes* t, u32 cb, u32 pk, u32 nc, const u32* aw, u32 k, u32* r, u32* wd);

#endif
