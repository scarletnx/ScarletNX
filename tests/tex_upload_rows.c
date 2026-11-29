/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* tex_upload (vk/texture.c) from guest memory through the staging buffer and the GPU's deswizzles and conversions
   (a CPU model of them below, run as they are recorded, which checks the barriers around them) to the copies into
   the image, each copy's bytes checked against a walk of the block-linear layout byte by byte (bl_offset below): a
   level whose rows are whole 16-byte pieces, one whose rows end inside a piece, a 3D level with blocks of slices, mip
   levels, a level read through gmem_read, a pitch-linear level, a converted format, and a sparse texture's levels
   whose rows are whole tiles. No level takes a buffer of its size on the CPU. Levels past the allocation cap go in
   strips, each region checked where it lands, and an ASTC level's block rows reach vk_astc_upload strip by strip,
   deswizzled. BCn encoded again (an encoder's conversion) goes to the GPU in pieces, no submission holding more of its
   blocks than the shape bounds, each piece recorded into the command buffer recording then */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static size_t g_watch, g_big; /* allocations of g_watch bytes or more, while watched */
static void* counted_malloc(size_t n) {
    if (g_watch && n >= g_watch) g_big++;
    return malloc(n);
}
#define malloc counted_malloc
#pragma GCC diagnostic ignored "-Wmissing-field-initializers" /* texture.c builds without -Wextra */
#include "nx/gpu/vk/texture.c"
#undef malloc
#include "nx/hle/services/nvdrv.h" /* gmmu_pieces, and g_mem, which the stubs below stand in for */
#include "nx/memory/mem.h"

static unsigned checks;
#define CHECK(x)                                                                                                       \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(x)) {                                                                                                    \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                                                    \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

/* ------------------------------------------------ guest memory and the staging ring */
#define GVA   0x100000ull
#define GUEST (4u << 20)
static u8 guest[GUEST];
static u64 guest_end = GVA + GUEST; /* gmem_ptr's view ends here: a level past it reads through gmem_read */
u8* gmem_ptr(u64 gva, u64 size) {
    if (gva < GVA || gva + size > guest_end) return NULL;
    return guest + (gva - GVA);
}
int gmem_read(u64 gva, void* dst, u64 size) {
    for (u64 i = 0; i < size; i++) ((u8*)dst)[i] = gva + i >= GVA && gva + i < guest_end ? guest[gva + i - GVA] : 0;
    return 0;
}
/* nothing is GPU-owned here: vk_guest_read reads guest memory as gmem_read does, into staging */
OwnState g_own;
void vk_guest_read(u64 gva, u64 size, u8* host, VkBuffer buf, u64 at) {
    (void)buf, (void)at;
    gmem_read(gva, host, size);
}
/* A GPU result that holds guest bytes [at, at + len) (check_inplace_loads), as its buffer has them at device address
   RES_ADDR: the read notes the part of it in a range as a run to read in place, and leaves 0xEE in staging there, so
   a move that reads staging in its place loads bytes that differ from guest memory. None while len is 0 */
#define RES_ADDR 0x7700000000ull
static u64 stage_used; /* the staging ring's use, below */
static struct {
    u64 at, len;
    u32 reads; /* runs read in place by vk_bl_move_src */
} g_inres;
u32 vk_guest_read_inplace(u64 gva, u64 size, u8* host, VkBuffer buf, u64 at, VkInRun* runs, u32 max) {
    vk_guest_read(gva, size, host, buf, at);
    u64 o = gva - GVA, lo = o > g_inres.at ? o : g_inres.at;
    u64 hi = o + size < g_inres.at + g_inres.len ? o + size : g_inres.at + g_inres.len;
    if (!g_inres.len || lo >= hi || !max) return 0;
    CHECK((lo - o) % 16 == 0 && (hi - lo) % 16 == 0);
    memset(host + (lo - o), 0xEE, hi - lo);
    stage_used += 16; /* other staging since: the table's place shows the alignment it asked for */
    runs[0] = (VkInRun){(u32)((lo - o) >> 4), (u32)((hi - o) >> 4), RES_ADDR + (lo - g_inres.at)};
    return 1;
}
static u32 g_peeks;
void vk_guest_peek(u64 gva, void* dst, u64 size) {
    g_peeks++;
    gmem_read(gva, dst, size);
}
/* one GPU-owned range over every range asked, with this identity, while g_whole_tag isn't 0 */
static u64 g_whole_tag;
int vk_guest_owned_whole(u64 gva, u64 size, u64* tag) {
    (void)gva, (void)size;
    *tag = g_whole_tag;
    return g_whole_tag != 0;
}
/* no storage image publishes here: nothing is owned by one */
int vk_guest_owned_by(u64 gva, u64 size, u64 serial) {
    (void)gva, (void)size, (void)serial;
    return 0;
}
/* a texture with holes in its mapping (a virtual pool's, mapped a tile at a time): the runs g_map lists are what the
   GPU's page table maps, guest's bytes at the same offset (GP(cpu) is guest + cpu), and no texture is one host run */
u8* g_mem = guest;
static struct {
    u64 gva[8], n[8];
    u32 count;
} g_map;
static u32 g_walks; /* gmmu_pieces' calls */
void gmmu_pieces(u64 gva, u64 size, void (*fn)(void* ctx, u64 gva, u64 cpu, u64 n), void* ctx) {
    g_walks++;
    for (u32 i = 0; i < g_map.count; i++)
        if (g_map.gva[i] < gva + size && g_map.gva[i] + g_map.n[i] > gva)
            fn(ctx, g_map.gva[i], g_map.gva[i] - GVA, g_map.n[i]);
}
u8* gmem_host(u64 gva, u64 size) { return g_map.count ? NULL : gmem_ptr(gva, size); }
#define STAGE (8u << 20)
#define STAGE_BUF ((VkBuffer)(uintptr_t)0x5157)
#define SCRATCH_BUF ((VkBuffer)(uintptr_t)0x5C2A)
/* where the GPU's batch is (vk_bl_barrier below): 1 after the barrier before its dispatches, 2 after one after them;
   batch_moves since 1 */
static u32 bar_state, batch_moves;
static u8 stage[STAGE];
static u32 copy_bpp = 4, copy_bw = 1, copy_bh = 1; /* the texture's: the bytes of a copy's texel or block */
u8* vk_stage(u64 size, u64 align, VkBuffer* buf, u64* off) {
    u64 at = (stage_used + align - 1) & ~(align - 1);
    if (at + size > STAGE) return NULL;
    memset(stage + at, 0xA5, size); /* bytes the upload leaves alone show */
    stage_used = at + size;
    *buf = STAGE_BUF;
    *off = at;
    return stage + at;
}
u8* vk_stage_upload(u64 size, u64 align, VkBuffer* buf, u64* off) {
    return vk_stage(size, align, buf, off);
}
u8* vk_stage_guest_input(u64 gva, u64 source_size, u64 bytes, VkBuffer* buf, u64* off) {
    (void)gva; (void)source_size;
    return vk_stage_upload(bytes, vk_stage_align(), buf, off);
}
u64 vk_stage_align(void) { return 64; }
/* the scratch buffer the GPU deswizzles and converts into, which a CPU model of those dispatches writes here */
#define SCRATCH (8u << 20)
static u8 scratch[SCRATCH];
static u8* mem_of(VkBuffer b) { return b == STAGE_BUF ? stage : b == SCRATCH_BUF ? scratch : NULL; }
/* the copies into the image, with the bytes each copies taken when it is recorded (the scratch buffer is reused):
   a region's bufferOffset is where its bytes start in copied, and regs_src its offset as recorded */
static VkBufferImageCopy regs[1024];
static u64 regs_src[1024];
static u32 nregs, regs_bars[1024], all_bars; /* each region's count of vk_all_barrier before it */
static u8 copied[16u << 20];
static u64 copied_used;
static void VKAPI_CALL copy_to_image(VkCommandBuffer cb, VkBuffer b, VkImage img, VkImageLayout l, uint32_t n,
                                     const VkBufferImageCopy* r) {
    (void)img, (void)l;
    CHECK(cb == vk_cmd());
    for (u32 i = 0; i < n && nregs < 1024; i++) {
        VkBufferImageCopy c = r[i];
        u32 bpp = c.imageSubresource.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT ? 1 : copy_bpp;
        u64 row = (u64)(c.bufferRowLength ? c.bufferRowLength : c.imageExtent.width) / copy_bw * bpp;
        u64 rows = (c.bufferImageHeight ? c.bufferImageHeight : c.imageExtent.height) / copy_bh;
        u64 size = row * rows * c.imageExtent.depth;
        CHECK(copied_used + size <= sizeof copied && mem_of(b) && (b != SCRATCH_BUF || bar_state == 2));
        memcpy(copied + copied_used, mem_of(b) + c.bufferOffset, size);
        regs_src[nregs] = c.bufferOffset;
        c.bufferOffset = copied_used;
        copied_used += size;
        regs_bars[nregs] = all_bars;
        regs[nregs++] = c;
    }
}
PFN_vkCmdCopyBufferToImage vkCmdCopyBufferToImage = copy_to_image;
PFN_vkCmdBlitImage vkCmdBlitImage;
PFN_vkCmdClearColorImage vkCmdClearColorImage;
PFN_vkCmdClearDepthStencilImage vkCmdClearDepthStencilImage;
PFN_vkCmdCopyImage vkCmdCopyImage;
PFN_vkCreateImageView vkCreateImageView;
PFN_vkCreateSampler vkCreateSampler;
PFN_vkGetImageMemoryRequirements vkGetImageMemoryRequirements;
PFN_vkGetPhysicalDeviceFormatProperties vkGetPhysicalDeviceFormatProperties;
/* record.c's wrappers, which the frame's command buffer goes through: made at once here */
void rec_CmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer src, VkImage dst, VkImageLayout dl, u32 n,
                              const VkBufferImageCopy* r) {
    vkCmdCopyBufferToImage(cb, src, dst, dl, n, r);
}
void rec_CmdCopyImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, u32 n,
                      const VkImageCopy* r) {
    vkCmdCopyImage(cb, src, sl, dst, dl, n, r);
}
void rec_CmdBlitImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, u32 n,
                      const VkImageBlit* r, VkFilter filter) {
    vkCmdBlitImage(cb, src, sl, dst, dl, n, r, filter);
}
void rec_CmdClearColorImage(VkCommandBuffer cb, VkImage img, VkImageLayout l, const VkClearColorValue* c, u32 n,
                            const VkImageSubresourceRange* r) {
    vkCmdClearColorImage(cb, img, l, c, n, r);
}
void rec_CmdClearDepthStencilImage(VkCommandBuffer cb, VkImage img, VkImageLayout l, const VkClearDepthStencilValue* c,
                                   u32 n, const VkImageSubresourceRange* r) {
    vkCmdClearDepthStencilImage(cb, img, l, c, n, r);
}

/* ------------------------------------------------ what texture.c reaches otherwise, unused here */
VkState g_vk;
_Atomic u64 g_vk_texture_epoch; /* release.c's: render target snapshots, which no upload takes */
/* Uploading into the fixture's existing image never creates views or samplers. Keep the registry boundary
   explicit, and fail if an upload unexpectedly starts exercising object creation. */
VkResult vk_image_view_create(VkDevice device, const VkImageViewCreateInfo* info,
                               const VkAllocationCallbacks* allocation, VkImageView* view) {
    (void)device, (void)info, (void)allocation, (void)view;
    fputs("tex_upload_rows: unexpected image view creation\n", stderr);
    abort();
}
VkResult vk_sampler_create(VkDevice device, const VkSamplerCreateInfo* info,
                            const VkAllocationCallbacks* allocation, VkSampler* sampler) {
    (void)device, (void)info, (void)allocation, (void)sampler;
    fputs("tex_upload_rows: unexpected sampler creation\n", stderr);
    abort();
}
_Atomic int g_cs_any;
_Atomic u64 g_tex_cache_hits, g_tex_cache_misses, g_tex_upload_bytes, g_tex_frees;
u32 g_vk_present;
static char g_log[1024]; /* the last line logged */
void logf_(int lvl, const char* fmt, ...) {
    va_list ap;
    (void)lvl;
    va_start(ap, fmt);
    vsnprintf(g_log, sizeof g_log, fmt, ap);
    va_end(ap);
}
int vk_ok_(VkResult r, const char* what, const char* file, int line) {
    (void)what, (void)file, (void)line;
    return r == VK_SUCCESS;
}
/* submissions ended by vk_submit_split; the command buffer recording is another after each */
static u32 g_splits;
VkCommandBuffer vk_cmd(void) { return (VkCommandBuffer)(uintptr_t)(0xCB0 + g_splits); }
u64 vk_submit_number(void) { return g_splits + 1; }
void vk_submit_split(void) { g_splits++; }
/* the BC7 encoder between frames (texture.c vk_tex_later_frame), which no case here runs: the textures are RGBA8 or
   held as such. They link at every level, and abort if a case ever reaches them */
/* The moves of a texture's image (texture.c tex_move): the memory each asks for, the ledger owner the new memory
   takes, and the copy of each level. The defrag (vk_tex_defrag_frame) runs only in check_tex_moves, which has a
   command buffer ready, and gives it the one owner g_mv.moving */
static struct {
    DevMemWant want;
    u32 images, tracks, owner, stops, copies, nreg;
    u32 tag;  /* the ledger's tag of an allocation here: its owner plus one, 0 for none */
    int give; /* vk_devmem_image gives memory */
    int ready;
    void* moving;
    void* list[8]; /* or these, in one call (a block of several textures) */
    u32 nlist;
    u64 size; /* an allocation's bytes, 64 KiB when 0 */
    u64 moved;
    VkImageCopy reg[VK_TEX_MAX_LEVELS];
} g_mv;
enum { MV_OLD = 0x51, MV_NEW = 0x52 }; /* the allocations of a texture before and after its move */
int vk_cmd_ready(void) {
    if (!g_mv.ready) abort();
    return 1;
}
void vk_submit_recorded(void) {
    if (!g_mv.ready) abort();
}
/* the BC7 cache: the key texture.c handed the last vk_astc_upload or vk_astc_upload_layers (keyed 0: none); takes,
   whether vk_astc_cached takes a level; owner_over, an owner on the pages of every range own_hash is asked about */
static struct {
    int keyed, takes, owner_over;
    u64 content[2];
} g_astc_key;
u64 vk_bc7_strip_blocks(void) { abort(); }
/* a format's attachment support (format.c): no device features here, so no texture takes the attachment usage and
   the uploads go to the images as before */
int vk_format_attachable(VkFormat f, int depth) {
    (void)f;
    (void)depth;
    return 0;
}
/* the ASTC stream on the compute queue (astc.c): no texture here goes to it, so its images take the graphics queue
   alone and nothing else of it runs. g_stream_fits: the case where it fits, and only the list keeps a load off it */
static int g_stream_fits;
int vk_astc_stream_fits(const Surf* t) {
    (void)t;
    return g_stream_fits;
}
/* this thread records into a list (record.c): the worker of a split run (draw_batches=2), as one case says */
static int g_listing;
int vk_rec_listing(void) { return g_listing; }
/* guest memory with nothing the renderer has pending over it (the stream's check) */
static int no_mem_pending(u64 a, u64 n) { return (void)a, (void)n, 0; }
void vk_both_queues(VkSharingMode* mode, u32* count, const u32** families) {
    *mode = VK_SHARING_MODE_EXCLUSIVE;
    *count = 0;
    *families = NULL;
}
VkCommandBuffer vk_astc_stream_cmd(void) {
    fprintf(stderr, "tex_upload took the ASTC stream%s\n", g_listing ? " on a thread that records into a list" : "");
    abort();
}
VkBuffer vk_astc_stream_bl(u64 size, u64* cap_out) {
    (void)size, (void)cap_out;
    abort();
}
u8* vk_stream_upload(u64 size, u64 align, VkBuffer* buf, u64* off) {
    (void)size, (void)align, (void)buf, (void)off;
    abort();
}
int vk_release_pending(u64 gva, u64 len) {
    (void)gva, (void)len;
    if (!g_stream_fits) abort();
    return 0;
}
/* no storage image is kept in the model: a texture's check has none to publish */
int vk_gfx_image_pending_besides(u64 gva, u64 size, const Surf* self) {
    (void)gva, (void)size, (void)self;
    return 0;
}
void vk_gfx_image_mem_need(u64 gva, u64 size) {
    (void)gva, (void)size;
    abort();
}
const Renderer* g_renderer; /* read by the stream's check alone */
/* the blocks a texture held as BC7 keeps for its BC7 image (astc.c): a buffer in name only, which no case here reads */
int vk_astc_keep(Surf* t) {
    t->bc7.kept = (VkBuffer)(uintptr_t)0xB7;
    return 1;
}
void vk_astc_unkeep(Surf* t) { t->bc7.kept = VK_NULL_HANDLE; }
u32 vk_bc7_kept_unit(const Surf* t) {
    (void)t;
    abort();
}
/* the GPU's read of what the kept blocks hold (astc.c): none recorded, so a case's textures stay as Auto made them */
u32 vk_astc_kind_read(VkCommandBuffer cb, const Surf* t) {
    (void)cb, (void)t;
    return 0;
}
const u32* vk_astc_kind_words(u32 slot) {
    (void)slot;
    return NULL;
}
void vk_astc_kind_release(u32 slot) { (void)slot; }
int vk_astc_bcn_kept(VkCommandBuffer cb, Surf* t, VkImage dst, u32 kind) {
    (void)cb, (void)t, (void)dst, (void)kind;
    abort();
}
/* the BC7 cache (astc.c, bc7_cache.c): it takes a level while g_astc_key.takes says so. The content is the bytes and
   layout words mixed in by FNV-1a, and the key that with the level's shape, which is all texture.c needs of them */
int vk_astc_cached(u32 w, u32 h, u32 depth) {
    (void)w, (void)h, (void)depth;
    return g_astc_key.takes;
}
/* a very large level, whose pieces the cache takes whatever its size (astc_quick_mtexels): none here */
int vk_astc_quick(u32 w, u32 h, u32 depth) {
    (void)w, (void)h, (void)depth;
    return 0;
}
void vk_bc7_content(u64 content[2], const void* p, u64 n) {
    for (u64 i = 0; i < n; i++) content[0] = (content[0] ^ ((const u8*)p)[i]) * 0x100000001b3ull;
    content[1] += n;
}
void vk_bc7_level_key(const u64 content[2], u32 w, u32 h, u32 depth, u32 layers, u32 bw, u32 bh, int srgb, u32 build,
                      u64 key[2]) {
    key[0] = content[0] ^ ((u64)w << 32 | h);
    key[1] = content[1] ^ ((u64)depth << 48 | (u64)layers << 32 | bw << 24 | bh << 16 | (u32)srgb << 8 | build);
}
u32 vk_bc7_build(u32 w, u32 h, u32 d) {
    (void)w, (void)h, (void)d;
    return 1;
}
int vk_bc7_cache_level(VkCommandBuffer cb, Surf* t, const u64 key[2], u32 level, u32 w, u32 h, u32 slices, int is3d) {
    (void)cb, (void)t, (void)key, (void)level, (void)w, (void)h, (void)slices, (void)is3d;
    abort();
}
int vk_bc7_capture_level(VkCommandBuffer cb, VkImage img, const u64 key[2], u32 level, u32 w, u32 h, u32 slices,
                         int is3d) {
    (void)cb, (void)img, (void)key, (void)level, (void)w, (void)h, (void)slices, (void)is3d;
    abort();
}
/* the GPU's page table maps the guest's bytes at the same offset (GP(cpu) is guest + cpu), and an owner is on the pages
   of every range asked while g_astc_key.owner_over is set */
u64 gmmu_run(u64 gva, u64 max, u64* cpu) {
    if (gva < GVA || gva >= guest_end) return 0;
    *cpu = gva - GVA;
    return guest_end - gva < max ? guest_end - gva : max;
}
void gmem_need(u64 gva, u64 size) { (void)gva, (void)size; }
int own_hash(u64 addr, u64 size, u64* h) {
    (void)addr, (void)size;
    if (g_astc_key.owner_over) *h ^= 1;
    return g_astc_key.owner_over;
}
int own_trapped(u64 addr, u64 size) {
    (void)addr, (void)size;
    return g_astc_key.owner_over != 0;
}
int vk_bc7_encode_kept(VkCommandBuffer cb, Surf* t, VkImage dst, u32 level, u32 z, u32 nz, u32 y, u32 n) {
    (void)cb, (void)t, (void)dst, (void)level, (void)z, (void)nz, (void)y, (void)n;
    abort();
}
int vk_bc7_encode_kept_levels(VkCommandBuffer cb, Surf* t, VkImage dst, u32 level, u32 levels) {
    (void)cb, (void)t, (void)dst, (void)level, (void)levels;
    abort();
}
u64 vk_bc7_cache_find(const u64 key[2]) {
    (void)key;
    abort();
}
/* surface.c's, for a storage image over a target, which no case here samples: an unoptimized build keeps the call, and
   the test links at every level with this, which aborts if a case ever reaches it */
int vk_rt_same_layout(const Surf* s, u32 w, u32 h, int bl, u32 bh, u32 pitch) {
    (void)s, (void)w, (void)h, (void)bl, (void)bh, (void)pitch;
    abort();
}
/* render.c's pass: open while g_pass_open, which a test sets as a draw's pass would be; a copy's barriers end it, as
   vk_surf_use ends the pass before a barrier */
static int g_pass_open;
u64 g_vk_dispatches;
static u64 g_drawn; /* the draws this test counts */
u64 vk_drawn(void) { return g_drawn; }
u64 vk_work_id(void) { return (g_vk_dispatches + g_drawn) << 2; } /* render.c's: a number for each draw */
int vk_render_begun(void) { return g_pass_open; }
void vk_render_end_at(const char* file, int line) {
    (void)file;
    (void)line;
    g_pass_open = 0;
}
void vk_surf_use(VkCommandBuffer cb, Surf* s, VkImageLayout layout, VkPipelineStageFlags2 stage_,
                 VkAccessFlags2 access) {
    (void)cb, (void)s, (void)layout, (void)stage_, (void)access;
    g_pass_open = 0;
}
/* surface.c's batch of a copy's two barriers: vk_surf_use records nothing here */
void vk_surf_batch_begin(void) {}
void vk_surf_batch_end(void) {}
VkImageAspectFlags vk_aspect(const VkFmt* f) {
    return f->depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
}
/* the ASTC upload asks for its block rows in strips of 3: they land in astc_out, slice after slice. While astc_append
   is set, each call's after the last one's, from astc_used on, its region and where its blocks start in astc_calls
   (the first ASTC_CALLS of them) */
static u8 astc_out[256 << 10];
#define ASTC_CALLS 16
static struct {
    u32 x, y, w, h, level, layer;
    u64 at;
} astc_calls[ASTC_CALLS];
static u32 nastc;
static u64 astc_used;
static int astc_append;
static void astc_key(const u64* content) {
    g_astc_key.keyed = content != NULL;
    if (content) memcpy(g_astc_key.content, content, sizeof g_astc_key.content);
}
int vk_astc_upload(VkCommandBuffer cb, Surf* t, u32 x, u32 y0, u32 w, u32 h, u32 depth, u32 level, u32 layer,
                   VkAstcRows rows, void* ctx, const u64* content) {
    u32 nx = (w + t->f.bw - 1) / t->f.bw, ny = (h + t->f.bh - 1) / t->f.bh;
    astc_key(content);
    if (nastc < ASTC_CALLS) {
        astc_calls[nastc].x = x, astc_calls[nastc].y = y0, astc_calls[nastc].w = w, astc_calls[nastc].h = h;
        astc_calls[nastc].level = level, astc_calls[nastc].layer = layer, astc_calls[nastc].at = astc_used;
        nastc++;
    }
    if (astc_append) {
        for (u32 z = 0; z < depth; z++)
            for (u32 y = 0; y < ny; y += 3) {
                u32 n = ny - y < 3 ? ny - y : 3;
                VkBuffer b;
                u64 off;
                CHECK(rows(ctx, &cb, z, 1, y, n, &b, &off) && mem_of(b));
                CHECK(astc_used + ((u64)z * ny + y + n) * nx * 16 <= sizeof astc_out);
                memcpy(astc_out + astc_used + ((u64)z * ny + y) * nx * 16, mem_of(b) + off, (u64)n * nx * 16);
            }
        astc_used += (u64)depth * ny * nx * 16;
        return 1;
    }
    for (u32 z = 0; z < depth; z++)
        for (u32 y = 0; y < ny; y += 3) {
            u32 n = ny - y < 3 ? ny - y : 3;
            VkBuffer b;
            u64 off;
            CHECK(rows(ctx, &cb, z, 1, y, n, &b, &off) && mem_of(b));
            memcpy(astc_out + ((u64)z * ny + y) * nx * 16, mem_of(b) + off, (u64)n * nx * 16);
        }
    return 1;
}
/* an ASTC array's level at once (vk_astc_upload_layers): its calls, and its block rows asked for 2 layers and 3 rows at
   a time, as strips take them, into astc_out layer after layer from astc_used, which goes on past them */
static u32 nlayered;
int vk_astc_upload_layers(VkCommandBuffer cb, Surf* t, u32 w, u32 h, u32 level, u32 layer, u32 layers, VkAstcRows rows,
                          void* ctx, const u64* content) {
    u32 nx = (w + t->f.bw - 1) / t->f.bw, ny = (h + t->f.bh - 1) / t->f.bh;
    (void)level;
    astc_key(content);
    nlayered++;
    for (u32 z = 0; z < layers; z += 2) {
        u32 nz = layers - z < 2 ? layers - z : 2;
        for (u32 y = 0; y < ny; y += 3) {
            u32 n = ny - y < 3 ? ny - y : 3;
            VkBuffer b;
            u64 off;
            CHECK(rows(ctx, &cb, z, nz, y, n, &b, &off) && mem_of(b));
            for (u32 k = 0; k < nz; k++) {
                u64 to = astc_used + (((u64)(layer + z + k) * ny + y) * nx * 16);
                CHECK(to + (u64)n * nx * 16 <= sizeof astc_out);
                memcpy(astc_out + to, mem_of(b) + off + (u64)k * n * nx * 16, (u64)n * nx * 16);
            }
        }
    }
    astc_used += (u64)layers * ny * nx * 16;
    return 1;
}
/* a CPU model of the GPU's moves (vk/blocklinear.c) and conversions (vk/texconv.c), done as they are recorded: the
   recorded order is the order the barriers keep. Conversions: RGBA4, and BC7 encoded again (as ETC2 RGBA8), which
   stands for an encoder: each block's bytes XOR 0x5A, the shape's submit_units g_enc_bound */
/* static u32 moves */
static u32 convs;
void vk_bl_barrier(VkCommandBuffer cb, int before) {
    CHECK(cb == vk_cmd());
    bar_state = before ? 1 : 2;
    if (before) batch_moves = 0;
}
static u64 g_scratch_most; /* the most asked of the scratch buffer since it was set to 0 */
VkBuffer vk_bl_scratch(u64 size, u64* cap) {
    if (size > g_scratch_most) g_scratch_most = size;
    *cap = SCRATCH < g_vk.alloc_cap ? SCRATCH : g_vk.alloc_cap;
    return size <= *cap ? SCRATCH_BUF : VK_NULL_HANDLE;
}
/* the GOBs across a move's rows of blocks: its own, or its row's */
static u32 move_gobs(const VkBlMove* m) { return m->gobs_x ? m->gobs_x : (m->row_bytes + 63) >> 6; }
static u64 bl_offset_g(u32 x, u32 y, u32 z, u32 gob_w, u32 h, u32 bh_log2, u32 bd_log2);
void vk_bl_range(const VkBlMove* m, u64* lo, u64* hi) {
    u64 block_row = (u64)move_gobs(m) << (9 + m->bh + m->bd);
    u64 slab = (((((u64)m->height + 7) >> 3) + (1u << m->bh) - 1) >> m->bh) * block_row;
    u32 last = m->y0 + m->rows - 1, zl = m->z0 + m->slices - 1;
    *lo = (u64)(m->z0 >> m->bd) * slab + (u64)((m->y0 >> 3) >> m->bh) * block_row;
    *hi = (u64)(zl >> m->bd) * slab + (u64)(((last >> 3) >> m->bh) + 1) * block_row;
}
int vk_bl_move(VkCommandBuffer cb, const VkBlMove* m, int to_bl, VkBuffer bl, u64 bl_at, VkBuffer lin, u64 lin_at) {
    CHECK(cb == vk_cmd());
    u64 lo, hi;
    vk_bl_range(m, &lo, &hi);
    CHECK(!to_bl && mem_of(bl) && mem_of(lin) && bar_state == 1 && m->lin_pitch % 16 == 0 &&
          m->lin_pitch >= ((m->row_bytes + 15) & ~15u));
    for (u32 z = 0; z < m->slices; z++)
        for (u32 y = 0; y < m->rows; y++)
            for (u32 x = 0; x < m->row_bytes; x++) {
                u64 o = bl_offset_g(x, m->y0 + y, m->z0 + z, move_gobs(m), m->height, m->bh, m->bd);
                CHECK(o >= lo && o < hi);
                mem_of(lin)[lin_at + ((u64)z * m->rows + y) * m->lin_pitch + x] = mem_of(bl)[bl_at + o - lo];
            }
    /*moves++;*/
    batch_moves++;
    return 1;
}
/* the move from staging, and the runs of s's table from the result that holds them (blocklinear.comp's BL_RUNS):
   its bytes are guest memory's, as the GPU result has them. The table is at a storage buffer's offset alignment */
int vk_bl_move_src(VkCommandBuffer cb, const VkBlMove* m, const VkBlSrc* s, VkBuffer lin, u64 lin_at) {
    if (s->n) {
        CHECK(s->tab == STAGE_BUF && s->tab_at % vk_stage_align() == 0);
        for (u32 i = 0; i < s->n; i++) {
            VkInRun r;
            memcpy(&r, stage + s->tab_at + (u64)i * sizeof r, sizeof r);
            CHECK(r.start < r.end && r.addr >= RES_ADDR && r.addr - RES_ADDR + (u64)(r.end - r.start) * 16 <= g_inres.len);
            memcpy(stage + s->at + (u64)r.start * 16, guest + g_inres.at + (r.addr - RES_ADDR), (u64)(r.end - r.start) * 16);
            g_inres.reads++;
        }
    }
    return vk_bl_move(cb, m, 0, s->buf, s->at, lin, lin_at);
}
int vk_tc_converts(const VkFmt* f) { return f->conv != VKC_NONE && f->conv != VKC_ASTC; }
static u32 g_enc_bound;
VkTcShape vk_tc_shape(const VkFmt* f, u32 w) {
    if (f->conv == VKC_BC7)
        return (VkTcShape){.units = (w + 3) / 4,
                           .out_texels = (w + 3) / 4 * 4,
                           .out_bpp = 4,
                           .out_rows = 1,
                           .in_align = 16,
                           .submit_units = g_enc_bound};
    CHECK(f->conv == VKC_RGBA4);
    return (VkTcShape){.units = (w + 1) / 2, .out_texels = (w + 1) / 2 * 2, .out_bpp = 4, .out_rows = 1, .in_align = 16};
}
u64 vk_tc_out_size(const VkTcShape* s, u32 rows, u32 slices) { return (u64)s->out_texels * 4 * rows * slices; }
/* the encoder's calls and blocks, the most blocks one submission held, and the blocks of the submission recording now
   (g_enc_in_sub of it) */
static u32 g_enc_calls;
static u64 g_enc_blocks, g_enc_most, g_enc_in_sub, g_enc_sub_blocks;
int vk_tc_convert(VkCommandBuffer cb, const VkFmt* f, u32 w, u32 rows, u32 slices, VkBuffer in, u64 in_at,
                  u32 in_pitch, VkBuffer out, u64 out_at) {
    CHECK(cb == vk_cmd() && mem_of(in) && mem_of(out) && (bar_state == 2 || (bar_state == 1 && !batch_moves)));
    if (f->conv == VKC_BC7) {
        u32 units = (w + 3) / 4;
        u64 blocks = (u64)units * rows * slices;
        if (g_enc_in_sub != vk_submit_number()) g_enc_in_sub = vk_submit_number(), g_enc_sub_blocks = 0;
        g_enc_sub_blocks += blocks;
        g_enc_blocks += blocks;
        if (g_enc_sub_blocks > g_enc_most) g_enc_most = g_enc_sub_blocks;
        for (u32 y = 0; y < rows * slices; y++)
            for (u32 i = 0; i < units * 16; i++)
                mem_of(out)[out_at + (u64)y * units * 16 + i] = mem_of(in)[in_at + (u64)y * in_pitch + i] ^ 0x5A;
        g_enc_calls++;
        return 1;
    }
    u32 ow = (w + 1) / 2 * 2;
    for (u32 y = 0; y < rows * slices; y++)
        for (u32 x = 0; x < w; x++) {
            const u8* t = mem_of(in) + in_at + (u64)y * in_pitch + x * 2;
            u32 v = t[0] | t[1] << 8;
            u32 c = (v & 15) * 17 | ((v >> 4) & 15) * 17 << 8 | ((v >> 8) & 15) * 17 << 16 | (v >> 12) * 17 << 24;
            memcpy(mem_of(out) + out_at + ((u64)y * ow + x) * 4, &c, 4);
        }
    convs++;
    return 1;
}
void vk_barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkPipelineStageFlags2 src_stage,
                VkAccessFlags2 src_access, VkImageLayout from, VkPipelineStageFlags2 dst_stage,
                VkAccessFlags2 dst_access, VkImageLayout to) {
    (void)cb, (void)img, (void)aspect, (void)src_stage, (void)src_access, (void)from, (void)dst_stage, (void)dst_access,
        (void)to;
}
void vk_compute_mem_need(u64 a, u64 n) { (void)a, (void)n; }
/* nothing here is written in place (uma.c): no texture is copied from an import (tex_copy_pending) */
int vk_uma_pending(u64 gva, u64 len) { return (void)gva, (void)len, 0; }
void vk_uma_gpu_reads(int on) { (void)on; }
int vk_uma_copy_pending(u64 cpu, u64 len, VkBuffer* buf, u64* off) {
    return (void)cpu, (void)len, (void)buf, (void)off, 0;
}
/* no draw's result is pending (buffer.c): none is copied from where it is either */
int vk_buf_pending(u64 gva, u64 len) { return (void)gva, (void)len, 0; }
int vk_buf_copy(u64 gva, u64 len, VkBuffer* buf, u64* off) { return (void)gva, (void)len, (void)buf, (void)off, 0; }
void vk_defer_image(VkImage img, DevMem a, VkImageView v1, VkImageView v2) {
    (void)img, (void)a, (void)v1, (void)v2;
}
static u64 g_hashes;                   /* vk_hash's calls */
u64 vk_hash(const void* p, u64 size) { /* FNV-1a over the bytes: mem_hash's check below tells contents apart */
    const u8* b = (const u8*)p;
    g_hashes++;
    u64 h = 1469598103934665603ull;
    for (u64 i = 0; i < size; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}
/* the drawn targets tex_take_drawn finds (check_take_skip): g_drawn_target over any range while set, its memory
   older than its pixels while g_drawn_fresh is; each search counted, and surface.c's count of their changes */
static Surf* g_drawn_target;
static int g_drawn_fresh;
static u32 g_drawn_searches;
static u64 g_take_gen_now = 1;
u64 vk_rt_take_gen(void) { return g_take_gen_now; }
u64 vk_rt_reloads_skipped(void) { return 0; } /* surface.c's count for vk_tex_take_log: no clears here */
int vk_rt_drawn_fresh(Surf* s) {
    (void)s;
    return g_drawn_fresh;
}
/* no answer without a scan: the full check asks */
int vk_written_quick(const u8* host, u64 len, u32 since) {
    (void)host;
    (void)len;
    (void)since;
    return -1;
}
int vk_rt_drawn_fresh_in(Surf* s, u64 at, u64 size) {
    (void)at;
    (void)size;
    return vk_rt_drawn_fresh(s);
}
/* no target is hosted by a texture here (docs/dev/one-image.md) */
void vk_tex_join(Surf* a, Surf* t, u32 level, u32 layer) {
    (void)a, (void)t, (void)level, (void)layer;
}
void vk_tex_unhost(Surf* t) {
    (void)t;
}
void vk_rt_host_counts(u64* hosted, u64* unhosted) {
    *hosted = *unhosted = 0;
}
u64 vk_surf_flush_size(const Surf* s) {
    (void)s;
    return 0;
}
int vk_surf_publish(Surf* s) {
    (void)s;
    return 1;
}
void vk_surf_flush(Surf* s, const u8* original) {
    (void)s, (void)original;
}
int vk_rt_own_(Surf* s, const char* why) {
    (void)s, (void)why;
    return 1;
}
void vk_rt_host(Surf* s, Surf* t, u32 level, u32 layer) {
    (void)s, (void)t, (void)level, (void)layer;
}
int vk_rt_drawn_in(u64 lo, u64 hi, Surf** out, int max) {
    (void)lo, (void)hi;
    g_drawn_searches++;
    if (!g_drawn_target) return 0;
    if (max > 0) out[0] = g_drawn_target;
    return 1;
}
Surf* vk_rt_find(u64 gva) {
    (void)gva;
    return NULL;
}
void vk_rt_note_read(Surf* s) { (void)s; }
void vk_surf_changed(u64 gva) { (void)gva; }
/* draw_batches=2 (texture.c's copies for each draw thread): no run is split here */
_Atomic int g_vk_share_on;
_Thread_local u32 g_vk_slot; /* render.c's: every thread uses slot 0 here */
u32 vk_share_serial(void) { return 0; }
void vk_pool_map_swapped(const Surf* t) { (void)t; }
u64 vk_sample_hash(u64 gva, u64 len) {
    (void)gva;
    return len;
}
u32 vk_sc(u32 v) { return v ? v : 1; }
VkFormat vk_srgb_as(VkFormat f, int srgb) {
    (void)srgb;
    return f;
}
void vk_surf_add(Surf* s) { (void)s; }
u32 vk_tex_made(const Surf* t) { /* gpu/vk/tex_report.c's count, which no test here reads */
    (void)t;
    return 0;
}
void vk_surf_touch(Surf* s) { (void)s; }
void vk_surf_relist(Surf* s) { (void)s; }
void vk_surf_textures(void (*fn)(Surf* t, void* ctx), void* ctx) { (void)fn, (void)ctx; }
int vk_astc_bc7(void) { return 0; } /* the textures here are not ASTC */
/* astc.c's: no texture here is held by its blocks' kind (no device samples BCn), so none of it is reached but the
   format's test */
u32 vk_astc_bcn(VkFormat f) {
    return f == VK_FORMAT_BC1_RGBA_UNORM_BLOCK || f == VK_FORMAT_BC1_RGBA_SRGB_BLOCK ? 1u
           : f == VK_FORMAT_BC4_UNORM_BLOCK                                          ? 4u
           : f == VK_FORMAT_BC5_UNORM_BLOCK                                          ? 5u
                                                                                     : 0u;
}
const char* vk_astc_bcn_name(u32 kind) { return kind == 1 ? "BC1" : kind == 4 ? "BC4" : "BC5"; }
void vk_astc_kind_seen(int outcome, u64 ns, int again) { (void)outcome, (void)ns, (void)again; }
const char* vk_astc_kind_name(int outcome) {
    (void)outcome;
    return "?";
}
u32 vk_surf_gen(void) {
    static u32 gen;
    return ++gen;
}
u64 vk_surf_reclaim(int list, u32 before, u64 want, int lossy) {
    (void)list, (void)before, (void)want, (void)lossy;
    return 0;
}
u64 vk_rt_reclaim_superseded(u32 before, u64 want) {
    (void)before, (void)want;
    return 0;
}
/* surface.c's: a copy's views and image go when the frames are done, and its bytes with them */
void vk_rt_copy_free(Surf* x) {
    for (int i = 0; i < x->nsv; i++) vk_defer_image(VK_NULL_HANDLE, 0, x->sv[i].v, VK_NULL_HANDLE);
    if (x->att) vk_defer_image(VK_NULL_HANDLE, 0, x->att, VK_NULL_HANDLE);
    if (x->att_linear) vk_defer_image(VK_NULL_HANDLE, 0, x->att_linear, VK_NULL_HANDLE);
    vk_defer_image(x->img, x->mem, VK_NULL_HANDLE, VK_NULL_HANDLE);
    vk_defer_bytes(x->bytes);
    free(x);
}
u64 vk_tex_reclaim_superseded(u32 before, u64 want) {
    (void)before, (void)want;
    return 0;
}
void vk_tex_took(Surf* t) { (void)t; }
void vk_surf_ended_frame(void) {}
void vk_tex_refine_frame(void) {}
void vk_tex_promote_frame(void) {}
void vk_rt_sys_frame(void) {}
u32 vk_present_before(u64 ago_ns, u32 presents) {
    (void)ago_ns, (void)presents;
    return 0;
}
void vk_defer_bytes(u64 bytes) { (void)bytes; }
Surf* vk_surf_first(u64 gva) {
    (void)gva;
    return NULL;
}
Surf* vk_surf_next(const Surf* s) {
    (void)s;
    return NULL;
}
VkFmt vk_tic_format(u32 w0, int srgb) {
    (void)w0, (void)srgb;
    return (VkFmt){0};
}
VkFmt vk_tic_format_3d(u32 w0, int srgb) { return vk_tic_format(w0, srgb); }
VkImage vk_unscaled_image(const Surf* s, u32 layers, DevMem* mem) {
    (void)s, (void)layers, (void)mem;
    return VK_NULL_HANDLE;
}
void vk_view_formats(VkImageCreateInfo* ii, VkViewFormats* vf, VkFormat raw) { (void)ii, (void)vf, (void)raw; }
/* multisampled surfaces: none here */
VkFormat vk_raw_format(u32 bpp) {
    (void)bpp;
    return VK_FORMAT_UNDEFINED;
}
int vk_ms_supported(VkFormat f, VkImageUsageFlags usage, VkImageCreateFlags flags, u32 msaa) {
    (void)f, (void)usage, (void)flags, (void)msaa;
    return 0;
}
int vk_ms_moves(const Surf* s) {
    (void)s;
    return 0;
}
int vk_ms_load(Surf* s) {
    (void)s;
    return 0;
}
VkImage vk_ms_unpack(VkCommandBuffer cb, Surf* s, u32 layer, u32 y0, u32 rows) {
    (void)cb, (void)s, (void)layer, (void)y0, (void)rows;
    return VK_NULL_HANDLE;
}
/* write tracking: the stamp is on guest's bytes [at, at + len), all of them when len is 0, or on the runs listed in
   run (nruns of them, in order, on pages apart) when there are any. As buffer.c's, it answers only for a host range */
static struct {
    int on, pending; /* pending: written, and taken in by the next check, which marks it with the clock's next value */
    u32 clock, stamp, epoch;
    u64 at, len;
    u32 nruns;
    struct {
        u64 at, len;
    } run[320];
} g_tracking;
static int stamped(u64 o, u64 n, u32 since) {
    if (g_tracking.stamp <= since) return 0;
    for (u32 i = 0; i < g_tracking.nruns; i++)
        if (o < g_tracking.run[i].at + g_tracking.run[i].len && g_tracking.run[i].at < o + n) return 1;
    return !g_tracking.nruns && (!g_tracking.len || (o < g_tracking.at + g_tracking.len && g_tracking.at < o + n));
}
int vk_written_since(const u8* host, u64 len, u32 since) {
    if (!g_tracking.on || !host || !len) return -1;
    if (g_tracking.pending) { /* buffer.c's ww_take_scanned: what scans found, marked as the check takes it in */
        g_tracking.stamp = ++g_tracking.clock;
        g_tracking.pending = 0;
    }
    return stamped((u64)(host - guest), len, since);
}
u32 vk_ww_now(void) { return g_tracking.clock; }
u32 vk_ww_epoch(void) { return g_tracking.epoch; }
/* the pages of the CPU's write that fall in [host, host + len), at their offsets in it */
void vk_written_runs(const u8* host, u64 len, u32 since, void (*fn)(void*, u64, u64), void* user) {
    u64 o = (u64)(host - guest), lo = g_tracking.at & ~4095ull, hi = (g_tracking.at + g_tracking.len + 4095) & ~4095ull;
    if (!stamped(o, len, since)) return;
    for (u32 i = 0; i < g_tracking.nruns; i++) {
        lo = g_tracking.run[i].at & ~4095ull, hi = (g_tracking.run[i].at + g_tracking.run[i].len + 4095) & ~4095ull;
        if (lo < o) lo = o;
        if (hi > o + len) hi = o + len;
        if (lo < hi) fn(user, lo - o, hi - lo);
    }
    if (g_tracking.nruns) return;
    if (!g_tracking.len || lo < o) lo = o;
    if (!g_tracking.len || hi > o + len) hi = o + len;
    fn(user, lo - o, hi - lo);
}
/* GPU-side writes (a mapping, an engine's): the last one, its generation on GPU bytes [at, at + len) */
static struct {
    u64 gen, at, len;
} g_gpu_writes;
int gpu_mem_dirty_since(u64 since, u64 a, u64 sz) {
    return g_gpu_writes.gen > since && g_gpu_writes.at < a + sz && a < g_gpu_writes.at + g_gpu_writes.len;
}
void gpu_mem_dirty_runs(u64 since, u64 a, u64 sz, void (*fn)(void* ctx, u64 at, u64 n), void* ctx) {
    u64 lo = g_gpu_writes.at & ~4095ull, hi = (g_gpu_writes.at + g_gpu_writes.len + 4095) & ~4095ull;
    if (!gpu_mem_dirty_since(since, a, sz)) return;
    if (lo < a) lo = a;
    if (hi > a + sz) hi = a + sz;
    fn(ctx, lo, hi - lo);
}
u64 gpu_mem_generation(void) { return g_gpu_writes.gen; }
/* every range watched, and every write on one (texture.c's quiet check asks again after each) */
int gpu_mem_watch(u64 gva, u64 size) {
    (void)gva;
    (void)size;
    return 1;
}
u64 gpu_mem_granules_generation(u64 gva, u64 size) {
    (void)gva;
    (void)size;
    return g_gpu_writes.gen;
}
int gpu_mem_newest_kind(u64 a, u64 sz) { return gpu_mem_dirty_since(0, a, sz) ? GPU_WRITE_ENGINE : 0; }
/* an engine's write, of no surface */
int gpu_mem_newest_write(u64 a, u64 sz, u32* format, u64* surface) {
    *format = 0;
    *surface = 0;
    return gpu_mem_newest_kind(a, sz);
}
/* every range staged, as before the reads in place */
int vk_guest_in_place(u64 gva, u64 size, u64 align, VkBuffer* buf, u64* off) {
    (void)gva;
    (void)size;
    (void)align;
    (void)buf;
    (void)off;
    return 0;
}
void vk_all_barrier(VkCommandBuffer cb) {
    (void)cb;
    all_bars++;
}
/* owned.c's: the barrier counted by where it is from, which these checks count as one */
void vk_all_barrier_by(int site, VkCommandBuffer cb) {
    (void)site;
    vk_all_barrier(cb);
}
/* no memory, but for a move of check_tex_moves that is given some */
VkResult vk_devmem_image(const VkImageCreateInfo* ii, const DevMemWant* ai, VkImage* img, DevMem* mem) {
    (void)ii;
    g_mv.want = *ai;
    g_mv.images++;
    if (!g_mv.give) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    *img = (VkImage)(uintptr_t)0x1B0;
    *mem = MV_NEW;
    return VK_SUCCESS;
}
/* tex_tag asks where a sampled texture's memory is, for the report of a stopped GPU: no image has memory here but
   those of check_tex_moves */
void vk_devmem_info(DevMem mem, DevMemInfo* info) {
    *info = (DevMemInfo){0};
    if (mem == MV_OLD || mem == MV_NEW) {
        info->tag = g_mv.tag;
        info->size = g_mv.size ? g_mv.size : 64 << 10;
    }
}
/* texture.c creates allocations without memory.c and ledger.c, which have the real ones */
void vk_mem_track(DevMem a, u32 owner) {
    CHECK(a == MV_NEW);
    g_mv.tracks++;
    g_mv.owner = owner;
}
void vk_mem_untrack(DevMem a) { (void)a; }
/* a texture's class follows its pixels (tex_drawn): there is no memory here to give it to */
void vk_devmem_priority(DevMem mem, u32 prio) { (void)mem, (void)prio; }
/* the defrag's (vk_tex_defrag_frame): no block is emptied here, so nothing moves and a move is never asked for */
void vk_devmem_owner(DevMem mem, void* owner) { (void)mem, (void)owner; }
u32 vk_devmem_moving(DevMem* mems, void** owners, u32 max, u64 budget) {
    (void)budget;
    if (g_mv.nlist) {
        u32 n = g_mv.nlist < max ? g_mv.nlist : max;
        for (u32 i = 0; i < n; i++) {
            mems[i] = MV_OLD;
            owners[i] = g_mv.list[i];
        }
        g_mv.nlist = 0;
        return n;
    }
    if (!g_mv.moving || !max) return 0;
    mems[0] = MV_OLD;
    owners[0] = g_mv.moving;
    g_mv.moving = NULL;
    return 1;
}
void vk_devmem_moving_stop(void) { g_mv.stops++; }
int vk_devmem_emptying(void) { return 0; }
void vk_devmem_moved(u64 bytes) { g_mv.moved += bytes; }
/* ledger.c's classes: textures low, other images medium */
u32 vk_mem_owner_prio(u32 owner) { return owner == VK_OWN_TEXTURE ? DM_PRIO_LOW : DM_PRIO_MID; }
void vk_defer_moved(u64 bytes) {
    (void)bytes;
    abort();
}
int vk_buf_move(VkCommandBuffer cb, u32 i, DevMem from, u64* bytes) {
    (void)cb, (void)i, (void)from, (void)bytes;
    abort();
}
int vk_rt_move(VkCommandBuffer cb, Surf* s, u64* bytes) {
    (void)cb, (void)s, (void)bytes;
    abort();
}
/* a sparse texture's block or brick moved (memory.c): no sparse texture is moved here */
int vk_image_sparse_move_begin(VkImage img, DevMem a, DevMem* to, VkSparseImageMemoryBind* regions, u32 max,
                               u32* n) {
    (void)img, (void)a, (void)to, (void)regions, (void)max, (void)n;
    abort();
}
int vk_image_sparse_move_end(VkImage img, DevMem a, DevMem to) {
    (void)img, (void)a, (void)to;
    abort();
}
VkResult vk_devmem_buffer(const VkBufferCreateInfo* bci, const DevMemWant* want, VkBuffer* buf, DevMem* mem,
                          DevMemInfo* info) {
    (void)bci, (void)want, (void)buf, (void)mem, (void)info;
    abort();
}
void vk_devmem_free(DevMem mem) {
    (void)mem;
    abort();
}
void vk_defer_buffer(VkBuffer b, DevMem a) {
    (void)b, (void)a;
    abort();
}
void rec_CmdCopyImageToBuffer(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkBuffer dst, u32 n,
                              const VkBufferImageCopy* r) {
    (void)cb, (void)src, (void)sl, (void)dst, (void)n, (void)r;
    abort();
}
void rec_CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo* dep) {
    (void)cb, (void)dep;
    abort();
}
const VkPhysicalDeviceMemoryProperties* vk_devmem_props(void) {
    static const VkPhysicalDeviceMemoryProperties none = {0};
    return &none;
}
int vk_mem_heap(void) { return 0; }
/* no image is made, unless g_crop_images: then each is made, with a handle of its own (check_crop_reuse) */
static u32 g_crop_images;
int vk_cache_image_create(const VkImageCreateInfo* ii, VkImage* img, DevMem* mem, u32 owner, u64* bytes) {
    (void)ii;
    g_mv.owner = owner;
    if (!g_crop_images) return 0;
    *img = (VkImage)(uintptr_t)(0xC40 + g_crop_images++);
    *mem = 0;
    *bytes = 0;
    return 1;
}
/* images with memory only where it is bound: of the shape g_res.shape gives (none while its block is 0 texels), their
   pages bound as vk_image_resident is asked, each 64 KiB, those it gives memory marked 2 as memory.c marks them. With
   a cap, a bind of more pages than it finds no memory and changes nothing */
static struct {
    VkResidentShape shape;
    u8 bound[128];
    u32 pages, cap;
} g_res;
int vk_resident_shape(const VkImageCreateInfo* ii, VkResidentShape* s) {
    (void)ii;
    *s = g_res.shape;
    return g_res.shape.block.width != 0;
}
int vk_image_create_resident(const VkImageCreateInfo* ii, const VkResidentShape* s, VkImage* img) {
    (void)ii, (void)s;
    memset(g_res.bound, 0, sizeof g_res.bound);
    *img = (VkImage)(uintptr_t)0x5E5;
    return g_res.shape.block.width != 0;
}
u64 vk_image_resident_need(VkImage img, const u8* want, const u64* keys, u32 n) {
    (void)img, (void)want, (void)keys, (void)n;
    return 0;
}
int vk_image_resident(VkImage img, u8* want, const u64* keys, u32 n, u64* bytes) {
    (void)img, (void)keys;
    *bytes = 0;
    if (n > sizeof g_res.bound) return 0;
    u32 want_n = 0;
    for (u32 i = 0; i < n; i++) want_n += want[i] != 0;
    if (g_res.cap && want_n > g_res.cap) return 0;
    g_res.pages = n;
    for (u32 i = 0; i < n; i++) {
        if (want[i] && !g_res.bound[i]) want[i] = 2;
        g_res.bound[i] = want[i] != 0;
        *bytes += g_res.bound[i] ? 0x10000 : 0;
    }
    return 1;
}
/* sparse residency: none here either, but for the image the checks of textures with levels turn on (g_sparse.on): two
   levels of one block each and no mip tail, bound as asked (bound: block b's bit) or finding no memory (fail) */
static struct {
    int on, fail;
    u8 bound;
    u32 binds;
} g_sparse;
static const VkSparseShape g_sparse_shape = {.gran = {64, 64, 1},
                                             .layers = 1,
                                             .levels = 2,
                                             .tail_first = 2,
                                             .per_layer = 2,
                                             .first = {0, 1, 2},
                                             .bx = {1, 1},
                                             .by = {1, 1},
                                             .bz = {1, 1}};
int vk_image_create_sparse(const VkImageCreateInfo* ii, VkImage* img) {
    (void)ii, (void)img;
    return 0;
}
int vk_image_create_sparse_min(const VkImageCreateInfo* ii, VkImage* img, u64 min) {
    (void)ii, (void)min;
    if (!g_sparse.on) return 0;
    *img = (VkImage)(uintptr_t)0x5BA;
    return 1;
}
const VkSparseShape* vk_image_sparse_shape(VkImage img) {
    (void)img;
    return g_sparse.on ? &g_sparse_shape : NULL;
}
int vk_image_sparse_bind(VkImage img, const u8* bits, const u64* keys, u64* bytes) {
    (void)img, (void)keys;
    if (!g_sparse.on || g_sparse.fail) return -1;
    g_sparse.bound = bits[0] & 3;
    g_sparse.binds++;
    *bytes = ((g_sparse.bound & 1) + (g_sparse.bound >> 1)) * 0x10000ull;
    return 1;
}
void vk_image_sparse_place(VkImage img, int system) { (void)img, (void)system; }
void vk_image_sparse_mover(VkImage img, void* mover) { (void)img, (void)mover; } /* no defrag here */
void vk_compute_after_gfx(u64 value) { (void)value; } /* no compute queue here */
u64 vk_image_sparse_level_bytes(VkImage img, u32 levels) { return (void)img, (void)levels, 0; }
u64 vk_image_sparse_need(VkImage img, const u8* bits, const u64* keys) {
    (void)img, (void)bits, (void)keys;
    return 0;
}
int vk_image_sparse_bound(VkImage img, u32 layer, u32 level, u32 y0, u32 y1, u32 z0, u32 z1, int all) {
    (void)img, (void)layer, (void)level, (void)y0, (void)y1, (void)z0, (void)z1, (void)all;
    return 1;
}
void vk_surf_bytes(Surf* s, u64 bytes) { s->bytes = bytes; }
void vk_mem_trim(u64 extra, int force) { (void)extra, (void)force; }
/* the stretches of the runtime's own work that the reports' spans leave out (stamp.c), counted */
static u32 g_stretch_begins, g_stretch_ends;
void vk_stamp_runtime_begin(void) { g_stretch_begins++; }
void vk_stamp_runtime_end(void) { g_stretch_ends++; }
void vk_mem_use(u64* usage, u64* budget) { *usage = 0, *budget = 1ull << 30; }
int vk_mem_pressed(void) { return 0; }
/* the block linear layout: GOBs of 64 bytes by 8 rows in blocks of 1 << bh by 1 << bd GOBs, gob_w of them across a
   row of blocks, the GOB's 16 byte groups in their order */
static u64 bl_offset_g(u32 x, u32 y, u32 z, u32 gob_w, u32 h, u32 bh_log2, u32 bd_log2) {
    u32 bh = 1u << bh_log2, bd = 1u << bd_log2;
    u32 blocks_h = ((h + 7) / 8 + bh - 1) / bh, gy = y / 8, xb = x % 64, yb = y % 8;
    u64 block = 512ull * bh * bd;
    u64 o = ((u64)(z / bd) * blocks_h * gob_w + (u64)(gy / bh) * gob_w + x / 64) * block +
            ((u64)(z % bd) * bh + gy % bh) * 512;
    return o + (xb / 32) * 256 + (yb / 2) * 64 + ((xb % 32) / 16) * 32 + (yb % 2) * 16 + xb % 16;
}
/* a row wb bytes wide: as many GOBs as it takes */
u64 bl_offset(u32 x, u32 y, u32 z, u32 wb, u32 h, u32 bh_log2, u32 bd_log2) {
    return bl_offset_g(x, y, z, (wb + 63) / 64, h, bh_log2, bd_log2);
}
/* the GOBs across a level's rows, rowb bytes wide, rows high (of texels or blocks) and ld slices deep: a sparse
   texture's (tile_w) whole tiles when the level is at least a tile wide, high and deep, the tile 2^bh GOBs high and
   2^bd deep, the texture's block (the hardware's TILE_WIDTH_IN_GOBS) */
static u32 level_gobs(const Surf* t, u32 rowb, u32 rows, u32 ld) {
    u32 g = (rowb + 63) / 64, n = 1u << t->tile_w;
    if (t->tile_w && rowb >= 64u << t->tile_w && rows >= 8u << t->bh && ld >= 1u << t->bd) g = (g + n - 1) / n * n;
    return g;
}

/* ------------------------------------------------ the cases */
static void fill(void) {
    for (u32 i = 0; i < GUEST; i++) guest[i] = (u8)(i * 7 + (i >> 9) * 13 + 1);
}
static Surf tex(u32 w, u32 h, u32 d3, u32 levels, u32 bpp, u32 bh, u32 bd, int bl) {
    Surf t;
    memset(&t, 0, sizeof t);
    t.gva = GVA;
    t.w = w;
    t.h = h;
    t.layers = 1;
    t.levels = levels;
    t.depth3d = d3;
    t.type = d3 > 1 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    t.f = (VkFmt){.vk = VK_FORMAT_R8G8B8A8_UNORM, .bpp = (u8)bpp, .bw = 1, .bh = 1, .conv = VKC_NONE};
    t.bl = (u32)bl;
    t.bh = bh;
    t.bd = bd;
    t.pitch = bl ? 0 : (w * bpp + 31) & ~31u;
    t.img = (VkImage)(uintptr_t)0x1A6;
    return t;
}
/* the upload, then every region against the layout walked byte by byte where it lands: level l's bytes start after
   the levels before it, as tex_upload lays them out, and its regions cover each of its rows once. bands: the regions
   the base level takes, more than one when it goes in bands */
static void upload_and_check(Surf* t, u64 limit, u32 bands) {
    guest_end = GVA + limit;
    stage_used = copied_used = 0;
    nregs = 0;
    g_watch = 0;
    copy_bpp = t->f.bpp;
    copy_bw = t->f.bw;
    copy_bh = t->f.bh;
    CHECK(tex_upload(t));
    guest_end = GVA + GUEST;
    u32 d3 = t->type == VK_IMAGE_VIEW_TYPE_3D ? t->depth3d : 1;
    u64 at = 0;
    u32 first = 0;
    for (u32 l = 0; l < t->levels; l++) {
        u32 lw = t->w >> l ? t->w >> l : 1, lh = t->h >> l ? t->h >> l : 1, ld = d3 >> l ? d3 >> l : 1;
        u32 rowb = lw * t->f.bpp, lbh = 0, lbd = 0, covered = 0, n = 0, gw = level_gobs(t, rowb, lh, ld);
        u64 lsz = t->bl ? bl_level_size(t->w, t->h, d3, &t->f, t->bh, t->bd, t->tile_w, l, &lbh, &lbd)
                        : (u64)t->pitch * lh * ld;
        /* the level's size: its rows of blocks, gw GOBs across each, in slabs of 2^lbd slices */
        CHECK(!t->bl || lsz == (u64)gw * ((((lh + 7) / 8) + (1u << lbh) - 1) >> lbh) * ((ld + (1u << lbd) - 1) >> lbd) *
                                   (512ull << (lbh + lbd)));
        for (; first + n < nregs && regs[first + n].imageSubresource.mipLevel == l; n++) {
            const VkBufferImageCopy* r = &regs[first + n];
            u32 y0 = (u32)r->imageOffset.y, z0 = (u32)r->imageOffset.z, rows = r->imageExtent.height;
            CHECK(r->imageOffset.x == 0 && r->imageExtent.width == lw && y0 + rows <= lh &&
                  z0 + r->imageExtent.depth <= ld);
            covered += rows * r->imageExtent.depth;
            const u8* s = copied + r->bufferOffset;
            u64 pitch = r->bufferRowLength ? (u64)r->bufferRowLength * t->f.bpp : rowb;
            u64 height = r->bufferImageHeight ? r->bufferImageHeight : rows;
            CHECK(pitch >= rowb && height >= rows);
            for (u32 z = z0; z < z0 + r->imageExtent.depth; z++)
                for (u32 y = y0; y < y0 + rows; y++)
                    for (u32 x = 0; x < rowb; x++) {
                        u64 o = t->bl ? bl_offset_g(x, y, z, gw, lh, lbh, lbd) : (u64)(z * lh + y) * t->pitch + x;
                        u8 want = at + o < limit ? guest[at + o] : 0;
                        CHECK(s[((u64)(z - z0) * height + (y - y0)) * pitch + x] == want);
                    }
        }
        CHECK(covered == lh * ld && (l || n == bands));
        first += n;
        at += lsz;
    }
    CHECK(first == nregs);
}

/* the 4 bytes a texel of level l at (x, y, z) was copied as, by the last region recorded over it; NULL when none was */
static const u8* copied_texel(u32 l, u32 x, u32 y, u32 z) {
    const u8* got = NULL;
    for (u32 i = 0; i < nregs; i++) {
        const VkBufferImageCopy* r = &regs[i];
        u32 x0 = (u32)r->imageOffset.x, y0 = (u32)r->imageOffset.y, z0 = (u32)r->imageOffset.z;
        if (r->imageSubresource.mipLevel == l && x - x0 < r->imageExtent.width && y - y0 < r->imageExtent.height &&
            z - z0 < r->imageExtent.depth)
            got = copied + r->bufferOffset +
                  (((u64)(z - z0) * r->bufferImageHeight + (y - y0)) * r->bufferRowLength + (x - x0)) * 4;
    }
    return got;
}
/* the RGBA8 texel a texture of 4 byte texels has at (x, y, z) of a level at at in guest, its rows rowb bytes */
static u32 guest_texel(u64 at, u32 x, u32 y, u32 z, u32 rowb, u32 lh, u32 lbh, u32 lbd) {
    u32 v = 0;
    for (u32 k = 0; k < 4; k++) v |= (u32)guest[at + bl_offset(x * 4 + k, y, z, rowb, lh, lbh, lbd)] << (8 * k);
    return v;
}
/* a volume in a virtual pool's 64 KiB pages: RGBA8, 208x64x32 (13 GOBs a row) in blocks 1 GOB high and 16 deep, levels
   levels; pages 0 and 2 mapped, and its checks settled. Its size */
static Surf sparse_volume(u32 levels) {
    Surf t = tex(208, 64, 32, levels, 4, 0, 4, 1);
    for (u32 l = 0; l < levels; l++) t.size += bl_level_size(t.w, t.h, 32, &t.f, 0, 4, 0, l, NULL, NULL);
    g_map.count = 2;
    g_map.gva[0] = GVA, g_map.n[0] = 0x10000;
    g_map.gva[1] = GVA + 0x20000, g_map.n[1] = 0x10000;
    copy_bpp = 4, copy_bw = copy_bh = 1;
    t.upload_valid = 1;
    t.hash = mem_hash(t.gva, t.size);
    t.stable = 100;
    t.shash = vk_sample_hash(t.gva, t.size);
    t.tfull = t.checked = g_vk_present;
    t.next_check = g_vk_present + 1000;
    g_tracking.on = 1;
    g_tracking.clock = t.wseen = 20;
    t.ww_epoch = g_tracking.epoch;
    return t;
}

/* a piecewise texture's image, level 0 of 208x64x32 RGBA8 texels: what the regions recorded so far put in it */
static u8 model[208 * 64 * 32 * 4];
static void model_apply(void) {
    for (u32 i = 0; i < nregs; i++) {
        const VkBufferImageCopy* r = &regs[i];
        u32 rl = r->bufferRowLength ? r->bufferRowLength : r->imageExtent.width;
        u32 ih = r->bufferImageHeight ? r->bufferImageHeight : r->imageExtent.height;
        for (u32 z = 0; z < r->imageExtent.depth; z++)
            for (u32 y = 0; y < r->imageExtent.height; y++)
                for (u32 x = 0; x < r->imageExtent.width; x++)
                    memcpy(model + ((((u64)z + r->imageOffset.z) * 64 + y + r->imageOffset.y) * 208 + x +
                                    r->imageOffset.x) *
                                       4,
                           copied + r->bufferOffset + (((u64)z * ih + y) * rl + x) * 4, 4);
    }
}
/* texels of the model that aren't memory's where the volume is mapped (g_map) and zeros in its holes: how many */
static u32 model_wrong(void) {
    u32 wrong = 0;
    for (u32 z = 0; z < 32; z++)
        for (u32 y = 0; y < 64; y++)
            for (u32 x = 0; x < 208; x++) {
                u64 o = bl_offset(x * 4, y, z, 832, 64, 0, 4);
                u32 want = 0, have;
                for (u32 i = 0; i < g_map.count; i++)
                    if (GVA + o >= g_map.gva[i] && GVA + o < g_map.gva[i] + g_map.n[i])
                        want = guest_texel(0, x, y, z, 832, 64, 0, 4);
                memcpy(&have, model + (((u64)z * 64 + y) * 208 + x) * 4, 4);
                wrong += have != want;
            }
    return wrong;
}

/* BC7 encoded again, which stands for an encoder's conversion: a w x h texel level of d3 slices, block linear (blocks
   2^bh GOBs high and 2^bd slices deep) or pitch linear, under a bound of bound blocks a submission. It takes splits
   more submissions (vk_submit_split) and calls conversions of its blocks once each, no submission holds more of them
   than bound (or a row's, where a row has more), and every block lands where the image has it, its bytes the guest's
   encoded */
static void enc_case(u32 w, u32 h, u32 d3, u32 bh, u32 bd, int bl, u32 bound, u32 splits, u32 calls) {
    Surf t = tex(w, h, d3, 1, 16, bh, bd, bl);
    t.f.bw = t.f.bh = 4;
    t.f.vk = VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK;
    t.f.conv = VKC_BC7;
    const u32 bw = (w + 3) / 4, rows = (h + 3) / 4, rowb = bw * 16;
    if (!bl) t.pitch = (rowb + 31) & ~31u;
    stage_used = copied_used = nregs = 0;
    copy_bpp = 16, copy_bw = copy_bh = 4;
    g_enc_bound = bound;
    g_enc_most = 0;
    const u32 splits0 = g_splits, calls0 = g_enc_calls;
    const u64 blocks0 = g_enc_blocks;
    CHECK(tex_upload(&t));
    const u64 most = bound > bw ? bound : bw, blocks = g_enc_blocks - blocks0;
    if (g_splits - splits0 != splits || g_enc_calls - calls0 != calls || g_enc_most > most ||
        blocks != (u64)bw * rows * d3)
        fprintf(
            stderr,
            "BC7 encoded again, %ux%ux%u texels under %u blocks a submission: %u more submissions (%u expected), %u "
            "conversions (%u expected) of %llu blocks (%u), at most %llu blocks in one (%llu allowed)\n",
            w, h, d3, bound, g_splits - splits0, splits, g_enc_calls - calls0, calls, (unsigned long long)blocks,
            bw * rows * d3, (unsigned long long)g_enc_most, (unsigned long long)most);
    CHECK(g_splits - splits0 == splits && g_enc_calls - calls0 == calls && g_enc_most <= most &&
          blocks == (u64)bw * rows * d3);
    u32 lbh = 0, lbd = 0, covered = 0;
    if (bl) bl_level_size(t.w, t.h, d3, &t.f, t.bh, t.bd, t.tile_w, 0, &lbh, &lbd);
    const u32 gw = level_gobs(&t, rowb, rows, d3);
    for (u32 i = 0; i < nregs; i++) {
        const VkBufferImageCopy* r = &regs[i];
        const u32 y0 = (u32)r->imageOffset.y / 4, z0 = (u32)r->imageOffset.z, n = (r->imageExtent.height + 3) / 4;
        const u64 pitch = (u64)r->bufferRowLength / 4 * 16, height = r->bufferImageHeight / 4;
        CHECK(r->imageOffset.x == 0 && r->imageExtent.width == w && y0 + n <= rows && pitch >= rowb && height >= n);
        for (u32 z = z0; z < z0 + r->imageExtent.depth; z++)
            for (u32 y = y0; y < y0 + n; y++)
                for (u32 x = 0; x < rowb; x++) {
                    u64 o = bl ? bl_offset_g(x, y, z, gw, rows, lbh, lbd) : ((u64)z * rows + y) * t.pitch + x;
                    CHECK(copied[r->bufferOffset + ((u64)(z - z0) * height + (y - y0)) * pitch + x] ==
                          (guest[o] ^ 0x5A));
                }
        covered += n * r->imageExtent.depth;
    }
    CHECK(covered == rows * d3);
}

static u32 g_image_copies;
static void count_copy_image(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, u32 n,
                             const VkImageCopy* r) {
    (void)cb, (void)src, (void)sl, (void)dst, (void)dl, (void)n, (void)r;
    g_image_copies++;
}
/* tex_take_drawn looks for the drawn targets over a texture again only once something it could take may have changed
   (vk_rt_take_gen) or the texture was loaded again (its wgen): with nothing over it, with a target whose memory is
   newer than its pixels, and with one it took, a second bind searches nothing. A search that copied a target leaves it
   settled too: the target's next draw moves the count */
static void check_take_skip(void) {
    Surf t = tex(64, 64, 1, 1, 4, 2, 0, 1), s = tex(64, 64, 1, 1, 4, 2, 0, 1);
    const u32 stretches = g_stretch_begins;
    s.is_rt = 1;
    s.sw = s.w;
    s.sh = s.h;
    s.img = (VkImage)(uintptr_t)0x2B7;
    t.wgen = 7;
    s.wgen = 3;
    vkCmdCopyImage = count_copy_image;
    g_drawn_searches = g_image_copies = 0;
    tex_take_drawn(&t);
    tex_take_drawn(&t);
    CHECK(g_drawn_searches == 1); /* nothing over it, nothing moved */
    g_take_gen_now++;
    tex_take_drawn(&t);
    CHECK(g_drawn_searches == 2); /* the count moved */
    t.wgen++;
    tex_take_drawn(&t);
    CHECK(g_drawn_searches == 3); /* loaded again */
    g_drawn_target = &s;
    g_take_gen_now++;
    tex_take_drawn(&t);
    tex_take_drawn(&t);
    CHECK(g_drawn_searches == 4 && g_image_copies == 0); /* memory newer than the target's pixels: nothing to take */
    g_drawn_fresh = 1;
    s.wgen++;
    g_take_gen_now++; /* drawn again */
    tex_take_drawn(&t);
    tex_take_drawn(&t);
    CHECK(g_drawn_searches == 5 && g_image_copies == 1); /* taken once */
    /* the one search that copied is one stretch of the runtime's own work; those that copied nothing are none */
    CHECK(g_stretch_begins == stretches + 1 && g_stretch_ends == g_stretch_begins);
    /* a texture sampled from level 1 on (made at half its resolution): its level 0 gets its memory back for the
       target drawn for it, which is copied into it, and the texture samples from level 0 again */
    Surf half = tex(64, 64, 1, 2, 4, 2, 0, 1);
    half.sparse = half.shed = 1;
    half.lod_floor = 1;
    half.wgen = 9;
    g_sparse.on = 1;
    g_sparse.bound = 2; /* level 1 alone */
    g_drawn_target = &s;
    g_drawn_fresh = 1;
    s.wgen++;
    g_take_gen_now++;
    g_image_copies = 0;
    tex_take_drawn(&half);
    CHECK(g_image_copies == 1 && half.lod_floor == 0 && g_sparse.bound == 3);
    /* where the level finds no memory, the target is not copied into it, and is counted: tried again at the next
       bind */
    const u64 unbound = vk_tex_take_unbound();
    half.lod_floor = 1;
    g_sparse.bound = 2;
    g_sparse.fail = 1;
    s.wgen++;
    g_take_gen_now++;
    g_image_copies = 0;
    tex_take_drawn(&half);
    CHECK(g_image_copies == 0 && half.lod_floor == 1 && g_sparse.bound == 2 && vk_tex_take_unbound() == unbound + 1);
    g_sparse.fail = 0;
    g_sparse.on = 0;
    g_drawn_target = NULL;
    g_drawn_fresh = 0;
    vkCmdCopyImage = NULL;
}

static void no_format_features(VkPhysicalDevice phys, VkFormat format, VkFormatProperties* props) {
    (void)phys, (void)format;
    memset(props, 0, sizeof *props);
}
static void one_mib(VkDevice dev, VkImage img, VkMemoryRequirements* req) {
    (void)dev, (void)img;
    *req = (VkMemoryRequirements){.size = 1u << 20, .alignment = 0x10000};
}
/* Under memory pressure a texture with levels is made with its finest level never bound, sampled from the next one on
   (texture_half_res, Always here). Not one with drawn targets over its memory: its texels come from them, and the
   first level's would go into memory that is not there */
static void check_create_over_targets(void) {
    const VkFmt f = {.vk = VK_FORMAT_R8G8B8A8_UNORM, .bpp = 4, .bw = 1, .bh = 1, .conv = VKC_NONE};
    const int half = g_settings.texture_half_res, sparse = g_vk.sparse, resident = g_vk.resident,
              min_lod = g_vk.has_view_min_lod;
    const VkBool32 residency = g_vk.feat.sparseResidencyImage2D;
    Surf s = tex(64, 64, 1, 1, 4, 2, 0, 1);
    s.is_rt = 1;
    g_settings.texture_half_res = 2;
    g_vk.sparse = g_vk.resident = g_vk.has_view_min_lod = 1;
    g_vk.feat.sparseResidencyImage2D = VK_TRUE;
    vkGetPhysicalDeviceFormatProperties = no_format_features;
    vkGetImageMemoryRequirements = one_mib;
    g_sparse.on = 1;
    g_drawn_target = NULL;
    Surf* alone = tex_create(GVA, 64, 64, 1, 1, 2, VK_IMAGE_VIEW_TYPE_2D, f, 0x08, 1, 2, 0, 0, 0, 0x10000, 0, 0, 0);
    CHECK(alone && alone->shed && alone->lod_floor == 1); /* nothing drawn over it: at half its resolution */
    g_drawn_target = &s;
    const u32 images = g_crop_images;
    g_crop_images = 1; /* an image of the cache's: the whole texture's */
    Surf* over = tex_create(GVA, 64, 64, 1, 1, 2, VK_IMAGE_VIEW_TYPE_2D, f, 0x08, 1, 2, 0, 0, 0, 0x10000, 0, 0, 0);
    CHECK(over && !over->shed && !over->sparse && over->lod_floor == 0); /* over a drawn target: whole */
    g_drawn_target = NULL;
    g_crop_images = images;
    free(alone);
    free(over);
    g_sparse.on = 0;
    vkGetPhysicalDeviceFormatProperties = NULL;
    vkGetImageMemoryRequirements = NULL;
    g_settings.texture_half_res = half;
    g_vk.sparse = sparse, g_vk.resident = resident, g_vk.has_view_min_lod = min_lod;
    g_vk.feat.sparseResidencyImage2D = residency;
}

/* A copy of a target for a draw's read (rt_crop: a read narrower than the target, or in another format; vk_rt_snapshot:
   a feedback draw's read of the whole) is reused after the writes of the draws that sampled it (render.c's draws
   call vk_rt_copy_drawn for each target write; g_vk_drawing is the draw being recorded), until a texture barrier
   (g_vk_texture_epoch). A write by a draw that sampled none of it, or by none at all (a clear), has it copied again
   at the next read. A guest-size copy (rt_guest) still follows each draw. Each read is counted in copies of the image
   (vkCmdCopyImage) and in g_vk_rt_copy_writes */
static void check_crop_reuse(void) {
    Surf rt = tex(800, 448, 1, 1, 4, 2, 0, 1);
    VkFmt as = rt.f;
    as.vk = VK_FORMAT_R32_UINT; /* the same texel size, read as another format */
    rt.is_rt = 1;
    rt.sw = rt.w;
    rt.sh = rt.h;
    rt.img = (VkImage)(uintptr_t)0x3C7;
    rt.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    rt.wgen = 1;
    vkCmdCopyImage = count_copy_image;
    g_crop_images = 1;
    g_image_copies = 0;
    u64 writes = g_vk_rt_copy_writes, epoch = g_vk_texture_epoch, draw = 1000;
    /* the first read copies */
    g_vk_drawing = ++draw;
    Surf* c = rt_crop(&rt, 792, 448, NULL);
    CHECK(c && c != &rt && c->w == 792 && c->h == 448 && c->crop_gen == rt.wgen && c->fb_gen == rt.wgen);
    CHECK(g_image_copies == 1 && g_vk_rt_copy_writes == writes + 1);
    /* read again with no draw since: the same copy */
    CHECK(rt_crop(&rt, 792, 448, NULL) == c && g_image_copies == 1);
    /* three draws, each sampling it and writing the target, with no texture barrier: the copy is reused */
    for (int i = 0; i < 3; i++) {
        rt.wgen++;
        vk_rt_copy_drawn(&rt);
        g_vk_drawing = ++draw;
        CHECK(rt_crop(&rt, 792, 448, NULL) == c);
    }
    CHECK(g_image_copies == 1 && g_vk_rt_copy_writes == writes + 1);
    /* a texture barrier after those draws: copied once, then reused */
    g_vk_texture_epoch++;
    CHECK(rt_crop(&rt, 792, 448, NULL) == c && c->crop_gen == rt.wgen && c->crop_epoch == g_vk_texture_epoch);
    CHECK(g_image_copies == 2 && g_vk_rt_copy_writes == writes + 2);
    CHECK(rt_crop(&rt, 792, 448, NULL) == c && g_image_copies == 2);
    /* a draw that sampled none of it writes the target: the next read copies, though no barrier came */
    g_vk_drawing = ++draw;
    rt.wgen++;
    vk_rt_copy_drawn(&rt);
    g_vk_drawing = ++draw;
    CHECK(rt_crop(&rt, 792, 448, NULL) == c && g_image_copies == 3 && c->fb_gen == rt.wgen);
    /* that draw sampled it and writes the target, twice (an attachment, then its programmable blend): still the copy;
       a clear after it, outside any draw: copied again */
    rt.wgen++;
    vk_rt_copy_drawn(&rt);
    rt.wgen++;
    vk_rt_copy_drawn(&rt);
    CHECK(c->fb_gen == rt.wgen);
    g_vk_drawing = 0;
    rt.wgen++;
    vk_rt_copy_drawn(&rt);
    CHECK(c->fb_gen != rt.wgen);
    g_vk_drawing = ++draw;
    CHECK(rt_crop(&rt, 792, 448, NULL) == c && g_image_copies == 4);
    /* another size, and another format: each a copy of its own, made at its first read */
    Surf* d = rt_crop(&rt, 800, 440, NULL);
    Surf* e = rt_crop(&rt, 800, 448, &as);
    CHECK(d && e && d != c && e != c && d != e && e->f.vk == VK_FORMAT_R32_UINT);
    CHECK(g_image_copies == 6 && g_vk_rt_copy_writes == writes + 6);
    /* the draw that read them writes the target: the last copy it took (e) stands for that, the others don't */
    rt.wgen++;
    vk_rt_copy_drawn(&rt);
    g_vk_drawing = ++draw;
    CHECK(rt_crop(&rt, 800, 448, &as) == e && g_image_copies == 6);
    CHECK(rt_crop(&rt, 800, 440, NULL) == d && g_image_copies == 7);
    /* a same-size read (vk_rt_snapshot, a feedback draw's) follows the same rule */
    Surf* sn = vk_rt_snapshot(&rt, 1);
    CHECK(sn && sn != &rt && g_image_copies == 8 && sn->fb_gen == rt.wgen);
    for (int i = 0; i < 3; i++) { /* three feedback draws, each sampling it and writing the target */
        rt.wgen++;
        vk_rt_copy_drawn(&rt);
        g_vk_drawing = ++draw;
        CHECK(vk_rt_snapshot(&rt, 1) == sn && g_image_copies == 8);
    }
    g_vk_texture_epoch++;
    CHECK(vk_rt_snapshot(&rt, 1) == sn && g_image_copies == 9);
    g_vk_drawing = ++draw; /* a draw that samples nothing of it writes the target */
    rt.wgen++;
    vk_rt_copy_drawn(&rt);
    CHECK(vk_rt_snapshot(&rt, 1) == sn && g_image_copies == 10 && sn->fb_gen == rt.wgen);
    g_vk_drawing = 0;
    while (rt.crop) {
        Surf* x = rt.crop;
        rt.crop = x->next;
        free(x);
    }
    g_vk_texture_epoch = epoch;
    g_crop_images = 0;
    vkCmdCopyImage = NULL;
}

/* the regions recorded since nregs was cleared, each against memory: the texels or blocks of level l of layer
   `layer` of t it holds, where it puts them, through the layout walked byte by byte. 1 when (layer, l, u, v), a texel
   or block of a level, is in one of them */
static int region_has(u32 layer, u32 l, u32 u, u32 v, u32 bw, u32 bh) {
    for (u32 i = 0; i < nregs; i++) {
        const VkBufferImageCopy* r = &regs[i];
        u32 x0 = (u32)r->imageOffset.x / bw, y0 = (u32)r->imageOffset.y / bh;
        if (r->imageSubresource.mipLevel == l && r->imageSubresource.baseArrayLayer == layer &&
            u - x0 < (r->imageExtent.width + bw - 1) / bw && v - y0 < (r->imageExtent.height + bh - 1) / bh)
            return 1;
    }
    return 0;
}
static void regions_match(const Surf* t) {
    const VkFmt* f = &t->f;
    u32 d3 = t->type == VK_IMAGE_VIEW_TYPE_3D ? t->depth3d : 1;
    for (u32 i = 0; i < nregs; i++) {
        const VkBufferImageCopy* r = &regs[i];
        u32 l = r->imageSubresource.mipLevel, layer = r->imageSubresource.baseArrayLayer, lbh = 0, lbd = 0;
        u64 at = (u64)layer * t->layer_size;
        for (u32 k = 0; k < l; k++) at += bl_level_size(t->w, t->h, d3, f, t->bh, t->bd, t->tile_w, k, NULL, NULL);
        u32 lw = t->w >> l ? t->w >> l : 1, lh = t->h >> l ? t->h >> l : 1, ld = d3 >> l ? d3 >> l : 1;
        u32 tw = (lw + f->bw - 1) / f->bw, th = (lh + f->bh - 1) / f->bh, rowb = tw * f->bpp;
        if (t->bl) bl_level_size(t->w, t->h, d3, f, t->bh, t->bd, t->tile_w, l, &lbh, &lbd);
        u32 gw = level_gobs(t, rowb, th, ld), u0 = (u32)r->imageOffset.x / f->bw, v0 = (u32)r->imageOffset.y / f->bh;
        u32 z0 = (u32)r->imageOffset.z, uw = (r->imageExtent.width + f->bw - 1) / f->bw;
        u32 uh = (r->imageExtent.height + f->bh - 1) / f->bh;
        u64 rl = (u64)(r->bufferRowLength ? r->bufferRowLength : r->imageExtent.width) / f->bw * f->bpp;
        u64 ih = (r->bufferImageHeight ? r->bufferImageHeight : r->imageExtent.height) / f->bh;
        CHECK(layer < t->layers && u0 + uw <= tw && v0 + uh <= th && z0 + r->imageExtent.depth <= ld &&
              rl >= uw * f->bpp);
        for (u32 z = 0; z < r->imageExtent.depth; z++)
            for (u32 y = 0; y < uh; y++)
                for (u32 x = 0; x < uw * f->bpp; x++) {
                    u64 o = t->bl ? bl_offset_g(u0 * f->bpp + x, v0 + y, z0 + z, gw, th, lbh, lbd)
                                  : ((u64)(z0 + z) * th + v0 + y) * t->pitch + u0 * f->bpp + x;
                    CHECK(copied[r->bufferOffset + ((u64)z * ih + y) * rl + x] == guest[at + o]);
                }
    }
}
/* the check that follows a write: a new frame and epoch, the regions recorded from none, and the loads it made
   (vk_tex_stats, vk_tex_partial_stats) as bytes loaded, and how many of them some blocks alone */
static void check_after(Surf* t, u64* bytes, u64* partial) {
    u64 loads, b0, b1, p0, p1, pb;
    g_vk_present++;
    g_tracking.epoch++;
    stage_used = copied_used = nregs = 0;
    vk_tex_stats(&loads, &b0);
    vk_tex_partial_stats(&p0, &pb);
    CHECK(tex_check(t, t->gva) == t);
    vk_tex_stats(&loads, &b1);
    vk_tex_partial_stats(&p1, &pb);
    *bytes = b1 - b0;
    *partial = p1 - p0;
    regions_match(t);
}
/* the CPU writes n bytes of guest at o (each xored with 0x5A), which the next check takes in */
static void cpu_write(u64 o, u32 n) {
    for (u32 i = 0; i < n; i++) guest[o + i] ^= 0x5A;
    g_tracking.pending = 1;
    g_tracking.at = o, g_tracking.len = n;
    g_tracking.nruns = 0;
}
/* a check that finds nothing loads nothing */
static void check_quiet(Surf* t) {
    u64 bytes, partial;
    check_after(t, &bytes, &partial);
    CHECK(bytes == 0 && partial == 0 && nregs == 0);
}
/* a texture loaded whole: write tracking answers for it from its clock as it is now (40 when it starts) */
static void loaded(Surf* t) {
    copy_bpp = t->f.bpp, copy_bw = t->f.bw, copy_bh = t->f.bh;
    stage_used = copied_used = nregs = 0;
    CHECK(tex_upload(t) && t->upload_valid);
    t->hash = mem_hash(t->gva, t->size);
    t->checked = g_vk_present;
    t->gw = gpu_mem_generation();
    if (!g_tracking.on) g_tracking.clock = 40;
    g_tracking.on = 1;
    t->wseen = g_tracking.clock;
    t->ww_epoch = g_tracking.epoch;
}
/* A block linear texture loaded whole takes the CPU's and the GPU's writes a block at a time (tex_check_pieces,
   tex_patch): RGBA8 256x256 of 9 levels in 2 layers, its big levels in blocks 16 GOBs high (8 KiB, two pages). Each
   write loads the blocks of its pages, which hold memory's bytes, and nothing else: 16 bytes in a block's second page
   load the block (both pages); a write across levels 3 and 4 the blocks of both pages, levels 4 to 8 in the second (the
   mip tail); the GPU's write and the CPU's in one check both. More pages than a check keeps load less than the whole
   texture of 512x1536. Every page written with the bytes it had is more than half the texture: hashed while the hash
   is the image's, which loads nothing, else loaded whole. Without write tracking a write loads all of it, found by
   its hash */
static void check_block_linear_changes(void) {
    Surf t = tex(256, 256, 1, 9, 4, 4, 0, 1);
    u64 lvl[10] = {0}, bytes, partial;
    t.layers = 2;
    t.type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    t.layer_size = bl_layer_size(256, 256, 1, &t.f, 4, 0, 0, 9);
    for (u32 l = 0; l < 9; l++) lvl[l + 1] = lvl[l] + bl_level_size(256, 256, 1, &t.f, 4, 0, 0, l, NULL, NULL);
    t.size = t.layer_size + lvl[9];
    CHECK(lvl[3] == 0x54000 && lvl[4] == 0x55000 && lvl[9] - lvl[4] == 3 * 1024 && t.layer_size == 0x56000);
    loaded(&t);
    /* every page written with the bytes it had: more than half the texture, which its hash finds unchanged */
    g_tracking.pending = 1;
    g_tracking.at = 0, g_tracking.len = t.size;
    g_hashes = 0;
    check_after(&t, &bytes, &partial);
    CHECK(bytes == 0 && partial == 0 && nregs == 0 && g_hashes);
    /* 16 bytes of texel (100, 200) of level 0 of layer 1: GOB column 6, the second row of blocks, its second page */
    const u64 a = t.layer_size + bl_offset(400, 200, 0, 1024, 256, 4, 0);
    CHECK(a % 8192 >= 4096);
    cpu_write(a, 16);
    check_after(&t, &bytes, &partial);
    CHECK(bytes == 8192 && partial == 1 && nregs == 1 && region_has(1, 0, 100, 200, 1, 1));
    CHECK(regs[0].imageOffset.x == 96 && regs[0].imageOffset.y == 128 && regs[0].imageExtent.width == 16 &&
          regs[0].imageExtent.height == 128);
    check_quiet(&t);
    /* 32 bytes across levels 3 and 4 of layer 0: all of level 3 (its two blocks, a run of a row of blocks) and levels 4
       to 8, each a region */
    cpu_write(lvl[4] - 16, 32);
    check_after(&t, &bytes, &partial);
    CHECK(bytes == 4096 + 3 * 1024 && partial == 1 && nregs == 6);
    for (u32 l = 3; l < 9; l++) CHECK(region_has(0, l, 0, 0, 1, 1));
    check_quiet(&t);
    /* the GPU writes 64 bytes of level 1 of layer 1 and the CPU 4 of level 0 of layer 0 before one check */
    g_gpu_writes.gen = gpu_mem_generation() + 1;
    g_gpu_writes.at = GVA + t.layer_size + lvl[1] + bl_offset(64, 100, 0, 512, 128, 4, 0), g_gpu_writes.len = 64;
    for (u32 i = 0; i < 64; i++) guest[g_gpu_writes.at - GVA + i] ^= 0x33;
    cpu_write(bl_offset(1000, 3, 0, 1024, 256, 4, 0), 4);
    check_after(&t, &bytes, &partial);
    CHECK(bytes == 2 * 8192 && partial == 1 && nregs == 2 && region_has(1, 1, 16, 100, 1, 1) &&
          region_has(0, 0, 250, 3, 1, 1));
    check_quiet(&t);
    /* 260 pages apart, each a byte written: more than the 256 pieces a check keeps. The closest go as one, over the
       pages between them (the first 5 written, a run of 5 blocks), the others a block each: less than the whole */
    Surf big = tex(512, 1536, 1, 1, 4, 4, 0, 1);
    big.size = bl_level_size(512, 1536, 1, &big.f, 4, 0, 0, 0, NULL, NULL);
    CHECK(big.size == 3u << 20);
    loaded(&big);
    g_tracking.pending = 1;
    g_tracking.nruns = 260;
    for (u32 k = 0; k < 260; k++) {
        guest[k * 0x2000 + 0x123] ^= 0x5A;
        g_tracking.run[k].at = k * 0x2000 + 0x123, g_tracking.run[k].len = 1;
    }
    check_after(&big, &bytes, &partial);
    CHECK(partial == 1 && bytes == 260 * 8192 && nregs == 256);
    for (u32 k = 0; k < 260; k++) {
        u32 b = k * 0x2000 / 8192; /* the block, a GOB across and 128 rows */
        CHECK(region_has(0, 0, b % 32 * 16, b / 32 * 128, 1, 1));
    }
    check_quiet(&big);
    /* every page written with the bytes it had again, with the hash no longer the image's: loaded whole, unhashed */
    g_tracking.pending = 1;
    g_tracking.at = 0, g_tracking.len = t.size;
    g_hashes = 0;
    check_after(&t, &bytes, &partial);
    CHECK(bytes == t.size && partial == 0 && g_hashes == 0);
    /* without write tracking the same texture's write is found by its hash, which loads all of it */
    memset(&g_tracking, 0, sizeof g_tracking);
    t.stable = 0;
    guest[a] ^= 0x5A;
    check_after(&t, &bytes, &partial);
    CHECK(bytes == t.size && partial == 0);
    memset(&g_gpu_writes, 0, sizeof g_gpu_writes);
}
/* A block linear depth texture with no stencil takes a write a block at a time, as a color one does (tex_patchable):
   D16 512x512 in blocks 16 GOBs high (8 KiB). Its region copies the depth aspect from an offset of 16 bytes, as a copy
   into a depth aspect needs (a multiple of 4). So does a texture that render targets' pixels were copied into
   (took_drawn), depth or color: tex_take_drawn copies the targets again over the blocks loaded. With stencil, a depth
   texture still loads whole */
static void check_depth_changes(void) {
    Surf t = tex(512, 512, 1, 1, 2, 4, 0, 1);
    u64 bytes, partial;
    t.f.vk = VK_FORMAT_D16_UNORM;
    t.f.depth = 1;
    t.size = t.layer_size = bl_level_size(512, 512, 1, &t.f, 4, 0, 0, 0, NULL, NULL);
    loaded(&t);
    /* 8 bytes of texel (100, 300): GOB column 3, the third row of blocks */
    const u64 a = bl_offset(200, 300, 0, 1024, 512, 4, 0);
    cpu_write(a, 8);
    check_after(&t, &bytes, &partial);
    CHECK(bytes == 8192 && partial == 1 && nregs == 1 && region_has(0, 0, 100, 300, 1, 1));
    CHECK(regs[0].imageSubresource.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT);
    check_quiet(&t);
    /* two blocks, two pieces: each a depth copy from an offset in the scratch buffer that is a multiple of 16 (a
       depth copy's has to be of 4), the second one's past the first's bytes */
    const u64 a2 = bl_offset(200, 100, 0, 1024, 512, 4, 0);
    for (u32 i = 0; i < 8; i++) guest[a + i] ^= 0x5A, guest[a2 + i] ^= 0x5A;
    g_tracking.pending = 1;
    g_tracking.nruns = 2;
    g_tracking.run[0].at = a2, g_tracking.run[0].len = 8;
    g_tracking.run[1].at = a, g_tracking.run[1].len = 8;
    check_after(&t, &bytes, &partial);
    CHECK(bytes == 16384 && partial == 1 && nregs == 2 && region_has(0, 0, 100, 300, 1, 1) &&
          region_has(0, 0, 100, 100, 1, 1));
    for (u32 k = 0; k < nregs; k++)
        CHECK(regs[k].imageSubresource.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT && regs_src[k] % 16 == 0);
    CHECK(regs_src[0] != regs_src[1]);
    check_quiet(&t);
    /* targets' pixels copied in: still the block alone, and a new wgen, so that tex_take_drawn copies the targets drawn
       fresh again over the piece */
    t.took_drawn = 1;
    const u32 wgen = t.wgen;
    cpu_write(a, 8);
    check_after(&t, &bytes, &partial);
    CHECK(bytes == 8192 && partial == 1 && nregs == 1 && region_has(0, 0, 100, 300, 1, 1));
    CHECK(t.wgen != wgen);
    check_quiet(&t);
    /* a color texture the same */
    Surf c = tex(256, 256, 1, 1, 4, 4, 0, 1);
    c.size = c.layer_size = bl_level_size(256, 256, 1, &c.f, 4, 0, 0, 0, NULL, NULL);
    loaded(&c);
    c.took_drawn = 1;
    cpu_write(bl_offset(400, 200, 0, 1024, 256, 4, 0), 16);
    check_after(&c, &bytes, &partial);
    CHECK(bytes == 8192 && partial == 1 && nregs == 1 && region_has(0, 0, 100, 200, 1, 1));
    check_quiet(&c);
    /* with stencil: no pieces, loaded whole (only the flag tex_patchable reads is set, on the D16 texture) */
    t.f.stencil = 1;
    t.took_drawn = 0;
    loaded(&t);
    cpu_write(a, 8);
    check_after(&t, &bytes, &partial);
    CHECK(bytes == t.size && partial == 0);
    memset(&g_tracking, 0, sizeof g_tracking);
}
/* A block of a texture that a GPU result holds loads from the result, read in place by the move (stage_bl's table of
   runs, vk_bl_move_src): staging has other bytes there (0xEE), and the region's bytes are guest memory's
   (regions_match). A result over part of the block only gives that part, and the rest comes from staging */
static void check_inplace_loads(void) {
    Surf t = tex(256, 256, 1, 1, 4, 4, 0, 1);
    u64 bytes, partial;
    t.size = t.layer_size = bl_level_size(256, 256, 1, &t.f, 4, 0, 0, 0, NULL, NULL);
    loaded(&t);
    const u64 a = bl_offset(400, 200, 0, 1024, 256, 4, 0), block = a & ~8191ull;
    g_inres.at = block, g_inres.len = 8192, g_inres.reads = 0;
    cpu_write(a, 16);
    check_after(&t, &bytes, &partial);
    CHECK(bytes == 8192 && partial == 1 && nregs == 1 && g_inres.reads == 1);
    check_quiet(&t);
    g_inres.at = block + 4096, g_inres.len = 1024, g_inres.reads = 0;
    cpu_write(a, 16);
    check_after(&t, &bytes, &partial);
    CHECK(bytes == 8192 && partial == 1 && nregs == 1 && g_inres.reads == 1);
    check_quiet(&t);
    g_inres = (typeof(g_inres)){0};
    memset(&g_tracking, 0, sizeof g_tracking);
}
/* A texture loaded whole in two runs of host memory and no holes, for which write tracking can't tell: one walk of its
   runs finds that (tex_check_pieces), and its contents are checked, without a second walk to ask again */
static void check_untracked_runs(void) {
    Surf t = tex(64, 64, 1, 1, 4, 2, 0, 1);
    u64 bytes, partial;
    t.size = bl_level_size(64, 64, 1, &t.f, 2, 0, 0, 0, NULL, NULL);
    loaded(&t);
    g_map.count = 2;
    g_map.gva[0] = GVA, g_map.n[0] = 8192;
    g_map.gva[1] = GVA + 8192, g_map.n[1] = t.size - 8192;
    g_walks = 0;
    check_after(&t, &bytes, &partial);
    CHECK(g_walks == 1 && bytes == 0);
    g_map.count = 0;
    memset(&g_tracking, 0, sizeof g_tracking);
}

/* A pitch linear texture loaded whole takes a write as the rows it lies in (tex_patch_pitch): of a row, the texels its
   pages cover, and rows after one another that cover the same texels as one region. RGBA8 3000x300 in rows of 12288
   bytes (three pages): a 64x64 region at (1100, 50), whose bytes are in the second page of each row, is one region of
   texels 1024 to 2047 of its 64 rows. A byte in each of its 300 rows, more pieces than a check keeps: the closest
   join, rows 0 to 44 whole, and the others' first page each as one region. 1000x100 in rows of 4352 bytes, which pages
   cut: a byte of the second page loads rows 0 and 1 whole. 2000x200 in rows of 8448 bytes: a byte at the start of
   each of rows 10 to 29, each in a page of its own that it shares with the row before, loads rows 9 to 29 once, in
   three regions (row 16 starts a page). Without write tracking a write loads all of it */
static void check_pitch_linear_changes(void) {
    Surf t = tex(3000, 300, 1, 1, 4, 0, 0, 0), c = tex(1000, 100, 1, 1, 4, 0, 0, 0);
    u64 bytes, partial;
    t.pitch = 12288;
    t.layer_size = t.size = 12288 * 300;
    loaded(&t);
    g_tracking.pending = 1;
    g_tracking.nruns = 64;
    for (u32 k = 0; k < 64; k++) {
        u64 o = (u64)(50 + k) * 12288 + 1100 * 4;
        for (u32 i = 0; i < 256; i++) guest[o + i] ^= 0x5A;
        g_tracking.run[k].at = o, g_tracking.run[k].len = 256;
    }
    check_after(&t, &bytes, &partial);
    CHECK(partial == 1 && nregs == 1 && bytes == 64 * 4096);
    CHECK(regs[0].imageOffset.x == 1024 && regs[0].imageOffset.y == 50 && regs[0].imageExtent.width == 1024 &&
          regs[0].imageExtent.height == 64);
    check_quiet(&t);
    g_tracking.pending = 1;
    g_tracking.nruns = 300;
    for (u32 k = 0; k < 300; k++) {
        guest[k * 12288 + 100] ^= 0x5A;
        g_tracking.run[k].at = k * 12288 + 100, g_tracking.run[k].len = 1;
    }
    check_after(&t, &bytes, &partial);
    CHECK(partial == 1 && nregs == 2 && bytes == 45 * 12000 + 255 * 4096);
    CHECK(regs[0].imageExtent.width == 3000 && regs[0].imageExtent.height == 45 && regs[1].imageOffset.y == 45 &&
          regs[1].imageExtent.width == 1024 && regs[1].imageExtent.height == 255);
    check_quiet(&t);
    c.pitch = 4352;
    c.layer_size = c.size = 4352 * 100;
    loaded(&c);
    cpu_write(4096 + 100, 1);
    check_after(&c, &bytes, &partial);
    CHECK(partial == 1 && nregs == 1 && bytes == 2 * 4000 && regs[0].imageOffset.y == 0 &&
          regs[0].imageExtent.height == 2 && regs[0].imageExtent.width == 1000);
    check_quiet(&c);
    Surf d = tex(2000, 200, 1, 1, 4, 0, 0, 0);
    d.pitch = 8448;
    d.layer_size = d.size = 8448 * 200;
    loaded(&d);
    g_tracking.pending = 1;
    g_tracking.nruns = 20;
    for (u32 k = 0; k < 20; k++) {
        guest[(10 + k) * 8448] ^= 0x5A;
        g_tracking.run[k].at = (10 + k) * 8448, g_tracking.run[k].len = 1;
    }
    check_after(&d, &bytes, &partial);
    CHECK(partial == 1 && nregs == 3 && bytes == 7 * 8000 + 4096 + 14 * 8000);
    CHECK(regs[0].imageOffset.y == 9 && regs[0].imageExtent.height == 7 && regs[2].imageOffset.y == 16 &&
          regs[2].imageExtent.height == 14);
    check_quiet(&d);
    memset(&g_tracking, 0, sizeof g_tracking);
    t.stable = 0;
    guest[100] ^= 0x5A;
    check_after(&t, &bytes, &partial);
    CHECK(bytes == t.size && partial == 0);
}
/* An ASTC texture loaded whole takes a write as the blocks of the runs of GOBs its pages are in, decoded again
   (level_patch_astc): 6x6 blocks, 600x384 texels, 100x64 blocks in rows of 25 GOBs, blocks 8 GOBs high (4 KiB, a
   page). A byte of GOB column 7 decodes its run, 4 ASTC blocks of 64 rows, 24x384 texels at (168, 0), on whole 4x4
   blocks for BC7 (168 and 24 are multiples of 12); one of the last column, the level's edge, 24 texels at 576 */
static void check_astc_changes(void) {
    Surf t = tex(600, 384, 1, 1, 16, 3, 0, 1);
    u64 bytes, partial;
    t.f.bw = t.f.bh = 6;
    t.f.conv = VKC_ASTC;
    t.f.vk = VK_FORMAT_BC7_UNORM_BLOCK;
    t.size = t.layer_size = bl_level_size(600, 384, 1, &t.f, 3, 0, 0, 0, NULL, NULL);
    CHECK(t.size == 25 * 4096);
    loaded(&t);
    for (u32 column = 7; column < 32; column += 17) { /* 7, then 24 */
        cpu_write(column * 4096 + 100, 1);
        nastc = 0;
        astc_used = 0;
        astc_append = 1;
        check_after(&t, &bytes, &partial);
        CHECK(partial == 1 && bytes == 4096 && nastc == 1 && astc_calls[0].x == column * 24 && astc_calls[0].y == 0 &&
              astc_calls[0].w == 24 && astc_calls[0].h == 384 && astc_calls[0].x % 12 == 0);
        for (u32 y = 0; y < 64; y++)
            for (u32 x = 0; x < 4 * 16; x++)
                CHECK(astc_out[y * 64 + x] == guest[bl_offset_g(column * 64 + x, y, 0, 25, 64, 3, 0)]);
        check_quiet(&t);
    }
    astc_append = 0;
    memset(&g_tracking, 0, sizeof g_tracking);
}

/* the regions recorded into a texture of 4-byte texels with layers (rows of whole tiles where tile_w says) against
   guest's layout: every texel each copies where the layout has it in its level and layer. The texels each copied of
   each level of each layer go in covered */
static void check_layer_regions(const Surf* t, u32 covered[2][16]) {
    memset(covered, 0, 2 * 16 * sizeof(u32));
    for (u32 i = 0; i < nregs; i++) {
        const VkBufferImageCopy* r = &regs[i];
        const u32 l = r->imageSubresource.mipLevel, k = r->imageSubresource.baseArrayLayer;
        const u32 lw = t->w >> l ? t->w >> l : 1, lh = t->h >> l ? t->h >> l : 1;
        const u32 rl = r->bufferRowLength ? r->bufferRowLength : r->imageExtent.width;
        u32 lbh, lbd;
        u64 at = k * t->layer_size;
        CHECK(k < 2 && l < t->levels && r->imageExtent.depth == 1);
        for (u32 j = 0; j < l; j++) at += bl_level_size(t->w, t->h, 1, &t->f, t->bh, t->bd, t->tile_w, j, NULL, NULL);
        bl_level_blocks(t->h, 1, &t->f, t->bh, t->bd, l, &lbh, &lbd);
        const u32 gobs = level_gobs(t, lw * 4, lh, 1);
        for (u32 y = 0; y < r->imageExtent.height; y++)
            for (u32 x = 0; x < r->imageExtent.width; x++) {
                const u32 tx = (u32)r->imageOffset.x + x, ty = (u32)r->imageOffset.y + y;
                CHECK(tx < lw && ty < lh);
                CHECK(!memcmp(copied + r->bufferOffset + ((u64)y * rl + x) * 4,
                              guest + at + bl_offset_g(tx * 4, ty, 0, gobs, lh, lbh, 0), 4));
            }
        covered[k][l] += r->imageExtent.width * r->imageExtent.height;
    }
}
/* A texture with memory only where it is mapped, of 2 layers: 256x256 RGBA8 in tiles of 128x128 texels (8 GOBs
   across, blocks 16 high), 9 levels, the device's blocks a tile, its mip tail from level 2 and one a layer. Each layer
   is 4 bricks of level 0, 1 of level 1, then the tail's levels in a tile of their own: 6 tiles. Mapped: tile 1 of
   level 0 of layer 0, level 1 of layer 1 and layer 1's mip tail, which take memory and are loaded, each texel in its
   level and layer and nothing else. Then 4 KiB of layer 0's mip tail mapped: the tail gets memory and is loaded whole,
   its texels undefined until then */
static void check_resident_layers(void) {
    Surf t = tex(256, 256, 1, 9, 4, 4, 0, 1);
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    u32 covered[2][16];
    t.tile_w = 3;
    t.layers = 2;
    t.layer_size = bl_layer_size(256, 256, 1, &t.f, 4, 0, 3, 9);
    CHECK(t.layer_size == 6 * 0x10000ull);
    for (u32 l = 0; l < 9; l++) t.size += bl_level_size(256, 256, 1, &t.f, 4, 0, 3, l, NULL, NULL);
    t.size += t.layer_size;
    g_res.shape = (VkResidentShape){{128, 128, 1}, 2, 2};
    CHECK(resident_image(&t, &ii) && t.bricks == 5 && t.tail_first == 2 && t.tails == 2 && t.brick_bytes == 0x10000);
    g_map.count = 3;
    g_map.gva[0] = GVA + 0x10000, g_map.n[0] = 0x10000;
    g_map.gva[1] = GVA + 0xA0000, g_map.n[1] = 0x10000;
    g_map.gva[2] = GVA + 0xB0000, g_map.n[2] = 0x10000;
    copy_bpp = 4, copy_bw = copy_bh = 1;
    stage_used = copied_used = nregs = 0;
    CHECK(tex_upload(&t) && g_res.pages == 12);
    static const u8 bound[12] = {0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 1};
    CHECK(!memcmp(g_res.bound, bound, 12));
    check_layer_regions(&t, covered);
    CHECK(covered[0][0] == 128 * 128 && covered[1][1] == 128 * 128 && !covered[1][0] && !covered[0][1]);
    for (u32 l = 2; l < 9; l++) CHECK(!covered[0][l] && covered[1][l] == (256u >> l) * (256u >> l));
    /* layer 0's tail mapped by 4 KiB of it: a piece of 4 KiB, its tail bound and loaded whole */
    TexPieces p = {.count = 1};
    p.piece[0].at = 0x50000, p.piece[0].n = 0x1000;
    g_map.count = 4;
    g_map.gva[3] = GVA + 0x50000, g_map.n[3] = 0x1000;
    t.upload_valid = 1;
    stage_used = copied_used = nregs = 0;
    CHECK(tex_patch(&t, &p) && g_res.bound[10] && g_res.bound[11]);
    check_layer_regions(&t, covered);
    for (u32 l = 0; l < 9; l++) CHECK(!covered[1][l] && covered[0][l] == (l < 2 ? 0 : (256u >> l) * (256u >> l)));
    g_map.count = 0;
    g_res.shape = (VkResidentShape){{0, 0, 0}, 0, 0};
}
/* The texture of check_resident_layers, its tile 1 of level 0, level 1 and both mip tails mapped: 4 pages, where the
   device has memory for 3. The bind finds none, level 0 goes (resident_floor), and the other 3 are bound, the
   texture sampled from level 1 on. With room again the next bind takes level 0 back */
static void check_resident_floor(void) {
    Surf t = tex(256, 256, 1, 9, 4, 4, 0, 1);
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    t.tile_w = 3;
    t.layers = 2;
    t.layer_size = bl_layer_size(256, 256, 1, &t.f, 4, 0, 3, 9);
    for (u32 l = 0; l < 9; l++) t.size += bl_level_size(256, 256, 1, &t.f, 4, 0, 3, l, NULL, NULL);
    t.size += t.layer_size;
    g_res.shape = (VkResidentShape){{128, 128, 1}, 2, 2};
    CHECK(resident_image(&t, &ii) && t.bricks == 5 && t.tail_first == 2);
    g_map.count = 3;
    g_map.gva[0] = GVA + 0x10000, g_map.n[0] = 0x10000;  /* layer 0, level 0, tile 1 */
    g_map.gva[1] = GVA + 0x40000, g_map.n[1] = 0x20000;  /* layer 0, level 1 and its tail */
    g_map.gva[2] = GVA + 0xB0000, g_map.n[2] = 0x10000;  /* layer 1's tail */
    g_vk.has_view_min_lod = 1;
    g_res.cap = 3;
    u8 want[12] = {0};
    CHECK(resident_bind_mapped(&t, want) && t.lod_floor == 1);
    static const u8 floored[12] = {0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 1};
    CHECK(!memcmp(g_res.bound, floored, 12));
    CHECK(!want[1] && want[4] == 2 && want[10] == 2 && want[11] == 2);
    /* without the extension the bind is all or nothing */
    g_vk.has_view_min_lod = 0;
    t.lod_floor = 0;
    memset(want, 0, sizeof want);
    CHECK(!resident_bind_mapped(&t, want) && t.lod_floor == 0);
    /* room again: level 0 back */
    g_vk.has_view_min_lod = 1;
    t.lod_floor = 1;
    g_res.cap = 0;
    memset(want, 0, sizeof want);
    CHECK(resident_bind_mapped(&t, want) && t.lod_floor == 0 && g_res.bound[1] && want[1] == 2 && want[4] == 1);
    /* another image short of memory (vk_tex_shed): a level coarser releases level 0's page, and there is no coarser
       level with bricks to go to after it */
    t.bytes = 4 * 0x10000;
    /* not while it holds pixels taken from drawn targets, which memory has not */
    t.took_drawn = 1;
    CHECK(!vk_tex_can_coarsen(&t) && vk_tex_coarser(&t) == 0 && t.lod_floor == 0 && g_res.bound[1]);
    t.took_drawn = 0;
    CHECK(vk_tex_coarser(&t) == 0x10000 && t.lod_floor == 1 && !g_res.bound[1] && g_res.bound[4]);
    CHECK(!vk_tex_can_coarsen(&t) && vk_tex_coarser(&t) == 0);
    g_vk.has_view_min_lod = 0;
    g_map.count = 0;
    g_res.shape = (VkResidentShape){{0, 0, 0}, 0, 0};
}
/* call c of the ASTC upload (astc_calls) is the region w x h at (x, y) of level l of t, layer 0, and its blocks in
   astc_out those of that region in guest memory, laid out as the level is */
static void check_astc_call(const Surf* t, u32 c, u32 x, u32 y, u32 w, u32 h, u32 l) {
    const u32 lw = t->w >> l ? t->w >> l : 1, lh = t->h >> l ? t->h >> l : 1, th = (lh + 3) / 4, nx = (w + 3) / 4;
    u32 lbh, lbd;
    u64 at = 0;
    CHECK(c < nastc && astc_calls[c].x == x && astc_calls[c].y == y && astc_calls[c].w == w && astc_calls[c].h == h &&
          astc_calls[c].level == l && astc_calls[c].layer == 0);
    for (u32 j = 0; j < l; j++) at += bl_level_size(t->w, t->h, 1, &t->f, t->bh, t->bd, t->tile_w, j, NULL, NULL);
    bl_level_blocks(t->h, 1, &t->f, t->bh, t->bd, l, &lbh, &lbd);
    const u32 gobs = level_gobs(t, (lw + 3) / 4 * 16, th, 1);
    for (u32 by = 0; by < (h + 3) / 4; by++)
        for (u32 b = 0; b < nx * 16; b++)
            CHECK(astc_out[astc_calls[c].at + (u64)by * nx * 16 + b] ==
                  guest[at + bl_offset_g(x / 4 * 16 + b, y / 4 + by, 0, gobs, th, lbh, 0)]);
}
/* An ASTC 4x4 texture held as BC7 with memory only where it is mapped: 1024x1024, 11 levels, in tiles of 64x64
   blocks (16 GOBs across, blocks 8 high), the device's blocks BC7's 256x256 texels, a tile each, its mip tail from
   level 3: 16 bricks of level 0, 4 of level 1, 1 of level 2, then the tail. Tile (1, 0) of level 0, (1, 1) of level 1
   and the tail mapped: its whole upload decodes (and encodes) each bound tile's blocks into its 256x256 texels, and
   the tail's levels, and copies none of their bytes into the image as they are. Then 16 bytes of tile (1, 0) written:
   the run of blocks they lie in decoded again, and nothing for 16 of a hole; a tile of level 0 mapped: bound, and
   decoded whole. An ASTC 8x8 one, the device's blocks 4 GOBs high in its layout where its blocks are 8, binds them in
   stacks of two (resident_stacks): 85 bricks of 16 KiB, and its first tile mapped, 64 KiB, binds the 2x2 device
   blocks it covers, 0, 1, 8 and 9. A 6x6 one, whose blocks aren't whole in 256 texels, isn't bound a tile at a time
   (tex_create binds it by the device's blocks), and one the device makes no sparse image of is made whole, the log
   line saying the format and why */
static void check_resident_astc(void) {
    Surf t = tex(1024, 1024, 1, 11, 16, 3, 0, 1);
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    t.f.bw = t.f.bh = 4;
    t.f.conv = VKC_ASTC;
    t.f.vk = VK_FORMAT_BC7_UNORM_BLOCK;
    t.tile_w = 4;
    t.layer_size = bl_layer_size(1024, 1024, 1, &t.f, 3, 0, 4, 11);
    for (u32 l = 0; l < 11; l++) t.size += bl_level_size(1024, 1024, 1, &t.f, 3, 0, 4, l, NULL, NULL);
    CHECK(t.layer_size == 22 * 0x10000ull);
    g_res.shape = (VkResidentShape){{256, 256, 1}, 3, 1};
    CHECK(resident_image(&t, &ii) && t.bricks == 21 && t.tail_first == 3 && t.tails == 1 && t.brick_bytes == 0x10000);
    g_map.count = 3;
    g_map.gva[0] = GVA + 0x10000, g_map.n[0] = 0x10000;  /* tile (1, 0) of level 0 */
    g_map.gva[1] = GVA + 0x130000, g_map.n[1] = 0x10000; /* (1, 1) of level 1, after level 0's 16 tiles */
    g_map.gva[2] = GVA + 0x150000, g_map.n[2] = 0x10000; /* the tail */
    copy_bpp = 16, copy_bw = copy_bh = 4;
    stage_used = copied_used = nregs = 0;
    nastc = 0, astc_used = 0, astc_append = 1;
    CHECK(tex_upload(&t) && g_res.pages == 22);
    for (u32 i = 0; i < 22; i++) CHECK(g_res.bound[i] == (i == 1 || i == 19 || i == 21));
    CHECK(nregs == 0 && nastc == 2 + 8); /* the two tiles, then the tail's 8 levels */
    check_astc_call(&t, 0, 256, 0, 256, 256, 0);
    check_astc_call(&t, 1, 256, 256, 256, 256, 1);
    for (u32 l = 3; l < 11; l++) check_astc_call(&t, 2 + l - 3, 0, 0, 1024 >> l, 1024 >> l, l);
    /* 16 bytes of tile (1, 0), in its third column of GOBs, and 16 of tile (2, 0), a hole */
    TexPieces p = {.count = 2};
    p.piece[0].at = 0x12000, p.piece[0].n = 16;
    p.piece[1].at = 0x20100, p.piece[1].n = 16;
    t.upload_valid = 1;
    stage_used = copied_used = nregs = 0;
    nastc = 0, astc_used = 0;
    CHECK(tex_patch(&t, &p) && nregs == 0 && nastc == 1);
    check_astc_call(&t, 0, 288, 0, 16, 256, 0);
    /* tile (2, 0) mapped, the GPU's records naming its 64 KiB */
    g_map.count = 4;
    g_map.gva[3] = GVA + 0x20000, g_map.n[3] = 0x10000;
    p.count = 1, p.piece[0].at = 0x20000, p.piece[0].n = 0x10000;
    stage_used = copied_used = nregs = 0;
    nastc = 0, astc_used = 0;
    CHECK(tex_patch(&t, &p) && g_res.bound[2] && nregs == 0 && nastc == 1);
    check_astc_call(&t, 0, 512, 0, 256, 256, 0);
    g_map.count = 0;
    astc_append = 0;
    /* bound in stacks; not a tile at a time, or whole, saying why */
    Surf e = tex(2048, 2048, 1, 12, 16, 3, 0, 1), s = tex(1536, 1536, 1, 11, 16, 3, 0, 1), n = t;
    e.f = s.f = t.f;
    e.f.bw = e.f.bh = 8;
    s.f.bw = s.f.bh = 6;
    e.tile_w = s.tile_w = 4;
    e.layer_size = e.size = bl_layer_size(2048, 2048, 1, &e.f, 3, 0, 4, 12);
    s.layer_size = s.size = bl_layer_size(1536, 1536, 1, &s.f, 3, 0, 4, 11);
    g_res.shape = (VkResidentShape){{256, 256, 1}, 4, 1};
    g_log[0] = 0;
    CHECK(resident_image(&e, &ii) && e.bricks == 85 && e.tail_first == 4 && e.brick_bytes == 0x4000 && !g_log[0]);
    u8 want[86] = {0};
    g_map.count = 1;
    g_map.gva[0] = GVA, g_map.n[0] = 0x10000; /* tile (0, 0) of level 0: its units 0 and 1, 32 KiB each */
    CHECK(resident_bind_mapped(&e, want) && g_res.pages == 86);
    for (u32 i = 0; i < 86; i++) CHECK(g_res.bound[i] == (i == 0 || i == 1 || i == 8 || i == 9));
    for (u32 i = 0; i < 86; i++) CHECK(!want[i] == (i > 3)); /* the two units' four shares, in the guest's order */
    g_map.count = 0;
    g_log[0] = 0;
    CHECK(!resident_image(&s, &ii) && !s.bricks);
    CHECK(strstr(g_log, "in ASTC 6x6 as BC7 with holes in its mapping isn't bound a tile at a time: ") &&
          strstr(g_log, "256x256x1 texels, not whole 6x6 blocks,"));
    g_res.shape = (VkResidentShape){{0, 0, 0}, 0, 0};
    g_vk.resident = 1;
    g_vk.feat.sparseResidencyImage2D = VK_TRUE;
    n.bricks = 0;
    g_log[0] = 0;
    CHECK(!resident_image(&n, &ii) && !n.bricks);
    CHECK(strstr(g_log, "1024x1024x1 texture of 11 levels in ASTC 4x4 as BC7 with holes in its mapping is made whole: "
                        "the device has no sparse images of format 145"));
    g_vk.resident = 0;
    g_vk.feat.sparseResidencyImage2D = VK_FALSE;
    copy_bpp = 4, copy_bw = copy_bh = 1;
}

/* A texture with holes in its mapping, loaded a piece at a time, checked by its contents (where write tracking can't
   tell): 512x512 RGBA8, 1 MiB, two runs of 64 KiB mapped. Its hash reads those runs a piece of 4 KiB at a time, 32
   pieces, not its 1 MiB (256): unchanged, it loads nothing; a run mapped, a run unmapped, a byte of a run and a run
   moved with its bytes (the same runs in the same order, one at another place) change it; a byte where nothing is
   mapped (the stubs read guest memory there, a hole reads zeros) doesn't, nor its write-back by the GPU. Loaded whole,
   its hash reads all of it */
static void check_hash_runs(void) {
    Surf t = tex(512, 512, 1, 1, 4, 4, 0, 1);
    u8* moved = malloc(0x10000);
    u64 h0;
    CHECK(moved);
    memcpy(moved, guest + 0x20000, 0x10000);
    t.size = t.layer_size = bl_level_size(512, 512, 1, &t.f, 4, 0, 0, 0, NULL, NULL);
    CHECK(t.size == 1u << 20);
    t.piecewise = 1;
    t.upload_valid = 1;
    g_map.count = 2;
    g_map.gva[0] = GVA + 0x10000, g_map.n[0] = 0x10000;
    g_map.gva[1] = GVA + 0x80000, g_map.n[1] = 0x10000;
    copy_bpp = 4, copy_bw = copy_bh = 1;
    /* each check: the change before it, then whether it loads */
    const u32 rehash[9][2] = {{0, 1}, {0, 0}, {1, 1}, {2, 1}, {0, 0}, {3, 1}, {4, 0}, {5, 1}, {0, 0}};
    for (u32 i = 0; i < 9; i++) {
        if (rehash[i][0] == 1) g_map.count = 3, g_map.gva[2] = GVA + 0xC0000, g_map.n[2] = 0x10000; /* mapped */
        if (rehash[i][0] == 2) g_map.count = 2;                                                     /* unmapped */
        if (rehash[i][0] == 3) guest[0x80005] ^= 0x5A;                                              /* in a run */
        if (rehash[i][0] == 4) guest[0x40000] ^= 0x5A;                                              /* in a hole */
        if (rehash[i][0] == 5) { /* run 0's bytes, mapped at 0x20000 instead */
            memcpy(guest + 0x20000, guest + 0x10000, 0x10000);
            g_map.gva[0] = GVA + 0x20000;
        }
        stage_used = copied_used = nregs = 0;
        h0 = g_hashes;
        CHECK(tex_rehash(&t) == (int)rehash[i][1] && g_hashes - h0 == 16u * g_map.count);
    }
    vk_tex_note_writeback(&t); /* its memory written by the GPU: the hash it keeps is its runs' */
    stage_used = copied_used = nregs = 0;
    CHECK(tex_rehash(&t) == 0);
    guest[0x80005] ^= 0x5A;
    guest[0x40000] ^= 0x5A;
    memcpy(guest + 0x20000, moved, 0x10000);
    free(moved);
    t.piecewise = 0;
    stage_used = copied_used = nregs = 0;
    h0 = g_hashes;
    tex_rehash(&t);
    CHECK(g_hashes - h0 == 256);
    g_map.count = 0;
}

static void record_move_copy(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, u32 n,
                             const VkImageCopy* r) {
    (void)cb, (void)sl, (void)dl;
    CHECK(src == (VkImage)(uintptr_t)0x1A6 && dst == (VkImage)(uintptr_t)0x1B0 && n <= VK_TEX_MAX_LEVELS);
    g_mv.copies++;
    g_mv.nreg = n;
    memcpy(g_mv.reg, r, n * sizeof *r);
}
static void no_format(VkPhysicalDevice phys, VkFormat f, VkFormatProperties* p) {
    (void)phys, (void)f;
    *p = (VkFormatProperties){0};
}
/* a texture that moves (texture.c tex_moves): in memory MV_OLD, loaded, holding pixels */
static Surf mv_tex(u32 w, u32 h, u32 d3, u32 layers, u32 levels) {
    Surf t = tex(w, h, d3, levels, 4, 0, 0, 1);
    t.layers = layers;
    t.mem = MV_OLD;
    t.bytes = 64 << 10;
    t.upload_valid = 1;
    t.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    return t;
}
/* each level copied whole: its extent, all its layers (one slice range for 3D) */
static void check_move_copy(const Surf* t, u32 w, u32 h, u32 d, u32 layers, u32 levels) {
    CHECK(g_mv.nreg == levels && t->img == (VkImage)(uintptr_t)0x1B0 && t->mem == MV_NEW);
    for (u32 l = 0; l < levels; l++) {
        const VkImageCopy* r = &g_mv.reg[l];
        CHECK(r->srcSubresource.mipLevel == l && r->dstSubresource.mipLevel == l);
        CHECK(r->srcSubresource.layerCount == layers && r->dstSubresource.layerCount == layers);
        CHECK(r->extent.width == (w >> l ? w >> l : 1) && r->extent.height == (h >> l ? h >> l : 1));
        CHECK(r->extent.depth == (d >> l ? d >> l : 1));
    }
}
/* One tex_move for the defrag and the second tier. vk_tex_demote asks for system memory, vk_tex_promote for the GPU's
   in the low class (a medium one once the texture took drawn pixels), and the defrag for a run of a block in use, of
   the class of its owner. Each copies every level and layer of the image, and the new memory has the old one's owner
   in the ledger, or none when the old one had none. The copies of a target that draws sample (vk_rt_save) are
   VK_OWN_IMAGE_OTHER's: above textures in priority, not a target's */
static void check_tex_moves(void) {
    const int sysmem = g_settings.texture_system_memory;
    PFN_vkCmdCopyImage copy_was = vkCmdCopyImage;
    PFN_vkGetPhysicalDeviceFormatProperties format_was = vkGetPhysicalDeviceFormatProperties;
    g_settings.texture_system_memory = 1;
    vkCmdCopyImage = record_move_copy;
    vkGetPhysicalDeviceFormatProperties = no_format;
    g_mv.give = 1;
    static const u32 tags[] = {VK_OWN_TEXTURE + 1, VK_OWN_IMAGE_OTHER + 1, 0};
    for (u32 i = 0; i < 6; i++) {
        const int drawn = i & 1;
        Surf t = mv_tex(64, 32, 1, 1, 3);
        t.took_drawn = (u8)drawn;
        g_mv.tag = tags[i / 2];
        g_mv.tracks = 0;
        g_mv.owner = VK_OWN_N;
        CHECK(vk_tex_demote(&t) && t.demoted);
        CHECK(g_mv.want.at == DM_SYSTEM && g_mv.want.image && !g_mv.want.low && !g_mv.want.existing);
        CHECK(g_mv.tag ? g_mv.tracks == 1 && g_mv.owner == g_mv.tag - 1 : !g_mv.tracks);
        check_move_copy(&t, 64, 32, 1, 1, 3);
        t.img = (VkImage)(uintptr_t)0x1A6;
        CHECK(vk_tex_promote(&t) && !t.demoted);
        CHECK(g_mv.want.at == DM_DEVICE && g_mv.want.image && g_mv.want.low == !drawn && !g_mv.want.existing);
        CHECK(g_mv.tag ? g_mv.tracks == 2 && g_mv.owner == g_mv.tag - 1 : !g_mv.tracks);
        check_move_copy(&t, 64, 32, 1, 1, 3);
    }
    /* the defrag: a texture into the low class's blocks, an image of another owner into the medium class's */
    g_mv.ready = 1;
    for (int other = 0; other < 2; other++) {
        Surf t = mv_tex(16, 16, 1, 3, 2);
        g_mv.tag = (other ? VK_OWN_IMAGE_OTHER : VK_OWN_TEXTURE) + 1;
        g_mv.moving = &t;
        g_mv.tracks = 0;
        g_mv.moved = 0;
        vk_tex_defrag_frame(0, 0);
        CHECK(g_mv.want.at == DM_DEVICE && g_mv.want.existing && g_mv.want.low == !other);
        CHECK(g_mv.tracks == 1 && g_mv.owner == (other ? VK_OWN_IMAGE_OTHER : VK_OWN_TEXTURE));
        CHECK(g_mv.moved == 64 << 10 && !g_mv.stops);
        check_move_copy(&t, 16, 16, 1, 3, 2);
    }
    /* a 3D texture whose memory the ledger does not track: each level's slices in one region of one layer, and the
       new memory untracked too, in the low class as a texture's */
    g_mv.tag = 0;
    g_mv.tracks = 0;
    Surf v = mv_tex(16, 8, 4, 1, 2);
    g_mv.moving = &v;
    vk_tex_defrag_frame(0, 0);
    CHECK(g_mv.want.existing && g_mv.want.low && !g_mv.tracks);
    check_move_copy(&v, 16, 8, 4, 1, 2);
    /* no run holds it: the block is left as it is */
    Surf u = mv_tex(16, 16, 1, 1, 1);
    g_mv.give = 0;
    g_mv.moving = &u;
    const u32 copies = g_mv.copies;
    vk_tex_defrag_frame(0, 0);
    CHECK(g_mv.stops == 1 && g_mv.copies == copies && u.mem == MV_OLD);
    /* six textures of 4 MiB in the block: all move after a frame on the game's pace (16 ms of 33), two after a late one
       (40 ms): DEFRAG_BYTES_LATE, 8 MiB. Before, a late frame moved all six too */
    g_mv.give = 1;
    g_mv.size = 4u << 20;
    for (int late = 0; late < 2; late++) {
        Surf ts[6];
        for (u32 k = 0; k < 6; k++) {
            ts[k] = mv_tex(16, 16, 1, 1, 1);
            g_mv.list[k] = &ts[k];
        }
        g_mv.nlist = 6;
        g_mv.moved = 0;
        vk_tex_defrag_frame(late ? 40000000 : 16000000, 33333333);
        if (g_mv.moved != (late ? 8ull : 24ull) << 20)
            fprintf(stderr, "defrag after a %s frame: %llu MiB moved, %u expected\n", late ? "late" : "paced",
                    (unsigned long long)(g_mv.moved >> 20), late ? 8 : 24);
        CHECK(g_mv.moved == (late ? 8ull : 24ull) << 20);
    }
    g_mv.size = 0;
    g_mv.ready = 0;
    /* a copy of a render target that draws sample */
    Surf rt = tex(64, 64, 1, 1, 4, 0, 0, 1);
    rt.is_rt = 1;
    rt.sw = rt.w;
    rt.sh = rt.h;
    const int feedback = g_vk.has_feedback;
    g_vk.has_feedback = 1;
    g_mv.owner = VK_OWN_TEXTURE;
    CHECK(!vk_rt_save(&rt, 0) && g_mv.owner == VK_OWN_IMAGE_OTHER); /* no memory here: none made */
    g_vk.has_feedback = feedback;
    g_mv.give = g_mv.tracks = g_mv.stops = g_mv.copies = 0;
    g_mv.tag = 0;
    g_settings.texture_system_memory = sysmem;
    vkCmdCopyImage = copy_was;
    vkGetPhysicalDeviceFormatProperties = format_was;
}

/* The copies of a target counted by why they were made (vk_rt_copy_count, for the stats line vk_rt_copy_log): each
   written copy once under its reason, with its texels' bytes and whether its barriers ended the open pass; a copy
   reused as it is counts nothing; a copy for the same draw as the one before counts as again, and ends no pass as the
   first one did; the formats a copy went between; the most copies of a present; and a stats line counts from 0 again.
   Every count is checked in full, so a reason counted under another or a pass end lost shows */
static void blit_format(VkPhysicalDevice p, VkFormat f, VkFormatProperties* out) {
    (void)p, (void)f;
    *out =
        (VkFormatProperties){.optimalTilingFeatures = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT};
}
static u32 g_blits;
static void count_blit(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, u32 n,
                       const VkImageBlit* r, VkFilter filter) {
    (void)cb, (void)src, (void)sl, (void)dst, (void)dl, (void)n, (void)r, (void)filter;
    g_blits++;
}
static void check_copy_counts(void) {
    Surf rt = tex(800, 448, 1, 1, 4, 2, 0, 1);
    VkFmt as = rt.f;
    as.vk = VK_FORMAT_R32_UINT;
    rt.is_rt = 1;
    rt.sw = rt.w;
    rt.sh = rt.h;
    rt.img = (VkImage)(uintptr_t)0x3C8;
    rt.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    rt.wgen = 1;
    PFN_vkGetPhysicalDeviceFormatProperties format_was = vkGetPhysicalDeviceFormatProperties;
    vkCmdCopyImage = count_copy_image;
    vkCmdBlitImage = count_blit;
    vkGetPhysicalDeviceFormatProperties = blit_format;
    g_crop_images = 1;
    g_image_copies = g_blits = 0;
    rt_copy_present(); /* the present of the cases before */
    vk_rt_copy_log();  /* counted from 0 */
    VkRtCopyCounts n;
    vk_rt_copy_counts(&n);
    CHECK(!memcmp(&n, &(VkRtCopyCounts){0}, sizeof n));
    /* a draw's pass is open (a draw since the copies of the cases before): its first texture, a corner, ends it; its
       second, the full target in another format, finds it ended */
    g_drawn++;
    g_pass_open = 1;
    CHECK(rt_crop(&rt, 792, 448, NULL) != &rt && !g_pass_open);
    CHECK(rt_crop(&rt, 800, 448, &as) != &rt);
    /* the next draw: a corner in another format with its pass open, then a read of what was copied, reused */
    g_drawn++;
    g_pass_open = 1;
    Surf* both = rt_crop(&rt, 800, 440, &as);
    CHECK(both && both != &rt && rt_crop(&rt, 800, 440, &as) == both && g_image_copies == 3);
    /* a draw sampling its target, after a texture barrier; then a dispatch's read of the target scaled 2x at the
       guest's size, its blit outside the pass */
    g_drawn++;
    g_vk_texture_epoch++;
    rt.wgen++;
    g_pass_open = 1;
    CHECK(vk_rt_snapshot(&rt, 1) != &rt && g_image_copies == 4);
    g_vk_dispatches++;
    g_pass_open = 1;
    Surf scaled = rt;
    scaled.crop = NULL;
    scaled.img = (VkImage)(uintptr_t)0x3C9;
    scaled.sw = 2 * rt.w;
    scaled.sh = 2 * rt.h;
    Surf* guest = rt_guest(&scaled, 800, 448, NULL);
    CHECK(guest && guest->sw == 800 && guest->sh == 448 && g_blits == 1 && g_image_copies == 4);
    vk_rt_copy_counts(&n);
    const u64 written[VK_RT_COPY_N] = {[VK_RT_COPY_FORMAT] = 1,
                                       [VK_RT_COPY_CROP] = 1,
                                       [VK_RT_COPY_FORMAT_CROP] = 1,
                                       [VK_RT_COPY_FEEDBACK] = 1,
                                       [VK_RT_COPY_GUEST] = 1};
    const u64 ended[VK_RT_COPY_N] = {
        [VK_RT_COPY_CROP] = 1, [VK_RT_COPY_FORMAT_CROP] = 1, [VK_RT_COPY_FEEDBACK] = 1, [VK_RT_COPY_GUEST] = 1};
    const u64 bytes[VK_RT_COPY_N] = {[VK_RT_COPY_FORMAT] = 800 * 448 * 4,
                                     [VK_RT_COPY_CROP] = 792 * 448 * 4,
                                     [VK_RT_COPY_FORMAT_CROP] = 800 * 440 * 4,
                                     [VK_RT_COPY_FEEDBACK] = 800 * 448 * 4,
                                     [VK_RT_COPY_GUEST] = 800 * 448 * 4};
    for (int i = 0; i < VK_RT_COPY_N; i++) {
        if (n.written[i] != written[i] || n.ended[i] != ended[i] || n.bytes[i] != bytes[i])
            fprintf(
                stderr,
                "copy counts: reason %d: %llu written (%llu wanted), %llu ending a pass (%llu), %llu bytes (%llu)\n", i,
                (unsigned long long)n.written[i], (unsigned long long)written[i], (unsigned long long)n.ended[i],
                (unsigned long long)ended[i], (unsigned long long)n.bytes[i], (unsigned long long)bytes[i]);
        CHECK(n.written[i] == written[i] && n.ended[i] == ended[i] && n.bytes[i] == bytes[i]);
    }
    CHECK(n.again == 1 && n.again_ended == 0);
    CHECK(n.pair[0].from == VK_FORMAT_R8G8B8A8_UNORM && n.pair[0].to == VK_FORMAT_R32_UINT && n.pair[0].n == 2);
    CHECK(!n.pair[1].n && !n.pairs_past);
    /* a present: its 5 copies and 4 pass ends are the most of one; the next present has none */
    CHECK(n.presents == 0 && n.most == 0);
    rt_copy_present();
    rt_copy_present();
    vk_rt_copy_counts(&n);
    CHECK(n.presents == 2 && n.most == 5 && n.most_ended == 4);
    /* the stats line says the counts of the presents it covers, then counts from 0 */
    vk_rt_copy_log();
    CHECK(strstr(g_log, "those copies between formats, a present (Vulkan's format numbers): format 37 to 98 1.00;"));
    vk_rt_copy_counts(&n);
    CHECK(!memcmp(&n, &(VkRtCopyCounts){0}, sizeof n));
    /* a corner copied again after a barrier, in a present of its own: the line's numbers are that present's */
    g_drawn++;
    g_vk_texture_epoch++;
    rt.wgen++;
    g_pass_open = 1;
    CHECK(rt_crop(&rt, 792, 448, NULL) != &rt && g_image_copies == 5);
    rt_copy_present();
    vk_rt_copy_log();
    CHECK(strstr(g_log, "copies of render targets a present over the last 1 presents: 0.00 for another format (0.00 "
                        "ending a pass, 0 KB); 1.00 for a corner (1.00 ending a pass, 1386 KB);"));
    CHECK(strstr(g_log, "one present had 1 copies at most, and 1 passes ended by them"));
    Surf* lists[2] = {&rt, &scaled};
    for (int i = 0; i < 2; i++)
        while (lists[i]->crop) {
            Surf* x = lists[i]->crop;
            lists[i]->crop = x->next;
            free(x);
        }
    vkGetPhysicalDeviceFormatProperties = format_was;
    vkCmdCopyImage = NULL;
    vkCmdBlitImage = NULL;
    g_crop_images = 0;
}

int main(void) {
    fill();
    check_take_skip();
    check_create_over_targets();
    check_tex_moves();
    check_crop_reuse();
    check_copy_counts();
    g_vk.alloc_cap = 256ull << 20;
    /* the video's picture: 1920 wide in 4 byte pixels, rows of whole pieces, 16 GOBs a block */
    Surf a = tex(1920, 136, 1, 1, 4, 4, 0, 1);
    const u32 stretches = g_stretch_begins;
    upload_and_check(&a, GUEST, 1);
    /* an upload is a stretch of the runtime's own work, begun and ended */
    CHECK(g_stretch_begins > stretches && g_stretch_ends == g_stretch_begins);
    /* rows that end inside a piece (27 pixels of 4 bytes, 108 bytes), and its mip levels with their shrunk blocks */
    Surf b = tex(27, 50, 1, 3, 4, 3, 0, 1);
    upload_and_check(&b, GUEST, 1);
    /* a 3D level with blocks of two slices, 2 byte texels: rows of 70 bytes */
    Surf c = tex(35, 20, 4, 1, 2, 1, 1, 1);
    upload_and_check(&c, GUEST, 1);
    /* a level gmem_ptr can't hand out in one piece: read through gmem_read, which gives zeros past the mapping */
    Surf d = tex(64, 64, 1, 1, 4, 2, 0, 1);
    upload_and_check(&d, 3 * 4096 + 100, 1);
    /* pitch linear */
    Surf e = tex(33, 9, 1, 1, 4, 0, 0, 0);
    upload_and_check(&e, GUEST, 1);
    /* no level-sized buffer of its own for a format the GPU takes as it is */
    stage_used = nregs = 0;
    g_big = 0;
    g_watch = 1920 * 136 * 4;
    tex_upload(&a);
    CHECK(g_big == 0);
    /* a converted format: deswizzled, then RGBA4 from 2 byte texels converted, both on the GPU */
    Surf f = tex(16, 8, 1, 1, 2, 0, 0, 1);
    f.f.conv = VKC_RGBA4;
    stage_used = copied_used = nregs = 0;
    convs = 0;
    copy_bpp = 4;
    tex_upload(&f);
    CHECK(nregs == 1 && convs == 1 && regs[0].bufferRowLength == 16);
    for (u32 y = 0; y < 8; y++)
        for (u32 x = 0; x < 16; x++) {
            u32 v = guest[bl_offset(x * 2, y, 0, 32, 8, 0, 0)] | guest[bl_offset(x * 2 + 1, y, 0, 32, 8, 0, 0)] << 8;
            u32 want = (v & 15) * 17 | ((v >> 4) & 15) * 17 << 8 | ((v >> 8) & 15) * 17 << 16 | (v >> 12) * 17 << 24;
            u32 got;
            memcpy(&got, copied + regs[0].bufferOffset + (y * 16 + x) * 4, 4);
            CHECK(got == want);
        }
    /* no strip asks the scratch buffer for more than a quarter of the cap, as the buffer stays as big as the most
       asked of it: a 128x128 RGBA8 level of 64 KiB, the cap, in 4 strips of 32 rows, each asking for its 16 KiB alone.
       The level went whole, asking for 64 bytes more than the cap: no buffer, and no upload */
    g_vk.alloc_cap = 64 << 10;
    {
        Surf q = tex(128, 128, 1, 1, 4, 0, 0, 1);
        const u64 quarter = (64 << 10) / VK_PART_SHARE;
        stage_used = copied_used = nregs = 0;
        copy_bpp = 4;
        g_scratch_most = 0;
        int ok = tex_upload(&q);
        if (!ok || nregs != 4 || g_scratch_most > quarter)
            fprintf(
                stderr,
                "a 128x128 RGBA8 level under a cap of 65536 bytes: upload %s in %u strips (4 expected), the scratch "
                "buffer asked for %llu bytes, %llu at most may stay\n",
                ok ? "done" : "failed", nregs, (unsigned long long)g_scratch_most, (unsigned long long)quarter);
        CHECK(ok && nregs == 4 && g_scratch_most <= quarter);
        upload_and_check(&q, GUEST, 4); /* every texel where the layout has it */
    }
    /* past a quarter of the allocation cap, strips: under 64 KiB a row of the picture's blocks (16 GOBs high,
       960 KiB) doesn't fit, so it goes a GOB row (8 rows, 7680 bytes each) at a time, each GOB of it gathered from its
       block, 17 of them; under 16 KiB the pitch-linear level in strips of 13 rows (its second level fits whole), and
       under 4 KiB the 3D level (blocks of 2 GOBs high and 2 slices deep, 4096 bytes a row of them) a row of blocks of
       2 slices at a time */
    g_vk.alloc_cap = (64 << 10) * VK_PART_SHARE;
    upload_and_check(&a, GUEST, 17);
    g_vk.alloc_cap = (16 << 10) * VK_PART_SHARE;
    Surf g = tex(300, 40, 1, 2, 4, 0, 0, 0);
    upload_and_check(&g, GUEST, 4);
    g_vk.alloc_cap = (4 << 10) * VK_PART_SHARE;
    upload_and_check(&c, GUEST, 4);
    g_vk.alloc_cap = (16 << 10) * VK_PART_SHARE;
    /* a converted format is deswizzled and converted strip by strip: a row of blocks (32 rows) takes 4 KiB
       deswizzled and 8 KiB converted, so a strip is one, 10 of them */
    stage_used = copied_used = nregs = 0;
    convs = 0;
    copy_bpp = 4; /* the copies' texels are converted ones */
    Surf h = tex(64, 300, 1, 1, 2, 2, 0, 1);
    h.f.conv = VKC_RGBA4;
    CHECK(tex_upload(&h) && nregs == 10 && convs == 10);
    for (u32 i = 0; i < nregs; i++)
        for (u32 y = 0; y < regs[i].imageExtent.height; y++)
            for (u32 x = 0; x < 64; x++) {
                u32 gy = (u32)regs[i].imageOffset.y + y;
                u32 v = guest[bl_offset(x * 2, gy, 0, 128, 300, 2, 0)] | guest[bl_offset(x * 2 + 1, gy, 0, 128, 300, 2, 0)]
                                                                            << 8;
                u32 want = (v & 15) * 17 | ((v >> 4) & 15) * 17 << 8 | ((v >> 8) & 15) * 17 << 16 | (v >> 12) * 17 << 24;
                u32 got;
                memcpy(&got, copied + regs[i].bufferOffset + (y * 64 + x) * 4, 4);
                CHECK(got == want);
            }
    g_vk.alloc_cap = 256ull << 20;
    /* BC7 encoded again goes to the GPU in pieces of whole rows of blocks, a submission holding at most the shape's
       submit_units of them, as a phone's kernel ends a submission that runs past 2 s; a conversion that bounds none
       (RGBA4, above) took no submission of its own. A 64x64 level block linear (16x16 blocks) under 40 blocks: 8 pieces
       of 2 rows, 7 more submissions; then a pitch linear one of 16x8 blocks in the same submission, whose first piece
       already doesn't fit (32 of the 40 are the last one's), 4 more; a volume of 4 slices of 4x4 blocks, in blocks of 2
       slices, under 12 blocks: its rows and slices as one run of 16 rows, pieces of 3 that cross from one slice into
       the next, 6 more; rows of 16 blocks under 10, each row alone; 8x8 blocks under 40 where the last row's 16 are,
       3 rows into the room left and 5 after; once another submission ended (the frame's), 8x5 blocks under 40 in it
       whole; and in a fresh one, rows of 16 blocks under 10: the first with no submission ended before it */
    CHECK(g_splits == 0);
    enc_case(64, 64, 1, 2, 0, 1, 40, 7, 8);
    enc_case(64, 32, 1, 0, 0, 0, 40, 4, 4);
    enc_case(16, 16, 4, 0, 1, 1, 12, 6, 6);
    enc_case(64, 16, 1, 1, 0, 1, 10, 4, 4);
    enc_case(32, 32, 1, 0, 0, 1, 40, 1, 2);
    vk_submit_split();
    enc_case(32, 20, 1, 0, 0, 1, 40, 0, 1);
    vk_submit_split();
    enc_case(64, 8, 1, 0, 0, 1, 10, 1, 2);
    /* an ASTC level (4x4 blocks of 16 bytes) of 3 slices: its block rows as vk_astc_upload receives them,
       deswizzled on the GPU */
    Surf k = tex(60, 37, 3, 1, 16, 1, 1, 1);
    k.f.bw = k.f.bh = 4;
    k.f.conv = VKC_ASTC;
    stage_used = nregs = 0;
    CHECK(tex_upload(&k) && nregs == 0);
    for (u32 z = 0; z < 3; z++)
        for (u32 y = 0; y < 10; y++)
            for (u32 x = 0; x < 15 * 16; x++)
                CHECK(astc_out[((z * 10 + y) * 15) * 16 + x] == guest[bl_offset(x, y, z, 15 * 16, 10, 1, 1)]);
    /* the same level on a split run's worker (draw_batches=2), where the stream would take it: the graphics queue's,
       as the worker's uses of the texture go into its list, which runs after the stream's batch can be submitted */
    {
        const Renderer r = {.mem_pending = no_mem_pending};
        Surf w = tex(60, 37, 3, 1, 16, 1, 1, 1);
        w.f.bw = w.f.bh = 4;
        w.f.conv = VKC_ASTC;
        g_renderer = &r;
        g_stream_fits = g_listing = 1;
        stage_used = nregs = 0;
        nastc = 0;
        CHECK(tex_upload(&w) && nregs == 0 && nastc > 0);
        g_stream_fits = g_listing = 0;
        g_renderer = NULL;
        for (u32 z = 0; z < 3; z++)
            for (u32 y = 0; y < 10; y++)
                for (u32 x = 0; x < 15 * 16; x++)
                    CHECK(astc_out[((z * 10 + y) * 15) * 16 + x] == guest[bl_offset(x, y, z, 15 * 16, 10, 1, 1)]);
    }
    /* an ASTC array of 5 layers: a level at a time over all of them (one game's arrays of 118 layers took 667 ms of the
       GPU a layer at a time), each layer's block rows deswizzled from its own block linear surface, a layer_size
       after the one before */
    {
        Surf a = tex(60, 37, 1, 1, 16, 1, 0, 1);
        a.f.bw = a.f.bh = 4;
        a.f.conv = VKC_ASTC;
        a.layers = 5;
        a.layer_size = bl_layer_size(60, 37, 1, &a.f, 1, 0, 0, 1);
        a.size = a.layer_size * a.layers;
        stage_used = nregs = 0;
        nastc = nlayered = 0;
        astc_used = 0;
        CHECK(tex_upload(&a) && nregs == 0 && nlayered == 1 && nastc == 0);
        for (u32 layer = 0; layer < 5; layer++)
            for (u32 y = 0; y < 10; y++)
                for (u32 x = 0; x < 15 * 16; x++)
                    CHECK(astc_out[((layer * 10 + y) * 15) * 16 + x] ==
                          guest[layer * a.layer_size + bl_offset(x, y, 0, 15 * 16, 10, 1, 0)]);
        /* and of 2 levels: a call a level */
        Surf a2 = tex(60, 37, 1, 2, 16, 1, 0, 1);
        a2.f = a.f;
        a2.layers = 3;
        a2.layer_size = bl_layer_size(60, 37, 1, &a2.f, 1, 0, 0, 2);
        a2.size = a2.layer_size * a2.layers;
        stage_used = nregs = 0;
        nastc = nlayered = 0;
        astc_used = 0;
        CHECK(tex_upload(&a2) && nlayered == 2 && nastc == 0);
    }
    /* the BC7 cache's key: of an ASTC array held as BC7 straight, handed to vk_astc_upload_layers only where the cache
       takes the level (vk_astc_cached), the same for the same bytes, another for a byte of any layer changed, and none
       where the GPU holds bytes of it (an owner's pages hold another's bytes until they land); of one made BC7 between
       frames, kept in the texture for the encoder there, which the upload of its RGBA8 image doesn't take */
    {
        Surf b = tex(60, 37, 1, 1, 16, 1, 0, 1);
        b.f.bw = b.f.bh = 4;
        b.f.conv = VKC_ASTC;
        b.f.vk = VK_FORMAT_BC7_UNORM_BLOCK;
        b.layers = 5;
        b.layer_size = bl_layer_size(60, 37, 1, &b.f, 1, 0, 0, 1);
        b.size = b.layer_size * b.layers;
        u64 first[2];
        g_astc_key.takes = 0;
        stage_used = nregs = 0, astc_used = 0;
        CHECK(tex_upload(&b) && !g_astc_key.keyed);
        g_astc_key.takes = 1;
        stage_used = nregs = 0, astc_used = 0;
        CHECK(tex_upload(&b) && g_astc_key.keyed);
        memcpy(first, g_astc_key.content, sizeof first);
        stage_used = nregs = 0, astc_used = 0;
        CHECK(tex_upload(&b) && g_astc_key.keyed && !memcmp(first, g_astc_key.content, sizeof first));
        guest[3 * b.layer_size + 77] ^= 0x10;
        stage_used = nregs = 0, astc_used = 0;
        CHECK(tex_upload(&b) && g_astc_key.keyed && memcmp(first, g_astc_key.content, sizeof first));
        guest[3 * b.layer_size + 77] ^= 0x10;
        /* owners elsewhere, none on the level's pages: the same key */
        g_own.nown = 1;
        stage_used = nregs = 0, astc_used = 0;
        CHECK(tex_upload(&b) && g_astc_key.keyed && !memcmp(first, g_astc_key.content, sizeof first));
        g_astc_key.owner_over = 1;
        stage_used = nregs = 0, astc_used = 0;
        CHECK(tex_upload(&b) && !g_astc_key.keyed);
        g_own.nown = 0, g_astc_key.owner_over = 0;
        /* between frames: RGBA8 now, the key of each level kept, the same for the same bytes */
        Surf r = b;
        r.f.vk = VK_FORMAT_R8G8B8A8_UNORM;
        r.bc7_later = 1;
        stage_used = nregs = 0, astc_used = 0;
        CHECK(tex_upload(&r) && !g_astc_key.keyed && r.bc7.keyed == 1);
        u64 kept[2];
        memcpy(kept, r.bc7.key[0], sizeof kept);
        stage_used = nregs = 0, astc_used = 0;
        CHECK(tex_upload(&r) && r.bc7.keyed == 1 && !memcmp(kept, r.bc7.key[0], sizeof kept));
        guest[77] ^= 0x10;
        stage_used = nregs = 0, astc_used = 0;
        CHECK(tex_upload(&r) && r.bc7.keyed == 1 && memcmp(kept, r.bc7.key[0], sizeof kept));
        guest[77] ^= 0x10;
        g_astc_key.takes = 0;
        stage_used = nregs = 0, astc_used = 0;
        CHECK(tex_upload(&r) && r.bc7.keyed == 0);
        vk_tex_later_forget(&r);
    }
    /* a sparse texture's levels at least a tile in size have rows of whole tiles (tile_w). RGBA8 tiles of 128x128
       texels (8 GOBs across, blocks 16 high): 200 texels across (13 GOBs) take 16 at level 0, and levels 1 and 2 are
       narrower than a tile. Whole, in rows of blocks under 160 KiB (2 of them), and 8 GOB rows at a time under 64 KiB,
       each gathered from its blocks (4); the caps 4 times those, as a strip takes a quarter of one */
    Surf sp = tex(200, 256, 1, 3, 4, 4, 0, 1);
    sp.tile_w = 3;
    upload_and_check(&sp, GUEST, 1);
    g_vk.alloc_cap = (160 << 10) * VK_PART_SHARE;
    upload_and_check(&sp, GUEST, 2);
    g_vk.alloc_cap = (64 << 10) * VK_PART_SHARE;
    upload_and_check(&sp, GUEST, 4);
    /* a volume's: RGBA8 tiles of 32x32x16 (2 GOBs across, blocks 4 high and 16 deep). 80x64x32 (5 GOBs) takes 6, and
       level 1, 40x32x16, a tile high and deep, 4. Whole, in a row of blocks of a slab under 512 KiB (2), and 4 GOB rows
       of a slice under 64 KiB (64), the caps 4 times those */
    Surf sv = tex(80, 64, 32, 2, 4, 2, 4, 1);
    sv.tile_w = 1;
    g_vk.alloc_cap = 256ull << 20;
    upload_and_check(&sv, GUEST, 1);
    g_vk.alloc_cap = (512 << 10) * VK_PART_SHARE;
    upload_and_check(&sv, GUEST, 2);
    g_vk.alloc_cap = (64 << 10) * VK_PART_SHARE;
    upload_and_check(&sv, GUEST, 64);
    g_vk.alloc_cap = 256ull << 20;
    /* its layers are whole tiles apart: 320x256 of 3 levels (24, 16 and 5 GOBs across), 544768 bytes of levels in 9
       tiles of 64 KiB, where the shrunk block alone would put the next layer at 548864 */
    CHECK(bl_layer_size(320, 256, 1, &sp.f, 4, 0, 3, 3) == 9 * 0x10000ull);
    /* and an ASTC level's block rows, deswizzled from rows of whole tiles: 4x4 blocks of 16 bytes in tiles 16 GOBs
       across and blocks 8 high, 75 blocks across (19 GOBs) taking 32, its 64 block rows a tile high */
    {
        Surf sa = tex(300, 256, 1, 1, 16, 3, 0, 1);
        sa.f.bw = sa.f.bh = 4;
        sa.f.conv = VKC_ASTC;
        sa.tile_w = 4;
        stage_used = nregs = 0;
        CHECK(tex_upload(&sa) && nregs == 0);
        for (u32 y = 0; y < 64; y++)
            for (u32 x = 0; x < 75 * 16; x++)
                CHECK(astc_out[(y * 75) * 16 + x] == guest[bl_offset_g(x, y, 0, 32, 64, 3, 0)]);
    }
    /* the change check, mem_hash: the same hash whether the GPU holds bytes somewhere (own_any: the texture read
       through vk_guest_peek) or not, and a byte past a page's first 64 changes it, as a row the CPU rewrites does */
    {
        const u64 at = GVA + 0x20000, size = 4 * 4096;
        u64 plain = mem_hash(at, size), owned;
        g_own.nown = 1;
        owned = mem_hash(at, size);
        CHECK(owned == plain);
        guest[0x20000 + 4096 + 100] ^= 0x5A;
        CHECK(mem_hash(at, size) != owned);
        guest[0x20000 + 4096 + 100] ^= 0x5A;
        /* held whole by one GPU-owned range: its owner's identity, with no piece peeked; the same identity the same
           hash, another one another */
        g_whole_tag = 0x1234, g_peeks = 0;
        u64 whole = mem_hash(at, size);
        CHECK(g_peeks == 0 && whole != owned && mem_hash(at, size) == whole);
        g_whole_tag = 0x1235;
        CHECK(mem_hash(at, size) != whole && g_peeks == 0);
        g_whole_tag = 0;
        g_own.nown = 0;
    }
    /* A clean scan does not advance the write clock. Its cached texture must
       still notice the very next stamp, including after several clean epochs. */
    {
        Surf t = tex(8, 2, 1, 1, 4, 0, 0, 0);
        t.size = t.pitch * t.h;
        copy_bpp = 4;
        stage_used = copied_used = nregs = 0;
        CHECK(tex_upload(&t));
        t.hash = mem_hash(t.gva, t.size);
        g_tracking.on = 1;
        g_tracking.clock = t.wseen = 10;
        for (u32 round = 0; round < 3; round++) {
            for (u32 clean = 0; clean < 2; clean++) {
                g_vk_present++;
                g_tracking.epoch++;
                stage_used = copied_used = nregs = 0;
                CHECK(tex_check(&t, t.gva) == &t && !nregs);
            }
            guest[0] ^= 0x5A;
            g_tracking.stamp = ++g_tracking.clock;
            g_vk_present++;
            g_tracking.epoch++;
            stage_used = copied_used = nregs = 0;
            CHECK(tex_check(&t, t.gva) == &t);
            CHECK(nregs == 1 && copied[regs[0].bufferOffset] == guest[0]);
        }
        g_tracking.on = 0;
    }
    /* a texture with holes in its mapping is no one host run: write tracking over each mapped run sees the CPU write
       a tile, where its settled checks would sample the texture (vk_sample_hash, which sees none of it here) */
    {
        Surf t = sparse_volume(1);
        const u32 x = 3 * 16 + 1, y = 9, z = 6; /* in block 3 of the second row of blocks: tile 2 */
        const u64 o = bl_offset(x * 4, y, z, 832, 64, 0, 4);
        CHECK(o / 0x10000 == 2);
        guest[o] ^= 0x5A;
        g_tracking.stamp = ++g_tracking.clock;
        g_tracking.at = o, g_tracking.len = 1;
        g_vk_present++;
        g_tracking.epoch++;
        stage_used = copied_used = nregs = 0;
        CHECK(tex_check(&t, t.gva) == &t);
        const u8* got = copied_texel(0, x, y, z);
        u32 want = guest_texel(0, x, y, z, 832, 64, 0, 4), have = 0;
        if (got) memcpy(&have, got, 4);
        CHECK(got && have == want);
        guest[o] ^= 0x5A;
        g_map.count = 0;
        memset(&g_tracking, 0, sizeof g_tracking);
    }
    /* loaded a piece at a time: made with tiles 0 and 2 mapped, its image is zeros, then after a barrier those tiles'
       blocks (8 KiB each: a GOB across, 8 rows, 16 slices), 128 KiB read of its 1.6 MB. Then the CPU writing a page of
       tile 2 loads that page's block, and tile 1 mapped (a GPU-side write of its pages) loads its 8 blocks: 5 at the
       end of the first row of blocks and 3 at the start of the next. A check that finds nothing loads nothing */
    {
        Surf t = sparse_volume(1);
        u64 uploads, bytes, uploads2, bytes2;
        t.piecewise = 1;
        t.hash = 0;
        stage_used = copied_used = nregs = all_bars = 0;
        memset(model, 0xEE, sizeof model);
        vk_tex_stats(&uploads, &bytes);
        CHECK(tex_load_pieces(&t) && t.upload_valid);
        vk_tex_stats(&uploads2, &bytes2);
        CHECK(bytes2 - bytes == 2 * 0x10000 && uploads2 - uploads == 1);
        u32 zeros = 0;
        while (zeros < nregs && regs_bars[zeros] == 0) zeros++;
        CHECK(zeros && zeros < nregs);
        CHECK(nregs - zeros == 2); /* each tile a run of 8 blocks of one row of blocks: 8 GOBs, 128 texels across */
        for (u32 i = zeros; i < nregs; i++) CHECK(regs_bars[i] == 1 && regs[i].imageExtent.width == 128);
        model_apply();
        CHECK(model_wrong() == 0);
        const u32 x = 3 * 16 + 1, y = 9, z = 6; /* tile 2 */
        const u64 o = bl_offset(x * 4, y, z, 832, 64, 0, 4);
        guest[o] ^= 0x5A;
        g_tracking.stamp = ++g_tracking.clock;
        g_tracking.at = o, g_tracking.len = 1;
        g_vk_present++;
        g_tracking.epoch++;
        stage_used = copied_used = nregs = 0;
        vk_tex_stats(&uploads, &bytes);
        CHECK(tex_check(&t, t.gva) == &t);
        vk_tex_stats(&uploads2, &bytes2);
        CHECK(bytes2 - bytes == 8192 && nregs == 1);
        model_apply();
        CHECK(model_wrong() == 0);
        g_map.count = 3;
        g_map.gva[2] = GVA + 0x10000, g_map.n[2] = 0x10000;
        g_gpu_writes.gen = 1, g_gpu_writes.at = GVA + 0x10000, g_gpu_writes.len = 0x10000;
        g_vk_present++;
        stage_used = copied_used = nregs = 0;
        vk_tex_stats(&uploads, &bytes);
        CHECK(tex_check(&t, t.gva) == &t);
        vk_tex_stats(&uploads2, &bytes2);
        CHECK(bytes2 - bytes == 0x10000 && nregs == 2);
        model_apply();
        CHECK(model_wrong() == 0);
        g_vk_present++;
        g_tracking.epoch++;
        stage_used = copied_used = nregs = 0;
        CHECK(tex_check(&t, t.gva) == &t && nregs == 0);
        guest[o] ^= 0x5A;
        g_map.count = 0;
        memset(&g_tracking, 0, sizeof g_tracking);
        memset(&g_gpu_writes, 0, sizeof g_gpu_writes);
    }
    /* What a check takes in is marked with the clock's next value (buffer.c ww_take_scanned), so a written texture's
       baseline is the clock after its check. Taken before it, the next check takes the same write in again: a texture
       checked by its hash hashes it once more for nothing, a texture with holes in its mapping loads its blocks again */
    {
        Surf t = tex(8, 2, 1, 1, 4, 0, 0, 0);
        t.size = t.pitch * t.h;
        copy_bpp = 4;
        stage_used = copied_used = nregs = 0;
        CHECK(tex_upload(&t));
        t.hash = mem_hash(t.gva, t.size);
        g_tracking.on = 1;
        g_tracking.clock = t.wseen = 10;
        for (u32 round = 0; round < 2; round++) {
            guest[0] ^= 0x5A;
            g_tracking.pending = 1;
            g_tracking.at = 0, g_tracking.len = 1;
            g_vk_present++;
            g_tracking.epoch++;
            stage_used = copied_used = nregs = 0;
            CHECK(tex_check(&t, t.gva) == &t && nregs == 1 && copied[regs[0].bufferOffset] == guest[0]);
            g_vk_present++;
            g_tracking.epoch++;
            stage_used = copied_used = nregs = 0;
            g_hashes = 0;
            CHECK(tex_check(&t, t.gva) == &t && nregs == 0 && g_hashes == 0);
        }
        Surf v = sparse_volume(1);
        const u64 o = bl_offset((3 * 16 + 1) * 4, 9, 6, 832, 64, 0, 4); /* tile 2 */
        v.piecewise = 1;
        v.hash = 0;
        CHECK(tex_load_pieces(&v) && v.upload_valid);
        guest[o] ^= 0x5A;
        g_tracking.pending = 1;
        g_tracking.at = o, g_tracking.len = 1;
        g_vk_present++;
        g_tracking.epoch++;
        stage_used = copied_used = nregs = 0;
        CHECK(tex_check(&v, v.gva) == &v && nregs == 1);
        g_vk_present++;
        g_tracking.epoch++;
        stage_used = copied_used = nregs = 0;
        CHECK(tex_check(&v, v.gva) == &v && nregs == 0);
        guest[o] ^= 0x5A;
        g_map.count = 0;
        memset(&g_tracking, 0, sizeof g_tracking);
    }
    check_block_linear_changes();
    check_depth_changes();
    check_inplace_loads();
    check_untracked_runs();
    check_pitch_linear_changes();
    check_astc_changes();
    check_resident_layers();
    check_resident_floor();
    check_resident_astc();
    check_hash_runs();
    printf("tex_upload_rows: %u checks passed\n", checks);
    return 0;
}
/* the split's surface views (draw_batches=2): this test records into no list */
void vk_surf_before_reset(const Surf* s) { (void)s; }
VkImageLayout vk_surf_layout(const Surf* s) { return s->layout; }

/* the split run's calls (draw_batches=2, render.c and device.c): this test runs no split */
int gpu_spec(void) { return 0; }
void gpu_spec_fail(const char* why) { (void)why; }
int vk_compute_pending_held(u64 a, u64 n) {
    (void)a;
    (void)n;
    return 0;
}
void vk_shared_note(u32 which) { (void)which; }
