/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The ELF relocations the AOT linker (link_elf.c) and the JIT loader (code_loader.c) share (elf_object.c), checked on
   any host: every AArch64 relocation type and veneer against encodings worked out by hand from the Arm ARM, PowerPC64's
   instruction fields and veneer from the ELF V2 ABI, then objects carrying the native back ends' relocations
   (native_objects.c): AArch64's linked into a module and loaded into a code arena whose code is only read, never run
   (calls out of reach must land on stubs that reach their targets, in a load larger than B's reach on the veneers
   after each object's code, GOT slots and the objects' own slots must hold their symbols' addresses, and an arena sized
   by snx_code_need must hold what it counted), x86-64's counted, and each RISC machine's of this host's byte order
   linked into a module whose relocations land on their symbols, run where the host is MIPS64 or s390x. */
#include "common/utilities/common.h"
#include "common/utilities/endian.h"
#include "common/cpu/recompiler/object/elf_object.h"
#include "common/cpu/recompiler/loader/code_loader_int.h" /* the regions' use, against snx_code_need's */
#include "common/cpu/recompiler/mach/native.h"
#include "native_objects.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__mips64) || defined(__s390x__) || defined(__x86_64__) || defined(__aarch64__)
#include <dlfcn.h>
#include <unistd.h>
#endif
#ifndef __APPLE__
#include <sys/resource.h> /* the process's peak (far_module) */
#endif

static int failures;

static uint32_t get32(const unsigned char* p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t get64(const unsigned char* p) { return get32(p) | (uint64_t)get32(p + 4) << 32; }

static void check(int ok, const char* what) {
    if (!ok) {
        printf("FAIL: %s\n", what);
        ++failures;
    }
}

/* the instruction insn relocated: whether snx_elf_relocate gave rc and left want */
static void a64(const char* what, uint32_t insn, unsigned type, uint64_t S, int64_t A, uint64_t P, uint64_t slot,
                int rc, uint32_t want) {
    unsigned char p[4];
    int got;
    snx_link_put32(p, insn);
    got = snx_elf_relocate(EM_AARCH64, p, sizeof(p), type, S, A, P, 0, slot);
    if (got != rc || get32(p) != want) {
        printf("FAIL: %s: rc %d (want %d), %08x (want %08x)\n", what, got, rc, (unsigned)get32(p), (unsigned)want);
        ++failures;
    }
}

static void data_relocations(void) {
    unsigned char p[8];
    memset(p, 0xAA, sizeof(p));
    check(!snx_elf_relocate(EM_AARCH64, p, 8, SNX_A64_ABS64, 0x1122334455667788ull, 8, 0, 0, 0) &&
              get64(p) == 0x1122334455667790ull,
          "ABS64");
    check(!snx_elf_relocate(EM_AARCH64, p, 8, SNX_A64_PREL64, 0x20000, 0, 0x10000, 0, 0) && get64(p) == 0x10000,
          "PREL64");
    check(!snx_elf_relocate(EM_AARCH64, p, 8, SNX_A64_PREL64, 0x10000, -8, 0x20000, 0, 0) &&
              get64(p) == (uint64_t)-0x10008,
          "PREL64 backwards");
    memset(p, 0xAA, sizeof(p));
    check(!snx_elf_relocate(EM_AARCH64, p, 4, SNX_A64_PREL32, 0x10000, 0, 0x20000, 0, 0) && get32(p) == 0xFFFF0000u &&
              p[4] == 0xAA,
          "PREL32 backwards, 4 bytes");
    check(snx_elf_relocate(EM_AARCH64, p, 4, SNX_A64_PREL32, 0x80000000ull + 0x1000, 0, 0x1000, 0, 0) == SNX_LINK_RANGE,
          "PREL32 beyond 2 GiB");
    check(snx_elf_relocate(EM_AARCH64, p, 7, SNX_A64_ABS64, 0, 0, 0, 0, 0) == SNX_LINK_OUTSIDE, "ABS64 in 7 bytes");
    check(snx_elf_relocate(EM_AARCH64, p, 3, SNX_A64_CALL26, 0, 0, 0, 0, 0) == SNX_LINK_OUTSIDE, "CALL26 in 3 bytes");
    check(!snx_elf_relocate(EM_AARCH64, p, 0, SNX_A64_NONE, 0, 0, 0, 0, 0), "NONE in no room");
    /* the machine decides what a number means: 1 is R_X86_64_64 but an ILP32 relocation of AArch64's */
    check(snx_elf_relocate(EM_AARCH64, p, 8, 1, 0, 0, 0, 0, 0) == SNX_LINK_UNSUPPORTED, "AArch64 type 1");
    check(snx_elf_relocate(EM_X86_64, p, 8, SNX_A64_ABS64, 0, 0, 0, 0, 0) == SNX_LINK_UNSUPPORTED, "x86-64 type 257");
    /* x86-64's, as before */
    check(!snx_elf_relocate(EM_X86_64, p, 4, R_X86_64_PC32, 0x2000, -4, 0x1000, 0, 0) && get32(p) == 0xFFC,
          "x86-64 PC32");
    check(!snx_elf_relocate(EM_X86_64, p, 4, R_X86_64_REX_GOTPCRELX, 0, -4, 0x1000, 0, 0x3000) && get32(p) == 0x1FFC,
          "x86-64 REX_GOTPCRELX");
    check(snx_elf_relocate(EM_X86_64, p, 4, R_X86_64_PLT32, 0x100001000ull, -4, 0x1000, 0, 0) == SNX_LINK_RANGE,
          "x86-64 PLT32 beyond 2 GiB");
    check(snx_elf_relocate(EM_X86_64, p, 4, R_X86_64_GOTPC64, 0, 0, 0, 0, 0) == SNX_LINK_OUTSIDE,
          "x86-64 GOTPC64 in 4 bytes");
}

static void instruction_relocations(void) {
    const uint64_t P = 0x400123 & ~(uint64_t)3;
    /* ADR x0: immlo at 29, immhi at 5; 0x12345 is immlo 1, immhi 0x48D1 */
    a64("ADR", 0x10000000u, SNX_A64_ADR_PREL_LO21, P + 0x12345, 0, P, 0, 0, 0x30091A20u);
    a64("ADR backwards", 0x10000000u, SNX_A64_ADR_PREL_LO21, P, -4, P, 0, 0, 0x10FFFFE0u);
    a64("ADR beyond 1 MiB", 0x10000000u, SNX_A64_ADR_PREL_LO21, P + 0x100000, 0, P, 0, SNX_LINK_RANGE, 0x10000000u);
    /* ADRP x1: 0x12345000 - 0x400000 is 0x11F45 pages, immlo 1, immhi 0x47D1 */
    a64("ADRP", 0x90000001u, SNX_A64_ADR_PREL_PG_HI21, 0x12345678, 0, P, 0, 0, 0xB008FA21u);
    a64("ADRP addend", 0x90000001u, SNX_A64_ADR_PREL_PG_HI21, 0x12345000, 0x678, P, 0, 0, 0xB008FA21u);
    a64("ADRP NC", 0x90000001u, SNX_A64_ADR_PREL_PG_HI21_NC, 0x12345678, 0, P, 0, 0, 0xB008FA21u);
    /* one page back: -1 pages, all 21 bits set */
    a64("ADRP backwards", 0x90000001u, SNX_A64_ADR_PREL_PG_HI21, P - 0x1000, 0, P, 0, 0, 0xF0FFFFE1u);
    a64("ADRP beyond 4 GiB", 0x90000001u, SNX_A64_ADR_PREL_PG_HI21, P + ((uint64_t)4 << 30), 0, P, 0, SNX_LINK_RANGE,
        0x90000001u);
    /* NC keeps the low 21 bits of the page count: 8 GiB and a page is 0x200001 pages, written as 1 */
    a64("ADRP NC beyond 4 GiB wraps", 0x90000001u, SNX_A64_ADR_PREL_PG_HI21_NC, P + ((uint64_t)8 << 30) + 0x1000, 0,
        P & ~(uint64_t)0xFFF, 0, 0, 0xB0000001u);
    /* ADD x1, x1, #imm12 at 10 */
    a64("ADD lo12", 0x91000021u, SNX_A64_ADD_ABS_LO12_NC, 0x12345678, 0, P, 0, 0, 0x9119E021u);
    /* loads: the low 12 bits scaled by the access size */
    a64("LDRB lo12", 0x39400022u, SNX_A64_LDST8_ABS_LO12_NC, 0x12345679, 0, P, 0, 0, 0x3959E422u);
    a64("LDRH lo12", 0x79400022u, SNX_A64_LDST16_ABS_LO12_NC, 0x1234567A, 0, P, 0, 0, 0x794CF422u);
    a64("LDRH misaligned", 0x79400022u, SNX_A64_LDST16_ABS_LO12_NC, 0x12345679, 0, P, 0, SNX_LINK_MISALIGNED,
        0x79400022u);
    a64("LDR w lo12", 0xB9400022u, SNX_A64_LDST32_ABS_LO12_NC, 0x12345678, 0, P, 0, 0, 0xB9467822u);
    a64("LDR x lo12", 0xF9400022u, SNX_A64_LDST64_ABS_LO12_NC, 0x12345678, 0, P, 0, 0, 0xF9433C22u);
    a64("LDR q lo12", 0x3DC00022u, SNX_A64_LDST128_ABS_LO12_NC, 0x12345670, 0, P, 0, 0, 0x3DC19C22u);
    a64("LDR q misaligned", 0x3DC00022u, SNX_A64_LDST128_ABS_LO12_NC, 0x12345678, 0, P, 0, SNX_LINK_MISALIGNED,
        0x3DC00022u);
    /* GOT: the slot's page (0x7000 - 0x1000: 6 pages, immlo 2, immhi 1) and its offset in 8-byte units */
    a64("ADRP got", 0x90000003u, SNX_A64_ADR_GOT_PAGE, 0, 0, 0x1000, 0x7008, 0, 0xD0000023u);
    a64("LDR got", 0xF9400063u, SNX_A64_LD64_GOT_LO12_NC, 0, 0, 0x1000, 0x7008, 0, 0xF9400463u);
    a64("LDR got misaligned", 0xF9400063u, SNX_A64_LD64_GOT_LO12_NC, 0, 0, 0x1000, 0x7004, SNX_LINK_MISALIGNED,
        0xF9400063u);
    /* branches: imm26 at 0, imm19 and imm14 at 5, in instructions */
    a64("BL", 0x94000000u, SNX_A64_CALL26, P + 0x1000, 0, P, 0, 0, 0x94000400u);
    a64("BL backwards", 0x94000000u, SNX_A64_CALL26, P - 8, 0, P, 0, 0, 0x97FFFFFEu);
    a64("BL at -128 MiB", 0x94000000u, SNX_A64_CALL26, P - ((uint64_t)128 << 20), 0, P, 0, 0, 0x96000000u);
    a64("BL at +128 MiB", 0x94000000u, SNX_A64_CALL26, P + ((uint64_t)128 << 20), 0, P, 0, SNX_LINK_RANGE, 0x94000000u);
    a64("BL misaligned", 0x94000000u, SNX_A64_CALL26, P + 2, 0, P, 0, SNX_LINK_MISALIGNED, 0x94000000u);
    a64("B", 0x14000000u, SNX_A64_JUMP26, P + 4, 0, P, 0, 0, 0x14000001u);
    a64("B.EQ", 0x54000000u, SNX_A64_CONDBR19, P + 0x40, 0, P, 0, 0, 0x54000200u);
    a64("B.EQ backwards", 0x54000000u, SNX_A64_CONDBR19, P - 4, 0, P, 0, 0, 0x54FFFFE0u);
    a64("B.EQ beyond 1 MiB", 0x54000000u, SNX_A64_CONDBR19, P + 0x100000, 0, P, 0, SNX_LINK_RANGE, 0x54000000u);
    a64("CBZ", 0xB4000000u, SNX_A64_CONDBR19, P + 8, 0, P, 0, 0, 0xB4000040u);
    a64("TBZ", 0x36180000u, SNX_A64_TSTBR14, P + 0x20, 0, P, 0, 0, 0x36180100u);
    a64("TBZ at -32 KiB", 0x36180000u, SNX_A64_TSTBR14, P - 0x8000, 0, P, 0, 0, 0x361C0000u);
    a64("TBZ at +32 KiB", 0x36180000u, SNX_A64_TSTBR14, P + 0x8000, 0, P, 0, SNX_LINK_RANGE, 0x36180000u);
}

static void veneers(void) {
    unsigned char v[SNX_ELF_VENEER_SIZE], p[4];
    /* ADRP x16 (0x2345 pages: immlo 1, immhi 0x8D1), ADD x16, x16, #0x678, BR x16 */
    check(!snx_elf_veneer(v, 0x10000000, 0x12345678, 0) && get32(v) == 0xB0011A30u && get32(v + 4) == 0x9119E210u &&
              get32(v + 8) == 0xD61F0200u,
          "direct veneer");
    /* ADRP x16 (3 pages: immlo 3), LDR x16, [x16, #8], BR x16 */
    check(!snx_elf_veneer(v, 0x10000000, 0x10003008, 1) && get32(v) == 0xF0000010u && get32(v + 4) == 0xF9400610u &&
              get32(v + 8) == 0xD61F0200u,
          "indirect veneer");
    check(snx_elf_veneer(v, 0x10000000, 0x10003004, 1) == SNX_LINK_MISALIGNED, "indirect veneer, misaligned slot");
    check(snx_elf_veneer(v, 0x10000000, 0x10000000 + ((uint64_t)5 << 30), 0) == SNX_LINK_RANGE, "veneer beyond 4 GiB");
    snx_link_put32(p, 0x94000000u);
    check(!snx_elf_branch_veneer(p, 0x1000, v, 0x2000, 0x40001234, 0) && get32(p) == 0x94000400u &&
              get32(v + 4) == 0x9108D210u,
          "branch through a veneer");
    snx_link_put32(p, 0x94000000u);
    check(snx_elf_branch_veneer(p, 0x1000, v, 0x1000 + ((uint64_t)200 << 20), 0x40001234, 0) == SNX_LINK_RANGE &&
              get32(p) == 0x94000000u,
          "branch to a veneer out of reach");
}

/* PowerPC64's fields are in the host's byte order, as its objects are */
static uint32_t host32(const unsigned char* p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static uint16_t host16(const unsigned char* p) {
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
}
static void set32(unsigned char* p, uint32_t v) { memcpy(p, &v, 4); }
static void set16(unsigned char* p, uint16_t v) { memcpy(p, &v, 2); }

static void ppc_relocations(void) {
    unsigned char p[8], v[SNX_ELF_PPC_VENEER_SIZE];
    const uint64_t toc = 0x18000;
    set32(p, 0x48000001u); /* bl */
    check(!snx_elf_relocate(EM_PPC64, p, 4, SNX_PPC_REL24, 0x2000, 0, 0x1000, toc, 0) && host32(p) == 0x48001001u,
          "PowerPC64 REL24");
    set32(p, 0x48000001u);
    check(snx_elf_relocate(EM_PPC64, p, 4, SNX_PPC_REL24, 0x1000 + ((uint64_t)32 << 20), 0, 0x1000, toc, 0) ==
                  SNX_LINK_RANGE &&
              host32(p) == 0x48000001u,
          "PowerPC64 REL24 at +32 MiB");
    /* 0x38010 is 0x20010 past the TOC: @ha 2, @l 0x0010; a DS field keeps the instruction's two low bits */
    set16(p, 0);
    check(!snx_elf_relocate(EM_PPC64, p, 2, SNX_PPC_TOC16_HA, 0x38000, 0x10, 0, toc, 0) && host16(p) == 2,
          "PowerPC64 TOC16_HA");
    set16(p, 0x0001);
    check(!snx_elf_relocate(EM_PPC64, p, 2, SNX_PPC_TOC16_LO_DS, 0x38010, 0, 0, toc, 0) && host16(p) == 0x0011,
          "PowerPC64 TOC16_LO_DS");
    check(snx_elf_relocate(EM_PPC64, p, 2, SNX_PPC_TOC16_LO_DS, 0x38012, 0, 0, toc, 0) == SNX_LINK_MISALIGNED,
          "PowerPC64 TOC16_LO_DS, misaligned");
    /* @ha rounds: 0x28000 past the TOC + 0x8000 is 0x30000 */
    check(!snx_elf_relocate(EM_PPC64, p, 2, SNX_PPC_TOC16_HA, 0x40000, 0, 0, toc, 0) && host16(p) == 3,
          "PowerPC64 TOC16_HA rounding");
    /* backwards, -0x1F000: @ha 0xFFFE, @l 0x1000 */
    check(!snx_elf_relocate(EM_PPC64, p, 2, SNX_PPC_REL16_HA, 0x1000, 0, 0x20000, toc, 0) && host16(p) == 0xFFFE,
          "PowerPC64 REL16_HA backwards");
    check(!snx_elf_relocate(EM_PPC64, p, 2, SNX_PPC_REL16_LO, 0x1000, 0, 0x20000, toc, 0) && host16(p) == 0x1000,
          "PowerPC64 REL16_LO backwards");
    check(!snx_elf_relocate(EM_PPC64, p, 8, SNX_PPC_TOC, 0, 0, 0, toc, 0) && !memcmp(p, &toc, 8), "PowerPC64 TOC");
    check(snx_elf_relocate(EM_PPC64, p, 1, SNX_PPC_TOC16_LO, 0, 0, 0, toc, 0) == SNX_LINK_OUTSIDE,
          "PowerPC64 TOC16_LO in 1 byte");
    check(snx_elf_relocate(EM_PPC64, p, 8, SNX_PPC_ADDR32, 0, 0, 0, toc, 0) == SNX_LINK_UNSUPPORTED,
          "PowerPC64 ADDR32");
    check(!snx_elf_got_relocation(EM_PPC64, R_X86_64_GOTPCREL) && snx_elf_call_relocation(EM_PPC64, SNX_PPC_REL24) &&
              snx_elf_absolute_relocation(EM_PPC64, SNX_PPC_TOC) && !snx_elf_absolute_relocation(EM_PPC64, R_X86_64_64),
          "PowerPC64 relocation classes");
    /* 0x123456 is 0x10B456 past the TOC: addis r12, r2, 0x11; addi r12, r12, -0x4BAA; mtctr r12; bctr; and the bl to
       the veneer at +0x2000 */
    set32(p, 0x48000001u);
    check(!snx_elf_ppc_branch_veneer(p, 0x1000, v, 0x3000, 0x123456, toc) && host32(v) == 0x3D820011u &&
              host32(v + 4) == 0x398CB456u && host32(v + 8) == 0x7D8903A6u && host32(v + 12) == 0x4E800420u &&
              host32(p) == 0x48002001u,
          "PowerPC64 branch through a veneer");
    check(snx_elf_ppc_branch_veneer(p, 0x1000, v, 0x3000, toc + ((uint64_t)3 << 30), toc) == SNX_LINK_RANGE,
          "PowerPC64 veneer beyond the TOC's 2 GiB");
}

/* RISC-V's and LoongArch's instruction relocated: whether snx_elf_relocate gave rc and left want */
static void rv_la(unsigned machine, const char* what, uint32_t insn, unsigned type, uint64_t S, int64_t A, uint64_t P,
                  uint64_t slot, int rc, uint32_t want) {
    unsigned char p[4];
    int got;
    snx_link_put32(p, insn);
    got = snx_elf_relocate(machine, p, sizeof(p), type, S, A, P, 0, slot);
    if (got != rc || get32(p) != want) {
        printf("FAIL: %s %s: rc %d (want %d), %08x (want %08x)\n", machine == EM_RISCV ? "RISC-V" : "LoongArch", what,
               got, rc, (unsigned)get32(p), (unsigned)want);
        ++failures;
    }
}
static uint16_t get16(const unsigned char* p) { return (uint16_t)(p[0] | p[1] << 8); }
static void put16(unsigned char* p, uint16_t v) {
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
}

/* RISC-V's fields, worked out from the ISA manual's U, I, S, B, J, CB and CJ formats */
static void riscv_relocations(void) {
    const uint64_t P = 0x1000;
    unsigned char p[8];
    Elf64_Rela rela[3];
    /* AUIPC ra, JALR ra: 0x12344678 away is 0x12344 pages and 0x678 */
    snx_link_put32(p, 0x00000097u);
    snx_link_put32(p + 4, 0x000080E7u);
    check(!snx_elf_relocate(EM_RISCV, p, 8, SNX_RV_CALL_PLT, 0x12345678, 0, P, 0, 0) && get32(p) == 0x12344097u &&
              get32(p + 4) == 0x678080E7u,
          "RISC-V CALL_PLT");
    /* 0x1800 away: the low half 0x800 is -0x800 sign-extended, so the high half rounds up to 2 */
    snx_link_put32(p, 0x00000097u);
    snx_link_put32(p + 4, 0x000080E7u);
    check(!snx_elf_relocate(EM_RISCV, p, 8, SNX_RV_CALL_PLT, P + 0x1800, 0, P, 0, 0) && get32(p) == 0x00002097u &&
              get32(p + 4) == 0x800080E7u,
          "RISC-V CALL_PLT, its low half negative");
    check(snx_elf_relocate(EM_RISCV, p, 8, SNX_RV_CALL_PLT, P + 0x80000000ull, 0, P, 0, 0) == SNX_LINK_RANGE,
          "RISC-V CALL_PLT beyond 2 GiB");
    check(snx_elf_relocate(EM_RISCV, p, 7, SNX_RV_CALL_PLT, P, 0, P, 0, 0) == SNX_LINK_OUTSIDE,
          "RISC-V CALL_PLT in 7 bytes");
    /* AUIPC a0: a GOT slot 0x6008 away, a symbol 0x12344678 away; the ADDI and SD halves take that displacement as S */
    rv_la(EM_RISCV, "GOT_HI20", 0x00000517u, SNX_RV_GOT_HI20, 0, 0, P, P + 0x6008, 0, 0x00006517u);
    rv_la(EM_RISCV, "PCREL_HI20", 0x00000517u, SNX_RV_PCREL_HI20, 0x12345678, 0, P, 0, 0, 0x12344517u);
    rv_la(EM_RISCV, "PCREL_LO12_I", 0x00050513u, SNX_RV_PCREL_LO12_I, 0x12344678, 0, P + 4, 0, 0, 0x67850513u);
    rv_la(EM_RISCV, "PCREL_LO12_I with an addend", 0x00050513u, SNX_RV_PCREL_LO12_I, 0x12344678, 4, P + 4, 0,
          SNX_LINK_UNSUPPORTED, 0x00050513u);
    rv_la(EM_RISCV, "PCREL_LO12_S", 0x00B53023u, SNX_RV_PCREL_LO12_S, 0x12344678, 0, P + 4, 0, 0, 0x66B53C23u);
    /* BEQ a0, a1 (4 KiB either way) and JAL ra (1 MiB) */
    rv_la(EM_RISCV, "BRANCH", 0x00B50063u, SNX_RV_BRANCH, P + 16, 0, P, 0, 0, 0x00B50863u);
    rv_la(EM_RISCV, "BRANCH at -4 KiB", 0x00B50063u, SNX_RV_BRANCH, P - 0x1000, 0, P, 0, 0, 0x80B50063u);
    rv_la(EM_RISCV, "BRANCH at +4 KiB", 0x00B50063u, SNX_RV_BRANCH, P + 0x1000, 0, P, 0, SNX_LINK_RANGE, 0x00B50063u);
    rv_la(EM_RISCV, "JAL", 0x000000EFu, SNX_RV_JAL, P + 8, 0, P, 0, 0, 0x008000EFu);
    rv_la(EM_RISCV, "JAL 2 KiB on", 0x000000EFu, SNX_RV_JAL, P + 0x800, 0, P, 0, 0, 0x001000EFu);
    rv_la(EM_RISCV, "JAL misaligned", 0x000000EFu, SNX_RV_JAL, P + 1, 0, P, 0, SNX_LINK_MISALIGNED, 0x000000EFu);
    /* C.J and C.BEQZ a0, two bytes each */
    put16(p, 0xA001u);
    check(!snx_elf_relocate(EM_RISCV, p, 2, SNX_RV_RVC_JUMP, P + 4, 0, P, 0, 0) && get16(p) == 0xA011u,
          "RISC-V RVC_JUMP");
    put16(p, 0xC101u);
    check(!snx_elf_relocate(EM_RISCV, p, 2, SNX_RV_RVC_BRANCH, P + 4, 0, P, 0, 0) && get16(p) == 0xC111u,
          "RISC-V RVC_BRANCH");
    /* label differences, and DWARF's 6-bit advance fields */
    snx_link_put32(p, 0x100);
    check(!snx_elf_relocate(EM_RISCV, p, 4, SNX_RV_ADD32, 0x50, 0, 0, 0, 0) && get32(p) == 0x150 &&
              !snx_elf_relocate(EM_RISCV, p, 4, SNX_RV_SUB32, 0x20, 0, 0, 0, 0) && get32(p) == 0x130,
          "RISC-V ADD32 and SUB32");
    p[0] = 0xC5;
    check(!snx_elf_relocate(EM_RISCV, p, 1, SNX_RV_SUB6, 2, 0, 0, 0, 0) && p[0] == 0xC3 &&
              !snx_elf_relocate(EM_RISCV, p, 1, SNX_RV_SET6, 0x3F, 0, 0, 0, 0) && p[0] == 0xFF,
          "RISC-V SUB6 and SET6 keep the byte's top two bits");
    check(!snx_elf_relocate(EM_RISCV, p, 4, SNX_RV_32_PCREL, P - 0x10, 0, P, 0, 0) && get32(p) == 0xFFFFFFF0u,
          "RISC-V 32_PCREL backwards");
    check(!snx_elf_relocate(EM_RISCV, p, 0, SNX_RV_RELAX, 0, 0, 0, 0, 0) &&
              snx_elf_relocate(EM_RISCV, p, 4, SNX_RV_ALIGN, 0, 0, 0, 0, 0) == SNX_LINK_UNSUPPORTED,
          "RISC-V RELAX left alone, ALIGN refused");
    check(snx_elf_got_relocation(EM_RISCV, SNX_RV_GOT_HI20) && !snx_elf_got_relocation(EM_RISCV, SNX_RV_PCREL_LO12_I) &&
              snx_elf_absolute_relocation(EM_RISCV, SNX_RV_64) && !snx_elf_call_relocation(EM_RISCV, SNX_RV_CALL_PLT) &&
              snx_elf_relative_type(EM_RISCV) == SNX_RV_RELATIVE && snx_elf_riscv_lo12(EM_RISCV, SNX_RV_PCREL_LO12_S) &&
              !snx_elf_riscv_lo12(EM_X86_64, SNX_RV_PCREL_LO12_I),
          "RISC-V relocation classes");
    /* a low half's HI20, found by its label's offset */
    memset(rela, 0, sizeof(rela));
    rela[0].r_offset = 0x10;
    rela[0].r_info = ELF64_R_INFO(1ull, SNX_RV_PCREL_HI20);
    rela[1].r_offset = 0x14;
    rela[1].r_info = ELF64_R_INFO(2ull, SNX_RV_PCREL_LO12_I);
    rela[2].r_offset = 0x20;
    rela[2].r_info = ELF64_R_INFO(1ull, SNX_RV_GOT_HI20);
    check(snx_elf_riscv_hi20(rela, 3, 0x10) == 0 && snx_elf_riscv_hi20(rela, 3, 0x20) == 2 &&
              snx_elf_riscv_hi20(rela, 3, 0x14) == -1,
          "RISC-V HI20 found by its offset");
}

/* LoongArch's fields, from its ISA manual's 1RI20, 2RI12, 2RI16 and branch formats */
static void loongarch_relocations(void) {
    const uint64_t P = 0x1000;
    unsigned char p[8];
    /* PCALAU12I a0 and ADDI.D a0, a0: 0x12345678 is 0x12344 pages past P's and 0x678 */
    rv_la(EM_LOONGARCH, "PCALA_HI20", 0x1A000004u, SNX_LA_PCALA_HI20, 0x12345678, 0, P, 0, 0, 0x1A246884u);
    rv_la(EM_LOONGARCH, "PCALA_LO12", 0x02C00084u, SNX_LA_PCALA_LO12, 0x12345678, 0, P, 0, 0, 0x02D9E084u);
    /* 0xA00 in the page is -0x600 sign-extended: the page rounds up */
    rv_la(EM_LOONGARCH, "PCALA_HI20 rounded", 0x1A000004u, SNX_LA_PCALA_HI20, 0x12345A00, 0, P, 0, 0, 0x1A2468A4u);
    rv_la(EM_LOONGARCH, "PCALA_LO12 rounded", 0x02C00084u, SNX_LA_PCALA_LO12, 0x12345A00, 0, P, 0, 0, 0x02E80084u);
    /* PCALAU12I a0 and LD.D a0, a0 of a GOT slot 0x6008 away */
    rv_la(EM_LOONGARCH, "GOT_PC_HI20", 0x1A000004u, SNX_LA_GOT_PC_HI20, 0, 0, P, 0x7008, 0, 0x1A0000C4u);
    rv_la(EM_LOONGARCH, "GOT_PC_LO12", 0x28C00084u, SNX_LA_GOT_PC_LO12, 0, 0, P, 0x7008, 0, 0x28C02084u);
    /* PCADDU18I ra, JIRL ra, ra: 0x12344678 is 0x48D << 18 and 0x119E instructions */
    snx_link_put32(p, 0x1E000001u);
    snx_link_put32(p + 4, 0x4C000021u);
    check(!snx_elf_relocate(EM_LOONGARCH, p, 8, SNX_LA_CALL36, 0x12345678, 0, P, 0, 0) && get32(p) == 0x1E0091A1u &&
              get32(p + 4) == 0x4C467821u,
          "LoongArch CALL36");
    /* 0x30000 sets bit 17: JIRL's 0xC000 is -0x4000 instructions, so PCADDU18I rounds up to 1 */
    snx_link_put32(p, 0x1E000001u);
    snx_link_put32(p + 4, 0x4C000021u);
    check(!snx_elf_relocate(EM_LOONGARCH, p, 8, SNX_LA_CALL36, P + 0x30000, 0, P, 0, 0) && get32(p) == 0x1E000021u &&
              get32(p + 4) == 0x4F000021u,
          "LoongArch CALL36, JIRL's half negative");
    check(snx_elf_relocate(EM_LOONGARCH, p, 8, SNX_LA_CALL36, P + ((uint64_t)128 << 30), 0, P, 0, 0) == SNX_LINK_RANGE,
          "LoongArch CALL36 beyond 128 GiB");
    /* B (26 bits), BEQZ a0 (21) and BEQ a0, a1 (16), in instructions */
    rv_la(EM_LOONGARCH, "B26", 0x50000000u, SNX_LA_B26, P + 0x100, 0, P, 0, 0, 0x50010000u);
    rv_la(EM_LOONGARCH, "B26 backwards", 0x50000000u, SNX_LA_B26, P - 4, 0, P, 0, 0, 0x53FFFFFFu);
    rv_la(EM_LOONGARCH, "B26 misaligned", 0x50000000u, SNX_LA_B26, P + 2, 0, P, 0, SNX_LINK_MISALIGNED, 0x50000000u);
    rv_la(EM_LOONGARCH, "B21", 0x40000080u, SNX_LA_B21, P + 8, 0, P, 0, 0, 0x40000880u);
    rv_la(EM_LOONGARCH, "B16", 0x58000085u, SNX_LA_B16, P + 8, 0, P, 0, 0, 0x58000885u);
    rv_la(EM_LOONGARCH, "B16 at +128 KiB", 0x58000085u, SNX_LA_B16, P + 0x20000, 0, P, 0, SNX_LINK_RANGE, 0x58000085u);
    /* label differences and data */
    snx_link_put32(p, 0x100);
    check(!snx_elf_relocate(EM_LOONGARCH, p, 4, SNX_LA_ADD32, 0x50, 0, 0, 0, 0) && get32(p) == 0x150 &&
              !snx_elf_relocate(EM_LOONGARCH, p, 4, SNX_LA_SUB32, 0x20, 0, 0, 0, 0) && get32(p) == 0x130,
          "LoongArch ADD32 and SUB32");
    check(!snx_elf_relocate(EM_LOONGARCH, p, 4, SNX_LA_32_PCREL, P - 0x10, 0, P, 0, 0) && get32(p) == 0xFFFFFFF0u,
          "LoongArch 32_PCREL backwards");
    check(!snx_elf_relocate(EM_LOONGARCH, p, 8, SNX_LA_64, 0x1122334455667788ull, 8, 0, 0, 0) &&
              get64(p) == 0x1122334455667790ull,
          "LoongArch 64");
    check(!snx_elf_relocate(EM_LOONGARCH, p, 0, SNX_LA_MARK_LA, 0, 0, 0, 0, 0) &&
              snx_elf_relocate(EM_LOONGARCH, p, 4, SNX_LA_ALIGN, 0, 0, 0, 0, 0) == SNX_LINK_UNSUPPORTED,
          "LoongArch markers left alone, ALIGN refused");
    check(snx_elf_got_relocation(EM_LOONGARCH, SNX_LA_GOT_PC_LO12) &&
              snx_elf_absolute_relocation(EM_LOONGARCH, SNX_LA_64) &&
              !snx_elf_call_relocation(EM_LOONGARCH, SNX_LA_CALL36) &&
              snx_elf_relative_type(EM_LOONGARCH) == SNX_LA_RELATIVE,
          "LoongArch relocation classes");
}

/* MIPS64's instruction relocated, in the host's byte order as its objects are: whether snx_elf_relocate gave rc and
   left want */
static void mips_insn(const char* what, uint32_t insn, unsigned type, uint64_t S, int64_t A, uint64_t gp, uint64_t slot,
                      int rc, uint32_t want) {
    unsigned char p[4];
    int got;
    set32(p, insn);
    got = snx_elf_relocate(EM_MIPS, p, sizeof(p), type, S, A, 0, gp, slot);
    if (got != rc || host32(p) != want) {
        printf("FAIL: MIPS64 %s: rc %d (want %d), %08x (want %08x)\n", what, got, rc, (unsigned)host32(p),
               (unsigned)want);
        ++failures;
    }
}

/* MIPS64's (n64) fields, from the MIPS64 ISA's I-type immediate and the ELF64 ABI's composites, and its r_info, the
   symbol word then a special symbol and three types last to first, in either byte order */
static void mips_relocations(void) {
    const uint64_t gp = 0x20007FF0; /* a GOT at 0x20000000 */
    unsigned char p[8], b[8];
    uint32_t word = 0x01020304;
    Elf64_Xword info;
    /* lui $1, %hi(%neg(%gp_rel(f))) and daddiu $gp, $1, %lo(...): gp - f, rounded for the %lo added sign-extended */
    mips_insn("GPREL HI", 0x3C010000u, SNX_MIPS_GPREL_HI, 0x1000, 0, gp, 0, 0, 0x3C012000u);
    mips_insn("GPREL LO", 0x643C0000u, SNX_MIPS_GPREL_LO, 0x1000, 0, gp, 0, 0, 0x643C6FF0u);
    mips_insn("GPREL HI rounded", 0x3C010000u, SNX_MIPS_GPREL_HI, 0x9000, 0, gp, 0, 0, 0x3C012000u);
    mips_insn("GPREL LO negative", 0x643C0000u, SNX_MIPS_GPREL_LO, 0x9000, 0, gp, 0, 0, 0x643CEFF0u);
    mips_insn("GPREL HI, f above gp", 0x3C010000u, SNX_MIPS_GPREL_HI, 0x30000000, 0, gp, 0, 0, 0x3C01F000u);
    mips_insn("GPREL HI at 2 GiB", 0x3C010000u, SNX_MIPS_GPREL_HI, gp - 0x80000000u, 0, gp, 0, SNX_LINK_RANGE,
              0x3C010000u);
    /* ld $1, %got_page(x)($gp) and daddiu $2, $1, %got_ofst(x): the page's slot from gp, x from its page */
    mips_insn("GOT_PAGE", 0xDF810000u, SNX_MIPS_GOT_PAGE, 0x12345678, 0, gp, 0x20000018, 0, 0xDF818028u);
    mips_insn("GOT_PAGE out of reach", 0xDF810000u, SNX_MIPS_GOT_PAGE, 0, 0, gp, gp + 0x8000, SNX_LINK_RANGE,
              0xDF810000u);
    mips_insn("GOT_OFST", 0x64220000u, SNX_MIPS_GOT_OFST, 0x12345678, 0, gp, 0, 0, 0x64225678u);
    mips_insn("GOT_OFST negative", 0x64220000u, SNX_MIPS_GOT_OFST, 0x1234ABC0, 0xD, gp, 0, 0, 0x6422ABCDu);
    check(snx_elf_mips_page(0x12345678) == 0x12340000 && snx_elf_mips_page(0x1234ABCD) == 0x12350000,
          "MIPS64 GOT_PAGE's page, rounded to the nearest");
    /* lui $1, %call_hi(f); daddu $1, $1, $gp; ld $25, %call_lo(f)($1): the slot from gp in 32 bits */
    mips_insn("CALL_HI16", 0x3C010000u, SNX_MIPS_CALL_HI16, 0, 0, gp, gp + 0x12348, 0, 0x3C010001u);
    mips_insn("CALL_LO16", 0xDC390000u, SNX_MIPS_CALL_LO16, 0, 0, gp, gp + 0x12348, 0, 0xDC392348u);
    mips_insn("GOT_HI16 rounded", 0x3C010000u, SNX_MIPS_GOT_HI16, 0, 0, gp, gp + 0x18000, 0, 0x3C010002u);
    mips_insn("GOT_LO16 negative", 0xDC220000u, SNX_MIPS_GOT_LO16, 0, 0, gp, gp + 0x18000, 0, 0xDC228000u);
    mips_insn("CALL16", 0xDF990000u, SNX_MIPS_CALL16, 0, 0, gp, gp - 0x7FF0, 0, 0xDF998010u);
    mips_insn("GOT_DISP", 0xDF820000u, SNX_MIPS_GOT_DISP, 0, 0, gp, gp + 0x10, 0, 0xDF820010u);
    mips_insn("CALL_HI16 with an addend", 0x3C010000u, SNX_MIPS_CALL_HI16, 0x40, 8, gp, gp + 8, SNX_LINK_UNSUPPORTED,
              0x3C010000u);
    mips_insn("JALR, a hint", 0x0320F809u, SNX_MIPS_JALR, 0x1234, 0, gp, 0, 0, 0x0320F809u);
    mips_insn("HI16, absolute", 0x3C010000u, SNX_MIPS_HI16, 0x12345678, 0, gp, 0, SNX_LINK_UNSUPPORTED, 0x3C010000u);
    memset(p, 0xAA, sizeof(p));
    check(snx_elf_relocate(EM_MIPS, p, 2, SNX_MIPS_GOT_OFST, 0, 0, 0, gp, 0) == SNX_LINK_OUTSIDE && p[0] == 0xAA,
          "MIPS64 instruction past its section");
    /* .dword f and a jump table's .gpdword, 64 bits */
    check(!snx_elf_relocate(EM_MIPS, p, 8, SNX_MIPS_64, 0x1122334455667788ull, 8, 0, gp, 0) &&
              !memcmp(p, &(uint64_t){0x1122334455667790ull}, 8),
          "MIPS64 64");
    check(!snx_elf_relocate(EM_MIPS, p, 8, SNX_MIPS_GPREL32_64, 0x1000, 0x10, 0, gp, 0) &&
              !memcmp(p, &(uint64_t){0x1010 - gp}, 8),
          "MIPS64 GPREL32 with 64, a label below gp");
    check(snx_elf_relocate(EM_MIPS, p, 8, SNX_MIPS_GPREL32_64, gp + 0x80000000u, 0, 0, gp, 0) == SNX_LINK_RANGE,
          "MIPS64 GPREL32 with 64 at 2 GiB");
    /* .eh_frame's pointer to its function, 32 bits from P */
    memset(p, 0xAA, sizeof(p));
    check(!snx_elf_relocate(EM_MIPS, p, 4, SNX_MIPS_PC32, 0x1000, 4, 0x2000, gp, 0) && host32(p) == 0xFFFFF004u &&
              p[4] == 0xAA,
          "MIPS64 PC32 backwards, 4 bytes");
    check(snx_elf_relocate(EM_MIPS, p, 4, SNX_MIPS_PC32, 0x80001000u, 0, 0x1000, gp, 0) == SNX_LINK_RANGE,
          "MIPS64 PC32 at 2 GiB");
    check(snx_elf_got_relocation(EM_MIPS, SNX_MIPS_CALL_HI16) && snx_elf_got_relocation(EM_MIPS, SNX_MIPS_GOT_LO16) &&
              !snx_elf_got_relocation(EM_MIPS, SNX_MIPS_GOT_PAGE) &&
              snx_elf_mips_page_relocation(EM_MIPS, SNX_MIPS_GOT_PAGE) &&
              !snx_elf_mips_page_relocation(EM_RISCV, SNX_MIPS_GOT_PAGE) &&
              snx_elf_absolute_relocation(EM_MIPS, SNX_MIPS_64) && !snx_elf_call_relocation(EM_MIPS, SNX_MIPS_CALL16) &&
              snx_elf_relative_type(EM_MIPS) == (SNX_MIPS_REL32 | SNX_MIPS_64 << 8),
          "MIPS64 relocation classes");
    /* r_info as the ABI lays it out: the symbol word, then ssym, type3, type2, type1 */
    memcpy(b, &word, 4);
    b[4] = 0;
    b[5] = SNX_MIPS_HI16;
    b[6] = SNX_MIPS_SUB;
    b[7] = SNX_MIPS_GPREL16;
    memcpy(&info, b, 8);
    check(snx_elf_type(EM_MIPS, info) == SNX_MIPS_GPREL_HI && snx_elf_symbol(EM_MIPS, info) == 0x01020304 &&
              snx_elf_info(EM_MIPS, 0x01020304, SNX_MIPS_GPREL_HI) == info,
          "MIPS64 r_info: the symbol word, then the types last to first");
    check(snx_elf_type(EM_X86_64, ELF64_R_INFO(7ull, 9u)) == 9 &&
              snx_elf_symbol(EM_X86_64, ELF64_R_INFO(7ull, 9u)) == 7 &&
              snx_elf_info(EM_RISCV, 7, 9) == ELF64_R_INFO(7ull, 9u),
          "r_info of the other machines, ELF64_R_TYPE and ELF64_R_SYM");
}

/* s390x's fields, big-endian on its host as its objects are and in the host's order here: a DBL field counts
   halfwords from P, the field's own place (larl's and brasl's immediate, 2 bytes into the instruction) */
static void s390x_relocations(void) {
    unsigned char p[8];
    uint64_t d;
    memset(p, 0, sizeof(p));
    check(!snx_elf_relocate(EM_S390, p, 4, SNX_390_PC32DBL, 0x2000, 2, 0x1002, 0, 0) && host32(p) == 0x800,
          "s390x PC32DBL");
    check(!snx_elf_relocate(EM_S390, p, 4, SNX_390_PLT32DBL, 0x1000, 2, 0x3002, 0, 0) && host32(p) == 0xFFFFF000u,
          "s390x PLT32DBL backwards");
    check(snx_elf_relocate(EM_S390, p, 4, SNX_390_PC32DBL, 0x2001, 2, 0x1002, 0, 0) == SNX_LINK_MISALIGNED,
          "s390x PC32DBL to an odd address");
    check(!snx_elf_relocate(EM_S390, p, 4, SNX_390_PLT32DBL, 0x1002 + 0xFFFFFFFEull, 0, 0x1002, 0, 0) &&
              host32(p) == 0x7FFFFFFFu &&
              snx_elf_relocate(EM_S390, p, 4, SNX_390_PLT32DBL, 0x1002 + 0x100000000ull, 0, 0x1002, 0, 0) ==
                  SNX_LINK_RANGE,
          "s390x PLT32DBL at 4 GiB");
    set16(p, 0);
    check(!snx_elf_relocate(EM_S390, p, 2, SNX_390_PC16DBL, 0x1102, 0, 0x1002, 0, 0) && host16(p) == 0x80 &&
              snx_elf_relocate(EM_S390, p, 2, SNX_390_PC16DBL, 0x11002, 0, 0x1002, 0, 0) == SNX_LINK_RANGE,
          "s390x PC16DBL, and at 64 KiB");
    check(!snx_elf_relocate(EM_S390, p, 4, SNX_390_GOTENT, 0x9999, 2, 0x1002, 0, 0x5000) && host32(p) == 0x2000,
          "s390x GOTENT, the slot's halfwords from P");
    check(!snx_elf_relocate(EM_S390, p, 8, SNX_390_64, 0x1122334455667788ull, 8, 0, 0, 0) &&
              !memcmp(p, &(uint64_t){0x1122334455667790ull}, 8),
          "s390x 64");
    check(!snx_elf_relocate(EM_S390, p, 8, SNX_390_PC64, 0x1000, 0, 0x3000, 0, 0) &&
              !memcmp(p, &(uint64_t){(uint64_t)-0x2000}, 8),
          "s390x PC64 backwards");
    memset(p, 0xAA, sizeof(p));
    check(!snx_elf_relocate(EM_S390, p, 4, SNX_390_PC32, 0x1000, 0, 0x2000, 0, 0) && host32(p) == 0xFFFFF000u &&
              p[4] == 0xAA,
          "s390x PC32 backwards, 4 bytes");
    d = 0x80000000u;
    check(snx_elf_relocate(EM_S390, p, 4, SNX_390_PC32, 0x1000 + d, 0, 0x1000, 0, 0) == SNX_LINK_RANGE,
          "s390x PC32 at 2 GiB");
    check(snx_elf_relocate(EM_S390, p, 2, SNX_390_PC32DBL, 0x2000, 2, 0x1002, 0, 0) == SNX_LINK_OUTSIDE &&
              snx_elf_relocate(EM_S390, p, 4, 4 /* R_390_32 */, 0x2000, 0, 0, 0, 0) == SNX_LINK_UNSUPPORTED &&
              !snx_elf_relocate(EM_S390, p, 0, SNX_390_NONE, 0, 0, 0, 0, 0),
          "s390x field past its section, 32-bit address refused, NONE");
    check(snx_elf_got_relocation(EM_S390, SNX_390_GOTENT) && !snx_elf_got_relocation(EM_S390, SNX_390_PC32DBL) &&
              snx_elf_absolute_relocation(EM_S390, SNX_390_64) && !snx_elf_call_relocation(EM_S390, SNX_390_PLT32DBL) &&
              snx_elf_relative_type(EM_S390) == SNX_390_RELATIVE,
          "s390x relocation classes");
}

/* ---- objects of the native back ends' relocations (native_objects.c) ---- */

static int64_t sign(uint64_t value, unsigned bits) {
    uint64_t m = (uint64_t)1 << (bits - 1);
    return (int64_t)((value ^ m) - m);
}
/* where an ADRP at address points: the page of its target */
static uint64_t adrp_page(uint32_t insn, uint64_t address) {
    uint64_t imm = (insn >> 29 & 3) | (uint64_t)(insn >> 5 & 0x7FFFF) << 2;
    return (address & ~(uint64_t)0xFFF) + (uint64_t)(sign(imm, 21) * 4096);
}
/* where a B or BL at address goes */
static uint64_t branch_target(uint32_t insn, uint64_t address) {
    return address + (uint64_t)(sign(insn & 0x3FFFFFF, 26) * 4);
}
static int is_branch(uint32_t insn) { return (insn & 0x7C000000u) == 0x14000000u; } /* B, BL */

/* where the stub at address jumps: through its GOT slot when *indirect */
static uint64_t stub_target(uint64_t address, int* indirect) {
    const unsigned char* s = (const unsigned char*)(size_t)address;
    uint32_t adrp = get32(s), second = get32(s + 4);
    uint64_t page = adrp_page(adrp, address);
    if ((adrp & 0x9F00001Fu) != 0x90000010u || get32(s + 8) != 0xD61F0200u) return 0;
    *indirect = (second & 0xFFC003FFu) == 0xF9400210u;
    if (*indirect) return page + (second >> 10 & 0xFFF) * 8;
    if ((second & 0xFFC003FFu) != 0x91000210u) return 0;
    return page + (second >> 10 & 0xFFF);
}

/* An AArch64 object: caller() returns callee(*data + 1) + 1, data's address in a slot of the object's */
static int object(const char* callee, const char* data, const char* caller, unsigned char** out, size_t* size) {
    char error[1024];
    return nobj_a64_caller(0, callee, data, caller, out, size, error, sizeof error) ? snx_error("%s", error) : 0;
}
/* the definitions object() calls into: ext_data and ext_fn, of machine */
static int definitions(unsigned machine, unsigned char** out, size_t* size) {
    char error[1024];
    return nobj_definitions(machine, 0, out, size, error, sizeof error) ? snx_error("%s", error) : 0;
}

/* the first B or BL of the function at address, before its RET: its target (0 for none) */
static uint64_t first_branch(uint64_t address) {
    const unsigned char* code = (const unsigned char*)(size_t)address;
    size_t i;
    for (i = 0; i < 64 && get32(code + 4 * i) != 0xD65F03C0u; ++i)
        if (is_branch(get32(code + 4 * i))) return branch_target(get32(code + 4 * i), address + 4 * i);
    return 0;
}
/* the slot the function's first ADRP and LDR pair reads */
static uint64_t first_slot(uint64_t address) {
    const unsigned char* code = (const unsigned char*)(size_t)address;
    size_t i, j;
    for (i = 0; i < 64; ++i) {
        uint32_t adrp = get32(code + 4 * i);
        if ((adrp & 0x9F000000u) != 0x90000000u) continue;
        for (j = i + 1; j < i + 8 && j < 64; ++j) {
            uint32_t ldr = get32(code + 4 * j);
            if ((ldr & 0xFFC00000u) == 0xF9400000u && (ldr >> 5 & 31) == (adrp & 31))
                return adrp_page(adrp, address + 4 * i) + (ldr >> 10 & 0xFFF) * 8;
        }
    }
    return 0;
}

static SnxU64 probe_data = 0x1234;
static SnxU64 probe_fn(SnxU64 a) { return a; }

/* JIT: the objects loaded into an AArch64 arena. ext_fn and ext_data are in this executable, outside the arena: the
   call goes through an indirect stub, the data's slot holds its address */
static int jit_objects(void) {
    char error[1024];
    unsigned char *caller_data, *second_data;
    size_t caller_size, second_size;
    SnxLinkInput input;
    const char* names[1];
    SnxU64 caller, second, target, slot;
    SnxCodeLoader* loader;
    int indirect = -1;
    if (object("ext_fn", "ext_data", "caller", &caller_data, &caller_size) ||
        object("caller", "ext_data", "second", &second_data, &second_size))
        return 1;
    loader = snx_code_loader_new_machine(0, EM_AARCH64, error, sizeof(error));
    if (!loader) return snx_error("loader: %s", error);
    if (snx_code_define(loader, "ext_fn", (SnxU64)(size_t)&probe_fn) ||
        snx_code_define(loader, "ext_data", (SnxU64)(size_t)&probe_data))
        return snx_error("loader: defined twice");
    input.data = caller_data;
    input.size = caller_size;
    input.name = "caller";
    names[0] = "caller";
    if (snx_code_load(loader, &input, 1, names, 1, &caller, error, sizeof(error)))
        return snx_error("loader: %s", error);
    target = first_branch(caller);
    if (target == (SnxU64)(size_t)&probe_fn)
        printf("the arena is within 128 MiB of this executable: no far call to check\n");
    else {
        check(target && stub_target(target, &indirect) && indirect == 1, "far call through an indirect stub");
        slot = stub_target(target, &indirect);
        check(slot && get64((const unsigned char*)(size_t)slot) == (SnxU64)(size_t)&probe_fn, "stub's GOT slot");
    }
    slot = first_slot(caller);
    check(slot && get64((const unsigned char*)(size_t)slot) == (SnxU64)(size_t)&probe_data,
          "the object's slot of ext_data holds its address");
    /* a later unit calling the first, in the arena and in reach: directly */
    input.data = second_data;
    input.size = second_size;
    input.name = "second";
    names[0] = "second";
    if (snx_code_load(loader, &input, 1, names, 1, &second, error, sizeof(error)))
        return snx_error("loader: %s", error);
    check(first_branch(second) == caller, "near call to an earlier load, direct");
    /* and one whose callee is in the arena but beyond B's 128 MiB: through a direct stub (ADRP, ADD) */
    if (snx_code_define(loader, "far_in_arena", caller + ((SnxU64)300 << 20))) return snx_error("loader: defined");
    free(second_data);
    if (object("far_in_arena", "ext_data", "third", &second_data, &second_size)) return 1;
    input.data = second_data;
    input.size = second_size;
    input.name = "third";
    names[0] = "third";
    if (snx_code_load(loader, &input, 1, names, 1, &second, error, sizeof(error)))
        return snx_error("loader: %s", error);
    target = first_branch(second);
    check(target && stub_target(target, &indirect) == caller + ((SnxU64)300 << 20) && indirect == 0,
          "call to a far symbol in the arena through a direct stub");
    snx_code_loader_free(loader);
    free(caller_data);
    free(second_data);
    return 0;
}

/* JIT: a game's whole code is one load of more than B and BL reach (128 MiB). A call from its first object to a
   definition in its third goes through a veneer in the island after the caller's code, which the call reaches, and
   the veneer to the definition, which the call does not; a call from its last object to this executable, outside the
   arena, through that object's own veneer and a GOT slot of its own, beside the slot of the data it reads */
static int large_load(void) {
    static const char* const objects[4] = {"caller", "filler", "definitions", "outward"};
    const char* names[4] = {"caller", "ext_fn", "outward", "ext_data"};
    char error[1024];
    unsigned char* data[4];
    size_t size[4], i;
    SnxLinkInput inputs[4];
    SnxU64 address[4], veneer, slot, data_slot;
    SnxCodeLoader* loader;
    size_t need[3];
    char what[160];
    int indirect = -1;
    if (object("ext_fn", "ext_data", "caller", &data[0], &size[0])) return 1;
    if (nobj_filler(EM_AARCH64, 0, (size_t)140 << 20, &data[1], &size[1], error, sizeof error))
        return snx_error("%s", error);
    if (definitions(EM_AARCH64, &data[2], &size[2]) || object("probe_far", "ext_data", "outward", &data[3], &size[3]))
        return 1;
    for (i = 0; i < 4; ++i) {
        inputs[i].data = data[i];
        inputs[i].size = size[i];
        inputs[i].name = objects[i];
    }
    /* the arena snx_code_need sizes, which must hold the islands too */
    if (snx_code_need(inputs, 4, need, error, sizeof(error))) return snx_error("need: %s", error);
    loader = snx_code_loader_new_regions_machine(need, EM_AARCH64, error, sizeof(error));
    if (!loader) return snx_error("loader: %s", error);
    if (snx_code_define(loader, "probe_far", (SnxU64)(size_t)&probe_fn)) return snx_error("loader: defined twice");
    if (snx_code_load(loader, inputs, 4, names, 4, address, error, sizeof(error)))
        return snx_error("large load: %s", error);
    veneer = first_branch(address[0]);
    check(veneer > address[0] && veneer - address[0] < ((SnxU64)128 << 20),
          "a large load's call reaches the veneer after its object's code");
    check(stub_target(veneer, &indirect) == address[1] && indirect == 0, "the veneer jumps to the definition directly");
    check(address[1] - address[0] >= ((SnxU64)128 << 20), "the definition is beyond B's reach");
    veneer = first_branch(address[2]);
    if (veneer == (SnxU64)(size_t)&probe_fn)
        printf("the arena is within 128 MiB of this executable: no far call from a large load to check\n");
    else {
        slot = stub_target(veneer, &indirect);
        check(veneer > address[2] && veneer - address[2] < ((SnxU64)128 << 20) && indirect == 1 && slot &&
                  get64((const unsigned char*)(size_t)slot) == (SnxU64)(size_t)&probe_fn,
              "a large load's far call through its object's veneer and GOT slot");
    }
    data_slot = first_slot(address[2]);
    check(data_slot && get64((const unsigned char*)(size_t)data_slot) == address[3],
          "a large load's slot of its data, beside its far call's");
    for (i = 0; i < 3; ++i) {
        snprintf(what, sizeof what,
                 "a large load's region %zu holds what snx_code_need counted (%zu bytes used of %zu)", i,
                 loader->region[i].used, need[i]);
        check(loader->region[i].used <= need[i], what);
    }
    snx_code_loader_free(loader);
    for (i = 0; i < 4; ++i) free(data[i]);
    return 0;
}

/* An object of machine's two functions, the first reading data1 (through its slot) and calling call1 with it, the
   second the same with data2 and call2: each function's code is its own, the same size whether the two of a pair are
   one name or two, and one slot a name */
static int need_object(unsigned machine, const char* call1, const char* call2, const char* data1, const char* data2,
                       SnxLinkInput* input) {
    char error[1024];
    unsigned char* data;
    size_t size;
    if (nobj_need(machine, call1, call2, data1, data2, &data, &size, error, sizeof error))
        return snx_error("%s", error);
    input->data = data;
    input->size = size;
    input->name = "need";
    return 0;
}

/* snx_code_need's counts: a stub (stub bytes on this machine) and a GOT slot for each symbol an object calls, two calls
   of one symbol counted once; a datum's slot is its object's data (.data.rel.ro, written as the object is relocated) */
static int need_counts(unsigned machine, uint64_t stub) {
    const char* what_machine = machine == EM_AARCH64 ? "AArch64" : "x86-64";
    SnxLinkInput one, calls, reads;
    size_t need_one[3], need_calls[3], need_reads[3];
    char error[1024], what[200];
    if (need_object(machine, "f", "f", "a", "a", &one) || need_object(machine, "f", "g", "a", "a", &calls) ||
        need_object(machine, "f", "f", "a", "b", &reads))
        return 1;
    if (snx_code_need(&one, 1, need_one, error, sizeof(error)) ||
        snx_code_need(&calls, 1, need_calls, error, sizeof(error)) ||
        snx_code_need(&reads, 1, need_reads, error, sizeof(error)))
        return snx_error("need (%s): %s", what_machine, error);
    snprintf(what, sizeof what,
             "%s: a second callee needs a stub of %llu bytes and a GOT slot (code %zu to %zu, "
             "read-only data %zu to %zu)",
             what_machine, (unsigned long long)stub, need_one[0], need_calls[0], need_one[1], need_calls[1]);
    check(need_calls[0] == need_one[0] + stub && need_calls[1] == need_one[1] + 8 && need_calls[2] == need_one[2],
          what);
    snprintf(what, sizeof what,
             "%s: a second datum needs its slot's 8 bytes of data (code %zu to %zu, read-only data %zu to %zu, data "
             "%zu to %zu)",
             what_machine, need_one[0], need_reads[0], need_one[1], need_reads[1], need_one[2], need_reads[2]);
    check(need_reads[0] == need_one[0] && need_reads[1] == need_one[1] && need_reads[2] == need_one[2] + 8, what);
    free((void*)one.data);
    free((void*)calls.data);
    free((void*)reads.data);
    return 0;
}

/* An object of data only: other_data (data), a table of constants (read-only data) and 4 KiB of zeros (bss) */
static int held_object(SnxLinkInput* input) {
    char error[1024];
    unsigned char* data;
    size_t size;
    if (nobj_held(EM_AARCH64, &data, &size, error, sizeof error)) return snx_error("%s", error);
    input->data = data;
    input->size = size;
    input->name = "held";
    return 0;
}

/* Two loads into an arena of the regions snx_code_need gives them, as a game's runtime library and pack: each region
   holds them, a call out of the arena and one to the first load through stubs and GOT slots included, and the second
   load's data, read-only data and bss */
static int need_holds(void) {
    SnxLinkInput first, second[3];
    const char* names[1] = {"caller"};
    size_t need_first[3], need_second[3], need[3], i;
    SnxU64 caller;
    SnxCodeLoader* loader;
    char error[1024], what[160];
    unsigned char* data;
    size_t size;
    if (object("ext_fn", "ext_data", "caller", &data, &size)) return 1;
    first.data = data;
    first.size = size;
    first.name = "caller";
    if (object("caller", "ext_data", "second", &data, &size) ||
        need_object(EM_AARCH64, "caller", "ext_fn", "ext_data", "other_data", &second[1]) || held_object(&second[2]))
        return 1;
    second[0].data = data;
    second[0].size = size;
    second[0].name = "second";
    if (snx_code_need(&first, 1, need_first, error, sizeof(error)) ||
        snx_code_need(second, 3, need_second, error, sizeof(error)))
        return snx_error("need: %s", error);
    for (i = 0; i < 3; ++i) need[i] = need_first[i] + need_second[i];
    loader = snx_code_loader_new_regions_machine(need, EM_AARCH64, error, sizeof(error));
    if (!loader) return snx_error("loader: %s", error);
    if (snx_code_define(loader, "ext_fn", (SnxU64)(size_t)&probe_fn) ||
        snx_code_define(loader, "ext_data", (SnxU64)(size_t)&probe_data))
        return snx_error("loader: defined twice");
    if (snx_code_load(loader, &first, 1, names, 1, &caller, error, sizeof(error)) ||
        snx_code_load(loader, second, 3, NULL, 0, NULL, error, sizeof(error)))
        return snx_error("loads into the arena snx_code_need sized: %s", error);
    for (i = 0; i < 3; ++i) {
        snprintf(what, sizeof what, "region %zu holds what snx_code_need counted (%zu bytes used of %zu)", i,
                 loader->region[i].used, need[i]);
        check(loader->region[i].used <= need[i], what);
    }
    snx_code_loader_free(loader);
    free((void*)first.data);
    for (i = 0; i < 3; ++i) free((void*)second[i].data);
    return 0;
}

/* an arena past 2 GiB refused, with the sizes asked */
static void need_too_large(void) {
    size_t size[3] = {(size_t)3 << 30, (size_t)1 << 20, (size_t)1 << 20};
    char error[1024];
    SnxCodeLoader* loader = snx_code_loader_new_regions_machine(size, EM_AARCH64, error, sizeof(error));
    check(!loader && strstr(error, "3072.0 MiB of code, 1.0 MiB of read-only data and 1.0 MiB of data"),
          "an arena of more than 2 GiB refused, saying the sizes asked");
    snx_code_loader_free(loader);
}

#ifndef __APPLE__
/* an input snx_link_to_file gave back: counted, and its bytes overwritten, so a link that read it again would make
   another module */
typedef struct {
    SnxLinkInput given[3];
    unsigned back[3];
} FarInputs;
/* the peak of the process's resident set, in bytes (ru_maxrss is KiB where this runs: not on macOS) */
static SnxU64 peak_now(void) {
    struct rusage usage;
    return getrusage(RUSAGE_SELF, &usage) || usage.ru_maxrss <= 0 ? 0 : (SnxU64)usage.ru_maxrss << 10;
}
static void far_back(void* arg, size_t index) {
    FarInputs* f = (FarInputs*)arg;
    ++f->back[index];
    memset((unsigned char*)(size_t)f->given[index].data, 0xFF, f->given[index].size);
}

/* AOT: a module of more code than B and BL reach (128 MiB), whose first object calls a definition in its third through
   the veneer in its own island. Linked into a file from inputs that are the linker's to write into, it is the module
   linked in memory, byte for byte, each input given back once */
static int far_module(void) {
    static const char* const names[3] = {"caller", "filler", "definitions"};
    const char* exports[1] = {"caller"};
    const unsigned char owned[3] = {1, 1, 1};
    unsigned char *data[3] = {NULL, NULL, NULL}, *file = NULL;
    size_t size[3] = {0, 0, 0}, i, file_size = 0, written = 0;
    SnxLinkInput inputs[3];
    SnxLinkOutput linked = {0};
    FarInputs far = {0};
    char error[1024], what[160], *folder = snx_temp_dir(NULL), *path = folder ? snx_path_join(folder, "far.so") : NULL;
    SnxU64 peak, grown;
    int rc = 1;
    if (!path) {
        snx_error("far module: no temporary folder");
        goto done;
    }
    if (object("ext_fn", "ext_data", "caller", &data[0], &size[0]) || definitions(EM_AARCH64, &data[2], &size[2]))
        goto done;
    if (nobj_filler(EM_AARCH64, 0, (size_t)140 << 20, &data[1], &size[1], error, sizeof error)) {
        snx_error("%s", error);
        goto done;
    }
    for (i = 0; i < 3; ++i) {
        unsigned char* copy = (unsigned char*)malloc(size[i]);
        inputs[i].data = data[i];
        inputs[i].size = size[i];
        inputs[i].name = names[i];
        far.given[i] = inputs[i];
        far.given[i].data = copy;
        if (!copy) {
            snx_error("far module: out of memory");
            goto done;
        }
        memcpy(copy, data[i], size[i]);
    }
    /* into the file first: the link holds no part of the module that grows with its code, so the process's peak
       stays where the inputs put it (the module is 140 MiB; its tables are far under the 64 MiB allowed) */
    peak = peak_now();
    if (snx_link_to_file(far.given, 3, exports, 1, "far.so", path, owned, far_back, &far, &written, error,
                         sizeof(error))) {
        snx_error("far module into a file: %s", error);
        goto done;
    }
    grown = peak_now() - peak;
    snprintf(what, sizeof what,
             "a module of 140 MiB linked into a file raises the process's peak by %llu MiB, under 64",
             (unsigned long long)(grown >> 20));
    check(grown < ((SnxU64)64 << 20), what);
    if (snx_link(inputs, 3, exports, 1, "far.so", &linked, error, sizeof(error))) {
        snx_error("far module: %s", error);
        goto done;
    }
    file = snx_read_file(path, &file_size);
    check(file && written == linked.size && file_size == linked.size && !memcmp(file, linked.data, linked.size),
          "a module larger than B's reach linked into a file is the module linked in memory");
    check(far.back[0] == 1 && far.back[1] == 1 && far.back[2] == 1, "each of its inputs given back once");
    rc = 0;
done:
    free(file);
    free(linked.data);
    for (i = 0; i < 3; ++i) {
        free(data[i]);
        free((unsigned char*)(size_t)far.given[i].data);
    }
    if (folder) snx_remove_tree(folder);
    free(path);
    free(folder);
    return rc;
}
#endif

#ifndef __APPLE__
/* AOT: an object whose own code is more than a BL reaches, its call at its first word: no veneer of its island, after
   that code, is in the call's reach. The link is refused, naming the object, the relocation, how far the call is from
   its target (a filler more away than the object is large), what it reaches and the object's code */
static int past_reach(void) {
    static const char* const names[3] = {"reach", "filler", "definitions"};
    const char* exports[1] = {"reach"};
    unsigned char* data[3] = {NULL, NULL, NULL};
    size_t size[3] = {0, 0, 0}, i;
    SnxLinkInput inputs[3];
    SnxLinkOutput linked = {0};
    char error[1024] = "", what[1400];
    int rc = 1, failed;
    if (nobj_a64_reach("ext_fn", (size_t)140 << 20, &data[0], &size[0], error, sizeof error) ||
        nobj_filler(EM_AARCH64, 0, (size_t)20 << 20, &data[1], &size[1], error, sizeof error)) {
        snx_error("%s", error);
        goto done;
    }
    if (definitions(EM_AARCH64, &data[2], &size[2])) goto done;
    for (i = 0; i < 3; ++i) {
        inputs[i].data = data[i];
        inputs[i].size = size[i];
        inputs[i].name = names[i];
    }
    failed = snx_link(inputs, 3, exports, 1, "reach.so", &linked, error, sizeof(error));
    snprintf(what, sizeof what,
             "a call out of its reach and of its object's island refuses the link, with the values: %s", error);
    check(failed && !strcmp(error, "reach: relocation 283 (R_AARCH64_CALL26) out of range: the call is 160.0 MiB from "
                                   "its target and reaches 128 MiB; the object's code is 140.0 MiB"),
          what);
    rc = 0;
done:
    free(linked.data);
    for (i = 0; i < 3; ++i) free(data[i]);
    return rc;
}
#endif

#ifndef __APPLE__
/* where the veneer the BL at image's offset at goes to jumps (ADRP X16; ADD X16, X16, #lo12; BR X16), as an offset
   of the image's too (the page's difference is the same by either): 1, 0 where the BL goes to no veneer */
static int veneer_target(const unsigned char* image, size_t size, size_t at, uint64_t* veneer, uint64_t* target) {
    const uint32_t bl = snx_ld_le32(image + at);
    int64_t d = (int64_t)(bl & 0x3FFFFFFu);
    d = (d & 0x2000000 ? d - 0x4000000 : d) * 4;
    *veneer = (uint64_t)((int64_t)at + d);
    if (*veneer + 12 > size) return 0;
    const uint32_t adrp = snx_ld_le32(image + *veneer), add = snx_ld_le32(image + *veneer + 4);
    if ((adrp & 0x9F00001Fu) != 0x90000010u || (add & 0xFFC003FFu) != 0x91000210u ||
        snx_ld_le32(image + *veneer + 8) != 0xD61F0200u)
        return 0;
    int64_t pages = (int64_t)((adrp >> 5 & 0x7FFFF) << 2 | (adrp >> 29 & 3));
    pages = pages & 0x100000 ? pages - 0x200000 : pages;
    *target = (uint64_t)((int64_t)(*veneer & ~(uint64_t)0xFFF) + pages * 4096) + (add >> 10 & 0xFFF);
    return 1;
}
/* two calls of one function out of B's reach, the second 4 bytes past its symbol (as a call past a function's entry
   check is: arm64_codegen.c's call_past): a veneer each, the second's 4 bytes past the first's */
static int veneer_addends(void) {
    static const char* const names[3] = {"twice", "filler", "definitions"};
    enum { MARK = 0x5A17C0DE };
    const char* exports[1] = {"twice"};
    unsigned char* data[3] = {NULL, NULL, NULL};
    size_t size[3] = {0, 0, 0}, i, at;
    SnxLinkInput inputs[3];
    SnxLinkOutput linked = {0};
    char error[1024] = "", what[256];
    uint64_t veneer[2] = {0, 0}, target[2] = {0, 0};
    int rc = 1;
    if (nobj_a64_twice("ext_fn", 4, MARK, &data[0], &size[0], error, sizeof error) ||
        nobj_filler(EM_AARCH64, 0, (size_t)140 << 20, &data[1], &size[1], error, sizeof error)) {
        snx_error("%s", error);
        goto done;
    }
    if (definitions(EM_AARCH64, &data[2], &size[2])) goto done;
    for (i = 0; i < 3; ++i) {
        inputs[i].data = data[i];
        inputs[i].size = size[i];
        inputs[i].name = names[i];
    }
    if (snx_link(inputs, 3, exports, 1, "twice.so", &linked, error, sizeof(error))) {
        snx_error("two far calls of one function: %s", error);
        goto done;
    }
    for (at = 0; at + 16 <= linked.size; at += 4)
        if (snx_ld_le32(linked.data + at + 12) == MARK && snx_ld_le32(linked.data + at + 8) == 0xd65f03c0u) break;
    if (at + 16 > linked.size) {
        snx_error("two far calls of one function: their code is not in the module");
        goto done;
    }
    const int found = veneer_target(linked.data, linked.size, at, &veneer[0], &target[0]) &&
                      veneer_target(linked.data, linked.size, at + 4, &veneer[1], &target[1]);
    snprintf(what, sizeof what,
             "a far call of a function and one 4 bytes past it go through a veneer each, to the function and 4 bytes "
             "past it (veneers at %llx and %llx, to %llx and %llx)",
             (unsigned long long)veneer[0], (unsigned long long)veneer[1], (unsigned long long)target[0],
             (unsigned long long)target[1]);
    check(found && veneer[0] != veneer[1] && target[1] == target[0] + 4, what);
    rc = 0;
done:
    free(linked.data);
    for (i = 0; i < 3; ++i) free(data[i]);
    return rc;
}
#endif

static int native_objects(void) {
#ifndef __APPLE__ /* where the AOT linker writes no ELF module (link_elf.c) */
    if (far_module() || past_reach() || veneer_addends()) return 1;
    {
        char error[1024];
        unsigned char *caller_data, *defs_data;
        size_t caller_size, defs_size, i;
        SnxLinkInput inputs[2];
        SnxLinkOutput linked;
        const char* exports[1] = {"caller"};
        const Elf64_Ehdr* eh;
        if (object("ext_fn", "ext_data", "caller", &caller_data, &caller_size) ||
            definitions(EM_AARCH64, &defs_data, &defs_size))
            return 1;
        /* AOT: one AArch64 module, rebased with R_AARCH64_RELATIVE (the slot of ext_data at least) */
        inputs[0].data = caller_data;
        inputs[0].size = caller_size;
        inputs[0].name = "caller";
        inputs[1].data = defs_data;
        inputs[1].size = defs_size;
        inputs[1].name = "definitions";
        if (snx_link(inputs, 2, exports, 1, "caller.so", &linked, error, sizeof(error)))
            return snx_error("link: %s", error);
        eh = (const Elf64_Ehdr*)(const void*)linked.data;
        check(eh->e_machine == EM_AARCH64 && eh->e_type == ET_DYN, "AArch64 module header");
        {
            const Elf64_Shdr* sh = (const Elf64_Shdr*)(const void*)(linked.data + eh->e_shoff);
            size_t relatives = 0, others = 0;
            for (i = 0; i < eh->e_shnum; ++i)
                if (sh[i].sh_type == SHT_RELA) {
                    const Elf64_Rela* r = (const Elf64_Rela*)(const void*)(linked.data + sh[i].sh_offset);
                    size_t k;
                    for (k = 0; k < sh[i].sh_size / sizeof(Elf64_Rela); ++k)
                        ELF64_R_TYPE(r[k].r_info) == SNX_A64_RELATIVE ? ++relatives : ++others;
                }
            check(relatives >= 1 && !others, "AArch64 module's dynamic relocations are R_AARCH64_RELATIVE");
        }
        free(linked.data);
        free(caller_data);
        free(defs_data);
    }
#endif
    /* the JIT's objects, which are ELF on every host but Windows, macOS's too */
    if (jit_objects() || need_counts(EM_AARCH64, SNX_ELF_VENEER_SIZE) || need_holds() || large_load()) return 1;
    return need_counts(EM_X86_64, 8); /* jmp *slot(%rip) and two int3 */
}

#ifndef __APPLE__ /* AOT modules */
/* an exported symbol's address in a linked module, from its .dynsym; 0 for none */
static uint64_t export_address(const unsigned char* module, const char* name) {
    const Elf64_Ehdr* eh = (const Elf64_Ehdr*)(const void*)module;
    const Elf64_Shdr* sh = (const Elf64_Shdr*)(const void*)(module + eh->e_shoff);
    size_t i, k;
    for (i = 0; i < eh->e_shnum; ++i)
        if (sh[i].sh_type == SHT_DYNSYM) {
            const Elf64_Sym* sym = (const Elf64_Sym*)(const void*)(module + sh[i].sh_offset);
            const char* names = (const char*)module + sh[sh[i].sh_link].sh_offset;
            for (k = 1; k < sh[i].sh_size / sizeof(Elf64_Sym); ++k)
                if (!strcmp(names + sym[k].st_name, name)) return sym[k].st_value;
        }
    return 0;
}

/* where a code relocation of a RISC machine's lands in the module, read from the instructions or the literal at site:
   a literal's value from its address (RISC-V's 32-bit, MIPS64's 32-bit and the others' 64-bit), RISC-V's AUIPC with the
   JALR after it, LoongArch's PCADDU18I with JIRL. 0 for a type none of these is */
static uint64_t site_target(unsigned machine, const unsigned char* module, uint64_t site, unsigned type) {
    const uint32_t first = host32(module + site), second = host32(module + site + 4);
    uint64_t v = 0;
    if ((machine == EM_RISCV && type == SNX_RV_32_PCREL) || (machine == EM_MIPS && type == SNX_MIPS_PC32))
        return site + (uint64_t)(int64_t)(int32_t)first;
    if ((machine == EM_LOONGARCH && type == SNX_LA_64_PCREL) || (machine == EM_PPC64 && type == SNX_PPC_REL64) ||
        (machine == EM_S390 && type == SNX_390_PC64)) {
        memcpy(&v, module + site, sizeof v);
        return site + v;
    }
    if (machine == EM_RISCV && type == SNX_RV_CALL_PLT)
        return site + (uint64_t)sign(first & 0xFFFFF000u, 32) + (uint64_t)sign(second >> 20, 12);
    if (machine == EM_LOONGARCH && type == SNX_LA_CALL36)
        return site + (uint64_t)(sign(first >> 5 & 0xFFFFF, 20) * 262144) +
               (uint64_t)(sign(second >> 10 & 0xFFFF, 16) * 4);
    return 0;
}

/* the dynamic relocations of a linked module: the machine's RELATIVE ones (no symbol) and the others */
static void dynamic_relocations(unsigned machine, const unsigned char* module, size_t* relatives, size_t* others) {
    const Elf64_Ehdr* eh = (const Elf64_Ehdr*)(const void*)module;
    const Elf64_Shdr* sh = (const Elf64_Shdr*)(const void*)(module + eh->e_shoff);
    *relatives = *others = 0;
    for (size_t i = 0; i < eh->e_shnum; ++i)
        if (sh[i].sh_type == SHT_RELA) {
            const Elf64_Rela* r = (const Elf64_Rela*)(const void*)(module + sh[i].sh_offset);
            for (size_t k = 0; k < sh[i].sh_size / sizeof(Elf64_Rela); ++k)
                snx_elf_type(machine, r[k].r_info) == snx_elf_relative_type(machine) &&
                        !snx_elf_symbol(machine, r[k].r_info)
                    ? ++*relatives
                    : ++*others;
        }
}

/* A RISC machine's objects, its native back end's (native_objects.c), linked into a module: its header repeats theirs
   (the float ABI, ELFv2), its dynamic relocations are only the machine's RELATIVE (caller_slot's and ext_pointer's), and
   every relocation of the code lands on its symbol (the calls' instructions, the literals' values). Linked in both
   orders, which moves the code and not the data: one layout alone can put a displacement's low 12 bits where the
   AUIPC's own are, and hide a RISC-V low half written from the wrong value. The module is read in this host's byte
   order: a machine of the other one is left out, said */
static int other_objects(const char* desc, const char* what) {
    char error[1024], name[160];
    const char* exports[] = {"caller", "tail_direct", "tail_pointer", "third",
                             "ext_fn", "ext_data",    "ext_pointer",  "ext_table"};
    unsigned char* data[3];
    size_t size[3];
    NobjSite sites[16], ignored[1];
    size_t nsites = 0, none = 0;
    unsigned machine = 0, flags = 0;
    int big = 0;
    SnxLinkInput inputs[3];
    SnxLinkOutput linked;
    if (nobj_desc(desc, 0, sites, 16, &nsites, &machine, &flags, &big, &data[0], &size[0], error, sizeof error)) {
        printf("skipped the %s objects: %s\n", what, error);
        return 0;
    }
    if ((big ? ELFDATA2MSB : ELFDATA2LSB) != snx_elf_host_data()) {
        printf("skipped the %s objects: a module of the other byte order than this host's\n", what);
        free(data[0]);
        return 0;
    }
    if (nobj_desc(desc, 1, ignored, 1, &none, &machine, &flags, &big, &data[1], &size[1], error, sizeof error) ||
        nobj_desc(desc, 2, ignored, 1, &none, &machine, &flags, &big, &data[2], &size[2], error, sizeof error))
        return snx_error("%s", error);
    for (int order = 0; order < 2; ++order) {
        static const char* const objects[3] = {"caller", "definitions", "table"};
        const char* which = order ? "definitions first" : "caller first";
        size_t relatives, others;
        for (int i = 0; i < 3; ++i) {
            const int at = order ? (i + 1) % 3 : i;
            inputs[at].data = data[i];
            inputs[at].size = size[i];
            inputs[at].name = objects[i];
        }
        if (snx_link(inputs, 3, exports, sizeof exports / sizeof *exports, "caller.so", &linked, error, sizeof(error)))
            return snx_error("%s link (%s): %s", what, which, error);
        const Elf64_Ehdr* eh = (const Elf64_Ehdr*)(const void*)linked.data;
        snprintf(name, sizeof name, "%s module header, the objects' e_flags 0x%x (%s)", what, flags, which);
        check(eh->e_machine == machine && eh->e_type == ET_DYN && eh->e_flags == flags, name);
        dynamic_relocations(machine, linked.data, &relatives, &others);
        snprintf(name, sizeof name, "%s module's dynamic relocations, %zu RELATIVE and %zu others (%s)", what,
                 relatives, others, which);
        check(relatives == 2 && !others, name);
        for (size_t k = 0; k < nsites; ++k) {
            const uint64_t fn = export_address(linked.data, sites[k].fn),
                           sym = export_address(linked.data, sites[k].sym);
            const uint64_t lands = fn ? site_target(machine, linked.data, fn + sites[k].at, sites[k].type) : 0;
            snprintf(name, sizeof name, "%s: %s's relocation %u at +%zu lands on %s%+lld, 0x%llx (%s): 0x%llx", what,
                     sites[k].fn, sites[k].type, sites[k].at, sites[k].sym, sites[k].addend,
                     (unsigned long long)(sym + (uint64_t)sites[k].addend), which, (unsigned long long)lands);
            check(fn && sym && lands == sym + (uint64_t)sites[k].addend, name);
        }
        free(linked.data);
    }
    for (int i = 0; i < 3; ++i) free(data[i]);
    return 0;
}

/* a module's PT_LOAD segments, up to max of them: how many it has */
static size_t loads(const unsigned char* module, Elf64_Phdr* out, size_t max) {
    const Elf64_Ehdr* eh = (const Elf64_Ehdr*)(const void*)module;
    const Elf64_Phdr* ph = (const Elf64_Phdr*)(const void*)(module + eh->e_phoff);
    size_t n = 0;
    for (size_t i = 0; i < eh->e_phnum; ++i)
        if (ph[i].p_type == PT_LOAD) {
            if (n < max) out[n] = ph[i];
            ++n;
        }
    return n;
}
static int inside(const Elf64_Phdr* load, uint64_t address) {
    return address >= load->p_vaddr && address - load->p_vaddr < load->p_memsz;
}

/* AOT: a module larger than its code's references reach (snx_link_elf_reach's 1.5 MiB here; a machine's own 2 or 4
   GiB). need0 and need1, two fillers of 1 MiB, then what those two call and read: laid out as a small module, need0 is
   2 MiB of code from the slot it reads. The linker cuts the code in half and puts the data in the middle, each kind in
   a segment of its own, and x86-64's call, still 2 MiB from ext_fn, goes through the hub's jump. The module is the
   same in memory and in a file, the system's loader takes it and its code reads the data and the read-only data. With
   a reach half the code is beyond, the link is refused, naming the reference's distance and the reach */
static int far_data(unsigned machine, const char* name) {
    static const char* const names[5] = {"need", "filler a", "filler b", "definitions", "held"};
    const char* exports[] = {"need0", "need1", "ext_fn", "ext_data", "held_table"};
    const uint64_t mib = (uint64_t)1 << 20, reach = mib + mib / 2;
    unsigned char *data[5] = {NULL, NULL, NULL, NULL, NULL}, *file = NULL;
    size_t size[5] = {0, 0, 0, 0, 0}, file_size = 0, i;
    SnxLinkInput inputs[5];
    SnxLinkOutput cut = {0}, whole = {0}, filed = {0}, refused = {0};
    Elf64_Phdr load[5];
    char error[1024], what[200], *folder = snx_temp_dir(NULL);
    char* path = folder ? snx_path_join(folder, "far-data.so") : NULL;
    int rc = 1;
    if (!path) {
        snx_error("%s module with its data in the middle: no temporary folder", name);
        goto done;
    }
    if (nobj_need(machine, "ext_fn", "ext_fn", "ext_data", "held_table", &data[0], &size[0], error, sizeof error) ||
        nobj_filler(machine, 0, (size_t)mib, &data[1], &size[1], error, sizeof error) ||
        nobj_filler(machine, 0, (size_t)mib, &data[2], &size[2], error, sizeof error) ||
        nobj_definitions(machine, 0, &data[3], &size[3], error, sizeof error) ||
        nobj_held(machine, &data[4], &size[4], error, sizeof error)) {
        snx_error("%s", error);
        goto done;
    }
    for (i = 0; i < 5; ++i) inputs[i] = (SnxLinkInput){data[i], size[i], names[i]};
    /* as a small module: three segments, the data past all the code */
    if (snx_link_elf(inputs, 5, exports, 5, "far.so", &whole, error, sizeof error)) {
        snx_error("%s module of 2 MiB: %s", name, error);
        goto done;
    }
    snprintf(what, sizeof what, "%s module of 2 MiB in the machine's reach: read-only, code, data", name);
    check(loads(whole.data, load, 5) == 3 && load[0].p_flags == PF_R && load[1].p_flags == (PF_R | PF_X) &&
              load[2].p_flags == (PF_R | PF_W) &&
              export_address(whole.data, "ext_data") - export_address(whole.data, "need0") > 2 * mib,
          what);
    if (snx_link_elf_reach(inputs, 5, exports, 5, "far.so", reach, NULL, &cut, error, sizeof error)) {
        snx_error("%s module of 2 MiB whose references reach 1.5: %s", name, error);
        goto done;
    }
    {
        const uint64_t need0 = export_address(cut.data, "need0"), fn = export_address(cut.data, "ext_fn");
        const uint64_t datum = export_address(cut.data, "ext_data"), table = export_address(cut.data, "held_table");
        int apart = loads(cut.data, load, 5) == 5;
        for (i = 1; apart && i < 5; ++i) /* each in pages of its own, after the one before, where the file has it */
            apart = (load[i].p_vaddr & ~(load[i].p_align - 1)) >= load[i - 1].p_vaddr + load[i - 1].p_memsz &&
                    load[i].p_offset == load[i].p_vaddr;
        snprintf(what, sizeof what, "%s module past its reach: half the code, read-only data, data, the other half",
                 name);
        check(apart && load[0].p_flags == PF_R && load[1].p_flags == (PF_R | PF_X) && load[2].p_flags == PF_R &&
                  load[3].p_flags == (PF_R | PF_W) && load[4].p_flags == (PF_R | PF_X) && inside(&load[1], need0) &&
                  inside(&load[2], table) && inside(&load[3], datum) && inside(&load[4], fn),
              what);
        snprintf(what, sizeof what, "%s module past its reach: each half of the code reaches the data, not the other",
                 name);
        check(apart && datum - need0 <= reach && fn - datum <= reach && fn - need0 > reach, what);
        if (!apart) goto done;
        if (machine == EM_X86_64) {
            /* need0's call (E8 at byte 13) lands on a jump of the hub, at the end of the first half, which lands on
               ext_fn */
            const uint64_t jump = need0 + 18 + (uint64_t)(int64_t)(int32_t)get32(cut.data + need0 + 14);
            check(cut.data[need0 + 13] == 0xE8 && inside(&load[1], jump) && cut.data[jump] == 0xE9 &&
                      jump + 5 + (uint64_t)(int64_t)(int32_t)get32(cut.data + jump + 1) == fn,
                  "x86-64 module past its reach: a call the other half away goes through the hub's jump");
        } else
            check(branch_target(get32(cut.data + need0 + 24), need0 + 24) == fn,
                  "AArch64 module past its reach: a BL in its own reach goes straight to the other half");
    }
    if (snx_link_elf_reach(inputs, 5, exports, 5, "far.so", reach, path, &filed, error, sizeof error)) {
        snx_error("%s module past its reach into a file: %s", name, error);
        goto done;
    }
    file = snx_read_file(path, &file_size);
    snprintf(what, sizeof what, "%s module past its reach linked into a file is the module linked in memory", name);
    check(file && filed.size == cut.size && file_size == cut.size && !memcmp(file, cut.data, cut.size), what);
#if defined(__x86_64__) || defined(__aarch64__)
#ifdef __x86_64__
    if (machine == EM_X86_64) {
#else
    if (machine == EM_AARCH64) {
#endif
        typedef int64_t (*Unary)(int64_t);
        void* module = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!module) {
            snx_error("%s module past its reach: dlopen: %s", name, dlerror());
            goto done;
        }
        Unary need0 = (Unary)(uintptr_t)dlsym(module, "need0"), need1 = (Unary)(uintptr_t)dlsym(module, "need1");
        /* need<i>(x) = ext_fn(x + *data<i>) + 1, ext_fn(x) = 3x: ext_data is 41, held_table's first constant 1 */
        check(need0 && need0(1) == 127, "the host's module past its reach: its code reads its data and calls across");
        check(need1 && need1(1) == 7, "the host's module past its reach: its code reads its read-only data");
        dlclose(module);
    }
#endif
    if (!snx_link_elf_reach(inputs, 5, exports, 5, "far.so", mib / 2, NULL, &refused, error, sizeof error))
        snprintf(error, sizeof error, "linked");
    snprintf(what, sizeof what, "%s module whose halves are past its reach is refused with the distance: %s", name,
             error);
    check(strstr(error, machine == EM_X86_64 ? "need: relocation 2 (R_X86_64_PC32) out of range"
                                             : "need: relocation 275 (R_AARCH64_ADR_PREL_PG_HI21) out of range") &&
              strstr(error, " MiB from its target and reaches 0.5 MiB; the module's code is 2.0 MiB"),
          what);
    rc = 0;
done:
    free(file);
    free(cut.data), free(whole.data), free(refused.data);
    for (i = 0; i < 5; ++i) free(data[i]);
    if (folder) snx_remove_tree(folder);
    free(path);
    free(folder);
    return rc;
}

#if defined(__mips64) || defined(__s390x__)
/* ---- a module made, linked and run on a host whose objects only the AOT linker takes (code_loader.h), of the native
   back end's descriptor functions (native_objects.c): MIPS64's and s390x's ---- */
#if defined(__mips64)
#define HOST_NAME "MIPS64"
#else
#define HOST_NAME "s390x"
#endif

/* a dynamic tag's value in a linked module, and whether it has the tag */
static int dynamic_tag(const unsigned char* module, int64_t tag, uint64_t* value) {
    const Elf64_Ehdr* eh = (const Elf64_Ehdr*)(const void*)module;
    const Elf64_Shdr* sh = (const Elf64_Shdr*)(const void*)(module + eh->e_shoff);
    for (size_t i = 0; i < eh->e_shnum; ++i)
        if (sh[i].sh_type == SHT_DYNAMIC) {
            const Elf64_Dyn* d = (const Elf64_Dyn*)(const void*)(module + sh[i].sh_offset);
            for (size_t k = 0; k < sh[i].sh_size / sizeof(Elf64_Dyn) && d[k].d_tag != DT_NULL; ++k)
                if (d[k].d_tag == tag) {
                    *value = d[k].d_un.d_val;
                    return 1;
                }
        }
    return 0;
}
/* the module's section of a name; NULL for none */
static const Elf64_Shdr* section_named(const unsigned char* module, const char* name) {
    const Elf64_Ehdr* eh = (const Elf64_Ehdr*)(const void*)module;
    const Elf64_Shdr* sh = (const Elf64_Shdr*)(const void*)(module + eh->e_shoff);
    const char* names = (const char*)module + sh[eh->e_shstrndx].sh_offset;
    for (size_t i = 0; i < eh->e_shnum; ++i)
        if (!strcmp(names + sh[i].sh_name, name)) return &sh[i];
    return NULL;
}
/* The module the three objects link into, loaded with dlopen as library.c's load_image does: its code runs (the
   address of a datum by a literal, tail calls of a symbol and through a pointer), and its header and dynamic section
   are what the system's loader takes. MIPS64: the objects' e_flags, the GOT glibc's MIPS loader relocates itself
   (DT_PLTGOT and DT_MIPS_LOCAL_GOTNO its slots, no dynamic symbol with a slot), and its only dynamic relocations
   REL32 with 64, without DT_RELACOUNT, which glibc's MIPS loader would skip. s390x: every dynamic relocation
   R_390_RELATIVE, and counted */
static int host_module(void) {
    typedef int64_t (*Unary)(int64_t);
    char error[1024];
    const char* exports[] = {"caller", "tail_direct", "tail_pointer", "third", "ext_data"};
    const SnxNativeDesc* d = snx_native_desc();
    unsigned char* data[3];
    size_t size[3], relatives = 0, others = 0, none = 0;
    NobjSite ignored[16];
    unsigned machine = 0, flags = 0;
    int big = 0;
    uint64_t count = 0;
    if (!d) return snx_error(HOST_NAME ": no native back end's descriptor");
    for (int i = 0; i < 3; ++i)
        if (nobj_desc(d->name, i, ignored, 16, &none, &machine, &flags, &big, &data[i], &size[i], error, sizeof error))
            return snx_error("%s", error);
    SnxLinkInput inputs[3] = {
        {data[0], size[0], "caller"}, {data[1], size[1], "definitions"}, {data[2], size[2], "table"}};
    SnxLinkOutput linked;
    if (snx_link(inputs, 3, exports, sizeof exports / sizeof *exports, "caller.so", &linked, error, sizeof(error)))
        return snx_error(HOST_NAME " link: %s", error);
    const Elf64_Ehdr* eh = (const Elf64_Ehdr*)(const void*)linked.data;
    const Elf64_Shdr *got_section = section_named(linked.data, ".got"), *dynsym = section_named(linked.data, ".dynsym"),
                     *rela = section_named(linked.data, ".rela.dyn");
    dynamic_relocations(machine, linked.data, &relatives, &others);
#if defined(__mips64)
    uint64_t got = 0, local = 0, gotsym = 0, symtabno = 0;
    check(eh->e_machine == EM_MIPS && eh->e_type == ET_DYN && eh->e_flags == flags,
          "MIPS64 module header, the objects' e_flags");
    check(got_section && dynsym && rela && dynamic_tag(linked.data, DT_PLTGOT, &got) && got == got_section->sh_addr &&
              dynamic_tag(linked.data, 0x7000000a, &local) && local == got_section->sh_size / 8 &&
              dynamic_tag(linked.data, 0x70000013, &gotsym) && dynamic_tag(linked.data, 0x70000011, &symtabno) &&
              gotsym == symtabno && symtabno == dynsym->sh_size / sizeof(Elf64_Sym) &&
              !dynamic_tag(linked.data, 0x6ffffff9, &count),
          "MIPS64 module's GOT tags: every slot local, no DT_RELACOUNT");
    check(relatives == 2 && !others,
          "MIPS64 module's dynamic relocations, caller_slot's and ext_pointer's REL32 with 64");
#else
    const Elf64_Shdr* hash = section_named(linked.data, ".hash");
    check(eh->e_machine == EM_S390 && eh->e_type == ET_DYN && eh->e_flags == flags && dynsym && hash &&
              hash->sh_entsize == 8 && hash->sh_size == 8 * (2 + 5 + dynsym->sh_size / sizeof(Elf64_Sym)),
          "s390x module header, and its .hash of 64-bit words (glibc's Elf_Symndx there)");
    (void)got_section;
    check(rela && relatives >= 2 && !others && dynamic_tag(linked.data, 0x6ffffff9, &count) && count == relatives,
          "s390x module's dynamic relocations, every one R_390_RELATIVE and counted");
#endif
    /* loaded and run by the system's loader, as library.c's load_image does */
    char path[4096];
    const char* tmp = getenv("TMPDIR");
    snprintf(path, sizeof path, "%s/snx-host-module-XXXXXX", tmp && *tmp ? tmp : "/tmp");
    int fd = mkstemp(path);
    if (fd < 0 || write(fd, linked.data, linked.size) != (ssize_t)linked.size)
        return snx_error("%s: cannot write", path);
    close(fd);
    void* module = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    unlink(path);
    if (!module) return snx_error(HOST_NAME " module: dlopen: %s", dlerror());
    Unary direct = (Unary)(uintptr_t)dlsym(module, "tail_direct");
    Unary through = (Unary)(uintptr_t)dlsym(module, "tail_pointer");
    const int64_t* (*caller)(void) = (const int64_t* (*)(void))(uintptr_t)dlsym(module, "caller");
    const int64_t* (*third)(void) = (const int64_t* (*)(void))(uintptr_t)dlsym(module, "third");
    const int64_t* ext_data = (const int64_t*)dlsym(module, "ext_data");
    check(caller && ext_data && caller() == ext_data && *ext_data == 41,
          HOST_NAME " module's literal: caller returns &ext_data");
    check(direct && direct(5) == 15, HOST_NAME " module's tail call of ext_fn");
    check(through && through(7) == 21, HOST_NAME " module's tail call through ext_pointer");
    check(third && third()[2] == 7, HOST_NAME " module's literal of the object of data: third returns &ext_table");
    dlclose(module);
    free(linked.data);
    for (int i = 0; i < 3; ++i) free(data[i]);
    return 0;
}
#endif
#endif

/* An object no compiler wrote (a cached one a disk damaged): a section whose offset plus its size wraps past 2^64 to
   inside the file, a symbol in a section the object has not, a section header table whose offset wraps, a string
   table a symbol table links whose range passes the file, and a symbol's name past that table or not ended in it, are
   refused by snx_elf_parse, which every reader of its
   sections and of its symbols' addresses then relies on. The object is a null section, a symbol table of two symbols
   and its string table */
static void malformed_objects(void) {
    struct {
        Elf64_Ehdr header;
        Elf64_Shdr sections[3];
        Elf64_Sym symbols[2];
        char strings[8];
    } image, whole = {0};
    SnxLinkInput input = {(const unsigned char*)&image, sizeof(image), "malformed.o"};
    SnxElfObject o;
    char error[256];
    memcpy(whole.header.e_ident, ELFMAG, SELFMAG);
    whole.header.e_ident[EI_CLASS] = ELFCLASS64, whole.header.e_ident[EI_DATA] = snx_elf_host_data();
    whole.header.e_type = ET_REL, whole.header.e_machine = EM_AARCH64;
    whole.header.e_shentsize = sizeof(Elf64_Shdr), whole.header.e_shnum = 3;
    whole.header.e_shoff = offsetof(typeof(whole), sections);
    whole.sections[1] = (Elf64_Shdr){.sh_type = SHT_SYMTAB,
                                     .sh_offset = offsetof(typeof(whole), symbols),
                                     .sh_size = sizeof(whole.symbols),
                                     .sh_link = 2};
    whole.sections[2] = (Elf64_Shdr){
        .sh_type = SHT_STRTAB, .sh_offset = offsetof(typeof(whole), strings), .sh_size = sizeof(whole.strings)};
    whole.symbols[1] = (Elf64_Sym){.st_info = ELF64_ST_INFO(STB_LOCAL, STT_OBJECT), .st_shndx = 2};
    for (unsigned kind = 0; kind < 8; ++kind) {
        static const char* const names[] = {"a whole object",
                                            "a section that wraps past 2^64",
                                            "a symbol in section 8 of 3",
                                            "a local common symbol",
                                            "a section header table that wraps past 2^64",
                                            "a linked string table whose range passes the file",
                                            "a symbol's name past its string table",
                                            "a symbol's name not ended in its string table"};
        static const char* const wants[] = {"",
                                            "truncated section",
                                            "symbol 1 is in section 8 of 3",
                                            "symbol 1 is in section 65522 of 3",
                                            "not an x86-64",
                                            "truncated section",
                                            "symbol 1's name at 8 passes its 8-byte string table",
                                            "symbol 1's name at 1 passes its 8-byte string table"};
        unsigned machine = 0, abi = 0;
        int rc;
        image = whole;
        if (kind == 1) image.sections[2].sh_offset = UINT64_MAX - 0xFF, image.sections[2].sh_size = 0x100;
        if (kind == 2) image.symbols[1].st_shndx = 8;
        if (kind == 3) image.symbols[1].st_shndx = SHN_COMMON;
        if (kind == 4) image.header.e_shoff = UINT64_MAX - 0x40;
        /* its own check skips a section that holds no bytes, so only the symbol table's check of its names can see it */
        if (kind == 5) image.sections[2].sh_type = SHT_NOBITS, image.sections[2].sh_size = UINT64_MAX;
        if (kind == 6) image.symbols[1].st_name = 8;
        if (kind == 7) memset(image.strings + 1, 'a', sizeof(image.strings) - 1), image.symbols[1].st_name = 1;
        error[0] = 0;
        rc = snx_elf_parse(&o, &input, &machine, &abi, error, sizeof(error));
        if ((rc != 0) != (kind != 0) || !strstr(error, wants[kind])) {
            printf("FAIL: %s: rc %d, \"%s\" (want \"%s\")\n", names[kind], rc, error, wants[kind]);
            ++failures;
        }
        snx_elf_free(&o);
    }
}

/* an object of another ABI than the first's: its e_flags and the first object's, as the link compares them (a MIPS
   object's without NOREORDER), and PowerPC64's ELF version */
static void other_abi(void) {
    static const struct {
        unsigned machine, first, flags;
        const char* want;
    } cases[] = {
        {EM_RISCV, 0x5, 0x1,
         "rv.o: another ABI's object (e_flags 0x1, where the first object's are 0x5: the float ABI"},
        {EM_LOONGARCH, 0x43, 0x41, "rv.o: another ABI's object (e_flags 0x41, where the first object's are 0x43"},
        {EM_MIPS, 0x80000007, 0x80000407,
         "rv.o: another ABI's object (e_flags 0x80000406, where the first object's are 0x80000006: the ISA"},
        {EM_PPC64, SNX_ELF_PPC_ELFV2, 1, "rv.o: another ABI's object (ELFv1, where the first object is ELFv2)"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        Elf64_Ehdr header = {0};
        SnxLinkInput input = {(const unsigned char*)&header, sizeof header, "rv.o"};
        SnxElfObject o;
        char error[256] = "";
        unsigned machine = cases[i].machine;
        unsigned abi = cases[i].machine == EM_MIPS ? cases[i].first & ~SNX_EF_MIPS_NOREORDER : cases[i].first;
        memcpy(header.e_ident, ELFMAG, SELFMAG);
        header.e_ident[EI_CLASS] = ELFCLASS64, header.e_ident[EI_DATA] = snx_elf_host_data();
        header.e_type = ET_REL, header.e_machine = (uint16_t)cases[i].machine, header.e_flags = cases[i].flags;
        header.e_shentsize = sizeof(Elf64_Shdr);
        if (snx_elf_parse(&o, &input, &machine, &abi, error, sizeof error) == 0 || !strstr(error, cases[i].want)) {
            printf("FAIL: another ABI's object of machine %u: \"%s\", not \"%s\"\n", cases[i].machine, error,
                   cases[i].want);
            ++failures;
        }
    }
}

int main(void) {
    malformed_objects();
    other_abi();
    data_relocations();
    instruction_relocations();
    veneers();
    ppc_relocations();
    riscv_relocations();
    loongarch_relocations();
    mips_relocations();
    s390x_relocations();
    need_too_large();
    if (native_objects()) ++failures;
#ifndef __APPLE__ /* AOT modules, which macOS doesn't link as ELF (link_elf.c) */
    if (other_objects("riscv64", "RISC-V") || other_objects("loongarch64", "LoongArch") ||
        other_objects("ppc64le", "PowerPC64 little-endian") || other_objects("mips64el", "MIPS64 little-endian") ||
        other_objects("ppc64", "PowerPC64") || other_objects("mips64", "MIPS64") || other_objects("s390x", "s390x"))
        ++failures;
    if (far_data(EM_X86_64, "x86-64") || far_data(EM_AARCH64, "AArch64")) ++failures;
#if defined(__mips64) || defined(__s390x__)
    if (host_module()) ++failures;
#endif
#endif
    if (failures) {
        printf("%d failures\n", failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
