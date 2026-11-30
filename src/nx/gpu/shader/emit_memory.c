/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Constant buffers, local, shared and global memory and their atomics */
#include "nx/gpu/shader/translate.h"
#include "nx/runtime/platform/tracy.h"
#include "nx/gpu/shader/write_log.h"

/* a shared memory word index kept inside the array the shader declares: out of range is undefined on the console,
   and past an OpTypeArray in SPIR-V. A vertex of an input or output array is kept inside it the same way */
u32 shader_shared_index(DirectCtx* c, u32 index, u32 words) {
    u32 last = shader_u32(c, words - 1);
    return spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->u32_type,
                            spv_emit_binary(&c->emit, SPV_OP_U_LESS_THAN, c->bool_type, last, index), last, index);
}
/* what an atomic INC (decrement 0) or DEC (1) leaves in place of old, value its operand: INC wraps to 0 once old
   reaches value, DEC to value from 0 or from above it (CUDA's atomicInc and atomicDec, which these are) */
u32 shader_wrap_step(DirectCtx* c, u32 old, u32 value, int decrement) {
    if (!decrement) {
        u32 increment = spv_emit_iadd_u32(&c->emit, c->u32_type, old, shader_u32(c, 1));
        return spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->u32_type,
                                cc_not(c, spv_emit_binary(&c->emit, SPV_OP_U_LESS_THAN, c->bool_type, old, value)),
                                c->zero, increment);
    }
    u32 decremented = spv_emit_binary(&c->emit, SPV_OP_I_SUB, c->u32_type, old, shader_u32(c, 1));
    u32 zero = spv_emit_binary(&c->emit, SPV_OP_I_EQUAL, c->bool_type, old, c->zero);
    u32 greater = spv_emit_binary(&c->emit, SPV_OP_U_LESS_THAN, c->bool_type, value, old);
    return spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->u32_type, cc_or(c, zero, greater), value, decremented);
}
/* an atomic INC or DEC (shader_wrap_step) on pointer, an image texel's, which only atomics may read: a compare and exchange
   loop through old_var. What the texel held before */
u32 shader_atomic_wrap_loop(DirectCtx* c, u32 old_var, u32 pointer, u32 value, int decrement) {
    u32 header = spv_emit_id(&c->emit), body = spv_emit_id(&c->emit);
    u32 cont = spv_emit_id(&c->emit), merge = spv_emit_id(&c->emit);
    spv_emit_store(&c->emit, old_var, spv_emit_atomic_load_u32(&c->emit, c->u32_type, pointer));
    spv_emit_branch(&c->emit, header);
    spv_emit_label(&c->emit, header);
    spv_emit_loop_merge(&c->emit, merge, cont);
    spv_emit_branch(&c->emit, body);
    spv_emit_label(&c->emit, body);
    u32 old = spv_emit_load(&c->emit, c->u32_type, old_var);
    u32 observed = spv_emit_atomic_compare_exchange_u32(&c->emit, c->u32_type, pointer,
                                                        shader_wrap_step(c, old, value, decrement), old);
    spv_emit_store(&c->emit, old_var, observed);
    spv_emit_branch_conditional(&c->emit, spv_emit_binary(&c->emit, SPV_OP_I_EQUAL, c->bool_type, observed, old), merge,
                                cont);
    spv_emit_label(&c->emit, cont);
    spv_emit_branch(&c->emit, header);
    spv_emit_label(&c->emit, merge);
    return spv_emit_load(&c->emit, c->u32_type, old_var);
}

/* A constant buffer word is loaded as an integer: a float load may flush the bits of an integer that look like a
   denormal (Adreno does, in a shader that declares DenormFlushToZero), and a jump table of small offsets reads 0. */
/* element plus bank's window offset in 16-byte units (cb_windows: a 16-bit field of the push block, two banks a word),
   or element where the bank reads no window */
static u32 cbuf_window(DirectCtx* c, u32 bank, u32 element) {
    if (!c->cbw_push || bank >= 18 || !(c->cbw_banks >> bank & 1)) return element;
    const u32 word = bank / 2;
    u32 packed = shader_push_read(c, c->cbw_push, c->cbw_member + word / 4, word & 3, c->u32_type);
    if (bank & 1) packed = spv_emit_binary(&c->emit, SPV_OP_SHIFT_RIGHT_LOGICAL, c->u32_type, packed, shader_u32(c, 16));
    const u32 offset = spv_emit_binary(&c->emit, SPV_OP_BITWISE_AND, c->u32_type, packed, shader_u32(c, 0xFFFF));
    return spv_emit_iadd_u32(&c->emit, c->u32_type, element, offset);
}
/* where the per-draw block (SNX_VKB_DRAW) starts in its window, in 16-byte units: z of the push block's member
   words_member (SH_PUSH_BLOCK_AT). With draw_index, a vertex program adds DrawIndex blocks to it, and a fragment
   program takes the vertex program's place where SH_SPEC_DRAW_VARYING says the vertex program gives it */
u32 shader_block_at(DirectCtx* c) {
    const u32 at = spv_emit_push_component_f32(&c->emit, c->cbw_pointer, c->cbw_push, shader_u32(c, c->words_member),
                                               shader_u32(c, 2), c->u32_type);
    if (c->dx_id)
        return spv_emit_iadd_u32(&c->emit, c->u32_type, at,
                                 spv_emit_binary(&c->emit, SPV_OP_I_MUL, c->u32_type,
                                                 spv_emit_load(&c->emit, c->u32_type, c->dx_id),
                                                 shader_u32(c, SH_DRAW_STRIDE)));
    if (!c->dx_in) return at;
    const u32 on = spv_emit_binary(&c->emit, SPV_OP_I_NOT_EQUAL, c->bool_type, shader_spec(c, SH_SPEC_DRAW_VARYING, 0),
                                   c->zero);
    const u32 place = spv_emit_unary(&c->emit, SPV_OP_CONVERT_F_TO_U, c->u32_type, spv_emit_load(&c->emit, c->f32_type, c->dx_in));
    return spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->u32_type, on, place, at);
}
/* word component of the push block's member member, as a type (a float or a u32): from the push, or with draw_index
   from the block's copy of the draw's push words (render.c copies pc[] there), as a run's draws share one push */
u32 shader_push_read(DirectCtx* c, u32 push, u32 member, u32 component, u32 type) {
    if (!c->dx_id && !c->dx_in)
        return spv_emit_push_component_f32(&c->emit, spv_emit_type_pointer(&c->emit, SPV_STORAGE_PUSH_CONSTANT, type),
                                           push, shader_u32(c, member), shader_u32(c, component), type);
    const u32 word = shader_draw_word(c, c->push_off[member] / 4 + component);
    return type == c->u32_type ? word : spv_emit_unary(&c->emit, SPV_OP_BITCAST, type, word);
}
/* docs/dev/gpu-draw-path.md step 3 (ShCaps.cb_address): word k of the per-draw block (SNX_VKB_DRAW) at
   shader_block_at */
u32 shader_draw_word(DirectCtx* c, u32 k) {
    const u32 at = shader_block_at(c);
    return spv_emit_uniform_component(&c->emit, c->cba_draw_ptr, c->cba_draw, c->zero,
                                      spv_emit_iadd_u32(&c->emit, c->u32_type, at, shader_u32(c, k / 4)),
                                      shader_u32(c, k & 3), c->u32_type);
}
/* the 64-bit device address in the per-draw block's words k (low) and k + 1 (high) */
u32 shader_draw_address(DirectCtx* c, u32 k) {
    const u32 t64 = c->cba_u64;
    const u32 low = spv_emit_int_convert(&c->emit, t64, shader_draw_word(c, k), 0);
    const u32 high = spv_emit_int_convert(&c->emit, t64, shader_draw_word(c, k + 1), 0);
    return spv_emit_binary(&c->emit, SPV_OP_BITWISE_OR, t64, low,
                           spv_emit_binary(&c->emit, SPV_OP_SHIFT_LEFT_LOGICAL, t64, high,
                                           spv_emit_constant64(&c->emit, t64, 32)));
}
/* the word component of element of a bank read by device address: a load from the bank's base in the per-draw block
   (SH_DRAW_CB_BASE). A word at the bank's size in the block (SH_DRAW_CB_SIZES) or past it reads 0, as the console
   reads 0 past a bank's size. Its load reads the base's word, which the renderer keeps at a valid word */
static u32 cbuf_address_load(DirectCtx* c, u32 bank, u32 element, u32 component) {
    const int fs = (int)c->cba_fs;
    u32 packed = shader_draw_word(c, (fs ? SH_DRAW_CB_SIZES_FS : SH_DRAW_CB_SIZES) + bank / 2);
    if (bank & 1)
        packed = spv_emit_binary(&c->emit, SPV_OP_SHIFT_RIGHT_LOGICAL, c->u32_type, packed, shader_u32(c, 16));
    const u32 size = spv_emit_binary(&c->emit, SPV_OP_BITWISE_AND, c->u32_type, packed, shader_u32(c, 0xFFFF));
    const u32 word = spv_emit_iadd_u32(
        &c->emit, c->u32_type,
        spv_emit_binary(&c->emit, SPV_OP_SHIFT_LEFT_LOGICAL, c->u32_type, element, shader_u32(c, 2)), component);
    const u32 inside = spv_emit_binary(&c->emit, SPV_OP_U_LESS_THAN, c->bool_type, word, size);
    const u32 t64 = c->cba_u64;
    const u32 base = shader_draw_address(c, (fs ? SH_DRAW_CB_BASE_FS : SH_DRAW_CB_BASE) + 2 * bank);
    const u32 safe = spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->u32_type, inside, word, c->zero);
    const u32 offset =
        spv_emit_binary(&c->emit, SPV_OP_SHIFT_LEFT_LOGICAL, t64, spv_emit_int_convert(&c->emit, t64, safe, 0),
                        spv_emit_constant64(&c->emit, t64, 2));
    const u32 at = spv_emit_iadd_u32(&c->emit, t64, base, offset);
    const u32 value =
        spv_emit_load_aligned(&c->emit, c->u32_type, spv_emit_address_pointer(&c->emit, c->u32_type, at), 4, 0);
    return spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->u32_type, inside, value, c->zero);
}
static int cbuf_by_address(const DirectCtx* c, u32 bank) { return bank < 18 && (c->cba_banks >> bank & 1); }
/* With cb_bda: the word at byte offset off (a u32, its low 2 bits ignored) of bank, read by its address where off
   is under the bank's guest size, else the zero word of its table entry: 0, as the console's GPU reads past a bank */
static u32 cbb_word(DirectCtx* c, u32 bank, u32 off) {
    if (bank >= 18 || !c->cbb_base[bank]) return c->zero;
    const u32 u64 = c->cbb_u64;
    off = spv_emit_binary(&c->emit, SPV_OP_BITWISE_AND, c->u32_type, off, shader_u32(c, ~3u));
    const u32 in = spv_emit_binary(&c->emit, SPV_OP_U_LESS_THAN, c->bool_type, off, c->cbb_size[bank]);
    const u32 at = SPV(&c->emit, SPV_OP_I_ADD, u64, c->cbb_base[bank], SPV(&c->emit, SPV_OP_U_CONVERT, u64, off));
    const u32 safe = spv_emit_ternary(&c->emit, SPV_OP_SELECT, u64, in, at, c->cbb_zero[bank]);
    return spv_emit_load_aligned(&c->emit, c->u32_type, spv_emit_address_pointer(&c->emit, c->u32_type, safe), 4, 0);
}
/* the cache entry of instruction w's constant buffer operand, read in this block if it wasn't */
static u32 cbuf_entry(DirectCtx* c, u64 w) {
    u32 idx = B(w, 34, 5), off = B(w, 20, 14) * 4, key = (idx << 16 | off >> 2) + 1;
    u32 at = (key * 2654435761u) >> 23; /* 9 bits */
    if (c->cbuf_seen[at].key == key && c->cbuf_seen[at].block == c->emit.block) return at;
    u32 folded = 0;
    c->cbuf_seen[at].key = key;
    c->cbuf_seen[at].block = c->emit.block;
    /* a frequent decision: 1 when the word is known and folded into this variant, 0 when it stays a uniform read */
    int fold_hit = g_shader_cb_fold && g_shader_cb_fold(idx, off, &folded);
    /* a frequent decision: skip both emissions without a client, so no zone begin or plot lookup runs per read */
    if (snx_tracy_attached()) {
        SNX_ZONE_V(z_snx_fold, "shader cbuf fold", (unsigned)fold_hit);
        SNX_PLOT(fold_hit ? "shader cb fold hit" : "shader cb fold miss", 1);
    }
    if (fold_hit) {
        c->cbuf_seen[at].word = shader_u32(c, folded);
        c->cbuf_seen[at].as_float = 0;
        return at;
    }
    u32 word;
    if (c->cbb_u64)
        word = cbb_word(c, idx, shader_u32(c, off));
    else {
        u32 member = shader_u32(c, 0);
        u32 element = cbuf_window(c, idx, shader_u32(c, off >> 4));
        u32 component = shader_u32(c, (off >> 2) & 3);
        word = cbuf_by_address(c, idx) ? cbuf_address_load(c, idx, element, component)
                                       : spv_emit_uniform_component(&c->emit, c->cbuf_pointer[idx], c->cbuf[idx],
                                                                    member, element, component, c->u32_type);
    }
    if (c->dp_push && idx == 0 && (off == SH_CB0_BASE_VERTEX || off == SH_CB0_BASE_INSTANCE)) {
        /* an indirect draw's base vertex or instance: its record's, which the GPU has, where the push says so */
        int vertex = off == SH_CB0_BASE_VERTEX;
        u32 flags = spv_emit_unary(&c->emit, SPV_OP_BITCAST, c->u32_type, shader_push_read(c, c->dp_push, 0, 2, c->f32_type));
        u32 bit = shader_u32(c, vertex ? SH_PUSH_GPU_BASE_VERTEX : SH_PUSH_GPU_BASE_INSTANCE);
        u32 on = spv_emit_binary(&c->emit, SPV_OP_I_NOT_EQUAL, c->bool_type,
                                 spv_emit_binary(&c->emit, SPV_OP_BITWISE_AND, c->u32_type, flags, bit), c->zero);
        u32 gpu = spv_emit_load(&c->emit, c->u32_type, vertex ? c->dp_base_vertex : c->dp_base_instance);
        word = spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->u32_type, on, gpu, word);
    }
    c->cbuf_seen[at].word = word;
    c->cbuf_seen[at].as_float = 0;
    return at;
}
u32 shader_cbuf_word(DirectCtx* c, u64 w) { return c->cbuf_seen[cbuf_entry(c, w)].word; }
u32 shader_cbuf_read(DirectCtx* c, u64 w) {
    u32 at = cbuf_entry(c, w);
    if (!c->cbuf_seen[at].as_float)
        c->cbuf_seen[at].as_float = shader_cast(c, c->f32_type, c->cbuf_seen[at].word, c->u32_type);
    return c->cbuf_seen[at].as_float;
}
u32 shader_cbuf_read_dynamic(DirectCtx* c, u32 bank, u32 address) {
    if (c->cbb_u64) return cbb_word(c, bank, address);
    u32 four = shader_u32(c, 4);
    u32 two = shader_u32(c, 2);
    u32 three = shader_u32(c, 3);
    u32 element = cbuf_window(c, bank, spv_emit_binary(&c->emit, SPV_OP_SHIFT_RIGHT_LOGICAL, c->u32_type, address, four));
    u32 component =
        spv_emit_binary(&c->emit, SPV_OP_BITWISE_AND, c->u32_type,
                        spv_emit_binary(&c->emit, SPV_OP_SHIFT_RIGHT_LOGICAL, c->u32_type, address, two), three);
    if (cbuf_by_address(c, bank)) return cbuf_address_load(c, bank, element, component);
    return spv_emit_uniform_component(&c->emit, c->cbuf_pointer[bank], c->cbuf[bank], c->zero, element, component,
                                      c->u32_type);
}

/* Logical descriptor indexing does not require a device's dynamic-uniform-buffer indexing feature. Only the
   selected case reads its buffer. The default bank returns zero without an out-of-range descriptor access. */
u32 shader_cbuf_read_bank(DirectCtx* c, u32 first, u32 bank, u32 address) {
    u32 merge = spv_emit_id(&c->emit), other = spv_emit_id(&c->emit);
    u32 literals[18], labels[18], incoming[38], count = 18 - first;
    for (u32 i = 0; i < count; i++) {
        literals[i] = first + i;
        labels[i] = spv_emit_id(&c->emit);
    }
    spv_emit_selection_merge(&c->emit, merge);
    spv_emit_switch_u32(&c->emit, bank, other, literals, labels, count);
    for (u32 i = 0; i < count; i++) {
        spv_emit_label(&c->emit, labels[i]);
        incoming[2 * i] = shader_cbuf_read_dynamic(c, first + i, address);
        incoming[2 * i + 1] = labels[i];
        spv_emit_branch(&c->emit, merge);
    }
    spv_emit_label(&c->emit, other);
    spv_emit_branch(&c->emit, merge);
    incoming[2 * count] = c->zero;
    incoming[2 * count + 1] = other;
    spv_emit_label(&c->emit, merge);
    return spv_emit_op(&c->emit, SPV_OP_PHI, c->u32_type, incoming, 2 * (count + 1));
}

static u32 smap_word(DirectCtx* c, u32 index) {
    u32 pointer = spv_emit_storage_access_u32(&c->emit, c->gbuf_pointer, c->smap, c->zero, index);
    return spv_emit_load(&c->emit, c->u32_type, pointer);
}

u32 shader_gbuf_word_index(DirectCtx* c, int stage, u32 slot, u32 word) {
    /* Compute dispatches bind each guest buffer as one contiguous storage buffer.
       The graphics page table descriptor is not present in their descriptor set. */
    if (stage == ST_CS) return word;
    u32 h = smap_word(c, shader_u32(c, slot));
    u32 no_map = spv_emit_binary(&c->emit, SPV_OP_I_EQUAL, c->bool_type, h, shader_u32(c, 0xffffffffu));
    u32 offset = smap_word(c, shader_u32(c, 16 + slot));
    u32 count = smap_word(c, shader_u32(c, 32 + slot));
    u32 valid = spv_emit_binary(&c->emit, SPV_OP_U_LESS_THAN, c->bool_type, word, count);
    u32 mapped_word = spv_emit_iadd_u32(&c->emit, c->u32_type, word, offset);
    u32 page = spv_emit_binary(&c->emit, SPV_OP_SHIFT_RIGHT_LOGICAL, c->u32_type, mapped_word, shader_u32(c, 10));
    u32 safe_h = spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->u32_type, no_map, c->zero, h);
    u32 safe_page = spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->u32_type, no_map, c->zero, page);
    u32 page_ix = spv_emit_iadd_u32(&c->emit, c->u32_type, safe_h, safe_page);
    u32 mapped_page = smap_word(c, page_ix);
    u32 high = spv_emit_binary(&c->emit, SPV_OP_SHIFT_LEFT_LOGICAL, c->u32_type, mapped_page, shader_u32(c, 10));
    u32 low = spv_emit_binary(&c->emit, SPV_OP_BITWISE_AND, c->u32_type, mapped_word, shader_u32(c, 1023));
    u32 mapped = spv_emit_binary(&c->emit, SPV_OP_BITWISE_OR, c->u32_type, high, low);
    mapped = spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->u32_type, valid, mapped, shader_u32(c, 0xffffffffu));
    return spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->u32_type, no_map, word, mapped);
}

/* word k of the stage's record in the draw's words: their window offset in 16-byte units is x (the vertex stage's) or
   y (the fragment stage's) of the push block's member at SH_PUSH_TEX_WORDS, as shader_direct_table_element reads it */
u32 shader_record_word(DirectCtx* c, u32 k) {
    const u32 at = shader_push_read(c, c->cbw_push, c->words_member, c->cba_fs ? 1 : 0, c->u32_type);
    return spv_emit_uniform_component(&c->emit, c->tbl_words_ptr, c->tbl_words, c->zero,
                                      spv_emit_iadd_u32(&c->emit, c->u32_type, at, shader_u32(c, k / 4)),
                                      shader_u32(c, k & 3), c->u32_type);
}
/* the 64-bit value of two record words, low first */
static u32 record_pair64(DirectCtx* c, u32 k) {
    const u32 t64 = c->gbuf_u64;
    const u32 low = SPV(&c->emit, SPV_OP_U_CONVERT, t64, shader_record_word(c, k));
    const u32 high = SPV(&c->emit, SPV_OP_U_CONVERT, t64, shader_record_word(c, k + 1));
    return SPV(&c->emit, SPV_OP_BITWISE_OR, t64, low,
               SPV(&c->emit, SPV_OP_SHIFT_LEFT_LOGICAL, t64, high, spv_emit_constant64(&c->emit, t64, 32)));
}
/* The pointer to word (an index into the slot, before the atlas's table, SNX_VKB_SMAP) of global buffer slot: in its
   storage buffer, or with gbuf_addr at the slot's address in the record, as sm86_translate.c's gbuf_pointer makes it.
   Robustness doesn't cover addresses: an index at or past the slot's length takes the record's scratch word, where a
   store is dropped, and a load through it reads 0 (shader_gbuf_load), as a descriptor's did */
u32 shader_gbuf_pointer(DirectCtx* c, int stage, u32 slot, u32 word) {
    const u32 index = shader_gbuf_word_index(c, stage, slot, word);
    if (!c->gbuf_addr) return spv_emit_storage_access_u32(&c->emit, c->gbuf_pointer, c->gbuf[slot], c->zero, index);
    const u32 t64 = c->gbuf_u64, rec = 4u * slot;
    const u32 words = spv_emit_binary(&c->emit, SPV_OP_SHIFT_RIGHT_LOGICAL, c->u32_type, shader_record_word(c, rec + 2),
                                      shader_u32(c, 2));
    const u32 inside = spv_emit_binary(&c->emit, SPV_OP_U_LESS_THAN, c->bool_type, index, words);
    const u32 offset = SPV(&c->emit, SPV_OP_SHIFT_LEFT_LOGICAL, t64, SPV(&c->emit, SPV_OP_U_CONVERT, t64, index),
                           spv_emit_constant64(&c->emit, t64, 2));
    const u32 address = SPV(&c->emit, SPV_OP_I_ADD, t64, record_pair64(c, rec), offset);
    const u32 at =
        spv_emit_ternary(&c->emit, SPV_OP_SELECT, t64, inside, address, record_pair64(c, SH_RECORD_SCRATCH));
    const u32 pointer = spv_emit_address_pointer(&c->emit, c->u32_type, at);
    c->gbuf_phys = spv_emit_type_pointer(&c->emit, SPV_STORAGE_PHYSICAL_STORAGE_BUFFER, c->u32_type);
    return pointer;
}
/* a load of a global buffer's word: by address Volatile, for the coherence a descriptor's buffer had, and with the
   alignment it must name. The scratch word reads 0, as robustness gave the descriptor's: it holds what the last
   dropped store left (sm86_translate.c's mem_word_load) */
u32 shader_gbuf_load(DirectCtx* c, u32 pointer) {
    if (!c->gbuf_addr) return spv_emit_load(&c->emit, c->u32_type, pointer);
    const u32 t64 = c->gbuf_u64;
    const u32 past = spv_emit_binary(&c->emit, SPV_OP_I_EQUAL, c->bool_type, spv_emit_pointer_address(&c->emit, t64, pointer),
                                     record_pair64(c, SH_RECORD_SCRATCH));
    return spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->u32_type, past, c->zero,
                            spv_emit_load_aligned(&c->emit, c->u32_type, pointer, 4, 1));
}
void shader_gbuf_store(DirectCtx* c, u32 pointer, u32 value) {
    if (c->gbuf_addr)
        spv_emit_store_aligned(&c->emit, pointer, value, 4, 1);
    else
        spv_emit_store(&c->emit, pointer, value);
}

/* a compute program's store or atomic of bytes bytes at byte offset into global buffer slot, recorded in its write
   log (write_log.c): the renderer lands those bytes and no others */
void shader_log_written(DirectCtx* c, int stage, u32 slot, u32 offset, u32 bytes) {
    if (stage != ST_CS || !c->wlog || !c->wlog_mark[slot]) return;
    shader_wlog_store(&c->emit, c->u32_type, c->bool_type, c->wlog, c->wlog_mark[slot] - 1u, offset, bytes);
}

/* the word an atomic of global buffer slot operates on, and its byte offset into the buffer in *offset */
u32 shader_global_atomic_pointer(DirectCtx* c, int stage, u32 slot, u32 base_off, u32 a, u64 w, u32* offset) {
    u32 base = shader_cbuf_read_dynamic(c, SH_GBUF_BANK(base_off), shader_u32(c, SH_GBUF_OFFSET(base_off)));
    u32 immediate = (u32)((i32)(B(w, 28, 20) << 12) >> 12);
    u32 address = spv_emit_iadd_u32(&c->emit, c->u32_type, reg_read(c, a), shader_u32(c, immediate));
    address = spv_emit_binary(&c->emit, SPV_OP_I_SUB, c->u32_type, address, base);
    *offset = address;
    u32 word = spv_emit_binary(&c->emit, SPV_OP_SHIFT_RIGHT_LOGICAL, c->u32_type, address, shader_u32(c, 2));
    return shader_gbuf_pointer(c, stage, slot, word);
}

u32 shader_shared_atomic_index(DirectCtx* c, u32 a, u64 w, u32 shared_words) {
    i32 relative = (i32)(B(w, 30, 22) << 10) >> 10;
    u32 immediate = shader_u32(c, (u32)(relative * 4));
    u32 address = a == 255 ? immediate : spv_emit_iadd_u32(&c->emit, c->u32_type, reg_read(c, a), immediate);
    return shader_shared_index(
        c, spv_emit_binary(&c->emit, SPV_OP_SHIFT_RIGHT_LOGICAL, c->u32_type, address, shader_u32(c, 2)), shared_words);
}

/* An LDG or STG of whole words whose base register the tracking lost (gb_at's GB_DYNAMIC): as Eden's SPIR-V backend
   does for such an access (DefineGlobalMemoryFunctions), its 64-bit address is compared with each buffer the
   program binds (cbuf 0's descriptor at gbuf_off, address and size), and the buffer that holds it is accessed.
   Without .E (bit 45) the address is the register zero-extended; the 24-bit offset is signed. A load from an address
   in none of them reads 0, and a store there is dropped, where the console would fault. The buffers' sizes are those
   the renderer binds (vk_gbuf_desc: 16 bytes for 0, at most 16 MiB) */
void shader_global_dynamic(DirectCtx* c, int stage, u64 w, int op, const u32* gbuf_off, int ngbuf) {
    u32 a = B(w, 8, 8), d = B(w, 0, 8), words = B(w, 48, 3) == 5 ? 2 : B(w, 48, 3) >= 6 ? 4 : 1, k;
    /* an absolute address (RZ) has an unsigned offset, as Eden reads it */
    i32 offset = a == 255 ? (i32)B(w, 20, 24) : (i32)(B(w, 20, 24) << 8) >> 8;
    u32 lo = reg_read(c, a), hi = B(w, 45, 1) && a < 255 ? reg_read(c, a + 1) : c->zero;
    u32 address = spv_emit_iadd_u32(&c->emit, c->u32_type, lo, shader_u32(c, (u32)offset));
    /* the offset's carry into the high word, or its borrow */
    u32 wrapped = offset < 0 ? spv_emit_binary(&c->emit, SPV_OP_U_LESS_THAN, c->bool_type, lo, address)
                             : spv_emit_binary(&c->emit, SPV_OP_U_LESS_THAN, c->bool_type, address, lo);
    u32 one = shader_u32(c, 1);
    u32 carry = spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->u32_type, wrapped, one, c->zero);
    u32 data[4];
    hi = offset < 0 ? spv_emit_binary(&c->emit, SPV_OP_I_SUB, c->u32_type, hi, carry)
                    : spv_emit_iadd_u32(&c->emit, c->u32_type, hi, carry);
    for (k = 0; k < words; k++) data[k] = op == O_STG ? reg_read(c, d + k) : c->zero;
    if (op == O_LDG)
        for (k = 0; k < words; k++) reg_write(c, d + k, c->zero);
    for (int slot = 0; slot < ngbuf; slot++) {
        u32 then_label, merge_label, base_lo, base_hi, size, relative, borrow, inside;
        u32 bank = SH_GBUF_BANK(gbuf_off[slot]), at = SH_GBUF_OFFSET(gbuf_off[slot]);
        base_lo = shader_cbuf_read_dynamic(c, bank, shader_u32(c, at));
        base_hi = shader_cbuf_read_dynamic(c, bank, shader_u32(c, at + 4));
        /* a bare address has no size beside it: the cap below, of which the renderer binds what is mapped */
        if (shader_gbuf_sized(stage, gbuf_off[slot])) {
            size = shader_cbuf_read_dynamic(c, 0, shader_u32(c, at + 8));
            size = spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->u32_type,
                                    spv_emit_binary(&c->emit, SPV_OP_I_EQUAL, c->bool_type, size, c->zero),
                                    shader_u32(c, 16), size);
        } else
            size = shader_u32(c, 16u << 20);
        size = spv_emit_ternary(
            &c->emit, SPV_OP_SELECT, c->u32_type,
            spv_emit_binary(&c->emit, SPV_OP_U_LESS_THAN, c->bool_type, shader_u32(c, 16u << 20), size),
            shader_u32(c, 16u << 20), size);
        relative = spv_emit_binary(&c->emit, SPV_OP_I_SUB, c->u32_type, address, base_lo);
        borrow = spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->u32_type,
                                  spv_emit_binary(&c->emit, SPV_OP_U_LESS_THAN, c->bool_type, address, base_lo), one,
                                  c->zero);
        /* inside: the high words' difference, less the low words' borrow, is 0, and the low one is under the size
           (each access's words lie within the binding, as the tracked path's do) */
        inside =
            spv_emit_ternary(&c->emit, SPV_OP_SELECT, c->u32_type,
                             spv_emit_binary(&c->emit, SPV_OP_U_LESS_THAN, c->bool_type, relative, size),
                             spv_emit_binary(&c->emit, SPV_OP_I_SUB, c->u32_type,
                                             spv_emit_binary(&c->emit, SPV_OP_I_SUB, c->u32_type, hi, base_hi), borrow),
                             one);
        inside = spv_emit_binary(&c->emit, SPV_OP_I_EQUAL, c->bool_type, inside,
                                 c->zero); /* before the merge, which precedes the branch */
        then_label = spv_emit_id(&c->emit);
        merge_label = spv_emit_id(&c->emit);
        spv_emit_selection_merge(&c->emit, merge_label);
        spv_emit_branch_conditional(&c->emit, inside, then_label, merge_label);
        spv_emit_label(&c->emit, then_label);
        if (op == O_STG) shader_log_written(c, stage, (u32)slot, relative, words * 4);
        for (k = 0; k < words; k++) {
            u32 word = spv_emit_iadd_u32(
                &c->emit, c->u32_type,
                spv_emit_binary(&c->emit, SPV_OP_SHIFT_RIGHT_LOGICAL, c->u32_type, relative, shader_u32(c, 2)),
                shader_u32(c, k));
            u32 ptr = shader_gbuf_pointer(c, stage, (u32)slot, word);
            if (op == O_STG)
                shader_gbuf_store(c, ptr, data[k]);
            else
                reg_write(c, d + k, shader_gbuf_load(c, ptr));
        }
        spv_emit_branch(&c->emit, merge_label);
        spv_emit_label(&c->emit, merge_label);
    }
}

/* A word of shared memory, at its index in the program's own (shader_shared_index's): in the workgroup's array, or where
   it is in a buffer (ShaderInfo.shared_spill), in this block's part of global buffer slot SH_SHARED_SPILL, the block's
   place in the grid (x, then y, then z) times the program's words */
u32 shader_shared_pointer(DirectCtx* c, const Tr* t, u32 index) {
    if (!t->shared_groups)
        return spv_emit_function_element_pointer(&c->emit, t->shared_element_pointer, t->shared_array, index);
    u32 group = spv_emit_load(&c->emit, t->vec3_u32, t->group_input);
    u32 groups = spv_emit_load(&c->emit, t->vec3_u32, t->shared_groups);
    u32 place = spv_emit_vec4_extract(&c->emit, c->u32_type, group, 2);
    for (int k = 1; k >= 0; k--) {
        u32 across = spv_emit_vec4_extract(&c->emit, c->u32_type, groups, (u32)k);
        place = spv_emit_iadd_u32(&c->emit, c->u32_type, spv_emit_vec4_extract(&c->emit, c->u32_type, group, (u32)k),
                                  spv_emit_binary(&c->emit, SPV_OP_I_MUL, c->u32_type, place, across));
    }
    u32 word = spv_emit_iadd_u32(
        &c->emit, c->u32_type,
        spv_emit_binary(&c->emit, SPV_OP_I_MUL, c->u32_type, place, shader_u32(c, t->shared_words)), index);
    return spv_emit_storage_access_u32(&c->emit, t->shared_element_pointer, t->shared_array, c->zero, word);
}
