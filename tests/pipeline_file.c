/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The file of shaders and pipelines kept across runs (gpu/vk/pipeline_file.c), without a GPU: modules are numbers.
   Shader and pipeline records come back as written, a pipeline's shaders as the modules the next run made of them;
   a pipeline record waits for its shaders' records and is dropped when one of them couldn't be made again; records
   appended after a reading refer to the shaders read; a record cut short by a crash or changed on disk ends the
   reading, and the file goes on from the last good record; a file of another key starts over; a full file takes no
   more; a PF_SHIPREF counts as a shader record that pipelines name. Records are packed into units as they add up,
   and come back unpacked in their order, pipelines naming shaders of other units; a unit cut short, changed, or that
   doesn't hold the records it says ends the reading there, before any of its records is handed back; a file of
   version 2 is rebuilt, one of version 1 started over. A file read as its records are used
   (pf_open_mapped) hands each over with where it starts, checks one when it is read (a payload changed on disk doesn't
   check out), drops a record cut short and maps the file as rewritten, leaves one it can't map as it is and never
   appends to it, and shows what was appended once sealed. A run that ends with such a file open (a shader pass
   stopped by the time limit) leaves each record it appended, and the next run reads them back and appends after
   them. Where plat_cpus lists no CPUs, the threads that check and
   unpack a file count the system's */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>
#include "nx/gpu/vk/pipeline_file.c"

Settings g_settings;
static int cpus = 8; /* the CPUs plat_cpus says there are */
int plat_cpus(int* ids, int max) {
    int n = max < cpus ? max : cpus;
    for (int i = 0; i < n; i++) ids[i] = i;
    return n;
}

#define PATH "pipeline_file_test.vkshaders"
/* the test's file and the temporary one a rewrite makes, for a failing check to leave neither */
static void cleanup(void) {
    char tmp[64];
    snprintf(tmp, sizeof tmp, "%s.%u.tmp", PATH, snx_prep_pid());
    remove(PATH);
    remove(tmp);
}
static unsigned checks;
#define CHECK(x)                                                                                                       \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(x)) {                                                                                                    \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                                                    \
            cleanup();                                                                                                 \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

/* the last warning, and the last log line of any level */
static char warned[1024], logged[1024];
void logf_(int lvl, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(lvl ? logged : warned, sizeof warned, fmt, ap);
    va_end(ap);
}

/* the platform's file functions the file uses, over a copy in memory */
static int fail_map; /* the next maps fail, as one of a file the system won't map */
/* the renderer's hash (gpu/vk/cmd.c), for the words of a build */
u64 vk_hash(const void* p, u64 size) {
    u64 h = 14695981039346656037ull;
    for (u64 i = 0; i < size; i++) h = (h ^ ((const u8*)p)[i]) * 1099511628211ull;
    return h;
}
int plat_file_map(PFileMap* m, const char* path) {
    FILE* f = fail_map ? NULL : fopen(path, "rb");
    long n = -1;
    u8* d;
    memset(m, 0, sizeof *m);
    if (!f) return -1;
    if (!fseek(f, 0, SEEK_END)) n = ftell(f);
    d = n > 0 && !fseek(f, 0, SEEK_SET) ? malloc((size_t)n) : NULL;
    if (d && fread(d, 1, (size_t)n, f) == (size_t)n) {
        m->data = d;
        m->size = (u64)n;
        m->heap = 1;
    } else
        free(d);
    fclose(f);
    return n < 0 ? -1 : 0;
}
void plat_file_unmap(PFileMap* m) {
    free((void*)m->data);
    memset(m, 0, sizeof *m);
}
/* rename doesn't replace a file on Windows. fail_replace: the next replaces fail, as on a full disk */
static int fail_replace;
int plat_replace_file(const char* tmp, const char* dst) {
    if (fail_replace) return -1;
    remove(dst);
    return rename(tmp, dst) ? -1 : 0;
}
#define KEYB 96 /* a pipeline key's bytes */

/* what a reading handed back */
static struct {
    int nsh, npipe;
    PfShader sh[8];
    u32 cbr[8][8], spv[8][16];
    u64 mods[8][5];
    u8 key[8][KEYB];
    u64 next_module; /* the module the next shader is made into; 0 fails the first one when fail_first */
    int fail_first;
} got;

static u64 load_shader(void* ctx, const PfShader* s, const u32* cbr, const u32* spv) {
    (void)ctx;
    CHECK(got.nsh < 8 && s->ncbr <= 2 && s->nspv <= 16);
    got.sh[got.nsh] = *s;
    memcpy(got.cbr[got.nsh], cbr, s->ncbr * 16);
    memcpy(got.spv[got.nsh], spv, s->nspv * 4);
    got.nsh++;
    if (got.fail_first && got.nsh == 1) return 0;
    return got.next_module++;
}
static void load_pipe(void* ctx, const u64 modules[5], const void* key, u32 keylen) {
    (void)ctx;
    CHECK(got.npipe < 8 && keylen == KEYB);
    memcpy(got.mods[got.npipe], modules, sizeof got.mods[0]);
    memcpy(got.key[got.npipe], key, KEYB);
    got.npipe++;
}

static struct {
    int n;
    u64 at, check;
} shipref_got;
static u64 load_shipref(void* ctx, u64 at, u64 check) {
    (void)ctx;
    shipref_got.n++;
    shipref_got.at = at;
    shipref_got.check = check;
    return got.next_module++;
}
static void make_shader(int n, PfShader* s, u32* cbr, u32* spv);
static long file_size(void);
/* the bytes of open_file's key that are its guest part (pf_open's guest) */
static size_t guest_bytes;
/* a rebuild's sources handed back: each one's shader number (its code's first byte) and whether a transform feedback
   layout came with it; each recorded into the new file as shader n again, made into module source_module + i */
static PFile* rebuilding;
static struct {
    int n, shader[8], xfb[8], rebuild;
} source_got;
static u64 source_module;
static void add_sourced(PFile* pf, int n, u64 module, int with_xfb);
static u64 load_source(void* ctx, const PfSource* s, const u32* cbr, const u8* code, const ShXfb* xfb) {
    PfShader sh;
    u32 want[8], spv[16];
    (void)ctx;
    make_shader(code[0], &sh, want, spv);
    CHECK(source_got.n < 8 && s->ncode == 64 && s->hash == sh.hash && s->stage == sh.stage && s->ncbr == sh.ncbr &&
          !memcmp(cbr, want, sh.ncbr * 16) && !memcmp(s->mask, sh.mask, sizeof s->mask));
    CHECK(!xfb == !(s->flags & PF_SRC_XFB) && (!xfb || xfb->stride[3] == 4321));
    source_got.shader[source_got.n] = code[0];
    source_got.xfb[source_got.n] = xfb != NULL;
    source_got.n++;
    add_sourced(rebuilding, code[0], source_module + (u64)source_got.n - 1, xfb != NULL);
    return source_module + (u64)source_got.n - 1;
}
static void open_file(PFile* pf, const char* key, u64 first_module, int fail_first, u32 loaded[2]);
static void close_file(PFile* pf);
static void add_shader(PFile* pf, int n, u64 module);
static void add_pipe(PFile* pf, int n, u64 vs, u64 tcs, u64 tes, u64 gs, u64 fs);
static void check_pipe(int i, int n, u64 vs, u64 tcs, u64 tes, u64 gs, u64 fs);
/* the file's byte at at changed, or its last cut bytes cut off, by writing it again */
static void rewrite(long at, long cut) {
    long n = file_size();
    u8* d = n > 0 ? malloc((size_t)n) : NULL;
    FILE* f = d ? fopen(PATH, "rb") : NULL;
    CHECK(f && fread(d, 1, (size_t)n, f) == (size_t)n && at < n && cut < n);
    fclose(f);
    if (at >= 0) d[at] ^= 0x5A;
    f = fopen(PATH, "wb");
    CHECK(f && fwrite(d, 1, (size_t)(n - cut), f) == (size_t)(n - cut));
    fclose(f);
    free(d);
}
/* what pf_open_mapped handed over */
static struct {
    int n;
    u32 type[8];
    u64 at[8];
} each_got;
static void each_rec(void* ctx, u32 type, const u8* payload, u32 len, u64 at) {
    (void)ctx;
    (void)payload;
    (void)len;
    if (each_got.n < 8) {
        each_got.type[each_got.n] = type;
        each_got.at[each_got.n] = at;
    }
    each_got.n++;
}
static void mapped(void) {
    PFile pf = {0};
    PfShader s;
    u32 cbr[8], spv[16], len = 0;
    u64 at[2], check = 0;
    const u8* p;
    u8* owned;
    remove(PATH);
    pm_init(&pf.lock);
    memset(&each_got, 0, sizeof each_got);
    pf_open_mapped(&pf, PATH, "mapped key", each_rec, NULL);
    CHECK(!pf.f && !pf.kept && each_got.n == 0 && pf.view.data && pf.size == pf.view.size); /* its header, mapped */
    pf_unseal(&pf);
    CHECK(pf.f && !pf.view.data);
    make_shader(1, &s, cbr, spv);
    at[0] = pf_shader(&pf, 0, &s, cbr, spv, NULL, NULL, NULL);
    pf_scan(&pf, 1, 77);
    make_shader(2, &s, cbr, spv);
    at[1] = pf_shader(&pf, 0, &s, cbr, spv, NULL, NULL, NULL);
    CHECK(at[0] && at[1] > at[0] && pf.nmap == 0); /* no module: nothing for pipelines to name */
    CHECK(!pf_payload(&pf, at[1], &len, &check, &owned)); /* unmapped while appended to */
    pf_seal(&pf);
    CHECK(!pf.f);
    p = pf_payload(&pf, at[1], &len, &check, &owned);
    CHECK(p && !owned && len >= sizeof s && !memcmp(p, &s, sizeof s) && check == pf_get64(p - 8)); /* in place */
    CHECK(!pf_payload(&pf, at[1] + 8, &len, &check, &owned)); /* not a record's start */
    plat_file_unmap(&pf.view);
    /* read again: each record with where it starts, in order */
    memset(&each_got, 0, sizeof each_got);
    pf_open_mapped(&pf, PATH, "mapped key", each_rec, NULL);
    CHECK(!pf.f && each_got.n == 3 && each_got.type[0] == PF_SHADER && each_got.at[0] == at[0] &&
          each_got.type[1] == PF_SCAN && each_got.type[2] == PF_SHADER && each_got.at[2] == at[1]);
    CHECK(pf_payload(&pf, at[0], &len, &check, &owned) != NULL);
    plat_file_unmap(&pf.view);
    /* a payload changed on disk: handed over unchecked, but it doesn't check out when read */
    rewrite((long)at[0] + PF_REC + 4, 0);
    memset(&each_got, 0, sizeof each_got);
    pf_open_mapped(&pf, PATH, "mapped key", each_rec, NULL);
    CHECK(each_got.n == 3 && !pf_payload(&pf, at[0], &len, &check, &owned) &&
          pf_payload(&pf, at[1], &len, &check, &owned));
    plat_file_unmap(&pf.view);
    rewrite((long)at[0] + PF_REC + 4, 0);
    /* the last record cut short: the file goes on without it, mapped as rewritten */
    rewrite(-1, 8);
    memset(&each_got, 0, sizeof each_got);
    pf_open_mapped(&pf, PATH, "mapped key", each_rec, NULL);
    CHECK(!pf.f && each_got.n == 2 && pf.size == at[1] && file_size() == (long)at[1] && pf.view.size == at[1]);
    plat_file_unmap(&pf.view);
    /* cut short again, and the rewrite fails: left as it is, said, and never appended to */
    rewrite(-1, 8);
    fail_replace = 1;
    warned[0] = 0;
    memset(&each_got, 0, sizeof each_got);
    pf_open_mapped(&pf, PATH, "mapped key", each_rec, NULL);
    CHECK(pf.kept && strstr(warned, "cannot write") && file_size() == (long)at[1] - 8);
    {
        char name[64];
        FILE* tmp;
        snprintf(name, sizeof name, "%s.%u.tmp", PATH, snx_prep_pid());
        tmp = fopen(name, "rb");
        CHECK(!tmp); /* removed */
    }
    pf_unseal(&pf);
    CHECK(!pf.f);
    pf_seal(&pf);
    plat_file_unmap(&pf.view);
    fail_replace = 0;
    pf.kept = 0;
    /* there, but it can't be mapped: left as it is, and never appended to */
    fail_map = 1;
    memset(&each_got, 0, sizeof each_got);
    pf_open_mapped(&pf, PATH, "mapped key", each_rec, NULL);
    CHECK(pf.kept && each_got.n == 0 && !pf.view.data && file_size() == (long)at[1] - 8);
    pf_unseal(&pf);
    CHECK(!pf.f);
    pf_seal(&pf);
    fail_map = 0;
    pf.kept = 0;
    /* another key's: started over */
    memset(&each_got, 0, sizeof each_got);
    pf_open_mapped(&pf, PATH, "another key", each_rec, NULL);
    CHECK(!pf.f && each_got.n == 0 && file_size() == (long)pf.size);
    plat_file_unmap(&pf.view);
    pm_destroy(&pf.lock);
    remove(PATH);
}
/* the PF_SCAN records pf_open_mapped handed over: how many, and whether each one's id was the next of 0, 1, 2... */
static struct {
    u32 n, in_order;
} scan_got;
static void scan_rec(void* ctx, u32 type, const u8* payload, u32 len, u64 at) {
    u64 words[2];
    (void)ctx;
    (void)at;
    if (type != PF_SCAN || len != sizeof words) return;
    memcpy(words, payload, sizeof words);
    scan_got.in_order += words[0] == 3 && words[1] == scan_got.n;
    scan_got.n++;
}
static void scan_read(PFile* pf) {
    scan_got.n = scan_got.in_order = 0;
    pf_open_mapped(pf, PATH, "walk=0123456789abcdef", scan_rec, NULL);
}
/* A shader pass that the run's time limit stops, as a .vkscan file sees it: the run ends with the file open, never
   closed. Each PF_SCAN record is on disk once pf_scan returns, so the next run reads back every one and appends after
   them; a record the exit cut short goes, and those before it stay */
static void scan_cut_short(void) {
    PFile pf = {0};
    long whole, before;
    remove(PATH);
    pm_init(&pf.lock);
    scan_read(&pf);
    CHECK(scan_got.n == 0);
    pf_unseal(&pf);
    for (u64 i = 0; i < 100; i++) pf_scan(&pf, 3, i);
    whole = file_size();
    CHECK(pf.f && whole == (long)pf.size); /* on disk with the file still open */
    fclose(pf.f);                           /* the process ends: the system closes it, nothing more is written */
    pf.f = NULL;
    /* the next run: the 100 back, in order, with no rewrite, and its own records after them */
    scan_read(&pf);
    CHECK(scan_got.n == 100 && scan_got.in_order == 100 && pf.size == (u64)whole && file_size() == whole);
    pf_unseal(&pf);
    for (u64 i = 100; i < 150; i++) pf_scan(&pf, 3, i);
    before = file_size();
    pf_scan(&pf, 3, 150);
    fclose(pf.f);
    pf.f = NULL;
    rewrite(-1, 8); /* the exit cut the last record short */
    /* the run after it: 150 back, and the file cut to them */
    scan_read(&pf);
    CHECK(scan_got.n == 150 && scan_got.in_order == 150 && pf.size == (u64)before && file_size() == before);
    plat_file_unmap(&pf.view);
    pm_destroy(&pf.lock);
    remove(PATH);
}
/* a PF_SHIPREF: read back with its place and check, and a shader record that a pipeline after it names */
static void shiprefs(void) {
    PFile pf;
    u32 loaded[2] = {0, 0};
    remove(PATH);
    open_file(&pf, "key one", 0x10, 0, loaded);
    add_shader(&pf, 1, 0x7001);
    pf_shipref(&pf, 0x7002, 0x1230, 0xABCDEF);
    CHECK(pf.nsh == 2 && pf.nmap == 2);
    add_pipe(&pf, 1, 0x7002, 0, 0, 0, 0x7001);
    close_file(&pf);
    memset(&shipref_got, 0, sizeof shipref_got);
    open_file(&pf, "key one", 0x20, 0, loaded);
    CHECK(loaded[0] == 2 && loaded[1] == 1 && got.nsh == 1 && pf.nsh == 2);
    CHECK(shipref_got.n == 1 && shipref_got.at == 0x1230 && shipref_got.check == 0xABCDEF);
    check_pipe(0, 1, 0x21, 0, 0, 0, 0x20);
    close_file(&pf);
    remove(PATH);
}

/* the compute pipeline records handed back (load_cspipe): how many, the last one's fields and bytes, and whether it
   came in a rebuild. off: the loader takes none (its cspipe NULL) */
static struct {
    int n, rebuild, off;
    PfCsPipe c;
    u8 bytes[256];
} cs_got;
static void load_cspipe(void* ctx, const PfCsPipe* c, const u32* cbr, const u8* key, const u8* code) {
    const PfLoad* load = ctx;
    cs_got.n++;
    cs_got.rebuild = load->rebuild;
    cs_got.c = *c;
    CHECK(c->ncbr * 16u + c->nkey + c->ncode <= sizeof cs_got.bytes);
    memcpy(cs_got.bytes, cbr, c->ncbr * 16u);
    memcpy(cs_got.bytes + c->ncbr * 16u, key, c->nkey);
    memcpy(cs_got.bytes + c->ncbr * 16u + c->nkey, code, c->ncode);
    if (load->rebuild && rebuilding) pf_cspipe(rebuilding, c, cbr, key, code); /* as compute.c records it again */
}
static void open_file(PFile* pf, const char* key, u64 first_module, int fail_first, u32 loaded[2]) {
    static PfLoad load;
    load.shader = load_shader;
    load.pipe = load_pipe;
    load.shipref = load_shipref;
    load.source = load_source;
    load.ctx = &load;
    load.rebuild = 0;
    load.cspipe = cs_got.off ? NULL : load_cspipe;
    memset(&got, 0, sizeof got);
    got.next_module = first_module;
    got.fail_first = fail_first;
    memset(pf, 0, sizeof *pf);
    pm_init(&pf->lock);
    pf->pack = 0; /* written as appended, for the checks of the file between appends: the units tests hold and save */
    pf_open(pf, PATH, key, guest_bytes, &load, loaded);
}
static void close_file(PFile* pf) {
    pf_save(pf, 0); /* as the game's close does: the records a units file holds */
    if (pf->f) fclose(pf->f);
    free(pf->map);
    pm_destroy(&pf->lock);
    memset(pf, 0, sizeof *pf);
}
static long file_size(void) {
    FILE* f = fopen(PATH, "rb");
    long n = -1;
    if (f && !fseek(f, 0, SEEK_END)) n = ftell(f);
    if (f) fclose(f);
    return n;
}

/* shader n of the test: its fields, reads and words from n */
static void make_shader(int n, PfShader* s, u32* cbr, u32* spv) {
    int i;
    memset(s, 0, sizeof *s);
    s->hash = 0x1234567890ABCDEFull * (u64)(n + 1);
    s->qh = 0xFEDCBA0987654321ull ^ (u64)n;
    s->qh_a = n == 1 ? 0x55AA55AA55AA55AAull : 0;
    s->stage = n == 1 ? ST_FS : ST_VS;
    s->clen = 0x100 + 8 * (u32)n;
    s->clen_a = n == 1 ? 0x80 : 0;
    s->ncbr = (u32)n % 3; /* 0, 1 or 2 reads */
    s->nspv = 5 + (u32)n;
    for (i = 0; i < 20; i++) s->mask[i] = (u32)(n * 100 + i);
    s->si.stage = (int)s->stage;
    s->si.ntex = n;
    s->si.tex[0].flags = SNX_TEX_INDEXED;
    s->si.cbuf_max[17] = 0xC0DE0000u + (u32)n;
    snprintf(s->si.first_unsupported, sizeof s->si.first_unsupported, "shader %d", n);
    for (i = 0; i < (int)s->ncbr * 4; i++) cbr[i] = (u32)(n * 1000 + i);
    for (i = 0; i < (int)s->nspv; i++) spv[i] = i == 0 ? 0x07230203u : (u32)(n * 7 + i);
}
static void make_key(int n, u8* key) {
    int i;
    for (i = 0; i < KEYB; i++) key[i] = (u8)(n * 31 + i);
}
static void check_shader(int i, int n) {
    PfShader s;
    u32 cbr[8], spv[16];
    make_shader(n, &s, cbr, spv);
    CHECK(!memcmp(&got.sh[i], &s, sizeof s));
    CHECK(!memcmp(got.cbr[i], cbr, s.ncbr * 16));
    CHECK(!memcmp(got.spv[i], spv, s.nspv * 4));
}
static void add_shader(PFile* pf, int n, u64 module) {
    PfShader s;
    u32 cbr[8], spv[16];
    make_shader(n, &s, cbr, spv);
    pf_shader(pf, module, &s, cbr, spv, NULL, NULL, NULL);
}
/* shader n with its source: 64 bytes of code starting with n, and a transform feedback layout when with_xfb */
static void add_sourced(PFile* pf, int n, u64 module, int with_xfb) {
    PfShader s;
    PfSource src;
    ShXfb xfb;
    u32 cbr[8], spv[16];
    u8 code[64];
    make_shader(n, &s, cbr, spv);
    memset(&src, 0, sizeof src);
    src.hash = s.hash;
    src.stage = s.stage;
    src.ncbr = s.ncbr;
    src.ncode = sizeof code;
    src.flags = with_xfb ? PF_SRC_XFB : 0;
    memcpy(src.mask, s.mask, sizeof src.mask);
    memset(code, 0xC5, sizeof code);
    code[0] = (u8)n;
    memset(&xfb, 0, sizeof xfb);
    xfb.stride[3] = 4321;
    pf_shader(pf, module, &s, cbr, spv, &src, code, with_xfb ? &xfb : NULL);
}
/* a file of another build or driver whose guest part is the same: rebuilt from its sources, into a file of the new
   key that the next run reads as it is */
static void rebuilds(void) {
    PFile pf;
    u32 loaded[2] = {0, 0};
    remove(PATH);
    guest_bytes = 6;
    open_file(&pf, "guest;build one", 0x10, 0, loaded);
    add_sourced(&pf, 0, 0x8001, 0);
    add_shader(&pf, 1, 0x8002); /* without a source: can't be translated again */
    add_sourced(&pf, 2, 0x8003, 1);
    add_pipe(&pf, 0, 0x8001, 0, 0, 0, 0x8003);
    add_pipe(&pf, 1, 0x8001, 0, 0, 0, 0x8002); /* dropped with the shader */
    add_pipe(&pf, 2, 0x8003, 0, 0, 0, 0);
    close_file(&pf);
    /* the same build: the sources aren't looked at */
    memset(&source_got, 0, sizeof source_got);
    open_file(&pf, "guest;build one", 0x20, 0, loaded);
    CHECK(loaded[0] == 3 && loaded[1] == 3 && source_got.n == 0);
    close_file(&pf);
    /* another build: each source handed back, recorded in the new file, and the pipelines of its shaders */
    memset(&source_got, 0, sizeof source_got);
    source_module = 0x30;
    rebuilding = &pf;
    open_file(&pf, "guest;build two", 0x90, 0, loaded);
    CHECK(source_got.n == 2 && source_got.shader[0] == 0 && !source_got.xfb[0] && source_got.shader[1] == 2 &&
          source_got.xfb[1] && got.nsh == 0 && loaded[0] == 2);
    CHECK(loaded[1] == 2 && got.npipe == 2);
    check_pipe(0, 0, 0x30, 0, 0, 0, 0x31);
    check_pipe(1, 2, 0x31, 0, 0, 0, 0);
    CHECK(pf.nsh == 2); /* the new file's */
    add_pipe(&pf, 0, 0x30, 0, 0, 0, 0x31); /* as pipeline.c records each one again */
    add_pipe(&pf, 2, 0x31, 0, 0, 0, 0);
    close_file(&pf);
    /* the next run of that build reads the rebuilt file as it is */
    memset(&source_got, 0, sizeof source_got);
    open_file(&pf, "guest;build two", 0xA0, 0, loaded);
    CHECK(source_got.n == 0 && loaded[0] == 2 && loaded[1] == 2);
    check_shader(0, 0);
    check_shader(1, 2);
    check_pipe(0, 0, 0xA0, 0, 0, 0, 0xA1);
    close_file(&pf);
    /* another guest part (another device): started over */
    open_file(&pf, "gues2;build two", 0xB0, 0, loaded);
    CHECK(source_got.n == 0 && loaded[0] == 0 && loaded[1] == 0);
    close_file(&pf);
    rebuilding = NULL;
    guest_bytes = 0;
    remove(PATH);
}
/* a compute pipeline record of parts whose sizes aren't multiples of 8 (a key of 13 bytes, a window of 37), between a
   shader and a pipeline: handed back as it was, the records after it read too; skipped by a loader that takes none;
   in a rebuild handed back as such and recorded in the new file, which the next run reads */
static void add_cspipe(PFile* pf) {
    PfCsPipe c = {0x1122334455667788ull, 64, 2, 1, 4096, 0x1230, 2, 13, 37};
    u32 cbr[8];
    u8 key[13], code[37];
    for (int i = 0; i < 8; i++) cbr[i] = 0xC0DE0000u + (u32)i;
    for (int i = 0; i < 13; i++) key[i] = (u8)(0xA0 + i);
    for (int i = 0; i < 37; i++) code[i] = (u8)(3 * i + 1);
    pf_cspipe(pf, &c, cbr, key, code);
}
static void check_cspipe(void) {
    CHECK(cs_got.c.key == 0x1122334455667788ull && cs_got.c.lx == 64 && cs_got.c.ly == 2 && cs_got.c.lz == 1 &&
          cs_got.c.shm == 4096 && cs_got.c.flow_base == 0x1230 && cs_got.c.ncbr == 2 && cs_got.c.nkey == 13 &&
          cs_got.c.ncode == 37);
    for (int i = 0; i < 8; i++) CHECK(snx_ld_le32(cs_got.bytes + 4 * i) == 0xC0DE0000u + (u32)i);
    for (int i = 0; i < 13; i++) CHECK(cs_got.bytes[32 + i] == 0xA0 + i);
    for (int i = 0; i < 37; i++) CHECK(cs_got.bytes[45 + i] == (u8)(3 * i + 1));
}
static void cspipes(void) {
    PFile pf;
    u32 loaded[2] = {0, 0};
    remove(PATH);
    guest_bytes = 6;
    open_file(&pf, "guest;build one", 0x10, 0, loaded);
    add_sourced(&pf, 0, 0x8001, 0);
    add_cspipe(&pf);
    add_pipe(&pf, 0, 0x8001, 0, 0, 0, 0);
    close_file(&pf);
    memset(&cs_got, 0, sizeof cs_got);
    open_file(&pf, "guest;build one", 0x20, 0, loaded);
    CHECK(cs_got.n == 1 && !cs_got.rebuild && loaded[0] == 1 && loaded[1] == 1);
    check_cspipe();
    close_file(&pf);
    memset(&cs_got, 0, sizeof cs_got);
    cs_got.off = 1;
    open_file(&pf, "guest;build one", 0x20, 0, loaded);
    CHECK(cs_got.n == 0 && loaded[0] == 1 && loaded[1] == 1);
    close_file(&pf);
    cs_got.off = 0;
    /* another build: the record handed back in the rebuild, recorded again, read by the next run */
    memset(&cs_got, 0, sizeof cs_got);
    memset(&source_got, 0, sizeof source_got);
    source_module = 0x30;
    rebuilding = &pf;
    open_file(&pf, "guest;build two", 0x90, 0, loaded);
    CHECK(cs_got.n == 1 && cs_got.rebuild && source_got.n == 1);
    check_cspipe();
    close_file(&pf);
    rebuilding = NULL;
    memset(&cs_got, 0, sizeof cs_got);
    open_file(&pf, "guest;build two", 0xA0, 0, loaded);
    CHECK(cs_got.n == 1 && !cs_got.rebuild);
    check_cspipe();
    close_file(&pf);
    guest_bytes = 0;
    remove(PATH);
}
static void add_pipe(PFile* pf, int n, u64 vs, u64 tcs, u64 tes, u64 gs, u64 fs) {
    u64 m[5];
    u8 key[KEYB];
    m[0] = vs;
    m[1] = tcs;
    m[2] = tes;
    m[3] = gs;
    m[4] = fs;
    make_key(n, key);
    pf_pipe(pf, m, key, KEYB);
}
static void check_pipe(int i, int n, u64 vs, u64 tcs, u64 tes, u64 gs, u64 fs) {
    u8 key[KEYB];
    make_key(n, key);
    CHECK(!memcmp(got.key[i], key, KEYB));
    CHECK(got.mods[i][0] == vs && got.mods[i][1] == tcs && got.mods[i][2] == tes && got.mods[i][3] == gs &&
          got.mods[i][4] == fs);
}

#if defined(__linux__)
/* The threads that check and unpack a file count the CPUs where plat_cpus lists none (Android's, as every system's
   but desktop Linux's): two of them during background preparation and up to eight on a loading screen, as where it
   lists them, never a lone thread for want of a list */
static void workers(void) {
    int all = (int)snx_cpu_count(), two = all < 2 ? all : 2, eight = all < 8 ? all : 8;
    cpus = 0;
    g_settings.prepare_shaders = 0;
    CHECK(pf_workers() == two);
    g_settings.prepare_shaders = 2;
    CHECK(pf_workers() == eight);
    cpus = 3;
    CHECK(pf_workers() == 3);
    g_settings.prepare_shaders = 0;
    CHECK(pf_workers() == 2);
    cpus = 8;
}
#endif

/* Large warm caches take the parallel validation path. A bad source at any range boundary still cuts the file at
   that record, before any shader or pipeline after it is handed back. Mapping failure takes the same checked path. */
static void large_checks(void) {
    PFile pf;
    u32 loaded[2];
    remove(PATH);
    guest_bytes = 0;
    open_file(&pf, "parallel", 0x10, 0, loaded);
    size_t header = (size_t)pf.size, chunk = 1u << 20;
    u8* payload = calloc(1, chunk);
    CHECK(payload);
    const void* pieces[] = {payload};
    size_t sizes[] = {chunk};
    u64 check;
    for (unsigned i = 0; i < 9; i++) CHECK(!pf_append(&pf, PF_SOURCE, pieces, sizes, 1, &check));
    free(payload);
    add_shader(&pf, 0, 0x101);
    add_shader(&pf, 1, 0x102);
    add_pipe(&pf, 0, 0x101, 0, 0, 0, 0x102);
    close_file(&pf);
    size_t n = (size_t)file_size();
    u8* original = malloc(n);
    FILE* f = fopen(PATH, "rb");
    CHECK(original && f && fread(original, 1, n, f) == n);
    fclose(f);
    g_settings.prepare_shaders = 2;
    for (int fallback = 0; fallback < 2; fallback++) {
        fail_map = fallback;
        open_file(&pf, "parallel", 0x20, 0, loaded);
        CHECK(loaded[0] == 2 && loaded[1] == 1 && pf.size == n);
        check_shader(0, 0);
        check_shader(1, 1);
        check_pipe(0, 0, 0x20, 0, 0, 0, 0x21);
        close_file(&pf);
    }
    fail_map = 0;
    for (unsigned record = 0; record < 9; record += 4) {
        size_t at = header + record * (PF_REC + chunk), byte = at + PF_REC + chunk / 2;
        original[byte] ^= 1;
        f = fopen(PATH, "wb");
        CHECK(f && fwrite(original, 1, n, f) == n);
        fclose(f);
        original[byte] ^= 1;
        open_file(&pf, "parallel", 0x30, 0, loaded);
        CHECK(!loaded[0] && !loaded[1] && pf.size == at && file_size() == (long)at);
        close_file(&pf);
    }
    free(original);
    g_settings.prepare_shaders = 0;
    remove(PATH);
}

/* ---- records packed into units (PF_UNIT) */
#define UNIT_SPV 16384 /* the words of a units test shader: 64 KB, so that a unit closes every 32 or so */
#define UNIT_N   100   /* the shaders a units test writes first */
/* shader n of the units tests: its fields, reads and words from n, words that repeat as SPIR-V's do */
static void big_shader(int n, PfShader* s, u32* cbr, u32* spv) {
    memset(s, 0, sizeof *s);
    s->hash = 0x9E3779B97F4A7C15ull * (u64)(n + 1);
    s->stage = n % 2 ? ST_FS : ST_VS;
    s->clen = 0x200 + (u32)n;
    s->ncbr = (u32)n % 3;
    s->nspv = UNIT_SPV + (u32)n % 5;
    for (int i = 0; i < (int)s->ncbr * 4; i++) cbr[i] = (u32)(n * 1000 + i);
    for (u32 i = 0; i < s->nspv; i++) spv[i] = i == 0 ? 0x07230203u : (i % 9) * 0x10001u + (u32)n;
}
/* pipeline n's key in the units tests: n, then make_key's bytes */
static void unit_key(int n, u8* key) {
    make_key(n, key);
    memcpy(key, &n, sizeof n);
}
/* what a units test's reading handed back: the shaders in order, each as big_shader made it, and each pipeline's
   modules and key number; and the reads and words big_shader makes */
static struct {
    int nsh, npipe;
    u64 first; /* the module the first shader is made into */
    u64 vs[2 * UNIT_N], fs[2 * UNIT_N];
    int key[2 * UNIT_N];
    u32 cbr[8], spv[UNIT_SPV + 8];
} ug;
static u64 unit_load_shader(void* ctx, const PfShader* s, const u32* cbr, const u32* spv) {
    PfShader want;
    (void)ctx;
    big_shader(ug.nsh, &want, ug.cbr, ug.spv);
    CHECK(!memcmp(s, &want, sizeof want) && !memcmp(cbr, ug.cbr, want.ncbr * 16) &&
          !memcmp(spv, ug.spv, want.nspv * 4));
    return ug.first + (u64)ug.nsh++;
}
static void unit_load_pipe(void* ctx, const u64 modules[5], const void* key, u32 keylen) {
    u8 want[KEYB];
    int n;
    (void)ctx;
    memcpy(&n, key, sizeof n);
    unit_key(n, want);
    CHECK(ug.npipe < 2 * UNIT_N && keylen == KEYB && !memcmp(key, want, KEYB));
    ug.vs[ug.npipe] = modules[0];
    ug.fs[ug.npipe] = modules[4];
    ug.key[ug.npipe] = n;
    ug.npipe++;
}
/* the units tests' file opened: with PF_PACK_UNITS its records are held and saved as units, with 0 written as appended */
static void unit_open_as(PFile* pf, u64 first, u32 loaded[2], int pack) {
    PfLoad load = {unit_load_shader, unit_load_pipe, load_shipref, load_source, NULL, 0, NULL};
    memset(&ug, 0, sizeof ug);
    ug.first = first;
    memset(pf, 0, sizeof *pf);
    pm_init(&pf->lock);
    pf->pack = pack;
    pf_open(pf, PATH, "units key", 0, &load, loaded);
}
static void unit_open(PFile* pf, u64 first, u32 loaded[2]) { unit_open_as(pf, first, loaded, PF_PACK_UNITS); }
/* shaders from..to-1, made into modules 0x100000 + n, each with a pipeline of it and the shader before it (key n),
   the one before from made into module before (0 for none) */
static void unit_add(PFile* pf, int from, int to, u64 before) {
    for (int n = from; n < to; n++) {
        PfShader s;
        big_shader(n, &s, ug.cbr, ug.spv);
        pf_shader(pf, 0x100000 + (u64)n, &s, ug.cbr, ug.spv, NULL, NULL, NULL);
        if (n) {
            u64 m[5] = {n == from ? before : 0x100000 + (u64)n - 1, 0, 0, 0, 0x100000 + (u64)n};
            u8 key[KEYB];
            unit_key(n, key);
            pf_pipe(pf, m, key, KEYB);
        }
    }
}
/* a reading of shaders 0..nsh-1 and npipe of their pipelines, in order, each with the modules its shaders were made
   into (from ug.first) */
static void unit_check(int nsh, int npipe) {
    CHECK(ug.nsh == nsh && ug.npipe == npipe);
    for (int i = 0; i < ug.npipe; i++)
        CHECK(ug.key[i] > (i ? ug.key[i - 1] : 0) && ug.key[i] < nsh && ug.vs[i] == ug.first + (u64)ug.key[i] - 1 &&
              ug.fs[i] == ug.first + (u64)ug.key[i]);
}
/* the file's bytes, malloc'd, and their count */
static u8* file_bytes(size_t* n) {
    long size = file_size();
    u8* d = size > 0 ? malloc((size_t)size) : NULL;
    FILE* f = d ? fopen(PATH, "rb") : NULL;
    CHECK(f && fread(d, 1, (size_t)size, f) == (size_t)size);
    fclose(f);
    *n = (size_t)size;
    return d;
}
static void file_write(const u8* d, size_t n) {
    FILE* f = fopen(PATH, "wb");
    CHECK(f && fwrite(d, 1, n, f) == n);
    fclose(f);
}
/* the file's units: where each record starts (at most 16) and their count; tail: the shader records after the last
   (a save's units follow whatever records lay unpacked at the file's end) */
static int unit_list(const u8* d, size_t n, size_t at, u64* unit, int* tail) {
    int count = 0;
    *tail = 0;
    while (n - at >= PF_REC) {
        u32 type = pf_get32(d + at), len = pf_get32(d + at + 4);
        CHECK(len % 8 == 0 && len <= n - at - PF_REC);
        if (type == PF_UNIT) {
            CHECK(count < 16);
            unit[count++] = at;
            *tail = 0;
        } else
            *tail += type == PF_SHADER;
        at += PF_REC + len;
    }
    CHECK(at == n);
    return count;
}
/* the record at at given another check, for its payload as it now is */
static void recheck(u8* d, size_t at) {
    u64 h = snx_prep_check(pf_get32(d + at), d + at + PF_REC, pf_get32(d + at + 4));
    memcpy(d + at + 8, &h, 8);
}
/* a file of UNIT_N shaders, packed: its bytes, its header's size, its units and the shader and pipeline records each
   holds */
static u8* units_file(size_t* n, size_t* header, u64* unit, int* nunit, u32* shaders, u32* pipes) {
    PFile pf;
    u32 loaded[2];
    int tail;
    remove(PATH);
    unit_open(&pf, 0x10, loaded);
    *header = (size_t)pf.size;
    unit_add(&pf, 0, UNIT_N, 0);
    close_file(&pf);
    u8* d = file_bytes(n);
    *nunit = unit_list(d, *n, *header, unit, &tail);
    for (int i = 0; i < *nunit; i++) {
        shaders[i] = pf_get32(d + unit[i] + PF_REC + 12);
        pipes[i] = pf_get32(d + unit[i] + PF_REC + 8) - shaders[i];
    }
    return d;
}

/* records held while the file is open and saved as units when it closes (pf_save), read back in their order,
   unpacked, a pipeline's shaders in two units; what a later session appends is saved after them, and read back so too */
static void units_round_trip(void) {
    PFile pf;
    u32 loaded[2];
    u64 unit[16];
    int nunit, tail;
    size_t n, header, unpacked;
    u32 shaders[16], pipes[16], sum = 0;
    /* written as appended first, for its size */
    remove(PATH);
    unit_open_as(&pf, 0x10, loaded, 0);
    unit_add(&pf, 0, UNIT_N, 0);
    close_file(&pf);
    unpacked = (size_t)file_size();
    u8* d = units_file(&n, &header, unit, &nunit, shaders, pipes);
    unit_list(d, n, header, unit, &tail);
    for (int i = 0; i < nunit; i++) {
        sum += shaders[i];
        CHECK(i == nunit - 1 || pf_get32(d + unit[i] + PF_REC) >= PF_UNIT_BYTES);
    }
    /* units of PF_UNIT_BYTES of records and a last one of what was left, none unpacked, the file a fraction of them */
    CHECK(nunit >= 2 && sum == UNIT_N && tail == 0 && n * 4 < unpacked);
    CHECK(pf_get32(d + 8) == 3); /* the version */
    size_t last = (size_t)unit[nunit - 1] + PF_REC + pf_get32(d + unit[nunit - 1] + 4);
    free(d);
    /* unpacked one unit at a time, two (background preparation's workers) and eight at once (a loading screen's) */
    for (int way = 0; way < 3; way++) {
        cpus = way ? 8 : 1;
        g_settings.prepare_shaders = way == 2 ? 2 : 0;
        unit_open(&pf, 0x500, loaded);
        CHECK(loaded[0] == UNIT_N && loaded[1] == UNIT_N - 1 && pf.nsh == UNIT_N && pf.size == n);
        unit_check(UNIT_N, UNIT_N - 1);
        if (way < 2) close_file(&pf);
    }
    cpus = 8;
    g_settings.prepare_shaders = 0;
    CHECK(pf.open == last && pf.open == pf.size && !pf.held_n); /* the file's own bytes: nothing held yet */
    {
        const long before = file_size();
        unit_add(&pf, UNIT_N, UNIT_N + 1, ug.first + UNIT_N - 1);
        CHECK(file_size() == before && pf.held_n && pf.size == pf.open + pf.held_n); /* held: the file untouched */
    }
    unit_add(&pf, UNIT_N + 1, UNIT_N + 40, 0x100000 + UNIT_N);
    close_file(&pf);
    d = file_bytes(&n);
    CHECK(unit_list(d, n, header, unit, &tail) > nunit && tail == 0);
    free(d);
    unit_open(&pf, 0x900, loaded);
    CHECK(loaded[0] == UNIT_N + 40 && loaded[1] == UNIT_N + 39);
    unit_check(UNIT_N + 40, UNIT_N + 39);
    close_file(&pf);
    remove(PATH);
}

/* The session's records touch the file only when it is saved. UNIT_N + 40 shaders appended leave the file as it was
   opened; a session that ends with no save (a crash) leaves none of them for the next; pf_save writes them as units
   packed at zstd's highest level, smaller than level 1 packs them, and a second save with nothing new writes nothing;
   records appended after a save are held again and follow it at the next. With 4 MiB of memory for them, the shaders
   past it are not kept, what was held is saved all the same, and the next session reads it */
static void units_held(void) {
    PFile pf;
    u32 loaded[2];
    u64 unit[16];
    int tail;
    size_t n, header, level1 = 0;
    remove(PATH);
    unit_open(&pf, 0x10, loaded);
    header = (size_t)pf.size;
    unit_add(&pf, 0, UNIT_N + 40, 0);
    CHECK(pf.f && pf.nsh == UNIT_N + 40 && file_size() == (long)header && pf.open == header && pf.held_n > 6u << 20);
    fclose(pf.f); /* the process ends here */
    pf.f = NULL;
    free(pf.held);
    pf.held = NULL;
    pf.held_n = 0;
    close_file(&pf);
    unit_open(&pf, 0x500, loaded);
    CHECK(!loaded[0] && !loaded[1] && pf.size == header);
    unit_add(&pf, 0, UNIT_N, 0);
    pf_save(&pf, 0);
    CHECK(pf.f && !pf.held_n && pf.size == pf.open && file_size() == (long)pf.size && pf.size > header);
    const long saved = file_size();
    pf_save(&pf, 0); /* nothing new */
    CHECK(file_size() == saved);
    unit_add(&pf, UNIT_N, UNIT_N + 40, 0x100000 + UNIT_N - 1);
    CHECK(file_size() == saved && pf.held_n);
    close_file(&pf); /* saves */
    u8* d = file_bytes(&n);
    int units = unit_list(d, n, header, unit, &tail);
    CHECK(units >= 4 && tail == 0 && (long)n > saved);
    /* the first unit's frame against the same records at level 1 */
    {
        const u32 raw = pf_get32(d + unit[0] + PF_REC), packed = pf_get32(d + unit[0] + PF_REC + 4);
        u8* back = (u8*)malloc(raw);
        u8* again = (u8*)malloc(ZSTD_compressBound(raw));
        CHECK(back && again && ZSTD_decompress(back, raw, d + unit[0] + PF_REC + sizeof(PfUnit), packed) == raw);
        level1 = ZSTD_compress(again, ZSTD_compressBound(raw), back, raw, 1);
        CHECK(!ZSTD_isError(level1) && packed < level1);
        free(back);
        free(again);
    }
    free(d);
    unit_open(&pf, 0x900, loaded);
    CHECK(loaded[0] == UNIT_N + 40 && loaded[1] == UNIT_N + 39);
    unit_check(UNIT_N + 40, UNIT_N + 39);
    close_file(&pf);
    /* the memory's bound */
    remove(PATH);
    {
        PfLoad load = {unit_load_shader, unit_load_pipe, load_shipref, load_source, NULL, 0, NULL};
        memset(&ug, 0, sizeof ug);
        ug.first = 0x10;
        pf = (PFile){0};
        pm_init(&pf.lock);
        pf.pack = PF_PACK_UNITS;
        pf.held_max = 4u << 20;
        pf_open(&pf, PATH, "units key", 0, &load, loaded);
        unit_add(&pf, 0, UNIT_N, 0);
        CHECK(pf.f && pf.held_full && pf.nsh > 40 && pf.nsh < UNIT_N && pf.held_n <= 4u << 20);
        const u32 kept = pf.nsh;
        close_file(&pf);
        unit_open(&pf, 0x500, loaded);
        CHECK(loaded[0] == kept && pf.f);
        unit_add(&pf, (int)kept, (int)kept + 1, 0); /* a new session holds again */
        CHECK(pf.nsh == kept + 1);
        close_file(&pf);
    }
    /* where the file names none, the bound is an eighth of the machine's memory */
    CHECK(pf_held_share(1, 32ull << 30) == 4ull << 30 && pf_held_share(1, 3700ull << 20) == 3700ull << 17);
    CHECK(pf_held_share(0, 0) == 256u << 20 && pf_held_share(0, 32ull << 30) == 256u << 20);
    unit_open(&pf, 0x10, loaded);
    {
        SnxU64 total = 0;
        const int known = snx_memory_total(&total);
        CHECK(pf.held_max == pf_held_share(known, total));
    }
    close_file(&pf);
    remove(PATH);
}

#if !defined(_WIN32) /* where pf_save packs on threads, which the stop test below needs */
/* the raw bytes of the file's units from at on, as their PfUnit says, and their count */
static u64 units_raw(const u8* d, size_t n, size_t at, int* count) {
    u64 raw = 0;
    *count = 0;
    while (n - at >= PF_REC) {
        if (pf_get32(d + at) == PF_UNIT) {
            raw += pf_get32(d + at + PF_REC);
            ++*count;
        }
        at += PF_REC + pf_get32(d + at + 4);
    }
    return raw;
}
static void* save_thread(void* pf) {
    pf_save(pf, 0);
    return NULL;
}
#endif
/* A save says how far it is (pf_saving): 0 of 0 before one, and once done every byte packed and written. A stop asked
   before it starts writes nothing, the log saying the bytes not kept, and every save after it writes nothing either.
   A stop asked once some bytes are packed, wherever it lands, writes the units packed whole in their order and no
   other: the file reads back as their shaders and pipelines, the bytes kept are theirs, and the log says them and
   those not kept */
static void units_stop(void) {
    PFile pf;
    u32 loaded[2];
    u64 total, packed, kept;
    size_t header;
    remove(PATH);
    unit_open(&pf, 0x10, loaded);
    header = (size_t)pf.size;
    pf_saving(&pf, &total, &packed, &kept);
    CHECK(!total && !packed && !kept);
    unit_add(&pf, 0, UNIT_N, 0);
    const u64 held = pf.held_n;
    pf_save(&pf, 0);
    pf_saving(&pf, &total, &packed, &kept);
    CHECK(total == held && packed == held && kept == held && pf.size == pf.open && file_size() > (long)header);
    close_file(&pf);
    /* stopped before it starts */
    remove(PATH);
    unit_open(&pf, 0x10, loaded);
    unit_add(&pf, 0, UNIT_N, 0);
    const u64 held2 = pf.held_n;
    pf_save_stop(&pf);
    logged[0] = 0;
    pf_save(&pf, 0);
    pf_saving(&pf, &total, &packed, &kept);
    CHECK(total == held2 && !packed && !kept && file_size() == (long)header && pf.size == header);
    {
        char want[160];
        snprintf(want, sizeof want, "the save was stopped: 0.0 of the %.1f MiB", (double)held2 / 1048576.0);
        CHECK(strstr(logged, want) && strstr(logged, "(0 of ") && strstr(logged, "not kept for the next run"));
    }
    unit_add(&pf, UNIT_N, UNIT_N + 10, 0x100000 + UNIT_N - 1);
    close_file(&pf); /* a save after the stop */
    CHECK(file_size() == (long)header);
    unit_open(&pf, 0x500, loaded);
    CHECK(!loaded[0] && !loaded[1]);
    close_file(&pf);
#if !defined(_WIN32)
    /* stopped as it packs: on a thread of its own, packing on that one alone, the stop asked once a step into the
       round'th unit (or once the save is over) */
    cpus = 1;
    for (int round = 0; round < 4; round++) {
        pthread_t th;
        int units;
        remove(PATH);
        unit_open(&pf, 0x10, loaded);
        unit_add(&pf, 0, UNIT_N + 40, 0);
        const u64 held3 = pf.held_n;
        logged[0] = 0;
        CHECK(!pthread_create(&th, NULL, save_thread, &pf));
        do pf_saving(&pf, &total, &packed, &kept);
        while (packed < (u64)round * PF_UNIT_BYTES + PF_SAVE_STEP && !kept);
        pf_save_stop(&pf);
        pthread_join(th, NULL);
        pf_saving(&pf, &total, &packed, &kept);
        CHECK(total == held3 && kept <= held3 && kept <= packed);
        size_t n;
        u8* d = file_bytes(&n);
        CHECK(units_raw(d, n, header, &units) == kept);
        free(d);
        if (kept < held3) {
            char want[160];
            snprintf(want, sizeof want, "the save was stopped: %.1f of the %.1f MiB", (double)kept / 1048576.0,
                     (double)held3 / 1048576.0);
            CHECK(strstr(logged, want));
            snprintf(want, sizeof want, "the other %.1f MiB not kept", (double)(held3 - kept) / 1048576.0);
            CHECK(strstr(logged, want));
        } else
            CHECK(strstr(logged, "MiB of shaders and pipelines this session made saved as"));
        close_file(&pf);
        unit_open(&pf, 0x900, loaded);
        /* the shaders of the units written, and their pipelines: each shader's but the first's, and the last one's
           when a unit ended between that shader and its pipeline */
        CHECK(loaded[0] == (u32)ug.nsh && loaded[1] == (u32)ug.npipe);
        CHECK(ug.nsh ? ug.npipe == ug.nsh - 1 || ug.npipe == ug.nsh - 2 : !ug.npipe);
        unit_check(ug.nsh, ug.npipe);
        CHECK(kept == held3 ? ug.nsh == UNIT_N + 40 : ug.nsh < UNIT_N + 40);
        close_file(&pf);
    }
    cpus = 8;
#endif
    remove(PATH);
}

/* a file opened to be written as it is appended to (PFile.pack 0, as an older version's with nothing packed): no
   unit is made; a file with units is read whole and what is appended after its units is written as it is; opened to
   hold and save again, the unpacked records stay where they are and what the session makes is saved as a unit
   after them */
static void units_off(void) {
    PFile pf;
    u32 loaded[2], shaders[16], pipes[16];
    u64 unit[16];
    int nunit, tail, tail0;
    size_t n, header;
    remove(PATH);
    unit_open_as(&pf, 0x10, loaded, 0);
    header = (size_t)pf.size;
    unit_add(&pf, 0, UNIT_N, 0);
    CHECK(pf.open == 0);
    close_file(&pf);
    u8* d = file_bytes(&n);
    CHECK(unit_list(d, n, header, unit, &tail) == 0 && tail == UNIT_N);
    free(d);
    /* a packed file, read and appended to with packing off */
    d = units_file(&n, &header, unit, &nunit, shaders, pipes);
    unit_list(d, n, header, unit, &tail0);
    free(d);
    unit_open_as(&pf, 0x500, loaded, 0);
    CHECK(loaded[0] == UNIT_N && loaded[1] == UNIT_N - 1 && pf.open == 0);
    unit_check(UNIT_N, UNIT_N - 1);
    unit_add(&pf, UNIT_N, UNIT_N + 40, ug.first + UNIT_N - 1);
    close_file(&pf);
    d = file_bytes(&n);
    CHECK(unit_list(d, n, header, unit, &tail) == nunit && tail == tail0 + 40);
    free(d);
    /* held and saved again: everything read, and the session's record a unit after the unpacked ones */
    unit_open(&pf, 0x900, loaded);
    CHECK(loaded[0] == UNIT_N + 40 && loaded[1] == UNIT_N + 39 && pf.open > header);
    unit_check(UNIT_N + 40, UNIT_N + 39);
    unit_add(&pf, UNIT_N + 40, UNIT_N + 41, ug.first + UNIT_N + 39);
    close_file(&pf);
    d = file_bytes(&n);
    CHECK(unit_list(d, n, header, unit, &tail) == nunit + 1 && tail == 0);
    free(d);
    unit_open(&pf, 0xD00, loaded);
    CHECK(loaded[0] == UNIT_N + 41 && loaded[1] == UNIT_N + 40);
    unit_check(UNIT_N + 41, UNIT_N + 40);
    close_file(&pf);
    remove(PATH);
}

/* ---- a shipped file's shaders packed alone (PF_ZSHADER, compress_prepared_shaders) */
/* the packed record at at of the file's bytes d, its PfZip's raw and packed bytes moved by draw and dpacked and its
   frame's first byte flipped when flip, given a check made again, so that only the unpacking can tell */
static void zip_damage(u8* d, u64 at, int draw, int dpacked, int flip) {
    u8* z = d + at + PF_REC + sizeof(PfShader);
    u32 raw = pf_get32(z) + (u32)draw, packed = pf_get32(z + 4) + (u32)dpacked;
    memcpy(z, &raw, 4);
    memcpy(z + 4, &packed, 4);
    if (flip) z[sizeof(PfZip)] ^= 0x5A; /* the frame's magic number */
    recheck(d, (size_t)at);
}
/* a shader packed alone and one too small to pack written as it is, read back as they were written, the packed one
   through a buffer of pf_payload's; a reading hands the packed one over by its type, with its PfShader as it is;
   a packed one whose sizes or frame are wrong under a check made again doesn't unpack, and one whose bytes changed
   doesn't check out; with packing off, what is appended is written as it is and the packed one still reads */
static void zipped(void) {
    PFile pf = {0};
    PfShader s, small;
    u32 cbr[8], spv[16], len = 0, raw;
    u64 at[3], check = 0;
    const u8* p;
    u8 *owned, *d;
    size_t n;
    remove(PATH);
    pm_init(&pf.lock);
    pf.pack = PF_PACK_SHADERS;
    pf_open_mapped(&pf, PATH, "zipped key", each_rec, NULL);
    pf_unseal(&pf);
    big_shader(3, &s, ug.cbr, ug.spv);
    raw = s.ncbr * 16 + s.nspv * 4;
    at[0] = pf_shader(&pf, 0, &s, ug.cbr, ug.spv, NULL, NULL, NULL);
    make_shader(2, &small, cbr, spv);
    at[1] = pf_shader(&pf, 0, &small, cbr, spv, NULL, NULL, NULL);
    pf_seal(&pf);
    CHECK(at[0] && at[1] > at[0] && pf.view.data);
    CHECK(pf_get32(pf.view.data + at[0]) == PF_ZSHADER && at[1] - at[0] - PF_REC < (sizeof s + raw) / 4);
    CHECK(pf_get32(pf.view.data + at[1]) == PF_SHADER); /* the frame would outweigh its few words */
    p = pf_payload(&pf, at[0], &len, &check, &owned);
    CHECK(p && owned == p && len == sizeof s + raw && !memcmp(p, &s, sizeof s) &&
          !memcmp(p + sizeof s, ug.cbr, (size_t)s.ncbr * 16) &&
          !memcmp(p + sizeof s + (size_t)s.ncbr * 16, ug.spv, (size_t)s.nspv * 4) &&
          check == pf_get64(pf.view.data + at[0] + 8));
    free(owned);
    p = pf_payload(&pf, at[1], &len, &check, &owned);
    CHECK(p && !owned && !memcmp(p, &small, sizeof small));
    plat_file_unmap(&pf.view);
    /* read again: the packed one by its type, its PfShader as it is for the index */
    memset(&each_got, 0, sizeof each_got);
    pf_open_mapped(&pf, PATH, "zipped key", each_rec, NULL);
    CHECK(each_got.n == 2 && each_got.type[0] == PF_ZSHADER && each_got.at[0] == at[0] &&
          each_got.type[1] == PF_SHADER && pf.size == (u64)file_size() &&
          !memcmp(pf.view.data + at[0] + PF_REC, &s, sizeof s));
    /* packing off: appended as it is, and the packed one still reads */
    pf.pack = 0;
    pf_unseal(&pf);
    big_shader(4, &s, ug.cbr, ug.spv);
    at[2] = pf_shader(&pf, 0, &s, ug.cbr, ug.spv, NULL, NULL, NULL);
    pf_seal(&pf);
    CHECK(at[2] > at[1] && pf_get32(pf.view.data + at[2]) == PF_SHADER);
    p = pf_payload(&pf, at[0], &len, &check, &owned);
    CHECK(p && owned && len == sizeof s + raw);
    free(owned);
    p = pf_payload(&pf, at[2], &len, &check, &owned);
    CHECK(p && !owned && !memcmp(p, &s, sizeof s));
    plat_file_unmap(&pf.view);
    /* sizes or a frame that don't hold, under a check made again: not unpacked, and the log says the sizes it
       found; bytes changed: no check */
    u32 packed;
    for (int way = 0; way < 4; way++) {
        char want[160];
        d = file_bytes(&n);
        packed = pf_get32(d + at[0] + PF_REC + sizeof s + 4);
        if (way == 0) zip_damage(d, at[0], 8, 0, 0);  /* more bytes than its reads and SPIR-V */
        if (way == 1) zip_damage(d, at[0], 0, -8, 0); /* the frame cut short */
        if (way == 2) zip_damage(d, at[0], 0, 0, 1);  /* not a zstd frame */
        if (way == 3) d[at[0] + PF_REC + sizeof s + sizeof(PfZip) + 16] ^= 0x5A;
        file_write(d, n);
        free(d);
        memset(&each_got, 0, sizeof each_got);
        pf_open_mapped(&pf, PATH, "zipped key", each_rec, NULL);
        logged[0] = 0;
        CHECK(each_got.n == 3 && !pf_payload(&pf, at[0], &len, &check, &owned) && !owned);
        if (way == 0) snprintf(want, sizeof want, "says %u bytes packed to %u,", raw + 8, packed);
        if (way == 1) snprintf(want, sizeof want, "says %u bytes packed to %u,", raw, packed - 8);
        if (way == 2) snprintf(want, sizeof want, "does not unpack to its %u bytes: zstd: ", raw);
        CHECK(way == 3 ? !logged[0] : strstr(logged, want) != NULL);
        CHECK(pf_payload(&pf, at[2], &len, &check, &owned));
        plat_file_unmap(&pf.view);
        d = file_bytes(&n); /* put back */
        if (way == 0) zip_damage(d, at[0], -8, 0, 0);
        if (way == 1) zip_damage(d, at[0], 0, 8, 0);
        if (way == 2) zip_damage(d, at[0], 0, 0, 1);
        if (way == 3) d[at[0] + PF_REC + sizeof s + sizeof(PfZip) + 16] ^= 0x5A;
        file_write(d, n);
        free(d);
    }
    pf_open_mapped(&pf, PATH, "zipped key", each_rec, NULL);
    p = pf_payload(&pf, at[0], &len, &check, &owned);
    CHECK(p && owned); /* put back whole */
    free(owned);
    plat_file_unmap(&pf.view);
    pm_destroy(&pf.lock);
    remove(PATH);
}

/* a file cut inside a unit, as by a crash while a save wrote it: the reading stops before it, the file goes on from
   the units before, and what is appended then is read back after them */
static void units_cut(void) {
    PFile pf;
    u32 loaded[2], shaders[16], pipes[16];
    u64 unit[16];
    int nunit;
    size_t n, header;
    u8* d = units_file(&n, &header, unit, &nunit, shaders, pipes);
    size_t at = (size_t)unit[1], len = pf_get32(d + at + 4);
    file_write(d, at + PF_REC + len / 2);
    unit_open(&pf, 0x20, loaded);
    CHECK(loaded[0] == shaders[0] && pf.size == at && file_size() == (long)at && pf.open == at);
    unit_check((int)shaders[0], (int)pipes[0]);
    unit_add(&pf, (int)shaders[0], UNIT_N, ug.first + shaders[0] - 1);
    close_file(&pf);
    unit_open(&pf, 0x30, loaded);
    CHECK(loaded[0] == UNIT_N);
    unit_check(UNIT_N, (int)(pipes[0] + UNIT_N - shaders[0]));
    close_file(&pf);
    /* the last unit, the save's smaller one, cut short by 8 bytes: the units before it are back, the file goes on
       from them, and what a session then makes is saved after them */
    free(d);
    d = units_file(&n, &header, unit, &nunit, shaders, pipes);
    file_write(d, n - 8);
    u32 sh = 0, pi = 0;
    for (int i = 0; i < nunit - 1; i++) {
        sh += shaders[i];
        pi += pipes[i];
    }
    unit_open(&pf, 0x40, loaded);
    CHECK(loaded[0] == sh && loaded[1] == pi && sh < UNIT_N && pf.size == unit[nunit - 1] && pf.open == pf.size);
    CHECK(file_size() == (long)unit[nunit - 1]);
    unit_add(&pf, (int)sh, UNIT_N + 40, ug.first + sh - 1);
    close_file(&pf);
    free(d);
    d = file_bytes(&n);
    int tail;
    CHECK(unit_list(d, n, header, unit, &tail) > nunit - 1 && tail == 0);
    unit_open(&pf, 0x80, loaded);
    CHECK(loaded[0] == UNIT_N + 40);
    unit_check(UNIT_N + 40, (int)(pi + UNIT_N + 40 - sh));
    close_file(&pf);
    free(d);
    remove(PATH);
}

/* a unit that doesn't check out or doesn't hold what it says: the reading stops before it, none of its records
   handed back, and the file is cut there */
static void units_bad(void) {
    PFile pf;
    u32 loaded[2], shaders[16], pipes[16];
    u64 unit[16];
    int nunit;
    size_t n, header;
    u8* d = units_file(&n, &header, unit, &nunit, shaders, pipes);
    size_t at = (size_t)unit[1];
    PfUnit u;
    memcpy(&u, d + at + PF_REC, sizeof u);
    for (int how = 0; how < 5; how++) {
        u8* bad = malloc(n);
        size_t size = n;
        CHECK(bad);
        memcpy(bad, d, n);
        if (how == 0) /* a byte of the frame changed on disk: its check fails */
            bad[at + PF_REC + sizeof u + u.packed / 2] ^= 0x10;
        else if (how == 4) /* its check changed on disk: the frame unpacks, but the record doesn't check out */
            bad[at + 8] ^= 0x10;
        else if (how == 1 || how == 2) { /* checks out, but unpacks to fewer bytes, or holds another count */
            PfUnit v = u;
            if (how == 1)
                v.raw += 8;
            else
                v.records++;
            memcpy(bad + at + PF_REC, &v, sizeof v);
            recheck(bad, at);
        } else { /* a record in it changed before it was packed: the unit checks out, the record doesn't */
            u8* raw = malloc(u.raw);
            size_t bound = ZSTD_compressBound(u.raw), packed, len;
            CHECK(raw && ZSTD_decompress(raw, u.raw, d + at + PF_REC + sizeof u, u.packed) == u.raw);
            raw[PF_REC + 8] ^= 1; /* the first record's payload */
            free(bad);
            bad = calloc(1, at + PF_REC + sizeof u + bound + 8);
            CHECK(bad);
            memcpy(bad, d, at);
            packed = ZSTD_compress(bad + at + PF_REC + sizeof u, bound, raw, u.raw, 3);
            CHECK(!ZSTD_isError(packed));
            PfUnit v = u;
            v.packed = (u32)packed;
            memcpy(bad + at + PF_REC, &v, sizeof v);
            len = sizeof v + ((packed + 7) & ~(size_t)7);
            u32 type = PF_UNIT, len32 = (u32)len;
            memcpy(bad + at, &type, 4);
            memcpy(bad + at + 4, &len32, 4);
            recheck(bad, at);
            size = at + PF_REC + len; /* the records after it dropped */
            free(raw);
        }
        file_write(bad, size);
        free(bad);
        unit_open(&pf, 0x60, loaded);
        CHECK(loaded[0] == shaders[0] && ug.nsh == (int)shaders[0] && pf.size == at && file_size() == (long)at);
        unit_check((int)shaders[0], (int)pipes[0]);
        close_file(&pf);
    }
    free(d);
    remove(PATH);
}

/* d (n bytes) with its records in [from, to) packed as one unit, as pf_pack writes one: malloc'd, its bytes in *m */
static u8* pack_records(const u8* d, size_t n, size_t from, size_t to, size_t* m) {
    size_t bound = ZSTD_compressBound(to - from), packed;
    u8* out = calloc(1, n + PF_REC + sizeof(PfUnit) + bound + 8);
    PfUnit u = {(u32)(to - from), 0, 0, 0};
    u32 type = PF_UNIT, len;
    CHECK(out);
    for (size_t at = from; at < to; at += PF_REC + pf_get32(d + at + 4)) {
        u.records++;
        u.shaders += pf_get32(d + at) == PF_SHADER || pf_get32(d + at) == PF_SHIPREF;
    }
    memcpy(out, d, from);
    packed = ZSTD_compress(out + from + PF_REC + sizeof u, bound, d + from, to - from, 3);
    CHECK(!ZSTD_isError(packed));
    u.packed = (u32)packed;
    memcpy(out + from + PF_REC, &u, sizeof u);
    len = (u32)(sizeof u + ((packed + 7) & ~(size_t)7));
    memcpy(out + from, &type, 4);
    memcpy(out + from + 4, &len, 4);
    recheck(out, from);
    memcpy(out + from + PF_REC + len, d + to, n - to);
    *m = from + PF_REC + len + n - to;
    return out;
}
/* units that part a source from the shader record it stands before: a reading and a rebuild pair them across
   the two */
static void units_split_source(void) {
    PFile pf;
    u32 loaded[2];
    size_t n, m, at, prev = 0;
    remove(PATH);
    guest_bytes = 6;
    open_file(&pf, "guest;build one", 0x10, 0, loaded);
    at = (size_t)pf.size;
    add_sourced(&pf, 0, 0x8001, 0);
    add_sourced(&pf, 2, 0x8003, 1);
    add_pipe(&pf, 0, 0x8001, 0, 0, 0, 0x8003);
    close_file(&pf);
    u8* d = file_bytes(&n);
    size_t header = at;
    for (int i = 0; i < 3; i++) { /* source 0, shader 0, source 2 */
        prev = at;
        at += PF_REC + pf_get32(d + at + 4);
    }
    CHECK(pf_get32(d + prev) == PF_SOURCE && pf_get32(d + at) == PF_SHADER);
    u8* tail = pack_records(d, n, at, n, &m); /* shader 2 and the pipeline */
    u8* split = pack_records(tail, m, header, at, &m);
    CHECK(pf_get32(split + header) == PF_UNIT &&
          pf_get32(split + header + PF_REC + pf_get32(split + header + 4)) == PF_UNIT);
    file_write(split, m);
    free(tail);
    free(split);
    free(d);
    open_file(&pf, "guest;build one", 0x20, 0, loaded);
    CHECK(loaded[0] == 2 && loaded[1] == 1 && pf.size == m);
    check_pipe(0, 0, 0x20, 0, 0, 0, 0x21);
    close_file(&pf);
    memset(&source_got, 0, sizeof source_got);
    source_module = 0x30;
    rebuilding = &pf;
    open_file(&pf, "guest;build two", 0x90, 0, loaded);
    CHECK(source_got.n == 2 && source_got.shader[0] == 0 && source_got.shader[1] == 2 && loaded[0] == 2 &&
          loaded[1] == 1);
    check_pipe(0, 0, 0x30, 0, 0, 0, 0x31);
    close_file(&pf);
    rebuilding = NULL;
    guest_bytes = 0;
    remove(PATH);
}

/* the version before units, whose records are this one's unpacked: rebuilt from its sources into a file of this
   version, its pipelines made again. Version 1, before the sources: started over */
static void old_versions(void) {
    PFile pf;
    u32 loaded[2], v;
    size_t n, was;
    remove(PATH);
    guest_bytes = 6;
    open_file(&pf, "guest;build one", 0x10, 0, loaded);
    add_sourced(&pf, 0, 0x8001, 0);
    add_sourced(&pf, 2, 0x8003, 1);
    add_pipe(&pf, 0, 0x8001, 0, 0, 0, 0x8003);
    close_file(&pf);
    u8* d = file_bytes(&was);
    v = 2;
    memcpy(d + 8, &v, 4);
    /* the same build's key, and another build's: the version tells the file apart, and it is rebuilt */
    for (int key = 0; key < 2; key++) {
        file_write(d, was);
        memset(&source_got, 0, sizeof source_got);
        source_module = 0x30;
        rebuilding = &pf;
        open_file(&pf, key ? "guest;build two" : "guest;build one", 0x90, 0, loaded);
        CHECK(source_got.n == 2 && source_got.shader[0] == 0 && source_got.shader[1] == 2 && got.nsh == 0);
        CHECK(loaded[0] == 2 && loaded[1] == 1 && got.npipe == 1);
        check_pipe(0, 0, 0x30, 0, 0, 0, 0x31);
        close_file(&pf);
        u8* now = file_bytes(&n);
        CHECK(pf_get32(now + 8) == PF_VERSION);
        free(now);
    }
    rebuilding = NULL;
    /* version 1: started over, its sources not looked at */
    v = 1;
    memcpy(d + 8, &v, 4);
    file_write(d, was);
    memset(&source_got, 0, sizeof source_got);
    open_file(&pf, "guest;build two", 0xA0, 0, loaded);
    CHECK(source_got.n == 0 && loaded[0] == 0 && loaded[1] == 0 && file_size() == (long)pf.size && pf.size < was);
    close_file(&pf);
    free(d);
    guest_bytes = 0;
    remove(PATH);
}

/* each driver's own file: open path with key, as open_file does PATH */
static void open_path(PFile* pf, const char* path, const char* key, u32 loaded[2]) {
    static PfLoad load;
    load.shader = load_shader;
    load.pipe = load_pipe;
    load.shipref = load_shipref;
    load.source = load_source;
    load.ctx = &load;
    load.rebuild = 0;
    load.cspipe = load_cspipe;
    memset(&got, 0, sizeof got);
    got.next_module = 0xD0;
    memset(pf, 0, sizeof *pf);
    pm_init(&pf->lock);
    pf->pack = PF_PACK_UNITS;
    pf_open(pf, path, key, 0, &load, loaded);
}
static long path_size(const char* path) {
    FILE* f = fopen(path, "rb");
    long n = -1;
    if (f && !fseek(f, 0, SEEK_END)) n = ftell(f);
    if (f) fclose(f);
    return n;
}
/* A driver keeps a file of its own (pipeline.c): a game run with the system's driver, then with a package's, then with
   the system's again finds the system's shaders, where one file for both started over at each change, and the line
   says what of the key differed, with both values. The file every driver shared before is copied to a driver's the
   first time, and kept as it was */
static void driver_files(void) {
    const char* key_a = "guest=5 gpu=5143:44050001 features=aaaa caps=11; ScarletNX one driver=100 sizes=1";
    const char* key_b = "guest=5 gpu=5143:44050001 features=bbbb caps=11; ScarletNX one driver=200 sizes=1";
    const char* legacy = "pipeline_file_test.legacy.vkshaders";
    char tag_a[SNX_VK_DRIVER_TAG], tag_b[SNX_VK_DRIVER_TAG], small[12], a[256], b[256], c[256];
    PFile pf;
    u32 loaded[2];
    u64 bytes = 0;
    char why[128];
    snx_vk_driver_tag(tag_a, sizeof tag_a, 8, 0x5143, 0x44050001, ""); /* Qualcomm's, the system's */
    snx_vk_driver_tag(tag_b, sizeof tag_b, 18, 0x5143, 0x44050001, "mainline turnip/V32"); /* Turnip, a package */
    CHECK(!strcmp(tag_a, "d8-5143-44050001"));
    CHECK(!strcmp(tag_b, "d18-5143-44050001-mainline_turnip_V32"));
    snx_vk_driver_tag(small, sizeof small, 18, 0x5143, 0x44050001, "pkg");
    CHECK(strlen(small) == sizeof small - 1);
    /* a buffer the driver's part fills to its last byte: the package finds no room, and nothing is written past it */
    char exact[20];
    memset(exact, 0x7f, sizeof exact);
    snx_vk_driver_tag(exact, 18, 18, 0x5143, 0x44050001, "pkg");
    CHECK(!strcmp(exact, "d18-5143-44050001") && exact[18] == 0x7f && exact[19] == 0x7f);
    snx_vk_driver_tag(exact, 19, 18, 0x5143, 0x44050001, "pkg");
    CHECK(!strcmp(exact, "d18-5143-44050001") && exact[19] == 0x7f);
    snx_vk_driver_tag(exact, 20, 18, 0x5143, 0x44050001, "pkg");
    CHECK(!strcmp(exact, "d18-5143-44050001-p"));
    snx_vk_driver_path(a, sizeof a, ".", "pipeline_file_test", tag_a, ".vkshaders");
    snx_vk_driver_path(b, sizeof b, ".", "pipeline_file_test", tag_b, ".vkshaders");
    snx_vk_driver_path(c, sizeof c, ".", "pipeline_file_test", "d3-1002-000073df", ".vkshaders");
    CHECK(!strcmp(a, "./pipeline_file_test.d8-5143-44050001.vkshaders"));
    remove(a);
    remove(b);
    remove(c);
    remove(legacy);
    /* the system's driver, then the package's, then the system's again */
    open_path(&pf, a, key_a, loaded);
    CHECK(loaded[0] == 0 && pf.f);
    add_shader(&pf, 0, 0x1111);
    close_file(&pf);
    open_path(&pf, b, key_b, loaded);
    CHECK(loaded[0] == 0 && pf.f);
    add_shader(&pf, 1, 0x2222);
    close_file(&pf);
    open_path(&pf, a, key_a, loaded);
    CHECK(loaded[0] == 1 && got.nsh == 1);
    check_shader(0, 0);
    close_file(&pf);
    open_path(&pf, b, key_b, loaded);
    CHECK(loaded[0] == 1 && got.nsh == 1);
    check_shader(0, 1);
    close_file(&pf);
    /* the system driver's file opened with the package's key, as the one file for both was: started over, saying
       which fields differ and their values in the file and now */
    logged[0] = 0;
    open_path(&pf, a, key_b, loaded);
    CHECK(loaded[0] == 0);
    CHECK(strstr(logged, "started over: its key differs from this GPU's, driver's and build's (features aaaa in the "
                         "file, bbbb now; driver 100 in the file, 200 now)"));
    close_file(&pf);
    /* a key's build has spaces, and the guest part and the rest both name sizes: each is compared with its own */
    CHECK(snx_prep_key_diff(why, sizeof why, key_a, strlen(key_a), key_a) == 0 && !why[0]);
    CHECK(snx_prep_key_diff(why, sizeof why, key_a, strlen(key_a),
                            "guest=5 gpu=5143:44050001 features=aaaa caps=11; ScarletNX two driver=100 sizes=1") == 1 &&
          !strcmp(why, "build ScarletNX one in the file, ScarletNX two now"));
    CHECK(snx_prep_key_diff(why, sizeof why, "a=1 b=2", 7, "a=1 c=3") == 2 &&
          !strcmp(why, "b 2 in the file, none now; c none in the file, 3 now"));
    /* the shared file of before, made by the system's driver: copied once to a driver's file, left as it was */
    open_path(&pf, legacy, key_a, loaded);
    add_shader(&pf, 2, 0x3333);
    close_file(&pf);
    long legacy_size = path_size(legacy);
    CHECK(pf_adopt(c, legacy, &bytes, why, sizeof why) == 1 && bytes == (u64)legacy_size);
    CHECK(path_size(c) == legacy_size && path_size(legacy) == legacy_size);
    open_path(&pf, c, key_a, loaded);
    CHECK(loaded[0] == 1);
    check_shader(0, 2);
    close_file(&pf);
    CHECK(pf_adopt(c, legacy, &bytes, why, sizeof why) == 0 && bytes == 0); /* the driver's own file is there */
    remove(legacy);
    remove(b);
    CHECK(pf_adopt(b, legacy, &bytes, why, sizeof why) == 0 && path_size(b) < 0); /* nothing to copy */
    remove(a);
    remove(c);
}

/* the key's words for what a build's commit does not name. A clean commit names one source: none of them, whatever the
   program is, where the translator's flags are a normal build's. A tree with changes and a build outside git
   ("unknown") have one commit for every build of them: the program's bytes, so that two of them have two keys and one
   build on two copies of itself has one. Other flags are a word of their own, for any commit */
static void check_build_words(void) {
    static const u8 one[] = "one program", again[] = "one program", two[] = "another program";
    static const char* const clean[] = {"7092858", "7092858c59",     "dirty",    "-dirt", "unknown2",
                                        "unknow",  "7092858-dirtyx", "-dirty 1", ""};
    static const char* const unnamed[] = {"7092858-dirty", "-dirty", "unknown", "unknown-dirty"};
    const PFileMap m1 = {.data = one, .size = sizeof one}, m2 = {.data = again, .size = sizeof again},
                   m3 = {.data = two, .size = sizeof two};
    char words[64], other[64], want[64], flagged[96];
    for (size_t i = 0; i < sizeof clean / sizeof *clean; i++) {
        memset(words, 'x', sizeof words);
        CHECK(!pf_build_unnamed(clean[i]));
        pf_build_words(words, sizeof words, clean[i], "", &m1);
        CHECK(!words[0]);
        pf_build_words(words, sizeof words, clean[i], "0123456789abcdef", &m1);
        CHECK(!strcmp(words, " flags=0123456789abcdef"));
        pf_build_words(other, sizeof other, clean[i], "0123456789abcde0", &m1);
        CHECK(strcmp(words, other) != 0);
    }
    snprintf(want, sizeof want, " exe=%016llx", (unsigned long long)vk_hash(one, sizeof one));
    for (size_t i = 0; i < sizeof unnamed / sizeof *unnamed; i++) {
        CHECK(pf_build_unnamed(unnamed[i]));
        pf_build_words(words, sizeof words, unnamed[i], "", &m1);
        CHECK(!strcmp(words, want));
        pf_build_words(other, sizeof other, unnamed[i], "", &m2); /* the same bytes in another copy */
        CHECK(!strcmp(words, other));
        pf_build_words(other, sizeof other, unnamed[i], "", &m3);
        CHECK(strcmp(words, other) != 0);
        memset(other, 'x', sizeof other);
        pf_build_words(other, sizeof other, unnamed[i], "", NULL); /* it can't be read: no word, as pf_key warns */
        CHECK(!other[0]);
        pf_build_words(other, sizeof other, unnamed[i], "fedcba9876543210", &m1); /* with other flags too, both words */
        snprintf(flagged, sizeof flagged, "%s flags=fedcba9876543210", want);
        CHECK(!strcmp(other, flagged));
    }
}

/* bytes_stable's records: twelve shaders of the shipped file named (PF_SHIPREF), each with a compute pipeline of a
   64 KiB program, and a pipeline of each but the first with the one before it. Each is a record another build reads
   (pf_retake); none holds ShaderInfo. A program is 8-byte instructions of 64 kinds in an order an LCG picks, as code
   repeats its instructions: zstd packs it apart at each level up to 19, past which a unit of PF_UNIT_BYTES packs the
   same */
#define BYTES_CODE (64u << 10)
static void bytes_records(PFile* pf) {
    static u8 code[BYTES_CODE + 32];
    for (u32 k = 0; k < 12; k++) {
        const PfCsPipe c = {0x1122334455667788ull + k, 64, 2, 1, 4096, 0x1230, k % 3, 24 + k, BYTES_CODE + k % 5 * 8};
        u32 cbr[8] = {0};
        u8 key[KEYB];
        pf_shipref(pf, 0x100000 + (u64)k, 0x10000 * (u64)(k + 1), 0x9E3779B97F4A7C15ull * (u64)(k + 1));
        for (u32 i = 0; i < c.ncbr * 4; i++) cbr[i] = k * 1000 + i;
        u64 x = 0x9E3779B97F4A7C15ull * (k + 1);
        for (u32 i = 0; i < c.ncode; i += 8) {
            x = x * 6364136223846793005ull + 1442695040888963407ull;
            const u64 insn = 0xD6E8FEB86659FD93ull * ((x >> 58) + 1);
            memcpy(code + i, &insn, sizeof insn);
        }
        make_key((int)k, key);
        pf_cspipe(pf, &c, cbr, key, code);
        if (k) {
            const u64 m[5] = {0x100000 + (u64)k - 1, 0, 0, 0, 0x100000 + (u64)k};
            unit_key((int)k, key);
            pf_pipe(pf, m, key, KEYB);
        }
    }
}
static u64 fnv1a(u64 h, const void* p, size_t n) {
    for (size_t i = 0; i < n; i++) h = (h ^ ((const u8*)p)[i]) * 0x100000001B3ull;
    return h;
}
/* The bytes the format makes, byte for byte: bytes_records written as they come (pack 0) and held and saved as zstd
   units (PF_PACK_UNITS), and the units tests' first twelve shaders' reads and words packed alone as PF_PACK_SHADERS
   packs them (pf_zip: its PfZip and frame), every one the same bytes from one version of the code to the next: the
   FNV-1a of each as the format last changed. No PF_SHADER record is among them: its PfShader holds ShaderInfo whole,
   which is the build's own (the key's build part holds its size, pf_key), and a file of another build is rebuilt from
   its sources, its shader records never read (pf_retake), so a field the translator adds to ShaderInfo changes no
   format */
static void bytes_stable(void) {
    static const char* const what[3] = {"the file written as its records come", "the file saved as units",
                                        "the shaders packed alone"};
    static const u64 pinned[3] = {0x2CB455B8DF2DA97Eull, 0xB1EFC62541A24008ull, 0x27F122F36BB4F3FDull};
    u64 hash[3];
    size_t bytes[3] = {0}, hsize = 0;
    int same = 1;
    u8* head = pf_header("units key", &hsize);
    CHECK(head);
    free(head);
    for (int f = 0; f < 2; ++f) {
        PFile pf;
        u32 loaded[2];
        remove(PATH);
        unit_open_as(&pf, 0x200000, loaded, f ? PF_PACK_UNITS : 0);
        bytes_records(&pf);
        close_file(&pf);
        u8* d = file_bytes(&bytes[f]);
        /* each record whole and of bytes_records' kinds, or a unit of them */
        for (size_t at = hsize; at < bytes[f];) {
            u32 type, len;
            CHECK(snx_prep_record(d, at, bytes[f], &type, &len));
            CHECK(type == PF_SHIPREF || type == PF_CSPIPE || type == PF_PIPE || (f && type == PF_UNIT));
            at += PF_REC + len;
        }
        hash[f] = fnv1a(0xCBF29CE484222325ull, d, bytes[f]);
        free(d);
    }
    hash[2] = 0xCBF29CE484222325ull;
    for (int n = 0; n < 12; n++) {
        PfShader s;
        PfZip z;
        big_shader(n, &s, ug.cbr, ug.spv);
        u8* frame = pf_zip(&s, ug.cbr, ug.spv, &z);
        CHECK(frame);
        const size_t padded = ((size_t)z.packed + 7) & ~(size_t)7;
        hash[2] = fnv1a(fnv1a(hash[2], &z, sizeof z), frame, padded);
        bytes[2] += sizeof z + padded;
        free(frame);
    }
    for (int i = 0; i < 3; ++i)
        if (hash[i] != pinned[i]) {
            fprintf(stderr, "pipeline_file: %s: %zu bytes of FNV-1a 0x%016llX, not the pinned 0x%016llX\n", what[i],
                    bytes[i], (unsigned long long)hash[i], (unsigned long long)pinned[i]);
            same = 0;
        }
    CHECK(same);
    remove(PATH);
}

int main(void) {
    PFile pf;
    u32 loaded[2];
    long whole, header;
    remove(PATH);
    check_build_words();
    bytes_stable();

    /* a first run: no file, records written as shaders and pipelines are made */
    open_file(&pf, "key one", 0xA0, 0, loaded);
    CHECK(loaded[0] == 0 && loaded[1] == 0 && got.nsh == 0 && pf.f);
    header = file_size();
    CHECK(header > 16 && header % 8 == 0);
    add_shader(&pf, 0, 0x1111);
    add_shader(&pf, 1, 0x2222);
    add_pipe(&pf, 0, 0x1111, 0, 0, 0, 0x2222);
    add_pipe(&pf, 1, 0x1111, 0, 0, 0, 0x9999); /* a module without a record (a clear's): not kept */
    add_pipe(&pf, 2, 0x2222, 0, 0, 0, 0);
    CHECK(pf.nsh == 2);
    close_file(&pf);

    /* A mapping can be unavailable while ordinary reads and appends still work. */
    fail_map = 1;
    open_file(&pf, "key one", 0xB0, 0, loaded);
    CHECK(loaded[0] == 2 && loaded[1] == 2 && pf.f);
    check_shader(0, 0);
    check_shader(1, 1);
    check_pipe(0, 0, 0xB0, 0, 0, 0, 0xB1);
    check_pipe(1, 2, 0xB1, 0, 0, 0, 0);
    close_file(&pf);
    fail_map = 0;

    /* the next run: everything back in order, the pipelines' shaders as the modules made of them now */
    open_file(&pf, "key one", 0xB0, 0, loaded);
    CHECK(loaded[0] == 2 && loaded[1] == 2 && got.nsh == 2 && got.npipe == 2);
    check_shader(0, 0);
    check_shader(1, 1);
    check_pipe(0, 0, 0xB0, 0, 0, 0, 0xB1);
    check_pipe(1, 2, 0xB1, 0, 0, 0, 0);
    /* what it makes refers to the shaders read and the ones it adds */
    add_shader(&pf, 2, 0x3333);
    add_pipe(&pf, 3, 0xB0, 0xB1, 0x3333, 0, 0xB1);
    close_file(&pf);
    whole = file_size();

    open_file(&pf, "key one", 0xC0, 0, loaded);
    CHECK(loaded[0] == 3 && loaded[1] == 3);
    check_shader(2, 2);
    check_pipe(2, 3, 0xC0, 0xC1, 0xC2, 0, 0xC1);
    CHECK(file_size() == whole && pf.size == (u64)whole);
    close_file(&pf);

    /* a shader that can't be made again: the pipelines with it are dropped */
    open_file(&pf, "key one", 0xD0, 1, loaded);
    CHECK(loaded[0] == 2 && got.nsh == 3 && loaded[1] == 1 && got.npipe == 1);
    check_pipe(0, 2, 0xD0, 0, 0, 0, 0);
    close_file(&pf);

    /* a record cut short (a crash while writing it): the reading stops before it, and the file goes on from there */
    {
        FILE* f = fopen(PATH, "rb");
        u8* all = (u8*)malloc((size_t)whole);
        CHECK(f && all && fread(all, 1, (size_t)whole, f) == (size_t)whole);
        fclose(f);
        f = fopen(PATH, "wb");
        CHECK(f && fwrite(all, 1, (size_t)whole - 12, f) == (size_t)whole - 12);
        fclose(f);
        open_file(&pf, "key one", 0xE0, 0, loaded);
        CHECK(loaded[0] == 3 && loaded[1] == 2); /* the last pipeline is gone */
        CHECK(pf.size < (u64)whole && file_size() == (long)pf.size);
        add_pipe(&pf, 4, 0xE2, 0, 0, 0, 0);
        close_file(&pf);
        open_file(&pf, "key one", 0xF0, 0, loaded);
        CHECK(loaded[0] == 3 && loaded[1] == 3);
        check_pipe(2, 4, 0xF2, 0, 0, 0, 0);
        close_file(&pf);

        /* a changed byte in the second shader's payload: only the first is read, then the file is cut there */
        f = fopen(PATH, "wb");
        all[header + PF_REC + sizeof(PfShader) + 40]++; /* past the first record, inside the second */
        CHECK(f && fwrite(all, 1, (size_t)whole, f) == (size_t)whole);
        fclose(f);
        free(all);
        open_file(&pf, "key one", 0x10, 0, loaded);
        CHECK(got.nsh == 1 && loaded[0] == 1 && loaded[1] == 0);
        CHECK(pf.nsh == 1 && file_size() == (long)pf.size);
        /* the shaders' numbers go on from the one left */
        add_shader(&pf, 1, 0x4444);
        add_pipe(&pf, 5, 0x10, 0, 0, 0, 0x4444);
        close_file(&pf);
        open_file(&pf, "key one", 0x20, 0, loaded);
        CHECK(loaded[0] == 2 && loaded[1] == 1);
        check_shader(1, 1);
        check_pipe(0, 5, 0x20, 0, 0, 0, 0x21);
        close_file(&pf);
    }

    /* another build or device: nothing read, the file started over */
    open_file(&pf, "key two", 0x30, 0, loaded);
    CHECK(loaded[0] == 0 && loaded[1] == 0 && file_size() == header && pf.nsh == 0);
    add_shader(&pf, 0, 0x5555);
    close_file(&pf);
    open_file(&pf, "key one", 0x40, 0, loaded);
    CHECK(loaded[0] == 0 && file_size() == header);
    close_file(&pf);

    /* a full file takes no more, and the run goes on */
    open_file(&pf, "key one", 0x50, 0, loaded);
    pf.size = PF_MAX - 64;
    add_shader(&pf, 3, 0x6666);
    CHECK(!pf.f && pf.nsh == 0);
    add_pipe(&pf, 6, 0x6666, 0, 0, 0, 0);
    close_file(&pf);
    CHECK(file_size() == header);

    remove(PATH);
#ifdef __linux__
    /* a file no write reaches (a full disk): said with its path and the system's reason */
    {
        PfLoad load;
        load.shader = load_shader;
        load.pipe = load_pipe;
        load.shipref = load_shipref;
        load.source = load_source;
        load.ctx = NULL;
        load.rebuild = 0;
        memset(&pf, 0, sizeof pf);
        pm_init(&pf.lock);
        warned[0] = 0;
        pf_open(&pf, "/dev/full", "key one", 0, &load, loaded);
        CHECK(!pf.f && strstr(warned, "cannot write /dev/full (") && strstr(warned, strerror(ENOSPC)));
        close_file(&pf);
    }
#endif
    mapped();
    scan_cut_short();
    zipped();
    shiprefs();
    rebuilds();
    cspipes();
#if defined(__linux__)
    workers();
#endif
    large_checks();
    units_round_trip();
    units_held();
    units_stop();
    units_off();
    units_cut();
    units_bad();
    units_split_source();
    old_versions();
    driver_files();
    printf("pipeline_file: %u checks passed\n", checks);
    return 0;
}
