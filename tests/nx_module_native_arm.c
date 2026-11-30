/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* nx_module_native.c's 32-bit program: module_arm.c, here, its native back end refusing the block the test asks or
   none at all. Every block the native back end's: the module; a block it leaves, a host with no native back end for
   AArch32: refused, naming the block */
#include "common/cpu/recompiler/mach/native.h"
#include "common/cpu/recompiler/object/link.h"
#include "common/utilities/common.h"
#include "common/utilities/endian.h"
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
#define BASE     0x200000u
#define TEXT_OFF 0x1000u
#define START    (BASE + TEXT_OFF)
#define BLOCKS   3u /* A32's of an ADD and a BX LR, each 8 bytes from START, then a Thumb one */

static struct {
    int failures;
    SnxU32 refuse;   /* the block the native back end leaves, 0 for none */
    int no_native;   /* the host is to have no native back end for AArch32 */
    char said[4096]; /* the errors said since the last build, a line each */
    unsigned char memory[TEXT_OFF + 0x1000];
    SnxU64 hints[BLOCKS + 1];
} g_nx_module_native_arm;

static const char refused[] = "a block the test refuses";
static int test_arm_block(SnxNativeArm* c, const char* name, const unsigned char* bytes, size_t count, uint32_t pc,
                          size_t* consumed, SnxNativeArmNext next, void* user) {
    return pc != g_nx_module_native_arm.refuse &&
           snx_native_arm_block(c, name, bytes, count, pc, consumed, next, user);
}
static const char* test_why(const SnxNativeArm* c) {
    return g_nx_module_native_arm.refuse ? refused : snx_native_arm_why(c);
}
static int test_arm_available(void) { return !g_nx_module_native_arm.no_native && snx_native_arm_available(); }
#define snx_native_arm_block     test_arm_block
#define snx_native_arm_why       test_why
#define snx_native_arm_available test_arm_available
#include "nx/loader/module_arm.c"
#undef snx_native_arm_block
#undef snx_native_arm_why
#undef snx_native_arm_available

int snx_test_arm_native(const char* folder);

#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                                \
            printf(__VA_ARGS__);                                                                                       \
            printf("\n");                                                                                              \
            ++g_nx_module_native_arm.failures;                                                                       \
        }                                                                                                              \
    } while (0)

static void sink(const char* line) {
    size_t n = strlen(g_nx_module_native_arm.said);
    snprintf(g_nx_module_native_arm.said + n, sizeof g_nx_module_native_arm.said - n, "%s\n", line);
}

/* the program's module as output: 0, or the builder's failure, said */
static int build(const char* output) {
    unsigned char* text = g_nx_module_native_arm.memory + TEXT_OFF;
    SnxModuleImage image = {0};
    SnxProgram loaded = {0};
    SnxCodegenOptions options = {0};
    SnxModuleBuild job = {0};
    for (unsigned i = 0; i < BLOCKS; ++i) {
        snx_st_le32(text + 8 * i, 0xE2800001u);     /* add r0, r0, #1 */
        snx_st_le32(text + 8 * i + 4, 0xE12FFF1Eu); /* bx lr */
        g_nx_module_native_arm.hints[i] = START + 8 * i;
    }
    snx_st_le16(text + 8 * BLOCKS, 0x3001u);     /* adds r0, #1 */
    snx_st_le16(text + 8 * BLOCKS + 2, 0x4770u); /* bx lr */
    g_nx_module_native_arm.hints[BLOCKS] = (START + 8 * BLOCKS) | 1;
    image.name = "test";
    image.base = BASE;
    image.size = sizeof g_nx_module_native_arm.memory;
    image.image = g_nx_module_native_arm.memory;
    image.image_size = sizeof g_nx_module_native_arm.memory;
    image.text_off = TEXT_OFF;
    image.text_size = 0x1000;
    loaded.modules = &image;
    loaded.module_count = 1;
    loaded.npdm.title_id = 0x0100000000000000ull;
    loaded.npdm.stack = 0x100000;
    strcpy(loaded.npdm.name, "test");
    options.title = "test";
    options.abi = SNX_ABI;
    options.quiet = 1;
    options.chunk_instrs = 1;
    options.hints = g_nx_module_native_arm.hints;
    options.hint_count = BLOCKS + 1;
    job.output = output;
    job.opt = '2';
    job.jobs = 1;
    job.quiet = 1;
    g_nx_module_native_arm.said[0] = 0;
    snx_error_sink(sink);
    return snx_build_module_arm(&loaded, &options, &job);
}

/* the successor the first block of a pair jumps to: the second block's key, and no more */
static size_t pair_next(void* user, uint32_t key, size_t units, size_t count, uint32_t keys[2]) {
    (void)user, (void)units, (void)count;
    if (key != START) return 0;
    keys[0] = START + 8;
    return 1;
}

/* the ELF64 symbol named name in object, its binding and visibility as st_info >> 4 and st_other & 3. 1 when the object
   defines it, 0 otherwise (an object that is no ELF64 is that too) */
static int elf_defines(const unsigned char* o, size_t size, const char* name, unsigned* bind, unsigned* vis) {
    if (size < 0x40 || memcmp(o, "\177ELF", 4) || o[4] != 2 || o[5] != 1) return 0;
    uint64_t shoff = snx_ld_le64(o + 0x28);
    size_t shentsize = snx_ld_le16(o + 0x3a), shnum = snx_ld_le16(o + 0x3c);
    if (shentsize < 0x40 || shoff > size || shnum > (size - shoff) / shentsize) return 0;
    for (size_t s = 0; s < shnum; ++s) {
        const unsigned char* sh = o + shoff + s * shentsize;
        if (snx_ld_le32(sh + 4) != 2) continue; /* SHT_SYMTAB */
        uint64_t sym = snx_ld_le64(sh + 0x18), syms = snx_ld_le64(sh + 0x20);
        uint32_t link = snx_ld_le32(sh + 0x28);
        if (link >= shnum) return 0;
        const unsigned char* strsh = o + shoff + link * shentsize;
        uint64_t str = snx_ld_le64(strsh + 0x18), strs = snx_ld_le64(strsh + 0x20);
        if (sym > size || syms > size - sym || str > size || strs > size - str) return 0;
        for (uint64_t k = 0; k + 24 <= syms; k += 24) {
            const unsigned char* e = o + sym + k;
            uint32_t at = snx_ld_le32(e);
            if (at >= strs || snx_ld_le16(e + 6) == 0) continue; /* undefined */
            if (strncmp((const char*)o + str + at, name, strs - at)) continue;
            *bind = e[4] >> 4, *vis = e[5] & 3;
            return 1;
        }
    }
    return 0;
}

/* two blocks in two back ends, the first's end a direct branch to the second: each object defines its block's entry
   past the checks (XA_), GLOBAL and HIDDEN so the other object's branch can link to it, and the objects link. The first
   object alone does not link: its branch needs the second's entry */
static void pair_links(void) {
    /* B START+8 (the offset 0 of a branch to the next word); ADD r0, r0, #1; BX LR */
    static const SnxU32 first[1] = {0xEA000000u}, second[2] = {0xE2800001u, 0xE12FFF1Eu};
    unsigned char *code = NULL, *object[2] = {NULL, NULL};
    size_t size[2] = {0, 0}, consumed = 0, blocks = 0;
    char error[256], entry[2][24], exported[24];
    const char* exports[1] = {exported};
    SnxLinkInput inputs[2];
    SnxLinkOutput linked = {0, 0};
    SnxNativeArm* c[2];
    int ok = 1;
    snprintf(entry[0], sizeof entry[0], "XA_%08x", (unsigned)START);
    snprintf(entry[1], sizeof entry[1], "XA_%08x", (unsigned)(START + 8));
    snprintf(exported, sizeof exported, "%s", entry[1]);
    for (int i = 0; i < 2; ++i) c[i] = snx_native_arm_new();
    code = (unsigned char*)malloc(8);
    CHECK(c[0] && c[1] && code, "two native AArch32 compilers and their code");
    if (!c[0] || !c[1] || !code) goto done;
    /* the first block, its successor the second block's key */
    snx_st_le32(code, first[0]);
    ok = snx_native_arm_block(c[0], NULL, code, 1, START, &consumed, pair_next, NULL);
    CHECK(ok && consumed == 1, "the first block made by its back end, one word: %s", snx_native_arm_why(c[0]));
    ok = snx_native_arm_object(c[0], &object[0], &size[0], &blocks);
    CHECK(!ok, "the first back end's object");
    /* the second block, in the other back end, with no successor */
    snx_st_le32(code, second[0]), snx_st_le32(code + 4, second[1]);
    ok = snx_native_arm_block(c[1], NULL, code, 2, START + 8, &consumed, pair_next, NULL);
    CHECK(ok && consumed == 2, "the second block made by its back end, two words: %s", snx_native_arm_why(c[1]));
    ok = snx_native_arm_object(c[1], &object[1], &size[1], &blocks);
    CHECK(!ok, "the second back end's object");
    if (!object[0] || !object[1]) goto done;
    /* each object defines its entry, global and hidden. Only the hosts whose back end writes ELF say it this way: a
       COFF object has no hidden visibility to read, and its link below is what catches a local entry there */
    for (int i = 0; i < 2; ++i) {
        unsigned bind = 0, vis = 0;
        if (memcmp(object[i], "\177ELF", 4)) continue;
        CHECK(elf_defines(object[i], size[i], entry[i], &bind, &vis), "object %d defines %s", i, entry[i]);
        CHECK(bind == 1 && vis == 2, "object %d: %s is GLOBAL (bind %u) and HIDDEN (visibility %u)", i, entry[i], bind,
              vis);
    }
    inputs[0] = (SnxLinkInput){object[0], size[0], "first"};
    inputs[1] = (SnxLinkInput){object[1], size[1], "second"};
    /* the first object alone leaves its branch with no target */
    CHECK(snx_link(inputs, 1, NULL, 0, "pair-alone" SUFFIX, &linked, error, sizeof error),
          "the first object alone does not link");
    CHECK(strstr(error, entry[1]), "the first object alone names the entry it needs: %s", error);
    free(linked.data), linked.data = NULL;
    /* both link, and the module exports the second block's entry */
    CHECK(!snx_link(inputs, 2, exports, 1, "pair" SUFFIX, &linked, error, sizeof error) && linked.size > 0,
          "the two objects link into a module: %s", error);
done:
    for (int i = 0; i < 2; ++i) {
        if (c[i]) snx_native_arm_free(c[i]);
        free(object[i]);
    }
    free(code);
    free(linked.data);
}

int snx_test_arm_native(const char* folder) {
    char *module = snx_path_join(folder, "a32" SUFFIX), *output = snx_path_join(folder, "a32-left" SUFFIX);
    char wanted[512];
    if (!snx_native_arm_available()) {
        printf("no native back end for AArch32 blocks on this host: no module of them\n");
        return 0;
    }
    /* every block the native back end's */
    CHECK(!build(module) && snx_is_file(module) && !g_nx_module_native_arm.said[0],
          "the module of the native back end's blocks: %s", g_nx_module_native_arm.said);
    /* one it leaves: the second A32 block */
    g_nx_module_native_arm.refuse = START + 8;
    int rc = build(output);
    g_nx_module_native_arm.refuse = 0;
    snprintf(wanted, sizeof wanted, "AArch32: the %s back end made no ARM block at 0x%08x: %s\n", snx_native_name(),
             START + 8, refused);
    CHECK(rc && !strcmp(g_nx_module_native_arm.said, wanted) && !snx_is_file(output),
          "a block the native back end leaves refuses the module, naming it: %s", g_nx_module_native_arm.said);
    /* a host with no native back end for AArch32 */
    g_nx_module_native_arm.no_native = 1;
    free(output);
    output = snx_path_join(folder, "a32-alone" SUFFIX);
    rc = build(output);
    g_nx_module_native_arm.no_native = 0;
    snprintf(wanted, sizeof wanted, "this host's native back end (%s) makes no AArch32 blocks\n", snx_native_name());
    CHECK(rc && !strcmp(g_nx_module_native_arm.said, wanted) && !snx_is_file(output),
          "a host with no native back end for AArch32: %s", g_nx_module_native_arm.said);
    free(output);
    /* a unit's block branches into another unit's: each entry is global, so the two units link */
    pair_links();
    free(module);
    return g_nx_module_native_arm.failures;
}
