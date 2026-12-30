/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Direct Maxwell to SPIR-V translation. Unsupported instructions reject the entire module. to_spirv reads the program
   (the prescan: what it uses, its resources, its flow), declares the module's types, interface and resources, and
   writes each instruction through the emit_ file of its family (translate.h's Tr carries what they read) */
#include "nx/gpu/shader/translate.h"
#include "nx/gpu/shader/advanced_blend_spirv.h"
#include "nx/gpu/shader/capture_tiles_spirv.h"
#include "nx/gpu/shader/depth_stencil_spirv.h"
#include "nx/gpu/shader/write_log.h"
#include "nx/gpu/shader/vertex_fetch.h"
#include "nx/runtime/platform/tracy.h"
#include "common/platform/time.h"

/* The translation phases timed for the trace's dominant-phase detail. decode is timed in to_spirv, the others in
   translate; a NULL phase array turns the timing off outside a capture. */
enum { PH_DECODE, PH_DATAFLOW, PH_STRUCTURE, PH_ALLOC, PH_EMIT, PH_N };
static const char* const snx_phase_name[PH_N] = {"decode", "dataflow", "structure", "alloc", "emit"};

/* a refusal that reaches here leaves its reason as a one-line mark and increments the failures plot, so a trace says
   why such a translation was rejected without a run through the log. Opcode and viewport-mask refusals mark their own
   detailed reason; a few argument and allocation guards return with no reason */
static u32* snx_reject(ShaderInfo* si, const char* reason) {
    SNX_MSG(reason, strlen(reason));
    SNX_PLOT("shader translate failures", 1);
    return direct_reject(si, reason);
}
static u32* snx_reject_buffers(ShaderInfo* si, const char* reason, u32* pop_targets, u8* gb_at) {
    free(gb_at);
    free(pop_targets);
    return snx_reject(si, reason);
}
/* A refusal that already wrote its own detailed reason into first_unsupported marks and plots that reason here. */
static void snx_refuse_reason(ShaderInfo* si) {
    size_t len = strlen(si->first_unsupported);
    SNX_MSG(si->first_unsupported, len);
    SNX_PLOT("shader translate failures", 1);
}

/* Programmable blend owns an ordered storage image. Coverage-only keeps its native integer attachment and kills
   late-failed lanes after the interlock. Every invocation executes one begin/end pair; discarded/helper lanes
   cannot update color or the optional GPU depth/stencil shadow. The host gates the native attachment state. */
static void advanced_blend_sample(DirectCtx* c, const ShaderInfo* si, u32 vec4, u32 xy, u32 sample,
                                   u32 source_variable, u32 image, u32 image_type) {
    SpvEmitter* e = &c->emit;
    u32 loaded_image = 0, destination;
    if (sample) {
        loaded_image = spv_emit_load(e, image_type, image);
        destination = SPV(e, SPV_OP_IMAGE_READ, vec4, loaded_image, xy, SPV_IMAGE_OPERANDS_SAMPLE,
                          sample); /* Sample image operand */
    } else
        destination = spv_emit_image_read(e, vec4, image_type, image, xy);
    u32 linear_destination = si->advanced_blend_mask & SH_BLEND_SRGB
                                 ? shader_blend_srgb(e, c->f32_type, c->bool_type, vec4, destination, 0)
                                 : destination;
    u32 source = spv_emit_load(e, vec4, source_variable);
    /* NVN packed state fields: mode37..42, overlap44..45 and premultiplied source46. */
    u32 result = shader_advanced_blend_spirv(e, c->f32_type, c->bool_type, vec4, source, linear_destination,
                                             (u32)(si->advanced_blend >> 37) & 63, (int)(si->advanced_blend >> 46 & 1),
                                             (u32)(si->advanced_blend >> 44) & 3);
    if (si->advanced_blend_mask & SH_BLEND_SRGB)
        result = shader_blend_srgb(e, c->f32_type, c->bool_type, vec4, result, 1);
    if ((si->advanced_blend_mask & SH_BLEND_MASK) != SH_BLEND_MASK) {
        u32 components[4];
        for (u32 i = 0; i < 4; i++)
            components[i] =
                spv_emit_vec4_extract(e, c->f32_type, si->advanced_blend_mask & (1u << i) ? result : destination, i);
        result = spv_emit_vec4_construct(e, vec4, components);
    }
    if (sample) {
        u32 args[] = {loaded_image, xy, result, 64, sample};
        spv_emit_void_op(e, SPV_OP_IMAGE_WRITE, args, 5);
    } else
        spv_emit_image_write(e, image_type, image, xy, result);
}

static void advanced_blend_epilogue(DirectCtx* c, const ShaderInfo* si, u32 vec4, u32 i32, u32 fragcoord,
                                    u32 layer, u32 coverage, u32 sample_mask_output, u32 frontface, u32 depth_buffer,
                                    u32 source_variable, u32 image, u32 image_type) {
    SpvEmitter* e = &c->emit;
    spv_emit_label(e, c->blend_end);
    u32 kept = spv_emit_unary(e, SPV_OP_LOGICAL_NOT, c->bool_type, shader_lane_dead(c));
    u32 position = 0, pixel = 0, incoming = 0, front = 0;
    if (depth_buffer) {
        position = spv_emit_load(e, vec4, fragcoord);
        u32 inside;
        pixel = shader_depth_stencil_coordinates(e, c->f32_type, c->u32_type, c->bool_type,
                                                   depth_buffer, position, &inside);
        kept = SPV(e, SPV_OP_LOGICAL_AND, c->bool_type, kept, inside);
        u32 mask = spv_emit_load(
            e, c->u32_type, spv_emit_interface_scalar_pointer(e, SPV_STORAGE_INPUT, c->u32_type, coverage, 0, c->zero));
        if (sample_mask_output) {
            u32 output_mask = spv_emit_load(
                e, c->u32_type,
                spv_emit_interface_scalar_pointer(e, SPV_STORAGE_OUTPUT, c->u32_type, sample_mask_output, 0, c->zero));
            mask = SPV(e, SPV_OP_BITWISE_AND, c->u32_type, mask, output_mask);
        }
        u32 covered = spv_emit_binary(
            e, SPV_OP_I_NOT_EQUAL, c->bool_type,
            SPV(e, SPV_OP_BITWISE_AND, c->u32_type, mask, spv_emit_constant_u32(e, c->u32_type, 1)), c->zero);
        kept = SPV(e, SPV_OP_LOGICAL_AND, c->bool_type, kept, covered);
        incoming = spv_emit_vec4_extract(e, c->f32_type, position, 2);
        front = spv_emit_load(e, c->bool_type, frontface);
    }
    spv_emit_void_op(e, SPV_OP_BEGIN_INVOCATION_INTERLOCK_EXT, NULL, 0);
    if (depth_buffer)
        kept = shader_depth_stencil_test(e, c->f32_type, c->u32_type, c->bool_type, depth_buffer,
                                           pixel, incoming, front, kept);
    if (si->advanced_blend) {
        u32 write = spv_emit_id(e), done = spv_emit_id(e);
        spv_emit_selection_merge(e, done);
        spv_emit_branch_conditional(e, kept, write, done);
        spv_emit_label(e, write);
        if (!position) position = spv_emit_load(e, vec4, fragcoord);
        u32 coordinate[3];
        for (u32 i = 0; i < 2; i++)
            coordinate[i] =
                spv_emit_unary(e, SPV_OP_CONVERT_F_TO_S, i32, spv_emit_vec4_extract(e, c->f32_type, position, i));
        u32 xy;
        if (si->advanced_blend_mask & SH_BLEND_ARRAY) {
            coordinate[2] = spv_emit_load(e, i32, layer);
            xy = spv_emit_vec3_construct(e, spv_emit_type_vec3(e, i32), coordinate[0], coordinate[1], coordinate[2]);
        } else
            xy = SPV(e, SPV_OP_COMPOSITE_CONSTRUCT, spv_emit_type_vec2(e, i32), coordinate[0], coordinate[1]);
        if (si->advanced_blend_mask & SH_BLEND_MULTISAMPLE) {
            u32 mask = spv_emit_load(
                e, c->u32_type,
                spv_emit_interface_scalar_pointer(e, SPV_STORAGE_INPUT, c->u32_type, coverage, 0, c->zero));
            u32 samples = si->advanced_blend_mask >> 8 & 63;
            for (u32 i = 0; i < samples; i++) {
                u32 bit = spv_emit_constant_u32(e, c->u32_type, 1u << i);
                u32 covered = spv_emit_binary(e, SPV_OP_I_NOT_EQUAL, c->bool_type,
                                              spv_emit_binary(e, SPV_OP_BITWISE_AND, c->u32_type, mask, bit), c->zero);
                u32 apply = spv_emit_id(e), next = spv_emit_id(e);
                spv_emit_selection_merge(e, next);
                spv_emit_branch_conditional(e, covered, apply, next);
                spv_emit_label(e, apply);
                advanced_blend_sample(c, si, vec4, xy, spv_emit_constant_u32(e, c->u32_type, i), source_variable,
                                        image, image_type);
                spv_emit_branch(e, next);
                spv_emit_label(e, next);
            }
        } else
            advanced_blend_sample(c, si, vec4, xy, 0, source_variable, image, image_type);
        spv_emit_branch(e, done);
        spv_emit_label(e, done);
    }
    spv_emit_void_op(e, SPV_OP_END_INVOCATION_INTERLOCK_EXT, NULL,
                     0); /* OpEndInvocationInterlockEXT; implicitly publishes coherent image writes */
    /* Coverage-only keeps its native integer output. Kill after the interlock suppresses that output on a late
       failure while retaining stencil fail/depth-fail updates and all original guest shader side effects. */
    u32 reject = spv_emit_id(e), finish = spv_emit_id(e);
    u32 discarded = depth_buffer ? spv_emit_unary(e, SPV_OP_LOGICAL_NOT, c->bool_type, kept)
                                 : spv_emit_load(e, c->bool_type, c->discarded);
    spv_emit_selection_merge(e, finish);
    spv_emit_branch_conditional(e, discarded, reject, finish);
    spv_emit_label(e, reject);
    spv_emit_kill(e);
    spv_emit_label(e, finish);
    spv_emit_return(e);
}

ShCaps g_spirv_translate = {.tex_array = SNX_TEX_ARRAY,
                            .uniform_cbufs = 18,
                            .output_layer = 1,
                            .viewport_index = 3,
                            .geometry = 1,
                            .geometry_streams = 1,
                            .geometry_streams_lines_triangles = 1,
                            .float16 = 1,
                            .float64 = 1,
                            .resource_min_lod = 1,
                            .draw_parameters = 1,
                            .quad = 1,
                            .quad_compute = 1,
                            .tessellation = 1};

/* A conservative source-invariance proof for portable coverage reduction. Only these pure register, uniform
   constant and control operations may contribute to the source color. In particular, FSWZADD, PIXLD, input loads,
   clocks, subgroup operations, derivatives, texture reads and memory accesses do not inherit this property from
   their instruction family. New instructions remain unproven until explicitly reviewed here. */
static int mixed_invariant_op(int op) {
    switch (op) {
        case O_NOP:
        case O_EXIT:
        case O_MOV_R:
        case O_MOV_C:
        case O_MOV_I:
        case O_MOV32I:
        case O_FADD_R:
        case O_FADD_C:
        case O_FADD_I:
        case O_FADD32I:
        case O_FMUL_R:
        case O_FMUL_C:
        case O_FMUL_I:
        case O_FMUL32I:
        case O_FFMA_R:
        case O_FFMA_RC:
        case O_FFMA_CR:
        case O_FFMA_I:
        case O_FFMA32I:
        case O_FMNMX_R:
        case O_FMNMX_C:
        case O_FMNMX_I:
        case O_FSET_R:
        case O_FSET_C:
        case O_FSET_I:
        case O_FSETP_R:
        case O_FSETP_C:
        case O_FSETP_I:
        case O_F2F_R:
        case O_F2F_C:
        case O_F2F_I:
        case O_F2I_R:
        case O_F2I_C:
        case O_F2I_I:
        case O_I2F_R:
        case O_I2F_C:
        case O_I2F_I:
        case O_I2I_R:
        case O_I2I_C:
        case O_I2I_I:
        case O_IADD_R:
        case O_IADD_C:
        case O_IADD_I:
        case O_IADD32I:
        case O_IMUL_R:
        case O_IMUL_C:
        case O_IMUL_I:
        case O_IMUL32I:
        case O_LOP_R:
        case O_LOP_C:
        case O_LOP_I:
        case O_LOP32I:
        case O_LOP3_R:
        case O_LOP3_C:
        case O_LOP3_I:
        case O_LDC:
        case O_BRA:
        case O_SSY:
        case O_SYNC:
        case O_PBK:
        case O_BRK:
        case O_PCNT:
        case O_CONT:
        case O_CAL:
        case O_RET:
        case O_PRET:
        case O_PEXIT:
        case O_KIL: return 1;
        default: return 0;
    }
}

/* The pre-draw capture (ShaderInfo.predraw_slots, vk/predraw.c), in the program's first block. In the interlock, the
   draw's first fragment at the pixel (its stamp is not the draw's number, push word 26) fetches each slot's texel
   there, which no fragment of the draw has written yet, into the slot's side image as bits, and stamps the pixel. It
   keeps what it fetched, and the others take the side images' texels. Every read of those slots returns them
   (DirectCtx.predraw). The slots are 2D color textures of one sample, read at the own pixel only, so the fetch at
   gl_FragCoord's pixel is their read. Helper lanes store nothing, and a lane that a later test or discard drops took
   only what the pixel held. (A fetch before the interlock, for a shorter section, cost the same on an RTX 4090) */
/* With cb_bda, in the function's first block: the stage's table address from the push block's member that
   c->cbb_base[0] names, and from the table each used bank's address, guest size and zero word (SH_CB_TABLE_ENTRY) */
static void cbb_prologue(DirectCtx* c, u32 push, const u8* used) {
    const u32 u64 = c->cbb_u64, member = c->cbb_base[0];
    u32 table;
    if (c->dx_id || c->dx_in) { /* a run's draws share one push: each draw's table address from its block's copy */
        const u32 low = SPV(&c->emit, SPV_OP_U_CONVERT, u64, shader_draw_word(c, c->push_off[member] / 4));
        const u32 high = SPV(&c->emit, SPV_OP_U_CONVERT, u64, shader_draw_word(c, c->push_off[member] / 4 + 1));
        table = SPV(&c->emit, SPV_OP_BITWISE_OR, u64, low,
                    SPV(&c->emit, SPV_OP_SHIFT_LEFT_LOGICAL, u64, high, spv_emit_constant64(&c->emit, u64, 32)));
    } else {
        const u32 at =
            SPV(&c->emit, SPV_OP_ACCESS_CHAIN, spv_emit_type_pointer(&c->emit, SPV_STORAGE_PUSH_CONSTANT, u64), push,
                shader_u32(c, member));
        table = spv_emit_load(&c->emit, u64, at);
    }
    for (u32 i = 0; i < 18; i++) {
        c->cbb_base[i] = c->cbb_size[i] = c->cbb_zero[i] = 0;
        if (!used[i]) continue;
        const u32 entry = SPV(&c->emit, SPV_OP_I_ADD, u64, table,
                              SPV(&c->emit, SPV_OP_U_CONVERT, u64, shader_u32(c, i * SH_CB_TABLE_ENTRY)));
        const u32 size_at =
            SPV(&c->emit, SPV_OP_I_ADD, u64, entry, SPV(&c->emit, SPV_OP_U_CONVERT, u64, shader_u32(c, 8)));
        c->cbb_base[i] = spv_emit_load_aligned(&c->emit, u64, spv_emit_address_pointer(&c->emit, u64, entry), 8, 0);
        c->cbb_size[i] = spv_emit_load_aligned(&c->emit, c->u32_type,
                                               spv_emit_address_pointer(&c->emit, c->u32_type, size_at), 4, 0);
        c->cbb_zero[i] =
            SPV(&c->emit, SPV_OP_I_ADD, u64, entry, SPV(&c->emit, SPV_OP_U_CONVERT, u64, shader_u32(c, 12)));
    }
}
static void predraw_prologue(DirectCtx* c, u64 slots, u32 i32, u32 vec4, u32 fragcoord, u32 push, u32 stamp,
                             u32 stamp_type, const u32* side, u32 side_type, const u32* texture_vec4) {
    SpvEmitter* e = &c->emit;
    u32 uvec4 = spv_emit_type_vec4(e, c->u32_type);
    u32 position = spv_emit_load(e, vec4, fragcoord);
    u32 x = spv_emit_unary(e, SPV_OP_CONVERT_F_TO_S, i32, spv_emit_vec4_extract(e, c->f32_type, position, 0));
    u32 y = spv_emit_unary(e, SPV_OP_CONVERT_F_TO_S, i32, spv_emit_vec4_extract(e, c->f32_type, position, 1));
    u32 xy = SPV(e, SPV_OP_COMPOSITE_CONSTRUCT, spv_emit_type_vec2(e, i32), x, y);
    /* the stamp from the push, or a draw_index program's from its block: each draw of a run has its own */
    u32 draw = shader_push_read(c, push, 3, 2, c->u32_type);
    spv_emit_void_op(e, SPV_OP_BEGIN_INVOCATION_INTERLOCK_EXT, NULL, 0);
    u32 old = spv_emit_vec4_extract(e, c->u32_type, spv_emit_image_read(e, uvec4, stamp_type, stamp, xy), 0);
    u32 fresh = spv_emit_binary(e, SPV_OP_I_NOT_EQUAL, c->bool_type, old, draw);
    /* the first fragment keeps what it fetched, the others read what it stored */
    u32 take = spv_emit_id(e), keep = spv_emit_id(e), done = spv_emit_id(e);
    u32 fetched[SH_PREDRAW_MAX], stored[SH_PREDRAW_MAX], k = 0;
    spv_emit_selection_merge(e, done);
    spv_emit_branch_conditional(e, fresh, take, keep);
    spv_emit_label(e, take);
    for (int slot = 0; slot < SH_MAXTEX; slot++) {
        if (!(slots >> slot & 1)) continue;
        u32 texel = spv_emit_image_fetch(e, texture_vec4[slot], c->sampled_type[slot], c->sampler[slot], xy,
                                         spv_emit_constant_u32(e, i32, 0));
        fetched[k] = texture_vec4[slot] == uvec4 ? texel : spv_emit_unary(e, SPV_OP_BITCAST, uvec4, texel);
        spv_emit_image_write(e, side_type, side[k], xy, fetched[k]);
        k++;
    }
    u32 stamped[4] = {draw, c->zero, c->zero, c->zero};
    spv_emit_image_write(e, stamp_type, stamp, xy, spv_emit_vec4_construct(e, uvec4, stamped));
    spv_emit_branch(e, done);
    spv_emit_label(e, keep);
    for (u32 j = 0; j < k; j++) stored[j] = spv_emit_image_read(e, uvec4, side_type, side[j], xy);
    spv_emit_branch(e, done);
    spv_emit_label(e, done);
    /* every slot's phi before the first cast: a block's phis come before its other instructions, and a driver that
       takes the module as it is (RADV) fell in its compile on a second slot's phi after the first one's cast */
    u32 bits[SH_PREDRAW_MAX];
    for (u32 j = 0; j < k; j++) bits[j] = spv_emit_phi2(e, uvec4, fetched[j], take, stored[j], keep);
    k = 0;
    for (int slot = 0; slot < SH_MAXTEX; slot++) {
        if (!(slots >> slot & 1)) continue;
        c->predraw[slot] =
            texture_vec4[slot] == uvec4 ? bits[k] : spv_emit_unary(e, SPV_OP_BITCAST, texture_vec4[slot], bits[k]);
        k++;
    }
    spv_emit_void_op(e, SPV_OP_END_INVOCATION_INTERLOCK_EXT, NULL, 0);
}
/* the texture slots a pre-draw capture can serve (ShaderInfo.tex_predraw_mask) of those read at the own pixel: plain
   2D color textures of one sample, not raw, indexed, compared or reduced */
static u64 predraw_capable(const ShTex* textures, int count, const ShaderInfo* si) {
    u64 slots = 0;
    for (int k = 0; k < count && k < SH_MAXTEX; k++)
        if (textures[k].type == 1 && !textures[k].array && !textures[k].shadow &&
            !(textures[k].flags & (1 | 2 | SNX_TEX_INDEXED)) && !(si->tex_dc_color_mask >> k & 1) &&
            !(si->tex_minmax_mask >> k & 1))
            slots |= 1ull << k;
    return slots;
}
/* A fragment program's plain 2D sample (no offset, depth reference or level other than 0) at a perspective generic's
   (x / w, y / w), or at those mapped onto [0, 1] as clip space maps (ShaderInfo.screen_ndc), the same generic and
   mapping as the program's other such samples (*screen_in, -1 before the first, and *ndc): it reads the fragment's own
   pixel's centre where the vertex stage and the viewport map that generic onto the target (vk/render.c) */
static int screen_sample(const ShFlow* f, u32 i, const u32* sph, int plain, u32 x, u32 y, int* screen_in, int* ndc) {
    int yneg = 0, g = plain ? shader_direct_screen_uv(f, i, x, y) : -1, mode = 0;
    if (g < 0 && plain) {
        g = shader_direct_screen_ndc_uv(f, i, x, y, &yneg);
        mode = 1 + yneg;
    }
    if (g < 0 || shader_ipa_interpolation(sph, (u32)g) != 2 || (*screen_in >= 0 && (*screen_in != g || *ndc != mode)))
        return 0;
    *screen_in = g;
    *ndc = mode;
    return 1;
}
/* A fragment program's plain 2D sample at a generic's (x, y) as the vertex stage wrote them, a generic that isn't
   constant over the primitive and the same one as the program's other such samples (*uv_in, -1 before the first): it
   reads the fragment's own pixel's centre where the vertex stage wrote its position from that generic and the viewport
   maps it onto the target (vk/render.c) */
static int uv_sample(const ShFlow* f, u32 i, const u32* sph, int plain, u32 x, u32 y, int* uv_in) {
    int g = plain ? shader_direct_plain_uv(f, i, x, y) : -1;
    if (g < 0 || shader_ipa_interpolation(sph, (u32)g) == 1 || (*uv_in >= 0 && *uv_in != g)) return 0;
    *uv_in = g;
    return 1;
}

static u32* translate(const u8* code, const u64* insn, u32 max_bytes, int stage, ShaderInfo* si, size_t* word_count,
                      int can_flush, int can_preserve, int can_preserve_f64, int can_subgroup, u32 legacy_fs,
                      const ShFlow* flow, u64* phase);
static u32* to_spirv(const u8* code, const u64* insn, u32 max_bytes, int stage, ShaderInfo* si, size_t* word_count,
                     int can_flush, int can_preserve, int can_preserve_f64, int can_subgroup, u32 legacy_fs,
                     u64* phase) {
    if (!code || !si || !word_count || max_bytes < 96 || stage < ST_VS || stage > ST_CS) return NULL;
    if (stage == ST_CS) {
        ShaderInfo original = *si;
        u32* simple = shader_compute_to_spirv(code, max_bytes, si, word_count, can_flush, can_preserve);
        if (simple) return simple;
        *si = original;
        if (!si->cs_local[0] || !si->cs_local[1] || !si->cs_local[2]) return snx_reject(si, "compute local size");
    }
    u64 pt = phase ? plat_ns() : 0;
    SNX_ZONE(z_snx_decode, "shader decode");
    u32 len;
    shader_hash(code, max_bytes, &len);
    ShFlow f;
    if (!shader_flow_init(&f, insn, len / 8)) return snx_reject(si, "out of memory");
    SNX_ZONE_END(z_snx_decode);
    if (phase) phase[PH_DECODE] += plat_ns() - pt;
    u32* r = translate(code, insn, max_bytes, stage, si, word_count, can_flush, can_preserve, can_preserve_f64,
                       can_subgroup, legacy_fs, &f, phase);
    shader_flow_free(&f);
    return r;
}

/* A memory slot is keyed by its compacted probe, never by the constant-buffer address of an ordinary bindless one. */
static int direct_memh_slot(const ShFlow* flow, ShaderInfo* si, u32 memh_at[SH_MEMH_MAX], u32* nmemh,
                            ShTex textures[SH_MAXTEX], int* texture_count, u32 use, u32 reg, u32 type, u32 array,
                            u32 shadow, u32 ms) {
    u32 probe = shader_direct_memory_handle(flow, si, memh_at, nmemh, use, reg);
    if (probe == SH_PROBE_NONE) return -1;
    for (int k = 0; k < *texture_count; k++) {
        ShTex* t = &textures[k];
        if ((t->flags & SNX_TEX_MEMORY) && t->cbuf_off == probe && t->type == type && t->array == array &&
            t->shadow == shadow && ((t->flags >> 1) & 1) == ms)
            return k;
    }
    if (*texture_count >= SH_MAXTEX) return -2;
    int slot = (*texture_count)++;
    textures[slot] = (ShTex){
        .cbuf_off = probe,
        .type = type,
        .array = array,
        .shadow = shadow,
        .bindless = 1,
        .flags = SNX_TEX_MEMORY | (ms ? 2 : 0),
    };
    return slot;
}

/* to_spirv's translation, once flow holds the program's words and what dataflow.c's searches ask of them */
/* ---- a vertex program's own attribute fetch (ShCaps.vertex_fetch, docs/dev/gpu-draw-path.md step 8) ---- */

/* word k of the vertex stage's record in the draw's words: the window offset in x of SH_PUSH_TEX_WORDS (16-byte
   units), plus k */
static u32 fetch_word(DirectCtx* c, u32 k) {
    const u32 at = shader_push_read(c, c->cbw_push, c->words_member, 0, c->u32_type);
    return spv_emit_uniform_component(&c->emit, c->tbl_words_ptr, c->tbl_words, c->zero,
                                      spv_emit_iadd_u32(&c->emit, c->u32_type, at, shader_u32(c, k / 4)),
                                      shader_u32(c, k & 3), c->u32_type);
}
static u32 fetch_pair64(DirectCtx* c, u32 t64, u32 low, u32 high) {
    return SPV(
        &c->emit, SPV_OP_BITWISE_OR, t64, SPV(&c->emit, SPV_OP_U_CONVERT, t64, low),
        SPV(&c->emit, SPV_OP_SHIFT_LEFT_LOGICAL, t64, SPV(&c->emit, SPV_OP_U_CONVERT, t64, high),
                        spv_emit_constant64(&c->emit, t64, 32)));
}
static u32 fetch_bits(DirectCtx* c, u32 v, u32 offset, u32 count) {
    return spv_emit_ternary(&c->emit, SPV_OP_BIT_FIELD_U_EXTRACT, c->u32_type, v, shader_u32(c, offset),
                            shader_u32(c, count));
}
static u32 fetch_select(DirectCtx* c, u32 cond, u32 a, u32 b) {
    return spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->u32_type, cond, a, b);
}
static u32 fetch_flag(DirectCtx* c, u32 info, u32 bit) {
    return SPV(&c->emit, SPV_OP_I_NOT_EQUAL, c->bool_type,
                           SPV(&c->emit, SPV_OP_BITWISE_AND, c->u32_type, info, shader_u32(c, bit)),
                           c->zero);
}
/* The fetch of each generic attribute in mask, in the function's first block before its code, into the attribute's
   private vec4 (inputs[i], of input_vec_type[i]), which every read of the attribute reads: as sm86_translate.c's
   vertex_fetch_prologue, whose decode it shares (vertex_fetch.h). The element is the vertex's (VertexIndex holds
   the draw's first vertex and vertex offset), or for an attribute stepped per instance firstInstance +
   (InstanceIndex - firstInstance) / divisor, BaseInstance being firstInstance. u32_ptr: the Function pointer type to a
   u32 */
static void maxwell_fetch_prologue(DirectCtx* c, const ShaderInfo* si, const VfTypes* vt, u32 mask, const u32* inputs,
                                   const u32* input_vec_type, u32 vertex_index, u32 instance_index,
                                   u32 base_instance, u32 u32_ptr) {
    /* the format's shape (cb bytes a component, pk the packed format, nc components) and the attribute's words */
    const u32 cbv = spv_emit_function_variable_init(&c->emit, u32_ptr, c->zero),
              pkv = spv_emit_function_variable_init(&c->emit, u32_ptr, c->zero),
              ncv = spv_emit_function_variable_init(&c->emit, u32_ptr, c->zero);
    u32 wv[5];
    for (u32 j = 0; j < 5; j++) wv[j] = spv_emit_function_variable_init(&c->emit, u32_ptr, c->zero);
    const u32 elem = spv_emit_function_variable_init(&c->emit, u32_ptr, c->zero);
    const u32 t64 = vt->t_u64;
    const u32 scratch = fetch_pair64(c, t64, fetch_word(c, SH_RECORD_SCRATCH), fetch_word(c, SH_RECORD_SCRATCH + 1));
    const u32 vertex = spv_emit_load(&c->emit, c->u32_type, vertex_index);
    const u32 first = spv_emit_load(&c->emit, c->u32_type, base_instance);
    const u32 since = SPV(&c->emit, SPV_OP_I_SUB, c->u32_type,
                                      spv_emit_load(&c->emit, c->u32_type, instance_index), first);
    for (u32 i = 0; i < 32; i++) {
        if (!(mask >> i & 1)) continue;
        const u32 rec = SH_RECORD_FETCH_TEX(snx_popcount64(mask & ((1u << i) - 1)));
        const u32 addr = fetch_pair64(c, t64, fetch_word(c, rec), fetch_word(c, rec + 1));
        const u32 lim = SPV(&c->emit, SPV_OP_I_ADD, t64, addr,
                                        SPV(&c->emit, SPV_OP_U_CONVERT, t64, fetch_word(c, rec + 2)));
        const u32 word = fetch_word(c, rec + 3);
        const u32 stride =
            SPV(&c->emit, SPV_OP_BITWISE_AND, c->u32_type, word, shader_u32(c, SH_ATTR_STRIDE_MASK));
        /* the format: the pipeline's where it names the attribute's (SH_SPEC_FETCH), so that the driver compiles
           the fetch of that format alone, else the record's, any format a draw has */
        const u32 named = spv_emit_spec_constant_u32(&c->emit, c->u32_type, SH_SPEC_FETCH + i, 0);
        const u32 info = fetch_select(c, fetch_flag(c, named, SH_FETCH_KNOWN), named, word);
        const u32 size = fetch_bits(c, info, SH_ATTR_SIZE_SHIFT, 6), type = fetch_bits(c, info, SH_ATTR_TYPE_SHIFT, 3);
        const u32 instanced = fetch_flag(c, info, SH_ATTR_INSTANCED), constant = fetch_flag(c, info, SH_ATTR_CONSTANT),
                  bgra = fetch_flag(c, info, SH_ATTR_BGRA);
        u32 divisor = fetch_word(c, rec + 4);
        divisor = fetch_select(c, SPV(&c->emit, SPV_OP_I_EQUAL, c->bool_type, divisor, c->zero),
                               shader_u32(c, 1), divisor);
        /* the division only for an attribute stepped per instance: the flag is the draw's, the same in every lane */
        spv_emit_store(&c->emit, elem, vertex);
        const u32 per_instance = spv_emit_id(&c->emit), stepped = spv_emit_id(&c->emit);
        spv_emit_selection_merge(&c->emit, stepped);
        spv_emit_branch_conditional(&c->emit, instanced, per_instance, stepped);
        spv_emit_label(&c->emit, per_instance);
        spv_emit_store(
            &c->emit, elem,
            spv_emit_iadd_u32(&c->emit, c->u32_type, first, SPV(&c->emit, SPV_OP_U_DIV, c->u32_type, since, divisor)));
        spv_emit_branch(&c->emit, stepped);
        spv_emit_label(&c->emit, stepped);
        const u32 element = spv_emit_load(&c->emit, c->u32_type, elem);
        const int integer = si->attr_int_mask >> i & 1;
        const u32 at = SPV(&c->emit, SPV_OP_I_ADD, t64, addr,
                                       SPV(&c->emit, SPV_OP_I_MUL, t64,
                                                       SPV(&c->emit, SPV_OP_U_CONVERT, t64, element),
                                                       SPV(&c->emit, SPV_OP_U_CONVERT, t64, stride)));
        const u32 al =
            SPV(&c->emit, SPV_OP_BITWISE_AND, t64, at, spv_emit_constant64(&c->emit, t64, ~(u64)3));
        const u32 sh = SPV(
            &c->emit, SPV_OP_SHIFT_LEFT_LOGICAL, c->u32_type,
            SPV(&c->emit, SPV_OP_BITWISE_AND, c->u32_type,
                            SPV(&c->emit, SPV_OP_U_CONVERT, c->u32_type, at), shader_u32(c, 3)),
            shader_u32(c, 3));
        /* the shape of the attribute's format, the same in every lane: the switch only sets three numbers. An
           attribute marked constant takes the default, a format of no component */
        spv_emit_store(&c->emit, cbv, c->zero);
        spv_emit_store(&c->emit, pkv, c->zero);
        spv_emit_store(&c->emit, ncv, c->zero);
        u32 merge = spv_emit_id(&c->emit), literals[VF_SIZES], labels[VF_SIZES];
        for (u32 f = 0; f < VF_SIZES; f++) {
            literals[f] = g_vf_sizes[f].code;
            labels[f] = spv_emit_id(&c->emit);
        }
        const u32 selector = fetch_select(c, constant, c->zero, size);
        spv_emit_selection_merge(&c->emit, merge);
        spv_emit_switch_u32(&c->emit, selector, merge, literals, labels, VF_SIZES);
        for (u32 f = 0; f < VF_SIZES; f++) {
            const u32 code = g_vf_sizes[f].code;
            spv_emit_label(&c->emit, labels[f]);
            spv_emit_store(&c->emit, cbv, shader_u32(c, g_vf_sizes[f].comp));
            spv_emit_store(&c->emit, pkv, shader_u32(c, code == 0x30 ? 1u : code == 0x31 ? 2u : 0u));
            spv_emit_store(&c->emit, ncv, shader_u32(c, g_vf_sizes[f].n));
            spv_emit_branch(&c->emit, merge);
        }
        spv_emit_label(&c->emit, merge);
        const u32 cb = spv_emit_load(&c->emit, c->u32_type, cbv), pk = spv_emit_load(&c->emit, c->u32_type, pkv),
                  nc = spv_emit_load(&c->emit, c->u32_type, ncv);
        /* the first four words in one load of 16 bytes where the stream holds them, else word by word (a word past
           its end 0); the fifth only for an attribute that does not start on a word */
        const u32 whole = SPV(&c->emit, SPV_OP_U_LESS_THAN_EQUAL, c->bool_type,
                              SPV(&c->emit, SPV_OP_I_ADD, t64, al, spv_emit_constant64(&c->emit, t64, 16)), lim);
        const u32 by_vec = spv_emit_id(&c->emit), by_word = spv_emit_id(&c->emit), loaded = spv_emit_id(&c->emit);
        spv_emit_selection_merge(&c->emit, loaded);
        spv_emit_branch_conditional(&c->emit, whole, by_vec, by_word);
        spv_emit_label(&c->emit, by_vec);
        /* the stream holds all 16 bytes: four plain loads, no word checked against its end (a 16-byte load of a
           uvec4 aligned to 4 crashed RADV's compiler in Mesa 26.2.6) */
        for (u32 j = 0; j < 4; j++) {
            const u32 at = j ? SPV(&c->emit, SPV_OP_I_ADD, t64, al, spv_emit_constant64(&c->emit, t64, 4u * j)) : al;
            spv_emit_store(&c->emit, wv[j],
                           spv_emit_load_aligned(&c->emit, c->u32_type,
                                                 spv_emit_address_pointer(&c->emit, c->u32_type, at), 4, 0));
        }
        spv_emit_branch(&c->emit, loaded);
        spv_emit_label(&c->emit, by_word);
        for (u32 j = 0; j < 4; j++) spv_emit_store(&c->emit, wv[j], vf_word(vt, al, lim, scratch, j));
        spv_emit_branch(&c->emit, loaded);
        spv_emit_label(&c->emit, loaded);
        spv_emit_store(&c->emit, wv[4], c->zero);
        const u32 fifth = spv_emit_id(&c->emit), have = spv_emit_id(&c->emit);
        /* the condition before the merge: OpSelectionMerge must be the block's second-to-last instruction */
        const u32 unaligned = SPV(&c->emit, SPV_OP_I_NOT_EQUAL, c->bool_type, sh, c->zero);
        spv_emit_selection_merge(&c->emit, have);
        spv_emit_branch_conditional(&c->emit, unaligned, fifth, have);
        spv_emit_label(&c->emit, fifth);
        spv_emit_store(&c->emit, wv[4], vf_word(vt, al, lim, scratch, 4));
        spv_emit_branch(&c->emit, have);
        spv_emit_label(&c->emit, have);
        u32 w[5], aw[4], r[4], wd[4];
        for (u32 j = 0; j < 5; j++) w[j] = spv_emit_load(&c->emit, c->u32_type, wv[j]);
        vf_align(vt, w, 5, sh, 4, aw);
        for (u32 k = 0; k < 4; k++) vf_component_dyn(vt, cb, pk, nc, aw, k, &r[k], &wd[k]);
        /* BGRA8: the first and third components swap */
        const u32 x = r[0];
        r[0] = fetch_select(c, bgra, r[2], x);
        r[2] = fetch_select(c, bgra, x, r[2]);
        /* the private vec4 of the attribute's Input type: a float's bits as a float, an integer's as they are */
        const u32 comp_type = integer ? ((si->attr_sint_mask >> i & 1) ? vt->t_i32 : c->u32_type) : c->f32_type;
        u32 value[4];
        for (u32 k = 0; k < 4; k++) {
            value[k] = vf_decode(vt, r[k], wd[k], type, k, integer);
            if (comp_type != c->u32_type) value[k] = spv_emit_unary(&c->emit, SPV_OP_BITCAST, comp_type, value[k]);
        }
        spv_emit_store(&c->emit, inputs[i], spv_emit_vec4_construct(&c->emit, input_vec_type[i], value));
    }
}
static u32* translate(const u8* code, const u64* insn, u32 max_bytes, int stage, ShaderInfo* si, size_t* word_count,
                      int can_flush, int can_preserve, int can_preserve_f64, int can_subgroup, u32 legacy_fs,
                      const ShFlow* flow, u64* phase) {
    u64 pt = 0; /* set just before the dataflow timing below */
    u32 n = flow->n, clip;
    u32 sph[20];
    for (u32 i = 0; i < 20; i++) sph[i] = snx_ld_le32(code + i * 4);
    /* a fragment program's legacy varyings read through generics 17-31 (shader_legacy_varyings) interpolate as the header's
       color map (word 14: the diffuse and specular colors' components, 2 bits each as a generic's) and texture
       coordinate map (bytes 0x3c-0x45, one a coordinate) give them; the back colors and the fog have no map, and
       take the default an unmarked input has */
    for (u32 g = 0; g < 15; g++) {
        u32 generic = LEGACY_GENERIC + g, mode = 0, shift = generic % 4 * 8;
        if (!(legacy_fs >> g & 1)) continue;
        if (g < 2) mode = sph[14] >> (8 * g) & 0xff;
        if (g >= 5) mode = sph[15 + (g - 5) / 4] >> ((g - 5) % 4 * 8) & 0xff;
        sph[6 + generic / 4] = (sph[6 + generic / 4] & ~(0xffu << shift)) | mode << shift;
    }
    u32 target = stage == ST_CS ? 0 : sph[18];
    if (stage == ST_FS && (sph[19] & ~3u)) return snx_reject(si, "fragment output beyond depth and mask");
    if ((si->advanced_blend_mask & SH_CAPTURE_SOURCE) &&
        (target >> (4 * (si->capture_outputs ? si->capture_outputs : 1))))
        return snx_reject(si, "capture validity collides with guest color outputs");
    if (si->late_depth && (sph[19] & 2u)) return snx_reject(si, "late depth replacement");
    /* the sample mask (SPH word 19 bit 0) and depth (bit 1) follow the colours, in that order */
    int passthrough = stage == ST_GS && (sph[0] >> 24 & 1);
    u8 used[255] = {0};
    u8 pred_used[7] = {0};
    u8 inputs_used[32] = {0};
    u8 outputs_used[32] = {0};
    int indexed_store = 0;
    int position_used = 0, layer_output_used = 0, layer_input_used = 0, point_size_used = 0;
    int viewport_used = 0, viewport_mask_one = 0; /* and a viewport mask of viewport 0 written */
    /* the stages between the vertex and fragment ones: their input arrays' length (32 for tessellation, the input
       primitive's vertices for geometry), the control program's output vertices, and what they read and write */
    int between = stage == ST_TCS || stage == ST_TES || stage == ST_GS;
    u32 in_vertices = stage == ST_GS ? si->rt_int_mask : 32, out_vertices = stage == ST_TCS ? sph[2] >> 24 : 0;
    u8 patch_used[30] = {0};
    int levels_used = 0, position_in_used = 0, primitive_id_used = 0, tess_coord_used = 0, invocation_used = 0;
    int point_in_used = 0;
    u32 clip_in_used = 0;
    int last = stage != ST_TCS && !(si->clip_enable & SNX_SH_NOT_LAST); /* before rasterization */
    u32 clip_used = 0;
    u8 cbuf_used[18] = {0};
    u32 cbuf_max[18] = {0};
    ShTex textures[SH_MAXTEX] = {0};
    int texture_count = 0;
    u32 memh_at[SH_MEMH_MAX] = {0}, nmemh = 0;
    si->nmemh = 0;
    si->memh_none = 0;
    si->memh_why[0] = 0;
    u64 tex_read = 0, tex_elsewhere = 0; /* slots read, and of them read elsewhere than the fragment's own pixel */
    u64 tex_asked = 0;                   /* slots TXQ or TMML name: their size, levels or level of detail asked */
    u64 tex_screen = 0; /* slots sampled at the own pixel's centre, if the draw agrees (screen_sample) */
    int screen_in = -1, screen_ndc = 0;
    u64 tex_uv = 0; /* slots sampled at a generic's (x, y), the own pixel's centre if the draw agrees (uv_sample) */
    int uv_in = -1;
    u64 tex_query = 0;                   /* slots a TXQ alone names: their type is the key's hint, or 2D */
    ShaderInfo image_info = {0};
    int needs_fragcoord = stage == ST_FS && (si->advanced_blend_mask & SH_ALPHA_COVERAGE_DITHER);
    int needs_frontface = 0;
    int needs_point_coord = 0, needs_sample_id = 0, needs_coverage = 0;
    int needs_demote = 0, has_discard = 0;
    int advanced_blend = stage == ST_FS && si->advanced_blend != 0;
    int needs_image_query = 0, needs_derivatives = 0, needs_clock = 0;
    int needs_instance = 0;
    int needs_draw_params = 0; /* a vertex program reads NVN's draw parameters (shader.h SH_CB0_) */
    int needs_local_id = 0, needs_group_id = 0;
    int needs_scale = 0, needs_texel_scale = 0, needs_frag_y = 0;
    /* the varying passes (shader.h, SH_VARYING_): the inputs the position pass takes, whether an IPA reads one where
       the pass has its value, the generics plain IPAs read with perspective, and whether an indexed IPA reads any */
    u32 pos_in = stage == ST_FS ? shader_varying_position_mask(si->varying) : 0, smooth_in = 0;
    int needs_frag_ndc = 0, ipa_indexed = 0;
    int pv_flat = stage == ST_FS && (si->varying & 3) == SH_VARYING_GEOMETRY;
    int per_vertex_in = (stage == ST_FS && (si->varying & 3) == SH_VARYING_BARYCENTRIC) || pv_flat;
    u32 pv_mask = 0, pv_slot = SH_VARYING_SLOT(si->varying), position_slot = stage == ST_VS ? si->position_copy : 0;
    int needs_glsl = 0, needs_f16 = 0, needs_f64 = 0, needs_i64 = 0;
    int has_flow = 0, has_calls = 0, has_barrier = 0, converge;
    u32 wait_label = 0;
    int first_indexed[SH_INDEXED_TABLES] = {0}, indexed_count = 0, indexed_table[SH_MAXTEX] = {0}, k_indexed;
    int indexed_shadow = 0;
    int has_stack = 0, has_pexit = 0, has_conditional_exit = 0;
    int has_return = 0; /* a PRET or a RET, which the CRS stack's static walk resolves as it does a PBK and a BRK */
    int needs_local = 0, needs_shared = 0, needs_subgroup = 0, needs_atomic_cas = 0, lane_used = 0, needs_quad = 0;
    int votes = 0, swizzle_lanes = 0; /* VOTE or SHFL; FSWZADD whose lanes take different modes */
    int quad_reads = 0;               /* a fragment program's SHFL within its quad that reads another pixel of it */
    int needs_gather_extended = 0;
    int fp32_flush = 0, fp32_preserve = 0;
    u32 out_reg = 0;
    if (stage == ST_FS)
        for (int rt = 0; rt < 8; rt++)
            if ((target >> (rt * 4)) & 15) {
                if (out_reg > 251) return snx_reject(si, "fragment output registers");
                for (int k = 0; k < 4; k++)
                    if (target & (1u << (rt * 4 + k))) used[out_reg + k] = 1;
                out_reg += 4;
            }
    if (stage == ST_FS && (sph[19] & 3u)) {
        if (sph[19] & 1u) used[out_reg] = 1;
        if (sph[19] & 2u) used[out_reg + 1] = 1;
    }
    pt = phase ? plat_ns() : 0;
    SNX_ZONE(z_snx_dataflow, "shader dataflow");
    int has_exit = 0, mixed_sample_invariant = stage == ST_FS;
    /* the TEX.B instructions that choose among constant buffer handles, and the first one (ShaderInfo.chosen_tex) */
    u32 chosen_tex = 0;
    char chosen_why[sizeof si->chosen_why] = {0};
    for (u32 i = 11; i < n; i++) {
        if (!IDX_OK(i)) continue;
        const Op* op = flow->op[i];
        if (!op || !mixed_invariant_op(op->id)) mixed_sample_invariant = 0;
        if (!op || !shader_supported(insn[i], op->id) || !shader_stage_has(insn[i], op->id, stage)) {
            if (op && op->id == O_TEXS)
                snprintf(si->first_unsupported, sizeof si->first_unsupported, "TEXS encoding %u, fp32 %u",
                         B(insn[i], 53, 4), B(insn[i], 59, 1));
            else if (op && op->id == O_TLDS)
                snprintf(si->first_unsupported, sizeof si->first_unsupported, "TLDS encoding %u mask %u fp32 %u",
                         B(insn[i], 53, 4), B(insn[i], 50, 3), B(insn[i], 59, 1));
            else if (op && op->id == O_TXD)
                snprintf(si->first_unsupported, sizeof si->first_unsupported, "TXD dim %u offset %u", B(insn[i], 28, 3),
                         B(insn[i], 35, 1));
            else if (op && (op->id == O_HADD2_R || op->id == O_HADD2_C || op->id == O_HADD2_I || op->id == O_HADD2_32I))
                snprintf(si->first_unsupported, sizeof si->first_unsupported,
                         "HADD2 kind %d merge %u swa %u swb %u sat %u", op->id - O_HADD2_R, B(insn[i], 49, 2),
                         B(insn[i], 47, 2), B(insn[i], 28, 2), B(insn[i], 32, 1));
            else if (op && op->id >= O_XMAD_R && op->id <= O_XMAD_I)
                snprintf(si->first_unsupported, sizeof si->first_unsupported, "XMAD %d m%u c%u x%u s%u%u h%u p%u g%u",
                         op->id - O_XMAD_R, B(insn[i], 50, op->id == O_XMAD_CR || op->id == O_XMAD_RC ? 2 : 3),
                         B(insn[i], 47, 1),
                         op->id == O_XMAD_CR || op->id == O_XMAD_RC ? B(insn[i], 54, 1) : B(insn[i], 38, 1),
                         B(insn[i], 48, 1), B(insn[i], 49, 1), B(insn[i], 53, 1),
                         op->id == O_XMAD_RC ? 0 : B(insn[i], op->id == O_XMAD_CR ? 55 : 36, 1),
                         op->id == O_XMAD_RC ? 0 : B(insn[i], op->id == O_XMAD_CR ? 56 : 37, 1));
            else if (op && op->id == O_LDC)
                snprintf(si->first_unsupported, sizeof si->first_unsupported, "LDC size %u index %u addr %u",
                         B(insn[i], 48, 3), B(insn[i], 36, 5), B(insn[i], 8, 8));
            else if (op && op->id >= O_ISETP_R && op->id <= O_ISETP_I)
                snprintf(si->first_unsupported, sizeof si->first_unsupported, "ISETP kind %d cmp %u uns %u x %u cc %u",
                         op->id - O_ISETP_R, B(insn[i], 49, 3), B(insn[i], 48, 1), B(insn[i], 43, 1),
                         B(insn[i], 47, 1));
            else if (op && op->id >= O_F2F_R && op->id <= O_F2F_I)
                snprintf(si->first_unsupported, sizeof si->first_unsupported,
                         "F2F kind %d dst %u src %u rnd %u int %u sat %u cc %u", op->id - O_F2F_R, B(insn[i], 8, 2),
                         B(insn[i], 10, 2), B(insn[i], 39, 2), B(insn[i], 42, 1), B(insn[i], 50, 1), B(insn[i], 47, 1));
            else if (op && op->id >= O_F2I_R && op->id <= O_F2I_I)
                snprintf(si->first_unsupported, sizeof si->first_unsupported,
                         "F2I kind %d dst %u src %u rnd %u signed %u cc %u", op->id - O_F2I_R, B(insn[i], 8, 2),
                         B(insn[i], 10, 2), B(insn[i], 39, 2), B(insn[i], 12, 1), B(insn[i], 47, 1));
            else if (op && op->id >= O_I2F_R && op->id <= O_I2F_I)
                snprintf(si->first_unsupported, sizeof si->first_unsupported,
                         "I2F kind %d dst %u src %u signed %u sel %u cc %u", op->id - O_I2F_R, B(insn[i], 8, 2),
                         B(insn[i], 10, 2), B(insn[i], 13, 1), B(insn[i], 41, 2), B(insn[i], 47, 1));
            else if (op && op->id == O_ALD)
                snprintf(si->first_unsupported, sizeof si->first_unsupported,
                         "ALD addr %u count %u index %u bit32 %u dst %u", B(insn[i], 20, 10), B(insn[i], 47, 2) + 1,
                         B(insn[i], 8, 8), B(insn[i], 32, 1), B(insn[i], 0, 8));
            else if (op && op->id == O_IPA)
                snprintf(si->first_unsupported, sizeof si->first_unsupported, "IPA addr %u bit38 %u bit51 %u mode %u",
                         B(insn[i], 30, 8) * 4, B(insn[i], 38, 1), B(insn[i], 51, 1), B(insn[i], 54, 2));
            else if (op && op->id == O_IADD32I)
                snprintf(si->first_unsupported, sizeof si->first_unsupported, "IADD32I po %u x %u cc %u sat %u",
                         B(insn[i], 55, 2), B(insn[i], 53, 1), B(insn[i], 52, 1), B(insn[i], 54, 1));
            else if (op &&
                     (op->id == O_ISCADD_R || op->id == O_ISCADD_C || op->id == O_ISCADD_I || op->id == O_ISCADD32I))
                snprintf(si->first_unsupported, sizeof si->first_unsupported, "ISCADD kind %d avg %u shift %u cc %u",
                         op->id - O_ISCADD_R, op->id == O_ISCADD32I ? 0 : B(insn[i], 48, 2),
                         B(insn[i], op->id == O_ISCADD32I ? 53 : 39, 5),
                         B(insn[i], op->id == O_ISCADD32I ? 52 : 47, 1));
            else if (op && (op->id == O_IADD_R || op->id == O_IADD_C || op->id == O_IADD_I))
                snprintf(si->first_unsupported, sizeof si->first_unsupported, "IADD kind %d avg %u x %u cc %u sat %u",
                         op->id - O_IADD_R, B(insn[i], 48, 2), B(insn[i], 43, 1), B(insn[i], 47, 1), B(insn[i], 50, 1));
            else if (op && (op->id == O_I2I_R || op->id == O_I2I_C || op->id == O_I2I_I))
                snprintf(si->first_unsupported, sizeof si->first_unsupported,
                         "I2I kind %d dst %u src %u signed %u%u sel %u neg %u abs %u", op->id - O_I2I_R,
                         B(insn[i], 8, 2), B(insn[i], 10, 2), B(insn[i], 12, 1), B(insn[i], 13, 1), B(insn[i], 41, 2),
                         B(insn[i], 45, 1), B(insn[i], 49, 1));
            else if (op && (op->id == O_SHR_R || op->id == O_SHR_C || op->id == O_SHR_I))
                snprintf(si->first_unsupported, sizeof si->first_unsupported,
                         "SHR kind %d sign %u wrap %u reverse %u xmode %u cc %u", op->id - O_SHR_R, B(insn[i], 48, 1),
                         B(insn[i], 39, 1), B(insn[i], 40, 1), B(insn[i], 43, 2), B(insn[i], 47, 1));
            else if (op && (op->id == O_ISET_R || op->id == O_ISET_C || op->id == O_ISET_I))
                snprintf(si->first_unsupported, sizeof si->first_unsupported,
                         "ISET kind %d cmp %u uns %u x %u cc %u bool %u", op->id - O_ISET_R, B(insn[i], 49, 3),
                         B(insn[i], 48, 1), B(insn[i], 43, 1), B(insn[i], 47, 1), B(insn[i], 45, 2));
            else if (op && (op->id == O_TXQ || op->id == O_TXQ_B))
                snprintf(si->first_unsupported, sizeof si->first_unsupported, "%s q%u mask%u off%u", op->name,
                         B(insn[i], 22, 6), B(insn[i], 31, 4), B(insn[i], 36, 13));
            else if (op && (op->id == O_TLD || op->id == O_TLD_B))
                snprintf(si->first_unsupported, sizeof si->first_unsupported, "%s ty%u lod%u lc%u toff%u ms%u mask%u",
                         op->name, B(insn[i], 28, 3), B(insn[i], 55, 1), B(insn[i], 54, 1), B(insn[i], 35, 1),
                         B(insn[i], 50, 1), B(insn[i], 31, 4));
            else if (op && (op->id == O_TLD4 || op->id == O_TLD4_B || op->id == O_TLD4S))
                snprintf(si->first_unsupported, sizeof si->first_unsupported,
                         "%s dc%u ao%u comp%u fp16%u da%u db%u mask%u off%u toff%u lc%u", op->name, B(insn[i], 50, 1),
                         B(insn[i],
                           op->id == O_TLD4S    ? 51
                           : op->id == O_TLD4_B ? 36
                                                : 54,
                           op->id == O_TLD4S ? 1 : 2),
                         B(insn[i],
                           op->id == O_TLD4S    ? 52
                           : op->id == O_TLD4_B ? 38
                                                : 56,
                           2),
                         op->id == O_TLD4S ? B(insn[i], 55, 1) : 0, B(insn[i], 0, 8), B(insn[i], 28, 8),
                         B(insn[i], 31, 4), B(insn[i], 36, 13),
                         B(insn[i],
                           op->id == O_TLD4_B  ? 36
                           : op->id == O_TLD4S ? 51
                                               : 54,
                           op->id == O_TLD4S ? 1 : 2),
                         op->id == O_TLD4_B ? B(insn[i], 40, 1) : 0);
            else if (op && op->id == O_AST)
                snprintf(si->first_unsupported, sizeof si->first_unsupported, "AST addr %u count %u idxreg %u reg %u",
                         B(insn[i], 20, 10), B(insn[i], 47, 2) + 1, B(insn[i], 8, 8), B(insn[i], 0, 8));
            else if (op && (op->id == O_TEX || op->id == O_TEX_B))
                snprintf(si->first_unsupported, sizeof si->first_unsupported,
                         "%s ty%u lod%u dc%u mask%u off%u aoffi%u lc%u", op->name, B(insn[i], 28, 3),
                         B(insn[i], op->id == O_TEX_B ? 37 : 55, 3), B(insn[i], 50, 1), B(insn[i], 31, 4),
                         B(insn[i], 36, 13), B(insn[i], op->id == O_TEX_B ? 36 : 54, 1),
                         B(insn[i], op->id == O_TEX_B ? 40 : 58, 1));
            else /* the word too, to decode which form of it is missing */
                snprintf(si->first_unsupported, sizeof si->first_unsupported, "%s %016llx",
                         op ? op->name : "unknown opcode", (unsigned long long)insn[i]);
            si->unsupported = 1;
            snx_refuse_reason(si);
            return NULL;
        }
        /* an opcode taken here that no root of sail/sm53.sail writes would be dropped: refused, the no-ops aside */
        if (!sm53_sail_takes(op->id) && op->id != O_NOP && op->id != O_DEPBAR && op->id != O_VOTE_VTG) {
            snprintf(si->first_unsupported, sizeof si->first_unsupported, "%s %016llx: no family writes it", op->name,
                     (unsigned long long)insn[i]);
            si->unsupported = 1;
            snx_refuse_reason(si);
            return NULL;
        }
        if (op->id == O_BRA || (op->id == O_CAL && !B(insn[i], 5, 1)) || op->id == O_PRET) {
            u32 target_index = bra_target(insn[i], i);
            if (target_index >= n || !IDX_OK(target_index)) return snx_reject(si, "branch target");
            has_flow = 1;
            if (op->id == O_CAL) has_calls = 1;
            if (op->id == O_PRET) has_return = 1;
        }
        if ((op->id == O_CAL && B(insn[i], 5, 1)) || op->id == O_JCAL) has_flow = has_calls = 1;
        if (op->id == O_JMP || op->id == O_JMX) has_flow = 1;
        if ((op->id == O_CAL || op->id == O_JCAL || op->id == O_JMP || op->id == O_JMX) && B(insn[i], 5, 1)) {
            u32 bank = B(insn[i], 36, 5), off = B(insn[i], 20, 16);
            if (bank >= 18 || (off & 3)) return snx_reject(si, "indirect branch constant buffer");
            cbuf_used[bank] = 1;
            cbuf_max[bank] = op->id == O_JMX ? 65536 : ((off | 15u) + 1);
        }
        if (op->id == O_RET) has_flow = has_return = 1;
        if ((op->id == O_RED || op->id == O_ATOM) &&
            shader_global_atomic_opcode(insn[i], op->id == O_RED) == 0xffffffffu)
            needs_atomic_cas = 1;
        if (op->id == O_ATOMS && shader_shared_atomic_opcode(insn[i]) == 0xffffffffu) needs_atomic_cas = 1;
        if ((op->id == O_SURED && (B(insn[i], 24, 3) == 3 || B(insn[i], 24, 3) == 4)) ||
            (op->id == O_SUATOM && (B(insn[i], 29, 4) == 3 || B(insn[i], 29, 4) == 4)))
            needs_atomic_cas = 1;
        if (op->id == O_BRX) has_flow = 1;
        /* Thread and block ids require compute's invocation and workgroup builtins. */
        if (op->id == O_S2R && stage == ST_CS) {
            u32 sr = B(insn[i], 20, 8);
            needs_local_id |= sr >= 0x20 && sr <= 0x23;
            needs_group_id |= sr >= 0x25 && sr <= 0x27;
        }
        if (op->id == O_S2R && stage == ST_FS && B(insn[i], 20, 8) == 0x13) needs_demote = 1; /* the helper query */
        if (op->id == O_S2R || op->id == O_CS2R) {
            u32 sr = B(insn[i], 20, 8);
            int scope_bit = sr >= 0x50 && sr <= 0x53 ? (sr < 0x52 ? 1 : 2) : 0;
            if (scope_bit && !(g_spirv_translate.clock_scopes & scope_bit))
                return snx_reject(si, "shader clock unavailable");
            if (scope_bit) needs_clock = 1;
        }
        if (op->id == O_PIXLD) {
            if (B(insn[i], 31, 3) == 5)
                needs_sample_id = 1;
            else
                needs_coverage = 1;
        }
        if (op->id == O_SSY || op->id == O_PBK || op->id == O_PCNT) {
            u32 target_index = bra_target(insn[i], i);
            if (target_index >= n || !IDX_OK(target_index)) return snx_reject(si, "control stack target");
            has_flow = has_stack = 1;
        }
        if (op->id == O_PEXIT) {
            u32 target_index = bra_target(insn[i], i);
            if (target_index >= n || !IDX_OK(target_index)) return snx_reject(si, "PEXIT target");
            has_flow = has_stack = has_pexit = 1;
        }
        if (op->id == O_EXIT && !flow_always(insn[i])) has_conditional_exit = 1;
        if (op->id == O_SYNC || op->id == O_BRK || op->id == O_CONT) has_flow = has_stack = 1;
        if (((op->id >= O_FADD_R && op->id <= O_FFMA_I) || op->id == O_FFMA32I) && op->id != O_FMNMX_R &&
            op->id != O_FMNMX_C && op->id != O_FMNMX_I) {
            u32 mode = op->id == O_FADD32I                        ? B(insn[i], 55, 1)
                       : op->id >= O_FADD_R && op->id <= O_FADD_I ? B(insn[i], 44, 1)
                       : op->id >= O_FMUL_R && op->id <= O_FMUL_I ? B(insn[i], 44, 2)
                                                                  : B(insn[i], 53, 2);
            if (mode & 1)
                fp32_flush = 1;
            else
                fp32_preserve = 1;
        }
        if (op->id == O_FSWZADD) {
            if (B(insn[i], 44, 1))
                fp32_flush = 1;
            else
                fp32_preserve = 1;
        }
        u32 d = B(insn[i], 0, 8), a = B(insn[i], 8, 8), b = B(insn[i], 20, 8);
        u32 guard = B(insn[i], 16, 3);
        if (guard < 7) pred_used[guard] = 1;
        if (d < 255 && op->id != O_JCAL && op->id != O_JMP && op->id != O_JMX && op->id != O_EXIT && op->id != O_KIL &&
            op->id != O_BRA && op->id != O_BRX && op->id != O_SSY && op->id != O_PBK && op->id != O_PCNT &&
            op->id != O_SYNC && op->id != O_BRK && op->id != O_CONT && op->id != O_AST && op->id != O_NOP &&
            op->id != O_VOTE_VTG && op->id != O_DEPBAR && op->id != O_CAL && op->id != O_PRET && op->id != O_RET &&
            op->id != O_FSETP_R && op->id != O_FSETP_C && op->id != O_FSETP_I && op->id != O_HSETP2_R &&
            op->id != O_HSETP2_C && op->id != O_HSETP2_I && op->id != O_DSETP_R && op->id != O_DSETP_C &&
            op->id != O_DSETP_I && op->id != O_ISETP_R && op->id != O_ISETP_C && op->id != O_ISETP_I &&
            op->id != O_VSETP && op->id != O_PSETP && op->id != O_CSETP && op->id != O_R2P_R && op->id != O_R2P_C &&
            op->id != O_R2P_I && op->id != O_FCHK_R && op->id != O_FCHK_C && op->id != O_FCHK_I && op->id != O_MEMBAR &&
            op->id != O_CCTL && op->id != O_CCTLL && op->id != O_IDE && op->id != O_BPT && op->id != O_PEXIT)
            used[d] = 1;
        if (op->id == O_AL2P && !shader_al2p_predicate_unseen(flow, i))
            return snx_reject(si, "AL2P range predicate read");
        if (op->id == O_ALD && a != 255) {
            /* an indexed read can reach any generic input the header's map lists (bytes 0x18 to 0x27, a bit for
               each of an input's four components) */
            u32 width = B(insn[i], 47, 2) + 1, vertex = B(insn[i], 39, 8);
            used[a] = 1;
            if (between && vertex < 255) used[vertex] = 1;
            for (u32 k = 0; k < width; k++)
                if (d + k < 255) used[d + k] = 1;
            for (u32 v = 0; v < 32; v++)
                if ((sph[6 + v / 8] >> (v % 8 * 4)) & 15) inputs_used[v] = 1;
        } else if (op->id == O_ALD || op->id == O_AST) {
            u32 addr = B(insn[i], 20, 10), width = B(insn[i], 47, 2) + 1, vertex = B(insn[i], 39, 8);
            int input = op->id == O_ALD && !(stage == ST_TCS && B(insn[i], 32, 1));
            if (op->id == O_AST && a != 255) indexed_store = 1;
            if (between && vertex < 255) used[vertex] = 1;
            if (stage == ST_TCS && op->id == O_AST) invocation_used = 1; /* the invocation's output vertex */
            for (u32 k = 0; k < width; k++) {
                if (d + k < 255) used[d + k] = 1;
                u32 location = addr + k * 4;
                if (B(insn[i], 31, 1)) { /* the levels' 6 words and 2 of padding, then the patch's vectors */
                    if (location >= 0x20)
                        patch_used[(location - 0x20) >> 4] = 1;
                    else if (location < 0x18)
                        levels_used |= location < 0x10 ? 1 : 2;
                } else if (between && op->id == O_ALD && (location == 0x64 || location == 0x68))
                    return snx_reject(si, "layer or viewport attribute read unavailable");
                else if (input && location >= 0x2f8 && location <= 0x2fc)
                    needs_instance = 1;
                else if (input && (location == 0x2f0 || location == 0x2f4))
                    tess_coord_used = 1;
                else if (input && location == 0x60)
                    primitive_id_used = 1;
                else if (input && between && location == 0x6c)
                    point_in_used = 1;
                else if (input && between && location >= 0x2c0 && location < 0x2e0)
                    clip_in_used |= 1u << ((location - 0x2c0) / 4);
                else if (input && location < 0x80)
                    position_in_used = 1;
                else if (input)
                    inputs_used[(location - 0x80) >> 4] = 1;
                else if (location == 0x64)
                    layer_output_used = 1;
                else if (location == 0x68)
                    viewport_used = 1;
                else if (location == 0x6c)
                    point_size_used = 1;
                else if (location >= 0x2c0 && location < 0x2e0) {
                    u32 bit = 1u << ((location - 0x2c0) / 4);
                    if (!last || (si->clip_enable & bit)) clip_used |= bit;
                } else if (location == 0x3a0) {
                    /* the viewport mask, RZ or a register holding a constant (one game's culling program writes 0 or a
                       MOV32I's 1 and emits no vertex): viewport 0 alone or none, no broadcast, which the primitive's
                       own viewport (0 where the program writes no index) already is */
                    u32 mask = 0;
                    if (d != 255 && !shader_direct_track_const(flow, i, d, &mask, 0)) {
                        si->unsupported = 1;
                        snprintf(si->first_unsupported, sizeof si->first_unsupported,
                                 "viewport mask R%u at %x: no constant", d, i * 8);
                        snx_refuse_reason(si);
                        return NULL;
                    }
                    if (mask > 1) {
                        si->unsupported = 1;
                        snprintf(si->first_unsupported, sizeof si->first_unsupported,
                                 "viewport mask %#x at %x: a broadcast", mask, i * 8);
                        snx_refuse_reason(si);
                        return NULL;
                    }
                    viewport_mask_one |= mask;
                    continue;
                } else if (location >= 0x80)
                    outputs_used[(location - 0x80) >> 4] = 1;
                else
                    position_used = 1;
            }
        }
        if (op->id == O_ISBERD) used[a] = 1;
        if (op->id == O_S2R && B(insn[i], 20, 8) == 0x11) invocation_used = 1;
        if (op->id == O_IMUL_R || op->id == O_IMAD_R || op->id == O_IMAD_RC) {
            if (b < 255 && op->id != O_IMAD_RC) used[b] = 1;
            if (op->id == O_IMAD_RC && B(insn[i], 39, 8) < 255) used[B(insn[i], 39, 8)] = 1;
        }
        if (op->id == O_IMAD_R || op->id == O_IMAD_CR || op->id == O_IMAD_I)
            if (B(insn[i], 39, 8) < 255) used[B(insn[i], 39, 8)] = 1;
        if (op->id == O_IMAD32I && d < 255) used[d] = 1;
        if ((op->id >= O_IMUL_R && op->id <= O_IMAD32I) && a < 255) used[a] = 1;
        if (op->id == O_MOV_R || op->id == O_LOP3_R || op->id == O_IMNMX_R || op->id == O_XMAD_R || op->id == O_BFE_R ||
            op->id == O_ICMP_R || op->id == O_IADD3_R || op->id == O_FADD_R || op->id == O_FMUL_R ||
            op->id == O_FFMA_R || op->id == O_FMNMX_R || op->id == O_FSET_R || op->id == O_RRO_R || op->id == O_FLO_R ||
            op->id == O_POPC_R) {
            if (b < 255) used[b] = 1;
        }
        if ((op->id == O_FADD_R || op->id == O_FADD_C || op->id == O_FADD_I || op->id == O_FADD32I ||
             op->id == O_FFMA32I || op->id == O_FMUL_R || op->id == O_FMUL_C || op->id == O_FMUL_I ||
             op->id == O_FMUL32I || op->id == O_FFMA_R || op->id == O_FFMA_RC || op->id == O_FFMA_CR ||
             op->id == O_FFMA_I || op->id == O_FMNMX_R || op->id == O_FMNMX_C || op->id == O_FMNMX_I ||
             op->id == O_FSET_R || op->id == O_FSET_C || op->id == O_FSET_I || op->id == O_MUFU) &&
            a < 255)
            used[a] = 1;
        if ((op->id == O_AL2P || op->id == O_BRX || op->id == O_JMX || (op->id >= O_P2R_R && op->id <= O_R2P_I) ||
             op->id == O_LOP3_R || op->id == O_LOP3_C || op->id == O_LOP3_I || op->id == O_IMNMX_R ||
             op->id == O_IMNMX_C || op->id == O_IMNMX_I || op->id == O_XMAD_CR || op->id == O_XMAD_RC ||
             op->id == O_XMAD_R || op->id == O_IADD3_R || op->id == O_IADD3_C || op->id == O_IADD3_I ||
             op->id == O_ICMP_R || op->id == O_ICMP_RC || op->id == O_ICMP_CR || op->id == O_ICMP_I ||
             op->id == O_FCMP_R || op->id == O_FCMP_RC || op->id == O_FCMP_CR || op->id == O_FCMP_I ||
             op->id == O_BFI_R || op->id == O_BFI_RC || op->id == O_BFI_CR || op->id == O_BFI_I ||
             op->id == O_IADD32I || op->id == O_LOP32I || op->id == O_XMAD_I || op->id == O_IADD_R ||
             op->id == O_IADD_C || op->id == O_IADD_I || op->id == O_LDG || op->id == O_STG || op->id == O_RED ||
             op->id == O_ATOM || op->id == O_ATOM_CAS || op->id == O_LOP_R || op->id == O_LOP_C || op->id == O_LOP_I ||
             op->id == O_SEL_R || op->id == O_SEL_C || op->id == O_SEL_I || op->id == O_ISCADD_R ||
             op->id == O_ISCADD_C || op->id == O_ISCADD_I || op->id == O_ISCADD32I ||
             (op->id >= O_BFE_R && op->id <= O_BFE_I) || op->id == O_SHL_R || op->id == O_SHL_C || op->id == O_SHL_I ||
             op->id == O_SHR_R || op->id == O_SHR_C || op->id == O_SHR_I || op->id == O_ISET_R || op->id == O_ISET_C ||
             op->id == O_ISET_I) &&
            a < 255)
            used[a] = 1;
        if ((op->id == O_ISCADD_R || op->id == O_IADD_R || op->id == O_LOP_R || op->id == O_SEL_R ||
             op->id == O_P2R_R || op->id == O_R2P_R) &&
            b < 255)
            used[b] = 1;
        if (op->id == O_SEL_R || op->id == O_SEL_C || op->id == O_SEL_I) {
            u32 predicate = B(insn[i], 39, 3);
            if (predicate < 7) pred_used[predicate] = 1;
        }
        if ((op->id == O_XMAD_I || op->id == O_XMAD_R || op->id == O_XMAD_RC || op->id == O_XMAD_CR) &&
            B(insn[i], 39, 8) < 255)
            used[B(insn[i], 39, 8)] = 1;
        if ((op->id == O_F2F_R || op->id == O_F2I_R || op->id == O_I2F_R) && b < 255) used[b] = 1;
        /* the conversions' 64-bit sides (format 3) are register pairs: an F64 (F2F, F2I's source, I2F's result) or
           a 64-bit integer (F2I's result, I2F's source) */
        if ((op->id >= O_F2F_R && op->id <= O_F2F_I) || (op->id >= O_F2I_R && op->id <= O_F2I_I) ||
            (op->id >= O_I2F_R && op->id <= O_I2F_I)) {
            int f2f = op->id <= O_F2F_I && op->id >= O_F2F_R, f2i = op->id >= O_F2I_R && op->id <= O_F2I_I;
            u32 dst_format = B(insn[i], 8, 2), src_format = B(insn[i], 10, 2);
            if (dst_format == 1 && !f2i && B(insn[i], 39, 2) == 0 && (g_spirv_translate.half_rounding & 1)) {
                needs_f16 = 1;
                if (g_spirv_translate.half_rounding & 2) needs_f64 = 1;
            }
            if ((src_format == 3 && (f2f || f2i)) || (dst_format == 3 && !f2i)) needs_f64 = 1;
            if ((dst_format == 3 && f2i) || (src_format == 3 && !f2f && !f2i)) needs_i64 = 1;
            if (dst_format == 3 && d < 254) used[d + 1] = 1;
            if (src_format == 3 && (op->id == O_F2F_R || op->id == O_F2I_R || op->id == O_I2F_R) && b < 254)
                used[b + 1] = 1;
        }
        if (op->id == O_I2I_R && b < 255) used[b] = 1;
        if ((op->id == O_ICMP_R || op->id == O_ICMP_RC || op->id == O_ICMP_CR || op->id == O_ICMP_I) &&
            B(insn[i], 39, 8) < 255)
            used[B(insn[i], 39, 8)] = 1;
        if ((op->id == O_FCMP_R || op->id == O_FCMP_RC || op->id == O_FCMP_CR || op->id == O_FCMP_I) &&
            B(insn[i], 39, 8) < 255)
            used[B(insn[i], 39, 8)] = 1;
        if ((op->id == O_FCMP_R || op->id == O_FCMP_RC) && b < 255) used[b] = 1;
        if ((op->id == O_BFI_R || op->id == O_BFI_RC || op->id == O_BFI_CR || op->id == O_BFI_I) &&
            B(insn[i], 39, 8) < 255)
            used[B(insn[i], 39, 8)] = 1;
        if ((op->id == O_BFI_R || op->id == O_BFI_RC) && b < 255) used[b] = 1;
        if ((op->id == O_IADD3_R || op->id == O_IADD3_C || op->id == O_IADD3_I) && B(insn[i], 39, 8) < 255)
            used[B(insn[i], 39, 8)] = 1;
        if ((op->id == O_LOP3_R || op->id == O_LOP3_C || op->id == O_LOP3_I) && B(insn[i], 39, 8) < 255)
            used[B(insn[i], 39, 8)] = 1;
        if (op->id == O_LDC) {
            if (a < 255) used[a] = 1;
            if (B(insn[i], 48, 3) == 5 && d + 1 < 255) used[d + 1] = 1;
            u32 bank = B(insn[i], 36, 5);
            u32 end = B(insn[i], 44, 1) ? 18 : bank + 1;
            /* When the offset index register 'a' is RZ (255) and not multi-bank,
               we can bound the uniform buffer reach to the immediate offset instead of allocating full 64 KB */
            u32 bound = (a == 255 && !B(insn[i], 44, 1)) ? (((u32)(i32)(i16)B(insn[i], 20, 16) | 15u) + 1) : 65536;
            for (u32 slot = bank; slot < end; slot++) {
                cbuf_used[slot] = 1;
                if (bound > cbuf_max[slot]) cbuf_max[slot] = bound;
            }
        }
        if (op->id == O_LDG || op->id == O_STG) {
            u32 count = B(insn[i], 48, 3) == 5 ? 2 : B(insn[i], 48, 3) >= 6 ? 4 : 1;
            if (d != 255 && d + count > 256) return snx_reject(si, "global memory register range");
            for (u32 k = 0; k < count; k++)
                if (d + k < 255) used[d + k] = 1;
            /* a 64-bit address's high word, which an access whose buffer is found when it runs compares */
            if (B(insn[i], 45, 1) && a + 1 < 255) used[a + 1] = 1;
        }
        if (op->id == O_RED && d < 255) used[d] = 1;
        if (op->id == O_ATOM && b < 255) used[b] = 1;
        if (op->id == O_VADD || op->id == O_VABSDIFF || op->id == O_VSET || op->id == O_VSHL || op->id == O_VSHR) {
            /* Signed intermediate, saturation and secondary operations use 64 bits even for narrow source lanes.
               vk_translate_spirv reports shaderInt64 unavailable if the device cannot run these shaders. */
            needs_i64 = 1;
            if (a < 255) used[a] = 1;
            if (B(insn[i], 50, 1) && b < 255) used[b] = 1;
            if (B(insn[i], 39, 8) < 255) used[B(insn[i], 39, 8)] = 1;
        }
        if (op->id >= O_PRMT_R && op->id <= O_PRMT_I) {
            if (a < 255) used[a] = 1;
            if (op->id == O_PRMT_R && b < 255) used[b] = 1;
            if (B(insn[i], 39, 8) < 255) used[B(insn[i], 39, 8)] = 1; /* C, or the RC form's selector */
        }
        if (op->id == O_ATOM_CAS || op->id == O_ATOMS_CAS) {
            if (op->id == O_ATOMS_CAS) needs_shared = 1;
            if (a < 255) used[a] = 1;
            if (b < 255) used[b] = 1;
            if (b < 254) used[b + 1] = 1;
        }
        if (op->id == O_LDL || op->id == O_STL) {
            needs_local = 1;
            if (a < 255) used[a] = 1;
            u32 words = B(insn[i], 48, 3) == 5 ? 2 : B(insn[i], 48, 3) >= 6 ? 4 : 1;
            if (d != 255 && d + words > 255) return snx_reject(si, "local memory register range");
            for (u32 k = 0; k < words; k++)
                if (d + k < 255) used[d + k] = 1;
        }
        if (op->id == O_LDS || op->id == O_STS) {
            needs_shared = 1;
            if (a < 255) used[a] = 1;
            u32 words = B(insn[i], 48, 3) == 5 ? 2 : B(insn[i], 48, 3) >= 6 ? 4 : 1;
            if (d != 255 && d + words > 255) return snx_reject(si, "shared memory register range");
            for (u32 k = 0; k < words; k++)
                if (d + k < 255) used[d + k] = 1;
        }
        if (op->id == O_ATOMS) {
            needs_shared = 1;
            if (a < 255) used[a] = 1;
            if (b < 255) used[b] = 1;
            if (shader_shared_atomic_opcode(insn[i]) == 0xfffffffeu) {
                if (stage != ST_CS || (u64)si->cs_local[0] * si->cs_local[1] * si->cs_local[2] != 1)
                    return snx_reject(si, "64-bit shared exchange requires one invocation");
                if (b + 1 < 255) used[b + 1] = 1;
                if (d + 1 < 255) used[d + 1] = 1;
            }
        }
        if (op->id == O_BAR) has_barrier = 1;
        if (op->id == O_ISETP_R || op->id == O_ISETP_C || op->id == O_ISETP_I) {
            if (a < 255) used[a] = 1;
            if (op->id == O_ISETP_R && b < 255) used[b] = 1;
            u32 pa = B(insn[i], 3, 3), pb = B(insn[i], 0, 3), pc = B(insn[i], 39, 3);
            if (pa < 7) pred_used[pa] = 1;
            if (pb < 7) pred_used[pb] = 1;
            if (pc < 7) pred_used[pc] = 1;
        }
        if (op->id == O_PSETP) {
            u32 pp[] = {B(insn[i], 12, 3), B(insn[i], 29, 3), B(insn[i], 39, 3), B(insn[i], 3, 3), B(insn[i], 0, 3)};
            for (u32 k = 0; k < 5; k++)
                if (pp[k] < 7) pred_used[pp[k]] = 1;
        }
        if (op->id == O_PSET) {
            u32 pred_ids[3] = {B(insn[i], 12, 3), B(insn[i], 29, 3), B(insn[i], 39, 3)};
            for (u32 k = 0; k < 3; k++)
                if (pred_ids[k] < 7) pred_used[pred_ids[k]] = 1;
        }
        if (op->id == O_CSETP || op->id == O_CSET) {
            u32 pp[] = {B(insn[i], 39, 3), B(insn[i], 3, 3), B(insn[i], 0, 3)};
            for (u32 k = 0; k < 3; k++)
                if (pp[k] < 7) pred_used[pp[k]] = 1;
        }
        if (op->id == O_VOTE) {
            if (B(insn[i], 39, 3) < 7) pred_used[B(insn[i], 39, 3)] = 1;
            if (B(insn[i], 45, 3) < 7) pred_used[B(insn[i], 45, 3)] = 1;
        }
        if (op->id == O_SHFL) {
            if (a < 255) used[a] = 1;
            if (!B(insn[i], 28, 1) && b < 255) used[b] = 1;
            if (!B(insn[i], 29, 1) && B(insn[i], 39, 8) < 255) used[B(insn[i], 39, 8)] = 1;
            if (B(insn[i], 48, 3) < 7) pred_used[B(insn[i], 48, 3)] = 1;
        }
        if (op->id == O_IMNMX_R || op->id == O_IMNMX_C || op->id == O_IMNMX_I)
            if (B(insn[i], 39, 3) < 7) pred_used[B(insn[i], 39, 3)] = 1;
        if (op->id >= O_P2R_R && op->id <= O_R2P_I && !B(insn[i], 40, 1))
            for (u32 p = 0; p < 7; p++) pred_used[p] = 1;
        if ((op->id == O_LOP_R || op->id == O_LOP_C || op->id == O_LOP_I) && B(insn[i], 48, 3) < 7)
            pred_used[B(insn[i], 48, 3)] = 1;
        if (op->id == O_LOP3_R && B(insn[i], 48, 3) < 7) pred_used[B(insn[i], 48, 3)] = 1;
        if (shader_sparse_predicate(insn[i], op->id) < 7) pred_used[shader_sparse_predicate(insn[i], op->id)] = 1;
        if (op->id == O_SHL_R && b < 255) used[b] = 1;
        if (op->id == O_SHF_LR || op->id == O_SHF_LI || op->id == O_SHF_RR || op->id == O_SHF_RI) {
            if (a < 255) used[a] = 1;
            if ((op->id == O_SHF_LR || op->id == O_SHF_RR) && b < 255) used[b] = 1;
            u32 hi = B(insn[i], 39, 8);
            if (hi < 255) used[hi] = 1;
        }
        if (op->id == O_LEA_LR || op->id == O_LEA_LC || op->id == O_LEA_LI || op->id == O_LEA_HR ||
            op->id == O_LEA_HC) {
            if (a < 255) used[a] = 1;
            if ((op->id == O_LEA_LR || op->id == O_LEA_HR) && b < 255) used[b] = 1;
            if (op->id == O_LEA_HR || op->id == O_LEA_HC) {
                u32 hi = B(insn[i], 39, 8);
                if (hi < 255) used[hi] = 1;
            } else if (B(insn[i], 48, 3) < 7)
                pred_used[B(insn[i], 48, 3)] = 1;
        }
        if ((op->id == O_SHR_R || op->id == O_ISET_R) && b < 255) used[b] = 1;
        if (op->id == O_ISET_R || op->id == O_ISET_C || op->id == O_ISET_I) {
            u32 pc = B(insn[i], 39, 3);
            if (pc < 7) pred_used[pc] = 1;
        }
        if ((op->id == O_FFMA_R || op->id == O_FFMA_RC || op->id == O_FFMA_CR || op->id == O_FFMA_I) &&
            B(insn[i], 39, 8) < 255)
            used[B(insn[i], 39, 8)] = 1;
        if (op->id == O_MUFU && (B(insn[i], 20, 4) == 6 || B(insn[i], 20, 4) == 7)) needs_f64 = 1;
        if (op->id >= O_FCHK_R && op->id <= O_FCHK_I && B(insn[i], 3, 3) < 7) pred_used[B(insn[i], 3, 3)] = 1;
        if (op->id == O_CS2R && d < 254) used[d] = used[d + 1] = 1;
        if (op->id == O_MUFU || op->id == O_RRO_R || op->id == O_RRO_C || op->id == O_RRO_I || op->id == O_FFMA32I ||
            op->id == O_FFMA_R || op->id == O_FFMA_RC || op->id == O_FFMA_CR || op->id == O_FFMA_I ||
            op->id == O_FMNMX_R || op->id == O_FMNMX_C || op->id == O_FMNMX_I ||
            ((op->id == O_FADD_R || op->id == O_FADD_C || op->id == O_FADD_I) &&
             (B(insn[i], 46, 1) || B(insn[i], 49, 1) || B(insn[i], 50, 1))) ||
            (op->id == O_FADD32I && (B(insn[i], 54, 1) || B(insn[i], 57, 1))) ||
            ((op->id == O_FMUL_R || op->id == O_FMUL_C || op->id == O_FMUL_I) && B(insn[i], 50, 1)) ||
            (op->id == O_FMUL32I && B(insn[i], 55, 1)) || (op->id >= O_F2F_R && op->id <= O_F2F_I) ||
            (op->id >= O_F2I_R && op->id <= O_F2I_I) || (op->id >= O_I2F_R && op->id <= O_I2F_I))
            needs_glsl = 1;
        if (op->id == O_IMUL_C || op->id == O_IMAD_RC || op->id == O_IMAD_CR) {
            u32 idx = B(insn[i], 34, 5), off = B(insn[i], 20, 14) * 4;
            if (idx >= 18) return snx_reject(si, "constant buffer index");
            cbuf_used[idx] = 1;
            if ((off | 15u) + 1 > cbuf_max[idx]) cbuf_max[idx] = (off | 15u) + 1;
            if (stage == ST_VS && idx == 0 && (off == SH_CB0_BASE_VERTEX || off == SH_CB0_BASE_INSTANCE))
                needs_draw_params = 1;
        }
        if (op->id == O_LOP3_C || op->id == O_IMNMX_C || op->id == O_XMAD_CR || op->id == O_XMAD_RC ||
            op->id == O_BFE_C || op->id == O_IADD3_C || op->id == O_LEA_LC || op->id == O_LEA_HC || op->id == O_F2I_C ||
            op->id == O_I2F_C || op->id == O_I2I_C || op->id == O_F2F_C || op->id == O_FLO_C || op->id == O_POPC_C ||
            op->id == O_P2R_C || op->id == O_R2P_C || op->id == O_ICMP_RC || op->id == O_ICMP_CR ||
            op->id == O_FCMP_RC || op->id == O_FCMP_CR || op->id == O_BFI_RC || op->id == O_BFI_CR ||
            op->id == O_MOV_C || op->id == O_IADD_C || op->id == O_ISCADD_C || op->id == O_LOP_C || op->id == O_SEL_C ||
            op->id == O_HADD2_C || op->id == O_HMUL2_C || op->id == O_HFMA2_RC || op->id == O_HFMA2_CR ||
            op->id == O_ISETP_C || op->id == O_ISET_C || op->id == O_SHL_C || op->id == O_SHR_C || op->id == O_FADD_C ||
            op->id == O_FMUL_C || op->id == O_FFMA_RC || op->id == O_FFMA_CR || op->id == O_FMNMX_C ||
            op->id == O_RRO_C || op->id == O_FSETP_C || op->id == O_FSET_C || op->id == O_HSET2_C ||
            op->id == O_HSETP2_C || op->id == O_DADD_C || op->id == O_DMUL_C || op->id == O_DFMA_RC ||
            op->id == O_DFMA_CR || op->id == O_DMNMX_C || op->id == O_DSET_C || op->id == O_DSETP_C ||
            op->id == O_OUT_C || op->id == O_PRMT_RC || op->id == O_PRMT_CR) {
            u32 idx = B(insn[i], 34, 5), off = B(insn[i], 20, 14) * 4;
            if (idx >= 18) return snx_reject(si, "constant buffer index");
            cbuf_used[idx] = 1;
            if ((off | 15u) + 1 > cbuf_max[idx]) cbuf_max[idx] = (off | 15u) + 1;
            if (stage == ST_VS && idx == 0 && (off == SH_CB0_BASE_VERTEX || off == SH_CB0_BASE_INSTANCE))
                needs_draw_params = 1;
        }
        if (op->id == O_OUT_R && b < 255) used[b] = 1;
        if (op->id == O_FSETP_R || op->id == O_FSETP_C || op->id == O_FSETP_I) {
            if (a < 255) used[a] = 1;
            if (op->id == O_FSETP_R && b < 255) used[b] = 1;
            u32 pc = B(insn[i], 39, 3), pa = B(insn[i], 3, 3), pb = B(insn[i], 0, 3);
            if (pc < 7) pred_used[pc] = 1;
            if (pa < 7) pred_used[pa] = 1;
            if (pb < 7) pred_used[pb] = 1;
            needs_glsl = 1;
        }
        if (op->id == O_FMNMX_R || op->id == O_FMNMX_C || op->id == O_FMNMX_I) {
            u32 predicate = B(insn[i], 39, 3);
            if (predicate < 7) pred_used[predicate] = 1;
        }
        if (op->id == O_FSET_R || op->id == O_FSET_C || op->id == O_FSET_I) {
            u32 predicate = B(insn[i], 39, 3);
            if (predicate < 7) pred_used[predicate] = 1;
            if (B(insn[i], 54, 1) || B(insn[i], 44, 1)) needs_glsl = 1;
        }
        if (op->id == O_TEXS) {
            if (!B(insn[i], 59, 1) && (g_spirv_translate.half_rounding & 1)) needs_f16 = 1;
            u32 off = B(insn[i], 36, 13);
            u32 encoding = B(insn[i], 53, 4);
            int shadow = shader_texs_shadow(encoding), type = shader_texs_type(encoding),
                array = shader_texs_array(encoding);
            int slot = 0;
            for (; slot < texture_count; slot++)
                if (textures[slot].cbuf_off == off && textures[slot].shadow == shadow && textures[slot].type == type &&
                    textures[slot].array == array && !textures[slot].bindless && !textures[slot].flags)
                    break;
            if (slot == texture_count) {
                if (texture_count >= SH_MAXTEX) return snx_reject(si, "texture descriptor count");
                textures[slot].cbuf_off = off;
                textures[slot].type = (u8)type;
                textures[slot].shadow = (u8)shadow;
                textures[slot].array = (u8)array;
                texture_count++;
            }
            tex_read |= 1ull << slot;
            if (stage == ST_FS && screen_sample(flow, i, sph, encoding == 1 || encoding == 2, a,
                                                shader_texs_y(encoding, a, b), &screen_in, &screen_ndc))
                tex_screen |= 1ull << slot;
            else if (stage == ST_FS &&
                     uv_sample(flow, i, sph, encoding == 1 || encoding == 2, a, shader_texs_y(encoding, a, b), &uv_in))
                tex_uv |= 1ull << slot;
            else
                tex_elsewhere |= 1ull << slot;
            if (!B(insn[i], 59, 1)) needs_glsl = 1;
            if (a < 255) used[a] = 1;
            if (b < 255) used[b] = 1;
            if (encoding != 0 && shader_texs_y(encoding, a, b) == a + 1 && a + 1 < 255) used[a + 1] = 1;
            if (array && a + 1 < 255) used[a + 1] = 1;
            if (shader_texs_level(encoding, b) < 255) used[shader_texs_level(encoding, b)] = 1;
            if (shadow && shader_texs_dref(encoding, b) < 255) used[shader_texs_dref(encoding, b)] = 1;
            shader_texs_mark_outputs(insn[i], used);
        }
        /* fragment fetches and size queries may read a scaled target (shader_scaled_fetch, shader_scaled_size) */
        if ((op->id == O_TLD || op->id == O_TLD_B || op->id == O_TLDS || op->id == O_TXQ || op->id == O_TXQ_B) &&
            stage == ST_FS)
            needs_texel_scale = needs_glsl = 1;
        /* a fetch takes the pixel where the fragment lies in its guest pixel */
        if ((op->id == O_TLD || op->id == O_TLD_B || op->id == O_TLDS) && stage == ST_FS) needs_fragcoord = 1;
        if (op->id == O_TLD || op->id == O_TLD_B) {
            u32 indexed = 0, ldc = 0;
            u32 off = B(insn[i], 36, 13), ty = B(insn[i], 28, 3);
            u32 bank = 0, bank2 = 0, off2 = 0;
            int bindless = op->id == O_TLD_B;
            int handle_count =
                bindless ? shader_direct_track_image_handle_pair(flow, i, b, &bank, &off, &bank2, &off2, 0) : 0;
            if (handle_count == 1) indexed = shader_direct_indexed_handle(flow, i, b, stage, &ldc);
            int type = ty >> 1, array = ty & 1, multisample = (int)B(insn[i], 50, 1);
            int read_slot = -1;
            if (bindless && !handle_count)
                read_slot = direct_memh_slot(flow, si, memh_at, &nmemh, textures, &texture_count, i, b, type, array,
                                             0, multisample);
            if (read_slot == -2) return snx_reject(si, "texture descriptor count");
            if (bindless && !handle_count && read_slot < 0)
                return shader_untracked_handle(si, "texture", insn, i, b);
            if (read_slot < 0)
                read_slot = shader_direct_add_typed_slot(textures, &texture_count, off, type, array, 0,
                                                         multisample ? 2 : 0, bindless, bank, handle_count, bank2,
                                                         off2, indexed, ldc);
            if (read_slot < 0) return snx_reject(si, "texture descriptor count");
            tex_read |= 1ull << read_slot;
            if (op->id == O_TLD ? !shader_direct_own_pixel_fetch(flow, i) : 1) tex_elsewhere |= 1ull << read_slot;
            u32 coordinate_count = (type == 0 ? 1u : type == 1 ? 2u : 3u) + (u32)array;
            for (u32 k = 0; k < coordinate_count; k++)
                if (a + k < 255) used[a + k] = 1;
            if (bindless && b < 255) used[b] = 1;
            u32 meta = b + bindless;
            if (B(insn[i], 55, 1) && meta < 255) used[meta++] = 1;
            if (B(insn[i], 35, 1) && meta < 255) used[meta++] = 1;
            if (multisample && meta < 255) used[meta] = 1;
            u32 target = d, mask = B(insn[i], 31, 4);
            for (u32 k = 0; k < 4; k++)
                if (mask & (1u << k)) {
                    if (target < 255) used[target] = 1;
                    target++;
                }
        }
        if (op->id == O_SULD || op->id == O_SUST || op->id == O_SURED || op->id == O_SUATOM) {
            int dim = (int)B(insn[i], 33, 3), buffer = dim == 1;
            u32 bank, off, handle;
            int bindless;
            /* a fragment program's 2D loads are texel fetches, as a compute program's are: render.c binds the raw
               view their slot asks for. A vertex program stores and reduces through images as a fragment one does
               (one game filters a texture so, a vertex for each texel, with no compute at all). Buffer surfaces
               too: a base pass writes its texture feedback into one */
            bank = 0;
            off = B(insn[i], 36, 13);
            handle = B(insn[i], 39, 8);
            bindless = op->id == O_SUATOM ? (int)B(insn[i], 54, 1) : !B(insn[i], 51, 1);
            if (bindless && !shader_direct_track_image_handle(flow, i, handle, &bank, &off, 0))
                return shader_untracked_handle(si, "surface", insn, i, handle);
            if (a < 255) used[a] = 1;
            if (!buffer && a + 1 < 255) used[a + 1] = 1;
            if ((dim == 4 || dim == 5) && a + 2 < 255) used[a + 2] = 1;
            if (bindless && handle < 255) used[handle] = 1;
            int raw = op->id == O_SULD && B(insn[i], 52, 1);
            u32 mask = raw ? 1u : B(insn[i], 20, 4), target = d;
            if (op->id == O_SURED) {
                if (target < 255) used[target] = 1;
            } else if (op->id == O_SUATOM) {
                if (d < 255) used[d] = 1;
                if (b < 255) used[b] = 1;
            } else
                for (u32 q = 0; q < 4; q++)
                    if (mask & (1u << q)) {
                        if (target < 255) used[target] = 1;
                        target++;
                    }
            /* buffer loads read the storage texel buffer: a sampled 1D image of a buffer is one row of at most
               16384 texels, and the dispatch's own stores and atomics wouldn't reach it */
            if (op->id != O_SULD || buffer) {
                /* raw loads and atomics see R32UI; formatted loads and stores see the header's format */
                int r32ui = op->id != O_SUST && (op->id != O_SULD || raw);
                int type = dim; /* 1, 3, 4 or 5: the forms shader_supported() takes here */
                int slot = shader_direct_image_slot(&image_info, off, bindless, bank, r32ui, type);
                if (slot == image_info.nimg) {
                    if (slot >= 8) return snx_reject(si, "storage image descriptor count");
                    int different_format = !!(si->img_int_mask & (1u << slot));
                    int kind = r32ui ? 1 : (bindless != different_format ? 2 : 0);
                    if (!r32ui && (si->img_sint_mask & (1u << slot))) kind = 3;
                    image_info.img[slot].cbuf_off = off;
                    image_info.img[slot].type = (u8)type;
                    image_info.img[slot].bindless = (u8)bindless;
                    image_info.img[slot].bl_cbuf = (u8)bank;
                    image_info.img[slot].kind = (u8)kind;
                    image_info.nimg++;
                }
                if (bindless) {
                    cbuf_used[bank] = 1;
                    if (off * 4 + 16 > cbuf_max[bank]) cbuf_max[bank] = ((off * 4) | 15u) + 1;
                }
            } else {
                int slot = 0;
                int sample_type = dim == 5 ? 2 : 1, arrayed = dim == 4;
                while (slot < texture_count &&
                       (textures[slot].cbuf_off != off || textures[slot].type != sample_type ||
                        textures[slot].array != arrayed || textures[slot].shadow ||
                        textures[slot].bindless != bindless || (textures[slot].flags & 3) != (raw ? 1 : 0) ||
                        (bindless && textures[slot].bl_cbuf != bank)))
                    slot++;
                if (slot == texture_count) {
                    if (slot >= SH_MAXTEX) return snx_reject(si, "texture descriptor count");
                    textures[slot].cbuf_off = off;
                    textures[slot].type = (u8)sample_type;
                    textures[slot].array = (u8)arrayed;
                    textures[slot].bindless = (u8)bindless;
                    textures[slot].flags = raw ? 1 : 0;
                    textures[slot].bl_cbuf = (u8)bank;
                    texture_count++;
                }
                tex_read |= 1ull << slot;
                tex_elsewhere |= 1ull << slot;
                /* a fragment program's load of a scaled target is scaled as its fetch is (shader_scaled_fetch) */
                if (stage == ST_FS && sample_type == 1) needs_texel_scale = needs_glsl = needs_fragcoord = 1;
            }
        }
        if (shader_half_arithmetic(op->id)) {
            needs_glsl = 1;
            if (g_spirv_translate.half_rounding & 1) needs_f16 = 1;
            if (a < 255) used[a] = 1;
            if ((op->id == O_HADD2_R || op->id == O_HMUL2_R || op->id == O_HFMA2_R) && b < 255) used[b] = 1;
            if ((op->id == O_HFMA2_R || op->id == O_HFMA2_RC || op->id == O_HFMA2_CR || op->id == O_HFMA2_I) &&
                B(insn[i], 39, 8) < 255)
                used[B(insn[i], 39, 8)] = 1;
        }
        if (op->id == O_HSET2_R || op->id == O_HSET2_C || op->id == O_HSET2_I) {
            needs_glsl = 1;
            if (a < 255) used[a] = 1;
            if (op->id == O_HSET2_R && b < 255) used[b] = 1;
            if (B(insn[i], 39, 3) < 7) pred_used[B(insn[i], 39, 3)] = 1;
        }
        if (op->id == O_HSETP2_R || op->id == O_HSETP2_C || op->id == O_HSETP2_I) {
            needs_glsl = 1;
            if (a < 255) used[a] = 1;
            if (op->id == O_HSETP2_R && b < 255) used[b] = 1;
            u32 pp[] = {B(insn[i], 39, 3), B(insn[i], 3, 3), B(insn[i], 0, 3)};
            for (u32 k = 0; k < 3; k++)
                if (pp[k] < 7) pred_used[pp[k]] = 1;
        }
        if ((op->id >= O_DADD_R && op->id <= O_DADD_I) || (op->id >= O_DMUL_R && op->id <= O_DMUL_I) ||
            (op->id >= O_DFMA_R && op->id <= O_DFMA_I) || (op->id >= O_DMNMX_R && op->id <= O_DMNMX_I) ||
            (op->id >= O_DSET_R && op->id <= O_DSET_I) || (op->id >= O_DSETP_R && op->id <= O_DSETP_I)) {
            int right_reg;
            needs_f64 = needs_glsl = 1;
            if (a < 255) used[a] = 1;
            if (a < 254) used[a + 1] = 1;
            right_reg = op->id == O_DADD_R || op->id == O_DMUL_R || op->id == O_DFMA_R || op->id == O_DFMA_RC ||
                        op->id == O_DMNMX_R || op->id == O_DSET_R || op->id == O_DSETP_R;
            if (right_reg && b < 255) used[b] = 1;
            if (right_reg && b < 254) used[b + 1] = 1;
            if ((op->id >= O_DADD_R && op->id <= O_DADD_I) || (op->id >= O_DMUL_R && op->id <= O_DMUL_I) ||
                (op->id >= O_DFMA_R && op->id <= O_DFMA_I) || (op->id >= O_DMNMX_R && op->id <= O_DMNMX_I)) {
                if (d < 254) used[d + 1] = 1;
                if ((op->id >= O_DFMA_R && op->id <= O_DFMA_I) && B(insn[i], 39, 8) < 255) {
                    used[B(insn[i], 39, 8)] = 1;
                    if (B(insn[i], 39, 8) < 254) used[B(insn[i], 39, 8) + 1] = 1;
                }
            }
            if ((op->id >= O_DMNMX_R && op->id <= O_DMNMX_I) || (op->id >= O_DSET_R && op->id <= O_DSET_I) ||
                (op->id >= O_DSETP_R && op->id <= O_DSETP_I))
                if (B(insn[i], 39, 3) < 7) pred_used[B(insn[i], 39, 3)] = 1;
            if (op->id >= O_DSETP_R && op->id <= O_DSETP_I) {
                if (B(insn[i], 3, 3) < 7) pred_used[B(insn[i], 3, 3)] = 1;
                if (B(insn[i], 0, 3) < 7) pred_used[B(insn[i], 0, 3)] = 1;
            }
        }
        if (op->id == O_FSWZADD) {
            if (a < 255) used[a] = 1;
            if (b < 255) used[b] = 1;
        }
        if (op->id == O_VMNMX) {
            if (a < 255) used[a] = 1;
            if (B(insn[i], 50, 1) && b < 255) used[b] = 1;
            u32 third = B(insn[i], 39, 8);
            if (third < 255) used[third] = 1;
        }
        if (op->id == O_VMAD) {
            if (a < 255) used[a] = 1;
            if (B(insn[i], 50, 1) && b < 255) used[b] = 1;
            u32 third = B(insn[i], 39, 8);
            if (third < 255) used[third] = 1;
        }
        if (op->id == O_VSETP) {
            needs_i64 = 1;
            if (a < 255) used[a] = 1;
            if (B(insn[i], 50, 1) && b < 255) used[b] = 1;
            if (B(insn[i], 39, 3) < 7) pred_used[B(insn[i], 39, 3)] = 1;
            if (B(insn[i], 3, 3) < 7) pred_used[B(insn[i], 3, 3)] = 1;
            if (B(insn[i], 0, 3) < 7) pred_used[B(insn[i], 0, 3)] = 1;
        }
        if (op->id == O_TLDS) {
            u32 off = B(insn[i], 36, 13);
            u32 enc = B(insn[i], 53, 4);
            /* encoding 6 fetches a sample (Rb) of a multisample texture */
            int array = enc == 8, type = enc == 0 || enc == 1 ? 0 : enc == 7 ? 2 : 1, multisample = enc == 6;
            int slot = 0;
            for (; slot < texture_count; slot++)
                if (textures[slot].cbuf_off == off && textures[slot].type == type && textures[slot].array == array &&
                    !textures[slot].shadow && !textures[slot].bindless && textures[slot].flags == (multisample ? 2 : 0))
                    break;
            if (slot == texture_count) {
                if (texture_count >= SH_MAXTEX) return snx_reject(si, "texture descriptor count");
                textures[slot].cbuf_off = off;
                textures[slot].type = (u8)type;
                textures[slot].array = (u8)array;
                textures[slot].flags = (u8)(multisample ? 2 : 0);
                texture_count++;
            }
            tex_read |= 1ull << slot;
            if (!shader_direct_own_pixel_fetch(flow, i)) tex_elsewhere |= 1ull << slot;
            if (!B(insn[i], 59, 1)) needs_glsl = 1;
            if (a < 255) used[a] = 1;
            if ((enc == 4 || enc == 5 || enc == 6 || enc == 7 || enc == 12) && a + 1 < 255) used[a + 1] = 1;
            if (b < 255) used[b] = 1;
            if ((enc == 12 || array) && b + 1 < 255) used[b + 1] = 1;
            if (!B(insn[i], 59, 1)) {
                u32 regs[4], comps[4];
                int outputs = shader_texs_outputs(insn[i], regs, comps);
                if (g_spirv_translate.half_rounding & 1) needs_f16 = 1;
                if (d < 255) used[d] = 1;
                if (outputs > 2 && B(insn[i], 28, 8) < 255) used[B(insn[i], 28, 8)] = 1;
            } else {
                shader_texs_mark_outputs(insn[i], used);
            }
        }
        if (op->id == O_TEX || op->id == O_TEX_B) {
            int bindless = op->id == O_TEX_B;
            u32 mode = bindless ? B(insn[i], 37, 3) : B(insn[i], 55, 3);
            u32 clamp = B(insn[i], bindless ? 40 : 58, 1);
            if (clamp && stage == ST_FS && !g_spirv_translate.resource_min_lod)
                return snx_reject(si, "fragment minimum LOD needs shaderResourceMinLod");
            /* Explicit LOD (also every non-fragment sample) clamps LC through GLSL FMax. */
            if (clamp && (mode == 1 || mode == 3 || mode == 7 || stage != ST_FS)) needs_glsl = 1;
            u32 offset_enabled = B(insn[i], bindless ? 36 : 54, 1);
            u32 source = b + bindless;
            u32 has_level = mode == 2 || mode == 3 || mode == 6 || mode == 7;
            u32 offset_source = source + has_level;
            u32 off, bank, bank2, off2, indexed = 0, ldc = 0;
            int handle_count;
            off = B(insn[i], 36, 13);
            bank = 0;
            bank2 = 0;
            off2 = 0;
            handle_count =
                bindless ? shader_direct_track_image_handle_pair(flow, i, b, &bank, &off, &bank2, &off2, 0) : 0;
            if (handle_count == 1) indexed = shader_direct_indexed_handle(flow, i, b, stage, &ldc);
            int type = B(insn[i], 28, 3) >> 1;
            int array = B(insn[i], 28, 1), shadow = B(insn[i], 50, 1);
            int memory_slot = bindless && !handle_count
                                  ? direct_memh_slot(flow, si, memh_at, &nmemh, textures, &texture_count, i, b,
                                                     type, array, shadow, 0)
                                  : -1;
            if (memory_slot == -2) return snx_reject(si, "texture descriptor count");
            /* a handle the writes don't agree on: each constant buffer handle that can reach it, chosen when it runs */
            u32 cand_bank[SH_HANDLE_CANDIDATES], cand_off[SH_HANDLE_CANDIDATES];
            u32 cand_bank2[SH_HANDLE_CANDIDATES], cand_off2[SH_HANDLE_CANDIDATES];
            u8 cand_words[SH_HANDLE_CANDIDATES];
            int pair_candidates = 0;
            int candidates = bindless && !handle_count && memory_slot < 0
                                 ? shader_direct_handle_candidates(flow, i, b, cand_bank, cand_off,
                                                                   SH_HANDLE_CANDIDATES)
                                 : 1;
            if (!candidates && bindless && !handle_count && memory_slot < 0) {
                candidates = shader_direct_handle_candidates_pair(flow, i, b, cand_bank, cand_off, cand_bank2,
                                                                  cand_off2, cand_words, SH_HANDLE_CANDIDATES);
                pair_candidates = candidates > 0;
            }
            if (!candidates) return shader_untracked_handle(si, "texture", insn, i, b);
            if (bindless && !handle_count && memory_slot < 0 && chosen_tex++ == 0) {
                int at = snprintf(chosen_why, sizeof chosen_why, "TEX.B at %x, R%u:", i * 8, b);
                for (int cand = 0; cand < candidates && at > 0 && (size_t)at < sizeof chosen_why; cand++)
                    at += snprintf(chosen_why + at, sizeof chosen_why - (size_t)at, "%s c[%u][0x%x]", cand ? "," : "",
                                   cand_bank[cand], cand_off[cand] * 4);
            }
            int read_slot = -1;
            for (int cand = 0; cand < candidates; cand++) {
                if (memory_slot >= 0) {
                    read_slot = memory_slot;
                } else {
                    if (bindless && !handle_count) {
                        bank = cand_bank[cand];
                        off = cand_off[cand];
                        if (pair_candidates) {
                            bank2 = cand_bank2[cand];
                            off2 = cand_off2[cand];
                        }
                    }
                    int handle_words = pair_candidates ? cand_words[cand] : (handle_count ? handle_count : 1);
                    read_slot = shader_direct_add_typed_slot(textures, &texture_count, off, type, array, shadow, 0,
                                                             bindless, bank, handle_words, bank2, off2, indexed, ldc);
                }
                if (read_slot < 0) return snx_reject(si, "texture descriptor count");
                tex_read |= 1ull << read_slot;
                if (!handle_count && bindless && memory_slot < 0) tex_elsewhere |= 1ull << read_slot;
            }
            u32 coordinate = a + (array || clamp), dimensions = type == 0 ? 1 : type >= 2 ? 3 : 2;
            int plain = type == 1 && !array && !shadow && !offset_enabled && !clamp && mode <= 1;
            if ((handle_count || !bindless) && stage == ST_FS &&
                screen_sample(flow, i, sph, plain, a, a < 254 ? a + 1 : 255, &screen_in, &screen_ndc))
                tex_screen |= 1ull << read_slot;
            else if ((handle_count || !bindless) && stage == ST_FS &&
                     uv_sample(flow, i, sph, plain, a, a < 254 ? a + 1 : 255, &uv_in))
                tex_uv |= 1ull << read_slot;
            else
                tex_elsewhere |= 1ull << read_slot;
            if ((array || clamp) && a < 255) used[a] = 1;
            for (u32 component = 0; component < dimensions && coordinate + component < 255; component++)
                used[coordinate + component] = 1;
            if (b < 255) used[b] = 1;
            if (has_level && source < 255) used[source] = 1;
            if (offset_enabled && offset_source < 255) used[offset_source] = 1;
            if (shadow && offset_source + offset_enabled < 255) used[offset_source + offset_enabled] = 1;
            u32 mask = B(insn[i], 31, 4), dst = d;
            for (u32 component = 0; component < 4; component++)
                if (mask & (1u << component)) {
                    if (dst < 255) used[dst] = 1;
                    if (dst < 255) dst++;
                }
        }
        /* Ryujinx InstEmitTexture.EmitTmml: TMML.B takes its handle in Rb; Ra holds an array's layer, then coordinates. */
        if (op->id == O_TMML || op->id == O_TMML_B) {
            int bindless = op->id == O_TMML_B;
            u32 ty = B(insn[i], 28, 3), type = ty >> 1, array = ty & 1;
            u32 off = B(insn[i], 36, 13), bank = 0, bank2 = 0, off2 = 0, indexed = 0, ldc = 0;
            int handle_count =
                bindless ? shader_direct_track_image_handle_pair(flow, i, b, &bank, &off, &bank2, &off2, 0) : 0;
            int memory_slot = bindless && !handle_count
                                  ? direct_memh_slot(flow, si, memh_at, &nmemh, textures, &texture_count, i, b, type,
                                                     array, 0, 0)
                                  : -1;
            if (memory_slot == -2) return snx_reject(si, "texture descriptor count");
            if (bindless && !handle_count && memory_slot < 0)
                return shader_untracked_handle(si, "texture", insn, i, b);
            if (handle_count == 1) indexed = shader_direct_indexed_handle(flow, i, b, stage, &ldc);
            int asked_slot = memory_slot >= 0
                                 ? memory_slot
                                 : shader_direct_add_typed_slot(textures, &texture_count, off, type, array, 0, 0,
                                                                bindless, bank, handle_count, bank2, off2, indexed, ldc);
            if (asked_slot < 0) return snx_reject(si, "texture descriptor count");
            tex_asked |= 1ull << asked_slot;
            for (u32 k = 0; k < array + (type == 0 ? 1 : type == 1 ? 2 : 3); k++)
                if (a + k < 255) used[a + k] = 1;
            if (bindless && b < 255) used[b] = 1;
            u32 mask = B(insn[i], 31, 4), dst = d;
            for (u32 component = 0; component < 4; component++)
                if (mask & (1u << component) && dst < 255) used[dst++] = 1;
            needs_image_query = 1;
        }
        /* TXD and TXD.B: in Ra TXD.B's handle, the coordinates, then the array layer (bits 0-15) and the offsets (from
           bit 16) in one register; in Rb each coordinate's X derivative then its Y one. Mesa's NAK packs them so for
           Maxwell, and Eden reads them so (Ryujinx takes every X derivative first). */
        if (op->id == O_TXD || op->id == O_TXD_B) {
            int bindless = op->id == O_TXD_B;
            u32 ty = B(insn[i], 28, 3), type = ty >> 1, array = ty & 1, count = type == 0 ? 1 : type == 1 ? 2 : 3;
            u32 off = B(insn[i], 36, 13), bank = 0, bank2 = 0, off2 = 0, indexed = 0, ldc = 0;
            int handle_count =
                bindless ? shader_direct_track_image_handle_pair(flow, i, a, &bank, &off, &bank2, &off2, 0) : 0;
            int memory_slot = bindless && !handle_count
                                  ? direct_memh_slot(flow, si, memh_at, &nmemh, textures, &texture_count, i, a, type,
                                                     array, 0, 0)
                                  : -1;
            if (memory_slot == -2) return snx_reject(si, "texture descriptor count");
            if (bindless && !handle_count && memory_slot < 0)
                return shader_untracked_handle(si, "texture", insn, i, a);
            if (handle_count == 1) indexed = shader_direct_indexed_handle(flow, i, a, stage, &ldc);
            int read_slot = memory_slot >= 0
                                ? memory_slot
                                : shader_direct_add_typed_slot(textures, &texture_count, off, type, array, 0, 0,
                                                               bindless, bank, handle_count, bank2, off2, indexed, ldc);
            if (read_slot < 0) return snx_reject(si, "texture descriptor count");
            tex_read |= 1ull << read_slot;
            tex_elsewhere |= 1ull << read_slot;
            u32 coord = a + (u32)bindless, aoffi = B(insn[i], 35, 1);
            for (u32 k = 0; k < count + (array || aoffi); k++)
                if (a + k + (u32)bindless < 255) used[coord + k] = 1;
            if (bindless && a < 255) used[a] = 1;
            for (u32 k = 0; k < 2 * count; k++)
                if (b + k < 255) used[b + k] = 1;
            u32 mask = B(insn[i], 31, 4), dst = d;
            for (u32 component = 0; component < 4; component++)
                if (mask & (1u << component) && dst < 255) used[dst++] = 1;
        }
        if (op->id == O_TXQ || op->id == O_TXQ_B) {
            /* TXQ.B takes the handle in Ra and the level in Ra + 1 */
            int bindless = op->id == O_TXQ_B;
            u32 off = B(insn[i], 36, 13), bank = 0, bank2 = 0, off2 = 0, indexed = 0, ldc = 0;
            int handle_count =
                bindless ? shader_direct_track_image_handle_pair(flow, i, a, &bank, &off, &bank2, &off2, 0) : 0;
            if (handle_count == 1) indexed = shader_direct_indexed_handle(flow, i, a, stage, &ldc);
            u32 memory_probe = bindless && !handle_count
                                   ? shader_direct_memory_handle(flow, si, memh_at, &nmemh, i, a)
                                   : SH_PROBE_NONE;
            if (bindless && !handle_count && memory_probe == SH_PROBE_NONE)
                return shader_untracked_handle(si, "texture", insn, i, a);
            u32 qtype = 1, qarray = 0;
            int guessed = 0, qslot, have_type = 0;
            if (memory_probe != SH_PROBE_NONE) {
                for (int k = 0; k < texture_count; k++) {
                    if ((textures[k].flags & SNX_TEX_MEMORY) && textures[k].cbuf_off == memory_probe) {
                        qtype = textures[k].type;
                        qarray = textures[k].array;
                        have_type = 1;
                        break;
                    }
                }
            } else if (indexed || shader_direct_query_type(flow, bindless, bank, off, &qtype, &qarray)) {
                have_type = 1;
            }
            if (!have_type) {
                /* nothing else in the program reads that texture (one game queries a volume through a bound handle
                   and fetches it through a bindless one, which no tracking joins): the header's dimension, from the
                   key, once the renderer has bound it; 2D before that */
                u8 hint = texture_count < SH_MAXTEX ? si->tex_query_hint[texture_count] : 0;
                if (hint) {
                    qtype = (hint - 1) & 3;
                    qarray = (hint - 1) >> 2 & 1;
                }
                guessed = 1;
            }
            qslot = memory_probe != SH_PROBE_NONE
                        ? direct_memh_slot(flow, si, memh_at, &nmemh, textures, &texture_count, i, a, qtype, qarray,
                                           0, 0)
                        : shader_direct_add_typed_slot(textures, &texture_count, off, qtype, qarray, 0, 0, bindless,
                                                       bank, handle_count, bank2, off2, indexed, ldc);
            if (qslot == -2) return snx_reject(si, "texture descriptor count");
            if (qslot < 0) return snx_reject(si, "texture descriptor count");
            if (guessed) tex_query |= 1ull << qslot;
            tex_asked |= 1ull << qslot;
            needs_image_query = 1;
            if (a < 255) used[a] = 1;
            if (bindless && a + 1 < 255) used[a + 1] = 1;
            u32 target = d;
            for (u32 k = 0; k < 4; k++)
                if (B(insn[i], 31 + k, 1)) {
                    if (target < 255) used[target] = 1;
                    target++;
                }
        }
        if (op->id == O_TLD4S || op->id == O_TLD4 || op->id == O_TLD4_B) {
            u32 indexed = 0, ldc = 0;
            int bindless = op->id == O_TLD4_B;
            u32 off = B(insn[i], 36, 13), bank = 0, bank2 = 0, off2 = 0;
            int handle_count =
                bindless ? shader_direct_track_image_handle_pair(flow, i, b, &bank, &off, &bank2, &off2, 0) : 0;
            if (handle_count == 1) indexed = shader_direct_indexed_handle(flow, i, b, stage, &ldc);
            u32 ty = op->id == O_TLD4S ? 2 : B(insn[i], 28, 3);
            u32 type = ty >> 1, array = ty & 1;
            u32 shadow = B(insn[i], 50, 1);
            int memory_slot = bindless && !handle_count
                                  ? direct_memh_slot(flow, si, memh_at, &nmemh, textures, &texture_count, i, b, type,
                                                     array, shadow, 0)
                                  : -1;
            if (memory_slot == -2) return snx_reject(si, "texture descriptor count");
            if (bindless && !handle_count && memory_slot < 0)
                return shader_untracked_handle(si, "texture", insn, i, b);
            int read_slot = memory_slot >= 0
                                ? memory_slot
                                : shader_direct_add_typed_slot(textures, &texture_count, off, type, array, shadow, 0,
                                                               bindless, bank, handle_count, bank2, off2, indexed, ldc);
            if (read_slot < 0) return snx_reject(si, "texture descriptor count");
            tex_read |= 1ull << read_slot;
            tex_elsewhere |= 1ull << read_slot;
            if (a < 255) used[a] = 1;
            if (op->id == O_TLD4S) {
                if (b < 255) used[b] = 1;
                if (B(insn[i], 51, 1)) needs_gather_extended = 1;
                if (B(insn[i], 55, 1)) {
                    needs_glsl = 1;
                    if (g_spirv_translate.half_rounding & 1) needs_f16 = 1;
                }
                if (B(insn[i], 50, 1) || B(insn[i], 51, 1)) {
                    if (a + 1 < 255) used[a + 1] = 1;
                    if (B(insn[i], 50, 1) && B(insn[i], 51, 1) && b + 1 < 255) used[b + 1] = 1;
                }
                u32 db = B(insn[i], 28, 8);
                if (!B(insn[i], 55, 1) && d < 254) used[d + 1] = 1;
                if (db < 255) used[db] = 1;
                if (!B(insn[i], 55, 1) && db < 254) used[db + 1] = 1;
            } else {
                u32 coords = (type == 0 ? 1u : type == 1 ? 2u : 3u) + array;
                for (u32 k = 1; k < coords; k++)
                    if (a + k < 255) used[a + k] = 1;
                u32 extra = b + bindless;
                if (B(insn[i], bindless ? 36 : 54, 2) == 1) {
                    if (extra < 255) used[extra] = 1;
                    extra++;
                    needs_gather_extended = 1;
                } else if (B(insn[i], bindless ? 36 : 54, 2) == 2) {
                    if (extra < 255) used[extra] = 1;
                    if (extra + 1 < 255) used[extra + 1] = 1;
                    extra += 2;
                    needs_gather_extended = 1;
                }
                if (shadow && extra < 255) used[extra] = 1;
                u32 mask = B(insn[i], 31, 4), dst = d;
                for (u32 component = 0; component < 4; component++)
                    if (mask & (1u << component) && dst < 255) used[dst++] = 1;
            }
        }
        if (op->id == O_IPA && B(insn[i], 38, 1)) {
            /* indexed: any generic input the header's map gives a mode, the perspective ones through FragCoord */
            if (B(insn[i], 51, 1)) needs_glsl = 1;
            used[a] = 1;
            ipa_indexed = 1;
            for (u32 v = 0; v < 32; v++)
                if ((sph[6 + v / 4] >> (v % 4 * 8)) & 0xff) {
                    inputs_used[v] = 1;
                    if (shader_ipa_interpolation(sph, v) == 2) needs_fragcoord = 1;
                }
            if (B(insn[i], 54, 2) == 1 && b < 255) used[b] = 1;
        } else if (op->id == O_IPA) {
            if (B(insn[i], 51, 1)) needs_glsl = 1;
            u32 addr = B(insn[i], 30, 8) * 4;
            if (addr == 0x64) {
                layer_input_used = 1;
            } else if (addr == 0x3fc) {
                needs_frontface = 1;
            } else if (addr == 0x2e0 || addr == 0x2e4) {
                needs_point_coord = 1;
            } else if (addr == 0x60) {
                primitive_id_used = 1;
            } else if (addr >= 0x80) {
                u32 input = (addr - 0x80) >> 4;
                u32 interpolation = shader_ipa_interpolation(sph, input);
                inputs_used[input] = 1;
                if (interpolation == 2) needs_fragcoord = 1;
                if (interpolation == 2 && input < 32) smooth_in |= 1u << input;
                if (shader_ipa_position(pos_in, sph, addr)) needs_frag_ndc = 1;
            } else
                needs_fragcoord = 1;
            if (addr == 0x70 || addr == 0x74) needs_scale = 1;
            if (addr == 0x74) needs_frag_y = 1;
            if (B(insn[i], 54, 2) == 1 && b < 255) used[b] = 1;
        }
        if (op->id == O_EXIT && flow_always(insn[i])) has_exit = 1;
        if (op->id == O_KIL) needs_demote = 1;
        if (stage == ST_FS &&
            (op->id == O_TMML || op->id == O_TMML_B || (op->id == O_TEXS && !shader_texs_explicit(B(insn[i], 53, 4))) ||
             ((op->id == O_TEX || op->id == O_TEX_B) &&
              (B(insn[i], op->id == O_TEX_B ? 37 : 55, 3) == 0 || B(insn[i], op->id == O_TEX_B ? 37 : 55, 3) == 2 ||
               B(insn[i], op->id == O_TEX_B ? 37 : 55, 3) == 6))))
            needs_derivatives = 1;
        if (stage == ST_FS && shader_helper_side_effect(op->id)) needs_demote = 1;
        if (op->id == O_KIL) has_discard = 1;
        if (op->id == O_VOTE || op->id == O_SHFL) needs_subgroup = votes = 1;
        if (op->id == O_SHFL && stage == ST_FS && g_spirv_translate.quad && shader_shfl_quad(insn[i], NULL))
            needs_quad = 1;
        if (op->id == O_SHFL && stage == ST_FS) {
            u8 dir[4];
            if (shader_shfl_quad_lanes(insn[i], dir, NULL) && (dir[0] | dir[1] | dir[2] | dir[3])) quad_reads = 1;
        }
        /* FSWZADD's lanes in a quad are the subgroup's, as SHFL's are, when they don't all do the same */
        if (op->id == O_FSWZADD && shader_fswzadd_lanes(insn[i], B(insn[i], 28, 2)) != 15)
            needs_subgroup = swizzle_lanes = 1;
        if (op->id == O_S2R && (B(insn[i], 20, 8) == 0 || (B(insn[i], 20, 8) >= 0x38 && B(insn[i], 20, 8) <= 0x3c)))
            lane_used = 1;
    }
    /* the lane and its masks come from the subgroup, where VOTE and SHFL see the lanes. A vertex pipeline program
       without them has the lane of the batch model the translator gives it (SR_INVOCATION_INFO's primitive index 0:
       each primitive has its batch to itself), whatever the device's subgroups: a control program's invocations are
       lanes 0 up, its invocation id, and any other's is lane 0. NVN's evaluation programs read SR_LANEID (into a
       register SR_INVOCATION_INFO then overwrites), and on a device without subgroups in that stage (lavapipe) the
       program wasn't translated and its draws were lost.
       A vertex, evaluation or geometry program that votes or shuffles, on a device without subgroups in its stage,
       runs each invocation as a warp whose only active lane is lane 0, as the console runs a batch of one vertex or
       primitive: its ballot is its own bit, VOTE.ALL and VOTE.ANY are its predicate, VOTE.EQ is true, and SHFL keeps
       its own value, which is the console's for its own lane or one out of range and as good as any for a lane
       that runs nothing. Control programs keep the subgroup: their invocations are the lanes of one warp together.
       A fragment program that votes, shuffles, reads its lane or swizzles across its quad, on a device without
       subgroups in the fragment stage, runs each invocation as one lane alone too, the lane of its place in its 2x2
       quad (DirectCtx.quad_lane, from FragCoord): its ballot is that lane's bit, the votes are its predicate,
       FSWZADD takes the mode of its place, a SHFL within the quad reads the other pixel's register through fine
       derivatives (sail/sm53_thread_spirv.h's quad_read; dFdx and dFdy are SHFL.BFLY then FSWZADD on the console) and any other
       SHFL keeps its own value. Those reads take every pixel of the quad in step, as derivatives do.
       A compute program's warps are whole, so on a device whose subgroups are narrower one runs as lone lanes only where
       warp_idioms.c shows that gives what the console does (shader_lone_lane_gives, once it is written) */
    int quad_lane = stage == ST_FS && !can_subgroup && (votes || swizzle_lanes || lane_used);
    int lone_lane = quad_lane || (votes && !swizzle_lanes && !can_subgroup &&
                                  (stage == ST_VS || stage == ST_TES || stage == ST_GS || stage == ST_CS));
    int lane_model = quad_lane || (stage == ST_CS ? lone_lane : (!needs_subgroup || lone_lane) && stage != ST_FS);
    int lane_is_invocation = lane_model && stage == ST_TCS;
    if (lane_used && lane_is_invocation) invocation_used = 1;
    if (lane_used && !lane_model) needs_subgroup = 1;
    if (lone_lane) needs_subgroup = 0;
    if (quad_lane) {
        needs_quad = 0;
        needs_fragcoord = 1;
        if (quad_reads) needs_derivatives = 1;
    }
    if (needs_f16 && (g_spirv_translate.half_rounding & 2)) needs_f64 = 1;
    if (!has_exit) return snx_reject(si, "missing exit");
    if (has_pexit && has_conditional_exit) return snx_reject(si, "conditional EXIT with PEXIT token");
    if (needs_subgroup && !can_subgroup) return snx_reject(si, "subgroup ballot/shuffle unavailable");
    /* a device without doubles (Metal has none) computes them as floats, from and to the registers' F64 pairs: 24 bits
       of each significand in place of 53, where the rejected program lost its whole draw */
    int soft_f64 = needs_f64 && !can_preserve_f64;
    if (soft_f64) needs_f64 = 0, needs_glsl = 1;
    /* The flow loop runs one block per iteration, so lanes that took the two sides of a branch reach the join on
       different iterations, and VOTE, SHFL and BAR would see part of the warp. Each iteration runs only the lanes
       at the subgroup's lowest pc, as the hardware reconverges: lanes ahead wait for the others to reach them. */
    converge = has_flow && can_subgroup && (needs_subgroup || has_barrier || needs_derivatives);
    /* Without subgroups in the fragment stage nothing holds a lane of that loop for its quad, and a derivative taken
       after a join would read registers of lanes that are elsewhere in the program. Such a program is translated only
       as structured flow, where a quad's lanes meet again at each construct's merge on any device, as every
       compiled fragment shader's ifs and loops need them to */
    int quad_flow = has_flow && needs_derivatives && !can_subgroup;
    /* FTZ per instruction: without the execution mode, or with it where some FADD, FMUL or FFMA keeps subnormals (the
       mode is the whole module's). Never on a device that flushes by itself, which also flushes those that keep them:
       the flush would change no bit */
    int soft_ftz_on = can_flush != SH_FTZ_NATIVE && (can_flush == SH_FTZ_EMULATE || fp32_preserve);
    if (needs_shared && (stage != ST_CS || si->shared_size <= 0)) return snx_reject(si, "shared memory size");
    for (int i = 0; i < texture_count; i++)
        if (textures[i].shadow && (si->tex_int_mask & (1ull << i))) return snx_reject(si, "integer shadow texture");
    u32* pop_targets = has_stack || has_return ? calloc(n, sizeof *pop_targets) : NULL;
    if ((has_stack || has_return) && !pop_targets) return NULL;
    /* why the program's flow runs in the dispatch loop below, for the log (ShaderInfo.flow_why) */
    char flow_why[sizeof si->flow_why] = "";
    int crs_static =
        !has_pexit && (has_stack || has_return) && shader_resolve_crs(insn, n, pop_targets, flow_why, sizeof flow_why);
    /* a rare decision: why the control stack stays at run time instead of being resolved here */
    SNX_ZONE_T(z_snx_crs, "shader control stack", "%s",
               !has_stack && !has_return ? "none" : crs_static ? "static" : flow_why[0] ? flow_why : "dynamic");
    SNX_ZONE_END(z_snx_crs);
    int dynamic_stack = has_pexit || (has_stack && !crs_static);
    /* where the walk follows the stack, each RET branches to its PRET's target or ends the program: only calls, and
       returns it can't follow, keep a stack of return points at run time */
    if (has_return && !crs_static) has_calls = 1;

    u8* gb_at = calloc(n, 1);
    if (!gb_at) {
        free(pop_targets);
        return NULL;
    }
    int gtags[255] = {0}, ngbuf = 0;
    u32 gbuf_wmask = 0, gbuf_rmask = 0;
    u32 gbuf_off[16] = {0};
    /* the first access whose base the tracking lost (0 for none), its register, and whether one of them stores or
       loads */
    u32 untracked_at = 0, untracked_reg = 0;
    int untracked_store = 0, untracked_load = 0;
    for (u32 i = 11; i < n; i++) {
        u32 second;
        u32 r;
        if (!IDX_OK(i)) continue;
        u64 w = insn[i];
        int op = flow->op[i]->id;
        u32 d = B(w, 0, 8), a = B(w, 8, 8), b = B(w, 20, 8);
        int tag = 0;
        /* Direct CBE export is disabled (SR_DIRECTCBEWRITE* are zero). Track its address separately so the
           compiler's unused direct-export stores do not require a guest global-buffer descriptor. */
        if (op == O_S2R && B(w, 20, 8) == 0x15)
            tag = 0xcbe;
        else if (op == O_MOV_C) {
            tag = shader_gbuf_tag(stage, B(w, 34, 5), B(w, 20, 14) * 4);
            if (!tag) tag = shader_gbuf_tag_any(stage, B(w, 34, 5), B(w, 20, 14) * 4);
        } else if (op == O_LDC && a == 255 && (B(w, 48, 3) == 4 || B(w, 48, 3) == 5)) {
            tag = shader_gbuf_tag(stage, B(w, 36, 5), (u32)(i32)(i16)B(w, 20, 16));
            if (!tag) tag = shader_gbuf_tag_any(stage, B(w, 36, 5), (u32)(i32)(i16)B(w, 20, 16));
        } else if (op == O_MOV_R)
            tag = b == 255 ? 0 : gtags[b];
        else if (op == O_IADD32I && a < 255)
            tag = gtags[a];
        else if (op == O_IADD_I && a < 255 && B(w, 48, 2) != 1)
            tag = gtags[a];
        else if (op == O_IADD_C) {
            tag = shader_gbuf_tag(stage, B(w, 34, 5), B(w, 20, 14) * 4);
            if (!tag && B(w, 48, 2) != 2 && a < 255) tag = gtags[a];
            /* an index plus a bare address of the program's own, neither negated. Of two such constants added
               (an offset into the buffer, then its address), the one nearest the access is the base, as Eden's
               breadth-first search back from the access finds it: one game adds c[16][0x10], an offset, and then
               c[6][0x0], the address. An NVN descriptor's address already in Ra stays the base */
            if (!B(w, 48, 2) && (!tag || tag > 0xFFFF)) {
                int bare = shader_gbuf_tag_any(stage, B(w, 34, 5), B(w, 20, 14) * 4);
                if (bare) tag = bare;
            }
            if (B(w, 48, 2) == 1) tag = 0;
        } else if (op == O_IADD_R) {
            tag = B(w, 48, 2) == 1      ? (a < 255 ? gtags[a] : 0)
                  : B(w, 48, 2) == 2    ? (b < 255 ? gtags[b] : 0)
                  : a < 255 && gtags[a] ? gtags[a]
                  : b < 255             ? gtags[b]
                                        : 0;
        } else if ((op == O_IADD3_I || (op == O_IADD3_R && !B(w, 31, 8))) && !B(w, 48, 4)) {
            u32 cr = B(w, 39, 8);
            tag = a < 255 && gtags[a]          ? gtags[a]
                  : cr < 255 && gtags[cr]      ? gtags[cr]
                  : op == O_IADD3_R && b < 255 ? gtags[b]
                                               : 0;
        } else if (op == O_ISCADD_C && B(w, 48, 2) != 1) {
            tag = shader_gbuf_tag(stage, B(w, 34, 5), B(w, 20, 14) * 4);
            if (!tag) tag = shader_gbuf_tag_any(stage, B(w, 34, 5), B(w, 20, 14) * 4);
        } else if (op == O_ISCADD_R && B(w, 48, 2) != 1 && b < 255)
            tag = gtags[b];
        /* LEA's low word adds the base the same way, with its carry out for the high word's LEA.HI.X; negated
           (bit 45) or with a carry in (bit 46) it is no base plus an index */
        else if (op == O_LEA_LC && !B(w, 45, 2)) {
            tag = shader_gbuf_tag(stage, B(w, 34, 5), B(w, 20, 14) * 4);
            if (!tag) tag = shader_gbuf_tag_any(stage, B(w, 34, 5), B(w, 20, 14) * 4);
        } else if (op == O_LEA_LR && !B(w, 45, 2) && b < 255)
            tag = gtags[b];
        if (op == O_LDG || op == O_STG || op == O_RED || op == O_ATOM || op == O_ATOM_CAS) {
            int current = a < 255 ? gtags[a] : 0, slot = 0;
            if (!current && (op == O_LDG || op == O_STG) && B(w, 48, 3) >= 4) {
                /* the address came along a path the tracking doesn't follow (a switch's case, a loop): it is found
                   among the program's tracked buffers when it runs (shader_global_dynamic) */
                gb_at[i] = GB_DYNAMIC;
                untracked_store |= op == O_STG;
                untracked_load |= op == O_LDG;
                if (!untracked_at) {
                    untracked_at = i;
                    untracked_reg = a;
                }
            } else if (!current) {
                untracked_at = i;
                untracked_reg = a;
                return shader_untracked_reject(si, insn, untracked_at, untracked_reg, gb_at, pop_targets);
            } else if (current == 0xcbe) {
                if (op != O_STG) {
                    free(gb_at);
                    free(pop_targets);
                    return snx_reject(si, "direct CBE address used for a non-export operation");
                }
                gb_at[i] = 255; /* disabled direct CBE export */
            } else {
                u32 descriptor = (u32)(current - 1);
                for (; slot < ngbuf && gbuf_off[slot] != descriptor; slot++) {}
                if (slot == ngbuf) {
                    /* the last slot holds the shared memory where it is spilled (SH_SHARED_SPILL) */
                    if (ngbuf == (needs_shared && si->shared_spill ? SH_SHARED_SPILL : 16)) {
                        free(gb_at);
                        free(pop_targets);
                        return snx_reject(si, needs_shared && si->shared_spill
                                                     ? "global buffer count, with the shared memory in a buffer"
                                                     : "global buffer count");
                    }
                    gbuf_off[ngbuf++] = descriptor;
                }
                gb_at[i] = (u8)(slot + 1);
                if (op != O_LDG) gbuf_wmask |= 1u << slot;
                if (op != O_STG) gbuf_rmask |= 1u << slot; /* a load or an atomic */
                {
                    u32 bank = SH_GBUF_BANK(descriptor), at = SH_GBUF_OFFSET(descriptor);
                    cbuf_used[bank] = 1;
                    if ((at | 15u) + 1 > cbuf_max[bank]) cbuf_max[bank] = (at | 15u) + 1;
                }
            }
        }
        /* every register the instruction writes stops being a pointer, then its destination takes the new tag */
        second = op == O_TEXS || op == O_TLDS || op == O_TLD4S ? B(w, 28, 8) : 255;
        for (r = d; r < d + 4 && r < 255; r++)
            if (shader_writes_reg(w, op, r)) gtags[r] = 0;
        for (r = second; r < second + 2 && r < 255; r++)
            if (shader_writes_reg(w, op, r)) gtags[r] = 0;
        if (shader_writes_reg(w, op, d)) gtags[d] = tag;
    }
    /* an untracked access needs a tracked buffer to be in; one that stores may write any of them */
    if (untracked_at && ngbuf) {
        untracked_at = 0;
        if (untracked_store) gbuf_wmask |= (1u << ngbuf) - 1;
        if (untracked_load) gbuf_rmask |= (1u << ngbuf) - 1;
    }
    if (untracked_at) return shader_untracked_reject(si, insn, untracked_at, untracked_reg, gb_at, pop_targets);
    /* a compute program's stores and atomics record the bytes they write in its write log (write_log.c), a part for
       each buffer it writes, in slot order. Every store to such a buffer must log, or the renderer, which lands only
       the bytes logged, drops the others */
    u8 wlog_mark[16] = {0};
    u8 nmarks = 0;
    for (int slot = 0; stage == ST_CS && slot < ngbuf; slot++)
        if (gbuf_wmask >> slot & 1) wlog_mark[slot] = ++nmarks;

    /* A zero skip bit forwards that scalar from the input primitive. */
    if (passthrough) {
        if ((~si->gp_skip_mask[0] >> 28) & 15) position_used = position_in_used = 1;
        for (u32 a = 0; a < 32; a++)
            if ((~si->gp_skip_mask[1 + a / 8] >> ((a % 8) * 4)) & 15) inputs_used[a] = outputs_used[a] = 1;
    }

    /* the primitives of the stages between: the control program's output patch (the SPH's threads per input
       primitive), the evaluation program's domain, spacing and output (ShaderInfo.rt_int_mask), and the geometry
       program's input and output primitives */
    if (stage == ST_TCS && (!out_vertices || out_vertices > 32))
        return snx_reject_buffers(si, "patch output vertices", pop_targets, gb_at);
    /* a mask of viewport 0 takes the place of an index the program writes, which the translation, keeping the
       index, wouldn't */
    if (viewport_mask_one && viewport_used)
        return snx_reject_buffers(si, "viewport mask 1 beside a viewport index: viewport 0 or the index's",
                                          pop_targets, gb_at);
    /* Only the last active vertex-processing stage selects the layer and viewport. A control program can write
       these outputs, but its later evaluation stage makes them inert. They have no downstream builtin inputs. */
    if (stage == ST_TCS) layer_output_used = viewport_used = 0;
    if (viewport_used && !(g_spirv_translate.viewport_index & (stage == ST_GS ? 2 : 1)))
        return snx_reject_buffers(si, "viewport index output unavailable", pop_targets, gb_at);
    if ((point_size_used || point_in_used) && stage == ST_TCS && !g_spirv_translate.stage_point_size)
        return snx_reject_buffers(si, "tessellation point size unavailable", pop_targets, gb_at);
    if (stage == ST_TES && ((si->rt_int_mask & 3) == 3 || ((si->rt_int_mask >> 4) & 3) == 3))
        return snx_reject_buffers(si, "tessellation domain or spacing", pop_targets, gb_at);
    if (stage == ST_GS && in_vertices != 1 && in_vertices != 2 && in_vertices != 3 && in_vertices != 4 &&
        in_vertices != 6)
        return snx_reject_buffers(si, "geometry input primitive", pop_targets, gb_at);
    if (stage == ST_GS && !passthrough && ((sph[3] >> 24) & 15) != 1 && ((sph[3] >> 24) & 15) != 6 &&
        ((sph[3] >> 24) & 15) != 7)
        return snx_reject_buffers(si, "geometry output topology", pop_targets, gb_at);
    if (stage == ST_GS && ((sph[4] & 0xfff) > 256 || (sph[2] >> 24) > 32))
        return snx_reject_buffers(si, "geometry output vertices or invocations", pop_targets, gb_at);
    u32 stream_mask = 0;
    for (u32 b = 0; b < 4; b++) {
        if (!si->xfb.count[b]) continue;
        if (si->xfb.stream[b] > 3 || (si->xfb.stream[b] && stage != ST_GS))
            return snx_reject_buffers(si, "transform feedback stream", pop_targets, gb_at);
        if (si->xfb.stream[b]) stream_mask |= 1u << si->xfb.stream[b];
    }
    if (stream_mask && !g_spirv_translate.geometry_streams)
        return snx_reject_buffers(si, "geometry streams unavailable", pop_targets, gb_at);
    if (stream_mask && !g_spirv_translate.geometry_streams_lines_triangles && ((sph[3] >> 24) & 15) != 1)
        return snx_reject_buffers(si, "nonpoint transform feedback streams unavailable", pop_targets, gb_at);
    /* Each distinct handle range and sampled image kind needs its own descriptor table. */
    for (k_indexed = 0; k_indexed < texture_count; k_indexed++) {
        const ShTex* t = &textures[k_indexed];
        if (!(t->flags & SNX_TEX_INDEXED)) continue;
        if ((t->flags & 1) || ((t->flags & 2) && stage == ST_CS))
            return snx_reject_buffers(si, "indexed raw or compute multisample texture", pop_targets, gb_at);
        indexed_shadow |= t->shadow;
        int table = 0;
        while (table < indexed_count && !shader_same_indexed_table(t, &textures[first_indexed[table]])) table++;
        if (table == indexed_count) {
            if (indexed_count == SH_INDEXED_TABLES)
                return snx_reject_buffers(si, "indexed texture table count", pop_targets, gb_at);
            first_indexed[indexed_count++] = k_indexed;
        }
        indexed_table[k_indexed] = table;
    }
    /* the 2D slots the key marks rectangle textures, whose samples normalize their coordinates (shader_rect_coords) */
    u64 rect_slots = 0;
    for (int k = 0; k < texture_count; k++)
        if ((si->tex_rect_mask >> k & 1) && textures[k].type == 1 && !(textures[k].flags & SNX_TEX_INDEXED))
            rect_slots |= 1ull << k;
    if (rect_slots) {
        needs_image_query = 1;
        if (stage == ST_FS) needs_texel_scale = 1; /* a scaled target's size is unscaled first */
    }
    if (advanced_blend) {
        if (image_info.nimg >= 8 || !(target & 15) || (target & ~15u) ||
            (sph[19] & (si->late_depth ? 2u : 3u)) || si->rt_int_mask ||
            ((si->advanced_blend >> 37) & 63) < 5 || ((si->advanced_blend >> 37) & 63) > 50 ||
            ((si->advanced_blend >> 44) & 3) > 2 ||
            ((si->advanced_blend_mask & SH_BLEND_MULTISAMPLE) &&
             (!(si->advanced_blend_mask >> 8 & 63) || (si->advanced_blend_mask >> 8 & 63) > 32)))
            return snx_reject_buffers(si, "programmable blend interface", pop_targets, gb_at);
        needs_fragcoord = needs_demote = 1;
        if (si->advanced_blend_mask & SH_BLEND_ARRAY) layer_input_used = 1;
        if (si->advanced_blend_mask & SH_BLEND_MULTISAMPLE) needs_coverage = 1;
    }
    if (si->late_depth) {
        needs_fragcoord = needs_frontface = needs_coverage = needs_demote = 1;
    }
    /* the pre-draw capture's slots (ShaderInfo.predraw_slots): each read only at the own pixel, and its own interlock,
       which is the program's one */
    u64 predraw = stage == ST_FS ? si->predraw_slots : 0;
    if (predraw) {
        u64 own = tex_read & ~tex_elsewhere & ~(tex_screen & tex_uv);
        if ((predraw & ~(own & predraw_capable(textures, texture_count, si))) || advanced_blend || si->late_depth ||
            (si->advanced_blend_mask & SH_CAPTURE_TILED) || snx_popcount64(predraw) > SH_PREDRAW_MAX ||
            image_info.nimg + 1 + (int)snx_popcount64(predraw) > 8)
            return snx_reject_buffers(si, "pre-draw capture interface", pop_targets, gb_at);
        needs_fragcoord = 1;
    }
    if (stage == ST_FS && (si->advanced_blend_mask & SH_CAPTURE_TILED)) {
        needs_fragcoord = 1;
        if (si->advanced_blend_mask & SH_BLEND_ARRAY) layer_input_used = 1;
    }
    if (si->coverage_to_color) {
        if (stage != ST_FS || si->coverage_to_color > 8 || advanced_blend ||
            !(si->rt_int_mask & (1u << (si->coverage_to_color - 1))))
            return snx_reject_buffers(si, "coverage-to-color integer output", pop_targets, gb_at);
        needs_coverage = 1;
    }
    /* the per-vertex pass: the generics it takes, and a generic of the three positions, which nothing else may use */
    if (per_vertex_in) {
        pv_mask = smooth_in & ~si->in_unfed_mask & ~pos_in;
        int taken = inputs_used[pv_slot];
        /* a geometry program's values: the position's three generics, then two for each generic of the pass */
        for (u32 g = pv_flat ? pv_slot + 1 : 32; g < 32 && g < shader_varying_copy(pv_mask, pv_slot, 32, 0); g++)
            taken |= inputs_used[g];
        if (ipa_indexed || legacy_fs || taken || (pv_flat && shader_varying_copy(pv_mask, pv_slot, 32, 0) > 32))
            return snx_reject_buffers(si, "a per-vertex pass over indexed, legacy or the position's inputs",
                                              pop_targets, gb_at);
        if (pv_mask) needs_frag_ndc = needs_fragcoord = 1;
    }
    if (position_slot && (position_slot > 32 || indexed_store || outputs_used[position_slot - 1]))
        return snx_reject_buffers(si, "the position's copy onto a generic the program writes", pop_targets,
                                          gb_at);
    /* a capture's push constants have their own third vector */
    if (needs_frag_ndc && (si->advanced_blend_mask & SH_CAPTURE_SOURCE))
        return snx_reject_buffers(si, "a varying pass in a capture's fragment program", pop_targets, gb_at);
    SNX_ZONE_END(z_snx_dataflow);
    if (phase) phase[PH_DATAFLOW] += plat_ns() - pt;
    /* the program's blocks and its structure, before the module is started: a refusal here has nothing to undo */
    pt = phase ? plat_ns() : 0;
    SNX_ZONE(z_snx_structure, "shader structure");
    u32 *case_labels = NULL, *case_literals = NULL;
    u8* block_start = NULL;
    size_t case_count = 0;
    ShStructure* structure = NULL;
    if (has_flow) {
        /* one case for each instruction, and the case of lanes waiting to reconverge */
        case_labels = calloc(n + 1, sizeof *case_labels + sizeof *case_literals + 1);
        if (!case_labels) abort();
        case_literals = case_labels + n + 1;
        block_start = (u8*)(case_literals + n + 1);
        block_start[11] = 1;
        int unknown_brx = 0;
        for (u32 i = 11; i < n; i++) {
            if (!IDX_OK(i)) continue;
            int id = flow->op[i]->id;
            if ((id == O_CAL && B(insn[i], 5, 1)) || id == O_JCAL || id == O_JMP || id == O_JMX) unknown_brx = 1;
            if (id == O_BRX) {
                u32 targets[64];
                int count = shader_brx_targets(insn, i, n, targets, 64);
                if (count < 0)
                    unknown_brx = 1;
                else
                    for (int k = 0; k < count; k++) block_start[targets[k]] = 1;
            }
            if (id == O_BRA || (id == O_CAL && !B(insn[i], 5, 1)) || id == O_PRET || id == O_PEXIT || id == O_SSY ||
                id == O_PBK || id == O_PCNT)
                block_start[bra_target(insn[i], i)] = 1;
            if (!dynamic_stack && (id == O_SYNC || id == O_BRK || id == O_CONT)) block_start[pop_targets[i]] = 1;
            if (!has_calls && id == O_RET && pop_targets[i]) block_start[pop_targets[i]] = 1;
            if (id == O_BRA || id == O_CAL || id == O_JCAL || id == O_JMP || id == O_JMX || id == O_RET ||
                id == O_BRX || id == O_SYNC || id == O_BRK || id == O_CONT || id == O_EXIT) {
                u32 next = shader_next_instruction(i, n);
                if (next < n) block_start[next] = 1;
            }
        }
        /* Unknown jump tables retain a case for every possible instruction target. */
        if (unknown_brx)
            for (u32 i = 11; i < n; i++)
                if (IDX_OK(i)) block_start[i] = 1;
        /* The program's own branches and loops as structured constructs, where its control flow allows them: the
           dispatch loop below makes every register live around one big loop, and costs a driver as much to compile
           again as the program's code. Lanes that must reconverge for subgroup operations, barriers or derivatives
           take them where the device reconverges them at each construct's merge (MaximallyReconvergesKHR), as the
           hardware does at its SYNC targets, and keep the loop otherwise, which runs the lowest pc first */
        if (!advanced_blend && !dynamic_stack && !has_calls && (!converge || g_spirv_translate.maximal_reconvergence) &&
            !unknown_brx)
            structure = shader_structure(insn, n, block_start, pop_targets);
        if (!structure && !flow_why[0])
            snprintf(flow_why, sizeof flow_why, "%s",
                     advanced_blend ? "advanced blend"
                     : has_pexit    ? "a PEXIT"
                     : has_calls    ? "a call"
                     : unknown_brx  ? "an indirect jump"
                     : converge && !g_spirv_translate.maximal_reconvergence
                         ? "lanes that reconverge, without maximal reconvergence"
                         : "flow the structure can't take");
        if (quad_flow && !structure) {
            const char* with = advanced_blend  ? "advanced blend"
                               : dynamic_stack ? "a run-time control stack"
                               : has_calls     ? "calls"
                               : unknown_brx   ? "indirect jumps"
                                               : "flow without a structure";
            char why[sizeof si->first_unsupported];
            snprintf(why, sizeof why, "derivatives after flow, without fragment subgroups, in a program with %s", with);
            free(case_labels);
            return snx_reject_buffers(si, why, pop_targets, gb_at);
        }
    }
    if (has_flow && flow_why[0]) {
        SNX_ZONE_TEXT(z_snx_structure, "dispatch loop: %s", flow_why);
        SNX_ZONE_VALUE(z_snx_structure, 1);
        SNX_PLOT("shader flow fallback", 1);
    }
    SNX_ZONE_END(z_snx_structure);
    if (phase) phase[PH_STRUCTURE] += plat_ns() - pt;
    {
        u32 nb = 0;
        if (block_start)
            for (u32 i = 11; i < n; i++)
                if (IDX_OK(i) && block_start[i]) nb++;
        SNX_PLOT("shader instructions", (double)n);
        SNX_PLOT("shader blocks", (double)(nb ? nb : 1));
        SNX_PLOT("shader branches", (double)flow->nflow);
    }
    pt = phase ? plat_ns() : 0;
    SNX_ZONE(z_snx_alloc, "shader alloc");
    DirectCtx* c = calloc(1, sizeof *c);
    if (!c) {
        free(case_labels);
        free(structure);
        free(gb_at);
        free(pop_targets);
        return NULL;
    }
    c->ftz_float = can_preserve;
    c->soft_ftz_on = soft_ftz_on;
    spv_emit_init(&c->emit, (size_t)n * 20 + 128);
    spv_emit_shader_capability(&c->emit);
    int post_depth_coverage = (si->coverage_to_color && !si->late_depth) ||
        (advanced_blend && (si->advanced_blend_mask & SH_BLEND_MULTISAMPLE) &&
         (si->advanced_blend_mask & SH_BLEND_EARLY_TESTS));
    if (post_depth_coverage) {
        spv_emit_extension(&c->emit, "SPV_KHR_post_depth_coverage");
        spv_emit_capability(&c->emit, SPV_CAPABILITY_SAMPLE_MASK_POST_DEPTH_COVERAGE);
    }
    if (predraw) {
        spv_emit_extension(&c->emit, "SPV_EXT_fragment_shader_interlock");
        spv_emit_capability(&c->emit, SPV_CAPABILITY_FRAGMENT_SHADER_PIXEL_INTERLOCK_EXT);
    }
    if (advanced_blend || si->late_depth) {
        spv_emit_extension(&c->emit, "SPV_EXT_fragment_shader_interlock");
        spv_emit_capability(&c->emit, SPV_CAPABILITY_FRAGMENT_SHADER_PIXEL_INTERLOCK_EXT);
        if (advanced_blend) spv_emit_capability(&c->emit, SPV_CAPABILITY_STORAGE_IMAGE_READ_WITHOUT_FORMAT);
        c->blend_end = spv_emit_id(&c->emit);
    }
    if (stage == ST_TCS || stage == ST_TES) spv_emit_capability(&c->emit, SPV_CAPABILITY_TESSELLATION);
    if (stage == ST_GS) spv_emit_capability(&c->emit, SPV_CAPABILITY_GEOMETRY);
    if (stream_mask) spv_emit_capability(&c->emit, SPV_CAPABILITY_GEOMETRY_STREAMS);
    if (needs_demote || (converge && stage == ST_FS)) {
        spv_emit_capability(&c->emit, SPV_CAPABILITY_DEMOTE_TO_HELPER_INVOCATION);
        spv_emit_demote_extension(&c->emit);
    }
    if (needs_f16) spv_emit_float16_capability(&c->emit);
    if (needs_f64) spv_emit_float64_capability(&c->emit);
    if (needs_clock) spv_emit_shader_clock_extension(&c->emit);
    /* the banks read by device address from bases in the per-draw block (ShCaps.cb_address): each uniform bank of a
       vertex or fragment program, with no window and no uniform buffer. Not where the stages' tables read them
       (ShCaps.cb_bda) */
    u32 cba_banks = 0;
    if (g_spirv_translate.cb_address && !g_spirv_translate.cb_bda && (stage == ST_VS || stage == ST_FS))
        for (u32 i = 0; i < 18 && i < g_spirv_translate.uniform_cbufs; i++)
            if (cbuf_used[i]) cba_banks |= 1u << i;
    if (cba_banks) needs_i64 = 1;
    /* a vertex or fragment program's plain textures through the texture table (ShCaps.tex_table), each a word of the
       draw's words: where each is a float texture of a 2D image's view, and no pre-draw capture reads one outside the
       instructions that sample (predraw_prologue). Else the program keeps its descriptors, as the renderer gives a
       program the table for all its plain slots or for none */
    int table_prog = g_spirv_translate.tex_table && g_spirv_translate.cb_windows &&
                     (stage == ST_VS || stage == ST_FS) && !predraw && texture_count > 0;
    for (int i = 0; table_prog && i < texture_count; i++)
        if (!(textures[i].flags & SNX_TEX_INDEXED) &&
            ((textures[i].flags & 1) || (si->tex_int_mask >> i & 1) || textures[i].type > 3))
            table_prog = 0;
    /* pool_map: a table program's plain slots read their handles and the draw's pool map by device address (the
       per-draw block's SH_DRAW_MAP), as an SM86 program does: each handle's bank (a bound slot's SH_MAP_BOUND_BANK, a
       bindless slot's own) becomes a bank read by address */
    int map_prog = table_prog && g_spirv_translate.pool_map && g_spirv_translate.cb_address;
    for (int i = 0; map_prog && i < texture_count; i++) {
        if (!shader_map_plain(&textures[i])) continue;
        const u32 bank = textures[i].bindless ? textures[i].bl_cbuf & 31u : SH_MAP_BOUND_BANK;
        if (bank >= 18 || bank >= g_spirv_translate.uniform_cbufs) map_prog = 0;
    }
    for (int i = 0; map_prog && i < texture_count; i++) {
        if (!shader_map_plain(&textures[i])) continue;
        const u32 bank = textures[i].bindless ? textures[i].bl_cbuf & 31u : SH_MAP_BOUND_BANK,
                  end = ((textures[i].cbuf_off * 4) | 15u) + 1;
        if (!cbuf_used[bank] || cbuf_max[bank]) /* 0: a bank read at any offset */
            if (end > cbuf_max[bank]) cbuf_max[bank] = end;
        cbuf_used[bank] = 1;
        if (!g_spirv_translate.cb_bda) cba_banks |= 1u << bank; /* else the stage's table reads it (cb_bda) */
        needs_i64 = 1;
    }
    /* vertex_fetch (docs/dev/gpu-draw-path.md step 8): a vertex program fetches the generic attributes it reads by
       device address, from the words of its record, as an SM86 program does (vertex_fetch.h), where the draw bound
       vertex buffers and set a vertex input state before. The attributes are private vec4s that the prologue fills
       (maxwell_fetch_prologue), which the reads of the Input variables read in their place */
    u32 fetch_mask = 0;
    if (g_spirv_translate.vertex_fetch && g_spirv_translate.draw_parameters && g_spirv_translate.cb_windows &&
        stage == ST_VS)
        for (u32 i = 0; i < 32; i++)
            if (inputs_used[i]) fetch_mask |= 1u << i;
    if (fetch_mask) needs_i64 = needs_glsl = 1;
    /* constant buffers by device address from the stages' tables (ShCaps.cb_bda): u64 addresses. A graphics stage's
       banks all come from its table then, and none from the per-draw block, which stays for the pool map and the
       runs (cb_address). After the banks that the pool map and the fetch use are marked */
    int cb_bda = 0;
    for (u32 i = 0; i < 18 && g_spirv_translate.cb_bda && stage != ST_CS; i++)
        if (cbuf_used[i]) cb_bda = 1;
    if (cb_bda) needs_i64 = 1;
    if (needs_i64) spv_emit_capability(&c->emit, SPV_CAPABILITY_INT64);
    if ((needs_instance || needs_draw_params || fetch_mask) && g_spirv_translate.draw_parameters && stage == ST_VS)
        spv_emit_draw_parameters_capability(&c->emit);
    if (needs_subgroup || converge) spv_emit_subgroup_capabilities(&c->emit);
    if (needs_quad) spv_emit_subgroup_quad_capability(&c->emit);
    c->quad = needs_quad;
    if (converge) spv_emit_subgroup_arithmetic_capability(&c->emit);
    if (needs_gather_extended) spv_emit_image_gather_extended_capability(&c->emit);
    if (needs_image_query) spv_emit_image_query_capability(&c->emit);
    /* the per-instruction flush to zero tests the absolute value, GLSL.std.450's FAbs, where the module keeps signed
       zeros (shader_float_ftz): without the import its OpExtInst named id 0, which NVIDIA's SPIR-V front end (615.78)
       crashed on, a shader of FADD and FMUL with nothing else from the set */
    if (fp32_flush && soft_ftz_on && can_preserve) needs_glsl = 1;
    if (si->tex_minmax_mask) needs_glsl = 1; /* a min/max sample's fractions and extremes (shader_minmax_sample) */
    if (needs_glsl) c->glsl = spv_emit_glsl450_import(&c->emit);
    u32 fn = spv_emit_id(&c->emit), label = spv_emit_id(&c->emit);
    u32 void_type = spv_emit_type_void(&c->emit);
    c->u32_type = spv_emit_type_u32(&c->emit);
    u32 i32_type = spv_emit_type_i32(&c->emit);
    c->f32_type = spv_emit_type_f32(&c->emit);
    if (needs_f16) c->f16_type = spv_emit_type_f16(&c->emit);
    if (needs_f64) c->f64_type = spv_emit_type_f64(&c->emit);
    if (soft_f64) c->f64_type = c->f32_type;
    u32 i64_type = needs_i64 ? spv_emit_type_int64(&c->emit, 1) : 0,
        u64_type = needs_i64 ? spv_emit_type_int64(&c->emit, 0) : 0;
    c->bool_type = spv_emit_type_bool(&c->emit);
    c->true_value = spv_emit_constant_bool(&c->emit, c->bool_type, 1);
    c->false_value = spv_emit_constant_bool(&c->emit, c->bool_type, 0);
    u32 vec4 = spv_emit_type_vec4(&c->emit, c->f32_type);
    u32 vec4_u32 = spv_emit_type_vec4(&c->emit, c->u32_type);
    u32 vec4_i32 = spv_emit_type_vec4(&c->emit, i32_type);
    u32 vec2 = spv_emit_type_vec2(&c->emit, c->f32_type);
    u32 vec2f16 = needs_f16 ? spv_emit_type_vec2(&c->emit, c->f16_type) : 0;
    u32 vec2_u32 = spv_emit_type_vec2(&c->emit, c->u32_type);
    u32 vec2_i32 = spv_emit_type_vec2(&c->emit, i32_type);
    u32 vec3 = spv_emit_type_vec3(&c->emit, c->f32_type);
    u32 vec3_u32 = spv_emit_type_vec3(&c->emit, c->u32_type);
    u32 vec3_i32 = spv_emit_type_vec3(&c->emit, i32_type);
    u32 fn_type = spv_emit_type_function_void(&c->emit, void_type);
    u32 reg_ptr = spv_emit_type_function_pointer(&c->emit, c->u32_type);
    c->zero = shader_u32(c, 0);
    u32 zero_f = spv_emit_constant_f32(&c->emit, c->f32_type, 0.0f);
    /* Maximum VS interface: point size, position, 32 outputs, 32 inputs, 18 buffers, 32 samplers, push constants. */
    u32 outputs[8], inputs[32] = {0}, input_vec_type[32] = {0}, input_component_type[32] = {0};
    u32 output_attrs[32] = {0}, position = 0, point_size = 0, layer_output = 0, layer_input = 0;
    u32 viewport_output = 0;
    /* transform feedback: each output word's buffer (0xFF none) and offset, the outputs written to a private vec4,
       and their component outputs (shader_xfb_store) */
    u8 xfb_buf[160], attr_private[32] = {0};
    u16 xfb_off[160] = {0};
    u32 xfb_components[32][4] = {{0}}, xfb_position[4] = {0};
    u32 stream_capture[4][128] = {{0}};
    int xfb_on = 0, xfb_stores = 0;
    u32 xfb_copy_at = 32; /* the location of the captured position's copy, 32 none */
    memset(xfb_buf, 0xFF, sizeof xfb_buf);
    u32 clip_output = 0, clip_count = 0, point_size_in = 0, clip_input = 0;
    u32 depth_output = 0, interfaces[1024], count = 0;
    /* the stages between: the levels and vectors of a patch, and the inputs of each vertex */
    u32 tess_outer = 0, tess_inner = 0, patch_vars[30] = {0}, position_in = 0, primitive_id = 0, primitive_id_out = 0,
        tess_coord = 0;
    u32 invocation_id = 0, patch_vertices = 0;
    int position_fix = position_used && last && stage != ST_FS && stage != ST_CS;
    c->window_xy = position_fix && (si->clip_enable & SNX_SH_WINDOW_XY);
    c->swizzle = position_fix && (si->clip_enable & SNX_SH_SWIZZLE) ? si->clip_enable : 0;
    /* BuiltIn Layer takes the Geometry capability (a geometry program has it; the device's geometryShader) or
       ShaderLayer (its shaderOutputLayer), which a vertex or tessellation program writing the layer needs. A fragment
       program reads it with either. Without one a write is dropped and a read is 0 */
    if (layer_output_used && stage != ST_GS && !g_spirv_translate.output_layer) layer_output_used = 0;
    if (layer_input_used && !g_spirv_translate.geometry && !g_spirv_translate.output_layer) layer_input_used = 0;
    if ((layer_output_used && stage != ST_GS) || (layer_input_used && !g_spirv_translate.geometry))
        spv_emit_layer_capability(&c->emit);
    else if (layer_input_used && stage != ST_GS)
        spv_emit_capability(&c->emit, SPV_CAPABILITY_GEOMETRY);
    if (clip_used || clip_in_used) spv_emit_clip_distance_capability(&c->emit);
    u32 coverage_output = 0, capture_output = 0;
    if (stage == ST_FS)
        for (u32 rt = 0; rt < 8; rt++)
            if ((target >> (rt * 4)) & 15) {
                u32 color_type =
                    (si->rt_int_mask & (1u << rt)) ? (si->rt_sint_mask & (1u << rt)) ? vec4_i32 : vec4_u32 : vec4;
                outputs[count] = advanced_blend ? spv_emit_private_variable(&c->emit, color_type)
                                                : spv_emit_output_vec4(&c->emit, color_type, rt);
                if (si->coverage_to_color == rt + 1) coverage_output = outputs[count];
                interfaces[count] = outputs[count];
                count++;
            }
    if (stage == ST_FS && (si->advanced_blend_mask & SH_CAPTURE_SOURCE)) {
        capture_output = spv_emit_output_vec4(&c->emit, vec4, si->capture_outputs ? si->capture_outputs : 1);
        interfaces[count++] = capture_output;
    }
    if (si->coverage_to_color && !coverage_output) {
        u32 rt = si->coverage_to_color - 1;
        coverage_output = spv_emit_output_vec4(&c->emit, si->rt_sint_mask & (1u << rt) ? vec4_i32 : vec4_u32, rt);
        interfaces[count++] = coverage_output;
    }
    if (stage == ST_FS && (sph[19] & 2u)) {
        depth_output = spv_emit_frag_depth_output(&c->emit, c->f32_type);
        interfaces[count++] = depth_output;
    }
    /* The guest's SampleMask output is the host's: a render target has the guest's samples (vk/msaa.c), bit i
       sample i, and a single-sampled one only bit 0. PIXLD.COVMASK likewise reports the host's coverage */
    u32 sample_mask_output = 0; /* SampleMask, an array of one word */
    if (stage == ST_FS && ((sph[19] & 1u) || (si->advanced_blend_mask & SH_ALPHA_COVERAGE))) {
        sample_mask_output =
            spv_emit_interface_variable(&c->emit, SPV_STORAGE_OUTPUT, c->u32_type, c->u32_type, 1, 20, 0, 0);
        interfaces[count++] = sample_mask_output;
    }
    if (stage != ST_FS && stage != ST_CS) {
        /* a tessellation control program's outputs are arrays of its output vertices */
        u32 per_vertex = stage == ST_TCS ? out_vertices : 0;
        if (stage == ST_VS || (g_spirv_translate.stage_point_size && (stage != ST_TCS || point_size_used))) {
            if (stage == ST_TCS || stage == ST_TES)
                spv_emit_capability(&c->emit, SPV_CAPABILITY_TESSELLATION_POINT_SIZE);
            if (stage == ST_GS) spv_emit_capability(&c->emit, SPV_CAPABILITY_GEOMETRY_POINT_SIZE);
            point_size = per_vertex ? spv_emit_interface_variable(&c->emit, SPV_STORAGE_OUTPUT, c->f32_type,
                                                                  c->u32_type, per_vertex, 1, 0, 0)
                                    : spv_emit_point_size_output(&c->emit, c->f32_type);
            interfaces[count++] = point_size;
        }
        if (viewport_used) {
            spv_emit_capability(&c->emit, stage == ST_GS ? 57 : 70); /* MultiViewport, ShaderViewportIndex */
            viewport_output =
                spv_emit_interface_variable(&c->emit, SPV_STORAGE_OUTPUT, i32_type, c->u32_type, 0, 10, 0, 0);
            interfaces[count++] = viewport_output;
        }
        if (layer_output_used) {
            layer_output = spv_emit_layer_output(&c->emit, i32_type);
            interfaces[count++] = layer_output;
        }
        if (clip_used) {
            /* Adjacent stages can use different clip indices. A fixed array type keeps their builtin interfaces
               compatible, and the output initialization below disables each unwritten plane with zero. */
            clip_count = 8;
            if (per_vertex) {
                u32 array = spv_emit_type_array(&c->emit, c->f32_type, clip_count);
                clip_output =
                    spv_emit_interface_variable(&c->emit, SPV_STORAGE_OUTPUT, array, c->u32_type, per_vertex, 3, 0, 0);
            } else
                clip_output = spv_emit_clip_distance_output(&c->emit, c->f32_type, c->u32_type, clip_count);
            interfaces[count++] = clip_output;
        }
        /* transform feedback, in the last stage before rasterization: the buffer and offset of each output word the
           key captures (a word captured twice goes to its first place) */
        if (!per_vertex && !(si->clip_enable & SNX_SH_NOT_LAST))
            for (u32 b = 0; b < 4; b++)
                for (u32 w = 0; w < si->xfb.count[b] && w < 128; w++) {
                    if (si->xfb.stream[b]) continue;
                    u32 word = si->xfb.layout[b][w];
                    if (shader_legacy_group(word * 4) >= 0)
                        word = shader_legacy_address(word * 4) / 4; /* where it moved */
                    if (word >= 160 || xfb_buf[word] != 0xFF) continue;
                    xfb_buf[word] = (u8)b;
                    xfb_off[word] = (u16)(w * 4);
                    xfb_on = 1;
                }
        /* without the extension the vertex program stores the capture (xfb_write) */
        if (xfb_on && g_spirv_translate.xfb_stores) {
            xfb_stores = stage == ST_VS && ngbuf <= SNX_XFB_GBUF_MAX;
            xfb_on = xfb_stores;
        }
        if (position_used) {
            position = per_vertex ? spv_emit_interface_variable(&c->emit, SPV_STORAGE_OUTPUT, vec4, c->u32_type,
                                                                per_vertex, 0, 0, 0)
                                  : spv_emit_position_output(&c->emit, vec4);
            interfaces[count++] = position;
            /* the captured position is a copy, a component a variable at an output location the program leaves
               free, past those the other streams' captured words take (stream_capture), made before the position is
               fixed for the rasterizer (shader_xfb_store): the built-in holds the fixed one, and is captured only
               whole. With no location free, or in a passthrough program, which copies nothing, the built-in is
               captured where its four words go in order to one buffer */
            u32 copy_at = 0;
            for (u32 stream = 1; stream < 4; stream++) {
                u32 words = 0;
                for (u32 b = 0; b < 4; b++)
                    if (si->xfb.stream[b] == stream) words += si->xfb.count[b] < 128 ? si->xfb.count[b] : 128;
                if ((words + 3) / 4 > copy_at) copy_at = (words + 3) / 4;
            }
            while (copy_at < 32 && outputs_used[copy_at]) copy_at++;
            if (!xfb_stores && !passthrough && copy_at < 32) {
                xfb_copy_at = copy_at;
                for (u32 k = 0; k < 4; k++) {
                    if (xfb_buf[28 + k] == 0xFF) continue;
                    xfb_position[k] = spv_emit_output_component(&c->emit, c->f32_type, copy_at, k);
                    interfaces[count++] = xfb_position[k];
                    spv_emit_xfb_capture(&c->emit, xfb_position[k], xfb_buf[28 + k], si->xfb.stride[xfb_buf[28 + k]],
                                         xfb_off[28 + k]);
                }
            } else if (!xfb_stores && xfb_buf[28] != 0xFF && xfb_buf[29] == xfb_buf[28] && xfb_buf[30] == xfb_buf[28] &&
                       xfb_buf[31] == xfb_buf[28] && xfb_off[29] == xfb_off[28] + 4 && xfb_off[30] == xfb_off[28] + 8 &&
                       xfb_off[31] == xfb_off[28] + 12)
                spv_emit_xfb_capture(&c->emit, position, xfb_buf[28], si->xfb.stride[xfb_buf[28]], xfb_off[28]);
        }
        for (u32 i = 0; i < 32; i++)
            if (outputs_used[i]) {
                u32 k;
                int captured = 0;
                for (k = 0; k < 4; k++) captured |= xfb_buf[32 + 4 * i + k] != 0xFF;
                if (captured && !xfb_stores) {
                    /* a captured output is written to a private vec4 and copied out a component a variable
                       (shader_xfb_store), so that each captured component has an offset of its own: the next stage's vec4
                       input takes the four at its location */
                    output_attrs[i] = spv_emit_private_variable(&c->emit, vec4);
                    interfaces[count++] = output_attrs[i];
                    attr_private[i] = 1;
                    for (k = 0; k < 4; k++) {
                        u32 word = 32 + 4 * i + k;
                        xfb_components[i][k] = spv_emit_output_component(&c->emit, c->f32_type, i, k);
                        interfaces[count++] = xfb_components[i][k];
                        if (xfb_buf[word] != 0xFF)
                            spv_emit_xfb_capture(&c->emit, xfb_components[i][k], xfb_buf[word],
                                                 si->xfb.stride[xfb_buf[word]], xfb_off[word]);
                    }
                    continue;
                }
                output_attrs[i] = per_vertex
                                      ? spv_emit_interface_variable(&c->emit, SPV_STORAGE_OUTPUT, vec4, c->u32_type,
                                                                    per_vertex, SPV_NOT_BUILTIN, i, 0)
                                      : spv_emit_output_vec4(&c->emit, vec4, i);
                interfaces[count++] = output_attrs[i];
            }
        if (position_slot && position_fix) {
            c->position_copy = spv_emit_output_vec4(&c->emit, vec4, position_slot - 1);
            interfaces[count++] = c->position_copy;
        } else
            position_slot = 0;
        u32 stream_slots[4] = {0};
        for (u32 b = 0; b < 4; b++) {
            u32 stream = si->xfb.stream[b];
            if (!stream) continue;
            for (u32 w = 0; w < si->xfb.count[b] && w < 128; w++) {
                u32 word = si->xfb.layout[b][w];
                if (shader_legacy_group(word * 4) >= 0) word = shader_legacy_address(word * 4) / 4;
                if (word >= 160 || word < 25 || (word >= 32 && !output_attrs[(word - 32) / 4])) continue;
                /* Capture-only outputs can duplicate the same source component into several buffers. Distinct
                   locations prevent overlapping interface declarations for equal attributes on one stream. */
                u32 slot = stream_slots[stream]++;
                u32 variable = spv_emit_output_component(&c->emit, c->f32_type, slot / 4, slot & 3);
                stream_capture[b][w] = variable;
                spv_emit_decorate(&c->emit, variable, SPV_DECORATION_STREAM, &stream, 1);
                spv_emit_xfb_capture(&c->emit, variable, b, si->xfb.stride[b], w * 4);
                interfaces[count++] = variable;
                xfb_on = 1;
            }
        }
    }
    if (stage == ST_TCS || stage == ST_TES) {
        /* a patch's levels and vectors: the control program's outputs, the evaluation program's inputs */
        u32 storage = stage == ST_TCS ? 3 : 1, i;
        if (levels_used & 1) {
            tess_outer = spv_emit_interface_variable(&c->emit, storage, c->f32_type, c->u32_type, 4, 11, 0, 1);
            interfaces[count++] = tess_outer;
        }
        if (levels_used & 2) {
            tess_inner = spv_emit_interface_variable(&c->emit, storage, c->f32_type, c->u32_type, 2, 12, 0, 1);
            interfaces[count++] = tess_inner;
        }
        for (i = 0; i < 30; i++)
            if (patch_used[i]) {
                patch_vars[i] =
                    spv_emit_interface_variable(&c->emit, storage, vec4, c->u32_type, 0, SPV_NOT_BUILTIN, i, 1);
                interfaces[count++] = patch_vars[i];
            }
        patch_vertices =
            spv_emit_interface_variable(&c->emit, SPV_STORAGE_INPUT, c->u32_type, c->u32_type, 0, 14, 0, 0);
        interfaces[count++] = patch_vertices;
    }
    /* PIXLD's sample (SampleId, which shades each sample, with SampleRateShading) and coverage (SampleMask in) */
    u32 sample_id = 0, coverage = 0;
    if (needs_sample_id) {
        spv_emit_capability(&c->emit, SPV_CAPABILITY_SAMPLE_RATE_SHADING);
        sample_id = spv_emit_builtin_input_u32(&c->emit, c->u32_type, SPV_BUILT_IN_SAMPLE_ID);
        interfaces[count++] = sample_id;
    }
    if (needs_coverage) {
        coverage = spv_emit_interface_variable(&c->emit, SPV_STORAGE_INPUT, c->u32_type, c->u32_type, 1, 20, 0, 0);
        spv_emit_flat(&c->emit, coverage); /* an integer fragment input */
        interfaces[count++] = coverage;
    }
    /* Fragment PrimitiveId can declare Geometry or Tessellation. Without either feature the read is zero. */
    if (stage == ST_FS && primitive_id_used && (g_spirv_translate.geometry || g_spirv_translate.tessellation)) {
        if (!g_spirv_translate.geometry || !layer_input_used)
            spv_emit_capability(&c->emit, g_spirv_translate.geometry ? 2 : 3);
        primitive_id = spv_emit_interface_variable(&c->emit, SPV_STORAGE_INPUT, c->u32_type, c->u32_type, 0, 7, 0, 0);
        spv_emit_flat(&c->emit, primitive_id);
        interfaces[count++] = primitive_id;
    }
    if (between) {
        if (point_in_used) {
            spv_emit_capability(&c->emit, stage == ST_GS ? 24 : 23);
            point_size_in = spv_emit_interface_variable(&c->emit, SPV_STORAGE_INPUT, c->f32_type, c->u32_type,
                                                        in_vertices, 1, 0, 0);
            interfaces[count++] = point_size_in;
        }
        if (clip_in_used) {
            u32 array = spv_emit_type_array(&c->emit, c->f32_type, 8);
            clip_input =
                spv_emit_interface_variable(&c->emit, SPV_STORAGE_INPUT, array, c->u32_type, in_vertices, 3, 0, 0);
            interfaces[count++] = clip_input;
        }
        if (position_in_used) {
            position_in =
                spv_emit_interface_variable(&c->emit, SPV_STORAGE_INPUT, vec4, c->u32_type, in_vertices, 0, 0, 0);
            interfaces[count++] = position_in;
        }
        if (primitive_id_used || stage == ST_GS) {
            primitive_id =
                spv_emit_interface_variable(&c->emit, SPV_STORAGE_INPUT, c->u32_type, c->u32_type, 0, 7, 0, 0);
            interfaces[count++] = primitive_id;
        }
        if (stage == ST_GS) {
            /* Vulkan requires a geometry shader to write PrimitiveId for a later fragment shader to read it. */
            primitive_id_out =
                spv_emit_interface_variable(&c->emit, SPV_STORAGE_OUTPUT, c->u32_type, c->u32_type, 0, 7, 0, 0);
            interfaces[count++] = primitive_id_out;
        }
        if (tess_coord_used) {
            tess_coord = spv_emit_interface_variable(&c->emit, SPV_STORAGE_INPUT, vec3, c->u32_type, 0, 13, 0, 0);
            interfaces[count++] = tess_coord;
        }
        if (invocation_used) {
            invocation_id =
                spv_emit_interface_variable(&c->emit, SPV_STORAGE_INPUT, c->u32_type, c->u32_type, 0, 8, 0, 0);
            interfaces[count++] = invocation_id;
        }
    }
    for (u32 i = 0; i < 32; i++) {
        if (!inputs_used[i]) continue;
        if (stage == ST_FS && (si->in_unfed_mask >> i & 1)) continue; /* read as 0, 0, 0, 1 (ShaderInfo) */
        u32 interpolation = 0;
        if (stage == ST_FS) {
            u32 mode_byte = (sph[6 + i / 4] >> (i % 4 * 8)) & 0xFF; /* the header's byte 0x18 + i */
            u32 k = 0;
            while (k < 3 && !((mode_byte >> (k * 2)) & 3)) k++;
            u32 mode = (mode_byte >> (k * 2)) & 3;
            interpolation = mode == 1 ? 1 : mode == 3 ? 2 : 0;
        }
        u32 component_type = c->f32_type;
        u32 vector_type = vec4;
        if (stage == ST_VS && (si->attr_int_mask & (1u << i))) {
            int signed_input = (si->attr_sint_mask & (1u << i)) != 0;
            component_type = signed_input ? i32_type : c->u32_type;
            vector_type = signed_input ? vec4_i32 : vec4_u32;
        }
        input_vec_type[i] = vector_type;
        input_component_type[i] = component_type;
        int arrays = between || ((pv_mask >> i & 1) && !pv_flat);
        if ((pv_mask >> i & 1) && pv_flat) interpolation = 1; /* the first vertex's value, flat */
        inputs[i] = fetch_mask ? spv_emit_private_variable(&c->emit, vector_type)
                    : arrays   ? spv_emit_interface_variable(&c->emit, SPV_STORAGE_INPUT, vector_type, c->u32_type,
                                                             between ? in_vertices : 3, SPV_NOT_BUILTIN, i, 0)
                               : spv_emit_input_vec4(&c->emit, vector_type, i, interpolation);
        if (arrays && !between) spv_emit_decorate(&c->emit, inputs[i], SPV_DECORATION_PER_VERTEX_KHR, NULL, 0);
        interfaces[count++] = inputs[i];
    }
    u32 pv_position[3] = {0, 0, 0}, pv_copy[32][2] = {{0}};
    if (pv_mask && !pv_flat) {
        spv_emit_extension(&c->emit, "SPV_KHR_fragment_shader_barycentric");
        spv_emit_capability(&c->emit, SPV_CAPABILITY_FRAGMENT_BARYCENTRIC_KHR);
        pv_position[0] =
            spv_emit_interface_variable(&c->emit, SPV_STORAGE_INPUT, vec4, c->u32_type, 3, SPV_NOT_BUILTIN, pv_slot, 0);
        spv_emit_decorate(&c->emit, pv_position[0], SPV_DECORATION_PER_VERTEX_KHR, NULL, 0);
        interfaces[count++] = pv_position[1] = pv_position[2] = pv_position[0];
    } else if (pv_mask) {
        for (u32 k = 0; k < 3; k++)
            interfaces[count++] = pv_position[k] = spv_emit_input_vec4(&c->emit, vec4, pv_slot + k, 1);
        for (u32 i = 0; i < 32; i++)
            for (u32 k = 0; k < 2 && (pv_mask >> i & 1); k++)
                interfaces[count++] = pv_copy[i][k] =
                    spv_emit_input_vec4(&c->emit, vec4, shader_varying_copy(pv_mask, pv_slot, i, k), 1);
    }
    u32 fragcoord = 0;
    if (layer_input_used) {
        layer_input = spv_emit_builtin_input_u32(&c->emit, i32_type, SPV_BUILT_IN_LAYER);
        interfaces[count++] = layer_input;
    }
    u32 frontface = 0;
    if (needs_frontface) {
        frontface = spv_emit_builtin_input_u32(&c->emit, c->bool_type, SPV_BUILT_IN_FRONT_FACING);
        interfaces[count++] = frontface;
    }
    /* a[0x2e0] and a[0x2e4] are the point sprite's S and T */
    u32 point_coord = 0;
    if (needs_point_coord) {
        point_coord = spv_emit_interface_variable(&c->emit, SPV_STORAGE_INPUT, vec2, c->u32_type, 0, 16, 0, 0);
        interfaces[count++] = point_coord;
    }
    u32 instance_index = 0, vertex_index = 0, base_instance = 0;
    u32 local_input = 0, group_input = 0;
    if (needs_local_id) {
        local_input = spv_emit_builtin_input_vec3(&c->emit, vec3_u32, SPV_BUILT_IN_LOCAL_INVOCATION_ID);
        interfaces[count++] = local_input;
    }
    /* shared memory in a buffer: a block's part is at its place in the grid (shader_shared_pointer) */
    int shared_spill = needs_shared && si->shared_spill;
    if (needs_group_id || shared_spill) {
        group_input = spv_emit_builtin_input_vec3(&c->emit, vec3_u32, SPV_BUILT_IN_WORKGROUP_ID);
        interfaces[count++] = group_input;
    }
    if (needs_subgroup) {
        c->subgroup_lane_input =
            spv_emit_builtin_input_u32(&c->emit, c->u32_type, SPV_BUILT_IN_SUBGROUP_LOCAL_INVOCATION_ID);
        if (stage == ST_FS) spv_emit_flat(&c->emit, c->subgroup_lane_input);
        interfaces[count++] = c->subgroup_lane_input;
    }
    if (needs_instance || xfb_stores || fetch_mask) { /* the stores' vertex places (xfb_write), the fetch's elements */
        instance_index = spv_emit_builtin_input_u32(&c->emit, c->u32_type, SPV_BUILT_IN_INSTANCE_INDEX);
        vertex_index = spv_emit_builtin_input_u32(&c->emit, c->u32_type, SPV_BUILT_IN_VERTEX_INDEX);
        interfaces[count++] = instance_index;
        interfaces[count++] = vertex_index;
        if ((needs_instance || fetch_mask) && g_spirv_translate.draw_parameters && stage == ST_VS) {
            base_instance = spv_emit_builtin_input_u32(&c->emit, c->u32_type, SPV_BUILT_IN_BASE_INSTANCE);
            interfaces[count++] = base_instance;
        }
    }
    u32 base_vertex = 0;
    if (needs_draw_params && g_spirv_translate.draw_parameters && stage == ST_VS) {
        if (!base_instance) {
            base_instance = spv_emit_builtin_input_u32(&c->emit, c->u32_type, SPV_BUILT_IN_BASE_INSTANCE);
            interfaces[count++] = base_instance;
        }
        base_vertex = spv_emit_builtin_input_u32(&c->emit, c->u32_type, SPV_BUILT_IN_BASE_VERTEX);
        interfaces[count++] = base_vertex;
    }
    if (needs_fragcoord) {
        fragcoord = spv_emit_fragcoord_input(&c->emit, vec4);
        interfaces[count++] = fragcoord;
    }
    u32 capture_tiles = 0, capture_helper = 0;
    if (stage == ST_FS && (si->advanced_blend_mask & SH_CAPTURE_TILED)) {
        capture_tiles = shader_capture_tiles_declare(&c->emit, c->u32_type, shader_vk_set(ST_FS), SNX_VKB_CAPTURE);
        capture_helper = spv_emit_builtin_input_u32(&c->emit, c->bool_type, SPV_BUILT_IN_HELPER_INVOCATION);
        interfaces[count++] = capture_tiles;
        interfaces[count++] = capture_helper;
    }
    u32 depth_buffer = 0;
    if (si->late_depth) {
        depth_buffer = shader_depth_stencil_declare(&c->emit, c->u32_type, shader_vk_set(ST_FS), SNX_VKB_CAPTURE);
        interfaces[count++] = depth_buffer;
    }
    u32 predraw_stamp = 0, predraw_stamp_type = 0, predraw_side[SH_PREDRAW_MAX] = {0}, predraw_side_type = 0;
    if (predraw) {
        u32 set = shader_vk_set(ST_FS), binding = SNX_VKB_IMG + (u32)image_info.nimg;
        predraw_stamp = spv_emit_storage_image(&c->emit, c->u32_type, set, binding, SPV_DIM_2D, 0, 33 /* R32ui */,
                                               &predraw_stamp_type);
        spv_emit_decorate(&c->emit, predraw_stamp, SPV_DECORATION_COHERENT, NULL, 0);
        interfaces[count++] = predraw_stamp;
        for (u32 k = 0; k < snx_popcount64(predraw); k++) {
            predraw_side[k] = spv_emit_storage_image(&c->emit, c->u32_type, set, binding + 1 + k, SPV_DIM_2D, 0,
                                                     30 /* Rgba32ui */, &predraw_side_type);
            spv_emit_decorate(&c->emit, predraw_side[k], SPV_DECORATION_COHERENT, NULL, 0);
            interfaces[count++] = predraw_side[k];
        }
    }
    u32 blend_image = 0, blend_image_type = 0;
    if (advanced_blend) {
        int array = !!(si->advanced_blend_mask & SH_BLEND_ARRAY);
        if (si->advanced_blend_mask & SH_BLEND_MULTISAMPLE) {
            spv_emit_capability(&c->emit, SPV_CAPABILITY_STORAGE_IMAGE_MULTISAMPLE);
            if (array) spv_emit_capability(&c->emit, SPV_CAPABILITY_IMAGE_MS_ARRAY);
            spv_emit_capability(&c->emit, SPV_CAPABILITY_STORAGE_IMAGE_WRITE_WITHOUT_FORMAT);
            blend_image_type =
                spv_emit_type_image(&c->emit, c->f32_type, SPV_DIM_2D, 0, array, 1, 2, SPV_IMAGE_FORMAT_UNKNOWN);
            blend_image = spv_emit_variable(&c->emit, SPV_STORAGE_UNIFORM_CONSTANT, blend_image_type);
            u32 set = shader_vk_set(ST_FS), binding = SNX_VKB_BLEND + (u32)image_info.nimg;
            spv_emit_decorate(&c->emit, blend_image, SPV_DECORATION_DESCRIPTOR_SET, &set, 1);
            spv_emit_decorate(&c->emit, blend_image, SPV_DECORATION_BINDING, &binding, 1);
        } else
            blend_image = spv_emit_storage_image(&c->emit, c->f32_type, shader_vk_set(ST_FS), SNX_VKB_BLEND + (u32)image_info.nimg,
                                                 SPV_DIM_2D, array, 0, &blend_image_type);
        spv_emit_decorate(&c->emit, blend_image, SPV_DECORATION_COHERENT, NULL, 0);
        interfaces[count++] = blend_image;
    }
    if (needs_scale || needs_texel_scale) {
        c->scale_buffer =
            spv_emit_uniform_vec4_array(&c->emit, vec4, c->f32_type, c->u32_type, 1, SNX_VKB_RS, 1, &c->scale_pointer);
        interfaces[count++] = c->scale_buffer;
    }
    for (u32 i = 0; i < 18 && !cb_bda; i++) {
        if (!cbuf_used[i] || (cba_banks >> i & 1)) continue;
        c->cbuf[i] = (i < g_spirv_translate.uniform_cbufs ? spv_emit_uniform_vec4_array : spv_emit_readonly_vec4_array)(
            &c->emit, vec4_u32, c->u32_type, c->u32_type, shader_vk_set(stage), i, 4096, &c->cbuf_pointer[i]);
        interfaces[count++] = c->cbuf[i];
    }
    if (indexed_shadow) {
        c->tex_func_buffer =
            spv_emit_uniform_vec4_array(&c->emit, vec4_u32, c->u32_type, c->u32_type, shader_vk_tex_set(stage),
                                        SNX_VKB_TEXFUNCS, SNX_TEX_ARRAY / 4, &c->tex_func_pointer);
        interfaces[count++] = c->tex_func_buffer;
    }
    if (indexed_count) {
        c->tex_map_buffer =
            spv_emit_uniform_vec4_array(&c->emit, vec4_u32, c->u32_type, c->u32_type, shader_vk_tex_set(stage),
                                        SNX_VKB_TEXMAP, (u32)indexed_count * SNX_TEX_ARRAY / 4, &c->tex_map_pointer);
        interfaces[count++] = c->tex_map_buffer;
    }
    u32 texture_scalar[SH_MAXTEX], texture_vec4[SH_MAXTEX];
    u32 table_kind_key[32], table_kind_var[32], table_kind_sampled[32]; /* 4 types, array, shadow and ms: 32 kinds */
    int table_kinds = 0;
    if (table_prog) {
        c->tbl_samplers =
            spv_emit_sampler_table(&c->emit, c->u32_type, g_spirv_translate.table_set, 1, SNX_TABLE_SAMPLERS);
        interfaces[count++] = c->tbl_samplers;
        c->tbl_words = spv_emit_uniform_vec4_array(&c->emit, vec4_u32, c->u32_type, c->u32_type, shader_vk_set(stage),
                                                   SNX_VKB_TEXWORDS, 4096, &c->tbl_words_ptr);
        interfaces[count++] = c->tbl_words;
        c->cba_fs = stage == ST_FS; /* the words' offset is y of SH_PUSH_TEX_WORDS */
        si->tex_table = 1;
        if (map_prog) {
            si->tex_table |= SH_TEX_TABLE_MAP;
            c->tbl_map = 1;
        }
    }
    if (fetch_mask) { /* the record is in the draw's words, and the texture words come after its attributes */
        if (!c->tbl_words) {
            c->tbl_words = spv_emit_uniform_vec4_array(&c->emit, vec4_u32, c->u32_type, c->u32_type,
                                                       shader_vk_set(stage), SNX_VKB_TEXWORDS, 4096, &c->tbl_words_ptr);
            interfaces[count++] = c->tbl_words;
        }
        c->tbl_word0 = SH_RECORD_FETCH_TEX(snx_popcount64(fetch_mask));
    }
    for (int i = 0; i < texture_count; i++) {
        u32 scalar = (textures[i].flags & 1)            ? c->u32_type
                     : (si->tex_int_mask & (1ull << i)) ? (si->tex_sint_mask & (1ull << i)) ? i32_type : c->u32_type
                                                        : c->f32_type;
        texture_scalar[i] = scalar;
        texture_vec4[i] = scalar == i32_type ? vec4_i32 : scalar == c->u32_type ? vec4_u32 : vec4;
        if (textures[i].flags & SNX_TEX_INDEXED) {
            c->tex_table[i] = (u8)indexed_table[i];
            int same = 0;
            while (same < i && !((textures[same].flags & SNX_TEX_INDEXED) &&
                                 shader_same_indexed_kind(textures, si->tex_int_mask, si->tex_sint_mask, same, i)))
                same++;
            if (same == i) { /* the first slot of its kind declares the kind's arrays */
                c->tex_array[i] = spv_emit_sampler_image_array_ex(
                    &c->emit, scalar, c->u32_type, shader_vk_tex_set(stage), SNX_VKB_TEXARRAY,
                    textures[i].type == 0 ? 1 : textures[i].type, textures[i].array, 0, !!(textures[i].flags & 2),
                    g_spirv_translate.tex_array, &c->sampled_type[i]);
                interfaces[count++] = c->tex_array[i];
                if (textures[i].shadow) {
                    c->tex_depth[i] = spv_emit_sampler_image_array(
                        &c->emit, c->f32_type, c->u32_type, shader_vk_tex_set(stage), SNX_VKB_TEXDEPTH,
                        textures[i].type == 0 ? 1 : textures[i].type, textures[i].array, 1, g_spirv_translate.tex_array,
                        &c->tex_depth_type[i]);
                    interfaces[count++] = c->tex_depth[i];
                }
            } else {
                c->tex_array[i] = c->tex_array[same];
                c->tex_depth[i] = c->tex_depth[same];
                c->tex_depth_type[i] = c->tex_depth_type[same];
                c->sampled_type[i] = c->sampled_type[same];
            }
            c->sampler[i] = c->tex_array[i];
            continue;
        }
        if (table_prog) { /* the image table of its kind, which an instruction that samples it indexes */
            const u32 type = textures[i].type == 0 ? 1 : textures[i].type,
                      shadow = textures[i].shadow && shader_dc_color_func(si, i) < 0, ms = !!(textures[i].flags & 2),
                      key = type | (u32)textures[i].array << 4 | shadow << 5 | ms << 6;
            int k = 0;
            while (k < table_kinds && table_kind_key[k] != key) k++;
            if (k == table_kinds) {
                table_kind_key[k] = key;
                table_kind_var[k] = spv_emit_image_table(
                    &c->emit, c->f32_type, c->u32_type, g_spirv_translate.table_set, 0, type, textures[i].array,
                    (int)shadow, (int)ms, SNX_TABLE_IMAGES, &table_kind_sampled[k]);
                interfaces[count++] = table_kind_var[k];
                table_kinds++;
            }
            c->tbl_images[i] = table_kind_var[k];
            c->sampled_type[i] = table_kind_sampled[k];
            c->sampler[i] = 0; /* made at each instruction that samples it (shader_direct_table_element) */
            continue;
        }
        c->sampler[i] = spv_emit_sampler_image(&c->emit, scalar, shader_vk_tex_set(stage), SNX_VKB_TEX + (u32)i,
                                               textures[i].type == 0 ? 1 : textures[i].type, textures[i].array,
                                               textures[i].shadow && shader_dc_color_func(si, i) < 0,
                                               !!(textures[i].flags & 2), &c->sampled_type[i]);
        interfaces[count++] = c->sampler[i];
    }
    /* Formatted stores follow the bound view's format. Only loads and atomics
       require R32ui; declaring stores R32ui loses the other components. */
    for (int i = 0; i < image_info.nimg; i++) {
        int integer = image_info.img[i].kind != 0, buffer = image_info.img[i].type == 1;
        c->image[i] = spv_emit_storage_image(&c->emit,
                                             image_info.img[i].kind == 3 ? i32_type
                                             : integer                   ? c->u32_type
                                                                         : c->f32_type,
                                             shader_vk_set(stage), (buffer ? SNX_VKB_IMGBUF : SNX_VKB_IMG) + (u32)i,
                                             buffer                        ? 5
                                             : image_info.img[i].type == 5 ? 2
                                                                           : 1,
                                             image_info.img[i].type == 4, image_info.img[i].kind == 1 ? 33 : 0,
                                             &c->image_type[i]);
        interfaces[count++] = c->image[i];
    }
    u32 gbuf_struct = 0;
    if (ngbuf || xfb_stores) {
        u32 array = spv_emit_type_runtime_array(&c->emit, c->u32_type, 4);
        gbuf_struct = spv_emit_type_struct_one(&c->emit, array);
        c->gbuf_pointer = spv_emit_type_storage_pointer(&c->emit, c->u32_type);
    }
    if (ngbuf) {
        /* two or more global buffers may be the same memory: an aliasing draw binds each where it is in guest memory
           (buffer.c's alias_in_place), and the atlas binds them all to one buffer. A store through one and a load
           through another must meet, so none is assumed apart from the others (SPIR-V's Aliased). One buffer alone
           aliases nothing */
        for (int i = 0; i < ngbuf; i++) {
            c->gbuf[i] = spv_emit_storage_buffer(&c->emit, gbuf_struct, shader_vk_set(stage), SNX_VKB_SSBO + (u32)i);
            if (ngbuf >= 2) spv_emit_decorate(&c->emit, c->gbuf[i], SPV_DECORATION_ALIASED, NULL, 0);
            interfaces[count++] = c->gbuf[i];
        }
        if (stage != ST_CS) {
            c->smap = spv_emit_storage_buffer(&c->emit, gbuf_struct, shader_vk_set(stage), SNX_VKB_SMAP);
            interfaces[count++] = c->smap;
        }
        if (nmarks) { /* SNX_VKB_WPAGES is SNX_VKB_SMAP, which a compute program has no other use for */
            c->wlog = shader_wlog_buffer(&c->emit, c->u32_type, shader_vk_set(stage));
            interfaces[count++] = c->wlog;
            memcpy(c->wlog_mark, wlog_mark, sizeof wlog_mark);
        }
    }
    /* what the program's transform feedback writes (shader_xfb_store): with stores, the buffers it stores into */
    XfbOut xo = {.stores = xfb_stores,
                 .key = &si->xfb,
                 .vec4 = vec4,
                 .position = position,
                 .output_attrs = output_attrs,
                 .attr_private = attr_private,
                 .components = xfb_components,
                 .position_copy = xfb_position,
                 .pointer = c->gbuf_pointer,
                 .vertex_index = vertex_index,
                 .instance_index = instance_index,
                 .outputs_used = outputs_used,
                 .position_used = position_used};
    if (xfb_stores) {
        xo.params = spv_emit_storage_buffer(&c->emit, gbuf_struct, shader_vk_set(stage), SNX_VKB_XFB_PARAMS);
        interfaces[count++] = xo.params;
        for (u32 b = 0; b < 4; b++)
            if (si->xfb.count[b] && si->xfb.stride[b] >= 4 && !(si->xfb.stride[b] & 3)) {
                xo.buffer[b] = spv_emit_storage_buffer(&c->emit, gbuf_struct, shader_vk_set(stage), SNX_VKB_XFB + b);
                interfaces[count++] = xo.buffer[b];
            }
    }
    u32 shared_array = 0, shared_element_pointer = 0, shared_words = 0, shared_groups = 0;
    if (needs_shared) {
        shared_words = ((u32)si->shared_size + 3) / 4;
        if (shared_spill) { /* global buffer slot SH_SHARED_SPILL, the grid's size to place a block's part */
            if (!gbuf_struct) {
                gbuf_struct = spv_emit_type_struct_one(&c->emit, spv_emit_type_runtime_array(&c->emit, c->u32_type, 4));
                c->gbuf_pointer = spv_emit_type_storage_pointer(&c->emit, c->u32_type);
            }
            shared_element_pointer = c->gbuf_pointer;
            shared_array =
                spv_emit_storage_buffer(&c->emit, gbuf_struct, shader_vk_set(stage), SNX_VKB_SSBO + SH_SHARED_SPILL);
            spv_emit_decorate(&c->emit, shared_array, SPV_DECORATION_COHERENT, NULL, 0);
            shared_groups = spv_emit_builtin_input_vec3(&c->emit, vec3_u32, SPV_BUILT_IN_NUM_WORKGROUPS);
            interfaces[count++] = shared_groups;
            /* UniformMemory: its barriers and atomics order the buffer */
            c->emit.shared_semantics = SPV_MEMORY_SEMANTICS_UNIFORM_MEMORY;
        } else {
            u32 array_type = spv_emit_type_array_u32(&c->emit, c->u32_type, shared_words);
            u32 pointer_type = spv_emit_type_workgroup_pointer(&c->emit, array_type);
            shared_element_pointer = spv_emit_type_workgroup_pointer(&c->emit, c->u32_type);
            shared_array = spv_emit_workgroup_variable(&c->emit, pointer_type);
        }
        interfaces[count++] = shared_array;
    }
    u32 push = 0, push_pointer = 0;
    /* A vertex or fragment program's uniform constant buffers read through windows of the renderer's staging ring
       (cb_windows): three uvec4 after the block's own members hold each bank's offset into its window
       (SH_PUSH_CB_WINDOW), which every read of those banks adds (emit_memory.c) */
    int cb_window = 0;
    if (g_spirv_translate.cb_windows && !cb_bda && (stage == ST_VS || stage == ST_FS))
        for (u32 i = 0; i < 18 && i < g_spirv_translate.uniform_cbufs; i++)
            if (cbuf_used[i] && !(cba_banks >> i & 1)) cb_window = 1;
    /* draw_index (docs/dev/gpu-draw-path.md step 5): a vertex or fragment program finds its block by DrawIndex
       (shader_block_at), and reads each word of its push but the block's place from the block's copy of them
       (shader_push_read), so a run of draws shares one push. Not one that uses the generic that carries the place,
       nor a vertex program that captures (its copies take free generics). A pre-draw capture can be one: its
       prologue reads the draw's stamp through shader_push_read */
    const u32 dl = SH_DRAW_INDEX_LOCATION;
    int xfb_any = 0;
    for (u32 b = 0; b < 4; b++) xfb_any |= si->xfb.count[b] != 0;
    const int dx = g_spirv_translate.draw_index && g_spirv_translate.cb_address &&
                   ((stage == ST_VS && !outputs_used[dl] && !xfb_any) ||
                    (stage == ST_FS && !inputs_used[dl] && !pv_mask));
    if (cba_banks || dx || map_prog) {
        c->cba_banks = cba_banks;
        c->cba_u64 = u64_type;
        c->cba_fs = stage == ST_FS;
        c->cba_draw = spv_emit_readonly_vec4_array(&c->emit, vec4_u32, c->u32_type, c->u32_type, shader_vk_set(stage),
                                                   SNX_VKB_DRAW, SNX_DRAW_WINDOW / 16, &c->cba_draw_ptr);
        interfaces[count++] = c->cba_draw;
        if (cba_banks) si->cb_sizes = 2;
    }
    const int own_push = (stage == ST_FS && ((target & 15) || capture_output || needs_point_coord || needs_texel_scale || needs_frag_y ||
                            needs_frag_ndc || predraw)) ||
        position_fix || needs_instance || base_vertex || (point_size && !point_size_used);
    if (own_push || cb_window || cb_bda || cba_banks || table_prog || dx || fetch_mask) {
        u32 members[10], offsets[10], n = 0;
        if (!own_push) {
        } else if (stage == ST_FS && (needs_frag_ndc || capture_output || needs_texel_scale || predraw)) {
            /* the fragment stage's uvec4: its scaled textures (shader_scaled_fetch) and the window's origin
               (shader_frag_y_origin). After it, each at its own member whichever the program reads: at byte 80 the
               draw's viewport (shader_frag_ndc), at 96 the scaled textures of the size drawn to (vk/render.c's
               own_size), at 112 the capture's words */
            const u32 m[5] = {vec4, vec4_u32, vec4, vec4_u32, vec4_u32}, o[5] = {16, 32, 80, 96, 112};
            for (u32 k = 0; k < 5; k++) members[n] = m[k], offsets[n++] = o[k];
        } else if (point_size && !point_size_used) {
            /* The first vector retains the viewport/draw ABI. Fixed point size has a separate vector at byte48,
               beyond the fragment-stage vectors, so every graphics stage can use one shared pipeline layout. */
            members[n] = vec4, offsets[n++] = 0;
            members[n] = vec4, offsets[n++] = 48;
        } else {
            members[n] = vec4, offsets[n++] = stage == ST_FS ? 16 : 0;
            if (stage == ST_FS && (needs_texel_scale || needs_frag_y)) members[n] = vec4_u32, offsets[n++] = 32;
        }
        const u32 first_window = n;
        for (u32 k = 0; cb_window && k < 3; k++)
            members[n] = vec4_u32, offsets[n++] = (stage == ST_FS ? SH_PUSH_CB_WINDOW_FS : SH_PUSH_CB_WINDOW) + 16 * k;
        u32 cbb_member = n, cbb_u64 = cb_bda ? spv_emit_type_int64(&c->emit, 0) : 0;
        if (cb_bda) members[n] = cbb_u64, offsets[n++] = SH_PUSH_CB_TABLE + 8 * (u32)shader_vk_set(stage);
        /* with block_heaps the block's place is in the uvec4 at 208: the fragment stage's third window member, else a
           member of its own before the words */
        u32 place_member = 0, place_comp = 2;
        const int words = cba_banks || table_prog || dx || fetch_mask;
        if (words && g_spirv_translate.block_heaps) {
            place_comp = (SH_PUSH_BLOCK_AT_HEAPS & 15u) / 4;
            if (stage == ST_FS && cb_window)
                place_member = first_window + 2;
            else
                place_member = n, members[n] = vec4_u32, offsets[n++] = SH_PUSH_BLOCK_AT_HEAPS & ~15u;
        }
        const u32 words_member = n;
        if (words) members[n] = vec4_u32, offsets[n++] = SH_PUSH_TEX_WORDS;
        if (words && !g_spirv_translate.block_heaps) place_member = words_member;
        for (u32 k = 0; k < n; k++) c->push_off[k] = offsets[k];
        u32 structure = spv_emit_type_struct(&c->emit, members, offsets, n);
        spv_emit_decorate(&c->emit, structure, SPV_DECORATION_BLOCK, NULL, 0);
        push = spv_emit_variable(&c->emit, SPV_STORAGE_PUSH_CONSTANT, structure);
        push_pointer = spv_emit_type_pointer(&c->emit, SPV_STORAGE_PUSH_CONSTANT, c->f32_type);
        if (cb_window) {
            c->cbw_push = push;
            c->cbw_pointer = spv_emit_type_pointer(&c->emit, SPV_STORAGE_PUSH_CONSTANT, c->u32_type);
            c->cbw_member = first_window;
            c->cbw_banks = (1u << (g_spirv_translate.uniform_cbufs < 18 ? g_spirv_translate.uniform_cbufs : 18)) - 1u;
            si->cb_window = 1;
        }
        if (cb_bda) {
            c->cbb_u64 = cbb_u64;
            c->cbb_base[0] = cbb_member; /* the push member, until the first block loads the table (cbb_prologue) */
            si->cb_bda = 1;
        }
        if (cba_banks || table_prog || dx || fetch_mask) {
            c->cbw_push = push;
            c->cbw_pointer = spv_emit_type_pointer(&c->emit, SPV_STORAGE_PUSH_CONSTANT, c->u32_type);
            c->words_member = words_member;
            c->place_member = place_member;
            c->place_comp = place_comp;
        }
        interfaces[count++] = push;
    }
    if (dx) {
        if (stage == ST_VS) {
            spv_emit_draw_parameters_capability(&c->emit);
            c->dx_id = spv_emit_builtin_input_u32(&c->emit, c->u32_type, SPV_BUILT_IN_DRAW_INDEX);
            c->dx_out = spv_emit_output_vec4(&c->emit, c->f32_type, dl); /* a float: shader.h SH_DRAW_INDEX_LOCATION */
            interfaces[count++] = c->dx_id;
            interfaces[count++] = c->dx_out;
        } else {
            c->dx_in = spv_emit_input_vec4(&c->emit, c->f32_type, dl, 1); /* flat, a float */
            interfaces[count++] = c->dx_in;
        }
    } else if (g_spirv_translate.draw_index && g_spirv_translate.cb_address &&
               (stage == ST_VS || stage == ST_TES || stage == ST_GS) && !(si->clip_enable & SNX_SH_NOT_LAST) &&
               !outputs_used[dl] && xfb_copy_at != dl) {
        /* the last stage before the rasterizer with no block place to give declares the generic all the same, never
           written: the fragment program's input there needs an output in the stage before it (VUID-RuntimeSpirv-
           OpEntryPoint-08743). Its SH_SPEC_DRAW_VARYING is then 0, so it reads push.x, not the input */
        interfaces[count++] = spv_emit_output_vec4(&c->emit, c->f32_type, dl);
    }
    if (base_vertex) {
        c->dp_push = push;
        c->dp_push_pointer = push_pointer;
        c->dp_base_vertex = base_vertex;
        c->dp_base_instance = base_instance;
    }
    spv_emit_entry_str(&c->emit, (SpvShaderStage)stage, fn, "main", interfaces, count); /* ST_ is SPIR-V's model */
    if (xfb_on && !xfb_stores) {
        spv_emit_capability(&c->emit, SPV_CAPABILITY_TRANSFORM_FEEDBACK);
        spv_emit_execution_mode(&c->emit, fn, SPV_MODE_XFB, 0, 0);
    }
    if (stage == ST_TCS) spv_emit_execution_mode(&c->emit, fn, SPV_MODE_OUTPUT_VERTICES, 1, out_vertices);
    if (stage == ST_TES) {
        /* 0xC8: the domain (isolines, triangles, quads), the spacing (equal, fractional odd and even) and the output
           (points, lines, triangles clockwise and counterclockwise) */
        u32 domain = si->rt_int_mask & 3, spacing = (si->rt_int_mask >> 4) & 3, output = (si->rt_int_mask >> 8) & 3;
        spv_emit_execution_mode(&c->emit, fn, domain == 0 ? 25 : domain == 1 ? 22 : 24, 0, 0);
        spv_emit_execution_mode(&c->emit, fn, spacing == 0 ? 1 : spacing == 1 ? 3 : 2, 0, 0);
        spv_emit_execution_mode(&c->emit, fn, output == 2 ? 4 : 5, 0, 0); /* VertexOrderCw, VertexOrderCcw */
        if (output == 0) spv_emit_execution_mode(&c->emit, fn, SPV_MODE_POINT_MODE, 0, 0);
    }
    if (stage == ST_GS) {
        /* the input primitive, the SPH's output topology and vertices, and its threads per input primitive */
        u32 topology = passthrough ? (in_vertices == 1                       ? 1
                                      : in_vertices == 2 || in_vertices == 4 ? 6
                                                                             : 7)
                                   : (sph[3] >> 24) & 15;
        u32 invocations = sph[2] >> 24;
        spv_emit_execution_mode(&c->emit, fn,
                                in_vertices == 1   ? 19
                                : in_vertices == 2 ? 20
                                : in_vertices == 4 ? 21
                                : in_vertices == 6 ? 23
                                                   : 22,
                                0, 0);
        spv_emit_execution_mode(&c->emit, fn, topology == 1 ? 27 : topology == 6 ? 28 : 29, 0, 0);
        spv_emit_execution_mode(&c->emit, fn, SPV_MODE_OUTPUT_VERTICES, 1,
                                passthrough        ? (in_vertices == 4   ? 2
                                                      : in_vertices == 6 ? 3
                                                                         : in_vertices)
                                : (sph[4] & 0xfff) ? sph[4] & 0xfff
                                                   : 1);
        spv_emit_execution_mode(&c->emit, fn, SPV_MODE_INVOCATIONS, 1, invocations ? invocations : 1);
    }
    if (stage == ST_CS) spv_emit_local_size(&c->emit, fn, si->cs_local[0], si->cs_local[1], si->cs_local[2]);
    if (stage == ST_FS) spv_emit_fragment_origin_upper_left(&c->emit, fn);
    if (advanced_blend || si->late_depth || predraw)
        spv_emit_execution_mode(&c->emit, fn, SPV_MODE_PIXEL_INTERLOCK_ORDERED_EXT, 0, 0);
    if (post_depth_coverage) spv_emit_execution_mode(&c->emit, fn, SPV_MODE_POST_DEPTH_COVERAGE, 0, 0);
    if (stage == ST_FS && (si->early_fragment_tests || si->coverage_early_tests ||
                          (si->advanced_blend_mask & SH_BLEND_EARLY_TESTS)))
        spv_emit_execution_mode(&c->emit, fn, SPV_MODE_EARLY_FRAGMENT_TESTS, 0, 0);
    if (depth_output) spv_emit_fragment_depth_replacing(&c->emit, fn);
    spv_emit_float_controls(&c->emit, fn, fp32_flush && !fp32_preserve && can_flush == SH_FTZ_MODE, can_preserve,
                            needs_f64 && can_preserve_f64);
    if (needs_f16 && (g_spirv_translate.half_rounding & 1))
        spv_emit_half_rounding(&c->emit, fn, !!(g_spirv_translate.half_rounding & 2));
    /* A fragment program that takes its block's place from the vertex program (dx_in) reads a place of its own in
       each invocation: every word it read through the block, its banks' words among them, was a load for each
       invocation, where a program that reads its push loads once for all of them. Its code is a function of the
       place, which the entry point calls with the place of the subgroup's first invocation where every invocation
       has that one (a subgroup of one draw's fragments: the compiler then loads once again), and else with each
       invocation's own. Not a program of the pixel interlock, whose begin and end are the entry point's */
    const int by_place = c->dx_in && can_subgroup && !(advanced_blend || si->late_depth || predraw);
    const u32 code_fn = by_place ? spv_emit_id(&c->emit) : fn;
    if (by_place)
        c->block_place = spv_emit_function_void_of(&c->emit, void_type, code_fn, c->u32_type);
    else
        spv_emit_function_void(&c->emit, void_type, fn, fn_type);
    spv_emit_label(&c->emit, label);
    c->emit.block_end = shader_var_flush;
    c->emit.block_end_user = c;
    u32 local_array = 0, local_element_pointer = 0, local_words = 0;
    if (needs_local) {
        u32 bytes = (sph[1] & 0xffffffu) + (sph[2] & 0xffffffu);
        local_words = 1024;
        if (bytes) {
            local_words = 1;
            while (local_words < 65536 && local_words * 4 < bytes) local_words <<= 1;
        }
        u32 array_type = spv_emit_type_array_u32(&c->emit, c->u32_type, local_words);
        u32 array_pointer = spv_emit_type_function_pointer(&c->emit, array_type);
        local_element_pointer = spv_emit_type_function_pointer(&c->emit, c->u32_type);
        local_array = spv_emit_function_variable(&c->emit, array_pointer);
    }
    for (u32 r = 0; r < 255; r++)
        if (used[r]) c->reg[r] = spv_emit_function_variable_init(&c->emit, reg_ptr, c->zero);
    /* On the per-instruction FTZ path, the registers only FTZ float instructions write hold flushed values (from zero,
       their first value): their reads need no flush. Anything else that may write a register taints it, its
       destinations taken wide (d to d+3, and the second field texture instructions write, bits 28 to 35) */
    if (soft_ftz_on) {
        for (u32 i = 11; i < n; i++) {
            if (!IDX_OK(i)) continue;
            if (shader_ftz_writer(insn[i])) continue;
            for (u32 r = 0; r < 255; r++)
                if (shader_may_write(insn[i], r)) c->tainted[r] = 1;
        }
        c->taint_known = 1;
    }
    for (k_indexed = 0; k_indexed < texture_count; k_indexed++)
        if (textures[k_indexed].flags & SNX_TEX_INDEXED)
            c->tex_index[k_indexed] = spv_emit_function_variable_init(&c->emit, reg_ptr, c->zero);
    u32 pred_ptr = spv_emit_type_function_pointer(&c->emit, c->bool_type);
    for (u32 p = 0; p < 7; p++)
        if (pred_used[p]) c->pred[p] = spv_emit_function_variable_init(&c->emit, pred_ptr, c->false_value);
    c->cc_c = spv_emit_function_variable_init(&c->emit, pred_ptr, c->false_value);
    c->cc_o = spv_emit_function_variable_init(&c->emit, pred_ptr, c->false_value);
    c->cc_z = spv_emit_function_variable_init(&c->emit, pred_ptr, c->false_value);
    c->cc_s = spv_emit_function_variable_init(&c->emit, pred_ptr, c->false_value);
    u32 atomic_old_var = needs_atomic_cas ? spv_emit_function_variable_init(&c->emit, reg_ptr, c->zero) : 0;
    u32 stack_ptr = 0, stack[32] = {0};
    if (dynamic_stack) {
        stack_ptr = spv_emit_function_variable_init(&c->emit, reg_ptr, c->zero);
        for (u32 k = 0; k < 32; k++) stack[k] = spv_emit_function_variable_init(&c->emit, reg_ptr, c->zero);
    }
    u32 call_ptr = 0, call_stack[32] = {0};
    if (has_calls) {
        call_ptr = spv_emit_function_variable_init(&c->emit, reg_ptr, c->zero);
        for (u32 k = 0; k < 32; k++) call_stack[k] = spv_emit_function_variable_init(&c->emit, reg_ptr, c->zero);
    }
    u32 default_point_size = 0;
    u32 pc = 0, loop_header = 0, loop_dispatch = 0, dispatch_default = 0, dispatch_merge = 0, loop_continue = 0,
        loop_merge = 0;
    StructEmit se = {0};
    if (has_flow) {
        /* the guarantee those lanes need, and the one a quad's have for derivatives where the device gives it */
        if (structure && (converge || (quad_flow && g_spirv_translate.maximal_reconvergence))) {
            spv_emit_extension(&c->emit, "SPV_KHR_maximal_reconvergence");
            spv_emit_execution_mode(&c->emit, fn, SPV_MODE_MAXIMALLY_RECONVERGES_KHR, 0, 0);
        }
        if (structure) {
            se.st = structure;
            se.open = 1; /* the function's first block */
            se.label = calloc(4 * (size_t)structure->nscopes + 2 * (size_t)structure->ntokens, sizeof *se.label + 1);
            if (!se.label) abort();
            se.used = (u8*)(se.label + 4 * (size_t)structure->nscopes + 2 * (size_t)structure->ntokens);
        }
    }
    /* every OpVariable comes before the first block's other instructions, the clip distances' stores included */
    if (has_flow && !structure) pc = spv_emit_function_variable_init(&c->emit, reg_ptr, shader_u32(c, 11));
    if (structure && structure->uses_flag) se.flag = spv_emit_function_variable_init(&c->emit, reg_ptr, c->zero);
    /* a fragment program with loops counts the back-edges a lane takes, which ends a helper lane's loop
       (shader_helper_loop_exit) */
    int loops = has_flow && !structure;
    for (u32 k = 0; structure && k < structure->nscopes && !loops; k++) loops = structure->scope[k].loop;
    if (stage == ST_FS && loops) {
        c->helper_rounds = spv_emit_function_variable_init(&c->emit, reg_ptr, c->zero);
        spv_emit_capability(&c->emit, SPV_CAPABILITY_DEMOTE_TO_HELPER_INVOCATION); /* IsHelperInvocationEXT */
        spv_emit_demote_extension(&c->emit);
    }
    c->discarded = (has_flow && stage == ST_FS) || advanced_blend || si->late_depth
                       ? spv_emit_function_variable_init(&c->emit, pred_ptr, c->false_value)
                       : 0;
    /* the fetch first: its prologue declares the function's variables, which come before any other instruction */
    if (fetch_mask) {
        const VfTypes vt = {&c->emit, c->bool_type, c->u32_type, i32_type, c->f32_type, vec2, u64_type, c->glsl,
                            c->zero};
        maxwell_fetch_prologue(c, si, &vt, fetch_mask, inputs, input_vec_type, vertex_index, instance_index,
                               base_instance, reg_ptr);
    }
    if (cb_bda) cbb_prologue(c, push, cbuf_used);
    if (capture_output) {
        /* Attachment writes occur only after the guest's discard, alpha and native depth/stencil tests. An
           independent marker is required: source alpha zero is still a valid input to advanced equations. */
        u32 one = spv_emit_constant_f32(&c->emit, c->f32_type, 1);
        u32 value[4] = {one, one, one, one};
        spv_emit_store(&c->emit, capture_output, spv_emit_constant_vec4(&c->emit, vec4, value));
        c->primitive_base = shader_push_read(c, push, 4, 0, c->u32_type);
    }
    if (capture_tiles) {
        u32 layer = layer_input ? spv_emit_unary(&c->emit, SPV_OP_BITCAST, c->u32_type,
                                                 spv_emit_load(&c->emit, i32_type, layer_input))
                                : c->zero;
        u32 live = spv_emit_unary(&c->emit, SPV_OP_LOGICAL_NOT, c->bool_type,
                                  spv_emit_load(&c->emit, c->bool_type, capture_helper));
        shader_capture_tile_mark(&c->emit, c->f32_type, c->u32_type, c->bool_type, capture_tiles,
                                   spv_emit_load(&c->emit, vec4, fragcoord), layer, live);
    }
    if (predraw)
        predraw_prologue(c, predraw, i32_type, vec4, fragcoord, push, predraw_stamp, predraw_stamp_type, predraw_side,
                         predraw_side_type, texture_vec4);
    /* in the function's first block, so that every read has them */
    if (quad_lane) {
        u32 parity[2];
        for (u32 k = 0; k < 2; k++) {
            u32 pixel = spv_emit_unary(&c->emit, SPV_OP_CONVERT_F_TO_U, c->u32_type,
                                       shader_input_component(c, vec4, fragcoord, c->f32_type, k));
            parity[k] = spv_emit_binary(&c->emit, SPV_OP_BITWISE_AND, c->u32_type, pixel, shader_u32(c, 1));
            c->quad_sign[k] =
                spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->f32_type,
                                 spv_emit_binary(&c->emit, SPV_OP_I_NOT_EQUAL, c->bool_type, parity[k], c->zero),
                                 spv_emit_constant_f32(&c->emit, c->f32_type, -1.0f),
                                 spv_emit_constant_f32(&c->emit, c->f32_type, 1.0f));
        }
        c->quad_lane = spv_emit_binary(
            &c->emit, SPV_OP_BITWISE_OR, c->u32_type, parity[0],
            spv_emit_binary(&c->emit, SPV_OP_SHIFT_LEFT_LOGICAL, c->u32_type, parity[1], shader_u32(c, 1)));
    }
    u32 frag_ndc[2] = {0, 0}, pv_weight[2] = {0, 0};
    if (needs_frag_ndc) shader_frag_ndc(c, fragcoord, vec4, push, push_pointer, frag_ndc);
    if (pv_mask) shader_frag_weights(c, vec4, pv_position, pv_flat, frag_ndc, pv_weight);
    for (clip = 0; clip < clip_count; clip++) {
        u32 index = shader_u32(c, clip);
        u32 ptr = stage == ST_TCS
                      ? spv_emit_interface_scalar_pointer(&c->emit, SPV_STORAGE_OUTPUT, c->f32_type, clip_output,
                                                          shader_input(c, c->u32_type, invocation_id), index)
                      : spv_emit_output_element_pointer(&c->emit, c->f32_type, clip_output, index);
        spv_emit_store(&c->emit, ptr, zero_f);
    }
    if (has_flow && !structure) {
        loop_header = spv_emit_id(&c->emit);
        loop_dispatch = spv_emit_id(&c->emit);
        dispatch_default = spv_emit_id(&c->emit);
        dispatch_merge = spv_emit_id(&c->emit);
        loop_continue = spv_emit_id(&c->emit);
        loop_merge = spv_emit_id(&c->emit);
        for (u32 i = 11; i < n; i++)
            if (IDX_OK(i) && block_start[i]) {
                case_literals[case_count] = i;
                case_labels[case_count++] = spv_emit_id(&c->emit);
            }
        if (converge) {
            wait_label = spv_emit_id(&c->emit);
            case_literals[case_count] = UINT32_MAX - 1;
            case_labels[case_count++] = wait_label;
        }
        if (c->dx_out) /* for the fragment program */
            spv_emit_store(&c->emit, c->dx_out, spv_emit_unary(&c->emit, SPV_OP_CONVERT_U_TO_F, c->f32_type, shader_block_at(c)));
        if (stage == ST_VS || stage == ST_TES || stage == ST_GS) {
            u32 one_f = spv_emit_constant_f32(&c->emit, c->f32_type, 1.0f);
            if (point_size) {
                default_point_size = point_size_used ? one_f : shader_push_read(c, push, 1, 0, c->f32_type);
                spv_emit_store(&c->emit, point_size, default_point_size);
            }
            u32 components[4] = {zero_f, zero_f, zero_f, one_f};
            u32 empty = spv_emit_constant_vec4(&c->emit, vec4, components);
            if (position) spv_emit_store(&c->emit, position, empty);
            for (u32 i = 0; i < 32; i++)
                if (output_attrs[i]) spv_emit_store(&c->emit, output_attrs[i], empty);
        }
        spv_emit_branch(&c->emit, loop_header);
        spv_emit_label(&c->emit, loop_header);
        spv_emit_loop_merge(&c->emit, loop_merge, loop_continue);
        spv_emit_branch(&c->emit, loop_dispatch);
        spv_emit_label(&c->emit, loop_dispatch);
        u32 selector = spv_emit_load(&c->emit, c->u32_type, pc);
        if (converge) {
            u32 lowest = spv_emit_subgroup_umin_u32(&c->emit, c->u32_type, selector);
            /* Helper lanes may be inactive for subgroup arithmetic. Their minimum may be undefined; they must
               continue at their own pc so they can still provide derivative values to their quad. */
            if (stage == ST_FS)
                lowest = spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->u32_type,
                                          spv_emit_is_helper(&c->emit, c->bool_type), selector, lowest);
            lowest = SPV_EXT(&c->emit, c->u32_type, SPV_GLSL_U_MIN, lowest, selector); /* the min, not a compare */
            selector = spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->u32_type,
                                        spv_emit_binary(&c->emit, SPV_OP_I_EQUAL, c->bool_type, selector, lowest),
                                        selector, shader_u32(c, UINT32_MAX - 1));
        }
        spv_emit_selection_merge(&c->emit, dispatch_merge);
        spv_emit_switch_u32(&c->emit, selector, dispatch_default, case_literals, case_labels, case_count);
    }
    if (c->dx_out && (!has_flow || structure))
        spv_emit_store(&c->emit, c->dx_out, spv_emit_unary(&c->emit, SPV_OP_CONVERT_U_TO_F, c->f32_type, shader_block_at(c)));
    if ((stage == ST_VS || stage == ST_TES || stage == ST_GS) && (!has_flow || structure)) {
        u32 one_f = spv_emit_constant_f32(&c->emit, c->f32_type, 1.0f);
        if (point_size) {
            default_point_size = point_size_used ? one_f : shader_push_read(c, push, 1, 0, c->f32_type);
            spv_emit_store(&c->emit, point_size, default_point_size);
        }
        u32 components[4] = {zero_f, zero_f, zero_f, one_f};
        u32 empty = spv_emit_constant_vec4(&c->emit, vec4, components);
        if (position) spv_emit_store(&c->emit, position, empty);
        for (u32 i = 0; i < 32; i++)
            if (output_attrs[i]) spv_emit_store(&c->emit, output_attrs[i], empty);
    }

    size_t case_index = 0;
    shader_direct_memory_finish(flow, si, memh_at, nmemh, textures, texture_count);
    const Tr tr = {
        .si = si,
        .stage = stage,
        .insn = insn,
        .n = n,
        .flow = flow,
        .memh_at = memh_at,
        .sph = sph,
        .target = target,
        .passthrough = passthrough,
        .point_size_used = point_size_used,
        .point_size_in = point_size_in,
        .clip_input = clip_input,
        .between = between,
        .in_vertices = in_vertices,
        .out_vertices = out_vertices,
        .clip_used = clip_used,
        .textures = textures,
        .texture_count = texture_count,
        .image_info = &image_info,
        .needs_scale = needs_scale,
        .needs_texel_scale = needs_texel_scale,
        .has_pexit = has_pexit,
        .lane_model = lane_model,
        .lane_is_invocation = lane_is_invocation,
        .pop_targets = pop_targets,
        .dynamic_stack = dynamic_stack,
        .gb_at = gb_at,
        .ngbuf = ngbuf,
        .gbuf_off = gbuf_off,
        .rect_slots = rect_slots,
        .c = c,
        .i32_type = i32_type,
        .i64_type = i64_type,
        .u64_type = u64_type,
        .vec4 = vec4,
        .vec4_u32 = vec4_u32,
        .vec4_i32 = vec4_i32,
        .vec2 = vec2,
        .vec2f16 = vec2f16,
        .vec2_u32 = vec2_u32,
        .vec2_i32 = vec2_i32,
        .vec3 = vec3,
        .vec3_u32 = vec3_u32,
        .vec3_i32 = vec3_i32,
        .zero_f = zero_f,
        .inputs = inputs,
        .input_storage = fetch_mask ? SPV_STORAGE_PRIVATE : SPV_STORAGE_INPUT,
        .outputs = outputs,
        .input_component_type = input_component_type,
        .input_vec_type = input_vec_type,
        .position = position,
        .output_attrs = output_attrs,
        .stream_capture = stream_capture,
        .stream_mask = stream_mask,
        .point_size = point_size,
        .default_point_size = default_point_size,
        .layer_output = layer_output,
        .layer_input = layer_input,
        .viewport_output = viewport_output,
        .attr_private = attr_private,
        .xfb_out = &xo,
        .xfb_on = xfb_on,
        .clip_output = clip_output,
        .clip_count = clip_count,
        .depth_output = depth_output,
        .position_in = position_in,
        .primitive_id = primitive_id,
        .primitive_id_out = primitive_id_out,
        .patch_vars = patch_vars,
        .tess_outer = tess_outer,
        .tess_inner = tess_inner,
        .tess_coord = tess_coord,
        .invocation_id = invocation_id,
        .patch_vertices = patch_vertices,
        .position_fix = position_fix,
        .pos_in = pos_in,
        .frag_ndc = {frag_ndc[0], frag_ndc[1]},
        .pv_mask = pv_mask,
        .pv_weight = {pv_weight[0], pv_weight[1]},
        .pv_copy = pv_copy,
        .pv_flat = pv_flat,
        .sample_mask_output = sample_mask_output,
        .guest_sample_mask = (sph[19] & 1u) != 0,
        .sample_id = sample_id,
        .coverage = coverage,
        .coverage_output = coverage_output,
        .fragcoord = fragcoord,
        .frontface = frontface,
        .point_coord = point_coord,
        .instance_index = instance_index,
        .base_instance = base_instance,
        .vertex_index = vertex_index,
        .local_input = local_input,
        .group_input = group_input,
        .texture_vec4 = texture_vec4,
        .texture_scalar = texture_scalar,
        .shared_words = shared_words,
        .shared_element_pointer = shared_element_pointer,
        .shared_array = shared_array,
        .shared_groups = shared_groups,
        .push = push,
        .push_pointer = push_pointer,
        .local_words = local_words,
        .local_element_pointer = local_element_pointer,
        .local_array = local_array,
        .atomic_old_var = atomic_old_var,
        .stack_ptr = stack_ptr,
        .stack = stack,
        .call_ptr = call_ptr,
        .call_stack = call_stack,
        .pc = pc,
        .block_start = block_start,
        .structure = structure,
    };
    SNX_ZONE_END(z_snx_alloc);
    if (phase) phase[PH_ALLOC] += plat_ns() - pt;
    pt = phase ? plat_ns() : 0;
    SNX_ZONE(z_snx_emit, "shader emission");
    ShNotes notes = {0};
    if (lone_lane && stage == ST_CS) c->notes = &notes;
    for (u32 i = 11; structure || i < n; i++) {
        /* structured: the blocks in the order their constructs need, the constructs written between them */
        while (structure && i >= se.body_end) {
            int step = shader_structure_step(c, &se);
            if (step == SE_BODY) {
                i = se.body_start;
                break;
            }
            if (step == SE_DONE) {
                i = n;
                break;
            }
            /* control runs off the program's end, which ends the dispatch loop: what follows it */
            if (c->discarded && !c->blend_end) {
                u32 kill_label = spv_emit_id(&c->emit), kept = spv_emit_id(&c->emit);
                u32 discard = spv_emit_load(&c->emit, c->bool_type, c->discarded);
                spv_emit_selection_merge(&c->emit, kept);
                spv_emit_branch_conditional(&c->emit, discard, kill_label, kept);
                spv_emit_label(&c->emit, kill_label);
                spv_emit_kill(&c->emit);
                spv_emit_label(&c->emit, kept);
            }
            if (passthrough)
                shader_geometry_passthrough(c, si, in_vertices, vec4, position, position_in, output_attrs, inputs,
                                            point_size, layer_output, i32_type, clip_output, clip_count, primitive_id,
                                            primitive_id_out, position_fix, push, push_pointer);
            if (xfb_on && stage != ST_GS) shader_xfb_store(c, &xo);
            if (position_fix && stage != ST_GS) shader_vertex_position_fix(c, position, push, push_pointer, vec4);
            if (c->blend_end)
                spv_emit_branch(&c->emit, c->blend_end);
            else
                spv_emit_return(&c->emit);
            se.open = 0;
        }
        if (i >= n) break;
        if (!IDX_OK(i)) continue;
        if (c->swapped) { /* the array element an indexed texture took for the instruction before */
            c->sampler[c->swapped - 1] = c->tex_array[c->swapped - 1];
            c->swapped = 0;
        }
        if (has_flow && !structure && block_start[i]) { spv_emit_label(&c->emit, case_labels[case_index++]); }
        if (has_flow && !structure &&
            (shader_next_instruction(i, n) >= n || block_start[shader_next_instruction(i, n)])) {
            u32 following = shader_u32(c, shader_next_instruction(i, n));
            spv_emit_store(&c->emit, pc, following);
        }
        u64 w = insn[i];
        int op = (i < n ? flow->op[i] : decode(w))->id;
        u32 d = B(w, 0, 8), a = B(w, 8, 8), b = B(w, 20, 8);
        notes.at = i;
        u32 guard_merge = 0;
        c->guard = 0; /* the instruction before may have ended its translation early */
        if (structure && (op == O_BRA || op == O_SYNC || op == O_BRK || op == O_CONT || op == O_RET)) {
            /* the branch that ends the block: the structure's SHS_IF takes its condition */
            c->branch_cond = 0;
            if (!flow_always(w)) {
                c->branch_cond = pred_read(c, B(w, 16, 3), B(w, 19, 1));
                if (B(w, 0, 5) != 15) c->branch_cond = cc_and(c, c->branch_cond, shader_cc_test(c, B(w, 0, 5)));
            }
            continue;
        }
        int skip_helper = stage == ST_FS && shader_helper_side_effect(op);
        /* SSY, PBK, PCNT, CAL and PRET have no predicate: their bits 16 to 19 are zero, not P0 */
        if (op != O_SSY && op != O_PBK && op != O_PCNT && op != O_PEXIT && op != O_CAL && op != O_PRET &&
            (B(w, 16, 3) != 7 || B(w, 19, 1) || (shader_flow_has_cc(op) && B(w, 0, 5) != 15) || skip_helper)) {
            u32 condition = pred_read(c, B(w, 16, 3), B(w, 19, 1));
            if (shader_flow_has_cc(op) && B(w, 0, 5) != 15)
                condition = cc_and(c, condition, shader_cc_test(c, B(w, 0, 5)));
            if (skip_helper) condition = cc_and(c, condition, cc_not(c, shader_lane_dead(c)));
            /* a fragment's lone-lane VOTE and SHFL change nothing but their writes either, and a SHFL's reads
               through derivatives want every pixel of the quad in step, whose guards may differ */
            if ((shader_pure_op(op) || (quad_lane && (op == O_VOTE || op == O_SHFL))) && !skip_helper &&
                !(shader_flow_has_cc(op) && B(w, 0, 5) != 15))
                c->guard = condition;
            else {
                u32 execute = spv_emit_id(&c->emit);
                guard_merge = spv_emit_id(&c->emit);
                spv_emit_selection_merge(&c->emit, guard_merge);
                spv_emit_branch_conditional(&c->emit, condition, execute, guard_merge);
                spv_emit_label(&c->emit, execute);
            }
        }
        /* the instruction, from its Sail (sm53_sail.c, sail/sm53.sail): one no root takes was refused before */
        sm53_sail_emit(&tr, i, w, op, d, a, b);
        /* no texture is sparse, so every texel a fetch reads is resident */
        pred_write(c, shader_sparse_predicate(w, op), c->false_value);
        c->guard = 0;
        if (guard_merge) {
            if (op != O_EXIT || (c->discarded && !structure)) spv_emit_branch(&c->emit, guard_merge);
            spv_emit_label(&c->emit, guard_merge);
        } else if (op == O_EXIT && !has_flow)
            break;
        u32 next = shader_next_instruction(i, n);
        if (has_flow && !structure && (next >= n || block_start[next]) &&
            (guard_merge || op != O_EXIT || has_pexit || c->discarded))
            spv_emit_branch(&c->emit, dispatch_merge);
    }
    if (structure && se.open) spv_emit_void_op(&c->emit, SPV_OP_UNREACHABLE, NULL, 0); /* every path ended before */
    if (has_flow && !structure) {
        /* A branch outside the decoded instruction range must terminate. A switch
           default that simply loops would leave a GPU invocation spinning forever. */
        if (converge) { /* lanes ahead of the subgroup's lowest pc wait for this iteration */
            spv_emit_label(&c->emit, wait_label);
            spv_emit_branch(&c->emit, dispatch_merge);
        }
        spv_emit_label(&c->emit, dispatch_default);
        spv_emit_store(&c->emit, pc, shader_u32(c, UINT32_MAX));
        spv_emit_branch(&c->emit, dispatch_merge);
        spv_emit_label(&c->emit, dispatch_merge);
        u32 next_pc = spv_emit_load(&c->emit, c->u32_type, pc);
        u32 finished = spv_emit_binary(&c->emit, SPV_OP_I_EQUAL, c->bool_type, next_pc, shader_u32(c, UINT32_MAX));
        if (c->helper_rounds) finished = cc_or(c, finished, shader_helper_loop_exit(c));
        spv_emit_branch_conditional(&c->emit, finished, loop_merge, loop_continue);
        spv_emit_label(&c->emit, loop_continue);
        spv_emit_branch(&c->emit, loop_header);
        spv_emit_label(&c->emit, loop_merge);
        if (c->discarded && !c->blend_end) {
            u32 kill_label = spv_emit_id(&c->emit), kept = spv_emit_id(&c->emit);
            u32 discard = spv_emit_load(&c->emit, c->bool_type, c->discarded);
            spv_emit_selection_merge(&c->emit, kept);
            spv_emit_branch_conditional(&c->emit, discard, kill_label, kept);
            spv_emit_label(&c->emit, kill_label);
            spv_emit_kill(&c->emit);
            spv_emit_label(&c->emit, kept);
        }
        if (passthrough)
            shader_geometry_passthrough(c, si, in_vertices, vec4, position, position_in, output_attrs, inputs,
                                        point_size, layer_output, i32_type, clip_output, clip_count, primitive_id,
                                        primitive_id_out, position_fix, push, push_pointer);
        if (xfb_on && stage != ST_GS) shader_xfb_store(c, &xo);
        if (position_fix && stage != ST_GS) shader_vertex_position_fix(c, position, push, push_pointer, vec4);
        if (c->blend_end)
            spv_emit_branch(&c->emit, c->blend_end);
        else
            spv_emit_return(&c->emit);
    }
    if (c->blend_end)
        advanced_blend_epilogue(c, si, vec4, i32_type, fragcoord, layer_input, coverage, sample_mask_output,
                                 frontface, depth_buffer, advanced_blend ? outputs[0] : 0, blend_image, blend_image_type);
    spv_emit_function_end(&c->emit);
    if (by_place) { /* the entry point: the code with the subgroup's one place, or with each invocation's */
        c->emit.block_end = NULL; /* the code's variables are its own */
        c->block_place = 0;
        spv_emit_function_void(&c->emit, void_type, fn, fn_type);
        spv_emit_label(&c->emit, spv_emit_id(&c->emit));
        const u32 lane = shader_block_lane(c);
        const u32 first = spv_emit_subgroup_first(&c->emit, c->u32_type, c->u32_type, lane);
        const u32 one = spv_emit_subgroup_all_equal(&c->emit, c->bool_type, c->u32_type, lane);
        const u32 shared = spv_emit_id(&c->emit), own = spv_emit_id(&c->emit), done = spv_emit_id(&c->emit);
        spv_emit_selection_merge(&c->emit, done);
        spv_emit_branch_conditional(&c->emit, one, shared, own);
        spv_emit_label(&c->emit, shared);
        spv_emit_call_void_of(&c->emit, void_type, code_fn, first);
        spv_emit_branch(&c->emit, done);
        spv_emit_label(&c->emit, own);
        spv_emit_call_void_of(&c->emit, void_type, code_fn, lane);
        spv_emit_branch(&c->emit, done);
        spv_emit_label(&c->emit, done);
        spv_emit_return(&c->emit);
        spv_emit_function_end(&c->emit);
    }
    u32* result = spv_emit_finish(&c->emit, word_count);
    SNX_ZONE_END(z_snx_emit);
    if (phase) phase[PH_EMIT] += plat_ns() - pt;
    u32 spec = 0;
    for (u32 id = 0; id < SH_SPEC_COUNT; id++)
        if (c->spec[id]) spec |= 1u << id;
    /* the mark of a vertex program that writes the block's place, and of a fragment program that can take it */
    if (c->dx_out || c->dx_in) spec |= 1u << SH_SPEC_DRAW_VARYING;
    if (fetch_mask) spec |= SH_SPEC_FETCH_DECLARED;
    spv_emit_destroy(&c->emit);
    char lone_why[sizeof si->first_unsupported] = "";
    int lone_wrong = c->notes && !shader_lone_lane_gives(flow, crs_static || !has_stack ? pop_targets : NULL, &notes,
                                                         si, lone_why, sizeof lone_why);
    free(notes.word);
    free(c->ftz);
    free(c->ftz_of);
    free(c->ftz_of_block);
    free(c);
    free(case_labels); /* the literals and block starts too */
    free(structure);
    free(se.label); /* and what was used */
    free(pop_targets);
    free(gb_at);
    if (lone_wrong) {
        free(result);
        return snx_reject(si, lone_why);
    }
    ShaderInfo next = {0};
    next.stage = stage;
    next.chosen_tex = chosen_tex;
    memcpy(next.chosen_why, chosen_why, sizeof next.chosen_why);
    if (has_flow && !structure) memcpy(next.flow_why, flow_why, sizeof next.flow_why);
    next.flow_base = si->flow_base;
    next.cb_window = si->cb_window; /* told as the push block was made: the renderer places the windows by it */
    next.cb_bda = si->cb_bda;       /* and its banks by device address: the renderer writes their table by it */
    next.cb_sizes = si->cb_sizes;   /* 2: the uniform banks by device address (ShCaps.cb_address) */
    next.tex_table = si->tex_table; /* 1: the plain slots through the texture table, told as they were declared */
    next.vertex_fetch = fetch_mask != 0; /* and the attributes the record holds, in their order (fetch_attrs) */
    next.fetch_attrs = fetch_mask;
    next.advanced_blend = si->advanced_blend;
    next.advanced_blend_mask = si->advanced_blend_mask;
    next.coverage_to_color = si->coverage_to_color;
    next.coverage_early_tests = si->coverage_early_tests;
    next.late_depth = si->late_depth;
    next.capture_outputs = si->capture_outputs;
    next.primitive_split_safe = stage == ST_VS && !votes && !needs_subgroup && !lane_used && !needs_clock;
    memcpy(next.cs_local, si->cs_local, sizeof next.cs_local);
    next.shared_size = si->shared_size;
    next.shared_spill = si->shared_spill;
    next.attr_int_mask = si->attr_int_mask;
    next.attr_sint_mask = si->attr_sint_mask;
    next.clip_enable = si->clip_enable;
    memcpy(next.gp_skip_mask, si->gp_skip_mask, sizeof next.gp_skip_mask);
    if (xfb_stores) next.xfb = si->xfb; /* the renderer binds the buffers the stores name */
    next.uses_clip_mask = clip_used;
    next.clip_input_mask = clip_in_used;
    next.reads_point_size = point_in_used;
    next.writes_viewport = viewport_used;
    next.rt_int_mask = si->rt_int_mask;
    next.rt_sint_mask = si->rt_sint_mask;
    next.tex_int_mask = si->tex_int_mask;
    next.tex_sint_mask = si->tex_sint_mask;
    next.tex_dc_color_mask = si->tex_dc_color_mask;
    next.tex_dc_color_funcs = si->tex_dc_color_funcs;
    next.tex_minmax_mask = si->tex_minmax_mask;
    next.tex_minmax_max = si->tex_minmax_max;
    next.in_unfed_mask = si->in_unfed_mask;
    next.ntex = texture_count;
    /* a slot sampled both ways would need both of the vertex stage's mappings: it reads elsewhere */
    tex_elsewhere |= tex_screen & tex_uv;
    next.tex_own_pixel_mask = stage == ST_FS ? tex_read & ~tex_elsewhere & ~tex_screen & ~tex_uv : 0;
    next.tex_screen_mask = stage == ST_FS ? tex_read & ~tex_elsewhere & tex_screen : 0;
    next.predraw_slots = predraw;
    next.screen_in = next.tex_screen_mask ? (u32)screen_in : 0;
    next.screen_ndc = next.tex_screen_mask ? (u32)screen_ndc : 0;
    next.tex_uv_mask = stage == ST_FS ? tex_read & ~tex_elsewhere & tex_uv : 0;
    next.uv_in = next.tex_uv_mask ? (u32)uv_in : 0;
    next.tex_unread_mask = tex_asked & ~tex_read;
    next.tex_predraw_mask = (next.tex_own_pixel_mask | next.tex_screen_mask | next.tex_uv_mask) &
                            predraw_capable(textures, texture_count, si);
    if (stage == ST_VS) next.screen_out_mask = shader_direct_screen_out(flow, &next.screen_out_yneg_mask);
    if (stage == ST_VS) next.uv_out_mask = shader_direct_uv_out(flow, &next.uv_out_yneg_mask);
    if (stage == ST_VS) next.pos_out_mask = shader_direct_position_out(flow);
    if (stage == ST_FS && !ipa_indexed && !legacy_fs) next.smooth_in_mask = smooth_in & ~si->in_unfed_mask;
    next.varying = si->varying;
    next.position_copy = si->position_copy;
    next.tex_query_mask = tex_query;
    memcpy(next.tex_query_hint, si->tex_query_hint, sizeof next.tex_query_hint);
    next.nimg = image_info.nimg;
    next.img_int_mask = si->img_int_mask;
    next.img_sint_mask = si->img_sint_mask;
    memcpy(next.img, image_info.img, (size_t)image_info.nimg * sizeof image_info.img[0]);
    next.ngbuf = ngbuf;
    next.gbuf_wmask = gbuf_wmask;
    next.gbuf_rmask = gbuf_rmask;
    for (int slot = 0; slot < ngbuf; slot++)
        if (wlog_mark[slot]) shader_wlog_part(&next, slot);
    memcpy(next.gbuf_cbuf_off, gbuf_off, (size_t)ngbuf * sizeof gbuf_off[0]);
    next.fp32_flush = fp32_flush;
    next.fp32_preserve = fp32_preserve;
    next.uses_position_in = needs_fragcoord;
    next.writes_layer = layer_output_used;
    next.writes_point_size = point_size_used;
    next.uses_sample_id = needs_sample_id;
    next.has_discard = has_discard;
    next.spec = spec;
    next.early_fragment_tests = si->early_fragment_tests;
    next.writes_viewport = viewport_used;
    memcpy(next.tex, textures, (size_t)texture_count * sizeof textures[0]);
    next.nmemh = si->nmemh;
    next.memh_none = si->memh_none;
    memcpy(next.memh, si->memh, sizeof next.memh);
    memcpy(next.memh_why, si->memh_why, sizeof next.memh_why);
    for (u32 i = 0; i < 18; i++)
        if (cbuf_used[i]) {
            next.cbuf_mask |= 1u << i;
            next.cbuf_max[i] = cbuf_max[i];
        }
    for (u32 i = 0; i < 32; i++) {
        if (inputs_used[i]) next.in_mask |= 1u << i;
        if (outputs_used[i]) next.out_mask |= 1u << i;
    }
    if (position_slot) next.out_mask |= 1u << (position_slot - 1);
    next.mixed_sample_invariant = mixed_sample_invariant && !next.in_mask && !needs_fragcoord && !needs_sample_id &&
                                  !texture_count && !ngbuf && !image_info.nimg && !(sph[19] & 3u) &&
                                  !si->advanced_blend && !si->advanced_blend_mask && !si->coverage_to_color;
    /* a variant can be shared between sample counts only when no guest value depends on the invocation: the trace
       marks whether that held, so a hit or a miss of that sharing is visible. The conditions are the ones below */
    if (stage == ST_FS) {
        const char* variant_why = next.mixed_sample_invariant ? "shader variant shared: sample invariant"
                                                              : "shader variant per sample";
        SNX_MSG(variant_why, strlen(variant_why));
        SNX_PLOT("shader sample-invariant", (double)next.mixed_sample_invariant);
    }
    if (indexed_store) next.out_mask = ~0u;
    memcpy(next.sph, sph, sizeof sph);
    if (si->coverage_to_color) next.sph[18] |= 15u << ((si->coverage_to_color - 1) * 4);
    *si = next;
    return result;
}
u32* shader_to_spirv(const u8* code, u32 max_bytes, int stage, ShaderInfo* si, size_t* word_count, int can_flush,
                     int can_preserve, int can_preserve_f64, int can_subgroup) {
    /* one zone around the whole Maxwell translation, so its span can be read against the SM86 one; the gate keeps
       the clock read out of a run with no client */
    int trace = snx_tracy_enter();
    u64 t0 = trace ? plat_ns() : 0;
    if (trace) snx_tracy_leave();
    SNX_ZONE_CS(z_snx_maxwell, "shader translate maxwell", 4); /* four frames: the compile's caller, not the worker's whole stack */
    /* a stage and code size from the start: an early rejection returns before the phase text and value below */
    SNX_ZONE_VALUE(z_snx_maxwell, stage);
    SNX_ZONE_TEXT(z_snx_maxwell, "stage %d, %u code bytes", stage, max_bytes);
    u64* copy;
    const u64* insn;
    u32* r;
    u64 phase[PH_N] = {0}, h = 0;
    u64* timing = trace ? phase : NULL; /* no clock reads in a run with no client; NULL turns phase timing off */
    if (si) si->mixed_sample_invariant = si->primitive_split_safe = 0;
    if (!code) return NULL;
    if (si && (!shader_coverage_r1_valid(si->advanced_blend_mask) ||
        ((si->advanced_blend_mask & SH_COVERAGE_R1) && (stage != ST_FS || !can_preserve))))
        return snx_reject(si, "ratio-one coverage key");
    if (si && (si->late_depth > 1 || si->capture_outputs == 1 || si->capture_outputs > 7 ||
        ((si->late_depth || si->capture_outputs || (si->advanced_blend_mask & SH_CAPTURE_SOURCE)) && stage != ST_FS) ||
        (si->capture_outputs && !(si->advanced_blend_mask & SH_CAPTURE_SOURCE))))
        return snx_reject(si, "fragment epilogue configuration");
    if (si && si->late_depth &&
        ((!si->advanced_blend && !si->coverage_to_color) || !can_preserve ||
         si->early_fragment_tests || si->coverage_early_tests ||
         (si->advanced_blend_mask & (SH_BLEND_ARRAY | SH_BLEND_MULTISAMPLE | SH_BLEND_EARLY_TESTS |
                                    SH_CAPTURE_SOURCE | SH_CAPTURE_TILED)) ||
         ((si->advanced_blend_mask & SH_ALPHA_COVERAGE) && (si->advanced_blend_mask >> 8 & 63) != 1)))
        return snx_reject(si, "late depth interface");
    if (si) {
        u32 alpha = si->advanced_blend_mask & (SH_ALPHA_COVERAGE | SH_ALPHA_COVERAGE_DITHER | SH_ALPHA_TO_ONE);
        u32 samples = si->advanced_blend_mask >> 8 & 63;
        if ((alpha && stage != ST_FS) ||
            ((alpha & SH_ALPHA_COVERAGE_DITHER) && !(alpha & SH_ALPHA_COVERAGE)) ||
            ((alpha & SH_ALPHA_COVERAGE) && (!samples || samples > 16 || (samples & (samples - 1)))))
            return snx_reject(si, "alpha coverage key");
    }
    insn = shader_words(code, max_bytes, &copy);
    if (!insn) return NULL;
    u64* moved = NULL;
    u32 legacy_fs = 0, len = 0, sph[20];
    if (stage >= ST_VS && stage <= ST_FS && max_bytes >= 96) {
        h = shader_hash(code, max_bytes, &len);
        SNX_ZONE_TEXT(z_snx_maxwell, "stage %d, %u insn, hash %016llx", stage, len / 8, (unsigned long long)h);
        (void)h; /* the text's arguments are dropped without a client */
        for (u32 i = 0; i < 20; i++) sph[i] = snx_ld_le32(code + i * 4);
        if (shader_legacy_varyings(insn, len / 8, max_bytes / 8, sph, stage, si, &moved, &legacy_fs)) {
            free(copy);
            if (!si->unsupported) return snx_reject(si, "legacy varyings: out of memory");
            return NULL;
        }
    }
    r = to_spirv(code, moved ? moved : insn, max_bytes, stage, si, word_count, can_flush, can_preserve,
                 can_preserve_f64, can_subgroup, legacy_fs, timing);
    free(moved);
    free(copy);
    if (trace) {
        if (r) {
            int dom = 0;
            for (int i = 1; i < PH_N; i++)
                if (phase[i] > phase[dom]) dom = i;
            SNX_ZONE_VALUE(z_snx_maxwell, dom + 1); /* 1 decode, 2 dataflow, 3 structure, 4 alloc, 5 emit */
            SNX_ZONE_TEXT(z_snx_maxwell, "%u spv words, made, %s %llu us", (unsigned)*word_count,
                          snx_phase_name[dom], (unsigned long long)(phase[dom] / 1000));
            /* No GLSL/SPIR-V text survives the translate, so register a small textual summary (shader identity,
               instruction and word counts, entry point) instead. The key is __FILE__ because that is what the zone's
               source location sends as its file: the GUI source view asks for that exact name. tracy_conn.cpp copies
               the bytes on add, so a thread-local buffer is stable across the call and private to each translator. */
            static _Thread_local char summary[192];
            int sn = snprintf(summary, sizeof summary,
                              "Maxwell -> SPIR-V: stage %d, hash %016llx, %u insn, %u words, entry main\n", stage,
                              (unsigned long long)h, len / 8, (unsigned)*word_count);
            if (sn > 0)
                snx_tracy_source_add(__FILE__, summary,
                                     (size_t)(sn < (int)sizeof summary ? sn : (int)sizeof summary - 1));
        } else {
            /* an early refusal skips a phase's accumulation, so a dominant phase here would name work the reject
               never did */
            SNX_ZONE_VALUE(z_snx_maxwell, 0);
            if (si && si->first_unsupported[0]) {
                SNX_ZONE_TEXT(z_snx_maxwell, "rejected: %.80s", si->first_unsupported);
                /* a rejected shader is rare: mark the one that failed with its own callstack, not only the zone's text */
                SNX_MSG_CS(si->first_unsupported, strlen(si->first_unsupported), 4);
            } else
                SNX_ZONE_TEXT(z_snx_maxwell, "no module");
        }
        SNX_PLOT("shader maxwell translate us", (double)(plat_ns() - t0) / 1000.0);
    }
    return r;
}
