/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Textures from the guest's texture headers (TIC, 32 bytes each), and samplers from its sampler headers (TSC). A
   texture whose address holds a render target is that render target (a copy of its top-left corner when the header
   is smaller). Others are loaded from guest memory, staged as they are and deswizzled and converted on the GPU
   (vk/blocklinear.c, vk/texconv.c, vk/astc.c), and checked for changes now and then: often at first, rarely once
   they have stayed the same. */
#include "nx/gpu/vk/descriptor_objects.h"
#include "nx/gpu/vk/pool_map.h"
#include "nx/gpu/vk/addr_gens.h"
#include "common/utilities/bits.h"
#include "nx/gpu/texture/descriptor.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "nx/gpu/gpu.h"
#include "nx/gpu/renderer.h"
#include "nx/runtime/platform/log.h"
#include "nx/gpu/vk/vk.h"
#include "nx/gpu/vk/ledger.h"
#include "nx/gpu/vk/tex_report.h"
#include "nx/hle/services/nvdrv.h"
#include "nx/memory/mem.h"
#include "nx/memory/own.h"
#include "nx/gpu/texture/astc_kind.h"
#include "nx/runtime/platform/plat.h"
#include "nx/runtime/platform/tracy.h"

/* the block height and depth (log2 GOBs) of a mip level of a block-linear texture. The hardware shrinks them for
   small levels: the height from the base level on, the depth only from level 1 on and by one step a level
   (Ryujinx's SizeCalculator) */
static void bl_level_blocks(u32 h, u32 d, const VkFmt* f, u32 bh, u32 bd, u32 level, u32* lbh, u32* lbd) {
    u32 lh = h >> level ? h >> level : 1, gy = ((lh + f->bh - 1) / f->bh + 7) / 8;
    while (bh > 0 && gy <= (1u << (bh - 1))) bh--;
    for (u32 l = 1; l <= level; l++) {
        u32 ld = d >> l ? d >> l : 1;
        if (bd > 0 && ld <= (1u << (bd - 1))) bd--;
    }
    *lbh = bh;
    *lbd = bd;
}
/* whether a sparse texture's block-linear level lwb bytes wide, lh rows (of texels or blocks) high and ld slices deep
   is at least a tile in every direction: its tile 2^tile_w GOBs across (the header's tile width), 2^bh high and 2^bd
   deep (the header's block, not the level's shrunk one). The hardware pads such a level's rows to whole tiles */
static int bl_level_tiled(u32 lwb, u32 lh, u32 ld, u32 bh, u32 bd, u32 tile_w) {
    return tile_w && lwb >= 64u << tile_w && lh >= 8u << bh && ld >= 1u << bd;
}
/* the GOBs across that level's rows: its bytes in whole GOBs, or in whole tiles */
static u32 bl_level_gobs_x(u32 lwb, u32 lh, u32 ld, u32 bh, u32 bd, u32 tile_w) {
    u32 g = (lwb + 63) / 64, n = 1u << tile_w;
    return bl_level_tiled(lwb, lh, ld, bh, bd, tile_w) ? (g + n - 1) / n * n : g;
}
/* bytes of one mip level of a block-linear texture; lbh and lbd (may be NULL) get its block height and depth */
static u64 bl_level_size(u32 w, u32 h, u32 d, const VkFmt* f, u32 bh, u32 bd, u32 tile_w, u32 level, u32* lbh,
                         u32* lbd) {
    u32 lw = w >> level ? w >> level : 1, lh = h >> level ? h >> level : 1, ld = d >> level ? d >> level : 1;
    u32 tw = (lw + f->bw - 1) / f->bw, th = (lh + f->bh - 1) / f->bh;
    u32 gx = bl_level_gobs_x(tw * f->bpp, th, ld, bh, bd, tile_w), gy = (th + 7) / 8, b, bdd;
    bl_level_blocks(h, d, f, bh, bd, level, &b, &bdd);
    if (lbh) *lbh = b;
    if (lbd) *lbd = bdd;
    u64 gys = ((gy + (1u << b) - 1) >> b) << b;
    u64 lds = ((ld + (1u << bdd) - 1) >> bdd) << bdd;
    return (u64)gx * gys * lds * 512;
}
/* bytes from one layer of a block-linear texture to the next: all its levels, aligned to a block of GOBs that is
   shrunk for a small base level, or to a sparse texture's whole tile (Ryujinx's AlignLayerSize) */
static u64 bl_layer_size(u32 w, u32 h, u32 d, const VkFmt* f, u32 bh, u32 bd, u32 tile_w, u32 levels) {
    /* the sizes asked last, by shape: every lookup of a texture asks this, and it costs divisions by the block size
       over each level, the levels' block sizes each a loop of its own */
    static struct {
        u32 w, h, d, bh, bd, tile_w, levels, fbw, fbh, fbpp;
        u64 sz;
    } memo[256];
    u32 m = (u32)(((((u64)w * 0x9E3779B1u) ^ h) * 0x85EBCA77u ^
                   ((u64)d << 20 | (u64)levels << 14 | tile_w << 12 | bh << 8 | bd << 4) ^ (u64)f->bpp << 24 ^
                   (u64)f->bw << 28 ^ (u64)f->bh << 32) *
                      0x9E3779B97F4A7C15ull >>
                  56);
    if (memo[m].w == w && memo[m].h == h && memo[m].d == d && memo[m].bh == bh && memo[m].bd == bd &&
        memo[m].tile_w == tile_w && memo[m].levels == levels && memo[m].fbw == f->bw && memo[m].fbh == f->bh &&
        memo[m].fbpp == f->bpp && w)
        return memo[m].sz;
    u32 w0 = w, h0 = h, d0 = d, bh0 = bh, bd0 = bd;
    u64 sz = 0;
    for (u32 l = 0; l < levels; l++) sz += bl_level_size(w, h, d, f, bh, bd, tile_w, l, NULL, NULL);
    u32 gy = ((h + f->bh - 1) / f->bh + 7) / 8;
    if (!tile_w) {
        while (bh > 0 && gy <= (1u << (bh - 1))) bh--;
        while (bd > 0 && d <= (1u << (bd - 1))) bd--;
    }
    u64 al = 512ull << (tile_w + bh + bd);
    sz = (sz + al - 1) / al * al;
    memo[m].w = w0, memo[m].h = h0, memo[m].d = d0, memo[m].bh = bh0, memo[m].bd = bd0, memo[m].tile_w = tile_w;
    memo[m].levels = levels, memo[m].fbw = f->bw, memo[m].fbh = f->bh, memo[m].fbpp = f->bpp, memo[m].sz = sz;
    return sz;
}

/* One level of one layer, for mark_pages: which of the image's sparse blocks hold the texels of the block-linear blocks
   (64 bytes by 2^lbh GOB rows by 2^lbd slices) that the mapped pages touch. And what each of those sparse blocks
   shows, as a key: the sum, over the pieces of block-linear blocks under it, of a hash of where the piece lies in the
   sparse block and the level, and which guest memory it is. Two blocks with one key show the same bytes of guest
   memory at the same places, so the same texels, whatever the bytes are and whenever they change: memory.c binds
   them the same memory. A game maps one tile of its memory at many tiles of a sparse texture. A block at a level's
   edge, short of whole, is like no other (odd): its key is 0 */
typedef struct {
    const VkSparseShape* sh;
    const VkFmt* f;
    u8* bits;
    u64* keys;
    u8* odd;
    u64 at, end, base;       /* the level's guest addresses, and its first sparse block */
    u32 level, lw, lh, ld;   /* its texels */
    u32 gobs_x, rows_blocks; /* its block-linear blocks across, and down */
    u32 lbh, lbd;
} PageMark;
static void mark_pages(void* ctx, u64 gva, u64 cpu, u64 n) {
    const PageMark* m = ctx;
    const VkSparseShape* sh = m->sh;
    /* gmmu_pieces gives whole pages: a level that starts or ends inside one (the small ones) takes its own part */
    u64 lo = gva > m->at ? gva : m->at, hi = gva + n < m->end ? gva + n : m->end;
    if (lo >= hi) return;
    u64 block = 512ull << (m->lbh + m->lbd), first = (lo - m->at) / block, last = (hi - 1 - m->at) / block;
    u32 l = m->level, rows = 8u << m->lbh, slices = 1u << m->lbd;
    for (u64 b = first; b <= last; b++) {
        /* the piece of this block that the run maps, and the guest memory it shows */
        u64 bat = m->at + b * block, plo = lo > bat ? lo : bat, phi = hi < bat + block ? hi : bat + block;
        u64 piece[7] = {l, 0, 0, 0, plo - bat, phi - plo, cpu + (plo - gva)};
        u32 gx = (u32)(b % m->gobs_x), gy = (u32)(b / m->gobs_x % m->rows_blocks),
            gz = (u32)(b / m->gobs_x / m->rows_blocks);
        /* its texels: the units its 64 bytes of a row touch, its rows of units, its slices */
        u32 x0 = gx * 64 / m->f->bpp * m->f->bw, x1 = ((gx + 1) * 64 + m->f->bpp - 1) / m->f->bpp * m->f->bw;
        u32 y0 = gy * rows * m->f->bh, y1 = (gy + 1) * rows * m->f->bh, z0 = gz * slices, z1 = (gz + 1) * slices;
        if (x1 > m->lw) x1 = m->lw;
        if (y1 > m->lh) y1 = m->lh;
        if (z1 > m->ld) z1 = m->ld;
        if (x0 >= x1 || y0 >= y1 || z0 >= z1) continue; /* padding past the level's texels */
        for (u32 z = z0 / sh->gran.depth; z <= (z1 - 1) / sh->gran.depth; z++)
            for (u32 y = y0 / sh->gran.height; y <= (y1 - 1) / sh->gran.height; y++)
                for (u32 x = x0 / sh->gran.width; x <= (x1 - 1) / sh->gran.width; x++) {
                    u64 k = m->base + ((u64)z * sh->by[l] + y) * sh->bx[l] + x;
                    m->bits[k >> 3] |= (u8)(1u << (k & 7));
                    /* where the piece's block starts in this sparse block, in texels (before it too: as a number) */
                    piece[1] = (u64)x0 - (u64)x * sh->gran.width;
                    piece[2] = (u64)y0 - (u64)y * sh->gran.height;
                    piece[3] = (u64)z0 - (u64)z * sh->gran.depth;
                    m->keys[k] += vk_hash((const u8*)piece, sizeof piece);
                    if ((x + 1) * sh->gran.width > m->lw || (y + 1) * sh->gran.height > m->lh ||
                        (z + 1) * sh->gran.depth > m->ld)
                        m->odd[k >> 3] |= (u8)(1u << (k & 7));
                }
    }
}
/* The blocks of a sparse texture's levels finer than floor, in bits (the order vk_image_sparse_bind takes), left
   without memory: as resident_floor does for a texture bound by tiles, its views sampled no finer than the first
   level left (tex_view). The mip tail stays */
static void sparse_floor(const VkSparseShape* sh, u8* bits, u32 floor) {
    for (u32 layer = 0; layer < sh->layers; layer++)
        for (u32 l = 0; l < floor && l < sh->tail_first; l++) {
            const u64 at = (u64)layer * sh->per_layer + sh->first[l], n = (u64)sh->bx[l] * sh->by[l] * sh->bz[l];
            for (u64 k = at; k < at + n; k++) bits[k >> 3] &= (u8)~(1u << (k & 7));
        }
}
#define TEX_SHED_MIN (1ull << 20) /* the image bytes from which a texture mapped whole is shed (tex_create) */
/* set while vk_tex_coarser and vk_tex_finer move a texture's levels between the GPU's memory and system memory: their
   binds make no room under the budget (vk_mem_trim). System memory needs none, the move back checks its room first,
   and they run inside a trim's walk of the textures (surface.c tex_shed_lru) or the refine's, which a trim inside
   them broke: it evicted the next texture the walk would take, and the texture moved itself */
static int g_bind_no_trim;
static u64 g_shed_made, g_shed_bytes, g_shed_coarser, g_shed_finer, g_half_made, g_half_bytes;
void vk_tex_shed_stats(u64* made, u64* bytes, u64* coarser, u64* finer) {
    *made = g_shed_made, *bytes = g_shed_bytes, *coarser = g_shed_coarser, *finer = g_shed_finer;
}
void vk_tex_half_stats(u64* made, u64* bytes) { *made = g_half_made, *bytes = g_half_bytes; }
/* texture_half_res: Auto (0) while the GPU's memory is under pressure, Never (1), Always (2) */
static int half_res_now(void) {
    return g_settings.texture_half_res == 2 || (g_settings.texture_half_res == 0 && vk_mem_pressed());
}
/* A sparse texture's memory bound where guest memory maps its texels now (memory.c vk_image_sparse_bind), with room
   made for it under the budget, no finer than its lod_floor: -1 when memory ran out, 0 when nothing changed, 1 when
   the binds changed. finer_ok: one level finer than the floor where the heap has a fifth of its budget left after it.
   Where the bind finds no memory, its finest levels go one at a time until it does */
static int tex_bind_at(Surf* t, int finer_ok) {
    const VkSparseShape* sh = vk_image_sparse_shape(t->img);
    if (!sh) return -1;
    u64 nbits = (u64)sh->layers * sh->per_layer;
    u8* bits = calloc(nbits / 8 + 1, 1);
    u8* odd = calloc(nbits / 8 + 1, 1);
    u64* keys = calloc(nbits + 1, sizeof *keys);
    if (!bits || !odd || !keys) {
        free(bits);
        free(odd);
        free(keys);
        return -1;
    }
    u32 d3 = t->type == VK_IMAGE_VIEW_TYPE_3D ? t->depth3d : 1;
    const VkFmt* f = &t->f;
    /* a texture sparse for its levels alone is mapped whole: every block, each like no other (no keys), with no walk
       over its mapping, which a trim that makes hundreds of them coarser would take for each */
    if (t->shed) {
        memset(bits, 0xFF, nbits / 8 + 1);
        free(keys);
        keys = NULL;
    }
    for (u32 layer = 0; layer < (t->shed ? 0 : t->layers); layer++) {
        u64 at = t->gva + layer * t->layer_size;
        for (u32 l = 0; l < t->levels; l++) {
            u32 lbh, lbd;
            u64 lsz = bl_level_size(t->w, t->h, d3, f, t->bh, t->bd, t->tile_w, l, &lbh, &lbd);
            if (l < sh->tail_first) {
                u32 lw = t->w >> l ? t->w >> l : 1, lh = t->h >> l ? t->h >> l : 1, ld = d3 >> l ? d3 >> l : 1;
                u32 th = (lh + f->bh - 1) / f->bh, rowb = (lw + f->bw - 1) / f->bw * f->bpp;
                PageMark m = {sh,
                              f,
                              bits,
                              keys,
                              odd,
                              at,
                              at + lsz,
                              (u64)layer * sh->per_layer + sh->first[l],
                              l,
                              lw,
                              lh,
                              ld,
                              bl_level_gobs_x(rowb, th, ld, t->bh, t->bd, t->tile_w),
                              ((th + 7) / 8 + (1u << lbh) - 1) >> lbh,
                              lbh,
                              lbd};
                gmmu_pieces(at, lsz, mark_pages, &m);
            }
            at += lsz;
        }
    }
    for (u64 k = 0; keys && k < nbits; k++) { /* 0 is the key of a block like no other */
        if ((odd[k >> 3] >> (k & 7)) & 1)
            keys[k] = 0;
        else if ((bits[k >> 3] >> (k & 7)) & 1 && !keys[k])
            keys[k] = 1;
    }
    u32 floor = t->lod_floor;
    u8* finer = floor && finer_ok ? malloc(nbits / 8 + 1) : NULL;
    if (finer) {
        u64 usage, budget;
        vk_mem_use(&usage, &budget);
        memcpy(finer, bits, nbits / 8 + 1);
        sparse_floor(sh, finer, floor - 1);
        if (usage + vk_image_sparse_need(t->img, finer, keys) <= budget / 5 * 4) floor--;
        free(finer);
    }
    if (floor) sparse_floor(sh, bits, floor);
    u64 need = vk_image_sparse_need(t->img, bits, keys), bytes;
    if (need && !g_bind_no_trim) vk_mem_trim(need, 0);
    int r = vk_image_sparse_bind(t->img, bits, keys, &bytes);
    while (r < 0 && g_vk.has_view_min_lod && floor + 1 < sh->tail_first) { /* nothing changed: a level coarser */
        sparse_floor(sh, bits, ++floor);
        r = vk_image_sparse_bind(t->img, bits, keys, &bytes);
    }
    if (r < 0 && need && !g_bind_no_trim) vk_mem_trim(need, 1); /* room for it by the time the upload is tried again */
    if (r >= 0 && floor != t->lod_floor) {
        if (floor < t->lod_floor) g_shed_finer++;
        else g_shed_coarser += floor - t->lod_floor;
        t->lod_floor = floor;
        r = 1;
    }
    free(bits);
    free(odd);
    free(keys);
    if (r > 0) {
        vk_surf_bytes(t, bytes);
        LOG_LIMIT(32, "vulkan: a %ux%ux%u texture of %u levels has sparse residency: %llu KiB bound\n", t->w, t->h,
                  t->layers * d3, t->levels, (unsigned long long)(bytes >> 10));
    }
    return r;
}
/* a load's or a check's bind keeps the floor: a level comes back only by vk_tex_finer, when no level has had to give
   way for a while. Taken back at any bind where the heap had room for a moment, as the memory a coarser level let go
   came free, a texture went finer, loaded, made the next trim shed it, and did so again each frame: a racing game
   loaded the same 15 textures, 10 MB, a frame for seconds at under 2 frames a second */
static int tex_bind(Surf* t) { return tex_bind_at(t, !t->shed); }

/* the guest bytes a move of a level reads (lsz bytes at gva) staged as they are, zero past the level's end: s->buf
   and s->at hold the layout's first byte the move reads (vk_bl_range). What the GPU holds of them is read by the move
   where it is, the runs in s's table (vk_guest_read_inplace), or copied there on the GPU. Bytes a region holds that
   reach no further than the level's end are read there (vk_guest_in_place): the move takes 16-byte runs */
#define STAGE_RUNS 64
static int stage_bl(const VkBlMove* m, u64 gva, u64 lsz, VkBlSrc* s) {
    u64 lo, hi;
    vk_bl_range(m, &lo, &hi);
    u64 n = lo >= lsz ? 0 : hi <= lsz ? hi - lo : lsz - lo;
    *s = (VkBlSrc){0};
    if (n == hi - lo && vk_guest_in_place(gva + lo, n, 16, &s->buf, &s->at)) return 1;
    u8* p = vk_stage_guest_input(gva + lo, n, hi - lo, &s->buf, &s->at);
    if (!p) return 0;
    VkInRun runs[STAGE_RUNS];
    s->n = vk_guest_read_inplace(gva + lo, n, p, s->buf, s->at, runs, STAGE_RUNS);
    memset(p + n, 0, hi - lo - n);
    if (!s->n) return 1;
    /* a storage buffer's offset in the move's descriptor: the device's alignment for one */
    VkInRun* tab = (VkInRun*)vk_stage_upload(s->n * sizeof *tab, vk_stage_align(), &s->tab, &s->tab_at);
    if (!tab) return 0;
    memcpy(tab, runs, s->n * sizeof *tab);
    return 1;
}

/* one level of one layer in guest memory, for vk_astc_upload to ask for its block rows; or with layers, that level of
   each layer, a layer's layer_size bytes after the one before (vk_astc_upload_layers, whose z counts layers) */
typedef struct {
    Surf* t;
    u64 gva;
    u64 lsz;
    u32 rowb, th, lbh, lbd, gobs_x;
    int layers;
    int stream; /* recorded for the ASTC stream on the compute queue (vk_astc_stream_fits): copied by the CPU alone */
} LevelSource;
/* The part of an ASTC level's BC7 key (vk_bc7_level_key) that its guest bytes make: the words that lay its blocks out
   in guest memory, and those bytes as the CPU has them, of each of nlayers layers. 0 when the GPU holds any byte on
   their pages (an owner's bytes are not here to hash, and its pages are trapped: this thread holds the renderer's
   lock, which their landing needs) or memory maps them not all. What is pending over them lands first, as a change
   check's hash has it, which can submit the frame's command buffer, and can leave GPU-owned bytes there */
static int astc_content(const LevelSource* l, u32 nlayers, u64 content[2]) {
    const Surf* t = l->t;
    const u32 layout[8] = {(u32)t->bl, t->bl ? 0 : t->pitch, l->rowb, l->th, l->lbh, l->lbd, l->gobs_x, nlayers};
    content[0] = content[1] = 0;
    vk_bc7_content(content, layout, sizeof layout);
    for (u32 k = 0; k < nlayers; k++) {
        const u64 gva = l->gva + (u64)k * t->layer_size;
        for (u64 o = 0; o < l->lsz;) {
            u64 cpu = 0, owners = 0, n = gmmu_run(gva + o, l->lsz - o, &cpu);
            if (!n) return 0;
            gmem_need(gva + o, n);
            if (own_hash(cpu, n, &owners)) return 0;
            vk_bc7_content(content, GP(cpu), n);
            o += n;
        }
    }
    return 1;
}
/* A guest read while staging lands GPU results, and landing can submit the frame's command buffer: the upload's
   commands then belong to the one recording after it, with the image's transfer use established there again */
static VkCommandBuffer upload_cb(Surf* t, VkCommandBuffer cb) {
    VkCommandBuffer now = vk_cmd();
    if (now == cb) return cb;
    vk_surf_use(now, t, VK_LAYOUT(TRANSFER_DST_OPTIMAL), VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT);
    return now;
}
/* block linear blocks staged as they are and deswizzled on the GPU into the scratch buffer; pitch linear ones staged
   a row at a time */
/* guest [gva, gva + size) into p by the CPU, unmapped pages as zeros: the ASTC stream's, whose texture's bytes are all
   the CPU's (astc_stream_guest), so nothing of the graphics queue's writes them */
static void guest_copy(u64 gva, u64 size, u8* p) {
    for (u64 o = 0; o < size;) {
        u64 cpu = 0, n = gmmu_run(gva + o, size - o, &cpu);
        if (!n) {
            n = 0x1000 - ((gva + o) & 0xFFF);
            if (n > size - o) n = size - o;
            memset(p + o, 0, (size_t)n);
        } else
            memcpy(p + o, GP(cpu), (size_t)n);
        o += n;
    }
}
/* stage_bl's for the ASTC stream: the bytes copied into staging by the CPU, none read in place, as what is in place is
   the graphics queue's (the GPU's mirror, its results). The stream ring's, as vk_stage_guest_input takes the CPU's
   bytes: a chunk comes back once the graphics submission it was taken for is done, which waits for the stream. The
   frame's ring held a load's whole input until the frame slot came back */
static int stage_bl_cpu(const VkBlMove* m, u64 gva, u64 lsz, VkBlSrc* s) {
    u64 lo, hi;
    vk_bl_range(m, &lo, &hi);
    u64 n = lo >= lsz ? 0 : hi <= lsz ? hi - lo : lsz - lo;
    *s = (VkBlSrc){0};
    u8* p = vk_stream_upload(hi - lo, vk_stage_align(), &s->buf, &s->at);
    if (!p) return 0;
    guest_copy(gva + lo, n, p);
    memset(p + n, 0, hi - lo - n);
    return 1;
}
/* What the ASTC stream reads of t's guest memory is the CPU's alone: no result of the GPU's pending over it, no release
   queued, no in-place write, no page the GPU owns. Then it copies the bytes by the CPU (guest_copy), and nothing the
   graphics queue records reads or writes them. The checks land nothing: a texture with results over it goes to the
   graphics queue, which copies them on the GPU (vk_guest_read), as a landing here could wait for the GPU in a draw's
   setup */
static int astc_stream_guest(const Surf* t) {
    if (g_renderer->mem_pending(t->gva, t->size) || vk_release_pending(t->gva, t->size) ||
        vk_buf_pending(t->gva, t->size) || vk_uma_pending(t->gva, t->size))
        return 0;
    for (u64 o = 0; o < t->size;) {
        u64 cpu = 0, n = gmmu_run(t->gva + o, t->size - o, &cpu);
        if (!n || (own_any() && own_trapped(cpu, n))) return 0;
        o += n;
    }
    return 1;
}
static int astc_rows(void* ctx, VkCommandBuffer* pcb, u32 z, u32 nz, u32 y, u32 n, VkBuffer* buf, u64* off) {
    LevelSource* l = ctx;
    int (*stage)(const VkBlMove*, u64, u64, VkBlSrc*) = l->stream ? stage_bl_cpu : stage_bl;
    VkBuffer (*scratch)(u64, u64*) = l->stream ? vk_astc_stream_bl : vk_bl_scratch;
    /* each layer's level a block linear surface of its own: a move each, into the buffer one after another */
    if (l->t->bl && l->layers) {
        VkBlMove m = {l->rowb, l->th, l->lbh, l->lbd, y, n, 0, 1, l->rowb, l->gobs_x};
        u64 cap, slice = (u64)l->rowb * n;
        VkBlSrc* staged = malloc(nz * sizeof *staged);
        *buf = scratch(slice * nz, &cap);
        *off = 0;
        int ok = staged && *buf;
        for (u32 k = 0; ok && k < nz; k++) ok = stage(&m, l->gva + (u64)(z + k) * l->t->layer_size, l->lsz, &staged[k]);
        if (ok) {
            VkCommandBuffer cb = *pcb = l->stream ? vk_astc_stream_cmd() : upload_cb(l->t, *pcb);
            vk_bl_barrier(cb, 1);
            for (u32 k = 0; ok && k < nz; k++) ok = vk_bl_move_src(cb, &m, &staged[k], *buf, k * slice);
            vk_bl_barrier(cb, 0);
        }
        free(staged);
        return ok;
    }
    if (l->t->bl) {
        VkBlMove m = {l->rowb, l->th, l->lbh, l->lbd, y, n, z, nz, l->rowb, l->gobs_x}; /* 16 byte blocks: whole runs */
        VkBlSrc staged;
        u64 cap;
        *buf = scratch((u64)l->rowb * n * nz, &cap);
        *off = 0;
        if (!*buf || !stage(&m, l->gva, l->lsz, &staged)) return 0;
        VkCommandBuffer cb = *pcb = l->stream ? vk_astc_stream_cmd() : upload_cb(l->t, *pcb);
        vk_bl_barrier(cb, 1);
        int ok = vk_bl_move_src(cb, &m, &staged, *buf, 0);
        vk_bl_barrier(cb, 0);
        return ok;
    }
    /* a slice's rows after the slice before's, a layer layer_size bytes after the one before */
    u64 stride = l->layers ? l->t->layer_size : (u64)l->th * l->t->pitch;
    u64 first = (u64)z * stride + (u64)y * l->t->pitch;
    u64 end = (u64)(z + nz - 1) * stride + (u64)(y + n - 1) * l->t->pitch + l->rowb;
    u8* p = l->stream ? vk_stream_upload((u64)l->rowb * n * nz, vk_stage_align(), buf, off)
                      : vk_stage_guest_input(l->gva + first, end - first, (u64)l->rowb * n * nz, buf, off);
    if (!p) return 0;
    for (u32 k = 0; k < nz; k++)
        for (u32 r = 0; r < n; r++) {
            u64 at = (u64)(z + k) * stride + (u64)(y + r) * l->t->pitch;
            u64 to = ((u64)k * n + r) * l->rowb;
            if (l->stream)
                guest_copy(l->gva + at, l->rowb, p + to);
            else
                vk_guest_read(l->gva + at, l->rowb, p + to, *buf, *off + to);
        }
    *pcb = l->stream ? vk_astc_stream_cmd() : upload_cb(l->t, *pcb);
    return 1;
}

/* A texture's upload, recorded in batches that share their barriers: a batch's block linear strips are deswizzled
   into the scratch buffer one after another, then the strips of a format the host can't take as it is are converted
   there too, then every strip is copied into the image. The CPU only copies guest memory into staging, in whole
   ranges: GOBs and rows are never taken apart on it */
typedef struct {
    VkBuffer in;
    u64 in_at, out_at;
    u32 in_pitch, w, rows, slices;
} UpConv;
typedef struct {
    VkCommandBuffer cb;
    Surf* t;
    VkBuffer scratch;
    u64 cap, used;
    int open;        /* the barrier before the batch's dispatches is recorded */
    u32 moves;       /* deswizzles recorded in the batch */
    UpConv conv[32]; /* conversions, recorded once the moves they read are done */
    u32 nconv;
    VkBufferImageCopy reg[64];
    VkBuffer src[64]; /* each copy's buffer: the scratch buffer, or staging */
    u32 nreg;
} Upload;
/* the buffer a batch records into now: staging can submit, which ends the one the batch was opened on */
static VkCommandBuffer up_cb(Upload* u) {
    VkCommandBuffer cb = upload_cb(u->t, u->cb);
    if (cb != u->cb) {
        u->cb = cb;
        u->open = 0; /* the batch's barriers ended with the buffer that held them */
    }
    return cb;
}
static void up_open(Upload* u) {
    up_cb(u);
    if (!u->open) vk_bl_barrier(u->cb, 1);
    u->open = 1;
}
/* The units of encoders' conversions (VkTcShape's submit_units) in the submission recording now, g_enc_sub: of
   n rows of units each, the rows that go in it, at least one. It is ended first (vk_submit_split) when it holds some
   and one more row would take it past bound. The pieces after it need no barrier of their own: the batch's, recorded
   before them, order the later submissions' commands too */
static u64 g_enc_sub, g_enc_units;
static u32 encode_rows(u32 units, u32 bound, u32 n) {
    if (g_enc_sub != vk_submit_number()) { /* submitted since: those units are the GPU's */
        g_enc_sub = vk_submit_number();
        g_enc_units = 0;
    }
    if (g_enc_units && g_enc_units + units > bound) {
        LOG_LIMIT(1, "vulkan: textures encoded again on the GPU go to it in submissions of %u blocks at most\n", bound);
        vk_submit_split();
        g_enc_sub = vk_submit_number();
        g_enc_units = 0;
    }
    u64 rows = (bound - g_enc_units) / units;
    if (!rows) rows = 1; /* a row of more units than bound: alone */
    if (rows > n) rows = n;
    g_enc_units += rows * units;
    return (u32)rows;
}
/* the batch's conversion c of format f; an encoder's (submit_units) in pieces of rows, as encode_rows hands them
   out. Its rows and slices are one run of rows, slices after another, in and out (out_rows 1, no stencil) */
static int up_convert(Upload* u, const VkFmt* f, const UpConv* c) {
    VkTcShape s = vk_tc_shape(f, c->w);
    if (!s.submit_units)
        return vk_tc_convert(up_cb(u), f, c->w, c->rows, c->slices, c->in, c->in_at, c->in_pitch, u->scratch,
                             c->out_at);
    u64 out_row = vk_tc_out_size(&s, 1, 1);
    for (u32 y = 0, all = c->rows * c->slices; y < all;) {
        u32 n = encode_rows(s.units, s.submit_units, all - y);
        if (!vk_tc_convert(up_cb(u), f, c->w, n, 1, c->in, c->in_at + (u64)y * c->in_pitch, c->in_pitch, u->scratch,
                           c->out_at + y * out_row))
            return 0;
        y += n;
    }
    return 1;
}
static int up_flush(Upload* u) {
    SNX_SECTION_SCOPED_C(sec_batch, "vk texture upload batch", 7); /* one batch: its barriers, conversions and image copies */
    int ok = 1;
    up_cb(u);
    if (u->moves) vk_bl_barrier(u->cb, 0);
    if (u->nconv) {
        up_open(u);
        for (u32 i = 0; i < u->nconv && ok; i++) ok = up_convert(u, &u->t->f, &u->conv[i]);
        vk_bl_barrier(up_cb(u), 0);
    }
    for (u32 i = 0, j; i < u->nreg; i = j) {
        for (j = i + 1; j < u->nreg && u->src[j] == u->src[i];) j++;
        rec_CmdCopyBufferToImage(u->cb, u->src[i], u->t->img, VK_LAYOUT(TRANSFER_DST_OPTIMAL), j - i, u->reg + i);
    }
    u->open = 0;
    u->moves = u->nconv = u->nreg = 0;
    u->used = 0;
    return ok;
}
/* room in the batch for a strip: size bytes of the scratch buffer, two copies and a conversion. After the batch's
   other pieces the strip's lose less than 64 bytes to alignment (its rows start on bl_lin_align, 48 at most, and their
   conversion on 16); in an empty batch none, its first piece at 0 and a conversion right after rows, whose pitch is a
   multiple of 16 (vk_bl_move takes no other). The batch is flushed first when they don't fit, and the scratch buffer
   grown to size when even an empty one wouldn't hold them, so the strip's pieces stay in one batch and one buffer: no
   more, as the buffer stays as big as the most asked of it. 0 when memory ran out */
static int up_reserve(Upload* u, u64 size) {
    if ((!size || u->used + 64 + size <= u->cap) && u->nreg + 2 <= sizeof u->reg / sizeof u->reg[0] &&
        u->nconv < sizeof u->conv / sizeof u->conv[0])
        return 1;
    if (!up_flush(u)) return 0;
    return !size || size <= u->cap || (u->scratch = vk_bl_scratch(size, &u->cap)) != VK_NULL_HANDLE;
}
/* size bytes of the scratch buffer at a multiple of align, within what up_reserve made room for */
static u64 up_space(Upload* u, u64 size, u32 align) {
    u64 at = (u->used + align - 1) / align * align;
    u->used = at + size;
    return at;
}
/* the least common multiple of 16 and a texel's (or block's) bytes */
static u32 bl_lin_align(u32 bpp) {
    u32 a = 16;
    while (a % bpp) a += 16;
    return a;
}

/* one level of one layer, what tex_upload's strips of it share */
typedef struct {
    u32 level, layer, lw, lh, ld, rowb, th;
    u32 conv;     /* converted on the GPU (vk_tc_converts) */
    VkTcShape tc; /* the conversion's shape */
    u32 pitch;    /* the linear rows' pitch: deswizzled, or repacked from a pitch linear level */
    u32 gobs_x;   /* a block linear level's GOBs across (bl_level_gobs_x) */
    u32 x, cols;  /* a run of blocks of a row (tex_patch): its first texel column and texels across; 0 and 0: the row */
} UpLevel;
/* units rows y to y + n (rows of texels, or of blocks) of slices z to z + nz, in linear rows in_pitch bytes apart at
   in_at in in (staging, or the scratch buffer once the batch's moves are done), converted when they need to be and
   copied into the image. The caller has reserved the room (up_reserve) */
static int up_rows(Upload* u, const UpLevel* lv, VkBuffer in, u64 in_at, u32 in_pitch, u32 z, u32 nz, u32 y, u32 n) {
    const VkFmt* f = &u->t->f;
    u32 top = y * f->bh, height = lv->lh - top < n * f->bh ? lv->lh - top : n * f->bh, cols = lv->lw - lv->x;
    if (lv->cols && lv->cols < cols) cols = lv->cols;
    VkBufferImageCopy r = {
        .bufferRowLength = in_pitch / f->bpp * f->bw,
        .bufferImageHeight = n * f->bh,
        .imageSubresource = {f->depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, lv->level, lv->layer, 1},
        .imageOffset = {(i32)lv->x, (i32)top, (i32)z},
        .imageExtent = {cols, height, nz}};
    if (!lv->conv) {
        r.bufferOffset = in_at;
        u->src[u->nreg] = in;
        u->reg[u->nreg++] = r;
        return 1;
    }
    u64 out = up_space(u, vk_tc_out_size(&lv->tc, n, nz), 16);
    u->conv[u->nconv++] = (UpConv){in, in_at, out, in_pitch, lv->lw, n, nz};
    r.bufferOffset = out;
    r.bufferRowLength = lv->tc.out_texels;
    u->src[u->nreg] = u->scratch;
    u->reg[u->nreg++] = r;
    if (lv->tc.stencil) {
        r.bufferOffset = out + (u64)lv->tc.out_texels * n * nz * 4;
        r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        u->src[u->nreg] = u->scratch;
        u->reg[u->nreg++] = r;
    }
    return 1;
}
/* a block linear strip: move m of bytes staged at staged_at deswizzled into the scratch buffer, then up_rows. Its
   rows land at row y, slice z of the level (the move's own rows and slices are a gathered layout's for a strip of
   GOB rows) */
static int up_move(Upload* u, const UpLevel* lv, const VkBlMove* m, const VkBlSrc* staged, u32 z, u32 y) {
    u64 lin = (u64)m->slices * m->rows * m->lin_pitch;
    if (!up_reserve(u, lin + (lv->conv ? vk_tc_out_size(&lv->tc, m->rows, m->slices) : 0))) return 0;
    u64 at = up_space(u, lin, bl_lin_align(u->t->f.bpp));
    up_open(u);
    if (!vk_bl_move_src(u->cb, m, staged, u->scratch, at)) return 0;
    u->moves++;
    return up_rows(u, lv, u->scratch, at, m->lin_pitch, z, m->slices, y, m->rows);
}

/* a sparse texture's rows of units y to y + n of slices z to z + nz of a level: a block of them has memory (all: each
   block has). Always 1 for another texture */
static int up_bound(const Upload* u, const UpLevel* lv, u32 y, u32 n, u32 z, u32 nz, int all) {
    const Surf* t = u->t;
    return !t->sparse ||
           vk_image_sparse_bound(t->img, lv->layer, lv->level, y * t->f.bh, (y + n) * t->f.bh, z, z + nz, all);
}
/* a block linear level: its guest bytes staged as they are and deswizzled on the GPU. The whole level at once when
   it fits in band; else strips of whole rows of blocks of 2^lbd slices, contiguous in memory; else, when one of those
   is too big, strips of 2^k GOB rows of a slice, each block's piece of them (contiguous in it) staged after the last
   one's: the layout of a surface of one row of blocks 2^k GOBs high. A sparse texture's level is staged whole only when
   all of it has memory, and its strips without memory are left out */
static int level_upload_bl(Upload* u, const UpLevel* lv, u64 gva, u64 lsz, u32 lbh, u32 lbd, u64 band) {
    u32 rowb = lv->rowb, th = lv->th, ld = lv->ld, pitch = lv->pitch;
    u32 gobs_x = (rowb + 63) >> 6, nz = ld < (1u << lbd) ? ld : 1u << lbd;
    /* a sparse texture's rows of whole tiles are wider than its texels' GOBs */
    u64 block = 512ull << (lbh + lbd), block_row = (u64)lv->gobs_x * block;
    /* scratch bytes a row of units takes: deswizzled, and converted */
    u64 per_row = pitch + (lv->conv ? vk_tc_out_size(&lv->tc, 1, 1) : 0);
    VkBlSrc staged;
    if (per_row * th * ld <= band && lsz <= band && up_bound(u, lv, 0, th, 0, ld, 1)) {
        VkBlMove m = {rowb, th, lbh, lbd, 0, th, 0, ld, pitch, lv->gobs_x};
        return stage_bl(&m, gva, lsz, &staged) && up_move(u, lv, &m, &staged, 0, 0);
    }
    u64 rows_cost = per_row * (8u << lbh) * nz;
    if (rows_cost <= band && block_row <= band) {
        u64 k = band / (rows_cost > block_row ? rows_cost : block_row);
        u32 n = (u32)k * (8u << lbh);
        for (u32 z = 0; z < ld; z += nz)
            for (u32 y = 0; y < th; y += n) {
                u32 rows = th - y < n ? th - y : n, slices = ld - z < nz ? ld - z : nz;
                VkBlMove m = {rowb, th, lbh, lbd, y, rows, z, slices, pitch, lv->gobs_x};
                if (!up_bound(u, lv, m.y0, m.rows, z, m.slices, 0)) continue;
                if (!stage_bl(&m, gva, lsz, &staged) || !up_move(u, lv, &m, &staged, z, y))
                    return 0;
            }
        return 1;
    }
    u32 k = lbh;
    while (k && (per_row * (8u << k) > band || (u64)gobs_x * (512u << k) > band)) k--;
    if (per_row * 8 > band || (u64)gobs_x * 512 > band) {
        LOG_LIMIT(1, "vulkan: a %ux%u texture level's rows exceed the staging memory (left out)\n", lv->lw, lv->lh);
        return 0;
    }
    u64 rows_blocks = ((((u64)th + 7) >> 3) + (1u << lbh) - 1) >> lbh, piece = 512ull << k;
    for (u32 z = 0; z < ld; z++)
        for (u32 gy = 0; gy < (th + 7) >> 3; gy += 1u << k) {
            if (!up_bound(u, lv, gy << 3, 8u << k, z, 1, 0)) continue;
            u64 base = (z >> lbd) * rows_blocks * block_row + (gy >> lbh) * block_row +
                       ((((u64)(z & ((1u << lbd) - 1)) << lbh) + (gy & ((1u << lbh) - 1))) << 9);
            u64 end = base + (gobs_x - 1) * block + piece;
            u64 have = base >= lsz ? 0 : end <= lsz ? end - base : lsz - base;
            staged = (VkBlSrc){0}; /* its pieces copied: a strip of a level too big for staging whole */
            u8* p = vk_stage_guest_input(gva + base, have, gobs_x * piece, &staged.buf, &staged.at);
            if (!p) return 0;
            for (u32 gx = 0; gx < gobs_x; gx++) {
                u64 o = base + gx * block, n = o >= lsz ? 0 : o + piece <= lsz ? piece : lsz - o;
                vk_guest_read(gva + o, n, p + gx * piece, staged.buf, staged.at + gx * piece);
                memset(p + gx * piece + n, 0, piece - n);
            }
            u32 y = gy << 3;
            VkBlMove m = {rowb, 8u << k, k, 0, 0, th - y < (8u << k) ? th - y : 8u << k, 0, 1, pitch};
            if (!up_move(u, lv, &m, &staged, z, y)) return 0;
        }
    return 1;
}

/* where a load's rows of format f, as they are in guest memory, can be read in a region (vk_guest_in_place): a copy
   into the image takes a multiple of 4 and of a texel's (or block's) bytes, the conversion's storage buffer one of 16
   (texconv.c aligns the binding down and takes the rest as a bias) */
static u64 rows_align(const VkFmt* f, int conv) {
    const u64 step = conv ? 16 : 4;
    u64 a = step;
    while (f->bpp && a % f->bpp) a += step;
    return a;
}
/* a pitch linear level: its rows staged as they are, whole slices or strips of rows of a slice, when the guest's
   pitch suits the copies and the conversion; else each row into rows of lv->pitch. Rows as they are that a region
   holds whole are read there (vk_guest_in_place) */
static int level_upload_pitch(Upload* u, const UpLevel* lv, u64 gva, u64 lsz, u64 band) {
    const Surf* t = u->t;
    u32 th = lv->th, ld = lv->ld, gp = t->pitch;
    int as_is = gp % (lv->conv ? lv->tc.in_align : 4) == 0 && gp % t->f.bpp == 0;
    u32 pitch = as_is ? gp : lv->pitch;
    u64 out_row = lv->conv ? vk_tc_out_size(&lv->tc, 1, 1) : 0, per_row = pitch > out_row ? pitch : out_row;
    const int whole = per_row * th * ld <= band;
    u32 n = whole ? th : (u32)(band / per_row ? band / per_row : 1);
    /* all the slices at once only when the level fits: a band of a slice's rows or more is a slice at a time */
    u32 nz = whole ? ld : 1;
    if (n > th) n = th;
    for (u32 z = 0; z < ld; z += nz)
        for (u32 y = 0; y < th; y += n) {
            u32 rows = th - y < n ? th - y : n, slices = ld - z < nz ? ld - z : nz;
            VkBuffer staged;
            u64 at, first = ((u64)z * th + y) * gp, size = (u64)rows * slices * pitch;
            u64 end = ((u64)(z + slices - 1) * th + y + rows - 1) * gp + lv->rowb;
            u64 source_bytes = as_is ? first >= lsz ? 0 : first + size <= lsz ? size : lsz - first : end - first;
            const int in_place = as_is && source_bytes == size &&
                                 vk_guest_in_place(gva + first, size, rows_align(&t->f, lv->conv != 0), &staged, &at);
            u8* p = in_place ? NULL : vk_stage_guest_input(gva + first, source_bytes, size, &staged, &at);
            if (!in_place && !p) return 0;
            if (p && as_is) { /* the rows, slices after another, are one range of guest memory */
                u64 have = first >= lsz ? 0 : first + size <= lsz ? size : lsz - first;
                vk_guest_read(gva + first, have, p, staged, at);
                memset(p + have, 0, size - have);
            } else if (p)
                for (u32 k = 0; k < slices; k++)
                    for (u32 r = 0; r < rows; r++) {
                        u64 o = ((u64)(z + k) * th + y + r) * gp;
                        u64 to = ((u64)k * rows + r) * pitch;
                        memset(p + to, 0, pitch);
                        vk_guest_read(gva + o, lv->rowb, p + to, staged, at + to);
                    }
            if (!up_reserve(u, lv->conv ? vk_tc_out_size(&lv->tc, rows, slices) : 0) ||
                !up_rows(u, lv, staged, at, pitch, z, slices, y, rows))
                return 0;
        }
    return 1;
}

/* the most staging one piece of a level takes: a bigger level is staged in strips, as no allocation may be bigger
   than g_vk.alloc_cap (memory.c) */
#define TEX_BAND (64ull << 20)

/* for the stats line: every load and its bytes, and those of some blocks alone (tex_patch) */
static struct {
    u64 uploads, partial, partial_bytes;
    u64 pipelines, pipeline_ns;
} g_tex_loads;
void vk_texture_pipeline_made(u64 ns) {
    g_tex_loads.pipelines++;
    g_tex_loads.pipeline_ns += ns;
}
void vk_texture_pipeline_stats(u64* count, u64* ns) {
    *count = g_tex_loads.pipelines;
    *ns = g_tex_loads.pipeline_ns;
}
void vk_tex_stats(u64* uploads, u64* bytes) {
    *uploads = g_tex_loads.uploads;
    *bytes = atomic_load_explicit(&g_tex_upload_bytes, memory_order_relaxed);
}
void vk_tex_partial_stats(u64* loads, u64* bytes) {
    *loads = g_tex_loads.partial;
    *bytes = g_tex_loads.partial_bytes;
}
/* for vk_tex_check_log, over the last 600 presents: the checks of a texture against its memory (tex_check), and
   what the checks of textures loaded a piece at a time found (tex_check_pieces, tex_patch) */
typedef struct {
    u64 checks, rechecks, quiet, changed, quiet_wrong;
    /* the full checks by what ended the texture's quiet: none yet (never quiet, or another reason), a present, an
       epoch (with a CPU write on its pages, or none taken in yet), a GPU-side write on its granules; and the epochs a
       texture stayed quiet over */
    u64 full_never, full_present, full_epoch, full_write, epochs_kept, presents_kept;
    u64 patches, patch_bytes, by_cpu, by_gpu, by_kind[GPU_WRITE_KINDS], again, whole, bricks, bricks_empty;
} TexChecks;
static TexChecks g_tex_checks;
/* A texture whose image has memory only where it is mapped (resident_image): its pages, as vk_image_resident takes
   them, are the bricks of each layer, then its mip tails */
static u32 resident_pages(const Surf* t) { return t->layers * t->bricks + t->tails; }
/* the bytes of a layer's bricks, and of all its levels */
static u64 resident_bricks_end(const Surf* t) { return (u64)t->bricks * t->brick_bytes; }
static u64 resident_levels_end(const Surf* t) { return t->size - (u64)(t->layers - 1) * t->layer_size; }
/* the page byte o of such a texture lies in: a brick, or the mip tail of its layer's levels from tail_first on; -1 in
   the padding after a layer's levels. *end gets where that page's bytes there end */
static i64 resident_page(const Surf* t, u64 o, u64* end) {
    const u64 layer = o / t->layer_size, in = o % t->layer_size, base = layer * t->layer_size;
    if (in < resident_bricks_end(t)) {
        *end = base + (in / t->brick_bytes + 1) * t->brick_bytes;
        return (i64)(layer * t->bricks + in / t->brick_bytes);
    }
    if (in < resident_levels_end(t)) {
        *end = base + resident_levels_end(t);
        return (i64)((u64)t->layers * t->bricks + (t->tails == 1 ? 0 : layer));
    }
    *end = base + t->layer_size;
    return -1;
}
/* A level whose device blocks are lower than its blocks of GOBs (an ASTC texture decoded: its 64 KiB tile in 8x8
   blocks is 512 texels high, an RGBA8 device block 128) stacks them down to one block of GOBs, which is one range of
   the guest's layout with the blocks of GOBs beside it: its brick_bytes units are that range's shares, and a stack's
   device blocks are bound together where memory maps any of its bytes. 1 where the level is whole stacks: a 2D ASTC
   texture, rows a whole number of GOBs that divides its block of GOBs, its device blocks down a whole number of stacks */
static int resident_stacks(const Surf* t, u32 rows, u32 lbh, u32 down) {
    const u32 unit = 8u << lbh;
    return t->f.conv == VKC_ASTC && t->type != VK_IMAGE_VIEW_TYPE_3D && rows && rows % 8 == 0 && rows < unit &&
           unit % rows == 0 && down % (unit / rows) == 0;
}
/* the device blocks level l of such a texture stacks (resident_stacks), 1 where its blocks of GOBs are as high */
static u32 resident_stack(const Surf* t, u32 l) {
    u32 lbh, lbd, rows = t->grain.height / t->f.bh;
    bl_level_blocks(t->h, 1, &t->f, t->bh, t->bd, l, &lbh, &lbd);
    return rows && rows < 8u << lbh ? (8u << lbh) / rows : 1;
}
/* want, the units of such a texture in the guest's order (resident_page), as the device's blocks (dev, the order
   vk_image_resident takes), or back (to_guest): a stack's blocks the most of its units, and its units the most of its
   blocks. 0 when no level stacks, both orders the same */
static int resident_order(const Surf* t, u8* want, u8* dev, int to_guest) {
    const VkExtent3D g = t->grain;
    u32 l, at = 0;
    for (l = 0; l < t->tail_first && resident_stack(t, l) == 1; l++) {}
    if (l == t->tail_first) return 0;
    for (u32 layer = 0; layer < t->layers; layer++)
        for (l = 0; l < t->tail_first; l++) {
            const u32 lw = t->w >> l ? t->w >> l : 1, lh = t->h >> l ? t->h >> l : 1, k = resident_stack(t, l);
            const u32 bx = (lw + g.width - 1) / g.width, by = (lh + g.height - 1) / g.height;
            for (u32 u = 0; u < bx * by / k; u++) {
                const u32 x = u % bx, row = u / bx * k;
                u8 v = 0;
                for (u32 j = 0; j < k; j++) {
                    const u8 w = to_guest ? dev[at + (row + j) * bx + x] : want[at + u * k + j];
                    v = w > v ? w : v;
                }
                for (u32 j = 0; j < k; j++) {
                    if (to_guest)
                        want[at + u * k + j] = v;
                    else
                        dev[at + (row + j) * bx + x] = v;
                }
            }
            at += bx * by;
        }
    for (u32 i = t->layers * t->bricks; i < resident_pages(t); i++) {
        if (to_guest)
            want[i] = dev[i];
        else
            dev[i] = want[i];
    }
    return 1;
}
/* the pages of such a texture that memory maps any byte of. And what each brick shows, as a key (ukey): the sum over
   the runs of guest memory mapped under it of a hash of where the run lies in the brick and which memory it is. Two
   bricks of a level with one key show the same bytes at the same places, so the same texels, whatever the bytes are:
   memory.c binds them the same memory. A game maps one tile of its memory at many tiles of a sparse texture */
typedef struct {
    const Surf* t;
    u8* want;
    u64* ukey;
} Mapped;
static void page_mapped(void* ctx, u64 gva, u64 cpu, u64 n) {
    Mapped* m = ctx;
    u64 end;
    for (u64 o = gva - m->t->gva; o < gva + n - m->t->gva; o = end) {
        i64 k = resident_page(m->t, o, &end);
        if (k < 0) continue;
        m->want[k] = 1;
        if (m->ukey && (u64)k < (u64)m->t->layers * m->t->bricks) {
            u64 to = end < gva + n - m->t->gva ? end : gva + n - m->t->gva;
            u64 run[3] = {o - (end - m->t->brick_bytes), to - o, cpu + (o - (gva - m->t->gva))};
            m->ukey[k] += vk_hash(run, sizeof run);
        }
    }
}
/* The keys of such a texture's device blocks (dkey, the order vk_image_resident takes) from its units' (ukey, the
   guest's order). A block of a level that doesn't stack has its unit's, with its level: the same bytes are other
   texels in another level. A stack's blocks have the stack's units' together, with the block's place in the stack. A
   block at a level's edge, short of whole, and a mip tail are like no other: 0 */
static void resident_keys(const Surf* t, const u64* ukey, u64* dkey) {
    const VkExtent3D g = t->grain;
    const u32 d3 = t->type == VK_IMAGE_VIEW_TYPE_3D ? t->depth3d : 1;
    u32 at = 0;
    for (u32 layer = 0; layer < t->layers; layer++)
        for (u32 l = 0; l < t->tail_first; l++) {
            const u32 lw = t->w >> l ? t->w >> l : 1, lh = t->h >> l ? t->h >> l : 1, ld = d3 >> l ? d3 >> l : 1;
            const u32 bx = (lw + g.width - 1) / g.width, by = (lh + g.height - 1) / g.height,
                      bz = (ld + g.depth - 1) / g.depth, k = resident_stack(t, l);
            for (u32 z = 0; z < bz; z++, at += bx * by)
                for (u32 u = 0; u < bx * by / k; u++) {
                    const u32 x = u % bx, row = u / bx * k;
                    u64 all = 0;
                    for (u32 j = 0; j < k; j++) {
                        u64 unit[2] = {j, ukey[at + u * k + j]};
                        all += vk_hash(unit, sizeof unit);
                    }
                    for (u32 j = 0; j < k; j++) {
                        const u32 y = row + j;
                        const int whole = (x + 1) * g.width <= lw && (y + 1) * g.height <= lh && (z + 1) * g.depth <= ld;
                        u64 block[3] = {all, j, l};
                        u64 key = vk_hash(block, sizeof block);
                        dkey[at + y * bx + x] = !whole ? 0 : key ? key : 1;
                    }
                }
        }
    for (u32 i = t->layers * t->bricks; i < resident_pages(t); i++) dkey[i] = 0;
}
/* The levels of such a texture finer than floor, in dev (the order vk_image_resident takes), left without memory.
   A racing game's terrain is two 8192x8192 arrays of 68 layers with memory where the game maps its tiles: 429 MB
   of BC6H, and 109 MB of ASTC 8x8 that is 429 MB as the BC7 it is held as (four times its two bits a texel). On a GPU
   of 2 GB, whose budget is 1,360 MB, neither bind found memory, and the draws that sample them were skipped. The game
   maps its levels from 3 on whole and its finer ones where it looks, each a quarter of the one before: without level
   0 the two are 340 MB, without levels 0 and 1 210 MB. So where a texture's bind finds no memory, its finest levels
   go one at a time until it finds some (resident_bind_mapped), and its views are sampled no finer than the first
   level left (VK_EXT_image_view_min_lod, tex_view): a texture of half the resolution where the game asked for the
   full one, in place of none. A later bind takes one level back while the heap has room for it. Without the
   extension the bind is all or nothing, as before */
static void resident_floor(const Surf* t, u8* dev, u32 floor) {
    const VkExtent3D g = t->grain;
    const u32 d3 = t->type == VK_IMAGE_VIEW_TYPE_3D ? t->depth3d : 1;
    u32 at = 0;
    for (u32 layer = 0; layer < t->layers; layer++)
        for (u32 l = 0; l < t->tail_first; l++) {
            const u32 lw = t->w >> l ? t->w >> l : 1, lh = t->h >> l ? t->h >> l : 1, ld = d3 >> l ? d3 >> l : 1;
            const u32 n = (lw + g.width - 1) / g.width * ((lh + g.height - 1) / g.height) *
                          ((ld + g.depth - 1) / g.depth);
            if (l < floor) memset(dev + at, 0, n);
            at += n;
        }
}
/* such a texture's pages bound where memory maps any of their bytes and released where it maps none
   (vk_image_resident: what isn't bound reads as zeros, as the holes do), the ones bound set in want (resident_pages of
   them, zeroed; 2 where the memory is new). 1 when they all are. finer: the bind may take a level back */
static int resident_bind_at(Surf* t, u8* want, int finer_ok) {
    u32 pages = resident_pages(t);
    u64 bytes;
    /* without memory for the keys each block takes memory of its own, as before them */
    u64* ukey = calloc(pages + 1, sizeof *ukey);
    u64* dkey = ukey ? calloc(pages + 1, sizeof *dkey) : NULL;
    Mapped m = {t, want, dkey ? ukey : NULL};
    gmmu_pieces(t->gva, t->size, page_mapped, &m);
    u8* dev = malloc(pages);
    if (!dev) {
        free(ukey);
        free(dkey);
        return 0;
    }
    const int stacked = resident_order(t, want, dev, 0);
    if (!stacked) memcpy(dev, want, pages);
    if (dkey) resident_keys(t, ukey, dkey);
    /* the floor it had (resident_floor), or one level finer where the heap has that much room to spare: a fifth of
       its budget left after it */
    u32 floor = t->lod_floor;
    u8* finer = floor && finer_ok ? malloc(pages) : NULL;
    if (finer) {
        u64 usage, budget;
        vk_mem_use(&usage, &budget);
        memcpy(finer, dev, pages);
        resident_floor(t, finer, floor - 1);
        if (usage + vk_image_resident_need(t->img, finer, dkey, pages) <= budget / 5 * 4) floor--;
        free(finer);
    }
    if (floor) resident_floor(t, dev, floor);
    /* room made under the budget for the memory the bind takes: none for a block that joins the memory of its key */
    u64 need = vk_image_resident_need(t->img, dev, dkey, pages);
    if (need) vk_mem_trim(need, 0);
    int ok = vk_image_resident(t->img, dev, dkey, pages, &bytes);
    /* no memory for it: the finest levels go, one at a time, until it has (resident_floor). Their pages are released
       before the coarser ones are bound */
    u8* fresh = NULL; /* the pages a try gave memory, which a later one finds bound (2 in dev: to be loaded) */
    while (!ok && g_vk.has_view_min_lod && floor + 1 < t->tail_first && (fresh || (fresh = calloc(pages, 1)))) {
        for (u32 i = 0; i < pages; i++) fresh[i] |= dev[i] == 2;
        resident_floor(t, dev, ++floor);
        ok = vk_image_resident(t->img, dev, dkey, pages, &bytes);
    }
    if (fresh) {
        for (u32 i = 0; i < pages; i++)
            if (fresh[i] && dev[i]) dev[i] = 2;
        free(fresh);
    }
    if (ok && floor != t->lod_floor) {
        LOG_LIMIT(16, "vulkan: a %ux%ux%u texture of %u levels is sampled from level %u on, the device's memory short "
                      "of the finer ones\n", t->w, t->h, t->layers, t->levels, floor);
        t->lod_floor = floor;
    }
    if (!stacked || !resident_order(t, want, dev, 1)) memcpy(want, dev, pages);
    free(dev);
    free(ukey);
    free(dkey);
    vk_surf_bytes(t, bytes);
    return ok;
}
static int resident_bind_mapped(Surf* t, u8* want) { return resident_bind_at(t, want, 1); }
/* Another image that found no memory (vk_tex_shed): such a texture one level coarser, its finest level's memory
   released once the GPU is done with it. A page the bind gave memory (the game mapped it since) has no texels yet:
   the texture loads whole at its next use. The bytes it released */
u64 vk_tex_coarser(Surf* t) {
    if (!vk_tex_can_coarsen(t)) return 0;
    const u64 was = t->bytes;
    if (t->shed && g_settings.texture_system_memory) {
        /* its finest level not in system memory yet moved there, with those before it: their blocks released and
           bound again to system memory (in one batch, before the next submission), and the texture loaded again at
           its next use. It keeps every level, sampled over the bus where its blocks are in system memory, where giving
           the level up left the texture at half its resolution */
        const u32 n = t->sys_levels + 1u;
        const u64 freed = vk_image_sparse_level_bytes(t->img, n) - vk_image_sparse_level_bytes(t->img, t->sys_levels);
        g_bind_no_trim = 1;
        t->lod_floor = n;
        tex_bind_at(t, 0);
        vk_image_sparse_place(t->img, 1);
        t->lod_floor = 0;
        const int r = tex_bind_at(t, 0);
        vk_image_sparse_place(t->img, 0);
        g_bind_no_trim = 0;
        t->sys_levels = (u8)n;
        t->upload_valid = 0;
        g_shed_coarser++;
        return r < 0 ? 0 : freed;
    }
    if (t->sparse) { /* its finest level's blocks released; the levels left keep their memory and their texels */
        const u32 had = t->lod_floor;
        t->lod_floor++;
        if (tex_bind_at(t, 0) < 0) t->upload_valid = 0;
        g_shed_coarser += t->lod_floor > had;
        LOG_LIMIT(16, "vulkan: a %ux%ux%u texture of %u levels is sampled from level %u on, for another image's "
                      "memory\n", t->w, t->h, t->layers, t->levels, t->lod_floor);
        return was > t->bytes ? was - t->bytes : 0;
    }
    u8* want = calloc(resident_pages(t), 1);
    if (!want) return 0;
    t->lod_floor++;
    if (!resident_bind_at(t, want, 0)) t->upload_valid = 0;
    for (u32 i = 0; i < resident_pages(t); i++)
        if (want[i] == 2) t->upload_valid = 0;
    free(want);
    LOG_LIMIT(16, "vulkan: a %ux%ux%u texture of %u levels is sampled from level %u on, for another image's memory\n",
              t->w, t->h, t->layers, t->levels, t->lod_floor);
    return was > t->bytes ? was - t->bytes : 0;
}
int vk_tex_can_coarsen(const Surf* t) {
    if (!t->img || !g_vk.has_view_min_lod) return 0;
    /* a level's pixels taken from drawn targets are nowhere else: memory has none to load it from again */
    if (t->took_drawn) return 0;
    if (t->sparse) {
        const VkSparseShape* sh = vk_image_sparse_shape(t->img);
        if (t->shed && g_settings.texture_system_memory) return sh && t->sys_levels + 1u < sh->tail_first;
        return sh && t->lod_floor + 1 < sh->tail_first;
    }
    return t->bricks && t->lod_floor + 1 < t->tail_first;
}
int vk_tex_finer(Surf* t) {
    if (t->shed && t->sys_levels && t->upload_valid) {
        /* its levels in system memory back into the GPU's: released, bound again there, and loaded again */
        g_bind_no_trim = 1;
        t->lod_floor = t->sys_levels;
        tex_bind_at(t, 0);
        t->lod_floor = 0;
        const int r = tex_bind_at(t, 0);
        g_bind_no_trim = 0;
        t->sys_levels = 0;
        t->upload_valid = 0;
        g_shed_finer++;
        return r >= 0;
    }
    if (!t->shed || !t->lod_floor || !t->upload_valid) return 0;
    const u32 had = t->lod_floor;
    g_bind_no_trim = 1; /* the refine checked its room, and walks the textures: no trim inside it */
    const int r = tex_bind_at(t, 1);
    g_bind_no_trim = 0;
    if (r < 0 || t->lod_floor >= had) return 0;
    t->upload_valid = 0; /* the level taken back has no texels: its next use loads the texture again */
    return 1;
}
static int tex_patch_range(Upload* u, u64 a, u64 b);
/* such a texture's upload: its pages bound where it is mapped (resident_bind_mapped), then each bound brick staged as
   it is and deswizzled on the GPU as a surface of one row of blocks, into its place in its level and layer (an ASTC
   one's blocks decoded there, as its pieces are), and the levels of each bound mip tail as a texture's pieces are
   (tex_patch_range) */
static int resident_upload(Surf* t) {
    const VkFmt* f = &t->f;
    const VkExtent3D g = t->grain;
    const u32 pages = resident_pages(t), d3 = t->type == VK_IMAGE_VIEW_TYPE_3D ? t->depth3d : 1,
              across = g.width / f->bw * f->bpp;
    u8* want = calloc(pages, 1);
    if (!want) return 0;
    int ok = resident_bind_mapped(t, want);
    Upload u = {.cb = vk_cmd(), .t = t};
    vk_surf_use(u.cb, t, VK_LAYOUT(TRANSFER_DST_OPTIMAL), VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT);
    u32 i = 0;
    for (u32 layer = 0; layer < t->layers && ok; layer++)
        for (u32 l = 0; l < t->tail_first && ok; l++) {
            const u32 lw = t->w >> l ? t->w >> l : 1, lh = t->h >> l ? t->h >> l : 1, ld = d3 >> l ? d3 >> l : 1;
            u32 lbh, lbd;
            bl_level_blocks(t->h, d3, f, t->bh, t->bd, l, &lbh, &lbd);
            for (u32 z = 0; z < ld && ok; z += g.depth)
                for (u32 y = 0; y < lh && ok; y += g.height)
                    for (u32 x = 0; x < lw && ok; x += g.width, i++) {
                        if (!want[i]) continue;
                        const u64 from = layer * t->layer_size + (u64)(i - layer * t->bricks) * t->brick_bytes;
                        if (f->conv == VKC_ASTC) {
                            ok = tex_patch_range(&u, from, from + t->brick_bytes);
                            continue;
                        }
                        VkBlMove mv = {across, 8u << lbh, lbh, lbd, 0, 8u << lbh, 0, 1u << lbd, across};
                        const u64 lin = (u64)mv.slices * mv.rows * mv.lin_pitch;
                        u64 at;
                        VkBlSrc staged;
                        ok = stage_bl(&mv, t->gva + from, t->brick_bytes, &staged) && up_reserve(&u, lin);
                        if (!ok) break;
                        at = up_space(&u, lin, bl_lin_align(f->bpp));
                        up_open(&u);
                        if (!(ok = vk_bl_move_src(u.cb, &mv, &staged, u.scratch, at))) break;
                        u.moves++;
                        u.src[u.nreg] = u.scratch;
                        u.reg[u.nreg++] = (VkBufferImageCopy){
                            .bufferOffset = at,
                            .bufferRowLength = g.width,
                            .bufferImageHeight = g.height,
                            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, layer, 1},
                            .imageOffset = {(i32)x, (i32)y, (i32)z},
                            .imageExtent = {lw - x < g.width ? lw - x : g.width, lh - y < g.height ? lh - y : g.height,
                                            ld - z < g.depth ? ld - z : g.depth}};
                        atomic_fetch_add_explicit(&g_tex_upload_bytes, t->brick_bytes, memory_order_relaxed);
                    }
        }
    for (u32 k = 0; k < t->tails && ok; k++)
        if (want[t->layers * t->bricks + k])
            for (u32 layer = 0; layer < t->layers && ok; layer++)
                if (t->tails == 1 || layer == k)
                    ok = tex_patch_range(&u, layer * t->layer_size + resident_bricks_end(t),
                                         layer * t->layer_size + resident_levels_end(t));
    ok = up_flush(&u) && ok;
    if (!ok)
        LOG_LIMIT(1, "vulkan: out of memory or staging loading a %ux%ux%u texture's bricks\n", t->w, t->h,
                  t->layers * d3);
    free(want);
    return ok;
}
/* ------------------------------------------------------------ ASTC held as BC7, made between frames */
/* An ASTC texture held as BC7 (vk_astc_bc7) goes up decoded to RGBA8, which the game samples at once, and its BC7
   image is made after the frames' presents, straight from its ASTC blocks, which it keeps on the GPU beside the RGBA8
   image until then (vk_astc_keep, astc.c), VK_BC7_LATER_BLOCKS blocks a frame at most:
   uploading straight to BC7 held the game for the encoder, 50 to 90 ms when two arrays came in one frame, a second and
   more before the arrays went up a level at a time. Once whole, the BC7 image takes the RGBA8 one's place, which goes
   with its views when the frames that sample them are done. A write of the texture before then (a whole upload or
   pieces, which give it a new wgen) makes the encoder drop what it made and start over behind the others; one whole
   after it is loaded as RGBA8 again, and pieces of it go straight to BC7 while they are a frame's blocks or fewer.
   A texture the game writes more often than the encoder makes its BC7 image is held Exact instead (later_wrote) until
   it goes unwritten a while (later_cool). A texture whose memory is bound by tiles (resident_image), or that has holes
   in its mapping, is made BC7 and loaded straight to it */
static int is_bc7(VkFormat f) { return f == VK_FORMAT_BC7_UNORM_BLOCK || f == VK_FORMAT_BC7_SRGB_BLOCK; }
/* the RGBA8 format a BC7 one is decoded to before it is encoded, and back: the same sRGB */
static VkFormat later_rgba8(VkFormat bc7) {
    return bc7 == VK_FORMAT_BC7_SRGB_BLOCK ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
}
static VkFormat later_bc7(VkFormat rgba8) {
    return rgba8 == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_BC7_SRGB_BLOCK : VK_FORMAT_BC7_UNORM_BLOCK;
}
/* t's image in format fmt: what tex_create makes it (vf has to live until it is made), storage where fmt is sampled
   so too (*storage) */
static void tex_info(const Surf* t, VkFormat fmt, VkImageCreateInfo* ii, VkViewFormats* vf, int* storage) {
    VkFormatProperties fp;
    const int is3d = t->type == VK_IMAGE_VIEW_TYPE_3D;
    *ii = (VkImageCreateInfo){.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                              .imageType = is3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D,
                              .format = fmt,
                              .extent = {t->w, t->h, is3d ? t->depth3d : 1},
                              .mipLevels = t->levels,
                              .arrayLayers = t->layers,
                              .samples = vk_surf_samples(t),
                              .tiling = VK_IMAGE_TILING_OPTIMAL,
                              .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                       (t->msaa ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0),
                              .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    /* an ASTC texture's: the ASTC stream on the compute queue loads it (astc.c) */
    if (t->f.conv == VKC_ASTC && !t->msaa)
        vk_both_queues(&ii->sharingMode, &ii->queueFamilyIndexCount, &ii->pQueueFamilyIndices);
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, fmt, &fp);
    *storage = !t->msaa && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT);
    if (*storage) ii->usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    if (!is3d && t->layers >= 6 && t->w == t->h && !t->msaa) ii->flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    /* one its render targets can draw into (tex_create): each image made for it again keeps the usage */
    if (t->att_capable && fmt == t->f.vk)
        ii->usage |= t->f.depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    /* a multisampled one is loaded by drawing its samples from the guest's layout of them, through a view of their
       raw bytes (gpu/vk/msaa.c) */
    vk_view_formats(ii, vf, t->msaa ? vk_raw_format(t->f.bpp) : VK_FORMAT_UNDEFINED);
}
/* the textures whose BC7 images the encoder makes, in the order they were loaded, and what it did; the textures held
   Exact for their writes now */
static struct {
    Surf** q;
    u32 n, cap, hot;
    VkLaterStats stats;
} g_later;
/* the BC7 image made so far for t goes once the frames that wrote it are done */
static void later_drop_image(Surf* t) {
    if (t->bc7.img) {
        vk_defer_image(t->bc7.img, t->bc7.mem, VK_NULL_HANDLE, VK_NULL_HANDLE);
        vk_defer_bytes(t->bc7.bytes);
        atomic_fetch_add_explicit(&g_tex_frees, 1, memory_order_relaxed);
    }
    t->bc7.img = VK_NULL_HANDLE;
    t->bc7.mem = 0;
    t->bc7.bytes = 0;
    t->bc7.level = t->bc7.slice = t->bc7.row = 0;
}
/* t's RGBA8 image holds what its BC7 one has to, as of its wgen: queued, the encoder starting from its first block */
static void later_queue(Surf* t) {
    /* a queued one starts over on its new wgen; one that found no memory to keep its blocks stays RGBA8 */
    if (!t->bc7_later || t->bc7_hot || is_bc7(t->f.vk) || t->bc7.queued || !t->bc7.kept) return;
    if (g_later.n == g_later.cap) {
        u32 cap = g_later.cap ? g_later.cap * 2 : 256;
        Surf** q = realloc(g_later.q, (size_t)cap * sizeof *q);
        if (!q) {
            LOG_LIMIT(
                4,
                "vulkan: no memory to queue a %ux%ux%u ASTC texture for the BC7 encoder: it stays RGBA8, %llu MB, "
                "until it is loaded again\n",
                t->w, t->h, t->layers * t->depth3d, (unsigned long long)(t->bytes >> 20));
            return;
        }
        g_later.q = q;
        g_later.cap = cap;
    }
    g_later.q[g_later.n++] = t;
    t->bc7.queued = 1;
    t->bc7.wgen = t->wgen;
    t->bc7.level = t->bc7.slice = t->bc7.row = 0;
}
/* the queue's first texture to its end */
static void later_to_back(void) {
    Surf* t = g_later.q[0];
    memmove(g_later.q, g_later.q + 1, (size_t)(g_later.n - 1) * sizeof *g_later.q);
    g_later.q[g_later.n - 1] = t;
}
/* s out of the queue, and the BC7 image being made for it with it */
static void later_unqueue(Surf* s) {
    if (!s->bc7.queued) return;
    u32 i = 0;
    while (i < g_later.n && g_later.q[i] != s) i++;
    if (i < g_later.n) {
        memmove(g_later.q + i, g_later.q + i + 1, (size_t)(g_later.n - i - 1) * sizeof *g_later.q);
        g_later.n--;
    }
    later_drop_image(s);
    s->bc7.queued = 0;
}
static void kind_unqueue(Surf* t);
void vk_tex_later_forget(Surf* s) {
    kind_unqueue(s);
    later_unqueue(s);
    vk_astc_unkeep(s);
    if (s->bc7_hot) g_later.hot--;
    s->bc7_hot = 0;
}
/* the frames the encoder takes to make t's BC7 image, VK_BC7_LATER_BLOCKS blocks a frame */
static u32 later_frames(const Surf* t) {
    const int is3d = t->type == VK_IMAGE_VIEW_TYPE_3D;
    u64 blocks = 0;
    for (u32 l = 0; l < t->levels; l++) {
        const u32 lw = t->w >> l ? t->w >> l : 1, lh = t->h >> l ? t->h >> l : 1;
        const u32 slices = is3d ? (t->depth3d >> l ? t->depth3d >> l : 1) : t->layers;
        blocks += (u64)((lw + 3) / 4) * ((lh + 3) / 4) * slices;
    }
    return (u32)((blocks + VK_BC7_LATER_BLOCKS - 1) / VK_BC7_LATER_BLOCKS);
}
/* written now, t would be written again before the encoder could make its BC7 image and the game sample that a frame:
   no more frames since its last write than the encoder takes, plus one. A write a frame is one a frame too many for
   any texture, and one of 32768 blocks or more takes as many frames as it has of them */
static int later_soon(const Surf* t) { return t->bc7_wrote && g_vk_present + 1 - t->bc7_wrote <= later_frames(t) + 1; }
/* t, an ASTC texture held as BC7, written (a whole load or pieces, a new wgen): written again soon, it is held Exact,
   out of the queue: the encoder's work would be dropped at its next write, and pieces of a BC7 image are encoded where
   the game waits for them */
static void later_wrote(Surf* t) {
    if (!t->bc7_later) return;
    if (!t->bc7_hot && later_soon(t)) {
        t->bc7_hot = 1;
        g_later.hot++;
        g_later.stats.went_hot++;
        later_unqueue(t);
    }
    t->bc7_wrote = g_vk_present + 1;
}
/* t used: held Exact for its writes and unwritten since for four times the frames its encode takes, plus one, and a
   second at 30 fps at least, it is read more than written: queued to be made BC7 again */
static void later_cool(Surf* t) {
    if (!t->bc7_hot) return;
    const u32 quiet = 4 * (later_frames(t) + 1);
    if (g_vk_present + 1 - t->bc7_wrote < (quiet > 30 ? quiet : 30)) return;
    t->bc7_hot = 0;
    g_later.hot--;
    g_later.stats.cooled++;
    later_queue(t);
}
void vk_tex_later_stats(VkLaterStats* s) {
    *s = g_later.stats;
    s->hot = g_later.hot;
    s->waiting = g_later.n;
    s->waiting_bytes = 0;
    for (u32 i = 0; i < g_later.n; i++) s->waiting_bytes += g_later.q[i]->bytes;
}
/* The class of t's memory (devmem.h, ledger.c k_owner_prio) follows what the cache does with t: low while memory has
   its pixels, as vk_mem_trim evicts it first and loads it again, and medium once it took pixels from render targets
   (took_drawn), which the cache keeps until nothing lossless is left. A texture in pieces or with sparse blocks keeps
   the low class of its owner: the driver only moves its memory sooner */
static void tex_drawn(Surf* t, int drawn) {
    if (t->took_drawn == drawn) return;
    t->took_drawn = drawn;
    vk_devmem_priority(t->mem, drawn ? DM_PRIO_MID : DM_PRIO_LOW);
}
/* t's image as img (memory mem, bytes bytes) of format fmt, in UNDEFINED or (copied) TRANSFER_DST_OPTIMAL: the old one
   and its views go once the frames that sample them are done */
int vk_tex_image_own(Surf* s, VkImage* img, DevMem* mem, u64* bytes) {
    VkImageCreateInfo ii;
    VkViewFormats vf;
    int storage;
    tex_info(s, s->f.vk, &ii, &vf, &storage);
    return vk_cache_image_create(&ii, img, mem, VK_OWN_TEXTURE | VK_OWN_WRITTEN, bytes);
}
static void tex_image_swap(Surf* t, VkImage img, DevMem mem, u64 bytes, VkFormat fmt, int copied) {
    vk_surf_before_reset(t);
    vk_tex_unhost(t); /* its targets draw into its old image: images of their own first (docs/dev/one-image.md) */
    for (int i = 0; i < t->nsv; i++) vk_defer_image(VK_NULL_HANDLE, 0, t->sv[i].v, VK_NULL_HANDLE);
    t->nsv = 0;
    if (t->present) vk_defer_image(VK_NULL_HANDLE, 0, t->present, VK_NULL_HANDLE); /* the old image's */
    t->present = VK_NULL_HANDLE;
    vk_defer_image(t->img, t->mem, VK_NULL_HANDLE, VK_NULL_HANDLE);
    vk_defer_bytes(t->bytes);
    atomic_fetch_add_explicit(&g_tex_frees, 1, memory_order_relaxed);
    t->img = img;
    t->mem = mem;
    vk_pool_map_swapped(t);
    if (t->took_drawn) vk_devmem_priority(mem, DM_PRIO_MID); /* new memory has the low class of its owner */
    if (t->movable) vk_devmem_owner(mem, t);
    vk_surf_bytes(t, bytes);
    t->f.vk = fmt;
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, fmt, &fp);
    t->storage_capable = !t->msaa && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT);
    t->layout = copied ? VK_LAYOUT(TRANSFER_DST_OPTIMAL) : VK_IMAGE_LAYOUT_UNDEFINED;
    t->stage = copied ? VK_PIPELINE_STAGE_2_COPY_BIT : 0;
    t->access = copied ? VK_ACCESS_2_TRANSFER_WRITE_BIT : 0;
}
/* t, held as BC7 and loaded whole again: an RGBA8 image in place of its BC7 one, which the load fills and the encoder
   makes BC7 again (later_queue). 0 when no memory was found for it: the texture is left out until a check finds some,
   as any image that finds none */
static int later_rgba8_again(Surf* t) {
    VkImageCreateInfo ii;
    VkViewFormats vf;
    VkImage img;
    DevMem mem;
    u64 bytes;
    int storage;
    const VkFormat rgba8 = later_rgba8(t->f.vk);
    tex_info(t, rgba8, &ii, &vf, &storage);
    if (!vk_cache_image_create(&ii, &img, &mem, VK_OWN_TEXTURE | (t->movable ? VK_OWN_MOVES : 0), &bytes)) {
        LOG_LIMIT(4,
                  "vulkan: no memory for the RGBA8 image (%llu MB) a %ux%ux%u ASTC texture held as BC7 is loaded again "
                  "into: it is left out until a check finds some\n",
                  (unsigned long long)(bytes >> 20), t->w, t->h, t->layers * t->depth3d);
        return 0;
    }
    tex_image_swap(t, img, mem, bytes, rgba8, 0);
    return 1;
}
/* makes t's BC7 image on from where the encoder got, up to left BC7 blocks, from the ASTC blocks t keeps
   (vk_bc7_encode_kept): the RGBA8 image is not read. A strip is whole rows of ASTC blocks, so the frame's first one
   (begun 0: nothing was made in this frame yet) goes whatever its size, and one that the blocks left don't hold waits
   for the next frame. Whole levels one after another that the blocks left hold are one encode
   (vk_bc7_encode_kept_levels): a texture's small levels, a few blocks each, took one each, with its barriers and
   fills, which cost the GPU about as much as one of thousands of blocks. The blocks it took */
static u32 later_encode(VkCommandBuffer cb, Surf* t, u32 left, int begun) {
    const int is3d = t->type == VK_IMAGE_VIEW_TYPE_3D;
    const u64 cap = vk_bc7_strip_blocks();
    const u32 bh = t->f.bh, unit = vk_bc7_kept_unit(t);
    const int first = !t->bc7.level && !t->bc7.slice && !t->bc7.row;
    u32 used = 0;
    /* the BC7 image's copies after the last frame's into it (from nothing when the encoder starts on it) */
    vk_barrier(cb, t->bc7.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
               first ? 0 : VK_ACCESS_2_TRANSFER_WRITE_BIT,
               first ? VK_IMAGE_LAYOUT_UNDEFINED : VK_LAYOUT(TRANSFER_DST_OPTIMAL), VK_PIPELINE_STAGE_2_COPY_BIT,
               VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_LAYOUT(TRANSFER_DST_OPTIMAL));
    while (t->bc7.level < t->levels && (!used || used < left)) {
        const u32 l = t->bc7.level, lw = t->w >> l ? t->w >> l : 1, lh = t->h >> l ? t->h >> l : 1;
        const u32 slices = is3d ? (t->depth3d >> l ? t->depth3d >> l : 1) : t->layers;
        const u32 cx = (lw + 3) / 4, cy = (lh + 3) / 4, ny = (lh + bh - 1) / bh;
        const u64 room = left > used ? left - used : 1, slice_blocks = (u64)cx * cy;
        const int keyed = l < VK_TEX_MAX_LEVELS && (t->bc7.keyed >> l & 1);
        /* a level the BC7 cache has: copied from it, a sixteenth of the encoder's cost a block counted */
        if (keyed && !t->bc7.slice && !t->bc7.row &&
            vk_bc7_cache_level(cb, t, t->bc7.key[l], l, lw, lh, slices, is3d)) {
            used += (u32)((slice_blocks * slices + 15) / 16);
            t->bc7.level++;
            atomic_fetch_add_explicit(&g_tex_cache_hits, 1, memory_order_relaxed);
            continue;
        }
        if (!t->bc7.slice && !t->bc7.row && slice_blocks * slices <= room && slice_blocks * slices <= cap) {
            /* this level whole, and the whole levels after it that the blocks left and the scratch hold, up to one of
               another build or one the BC7 cache has (copied from it next): one encode */
            const u32 build = vk_bc7_build(lw, lh, is3d ? slices : 1);
            u64 blocks = slice_blocks * slices;
            u32 count = 1;
            for (u32 k = l + 1; k < t->levels && k < VK_TEX_MAX_LEVELS; k++, count++) {
                const u32 kw = t->w >> k ? t->w >> k : 1, kh = t->h >> k ? t->h >> k : 1;
                const u32 kz = is3d ? (t->depth3d >> k ? t->depth3d >> k : 1) : t->layers;
                const u64 more = (u64)((kw + 3) / 4) * ((kh + 3) / 4) * kz;
                if (blocks + more > room || blocks + more > cap || vk_bc7_build(kw, kh, is3d ? kz : 1) != build ||
                    ((t->bc7.keyed >> k & 1) && vk_bc7_cache_find(t->bc7.key[k]) == more * 16))
                    break;
                blocks += more;
            }
            SNX_ZONE_TV(z_enc, "texture BC7 encode", blocks * 16, "%ux%u levels %u to %u", lw, lh, l, l + count - 1);
            if (!vk_bc7_encode_kept_levels(cb, t, t->bc7.img, l, count)) break;
            used += (u32)blocks;
            for (u32 k = l; k < l + count; k++) {
                /* each level's blocks read back for the cache, where it has room for them now */
                const u32 kw = t->w >> k ? t->w >> k : 1, kh = t->h >> k ? t->h >> k : 1;
                const u32 kz = is3d ? (t->depth3d >> k ? t->depth3d >> k : 1) : t->layers;
                if (k < VK_TEX_MAX_LEVELS && (t->bc7.keyed >> k & 1))
                    vk_bc7_capture_level(cb, t->bc7.img, t->bc7.key[k], k, kw, kh, kz, is3d);
                atomic_fetch_add_explicit(&g_tex_cache_misses, 1, memory_order_relaxed);
            }
            t->bc7.level += count;
            continue;
        }
        u32 nz = 1, n;
        if (!t->bc7.row && slice_blocks <= room && slice_blocks <= cap) {
            /* whole slices, as many as the blocks left and the scratch take */
            u64 k = room / slice_blocks, by_cap = cap / slice_blocks;
            if (k > by_cap) k = by_cap;
            nz = slices - t->bc7.slice < k ? slices - t->bc7.slice : (u32)k;
            n = ny;
        } else {
            /* rows of ASTC blocks of one slice, as many as hold the BC7 block rows the blocks left and the scratch
               take, whole 4x4 blocks: a multiple of unit, and one such strip at least a frame */
            u64 k = room / cx, by_cap = cap / cx;
            if (k > by_cap) k = by_cap;
            k = k * 4 / bh / unit * unit;
            if (!k && (used || begun)) break; /* less than a strip is left of the frame's blocks */
            if (!k) k = unit;
            n = ny - t->bc7.row < k ? ny - t->bc7.row : (u32)k;
        }
        const u32 y = t->bc7.row * bh, rows = lh - y < n * bh ? lh - y : n * bh;
        u64 blocks = (u64)cx * ((rows + 3) / 4) * nz;
        SNX_ZONE_TV(z_enc, "texture BC7 encode", blocks * 16, "%ux%u level %u", lw, lh, l);
        if (!vk_bc7_encode_kept(cb, t, t->bc7.img, l, t->bc7.slice, nz, t->bc7.row, n)) break;
        used += (u32)blocks;
        if (n == ny)
            t->bc7.slice += nz;
        else if ((t->bc7.row += n) == ny) {
            t->bc7.row = 0;
            t->bc7.slice++;
        }
        if (t->bc7.slice == slices) {
            /* the level whole: its blocks read back for the cache, where it has room for them now */
            if (keyed) vk_bc7_capture_level(cb, t->bc7.img, t->bc7.key[l], l, lw, lh, slices, is3d);
            t->bc7.slice = 0;
            t->bc7.level++;
            atomic_fetch_add_explicit(&g_tex_cache_misses, 1, memory_order_relaxed);
        }
    }
    return used;
}
void vk_tex_later_frame(void) {
    if (!g_later.n || !vk_cmd_ready()) return;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    u32 left = VK_BC7_LATER_BLOCKS;
    SNX_ZONE(z, "vk BC7 later");
    /* each texture is put back once at most (skipped) for a failed load, and once for a write */
    for (u32 skipped = 0; left && g_later.n && skipped < g_later.n;) {
        Surf* t = g_later.q[0];
        if (t->kind_want) { /* its blocks' kind first, which can take it to BC1, BC4 or BC5 (vk_tex_kind_frame) */
            later_to_back();
            skipped++;
            continue;
        }
        if (t->bc7.wgen != t->wgen) {
            /* written since the encoder started: what it made goes, and the texture waits behind the others */
            if (t->bc7.img) g_later.stats.restarted++;
            later_drop_image(t);
            t->bc7.wgen = t->wgen;
            later_to_back();
            continue;
        }
        if (!t->upload_valid) { /* its upload is tried again first: the RGBA8 image isn't whole */
            later_to_back();
            skipped++;
            continue;
        }
        if (!t->bc7.img) {
            VkImageCreateInfo ii;
            VkViewFormats vf;
            int storage;
            tex_info(t, later_bc7(t->f.vk), &ii, &vf, &storage);
            vk_surf_touch(t); /* used now: the trim that makes room for the image leaves t, and t first in the queue */
            /* it takes the texture's place (tex_image_swap), with the texture as its owner where that moves */
            if (!vk_cache_image_create(&ii, &t->bc7.img, &t->bc7.mem, VK_OWN_TEXTURE | (t->movable ? VK_OWN_MOVES : 0),
                                       &t->bc7.bytes)) {
                LOG_LIMIT(4,
                          "vulkan: no memory for the BC7 image (%llu MB) of a %ux%ux%u ASTC texture: it stays RGBA8, "
                          "%llu MB, and the encoder tries again in the next frame\n",
                          (unsigned long long)(t->bc7.bytes >> 20), t->w, t->h, t->layers * t->depth3d,
                          (unsigned long long)(t->bytes >> 20));
                t->bc7.img = VK_NULL_HANDLE;
                t->bc7.mem = 0;
                t->bc7.bytes = 0;
                later_to_back();
                break;
            }
        }
        if (!cb) {
            vk_render_end(); /* copies and dispatches happen outside rendering passes */
            cb = vk_cmd();
        }
        u32 used = later_encode(cb, t, left, left < VK_BC7_LATER_BLOCKS);
        g_later.stats.blocks += used;
        left = used < left ? left - used : 0;
        if (t->bc7.level < t->levels) {
            if (!used) break; /* no descriptor set left: the next frame goes on */
            continue;
        }
        /* whole: in the RGBA8 image's place, in the layout that one was sampled in */
        const VkImageLayout was = vk_surf_layout(t);
        const VkPipelineStageFlags2 stage = t->stage;
        const VkAccessFlags2 access = t->access;
        g_later.stats.made++;
        g_later.stats.freed += t->bytes > t->bc7.bytes ? t->bytes - t->bc7.bytes : 0;
        tex_image_swap(t, t->bc7.img, t->bc7.mem, t->bc7.bytes, later_bc7(t->f.vk), 1);
        if (was == VK_LAYOUT(SHADER_READ_ONLY_OPTIMAL) || was == VK_IMAGE_LAYOUT_GENERAL)
            vk_surf_use(cb, t, was, stage, access);
        vk_astc_unkeep(t); /* the blocks it was made from */
        memset(&t->bc7, 0, sizeof t->bc7);
        memmove(g_later.q, g_later.q + 1, (size_t)(g_later.n - 1) * sizeof *g_later.q);
        g_later.n--;
    }
    if (cb) vk_submit_recorded(); /* its own submission, after the present's */
}

/* ------------------------------------------------------------ moves out of a block that is emptied */
/* The design is DXVK's defragmentation (DxvkMemoryAllocator's chunk relocation, 2.5): devmem.c picks a block of the
   GPU's heap that holds little and takes no more requests in it, and the textures in it are moved to the runs of other
   blocks, a few a present, so that the block goes back to the driver. A move makes the texture's image again with no
   new block (DevMemWant.existing), copies every level on the GPU, and puts the new image in the old one's place as the
   BC7 encoder does (tex_image_swap): the old image and its views go when the frames that sample them are done.

   A texture moves when it is a cache texture with all its memory in one allocation (t->movable): not a render target,
   a copy of one, an image the GPU writes, or an image whose memory follows its mapping (sparse, bricks). One whose BC7
   image is being made waits for it. When an image finds no run, the block is left as it is (vk_devmem_moving_stop) */
#define DEFRAG_BYTES      (32ull << 20) /* the most a present copies */
#define DEFRAG_BYTES_LATE (8ull << 20)  /* after a frame later than the game's pace, which a move would make later */
#define DEFRAG_MAX   32u           /* textures asked for a present */
/* t's image into a new one of the same shape whose memory `want` places, copied on cb, under the old allocation's
   owner in the ledger (none when it had none): the new image takes the old one's place (tex_image_swap) and the layout
   t had. bytes: the new one's. 1 when moved, 0 when no memory held it. The defrag's moves and the second tier's
   (vk_tex_demote, vk_tex_promote) */
static int tex_move(VkCommandBuffer cb, Surf* t, const DevMemWant* want, u64* bytes) {
    VkImageCreateInfo ii;
    VkViewFormats vf;
    int storage;
    tex_info(t, t->f.vk, &ii, &vf, &storage);
    VkImage img;
    DevMem mem;
    if (vk_devmem_image(&ii, want, &img, &mem) != VK_SUCCESS) return 0;
    DevMemInfo was_info, info;
    vk_devmem_info(t->mem, &was_info);
    if (was_info.tag) vk_mem_track(mem, was_info.tag - 1);
    vk_devmem_info(mem, &info);
    *bytes = info.size;
    const VkImageLayout was = vk_surf_layout(t);
    const VkPipelineStageFlags2 stage = t->stage;
    const VkAccessFlags2 access = t->access;
    /* an image in UNDEFINED holds nothing to copy */
    const int copied = was != VK_IMAGE_LAYOUT_UNDEFINED;
    if (copied) {
        const VkImageAspectFlags aspect = vk_aspect(&t->f);
        const int is3d = t->type == VK_IMAGE_VIEW_TYPE_3D;
        vk_surf_use(cb, t, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), VK_PIPELINE_STAGE_2_COPY_BIT,
                    VK_ACCESS_2_TRANSFER_READ_BIT);
        vk_barrier(cb, img, aspect, VK_PIPELINE_STAGE_2_NONE, 0, VK_IMAGE_LAYOUT_UNDEFINED,
                   VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_LAYOUT(TRANSFER_DST_OPTIMAL));
        VkImageCopy rg[VK_TEX_MAX_LEVELS];
        const u32 levels = ii.mipLevels < VK_TEX_MAX_LEVELS ? ii.mipLevels : VK_TEX_MAX_LEVELS;
        for (u32 l = 0; l < levels; l++) {
            const VkImageSubresourceLayers sub = {.aspectMask = aspect,
                                                  .mipLevel = l,
                                                  .layerCount = is3d ? 1 : ii.arrayLayers};
            rg[l] = (VkImageCopy){.srcSubresource = sub,
                                  .dstSubresource = sub,
                                  .extent = {ii.extent.width >> l ? ii.extent.width >> l : 1,
                                             ii.extent.height >> l ? ii.extent.height >> l : 1,
                                             ii.extent.depth >> l ? ii.extent.depth >> l : 1}};
        }
        rec_CmdCopyImage(cb, t->img, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), img, VK_LAYOUT(TRANSFER_DST_OPTIMAL),
                         levels, rg);
    }
    vk_devmem_owner(t->mem, NULL); /* the old allocation is not given out again */
    tex_image_swap(t, img, mem, info.size, t->f.vk, copied);
    if (copied && was != VK_LAYOUT(TRANSFER_DST_OPTIMAL)) vk_surf_use(cb, t, was, stage, access);
    return 1;
}
/* t's image in a free run of another block of its class, copied on cb. 1 when moved, 0 when no run held it */
static int tex_defrag_move(VkCommandBuffer cb, Surf* t, u64* bytes) {
    DevMemInfo was_info;
    vk_devmem_info(t->mem, &was_info);
    /* in the blocks of its class: the owner's (textures low), or medium once drawn into (tex_drawn) */
    const u32 owner = was_info.tag ? was_info.tag - 1 : VK_OWN_TEXTURE;
    const DevMemWant want = {.at = DM_DEVICE,
                             .existing = 1,
                             .low = vk_mem_owner_prio(owner) == DM_PRIO_LOW && !t->took_drawn};
    const u64 was_bytes = t->bytes;
    if (!tex_move(cb, t, &want, bytes)) return 0;
    if (vk_devmem_emptying()) vk_defer_moved(was_bytes); /* released into a block closed to requests */
    return 1;
}
/* A sparse texture's block or mip tail, a page of a texture in bricks, or a granule of the buffer cache's pages,
   moved out of the block of device memory being emptied (memory.c, "blocks that move"; pagespace.c): its regions'
   texels, or its bytes, copied out to scratch in the defrag's submission, the memory bound in the batch after it,
   and copied back in the next submission. Each region has a slot of 64 KiB,
   which holds a sparse block's texels or a tail level's whatever the image's format: an ASTC texture held as RGBA8 or
   BC7 has 16 or 4 times the bytes its guest blocks say (t->f), so the bytes are not counted from t->f. The scratch is
   the blocklinear one (vk_bl_scratch), which stays from one defrag to the next */
#define DEFRAG_SPARSE_SLOT  VK_SPARSE_MOVE_BYTES
#define DEFRAG_SPARSE_SLOTS 64u /* a defrag's slots: 4 MiB, the least the blocklinear scratch holds */
typedef struct {
    Surf* t;     /* a texture's, NULL for a granule of pages */
    void* owner; /* a granule's (VK_MOVE_PAGE) */
    VkBuffer buf;
    u64 offset; /* a granule's sparse buffer and its range there */
    DevMem from, to;
    u64 bytes;                                      /* the new allocation's */
    VkBufferImageCopy copy[VK_SPARSE_MOVE_REGIONS]; /* its regions, a slot each */
    u32 ncopy;
    int copied;        /* the texels were copied out: the image held some */
    int moved;         /* its memory was bound again (vk_image_sparse_move_end) */
    VkImageLayout was; /* the texture's layout, stage and access before the defrag's first copy of it */
    VkPipelineStageFlags2 stage;
    VkAccessFlags2 access;
} SparseMove;
/* m's copies of regions r[0..n), a slot each from slot `at` on */
static void sparse_copies(SparseMove* m, const VkSparseImageMemoryBind* r, u32 n, u32 at) {
    for (u32 i = 0; i < n; i++)
        m->copy[i] = (VkBufferImageCopy){
            .bufferOffset = (u64)(at + i) * DEFRAG_SPARSE_SLOT,
            .imageSubresource = {r[i].subresource.aspectMask, r[i].subresource.mipLevel, r[i].subresource.arrayLayer,
                                 1},
            .imageOffset = r[i].offset,
            .imageExtent = r[i].extent};
    m->ncopy = n;
}
/* the blocklinear scratch for a defrag's sparse moves, after the transfers and dispatches that used it before: NULL
   when there is none */
static VkBuffer sparse_scratch(VkCommandBuffer cb) {
    u64 cap;
    const VkBuffer scratch = vk_bl_scratch((u64)DEFRAG_SPARSE_SLOTS * DEFRAG_SPARSE_SLOT, &cap);
    if (!scratch) return VK_NULL_HANDLE;
    /* after all the work recorded before that used the scratch, or wrote a granule of pages the copies read */
    const VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                 .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                 .srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                 .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                                 .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT};
    const VkDependencyInfo dep = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    rec_CmdPipelineBarrier2(cb, &dep);
    return scratch;
}
/* m's texels out to its slots on cb, with the layout as it was before the defrag's first copy of its texture (the
   moves before it, sp[0..nsp)) */
static void sparse_copy_out(VkCommandBuffer cb, SparseMove* m, const SparseMove* sp, u32 nsp, VkBuffer scratch) {
    u32 first = 0;
    while (first < nsp && sp[first].t != m->t) first++;
    m->was = first < nsp ? sp[first].was : vk_surf_layout(m->t);
    m->stage = first < nsp ? sp[first].stage : m->t->stage;
    m->access = first < nsp ? sp[first].access : m->t->access;
    m->copied = m->was != VK_IMAGE_LAYOUT_UNDEFINED; /* an image in UNDEFINED holds nothing to copy */
    if (!m->copied) return;
    vk_surf_use(cb, m->t, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), VK_PIPELINE_STAGE_2_COPY_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT);
    rec_CmdCopyImageToBuffer(cb, m->t->img, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), scratch, m->ncopy, m->copy);
}
/* after the copies out went to the queue: the memory bound again in the batch after them, and the copies back in, in
   the next submission, after the batch, for the moves that took place; each texture copied back in its layout */
static void sparse_moves_end(SparseMove* sp, u32 nsp, VkBuffer scratch) {
    vk_sparse_batch_flush(); /* the binds waiting in the batch go first: a batch binds a range once */
    for (u32 i = 0; i < nsp; i++) {
        sp[i].moved = sp[i].t ? vk_image_sparse_move_end(sp[i].t->img, sp[i].from, sp[i].to)
                              : vk_pages_move_end(sp[i].owner, sp[i].from, sp[i].to);
        if (!sp[i].moved) continue; /* to is freed: its allocation was gone meanwhile */
        vk_devmem_moved(sp[i].bytes);
        if (vk_devmem_emptying()) vk_defer_moved(sp[i].bytes); /* released into a block closed to requests */
    }
    VkCommandBuffer cb = vk_cmd();
    const VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                 .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                                 .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                 .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                                 .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT};
    const VkDependencyInfo dep = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    rec_CmdPipelineBarrier2(cb, &dep);
    for (u32 i = 0; i < nsp; i++) {
        if (!sp[i].copied || !sp[i].moved) continue;
        if (!sp[i].t) {
            const VkBufferCopy c = {.srcOffset = sp[i].copy[0].bufferOffset, .dstOffset = sp[i].offset,
                                    .size = sp[i].bytes};
            rec_CmdCopyBuffer(cb, scratch, sp[i].buf, 1, &c);
            continue;
        }
        vk_surf_use(cb, sp[i].t, VK_LAYOUT(TRANSFER_DST_OPTIMAL), VK_PIPELINE_STAGE_2_COPY_BIT,
                    VK_ACCESS_2_TRANSFER_WRITE_BIT);
        rec_CmdCopyBufferToImage(cb, scratch, sp[i].t->img, VK_LAYOUT(TRANSFER_DST_OPTIMAL), sp[i].ncopy,
                                 sp[i].copy);
    }
    for (u32 i = 0; i < nsp; i++) { /* back in its layout once, where the defrag's first copy of it changed it */
        if (!sp[i].t) continue;
        u32 first = 0;
        while (sp[first].t != sp[i].t) first++;
        if (first == i && sp[i].copied) vk_surf_use(cb, sp[i].t, sp[i].was, sp[i].stage, sp[i].access);
    }
    /* the copies back before the work after them: what reads or writes the pages' bytes, and the next use of the
       scratch, whose copies into it (a flush's, surface.c) would otherwise overtake these reads of it */
    const VkMemoryBarrier2 back = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                   .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                                   .srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                   .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                   .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    const VkDependencyInfo d = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &back};
    rec_CmdPipelineBarrier2(cb, &d);
    vk_submit_recorded();
    /* the compute queue's next batch after the copies back: a dispatch reads the buffer cache's pages in place */
    vk_compute_after_gfx(vk_last_submit());
}
void vk_tex_defrag_frame(u64 frame_ns, u64 period_ns) {
    if (!vk_cmd_ready()) return;
    const u64 cap = period_ns && frame_ns > period_ns ? DEFRAG_BYTES_LATE : DEFRAG_BYTES;
    DevMem mems[DEFRAG_MAX];
    void* owners[DEFRAG_MAX];
    u64 usage, budget;
    vk_mem_use(&usage, &budget);
    const u32 n = vk_devmem_moving(mems, owners, DEFRAG_MAX, budget);
    if (!n) return;
    SNX_ZONE(z, "vk defrag");
    VkCommandBuffer cb = VK_NULL_HANDLE;
    u64 moved = 0;
    SparseMove sp[DEFRAG_MAX];
    u32 nsp = 0, slots = 0;
    VkBuffer scratch = VK_NULL_HANDLE;
    for (u32 i = 0; i < n && moved < cap; i++) {
        if (!cb) {
            vk_render_end(); /* copies happen outside rendering passes */
            cb = vk_cmd();
        }
        if (VK_MOVE_IS_PAGE(owners[i])) {
            SparseMove* m = &sp[nsp];
            *m = (SparseMove){.owner = owners[i], .from = mems[i]};
            if (!scratch && !(scratch = sparse_scratch(cb))) {
                vk_devmem_moving_stop(); /* no room for the scratch: the block stays as it is */
                break;
            }
            const int r = vk_pages_move_begin(m->owner, m->from, &m->to, &m->buf, &m->offset);
            if (r < 0) continue;
            if (!r) {
                vk_devmem_moving_stop();
                break;
            }
            DevMemInfo info;
            vk_devmem_info(m->to, &info);
            m->bytes = info.size;
            if (slots == DEFRAG_SPARSE_SLOTS || m->bytes > DEFRAG_SPARSE_SLOT) { /* the rest at the next present */
                vk_devmem_free(m->to);
                break;
            }
            m->copy[0].bufferOffset = (u64)slots * DEFRAG_SPARSE_SLOT;
            m->ncopy = 1;
            const VkBufferCopy c = {.srcOffset = m->offset, .dstOffset = m->copy[0].bufferOffset, .size = m->bytes};
            rec_CmdCopyBuffer(cb, m->buf, scratch, 1, &c);
            m->copied = 1;
            slots++;
            moved += m->bytes;
            nsp++;
            continue;
        }
        if (VK_MOVE_IS_SPARSE(owners[i])) {
            SparseMove* m = &sp[nsp];
            *m = (SparseMove){.t = VK_MOVE_SPARSE_SURF(owners[i]), .from = mems[i]};
            if (!(m->t->sparse || m->t->bricks) || !m->t->img) continue;
            if (!scratch && !(scratch = sparse_scratch(cb))) {
                vk_devmem_moving_stop(); /* no room for the scratch: the block stays as it is */
                break;
            }
            VkSparseImageMemoryBind regions[VK_SPARSE_MOVE_REGIONS];
            u32 nregion = 0;
            const int r =
                vk_image_sparse_move_begin(m->t->img, m->from, &m->to, regions, VK_SPARSE_MOVE_REGIONS, &nregion);
            if (r < 0) continue;
            if (!r) {
                vk_devmem_moving_stop();
                break;
            }
            if (slots + nregion > DEFRAG_SPARSE_SLOTS) { /* the scratch is full: the rest moves at the next present */
                vk_devmem_free(m->to);
                break;
            }
            DevMemInfo info;
            vk_devmem_info(m->to, &info);
            m->bytes = info.size;
            sparse_copies(m, regions, nregion, slots);
            slots += nregion;
            sparse_copy_out(cb, m, sp, nsp, scratch);
            moved += m->bytes;
            nsp++;
            continue;
        }
        /* an owner is the texture or buffer entry while it holds that memory: tex_image_swap, vk_defer_image and
           vk_defer_buffer take it off first */
        Surf* t = VK_MOVE_IS_BUF(owners[i]) ? NULL : owners[i];
        if (t && (t->mem != mems[i] || (!t->is_rt && t->bc7.img))) continue;
        u64 bytes = 0;
        int r = !t           ? vk_buf_move(cb, VK_MOVE_BUF_INDEX(owners[i]), mems[i], &bytes)
                : t->is_rt ? vk_rt_move(cb, t, &bytes)
                           : tex_defrag_move(cb, t, &bytes);
        if (r < 0) continue;
        if (!r) {
            vk_devmem_moving_stop();
            break;
        }
        vk_devmem_moved(bytes);
        moved += bytes;
    }
    if (cb) vk_submit_recorded(); /* its own submission, as the BC7 encoder's */
    if (nsp) sparse_moves_end(sp, nsp, scratch);
}

/* ------------------------------------------------------------ ASTC held by what its blocks hold */
/* Under astc_textures's BC7 (0), on a GPU that samples BCn but not ASTC, an ASTC texture whose blocks hold luminance alone is
   held as BC4, luminance and alpha as BC5, opaque colour on one line a 4x4 block as BC1 (gpu/texture/astc_kind.h, read
   from each block's endpoint modes), whatever the room: an eighth, a quarter and an eighth of RGBA8's memory, BC1 and
   BC4 half of BC7's. Their encoders are a pass each, near the decoder's cost: a new texture's image in its format is
   made from its kept blocks once the GPU has read their kind (vk_tex_kind_frame), and one whose bytes the memo knows,
   or that loads again, goes up straight to it (vk_astc_upload). The rest is held as BC7. Not a 3D texture, nor one with holes in its mapping (BC7 whatever the mode) */
static int astc_by_kind(const VkFmt* f, VkImageViewType vt, int holes) {
    return f->conv == VKC_ASTC && g_settings.astc_textures == 0 && g_vk.feat.textureCompressionBC && !holes &&
           vt != VK_IMAGE_VIEW_TYPE_3D;
}
/* ------------------------------------------------------------ textures in system memory */
/* The second tier. On a GPU of 2 GB under a desktop, the driver's budget for this process is 1.3 GB, and a racing
   game's race needs about 2: the cache evicted and loaded again 5,000 to 7,000 textures in 4 minutes, each a load
   (and an encode) where it was used next. The device takes any image in system memory too (memory type 1 of a
   GeForce GT 1030, which no CPU maps), and samples it there over the bus. So where the trim would evict a texture
   (surface.c), its image is copied on the GPU into one in system memory and takes its place: slower to sample, but
   there, with nothing to load again; and a demoted texture the frames use is moved back while the GPU's memory has
   room (vk_tex_promote_frame). Not a sparse, bricked, multisampled or depth image, or one whose BC7 image is being
   made between frames */
static u64 g_sys_out, g_sys_back, g_sys_bytes;
void vk_tex_sysmem_stats(u64* out, u64* back, u64* bytes) { *out = g_sys_out, *back = g_sys_back, *bytes = g_sys_bytes; }
static int tex_moves(const Surf* t) {
    return t->img && t->mem && !t->sparse && !t->bricks && !t->msaa && !t->f.depth && !t->f.stencil && !t->is_rt &&
           !t->crop && !t->bc7.queued && !t->kind_want && vk_surf_layout(t) != VK_IMAGE_LAYOUT_UNDEFINED && t->upload_valid;
}
/* t's image moved by `want` on the frame's command buffer (a rendering pass open ends): tex_move */
static int tex_move_now(Surf* t, const DevMemWant* want, u64* bytes) {
    vk_render_end();
    return tex_move(vk_cmd(), t, want, bytes);
}
u64 vk_tex_demote(Surf* t) {
    if (!g_settings.texture_system_memory || t->demoted || !tex_moves(t)) return 0;
    const u64 was = t->bytes;
    DevMemWant want = {.at = DM_SYSTEM, .image = 1};
    u64 bytes;
    if (!tex_move_now(t, &want, &bytes)) return 0;
    vk_surf_bytes(t, 0); /* none of the GPU's memory: the budget's bytes are those */
    t->demoted = 1;
    t->sys_bytes = bytes;
    g_sys_out++;
    g_sys_bytes += bytes;
    return was;
}
void vk_tex_sys_left(Surf* t) {
    if (t->is_rt || !t->demoted) return;
    t->demoted = 0;
    g_sys_bytes -= t->sys_bytes;
    t->sys_bytes = 0;
    t->sys_reads = 0;
    t->sys_read_at = 0;
}
int vk_tex_promote(Surf* t) {
    if (!t->demoted || !tex_moves(t)) return 0;
    DevMemWant want = {.at = DM_DEVICE, .image = 1, .low = !t->took_drawn, .moves = t->movable}; /* low: a texture's */
    u64 bytes;
    if (!tex_move_now(t, &want, &bytes)) return 0;
    vk_tex_sys_left(t);
    g_sys_back++;
    return 1;
}

/* the log's name of a format an ASTC texture is held in */
static const char* astc_held_name(VkFormat f) {
    return vk_astc_bcn(f) ? vk_astc_bcn_name(vk_astc_bcn(f))
           : is_bc7(f)    ? (f == VK_FORMAT_BC7_SRGB_BLOCK ? "BC7 sRGB" : "BC7")
                          : (f == VK_FORMAT_R8G8B8A8_SRGB ? "RGBA8 sRGB" : "RGBA8");
}
/* what the blocks of a texture of kind take (VK_ASTC_KIND_*): a format, or why the usual one */
static int astc_kind_outcome(u32 kind, int srgb, int unread) {
    if (unread) return VK_ASTC_KIND_UNREAD;
    switch (snx_astc_kind_as(kind, srgb)) {
        case SNX_ASTC_AS_BC4: return VK_ASTC_KIND_BC4;
        case SNX_ASTC_AS_BC5: return VK_ASTC_KIND_BC5;
        case SNX_ASTC_AS_BC1: return kind & SNX_ASTC_CHROMA ? VK_ASTC_KIND_BC1 : VK_ASTC_KIND_SRGB_GREY;
        default: break;
    }
    return kind & SNX_ASTC_OTHER                                 ? VK_ASTC_KIND_OTHER
           : (kind & SNX_ASTC_CHROMA) && (kind & SNX_ASTC_ALPHA) ? VK_ASTC_KIND_COLOUR_ALPHA
           : kind & SNX_ASTC_CHROMA                              ? VK_ASTC_KIND_LINES
                                                                 : VK_ASTC_KIND_SRGB_ALPHA;
}
/* the image format of an outcome that has one: BC4 and BC5 UNORM (there is no sRGB BC4 or BC5), BC1 as sRGB or not */
/* Opaque colour that BC1 holds only roughly (more than one line in a 4x4 block: VK_ASTC_KIND_LINES), held as BC1
   all the same, half BC7's bytes: astc_lines_bc1=2, or its Auto (0) once the images have run short of memory
   (g_vk.bc1_tight); Never (1) by default. Half of a racing game's ASTC textures are such, and on a GPU of 2 GB its race needs more than
   the budget: the cache evicted and made again 5,000 to 7,000 textures in 4 minutes */
static int astc_lines_bc1(void) {
    return g_settings.astc_lines_bc1 == 2 || (g_settings.astc_lines_bc1 == 0 && g_vk.bc1_tight);
}
static VkFormat astc_kind_vk(int outcome, int srgb) {
    return outcome == VK_ASTC_KIND_BC4   ? VK_FORMAT_BC4_UNORM_BLOCK
           : outcome == VK_ASTC_KIND_BC5 ? VK_FORMAT_BC5_UNORM_BLOCK
           : outcome == VK_ASTC_KIND_BC1 || outcome == VK_ASTC_KIND_SRGB_GREY ||
                   (outcome == VK_ASTC_KIND_LINES && astc_lines_bc1())
               ? (srgb ? VK_FORMAT_BC1_RGBA_SRGB_BLOCK : VK_FORMAT_BC1_RGBA_UNORM_BLOCK)
               : VK_FORMAT_UNDEFINED;
}
/* ------------------------------------------------------------ a new ASTC texture's blocks' kind, read on the GPU */
/* Under astc_by_kind, a new ASTC texture goes up at once as Auto holds one of unknown kind (BC7 at load for an Ounce
   game, else RGBA8: Exact, or BC7 between frames) and keeps its blocks (vk_astc_keep) beside its image. Its upload
   records astc_kind.comp's read of them (vk_astc_kind_read), and the frame's present after its submission is done
   reads the words that come back (kind_frame): where the kind takes BC1, BC4 or BC5 (astc_kind_vk), an image in that
   format is made from the kept blocks, as an upload straight to it makes it, and takes the image's place; the blocks go
   either way, but for a texture whose BC7 image the encoder still makes from them. Reading each block on the CPU as
   the texture was made took 58 to 78% of the GPU thread in the bursts of one game's race, where it loads
   new parts of the track, and 21% of it over 15 s. A texture written before its read lands is read again from the
   blocks its new upload kept, KIND_TRIES reads at most. The kinds of bytes read before are kept (g_kind.memo, by the
   hash of the bytes and their layout): a texture evicted and made again goes up straight to its format, as before.
   Not a sparse texture (its image is bound by levels), whose blocks are not read: it stays as Auto holds the rest */
#define KIND_TRIES 4
static struct {
    Surf** q; /* the textures whose kind is to be read, in the order they were made */
    u32 n, cap;
    struct {
        u64 key;
        u32 kind;
    } memo[4096];
} g_kind;
/* the memo's key of a texture's bytes, whose hash is hash: with the layout they are read in */
static u64 kind_key(u64 hash, u32 w, u32 h, u32 d3, u32 layers, u32 levels, const VkFmt* f, int bl, u32 bh, u32 bd,
                    u32 tile_w, u32 pitch, u64 layer_size, int srgb, u64 size) {
    const u64 shape[8] = {(u64)w << 32 | h,
                          (u64)d3 << 32 | layers,
                          (u64)levels << 32 | f->bw << 8 | f->bh,
                          (u64)bl << 48 | (u64)bh << 32 | (u64)bd << 16 | tile_w,
                          pitch,
                          layer_size,
                          (u64)srgb,
                          size};
    return (hash ^ vk_hash(shape, sizeof shape)) | 1;
}
/* t into the queue: its kind to be read */
static void kind_queue(Surf* t) {
    if (g_kind.n == g_kind.cap) {
        const u32 cap = g_kind.cap ? g_kind.cap * 2 : 256;
        Surf** q = realloc(g_kind.q, (size_t)cap * sizeof *q);
        if (!q) {
            vk_astc_kind_seen(VK_ASTC_KIND_UNREAD, t->kind_ns, 0);
            return;
        }
        g_kind.q = q;
        g_kind.cap = cap;
    }
    g_kind.q[g_kind.n++] = t;
    t->kind_want = 1;
}
/* t out of the queue, and its read on its way let go */
static void kind_unqueue(Surf* t) {
    if (!t->kind_want) return;
    u32 i = 0;
    while (i < g_kind.n && g_kind.q[i] != t) i++;
    if (i < g_kind.n) {
        memmove(g_kind.q + i, g_kind.q + i + 1, (size_t)(g_kind.n - i - 1) * sizeof *g_kind.q);
        g_kind.n--;
    }
    vk_astc_kind_release(t->kind_slot);
    t->kind_slot = 0;
    t->kind_want = 0;
    t->kind_again = 0;
}
/* t's read recorded in cb, of the blocks its last upload kept: none left to try, or none recorded, and it is not
   read */
static void kind_record(VkCommandBuffer cb, Surf* t) {
    if (!t->kind_want || t->kind_slot || !t->bc7.kept || t->kind_tries >= KIND_TRIES) return;
    t->kind_slot = vk_astc_kind_read(cb, t);
    t->kind_wgen = t->wgen;
    t->kind_tries++;
}
/* t, held as BC1, BC4 or BC5 for what its blocks held, loaded whole again (not its first load): its blocks may hold
   more now, which its format would not show, and the CPU reads none of them. So an image of the format Auto holds one
   of unknown kind in takes its image's place, which the load fills (RGBA8 made BC7 between frames where Auto is BC7),
   its blocks kept, and the GPU reads their kind again: vk_tex_kind_frame takes it to BC1, BC4 or BC5 again where the
   kind says so. 0 when no memory was found for it: the texture is left out until a check finds some, as any image that
   finds none */
static int kind_again(Surf* t) {
    const int srgb = (int)(t->fkey >> 31);
    VkFormat to = vk_tic_format(t->fkey & 0x7FFFF, srgb).vk;
    const int later = is_bc7(to) && !g_vk.astc_at_load;
    if (later) to = later_rgba8(to);
    VkImageCreateInfo ii;
    VkViewFormats vf;
    VkImage img;
    DevMem mem;
    u64 bytes;
    int storage;
    tex_info(t, to, &ii, &vf, &storage);
    if (!vk_cache_image_create(&ii, &img, &mem, VK_OWN_TEXTURE | (t->movable ? VK_OWN_MOVES : 0), &bytes)) {
        LOG_LIMIT(4,
                  "vulkan: no memory for the %s image (%llu MB) a %ux%ux%u ASTC texture held as %s is loaded again "
                  "into while its blocks' kind is read: it is left out until a check finds some\n",
                  astc_held_name(to), (unsigned long long)(bytes >> 20), t->w, t->h, t->layers * t->depth3d,
                  astc_held_name(t->f.vk));
        return 0;
    }
    const u32 was = vk_astc_bcn(t->f.vk);
    tex_image_swap(t, img, mem, bytes, to, 0);
    t->bc7_later = (u8)later;
    t->kind_key = 0;
    t->kind_ns = 0;
    t->kind_tries = 0;
    if (!t->kind_want) kind_queue(t);
    t->kind_again = (u8)was;
    return 1;
}
/* what a texture's kind came to (its outcome, the CPU's time on it), its image's format now to: as it was made, or
   loaded again while held as BC1, BC4 or BC5 (kind_again), the same format or another */
static void kind_seen(const Surf* t, int outcome, u64 ns, VkFormat to) {
    vk_astc_kind_seen(outcome, ns, !t->kind_again ? 0 : vk_astc_bcn(to) == t->kind_again ? 1 : 2);
}
/* the kind of t's blocks, from the words of its read: the walk's over every level of every layer as tex_upload reads
   them, until no BCn format is left (gpu/texture/astc_kind.h) */
static u32 kind_of_words(const Surf* t, const u32* words, int srgb) {
    const VkFmt* f = &t->f;
    u32 kind = 0;
    for (u32 layer = 0; layer < t->layers; layer++) {
        u64 at = (u64)layer * t->layer_size;
        for (u32 l = 0; l < t->levels && at < t->size; l++) {
            const u32 lw = t->w >> l ? t->w >> l : 1, lh = t->h >> l ? t->h >> l : 1;
            const u32 ld = t->depth3d >> l ? t->depth3d >> l : 1;
            const u32 tw = (lw + f->bw - 1) / f->bw, th = (lh + f->bh - 1) / f->bh, rowb = tw * f->bpp;
            u32 lbh = 0, lbd = 0;
            const u64 lsz = t->bl ? bl_level_size(t->w, t->h, t->depth3d, f, t->bh, t->bd, t->tile_w, l, &lbh, &lbd)
                                  : (u64)t->pitch * th * ld;
            const u32 gobs_x = t->bl ? bl_level_gobs_x(rowb, th, ld, t->bh, t->bd, t->tile_w) : 0;
            const u64 stop = snx_astc_level_stop(t->size - at, tw, th, ld, t->bl ? 0 : t->pitch, gobs_x, lbh, lbd);
            kind |= snx_astc_level_kind_firsts(words + ((u64)layer * t->levels + l) * 4, stop, srgb);
            if (snx_astc_kind_done(kind, srgb)) return kind;
            at += lsz;
        }
    }
    return kind;
}
/* t's image in format to (BC1, BC4 or BC5), made from its kept blocks in cb, in its image's place: 0 when there was no
   memory for it, or it could not be made */
static int kind_image(VkCommandBuffer cb, Surf* t, VkFormat to) {
    VkImageCreateInfo ii;
    VkViewFormats vf;
    VkImage img;
    DevMem mem;
    u64 bytes;
    int storage;
    tex_info(t, to, &ii, &vf, &storage);
    vk_surf_touch(t); /* used now: the trim that makes room for the image leaves t */
    if (!vk_cache_image_create(&ii, &img, &mem, VK_OWN_TEXTURE, &bytes)) {
        LOG_LIMIT(4, "vulkan: no memory for the %s image (%llu MB) of a %ux%ux%u ASTC texture: it stays %s, %llu MB\n",
                  astc_held_name(to), (unsigned long long)(bytes >> 20), t->w, t->h, t->layers * t->depth3d,
                  astc_held_name(t->f.vk), (unsigned long long)(t->bytes >> 20));
        return 0;
    }
    vk_barrier(cb, img, VK_IMAGE_ASPECT_COLOR_BIT, VK_PIPELINE_STAGE_2_NONE, 0, VK_IMAGE_LAYOUT_UNDEFINED,
               VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_LAYOUT(TRANSFER_DST_OPTIMAL));
    if (!vk_astc_bcn_kept(cb, t, img, vk_astc_bcn(to))) {
        vk_defer_image(img, mem, VK_NULL_HANDLE, VK_NULL_HANDLE);
        vk_defer_bytes(bytes);
        atomic_fetch_add_explicit(&g_tex_frees, 1, memory_order_relaxed);
        LOG_LIMIT(4, "vulkan: the %s image of a %ux%ux%u ASTC texture could not be made: it stays %s\n",
                  astc_held_name(to), t->w, t->h, t->layers * t->depth3d, astc_held_name(t->f.vk));
        return 0;
    }
    /* the BC7 encoder's work on it, and the background's, end: their images are of another format */
    later_unqueue(t);
    if (t->bc7_hot) g_later.hot--;
    t->bc7_hot = 0;
    t->bc7_later = 0;
    vk_astc_forget(t, ~0u);
    /* in the old image's place, in the layout that one was sampled in */
    const VkImageLayout was = vk_surf_layout(t);
    const VkPipelineStageFlags2 stage = t->stage;
    const VkAccessFlags2 access = t->access;
    tex_image_swap(t, img, mem, bytes, to, 1);
    if (was == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL || was == VK_IMAGE_LAYOUT_GENERAL)
        vk_surf_use(cb, t, was, stage, access);
    return 1;
}
/* t's kind read, or given up: out of the queue, and its blocks let go unless the BC7 encoder still makes its image
   from them (RGBA8 now, queued or held Exact for its writes, later_cool) */
static void kind_let_go(Surf* t) {
    if (!t->bc7_later || is_bc7(t->f.vk)) vk_astc_unkeep(t);
    kind_unqueue(t);
}
/* the 4x4 blocks of t's levels and layers: what vk_astc_bcn_kept makes */
static u64 kind_blocks(const Surf* t) {
    u64 blocks = 0;
    for (u32 l = 0; l < t->levels; l++) {
        const u32 lw = t->w >> l ? t->w >> l : 1, lh = t->h >> l ? t->h >> l : 1;
        blocks += (u64)((lw + 3) / 4) * ((lh + 3) / 4) * t->layers;
    }
    return blocks;
}
void vk_tex_kind_frame(void) {
    if (!g_kind.n || !vk_cmd_ready()) return;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    u64 left = VK_KIND_FRAME_BLOCKS;
    SNX_ZONE(z, "vk ASTC kinds");
    for (u32 i = 0; i < g_kind.n;) {
        Surf* t = g_kind.q[i];
        const u64 started = plat_ns();
        if (!t->kind_slot) { /* none on its way: recorded once its upload is whole, its tries left */
            if (t->kind_tries >= KIND_TRIES) {
                kind_seen(t, VK_ASTC_KIND_UNREAD, t->kind_ns, VK_FORMAT_UNDEFINED);
                kind_let_go(t);
                continue;
            }
            if (t->upload_valid) {
                if (!cb) {
                    vk_render_end(); /* dispatches and copies happen outside rendering passes */
                    cb = vk_cmd();
                }
                kind_record(cb, t);
            }
            t->kind_ns += plat_ns() - started;
            i++;
            continue;
        }
        const u32* words = vk_astc_kind_words(t->kind_slot);
        if (!words) { /* its submission is not done */
            i++;
            continue;
        }
        if (t->kind_wgen != t->wgen) { /* written since its blocks were read: read again */
            vk_astc_kind_release(t->kind_slot);
            t->kind_slot = 0;
            continue;
        }
        const int srgb = (int)(t->fkey >> 31);
        const u32 kind = kind_of_words(t, words, srgb);
        const int outcome = astc_kind_outcome(kind, srgb, 0);
        const VkFormat to = astc_kind_vk(outcome, srgb);
        const u64 blocks = to != VK_FORMAT_UNDEFINED ? kind_blocks(t) : 0;
        if (blocks > left && left < VK_KIND_FRAME_BLOCKS) { /* the next frame makes it, which reads its words again */
            t->kind_ns += plat_ns() - started;
            i++;
            continue;
        }
        if (t->kind_key) {
            g_kind.memo[(t->kind_key >> 52) & 4095].key = t->kind_key;
            g_kind.memo[(t->kind_key >> 52) & 4095].kind = kind;
        }
        if (to != VK_FORMAT_UNDEFINED) {
            if (!cb) {
                vk_render_end();
                cb = vk_cmd();
            }
            const VkFormat was = t->f.vk;
            if (kind_image(cb, t, to))
                LOG_LIMIT(32,
                          "vulkan: a %ux%ux%u ASTC %ux%u texture of %u levels holds %s: held as %s, made from its "
                          "blocks in place of %s\n",
                          t->w, t->h, t->layers, t->f.bw, t->f.bh, t->levels, vk_astc_kind_name(outcome),
                          astc_held_name(to), astc_held_name(was));
            left = blocks < left ? left - blocks : 0;
        }
        kind_seen(t, outcome, t->kind_ns + (plat_ns() - started), to);
        /* the trim that made room for an image may have evicted others before t (vk_tex_later_forget): on from t's
           place now, which the next one takes */
        i = 0;
        while (i < g_kind.n && g_kind.q[i] != t) i++;
        kind_let_go(t);
    }
    if (cb) vk_submit_recorded(); /* its own submission, after the present's */
    SNX_ZONE_END(z);
}

/* 1 when every subresource was copied; 0 when memory or staging ran out, and upload_valid keeps it for a retry */
static int tex_upload_(Surf* t);
/* t's hosted targets that hold pixels memory lacks, published: a load of all of t from memory writes their texels in the
   image they share, and the take that copied them again after it before is no more (docs/dev/one-image.md). A load of
   pieces leaves out the pieces under them (take_cover) */
static void tex_hosted_publish(Surf* t) {
    for (Surf* s = t->hosted; s; s = s->host_next)
        if (vk_surf_flush_size(s) && !vk_surf_publish(s)) vk_surf_flush(s, NULL);
}
/* a texture's upload as a profiler zone (SNX_TRACY builds) */
static int tex_upload(Surf* t) {
    tex_hosted_publish(t);
    SNX_ZONE_V(z, "texture upload", t->size);
    /* the console's GPU samples guest memory where it is: the upload is the runtime's own work, which a game that
       sizes its frame by its GPU timer must not count (stamp.c). In a racing game's race the uploads were 2.3 ms of
       the 13.7 ms a present its timer read, and 6 ms of 14.8 where memory ran short */
    vk_stamp_runtime_begin();
    int r = tex_upload_(t);
    vk_stamp_runtime_end();
    SNX_ZONE_END(z);
    return r;
}
static int tex_upload_(Surf* t) {
    const VkFmt* f = &t->f;
    SNX_ZONE_T(z_up, "texture upload", "%ux%u", t->w, t->h);
    SNX_ZONE_VALUE(z_up, t->size);
    /* the format family at a glance on the timeline: compressed, sRGB, depth/stencil, plain color */
    SNX_ZONE_COLOR(z_up, f->depth ? 0x2980B9 : f->conv == VKC_ASTC ? 0x8E44AD
                                               : (t->fkey >> 31)      ? 0xD35400
                                                                      : 0x27AE60);
    g_tex_loads.uploads++;
    if (!t->bricks) /* a brick at a time for the others */
        atomic_fetch_add_explicit(&g_tex_upload_bytes, t->size, memory_order_relaxed);
    /* loaded before: not its first load */
    const int loaded = t->wgen != 0;
    /* blocks it kept before this upload: the graphics queue may still read them (a kind read, a BC7 encode) */
    const int kept_before = t->bc7.kept != VK_NULL_HANDLE;
    if (t->upload_valid || !t->bc7_wrote) later_wrote(t); /* the first load, or a write: not a failed one tried again */
    t->upload_valid = 0;
    t->wgen = vk_surf_gen(); /* even a new texture at a reused address invalidates an old target's copy */
    tex_drawn(t, 0);         /* memory's own texels again, until tex_take_drawn copies targets in */
    vk_surf_relist(t);
    vk_render_end();                                     /* copies and clears happen outside rendering passes */
    if (t->msaa) return t->upload_valid = vk_ms_load(t); /* its samples drawn from the guest's layout of them */
    if (t->bricks) return t->upload_valid = resident_upload(t);
    /* held as BC1, BC4 or BC5 for what its blocks held, and loaded before: they are read again */
    if (loaded && f->conv == VKC_ASTC && vk_astc_bcn(f->vk) && !kind_again(t)) return t->upload_valid = 0;
    /* held as BC7 and whole: RGBA8 again, made BC7 again between frames */
    if (t->bc7_later && is_bc7(f->vk) && !later_rgba8_again(t)) return t->upload_valid = 0;
    /* its blocks kept beside the RGBA8 image as they are decoded, for the BC7 image made from them between frames */
    if (t->bc7_later && !is_bc7(f->vk) && !vk_astc_keep(t))
        LOG_LIMIT(4,
                  "vulkan: no memory to keep the blocks of a %ux%ux%u ASTC texture for its BC7 image: it stays RGBA8, "
                  "%llu MB, until it is loaded again\n",
                  t->w, t->h, t->layers * t->depth3d, (unsigned long long)(t->bytes >> 20));
    /* and for the GPU's read of their kind (vk_tex_kind_frame): with no memory to keep them, it is not read */
    if (t->kind_want && !vk_astc_keep(t)) {
        vk_astc_kind_seen(VK_ASTC_KIND_UNREAD, t->kind_ns, 0);
        kind_unqueue(t);
    }
    t->bc7.keyed = 0; /* the BC7 cache's keys of the bytes loaded now, below */
    /* a sparse texture: the levels guest memory maps get memory first, and only they are copied */
    int bound = !t->sparse || tex_bind(t) >= 0;
    /* a new ASTC texture whose bytes are the CPU's: decoded and encoded on the compute queue (vk.h's ASTC stream). Not
       on a thread that records into a list (draw_batches=2's worker): its uses of the texture and its layout changes
       go into the list, which runs at the splice, after the stream's batch can be submitted. Its draws sampled the
       texture with no decode and in the wrong layout (the validation layer's UNDEFINED against GENERAL) */
    const int stream = !kept_before && vk_astc_stream_fits(t) && astc_stream_guest(t) && !vk_rec_listing();
    VkCommandBuffer cb = vk_cmd();
    vk_surf_use(stream ? vk_astc_stream_cmd() : cb, t, VK_LAYOUT(TRANSFER_DST_OPTIMAL),
                VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    int is3d = t->type == VK_IMAGE_VIEW_TYPE_3D;
    u32 layers = t->layers, d3 = is3d ? t->depth3d : 1;
    /* a strip's scratch rows keep the buffer that big (vk_bl_scratch): VK_PART_SHARE of the cap at most */
    u64 band = g_vk.alloc_cap / VK_PART_SHARE < TEX_BAND ? g_vk.alloc_cap / VK_PART_SHARE : TEX_BAND;
    int complete = 1;
    Upload u = {.cb = cb, .t = t};
    /* an ASTC array a level at a time, every layer of it in one pass (vk_astc_upload_layers): an upload of one game's
       144 layers of 96x96 in 7 levels was a thousand dispatches and copies of one row of blocks each. Not a sparse
       one, whose layers are bound apart */
    const int astc_layers = f->conv == VKC_ASTC && !t->sparse && !is3d && layers > 1;
    for (u32 layer = 0; layer < (astc_layers ? 1 : layers) && complete; layer++) {
        u64 at = layer * t->layer_size;
        for (u32 l = 0; l < t->levels && complete; l++) {
            u32 lw = t->w >> l, lh = t->h >> l, ld = d3 >> l;
            if (!lw) lw = 1;
            if (!lh) lh = 1;
            if (!ld) ld = 1;
            u32 tw = (lw + f->bw - 1) / f->bw, th = (lh + f->bh - 1) / f->bh;
            u32 rowb = tw * f->bpp, lbh = 0, lbd = 0;
            u64 lsz = t->bl ? bl_level_size(t->w, t->h, d3, f, t->bh, t->bd, t->tile_w, l, &lbh, &lbd)
                            : (u64)t->pitch * th * ld;
            u32 gobs_x = bl_level_gobs_x(rowb, th, ld, t->bh, t->bd, t->tile_w);
            if (t->sparse && !vk_image_sparse_bound(t->img, layer, l, 0, lh, 0, ld, 0)) {
                at += lsz;
                continue;
            }
            if (f->conv == VKC_ASTC) { /* decoded on the GPU from its block rows, deswizzled on the GPU */
                LevelSource ls = {t, t->gva + at, lsz, rowb, th, lbh, lbd, gobs_x, astc_layers, stream};
                /* the BC7 cache's key of a level held as BC7, straight (vk_astc_upload takes it) or between frames
                   (kept for the encoder there), hashed before the upload stages the same bytes. Not a sparse
                   texture's, which memory maps not whole. A very large level straight to BC7 goes into the cache in
                   pieces whatever its size (vk_astc_quick) */
                const u32 nlayers = astc_layers ? layers : 1, slices = astc_layers ? layers : ld;
                const int straight = is_bc7(f->vk), later = t->bc7_later && !straight;
                u64 content[2];
                const int keyed = (straight || later) && (!t->sparse || t->shed) && l < VK_TEX_MAX_LEVELS &&
                                  (vk_astc_cached(lw, lh, slices) || (straight && vk_astc_quick(lw, lh, slices))) &&
                                  astc_content(&ls, nlayers, content);
                if (keyed && later) {
                    const VkFormat bc7 = later_bc7(f->vk);
                    vk_bc7_level_key(content, lw, lh, is3d ? ld : 1, nlayers, f->bw, f->bh,
                                     bc7 == VK_FORMAT_BC7_SRGB_BLOCK, vk_bc7_build(lw, lh, is3d ? ld : 1),
                                     t->bc7.key[l]);
                    t->bc7.keyed |= 1u << l;
                }
                const u64* key_content = keyed && straight ? content : NULL;
                complete = up_flush(&u); /* after the hash, which can submit: the batch's buffer is the one recording */
                /* the stream's command buffer again: the hash's landing can submit, which submits the stream's */
                VkCommandBuffer acb = stream ? vk_astc_stream_cmd() : u.cb;
                complete =
                    complete &&
                    (astc_layers ? vk_astc_upload_layers(acb, t, lw, lh, l, 0, layers, astc_rows, &ls, key_content)
                                 : vk_astc_upload(acb, t, 0, 0, lw, lh, ld, l, layer, astc_rows, &ls, key_content));
                u.scratch = VK_NULL_HANDLE; /* astc_rows may have grown the scratch buffer: asked for again */
                u.cap = 0;
            } else {
                UpLevel lv = {l, layer, lw, lh, ld, rowb, th, (u32)vk_tc_converts(f)};
                u32 align = bl_lin_align(f->bpp);
                if (lv.conv) {
                    lv.tc = vk_tc_shape(f, lw);
                    if (lv.tc.in_align > align) align = lv.tc.in_align;
                }
                lv.pitch = (rowb + align - 1) / align * align;
                lv.gobs_x = gobs_x;
                complete = t->bl ? level_upload_bl(&u, &lv, t->gva + at, lsz, lbh, lbd, band)
                                 : level_upload_pitch(&u, &lv, t->gva + at, lsz, band);
            }
            if (!complete)
                LOG_LIMIT(1, "vulkan: out of memory or staging uploading a %ux%u texture level (left out)\n", lw, lh);
            at += lsz;
        }
    }
    complete = up_flush(&u) && complete && bound;
    if (complete) {
        later_queue(t);
        kind_record(vk_cmd(), t); /* the read of the blocks it kept, in the upload's command buffer */
    }
    return t->upload_valid = complete;
}

/* change checks: a hash of the whole texture, 4 KiB at a time, the same whichever way its bytes are reached (the
   sampled check for big long-stable textures is vk_sample_hash) */
#define MEM_HASH_PIECE 4096u
static u64 g_tex_hashes; /* texture memory hashed to learn whether it changed, whole or sampled (vk_tex_hashes) */
u64 vk_tex_hashes(void) { return g_tex_hashes; }
static u64 tex_sample_hash(u64 gva, u64 size) {
    g_tex_hashes++;
    return vk_sample_hash(gva, size);
}
static u64 mem_hash(u64 gva, u64 size) {
    u64 piece[MEM_HASH_PIECE / 8];
    u64 h = 1469598103934665603ull;
    g_tex_hashes++;
    /* bytes the GPU holds are trapped: they hash as their owner (vk_guest_peek), so the texture is read in pieces.
       Every byte counts: the CPU rewrites part of a page (a row of a texture, half a GOB's rows) */
    u8* p = own_any() ? NULL : gmem_ptr(gva, size);
    u64 tag;
    /* all of it one GPU-owned range (an engine's result: a video's picture from VIC, a copy's): its owner's identity
       there, the pattern vk_guest_peek writes over each piece, not that pattern hashed byte by byte, 0.7 ms a frame
       for a video's 8 MB picture */
    if (!p && vk_guest_owned_whole(gva, size, &tag)) return snx_fnv_step(h, tag);
    for (u64 o = 0; o < size; o += MEM_HASH_PIECE) {
        u64 n = size - o < MEM_HASH_PIECE ? size - o : MEM_HASH_PIECE;
        if (!p) vk_guest_peek(gva + o, piece, n);
        h = snx_fnv_step(h, vk_hash(p ? p + o : (const u8*)piece, n));
    }
    return h;
}
/* the hash of t's memory: of all of it, or for a sparse one or one with holes in its mapping loaded a piece at a time,
   of each run the GPU's page table maps of it with where it lies, as its holes read as zeros (a 2D sparse texture can
   be hundreds of megabytes of them) and a run mapped or unmapped changes the runs. The runs are taken RUNS_BATCH at a
   time under the page table's index lock, and hashed after it is free: mem_hash takes pend_lock and may land results,
   and a thread that holds pend_lock waits for the index lock (guest_covered in renderer.c). Hashed inside
   gmmu_pieces, the GPU thread and one game's UnmapPhysicalMemory each held the lock the other waited for, with
   vk_lock held too, and the game stopped before its title screen */
#define RUNS_BATCH 64
typedef struct {
    u64 next; /* where the next batch starts: the end of the last run taken */
    u32 n;
    struct {
        u64 gva, n;
    } run[RUNS_BATCH];
} RunsTaken;
static void runs_take(void* ctx, u64 gva, u64 cpu, u64 n) {
    RunsTaken* r = ctx;
    (void)cpu;
    if (r->n == RUNS_BATCH) return;
    r->run[r->n].gva = gva;
    r->run[r->n].n = n;
    r->n++;
    r->next = gva + n;
}
static u64 tex_hash(const Surf* t) {
    u64 h = 1469598103934665603ull, at = t->gva, end = t->gva + t->size;
    if ((!t->sparse || t->shed) && !t->piecewise) return mem_hash(t->gva, t->size);
    while (at < end) {
        RunsTaken r = {0};
        gmmu_pieces(at, end - at, runs_take, &r);
        for (u32 i = 0; i < r.n; i++)
            h = snx_fnv_step(snx_fnv_step(h, r.run[i].gva - t->gva), mem_hash(r.run[i].gva, r.run[i].n));
        if (r.n < RUNS_BATCH) break;
        at = r.next;
    }
    return h;
}
/* A linear texture over memory a shader wrote in place, the write not done yet: its bytes are copied from the
   import on the GPU, after the write, as hashing them would wait for the submit and all the work before it. One game's
   exposure histogram, a 64x1 texture one compute program fills and the next reads, held the GPU thread for 20 ms of each
   30 ms frame with the GPU idle behind it. 1 if it was copied. The hash then matches nothing: the next check that finds
   the write done loads the memory again */
static int tex_copy_pending(Surf* t) {
    const VkFmt* f = &t->f;
    VkBuffer ib;
    u64 cpu = 0, io;
    /* or a draw's or dispatch's result the renderer has pending there (buffer.c): copied from where it is, composed over
       guest memory where it covers part, and over in-place writes there from their import (vk_buf_copy). Hashed, the
       result landed first, which finished all the work recorded when it was in the submission being recorded */
    int gfx = vk_buf_pending(t->gva, t->size), uma = !gfx && vk_uma_pending(t->gva, t->size);
    if (!(uma || gfx) || t->bl || t->sparse || t->bricks || t->piecewise || t->msaa || t->is_rt ||
        f->depth || f->conv || vk_tc_converts(f) || f->bw != 1 || f->bh != 1 || !f->bpp || t->levels != 1 ||
        t->layers != 1 || t->type == VK_IMAGE_VIEW_TYPE_3D || t->pitch % f->bpp || t->pitch < t->w * f->bpp)
        return 0;
    if (gfx) {
        vk_render_end(); /* copies happen outside rendering passes */
        if (!vk_buf_copy(t->gva, t->size, &ib, &io) || io % f->bpp) return 0;
    } else {
        vk_uma_gpu_reads(1);        /* the in-place writes are copied below, not waited for */
        gmem_need(t->gva, t->size); /* anything else pending there lands first */
        vk_uma_gpu_reads(0);
        vk_render_end(); /* copies happen outside rendering passes */
        if (gmmu_run(t->gva, t->size, &cpu) != t->size || !vk_uma_copy_pending(cpu, t->size, &ib, &io) ||
            io % f->bpp)
            return 0;
    }
    VkCommandBuffer cb = vk_cmd();
    VkBufferImageCopy r = {.bufferOffset = io,
                           .bufferRowLength = t->pitch / f->bpp,
                           .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                           .imageExtent = {t->w, t->h, 1}};
    vk_all_barrier_by(VK_BAR_TEXTURE, cb); /* the writer's, in stream order */
    vk_surf_use(cb, t, VK_LAYOUT(TRANSFER_DST_OPTIMAL), VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT);
    rec_CmdCopyBufferToImage(cb, ib, t->img, VK_LAYOUT(TRANSFER_DST_OPTIMAL), 1, &r);
    t->wgen = vk_surf_gen();
    tex_drawn(t, 0);
    vk_surf_relist(t);
    t->upload_valid = 1;
    t->hash = ~t->hash;
    return 1;
}
/* the texture's memory hashed again, and loaded again when that changed: 1 if it did */
static int tex_rehash(Surf* t) {
    t->gw = gpu_mem_generation();
    if (tex_copy_pending(t)) return 1;
    /* The GPU wrote its bytes in place and that write is still pending: its content is new, so the upload is due
       whatever the bytes hash to. Loading them reads them on the CPU (mem_hash's gmem_ptr), which waits for the
       GPU to finish the write: a title's video frames are four such textures a frame, and those waits were a third
       of its frame. The upload itself reads them on the GPU (stage_bl, in place or copied), no wait.
       t->hash keeps what it had, so the first later whole check loads the texture once more before it settles */
    if (vk_uma_pending(t->gva, t->size) && !t->sparse && !t->piecewise) {
        tex_upload(t);
        return 1;
    }
    u64 hh = tex_hash(t);
    /* a sparse texture whose mapped levels changed: memory bound for the new ones, which are loaded */
    int rebound = t->sparse && tex_bind(t) != 0;
    if (hh == t->hash && t->upload_valid && !rebound) return 0;
    if (tex_upload(t)) t->hash = hh; /* an incomplete upload keeps the old hash, so the next check retries it */
    return 1;
}

/* every page under the bytes [o, o + n) of a texture with bricks has memory (the padding after a layer's levels has
   none to have) */
static int resident_has(const Surf* t, u64 o, u64 n) {
    for (u64 end = o + n, e; o < end; o = e) {
        const i64 k = resident_page(t, o, &e);
        if (k >= 0 && !vk_image_resident_has(t->img, (u32)k, 1)) return 0;
    }
    return 1;
}
int vk_tex_dma_rows(u64 tex, u32 level, u32 layer, u64 gva, u64 lo, u64 span, u32 wb, u32 bh, u32 ox, u32 oy,
                    u32 line_bytes, u32 rows, VkBuffer buf, u64 rows_at, u32 rows_pitch, Surf** hit, int max) {
    int n = 0;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    for (Surf* t = vk_surf_first(tex); t && n < max; t = vk_surf_next(t)) {
        const VkFmt* f = &t->f;
        if (t->is_rt || t->host || t->gva != tex || level >= t->levels || layer >= t->layers || !t->upload_valid || !t->bl ||
            t->bd || t->msaa || t->type == VK_IMAGE_VIEW_TYPE_3D || f->depth || f->conv || vk_tc_converts(f) ||
            !f->bpp || !f->bw || !f->bh || ox % f->bpp || line_bytes % f->bpp || rows_pitch % f->bpp ||
            (rows_at % f->bpp) || (rows_at & 3))
            continue;
        /* the level's place and blocks in that layer, as tex_patch_range finds them: the copy's surface is it */
        u64 at = (u64)layer * t->layer_size;
        u32 lbh = 0, lbd = 0;
        for (u32 l = 0; l <= level; l++) {
            const u64 lsz = bl_level_size(t->w, t->h, 1, f, t->bh, t->bd, t->tile_w, l, &lbh, &lbd);
            if (l < level) at += lsz;
        }
        if (t->gva + at != gva || lbh != bh || lbd) continue;
        const u32 lw = t->w >> level ? t->w >> level : 1, lh = t->h >> level ? t->h >> level : 1;
        u32 tw = (lw + f->bw - 1) / f->bw, th = (lh + f->bh - 1) / f->bh;
        /* the same layout: as many GOBs a row (their addresses don't depend on the height), the rows within the
           level of a texture with more of them after it */
        if (bl_level_gobs_x(tw * f->bpp, th, 1, t->bh, t->bd, t->tile_w) != ((u64)wb + 63) >> 6 || oy >= th ||
            ((t->levels > 1 || t->layers > 1) && oy + rows > th))
            continue;
        /* what an engine wrote since its last check would be lost */
        if (gpu_mem_dirty_since(t->gw, t->gva, t->size)) continue;
        u32 x = ox / f->bpp * f->bw, y = oy * f->bh, w = line_bytes / f->bpp * f->bw, h = rows * f->bh;
        if (x >= lw) continue;
        if (w > lw - x) w = lw - x;
        if (h > lh - y) h = lh - y;
        /* an image with memory only where it is bound takes the rows only where it has it: elsewhere the piece
           load binds the pages the game mapped, and loads them */
        if (lo < t->gva || (t->sparse && !vk_image_sparse_bound(t->img, layer, level, y, y + h, 0, 1, 1)) ||
            (t->bricks && !resident_has(t, lo - t->gva, span)))
            continue;
        VkBufferImageCopy r = {.bufferOffset = rows_at,
                               .bufferRowLength = rows_pitch / f->bpp * f->bw,
                               .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1},
                               .imageOffset = {(i32)x, (i32)y, 0},
                               .imageExtent = {w, h, 1}};
        if (!cb) cb = vk_cmd();
        vk_surf_use(cb, t, VK_LAYOUT(TRANSFER_DST_OPTIMAL), VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                    VK_ACCESS_2_TRANSFER_WRITE_BIT);
        rec_CmdCopyBufferToImage(cb, buf, t->img, VK_LAYOUT(TRANSFER_DST_OPTIMAL), 1, &r);
        hit[n++] = t;
    }
    return n;
}
void vk_tex_dma_seen(Surf** hit, int n) {
    for (int i = 0; i < n; i++) hit[i]->gw = gpu_mem_generation();
}

static int tex_tracked(const Surf* t);
void vk_tex_note_writeback(Surf* t) {
    /* its image is guest memory's bytes as written back. Where write tracking watches that memory, tex_check asks it
       and hashes only a texture it says the CPU wrote, which then loads anyway: no hash now, 0, which a check by its
       contents takes as changed. Hashing every write-back's texels took a tenth of the GPU thread in an Ounce game */
    /* 0, a check that takes it as changed, when the GPU's write to it is still pending too: hashing its bytes would
       read them on the CPU and wait for that write, and the load that follows reads them on the GPU (stage_bl) */
    t->hash = tex_tracked(t) || vk_uma_pending(t->gva, t->size) ? 0 : tex_hash(t);
    t->gw = gpu_mem_generation();
    t->wseen = vk_ww_now();
    t->checked = g_vk_present;
    t->stable = 0;
}

static int format_samples(VkFormat f) {
    static VkFormat ok[64], bad[64];
    static int nok, nbad;
    for (int i = 0; i < nok; i++)
        if (ok[i] == f) return 1;
    for (int i = 0; i < nbad; i++)
        if (bad[i] == f) return 0;
    VkFormatProperties p;
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &p);
    int r = (p.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
    if (r && nok < 64) ok[nok++] = f;
    if (!r && nbad < 64) {
        bad[nbad++] = f;
        WARN("vulkan: the GPU can't sample format %d (textures in it aren't drawn)\n", (int)f);
    }
    return r;
}

static int tex_can_piece(const Surf* t);
/* t's format in a log line: an ASTC footprint and the format it is held in, decoded, else Vulkan's */
static const char* tex_format_name(const Surf* t, char* s, size_t n) {
    const VkFmt* f = &t->f;
    if (f->conv == VKC_ASTC) {
        u32 bcn = vk_astc_bcn(f->vk);
        const char* held = f->vk == VK_FORMAT_BC7_UNORM_BLOCK || f->vk == VK_FORMAT_BC7_SRGB_BLOCK
                               ? "BC7"
                               : bcn ? vk_astc_bcn_name(bcn) : "RGBA8";
        snprintf(s, n, "ASTC %ux%u as %s", f->bw, f->bh, held);
    } else
        snprintf(s, n, "format %d", (int)f->vk);
    return s;
}
/* level l of t's layout: the GOBs across its rows, and the block of GOBs it is laid out in (log2 high and deep) */
static u32 level_layout(const Surf* t, u32 l, u32* lbh, u32* lbd) {
    const VkFmt* f = &t->f;
    const u32 d3 = t->type == VK_IMAGE_VIEW_TYPE_3D ? t->depth3d : 1, lw = t->w >> l ? t->w >> l : 1,
              lh = t->h >> l ? t->h >> l : 1, ld = d3 >> l ? d3 >> l : 1;
    bl_level_blocks(t->h, d3, f, t->bh, t->bd, l, lbh, lbd);
    return bl_level_gobs_x((lw + f->bw - 1) / f->bw * f->bpp, (lh + f->bh - 1) / f->bh, ld, t->bh, t->bd, t->tile_w);
}
/* t's image with memory only where it is mapped (vk_image_create_resident), when the device binds it in bricks that
   are each one range of the guest's layout: whole blocks of GOBs side by side in one row of them, as a sparse
   texture's 64 KiB tile is (nvn_tex_layout), or a stack of them is (resident_stacks). Each level before the device's
   mip tail is then rows of whole bricks, the n-th brick_bytes of a layer the device's n-th block of it (or the n-th
   share of a stack's range, resident_order), and the levels from the mip tail on the rest of the layer. tex_upload binds a brick or a mip tail where memory maps any of its bytes. An ASTC one's tile is the
   device's block where it is held as BC7 and its footprint is 4x4: 64x64 blocks of 16 bytes either way */
static int resident_image(Surf* t, const VkImageCreateInfo* ii) {
    vk_surf_before_reset(t);
    const VkFmt* f = &t->f;
    const u32 d3 = t->type == VK_IMAGE_VIEW_TYPE_3D ? t->depth3d : 1;
    VkResidentShape s;
    char name[32], in[64];
    if (!tex_can_piece(t)) return 0;
    if (!vk_resident_shape(ii, &s)) {
        if (g_vk.resident &&
            (ii->imageType == VK_IMAGE_TYPE_3D ? g_vk.feat.sparseResidencyImage3D : g_vk.feat.sparseResidencyImage2D))
            LOG_LIMIT(4,
                      "vulkan: a %ux%ux%u texture of %u levels in %s with holes in its mapping is made whole: the "
                      "device has no sparse images of format %d that size\n",
                      t->w, t->h, t->layers * d3, t->levels, tex_format_name(t, name, sizeof name), (int)f->vk);
        return 0;
    }
    const VkExtent3D g = s.block;
    const u32 across = g.width % f->bw ? 0 : g.width / f->bw * f->bpp, rows = g.height % f->bh ? 0 : g.height / f->bh;
    const u64 brick_bytes = (u64)across / 64 * (rows / 8) * g.depth * 512;
    u32 l = 0, lbh, lbd, bricks = 0;
    for (; l < s.tail_first; l++) {
        const u32 lw = t->w >> l ? t->w >> l : 1, lh = t->h >> l ? t->h >> l : 1, ld = d3 >> l ? d3 >> l : 1;
        const u32 bx = (lw + g.width - 1) / g.width, gobs = level_layout(t, l, &lbh, &lbd);
        if (!across || across % 64 || g.depth != 1u << lbd || gobs != bx * (across / 64)) break;
        if (rows != 8u << lbh && !resident_stacks(t, rows, lbh, (lh + g.height - 1) / g.height)) break;
        bricks += bx * ((lh + g.height - 1) / g.height) * ((ld + g.depth - 1) / g.depth);
    }
    if (!s.tail_first || l < s.tail_first || (t->layers > 1 && t->layer_size % brick_bytes)) {
        /* the level that isn't whole bricks, else the last one before the mip tail */
        const u32 at = l < s.tail_first || !l ? l : l - 1, lw = t->w >> at ? t->w >> at : 1,
                  gobs = level_layout(t, at, &lbh, &lbd);
        /* the device's block in the layout's terms */
        if (!across || !rows)
            snprintf(in, sizeof in, "not whole %ux%u blocks", f->bw, f->bh);
        else if (across % 64 || rows % 8)
            snprintf(in, sizeof in, "%u bytes across and %u rows high in its layout", across, rows);
        else
            snprintf(in, sizeof in, "%u GOBs across and %u high in its layout", across / 64, rows / 8);
        /* tex_create then binds it by the device's blocks under its mapped memory (tex_bind), or makes it whole,
           and says so */
        LOG_LIMIT(
            4,
            "vulkan: a %ux%ux%u texture of %u levels in %s with holes in its mapping isn't bound a tile at a time: "
            "the device binds blocks of %ux%ux%u texels, %s, its mip tail from level %u; the layout's level %u "
            "has blocks %u GOBs high and %u deep, %u GOBs a row (%u in whole blocks), its layers %llu bytes "
            "apart\n",
            t->w, t->h, t->layers * d3, t->levels, tex_format_name(t, name, sizeof name), g.width, g.height, g.depth,
            in, s.tail_first, at, 1u << lbh, 1u << lbd, gobs, (lw + g.width - 1) / g.width * (across / 64),
            (unsigned long long)t->layer_size);
        return 0;
    }
    if (!vk_image_create_resident(ii, &s, &t->img)) return 0;
    t->grain = g;
    t->brick_bytes = (u32)brick_bytes;
    t->bricks = bricks;
    t->tail_first = s.tail_first;
    t->tails = s.tails;
    t->bytes = 0;
    return 1;
}

/* a texture of w by h pixels, with the samples of the sample layout msaa (DS_MSAA_, canonical). holes: its memory has
   holes in its mapping, and it takes memory only where it is mapped where the device can: a 3D volume of one level in
   bricks (resident_image), another block-linear texture in the device's sparse blocks (tex_bind). written: a storage
   image, which vk_cache_image_create counts with the render targets (VK_OWN_WRITTEN) */
static Surf* tex_create(u64 gva, u32 w, u32 h, u32 layers, u32 d3, u32 levels, VkImageViewType type, VkFmt f, u32 fkey,
                        u32 bl, u32 bh, u32 bd, u32 tile_w, u32 pitch, u64 layer_size, u32 msaa, int holes,
                        int written) {
    /* a multisampled one is loaded by drawing its samples from the guest's layout of them, through a view of their
       raw bytes (gpu/vk/msaa.c) */
    VkFormat raw = msaa ? vk_raw_format(f.bpp) : VK_FORMAT_UNDEFINED;
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT | (msaa ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0);
    if (msaa && (f.depth || f.conv || !raw ||
                 !vk_ms_supported(raw, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 0, msaa) ||
                 !vk_ms_supported(f.vk, usage, raw != f.vk ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0, msaa))) {
        LOG_LIMIT(4, "vulkan: a %u-sample texture of format %d can't be loaded from memory (not drawn)\n",
                  ds_msaa_samples(msaa), (int)f.vk);
        return NULL;
    }
    Surf* t = calloc(1, sizeof *t);
    if (!t) return NULL;
    SNX_MEM_ALLOC_D(t, sizeof *t, "texture objects");
    t->msaa = (u8)msaa;
    t->ms_raw = msaa != 0;
    t->gva = gva;
    t->w = t->sw = w;
    t->h = t->sh = h;
    t->layers = layers;
    t->depth3d = d3;
    t->levels = levels;
    t->type = type;
    t->f = f;
    t->fkey = fkey;
    t->bl = bl;
    t->bh = bh;
    t->bd = bd;
    t->tile_w = tile_w;
    t->pitch = pitch;
    t->layer_size = layer_size;
    t->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageCreateInfo ii;
    VkViewFormats vf;
    tex_info(t, f.vk, &ii, &vf, &t->storage_capable);
    if (holes && resident_image(t, &ii)) {
        /* its pages move out of a block of device memory that is emptied (vk_tex_defrag_frame), but for an image the
           GPU writes, whose writes may come from another queue */
        if (!written) vk_image_sparse_mover(t->img, VK_MOVE_SPARSE(t));
        vk_surf_add(t);
        return t;
    }
    /* room is made for it under the budget: the caller holds only surfaces it used this present, which stay. A sparse
       one has no memory until tex_bind, which makes room for what it binds. Only where holes read as zeros
       (g_vk.resident), as they do on the console: elsewhere a texture with holes is made whole */
    /* And a texture mapped whole that the GPU only reads, with levels, of TEX_SHED_MIN or more (texture_shed): sparse
       for its levels alone, all bound, so that where the device's memory runs short its finest level goes (vk_mem_trim,
       vk_tex_coarser), a quarter of its bytes left and sampled from the next level, in place of the whole texture
       evicted and loaded again; the level comes back when there is room (vk_tex_finer). On a GPU of 2 GB a racing
       game's caches evicted 2,400 textures the last 60 presents had used every 600 presents, each loaded again at its
       next use. Not ASTC that goes RGBA8 first and BC7 between frames, whose BC7 image is another, nor ASTC held as
       BC1, BC4 or BC5, whose image another of its kind takes the place of when it loads again (kind_again) */
    /* Made under memory pressure (texture_half_res), such a texture is made so whatever texture_shed says, its finest
       level never bound: sampled at half its resolution from the start, a quarter of its bytes left. Its size stays
       the texture's, so textureSize and texelFetch read as the game's, and the level comes back as a shed one's does,
       when there is room (vk_tex_finer) */
    /* Not one with drawn targets over its memory: its texels come from them, a level at a time (tex_take_drawn), and
       memory has none of them to load a level from when it comes back. A game that blurs its frame down a chain of
       targets samples each of them through one header of five levels: made at half its resolution, the first level's
       pixels went into memory that was not there, and every pass after it read zeros */
    Surf* over;
    const int drawn = vk_rt_drawn_in(gva, gva + layer_size * layers, &over, 1) > 0;
    const int can_shed = !holes && !written && !drawn && bl && levels > 1 && type != VK_IMAGE_VIEW_TYPE_3D &&
                         g_vk.has_view_min_lod &&
                         (f.conv == VKC_NONE ||
                          (f.conv == VKC_ASTC && !(is_bc7(f.vk) && !g_vk.astc_at_load) && !vk_astc_bcn(f.vk)));
    const int half = can_shed && half_res_now();
    const int shed = can_shed && (g_settings.texture_shed || half);
    int sparse = (holes || shed) && bl && !msaa && g_vk.sparse && g_vk.resident &&
                 (type == VK_IMAGE_VIEW_TYPE_3D ? g_vk.feat.sparseResidencyImage3D : g_vk.feat.sparseResidencyImage2D);
    /* held as BC7: RGBA8 until the encoder has made its BC7 image between frames (vk_tex_later_frame). Not one with
       holes (BC7 for them whatever astc_textures says, tex_from_tic): its RGBA8 image is what took the GPU past its memory,
       and a sparse one's BC7 image from the encoder would have all its memory. It goes up as BC7 straight
       (vk_astc_upload), a sparse one only where it has memory. Nor with g_vk.astc_at_load (astc_textures=2): each
       such texture is encoded as it loads, with no RGBA8 image before it */
    if (f.conv == VKC_ASTC && is_bc7(f.vk) && !holes && !g_vk.astc_at_load) {
        t->bc7_later = 1;
        t->f.vk = later_rgba8(f.vk);
        tex_info(t, t->f.vk, &ii, &vf, &t->storage_capable);
    }
    if (sparse && (shed ? vk_image_create_sparse_min(&ii, &t->img, TEX_SHED_MIN) : vk_image_create_sparse(&ii, &t->img))) {
        t->sparse = 1;
        t->shed = (u8)shed;
        /* its blocks move out of a block of device memory that is emptied (vk_tex_defrag_frame), but for an image the
           GPU writes, whose writes may come from another queue */
        if (!written) vk_image_sparse_mover(t->img, VK_MOVE_SPARSE(t));
        if (shed) {
            VkMemoryRequirements req;
            vkGetImageMemoryRequirements(g_vk.dev, t->img, &req);
            g_shed_made++;
            g_shed_bytes += req.size;
            if (half) { /* its first bind (tex_bind) keeps the floor */
                t->lod_floor = 1;
                g_half_made++;
                g_half_bytes += vk_image_sparse_level_bytes(t->img, 1);
            }
        }
    }
    else {
        if (holes)
            LOG_LIMIT(8, "vulkan: a %ux%ux%u texture of %u levels in format %d with holes in its mapping takes memory "
                         "for all of it (%s)\n",
                      w, h, layers * d3, levels, (int)ii.format,
                      !sparse ? "no sparse residency for it here, or it is not block linear, or it is multisampled"
                              : "the device makes no such image with sparse residency, or it is under 4 MiB");
        /* the attachment usage of a texture its level's or layer's render targets can draw into
           (docs/dev/one-image.md): block linear, 2D or cube, of one sample, its format as memory holds it */
        if (g_vk.has_unified_layouts && bl && !msaa && f.conv == VKC_NONE &&
            (type == VK_IMAGE_VIEW_TYPE_2D || type == VK_IMAGE_VIEW_TYPE_2D_ARRAY || type == VK_IMAGE_VIEW_TYPE_CUBE ||
             type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) &&
            vk_format_attachable(t->f.vk, f.depth)) {
            ii.usage |= f.depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            t->att_capable = 1;
        }
        if (!vk_cache_image_create(&ii, &t->img, &t->mem, VK_OWN_TEXTURE | (written ? VK_OWN_WRITTEN : VK_OWN_MOVES),
                                   &t->bytes)) {
            SNX_MEM_FREE_D(t, "texture objects");
            free(t);
            return NULL;
        }
        /* an image the GPU writes is left where it is: its writes may come from another queue */
        t->movable = !written && t->mem;
        if (t->movable) vk_devmem_owner(t->mem, t);
    }
    vk_surf_add(t);
    return t;
}

/* a render target read through a smaller header or a feedback draw: a copy refreshed when the target is drawn to. One
   copy per size, in a list through next: one draw can hold copies of a target at two sizes (two headers, or two
   stages), so a copy isn't replaced while a draw may hold it. Copies not read for a second go; their views and image
   when the frame being recorded is done, as descriptors may still name them */
/* a scaled target (resolution= other than 1) reaches an image of the guest's size by a blit, which f's tiling has to
   take both ways */
static int can_blit(VkFormat f) {
    VkFormatProperties p = {0};
    VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &p);
    return (p.optimalTilingFeatures & need) == need;
}
/* rt's top-left sw x sh pixels, all its layers, into c at the guest's size, as a write-back would give them to guest
   memory (scale_blit: integers nearest): blitted straight where c has rt's format, else into an image of rt's format
   at the guest's size, whose bits a copy then takes as c's format. 0 when that image can't be made */
static int rt_copy_guest(Surf* rt, Surf* c, u32 sw, u32 sh) {
    /* a hosted target, read as level 0 of its own image here: given one first (docs/dev/one-image.md) */
    if (rt->host && !vk_rt_own(rt)) return 0;
    VkImageSubresourceLayers all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, rt->layers};
    VkFilter filter = rt->f.is_int ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    VkImageBlit b = {.srcSubresource = all,
                     .srcOffsets = {{0, 0, 0}, {(i32)sw, (i32)sh, 1}},
                     .dstSubresource = all,
                     .dstOffsets = {{0, 0, 0}, {(i32)c->w, (i32)c->h, 1}}};
    DevMem mid_memory = 0;
    VkImage mid = c->f.vk == rt->f.vk ? VK_NULL_HANDLE : vk_unscaled_image(rt, rt->layers, &mid_memory);
    if (c->f.vk != rt->f.vk && !mid) return 0;
    vk_render_end(); /* blits and the image's barriers happen outside rendering passes */
    VkCommandBuffer cb = vk_cmd();
    vk_surf_use(cb, rt, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), VK_PIPELINE_STAGE_2_BLIT_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT);
    vk_surf_use(cb, c, VK_LAYOUT(TRANSFER_DST_OPTIMAL),
                VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    if (!mid) {
        rec_CmdBlitImage(cb, rt->img, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), c->img,
                         VK_LAYOUT(TRANSFER_DST_OPTIMAL), 1, &b, filter);
        return 1;
    }
    VkImageCopy bits = {.srcSubresource = all, .dstSubresource = all, .extent = {c->w, c->h, 1}};
    vk_barrier(cb, mid, VK_IMAGE_ASPECT_COLOR_BIT, VK_PIPELINE_STAGE_2_NONE, 0, VK_IMAGE_LAYOUT_UNDEFINED,
               VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_LAYOUT(TRANSFER_DST_OPTIMAL));
    rec_CmdBlitImage(cb, rt->img, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), mid, VK_LAYOUT(TRANSFER_DST_OPTIMAL), 1,
                     &b, filter);
    vk_barrier(cb, mid, VK_IMAGE_ASPECT_COLOR_BIT, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
               VK_LAYOUT(TRANSFER_DST_OPTIMAL), VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
               VK_LAYOUT(TRANSFER_SRC_OPTIMAL));
    rec_CmdCopyImage(cb, mid, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), c->img, VK_LAYOUT(TRANSFER_DST_OPTIMAL), 1,
                     &bits);
    vk_defer_image(mid, mid_memory, VK_NULL_HANDLE, VK_NULL_HANDLE); /* freed once the frame is done */
    return 1;
}

u64 g_vk_rt_copy_writes;
/* the copies of targets by why they were made, since the last stats line (vk_rt_copy_log); the work being set up at
   the last copy (vk_work_id, one of its slot's numbers past it: 0 before any), which tells a copy made for the same
   draw as the one before; and the copies and the passes they ended in the present being drawn */
static struct {
    VkRtCopyCounts n;
    u64 work;
    u64 present, present_ended;
} g_copy_stats;
void vk_rt_copy_count(int why, int ended, u64 bytes, VkFormat from, VkFormat to) {
    VkRtCopyCounts* n = &g_copy_stats.n;
    const u64 work = vk_work_id() + 4; /* one past: 0 is no copy's */
    n->written[why]++;
    n->ended[why] += ended != 0;
    n->bytes[why] += bytes;
    if (g_copy_stats.work == work) {
        n->again++;
        n->again_ended += ended != 0;
    }
    g_copy_stats.work = work;
    g_copy_stats.present++;
    g_copy_stats.present_ended += ended != 0;
    if (from == to) return;
    for (u32 i = 0; i < VK_RT_COPY_PAIRS; i++)
        if (!n->pair[i].n || (n->pair[i].from == (u32)from && n->pair[i].to == (u32)to)) {
            n->pair[i].from = (u32)from;
            n->pair[i].to = (u32)to;
            n->pair[i].n++;
            return;
        }
    n->pairs_past++;
}
void vk_rt_copy_counts(VkRtCopyCounts* out) { *out = g_copy_stats.n; }
/* at each present: the most copies and pass ends one present had */
static void rt_copy_present(void) {
    VkRtCopyCounts* n = &g_copy_stats.n;
    n->presents++;
    if (g_copy_stats.present > n->most) n->most = g_copy_stats.present;
    if (g_copy_stats.present_ended > n->most_ended) n->most_ended = g_copy_stats.present_ended;
    g_copy_stats.present = g_copy_stats.present_ended = 0;
}
static const char* const g_rt_copy_why[VK_RT_COPY_N] = {[VK_RT_COPY_FORMAT] = "another format",
                                                        [VK_RT_COPY_CROP] = "a corner",
                                                        [VK_RT_COPY_FORMAT_CROP] = "a corner in another format",
                                                        [VK_RT_COPY_FEEDBACK] = "a draw sampling its target",
                                                        [VK_RT_COPY_GUEST] = "the guest's size",
                                                        [VK_RT_COPY_TAKE] = "a target taking another's pixels"};
const char* vk_rt_copy_why(int why) { return why >= 0 && why < VK_RT_COPY_N ? g_rt_copy_why[why] : "none"; }
void vk_rt_copy_log(void) {
    const char* const* why = g_rt_copy_why;
    const VkRtCopyCounts* n = &g_copy_stats.n;
    const double presents = n->presents ? (double)n->presents : 1;
    u64 all = 0;
    for (int i = 0; i < VK_RT_COPY_N; i++) all += n->written[i];
    if (all) {
        char line[768];
        int at = 0;
        for (int i = 0; i < VK_RT_COPY_N && at < (int)sizeof line; i++)
            at = snx_appendf(line, sizeof line, at, "%s %.2f for %s (%.2f ending a pass, %.0f KB)", i ? ";" : "",
                             (double)n->written[i] / presents, why[i], (double)n->ended[i] / presents,
                             (double)n->bytes[i] / 1024.0 / presents);
        LOG("vulkan: copies of render targets a present over the last %llu presents:%s. %.2f a present came after "
            "another for the same draw or dispatch (%.2f ending a pass); one present had %llu copies at most, and "
            "%llu passes ended by them\n",
            (unsigned long long)n->presents, line, (double)n->again / presents, (double)n->again_ended / presents,
            (unsigned long long)n->most, (unsigned long long)n->most_ended);
        at = 0;
        line[0] = 0;
        for (u32 i = 0; i < VK_RT_COPY_PAIRS && n->pair[i].n && at < (int)sizeof line; i++)
            at = snx_appendf(line, sizeof line, at, "%s format %u to %u %.2f", i ? "," : "", n->pair[i].from,
                             n->pair[i].to, (double)n->pair[i].n / presents);
        if (at)
            LOG("vulkan: those copies between formats, a present (Vulkan's format numbers):%s; %.2f more of other "
                "pairs\n",
                line, (double)n->pairs_past / presents);
    }
    g_copy_stats.n = (VkRtCopyCounts){0};
}
/* the bytes of c's texels, every sample and layer */
static u64 copy_bytes(const Surf* c) { return (u64)c->sw * c->sh * c->layers * c->f.bpp * (u64)vk_surf_samples(c); }
/* A copy of a target at draw_batches=2. The target's wgen counts the writes of both draw threads as they record them,
   but the GPU runs the worker's list after all of the renderer thread's half of the split (the splice at the join). So
   each draw thread has its own copies (rt_copy's crop_thread): one copy that both threads made in turn was not the
   target as the other thread's draws saw it on the GPU (flicker), and a copy each thread made again over the other's
   in each split was about 1900 copies a present in one game where its draws sample a corner of their target. The
   worker's copy holds all the writes that wgen counted when it was made, as the renderer thread's half runs before it
   on the GPU. The renderer thread's copy made in a split holds none of the worker's writes in that split, also those
   that wgen counted before it, so it is made again after that split */
static int copy_reusable(const Surf* c) {
    return !c->crop_split || (vk_share_on() && c->crop_split == vk_share_serial());
}
static void copy_made(Surf* c) {
    c->crop_made = vk_share_on() ? vk_share_serial() : 0;
    c->crop_split = vk_render_slot() ? 0 : c->crop_made;
}
/* the target's top-left w x h copied out, in the target's format, or in as: another color format of the same texel
   size, the target's bytes read as that format (a bit copy, which vkCmdCopyImage makes between such formats). The
   copy has the target's scale, or for why VK_RT_COPY_GUEST the guest's size (rt_copy_guest): then NULL when it can't
   be made. Without pixels the copy is returned as it is, the target's pixels not brought into it: for a program that
   only asks its size. With reuse, a copy made since the last point that makes draws' writes visible to texture reads
   (g_vk_texture_epoch) is returned as it is though the target was drawn to since (vk_rt_snapshot) */
static Surf* rt_copy(Surf* rt, u32 w, u32 h, const VkFmt* as, int why, int pixels, int reuse) {
    /* a hosted target, read as level 0 of its own image here: given one first (docs/dev/one-image.md) */
    if (rt->host && !vk_rt_own(rt)) return NULL;
    const int guest = why == VK_RT_COPY_GUEST;
    Surf* c = NULL;
    VkFmt f = as ? *as : rt->f;
    /* the same region of the scaled target */
    u32 sw = vk_sc(w) < rt->sw ? vk_sc(w) : rt->sw, sh = vk_sc(h) < rt->sh ? vk_sc(h) : rt->sh;
    u32 cw = guest ? w : sw, ch = guest ? h : sh;
    const u8 thread = (u8)vk_render_slot();
    for (Surf** pp = &rt->crop; *pp;) {
        Surf* x = *pp;
        if (!x->predraw && x->crop_thread == thread && x->w == w && x->h == h && x->sw == cw && x->sh == ch &&
            x->f.vk == f.vk)
            c = x;
        else if ((i32)(g_vk_present - (u32)x->last_used) > (i32)VK_RT_COPY_PRESENTS &&
                 (!vk_share_on() || x->crop_thread == thread)) {
            /* not another draw thread's in a split: its texture memo can hold the copy, and reads it with no lock.
               The table's epoch at the copy's address moves (vk_rt_copy_free), so that no memo keeps it after this */
            *pp = x->next;
            vk_rt_copy_free(x);
            continue;
        }
        pp = &x->next;
    }
    if (!c) {
        c = calloc(1, sizeof *c);
        if (!c) return guest ? NULL : rt;
        SNX_MEM_ALLOC_D(c, sizeof *c, "render targets"); /* crop: surf_free reports the matching free */
        c->gva = rt->gva;
        c->w = w;
        c->h = h;
        c->sw = cw;
        c->sh = ch;
        c->layers = rt->layers;
        c->levels = c->depth3d = 1;
        c->f = f;
        c->fkey = rt->fkey;
        c->type = rt->type;
        c->is_rt = 1;       /* sampled like one; not in the table, so never found as one */
        c->crop_thread = thread;
        c->copy_why = (u8)why;
        c->msaa = rt->msaa; /* a multisampled target's copy has its samples, which a copy takes as they are */
        c->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (c->msaa &&
            !vk_ms_supported(f.vk, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0, c->msaa)) {
            SNX_MEM_FREE_D(c, "render targets"); /* surf_create_ and tex_create free these on their error paths too */
            free(c);
            return guest ? NULL : rt;
        }
        VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                .imageType = VK_IMAGE_TYPE_2D,
                                .format = f.vk,
                                .extent = {c->sw, c->sh, 1},
                                .mipLevels = 1,
                                .arrayLayers = rt->layers,
                                .samples = vk_surf_samples(c),
                                .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
        VkViewFormats vf;
        vk_view_formats(&ii, &vf, VK_FORMAT_UNDEFINED);
        /* its pixels, which draws sample and guest memory may not have: above textures in priority (ledger.c), but
           not a target's for the out-of-memory gate and the reserve (vk_cache_image_create). rt was used now: it stays */
        if (!vk_cache_image_create(&ii, &c->img, &c->mem, VK_OWN_IMAGE_OTHER, &c->bytes)) {
            SNX_MEM_FREE_D(c, "render targets"); /* surf_create_ and tex_create free these on their error paths too */
            free(c);
            return guest ? NULL : rt;
        }
        c->crop_gen = ~0u;
        c->next = rt->crop;
        rt->crop = c;
        if (w != rt->w || h != rt->h)
            LOG_LIMIT(10, "vulkan: %ux%u texture reads the %ux%u render target at %llx: only that region is used\n", w,
                      h, rt->w, rt->h, (unsigned long long)rt->gva);
    }
    c->last_used = g_vk_present;
    if (!pixels) return c;
    if (guest && (c->crop_gen != rt->wgen || !copy_reusable(c))) {
        const int open = vk_render_begun();
        vk_stamp_runtime_begin(); /* the runtime's own work, as the copy below */
        const int copied = rt_copy_guest(rt, c, sw, sh);
        vk_stamp_runtime_end();
        if (!copied) return NULL; /* asked for again at its next use */
        c->crop_gen = rt->wgen;
        copy_made(c);
        g_vk_rt_copy_writes++;
        vk_rt_copy_count(why, open && !vk_render_begun(), copy_bytes(c), rt->f.vk, f.vk);
    }
    u64 epoch = atomic_load_explicit(&g_vk_texture_epoch, memory_order_relaxed);
    /* a copy is reused while the target's writes since it are the ones of draws that sampled it (vk_rt_copy_drawn) */
    if (!copy_reusable(c) ||
        (c->crop_gen != rt->wgen && !(reuse && c->fb_gen == rt->wgen && c->crop_gen != ~0u && c->crop_epoch == epoch))) {
        const int open = vk_render_begun();
        /* the console's GPU reads the target's corner, or its bytes as another format, where they are: the copy is
           the runtime's own work, left out of the reports' spans (stamp.c). 0.34 ms of the 13.7 ms a present a racing
           game's GPU timer read in its race */
        vk_stamp_runtime_begin();
        VkCommandBuffer cb = vk_cmd();
        VkImageCopy r[2];
        vk_surf_use(cb, rt, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), VK_PIPELINE_STAGE_2_COPY_BIT,
                    VK_ACCESS_2_TRANSFER_READ_BIT);
        vk_surf_use(cb, c, VK_LAYOUT(TRANSFER_DST_OPTIMAL), VK_PIPELINE_STAGE_2_COPY_BIT,
                    VK_ACCESS_2_TRANSFER_WRITE_BIT);
        /* VkImageCopy takes one aspect per region: depth and stencil are two (a view samples one of them) */
        VkImageAspectFlags a = rt->f.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        memset(r, 0, sizeof r);
        r[0].srcSubresource.aspectMask = a;
        r[0].srcSubresource.layerCount = rt->layers;
        r[0].dstSubresource.aspectMask = a;
        r[0].dstSubresource.layerCount = rt->layers;
        r[0].extent.width = c->sw;
        r[0].extent.height = c->sh;
        r[0].extent.depth = 1;
        r[1] = r[0];
        r[1].srcSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        r[1].dstSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        rec_CmdCopyImage(cb, rt->img, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), c->img,
                         VK_LAYOUT(TRANSFER_DST_OPTIMAL), rt->f.stencil ? 2 : 1, r);
        vk_stamp_runtime_end();
        c->crop_gen = rt->wgen;
        c->crop_epoch = epoch;
        c->fb_gen = rt->wgen;
        copy_made(c);
        g_vk_rt_copy_writes++;
        vk_rt_copy_count(why, open && !vk_render_begun(), copy_bytes(c), rt->f.vk, f.vk);
    }
    return c;
}
/* A texture that reads part of a target (a frame's corner of it, or rows a few pixels narrower than its aligned
   width), or its bytes in another format. The copy is made again only after a texture barrier, as vk_rt_snapshot's:
   one game's full-screen pass read its 800x448 target as 792x448 through each of its draws to it, and the copy before
   each draw (210 a frame) took about 10 ms of the GPU. Its GPU timer then held its render size down there */
static Surf* copy_read(Surf* rt, Surf* c);
static Surf* rt_crop(Surf* rt, u32 w, u32 h, const VkFmt* as) {
    const int why = !as ? VK_RT_COPY_CROP : w == rt->w && h == rt->h ? VK_RT_COPY_FORMAT : VK_RT_COPY_FORMAT_CROP;
    Surf* c = rt_copy(rt, w, h, as, why, 1, 1);
    if (c && c != rt) c->corner = (u8)(why + 1);
    return copy_read(rt, c);
}
/* A draw reads a corner of a target that a pass before it drew. Its copy (rt_crop) is made at the draw, in its pass,
   which the copy ends: in one game's world, 8 times a present the same pass then began again. Made here, at the
   start of the pass after the one that drew the target, the copy is the target's pixels as the draw would copy them
   while no pass draws the target between, and the draw finds it made (crop_gen). A copy that a texture read in this
   present or the one before is made: one that no draw reads costs the copy alone, which is a few KB */
void vk_rt_corners_refresh(Surf* rt) {
    if (!rt || rt->host || vk_surf_layout(rt) == VK_IMAGE_LAYOUT_UNDEFINED) return;
    struct {
        u32 w, h;
        int why;
        VkFmt f;
        u64 used;
    } want[4];
    u32 n = 0;
    for (const Surf* c = rt->crop; c && n < 4; c = c->next)
        if (c->corner && c->crop_gen != rt->wgen && (i32)(g_vk_present - (u32)c->last_used) <= 1)
            want[n++] = (typeof(want[0])){c->w, c->h, c->corner - 1, c->f, c->last_used};
    if (!n) return;
    /* the draw that begins the pass can have written a descriptor of rt in the layout it is in now (sampled), and the
       copies move it to a transfer layout: rt goes back to it, as the descriptor names it */
    const VkImageLayout was = vk_surf_layout(rt);
    const VkPipelineStageFlags2 stage = rt->stage;
    const VkAccessFlags2 access = rt->access;
    /* rt_copy finds each copy again, and frees the ones unused too long: the list may change under a walk */
    for (u32 i = 0; i < n; i++) {
        const int as = want[i].why != VK_RT_COPY_CROP;
        Surf* c = rt_copy(rt, want[i].w, want[i].h, as ? &want[i].f : NULL, want[i].why, 1, 1);
        /* a refresh is no read: a copy that no draw reads ages out as before (rt_copy's 60 presents) */
        if (c && c != rt) c->last_used = want[i].used;
    }
    if (vk_surf_layout(rt) != was && (was == VK_LAYOUT(SHADER_READ_ONLY_OPTIMAL) || was == VK_IMAGE_LAYOUT_GENERAL))
        vk_surf_use(vk_cmd(), rt, was, stage, access);
}
int vk_tex_is_copy_of(const Surf* t, const Surf* rt) {
    for (const Surf* x = rt->crop; x; x = x->next)
        if (x == t) return 1;
    return 0;
}
/* Whether a texture of format f reads the B, G, R, A target format t (format.c's Cbgra) as its R, G, B, A twin: the
   same bytes, red and blue in each other's places. The copy in f's format (rt_copy's CmdCopyImage, texels as they are)
   holds byte 0 as red, and the target's own view gives byte 0 as blue, to which tex_map (render.c) sends the
   header's red on a B, G, R, A surface: the target sampled itself reads the copy's texels. One battle copied three
   1024x576 targets a frame for this, and missed the texture memo some 850 times a frame (it keeps no copy) */
static int rb_twins(const VkFmt* f, const VkFmt* t) {
    VkFormat a = vk_srgb_as(f->vk, 0), b = vk_srgb_as(t->vk, 0);
    return t->bgra && !f->bgra &&
           ((b == VK_FORMAT_B8G8R8A8_UNORM && a == VK_FORMAT_R8G8B8A8_UNORM) ||
            (b == VK_FORMAT_A2R10G10B10_UNORM_PACK32 && a == VK_FORMAT_A2B10G10R10_UNORM_PACK32));
}
/* A scaled color target for a program whose texels are the guest's (a compute program, whose fetches, size queries
   and stored images count them, or a stage before the fragment's): its top-left w x h at the guest's size, in as when
   not NULL. NULL for a multisampled or depth target, a format that can't be blitted or a copy that found no memory,
   said once: the caller takes the scaled image */
static Surf* rt_guest(Surf* rt, u32 w, u32 h, const VkFmt* as) {
    Surf* c = rt->msaa || rt->f.depth || !can_blit(rt->f.vk) ? NULL : rt_copy(rt, w, h, as, VK_RT_COPY_GUEST, 1, 0);
    if (!c)
        LOG_LIMIT(1,
                  "vulkan: a compute, vertex, tessellation, geometry or mesh program reads the %ux%u render target at "
                  "%llx (format %d, depth %d, %u samples) and no copy of the guest's size could be made of it: the "
                  "program is given its %ux%u image, whose pixels its fetches count\n",
                  rt->w, rt->h, (unsigned long long)rt->gva, (int)rt->f.vk, rt->f.depth, ds_msaa_samples(rt->msaa),
                  rt->sw, rt->sh);
    return c;
}

/* A draw that samples a target it renders to, where the feedback loop can't take it (render.c's stage_set_), reads a
   copy of the target, and so does one that reads a corner of a target (rt_crop). The console's texture caches hold
   what they read until a texture barrier, so a draw there may or may not see the draws before it without one, and
   NVN asks the game for the barrier when it needs them. So a copy is made again only after a texture barrier, a
   submission's end or wait, or a present (g_vk_texture_epoch), not after each draw that sampled it and wrote the
   target: one game's 50 such draws a frame took 5.8 ms of its 9.6 ms on the GPU with a copy before each, 92 % of
   them with no texture barrier since the copy before.
   A draw that sampled none of it is another matter: what it wrote is in memory, and texels the caches never held
   read as they are there. One game draws its ground and then, in the same pass with no barrier, grass that samples
   the target under it: the copy made for a feedback draw earlier in the pass showed a stale, stretched ground
   through the grass, which stayed put on the screen as the camera moved. Its lighting read the corners of targets
   drawn since their copies were made, and parts of the frame took the lighting of earlier frames in rectangles. So
   a copy is made again when a draw that sampled none of it wrote the target since */
_Thread_local u64 g_vk_drawing; /* each thread's draw (draw_batches=2) */
/* the copy c of rt that the draw being recorded samples (copy_read) */
static Surf* copy_read(Surf* rt, Surf* c) {
    if (c && c != rt && g_vk_drawing) {
        rt->fb_snap[vk_render_slot()] = c;
        rt->fb_draw[vk_render_slot()] = g_vk_drawing;
    }
    return c;
}
Surf* vk_rt_snapshot(Surf* rt, int pixels) {
    if (!rt || vk_surf_layout(rt) == VK_IMAGE_LAYOUT_UNDEFINED) return rt;
    return copy_read(rt, rt_copy(rt, rt->w, rt->h, NULL, VK_RT_COPY_FEEDBACK, pixels, 1));
}
/* every write of the draw that sampled it (a color attachment, then its programmable blend): a write outside any draw
   (a clear: g_vk_drawing 0), or another draw's, is not. In a split (draw_batches=2), a draw's write is also not a
   change for the other draw thread's copies that it made in that split and that were up to date: on the GPU the
   renderer thread's half runs before all of the worker's list, so the renderer thread's draws never see the worker's
   writes of the split, and the worker's copy already holds the renderer thread's writes. Without this, each thread's
   draws over a target made the other thread's copy of it again at its next draw. slot: the draw thread that wrote
   (vk_render_slot), also where the renderer thread applies the worker's journal at the join (render.c jn_apply) */
void vk_rt_copy_drawn_by(Surf* rt, u64 draw, u32 slot) {
    Surf* const snap = rt->fb_snap[slot];
    if (snap && rt->fb_draw[slot] && rt->fb_draw[slot] == draw) snap->fb_gen = rt->wgen;
    if (!draw || !vk_share_on()) return;
    const u32 split = vk_share_serial();
    for (Surf* x = rt->crop; x; x = x->next)
        if (!x->predraw && x->crop_thread != slot && x->crop_made == split && x->fb_gen == rt->wgen_prev)
            x->fb_gen = rt->wgen;
}
void vk_rt_copy_drawn(Surf* rt) { vk_rt_copy_drawn_by(rt, g_vk_drawing, vk_render_slot()); }

/* The save attachment of a feedback draw that the renderer draws two times (render.c predraw_run): an image of the
   format and size of the 2D color target rt, which the first draw writes with the values of rt from before the
   draw, and which the second draw samples in place of rt. It is an attachment of the pass, in the feedback-loop
   layout. set 0 or 1: the renderer uses two in turn where the pass has room. Kept in rt's list of copies, so it goes
   with rt or after 60 presents unused. NULL when it can't be made */
Surf* vk_rt_save(Surf* rt, u32 set) {
    if (!rt || rt->f.depth || rt->msaa || rt->layers != 1 || rt->depth3d > 1 || !g_vk.has_feedback) return NULL;
    Surf* c = NULL;
    for (Surf* x = rt->crop; x && !c; x = x->next)
        if (x->predraw == set + 1 && x->sw == rt->sw && x->sh == rt->sh && x->f.vk == rt->f.vk) c = x;
    if (!c) {
        c = calloc(1, sizeof *c);
        if (!c) return NULL;
        SNX_MEM_ALLOC_D(c, sizeof *c, "render targets"); /* saved target: surf_free reports the matching free */
        c->gva = rt->gva;
        c->w = rt->w;
        c->h = rt->h;
        c->sw = rt->sw;
        c->sh = rt->sh;
        c->layers = c->levels = c->depth3d = 1;
        c->f = rt->f;
        c->fkey = rt->fkey;
        c->type = VK_IMAGE_VIEW_TYPE_2D;
        c->is_rt = 1; /* sampled like one; not in the table, so never found as one */
        c->predraw = (u8)(set + 1);
        c->copy_why = VK_RT_COPY_FEEDBACK;
        c->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                  VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;
        VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                .imageType = VK_IMAGE_TYPE_2D,
                                .format = rt->f.vk,
                                .extent = {c->sw, c->sh, 1},
                                .mipLevels = 1,
                                .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = usage,
                                .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
        VkViewFormats vf;
        vk_view_formats(&ii, &vf, VK_FORMAT_UNDEFINED);
        if (!vk_cache_image_create(&ii, &c->img, &c->mem, VK_OWN_IMAGE_OTHER, &c->bytes)) { /* as rt_copy's */
            SNX_MEM_FREE_D(c, "render targets"); /* surf_create_ and tex_create free these on their error paths too */
            free(c);
            return NULL;
        }
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                    .image = c->img,
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                    .format = rt->f.vk,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        if (!VK_OK(vk_image_view_create(g_vk.dev, &vi, NULL, &c->att))) {
            vk_defer_image(c->img, c->mem, VK_NULL_HANDLE, VK_NULL_HANDLE);
            vk_defer_bytes(c->bytes);
            SNX_MEM_FREE_D(c, "render targets"); /* surf_create_ and tex_create free these on their error paths too */
            free(c);
            return NULL;
        }
        c->crop_gen = ~0u;
        c->next = rt->crop;
        rt->crop = c;
    }
    c->last_used = g_vk_present;
    return c;
}

/* texture header type -> what the image is created as */
static VkImageViewType tic_view_type(u32 type, u32 d) {
    switch (type) {
        case 2: return VK_IMAGE_VIEW_TYPE_3D;
        case 3: return VK_IMAGE_VIEW_TYPE_CUBE;
        case 8: return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
        case 4:
        case 5: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        case 1:
        case 7: return d > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    }
    return VK_IMAGE_VIEW_TYPE_2D; /* 1D textures are 2D images one texel high */
}

/* ---- textures loaded a piece at a time

   A virtual pool's texture is mapped a 64 KiB tile at a time, a few of its thousands of tiles (one game's light volumes
   are 477 MB with 384 KiB mapped). Loaded whole, such a texture had all its bytes hashed and staged, holes and all, when
   it was made and again whenever a tile was mapped. Instead its image is cleared, then the blocks its mapped runs lie
   in are loaded, and later only the blocks of the pages the GPU's records (a mapping, an engine's write) and write
   tracking (the CPU's) name. A texture loaded whole takes its changes the same way while write tracking answers for
   its memory: a write of a page of an 8192x8192 texture loads the blocks of that page, not its 256 MiB. A run of
   blocks of one row of blocks is the layout of a surface that row high and that run wide, which the GPU deswizzles
   into its place in the image */
#define TEX_PIECES 256
/* bytes of a texture to load, in order, those that meet joined. Past TEX_PIECES of them the two closest are joined
   over the bytes between them, which loads more than changed and never less */
typedef struct {
    struct {
        u64 at, n;
    } piece[TEX_PIECES + 1]; /* the one added before two are joined */
    u32 count;
    int all; /* the whole texture */
} TexPieces;
static void pieces_add(TexPieces* p, u64 at, u64 n) {
    u32 i = p->count, j;
    if (!n || p->all) return;
    while (i && p->piece[i - 1].at > at) i--;
    if (i && p->piece[i - 1].at + p->piece[i - 1].n >= at) { /* the one before reaches it */
        i--;
        n = at + n - p->piece[i].at;
        at = p->piece[i].at;
        if (p->piece[i].n > n) n = p->piece[i].n;
    } else {
        memmove(p->piece + i + 1, p->piece + i, (p->count - i) * sizeof *p->piece);
        p->count++;
    }
    for (j = i + 1; j < p->count && p->piece[j].at <= at + n; j++) /* the ones after it reaches */
        if (p->piece[j].at + p->piece[j].n > at + n) n = p->piece[j].at + p->piece[j].n - at;
    p->piece[i].at = at, p->piece[i].n = n;
    memmove(p->piece + i + 1, p->piece + j, (p->count - j) * sizeof *p->piece);
    p->count -= j - i - 1;
    if (p->count > TEX_PIECES) { /* the two with the fewest bytes between them */
        u32 k = 0;
        for (j = 1; j + 1 < p->count; j++)
            if (p->piece[j + 1].at - p->piece[j].at - p->piece[j].n <
                p->piece[k + 1].at - p->piece[k].at - p->piece[k].n)
                k = j;
        p->piece[k].n = p->piece[k + 1].at + p->piece[k + 1].n - p->piece[k].at;
        memmove(p->piece + k + 1, p->piece + k + 2, (p->count - k - 2) * sizeof *p->piece);
        p->count--;
    }
}

/* page k of a texture with memory only where it is mapped (resident_page), all of it, in each layer it has bytes in */
static void resident_page_add(const Surf* t, u32 k, TexPieces* p) {
    if (k < t->layers * t->bricks) {
        pieces_add(p, (u64)(k / t->bricks) * t->layer_size + (u64)(k % t->bricks) * t->brick_bytes, t->brick_bytes);
        return;
    }
    for (u32 layer = 0; layer < t->layers; layer++)
        if (t->tails == 1 || k - t->layers * t->bricks == layer)
            pieces_add(p, layer * t->layer_size + resident_bricks_end(t),
                       resident_levels_end(t) - resident_bricks_end(t));
}

/* a texture's memory where it isn't one host run, over the runs the GPU's page table maps of it (gmmu_pieces, which
   clips them to it): first the bytes they cover, then what vk_written_since says of them, -1 once a run can't tell.
   With p, the runs (counting) or their pages written since (asking) go in it */
typedef struct {
    u64 mapped, gva, off; /* off: the texture's byte where the run being asked starts */
    u32 since;
    int ask, written;
    TexPieces* p;
} TexRuns;
static void tex_written_piece(void* ctx, u64 at, u64 n) {
    TexRuns* r = ctx;
    pieces_add(r->p, r->off + at, n);
}
static void tex_run(void* ctx, u64 gva, u64 cpu, u64 n) {
    TexRuns* r = ctx;
    if (!r->ask) {
        r->mapped += n;
        if (r->p) pieces_add(r->p, gva - r->gva, n);
        return;
    }
    if (r->written < 0) return;
    int w = vk_written_since(GP(cpu), n, r->since);
    r->written = w < 0 ? -1 : r->written | w;
    r->off = gva - r->gva;
    if (w > 0 && r->p) vk_written_runs(GP(cpu), n, r->since, tex_written_piece, r);
}
/* vk_written_since for the texture's memory: its one host run, or each run the GPU's page table maps of it, with holes
   in its mapping (a virtual pool's, mapped a 64 KiB tile at a time, whose tiles the CPU writes in place) or without
   (several pieces of guest memory): the runs' answers are as good as one run's, and save hashing it. -1 where write
   tracking is off. With p, the pages written go in it */
static int tex_written_since(const Surf* t, u64 gva, TexPieces* p) {
    u8* host = gmem_host(gva, t->size);
    TexRuns r = {0, gva, 0, t->wseen, 1, 0, p};
    if (host) {
        int w = vk_written_since(host, t->size, t->wseen);
        if (w > 0 && p) vk_written_runs(host, t->size, t->wseen, tex_written_piece, &r);
        return w;
    }
    gmmu_pieces(gva, t->size, tex_run, &r);
    return r.written;
}
/* whether write tracking watches t's memory, so a check can ask it rather than hash the texels */
static int tex_tracked(const Surf* t) { return tex_written_since(t, t->gva, NULL) >= 0; }
static void tex_dirty_piece(void* ctx, u64 at, u64 n) {
    TexRuns* r = ctx;
    r->mapped += n;
    pieces_add(r->p, at - r->gva, n);
}
/* loaded a piece at a time: one sample, in a format the GPU takes as it is, block linear with texels or blocks whole
   in a GOB's 64-byte rows, or pitch linear with texels or blocks of 1 to 16 bytes, a power of two (a row staged
   anywhere in staging is where a copy can read it). Or ASTC, decoded (and encoded as BC7) a run of blocks at a time
   (level_patch_astc): block linear and 2D, as a volume's ASTC levels are decoded whole. Not a sparse one, whose blocks
   are bound and loaded where they are mapped (tex_bind) */
static int tex_can_piece(const Surf* t) {
    const VkFmt* f = &t->f;
    if (f->conv == VKC_ASTC) return t->bl && !t->msaa && !t->sparse && t->type != VK_IMAGE_VIEW_TYPE_3D;
    return !t->msaa && !t->sparse && f->conv == VKC_NONE && !vk_tc_converts(f) && !f->depth && f->bpp &&
           (t->bl ? 64 % f->bpp == 0 : 16 % f->bpp == 0);
}
/* loaded again a piece at a time where its pages change (tex_check_pieces): what tex_can_piece takes, and a block
   linear depth texture its guest bytes hold as they are, with no stencil. Its pieces go through the scratch buffer
   (up_move), at offsets of 16 bytes, which a copy into a depth aspect needs (a multiple of 4). It is loaded whole when
   it is made, and is never piecewise or resident, which clear and bind color aspects alone (tex_zero, the bricks).
   One game's 3072x3072 D16 shadow array of 3 layers (54 MB) shares its first pages with a 128 KB storage image that a
   compute program writes every frame: each publish of that image loaded all 54 MB again, hashed on the CPU and staged,
   8 to 9 ms each time, 14 times a second */
static int tex_patchable(const Surf* t) {
    const VkFmt* f = &t->f;
    if (!f->depth) return tex_can_piece(t);
    return t->bl && !t->msaa && !t->sparse && !t->bricks && f->conv == VKC_NONE && !vk_tc_converts(f) && !f->stencil &&
           f->bpp && 64 % f->bpp == 0;
}

/* the blocks of one level of one layer (lsz bytes at gva) that its bytes [a, b) lie in, loaded a run of blocks of one
   row of blocks at a time */
static int level_patch_bl(Upload* u, const UpLevel* lv, u64 gva, u64 lsz, u32 lbh, u32 lbd, u64 a, u64 b) {
    const VkFmt* f = &u->t->f;
    u32 gobs_x = lv->gobs_x, align = bl_lin_align(f->bpp); /* a sparse texture's rows of whole tiles: padded */
    u64 block = 512ull << (lbh + lbd), rows_blocks = ((((u64)lv->th + 7) >> 3) + (1u << lbh) - 1) >> lbh;
    u64 k = a / block, end = (b + block - 1) / block;
    if (end > lsz / block) end = lsz / block;
    while (k < end) {
        u64 row = k / gobs_x, e = (row + 1) * gobs_x < end ? (row + 1) * gobs_x : end;
        u32 x0 = (u32)(k % gobs_x), y = (u32)(row % rows_blocks) << (3 + lbh), z = (u32)(row / rows_blocks) << lbd;
        if (y < lv->th && z < lv->ld && x0 * 64 < lv->rowb) { /* else the layout's padding past the level's texels */
            u32 rowb = lv->rowb - x0 * 64 < (e - k) * 64 ? lv->rowb - x0 * 64 : (u32)(e - k) * 64;
            VkBlMove m = {rowb,
                          8u << lbh,
                          lbh,
                          lbd,
                          0,
                          lv->th - y < 8u << lbh ? lv->th - y : 8u << lbh,
                          0,
                          lv->ld - z < 1u << lbd ? lv->ld - z : 1u << lbd,
                          (rowb + align - 1) / align * align};
            UpLevel run = *lv;
            VkBlSrc staged;
            run.x = x0 * (64 / f->bpp) * f->bw;
            run.cols = rowb / f->bpp * f->bw;
            if (!stage_bl(&m, gva + k * block, lsz - k * block, &staged) || !up_move(u, &run, &m, &staged, z, y))
                return 0;
            atomic_fetch_add_explicit(&g_tex_upload_bytes, (e - k) * block, memory_order_relaxed);
        }
        k = e;
    }
    return 1;
}
/* rows r0 to r1 of a layer of a pitch linear texture (of texels, or of blocks; its slices' rows after one another),
   bytes x0 to x1 of each */
typedef struct {
    u32 layer, x0, x1;
    u64 r0, r1;
} PitchRect;
/* bytes [a, b) of a layer of a pitch linear texture as its rows: of one row, the texels or blocks they cover; of rows
   they run across, all of each row. 0 when they are none of its texels (a row's pitch past them, or past its rows) */
static int pitch_rect(const Surf* t, u32 layer, u64 a, u64 b, PitchRect* r) {
    const VkFmt* f = &t->f;
    u32 gp = t->pitch, rowb = (t->w + f->bw - 1) / f->bw * f->bpp;
    u64 rows = (u64)((t->h + f->bh - 1) / f->bh) * (t->type == VK_IMAGE_VIEW_TYPE_3D ? t->depth3d : 1);
    if (b > rows * gp) b = rows * gp;
    if (a >= b) return 0;
    r->layer = layer;
    r->r0 = a / gp;
    r->r1 = (b - 1) / gp + 1;
    r->x0 = 0;
    r->x1 = rowb;
    if (r->r1 - r->r0 == 1) {
        r->x0 = (u32)(a % gp) / f->bpp * f->bpp;
        r->x1 = ((u32)((b - 1) % gp) / f->bpp + 1) * f->bpp;
        if (r->x0 >= rowb) return 0;
        if (r->x1 > rowb) r->x1 = rowb;
    }
    return 1;
}
/* r loaded again: its rows staged as they are when they are whole (pitch and all), else their bytes a row at a time,
   in strips of a slice that staging takes */
static int pitch_patch(Upload* u, const PitchRect* r) {
    const Surf* t = u->t;
    const VkFmt* f = &t->f;
    u32 gp = t->pitch, th = (t->h + f->bh - 1) / f->bh, rowb = (t->w + f->bw - 1) / f->bw * f->bpp, w = r->x1 - r->x0;
    u32 d3 = t->type == VK_IMAGE_VIEW_TYPE_3D ? t->depth3d : 1;
    int as_is = r->x0 == 0 && w == rowb && gp % f->bpp == 0;
    u32 in_pitch = as_is ? gp : w;
    u64 band = g_vk.alloc_cap < TEX_BAND ? g_vk.alloc_cap : TEX_BAND, lsz = (u64)gp * th * d3;
    u64 gva = t->gva + (u64)r->layer * t->layer_size;
    UpLevel lv = {0, r->layer, t->w, t->h, d3, rowb, th, 0};
    lv.x = r->x0 / f->bpp * f->bw;
    lv.cols = w / f->bpp * f->bw;
    for (u64 row = r->r0; row < r->r1;) {
        u32 z = (u32)(row / th), y = (u32)(row % th);
        u64 n = r->r1 - row < th - y ? r->r1 - row : th - y, first = row * gp + r->x0;
        if (n * in_pitch > band) n = band / in_pitch ? band / in_pitch : 1;
        VkBuffer staged;
        u64 at;
        const u64 size = n * in_pitch, have = first + size <= lsz ? size : lsz - first;
        /* the rows are one range of guest memory: read in a region where one holds them */
        const int in_place =
            as_is && have == size && vk_guest_in_place(gva + first, size, rows_align(f, 0), &staged, &at);
        u8* p = in_place
                    ? NULL
                    : vk_stage_guest_input(gva + first, (n - 1) * gp + (as_is ? gp : w), n * in_pitch, &staged, &at);
        if (!in_place && !p) return 0;
        if (p && as_is) {
            vk_guest_read(gva + first, have, p, staged, at);
            memset(p + have, 0, size - have);
        } else if (p)
            for (u64 k = 0; k < n; k++) vk_guest_read(gva + first + k * gp, w, p + k * w, staged, at + k * w);
        if (!up_reserve(u, 0) || !up_rows(u, &lv, staged, at, in_pitch, z, 1, y, (u32)n)) return 0;
        atomic_fetch_add_explicit(&g_tex_upload_bytes, n * w, memory_order_relaxed);
        row += n;
    }
    return 1;
}
/* a pitch linear texture's pieces p loaded again, as the rows they lie in (pitch_rect): rows after one another, or
   the same rows, that cover the same texels go as one, so a region of a big texture's rows written a page a row is
   one copy, and rows two pieces share (pages that cut rows) load once */
static int tex_patch_pitch(Upload* u, const TexPieces* p) {
    const Surf* t = u->t;
    PitchRect run = {0}, next;
    int have = 0;
    for (u32 i = 0; i < p->count; i++)
        for (u64 a = p->piece[i].at, b = a + p->piece[i].n; a < b;) {
            u32 layer = (u32)(a / t->layer_size);
            u64 lo = (u64)layer * t->layer_size, hi = lo + t->layer_size;
            if (layer >= t->layers) break;
            if (pitch_rect(t, layer, a - lo, (b < hi ? b : hi) - lo, &next)) {
                if (have && run.layer == next.layer && run.x0 == next.x0 && run.x1 == next.x1 && next.r0 <= run.r1) {
                    if (next.r1 > run.r1) run.r1 = next.r1;
                } else {
                    if (have && !pitch_patch(u, &run)) return 0;
                    run = next;
                    have = 1;
                }
            }
            a = hi;
        }
    return !have || pitch_patch(u, &run);
}
/* the ASTC blocks of one level of one layer (lsz bytes at gva) that its bytes [a, b) lie in, decoded again a run of
   blocks of one row of blocks at a time, as level_patch_bl loads them: the layout of a surface that row high and that
   run wide, which astc_rows deswizzles. A run starts on a GOB, 4 ASTC blocks across, and is 8 << lbh block rows high
   (or ends at the level's edge), so it holds whole the 4x4 blocks a texture held as BC7 (astc_textures=0) encodes from its
   texels, whatever the footprint: 4 and 8 blocks are whole multiples of lcm(4, bw) / bw and lcm(4, bh) / bh, which
   are 1, 2 or 4. Each BC7 block then takes the texels it takes in the whole level's upload, its neighbours' too */
static int level_patch_astc(Upload* u, const UpLevel* lv, u64 gva, u64 lsz, u32 lbh, u32 lbd, u64 a, u64 b) {
    Surf* t = u->t;
    const VkFmt* f = &t->f;
    u32 gobs_x = lv->gobs_x;
    u64 block = 512ull << (lbh + lbd), rows_blocks = ((((u64)lv->th + 7) >> 3) + (1u << lbh) - 1) >> lbh;
    u64 k = a / block, end = (b + block - 1) / block;
    if (end > lsz / block) end = lsz / block;
    while (k < end) {
        u64 row = k / gobs_x, e = (row + 1) * gobs_x < end ? (row + 1) * gobs_x : end;
        u32 x0 = (u32)(k % gobs_x), y = (u32)(row % rows_blocks) << (3 + lbh), z = (u32)(row / rows_blocks) << lbd;
        if (y < lv->th && z < lv->ld && x0 * 64 < lv->rowb) { /* else the layout's padding past the level's blocks */
            u32 rowb = lv->rowb - x0 * 64 < (e - k) * 64 ? lv->rowb - x0 * 64 : (u32)(e - k) * 64;
            u32 tx = x0 * 4 * f->bw, ty = y * f->bh, rows = lv->th - y < 8u << lbh ? lv->th - y : 8u << lbh;
            u32 w = rowb / 16 * f->bw, h = rows * f->bh;
            LevelSource ls = {t, gva + k * block, lsz - k * block, rowb, 8u << lbh, lbh, lbd, 0};
            if (w > lv->lw - tx) w = lv->lw - tx;
            if (h > lv->lh - ty) h = lv->lh - ty;
            if (!up_flush(u) || !vk_astc_upload(u->cb, t, tx, ty, w, h, 1, lv->level, lv->layer, astc_rows, &ls, NULL))
                return 0;
            u->scratch = VK_NULL_HANDLE; /* astc_rows may have grown the scratch buffer: asked for again */
            u->cap = 0;
            atomic_fetch_add_explicit(&g_tex_upload_bytes, (e - k) * block, memory_order_relaxed);
        }
        k = e;
    }
    return 1;
}
/* bytes [a, b) of the texture loaded again: the blocks of each level of each layer they lie in */
static int tex_patch_range(Upload* u, u64 a, u64 b) {
    Surf* t = u->t;
    const VkFmt* f = &t->f;
    u32 d3 = t->type == VK_IMAGE_VIEW_TYPE_3D ? t->depth3d : 1;
    for (u32 layer = 0; layer < t->layers; layer++) {
        u64 at = layer * t->layer_size;
        for (u32 l = 0; l < t->levels && at < b; l++) {
            u32 lw = t->w >> l ? t->w >> l : 1, lh = t->h >> l ? t->h >> l : 1, ld = d3 >> l ? d3 >> l : 1, lbh, lbd;
            u64 lsz = bl_level_size(t->w, t->h, d3, f, t->bh, t->bd, t->tile_w, l, &lbh, &lbd);
            if (a < at + lsz) {
                UpLevel lv = {.level = l,
                              .layer = layer,
                              .lw = lw,
                              .lh = lh,
                              .ld = ld,
                              .rowb = (lw + f->bw - 1) / f->bw * f->bpp,
                              .th = (lh + f->bh - 1) / f->bh};
                lv.gobs_x = bl_level_gobs_x(lv.rowb, lv.th, ld, t->bh, t->bd, t->tile_w);
                if (!(f->conv == VKC_ASTC ? level_patch_astc : level_patch_bl)(
                        u, &lv, t->gva + at, lsz, lbh, lbd, a > at ? a - at : 0, b - at < lsz ? b - at : lsz))
                    return 0;
            }
            at += lsz;
        }
    }
    return 1;
}
/* pieces of sum bytes of t, an ASTC texture whose BC7 image the encoder made: more BC7 blocks than it encodes in a
   frame (vk_tex_later_frame), which would hold the game as long, or of a texture written soon again (later_soon),
   which is held Exact from now on, load whole as RGBA8 */
static int later_pieces_whole(const Surf* t, u64 sum) {
    return t->bc7_later && is_bc7(t->f.vk) &&
           (t->bc7_hot || later_soon(t) || sum / 16 * t->f.bw * t->f.bh / 16 > VK_BC7_LATER_BLOCKS);
}
/* the pieces p of t loaded again into its image; all of it when they are more than half of it (a whole upload reads
   at most twice their bytes, in fewer moves), or when they are too many BC7 blocks to encode at once
   (later_pieces_whole). Render targets' pixels copied into it (tex_take_drawn) stay where no piece goes: the new
   wgen below makes tex_take_drawn copy the targets drawn fresh again over the pieces, as after a whole upload, and
   memory has no newer bytes for the rest (no write the records name). A texture loaded whole whose hash is still its
   image's (no blocks loaded alone since) is hashed for that, as a change found by its hash is: its pages written with
   the bytes they had load nothing. 1 when the image has them */
static int tex_patch(Surf* t, const TexPieces* p) {
    u64 sum = 0, bytes = atomic_load_explicit(&g_tex_upload_bytes, memory_order_relaxed);
    for (u32 i = 0; i < p->count; i++) sum += p->piece[i].n;
    /* a texture held as BC1, BC4 or BC5 for what its blocks held loads whole, which reads them again
       (kind_again): pieces of other blocks would show in a format that does not hold them */
    if (p->all || sum > t->size / 2 || later_pieces_whole(t, sum) ||
        (t->f.conv == VKC_ASTC && vk_astc_bcn(t->f.vk))) {
        g_tex_checks.whole++;
        if (t->piecewise || !t->hash) return tex_upload(t);
        tex_rehash(t);
        return t->upload_valid;
    }
    if (!sum) return 1;
    vk_render_end(); /* copies, and a bind's submission, happen outside rendering passes */
    TexPieces bound;
    if (t->bricks) {
        /* memory for the bricks and mip tails mapped now, before their bytes go in, and only the pieces' parts in
           those: the others read as zeros (a tile unmapped). One given memory now is loaded whole: its texels are
           undefined, and its bytes the pieces miss are zeros or what memory maps there */
        const u32 pages = resident_pages(t);
        u8* want = calloc(pages, 1);
        int ok = want && resident_bind_mapped(t, want);
        bound.count = 0, bound.all = 0;
        for (u32 i = 0; i < p->count && ok; i++) {
            u64 end = p->piece[i].at + p->piece[i].n, e;
            for (u64 o = p->piece[i].at; o < end; o = e) {
                i64 k = resident_page(t, o, &e);
                if (k >= 0 && want[k] == 1) pieces_add(&bound, o, (e < end ? e : end) - o);
            }
        }
        for (u32 k = 0; k < pages && ok; k++)
            if (want[k] == 2) resident_page_add(t, k, &bound);
        free(want);
        if (!ok) {
            LOG_LIMIT(1,
                      "vulkan: no memory to bind a %ux%ux%u texture's mapped bricks: it loads again in the next "
                      "frame\n",
                      t->w, t->h, t->layers * t->depth3d);
            return t->upload_valid = 0;
        }
        if (bound.all) return tex_upload(t);
        p = &bound;
        sum = 0;
        for (u32 i = 0; i < p->count; i++) sum += p->piece[i].n;
        g_tex_checks.bricks++;
        if (!sum) {
            g_tex_checks.bricks_empty++;
            return 1;
        }
    }
    SNX_ZONE_V(z, "texture pieces", sum);
    g_tex_loads.uploads++;
    later_wrote(t);
    t->wgen = vk_surf_gen(); /* an image that changed, as an upload's */
    t->hash = 0;             /* no longer the image's: a check by contents loads all of it */
    VkCommandBuffer cb = vk_cmd();
    vk_surf_use(cb, t, VK_LAYOUT(TRANSFER_DST_OPTIMAL), VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT);
    Upload u = {.cb = cb, .t = t};
    int ok = 1;
    if (!t->bl) ok = tex_patch_pitch(&u, p);
    for (u32 i = 0; i < p->count && ok && t->bl; i++)
        ok = tex_patch_range(&u, p->piece[i].at, p->piece[i].at + p->piece[i].n);
    ok = up_flush(&u) && ok;
    t->bc7.keyed = 0;       /* its levels' bytes changed: no longer the cache's keys */
    if (ok) later_queue(t); /* an RGBA8 one the encoder starts on again */
    g_tex_loads.partial++;
    g_tex_loads.partial_bytes += atomic_load_explicit(&g_tex_upload_bytes, memory_order_relaxed) - bytes;
    if (!ok) {
        LOG_LIMIT(1,
                  "vulkan: out of memory or staging loading %llu KB of a %ux%ux%u texture: it loads again in the next "
                  "frame\n",
                  (unsigned long long)(sum >> 10), t->w, t->h, t->depth3d);
        t->upload_valid = 0;
    }
    SNX_ZONE_END(z);
    return ok;
}
/* zeros copied from staging into every level and layer of t's image (compressed images have no clear), at most this
   many of them at once */
#define TEX_ZEROS (4ull << 20)
static int tex_zero(Surf* t) {
    const VkFmt* f = &t->f;
    u32 d3 = t->type == VK_IMAGE_VIEW_TYPE_3D ? t->depth3d : 1, n = 0;
    u64 zeros = t->size < TEX_ZEROS ? t->size : TEX_ZEROS, off;
    VkBuffer buf;
    VkBufferImageCopy r[64];
    u8* p = vk_stage_upload(zeros, vk_stage_align(), &buf, &off);
    if (!p) return 0;
    memset(p, 0, zeros);
    vk_render_end();
    VkCommandBuffer cb = vk_cmd();
    vk_surf_use(cb, t, VK_LAYOUT(TRANSFER_DST_OPTIMAL), VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT);
    for (u32 layer = 0; layer < t->layers; layer++)
        for (u32 l = 0; l < t->levels; l++) {
            u32 lw = t->w >> l ? t->w >> l : 1, lh = t->h >> l ? t->h >> l : 1, ld = d3 >> l ? d3 >> l : 1;
            u32 th = (lh + f->bh - 1) / f->bh;
            u64 row = (u64)(lw + f->bw - 1) / f->bw * f->bpp, slice = row * th;
            u32 rows = slice <= zeros ? th : (u32)(zeros / row), slices = slice <= zeros ? (u32)(zeros / slice) : 1;
            for (u32 z = 0; z < ld; z += slices)
                for (u32 y = 0; y < th; y += rows) {
                    r[n++] = (VkBufferImageCopy){
                        .bufferOffset = off,
                        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, layer, 1},
                        .imageOffset = {0, (i32)(y * f->bh), (i32)z},
                        .imageExtent = {lw, lh - y * f->bh < rows * f->bh ? lh - y * f->bh : rows * f->bh,
                                        ld - z < slices ? ld - z : slices}};
                    if (n == sizeof r / sizeof *r) {
                        rec_CmdCopyBufferToImage(cb, buf, t->img, VK_LAYOUT(TRANSFER_DST_OPTIMAL), n, r);
                        n = 0;
                    }
                }
        }
    if (n) rec_CmdCopyBufferToImage(cb, buf, t->img, VK_LAYOUT(TRANSFER_DST_OPTIMAL), n, r);
    vk_all_barrier_by(VK_BAR_TEXTURE, cb); /* the blocks loaded next go over the zeros */
    return 1;
}
/* t, a texture with holes in its mapping: its image cleared, then the blocks of its mapped runs loaded; loaded whole
   when they are more than half of it. 1 when the image has them */
static int tex_load_pieces_(Surf* t);
static int tex_load_pieces(Surf* t) {
    vk_stamp_runtime_begin(); /* an upload, as tex_upload's: the runtime's own work */
    const int loaded = tex_load_pieces_(t);
    vk_stamp_runtime_end();
    return loaded;
}
static int tex_load_pieces_(Surf* t) {
    TexPieces p;
    TexRuns r = {0, t->gva, 0, 0, 0, 0, &p};
    u64 sum = 0;
    p.count = 0, p.all = 0;
    gmmu_pieces(t->gva, t->size, tex_run, &r);
    for (u32 i = 0; i < p.count; i++) sum += p.piece[i].n;
    if (p.all || sum > t->size / 2) return tex_upload(t);
    t->upload_valid = 0;
    t->wgen = vk_surf_gen(); /* even a new texture at a reused address invalidates an old target's copy */
    tex_drawn(t, 0);
    vk_surf_relist(t);
    if (!t->bricks && !tex_zero(t)) return 0; /* a resident image's unbound bricks read as zeros already */
    t->upload_valid = 1;
    return tex_patch(t, &p);
}
/* p's bytes that are t's: a layer's levels from where the layer starts, each layer_size from the last. A texture of a
   base level on, as a shader binds one level of a mip chain, has the whole chain's layer as its stride, and the bytes
   between its layers are the chain's other levels. Writes there (each other level written through a view of its own,
   surface.c publish_own) aren't the texture's, and loaded all of it when they were more than half its span */
static void pieces_own(const Surf* t, TexPieces* p) {
    u64 between = (u64)(t->layers - 1) * t->layer_size;
    if (p->all || !p->count || t->layers < 2 || t->size <= between || t->size - between >= t->layer_size) return;
    u64 own = t->size - between;
    TexPieces q;
    q.count = 0, q.all = 0;
    for (u32 i = 0; i < p->count; i++) {
        u64 at = p->piece[i].at, end = at + p->piece[i].n;
        for (u64 k = at / t->layer_size; k < t->layers && k * t->layer_size < end; k++) {
            u64 lo = k * t->layer_size, hi = lo + own;
            if (lo < at) lo = at;
            if (hi > end) hi = end;
            if (lo < hi) pieces_add(&q, lo, hi - lo);
        }
    }
    *p = q;
}
/* p without the pieces that t's last publish as a storage image still owns, not written since (vk_guest_owned_by):
   memory there holds t's own texels. The GPU's records are of pages, and the views of a cube's last levels share
   theirs: each view's publish marked the others' texels written, and each loaded them again every frame */
static void pieces_published(const Surf* t, u64 gva, TexPieces* p) {
    u32 n = 0;
    if (p->all || !t->pub_serial) return;
    for (u32 i = 0; i < p->count; i++)
        if (!vk_guest_owned_by(gva + p->piece[i].at, p->piece[i].n, t->pub_serial)) p->piece[n++] = p->piece[i];
    p->count = n;
}
/* what wrote a texture's pages, by gpu_mem_newest_write (0: a GPU-side write too long ago to tell) */
static const char* const g_write_kinds[GPU_WRITE_KINDS] = {"an older GPU-side write",
                                                           "constant buffer uploads",
                                                           "engines (not named)",
                                                           "shader results landed",
                                                           "mapping changes",
                                                           "published results",
                                                           "a save state's load",
                                                           "the runtime's writes",
                                                           "inline data",
                                                           "the 3D engine's clears",
                                                           "2D blits",
                                                           "DMA copies",
                                                           "compute storage",
                                                           "render target write-backs",
                                                           "storage image publishes",
                                                           "releases"};
/* a load of pieces p of t that a check found (tex_check_pieces): written by the CPU (by_cpu) and on the GPU's side
   (kind, -1 for not; the format and address of the surface that wrote it, where one did), counted for
   vk_tex_check_log. A texture that loads pieces in 8 presents in a row is named once (16 at most): what writes it
   every frame */
static void tex_patch_count(Surf* t, const TexPieces* p, int by_cpu, int kind, u32 wformat, u64 wsurface) {
    u64 sum = p->all ? t->size : 0;
    for (u32 i = 0; i < p->count && !p->all; i++) sum += p->piece[i].n;
    g_tex_checks.patches++;
    g_tex_checks.patch_bytes += sum;
    g_tex_checks.by_cpu += by_cpu != 0;
    if (kind >= 0) {
        g_tex_checks.by_gpu++;
        g_tex_checks.by_kind[kind < GPU_WRITE_KINDS ? kind : 0]++;
    }
    if (t->patched && t->patched >= g_vk_present) g_tex_checks.again++; /* loaded in this present or the last too */
    if (t->patched == g_vk_present + 1) return;                         /* its run counted for this present */
    t->patch_run = t->patched && t->patched == g_vk_present ? t->patch_run + 1 : 1;
    t->patched = g_vk_present + 1;
    if (t->patch_run == 8) {
        char surface[64] = "";
        if (kind >= 0 && wsurface)
            snprintf(surface, sizeof surface, " (a surface of format %u at %llx)", wformat,
                     (unsigned long long)wsurface);
        LOG_LIMIT(16,
                  "vulkan: a %ux%ux%u texture (format %d, %llu KB at %llx%s) loaded pieces in 8 presents in a row: "
                  "%llu KB now, written by %s%s%s%s\n",
                  t->w, t->h, t->layers * t->depth3d, (int)t->f.vk, (unsigned long long)(t->size >> 10),
                  (unsigned long long)t->gva, t->bricks ? ", with bricks" : "", (unsigned long long)(sum >> 10),
                  by_cpu ? "the CPU" : "", by_cpu && kind >= 0 ? " and " : "",
                  kind >= 0 ? g_write_kinds[kind < GPU_WRITE_KINDS ? kind : 0] : "", surface);
    }
}
/* the checks of a texture loaded a piece at a time (tex_patchable; with holes, or loaded whole): the pages the GPU's
   records and write tracking name since the last ones, loaded once both were asked, so the image holds what either
   found. 0 when write tracking can't tell: checked by contents (an engine's write after that check in the same epoch
   is loaded by its pages, and leaves the contents' check a hash that differs, so the next one loads it whole) */
static void take_cover(Surf* t, TexPieces* p);
static int tex_check_pieces(Surf* t, u64 gva) {
    TexPieces p;
    TexRuns r = {0, gva, 0, 0, 0, 0, &p};
    u64 gw = gpu_mem_generation(); /* before the records are read: what they miss after it, the next check finds */
    u32 ww_epoch = vk_ww_epoch();  /* before the check */
    p.count = 0, p.all = 0;        /* each bind checks: the 4 KiB of pieces are written before they are read */
    if (t->checked != g_vk_present || t->ww_epoch != ww_epoch) {
        int wr = tex_written_since(t, gva, &p);
        if (wr < 0) return 0;
        t->ww_epoch = ww_epoch;
        t->checked = g_vk_present;
        if (wr) t->wseen = vk_ww_now(); /* as tex_check's: the clock after the scans it took in */
    }
    const int by_cpu = p.count || p.all;
    int kind = -1; /* the newest GPU-side write's kind (gpu_mem_newest_write), -1 for none */
    u32 wformat = 0;
    u64 wsurface = 0;
    if (gpu_mem_dirty_since(t->gw, gva, t->size)) {
        kind = gpu_mem_newest_write(gva, t->size, &wformat, &wsurface);
        gpu_mem_dirty_runs(t->gw, gva, t->size, tex_dirty_piece, &r);
        if (!r.mapped) p.all = 1; /* found through the guest's addresses alone (SNX_ALIAS_CHECK) */
    }
    t->gw = gw;
    pieces_own(t, &p);
    pieces_published(t, gva, &p);
    take_cover(t, &p); /* what a drawn target or a stored surface gives it on the GPU after the check */
    if (p.count || p.all) {
        t->stable = 0;
        tex_patch_count(t, &p, by_cpu, kind, wformat, wsurface);
        tex_patch(t, &p);
    }
    return 1;
}

static u32 g_bud_frame;
static i64 g_bud;
/* a texture that stayed the same over its last 40 frames' checks: the schedule below checks it by samples */
static int tex_settled(const Surf* t) { return t->stable >= 40 && t->size >= 16384; }
/* a whole-texture check's outcome (tex_rehash's) in its stability: a change starts it over, an unchanged texture
   counts once a frame (count: its first check in this one). Settling, it takes its samples' hash */
static void tex_settle(Surf* t, u64 gva, int changed, int count) {
    if (changed)
        t->stable = 0;
    else if (count && t->stable < 100000)
        t->stable++;
    if (count && t->stable >= 39 && t->size >= 16384) {
        t->shash = tex_sample_hash(gva, t->size);
        t->tfull = g_vk_present;
    }
}
static void astc_bc7_held(Surf* t, void* ctx) {
    if (t->f.conv == VKC_ASTC && is_bc7(t->f.vk)) *(u64*)ctx += t->bytes;
}
u64 vk_tex_astc_bc7_bytes(void) {
    u64 bytes = 0;
    vk_surf_textures(astc_bc7_held, &bytes);
    return bytes;
}
/* t, a texture found for a header: still as guest memory has it (re-uploaded where it changed), or NULL when its
   upload failed. gva is its address */
static Surf* tex_check_memory(Surf* t, u64 gva) {
    vk_surf_touch(t);
    later_cool(t);
    /* an upload that ran out of memory or staging (here, or a re-upload below) is tried again once a frame. A
       texture is only returned whole */
    if (!t->upload_valid) {
        if (t->checked != g_vk_present) {
            t->checked = g_vk_present;
            if (t->piecewise) {
                t->gw = gpu_mem_generation();
                tex_load_pieces(t);
            } else
                tex_rehash(t);
        }
        if (!t->upload_valid) return NULL;
    }
    int untracked = 0; /* tex_check_pieces asked write tracking, which can't tell: not asked again below */
    if (t->piecewise || tex_patchable(t)) {
        if (tex_check_pieces(t, gva)) return t->upload_valid ? t : NULL;
        untracked = 1;
    }
    /* the GPU front end wrote its memory (DMA, I2M, 2D, compute results): checked now, whatever the schedule
       below says, as writes within a frame have to show in the same frame. Not written: it still matches as of
       now, so the next check asks only about later writes */
    int fresh = 0;
    if (gpu_mem_dirty_since(t->gw, gva, t->size)) {
        fresh = 1;
        if (tex_rehash(t)) t->stable = 0;
    } else
        t->gw = gpu_mem_generation();
    /* the CPU's writes, once a frame and again after each submission or stream wait that can make new ones the
       stream's to see (vk_ww_epoch): write tracking proves the memory unchanged without hashing its texels */
    u32 ww_epoch = vk_ww_epoch(); /* before the check */
    if (t->checked != g_vk_present || t->ww_epoch != ww_epoch) {
        int wr = untracked ? -1 : tex_written_since(t, gva, NULL);
        u32 wnow = vk_ww_now(); /* after the check: the pages it took in are marked with this clock at most */
        int epoch = t->ww_epoch != ww_epoch;
        t->ww_epoch = ww_epoch;
        if (wr >= 0) {
            t->checked = g_vk_present;
            /* Written: hashed again after the check took in the scans that found the writes, so the new contents hold
               what their marks (the clock as it is now, at most) stand for. A rehash for the front end's writes came
               before those scans, and is done again. Unchanged, the texture keeps its baseline: the clock before the
               check plus one is what the next scans taken in are marked with, and the texture took their writes as
               seen (one game's glyph cache missed the glyphs its CPU drew after a check that marked nothing) */
            if (wr) {
                t->wseen = wnow;
                tex_rehash(t);
            }
            return t->upload_valid ? t : NULL;
        }
        /* without it, hashed whole once in each epoch it is used in until it settles: what the CPU wrote before a
           submission or the end of a stream wait reaches the next sample, as with write tracking. The frame's schedule
           below alone misses that (the write and the sample come between two presents, and a headless run presents
           nothing). Expiring every texture at the cache invalidation methods did it before, and isn't enough either:
           Amberlith rewrites texels with only the sampler and header caches invalidated after, never the texture data
           cache. A settled texture is left to the schedule: epochs start at every submission, and hashing every
           texture in each took half the GPU thread (FreeBSD) */
        if (epoch && !tex_settled(t)) {
            int first = t->checked != g_vk_present;
            t->checked = g_vk_present;
            if (!fresh) tex_settle(t, gva, tex_rehash(t), first);
            return t->upload_valid ? t : NULL;
        }
    }
    /* without it: often at first, backing off while the texture stays the same, within a per-frame budget */
    if (t->checked != g_vk_present && (i32)(g_vk_present - t->next_check) >= 0) {
        if (g_bud_frame != g_vk_present) {
            g_bud_frame = g_vk_present;
            g_bud = 24 << 20;
        }
        if (tex_settled(t) && (i32)(g_vk_present - t->tfull) < 120) {
            t->checked = g_vk_present;
            if (tex_sample_hash(gva, t->size) == t->shash) {
                t->next_check = g_vk_present + 20 + ((u32)(gva >> 9) & 7);
                return t->upload_valid ? t : NULL;
            }
            t->stable = 0;
        }
        if (g_bud > 0 || t->stable < 4) {
            t->checked = g_vk_present;
            g_bud -= (i64)(t->size >> (t->size > 65536 ? 1 : 0));
            tex_settle(t, gva, tex_rehash(t), 1);
            t->next_check = g_vk_present + (t->stable < 4 ? 4 : t->stable < 12 ? 8 : 20) + ((u32)(gva >> 9) & 3);
        }
    }
    return t->upload_valid ? t : NULL;
}
/* A texture whose last full check left it whole (Surf.quiet) gives the same answer to another while nothing that
   check asks about can have changed since: a present (the schedule of the checks by contents, the LRU's touch), a CPU
   write on its pages in a new write tracking epoch, or a GPU-side write on its own granules
   (gpu_mem_granules_generation: the engines, results, mapping changes and constant buffer uploads, by GPU page). A
   draw's check of it is then one compare. Every draw of a frame checked each of its textures in full: the memory's
   records (gpu_mem_dirty_since), the LRU's touch, and the CPU's writes in each epoch, about 3% of the GPU thread in
   one game's race of 1800 draws a present. Under vk_lock, as the checks are.
   t's full check, counted: from now quiet with its own state: the present, the epoch and its granules' generation,
   read before the check (a write after them moves them), where the check left it whole and its memory is watched
   (gpu_mem_watch, before they are read) */
static Surf* tex_check_counted(Surf* t, u64 gva) {
    const int watched = gva == t->gva && gpu_mem_watch(gva, t->size);
    const u64 gw = watched ? gpu_mem_granules_generation(gva, t->size) : 0;
    const u32 present = g_vk_present, epoch = vk_ww_epoch();
    const u32 wgen = t->wgen;
    Surf* r = tex_check_memory(t, gva);
    if (!r || r->wgen != wgen) g_tex_checks.changed++;
    if (r) {
        r->quiet = r == t && watched && r->upload_valid && gw != ~(u64)0;
        r->q_gw = gw;
        r->q_present = present;
        r->q_epoch = epoch;
    }
    return r;
}
/* draw_state_check=1: a texture the quick check found quiet checked in full as well. A full check that loads it
   again, or finds it gone, is a write the quick check missed */
static Surf* tex_quiet_cross(Surf* t, u64 gva) {
    const u32 wgen = t->wgen;
    Surf* r = tex_check_memory(t, gva);
    if (r != t || t->wgen != wgen) {
        g_tex_checks.quiet_wrong++;
        LOG_LIMIT(16,
                  "vulkan: draw_state_check=1: a %ux%ux%u texture at %llx (%llu KB) that the quiet check took as it "
                  "was changed in the full check%s\n",
                  t->w, t->h, t->layers * t->depth3d, (unsigned long long)gva, (unsigned long long)(t->size >> 10),
                  r ? "" : ", which found it gone");
    }
    if (r) r->quiet = 0; /* the full check took a new baseline: the next asks again */
    return r;
}
/* whether t, quiet since its last full check, still is: no GPU-side write on its own granules, and in a new epoch no
   CPU write on its pages where write tracking took them in for the epoch already (vk_written_quick). A write on
   another granule leaves it as it was. It crosses a present on the same terms, and takes the work a full check does
   once a present: the LRU's touch, and the cooling of a texture held Exact for its writes. In one game's race about 85% of the
   full checks came from the new present alone, with no write on the texture. What ended it goes in *why: 1 a present
   (with a write tracking epoch that can't tell), 2 an epoch, 3 a write */
static int quiet_own(Surf* t, u64 gva, int* why) {
    const int present = t->q_present != g_vk_present;
    if (gpu_mem_granules_generation(gva, t->size) > t->q_gw) return *why = 3, 0;
    const u32 epoch = vk_ww_epoch();
    if (epoch != t->q_epoch) {
        const u8* host = gmem_host(gva, t->size);
        if (!host || vk_written_quick(host, t->size, t->wseen) != 0) return *why = present ? 1 : 2, 0;
        t->q_epoch = epoch;
        g_tex_checks.epochs_kept++;
    }
    if (present) {
        vk_surf_touch(t);
        later_cool(t);
        t->q_present = g_vk_present;
        g_tex_checks.presents_kept++;
    }
    return 1;
}
/* a texture found for a header checked against its memory: whole without a full check where it is quiet (quiet_own) */
static Surf* tex_check(Surf* t, u64 gva) {
    /* a storage surface its texture hosts (docs/dev/one-image.md): its image and memory are the host's, which the
       host's check loads. One that lost its host meanwhile has an image of its own again, with the host's pixels */
    if (t->host) {
        Surf* h = t->host;
        tex_check(h, h->gva);
        return t;
    }
    /* frequent, so a small code: bits 0..2 are why the full check ran (0 quiet hit, 1 a present, 2 an epoch, 3 a
       GPU write, 4 no quiet baseline), bit 3 is set when it found the texture gone or had to load it again */
    SNX_ZONE(z, "vk mem texture check");
    [[maybe_unused]] char fname[64];
    g_tex_checks.checks++;
    /* a storage image kept over t's memory (image_out.c), stored into since t's check: a store kept over an owner
       already there moves nothing the check asks (memory's GPU write generation, the CPU's writes), and t kept its
       old texels. Published first, it does */
    if (vk_gfx_image_pending_besides(gva, t->size, t)) vk_gfx_image_mem_need(gva, t->size);
    int why = 0;
    /* what can change t outside a check (a failed load, a level given up) */
    if (t->quiet && gva == t->gva && t->upload_valid) {
        if (quiet_own(t, gva, &why)) {
            g_tex_checks.quiet++;
            Surf* r = g_settings.draw_state_check ? tex_quiet_cross(t, gva) : t;
            SNX_ZONE_VALUE(z, r == t ? 0u : 8u); /* a new Surf: the quiet check missed a load or a loss */
            SNX_ZONE_TEXT(z, "%ux%ux%u %lluKB %s: quiet hit%s", t->w, t->h, t->layers * t->depth3d,
                          (unsigned long long)(t->size >> 10), tex_format_name(t, fname, sizeof fname),
                          r == t ? "" : ", cross found a change");
            return r;
        }
    }
    if (why == 1)
        g_tex_checks.full_present++;
    else if (why == 2)
        g_tex_checks.full_epoch++;
    else if (why == 3)
        g_tex_checks.full_write++;
    else
        g_tex_checks.full_never++;
    Surf* r = tex_check_counted(t, gva);
    SNX_ZONE_VALUE(z, (u64)((why ? why : 4) | (r ? 0 : 8)));
    SNX_ZONE_TEXT(z, "%ux%ux%u %lluKB %s: %s%s", t->w, t->h, t->layers * t->depth3d,
                  (unsigned long long)(t->size >> 10), tex_format_name(t, fname, sizeof fname),
                  why == 1 ? "a present" : why == 2 ? "an epoch" : why == 3 ? "a GPU write" : "no quiet baseline",
                  r ? "" : ", gone or loaded again");
    return r;
}
void vk_tex_full_counts(u64 out[6]) {
    out[0] = g_tex_checks.full_never;
    out[1] = g_tex_checks.full_present;
    out[2] = g_tex_checks.full_epoch;
    out[3] = g_tex_checks.full_write;
    out[4] = g_tex_checks.epochs_kept;
    out[5] = g_tex_checks.presents_kept;
}
void vk_tex_check_counts(u64* checks, u64* quiet, u64* quiet_wrong) {
    *checks = g_tex_checks.checks;
    *quiet = g_tex_checks.quiet;
    *quiet_wrong = g_tex_checks.quiet_wrong;
}
void vk_tex_check_log(void) {
    const double n = 600;
    LOG("vulkan: texture checks over the last 600 presents: %.1f a present (%.1f of a draw's kept textures), %.1f "
        "quiet (one compare), %.1f found a change; %.2f loads of pieces a present, %.1f KB a present (%.2f by the "
        "CPU's writes, %.2f by GPU-side writes), %.2f of a texture loaded in this or the last present too, %.2f loaded "
        "whole, %.2f with bricks bound (%.2f of them loading nothing)\n",
        (double)g_tex_checks.checks / n, (double)g_tex_checks.rechecks / n, (double)g_tex_checks.quiet / n,
        (double)g_tex_checks.changed / n, (double)g_tex_checks.patches / n, (double)g_tex_checks.patch_bytes / 1024 / n,
        (double)g_tex_checks.by_cpu / n, (double)g_tex_checks.by_gpu / n, (double)g_tex_checks.again / n,
        (double)g_tex_checks.whole / n, (double)g_tex_checks.bricks / n, (double)g_tex_checks.bricks_empty / n);
    if (g_tex_checks.by_gpu) {
        char kinds[512];
        int at = 0;
        for (int k = 0; k < GPU_WRITE_KINDS && at < (int)sizeof kinds; k++)
            if (g_tex_checks.by_kind[k])
                at = snx_appendf(kinds, sizeof kinds, at, "%s%llu by %s", at ? ", " : "",
                                 (unsigned long long)g_tex_checks.by_kind[k], g_write_kinds[k]);
        LOG("vulkan: the GPU-side writes of those loads of pieces, by the newest write on their pages: %s\n", kinds);
    }
    LOG("vulkan: full texture checks a present by what ended the texture's quiet: %.1f never quiet, %.1f a present, "
        "%.1f an epoch, %.1f a GPU-side write on its granules; %.1f epochs and %.1f presents a texture stayed quiet "
        "over\n",
        (double)g_tex_checks.full_never / n, (double)g_tex_checks.full_present / n, (double)g_tex_checks.full_epoch / n,
        (double)g_tex_checks.full_write / n, (double)g_tex_checks.epochs_kept / n,
        (double)g_tex_checks.presents_kept / n);
    if (g_settings.draw_state_check)
        LOG("vulkan: draw_state_check=1: %llu quiet texture checks of the last 600 presents found a change in the full "
            "check\n",
            (unsigned long long)g_tex_checks.quiet_wrong);
    g_tex_checks = (TexChecks){0};
}
/* the dimension of the texture a header describes, as ShaderInfo.tex_query_hint keys a TXQ's texture on it: 1 + its
   ShTex type (0 1D, 1 2D, 2 3D, 3 cube), + 4 for an array (a 2D header of several slices is one, as tic_view_type
   binds it) */
u8 vk_tic_query_hint(const u32* tic) {
    TicFields tf;
    tic_decode(tic, &tf);
    switch (tf.type) {
        case 0: return 1;         /* 1D */
        case 2: return 1 + 2;     /* 3D */
        case 3: return 1 + 3;     /* cube */
        case 4: return 1 + 4;     /* 1D array */
        case 5: return 1 + 1 + 4; /* 2D array */
        case 8: return 1 + 3 + 4; /* cube array */
        case 1:
        case 7: return tf.depth > 1 ? 1 + 1 + 4 : 1 + 1; /* 2D, and 2D of several slices */
    }
    return 1 + 1; /* a buffer: queried as 2D, as before */
}
/* what a header's texture is for: sampled by a draw, written as a storage image, or sampled by a program whose texels
   are the guest's (TEX_GUEST: a scaled target comes as rt_guest's copy) */
enum { TEX_SAMPLED, TEX_STORAGE, TEX_GUEST };
static Surf* tex_from_tic(const u32* tic, int raw, int use) {
    int storage = use == TEX_STORAGE;
    TicFields tf;
    tic_decode(tic, &tf);
    u64 gva = tf.address;
    u32 hv = tf.header;
    int bl = hv == 3 || hv == 4;
    u32 w = tf.width, h = tf.height, d = tf.depth;
    u32 type = tf.type;
    int srgb = (int)tf.srgb;
    u32 glevels = tf.levels;
    u32 bh = tf.block_h, bd = tf.block_d, tile_w = bl ? tf.tile_w : 0, pitch = bl ? 0 : tf.pitch;
    if (!gva) return NULL;
    if (hv == 0 || type == 6) {
        /* Buffer TICs describe a linear row of texels, bound as a 2D image the shader's 1D fetch reads at
           (x mod row, x / row): one row, or rows of 2^SH_TEXEL_ROW_SHIFT texels after another in memory for a longer
           buffer (UE4's vertex factories keep a mesh's texture coordinates and colors in such buffers, of tens of
           thousands of texels) */
        if (hv != 0 || type != 6) return NULL;
        w = tf.buffer_width;
        h = d = 1;
        if (w > (1u << SH_TEXEL_ROW_SHIFT)) {
            h = (w + (1u << SH_TEXEL_ROW_SHIFT) - 1) >> SH_TEXEL_ROW_SHIFT;
            w = 1u << SH_TEXEL_ROW_SHIFT;
        }
        glevels = 1;
        bl = 0;
        bh = bd = tile_w = 0;
    }
    /* a multisampled texture (2D, 2D array, 2D without levels) is its pixels' size; guest memory holds its samples, a
       block of them for each pixel (gpu/vk/msaa.c), one level */
    u32 msaa = type == 1 || type == 5 || type == 7 ? ds_msaa_canonical(tf.msaa) : DS_MSAA_1X1;
    if (msaa) glevels = 1;
    if (type == 0 || type == 4) h = 1;
    if (type == 3)
        d = 6;
    else if (type == 8)
        d *= 6;
    VkFmt f = vk_tic_format(tic[0], srgb);
    if (raw) {
        /* SULD.D.32 takes texel coordinates and reads a texel's first 32 bits, whatever the header's components are
           (one game's post-processing reads its A2B10G10R10 targets and R32 masks this way, another reads the R of
           its 1x1 R32G32 exposure): any color format of 4-, 8- or 16-byte texels stored as they are, viewed as
           R32_UINT, R32G32_UINT or R32G32B32A32_UINT, whose first component the program reads */
        if ((f.bpp != 4 && f.bpp != 8 && f.bpp != 16) || f.bw != 1 || f.conv || f.depth) return NULL;
        f.vk = f.bpp == 4 ? VK_FORMAT_R32_UINT : f.bpp == 8 ? VK_FORMAT_R32G32_UINT : VK_FORMAT_R32G32B32A32_UINT;
        f.is_int = 1;
        f.sint = 0;
    }
    if (type == 6 && f.bpp && w <= UINT32_MAX / f.bpp) pitch = w * f.bpp;
    if (!f.bpp || !w || w > 16384 || h > 16384 || d > 2048) return NULL;
    u32 gw = w << ds_msaa_log2_x(msaa), gh = h << ds_msaa_log2_y(msaa); /* the guest's texels: samples */
    if (!bl && pitch < (gw + f.bw - 1) / f.bw * f.bpp) {
        LOG_LIMIT(1, "vulkan: a pitch-linear texture's pitch (%u bytes) is shorter than its rows (not drawn)\n", pitch);
        return NULL;
    }
    VkImageViewType vt = tic_view_type(type, d);
    if (vt == VK_IMAGE_VIEW_TYPE_CUBE && d != 6) vt = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    if (vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY && !g_vk.feat.imageCubeArray) vt = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    u32 layers = vt == VK_IMAGE_VIEW_TYPE_3D ? 1 : d, d3 = vt == VK_IMAGE_VIEW_TYPE_3D ? d : 1;
    if (vt == VK_IMAGE_VIEW_TYPE_3D && !raw) f = vk_tic_format_3d(tic[0], srgb);
    /* bytes from one layer to the next: all the levels the header has, whichever of them it shows */
    u64 stride =
        bl ? bl_layer_size(gw, gh, d3, &f, bh, bd, tile_w, glevels) : (u64)pitch * ((gh + f.bh - 1) / f.bh) * d3;
    /* A texture upload reads guest memory. Complete any compute storage writes that overlap it first. */
    if (atomic_load_explicit(&g_cs_any, memory_order_relaxed)) vk_compute_mem_need(gva, stride * layers);
    /* the levels the shader sees, base level to max level (word 7), as a texture of their own the way Ryujinx makes
       it: the base level's address, size and blocks. Pitch-linear textures have one level */
    u32 levels = bl ? glevels : 1;
    u32 base = tf.base_level, maxl = tf.max_level;
    if (bl && base < glevels && (base || maxl + 1 != glevels)) {
        for (u32 l = 0; l < base; l++) gva += bl_level_size(w, h, d3, &f, bh, bd, tile_w, l, NULL, NULL);
        /* the tile width pads the levels at least a tile in size: none from a base level smaller than that on. At
           one that big the block isn't shrunk, so the levels the view shows are padded as the texture's are */
        u32 base_w = ((w >> base ? w >> base : 1) + f.bw - 1) / f.bw,
            base_h = ((h >> base ? h >> base : 1) + f.bh - 1) / f.bh;
        if (!bl_level_tiled(base_w * f.bpp, base_h, d3 >> base ? d3 >> base : 1, bh, bd, tile_w)) tile_w = 0;
        bl_level_blocks(h, d3, &f, bh, bd, base, &bh, &bd);
        w = w >> base ? w >> base : 1;
        h = h >> base ? h >> base : 1;
        d3 = d3 >> base ? d3 >> base : 1;
        levels = maxl >= base ? maxl - base + 1 : 1;
        if (levels > glevels - base) levels = glevels - base;
    }
    /* no more levels than the size has (Vulkan requires it) */
    u32 maxdim = w > h ? w : h, maxlev = 1;
    if (d3 > maxdim) maxdim = d3;
    while (maxdim >> maxlev) maxlev++;
    if (levels > maxlev) levels = maxlev;
    /* a render target at that address: read it on the GPU, unless its contents are undefined (never drawn, or memory
       it can't load was written over it): then memory has them */
    Surf* rt = type == 6 ? NULL : vk_rt_find(gva);
    /* a texture of several levels isn't the target (its other levels are other targets' memory, a mip chain drawn level
       by level): loaded from memory */
    if (rt && vk_surf_layout(rt) != VK_IMAGE_LAYOUT_UNDEFINED && f.bw == 1 && (!f.conv || f.depth) && type != 2 && rt->w >= w &&
        rt->h >= h && (d == 1 || type == 1 || type == 7) && levels == 1 && rt->msaa == msaa) {
        /* a header of another texel size covers other memory than the target's pixels (depth is read through its
           own aspect, whatever the host format's size) */
        if (f.bpp == rt->f.bpp || f.depth || rt->f.depth) {
            /* A smaller header is a corner of the target where its pixels lie at the same bytes (dynamic resolution).
               One laid out otherwise is another texture in memory the target once had, which it doesn't read, and
               which neither keeps the target alive nor loads it again. One game's 256x1 ramp, at the address of a
               2048x4096 depth target gone by, took that target's corner, and its sky stayed white until it was started
               again.
               A color header of the target's texel size over a block linear target that memory hasn't replaced since
               its last draw is the corner too, whatever its rows. One game makes a texture of each size of its dynamic
               resolution over the storage of its 1920x1080 frame targets, draws the full-size one and samples the
               frame through the one of the frame's size (1611x906 to 1919x1079). Its NVN driver gives that one rows of
               fewer GOBs (101 for 1611 texels, the target's being 120), and no wider tile width, yet the console shows
               the frame: the target's bytes read through those rows were a mosaic of it in a run. Loaded from memory,
               the texture showed older frames, as the target's pixels weren't there: a black screen or a mosaic
               after each door */
            if (!rt->msaa && (rt->w != w || rt->h != h) && !vk_rt_same_layout(rt, w, h, bl, bh, pitch) &&
                !(!storage && bl && rt->bl && !f.depth && !rt->f.depth && f.bpp == rt->f.bpp && vk_rt_drawn_fresh(rt))) {
                LOG_LIMIT(
                    30,
                    "vulkan: a %ux%u texture (%u bytes a texel, depth %d) at the address of the %ux%u render target "
                    "at %llx (%u bytes a pixel, depth %d) isn't laid out as it is: loaded from memory\n",
                    w, h, f.bpp, f.depth, rt->w, rt->h, (unsigned long long)gva, rt->f.bpp, rt->f.depth);
                goto texture_from_memory;
            }
            vk_rt_note_read(rt);
            if (vk_surf_layout(rt) == VK_IMAGE_LAYOUT_UNDEFINED) goto texture_from_memory;
            /* Crops are sampling snapshots, without storage usage or a guest layout for publishing writes: a
               storage image is the target itself when its pixels lie where the target's do, a smaller header of the
               same rows too (dynamic resolution writes a frame's corner of it, which its samples' crops then take
               up), else a surface with the descriptor's own guest layout. A scaled target's pixels aren't where the
               program's coordinates write */
            if (storage) {
                /* a hosted target: an image of its own where its host's has no storage usage (docs/dev/one-image.md) */
                if (rt->host && !rt->host->storage_capable && !vk_rt_own(rt)) goto texture_from_memory;
                if (!vk_rt_same_layout(rt, w, h, bl, bh, pitch) || rt->sw != rt->w || rt->sh != rt->h ||
                    rt->layers != layers || rt->depth3d != d3 || rt->f.vk != f.vk || !rt->storage_capable)
                    goto texture_from_memory;
                return rt;
            }
            /* the same bytes in another color format (an RGBA8 target read as R32_Uint): sampling the target itself
               would convert its texels, so a copy in the texture's format holds them as they are. sRGB and linear
               twins are views of one image and need no copy, and nor does a B, G, R, A target read in its R, G, B, A
               twin (rb_twins) */
            const VkFmt* as = !f.depth && !rt->f.depth && vk_srgb_as(f.vk, 0) != vk_srgb_as(rt->f.vk, 0) &&
                                      !rb_twins(&f, &rt->f)
                                  ? &f
                                  : NULL;
            if (use == TEX_GUEST && (rt->sw != rt->w || rt->sh != rt->h)) {
                Surf* guest = rt_guest(rt, w, h, as);
                if (guest) return guest;
            }
            if (as) return rt_crop(rt, w, h, as);
            /* a hosted target padded past its level: its view is the level's, not the size the header samples */
            if (rt->w == w && rt->h == h && rt->host && vk_surf_view_w(rt) != rt->w && !vk_rt_own(rt))
                goto texture_from_memory;
            return rt->w == w && rt->h == h ? rt : rt_crop(rt, w, h, NULL);
        }
        LOG_LIMIT(1,
                  "vulkan: a texture with %u-byte texels reads the render target at %llx, which has %u-byte pixels: it "
                  "is loaded from memory\n",
                  f.bpp, (unsigned long long)gva, rt->f.bpp);
    }
texture_from_memory:
    /* loaded from memory, with what render targets drew into its layers and levels copied in after (tex_take_drawn) */
    /* what the device can make */
    const VkPhysicalDeviceLimits* lim = &g_vk.props.limits;
    int cube = vt != VK_IMAGE_VIEW_TYPE_3D && layers >= 6 && w == h; /* created cube compatible */
    if (vt == VK_IMAGE_VIEW_TYPE_3D
            ? w > lim->maxImageDimension3D || h > lim->maxImageDimension3D || d3 > lim->maxImageDimension3D
            : w > lim->maxImageDimension2D || h > lim->maxImageDimension2D || layers > lim->maxImageArrayLayers ||
                  (cube && w > lim->maxImageDimensionCube)) {
        LOG_LIMIT(1, "vulkan: a %ux%ux%u texture is bigger than the GPU's images can be (not drawn)\n", w, h, d);
        return NULL;
    }
    u32 fkey = (tic[0] & 0x7FFFF) | ((u32)srgb << 31) | ((u32)raw << 30);
    /* A texture sampled through its sRGB or its linear twin is the same image: its views take the header's sRGB-ness
       (vk_tex_view, from vk_view_formats' list), as a render target's twins do above. A twin made apart from it held
       the same bytes twice, and each saw the other's writes only through guest memory: one game's compute program
       stores a 2560x1440 RGBA8 frame through a linear header and its draw samples it through an sRGB one, and that
       twin loaded the 15 MB frame from the storage image's owner again every frame (a copy, a deswizzle and an
       upload). A sampled lookup takes the twin that holds memory's bytes now (nothing written since it was checked,
       as a storage image right after its publish, vk_tex_note_writeback), else its own, which the check below loads
       again as before. A storage or raw lookup keeps its own format, which its views need */
    Surf *same = NULL, *twin = NULL;
    /* frequent, so a small code: 0 no surface found (a new texture), 1 the same format, 2 an sRGB twin used as same.
       Value 2 is set in two cases: no same-format surface was found, so the twin is taken with no dirty check; or a
       same-format surface was found but its bytes were written since its check and the twin's were not, so the twin
       replaces it */
    SNX_ZONE(z_memo, "vk mem texture memo");
    for (Surf* t = vk_surf_first(gva); t; t = vk_surf_next(t)) {
        if (t->is_rt || t->gva != gva || t->w != w || t->h != h || t->layers != layers || t->depth3d != d3 ||
            t->levels != levels || t->type != vt || t->bl != (u32)bl || t->bh != bh || t->bd != bd ||
            t->tile_w != tile_w || t->pitch != pitch || t->layer_size != stride || t->msaa != msaa)
            continue;
        if (t->fkey == fkey) {
            if (!same) same = t;
        } else if (!twin && !storage && !raw && t->fkey == (fkey ^ (1u << 31)) && t->f.vk != f.vk &&
                   vk_srgb_as(t->f.vk, srgb) == f.vk && t->f.conv == f.conv && !t->f.depth)
            twin = t;
    }
    if (twin &&
        (!same || (gpu_mem_dirty_since(same->gw, gva, same->size) && !gpu_mem_dirty_since(twin->gw, gva, twin->size))))
        same = twin;
    else
        twin = NULL; /* the same format was taken: the zone must not say a twin was used */
    SNX_ZONE_VALUE(z_memo, same ? (twin ? 2u : 1u) : 0u);
    SNX_ZONE_END(z_memo);
    if (same) return tex_check(same, gva);
    if (!format_samples(f.vk)) return NULL;
    /* this texture's levels in one layer; the layers before the last one take their whole stride. Its levels from the
       base level on, of the base level's size and blocks: of the size of level 0 (gw, gh), a view of one level of a
       128x128 cube's mip chain took the bytes of a 128x128 level from that level's start in each layer, which reached
       over the next levels, and loaded each again when another view wrote one of them */
    u64 sz = 0;
    u32 vw = w << ds_msaa_log2_x(msaa), vh = h << ds_msaa_log2_y(msaa);
    for (u32 l = 0; l < levels; l++) sz += bl ? bl_level_size(vw, vh, d3, &f, bh, bd, tile_w, l, NULL, NULL) : stride;
    sz += stride * (layers - 1);
    TexRuns runs = {0};
    int holes = 0;
    if (!gmem_host(gva, sz)) {
        gmmu_pieces(gva, sz, tex_run, &runs);
        holes = runs.mapped < sz;
    }
    /* ASTC that the GPU decodes and format.c leaves RGBA8 (astc_textures=1, or a 3D texture where the device has no 3D
       BC7 images): encoded again as BC7 all the same, where the GPU samples BCn, when its mapping has holes. That is a
       game's sparse texture, as big as 68 layers of 8192x8192 with seven of them mapped, which as RGBA8 took more
       memory than the GPU had: 341 MB a mapped layer as RGBA8, which filled a 12 GB GPU, 85 as BC7 */
    if (f.conv == VKC_ASTC && g_vk.feat.textureCompressionBC &&
        (f.vk == VK_FORMAT_R8G8B8A8_UNORM || f.vk == VK_FORMAT_R8G8B8A8_SRGB) && holes)
        f.vk = f.vk == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_BC7_SRGB_BLOCK : VK_FORMAT_BC7_UNORM_BLOCK;
    /* astc_textures's Auto: BC4, BC5 or BC1 where its blocks hold no more (astc_by_kind). Bytes whose kind was read before
       (the memo, by their hash, which the change checks take below too: hashed here when the CPU reads them as one
       run, no byte of theirs the GPU's) go up straight in its format; the others as Auto holds one of unknown kind,
       their kind read on the GPU from the blocks the upload keeps (vk_tex_kind_frame) */
    int kind_unknown = 0, hashed = 0;
    u64 hash = 0, kind_memo_key = 0, kind_ns = 0;
    if (astc_by_kind(&f, vt, holes)) {
        const u64 started = plat_ns();
        u64 cpu = 0, owners = 0;
        kind_unknown = 1;
        if (gmmu_run(gva, sz, &cpu) == sz && !vk_uma_pending(gva, sz)) {
            gmem_need(gva, sz);
            if (!own_hash(cpu, sz, &owners)) {
                hash = mem_hash(gva, sz);
                hashed = 1;
                kind_memo_key =
                    kind_key(hash, w, h, d3, layers, levels, &f, bl, bh, bd, tile_w, pitch, stride, srgb, sz);
            }
        }
        const u32 slot = (u32)(kind_memo_key >> 52) & 4095;
        if (kind_memo_key && g_kind.memo[slot].key == kind_memo_key) {
            /* rare: the bytes' kind is known from an earlier texture, so no GPU read of their blocks */
            SNX_ZONE_T(z_kind, "vk mem astc kind memo", "%s", "memo hit, no GPU kind read");
            const int outcome = astc_kind_outcome(g_kind.memo[slot].kind, srgb, 0);
            kind_unknown = 0;
            vk_astc_kind_seen(outcome, plat_ns() - started, 0);
            if (astc_kind_vk(outcome, srgb) != VK_FORMAT_UNDEFINED) {
                LOG_LIMIT(32,
                          "vulkan: a %ux%ux%u ASTC %ux%u texture of %u levels holds %s, as its bytes did before: "
                          "held as %s\n",
                          w, h, layers, f.bw, f.bh, levels, vk_astc_kind_name(outcome),
                          astc_held_name(astc_kind_vk(outcome, srgb)));
                f.vk = astc_kind_vk(outcome, srgb);
            }
        }
        kind_ns = plat_ns() - started;
    }
    Surf* t =
        tex_create(gva, w, h, layers, d3, levels, vt, f, fkey, bl, bh, bd, tile_w, pitch, stride, msaa, holes, storage);
    if (!t) return NULL;
    t->size = sz;
    if (kind_unknown && t->sparse) {
        vk_astc_kind_seen(VK_ASTC_KIND_UNREAD, kind_ns, 0);
    } else if (kind_unknown) {
        t->kind_key = kind_memo_key;
        t->kind_ns = kind_ns;
        kind_queue(t);
    }
    /* loaded whole, a pitch linear or an ASTC one takes its changes in pieces (an ASTC one's holes decode as memory's
       zero bytes do, as in its whole upload). One with memory only where it is mapped reads zeros in its holes, an
       ASTC one too: it is loaded a piece at a time */
    t->piecewise = holes && t->bl && (f.conv == VKC_NONE || t->bricks) && tex_can_piece(t);
    t->ww_epoch = vk_ww_epoch(); /* checked in this epoch: read before the hash, or the piecewise one's load */
    t->wseen = vk_ww_now();
    tex_written_since(t, gva, NULL); /* starts tracking it */
    t->wseen = vk_ww_now();
    t->gw = gpu_mem_generation();
    /* a piecewise one's stays 0: none of its bytes are read. A sparse one's is of its mapped runs */
    /* as vk_tex_note_writeback: a GPU write pending over its bytes is a change, and reading them to hash them waits */
    if (!t->piecewise) t->hash = hashed ? hash : vk_uma_pending(t->gva, t->size) ? 0 : tex_hash(t);
    t->checked = g_vk_present;
    t->next_check = g_vk_present + 4;
    const int loaded = t->piecewise ? tex_load_pieces(t) : tex_upload(t);
    /* statistics: one the cache evicted before is counted, with the memory its load bound. One the game asked for
       again within 300 presents of its eviction is one it uses now and then: a trim for headroom leaves it
       (vk_mem_trim) */
    const u32 back = vk_tex_made(t);
    t->came_back = back && back <= 300;
    return loaded ? t : NULL;
}

VkFormat vk_tex_view_format(const Surf* s, int srgb) { return s->f.depth ? s->f.vk : vk_srgb_as(s->f.vk, srgb); }

const char* vk_view_type_name(VkImageViewType type) {
    static const char* const name[] = {"1D", "2D", "3D", "cube", "1D array", "2D array", "cube array"};
    return (unsigned)type < sizeof name / sizeof name[0] ? name[type] : "unknown";
}

/* what a view of each image type can be: 2D images (render targets too) take 2D views, 3D ones a 3D view, cubes need 6
   square layers of an image made cube compatible, which a render target isn't */
const char* vk_tex_view_refusal(const Surf* s, VkImageViewType type) {
    int is3d = s->type == VK_IMAGE_VIEW_TYPE_3D;
    switch (type) {
        case VK_IMAGE_VIEW_TYPE_2D:
        case VK_IMAGE_VIEW_TYPE_2D_ARRAY: return is3d ? "a 3D image has no 2D view" : NULL;
        case VK_IMAGE_VIEW_TYPE_CUBE:
        case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY:
            if (is3d) return "a 3D image has no cube view";
            if (s->is_rt) return "a render target isn't made cube compatible";
            if (s->layers < 6) return "a cube needs 6 layers";
            if (s->w != s->h) return "a cube's faces are square";
            if (type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY && !g_vk.feat.imageCubeArray)
                return "the device has no cube arrays";
            return NULL;
        case VK_IMAGE_VIEW_TYPE_3D: return is3d ? NULL : "a 2D image has no 3D view";
        default: return "textures take no view of that type";
    }
}

static VkImageView tex_view(Surf* s, VkImageViewType type, int srgb, const VkComponentMapping* map, int stencil,
                            u32 levels, int storage) {
    if (vk_tex_view_refusal(s, type)) return VK_NULL_HANDLE;
    u32 layers = type == VK_IMAGE_VIEW_TYPE_2D_ARRAY     ? s->layers
                 : type == VK_IMAGE_VIEW_TYPE_CUBE       ? 6
                 : type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY ? s->layers / 6 * 6
                                                         : 1;
    VkFormat fmt = vk_tex_view_format(s, srgb);
    stencil = stencil && s->f.stencil;
    u64 key = (u64)type | (u64)map->r << 4 | (u64)map->g << 8 | (u64)map->b << 12 | (u64)map->a << 16 | (u64)fmt << 20 |
              (u64)stencil << 60 | (u64)(levels != s->levels) << 61 | (u64)(storage != 0) << 62;
    /* a texture whose finest levels have no memory (resident_floor) sampled no finer than its first with it */
    const u32 floor = !storage && s->lod_floor < levels ? s->lod_floor : 0;
    key |= (u64)floor << 51;
    for (int i = 0; i < s->nsv; i++)
        if (s->sv[i].key == key) return s->sv[i].v;
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                .image = s->img,
                                .viewType = type,
                                .format = fmt,
                                .components = *map,
                                .subresourceRange = {stencil      ? VK_IMAGE_ASPECT_STENCIL_BIT
                                                     : s->f.depth ? VK_IMAGE_ASPECT_DEPTH_BIT
                                                                  : VK_IMAGE_ASPECT_COLOR_BIT,
                                                     vk_surf_level0(s), levels, vk_surf_layer0(s), layers}};
    /* Explicit usage keeps a sampled sRGB view from inheriting the image's linear storage usage. */
    VkImageViewUsageCreateInfo vu = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
                                     .usage = storage ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT};
    vi.pNext = &vu;
    VkImageViewMinLodCreateInfoEXT ml = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_MIN_LOD_CREATE_INFO_EXT,
                                         .minLod = (float)floor};
    if (floor) vu.pNext = &ml;
    VkImageView v;
    if (!VK_OK(vk_image_view_create(g_vk.dev, &vi, NULL, &v))) return VK_NULL_HANDLE;
    if (s->nsv == (int)(sizeof s->sv / sizeof s->sv[0])) { /* full: drop the oldest */
        vk_defer_image(VK_NULL_HANDLE, 0, s->sv[0].v, VK_NULL_HANDLE);
        memmove(s->sv, s->sv + 1, sizeof s->sv - sizeof s->sv[0]);
        s->nsv--;
    }
    s->sv[s->nsv++] = (SurfView){key, v};
    return v;
}

VkImageView vk_tex_view(Surf* s, VkImageViewType type, int srgb, const VkComponentMapping* map, int stencil) {
    vk_shared_note(14);
    return tex_view(s, type, srgb, map, stencil, s->levels, 0);
}

VkImageView vk_tex_storage_view(Surf* s, VkImageViewType type) {
    const VkComponentMapping identity = {0};
    /* a hosted surface writes its host's image in place where that has storage usage, else an image of its own */
    if (s->host && !s->host->storage_capable && !vk_rt_own(s)) return VK_NULL_HANDLE;
    /* A storage descriptor exposes the first level selected by its TIC, not
       the entire sampled mip chain. Both views share the existing image. */
    return tex_view(s, type, 0, &identity, 0, 1, 1);
}

/* empty textures for slots whose texture is missing or doesn't match the shader: zero, or depth 1.0 for shadow
   samplers, which compare against depth formats only */
VkImageView vk_null_view(VkImageViewType type, int num, int ms) {
    static VkImageView views[2][8][4];
    static Surf* imgs[3][4]; /* [3D, or 2 multisampled][num] */
    if ((unsigned)type >= 8 || num < 0 || num > 3) return VK_NULL_HANDLE;
    if (num == 3 && type == VK_IMAGE_VIEW_TYPE_3D) num = 0; /* no 3D depth images (nor 3D shadow samplers) */
    ms = ms != 0;
    /* multisampled: 4 samples, which every format sampled as a color image has (sampledImageColorSampleCounts) */
    if (ms && (num == 3 || (type != VK_IMAGE_VIEW_TYPE_2D && type != VK_IMAGE_VIEW_TYPE_2D_ARRAY)))
        return VK_NULL_HANDLE;
    if (views[ms][type][num]) return views[ms][type][num];
    if (type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY && !g_vk.feat.imageCubeArray) return VK_NULL_HANDLE;
    int is3d = type == VK_IMAGE_VIEW_TYPE_3D;
    Surf* s = imgs[ms ? 2 : is3d][num];
    if (!s) {
        static const VkFormat fm[4] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_SINT,
                                       VK_FORMAT_D16_UNORM};
        s = calloc(1, sizeof *s);
        if (!s) return VK_NULL_HANDLE;
        s->w = s->h = s->sw = s->sh = s->levels = s->depth3d = 1;
        s->layers = is3d ? 1 : 6;
        s->msaa = ms ? DS_MSAA_2X2 : DS_MSAA_1X1;
        s->type = is3d ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        s->f = num == 3 ? (VkFmt){.vk = fm[3], .bpp = 2, .bw = 1, .bh = 1, .depth = 1}
                        : (VkFmt){fm[num], 4, 1, 1, 0, 0, (u8)(num != 0), 0, (u8)(num == 2)};
        s->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                .flags = is3d || ms ? 0 : VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT,
                                .imageType = is3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D,
                                .format = fm[num],
                                .extent = {1, 1, 1},
                                .mipLevels = 1,
                                .arrayLayers = s->layers,
                                .samples = vk_surf_samples(s),
                                .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
        DevMemWant aci = {.at = DM_DEVICE};
        if (!VK_OK(vk_devmem_image(&ii, &aci, &s->img, &s->mem))) {
            free(s);
            return VK_NULL_HANDLE;
        }
        vk_mem_track(s->mem, VK_OWN_TEXTURE);
        vk_render_end(); /* clears happen outside rendering passes */
        VkCommandBuffer cb = vk_cmd();
        vk_surf_use(cb, s, VK_LAYOUT(TRANSFER_DST_OPTIMAL), VK_PIPELINE_STAGE_2_CLEAR_BIT,
                    VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkImageSubresourceRange all = {vk_aspect(&s->f), 0, 1, 0, s->layers};
        if (num == 3) {
            VkClearDepthStencilValue farthest = {1.0f, 0}; /* not far: windef.h defines it away */
            rec_CmdClearDepthStencilImage(cb, s->img, VK_LAYOUT(TRANSFER_DST_OPTIMAL), &farthest, 1, &all);
        } else {
            VkClearColorValue z = {{0, 0, 0, 0}};
            rec_CmdClearColorImage(cb, s->img, VK_LAYOUT(TRANSFER_DST_OPTIMAL), &z, 1, &all);
        }
        vk_surf_use(cb, s, VK_LAYOUT(SHADER_READ_ONLY_OPTIMAL), VK_SAMPLED_STAGES,
                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        imgs[ms ? 2 : is3d][num] = s;
    }
    VkComponentMapping id = {0};
    views[ms][type][num] = vk_tex_view(s, type, 0, &id, 0);
    return views[ms][type][num];
}

int vk_tic_names_none(const u32* tic) { return vk_tic_empty(tic) || !vk_tic_format(tic[0], 0).bpp; }

/* The headers vk_null_header_first said: an open table twice the number it lists, so a lookup ends at an empty slot
   within a probe or two, as a draw asks for each slot it binds the null texture to */
enum { NULL_HEADERS_LISTED = 64, NULL_HEADERS_SLOTS = 2 * NULL_HEADERS_LISTED };
static struct {
    u64 said[NULL_HEADERS_SLOTS]; /* each header's address plus one (a pool may start at 0), 0 for none */
    u32 listed;
} g_null_headers;

int vk_null_header_first(u64 tic_at) {
    const u64 key = tic_at + 1;
    u32 at = (u32)((key * 0x9E3779B97F4A7C15ull) >> 57) & (NULL_HEADERS_SLOTS - 1);
    while (g_null_headers.said[at]) {
        if (g_null_headers.said[at] == key) return 0;
        at = (at + 1) & (NULL_HEADERS_SLOTS - 1);
    }
    if (g_null_headers.listed >= NULL_HEADERS_LISTED) {
        if (g_null_headers.listed == NULL_HEADERS_LISTED) {
            g_null_headers.listed++; /* said once */
            LOG("vulkan: %u headers that name no texture were each said once: the ones after them read the null "
                "texture too, unlisted\n",
                (unsigned)NULL_HEADERS_LISTED);
        }
        return 0;
    }
    g_null_headers.said[at] = key;
    g_null_headers.listed++;
    return 1;
}

void vk_null_headers_forget(void) { memset(&g_null_headers, 0, sizeof g_null_headers); }

Surf* vk_null_storage(VkImageViewType type, int kind, VkImageView* view) {
    /* a 2D image for the 2D and 2D array views, a 3D one for the 3D view; by kind, the format of the program's image
       (shader.h ShaderInfo.img): 0 float, 1 an atomic's R32ui, 2 unsigned, 3 signed */
    static Surf* imgs[2][4];
    static const VkFormat fm[4] = {VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_UINT, VK_FORMAT_R32_UINT, VK_FORMAT_R32_SINT};
    *view = VK_NULL_HANDLE;
    if (kind < 0 || kind > 3 ||
        (type != VK_IMAGE_VIEW_TYPE_2D && type != VK_IMAGE_VIEW_TYPE_2D_ARRAY && type != VK_IMAGE_VIEW_TYPE_3D))
        return NULL;
    int is3d = type == VK_IMAGE_VIEW_TYPE_3D;
    Surf* s = imgs[is3d][kind];
    if (!s) {
        s = calloc(1, sizeof *s);
        if (!s) return NULL;
        s->w = s->h = s->sw = s->sh = s->levels = s->depth3d = s->layers = 1;
        s->msaa = DS_MSAA_1X1;
        s->type = is3d ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        s->f = (VkFmt){.vk = fm[kind], .bpp = 4, .bw = 1, .bh = 1, .is_int = kind != 0, .sint = kind == 3};
        s->storage_capable = 1;
        s->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                .imageType = is3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D,
                                .format = fm[kind],
                                .extent = {1, 1, 1},
                                .mipLevels = 1,
                                .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
        DevMemWant aci = {.at = DM_DEVICE};
        if (!VK_OK(vk_devmem_image(&ii, &aci, &s->img, &s->mem))) {
            free(s);
            return NULL;
        }
        vk_mem_track(s->mem, VK_OWN_TEXTURE);
        vk_render_end(); /* clears happen outside rendering passes */
        VkCommandBuffer cb = vk_cmd();
        vk_surf_use(cb, s, VK_LAYOUT(TRANSFER_DST_OPTIMAL), VK_PIPELINE_STAGE_2_CLEAR_BIT,
                    VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkClearColorValue z = {{0, 0, 0, 0}};
        rec_CmdClearColorImage(cb, s->img, VK_LAYOUT(TRANSFER_DST_OPTIMAL), &z, 1, &all);
        imgs[is3d][kind] = s;
    }
    *view = vk_tex_storage_view(s, type);
    return *view ? s : NULL;
}

/* ------------------------------------------------------------ samplers */
static VkSamplerAddressMode wrap(u32 m) {
    switch (m) {
        case 0: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case 1: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case 2:
        case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case 3:
        case 6: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        case 5:
        case 7:
            /* an optional feature: without it mirrored repeat, the same over the first mirror */
            return g_vk.has_mirror_clamp ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE
                                         : VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    }
    return VK_SAMPLER_ADDRESS_MODE_REPEAT;
}

/* tsc[0] bit 9 compare, bits 10-12 the compare function; tsc[1] filters (gpu/vk/render.c forces nearest for integer
   textures and the compare mode the shader declares) */
int g_vk_anisotropy;
/* samplers by state, open addressed: a slot once filled never changes, its sampler stored last with release order,
   so vk_sampler_kept finds one with no lock (draw_batches=2's worker and renderer thread at once) */
#define SAMPLER_TAB 4096
typedef struct {
    u32 tsc[8];
    int raise, integer;
    _Atomic VkSampler s; /* stored last, with release: vk_sampler_kept reads it with no lock */
} SamplerSlot;
static SamplerSlot g_sampler_tab[SAMPLER_TAB];
static u32 sampler_home(const u32* tsc, int raise, int integer) {
    u32 hk = 2166136261u;
    for (int i = 0; i < 8; i++) hk = (hk ^ tsc[i]) * 16777619u;
    hk = (hk ^ (u32)(raise << 1 | integer)) * 16777619u;
    return hk & (SAMPLER_TAB - 1);
}
VkSampler vk_sampler_kept(const u32* tsc, int raise, int integer) {
    u32 j = sampler_home(tsc, raise, integer);
    for (u32 probe = 0; probe < SAMPLER_TAB; probe++, j = (j + 1) & (SAMPLER_TAB - 1)) {
        const VkSampler s = atomic_load_explicit(&g_sampler_tab[j].s, memory_order_acquire);
        if (!s) return VK_NULL_HANDLE;
        if (!memcmp(g_sampler_tab[j].tsc, tsc, 32) && g_sampler_tab[j].raise == raise &&
            g_sampler_tab[j].integer == integer)
            return s;
    }
    return VK_NULL_HANDLE;
}
VkSampler vk_sampler(const u32* tsc, int raise, int integer) {
    vk_shared_note(15);
    /* samplers are kept for good, and a device allows at least 4000 (maxSamplerAllocationCount): past 3072, a quarter
       of the table left free for probing, new sampler states get the first sampler made */
    enum { TAB = SAMPLER_TAB, MAX = 3072 };
    SamplerSlot* const tab = g_sampler_tab;
    static u32 n, ncustom;
    static VkSampler first;
    u32 j = sampler_home(tsc, raise, integer);
    for (u32 probe = 0; probe < TAB && atomic_load_explicit(&tab[j].s, memory_order_relaxed); probe++, j = (j + 1) & (TAB - 1))
        if (!memcmp(tab[j].tsc, tsc, 32) && tab[j].raise == raise && tab[j].integer == integer)
            return atomic_load_explicit(&tab[j].s, memory_order_relaxed);
    if (n >= MAX || atomic_load_explicit(&tab[j].s, memory_order_relaxed)) {
        LOG_LIMIT(1, "vulkan: more than %d sampler states: the others use the first one\n", MAX);
        return first;
    }
    TscFields sf;
    tsc_decode(tsc, &sf);
    u32 mag = sf.mag, min = sf.min, mip = sf.mip;
    float minl = (float)sf.min_lod / 256.f, maxl = (float)sf.max_lod / 256.f;
    float lb = (float)sf.lod_bias / 256.f, lbmax = g_vk.props.limits.maxSamplerLodBias;
    if (lb > lbmax) lb = lbmax;
    if (lb < -lbmax) lb = -lbmax;
    static const float aniso_lut[8] = {1, 2, 4, 6, 8, 10, 12, 16}; /* Ryujinx's SamplerDescriptor */
    u32 aniso = sf.anisotropy;
    float af = aniso_lut[aniso];
    /* anisotropy=N raises a mipmapped 2D texture's linear filtering (raise), a 3D scene's surfaces, to N. Nearest
       filtering (2D art, the HUD), samplers without a mip filter and depth compares (shadow maps) keep the game's */
    if (raise && (float)g_vk_anisotropy > af && min == 2 && mag == 2 && mip >= 2 && !sf.compare)
        af = (float)g_vk_anisotropy;
    /* tsc[1] bits 10-11: the least (1) or the greatest (2) of the texels the filter reads, not their weighted average
       (0), which vk_tex_bind_sampler leaves only where the view's format and the device take it */
    u32 reduction = sf.reduction;
    if (reduction == 3) {
        LOG_LIMIT(1, "vulkan: sampler reduction 3 names no mode: the texels are averaged\n");
        reduction = 0;
    }
    VkSamplerReductionModeCreateInfo rm = {.sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO,
                                           .reductionMode = reduction == 1 ? VK_SAMPLER_REDUCTION_MODE_MIN
                                                                           : VK_SAMPLER_REDUCTION_MODE_MAX};
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                              .magFilter = mag == 2 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                              .minFilter = min == 2 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                              .mipmapMode = mip == 3 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
                              .addressModeU = wrap(sf.wrap_u),
                              .addressModeV = wrap(sf.wrap_v),
                              .addressModeW = wrap(sf.wrap_p),
                              .mipLodBias = lb,
                              .anisotropyEnable = af > 1 && g_vk.feat.samplerAnisotropy,
                              .maxAnisotropy = af,
                              .compareEnable = sf.compare,
                              .compareOp = (VkCompareOp)sf.compare_op,
                              .minLod = minl,
                              .maxLod = mip <= 1 ? minl + 0.25f : maxl, /* no mip filter: the base level only */
                              .borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK}; /* set below */
    if (si.maxAnisotropy > g_vk.props.limits.maxSamplerAnisotropy)
        si.maxAnisotropy = g_vk.props.limits.maxSamplerAnisotropy;
    if (si.maxLod < si.minLod) si.maxLod = si.minLod;
    /* the border color: the TSC's four words as the texture's texels read, floats for a float view and integers for an
       integer one (nouveau writes the integer ones as their bits), as Vulkan's FLOAT or INT colors. A custom color
       takes one of the device's few custom-color samplers while there are any left, else the nearest built-in one */
    float bc[4];
    i32 bi[4];
    memcpy(bc, sf.border, 16);
    memcpy(bi, sf.border, 16);
    int black = integer ? !bi[0] && !bi[1] && !bi[2] : bc[0] == 0 && bc[1] == 0 && bc[2] == 0;
    int white = integer ? bi[0] == 1 && bi[1] == 1 && bi[2] == 1 : bc[0] == 1 && bc[1] == 1 && bc[2] == 1;
    int clear = integer ? !bi[3] : bc[3] == 0, opaque = integer ? bi[3] == 1 : bc[3] == 1;
    int custom = !((black && (clear || opaque)) || (white && opaque));
    VkSamplerCustomBorderColorCreateInfoEXT cb = {.sType =
                                                      VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    if (custom && (!g_vk.has_border_color || ncustom >= g_vk.border_color_max)) {
        float a = integer ? (float)bi[3] : bc[3];
        float lum = integer ? ((float)bi[0] + (float)bi[1] + (float)bi[2]) / 3 : (bc[0] + bc[1] + bc[2]) / 3;
        if (g_vk.has_border_color)
            LOG_LIMIT(1,
                      "vulkan: more than %u samplers with a border color of their own: the others take the nearest "
                      "of black or white\n",
                      g_vk.border_color_max);
        custom = 0;
        clear = !(a >= 0.5f); /* NaN: transparent, and black */
        black = !(lum >= 0.5f);
    }
    if (custom) {
        if (integer)
            memcpy(cb.customBorderColor.int32, bi, 16);
        else
            memcpy(cb.customBorderColor.float32, bc, 16);
        si.borderColor = integer ? VK_BORDER_COLOR_INT_CUSTOM_EXT : VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
        si.pNext = &cb;
    } else if (clear)
        si.borderColor = integer ? VK_BORDER_COLOR_INT_TRANSPARENT_BLACK : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    else if (black)
        si.borderColor = integer ? VK_BORDER_COLOR_INT_OPAQUE_BLACK : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    else
        si.borderColor = integer ? VK_BORDER_COLOR_INT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    if (reduction) {
        rm.pNext = si.pNext;
        si.pNext = &rm;
    }
    VkSampler s;
    if (!VK_OK(vk_sampler_create(g_vk.dev, &si, NULL, &s))) return VK_NULL_HANDLE;
    memcpy(tab[j].tsc, tsc, 32);
    tab[j].raise = raise;
    tab[j].integer = integer;
    atomic_store_explicit(&tab[j].s, s, memory_order_release); /* last: vk_sampler_kept reads the key after it */
    ncustom += custom;
    if (!n++) first = s;
    return s;
}

void vk_tex_frame(void) {
    /* surfaces whose pixels can be had again go once unused for twenty seconds and in 120 presents (a game at 6 frames
       a second kept 600 presents' worth, 100 seconds, of the targets it made every frame); textures come back from
       memory if they are needed again. Those whose pixels would be lost (vk_surf_reclaim) go before five minutes
       only under the budget's pressure (vk_mem_trim), and a target holding a draw a texture would take stays until
       then; a render target of them moves into system memory instead, or stays where the GPU has no memory of its
       own. The recency lists hand out the oldest first, so this costs what goes. The lossy pass looks every 600
       presents: it passes over the targets it keeps, and asking whether one holds such a draw can hash its memory.
       Render targets later ones drew all over hold nothing, nor do textures that took targets' pixels where later
       targets drew all over: every 30 presents those unused for a second and eight presents go (a game at a dynamic
       resolution makes its scene's targets again each frame, at moving offsets of its pool) */
    u32 before = vk_present_before(20000000000ull, 120);
    rt_copy_present();
    vk_surf_ended_frame(); /* those the game ended go sooner */
    vk_tex_refine_frame(); /* levels shed for room come back while there is some */
    vk_rt_sys_frame();     /* render targets moved into system memory, into the GPU's, first: they are drawn to */
    vk_tex_promote_frame(); /* and textures moved into system memory, into the GPU's */
    vk_surf_reclaim(VK_LRU_TEX, before, ~0ull, VK_RECLAIM_LOSSLESS);
    vk_surf_reclaim(VK_LRU_RT, before, ~0ull, VK_RECLAIM_LOSSLESS);
    if (g_vk_present % 30 == 0) {
        vk_rt_reclaim_superseded(vk_present_before(1000000000ull, 8), ~0ull);
        vk_tex_reclaim_superseded(vk_present_before(1000000000ull, 8), ~0ull);
    }
    if (g_vk_present % 600 == 0) {
        u32 lossy_before = vk_present_before(300000000000ull, 600);
        vk_surf_reclaim(VK_LRU_TEX, lossy_before, ~0ull, VK_RECLAIM_IDLE);
        vk_surf_reclaim(VK_LRU_RT, lossy_before, ~0ull, VK_RECLAIM_IDLE);
    }
}

/* s copied into t, both unchanged since: kept for t and one other texture, so two textures over one target don't
   copy it on each other's binds (a texture's upload generation is new even at an address reused) */
static int copied_into(const Surf* s, const Surf* t) {
    for (int i = 0; i < 2; i++)
        if (s->copied[i].t == t && s->copied[i].wgen == s->wgen && s->copied[i].tgen == t->wgen) return 1;
    return 0;
}
static void mark_copied(Surf* s, Surf* t) {
    t->takes++;
    tex_drawn(t, 1);
    vk_tex_took(t);
    if (s->copied[0].t != t) s->copied[1] = s->copied[0];
    s->copied[0].t = t;
    s->copied[0].wgen = s->wgen;
    s->copied[0].tgen = t->wgen;
}
/* Why tex_take_drawn takes no drawn target s for t: the first condition of its search that refuses s, NULL where s
   was taken. The search's last conditions (a level or layer at s's offset, and no guest write since s's draw) are
   not asked again here: vk_rt_drawn_fresh marks the target as one a texture feeds from */
static const char* take_refusal(const Surf* s, const Surf* t) {
    if (copied_into(s, t)) return NULL;
    if (s->msaa || t->msaa) return "multisampled";
    if (s->f.depth != t->f.depth || s->f.stencil != t->f.stencil || s->f.bpp != t->f.bpp)
        return "another format class (depth, stencil or texel bytes)";
    if (t->f.depth && s->f.vk != t->f.vk) return "another depth format";
    if ((s->sw != s->w || s->sh != s->h) && !can_blit(s->f.vk)) return "scaled, in a format that takes no blit";
    if (t->type == VK_IMAGE_VIEW_TYPE_3D) return "a 3D texture's slices that its layout does not give";
    return "no level or layer at its offset, or guest memory written after its draw";
}
/* t, a texture that loads pieces in 8 presents in a row (tex_patch_count), named once: what its search for drawn
   targets over its memory found (the n targets d), or why there was none (why). An engine's or a target's write each
   frame loads its pieces from memory, where a drawn target would give them on the GPU (16 lines at most) */
static void take_say(Surf* t, Surf* const* d, int n, const char* why) {
    char line[320];
    size_t at = 0;
    int took = 0;
    t->take_said = 1;
    line[0] = 0;
    for (int i = 0; i < n; i++) {
        const char* no = take_refusal(d[i], t);
        took += !no;
        if (!no || at >= sizeof line - 1) continue;
        int w = snprintf(line + at, sizeof line - at, "%s %ux%u (format %d at %llx): %s", at ? ";" : "", d[i]->w,
                         d[i]->h, (int)d[i]->f.vk, (unsigned long long)d[i]->gva, no);
        if (w > 0) at += (size_t)w < sizeof line - at ? (size_t)w : sizeof line - at - 1;
    }
    if (!why && !n) why = "no render target drawn over its memory";
    if (why)
        LOG_LIMIT(16,
                  "vulkan: a %ux%ux%u texture (format %d at %llx) that loads pieces in each present takes no drawn "
                  "target: %s\n",
                  t->w, t->h, t->layers * t->depth3d, (int)t->f.vk, (unsigned long long)t->gva, why);
    else
        LOG_LIMIT(16,
                  "vulkan: a %ux%ux%u texture (format %d at %llx) that loads pieces in each present: %d render "
                  "target(s) drawn over its memory, %d taken; not taken:%s\n",
                  t->w, t->h, t->layers * t->depth3d, (int)t->f.vk, (unsigned long long)t->gva, n, took,
                  at ? line : " none");
}
/* the command buffer with s ready to be read from and t written to, by copies or blits */
static VkCommandBuffer copy_begin(Surf* s, Surf* t) {
    vk_render_end();
    VkCommandBuffer cb = vk_cmd();
    vk_surf_batch_begin(); /* the two barriers in one call */
    vk_surf_use(cb, s, VK_LAYOUT(TRANSFER_SRC_OPTIMAL),
                VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    vk_surf_use(cb, t, VK_LAYOUT(TRANSFER_DST_OPTIMAL),
                VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    vk_surf_batch_end();
    return cb;
}
/* the first count layers of s into t's level l at layer or Z slice dst, w x h: copied, or blitted from s's scaled
   size, nearest (sampling applies the texture's filter later). A blit into a 3D image takes one slice from layer 0, so
   a scaled s goes into slices one at a time (count 1: layered targets take vk_unscaled_image's way there). A blit
   converts formats where a copy keeps the bits, and makes no compressed texels: a scaled s of another format than t's,
   or one t's format can't take by blits, is blitted down to an image of its own format at the guest's size, whose bits
   a copy then takes. 0 when that image can't be made */
static int copy_layers(VkCommandBuffer cb, Surf* s, Surf* t, u32 l, u32 dst, u32 count, u32 w, u32 h, int z) {
    /* a region takes one aspect: a depth target's depth, and its stencil in a second region when it has one */
    VkImageSubresourceLayers from = {t->f.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
                                     vk_surf_level0(s), vk_surf_layer0(s), z ? 1 : count};
    VkImageSubresourceLayers to = {from.aspectMask, l, z ? 0 : dst, z ? 1 : count};
    u32 regions = t->f.depth && t->f.stencil ? 2 : 1;
    i32 dz = z ? (i32)dst : 0;
    if (s->sw == s->w && s->sh == s->h) { /* layers into layers, or into as many slices */
        VkImageCopy c[2];
        from.layerCount = count;
        c[0] = (VkImageCopy){
            .srcSubresource = from, .dstSubresource = to, .dstOffset = {0, 0, dz}, .extent = {w, h, z ? count : 1}};
        c[1] = c[0];
        c[1].srcSubresource.aspectMask = c[1].dstSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        rec_CmdCopyImage(cb, s->img, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), t->img, VK_LAYOUT(TRANSFER_DST_OPTIMAL),
                         regions, c);
        return 1;
    }
    if (s->f.vk != t->f.vk || !can_blit(t->f.vk)) { /* a color format: depth takes its own format alone */
        DevMem mid_memory = 0;
        VkImage mid = vk_unscaled_image(s, count, &mid_memory);
        if (!mid) return 0;
        VkImageSubresourceLayers all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, count};
        VkImageBlit down = {.srcSubresource = all,
                            .srcOffsets = {{0, 0, 0}, {(i32)s->sw, (i32)s->sh, 1}},
                            .dstSubresource = all,
                            .dstOffsets = {{0, 0, 0}, {(i32)s->w, (i32)s->h, 1}}};
        VkImageCopy bits = {
            .srcSubresource = all, .dstSubresource = to, .dstOffset = {0, 0, dz}, .extent = {w, h, z ? count : 1}};
        vk_barrier(cb, mid, VK_IMAGE_ASPECT_COLOR_BIT, VK_PIPELINE_STAGE_2_NONE, 0, VK_IMAGE_LAYOUT_UNDEFINED,
                   VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_LAYOUT(TRANSFER_DST_OPTIMAL));
        rec_CmdBlitImage(cb, s->img, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), mid, VK_LAYOUT(TRANSFER_DST_OPTIMAL), 1,
                         &down, VK_FILTER_NEAREST);
        vk_barrier(cb, mid, VK_IMAGE_ASPECT_COLOR_BIT, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                   VK_LAYOUT(TRANSFER_DST_OPTIMAL), VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                   VK_LAYOUT(TRANSFER_SRC_OPTIMAL));
        rec_CmdCopyImage(cb, mid, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), t->img, VK_LAYOUT(TRANSFER_DST_OPTIMAL), 1,
                         &bits);
        vk_defer_image(mid, mid_memory, VK_NULL_HANDLE, VK_NULL_HANDLE); /* freed once the frame is done */
        return 1;
    }
    VkImageBlit b[2];
    b[0] = (VkImageBlit){.srcSubresource = from,
                         .srcOffsets = {{0, 0, 0}, {(i32)vk_sc(w), (i32)vk_sc(h), 1}},
                         .dstSubresource = to,
                         .dstOffsets = {{0, 0, dz}, {(i32)w, (i32)h, dz + 1}}};
    b[1] = b[0];
    b[1].srcSubresource.aspectMask = b[1].dstSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
    rec_CmdBlitImage(cb, s->img, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), t->img, VK_LAYOUT(TRANSFER_DST_OPTIMAL),
                     regions, b, VK_FILTER_NEAREST);
    return 1;
}

/* What tex_take_drawn took over the last 600 presents, from render targets and from storage image surfaces
   (vk_surf_stored), and what it left by reason (vk_tex_take_log) */
typedef struct {
    u64 targets, stored, format, scaled, no_place, stale, cut, cut_bytes;
    u64 searched, passed; /* tex_take_drawn's searches of the drawn targets, and those its range's generation passed over */
} TakeCounts;
static TakeCounts g_takes;
/* the subresource of t, a 2D texture or an array or cube, that s over its memory gives: level l of `count` layers from
   layer, lw x lh of t's texels or blocks, and the level's bytes in one layer */
typedef struct {
    u32 l, layer, count, lw, lh;
    u64 bytes;
} TakePlace;
static int take_place(const Surf* s, const Surf* t, TakePlace* at) {
    const u64 stride = t->layer_size, off = s->gva - t->gva;
    u32 layer = stride ? (u32)(off / stride) : 0;
    u64 rem = off - (u64)layer * stride, lo = 0;
    for (u32 l = 0; l < t->levels && layer < t->layers; l++) {
        u32 lw = t->w >> l ? t->w >> l : 1, lh = t->h >> l ? t->h >> l : 1;
        /* a compressed level in blocks, the target's texels. The copy's extent counts the target's texels, and
           the blocks over a level's edge are the level's */
        lw = (lw + t->f.bw - 1) / t->f.bw;
        lh = (lh + t->f.bh - 1) / t->f.bh;
        /* a block-linear level's rows take whole GOBs (64 bytes), so a target drawn as wide as them covers the
           level (a 120-texel depth pyramid level drawn 128 wide, a cube mip narrower than a GOB one GOB wide, a
           230-texel BC5 label's 58 blocks drawn 60 wide): only its left lw texels are the level's */
        int padded_row =
            t->bl && s->bl && (s->f.vk == t->f.vk || t->f.bw > 1) && s->w > lw &&
            ((u64)s->w * s->f.bpp + 63) / 64 == bl_level_gobs_x(lw * t->f.bpp, lh, 1, t->bh, t->bd, t->tile_w);
        u64 size = t->bl ? bl_level_size(t->w, t->h, 1, &t->f, t->bh, t->bd, t->tile_w, l, NULL, NULL) : t->size;
        if (rem == lo && (s->w == lw || padded_row) && s->h == lh) {
            /* a layered target spaced as the texture's layers fills as many of them as it has, at any level: one
               game draws each level of its reflection cube through a target of six layers a whole face apart,
               whose layer k is face k of that level (taken at level 0 alone, faces 1 to 5 of the blurred levels
               kept guest memory's bytes, and its shiny surfaces reflected noise) */
            u32 count = 1;
            if (s->layers > 1 && !s->volume && s->layer_size == stride) /* a volume's are GOB slices */
                count = s->layers < t->layers - layer ? s->layers : t->layers - layer;
            *at = (TakePlace){l, layer, count, lw, lh, size};
            return 1;
        }
        if (!t->bl) return 0;
        lo += size;
    }
    return 0;
}
/* texture a joins t (vk_tex_join) where a is one level of t's layers, of t's format and layer stride: the same bytes,
   which one image holds. Not a texture of its own pieces (sparse, bricks, holes), nor one t's image can't give its
   views (a cube's where t's image isn't cube compatible, a target's where t has no attachment usage) */
static void tex_join(Surf* a, Surf* t) {
    TakePlace at;
    if (a == t || a->host || t->host || a->is_rt || t->is_rt || !t->img || a->levels != 1 || a->msaa || t->msaa ||
        a->f.vk != t->f.vk || a->f.conv || t->f.conv || !a->bl || !t->bl || a->sparse || t->sparse || a->bricks ||
        t->bricks || a->piecewise || t->piecewise || a->type == VK_IMAGE_VIEW_TYPE_3D ||
        t->type == VK_IMAGE_VIEW_TYPE_3D || a->bc7_later || t->bc7_later)
        return;
    if (!take_place(a, t, &at) || a->w != at.lw || a->h != at.lh || at.count != a->layers ||
        (a->layers > 1 && a->layer_size != t->layer_size))
        return;
    const int cube = a->type == VK_IMAGE_VIEW_TYPE_CUBE || a->type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    if ((cube && !(t->layers >= 6 && t->w == t->h)) || (a->hosted && !t->att_capable)) return;
    vk_tex_join(a, t, at.l, at.layer);
}
/* no newer guest memory over what s gives t at `at` (vk_rt_drawn_fresh): only the level's own bytes in each layer
   are asked: a target of a taller block height than the level's spans the face's other levels
   after it, which a dispatch writes as storage images after the faces' draws (one game's reflection cubes refused
   every face so, and loaded them from memory in each present) */
static int take_fresh(Surf* s, const Surf* t, const TakePlace* at) {
    for (u32 k = 0; k < at->count; k++)
        if (!vk_rt_drawn_fresh_in(s, (u64)k * t->layer_size, at->bytes)) return 0;
    return 1;
}
/* p without its bytes [a, b) */
static void pieces_cut(TexPieces* p, u64 a, u64 b) {
    TexPieces q;
    q.count = 0, q.all = 0;
    for (u32 i = 0; i < p->count; i++) {
        u64 at = p->piece[i].at, end = at + p->piece[i].n;
        if (end <= a || at >= b) {
            pieces_add(&q, at, end - at);
            continue;
        }
        if (at < a) pieces_add(&q, at, a - at);
        if (end > b) pieces_add(&q, b, end - b);
    }
    *p = q;
}
/* the pieces of p that a drawn target or a stored surface over t gives, fresh, out of p. tex_take_drawn
   copies them after the check on the GPU, so their bytes in memory (a storage image's publish, a target's write-back
   for it) are not loaded on the way. It asks what tex_take_drawn asks, of 2D textures, arrays and cubes alone */
static void take_cover(Surf* t, TexPieces* p) {
    if (p->all || !p->count || t->is_rt || (t->f.conv && !t->f.depth) || t->msaa || t->type == VK_IMAGE_VIEW_TYPE_3D)
        return;
    /* the bytes of each layer past its levels hold no texel: a page that a level's publish stamped can end in them, and
       a piece left there loaded bytes that no texel reads, and gave the texture a new wgen (tex_patch) */
    if (t->bl && t->layers > 1) {
        u64 end = 0;
        for (u32 l = 0; l < t->levels; l++)
            end += bl_level_size(t->w, t->h, 1, &t->f, t->bh, t->bd, t->tile_w, l, NULL, NULL);
        for (u32 k = 0; k < t->layers && end < t->layer_size; k++)
            pieces_cut(p, (u64)k * t->layer_size + end, (u64)(k + 1) * t->layer_size);
    }
    Surf* small[64];
    Surf** d = small;
    int n = vk_rt_drawn_in(t->gva, t->gva + t->size, d, 64);
    if (n > 64) { /* a cube's levels as storage surfaces: 6 faces and 36 levels in one game's */
        d = malloc((size_t)n * sizeof *d);
        if (d)
            n = vk_rt_drawn_in(t->gva, t->gva + t->size, d, n);
        else
            d = small, n = 64; /* the ones past those load from memory, as before */
    }
    for (int i = 0; i < n; i++) {
        Surf* s = d[i];
        /* its own image, written in place. A target t hosts draws into t's image too, and its fresh pixels are there:
           memory's bytes under it are not loaded over them (docs/dev/one-image.md) */
        if (s == t || (s->img == t->img && s->host != t)) continue;
        TakePlace at;
        if (s->f.depth != t->f.depth || s->f.stencil != t->f.stencil || s->f.bpp != t->f.bpp ||
            (t->f.depth && s->f.vk != t->f.vk) || s->msaa || ((s->sw != s->w || s->sh != s->h) && !can_blit(s->f.vk)) ||
            !take_place(s, t, &at) || !take_fresh(s, t, &at))
            continue;
        const u64 off = s->gva - t->gva;
        u64 before = 0, after = 0;
        for (u32 j = 0; j < p->count; j++) before += p->piece[j].n;
        for (u32 k = 0; k < at.count; k++)
            pieces_cut(p, off + (u64)k * t->layer_size, off + (u64)k * t->layer_size + at.bytes);
        for (u32 j = 0; j < p->count; j++) after += p->piece[j].n;
        g_takes.cut++;
        g_takes.cut_bytes += before - after;
    }
    if (d != small) free(d);
}
void vk_tex_take_counts(u64 out[8]) {
    const TakeCounts* c = &g_takes;
    const u64 v[8] = {c->targets, c->stored, c->format, c->scaled, c->no_place, c->stale, c->cut, c->cut_bytes};
    memcpy(out, v, sizeof v);
}
void vk_tex_take_log(void) {
    LOG("vulkan: textures took %llu drawn targets and %llu storage image surfaces on the GPU over the last 600 "
        "presents, and loads of pieces left out %llu KB that %llu of those give; not taken: %llu of another format "
        "class, %llu scaled in a format that takes no blit, %llu at no level or layer, %llu with newer guest memory\n",
        (unsigned long long)g_takes.targets, (unsigned long long)g_takes.stored,
        (unsigned long long)(g_takes.cut_bytes >> 10), (unsigned long long)g_takes.cut,
        (unsigned long long)g_takes.format, (unsigned long long)g_takes.scaled, (unsigned long long)g_takes.no_place,
        (unsigned long long)g_takes.stale);
    LOG("vulkan: searches for drawn targets over a texture over the last 600 presents: %llu made, %llu passed over as no "
        "target over the texture's range changed\n",
        (unsigned long long)g_takes.searched, (unsigned long long)g_takes.passed);
    g_takes = (TakeCounts){0};
    if (g_vk.has_unified_layouts) {
        static u64 was[2];
        u64 hosted, unhosted;
        vk_rt_host_counts(&hosted, &unhosted);
        LOG("vulkan: render targets made views of a texture's image over the last 600 presents: %llu, given images of "
            "their own again %llu\n",
            (unsigned long long)(hosted - was[0]), (unsigned long long)(unhosted - was[1]));
        was[0] = hosted, was[1] = unhosted;
    }
    static u64 skipped_was;
    const u64 skipped = vk_rt_reloads_skipped();
    LOG("vulkan: render targets a clear writes whole, not loaded from memory over the last 600 presents: %llu\n",
        (unsigned long long)(skipped - skipped_was));
    skipped_was = skipped;
}
/* a texture whose layers, levels or 3D slices were drawn as render targets of their own is copied from those targets
   on the GPU: they are never written back to its memory. Only a target matching one subresource (or, layered, the
   layers from one), whose backing memory has not been overwritten since its draw. Generated textures can be first
   sampled several frames later. Targets are never block compressed, but a compressed texture takes a target whose
   texels are as many bytes as its blocks, a texel for a block: a game compressing on the GPU draws the blocks so (one
   game's text labels, BC5 drawn as RGBA32UI) */
/* The level a drawn target's pixels go into gets its memory back, where the texture samples from a coarser one (made
   at half its resolution, or shed since): 1 when the level has memory. No trim inside it, as the search holds the
   targets it found. A level between it and the floor it had has memory and no texels then: the texture loads again at
   its next use, and takes its targets again */
static int take_level_back(Surf* t, u32 level) {
    if (!t->sparse) return 0;
    const u32 had = t->lod_floor;
    g_bind_no_trim = 1;
    t->lod_floor = level;
    const int r = tex_bind_at(t, 0);
    g_bind_no_trim = 0;
    if (r < 0) t->lod_floor = had; /* nothing was bound */
    if (t->lod_floor > level) return 0;
    if (had > level + 1) t->upload_valid = 0;
    return 1;
}
/* the drawn targets a texture did not take for want of memory in their level, so far */
static u64 g_takes_unbound;
u64 vk_tex_take_unbound(void) { return g_takes_unbound; }
/* The copies of a search are the runtime's own work, one stretch a search (stamp.c): the console's GPU samples the
   target's memory where it is. Opened at the search's first copy, so a search that copies nothing writes no mark: a
   racing game's race took 139 targets a present, 0.96 ms of the 13.7 ms its GPU timer read */
static void take_stretch(int* open) {
    if (*open) return;
    vk_stamp_runtime_begin();
    *open = 1;
}
static void tex_take_drawn(Surf* t) {
    /* a storage surface its texture hosts: what it takes is its host's to take, into the host's image */
    if (t && t->host) {
        tex_take_drawn(t->host);
        return;
    }
    /* a converted format's texels differ from its host image's, but a depth texture takes its targets' host images
       as they are (the same format, below): D24S8's guest packing is converted only when it is loaded from memory */
    if (!t || t->is_rt || (t->f.conv && !t->f.depth)) {
        if (t && t->patch_run >= 8 && !t->take_said)
            take_say(t, NULL, 0, t->is_rt ? "it is a render target" : "its format is converted on the GPU");
        return;
    }
    /* nothing over it changed since its last search left nothing it could take, and it wasn't loaded again */
    u64 gen = vk_rt_take_gen();
    if (t->take_gen == gen && t->take_wgen == t->wgen) return;
    /* the count moved, but no target over this texture's range changed (ADDR_GENS_TAKE): nothing new to take. Read
       before the search, so that a change during it moves the sum the next call compares */
    u32 rgen = 0;
    const int rgen_ok = addr_gens_read(ADDR_GENS_TAKE, t->gva, t->size, &rgen);
    if (rgen_ok && t->take_rgen_ok && t->take_rgen == rgen && t->take_wgen == t->wgen) {
        g_takes.passed++;
        return;
    }
    g_takes.searched++;
    int settled = 1; /* every target found was taken, or can't be until a draw or a write moves the count */
    Surf* small[32];
    Surf** d = small;
    u64 stride = t->layer_size;
    u64 hi = t->gva + t->size;
    int stretch = 0; /* a copy of this search opened the runtime's stretch (take_stretch) */
    int n = vk_rt_drawn_in(t->gva, hi, d, 32);
    if (n > 32) {
        d = malloc((size_t)n * sizeof *d);
        if (d)
            n = vk_rt_drawn_in(t->gva, hi, d, n);
        else {
            d = small;
            n = 32;
            settled = 0; /* the targets past the first 32 weren't looked at */
        }
    }
    for (int i = 0; i < n; i++) {
        Surf* s = d[i];
        /* depth targets feed depth textures of the same host format, with their stencil when it has one (a depth
           pyramid of a D24S8 target: one game's lighting samples it with all its levels) */
        /* a multisampled target read as a single-sampled texture of its samples' size, the guest's layout of them
           (gpu/vk/msaa.c: a program resolving the samples itself): each layer's samples unpacked into that layout and
           copied into the texture's first level. A multisampled texture takes nothing of targets: memory has them */
        if (s->msaa && !t->msaa && s->gva == t->gva && t->type != VK_IMAGE_VIEW_TYPE_3D && !t->f.depth && !s->f.depth &&
            t->f.bw == 1 && s->f.bpp == t->f.bpp && t->w == s->w << ds_msaa_log2_x(s->msaa) &&
            t->h == s->h << ds_msaa_log2_y(s->msaa) && (s->layers == 1 || s->layer_size == stride) && vk_ms_moves(s) &&
            !copied_into(s, t) && vk_rt_drawn_fresh(s)) {
            u32 count = s->layers < t->layers ? s->layers : t->layers;
            take_stretch(&stretch);
            vk_render_end();
            VkCommandBuffer cb = vk_cmd();
            for (u32 k = 0; k < count; k++) {
                VkImage grid = vk_ms_unpack(cb, s, k, 0, t->h);
                if (!grid) {
                    settled = 0;
                    break;
                }
                vk_surf_use(cb, t, VK_LAYOUT(TRANSFER_DST_OPTIMAL), VK_PIPELINE_STAGE_2_COPY_BIT,
                            VK_ACCESS_2_TRANSFER_WRITE_BIT);
                VkImageCopy c = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                 .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, k, 1},
                                 .extent = {t->w, t->h, 1}};
                rec_CmdCopyImage(cb, grid, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), t->img,
                                 VK_LAYOUT(TRANSFER_DST_OPTIMAL), 1, &c);
            }
            mark_copied(s, t);
            continue;
        }
        /* the texture's own image, which a storage view of a level of it wrote in place: nothing to take */
        /* a target hosted in another texture a that is one level of layers of t (one game samples each cube of its
           reflections alone and in an array of the cubes): a joins t as a view of its image, with its targets, and
           neither copies them again each frame (docs/dev/one-image.md) */
        if (s->host && s->host != t && !s->host->is_rt) tex_join(s->host, t);
        if (copied_into(s, t) || s == t || s->img == t->img) continue;
        if (s->f.depth != t->f.depth || s->f.stencil != t->f.stencil || s->f.bpp != t->f.bpp ||
            (t->f.depth && s->f.vk != t->f.vk) || s->msaa || t->msaa) {
            g_takes.format++;
            continue;
        }
        /* a scaled target is blitted to the guest's size, into the texture or an image of its own format first
           (copy_layers): one its format can't be blitted from stays */
        int scaled = s->sw != s->w || s->sh != s->h;
        if (scaled && !can_blit(s->f.vk)) {
            g_takes.scaled++;
            continue;
        }
        u64 off = s->gva - t->gva;
        if (t->type == VK_IMAGE_VIEW_TYPE_3D) {
            if (t->f.depth) continue;
            /* a hosted target, read as level 0 of its own image here: given one first (docs/dev/one-image.md) */
            if (s->host && !vk_rt_own(s)) continue;
            /* A layered color target can be sampled as a 3D texture at the same address. Its slices only exist in
               the host image: guest memory is not updated by draws. Each array layer goes to the matching Z slice */
            /* Its layers are the texture's slices when they are GOB slices (a volume) or lie inside the texture. A
               target over the texture's first slice with layers a whole texture apart (one game's colour grading
               table, slice 0 drawn through it and the others through targets of their own) holds the first slice
               alone: it is taken as that slice below */
            if (s->layers > 1 && off == 0 && s->w == t->w && s->h == t->h && s->layers >= t->depth3d &&
                (s->volume || s->layer_size * (t->depth3d - 1) < t->size) && s->f.vk == t->f.vk &&
                vk_rt_drawn_fresh(s)) {
                /* a blit can't take array layers into a 3D image's slices, only a copy can: scaled, the layers
                   are blitted down to an array at the guest's size first, and copied into the slices from there */
                DevMem mm = 0;
                VkImage mid = scaled ? vk_unscaled_image(s, t->depth3d, &mm) : VK_NULL_HANDLE;
                if (scaled && !mid) {
                    settled = 0;
                    continue;
                }
                take_stretch(&stretch);
                VkCommandBuffer cb = copy_begin(s, t);
                if (scaled) {
                    VkImageSubresourceLayers all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, t->depth3d};
                    VkImageBlit b = {.srcSubresource = all,
                                     .srcOffsets = {{0, 0, 0}, {(i32)vk_sc(t->w), (i32)vk_sc(t->h), 1}},
                                     .dstSubresource = all,
                                     .dstOffsets = {{0, 0, 0}, {(i32)t->w, (i32)t->h, 1}}};
                    vk_barrier(cb, mid, VK_IMAGE_ASPECT_COLOR_BIT, VK_PIPELINE_STAGE_2_NONE, 0,
                               VK_IMAGE_LAYOUT_UNDEFINED, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                               VK_LAYOUT(TRANSFER_DST_OPTIMAL));
                    rec_CmdBlitImage(cb, s->img, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), mid,
                                     VK_LAYOUT(TRANSFER_DST_OPTIMAL), 1, &b, VK_FILTER_NEAREST);
                    vk_barrier(cb, mid, VK_IMAGE_ASPECT_COLOR_BIT, VK_PIPELINE_STAGE_2_BLIT_BIT,
                               VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_LAYOUT(TRANSFER_DST_OPTIMAL),
                               VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                               VK_LAYOUT(TRANSFER_SRC_OPTIMAL));
                    /* layer z into slice z, all in one region */
                    VkImageCopy c = {.srcSubresource = all,
                                     .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                     .extent = {t->w, t->h, t->depth3d}};
                    rec_CmdCopyImage(cb, mid, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), t->img,
                                     VK_LAYOUT(TRANSFER_DST_OPTIMAL), 1, &c);
                    vk_defer_image(mid, mm, VK_NULL_HANDLE, VK_NULL_HANDLE); /* freed once the frame is done */
                } else
                    copy_layers(cb, s, t, 0, 0, t->depth3d, t->w, t->h, 1);
                mark_copied(s, t);
                continue;
            }
            /* A 3D block-linear texture can be built a Z slice at a time through 2D targets. The target may be
               wider than the texture: its rows include the 64-byte GOB padding of a narrow slice. A compressed
               texture takes them as the 2D levels below do, a texel for a block: one game compresses an effect's
               noise volumes into BC4 a slice at a time, each drawn as a 16x16 RGBA16UI target over a 64x64 slice */
            if (!t->bl || !s->bl || (s->f.vk != t->f.vk && t->f.bw == 1)) continue;
            u64 lo = 0;
            for (u32 l = 0; l < t->levels; l++) {
                u32 lw = t->w >> l ? t->w >> l : 1, lh = t->h >> l ? t->h >> l : 1;
                u32 ld = t->depth3d >> l ? t->depth3d >> l : 1, lbh, lbd;
                u64 size = bl_level_size(t->w, t->h, t->depth3d, &t->f, t->bh, t->bd, t->tile_w, l, &lbh, &lbd);
                /* a compressed level in blocks, the target's texels (the copy's extent counts those) */
                lw = (lw + t->f.bw - 1) / t->f.bw;
                lh = (lh + t->f.bh - 1) / t->f.bh;
                u32 rowb = lw * t->f.bpp, gobs_x = bl_level_gobs_x(rowb, lh, ld, t->bh, t->bd, t->tile_w);
                u32 blocks_y = ((lh + 7) / 8 + (1u << lbh) - 1) >> lbh;
                /* A block is one GOB wide, 2^lbh high and 2^lbd deep, its GOBs Y first and then Z, and the blocks of
                   a level go X, then Y, then Z. So slice z's first GOB is at block z >> lbd's depth plane, z & (2^lbd
                   - 1) GOB columns of 2^lbh into the first block: slices 512 << lbh bytes apart inside a depth plane,
                   a plane (slab) apart across them. Without block depth that is a slice after another */
                u64 slab = (u64)gobs_x * blocks_y * (512ull << (lbh + lbd)), step = 512ull << lbh;
                u32 sbh;
                u64 source_size = bl_level_size(s->w, s->h, 1, &s->f, s->bh, 0, 0, 0, &sbh, NULL);
                if (off >= lo && off - lo < size && (off - lo) % slab % step == 0 &&
                    (off - lo) % slab / step < (1u << lbd) && s->w >= lw && s->h == lh && sbh == lbh &&
                    (lbd || source_size == slab) && vk_rt_drawn_fresh(s)) {
                    u64 z = ((off - lo) / slab << lbd) + (off - lo) % slab / step;
                    if (z < ld) {
                        take_stretch(&stretch);
                        if (copy_layers(copy_begin(s, t), s, t, l, (u32)z, 1, lw, lh, 1))
                            mark_copied(s, t);
                        else
                            settled = 0;
                        break;
                    }
                }
                lo += size;
            }
            continue;
        }
        TakePlace at;
        if (!take_place(s, t, &at)) {
            g_takes.no_place++;
            continue;
        }
        if (!take_fresh(s, t, &at)) { /* newer guest memory at this address takes precedence */
            g_takes.stale++;
            continue;
        }
        if (at.l < t->lod_floor && !take_level_back(t, at.l)) {
            /* a copy into it would go nowhere: said, and tried again at the texture's next bind */
            g_takes_unbound++;
            LOG_LIMIT(8,
                      "vulkan: the %ux%u render target at %llx is not taken into level %u of the %ux%u texture of %u "
                      "levels at %llx: the texture is sampled from level %u on and its level %u found no memory\n",
                      s->w, s->h, (unsigned long long)s->gva, at.l, t->w, t->h, t->levels, (unsigned long long)t->gva,
                      t->lod_floor, at.l);
            settled = 0;
            continue;
        }
        take_stretch(&stretch);
        if (copy_layers(copy_begin(s, t), s, t, at.l, at.layer, at.count, at.lw, at.lh, 0)) {
            mark_copied(s, t);
            /* the last take of it: from now on it draws into t's image (docs/dev/one-image.md). Its format, its
               scale, the level's size and the layers it covers whole; t whole in memory, not sparse */
            /* not a texture with holes in its mapping (piecewise, sparse or not): its loads clear the image first */
            /* A storage surface too (a dispatch's image over a level or layer of t): its writes go into t's image, where
               t has storage usage, and its loads and takes are t's */
            const int fits = !t->sparse && !t->bricks && !t->piecewise && !s->host && !s->hosted && !s->msaa &&
                             !(s->gva >> 63) && s->sw == s->w && s->sh == s->h && !s->volume && s->bl &&
                             s->f.vk == t->f.vk && s->w >= at.lw &&
                             s->w * s->f.bpp <= ((at.lw * s->f.bpp + 63) & ~63u) && s->h == at.lh &&
                             at.count == s->layers && t->img;
            const int storage = !s->is_rt && t->storage_capable && s->levels == 1 && !s->sparse && !s->bricks &&
                                !s->piecewise && !s->f.conv && s->type != VK_IMAGE_VIEW_TYPE_3D;
            if (fits && ((s->is_rt && t->att_capable) || storage)) vk_rt_host(s, t, at.l, at.layer);
            if (s->is_rt)
                g_takes.targets++;
            else
                g_takes.stored++;
        } else
            settled = 0;
    }
    if (stretch) vk_stamp_runtime_end();
    if (t->patch_run >= 8 && !t->take_said) take_say(t, d, n, NULL);
    if (d != small) free(d);
    if (settled && vk_rt_take_gen() == gen) {
        t->take_gen = gen;
        t->take_wgen = t->wgen;
        t->take_rgen = rgen;
        t->take_rgen_ok = (u8)rgen_ok;
    }
}
/* What the textures looked up since the last call were, as bits beside vk_buf_sources': 256 one with no memory of its
   own (sparse, or bound in pieces), 512 one whose memory is not in the GPU's heap, 1024 a 3D one. Kept only with
   vk_checkpoints, whose report of a stopped GPU names them for the draw it stopped in (record.c) */
static _Thread_local u32 g_tex_tags; /* each thread's draws' */
u32 vk_tex_tags(void) {
    u32 s = g_tex_tags;
    g_tex_tags = 0;
    return s;
}
static void tex_tag(const Surf* t) {
    if (!t || !g_vk.has_nv_checkpoints) return;
    if (t->type == VK_IMAGE_VIEW_TYPE_3D) g_tex_tags |= 1024;
    if (!t->mem) {
        g_tex_tags |= 256;
        return;
    }
    DevMemInfo info;
    vk_devmem_info(t->mem, &info);
    if ((int)vk_devmem_props()->memoryTypes[info.type].heapIndex != vk_mem_heap()) g_tex_tags |= 512;
}
Surf* vk_tex_from_tic(const u32* tic) {
    Surf* t = tex_from_tic(tic, 0, TEX_SAMPLED);
    tex_take_drawn(t);
    tex_tag(t);
    return t;
}
Surf* vk_tex_from_tic_storage(const u32* tic) {
    Surf* t = tex_from_tic(tic, 0, TEX_STORAGE);
    tex_take_drawn(t);
    return t;
}
Surf* vk_tex_from_tic_guest(const u32* tic, int raw) {
    Surf* t = tex_from_tic(tic, raw, TEX_GUEST);
    tex_take_drawn(t);
    return t;
}
/* vk_tex_recheck for a resolve ahead of the renderer thread (prep.c): only the quiet check, which reads, and a
   texture that has nothing to take from the targets over it. Anything more fails the resolve, and the renderer
   thread checks the texture itself */
static Surf* tex_recheck_ahead(Surf* t) {
    int why = 0;
    if (atomic_load_explicit(&g_cs_any, memory_order_relaxed) &&
        vk_compute_pending_held(t->gva, t->layer_size * t->layers)) {
        gpu_spec_fail("a texture under compute results");
        return t;
    }
    if (!t->quiet || !t->upload_valid || !quiet_own(t, t->gva, &why)) {
        gpu_spec_fail("a texture to check in full");
        return t;
    }
    g_tex_checks.checks++;
    g_tex_checks.quiet++;
    if (!(!t->is_rt && !(t->f.conv && !t->f.depth)) || (t->take_gen == vk_rt_take_gen() && t->take_wgen == t->wgen))
        return t;
    gpu_spec_fail("a texture to take from a target");
    return t;
}
Surf* vk_tex_recheck(Surf* t) {
    vk_shared_note(13);
    g_tex_checks.rechecks++;
    if (gpu_spec()) return tex_recheck_ahead(t);
    if (atomic_load_explicit(&g_cs_any, memory_order_relaxed)) vk_compute_mem_need(t->gva, t->layer_size * t->layers);
    t = tex_check(t, t->gva);
    tex_take_drawn(t);
    return t;
}
Surf* vk_tex_from_tic_raw(const u32* tic) {
    Surf* t = tex_from_tic(tic, 1, TEX_SAMPLED);
    tex_take_drawn(t);
    return t;
}
