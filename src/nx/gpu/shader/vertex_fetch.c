/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The code of a vertex program's own attribute fetch that the SM86 and the Maxwell translators share
   (vertex_fetch.h). It came from sm86_translate.c's prologue, with each expression as it was, so the SM86 programs'
   SPIR-V stays the same */
#include "nx/gpu/shader/vertex_fetch.h"

static u32 cu(const VfTypes* c, u32 v) { return spv_emit_constant_u32(c->e, c->t_u32, v); }
static u32 cf(const VfTypes* c, float v) { return spv_emit_constant_f32(c->e, c->t_f32, v); }
static u32 to_f(const VfTypes* c, u32 v) { return spv_emit_unary(c->e, SPV_OP_BITCAST, c->t_f32, v); }
static u32 to_u(const VfTypes* c, u32 v) { return spv_emit_unary(c->e, SPV_OP_BITCAST, c->t_u32, v); }
static u32 op2(const VfTypes* c, u32 opcode, u32 type, u32 a, u32 b) { return SPV(c->e, opcode, type, a, b); }
static u32 c64(const VfTypes* c, u64 v) { return spv_emit_constant64(c->e, c->t_u64, v); }
static u32 ubits(const VfTypes* c, u32 v, u32 offset, u32 count) {
    return spv_emit_ternary(c->e, SPV_OP_BIT_FIELD_U_EXTRACT, c->t_u32, v, cu(c, offset), cu(c, count));
}
static u32 u_equal(const VfTypes* c, u32 a, u32 b) { return spv_emit_binary(c->e, SPV_OP_I_EQUAL, c->t_bool, a, b); }
static u32 u_select(const VfTypes* c, u32 cond, u32 a, u32 b) {
    return spv_emit_ternary(c->e, SPV_OP_SELECT, c->t_u32, cond, a, b);
}
static u32 f_select(const VfTypes* c, u32 cond, u32 a, u32 b) {
    return spv_emit_ternary(c->e, SPV_OP_SELECT, c->t_f32, cond, a, b);
}
/* The size codes a vertex program fetches: the attribute's bytes, the bytes of each component (0 for a packed
   format), and its components */
const VfSize g_vf_sizes[VF_SIZES] = {{0x01, 16, 4, 4}, {0x02, 12, 4, 3}, {0x04, 8, 4, 2}, {0x12, 4, 4, 1},
                                      {0x03, 8, 2, 4},  {0x05, 6, 2, 3},  {0x0F, 4, 2, 2}, {0x1B, 2, 2, 1},
                                      {0x0A, 4, 1, 4},  {0x13, 3, 1, 3},  {0x18, 2, 1, 2}, {0x1D, 1, 1, 1},
                                      {0x30, 4, 0, 4},  {0x31, 4, 0, 3}};
/* the n aligned words from address al on, each 0 where it starts at or past lim, the stream's end: robustness doesn't
   cover addresses, so such a word's load reads the record's scratch word. The word with the stream's last bytes ends
   past lim where the stream ends inside a word, and the renderer binds that word whole (render_draw_main) */
void vf_words(const VfTypes* c, u32 al, u32 lim, u32 scratch, u32 n, u32* w) {
    const u32 t64 = c->t_u64;
    for (u32 j = 0; j < n; j++) {
        u32 at = j ? op2(c, SPV_OP_I_ADD, t64, al, c64(c, 4u * j)) : al;
        u32 inside = op2(c, SPV_OP_U_LESS_THAN, c->t_bool, at, lim);
        u32 pointer =
            spv_emit_address_pointer(c->e, c->t_u32, spv_emit_ternary(c->e, SPV_OP_SELECT, t64, inside, at, scratch));
        w[j] = u_select(c, inside, spv_emit_load_aligned(c->e, c->t_u32, pointer, 4, 0), c->zero);
    }
}
u32 vf_word(const VfTypes* c, u32 al, u32 lim, u32 scratch, u32 j) {
    u32 w;
    vf_words(c, j ? op2(c, SPV_OP_I_ADD, c->t_u64, al, c64(c, 4u * j)) : al, lim, scratch, 1, &w);
    return w;
}
/* the first m words of the attribute's bytes, which start sh bits into w[0] (sh 0, 8, 16 or 24): w[j] >> sh, with
   the low bits of w[j + 1] above. (x << 1) << (31 - sh) is x << (32 - sh), and defined at sh 0, where it is 0 */
void vf_align(const VfTypes* c, const u32* w, u32 n, u32 sh, u32 m, u32* aw) {
    for (u32 j = 0; j < m; j++) {
        aw[j] = op2(c, SPV_OP_SHIFT_RIGHT_LOGICAL, c->t_u32, w[j], sh);
        if (j + 1 >= n) continue;
        u32 high =
            op2(c, SPV_OP_SHIFT_LEFT_LOGICAL, c->t_u32, op2(c, SPV_OP_SHIFT_LEFT_LOGICAL, c->t_u32, w[j + 1], cu(c, 1)),
                op2(c, SPV_OP_I_SUB, c->t_u32, cu(c, 31), sh));
        aw[j] = op2(c, SPV_OP_BITWISE_OR, c->t_u32, aw[j], high);
    }
}
/* an unsigned float of 5 exponent bits over mb mantissa bits (B10G11R11's components) as f32 bits: a denormal is
   m 2^(-14 - mb), exponent 31 an infinity or a NaN */
static u32 small_float(const VfTypes* c, u32 v, u32 mb) {
    u32 m = ubits(c, v, 0, mb), e = ubits(c, v, mb, 5);
    u32 mantissa = op2(c, SPV_OP_SHIFT_LEFT_LOGICAL, c->t_u32, m, cu(c, 23 - mb));
    u32 normal =
        op2(c, SPV_OP_BITWISE_OR, c->t_u32,
            op2(c, SPV_OP_SHIFT_LEFT_LOGICAL, c->t_u32, spv_emit_iadd_u32(c->e, c->t_u32, e, cu(c, 112)), cu(c, 23)),
            mantissa);
    u32 special = op2(c, SPV_OP_BITWISE_OR, c->t_u32, cu(c, 0x7F800000u), mantissa);
    u32 denormal = to_u(c, op2(c, SPV_OP_F_MUL, c->t_f32, spv_emit_unary(c->e, SPV_OP_CONVERT_U_TO_F, c->t_f32, m),
                               cf(c, 1.0f / (float)(1u << (14 + mb)))));
    return u_select(c, u_equal(c, e, c->zero), denormal, u_select(c, u_equal(c, e, cu(c, 31)), special, normal));
}
/* component k of an attribute as the program reads it, from its bits r (zero-extended) of wd bits (0: the format has
   no such component) and the attribute's type: an integer attribute (attr_int_mask) its integer's bits, as its Input
   variable had them, and else a float. A missing component is 0, and 1 as the last */
u32 vf_decode(const VfTypes* c, u32 r, u32 wd, u32 type, u32 k, int integer) {
    u32 s = to_u(c, spv_emit_ternary(c->e, SPV_OP_BIT_FIELD_S_EXTRACT, c->t_i32,
                                     spv_emit_unary(c->e, SPV_OP_BITCAST, c->t_i32, r), c->zero, wd));
    u32 value = u_select(c, u_equal(c, type, cu(c, 3)), s, r);
    u32 one = cu(c, integer ? 1u : 0x3F800000u);
    if (!integer) {
        /* the largest value of wd bits: (1 << (wd & 31)) - 1 is defined at wd 32 too, where the select takes ~0 */
        u32 most = u_select(c, u_equal(c, wd, cu(c, 32)), cu(c, 0xFFFFFFFFu),
                            op2(c, SPV_OP_I_SUB, c->t_u32,
                                op2(c, SPV_OP_SHIFT_LEFT_LOGICAL, c->t_u32, cu(c, 1),
                                    op2(c, SPV_OP_BITWISE_AND, c->t_u32, wd, cu(c, 31))),
                                cu(c, 1)));
        u32 fu = spv_emit_unary(c->e, SPV_OP_CONVERT_U_TO_F, c->t_f32, r);
        u32 fs =
            spv_emit_unary(c->e, SPV_OP_CONVERT_S_TO_F, c->t_f32, spv_emit_unary(c->e, SPV_OP_BITCAST, c->t_i32, s));
        /* the largest value is exactly 1, as Vulkan's fixed-function conversion makes it: OpFDiv may be 2.5 ulp off */
        const u32 smost = op2(c, SPV_OP_SHIFT_RIGHT_LOGICAL, c->t_u32, most, cu(c, 1));
        u32 unorm =
            f_select(c, u_equal(c, r, most), cf(c, 1.0f),
                     op2(c, SPV_OP_F_DIV, c->t_f32, fu, spv_emit_unary(c->e, SPV_OP_CONVERT_U_TO_F, c->t_f32, most)));
        u32 snorm =
            f_select(c, u_equal(c, s, smost), cf(c, 1.0f),
                     f_select(c, u_equal(c, s, op2(c, SPV_OP_I_SUB, c->t_u32, c->zero, smost)), cf(c, -1.0f),
                              spv_emit_glsl_binary(c->e, c->t_f32, c->glsl, SPV_GLSL_F_MAX,
                                                   op2(c, SPV_OP_F_DIV, c->t_f32, fs,
                                                       spv_emit_unary(c->e, SPV_OP_CONVERT_U_TO_F, c->t_f32, smost)),
                                                   cf(c, -1.0f))));
        u32 half = spv_emit_vec4_extract(c->e, c->t_f32, SPV_EXT(c->e, c->t_v2f, SPV_GLSL_UNPACK_HALF2X16, r), 0);
        /* float: 32 bits as they are, 16 a half, and the 8-bit and packed formats unorm (the renderer gives those
           type 2) */
        u32 flt =
            f_select(c, u_equal(c, wd, cu(c, 32)), to_f(c, r), f_select(c, u_equal(c, wd, cu(c, 16)), half, unorm));
        u32 f = f_select(
            c, u_equal(c, type, cu(c, 1)), snorm,
            f_select(c, u_equal(c, type, cu(c, 2)), unorm,
                     f_select(c, u_equal(c, type, cu(c, 5)), fu, f_select(c, u_equal(c, type, cu(c, 6)), fs, flt))));
        u32 is_int = op2(c, SPV_OP_LOGICAL_OR, c->t_bool, u_equal(c, type, cu(c, 3)), u_equal(c, type, cu(c, 4)));
        value = u_select(c, is_int, value, to_u(c, f));
    }
    return u_select(c, u_equal(c, wd, c->zero), k == 3 ? one : c->zero, value);
}
void vf_component(const VfTypes* c, u32 f, const u32* aw, u32 k, u32* r, u32* wd) {
    const u32 comp = g_vf_sizes[f].comp, code = g_vf_sizes[f].code;
    if (code == 0x30) { /* A2B10G10R10: 10 bits each from bit 0, the last 2 */
        *r = ubits(c, aw[0], 10 * k, k < 3 ? 10 : 2);
        *wd = k < 3 ? 10 : 2;
    } else if (code == 0x31) { /* B10G11R11 UFLOAT: 6 and 5 mantissa bits, then 5 */
        *r = small_float(c, ubits(c, aw[0], 11 * k, k < 2 ? 11 : 10), k < 2 ? 6 : 5);
        *wd = 32;
    } else {
        *r = comp == 4 ? aw[k] : ubits(c, aw[k * comp / 4], (k * comp % 4) * 8, comp * 8);
        *wd = comp * 8;
    }
}
void vf_component_dyn(const VfTypes* c, u32 cb, u32 pk, u32 nc, const u32* aw, u32 k, u32* r, u32* wd) {
    /* a format of whole components: component k is cb bytes from byte k * cb */
    const u32 bo = op2(c, SPV_OP_I_MUL, c->t_u32, cb, cu(c, k));
    const u32 wi = op2(c, SPV_OP_SHIFT_RIGHT_LOGICAL, c->t_u32, bo, cu(c, 2));
    const u32 word =
        u_select(c, u_equal(c, wi, c->zero), aw[0],
                 u_select(c, u_equal(c, wi, cu(c, 1)), aw[1], u_select(c, u_equal(c, wi, cu(c, 2)), aw[2], aw[3])));
    const u32 off =
        op2(c, SPV_OP_SHIFT_LEFT_LOGICAL, c->t_u32, op2(c, SPV_OP_BITWISE_AND, c->t_u32, bo, cu(c, 3)), cu(c, 3));
    const u32 bits = op2(c, SPV_OP_SHIFT_LEFT_LOGICAL, c->t_u32, cb, cu(c, 3));
    const u32 plain = spv_emit_ternary(c->e, SPV_OP_BIT_FIELD_U_EXTRACT, c->t_u32, word, off, bits);
    /* the packed formats, as vf_component gives them */
    const u32 p1 = ubits(c, aw[0], 10 * k, k < 3 ? 10 : 2);
    /* B10G11R11 has three components: no extract past its 32 bits for the fourth */
    const u32 p2 = k < 3 ? small_float(c, ubits(c, aw[0], 11 * k, k < 2 ? 11 : 10), k < 2 ? 6 : 5) : c->zero;
    const u32 is1 = u_equal(c, pk, cu(c, 1)), is2 = u_equal(c, pk, cu(c, 2));
    *r = u_select(c, is1, p1, u_select(c, is2, p2, plain));
    const u32 w = u_select(c, is1, cu(c, k < 3 ? 10 : 2), u_select(c, is2, cu(c, 32), bits));
    *wd = u_select(c, op2(c, SPV_OP_U_LESS_THAN, c->t_bool, cu(c, k), nc), w, c->zero);
}
