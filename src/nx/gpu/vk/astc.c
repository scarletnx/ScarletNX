/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* ASTC LDR uploads on the graphics queue. The caller hands the compressed blocks
   over a strip at a time as rows of blocks in a buffer: block linear ones are
   deswizzled on the GPU (vk/blocklinear.c), pitch linear ones staged a row at a
   time. The shader writes packed RGBA8 to device memory, then a transfer copies those bytes to the
   image (including sRGB images, without an unwanted gamma conversion). Strips
   bound scratch memory, staging and SSBO ranges, so a level of any size goes
   through: one of a 512 MiB texture is 32 strips. A strip is block rows of one
   slice, or whole slices when they fit, so a 3D texture's thin slices share a
   dispatch and a copy instead of taking one each.

   A BC7 image (format.c's TA, astc_textures's BC7 at load, on a GPU that samples BCn but not ASTC) takes another shader in the
   decoder's place: astc_bc7.comp makes a strip's ASTC blocks straight into BC7 blocks, a quarter of RGBA8's bytes,
   in one dispatch, and those are what the copy writes. No texel is written out between the two: decoding into RGBA8
   and encoding from it was two dispatches with four bytes a texel written and read back between them. Its strips
   start on whole 4x4 blocks. A level of VK_BC7_FAST_TEXELS or more takes the
   encoder's fast build, which tries every mode only on the blocks mode 6 does not hold closely (the full encoder on
   every block mode 6 does not hold exactly), and one of VK_BC7_MODE6_TEXELS or more mode 6 alone: a game's sparse
   texture of seven mapped layers of 8192x8192 took the full encoder 14 seconds on a GeForce RTX 2080, which mode 6
   alone encodes at 1200 megatexels a second and the fast build at 65 to 1400 (one of its normal maps, its albedo).

   A region of a level goes the same way (texture.c loads the blocks of the pages that changed): its texels from its
   own blocks, at its place in the image. A BC7 block is encoded from its 16 texels alone, a strip's last texel
   repeated past its edge, so a region whose sides are on 4x4 blocks, or the level's own edges, encodes the blocks the
   whole level's upload does. The build goes by the level's size, not the region's, so a level's blocks are encoded
   alike however it loads (vk_bc7_build).

   The blocks of each whole level encoded also go into the BC7 cache (bc7_cache.c): copied into the frame's readback
   ring strip by strip, and stored once their submission is done (vk_astc_frame_done). A later upload of the same ASTC
   bytes copies them from the cache into the image, with no decode and no encode (bc7_from_cache), and so does
   texture.c's encoder between frames (vk_bc7_cache_level, vk_bc7_capture_level).

   A texture held as BC7 goes up as RGBA8 first, which the game samples at once, and texture.c has its BC7 image made
   between frames (vk_tex_later_frame): the texture keeps the ASTC blocks its RGBA8 image was decoded from on the GPU
   (vk_astc_keep), and vk_bc7_encode_kept makes a strip of them BC7 the same way, so the BC7 blocks are the ones an
   upload straight to BC7 makes.

   A very large level held as BC7 at load (astc_quick_mtexels, every layer counted, then the size the fast build's
   time measured here gives: bc7_time_begin) takes the quick build, mode 6 from one line, where the frame needs it, and
   its fast build is made in the background, on the GPU, into the cache in pieces and into the texture (below
   bc7_queued_limit). */
#include <stdlib.h>
#include <string.h>
#include "nx/gpu/vk/vk.h"
#include "nx/gpu/vk/ledger.h"
#include "nx/gpu/vk/descriptors.h"
#include "nx/gpu/texture/astc_spv.h" /* compiled from astc.comp by the build (cmake/glsl.cmake) */
#include "nx/gpu/texture/astc_bc7_spv.h" /* compiled from astc_bc7.comp, in each of the encoder's builds */
#include "nx/gpu/texture/astc_bcn_spv.h" /* compiled from astc_bcn.comp: BC1, BC4 and BC5 */
#include "nx/gpu/texture/astc_kind_spv.h" /* compiled from astc_kind.comp: what the blocks hold */
#include "nx/gpu/texture/blocklinear_spv.h"
#include "nx/gpu/texture/astc_bc.h"
#include "nx/runtime/options.h"
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/plat.h"
#include "nx/runtime/platform/tracy.h"

/* encodes' blocks on their way to the BC7 cache: in the readback ring of the frame they were recorded in, each until
   its submission is done (vk_astc_frame_done) */
typedef struct {
    u64 key[2];
    u8* back;
    DevMem mem;
    u64 off, size;
    u64 sub; /* the submission that copies them: 0, a free slot */
} Bc7Capture;
/* a whole BC7 level that a texture's image holds, by its BC7 cache key (live_level): the texture and what proves that
   it still holds the level, its address, image and write generation then, and where in the image */
typedef struct {
    u64 key[2];
    Surf* surf; /* NULL: a free slot */
    u64 gva;
    VkImage img;
    u32 wgen, level, layer;
    u64 sub; /* the submission after the cache read that fills it: 0, filled in stream order already */
} Bc7Live;
/* slots, a power of two: one a key, the newest kept. 4 MB. A quarter of it lost 2.5 times the copies to keys in the
   same slot */
#define BC7_LIVE (1u << 16)
/* a read of what a texture's blocks hold (vk_astc_kind_read): n words, four a level of each layer, in the readback ring
   of the frame it was recorded in until its submission is done (vk_astc_frame_done), then in words. words NULL: a free
   slot */
typedef struct {
    u8* back;
    DevMem mem;
    u64 off;
    u64 sub; /* the submission that copies them: 0 once they are in words */
    u32* words;
    u32 n;
} KindRead;
/* where a strip's encoder choices go in its level's (bc7_choices.c): the level's key and blocks, and the strip's first
   block among them. key NULL: a strip whose choices are not kept */
typedef struct {
    const u64* key;
    u64 n, first;
} ChoiceAt;
/* a strip's choices in the readback ring until the submission that copies them is done (vk_astc_frame_done), then put
   in its level's; sub 0: a free slot */
typedef struct {
    u64 key[2];
    u64 n, first, count;
    u8* back;
    DevMem mem;
    u64 off;
    u64 sub;
} ChoiceRead;
/* Kept for the device lifetime, like the other internal pipelines. All uses are on g_vk.gfx, under vk_lock(), even
   when uploads originate in compute */
typedef struct {
    VkDescriptorSetLayout ds;
    VkPipelineLayout layout;
    VkShaderModule module;
    /* a pipeline per footprint (4 to 12 texels each way), made on first use: the footprint is a specialization
       constant, so the driver folds what depends on it however little it optimizes otherwise */
    VkPipeline pipes[9][9];
    VkBuffer scratch;
    DevMem mem;
    u64 cap;
    /* the BC7 encoder, made on the first BC7 image, and the blocks it writes: as large as the texels' scratch, which a
       strip's blocks never pass (vk_astc_upload sizes strips by both) */
    VkPipelineLayout bc7_layout;
    /* its descriptors: the two buffers and the work list its first pass leaves its second (astc_bc7.glsl): a count,
       the second pass's workgroups as an indirect dispatch reads them, and a number a block of a strip */
    VkDescriptorSetLayout bc7_ds;
    VkBuffer bc7_work;
    DevMem bc7_work_mem;
    /* the encoder's choices, a word a block of a strip (bc7_encode.glsl's EncodeChoice): the ones kept for the level
       copied in before its encode (0 where none is), the encode's own read back after it (bc7_choices.c) */
    VkBuffer bc7_choice;
    DevMem bc7_choice_mem;
    /* its builds (vk_bc7_build): the full one, the fast one, mode 6 alone, and the quick one of a very large level
       (mode 6 from one line), each made on its first use */
    VkShaderModule bc7_modules[4][2];
    VkPipeline bc7_pipes[4][2];
    VkBuffer bc7_scratch;
    DevMem bc7_mem;
    /* image levels (or regions of them) uploaded as BC7, those the cache gave, their bytes, and what they would have
       taken as RGBA8 (vk_astc_stats) */
    u64 bc7_levels, bc7_hits, bc7_bytes, bc7_rgba8_bytes;
    /* the whole BC7 levels that textures hold (live_level), and the levels copied from them in place of a cache read */
    Bc7Live live[BC7_LIVE];
    u64 bc7_copies;
    /* astc_bcn.comp's builds, BC1, BC4 and BC5 (vk_astc_bcn), each made on its first use, which share the BC7
       encoder's layout and scratch buffer; the levels (or regions) each took, their bytes and RGBA8's
       (vk_astc_bcn_stats) */
    VkShaderModule bcn_modules[3];
    VkPipeline bcn_pipes[3];
    u64 bcn_levels[3], bcn_bytes[3], bcn_rgba8_bytes[3];
    /* astc_kind.comp, made on its first use, and its reads (vk_astc_kind_read), a slot each */
    VkDescriptorSetLayout kind_ds;
    VkPipelineLayout kind_layout;
    VkShaderModule kind_module;
    VkPipeline kind_pipe;
    KindRead* kinds;
    u32 nkinds;
    ChoiceRead* choice_reads;
    u32 nchoice_reads;
    /* the textures whose blocks astc_textures's BC7 read as they were made, by outcome (VK_ASTC_KIND_*), and the CPU's time for it;
       those read again as they loaded again, and of them those that took another format (vk_astc_kind_seen) */
    u64 kind_made[VK_ASTC_KIND_N], kind_made_ns, kind_again, kind_again_ns, kind_changed;
    /* the encoder's dispatches (vk_astc_dispatches), and the barriers this file recorded (vk_astc_barriers) */
    u64 bc7_dispatches, barriers;
    /* encodes' blocks copied into the readback ring, each until its submission is done (vk_astc_frame_done), and
       their bytes: at most VK_BC7_CAPTURE_BYTES, which bounds the ring's growth. As many as that holds: 64 at a time
       dropped two of three encodes in one game's menus, whose textures come in bursts of hundreds of levels */
    Bc7Capture* captures;
    u32 ncaptures;
    u64 captured;
    /* the encoder's blocks queued since the last pace, and the submission that will include the last one counted
       (bc7_queued_limit). Completed uploads do not contribute to the limit: retaining their blocks across frames made
       a small later upload flush and wait for unrelated graphics work. paced: the submission that ended the half of
       the limit before the one counting now, which the next pace waits for (0: none) */
    struct {
        u64 blocks, until, paced;
    } bc7_queued;
    /* the bytes of the ASTC levels decoded to RGBA8 (vk_astc_rgba8_bytes) */
    u64 rgba8_bytes;
    /* the bytes of the ASTC blocks textures keep for their BC7 images, made between frames (vk_astc_kept_bytes) */
    u64 kept_bytes;
    /* the fast build's transcodes timed for astc_quick_mtexels (bc7_time_begin): a pair of timestamps in time_pool each,
       free (time_sub 0) or of the submission time_sub, over time_texels; the GPU's time and the texels of those whose
       submission is done, summed (vk_astc_quick_timed), the dispatches timed and those that found no pair free, and
       the most pairs taken at once. time_off: the pool could not be made; as_set: the setting's size, nothing timed
       (vk_astc_quick_measure) */
    VkQueryPool time_pool;
    /* pairs from VK_BC7_TIMED on: the encoder's strips between frames (vk_bc7_later_time), their blocks and how many
       had a kept choice in time_blocks and time_known */
    u64 time_sub[2 * VK_BC7_TIMED], time_texels[2 * VK_BC7_TIMED], time_blocks[2 * VK_BC7_TIMED],
        time_known[2 * VK_BC7_TIMED];
    u8 time_quick[2 * VK_BC7_TIMED]; /* a fast build's transcode that astc_quick_mtexels follows, between frames too */
    u32 time_bits[2 *
                  VK_BC7_TIMED]; /* the valid bits of the queue a pair was written on: the stream's or the graphics' */
    u64 timed_ns, timed_texels, timed, untimed;
    u32 time_busy, time_most;
    VkBc7LaterTime later_time;
    int time_off, as_set;
    /* uploads that recorded a strip since the last plot (vk_astc_frame_done) */
    u64 uploads;
} Astc;
static Astc g_astc;
/* every barrier this file records, counted (vk_astc_barriers) */
static void astc_barrier(VkCommandBuffer cb, const VkDependencyInfo* d) {
    g_astc.barriers++;
    rec_CmdPipelineBarrier2(cb, d);
}
u64 vk_astc_barriers(void) { return g_astc.barriers; }

/* The ASTC stream (vk.h): command buffers of the compute queue's family, a ring of STREAM_CBS, each reused once the
   value its last submission signals is reached; the batch recording now (cb), and the last value submitted; the texels
   decoded or encoded in the batch (stream_split, as split_before for the graphics queue); the encoder's blocks since
   the last pace and the value the next pace waits for (the half before, as bc7_queued); and the stream's own scratch,
   BC7 scratch, work list and block linear buffers, which the graphics queue never touches. state: 0 not set up yet, 1
   on, -1 off (one queue, astc_compute_queue=0, or the setup failed) */
#define STREAM_CBS 4
VkSemaphore g_vk_astc_sem;
u64 g_vk_astc_wait_value;
static struct {
    VkCommandPool pool;
    VkCommandBuffer cbs[STREAM_CBS];
    u64 done_at[STREAM_CBS];
    u32 next;
    VkCommandBuffer cb;
    u64 val, texels, queued, paced;
    VkBuffer scratch, bc7_scratch, bc7_work, bl, bc7_choice;
    DevMem mem, bc7_mem, work_mem, bl_mem, choice_mem;
    int state;
} g_stream;
/* astc_upload records for the stream: the stream's buffers in place of the graphics queue's */
static int g_on_stream;
static VkBuffer scratch_buf(void) { return g_on_stream ? g_stream.scratch : g_astc.scratch; }
static VkBuffer bc7_scratch_buf(void) { return g_on_stream ? g_stream.bc7_scratch : g_astc.bc7_scratch; }
static VkBuffer bc7_work_buf(void) { return g_on_stream ? g_stream.bc7_work : g_astc.bc7_work; }
static VkBuffer bc7_choice_buf(void) { return g_on_stream ? g_stream.bc7_choice : g_astc.bc7_choice; }
/* The encoder is slow: a small GPU takes about a second over 256 thousand blocks, so a load of many textures queued up
   tens of seconds of it ahead of the GPU, and the device was lost in most runs, with no error in the validation layer
   and no fault in the kernel's log. Past this many blocks an upload waits for the GPU to do them. A wait costs little,
   as the game is held by what the GPU has to do anyway. Splitting them over submissions with no wait did not help */
static u64 bc7_queued_limit(void) {
    static u64 limit;
    if (!limit) {
        /* the GPU's own memory, its biggest device-local heap; an integrated GPU shares the CPU's */
        VkPhysicalDeviceMemoryProperties mp;
        u64 heap = 0;
        vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
        for (u32 h = 0; h < mp.memoryHeapCount; h++)
            if ((mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && mp.memoryHeaps[h].size > heap)
                heap = mp.memoryHeaps[h].size;
        const int shared = g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
        limit = snx_bc7_queue_blocks(g_settings.bc7_queue, heap, shared);
        LOG("vulkan: the BC7 encoder queues up to %llu thousand blocks before an upload waits for the GPU (bc7_queue=%d%s, "
            "%llu MB of the GPU's own memory%s)\n",
            (unsigned long long)(limit >> 10), g_settings.bc7_queue, g_settings.bc7_queue ? "" : ", Auto",
            (unsigned long long)(heap >> 20), shared ? ", shared with the CPU" : "");
    }
    return limit;
}

/* astc.comp's push constants: the strip's width and its slices' height in texels and in blocks, and whether to use
   the specification's sRGB decode mode, whose void extents' R, G and B bytes differ from the UNORM mode's. An SRGB
   image (the texture header's sRGB bit, vk_tic_format) gets the sRGB mode, so the bytes are those an sRGB ASTC
   texture decodes to on the console. Then the tile's shape (tile_shift). */
typedef struct {
    u32 w, h, blocks_x, blocks_y, srgb, tile_shift;
} AstcParams;

/* A workgroup decodes a tile of 64 blocks (astc_decode.glsl), 1 << shift wide: the shape that leaves the fewest of
   a strip's slots empty, the widest of equal ones, as its rows of texels are the longest runs of each store */
static u32 tile_shift(u32 nx, u32 n) {
    u32 best = 6;
    u64 best_slots = ~0ull;
    for (u32 s = 7; s-- > 0;) {
        u32 tw = 1u << s, th = 64u >> s;
        u64 slots = (u64)((nx + tw - 1) / tw) * tw * ((n + th - 1) / th) * th;
        if (slots < best_slots) {
            best_slots = slots;
            best = s;
        }
    }
    return best;
}

static void astc_init(void) {
    if (g_astc.module) return;
    if (!VK_OK(snx_vk_compute_layouts(g_vk.dev, 2, 0, sizeof(AstcParams), &g_astc.ds, &g_astc.layout)))
        fatal("vulkan: cannot create the ASTC descriptor and pipeline layouts");
    if (!VK_OK(snx_vk_shader_module(g_vk.dev, astc_spv, astc_spv_size, &g_astc.module)))
        fatal("vulkan: cannot load the ASTC shader");
    g_astc.cap = 16ull << 20; /* a 2048x2048 slice a strip: fewer barriers between decoding and copying */
    if (g_astc.cap > g_vk.props.limits.maxStorageBufferRange) g_astc.cap = g_vk.props.limits.maxStorageBufferRange;
    if (g_astc.cap > g_vk.alloc_cap) g_astc.cap = g_vk.alloc_cap;
    /* also a copy's destination: an RGBA8 image's texels for the BC7 encoder (vk_bc7_encode_image) */
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                             .size = g_astc.cap,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                             .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    DevMemWant ai = {.at = DM_DEVICE};
    if (!VK_OK(vk_buffer_create(&bi, &ai, &g_astc.scratch, &g_astc.mem, NULL)))
        fatal("vulkan: cannot allocate ASTC scratch memory");
    vk_mem_track(g_astc.mem, VK_OWN_ENCODER);
}

/* astc_bc7.comp's push constants: the strip as astc.comp has it, then the footprint, which is no constant of its
   pipeline, with what the decoder divides by it worked out (the reciprocals of its sides, the weight grid's infill
   steps), the strip's first block in the input, its slices, and its levels (1, or whole levels each half the one
   before) and whether their slices halve too (a volume's). astc_bcn.comp reads the first twelve */
typedef struct {
    u32 w, h, blocks_x, blocks_y, srgb, bw, bh, recip_w, recip_h, infill_ds, infill_dt, in_base, depth, levels, deep;
} AstcBc7Params;
static AstcBc7Params bc7_params(u32 w, u32 h, u32 nx, u32 n, u32 nz, u32 levels, int deep, u32 bw, u32 bh, u32 srgb,
                                u32 in_base) {
    return (AstcBc7Params){w,
                           h,
                           nx,
                           n,
                           srgb,
                           bw,
                           bh,
                           (262144u + bw - 1) / bw,
                           (262144u + bh - 1) / bh,
                           (1024u + bw / 2) / (bw - 1),
                           (1024u + bh / 2) / (bh - 1),
                           in_base,
                           nz,
                           levels,
                           (u32)(deep != 0)};
}
/* the 4x4 blocks of each level of a strip as astc_bc7.glsl walks them into count (levels of them): the first w x h
   texels and nz slices, each after it half as wide and high, and as deep where deep. Their sum */
static u64 bc7_level_counts(u32 w, u32 h, u32 nz, u32 levels, int deep, u64* count) {
    u64 sum = 0;
    for (u32 k = 0; k < levels; k++) {
        count[k] = (u64)((w + 3) / 4) * ((h + 3) / 4) * nz;
        sum += count[k];
        w = w > 1 ? w >> 1 : 1;
        h = h > 1 ? h >> 1 : 1;
        if (deep) nz = nz > 1 ? nz >> 1 : 1;
    }
    return sum;
}

#define BC7_WORK_HEAD 16u /* the work list's four words before the blocks' numbers */
static void bc7_init(void) {
    if (g_astc.bc7_layout) return;
    if (!VK_OK(snx_vk_compute_layouts(g_vk.dev, 4, 0, sizeof(AstcBc7Params), &g_astc.bc7_ds, &g_astc.bc7_layout)))
        fatal("vulkan: cannot create the BC7 encoder's descriptor and pipeline layouts");
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                             .size = g_astc.cap,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                             .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    DevMemWant ai = {.at = DM_DEVICE};
    if (!VK_OK(vk_buffer_create(&bi, &ai, &g_astc.bc7_scratch, &g_astc.bc7_mem, NULL)))
        fatal("vulkan: cannot allocate the BC7 encoder's scratch memory");
    vk_mem_track(g_astc.bc7_mem, VK_OWN_ENCODER);
    /* a word a block the scratch holds, were every block of a strip left to the second pass */
    bi.size = BC7_WORK_HEAD + g_astc.cap / 4;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
               VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (!VK_OK(vk_buffer_create(&bi, &ai, &g_astc.bc7_work, &g_astc.bc7_work_mem, NULL)))
        fatal("vulkan: cannot allocate the BC7 encoder's work list");
    vk_mem_track(g_astc.bc7_work_mem, VK_OWN_ENCODER);
    bi.size = g_astc.cap / 4;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (!VK_OK(vk_buffer_create(&bi, &ai, &g_astc.bc7_choice, &g_astc.bc7_choice_mem, NULL)))
        fatal("vulkan: cannot allocate the BC7 encoder's choices");
    vk_mem_track(g_astc.bc7_choice_mem, VK_OWN_ENCODER);
}

u32 vk_bc7_build(u32 w, u32 h, u32 d) {
    const u64 texels = (u64)w * h * d;
    return texels >= VK_BC7_MODE6_TEXELS ? 2 : texels >= VK_BC7_FAST_TEXELS ? 1 : 0;
}
/* The encoder's pipeline of build `build` (vk_bc7_build), made the first time it is asked for: a run that loads no
   level of a build compiles none of it. The full and the fast build are two passes each (astc_bc7.glsl): pass 0
   over a strip's blocks, which leaves the ones that take the whole search to pass 1. Mode 6 alone and the quick
   build have one. Each is spelled out, and with SPIR-V's packed dot product (bc7_encode.glsl's Dot4) for a GPU that
   has an instruction for it (g_vk.bc7_dot): the same blocks either way */
static const struct {
    const u32* code;
    const u64* size;
    const char* name;
} bc7_builds[2][4][2] = {
    {{{astc_bc7_a_spv, &astc_bc7_a_spv_size, "full, first pass"}, {astc_bc7_b_spv, &astc_bc7_b_spv_size, "full"}},
     {{astc_bc7_fast_a_spv, &astc_bc7_fast_a_spv_size, "fast, first pass"},
      {astc_bc7_fast_b_spv, &astc_bc7_fast_b_spv_size, "fast"}},
     {{astc_bc7_mode6_spv, &astc_bc7_mode6_spv_size, "mode 6"}, {NULL, NULL, NULL}},
     {{astc_bc7_quick_spv, &astc_bc7_quick_spv_size, "quick"}, {NULL, NULL, NULL}}},
    {{{astc_bc7_a_dot_spv, &astc_bc7_a_dot_spv_size, "full, first pass, dot products"},
      {astc_bc7_b_dot_spv, &astc_bc7_b_dot_spv_size, "full, dot products"}},
     {{astc_bc7_fast_a_dot_spv, &astc_bc7_fast_a_dot_spv_size, "fast, first pass, dot products"},
      {astc_bc7_fast_b_dot_spv, &astc_bc7_fast_b_dot_spv_size, "fast, dot products"}},
     {{astc_bc7_mode6_dot_spv, &astc_bc7_mode6_dot_spv_size, "mode 6, dot products"}, {NULL, NULL, NULL}},
     {{astc_bc7_quick_dot_spv, &astc_bc7_quick_dot_spv_size, "quick, dot products"}, {NULL, NULL, NULL}}}};
static int bc7_passes(u32 build) { return build < 2 ? 2 : 1; }
static VkPipeline bc7_pipe(u32 build, u32 pass) {
    const int dot = g_vk.bc7_dot != 0;
    if (g_astc.bc7_pipes[build][pass]) return g_astc.bc7_pipes[build][pass];
    if (!VK_OK(snx_vk_shader_module(g_vk.dev, bc7_builds[dot][build][pass].code, *bc7_builds[dot][build][pass].size,
                                    &g_astc.bc7_modules[build][pass])))
        fatal("vulkan: cannot load the BC7 encoder's %s build", bc7_builds[dot][build][pass].name);
    u64 started = plat_ns();
    if (!VK_OK(snx_vk_module_pipeline(g_vk.dev, vk_pipeline_cache(), g_astc.bc7_layout, g_astc.bc7_modules[build][pass],
                                      NULL, &g_astc.bc7_pipes[build][pass])))
        fatal("vulkan: cannot create the BC7 encoder's %s build", bc7_builds[dot][build][pass].name);
    vk_texture_pipeline_made(plat_ns() - started);
    return g_astc.bc7_pipes[build][pass];
}

/* The BCn format an ASTC texture whose blocks hold no more than it is held in (gpu/texture/astc_kind.h, texture.c):
   1 BC1, 4 BC4, 5 BC5; 0 any other format */
u32 vk_astc_bcn(VkFormat f) {
    return f == VK_FORMAT_BC1_RGBA_UNORM_BLOCK || f == VK_FORMAT_BC1_RGBA_SRGB_BLOCK ? 1u
           : f == VK_FORMAT_BC4_UNORM_BLOCK                                          ? 4u
           : f == VK_FORMAT_BC5_UNORM_BLOCK                                          ? 5u
                                                                                     : 0u;
}
/* astc_bcn.comp's build of kind (1, 4 or 5), made the first time it is asked for, in the BC7 encoder's layout: its
   two buffers are the BC7 encoder's first two, the work list a third it leaves alone */
static const struct {
    const u32* code;
    const u64* size;
    const char* name;
} bcn_builds[3] = {{astc_bc1_spv, &astc_bc1_spv_size, "BC1"},
                   {astc_bc4_spv, &astc_bc4_spv_size, "BC4"},
                   {astc_bc5_spv, &astc_bc5_spv_size, "BC5"}};
static u32 bcn_slot(u32 kind) { return kind == 1 ? 0u : kind == 4 ? 1u : 2u; }
const char* vk_astc_bcn_name(u32 kind) { return bcn_builds[bcn_slot(kind)].name; }
static VkPipeline bcn_pipe(u32 kind) {
    const u32 k = bcn_slot(kind);
    if (g_astc.bcn_pipes[k]) return g_astc.bcn_pipes[k];
    if (!VK_OK(snx_vk_shader_module(g_vk.dev, bcn_builds[k].code, *bcn_builds[k].size, &g_astc.bcn_modules[k])))
        fatal("vulkan: cannot load the ASTC to %s shader", bcn_builds[k].name);
    u64 started = plat_ns();
    if (!VK_OK(snx_vk_module_pipeline(g_vk.dev, vk_pipeline_cache(), g_astc.bc7_layout, g_astc.bcn_modules[k], NULL,
                                      &g_astc.bcn_pipes[k])))
        fatal("vulkan: cannot create the ASTC to %s pipeline", bcn_builds[k].name);
    vk_texture_pipeline_made(plat_ns() - started);
    return g_astc.bcn_pipes[k];
}

void vk_astc_cache_open(void) {
    /* encodes still on their way belong to the cache open when they were recorded, not to this one: dropped (their
       levels are encoded again when they come back). Kept, they landed in the new one at its first landing: a
       headless test that opened its own found the levels a texture of the checks before it had encoded, 10 more
       than its own 9, because the landing that would have stored them in the old one had not come yet */
    for (u32 i = 0; i < g_astc.ncaptures; i++) g_astc.captures[i].sub = 0;
    g_astc.captured = 0;
    vk_bc7_cache_open(0);
}

/* the last submission vk_astc_frame_done had: what the background waits for is done up to it */
static u64 g_bg_landed;
/* the BC7 blocks of a level of w x h texels and depth slices or layers */
static u64 level_blocks(u32 w, u32 h, u32 depth) { return (u64)((w + 3) / 4) * ((h + 3) / 4) * depth * 16; }
int vk_astc_quick_measure(int on) {
    const int had = !g_astc.as_set;
    g_astc.as_set = !on;
    return had;
}
u64 vk_astc_quick_texels(u64* ns, u64* texels) {
    *ns = g_astc.timed_ns;
    *texels = g_astc.timed_texels;
    return snx_astc_quick_texels(g_settings.astc_quick_mtexels, g_astc.as_set ? 0 : g_astc.timed_ns,
                                 g_astc.timed_texels);
}
/* the size is the one the fast build's time here gives (snx_astc_quick_texels past its start), not the setting's */
static int quick_measured(void) {
    const u64 start = snx_astc_quick_texels(g_settings.astc_quick_mtexels, 0, 0);
    return !g_astc.as_set && start && g_astc.timed_ns && g_astc.timed_texels >= start;
}
/* a level of that many texels, all its layers or slices counted, is a very large one (astc_quick_mtexels, or the size
   the fast build's time here gives) */
static int quick_level(u64 texels) {
    u64 ns, timed;
    const u64 size = vk_astc_quick_texels(&ns, &timed);
    return size && texels >= size;
}
void vk_astc_quick_timed(u64 ns, u64 texels) {
    const int was = quick_measured();
    g_astc.timed_ns += ns;
    g_astc.timed_texels += texels;
    if (was || !quick_measured()) return;
    u64 a, b;
    const u64 size = vk_astc_quick_texels(&a, &b);
    LOG("vulkan: very large ASTC levels, encoded quickly where held as BC7 at load, are those of %.1f megatexels or "
        "more from now on: the BC7 encoder's fast build took %.2f ns a texel of the GPU's time here over %.1f "
        "megatexels, and astc_quick_mtexels=%d stands for a %.2f s encode (%.0f ns a texel on a Radeon 890M)\n",
        (double)size / (1 << 20), (double)g_astc.timed_ns / (double)g_astc.timed_texels,
        (double)g_astc.timed_texels / (1 << 20), g_settings.astc_quick_mtexels,
        (double)snx_astc_quick_texels(g_settings.astc_quick_mtexels, 0, 0) * SNX_ASTC_QUICK_REF_NS / 1e9,
        SNX_ASTC_QUICK_REF_NS);
}
void vk_astc_quick_say(void) {
    u64 ns, texels;
    const u64 size = vk_astc_quick_texels(&ns, &texels);
    if (!texels && !g_vk.astc_at_load) return; /* nothing encoded as BC7, and nothing to be at load */
    if (!size)
        LOG("vulkan: very large ASTC levels: none, astc_quick_mtexels=0\n");
    else if (quick_measured())
        LOG("vulkan: very large ASTC levels from %.1f megatexels, the time astc_quick_mtexels=%d stands for at the BC7 "
            "encoder's fast build measured here, %.2f ns a texel over %.1f megatexels (%llu dispatches timed, %llu "
            "with none of the %d pairs of timestamps free, %u of them taken at most)\n",
            (double)size / (1 << 20), g_settings.astc_quick_mtexels, (double)ns / (double)texels,
            (double)texels / (1 << 20), (unsigned long long)g_astc.timed, (unsigned long long)g_astc.untimed,
            VK_BC7_TIMED, g_astc.time_most);
    else {
        char why[160];
        if (!g_vk.gfx_timestamp_bits)
            snprintf(why, sizeof why, "the graphics queue writes no timestamps, so the encoder is not timed here");
        else if (g_astc.time_off)
            snprintf(why, sizeof why, "no query pool for the encoder's timestamps");
        else if (g_astc.as_set)
            snprintf(why, sizeof why, "the encoder's time is not measured");
        else if (!texels)
            snprintf(why, sizeof why, "no dispatch of the encoder's fast build of a megatexel or more timed yet");
        else
            snprintf(why, sizeof why, "the encoder's fast build has been timed over %.1f of the %d megatexels it takes",
                     (double)texels / (1 << 20), g_settings.astc_quick_mtexels);
        LOG("vulkan: very large ASTC levels from %d megatexels, astc_quick_mtexels as set: %s\n",
            g_settings.astc_quick_mtexels, why);
    }
}

int vk_astc_cached(u32 w, u32 h, u32 depth) {
    const u64 n = level_blocks(w, h, depth);
    return vk_bc7_cache_max() && n <= VK_BC7_CAPTURE_BYTES && n <= g_vk.alloc_cap;
}
int vk_astc_quick(u32 w, u32 h, u32 depth) {
    return vk_bc7_cache_max() && quick_level((u64)w * h * depth); /* its pieces, whatever its size */
}

void vk_bc7_level_key(const u64 content[2], u32 w, u32 h, u32 depth, u32 layers, u32 bw, u32 bh, int srgb, u32 build,
                      u64 key[2]) {
    const VkBc7Level lv = {w, h, depth, layers, bw, bh, (u32)srgb, build};
    vk_bc7_key(content, &lv, key);
}

/* astc_dump: each whole level's blocks as the decoder reads them (deswizzled on the GPU, so the CPU never has them in
   rows), copied strip by strip into the frame's readback ring and written into the level's .astc file once their
   submission is done. DUMP_MAX bytes a run, a debugging aid */
#define DUMP_MAX (2ull << 30)
typedef struct {
    u8* p;
    DevMem mem;
    u64 off, size, sub, at;
    u32 file;
} AstcDump;
static struct {
    AstcDump* d;
    u32 n, cap, files;
    u64 bytes;
} g_dump;
static void dump_path(u32 file, char* path, size_t n) {
    snprintf(path, n, "%s/%06u.astc", g_settings.astc_dump, file);
}
/* a new level's file with astcenc's header: the footprint, then width, height and depth in 24 bits each. Its number,
   or ~0 when the dump is off, full, or the file can't be made */
static u32 dump_begin(u32 w, u32 h, u32 depth, u32 bw, u32 bh, u64 bytes) {
    char path[1100];
    if (!g_settings.astc_dump[0] || g_dump.bytes + bytes > DUMP_MAX) return ~0u;
    const u8 hdr[16] = {0x13, 0xAB, 0xA1, 0x5C, (u8)bw, (u8)bh, 1, (u8)w, (u8)(w >> 8), (u8)(w >> 16), (u8)h,
                        (u8)(h >> 8), (u8)(h >> 16), (u8)depth, (u8)(depth >> 8), (u8)(depth >> 16)};
    dump_path(g_dump.files, path, sizeof path);
    FILE* f = fopen(path, "wb");
    if (!f || fwrite(hdr, 1, 16, f) != 16) {
        LOG_LIMIT(1, "vulkan: astc_dump cannot write %s\n", path);
        if (f) fclose(f);
        return ~0u;
    }
    fclose(f);
    g_dump.bytes += bytes;
    return g_dump.files++;
}
/* a strip's blocks, size bytes at off in buf, read back for file `file`, where they go at byte `at` of its blocks */
static void dump_strip(VkCommandBuffer cb, u32 file, VkBuffer buf, u64 off, u64 size, u64 at) {
    VkBuffer back;
    AstcDump d = {.size = size, .at = at, .file = file};
    if (file == ~0u || !(d.p = vk_stage_back(size, &back, &d.off, &d.mem))) return;
    if (g_dump.n == g_dump.cap) {
        u32 cap = g_dump.cap ? g_dump.cap * 2 : 64;
        AstcDump* grown = realloc(g_dump.d, cap * sizeof *grown);
        if (!grown) return;
        g_dump.d = grown;
        g_dump.cap = cap;
    }
    const VkBufferCopy r = {off, d.off, size};
    rec_CmdCopyBuffer(cb, buf, back, 1, &r);
    VkBufferMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
                                .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                                .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                                .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .buffer = back,
                                .offset = d.off,
                                .size = size};
    VkDependencyInfo dep = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &b};
    astc_barrier(cb, &dep);
    d.sub = vk_submit_number();
    g_dump.d[g_dump.n++] = d;
}
static void dump_landed(u64 sub) {
    u32 kept = 0;
    for (u32 i = 0; i < g_dump.n; i++) {
        AstcDump* d = &g_dump.d[i];
        if (d->sub > sub) {
            g_dump.d[kept++] = *d;
            continue;
        }
        char path[1100];
        dump_path(d->file, path, sizeof path);
        FILE* f = fopen(path, "r+b");
        vk_devmem_invalidate(d->mem, d->off, d->size);
        if (f && !fseek(f, (long)(16 + d->at), SEEK_SET)) fwrite(d->p, 1, d->size, f);
        if (f) fclose(f);
    }
    g_dump.n = kept;
}

void vk_astc_frame_done(u64 sub) {
    if (sub > g_bg_landed) g_bg_landed = sub;
    if (g_dump.n) dump_landed(sub);
    /* the fast build's transcodes timed in it (bc7_time_begin): no wait, its work is done; one whose results aren't
       there (a submission that failed) is left out */
    for (u32 i = 0; i < 2 * VK_BC7_TIMED; i++) {
        u64 ts[2];
        if (!g_astc.time_sub[i] || g_astc.time_sub[i] > sub) continue;
        g_astc.time_sub[i] = 0;
        if (i < VK_BC7_TIMED) g_astc.time_busy--;
        if (vkGetQueryPoolResults(g_vk.dev, g_astc.time_pool, 2 * i, 2, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT) !=
            VK_SUCCESS)
            continue;
        const u64 mask = g_astc.time_bits[i] >= 64 ? ~0ull : (1ull << g_astc.time_bits[i]) - 1;
        const u64 ns = (u64)((double)((ts[1] - ts[0]) & mask) * g_vk.props.limits.timestampPeriod);
        if (g_astc.time_quick[i]) {
            g_astc.timed++;
            vk_astc_quick_timed(ns, g_astc.time_texels[i]);
        }
        if (i >= VK_BC7_TIMED) {
            VkBc7LaterTime* l = &g_astc.later_time;
            const u64 blocks = g_astc.time_blocks[i], known = g_astc.time_known[i];
            l->strips++;
            l->ns += ns;
            l->blocks += blocks;
            l->known += known;
            if (known == blocks) l->all_ns += ns, l->all_blocks += blocks;
            if (!known) l->none_ns += ns, l->none_blocks += blocks;
        }
    }
    for (u32 i = 0; g_astc.captured && i < g_astc.ncaptures; i++) {
        Bc7Capture* c = &g_astc.captures[i];
        if (!c->sub || c->sub > sub) continue;
        vk_devmem_invalidate(c->mem, c->off, c->size);
        vk_bc7_cache_put(c->key, c->back, c->size);
        g_astc.captured -= c->size;
        c->sub = 0;
    }
    /* the encoder's choices in it, into their levels' (bc7_choices.c) */
    for (u32 i = 0; i < g_astc.nchoice_reads; i++) {
        ChoiceRead* r = &g_astc.choice_reads[i];
        if (!r->sub || r->sub > sub) continue;
        vk_devmem_invalidate(r->mem, r->off, r->count * 4);
        vk_bc7_choices_put(r->key, r->n, r->first, r->back, r->count);
        r->sub = 0;
    }
    /* the kind reads in it: their words out of the ring, which the frame's next use of it overwrites */
    for (u32 i = 0; i < g_astc.nkinds; i++) {
        KindRead* k = &g_astc.kinds[i];
        if (!k->words || !k->sub || k->sub > sub) continue;
        vk_devmem_invalidate(k->mem, k->off, (u64)k->n * 4);
        memcpy(k->words, k->back, (size_t)k->n * 4);
        k->sub = 0;
    }
    /* one point per landed submission: how many uploads recorded a strip and how many MB their results took,
       RGBA8, BC7 or BCN. The count is of uploads that recorded a strip; a keep_only upload is counted before it
       returns, so it is included even though it does not transcode. The zones on each strip's dispatch say the
       block size, slice count and the strip's own cost */
    {
        static const char k_uploads[] = "vk mem astc uploads";
        static const char k_mb[] = "vk mem astc MB";
        static u64 was_uploads, was_bytes;
        u64 bytes = g_astc.rgba8_bytes + g_astc.bc7_bytes + g_astc.bcn_bytes[0] + g_astc.bcn_bytes[1] +
                    g_astc.bcn_bytes[2];
        SNX_PLOT(k_uploads, (double)(g_astc.uploads - was_uploads));
        SNX_PLOT(k_mb, (double)(bytes - was_bytes) / 1048576.0);
        was_uploads = g_astc.uploads;
        was_bytes = bytes;
    }
}

/* the blocks the cache holds of key, size bytes of them, staged and copied into img by copy (its bufferOffset set
   here; no copy when img is VK_NULL_HANDLE). Where cb goes through the recording thread, that thread copies them into
   staging and makes the copy, in order with cb's commands (vk_bc7_cache_read_later). CACHED_QUEUED then, CACHED_DONE
   when they were staged and copied at once, CACHED_NONE when they aren't held, CACHED_NO_ROOM when staging has no room
   this frame */
enum { CACHED_NO_ROOM = -1, CACHED_NONE, CACHED_DONE, CACHED_QUEUED };
static int stage_cached(VkCommandBuffer cb, const u64 key[2], u64 size, VkImage img, VkBufferImageCopy copy) {
    VkBuffer buf;
    u64 off;
    DevMem mem = 0;
    u8* p;
    if (vk_bc7_cache_find(key) != size) return CACHED_NONE;
    if (!(p = vk_stage_output(size, 16, &buf, &off, &mem))) return CACHED_NO_ROOM;
    copy.bufferOffset = off;
    if (vk_rec_ring(cb)) {
        /* timed for vk_gpu_profile as rec_CmdCopyBufferToImage times the copy it records */
        const int timed =
            img && vk_gpuprof_profiled(cb) &&
            vk_gpuprof_op_begin(cb, VK_OP_TO_IMAGE,
                                (u64)((const u8*)__builtin_return_address(0) - (const u8*)vk_gpuprof_base()), 0);
        const int r =
            vk_bc7_cache_read_later(cb, key, size, p, mem, off, buf, img, VK_LAYOUT(TRANSFER_DST_OPTIMAL), &copy);
        if (timed) vk_gpuprof_op_end(cb);
        if (r >= 0) return r ? CACHED_QUEUED : CACHED_NONE;
    }
    if (!vk_bc7_cache_read(key, p, size)) return CACHED_NONE;
    if (img) rec_CmdCopyBufferToImage(cb, buf, img, VK_LAYOUT(TRANSFER_DST_OPTIMAL), 1, &copy);
    return CACHED_DONE;
}

/* Live levels. One game holds the same ASTC level contents in textures at many addresses at once: in about a minute of
   it 47% of the BC7 cache's reads (13,143 of 27,977, 1.0 GB) were of a level that another texture's image held, at
   another address in all but 55. Such a level is copied from that image on the GPU (vkCmdCopyImage, BC7 to BC7) in
   place of a copy of the cache's blocks and its staging upload.

   A texture records each whole level of its own image that its upload wrote: decoded and encoded, from the cache or
   copied (live_put). The level is the key's, so its shape, format and blocks are the same. The record holds while the
   texture is still at its address with the same image and write generation (every upload, load of pieces, draw into
   it or new image changes wgen, vk_surf_gen), its upload is whole and no render target was copied in (took_drawn). A
   level whose cache read is still on the recording thread holds once that read's submission is done and the cache
   still holds its blocks */
static void live_put(const u64 key[2], const Surf* t, u32 level, u32 layer, u64 sub) {
    g_astc.live[key[0] & (BC7_LIVE - 1)] =
        (Bc7Live){{key[0], key[1]}, (Surf*)t, t->gva, t->img, t->wgen, level, layer, sub};
}
/* the live level of key, size bytes of blocks, that another texture than t holds in an image of t's format: NULL for
   none */
static const Bc7Live* live_level(const u64 key[2], u64 size, const Surf* t) {
    const Bc7Live* l = &g_astc.live[key[0] & (BC7_LIVE - 1)];
    if (!l->surf || l->surf == t || l->img == t->img || l->key[0] != key[0] || l->key[1] != key[1]) return NULL;
    if (l->sub && (g_bg_landed < l->sub || vk_bc7_cache_find(key) != size)) return NULL;
    for (const Surf* s = vk_surf_first(l->gva); s; s = vk_surf_next(s))
        if (s == l->surf)
            return s->wgen == l->wgen && s->img == l->img && s->f.vk == t->f.vk && s->upload_valid && !s->took_drawn &&
                           !s->sparse && !s->bricks
                       ? l
                       : NULL;
    return NULL;
}

/* a level's blocks from the cache (size bytes of them) staged and copied into level `level` of img, t's image or its
   BC7 image of later, w x h texels and depth slices, or with layered depth layers from layer: 0 when they aren't
   there or staging has no room. Into t's own image, a level that another
   texture holds is copied from that one's image instead (live_level) */
static int bc7_from_cache(VkCommandBuffer cb, Surf* t, VkImage img, const u64 key[2], u64 size, u32 w, u32 h, u32 depth,
                          u32 level, u32 layer, int layered) {
    const int own = img == t->img && !t->sparse && !t->bricks;
    const Bc7Live* l = own ? live_level(key, size, t) : NULL;
    if (l) {
        vk_surf_use(cb, l->surf, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), VK_PIPELINE_STAGE_2_COPY_BIT,
                    VK_ACCESS_2_TRANSFER_READ_BIT);
        const VkImageCopy r = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l->level, l->layer, layered ? depth : 1},
                               .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, layered ? depth : 1},
                               .extent = {w, h, layered ? 1 : depth}};
        rec_CmdCopyImage(cb, l->surf->img, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), img, VK_LAYOUT(TRANSFER_DST_OPTIMAL), 1,
                         &r);
        g_astc.bc7_copies++;
        live_put(key, t, level, layer, 0);
        return 1;
    }
    const VkBufferImageCopy copy = {.bufferRowLength = (w + 3) / 4 * 4,
                                    .bufferImageHeight = (h + 3) / 4 * 4,
                                    .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, layered ? depth : 1},
                                    .imageExtent = {w, h, layered ? 1 : depth}};
    const int r = stage_cached(cb, key, size, img, copy);
    if (r <= CACHED_NONE) return 0;
    if (own) live_put(key, t, level, layer, r == CACHED_QUEUED ? vk_submit_number() : 0);
    g_astc.bc7_hits++;
    return 1;
}

/* a free slot for an encode's blocks, size bytes of them, with room taken in the readback ring (its buffer in *buf): -1
   when there is no slot or room, the bound is reached, or the same blocks are on their way already */
static int bc7_capture(const u64 key[2], u64 size, VkBuffer* buf) {
    int slot = -1;
    if (g_astc.captured + size > VK_BC7_CAPTURE_BYTES) return -1;
    for (u32 i = 0; i < g_astc.ncaptures; i++) {
        const Bc7Capture* c = &g_astc.captures[i];
        if (!c->sub && slot < 0)
            slot = (int)i;
        else if (c->sub && c->key[0] == key[0] && c->key[1] == key[1])
            return -1;
    }
    if (slot < 0) {
        u32 n = g_astc.ncaptures ? g_astc.ncaptures * 2 : 64;
        Bc7Capture* grown = realloc(g_astc.captures, (size_t)n * sizeof *grown);
        if (!grown) return -1;
        for (u32 i = g_astc.ncaptures; i < n; i++) grown[i] = (Bc7Capture){0};
        slot = (int)g_astc.ncaptures;
        g_astc.captures = grown;
        g_astc.ncaptures = n;
    }
    Bc7Capture* c = &g_astc.captures[slot];
    c->back = vk_stage_back(size, buf, &c->off, &c->mem);
    return c->back ? slot : -1;
}
/* the blocks capture slot took are the host's to read once the submission recording now is done: a barrier to the host
   after the copies into them, and the slot keyed */
static void bc7_capture_done(VkCommandBuffer cb, int slot, VkBuffer buf, const u64 key[2], u64 size) {
    Bc7Capture* c = &g_astc.captures[slot];
    VkBufferMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
                                .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                                .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                                .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .buffer = buf,
                                .offset = c->off,
                                .size = size};
    VkDependencyInfo d = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &b};
    astc_barrier(cb, &d);
    c->key[0] = key[0];
    c->key[1] = key[1];
    c->size = size;
    c->sub = vk_submit_number();
    g_astc.captured += size;
}

int vk_bc7_cache_level(VkCommandBuffer cb, Surf* t, const u64 key[2], u32 level, u32 w, u32 h, u32 slices, int is3d) {
    return bc7_from_cache(cb, t, t->bc7.img, key, level_blocks(w, h, slices), w, h, slices, level, 0, !is3d);
}

int vk_bc7_capture_level(VkCommandBuffer cb, VkImage img, const u64 key[2], u32 level, u32 w, u32 h, u32 slices,
                         int is3d) {
    const u64 size = level_blocks(w, h, slices);
    VkBuffer buf;
    if (vk_bc7_cache_find(key)) return 1;
    const int slot = bc7_capture(key, size, &buf);
    if (slot < 0) return 0;
    const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, level, 1, 0, VK_REMAINING_ARRAY_LAYERS};
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                               .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                               .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
                               .oldLayout = VK_LAYOUT(TRANSFER_DST_OPTIMAL),
                               .newLayout = VK_LAYOUT(TRANSFER_SRC_OPTIMAL),
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .image = img,
                               .subresourceRange = range};
    VkDependencyInfo d = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    astc_barrier(cb, &d);
    VkBufferImageCopy copy = {.bufferOffset = g_astc.captures[slot].off,
                              .bufferRowLength = (w + 3) / 4 * 4,
                              .bufferImageHeight = (h + 3) / 4 * 4,
                              .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, is3d ? 1 : slices},
                              .imageExtent = {w, h, is3d ? slices : 1}};
    rec_CmdCopyImageToBuffer(cb, img, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), buf, 1, &copy);
    /* the level back to where the encoder's copies leave the rest of the image */
    b.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    b.srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
    b.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    b.oldLayout = VK_LAYOUT(TRANSFER_SRC_OPTIMAL);
    b.newLayout = VK_LAYOUT(TRANSFER_DST_OPTIMAL);
    astc_barrier(cb, &d);
    bc7_capture_done(cb, slot, buf, key, size);
    return 1;
}

u64 vk_astc_bc7_copies(void) { return g_astc.bc7_copies; }
void vk_astc_stats(u64* levels, u64* hits, u64* bytes, u64* rgba8_bytes) {
    *hits = g_astc.bc7_hits;
    *levels = g_astc.bc7_levels;
    *bytes = g_astc.bc7_bytes;
    *rgba8_bytes = g_astc.bc7_rgba8_bytes;
}
u64 vk_astc_rgba8_bytes(void) { return g_astc.rgba8_bytes; }
void vk_astc_kind_seen(int outcome, u64 ns, int again) {
    if (outcome < 0 || outcome >= VK_ASTC_KIND_N) return;
    if (!again) {
        g_astc.kind_made[outcome]++;
        g_astc.kind_made_ns += ns;
        return;
    }
    g_astc.kind_again++;
    g_astc.kind_again_ns += ns;
    g_astc.kind_changed += again == 2;
}
const char* vk_astc_kind_name(int outcome) {
    static const char* const names[VK_ASTC_KIND_N] = {
        "luminance alone",
        "luminance and alpha",
        "opaque colour on one line a 4x4 block",
        "luminance alone in sRGB, which BC4 has not",
        "colour and alpha",
        "colour on more than one line a 4x4 block",
        "luminance and alpha in sRGB, which BC5 has not",
        "the error colour or HDR",
        "blocks not read (a sparse texture, no room to keep them, or no read came back)"};
    return outcome >= 0 && outcome < VK_ASTC_KIND_N ? names[outcome] : "?";
}
void vk_astc_kind_say(void) {
    u64 n = 0;
    for (int k = 0; k < VK_ASTC_KIND_N; k++) n += g_astc.kind_made[k];
    if (!n) return;
    char line[512];
    int at =
        snprintf(line, sizeof line,
                 "vulkan: astc_textures=0 (Approximate): %llu ASTC textures read by their blocks' kind in %llu ms:",
                 (unsigned long long)n, (unsigned long long)(g_astc.kind_made_ns / 1000000));
    for (int k = 0; k < VK_ASTC_KIND_N && at < (int)sizeof line; k++)
        if (g_astc.kind_made[k])
            at += snprintf(line + at, sizeof line - at, " %llu %s%s;", (unsigned long long)g_astc.kind_made[k],
                           vk_astc_kind_name(k),
                           k == VK_ASTC_KIND_BC4         ? " (BC4)"
                           : k == VK_ASTC_KIND_BC5       ? " (BC5)"
                           : k <= VK_ASTC_KIND_SRGB_GREY ? " (BC1)"
                                                         : "");
    for (int k = 0; k < 3 && at < (int)sizeof line; k++)
        if (g_astc.bcn_levels[k])
            at += snprintf(line + at, sizeof line - at, " %s %llu levels, %llu MB where RGBA8 takes %llu;",
                           bcn_builds[k].name, (unsigned long long)g_astc.bcn_levels[k],
                           (unsigned long long)(g_astc.bcn_bytes[k] >> 20),
                           (unsigned long long)(g_astc.bcn_rgba8_bytes[k] >> 20));
    if (g_astc.kind_again && at < (int)sizeof line)
        snprintf(line + at, sizeof line - at,
                 " %llu read again as they loaded again (%llu ms), %llu of them to another format",
                 (unsigned long long)g_astc.kind_again, (unsigned long long)(g_astc.kind_again_ns / 1000000),
                 (unsigned long long)g_astc.kind_changed);
    LOG("%s\n", line);
}
void vk_astc_bcn_stats(u64 levels[3], u64 bytes[3], u64 rgba8_bytes[3]) {
    for (int k = 0; k < 3; k++) {
        levels[k] = g_astc.bcn_levels[k];
        bytes[k] = g_astc.bcn_bytes[k];
        rgba8_bytes[k] = g_astc.bcn_rgba8_bytes[k];
    }
}
u64 vk_astc_dispatches(void) { return g_astc.bc7_dispatches; }

static VkPipeline astc_pipeline(u32 bw, u32 bh) {
    VkPipeline* pipe = &g_astc.pipes[bw - 4][bh - 4];
    if (*pipe) return *pipe;
    const u32 dims[2] = {bw, bh};
    const VkSpecializationMapEntry entries[2] = {{0, 0, sizeof(u32)}, {1, sizeof(u32), sizeof(u32)}};
    VkSpecializationInfo spec = {.mapEntryCount = 2, .pMapEntries = entries, .dataSize = sizeof dims, .pData = dims};
    u64 started = plat_ns();
    if (!VK_OK(snx_vk_module_pipeline(g_vk.dev, vk_pipeline_cache(), g_astc.layout, g_astc.module, &spec, pipe)))
        fatal("vulkan: cannot create the ASTC compute pipeline");
    vk_texture_pipeline_made(plat_ns() - started);
    return *pipe;
}

/* The fast build's transcode of texels (its BC7 blocks' texels) of SNX_ASTC_QUICK_TIMED_TEXELS or more goes between a
   pair of timestamps, each after all the work before it, where the graphics queue has them and a pair is free
   (VK_BC7_TIMED at once: the rest go untimed), and its time goes into the sum that astc_quick_mtexels follows once its
   submission is done (vk_astc_frame_done). bc7_time_begin before its first pass, the pair (-1 untimed); bc7_time_end
   after its last. A strip between frames (later: a level kept for a texture's BC7 image) is timed in the pairs from
   VK_BC7_TIMED on, for vk_bc7_later_time, and for astc_quick_mtexels too where it is the fast build's */
static int bc7_time_begin(VkCommandBuffer cb, u32 build, u64 texels, int later) {
    int pair;
    /* the stream's on the compute queue (a pair's two timestamps on one queue), whose family has bits of its own */
    const u32 bits = g_on_stream ? g_vk.compute_timestamp_bits : g_vk.gfx_timestamp_bits;
    const int quick = build == 1 && texels >= SNX_ASTC_QUICK_TIMED_TEXELS && !g_astc.as_set;
    if (!bits || g_astc.time_off || (!later && !quick)) return -1;
    if (!g_astc.time_pool) {
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                    .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                    .queryCount = 4 * VK_BC7_TIMED};
        g_astc.time_off = !VK_OK(vkCreateQueryPool(g_vk.dev, &qi, NULL, &g_astc.time_pool));
        if (g_astc.time_off) return -1;
    }
    const int from = later ? VK_BC7_TIMED : 0;
    for (pair = from; pair < from + VK_BC7_TIMED && g_astc.time_sub[pair]; pair++) {}
    if (pair == from + VK_BC7_TIMED) {
        if (later)
            g_astc.later_time.untimed++;
        else
            g_astc.untimed++;
        return -1;
    }
    g_astc.time_bits[pair] = bits;
    g_astc.time_quick[pair] = (u8)quick;
    rec_CmdResetQueryPool(cb, g_astc.time_pool, 2u * (u32)pair, 2);
    rec_CmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g_astc.time_pool, 2u * (u32)pair);
    return pair;
}
static void bc7_time_end(VkCommandBuffer cb, int pair, u64 texels, u64 blocks, u64 known) {
    if (pair < 0) return;
    rec_CmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g_astc.time_pool, 2u * (u32)pair + 1);
    g_astc.time_sub[pair] = vk_submit_number();
    g_astc.time_texels[pair] = texels;
    g_astc.time_blocks[pair] = blocks;
    g_astc.time_known[pair] = known;
    if (pair < VK_BC7_TIMED && ++g_astc.time_busy > g_astc.time_most) g_astc.time_most = g_astc.time_busy;
}
void vk_bc7_later_time(VkBc7LaterTime* t) { *t = g_astc.later_time; }

/* the stages and accesses of a scratch buffer's uses: a shader writing it, a shader reading it, a copy reading it */
enum { USE_WRITE, USE_READ, USE_COPY };
static const VkPipelineStageFlags2 use_stage[3] = {
    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_2_COPY_BIT};
static const VkAccessFlags2 use_access[3] = {VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                                             VK_ACCESS_2_TRANSFER_READ_BIT};

/* orders use `to` of a scratch buffer after use `from`, or after either reader with from_readers */
static void scratch_barrier(VkCommandBuffer cb, VkBuffer buf, int from, int from_readers, int to) {
    VkBufferMemoryBarrier2 b = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
        .srcStageMask = from_readers ? use_stage[USE_READ] | use_stage[USE_COPY] : use_stage[from],
        .srcAccessMask = from_readers ? use_access[USE_READ] | use_access[USE_COPY] : use_access[from],
        .dstStageMask = use_stage[to],
        .dstAccessMask = use_access[to],
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = buf,
        .size = VK_WHOLE_SIZE};
    VkDependencyInfo d = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &b};
    astc_barrier(cb, &d);
}

static VkDescriptorSet two_buffers(VkBuffer in, u64 in_off, u64 in_size, VkBuffer out, u64 out_size) {
    VkDescriptorSet set = vk_desc_alloc(g_astc.ds);
    if (!set) return VK_NULL_HANDLE;
    VkDescriptorBufferInfo buffers[2] = {{in, in_off, in_size}, {out, 0, out_size}};
    snx_vk_storage_buffers(g_vk.dev, set, buffers, 2);
    return set;
}

/* astc_bc7.comp's descriptors: the ASTC blocks, the encoder's scratch buffer for size bytes of BC7 blocks, and the
   work list */
static VkDescriptorSet bc7_buffers(VkBuffer in, u64 in_off, u64 in_size, u64 out_size) {
    VkDescriptorSet set = vk_desc_alloc(g_astc.bc7_ds);
    if (!set) return VK_NULL_HANDLE;
    VkDescriptorBufferInfo buffers[4] = {{in, in_off, in_size},
                                         {bc7_scratch_buf(), 0, out_size},
                                         {bc7_work_buf(), 0, BC7_WORK_HEAD + out_size / 4},
                                         {bc7_choice_buf(), 0, out_size / 4}};
    snx_vk_storage_buffers(g_vk.dev, set, buffers, 4);
    return set;
}

/* orders a use of the work list after the ones before: 0 its head set (fills, the CLEAR stage) after the second
   pass's reads of it; 1 the first pass, and the indirect dispatch that reads the head's 1s, after the fills; 2 the
   second pass after the first's writes */
static void work_barrier(VkCommandBuffer cb, int to) {
    static const VkPipelineStageFlags2 src_stage[3] = {
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_PIPELINE_STAGE_2_CLEAR_BIT,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT};
    static const VkAccessFlags2 src_access[3] = {
        VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
    static const VkPipelineStageFlags2 dst_stage[3] = {
        VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT};
    static const VkAccessFlags2 dst_access[3] = {
        VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
            VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT,
        VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT};
    VkBufferMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
                                .srcStageMask = src_stage[to],
                                .srcAccessMask = src_access[to],
                                .dstStageMask = dst_stage[to],
                                .dstAccessMask = dst_access[to],
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .buffer = bc7_work_buf(),
                                .size = VK_WHOLE_SIZE};
    VkDependencyInfo d = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &b};
    astc_barrier(cb, &d);
}

/* orders a use of the encoder's choices after the one before: 0 the copy or fill into it after the encode and the copy
   out of the strip before; 1 the encode after that copy in; 2 the copy out after the encode */
static void choice_barrier(VkCommandBuffer cb, int to) {
    static const VkPipelineStageFlags2 src_stage[3] = {
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
        VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT};
    static const VkAccessFlags2 src_access[3] = {
        VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT,
        VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
    static const VkPipelineStageFlags2 dst_stage[3] = {VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                                                       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                                       VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT};
    static const VkAccessFlags2 dst_access[3] = {
        VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        VK_ACCESS_2_TRANSFER_READ_BIT};
    VkBufferMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
                                .srcStageMask = src_stage[to],
                                .srcAccessMask = src_access[to],
                                .dstStageMask = dst_stage[to],
                                .dstAccessMask = dst_access[to],
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .buffer = bc7_choice_buf(),
                                .size = VK_WHOLE_SIZE};
    VkDependencyInfo d = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &b};
    astc_barrier(cb, &d);
}
/* the choices a strip is encoded with, count[k] blocks of its level k (levels of them) one level after another: each
   level's kept ones from at[k]'s first block (0 where none is known), or 0, the whole search, for a level none are
   kept for (at NULL, or no key); all 0 where no level has them or there is no room to stage them. It gives how many
   blocks had one */
static u64 choices_in(VkCommandBuffer cb, const ChoiceAt* at, u32 levels, const u64* count, u64 blocks) {
    const u16* kept[VK_TEX_MAX_LEVELS];
    int any = 0;
    for (u32 k = 0; k < levels; k++) {
        kept[k] = at && at[k].key ? vk_bc7_choices_find(at[k].key, at[k].n) : NULL;
        if (kept[k] && (at[k].first > at[k].n || count[k] > at[k].n - at[k].first)) kept[k] = NULL;
        any |= kept[k] != NULL;
    }
    VkBuffer up = VK_NULL_HANDLE;
    u64 off = 0;
    u8* p = any ? vk_stage_upload(blocks * 4, 4, &up, &off) : NULL;
    choice_barrier(cb, 0);
    u64 known = 0;
    if (p) {
        for (u32 k = 0; k < levels; k++) {
            u64 level_known = 0;
            if (!kept[k]) memset(p, 0, (size_t)count[k] * 4);
            for (u64 i = 0; kept[k] && i < count[k]; i++) {
                const u32 w = kept[k][at[k].first + i];
                memcpy(p + i * 4, &w, 4);
                level_known += w != 0;
            }
            if (kept[k]) vk_bc7_choices_given(count[k], level_known);
            known += level_known;
            p += count[k] * 4;
        }
        const VkBufferCopy r = {off, 0, blocks * 4};
        rec_CmdCopyBuffer(cb, up, bc7_choice_buf(), 1, &r);
    } else
        rec_CmdFillBuffer(cb, bc7_choice_buf(), 0, blocks * 4, 0);
    choice_barrier(cb, 1);
    return known;
}
/* a free slot of choice_reads, grown where none is: -1 when there is no memory for more */
static int choice_slot(void) {
    u32 slot = 0;
    while (slot < g_astc.nchoice_reads && g_astc.choice_reads[slot].sub) slot++;
    if (slot == g_astc.nchoice_reads) {
        const u32 n = g_astc.nchoice_reads ? g_astc.nchoice_reads * 2 : 64;
        ChoiceRead* grown = realloc(g_astc.choice_reads, (size_t)n * sizeof *grown);
        if (!grown) return -1;
        for (u32 i = g_astc.nchoice_reads; i < n; i++) grown[i] = (ChoiceRead){0};
        g_astc.choice_reads = grown;
        g_astc.nchoice_reads = n;
    }
    return (int)slot;
}
/* the choices the encode of a strip made (blocks of them, count[k] of its level k), into the readback ring, one range,
   for each kept level's (vk_astc_frame_done puts them there once the submission is done). None where no level's are
   kept, or the ring has no room for them: the next encode of those blocks searches again */
static void choices_out(VkCommandBuffer cb, const ChoiceAt* at, u32 levels, const u64* count, u64 blocks) {
    int any = 0;
    for (u32 k = 0; at && k < levels; k++) any |= at[k].key != NULL;
    if (!any) return;
    VkBuffer back;
    u64 off;
    DevMem mem;
    u8* p = vk_stage_back(blocks * 4, &back, &off, &mem);
    if (!p) return;
    choice_barrier(cb, 2);
    const VkBufferCopy c = {0, off, blocks * 4};
    rec_CmdCopyBuffer(cb, bc7_choice_buf(), back, 1, &c);
    VkBufferMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
                                .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                                .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                                .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .buffer = back,
                                .offset = off,
                                .size = blocks * 4};
    VkDependencyInfo d = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &b};
    astc_barrier(cb, &d);
    for (u32 k = 0; k < levels; p += count[k] * 4, off += count[k] * 4, k++) {
        const int slot = at[k].key ? choice_slot() : -1;
        if (slot < 0) continue;
        g_astc.choice_reads[slot] =
            (ChoiceRead){{at[k].key[0], at[k].key[1]}, at[k].n, at[k].first, count[k], p, mem, off, vk_submit_number()};
    }
}

/* A strip's ASTC blocks straight into BC7 blocks by astc_bc7.comp in the encoder's build `build`, an invocation a
   BC7 block: nx x n ASTC blocks a slice of nz slices, w x height texels a slice (16384 a side at most: the shader's
   division by the footprint), footprint bw x bh, from block in_base of set's input (bc7_buffers) into the encoder's
   scratch buffer from its start, which a copy reads after. The strip starts on a row of 4x4 blocks. With levels > 1
   it is that many whole levels of a texture, the first as above, each after it half as wide and high (and deep, a
   volume's, where deep) with its ASTC blocks after the one before's in the input and its BC7 blocks after the one
   before's in the scratch buffer: one encode in place of one a level, each with its fills, copies and barriers. at:
   NULL, or each level's choices (choices_in).

   The full and the fast build take two dispatches (astc_bc7.glsl): the first over the strip's blocks, which writes
   the ones mode 6 holds and lists the others in the work list, and the second, as many workgroups as the first left
   there, which gives each listed block the whole search. A GPU's invocations run abreast at the pace of the slowest,
   so one hard block in a group held up the mode 6 ones beside it: on a GeForce GT 1030 a 2040x2040 level of one
   game's 8x8 blocks, 18% of them hard, took 392 ms in one pass */
static void bc7_transcode(VkCommandBuffer cb, VkDescriptorSet set, u32 build, u32 w, u32 height, u32 nx, u32 n, u32 nz,
                          u32 levels, int deep, u32 bw, u32 bh, u32 srgb, u32 in_base, int tag, const ChoiceAt* at) {
    const u32 cx = (w + 3) / 4, cy = (height + 3) / 4;
    u64 count[VK_TEX_MAX_LEVELS];
    const u64 blocks = bc7_level_counts(w, height, nz, levels, deep, count);
    /* one strip's encode, named by the ASTC footprint, its slices and levels, valued in bytes of BC7 (16 a 4x4 block):
       the CPU's cost of recording it */
    SNX_ZONE_TV(z_bc7, "vk mem astc bc7", blocks * 16, "%ux%u, %u slices, %u levels", bw, bh, nz, levels);
    const AstcBc7Params p = bc7_params(w, height, nx, n, nz, levels, deep, bw, bh, srgb, in_base);
    const int two = bc7_passes(build) == 2, pair = bc7_time_begin(cb, build, blocks * 16, at != NULL);
    if (two) { /* no block listed, and 0 x 1 x 1 workgroups for the second pass, which the first raises */
        work_barrier(cb, 0);
        /* each word written once: fills without a barrier between them may land in any order */
        rec_CmdFillBuffer(cb, bc7_work_buf(), 0, 4, 0);
        rec_CmdFillBuffer(cb, bc7_work_buf(), 4, 8, 1);
        rec_CmdFillBuffer(cb, bc7_work_buf(), 12, BC7_WORK_HEAD - 12, 0);
        work_barrier(cb, 1);
    }
    const u64 known = choices_in(cb, at, levels, count, blocks);
    scratch_barrier(cb, bc7_scratch_buf(), USE_COPY, 0, USE_WRITE);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, bc7_pipe(build, 0));
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_astc.bc7_layout, 0, 1, &set, 0, NULL);
    rec_CmdPushConstants(cb, g_astc.bc7_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
    vk_ck(cb, VK_CK_BC7, cx, cy, nz, bw << 8 | bh);
    vk_gpuprof_tag(tag);
    rec_CmdDispatch(cb, (u32)((blocks + 63) / 64), 1, 1); /* an invocation a block of the strip (astc_bc7.glsl) */
    if (two) {
        work_barrier(cb, 2);
        scratch_barrier(cb, bc7_scratch_buf(), USE_WRITE, 0, USE_WRITE); /* each pass writes its own blocks */
        rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, bc7_pipe(build, 1));
        vk_gpuprof_tag(tag);
        rec_CmdDispatchIndirect(cb, bc7_work_buf(), 0);
    }
    bc7_time_end(cb, pair, blocks * 16, blocks, known);
    choices_out(cb, at, levels, count, blocks);
    g_astc.bc7_dispatches++;
    scratch_barrier(cb, bc7_scratch_buf(), USE_WRITE, 0, USE_COPY);
}

/* A strip's ASTC blocks straight into BC1, BC4 or BC5 blocks (kind 1, 4 or 5) by astc_bcn.comp, an invocation a 4x4
   block (an ASTC block, for a footprint of whole 4x4 blocks), as bc7_transcode lays them out, from block in_base of
   set's input into the BC7 encoder's scratch buffer from its start: one pass, as the encoders have no search to
   split */
static void bcn_transcode(VkCommandBuffer cb, VkDescriptorSet set, u32 kind, u32 w, u32 height, u32 nx, u32 n, u32 nz,
                          u32 bw, u32 bh, u32 srgb, u32 in_base) {
    const u32 cx = (w + 3) / 4, cy = (height + 3) / 4;
    /* the BC1, BC4 or BC5 build of the same footprint and slices, valued in bytes of the result: 8 a 4x4 BC1 or BC4
       block, 16 a BC5 block */
    SNX_ZONE_TV(z_bcn, "vk mem astc bcn", (u64)cx * cy * nz * (kind == 5 ? 16u : 8u), "%ux%u, %u slices", bw, bh,
                nz);
    const AstcBc7Params p = bc7_params(w, height, nx, n, nz, 1, 0, bw, bh, srgb, in_base);
    scratch_barrier(cb, bc7_scratch_buf(), USE_COPY, 0, USE_WRITE);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, bcn_pipe(kind));
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_astc.bc7_layout, 0, 1, &set, 0, NULL);
    rec_CmdPushConstants(cb, g_astc.bc7_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
    vk_ck(cb, VK_CK_BC7, cx, cy, nz, bw << 8 | bh);
    vk_gpuprof_tag(VK_PROF_BC7);
    /* a footprint of whole 4x4 blocks: an invocation an ASTC block, which makes the blocks inside it (astc_bcn.glsl) */
    if ((bw | bh) % 4 == 0)
        rec_CmdDispatch(cb, (nx + 63) / 64, n, nz);
    else
        rec_CmdDispatch(cb, (cx + 63) / 64, cy, nz);
    scratch_barrier(cb, bc7_scratch_buf(), USE_WRITE, 0, USE_COPY);
}

/* The texels decoded (or made BC7) in the submission recording now, g_split_sub. A submission is one job of the
   kernel's GPU scheduler, which takes the GPU for hung and resets it when a job runs past its timeout (amdgpu's is 2
   seconds). One game's first 3D frame uploads two 1365x1365 ASTC arrays of 90 layers each as BC7: with their smaller
   levels 110 strips, whose encodes took a Radeon 890M 92 ms each, 10 seconds in all. In one submission the GPU's ring
   was reset and the device lost. A strip that would take a submission past ASTC_SUBMIT_TEXELS goes in the next one
   (vk_submit_split). A strip has 4 Mi texels at most (g_astc.cap's RGBA8). 1 when it submitted: the strip's
   commands then go in the new command buffer (vk_cmd), as rows gives one only after a submission of its own. The
   image keeps the layout its caller made, whose barrier orders the copies of the later submissions too */
#define ASTC_SUBMIT_TEXELS (4ull << 20)
static u64 g_split_sub, g_split_texels;
static int split_before(u64 texels) {
    int split = 0;
    if (g_split_sub != vk_submit_number()) { /* submitted since: that submission's texels are the GPU's */
        g_split_sub = vk_submit_number();
        g_split_texels = 0;
    }
    if (g_split_texels && g_split_texels + texels > ASTC_SUBMIT_TEXELS) {
        LOG_LIMIT(1, "vulkan: ASTC uploads of more than %llu Mi texels go to the GPU in several submissions\n",
                  (unsigned long long)(ASTC_SUBMIT_TEXELS >> 20));
        vk_submit_split();
        g_split_sub = vk_submit_number();
        g_split_texels = 0;
        split = 1;
    }
    g_split_texels += texels;
    return split;
}

/* ---- Very large levels: the quick build now, the fast build in the background

   A level held as BC7 at load (astc_textures's BC7 at load) of astc_quick_mtexels
   megatexels or more, all its layers or slices counted, takes the encoder's quick build (mode 6 from one line) in the
   frame that needs it, and its fast build is made in the background: into the BC7 cache,
   so that the next upload of the same blocks (a later run's, or this run's after an eviction) copies them with no
   encode, and into the texture as it comes, while the texture holds that upload. One game's first 3D frame uploads two
   1365x1365 ASTC 4x4 arrays of 90 layers, 168 MB of BC7 blocks each in their first level. The fast build took a Radeon
   890M 10.1 seconds of that frame, as vk_bc7_build counts one layer (1.9 megatexels, under VK_BC7_MODE6_TEXELS), and
   being past VK_BC7_CAPTURE_BYTES they never reached the cache, so every run took them again. The quick build takes
   0.46 seconds of the GPU for them (mode 6 alone took 1.1), and the next run copies the pieces in 56 ms when they are
   in the system's page cache; from a slow disk it encodes quickly again and loads them after the frame (BG_HIT_NS).

   The background works from a copy of the level's ASTC blocks as the decoder read them (the snapshot, copied on the
   GPU strip by strip beside the quick encode into host memory), never from guest memory again: the key names those
   bytes, and the texture may change, move or be evicted before the encode ends without changing what is stored under
   it. The level goes into the cache in pieces (Bc7Pieces) of at most BC7_PIECE_BYTES, each a record under a key of
   its own, so the file takes a level of any size, and a run that ends before the last piece leaves the others to the
   next, whose background encodes only the rest. An upload finds the better level when every piece is there, and
   copies them; with any piece missing, or the reads too slow, it encodes the level quickly again, and the pieces
   there load into it after the presents.

   The GPU encodes it (astc_background 1, the default; 0 leaves the quick build), a piece after each present in a
   submission of its own (vk_astc_background), the next one once it is done: on the 890M the two arrays took 13 seconds
   of its time over 133 seconds of play, 2 to 10 ms a frame where the GPU idled 30, and the frame rate stayed within
   the runs' own spread (docs/layers/gpu/astc.md). All of it is the GPU thread's, as bc7_cache.c is */
#define BC7_PIECE_BYTES  (256u << 10)
/* the snapshots of the levels in the background at once */
#define BG_SNAPSHOTS_MAX (1ull << 30)
/* A hit reads the level's pieces on the GPU thread, which the frame waits for: 21 ms for a 168 MB level in the page
   cache, 4.2 s from a disk that gave 40 MB/s (an NVMe drive in a USB enclosure at USB 2 speed). Past this, for all the
   frame's hits, a level is encoded quickly instead, and its pieces load into the texture after the presents that follow, BG_LOAD_NS of reads
   after each (at least a piece): 6.5 ms a piece from that disk, 0.1 from memory. Where every hit stalls, a run after
   a reboot would have stalled longer than the first run did */
#define BG_HIT_NS        (100 * 1000000ull)
#define BG_LOAD_NS       (2 * 1000000ull)

/* A level's pieces: whole slices (or layers), as many as BC7_PIECE_BYTES hold, or bands of block rows of one slice
   where a slice is more. The level's size and footprint alone say what they are, so a later run's keys are the same.
   A band's rows are a multiple of the BC7 rows that start on a row of ASTC blocks too (bh 4: 1, 5: 5, 6: 3, 8: 2) */
typedef struct {
    u32 cx, cy, depth; /* BC7 blocks across and down a slice, and its slices */
    u32 slices;        /* a piece's slices: 1 for bands */
    u32 rows;          /* a piece's BC7 block rows: cy for whole slices */
    u32 bands;         /* pieces a slice: 1 for whole slices */
    u32 n;
} Bc7Pieces;
static void pieces_of(u32 w, u32 h, u32 depth, u32 bh, Bc7Pieces* p) {
    p->cx = (w + 3) / 4;
    p->cy = (h + 3) / 4;
    p->depth = depth;
    const u64 slice = (u64)p->cx * p->cy * 16;
    if (slice <= BC7_PIECE_BYTES) {
        p->slices = (u32)(BC7_PIECE_BYTES / slice) < depth ? (u32)(BC7_PIECE_BYTES / slice) : depth;
        p->rows = p->cy;
        p->bands = 1;
        p->n = (depth + p->slices - 1) / p->slices;
        return;
    }
    const u32 step = bh / (bh % 4 == 0 ? 4 : bh % 2 == 0 ? 2 : 1);
    u32 rows = (u32)(BC7_PIECE_BYTES / ((u64)p->cx * 16));
    rows -= rows % step;
    p->slices = 1;
    p->rows = rows ? rows : step;
    p->bands = (p->cy + p->rows - 1) / p->rows;
    p->n = depth * p->bands;
}
/* piece i: BC7 block rows r to r + nr of slices z to z + nz, and its key, the level's with where it lies. Its blocks
   are one range of the level's, from ((z * cy + r) * cx) * 16 */
typedef struct {
    u32 z, nz, r, nr;
    u64 bytes;
    u64 key[2];
} Bc7Piece;
static void piece_at(const Bc7Pieces* p, const u64 level[2], u32 i, Bc7Piece* q) {
    q->z = i / p->bands * p->slices;
    q->nz = p->depth - q->z < p->slices ? p->depth - q->z : p->slices;
    q->r = i % p->bands * p->rows;
    q->nr = p->cy - q->r < p->rows ? p->cy - q->r : p->rows;
    q->bytes = (u64)p->cx * q->nr * q->nz * 16;
    const u64 words[5] = {level[0], level[1], i | (u64)BC7_PIECE_BYTES << 32, q->z | (u64)q->nz << 32,
                          q->r | (u64)q->nr << 32};
    vk_hash128(words, sizeof words, q->key);
}

/* a level in the background: its snapshot (the ASTC blocks, rows of nx a slice, ny rows a slice, slice after slice),
   whole once ready_sub is done, and its pieces' states */
/* a piece: to encode, being encoded, in the cache to load into the texture (after presents, vk_astc_background), done,
   or read on the recording thread until read_sub is done (bg_read_done) */
enum { BG_TODO, BG_TAKEN, BG_DONE, BG_LOAD, BG_READ };
typedef struct {
    u64 key[2]; /* the level's, its fast build's */
    u32 w, h, depth, bw, bh, srgb, nx, ny;
    Bc7Pieces p;
    u8* state; /* each piece's BG_* */
    u32 next;  /* no piece before it is BG_TODO */
    u32 left;  /* pieces not BG_DONE */
    u64 ready_sub;
    int ready;
    u32 reading;  /* pieces BG_READ */
    u64 read_sub; /* the submission after their reads */
    VkBuffer snap;
    DevMem snap_mem;
    u64 snap_bytes;
    u64 t0;          /* when it was made */
    u32 by_gpu, had; /* pieces the GPU encoded, and those the cache held already */
    /* the texture whose upload made it, while its image holds what that upload wrote there (vk_astc_forget): each
       piece goes into it too, at level, from layer (as_layers: the slices are its layers), so this run shows the
       better blocks as they come */
    Surf* surf;
    u32 level, layer;
    int as_layers;
} Bc7Job;
static struct {
    Bc7Job** jobs;
    u32 njobs, cap;
    u64 snap_bytes;
    u64 slice_sub; /* the GPU's piece in flight: its submission (0: none), its job and piece */
    Bc7Job* slice_job;
    u32 slice_piece;
    u64 quick, made, finished, hits, stored, gpu_pieces, loaded;
    u32 loaded_now; /* pieces bg_load read after this present */
} g_bg;
u64 g_vk_astc_hit_ns = BG_HIT_NS;

/* a ready job's piece that nobody encodes yet, taken: 0 when there is none */
static int bg_take(Bc7Job** job, u32* piece) {
    for (u32 k = 0; k < g_bg.njobs; k++) {
        Bc7Job* j = g_bg.jobs[k];
        if (!j->ready) continue;
        while (j->next < j->p.n && j->state[j->next] == BG_DONE) j->next++;
        for (u32 i = j->next; i < j->p.n; i++)
            if (j->state[i] == BG_TODO) {
                j->state[i] = BG_TAKEN;
                *job = j;
                *piece = i;
                return 1;
            }
    }
    return 0;
}

/* the copy of piece q of a level (cx blocks across, h texels high) from off in a buffer into the image, at level, from
   layer: the slices are its layers (as_layers) or its 3D slices */
static VkBufferImageCopy piece_copy(const Bc7Pieces* p, const Bc7Piece* q, u64 off, u32 w, u32 h, u32 level, u32 layer,
                                    int as_layers) {
    return (VkBufferImageCopy){
        .bufferOffset = off,
        .bufferRowLength = p->cx * 4,
        .bufferImageHeight = q->nr * 4,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, as_layers ? layer + q->z : layer, as_layers ? q->nz : 1},
        .imageOffset = {0, (i32)(q->r * 4), as_layers ? 0 : (i32)q->z},
        .imageExtent = {w, h - q->r * 4 < q->nr * 4 ? h - q->r * 4 : q->nr * 4, as_layers ? 1 : q->nz}};
}
/* piece q of j's level, its blocks at off in buf, into the texture the level is in while it holds what j's upload
   wrote: not after another upload into it (vk_astc_forget), nor once render targets were copied in (tex_take_drawn) */
static void bg_to_image(VkCommandBuffer cb, const Bc7Job* j, const Bc7Piece* q, VkBuffer buf, u64 off) {
    Surf* t = j->surf;
    if (!t || t->took_drawn) return;
    vk_surf_use(cb, t, VK_LAYOUT(TRANSFER_DST_OPTIMAL), VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const VkBufferImageCopy copy = piece_copy(&j->p, q, off, j->w, j->h, j->level, j->layer, j->as_layers);
    rec_CmdCopyBufferToImage(cb, buf, t->img, VK_LAYOUT(TRANSFER_DST_OPTIMAL), 1, &copy);
}
void vk_astc_forget(const Surf* t, u32 level) {
    for (u32 k = 0; k < g_bg.njobs; k++)
        if (g_bg.jobs[k]->surf == t && (level == ~0u || g_bg.jobs[k]->level == level)) g_bg.jobs[k]->surf = NULL;
}

/* j's snapshot freed once the GPU's copies into it are done (it is in host memory, but GPU memory on some devices),
   and j with it */
static void bg_job_free(Bc7Job* j) {
    if (j->snap) {
        vk_defer_buffer(j->snap, j->snap_mem);
        g_bg.snap_bytes -= j->snap_bytes;
    }
    free(j->state);
    free(j);
}

/* a level's job for the background, its snapshot to fill (the caller copies its strips' blocks into it), or none when
   the cache holds every piece: NULL when astc_background is 0, the level is on its way already, or the snapshot finds
   no room. The pieces the cache holds (a run before ended first, or the hit ran past g_vk_astc_hit_ns) load from it */
static Bc7Job* bg_job_new(const u64 key[2], u32 w, u32 h, u32 depth, u32 bw, u32 bh, u32 srgb, Surf* t, u32 level,
                          u32 layer, int as_layers) {
    for (u32 k = 0; k < g_bg.njobs; k++)
        if (g_bg.jobs[k]->key[0] == key[0] && g_bg.jobs[k]->key[1] == key[1]) {
            /* uploaded again quickly (an eviction): the pieces still to come go into this image */
            Bc7Job* j = g_bg.jobs[k];
            j->surf = t;
            j->level = level;
            j->layer = layer;
            j->as_layers = as_layers;
            return NULL;
        }
    if (!g_settings.astc_background) return NULL;
    const u32 nx = (w + bw - 1) / bw, ny = (h + bh - 1) / bh;
    const u64 bytes = (u64)nx * ny * depth * 16;
    Bc7Pieces p;
    u32 have = 0;
    pieces_of(w, h, depth, bh, &p);
    for (u32 i = 0; i < p.n; i++) {
        Bc7Piece q;
        piece_at(&p, key, i, &q);
        have += vk_bc7_cache_find(q.key) == q.bytes;
    }
    if (have < p.n && (bytes > g_vk.alloc_cap || g_bg.snap_bytes + bytes > BG_SNAPSHOTS_MAX)) {
        LOG_LIMIT(4,
                  "vulkan: a %ux%ux%u ASTC level stays in the quick BC7 build: no room to keep its %llu MB of "
                  "blocks for the background encode\n",
                  w, h, depth, (unsigned long long)(bytes >> 20));
        return NULL;
    }
    Bc7Job* j = calloc(1, sizeof *j);
    if (!j) return NULL;
    *j = (Bc7Job){{key[0], key[1]}, w, h, depth, bw, bh, srgb, nx, ny};
    j->surf = t;
    j->level = level;
    j->layer = layer;
    j->as_layers = as_layers;
    j->p = p;
    j->state = calloc(j->p.n, 1);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                             .size = bytes,
                             .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                             .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    DevMemWant ai = {.at = DM_HOST}; /* only the GPU reads it */
    DevMemInfo info;
    if (!j->state || (have < p.n && !VK_OK(vk_buffer_create(&bi, &ai, &j->snap, &j->snap_mem, &info)))) {
        LOG_LIMIT(4, "vulkan: no memory to keep a %ux%ux%u ASTC level's blocks for the background encode\n", w, h,
                  depth);
        free(j->state);
        free(j);
        return NULL;
    }
    if (j->snap) {
        vk_mem_track(j->snap_mem, VK_OWN_ENCODER);
        j->snap_bytes = bytes;
        g_bg.snap_bytes += bytes;
    }
    j->left = j->p.n;
    for (u32 i = 0; i < j->p.n; i++) {
        Bc7Piece q;
        piece_at(&j->p, key, i, &q);
        if (vk_bc7_cache_find(q.key) == q.bytes) {
            j->state[i] = BG_LOAD;
            j->had++;
        }
    }
    j->t0 = plat_ns();
    return j;
}
/* j in the background once its snapshot's copies (and the quick strips), recorded up to now, are done */
static void bg_job_add(Bc7Job* j, VkCommandBuffer cb) {
    if (j->snap) {
        VkBufferMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
                                    .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                                    .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                    .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                                    .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
                                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                    .buffer = j->snap,
                                    .size = VK_WHOLE_SIZE};
        VkDependencyInfo d = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &b};
        astc_barrier(cb, &d);
    }
    j->ready_sub = vk_submit_number();
    if (g_bg.njobs == g_bg.cap) {
        u32 cap = g_bg.cap ? g_bg.cap * 2 : 8;
        Bc7Job** grown = realloc(g_bg.jobs, cap * sizeof *grown);
        if (!grown) {
            bg_job_free(j);
            return;
        }
        g_bg.jobs = grown;
        g_bg.cap = cap;
    }
    g_bg.jobs[g_bg.njobs++] = j;
    g_bg.made++;
    u64 ns, timed;
    const u64 size = vk_astc_quick_texels(&ns, &timed);
    LOG_LIMIT(
        16,
        "vulkan: a %ux%ux%u ASTC level of %llu megatexels is in the quick BC7 build for now (very large from %.1f "
        "megatexels, %s); its fast build comes in the background on the GPU: %u pieces of %u to make, %u to load "
        "from the BC7 cache\n",
        j->w, j->h, j->depth, (unsigned long long)(((u64)j->w * j->h * j->depth) >> 20), (double)size / (1 << 20),
        quick_measured() ? "by the encoder's time here" : "astc_quick_mtexels as set", j->left - j->had, j->p.n,
        j->had);
}

/* The GPU's piece: the snapshot's rows of it copied into the frame's device memory, made BC7 blocks by the fast build
   and read back into the cache as an upload's blocks are (bc7_capture), in a submission of its own after the frame's
   (VK_SUB_BACKGROUND). The next waits until it is done, so the GPU has one piece of the background's at a time */
static void bg_gpu_piece(void) {
    Bc7Job* j;
    u32 i;
    if (!bg_take(&j, &i)) return;
    Bc7Piece q;
    piece_at(&j->p, j->key, i, &q);
    const VkPhysicalDeviceLimits* lim = &g_vk.props.limits;
    const u32 y = q.r * 4 / j->bh, height = j->h - q.r * 4 < q.nr * 4 ? j->h - q.r * 4 : q.nr * 4;
    const u32 n = (height + j->bh - 1) / j->bh;
    const u64 row_in = (u64)j->nx * 16, in_size = row_in * n * q.nz;
    const u64 align = lim->minStorageBufferOffsetAlignment < 16 ? 16 : lim->minStorageBufferOffsetAlignment;
    VkBuffer back, in;
    u64 in_at;
    VkDescriptorSet set = VK_NULL_HANDLE;
    int slot = bc7_capture(q.key, q.bytes, &back);
    if (slot >= 0 && vk_stage_device(in_size, align, &in, &in_at))
        set = bc7_buffers(in, in_at, in_size, q.bytes);
    if (!set) { /* the ring or the descriptors ran out this frame: again after the next present */
        j->state[i] = BG_TODO;
        return;
    }
    VkCommandBuffer cb = vk_cmd();
    VkBufferCopy from = {((u64)q.z * j->ny + y) * row_in, in_at, in_size};
    rec_CmdCopyBuffer(cb, j->snap, in, 1, &from);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                           .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT};
    VkDependencyInfo md = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    astc_barrier(cb, &md);
    bc7_transcode(cb, set, 1, j->w, height, j->nx, n, q.nz, 1, 0, j->bw, j->bh, j->srgb, 0, VK_PROF_BC7_BACKGROUND,
                  NULL);
    const VkBufferCopy to = {0, g_astc.captures[slot].off, q.bytes};
    rec_CmdCopyBuffer(cb, g_astc.bc7_scratch, back, 1, &to);
    bg_to_image(cb, j, &q, g_astc.bc7_scratch, 0);
    bc7_capture_done(cb, slot, back, q.key, q.bytes);
    g_bg.slice_sub = vk_submit_number();
    g_bg.slice_job = j;
    g_bg.slice_piece = i;
    j->by_gpu++;
    g_bg.gpu_pieces++;
    vk_submit_background();
}

/* a piece loaded from the cache (ok), or not: one that doesn't check out is encoded where the job has a snapshot, else
   its level keeps the quick blocks there for this run, and the next encodes it */
static void bg_loaded(Bc7Job* j, u32 i, int ok) {
    g_bg.loaded += ok;
    j->state[i] = ok || !j->snap ? BG_DONE : BG_TODO;
    j->left -= ok || !j->snap;
}
/* the pieces read on the recording thread, once the submission after their reads is done: loaded */
static void bg_read_done(Bc7Job* j) {
    if (!j->reading || g_bg_landed < j->read_sub) return;
    for (u32 i = 0; i < j->p.n; i++)
        if (j->state[i] == BG_READ) bg_loaded(j, i, 1);
    j->reading = 0;
}
/* pieces the cache holds, copied into the textures of their ready jobs, BG_LOAD_NS of the GPU thread's time at most
   (at least one piece) a frame: the blocks' own copy on the recording thread where the frame's commands go through it */
static void bg_load(void) {
    const u64 t0 = plat_ns();
    for (u32 k = 0; k < g_bg.njobs; k++) {
        Bc7Job* j = g_bg.jobs[k];
        for (u32 i = j->next; j->ready && i < j->p.n; i++) {
            if (j->state[i] != BG_LOAD) continue;
            if (plat_ns() - t0 >= BG_LOAD_NS && g_bg.loaded_now) return;
            Bc7Piece q;
            piece_at(&j->p, j->key, i, &q);
            if (vk_bc7_cache_find(q.key) != q.bytes) { /* out of the cache: nothing to copy, no barrier */
                g_bg.loaded_now++;
                bg_loaded(j, i, 0);
                continue;
            }
            VkCommandBuffer cb = vk_cmd();
            Surf* t = j->surf;
            /* into the texture while it holds what j's upload wrote (bg_to_image) */
            const int into = t && !t->took_drawn;
            if (into)
                vk_surf_use(cb, t, VK_LAYOUT(TRANSFER_DST_OPTIMAL), VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                            VK_ACCESS_2_TRANSFER_WRITE_BIT);
            const int r = stage_cached(cb, q.key, q.bytes, into ? t->img : VK_NULL_HANDLE,
                                       piece_copy(&j->p, &q, 0, j->w, j->h, j->level, j->layer, j->as_layers));
            if (r == CACHED_NO_ROOM) return; /* staging ran out this frame */
            g_bg.loaded_now++;
            if (r == CACHED_QUEUED) {
                j->state[i] = BG_READ;
                j->reading++;
                j->read_sub = vk_submit_number();
            } else
                bg_loaded(j, i, r == CACHED_DONE);
        }
    }
}

void vk_astc_background(void) {
    if (!g_bg.njobs) return;
    g_bg.loaded_now = 0;
    const int on = g_settings.astc_background;
    if (g_bg.slice_sub && g_bg_landed >= g_bg.slice_sub) { /* the GPU's piece, which its landing stored */
        Bc7Job* j = g_bg.slice_job;
        Bc7Piece q;
        piece_at(&j->p, j->key, g_bg.slice_piece, &q);
        const int stored = vk_bc7_cache_find(q.key) == q.bytes;
        g_bg.stored += stored;
        j->state[g_bg.slice_piece] = stored ? BG_DONE : BG_TODO;
        j->left -= stored;
        g_bg.slice_sub = 0;
        g_bg.slice_job = NULL;
    }
    for (u32 k = 0; k < g_bg.njobs;) {
        Bc7Job* j = g_bg.jobs[k];
        if (!j->ready && g_bg_landed >= j->ready_sub) j->ready = 1;
        bg_read_done(j);
        const int end = (!j->left || !on) && g_bg.slice_job != j;
        if (end) g_bg.jobs[k] = g_bg.jobs[--g_bg.njobs];
        if (!end) {
            k++;
            continue;
        }
        if (!j->left) {
            g_bg.finished++;
            LOG("vulkan: the fast build of a %ux%ux%u ASTC level is in the BC7 cache: %u pieces (%llu MB) in %.1f s, "
                "%u on the GPU, %u there already\n",
                j->w, j->h, j->depth, j->p.n, (unsigned long long)(((u64)j->p.cx * j->p.cy * j->depth * 16) >> 20),
                (double)(plat_ns() - j->t0) / 1e9, j->by_gpu, j->had);
        }
        bg_job_free(j);
    }
    bg_load();
    if (on && !g_bg.slice_sub) bg_gpu_piece();
}

void vk_astc_background_drain(void) {
    while (g_bg.njobs) {
        int copying = 0;
        for (u32 k = 0; k < g_bg.njobs; k++) copying |= !g_bg.jobs[k]->ready || g_bg.jobs[k]->reading;
        if (copying || g_bg.slice_sub) vk_finish(); /* lands the snapshots' copies, or the GPU's piece */
        vk_astc_background();
    }
}

void vk_astc_background_stats(VkAstcBackground* s) {
    *s = (VkAstcBackground){g_bg.quick, g_bg.made,  g_bg.finished,   g_bg.njobs,
                            g_bg.hits,  g_bg.stored, g_bg.gpu_pieces, g_bg.loaded};
}

/* a very large level's pieces from the cache, staged and copied into the image: 0 when one is missing, or the frame's
   hits have taken the GPU thread g_vk_astc_hit_ns (BG_HIT_NS) already: then the level is encoded quickly, over whatever
   was copied. The frame's levels share the time */
static u64 g_hit_frame = ~0ull, g_hit_ns;
static int pieces_from_cache(VkCommandBuffer cb, Surf* t, const u64 key[2], u32 w, u32 h, u32 depth, u32 bh, u32 level,
                             u32 layer, int as_layers) {
    Bc7Pieces p;
    pieces_of(w, h, depth, bh, &p);
    for (u32 i = 0; i < p.n; i++) {
        Bc7Piece q;
        piece_at(&p, key, i, &q);
        if (vk_bc7_cache_find(q.key) != q.bytes) return 0;
    }
    if (g_hit_frame != vk_frame_id()) {
        g_hit_frame = vk_frame_id();
        g_hit_ns = 0;
    }
    const u64 t0 = plat_ns() - g_hit_ns;
    for (u32 i = 0; i < p.n; i++) {
        Bc7Piece q;
        piece_at(&p, key, i, &q);
        g_hit_ns = plat_ns() - t0;
        if (g_hit_ns >= g_vk_astc_hit_ns) { /* encoded quickly, and loaded after the presents */
            LOG_LIMIT(4,
                      "vulkan: a %ux%ux%u ASTC level's pieces took the frame %llu ms from the BC7 cache (%llu at "
                      "most): it is encoded quickly and they load over the next frames\n",
                      w, h, depth, (unsigned long long)(g_hit_ns / 1000000),
                      (unsigned long long)(g_vk_astc_hit_ns / 1000000));
            return 0;
        }
        const int r = stage_cached(cb, q.key, q.bytes, t->img, piece_copy(&p, &q, 0, w, h, level, layer, as_layers));
        if (r <= CACHED_NONE) return 0;
    }
    g_hit_ns = plat_ns() - t0;
    return 1;
}

/* ---- The ASTC stream (vk.h): new ASTC textures decoded and encoded on the compute queue

   An upload paced by the graphics queue waits for all of the work before it there, the frames' draws too: in one
   game's load phases 14 ms of the GPU thread's time for each million blocks encoded (1.6 to 2.2 s of a 75 s run). On a
   queue of their own the encodes run beside the draws, and the pace waits for them alone: 3 ms for each million. A buffer the stream shares
   with the graphics queue (staging, the readback ring, the texture's image and the blocks it keeps) is CONCURRENT
   (vk_both_queues), each used by one queue at a time: the stream's work comes before the graphics submission that waits
   for it, and the stream takes no texture the graphics queue has used */
static int stream_buffer(u64 size, VkBufferUsageFlags usage, VkBuffer* buf, DevMem* mem) {
    const VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                   .size = size,
                                   .usage = usage,
                                   .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    DevMemWant ai = {.at = DM_DEVICE};
    if (!VK_OK(vk_buffer_create(&bi, &ai, buf, mem, NULL))) {
        *buf = VK_NULL_HANDLE;
        return 0;
    }
    vk_mem_track(*mem, VK_OWN_ENCODER);
    return 1;
}
static int stream_ready(void) {
    if (g_stream.state) return g_stream.state > 0;
    g_stream.state = -1;
    if (!g_settings.astc_compute_queue || !g_vk.compute || g_vk.compute == g_vk.gfx) return 0;
    astc_init();
    bc7_init();
    const VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                         .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                         .queueFamilyIndex = g_vk.compute_family};
    if (!VK_OK(vkCreateCommandPool(g_vk.dev, &pci, NULL, &g_stream.pool))) return 0;
    const VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                            .commandPool = g_stream.pool,
                                            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                            .commandBufferCount = STREAM_CBS};
    VkSemaphoreTypeCreateInfo st = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                    .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
    const VkSemaphoreCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &st};
    if (!VK_OK(vkAllocateCommandBuffers(g_vk.dev, &ai, g_stream.cbs)) ||
        !VK_OK(vkCreateSemaphore(g_vk.dev, &sci, NULL, &g_vk_astc_sem)))
        return 0;
    /* as the graphics queue's: the scratch a strip's RGBA8 texels, the BC7 scratch its blocks, the work list a word a
       block, and the block linear moves' output a strip's ASTC blocks, which take no more bytes than its texels */
    const VkBufferUsageFlags copies = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (!stream_buffer(g_astc.cap, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | copies, &g_stream.scratch, &g_stream.mem) ||
        !stream_buffer(g_astc.cap, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | copies, &g_stream.bc7_scratch,
                       &g_stream.bc7_mem) ||
        !stream_buffer(BC7_WORK_HEAD + g_astc.cap / 4,
                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                           VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                       &g_stream.bc7_work, &g_stream.work_mem) ||
        !stream_buffer(g_astc.cap / 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | copies, &g_stream.bc7_choice,
                       &g_stream.choice_mem) ||
        !stream_buffer(g_astc.cap, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | copies, &g_stream.bl, &g_stream.bl_mem)) {
        LOG("vulkan: no memory for the ASTC stream's buffers: ASTC textures load on the graphics queue\n");
        return 0;
    }
    g_stream.state = 1;
    LOG("vulkan: new ASTC textures load on the compute queue (family %u), beside the graphics queue's work "
        "(astc_compute_queue=1)\n",
        g_vk.compute_family);
    return 1;
}
int vk_astc_stream_fits(const Surf* t) {
    /* nor an image in pieces (no mem: memory.c), whose binds the graphics queue's submissions wait for */
    if (t->f.conv != VKC_ASTC || t->sparse || t->bricks || t->msaa || !t->mem ||
        t->layout != VK_IMAGE_LAYOUT_UNDEFINED || g_settings.astc_dump[0])
        return 0;
    /* a very large level held as BC7 takes the quick build, and the background works on it from the graphics queue */
    const int bc7 = t->f.vk == VK_FORMAT_BC7_UNORM_BLOCK || t->f.vk == VK_FORMAT_BC7_SRGB_BLOCK;
    const u64 slices = t->type == VK_IMAGE_VIEW_TYPE_3D ? t->depth3d : t->layers ? t->layers : 1;
    if (bc7 && quick_level((u64)t->w * t->h * slices)) return 0;
    return stream_ready();
}
int vk_astc_stream_on(VkCommandBuffer cb) { return cb && cb == g_stream.cb; }
VkCommandBuffer vk_astc_stream_cmd(void) {
    if (g_stream.cb) return g_stream.cb;
    if (!stream_ready()) fatal("vulkan: the ASTC stream's command buffer was asked for, and the stream is off");
    const u32 i = g_stream.next;
    if (g_stream.done_at[i]) vk_wait_semaphore(g_vk_astc_sem, g_stream.done_at[i]); /* its last batch is done */
    VK_OK(vkResetCommandBuffer(g_stream.cbs[i], 0));
    const VkCommandBufferBeginInfo b = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_OK(vkBeginCommandBuffer(g_stream.cbs[i], &b));
    g_stream.cb = g_stream.cbs[i];
    return g_stream.cb;
}
void vk_astc_stream_submit(void) {
    if (!g_stream.cb) return;
    VkCommandBuffer cb = g_stream.cb;
    g_stream.cb = VK_NULL_HANDLE;
    vk_stage_flush(); /* what the batch reads of staging, written by the host */
    VK_OK(vkEndCommandBuffer(cb));
    const u64 v = ++g_stream.val;
    const VkCommandBufferSubmitInfo c = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb};
    const VkSemaphoreSubmitInfo sig = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
                                       .semaphore = g_vk_astc_sem,
                                       .value = v,
                                       .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    const VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
                              .commandBufferInfoCount = 1,
                              .pCommandBufferInfos = &c,
                              .signalSemaphoreInfoCount = 1,
                              .pSignalSemaphoreInfos = &sig};
    vk_wait_foreground();
    vk_queue_lock(g_vk.compute);
    const VkResult r = vkQueueSubmit2(g_vk.compute, 1, &si, VK_NULL_HANDLE);
    vk_queue_unlock(g_vk.compute);
    if (r == VK_ERROR_DEVICE_LOST) {
        vk_ck_report();
        fatal_as(SNX_ERROR_GPU_LOST, "vulkan: the GPU device was lost (driver reset or crash)");
    }
    if (!VK_OK(r)) { /* never signaled by the GPU: the host signals it, so that the waits for it end */
        const VkSemaphoreSignalInfo s = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = g_vk_astc_sem, .value = v};
        VK_OK(vkSignalSemaphore(g_vk.dev, &s));
    }
    g_stream.done_at[g_stream.next] = v;
    g_stream.next = (g_stream.next + 1) % STREAM_CBS;
    g_stream.texels = 0;
    g_vk_astc_wait_value = v; /* the next graphics submission's wait (cmd.c's submit) */
}
VkBuffer vk_astc_stream_bl(u64 size, u64* cap_out) {
    *cap_out = g_astc.cap;
    return size <= g_astc.cap ? g_stream.bl : VK_NULL_HANDLE;
}
/* split_before's for the stream: a batch past ASTC_SUBMIT_TEXELS is submitted, and the strip goes in the next */
static VkCommandBuffer stream_split(VkCommandBuffer cb, u64 texels) {
    if (g_stream.texels && g_stream.texels + texels > ASTC_SUBMIT_TEXELS) {
        vk_astc_stream_submit();
        cb = vk_astc_stream_cmd();
    }
    g_stream.texels += texels;
    return cb;
}
/* the pace's for the stream: at each half of its limit's blocks, the batch is submitted, and the upload waits for the
   half before it, the stream's work alone. With the stream on, the graphics queue and the stream each take half of
   bc7_queued_limit (queued_limit), so the two queues together hold no more than it, which a small GPU needs */
static u64 queued_limit(void) { return g_stream.state > 0 ? bc7_queued_limit() / 2 : bc7_queued_limit(); }
static VkCommandBuffer stream_pace(VkCommandBuffer cb, u64 blocks) {
    g_stream.queued += blocks;
    if (g_stream.queued < queued_limit() / 2) return cb;
    g_stream.queued = 0;
    const u64 before = g_stream.paced;
    vk_astc_stream_submit();
    g_stream.paced = g_stream.val;
    if (before) vk_wait_semaphore(g_vk_astc_sem, before);
    return vk_astc_stream_cmd();
}

static void keep_strip(VkCommandBuffer cb, const Surf* t, u32 level, u32 bx, u32 by, u32 z, VkBuffer buf, u64 off,
                       u32 nx, u32 n, u32 nz);
/* vk_astc_upload's and vk_astc_upload_layers': depth counts the level's slices, or (layered) the layers from layer */
static int astc_upload_(VkCommandBuffer cb, Surf* t, u32 x, u32 y0, u32 w, u32 h, u32 depth, u32 level, u32 layer,
                        int layered, VkAstcRows rows, void* ctx, const u64* content) {
    vk_astc_forget(t, level); /* what this writes is not the background's to overwrite */
    astc_init();
    const int bc7 = t->f.vk == VK_FORMAT_BC7_UNORM_BLOCK || t->f.vk == VK_FORMAT_BC7_SRGB_BLOCK;
    /* BC1, BC4 or BC5 for a texture whose blocks hold no more (texture.c): 4x4 blocks as BC7's, 8 or 16 bytes */
    const u32 bcn = vk_astc_bcn(t->f.vk), bcn_bytes = bcn == 5 ? 16u : 8u;
    const int blocks4 = bc7 || bcn;
    if (bcn) bc7_init();
    if (bc7) {
        bc7_init();
        u64 done = 0;
        if (g_on_stream && g_stream.queued && VK_OK(vkGetSemaphoreCounterValue(g_vk.dev, g_vk_astc_sem, &done)) &&
            done >= g_stream.val)
            g_stream.queued = g_stream.paced = 0; /* the stream has done all of it */
        if (!g_on_stream && g_astc.bc7_queued.blocks && g_astc.bc7_queued.until <= vk_last_submit()) {
            u64 done = 0;
            if (VK_OK(vkGetSemaphoreCounterValue(g_vk.dev, vk_gfx_timeline(), &done)) &&
                done >= g_astc.bc7_queued.until)
                g_astc.bc7_queued.blocks = g_astc.bc7_queued.paced = 0; /* the GPU has done all of it */
        }
    }
    const VkPhysicalDeviceLimits* lim = &g_vk.props.limits;
    u32 bw = t->f.bw, bh = t->f.bh;
    /* the region's origin on its blocks, and on the 4x4 blocks' too: on multiples of lcm(bw, 4) and lcm(bh, 4) */
    const u32 mx = blocks4 ? bw * 4 / (bw % 4 ? bw % 2 ? 1 : 2 : 4) : bw;
    const u32 my = blocks4 ? bh * 4 / (bh % 4 ? bh % 2 ? 1 : 2 : 4) : bh;
    if (x % mx || y0 % my) {
        LOG_LIMIT(1,
                  "vulkan: a %ux%u region at (%u, %u) of a %ux%u ASTC texture held as %s is not decoded: a region "
                  "starts on multiples of (%u, %u)\n",
                  w, h, x, y0, bw, bh,
                  bc7   ? "BC7"
                  : bcn ? vk_astc_bcn_name(bcn)
                        : "RGBA8",
                  mx, my);
        return 0;
    }
    u32 nx = (w + bw - 1) / bw, ny = (h + bh - 1) / bh;
    u64 row_in = (u64)nx * 16, row_out = (u64)w * bh * 4;
    /* BC7: blocks a row, and the ASTC block rows a strip is a multiple of, so that each strip starts on a row of
       whole 4x4 blocks (bh of 5 is four of them, 6 two). A strip's blocks take no more bytes than its texels, but a
       whole slice smaller than a block can, so slices are counted by both */
    const u32 cx = (w + 3) / 4, unit = !blocks4 || bh % 4 == 0 ? 1 : bh % 2 == 0 ? 2 : 4;
    const u64 slice_blocks = (u64)cx * ((h + 3) / 4) * 16;
    /* the input is staging memory and a storage buffer range */
    u64 in_cap = lim->maxStorageBufferRange < g_vk.alloc_cap ? lim->maxStorageBufferRange : g_vk.alloc_cap;
    u32 slices = 1, nrows;
    if ((u64)w * h * 4 <= g_astc.cap && slice_blocks <= g_astc.cap && row_in * ny <= in_cap &&
        ny <= lim->maxComputeWorkGroupCount[1]) {
        /* whole slices */
        u64 by_out = g_astc.cap / ((u64)w * h * 4), by_in = in_cap / (row_in * ny);
        slices = (u32)(by_out < by_in ? by_out : by_in);
        if (blocks4 && g_astc.cap / slice_blocks < slices) slices = (u32)(g_astc.cap / slice_blocks);
        if (slices > lim->maxComputeWorkGroupCount[2]) slices = lim->maxComputeWorkGroupCount[2];
        if (slices > depth) slices = depth;
        nrows = ny;
    } else {
        u64 by_out = g_astc.cap / row_out, by_in = in_cap / row_in;
        nrows = (u32)(by_out < by_in ? by_out : by_in);
        if (nrows > lim->maxComputeWorkGroupCount[1]) nrows = lim->maxComputeWorkGroupCount[1];
        nrows -= nrows % unit;
    }
    /* a sparse texture's level above its mip tail: strips as high as the device's sparse blocks, and those without
       memory left out (gpu/vk/texture.c tex_bind), as the game maps a small part of such a texture */
    const VkSparseShape* sh = t->sparse ? vk_image_sparse_shape(t->img) : NULL;
    if (sh && level >= sh->tail_first) sh = NULL;
    /* a texture sparse for its levels alone (texture.c's shed): a level from its floor on is bound whole, and loads as
       any texture's does; one finer has no memory, and nothing to load */
    if (sh && t->shed) {
        if (level < t->lod_floor) return 1;
        sh = NULL;
    }
    if (sh) {
        u32 k = sh->gran.height / bh ? sh->gran.height / bh : 1;
        k = (k + unit - 1) / unit * unit;
        if (nrows > k) nrows = k;
        if (slices > sh->gran.depth) slices = sh->gran.depth;
    }
    if (bw < 4 || bw > 12 || bh < 4 || bh > 12 || !nrows || nx > lim->maxComputeWorkGroupCount[0] || w > 16384 ||
        h > 16384 || (blocks4 && (u64)nrows * bh / 4 + 1 > lim->maxComputeWorkGroupCount[1])) {
        LOG_LIMIT(1, "vulkan: a %ux%u ASTC texture exceeds the device's limits (left out)\n", w, h);
        return 0;
    }
    const int srgb = t->f.vk == VK_FORMAT_R8G8B8A8_SRGB || t->f.vk == VK_FORMAT_BC7_SRGB_BLOCK ||
                     t->f.vk == VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    const int is3d = t->type == VK_IMAGE_VIEW_TYPE_3D;
    VkPipeline pipe = blocks4 ? VK_NULL_HANDLE : astc_pipeline(bw, bh);
    if (bcn) g_astc.bcn_levels[bcn_slot(bcn)]++;
    u32 bc7_build = 0;
    /* the BC7 cache: a whole level's blocks from it, or the encode's copied into the readback ring as well as into the
       image, a strip at a time in its place in the level, for vk_astc_frame_done to put in it. A very large level's
       are its fast build's, in pieces, which the background makes from a snapshot of its blocks */
    int capture = -1;
    VkBuffer back = VK_NULL_HANDLE;
    u64 key[2] = {0, 0};
    int whole = 0; /* key is the whole level's, its blocks the encoder's full or fast build (live_put) */
    Bc7Job* job = NULL;
    /* the level from the cache, and its blocks still staged, but only to be kept: what the GPU reads their kind from
       (texture.c's kind_frame) */
    int keep_only = 0;
    int counted = 0; /* whether this upload has recorded a strip, for the per-frame plot */
    const u64 blocks = (u64)cx * ((h + 3) / 4) * depth * 16;
    if (bc7) {
        /* the encoder's build, by the level's size and not the region's (vk_bc7_build): the fast one from
           VK_BC7_FAST_TEXELS, mode 6 alone from VK_BC7_MODE6_TEXELS. A level loaded a piece at a time (a resident
           texture's bricks, its patches) then encodes each block as its whole upload does, where the full build chose
           other modes for some of them. A very large level, every layer of a 2D array counted (quick_level), takes
           the quick build, mode 6 from one line, and the fast build in the background; a sparse one keeps the rule
           of a layer's size, as only its mapped strips are decoded and none goes to the cache, so the quick blocks
           would stay */
        const u32 lw = t->w >> level ? t->w >> level : 1, lh = t->h >> level ? t->h >> level : 1;
        const u32 ld = t->type == VK_IMAGE_VIEW_TYPE_3D && t->depth3d >> level ? t->depth3d >> level : 1;
        /* not on the stream: vk_astc_stream_fits took no quick level, and a landing since can have moved the size */
        const int quick =
            !g_on_stream && (!t->sparse || t->shed) &&
            quick_level((u64)lw * lh * ld * (t->type == VK_IMAGE_VIEW_TYPE_3D || !t->layers ? 1 : t->layers));
        const u32 build = quick ? 3 : vk_bc7_build(lw, lh, ld);
        bc7_build = build;
        g_astc.bc7_levels++;
        if (content && !sh && !x && !y0 && w == lw && h == lh &&
            (layered ? !layer && depth == t->layers : depth == ld)) {
            /* a very large level's pieces are its fast build's */
            vk_bc7_level_key(content, w, h, layered ? 1 : depth, layered ? depth : 1, bw, bh, srgb, quick ? 1 : build,
                             key);
            whole = !quick;
            if (quick ? pieces_from_cache(cb, t, key, w, h, depth, bh, level, layer, layered)
                      /* the stream's hit on the graphics queue: the recording thread reads the file, as for any
                         upload's, where the stream's own buffer read it on this thread (2.3 s of a 73 s run in one
                         game), and a copy from another texture's image is the graphics queue's. It comes after the
                         stream's barrier on the image, which that queue's next submission waits for, and the stream
                         writes nothing of the level after it */
                      : bc7_from_cache(g_on_stream ? vk_cmd() : cb, t, t->img, key, blocks, w, h, depth, level, layer,
                                       layered)) {
                g_astc.bc7_hits += quick; /* bc7_from_cache counts its own */
                g_astc.bc7_bytes += blocks;
                g_astc.bc7_rgba8_bytes += (u64)w * h * depth * 4;
                g_bg.hits += quick;
                if (quick)
                    LOG_LIMIT(16, "vulkan: a %ux%ux%u ASTC level's fast build came from the BC7 cache, in pieces\n", w,
                              h, depth);
                if (!t->bc7.kept) return 1;
                keep_only = 1;
            } else if (!quick)
                capture = bc7_capture(key, blocks, &back);
            else
                job = bg_job_new(key, w, h, depth, bw, bh, (u32)srgb, t, level, layer, layered);
        }
        g_bg.quick += quick && !x && !y0;
    }
    /* astc_dump: a whole level's blocks, as the decoder reads them */
    u32 dump = ~0u;
    if (g_settings.astc_dump[0] && !x && !y0 && !sh && w == (t->w >> level ? t->w >> level : 1) &&
        h == (t->h >> level ? t->h >> level : 1))
        dump = dump_begin(w, h, depth, bw, bh, row_in * ny * depth);
    for (u32 z = 0; z < depth; z += slices) {
        u32 nz = depth - z < slices ? depth - z : slices;
        for (u32 y = 0; y < ny; y += nrows) {
            u32 n = ny - y < nrows ? ny - y : nrows;
            u32 height = h - y * bh < n * bh ? h - y * bh : n * bh;
            u64 size = row_in * n * nz, offset, texels = (u64)w * height * nz * 4;
            if (sh && !vk_image_sparse_bound(t->img, layer, level, y * bh, y * bh + height, z, z + nz, 0)) continue;
            if (keep_only)
                ;
            else if (g_on_stream)
                cb = stream_split(cb, (u64)w * height * nz);
            else if (split_before((u64)w * height * nz))
                cb = vk_cmd();
            VkBuffer input;
            const u32 cy = (height + 3) / 4;
            VkDescriptorSet set = VK_NULL_HANDLE;
            const int staged = rows(ctx, &cb, z, nz, y, n, &input, &offset);
            if (staged && !keep_only)
                set = blocks4 ? bc7_buffers(input, offset, size, (u64)cx * cy * nz * (bc7 ? 16u : bcn_bytes))
                              : two_buffers(input, offset, size, scratch_buf(), texels);
            if (!staged || (!keep_only && !set)) {
                LOG_LIMIT(1, "vulkan: out of staging memory for a %ux%u ASTC texture (left out)\n", w, h);
                if (job) bg_job_free(job);
                return 0;
            }
            dump_strip(cb, dump, input, offset, size, ((u64)z * ny + y) * row_in);
            /* the strip's blocks into their place in the snapshot: rows of a slice, or slices */
            if (job && job->snap) {
                const VkBufferCopy snap = {offset, ((u64)z * ny + y) * row_in, size};
                rec_CmdCopyBuffer(cb, input, job->snap, 1, &snap);
            }
            /* and into the blocks the texture keeps for its BC7 image, made between frames, or for the GPU's read of
               their kind (texture.c's kind_frame) */
            if (t->bc7.kept)
                keep_strip(cb, t, level, x / bw, y0 / bh + y,
                           layered ? layer + z
                           : is3d  ? z
                                   : layer,
                           input, offset, nx, n, nz);
            if (!counted) { /* one count for an upload that records a strip */
                g_astc.uploads++;
                counted = 1;
            }
            if (keep_only) continue;
            VkBuffer from = scratch_buf();
            u32 row_texels = 0, image_rows = 0;
            if (bc7) {
                /* the blocks straight into BC7 blocks (astc_bc7.comp), in rows of cx blocks */
                bc7_transcode(cb, set, bc7_build, w, height, nx, n, nz, 1, 0, bw, bh, (u32)srgb, 0, VK_PROF_BC7, NULL);
                if (capture >= 0) { /* strips start on whole rows of BC7 blocks, so each is one range of the level's */
                    const VkBufferCopy r = {
                        0, g_astc.captures[capture].off + ((u64)z * ((h + 3) / 4) + y * bh / 4) * cx * 16,
                        (u64)cx * cy * nz * 16};
                    rec_CmdCopyBuffer(cb, bc7_scratch_buf(), back, 1, &r);
                }
                from = bc7_scratch_buf();
                row_texels = cx * 4;
                image_rows = cy * 4;
                g_astc.bc7_bytes += (u64)cx * cy * nz * 16;
                g_astc.bc7_rgba8_bytes += texels;
            } else if (bcn) {
                bcn_transcode(cb, set, bcn, w, height, nx, n, nz, bw, bh, (u32)srgb, 0);
                from = bc7_scratch_buf();
                row_texels = cx * 4;
                image_rows = cy * 4;
                g_astc.bcn_bytes[bcn_slot(bcn)] += (u64)cx * cy * nz * bcn_bytes;
                g_astc.bcn_rgba8_bytes[bcn_slot(bcn)] += texels;
            } else {
                /* the plain decode, by the strip's footprint and slices, valued in the RGBA8 bytes it writes */
                SNX_ZONE_TV(z_dec, "vk mem astc rgba8", texels, "%ux%u, %u slices", bw, bh, nz);
                /* Submission makes the flushed host staging writes visible. Scratch
                   reuse also needs a WAR dependency on the preceding image copy,
                   including when that belongs to an earlier frame. */
                scratch_barrier(cb, scratch_buf(), 0, 1, USE_WRITE);
                rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
                rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_astc.layout, 0, 1, &set, 0, NULL);
                u32 shift = tile_shift(nx, n), tw = 1u << shift, th = 64u >> shift;
                AstcParams p = {w, height, nx, n, (u32)srgb, shift};
                rec_CmdPushConstants(cb, g_astc.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
                vk_ck(cb, VK_CK_ASTC, nx, n, nz, bw << 8 | bh);
                vk_gpuprof_tag(VK_PROF_ASTC);
                rec_CmdDispatch(cb, (nx + tw - 1) / tw, (n + th - 1) / th, nz);
                scratch_barrier(cb, scratch_buf(), USE_WRITE, 0, USE_COPY);
                g_astc.rgba8_bytes += texels;
            }
            /* a layer after another in the buffer, as slices are */
            VkBufferImageCopy copy = {
                .bufferRowLength = row_texels,
                .bufferImageHeight = image_rows,
                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layered ? layer + z : layer, layered ? nz : 1},
                .imageOffset = {(i32)x, (i32)(y0 + y * bh), layered ? 0 : (i32)z},
                .imageExtent = {w, height, layered ? 1 : nz}};
            vk_ck(cb, VK_CK_COPY, w, height, nz, level);
            rec_CmdCopyBufferToImage(cb, from, t->img, VK_LAYOUT(TRANSFER_DST_OPTIMAL), 1, &copy);
            vk_ck(cb, VK_CK_STRIP_DONE, w, height, nz, level);
            if (bc7 && g_on_stream)
                cb = stream_pace(cb, (u64)cx * ((height + 3) / 4) * nz);
            else if (bc7) {
                g_astc.bc7_queued.blocks += (u64)cx * ((height + 3) / 4) * nz;
                g_astc.bc7_queued.until = vk_last_submit() + 1;
                /* The pace, at each half of the limit: what is recorded goes to the GPU, and the upload waits for the
                   half before it, not for all of the GPU's work. At most the limit stays queued, as when the upload
                   waited for all of it at the whole limit, but the GPU has the half just submitted to do while the
                   upload waits and records the next, where it idled after each wait for all of it. In one game's load
                   phases the wait for all of it took the GPU thread 1.6 to 2.2 s of a 75 s run. The stream (vk.h)
                   paces the same way on the compute queue */
                if (g_astc.bc7_queued.blocks >= queued_limit() / 2) {
                    g_astc.bc7_queued.blocks = 0;
                    const u64 before = g_astc.bc7_queued.paced;
                    g_astc.bc7_queued.paced = vk_submit_number(); /* the submission vk_submit_upload_wait makes */
                    /* with vk_lock let go in a draw's setup, which starts again (render.c), when this upload holds
                       nothing of the frame's slot across the wait: no readback for the cache, no background job */
                    const int let_go = vk_render_setup_restarts() && capture < 0 && !job && dump == ~0u;
                    int paused = 0;
                    if (before)
                        paused = vk_submit_upload_wait(let_go, before);
                    else
                        vk_submit_pace(); /* the first half: nothing before it to wait for */
                    /* This upload continues after the submission too. Rows callbacks may only stage bytes;
                       do not leave them, or the next strip's barriers, with the ended command buffer. */
                    cb = vk_cmd();
                    /* another thread's commands may have used the image meanwhile */
                    if (paused && t->layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
                        vk_surf_use(cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                                    VK_ACCESS_2_TRANSFER_WRITE_BIT);
                }
            }
        }
    }
    if (capture >= 0) bc7_capture_done(cb, capture, back, key, blocks);
    if (whole && !job && !t->sparse && !t->bricks) live_put(key, t, level, layer, 0); /* encoded whole */
    if (job) bg_job_add(job, cb);
    return 1;
}
/* astc_upload_ with the stream's buffers when cb is the stream's (vk_astc_stream_on), which it stays across the
   stream's own submissions */
static int astc_upload(VkCommandBuffer cb, Surf* t, u32 x, u32 y0, u32 w, u32 h, u32 depth, u32 level, u32 layer,
                       int layered, VkAstcRows rows, void* ctx, const u64* content) {
    g_on_stream = vk_astc_stream_on(cb);
    const int r = astc_upload_(cb, t, x, y0, w, h, depth, level, layer, layered, rows, ctx, content);
    g_on_stream = 0;
    return r;
}
int vk_astc_upload(VkCommandBuffer cb, Surf* t, u32 x, u32 y, u32 w, u32 h, u32 depth, u32 level, u32 layer,
                   VkAstcRows rows, void* ctx, const u64* content) {
    return astc_upload(cb, t, x, y, w, h, depth, level, layer, 0, rows, ctx, content);
}
int vk_astc_upload_layers(VkCommandBuffer cb, Surf* t, u32 w, u32 h, u32 level, u32 layer, u32 layers, VkAstcRows rows,
                          void* ctx, const u64* content) {
    return astc_upload(cb, t, 0, 0, w, h, layers, level, layer, 1, rows, ctx, content);
}

u64 vk_bc7_strip_blocks(void) {
    astc_init();
    return g_astc.cap / 16; /* the encoder's scratch, 16 bytes a block */
}

/* ---- The blocks a texture keeps for its BC7 image, made between frames (texture.c's vk_tex_later_frame)

   A texture held as BC7 goes up decoded to RGBA8, and its BC7 image is made after the presents that follow. That image
   comes from the ASTC blocks, as an upload straight to BC7 makes it (astc_bc7.comp), not from the RGBA8 image's
   texels: those were four bytes a texel copied out of the image and read back by the encoder. So the blocks the
   decoder read are kept on the GPU beside the RGBA8 image, a copy of each strip as it is decoded (keep_strip), until
   the BC7 image is whole: at most a quarter of the RGBA8 image's bytes (4x4 blocks), a ninth for 6x6. Guest memory
   is not read again for them: the game may have written or unmapped it by then, and what the BC7 image holds has to
   be what the RGBA8 one showed. Level after level, each as an upload's rows are: a slice (a layer, or a 3D level's
   depth slice) after another, rows of blocks */
static void keep_level(const Surf* t, u32 level, u32* nx, u32* ny, u32* slices) {
    const u32 lw = t->w >> level ? t->w >> level : 1, lh = t->h >> level ? t->h >> level : 1;
    *nx = (lw + t->f.bw - 1) / t->f.bw;
    *ny = (lh + t->f.bh - 1) / t->f.bh;
    *slices = t->type == VK_IMAGE_VIEW_TYPE_3D ? (t->depth3d >> level ? t->depth3d >> level : 1) : t->layers;
}
/* where level `level`'s blocks start in what t keeps: t->levels for all of it */
static u64 keep_offset(const Surf* t, u32 level) {
    u64 at = 0;
    for (u32 l = 0; l < level; l++) {
        u32 nx, ny, slices;
        keep_level(t, l, &nx, &ny, &slices);
        at += (u64)nx * ny * slices * 16;
    }
    return at;
}
/* orders a use of what t keeps after its others: a copy into it (write), or the transcoder's read */
static void keep_barrier(VkCommandBuffer cb, const Surf* t, int write) {
    VkBufferMemoryBarrier2 b = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT | (write ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT : 0),
        .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT | (write ? VK_ACCESS_2_SHADER_STORAGE_READ_BIT : 0),
        .dstStageMask = write ? VK_PIPELINE_STAGE_2_COPY_BIT : VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        .dstAccessMask = write ? VK_ACCESS_2_TRANSFER_WRITE_BIT : VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = t->bc7.kept,
        .size = VK_WHOLE_SIZE};
    VkDependencyInfo d = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &b};
    astc_barrier(cb, &d);
}
/* a strip an upload decodes, nx x n blocks a slice of nz slices at off in buf, into its place in what t keeps: from
   block (bx, by) of slice z of level `level`. A strip as wide as the level is one range a slice (one in all when its
   slices are whole); a region's rows go one by one */
static void keep_strip(VkCommandBuffer cb, const Surf* t, u32 level, u32 bx, u32 by, u32 z, VkBuffer buf, u64 off,
                       u32 nx, u32 n, u32 nz) {
    u32 lnx, lny, slices;
    keep_level(t, level, &lnx, &lny, &slices);
    if (bx + nx > lnx || by + n > lny || z + nz > slices) return; /* no strip of this level: nothing an upload makes */
    const u64 base = keep_offset(t, level), row = (u64)nx * 16;
    const int wide = nx == lnx, whole = wide && n == lny;
    const u32 count = whole ? 1 : wide ? nz : nz * n;
    VkBufferCopy one, *r = count > 1 ? malloc(count * sizeof *r) : &one;
    if (!r) fatal("vulkan: no memory for the copies of an ASTC strip's blocks");
    for (u32 i = 0; i < count; i++) {
        const u32 k = whole ? 0 : wide ? i : i / n, j = wide ? 0 : i % n;
        r[i] = (VkBufferCopy){off + ((u64)k * n + j) * row, base + (((u64)(z + k) * lny + by + j) * lnx + bx) * 16,
                              whole ? row * n * nz : wide ? row * n : row};
    }
    keep_barrier(cb, t, 1);
    rec_CmdCopyBuffer(cb, buf, t->bc7.kept, count, r);
    if (r != &one) free(r);
}

int vk_astc_keep(Surf* t) {
    if (t->bc7.kept) return 1;
    const u64 bytes = keep_offset(t, t->levels);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                             .size = bytes,
                             /* a copy's source for the tests, which read the blocks back */
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                             .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    vk_both_queues(&bi.sharingMode, &bi.queueFamilyIndexCount, &bi.pQueueFamilyIndices); /* the stream writes them */
    DevMemWant ai = {.at = DM_DEVICE, .low = 1}; /* the texture's: the low class (ledger.c) */
    if (!bytes || bytes > g_vk.alloc_cap ||
        !VK_OK(vk_buffer_create(&bi, &ai, &t->bc7.kept, &t->bc7.kept_mem, NULL))) {
        t->bc7.kept = VK_NULL_HANDLE;
        t->bc7.kept_mem = 0;
        return 0;
    }
    vk_mem_track(t->bc7.kept_mem, VK_OWN_TEXTURE);
    t->bc7.kept_bytes = bytes;
    g_astc.kept_bytes += bytes;
    return 1;
}
void vk_astc_unkeep(Surf* t) {
    if (!t->bc7.kept) return;
    vk_defer_buffer(t->bc7.kept, t->bc7.kept_mem); /* once the copies into it and the transcoder's reads are done */
    g_astc.kept_bytes -= t->bc7.kept_bytes;
    t->bc7.kept = VK_NULL_HANDLE;
    t->bc7.kept_mem = 0;
    t->bc7.kept_bytes = 0;
}
u64 vk_astc_kept_bytes(void) { return g_astc.kept_bytes; }

u32 vk_bc7_kept_unit(const Surf* t) { return t->f.bh % 4 == 0 ? 1 : t->f.bh % 2 == 0 ? 2 : 4; }

/* vk_bc7_encode_kept's strip of level `level`, or with levels > 1 that many whole levels of t from `level` on (z 0, nz
   all their slices, y 0, n all their rows), in one encode (bc7_transcode) and one copy into dst */
static int encode_kept(VkCommandBuffer cb, Surf* t, VkImage dst, u32 level, u32 levels, u32 z, u32 nz, u32 y, u32 n) {
    astc_init();
    bc7_init();
    const VkPhysicalDeviceLimits* lim = &g_vk.props.limits;
    const int is3d = t->type == VK_IMAGE_VIEW_TYPE_3D;
    const u32 bw = t->f.bw, bh = t->f.bh, lw = t->w >> level ? t->w >> level : 1, lh = t->h >> level ? t->h >> level : 1;
    u32 nx, ny, slices;
    keep_level(t, level, &nx, &ny, &slices);
    const u32 unit = vk_bc7_kept_unit(t);
    const u32 height = n && y < ny ? (lh - y * bh < n * bh ? lh - y * bh : n * bh) : 0;
    const u32 build = vk_bc7_build(lw, lh, is3d ? slices : 1);
    /* the levels after the first whole, each of the first's build (which goes by a level's size) */
    int whole = levels && levels <= VK_TEX_MAX_LEVELS && level + levels <= t->levels &&
                (levels == 1 || (!z && nz == slices && !y && n == ny));
    for (u32 k = 1; whole && k < levels; k++) {
        const u32 l = level + k, kw = t->w >> l ? t->w >> l : 1, kh = t->h >> l ? t->h >> l : 1;
        u32 knx, kny, kslices;
        keep_level(t, l, &knx, &kny, &kslices);
        whole = vk_bc7_build(kw, kh, is3d ? kslices : 1) == build;
    }
    u64 count[VK_TEX_MAX_LEVELS];
    const u64 blocks = whole && height ? bc7_level_counts(lw, height, nz, levels, is3d, count) * 16 : 0;
    const u64 in_size =
        levels > 1 && whole ? keep_offset(t, level + levels) - keep_offset(t, level) : (u64)nx * n * nz * 16;
    const u64 align = lim->minStorageBufferOffsetAlignment < 16 ? 16 : lim->minStorageBufferOffsetAlignment;
    if (!t->bc7.kept || !whole || !height || y % unit || y + n > ny || (n % unit && y + n != ny) || z + nz > slices ||
        (nz > 1 && (y || n != ny)) || blocks > g_astc.cap || lw > 16384 || lh > 16384 ||
        (blocks / 16 + 63) / 64 > lim->maxComputeWorkGroupCount[0] || align % 16) {
        LOG_LIMIT(1,
                  "vulkan: block rows %u to %u of %u slices of a %ux%u ASTC level, %u levels from it, are no strip of "
                  "the BC7 encoder's (rows from a multiple of %u, whole levels of one build after the first, %llu BC7 "
                  "blocks at most): it is not made BC7\n",
                  y, y + n, nz, lw, lh, levels, unit, (unsigned long long)(g_astc.cap / 16));
        return 0;
    }
    /* the strip's blocks are one range of what t keeps; a storage buffer's offset is a multiple of the device's
       alignment, so the range starts on one before them and the shader skips the blocks between (in_base) */
    const u64 at = keep_offset(t, level) + ((u64)z * ny + y) * nx * 16, start = at - at % align;
    if (at - start + in_size > lim->maxStorageBufferRange) return 0;
    VkDescriptorSet set = bc7_buffers(t->bc7.kept, start, at - start + in_size, blocks);
    if (!set) return 0;
    const int srgb = t->f.vk == VK_FORMAT_R8G8B8A8_SRGB || t->f.vk == VK_FORMAT_BC7_SRGB_BLOCK;
    keep_barrier(cb, t, 0);
    /* each level's kept choices where its key is known (texture.c keys each whole level it keeps for the encoder): the
       strip's first block among the level's, rows of 4x4 blocks a slice, slices after slices; and the place of each
       level's blocks in the image */
    ChoiceAt choice_at[VK_TEX_MAX_LEVELS];
    VkBufferImageCopy out[VK_TEX_MAX_LEVELS];
    for (u32 k = 0, l = level; k < levels; k++, l++) {
        const u32 kw = t->w >> l ? t->w >> l : 1, kh = t->h >> l ? t->h >> l : 1;
        u32 knx, kny, kslices;
        keep_level(t, l, &knx, &kny, &kslices);
        const u32 lcx = (kw + 3) / 4, lcy = (kh + 3) / 4, rows = k ? kh : height, kz = k ? kslices : nz;
        choice_at[k] = (ChoiceAt){(t->bc7.keyed >> l) & 1 ? t->bc7.key[l] : NULL, (u64)lcx * lcy * kslices,
                                  k ? 0 : ((u64)z * lcy + (u64)y * bh / 4) * lcx};
        out[k] = (VkBufferImageCopy){.bufferOffset = k ? out[k - 1].bufferOffset + count[k - 1] * 16 : 0,
                                     .bufferRowLength = lcx * 4,
                                     .bufferImageHeight = (rows + 3) / 4 * 4,
                                     .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, is3d ? 0 : z, is3d ? 1 : kz},
                                     .imageOffset = {0, k ? 0 : (i32)(y * bh), is3d ? (i32)z : 0},
                                     .imageExtent = {kw, rows, is3d ? kz : 1}};
    }
    bc7_transcode(cb, set, build, lw, height, nx, n, nz, levels, is3d, bw, bh, (u32)srgb, (u32)((at - start) / 16),
                  VK_PROF_BC7, choice_at);
    vk_ck(cb, VK_CK_COPY, lw, height, nz, level);
    rec_CmdCopyBufferToImage(cb, g_astc.bc7_scratch, dst, VK_LAYOUT(TRANSFER_DST_OPTIMAL), levels, out);
    vk_ck(cb, VK_CK_STRIP_DONE, lw, height, nz, level);
    return 1;
}
int vk_bc7_encode_kept(VkCommandBuffer cb, Surf* t, VkImage dst, u32 level, u32 z, u32 nz, u32 y, u32 n) {
    return encode_kept(cb, t, dst, level, 1, z, nz, y, n);
}
int vk_bc7_encode_kept_levels(VkCommandBuffer cb, Surf* t, VkImage dst, u32 level, u32 levels) {
    u32 nx, ny, slices;
    keep_level(t, level, &nx, &ny, &slices);
    return encode_kept(cb, t, dst, level, levels, 0, slices, 0, ny);
}

/* ---- What a texture's blocks hold, read on the GPU (texture.c's kind_frame)

   Under astc_textures's BC7 a new ASTC texture goes up as a texture of unknown kind does, and keeps its blocks
   (vk_astc_keep): astc_kind.comp reads them on the GPU, a dispatch a level of every layer, and leaves for each level of
   each layer the first block in the CPU walk's order (gpu/texture/astc_kind.h) with each kind bit. Those words come
   back through the frame's readback ring, as the BC7 cache's blocks do, and the CPU makes the walk's kind of them
   (snx_astc_level_kind_firsts) with no block read. Reading each block on the CPU as the texture was made took 58 to 78%
   of the GPU thread in the bursts of new textures of one game's race. Where the kind takes BC1, BC4 or BC5, the image
   in that format is made from the same blocks (vk_astc_bcn_kept) */
typedef struct {
    u32 blocks_x, blocks_y, bw, bh, srgb, in_base, walk_bl, out_base, out_layer;
} AstcKindParams;
static void kind_init(void) {
    if (g_astc.kind_pipe) return;
    if (!VK_OK(snx_vk_compute_layouts(g_vk.dev, 2, 0, sizeof(AstcKindParams), &g_astc.kind_ds, &g_astc.kind_layout)))
        fatal("vulkan: cannot create the ASTC kind reader's descriptor and pipeline layouts");
    if (!VK_OK(snx_vk_shader_module(g_vk.dev, astc_kind_spv, astc_kind_spv_size, &g_astc.kind_module)))
        fatal("vulkan: cannot load the ASTC kind reader");
    u64 started = plat_ns();
    if (!VK_OK(snx_vk_module_pipeline(g_vk.dev, vk_pipeline_cache(), g_astc.kind_layout, g_astc.kind_module, NULL,
                                      &g_astc.kind_pipe)))
        fatal("vulkan: cannot create the ASTC kind reader's pipeline");
    vk_texture_pipeline_made(plat_ns() - started);
}
/* a storage buffer range's offset: a multiple of the device's alignment, 16 at least (a block) */
static u64 storage_align(void) {
    const u64 a = g_vk.props.limits.minStorageBufferOffsetAlignment;
    return a < 16 ? 16 : a;
}
/* a free slot for a kind read of n words, its words allocated: -1 when there is no memory for them */
static int kind_slot(u32 n) {
    u32 i = 0;
    while (i < g_astc.nkinds && g_astc.kinds[i].words) i++;
    if (i == g_astc.nkinds) {
        const u32 cap = g_astc.nkinds ? g_astc.nkinds * 2 : 64;
        KindRead* grown = realloc(g_astc.kinds, (size_t)cap * sizeof *grown);
        if (!grown) return -1;
        for (u32 k = g_astc.nkinds; k < cap; k++) grown[k] = (KindRead){0};
        g_astc.kinds = grown;
        g_astc.nkinds = cap;
    }
    KindRead* k = &g_astc.kinds[i];
    k->words = malloc((size_t)n * 4);
    if (!k->words) return -1;
    k->n = n;
    return (int)i;
}
u32 vk_astc_kind_read(VkCommandBuffer cb, const Surf* t) {
    const VkPhysicalDeviceLimits* lim = &g_vk.props.limits;
    const u64 align = storage_align();
    if (!t->bc7.kept || t->type == VK_IMAGE_VIEW_TYPE_3D || !t->levels || !t->layers) return 0;
    const u64 words = (u64)t->layers * t->levels * 4;
    if (words * 4 > lim->maxStorageBufferRange) return 0;
    for (u32 l = 0; l < t->levels; l++) { /* each level a dispatch the device takes */
        u32 nx, ny, slices;
        keep_level(t, l, &nx, &ny, &slices);
        const u64 at = keep_offset(t, l);
        if (at % align + (u64)nx * ny * slices * 16 > lim->maxStorageBufferRange ||
            (nx + 63) / 64 > lim->maxComputeWorkGroupCount[0] || ny > lim->maxComputeWorkGroupCount[1] ||
            slices > lim->maxComputeWorkGroupCount[2])
            return 0;
    }
    kind_init();
    const int slot = kind_slot((u32)words);
    if (slot < 0) return 0;
    KindRead* k = &g_astc.kinds[slot];
    VkBuffer dev, back;
    u64 dev_off;
    k->back = vk_stage_back(words * 4, &back, &k->off, &k->mem);
    if (!k->back || !vk_stage_device(words * 4, align, &dev, &dev_off)) {
        free(k->words);
        *k = (KindRead){0};
        return 0;
    }
    /* the words ~0u (no block), then the dispatches' least into them, after the copies into what t keeps */
    rec_CmdFillBuffer(cb, dev, dev_off, words * 4, ~0u);
    VkBufferMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
                                .srcStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT,
                                .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                .dstAccessMask =
                                    VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .buffer = dev,
                                .offset = dev_off,
                                .size = words * 4};
    VkDependencyInfo d = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &b};
    astc_barrier(cb, &d);
    keep_barrier(cb, t, 0);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_astc.kind_pipe);
    for (u32 l = 0; l < t->levels; l++) {
        u32 nx, ny, slices;
        keep_level(t, l, &nx, &ny, &slices);
        const u64 at = keep_offset(t, l), start = at - at % align;
        VkDescriptorSet set = vk_desc_alloc(g_astc.kind_ds);
        if (!set) { /* no descriptor set left: what was recorded writes only the frame's own memory */
            free(k->words);
            *k = (KindRead){0};
            return 0;
        }
        VkDescriptorBufferInfo buffers[2] = {{t->bc7.kept, start, at - start + (u64)nx * ny * slices * 16},
                                             {dev, dev_off, words * 4}};
        snx_vk_storage_buffers(g_vk.dev, set, buffers, 2);
        const AstcKindParams p = {.blocks_x = nx,
                                  .blocks_y = ny,
                                  .bw = t->f.bw,
                                  .bh = t->f.bh,
                                  .srgb = (u32)(t->fkey >> 31),
                                  .in_base = (u32)((at - start) / 16),
                                  .walk_bl = t->bl ? 1u : 0u,
                                  .out_base = l * 4,
                                  .out_layer = t->levels * 4};
        rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_astc.kind_layout, 0, 1, &set, 0, NULL);
        rec_CmdPushConstants(cb, g_astc.kind_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
        vk_gpuprof_tag(VK_PROF_ASTC_KIND);
        rec_CmdDispatch(cb, (nx + 63) / 64, ny, slices);
    }
    /* the words into the readback ring, the host's to read once the submission recording now is done */
    b.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    b.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    b.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
    astc_barrier(cb, &d);
    const VkBufferCopy r = {dev_off, k->off, words * 4};
    rec_CmdCopyBuffer(cb, dev, back, 1, &r);
    b = (VkBufferMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
                                 .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                                 .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                 .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                                 .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
                                 .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                 .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                 .buffer = back,
                                 .offset = k->off,
                                 .size = words * 4};
    astc_barrier(cb, &d);
    k->sub = vk_submit_number();
    return (u32)slot + 1;
}
const u32* vk_astc_kind_words(u32 slot) {
    const KindRead* k = slot && slot <= g_astc.nkinds ? &g_astc.kinds[slot - 1] : NULL;
    return k && k->words && !k->sub ? k->words : NULL;
}
void vk_astc_kind_release(u32 slot) {
    if (!slot || slot > g_astc.nkinds) return;
    KindRead* k = &g_astc.kinds[slot - 1];
    free(k->words);
    *k = (KindRead){0};
}

int vk_astc_bcn_kept(VkCommandBuffer cb, Surf* t, VkImage dst, u32 kind) {
    astc_init();
    bc7_init();
    const VkPhysicalDeviceLimits* lim = &g_vk.props.limits;
    const u64 align = storage_align();
    const u32 bw = t->f.bw, bh = t->f.bh, unit = vk_bc7_kept_unit(t), bytes = kind == 5 ? 16u : 8u;
    const u32 srgb = (u32)(t->fkey >> 31);
    if (!t->bc7.kept || t->type == VK_IMAGE_VIEW_TYPE_3D) return 0;
    keep_barrier(cb, t, 0);
    for (u32 l = 0; l < t->levels; l++) {
        const u32 lw = t->w >> l ? t->w >> l : 1, lh = t->h >> l ? t->h >> l : 1, cx = (lw + 3) / 4;
        u32 nx, ny, slices;
        keep_level(t, l, &nx, &ny, &slices);
        /* whole slices where their blocks fit the scratch and a storage range, else rows of ASTC blocks that start
           on rows of 4x4 blocks (a multiple of unit) */
        const u64 slice_out = (u64)cx * ((lh + 3) / 4) * bytes, slice_in = (u64)nx * ny * 16;
        u32 nz = 1, n = ny;
        if (slice_out <= g_astc.cap && align + slice_in <= lim->maxStorageBufferRange) {
            u64 k = g_astc.cap / slice_out, by_in = (lim->maxStorageBufferRange - align) / slice_in;
            if (k > by_in) k = by_in;
            if (k > lim->maxComputeWorkGroupCount[2]) k = lim->maxComputeWorkGroupCount[2];
            nz = k < slices ? (u32)k : slices;
        } else {
            u64 k = g_astc.cap / ((u64)cx * bytes) * 4 / bh,
                by_in = (lim->maxStorageBufferRange - align) / ((u64)nx * 16);
            if (k > by_in) k = by_in;
            k = k / unit * unit;
            if (!k) return 0;
            n = k < ny ? (u32)k : ny;
        }
        if (lw > 16384 || lh > 16384 || (u64)n * bh / 4 + 1 > lim->maxComputeWorkGroupCount[1] ||
            (nx + 63) / 64 > lim->maxComputeWorkGroupCount[0] || (cx + 63) / 64 > lim->maxComputeWorkGroupCount[0])
            return 0;
        g_astc.bcn_levels[bcn_slot(kind)]++;
        for (u32 z = 0; z < slices; z += nz) {
            const u32 dz = slices - z < nz ? slices - z : nz;
            for (u32 y = 0; y < ny; y += n) {
                const u32 rows = ny - y < n ? ny - y : n, height = lh - y * bh < rows * bh ? lh - y * bh : rows * bh;
                const u32 cy = (height + 3) / 4;
                const u64 at = keep_offset(t, l) + ((u64)z * ny + y) * nx * 16, start = at - at % align;
                VkDescriptorSet set =
                    bc7_buffers(t->bc7.kept, start, at - start + (u64)nx * rows * dz * 16, (u64)cx * cy * dz * bytes);
                if (!set) return 0;
                bcn_transcode(cb, set, kind, lw, height, nx, rows, dz, bw, bh, srgb, (u32)((at - start) / 16));
                const VkBufferImageCopy out = {.bufferRowLength = cx * 4,
                                               .bufferImageHeight = cy * 4,
                                               .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, z, dz},
                                               .imageOffset = {0, (i32)(y * bh), 0},
                                               .imageExtent = {lw, height, 1}};
                vk_ck(cb, VK_CK_COPY, lw, height, dz, l);
                rec_CmdCopyBufferToImage(cb, g_astc.bc7_scratch, dst, VK_LAYOUT(TRANSFER_DST_OPTIMAL), 1, &out);
                vk_ck(cb, VK_CK_STRIP_DONE, lw, height, dz, l);
                g_astc.bcn_bytes[bcn_slot(kind)] += (u64)cx * cy * dz * bytes;
                g_astc.bcn_rgba8_bytes[bcn_slot(kind)] += (u64)lw * height * dz * 4;
            }
        }
    }
    return 1;
}
