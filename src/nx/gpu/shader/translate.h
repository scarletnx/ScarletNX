/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* What the files of the SPIR-V translator share (spirv_translate.c the program, the others a part each): the
   emitter's context, the structured flow's state, the accessors of registers, predicates and flags each
   instruction calls, and the helpers one file gives another. Internal to src/nx/gpu/shader/ */
#ifndef SNX_SHADER_TRANSLATE_H
#define SNX_SHADER_TRANSLATE_H
#include "common/utilities/bits.h"
#include "common/utilities/spirv_emit.h"
#include "nx/gpu/shader/translator.h"
#include "nx/gpu/shader/warp_notes.h"
#include <assert.h>
#include <stdlib.h>

enum { VAR_PRED = 255, VAR_FLAG = VAR_PRED + 7, VAR_COUNT = VAR_FLAG + 4 };

typedef struct {
    SpvEmitter emit;
    u32 u32_type, f32_type, f16_type, f64_type, bool_type, zero, true_value, false_value, glsl;
    u32 reg[255];
    /* The registers, predicates and flags (VAR_PRED + p, VAR_FLAG + k) as values in the block being written, so that
       reading one again takes no load and only its last value in the block is stored: the value (0 for a register
       written as reg_alt only, bitcast to its bits when read so), the emitter's block it was read or written in, and
       whether the variable still has to take it. Each is stored before the branch or merge that ends its block
       (shader_var_flush, the emitter's block_end): blocks that follow read the variables. A register's bitcast to another
       32-bit type in the block is reg_alt, of reg_alt_type */
    u32 var_val[VAR_COUNT], var_block[VAR_COUNT], reg_alt[255], reg_alt_type[255];
    u8 var_dirty[VAR_COUNT];
    u8* ftz; /* a bit per id: values with no subnormal (shader_float_ftz's, and reads of registers not tainted) */
    size_t ftz_bytes;
    /* each value's flush in the block it was made in (by id, ftz_of_cap of them): a value read once and used by
       several FTZ instructions is flushed once a block */
    u32 *ftz_of, *ftz_of_block;
    size_t ftz_of_cap;
    /* Registers that may hold a subnormal on the per-instruction FTZ path: written by anything but an FTZ float
       instruction whose result is flushed. A float read of one that isn't is flushed already */
    u8 tainted[256];
    int taint_known;
    int ftz_float; /* the module preserves signed zeros (SignedZeroInfNanPreserve): float_ftz flushes with a float test */
    int soft_ftz_on; /* FTZ instructions flush their operands and results with shader_float_ftz (SH_FTZ_EMULATE's way) */
    /* A pure instruction's guard while it is translated: it runs unguarded and each register, predicate and flag it
       writes keeps its old value where the guard is false, in place of a branch around it. 0 otherwise */
    u32 guard;
    ShNotes* notes; /* NULL but where a lone lane's proof needs them */
    u32 pred[7];
    u32 cc_c, cc_o, cc_z, cc_s;
    u32 cbuf[18], cbuf_pointer[18];
    /* a vertex program's reads of NVN's draw parameters in bank 0 (shader.h SH_CB0_): the push block and pointer type
       whose z says which come from BaseVertex and BaseInstance, and those inputs. 0 when it reads neither */
    u32 dp_push, dp_push_pointer, dp_base_vertex, dp_base_instance;
    /* with cb_windows: the push block, its pointer type to a u32 and the member of its first offsets' uvec4, and the
       banks the offsets are added to (the uniform ones). 0 when the program reads no window */
    u32 cbw_push, cbw_pointer, cbw_member, cbw_banks;
    /* with cb_bda (ShCaps.cb_bda): each used bank's address (u64), guest size and the address of a zero word, loaded
       in the function's first block from its stage's table, and the u64 type. cbb_u64 is 0 when the program doesn't */
    u32 cbb_base[18], cbb_size[18], cbb_zero[18], cbb_u64;
    /* the push block's member at SH_PUSH_TEX_WORDS: x and y the vertex and fragment stages' texture words in their
       window (tex_table), z where the per-draw block starts in its window (SH_PUSH_BLOCK_AT, with cb_address) */
    u32 words_member;
    /* the push member and component of the block's place: z of words_member, or with block_heaps y of the uvec4 at
       SH_PUSH_BLOCK_AT_HEAPS & ~15 */
    u32 place_member, place_comp;
    /* with draw_index (docs/dev/gpu-draw-path.md step 5), a program that reads only z and the words of its push:
       the vertex program's DrawIndex and its output of the block's place, the fragment program's input of it. A run
       of draws then shares one push, and each draw's block is the run's first plus its DrawIndex blocks
       (shader_block_at). 0 for a program that reads its push */
    u32 dx_id, dx_out, dx_in;
    /* a fragment program with dx_in whose code is a function of the block's place (spirv_translate.c's translate):
       the function's parameter, which shader_block_at gives. 0 for a program whose code reads its own place */
    u32 block_place;
    /* shader_block_lane's place and the block (emit.block) it was made in: a block's reads share one */
    u32 lane_place, lane_place_block;
    /* the push block's members' byte offsets, by member (shader_push_read) */
    u32 push_off[10];
    /* with cb_address (docs/dev/gpu-draw-path.md step 3): the banks read by device address (the uniform ones of a
       vertex or fragment program), the per-draw block (SNX_VKB_DRAW) and its pointer type to a u32, the u64 type, and
       1 for a fragment program (its words SH_DRAW_CB_SIZES_FS and SH_DRAW_CB_BASE_FS). 0 for none */
    u32 cba_banks, cba_draw, cba_draw_ptr, cba_u64, cba_fs;
    /* with tex_table: by plain slot, the image table of its kind (0 for a slot with a descriptor of its own), the
       samplers' table, and the draw's words (SNX_VKB_TEXWORDS) and their pointer type to a u32 */
    u32 tbl_images[SH_MAXTEX], tbl_samplers, tbl_words, tbl_words_ptr;
    /* the word of the draw's words where the texture words start: past a fetching vertex program's record
       (SH_RECORD_FETCH_TEX), else 0 */
    u32 tbl_word0;
    /* with pool_map: 1 where the plain slots read the draw's pool map by device address (shader_map_plain), as
       sm86_translate.c's map_slots, but where the draw's own bits (SH_DRAW_MAP_WORDS_VS or _FS) give their words */
    u32 tbl_map;
    /* the last stage before rasterization takes its position's x and y from pixels (SNX_SH_WINDOW_XY), and gives
       it a viewport swizzle (the key's SNX_SH_SWIZZLE and its fields, else 0), in shader_vertex_position_fix */
    int window_xy;
    /* a vertex program's output that takes the position after its fix (ShaderInfo.position_copy), 0 for none */
    u32 position_copy;
    u32 swizzle;
    /* constant buffer words read in the block being written, by bank and offset (a cache: a word that collides is
       read again), and their bitcast to a float, 0 until made. A draw's constant buffers don't change under it */
    struct {
        u32 key, block, word, as_float;
    } cbuf_seen[512];
    /* the bitcasts made in the block being written between 32-bit scalar types, by the value cast (a cache: one that
       collides is cast again): the result and its type. shader_cast notes each both ways, so a value cast back to
       the type it came from is the value it came from */
    struct {
        u32 from, block, to, to_type;
    } cast_seen[512];
    /* the stage's Input variables loaded whole in the block being written, by variable (a cache: one that collides
       is loaded again), and each component taken of that load, 0 until taken. A stage's inputs don't change while it
       runs */
    struct {
        u32 variable, block, value, part[4];
    } input_seen[64];
    u32 scale_buffer, scale_pointer;
    u32 sampler[SH_MAXTEX], sampled_type[SH_MAXTEX];
    u32 tex_index[SH_MAXTEX], tex_map_buffer, tex_map_pointer, active_index;
    u8 tex_table[SH_MAXTEX]; /* indexed texture slot to descriptor table */
    /* an indexed slot's array, the one of its kind, and a shadow kind's array of depth views with their type */
    u32 tex_array[SH_MAXTEX], tex_depth[SH_MAXTEX], tex_depth_type[SH_MAXTEX];
    u32 tex_func_buffer, tex_func_pointer;
    u32 depth_type, depth_sampler; /* the swapped slot's depth type and element, 0 for a kind with no depth views */
    u32 swapped;                   /* 1 + the slot whose sampler is an array element for this instruction */
    u32 image[8], image_type[8];
    u32 gbuf[16], gbuf_pointer, smap, subgroup_lane_input;
    /* a compute program's write log (write_log.c, 0 for none), and its part for each global buffer + 1 (0: none): every
       store and atomic records the bytes it writes there */
    u32 wlog;
    u8 wlog_mark[16];
    int quad; /* quad operations are declared: shader_shfl_quad's SHFL are ones */
    /* A fragment program run as one lane alone, where the stage has no subgroup: its place in its 2x2 quad (x's parity
       in bit 0, y's in bit 1, from FragCoord, as Vulkan groups the pixels of a fine derivative) and, for each axis,
       1.0 where the other pixel of its pair along it comes after it and -1.0 where before (sail/sm53_thread_spirv.h's
       quad_read). 0 in other programs */
    u32 quad_lane, quad_sign[2];
    /* A fragment program with flow discards nothing inside its loop: a KIL or a failed alpha test sets this bool,
       an EXIT ends the loop for the lane, and the lane is discarded after it. A demote or a kill in the loop lets a
       driver drop a quad's remaining helpers from execution while they still hold the loop open: AMD's Windows
       compiler then repeats the loop with no lane left to end it, until the GPU is reset. */
    u32 discarded;
    /* A fragment program with loops: the Function variable that counts the back-edges a lane took (0: none).
       shader_helper_loop_exit reads it */
    u32 helper_rounds;
    u32 blend_end;     /* one final fragment epilogue, reached after all guest control flow and alpha tests */
    /* each slot's texel as its pre-draw capture took it at the program's start (ShaderInfo.predraw_slots), 0 for a slot
       read as usual: shader_predraw_read gives it for the slot's reads */
    u32 predraw[SH_MAXTEX];
    u32 primitive_base; /* capture slices preserve the original fragment PrimitiveId through push constants */
    u32 branch_cond;   /* with structured flow, the condition of the branch that ends the block, 0 for always */
    u32 branch_target; /* and the word a BRX that ends it goes to */
    /* the u32 constants under SH_SMALL_U32 made so far, 0 for one not made: shader_u32 asks the emitter once each */
    u32 small_u32[64];
    /* the module's specialization constants by SpecId (shader.h's SH_SPEC_), 0 for one no instruction read yet */
    u32 spec[SH_SPEC_COUNT];
} DirectCtx;
#define SH_SMALL_U32 64u

/* the u32 constant of value: a small one from c->small_u32, after the emitter makes it the first time */
/* a read of texture slot slot, or the texel its pre-draw capture took (DirectCtx.predraw), which every read of such a
   slot returns: they are all at the own pixel */
static inline u32 shader_predraw_read(const DirectCtx* c, int slot, u32 read) {
    return slot >= 0 && slot < SH_MAXTEX && c->predraw[slot] ? c->predraw[slot] : read;
}
static inline u32 shader_u32(DirectCtx* c, u32 value) {
    if (value >= SH_SMALL_U32) return spv_emit_constant_u32(&c->emit, c->u32_type, value);
    if (!c->small_u32[value]) c->small_u32[value] = spv_emit_constant_u32(&c->emit, c->u32_type, value);
    return c->small_u32[value];
}

/* the module's specialization constant id (SH_SPEC_), a u32 whose default is value: declared when first read, so
   that a module which reads none has none (ShaderInfo.spec) and takes no pipeline of its own for it */
static inline u32 shader_spec(DirectCtx* c, u32 id, u32 value) {
    if (!c->spec[id]) c->spec[id] = spv_emit_spec_constant_u32(&c->emit, c->u32_type, id, value);
    return c->spec[id];
}
u32 shader_block_at(DirectCtx* c);
u32 shader_block_lane(DirectCtx* c);
u32 shader_draw_word(DirectCtx* c, u32 k);
u32 shader_draw_address(DirectCtx* c, u32 k);
u32 shader_push_read(DirectCtx* c, u32 push, u32 member, u32 component, u32 type);

/* Fragment fetches from a scaled render target (resolution=): texel p is from pixel p * scale on (shader_scaled_fetch),
   and TXQ answers the size over the scale. The texture's bit is in the push constants' uvec4, x for slots 0-31, y for
   32-63 */
_Static_assert(SH_MAXTEX <= 64, "the scaled textures' mask has a bit a slot");

static const SpvGlsl450Op conversion_rounds[] = {SPV_GLSL_ROUND_EVEN, SPV_GLSL_FLOOR, SPV_GLSL_CEIL, SPV_GLSL_TRUNC};

/* the words of a program that direct_can_reach's reachability bitset holds: 0x20000 bytes of the window vk_shader_get
   reads it from (SH_CODE), and the checks give up on a program longer than that */
#define DIRECT_WORDS_MAX 16384u

/* A program's words with what dataflow.c's searches ask of them again and again, made once (shader_flow_init): each
   word's decode, the flow instructions and where control goes from each, and where each instruction's basic block
   starts. The searches then go over the flow instructions, not every word, and decode nothing */
typedef struct {
    const u64* insn;
    u32 n;
    const Op** op; /* by word: decode()'s answer */
    u32 bad;       /* the first instruction (IDX_OK) decode doesn't know, n when there is none */
    /* each word's targets, besides the next instruction (direct_flow_decode): target and elsewhere from edge_at[k] to
       edge_at[k + 1]. unknown[k] when they can't be known (a JMP, a jump table that isn't found) */
    u32 *edge_at, *target;
    u8 *elsewhere, *unknown;
    u32* flow; /* the words with targets or unknown ones, in order, nflow of them */
    u32 nflow;
    /* by instruction: the last place before it or at it that control arrives at from a flow instruction, 11 for
       none. It holds for an instruction at or before known_to: past a jump table that isn't found, or anywhere
       in a program with a JMP, there is no telling (direct_reaching_def) */
    u32* block_start;
    u32 known_to;
    /* by instruction: the BRK or CONT target resolved from the program's CRS
       stack, or 0 when the stack does not resolve statically */
    u32* pop_targets;
} ShFlow;
/* f for the n words at insn, which stay its own until shader_flow_free: 0 when memory runs out */
int shader_flow_init(ShFlow* f, const u64* insn, u32 n);
void shader_flow_free(ShFlow* f);

/* gb_at's mark for an access whose buffer is found when it runs (shader_global_dynamic) */
#define GB_DYNAMIC 254

/* insn: code's words as host numbers (shader_words) */
/* Writing a program's structured control flow (shader_structure): the labels of each scope (header, body, continue
   target and merge, made when it opens), and the open selections */
typedef struct {
    const ShStructure* st;
    u32 next;       /* the token to write next */
    u32* label;     /* 4 a scope, then the selections' merge and else labels, 2 each */
    u8* used;       /* a scope's merge or a selection's merge has a branch to it: a byte each */
    u32 selections; /* open */
    u32 flag;       /* the Function variable of the pending exit: the scope + 1 a break goes on to, 0 for none */
    int open;       /* a block is being written: no branch or return has ended it */
    u32 body_start, body_end;
} StructEmit;

enum { SE_DONE, SE_BODY, SE_END };


/* registers.c */
void shader_var_flush(void* user);
u32 shader_ftz_read(DirectCtx* c, const u64* insn, const u8* block_start, u32 i, u32 r, u32 value);
void shader_flags_logic(DirectCtx* c, u32 value);
void shader_flags_logic_extended(DirectCtx* c, u32 value, int extended);
u32 shader_cc_test(DirectCtx* c, u32 code);
int shader_ftz_has(const DirectCtx* c, u32 value);
void shader_ftz_mark(DirectCtx* c, u32 value);
u32 shader_float_ftz(DirectCtx* c, u32 value);
/* forms.c */
u32 shader_global_atomic_opcode(u64 w, int reduction);
u32 shader_shared_atomic_opcode(u64 w);
int shader_pure_op(int op);
int shader_ftz_writer(u64 w);
int shader_may_write(u64 w, u32 r);
int shader_flow_has_cc(int op);
int shader_helper_side_effect(int op);
int shader_gbuf_tag(int stage, u32 index, u32 offset);
int shader_gbuf_tag_any(int stage, u32 index, u32 offset);
int shader_texs_outputs(u64 w, u32 regs[4], u32 comps[4]);
void shader_texs_mark_outputs(u64 w, u8 used[255]);
int shader_writes_reg(u64 w, int op, u32 reg);
u32 shader_direct_pred_writes(u64 w, int op);
u32 shader_next_instruction(u32 index, u32 limit);
int shader_shfl_quad(u64 w, u32* lane);
int shader_shfl_quad_lanes(u64 w, u8 dir[4], u32* valid);
u32 shader_fswzadd_lanes(u64 w, u32 mode);
int shader_predicate_comparison(int op);
int shader_writes_predicate(u64 w, int op, u32 p);
int shader_reads_predicate(u64 w, int op, u32 p);
int shader_supported(u64 w, int op);
int shader_stage_has(u64 w, int op, int stage);
int shader_texs_type(u32 encoding);
int shader_texs_array(u32 encoding);
int shader_texs_shadow(u32 encoding);
u32 shader_texs_y(u32 encoding, u32 a, u32 b);
int shader_texs_explicit(u32 encoding);
u32 shader_texs_level(u32 encoding, u32 b);
u32 shader_texs_dref(u32 encoding, u32 b);
int shader_half_arithmetic(int op);
u32 shader_sparse_predicate(u64 w, int op);
/* dataflow.c */
int shader_direct_own_pixel_fetch(const ShFlow* f, u32 index);
int shader_direct_screen_uv(const ShFlow* f, u32 index, u32 x, u32 y);
int shader_direct_screen_ndc_uv(const ShFlow* f, u32 index, u32 x, u32 y, int* yneg);
u32 shader_direct_screen_out(const ShFlow* f, u32* yneg);
int shader_direct_plain_uv(const ShFlow* f, u32 index, u32 x, u32 y);
/* the IPA at index, one that isn't indexed, multiplies what it reads by the reciprocal of a[0x7c], the interpolated
   1 / w, in a register that holds nothing else there however control went: IPA.MUL with that MUFU.RCP's register */
int shader_direct_ipa_over_w(const ShFlow* f, u32 index);
u32 shader_direct_uv_out(const ShFlow* f, u32* yneg);
u32 shader_direct_position_out(const ShFlow* f);
int shader_direct_track_const(const ShFlow* f, u32 index, u32 reg, u32* value, int depth);
/* Proven register bits at index: (runtime & *known)==*value, with *value masked by *known. Unknown is0/0.
   No specialization reads of mutable buffers; predicated or ambiguous definitions are left unknown. */
int shader_direct_track_known_bits(const ShFlow* f, u32 index, u32 reg, u32* known, u32* value, int depth);
int shader_direct_track_cbuf_word(const ShFlow* f, u32 index, u32 reg, u32* bank, u32* off, int depth);
int shader_direct_track_image_handle(const ShFlow* f, u32 index, u32 reg, u32* bank, u32* off, int depth);
int shader_direct_track_image_handle_pair(const ShFlow* f, u32 index, u32 reg, u32* bank, u32* off, u32* bank2,
                                          u32* off2, int depth);
/* the most constant buffer handles one TEX.B chooses among (shader_direct_handle_candidates) */
#define SH_HANDLE_CANDIDATES 4
int shader_direct_handle_candidates(const ShFlow* f, u32 index, u32 reg, u32* banks, u32* offs, int max);
/* Two-word and mixed candidates for a predicated write in the use's own block. */
int shader_direct_handle_candidates_pair(const ShFlow* f, u32 index, u32 reg, u32* banks, u32* offs, u32* bank2s,
                                         u32* off2s, u8* words, int max);
int shader_al2p_predicate_unseen(const ShFlow* f, u32 at);
u32 shader_direct_indexed_handle(const ShFlow* f, u32 index, u32 reg, int stage, u32* ldc);
int shader_direct_bindless_matches(const ShTex* t, u32 bank, int handle_count, u32 bank2, u32 off2, u32 indexed,
                                   u32 ldc);
int shader_direct_query_type(const ShFlow* f, int bindless, u32 bank, u32 off, u32* type, u32* array);
/* A compacted Maxwell memory-handle chain, and the probe of a use whose original definition it contains. */
u32 shader_direct_memory_handle(const ShFlow* f, ShaderInfo* si, u32 memh_at[SH_MEMH_MAX], u32* count, u32 use,
                                u32 reg);
void shader_direct_memory_finish(const ShFlow* f, ShaderInfo* si, u32 memh_at[SH_MEMH_MAX], u32 count, ShTex* textures,
                                 int texture_count);
u32 shader_direct_memory_probe(const ShFlow* f, const ShaderInfo* si, const u32 memh_at[SH_MEMH_MAX], u32 use,
                               u32 reg);
u32* shader_untracked_handle(ShaderInfo* si, const char* kind, const u64* insn, u32 i, u32 reg);
u32* shader_untracked_reject(ShaderInfo* si, const u64* insn, u32 i, u32 reg, u8* gb_at, u32* pop_targets);
int shader_legacy_varyings(const u64* insn, u32 n, u32 words, const u32* sph, int stage, ShaderInfo* si, u64** moved,
                           u32* fs_groups);
/* warp_idioms.c: whether a compute program whose notes these are gives with each invocation a warp of its own what it
   gives on the console, 0 with the reason in why. pop_targets: each SYNC, BRK and CONT's, NULL where they aren't known */
int shader_lone_lane_gives(const ShFlow* f, const u32* pop_targets, const ShNotes* notes, const ShaderInfo* si,
                           char* why, size_t size);
/* the same of a program in pseudo instructions (warp_notes.h, sm86_lone.c) */
int shader_lone_lane_gives_pseudo(const ShFlow* f, const ShNotes* notes, const ShaderInfo* si, const ShLanePlan* plan,
                                  char* why, size_t size);
/* emit_int.c */
u32 shader_vm_select(DirectCtx* c, u32 i32_type, u32 value, u32 select);
u32 shader_video_operand(DirectCtx* c, u32 i32_type, u32 i64_type, u32 u64_type, u32 value, u32 select);
u32 shader_video_finish(DirectCtx* c, u32 i32_type, u32 i64_type, u32 u64_type, u32 result, u32 third, u32 mode,
                        int saturate, int dsigned, int unsigned_nonnegative);
u32 shader_xmad_half(DirectCtx* c, u32 i32_type, u32 value, int high, int is_signed);
u32 shader_subgroup_ballot_word(DirectCtx* c, u32 vec4_u32, u32 lane, u32 predicate);
u32 shader_integer_add(DirectCtx* c, u32 left, u32 right, u32 avg, int extended, int write_cc);
u32 shader_lane_dead(DirectCtx* c);
u32 shader_integer_compare(DirectCtx* c, u32 i32_type, u64 w, u32 left, u32 right);
u32 shader_integer_right(DirectCtx* c, u64 w, int kind);
u32 shader_integer_mul_high(DirectCtx* c, u32 lhs, u32 rhs, int signed_lhs, int signed_rhs);
u32 shader_prmt_byte(DirectCtx* c, u32 low, u32 high, u32 idx);
/* emit_float.c */
u32 shader_float_mod(DirectCtx* c, u32 value, int absolute, int negative);
u32 shader_double_read(DirectCtx* c, u32 vec2_u32, u32 index);
u32 shader_double_mod(DirectCtx* c, u32 value, int absolute, int negative);
void shader_double_write(DirectCtx* c, u32 vec2_u32, u32 index, u32 value);
u32 shader_double_of(DirectCtx* c, u32 vec2_u32, u32 low, u32 high);
void shader_double_words(DirectCtx* c, u32 vec2_u32, u32 value, u32* low, u32* high);
u32 shader_double_constant(DirectCtx* c, u64 bits);
u32 shader_half_pair(DirectCtx* c, u32 vec2, u32 raw, u32 swizzle);
u32 shader_half_pair_mod(DirectCtx* c, u32 vec2, u32 pair, int absolute, int negative);
u32 shader_half_immediate(DirectCtx* c, u64 w);
u32 shader_half_fmz(DirectCtx* c, u32 vec2, u32 pair, u32 lhs, u32 rhs, u32 zero_value);
u32 shader_float_saturate(DirectCtx* c, u32 value, int saturate);
u32 shader_half_pair_result(DirectCtx* c, u32 vec2, u32 pair, u32 old, u32 merge, int saturate);
u32 shader_pack_half_rte(DirectCtx* c, u32 pair);
u32 shader_float_imm20(DirectCtx* c, u64 w);
u32 shader_float_imm32(DirectCtx* c, u64 w);
u32 shader_conversion_source_f32(DirectCtx* c, u32 vec2, u64 w, int kind, u32 format);
u32 shader_double_source(DirectCtx* c, u32 vec2_u32, u64 w, int kind);
/* emit_memory.c */
u32 shader_shared_index(DirectCtx* c, u32 index, u32 words);
u32 shader_wrap_step(DirectCtx* c, u32 old, u32 value, int decrement);
u32 shader_atomic_wrap_loop(DirectCtx* c, u32 old_var, u32 pointer, u32 value, int decrement);
u32 shader_cbuf_word(DirectCtx* c, u64 w);
u32 shader_cbuf_read(DirectCtx* c, u64 w);
u32 shader_cbuf_read_dynamic(DirectCtx* c, u32 bank, u32 address);
u32 shader_gbuf_word_index(DirectCtx* c, int stage, u32 slot, u32 word);
u32 shader_global_atomic_pointer(DirectCtx* c, int stage, u32 slot, u32 base_off, u32 a, u64 w, u32* offset);
u32 shader_shared_atomic_index(DirectCtx* c, u32 a, u64 w, u32 shared_words);
void shader_global_dynamic(DirectCtx* c, int stage, u64 w, int op, const u32* gbuf_off, int ngbuf);
/* emit_texture.c */
u32 shader_array_layer(DirectCtx* c, u32 r);
void shader_texture_write(DirectCtx* c, u32 r, u32 sampled, u32 scalar_type, u32 component);
int shader_dc_color_func(const ShaderInfo* si, int slot);
u32 shader_dc_compare(DirectCtx* c, int func, u32 reference, u32 texel);
u32 shader_indexed_is_depth(DirectCtx* c, int slot);
void shader_direct_table_element(DirectCtx* c, const ShTex* t, int slot);
void shader_direct_element(DirectCtx* c, const ShTex* textures, int slot);
u32 shader_dc_compare_indexed(DirectCtx* c, int slot, u32 reference, u32 texel);
int shader_minmax_of(const ShaderInfo* si, int slot);
u32 shader_minmax_direct(DirectCtx* c, u32 vec4_type, u32 sampled_type, u32 sampler, u32 coords, int array, u32 offset,
                         int dynamic, int reduce);
u32 shader_sample_dref(DirectCtx* c, const ShaderInfo* si, int slot, u32 vec4_type, u32 coords, u32 dref, int use_lod,
                       u32 lod);
void shader_scaled_fetch(DirectCtx* c, u32 push, u32 fragcoord, u32 vec4, int slot, u32 i32_type, u32* x, u32* y);
void shader_scaled_size(DirectCtx* c, u32 push, int slot, u32* x, u32* y);
void shader_rect_coords(DirectCtx* c, u32 push, int scaled, int slot, u32 size_type, u32 i32_type, u32* x, u32* y,
                        u32* gx, u32* gy);
void shader_texel_row_coord(DirectCtx* c, u32 i32_type, u32* x, u32* y);
int shader_direct_image_slot(const ShaderInfo* info, u32 off, int bindless, u32 bank, int r32ui, int type);
int shader_direct_query_slot(const ShTex* textures, int count, u32 off, int bindless, u32 bank, int handle_count,
                             u32 bank2, u32 off2, u32 indexed, u32 ldc);
int shader_direct_typed_slot(const ShTex* textures, int count, u32 off, u32 type, u32 array, u32 shadow, u32 kind,
                             int bindless, u32 bank, int handle_count, u32 bank2, u32 off2, u32 indexed, u32 ldc);
int shader_direct_add_typed_slot(ShTex* textures, int* count, u32 off, u32 type, u32 array, u32 shadow, u32 kind,
                                 int bindless, u32 bank, int handle_count, u32 bank2, u32 off2, u32 indexed, u32 ldc);
void shader_direct_swap_element(DirectCtx* c, int slot);
u32 shader_texture_float_component(DirectCtx* c, u32 value, u32 scalar, u32 i32_type);
u32 shader_pack_texture_halves(DirectCtx* c, u32 vec2, u32 first, u32 second);
u32 shader_direct_gather_offset(DirectCtx* c, u32 raw, u32 shift, int zero_y, u32 i32_type, u32 vec2_i32);
void shader_texs_store(DirectCtx* c, u64 w, u32 sample, u32 scalar, int shadow, u32 i32_type, u32 vec2, u32 zero_f);
/* emit_io.c */
u32 shader_ipa_interpolation(const u32* sph, u32 input);
void shader_alpha_test(DirectCtx* c, u32 push, u32 push_pointer, u32 alpha);
u32 shader_frag_y_origin(DirectCtx* c, u32 push, u32 y);
void shader_vertex_position_fix(DirectCtx* c, u32 position, u32 push, u32 push_pointer, u32 vec4_type);
int shader_ipa_position(u32 pos_in, const u32* sph, u32 addr);
u32 shader_vertex_value(DirectCtx* c, u32 vec4_type, const u32 at[3], int flat, u32 vertex, u32 component);
void shader_frag_weights(DirectCtx* c, u32 vec4_type, const u32 position[3], int flat, const u32 ndc[2], u32 weight[2]);
void shader_frag_ndc(DirectCtx* c, u32 fragcoord, u32 vec4_type, u32 push, u32 push_pointer, u32 ndc[2]);
/* What a program's transform feedback writes at each exit or emitted vertex (shader_xfb_store) */
typedef struct {
    int stores; /* by storage buffer stores (g_spirv_translate.xfb_stores), else by the extension's decorations */
    const ShXfb* key;
    u32 vec4, position;
    const u32* output_attrs;
    /* the extension's: the captured outputs' private vec4s and their component outputs, and the position's (0 for a
       word that isn't captured) */
    const u8* attr_private;
    u32 (*components)[4];
    const u32* position_copy;
    /* the stores': their storage buffers, a word pointer type, VertexIndex and InstanceIndex */
    u32 params, buffer[4], pointer, vertex_index, instance_index;
    const u8* outputs_used;
    int position_used;
} XfbOut;
void shader_xfb_store(DirectCtx* c, const XfbOut* x);
void shader_geometry_passthrough(DirectCtx* c, const ShaderInfo* si, u32 vertices, u32 vec4, u32 position,
                                 u32 position_in, const u32* outputs, const u32* inputs, u32 point_size, u32 layer,
                                 u32 layer_type, u32 clip, u32 clip_count, u32 primitive_id, u32 primitive_id_out,
                                 int position_fix, u32 push, u32 push_pointer);
/* emit_flow.c */
void shader_dynamic_pop(DirectCtx* c, u32 stack_ptr, const u32 stack[32], u32 kind_value, u32 fallback, u32* found,
                        u32* destination, u32* new_sp);
int shader_structure_step(DirectCtx* c, StructEmit* se);
/* A helper lane leaves a loop after this many back-edges of its invocation (shader_helper_loop_exit) */
#define SH_HELPER_LOOP_ROUNDS 65536u
u32 shader_helper_loop_exit(DirectCtx* c);

/* value, of from_type, as to_type (both 32-bit scalars): a constant's bits as a constant of to_type, a value cast
   in this block as what that cast made or was made from, else its bitcast. A register copied and then read as a
   float so takes the float back, not a bitcast of its bits */
static inline u32 shader_cast(DirectCtx* c, u32 to_type, u32 value, u32 from_type) {
    u32 type, bits;
    if (to_type == from_type) return value;
    if (spv_emit_constant_bits(&c->emit, value, &type, &bits)) return spv_emit_constant_u32(&c->emit, to_type, bits);
    size_t slots = sizeof c->cast_seen / sizeof *c->cast_seen, at = value % slots;
    if (c->cast_seen[at].from == value && c->cast_seen[at].block == c->emit.block &&
        c->cast_seen[at].to_type == to_type)
        return c->cast_seen[at].to;
    u32 result = spv_emit_unary(&c->emit, SPV_OP_BITCAST, to_type, value);
    c->cast_seen[at].from = value;
    c->cast_seen[at].block = c->emit.block;
    c->cast_seen[at].to = result;
    c->cast_seen[at].to_type = to_type;
    at = result % slots;
    c->cast_seen[at].from = result;
    c->cast_seen[at].block = c->emit.block;
    c->cast_seen[at].to = value;
    c->cast_seen[at].to_type = from_type;
    return result;
}

/* the cache entry of an Input variable of type, loaded in this block if it wasn't */
static inline u32 shader_input_entry(DirectCtx* c, u32 type, u32 variable) {
    u32 at = variable % (u32)(sizeof c->input_seen / sizeof *c->input_seen);
    if (c->input_seen[at].variable == variable && c->input_seen[at].block == c->emit.block) return at;
    c->input_seen[at].variable = variable;
    c->input_seen[at].block = c->emit.block;
    c->input_seen[at].value = spv_emit_load(&c->emit, type, variable);
    for (u32 k = 0; k < 4; k++) c->input_seen[at].part[k] = 0;
    return at;
}
/* an Input variable of type: its load in this block, made once */
static inline u32 shader_input(DirectCtx* c, u32 type, u32 variable) {
    return c->input_seen[shader_input_entry(c, type, variable)].value;
}
/* component (0 to 3) of an Input variable, a vector of vector_type whose components are of type: taken once a block
   from the variable's load in it */
static inline u32 shader_input_component(DirectCtx* c, u32 vector_type, u32 variable, u32 type, u32 component) {
    u32 at = shader_input_entry(c, vector_type, variable);
    if (!c->input_seen[at].part[component])
        c->input_seen[at].part[component] = spv_emit_vec4_extract(&c->emit, type, c->input_seen[at].value, component);
    return c->input_seen[at].part[component];
}

/* the Function variable of a register, predicate or flag (z, s, c, o) */
static inline u32 var_of(const DirectCtx* c, u32 v) {
    if (v < VAR_PRED) return c->reg[v];
    if (v < VAR_FLAG) return c->pred[v - VAR_PRED];
    v -= VAR_FLAG;
    return v == 0 ? c->cc_z : v == 1 ? c->cc_s : v == 2 ? c->cc_c : c->cc_o;
}
static inline u32 flag_var(const DirectCtx* c, u32 variable) {
    return VAR_FLAG + (variable == c->cc_z ? 0 : variable == c->cc_s ? 1 : variable == c->cc_c ? 2 : 3);
}

/* a predicate or flag's value: its variable's, loaded once a block */
static inline u32 var_read(DirectCtx* c, u32 v) {
    if (c->var_val[v] && c->var_block[v] == c->emit.block) return c->var_val[v];
    c->var_val[v] = spv_emit_load(&c->emit, c->bool_type, var_of(c, v));
    c->var_block[v] = c->emit.block;
    c->var_dirty[v] = 0;
    return c->var_val[v];
}
static inline void var_write(DirectCtx* c, u32 v, u32 value) {
    c->var_val[v] = value;
    c->var_block[v] = c->emit.block;
    c->var_dirty[v] = 1;
}

static inline u32 reg_value(DirectCtx* c, u32 r) {
    if (r >= 255) return c->zero;
    if (c->var_block[r] == c->emit.block && (c->var_val[r] || c->reg_alt_type[r])) {
        if (!c->var_val[r]) c->var_val[r] = shader_cast(c, c->u32_type, c->reg_alt[r], c->reg_alt_type[r]);
        return c->var_val[r];
    }
    c->var_val[r] = spv_emit_load(&c->emit, c->u32_type, c->reg[r]);
    c->var_block[r] = c->emit.block;
    c->var_dirty[r] = 0;
    c->reg_alt_type[r] = 0;
    return c->var_val[r];
}

static inline u32 reg_read(DirectCtx* c, u32 r) {
    if (c->notes && r < 255) shader_note(c->notes, r, 0);
    return reg_value(c, r);
}

static inline void reg_write(DirectCtx* c, u32 r, u32 value) {
    if (r >= 255) return;
    if (c->notes) shader_note(c->notes, r, 1);
    if (c->guard) value = spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->u32_type, c->guard, value, reg_value(c, r));
    var_write(c, r, value);
    c->reg_alt_type[r] = 0;
}

/* value, of another 32-bit type, stored as the register's bits: a read of that type in the block takes value back,
   and its bits are a bitcast made when something reads or stores them */
static inline void reg_write_as(DirectCtx* c, u32 r, u32 value, u32 type) {
    if (r >= 255) return;
    if (c->guard) { /* a guarded write's bits are a select of value's, not value's */
        reg_write(c, r, spv_emit_unary(&c->emit, SPV_OP_BITCAST, c->u32_type, value));
        return;
    }
    if (c->notes) shader_note(c->notes, r, 1);
    var_write(c, r, 0);
    c->reg_alt[r] = value;
    c->reg_alt_type[r] = type;
}
/* register r into register d as the block holds it (MOV): a value of another type whose bits nothing has asked for
   stays that value in d, and its bits are still not made */
static inline void reg_copy(DirectCtx* c, u32 d, u32 r) {
    if (c->notes && r < 255) shader_note(c->notes, r, 0);
    if (r < 255 && !c->var_val[r] && c->var_block[r] == c->emit.block && c->reg_alt_type[r])
        reg_write_as(c, d, c->reg_alt[r], c->reg_alt_type[r]);
    else
        reg_write(c, d, reg_read(c, r));
}
static inline u32 reg_read_as(DirectCtx* c, u32 r, u32 type) {
    if (r >= 255) return shader_cast(c, type, c->zero, c->u32_type);
    if (c->notes) shader_note(c->notes, r, 0);
    if (c->var_block[r] == c->emit.block && c->reg_alt_type[r] == type) return c->reg_alt[r];
    u32 bits = reg_read(c, r);
    c->reg_alt[r] = shader_cast(c, type, bits, c->u32_type);
    c->reg_alt_type[r] = type;
    if (type == c->f32_type && c->taint_known && !c->tainted[r]) shader_ftz_mark(c, c->reg_alt[r]);
    return c->reg_alt[r];
}

/* Booleans, with no instruction where one is the module's true or false constant: PT, the predicate most
   instructions name, reads as the constant, and so does its negation and what a comparison is combined with */
static inline u32 cc_not(DirectCtx* c, u32 x) {
    if (x == c->true_value) return c->false_value;
    if (x == c->false_value) return c->true_value;
    return spv_emit_unary(&c->emit, SPV_OP_LOGICAL_NOT, c->bool_type, x);
}
static inline u32 cc_and(DirectCtx* c, u32 x, u32 y) {
    if (x == c->true_value) return y;
    if (y == c->true_value) return x;
    if (x == c->false_value || y == c->false_value) return c->false_value;
    return spv_emit_bool_binary(&c->emit, c->bool_type, 0, x, y);
}
static inline u32 cc_or(DirectCtx* c, u32 x, u32 y) {
    if (x == c->false_value) return y;
    if (y == c->false_value) return x;
    if (x == c->true_value || y == c->true_value) return c->true_value;
    return spv_emit_bool_binary(&c->emit, c->bool_type, 1, x, y);
}
static inline u32 cc_xor(DirectCtx* c, u32 x, u32 y) {
    if (x == c->false_value) return y;
    if (y == c->false_value) return x;
    if (x == c->true_value) return cc_not(c, y);
    if (y == c->true_value) return cc_not(c, x);
    return spv_emit_bool_binary(&c->emit, c->bool_type, 2, x, y);
}
/* left combined with right as a comparison's 2-bit field says: 0 and, 1 or, 2 xor, 3 left alone */
static inline u32 bool_combine(DirectCtx* c, u32 op, u32 left, u32 right) {
    return op == 0 ? cc_and(c, left, right) : op == 1 ? cc_or(c, left, right) : op == 2 ? cc_xor(c, left, right) : left;
}
/* condition ? yes : no, which is yes or no itself where the condition is the true or false constant */
static inline u32 shader_select(DirectCtx* c, u32 type, u32 condition, u32 yes, u32 no) {
    if (condition == c->true_value) return yes;
    if (condition == c->false_value) return no;
    return spv_emit_ternary(&c->emit, SPV_OP_SELECT, type, condition, yes, no);
}

static inline u32 pred_read(DirectCtx* c, u32 p, int negative) {
    if (c->notes && p < 7) shader_note(c->notes, VAR_PRED + p, 0);
    u32 value = p == 7 ? c->true_value : var_read(c, VAR_PRED + p);
    return negative ? cc_not(c, value) : value;
}

static inline void pred_write(DirectCtx* c, u32 p, u32 value) {
    if (p >= 7) return;
    if (c->notes) shader_note(c->notes, VAR_PRED + p, 1);
    if (c->guard)
        value = spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->bool_type, c->guard, value, var_read(c, VAR_PRED + p));
    var_write(c, VAR_PRED + p, value);
}

/* a condition code flag (its variable, c->cc_z...): its value, and written, kept as it was where a pure
   instruction's guard is false */
static inline u32 flag_read(DirectCtx* c, u32 flag) {
    if (c->notes) shader_note(c->notes, flag_var(c, flag), 0);
    return var_read(c, flag_var(c, flag));
}
static inline void cc_store(DirectCtx* c, u32 flag, u32 value) {
    u32 v = flag_var(c, flag);
    if (c->notes) shader_note(c->notes, v, 1);
    if (c->guard) value = spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->bool_type, c->guard, value, var_read(c, v));
    var_write(c, v, value);
}

static inline u32* direct_reject(ShaderInfo* si, const char* reason) {
    si->unsupported = 1;
    snprintf(si->first_unsupported, sizeof si->first_unsupported, "%s", reason);
    return NULL;
}

/* What to_spirv sets up before it writes the program's instructions and each family's function reads
   (sm53_sail.c's instructions): the types, the interface variables, the resource slots and the facts its prescan
   found, each named as to_spirv names it, an array by its first element */
typedef struct {
    ShaderInfo* si;
    int stage;
    const u64* insn;
    u32 n;
    const ShFlow* flow; /* insn's, for the searches of dataflow.c */
    const u32* memh_at; /* original instruction index of each compacted Maxwell memory-handle instruction */
    u32* sph;
    u32 target;
    int passthrough;
    int point_size_used;
    int between;
    u32 in_vertices;
    u32 out_vertices;
    u32 clip_used;
    ShTex* textures;
    int texture_count;
    ShaderInfo* image_info;
    int needs_scale;
    int needs_texel_scale;
    int has_pexit;
    int lane_model;
    int lane_is_invocation;
    u32* pop_targets;
    int dynamic_stack;
    u8* gb_at;
    int ngbuf;
    u32* gbuf_off;
    u64 rect_slots;
    DirectCtx* c;
    u32 i32_type;
    u32 i64_type;
    u32 u64_type;
    u32 vec4;
    u32 vec4_u32;
    u32 vec4_i32;
    u32 vec2;
    u32 vec2f16;
    u32 vec2_u32;
    u32 vec2_i32;
    u32 vec3;
    u32 vec3_u32;
    u32 vec3_i32;
    u32 zero_f;
    u32* inputs;
    u32 input_storage; /* the inputs' storage class: Private where a vertex program fetches them (vertex_fetch) */
    u32* outputs;
    u32* input_component_type;
    u32* input_vec_type;
    u32 position;
    u32* output_attrs;
    u32 (*stream_capture)[128];
    u32 stream_mask;
    u32 point_size;
    u32 point_size_in, clip_input;
    u32 default_point_size;
    u32 layer_output;
    u32 layer_input;
    u32 viewport_output;
    u8* attr_private;
    const XfbOut* xfb_out;
    int xfb_on;
    u32 clip_output;
    u32 clip_count;
    u32 depth_output;
    u32 position_in;
    u32 primitive_id;
    u32 primitive_id_out;
    u32* patch_vars;
    u32 tess_outer;
    u32 tess_inner;
    u32 tess_coord;
    u32 invocation_id;
    u32 patch_vertices;
    int position_fix;
    /* a fragment program's inputs the position pass takes (ShaderInfo.varying), and the fragment's own x and y in clip
       space over w that they read as (shader_frag_ndc) */
    u32 pos_in, frag_ndc[2];
    /* the inputs the per-vertex pass takes and the fragment's weights of the second and third vertex
       (shader_frag_weights). An input is an array of its three vertices' values, or with pv_flat (a geometry program
       wrote them) the first vertex's, the others' in pv_copy */
    u32 pv_mask, pv_weight[2];
    const u32 (*pv_copy)[2];
    int pv_flat;
    u32 sample_mask_output;
    int guest_sample_mask;
    u32 sample_id;
    u32 coverage;
    u32 coverage_output;
    u32 fragcoord;
    u32 frontface;
    u32 point_coord;
    u32 instance_index;
    u32 base_instance;
    u32 vertex_index;
    u32 local_input;
    u32 group_input;
    u32* texture_vec4;
    u32* texture_scalar;
    u32 shared_words;
    u32 shared_element_pointer;
    u32 shared_array;
    u32 shared_groups; /* NumWorkgroups where the shared memory is in a buffer (ShaderInfo.shared_spill), else 0 */
    u32 push;
    u32 push_pointer;
    u32 local_words;
    u32 local_element_pointer;
    u32 local_array;
    u32 atomic_old_var;
    u32 stack_ptr;
    u32* stack;
    u32 call_ptr;
    u32* call_stack;
    u32 pc;
    u8* block_start;
    ShStructure* structure;
} Tr;
/* emit_memory.c's, which sail/sm53_memory_spirv.h's instructions take: the constant buffer word of a bank picked at run
   time from first on, a global slot's bytes written at a byte offset (for its write-back), a shared word's pointer */
u32 shader_cbuf_read_bank(DirectCtx* c, u32 first, u32 bank, u32 address);
void shader_log_written(DirectCtx* c, int stage, u32 slot, u32 offset, u32 bytes);
u32 shader_shared_pointer(DirectCtx* c, const Tr* t, u32 index);
/* the instruction from SM53's Sail (sm53_sail.c, sail/sm53.sail): 1 when a root of it takes the opcode */
int sm53_sail_emit(const Tr* t, u32 i, u64 w, int op, u32 d, u32 a, u32 b);
/* whether a root of sail/sm53.sail takes the opcode: one none takes is refused */
int sm53_sail_takes(int op);
/* What the instructions of sail/sm53_<family>.sail run of the families' files, each as it was a branch of the family's
   emitter: the instruction i (its word w, opcode op, and fields d, a, b) */
/* EXIT's end of the program (emit_flow.c), which sail/sm53_flow.sail's EXIT runs */
void shader_exit(const Tr* t, u32 i, u64 w);
/* F2F's, F2I's and I2F's conversions (emit_float.c), which sail/sm53_float.sail's instructions run */
void shader_f2f(const Tr* t, u32 i, u64 w, int op, u32 d, u32 a, u32 b);
void shader_f2i(const Tr* t, u32 i, u64 w, int op, u32 d, u32 a, u32 b);
void shader_i2f(const Tr* t, u32 i, u64 w, int op, u32 d, u32 a, u32 b);
/* the texture and surface instructions' lowerings (emit_texture.c), which sail/sm53_texture.sail's run */
void shader_tex_tld(const Tr* t, u32 i, u64 w, int op, u32 d, u32 a, u32 b);
void shader_tex_surface(const Tr* t, u32 i, u64 w, int op, u32 d, u32 a, u32 b);
void shader_tex_tlds(const Tr* t, u32 i, u64 w, int op, u32 d, u32 a, u32 b);
void shader_tex_texs(const Tr* t, u32 i, u64 w, int op, u32 d, u32 a, u32 b);
void shader_tex_tex(const Tr* t, u32 i, u64 w, int op, u32 d, u32 a, u32 b);
void shader_tex_txd(const Tr* t, u32 i, u64 w, int op, u32 d, u32 a, u32 b);
void shader_tex_txq(const Tr* t, u32 i, u64 w, int op, u32 d, u32 a, u32 b);
void shader_tex_tmml(const Tr* t, u32 i, u64 w, int op, u32 d, u32 a, u32 b);
void shader_tex_tld4(const Tr* t, u32 i, u64 w, int op, u32 d, u32 a, u32 b);
#endif
