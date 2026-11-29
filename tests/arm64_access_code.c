/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* A guest access's address on the arm64 back end: A64's load takes a register offset or a displacement, not both, so
   guest memory's base plus the guest's register is made once a region (mach_a64.h's sgx_base, SGX_MEM_INDEX_OR_DISP)
   and each access of that register with a displacement is one LDR or STR at [that, #displacement], with no ADD of
   its own. Each row's words and a RET are a function, made for a host of every optional feature; its code has at most
   the row's ADDs of two registers. recompiler_arm64 holds what such code computes.
     snx-test-arm64-access-code [--print]
   --print: each row's ADDs, and nothing held */
#include "common/cpu/recompiler/codegen.h"
#include "common/cpu/recompiler/arm64/arm64_codegen.h"
#include "common/cpu/aarch64/a64_decoder.h"
#include "common/cpu/aarch64/cpu.h"
#include "common/utilities/common.h"
#include "common/utilities/endian.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BASE 0x10000u

typedef struct {
    const char* what;
    unsigned adds;     /* the most ADD Xd, Xn, Xm */
    const char* words; /* the function's words before its RET, in hex */
} Row;

static const Row k_rows[] = {
    /* LDR X1, [X0, #8]; LDR X2, [X0, #16] */
    {"two loads off a register", 1, "F9400401 F9400802"},
    /* STP X29, X30, [SP, #-32]!; STP X19, X20, [SP, #16]; LDP X19, X20, [SP, #16]; LDP X29, X30, [SP], #32: the
       pre-index's SP is the same register less 32, and the post-index's first load has no displacement */
    {"a frame's pairs", 1, "A9BE7BFD A90153F3 A94153F3 A8C27BFD"},
    /* LDP Q0, Q1, [X0, #32] */
    {"a pair of vectors", 1, "AD410400"},
    /* LDR X1, [X0, #8]; LDR X2, [X3, #8]: two registers, a base each */
    {"loads off two registers", 2, "F9400401 F9400462"},
};

static struct {
    int failures;
} g_arm64_access_code;

/* the code section of an ELF64 object, NULL where there is none */
static const unsigned char* text_of(const unsigned char* o, size_t size, size_t* length) {
    if (size < 64 || memcmp(o, "\177ELF", 4)) return NULL;
    uint64_t shoff = snx_ld_le64(o + 40);
    for (unsigned i = 0, n = snx_ld_le16(o + 60); i < n; ++i) {
        const unsigned char* sh = o + shoff + (size_t)i * 64;
        if (snx_ld_le32(sh + 4) != 1 || !(snx_ld_le64(sh + 8) & 4)) continue; /* PROGBITS, executable */
        *length = (size_t)snx_ld_le64(sh + 32);
        return o + snx_ld_le64(sh + 24);
    }
    return NULL;
}

/* ADD Xd, Xn, Xm (shifted register, no shift) */
static unsigned adds(const unsigned char* t, size_t n) {
    unsigned found = 0;
    for (size_t i = 0; i + 4 <= n; i += 4) found += (snx_ld_le32(t + i) & 0xFFE0FC00u) == 0x8B000000u;
    return found;
}

int main(int argc, char** argv) {
    int print = argc > 1 && !strcmp(argv[1], "--print");
    if (argc > 1 && !print) {
        fprintf(stderr, "%s: no such option\n", argv[1]);
        return 2;
    }
    for (size_t r = 0; r < sizeof k_rows / sizeof k_rows[0]; ++r) {
        const Row* row = &k_rows[r];
        unsigned char image[256], *object = NULL, made[4] = {0};
        const unsigned char* text;
        const char* p = row->words;
        const SnxU64 hint = BASE;
        SnxNativeOptions options = {.stale = 1};
        SnxCodegen codegen;
        size_t count = 0, size = 0, length = 0;
        char error[256] = "", *end;
        for (;; p = end) {
            unsigned long w = strtoul(p, &end, 16);
            if (end == p) break;
            snx_st_le32(image + 4 * count++, (SnxU32)w);
        }
        snx_st_le32(image + 4 * count++, 0xD65F03C0u);
        SnxCodeImage module = {.image = image, .base = BASE, .image_size = 4 * count, .text_size = 4 * count};
        if (snx_codegen_analyze(&codegen, &module, 1, &hint, 1, 1, SNX_A64_TARGET_MAX) || codegen.function_count != 1) {
            fprintf(stderr, "FAIL: %s: not one function\n", row->what);
            ++g_arm64_access_code.failures;
            continue;
        }
        int made_it =
            snx_arm64_object(&codegen, 0, 1, &options, SNX_ARM64_F_ALL, made, &object, &size, error, sizeof error) >= 0;
        if (!made_it || !made[0] || !(text = text_of(object, size, &length))) {
            fprintf(stderr, "FAIL: %s: not made: %s\n", row->what, error);
            ++g_arm64_access_code.failures;
        } else {
            unsigned got = adds(text, length);
            if (print)
                printf("%-24s %u ADDs of two registers\n", row->what, got);
            else if (got > row->adds) {
                fprintf(stderr, "FAIL: %s: %u ADDs of two registers, at most %u (the base made once)\n", row->what, got,
                        row->adds);
                ++g_arm64_access_code.failures;
            }
        }
        free(object);
        snx_codegen_free(&codegen);
    }
    printf("arm64 access code: %zu rows, %d failures\n", sizeof k_rows / sizeof k_rows[0],
           g_arm64_access_code.failures);
    return print ? 0 : g_arm64_access_code.failures != 0;
}
