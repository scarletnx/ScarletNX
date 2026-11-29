/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* ELF: x86-64, AArch64, PowerPC64, RISC-V, LoongArch, MIPS64 or s390x ET_REL objects into an ET_DYN shared object for
   Linux, FreeBSD and Android.
   Layout: [R: headers, .hash .dynsym .dynstr .rela.dyn, read-only data] [RX: .text] [RW: .data .got .dynamic, .bss].
   An x86-64 or AArch64 module larger than its code's PC-relative references reach (2 and 4 GiB) has the data in the
   middle of the code instead, half the code away at most: [R: headers...] [RX: the text's first half, x86-64's hub]
   [R: read-only data] [RW: .data .got .dynamic, .bss] [RX: the text's second half]. The hub is x86-64's veneers, one
   place for the module: a jump for each function called from another object, which a call out of reach goes through.
   Every symbol must be defined by one of the objects; the only dynamic relocations are R_*_RELATIVE, for absolute
   addresses in writable data and for GOT slots. The objects are read and relocated by elf_object.c, as the JIT loader
   (code_loader.c) reads and relocates them; the layout, the dynamic sections, the veneer islands and PowerPC64's TOC
   are the module's own. The objects are in the host's byte order, as the module is linked where it runs: a big-endian
   PowerPC64 module is linked on a big-endian host. PowerPC64 comes in both of its ABIs, as the objects' e_flags say:
   ELFv2 and ELFv1, whose function symbols name .opd descriptors (snx_elf_ppc_entry). The module has one TOC, so a call
   never changes r2 and the nop after it stays one. A MIPS64 module has the ABI's GOT, which the dynamic loader
   relocates itself: two reserved slots, the GOT_PAGE pages, then the symbols' slots, every one local (its DT_MIPS_*
   tags), so only addresses in data take a dynamic relocation, R_MIPS_REL32 with R_MIPS_64. */
#include "common/cpu/recompiler/object/link_internal.h"
#include "common/cpu/recompiler/object/elf_hash.h"
#include "common/utilities/bits.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) || defined(__APPLE__)
/* Windows loads PE and Darwin Mach-O: neither has <elf.h>, and an ELF module would not load there */
int snx_link_elf(const SnxLinkInput* inputs, size_t count, const char* const* exports, size_t export_count,
                 const char* soname, SnxLinkOutput* output, char* error, size_t error_size) {
    (void)inputs;
    (void)count;
    (void)exports;
    (void)export_count;
    (void)soname;
    (void)output;
    snprintf(error, error_size, "ELF output is not supported on this host");
    return -1;
}
#else
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include "common/cpu/recompiler/object/elf_object.h"
#ifndef DT_RELACOUNT
#define DT_RELACOUNT 0x6ffffff9
#endif
#ifndef PT_GNU_STACK
#define PT_GNU_STACK 0x6474e551
#endif
/* MIPS's dynamic tags (the System V MIPS supplement), by number as not every <elf.h> has them, and got[1]'s top bit,
   which tells glibc the GOT reserves two slots, as GNU ld's do */
enum {
    SNX_DT_MIPS_RLD_VERSION = 0x70000001,
    SNX_DT_MIPS_FLAGS = 0x70000005,
    SNX_DT_MIPS_BASE_ADDRESS = 0x70000006,
    SNX_DT_MIPS_LOCAL_GOTNO = 0x7000000a,
    SNX_DT_MIPS_SYMTABNO = 0x70000011,
    SNX_DT_MIPS_GOTSYM = 0x70000013,
    SNX_RHF_NOTPOT = 2, /* DT_MIPS_FLAGS: the hash table's size need not be a power of two */
    SNX_MIPS_GOT_RESERVED = 2
};
#define SNX_MIPS_GNU_GOT1 ((uint64_t)1 << 63)
/* Below this much code (snx_elf_text_size) every PowerPC64 bl reaches its target (32 MiB), and no object gets veneers;
   AArch64's is SNX_ELF_VENEER_TEXT, which the JIT loader shares */
#define PPC_VENEER_TEXT ((uint64_t)30 << 20)

typedef struct {
    SnxElfObject* objs;
    size_t nobjs;
    SnxLinkNames globals;       /* name -> (object << 32 | symbol index) */
    SnxLinkNames got;           /* "object:symbol" of a symbol's definition -> GOT slot */
    SnxLinkNames veneer;        /* "caller:object:symbol" -> the caller's veneer to that definition */
    /* MIPS64's GOT_PAGE slots: "object:symbol:addend" of each S + A one takes, and each page's slot, once laid out */
    SnxLinkNames page_keys, pages;
    unsigned machine, relative; /* EM_X86_64, EM_AARCH64, EM_PPC64, EM_RISCV, EM_LOONGARCH, EM_MIPS or EM_S390, and
                                   its R_*_RELATIVE */
    unsigned abi;               /* PowerPC64's (snx_elf_ppc_abi), RISC-V's, LoongArch's and MIPS64's e_flags, 0
                                   elsewhere */
    uint64_t page;              /* segment alignment: AArch64 kernels may use 16 or 64 KiB pages, PowerPC64's 64 */
    uint64_t toc;               /* PowerPC64: .TOC., the base its TOC16 relocations count from */
    uint64_t gp;                /* MIPS64: the GOT's address plus SNX_ELF_MIPS_GP_OFFSET, which its code counts from */
    uint64_t kind_size[SNX_ELF_KINDS], kind_align[SNX_ELF_KINDS], kind_address[SNX_ELF_KINDS];
    uint64_t reach; /* a test's for the references near_reach is of (snx_link_elf_reach), 0 for the machine's own */
    /* A module larger than those references reach has its data in the middle of its code, where half the code is the
       furthest any of it is from them: the text from position text_cut on sits text_gap bytes further on, past the
       hub, the read-only data, the data, the GOT, .dynamic and the BSS. text_gap 0: the text whole, the data after */
    uint64_t text_cut, text_gap;
    /* x86-64's, in such a module: the address of the jumps at the cut, in reach of all the code and reaching all of
       it, which a call too far from its target goes through (one for each target, hub_key's in veneer) */
    uint64_t hub;
    size_t hub_count;
    uint64_t got_address;
    size_t got_count, relative_count;
    /* MIPS64: the GOT's slots before the symbols' (the reserved two and room for every GOT_PAGE's page, as many as
       page_keys has), and the pages given a slot so far */
    size_t got_first, page_count;
    char* error;
    size_t error_size;
} Link;

static int fail(Link* l, const char* format, const char* a, const char* b) {
    return snx_link_fail(l->error, l->error_size, format, a, b);
}

/* a reference that reaches near_reach from its place: x86-64's 32-bit ones (PC32 to data, PLT32 a call), AArch64's
   ADRP: what the code the back ends make reads its module's data by */
static int near_reference(unsigned machine, unsigned type) {
    if (machine == EM_X86_64) return type == R_X86_64_PC32 || type == R_X86_64_PLT32;
    return machine == EM_AARCH64 && (type == SNX_A64_ADR_PREL_PG_HI21 || type == SNX_A64_ADR_PREL_PG_HI21_NC);
}
/* how far: 2 GiB on x86-64 and 4 on AArch64, less the 64 KiB a page and an addend may add; or the test's. 0 on the
   other machines, whose modules keep the text whole */
static uint64_t near_reach(const Link* l) {
    if (l->reach) return l->reach;
    if (l->machine == EM_X86_64) return ((uint64_t)1 << 31) - 0x10000;
    return l->machine == EM_AARCH64 ? ((uint64_t)1 << 32) - 0x10000 : 0;
}
/* place reaches target: always but under a test's reach, which a machine's own field enforces by itself */
static int reaches(const Link* l, uint64_t target, uint64_t place) {
    return !l->reach || (target > place ? target - place : place - target) <= l->reach;
}
/* the address of the text's byte at position */
static uint64_t text_at(const Link* l, uint64_t position) {
    return l->kind_address[SNX_ELF_TEXT] + position + (l->text_gap && position >= l->text_cut ? l->text_gap : 0);
}
/* of two ends inside a text of size bytes, cut (0: none yet) and at, the nearer to its half */
static uint64_t nearer_half(uint64_t cut, uint64_t at, uint64_t size) {
    const uint64_t half = size / 2;
    if (!at || at >= size) return cut;
    return !cut || (at > half ? at - half : half - at) < (cut > half ? cut - half : half - cut) ? at : cut;
}
/* Where the text is cut for the data to sit in its middle: of the ends of its objects (each one's island with it),
   or of its sections where they are ordered one by one (text; no object has an island then), the nearest to half of
   its bytes. 0 when no such end is inside it: one object's code alone */
static uint64_t text_half(const Link* l, const SnxElfPlace* text) {
    const uint64_t size = l->kind_size[SNX_ELF_TEXT];
    uint64_t cut = 0;
    for (size_t i = 0; i < l->nobjs; ++i) {
        const SnxElfObject* o = &l->objs[i];
        uint64_t end = o->veneers ? o->island + o->veneers * (uint64_t)(l->machine == EM_PPC64 ? SNX_ELF_PPC_VENEER_SIZE
                                                                                               : SNX_ELF_VENEER_SIZE)
                                  : 0;
        for (size_t j = 0; j < o->eh->e_shnum; ++j) {
            if (o->kind[j] != SNX_ELF_TEXT) continue;
            const uint64_t at = o->position[j] + o->sh[j].sh_size;
            if (text)
                cut = nearer_half(cut, at, size);
            else if (at > end)
                end = at;
        }
        if (!text) cut = nearer_half(cut, end, size);
    }
    return cut;
}

/* The defining object and symbol of object o's symbol index; *undefined_weak for an unresolved weak reference */
static int definition(Link* l, size_t object, size_t index, size_t* def_object, size_t* def_index,
                      int* undefined_weak) {
    const SnxElfObject* o = &l->objs[object];
    *undefined_weak = 0;
    int found = snx_elf_definition(l->objs, &l->globals, object, index, def_object, def_index, l->error, l->error_size);
    if (found != SNX_ELF_ELSEWHERE) return found;
    const Elf64_Sym* s = &o->syms[index];
    if (ELF64_ST_BIND(s->st_info) == STB_WEAK) {
        *undefined_weak = 1;
        return 0;
    }
    if (!strcmp(snx_elf_symbol_name(o, s), "_GLOBAL_OFFSET_TABLE_") || !strcmp(snx_elf_symbol_name(o, s), ".TOC.")) {
        *def_object = (size_t)-1;
        return 0;
    }
    return fail(l, "undefined symbol %s (referenced by %s)", snx_elf_symbol_name(o, s), o->input->name);
}

/* the address of a symbol's GOT slot, index in l->got */
static uint64_t got_slot(const Link* l, size_t index) { return l->got_address + 8 * (uint64_t)(l->got_first + index); }

/* final address of a definition; 0 for an absolute symbol's value. Object -1 is the linker's own symbol: the GOT, or
   PowerPC64's .TOC. */
static uint64_t symbol_address(Link* l, size_t object, size_t index, int* absolute) {
    *absolute = 0;
    if (object == (size_t)-1) return l->machine == EM_PPC64 ? l->toc : l->got_address;
    return snx_elf_symbol_address(l->objs, object, index, absolute);
}

/* A RISC-V low half's value, the displacement of the HI20 relocation it completes: in the same relocations r (n of
   them, of section s), at the place of the low half's label, the AUIPC. 0, or -1 with the reason */
static int riscv_hi20_value(Link* l, size_t object, const Elf64_Shdr* s, const Elf64_Rela* r, size_t n,
                            const Elf64_Rela* lo, uint64_t* value) {
    const SnxElfObject* o = &l->objs[object];
    size_t index = snx_elf_symbol(l->machine, lo->r_info), def_object = 0, def_index = 0, found = 0;
    int weak = 0, absolute;
    if (index >= o->nsyms || o->syms[index].st_shndx != s->sh_info)
        return fail(l, "%s: a RISC-V low half whose AUIPC is not in its section%s", o->input->name, "");
    long hi = snx_elf_riscv_hi20(r, n, o->syms[index].st_value);
    if (hi < 0) return fail(l, "%s: a RISC-V low half without its HI20 relocation%s", o->input->name, "");
    uint64_t P = o->address[s->sh_info] + r[hi].r_offset;
    if (definition(l, object, snx_elf_symbol(l->machine, r[hi].r_info), &def_object, &def_index, &weak)) return -1;
    if (snx_elf_type(l->machine, r[hi].r_info) == SNX_RV_GOT_HI20) {
        char key[72];
        snx_link_got_key(key, def_object, def_index);
        snx_link_find(&l->got, key, &found);
        *value = got_slot(l, found) + (uint64_t)r[hi].r_addend - P;
    } else
        *value = (weak ? 0 : symbol_address(l, def_object, def_index, &absolute)) + (uint64_t)r[hi].r_addend - P;
    return 0;
}

/* PowerPC64's R_PPC64_TOC, which writes the TOC's address whatever its symbol */
static int toc_relocation(const Link* l, unsigned type) { return l->machine == EM_PPC64 && type == SNX_PPC_TOC; }
/* A relocation that takes no symbol: index 0 (S is 0, and the value absolute), a NONE, and R_PPC64_TOC */
static int symbolless(const Link* l, const Elf64_Rela* r) {
    unsigned type = snx_elf_type(l->machine, r->r_info);
    return !snx_elf_symbol(l->machine, r->r_info) || !type || toc_relocation(l, type);
}
/* a MIPS64 GOT_PAGE's key in page_keys: its definition (object -1 for none) and addend, each a slot at most */
static void page_key(char* key, size_t object, size_t index, int64_t addend) {
    sprintf(key, "%zu:%zu:%lld", object, index, (long long)addend);
}

/* first pass over relocations: GOT slots, the R_*_RELATIVE count and the veneers each object may need: one per
   AArch64 branch to another object's definition (PowerPC64: any call), once the code is large enough that it may be
   out of reach. x86-64 modules need none, their rel32 calls reaching across the 2 GiB a module may span. MIPS64's GOT
   slots take no dynamic relocation, as the loader relocates its GOT itself, and its GOT_PAGE pages are counted by
   what they may take, as their addresses aren't known yet */
static int scan_relocations(Link* l) {
    size_t def_object, def_index, slot;
    uint64_t text = snx_elf_text_size(l->objs, l->nobjs);
    int weak, far = (l->machine == EM_AARCH64 && text >= SNX_ELF_VENEER_TEXT) ||
                    (l->machine == EM_PPC64 && text >= PPC_VENEER_TEXT);
    char key[72];
    for (size_t i = 0; i < l->nobjs; ++i) {
        SnxElfObject* o = &l->objs[i];
        for (size_t j = 0; j < o->eh->e_shnum; ++j) {
            const Elf64_Shdr* s = &o->sh[j];
            if (s->sh_type == SHT_REL) return fail(l, "%s: REL relocations are not supported%s", o->input->name, "");
            if (s->sh_type != SHT_RELA || s->sh_info >= o->eh->e_shnum || o->kind[s->sh_info] < 0) continue;
            const Elf64_Rela* r = (const Elf64_Rela*)(o->input->data + s->sh_offset);
            size_t n = s->sh_size / sizeof(Elf64_Rela);
            for (size_t k = 0; k < n; ++k) {
                unsigned type = snx_elf_type(l->machine, r[k].r_info);
                if (symbolless(l, &r[k])) {
                    def_object = (size_t)-1;
                    weak = !toc_relocation(l, type); /* nothing to rebase */
                } else if (definition(l, i, snx_elf_symbol(l->machine, r[k].r_info), &def_object, &def_index, &weak))
                    return -1;
                if (snx_elf_got_relocation(l->machine, type)) {
                    if (weak) return fail(l, "%s: GOT reference to an undefined weak symbol%s", o->input->name, "");
                    snx_link_got_key(key, def_object, def_index);
                    if (!snx_link_find(&l->got, key, &slot)) {
                        snx_link_insert(&l->got, key, l->got_count++);
                        l->relative_count += l->machine != EM_MIPS;
                    }
                } else if (snx_elf_mips_page_relocation(l->machine, type)) {
                    page_key(key, def_object, def_index, r[k].r_addend);
                    if (!snx_link_find(&l->page_keys, key, &slot)) snx_link_insert(&l->page_keys, key, l->got_first++);
                } else if (far && snx_elf_call_relocation(l->machine, type) && !weak &&
                           (def_object != i || l->machine == EM_PPC64) && def_object != (size_t)-1) {
                    snx_link_veneer_key(key, i, def_object, def_index, r[k].r_addend);
                    if (!snx_link_find(&l->veneer, key, &slot)) snx_link_insert(&l->veneer, key, o->veneers++);
                } else if (snx_elf_absolute_relocation(l->machine, type) && !weak) {
                    if (o->kind[s->sh_info] != SNX_ELF_DATA)
                        return fail(l, "%s: absolute address in read-only section %s", o->input->name,
                                    snx_elf_section_name(o, s->sh_info));
                    ++l->relative_count;
                }
            }
        }
    }
    return 0;
}

/* bytes of an x86-64 hub jump: jmp rel32 and three int3 */
#define HUB_JUMP          8
/* a hub jump's key: its target, a definition and the call's addend */
static void hub_key(char* key, size_t size, size_t object, size_t index, int64_t addend) {
    snprintf(key, size, "h%zu:%zu:%lld", object, index, (long long)addend);
}
/* x86-64, the text cut: a hub jump for every function called from another object, any of which may be the call out
   of reach once the addresses are known */
static int hub_scan(Link* l) {
    size_t def_object, def_index, slot;
    int weak;
    char key[72];
    for (size_t i = 0; i < l->nobjs; ++i) {
        const SnxElfObject* o = &l->objs[i];
        for (size_t j = 0; j < o->eh->e_shnum; ++j) {
            const Elf64_Shdr* s = &o->sh[j];
            if (s->sh_type != SHT_RELA || s->sh_info >= o->eh->e_shnum || o->kind[s->sh_info] < 0) continue;
            const Elf64_Rela* r = (const Elf64_Rela*)(o->input->data + s->sh_offset);
            size_t n = s->sh_size / sizeof(Elf64_Rela);
            for (size_t k = 0; k < n; ++k) {
                if (snx_elf_type(l->machine, r[k].r_info) != R_X86_64_PLT32 || symbolless(l, &r[k])) continue;
                if (definition(l, i, snx_elf_symbol(l->machine, r[k].r_info), &def_object, &def_index, &weak))
                    return -1;
                if (weak || def_object == i) continue;
                hub_key(key, sizeof key, def_object, def_index, r[k].r_addend);
                if (!snx_link_find(&l->veneer, key, &slot)) snx_link_insert(&l->veneer, key, l->hub_count++);
            }
        }
    }
    return 0;
}

/* a .hash word, of size bytes in the host's order: 8 on s390x, whose loaders read its words as 64-bit (glibc's
   Elf_Symndx), 4 elsewhere */
static void hash_word(unsigned char* p, size_t size, uint64_t value) {
    uint32_t word = (uint32_t)value;
    if (size == 8)
        memcpy(p, &value, 8);
    else
        memcpy(p, &word, 4);
}

/* a hot section (SNX_LINK_HOT_TEXT) and its rank */
typedef struct {
    unsigned long long rank;
    SnxElfPlace place;
} Ranked;
static int by_rank(const void* a, const void* b) {
    const Ranked* x = (const Ranked*)a;
    const Ranked* y = (const Ranked*)b;
    if (x->rank != y->rank) return x->rank < y->rank ? -1 : 1;
    if (x->place.object != y->place.object) return x->place.object < y->place.object ? -1 : 1;
    return (x->place.section > y->place.section) - (x->place.section < y->place.section);
}

/* the code's order for snx_elf_layout: the hot sections by their ranks, then the others in object and section order.
   *order stays NULL (object order) without hot sections, or when an object has veneers. 0, or -1 */
static int text_order(Link* l, SnxElfPlace** order) {
    size_t hot = 0, total = 0, n = 0, prefix = strlen(SNX_LINK_HOT_TEXT);
    Ranked* ranked;
    *order = NULL;
    for (size_t i = 0; i < l->nobjs; ++i) {
        const SnxElfObject* o = &l->objs[i];
        if (o->veneers) return 0;
        for (size_t j = 0; j < o->eh->e_shnum; ++j)
            if (o->kind[j] == SNX_ELF_TEXT) {
                ++total;
                hot += !strncmp(snx_elf_section_name(o, j), SNX_LINK_HOT_TEXT, prefix);
            }
    }
    if (!hot) return 0;
    ranked = (Ranked*)malloc(hot * sizeof(*ranked));
    *order = (SnxElfPlace*)malloc(total * sizeof(**order));
    if (!ranked || !*order) {
        free(ranked);
        return fail(l, "out of memory%s%s", "", "");
    }
    for (size_t i = 0; i < l->nobjs; ++i)
        for (size_t j = 0; j < l->objs[i].eh->e_shnum; ++j) {
            const char* name = snx_elf_section_name(&l->objs[i], j);
            if (l->objs[i].kind[j] != SNX_ELF_TEXT || strncmp(name, SNX_LINK_HOT_TEXT, prefix)) continue;
            ranked[n].rank = strtoull(name + prefix, NULL, 10);
            ranked[n].place.object = i;
            ranked[n++].place.section = j;
        }
    qsort(ranked, hot, sizeof(*ranked), by_rank);
    for (n = 0; n < hot; ++n) (*order)[n] = ranked[n].place;
    free(ranked);
    for (size_t i = 0; i < l->nobjs; ++i)
        for (size_t j = 0; j < l->objs[i].eh->e_shnum; ++j)
            if (l->objs[i].kind[j] == SNX_ELF_TEXT &&
                strncmp(snx_elf_section_name(&l->objs[i], j), SNX_LINK_HOT_TEXT, prefix)) {
                (*order)[n].object = i;
                (*order)[n++].section = j;
            }
    return 0;
}

/* the output's section headers, for tools: debuggers and objdump find the code and the symbols */
enum {
    S_NULL,
    S_HASH,
    S_DYNSYM,
    S_DYNSTR,
    S_RELA,
    S_RODATA,
    S_TEXT,
    S_DATA,
    S_GOT,
    S_DYNAMIC,
    S_BSS,
    S_SYMTAB,
    S_STRTAB,
    S_SHSTRTAB,
    S_TEXT2, /* the text past the data, of a module with its data in the middle: the last, and there only then */
    S_COUNT
};
static const char* const section_names[S_COUNT] = {"",        ".hash",   ".dynsym", ".dynstr",   ".rela.dyn",
                                                   ".rodata", ".text",   ".data",   ".got",      ".dynamic",
                                                   ".bss",    ".symtab", ".strtab", ".shstrtab", ".text.2"};
static const int kind_section[SNX_ELF_KINDS] = {S_RODATA, S_TEXT, S_DATA, S_BSS};

/* Where a module goes when it is not made in memory (snx_link_elf_to_file): its file, the inputs whose bytes are the
   linker's to write into, and what is told of each one it is done with */
typedef struct {
    int fd;
    const unsigned char* owned;
    void (*release)(void* arg, size_t index);
    void* arg;
} Sink;

/* size bytes at offset of the sink's file: 0, or -1 with why in error */
static int sink_put(const Sink* sink, const void* data, uint64_t size, uint64_t offset, char* error,
                    size_t error_size) {
    const unsigned char* p = (const unsigned char*)data;
    while (size) {
        ssize_t n = pwrite(sink->fd, p, size, (off_t)offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            snprintf(error, error_size, "cannot write %llu bytes of the module at %llu: %s", (unsigned long long)size,
                     (unsigned long long)offset, n ? strerror(errno) : "nothing was written");
            return -1;
        }
        p += n, size -= (uint64_t)n, offset += (uint64_t)n;
    }
    return 0;
}

/* The module's byte at offset, from the GOT on: in the module, or for a file in the part of it that is kept apart
   (mid, which starts at got_off) */
static unsigned char* got_at(const SnxLinkBuffer* out, const SnxLinkBuffer* mid, uint64_t got_off, uint64_t offset) {
    return mid->data ? mid->data + (offset - got_off) : out->data + offset;
}

/* the section of an address of the text: its second part's past the cut */
static int text_section(const Link* l, uint64_t address) {
    return l->text_gap && address >= text_at(l, l->text_cut) ? S_TEXT2 : S_TEXT;
}
/* object i's named functions and objects into the module's .symtab, as local symbols */
static void object_symbols(Link* l, size_t i, SnxLinkBuffer* symtab, SnxLinkBuffer* strtab) {
    const SnxElfObject* o = &l->objs[i];
    for (size_t j = 1; j < o->nsyms; ++j) {
        const Elf64_Sym* src = &o->syms[j];
        int type = ELF64_ST_TYPE(src->st_info);
        Elf64_Sym s;
        size_t found;
        if ((type != STT_FUNC && type != STT_OBJECT) || src->st_shndx == SHN_UNDEF || src->st_shndx >= SHN_LORESERVE ||
            o->kind[src->st_shndx] < 0 || !o->strtab[src->st_name])
            continue;
        if (ELF64_ST_BIND(src->st_info) != STB_LOCAL &&
            snx_link_find(&l->globals, snx_elf_symbol_name(o, src), &found) && found != ((i << 32) | j))
            continue; /* an overridden weak definition */
        memset(&s, 0, sizeof(s));
        s.st_name =
            (uint32_t)snx_link_append(strtab, snx_elf_symbol_name(o, src), strlen(snx_elf_symbol_name(o, src)) + 1);
        s.st_info = ELF64_ST_INFO(STB_LOCAL, type);
        s.st_other = STV_DEFAULT;
        s.st_value = o->address[src->st_shndx] + src->st_value;
        s.st_shndx = (uint16_t)(o->kind[src->st_shndx] == SNX_ELF_TEXT ? text_section(l, s.st_value)
                                                                       : kind_section[o->kind[src->st_shndx]]);
        s.st_size = src->st_size;
        snx_link_append(symtab, &s, sizeof(s));
    }
}

/* The link, into memory (sink NULL: output's data and size) or into the sink's file (output's size alone): there each
   object's sections are relocated where they are, in the input where it is the linker's, written at their place in
   the file and the input given back, so the module is never in memory beside its objects */
static int link_elf(const SnxLinkInput* inputs, size_t count, const char* const* exports, size_t export_count,
                    const char* soname, uint64_t reach, SnxLinkOutput* output, const Sink* sink, char* error,
                    size_t error_size) {
    Link l = {.reach = reach};
    /* a file's parts that are made in memory: out its head, up to the read-only data; mid the GOT and .dynamic; trail
       what follows the data. The objects' sections, between them, are never here */
    SnxLinkBuffer mid = {0}, trail = {0};
    /* the object being relocated: where each of its sections' bytes are, which of them are copies made here, and
       its island's */
    unsigned char **base = NULL, *island = NULL, *hub = NULL; /* hub: a file's, held to its end */
    unsigned char* copied = NULL;
    size_t nbase = 0;
    Elf64_Sym** kept = NULL; /* the symbols of the objects given back already, which later ones still name */
    SnxLinkBuffer out = {0}, dynstr = {0}, strtab = {0}, symtab = {0}, rela = {0};
    Elf64_Shdr shdr[S_COUNT];
    Elf64_Phdr ph[7];
    size_t nph = 5; /* a cut text adds its second part's segment and, where there is any, the read-only data's */
    uint64_t hub_size = 0;
    Elf64_Ehdr eh;
    size_t nsyms = export_count + 1, ndyn = 0;
    int rc = -1;
    Elf64_Dyn dyn[16];
    char key[72];
    SnxElfPlace* text = NULL;
    (void)soname;
    *output = (SnxLinkOutput){0};
    l.error = error;
    l.error_size = error_size;
    l.nobjs = count;
    l.objs = (SnxElfObject*)calloc(count, sizeof(SnxElfObject));
    uint64_t* export_address = (uint64_t*)calloc(export_count + 1, sizeof(uint64_t));
    if (!l.objs || !export_address) goto done;
    for (size_t i = 0; i < count; ++i)
        if (snx_elf_parse(&l.objs[i], &inputs[i], &l.machine, &l.abi, error, error_size)) goto done;
    l.relative = snx_elf_relative_type(l.machine);
    l.page = l.machine == EM_X86_64 ? 0x1000 : 0x10000;
    if (snx_elf_collect_globals(l.objs, count, NULL, &l.globals, error, error_size) || scan_relocations(&l) ||
        text_order(&l, &text))
        goto done;
    if (l.machine == EM_MIPS) l.got_first += SNX_MIPS_GOT_RESERVED; /* after the GOT_PAGE count scan_relocations made */
    size_t got_slots = l.got_first + l.got_count;
    snx_elf_layout(l.objs, count, text, l.kind_size, l.kind_align);
    /* dynamic symbol names */
    snx_link_append(&dynstr, "", 1);
    for (size_t i = 0; i < export_count; ++i) snx_link_append(&dynstr, exports[i], strlen(exports[i]) + 1);
    uint64_t nbucket = export_count ? export_count : 1;
    /* addresses */
    size_t hw = l.machine == EM_S390 ? 8 : 4; /* hash_word's */
    uint64_t hash_off, dynsym_off, dynstr_off, rela_off, head_end, rodata_off, end_r, text_off, data_off, got_off;
    uint64_t dynamic_off, end_data, bss_off;
    for (;;) { /* once with the text whole, and again with it cut where that leaves data out of the code's reach */
        hash_off = snx_align_up(sizeof(Elf64_Ehdr) + nph * sizeof(Elf64_Phdr), 8);
        dynsym_off = snx_align_up(hash_off + hw * (2 + nbucket + nsyms), 8);
        dynstr_off = dynsym_off + nsyms * sizeof(Elf64_Sym);
        rela_off = snx_align_up(dynstr_off + dynstr.size, 8);
        head_end = rela_off + l.relative_count * sizeof(Elf64_Rela);
        if (!l.text_cut) { /* the read-only data with the head, then the text */
            rodata_off = snx_align_up(head_end, l.kind_align[SNX_ELF_RODATA]);
            end_r = rodata_off + l.kind_size[SNX_ELF_RODATA];
            text_off = snx_align_up(end_r, l.page);
            data_off =
                snx_align_up(snx_align_up(text_off + l.kind_size[SNX_ELF_TEXT], l.page), l.kind_align[SNX_ELF_DATA]);
        } else { /* the text's first part and the hub, then the read-only data, in pages of its own */
            text_off = snx_align_up(head_end, l.page);
            l.hub = snx_align_up(text_off + l.text_cut, 16);
            rodata_off = snx_align_up(snx_align_up(l.hub + hub_size, l.page), l.kind_align[SNX_ELF_RODATA]);
            end_r = rodata_off + l.kind_size[SNX_ELF_RODATA];
            data_off = snx_align_up(snx_align_up(end_r, l.page), l.kind_align[SNX_ELF_DATA]);
        }
        got_off = snx_align_up(data_off + l.kind_size[SNX_ELF_DATA], 8);
        dynamic_off = got_off + 8 * got_slots;
        end_data = dynamic_off + sizeof(dyn);
        bss_off = snx_align_up(end_data, l.kind_align[SNX_ELF_BSS]);
        if (l.text_cut) {
            /* the second part from the page past the BSS, as far into its page as it was */
            l.text_gap =
                snx_align_up(bss_off + l.kind_size[SNX_ELF_BSS], l.page) - ((text_off + l.text_cut) & ~(l.page - 1));
            break;
        }
        /* whole while the module's first loaded byte reaches its last: every reference in it reaches its target */
        if (!near_reach(&l) || bss_off + l.kind_size[SNX_ELF_BSS] - rodata_off <= near_reach(&l)) break;
        l.text_cut = text_half(&l, text);
        if (!l.text_cut) break; /* nowhere to cut: the reference out of reach is refused below, with its distance */
        nph = 6 + (l.kind_size[SNX_ELF_RODATA] != 0);
        if (l.machine == EM_X86_64 && hub_scan(&l)) goto done;
        hub_size = HUB_JUMP * (uint64_t)l.hub_count;
    }
    /* the end of the first part of the text, its hub with it, and of what the file holds of the loaded module, where
       the symbol table follows: a multiple of 8, as .dynamic's end is */
    const uint64_t text1_end = l.text_gap ? l.hub + hub_size : text_off + l.kind_size[SNX_ELF_TEXT];
    const uint64_t end_file =
        l.text_gap ? snx_align_up(text_off + l.kind_size[SNX_ELF_TEXT] + l.text_gap, 8) : end_data;
    const uint64_t head_size = l.text_gap ? head_end : rodata_off;
    l.kind_address[SNX_ELF_RODATA] = rodata_off;
    l.kind_address[SNX_ELF_TEXT] = text_off;
    l.kind_address[SNX_ELF_DATA] = data_off;
    l.kind_address[SNX_ELF_BSS] = bss_off;
    l.got_address = got_off;
    /* PowerPC64's TOC16 relocations reach 2 GiB either side of it in pairs (@ha, @l): the whole module */
    l.toc = data_off + 0x8000;
    l.gp = got_off + SNX_ELF_MIPS_GP_OFFSET;
    for (size_t i = 0; i < count; ++i)
        for (size_t j = 0; j < l.objs[i].eh->e_shnum; ++j)
            if (l.objs[i].kind[j] >= 0)
                l.objs[i].address[j] = l.objs[i].kind[j] == SNX_ELF_TEXT
                                           ? text_at(&l, l.objs[i].position[j])
                                           : l.kind_address[l.objs[i].kind[j]] + l.objs[i].position[j];
    if (sink) {
        kept = (Elf64_Sym**)calloc(count ? count : 1, sizeof *kept);
        if (!kept) {
            snprintf(error, error_size, "out of memory");
            goto done;
        }
        snx_link_reserve(&out, head_size);
        snx_link_reserve(&mid, end_data - got_off);
        if (hub_size && !(hub = (unsigned char*)malloc(hub_size))) {
            snprintf(error, error_size, "out of memory");
            goto done;
        }
    } else {
        snx_link_reserve(&out, end_file);
        hub = out.data + l.hub;
    }
    if (hub_size) memset(hub, 0xCC, hub_size); /* int3 where no jump is written */
    /* section contents */
    for (size_t i = 0; !sink && i < count; ++i) {
        SnxElfObject* o = &l.objs[i];
        for (size_t j = 0; j < o->eh->e_shnum; ++j)
            if (o->kind[j] >= 0 && o->kind[j] != SNX_ELF_BSS && o->sh[j].sh_size)
                memcpy(out.data + o->address[j], o->input->data + o->sh[j].sh_offset, o->sh[j].sh_size);
    }
    /* GOT slots: the address of their symbol, relocated by the loader: through a RELATIVE each, or on MIPS64 by the
       loader's own pass over the GOT, which adds the base to every local slot after the reserved two */
    for (size_t i = 0; i < l.got.capacity; ++i)
        if (l.got.keys[i]) {
            unsigned long object, index;
            int absolute;
            uint64_t slot = got_slot(&l, l.got.values[i]);
            Elf64_Rela r;
            sscanf(l.got.keys[i], "%lu:%lu", &object, &index);
            uint64_t value = symbol_address(&l, object, index, &absolute);
            if (l.machine == EM_MIPS) {
                memcpy(got_at(&out, &mid, got_off, slot), &value, 8);
                continue;
            }
            snx_st_le64(got_at(&out, &mid, got_off, slot), value);
            r.r_offset = slot;
            r.r_info = ELF64_R_INFO((Elf64_Xword)0, l.relative);
            r.r_addend = (int64_t)value;
            snx_link_append(&rela, &r, sizeof(r));
        }
    if (l.machine == EM_MIPS) {
        uint64_t gnu = SNX_MIPS_GNU_GOT1;
        memcpy(got_at(&out, &mid, got_off, got_off + 8), &gnu, 8);
    }
    /* relocations, through elf_object.c as the JIT loader writes them; the module's own parts are the RELATIVE
       entries for absolute addresses, the veneers of branches out of reach and PowerPC64's TOC */
    snx_link_append(&strtab, "", 1);
    {
        Elf64_Sym s;
        memset(&s, 0, sizeof(s));
        snx_link_append(&symtab, &s, sizeof(s));
    }
    for (size_t i = 0; i < count; ++i) {
        SnxElfObject* o = &l.objs[i];
        const size_t veneer_size = l.machine == EM_PPC64 ? SNX_ELF_PPC_VENEER_SIZE : SNX_ELF_VENEER_SIZE;
        const int given = sink && sink->owned && sink->owned[i];
        nbase = o->eh->e_shnum;
        base = (unsigned char**)calloc(nbase ? nbase : 1, sizeof *base);
        copied = (unsigned char*)calloc(nbase ? nbase : 1, 1);
        if (sink && o->veneers) island = (unsigned char*)calloc(o->veneers, veneer_size);
        if (!base || !copied || (sink && o->veneers && !island)) {
            snprintf(error, error_size, "out of memory");
            goto done;
        }
        for (size_t j = 0; j < nbase; ++j) {
            if (o->kind[j] < 0 || o->kind[j] == SNX_ELF_BSS) continue;
            if (!sink)
                base[j] = out.data + o->address[j];
            else if (o->sh[j].sh_size) {
                if (given)
                    base[j] = (unsigned char*)(uintptr_t)(o->input->data + o->sh[j].sh_offset);
                else if ((base[j] = (unsigned char*)malloc(o->sh[j].sh_size)) != NULL) {
                    memcpy(base[j], o->input->data + o->sh[j].sh_offset, o->sh[j].sh_size);
                    copied[j] = 1;
                } else {
                    snprintf(error, error_size, "out of memory");
                    goto done;
                }
            }
        }
        for (size_t j = 0; j < o->eh->e_shnum; ++j) {
            const Elf64_Shdr* s = &o->sh[j];
            size_t def_object = 0, def_index = 0;
            if (s->sh_type != SHT_RELA || s->sh_info >= o->eh->e_shnum || o->kind[s->sh_info] < 0) continue;
            const Elf64_Rela* r = (const Elf64_Rela*)(o->input->data + s->sh_offset);
            size_t n = s->sh_size / sizeof(Elf64_Rela);
            for (size_t k = 0; k < n; ++k) {
                unsigned type = snx_elf_type(l.machine, r[k].r_info);
                uint64_t P = o->address[s->sh_info] + r[k].r_offset, S = 0, slot = 0, entry = 0;
                /* PowerPC64's TOC and MIPS64's gp (elf_object.h) */
                uint64_t got = l.machine == EM_PPC64 ? l.toc : l.machine == EM_MIPS ? l.gp : got_off;
                int64_t A = r[k].r_addend;
                int weak = 0, absolute = 1, written = SNX_LINK_OUTSIDE;
                size_t found = 0;
                if (symbolless(&l, &r[k])) {
                    def_object = (size_t)-1; /* no veneer or GOT slot of the last relocation's symbol */
                    absolute = !toc_relocation(&l, type);
                } else if (definition(&l, i, snx_elf_symbol(l.machine, r[k].r_info), &def_object, &def_index, &weak))
                    goto done;
                else if (!weak)
                    S = symbol_address(&l, def_object, def_index, &absolute);
                if (l.machine == EM_PPC64 && snx_elf_call_relocation(l.machine, type) && !symbolless(&l, &r[k])) {
                    /* to the entry point: the code an ELFv1 descriptor names, ELFv2's local entry. A weak call
                       has nowhere to go */
                    if (weak) {
                        snprintf(error, error_size, "%s: a call to an undefined weak symbol", o->input->name);
                        goto done;
                    }
                    entry = S + (uint64_t)A;
                    if (def_object != (size_t)-1 &&
                        snx_elf_ppc_entry(l.objs, &l.globals, l.abi, def_object, def_index, S, A, &entry, &S, error,
                                          error_size))
                        goto done;
                    if (def_object == (size_t)-1) S = entry;
                    A = 0;
                }
                if (snx_elf_got_relocation(l.machine, type)) {
                    snx_link_got_key(key, def_object, def_index);
                    snx_link_find(&l.got, key, &found);
                    slot = got_slot(&l, found);
                } else if (snx_elf_mips_page_relocation(l.machine, type)) {
                    /* the page's slot, the first GOT_PAGE of it giving it the next one: scan_relocations counted a
                       slot for each S + A, so they never run out */
                    uint64_t page = snx_elf_mips_page(S + (uint64_t)A);
                    sprintf(key, "%llx", (unsigned long long)page);
                    if (!snx_link_find(&l.pages, key, &found)) {
                        found = SNX_MIPS_GOT_RESERVED + l.page_count++;
                        snx_link_insert(&l.pages, key, found);
                        memcpy(got_at(&out, &mid, got_off, got_off + 8 * (uint64_t)found), &page, 8);
                    }
                    slot = got_off + 8 * (uint64_t)found;
                }
                if (snx_elf_riscv_lo12(l.machine, type) && riscv_hi20_value(&l, i, s, r, n, &r[k], &S)) goto done;
                if (r[k].r_offset <= o->sh[s->sh_info].sh_size && base[s->sh_info]) {
                    unsigned char* p = base[s->sh_info] + r[k].r_offset;
                    /* the object's island: in the module, or for a file a buffer of its own */
                    const uint64_t isle_at = text_at(&l, o->island);
                    unsigned char* const isle = sink ? island : out.data + isle_at;
                    written = snx_elf_relocate(l.machine, p, o->sh[s->sh_info].sh_size - r[k].r_offset, type, S, A, P,
                                               got, slot);
                    if (!written && !weak && near_reference(l.machine, type) && !reaches(&l, S + (uint64_t)A, P))
                        written = SNX_LINK_RANGE;
                    if (written == SNX_LINK_RANGE && l.hub_count && type == R_X86_64_PLT32 && !weak) {
                        /* through the target's hub jump: the call to it, and it to where the call went (the addend
                           counts from the call's end, 4 bytes past its field) */
                        hub_key(key, sizeof key, def_object, def_index, A);
                        if (snx_link_find(&l.veneer, key, &found)) {
                            const uint64_t at = l.hub + HUB_JUMP * (uint64_t)found, target = S + (uint64_t)A + 4;
                            unsigned char* const jump = hub + HUB_JUMP * found;
                            jump[0] = 0xE9;
                            written = reaches(&l, target, at) && reaches(&l, at, P)
                                          ? snx_link_rel32(jump + 1, target, at + 5)
                                          : SNX_LINK_RANGE;
                            if (!written) written = snx_link_rel32(p, at - 4, P);
                        }
                    }
                    if (written == SNX_LINK_RANGE && snx_elf_call_relocation(l.machine, type) && !weak) {
                        /* the caller's veneer, which it reaches, jumps there: PowerPC64's to the global entry, as
                           through a pointer */
                        snx_link_veneer_key(key, i, def_object, def_index, r[k].r_addend);
                        if (snx_link_find(&l.veneer, key, &found)) {
                            if (l.machine == EM_PPC64) {
                                uint64_t at = isle_at + SNX_ELF_PPC_VENEER_SIZE * (uint64_t)found;
                                written = snx_elf_ppc_branch_veneer(p, P, isle + (at - isle_at), at, entry, l.toc);
                            } else {
                                uint64_t at = isle_at + SNX_ELF_VENEER_SIZE * (uint64_t)found;
                                written = snx_elf_branch_veneer(p, P, isle + (at - isle_at), at, S + (uint64_t)A, 0);
                            }
                        }
                    }
                }
                if (!written && snx_elf_absolute_relocation(l.machine, type) && !weak && !absolute) {
                    Elf64_Rela d;
                    d.r_offset = P;
                    d.r_info = snx_elf_info(l.machine, 0, l.relative);
                    d.r_addend = (int64_t)(toc_relocation(&l, type) ? l.toc : S + (uint64_t)A);
                    snx_link_append(&rela, &d, sizeof(d));
                }
                if (written == SNX_LINK_RANGE && snx_elf_call_relocation(l.machine, type) &&
                    (l.machine == EM_AARCH64 || l.machine == EM_PPC64)) {
                    /* a call with no veneer in its reach either: how far it is from its target, what it reaches
                       and how much code its object is, whose island comes after it */
                    const uint64_t target = l.machine == EM_PPC64 ? entry : S + (uint64_t)A;
                    const uint64_t away = target > P ? target - P : P - target;
                    uint64_t code = 0;
                    for (size_t t = 0; t < o->eh->e_shnum; ++t)
                        if (o->kind[t] == SNX_ELF_TEXT) code += o->sh[t].sh_size;
                    snprintf(error, error_size,
                             "%s: relocation %u (%s) out of range: the call is %.1f MiB from its target and reaches "
                             "%u MiB; the object's code is %.1f MiB",
                             o->input->name, type,
                             type == SNX_A64_CALL26   ? "R_AARCH64_CALL26"
                             : type == SNX_A64_JUMP26 ? "R_AARCH64_JUMP26"
                                                      : "R_PPC64_REL24",
                             (double)away / 1048576.0, l.machine == EM_AARCH64 ? 128u : 32u, (double)code / 1048576.0);
                } else if (written == SNX_LINK_RANGE && near_reference(l.machine, type)) {
                    /* code too far from what it names, the data in the middle of the code or not: how far, what it
                       reaches and how much code the module is */
                    const uint64_t target = S + (uint64_t)A, away = target > P ? target - P : P - target;
                    snprintf(error, error_size,
                             "%s: relocation %u (%s) out of range: the reference is %.1f MiB from its target and "
                             "reaches %.1f MiB; the module's code is %.1f MiB",
                             o->input->name, type,
                             l.machine == EM_AARCH64  ? "R_AARCH64_ADR_PREL_PG_HI21"
                             : type == R_X86_64_PLT32 ? "R_X86_64_PLT32"
                                                      : "R_X86_64_PC32",
                             (double)away / 1048576.0, (double)near_reach(&l) / 1048576.0,
                             (double)l.kind_size[SNX_ELF_TEXT] / 1048576.0);
                } else if (written == SNX_LINK_RANGE)
                    snprintf(error, error_size, "%s: relocation %u out of range (the module is too large)",
                             o->input->name, type);
                else if (written == SNX_LINK_MISALIGNED)
                    snprintf(error, error_size, "%s: relocation %u to a misaligned address", o->input->name, type);
                else if (written == SNX_LINK_OUTSIDE)
                    snprintf(error, error_size, "%s: relocation outside its section", o->input->name);
                else if (written)
                    snprintf(error, error_size, "%s: unsupported relocation type %u", o->input->name, type);
                if (written) goto done;
            }
        }
        object_symbols(&l, i, &symtab, &strtab);
        if (sink) {
            /* the object's sections and its island to their place in the file */
            for (size_t j = 0; j < nbase; ++j)
                if (base[j] && sink_put(sink, base[j], o->sh[j].sh_size, o->address[j], error, error_size)) goto done;
            if (island && sink_put(sink, island, o->veneers * veneer_size, text_at(&l, o->island), error, error_size))
                goto done;
            /* x86-64's and AArch64's objects are named by later ones through their symbols alone, kept here: the
               input goes back now. Another machine's linker reads their sections too (PowerPC64's descriptors) */
            if (given && sink->release && (l.machine == EM_X86_64 || l.machine == EM_AARCH64)) {
                kept[i] = (Elf64_Sym*)malloc((o->nsyms ? o->nsyms : 1) * sizeof(Elf64_Sym));
                if (!kept[i]) {
                    snprintf(error, error_size, "out of memory");
                    goto done;
                }
                if (o->nsyms) memcpy(kept[i], o->syms, o->nsyms * sizeof(Elf64_Sym));
                o->syms = kept[i];
                o->strtab = NULL;
                o->eh = NULL;
                o->sh = NULL;
                for (size_t j = 0; j < nbase; ++j) /* the copies first: the input's bytes are not this link's */
                    if (copied[j]) free(base[j]);
                free(base), free(copied), free(island);
                base = NULL, copied = NULL, island = NULL;
                sink->release(sink->arg, i);
                continue;
            }
        }
        for (size_t j = 0; copied && j < nbase; ++j)
            if (copied[j]) free(base[j]);
        free(base), free(copied), free(island);
        base = NULL, copied = NULL, island = NULL;
    }
    /* exports */
    for (size_t i = 0; i < export_count; ++i) {
        size_t found;
        int absolute;
        if (!snx_link_find(&l.globals, exports[i], &found)) {
            snprintf(error, error_size, "exported symbol %s is not defined", exports[i]);
            goto done;
        }
        export_address[i] = symbol_address(&l, found >> 32, found & 0xFFFFFFFFu, &absolute);
    }
    /* .hash: nbucket, nchain, buckets, chains, words in the host's order as the dynamic loader reads them (a
       big-endian host's too) */
    unsigned char* p = out.data + hash_off;
    hash_word(p, hw, nbucket);
    hash_word(p + hw, hw, nsyms);
    for (size_t i = 0; i < export_count; ++i) {
        unsigned char* bucket = p + hw * (2 + snx_elf_sysv_hash(exports[i]) % nbucket);
        /* the chain goes on to the bucket's previous head */
        memcpy(p + hw * (2 + nbucket + i + 1), bucket, hw);
        hash_word(bucket, hw, i + 1);
    }
    /* .dynsym */
    for (size_t i = 0, k = 1; i < export_count; ++i) {
        Elf64_Sym s;
        memset(&s, 0, sizeof(s));
        s.st_name = (uint32_t)k;
        k += strlen(exports[i]) + 1;
        s.st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
        s.st_shndx = (uint16_t)text_section(&l, export_address[i]);
        s.st_value = export_address[i];
        memcpy(out.data + dynsym_off + (i + 1) * sizeof(Elf64_Sym), &s, sizeof(s));
    }
    memcpy(out.data + dynstr_off, dynstr.data, dynstr.size);
    if (rela.size) /* none made: no buffer, which memcpy can't take even for 0 bytes */
        memcpy(out.data + rela_off, rela.data, rela.size);
    /* .dynamic */
#define DYN(tag, value)                                                                                                \
    do {                                                                                                               \
        dyn[ndyn].d_tag = (tag);                                                                                       \
        dyn[ndyn++].d_un.d_val = (value);                                                                              \
    } while (0)
    DYN(DT_HASH, hash_off);
    DYN(DT_STRTAB, dynstr_off);
    DYN(DT_SYMTAB, dynsym_off);
    DYN(DT_STRSZ, dynstr.size);
    DYN(DT_SYMENT, sizeof(Elf64_Sym));
    if (rela.size) {
        DYN(DT_RELA, rela_off);
        DYN(DT_RELASZ, rela.size);
        DYN(DT_RELAENT, sizeof(Elf64_Rela));
        /* glibc's MIPS loader does nothing for the relocations DT_RELACOUNT counts as RELATIVE */
        if (l.machine != EM_MIPS) DYN(DT_RELACOUNT, rela.size / sizeof(Elf64_Rela));
    }
    if (l.machine == EM_MIPS) {
        /* the GOT, all of its slots local, which the loader adds the base to, and no dynamic symbol with a slot */
        DYN(DT_PLTGOT, got_off);
        DYN(SNX_DT_MIPS_RLD_VERSION, 1);
        DYN(SNX_DT_MIPS_FLAGS, SNX_RHF_NOTPOT);
        DYN(SNX_DT_MIPS_BASE_ADDRESS, 0);
        DYN(SNX_DT_MIPS_LOCAL_GOTNO, got_slots);
        DYN(SNX_DT_MIPS_SYMTABNO, nsyms);
        DYN(SNX_DT_MIPS_GOTSYM, nsyms);
    }
    while (ndyn < sizeof(dyn) / sizeof(dyn[0])) DYN(DT_NULL, 0);
#undef DYN
    memcpy(got_at(&out, &mid, got_off, dynamic_off), dyn, sizeof(dyn));
    /* program headers */
    memset(ph, 0, sizeof(ph));
    ph[0].p_type = PT_LOAD;
    ph[0].p_flags = PF_R;
    ph[0].p_filesz = ph[0].p_memsz = l.text_gap ? head_end : end_r;
    ph[0].p_align = l.page;
    ph[1].p_type = PT_LOAD;
    ph[1].p_flags = PF_R | PF_X;
    ph[1].p_offset = ph[1].p_vaddr = ph[1].p_paddr = text_off;
    ph[1].p_filesz = ph[1].p_memsz = text1_end - text_off;
    ph[1].p_align = l.page;
    {
        /* in the order of their addresses: a cut text's read-only data, the data, the text's second part; then the
           two that load nothing */
        Elf64_Phdr* p = &ph[2];
        if (l.text_gap && l.kind_size[SNX_ELF_RODATA]) {
            p->p_type = PT_LOAD;
            p->p_flags = PF_R;
            p->p_offset = p->p_vaddr = p->p_paddr = rodata_off;
            p->p_filesz = p->p_memsz = l.kind_size[SNX_ELF_RODATA];
            p->p_align = l.page;
            ++p;
        }
        p->p_type = PT_LOAD;
        p->p_flags = PF_R | PF_W;
        p->p_offset = p->p_vaddr = p->p_paddr = data_off;
        p->p_filesz = end_data - data_off;
        p->p_memsz = bss_off + l.kind_size[SNX_ELF_BSS] - data_off;
        p->p_align = l.page;
        ++p;
        if (l.text_gap) {
            p->p_type = PT_LOAD;
            p->p_flags = PF_R | PF_X;
            p->p_offset = p->p_vaddr = p->p_paddr = text_at(&l, l.text_cut);
            p->p_filesz = p->p_memsz = l.kind_size[SNX_ELF_TEXT] - l.text_cut;
            p->p_align = l.page;
            ++p;
        }
        p->p_type = PT_DYNAMIC;
        p->p_flags = PF_R | PF_W;
        p->p_offset = p->p_vaddr = p->p_paddr = dynamic_off;
        p->p_filesz = p->p_memsz = sizeof(dyn);
        p->p_align = 8;
        ++p;
        p->p_type = PT_GNU_STACK; /* without it, the loader makes the stack executable */
        p->p_flags = PF_R | PF_W;
        p->p_align = 16;
    }
    memcpy(out.data + sizeof(Elf64_Ehdr), ph, nph * sizeof(ph[0]));
    /* .symtab: every named function and object, for debuggers and crash reports (object_symbols); the exports last,
       global */
    size_t symbol_count = symtab.size / sizeof(Elf64_Sym);
    for (size_t i = 0; i < export_count; ++i) {
        Elf64_Sym s;
        memset(&s, 0, sizeof(s));
        s.st_name = (uint32_t)snx_link_append(&strtab, exports[i], strlen(exports[i]) + 1);
        s.st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
        s.st_shndx = (uint16_t)text_section(&l, export_address[i]);
        s.st_value = export_address[i];
        snx_link_append(&symtab, &s, sizeof(s));
    }
    /* trailing, unloaded: symbol table, strings, section names, section headers */
    memset(shdr, 0, sizeof(shdr));
    /* into the module itself, or for a file into a part of its own, which starts at the next multiple of 8 */
    SnxLinkBuffer* const tail = sink ? &trail : &out;
    const uint64_t tail_at = sink ? snx_align_up(end_file, 8) : 0;
    const size_t nsec = l.text_gap ? S_COUNT : S_TEXT2; /* the text's second part's only where it is cut */
    snx_link_align(tail, 8);
    shdr[S_SYMTAB].sh_offset = tail_at + snx_link_append(tail, symtab.data, symtab.size);
    shdr[S_STRTAB].sh_offset = tail_at + snx_link_append(tail, strtab.data, strtab.size);
    {
        SnxLinkBuffer names = {0};
        for (size_t i = 0; i < nsec; ++i)
            shdr[i].sh_name = (uint32_t)snx_link_append(&names, section_names[i], strlen(section_names[i]) + 1);
        shdr[S_SHSTRTAB].sh_offset = tail_at + snx_link_append(tail, names.data, names.size);
        shdr[S_SHSTRTAB].sh_size = names.size;
        free(names.data);
    }
#define SECTION(i, type, flags, address, size, link, info, align, entsize)                                             \
    do {                                                                                                               \
        shdr[i].sh_type = (type);                                                                                      \
        shdr[i].sh_flags = (flags);                                                                                    \
        shdr[i].sh_addr = (address);                                                                                   \
        if ((type) != SHT_SYMTAB && (type) != SHT_STRTAB) shdr[i].sh_offset = (address);                               \
        if (i == S_STRTAB || i == S_SYMTAB || i == S_SHSTRTAB) shdr[i].sh_addr = 0;                                    \
        shdr[i].sh_size = (size);                                                                                      \
        shdr[i].sh_link = (link);                                                                                      \
        shdr[i].sh_info = (info);                                                                                      \
        shdr[i].sh_addralign = (align);                                                                                \
        shdr[i].sh_entsize = (entsize);                                                                                \
    } while (0)
    SECTION(S_HASH, SHT_HASH, SHF_ALLOC, hash_off, hw * (2 + nbucket + nsyms), S_DYNSYM, 0, 8, hw);
    SECTION(S_DYNSYM, SHT_DYNSYM, SHF_ALLOC, dynsym_off, nsyms * sizeof(Elf64_Sym), S_DYNSTR, 1, 8, sizeof(Elf64_Sym));
    SECTION(S_DYNSTR, SHT_STRTAB, SHF_ALLOC, dynstr_off, dynstr.size, 0, 0, 1, 0);
    shdr[S_DYNSTR].sh_offset = dynstr_off;
    SECTION(S_RELA, SHT_RELA, SHF_ALLOC, rela_off, rela.size, S_DYNSYM, 0, 8, sizeof(Elf64_Rela));
    SECTION(S_RODATA, SHT_PROGBITS, SHF_ALLOC, rodata_off, l.kind_size[SNX_ELF_RODATA], 0, 0,
            l.kind_align[SNX_ELF_RODATA], 0);
    SECTION(S_TEXT, SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, text_off, text1_end - text_off, 0, 0, 16, 0);
    if (l.text_gap)
        SECTION(S_TEXT2, SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, text_at(&l, l.text_cut),
                l.kind_size[SNX_ELF_TEXT] - l.text_cut, 0, 0, 16, 0);
    SECTION(S_DATA, SHT_PROGBITS, SHF_ALLOC | SHF_WRITE, data_off, l.kind_size[SNX_ELF_DATA], 0, 0,
            l.kind_align[SNX_ELF_DATA], 0);
    SECTION(S_GOT, SHT_PROGBITS, SHF_ALLOC | SHF_WRITE, got_off, 8 * got_slots, 0, 0, 8, 8);
    SECTION(S_DYNAMIC, SHT_DYNAMIC, SHF_ALLOC | SHF_WRITE, dynamic_off, sizeof(dyn), S_DYNSTR, 0, 8, sizeof(Elf64_Dyn));
    SECTION(S_BSS, SHT_NOBITS, SHF_ALLOC | SHF_WRITE, bss_off, l.kind_size[SNX_ELF_BSS], 0, 0,
            l.kind_align[SNX_ELF_BSS], 0);
    shdr[S_BSS].sh_offset = end_data;
    SECTION(S_SYMTAB, SHT_SYMTAB, 0, 0, symtab.size, S_STRTAB, (uint32_t)symbol_count, 8, sizeof(Elf64_Sym));
    SECTION(S_STRTAB, SHT_STRTAB, 0, 0, strtab.size, 0, 0, 1, 0);
    shdr[S_SHSTRTAB].sh_type = SHT_STRTAB;
    shdr[S_SHSTRTAB].sh_addralign = 1;
#undef SECTION
    snx_link_align(tail, 8);
    /* ELF header */
    memset(&eh, 0, sizeof(eh));
    memcpy(eh.e_ident, ELFMAG, SELFMAG);
    eh.e_ident[EI_CLASS] = ELFCLASS64;
    eh.e_ident[EI_DATA] = snx_elf_host_data();
    eh.e_ident[EI_VERSION] = EV_CURRENT;
    eh.e_ident[EI_OSABI] = ELFOSABI_NONE;
    eh.e_type = ET_DYN;
    eh.e_machine = (Elf64_Half)l.machine;
    eh.e_version = EV_CURRENT;
    /* PowerPC64's ABI, RISC-V's and LoongArch's float ABI, and MIPS64's NaN encoding among its flags, which the loader
       checks; noreorder, which the objects with code have */
    eh.e_flags = l.machine == EM_PPC64 || l.machine == EM_RISCV || l.machine == EM_LOONGARCH ? l.objs[0].eh->e_flags
                 : l.machine == EM_MIPS ? l.abi | SNX_EF_MIPS_NOREORDER
                                        : 0;
    eh.e_phoff = sizeof(Elf64_Ehdr);
    eh.e_ehsize = sizeof(Elf64_Ehdr);
    eh.e_phentsize = sizeof(Elf64_Phdr);
    eh.e_phnum = (Elf64_Half)nph;
    eh.e_shentsize = sizeof(Elf64_Shdr);
    eh.e_shnum = (Elf64_Half)nsec;
    eh.e_shstrndx = S_SHSTRTAB;
    eh.e_shoff = tail_at + snx_link_append(tail, shdr, nsec * sizeof(shdr[0]));
    memcpy(out.data, &eh, sizeof(eh));
    if (sink) {
        /* what the objects' sections lie between: the head up to the read-only data, the GOT and .dynamic, the tail */
        if (sink_put(sink, out.data, head_size, 0, error, error_size) ||
            (hub_size && sink_put(sink, hub, hub_size, l.hub, error, error_size)) ||
            sink_put(sink, mid.data, end_data - got_off, got_off, error, error_size) ||
            sink_put(sink, trail.data, trail.size, tail_at, error, error_size))
            goto done;
        output->size = tail_at + trail.size;
        /* the inputs no object's end gave back */
        for (size_t i = 0; sink->release && i < count; ++i)
            if (sink->owned && sink->owned[i] && !kept[i]) sink->release(sink->arg, i);
    } else {
        output->data = out.data;
        output->size = out.size;
        out.data = NULL;
    }
    rc = 0;
done:
    for (size_t j = 0; copied && j < nbase; ++j)
        if (copied[j]) free(base[j]);
    free(base), free(copied), free(island);
    if (sink) free(hub); /* the module's own bytes otherwise */
    for (size_t i = 0; kept && i < count; ++i) free(kept[i]);
    free(kept);
    free(mid.data);
    free(trail.data);
    for (size_t i = 0; l.objs && i < count; ++i) snx_elf_free(&l.objs[i]);
    free(l.objs);
    free(text);
    free(export_address);
    snx_link_names_free(&l.globals);
    snx_link_names_free(&l.got);
    snx_link_names_free(&l.veneer);
    snx_link_names_free(&l.page_keys);
    snx_link_names_free(&l.pages);
    free(out.data);
    free(dynstr.data);
    free(strtab.data);
    free(symtab.data);
    free(rela.data);
    return rc;
}

int snx_link_elf(const SnxLinkInput* inputs, size_t count, const char* const* exports, size_t export_count,
                 const char* soname, SnxLinkOutput* output, char* error, size_t error_size) {
    return link_elf(inputs, count, exports, export_count, soname, 0, output, NULL, error, error_size);
}

static int to_file(const SnxLinkInput* inputs, size_t count, const char* const* exports, size_t export_count,
                   const char* soname, uint64_t reach, const char* path, const unsigned char* owned,
                   void (*release)(void* arg, size_t index), void* arg, size_t* size, char* error, size_t error_size) {
    Sink sink = {open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644), owned, release, arg};
    SnxLinkOutput written = {0};
    *size = 0;
    if (sink.fd < 0) {
        snprintf(error, error_size, "cannot create %s: %s", path, strerror(errno));
        return -1;
    }
    int rc = link_elf(inputs, count, exports, export_count, soname, reach, &written, &sink, error, error_size);
    if (close(sink.fd) && !rc) {
        snprintf(error, error_size, "cannot close %s: %s", path, strerror(errno));
        rc = -1;
    }
    *size = written.size;
    return rc;
}

int snx_link_elf_to_file(const SnxLinkInput* inputs, size_t count, const char* const* exports, size_t export_count,
                         const char* soname, const char* path, const unsigned char* owned,
                         void (*release)(void* arg, size_t index), void* arg, size_t* size, char* error,
                         size_t error_size) {
    return to_file(inputs, count, exports, export_count, soname, 0, path, owned, release, arg, size, error, error_size);
}

int snx_link_elf_reach(const SnxLinkInput* inputs, size_t count, const char* const* exports, size_t export_count,
                       const char* soname, uint64_t reach, const char* path, SnxLinkOutput* output, char* error,
                       size_t error_size) {
    *output = (SnxLinkOutput){0};
    if (path)
        return to_file(inputs, count, exports, export_count, soname, reach, path, NULL, NULL, NULL, &output->size,
                       error, error_size);
    return link_elf(inputs, count, exports, export_count, soname, reach, output, NULL, error, error_size);
}
#endif
