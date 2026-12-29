/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Maxwell shader programs: what translation learns about one (ShaderInfo), the descriptor layout the SPIR-V uses, and
   the translator's entry points. */
#ifndef SNX_SHADER_H
#define SNX_SHADER_H
#include "common/cpu/aarch64/cpu.h"
#ifdef __cplusplus
extern "C" {
#endif
/* program stages; the values index tables and are stored in the corpus. ST_TS and ST_MS are the task and mesh
   programs of an Ounce game (sm86.h), which only the SM86 translator takes: NVN's control section gives these stages,
   as the SPH cannot */
enum { ST_VS = 0, ST_TCS = 1, ST_TES = 2, ST_GS = 3, ST_FS = 4, ST_CS = 5, ST_TS = 6, ST_MS = 7 };
#define SH_MAXTEX          64 /* texture slots per program */
#define SH_INDEXED_TABLES  10 /* indexed texture tables per program */
/* A 1D texture is bound as a 2D image, and a buffer texture longer than a row of one as rows of 2^SH_TEXEL_ROW_SHIFT
   texels (texture.c): a 1D texel fetch at x reads (x mod row, x / row) of it, which is (x, 0) for every texture that
   fits one row */
#define SH_TEXEL_ROW_SHIFT 14
/* a texture slot */
typedef struct {
    u32 cbuf_off; /* where its handle is in the texture constant buffer, in words */
    u8 type;      /* 0 1D, 1 2D, 2 3D, 3 cube */
    u8 array, shadow;
    u8 bindless;
    u8 bl_cbuf;  /* bindless: the constant buffer holding the handle */
    u8 bl2;      /* the handle is two reads ORed: the texture's and the sampler's */
    u8 bl2_cbuf; /* the second read's constant buffer, or SH_HANDLE_IMM: bl2_off is the second half itself */
    u8 flags;    /* bit 0 raw integer surface load, bit 1 multisample fetch, bit 2 SNX_TEX_INDEXED; bits 4-7 the
                    indexed table's stride shift */
    u32 bl2_off; /* the second read's offset, in words */
    /* an indexed table whose elements aren't a power of two apart (an Ounce's, by IMAD): the bytes between them, and
       how many there are. 0: the shift in flags, and SNX_TEX_ARRAY */
    u16 stride, count;
} ShTex;
#define SH_HANDLE_IMM 255 /* ShTex.bl2_cbuf of a handle's half that is a constant (the sampler's, from a MOV32I) */
/* A handle that a program loads from memory (ShTex.flags). The translation keeps the instructions that compute it
   (ShaderInfo.memh) where all they read is the draw's, and the slot names the value the handle is, a probe
   (SH_PROBE): cbuf_off the texture's word, and with bl2 set, bl2_off the sampler's index. The renderer runs them with
   the evaluator for the program's instruction set and binds the handle as a constant buffer's. */
#define SNX_TEX_MEMORY   8
/* a value of ShaderInfo.memh: the register (uniform or not) as instruction insn of the list leaves it */
#define SH_PROBE(insn, uniform, reg) ((u32)(insn) << 9 | (u32)(uniform) << 8 | (u32)(reg))
#define SH_PROBE_INSN(p)    ((p) >> 9)
#define SH_PROBE_UNIFORM(p) ((p) >> 8 & 1u)
#define SH_PROBE_REG(p)     ((p) & 0xffu)
/* instructions of ShaderInfo.memh, which all of a program's handles from memory share: a full-screen pass that loads 17
   handles of four instructions each from its records takes 74 */
#define SH_MEMH_MAX                  256
/* nmemh keeps its size for the corpus format: the high bit selects the Maxwell evaluator, the low bits the count. */
#define SH_MEMH_DIRECT    0x80000000u
#define SH_MEMH_NUM(n)    ((n) & ~SH_MEMH_DIRECT)

/* The input to the small CPU evaluators that recover a texture handle before a draw. */
typedef struct Sm86EvalIo {
    void* user;
    u32 (*cbuf)(void* user, u32 bank, u32 offset);
    int (*mem)(void* user, u64 addr, u32* out, u32 n);
} Sm86EvalIo;

/* Runs the compacted Maxwell memory-handle instructions. Outputs after an unsupported instruction or failed load
   stay zero. */
int direct_eval(const u64* insn, u32 n, const Sm86EvalIo* io, const u32* probes, u32 nprobes, u32* out);
int direct_eval_memh(const u64 (*memh)[2], u32 n, const Sm86EvalIo* io, const u32* probes, u32 nprobes, u32* out);
/* the probe of a handle whose instructions the renderer can't run before the draw (its address differs from invocation
   to invocation): the slot is bound as no texture, which samples zeros (ShaderInfo.memh_none counts them) */
#define SH_PROBE_NONE       0xFFFFFFFEu
/* whether two indexed slots read the same handle table the same way */
static inline int shader_same_indexed_table(const ShTex* a, const ShTex* b) {
    return a->bl_cbuf == b->bl_cbuf && a->cbuf_off == b->cbuf_off && a->flags == b->flags && a->type == b->type &&
           a->array == b->array && a->shadow == b->shadow && a->stride == b->stride && a->count == b->count;
}
/* Whether two indexed slots view their elements as the same kind of image, with the integer and signed integer
   texture masks. Each kind has its own SPIR-V array, all of them on SNX_VKB_TEXARRAY (and the shadow kinds' also on
   SNX_VKB_TEXDEPTH). An element is read only through the array of its own kind, so its view always matches the type
   of the array that reads it. */
static inline int shader_same_indexed_kind(const ShTex* tex, u64 int_mask, u64 sint_mask, int a, int b) {
    return tex[a].type == tex[b].type && tex[a].array == tex[b].array && tex[a].shadow == tex[b].shadow &&
           (tex[a].flags & 3) == (tex[b].flags & 3) && ((int_mask >> a) & 1) == ((int_mask >> b) & 1) && ((sint_mask >> a) & 1) == ((sint_mask >> b) & 1);
}
/* A global buffer (ShaderInfo.gbuf_cbuf_off) is named by where its 64-bit address is: the constant buffer in bits 16-20,
   the byte offset in it in bits 0-15. NVN's storage buffer descriptors, in cbuf 0 from 0x110 to 0x410 (compute) or
   0x830, follow the address with the buffer's size (shader_gbuf_sized). deko3d puts the vertex stage's 16 at 0xb0,
   after the draw's 16 bytes and that stage's 32 texture and 8 image handles (its driver_constbuf.h), so the vertex
   stage's start there; its other stages' lie within NVN's range. A graphics program may also keep a bare
   address in a constant buffer of its own, with nothing after it: one game's terrain vertex programs read their patch
   data through such an address in cbuf 6, as Eden tracks them when no NVN descriptor holds the base
   (global_memory_to_storage_buffer_pass.cpp's Track without the NVN bias). The renderer sizes those by the memory
   mapped from the address on.
   An Ounce program may also reach a buffer through a pointer in memory (SH_GBUF_INDIRECT, bit 31): the 64-bit address
   stored at byte SH_GBUF_CELL (bits 21-30, in 8-byte units) of the buffer whose address the constant buffer word of
   bits 0-20 holds (SH_GBUF_PARENT, itself one of the program's buffers). One game's material programs load pointers
   from a table whose address is in cbuf 0, then index the tables they point to (vk/render.c binds the memory mapped
   from the pointer, which it reads from guest memory, as a bare address's).
   A compute program may load a pointer from a constant buffer at an offset it computes (LDC.64 with a register): one
   of the bank's words, which one known only when it runs. Such a pointer may be in any of the bank's windows
   (SH_GBUF_TABLE, bit 30 with bit 31 clear): window SH_GBUF_TABLE_WINDOW (bits 21-24) of bank SH_GBUF_BANK, the
   offset 0, as many windows as the buffer slots the program's other buffers leave. The renderer reads the bank as it
   binds the dispatch, takes its words that map as pointers, and makes a window of the memory mapped from the lowest
   of them, the next from the lowest past that one's end, and so on (vk/compute.c). The program reads each window's
   base from the uniform buffer at SNX_VKB_MBASE, the 64-bit base at the window's buffer slot. One game's culling
   programs keep the lists they fill, their counts and their draws' records in such a table in cbuf 4: 20 pointers
   into 12 mappings.
   A graphics program (not a fragment one, whose SNX_VKB_RS is the resolution scale) may load a pointer from one of its
   storage buffers at an offset it computes (LDG.64 of an address made from the buffer's base): a pointer table in
   memory (SH_GBUF_TABLE_SSBO, bit 29 of a table's key), whose words are the storage buffer's that the constant buffer
   word of bits 0-20 holds (SH_GBUF_PARENT). The renderer reads that buffer from guest memory as it binds the draw and
   makes the windows of its words as the dispatch's of a bank (vk/render.c). One game's vertex program resets its
   terrain's indirect draw records, 96 points a frame, each through a pointer it loads from such a table by its vertex
   index */
#define SH_GBUF_TABLE_SSBO(d)              (SH_GBUF_TABLE(d) && ((d) >> 29 & 1u))
#define SH_GBUF_TABLE_SSBO_KEY(parent, w) (1u << 30 | 1u << 29 | (u32)(w) << 21 | (u32)(parent))
#define SH_GBUF_TABLE(d)           (((d) >> 30) == 1u)
#define SH_GBUF_TABLE_KEY(bank, w) (1u << 30 | (u32)(w) << 21 | (u32)(bank) << 16)
#define SH_GBUF_TABLE_WINDOW(d)    ((d) >> 21 & 15u)
#define SH_GBUF_TABLE_MAX          16u
#define SH_GBUF_BANK(d)     ((d) >> 16 & 31u)
#define SH_GBUF_OFFSET(d)   ((d) & 0xFFFFu)
#define SH_GBUF_INDIRECT(d) ((d) >> 31)
#define SH_GBUF_CELL(d)     (((d) >> 21 & 1023u) * 8u)
#define SH_GBUF_PARENT(d)   ((d) & 0x1FFFFFu)
#define SH_GBUF_CELL_MAX    8184u
static inline int shader_gbuf_sized(int stage, u32 d) {
    return d >= (stage == ST_VS ? 0xb0u : 0x110u) && d < (stage == ST_CS ? 0x410u : 0x830u);
}
/* Transform feedback (key of the last program before rasterization): for each of the 4 buffers, the attribute word
   each 4-byte word of a vertex there holds (its ISA attribute address / 4: the position's x is 28, generic i's
   component k 32 + 4 * i + k), of count words, the vertices stride bytes apart. All counts 0: nothing is captured */
typedef struct {
    u8 layout[4][128];
    u8 count[4];
    u16 stride[4];
    u8 stream[4]; /* geometry output stream for each capture buffer, 0..3 */
} ShXfb;
/* The key of a task or mesh program (ShaderInfo.mesh): the fields of its NVN control section (nvn/nvn_section.h,
   NvnSectionMesh) and its per-primitive outputs' header, which a draw gives and the SPH does not (sm86.h) */
typedef struct {
    u16 threads;                      /* the invocations of a workgroup (section 0x58), 1 to 32 */
    u16 payload;                      /* the task payload's bytes, its 16-byte header included (0x5a) */
    u16 max_vertices, max_primitives; /* a mesh program's (0x60, 0x62) */
    u8 has_task, primitive_vertices;  /* a mesh program's: after a task program (0x5e), and 3 (0x5f) */
    /* The compute-task path (vk_mesh_path, vk/device.c): the task program is a compute dispatch that writes its
       payload into a storage buffer, and the mesh program has no task stage and reads that buffer (sm86.h) */
    u16 payload_stride : 15; /* words of one task workgroup's slot in the buffer (the two payloads' largest) */
    u16 payload_buf : 1;
    u32 prim_sph[20]; /* the per-primitive SPH's first 80 bytes (0x64, 0x68), all 0 for none */
} ShMesh;
/* A program's key state (set by the renderer before translating) and what translation found. The corpus stores it
   whole, so a corpus file only loads into a build where this struct has the same size. */
typedef struct {
    int stage;
    u32 flow_base;           /* key: low32 GPU address represented by word0, for absolute Maxwell call/jump targets */
    u64 advanced_blend;      /* key: packed NVN advanced state for an ordered storage-image epilogue, zero when off */
    u32 advanced_blend_mask; /* key: components the epilogue writes */
    u32 coverage_to_color; /* key: 0 disables, otherwise the integer output location plus one */
    u32 clip_input_mask;
    int reads_point_size;
    u32 coverage_early_tests;
    u32 sph[20];             /* the shader program header, 80 bytes */
    u32 cbuf_mask;           /* constant buffers read */
    u32 cbuf_max[18];        /* bytes read of each, so only those are bound */
    u32 root_max;            /* bytes read of the root tables (SNX_VKB_ROOT), 0 for none */
    ShTex tex[SH_MAXTEX];
    int ntex;
    u32 in_mask;       /* generic attributes 0-31 read */
    u32 attr_int_mask; /* key: vertex attributes of integer formats, and of those the signed ones */
    u32 attr_sint_mask;
    u32 clip_enable; /* key: the clip distances the 3D engine enables (SetUserClipEnable), the only ones written,
                        SNX_SH_NOT_LAST, SNX_SH_WINDOW_XY and SNX_SH_SWIZZLE */
    int uses_position_in, uses_clip_mask, writes_layer, writes_point_size;
    int uses_sample_id; /* SampleId requires sample shading, which native mixed-sample coverage cannot combine */
    int has_discard; /* guest KIL can remove a fragment after its shader starts */
    /* FP32 arithmetic asking to flush denormals (FTZ/FMZ), and FP32 arithmetic that doesn't. Only flush in every
       FADD, FMUL and FFMA lets the module declare flushing, as Eden declares DenormFlushToZero */
    int fp32_flush, fp32_preserve;
    u32 gbuf_cbuf_off[16]; /* the global buffers found, by where a constant buffer holds their address (SH_GBUF_*) */
    int ngbuf;
    /* the cells (bit k: the 8 bytes at 8 * k) of the memory a pointer table's words point to (SH_GBUF_TABLE) that the
       program loads a pointer from and then reaches memory through: the renderer binds the memory those pointers
       point to as the table's own (vk/compute.c's table_windows) */
    u32 table_cells;
    /* the bytes past each pointer of a storage buffer's pointer table (SH_GBUF_TABLE_SSBO) that the program reaches
       through it, at most: a window binds no more past its last pointer. 0 where an access adds an offset it computes
       (the memory mapped from the pointer on, as a bare address's) */
    u32 table_reach;
    int unsupported;            /* instructions or forms translation refused */
    char first_unsupported[96]; /* the longest: an untracked handle with its writer's constant (93 bytes) */
    u32 cs_local[3];
    int shared_size;
    /* the shared memory lives in global buffer slot SH_SHARED_SPILL, not the workgroup's own: set by vk/compute.c where a
       block asks for more than the device gives and its accesses may reach past that. Block b's shared_size bytes (in
       words, rounded up) start at word b times them, b its place in the grid (x first) */
    int shared_spill;
    u32 gbuf_wmask; /* global buffers the program writes */
    u32 gbuf_rmask; /* global buffers the program reads (a load or atomic: its input must be copied for them) */
    /* The program's write log (SNX_VKB_WPAGES, SH_WLOG_*): every store and atomic of a compute program to global
       buffer i records the bytes it writes in the log's part gbuf_mark[i] - 1 (0: none), nmarks of them, numbered in
       the order of the program's first store to each buffer (sm86_translate.c) or of the buffers (the Maxwell
       translator). gbuf_marks has bit i set when gbuf_mark[i] is (write_log.c) */
    u32 gbuf_marks;
    u8 gbuf_mark[16];
    u8 nmarks;
    struct {
        u32 cbuf_off;
        u8 type, bindless, bl_cbuf, kind; /* kind: 1 raw R32ui load/atomic; formatted: 0 float, 2 uint, 3 sint */
    } img[8];
    int nimg; /* storage images stored to or used atomically */
    u32 img_int_mask, img_sint_mask; /* key: formatted storage images with unsigned/signed integer components */
    /* FS key: textures of integer formats and their signed ones. rt_int_mask and rt_sint_mask are FS's integer
       render targets; for TES rt_int_mask holds the tessellation parameters (register 0xC8), for GS the input
       primitive's vertex count, and rt_sint_mask the generics the stage before writes (an SM86 passthrough program
       forwards no others) */
    u64 tex_int_mask, tex_sint_mask;
    u32 rt_int_mask, rt_sint_mask;
    u32 gp_skip_mask[8];           /* GS key: POST_VTG_SHADER_ATTRIB_SKIP_MASK, a bit per scalar attribute */
    /* FS key: color textures sampled with a depth compare (TEX.DC compares their first component, which a Vulkan
       compare sampler can't do on a color format): the slots, and their compare functions, 3 bits each in slot
       order */
    u64 tex_dc_color_mask;
    u32 tex_dc_color_funcs;
    /* FS and compute key: texture slots whose filtered samples take the least of their texels in the program (the
       greatest in tex_minmax_max), as their sampler asks and the device's sampler can't (vk/render.c
       vk_tex_minmax_in_program, shader_minmax_sample). A fragment program's key holds the first SH_MINMAX_SLOTS */
    u64 tex_minmax_mask, tex_minmax_max;
    /* FS: texture slots every read of which is a texel fetch at the fragment's own pixel (TLD or TLDS of a 2D texture
       at gl_FragCoord's integer x and y, level 0, no offset): the only ones a draw may sample in place while it
       renders to them (vk/render.c), each fragment reading what earlier draws left at its pixel */
    u64 tex_own_pixel_mask;
    /* FS: texture slots every read of which is a plain sample of a 2D texture at a perspective generic's (x / w, y / w)
       (shader_direct_screen_uv), or at its x / w and y / w mapped onto [0, 1] (screen_ndc), the generic screen_in for all
       of them, or reads the own pixel as above: the fragment's own pixel's centre too when the vertex stage writes that
       generic as its position mapped onto [0, 1] (screen_out_mask), or as the position itself for screen_ndc
       (pos_out_mask), and the draw's viewport covers the target (vk/render.c) */
    u64 tex_screen_mask;
    /* FS: the own-pixel, screen and uv slots (above) that a pre-draw capture can serve: plain 2D color reads, no depth
       compare, no samples, no layers, not indexed */
    u64 tex_predraw_mask;
    /* FS key: the slots that read their target as it was before the draw. At the program's start, in an interlock, the
       draw's first fragment at a pixel fetches each into a side image and stamps the pixel with the draw's number
       (vk/predraw.c), and every read of those slots takes the side image's value. Overlapping primitives of one draw
       then read what was there before the draw, as the console's texture cache gives them, and never each other */
    u64 predraw_slots;
    u32 screen_in;
    /* FS: how those samples take screen_in: 0 at its (x / w, y / w), the vertex stage mapping it (screen_out_mask); 1
       at (x / w / 2 + 1/2, y / w / 2 + 1/2) and 2 at (x / w / 2 + 1/2, -y / w / 2 + 1/2), the program mapping the
       position itself (pos_out_mask) from clip space (shader_direct_screen_ndc_uv) */
    u32 screen_ndc;
    /* FS: texture slots every read of which is a plain sample of a 2D texture at a generic's (x, y) as the vertex stage
       wrote them (shader_direct_plain_uv), the generic uv_in for all of them, or reads the own pixel as above: the
       fragment's own pixel's centre too when the vertex stage writes its position from that generic, mapping [0, 1]
       onto the viewport with a w of 1 (uv_out_mask), and the draw's viewport covers the target (vk/render.c) */
    u64 tex_uv_mask;
    u32 uv_in;
    /* VS: generic outputs whose (x, y) the program maps onto its position, pos.x = x * 2 - 1 and pos.y = y * 2 - 1,
       with a w of 1, and of them in uv_out_yneg_mask those with pos.y = y * -2 + 1 (shader_direct_uv_out) */
    u32 uv_out_mask, uv_out_yneg_mask;
    /* every stage: texture slots no instruction reads a texel of: TXQ and TMML alone name them, which ask a texture's
       size, its levels or a level of detail. A draw that renders to such a slot's texture binds its copy without the
       target's pixels brought into it (vk/render.c) */
    u64 tex_unread_mask;
    /* VS: generic outputs written as the position mapped onto [0, 1], ((pos.w + pos.x) / 2, (pos.w + pos.y) / 2, -,
       pos.w), and of them in screen_out_yneg_mask those whose y is (pos.w - pos.y) / 2 */
    u32 screen_out_mask, screen_out_yneg_mask;
    /* VS: generic outputs written as the position itself: their x, y and w end with the values the position's x, y and
       w end with, so a fragment's x / w and y / w of one is its own place in the viewport (SH_VARYING_) */
    u32 pos_out_mask;
    /* FS: the generic inputs something feeds that are read with perspective, every one of them by a plain IPA: the
       ones a varying pass may take. 0 for a program with an indexed IPA or legacy varyings */
    u32 smooth_in_mask;
    u32 varying;  /* FS key: the draw's varying pass (SH_VARYING_) */
    /* VS key: 1 + the generic that takes the position as the rasterizer gets it, for the fragment program of a
       per-vertex pass (SH_VARYING_BARYCENTRIC); 0 for none */
    u32 position_copy;
    u32 out_mask; /* generic outputs 0-31 written (all of them after an attribute store at a register's offset) */
    /* FS key: generic inputs the last stage before rasterization doesn't write. They read 0, 0, 0, 1 as yuzu reads
       them (GPL-2.0-or-later, shader_recompiler emit_spirv_context_get_set.cpp): Vulkan leaves an unfed input
       undefined */
    u32 in_unfed_mask;
    /* FS key: MANDATED_EARLY_Z (0x084) on, so the depth and stencil tests run before the program, as Eden's
       force_early_z has them: a program that stores to images or buffers then leaves no trace for fragments they
       reject */
    u32 early_fragment_tests;
    ShXfb xfb;           /* key: transform feedback's capture of this program's outputs */
    int writes_viewport; /* the last vertex stage selects one of the 16 viewport/scissor pairs */
    /* key (fragment, vertex and compute programs): texture slots whose header takes unnormalized coordinates (TIC
       word 5 bit 31 clear, NVN's rectangle textures, 2D): their sample coordinates are texels, divided here by the
       size, as Ryujinx's TexturePass and Eden's texture_pass do */
    u64 tex_rect_mask;
    /* key (fragment, vertex and compute programs): the dimension of the texture slots only a TXQ names (tex_query_mask, set by the
       translation: no TEX or TLD of the program reads the same handle, so TXQ, which doesn't say, is translated as a
       2D query; a bound query's texture may be read bindlessly in the same program). Each the header's: 1 + its
       ShTex type (0 1D, 1 2D, 2 3D, 3 cube), + 4 for an array; 0 when nothing is known yet */
    u8 tex_query_hint[SH_MAXTEX];
    u64 tex_query_mask;
    ShMesh mesh; /* key (task and mesh programs) */
    /* the generics that go to the fragment program per primitive: of a mesh program, the per-primitive outputs that
       translation found (in out_mask too); and key (fragment programs), the inputs that the draw's mesh program
       writes per primitive, which the module declares PerPrimitiveEXT */
    u32 prim_mask;
    /* a fragment program reads the primitive's number (PrimitiveId), which no mesh program here writes: a mesh draw
       with it is skipped (vk/render.c), as the value would be undefined */
    int reads_primitive_id;
    int mixed_sample_invariant; /* proof: guest FS values and discard decisions do not depend on an invocation */
    u32 late_depth; /* key: ordered GPU depth/stencil shadow operations after guest fragment code */
    u32 capture_outputs; /* key: capture validity location2..7; zero retains the original location1 interface */
    int primitive_split_safe; /* proof: vertex values do not depend on subgroup/lane/clock invocation groups */
    /* An Ounce program's instructions that compute its texture handles from memory (SNX_TEX_MEMORY slots), in program
       order, each its lo and hi words: the integer ALU, constant buffer and global loads that sm86_eval runs */
    u64 memh[SH_MEMH_MAX][2];
    u32 nmemh;
    u32 memh_none;     /* texture instructions whose handle from memory is SH_PROBE_NONE, */
    char memh_why[64]; /* and why the first is */
    /* TEX.B instructions whose handle the writes don't agree on, which sample each constant buffer handle that reaches
       them and keep the sample of the one whose word the register holds (shader_direct_handle_candidates): a handle
       equal to none of them samples zeros, which the log says once a program, naming the first such TEX.B */
    u32 chosen_tex;
    char chosen_why[96]; /* "TEX.B at <byte offset>, R<handle>: c[<bank>][<byte>], ..." */
    /* why the program's control flow runs in the translator's dispatch loop, a switch on the program's position inside
       one loop, which the log says once a program: empty where its branches and loops are SPIR-V's own, or it has none.
       "<instruction> at <byte offset>: <what>" where the CRS stack's static walk stops (shader_resolve_crs) */
    char flow_why[96];
    u32 spec;          /* the specialization constants the module declares: bit SH_SPEC_ of each */
    /* the program adds each bank's window offset from push constants to its constant buffer reads (cb_windows) */
    u32 cb_window;
    /* the program reads its constant buffers through its stage's table of addresses (ShCaps.cb_bda) */
    u32 cb_bda;
    /* and it reads 0 past each windowed bank's guest size, from its per-draw block (ShCaps.cb_sizes): 1, or 2 where it
       reads those banks by device address from their bases in the block, not through windows (ShCaps.cb_address) */
    u32 cb_sizes;
    /* the program reads its plain texture slots through the texture table (ShCaps.tex_table): slot i's word,
       view slot | sampler slot << SNX_TABLE_SAMPLER_SHIFT, is word i of its words (SNX_VKB_TEXWORDS) */
    u32 tex_table; /* with SH_TEX_TABLE_MAP: its plain slots' view and sampler slots come from the pool map */
    /* the program reads its global buffers by device address (ShCaps.gbuf_address): each slot's address and length
       are words of its record, and no storage buffer descriptor is bound for them */
    u32 gbuf_address;
    /* a vertex program that fetches its own generic attributes by device address (ShCaps.vertex_fetch): each
       attribute's address, length and format are words of its record (SH_RECORD_ATTR), and the draw binds no vertex
       buffers and sets no vertex input */
    u32 vertex_fetch;
    u32 fetch_attrs; /* with vertex_fetch: the generic attributes it fetches, as bits, in its record in that order */
} ShaderInfo;
/* A fragment module's specialization constants, by SpecId: state a draw has before its program runs, which the
   pipeline gives the module (vk/pipeline.c, PipeKey.fs_spec) so that the driver compiles the program for it. As a
   push constant the same state is a value the program computes with for every fragment: the alpha test compared the
   function with each of its eight values. A program is translated once whatever the state; a pipeline is made for
   each value a program is drawn with, and only a module that declares the constant (ShaderInfo.spec) has one */
enum {
    /* the alpha test's function, in the 3D engine's order: 0 never, 1 less, 2 equal, 3 less or equal, 4 greater, 5 not
       equal, 6 greater or equal, 7 always. With the test off it is 7, the module's default */
    SH_SPEC_ALPHA = 0,
    /* 1 when the window's origin is the lower left: the fragment's y then counts up from the surface clip's bottom
       (shader_frag_y_origin, shader_scaled_fetch). 0, the upper left, is the default */
    SH_SPEC_LOWER_LEFT,
    /* 1 when a point sprite's T runs against PointCoord's (the sprite's origin and the window's, vk/render.c) */
    SH_SPEC_SPRITE_FLIP,
    /* 1 when the fragment program's block comes from the vertex program at SH_DRAW_INDEX_LOCATION (draw_index). A
       vertex program declares no constant, and its bit of ShaderInfo.spec says that it writes the block's place there:
       only a pipeline with such a vertex program gives the fragment program 1 */
    SH_SPEC_DRAW_VARYING,
    SH_SPEC_COUNT
};
#define SH_SPEC_ALPHA_ALWAYS 7u
/* The graphics cache packs these explicit fragment-only fields above its eight image-format bits. */
enum { SH_FS_LATE_DEPTH = 1u, SH_FS_CAPTURE_SHIFT = 1, SH_FS_VARYING_SHIFT = 4, SH_FS_CONFIG_MASK = 0xFFFFFFu };
/* ShaderInfo.varying, a fragment program's key from SH_FS_VARYING_SHIFT up of those fields. A host GPU that clips a
   huge primitive (AMD, Intel, Arm) interpolates the inputs of the clipped vertices with less precision than the
   position, where the console interpolates the vertices' own values: a generic holding the position, divided by its
   w, misses the fragment's pixel by a pixel or more, and the depth a program fetches there is a neighbour's (Eden's
   position_varying_pass.cpp, GPL-3.0-or-later: John and Amicuchu's finding). Its low 2 bits name the pass that
   makes up for it.
   SH_VARYING_POSITION, the position pass: up to SH_VARYING_POSITIONS perspective inputs the vertex stage writes as
   its position (pos_out_mask), 1 + each one's generic in 6 bits from bit 2 up. Their x and y over w read as the
   fragment's own place in clip space, from gl_FragCoord and the draw's viewport (shader_frag_ndc), and their w over
   w as 1.
   SH_VARYING_BARYCENTRIC, the per-vertex pass, which costs GPU time on every draw it changes and is for the huge
   primitives alone: every generic of smooth_in_mask comes to the fragment program as its three vertices' values
   (PerVertexKHR, VK_KHR_fragment_shader_barycentric), and so does the position, in the free generic SH_VARYING_SLOT
   names (the vertex program's position_copy). The program interpolates them with the fragment's own weights among
   the three positions (shader_frag_weights), in 32-bit floats: a fraction of a pixel off on the largest primitives,
   so the position inputs, up to two of them from bit 7 up, still read the position pass's exact value.
   SH_VARYING_GEOMETRY, the per-vertex pass on a device without that extension: a geometry program made for the draw
   (vk/varying_geometry.c) hands the fragment program the same values as flat inputs. The three positions go in the
   generics from SH_VARYING_SLOT on; each generic of the pass keeps its first vertex's value, and its second and
   third vertices' go in the next two free generics, in the generics' order (shader_varying_copy) */
enum { SH_VARYING_POSITION = 0, SH_VARYING_BARYCENTRIC = 1, SH_VARYING_GEOMETRY = 2 };
#define SH_VARYING_SLOT(varying) ((varying) >> 2 & 31)
#define SH_VARYING_POSITIONS 3
static inline u32 shader_varying_positions(u32 generics) {
    u32 key = 0;
    for (u32 g = 0, k = 0; g < 32 && k < SH_VARYING_POSITIONS; g++)
        if (generics >> g & 1) key |= (g + 1) << (2 + 6 * k++);
    return key | SH_VARYING_POSITION;
}
static inline u32 shader_varying_per_vertex(u32 pass, u32 slot, u32 positions) {
    return pass | slot << 2 | (shader_varying_positions(positions) >> 2 & 0xFFF) << 7;
}
/* SH_VARYING_GEOMETRY: the generic that holds vertex 1 + k's value (k 0 or 1) of the pass's generic g, per_vertex
   the generics the pass takes and slot the first of the position's three; 32 and up when the generics run out */
static inline u32 shader_varying_copy(u32 per_vertex, u32 slot, u32 g, u32 k) {
    u32 before = 0;
    for (u32 i = 0; i < g; i++) before += per_vertex >> i & 1;
    return slot + 3 + 2 * before + k;
}
static inline u32 shader_varying_position_mask(u32 varying) {
    u32 generics = 0, first = (varying & 3) == SH_VARYING_POSITION ? 2 : 7;
    for (u32 at = first; at + 6 <= 2 + 6 * SH_VARYING_POSITIONS; at += 6)
        if (varying >> at & 63) generics |= 1u << ((varying >> at & 63) - 1);
    return generics;
}
/* ShaderInfo.tex_query_hint in a graphics key's words (vk_shader_get's mask words 14 to 19: 3 bits a slot, the 64
   slots in 6 words), and back. A 1D header's hint (1) goes as none: its query is the 2D slot's, a texel high, as the
   translation binds 1D textures */
#define SH_QUERY_WORDS 6
static inline void shader_query_hint_pack(const u8 hint[SH_MAXTEX], u32 words[SH_QUERY_WORDS]) {
    for (int i = 0; i < SH_QUERY_WORDS; i++) words[i] = 0;
    for (int k = 0; k < SH_MAXTEX; k++) {                       /* a slot's 3 bits may straddle two words */
        u64 v = hint[k] > 1 && hint[k] <= 8 ? hint[k] - 1u : 0; /* 1 to 7: hints 2 to 8 */
        int at = 3 * k;
        v <<= at % 32;
        words[at / 32] |= (u32)v;
        if (at / 32 + 1 < SH_QUERY_WORDS) words[at / 32 + 1] |= (u32)(v >> 32);
    }
}
static inline void shader_query_hint_unpack(const u32 words[SH_QUERY_WORDS], u8 hint[SH_MAXTEX]) {
    for (int k = 0; k < SH_MAXTEX; k++) {
        int at = 3 * k;
        u64 w = words[at / 32] | (at / 32 + 1 < SH_QUERY_WORDS ? (u64)words[at / 32 + 1] << 32 : 0);
        u32 v = (u32)(w >> (at % 32)) & 7;
        hint[k] = v ? (u8)(v + 1) : 0;
    }
}
#define SH_DC_COLOR_MAX  10 /* slots tex_dc_color_funcs has room for */
#define SH_MINMAX_SLOTS    15 /* slots a fragment program's key has room for in tex_minmax_mask (vk/pipeline.c) */
/* the words of a shader's key (vk_shader_get's mask). A fragment program's words 26 and 27 are its predraw_slots */
#define SH_KEY_WORDS       28
/* the slots a pre-draw capture serves at most (ShaderInfo.predraw_slots): its stamp image and a side image for each,
   in the fragment stage's storage image bindings after the program's own */
#define SH_PREDRAW_MAX     7
/* Each stage has a descriptor set (shader_vk_set), its bindings grouped by kind. */
#define SNX_VKB_CB       0                         /* 18 constant buffers */
#define SNX_VKB_SSBO     18                        /* 16 global memory buffers */
#define SNX_VKB_TEX      34                        /* SH_MAXTEX combined image samplers */
#define SNX_VKB_IMG      (SNX_VKB_TEX + SH_MAXTEX) /* 8 storage images (compute, vertex, fragment) */
#define SNX_VKB_RS       (SNX_VKB_IMG + 8)         /* fragment: 1 / the resolution scale (SNX_RS) */
#define SNX_VKB_FMT      (SNX_VKB_RS + 1)          /* compute: the images' format classes (SNX_FMT) */
#define SNX_VKB_SMAP     (SNX_VKB_FMT + 1)         /* graphics: storage buffer page indices for aliased bindings */
/* compute, the same binding, which no compute program reads otherwise: the write log the program's stores record their
   bytes in (gbuf_mark, SH_WLOG_*). With the GPU mirror, a pass after the dispatch puts the log's bits in the mirror's
   mask (vk/mirror.c vk_mirror_fold) */
#define SNX_VKB_WPAGES   SNX_VKB_SMAP
/* compute, the fragment program's binding, which no compute program has otherwise: the windows of its pointer tables
   (SH_GBUF_TABLE), a uniform buffer of 16 vec4 of words, one for each global buffer slot: the low and high words of
   the window's base and its length in bytes */
#define SNX_VKB_MBASE    SNX_VKB_RS
/* The write log: for each logged global buffer (ShaderInfo.gbuf_mark), a part of SH_WLOG_PART words. Its first
   SH_WPAGE_SLOT words are flags, word j set to 1 by any store to the 4 KiB window j of the binding; then a bit for each
   byte of each window, SH_WLOG_MASK words a window, bit b of word k of window j standing for byte j * 4096 + k * 32 +
   b, set by the store that writes that byte. A store past the windows sets no bit. Last, SH_WLOG_COARSE words, word g
   set to 1 by any store that sets a flag of windows g * 64 to g * 64 + 63. The flags are an index, so that reading
   and clearing the log costs the windows written, not the windows bound, and the coarse words are an index of the
   flags: the clear reads 64 of them, not 4096 flags (writelog.c's vk_wlog_unref) */
#define SH_WPAGE_SLOT    4096u /* the windows of a global buffer: 16 MiB, the most vk_gbuf_desc binds */
#define SH_WLOG_MASK     128u  /* the mask words of a window: a bit for each of its 4096 bytes */
#define SH_WLOG_COARSE   (SH_WPAGE_SLOT / 64u) /* the coarse words of a part, after its masks */
#define SH_WLOG_PART     (SH_WPAGE_SLOT * (1u + SH_WLOG_MASK) + SH_WLOG_COARSE)
#define SNX_VKB_ROOT     (SNX_VKB_SMAP + 1)      /* an Ounce program's root tables, banks 24 to 31 (SH_ROOT_BYTES) */
#define SNX_VKB_IMGBUF   (SNX_VKB_ROOT + 1)      /* 8 buffer images (compute, vertex, fragment) */
#define SNX_VKB_BLEND    SNX_VKB_IMG             /* fragment: ordered blend uses IMG+nimg, after the guest images */
#define SNX_VKB_CAPTURE  (SNX_VKB_IMGBUF + 8)    /* fragment: sparse capture tile flags and dispatch list */
/* A task program's payload and the mesh groups it launches, for the compute-task path: a flat array of words, a slot of
   payload_stride words for each task workgroup, then a count of each, then the indirect mesh draw's record
   (sm86.h's sm86_mesh_task_cap) */
#define SNX_VKB_MESHBUF  (SNX_VKB_CAPTURE + 1)
/* An Ounce program's per-draw block (a storage buffer the program only reads): the draw's pc[] words (SNX_DRAW_WORDS),
   which the renderer copies into the frame's staging ring in place of the per-draw push constants. The binding is a
   window of the ring's chunk (SNX_DRAW_WINDOW), and the push constant word 0 is where the draw's block starts in that
   window, in 16-byte units. Every graphics stage reads its words there. A buffer before the texture arrays, which are
   the last bindings: a layout with no arrays leaves out those at the end (pipeline.c) */
#define SNX_VKB_DRAW     (SNX_VKB_MESHBUF + 1)
#define SNX_VKB_TEXARRAY (SNX_VKB_DRAW + 1)      /* up to SNX_TEX_ARRAY distinct indexed handles */
#define SNX_VKB_TEXFUNCS (SNX_VKB_TEXARRAY + 1)  /* their depth compare functions */
#define SNX_VKB_TEXDEPTH (SNX_VKB_TEXFUNCS + 1)  /* their depth views */
#define SNX_VKB_TEXMAP   (SNX_VKB_TEXDEPTH + 1)  /* table and element to compact descriptor index */
#define SNX_VKB_END      (SNX_VKB_TEXMAP + 1)    /* one past the last binding */
/* Transform feedback by stores (g_spirv_translate.xfb_stores), in the global buffer slots after a program's own (at
   most SNX_XFB_GBUF_MAX): the parameters (first vertex, first instance, vertices an instance and a draw capture), then
   the 4 buffers from where the capture starts */
#define SNX_XFB_GBUF_MAX   11
#define SNX_VKB_XFB_PARAMS (SNX_VKB_SSBO + SNX_XFB_GBUF_MAX)
#define SNX_VKB_XFB        (SNX_VKB_XFB_PARAMS + 1)
/* The global buffer slot a compute program's shared memory moves to (ShaderInfo.shared_spill): the last, so a program
   that binds all 16 of its own can't */
#define SH_SHARED_SPILL    15
/* An indexed texture loads its handle with an LDC whose address has a register in it: one of SNX_TEX_ARRAY handles
   from cbuf_off on, each (1 << shift) bytes after the last, with the shift in bits 4-7 of ShTex.flags. */
#define SNX_TEX_ARRAY    256
/* An Ounce program reads its root tables (push constants) as banks 24 to 31: 8 tables of 256 bytes, which the
   renderer binds as one uniform buffer, table t at 256 t */
#define SH_ROOT_BANK     24
#define SH_ROOT_TABLES   8
#define SH_ROOT_TABLE    256
#define SH_ROOT_BYTES    (SH_ROOT_TABLES * SH_ROOT_TABLE)
#define SNX_TEX_INDEXED  4
/* With cb_windows: the push constant bytes of the constant buffers' window offsets, three uvec4 a stage (the vertex
   stage's, then the fragment stage's): bank b's offset in 16-byte units is the 16 bits at (b & 1) * 16 of word b / 2.
   Past the 128 bytes of the push block that every pipeline layout had, which the device has 256 of where they're on */
#define SH_PUSH_CB_WINDOW    128
#define SH_PUSH_CB_WINDOW_FS 176
#define SH_PUSH_BYTES_WINDOWS 224
/* With cb_bda, in place of the windows' offsets: the device address of each graphics stage's constant buffer table, a
   u64 at this byte plus 8 times the stage's set (shader_vk_set). The table has SH_CB_TABLE_ENTRY bytes for each bank:
   the bank's address (u64), its guest size in bytes (u32) and a zero word, which a read past the size reads */
#define SH_PUSH_CB_TABLE        128
#define SH_CB_TABLE_ENTRY       16
#define SH_CB_TABLE_BYTES       (18 * SH_CB_TABLE_ENTRY)
/* With tex_table: the window offsets (16-byte units) of the vertex and fragment programs' texture words, x and y of the
   uvec4 at this byte, and the push block's size */
#define SH_PUSH_TEX_WORDS       224
#define SH_PUSH_BYTES_TABLE     240
/* With cb_address, a Maxwell program's push: where its per-draw block starts in its window (SNX_VKB_DRAW, in 16-byte
   units), z of the same uvec4. An SM86 program pushes that place alone, at byte 0 */
#define SH_PUSH_BLOCK_AT        (SH_PUSH_TEX_WORDS + 8)
/* With descriptor heaps (ShCaps.block_heaps), a Maxwell program's block place: the free word after the fragment stage's
   18 bank offsets, y of the uvec4 at 208. The heaps take the bytes from SH_PUSH_BLOCK_AT for the third stage set's
   table address (descriptor_heaps.h vk_descriptor_heap_push_at), and the device has only 256 bytes of push data */
#define SH_PUSH_BLOCK_AT_HEAPS  (SH_PUSH_CB_WINDOW_FS + 36)
/* The per-draw block of SNX_VKB_DRAW: the push constants' words of a draw (pc[SH_PUSH_BYTES_TABLE / 4]). The window
   that the binding gives is at most SNX_DRAW_WINDOW bytes (a ring chunk, vk_stage_chunk), which a program declares
   whole, so that each block the push word 0 names is inside the declared array */
#define SNX_DRAW_WORDS  (SH_PUSH_BYTES_TABLE / 4)
#define SNX_DRAW_WINDOW (16u << 20)
/* The texture table (ShCaps.tex_table): one descriptor set after the stages' (table_set), images at binding 0 and
   samplers at binding 1. A vertex or fragment program reads its words, one for each plain texture slot, from a window
   of the staging ring at SNX_VKB_TEXWORDS, the binding only compute programs use otherwise */
#define SNX_VKB_TEXWORDS        SNX_VKB_FMT
/* The pool map as a program reads it (ShCaps.pool_map), u32 words, little-endian, by word index from the map's start.
   A version of the map is a header at word h (SH_DRAW_MAP + 2): word h + SH_MAP_TIC_DIR holds the word index of the
   TIC directory, word h + SH_MAP_TSC_DIR that of the TSC directory. Entry p of a directory is the word index of page
   p: the records of indices 256 p to 256 p + 255. A TIC record is SH_MAP_TIC_WORDS words: 16 bits for each view class
   (SH_MAP_CLASS_*), the view's slot in the texture table's images, two a word, low half first; then a word of flags
   (SH_MAP_FLAG_*), and words kept for later. A TSC record is SH_MAP_TSC_WORDS words of 16-bit sampler slots: the
   plain sampler and the depth compare one, then the nearest one of an integer texture and the guest-size one.
   Image slot 0 and sampler slot 0 (SH_MAP_NULL) are the renderer's null texture and default sampler, which a handle
   past the pools' limits reads. A directory holds a page for every index to its pool's limit, so a read of index 0
   is always in the map. Pages, directories and headers are written once and never changed while a draw may read
   them: a change makes new pages and a new directory and header, and the draws after it name the new header */
/* ShaderInfo.tex_table's bit of a program that finds the view and sampler slots of its plain texture slots in the pool
   map, by the handle its constant buffer holds, not in the draw's texture words (a bit of a field the program has,
   so that ShaderInfo's size, which the shader cache's key holds, stays) */
#define SH_TEX_TABLE_MAP        2u
#define SH_MAP_TIC_DIR          0u
#define SH_MAP_TSC_DIR          1u
#define SH_MAP_PAGE_SHIFT       8u
#define SH_MAP_TIC_WORDS        8u
#define SH_MAP_TSC_WORDS        2u
#define SH_MAP_NULL             0u
enum { SH_MAP_CLASS_2D, SH_MAP_CLASS_2D_ARRAY, SH_MAP_CLASS_3D, SH_MAP_CLASS_CUBE, SH_MAP_CLASS_CUBE_ARRAY,
       SH_MAP_CLASS_MS, SH_MAP_CLASS_MS_ARRAY, SH_MAP_CLASSES };
/* the view class of a plain slot's record (SH_MAP_CLASS_*), by its type, array and multisample bits */
static inline u32 shader_map_class(const ShTex* t) {
    if (t->flags & 2) return t->array ? SH_MAP_CLASS_MS_ARRAY : SH_MAP_CLASS_MS;
    if (t->type == 2) return SH_MAP_CLASS_3D;
    if (t->type == 3) return t->array ? SH_MAP_CLASS_CUBE_ARRAY : SH_MAP_CLASS_CUBE;
    return t->array ? SH_MAP_CLASS_2D_ARRAY : SH_MAP_CLASS_2D;
}
/* whether the pool map can give slot t's view and sampler: a plain slot, its handle one word of a constant buffer */
static inline int shader_map_plain(const ShTex* t) {
    return !(t->flags & (SNX_TEX_INDEXED | SNX_TEX_MEMORY)) && !t->bl2;
}
/* the constant buffer of a Maxwell program's bound texture handles where it reads the pool map: the bank that the NVN
   front end binds (nvn_draw.c's tex_bank). The renderer gives no map to a draw of another bank (DsBindings.tex_bank) */
#define SH_MAP_BOUND_BANK       2u
#define SH_MAP_FLAGS_WORD       4u      /* the record's word of flags */
#define SH_MAP_FLAG_INT         1u      /* the format's numbers are integers */
#define SH_MAP_FLAG_SINT        2u      /* signed ones */
#define SH_MAP_FLAG_UNNORMALIZED 4u     /* the header takes coordinates in texels */
#define SH_MAP_FLAG_SCALED      8u      /* a target at the resolution scale */
/* Where the map is: the per-draw block's words SH_DRAW_MAP on (after the push constants' SNX_DRAW_WORDS, so a draw
   that reads the map stages SH_DRAW_BYTES_MAP bytes): the map's device address, low and high (an SM86 program reads
   the map only where it reads its global memory by address, ShCaps.gbuf_address); the word index of the version's
   header; the TIC
   limit (the pool's last index, bits 0-19) and the TSC limit (bits 20-31); then for the vertex stage and for the
   fragment stage the 64 bits (two words, low first) of the plain slots that take the draw's texture words, not the
   map: those whose record the draw could not use */
#define SH_DRAW_MAP             SNX_DRAW_WORDS
#define SH_DRAW_MAP_HEADER      (SH_DRAW_MAP + 2u)
#define SH_DRAW_MAP_LIMITS      (SH_DRAW_MAP + 3u)
#define SH_DRAW_MAP_WORDS_VS    (SH_DRAW_MAP + 4u)
#define SH_DRAW_MAP_WORDS_FS    (SH_DRAW_MAP + 6u)
#define SH_DRAW_BYTES_MAP       ((SH_DRAW_MAP + 8u) * 4u)
/* With cb_sizes: the per-draw block's words SH_DRAW_CB_SIZES on (after the map's), 9 words for the vertex stage and 9
   for the fragment stage, two banks a word: bank b's guest size in 4-byte words (16384 for 64 KiB, and for a bank that
   binds alone, whose descriptor's range ends it) in the 16 bits at (b & 1) * 16 of word b / 2. A read of a word at
   that size or past it is 0, as the console's past a bank's size */
#define SH_DRAW_CB_SIZES        (SH_DRAW_MAP + 8u)
#define SH_DRAW_CB_SIZES_FS     (SH_DRAW_CB_SIZES + 9u)
#define SH_DRAW_BYTES_SIZES     ((SH_DRAW_CB_SIZES + 18u) * 4u)
/* With cb_address: the per-draw block's words SH_DRAW_CB_BASE on (after the sizes), 36 words for the vertex stage and
   36 for the fragment stage: bank b's device address in words 2 * b (low) and 2 * b + 1 (high). Only the banks that the
   stage's program reads have theirs */
#define SH_DRAW_CB_BASE          (SH_DRAW_CB_SIZES + 18u)
#define SH_DRAW_CB_BASE_FS       (SH_DRAW_CB_BASE + 36u)
#define SH_DRAW_BYTES_BASES      ((SH_DRAW_CB_BASE + 72u) * 4u)
/* with draw_index: a block's place after the last's in a run, in 16-byte units, and the generic that carries the
   block's place from the vertex program to the fragment program */
#define SH_DRAW_STRIDE         ((SH_DRAW_BYTES_BASES + 15u) / 16u)
/* 24, not 31: the built-in outputs count in maxVertexOutputComponents too, and 31 with the position was past 128.
   The place is a float there, converted at each end (exact: it is below 2^20, SNX_DRAW_WINDOW in 16-byte units; a
   bitcast gives denormals, which a driver can flush). A program that writes the generic itself writes a float vec4,
   and a u32 input over a float output breaks the interface match of the two stages */
#define SH_DRAW_INDEX_LOCATION 24u
#define SNX_TABLE_IMAGES        65536u
#define SNX_TABLE_SAMPLERS      4096u
#define SNX_TABLE_SAMPLER_SHIFT 20
/* With gbuf_address, a stage's record in the words' window: for each of 16 global buffer slots its address (low,
   high) and length in bytes and a word unused, then a scratch word's address, where an access past a slot's length
   goes. The texture words follow */
#define SH_RECORD_GBUF          68u
#define SH_RECORD_SCRATCH       64u
/* With vertex_fetch, a vertex program's record holds the generic attributes it fetches (ShaderInfo.fetch_attrs)
   after the global buffers, in the order of their numbers, SH_ATTR_WORDS words an attribute: the address of its first
   element (low, high), the bytes from there to the end of its stream (0: no data), its format, packed with the
   SH_ATTR_ fields, and its instance divisor (the 3D engine's divisor has 32 bits). The texture words follow them, at
   SH_RECORD_FETCH_TEX of the count. A fragment program's texture words stay at SH_RECORD_GBUF. Only the attributes
   the program reads take words: a draw writes the record whole, and 32 of them were 160 words a draw */
#define SH_RECORD_ATTR          68u
#define SH_ATTR_WORDS           5u
#define SH_RECORD_FETCH_TEX(n)  (SH_RECORD_ATTR + SH_ATTR_WORDS * (u32)(n))
#define SH_RECORD_FETCH_MAX     SH_RECORD_FETCH_TEX(32)
#define SH_ATTR_STRIDE_MASK     0xFFFu /* bits 0-11: the stream's stride in bytes */
#define SH_ATTR_SIZE_SHIFT      12     /* bits 12-17: the 3D engine's size code */
#define SH_ATTR_TYPE_SHIFT      18     /* bits 18-20: 1 snorm, 2 unorm, 3 sint, 4 uint, 5 uscaled, 6 sscaled, 7 float */
#define SH_ATTR_BGRA            (1u << 21) /* the first and third components swap */
#define SH_ATTR_CONSTANT        (1u << 22) /* no data: 0, 0, 0, 1 */
/* an element each divisor (its last record word) instances, not each vertex */
#define SH_ATTR_INSTANCED       (1u << 23)
/* A Maxwell vertex module that fetches declares a specialization constant for each attribute it fetches, SpecId
   SH_SPEC_FETCH + the attribute's number: SH_FETCH_KNOWN with the format fields of the attribute's record word
   (SH_ATTR_FORMAT_MASK: its size code, type, BGRA, constant and instanced) where the pipeline names its format
   (vk/pipeline.c, PipeKey.vs_fetch), so that the driver compiles the fetch of that format alone, as a device's
   vertex input does it; 0, the default, for a pipeline that names none, whose program takes each draw's format from
   the record. As the record's word alone the format is a value the program computes with for every vertex: every
   format's decode ran, and the last selects chose one (2,968 instructions in the median vertex program of one
   game's world, 274 where the device fetched) */
#define SH_SPEC_FETCH           32u
#define SH_SPEC_FETCH_DECLARED  (1u << 31) /* ShaderInfo.spec's mark of a module that declares them */
#define SH_FETCH_KNOWN          (1u << 31)
#define SH_ATTR_FORMAT_MASK     0x00FFF000u
/* Device capabilities the renderer sets before translating, and the values offline translation takes. A 1-bit
   field holds 0 or 1: a mask goes in through a test (!= 0), or its bit is lost */
typedef struct {
    /* sampled image arrays indexed per invocation (non-uniform indexing) */
    unsigned texture_arrays : 1;
    /* the elements of each of those arrays: SNX_TEX_ARRAY, or fewer where the device binds fewer combined image
       samplers (vk_pipeline_init, vk/texture_arrays.h); a test may set fewer before the renderer starts */
    u32 tex_array;
    /* constant buffers from this slot up are read-only storage buffers, on a device with fewer uniform buffers a stage
       than the 18 slots and the renderer's own need (18: none) */
    u32 uniform_cbufs;
    /* each graphics stage's textures in a set of their own, five after its buffers' (shader_vk_tex_set): a draw that
       binds the same textures keeps that set while its constant buffers change (vk/render.c stage_set_) */
    unsigned split_sets : 1;
    /* a vertex or fragment program reads its uniform constant buffers through windows of the renderer's staging ring:
       each bank's offset into its window comes from push constants (SH_PUSH_CB_WINDOW), so a draw that writes new
       constants keeps its buffer set (vk/render.c stage_set_) */
    unsigned cb_windows : 1;
    /* with cb_windows, a Maxwell graphics program reads its constant buffers by device address: its stage's table
       (SH_PUSH_CB_TABLE) holds each bank's address and guest size, and a read past the size gives 0, as the console's
       GPU does. No descriptor is bound for a bank, and a draw binds no constant buffer (vk/render.c cb_table) */
    unsigned cb_bda : 1;
    /* with cb_windows, an SM86 vertex or fragment program reads 0 past each windowed bank's guest size, which the
       per-draw block gives (SH_DRAW_CB_SIZES): a bank that the guest binds shorter than the program can read takes a
       window too, where its window holds the ring's next bytes past it. Descriptor buffers and heaps take it: they have
       no dynamic uniform buffers for those banks, and each new offset was a new table */
    unsigned cb_sizes : 1;
    /* with cb_windows, an SM86 vertex or fragment program reads each bank below uniform_cbufs by device address: the
       bank's base is in the per-draw block (SH_DRAW_CB_BASE), its size there (SH_DRAW_CB_SIZES) bounds the reads, and no uniform buffer is
       bound for it (docs/dev/gpu-draw-path.md, step 3) */
    unsigned cb_address : 1;
    /* with cb_address and descriptor heaps, a Maxwell program reads its block's place at SH_PUSH_BLOCK_AT_HEAPS, not
       at SH_PUSH_BLOCK_AT */
    unsigned block_heaps : 1;
    /* with cb_address, an SM86 vertex program finds its per-draw block at push.x plus DrawIndex blocks
       (SH_DRAW_STRIDE), so that one indirect draw can draw a run of draws whose blocks follow each other
       (docs/dev/gpu-draw-path.md, step 5). It writes where the block starts to generic SH_DRAW_INDEX_LOCATION, flat, and
       a fragment program reads its block there where SH_SPEC_DRAW_VARYING is 1: a pipeline with no stage between the
       two. Elsewhere the fragment program reads push.x */
    unsigned draw_index : 1;
    /* with cb_windows, an SM86 vertex or fragment program's plain textures come from the texture table at set
       table_set, by the words the renderer gives each draw (SH_PUSH_TEX_WORDS), not from its stage's set */
    unsigned tex_table : 1;
    u32 table_set;
    /* with tex_table, an SM86 vertex or fragment program's plain texture slots (a handle in one word of a constant
       buffer) take their view and sampler slots from the pool map (SH_MAP_*): docs/dev/draw-cost.md, item 7 */
    unsigned pool_map : 1;
    /* with tex_table, an SM86 vertex or fragment program reads its global memory by device address: each slot's
       address and length are words of the draw's record (SH_RECORD_GBUF), not a storage buffer descriptor */
    unsigned gbuf_address : 1;
    /* with gbuf_address and draw parameters, an SM86 vertex program fetches its own generic attributes by device
       address, from the words of its record (SH_RECORD_ATTR): the draw binds no vertex buffers and sets no vertex
       input */
    unsigned vertex_fetch : 1;
    /* tessellation and geometry programs may write the point size (shaderTessellationAndGeometryPointSize) */
    unsigned stage_point_size : 1;
    /* vertex and tessellation programs may write the layer (shaderOutputLayer, the ShaderLayer capability); without it
       their layer writes go away (layer 0). 1 offline */
    unsigned output_layer : 1;
    /* ViewportIndex output: bit 0 vertex/evaluation, bit 1 geometry. 3 offline. */
    int viewport_index;
    /* the Geometry capability, for fragment programs reading Layer or PrimitiveId */
    unsigned geometry : 1;
    unsigned geometry_streams : 1;
    unsigned geometry_streams_lines_triangles : 1;
    /* shaderFloat16, which fp16 texture results need. 1 offline */
    unsigned float16 : 1;
    /* shaderFloat64, which SM86's directed rounding keeps its exactness with. 1 offline: a device without doubles
       rounds those operations as its floats do, as Round to Nearest, and the shader still runs (Apple's GPUs have no
       doubles) */
    unsigned float64 : 1;
    /* shaderResourceMinLod: fragment TEX.LC uses the MinLod image operand. 1 offline. */
    unsigned resource_min_lod : 1;
    /* maintenance8 permits a runtime Offset operand on texture samples. 0 for portable offline output. */
    unsigned dynamic_texture_offsets : 1;
    /* Exact native half conversion: bit0 controls16, bit1 also controls64 for linked host modes. */
    int half_rounding;
    /* bit 0 for OpConvertSToF, bit 1 for OpConvertUToF: the driver's conversion of a 32-bit integer to a 32-bit float
       truncates (extension_bans.txt), and I2F.F32 of a 32-bit integer converts its halves and adds them
       (spv_emit_int_to_f32_nearest), rounding to nearest as the console does. 0 offline */
    int i2f_nearest;
    /* shaderDrawParameters: a vertex program's instance ID is InstanceIndex less BaseInstance, which an indirect draw's
       arguments set on the GPU. 1 offline */
    unsigned draw_parameters : 1;
    /* no VK_EXT_transform_feedback but vertex stores: vertex programs store what is captured (SNX_VKB_XFB). 0 offline
       */
    unsigned xfb_stores : 1;
    /* quad operations in fragment programs (the subgroup's QUAD bit): SHFL within a quad reads its helper lanes. 1
       offline */
    unsigned quad : 1;
    /* quad operations in compute programs (the QUAD bit, compute among the subgroup stages): an SM86 HMMA reads its A
       fragments from the lane's own quad with them, a DPP move on AMD where a shuffle goes through LDS. 1 offline */
    unsigned quad_compute : 1;
    /* VK_VALVE_shader_mixed_float_dot_product's shaderMixedFloatDotProductFloat16AccFloat32, with shaderFloat16: an
       SM86 HMMA sums each pair of f16 products into its f32 accumulator with one OpFDot2MixAcc32VALVE (v_dot2_f32_f16
       on AMD) instead of unpacking both pairs to f32. 0 offline */
    unsigned mixed_dot : 1;
    /* The hmma_f16 setting: an SM86 HMMA's products and their sum in half floats, two products to an OpFma where the
       f32 sum takes two instructions, for a device whose driver offers no matrix unit (every MoltenVK so far). Its
       results are about 1e-3 off the console's f32 sum; 0, the default, is the f32 sum the console's tensor core keeps
       */
    unsigned hmma_f16 : 1;
    /* VK_KHR_cooperative_matrix's product of f16 A and B into an f32 accumulator in subgroup scope, in compute,
       with the Vulkan memory model (vulkanMemoryModel, vulkanMemoryModelDeviceScope) and compute subgroups of 32 that
       a pipeline can require: the device's maxComputeSharedMemorySize, else 0. An SM86 compute program's HMMAs are
       then each one or more OpCooperativeMatrixMulAddKHR on fragments staged in shared memory after the program's
       (sm86_translate.c's hmma_coop), on the shapes hmma_coop_shapes gives it, where they fit in that size. 0 offline
       */
    int hmma_coop;
    /* how a fragment program reads its fragment's size (an SM86 S2R of system register 0x84), as the device reads an
       Ounce's shading rate image (vk/shading_rate.c): SH_RATE_NV, FragmentSizeNV of SPV_NV_shading_rate;
       SH_RATE_KHR, ShadingRateKHR of SPV_KHR_fragment_shading_rate; SH_RATE_NONE, 1x1, as each pixel is shaded */
    int shading_rate;
#define SH_RATE_NONE 0
#define SH_RATE_NV   1
#define SH_RATE_KHR  2
    /* The cooperative matrix shapes a device offers, the bits of hmma_coop_shapes: an SM86 HMMA's exact 16x8x16
       (.16816) and 16x8x8 (.1688), a 16x16x16 whose spare 8 columns a .16816 drops or whose spare 8 rows a .1688 pads
       with zeros, and Metal's simdgroup_matrix 8x8x8, which takes four products a .16816 and two a .1688. An empty
       mask is no cooperative matrix. vk/device.c reads them; sm86_translate.c's hmma_coop picks the best for one HMMA
       */
#define SH_COOP_16x16x16 (1u << 0)
#define SH_COOP_16x8x16  (1u << 1)
#define SH_COOP_16x8x8   (1u << 2)
#define SH_COOP_8x8x8    (1u << 3)
    u32 hmma_coop_shapes;
    /* an SM86 HMMA off the cooperative matrices gathers its B fragment in pairs of lanes 4 apart, which multiply by the
       same 16 words of it: each shuffles in half of them and takes the other half from its pair with a xor of 4
       (sm86_translate.c's hmma). RADV with subgroups of 32 (GFX10 on): half of the B permutes through LDS become DPP
       moves. 0 offline */
    unsigned hmma_pairs : 1;
    /* an SM86 HMMA off the cooperative matrices forms each product in the lane that holds its A pair (A-stationary,
       sm86_translate.c's hmma_astat): a lane fetches only B's 16 words (by shuffles, or through the warp's slot with
       hmma_stage), and the partial sums meet by a butterfly of 12 xor shuffles. ucas's mma found it, proved over the
       32 lanes. 0 offline */
    unsigned hmma_astat : 1;
    /* an SM86 LDSM's transposed gather (LDSM.T) reads each 16-bit element with a 32-bit shared load plus a shift and
       a mask (g_spirv_translate's default). With this flag it loads the 16 bits directly (a narrow shared load,
       Google's mixed-input trick), placing each half where the fragment wants it without the shift and mask, at the
       cost of narrower LDS reads and of a second u16 view of shared memory that the stores keep in sync. 0 offline:
       the default path */
    unsigned hmma_narrow_lds : 1;
    /* an SM86 HMMA off the cooperative matrices takes A and B from the other lanes through shared memory, a slot a
       warp, where the driver compiles a shuffle whose index differs between lanes into a loop over the distinct indices
       (an "off" line on OpGroupNonUniformShuffle in vk/extension_bans.txt: Turnip, whose Adreno 610 ran the HMMA bench
       35 times faster so, 684.9 ms a dispatch to 19.6). Where the shuffles are the hardware's they stay: staged, an
       Adreno 830 ran 5.4 and an RX 6700 XT 2.2 times slower. The device's maxComputeSharedMemorySize, else 0 (offline)
       */
    int hmma_stage;
    /* The device may flush f16 subnormals (no shaderDenormPreserveFloat16), as Turnip on an Adreno 610 does in
       PackHalf2x16: an SM86 program packs its halves below 2^-14 exactly then (sm86_translate.c's pack_half). 0 offline
       */
    unsigned half_flush : 1;
    /* the most mesh workgroups one task workgroup can launch (maxMeshWorkGroupCount[0] and maxMeshWorkGroupTotalCount,
       the less of them): a task program's count, read from its payload's header, is clamped to it, as a count past it
       is undefined behavior that can hang the GPU. 0 offline: not clamped */
    u32 mesh_tasks_max;
    /* VK_EXT_shader_atomic_float's shaderBufferFloat32AtomicAdd: an SM86 RED.ADD.F32 or ATOMG.ADD.F32 on global memory
       is one OpAtomicFAddEXT, else a compare and exchange loop on the word's bits (sm86_translate.c's atomic_fadd). 0
       offline */
    unsigned float_atomic_add : 1;
    /* the Tessellation capability, which also gives a fragment program PrimitiveId without Geometry */
    unsigned tessellation : 1;
    /* VK_KHR_shader_clock's scopes: bit 0 subgroup, bit 1 device */
    int clock_scopes;
    /* VK_KHR_shader_maximal_reconvergence: a structured program's lanes reconverge where its constructs merge, so one
       whose lanes must reconverge (subgroup operations, barriers, derivatives) takes structured control flow too */
    unsigned maximal_reconvergence : 1;
    /* no render target is scaled (resolution=1) for the whole run: a fragment program's fetches and size queries take
       the guest's texels with no test of the draw's scaled textures, which costs a buffer read and some twenty
       operations in each fetch of a loop. The Metal renderer's: Vulkan keeps its translations between runs, where the
       resolution can change */
    unsigned unscaled : 1;
} ShCaps;
extern ShCaps g_spirv_translate;
/* NVN's draw parameters: its driver writes each draw's base vertex and base instance into constant buffer 0 at these
   offsets, which vertex programs read (an instanced program adds the base instance to its instance ID). An indirect
   draw's are in its record, on the GPU: with draw parameters, a vertex program's reads of these words take
   BaseVertex and BaseInstance where the push constant's z has SH_PUSH_GPU_BASE_VERTEX and SH_PUSH_GPU_BASE_INSTANCE
   set (render.c) */
#define SH_CB0_BASE_VERTEX        0x640u
#define SH_CB0_BASE_INSTANCE      0x644u
#define SH_PUSH_GPU_BASE_VERTEX   1u
#define SH_PUSH_GPU_BASE_INSTANCE 2u
/* An Ounce's indirect mesh draw (DrawMeshTasksIndirect): its first workgroup is in its record, on the GPU. Where the
   push constant's z has this bit, a task program, or a mesh program without one, adds the word at SNX_VKB_RS (a
   uniform buffer the renderer copies the record's first word into, vk/render.c's mesh_indirect) to its workgroup ID in
   place of the push constant's x */
#define SH_PUSH_GPU_MESH_FIRST    4u
/* Why HMMA sums in f32 where hmma_f16 asks for the half sums, the device's lack or better (the log's words), else NULL:
   the mixed dot product takes two products an instruction in f32, and the halves need shaderFloat16 */
const char* shader_hmma_f16_unused(void);
/* the way a compute program's HMMA takes with the flags above, in words for the log, into out (n bytes) */
void shader_hmma_way(char* out, size_t n);
/* The ways an SM86 compute program's HMMA takes off the device's matrix unit, the hmma_mode setting's 1 to 5: each lane
   gathers its A and B words by shuffles; pairs of lanes share B's (hmma_pairs); A and B through a warp's slot of shared
   memory (hmma_stage); each product formed in the lane that holds its A words (hmma_astat), B by shuffles, or through
   the slot. hmma_mode's 0, Auto, takes the one the HMMA bench measures fastest on the device (vk/hmma_pick.c). Only the
   order of the f32 sums differs between them, within hmma's bound; hmma_f16's half sums are no way of these */
enum { SH_HMMA_AUTO, SH_HMMA_GATHER, SH_HMMA_PAIRS, SH_HMMA_STAGED, SH_HMMA_ASTAT, SH_HMMA_ASTAT_STAGED, SH_HMMA_WAYS };
/* each way's name, in the log and in the bench's file: "auto", "gather", "pairs", "staged", "astat", "astat-staged" */
extern const char* const g_shader_hmma_names[SH_HMMA_WAYS];
/* the way of the device's rules, which Auto keeps where the bench cannot run: through shared memory where its driver
   loops for a shuffle whose index differs between lanes (shuffle_loops: an "off" line on OpGroupNonUniformShuffle that
   holds for it), pairs on RADV with subgroups of 32 a pipeline can require (radv_warp32: its xor of 4 is a DPP move
   where a shuffle at any other index is a permute through LDS), else the gather. subgroups: subgroup operations in
   compute, without which no way reads other lanes (the gather) */
int shader_hmma_rule(int subgroups, int radv_warp32, int shuffle_loops);
/* g_spirv_translate.hmma_pairs, hmma_stage and hmma_astat for a way (SH_HMMA_GATHER to SH_HMMA_ASTAT_STAGED), a staged
   one's slots within shared_max, the device's maxComputeSharedMemorySize */
void shader_hmma_take(int way, int shared_max);

/* The HMMA bench (hmma_bench.c): a warp's 32x32 tile as a GEMM's inner loop keeps it. Each of 12 steps loads two A
   fragments (LDSM.4) and four B fragments (two LDSM.T.4) from shared memory and multiplies each A by each B into its
   accumulator, eight HMMA.16816.F32 whose C is that accumulator (RZ in the first step); the sum of the 32 accumulator
   registers is the invocation's output. A workgroup is SH_HMMA_BENCH_LOCAL invocations with SH_HMMA_BENCH_SHARED
   bytes of shared memory, and reads its inputs (SH_HMMA_BENCH_INPUT words, the same for every workgroup) from the
   global address at cbuf 0's SH_HMMA_BENCH_CB_IN and writes a word an invocation at the one at SH_HMMA_BENCH_CB_OUT */
#define SH_HMMA_BENCH_LOCAL  64u
#define SH_HMMA_BENCH_SHARED 4096u
#define SH_HMMA_BENCH_INPUT  (SH_HMMA_BENCH_LOCAL * 16u)
#define SH_HMMA_BENCH_CB_IN  0x20u
#define SH_HMMA_BENCH_CB_OUT 0x28u
#define SH_HMMA_BENCH_STEPS  12u
#define SH_HMMA_BENCH_BYTES  (16u * 256u) /* room for the program's instructions */
/* the program into code (SH_HMMA_BENCH_BYTES), and its length in bytes */
u32 shader_hmma_bench_program(u8* code);
/* the inputs: pairs of f16 of [0.5, 2), either sign, so that no sum is exact and none overflows */
void shader_hmma_bench_inputs(u32* in);
/* The way Auto takes from the bench's microseconds a dispatch of each way (us[way], 0 for one not measured or left
   out): the fastest, but the rule's way while no other is SH_HMMA_PICK_MARGIN percent faster than it, as two ways
   that close are within the bench's noise and the rule's is the one the device's pipelines were made with. The rule's
   way not measured, the fastest; none measured, the rule's */
#define SH_HMMA_PICK_MARGIN 3.0
int shader_hmma_bench_pick(const double* us, int rule);
/* The file that keeps Auto's pick for a device and driver (vk/hmma_pick.c's hmma.<driver>.txt): a comment, then
   "key KEY", "way NAME", "us NAME=US..." and "note TEXT" lines, KEY the bench's version, the driver's version and its
   pipelineCacheUUID. shader_hmma_bench_format writes it into out (n bytes) and returns its length, or 0 when it does
   not fit; shader_hmma_bench_parse gives the way of a file whose key is key, else SH_HMMA_AUTO with why (n bytes):
   another key, no way, a way it does not know */
#define SH_HMMA_BENCH_VERSION 2
size_t shader_hmma_bench_format(char* out, size_t n, const char* key, int way, const double* us, const char* note);
int shader_hmma_bench_parse(const char* text, const char* key, char* why, size_t n);
/* in clip_enable: a later stage before rasterization (tessellation or geometry) follows, and the last one applies
   the depth mode and the clip distances */
#define SNX_SH_NOT_LAST  (1u << 31)
/* in clip_enable, the last stage's: the viewport transform is off (3D register 0x64B), so the position's x and y are
   pixels of the surface clip, which the stage takes to clip space by its width and height (the push constant's w,
   vk/render.c) */
#define SNX_SH_WINDOW_XY (1u << 30)
/* in clip_enable, the last stage's: it gives its position the viewport coordinate swizzle in bits 8-23 before
   clipping, as the 3D engine does (DsViewports.swizzle's fields, shifted by SNX_SH_SWIZZLE_SHIFT): one the viewport
   can't apply (vk/render.c vk_viewport_swizzle_key) */
#define SNX_SH_SWIZZLE       (1u << 29)
#define SNX_SH_SWIZZLE_SHIFT 8
/* the descriptor set of a stage's bindings */
int shader_vk_set(int stage);
#define SHADER_VK_SET_FS 1 /* shader_vk_set(ST_FS): the fragment program's set, in a mesh pipeline too */
int shader_vk_tex_set(int stage);
/* can_flush: how the module gets the console's FP32 flush to zero (FTZ on FADD, FMUL and FFMA). SH_FTZ_EMULATE: a
   test and a select on each such operand and result; SH_FTZ_MODE: the DenormFlushToZero execution mode, in a module
   whose every such instruction flushes; SH_FTZ_NATIVE: neither, on a device that flushes them by itself (vk/ftz_probe.c) */
#define SH_FTZ_EMULATE 0
#define SH_FTZ_MODE    1
#define SH_FTZ_NATIVE  2
/* Translates a program (code, readable up to max_bytes) to SPIR-V: malloc'd words, their count in word_count. NULL
   when the program uses something the translator can't express, with si->unsupported and the reason set. */
u32* shader_to_spirv(const u8* code, u32 max_bytes, int stage, ShaderInfo* si, size_t* word_count, int can_flush,
                     int can_preserve, int can_preserve_f64, int can_subgroup);
u32* shader_compute_to_spirv(const u8* code, u32 max_bytes, ShaderInfo* si, size_t* word_count, int can_flush,
                             int can_preserve);
/* shared_reach.c: one past the highest byte of shared memory a compute program (code, readable up to max_bytes, of
   blocks local[0] x local[1] x local[2]) can touch with LDS, STS, ATOMS and ATOMS.CAS as its translation runs it, 0
   for none, and SH_SHARED_ANY when an address has no bound the walk proves: a value from memory or a constant buffer,
   a loop's counter, a 32-bit product of registers, a call, a jump table or more than 4096 blocks */
#define SH_SHARED_ANY 0xFFFFFFFFu
u32 shader_shared_reach(const u8* code, u32 max_bytes, const u32 local[3]);
/* the shared memory a compute program declares on a device that gives a block device_max bytes, for a launch asking
   for shm: 1 with shm in *size when it fits, or device_max when shader_shared_reach (in *reach) proves no access goes
   past that; 0 when one may, the dispatch then left out */
int shader_shared_fit(const u8* code, u32 max_bytes, const u32 local[3], u32 shm, u32 device_max, u32* size,
                      u32* reach);
/* reads word off (bytes) of constant buffer idx for jump tables, into *out as a host number: 1 when it could. Set by
   whoever translates, NULL offline */
extern int (*g_shader_cb_read)(u32 idx, u32 off, u32* out);
/* Constant buffer words folded into a translation. A program loads most of its constant buffer words at constant
   places (the bank and the offset in the instruction), and its draws mostly find the same words there. Where
   whoever translates sets g_shader_cb_fold, each such load asks it for the word (bank idx, byte off): 1 with the
   word in *out when the translation is to hold it as a constant, which then serves only the draws whose buffers
   hold that word (vk/cb_fold.h); 0 for a load. NULL offline.
   shader_cb_fold_value is which words are worth it, whatever their bank: zero, 1.0f and a whole number up to 255,
   the words a driver drops a multiply, an add or a branch for. Of the loads one game's scene never changed in its
   fragment programs they are a third, and they bring 85% of what all of them would in the instructions RADV
   compiles (docs/layers/gpu/constant-buffer-folds.md) */
extern int (*g_shader_cb_fold)(u32 idx, u32 off, u32* out);
static inline int shader_cb_fold_value(u32 word) { return word < 256 || word == 0x3F800000u; }
/* the translations of a program that fold by value (vk/cb_fold.h, vk_cb_fold_mode): the count past which one more
   costs more translations than it folds words in the draws (the same doc's table) */
#define SH_CB_FOLD_VARIANTS 2u
/* the submits in a row whose first draw of a program's translation found the same words a fold would take before a
   translation that folds them is made, beside the draws: a word that changes from draw to draw makes none (vk/cb_fold.h,
   vk_cb_stable_note) */
#define SH_CB_FOLD_STABLE   4u
/* The programs are SM86 (sm86.h), not Maxwell: an Ounce game's. nvn_direct sets it once, from the game's NVN API
   version, before the game's first draw */
extern int g_shader_sm86;
/* a folder that sm86_debug_dump writes refused SM86 programs to (the sm86_dump setting), NULL for none */
extern const char* g_shader_sm86_dump;
/* the targets of the BRX at word index from its jump table, at most max_targets, or -1 */
int shader_brx_targets(const u64* words, u32 index, u32 count, u32* targets, int max_targets);
/* the program's hash, and its length in bytes in out_len */
u64 shader_hash(const u8* code, u32 max_bytes, u32* out_len);
int shader_absolute_flow(const u8* code, u32 bytes);
/* BRX reaching-definition proof inspects later incoming branches, requiring the complete code window. */
int shader_code_full_window(const u8* code, u32 bytes);
/* The shader corpus (shader_corpus=dir): each translated program's code and ShaderInfo, so tools/snx_shaderc.c
   can translate it again offline. A file only loads into a build with the same ShaderInfo. */
int shader_corpus_save(const char* dir, const u8* code, u32 len, u32 max_bytes, int stage, const ShaderInfo* si,
                       u64 key);
/* malloc'd code, the capture's max_bytes long with zeros past its recorded length, which goes in *max_bytes */
u8* shader_corpus_load(const char* path, u32* max_bytes, int* stage, ShaderInfo* si);
/* VertexA and VertexB as one program, A first; 0 when it doesn't fit */
int shader_merge_dual(const u8* a, const u8* b, u8* out, u32 max_bytes);
#ifdef __cplusplus
}
#endif
#endif
