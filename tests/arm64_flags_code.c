/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* NZCV across calls on the arm64 back end: with the program's reads of the flags (SnxNativeOptions.flag_reads, made by
   snx_arm64_flag_reads) a function stores them to the state at a call, a return or a branch out only where the
   program reads them there; with none (NULL) at every one, as before. The program: F1 compares, selects and
   returns, and F2 calls it and then branches on the flags it left (so F1's returns keep them: SNX_FLAGS_OUT); F3
   is F1's words again, called by F6, which reads nothing after; F4 selects on the flags it is entered with
   (SNX_FLAGS_IN), and F5 compares and calls it (so F5 keeps them at that call). recompiler_arm64 holds what the code
   computes with every flag stored; this is what is left out.
     snx-test-arm64-flags-code [--print]
   --print: each function's byte and its stores of flags with and without the reads, and nothing held */
#include "common/cpu/recompiler/codegen.h"
#include "common/cpu/recompiler/arm64/arm64_codegen.h"
#include "common/cpu/recompiler/mach/native.h"
#include "common/cpu/aarch64/a64_decoder.h"
#include "common/cpu/aarch64/cpu.h"
#include "common/utilities/common.h"
#include "common/utilities/endian.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BASE  0x10000u
#define FUNCS 6u

static const uint32_t k_words[] = {
    0xEB01001Fu, 0x9A810000u, 0xD65F03C0u,              /* F1: CMP X0, X1; CSEL X0, X0, X1, EQ; RET */
    0x97FFFFFDu, 0x54000040u, 0x91000400u, 0xD65F03C0u, /* F2: BL F1; B.EQ the RET; ADD X0, X0, #1; RET */
    0xEB01001Fu, 0x9A810000u, 0xD65F03C0u,              /* F3: F1's words */
    0x9A810000u, 0xD65F03C0u,                           /* F4: CSEL X0, X0, X1, EQ; RET */
    0xEB01001Fu, 0x97FFFFFDu, 0xD65F03C0u,              /* F5: CMP X0, X1; BL F4; RET */
    0xEB01001Fu, 0x97FFFFF7u, 0xD65F03C0u,              /* F6: CMP X0, X1; BL F3; RET */
};
static const uint64_t k_start[FUNCS] = {BASE, BASE + 12, BASE + 28, BASE + 40, BASE + 48, BASE + 60};
/* each function's byte, then the program's */
static const unsigned char k_reads[FUNCS + 1] = {SNX_FLAGS_OUT, 0, 0, SNX_FLAGS_IN, 0, 0, SNX_FLAGS_IN};
/* whether each function stores flags with the reads: F1 for its caller, F5 for its callee */
static const unsigned char k_stores[FUNCS] = {1, 0, 0, 0, 1, 0};
/* and with none: every one that writes them */
static const unsigned char k_stores_all[FUNCS] = {1, 0, 1, 0, 1, 1};

static struct {
    int failures;
} g_arm64_flags_code;
#define FAIL(...)                                                                                                      \
    do {                                                                                                               \
        fprintf(stderr, "FAIL: ");                                                                                     \
        fprintf(stderr, __VA_ARGS__);                                                                                  \
        fputc('\n', stderr);                                                                                           \
        ++g_arm64_flags_code.failures;                                                                                 \
    } while (0)

typedef struct {
    uint64_t at, size; /* in the code section */
} Fn;

/* the code section of an ELF64 object and each F_<start>'s place in it: 0, -1 where there is no such object */
static int read_object(const unsigned char* o, size_t size, const unsigned char** text, size_t* length, Fn* fn) {
    uint64_t shoff;
    unsigned n, i, code = 0;
    const unsigned char* symtab = NULL;
    size_t nsyms = 0;
    const char* names = NULL;
    if (size < 64 || memcmp(o, "\177ELF", 4)) return -1;
    shoff = snx_ld_le64(o + 40), n = snx_ld_le16(o + 60);
    for (i = 0; i < n; ++i) {
        const unsigned char* sh = o + shoff + (size_t)i * 64;
        if (snx_ld_le32(sh + 4) == 1 && snx_ld_le64(sh + 8) & 4) { /* PROGBITS, executable */
            code = i;
            *length = (size_t)snx_ld_le64(sh + 32);
            *text = o + snx_ld_le64(sh + 24);
        } else if (snx_ld_le32(sh + 4) == 2) { /* SYMTAB, its names in the section sh_link names */
            const unsigned char* str = o + shoff + (size_t)snx_ld_le32(sh + 40) * 64;
            symtab = o + snx_ld_le64(sh + 24);
            nsyms = (size_t)(snx_ld_le64(sh + 32) / 24);
            names = (const char*)o + snx_ld_le64(str + 24);
        }
    }
    if (!code || !symtab) return -1;
    for (size_t k = 0; k < nsyms; ++k) {
        const unsigned char* s = symtab + 24 * k;
        const char* name = names + snx_ld_le32(s);
        if (snx_ld_le16(s + 6) != code || strncmp(name, "F_", 2)) continue;
        uint64_t start = strtoull(name + 2, NULL, 16);
        for (unsigned f = 0; f < FUNCS; ++f)
            if (k_start[f] == start) fn[f].at = snx_ld_le64(s + 8), fn[f].size = snx_ld_le64(s + 16);
    }
    return 0;
}

/* the stores to the state's n, z, cf or vf in the code's words: STRB, STRH or STR Wt at [X19, #offset], scaled or
   unscaled (X19 holds the state's address SNX_ARM64_STATE_BIAS past it) */
static unsigned flag_stores(const unsigned char* t, uint64_t at, uint64_t size) {
    static const size_t flags[4] = {offsetof(CPU, n), offsetof(CPU, z), offsetof(CPU, cf), offsetof(CPU, vf)};
    unsigned found = 0;
    for (uint64_t k = at; k + 4 <= at + size; k += 4) {
        const uint32_t w = snx_ld_le32(t + k);
        long long off;
        if ((w >> 5 & 31) != 19 || w >> 30 > 2) continue;
        if ((w & 0x3FC00000u) == 0x39000000u)
            off = (long long)(w >> 10 & 0xFFF) << (w >> 30);
        else if ((w & 0x3FE00C00u) == 0x38000000u)
            off = (long long)(w >> 12 & 0x1FF) - (w >> 20 & 1 ? 0x200 : 0);
        else
            continue;
        for (unsigned f = 0; f < 4; ++f) found += off + SNX_ARM64_STATE_BIAS == (long long)flags[f];
    }
    return found;
}

static void check(int with, int print) {
    unsigned char image[sizeof k_words], made[FUNCS + 1] = {0}, reads[FUNCS + 1], *object = NULL;
    const unsigned char* text = NULL;
    SnxCodeImage module = {.image = image, .base = BASE};
    SnxNativeOptions options = {.stale = 1};
    size_t size = 0, length = 0;
    char error[256] = "";
    SnxCodegen codegen;
    Fn fn[FUNCS] = {{0}};
    const char* what = with ? "with the program's reads" : "with no reads given";
    for (size_t i = 0; i < sizeof k_words / 4; ++i) snx_st_le32(image + 4 * i, k_words[i]);
    module.image_size = module.text_size = sizeof image;
    if (snx_codegen_analyze(&codegen, &module, 1, k_start, FUNCS, 1, SNX_A64_TARGET_SWITCH) ||
        codegen.function_count != FUNCS) {
        FAIL("the analysis found %zu functions, not %u", codegen.function_count, FUNCS);
        return;
    }
    size_t sites[3] = {1, 1, 1};
    snx_arm64_flag_reads(&codegen, reads, sites);
    if (sites[0] || sites[1] || sites[2])
        FAIL("%zu, %zu and %zu calls and branches counted as left with the last flags stored, not 0", sites[0],
             sites[1], sites[2]);
    for (unsigned f = 0; with && f <= FUNCS; ++f) {
        if (print)
            printf("reads[%u] = %u\n", f, reads[f]);
        else if (reads[f] != k_reads[f])
            FAIL("%s's byte is %u, not %u", f < FUNCS ? "a function" : "the program", reads[f], k_reads[f]);
    }
    if (with) options.flag_reads = reads;
    if (snx_arm64_object(&codegen, 0, FUNCS, &options, 0, made, &object, &size, error, sizeof error) < 0)
        FAIL("%s: not made: %s", what, error);
    else if (read_object(object, size, &text, &length, fn))
        FAIL("%s: no code or no F_ symbols in its object of %zu bytes", what, size);
    else
        for (unsigned f = 0; f < FUNCS; ++f) {
            const unsigned got = fn[f].size ? flag_stores(text, fn[f].at, fn[f].size) : 0;
            const unsigned want = with ? k_stores[f] : k_stores_all[f];
            if (print)
                printf("%s: F_%llX stores %u flags\n", what, (unsigned long long)k_start[f], got);
            else if (!made[f] || !fn[f].size)
                FAIL("%s: F_%llX is not made", what, (unsigned long long)k_start[f]);
            else if ((got != 0) != want)
                FAIL("%s: F_%llX stores %u flags to the state, where %s", what, (unsigned long long)k_start[f], got,
                     want ? "some are read after it" : "none is read after it");
        }
    free(object);
    snx_codegen_free(&codegen);
}

int main(int argc, char** argv) {
    int print = argc > 1 && !strcmp(argv[1], "--print");
    if (argc > 1 && !print) {
        fprintf(stderr, "%s: no such option\n", argv[1]);
        return 2;
    }
    check(1, print);
    check(0, print);
    printf("arm64 flags code: %u functions twice, %d failures\n", FUNCS, g_arm64_flags_code.failures);
    return print ? 0 : g_arm64_flags_code.failures != 0;
}
