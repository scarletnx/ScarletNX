/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* A game module of the native back end's code (nx/loader/module_a64.c, module_arm.c). The builders are this program's
   own (module_a64.c here, module_arm.c in nx_module_native_arm.c), so the test chooses what the native back end
   leaves:
   - every function or block the native back end's: the module, nothing said;
   - a function with an instruction it has no code for: made, the instruction undefined where it runs, and said;
   - one it leaves (as one longer than its branches reach is), or a block it leaves: the module refused, naming the
     code, its address, its first instruction and why;
   - a --layout the native back end does not order its functions by yet, and a host with no native back end: refused,
     naming the option and its value; a profile cache's key made, and its missing
     file said
     nx_module_native FOLDER   (where its modules go) */
#include "common/cpu/recompiler/mach/native.h"
#include "common/cpu/recompiler/x64/x64_cache.h"
#include "common/utilities/common.h"
#include "nx/loader/module.h"
#include "nx/loader/module_abi.h"
#include "nx/loader/module_a64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define SUFFIX ".dll"
#else
#define SUFFIX ".so"
#endif
#define TEXT_OFF 0x1000u
#define F1       (SNX_CODE_BASE + TEXT_OFF + 0x10u) /* the second function: ADD X0, X0, #1; B f2 */
#define F2       (SNX_CODE_BASE + TEXT_OFF + 0x18u) /* the third, which only f1's B reaches: a hint makes it one */
#define ADD_ONE  0x91000400u
#define HEAVY    0x180000u /* the 1.5 MiB a unit's object is grown to (g_nx_module_native.heavy) */

static struct {
    int failures;
    SnxU32 without;  /* a word the native back end is to have no code for, 0 for none */
    int leave;       /* F1 left by the native back end, as one it can't make whole is */
    int no_native;   /* the host is to have no native back end */
    size_t chunk;    /* the instructions a unit takes, 0 for each function a unit */
    size_t heavy;    /* a unit of this many functions comes out as an object of HEAVY bytes, 0 for none */
    char said[8192]; /* the errors the builder said since the last build, a line each */
    unsigned char memory[TEXT_OFF + 0x1000];
} g_nx_module_native;

static int test_cached_object(SnxCodegen* codegen, size_t first, size_t last, const SnxNativeOptions* options,
                              unsigned char* made, unsigned char** object, size_t* size, int* reused, char* error,
                              size_t error_size) {
    SnxNativeOptions asked = *options;
    asked.without = &g_nx_module_native.without;
    asked.without_count = g_nx_module_native.without != 0;
    int rc = snx_native_cached_object(codegen, first, last, &asked, made, object, size, reused, error, error_size);
    for (size_t k = first; !rc && g_nx_module_native.leave && k < last; ++k)
        if (codegen->functions[k].start == F1) made[k - first] = 0;
    /* an object over a ceiling by the test's own size, zeros after what the back end made: how many bytes a back
       end takes for an instruction changes with every one of its commits, and with the module's format */
    if (!rc && g_nx_module_native.heavy && last - first == g_nx_module_native.heavy && *object && *size < HEAVY) {
        unsigned char* grown = (unsigned char*)snx_alloc(HEAVY);
        memcpy(grown, *object, *size);
        memset(grown + *size, 0, HEAVY - *size);
        free(*object);
        *object = grown;
        *size = HEAVY;
    }
    return rc;
}
static int test_native_available(void) { return !g_nx_module_native.no_native && snx_native_available(); }
#define snx_native_cached_object test_cached_object
#define snx_native_available     test_native_available
#include "nx/loader/module_a64.c"
#undef snx_native_cached_object
#undef snx_native_available

/* nx_module_native_arm.c's: the same of a 32-bit program, its failures counted */
int snx_test_arm_native(const char* folder);

#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                                \
            printf(__VA_ARGS__);                                                                                       \
            printf("\n");                                                                                              \
            ++g_nx_module_native.failures;                                                                           \
        }                                                                                                              \
    } while (0)

static void sink(const char* line) {
    size_t n = strlen(g_nx_module_native.said);
    snprintf(g_nx_module_native.said + n, sizeof g_nx_module_native.said - n, "%s\n", line);
}

/* f0: x9 = x30; bl f1; x30 = x9; ret. f1: x0 += 1; b f2. f2: x0 += 1; ret. Each function a unit */
static void program(void) {
    static const SnxU32 code[] = {0xAA1E03E9u, 0x94000003u, 0xAA0903FEu, 0xD65F03C0u,
                                  ADD_ONE,     0x14000001u, ADD_ONE,     0xD65F03C0u};
    for (size_t i = 0; i < sizeof code / sizeof *code; ++i)
        for (size_t j = 0; j < 4; ++j)
            g_nx_module_native.memory[TEXT_OFF + 4 * i + j] = (unsigned char)(code[i] >> (8 * j));
}

/* the program's module as output, with what job and options add (their output, title and the like set here): 0, or
   the builder's failure, which it said (g_nx_module_native.said) */
static int build(const char* output, SnxModuleBuild job, SnxCodegenOptions options) {
    SnxModuleImage image = {0};
    SnxProgram loaded = {0};
    image.name = "test";
    image.base = SNX_CODE_BASE;
    image.size = sizeof g_nx_module_native.memory;
    image.image = g_nx_module_native.memory;
    image.image_size = sizeof g_nx_module_native.memory;
    image.text_off = TEXT_OFF;
    image.text_size = 0x1000;
    image.is_nro = 1;
    loaded.modules = &image;
    loaded.module_count = 1;
    loaded.npdm.title_id = 0x0100000000000000ull;
    loaded.npdm.stack = 0x100000;
    loaded.npdm.is64 = 1;
    strcpy(loaded.npdm.name, "test");
    options.title = "test";
    options.abi = SNX_ABI;
    options.quiet = 1;
    options.chunk_instrs = g_nx_module_native.chunk ? g_nx_module_native.chunk : 1;
    static const SnxU64 hints[1] = {F2};
    options.hints = hints;
    options.hint_count = 1;
    job.output = output;
    job.opt = '2';
    job.jobs = 1;
    job.quiet = 1;
    g_nx_module_native.said[0] = 0;
    return snx_build_module_a64(&loaded, &options, &job);
}

/* where a file of folder's is: malloc'd */
static char* at(const char* folder, const char* name) { return snx_path_join(folder, name); }

static void a64(const char* folder) {
    SnxModuleBuild asked = {0};
    SnxCodegenOptions options = {0};
    char *module = at(folder, "a64" SUFFIX), *left = at(folder, "left" SUFFIX), wanted[512];
    /* every function the native back end's: the module, nothing said */
    CHECK(!build(module, asked, options) && snx_is_file(module) && !g_nx_module_native.said[0],
          "the module of the native back end's functions: %s", g_nx_module_native.said);
    /* an instruction it has no code for: f1's and f2's ADD */
    g_nx_module_native.without = ADD_ONE;
    int rc = build(left, asked, options);
    CHECK(!rc && snx_is_file(left) && strstr(g_nx_module_native.said, "it raises an undefined instruction where it runs") &&
              strstr(g_nx_module_native.said, "native back end: 2 of 3 functions have an instruction it has no code "
                                              "for: each made, the instruction undefined where it runs") &&
              !strstr(g_nx_module_native.said, "LLVM"),
          "the native back end makes them, the ADD undefined: %s", g_nx_module_native.said);
    /* a function it leaves otherwise */
    g_nx_module_native.leave = 1;
    free(left);
    left = at(folder, "refused" SUFFIX);
    rc = build(left, asked, options);
    g_nx_module_native.leave = 0;
    g_nx_module_native.without = 0;
    snprintf(wanted, sizeof wanted, "code_001: the function at 0x%llx, which starts with ADD", (unsigned long long)F1);
    char made[96];
    snprintf(made, sizeof made, "(91000400): the native back end (%s) did not make it\n", snx_native_name());
    CHECK(rc && !snx_is_file(left) && strstr(g_nx_module_native.said, wanted) && strstr(g_nx_module_native.said, made),
          "a function the native back end left refuses the module, naming it (%s): %s", wanted,
          g_nx_module_native.said);
    /* a --layout */
    const SnxU64 order[1] = {F1};
    asked.layout = order;
    asked.layout_count = 1;
    char* output = at(folder, "layout" SUFFIX);
    rc = build(output, asked, options);
    asked.layout = NULL;
    asked.layout_count = 0;
    CHECK(rc && !strcmp(g_nx_module_native.said,
                        "--layout of 1 addresses: the native back end does not order its functions yet\n"),
          "--layout: %s", g_nx_module_native.said);
    /* a profile cache, which there is none of: its key is made, and the file not opened */
    char* cache = at(folder, "no.jitcache");
    options.jit_cache = cache;
    free(output);
    output = at(folder, "cache" SUFFIX);
    rc = build(output, asked, options);
    options.jit_cache = NULL;
    CHECK(rc && strstr(g_nx_module_native.said, "JIT cache: ") && !strstr(g_nx_module_native.said, "key"),
          "the cache's key is made, its file missing: %s", g_nx_module_native.said);
    /* a host with no native back end */
    g_nx_module_native.no_native = 1;
    free(output);
    output = at(folder, "alone" SUFFIX);
    rc = build(output, asked, options);
    g_nx_module_native.no_native = 0;
    CHECK(rc && !strcmp(g_nx_module_native.said, "this host has no native back end to make the module\n") &&
              !snx_is_file(output),
          "a host with no native back end: %s", g_nx_module_native.said);
    free(cache);
    free(output);
    free(left);
    free(module);
}

/* A unit holds no more than its ceiling: instructions over what the ceiling takes are said, with the count in effect;
   a unit whose object still comes out over it is made again as two, the module the same at each build; a function
   that alone is over it refuses the module, named with both sizes. The objects over a ceiling are HEAVY bytes, by
   test_cached_object */
static void units(const char* folder) {
    SnxModuleBuild asked = {0};
    SnxCodegenOptions options = {0};
    /* the second build under the first one's file name, in a folder of its own: a PE or Mach-O module holds its name */
    char *module = at(folder, "units" SUFFIX), *apart = at(folder, "units-again"), *again = at(apart, "units" SUFFIX);
    char wanted[256];
    unsigned char *first = NULL, *second = NULL;
    size_t first_size = 0, second_size = 0;
    g_nx_module_native.chunk = 2000000000u;
    snprintf(wanted, sizeof wanted,
             "unit_instructions=2000000000 would make units of more than the %.1f MiB one holds "
             "on this machine: %llu in effect\n",
             (double)(snx_native_reach(NULL) / 2) / 1048576.0,
             (unsigned long long)(snx_native_reach(NULL) / 2 / UNIT_BYTES_AN_INSTRUCTION));
    CHECK(!build(module, asked, options) && snx_is_file(module) && !strcmp(g_nx_module_native.said, wanted),
          "more instructions than a unit's ceiling takes, said with the count in effect (%s): %s", wanted,
          g_nx_module_native.said);
    /* the three functions one unit of 8 instructions, which a ceiling of 1 MiB takes, and its object 1.5 MiB: it is
       split, and both halves, of the back end's own size, fit */
    g_nx_module_native.chunk = 8;
    g_nx_module_native.heavy = 3;
    asked.unit_bytes = 1u << 20;
    SnxSsaCount split = {0}, split_again = {0}, cut = {0};
    asked.ssa = &split;
    int rc = build(module, asked, options);
    asked.ssa = &split_again;
    snprintf(wanted, sizeof wanted,
             "a code unit of 8 instructions came to 1.5 MiB, more than the 1.0 MiB a unit holds "
             "on this machine: made again as two, of 1 and 2 functions\n");
    CHECK(!rc && snx_is_file(module) && !strcmp(g_nx_module_native.said, wanted),
          "a unit over its ceiling made again as two (%s): %s", wanted, g_nx_module_native.said);
    CHECK(!snx_mkdirs(apart) && !build(again, asked, options), "the same module made again in %s: %s", apart,
          g_nx_module_native.said);
    first = snx_read_file(module, &first_size);
    second = snx_read_file(again, &second_size);
    CHECK(first && second && first_size == second_size && !memcmp(first, second, first_size),
          "a module whose unit was split is the same bytes at each build (%zu and %zu)", first_size, second_size);
    free(first);
    free(second);
    /* the SSA the back end counted (the x86-64 and arm64 ones do): the same at each build, and of the unit split the
       same as of its two halves made units from the start, the split unit's own count dropped with its object */
    char* halves = at(folder, "units-halves" SUFFIX);
    g_nx_module_native.chunk = 4;
    g_nx_module_native.heavy = 0;
    asked.unit_bytes = 0;
    asked.ssa = &cut;
    CHECK(!build(halves, asked, options) && !g_nx_module_native.said[0], "the two halves as units of their own: %s",
          g_nx_module_native.said);
    asked.ssa = NULL;
    const int counted = !strcmp(snx_native_name(), "x86-64") || !strcmp(snx_native_name(), "arm64");
    /* a module's units are made whole: every region waits in its stored form, x86-64's too */
    SnxU64 kinds = 0; /* every instruction is of one kind; a function's code may be all its regions', none between */
    for (size_t k = 0; k < sizeof split.kinds / sizeof *split.kinds; ++k) kinds += split.kinds[k];
    SnxU64 between = 0; /* the parts of the code between regions are all of it */
    for (size_t k = 0; k < sizeof split.glue / sizeof *split.glue; ++k) between += split.glue[k];
    /* what waits at most is the split unit's regions in the one, the two halves' in the other: not compared */
    SnxSsaCount halved = cut;
    halved.held = split.held;
    CHECK(!memcmp(&split, &split_again, sizeof split) && !memcmp(&split, &halved, sizeof split) && cut.held &&
              (!counted || (split.instructions >= 8 && split.region_count && split.packed >= 3 * split.instructions &&
                            split.packed < split.bytes && split.held > split.packed && split.held < split.bytes &&
                            split.bytes % split.instructions == 0 && kinds == split.instructions && split.regions &&
                            split.regions + split.cold + split.pool <= split.code &&
                            split.after_call + split.one_way + split.more_ways + split.no_way == split.leaders &&
                            between + split.regions + split.cold + split.pool == split.code)),
          "the module's SSA counted the same at each build and with the unit split: %llu, %llu and %llu instructions, "
          "%llu bytes as held, %llu packed, %llu waiting at most",
          (unsigned long long)split.instructions, (unsigned long long)split_again.instructions,
          (unsigned long long)cut.instructions, (unsigned long long)split.bytes, (unsigned long long)split.packed,
          (unsigned long long)split.held);
    /* what waits is held in the bytes it takes: the stored regions, a note of 40 bytes at most with each, and under
       256 bytes of each of the three functions; a room left at the size it grew to is over that */
    CHECK(
        !counted || split.held <= split.packed + 40 * split.region_count + 3 * 256,
        "the units' regions wait in %llu bytes, over the %llu stored in %llu regions, a note each and three functions",
        (unsigned long long)split.held, (unsigned long long)split.packed, (unsigned long long)split.region_count);
    /* a budget of one byte for what waits (wait_bytes): each unit's regions pass it alone, so the units are made and
       assembled one at a time, round after round: the same module, byte for byte, as with them all waiting at once,
       the same SSA counted, and less waiting at once */
    {
        /* in a folder of its own under the same file name: a module carries its name where the format has a place for
           it (COFF's export directory, Mach-O's LC_ID_DYLIB), so two of different names differ there */
        char* aside = at(folder, "units-rounds");
        char* rounds = at(aside, "units-halves" SUFFIX);
        SnxSsaCount by_rounds = {0};
        size_t whole_size = 0, rounds_size = 0;
        asked.wait_bytes = 1;
        asked.ssa = &by_rounds;
        CHECK(!snx_mkdirs(aside) && !build(rounds, asked, options) && !g_nx_module_native.said[0],
              "the units made in rounds: %s", g_nx_module_native.said);
        asked.wait_bytes = 0;
        asked.ssa = NULL;
        unsigned char* whole = snx_read_file(halves, &whole_size);
        unsigned char* made = snx_read_file(rounds, &rounds_size);
        CHECK(whole && made && whole_size == rounds_size && !memcmp(whole, made, whole_size),
              "a module made in rounds is the same bytes as one whose units all waited (%zu and %zu)", rounds_size,
              whole_size);
        CHECK(!counted || (by_rounds.held && by_rounds.held < cut.held && by_rounds.packed == cut.packed &&
                           by_rounds.instructions == cut.instructions && by_rounds.code == cut.code),
              "in rounds %llu bytes wait at most, against %llu with every unit waiting; %llu and %llu stored",
              (unsigned long long)by_rounds.held, (unsigned long long)cut.held, (unsigned long long)by_rounds.packed,
              (unsigned long long)cut.packed);
        free(whole);
        free(made);
        free(rounds);
        free(aside);
    }
    /* the budget a machine's memory gives: a fifth of the total where that much is available past the margin (an
       eighth of the total, 512 MiB at least); what is available past the margin where that is less, down to none; a
       fifth of the total where the available is not known; no bound where nothing is */
    {
        const SnxU64 mib = (SnxU64)1 << 20, gib = (SnxU64)1 << 30;
        CHECK(snx_module_wait_budget(32 * gib, 1, 24 * gib, 1) == 32 * gib / 5, "a PC with memory to spare");
        CHECK(snx_module_wait_budget(3789 * mib, 1, 1800 * mib, 1) == 3789 * mib / 5, "a phone, most of it free");
        CHECK(snx_module_wait_budget(3789 * mib, 1, 900 * mib, 1) == 388 * mib, "a phone with other apps resident");
        CHECK(snx_module_wait_budget(3789 * mib, 1, 400 * mib, 1) == 0, "a phone with less available than the margin");
        CHECK(snx_module_wait_budget(64 * gib, 1, 9 * gib, 1) == gib,
              "a large machine with little free: an eighth kept");
        CHECK(snx_module_wait_budget(8 * gib, 1, 0, 0) == 8 * gib / 5, "the available not known");
        CHECK(snx_module_wait_budget(0, 0, 2 * gib, 1) == 2 * gib - 512 * mib, "the total not known");
        CHECK(snx_module_wait_budget(0, 0, 0, 0) == UINT64_MAX, "nothing known: no bound");
    }
    free(halves);
    /* a ceiling the functions' objects, each one's 1.5 MiB, are over: the first function refused, named */
    asked.unit_bytes = 200;
    g_nx_module_native.chunk = 1000;
    g_nx_module_native.heavy = 1;
    free(again);
    again = at(folder, "units-none" SUFFIX);
    rc = build(again, asked, options);
    snprintf(wanted, sizeof wanted,
             "the function at 0x%llx alone makes an object of 1.5 MiB, more than the 0.0 MiB a "
             "unit holds",
             (unsigned long long)(SNX_CODE_BASE + TEXT_OFF));
    CHECK(rc && !snx_is_file(again) && strstr(g_nx_module_native.said, wanted) &&
              strstr(g_nx_module_native.said, "unit_instructions=1000 would make units of more than the 0.0 MiB one "
                                              "holds on this machine: 2 in effect\n"),
          "a function over the ceiling alone refuses the module (%s): %s", wanted, g_nx_module_native.said);
    g_nx_module_native.chunk = 0;
    g_nx_module_native.heavy = 0;
    free(again);
    free(apart);
    free(module);
}

int main(int argc, char** argv) {
    if (argc != 2) {
        printf("usage: %s FOLDER\n", argv[0]);
        return 2;
    }
    if (!snx_native_available()) {
        printf("SKIP: no native back end on this host: nothing it makes to compare\n");
        return 77;
    }
    if (snx_mkdirs(argv[1])) {
        printf("FAIL: cannot make %s\n", argv[1]);
        return 1;
    }
    snx_x64_cache_ceiling(0); /* each unit made, none taken from an earlier build's */
    snx_error_sink(sink);
    program();
    a64(argv[1]);
    units(argv[1]);
    g_nx_module_native.failures += snx_test_arm_native(argv[1]);
    if (!g_nx_module_native.failures) printf("a game module of the native back end's code: as it should be\n");
    return g_nx_module_native.failures != 0;
}
