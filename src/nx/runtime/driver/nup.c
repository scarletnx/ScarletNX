/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* NUP packages (nup.h). Nothing of a package is trusted: the table of contents is checked against its SHA-256 before it
   is read, every offset and index against its bounds, and every name as one file name */
#include "nx/runtime/driver/nup.h"
#include "common/utilities/endian.h"
#include <openssl/evp.h>
#include <zstd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    SUPERBLOCK = 0x80,
    TOC_HEADER = 0x30,
    PACKAGE = 0x40,
    DIRECTORY = 0x18,
    FILE_RECORD = 0x50,
    CHUNK = 1 << 20,
    TOC_MAX = 64 << 20,
    META_MAX = 16 << 20,
    WHOLE_MAX = 8 << 20, /* a file read into memory: control.nacp */
    DEPTH_MAX = 32,
    PATH_MAX_NUP = 1024,
    NONE = -1
};
enum { KIND_BASE, KIND_UPDATE, KIND_ADDON };
enum { CODEC_RAW, CODEC_ZSTD };
enum { META_NACP = 2, META_ICON = 3, META_DISPLAY = 4 };

typedef struct {
    char* path;     /* "exefs/main", "romfs/a/b", "control.nacp" */
    uint32_t file;  /* its record */
    uint8_t rank;   /* 0 the update's, 1 the base's under it */
} Item;

typedef struct {
    FILE* f;
    const char* path;
    uint64_t size, blob;
    unsigned char* toc;
    size_t toc_size;
    uint32_t packages;
    uint64_t dirs, files, child_slots, pool_size;
    size_t dir_at, file_at, child_at, pool_at;
    int program, base; /* the packages the program is made of; base NONE without one under an update */
    Item* items;
    size_t count, capacity;
    unsigned char* seen; /* a byte per node of the tree being walked */
} Nup;

int snx_is_nup(const char* path) {
    unsigned char magic[4];
    FILE* f = path && snx_is_file(path) ? snx_fopen(path, "rb") : NULL;
    int found;
    if (!f) return 0;
    found = fread(magic, 1, sizeof magic, f) == sizeof magic && !memcmp(magic, "NUP\x01", 4);
    fclose(f);
    return found;
}

static int bad(const Nup* nup, const char* what) {
    return snx_error("%s is a damaged or unsupported NUP package: %s", nup->path, what);
}

static int read_at(const Nup* nup, uint64_t at, void* into, size_t size) {
    if (at > nup->size || size > nup->size - at) return bad(nup, "it is cut short");
    if (snx_seek(nup->f, at) || fread(into, 1, size, nup->f) != size) return snx_error("cannot read %s", nup->path);
    return 0;
}

static const unsigned char* package_record(const Nup* nup, int index) {
    return nup->toc + TOC_HEADER + (size_t)index * PACKAGE;
}

static void nup_close(Nup* nup) {
    size_t i;
    for (i = 0; i < nup->count; ++i) free(nup->items[i].path);
    free(nup->items);
    free(nup->seen);
    free(nup->toc);
    if (nup->f) fclose(nup->f);
    *nup = (Nup){0};
}

/* the superblock and the table of contents, checked, and the packages the program is made of */
static int nup_open(Nup* nup, const char* path) {
    unsigned char head[SUPERBLOCK], hash[EVP_MAX_MD_SIZE];
    unsigned int hashed = 0;
    uint64_t toc_at, toc_size, at;
    uint32_t i;
    int update = NONE, base = NONE;
    *nup = (Nup){.path = path, .program = NONE, .base = NONE};
    nup->f = snx_fopen(path, "rb");
    if (!nup->f) return snx_error("cannot open %s", path);
    nup->size = snx_file_size(path);
    if (read_at(nup, 0, head, sizeof head)) return 1;
    if (memcmp(head, "NUP\x01", 4) || snx_ld_le16(head + 4) != SUPERBLOCK || snx_ld_le16(head + 6) != 1)
        return bad(nup, "not version 1 of the format");
    if (snx_ld_le32(head + 0x4C)) return bad(nup, "it sets flags this version does not know");
    toc_at = snx_ld_le64(head + 8);
    toc_size = snx_ld_le64(head + 0x10);
    nup->blob = snx_ld_le64(head + 0x38);
    nup->packages = snx_ld_le32(head + 0x48);
    if (snx_ld_le64(head + 0x40) != nup->size) return bad(nup, "the file is not the size it says, so it is incomplete");
    if (toc_at != SUPERBLOCK || toc_size < TOC_HEADER || toc_size > TOC_MAX || nup->blob < toc_at + toc_size ||
        nup->blob > nup->size || !nup->packages)
        return bad(nup, "its header gives no table of contents");
    nup->toc_size = (size_t)toc_size;
    nup->toc = snx_alloc(nup->toc_size);
    if (read_at(nup, toc_at, nup->toc, nup->toc_size)) return 1;
    if (!EVP_Digest(nup->toc, nup->toc_size, hash, &hashed, EVP_sha256(), NULL) || memcmp(hash, head + 0x18, 32))
        return bad(nup, "its table of contents does not match its hash");
    if (memcmp(nup->toc, "TOC\x01", 4) || snx_ld_le32(nup->toc + 4) != nup->packages)
        return bad(nup, "its table of contents has no header");
    nup->dirs = snx_ld_le64(nup->toc + 8);
    nup->files = snx_ld_le64(nup->toc + 0x10);
    at = snx_ld_le64(nup->toc + 0x18);
    nup->pool_size = snx_ld_le64(nup->toc + 0x20);
    if (nup->packages > toc_size / PACKAGE || nup->dirs > toc_size / DIRECTORY || nup->files > toc_size / FILE_RECORD ||
        at > toc_size || nup->pool_size > toc_size - at)
        return bad(nup, "its table of contents counts more than it holds");
    nup->pool_at = (size_t)at;
    nup->dir_at = TOC_HEADER + (size_t)nup->packages * PACKAGE;
    nup->file_at = nup->dir_at + (size_t)nup->dirs * DIRECTORY;
    nup->child_at = nup->file_at + (size_t)nup->files * FILE_RECORD;
    if (nup->child_at > nup->pool_at) return bad(nup, "its records run into its names");
    nup->child_slots = (nup->pool_at - nup->child_at) / 4;
    for (i = 0; i < nup->packages; ++i) {
        const unsigned char* p = package_record(nup, (int)i);
        if (p[0x18] > 4) return bad(nup, "a package of an unknown kind");
        if (p[0x18] == KIND_BASE) {
            if (base != NONE) return bad(nup, "it has two base packages");
            base = (int)i;
        } else if (p[0x18] == KIND_UPDATE &&
                   (update == NONE || snx_ld_le32(p + 0x14) > snx_ld_le32(package_record(nup, update) + 0x14)))
            update = (int)i;
    }
    nup->program = update != NONE ? update : base;
    nup->base = update != NONE ? base : NONE;
    if (nup->program == NONE) return snx_error("%s holds no game: add-ons alone cannot be played", path);
    return 0;
}

/* the name at off, len bytes of the string pool, into out after prefix: one file name, never a path */
static int join_name(const Nup* nup, uint32_t off, uint32_t len, const char* prefix, char* out) {
    const char* name;
    size_t at = strlen(prefix);
    if (off > nup->pool_size || len > nup->pool_size - off || !len || len > 255) return bad(nup, "a name out of range");
    name = (const char*)nup->toc + nup->pool_at + off;
    if (memchr(name, 0, len) || memchr(name, '/', len) || memchr(name, '\\', len) || (len == 1 && name[0] == '.') ||
        (len == 2 && name[0] == '.' && name[1] == '.') || !snx_utf8_valid(name, len, NULL, 0))
        return bad(nup, "a file name that is no file name");
    if (at + len + 2 > PATH_MAX_NUP) return bad(nup, "a path too long");
    memcpy(out + at, name, len);
    memcpy(out, prefix, at);
    out[at + len] = 0;
    return 0;
}

static void item_add(Nup* nup, const char* path, uint32_t file, uint8_t rank) {
    if (nup->count == nup->capacity) {
        nup->capacity = nup->capacity ? nup->capacity * 2 : 256;
        nup->items = snx_realloc(nup->items, nup->capacity * sizeof *nup->items);
    }
    nup->items[nup->count++] = (Item){snx_strdup(path), file, rank};
}

static const unsigned char* dir_record(const Nup* nup, uint64_t dir) {
    return nup->toc + nup->dir_at + (size_t)dir * DIRECTORY;
}

/* the files under dir, each with its path after prefix. A node met twice (a cycle) is damage */
static int walk(Nup* nup, uint32_t dir, const char* prefix, uint8_t rank, int depth) {
    const unsigned char* d;
    uint32_t first, count, i;
    char path[PATH_MAX_NUP + 2];
    if (dir >= nup->dirs || depth > DEPTH_MAX || nup->seen[dir]) return bad(nup, "a folder tree that is no tree");
    nup->seen[dir] = 1;
    d = dir_record(nup, dir);
    first = snx_ld_le32(d + 8);
    count = snx_ld_le32(d + 12);
    if (first > nup->child_slots || count > nup->child_slots - first) return bad(nup, "a folder's list out of range");
    for (i = 0; i < count; ++i) {
        uint32_t node = snx_ld_le32(nup->toc + nup->child_at + (size_t)(first + i) * 4);
        const unsigned char* r;
        uint64_t file;
        if (node < nup->dirs) {
            r = dir_record(nup, node);
            if (join_name(nup, snx_ld_le32(r), snx_ld_le32(r + 4), prefix, path)) return 1;
            strcat(path, "/");
            if (walk(nup, node, path, rank, depth + 1)) return 1;
            continue;
        }
        file = node - nup->dirs;
        if (file >= nup->files || nup->seen[node]) return bad(nup, "a folder tree that is no tree");
        nup->seen[node] = 1;
        r = nup->toc + nup->file_at + (size_t)file * FILE_RECORD;
        if (join_name(nup, snx_ld_le32(r), snx_ld_le32(r + 4), prefix, path)) return 1;
        if (strcmp(snx_path_leaf(path), ".listing")) item_add(nup, path, (uint32_t)file, rank);
    }
    return 0;
}

/* a package's exefs/, romfs/ and control.nacp */
static int collect_package(Nup* nup, int index, uint8_t rank, int exefs_only) {
    const unsigned char* p = package_record(nup, index);
    uint32_t root = snx_ld_le32(p + 8), exefs = snx_ld_le32(p + 12), romfs = snx_ld_le32(p + 16), i, first, count;
    memset(nup->seen, 0, (size_t)(nup->dirs + nup->files) + 1);
    if (exefs != UINT32_MAX && walk(nup, exefs, "exefs/", rank, 0)) return 1;
    if (!exefs_only && romfs != UINT32_MAX && walk(nup, romfs, "romfs/", rank, 0)) return 1;
    if (root == UINT32_MAX) return 0;
    if (root >= nup->dirs) return bad(nup, "a package without a root folder");
    first = snx_ld_le32(dir_record(nup, root) + 8);
    count = snx_ld_le32(dir_record(nup, root) + 12);
    if (first > nup->child_slots || count > nup->child_slots - first) return bad(nup, "a folder's list out of range");
    for (i = 0; i < count; ++i) {
        uint32_t node = snx_ld_le32(nup->toc + nup->child_at + (size_t)(first + i) * 4);
        const unsigned char* r;
        char path[PATH_MAX_NUP + 2];
        if (node < nup->dirs || node - nup->dirs >= nup->files) continue;
        r = nup->toc + nup->file_at + (size_t)(node - nup->dirs) * FILE_RECORD;
        if (join_name(nup, snx_ld_le32(r), snx_ld_le32(r + 4), "", path)) return 1;
        if (!strcmp(path, "control.nacp")) item_add(nup, path, (uint32_t)(node - nup->dirs), rank);
    }
    return 0;
}

static int item_order(const void* a, const void* b) {
    const Item *x = a, *y = b;
    int c = strcmp(x->path, y->path);
    return c ? c : (int)x->rank - (int)y->rank;
}

/* the program's files, sorted, the update's shadowing the base's */
static int collect(Nup* nup, int exefs_only) {
    size_t i, kept = 0;
    nup->seen = snx_alloc((size_t)(nup->dirs + nup->files) + 1);
    if (collect_package(nup, nup->program, 0, exefs_only) ||
        (nup->base != NONE && collect_package(nup, nup->base, 1, exefs_only)))
        return 1;
    qsort(nup->items, nup->count, sizeof *nup->items, item_order);
    for (i = 0; i < nup->count; ++i) {
        if (kept && !strcmp(nup->items[kept - 1].path, nup->items[i].path))
            free(nup->items[i].path);
        else
            nup->items[kept++] = nup->items[i];
    }
    nup->count = kept;
    return 0;
}

static const unsigned char* file_record(const Nup* nup, uint32_t file) {
    return nup->toc + nup->file_at + (size_t)file * FILE_RECORD;
}

typedef struct {
    FILE* out;            /* the file written, or */
    unsigned char* memory; /* the buffer filled */
    EVP_MD_CTX* sha;
    uint64_t at, size; /* bytes so far, of size */
    uint64_t *done, total; /* the whole extraction's progress; done NULL for none */
    double* said_at;
} Sink;

static void progress(uint64_t done, uint64_t total, int last) {
    printf("  extracted %lu of %lu MB (%d%%)%s", (unsigned long)(done >> 20), (unsigned long)(total >> 20),
           total ? (int)(done * 100 / total) : 100, last ? "\n" : "\r");
    fflush(stdout);
}

static int sink_take(Sink* sink, const unsigned char* data, size_t size) {
    if (size > sink->size - sink->at || !EVP_DigestUpdate(sink->sha, data, size)) return 1;
    if (sink->memory)
        memcpy(sink->memory + sink->at, data, size);
    else if (fwrite(data, 1, size, sink->out) != size)
        return 2;
    sink->at += size;
    if (sink->done) {
        double now = snx_seconds();
        *sink->done += size;
        if (now - *sink->said_at >= 1.0) {
            *sink->said_at = now;
            progress(*sink->done, sink->total, 0);
        }
    }
    return 0;
}

/* the bytes of file into sink, checked against its SHA-256; in and out each CHUNK bytes */
static int file_read(const Nup* nup, uint32_t file, const char* name, Sink* sink, unsigned char* in,
                     unsigned char* out) {
    const unsigned char* r = file_record(nup, file);
    uint64_t size = snx_ld_le64(r + 8), at = snx_ld_le64(r + 16), left = snx_ld_le64(r + 24);
    unsigned char hash[EVP_MAX_MD_SIZE];
    unsigned int hashed = 0;
    ZSTD_DStream* zstd = NULL;
    size_t pending = 0;
    int failed = 0;
    if (size && (at < nup->blob || at > nup->size || left > nup->size - at)) return bad(nup, "a file out of range");
    if (r[0x40] != CODEC_RAW && r[0x40] != CODEC_ZSTD) return bad(nup, "a compression this version does not know");
    if (r[0x40] == CODEC_RAW && left != size) return bad(nup, "a file of two sizes");
    sink->size = size;
    sink->at = 0;
    if (!EVP_DigestInit_ex(sink->sha, EVP_sha256(), NULL)) return snx_error("cannot hash %s", name);
    if (size && snx_seek(nup->f, at)) return snx_error("cannot read %s", nup->path);
    if (size && r[0x40] == CODEC_ZSTD) {
        zstd = ZSTD_createDStream();
        /* a window past 128 MB is more than a phone is asked for */
        if (!zstd || ZSTD_isError(ZSTD_DCtx_setParameter(zstd, ZSTD_d_windowLogMax, 27))) {
            ZSTD_freeDStream(zstd);
            return snx_error("out of memory decompressing %s", name);
        }
        pending = 1;
    }
    while (!failed && size && left) {
        size_t take = left < CHUNK ? (size_t)left : CHUNK;
        if (fread(in, 1, take, nup->f) != take) {
            failed = snx_error("cannot read %s", nup->path);
            break;
        }
        left -= take;
        if (!zstd) {
            int why = sink_take(sink, in, take);
            if (why) failed = why == 2 ? snx_error("cannot write %s: is the disk full?", name) : bad(nup, name);
            continue;
        }
        for (ZSTD_inBuffer from = {in, take, 0}; !failed;) {
            ZSTD_outBuffer to = {out, CHUNK, 0};
            int why;
            pending = ZSTD_decompressStream(zstd, &to, &from);
            if (ZSTD_isError(pending)) {
                failed = snx_error("%s: %s does not decompress: %s", nup->path, name, ZSTD_getErrorName(pending));
                break;
            }
            why = sink_take(sink, out, to.pos);
            if (why) failed = why == 2 ? snx_error("cannot write %s: is the disk full?", name) : bad(nup, name);
            if (!pending && (from.pos < from.size || left)) failed = bad(nup, "a file of two compressed frames");
            if (!pending || (from.pos == from.size && to.pos < to.size)) break;
        }
    }
    ZSTD_freeDStream(zstd);
    if (failed) return failed;
    if (pending || sink->at != size || !EVP_DigestFinal_ex(sink->sha, hash, &hashed) || memcmp(hash, r + 0x20, 32))
        return snx_error("%s: %s does not match its SHA-256: copy the package again", nup->path, name);
    return 0;
}

/* a small file of the tree into memory, owned; NULL when it cannot be */
static unsigned char* file_whole(const Nup* nup, uint32_t file, const char* name, size_t* size) {
    uint64_t length = snx_ld_le64(file_record(nup, file) + 8);
    unsigned char *in, *out, *memory;
    Sink sink = {0};
    int failed;
    if (!length || length > WHOLE_MAX) return NULL;
    memory = snx_alloc((size_t)length);
    in = snx_alloc(CHUNK);
    out = snx_alloc(CHUNK);
    sink.memory = memory;
    sink.sha = EVP_MD_CTX_new();
    failed = !sink.sha || file_read(nup, file, name, &sink, in, out);
    EVP_MD_CTX_free(sink.sha);
    free(in);
    free(out);
    if (failed) {
        free(memory);
        return NULL;
    }
    *size = (size_t)length;
    return memory;
}

/* the TLV of type in the meta block of package index, owned; NULL without one */
static unsigned char* meta_value(const Nup* nup, int index, unsigned type, size_t* size) {
    const unsigned char* p = package_record(nup, index);
    uint64_t at = snx_ld_le64(p + 0x20);
    size_t all = snx_ld_le32(p + 0x28), next = 0;
    unsigned char *meta, *value = NULL;
    if (!at || !all || all > META_MAX || at > nup->size || all > nup->size - at) return NULL;
    meta = snx_alloc(all);
    if (!read_at(nup, at, meta, all))
        while (!value && all - next >= 8) {
            size_t length = snx_ld_le32(meta + next + 4);
            if (length > all - next - 8) break;
            if (snx_ld_le16(meta + next) == type && length) {
                value = snx_alloc(length);
                memcpy(value, meta + next + 8, length);
                *size = length;
            }
            next += 8 + length;
        }
    free(meta);
    return value;
}

static unsigned char* program_meta(const Nup* nup, unsigned type, size_t* size) {
    unsigned char* value = meta_value(nup, nup->program, type, size);
    if (!value && nup->base != NONE) value = meta_value(nup, nup->base, type, size);
    return value;
}

/* what the package is: its program's title and version, control.nacp and icon */
static void describe(const Nup* nup, SnxNupInfo* info) {
    const unsigned char* program = package_record(nup, nup->program);
    const unsigned char* game = nup->base != NONE ? package_record(nup, nup->base) : program;
    unsigned char* text;
    size_t i, size = 0;
    *info = (SnxNupInfo){0};
    info->title = snx_ld_le64(game) & ~(SnxU64)0x800; /* an update's own ID, to its game's */
    info->version = snx_ld_le32(program + 0x14);
    for (i = 0; i < nup->count && !info->nacp; ++i)
        if (!strcmp(nup->items[i].path, "control.nacp"))
            info->nacp = file_whole(nup, nup->items[i].file, "control.nacp", &info->nacp_size);
    if (!info->nacp) info->nacp = program_meta(nup, META_NACP, &info->nacp_size);
    info->icon = program_meta(nup, META_ICON, &info->icon_size);
    if (info->icon && (info->icon_size < 2 || info->icon[0] != 0xFF || info->icon[1] != 0xD8)) { /* a JPEG alone */
        free(info->icon);
        info->icon = NULL;
        info->icon_size = 0;
    }
    text = program_meta(nup, META_DISPLAY, &size);
    for (i = 0; text && i < size && i + 1 < sizeof info->display && text[i] >= ' '; ++i)
        info->display[i] = (char)text[i];
    free(text);
}

void snx_nup_info_free(SnxNupInfo* info) {
    free(info->nacp);
    free(info->icon);
    *info = (SnxNupInfo){0};
}

int snx_nup_info(const char* path, SnxNupInfo* info) {
    Nup nup;
    int failed;
    *info = (SnxNupInfo){0};
    failed = nup_open(&nup, path) || collect(&nup, 1);
    if (!failed) describe(&nup, info);
    nup_close(&nup);
    return failed;
}

/* out/name, its folders made: the file written whole */
static int item_write(const Nup* nup, const Item* item, const char* out, Sink* sink, unsigned char* in,
                      unsigned char* buffer) {
    char *to = snx_path_join(out, item->path), *folder = to ? snx_dirname(to) : NULL;
    int failed;
    if (!to || !folder || snx_mkdirs(folder)) {
        failed = snx_error("cannot create the folder of %s in %s", item->path, out);
    } else if (!(sink->out = snx_fopen(to, "wb"))) {
        failed = snx_error("cannot create %s", to);
    } else {
        failed = file_read(nup, item->file, item->path, sink, in, buffer);
        if (fclose(sink->out) && !failed) failed = snx_error("cannot write %s: is the disk full?", to);
        sink->out = NULL;
    }
    free(folder);
    free(to);
    return failed;
}

static int write_beside(const char* out, const char* name, const void* data, size_t size) {
    char* to = snx_path_join(out, name);
    int failed = !to || snx_write_file(to, data, size);
    if (failed) snx_error("cannot write %s/%s", out, name);
    free(to);
    return failed;
}

int snx_nup_extract(const char* path, const char* out, int exefs_only) {
    Nup nup;
    Sink sink = {0};
    SnxNupInfo info = {0};
    unsigned char *in = NULL, *buffer = NULL;
    uint64_t done = 0, total = 0, room = 0, disk = 0;
    double said_at = snx_seconds();
    size_t i;
    int failed = nup_open(&nup, path) || collect(&nup, exefs_only);
    if (failed) goto done;
    for (i = 0; i < nup.count; ++i) {
        uint64_t size = snx_ld_le64(file_record(&nup, nup.items[i].file) + 8);
        if (size > UINT64_MAX - total) {
            failed = bad(&nup, "files larger than any disk");
            goto done;
        }
        total += size;
    }
    if (!snx_disk_room(out, &room, &disk) && room < total) {
        failed = snx_error("%s needs %lu MB free, and the disk has %lu MB: free some space and prepare it again", path,
                           (unsigned long)(total >> 20), (unsigned long)(room >> 20));
        goto done;
    }
    if (nup.base == NONE && package_record(&nup, nup.program)[0x18] == KIND_UPDATE)
        puts("The package holds an update and no base: the game is made from the update's files alone");
    for (i = 0; i < nup.packages; ++i)
        if (package_record(&nup, (int)i)[0x18] >= KIND_ADDON) {
            puts("The package's add-ons (DLC) are left out: ScarletNX does not read them from a NUP");
            break;
        }
    in = snx_alloc(CHUNK);
    buffer = snx_alloc(CHUNK);
    sink.sha = EVP_MD_CTX_new();
    sink.done = &done;
    sink.total = total;
    sink.said_at = &said_at;
    if (!sink.sha) failed = snx_error("out of memory extracting %s", path);
    for (i = 0; !failed && i < nup.count; ++i) failed = item_write(&nup, &nup.items[i], out, &sink, in, buffer);
    if (failed) goto done;
    progress(done, total, 1);
    describe(&nup, &info);
    {
        char* nacp = snx_path_join(out, "control.nacp");
        if (info.nacp && nacp && !snx_is_file(nacp))
            failed = write_beside(out, "control.nacp", info.nacp, info.nacp_size);
        free(nacp);
    }
    if (!failed && info.icon) failed = write_beside(out, "icon.jpg", info.icon, info.icon_size);
done:
    EVP_MD_CTX_free(sink.sha);
    free(in);
    free(buffer);
    snx_nup_info_free(&info);
    nup_close(&nup);
    return failed;
}
