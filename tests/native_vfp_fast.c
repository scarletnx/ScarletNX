/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The setting fp_fast (snx_x64_fp_fast) through the native back end's steps, against the soft-float helpers lane by
   lane. With it on, the vector FADD, FSUB, FMUL, FMULX, FDIV, FABD, FMLA and FSQRT may leave FPSR's flags as the host
   left them, and under FPCR.FZ may keep a tiny operand or result the console flushes; everything else is held exact:
   every lane where FZ is clear or no operand or result is tiny, every NaN result (FMULX's infinity by a zero is 2.0),
   every lane in a rounding mode other than nearest with its FPSR. FRECPS, FRSQRTS, FMAX, FMIN, FMAXNM and FMINNM do
   not look at the setting: their lanes and FPSR are held exact, an infinity by a zero among their operands on purpose.
   And the setting must do something on an x86-64 host: some operations of the first kind leave FPSR unraised */
#include "steps.h"
#include "common/cpu/recompiler/x64/x64_codegen.h"
#include <stdio.h>
#include <string.h>

static int failures;
static u64 next(u64* s) {
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return *s;
}

enum { MINMAX = 100, SQRT = 200 }; /* MINMAX + minimum + 2 * numeric */
typedef struct {
    const char* name;
    u32 word; /* the 4S form, Vd 0, Vn 1, Vm 2; bit 22 makes it 2D */
    int op;   /* SNX_FP_*, -1 for FMLA, MINMAX's or SQRT */
    int fast; /* one of the operations fp_fast changes */
} Insn;
static const Insn g_insns[] = {
    {"FADD", 0x4E22D420u, SNX_FP_ADD, 1},
    {"FSUB", 0x4EA2D420u, SNX_FP_SUB, 1},
    {"FMUL", 0x6E22DC20u, SNX_FP_MUL, 1},
    {"FDIV", 0x6E22FC20u, SNX_FP_DIV, 1},
    {"FMULX", 0x4E22DC20u, SNX_FP_MULX, 1},
    {"FABD", 0x6EA2D420u, SNX_FP_ABD, 1},
    {"FMLA", 0x4E22CC20u, -1, 1},
    {"FSQRT", 0x6EA1F820u, SQRT, 1},
    {"FRECPS", 0x4E22FC20u, SNX_FP_RECPS, 0},
    {"FRSQRTS", 0x4EA2FC20u, SNX_FP_RSQRTS, 0},
    {"FMAX", 0x4E22F420u, MINMAX + 0, 0},
    {"FMIN", 0x4EA2F420u, MINMAX + 1, 0},
    {"FMAXNM", 0x4E22C420u, MINMAX + 2, 0},
    {"FMINNM", 0x4EA2C420u, MINMAX + 3, 0},
};
#define NINSN (sizeof g_insns / sizeof *g_insns)

/* a lane: a normal value near 1 one time in two, else a zero, a denormal, an infinity, a quiet NaN or the normal
   range's ends, of either sign */
static u64 lane_value(u64* s, int width) {
    u64 r = next(s), sign = (r >> 63) << (width - 1);
    int ebits = width == 32 ? 8 : 11, fbits = width - 1 - ebits;
    u64 emax = ((u64)1 << ebits) - 1, frac = next(s) & (((u64)1 << fbits) - 1), bias = emax >> 1;
    switch (r % 12) {
        case 0: return sign;
        case 1: return sign | (frac ? frac : 1);
        case 2: return sign | emax << fbits;
        case 3: return sign | emax << fbits | ((u64)1 << (fbits - 1)) | (frac >> 1);
        case 4: return sign | (u64)1 << fbits | frac;
        case 5: return sign | (emax - 1) << fbits | frac;
        default: return sign | (bias - 4 + next(s) % 9) << fbits | frac;
    }
}
static void set_lane(V128* v, int width, int i, u64 x) {
    if (width == 32)
        v->s[i] = (u32)x;
    else
        v->d[i] = x;
}
static u64 get_lane(const V128* v, int width, int i) { return width == 32 ? v->s[i] : v->d[i]; }

int main(void) {
    STEPS_REQUIRE();
    Steps steps;
    char error[1024];
    u64 seed = 0x5DEECE66Dull << 16 | 0x0B;
    unsigned checks = 0, skipped = 0, unraised = 0, infzero = 0;
    size_t k;
    int dbl, i, lane;
    snx_x64_fp_fast(1);
    if (steps_begin(&steps, 1, STEPS_HOST, error, sizeof(error))) return snx_error("%s", error);
    for (k = 0; k < NINSN; k++)
        for (dbl = 0; dbl < 2; dbl++) steps_add(&steps, g_insns[k].word | (u32)dbl << 22, 0x1000, 0);
    if (steps_load(&steps, error, sizeof(error))) return snx_error("%s", error);
    for (k = 0; k < NINSN; k++)
        for (dbl = 0; dbl < 2; dbl++) {
            int width = dbl ? 64 : 32, lanes = 128 / width;
            const u64 mag = width == 32 ? 0x7FFFFFFFull : 0x7FFFFFFFFFFFFFFFull;
            const u64 inf = width == 32 ? 0x7F800000ull : 0x7FF0000000000000ull;
            const u64 least = width == 32 ? 0x00800000ull : 0x0010000000000000ull; /* the smallest normal */
            Step step = steps_at(&steps, k * 2 + (size_t)dbl);
            for (i = 0; i < 20000; i++) {
                CPU c, ref;
                RtAPI rt = {.cas128 = snx_runtime_cas128};
                u64 r = next(&seed), want[4];
                u32 fpcr = 0, fpsr = r & 1 ? 0x10u : 0;
                int bad = 0, rounding;
                memset(&c, 0, sizeof c);
                c.rt = &rt;
                if (r % 8 == 1) fpcr = (u32)(1 + next(&seed) % 3) << 22; /* a rounding mode other than nearest */
                if (r % 8 == 2) fpcr = 1u << 24;                         /* FZ */
                if (r % 8 == 3) fpcr = 1u << 25;                         /* DN */
                if (r % 8 == 4) fpcr = 3u << 24;                         /* FZ and DN */
                rounding = (fpcr >> 22 & 3) != 0;
                for (lane = 0; lane < lanes; lane++) {
                    set_lane(&c.v[0], width, lane, lane_value(&seed, width));
                    set_lane(&c.v[1], width, lane, lane_value(&seed, width));
                    set_lane(&c.v[2], width, lane, lane_value(&seed, width));
                }
                if (i % 16 == 0) { /* an infinity by a zero in lane 0, either way round */
                    u64 sign = (u64)(next(&seed) & 1) << (width - 1);
                    set_lane(&c.v[i & 16 ? 1 : 2], width, 0, sign | inf);
                    set_lane(&c.v[i & 16 ? 2 : 1], width, 0, (u64)(next(&seed) & 1) << (width - 1));
                }
                c.fpcr = fpcr;
                c.fpsr = fpsr;
                ref = c;
                for (lane = 0; lane < lanes; lane++) {
                    u64 d = get_lane(&c.v[0], width, lane), n = get_lane(&c.v[1], width, lane);
                    u64 m = get_lane(&c.v[2], width, lane);
                    int op = g_insns[k].op;
                    want[lane] = op < 0       ? snx_fp_fma_c(&ref, d, n, m, width)
                                 : op == SQRT ? snx_fp_unary_c(&ref, n, width, SNX_FP_SQRT)
                                 : op >= MINMAX
                                     ? snx_fp_minmax_c(&ref, n, m, width, (op - MINMAX) & 1, (op - MINMAX) >> 1)
                                     : snx_fp_binary_c(&ref, n, m, width, op);
                }
                step_run(step, &c);
                checks++;
                for (lane = 0; lane < lanes; lane++) {
                    u64 got = get_lane(&c.v[0], width, lane), w = width == 32 ? (u32)want[lane] : want[lane];
                    u64 d = get_lane(&ref.v[0], width, lane) & mag, n = get_lane(&ref.v[1], width, lane) & mag,
                        m = get_lane(&ref.v[2], width, lane) & mag;
                    int tiny = (n && n < least) || (m && m < least) || (g_insns[k].op < 0 && d && d < least) ||
                               ((w & mag) && (w & mag) < least) || ((got & mag) && (got & mag) < least);
                    if ((n == inf && !m) || (m == inf && !n)) infzero++;
                    if (got == w) continue;
                    if (g_insns[k].fast && !rounding && (fpcr & 1u << 24) && tiny) { /* FZ's tiny values: allowed */
                        skipped++;
                        continue;
                    }
                    bad = 1;
                }
                if (!g_insns[k].fast || rounding) {
                    if (c.fpsr != ref.fpsr) bad = 1;
                } else if (c.fpsr != ref.fpsr) {
                    unraised++;
                }
                if (bad && failures++ < 8) {
                    fprintf(stderr, "%s.%s, FPCR %08x, FPSR %08x:", g_insns[k].name, dbl ? "2D" : "4S", fpcr, fpsr);
                    for (lane = 0; lane < lanes; lane++)
                        fprintf(stderr, " [%llx %llx %llx: %llx, expected %llx]",
                                (unsigned long long)get_lane(&ref.v[0], width, lane),
                                (unsigned long long)get_lane(&ref.v[1], width, lane),
                                (unsigned long long)get_lane(&ref.v[2], width, lane),
                                (unsigned long long)get_lane(&c.v[0], width, lane),
                                (unsigned long long)(width == 32 ? (u32)want[lane] : want[lane]));
                    fprintf(stderr, " FPSR %08x, expected %08x\n", c.fpsr, ref.fpsr);
                }
            }
        }
    steps_end(&steps);
#if defined(__x86_64__) || defined(_M_X64)
    if (!unraised) {
        fprintf(stderr, "fp_fast changed nothing: every operation raised FPSR's flags as the helpers do\n");
        failures++;
    }
#endif
    printf("fp_fast through the %s steps: %u checks (%u lanes of an infinity by a zero), %u FZ lanes let through, "
           "%u with FPSR's flags not raised, %d failed\n",
           steps_name(), checks, infzero, skipped, unraised, failures);
    return failures != 0;
}
