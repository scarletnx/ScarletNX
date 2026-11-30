/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
#include "nx/gpu/vk/draw_texture_shader.h"
#include "nx/gpu/shader/advanced_blend_spirv.h"
#include "common/utilities/spirv_emit.h"
#include "common/utilities/bits.h"
#include "common/utilities/endian.h"
#include <stdlib.h>
#include <string.h>

static u64 draw_texture_hash(int stage, const u32 mask[SH_KEY_WORDS]) {
    return snx_fnv1a(snx_fnv_step(SNX_FNV_BASIS, (u32)stage), mask, 26 * sizeof *mask);
}
static VkSh* register_shader(int stage, const u32 mask[SH_KEY_WORDS], u32* code, size_t words, const ShaderInfo* info) {
    if (!code || !words) { free(code); return NULL; }
    u64 hash = draw_texture_hash(stage, mask);
    VkSh* shader = vk_shader_generated_find(hash, stage, mask);
    if (shader) { free(code); return shader; }
    shader = calloc(1, sizeof *shader);
    if (!shader) { free(code); return NULL; }
    shader->hash = hash;
    shader->stage = stage;
    shader->si = *info;
    memcpy(shader->mask, mask, sizeof shader->mask);
    VkShaderModuleCreateInfo create = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                       .codeSize = words * sizeof *code, .pCode = code};
    if (!VK_OK(vkCreateShaderModule(g_vk.dev, &create, NULL, &shader->mod))) {
        free(shader); free(code); return NULL;
    }
    vk_shader_generated_record(shader, code, words, NULL, 0);
    free(code);
    return shader;
}
VkSh* vk_draw_texture_vertex(void) {
    /* A fixed identity key also finds a module loaded from this build's pipeline file. */
    u32 mask[SH_KEY_WORDS] = {0x44545653, 1};
    u64 hash = draw_texture_hash(ST_VS, mask);
    VkSh* cached = vk_shader_generated_find(hash, ST_VS, mask);
    if (cached) return cached;
    SpvEmitter e;
    spv_emit_init(&e, 512);
    spv_emit_shader_capability(&e);
    u32 f32 = spv_emit_type_f32(&e), u32_type = spv_emit_type_u32(&e);
    u32 vec4 = spv_emit_type_vector(&e, f32, 4), pointer;
    u32 boolean = spv_emit_type_bool(&e);
    u32 push = spv_emit_push_vec4(&e, vec4, f32, 80, vec4, &pointer);
    u32 vertex = spv_emit_builtin_input_u32(&e, u32_type, SPV_BUILT_IN_VERTEX_INDEX);
    u32 position = spv_emit_position_output(&e, vec4), uv = spv_emit_output_vec4(&e, vec4, 0);
    /* the generic of the block's place, never written: the translated fragment program declares its input there with
       draw_index (VUID-RuntimeSpirv-OpEntryPoint-08743), and reads push.x after this program, which has no mark */
    u32 place = spv_emit_output_vec4(&e, u32_type, SH_DRAW_INDEX_LOCATION);
    u32 interfaces[] = {push, vertex, position, uv, place};
    u32 void_type = spv_emit_type_void(&e), fn_type = spv_emit_type_function_void(&e, void_type);
    u32 fn = spv_emit_id(&e);
    spv_emit_entry_str(&e, ST_VS, fn, "main", interfaces, 5);
    spv_emit_function_void(&e, void_type, fn, fn_type);
    spv_emit_label(&e, spv_emit_id(&e));
    u32 index = spv_emit_load(&e, u32_type, vertex);
    u32 one = spv_emit_constant_u32(&e, u32_type, 1);
    u32 component[2] = {spv_emit_binary(&e, SPV_OP_BITWISE_AND, u32_type, index, one),
                        spv_emit_binary(&e, SPV_OP_SHIFT_RIGHT_LOGICAL, u32_type, index, one)};
    u32 output[2][4];
    for (u32 member = 0; member < 2; member++) {
        for (u32 axis = 0; axis < 2; axis++) {
            u32 low = spv_emit_push_component_f32(&e, pointer, push,
                spv_emit_constant_u32(&e, u32_type, member),
                spv_emit_constant_u32(&e, u32_type, axis), f32);
            u32 high = spv_emit_push_component_f32(&e, pointer, push,
                spv_emit_constant_u32(&e, u32_type, member),
                spv_emit_constant_u32(&e, u32_type, axis + 2), f32);
            u32 select_high = spv_emit_binary(&e, SPV_OP_I_EQUAL, boolean, component[axis], one);
            output[member][axis] = spv_emit_ternary(&e, SPV_OP_SELECT, f32, select_high, high, low);
        }
        output[member][2] = spv_emit_constant_f32(&e, f32, 0);
        output[member][3] = spv_emit_constant_f32(&e, f32, 1);
    }
    spv_emit_store(&e, position, spv_emit_vec4_construct(&e, vec4, output[0]));
    spv_emit_store(&e, uv, spv_emit_vec4_construct(&e, vec4, output[1]));
    spv_emit_return(&e); spv_emit_function_end(&e);
    size_t words;
    u32* code = spv_emit_finish(&e, &words);
    spv_emit_destroy(&e);
    ShaderInfo info = {.out_mask = 1};
    return register_shader(ST_VS, mask, code, words, &info);
}
static int no_constants(u32 bank, u32 offset, u32* value) {
    (void)bank; (void)offset; *value = 0; return 0;
}
VkSh* vk_draw_texture_fragment(u32 texture_int, u32 texture_signed, u32 target_int, u32 target_signed,
                                u64 advanced_blend, u32 advanced_mask) {
    u32 mask[SH_KEY_WORDS] = {texture_int, 0, texture_signed, 0, target_int, target_signed};
    mask[6] = 0x44544653;
    mask[21] = (u32)advanced_blend; mask[22] = (u32)(advanced_blend >> 32); mask[23] = advanced_mask;
    VkSh* cached = vk_shader_generated_find(draw_texture_hash(ST_FS, mask), ST_FS, mask);
    if (cached) {
        cached->texture_draw = 1;
        return cached;
    }
    /* The program only samples one normalized 2D texture. The normal translator provides alpha tests and ordered
       blending, so DrawTexture has the same per-fragment operations as a guest draw. */
    u8 code[160] = {0};
    snx_st_le64(code + 24, 0xff); /* screen-linear coordinates */
    snx_st_le64(code + 72, 15); /* RGBA output */
    const u64 operations[] = {
        0xe000000000070000ull | 0x20ull << 30,
        0xe000000000070000ull | 0x21ull << 30 | 1,
        0xc000000000000000ull | 1ull << 55 | 7ull << 51 | 15ull << 31 | 2ull << 28 |
            0xffull << 20 | 7ull << 16,
        0xe30000000007000full};
    u32 at = 10;
    for (u32 i = 0; i < 4; i++) {
        if (!(i % 3)) snx_st_le64(code + 8 * at++, 0x001f8000fc0007e0ull);
        snx_st_le64(code + 8 * at++, operations[i]);
    }
    ShaderInfo info = {.tex_int_mask = texture_int, .tex_sint_mask = texture_signed,
                        .rt_int_mask = target_int, .rt_sint_mask = target_signed,
                        .advanced_blend = advanced_blend, .advanced_blend_mask = advanced_mask,
                        .coverage_to_color = (advanced_mask & SH_COVERAGE_TO_COLOR)
                            ? 1 + ((advanced_mask >> SH_COVERAGE_OUTPUT_SHIFT) & 7) : 0};
    info.coverage_early_tests = info.coverage_to_color && (advanced_mask & SH_BLEND_EARLY_TESTS);
    VkCbReads reads = {0};
    size_t words = 0;
    u32* spirv = vk_translate_spirv(code, sizeof code, ST_FS, &info, &words, no_constants, &reads);
    free(reads.r);
    VkSh* made = register_shader(ST_FS, mask, spirv, words, &info);
    if (made) made->texture_draw = 1;
    return made;
}
VkSh* vk_predraw_fragment(u32 count, u32 slots, u32 ints, u32 sints) {
    if (!count || (u32)snx_popcount64(slots) != count || slots >> DS_TARGETS_MAX) return NULL;
    u32 mask[SH_KEY_WORDS] = {count, slots, ints, sints};
    mask[6] = 0x44525053;
    VkSh* cached = vk_shader_generated_find(draw_texture_hash(ST_FS, mask), ST_FS, mask);
    if (cached) return cached;
    /* IPA and F2I.TRUNC of the position put the own pixel in R20 and R21, then a TLD.LZ for each texture into
       R4k to R4k+3. The header's output map enables the color slots in slots, and the outputs take the
       registers in that order. The translator finds that each fetch reads the own pixel (tex_own_pixel_mask), so the
       renderer samples the target in place */
    u8 code[80 + 8 * 16] = {0};
    snx_st_le64(code + 24, 0xff);
    u32 omap = 0;
    u32 slot[DS_TARGETS_MAX], c = 0; /* the k-th slot from the lowest takes fetch k */
    for (u32 j = 0; j < DS_TARGETS_MAX; j++)
        if (slots >> j & 1) {
            slot[c++] = j;
            omap |= 15u << (4 * j);
        }
    snx_st_le64(code + 72, omap);
    u64 operations[4 + DS_TARGETS_MAX + 1];
    u32 n = 0;
    operations[n++] = 0xe003ff870ff7ff00ull | 20;                 /* IPA R20, a[0x70] */
    operations[n++] = 0xe003ff874ff7ff00ull | 21;                 /* IPA R21, a[0x74] */
    operations[n++] = 0x5cb0118000070a00ull | 20ull << 20 | 20;   /* F2I.TRUNC R20, R20 */
    operations[n++] = 0x5cb0118000070a00ull | 21ull << 20 | 21;   /* F2I.TRUNC R21, R21 */
    for (u32 k = 0; k < count; k++)                                /* TLD.LZ R4k, R20, 2D */
        operations[n++] = 0xdc00000000000000ull | 7ull << 51 | 0xfull << 31 | 2ull << 28 |
                          (u64)(SNX_PREDRAW_HANDLE + k) << 36 | 0xffull << 20 | 7ull << 16 | 20ull << 8 | (4 * k);
    operations[n++] = 0xe30000000007000full;                       /* EXIT */
    u32 at = 10;
    for (u32 i = 0; i < n; i++) {
        if (!(i % 3)) snx_st_le64(code + 8 * at++, 0x001f8000fc0007e0ull);
        snx_st_le64(code + 8 * at++, operations[i]);
    }
    u32 tex_int = 0, tex_sint = 0, rt_int = 0, rt_sint = 0;
    for (u32 k = 0; k < count; k++) {
        if (ints >> k & 1) {
            tex_int |= 1u << k;
            rt_int |= 1u << slot[k];
        }
        if (sints >> k & 1) {
            tex_sint |= 1u << k;
            rt_sint |= 1u << slot[k];
        }
    }
    ShaderInfo info = {.tex_int_mask = tex_int, .tex_sint_mask = tex_sint, .rt_int_mask = rt_int,
                       .rt_sint_mask = rt_sint};
    VkCbReads reads = {0};
    size_t words = 0;
    u32* spirv = vk_translate_spirv(code, 8 * at, ST_FS, &info, &words, no_constants, &reads);
    free(reads.r);
    return register_shader(ST_FS, mask, spirv, words, &info);
}
