/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The render target set, clears and draws. The 3D registers name up to 8 color targets (RT_CONTROL at 0x487 maps
   the slots, each target's address, size, format and tiling at 0x200 + 0x10 * index) and a depth target (enabled
   at 0x54E, address at 0x3F8, size at 0x48A, format and tiling at 0x3FA). A dynamic rendering pass stays open while
   draws and clears keep the same set, and ends before anything that copies or transitions images.

   A draw reads the 3D engine's registers for its state. Signed viewport scales and coordinate swizzles map the
   guest's position. Window-origin bit 4 controls triangle facing independently of that mapping. */
#include "common/utilities/bits.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "nx/runtime/options.h"
#include "nx/gpu/gpu.h"
#include "nx/gpu/guest_pools.h"
#include "nx/gpu/maxwell/draw_state.h"
#include "nx/gpu/renderer.h"
#include "nx/gpu/gpu_queue.h"
#include "nx/gpu/shader/shader.h"
#include "nx/gpu/shader/sm86.h"
#include "nx/gpu/shader/advanced_blend_spirv.h"
#include "nx/hle/services/nvdrv.h"
#include "nx/memory/mem.h"
#include "nx/runtime/platform/log.h"
#include "nx/gpu/vk/vk.h"
#include "common/platform/time.h"
#include "nx/gpu/vk/pagespace.h"
#include "nx/gpu/vk/ledger.h"
#include "nx/gpu/vk/pipeline_parts.h"
#include "nx/gpu/vk/descriptors.h"
#include "nx/gpu/vk/cb_dynamic.h"
#include "nx/gpu/vk/descriptor_heaps.h"
#include "nx/gpu/vk/capture.h"
#include "nx/gpu/vk/depth_shadow.h"
#include "nx/gpu/nvn/nvn_blend.h"
#include "nx/gpu/vk/descriptor_key.h"
#include "nx/gpu/vk/indexed_handles.h"
#include "nx/gpu/texture/texconv_modes.glsl"
#include "nx/gpu/texture/descriptor.h"
#include "nx/gpu/vk/draw_texture.h"
#include "nx/gpu/vk/draw_texture_shader.h"
#include "nx/gpu/vk/host_program.h"
#include "nx/gpu/vk/lookup_ways.h"
#include "nx/gpu/vk/pending_pages.h"
#include "nx/gpu/vk/addr_gens.h"
#include "nx/gpu/vk/pool_map.h"
#include "nx/gpu/vk/tess_passthrough.h"
#include "nx/gpu/vk/varying_geometry.h"
#include "nx/gpu/vk/quad_indices.h"
#include "nx/gpu/vk/polygon_edges.h"
#include "nx/gpu/vk/xfb_stores.h"
#include "nx/memory/own.h"
#include "nx/gpu/vk/internal_spv.h"
#include "nx/runtime/platform/tracy.h"
#include "nx/gpu/vk/predraw.h"
#include "nx/gpu/vk/shading_rate.h"

#define vk_uma()              vk_uma_fast()
#define vk_submit_number()    vk_submit_number_fast()
#define vk_frame_id()         vk_frame_id_fast()
#define vk_frame_slot()       vk_frame_slot_fast()
#define vk_cb_begun()         vk_cb_begun_fast()
#define vk_mirror_write_gen() vk_mirror_write_gen_fast()
#define vk_rt_take_gen()      vk_rt_take_gen_fast()
#define vk_pages_written()    vk_pages_written_fast()
#define vk_cbv_wgen()         vk_cbv_wgen_fast()
#define vk_cbv_lands()        vk_cbv_lands_fast()
#define vk_cbv_pend_table()   vk_cbv_pend_table_fast()
#define vk_buf_adds()         vk_buf_adds_fast()
#define vk_compute_adds()     vk_compute_adds_fast()
#define vk_gfx_image_adds()   vk_gfx_image_adds_fast()
#define vk_shader_fold_gen()  vk_shader_fold_gen_fast()
#define vk_ww_now()           vk_ww_now_fast()
#define gpu_mem_generation()  gpu_mem_gen_fast()
#define gmmu_changes()        gmmu_changes_fast()
#define vk_mirror_sync_wrote() vk_mirror_sync_wrote_fast()
#define vk_mirror_events()     vk_mirror_events_fast()
#define vk_cbv_compose_slot    vk_cbv_compose_slot_fast
#define gpu_ds_adjacent()      gpu_ds_adjacent_fast()
#define vk_table_touch(slot)   vk_table_touch_fast(slot)
#define vk_tex_tags()          vk_tex_tags_fast()
#define vk_query_draw(cb, own) vk_query_draw_fast((cb), (own))
#define vk_pool_gpu_same       vk_pool_gpu_same_fast
#define vk_pool_gpu_take       vk_pool_gpu_take_fast
#define vk_pool_gpu_gen()      vk_pool_gpu_gen_fast()
#define vk_pool_gpu_count      vk_pool_gpu_count_fast
#define addr_gens_reads(s)     addr_gens_reads_fast(s)
#define addr_gens_log_head()   addr_gens_log_head_fast()
#define vk_devmem_coherent()   vk_devmem_coherent_fast()
#define vk_mirror_buffer()     vk_mirror_buffer_fast()
#define vk_stage_align()       vk_stage_align_fast()
#define vk_surf_layout(s)             ((s)->layout)
#define vk_descriptor_heaps_forgets() vk_descriptor_heaps_forgets_fast()
#define SURF_WRITES_FAST                                                                                           \
    (VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |                                     \
     VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_WRITE_BIT |                               \
     VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT)
static inline void vk_surf_use_sampled_fast(Surf* s, VkImageLayout layout, int check_pool_map) {
    if (!s->host && s->layout == layout && !(s->access & SURF_WRITES_FAST)) {
        const VkPipelineStageFlags2 st = g_vk.has_unified_layouts && layout == VK_IMAGE_LAYOUT_GENERAL
                                             ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT
                                             : VK_SAMPLED_STAGES;
        const VkAccessFlags2 ac = g_vk.has_unified_layouts && layout == VK_IMAGE_LAYOUT_GENERAL
                                      ? VK_ACCESS_2_MEMORY_READ_BIT
                                      : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        if (!(st & ~s->stage)) {
            s->access |= ac;
            return;
        }
    }
    if ((check_pool_map && !g_spirv_translate.pool_map) || !vk_surf_read_covered(s))
        vk_surf_use(vk_cmd_fast(), s, layout, VK_SAMPLED_STAGES, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
}
static inline void vk_surf_wrote_cont_fast(Surf* s) {
    if (s->in_drawn && s->draw_wseen && s->drawn_at == g_vk_present && !s->take_seen &&
        (s->bl ? s->in_bl : s->in_linear) &&
        ((s->gva >> 63) || (s->ev_bumped && s->ev_reads == addr_gens_reads_fast(ADDR_GENS_WRITE)))) {
        s->wgen = ++g_vk_surf_gen;
        if (!s->is_rt) g_vk_tex_wgen_gen++;
        s->wseq = ++g_vk_surf_wseq;
        s->draw_wseq = s->wseq;
        return;
    }
    vk_surf_wrote_cont(s);
}
static inline int vk_mirror_blind_stamp_fast(VkMirrorBlindStamp* out, u32 epoch, u64 gmmu) {
    if (!g_vk_srv_ready || g_vk_mir_sync_on <= 0) return 0;
    if (g_vk_mir_memo_gmmu != gmmu || g_vk_mir_memo_own != own_adds_fast()) return 0;
    out->gen = g_vk_mir_memo_gen;
    out->epoch = epoch;
    out->reset = atomic_load_explicit(&g_vk_srv_reset, memory_order_relaxed);
    out->events = atomic_load_explicit(&g_vk_srv_events, memory_order_acquire);
    out->clears = atomic_load_explicit(&g_vk_srv_cur_clears, memory_order_acquire);
    return 1;
}
static inline int vk_mirror_blind_stamp_same_fast(const VkMirrorBlindStamp* s, u32 count, u32 epoch, u64 gmmu) {
    if (!g_vk_srv_ready || g_vk_mir_sync_on <= 0) return 0;
    if (atomic_load_explicit(&g_vk_srv_cur_clears, memory_order_acquire) != s->clears ||
        atomic_load_explicit(&g_vk_srv_reset, memory_order_relaxed) != s->reset ||
        atomic_load_explicit(&g_vk_srv_events, memory_order_acquire) != s->events || epoch != s->epoch ||
        g_vk_mir_memo_gen != s->gen || g_vk_mir_memo_gmmu != gmmu || g_vk_mir_memo_own != own_adds_fast())
        return 0;
    g_vk_srv_blind_extra += count;
    return 1;
}
static inline int vk_mirror_blind_update_many_fast(const VkMirrorBlindStamp* s, const u64* gva, const u32* len,
                                                   int* out, u64* out_cpu, u32 n, u32 epoch, u64 gmmu) {
    if (!g_vk_srv_ready || g_vk_mir_sync_on <= 0) return 0;
    if (atomic_load_explicit(&g_vk_srv_cur_clears, memory_order_acquire) != s->clears ||
        atomic_load_explicit(&g_vk_srv_reset, memory_order_relaxed) != s->reset ||
        atomic_load_explicit(&g_vk_srv_events, memory_order_acquire) != s->events || epoch != s->epoch ||
        g_vk_mir_memo_gen != s->gen || g_vk_mir_memo_gmmu != gmmu || g_vk_mir_memo_own != own_adds_fast())
        return 0;
    VkSrvLeaf* _Atomic* const top = atomic_load_explicit(&g_vk_srv, memory_order_acquire);
    if (!top) return 0;
    const u32 gen = s->gen, reset = s->reset;
    const u64 events = s->events;
    u64 last_g = ~0ull;
    const VkSrvLeaf* last_l = NULL;
    u64 n_blind = 0, n_compose = 0, n_asked = 0;
    for (u32 k = 0; k < n; k++) {
        const u64 a = gva[k], lsz = len[k];
        int st = 0;
        if (lsz && !(a >> 40)) {
            const u64 g = a >> 21;
            if (g == ((a + lsz - 1) >> 21)) {
                const VkSrvLeaf* l;
                if (g == last_g)
                    l = last_l;
                else {
                    l = atomic_load_explicit(&top[g], memory_order_acquire);
                    if (l && (l->gen != gen || l->events != events || l->epoch != epoch || l->reset != reset))
                        l = NULL;
                    last_g = g;
                    last_l = l;
                }
                if (l) {
                    const u64 lo = (a >> 12) & (VK_MIR_PAGES - 1), hi = ((a + lsz - 1) >> 12) & (VK_MIR_PAGES - 1);
                    const u64 w0 = lo >> 6, w1 = hi >> 6;
                    if (w0 == w1) {
                        const u64 cnt = hi - lo + 1;
                        const u64 want = (cnt == 64 ? ~0ull : ((1ull << cnt) - 1)) << (lo & 63);
                        if ((atomic_load_explicit(&l->cur[w0], memory_order_relaxed) & want) == want)
                            st = 1;
                        else if ((atomic_load_explicit(&l->span[w0], memory_order_relaxed) & want) == want)
                            st = 2;
                    } else {
                        int cur = 1, ok = 1;
                        for (u64 w = w0; w <= w1; w++) {
                            const u64 base = w * 64;
                            const u64 b0 = lo > base ? lo - base : 0;
                            const u64 b1 = hi + 1 < base + 64 ? hi + 1 - base : 64;
                            const u64 want = (b1 - b0 == 64 ? ~0ull : ((1ull << (b1 - b0)) - 1)) << b0;
                            if (cur && (atomic_load_explicit(&l->cur[w], memory_order_relaxed) & want) != want) cur = 0;
                            if (!cur && (atomic_load_explicit(&l->span[w], memory_order_relaxed) & want) != want) {
                                ok = 0;
                                break;
                            }
                        }
                        if (ok) st = cur ? 1 : 2;
                    }
                }
            }
        }
        out[k] = st;
        if (st == 1) {
            if (out_cpu)
                out_cpu[k] = (last_l && a >= last_l->run_gva && a + lsz <= last_l->run_end) ? (a + last_l->run_delta)
                                                                                             : ~0ull;
            n_blind++;
        } else {
            if (out_cpu) out_cpu[k] = ~0ull;
            if (st == 2)
                n_compose++;
            else
                n_asked++;
        }
    }
    g_vk_srv_blind_extra += n_blind;
    g_vk_srv_compose_extra += n_compose;
    g_vk_srv_asked_extra += n_asked;
    return 1;
}
static inline int vk_mirror_srv_cur_cpu_fast(u64 gva, u64 len, u64 align, u32 epoch, u64 gmmu, u64* cpu) {
    if (!g_vk_srv_ready || g_vk_mir_sync_on <= 0 || !len || len > (2u << 20) || (gva & (align - 1)) || (gva >> 40))
        return 0;
    const u64 g = gva >> 21;
    if (g != ((gva + len - 1) >> 21)) return 0;
    if (g_vk_mir_memo_gmmu != gmmu || g_vk_mir_memo_own != own_adds_fast()) return 0;
    VkSrvLeaf* _Atomic* const top = atomic_load_explicit(&g_vk_srv, memory_order_acquire);
    if (!top) return 0;
    const VkSrvLeaf* const l = atomic_load_explicit(&top[g], memory_order_acquire);
    if (!l || l->gen != g_vk_mir_memo_gen || l->epoch != epoch || l->used_present != g_vk_present ||
        l->events != atomic_load_explicit(&g_vk_srv_events, memory_order_acquire) ||
        l->reset != atomic_load_explicit(&g_vk_srv_reset, memory_order_relaxed) ||
        gva < l->run_gva || gva + len > l->run_end)
        return 0;
    const u64 lo = (gva >> 12) & (VK_MIR_PAGES - 1), hi = ((gva + len - 1) >> 12) & (VK_MIR_PAGES - 1);
    const u64 w0 = lo >> 6, w1 = hi >> 6;
    if (w0 == w1) {
        const u64 cnt = hi - lo + 1;
        const u64 want = (cnt == 64 ? ~0ull : ((1ull << cnt) - 1)) << (lo & 63);
        if ((atomic_load_explicit(&l->cur[w0], memory_order_relaxed) & want) != want) return 0;
    } else {
        for (u64 w = w0; w <= w1; w++) {
            const u64 base = w * 64;
            const u64 b0 = lo > base ? lo - base : 0;
            const u64 b1 = hi + 1 < base + 64 ? hi + 1 - base : 64;
            const u64 want = (b1 - b0 == 64 ? ~0ull : ((1ull << (b1 - b0)) - 1)) << b0;
            if ((atomic_load_explicit(&l->cur[w], memory_order_relaxed) & want) != want) return 0;
        }
    }
    *cpu = gva + l->run_delta;
    return 1;
}
#define vk_surf_wrote_cont(s) vk_surf_wrote_cont_fast(s)
#define vk_surf_layout(s)     ((s)->layout)

/* The per-draw memos of a thread that sets up draws: an entry of each for each slot (RC_SLOTS), and the slot this thread
   uses (t_rc). Every thread uses slot 0 */
#define RC_SLOTS VK_RC_SLOTS
_Thread_local u32 g_vk_slot;
#define t_rc g_vk_slot
/* The small staging writes of the draws (the per-draw block, the texture table's words, inline constants and the
   rest) out of a block of each thread's own (t_rc), STAGE_ARENA_BYTES taken from the frame's ring at a time. A
   block holds while its frame and its submission do: the ring's chunk lives for the frame, and the submission flushes
   the bytes handed out of the chunk, the block's whole range among them. Requests past STAGE_ARENA_MAX, or of an alignment past
   the ring's own, go to vk_stage as before */
#define STAGE_ARENA_BYTES 16384u
#define STAGE_ARENA_MAX   4096u
typedef struct {
    u8* p; /* the block's bytes, NULL for none */
    VkBuffer b;
    u64 base, used; /* the block's offset in b, and the bytes handed out of it */
    u64 frame, sub; /* the frame (vk_frame_id) and submission (vk_submit_number) it was taken in */
} StageArena;
static StageArena g_stage_arena[RC_SLOTS];
static u8* stage_small(u64 size, u64 align, VkBuffer* buf, u64* off) {
    const u64 ring_align = vk_stage_align();
    if (size > STAGE_ARENA_MAX || align > ring_align || (align & (align - 1)))
        return vk_stage(size, align, buf, off);
    if (align < 16) align = 16; /* as the ring's own (ring_take) */
    StageArena* a = &g_stage_arena[t_rc];
    const u64 frame = vk_frame_id(), sub = vk_submit_number();
    u64 at = (a->base + a->used + align - 1) & ~(align - 1);
    if (!a->p || a->frame != frame || a->sub != sub || at + size > a->base + STAGE_ARENA_BYTES) {
        VkBuffer b;
        u64 o;
        u8* p = vk_stage(STAGE_ARENA_BYTES, ring_align, &b, &o);
        if (!p) {
            a->p = NULL;
            return NULL;
        }
        /* the submission number after the take: a take that submitted (a full ring) starts the block in the new one */
        *a = (StageArena){.p = p, .b = b, .base = o, .frame = vk_frame_id(), .sub = vk_submit_number()};
        at = o;
    }
    a->used = at + size - a->base;
    *buf = a->b;
    *off = at;
    return a->p + (at - a->base);
}
#undef vk_stage
#define vk_stage stage_small
static struct {
    Surf* rt[8];
    Surf* zt;
    u32 n; /* color slots up to the last bound one */
    VkExtent2D ext;
    int open;
    int srgb_write;
    int zt_ro; /* the depth target is read-only in this pass: draws also sample it */
    /* feedback loops (feedback_order): the color slots in ATTACHMENT_FEEDBACK_LOOP_OPTIMAL, those of them written
       since the pass began or its last barrier, and those sampled since then. due_*: those of them written or sampled
       before the guest's last fragment barrier (vk_render_fragment_barrier), which a draw must see ordered */
    u32 fb, fb_written, fb_read, due_written, due_read;
    /* A pass is begun (vkCmdBeginRendering) only when its first command is recorded (rp_record): a clear of whole
       attachments before that is the pass's load op (vk_render_clear), as a discard is (vk_render_discard). Its
       attachments, with the load ops it begins with, and its layers */
    int begun;
    int clears; /* a load op clears: the pass is begun even with nothing drawn */
    VkRenderingAttachmentInfo ca[8], za, zs;
    u32 layers;
    /* the shading rate attachment (shading_rate.c, VK_VRS_KHR), VK_NULL_HANDLE for none. rate_want: what the next
       render_begin gives the pass, a draw's id (DrawCall.shading_rate), or RATE_KEEP for the open pass's own */
    VkImageView rate;
    u32 rate_want;
} g_rp[RC_SLOTS] = {{.rate_want = ~0u}};
static_assert(RC_SLOTS == 1, "g_rp's initializer has an entry for each slot");
#define RATE_KEEP ~0u
u64 g_vk_fb_draws, g_vk_fb_barriers, g_vk_fb_restarts, g_vk_rt_copies;
u64 g_vk_passes, g_vk_clear_cmds, g_vk_clear_loads, g_vk_dontcare_loads;

/* the open pass begun, for a command recorded in it */
static void rp_record(void) {
    if (!g_rp[t_rc].open || g_rp[t_rc].begun) return;
    VkCommandBuffer cb = vk_cmd();
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                          .renderArea = {{0, 0}, g_rp[t_rc].ext},
                          .layerCount = g_rp[t_rc].layers,
                          .colorAttachmentCount = g_rp[t_rc].n,
                          .pColorAttachments = g_rp[t_rc].ca,
                          .pDepthAttachment = g_rp[t_rc].zt ? &g_rp[t_rc].za : NULL,
                          .pStencilAttachment = g_rp[t_rc].zt && g_rp[t_rc].zt->f.stencil ? &g_rp[t_rc].zs : NULL};
    VkRenderingFragmentShadingRateAttachmentInfoKHR rate = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR,
        .imageView = g_rp[t_rc].rate,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .shadingRateAttachmentTexelSize = g_vk.vrs_texel};
    if (g_rp[t_rc].rate) ri.pNext = &rate;
    vk_cbv_mirror_copy(cb); /* the inline constant buffer words written since the last pass, outside it */
    vk_predraw_pass_begin(cb);
    /* the renderer thread's passes alone are timed: gpuprof holds one open pass (g_in_pass) */
    if (!t_rc) vk_gpuprof_pass_begin(cb, g_rp[t_rc].n ? g_rp[t_rc].rt[0] : NULL, g_rp[t_rc].zt);
    { /* lab probe: an attachment smaller than the pass, or a view that is no longer its surface's */
        static _Atomic u32 lab_n;
        for (u32 i = 0; i <= g_rp[t_rc].n; i++) {
            const Surf* a = i < g_rp[t_rc].n ? g_rp[t_rc].rt[i] : g_rp[t_rc].zt;
            if (!a) continue;
            VkImageView v = i < g_rp[t_rc].n ? g_rp[t_rc].ca[i].imageView : g_rp[t_rc].za.imageView;
            int small = a->sw < ri.renderArea.extent.width || a->sh < ri.renderArea.extent.height;
            if ((small || v != a->att) && atomic_fetch_add_explicit(&lab_n, 1, memory_order_relaxed) < 40)
                LOG("lab: pass %ux%u, attachment %u (%s) at %llx is %ux%u (guest %ux%u, format %d)%s\n",
                    ri.renderArea.extent.width, ri.renderArea.extent.height, i, i < g_rp[t_rc].n ? "color" : "depth",
                    (unsigned long long)a->gva, a->sw, a->sh, a->w, a->h, (int)a->f.vk,
                    v != a->att ? ", and its view is not the surface's own now" : "");
        }
    }
    rec_CmdBeginRendering(cb, &ri);
    g_rp[t_rc].begun = 1;
    g_vk_passes++;
    const VkRenderingAttachmentInfo* att[10] = {ri.pDepthAttachment, ri.pStencilAttachment};
    for (u32 i = 0; i < g_rp[t_rc].n; i++) att[2 + i] = g_rp[t_rc].rt[i] ? &g_rp[t_rc].ca[i] : NULL;
    for (u32 i = 0; i < 2 + g_rp[t_rc].n; i++) {
        g_vk_clear_loads += att[i] && att[i]->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;
        g_vk_dontcare_loads += att[i] && att[i]->loadOp == VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    }
}

/* the passes ended since the last stats, by the call site that ended them (a site is its file's literal and a line),
   under the GPU thread as vk_render_end_at is */
#define PASS_SITES 64
static VkSite g_pass_ends[PASS_SITES];
static void pass_end_count(const char* file, int line) { vk_site_add(g_pass_ends, PASS_SITES, file, line, 0); }
void vk_pass_ends_log(void) {
    u64 total = 0, n, ns;
    const VkSite* p;
    for (u32 i = 0; i < PASS_SITES && g_pass_ends[i].file; i++) total += g_pass_ends[i].n;
    if (!total) return;
    for (u32 k = 0; k < 8 && (p = vk_site_take(g_pass_ends, PASS_SITES, &n, &ns)); k++) {
        const char* f = strrchr(p->file, '/');
        LOG("vulkan:   %llu passes (%.0f%%) ended at %s:%d\n", (unsigned long long)n, 100.0 * (double)n / (double)total,
            f ? f + 1 : p->file, p->line);
    }
    while (vk_site_take(g_pass_ends, PASS_SITES, &n, &ns)) {} /* the rest, zeroed */
}

int vk_render_begun(void) { return g_rp[t_rc].open && (g_rp[t_rc].begun || g_rp[t_rc].clears); }
void vk_render_end_at(const char* file, int line) {
    if (!g_rp[t_rc].open) return;
    if (g_rp[t_rc].clears) rp_record(); /* clears with nothing drawn after them still clear */
    g_rp[t_rc].open = 0;
    if (!g_rp[t_rc].begun) { /* nothing was recorded in it: its load and store would change nothing */
        SNX_ZONE_T(z_skip, "vk pass skip: nothing recorded", "nothing was recorded: no load or store");
        SNX_PLOT("vk pipe pass skipped", 1);
        return;
    }
    g_rp[t_rc].begun = 0;
    pass_end_count(file, line);
    VkCommandBuffer cb = vk_cmd();
    vk_query_pass_end(cb); /* a query begun in the pass ends in it */
    rec_CmdEndRendering(cb);
    vk_gpuprof_pass_end(cb);
}
/* the load op of an attachment s: its contents don't matter when they are undefined (never drawn, or new memory
   over it: surface.c vk_rt_reload) or discarded with nothing written since. undefined: s's layout before the pass */
static VkAttachmentLoadOp load_op(Surf* s, int undefined) {
    int discarded = s->discarded && s->discard_wseq == s->wseq;
    s->discarded = 0;
    return undefined || discarded ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD;
}

/* draw_state_check=1: the kept path is compared with the draw's own resolve */
static int state_check(void) { return g_settings.draw_state_check; }
static _Thread_local u32 g_draw_depth; /* render_draw's: 1 in a draw of the guest's, more in one within it */
/* The renderer thread's phases of a guest draw, in counter ticks (__builtin_readcyclecounter), for the stats line:
   the resolve (to resolved:), the setup up to the binds, and the binds and the record. By class: 0 a draw resolved
   in full, 1 one that took the kept resolve. at: this draw's stamps, 0 for none */
static _Thread_local struct {
    u64 at[4]; /* entry, resolved, binds */
    u64 n[2], resolve[2], setup[2], binds[2];
    int cls;
    u64 tsc0, ns0;
    /* the setup's parts (class 0 only): vertex buffers, storage, stage sets, the rest to the binds; marks of this
       draw, 0 where it didn't come there */
    u64 m_vb, m_st, m_sets;
    u64 vb, st, sets, rest, nparts;
    /* the binds' parts (class 0): marks after the pipeline and sets, after the vertex buffers and dynamic state, after
       the push constants, after the draw command; their sums, and the rest to the end */
    u64 bm[4], bsum[5], bn;
    /* the key table's lookups by their end (a hit, a stale entry, no entry) and the keys made in full: ticks, count */
    u64 fkt[4], fkn[4];
    /* the lookup gate: ticks inside the stage sets of the guest's draws (in_sets) in each of cb_get, tex_resolve,
       tex_bind_view, tex_bind_sampler, desc_set_cached, and the pass's begin; the draws counted */
    int in_sets;
    u64 lk[7], lk_n; /* lk[6]: desc_set_cached's key build alone */
    /* the resolve's parts (class 0): marks after the entry's find and the kept resolve's check, after the shaders,
       before and after fs_key; their sums, and the rest (the fragment variant, the pipeline key) to the setup. in_fk:
       inside fs_key, whose tex_resolve ticks go to fk_tex */
    u64 rm[4], rsum[5], rn, fk_tex;
    int in_fk;
    /* the find's parts (class 0): marks at render_draw_main's start (after the continuation's try), before and after
       draw_find; and inside draw_find (in_find), this draw's ticks in the key's make, in draw_holds, and in its code
       check and its shader checks. Their sums over the draws of rsum */
    u64 fm[3], fsum[4], f_d[4], f_sum[4];
    int in_find;
    /* the stage sets' parts, over all stage sets of the guest's draws: constants, storage, textures, the set */
    u64 ss_m[3], ss_n, ss[4];
    /* D2's runs: draws in a row with the same pipeline and sets in one pass (strict), and with the same pipeline in
       one pass (loose, what D1 could add): the open run's key and length, and the histograms 1, 2-3, 4-7, 8+ */
    u64 key[8], loose[3], run, lrun, hist[4], lhist[4], hdraws[4], lhdraws[4];
} g_ph;
static void run_close(u64 len, u64* hist, u64* draws) {
    if (!len) return;
    const int b = len >= 8 ? 3 : len >= 4 ? 2 : len >= 2 ? 1 : 0;
    hist[b]++;
    draws[b] += len;
}
/* the draw phases' clock: 0 where the draw_timing setting is off, so that a phase sums nothing and costs no read */
static u64 ph_now(void) { return g_settings.draw_timing ? __builtin_readcyclecounter() : 0; }
/* The batch probe: the guest's draws in batches that a worker could set up alone, by three rules: (a) any record that
   is not a draw, or a new pass, ends a batch; (b) as (a), but a constant buffer write doesn't; (c) only a new pass
   does. For (b): the batches that sample a target an earlier batch of the present wrote (dependent), and those with a
   draw that missed a memo (a shared cache's miss) */
static struct {
    u64 last_all, last_cb, last_pass, frame;
    u64 batch[3], len[3];      /* each rule's open batch: its number and its draws */
    int dep, miss;             /* rule (b)'s open batch */
    u64 nb[3], nd[3], big[3];  /* closed batches, their draws, the draws of those of 16 or more */
    u64 dep_b, dep_d, miss_b, miss_d;
} g_bp;
static void bp_close(int k) {
    if (!g_bp.len[k]) return;
    g_bp.nb[k]++;
    g_bp.nd[k] += g_bp.len[k];
    if (g_bp.len[k] >= 16) g_bp.big[k] += g_bp.len[k];
    if (k == 1) {
        if (g_bp.dep) g_bp.dep_b++, g_bp.dep_d += g_bp.len[k];
        if (g_bp.miss) g_bp.miss_b++, g_bp.miss_d += g_bp.len[k];
        g_bp.dep = g_bp.miss = 0;
    }
    g_bp.len[k] = 0;
    g_bp.batch[k]++;
}
/* a guest draw begins: which batches it ends */
static void bp_draw(void) {
    if (!g_settings.draw_timing) return;
    u64 all, cb;
    gq_seq(&all, &cb);
    const u64 records = all - g_bp.last_all, cbw = cb - g_bp.last_cb;
    const int pass = g_vk_passes != g_bp.last_pass, frame = g_vk_present != g_bp.frame;
    g_bp.last_all = all, g_bp.last_cb = cb, g_bp.last_pass = g_vk_passes;
    if (frame) {
        g_bp.frame = g_vk_present;
        for (int k = 0; k < 3; k++) bp_close(k);
    }
    if (pass || records > 1) bp_close(0);
    if (pass || records - cbw > 1) bp_close(1);
    if (pass) bp_close(2);
    for (int k = 0; k < 3; k++) g_bp.len[k]++;
}
/* the draw samples s, or writes it */
static void bp_sampled(const Surf* s) {
    if (!g_settings.draw_timing) return;
    if (s && s->probe_frame == g_bp.frame && s->probe_batch != g_bp.batch[1]) g_bp.dep = 1;
}
static void bp_wrote(Surf* s) {
    if (!g_settings.draw_timing || !s) return;
    s->probe_frame = g_bp.frame;
    s->probe_batch = g_bp.batch[1];
}
static void bp_log(void) {
    if (!g_bp.nb[0]) return;
    static const char* const rule[3] = {"any record that is not a draw or a pass ends one",
                                        "constant buffer writes don't", "only a pass does"};
    for (int k = 0; k < 3; k++)
        LOG("vulkan: batch probe, %s: %llu batches, %.2f draws each, %.1f%% of the draws in batches of 16 or more\n",
            rule[k], (unsigned long long)g_bp.nb[k], g_bp.nb[k] ? (double)g_bp.nd[k] / (double)g_bp.nb[k] : 0,
            g_bp.nd[k] ? 100.0 * (double)g_bp.big[k] / (double)g_bp.nd[k] : 0);
    LOG("vulkan: batch probe, constant buffer writes inside: %llu batches (%.1f%% of the draws) sample a target an "
        "earlier batch of the present wrote; %llu (%.1f%% of the draws) have a draw that missed a memo\n",
        (unsigned long long)g_bp.dep_b, g_bp.nd[1] ? 100.0 * (double)g_bp.dep_d / (double)g_bp.nd[1] : 0,
        (unsigned long long)g_bp.miss_b, g_bp.nd[1] ? 100.0 * (double)g_bp.miss_d / (double)g_bp.nd[1] : 0);
    memset(g_bp.nb, 0, sizeof g_bp.nb);
    memset(g_bp.nd, 0, sizeof g_bp.nd);
    memset(g_bp.big, 0, sizeof g_bp.big);
    g_bp.dep_b = g_bp.dep_d = g_bp.miss_b = g_bp.miss_d = 0;
}
/* The targets a draw slot's lookups noted a read of in this present (vk_rt_note_read), while the GPU-side writes and
   the surface table stayed the same: a repeat touches nothing, as read_targets' memo below finds. Targets alone: a texture that isn't one can go on the ended list during the present
   (vk_mem_trim), which a note takes it off. One put aside is noted each time (rt_aside_check) */
#define NOTED_N 16
static struct {
    Surf* s[NOTED_N];
    u64 gen;
    u32 present, epoch, n;
} g_noted[RC_SLOTS];
static void note_read(Surf* t) {
    if (!t) return;
    if (!t->is_rt) {
        vk_rt_note_read(t);
        return;
    }
    typeof(g_noted[0])* const m = &g_noted[t_rc];
    const u64 mg = gpu_mem_generation(); /* before the check: a write during it makes the next read check again */
    const u32 epoch = atomic_load_explicit(&g_vk_surf_epoch, memory_order_relaxed);
    if (m->present != g_vk_present || m->gen != mg || m->epoch != epoch) {
        m->present = g_vk_present;
        m->gen = mg;
        m->epoch = epoch;
        m->n = 0;
    }
    for (u32 i = 0; i < m->n && i < NOTED_N; i++)
        if (m->s[i] == t) return;
    vk_rt_note_read(t);
    if (!t->aside) m->s[m->n++ % NOTED_N] = t;
}
/* The targets read_targets found last, kept while their group's generation (DsState.gen[DS_TARGETS], a new one
   whenever DsTargets' bytes change, from one count for every owner) and the surface table (g_vk_surf_epoch) stay the
   same: most draws draw where the one before did, and each found its targets again through the surface table. Each
   kept target still gets the read check its lookup makes (vk_rt_note_read), once a present while guest memory has no
   GPU-side write since it was made (noted): a repeat touches nothing, as the surface is touched for the present
   already and its memory is unchanged. A set where a lookup found nothing isn't kept, so it is tried again */
typedef struct {
    u64 gen; /* 0: nothing kept */
    u64 noted_gen; /* gpu_mem_generation() before the last read checks of the kept set, in present noted_present */
    u32 noted_present, noted; /* noted: those checks were made and none of the set was put aside */
    u32 epoch, n;
    Surf *rt[8], *zt;
} TargetsMemo;
static TargetsMemo g_targets[RC_SLOTS];
u64 g_vk_targets_kept;
/* the surfaces of the targets ds names, without opening anything: a multisampled one's pixels are its samples
   (DsSurf's sizes) by its sample layout's block */
/* the reads of the kept targets (read_targets' memo, the kept resolve) noted: once a present while guest memory has
   no GPU-side write since (g_targets' noted) */
static void targets_note(Surf* const* rt, Surf* zt) {
    g_vk_targets_kept++;
    const u64 mg = gpu_mem_generation(); /* before the checks: a write during them makes the next draw check again */
    if (g_targets[t_rc].noted && g_targets[t_rc].noted_present == g_vk_present && g_targets[t_rc].noted_gen == mg)
        return;
    int aside = 0;
    for (u32 i = 0; i < 8; i++)
        if (rt[i]) {
            vk_rt_note_read(rt[i]);
            aside |= rt[i]->aside;
        }
    if (zt) {
        vk_rt_note_read(zt);
        aside |= zt->aside;
    }
    g_targets[t_rc].noted = !aside; /* one put aside is checked at each draw (rt_aside_check) */
    g_targets[t_rc].noted_present = g_vk_present;
    g_targets[t_rc].noted_gen = mg;
}
static void read_targets(const DsState* ds, Surf** rt, Surf** zt, u32* n) {
    const DsTargets* tg = &ds->tgt;
    u64 gen = ds->gen[DS_TARGETS];
    if (gen && g_targets[t_rc].gen == gen &&
        g_targets[t_rc].epoch == atomic_load_explicit(&g_vk_surf_epoch, memory_order_relaxed)) {
        memcpy(rt, g_targets[t_rc].rt, sizeof g_targets[t_rc].rt);
        *zt = g_targets[t_rc].zt;
        *n = g_targets[t_rc].n;
        targets_note(rt, *zt);
        return;
    }
    if (g_draw_depth == 1) g_bp.miss = 1; /* the batch probe: a lookup of the surface table */
    int found = 1; /* every lookup made found its target */
    u32 lx = ds_msaa_log2_x(tg->msaa), ly = ds_msaa_log2_y(tg->msaa);
    *n = 0;
    for (u32 i = 0; i < 8; i++) {
        rt[i] = NULL;
        if (i >= tg->count) continue;
        const DsSurf* t = &tg->color[i];
        u64 a = t->gva;
        if (a && t->width && t->height && t->format) {
            /* a pitch-linear target (bit 12 of the memory layout) holds its row pitch in bytes where the width is */
            u32 bpp = vk_rt_format(t->format).bpp, linear = (t->mem >> 12) & 1, w = linear ? t->width / bpp : t->width;
            /* COLOR_TARGET_THIRD_DIMENSION names the number of renderable array slices, or a volume's depth when the
               memory word's THIRD_DIMENSION_CONTROL (bit 16, NVIDIA's clb197.h) says so: its slices are then GOB
               slices of a 3D surface, and the array pitch says nothing. One game's 64x64x64 light volume taken as 64
               layers its 1 MiB array pitch apart covered 63 MiB of other memory. Vertex shaders may select one with
               their layer output (the color LUT passes render all slices in one draw). */
            u32 layers = t->layers;
            if (!layers || layers > g_vk.props.limits.maxImageArrayLayers) layers = 1;
            if (w >> lx && t->height >> ly) {
                rt[i] = vk_rt_array(a, w >> lx, t->height >> ly, t->format, t->mem, linear ? t->width : w * bpp, layers,
                                    t->layer_stride, (t->mem >> 16) & 1, tg->msaa);
                if (!rt[i]) found = 0;
            }
            if (rt[i]) *n = i + 1;
        }
    }
    *zt = NULL;
    const DsSurf* z = &tg->depth;
    u32 depth_msaa = ds_depth_msaa(tg), zx = ds_msaa_log2_x(depth_msaa), zy = ds_msaa_log2_y(depth_msaa);
    if (z->gva && z->width >> zx && z->height >> zy) {
        u32 layers = z->layers;
        if (!layers || layers > g_vk.props.limits.maxImageArrayLayers) layers = 1;
        *zt =
            vk_zt_array(z->gva, z->width >> zx, z->height >> zy, z->format, z->mem, layers, z->layer_stride, depth_msaa);
        if (!*zt) found = 0;
    }
    g_targets[t_rc].gen = found ? gen : 0;
    g_targets[t_rc].noted = 0; /* the lookups made their own checks: the next kept draw makes the set's */
    /* the table as these lookups left it: one that made a target is kept the next time */
    g_targets[t_rc].epoch = atomic_load_explicit(&g_vk_surf_epoch, memory_order_relaxed);
    g_targets[t_rc].n = *n;
    memcpy(g_targets[t_rc].rt, rt, sizeof g_targets[t_rc].rt);
    g_targets[t_rc].zt = *zt;
}

/* the size the targets rt (n of them) and zt have in common */
static VkExtent2D target_extent(Surf* const* rt, const Surf* zt, u32 n) {
    VkExtent2D ext = {~0u, ~0u};
    for (u32 i = 0; i < n; i++)
        if (rt[i]) {
            if (vk_surf_view_w(rt[i]) < ext.width) ext.width = vk_surf_view_w(rt[i]);
            if (vk_surf_view_h(rt[i]) < ext.height) ext.height = vk_surf_view_h(rt[i]);
        }
    if (zt) {
        if (vk_surf_view_w(zt) < ext.width) ext.width = vk_surf_view_w(zt);
        if (vk_surf_view_h(zt) < ext.height) ext.height = vk_surf_view_h(zt);
    }
    return ext;
}
/* async_pipelines skips a draw whose pipeline a worker still makes, and a skipped draw comes back only where a later
   frame draws the target over again. A target drawn once and kept (a menu's layers, sampled after) kept the hole for
   good: a racing game's character select lost its background, its text and its cards' fill. So a draw is skipped only
   into targets the game regenerates every frame (redraw.h): drawn SNX_VK_REDRAW_FRAMES frames in a row and cleared
   whole this frame, a color target also where the pass's depth target was (a scene drawn over a cleared depth). Into
   any other the draw waits for its pipeline, as without async_pipelines, and so does a pass with no target */
/* a test's: on, every target counts as one the game regenerates every frame (vk_async_every) */
static int g_async_every;
void vk_async_every(int on) { g_async_every = on; }
static int target_skippable(const Surf* s, int depth_cleared) {
    if (g_async_every) return 1;
    return snx_vk_redraw_run(&s->redraw, g_vk_present) >= SNX_VK_REDRAW_FRAMES &&
           (depth_cleared || snx_vk_redraw_cleared_now(&s->redraw, g_vk_present));
}
static int targets_skippable(Surf* const* rt, u32 n, const Surf* zt) {
    int any = zt != NULL, depth_cleared = zt && snx_vk_redraw_cleared_now(&zt->redraw, g_vk_present);
    if (zt && !target_skippable(zt, 0)) return 0;
    for (u32 i = 0; i < n; i++) {
        if (!rt[i]) continue;
        any = 1;
        if (!target_skippable(rt[i], depth_cleared)) return 0;
    }
    return any;
}
/* what the recording thread was last told (rec_async_pass): told again only where a draw's answer differs */
static int g_async_told[RC_SLOTS]; /* for each slot: each thread's commands tell their own */
static void async_tell(int may_skip) {
    if (may_skip == g_async_told[t_rc]) return;
    rec_async_pass(vk_cmd(), may_skip);
    g_async_told[t_rc] = may_skip;
}

/* opens a rendering pass on these targets (begun at its first command: rp_record), or keeps the open one if it is the
   same set. zt_ro: the depth target is
   bound read-only, so draws can sample it too (soft particles test against depth they also read). fb: color slots the
   draw samples, which the pass needs in ATTACHMENT_FEEDBACK_LOOP_OPTIMAL (feedback_order). area: the render area when no
   attachment has a surface (a draw's color targets all sampled and none written, render_draw), the targets' the guest
   bound */
static int render_begin(Surf** rt, Surf* zt, u32 n, int zt_ro, int srgb_write, u32 fb, VkExtent2D area) {
    SNX_ZONE_V(z, "vk render begin", 2); /* 2 a new pass, 1 the open pass reused, 0 none opened */
    srgb_write = !!srgb_write;
    if (!n && !zt) {
        SNX_ZONE_VALUE(z, 0);
        SNX_ZONE_T(z_skip, "vk pass skip: no target", "no color or depth target");
        SNX_PLOT("vk pipe pass skipped", 1);
        return 0;
    }
    if (!zt) zt_ro = 0;
    int same = g_rp[t_rc].open && g_rp[t_rc].n == n && g_rp[t_rc].zt == zt && g_rp[t_rc].zt_ro == zt_ro && g_rp[t_rc].srgb_write == srgb_write &&
               !memcmp(g_rp[t_rc].rt, rt, sizeof g_rp[t_rc].rt);
    /* a draw's shading rate attachment: one the pass doesn't have begins another. It must cover the open pass's size
       (the same targets), or else the area, which the new pass's size is no larger than */
    VkImageView rate = g_rp[t_rc].rate_want == RATE_KEEP ? (same ? g_rp[t_rc].rate : VK_NULL_HANDLE)
                       : vk_vrs_attachment(g_rp[t_rc].rate_want, same ? g_rp[t_rc].ext : area);
    if (same && rate != g_rp[t_rc].rate) same = 0;
    if (same && !(fb & ~g_rp[t_rc].fb)) {
        SNX_ZONE_VALUE(z, 1);
        return 1; /* the open pass serves: no new attachments or feedback slots */
    }
    if (same) g_vk_fb_restarts++; /* only a target's layout changes */
    /* the targets of the pass that ends here, which the new pass doesn't draw: their corners that draws read are
       copied now, outside a pass, and not in the pass of the draw that reads one (vk_rt_corners_refresh) */
    u32 ended_n = 0;
    Surf* ended[9];
    if (g_rp[0].open) {
        for (u32 i = 0; i <= g_rp[0].n; i++) {
            Surf* e = i < g_rp[0].n ? g_rp[0].rt[i] : g_rp[0].zt;
            int kept = !e || e == zt;
            for (u32 j = 0; j < n && !kept; j++) kept = rt[j] == e;
            if (!kept && e->crop) ended[ended_n++] = e;
        }
    }
    vk_render_end();
    for (u32 i = 0; i < ended_n; i++) vk_rt_corners_refresh(ended[i]);
    VkCommandBuffer cb = vk_cmd();
    vk_surf_written_flush(cb, rt, n, zt); /* the barriers at the writer, outside the pass (writer_barriers) */
    for (u32 i = 0; i < n; i++)
        if (rt[i]) snx_vk_redraw_seen(&rt[i]->redraw, g_vk_present);
    if (zt) snx_vk_redraw_seen(&zt->redraw, g_vk_present);
    u32 loops = 0;
    VkRenderingAttachmentInfo ca[8];
    VkExtent2D ext = {~0u, ~0u};
    vk_surf_batch_begin(); /* the targets' barriers in one call */
    for (u32 i = 0; i < n; i++) {
        ca[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                                            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                            .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        if (!rt[i]) continue;
        int undefined = vk_surf_layout(rt[i]) == VK_IMAGE_LAYOUT_UNDEFINED;
        /* a target left in the feedback-loop layout stays in it: draws keep sampling the same targets pass after pass,
           and moving it back would end the next such pass at its first feedback draw */
        int loop = g_vk.has_feedback &&
                   ((fb >> i & 1) || vk_surf_layout(rt[i]) == VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT);
        VkImageLayout layout =
            loop ? VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT : VK_LAYOUT(COLOR_ATTACHMENT_OPTIMAL);
        /* the fragment shader's reads are in the barrier's second scope, so the pass begins with every earlier write
           visible to them */
        vk_surf_use(cb, rt[i], layout,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                        (loop ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT : 0),
                    VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                        (loop ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : 0));
        ca[i].imageView = vk_rt_attachment(rt[i], srgb_write);
        if (!ca[i].imageView) {
            SNX_ZONE_VALUE(z, 0);
            SNX_ZONE_T(z_skip, "vk pass skip: no attachment view", "a color target has no attachment view");
            SNX_PLOT("vk pipe pass skipped", 1);
            vk_surf_batch_end();
            return 0;
        }
        ca[i].imageLayout = layout;
        ca[i].loadOp = load_op(rt[i], undefined);
        if (loop) loops |= 1u << i;
        if (vk_surf_view_w(rt[i]) < ext.width) ext.width = vk_surf_view_w(rt[i]);
        if (vk_surf_view_h(rt[i]) < ext.height) ext.height = vk_surf_view_h(rt[i]);
    }
    VkRenderingAttachmentInfo za = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkImageLayout zl =
        zt_ro ? VK_LAYOUT(DEPTH_STENCIL_READ_ONLY_OPTIMAL) : VK_LAYOUT(DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    /* a read-only depth target keeps its contents: a store would write it at the end of the pass, which the read
       access vk_surf_use records doesn't cover, and the next barrier wouldn't wait for it */
    if (zt_ro) za.storeOp = VK_ATTACHMENT_STORE_OP_NONE;
    if (zt) {
        int undefined = vk_surf_layout(zt) == VK_IMAGE_LAYOUT_UNDEFINED;
        if (zt_ro)
            vk_surf_use(cb, zt, zl,
                        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                            VK_SAMPLED_STAGES,
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        else
            vk_surf_use(cb, zt, zl,
                        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        za.imageView = zt->att;
        za.imageLayout = zl;
        za.loadOp = load_op(zt, undefined);
        if (vk_surf_view_w(zt) < ext.width) ext.width = vk_surf_view_w(zt);
        if (vk_surf_view_h(zt) < ext.height) ext.height = vk_surf_view_h(zt);
    }
    vk_surf_batch_end();
    if (ext.width == ~0u) ext = area; /* nothing bound with a surface: the bound targets' size */
    if (ext.width > area.width) ext.width = area.width;
    if (ext.height > area.height) ext.height = area.height;
    u32 layers = ~0u;
    for (u32 i = 0; i < n; i++)
        if (rt[i] && rt[i]->layers < layers) layers = rt[i]->layers;
    if (zt && zt->layers < layers) layers = zt->layers;
    if (layers == ~0u) layers = 1;
    memcpy(g_rp[t_rc].ca, ca, n * sizeof *ca);
    g_rp[t_rc].za = g_rp[t_rc].zs = za; /* depth and stencil: one view, a load op each */
    g_rp[t_rc].layers = layers;
    g_rp[t_rc].rate = rate;
    g_rp[t_rc].begun = g_rp[t_rc].clears = 0;
    memcpy(g_rp[t_rc].rt, rt, sizeof g_rp[t_rc].rt);
    g_rp[t_rc].zt = zt;
    g_rp[t_rc].n = n;
    g_rp[t_rc].ext = ext;
    g_rp[t_rc].zt_ro = zt_ro;
    g_rp[t_rc].srgb_write = srgb_write;
    g_rp[t_rc].fb = loops;
    g_rp[t_rc].fb_written = g_rp[t_rc].fb_read = g_rp[t_rc].due_written = g_rp[t_rc].due_read = 0;
    g_rp[t_rc].open = 1;
    return 1;
}
static void target_written(Surf* s) {
    if (g_draw_depth) bp_wrote(s);
    vk_surf_wrote(s);
    vk_rt_drawn(s);
    vk_rt_copy_drawn(s);
}
/* a draw or clear wrote the depth target, which was undefined (its layout, before the pass, or still) when that is
   pred_undefined. One predicated on the GPU may not have run, and depth is never loaded from memory: until a write
   that surely runs, the target holds nothing a texture may take (tex_take_drawn), as before its first pass. 1 when
   it counts as written */
static int zt_written(Surf* zt, u32 pred, int undefined) {
    if (pred && (undefined || zt->pred_undefined)) {
        zt->pred_undefined = 1;
        return 0;
    }
    zt->pred_undefined = 0;
    return 1;
}

/* A pass with no attachments, for a draw that only captures its vertices (transform feedback with no target): its
   area is as large as a framebuffer may be, so the draw's viewport and scissor fit in it */
static int render_begin_empty_area(VkExtent2D ext, u32 layers) {
    if (g_rp[t_rc].open && !g_rp[t_rc].n && !g_rp[t_rc].zt && g_rp[t_rc].ext.width == ext.width && g_rp[t_rc].ext.height == ext.height &&
        g_rp[t_rc].layers == layers)
        return 1;
    vk_render_end();
    vk_surf_written_flush(vk_cmd(), NULL, 0, NULL); /* the barriers at the writer, outside the pass */
    async_tell(0); /* no attachment: what its draws keep is only what they store, which no target tells */
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, ext}, .layerCount = layers};
    vk_cbv_mirror_copy(vk_cmd()); /* the inline constant buffer words written since the last pass, outside it */
    vk_predraw_pass_begin(vk_cmd());
    vk_gpuprof_pass_begin(vk_cmd(), NULL, NULL);
    rec_CmdBeginRendering(vk_cmd(), &ri);
    g_rp[t_rc].begun = 1;
    g_rp[t_rc].clears = 0;
    g_vk_passes++;
    memset(g_rp[t_rc].rt, 0, sizeof g_rp[t_rc].rt);
    g_rp[t_rc].rate = VK_NULL_HANDLE;
    g_rp[t_rc].zt = NULL;
    g_rp[t_rc].n = 0;
    g_rp[t_rc].layers = layers;
    g_rp[t_rc].ext = ext;
    g_rp[t_rc].zt_ro = 0;
    g_rp[t_rc].srgb_write = 0;
    g_rp[t_rc].fb = g_rp[t_rc].fb_written = g_rp[t_rc].fb_read = g_rp[t_rc].due_written = g_rp[t_rc].due_read = 0;
    g_rp[t_rc].open = 1;
    return 1;
}
static int render_begin_empty(void) {
    return render_begin_empty_area(
        (VkExtent2D){g_vk.props.limits.maxFramebufferWidth, g_vk.props.limits.maxFramebufferHeight}, 1);
}

/* Transform feedback's byte counters, a word for each of the 4 buffers: where a capture's end left each buffer, which
   the next draw's capture resumes from (3D 0x1D1; made at the first capture). Without the extension the CPU keeps
   them (end, in bytes from each buffer's start offset, an owner's at its counters' place): a draw in vertex order
   captures as many vertices as it has, in whole primitives, while they fit in every buffer */
static struct {
    VkBuffer buf;
    DevMem mem;
    u32 end[GPU_CHANNELS * 2][4];
} g_xfb;
/* An Ounce program's per-draw block (SNX_VKB_DRAW): the draw's pc[] words, copied into the frame's staging ring at
   each draw, as Eden's stream buffer holds a draw's uniform data. The binding is a window of the ring chunk that the
   block is in. The window stays while the blocks land in it, as cb_window_place keeps a constant buffer's window, so
   the sets keep their descriptor (about one window for each 16 MiB chunk). The draw pushes where its block starts in
   the window, in 16-byte units (the push constant word 0). A ring chunk lives until the GPU completes its frame, and
   each submit flushes it. Thus the CPU never writes over a block that the GPU can still read, however many draws are
   in flight. draw_block_take finds the place before the draw's sets bind it, and the draw writes the words at its
   push */
static struct {
    VkBuffer b;
    u64 base, range, frame; /* the window, kept for its frame (vk_frame_id() + 1) as a constant buffer's is */
    u8* data;               /* the draw's block, NULL for a draw that reads none */
    u32 at;                 /* where the block starts in the window, in 16-byte units */
    u32 n;                  /* the blocks in a row that the draw took: one for each indirect record (draw_blocks) */
} g_draw_block[RC_SLOTS];
/* The draw's pool map (pool_map_gpu.c, ShCaps.pool_map): whether a stage that reads it got one (state 1, -1 for none,
   0 not asked yet), its address and header, and the bits of each stage's plain slots (the vertex stage's, then the
   fragment stage's) that take their texture words, all of them until a slot takes the map */
static _Thread_local struct {
    int state;
    u64 address;
    u32 header;
    u64 own[2];
} g_map_draw;
/* the bytes of a draw's block: the push constants' words, and with the pool map its words (SH_DRAW_MAP) */
static u32 draw_block_bytes(void) {
    return g_spirv_translate.cb_address ? SH_DRAW_BYTES_BASES
           : g_spirv_translate.cb_sizes ? SH_DRAW_BYTES_SIZES
           : g_spirv_translate.pool_map ? SH_DRAW_BYTES_MAP
                                        : SH_PUSH_BYTES_TABLE;
}
/* The blocks of a recording slot's draws come from a part of the stage ring of their own, of DRAW_BLOCK_PART blocks,
   so that each draw's block is the next after the block before it. A run (run_draw) holds only draws whose blocks
   follow each other. Taken one at a time, any stage of other bytes between two draws put a gap between their blocks:
   about 250 runs a present in one game's world ended there. Only on coherent memory: a part's bytes written after a
   submit that flushed its chunk would not be flushed again (as vk_stage_upload_own's parts) */
#define DRAW_BLOCK_PART 256u /* RUN_MAX: a run holds no more */
static struct {
    VkBuffer b;
    u8* p;
    u64 size;
    u64 frame[VK_FRAMES];
    u32 used[VK_FRAMES];
    int tried;
} g_draw_ring;
static struct {
    VkBuffer b;
    u8* p;
    u64 off, frame, sub; /* the frame (vk_frame_id) and submission (vk_submit_number) it was taken in */
    u32 used;
} g_block_part[RC_SLOTS];
static u8* draw_block_stage(u32 size, VkBuffer* b, u64* o) {
    if (!vk_devmem_coherent()) return vk_stage(size, 16, b, o);
    /* a block's place counts in 16-byte units (draw_block_take), and a run's blocks are SH_DRAW_STRIDE of them apart:
       the bytes of a block are not a multiple of 16 */
    const u32 bytes = (size + 15u) & ~15u;
    if (!t_rc) {
        u32 slot = vk_frame_slot();
        if (g_draw_ring.frame[slot] != vk_frame_id() + 1) {
            vk_cmd(); /* waits for the frame VK_FRAMES ago on this slot before reusing its slice */
            slot = vk_frame_slot();
            g_draw_ring.frame[slot] = vk_frame_id() + 1;
            g_draw_ring.used[slot] = 0;
        }
        if (!g_draw_ring.tried) {
            g_draw_ring.tried = 1;
            const u64 max_sb = g_vk.props.limits.maxStorageBufferRange;
            const u64 sz = SNX_DRAW_WINDOW <= max_sb ? SNX_DRAW_WINDOW : max_sb;
            if (sz >= (2u << 20)) {
                VkBufferCreateInfo bi = {
                    .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                    .size = sz,
                    .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                             VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                             (g_vk.has_gbuf_address || g_vk.cb_bda || g_vk.has_copy_indirect
                                  ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
                                  : 0),
                    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                };
                const int cached = g_settings.staging_memory ? g_settings.staging_memory == 2 : g_vk.stage_cached;
                DevMemWant ai = {.at = cached ? DM_CACHED : DM_HOST, .mapped = 1};
                DevMem mem;
                DevMemInfo info;
                if (VK_OK(vk_buffer_create(&bi, &ai, &g_draw_ring.b, &mem, &info))) {
                    vk_mem_track(mem, VK_OWN_STAGING);
                    g_draw_ring.p = info.ptr;
                    g_draw_ring.size = sz;
                }
            }
        }
        const u64 slice = g_draw_ring.size / VK_FRAMES;
        if (g_draw_ring.b && (u64)g_draw_ring.used[slot] + bytes <= slice) {
            const u64 off = (u64)slot * slice + g_draw_ring.used[slot];
            *b = g_draw_ring.b;
            *o = off;
            u8* const data = g_draw_ring.p + off;
            g_draw_ring.used[slot] += bytes;
            return data;
        }
    }
    typeof(g_block_part[0])* const t = &g_block_part[t_rc];
    if (!t->p || t->frame != vk_frame_id() || t->sub != vk_submit_number() ||
        t->used + bytes > DRAW_BLOCK_PART * bytes) {
        t->p = vk_stage((u64)DRAW_BLOCK_PART * bytes, 16, &t->b, &t->off);
        /* after the take, as stage_small's: a take that submitted (a full ring) starts the part in the new one */
        t->frame = vk_frame_id(), t->sub = vk_submit_number();
        t->used = 0;
        if (!t->p) return NULL;
    }
    *b = t->b;
    *o = t->off + t->used;
    u8* const data = t->p + t->used;
    t->used += bytes;
    return data;
}
static int draw_block_take(u32 n) {
    VkBuffer b;
    u64 o;
    g_draw_block[t_rc].data = NULL;
    g_map_draw.state = 0;
    g_map_draw.own[0] = g_map_draw.own[1] = ~0ull;
    /* n blocks in a row, SH_DRAW_STRIDE apart, as a program that finds its block by DrawIndex reads them */
    const u32 bytes = n > 1 ? n * SH_DRAW_STRIDE * 16u : draw_block_bytes();
    u8* data = n > 1 ? vk_stage(bytes, 16, &b, &o) : draw_block_stage(bytes, &b, &o);
    if (!data) return 0;
    const u64 frame = vk_frame_id() + 1;
    if (g_draw_block[t_rc].b != b || g_draw_block[t_rc].frame != frame || o < g_draw_block[t_rc].base ||
        o + bytes > g_draw_block[t_rc].base + g_draw_block[t_rc].range) {
        if (!t_rc && b == g_draw_ring.b) {
            g_draw_block[t_rc].b = b;
            g_draw_block[t_rc].base = 0;
            g_draw_block[t_rc].range = g_draw_ring.size;
            g_draw_block[t_rc].frame = frame;
        } else {
            const VkPhysicalDeviceLimits* l = &g_vk.props.limits;
            const u64 align = l->minStorageBufferOffsetAlignment > 16 ? l->minStorageBufferOffsetAlignment : 16;
            const u64 size = vk_stage_buffer_size(b);
            const u64 win = SNX_DRAW_WINDOW <= l->maxStorageBufferRange ? SNX_DRAW_WINDOW : l->maxStorageBufferRange;
            const u64 grid = win / 2;
            u64 base = grid && !(grid % align) ? (o / grid) * grid : o / align * align;
            u64 reach = size > base ? size - base : 0;
            if (reach > win) reach = win; /* what the programs declare */
            if (o + bytes > base + reach) {
                base = o / align * align;
                reach = size > base ? size - base : 0;
                if (reach > win) reach = win;
            }
            if (o + bytes > base + reach) return 0;
            g_draw_block[t_rc].b = b;
            g_draw_block[t_rc].base = base;
            g_draw_block[t_rc].range = reach;
            g_draw_block[t_rc].frame = frame;
        }
    }
    g_draw_block[t_rc].data = data;
    g_draw_block[t_rc].at = (u32)((o - g_draw_block[t_rc].base) >> 4);
    g_draw_block[t_rc].n = n;
    return 1;
}
/* the blocks a draw takes in a row (draw_block_take): one for each record of an indirect draw of many, whose programs
   find their block by DrawIndex (ShCaps.draw_index), which counts its records. 0 for more than the window holds */
static u32 draw_blocks(const DrawCall* dc, int mesh) {
    if (!g_spirv_translate.draw_index || !dc->indirect || mesh || dc->xfb_control || dc->draw_count < 2) return 1;
    return dc->draw_count <= SNX_DRAW_WINDOW / 2 / (SH_DRAW_STRIDE * 16u) ? dc->draw_count : 0;
}
static int xfb_counters(void) {
    if (g_xfb.buf) return 1;
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                              .size = GPU_CHANNELS * 2 * 16,
                              .usage = VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_COUNTER_BUFFER_BIT_EXT |
                                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    DevMemWant aci = {.at = DM_DEVICE};
    if (!VK_OK(vk_buffer_create(&bci, &aci, &g_xfb.buf, &g_xfb.mem, NULL))) return 0;
    vk_mem_track(g_xfb.mem, VK_OWN_XFB);
    return 1;
}
static u64 xfb_counter_offset(u32 owner) { return ((u64)(owner & 0x7fffffff) + (owner >> 31 ? GPU_CHANNELS : 0)) * 16; }
/* by stores the CPU keeps the ends, so it reads and writes the control block (xfb.c's layout) itself */
static int xfb_control_stores(u32* end, u64 control, u32 what, u32 stride) {
    if (what > 3 || (control & 3) || (!control && what == 0)) return 0;
    if (!control) return 1; /* temporary pause/resume keeps the current ends */
    u8 block[16];
    if (what == 3) {
        if (gmem_read(control + 4, block, sizeof block)) return 0;
        for (u32 b = 0; b < 4; b++) end[b] = snx_ld_le32(block + 4 * b);
        return 1;
    }
    if (!what) {
        for (u32 b = 0; b < 4; b++) end[b] = 0;
        snx_st_le32(block, stride);
        return !gmem_write(control, block, 4);
    }
    for (u32 b = 0; b < 4; b++) snx_st_le32(block + 4 * b, end[b]);
    return !gmem_write(control + 4, block, sizeof block);
}
int vk_render_xfb_control(u32 owner_id, u64 control, u32 what, u32 stride, DrawOwner* owner) {
    if ((owner_id & 0x7fffffff) >= GPU_CHANNELS) return 0;
    if (g_spirv_translate.xfb_stores) {
        if (!xfb_control_stores(g_xfb.end[xfb_counter_offset(owner_id) / 16], control, what, stride)) return 0;
    } else {
        if (!g_vk.has_xfb || !xfb_counters()) return 0;
        vk_render_end(); /* counter transfers occur outside rendering */
        if (!vk_xfb_control_buffer(g_xfb.buf, xfb_counter_offset(owner_id), control, what, stride)) return 0;
    }
    if (!what) {
        owner->xfb_started = 0;
        owner->xfb_reload = 15;
    } else if (what == 3 && control) {
        owner->xfb_started = 15;
        owner->xfb_reload = 0;
    }
    return 1;
}
/* whether a draw captures its vertices (DsPrograms.xfb_on): by the extension once its counters exist, or by stores */
static int xfb_wanted(int on) {
    if (!on) return 0;
    return g_vk.has_xfb ? xfb_counters() : g_spirv_translate.xfb_stores;
}

/* a draw's capture by stores: the vertex stage's bindings and where each buffer's capture ends */
typedef struct {
    VkBuffer buf[5]; /* [4] the parameters */
    u64 off[5], size[5];
    SnxXfbRange range;
    u32 slot; /* the owner's place in g_xfb.end */
} XfbBind;
/* x for a capture by stores, in the hardware's order: direct point, line and triangle lists only (others are logged
   and skipped). A draw predicated on the GPU counts as drawn. 0 when a buffer can't be had */
static int xfb_bind(const DsState* ds, const DrawOwner* o, const VkSh* vs, int indexed, int indirect, u32 topology,
                    u32 first, u32 count, u32 base_instance, u32 instances, XfbBind* x) {
    const ShXfb* key = &vs->si.xfb;
    u32 per = topology == 0 ? 1 : topology == 1 ? 2 : topology == 4 ? 3 : 0; /* vertices a primitive */
    u32 n = per && !indexed && !indirect ? count - count % per : 0, stride[4], words[4], size[4], from[4], off = 0;
    u64 limit = (u64)n * instances;
    *x = (XfbBind){0};
    x->slot = (u32)(xfb_counter_offset(ds->owner) / 16);
    if (vs->si.ngbuf > SNX_XFB_GBUF_MAX) /* the translator left the stores out, and it has no log */
        LOG_LIMIT(1, "vulkan: a vertex program with %d global buffers can't store what transform feedback captures\n",
                  vs->si.ngbuf);
    if (!per || indexed || indirect)
        LOG_LIMIT(4, "vulkan: transform feedback of %s topology %u isn't captured without the extension\n",
                  indexed ? "an indexed" : indirect ? "an indirect" : "a", topology);
    if (limit > UINT32_MAX) { /* the program's vertex places are 32-bit */
        LOG_LIMIT(1, "vulkan: a transform feedback draw of %llu vertices isn't captured\n", (unsigned long long)limit);
        limit = 0;
    }
    if (x->slot >= GPU_CHANNELS * 2) { /* no place for its counters */
        LOG_LIMIT(1, "vulkan: transform feedback of draw owner %08x isn't captured\n", ds->owner);
        limit = 0;
    }
    for (u32 b = 0; b < 4; b++) {
        int on = ds->bind.xfb[b].on && (i32)ds->bind.xfb[b].size > 0;
        stride[b] = key->stride[b];
        words[b] = key->count[b];
        size[b] = on ? ds->bind.xfb[b].size : 0;
        from[b] = limit && (o->xfb_started & ~o->xfb_reload & (1u << b)) ? g_xfb.end[x->slot][b] : 0;
        off |= on ? 0 : 1u << b;
    }
    SnxXfbRange* r = &x->range;
    snx_xfb_range((u32)limit, per, stride, words, size, from, r);
    if (r->declared & off) /* not written, as the extension's path leaves it: the others still capture */
        LOG_LIMIT(1, "vulkan: transform feedback into a buffer that isn't enabled (that buffer gets nothing)\n");
    if (!r->declared) return 1;
    /* the bound mask: the program stores into a declared buffer only when the guest enabled it, as the hardware does */
    u32 params[5] = {first, base_instance, n, r->limit, r->bound};
    u8* p = vk_stage(sizeof params, vk_stage_align(), &x->buf[4], &x->off[4]);
    if (!p) return 0;
    memcpy(p, params, sizeof params);
    snx_le32_array(p, 5);
    x->size[4] = sizeof params;
    for (u32 b = 0; b < 4; b++) {
        if (!(r->declared >> b & 1)) continue;
        if (!(r->bound >> b & 1)) { /* nothing stored: a null buffer, or a buffer for the binding */
            if (vk_null_descriptors()) {
                x->buf[b] = VK_NULL_HANDLE;
                x->off[b] = 0;
                x->size[b] = VK_WHOLE_SIZE;
                continue;
            }
            if (!vk_buf_copy(0, 16, &x->buf[b], &x->off[b])) return 0;
            x->size[b] = 16;
            continue;
        }
        /* a writable copy of guest memory from the capture's start, which later draws read (vk_buf_copy_writable) */
        if (!vk_buf_copy_writable(ds->bind.xfb[b].addr + r->start[b], r->used[b], &x->buf[b], &x->off[b], 1)) return 0;
        x->size[b] = r->used[b];
    }
    return 1;
}
/* after the draw: each buffer's capture resumes from where it ended, until its write pointer is loaded again */
static void xfb_bind_done(DrawOwner* o, const XfbBind* x) {
    u32 bound = x->range.bound;
    for (u32 b = 0; b < 4; b++)
        if (bound >> b & 1) g_xfb.end[x->slot][b] = x->range.end[b];
    o->xfb_started = (u8)((o->xfb_started | bound) & 15);
    o->xfb_reload = (u8)(o->xfb_reload & ~bound);
}

/* Feedback loops. A Maxwell draw may sample a color target it renders to: a game may blend in its shaders,
   reading the pixel under the fragment and writing it back, in hundreds of draws a frame. With
   VK_EXT_attachment_feedback_loop_layout the target stays the pass's attachment, in ATTACHMENT_FEEDBACK_LOOP_OPTIMAL,
   which the draw's descriptor names too, and the draw enables the loop for color (dynamic state, or a pipeline flag).
   A barrier orders the color attachment writes and fragment shader reads before it against those after it, both ways.
   A draw gets one where the guest ordered it: NVN's ORDER_FRAGMENTS or INVALIDATE_TEXTURE, the 3D engine's fragment
   barrier or texture cache invalidation (vk_render_fragment_barrier), came after a draw that wrote a slot this one
   samples, or sampled a slot this one writes. Between those, the console doesn't order a texture read of the target
   against the writes of earlier draws either: the texture cache is not coherent with the ROP's writes until the
   invalidation, and the game asks for one where it needs the result. In one game's open world, 2,679 draws a frame
   sampled the G-buffer targets they drew to with 134 fragment barriers a frame, none between them: a barrier before
   each one, as before, took 4.1 of the GPU's 10.9 ms a frame. A clear (vkCmdClearAttachments) of a slot that a draw
   sampled keeps the barrier: strict.

   Within a vkCmdBeginRendering pass a barrier is allowed only with dynamicRenderingLocalRead
   (VUID-vkCmdPipelineBarrier2-None-09553), with framebuffer-space stages only (-srcStageMask-09556), by region
   (-dependencyFlags-07891), and with no image barrier on an attachment outside RENDERING_LOCAL_READ or GENERAL
   (-image-09555): so it is a memory barrier, and the layout stays. By region, the specification orders a write at
   (x, y, layer) only before reads by fragments at the same (x, y, layer) ("Framebuffer Region Dependencies"). That is
   all a fragment reading the pixel it covers needs, which is what blending in a shader does. A fragment reading other
   pixels (a blur of the target) isn't ordered by it in the specification: an immediate-mode desktop GPU drains and
   flushes for the barrier as a whole and orders those reads too in practice, while a tiler may order only within its
   tile. Without dynamicRenderingLocalRead, the pass ends and begins again instead, and render_begin's image barrier,
   outside the pass, orders every pixel.

   Eden ends its render pass for each such draw and samples the image in GENERAL (TextureCache::CheckFeedbackLoop,
   BarrierFeedbackLoop). Before this, the target was copied for each draw (vk_rt_snapshot), which stays for devices
   without the extension, for stages before the fragment shader, and for a depth target the draw writes.

   Orders a command of the open pass that samples the color slots in read and writes those in write: against every
   earlier command of the pass where strict, else against those before the guest's last fragment barrier. 0 when the
   pass could not be begun again */
static int feedback_due(u32 read, u32 write, int strict) {
    read &= g_rp[t_rc].fb;
    write &= g_rp[t_rc].fb;
    /* a save attachment of a feedback draw drawn two times (predraw_run) is ordered at each use: its first draw
       writes it and its second draw reads it, with no guest barrier between them */
    u32 saves = 0;
    for (u32 i = 0; i < g_rp[t_rc].n; i++)
        if (g_rp[t_rc].rt[i] && g_rp[t_rc].rt[i]->predraw) saves |= 1u << i;
    u32 written = (strict ? g_rp[t_rc].fb_written : g_rp[t_rc].due_written) | (g_rp[t_rc].fb_written & saves),
        sampled = (strict ? g_rp[t_rc].fb_read : g_rp[t_rc].due_read) | (g_rp[t_rc].fb_read & saves);
    return (read & written) || (write & sampled);
}
static int feedback_order(u32 read, u32 write, int strict) {
    if (!feedback_due(read, write, strict)) return 1;
    if (!g_vk.has_local_read) {
        Surf* rt[8];
        SNX_ZONE_T(z, "vk pass restart", "no dynamicRenderingLocalRead: end and begin the pass for the barrier");
        memcpy(rt, g_rp[t_rc].rt, sizeof rt);
        vk_render_end();
        g_vk_fb_restarts++;
        return render_begin(rt, g_rp[t_rc].zt, g_rp[t_rc].n, g_rp[t_rc].zt_ro, g_rp[t_rc].srgb_write, g_rp[t_rc].fb, g_rp[t_rc].ext);
    }
    VkMemoryBarrier2 mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};
    /* FEEDBACK_LOOP says what the barrier is for, to drivers that flush differently for it */
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                           .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT | VK_DEPENDENCY_FEEDBACK_LOOP_BIT_EXT,
                           .memoryBarrierCount = 1,
                           .pMemoryBarriers = &mb};
    rp_record(); /* the barrier is the pass's, after what began it */
    rec_CmdPipelineBarrier2(vk_cmd(), &di);
    g_rp[t_rc].fb_written = g_rp[t_rc].fb_read = g_rp[t_rc].due_written = g_rp[t_rc].due_read = 0;
    g_vk_fb_barriers++;
    return 1;
}
void vk_render_fragment_barrier(void) {
    if (!g_rp[t_rc].open) return;
    g_rp[t_rc].due_written |= g_rp[t_rc].fb_written;
    g_rp[t_rc].due_read |= g_rp[t_rc].fb_read;
}
/* a command of the open pass sampled the color slots in read and wrote those in write */
static void feedback_done(u32 read, u32 write) {
    g_rp[t_rc].fb_read |= read & g_rp[t_rc].fb;
    g_rp[t_rc].fb_written |= write & g_rp[t_rc].fb;
}

/* every dynamic state at a neutral value, for draws of our own */
static void pr_dynamic(VkCommandBuffer cb, const PipeKey* k, int minus_one, int fresh);
static void plain_state(VkCommandBuffer cb, VkRect2D sc) {
    vk_render_forget_state(); /* every state set here, differently from a draw */
    VkViewport vp = {0, 0, (float)g_rp[t_rc].ext.width, (float)g_rp[t_rc].ext.height, 0, 1};
    rec_CmdSetViewportWithCount(cb, 1, &vp);
    rec_CmdSetScissorWithCount(cb, 1, &sc);
    rec_CmdSetCullMode(cb, VK_CULL_MODE_NONE);
    rec_CmdSetFrontFace(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
    rec_CmdSetPrimitiveTopology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    rec_CmdSetPrimitiveRestartEnable(cb, VK_FALSE);
    rec_CmdSetRasterizerDiscardEnable(cb, VK_FALSE);
    rec_CmdSetLineWidth(cb, 1.0f);
    rec_CmdSetDepthBiasEnable(cb, VK_FALSE);
    rec_CmdSetDepthBias(cb, 0, 0, 0);
    float bc[4] = {0, 0, 0, 0};
    rec_CmdSetBlendConstants(cb, bc);
    rec_CmdSetDepthTestEnable(cb, VK_FALSE);
    rec_CmdSetDepthWriteEnable(cb, VK_FALSE);
    rec_CmdSetDepthCompareOp(cb, VK_COMPARE_OP_ALWAYS);
    rec_CmdSetDepthBoundsTestEnable(cb, VK_FALSE);
    rec_CmdSetDepthBounds(cb, 0.0f, 1.0f);
    rec_CmdSetStencilTestEnable(cb, VK_FALSE);
    rec_CmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                        VK_COMPARE_OP_ALWAYS);
    rec_CmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    rec_CmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    rec_CmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    if (g_vk.has_feedback_dynamic) rec_CmdSetAttachmentFeedbackLoopEnableEXT(cb, VK_IMAGE_ASPECT_NONE);
    if (g_vk.vertex_input_dynamic) rec_CmdSetVertexInputEXT(cb, 0, NULL, 0, NULL); /* our draws read no vertices */
    const PipeKey plain = {.polygon = VK_POLYGON_MODE_FILL}; /* the clears' keys: fill, no clamp, no tessellation */
    pr_dynamic(cb, &plain, 0, 1);                            /* and their depths, from 0 to 1 */
}

/* a channel's render enable predicate (gpu.h render_pred, 0 none) around one of its draws or clears, inside the
   rendering pass they are in: on the GPU, the comparison it holds decides whether they run */
static void pred_begin(VkCommandBuffer cb, u32 pred) {
    if (pred)
        rec_CmdBeginConditionalRenderingEXT(cb, vk_query_pred_buffer(), (VkDeviceSize)((pred & ~VK_PRED_EQUAL) - 1) * 4,
                                            (pred & VK_PRED_EQUAL) ? VK_CONDITIONAL_RENDERING_INVERTED_BIT_EXT : 0);
}
static void pred_end(VkCommandBuffer cb, u32 pred) {
    if (pred) rec_CmdEndConditionalRenderingEXT(cb);
}

static struct {
    VkShaderModule vs, fs[8][3];
} g_clear;

/* a clear of some color components only: a full-screen triangle with that write mask, whose fragment shader writes
   the cleared slot alone, in the target's number type, run on pred */
static int clear_masked(u32 slot, u32 mask, const float* cc, VkRect2D rect, u32 layer, u32 pred) {
    rp_record();
    const VkFmt* f = &g_rp[t_rc].rt[slot]->f;
    int num = f->is_int ? (f->sint ? 2 : 1) : 0;
    if (!g_clear.vs) g_clear.vs = vk_module_spv(snx_clear_vs_spv, snx_clear_vs_spv_size / sizeof *snx_clear_vs_spv);
    if (!g_clear.fs[slot][num]) {
        static const u32* words[3] = {snx_clear_fs_float_spv, snx_clear_fs_uint_spv, snx_clear_fs_sint_spv};
        const u64 bytes[3] = {snx_clear_fs_float_spv_size, snx_clear_fs_uint_spv_size, snx_clear_fs_sint_spv_size};
        g_clear.fs[slot][num] = vk_module_spv_location(words[num], bytes[num] / sizeof(u32), slot);
    }
    if (!g_clear.vs || !g_clear.fs[slot][num]) return 0;
    PipeKey k;
    memset(&k, 0, sizeof k);
    k.vs = g_clear.vs;
    k.fs = g_clear.fs[slot][num];
    k.topo_class = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    k.polygon = VK_POLYGON_MODE_FILL;
    k.ncolor = g_rp[t_rc].n;
    for (u32 i = 0; i < g_rp[t_rc].n; i++)
        k.color[i] =
            g_rp[t_rc].rt[i] ? (g_rp[t_rc].srgb_write ? g_rp[t_rc].rt[i]->f.vk : vk_srgb_as(g_rp[t_rc].rt[i]->f.vk, 0)) : VK_FORMAT_UNDEFINED;
    k.samples = vk_surf_samples(g_rp[t_rc].rt[slot]); /* every sample of the pass's targets */
    k.blend[slot].mask = ((mask & 1) ? VK_COLOR_COMPONENT_R_BIT : 0) | ((mask & 2) ? VK_COLOR_COMPONENT_G_BIT : 0) |
                         ((mask & 4) ? VK_COLOR_COMPONENT_B_BIT : 0) | ((mask & 8) ? VK_COLOR_COMPONENT_A_BIT : 0);
    if (g_rp[t_rc].zt) {
        k.depth = g_rp[t_rc].zt->f.vk;
        k.stencil = g_rp[t_rc].zt->f.stencil ? g_rp[t_rc].zt->f.vk : VK_FORMAT_UNDEFINED;
    }
    VkPipeline p = vk_pipeline_get(&k);
    if (!p) return 0;
    VkCommandBuffer cb = vk_cmd();
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vk_vrs_keep(cb);
    plain_state(cb, rect);
    u32 pc[8] = {0};
    pc[0] = layer;
    memcpy(&pc[4], cc, 16); /* the register bits, read as the shader's vec4, uvec4 or ivec4 */
    rec_CmdPushConstants(cb, g_vk_playout, VK_PUSH_STAGES, 0, 32, pc);
    vk_query_pass_end(cb); /* a clear passes no samples on the console: its draw here isn't counted */
    pred_begin(cb, pred);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    pred_end(cb, pred);
    return 1;
}

/* Preserve unselected stencil bits with fixed-function REPLACE and a write mask. The triangle has no fragment
   output, color writes or depth writes. It covers only the requested rectangle and layer, under the GPU predicate. */
static int clear_stencil_masked(u32 mask, u32 value, VkRect2D rect, u32 layer, u32 pred) {
    rp_record();
    if (!g_clear.vs) g_clear.vs = vk_module_spv(snx_clear_vs_spv, snx_clear_vs_spv_size / sizeof *snx_clear_vs_spv);
    if (!g_clear.vs) return 0;
    PipeKey k;
    memset(&k, 0, sizeof k); /* pipeline keys compare every byte */
    k.vs = g_clear.vs;
    k.topo_class = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    k.polygon = VK_POLYGON_MODE_FILL;
    k.ncolor = g_rp[t_rc].n;
    for (u32 i = 0; i < g_rp[t_rc].n; i++)
        k.color[i] =
            g_rp[t_rc].rt[i] ? (g_rp[t_rc].srgb_write ? g_rp[t_rc].rt[i]->f.vk : vk_srgb_as(g_rp[t_rc].rt[i]->f.vk, 0)) : VK_FORMAT_UNDEFINED;
    k.samples = vk_surf_samples(g_rp[t_rc].zt);
    k.depth = k.stencil = g_rp[t_rc].zt->f.vk;
    VkPipeline pipeline = vk_pipeline_get(&k);
    if (!pipeline) return 0;
    VkCommandBuffer cb = vk_cmd();
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vk_vrs_keep(cb);
    plain_state(cb, rect);
    rec_CmdSetStencilTestEnable(cb, VK_TRUE);
    rec_CmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE,
                        VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS);
    rec_CmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, value & 0xff);
    rec_CmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xff);
    rec_CmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, mask & 0xff);
    u32 pc[8] = {0};
    pc[0] = layer;
    rec_CmdPushConstants(cb, g_vk_playout, VK_PUSH_STAGES, 0, sizeof pc, pc);
    vk_query_pass_end(cb);
    pred_begin(cb, pred);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    pred_end(cb, pred);
    return 1;
}

/* gpu_trace_target=address[:bytes]: log the clears and draws that write a render target starting in [address,
   address + bytes) (one byte without a size), to find what produced a wrong target. Read on first use: draws and
   clears run on the GPU thread */
static int trace_target(const Surf* s) {
    static int read;
    static u64 lo, bytes;
    if (!read) {
        read = 1;
        const char* v = g_settings.gpu_trace_target;
        if (*v) {
            char *end, *size_end = NULL;
            lo = strtoull(v, &end, 0);
            bytes = *end == ':' ? strtoull(end + 1, &size_end, 0) : 1;
            if (end == v || (*end && *end != ':') || (size_end && (*size_end || size_end == end + 1)) || !bytes) {
                WARN("gpu_trace_target=%s isn't address[:bytes] with a nonzero size (0x for hex): no trace\n", v);
                bytes = 0;
            }
        }
    }
    return bytes && s && s->gva >= lo && s->gva - lo < bytes;
}

/* the clear c of the targets ds names, under the owner's render predicate */
/* the rectangle of a render area ext that clear c writes: all of it, or viewport 0's scissor in it. 0 for none */
static int clear_rect(const DsState* ds, const DrawClear* c, VkExtent2D ext, VkRect2D* r) {
    *r = (VkRect2D){{0, 0}, ext};
    if (!c->scissored) return ext.width && ext.height;
    u32 xs = ds->vp.scissor_x[0], ys = ds->vp.scissor_y[0];
    i32 x0 = (i32)(vk_scf(xs & 0xFFFF) + 0.5f), x1 = (i32)(vk_scf(xs >> 16) + 0.5f),
        y0 = (i32)(vk_scf(ys & 0xFFFF) + 0.5f), y1 = (i32)(vk_scf(ys >> 16) + 0.5f);
    if (ds->dyn.window_origin & DS_ORIGIN_LOWER_LEFT) {
        i32 clip_height = (i32)(vk_scf((float)ds->dyn.clip_height) + 0.5f);
        i32 old_y0 = y0;
        y0 = clip_height - y1;
        y1 = clip_height - old_y0;
    }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (i32)ext.width) x1 = (i32)ext.width;
    if (y1 > (i32)ext.height) y1 = (i32)ext.height;
    if (x1 <= x0 || y1 <= y0) return 0;
    *r = (VkRect2D){{x0, y0}, {(u32)(x1 - x0), (u32)(y1 - y0)}};
    return 1;
}
/* whether clear c writes all of target s, in a render area ext: every component or aspect of it, its one layer, the
   whole area, and that area is all of s */
static int clear_covers(const DsState* ds, const DrawClear* c, const DrawOwner* o, const Surf* s, int depth,
                        VkExtent2D ext) {
    VkRect2D r;
    if (!s || o->pred || c->layer || s->layers != 1 || vk_surf_view_w(s) != ext.width || vk_surf_view_h(s) != ext.height ||
        !clear_rect(ds, c, ext, &r) || r.offset.x || r.offset.y || r.extent.width != ext.width ||
        r.extent.height != ext.height)
        return 0;
    if (!depth) return c->color_mask == 15;
    return (c->aspects & 1) && (!s->f.stencil || ((c->aspects & 2) && !(c->stencil_preserve & 0xff)));
}
static void clear_targets(const DsState* ds, const DrawClear* c, const DrawOwner* o, Surf** rt, Surf* zt,
                            u32 n, VkExtent2D area) {
    u32 slot = c->slot, mask = c->color_mask, layer = c->layer, v = c->aspects;
    float cc[4], dz = c->depth;
    memcpy(cc, c->color, 16);
    dz = dz > 1 ? 1 : dz >= 0 ? dz : 0; /* Vulkan takes 0..1 only */
    for (u32 i = 0; mask && i < n; i++) /* the slot the clear takes is resolved below: every bound one is listed */
        if (trace_target(rt[i]))
            LOG_LIMIT(64,
                      "gpu-trace-target: color clear of slot %u, bound slot %u target=%llx %ux%u mask=%x "
                      "value=%08x,%08x,%08x,%08x\n",
                      slot, i, (unsigned long long)rt[i]->gva, rt[i]->w, rt[i]->h, mask, c->color[0], c->color[1],
                      c->color[2], c->color[3]);
    if ((v & 3) && trace_target(zt))
        LOG_LIMIT(64, "gpu-trace-target: clear depth target=%llx %ux%u depth=%d stencil=%d value=%g\n",
                  (unsigned long long)zt->gva, zt->w, zt->h, v & 1, (v >> 1) & 1, dz);
    int zt_undefined = zt && vk_surf_layout(zt) == VK_IMAGE_LAYOUT_UNDEFINED;
    if (!render_begin(rt, zt, n, 0, ds->tgt.srgb_write, 0, area)) return;
    u32 layers = ~0u;
    for (u32 i = 0; i < g_rp[t_rc].n; i++)
        if (g_rp[t_rc].rt[i] && g_rp[t_rc].rt[i]->layers < layers) layers = g_rp[t_rc].rt[i]->layers;
    if (g_rp[t_rc].zt && g_rp[t_rc].zt->layers < layers) layers = g_rp[t_rc].zt->layers;
    if (layer >= layers) return;
    VkClearRect rect = {{{0, 0}, g_rp[t_rc].ext}, layer, 1};
    if (!clear_rect(ds, c, g_rp[t_rc].ext, &rect.rect)) return;
    /* the color slot it writes, after the pass's draws that sampled it */
    u32 written = mask && slot < g_rp[t_rc].n && g_rp[t_rc].rt[slot] ? 1u << slot : 0;
    if (!feedback_order(0, written, 1)) return;
    feedback_done(0, written);
    int color = mask && slot < g_rp[t_rc].n && g_rp[t_rc].rt[slot], color_clear = color && mask == 15;
    VkImageAspectFlags za = 0; /* the depth target's aspects it clears */
    if ((v & 3) && zt)
        za = ((v & 1) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | ((v & 2) && zt->f.stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    u32 stencil_mask = ~c->stencil_preserve & 0xff;
    int masked_stencil = (za & VK_IMAGE_ASPECT_STENCIL_BIT) && stencil_mask && stencil_mask != 0xff;
    if (!stencil_mask || masked_stencil) za &= ~VK_IMAGE_ASPECT_STENCIL_BIT;
    /* Whole attachments before anything else of the pass: the load ops it begins with clear them (rp_record), in place
       of a load and vkCmdClearAttachments. Not a clear of one layer of several (a load op clears every layer the pass
       renders), of less than the render area (its scissor: one game scissors every clear, to the whole target in most)
       or a predicated one (a load op clears the render area, always), or a color clear of some components only */
    int whole = rect.rect.offset.x == 0 && rect.rect.offset.y == 0 && rect.rect.extent.width == g_rp[t_rc].ext.width &&
                rect.rect.extent.height == g_rp[t_rc].ext.height;
    if (whole && !o->pred && layers == 1) { /* the frame regenerates what it clears whole (targets_skippable) */
        if (color_clear) snx_vk_redraw_cleared(&g_rp[t_rc].rt[slot]->redraw, g_vk_present);
        if (za & VK_IMAGE_ASPECT_DEPTH_BIT) snx_vk_redraw_cleared(&g_rp[t_rc].zt->redraw, g_vk_present);
    }
    if (!g_rp[t_rc].begun && !o->pred && layers == 1 && whole && (!color || color_clear) && (color_clear || za)) {
        if (color_clear) {
            VkRenderingAttachmentInfo* a = &g_rp[t_rc].ca[slot];
            a->loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            if (g_rp[t_rc].rt[slot]->f.is_int)
                memcpy(a->clearValue.color.uint32, c->color, 16);
            else
                memcpy(a->clearValue.color.float32, cc, 16);
        }
        if (za & VK_IMAGE_ASPECT_DEPTH_BIT) {
            g_rp[t_rc].za.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            g_rp[t_rc].za.clearValue.depthStencil.depth = dz;
        }
        if (za & VK_IMAGE_ASPECT_STENCIL_BIT) {
            g_rp[t_rc].zs.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            g_rp[t_rc].zs.clearValue.depthStencil.stencil = c->stencil & 0xFF;
        }
        g_rp[t_rc].clears = 1;
    } else {
        rp_record();
        VkClearAttachment at[2];
        u32 na = 0;
        if (color_clear) {
            at[na] = (VkClearAttachment){.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = slot};
            /* an integer target's clear color registers hold the integers themselves, not floats to convert: an
               R8_Uint clear of 185 arrives as 000000b9 */
            if (g_rp[t_rc].rt[slot]->f.is_int)
                memcpy(at[na].clearValue.color.uint32, c->color, 16);
            else
                memcpy(at[na].clearValue.color.float32, cc, 16);
            na++;
        } else if (color) {
            if (clear_masked(slot, mask, cc, rect.rect, layer, o->pred)) target_written(g_rp[t_rc].rt[slot]);
        }
        if (za) {
            at[na] = (VkClearAttachment){.aspectMask = za};
            at[na].clearValue.depthStencil = (VkClearDepthStencilValue){dz, c->stencil & 0xFF};
            na++;
        }
        if (na) {
            pred_begin(vk_cmd(), o->pred);
            rec_CmdClearAttachments(vk_cmd(), na, at, 1, &rect);
            pred_end(vk_cmd(), o->pred);
            g_vk_clear_cmds++;
        }
    }
    /* a predicated clear may not run: it covers no target whole */
    if (color_clear) {
        Surf* s = g_rp[t_rc].rt[slot];
        vk_surf_wrote(s);
        if (!o->pred && s->layers == 1 && rect.rect.offset.x == 0 && rect.rect.offset.y == 0 &&
            rect.rect.extent.width == s->sw && rect.rect.extent.height == s->sh)
            vk_rt_drawn_full(s);
        else
            vk_rt_drawn(s);
    }
    if (masked_stencil && clear_stencil_masked(stencil_mask, c->stencil, rect.rect, layer, o->pred))
        za |= VK_IMAGE_ASPECT_STENCIL_BIT;
    if (za && zt_written(zt, o->pred, zt_undefined)) {
        vk_surf_wrote(zt);
        int all_aspects = (v & 1) && (!zt->f.stencil || ((v & 2) && stencil_mask == 0xff));
        if (!o->pred && all_aspects && zt->layers == 1 && rect.rect.offset.x == 0 && rect.rect.offset.y == 0 &&
            rect.rect.extent.width == vk_surf_view_w(zt) && rect.rect.extent.height == vk_surf_view_h(zt))
            vk_rt_drawn_full(zt);
        else
            vk_rt_drawn(zt);
    }
}

void vk_render_clear(const DsState* ds, const DrawClear* c, const DrawOwner* o) {
    Surf *rt[8], *zt;
    u32 n;
    /* the targets' reloads from memory wait: one the clear writes whole doesn't load memory it overwrites */
    vk_rt_reloads_defer();
    read_targets(ds, rt, &zt, &n);
    VkExtent2D area = target_extent(rt, zt, n);
    Surf* covered[2];
    u32 ncovered = 0;
    if (c->slot < n && clear_covers(ds, c, o, rt[c->slot], 0, area)) covered[ncovered++] = rt[c->slot];
    if (clear_covers(ds, c, o, zt, 1, area)) covered[ncovered++] = zt;
    vk_rt_reloads_end(covered, ncovered);
    int mixed = 0;
    for (u32 i = 0; zt && i < n; i++)
        if (rt[i] && vk_surf_samples(rt[i]) != vk_surf_samples(zt)) mixed = 1;
    u32 stencil_mask = ~c->stencil_preserve & 255;
    int masked = (c->color_mask && c->color_mask != 15) ||
                 ((c->aspects & 2) && stencil_mask && stencil_mask != 255);
    /* Native attachment clears need no draw pipeline. Masked clears do, so separate unlike attachments rather
       than bind a pipeline whose single sample count cannot describe both. Other hosts also require equal
       samples at BeginRendering; their color/depth clears always use separate scopes. */
    if (mixed && (!g_vk.has_mixed_samples || masked)) {
        u32 layers = zt->layers;
        for (u32 i = 0; i < n; i++)
            if (rt[i] && rt[i]->layers < layers) layers = rt[i]->layers;
        if (c->layer >= layers) return;
        if (c->color_mask) {
            DrawClear color = *c;
            color.aspects = 0;
            clear_targets(ds, &color, o, rt, NULL, n, area);
        }
        if (c->aspects & 3) {
            DrawClear depth = *c;
            Surf* none[8] = {0};
            depth.color_mask = 0;
            clear_targets(ds, &depth, o, none, zt, 0, area);
        }
    } else
        clear_targets(ds, c, o, rt, zt, n, area);
}

/* targets of ds (bit i color slot i, bit 8 the depth target) whose contents no longer matter: the open pass, before
   anything of it, loads them as DONT_CARE; otherwise their next pass does, unless something writes them first */
void vk_render_discard(const DsState* ds, u32 targets) {
    Surf* rt[8];
    Surf* zt;
    u32 n;
    read_targets(ds, rt, &zt, &n);
    for (u32 i = 0; i < 9; i++) {
        Surf* s = i < 8 ? (i < n && targets >> i & 1 ? rt[i] : NULL) : (targets >> 8 & 1 ? zt : NULL);
        if (!s) continue;
        if (g_rp[t_rc].open && !g_rp[t_rc].begun) { /* the pass of these targets hasn't begun: its load ops discard them */
            int found = 0;
            for (u32 j = 0; j < g_rp[t_rc].n; j++)
                if (g_rp[t_rc].rt[j] == s) {
                    if (g_rp[t_rc].ca[j].loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR)
                        g_rp[t_rc].ca[j].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                    found = 1;
                }
            if (g_rp[t_rc].zt == s) {
                if (g_rp[t_rc].za.loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR) g_rp[t_rc].za.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                if (g_rp[t_rc].zs.loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR) g_rp[t_rc].zs.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                found = 1;
            }
            if (found) continue;
        }
        s->discarded = 1;
        s->discard_wseq = s->wseq;
    }
}

/* ------------------------------------------------------------ register values -> Vulkan */
/* the draw state's enumerants are Vulkan's (gpu/draw_state.h) */
typedef char ds_blend_vk[DS_BLEND_ADD == VK_BLEND_OP_ADD && DS_BLEND_SUBTRACT == VK_BLEND_OP_SUBTRACT &&
                                 DS_BLEND_REVERSE_SUBTRACT == VK_BLEND_OP_REVERSE_SUBTRACT &&
                                 DS_BLEND_MIN == VK_BLEND_OP_MIN && DS_BLEND_MAX == VK_BLEND_OP_MAX
                             ? 1
                             : -1];
typedef char ds_factor_vk[DS_FACTOR_ZERO == VK_BLEND_FACTOR_ZERO && DS_FACTOR_ONE == VK_BLEND_FACTOR_ONE &&
                                  DS_FACTOR_SRC_COLOR == VK_BLEND_FACTOR_SRC_COLOR &&
                                  DS_FACTOR_ONE_MINUS_SRC_COLOR == VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR &&
                                  DS_FACTOR_DST_COLOR == VK_BLEND_FACTOR_DST_COLOR &&
                                  DS_FACTOR_ONE_MINUS_DST_COLOR == VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR &&
                                  DS_FACTOR_SRC_ALPHA == VK_BLEND_FACTOR_SRC_ALPHA &&
                                  DS_FACTOR_ONE_MINUS_SRC_ALPHA == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA &&
                                  DS_FACTOR_DST_ALPHA == VK_BLEND_FACTOR_DST_ALPHA &&
                                  DS_FACTOR_ONE_MINUS_DST_ALPHA == VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA &&
                                  DS_FACTOR_CONSTANT_COLOR == VK_BLEND_FACTOR_CONSTANT_COLOR &&
                                  DS_FACTOR_ONE_MINUS_CONSTANT_COLOR == VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR &&
                                  DS_FACTOR_CONSTANT_ALPHA == VK_BLEND_FACTOR_CONSTANT_ALPHA &&
                                  DS_FACTOR_ONE_MINUS_CONSTANT_ALPHA == VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA &&
                                  DS_FACTOR_SRC_ALPHA_SATURATE == VK_BLEND_FACTOR_SRC_ALPHA_SATURATE &&
                                  DS_FACTOR_SRC1_COLOR == VK_BLEND_FACTOR_SRC1_COLOR &&
                                  DS_FACTOR_ONE_MINUS_SRC1_COLOR == VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR &&
                                  DS_FACTOR_SRC1_ALPHA == VK_BLEND_FACTOR_SRC1_ALPHA &&
                                  DS_FACTOR_ONE_MINUS_SRC1_ALPHA == VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA
                              ? 1
                              : -1];
typedef char ds_component_vk[DS_COMPONENT_R == VK_COLOR_COMPONENT_R_BIT && DS_COMPONENT_G == VK_COLOR_COMPONENT_G_BIT &&
                                     DS_COMPONENT_B == VK_COLOR_COMPONENT_B_BIT &&
                                     DS_COMPONENT_A == VK_COLOR_COMPONENT_A_BIT
                                 ? 1
                                 : -1];
typedef char ds_polygon_vk[DS_POLYGON_FILL == VK_POLYGON_MODE_FILL && DS_POLYGON_LINE == VK_POLYGON_MODE_LINE &&
                                   DS_POLYGON_POINT == VK_POLYGON_MODE_POINT
                               ? 1
                               : -1];
typedef char ds_cull_vk[DS_CULL_NONE == VK_CULL_MODE_NONE && DS_CULL_FRONT == VK_CULL_MODE_FRONT_BIT &&
                                DS_CULL_BACK == VK_CULL_MODE_BACK_BIT &&
                                DS_CULL_FRONT_AND_BACK == VK_CULL_MODE_FRONT_AND_BACK
                            ? 1
                            : -1];
typedef char
    ds_cmp_vk[DS_CMP_NEVER == VK_COMPARE_OP_NEVER && DS_CMP_LESS == VK_COMPARE_OP_LESS &&
                      DS_CMP_EQUAL == VK_COMPARE_OP_EQUAL && DS_CMP_LESS_OR_EQUAL == VK_COMPARE_OP_LESS_OR_EQUAL &&
                      DS_CMP_GREATER == VK_COMPARE_OP_GREATER && DS_CMP_NOT_EQUAL == VK_COMPARE_OP_NOT_EQUAL &&
                      DS_CMP_GREATER_OR_EQUAL == VK_COMPARE_OP_GREATER_OR_EQUAL && DS_CMP_ALWAYS == VK_COMPARE_OP_ALWAYS
                  ? 1
                  : -1];
typedef char ds_stencil_vk[DS_STENCIL_KEEP == VK_STENCIL_OP_KEEP && DS_STENCIL_ZERO == VK_STENCIL_OP_ZERO &&
                                   DS_STENCIL_REPLACE == VK_STENCIL_OP_REPLACE &&
                                   DS_STENCIL_INCREMENT_AND_CLAMP == VK_STENCIL_OP_INCREMENT_AND_CLAMP &&
                                   DS_STENCIL_DECREMENT_AND_CLAMP == VK_STENCIL_OP_DECREMENT_AND_CLAMP &&
                                   DS_STENCIL_INVERT == VK_STENCIL_OP_INVERT &&
                                   DS_STENCIL_INCREMENT_AND_WRAP == VK_STENCIL_OP_INCREMENT_AND_WRAP &&
                                   DS_STENCIL_DECREMENT_AND_WRAP == VK_STENCIL_OP_DECREMENT_AND_WRAP
                               ? 1
                               : -1];

/* vertex attribute format from the size code (bits 21-26) and component type (27-29): 1 snorm, 2 unorm, 3 sint,
   4 uint, 5 uscaled, 6 sscaled, 7 float */
static VkFormat attr_format(u32 size, u32 ty, int bgra) {
#define BY(sn, un, si, ui, us, ss, fl)                                                                                 \
    (ty == 1 ? sn : ty == 2 ? un : ty == 3 ? si : ty == 4 ? ui : ty == 5 ? us : ty == 6 ? ss : fl)
    /* Vulkan has no 32-bit scaled formats, and an integer format would hand the float input the integers' bits */
    if ((ty == 5 || ty == 6) && (size == 0x01 || size == 0x02 || size == 0x04 || size == 0x12)) {
        LOG_LIMIT(1, "vulkan: 32-bit scaled vertex attributes aren't done yet (read as 0,0,0,1)\n");
        return VK_FORMAT_UNDEFINED;
    }
    switch (size) {
        case 0x01:
            return BY(VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_R32G32B32A32_SINT,
                      VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED,
                      VK_FORMAT_R32G32B32A32_SFLOAT);
        case 0x02:
            return BY(VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_R32G32B32_SINT, VK_FORMAT_R32G32B32_UINT,
                      VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_R32G32B32_SFLOAT);
        case 0x04:
            return BY(VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_R32G32_SINT, VK_FORMAT_R32G32_UINT,
                      VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_R32G32_SFLOAT);
        case 0x12:
            return BY(VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_R32_SINT, VK_FORMAT_R32_UINT,
                      VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_R32_SFLOAT);
        case 0x03:
            return BY(VK_FORMAT_R16G16B16A16_SNORM, VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_SINT,
                      VK_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R16G16B16A16_USCALED, VK_FORMAT_R16G16B16A16_SSCALED,
                      VK_FORMAT_R16G16B16A16_SFLOAT);
        case 0x05:
            return BY(VK_FORMAT_R16G16B16_SNORM, VK_FORMAT_R16G16B16_UNORM, VK_FORMAT_R16G16B16_SINT,
                      VK_FORMAT_R16G16B16_UINT, VK_FORMAT_R16G16B16_USCALED, VK_FORMAT_R16G16B16_SSCALED,
                      VK_FORMAT_R16G16B16_SFLOAT);
        case 0x0F:
            return BY(VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_SINT, VK_FORMAT_R16G16_UINT,
                      VK_FORMAT_R16G16_USCALED, VK_FORMAT_R16G16_SSCALED, VK_FORMAT_R16G16_SFLOAT);
        case 0x1B:
            return BY(VK_FORMAT_R16_SNORM, VK_FORMAT_R16_UNORM, VK_FORMAT_R16_SINT, VK_FORMAT_R16_UINT,
                      VK_FORMAT_R16_USCALED, VK_FORMAT_R16_SSCALED, VK_FORMAT_R16_SFLOAT);
        case 0x0A:
            if (bgra && (ty == 2 || ty == 7)) return VK_FORMAT_B8G8R8A8_UNORM;
            return BY(VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SINT,
                      VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_USCALED, VK_FORMAT_R8G8B8A8_SSCALED,
                      VK_FORMAT_R8G8B8A8_UNORM);
        case 0x13:
            return BY(VK_FORMAT_R8G8B8_SNORM, VK_FORMAT_R8G8B8_UNORM, VK_FORMAT_R8G8B8_SINT, VK_FORMAT_R8G8B8_UINT,
                      VK_FORMAT_R8G8B8_USCALED, VK_FORMAT_R8G8B8_SSCALED, VK_FORMAT_R8G8B8_UNORM);
        case 0x18:
            return BY(VK_FORMAT_R8G8_SNORM, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SINT, VK_FORMAT_R8G8_UINT,
                      VK_FORMAT_R8G8_USCALED, VK_FORMAT_R8G8_SSCALED, VK_FORMAT_R8G8_UNORM);
        case 0x1D:
            return BY(VK_FORMAT_R8_SNORM, VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SINT, VK_FORMAT_R8_UINT,
                      VK_FORMAT_R8_USCALED, VK_FORMAT_R8_SSCALED, VK_FORMAT_R8_UNORM);
        case 0x30: /* the type decides the shader's input type too (integer or float): each gets its own format */
            return BY(VK_FORMAT_A2B10G10R10_SNORM_PACK32, VK_FORMAT_A2B10G10R10_UNORM_PACK32,
                      VK_FORMAT_A2B10G10R10_SINT_PACK32, VK_FORMAT_A2B10G10R10_UINT_PACK32,
                      VK_FORMAT_A2B10G10R10_USCALED_PACK32, VK_FORMAT_A2B10G10R10_SSCALED_PACK32,
                      VK_FORMAT_A2B10G10R10_UNORM_PACK32);
        case 0x31: return ty == 3 || ty == 4 ? VK_FORMAT_UNDEFINED : VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    }
#undef BY
    return VK_FORMAT_UNDEFINED;
}
static int vertex_format_ok(VkFormat f) {
    static VkFormat ok[64], bad[64];
    static int nok, nbad;
    if (f == VK_FORMAT_UNDEFINED) return 0;
    for (int i = 0; i < nok; i++)
        if (ok[i] == f) return 1;
    for (int i = 0; i < nbad; i++)
        if (bad[i] == f) return 0;
    VkFormatProperties p;
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &p);
    int r = (p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) != 0;
    if (r && nok < 64) ok[nok++] = f;
    if (!r && nbad < 64) {
        bad[nbad++] = f;
        WARN("vulkan: the GPU can't read vertex format %d (those attributes read as 0,0,0,1)\n", (int)f);
    }
    return r;
}

/* bytes an attribute of a size code (bits 21-26) reads */
static u32 attr_bytes(u32 size) {
    switch (size) {
        case 0x01: return 16;
        case 0x02: return 12;
        case 0x03:
        case 0x04: return 8;
        case 0x05: return 6;
        case 0x13: return 3;
        case 0x18:
        case 0x1B: return 2;
        case 0x1D: return 1;
    }
    return 4; /* 0x0A, 0x0F, 0x12, 0x30, 0x31 */
}
/* the bytes of a component of a vertex attribute of that size, which Vulkan fetches it only from multiples of: a packed
   format's word as one */
static u32 attr_component_bytes(u32 size) {
    switch (size) {
        case 0x03:
        case 0x05:
        case 0x0F:
        case 0x1B: return 2;
        case 0x0A:
        case 0x13:
        case 0x18:
        case 0x1D: return 1;
    }
    return 4;
}

/* ------------------------------------------------------------ resources of a draw */
/* the word at byte off of stage's constant buffer bank, as ds binds it: an inline block's, or guest memory's (0 for
   an unbound buffer) */
static u32 cb_word(const DsState* ds, int stage, u32 bank, u64 off) {
    DsCbBlock in = ds_cb_inline(ds, stage, bank);
    u64 a = bank < DS_CBUFS ? ds->bind.cb_addr[stage][bank] : 0;
    return in.bytes ? ds_inline_word(in, off) : a ? gmem_r32(a + off) : 0;
}
static u32 tex_handle_cb(const DsState* ds, int stage, u32 tcb, const ShTex* st) {
    u32 ci = (st->bindless ? st->bl_cbuf : tcb) & 31, c2i = st->bl2_cbuf & 31;
    u32 h = cb_word(ds, stage, ci, st->cbuf_off * 4);
    if (st->bindless && st->bl2)
        h |= st->bl2_cbuf == SH_HANDLE_IMM ? st->bl2_off : cb_word(ds, stage, c2i, st->bl2_off * 4);
    return h;
}
/* Handles an Ounce program loads from memory (SNX_TEX_MEMORY): the instructions that make them (ShaderInfo.memh)
   run on the draw's constant buffers and the guest memory they load from, a pending write there landed first (as
   gbuf_pointer reads a pointer). A handle in a uniform register pair is the texture's word with the sampler's index
   above it, as a constant buffer's handle holds them; a TEX.B's is its register. Run once a draw for each program
   (vk_memory_handles) */
static u32 memh_cbuf(void* user, u32 bank, u32 off) {
    const DsState* ds = ((const void**)user)[0];
    int stage = (int)(intptr_t)((const void**)user)[1];
    return cb_word(ds, stage, bank, off);
}
int vk_memh_mem(void* user, u64 address, u32* words, u32 count) {
    (void)user;
    u64 cpu = 0;
    if (!address || gmmu_run(address, 4ull * count, &cpu) < 4ull * count) return 0;
    vk_buf_mem_need(address, 4ull * count);
    vk_gmem_words(address, words, count);
    return 1;
}
u32 vk_memory_handles(const ShaderInfo* si, const struct Sm86EvalIo* io, u32* out) {
    u32 probes[2 * SH_MAXTEX], values[2 * SH_MAXTEX], np = 0, found = 0;
    int nt = si->ntex > SH_MAXTEX ? SH_MAXTEX : si->ntex;
    for (int i = 0; i < nt; i++) {
        const ShTex* st = &si->tex[i];
        out[i] = 0;
        if (!(st->flags & SNX_TEX_MEMORY) || st->cbuf_off == SH_PROBE_NONE) continue;
        probes[np++] = st->cbuf_off;
        probes[np++] = st->bl2 ? st->bl2_off : st->cbuf_off;
    }
    if (np == 0) return 0;
    u32 nmemh = SH_MEMH_NUM(si->nmemh);
    int evaluated = si->nmemh & SH_MEMH_DIRECT
                        ? direct_eval_memh(si->memh, nmemh, io, probes, np, values)
                        : sm86_eval((const u64(*)[2])si->memh, nmemh, io, probes, np, values);
    if (!evaluated)
        LOG_LIMIT(4, "vulkan: a program's texture handles from memory could not be read (some are 0)\n");
    for (int i = 0, k = 0; i < nt; i++) {
        const ShTex* st = &si->tex[i];
        if (!(st->flags & SNX_TEX_MEMORY)) continue;
        found++;
        if (st->cbuf_off == SH_PROBE_NONE) { /* past any pool's limit: no texture */
            out[i] = 0xFFFFFFFFu;
            continue;
        }
        out[i] = st->bl2 ? (values[k] & 0xFFFFFu) | values[k + 1] << 20 : values[k];
        k += 2;
    }
    return found;
}
/* the draw's handles of a program's memory slots, kept for the draw (g_memh_draw[t_rc] counts the draws) */
static u64 g_memh_draw[RC_SLOTS]; /* for each slot, as g_memh */
static struct {
    const ShaderInfo* si;
    u64 draw;
    int stage;
    u32 h[SH_MAXTEX];
} g_memh[RC_SLOTS][4];
static u32 memh_handle(const DsState* ds, int stage, const ShaderInfo* si, int i) {
    u32 at = 0;
    while (at < 4 && !(g_memh[t_rc][at].si == si && g_memh[t_rc][at].draw == g_memh_draw[t_rc] && g_memh[t_rc][at].stage == stage)) at++;
    if (at == 4) {
        at = (u32)(g_memh_draw[t_rc] + (u64)stage) & 3;
        const void* user[2] = {ds, (const void*)(intptr_t)stage};
        Sm86EvalIo io = {(void*)user, memh_cbuf, vk_memh_mem};
        vk_memory_handles(si, &io, g_memh[t_rc][at].h);
        g_memh[t_rc][at].si = si, g_memh[t_rc][at].draw = g_memh_draw[t_rc], g_memh[t_rc][at].stage = stage;
    }
    return g_memh[t_rc][at].h[i];
}
/* the handle of si's texture slot i: its constant buffer's words (tex_handle_cb), or what the program loads from
   memory (memh_handle) */
static u32 tex_handle(const DsState* ds, int stage, u32 tcb, const ShaderInfo* si, int i) {
    if (si->tex[i].flags & SNX_TEX_MEMORY) return memh_handle(ds, stage, si, i);
    return tex_handle_cb(ds, stage, tcb, &si->tex[i]);
}
/* a slot whose handle is one word of the texture bank tcb (tex_handle_cb's first word, and no second one) */
static int tex_handle_plain(const ShTex* st, u32 tcb) {
    return !(st->flags & SNX_TEX_MEMORY) && !(st->bindless && st->bl2) && (!st->bindless || (st->bl_cbuf & 31) == tcb);
}
#define TEX_HANDLE_SPAN 256 /* words of the texture bank read at once */
/* the handles of si's first n texture slots, as tex_handle gives them: those in the texture bank in guest memory read
   in one read of the words they span. A read of a word there took the general path of guest memory (its pending
   results' lock, the queued releases, the owners) once for each texture of each draw: in one game half of the
   fragment textures' keying, about 0.1 us a draw */
static void tex_handles(const DsState* ds, int stage, u32 tcb, const ShaderInfo* si, int n, u32* out) {
    u32 lo = ~0u, hi = 0, words[TEX_HANDLE_SPAN];
    for (int i = 0; i < n; i++)
        if (tex_handle_plain(&si->tex[i], tcb)) {
            if (si->tex[i].cbuf_off < lo) lo = si->tex[i].cbuf_off;
            if (si->tex[i].cbuf_off > hi) hi = si->tex[i].cbuf_off;
        }
    u64 a = tcb < DS_CBUFS ? ds->bind.cb_addr[stage][tcb] : 0;
    int span = lo <= hi && hi - lo < TEX_HANDLE_SPAN && a && !ds_cb_inline(ds, stage, tcb).bytes;
    if (span) gmem_read(a + (u64)lo * 4, words, ((u64)hi - lo + 1) * 4);
    for (int i = 0; i < n; i++)
        out[i] = span && tex_handle_plain(&si->tex[i], tcb) ? snx_ld_le32((const u8*)&words[si->tex[i].cbuf_off - lo])
                                                             : tex_handle(ds, stage, tcb, si, i);
}

/* a texture binding of a draw: the headers its handle names, and the texture. memo: the way of g_tex_memo the headers
   were kept in, plus one (0 for none), which keeps the slot's view and sampler (tex_bind_view) */
typedef struct {
    u32 handle, have;
    u32 tic[8], tsc[8];
    Surf* t;
    u32 memo;
    u32 over; /* the memo keeps t over a render target: a draw into that target moves no stamp of the tables */
    u32 slot; /* draw_slots=3: the fragment texture slot + 1 that gave x and keeps its view and sampler, 0 for none */
} TexRes;
/* A capture slice shares the original shader state but writes host-only scratch attachments. */
static struct {
    VkCapture* images;
    Surf* snapshot;
    u32 primitive;
    VkDescriptorBufferInfo shadow;
} g_capture_draw;
static Surf* capture_sample(Surf* texture) {
    if (!g_capture_draw.images || texture != g_capture_draw.images->target) return texture;
    if (!g_capture_draw.snapshot) g_capture_draw.snapshot = vk_rt_snapshot(texture, 1);
    return g_capture_draw.snapshot;
}
/* A feedback draw drawn two times (predraw_run). probe: the draw is a candidate, and stage_set_ records each
   fragment texture it binds in place (in tex, n of them, with the textures in place in in_place). phase 1: the save
   draw, whose fragment program fetches texture k of tex. phase 2: the guest's draw, whose textures in place read
   save[k] in place of target[k] */
static struct {
    int probe, phase;
    u32 n, in_place;
    TexRes tex[DS_TARGETS_MAX];
    Surf* target[DS_TARGETS_MAX];
    /* the save attachments, sets of n, in color slots the guest binds no target to (slot): two sets where there is
       room, used in turn by the feedback draws (parity), so the save draw of one draw writes the set that the draw
       before it didn't read. wmask: the slots of the set that the save draw writes */
    Surf* save[2][DS_TARGETS_MAX];
    u8 slot[2][DS_TARGETS_MAX];
    u32 sets, parity, wmask;
    VkSh* fs; /* the save draw's fragment program */
} g_predraw[RC_SLOTS]; /* each draw slot's (vk_render_slot) */
u64 g_vk_predraws, g_vk_predraw_refused;
/* why feedback draws stayed in place, counted by reason (each a literal) for vk_predraw_report, and the save draws
   and guest draws whose target or save attachment was not sampled in place (read from a copy, and not ordered). Each
   draw slot's own (t_rc) */
static struct {
    alignas(64) const char* why[12];
    u64 count[12];
    u64 target_copied, save_copied;
} g_predraw_stats[RC_SLOTS];
static void predraw_refuse(const char* why) {
    g_vk_predraw_refused++;
    typeof(g_predraw_stats[0])* const st = &g_predraw_stats[t_rc];
    u32 i = 0;
    while (i < 12 && st->why[i] && st->why[i] != why) i++;
    if (i == 12) return;
    st->why[i] = why;
    if (!st->count[i]++)
        LOG("vulkan: a draw that samples a target it writes at its own pixel stays in place: it %s\n", why);
}
void vk_predraw_report(void) {
    const char* why[12 * RC_SLOTS] = {0};
    u64 count[12 * RC_SLOTS] = {0}, target_copied = 0, save_copied = 0;
    u32 n = 0;
    for (u32 slot = 0; slot < RC_SLOTS; slot++) { /* the slots' reasons merged */
        for (u32 i = 0; i < 12 && g_predraw_stats[slot].why[i]; i++) {
            u32 k = 0;
            while (k < n && why[k] != g_predraw_stats[slot].why[i]) k++;
            if (k == n) why[n++] = g_predraw_stats[slot].why[i];
            count[k] += g_predraw_stats[slot].count[i];
        }
        target_copied += g_predraw_stats[slot].target_copied;
        save_copied += g_predraw_stats[slot].save_copied;
    }
    for (u32 i = 0; i < n; i++)
        LOG("vulkan: %llu feedback draws stayed in place, each because it %s\n", (unsigned long long)count[i], why[i]);
    if (target_copied || save_copied)
        LOG("vulkan: %llu save draws read their target from a copy, %llu guest draws read their save attachment from a "
            "copy (not in place)\n",
            (unsigned long long)target_copied, (unsigned long long)save_copied);
}
static void predraw_probe(u32 i, const TexRes* x, Surf* t) {
    if (!g_predraw[t_rc].probe || i >= 64) return;
    g_predraw[t_rc].in_place |= i < 32 ? 1u << i : 0;
    if (i >= 32) g_predraw[t_rc].probe = 0; /* the in-place mask takes 32 slots */
    for (u32 k = 0; k < g_predraw[t_rc].n; k++)
        if (g_predraw[t_rc].target[k] == t) return;
    if (g_predraw[t_rc].n == DS_TARGETS_MAX) {
        g_predraw[t_rc].probe = 0;
        return;
    }
    g_predraw[t_rc].tex[g_predraw[t_rc].n] = *x;
    g_predraw[t_rc].target[g_predraw[t_rc].n++] = t;
}
static Surf* predraw_sample(int i, Surf* t) {
    if (g_predraw[t_rc].phase != 2 || i >= 32 || !(g_predraw[t_rc].in_place >> i & 1)) return t;
    for (u32 k = 0; k < g_predraw[t_rc].n; k++)
        if (g_predraw[t_rc].target[k] == t) return g_predraw[t_rc].save[g_predraw[t_rc].parity][k];
    return t;
}

/* The counts of what the draws' lookups found (VkDrawCounts), and the counts of the renderer at the last report
   (vk_render_stats_log), which tell how much of a draw's setup a later draw can keep: the kept draw states, the
   constant buffer and texture lookups, the descriptor sets, the submissions and the write tracking epochs. Each
   thread's own */
static _Thread_local struct {
    VkDrawCounts n, was;
    u32 epoch; /* the last draw's write tracking epoch */
    u64 present, drawn, kept, dset_new, dset_reused, targets_kept, submits[VK_SUB_N];
    u64 restrided, restrides; /* the vertex streams restrided so far (restride), and at the last report */
    u32 ww_epoch;
    u64 heap_buffer_calls, heap_buffer_hits, heap_image_calls, heap_image_hits, heap_cb_addresses;
} g_stats;
/* by TIC index, the present (tic_stamp) that a draw last named it in: VK_SLOT_TICS counts each index once a present,
   with no walk. One table for each thread that sets up draws (t_rc), not in g_stats: 2 MiB of thread-local storage
   is more than the stack of a thread made with less, which glibc then refuses to start (EINVAL) */
static u16 g_tic_seen[RC_SLOTS][1u << 20];
/* a present's stamp in g_tic_seen: never 0, the stamp of an index that no draw named */
static u16 tic_stamp(void) { return (u16)(g_vk_present % 65535u + 1u); }
/* the bytes of the constant buffers that cb_get copied from the CPU (VK_CB_COPIED) since the last statistics line */
static u64 g_cb_copied_bytes;
/* for the statistics (the GPU plan's M12m): the nanoseconds of those copies, timed one in CB_TIME_EVERY and taken as
   that many, so that the clock reads cost the copies little */
#define CB_TIME_EVERY 16u
static u64 g_cb_copied_ns;
static u64 g_cb_padded; /* constant buffers by address padded with zeros past a short binding (cb_pad) */
/* draw_slots (cb_table_slots): the banks a draw took from their slots, looked up in place, took at the GPU mirror's
   address, staged as inline blocks, looked up the old way (not kept), and the tables a stage took whole, made the same as their set's last, and staged; with draw_state_check, the
   slots found wrong */
enum {
    SLOT_KEPT,
    SLOT_PLACE,
    SLOT_INLINE,
    SLOT_LOOKUP,
    SLOT_TABLE_KEPT,
    SLOT_TABLE_SAME,
    SLOT_TABLE_STAGED,
    SLOT_WRONG,
    SLOT_IN_KEPT,
    SLOT_IN_PLACE,
    SLOT_IN_LOOKUP,
    SLOT_ST_KEPT,
    SLOT_ST_PLACE,
    SLOT_ST_LOOKUP,
    /* the events a kept slot read in place met: its stamps asked again for a new submission, a barrier, a write
          in place over its pages; ended by its region or a blk bit on its pages, by its region gone at the restamp,
          and every slot of a table ended by a change of the mappings */
    SLOT_EV_SUB,
    SLOT_EV_BAR,
    SLOT_EV_WRITE,
    SLOT_EV_REGION,
    SLOT_EV_GONE,
    SLOT_EV_MAP,
    SLOT_TX_KEPT,
    SLOT_TX_RESOLVED, /* the fragment key's texture slots: kept, and looked up (draw_slots=3) */
    /* the fragment keys past the draw before's: from the table, made (its textures resolved), found stale */
    SLOT_FK_TABLE,
    SLOT_FK_MADE,
    SLOT_FK_STALE,
    /* the kept shaders' fold seals: held with no read, and the words read (an event, or no seal yet) */
    SLOT_SEAL_KEPT,
    SLOT_SEAL_READ,
    SLOT_SET_FIELDS,
    SLOT_SET_KEYED, /* the stage sets found by their writes' fields, and by their key */
    SLOT_CHOSEN_KEPT,
    SLOT_CHOSEN_ASKED, /* the chosen translations' seals: held, and the chooser asked */
    SLOT_VIEW_KEPT,
    SLOT_SMP_KEPT, /* the views and samplers a texture slot kept, with no lookup of the memo */
    /* nvn_binds: the reads in place that took the bind's translation (2), that found it the same as their own walk
          of the GMMU (1), and that had none (none made, or of other mappings) */
    SLOT_B_TAKEN,
    SLOT_B_AGREE,
    SLOT_B_NONE,
    /* the kept draws' vertex formats held by their id, and compared (vertex_format_holds) */
    SLOT_VF_BY_ID,
    SLOT_VF_COMPARED,
    SLOT_MIRROR, /* the banks taken at the GPU mirror's address (after the rows that the tests read by number) */
    SLOT_N
};
static u64 g_slot_n[SLOT_N];
/* tex_ix's counts: entries taken by the stamps and by their events, entries made, resolves not kept and
   not kept for an event during the resolve, the checks
   that failed by the first event met */
enum { TX_IX_STAMPS, TX_IX_EVENTS, TX_IX_MADE, TX_IX_UNKEPT, TX_IX_RACED, TX_IX_F_SURFACE, TX_IX_F_KIND, TX_IX_F_GENS,
       TX_IX_F_HEADERS, TX_IX_F_TEXTURE, TX_IX_TABLE,
       /* the event index: entries cleared by a logged event, logs that told nothing (every entry cleared), entries
          made with no index */
       TX_IX_EV_CLEARED, TX_IX_EV_ALL, TX_IX_UNINDEXED,
       TX_IX_EV_MISSED, /* draw_state_check: an indexed entry not cleared whose generations moved */
       TX_IX_EV_SWEPT,  /* the index swept of its stale nodes, when none was free */
       TX_IX_N };
static u64 g_tx_ix_n[TX_IX_N];
/* tex_ix's causes, for finding which events end its entries (the log's "why" line): by the space and range whose
   generations moved, the texture's check split, the stamps that moved during a resolve, and the kinds of entry made */
enum { TW_HDR_GPU, TW_HDR_WRITE, TW_HDR_TAKE, TW_TEX_GPU, TW_TEX_WRITE, TW_TEX_TAKE, TW_GENS_RT, TW_TEX_RECHECK,
       TW_TEX_WGEN, TW_R_GW, TW_R_ADDS, TW_R_IMG, TW_R_TAKE, TW_R_PRESENT, TW_R_SURF, TW_R_WW, TW_R_MAP, TW_R_EGEN,
       TW_MADE_RT, TW_MADE_WRITTEN, TW_MADE_PLAIN, TW_HDR_COMPARED, TW_HDR_KEPT, TW_R_OVERFLOW, TW_TEX_ASKED, TW_TEX_HELD,
       TW_WRONG_TAKE, TW_WRONG_TABLE, TW_N };
static u64 g_tx_why[TW_N];
static u64 g_slot_total[SLOT_N]; /* since the start: the statistics line zeroes g_slot_n */
/* with cb_bda, the stages' constant buffer tables staged, and those the same as the stage's last in the frame (cb_table) */
static u64 g_cb_tables_staged, g_cb_tables_kept, g_cb_tables_memo; /* memo: taken with no lookup */
static u64 g_cb_banks_memo; /* banks of the other tables whose entries came from the last table */
void vk_draw_counts(VkDrawCounts* c) {
    *c = g_stats.n;
    VkDescriptorHeapStats heaps; /* the kept descriptors of the heaps' lasting part that draw_state_check=1 found wrong */
    vk_descriptor_heaps_get_stats(&heaps);
    c->differs += heaps.lasting_differs;
}
/* Why tex_resolve resolved a handle again (the memo missed), for vk_render_stats_log: no way holds the handle, a way
   holds it for another draw state or other pools, the surface table moved at the texture's address, its headers were
   written, a storage image is pending over it, a result is pending over what it read, a GPU-side write on the
   headers' pages, or the target it kept is undefined. MEMO_UNKEPT counts the textures resolved that are not kept: over
   a render target that is not the texture itself, their next draw misses again */
enum {
    MEMO_WAY,
    MEMO_STATE,
    MEMO_SURFACE,
    MEMO_HEADERS,
    MEMO_IMAGE,
    MEMO_PENDING,
    MEMO_GPU,
    MEMO_UNDEFINED,
    MEMO_UNKEPT,
    MEMO_DRAWN,
    MEMO_OVER_DIFFERS,
    MEMO_CAUSES
};
static _Thread_local u64 g_memo_miss[MEMO_CAUSES]; /* TEST */
/* For the statistics (the GPU plan's C-b): why draw_holds said no, by its first failed check, and the draws that
   found no entry of their key in the table (HOLD_NONE) */
enum {
    HOLD_PATH,
    HOLD_FOLD,
    HOLD_HEAPS,
    HOLD_KEY,
    HOLD_VFORMAT,
    HOLD_XFB,
    HOLD_WINDOW,
    HOLD_SWIZZLE,
    HOLD_CHOSEN,
    HOLD_CB,
    HOLD_CODE,
    HOLD_NONE,
    HOLD_N
};
static u64 g_hold_fail[HOLD_N];
static _Thread_local int t_hold_why; /* the last hold_no's why: draw_find takes the last entry's key past HOLD_KEY */
static u64 g_key_kept; /* the draws that took the last entry's key so (draw_find) */
static int hold_no(int why) {
    g_hold_fail[why]++;
    t_hold_why = why;
    return 0;
}
/* Runs of draws (docs/dev/gpu-draw-path.md step 5). An SM86 draw's push is only where its block starts
   (push.x), and its vertex program adds DrawIndex blocks to it (ShCaps.draw_index). So a draw that records nothing after
   the draw before it, of the same kind (indexed or not), whose block is the next after the last one, joins that
   draw's run: one indirect draw then draws them all, with push.x the first block. The run waits here, and any other
   command recorded on the thread records it first (rec_run_end), so its draws keep their place. A run of one draw is
   recorded as the plain draw it is */
#define RUN_MAX 256u
typedef struct {
    VkCommandBuffer cb;
    u32 begun; /* vk_cb_begun's count when it started */
    u32 n, indexed, first_at;
    /* the push the run shares: its uvec4 at byte push_off, whose word at_word is the first block's place (run_draw) */
    u32 push_off, at_word, push_n, push[4]; /* push_n: the words pushed, 1 for the heaps' place alone */
    VkDrawIndexedIndirectCommand rec[RUN_MAX]; /* a draw that is not indexed takes its first four words */
} DrawRun;
static DrawRun g_run; /* under vk_lock, as g_draw_run */
static u64 g_run_draws, g_run_calls; /* for the statistics: draws that went in runs, and the calls they took */
static void run_record(const DrawRun* r, u32 n);
void vk_draw_run_end(void) {
    g_draw_run = 0; /* first: the commands below record nothing of the run again */
    DrawRun* r = &g_run;
    const u32 n = r->n;
    r->n = 0;
    if (!n) return;
    g_run_draws += n;
    g_run_calls++;
    t_rec_neutral++; /* the run's own draws, which a continuation's run follows (g_rec_seq) */
    run_record(r, n);
    t_rec_neutral--;
}
static void run_record(const DrawRun* r, u32 n) {
    const VkDrawIndexedIndirectCommand* x = r->rec;
    if (n == 1) {
        if (r->indexed)
            rec_CmdDrawIndexed(r->cb, x->indexCount, x->instanceCount, x->firstIndex, x->vertexOffset, x->firstInstance);
        else
            rec_CmdDraw(r->cb, x->indexCount, x->instanceCount, x->firstIndex, (u32)x->vertexOffset);
        return;
    }
    const u32 stride = r->indexed ? sizeof(VkDrawIndexedIndirectCommand) : sizeof(VkDrawIndirectCommand);
    VkBuffer buf;
    u64 off;
    u8* p = vk_stage_upload_own((u64)n * stride, 16, VK_UPLOAD_RUNS, &buf, &off);
    if (!p) { /* no room: each draw by itself */
        for (u32 i = 0; i < n; i++) {
            u32 at[4] = {r->push[0], r->push[1], r->push[2], r->push[3]};
            at[r->at_word] = r->first_at + i * SH_DRAW_STRIDE;
            rec_CmdPushConstants(r->cb, g_vk_playout, VK_PUSH_STAGES, r->push_off, r->push_n * 4, at);
            if (r->indexed)
                rec_CmdDrawIndexed(r->cb, x[i].indexCount, x[i].instanceCount, x[i].firstIndex, x[i].vertexOffset,
                                   x[i].firstInstance);
            else
                rec_CmdDraw(r->cb, x[i].indexCount, x[i].instanceCount, x[i].firstIndex, (u32)x[i].vertexOffset);
        }
        return;
    }
    for (u32 i = 0; i < n; i++)
        if (r->indexed)
            memcpy(p + (u64)i * stride, &x[i], stride);
        else {
            const VkDrawIndirectCommand d = {x[i].indexCount, x[i].instanceCount, x[i].firstIndex, (u32)x[i].vertexOffset};
            memcpy(p + (u64)i * stride, &d, stride);
        }
    rec_CmdDrawIndirect(r->cb, r->indexed, buf, off, VK_NULL_HANDLE, 0, n, stride);
}
/* whether a run's push holds the texture words of SH_PUSH_TEX_WORDS with the block's place: a Maxwell draw's without
   heaps. An SM86 draw pushes its place at byte 0, a Maxwell draw with heaps at SH_PUSH_BLOCK_AT_HEAPS, alone */
static inline int run_tex_words(void) { return !g_shader_sm86 && !g_spirv_translate.block_heaps; }
/* a draw's whole push with descriptor heaps: around the stage sets' address slots (vk_descriptor_heap_push_at). The
   third set's slot is in the push block (the texture words' z and w), which a program that reads the whole block reads
   (a vertex program that fetches its attributes): zeros where the draw binds no third set (third: its set is bound) */
static void heaps_push(VkCommandBuffer cb, const float* pc, int third) {
    const u32 n = vk_push_bytes();
    const u32 piece[3][2] = {{0, vk_descriptor_heap_push_at(0)},
                             {vk_descriptor_heap_push_at(0) + 8, vk_descriptor_heap_push_at(1)},
                             {vk_descriptor_heap_push_at(1) + 8, vk_descriptor_heap_push_at(2)}};
    for (u32 i = 0; i < 3 && piece[i][0] < n; i++) {
        const u32 end = piece[i][1] < n ? piece[i][1] : n;
        rec_CmdPushConstants(cb, g_vk_playout, VK_PUSH_STAGES, piece[i][0], end - piece[i][0],
                             (const u8*)pc + piece[i][0]);
    }
    if (!third && vk_descriptor_heap_push_at(2) + 8 <= n)
        rec_CmdPushConstants(cb, g_vk_playout, VK_PUSH_STAGES, vk_descriptor_heap_push_at(2), 8, (const u32[2]){0, 0});
}
/* an SM86 draw whose block starts at at, which may join the run before it: count, instances, first (the
   first index, or vertex), voffset (the vertex offset of an indexed draw) and base_instance as its draw command has
   them. can: whether a run may hold it (a pipeline with no stage between the vertex and fragment programs). push: the
   uvec4 that the draw pushes at byte push_off, with at in its word at_word: an SM86 program's at byte 0, a Maxwell
   program's at SH_PUSH_TEX_WORDS (SH_PUSH_BLOCK_AT is its z) */
static void run_draw(VkCommandBuffer cb, int indexed, u32 count, u32 instances, u32 first, i32 voffset,
                     u32 base_instance, u32 at, int can, u32 push_off, const u32 push[4]) {
    DrawRun* r = &g_run;
    /* a record's own first instance needs drawIndirectFirstInstance, where the device has none a draw of another
       joins none */
    can = can && (base_instance == 0 || g_vk.feat.drawIndirectFirstInstance);
    const VkDrawIndexedIndirectCommand x = {count, instances, first, indexed ? voffset : (i32)base_instance,
                                            indexed ? base_instance : 0};
    if (g_draw_run && can && r->cb == cb && r->begun == vk_cb_begun() && r->indexed == (u32)indexed &&
        r->n < RUN_MAX && at == r->first_at + r->n * SH_DRAW_STRIDE) {
        r->rec[r->n++] = x;
        return;
    }
    rec_run_end();
    /* with heaps a Maxwell draw's place alone (SH_PUSH_BLOCK_AT_HEAPS): the words after it are the fragment set's slot */
    const u32 push_n = push_off == SH_PUSH_BLOCK_AT_HEAPS ? 1 : 4;
    rec_CmdPushConstants(cb, g_vk_playout, VK_PUSH_STAGES, push_off, push_n * (u32)sizeof push[0], push);
    if (!can) {
        if (indexed)
            rec_CmdDrawIndexed(cb, count, instances, first, voffset, base_instance);
        else
            rec_CmdDraw(cb, count, instances, first, base_instance);
        return;
    }
    *r = (DrawRun){.cb = cb, .begun = vk_cb_begun(), .n = 1, .indexed = (u32)indexed, .first_at = at,
                   .push_off = push_off,
                   .at_word = push_off == SH_PUSH_TEX_WORDS ? (SH_PUSH_BLOCK_AT - SH_PUSH_TEX_WORDS) / 4 : 0,
                   .push_n = push_n,
                   .push = {push[0], push[1], push[2], push[3]}};
    r->rec[0] = x;
    g_draw_run = 1;
}
static u64 g_dset_offset_only; /* desc_set_cached's count for the GPU plan's M3b, below */
/* The index buffer a command buffer has bound (the GPU plan's B3): a draw of the same buffer and index type at a
   later offset by a whole number of indices draws from that binding, its first index moved by them, instead of
   binding the buffer again at its own offset. The GPU reads the same indices: firstIndex counts from the binding's
   offset, and the binding holds to the buffer's end either way. A racing game bound it about 1,700 times a present,
   once for each indexed draw. begun is vk_cb_begun's count when it was bound: a command buffer begun again (a handle
   used again) binds anew. Draws with records of the guest's (indirect) hold their own first index, and keep the
   binding only at the same offset */
static struct {
    u32 begun;
    VkCommandBuffer cb;
    VkBuffer buf;
    VkDeviceSize at;
    VkIndexType type;
} g_ib[RC_SLOTS];
static u64 g_ib_binds, g_ib_kept; /* for the statistics */
/* and why each bind was one: another command buffer, buffer, index type, an earlier offset, another offset that no
   first index reaches */
static u64 g_ib_why[5];
static u32 index_bind(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize at, VkIndexType type, int may_move) {
    const u32 shift = type == VK_INDEX_TYPE_UINT32 ? 2u : type == VK_INDEX_TYPE_UINT16 ? 1u : 0u;
    const u32 mask = (1u << shift) - 1u;
    if (g_ib[t_rc].cb == cb && g_ib[t_rc].begun == vk_cb_begun() && g_ib[t_rc].buf == buf && g_ib[t_rc].type == type &&
        at >= g_ib[t_rc].at) {
        const VkDeviceSize diff = at - g_ib[t_rc].at;
        if (!diff || (may_move && !(diff & mask) && (diff >> shift) < (1u << 30))) {
            g_ib_kept++;
            return (u32)(diff >> shift);
        }
    }
    g_ib_why[g_ib[t_rc].cb != cb || g_ib[t_rc].begun != vk_cb_begun() ? 0
             : g_ib[t_rc].buf != buf                                  ? 1
             : g_ib[t_rc].type != type                                ? 2
             : at < g_ib[t_rc].at                                     ? 3
                                                                      : 4]++;
    VkDeviceSize bind_at = at;
    if (may_move && buf && buf == vk_mirror_buffer_fast() && !(at & mask)) {
        const VkDeviceSize win = (1ull << 30) << shift;
        if (shift >= 2 && at < win)
            bind_at = 0;
        else
            bind_at = at > (win >> 1) ? ((at - (win >> 1)) & ~((1ull << 20) - 1)) : 0;
    }
    rec_CmdBindIndexBuffer(cb, buf, bind_at, type);
    g_ib[t_rc].begun = vk_cb_begun();
    g_ib[t_rc].cb = cb;
    g_ib[t_rc].buf = buf;
    g_ib[t_rc].at = bind_at;
    g_ib[t_rc].type = type;
    g_ib_binds++;
    return (u32)((at - bind_at) >> shift);
}
/* desc_set_cached's counts for the GPU plan's M3c, [0] the stages' sets, [1] their texture sets (split sets): the new
   sets, and those of them whose writes an earlier frame's set had */
static u64 g_dset_new_kind[2], g_dset_earlier[2];
#define DSET_BIND_MAX 64u
static u64 g_dset_moved[2 * DS_GFX_STAGES][DSET_BIND_MAX];
static u32 g_dset_moved_type[2 * DS_GFX_STAGES][DSET_BIND_MAX];
static void memo_miss_log(u64 presents) {
    static u64 was[MEMO_CAUSES];
    u64 d[MEMO_CAUSES];
    for (int i = 0; i < MEMO_CAUSES; i++) d[i] = g_memo_miss[i] - was[i], was[i] = g_memo_miss[i];
    const double p = (double)presents;
    LOG("vulkan: texture memo misses a present: %.1f no way, %.1f other state, %.1f surface epoch, %.1f headers, %.1f "
        "image, %.1f pending, %.1f GPU write, %.1f undefined target, %.1f target drawn or memory written under a "
        "texture over it; %.1f not kept (over a target)\n",
        (double)d[MEMO_WAY] / p, (double)d[MEMO_STATE] / p, (double)d[MEMO_SURFACE] / p, (double)d[MEMO_HEADERS] / p,
        (double)d[MEMO_IMAGE] / p, (double)d[MEMO_PENDING] / p, (double)d[MEMO_GPU] / p, (double)d[MEMO_UNDEFINED] / p,
        (double)d[MEMO_DRAWN] / p, (double)d[MEMO_UNKEPT] / p);
    if (d[MEMO_OVER_DIFFERS])
        LOG("vulkan: draw_state_check=1: %llu textures kept over a target differed from those resolved again\n",
            (unsigned long long)d[MEMO_OVER_DIFFERS]);
}
/* fs_key's answers a present (VkDrawCounts.fs) */
static void fs_count_log(const VkDrawCounts* n, const VkDrawCounts* w, u64 presents) {
    double d[VK_FS_N];
    for (int i = 0; i < VK_FS_N; i++) d[i] = (double)(n->fs[i] - w->fs[i]) / (double)presents;
    LOG("vulkan: fragment keys a present: %.1f the draw before's, made again for %.1f none kept, %.1f another program "
        "or state, %.1f other pools, %.1f a GPU write, %.1f a "
        "result added, %.1f a storage image added, %.1f a target taken, %.1f the surface table, %.1f an epoch, %.1f a "
        "present, %.1f other handles, %.1f a texture not quiet; not kept for %.1f programs with images and %.1f "
        "textures the memo doesn't keep\n",
        d[VK_FS_KEPT], d[VK_FS_NONE], d[VK_FS_PROGRAM], d[VK_FS_POOLS], d[VK_FS_GPU], d[VK_FS_RESULTS], d[VK_FS_IMAGES],
        d[VK_FS_TAKE], d[VK_FS_SURFACES], d[VK_FS_EPOCH], d[VK_FS_PRESENT], d[VK_FS_HANDLES], d[VK_FS_QUIET],
        d[VK_FS_UNKEPT_IMAGES], d[VK_FS_UNKEPT_TEXTURES]);
}
u64 vk_render_restrided(void) { return g_stats.restrided; }
static void vk_render_prep_log(void);
static void tex_probe_log(void);
static void cb_move_log(void);
void vk_render_stats_log(void) {
    bp_log();
    vk_render_prep_log();
    tex_probe_log();
    cb_move_log();
    const VkDrawCounts* n = &g_stats.n;
    const VkDrawCounts* w = &g_stats.was;
    u64 presents = g_vk_present - g_stats.present, submits = 0, periodic = vk_submits(VK_SUB_PERIODIC);
    u64 was_submits = 0;
    for (int i = 0; i < VK_SUB_N; i++) {
        submits += vk_submits(i);
        was_submits += g_stats.submits[i];
    }
    u32 epoch = vk_ww_epoch();
    if (!presents) presents = 1;
    memo_miss_log(presents);
    fs_count_log(n, w, presents);
    vk_tic_state_log(presents);
    vk_pool_gpu_log(presents);
    if ((g_settings.writer_barriers || g_spirv_translate.pool_map) && g_vk.has_unified_layouts) {
        static VkWriterCounts was;
        VkWriterCounts c;
        vk_surf_writer_counts(&c);
        LOG("vulkan: barriers at the writer, a present: %.1f surfaces in %.1f batches; of today's %.1f reader barriers "
            "after a write, %.1f covered by a batch, earlier or at the next pass, %.1f in compute alone, %.1f left out of "
            "draws; %.1f writes not listed (the list full)\n",
            (double)(c.batched - was.batched) / (double)presents, (double)(c.batches - was.batches) / (double)presents,
            (double)(c.readers - was.readers) / (double)presents, (double)(c.covered - was.covered) / (double)presents,
            (double)(c.compute - was.compute) / (double)presents, (double)(c.dropped - was.dropped) / (double)presents,
            (double)(c.full - was.full) / (double)presents);
        was = c;
    }
    LOG("vulkan: draw states in the last %llu presents: %llu draws, %llu kept an earlier draw's (%llu the last "
        "draw's, %llu one from the table), %llu found one that a later check made again; %llu kept in the table "
        "(%llu putting another out), %llu groups hashed. A present: %.1f submissions (%.1f periodic), %.1f write "
        "tracking epochs (%.1f with draws)\n",
        (unsigned long long)presents, (unsigned long long)(vk_drawn() - g_stats.drawn),
        (unsigned long long)(g_vk_draw_kept - g_stats.kept), (unsigned long long)(n->last - w->last),
        (unsigned long long)(n->table - w->table), (unsigned long long)(n->late - w->late),
        (unsigned long long)(n->made - w->made), (unsigned long long)(n->evicted - w->evicted),
        (unsigned long long)(n->hashed - w->hashed), (double)(submits - was_submits) / (double)presents,
        (double)(periodic - g_stats.submits[VK_SUB_PERIODIC]) / (double)presents,
        (double)(u32)(epoch - g_stats.ww_epoch) / (double)presents, (double)(n->epochs - w->epochs) / (double)presents);
    LOG("vulkan: kept draws' checks that failed in the last %llu presents: path %llu, folds %llu, "
        "heaps %llu, owner or topology %llu, vertex format %llu, capture %llu, window %llu, "
        "swizzle %llu, translation chosen %llu, constant buffer words %llu, shader code written %llu; no entry of "
        "the key %llu; the last entry's key taken %llu\n",
        (unsigned long long)presents, (unsigned long long)g_hold_fail[HOLD_PATH],
        (unsigned long long)g_hold_fail[HOLD_FOLD],
        (unsigned long long)g_hold_fail[HOLD_HEAPS], (unsigned long long)g_hold_fail[HOLD_KEY],
        (unsigned long long)g_hold_fail[HOLD_VFORMAT], (unsigned long long)g_hold_fail[HOLD_XFB],
        (unsigned long long)g_hold_fail[HOLD_WINDOW], (unsigned long long)g_hold_fail[HOLD_SWIZZLE],
        (unsigned long long)g_hold_fail[HOLD_CHOSEN], (unsigned long long)g_hold_fail[HOLD_CB],
        (unsigned long long)g_hold_fail[HOLD_CODE], (unsigned long long)g_hold_fail[HOLD_NONE],
        (unsigned long long)g_key_kept);
    memset(g_hold_fail, 0, sizeof g_hold_fail);
    g_key_kept = 0;
    LOG("vulkan: index buffer binds in the last %llu presents: %llu, and %llu draws kept the last binding; the binds "
        "for %llu another command buffer, %llu another buffer, %llu another index type, %llu an earlier offset, %llu "
        "an offset that no first index reaches\n",
        (unsigned long long)presents, (unsigned long long)g_ib_binds, (unsigned long long)g_ib_kept,
        (unsigned long long)g_ib_why[0], (unsigned long long)g_ib_why[1], (unsigned long long)g_ib_why[2],
        (unsigned long long)g_ib_why[3], (unsigned long long)g_ib_why[4]);
    g_ib_binds = g_ib_kept = 0;
    memset(g_ib_why, 0, sizeof g_ib_why);
    if (g_spirv_translate.draw_index) {
        LOG("vulkan: draw runs in the last %llu presents: %llu draws in %llu calls (%.1f draws a call)\n",
            (unsigned long long)presents, (unsigned long long)g_run_draws, (unsigned long long)g_run_calls,
            g_run_calls ? (double)g_run_draws / (double)g_run_calls : 0.0);
        g_run_draws = g_run_calls = 0;
    }
    static u64 dset_new_was;
    LOG("vulkan: new descriptor sets in the last %llu presents: %llu, %llu of them the same as a set of the frame but "
        "for their buffers' offsets (with draw_timing=1)\n",
        (unsigned long long)presents, (unsigned long long)(g_vk_dset_new - dset_new_was),
        (unsigned long long)g_dset_offset_only);
    dset_new_was = g_vk_dset_new;
    g_dset_offset_only = 0;
    LOG("vulkan: new descriptor sets in the last %llu presents by kind: %llu of the stages' (%llu an earlier frame made), "
        "%llu texture sets (%llu an earlier frame made, with draw_timing=1)\n",
        (unsigned long long)presents, (unsigned long long)g_dset_new_kind[0], (unsigned long long)g_dset_earlier[0],
        (unsigned long long)g_dset_new_kind[1], (unsigned long long)g_dset_earlier[1]);
    memset(g_dset_new_kind, 0, sizeof g_dset_new_kind);
    memset(g_dset_earlier, 0, sizeof g_dset_earlier);
    u64 lasting[5];
    vk_rec_lasting_stats(lasting);
    LOG("vulkan: descriptor sets that last in the last %llu presents: %llu found again (%llu of those looked at their "
        "objects), %llu made, %llu ended by an object that went, %llu with no free entry\n",
        (unsigned long long)presents, (unsigned long long)lasting[0], (unsigned long long)lasting[4],
        (unsigned long long)lasting[1], (unsigned long long)lasting[2], (unsigned long long)lasting[3]);
    char line[1024];
    size_t at = 0;
    for (u32 st = 0; st < 2 * DS_GFX_STAGES; st++)
        for (u32 b = 0; b < DSET_BIND_MAX; b++) {
            if (g_dset_moved[st][b] < presents / 2 || at >= sizeof line) continue; /* a binding that moves seldom */
            int w = snprintf(line + at, sizeof line - at, " %u/%u (type %u) %llu", st, b, g_dset_moved_type[st][b],
                             (unsigned long long)g_dset_moved[st][b]);
            if (w > 0) at += (size_t)w < sizeof line - at ? (size_t)w : sizeof line - at - 1;
        }
    if (at) LOG("vulkan: new sets' buffer offsets that moved, by stage set/binding:%s\n", line);
    memset(g_dset_moved, 0, sizeof g_dset_moved);
    if (n->cb_window[VK_CBW_PLACED] + n->cb_window[VK_CBW_ALONE] !=
        w->cb_window[VK_CBW_PLACED] + w->cb_window[VK_CBW_ALONE])
        LOG("vulkan: constant buffer windows in the last %llu presents: %llu banks in one, %llu bound alone, %llu "
            "searches of the rings' chunks for the buffer\n",
            (unsigned long long)presents,
            (unsigned long long)(n->cb_window[VK_CBW_PLACED] - w->cb_window[VK_CBW_PLACED]),
            (unsigned long long)(n->cb_window[VK_CBW_ALONE] - w->cb_window[VK_CBW_ALONE]),
            (unsigned long long)(n->cb_window[VK_CBW_SEARCHED] - w->cb_window[VK_CBW_SEARCHED]));
    LOG("vulkan: lookups in the last %llu presents: constant buffers %llu inline kept, %llu inline staged, %llu kept, "
        "%llu kept after the pending check, %llu copied from the CPU, %llu read in place first, %llu from the buffer "
        "cache, %llu pending, %llu of "
        "the kept ones past their submission; textures %llu kept, %llu resolved again, %llu past the pools, %llu views "
        "and %llu samplers kept, %llu lookups through the memo; descriptor sets %llu written, %llu reused, %llu of "
        "those a stage's last; %llu draws kept the last one's targets\n",
        (unsigned long long)presents, (unsigned long long)(n->cb[VK_CB_INLINE_KEPT] - w->cb[VK_CB_INLINE_KEPT]),
        (unsigned long long)(n->cb[VK_CB_INLINE_STAGED] - w->cb[VK_CB_INLINE_STAGED]),
        (unsigned long long)(n->cb[VK_CB_KEPT] - w->cb[VK_CB_KEPT]),
        (unsigned long long)(n->cb[VK_CB_KEPT_CHECKED] - w->cb[VK_CB_KEPT_CHECKED]),
        (unsigned long long)(n->cb[VK_CB_COPIED] - w->cb[VK_CB_COPIED]),
        (unsigned long long)(n->cb[VK_CB_IN_PLACE] - w->cb[VK_CB_IN_PLACE]),
        (unsigned long long)(n->cb[VK_CB_CACHE] - w->cb[VK_CB_CACHE]),
        (unsigned long long)(n->cb[VK_CB_PENDING] - w->cb[VK_CB_PENDING]),
        (unsigned long long)(n->cb[VK_CB_PAST_SUBMIT] - w->cb[VK_CB_PAST_SUBMIT]),
        (unsigned long long)(n->tex[VK_TEX_KEPT] - w->tex[VK_TEX_KEPT]),
        (unsigned long long)(n->tex[VK_TEX_RESOLVED] - w->tex[VK_TEX_RESOLVED]),
        (unsigned long long)(n->tex[VK_TEX_PAST] - w->tex[VK_TEX_PAST]),
        (unsigned long long)(n->tex[VK_TEX_VIEW_KEPT] - w->tex[VK_TEX_VIEW_KEPT]),
        (unsigned long long)(n->tex[VK_TEX_SAMPLER_KEPT] - w->tex[VK_TEX_SAMPLER_KEPT]),
        (unsigned long long)(n->tex[VK_TEX_MEMO] - w->tex[VK_TEX_MEMO]),
        (unsigned long long)(g_vk_dset_new - g_stats.dset_new),
        (unsigned long long)(g_vk_dset_reused - g_stats.dset_reused), (unsigned long long)(n->sets_last - w->sets_last),
        (unsigned long long)(g_vk_targets_kept - g_stats.targets_kept));
    if (vk_heaps()) {
        VkDescriptorHeapStats h;
        vk_descriptor_heaps_get_stats(&h);
        LOG("vulkan: descriptor heaps in the last %llu presents: %llu buffer descriptors written by the driver, %llu "
            "found; %llu image descriptors written, %llu found; %llu constant buffers by address, %llu of them padded\n",
            (unsigned long long)presents, (unsigned long long)(h.buffer_driver_calls - g_stats.heap_buffer_calls),
            (unsigned long long)(h.buffer_hits - g_stats.heap_buffer_hits),
            (unsigned long long)(h.image_driver_calls - g_stats.heap_image_calls),
            (unsigned long long)(h.image_hits - g_stats.heap_image_hits),
            (unsigned long long)(h.cb_addresses - g_stats.heap_cb_addresses), (unsigned long long)g_cb_padded);
        g_stats.heap_cb_addresses = h.cb_addresses;
        g_cb_padded = 0;
        g_stats.heap_buffer_calls = h.buffer_driver_calls;
        g_stats.heap_buffer_hits = h.buffer_hits;
        g_stats.heap_image_calls = h.image_driver_calls;
        g_stats.heap_image_hits = h.image_hits;
    }
    if (g_settings.draw_slots) {
        u64 n[SLOT_N];
        for (u32 k = 0; k < SLOT_N; k++) {
            n[k] = g_slot_n[k];
            g_slot_total[k] += n[k];
            g_slot_n[k] = 0;
        }
        LOG("vulkan: draw slots in the last %llu presents: constant buffers %llu kept, %llu read in place, %llu served "
            "by the GPU mirror, %llu inline blocks staged, %llu looked up at the draw; tables %llu taken whole, %llu the same as their set's last, "
            "%llu staged; vertex streams and index buffers %llu kept, %llu read in place, %llu looked up at the draw; "
            "read-only storage %llu kept, %llu read in place, %llu looked up at the draw; %llu slots found wrong "
            "(draw_state_check); kept slots' stamps asked again for a submission %llu, a barrier %llu, a write in place "
            "%llu; slots ended by their region or pages %llu, a region gone %llu, the mappings %llu; the fragment key's "
            "texture slots %llu kept, %llu looked up; fragment keys %llu from the table, %llu made, %llu entries "
            "stale; fold seals %llu held, %llu words read; stage sets %llu by their writes' fields, %llu by their key; "
            "chosen translations %llu held, %llu asked; texture slots' views %llu and samplers %llu kept; the binds' "
            "translations (nvn_binds) %llu taken, %llu the same as a walk of the GMMU, %llu reads with none; kept draws' "
            "vertex formats %llu answered by their id, %llu compared\n",
            (unsigned long long)presents, (unsigned long long)n[SLOT_KEPT], (unsigned long long)n[SLOT_PLACE],
            (unsigned long long)n[SLOT_MIRROR], (unsigned long long)n[SLOT_INLINE], (unsigned long long)n[SLOT_LOOKUP],
            (unsigned long long)n[SLOT_TABLE_KEPT], (unsigned long long)n[SLOT_TABLE_SAME],
            (unsigned long long)n[SLOT_TABLE_STAGED], (unsigned long long)n[SLOT_IN_KEPT],
            (unsigned long long)n[SLOT_IN_PLACE], (unsigned long long)n[SLOT_IN_LOOKUP],
            (unsigned long long)n[SLOT_ST_KEPT], (unsigned long long)n[SLOT_ST_PLACE],
            (unsigned long long)n[SLOT_ST_LOOKUP], (unsigned long long)n[SLOT_WRONG],
            (unsigned long long)n[SLOT_EV_SUB], (unsigned long long)n[SLOT_EV_BAR],
            (unsigned long long)n[SLOT_EV_WRITE], (unsigned long long)n[SLOT_EV_REGION],
            (unsigned long long)n[SLOT_EV_GONE], (unsigned long long)n[SLOT_EV_MAP],
            (unsigned long long)n[SLOT_TX_KEPT], (unsigned long long)n[SLOT_TX_RESOLVED],
            (unsigned long long)n[SLOT_FK_TABLE], (unsigned long long)n[SLOT_FK_MADE],
            (unsigned long long)n[SLOT_FK_STALE], (unsigned long long)n[SLOT_SEAL_KEPT],
            (unsigned long long)n[SLOT_SEAL_READ], (unsigned long long)n[SLOT_SET_FIELDS],
            (unsigned long long)n[SLOT_SET_KEYED], (unsigned long long)n[SLOT_CHOSEN_KEPT],
            (unsigned long long)n[SLOT_CHOSEN_ASKED], (unsigned long long)n[SLOT_VIEW_KEPT],
            (unsigned long long)n[SLOT_SMP_KEPT], (unsigned long long)n[SLOT_B_TAKEN],
            (unsigned long long)n[SLOT_B_AGREE], (unsigned long long)n[SLOT_B_NONE],
            (unsigned long long)n[SLOT_VF_BY_ID], (unsigned long long)n[SLOT_VF_COMPARED]);
    }
    if (g_settings.tex_ix) {
        u64 n[TX_IX_N];
        for (int k = 0; k < TX_IX_N; k++) n[k] = g_tx_ix_n[k];
        memset(g_tx_ix_n, 0, sizeof g_tx_ix_n);
        LOG("vulkan: textures by their pool index (tex_ix) in the last %llu presents: %llu taken by the stamps, %llu by "
            "their events; %llu entries made, %llu resolves not kept, %llu not kept for an event during the resolve; "
            "failed by the surface %llu, a target or host texture %llu, the events over its memory %llu, the headers "
            "written %llu, the texture's check %llu; fragment keys from the table by its stamps %llu; the event index "
            "cleared %llu entries, cleared all %llu times, and did not index %llu; %llu events it missed (draw_state_check); swept %llu times\n",
            (unsigned long long)presents, (unsigned long long)n[TX_IX_STAMPS], (unsigned long long)n[TX_IX_EVENTS],
            (unsigned long long)n[TX_IX_MADE], (unsigned long long)n[TX_IX_UNKEPT], (unsigned long long)n[TX_IX_RACED],
            (unsigned long long)n[TX_IX_F_SURFACE], (unsigned long long)n[TX_IX_F_KIND],
            (unsigned long long)n[TX_IX_F_GENS], (unsigned long long)n[TX_IX_F_HEADERS],
            (unsigned long long)n[TX_IX_F_TEXTURE], (unsigned long long)n[TX_IX_TABLE],
            (unsigned long long)n[TX_IX_EV_CLEARED], (unsigned long long)n[TX_IX_EV_ALL],
            (unsigned long long)n[TX_IX_UNINDEXED], (unsigned long long)n[TX_IX_EV_MISSED],
            (unsigned long long)n[TX_IX_EV_SWEPT]);
    }
    if (g_settings.tex_ix) {
        u64 w[TW_N];
        for (int k = 0; k < TW_N; k++) w[k] = g_tx_why[k];
        memset(g_tx_why, 0, sizeof g_tx_why);
        LOG("vulkan: tex_ix why, the last %llu presents: entries ended by their generations, the headers' results or "
            "mappings %llu, GPU-side writes %llu, takes %llu; the texture's results or mappings %llu, GPU-side writes "
            "(draws to targets, surfaces made or freed) %llu, takes %llu; %llu of them targets; by the texture's check "
            "%llu, a write into the texture %llu; resolves dropped as the stamps moved: GPU writes %llu, results %llu, "
            "images %llu, takes %llu, a present %llu, the surface table %llu, an epoch %llu, the mappings %llu, no "
            "generations %llu (the pending results' tables full %llu); entries made of targets %llu, of textures the GPU "
            "wrote %llu, of other textures %llu; headers compared %llu, kept by their bytes %llu; textures asked again "
            "after their granules moved %llu, held %llu; draw_state_check: entries wrong %llu, table keys wrong %llu\n",
            (unsigned long long)presents, (unsigned long long)w[TW_HDR_GPU], (unsigned long long)w[TW_HDR_WRITE],
            (unsigned long long)w[TW_HDR_TAKE], (unsigned long long)w[TW_TEX_GPU], (unsigned long long)w[TW_TEX_WRITE],
            (unsigned long long)w[TW_TEX_TAKE], (unsigned long long)w[TW_GENS_RT], (unsigned long long)w[TW_TEX_RECHECK],
            (unsigned long long)w[TW_TEX_WGEN], (unsigned long long)w[TW_R_GW], (unsigned long long)w[TW_R_ADDS],
            (unsigned long long)w[TW_R_IMG], (unsigned long long)w[TW_R_TAKE], (unsigned long long)w[TW_R_PRESENT],
            (unsigned long long)w[TW_R_SURF], (unsigned long long)w[TW_R_WW], (unsigned long long)w[TW_R_MAP],
            (unsigned long long)w[TW_R_EGEN], (unsigned long long)w[TW_R_OVERFLOW], (unsigned long long)w[TW_MADE_RT],
            (unsigned long long)w[TW_MADE_WRITTEN], (unsigned long long)w[TW_MADE_PLAIN],
            (unsigned long long)w[TW_HDR_COMPARED], (unsigned long long)w[TW_HDR_KEPT],
            (unsigned long long)w[TW_TEX_ASKED], (unsigned long long)w[TW_TEX_HELD], (unsigned long long)w[TW_WRONG_TAKE],
            (unsigned long long)w[TW_WRONG_TABLE]);
    }
    if (g_spirv_translate.cb_bda) {
        LOG("vulkan: constant buffer tables by device address in the last %llu presents: %llu taken with no lookup, "
            "%llu banks of the others taken from their stage's last; %llu staged, %llu the same as their stage's last\n",
            (unsigned long long)presents, (unsigned long long)g_cb_tables_memo,
            (unsigned long long)g_cb_banks_memo,
            (unsigned long long)g_cb_tables_staged,
            (unsigned long long)g_cb_tables_kept);
        g_cb_tables_staged = g_cb_tables_kept = 0;
        g_cb_tables_memo = g_cb_banks_memo = 0;
    }
    {
        double k[4][2], d = (double)(vk_drawn() - g_stats.drawn);
        for (int b = 0; b < 4; b++)
            for (int j = 0; j < 2; j++) k[b][j] = (double)(n->inl[b][j] - w->inl[b][j]) / (double)presents;
        LOG("vulkan: inline blocks a present (%.1f draws), kept and staged again: bank 0 to its base vertex words %.1f "
            "and %.1f, bank 0 before them %.1f and %.1f, bank 2 %.1f and %.1f, the root tables %.1f and %.1f\n",
            d / (double)presents, k[0][0], k[0][1], k[1][0], k[1][1], k[2][0], k[2][1], k[3][0], k[3][1]);
    }
    LOG("vulkan: index ranges a present, for their highest index: %.1f kept, %.1f scanned again (%.1f indices), %.1f "
        "not known (outside memory, or under results the GPU holds), which bind their streams whole\n",
        (double)(n->top[VK_TOP_KEPT] - w->top[VK_TOP_KEPT]) / (double)presents,
        (double)(n->top[VK_TOP_SCANNED] - w->top[VK_TOP_SCANNED]) / (double)presents,
        (double)(n->top_indices - w->top_indices) / (double)presents,
        (double)(n->top[VK_TOP_UNKNOWN] - w->top[VK_TOP_UNKNOWN]) / (double)presents);
    {
        /* the measure of bindless textures (docs/dev/draw-cost.md, item 7), a present */
        double k[VK_SLOT_N], p[VK_POOL_N];
        for (int i = 0; i < VK_SLOT_N; i++) k[i] = (double)(n->slot[i] - w->slot[i]) / (double)presents;
        for (int i = 0; i < VK_POOL_N; i++) p[i] = (double)(n->pool[i] - w->pool[i]) / (double)presents;
        LOG("vulkan: texture slots a present by handle: %.1f plain, %.1f bl2, %.1f indexed, %.1f memory, %.1f other; "
            "%.1f TIC indices named; for a draw's own path %.1f feedback, %.1f a copy of a bound target, %.1f read-only "
            "depth, %.1f color depth compares, %.1f min or max reductions, %.1f query hints; pool headers on pages the "
            "CPU wrote: TIC %.1f (%.1f changed), TSC %.1f (%.1f changed)\n",
            k[VK_SLOT_PLAIN], k[VK_SLOT_BL2], k[VK_SLOT_INDEXED], k[VK_SLOT_MEMORY], k[VK_SLOT_OTHER], k[VK_SLOT_TICS],
            k[VK_SLOT_FEEDBACK], k[VK_SLOT_TARGET_COPY], k[VK_SLOT_DEPTH_RO], k[VK_SLOT_DC_COLOR], k[VK_SLOT_MINMAX],
            k[VK_SLOT_QUERY], p[VK_POOL_TIC_WRITTEN], p[VK_POOL_TIC_CHANGED], p[VK_POOL_TSC_WRITTEN],
            p[VK_POOL_TSC_CHANGED]);
    }
    LOG("vulkan: texture memo checks a present: headers after an epoch %.1f kept by their generations, %.1f checked; "
        "results added %.1f kept by the generations, %.1f checked; kept textures %.1f kept by their events (tex_events) "
        "with no check, %.1f checked, %.1f crossed with a check (%.2f of them changed)\n",
        (double)(n->gens[VK_GENS_HEADERS_KEPT] - w->gens[VK_GENS_HEADERS_KEPT]) / (double)presents,
        (double)(n->gens[VK_GENS_HEADERS_CHECKED] - w->gens[VK_GENS_HEADERS_CHECKED]) / (double)presents,
        (double)(n->gens[VK_GENS_RESULTS_KEPT] - w->gens[VK_GENS_RESULTS_KEPT]) / (double)presents,
        (double)(n->gens[VK_GENS_RESULTS_CHECKED] - w->gens[VK_GENS_RESULTS_CHECKED]) / (double)presents,
        (double)(n->gens[VK_GENS_EVENTS_KEPT] - w->gens[VK_GENS_EVENTS_KEPT]) / (double)presents,
        (double)(n->gens[VK_GENS_EVENTS_CHECKED] - w->gens[VK_GENS_EVENTS_CHECKED]) / (double)presents,
        (double)(n->gens[VK_GENS_EVENTS_CROSSED] - w->gens[VK_GENS_EVENTS_CROSSED]) / (double)presents,
        (double)(n->gens[VK_GENS_EVENTS_WRONG] - w->gens[VK_GENS_EVENTS_WRONG]) / (double)presents);
    LOG("vulkan: constant buffers copied from the CPU in the last %llu presents: %.1f KB a present, %.3f ms a "
        "present\n",
        (unsigned long long)presents, (double)g_cb_copied_bytes / 1024.0 / (double)presents,
        (double)g_cb_copied_ns / 1e6 / (double)presents);
    g_cb_copied_bytes = g_cb_copied_ns = 0;
    if (g_stats.restrided != g_stats.restrides)
        LOG("vulkan: %llu vertex streams restrided on the GPU in the last %llu presents, a dispatch that ended the "
            "rendering pass each: their strides are no multiple of their attributes' components, which the device "
            "reads only with VK_EXT_legacy_vertex_attributes\n",
            (unsigned long long)(g_stats.restrided - g_stats.restrides), (unsigned long long)presents);
    g_stats.restrides = g_stats.restrided;
    g_stats.was = g_stats.n;
    g_stats.present = g_vk_present;
    g_stats.drawn = vk_drawn();
    g_stats.kept = g_vk_draw_kept;
    g_stats.dset_new = g_vk_dset_new;
    g_stats.dset_reused = g_vk_dset_reused;
    g_stats.targets_kept = g_vk_targets_kept;
    for (int i = 0; i < VK_SUB_N; i++) g_stats.submits[i] = vk_submits(i);
    g_stats.ww_epoch = epoch;
}

/* What a texture handle resolved to, kept while nothing it came from can have changed: the pools' addresses, the
   surface table at the texture's address (vk_surf_epoch_at: tex_from_tic looks nowhere else, and a texture's drawn
   targets are taken in by vk_tex_recheck at every hit), the CPU's writes to the two headers (tex_memo_unwritten), the
   results pending over what it read (tex_memo_unpended) and the GPU's writes to the two headers. With
   the whole table's epoch, a texture made anywhere dropped them all: 8% of one game's lookups. A draw resolved each
   of its textures again, reading both headers and finding the texture by them: a tenth of the GPU thread in one
   game, for the same few hundred handles every draw. A kept texture is still checked against its memory
   (vk_tex_recheck). A render target read whole as the texture is kept too (rt): its Surf stays the target while the
   surface table doesn't change, and a hit does what tex_from_tic does for it each draw, the read check
   (vk_rt_note_read) and whether its contents are defined. Those were a twentieth of the GPU thread in one game,
   which samples its targets in most draws. A crop of a target, or a texture over a target's memory read from memory,
   isn't kept (their contents change with drawing) */
typedef struct {
    const DsState* ds;
    u64 tic_base, tsc_base, gw, adds;
    u64 t_gva; /* t's address when kept: its bucket of the surface table tells whether t is still there */
    u32 handle, surf_epoch, ww_epoch;
    u32 wseen; /* vk_ww_now() before the headers were read */
    /* The generations by address (addr_gens.h) of what the memo read, when its last check passed: cgen of its headers
       by guest address (the CPU's writes), pgen of its headers and its texture by GPU address (the results). Each
       stands only with its _ok: 0 when the way is kept (its first check after that goes the full way), and where the
       generations tell nothing */
    u32 cgen, pgen;
    u8 cgen_ok, pgen_ok;
    /* tex_events: the sum of ADDR_GENS_TEX over the headers and the texture's memory (tex_events_gen), read before the
       last check that kept t, and that check's present and epoch. e_ok 0: no such check yet, or what it read told
       nothing */
    u32 egen, e_present, e_epoch, e_wgen;
    u8 e_ok;
    u32 tic[8], tsc[8];
    Surf* t;
    int rt;   /* t is the render target itself, read whole */
    /* t lies over the render target `over` without being it (a crop of it, or a texture loaded from memory with its
       drawn targets taken in), kept while that target holds the pixels it had (its write generation over_wgen), nothing
       GPU-side wrote t's memory since over_gw and the epoch is the same. copy: t is a copy of the target's pixels
       (rt_crop), returned as it is; else checked again as a kept texture is */
    Surf* over;
    u32 over_wgen, over_epoch;
    u64 over_gw;
    int copy;
    u32 used; /* g_tex_memo[t_rc].use when last found or kept: the way used longest ago makes room */
    /* vk_gfx_image_adds() + 1 when no storage image but its texture's own was pending over its texture: 0 unknown */
    u64 img_adds;
    /* The view and the sampler a slot made of the two headers (tex_bind_view, tex_bind_sampler): what vk_tex_bind_view
       and vk_tex_bind_sampler make depends on nothing else but the surface, how the program reads the slot (how) and
       settings read once at start. Kept in the frame they were made in (frame, vk_frame_id() + 1, 0 for none): nothing
       destroys a view or an image before the work of its frame is done (vk_defer_*), so another surface made since at
       the surface's address has another image (img). A view is also made from the image's finest level with memory
       (lod_floor). Emptied when the headers are kept again */
    struct {
        u64 frame;
        const Surf* t;
        VkImage img;
        u32 floor, how;
        VkImageView view;
    } view;
    struct {
        u64 frame;
        const Surf* t; /* the texture whose view is bound, or NULL */
        VkImage img;
        u32 how;
        VkSampler smp;
    } smp;
    /* A plain slot of a texture table program as one entry, kept in the frame as view and smp are: the view, the
       sampler and the table's word of the two in layout (vk_table_words). A slot made again whose memo the resolve
       kept takes them with one check, where tex_bind_view and tex_bind_sampler each found the memo again (with a
       compare of both headers) and the table looked up its near entries. The table keeps the word's slots for the
       frames that use them (vk_table_touch) */
    struct {
        u64 frame;
        const Surf* t;
        VkImage img;
        u32 floor, how, word;
        VkImageLayout layout;
        VkImageView view;
        VkSampler smp;
    } slot;
} TexMemo;
/* by the handle, in sets of TEX_MEMO_WAYS ways. With one way in 4096 slots, a handle that shared its slot with another
   one the draws used too put it out each time: 9% of an Ounce game's lookups in a race and 22% of a Switch game's in
   its street resolved a handle again that way. A miss doesn't take a way unless what it found is kept */
#define TEX_MEMO_SET_BITS 11
#define TEX_MEMO_WAYS     4
static struct {
    TexMemo set[1u << TEX_MEMO_SET_BITS][TEX_MEMO_WAYS];
    u32 use; /* counts the lookups that found or kept a way */
} g_tex_memo[RC_SLOTS];
/* The CPU's writes since m was kept, when the stream's epoch moved: an epoch moves at each submission and each wait
   that ends, and the CPU writes somewhere in nearly every one. What a handle resolves to comes from its two headers
   alone, with the rest checked at each hit as tex_from_tic checks it (vk_tex_recheck for a texture's texels, the read
   check and the defined contents for a render target), so a memo whose headers weren't written stays (1), with the
   epoch and the baseline brought up to now. In one game's street the epoch dropped 39% of the lookups. The check is
   of two headers that a keeper (a memo's way, an entry of tex_ix) read as ref_tic and ref_tsc, with the keeper's
   stamps in hs: 1 where they hold as read, 0 where one changed */
typedef struct {
    u32 *ww_epoch, *wseen, *cgen;
    u8* cgen_ok;
} HdrSeen;
static int headers_unwritten(const u32* ref_tic, const u32* ref_tsc, HdrSeen hs, u64 tic_at, u64 tsc_at, u32 epoch,
                             u32 now) {
    if (*hs.ww_epoch == epoch) return 1;
    const u8 *tic_host = gmem_host(tic_at, 32), *tsc_host = gmem_host(tsc_at, 32);
    /* The headers' generations by guest address, read once their pages' scans are taken in for this epoch and before
       the stamps and the headers are read: the sum of the last check that passed is no stamp on their pages since,
       a write elsewhere in the pool or in memory included. Not the sum a way is kept with (cgen_ok): its first check
       goes the full way */
    u32 g_tic = 0, g_tsc = 0;
    const int gens = vk_ww_take(tic_host, 32) == 0 && vk_ww_take(tsc_host, 32) == 0 && vk_ww_gen(tic_host, 32, &g_tic) &&
                     vk_ww_gen(tsc_host, 32, &g_tsc);
    if (gens && *hs.cgen_ok && g_tic + g_tsc == *hs.cgen) {
        g_stats.n.gens[VK_GENS_HEADERS_KEPT]++;
        *hs.ww_epoch = epoch;
        *hs.wseen = now;
        return 1;
    }
    g_stats.n.gens[VK_GENS_HEADERS_CHECKED]++;
    /* A written page holds 128 headers: the game writes a few of its pool's every frame, and in one battle that dropped
       about 340 lookups a frame whose own headers were as kept. Where the tracking saw a write, the headers' 64 bytes
       are compared with m's */
    const int tic_written = vk_written_since(tic_host, 32, *hs.wseen) != 0,
              tsc_written = vk_written_since(tsc_host, 32, *hs.wseen) != 0;
    if (tic_written || tsc_written) {
        u32 tic[8], tsc[8];
        vk_gmem_words(tic_at, tic, 8);
        vk_gmem_words(tsc_at, tsc, 8);
        const int tic_changed = memcmp(tic, ref_tic, sizeof tic) != 0, tsc_changed = memcmp(tsc, ref_tsc, sizeof tsc) != 0;
        g_stats.n.pool[VK_POOL_TIC_WRITTEN] += (u64)tic_written;
        g_stats.n.pool[VK_POOL_TSC_WRITTEN] += (u64)tsc_written;
        g_stats.n.pool[VK_POOL_TIC_CHANGED] += (u64)(tic_written && tic_changed);
        g_stats.n.pool[VK_POOL_TSC_CHANGED] += (u64)(tsc_written && tsc_changed);
        if (tic_changed || tsc_changed) return 0;
    }
    *hs.ww_epoch = epoch;
    *hs.wseen = now;
    *hs.cgen = g_tic + g_tsc;
    *hs.cgen_ok = (u8)gens;
    return 1;
}
static int tex_memo_unwritten(TexMemo* m, u64 tic_at, u64 tsc_at, u32 epoch, u32 now) {
    return headers_unwritten(m->tic, m->tsc, (HdrSeen){&m->ww_epoch, &m->wseen, &m->cgen, &m->cgen_ok}, tic_at, tsc_at,
                             epoch, now);
}
/* The results added since m was kept, when any was added anywhere: what m read is its two headers and its texture's
   memory, and while no pending result covers those, it reads them the same (1), with the count brought up to now. The
   pages pending results cover are counted by GPU page (pend_hit), so this is a few lookups. Dispatches add results all
   through a frame, and the count dropped 37% of one game's lookups once the epoch no longer did */
static int tex_memo_unpended(TexMemo* m, u64 tic_at, u64 tsc_at, u64 adds) {
    if (m->adds == adds) return 1;
    const u64 size = vk_surf_guest_size(m->t);
    /* The generations by GPU address of the headers and the texture, read before the pages the results cover: the sum
       of the last check that found none pending there is no result added or taken away over them since, so still none
       (a result added elsewhere moves only the count). Not with results past the tables (overflow, which pend_hit reads
       as over every page), nor the sum a way is kept with (pgen_ok): its first check goes the full way */
    u32 g_sum = 0;
    const int gens = !atomic_load_explicit(&g_pend_any.overflow, memory_order_relaxed) &&
                     addr_gens_read_gpu3(tic_at, tsc_at, m->t->gva, size, &g_sum);
    if (gens && m->pgen_ok && g_sum == m->pgen) {
        g_stats.n.gens[VK_GENS_RESULTS_KEPT]++;
        m->adds = adds;
        return 1;
    }
    g_stats.n.gens[VK_GENS_RESULTS_CHECKED]++;
    if (pend_hit(&g_pend_any, tic_at, 32) || pend_hit(&g_pend_any, tsc_at, 32) ||
        pend_hit(&g_pend_any, m->t->gva, size))
        return 0;
    m->adds = adds;
    m->pgen = g_sum;
    m->pgen_ok = (u8)gens;
    return 1;
}
/* a storage image other than m's texture itself pending over its memory. Asked of each texture of each draw while one
   is pending anywhere: a released one is pending across the frame (vk_gfx_image_put_aside), and the lookups of every
   way cost one game 0.45 ms a frame. Unchanged entries keep the answer, as the pending results do (tex_memo_unpended) */
static int tex_memo_image_pending(TexMemo* m) {
    u64 adds = vk_gfx_image_adds() + 1;
    if (m->img_adds == adds) return 0;
    if (vk_gfx_image_pending_besides(m->t->gva, vk_surf_guest_size(m->t), m->t)) return 1;
    m->img_adds = adds;
    return 0;
}
static void tex_events_gva(u64 gva, u64 n) { addr_gens_bump(ADDR_GENS_WRITE, gva, n); }
int vk_tex_events_on(void) { return addr_gens_tex_events(); }
/* the GPU side's writes counted by address from now on (once) */
static void tex_events_watch(void) {
    static _Atomic int watching;
    if (atomic_load_explicit(&watching, memory_order_relaxed) ||
        atomic_exchange_explicit(&watching, 1, memory_order_relaxed))
        return;
    gpu_set_gva_watch(tex_events_gva);
}
/* Item 7b's events (tex_events): what a kept texture's checks ask, within a present and a write tracking epoch, moves
   only with an event over its headers or its memory, and every such event bumps ADDR_GENS_TEX there: a GPU-side
   write published (the watch), a result added or taken away (pending_pages.c, the storage images and compute results
   included), the take count of a target over it moved (a target drawn after a search found it, made or parked:
   tex_take_drawn asks the same), a surface made or freed. A write into the texture itself moves its write generation
   (TexMemo.e_wgen). The CPU's writes come in at an epoch alone (vk_ww_epoch). The sum over the two headers and every
   level and layer of t: 1, or 0 where it tells nothing (too many granules, or results past the tables, which pend_hit
   reads as over every page) */
static int tex_events_gen(const Surf* t, u64 tic_at, u64 tsc_at, u32* gen) {
    u32 hgen = 0, tgen = 0;
    if (atomic_load_explicit(&g_pend_any.overflow, memory_order_relaxed) ||
        !addr_gens_read_tex_ix_at(tic_at, tsc_at, ADDR_GENS_TEX, t->gva, t->size, NULL, &hgen, &tgen))
        return 0;
    *gen = hgen + tgen;
    return 1;
}
/* tex_resolve through the memo: what x is of it, 2 a way found, 1 a way kept for the next lookup, 4 and 3 the same of
   a texture over a target (TexMemo.over), -1 none but its headers as memory has them, 0 none */
static int tex_resolve_memo(const DsState* ds, u32 handle, TexRes* x) {
    const DsBindings* b = &ds->bind;
    if (b->smp_mode) {
        /* samplers are taken by the handle's sampler index. Ryujinx reads this register as the sampler index mode,
           where one mode takes the texture's index instead: whether a game uses it isn't known yet */
        LOG_LIMIT(1, "vulkan: sampler index mode %u\n", b->smp_mode);
    }
    u64 tic_base = b->tex_pool, tsc_base = b->smp_pool;
    u64 tic_at = tic_base + (handle & 0xFFFFF) * 32ull, tsc_at = tsc_base + ((handle >> 20) & 0xFFF) * 32ull;
    u32 set_at = (u32)(((u64)handle * VK_FIB_MULT) >> (64 - TEX_MEMO_SET_BITS));
    TexMemo* set = g_tex_memo[t_rc].set[set_at];
    TexMemo* m = NULL;
    int same_handle = 0; /* a way holds the handle for another draw state or other pools */
    for (u32 w = 0; w < TEX_MEMO_WAYS && !m; w++) {
        if (set[w].t && set[w].handle == handle && set[w].ds == ds && set[w].tic_base == tic_base &&
            set[w].tsc_base == tsc_base)
            m = &set[w];
        same_handle |= set[w].t && set[w].handle == handle;
    }
    u64 gw = gpu_mem_generation();
    u32 epoch = vk_ww_epoch(), now = vk_ww_now(); /* before the headers are read */
    /* a write in place is no result added: its own count moves (vk_uma_writes) */
    u64 adds = atomic_load_explicit(&g_pend_any.adds, memory_order_acquire) + vk_uma_writes();
    g_stats.n.tex[VK_TEX_MEMO]++;
    x->handle = handle;
    x->have = 1;
    x->memo = 0;
    /* an index past its pool's limit names no header: no texture, or the
       default sampler, as Eden's VisitImageView and the sampler table have it. One game's movie overlay hands
       texture indices 0x2000 past a 2048-entry pool, where shader code lies */
    if ((handle & 0xFFFFF) > b->tex_max || ((handle >> 20) & 0xFFF) > b->smp_max) {
        if ((handle & 0xFFFFF) > b->tex_max) {
            memset(x->tic, 0, sizeof x->tic);
            x->t = NULL;
        } else {
            vk_gmem_words(tic_at, x->tic, 8);
            x->t = vk_tex_from_tic(x->tic);
        }
        if (((handle >> 20) & 0xFFF) > b->smp_max)
            memset(x->tsc, 0, sizeof x->tsc);
        else
            vk_gmem_words(tsc_at, x->tsc, 8);
        LOG_LIMIT(1, "vulkan: a texture handle %08x names headers past the pools' limits (%x, %x): no texture there\n",
                  handle, b->tex_max, b->smp_max);
        g_stats.n.tex[VK_TEX_PAST]++;
        return 0;
    }
    /* a pending storage image over this texture's own memory invalidates it; one elsewhere does not. The global flag
       alone dropped every memo once any fragment program's storage image was pending, so a race that draws its
       targets and writes storage images in the same frame re-resolved every texture of every draw. Nor does the
       texture's own surface written as a storage image: it samples those writes where they are. A released one stays
       pending across the frame (vk_gfx_image_put_aside), and one game's draws resolved it again 57 times a frame */
    /* tex_events: a texture kept in this present and epoch with no event over its headers or memory since gives the
       same answer with no check. The generations are read before the checks below, which keep them if they pass */
    u32 egen = 0;
    int egen_ok = 0;
    /* The epoch check comes first: surf_free may have freed m->t since this memo kept it, and it moves the epoch */
    if (m && !m->rt && !m->over && m->t && m->surf_epoch == vk_surf_epoch_at(m->t_gva) && !m->t->host &&
        g_settings.texture_events) {
        tex_events_watch();
        egen_ok = tex_events_gen(m->t, tic_at, tsc_at, &egen);
        const int same = egen_ok && m->e_ok && m->egen == egen && m->e_present == g_vk_present &&
                         m->e_epoch == epoch && m->t->quiet &&
                         m->t->upload_valid && m->t->wgen == m->e_wgen;
        g_stats.n.gens[!same ? VK_GENS_EVENTS_CHECKED : state_check() ? VK_GENS_EVENTS_CROSSED : VK_GENS_EVENTS_KEPT]++;
        if (same && state_check()) { /* checked in full as well: a change is an event the model missed */
            Surf* before = m->t;
            const u32 wgen = before->wgen, takes = before->takes;
            Surf* t = vk_tex_recheck(before);
            if (t != before || (t && (t->wgen != wgen || t->takes != takes))) {
                g_stats.n.gens[VK_GENS_EVENTS_WRONG]++;
                WARN_LIMIT(16,
                           "vulkan: draw_state_check=1: tex_events: the %ux%ux%u texture at %llx changed (%s) where no "
                           "event over it moved\n",
                           before->w, before->h, before->layers, (unsigned long long)before->gva,
                           t != before              ? "another texture"
                           : t && t->takes != takes ? "a drawn target taken"
                                                    : "loaded again");
            }
            m->e_ok = 0; /* the rest of the way as before, which keeps them again */
        } else if (same) {
            m->used = ++g_tex_memo[t_rc].use;
            memcpy(x->tic, m->tic, sizeof x->tic);
            memcpy(x->tsc, m->tsc, sizeof x->tsc);
            x->memo = set_at * TEX_MEMO_WAYS + (u32)(m - set) + 1;
            x->t = m->t;
            g_stats.n.tex[VK_TEX_KEPT]++;
            return 2;
        }
    }
    /* the first condition that fails, in the order they are asked (the log's counts of misses by cause) */
    int miss = !m                                                   ? (same_handle ? MEMO_STATE : MEMO_WAY)
               : m->surf_epoch != vk_surf_epoch_at(m->t_gva)        ? MEMO_SURFACE
               : !tex_memo_unwritten(m, tic_at, tsc_at, epoch, now) ? MEMO_HEADERS
               : atomic_load_explicit(&g_gfx_img_any, memory_order_relaxed) && tex_memo_image_pending(m) ? MEMO_IMAGE
               : !tex_memo_unpended(m, tic_at, tsc_at, adds)                                             ? MEMO_PENDING
               : m->gw != gw && (gpu_mem_dirty_since(m->gw, tic_at, 32) || gpu_mem_dirty_since(m->gw, tsc_at, 32))
                   ? MEMO_GPU
                   : -1;
    /* a texture kept over a target: the target holds the same pixels, at the same address, and nothing wrote the
       texture's memory since (the choice tex_from_tic made, a copy of the target or its memory, stands) */
    if (miss < 0 && m->over &&
        (vk_rt_find(m->t_gva) != m->over || m->over->wgen != m->over_wgen ||
         vk_surf_layout(m->over) == VK_IMAGE_LAYOUT_UNDEFINED || m->over_epoch != epoch ||
         gpu_mem_dirty_since(m->over_gw, m->t_gva, vk_surf_guest_size(m->t))))
        miss = MEMO_DRAWN;
    if (miss < 0 && m->over) {
        m->used = ++g_tex_memo[t_rc].use;
        memcpy(x->tic, m->tic, sizeof x->tic);
        memcpy(x->tsc, m->tsc, sizeof x->tsc);
        x->memo = set_at * TEX_MEMO_WAYS + (u32)(m - set) + 1;
        if (m->copy) {
            note_read(m->over); /* as tex_from_tic notes a read of the target */
            m->t->last_used = g_vk_present; /* in use: rt_copy frees the copies unused for 60 presents */
        }
        x->t = m->copy ? m->t : vk_tex_recheck(m->t);
        if (state_check()) { /* resolved again in full, and that one taken */
            u32 tic[8];
            const u32 crop_gen = m->copy ? m->t->crop_gen : 0;
            vk_gmem_words(tic_at, tic, 8);
            Surf* full = vk_tex_from_tic(tic);
            /* a kept copy the full lookup copied again (rt_copy: the target's pixels changed) was stale */
            if (full != x->t || memcmp(tic, m->tic, sizeof tic) || (m->copy && m->t->crop_gen != crop_gen)) {
                g_memo_miss[MEMO_OVER_DIFFERS]++;
                WARN_LIMIT(16,
                           "vulkan: draw_state_check=1: a texture kept over the target at %llx is not the one "
                           "resolved again\n",
                           (unsigned long long)m->t_gva);
            }
            x->t = full;
        }
        if (!x->t) {
            m->t = NULL;
            x->memo = 0;
        }
        g_stats.n.tex[VK_TEX_KEPT]++;
        return x->t ? 4 : 0;
    }
    if (miss < 0) {
        m->gw = gw;
        m->used = ++g_tex_memo[t_rc].use;
        memcpy(x->tic, m->tic, sizeof x->tic);
        memcpy(x->tsc, m->tsc, sizeof x->tsc);
        x->memo = set_at * TEX_MEMO_WAYS + (u32)(m - set) + 1;
        if (m->rt) {
            if (vk_surf_layout(m->t) != VK_IMAGE_LAYOUT_UNDEFINED) note_read(m->t);
            if (vk_surf_layout(m->t) != VK_IMAGE_LAYOUT_UNDEFINED) {
                x->t = m->t;
                g_stats.n.tex[VK_TEX_KEPT]++;
                return 2;
            }
            m->t = NULL; /* undefined: memory has its texels, resolved below */
            x->memo = 0;
            miss = MEMO_UNDEFINED;
        } else {
            Surf* const was = m->t;
            x->t = vk_tex_recheck(m->t);
            if (!x->t) {
                m->t = NULL;
                x->memo = 0;
            }
            /* the generations read before the checks, which passed: kept while none moves (tex_events) */
            m->e_ok = (u8)(egen_ok && x->t == was && x->t->quiet && x->t->upload_valid);
            m->egen = egen;
            m->e_present = g_vk_present;
            m->e_epoch = epoch;
            m->e_wgen = x->t ? x->t->wgen : 0;
            g_stats.n.tex[VK_TEX_KEPT]++;
            return x->t ? 2 : 0;
        }
    }
    if (g_draw_depth == 1) g_bp.miss = 1; /* the batch probe: the texture cache's lookup */
    g_stats.n.tex[VK_TEX_RESOLVED]++;
    g_memo_miss[miss >= 0 ? miss : MEMO_WAY]++;
    vk_gmem_words(tic_at, x->tic, 8);
    vk_gmem_words(tsc_at, x->tsc, 8);
    x->t = vk_tex_from_tic(x->tic);
    if (m) m->t = NULL; /* what it held is gone: kept again below if it can be */
    Surf* at = x->t ? vk_rt_find(x->t->gva) : NULL;
    /* one over a defined target, not the target itself (a copy of it is a target too), kept too (TexMemo.over) */
    Surf* over = x->t && at && x->t != at && vk_surf_layout(at) != VK_IMAGE_LAYOUT_UNDEFINED ? at : NULL;
    if (x->t && !(x->t->is_rt ? x->t == at : !at) && !over) g_memo_miss[MEMO_UNKEPT]++; /* over a target, not it */
    if (x->t && ((x->t->is_rt ? x->t == at : !at) || over)) {
        if (!m) { /* an empty way, else the one used longest ago */
            m = &set[0];
            for (u32 w = 1; w < TEX_MEMO_WAYS && m->t; w++)
                if (!set[w].t || (i32)(set[w].used - m->used) < 0) m = &set[w];
        }
        m->used = ++g_tex_memo[t_rc].use;
        m->rt = x->t->is_rt && !over; /* a copy of a target is kept as one over it */
        m->ds = ds;
        m->handle = handle;
        m->tic_base = tic_base;
        m->tsc_base = tsc_base;
        m->gw = gpu_mem_generation();
        m->adds = adds;
        m->t_gva = x->t->gva;
        m->surf_epoch = vk_surf_epoch_at(x->t->gva);
        m->ww_epoch = epoch;
        m->wseen = now;
        m->cgen_ok = m->pgen_ok = m->e_ok =
            0; /* the first check after goes the full way, and takes the generations */
        memcpy(m->tic, x->tic, sizeof m->tic);
        memcpy(m->tsc, x->tsc, sizeof m->tsc);
        m->t = x->t;
        m->img_adds = 0;
        m->view.frame = m->smp.frame = m->slot.frame = 0;
        m->over = over;
        m->over_wgen = over ? over->wgen : 0;
        m->over_epoch = epoch;
        m->over_gw = gw; /* read before the headers and the texture */
        m->copy = over && vk_tex_is_copy_of(x->t, over);
        x->memo = set_at * TEX_MEMO_WAYS + (u32)(m - set) + 1;
        return over ? 3 : 1;
    }
    return -1;
}
/* A texture the memo keeps over a target (TexMemo.over), for the tables in front of the memo: the target and its
   write generation when the memo's checks last passed, and whether the texture is a copy of it (TexMemo.copy). The
   target's draws move its write generation and none of those tables' stamps, so each asks tex_over_holds; the memo's
   other checks of such a way (the target still at the address, the epoch, the GPU's writes under the texture) read
   stamps the tables hold */
typedef struct {
    Surf* rt;
    u32 wgen;
    int copy;
} TexOver;
/* x's, rt NULL for a texture that is over no target or that the memo doesn't keep */
static TexOver tex_over_of(const TexRes* x) {
    if (!x->t || !x->memo) return (TexOver){0};
    const TexMemo* m = &g_tex_memo[t_rc].set[(x->memo - 1) / TEX_MEMO_WAYS][(x->memo - 1) % TEX_MEMO_WAYS];
    if (m->t != x->t || !m->over || m->over->wgen != m->over_wgen) return (TexOver){0};
    return (TexOver){.rt = m->over, .wgen = m->over_wgen, .copy = m->copy};
}
/* the target still holds the pixels the texture was kept over */
static int tex_over_holds(const TexOver* o) {
    return o->rt->wgen == o->wgen && vk_surf_layout(o->rt) != VK_IMAGE_LAYOUT_UNDEFINED;
}
/* The memo's last answers by handle, with what every check of a memo hit reads, taken before the lookup: while none
   of those moved, the same way is found again and each of its checks says the same (the surface table's epoch moves
   with any bucket's, the stream's with any write epoch, and the counts of pending results, storage images and GPU
   writes with any of theirs), so the lookup comes to what a hit does last. Most draws move none of them since the one
   before (the GPU front end writes no memory between them), and resolve the same handles again: one game's draws
   resolved about 7.6 textures each, 6.1 of them memo hits of about 65 ns, much of it spent in the ways of a memo too
   big for the cache[t_rc]. A draw-level form of the fast draws of Cemu's command processor, which skip the checks of each
   draw while only uniforms and vertex buffers change (cemu-project/Cemu #706, the idea only). A resolve the memo doesn't
   keep keeps its headers here, which the same checks prove unwritten: only the texture is found again from them, as
   the memo's lookup would. A texture the memo keeps over a target (TexMemo.over) is kept with the target's write
   generation (TexOver): one racing game's draws sample such a texture in half of its draws, each a lookup through the
   memo. With draw_state_check=1 each lookup goes to the memo. A frame's draws use some hundreds of handles: 1024 entries of about 150 bytes, which the cache holds */
#define TEX_RECENT_BITS 10
enum { TEX_RECENT_NONE, TEX_RECENT_TARGET, TEX_RECENT_TEXTURE, TEX_RECENT_HEADERS, TEX_RECENT_OVER };
typedef struct {
    TexRes x;
    const DsState* ds;
    u64 tic_base, tsc_base, gw, adds, img_adds;
    u32 surf_epoch, ww_epoch;
    u32 tex_max, smp_max;
    /* TEX_RECENT_*: x.t the render target itself read whole, a texture the memo keeps, headers only, or a texture the
       memo keeps over the target `over` */
    int kind;
    TexOver over;
    /* a texture's: the present and the targets' take count of its last check (vk_tex_recheck), which gives the same
       answer while they and the stamps above are the same */
    u32 present;
    u64 take;
} TexRecent;
static TexRecent g_tex_recent[RC_SLOTS][1u << TEX_RECENT_BITS];
/* whether t's last check left it quiet in this present and write tracking epoch (texture.c's tex_check, Surf.quiet):
   its next check is one compare and gives t again. A texture that isn't (memory no granule watch covers, a failed
   upload, Auto's turn to BC7 pending) is checked in full at each lookup, whose answer a cache can't keep */
static int tex_quiet_now(const Surf* t, u32 ww_epoch) {
    return t->quiet && t->upload_valid && t->q_present == g_vk_present && t->q_epoch == ww_epoch;
}
/* A probe for the texture table on the GPU (D6): the distinct handles and pools that the draws' textures resolve in a
   present, and the distinct texture index entries. Each present starts the sets again (tex_probe_present) */
#define TEX_PROBE_BITS 14
static struct {
    u64 key[1u << TEX_PROBE_BITS], tic[1u << TEX_PROBE_BITS];
    u64 pools[16];
    u32 present, handles, entries, npools, full;
    u64 sum_handles, sum_entries, sum_pools, sum_resolves, presents, max_handles, max_entries, max_index;
} g_tex_probe;
static int tex_probe_add(u64* set, u64 k) {
    k |= 1ull << 63;
    for (u32 i = 0, h = (u32)((k * VK_FIB_MULT) >> (64 - TEX_PROBE_BITS));; i++, h = (h + 1) & ((1u << TEX_PROBE_BITS) - 1)) {
        if (set[h] == k) return 0;
        if (!set[h]) {
            if (i > (1u << TEX_PROBE_BITS) / 2) return g_tex_probe.full++, 0;
            set[h] = k;
            return 1;
        }
    }
}
static void tex_probe(const DsState* ds, u32 handle) {
    if (g_tex_probe.present != g_vk_present) {
        if (g_tex_probe.present) {
            g_tex_probe.presents++;
            g_tex_probe.sum_handles += g_tex_probe.handles;
            g_tex_probe.sum_entries += g_tex_probe.entries;
            g_tex_probe.sum_pools += g_tex_probe.npools;
            if (g_tex_probe.handles > g_tex_probe.max_handles) g_tex_probe.max_handles = g_tex_probe.handles;
            if (g_tex_probe.entries > g_tex_probe.max_entries) g_tex_probe.max_entries = g_tex_probe.entries;
        }
        memset(g_tex_probe.key, 0, sizeof g_tex_probe.key);
        memset(g_tex_probe.tic, 0, sizeof g_tex_probe.tic);
        g_tex_probe.present = (u32)g_vk_present;
        g_tex_probe.handles = g_tex_probe.entries = g_tex_probe.npools = 0;
    }
    g_tex_probe.sum_resolves++;
    const u64 pool = ds->bind.tex_pool;
    if (tex_probe_add(g_tex_probe.key, pool * 0x9E3779B97F4A7C15ull ^ handle ^ (u64)ds->bind.smp_pool << 20))
        g_tex_probe.handles++;
    if (tex_probe_add(g_tex_probe.tic, pool * 0x9E3779B97F4A7C15ull ^ (handle & 0xFFFFF))) g_tex_probe.entries++;
    if ((handle & 0xFFFFF) > g_tex_probe.max_index) g_tex_probe.max_index = handle & 0xFFFFF;
    u32 p = 0;
    while (p < g_tex_probe.npools && g_tex_probe.pools[p] != pool) p++;
    if (p == g_tex_probe.npools && p < 16) g_tex_probe.pools[g_tex_probe.npools++] = pool;
}
static void tex_probe_log(void) {
    if (!g_tex_probe.presents) return;
    const double n = (double)g_tex_probe.presents;
    LOG("vulkan: texture handles a present (D6 probe): %.1f distinct handles (most %llu), %.1f distinct texture header "
        "entries (most %llu), %.1f pools, the highest entry %llu; %.1f resolves; %u set overflows\n",
        (double)g_tex_probe.sum_handles / n, (unsigned long long)g_tex_probe.max_handles,
        (double)g_tex_probe.sum_entries / n, (unsigned long long)g_tex_probe.max_entries,
        (double)g_tex_probe.sum_pools / n, (unsigned long long)g_tex_probe.max_index,
        (double)g_tex_probe.sum_resolves / n, g_tex_probe.full);
    g_tex_probe.presents = g_tex_probe.sum_handles = g_tex_probe.sum_entries = g_tex_probe.sum_pools = 0;
    g_tex_probe.sum_resolves = g_tex_probe.max_handles = g_tex_probe.max_entries = 0;
}
static void tex_resolve_(const DsState* ds, u32 handle, TexRes* x) {
    tex_probe(ds, handle);
    const DsBindings* b = &ds->bind;
    const u32 set_at = (u32)(((u64)handle * VK_FIB_MULT) >> (64 - TEX_RECENT_BITS));
    TexRecent* r = &g_tex_recent[t_rc][set_at];
    /* the results added count the writes in place too, as the memo's do */
    const u64 gw = gpu_mem_generation(),
              adds = atomic_load_explicit(&g_pend_any.adds, memory_order_acquire) + vk_uma_writes(),
              img_adds = vk_gfx_image_adds();
    const u32 surf_epoch = atomic_load_explicit(&g_vk_surf_epoch, memory_order_relaxed), ww_epoch = vk_ww_epoch();
    const u64 take = vk_rt_take_gen();
    const int holds = r->kind && r->x.handle == handle && r->ds == ds && r->tic_base == b->tex_pool &&
                      r->tsc_base == b->smp_pool && r->tex_max == b->tex_max && r->smp_max == b->smp_max &&
                      r->adds == adds && r->img_adds == img_adds && r->surf_epoch == surf_epoch &&
                      r->ww_epoch == ww_epoch && !b->smp_mode && r->gw == gw;
    if (holds && !state_check()) {
        Surf* t = r->x.t;
        if (r->kind == TEX_RECENT_HEADERS) {
            *x = r->x;
            x->t = vk_tex_from_tic(x->tic);
            g_stats.n.tex[VK_TEX_RESOLVED]++;
            return;
        }
        if (r->kind == TEX_RECENT_TARGET) {
            if (vk_surf_layout(t) != VK_IMAGE_LAYOUT_UNDEFINED) note_read(t);
            if (vk_surf_layout(t) != VK_IMAGE_LAYOUT_UNDEFINED) {
                *x = r->x;
                g_stats.n.tex[VK_TEX_KEPT]++;
                return;
            }
        } else if (r->kind == TEX_RECENT_OVER && !tex_over_holds(&r->over)) {
            /* the target was drawn to: the memo's lookup, which takes the texture from it again */
        } else if (r->kind == TEX_RECENT_OVER && r->over.copy) {
            note_read(r->over.rt); /* as the memo's hit notes a read of the target */
            *x = r->x;
            g_stats.n.tex[VK_TEX_KEPT]++;
            return;
        } else if (r->present == g_vk_present && r->take == take && tex_quiet_now(t, ww_epoch)) {
            /* checked in this present and left quiet, and since then no GPU-side write (gw), no CPU write epoch, no
               surface, result or target taken: the check (tex_check) would read the texture's own state to give the
               same answer.
               About six of a draw's textures, at about 200 ns each, spent mostly in cache misses on the Surf */
            *x = r->x;
            g_stats.n.tex[VK_TEX_KEPT]++;
            return;
        } else if ((t = vk_tex_recheck(t))) {
            *x = r->x;
            x->t = t;
            r->x.t = t;
            r->present = g_vk_present;
            r->take = take;
            g_stats.n.tex[VK_TEX_KEPT]++;
            return;
        }
        /* undefined now, or its check failed: the memo's lookup, as before */
    }
    r->kind = TEX_RECENT_NONE;
    /* a way just kept is asked about the storage images pending over its texture at its next lookup only */
    const int memo = tex_resolve_memo(ds, handle, x);
    x->over = memo >= 3;
    if (!memo || ((memo == 1 || memo == 3) && atomic_load_explicit(&g_gfx_img_any, memory_order_relaxed))) return;
    const TexOver over = memo >= 3 ? tex_over_of(x) : (TexOver){0};
    if (memo >= 3 && !over.rt) return;
    *r = (TexRecent){.x = *x,
                     .over = over,
                     .ds = ds,
                     .tic_base = b->tex_pool,
                     .tsc_base = b->smp_pool,
                     .gw = gw,
                     .adds = adds,
                     .img_adds = img_adds,
                     .surf_epoch = surf_epoch,
                     .ww_epoch = ww_epoch,
                     .tex_max = b->tex_max,
                     .smp_max = b->smp_max,
                     .present = g_vk_present,
                     .take = take,
                     .kind = memo < 0      ? TEX_RECENT_HEADERS
                             : memo >= 3   ? TEX_RECENT_OVER
                             : x->t->is_rt ? TEX_RECENT_TARGET
                                           : TEX_RECENT_TEXTURE};
}
static void tex_resolve(const DsState* ds, u32 handle, TexRes* x) {
    const u64 t0 = g_ph.in_sets || g_ph.in_fk ? ph_now() : 0;
    x->slot = 0;
    tex_resolve_(ds, handle, x);
    if (t0) *(g_ph.in_sets ? &g_ph.lk[1] : &g_ph.fk_tex) += ph_now() - t0;
}

int vk_tic_unnormalized(const u32* tic) {
    u32 type = (tic[4] >> 23) & 0xF;
    if (!tic[0] || (tic[5] >> 31) || type == 6) return 0;
    return type == 1 || type == 7 ? 1 : 2;
}
int vk_tex_unnormalized_unheld(const VkSh* s, int i, const u32* tic) {
    return vk_tic_unnormalized(tic) && !s->texture_draw && !(s->si.tex[i].flags & 3) && !(s->si.tex_rect_mask >> i & 1);
}

int vk_tex_num(const u32* tic, const Surf* t) {
    VkFmt f;
    if (vk_tic_reads_stencil(tic)) return 1; /* a depth target's stencil is unsigned, whatever the surface holds */
    f = t ? t->f : vk_tic_format(tic[0], 0);
    return f.is_int ? (f.sint ? 2 : 1) : 0;
}

int vk_image_keyable(const ShaderInfo* si, int i) {
    return (si->img[i].type == 1 || si->img[i].type == 3 || si->img[i].type == 4 || si->img[i].type == 5) &&
           si->img[i].kind != 1;
}

int vk_image_key(const ShaderInfo* si, int i, const u32* tic) {
    return !!vk_tic_format(tic[0], 0).is_int != !!si->img[i].bindless;
}

VkImageView vk_storage_image_view(Surf* t, const ShaderInfo* si, int i, u64* bytes) {
    /* a hosted surface: vk_tex_storage_view writes its host's image where that has storage usage, else gives it an
       image of its own (docs/dev/one-image.md) */
    int volume = si->img[i].type == 5;
    int kind = si->img[i].kind;
    *bytes = vk_surf_guest_size(t);
    /* a 3D surface is a block linear 3D texture at its own size, written back as one volume (vk_surf_flush) */
    if (!t || !t->storage_capable || !vk_surf_can_writeback(t) || !t->levels ||
        (volume ? t->type != VK_IMAGE_VIEW_TYPE_3D || !t->bl || t->sw != t->w || t->sh != t->h
                : t->depth3d != 1 || (si->img[i].type != 3 && si->img[i].type != 4)) ||
        !*bytes || *bytes > UINT32_MAX)
        return VK_NULL_HANDLE;
    /* an sRGB surface is written through its linear twin (vk_tex_storage_view's view, surf_create_'s EXTENDED_USAGE):
       NVN's image stores convert no sRGB, so the program's bytes land as it wrote them. One game's upscaler stores
       its already encoded frame into an RGBA8 sRGB image, and refused, its whole frame stayed black */
    if (kind == 1 ? t->f.vk != VK_FORMAT_R32_UINT
                  : (!vk_format_storage_write(vk_srgb_as(t->f.vk, 0)) && !vk_tex_storage_alias(t->f.vk)) ||
                        kind != (t->f.is_int ? t->f.sint ? 3 : 2 : 0))
        return VK_NULL_HANDLE;
    /* a 2D array surface sees every layer of the image, a single layer one too */
    return vk_tex_storage_view(t, vk_storage_image_type(si, i));
}
VkImageViewType vk_storage_image_type(const ShaderInfo* si, int i) {
    /* the program's dimension (SUST's: 0 1D, 2 1D array, 3 2D, 4 2D array, 5 3D), a 1D one declared as 2D */
    u32 type = si->img[i].type;
    return type == 5                ? VK_IMAGE_VIEW_TYPE_3D
           : type == 2 || type == 4 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                                    : VK_IMAGE_VIEW_TYPE_2D;
}

/* Whether a is an address of the GPU's address space. gmmu_run looks an address up by its low
   GMMU_ADDRESS_SPACE_BITS, so a value above them aliases onto whatever is mapped at those bits */
static int gbuf_address(u64 a) { return a && !(a >> GMMU_ADDRESS_SPACE_BITS); }
/* An indirect buffer's address (SH_GBUF_INDIRECT): the 64-bit pointer at its cell, read from guest memory as the
   program loads it, a pending write there landed first. The cell is at the address its parent's constant buffer word
   holds (v). A cell or a pointer with no memory mapped binds nothing (0), and so does a cell whose 8 bytes are no
   address at all. One game's plant culling programs reach a buffer through a pointer at bytes 0x40 to 0x60 of a
   block that, in their dispatches, holds the view's matrices. Two floats there whose bits 32 to 39 fell on mapped
   memory passed for a pointer in a frame now and then: the program got 16 MiB at a nonsense, unaligned address, the
   GPU mirror refused the dispatch for it (compute.c mirror_plan), and the plants' draws did not get that frame's
   lists. Trees and bushes lost their leaves for one frame, a few times a minute */
static u64 gbuf_pointer(u32 off, const u32* v) {
    u64 cell = (((u64)v[1] << 32) | v[0]) + SH_GBUF_CELL(off), cpu = 0;
    u32 w[2];
    if (cell == SH_GBUF_CELL(off) || !gbuf_address(cell) || gmmu_run(cell, 8, &cpu) < 8) return 0;
    vk_buf_mem_need(cell, 8);
    vk_gmem_words(cell, w, 2);
    u64 pointer = ((u64)w[1] << 32) | w[0];
    return gbuf_address(pointer) && gmmu_run(pointer, 4, &cpu) ? pointer : 0;
}
u32 vk_gbuf_desc(int stage, u32 off, const u32* v, u64* addr) {
    u32 size = v[2];
    u64 cpu = 0;
    /* An address with nothing mapped there is no buffer, as address 0 is: it reads zeros and its writes land nowhere,
       as the copies of guest memory gave it before. The program cannot access it, or it would fault on the console.
       An Ounce game's dispatches leave such an address in a slot, and the GPU mirror took no dispatch with one: each
       copied its written buffers on the CPU instead, about 230 MB a second of one race */
    *addr = SH_GBUF_INDIRECT(off) ? gbuf_pointer(off, v) : ((u64)v[1] << 32) | v[0];
    if (!gbuf_address(*addr)) *addr = 0;
    if (!shader_gbuf_sized(stage, off)) {
        /* a bare address in the program's own constant buffer has no size beside it: the memory mapped from it on,
           whole words, to the cap below (Eden binds such a buffer to the end of its mapping, at most 8 MiB) */
        u64 run = *addr ? gmmu_run(*addr, 16u << 20, &cpu) : 0;
        if (!run) *addr = 0;
        size = (u32)run & ~3u;
    } else if (*addr && !gmmu_run(*addr, 1, &cpu))
        *addr = 0;
    if (!size) size = 16;
    if (size > (16u << 20)) size = 16u << 20;
    return (size + 3) & ~3u;
}

/* The images whose bound format changes the program's store type. These bits have their own shader key words. */
static u32 image_variant(const DsState* ds, int stage, const VkSh* s, u32* signed_images) {
    u64 tic_base = ds->bind.tex_pool;
    u32 bits = 0;
    *signed_images = 0;
    for (int i = 0; i < s->si.nimg; i++) {
        if (!vk_image_keyable(&s->si, i)) continue;
        ShTex handle_info = {
            .cbuf_off = s->si.img[i].cbuf_off, .bindless = s->si.img[i].bindless, .bl_cbuf = s->si.img[i].bl_cbuf};
        u32 handle = tex_handle_cb(ds, stage, ds->bind.tex_bank, &handle_info), tic[8];
        vk_gmem_words(tic_base + (handle & 0xFFFFF) * 32ull, tic, 8);
        if (vk_image_key(&s->si, i, tic)) bits |= 1u << i;
        if (vk_tex_num(tic, NULL) == 2) *signed_images |= 1u << i;
    }
    return bits;
}

/* the textures of s, a vertex program, whose headers are integer, by the header alone as image_variant reads its
   images: its variant's unsigned and signed masks, which the key holds for its first 32 textures. Depth compares,
   indexed tables and raw loads take their number type elsewhere. *rect: the 2D textures whose headers take
   unnormalized coordinates */
static u32 vs_tex_variant(const DsState* ds, const VkSh* s, u32* signed_textures, u64* rect, u8* query, int* queried) {
    u64 tic_base = ds->bind.tex_pool;
    int nt = s->si.ntex > SH_MAXTEX ? SH_MAXTEX : s->si.ntex;
    u32 bits = 0;
    *signed_textures = 0;
    *rect = 0;
    *queried = 0;
    memset(query, 0, SH_MAXTEX);
    for (int i = 0; i < nt; i++) {
        const ShTex* st = &s->si.tex[i];
        if (st->flags & (SNX_TEX_INDEXED | 1)) continue;
        if ((st->flags & SNX_TEX_MEMORY) && st->cbuf_off == SH_PROBE_NONE) continue; /* no texture, no header */
        u32 handle = tex_handle(ds, 0, ds->bind.tex_bank, &s->si, i), tic[8];
        vk_gmem_words(tic_base + (handle & 0xFFFFF) * 32ull, tic, 8);
        if (vk_tic_unnormalized(tic) == 1) *rect |= 1ull << i;
        if (s->si.tex_query_mask >> i & 1) { /* only a TXQ names it: the header's dimension (fs_key) */
            query[i] = vk_tic_query_hint(tic);
            *queried |= query[i] != 0;
        }
        if (st->shadow) continue;
        int num = vk_tex_num(tic, NULL);
        if (!num) continue;
        if (i >= 32) {
            LOG_LIMIT(1,
                      "vulkan: a vertex program's texture %d has an integer header (format %02x), past the 32 its key "
                      "holds: it reads zeros\n",
                      i, tic[0] & 0x7F);
            continue;
        }
        bits |= 1u << i;
        if (num == 2) *signed_textures |= 1u << i;
    }
    return bits;
}

/* What picks the fragment shader's variant: which of its textures and outputs are integer (signed), its color textures
   compared as depth and their functions, and its inputs the stage before doesn't write. 0s when the program itself
   is drawn */
typedef struct {
    u64 tm, ts, dm, rect;
    u64 advanced_blend;
    u64 predraw; /* the slots that read their target as it was before the draw (ShaderInfo.predraw_slots) */
    u32 early;   /* vk_shader_get_ex's early */
    u32 advanced_mask, config;
    u32 rm, rs, df, unfed;
    u32 minmax;          /* the textures the program takes a min/max reduction of itself (vk_shader_get_ex's minmax) */
    u32 prim;            /* the generics a mesh program writes per primitive (ShaderInfo.prim_mask), as fs0's key */
    u8 query[SH_MAXTEX]; /* the dimensions of the textures only a TXQ names (ShaderInfo.tex_query_hint) */
    int queried;         /* any of them */
} FsKey;
/* the integer color targets (rm, signed rs) tg names, which key the fragment shader's outputs */
static void rt_int_targets(const DsTargets* tg, u32* rm, u32* rs) {
    *rm = *rs = 0;
    for (u32 i = 0; i < tg->count; i++) {
        if (!tg->color[i].format) continue;
        VkFmt f = vk_rt_format(tg->color[i].format);
        if (f.is_int) {
            *rm |= 1u << i;
            if (f.sint) *rs |= 1u << i;
        }
    }
}
/* the last draw's fs_key: its inputs, and what it resolved and keyed. The same inputs resolve the same textures and
   make the same key. The inputs are the program, the texture bindings (not the generation of all bindings, which
   moves with the constant buffers that most draws bind again), the handle words, the targets' integer outputs, and
   what each slot's resolve checks. Those checks are the stamps of the texture front table (tex_resolve), the
   targets' take generation (tex_take_drawn), and the present (vk_tex_recheck's checks once a frame). About a third
   of one game's draws read other handle words than the draw before, and a sixth run another program. The key
   holds for most of the rest. Only where each slot's texture is one the memo keeps, one over a target with that
   target's write generation (TexOver: the target's draws move none of these stamps), and each texture is quiet in
   this present and epoch, as vk_tex_recheck's quiet check asks (a texture that isn't takes a full check at each
   lookup). A compute result pending over a slot's texture
   or headers is one added since the key was made, which moves the results added (the stamp tex_resolve keeps a
   texture by, pending_pages.c's count_add): those made the key land the results over them first. With
   draw_state_check=1 the key is made again in full and compared (fs_key_check) */
typedef struct {
    const DsState* ds;
    const VkSh* s0;
    u64 tex_pool, smp_pool, gw, adds, img_adds, take;
    u32 tex_max, smp_max, smp_mode, tex_bank, surf_epoch, ww_epoch, present, last_out, rt_int, rt_sint;
    int nt, valid;
    u32 handles[SH_MAXTEX];
    u32 res_serial[SH_MAXTEX];
    TexRes res[SH_MAXTEX];
    TexOver over[SH_MAXTEX]; /* by slot: the target a slot's texture is kept over, rt NULL for none */
    FsKey fk;
} FsLast;
static FsLast g_fs_last[RC_SLOTS];
/* the reads of the first nt textures of the fragment key's memo noted, as its hit (fs_key) and the kept resolve take
   them. A target read whole is noted read on each draw, as tex_resolve's hit does. Not a crop of one (a copy in no
   row of the surface table, rt_crop): its generation never moves, so it would reload the target at its address on
   each draw. A copy of a target: the read is the target's, as the memo's hit notes it */
static void fs_last_notes(int nt) {
    const FsLast* f = &g_fs_last[t_rc];
    for (int i = 0; i < nt; i++) {
        Surf* t = f->res[i].t;
        if (t && t->is_rt && t->row && !(t->gva >> 63) && vk_surf_layout(t) != VK_IMAGE_LAYOUT_UNDEFINED)
            note_read(t);
        if (t && f->over[i].rt && f->over[i].copy) note_read(f->over[i].rt);
    }
    g_stats.n.tex[VK_TEX_KEPT] += (u64)nt;
}
/* whether the slots' textures res, which the last draw resolved, hold as they are (FsLast): a target still defined, a
   texture still quiet, one over a target (over, by slot) with that target as it was */
static int fs_last_holds(const TexRes* res, const TexOver* over, int nt, u32 ww_epoch) {
    for (int i = 0; i < nt; i++) {
        const Surf* t = res[i].t;
        if (!t) continue;
        if (t->is_rt ? vk_surf_layout(t) == VK_IMAGE_LAYOUT_UNDEFINED : !tex_quiet_now(t, ww_epoch)) return 0;
        if (over[i].rt && !tex_over_holds(&over[i])) return 0;
    }
    return 1;
}
/* whether only constant buffer uploads wrote since generation since, and none of them the headers of the first nt
   handles in the pools of b: a Maxwell game uploads about three times a draw, and each moved the generation that the
   fragment key's memo and the kept resolve hold by. The handles themselves are read again from the bank */
static int uploads_only_since(u64 since, const DsBindings* b, const u32* handles, int nt) {
    if (gpu_mem_generation_other() > since) return 0;
    for (int i = 0; i < nt; i++) {
        const u64 tic_at = b->tex_pool + (handles[i] & 0xFFFFF) * 32ull,
                  tsc_at = b->smp_pool + ((handles[i] >> 20) & 0xFFF) * 32ull;
        if (gpu_mem_dirty_since(since, tic_at, 32) || gpu_mem_dirty_since(since, tsc_at, 32)) return 0;
    }
    return 1;
}
static int tex_ix_gave(const TexRes* x);
/* whether each slot's texture of res is one the memo keeps, with the target each is kept over into over (by slot) */
static int fs_last_keepable(const TexRes* res, int nt, TexOver* over) {
    for (int i = 0; i < nt; i++) {
        over[i] = (TexOver){0};
        if (!res[i].t || tex_ix_gave(&res[i])) continue; /* an entry of tex_ix keeps only plain textures */
        if (!res[i].memo) return 0;
        const TexMemo* m = &g_tex_memo[t_rc].set[(res[i].memo - 1) / TEX_MEMO_WAYS][(res[i].memo - 1) % TEX_MEMO_WAYS];
        if (m->t != res[i].t) return 0;
        if (!m->over) continue;
        over[i] = tex_over_of(&res[i]);
        if (!over[i].rt) return 0;
    }
    return 1;
}
static void draw_differs(const char* what);
/* the bits of fk that slot i of s0, the fragment program, keys with its resolution r. nd: the depth compares of color
   textures keyed before it, which number its function in fk->df */
static void fs_slot_bits(const VkSh* s0, int i, const TexRes* r, FsKey* fk, u32* nd) {
    const ShTex* st = &s0->si.tex[i];
    if (!(st->flags & (SNX_TEX_INDEXED | 1)) && vk_tic_unnormalized(r->tic) == 1) fk->rect |= 1ull << i;
    /* a texture only a TXQ names: a 2D query until the header says what it is (a 3D query answers its depth,
       which a 2D slot can't bind) */
    if (!(st->flags & (SNX_TEX_INDEXED | 1)) && (s0->si.tex_query_mask >> i & 1)) {
        fk->query[i] = vk_tic_query_hint(r->tic);
        fk->queried |= fk->query[i] != 0;
    }
    if (st->shadow) {
        if (st->flags & SNX_TEX_INDEXED) return; /* the selected entry's function comes from the table */
        /* a depth compare of a color texture compares its first component, which Vulkan's compare samplers
           can't do on a color image: the shader samples it and compares (the TSC's function, LEQUAL when the
           TSC has none, as vk_tex_bind_sampler sets) */
        Surf* t = r->t;
        if (t && !t->f.depth && !t->f.is_int) {
            u32 func = (r->tsc[0] >> 9) & 1 ? (r->tsc[0] >> 10) & 7 : 3;
            fk->dm |= 1ull << i;
            if (*nd < SH_DC_COLOR_MAX) fk->df |= func << (3 * *nd);
            (*nd)++;
        }
        return;
    }
    int num = vk_tex_num(r->tic, r->t);
    if (num) fk->tm |= 1ull << i;
    if (num == 2) fk->ts |= 1ull << i;
    /* a min/max reduction the device's sampler can't take, which the program takes of the slot's texels: not of
       an indexed slot's (whose texture changes within the draw), nor where a texture only a TXQ names may number
       the variant's slots otherwise (fs_slot_res), nor past the key's room */
    if (st->flags & SNX_TEX_INDEXED) return;
    int reduce = vk_tex_minmax_in_program(r->tsc, r->tic, r->t, vk_tex_view_type(st), num);
    const char* which = reduce == 1 ? "least" : "greatest";
    if (reduce && (i >= SH_MINMAX_SLOTS || s0->si.tex_query_mask)) {
        if (i >= SH_MINMAX_SLOTS)
            LOG_LIMIT(1,
                      "vulkan: a fragment program's texture %d averages the texels its sampler asks the %s of: "
                      "the program takes them itself for its first %d textures\n",
                      i, which, SH_MINMAX_SLOTS);
        else
            LOG_LIMIT(1,
                      "vulkan: a fragment program's texture %d averages the texels its sampler asks the %s of: "
                      "a program with a texture only a TXQ names doesn't take them itself\n",
                      i, which);
        return;
    }
    if (reduce) fk->minmax |= (1u | (reduce == 2 ? 1u << SH_MINMAX_SLOTS : 0)) << i;
}
/* draw_state_check=1: the last draw's key, which this draw would have kept, against the one made again in full: the
   same variant and, slot by slot, the same headers and texture, or the difference is counted and warned of */
static void fs_key_check(const FsLast* kept, const TexRes* res, int nt, const FsKey* fk) {
    const FsKey* k = &kept->fk;
    int same = k->tm == fk->tm && k->ts == fk->ts && k->dm == fk->dm && k->rect == fk->rect && k->rm == fk->rm &&
               k->rs == fk->rs && k->df == fk->df && k->unfed == fk->unfed && k->minmax == fk->minmax &&
               k->queried == fk->queried && !memcmp(k->query, fk->query, sizeof k->query);
    for (int i = 0; i < nt && same; i++)
        same = kept->res[i].t == res[i].t && !memcmp(kept->res[i].tic, res[i].tic, sizeof res[i].tic) &&
               !memcmp(kept->res[i].tsc, res[i].tsc, sizeof res[i].tsc);
    if (!same) draw_differs("fragment key or texture kept from the draw before");
}
/* draw_slots=3 (docs/dev/draw-path-rewrite.md, step 5): the fragment program's texture slots. Each keeps the handle it
   resolved, the draw state and pools it was of, and what it resolved to. Where the draw's fragment key is made again
   (another handle in another slot, a result added or a GPU-side write elsewhere), a slot with the same handle takes
   its texture with no lookup while no event moved over it: the memo's way still names it, and the texture events
   (tex_events_gen over its headers and memory) are those its last check read, in the same present and epoch, with the
   same surface bucket and write generation. Only plain textures: a target or a texture over one is looked up */
static struct {
    const DsState* ds;
    u64 tex_pool, smp_pool;
    u32 handle;
    TexRes res;
    /* the view and the sampler bound for the slot's texture, as the memo's way keeps them (tex_bind_view_): kept in the
       slot, so a draw that keeps the slot asks the memo nothing */
    struct {
        u64 frame;
        const Surf* t;
        VkImage img;
        u32 floor, how;
        VkImageView view;
    } view;
    struct {
        u64 frame;
        const Surf* t;
        VkImage img;
        u32 how;
        VkSampler smp;
    } smp;
} g_tex_slots[RC_SLOTS][SH_MAXTEX];
static void slot_wrong(const char* what);
static int tex_slot_holds(const DsState* ds, u32 handle, const TexRes* r) {
    const Surf* t = r->t;
    if (!t || !r->memo || r->over || !g_settings.texture_events) return 0;
    const TexMemo* m = &g_tex_memo[t_rc].set[(r->memo - 1) / TEX_MEMO_WAYS][(r->memo - 1) % TEX_MEMO_WAYS];
    /* a slot keeps t across draws, and the surface can be freed since (surf_free): the memo's epoch of the surface
       table at t's address moves then (surf_changed). Ask it before the first read of t */
    if (m->t != t || m->surf_epoch != vk_surf_epoch_at(m->t_gva)) return 0;
    if (t->is_rt || t->host) return 0;
    const u64 tic_at = ds->bind.tex_pool + (handle & 0xFFFFF) * 32ull,
              tsc_at = ds->bind.smp_pool + ((handle >> 20) & 0xFFF) * 32ull;
    if (m->t != t || m->handle != handle || m->ds != ds || m->tic_base != ds->bind.tex_pool ||
        m->tsc_base != ds->bind.smp_pool || m->rt || m->over || m->copy || !m->e_ok)
        return 0;
    tex_events_watch();
    u32 egen;
    return tex_events_gen(m->t, tic_at, tsc_at, &egen) && m->egen == egen && m->e_present == g_vk_present &&
           m->e_epoch == vk_ww_epoch() && m->surf_epoch == vk_surf_epoch_at(m->t_gva) && m->t->quiet &&
           m->t->upload_valid && m->t->wgen == m->e_wgen;
}
typedef __typeof__(g_tex_slots[0][0]) TexSlot;
/* tex_ix (docs/dev/draw-path-rewrite.md, option B's texture step): an entry for each handle that a bind names, by its
   pool indices (the TIC index and the TSC index, with the pools of the draw state). It keeps what the handle resolved
   to and the view and sampler made of it, as a fragment slot does (sl), for every slot, stage and draw that binds the
   handle. It holds also over presents and write tracking epochs, until an event moves over its entry:
   - while none of the global stamps moved since its last check (at), with one compare of each;
   - else by the events over its own memory: the surface table at the texture's address (asked first, as the entry
     keeps a Surf), ADDR_GENS_TEX over the two headers and the texture (results added or landed, GPU-side writes, the
     GPU's mappings, targets taken, surfaces made or freed there), the CPU's writes to the two headers at a new epoch
     (headers_unwritten), and the texture's own check once in each present and epoch.
   Plain textures and targets read whole (each take of a target checks that it is defined and notes the read, and the
   target's own draws are no event for its entry). A texture over a target or on the host is resolved at each use.
   TexRes.slot names an entry as SH_MAXTEX + 1 + its number */
#define TEX_IX_BITS 11
#define TEX_IX_WAYS 2
typedef struct {
    u64 gw, adds, img_adds, take, present;
    u32 surf_epoch, ww_epoch, map;
} TexStamps;
typedef struct {
    TexSlot sl;
    TexStamps at; /* the global stamps when its last check passed */
    u64 t_gva;
    u32 tex_max, smp_max;
    u32 surf_epoch;     /* the surface table's at t_gva */
    u32 hgen, egen, wgen; /* the generations over the headers and over the texture (tex_ix_gen), and the texture's
                             write generation */
    u8 hdr_moved;         /* tex_ix=2: an event logged over the headers' granules, which the next check compares */
    u32 hdr_epoch, wseen, cgen; /* the headers' CPU writes (headers_unwritten) */
    u8 cgen_ok, ok;
    u8 rt; /* the texture is a render target read whole, as the memo keeps one (TexMemo.rt) */
    /* tex_ix_index: the entry's granules are in the event index (indexed), and no event logged over them since it was
       made (ev_ok). serial: its make, which the index's nodes name */
    u8 indexed, ev_ok;
    u32 serial;
    u64 ev_touched, tex_wgen;
    u32 sp[6]; /* tex_ix_spaces at its make, for the why line */
    u32 used;
} TexIx;
static u64 g_tx_ev_touched[RC_SLOTS];
static struct {
    TexIx e[1u << TEX_IX_BITS][TEX_IX_WAYS];
    u32 use;
} g_tex_ix[RC_SLOTS];
/* The event index of tex_ix (docs/dev/draw-path-rewrite.md, option B's texture step): the entries by the slots of
   their granules (addr_gens_slots), which ADDR_GENS_TEX's log of bumps (addr_gens_log_drain) clears. A node names an
   entry by its number and its serial, and what it covers: the headers or a plain texture (every bump), or a target
   read whole (only ADDR_GENS_GPU's bumps: its own draws change its pixels, not what a slot binds). A drain clears the
   entries of each slot logged, and drops the nodes it walks that name an entry cleared or made again since. An entry
   over more granules than TEX_IX_SPAN, or made when no node was free, is not indexed, and reads its generations at
   each check as before */
#define TEX_IX_NODES 131072
#define TEX_IX_SPAN  64
enum { TEX_EV_ANY, TEX_EV_GPU, TEX_EV_HDR };
static struct {
    int started;
    u64 tail;
    u32 head[ADDR_GENS_SLOTS]; /* a slot's first node, plus one: 0 for none */
    u32 free, fresh;           /* the free nodes' first, plus one; the nodes never used, from the top */
    struct {
        u32 next, serial;
        u16 entry;
        u8 kind;
    } node[TEX_IX_NODES];
} g_tix_ev[RC_SLOTS];
static int tex_ix_on(void) {
    return g_settings.tex_ix && g_settings.draw_slots >= 3 && g_settings.texture_events;
}
static TexStamps tex_stamps_now(void) {
    return (TexStamps){.gw = gpu_mem_generation(),
                       .adds = atomic_load_explicit(&g_pend_any.adds, memory_order_acquire) + (vk_uma_fast() ? vk_uma_writes() : 0),
                       .img_adds = vk_gfx_image_adds(),
                       .take = vk_rt_take_gen(),
                       .present = g_vk_present,
                       .surf_epoch = atomic_load_explicit(&g_vk_surf_epoch, memory_order_relaxed),
                       .ww_epoch = vk_ww_epoch(),
                       .map = gpu_map_gen_fast()};
}
/* rt: for a target read whole, which the targets' take count tells nothing of (a read of a target moves it) */
static int tex_stamps_same(const TexStamps* a, const TexStamps* b, int rt) {
    return a->gw == b->gw && a->adds == b->adds && a->img_adds == b->img_adds && (rt || a->take == b->take) &&
           a->present == b->present && a->surf_epoch == b->surf_epoch && a->ww_epoch == b->ww_epoch && a->map == b->map;
}
static TexIx* tex_ix_set(u32 handle) {
    return g_tex_ix[t_rc].e[((u64)handle * VK_FIB_MULT) >> (64 - TEX_IX_BITS)];
}
static int tex_ix_is(const TexIx* e, const DsState* ds, u32 handle) {
    const DsBindings* b = &ds->bind;
    return e->ok && e->sl.handle == handle && e->sl.ds == ds && e->sl.tex_pool == b->tex_pool &&
           e->sl.smp_pool == b->smp_pool && e->tex_max == b->tex_max && e->smp_max == b->smp_max;
}
/* the events over an entry's memory: for a plain texture, tex_events_gen over the headers and the texture. For a
   render target read whole, ADDR_GENS_TEX over the headers and ADDR_GENS_GPU over the target (a result or a change of
   the mappings there): the target's own draws change its pixels on the GPU, not what the slot binds */
/* Apart: the headers' in hgen and the texture's in tgen. A header's granule (ADDR_GENS_SHIFT) holds the pool around
   it, and in some games the targets and buffers the GPU writes too: there the headers' generations move at most draws
   while the 64 bytes stay, which tex_ix_headers_same then compares */
static int tex_ix_gen_at(const Surf* t, int rt, u64 tic_at, u64 tsc_at, u32* read_mark, u32* hgen, u32* tgen) {
    if (atomic_load_explicit(&g_pend_any.overflow, memory_order_relaxed)) return 0;
    return addr_gens_read_tex_ix_at(tic_at, tsc_at, rt ? ADDR_GENS_GPU : ADDR_GENS_TEX, t->gva,
                                    rt ? vk_surf_guest_size(t) : t->size, read_mark, hgen, tgen);
}
static int tex_ix_gen(const Surf* t, int rt, u64 tic_at, u64 tsc_at, u32* hgen, u32* tgen) {
    return tex_ix_gen_at(t, rt, tic_at, tsc_at, NULL, hgen, tgen);
}
/* a target an entry keeps, at each take: defined (else memory has its texels, and the full resolve reads them), and
   noted read, as the memo's hit notes it */
static int tex_ix_target_take(Surf* t) {
    if (vk_surf_layout(t) == VK_IMAGE_LAYOUT_UNDEFINED) return 0;
    note_read(t);
    return 1;
}
/* the generations of the three spaces ADDR_GENS_TEX sums, over the headers (0 to 2) and over the texture (3 to 5) */
static void tex_ix_spaces(const Surf* t, int rt, u64 tic_at, u64 tsc_at, u32* g) {
    static const int sp[3] = {ADDR_GENS_GPU, ADDR_GENS_WRITE, ADDR_GENS_TAKE};
    for (int k = 0; k < 3; k++) {
        u32 a = 0, b = 0, c = 0;
        addr_gens_read(sp[k], tic_at, 32, &a);
        addr_gens_read(sp[k], tsc_at, 32, &b);
        addr_gens_read(sp[k], t->gva, rt ? vk_surf_guest_size(t) : t->size, &c);
        g[k] = a + b;
        g[3 + k] = c;
    }
}
static TexIx* tex_ix_entry(u32 k) { return &g_tex_ix[t_rc].e[0][0] + k; }
static void tex_ev_node_free(u32 k) {
    g_tix_ev[t_rc].node[k].next = g_tix_ev[t_rc].free;
    g_tix_ev[t_rc].free = k + 1;
}
static void tex_ev_event(u32 slot, u32 kind, void* ctx) {
    (void)ctx;
    __typeof__(g_tix_ev[0])* ev = &g_tix_ev[t_rc];
    if (kind == ADDR_GENS_LOG_ALL) { /* the log tells nothing: every entry cleared, and the index empty */
        for (u32 k = 0; k < TEX_IX_WAYS << TEX_IX_BITS; k++) tex_ix_entry(k)->ev_ok = 0;
        memset(ev->head, 0, sizeof ev->head);
        ev->free = ev->fresh = 0;
        g_tx_ev_touched[t_rc]++;
        g_tx_ix_n[TX_IX_EV_ALL]++;
        return;
    }
    u32* at = &ev->head[slot];
    while (*at) {
        const u32 k = *at - 1;
        TexIx* e = tex_ix_entry(ev->node[k].entry);
        const int live = e->serial == ev->node[k].serial && e->ev_ok;
        if (live && ev->node[k].kind == TEX_EV_GPU && kind != ADDR_GENS_LOG_GPU) { /* a target's own draws */
            at = &ev->node[k].next;
            continue;
        }
        if (live && ev->node[k].kind == TEX_EV_HDR) { /* the headers' granules: compared at the next check */
            e->hdr_moved = 1;
            g_tx_ev_touched[t_rc]++;
            at = &ev->node[k].next;
            continue;
        }
        if (live) {
            e->ev_ok = 0;
            g_tx_ev_touched[t_rc]++;
            g_tx_ix_n[TX_IX_EV_CLEARED]++;
        }
        *at = ev->node[k].next;
        tex_ev_node_free(k);
    }
}
/* the events logged since the last drain, which clear the entries over them */
static void tex_ev_drain(void) {
    __typeof__(g_tix_ev[0])* ev = &g_tix_ev[t_rc];
    if (!ev->started) {
        addr_gens_log_start();
        ev->tail = addr_gens_log_head();
        ev->started = 1;
        return;
    }
    if (addr_gens_log_head() != ev->tail) ev->tail = addr_gens_log_drain(ev->tail, tex_ev_event, NULL);
}
/* every slot's list without the nodes that name an entry cleared or made again since: when no node is free */
static void tex_ev_sweep(void) {
    __typeof__(g_tix_ev[0])* ev = &g_tix_ev[t_rc];
    for (u32 slot = 0; slot < ADDR_GENS_SLOTS; slot++)
        for (u32* at = &ev->head[slot]; *at;) {
            const u32 k = *at - 1;
            const TexIx* e = tex_ix_entry(ev->node[k].entry);
            if (e->serial == ev->node[k].serial && e->ok && e->ev_ok) {
                at = &ev->node[k].next;
                continue;
            }
            *at = ev->node[k].next;
            tex_ev_node_free(k);
        }
    g_tx_ix_n[TX_IX_EV_SWEPT]++;
}
/* e's granules into the index: the headers' and the texture's (a target's for ADDR_GENS_GPU alone). 0 where they are
   too many or no node is free */
static int tex_ev_index(TexIx* e, u32 k, u64 tic_at, u64 tsc_at, const Surf* t, int rt) {
    __typeof__(g_tix_ev[0])* ev = &g_tix_ev[t_rc];
    u32 slots[2 + TEX_IX_SPAN], kinds[2 + TEX_IX_SPAN];
    u32 n = addr_gens_slots(tic_at, 32, slots, 1);
    n += addr_gens_slots(tsc_at, 32, slots + n, 1);
    const u32 nt = n == 2 ? addr_gens_slots(t->gva, rt ? vk_surf_guest_size(t) : t->size, slots + 2, TEX_IX_SPAN) : 0;
    if (!nt) return 0;
    for (u32 i = 0; i < 2 + nt; i++) kinds[i] = i < 2 ? TEX_EV_HDR : rt ? TEX_EV_GPU : TEX_EV_ANY;
    n = 2 + nt;
    if (!ev->free && ev->fresh + n > TEX_IX_NODES) tex_ev_sweep();
    for (u32 i = 0; i < n; i++) {
        u32 j;
        if (ev->free) {
            j = ev->free - 1;
            ev->free = ev->node[j].next;
        } else if (ev->fresh < TEX_IX_NODES)
            j = ev->fresh++;
        else
            return 0; /* the nodes put stay: they name this serial, and a drain drops them */
        ev->node[j].entry = (u16)k;
        ev->node[j].serial = e->serial;
        ev->node[j].kind = (u8)kinds[i];
        ev->node[j].next = ev->head[slots[i]];
        ev->head[slots[i]] = j + 1;
    }
    return 1;
}
/* A plain texture's granules moved (a GPU-side write, a result, a target taken or a surface there, or only another
   surface in the same granule): what the memo's hit asks then, as its checks hold for a texture the memo keeps. No
   result and no storage image pending over its memory, no target at its address, and its own check gives it again
   (vk_tex_recheck, which takes in a target drawn over it). Targets are not asked again */
static int tex_ix_texture_holds(const TexIx* e, Surf* t) {
    const u64 size = vk_surf_guest_size(t);
    g_tx_why[TW_TEX_ASKED]++;
    /* a target made at its address since: the full lookup takes the target (as an entry is made only of a texture with
       none there) */
    if (e->rt || vk_rt_find(t->gva) || pend_hit(&g_pend_any, t->gva, size)) return 0;
    if (atomic_load_explicit(&g_gfx_img_any, memory_order_relaxed) && vk_gfx_image_pending_besides(t->gva, size, t))
        return 0;
    if (vk_tex_recheck(t) != t) return 0;
    g_tx_why[TW_TEX_HELD]++;
    return 1;
}
/* the headers in memory now, the same 64 bytes as e's: read after their generations, so a write those count is in them */
static int tex_ix_headers_same(const TexIx* e, u64 tic_at, u64 tsc_at) {
    u32 tic[8], tsc[8];
    vk_gmem_words(tic_at, tic, 8);
    vk_gmem_words(tsc_at, tsc, 8);
    g_tx_why[TW_HDR_COMPARED]++;
    return !memcmp(tic, e->sl.res.tic, sizeof tic) && !memcmp(tsc, e->sl.res.tsc, sizeof tsc);
}
/* whether e, an entry of handle for ds, still gives its texture: by the stamps, else by the events over it */
static int tex_ix_holds_at(TexIx* e, const DsState* ds, u32 handle, const TexStamps* now, u32* read_mark) {
    Surf* t = e->sl.res.t;
    if (tex_stamps_same(&e->at, now, e->rt)) { /* the surface table's epoch is one of them: t lives */
        if (e->rt && !tex_ix_target_take(t)) {
            g_tx_ix_n[TX_IX_F_TEXTURE]++;
            e->ok = 0;
            return 0;
        }
        g_tx_ix_n[TX_IX_STAMPS]++;
        return 1;
    }
    if (e->indexed && e->ev_ok && !e->hdr_moved && !state_check() && e->ev_touched == g_tx_ev_touched[t_rc] &&
        (e->rt || e->tex_wgen == g_vk_tex_wgen_gen) &&
        !atomic_load_explicit(&g_pend_any.overflow, memory_order_relaxed) &&
        e->at.surf_epoch == now->surf_epoch && e->at.ww_epoch == now->ww_epoch && e->at.present == now->present &&
        e->at.map == now->map && (e->rt || e->at.take == now->take)) {
        if (e->rt && !tex_ix_target_take(t)) {
            g_tx_ix_n[TX_IX_F_TEXTURE]++;
            e->ok = 0;
            return 0;
        }
        e->at = *now;
        g_tx_ix_n[TX_IX_STAMPS]++;
        return 1;
    }
    int fail = -1;
    const u64 tic_at = ds->bind.tex_pool + (handle & 0xFFFFF) * 32ull,
              tsc_at = ds->bind.smp_pool + ((handle >> 20) & 0xFFF) * 32ull;
    u32 hgen = 0, egen = 0;
    if (e->at.surf_epoch != now->surf_epoch &&
        e->surf_epoch != vk_surf_epoch_at(e->t_gva)) /* before any read of t, which can be freed since */
        fail = TX_IX_F_SURFACE;
    else if (t->is_rt != e->rt || t->host)
        fail = TX_IX_F_KIND;
    else if (e->indexed ? !e->ev_ok || atomic_load_explicit(&g_pend_any.overflow, memory_order_relaxed)
                        : (tex_events_watch(), !tex_ix_gen_at(t, e->rt, tic_at, tsc_at, read_mark, &hgen, &egen) ||
                           (egen != e->egen && !tex_ix_texture_holds(e, t))))
        fail = TX_IX_F_GENS;
    else if (e->indexed && state_check() && (!tex_ix_gen_at(t, e->rt, tic_at, tsc_at, read_mark, &hgen, &egen) || egen != e->egen ||
                                             (hgen != e->hgen && !e->hdr_moved)) &&
             (tex_ev_drain(), e->ev_ok && (egen != e->egen || !e->hdr_moved))) {
        /* drained again: a bump logged after the first drain is no miss */
        g_tx_ix_n[TX_IX_EV_MISSED]++; /* the generations moved where the index told nothing */
        slot_wrong("texture's event index");
        fail = TX_IX_F_GENS;
    } else if (e->indexed && state_check() && !e->ev_ok)
        fail = TX_IX_F_GENS;
    /* the headers' granules moved (an event counted, or one logged): their bytes are compared, not taken as written */
    else if ((e->indexed ? e->hdr_moved : hgen != e->hgen) && !tex_ix_headers_same(e, tic_at, tsc_at))
        fail = TX_IX_F_HEADERS;
    if (fail < 0 && !e->indexed) e->egen = egen; /* the texture held after its granules moved */
    if (fail < 0 && (e->indexed ? e->hdr_moved : hgen != e->hgen)) {
        g_tx_why[TW_HDR_KEPT]++;
        e->hgen = hgen; /* read before the bytes: a later write moves it again */
        e->hdr_moved = 0;
        if (e->indexed && state_check()) tex_ix_gen_at(t, e->rt, tic_at, tsc_at, read_mark, &e->hgen, &egen);
    }
    if (fail >= 0) {
    } else if (e->hdr_epoch != now->ww_epoch &&
               !headers_unwritten(e->sl.res.tic, e->sl.res.tsc,
                                  (HdrSeen){&e->hdr_epoch, &e->wseen, &e->cgen, &e->cgen_ok}, tic_at, tsc_at,
                                  now->ww_epoch, vk_ww_now()))
        fail = TX_IX_F_HEADERS;
    else if (e->rt ? !tex_ix_target_take(t)
                   : !tex_quiet_now(t, now->ww_epoch) && (vk_tex_recheck(t) != t || !tex_quiet_now(t, now->ww_epoch))) {
        fail = TX_IX_F_TEXTURE;
        g_tx_why[TW_TEX_RECHECK]++;
    } else if (!e->rt && t->wgen != e->wgen) { /* a write into the texture itself, as the memo's events ask */
        fail = TX_IX_F_TEXTURE;
        g_tx_why[TW_TEX_WGEN]++;
    }
    if (fail == TX_IX_F_GENS && !e->indexed && g_settings.draw_timing) { /* which space and range moved */
        u32 g[6];
        tex_ix_spaces(t, e->rt, tic_at, tsc_at, g);
        for (int k = 0; k < 6; k++) g_tx_why[TW_HDR_GPU + k] += g[k] != e->sp[k];
        g_tx_why[TW_GENS_RT] += (u64)e->rt;
    }
    if (fail >= 0) {
        g_tx_ix_n[fail]++;
        e->ok = 0;
        return 0;
    }
    e->at = *now;
    e->ev_touched = g_tx_ev_touched[t_rc];
    e->tex_wgen = g_vk_tex_wgen_gen;
    g_tx_ix_n[TX_IX_EVENTS]++;
    return 1;
}
/* x from e, an entry that holds */
static void tex_ix_take(const TexIx* e, TexRes* x) {
    *x = e->sl.res;
    x->slot = SH_MAXTEX + 1 + (u32)(e - &g_tex_ix[t_rc].e[0][0]);
}
/* whether x came from an entry of tex_ix that still keeps x's texture */
static int tex_ix_gave(const TexRes* x) {
    if (x->slot <= SH_MAXTEX || x->slot > SH_MAXTEX + TEX_IX_WAYS * (1u << TEX_IX_BITS)) return 0;
    const TexIx* e = &g_tex_ix[t_rc].e[0][0] + (x->slot - SH_MAXTEX - 1);
    return e->ok && e->sl.handle == x->handle && e->sl.res.t == x->t;
}
/* handle's entry for ds that holds now, NULL for none */
static TexIx* tex_ix_find_at(const DsState* ds, u32 handle, const TexStamps* now, u32* read_mark) {
    if ((handle & 0xFFFFF) > ds->bind.tex_max || ((handle >> 20) & 0xFFF) > ds->bind.smp_max || ds->bind.smp_mode)
        return NULL;
    TexIx* set = tex_ix_set(handle);
    if (g_settings.tex_ix >= 2) tex_ev_drain();
    for (u32 w = 0; w < TEX_IX_WAYS; w++)
        if (tex_ix_is(&set[w], ds, handle)) {
            if (!tex_ix_holds_at(&set[w], ds, handle, now, read_mark)) return NULL;
            set[w].used = ++g_tex_ix[t_rc].use;
            return &set[w];
        }
    return NULL;
}
static TexIx* tex_ix_find(const DsState* ds, u32 handle, const TexStamps* now) {
    return tex_ix_find_at(ds, handle, now, NULL);
}
/* handle's texture into x: from its entry where that holds, else tex_resolve, and an entry made of it where x is a
   plain texture. x then names the entry, which keeps its view and sampler */
static void tex_ix_resolve(const DsState* ds, u32 handle, TexRes* x) {
    const TexStamps now = tex_stamps_now();
    const TexIx* had = tex_ix_find(ds, handle, &now);
    if (had) {
        tex_ix_take(had, x);
        g_stats.n.tex[VK_TEX_KEPT]++;
        if (state_check()) { /* resolved again in full: the same texture and headers */
            TexRes full;
            tex_resolve(ds, handle, &full);
            if (full.t != x->t || memcmp(full.tic, x->tic, sizeof full.tic) || memcmp(full.tsc, x->tsc, sizeof full.tsc)) {
                g_tx_why[TW_WRONG_TAKE]++;
                LOG_LIMIT(8,
                          "vulkan: draw_state_check=1: tex_ix: handle %08x gave the %s %ux%u at %llx, the full resolve "
                          "the %s %ux%u at %llx; headers %s\n",
                          handle, x->t && x->t->is_rt ? "target" : "texture", x->t ? x->t->w : 0, x->t ? x->t->h : 0,
                          (unsigned long long)(x->t ? x->t->gva : 0), full.t && full.t->is_rt ? "target" : "texture",
                          full.t ? full.t->w : 0, full.t ? full.t->h : 0, (unsigned long long)(full.t ? full.t->gva : 0),
                          memcmp(full.tic, x->tic, sizeof full.tic) || memcmp(full.tsc, x->tsc, sizeof full.tsc)
                              ? "differ"
                              : "the same");
                slot_wrong("texture by its pool index");
            }
        }
        return;
    }
    const u32 seen = vk_ww_now(); /* before the headers are read */
    tex_resolve(ds, handle, x);
    Surf* t = x->t;
    /* a target read whole is kept as the memo keeps one: the target itself at its address, defined */
    const int rt = t && t->is_rt && !x->over && vk_rt_find(t->gva) == t && vk_surf_layout(t) != VK_IMAGE_LAYOUT_UNDEFINED;
    if (!t || x->over || (t->is_rt && !rt) || t->host || ds->bind.smp_mode || (handle & 0xFFFFF) > ds->bind.tex_max ||
        ((handle >> 20) & 0xFFF) > ds->bind.smp_max || (!rt && !tex_quiet_now(t, now.ww_epoch))) {
        g_tx_ix_n[TX_IX_UNKEPT]++;
        return;
    }
    const u64 tic_at = ds->bind.tex_pool + (handle & 0xFFFFF) * 32ull,
              tsc_at = ds->bind.smp_pool + ((handle >> 20) & 0xFFF) * 32ull;
    u32 hgen = 0, egen = 0;
    tex_events_watch();
    const int egen_ok = tex_ix_gen(t, rt, tic_at, tsc_at, &hgen, &egen);
    const u32 surf_epoch = vk_surf_epoch_at(t->gva);
    /* the generations are read after the resolve: kept only where no global stamp moved from before the resolve to
       after them, so that they describe what the resolve read */
    const TexStamps after = tex_stamps_now();
    if (!egen_ok || !tex_stamps_same(&now, &after, rt)) {
        g_tx_ix_n[TX_IX_RACED]++;
        g_tx_why[TW_R_EGEN] += !egen_ok;
        g_tx_why[TW_R_OVERFLOW] += atomic_load_explicit(&g_pend_any.overflow, memory_order_relaxed) != 0;
        g_tx_why[TW_R_GW] += now.gw != after.gw;
        g_tx_why[TW_R_ADDS] += now.adds != after.adds;
        g_tx_why[TW_R_IMG] += now.img_adds != after.img_adds;
        g_tx_why[TW_R_TAKE] += !rt && now.take != after.take;
        g_tx_why[TW_R_PRESENT] += now.present != after.present;
        g_tx_why[TW_R_SURF] += now.surf_epoch != after.surf_epoch;
        g_tx_why[TW_R_WW] += now.ww_epoch != after.ww_epoch;
        g_tx_why[TW_R_MAP] += now.map != after.map;
        return;
    }
    TexIx* set = tex_ix_set(handle);
    TexIx* e = &set[0];
    for (u32 w = 0; w < TEX_IX_WAYS; w++) {
        if (set[w].sl.handle == handle && set[w].sl.ds == ds && set[w].sl.tex_pool == ds->bind.tex_pool &&
            set[w].sl.smp_pool == ds->bind.smp_pool) {
            e = &set[w];
            break;
        }
        if (!set[w].ok || (i32)(set[w].used - e->used) < 0) e = &set[w];
    }
    /* the same texture and headers as before: the view and sampler it bound stay (they are made of those alone) */
    const int same = e->sl.handle == handle && e->sl.res.t == t && !memcmp(e->sl.res.tic, x->tic, sizeof x->tic) &&
                     !memcmp(e->sl.res.tsc, x->tsc, sizeof x->tsc);
    const __typeof__(e->sl.view) view = e->sl.view;
    const __typeof__(e->sl.smp) smp = e->sl.smp;
    const u32 serial = e->serial + 1; /* the index's nodes of its last make no longer name it */
    if (e->ok && e->indexed) g_tx_ev_touched[t_rc]++;
    *e = (TexIx){.sl = {.ds = ds, .tex_pool = ds->bind.tex_pool, .smp_pool = ds->bind.smp_pool,
                        .handle = handle, .res = *x},
                 .at = now,
                 .t_gva = t->gva,
                 .tex_max = ds->bind.tex_max,
                 .smp_max = ds->bind.smp_max,
                 .surf_epoch = surf_epoch,
                 .hgen = hgen,
                 .egen = egen,
                 .wgen = t->wgen,
                 .hdr_epoch = now.ww_epoch,
                 .wseen = seen,
                 .ok = 1,
                 .rt = (u8)rt,
                 .serial = serial,
                 .ev_touched = g_tx_ev_touched[t_rc],
                 .tex_wgen = g_vk_tex_wgen_gen,
                 .used = ++g_tex_ix[t_rc].use};
    if (g_settings.tex_ix >= 2) {
        e->indexed = (u8)tex_ev_index(e, (u32)(e - &g_tex_ix[t_rc].e[0][0]), tic_at, tsc_at, t, rt);
        e->ev_ok = e->indexed;
        if (!e->indexed) g_tx_ix_n[TX_IX_UNINDEXED]++;
    }
    if (same) {
        e->sl.view = view;
        e->sl.smp = smp;
    }
    e->sl.res.slot = 0;
    x->slot = SH_MAXTEX + 1 + (u32)(e - &g_tex_ix[t_rc].e[0][0]);
    g_tx_ix_n[TX_IX_MADE]++;
    if (g_settings.draw_timing) tex_ix_spaces(t, rt, tic_at, tsc_at, e->sp);
    g_tx_why[rt ? TW_MADE_RT : t->wgen ? TW_MADE_WRITTEN : TW_MADE_PLAIN]++;
}
/* slot i's texture of handle into x: its slot where that holds, else tex_resolve */
static void tex_slot_resolve(const DsState* ds, int i, u32 handle, TexRes* x) {
    if (tex_ix_on()) {
        tex_ix_resolve(ds, handle, x);
        return;
    }
    __typeof__(g_tex_slots[0][0])* e = &g_tex_slots[t_rc][i];
    const DsBindings* b = &ds->bind;
    if (e->handle == handle && e->ds == ds && e->tex_pool == b->tex_pool &&
        e->smp_pool == b->smp_pool && (handle & 0xFFFFF) <= b->tex_max && ((handle >> 20) & 0xFFF) <= b->smp_max &&
        tex_slot_holds(ds, handle, &e->res)) {
        *x = e->res;
        x->slot = (u32)i + 1;
        g_slot_n[SLOT_TX_KEPT]++;
        g_stats.n.tex[VK_TEX_KEPT]++;
        if (g_settings.draw_state_check) { /* resolved again in full: the same texture and headers */
            TexRes full;
            tex_resolve(ds, handle, &full);
            if (full.t != x->t || memcmp(full.tic, x->tic, sizeof full.tic) || memcmp(full.tsc, x->tsc, sizeof full.tsc))
                slot_wrong("texture slot");
        }
        return;
    }
    tex_resolve(ds, handle, x);
    g_slot_n[SLOT_TX_RESOLVED]++;
    x->slot = (u32)i + 1;
    /* the same texture and headers as before: the view and sampler it bound stay (they are made of those alone) */
    const int same = e->res.t == x->t && !memcmp(e->res.tic, x->tic, sizeof x->tic) &&
                     !memcmp(e->res.tsc, x->tsc, sizeof x->tsc);
    const __typeof__(e->view) view = e->view;
    const __typeof__(e->smp) smp = e->smp;
    *e = (__typeof__(*e)){.ds = ds, .tex_pool = b->tex_pool, .smp_pool = b->smp_pool,
                          .handle = handle, .res = *x};
    if (same) {
        e->view = view;
        e->smp = smp;
    }
}
/* draw_slots=3 (docs/dev/draw-path-rewrite.md, step 5): the fragment keys by (program, its inputs, its slots' handles),
   so that a key the renderer made before comes from the table and not from a resolve. An entry holds the key and each
   slot's texture. It holds for a draw while each slot's texture holds by its events (tex_slot_holds): no header is
   read and no texture is looked up. Only keys whose slots are all plain textures, of a program with no images */
#define FS_TABLE_BITS 11
#define FS_TABLE_WAYS 4
typedef struct {
    const DsState* ds;
    const VkSh* s0;
    u64 tex_pool, smp_pool;
    u32 tex_max, smp_max, smp_mode, tex_bank, last_out, rt_int, rt_sint, used;
    int nt;
    /* tex_ix: the global stamps when each slot's entry last held for the key, at_ok. While none moved, the slots hold
       as they did, with no check of each (a target's take is still asked) */
    int at_ok;
    u8 has_rt, all_indexed;
    u64 ev_touched, tex_wgen;
    TexStamps at;
    u32 handles[SH_MAXTEX];
    u32 res_serial[SH_MAXTEX];
    TexRes res[SH_MAXTEX];
    FsKey fk;
} FsEntry;
static struct {
    FsEntry e[1u << FS_TABLE_BITS][FS_TABLE_WAYS];
    u32 use;
} g_fs_table[RC_SLOTS];
static u32 fs_table_set(const VkSh* s0, const u32* handles, int nt) {
    u64 h = (u64)(uintptr_t)s0 * VK_FIB_MULT;
    for (int i = 0; i < nt; i++) h = (h ^ handles[i]) * VK_FIB_MULT;
    return (u32)(h >> (64 - FS_TABLE_BITS));
}
static int fs_entry_is(const FsEntry* e, const DsState* ds, const VkSh* s0, const u32* handles, int nt, u32 last_out,
                       u32 rt_int, u32 rt_sint) {
    const DsBindings* b = &ds->bind;
    return e->s0 == s0 && e->nt == nt && e->ds == ds && e->tex_pool == b->tex_pool &&
           e->smp_pool == b->smp_pool && e->tex_max == b->tex_max && e->smp_max == b->smp_max &&
           e->smp_mode == b->smp_mode && e->tex_bank == b->tex_bank && e->last_out == last_out &&
           e->rt_int == rt_int && e->rt_sint == rt_sint && !memcmp(e->handles, handles, (size_t)nt * sizeof *handles);
}
/* the table's entry for the draw that holds, NULL for none */
/* With tex_ix, each slot holds while its handle's entry holds the entry's texture and headers, and got takes the
   entry's (which keeps the view and sampler) */
static FsEntry* fs_table_find(const DsState* ds, const VkSh* s0, const u32* handles, int nt, u32 last_out, u32 rt_int,
                              u32 rt_sint, TexRes* got, const TexStamps* now_in) {
    FsEntry* set = g_fs_table[t_rc].e[fs_table_set(s0, handles, nt)];
    const int ix = tex_ix_on();
    const TexStamps now = now_in ? *now_in : ix ? tex_stamps_now() : (TexStamps){0};
    for (u32 w = 0; w < FS_TABLE_WAYS; w++) {
        FsEntry* e = &set[w];
        if (!fs_entry_is(e, ds, s0, handles, nt, last_out, rt_int, rt_sint)) continue;
        if (ix && e->at_ok) {
            int fast = tex_stamps_same(&e->at, &now, 0);
            if (!fast && e->all_indexed && g_settings.tex_ix >= 2 && !state_check()) {
                tex_ev_drain();
                if (e->ev_touched == g_tx_ev_touched[t_rc] && e->tex_wgen == g_vk_tex_wgen_gen &&
                    !atomic_load_explicit(&g_pend_any.overflow, memory_order_relaxed) &&
                    e->at.surf_epoch == now.surf_epoch && e->at.ww_epoch == now.ww_epoch &&
                    e->at.present == now.present && e->at.map == now.map && e->at.take == now.take)
                    fast = 2;
            }
            if (fast) { /* the surface table's epoch is one: the Surfs live */
                int held = 1;
                if (e->has_rt) {
                    for (int i = 0; i < nt && held; i++)
                        if (e->res[i].t && e->res[i].t->is_rt) held = tex_ix_target_take(e->res[i].t);
                }
                if (held) {
                    if (fast == 2) e->at = now;
                    memcpy(got, e->res, (size_t)nt * sizeof *got);
                    g_tx_ix_n[TX_IX_TABLE]++;
                    e->used = ++g_fs_table[t_rc].use;
                    return e;
                }
            }
        }
        if (ix && g_settings.tex_ix >= 2) tex_ev_drain();
        u8 has_rt = 0, all_indexed = (u8)(ix && g_settings.tex_ix >= 2);
        int res_changed = 0;
        u32 read_mark = 0;
        for (int i = 0; i < nt; i++) {
            TexIx* x = NULL;
            int direct_cand = 0;
            if (ix) {
                const u32 h = handles[i], sl = e->res[i].slot;
                if (!ds->bind.smp_mode && (h & 0xFFFFF) <= ds->bind.tex_max && ((h >> 20) & 0xFFF) <= ds->bind.smp_max) {
                    if (sl > SH_MAXTEX && sl <= SH_MAXTEX + TEX_IX_WAYS * (1u << TEX_IX_BITS)) {
                        TexIx* const cand = &g_tex_ix[t_rc].e[0][0] + (sl - SH_MAXTEX - 1);
                        if (tex_ix_is(cand, ds, h)) {
                            if (tex_ix_holds_at(cand, ds, h, &now, &read_mark)) {
                                cand->used = ++g_tex_ix[t_rc].use;
                                x = cand;
                                direct_cand = 1;
                            } else {
                                g_slot_n[SLOT_FK_STALE]++;
                                return NULL;
                            }
                        }
                    }
                    if (!x) x = tex_ix_find_at(ds, h, &now, &read_mark);
                }
            }
            const int serial_ok = direct_cand && e->res_serial[i] && x->serial == e->res_serial[i];
            const int holds = !ix        ? tex_slot_holds(ds, handles[i], &e->res[i])
                              : serial_ok ? 1
                              : x && x->sl.res.t == e->res[i].t &&
                                    !memcmp(x->sl.res.tic, e->res[i].tic, sizeof x->sl.res.tic) &&
                                    !memcmp(x->sl.res.tsc, e->res[i].tsc, sizeof x->sl.res.tsc);
            if (!holds) {
                g_slot_n[SLOT_FK_STALE]++;
                return NULL;
            }
            if (direct_cand) {
                got[i] = e->res[i];
                if (!serial_ok) e->res_serial[i] = x->serial;
            } else if (x) {
                tex_ix_take(x, &got[i]);
                e->res_serial[i] = x->serial;
                res_changed = 1;
            } else {
                got[i] = e->res[i];
                got[i].slot = 0; /* the table's: its views from the memo */
                e->res_serial[i] = 0;
                res_changed = 1;
            }
            if (all_indexed && (!x || !x->indexed || !x->ev_ok || x->hdr_moved)) all_indexed = 0;
            if (got[i].t && got[i].t->is_rt) has_rt = 1;
        }
        if (ix) { /* each slot held by its entry now: kept with the stamps */
            if (res_changed) memcpy(e->res, got, (size_t)nt * sizeof *got);
            e->at = now;
            e->at_ok = 1;
            e->has_rt = has_rt;
            e->all_indexed = all_indexed;
            e->ev_touched = g_tx_ev_touched[t_rc];
            e->tex_wgen = g_vk_tex_wgen_gen;
        }
        e->used = ++g_fs_table[t_rc].use;
        return e;
    }
    return NULL;
}
static void fs_table_put(const DsState* ds, const VkSh* s0, const u32* handles, const TexRes* res, int nt, u32 last_out,
                         u32 rt_int, u32 rt_sint, const FsKey* fk) {
    for (int i = 0; i < nt; i++) { /* only plain textures, which tex_slot_holds can tell of: not over a target */
        const Surf* t = res[i].t;
        if (t && tex_ix_gave(&res[i])) continue;
        if (!t || !res[i].memo || res[i].over || t->is_rt || t->host) return;
        const TexMemo* m = &g_tex_memo[t_rc].set[(res[i].memo - 1) / TEX_MEMO_WAYS][(res[i].memo - 1) % TEX_MEMO_WAYS];
        if (m->t != t || m->rt || m->over || m->copy) return;
    }
    FsEntry* set = g_fs_table[t_rc].e[fs_table_set(s0, handles, nt)];
    FsEntry* e = &set[0];
    for (u32 w = 0; w < FS_TABLE_WAYS; w++) {
        if (fs_entry_is(&set[w], ds, s0, handles, nt, last_out, rt_int, rt_sint)) {
            e = &set[w];
            break;
        }
        if ((i32)(set[w].used - e->used) < 0) e = &set[w];
    }
    /* the same key resolved the same again (draw_state_check makes each key in full): its stamps stay, so that the
       check also covers the keys taken by them */
    int same = fs_entry_is(e, ds, s0, handles, nt, last_out, rt_int, rt_sint) && e->at_ok;
    for (int i = 0; i < nt && same; i++)
        same = e->res[i].t == res[i].t && !memcmp(e->res[i].tic, res[i].tic, sizeof res[i].tic) &&
               !memcmp(e->res[i].tsc, res[i].tsc, sizeof res[i].tsc);
    const TexStamps at = e->at;
    const DsBindings* b = &ds->bind;
    e->ds = ds;
    e->s0 = s0;
    e->tex_pool = b->tex_pool;
    e->smp_pool = b->smp_pool;
    e->tex_max = b->tex_max;
    e->smp_max = b->smp_max;
    e->smp_mode = b->smp_mode;
    e->tex_bank = b->tex_bank;
    e->last_out = last_out;
    e->rt_int = rt_int;
    e->rt_sint = rt_sint;
    e->used = ++g_fs_table[t_rc].use;
    e->nt = nt;
    e->fk = *fk;
    e->at_ok = same;
    e->at = at;
    if (!same) e->all_indexed = 0;
    u8 has_rt = 0;
    for (int i = 0; i < nt; i++)
        if (res[i].t && res[i].t->is_rt) {
            has_rt = 1;
            break;
        }
    e->has_rt = has_rt;
    memcpy(e->handles, handles, (size_t)nt * sizeof *handles);
    memcpy(e->res, res, (size_t)nt * sizeof *res);
    for (int i = 0; i < nt; i++) {
        const u32 sl = res[i].slot;
        e->res_serial[i] = sl > SH_MAXTEX && sl <= SH_MAXTEX + TEX_IX_WAYS * (1u << TEX_IX_BITS) && tex_ix_gave(&res[i])
                               ? (&g_tex_ix[t_rc].e[0][0] + (sl - SH_MAXTEX - 1))->serial
                               : 0;
    }
}
/* draw_state_check=1: the key from the table against the one made in full */
static void fs_table_check(const FsEntry* e, const TexRes* res, int nt, const FsKey* fk) {
    int same = e->fk.tm == fk->tm && e->fk.ts == fk->ts && e->fk.dm == fk->dm && e->fk.rect == fk->rect &&
               e->fk.rm == fk->rm && e->fk.rs == fk->rs && e->fk.df == fk->df && e->fk.unfed == fk->unfed &&
               e->fk.minmax == fk->minmax && e->fk.queried == fk->queried && !memcmp(e->fk.query, fk->query, sizeof fk->query);
    for (int i = 0; i < nt && same; i++)
        same = e->res[i].t == res[i].t && !memcmp(e->res[i].tic, res[i].tic, sizeof res[i].tic) &&
               !memcmp(e->res[i].tsc, res[i].tsc, sizeof res[i].tsc);
    if (!same) {
        g_tx_why[TW_WRONG_TABLE]++;
        slot_wrong("fragment key from the table");
    }
}
/* the key of the draw, which the next draw keeps while nothing moved (FsLast): what it was made of, and the counts read
   before its textures were */
static void fs_last_store(const DsState* ds, const VkSh* s0, int nt, u32 last_out, u32 rt_int, u32 rt_sint,
                          const u32* handles, const TexRes* res, const FsKey* fk, u64 gw, u64 adds, u64 img_adds,
                          u64 take, u32 surf_epoch, u32 ww_epoch) {
    const DsBindings* b = &ds->bind;
    g_fs_last[t_rc].ds = ds;
    g_fs_last[t_rc].s0 = s0;
    g_fs_last[t_rc].nt = nt;
    g_fs_last[t_rc].last_out = last_out;
    g_fs_last[t_rc].rt_int = rt_int;
    g_fs_last[t_rc].rt_sint = rt_sint;
    g_fs_last[t_rc].tex_pool = b->tex_pool;
    g_fs_last[t_rc].smp_pool = b->smp_pool;
    g_fs_last[t_rc].tex_max = b->tex_max;
    g_fs_last[t_rc].smp_max = b->smp_max;
    g_fs_last[t_rc].smp_mode = b->smp_mode;
    g_fs_last[t_rc].tex_bank = b->tex_bank;
    g_fs_last[t_rc].gw = gw;
    g_fs_last[t_rc].adds = adds;
    g_fs_last[t_rc].img_adds = img_adds;
    g_fs_last[t_rc].take = take;
    g_fs_last[t_rc].surf_epoch = surf_epoch;
    g_fs_last[t_rc].ww_epoch = ww_epoch;
    g_fs_last[t_rc].present = g_vk_present;
    memcpy(g_fs_last[t_rc].handles, handles, (size_t)nt * sizeof *handles);
    memcpy(g_fs_last[t_rc].res, res, (size_t)nt * sizeof *res);
    g_fs_last[t_rc].fk = *fk;
    g_fs_last[t_rc].valid = 1;
}
/* resolves the textures of s0, the fragment program, into res (SH_MAXTEX entries, for stage_set), and fills fk with
   the variant they and the targets (rt_int, rt_sint) key. last_out: the generic outputs the stage before rasterization
   writes. rt, zt, n: the draw's targets */
static void fs_key_handles(const DsState* ds, const VkSh* s0, const u32* handles, TexRes* res, u32 last_out,
                           u32 rt_int, u32 rt_sint, Surf** rt, Surf* zt, u32 n, FsKey* fk) {
    u32 nd = 0;
    *fk = (FsKey){.rm = rt_int, .rs = rt_sint, .unfed = s0->si.in_mask & ~last_out};
    int nt = s0->si.ntex > SH_MAXTEX ? SH_MAXTEX : s0->si.ntex;
    const DsBindings* b = &ds->bind;
    /* the results added count the writes in place too, as the memo's do */
    const u64 gw = gpu_mem_generation(),
              adds = atomic_load_explicit(&g_pend_any.adds, memory_order_acquire) +
                     (vk_uma_fast() ? vk_uma_writes() : 0),
              img_adds = vk_gfx_image_adds(), take = vk_rt_take_gen();
    const u32 surf_epoch = atomic_load_explicit(&g_vk_surf_epoch, memory_order_relaxed), ww_epoch = vk_ww_epoch();
    const int why = !g_fs_last[t_rc].valid ? VK_FS_NONE
                    : g_fs_last[t_rc].ds != ds || g_fs_last[t_rc].s0 != s0 || g_fs_last[t_rc].nt != nt ||
                            g_fs_last[t_rc].last_out != last_out || g_fs_last[t_rc].rt_int != rt_int || g_fs_last[t_rc].rt_sint != rt_sint
                        ? VK_FS_PROGRAM
                    : g_fs_last[t_rc].tex_pool != b->tex_pool || g_fs_last[t_rc].smp_pool != b->smp_pool ||
                            g_fs_last[t_rc].tex_max != b->tex_max || g_fs_last[t_rc].smp_max != b->smp_max ||
                            g_fs_last[t_rc].smp_mode != b->smp_mode || g_fs_last[t_rc].tex_bank != b->tex_bank
                        ? VK_FS_POOLS
                    : g_fs_last[t_rc].gw != gw && !uploads_only_since(g_fs_last[t_rc].gw, b, handles, nt) ? VK_FS_GPU
                    : g_fs_last[t_rc].adds != adds                                           ? VK_FS_RESULTS
                    : g_fs_last[t_rc].img_adds != img_adds                                   ? VK_FS_IMAGES
                    : g_fs_last[t_rc].take != take                                           ? VK_FS_TAKE
                    : g_fs_last[t_rc].surf_epoch != surf_epoch                               ? VK_FS_SURFACES
                    : g_fs_last[t_rc].ww_epoch != ww_epoch                                   ? VK_FS_EPOCH
                    : g_fs_last[t_rc].present != g_vk_present                                ? VK_FS_PRESENT
                    : memcmp(g_fs_last[t_rc].handles, handles, (size_t)nt * sizeof *handles) ? VK_FS_HANDLES
                    : !fs_last_holds(g_fs_last[t_rc].res, g_fs_last[t_rc].over, nt, ww_epoch)      ? VK_FS_QUIET
                                                                                       : VK_FS_KEPT;
    g_stats.n.fs[why]++;
    const int check = why == VK_FS_KEPT && state_check();
    FsLast kept;
    if (check) kept = g_fs_last[t_rc];
    if (why == VK_FS_KEPT && !check) {
        memcpy(res, g_fs_last[t_rc].res, (size_t)nt * sizeof *res);
        fs_last_notes(nt);
        *fk = g_fs_last[t_rc].fk;
        return;
    }
    /* draw_slots=3: a key made before for this program and these handles, from the table */
    const int table = g_settings.draw_slots >= 3 && !s0->si.nimg;
    const int chk = state_check();
    const u64 stale0 = g_slot_n[SLOT_FK_STALE], tf0 = table ? ph_now() : 0;
    TexRes got_chk[SH_MAXTEX];
    const FsEntry* had = NULL;
    if (table) {
        const TexStamps fs_tnow = {.gw = gw,
                                   .adds = adds,
                                   .img_adds = img_adds,
                                   .take = take,
                                   .present = g_vk_present,
                                   .surf_epoch = surf_epoch,
                                   .ww_epoch = ww_epoch,
                                   .map = gpu_map_gen_fast()};
        had = fs_table_find(ds, s0, handles, nt, last_out, rt_int, rt_sint, chk ? got_chk : res, &fs_tnow);
    }
    const u64 tf1 = tf0 ? ph_now() : 0;
    if (tf0) {
        const int end = had ? 0 : g_slot_n[SLOT_FK_STALE] != stale0 ? 1 : 2;
        g_ph.fkt[end] += tf1 - tf0;
        g_ph.fkn[end]++;
    }
    if (had && !chk) {
        *fk = had->fk;
        g_stats.n.tex[VK_TEX_KEPT] += (u64)nt;
        g_slot_n[SLOT_FK_TABLE]++;
        /* the next draw keeps it while nothing moved: its slots are plain textures, over no target */
        memset(g_fs_last[t_rc].over, 0, (size_t)nt * sizeof g_fs_last[t_rc].over[0]);
        fs_last_store(ds, s0, nt, last_out, rt_int, rt_sint, handles, res, fk, gw, adds, img_adds, take, surf_epoch,
                      ww_epoch);
        return;
    }
    if (table) g_slot_n[SLOT_FK_MADE]++;
    for (int i = 0; i < nt; i++) {
        if (g_settings.draw_slots >= 3) /* the slot's, where it holds */
            tex_slot_resolve(ds, i, handles[i], &res[i]);
        else
            tex_resolve(ds, handles[i], &res[i]);
        fs_slot_bits(s0, i, &res[i], fk, &nd);
    }
    fk->rm &= s0->si.sph[18] ? 0xFF : 0;
    fk->rs &= fk->rm;
    u32 signed_images;
    fk->rm |= image_variant(ds, 4, s0, &signed_images) << 8;
    fk->rs |= signed_images << 8;
    if (check) fs_key_check(&kept, res, nt, fk);
    if (had) fs_table_check(had, res, nt, fk);
    if (table) fs_table_put(ds, s0, handles, res, nt, last_out, rt_int, rt_sint, fk);
    if (tf1) { /* the key made in full after the lookup, its put included */
        g_ph.fkt[3] += ph_now() - tf1;
        g_ph.fkn[3]++;
    }
    g_fs_last[t_rc].valid = 0; /* all a reader asks before the rest, which the next key kept writes whole */
    /* image_variant reads the image bindings, which the key doesn't hold: a program with images is keyed each draw */
    if (s0->si.nimg || !fs_last_keepable(res, nt, g_fs_last[t_rc].over)) {
        g_stats.n.fs[s0->si.nimg ? VK_FS_UNKEPT_IMAGES : VK_FS_UNKEPT_TEXTURES]++;
        return;
    }
    fs_last_store(ds, s0, nt, last_out, rt_int, rt_sint, handles, res, fk, gw, adds, img_adds, take, surf_epoch,
                  ww_epoch);
}
static void fs_key(const DsState* ds, const VkSh* s0, TexRes* res, u32 last_out, u32 rt_int, u32 rt_sint, Surf** rt,
                   Surf* zt, u32 n, FsKey* fk) {
    const int nt = s0->si.ntex > SH_MAXTEX ? SH_MAXTEX : s0->si.ntex;
    u32 handles[SH_MAXTEX];
    tex_handles(ds, 4, ds->bind.tex_bank, &s0->si, nt, handles);
    fs_key_handles(ds, s0, handles, res, last_out, rt_int, rt_sint, rt, zt, n, fk);
}
/* the fragment shader at addr in the variant fk names, s0 when it names none */
static VkSh* fs_variant(const DsState* ds, u64 addr, VkSh* s0, const FsKey* fk) {
    if (!fk->tm && !fk->rm && !fk->rs && !fk->dm && !fk->unfed && !fk->rect && !fk->queried && !fk->advanced_blend &&
        !fk->advanced_mask && !fk->config && !fk->minmax && !fk->predraw && !fk->early)
        return s0;
    return vk_shader_get_ex(ds, addr, 0, ST_FS, fk->tm, fk->ts, fk->rm, fk->rs, fk->prim, fk->dm, fk->df, fk->unfed,
                            fk->rect, NULL, fk->queried ? fk->query : NULL, fk->advanced_blend, fk->advanced_mask,
                            fk->rm >> 8, fk->rs >> 8, fk->config, fk->minmax, fk->predraw, (int)fk->early);
}
/* whether slots a and b read their handles from the same words (tex_handle) */
static int tex_same_handle(const ShTex* a, const ShTex* b) {
    return a->cbuf_off == b->cbuf_off && a->bindless == b->bindless && a->bl_cbuf == b->bl_cbuf && a->bl2 == b->bl2 &&
           a->bl2_cbuf == b->bl2_cbuf && a->bl2_off == b->bl2_off && a->stride == b->stride &&
           (a->flags & (SNX_TEX_INDEXED | SNX_TEX_MEMORY)) == (b->flags & (SNX_TEX_INDEXED | SNX_TEX_MEMORY));
}
/* the resolutions of s's texture slots, from res0, which fs_key filled for s0's: res0 itself when s numbers its slots
   as s0 does, else out, each slot taking the resolution of the slot of s0 that reads its handle, or its own. A variant
   may number them otherwise: a texture only a TXQ names takes the dimension of its header there, and its slot is then
   the one that samples the texture as that dimension, which moves the slots after it down by one */
static TexRes* fs_slot_res(const DsState* ds, const VkSh* s0, TexRes* res0, const VkSh* s, TexRes* out) {
    int n0 = s0->si.ntex > SH_MAXTEX ? SH_MAXTEX : s0->si.ntex, n = s->si.ntex > SH_MAXTEX ? SH_MAXTEX : s->si.ntex;
    int same = n == n0;
    for (int i = 0; same && i < n; i++) same = tex_same_handle(&s->si.tex[i], &s0->si.tex[i]);
    if (same) return res0;
    for (int i = 0; i < n; i++) {
        const ShTex* st = &s->si.tex[i];
        int j = 0;
        while (j < n0 && !tex_same_handle(st, &s0->si.tex[j])) j++;
        if (j < n0)
            out[i] = res0[j];
        else
            tex_resolve(ds, tex_handle(ds, 4, ds->bind.tex_bank, &s->si, i), &out[i]);
    }
    return out;
}

VkImageViewType vk_tex_view_type(const ShTex* st) {
    return st->type == 2   ? VK_IMAGE_VIEW_TYPE_3D
           : st->type == 3 ? (st->array ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE)
           : st->array     ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                           : VK_IMAGE_VIEW_TYPE_2D;
}

/* The TIC selects an sRGB-capable format; the TSC controls whether sampling unpacks it to linear. */
static int tex_srgb(const u32* tic, const u32* tsc) { return ((tic[4] >> 22) & 1) && ((tsc[0] >> 13) & 1); }

/* the component mapping of t's view for the header tic */
static VkComponentMapping tex_map(const Surf* t, const u32* tic) {
    static const VkComponentSwizzle sw[8] = {
        VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R,   VK_COMPONENT_SWIZZLE_G,
        VK_COMPONENT_SWIZZLE_B,    VK_COMPONENT_SWIZZLE_A,    VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE};
    VkComponentSwizzle m[4] = {sw[(tic[0] >> 19) & 7], sw[(tic[0] >> 22) & 7], sw[(tic[0] >> 25) & 7],
                               sw[(tic[0] >> 28) & 7]};
    /* the header's swizzle is in memory component order: B, G, R, A targets swap R and B */
    if (t->f.bgra)
        for (int k = 0; k < 4; k++)
            m[k] = m[k] == VK_COMPONENT_SWIZZLE_R   ? VK_COMPONENT_SWIZZLE_B
                   : m[k] == VK_COMPONENT_SWIZZLE_B ? VK_COMPONENT_SWIZZLE_R
                                                    : m[k];
    const u32 bcn = t->f.conv == VKC_ASTC ? vk_astc_bcn(t->f.vk) : 0; /* 4 BC4, 5 BC5: held for luminance */
    if (t->f.depth && t->f.stencil && vk_tic_reads_stencil(tic)) { /* the stencil view's R where the header names
                                                                        the stencil, its constants, nought for depth */
        u32 sc = vk_tic_stencil_component(tic[0] & 0x7F);
        for (int k = 0; k < 4; k++) {
            u32 c = (tic[0] >> (19 + 3 * k)) & 7;
            m[k] = c == sc ? VK_COMPONENT_SWIZZLE_R : c >= 6 ? VK_COMPONENT_SWIZZLE_ONE : VK_COMPONENT_SWIZZLE_ZERO;
        }
    } else if (t->f.depth) { /* depth in r, g and b, alpha 1 */
        m[0] = m[1] = m[2] = VK_COMPONENT_SWIZZLE_R;
        m[3] = VK_COMPONENT_SWIZZLE_ONE;
    } else if (t->f.conv == VKC_ASTC && bcn >= 4) {
        /* ASTC held as BC4 (luminance) or BC5 (luminance and alpha, texture.c): the texels R, G and B the game's
           blocks decode to are the image's R, and alpha its G, or 1 */
        for (int k = 0; k < 4; k++)
            m[k] = m[k] == VK_COMPONENT_SWIZZLE_A
                       ? (bcn == 5 ? VK_COMPONENT_SWIZZLE_G : VK_COMPONENT_SWIZZLE_ONE)
                   : m[k] == VK_COMPONENT_SWIZZLE_G || m[k] == VK_COMPONENT_SWIZZLE_B ? VK_COMPONENT_SWIZZLE_R
                                                                                      : m[k];
    }
    return t->fkey & (1u << 30) ? (VkComponentMapping){VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ZERO,
                                                       VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE}
                                : (VkComponentMapping){m[0], m[1], m[2], m[3]};
}

VkImageView vk_tex_bind_view(Surf* t, VkImageViewType want, const u32* tic, const u32* tsc, int num) {
    int stencil = t && t->f.stencil && vk_tic_reads_stencil(tic);
    if (!t || (stencil ? 1 : t->f.is_int ? (t->f.sint ? 2 : 1) : 0) != num) return VK_NULL_HANDLE;
    VkComponentMapping map = tex_map(t, tic);
    return vk_tex_view(t, want, tex_srgb(tic, tsc), &map, stencil);
}

/* each component of map is its own: what a min/max sampler reads where the device takes no other swizzle */
static int tex_map_identity(VkComponentMapping map) {
    return (map.r == VK_COMPONENT_SWIZZLE_IDENTITY || map.r == VK_COMPONENT_SWIZZLE_R) &&
           (map.g == VK_COMPONENT_SWIZZLE_IDENTITY || map.g == VK_COMPONENT_SWIZZLE_G) &&
           (map.b == VK_COMPONENT_SWIZZLE_IDENTITY || map.b == VK_COMPONENT_SWIZZLE_B) &&
           (map.a == VK_COMPONENT_SWIZZLE_IDENTITY || map.a == VK_COMPONENT_SWIZZLE_A);
}

/* Why a min/max reduction can't go to the device's sampler for t's view of the header tic, with the sampler tsc: 0
   when it can, 1 when the device has no min/max filter, 2 when the view's format (*f) has none on it, 3 when it takes
   no swizzle with it (filterMinmaxImageComponentMapping) and the view has one: Vulkan needs r to be the identity, and
   the other components are poison, which a shader that reads them (a depth view's g, b and a) would get */
static int minmax_unsampled(const Surf* t, const u32* tic, const u32* tsc, VkFormat* f) {
    *f = vk_tex_view_format(t, tex_srgb(tic, tsc));
    return !g_vk.feat12.samplerFilterMinmax                                 ? 1
           : !vk_format_minmax_filter(*f)                                   ? 2
           : !g_vk.has_minmax_swizzle && !tex_map_identity(tex_map(t, tic)) ? 3
                                                                            : 0;
}
/* The line for a sampler asking for which (the least or the greatest) of its texels that the device's sampler can't
   take (why: minmax_unsampled's, of format f) and that averages them: also why the program doesn't take them itself
   (not: what it can't take them of; stage: its stage), when that is so */
static void minmax_averaged(int why, VkFormat f, const char* which, const char* not, const char* stage) {
    char in_program[160] = "";
    if (not)
        snprintf(in_program, sizeof in_program,
                 " (a %s program takes them itself from a 2D texture's base level filtered linearly, not of %s)", stage,
                 not);
    if (why == 1)
        LOG_LIMIT(1,
                  "vulkan: the device has no min/max filter: a sampler asking for the %s of its texels averages "
                  "them%s\n",
                  which, in_program);
    else if (why == 2)
        LOG_LIMIT(1,
                  "vulkan: VkFormat %d has no min/max filter on this device: a sampler asking for the %s of its "
                  "texels averages them%s\n",
                  (int)f, which, in_program);
    else
        LOG_LIMIT(1,
                  "vulkan: the device's min/max filter takes no swizzle: a sampler asking for the %s of the "
                  "texels of a swizzled view averages them%s\n",
                  which, in_program);
}
/* The min/max reduction a sample through the sampler tsc (decoded: sf) of a texture of levels levels viewed as want
   takes in a program of stage (ST_FS or ST_CS) instead of the device's sampler, which can't (why: minmax_unsampled's,
   format f): 1 the least, 2 the greatest (shader_minmax_sample). The program takes the 2x2 texels of the base level's
   bilinear footprint: for a 2D view or an array of them, of one level or sampled without a mip filter under a
   minimum LOD of a half (vk_sampler's base level), filtered linearly both ways and without anisotropy. Otherwise 0:
   the sampler averages, and the log says why */
static int minmax_program(const TscFields* sf, u32 levels, VkImageViewType want, int why, VkFormat f, int stage) {
    const char* not= want != VK_IMAGE_VIEW_TYPE_2D && want != VK_IMAGE_VIEW_TYPE_2D_ARRAY ? "a cube or a 3D texture"
                     : sf->mag != 2 || sf->min != 2                       ? "a filter linear one way only"
                     : sf->anisotropy                                     ? "anisotropic filtering"
                     : levels > 1 && (sf->mip != 1 || sf->min_lod >= 128) ? "a texture of several levels"
                                                                          : NULL;
    if (!not) return (int)sf->reduction;
    minmax_averaged(why, f, sf->reduction == 1 ? "least" : "greatest", not, stage == ST_CS ? "compute" : "fragment");
    return 0;
}
/* whether a sample through the sampler tsc (decoded into sf) asks for a min/max reduction that changes what it reads:
   filtered linearly some way, no compare, of a float texture (num 0) */
static int minmax_asked(const u32* tsc, int num, TscFields* sf) {
    tsc_decode(tsc, sf);
    return (sf->reduction == 1 || sf->reduction == 2) && !num && !sf->compare &&
           (sf->mag == 2 || sf->min == 2 || sf->mip == 3);
}
/* A fragment program's: the reduction the sampler tsc asks of the texture t (header tic, viewed as want, of number
   type num) that the program takes itself (minmax_program), 0 when it asks for none, the device's sampler takes it,
   or no texture is bound */
int vk_tex_minmax_in_program(const u32* tsc, const u32* tic, const Surf* t, VkImageViewType want, int num) {
    TscFields sf;
    VkFormat f;
    int why;
    if (!t || !minmax_asked(tsc, num, &sf) || !(why = minmax_unsampled(t, tic, tsc, &f))) return 0;
    return minmax_program(&sf, t->levels, want, why, f, ST_FS);
}
/* A compute program's, by the header tic alone (compute keys a program before its textures are resolved): the
   levels and format of the view the header makes, and the device's filter. A view's swizzle is the bind's to find
   (vk_tex_bind_sampler, which then averages, as without this) */
int vk_tex_minmax_in_program_tic(const u32* tsc, const u32* tic, VkImageViewType want, int num) {
    TscFields sf;
    TicFields tf;
    if (!minmax_asked(tsc, num, &sf)) return 0;
    tic_decode(tic, &tf);
    VkFormat f = vk_tic_format(tic[0], tex_srgb(tic, tsc)).vk;
    int why = !g_vk.feat12.samplerFilterMinmax ? 1 : !vk_format_minmax_filter(f) ? 2 : 0;
    if (!why) return 0;
    /* the levels texture.c's view of the header shows: base level to max level, one for pitch-linear memory */
    u32 levels = tf.levels;
    if (tf.header == 2)
        levels = 1;
    else if (tf.base_level < tf.levels && (tf.base_level || tf.max_level + 1 != tf.levels)) {
        levels = tf.max_level >= tf.base_level ? tf.max_level - tf.base_level + 1 : 1;
        if (levels > tf.levels - tf.base_level) levels = tf.levels - tf.base_level;
    }
    return minmax_program(&sf, levels, want, why, f, ST_CS);
}

/* the texture (NULL for none) and the view type say whether anisotropy= may raise its filtering: 2D textures with
   mipmaps only, as the yuzu family and Ryujinx do (a cube, a 3D LUT or a copied target keeps the game's). in_program:
   the program takes the min/max reduction the sampler asks for itself (vk_tex_minmax_in_program), which the sampler
   then leaves to it */
VkSampler vk_tex_bind_sampler(const u32* tsc, const u32* tic, const ShTex* st, int num, const Surf* tex,
                              VkImageViewType want, int in_program) {
    u32 tc[8];
    memcpy(tc, tsc, sizeof tc);
    /* the compare mode is what the shader declares */
    if (st->shadow) {
        if (!((tc[0] >> 9) & 1)) tc[0] = (tc[0] & ~(7u << 10)) | 1u << 9 | 3u << 10; /* LEQUAL */
    } else
        tc[0] &= ~(1u << 9);
    /* integer textures can't be filtered: nearest, and a linear mip filter becomes nearest */
    if (num) {
        u32 mip = (tc[1] >> 6) & 3;
        tc[1] = (tc[1] & ~0xF3u) | 0x11u | (mip == 3 ? 2u : mip) << 6;
    }
    /* a min/max reduction (tc[1] bits 10-11) stays where it can change what the filter reads and Vulkan takes it: a
       linear filter (magnification, minification or mip) of a view whose format has the min/max filter on this device
       (minmax_unsampled), without a compare, which Vulkan's samplers only average. Elsewhere the sampler averages: the
       null texture's texels are all alike, nearest filters read one, and a program that takes the reduction itself
       gathers the texels */
    u32 reduction = (tc[1] >> 10) & 3;
    if (reduction == 1 || reduction == 2) {
        int linear = (tc[1] & 3) == 2 || ((tc[1] >> 4) & 3) == 2 || ((tc[1] >> 6) & 3) == 3;
        const char* which = reduction == 1 ? "least" : "greatest";
        VkFormat f;
        int why;
        if (!tex || num || !linear)
            tc[1] &= ~(3u << 10);
        else if ((tc[0] >> 9) & 1) {
            LOG_LIMIT(1,
                      "vulkan: a depth compare sampler asks for the %s of its texels, which Vulkan's compare samplers "
                      "don't take: they average them\n",
                      which);
            tc[1] &= ~(3u << 10);
        } else if ((why = minmax_unsampled(tex, tic, tsc, &f)) != 0) {
            if (!in_program) minmax_averaged(why, f, which, NULL, NULL);
            tc[1] &= ~(3u << 10);
        }
    }
    /* raised only with anisotropy= set: without it the cache keeps one sampler per TSC */
    int raise = g_vk_anisotropy > 1 && tex && tex->levels > 1 &&
                (want == VK_IMAGE_VIEW_TYPE_2D || want == VK_IMAGE_VIEW_TYPE_2D_ARRAY);
    return vk_sampler(tc, raise, num != 0);
}

/* the way of g_tex_memo that x's headers were kept in, while it still keeps them: NULL for none */
static TexMemo* tex_memo_of(const TexRes* x) {
    if (!x->memo || x->memo > TEX_MEMO_WAYS << TEX_MEMO_SET_BITS) return NULL;
    TexMemo* m = &g_tex_memo[t_rc].set[(x->memo - 1) / TEX_MEMO_WAYS][(x->memo - 1) % TEX_MEMO_WAYS];
    if (!m->t || m->handle != x->handle || memcmp(m->tic, x->tic, sizeof m->tic) || memcmp(m->tsc, x->tsc, sizeof m->tsc))
        return NULL;
    return m;
}
/* vk_tex_bind_view of t with x's headers, kept with them (TexMemo.view) in the frame. draw_state_check=1 makes a kept
   one again and compares */
/* draw_slots=3: x's fragment texture slot, where it gave x and still holds x's texture and headers */
static __typeof__(g_tex_slots[0][0])* tex_slot_of(const TexRes* x) {
    if (!x->slot || x->slot > SH_MAXTEX + TEX_IX_WAYS * (1u << TEX_IX_BITS) || g_settings.draw_slots < 3) return NULL;
    if (x->slot > SH_MAXTEX) { /* an entry of tex_ix */
        TexIx* ix = &g_tex_ix[t_rc].e[0][0] + (x->slot - SH_MAXTEX - 1);
        TexSlot* e = &ix->sl;
        return ix->ok && e->handle == x->handle && e->res.t == x->t && e->res.memo == x->memo ? e : NULL;
    }
    __typeof__(g_tex_slots[0][0])* e = &g_tex_slots[t_rc][x->slot - 1];
    return e->handle == x->handle && e->res.t == x->t && e->res.memo == x->memo ? e : NULL;
}
static VkImageView tex_bind_view_(const TexRes* x, Surf* t, VkImageViewType want, int num) {
    u64 frame = vk_frame_id() + 1;
    u32 how = (u32)want | (u32)num << 8;
    __typeof__(g_tex_slots[0][0])* sl = t ? tex_slot_of(x) : NULL;
    if (sl) { /* the slot's own, with no lookup of the memo */
        if (sl->view.frame == frame && sl->view.t == t && sl->view.img == t->img && sl->view.floor == t->lod_floor &&
            sl->view.how == how) {
            g_slot_n[SLOT_VIEW_KEPT]++;
            g_stats.n.tex[VK_TEX_VIEW_KEPT]++; /* a kept view, as the memo counts it */
            if (!g_settings.draw_state_check) return sl->view.view;
            VkImageView made = vk_tex_bind_view(t, want, x->tic, x->tsc, num);
            if (made != sl->view.view) slot_wrong("texture slot's view");
            return made;
        }
        VkImageView v = vk_tex_bind_view(t, want, x->tic, x->tsc, num);
        if (v) sl->view = (__typeof__(sl->view)){frame, t, t->img, t->lod_floor, how, v};
        return v;
    }
    TexMemo* m = t ? tex_memo_of(x) : NULL;
    if (m && m->view.frame == frame && m->view.t == t && m->view.img == t->img && m->view.floor == t->lod_floor &&
        m->view.how == how) {
        g_stats.n.tex[VK_TEX_VIEW_KEPT]++;
        if (!g_settings.draw_state_check) return m->view.view;
        VkImageView made = vk_tex_bind_view(t, want, x->tic, x->tsc, num);
        if (made != m->view.view) {
            draw_differs("texture view");
            m->view.frame = 0;
        }
        return made;
    }
    VkImageView v = vk_tex_bind_view(t, want, x->tic, x->tsc, num);
    if (m && v) {
        m->view.frame = frame;
        m->view.t = t;
        m->view.img = t->img;
        m->view.floor = t->lod_floor;
        m->view.how = how;
        m->view.view = v;
    }
    return v;
}
static VkImageView tex_bind_view(const TexRes* x, Surf* t, VkImageViewType want, int num) {
    const u64 t0 = g_ph.in_sets ? ph_now() : 0;
    VkImageView r = tex_bind_view_(x, t, want, num);
    if (t0) g_ph.lk[2] += ph_now() - t0;
    return r;
}
/* vk_tex_bind_sampler with x's headers, kept with them (TexMemo.smp) in the frame. draw_state_check=1 makes a kept one
   again and compares */
static VkSampler tex_bind_sampler_(const TexRes* x, const ShTex* st, int num, const Surf* sampled, VkImageViewType want,
                                  int in_program) {
    u64 frame = vk_frame_id() + 1;
    u32 how = (u32)want | (u32)num << 8 | (u32)(st->shadow != 0) << 16 | (u32)(in_program != 0) << 17;
    VkImage img = sampled ? sampled->img : VK_NULL_HANDLE;
    __typeof__(g_tex_slots[0][0])* sl = tex_slot_of(x);
    if (sl) { /* the slot's own, with no lookup of the memo */
        if (sl->smp.frame == frame && sl->smp.t == sampled && sl->smp.img == img && sl->smp.how == how) {
            g_slot_n[SLOT_SMP_KEPT]++;
            g_stats.n.tex[VK_TEX_SAMPLER_KEPT]++;
            if (!g_settings.draw_state_check) return sl->smp.smp;
            VkSampler made = vk_tex_bind_sampler(x->tsc, x->tic, st, num, sampled, want, in_program);
            if (made != sl->smp.smp) slot_wrong("texture slot's sampler");
            return made;
        }
        VkSampler smp = vk_tex_bind_sampler(x->tsc, x->tic, st, num, sampled, want, in_program);
        if (smp) sl->smp = (__typeof__(sl->smp)){frame, sampled, img, how, smp};
        return smp;
    }
    TexMemo* m = tex_memo_of(x);
    if (m && m->smp.frame == frame && m->smp.t == sampled && m->smp.img == img && m->smp.how == how) {
        g_stats.n.tex[VK_TEX_SAMPLER_KEPT]++;
        if (!g_settings.draw_state_check) return m->smp.smp;
        VkSampler made = vk_tex_bind_sampler(x->tsc, x->tic, st, num, sampled, want, in_program);
        if (made != m->smp.smp) {
            draw_differs("sampler");
            m->smp.frame = 0;
        }
        return made;
    }
    VkSampler smp = vk_tex_bind_sampler(x->tsc, x->tic, st, num, sampled, want, in_program);
    if (m && smp) {
        m->smp.frame = frame;
        m->smp.t = sampled;
        m->smp.img = img;
        m->smp.how = how;
        m->smp.smp = smp;
    }
    return smp;
}
static VkSampler tex_bind_sampler(const TexRes* x, const ShTex* st, int num, const Surf* sampled, VkImageViewType want,
                                  int in_program) {
    const u64 t0 = g_ph.in_sets ? ph_now() : 0;
    VkSampler r = tex_bind_sampler_(x, st, num, sampled, want, in_program);
    if (t0) g_ph.lk[3] += ph_now() - t0;
    return r;
}
/* a constant buffer's bytes for this draw, reused while the guest can't have changed them. An inline block (in) is
   staged once while its generation holds. A buffer in guest memory is kept by its address as well as by its stage and
   slot: what vk_buf_get_strict gives for it depends on nothing else. One game binds another buffer to the same slot in
   most draws, and those missed the slot's entry in 37% of the lookups. An entry is kept as long as what it binds lives
   (life): bytes in the frame's staging (vk_stage, vk_stage_upload) until the frame ends (vk_frame_id: the slot of its
   rings is used again only after vk_frame_next), the buffer cache's own buffer while its entry keeps it
   (vk_buf_own_holds), and anything else (a copy in the stream, the page cache, guest memory in place, the mirror) for
   its submission, which its reads and their effects are for. Submissions go for each millisecond of the GPU thread's
   work (cmd.c's frame_check): one game's race made 55 a present, and an entry kept only for its submission had every
   constant buffer looked up again. A submission's landing changes nothing a kept entry binds without telling it: a
   result lands or is published with a GPU-side write's stamp (gpu_mem_written_*), which gpu_mem_dirty_since sees, and
   one added since the entry moves g_pend_any.adds.

   A result added anywhere moves that count, and with it every entry failed its check. So an entry also keeps the
   generation of its own range by GPU address (rgen: addr_gens.h's ADDR_GENS_GPU, which pending_pages.c moves for each
   GPU page that gains or loses a result of g_pend_any, the in-place writes included, and for each mapping change). The
   entry is made where its pending checks are made, so an unchanged sum tells that no result came over its bytes since. A result taken away also moves it: a miss, never a
   wrong hit */
enum { CB_SUBMIT, CB_FRAME, CB_OWN };
typedef struct {
    u64 a, gw, adds;
    u64 made; /* the submission it was made in: its life with CB_SUBMIT */
    u64 at;   /* CB_FRAME: vk_frame_id() then; CB_OWN: the own buffer's number (vk_buf_own_got) */
    u32 sz, epoch;
    u32 rgen, rgen_ok; /* the generation of [a, a + sz) by GPU address when it was made, and whether it was read */
    u32 life, own; /* CB_*, and with CB_OWN the buffer cache's entry */
    u64 drops, touched; /* CB_OWN: vk_buf_own_drops() when the token last held, and the present it was touched in */
    VkBuffer buf;
    u64 off;
    const u8* in; /* or the inline block staged, of generation gen */
    u64 gen;
    /* draw_state_check=1: the hash of the bytes it was made of (chk_have), and the write tracking clock before they
       were read (cb_check) */
    u64 chk;
    u32 wseen;
    int chk_have;
} CbEntry;
/* the entries: by stage and slot, by address, and the root tables' (root_get) */
/* 8,192 by address for each thread: with 1,024, one game's world missed 7,300 lookups a present for another address */
enum { CB_ADDR_BITS = 13 };
static struct {
    CbEntry slot[DS_GFX_STAGES][18];
    CbEntry by_addr[1u << CB_ADDR_BITS];
    CbEntry root;
} g_cb[RC_SLOTS];
/* the results added that a kept entry was checked against: results of every kind (the mirror's writes, storage
   images and queued releases too: an entry lives past the submission that lands them). Both counts only grow, so
   their sum stays while both do */
static u64 cb_adds(void) {
    return atomic_load_explicit(&g_pend_any.adds, memory_order_acquire) +
           vk_uma_writes(); /* the writes in place, which no other count has */
}
/* e's range's generation by GPU address, taken where its pending checks were made. A table that overflowed counts pages no GPU page shows: no generation then */
static void cb_rgen_take(CbEntry* e) {
    e->rgen_ok = e->a && !atomic_load_explicit(&g_pend_any.overflow, memory_order_relaxed) &&
                 addr_gens_read(ADDR_GENS_GPU, e->a, e->sz, &e->rgen);
}
/* no result came over e's bytes since it was made: its range's generation holds (needs no lock) */
static int cb_rgen_holds(const CbEntry* e) {
    u32 g;
    return e->rgen_ok && addr_gens_read(ADDR_GENS_GPU, e->a, e->sz, &g) && g == e->rgen;
}
/* e made now, binding what lives as life says. CB_OWN: what the buffer cache's last lookup bound, its own buffer or
   else something of the submission's */
static void cb_life(CbEntry* e, u32 life) {
    e->life = life;
    e->made = vk_submit_number();
    e->at = 0;
    e->own = 0;
    if (e->life == CB_FRAME) e->at = vk_frame_id();
    if (e->life == CB_OWN && !(e->own = vk_buf_own_got(&e->at))) e->life = CB_SUBMIT;
    e->drops = vk_buf_own_drops();
    e->touched = g_vk_present;
}
/* whether what e binds still lives (cb_life). The entries kept past their submission are counted */
/* An own buffer's token is asked of the buffer cache once a present,
   which keeps the buffer recent there (touch), and when a token anywhere ended since it last held */
static int own_holds(CbEntry* e) {
    if (e->drops == vk_buf_own_drops() && e->touched == g_vk_present) return 1;
    const u64 drops = vk_buf_own_drops();
    if (!vk_buf_own_holds(e->own, e->at)) return 0;
    e->drops = drops;
    e->touched = g_vk_present;
    return 1;
}
static int cb_lives(CbEntry* e) {
    u64 sub = vk_submit_number();
    int lives = e->life == CB_SUBMIT  ? e->made == sub
                : e->life == CB_FRAME ? e->at == vk_frame_id()
                                      : own_holds(e);
    if (lives && e->made != sub) g_stats.n.cb[VK_CB_PAST_SUBMIT]++;
    return lives;
}
/* draw_state_check=1: the hash of the sz guest bytes at a, when the CPU can read them where they are: one run of guest
   memory on no page the GPU owns, whose read would wait for the renderer's lock this thread holds (1) */
static int cb_source_hash(u64 a, u32 sz, u64* h) {
    u64 cpu = 0;
    if (!a || gmmu_run(a, sz, &cpu) != sz || (own_any() && own_trapped(cpu, sz))) return 0;
    *h = vk_hash(GP(cpu), sz);
    return 1;
}
/* draw_state_check=1, for the entry e made now of the guest bytes at a, or of n bytes of the inline block in, with the
   write tracking clock ws from before they were read: the hash of those bytes, which a draw that keeps e compares */
static void cb_check_note(CbEntry* e, u64 a, const u8* in, u32 n, u32 ws) {
    e->chk_have = 0;
    if (!g_settings.draw_state_check) return;
    e->wseen = ws;
    if (in) {
        e->chk = vk_hash(in, n);
        e->chk_have = 1;
    } else
        e->chk_have = cb_source_hash(a, e->sz, &e->chk);
}
/* draw_state_check=1: the kept entries whose guest bytes differed in the epoch they were made in, with no write that
   the epoch's scans had taken in (cb_check). A scan takes a leaf in once an epoch (buffer.c), so a CPU write after it
   shows only in the next epoch, and is for the next epoch: an entry is kept within its epoch alone (cb_kept). Each is
   compared again once a later epoch's scans can show that write (cb_check_later). In two Ounce games every byte
   difference that the old check reported was such a write, which the next epoch's scans showed */
typedef struct {
    u64 a, cpu, chk, gw;
    u32 sz, epoch, wseen;
} CbLater;
static struct {
    CbLater e[16];
    u32 n;
} g_cb_later[RC_SLOTS];
/* the entries noted in an earlier epoch: a difference where the CPU wrote nothing that a scan saw since the entry was
   made, no GPU-side write and no result came over them, and the same pages are mapped there */
static void cb_check_later(void) {
    __typeof__(g_cb_later[0])* l = &g_cb_later[t_rc];
    const u32 epoch = vk_ww_epoch();
    for (u32 k = 0; k < l->n;) {
        const CbLater c = l->e[k];
        if (c.epoch == epoch) {
            k++;
            continue;
        }
        l->e[k] = l->e[--l->n];
        u64 cpu = 0, h;
        if (gmmu_run(c.a, c.sz, &cpu) == c.sz && cpu == c.cpu && vk_written_since(GP(cpu), c.sz, c.wseen) == 0 &&
            !gpu_mem_dirty_since(c.gw, c.a, c.sz) && !pend_hit(&g_pend_any, c.a, c.sz) &&
            cb_source_hash(c.a, c.sz, &h) && h != c.chk)
            draw_differs("constant buffer's bytes, with no write that a later epoch's scans saw");
    }
}
/* draw_state_check=1, for a draw that keeps e: its bytes made again and compared, those of n bytes of the inline block
   in, or those of the guest memory at a where the CPU wrote nothing since. A write in the same epoch is for the next
   epoch to show: a difference with no write seen yet is compared again in a later epoch (cb_check_later). No result of
   any kind may be pending over a: a lookup made again binds that */
static void cb_check(const CbEntry* e, u64 a, const u8* in, u32 n) {
    u64 h, cpu = 0;
    cb_check_later();
    if (a && pend_hit(&g_pend_any, a, e->sz)) draw_differs("constant buffer, with a result pending over it");
    if (!e->chk_have) return;
    if (in) {
        if (vk_hash(in, n) != e->chk) draw_differs("constant buffer's inline bytes");
        return;
    }
    __typeof__(g_cb_later[0])* l = &g_cb_later[t_rc];
    if (!(gmmu_run(a, e->sz, &cpu) == e->sz && vk_written_since(GP(cpu), e->sz, e->wseen) == 0 &&
          cb_source_hash(a, e->sz, &h) && h != e->chk))
        return;
    for (u32 k = 0; k < l->n; k++)
        if (l->e[k].a == a && l->e[k].sz == e->sz && l->e[k].chk == e->chk) return; /* noted already */
    if (l->n < sizeof l->e / sizeof l->e[0])
        l->e[l->n++] = (CbLater){.a = a, .cpu = cpu, .chk = e->chk, .gw = e->gw, .sz = e->sz, .epoch = vk_ww_epoch(),
                                 .wseen = e->wseen};
}
/* e holds a's bytes, sz of them at least, for this draw: checked as it is cached, and with adds, with no result added
   since (none can cover it, and only a write of its memory leaves the copy stale) */
static int cb_kept(CbEntry* e, u64 a, u32 sz, int adds, u32 epoch) {
    return a && e->a == a && e->epoch == epoch && e->sz >= sz && (!adds || e->adds == cb_adds() || cb_rgen_holds(e)) &&
           !gpu_mem_dirty_since(e->gw, a, sz) && cb_lives(e);
}
/* A draw's vertex and index buffers, kept for each thread (t_rc) by address as constant buffers are (cb_kept): a lookup
   whose entry was made with no result pending over it, with no result added, no GPU write of its bytes and no new
   epoch of write tracking since, binds what it bound. g_vin_n: each thread's hits and lookups, on a line of its
   own */
/* 8,192 entries for each thread (1 MiB): with 1,024, the streams of one game's world pushed each other out,
   8,200 of its 21,800 lookups a present */
enum { VIN_BITS = 13 };
static CbEntry g_vin[RC_SLOTS][1u << VIN_BITS];
static alignas(64) _Atomic u64 g_vin_n[RC_SLOTS][8];
static u64 g_vin_read[2]; /* the sums the last statistics read */
static void vin_count(u32 k) { /* only this thread writes its row */
    _Atomic u64* c = &g_vin_n[t_rc][k];
    atomic_store_explicit(c, atomic_load_explicit(c, memory_order_relaxed) + 1, memory_order_relaxed);
}
static CbEntry* vin_entry(u64 gva) {
    return &g_vin[t_rc][(u32)((gva >> 4) * 0x9E3779B97F4A7C15ull >> (64 - VIN_BITS))];
}
/* e kept for len bytes at gva, an entry of the vertex memo (vin_get) or of the constant buffers (cb_get_). Two of
   cb_kept's tests end every entry at once:
   - a new epoch of write tracking: an entry whose pages the CPU wrote none of since its lookup (e->wseen, the write
     clock before it) lives on into the new one. The write tracking answers that with no lock where it has nothing to
     take in (vk_written_since_nolock), and a write that it has not taken in yet is stamped after that clock when it is.
   - a result added anywhere (cb_adds): while no result covers the entry's pages now (pend_hit, with no lock), it binds
     what it bound, as the texture memo's tex_memo_unpended does. A result that landed since is a GPU-side write, which
     gpu_mem_dirty_since sees. The count is read before pend_hit, so a result added after it moves the count again */
static int memo_hit(CbEntry* e, u64 gva, u32 len, u32 epoch) {
    if (cb_kept(e, gva, len, 1, epoch)) return 1;
    if (!gva || e->a != gva || e->sz < len) return 0;
    const u64 adds = cb_adds();
    if (e->epoch != epoch) {
        u64 cpu = 0;
        /* 0 alone holds: written, can't tell (-1) and something to take in (-2) all look up again */
        if (gmmu_run(gva, e->sz, &cpu) != e->sz || vk_written_since_nolock(GP(cpu), e->sz, e->wseen)) return 0;
        e->epoch = epoch;
    }
    if (e->adds != adds) {
        if (pend_hit(&g_pend_any, gva, e->sz)) return 0;
        e->adds = adds;
    }
    return cb_kept(e, gva, len, 1, epoch);
}
/* C1: the mirror's answers that a draw keeps. A bank or a vertex range that the mirror served keeps its answer while
   nothing that the answer read moved. That is the write epoch, the GPU MMU's changes, the ranges that the GPU owns,
   the writes in place, the results added, the landings of inline writes, the mirror's events (vk_mirror_events) and
   the runtime's writes over held pages. These are the inputs of the mirror's memo and of its bits (memo_gen,
   memo_valid), which change only at those events. The inline writes come before nearly every draw, so they are checked
   by page: an answer holds while no entry of its pages is newer than its time (vk_cbv_since). In one game's world the
   other inputs held for 97 % of the draws, and the answers cost 30 ns a bank and 57 ns a vertex range */
static struct {
    u64 c[8], gen;
} g_c1;
static u64 g_c1_n[2]; /* the bank answers and the vertex answers kept */
static inline u64 cbv_adds_now(void) {
    return atomic_load_explicit(&g_vk_cbv_pend.adds, memory_order_relaxed);
}
static u64 c1_gen_fast(u32 epoch, u64 gmmu, u64 pend_adds, u64 uma_w, u64 cbv_adds) {
    const u64 n2 = own_adds_fast();
    const u64 n4 = pend_adds - cbv_adds;
    const u64 n5 = vk_cbv_lands();
    const u64 n6 = vk_mirror_events();
    const u64 n7 = vk_mirror_sync_wrote();
    if (!g_c1.gen || g_c1.c[0] != epoch || g_c1.c[1] != gmmu || g_c1.c[2] != n2 || g_c1.c[3] != uma_w ||
        g_c1.c[4] != n4 || g_c1.c[5] != n5 || g_c1.c[6] != n6 || g_c1.c[7] != n7) {
        g_c1.c[0] = epoch;
        g_c1.c[1] = gmmu;
        g_c1.c[2] = n2;
        g_c1.c[3] = uma_w;
        g_c1.c[4] = n4;
        g_c1.c[5] = n5;
        g_c1.c[6] = n6;
        g_c1.c[7] = n7;
        g_c1.gen++;
    }
    return g_c1.gen;
}
static u64 c1_gen_at(u32 epoch) {
    return c1_gen_fast(epoch, gmmu_changes(), atomic_load_explicit(&g_pend_any.adds, memory_order_acquire),
                       vk_uma_fast() ? vk_uma_writes() : 0, cbv_adds_now());
}
static u64 c1_gen(void) { return c1_gen_at(vk_ww_epoch()); }
/* an answer kept at C1 generation c1 and inline-write generation *wgen, for len bytes at guest CPU address cpu: it
   holds */
static int c1_holds_at(u64 c1, u64 now_c1, u64* wgen, u64 cpu, u64 len) {
    if (!c1 || c1 != now_c1) return 0;
    const u64 w = vk_cbv_wgen();
    if (w != *wgen) {
        if (pend_hit_guest(&g_vk_cbv_pend, cpu, len) && vk_cbv_since(cpu, len, *wgen)) return 0;
        *wgen = w;
    }
    return 1;
}
static int c1_holds(u64 c1, u64* wgen, u64 cpu, u64 len) { return c1_holds_at(c1, c1_gen(), wgen, cpu, len); }
/* the kept answers of vertex and index ranges, by address */
#define C1_IN 2048
static struct {
    u64 gva, len, align, cpu, c1, wgen, no_cbv_adds;
} g_c1_in[RC_SLOTS][C1_IN];
#define C1_SPAN 8
static struct {
    u64 pg_gva, pg_end, pg_cpu, c1, wgen, no_cbv_adds;
} g_c1_span[RC_SLOTS][C1_SPAN];
static u32 g_c1_span_next[RC_SLOTS];
/* docs/dev/gpu-draw-path.md: a draw's read-only range of kind 1 (vertices or indices) or 2 (storage) held in the GPU
   mirror, and whether the mirror serves it at its guest CPU address *cpu, a multiple of align: no GPU
   result over it waits to land, and the mirror has its bytes (vk_mirror_serve) */
static int mirror_read(u64 gva, u64 len, u64 align, int kind, u64* cpu) {
    if (g_draw_depth != 1 || !gva) return 0;
    if (align && align <= 4 && !(align & (align - 1)) && !(gva & (align - 1)))
        return align == 4 ? vk_mirror_served(gva, len, kind, cpu) : vk_mirror_served_align(gva, len, align, kind, cpu);
    if (!vk_mirror_read(gva, len, align, kind, 1, cpu)) return 0;
    /* vk_mirror_read refuses the pages of the results that g_pend_blk counts (graphics, compute, storage images,
       releases, the mirror's own writes) by bits that the pending pages' watch and each sync set, with no lookup
       here. Only writes in place, which g_pend_blk doesn't count, are looked for here */
    if (vk_uma_pending(gva, len)) {
        vk_mirror_read_pending(kind);
        return 0;
    }
    return 1;
}
static int vin_lookup(u64 gva, u64 len, u64 align, VkBuffer* buf, u64* off);
static int vin_get_c1(u64 gva, u64 len, u64 align, u64 c1, VkBuffer* buf, u64* off) {
    u64 cpu = 0;
    const int c1_on = g_draw_depth == 1 && gva && !g_settings.draw_state_check;
    if (c1_on && !c1) c1 = c1_gen();
    const u64 cbv_adds_key = cbv_adds_now() + 1;
    __typeof__(g_c1_in[0][0])* k = &g_c1_in[t_rc][(gva >> 4 ^ gva >> 12) % C1_IN];
    if (c1_on && k->gva == gva && k->cpu != ~0ull && len <= k->len && k->align >= align) {
        if (k->c1 == c1 && k->no_cbv_adds == cbv_adds_key) {
            g_c1_n[1]++;
            *buf = vk_mirror_buffer();
            *off = k->cpu;
            return 1;
        }
        u64 kw = k->wgen;
        if (c1_holds_at(k->c1, c1, &kw, k->cpu, len)) {
            if (kw != k->wgen && (len == k->len || !pend_hit_guest(&g_vk_cbv_pend, k->cpu, k->len))) {
                k->wgen = kw;
                if (!pend_hit_guest(&g_vk_cbv_pend, k->cpu, k->len)) k->no_cbv_adds = cbv_adds_key;
            }
            g_c1_n[1]++;
            *buf = vk_mirror_buffer();
            *off = k->cpu;
            return 1;
        }
    }
    if (c1_on && k->gva == gva && k->cpu == ~0ull && k->c1 == c1 && len >= k->len && align >= k->align)
        return vin_lookup(gva, len, align, buf, off);
    if (c1_on && len && gva + len >= gva && align <= 4096 && !(gva & (align - 1))) {
        for (u32 si = 0; si < C1_SPAN; si++) {
            __typeof__(g_c1_span[0][0])* const s = &g_c1_span[t_rc][si];
            if (s->c1 == c1 && gva >= s->pg_gva && gva + len <= s->pg_end) {
                const u64 scpu = s->pg_cpu + (gva - s->pg_gva);
                if (s->no_cbv_adds == cbv_adds_key) {
                    *k = (__typeof__(*k)){.gva = gva,
                                          .len = len,
                                          .align = align,
                                          .cpu = scpu,
                                          .c1 = c1,
                                          .wgen = s->wgen,
                                          .no_cbv_adds = cbv_adds_key};
                    g_c1_n[1]++;
                    *buf = vk_mirror_buffer();
                    *off = scpu;
                    return 1;
                }
                u64 sw = s->wgen;
                if (c1_holds_at(s->c1, c1, &sw, scpu, len)) {
                    const u64 no_cbv =
                        !pend_hit_guest(&g_vk_cbv_pend, s->pg_cpu, s->pg_end - s->pg_gva) ? cbv_adds_key : 0;
                    if (no_cbv) {
                        s->wgen = sw;
                        s->no_cbv_adds = no_cbv;
                    }
                    *k = (__typeof__(*k)){.gva = gva,
                                          .len = len,
                                          .align = align,
                                          .cpu = scpu,
                                          .c1 = c1,
                                          .wgen = sw,
                                          .no_cbv_adds = no_cbv};
                    g_c1_n[1]++;
                    *buf = vk_mirror_buffer();
                    *off = scpu;
                    return 1;
                }
            }
        }
    }
    const u64 w = vk_cbv_wgen();
    if (c1_on && c1 == g_c1.gen && align <= 4 &&
        vk_mirror_srv_cur_cpu_fast(gva, len, align, (u32)g_c1.c[0], g_c1.c[1], &cpu)) {
        const u64 no_cbv = !pend_hit_guest(&g_vk_cbv_pend, cpu, len) ? cbv_adds_key : 0;
        *k = (__typeof__(*k)){
            .gva = gva, .len = len, .align = align, .cpu = cpu, .c1 = c1, .wgen = w, .no_cbv_adds = no_cbv};
        g_c1_n[1]++;
        *buf = vk_mirror_buffer();
        *off = cpu;
        return 1;
    }
    const int served = mirror_read(gva, len, align, 1, &cpu);
    if (served && !g_settings.draw_state_check) {
        if (c1_on) {
            const u64 no_cbv = !pend_hit_guest(&g_vk_cbv_pend, cpu, len) ? cbv_adds_key : 0;
            *k = (__typeof__(*k)){
                .gva = gva, .len = len, .align = align, .cpu = cpu, .c1 = c1, .wgen = w, .no_cbv_adds = no_cbv};
            if (len && gva + len >= gva && gva + len <= ~0xFFFull && (gva & 0xFFF) == (cpu & 0xFFF)) {
                const u64 pg_gva = gva & ~0xFFFull, pg_end = (gva + len + 0xFFFull) & ~0xFFFull,
                          pg_cpu = cpu & ~0xFFFull;
                int merged = 0;
                for (u32 si = 0; si < C1_SPAN; si++) {
                    __typeof__(g_c1_span[0][0])* const s = &g_c1_span[t_rc][si];
                    if (s->c1 == c1 && s->pg_cpu - s->pg_gva == pg_cpu - pg_gva && pg_gva <= s->pg_end &&
                        pg_end >= s->pg_gva) {
                        if (pg_gva < s->pg_gva) {
                            s->pg_gva = pg_gva;
                            s->pg_cpu = pg_cpu;
                        }
                        if (pg_end > s->pg_end) s->pg_end = pg_end;
                        if (w < s->wgen) s->wgen = w;
                        if (!no_cbv) s->no_cbv_adds = 0;
                        else if (s->no_cbv_adds != no_cbv) s->no_cbv_adds = 0;
                        merged = 1;
                        break;
                    }
                }
                if (!merged)
                    g_c1_span[t_rc][g_c1_span_next[t_rc]++ & (C1_SPAN - 1)] = (__typeof__(g_c1_span[0][0])){
                        .pg_gva = pg_gva,
                        .pg_end = pg_end,
                        .pg_cpu = pg_cpu,
                        .c1 = c1,
                        .wgen = w,
                        .no_cbv_adds = no_cbv,
                    };
            }
        }
        *buf = vk_mirror_buffer();
        *off = cpu;
        return 1;
    }
    if (!served && c1_on)
        *k = (__typeof__(*k)){.gva = gva, .len = len, .align = align, .cpu = ~0ull, .c1 = c1, .wgen = w};
    const int got = vin_lookup(gva, len, align, buf, off);
    if (served && got) vk_mirror_compare(cpu, len, *buf, *off, 1);
    return got;
}
static int vin_get(u64 gva, u64 len, u64 align, VkBuffer* buf, u64* off) {
    return vin_get_c1(gva, len, align, 0, buf, off);
}
static int vin_lookup(u64 gva, u64 len, u64 align, VkBuffer* buf, u64* off) {
    if (!gva || len > 0xFFFFFFFFull || g_settings.draw_state_check)
        return vk_buf_get_input(gva, len, align, buf, off);
    const u32 epoch = vk_ww_epoch();
    CbEntry* e = vin_entry(gva);
    vin_count(1);
    if (memo_hit(e, gva, (u32)len, epoch) && !(e->off % align)) {
        *buf = e->buf;
        *off = e->off;
        vin_count(0);
        return 1;
    }
    const u64 adds = cb_adds(), gw = gpu_mem_generation();
    const u32 ws = vk_ww_now();
    const int got = vk_buf_get_input(gva, len, align, buf, off);
    if (got) {
        *e = (CbEntry){.a = gva, .adds = adds, .gw = gw, .sz = (u32)len, .epoch = epoch, .buf = *buf, .off = *off,
                       .wseen = ws};
        cb_rgen_take(e);
        cb_life(e, CB_OWN);
    }
    /* a binding over a pending result of any kind is that result's, for this draw only */
    if (!got || (atomic_load_explicit(&g_gfx_any, memory_order_relaxed) && vk_buf_pending(gva, len)) ||
        vk_uma_pending(gva, len) || vk_compute_pending(gva, len) || pend_hit(&g_pend_any, gva, len))
        e->a = 0;
    return got;
}
/* VkDrawCounts.inl's row of a lookup of sz bytes of the inline block in */
static int inline_kind(DsCbBlock in, u32 sz) {
    return in.size != DS_INLINE_BANK0 ? 2 : sz > SH_CB0_BASE_VERTEX ? 0 : 1;
}
/* the first sz bytes of the root tables an Ounce program reads (DsInline.root), staged once while their generation
   holds (DsState.root_gen): every graphics stage reads the same tables */
static int root_get(const DsState* ds, u32 sz, VkBuffer* buf, u64* off) {
    CbEntry* e = &g_cb[t_rc].root;
    if (e->in == ds->inl.root && e->gen == ds->root_gen && e->sz >= sz && cb_lives(e)) {
        *buf = e->buf;
        *off = e->off;
        g_stats.n.inl[3][0]++;
        if (g_settings.draw_state_check) cb_check(e, 0, ds->inl.root, e->sz);
        return 1;
    }
    u8* p = vk_stage(sz, vk_stage_align(), buf, off);
    if (!p) return 0;
    memcpy(p, ds->inl.root, sz);
    *e = (CbEntry){.sz = sz, .buf = *buf, .off = *off, .in = ds->inl.root, .gen = ds->root_gen};
    cb_life(e, CB_FRAME);
    cb_check_note(e, 0, ds->inl.root, sz, 0);
    g_stats.n.inl[3][1]++;
    return 1;
}
/* constant buffer i of a stage, at an offset that is a multiple of align: 16 for a bank bound through a window
   (cb_window_place, windowed 1), vk_stage_align() for one bound alone. A kept entry at another offset is not taken by a
   bank that binds alone. windowed says which, as align can't: vk_stage_align() is 16 on some devices */
static int cb_epoch_refuses(VkBuffer b, u64 o);
static int cb_window_refuses(int stage, int bank, VkBuffer b, u64 o, u32 sz, int windowed);
/* the part of the draw thread's upload ring that bank i of a stage copies into (vk_stage_upload_own): its window moves
   only when that part is full. With vk_cb_window_epochs=1, every bank's copies go into the thread's one part (0), in
   the ring's order, which the thread's one window of all banks needs (g_cb_epoch) */
static u32 cb_page(int stage, int i) {
    if (g_settings.constant_buffer_window_epochs) return 0;
    return (u32)stage < DS_GFX_STAGES && (u32)i < DS_CBUFS ? 1 + (u32)stage * DS_CBUFS + (u32)i : 0;
}
/* G2 (cbver.c): bank i of a stage over pages that hold inline constant buffer writes the renderer keeps, and nothing
   else newer than guest memory: its version, the guest bytes with those writes' words over them, copied into the bank's
   part of the frame's ring as a copy from guest memory is. The draw reads it at its place in the stream, by device
   address or by the descriptor's offset. Its memo holds while no write comes on the bank's pages, nothing lands, and
   neither the GPU side's writes, the results added nor the write tracking's epoch move. Not with draw_state_check,
   which compares each version with guest memory, which the check's records write too */
typedef struct {
    CbEntry e;
    u64 cpu, wgen, lands, gw, adds;
    u32 epoch;
} CbvMemo;
static CbvMemo g_cbv_memo[RC_SLOTS][DS_GFX_STAGES][DS_CBUFS];
static int cbv_bank(int stage, int i, u64 a, u64 cpu, u32 sz, u64 align, int windowed, VkBuffer* buf, u64* off) {
    if ((u32)stage >= DS_GFX_STAGES || (u32)i >= DS_CBUFS ||
        !(vk_cbv_alone(a, cpu, sz) || vk_cbv_landed_alone(a, cpu, sz)))
        return 0;
    static u32 timed; /* one call in 16 is timed (vk_cbv_bank_note) */
    const u64 t0 = ++timed % 16 ? 0 : plat_ns();
    CbvMemo* m = &g_cbv_memo[t_rc][stage][i];
    const u64 lands = vk_cbv_lands(), gw = gpu_mem_generation(), adds = cb_adds();
    const u32 epoch = vk_ww_epoch();
    if (!g_settings.draw_state_check && m->cpu == cpu && m->e.sz == sz && m->lands == lands && m->gw == gw &&
        m->adds == adds && m->epoch == epoch && cb_lives(&m->e) && !(m->e.off % align) &&
        !cb_epoch_refuses(m->e.buf, m->e.off) && !cb_window_refuses(stage, i, m->e.buf, m->e.off, sz, windowed) &&
        !vk_cbv_since(cpu, sz, m->wgen)) {
        *buf = m->e.buf;
        *off = m->e.off;
        vk_cbv_version_made(0, cpu, sz, NULL);
        vk_cbv_bank_note(1, t0 ? plat_ns() - t0 : 0);
        return 1;
    }
    /* Part 3: the version from the GPU where the mirror holds the bank's other bytes. The slot is the bank's part of
       the upload ring, as a CPU version's, which the CPU does not write: the copies at the submission's sync fill it,
       before the frame's command buffer runs (cbver.c's vk_cbv_ring_flush) */
    u64 mcpu = 0;
    const int why = vk_mirror_ring_source(a, sz, &mcpu);
    if (!why && mcpu == cpu) {
        u8* p = vk_stage_upload_own(sz, align, cb_page(stage, i), buf, off);
        if (p && vk_cbv_ring(cpu, sz, *buf, *off)) {
            *m = (CbvMemo){.e = {.sz = sz, .buf = *buf, .off = *off}, .cpu = cpu, .wgen = vk_cbv_wgen(),
                           .lands = lands, .gw = gw, .adds = adds, .epoch = epoch};
            cb_life(&m->e, CB_FRAME);
            if (g_settings.draw_state_check) {
                /* the bytes of a CPU version at this place: guest memory (with the check's twin writes, the old
                   path's bytes) and the entries' words over it */
                VkBuffer qb;
                u64 qo;
                u8* q = vk_stage(sz, 16, &qb, &qo);
                if (q) {
                    memcpy(q, GP(cpu), sz);
                    vk_cbv_patch(cpu, sz, q);
                    vk_mirror_compare_ring(cpu, sz, vk_buffer_address(*buf) + *off, qb, qo);
                }
            }
            vk_cbv_bank_note(2, t0 ? plat_ns() - t0 : 0);
            return 1;
        }
        if (!p) vk_cbv_ring_refused(VK_RING_FB_SLOT);
    } else
        vk_cbv_ring_refused(why ? why - 1 : VK_RING_FB_UNMAPPED);
    u8* p = vk_stage_upload_own(sz, align, cb_page(stage, i), buf, off);
    if (!p) return 0;
    memcpy(p, GP(cpu), sz); /* no owner there (vk_cbv_alone) */
    vk_cbv_patch(cpu, sz, p);
    vk_cbv_version_made(1, cpu, sz, p);
    *m = (CbvMemo){.e = {.sz = sz, .buf = *buf, .off = *off}, .cpu = cpu, .wgen = vk_cbv_wgen(), .lands = lands,
                   .gw = gw, .adds = adds, .epoch = epoch};
    cb_life(&m->e, CB_FRAME);
    vk_cbv_bank_note(0, t0 ? plat_ns() - t0 : 0);
    return 1;
}
static int cb_get_(const DsState* ds, int stage, int i, u32 sz, int windowed, VkBuffer* buf, u64* off) {
    const u64 align = windowed ? 16 : vk_stage_align();
    int check = g_settings.draw_state_check != 0;
    DsCbBlock in = ds_cb_inline(ds, stage, (u32)i);
    if (in.bytes) {
        /* staged again only when this block changed (DsState.inl_gen), not when another inline block did */
        const u64 gen = ds_cb_inline_gen(ds, stage, (u32)i);
        CbEntry* e = &g_cb[t_rc].slot[stage][i];
        if (e->in == in.bytes && e->gen == gen && e->sz >= sz && cb_lives(e) && !(e->off % align) &&
            !cb_epoch_refuses(e->buf, e->off) && !cb_window_refuses(stage, i, e->buf, e->off, sz, windowed)) {
            *buf = e->buf;
            *off = e->off;
            g_stats.n.cb[VK_CB_INLINE_KEPT]++;
            g_stats.n.inl[inline_kind(in, sz)][0]++;
            if (check) cb_check(e, 0, in.bytes, e->sz < in.size ? e->sz : in.size);
            return 1;
        }
        /* in the bank's part of the ring, as its copies from guest memory are: in the device ring, its window moved to
           another buffer at each change between the two, and shared 64 KiB with every other block there */
        u8* p = vk_stage_upload_own(sz, align, cb_page(stage, i), buf, off);
        if (!p) return 0;
        u32 n = sz < in.size ? sz : in.size;
        memcpy(p, in.bytes, n);
        memset(p + n, 0, sz - n); /* past the block: zeros, as an unbound buffer reads */
        *e = (CbEntry){.in = in.bytes, .gen = gen, .sz = sz, .buf = *buf, .off = *off};
        cb_life(e, CB_FRAME);
        cb_check_note(e, 0, in.bytes, n, 0);
        g_stats.n.cb[VK_CB_INLINE_STAGED]++;
        g_stats.n.inl[inline_kind(in, sz)][1]++;
        return 1;
    }
    u64 a = ds->bind.cb_addr[stage][i];
    if (g_draw_depth == 1 && a) vk_mirror_track(a, sz);
    u32 epoch = vk_ww_epoch(); /* before the buffer is checked */
    const u32 ws = vk_ww_now(); /* before the bytes are read: an entry lives on past an epoch from it (memo_hit) */
    CbEntry* e = &g_cb[t_rc].slot[stage][i];
    CbEntry* x = &g_cb[t_rc].by_addr[(u32)((a >> 8) * 0x9E3779B97F4A7C15ull >> (64 - CB_ADDR_BITS))];
    /* The pending checks were the most of cb_get's time in one game: an entry is taken first while no result was
       added since it was made */
    if ((memo_hit(e, a, sz, epoch) && !(e->off % align) && !cb_epoch_refuses(e->buf, e->off)) ||
        (memo_hit(x, a, sz, epoch) && !(x->off % align) && !cb_epoch_refuses(x->buf, x->off) && (*e = *x, 1))) {
        *buf = e->buf;
        *off = e->off;
        g_stats.n.cb[VK_CB_KEPT]++;
        if (check) cb_check(e, a, NULL, 0);
        return 1;
    }
    /* Pending compute results there land first. A pending graphics result is newer than the guest memory the checks
       below see: the buffer then comes from vk_buf_get_strict, which reads it on the GPU, and isn't cached. Neither is
       one under a result of another kind (the mirror's writes, a storage image, a queued release), which the buffer
       cache looks for: the entry would live past the submission that lands it */
    /* Read in place first: uma.c's fast path binds guest memory itself where no page of the range has newer bytes
       elsewhere (a pending result of any kind, a storage image, a queued release, the mirror's writes: its blk bit),
       as buf_get_'s first step does. The checks below found the same before it: three pending lookups and the range's
       results, about 5,000 a present in one game's open world, for a binding that comes out the same. A range one of
       them covers fails the fast path, and takes them as before. Not with draw_state_check (cb_check) */
    if (a && !check && vk_uma() && !vk_uma_imports_dear()) {
        const u64 adds_in = cb_adds(), gw_in = gpu_mem_generation();
        CbEntry rg_in = {.a = a, .sz = sz};
        cb_rgen_take(&rg_in);
        if (vk_uma_read(a, sz, align, buf, off)) {
            *e = (CbEntry){.a = a, .adds = adds_in, .gw = gw_in, .sz = sz, .epoch = epoch, .rgen = rg_in.rgen,
                           .rgen_ok = rg_in.rgen_ok, .buf = *buf, .off = *off};
            cb_life(e, CB_SUBMIT); /* guest memory in place: noted for this submission's reads */
            *x = *e;
            g_stats.n.cb[VK_CB_IN_PLACE]++;
            return 1;
        }
    }
    u64 cpu = 0;
    const int whole = a && gmmu_run(a, sz, &cpu) == sz;
    if (atomic_load_explicit(&g_cs_any, memory_order_relaxed) && a) vk_compute_mem_need(a, sz);
    int pending = a && ((atomic_load_explicit(&g_gfx_any, memory_order_relaxed) && vk_buf_pending(a, sz)) ||
                        vk_uma_pending(a, sz) || /* written in place too */
                        pend_hit(&g_pend_any, a, sz));
    /* pending where the only newer bytes are inline constant buffer writes the renderer keeps: their version */
    if (pending && whole && atomic_load_explicit(&g_cbv_any, memory_order_relaxed) &&
        cbv_bank(stage, i, a, cpu, sz, align, windowed, buf, off)) {
        e->a = 0; /* as for any pending bank: no entry by address */
        return 1;
    }
    if (!pending && ((cb_kept(e, a, sz, 0, epoch) && !(e->off % align) && !cb_epoch_refuses(e->buf, e->off) &&
                      !cb_window_refuses(stage, i, e->buf, e->off, sz, windowed)) ||
                     (cb_kept(x, a, sz, 0, epoch) && !(x->off % align) && !cb_epoch_refuses(x->buf, x->off) &&
                      !cb_window_refuses(stage, i, x->buf, x->off, sz, windowed) && (*e = *x, 1)))) {
        /* no result of any kind is over the bytes it holds: the next draw takes it at the first check, while no
           result is added */
        if (e->sz == sz) {
            e->adds = cb_adds();
            cb_rgen_take(e);
            if (x->a == a && x->sz == sz && x->buf == e->buf && x->off == e->off) {
                x->adds = e->adds;
                x->rgen = e->rgen;
                x->rgen_ok = e->rgen_ok;
            }
        }
        *buf = e->buf;
        *off = e->off;
        g_stats.n.cb[VK_CB_KEPT_CHECKED]++;
        if (check) cb_check(e, a, NULL, 0);
        return 1;
    }
    /* a constant buffer's bytes are usually the CPU's, in one run: copy them straight into staging. The general buffer
       path (the mirror, the cache, the hash) runs only where a result holds them, the mirror has them, the run isn't
       whole, unified memory reads them in place, or the GPU owns some of them (memory/own.c): that path copies those
       from their owner on the GPU. The CPU's bytes on a page the GPU owns others of are trapped, and this thread holds
       the renderer's lock, which their landing needs: own_stage reads them through the pool's mirror. What the entry
       is checked against is read before the bytes are. Unified memory whose buffer cache copies them
       (vk_uma_imports_dear) copies them here too: guest memory has their bytes once no write in place is
       pending over them (pending above), and the cache's checks and hash cost each constant buffer more than its copy */
    u64 adds = cb_adds(), gw = gpu_mem_generation();
    CbEntry rg = {.a = a, .sz = sz};
    cb_rgen_take(&rg); /* with adds, at the pending checks: the entry is made after them */
    u32 life = CB_OWN; /* the buffer cache's own buffer, or else what lives for the submission */
    if (whole && !pending && (!vk_uma() || vk_uma_imports_dear()) && !vk_mirror_pending(a, sz) &&
        !vk_mirror_holds(a, sz)) {
        u64 t_copy = g_stats.n.cb[VK_CB_COPIED] % CB_TIME_EVERY ? 0 : plat_ns();
        u8* p = vk_stage_upload_own(sz, vk_stage_align(), cb_page(stage, i), buf, off);
        if (!p) return 0;
        life = CB_FRAME;
        if (!own_any())
            memcpy(p, GP(cpu), sz);
        else if (own_stage(cpu, sz, p, NULL, 0)) {
            if (!vk_buf_get_uniform_at(a, sz, align, buf, off)) return 0;
            life = CB_OWN;
        }
        if (t_copy) g_cb_copied_ns += (plat_ns() - t_copy) * CB_TIME_EVERY;
        g_stats.n.cb[VK_CB_COPIED]++;
        g_cb_copied_bytes += sz;
    } else {
        const int got = a ? vk_buf_get_uniform_at(a, sz, align, buf, off) : vk_buf_copy(a, sz, buf, off);
        if (!got) return 0;
        g_stats.n.cb[pending ? VK_CB_PENDING : VK_CB_CACHE]++;
    }
    if (pending) {
        e->a = 0;
        return 1;
    }
    *e = (CbEntry){.a = a, .adds = adds, .gw = gw, .sz = sz, .epoch = epoch, .rgen = rg.rgen, .rgen_ok = rg.rgen_ok,
                   .buf = *buf, .off = *off, .wseen = ws};
    cb_life(e, a ? life : CB_SUBMIT);
    if (a) {
        cb_check_note(e, a, NULL, 0, ws);
        *x = *e;
    }
    return 1;
}
static int cb_get(const DsState* ds, int stage, int i, u32 sz, int windowed, VkBuffer* buf, u64* off) {
    const u64 t0 = g_ph.in_sets ? ph_now() : 0;
    int r = cb_get_(ds, stage, i, sz, windowed, buf, off);
    if (t0) g_ph.lk[0] += ph_now() - t0;
    return r;
}

/* A constant buffer mapped by address (vk_cb_addr_mask) has no range, so its binding must hold every byte the shader
   reads. Where the game bound fewer bytes than that (cb_range's sz under cbuf_max), the descriptor's robust range read
   zeros past them, as the console's GPU does past a bank's size: here the sz bytes at *b + *o go into a block of need
   bytes whose rest is zeros, on the GPU (they can be a result the GPU has yet to write), and *b, *o name the block */
static int cb_pad(VkBuffer* b, u64* o, u32 sz, u32 need) {
    VkBuffer pb;
    u64 po;
    u8* p = vk_stage(need, vk_stage_align(), &pb, &po);
    if (!p) return 0;
    memset(p, 0, need);
    vk_render_end(); /* the copy happens outside rendering passes */
    VkCommandBuffer cb = vk_cmd();
    vk_all_barrier_by(VK_BAR_RENDER, cb); /* what wrote the bytes, before the copy reads them */
    VkBufferCopy c = {*o, po, sz};
    rec_CmdCopyBuffer(cb, *b, pb, 1, &c);
    vk_all_barrier_by(VK_BAR_RENDER, cb); /* the copy, before the draw reads the block */
    *b = pb;
    *o = po;
    g_cb_padded++;
    return 1;
}
/* the bytes of constant buffer i that stage s reads, as its descriptor binds them */
static u32 cb_range(const DsState* ds, int stage, const VkSh* s, int i) {
    u32 sz = ds->bind.cb_size[stage][i];
    if (sz > 65536 || !sz) sz = 65536;
    if (s->si.cbuf_max[i] && sz > s->si.cbuf_max[i]) sz = s->si.cbuf_max[i]; /* only the bytes the shader reads */
    return vk_cb_range(sz);
}
/* whether a draw's prefetches of the buffer cache (vk_buf_prefetch) are read: not where the GPU mirror serves its
   constant banks, vertices and indices (mirror_read), and they warmed entries for no lookup. Without them the setup of
   a draw took about 1,250 ns in place of 1,335 in that world */
static int buf_prefetch_used(void) { return g_settings.draw_state_check; }
/* A third of a draw's constant buffers miss cb_get's entries, and each of those looks its range up in the buffer
   cache: two cache misses in a row, the index's slot and then the entry it names, which were most of buf_get's time
   in one game. A draw fetches every slot early (step 0) and the entries they name once the slots are in (step 1), as
   it does for its vertex streams (vk_buf_prefetch).
   Not where the GPU mirror serves the draw's ranges (buf_prefetch_used): there a bank by address
   takes the mirror's bytes, and the others cb_get's entries, so the buffer cache served 4,200 of 3.4 million banks
   in 600 presents of one game's world */
/* step 6 of docs/dev/draw-path-rewrite.md: where the slots of level draw_slots read guest memory in place, the old
   lookups they replace do not run beside them. The buffer cache's prefetches are for those lookups */
static int slots_in_place(int level) {
    return g_settings.draw_slots >= level && vk_uma() && !vk_uma_imports_dear();
}
static void cb_prefetch(const DsState* ds, int stage, const VkSh* s, int step) {
    if (s->si.cb_bda && slots_in_place(1)) return; /* cb_table_slots reads in place, with no buffer cache lookup */
    if (!buf_prefetch_used()) return;
    for (u32 m = s->si.cbuf_mask & 0x3FFFF; m; m &= m - 1) {
        int i = snx_ctz32(m);
        u64 a = ds->bind.cb_addr[stage][i];
        if (a && !ds_cb_inline(ds, stage, (u32)i).bytes) vk_buf_prefetch(a, cb_range(ds, stage, s, i), step);
    }
}

/* small constants in this frame's staging: 1/resolution scale (SNX_RS) at 0, the 0,0,0,1 of attributes without
   data at 16 (float) and 32 (integer). Staged once a frame and scale (vk_stage lives for the frame) */
static int frame_consts(VkBuffer* buf, u64* off) {
    static u64 frame_slot[RC_SLOTS] = {~0ull}, o_slot[RC_SLOTS];
    static VkBuffer b_slot[RC_SLOTS];
    static float scale_slot[RC_SLOTS];
    u64* const frame_at = &frame_slot[t_rc]; /* this thread's */
    u64* const o_at = &o_slot[t_rc];
    VkBuffer* const b_at = &b_slot[t_rc];
    float* const scale_at = &scale_slot[t_rc];
    u64 at = vk_frame_id();
    if ((*frame_at) != at || (*scale_at) != g_vk_scale) {
        u8* p = vk_stage(64, vk_stage_align(), b_at, o_at);
        if (!p) return 0;
        float rs[4] = {1 / g_vk_scale, 1 / g_vk_scale, g_vk_scale, 0}, fa[4] = {0, 0, 0, 1};
        u32 ia[4] = {0, 0, 0, 1};
        memcpy(p, rs, 16);
        memcpy(p + 16, fa, 16);
        memcpy(p + 32, ia, 16);
        memset(p + 48, 0, 16); /* empty vertex bindings retain their original format */
        snx_le32_array(p, 12); /* the device reads them little-endian */
        (*frame_at) = at;
        (*scale_at) = g_vk_scale;
    }
    *buf = (*b_at);
    *off = (*o_at);
    return 1;
}

typedef struct {
    VkWriteDescriptorSet w[SNX_VKB_END];
    VkDescriptorBufferInfo bi[SNX_VKB_END];
    VkDescriptorImageInfo ii[SNX_VKB_END];
    VkDescriptorImageInfo depth_table[SNX_TEX_ARRAY];
    VkDescriptorImageInfo table[SNX_TEX_ARRAY];
    VkBufferView bv[8];
    VkBufferViewCreateInfo bvci[8]; /* what descriptor buffers write for bv (vk_descriptors_write) */
    u32 n;
    u32 cb_addr; /* the constant buffer slots heaps take by address (vk_cb_addr_mask), as the pipeline maps them */
} DescWrites;

typedef struct { /* up to eight images for each of the five graphics stages */
    Surf* surf[40];
    u8* original[40];
    u32 size[40];
    u64 after[40]; /* vk_gfx_image_after's entry, with original NULL */
    VkImageKeep keep[40]; /* kept on the GPU where keep.held is, with original NULL and after 0 */
    int n, sampled_general;
} DrawImages;
static void draw_images_discard(DrawImages* images) {
    for (int i = 0; i < images->n; i++) {
        free(images->original[i]);
        if (images->keep[i].held) vk_own_res_unref(images->keep[i].held);
    }
    images->n = 0;
}
static void draw_images_commit(DrawImages* images) {
    for (int i = 0; i < images->n; i++) {
        vk_surf_wrote(images->surf[i]);
        if (images->original[i] || images->after[i] || images->keep[i].held)
            vk_gfx_image_record(images->surf[i], images->original[i], images->size[i], images->after[i],
                                &images->keep[i]);
    }
    images->n = 0;
}
static void dw_buffer(DescWrites* d, VkDescriptorSet set, u32 binding, VkDescriptorType type, VkBuffer b, u64 off,
                      u64 range) {
    d->bi[binding] = (VkDescriptorBufferInfo){b, off, range};
    d->w[d->n++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                          .dstSet = set,
                                          .dstBinding = binding,
                                          .descriptorCount = 1,
                                          .descriptorType = type,
                                          .pBufferInfo = &d->bi[binding]};
}

/* The buffer images' views of the frame, for its later draws, whose sets then match (desc_set_cached) */
#define BUFIMG_VIEWS 16
static struct {
    struct {
        VkBuffer buf;
        u64 off, frame;
        u32 bytes;
        VkFormat fmt;
        VkBufferView view;
    } kept[BUFIMG_VIEWS];
    u32 next;
} g_bufimg[RC_SLOTS];
/* A draw's buffer image in slot i: a writable copy of its texels (vk_buf_copy_writable), which lands in guest memory
   as a storage buffer's result does, bound as a storage texel buffer. A header at tic_at that names no texture gets a
   texel of zeros from staging (vk_null_buffer_image), which lands nowhere */
static int dw_buffer_image(DescWrites* d, VkDescriptorSet set, int stage, int i, const u32* tic, u64 tic_at, int kind,
                           u32 handle) {
    VkBufImg bi;
    /* the slots of the set the program takes: a mesh program the vertex stage's, a task program the tessellation
       control stage's (vk_set_stages) */
    u32 slots = g_vk.buffer_image_slots[stage == DS_MESH ? ST_VS : stage == DS_TASK ? ST_TCS : stage];
    const int none = vk_tic_names_none(tic);
    if (none) vk_null_buffer_image(kind, &bi);
    if ((u32)i >= slots || (!none && !vk_buffer_image(tic, kind, &bi))) {
        LOG_LIMIT(4,
                  "vulkan: unsupported buffer image (draw skipped): handle %08x, header word 0 %08x, slot %d of the "
                  "%u this GPU binds\n",
                  handle, tic[0], i, slots);
        return 0;
    }
    VkBuffer b;
    u64 o, frame = vk_frame_id() + 1;
    if (none) {
        u8* zeros = vk_stage(bi.bytes, vk_stage_align(), &b, &o);
        if (!zeros) return 0;
        memset(zeros, 0, bi.bytes);
        if (vk_null_header_first(tic_at))
            LOG("vulkan: buffer image %d of stage %d (handle %08x) names %s at %llx (word 0 %08x): it reads zeros "
                "and its stores land nowhere, and the draw goes on\n",
                i, stage, handle, vk_tic_empty(tic) ? "an empty header" : "a header of no Vulkan format",
                (unsigned long long)tic_at, tic[0]);
    } else if (!vk_buf_copy_writable(bi.gva, bi.bytes, &b, &o, 1))
        return 0;
    d->bvci[i] = (VkBufferViewCreateInfo){.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO,
                                          .buffer = b,
                                          .format = bi.fmt,
                                          .offset = o,
                                          .range = bi.bytes};
    int address = g_vk.has_descriptor_buffers || vk_heaps();
    VkBufferView view = VK_NULL_HANDLE;
    if (!address) {
        for (u32 k = 0; k < BUFIMG_VIEWS && !view; k++)
            if (g_bufimg[t_rc].kept[k].frame == frame && g_bufimg[t_rc].kept[k].buf == b && g_bufimg[t_rc].kept[k].off == o &&
                g_bufimg[t_rc].kept[k].bytes == bi.bytes && g_bufimg[t_rc].kept[k].fmt == bi.fmt)
                view = g_bufimg[t_rc].kept[k].view;
        if (!view) {
            if (!VK_OK(vkCreateBufferView(g_vk.dev, &d->bvci[i], NULL, &view))) return 0;
            vk_defer_buffer_view(view); /* destroyed with the frame's sets */
            u32 k = g_bufimg[t_rc].next++ % BUFIMG_VIEWS;
            g_bufimg[t_rc].kept[k].buf = b;
            g_bufimg[t_rc].kept[k].off = o;
            g_bufimg[t_rc].kept[k].frame = frame;
            g_bufimg[t_rc].kept[k].bytes = bi.bytes;
            g_bufimg[t_rc].kept[k].fmt = bi.fmt;
            g_bufimg[t_rc].kept[k].view = view;
        }
    }
    d->bv[i] = view; /* Address backends key/encode bvci directly; descriptor sets retain a real native view. */
    d->w[d->n++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                          .pNext = address ? &d->bvci[i] : NULL,
                                          .dstSet = set,
                                          .dstBinding = SNX_VKB_IMGBUF + (u32)i,
                                          .descriptorCount = 1,
                                          .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
                                          .pTexelBufferView = address ? NULL : &d->bv[i]};
    return 1;
}

/* shadows=0: a depth target a draw samples with a compare is a shadow map, and render_draw skips the passes into it.
   t is the target itself, or what a draw reads of it at its address: a copy, or a texture over it */
enum { SHADOW_MAP_FRAMES = 60 }; /* presents a target stays a shadow map after its last compare sample */
static void shadow_map_sampled(const Surf* t) {
    Surf* target = vk_rt_find(t->gva);
    if (!target || !target->f.depth) return;
    target->compared = 1;
    target->compared_at = g_vk_present;
}
static int shadow_map(const Surf* zt) { return zt->compared && g_vk_present - zt->compared_at <= SHADOW_MAP_FRAMES; }
/* Whether texture t's target is one a draw to rt and zt may fetch its own pixel of: of the size of the draw's first
   target, where a guest pixel of the one is a guest texel of the other and so are their images' pixels. A header on a
   part of a target (dynamic resolution) counts by the target's size. Any other (a table a few texels long, a level of
   another size) has no pixel of its own for the fragment */
static int own_size(const Surf* t, Surf** rt, const Surf* zt, u32 n) {
    const Surf* drawn = zt;
    for (u32 i = n; i-- > 0;)
        if (rt[i]) drawn = rt[i];
    const Surf* whole = t->is_rt ? vk_rt_find(t->gva) : NULL;
    if (!whole) whole = t;
    return drawn && whole->w == drawn->w && whole->h == drawn->h;
}
static int is_target(Surf* s, Surf** rt, Surf* zt, u32 n) {
    if (s == zt) return 1;
    for (u32 i = 0; i < n; i++)
        if (rt[i] == s) return 1;
    return 0;
}

/* An indexed texture kind (shader_same_indexed_kind): how its elements are viewed, and its null element, the view
   and sampler an element of the kind reads where it has no texture, with a shadow kind's depth view and compare
   sampler. Its id is the element, TEX_NO_ENTRY until a table of the kind needs it. */
enum { TEX_NO_ENTRY = 0xFFFFFFFFu };
typedef struct {
    VkImageViewType want;
    int num;
    VkImageView none;
    VkDescriptorImageInfo info, depth;
    u32 id;
} TexKind;

static int tex_kind_init(TexKind* tk, const ShaderInfo* si, int slot) {
    const ShTex* kind = &si->tex[slot];
    u32 null_tsc[8] = {0};
    ShTex plain = *kind;
    plain.shadow = 0;
    tk->want = vk_tex_view_type(kind);
    tk->num = kind->shadow || !((si->tex_int_mask >> slot) & 1) ? 0 : ((si->tex_sint_mask >> slot) & 1) ? 2 : 1;
    tk->none = vk_null_view(tk->want, tk->num, !!(kind->flags & 2));
    tk->id = TEX_NO_ENTRY;
    if (!tk->none) return 0;
    VkSampler null_sampler = vk_tex_bind_sampler(null_tsc, NULL, &plain, tk->num, NULL, tk->want, 0);
    if (!null_sampler) return 0;
    tk->info = (VkDescriptorImageInfo){null_sampler, tk->none, VK_LAYOUT(SHADER_READ_ONLY_OPTIMAL)};
    if (!kind->shadow) return 1;
    VkImageView farthest = vk_null_view(tk->want, 3, 0); /* not far: windef.h defines it away */
    VkSampler null_compare =
        farthest ? vk_tex_bind_sampler(null_tsc, NULL, kind, 0, NULL, tk->want, 0) : VK_NULL_HANDLE;
    if (!null_compare) return 0;
    tk->depth = (VkDescriptorImageInfo){null_compare, farthest, VK_LAYOUT(SHADER_READ_ONLY_OPTIMAL)};
    return 1;
}

/* A repeated indexed table keeps the immutable staging address it already uploaded in this frame. Its descriptor
   set can then match by content too. Frame staging survives submissions and ring growth until the slot is reused. */
static struct {
    u64 frame, offset;
    VkDevice device;
    VkBuffer buffer;
    u32 count, words[SH_INDEXED_TABLES * SNX_TEX_ARRAY];
} g_indexed_uniform[RC_SLOTS][VK_DRAW_STAGES][2];
u64 g_vk_itable_uploads, g_vk_itable_reused, g_vk_itable_bytes;
void vk_render_upload_cache_reset(void) { /* every slot's (RC_SLOTS) */
    for (u32 slot = 0; slot < RC_SLOTS; slot++)
        for (u32 stage = 0; stage < VK_DRAW_STAGES; stage++)
            for (u32 kind = 0; kind < 2; kind++) g_indexed_uniform[slot][stage][kind].frame = 0;
}
static int indexed_uniform(DescWrites* writes, VkDescriptorSet set, int stage, u32 binding,
                            const u32* words, u32 count) {
    u32 kind = binding == SNX_VKB_TEXMAP;
    if (stage < 0 || stage >= VK_DRAW_STAGES || !count || count > SH_INDEXED_TABLES * SNX_TEX_ARRAY) return 0;
    u64 frame = vk_frame_id() + 1;
    size_t bytes = (size_t)count * sizeof *words;
    if (g_indexed_uniform[t_rc][stage][kind].frame != frame || g_indexed_uniform[t_rc][stage][kind].device != g_vk.dev ||
        g_indexed_uniform[t_rc][stage][kind].count != count || memcmp(g_indexed_uniform[t_rc][stage][kind].words, words, bytes)) {
        VkBuffer buffer;
        u64 offset;
        u8* data = vk_stage(bytes, vk_stage_align(), &buffer, &offset);
        if (!data) return 0;
        memcpy(data, words, bytes);
        snx_le32_array(data, count);
        memcpy(g_indexed_uniform[t_rc][stage][kind].words, words, bytes);
        g_indexed_uniform[t_rc][stage][kind].buffer = buffer;
        g_indexed_uniform[t_rc][stage][kind].offset = offset;
        g_indexed_uniform[t_rc][stage][kind].count = count;
        g_indexed_uniform[t_rc][stage][kind].device = g_vk.dev;
        g_indexed_uniform[t_rc][stage][kind].frame = frame;
        g_vk_itable_uploads++;
        g_vk_itable_bytes += bytes;
    } else
        g_vk_itable_reused++;
    dw_buffer(writes, set, binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
              g_indexed_uniform[t_rc][stage][kind].buffer, g_indexed_uniform[t_rc][stage][kind].offset, bytes);
    return 1;
}

/* The elements of SNX_VKB_TEXARRAY (g_spirv_translate.tex_array of them), from an indexed texture slot: SNX_TEX_ARRAY
   handles from the slot's offset on, (1 << shift) bytes apart, or as many as the slot says, its stride apart. A handle
   past the constant buffer's size, or with a header or sampler index past its pool's limit (no texture on hardware
   either), reads as its kind's null texture. So does a texture of another kind than the slot's. Targets use snapshots
   refreshed after a draw changes them. Tables of different kinds share the binding, each element viewed as the kind of
   the table that names it: a handle that two kinds name has an element for each. */
static int tex_tables_set(const DsState* ds, int stage, const VkSh* s, const int* first, int count, Surf** rt, Surf* zt,
                          u32 n, VkImageLayout layout, DescWrites* d, VkDescriptorSet set) {
    /* each table's kind, named by the first table of that kind; a non-shadow kind's elements fill the depth binding
       with a shadow kind's null element */
    int kind_of[SH_INDEXED_TABLES] = {0};
    TexKind kinds[SH_INDEXED_TABLES];
    const TexKind* depth_fill = NULL;
    for (int table = 0; table < count; table++) {
        int k = 0;
        while (k < table &&
               !shader_same_indexed_kind(s->si.tex, s->si.tex_int_mask, s->si.tex_sint_mask, first[k], first[table]))
            k++;
        kind_of[table] = k;
        if (k < table) continue;
        if (!tex_kind_init(&kinds[table], &s->si, first[table])) return 0;
        if (!depth_fill && s->si.tex[first[table]].shadow) depth_fill = &kinds[table];
    }
    u32 handles[SNX_TEX_ARRAY] = {0};
    u8 element_kind[SNX_TEX_ARRAY] = {0}; /* the table that names the element's kind, 255 for a null element */
    u16 handle_slots[2 * SNX_TEX_ARRAY] = {0};
    u32 funcs[SNX_TEX_ARRAY] = {0};
    /* each element's entry: the null texture is given an entry only when an element needs it, so a table of
       SNX_TEX_ARRAY real handles fits (Amberlith's bindless suite samples 256) */
    u32 map[SH_INDEXED_TABLES * SNX_TEX_ARRAY]; /* every active table entry is assigned below */
    u32 used = 0;
    for (int table = 0; table < count; table++) {
        const ShTex* st = &s->si.tex[first[table]];
        TexKind* tk = &kinds[kind_of[table]];
        const ShTex* kind = &s->si.tex[first[kind_of[table]]];
        ShTex plain = *kind;
        plain.shadow = 0;
        u32 stride = st->stride ? st->stride : 1u << ((u32)st->flags >> 4), bank = st->bl_cbuf & 31;
        u32 elements = st->count ? st->count : SNX_TEX_ARRAY;
        DsCbBlock in = ds_cb_inline(ds, stage, bank);
        u64 cba = bank < 18 ? ds->bind.cb_addr[stage][bank] : 0;
        u32 size = in.bytes ? in.size : cba ? ds->bind.cb_size[stage][bank] : 0;
        if (!in.bytes && (size > 65536 || !size)) size = 65536;
        for (u32 k = 0; k < elements; k++) {
            u32 at = st->cbuf_off * 4 + k * stride;
            /* past the constant buffer: the null texture. A handle of 0 is header 0 with sampler 0, a texture like any
               other (Amberlith's bindless case samples it) */
            if ((!cba && !in.bytes) || at + 4 > size) {
                if (tk->id == TEX_NO_ENTRY) {
                    if (used == g_spirv_translate.tex_array) {
                        LOG_LIMIT(4, "vulkan: indexed texture tables exceed %u unique handles\n",
                                  g_spirv_translate.tex_array);
                        return 0;
                    }
                    tk->id = used++;
                    element_kind[tk->id] = 255;
                    d->table[tk->id] = tk->info;
                    if (depth_fill) {
                        d->depth_table[tk->id] = kind->shadow ? tk->depth : depth_fill->depth;
                        funcs[tk->id] = 11; /* LEQUAL and null depth */
                    }
                }
                map[table * SNX_TEX_ARRAY + k] = tk->id;
                continue;
            }
            u32 handle = in.bytes ? ds_inline_word(in, at) : gmem_r32(cba + at);
            /* Small tables keep their cheap linear hits. Beyond eight entries a slot index avoids the scan of all
               earlier handles; measured against 1-, 16- and 256-key synthetic tables. */
            u32 id = vk_indexed_handle_find(handle_slots, SNX_TEX_ARRAY, handles, element_kind, used, handle,
                                            (u8)kind_of[table], 8);
            if (id == used) {
                if (used == g_spirv_translate.tex_array) {
                    LOG_LIMIT(4, "vulkan: indexed texture tables exceed %u unique handles\n",
                              g_spirv_translate.tex_array);
                    return 0;
                }
                handles[id] = handle;
                element_kind[id] = (u8)kind_of[table];
                used++;
                TexRes x = {0};
                VkImageView view = VK_NULL_HANDLE;
                if ((handle & 0xFFFFF) <= ds->bind.tex_max && ((handle >> 20) & 0xFFF) <= ds->bind.smp_max) {
                    tex_resolve(ds, handle, &x);
                    x.t = capture_sample(x.t);
                    if (x.t && !!(kind->flags & 2) == !!x.t->msaa && (!kind->shadow || !x.t->f.is_int)) {
                        if (is_target(x.t, rt, zt, n)) {
                            /* An indexed handle needs the same pre-draw contents as a directly bound texture.
                               Snapshot each resolved target; rt_crop reuses a copy until its draw generation changes. */
                            Surf* snapshot = vk_rt_snapshot(x.t, 1);
                            if (snapshot != x.t) {
                                x.t = snapshot;
                                g_vk_rt_copies++;
                                view = vk_tex_bind_view(x.t, tk->want, x.tic, x.tsc, tk->num);
                            }
                        } else
                            view = vk_tex_bind_view(x.t, tk->want, x.tic, x.tsc, tk->num);
                    }
                }
                funcs[id] = x.have && (x.tsc[0] >> 9 & 1) ? (x.tsc[0] >> 10) & 7 : 3;
                int depth = kind->shadow && (!view || x.t->f.depth);
                if (depth) funcs[id] |= 8;
                if (view)
                    vk_surf_use(vk_cmd(), x.t, layout, VK_SAMPLED_STAGES, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                else {
                    view = tk->none;
                    const u64 tic_at = ds->bind.tex_pool + (handle & 0xFFFFF) * 32ull;
                    if (x.have && !x.t && vk_tic_names_none(x.tic)) {
                        if (vk_null_header_first(tic_at))
                            LOG("vulkan: an indexed texture of stage %d (bank %u handle %08x) names %s at %llx (word 0 "
                                "%08x): it reads the null texture, %s, and the draw goes on\n",
                                stage, bank, handle,
                                vk_tic_empty(x.tic) ? "an empty header" : "a header of no Vulkan format",
                                (unsigned long long)tic_at, x.tic[0],
                                kind->shadow ? "a depth of 1.0 to compare" : "zeros");
                    } else if (handle) /* an unused entry holds 0: a handle that names nothing else is the black-texture
                                          signal */
                        LOG_LIMIT(4, "vulkan: indexed texture reads the null texture (bank %u handle %08x)\n", bank,
                                  handle);
                }
                VkImageView color_view = depth ? tk->none : view;
                VkSampler smp = vk_tex_bind_sampler(x.tsc, x.tic, &plain, tk->num, color_view != tk->none ? x.t : NULL,
                                                    tk->want, 0);
                if (!smp) return 0;
                d->table[id] = (VkDescriptorImageInfo){
                    smp, color_view, color_view == tk->none ? VK_LAYOUT(SHADER_READ_ONLY_OPTIMAL) : layout};
                if (kind->shadow) {
                    VkImageView depth_view = depth && view != tk->none ? view : tk->depth.imageView;
                    if (depth_view != tk->depth.imageView && !g_settings.shadows) shadow_map_sampled(x.t);
                    VkSampler compare = vk_tex_bind_sampler(
                        x.tsc, x.tic, kind, 0, depth_view != tk->depth.imageView ? x.t : NULL, tk->want, 0);
                    if (!compare) return 0;
                    d->depth_table[id] = (VkDescriptorImageInfo){
                        compare, depth_view,
                        depth_view == tk->depth.imageView ? VK_LAYOUT(SHADER_READ_ONLY_OPTIMAL) : layout};
                } else if (depth_fill)
                    d->depth_table[id] = depth_fill->depth;
            }
            map[table * SNX_TEX_ARRAY + k] = id;
        }
    }
    /* the first kind's null texture in every entry left: the binding is read whole */
    for (u32 k = used; k < g_spirv_translate.tex_array; k++) {
        d->table[k] = kinds[0].info;
        if (depth_fill) {
            d->depth_table[k] = depth_fill->depth;
            funcs[k] = 11; /* LEQUAL and null depth */
        }
    }
    VkWriteDescriptorSet* w = &d->w[d->n++];
    *w = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                .dstSet = set,
                                .dstBinding = SNX_VKB_TEXARRAY,
                                .descriptorCount = g_spirv_translate.tex_array,
                                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                .pImageInfo = d->table};
    if (depth_fill) {
        VkWriteDescriptorSet* depth_write = &d->w[d->n++];
        *depth_write = *w;
        depth_write->dstBinding = SNX_VKB_TEXDEPTH;
        depth_write->pImageInfo = d->depth_table;
        if (!indexed_uniform(d, set, stage, SNX_VKB_TEXFUNCS, funcs, SNX_TEX_ARRAY)) return 0;
    }
    if (count) {
        if (!indexed_uniform(d, set, stage, SNX_VKB_TEXMAP, map, (u32)count * SNX_TEX_ARRAY)) return 0;
    }
    return 1;
}

/* the inline constant buffer writes that the renderer keeps are alone over [gva, gva + len) (cbver.c): gmem_read
   reads their version there, and a need of the range, which lands them, is not asked. Each draw's need of its global
   buffer descriptors landed the entries over bank 0 before */
static int cbv_alone_at(u64 gva, u64 len) {
    u64 cpu = 0;
    return atomic_load_explicit(&g_cbv_any, memory_order_relaxed) && gmmu_run(gva, len, &cpu) == len &&
           vk_cbv_alone(gva, cpu, len);
}
/* the words of global buffer desc's descriptor (SH_GBUF_*) into v: NVN's descriptors in cbuf 0 (the address and the
   size), or one of the program's own constant buffers (a bare address) */
static void gbuf_words(const DsState* ds, int stage, u32 desc, u32 v[3]) {
    DsCbBlock in = ds_cb_inline(ds, stage, SH_GBUF_BANK(desc));
    u64 cb = in.bytes ? 0 : ds->bind.cb_addr[stage][SH_GBUF_BANK(desc)];
    if (cb && SH_GBUF_BANK(desc) && !cbv_alone_at(cb + SH_GBUF_OFFSET(desc), 8))
        vk_buf_mem_need(cb + SH_GBUF_OFFSET(desc), 8);
    if (cb) { /* words of a constant buffer, not a header: a pending write there is waited for */
        gmem_read(cb + SH_GBUF_OFFSET(desc), v, SH_GBUF_BANK(desc) ? 8 : 12);
        snx_le32_array(v, SH_GBUF_BANK(desc) ? 2 : 3);
    }
    for (u32 w = 0; in.bytes && w < (SH_GBUF_BANK(desc) ? 2u : 3u); w++)
        v[w] = ds_inline_word(in, SH_GBUF_OFFSET(desc) + 4 * w);
}
/* The windows of the pointer table in the storage buffer whose descriptor is parent (SH_GBUF_TABLE_SSBO), as many as
   the program has for it: the buffer's words, read from guest memory (its first 1 MiB, where a pending write is
   waited for), are the pointers, and each window binds ShaderInfo.table_reach bytes past those in it. Two runs are
   joined only where the memory between them is all mapped: a draw's window is copied as one range. One game's reset
   of its terrain's records reads 1485 of the 15000 pointers in its table, which only the first 4 KiB held 512 of */
#define TABLE_SSBO_MAX (1u << 20)
static void table_ssbo_windows(const DsState* ds, const VkSh* sh, int stage, u32 parent, u64* base, u32* len) {
    u32 windows = 0, v[3] = {0, 0, 0};
    for (int i = 0; i < sh->si.ngbuf && i < 16; i++)
        windows += SH_GBUF_TABLE_SSBO(sh->si.gbuf_cbuf_off[i]) && SH_GBUF_PARENT(sh->si.gbuf_cbuf_off[i]) == parent;
    if (windows > SH_GBUF_TABLE_MAX) windows = SH_GBUF_TABLE_MAX;
    u64 addr = 0;
    gbuf_words(ds, stage, parent, v);
    u32 bytes = vk_gbuf_desc(sh->stage, parent, v, &addr) & ~7u, n = 0;
    if (bytes > TABLE_SSBO_MAX) bytes = TABLE_SSBO_MAX;
    /* the words read into a buffer kept from draw to draw (draws hold vk_lock), through gmem_read, which takes the
       table's runs of guest memory wherever they are and reads what isn't mapped as zero */
    static u64* words_slot[RC_SLOTS];
    static u32 words_size_slot[RC_SLOTS];
    u64** const words_at = &words_slot[t_rc]; /* this thread's */
    u32* const words_size_at = &words_size_slot[t_rc];
    if (addr && bytes > (*words_size_at)) {
        u64* grown = realloc((*words_at), bytes);
        if (grown) (*words_at) = grown, (*words_size_at) = bytes;
    }
    if (addr && bytes && bytes <= (*words_size_at)) {
        vk_buf_mem_need(addr, bytes);
        gmem_read(addr, (*words_at), bytes);
        for (n = 0; n < bytes / 8; n++) (*words_at)[n] = snx_ld_le64((*words_at) + n);
    }
    u32 runs = vk_pointer_windows((*words_at), n, windows, sh->si.table_reach, 1, base, len);
    if (runs)
        LOG_LIMIT(1,
                  "vulkan: a program's pointer table in memory has %u runs of mapped memory that its %u windows can't "
                  "hold: the pointers in the others reach nothing\n",
                  runs, windows);
}
/* the global memory each stage of the draw reads or writes, sh[] by stage (vertex, the tessellation stages, geometry,
   fragment) */
static void draw_storage_read(const DsState* ds, VkDrawStorage* draw, VkSh* const sh[VK_DRAW_STAGES]) {
    /* the counts, the maps and the fetch records here, each buffer as its stage counts it below: the buffers past a
       stage's count are never read. With draw_state_check=1 they hold a pattern, so a reader past a count shows */
    if (g_settings.draw_state_check) memset(draw, 0xA5, sizeof *draw);
    memset(draw, 0, offsetof(VkDrawStorage, b));
    for (int s = 0; s < VK_DRAW_STAGES; s++) {
        if (!sh[s]) continue;
        int stage = s;
        u64 cb0 = ds_cb_inline(ds, stage, 0).bytes ? 0 : ds->bind.cb_addr[stage][0];
        draw->n[s] = sh[s]->si.ngbuf < 16 ? sh[s]->si.ngbuf : 16;
        if (cb0 && draw->n[s] && !cbv_alone_at(cb0, 0x610)) vk_buf_mem_need(cb0, 0x610);
        u32 table = 0; /* the parent + 1 whose windows tw_ holds */
        u64 tw_base[SH_GBUF_TABLE_MAX];
        u32 tw_len[SH_GBUF_TABLE_MAX];
        for (int i = 0; i < draw->n[s]; i++) {
            VkDrawGbuf* b = &draw->b[s][i];
            *b = (VkDrawGbuf){0};
            u32 v[3] = {0, 0, 0}, desc = sh[s]->si.gbuf_cbuf_off[i];
            b->writable = (sh[s]->si.gbuf_wmask >> i) & 1;
            if (SH_GBUF_TABLE_SSBO(desc)) { /* a window of a pointer table in memory, its base in SNX_VKB_MBASE */
                if (table != SH_GBUF_PARENT(desc) + 1) {
                    table_ssbo_windows(ds, sh[s], stage, SH_GBUF_PARENT(desc), tw_base, tw_len);
                    table = SH_GBUF_PARENT(desc) + 1;
                }
                b->addr = tw_base[SH_GBUF_TABLE_WINDOW(desc)];
                b->size = (tw_len[SH_GBUF_TABLE_WINDOW(desc)] + 3) & ~3u;
                b->bare = 1;
                continue;
            }
            /* the constant buffer holding the address (SH_GBUF_*): NVN's descriptors in cbuf 0, or one of the
               program's own. An indirect buffer's is its parent's, which vk_gbuf_desc follows to the pointer, and it
               takes the memory mapped from there, as a bare address does */
            gbuf_words(ds, stage, desc, v);
            b->size = vk_gbuf_desc(sh[s]->stage, desc, v, &b->addr);
            b->bare = SH_GBUF_BANK(desc) != 0 || SH_GBUF_INDIRECT(desc);
        }
    }
}

/* a stage's descriptor set: constant buffers, storage buffers, textures. *zt_ro is set when it samples the depth
   target, which the pass then binds read-only. *fb gathers the color slots it samples in place, which the pass then
   binds in the feedback-loop layout (feedback_order): the fragment stage's, NULL for the others, which sample a copy.
   res: textures fs_key resolved for this stage, or NULL */
/* A stage's descriptor set by its contents: the same writes (buffers, offsets, ranges, views, samplers, layouts) in
   the same layout reuse the set made for them earlier in the frame, which still holds them (its pool is reset when the
   frame slot comes round again, and what it names is destroyed no earlier: vk_defer_*). One game allocated and wrote
   13,400 sets a frame, two a draw, much of it the same textures again. A 128-bit content hash stands for the
   contents */
u64 g_vk_dset_new, g_vk_dset_reused;
typedef struct {
    _Atomic u64 h1, h2, frame;
    _Atomic(VkDescriptorSet) set;
} DescSetEntry;
/* an entry of this thread's slot */
static void dset_put(DescSetEntry* e, u64 h1, u64 h2, u64 frame, VkDescriptorSet set) {
    atomic_store_explicit(&e->h1, h1, memory_order_relaxed);
    atomic_store_explicit(&e->h2, h2, memory_order_relaxed);
    atomic_store_explicit(&e->frame, frame, memory_order_relaxed);
    atomic_store_explicit(&e->set, set, memory_order_relaxed);
}
/* Each stage's last set and the key of its writes (vk_descriptor_key), in the frame and (with heaps) the descriptor
   heaps' epoch it was made in: a draw whose writes are the same, word for word, takes it with no hash and no lookup in
   the cache, as the draws of one material in a row do. A key longer than key holds isn't kept */
static struct {
    struct {
        u64 frame, heaps;
        size_t n;
        VkDescriptorSet set;
        u64 key[512];
    } last[2 * DS_GFX_STAGES]; /* with split sets, each stage's texture set past them (stage_set_) */
} g_dset[RC_SLOTS];
/* For the statistics (the GPU plan's M3b): of the new sets, those whose writes equal a set's made in the same frame but
   for the offsets of their buffers, which dynamic offsets would take from the set (VK_DESCRIPTOR_TYPE_*_DYNAMIC): a
   table of the frame's keys with the buffers' offsets zeroed, written over as the cache is */
/* and by stage set and binding (g_dset_moved), the buffer writes of new sets whose offset differs from that binding's
   last one, with its type: which bindings dynamic offsets would have to cover */
static void dset_moved_note(int stage, const VkWriteDescriptorSet* w, u32 count) {
    static u64 last[2 * DS_GFX_STAGES][DSET_BIND_MAX];
    if ((u32)stage >= 2 * DS_GFX_STAGES) return;
    for (u32 i = 0; i < count; i++) {
        if (!w[i].pBufferInfo || w[i].descriptorCount != 1 || w[i].dstBinding >= DSET_BIND_MAX) continue;
        u64 off = w[i].pBufferInfo[0].offset;
        if (last[stage][w[i].dstBinding] != off) {
            g_dset_moved[stage][w[i].dstBinding]++;
            g_dset_moved_type[stage][w[i].dstBinding] = (u32)w[i].descriptorType;
        }
        last[stage][w[i].dstBinding] = off;
    }
}
static void dset_offset_note(u64* key, size_t words, const VkWriteDescriptorSet* w, u32 count, u64 frame) {
    static struct {
        u64 h, frame;
    } seen[1u << 14];
    size_t n = 1; /* the layout's word, then each write as vk_descriptor_key puts it */
    for (u32 i = 0; i < count; i++) {
        const VkBufferViewCreateInfo* view = w[i].pNext;
        int address = w[i].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER && w[i].descriptorCount == 1 &&
                      !w[i].pBufferInfo && !w[i].pImageInfo && view &&
                      view->sType == VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO && !view->pNext;
        n += 2;
        if (address) {
            n += 4;
            continue;
        }
        for (u32 j = 0; j < w[i].descriptorCount; j++, n += 3)
            if (w[i].pBufferInfo && n + 1 < words) key[n + 1] = 0;
    }
    u64 hash[2];
    vk_hash128(key, words * sizeof *key, hash);
    u32 slot = (u32)(hash[0] >> 50);
    if (seen[slot].frame == frame && seen[slot].h == hash[1])
        g_dset_offset_only++;
    else
        seen[slot].h = hash[1], seen[slot].frame = frame;
}
/* draw_slots=3: the stage's last set by its writes' fields, with no key built (desc_set_cached_'s key took about 38 ns
   of a draw in one game's world). The fields of each write as they were when the set was found: binding, type,
   count, and each element's buffer, offset and range or sampler, view and layout */
#define DFIELD_WORDS (4 * (SNX_VKB_END + 2 * SNX_TEX_ARRAY) + 8)
static struct {
    VkDescriptorSetLayout layout;
    VkDescriptorSet set;
    u64 frame, heaps, cb_addr;
    u32 n, ok;
    u64 w[DFIELD_WORDS];
} g_dfield[RC_SLOTS][2 * DS_GFX_STAGES];
/* whether the writes' fields are f's (put 0) or put them into f (put 1): 0 where they differ or don't fit */
static int dfield_walk(u64* f, u32* n, const VkWriteDescriptorSet* w, u32 nw, int put) {
    u32 at = 0;
    for (u32 i = 0; i < nw; i++) {
        const u64 head = (u64)w[i].dstBinding << 32 | (u64)w[i].descriptorType << 8 | w[i].dstArrayElement;
        if (at + 2 + 3 * (u64)w[i].descriptorCount > DFIELD_WORDS) return 0;
        if (put) {
            f[at] = head;
            f[at + 1] = w[i].descriptorCount;
        } else if (at + 2 > *n || f[at] != head || f[at + 1] != w[i].descriptorCount)
            return 0;
        at += 2;
        for (u32 j = 0; j < w[i].descriptorCount; j++, at += 3) {
            u64 e[3];
            if (w[i].pBufferInfo)
                e[0] = (u64)(uintptr_t)w[i].pBufferInfo[j].buffer, e[1] = w[i].pBufferInfo[j].offset,
                e[2] = w[i].pBufferInfo[j].range;
            else if (w[i].pImageInfo)
                e[0] = (u64)(uintptr_t)w[i].pImageInfo[j].sampler, e[1] = (u64)(uintptr_t)w[i].pImageInfo[j].imageView,
                e[2] = (u64)w[i].pImageInfo[j].imageLayout | 1ull << 40;
            else if (w[i].pTexelBufferView)
                e[0] = (u64)(uintptr_t)w[i].pTexelBufferView[j], e[1] = 2, e[2] = 0;
            else
                return 0;
            if (put)
                f[at] = e[0], f[at + 1] = e[1], f[at + 2] = e[2];
            else if (at + 3 > *n || f[at] != e[0] || f[at + 1] != e[1] || f[at + 2] != e[2])
                return 0;
        }
    }
    if (put)
        *n = at;
    else if (at != *n)
        return 0;
    return 1;
}
static VkDescriptorSet desc_set_cached_(VkDescriptorSetLayout layout, DescWrites* d, int stage) {
    /* Two ways share one cache line on 64-bit hosts. A collision need not discard a live descriptor set.
       Both ways remain scoped to the frame whose pools and resources keep the sets alive, and to the forgets of
       objects (vk_descriptor_heaps_forgets): a guest memory import destroyed in the middle of a frame (uma.c) let a
       new import of the same handle take the old one's set, whose descriptor named the unmapped memory, and lavapipe
       read it from the CPU and faulted */
    static DescSetEntry cache[RC_SLOTS][1u << 14][2]; /* by the slot of the thread that makes the draw */
    /* Two indexed image arrays and otherwise at most one element per write. Serialize only initialized fields,
       then hash them with the SIMD dispatcher instead of two serial multiply chains for every descriptor. */
    /* draw_slots=3: the stage's last set where every write's fields are the same, with no key built */
    const int fields = g_settings.draw_slots >= 3 && !vk_heaps() && !g_vk.has_descriptor_buffers &&
                       (u32)stage < 2 * DS_GFX_STAGES;
    const u64 fmode = vk_heaps() ? 2 : g_vk.has_descriptor_buffers ? 1 : 0;
    const u64 fframe = (((vk_frame_id() + 1) << 2) | fmode) ^ vk_descriptor_heaps_forgets() * VK_FIB_MULT;
    __typeof__(g_dfield[0][0])* df = fields ? &g_dfield[t_rc][stage] : NULL;
    VkDescriptorSet by_fields = VK_NULL_HANDLE;
    if (df && df->ok && df->layout == layout && df->frame == fframe && df->cb_addr == d->cb_addr &&
        dfield_walk(df->w, &df->n, d->w, d->n, 0)) {
        by_fields = df->set;
        g_slot_n[SLOT_SET_FIELDS]++;
        if (!g_settings.draw_state_check) {
            g_vk_dset_reused++;
            g_stats.n.sets_last++;
            return by_fields;
        }
    } else if (df)
        g_slot_n[SLOT_SET_KEYED]++;
    u64 key[VK_DESCRIPTOR_KEY_WORDS(SNX_VKB_END, SNX_VKB_END + 2 * SNX_TEX_ARRAY) + 1];
    const u64 tk = g_ph.in_sets ? ph_now() : 0;
    size_t words = vk_descriptor_key(key, layout, d->w, d->n);
    if (tk) g_ph.lk[6] += ph_now() - tk; /* the key's build alone */
    key[words++] = d->cb_addr; /* the same writes give a table of other words where other slots go by address */
    const u64 mode = fmode;
    const u64 frame = fframe;
    u64 heaps = vk_heaps() ? vk_descriptor_heaps_epoch() : 0; /* it moves at each draw without heaps */
    int keep = (u32)stage < 2 * DS_GFX_STAGES && words <= sizeof g_dset[t_rc].last[0].key / sizeof *key;
    if (keep && g_dset[t_rc].last[stage].frame == frame && g_dset[t_rc].last[stage].heaps == heaps &&
        g_dset[t_rc].last[stage].n == words && !memcmp(g_dset[t_rc].last[stage].key, key, words * sizeof *key)) {
        g_vk_dset_reused++;
        g_stats.n.sets_last++;
        return g_dset[t_rc].last[stage].set;
    }
    u64 hash[2];
    vk_hash128(key, words * sizeof *key, hash);
    /* with sets, the renderer thread's last from frame to frame (vk_rec_lasting_find), as the tables do: asked first,
       as most sets are one of them. The frame's cache keeps the rest */
    const int lasting = !g_vk.has_descriptor_buffers && !vk_heaps();
    VkDescriptorSet set = lasting ? vk_rec_lasting_find(layout, hash) : VK_NULL_HANDLE;
    if (set) {
        g_vk_dset_reused++;
        goto found;
    }
    DescSetEntry* bucket = cache[t_rc][hash[0] >> 50];
    /* this thread's own entries, which only it writes */
#define DSE(i, f) atomic_load_explicit(&bucket[i].f, memory_order_relaxed)
    for (u32 i = 0; i < 2 && !set; i++)
        if (DSE(i, frame) == frame && DSE(i, h1) == hash[0] && DSE(i, h2) == hash[1]) {
            g_vk_dset_reused++;
            set = DSE(i, set);
        }
    if (!set) {
        /* for the statistics (the GPU plan's M3c): a set an earlier frame made with these writes */
        for (u32 i = 0; i < 2 && g_settings.draw_timing; i++)
            if (DSE(i, frame) != frame && DSE(i, h1) == hash[0] && DSE(i, h2) == hash[1]) {
                g_dset_earlier[(u32)stage >= DS_GFX_STAGES]++;
                break;
            }
        g_dset_new_kind[(u32)stage >= DS_GFX_STAGES]++;
        DescSetEntry* e = DSE(0, frame) != frame   ? &bucket[0]
                          : DSE(1, frame) != frame ? &bucket[1]
                                                   : &bucket[hash[1] >> 63];
#undef DSE
        /* the renderer thread's tables can last from frame to frame (vk_descriptors_write_lasting) */
        set = g_vk.has_descriptor_buffers && !vk_heaps()
                  ? vk_descriptors_write_lasting(layout, d->n, d->w, d->cb_addr, hash)
              : (g_vk.has_descriptor_buffers || vk_heaps()) ? vk_descriptors_write(layout, d->n, d->w, d->cb_addr)
              : lasting                                       ? vk_rec_lasting_make(layout, d->n, d->w, hash)
                                                              : VK_NULL_HANDLE;
        /* a set that lasts is found there */
        const int put = !set || !lasting;
        if (!set && !g_vk.has_descriptor_buffers && !vk_heaps()) set = vk_rec_new_set(layout, d->n, d->w);
        if (!set) return VK_NULL_HANDLE;
        g_vk_dset_new++;
        if (put) dset_put(e, hash[0], hash[1], frame, set);
        /* the statistics of new sets, with draw_timing alone: a hash of the key and a table of 256 KiB for each new
           set, about 1,800 a present in one game's world */
        if (g_settings.draw_timing) {
            dset_moved_note(stage, d->w, d->n);
            dset_offset_note(key, words, d->w, d->n, frame); /* last: it zeroes the key's offsets */
        }
    }
found:
    if (keep) {
        g_dset[t_rc].last[stage].frame = frame;
        g_dset[t_rc].last[stage].heaps = heaps;
        g_dset[t_rc].last[stage].n = words;
        g_dset[t_rc].last[stage].set = set;
        memcpy(g_dset[t_rc].last[stage].key, key, words * sizeof *key);
    }
    return set;
}
static VkDescriptorSet desc_set_cached(VkDescriptorSetLayout layout, DescWrites* d, int stage) {
    const u64 t0 = g_ph.in_sets ? ph_now() : 0;
    const VkDescriptorSet had = (u32)stage < 2 * DS_GFX_STAGES && g_dfield[t_rc][stage].ok ? g_dfield[t_rc][stage].set
                                                                                         : VK_NULL_HANDLE;
    const u64 fields0 = g_slot_n[SLOT_SET_FIELDS];
    VkDescriptorSet r = desc_set_cached_(layout, d, stage);
    /* the fields of the writes the set was found for, unless they matched (then they are the stored ones) */
    if (g_settings.draw_slots >= 3 && !vk_heaps() && !g_vk.has_descriptor_buffers && (u32)stage < 2 * DS_GFX_STAGES) {
        __typeof__(g_dfield[0][0])* df = &g_dfield[t_rc][stage];
        const int matched = g_slot_n[SLOT_SET_FIELDS] != fields0;
        if (matched && g_settings.draw_state_check && r != had) slot_wrong("stage set by its writes' fields");
        if (!matched || r != df->set) {
            const u64 mode = vk_heaps() ? 2 : g_vk.has_descriptor_buffers ? 1 : 0;
            df->ok = r && dfield_walk(df->w, &df->n, d->w, d->n, 1);
            df->layout = layout;
            df->set = r;
            df->cb_addr = d->cb_addr;
            df->frame = (((vk_frame_id() + 1) << 2) | mode) ^ vk_descriptor_heaps_forgets() * VK_FIB_MULT;
        }
    }
    if (t0) g_ph.lk[4] += ph_now() - t0;
    return r;
}
/* The fragment program's texture slots a draw samples at the own pixel's centre by where its vertex stage puts the
   generic they are sampled at (ShaderInfo.tex_screen_mask, tex_uv_mask), and the draw's viewport, which has to cover a
   slot's target for it (screen_covers) */
typedef struct {
    VkViewport vp;
    u64 slots;
} ScreenSlots;
/* A stage set's textures part, kept for the stage's next set on the same thread (stage_set_). In one game's town 72%
   of the parts had the same inputs as the stage's last one, at about 170 ns each, 0.7 ms a present on the renderer
   thread, and the same inputs always gave the same output. The key holds what the part reads: the program, the
   bindings, each slot's handle, the draw's targets, the frame and the submission, and the stamps of the GPU-side
   writes, the surfaces and the CPU's write epochs that the texture lookups check (tex_resolve). A part is kept only
   where each slot took the plain path (a view of the texture, not of a target of the draw, a copy or the null
   view). The views and samplers live past the frame (vk_defer_image), so they hold while the frame does. A skip
   writes the descriptors and the table's words again and does what the part did to its textures: their layout uses
   (vk_surf_use), the scaled bits and the breakpoint notes */
typedef struct {
    u64 key; /* 0: none */
    u64 drawn;     /* the key of the part that the stage's last set took or kept, 0 where it did neither (cont_keep) */
    u64 fixed;     /* the part of the key that a draw's bindings do not move (tex_part_fixed) */
    int mapped;    /* its program reads the pool map: the map's generation is in the key */
    int map_state; /* the draw's map as the key read it (g_map_draw.state) */
    /* draw_timing: the inputs and handles of the stage's last key, to tell which moved (VkDrawCounts.part_made) */
    u64 in[VK_PART_INS], in_fixed;
    u32 in_hs[SH_MAXTEX];
    int in_nt;
    u32 nw, nuse, nbp, nt;
    u64 scaled[2]; /* the bits the part added to scaled */
    u32 wbind[SH_MAXTEX];
    VkDescriptorImageInfo wii[SH_MAXTEX];
    Surf* use[SH_MAXTEX];
    VkImageLayout use_layout[SH_MAXTEX];
    VkImage use_img[SH_MAXTEX]; /* each used texture's image and lowest level as the part saw them */
    u32 use_lod[SH_MAXTEX];
    u32 slot[SH_MAXTEX]; /* each used texture's slot */
    u32 surf_epoch; /* g_vk_surf_epoch in the key */
    /* the GPU-side writes: gpu_mem_generation() when the part was made, or when its headers and textures were last
       found unwritten since (tex_part_held), and the pools its handles index, to ask the headers' pages */
    u64 gw, tex_pool, smp_pool;
    u64 plain; /* the slots with a handle of their own: an indexed slot's textures are no part of the part */
    u32 smp_mode;
    Surf* bp[2 * SH_MAXTEX]; /* each slot's resolved texture and bound one */
    u32 words[SH_MAXTEX];
    /* with the pool map: the own bits the part set and cleared in the draw's block, the slots its
       takes touched, and why each slot took its way (vk_pool_gpu_count) */
    u64 own_set, own_clr;
    u32 ntake, nwhy;
    u32 take[SH_MAXTEX];
    u8 why[SH_MAXTEX];
} TexPart;
#define TEX_PART_SLOTS 1024
static TexPart g_tex_part[RC_SLOTS][TEX_PART_SLOTS];
static TexPart* g_tex_part_last[RC_SLOTS][DS_GFX_STAGES];
static TexPart g_tex_part_was[RC_SLOTS];
static u32 g_fs_part_miss[RC_SLOTS], g_fs_part_probe[RC_SLOTS];
/* the part of a textures part's key that a draw's bindings do not move: the program and its stage, the draw's targets,
   and how the set takes the textures (uses: layouts for sampled images, feedback and scaled bits asked for; words:
   through the texture table, and with a record of the words alone; mapped: through the pool map) */
static u64 tex_part_fixed(const VkSh* s, int stage, Surf* const* rt, Surf* zt, u32 n, u32 uses, u32 words, int mapped) {
    const u64 in[] = {(u64)(uintptr_t)s, (u64)stage, (u64)(uintptr_t)zt, (u64)n << 8 | uses, words, (u64)mapped};
    u64 key = SNX_FNV_BASIS;
    for (u32 k = 0; k < sizeof in / sizeof in[0]; k++) key = snx_fnv_step(key, in[k]);
    for (u32 j = 0; j < n; j++) key = snx_fnv_step(key, (u64)(uintptr_t)rt[j]);
    return key;
}
/* a textures part's key: fixed (tex_part_fixed), and what the part reads of the draw: the bindings, each slot's
   handle (hs, 0 for an indexed slot), the draw's map as the stage found it (map_state: g_map_draw.state), the frame
   and the submission, and the stamps of the surfaces (epoch, as the caller read it) and the CPU's write epochs that
   the texture lookups check. Not the GPU-side writes: the count of them all moves with each constant buffer upload,
   tens of thousands a present, and on one device that made 3 parts of 4 again. tex_part_held asks them of the
   part's own pages. Never 0 */
/* draw_timing: what made a stage's part be made in full (VkDrawCounts.part_made), the inputs of its key in order and
   then what is no input, and the slot that kept a part from being one to keep (part_slot) */
static const char* const g_tex_part_made[VK_PART_N] = {"the draw state",
                                                       "the texture pool",
                                                       "the sampler pool",
                                                       "the pools' sizes",
                                                       "the texture bank or sampler mode",
                                                       "a GPU-side write over its headers or textures",
                                                       "a result added",
                                                       "a write in place",
                                                       "a storage image",
                                                       "the surface table",
                                                       "a write epoch",
                                                       "a target taken",
                                                       "the present",
                                                       "the frame",
                                                       "the submission",
                                                       "the map's state",
                                                       "the map's generation",
                                                       "the program, the stage or the targets",
                                                       "a handle",
                                                       "no part before it",
                                                       "the part before it had a slot that keeps none",
                                                       "the same key and a texture of it with a check of its own"};
static const char* const g_tex_part_slot[VK_PART_SLOT_N] = {
    "another path than the plain one (a target of the draw, a save, a scaled or placed texture)",
    "no view",
    "a target of another size",
    "a flagged slot",
    "the depth target read only",
    "a texture over another",
    "a resolve with no memo",
    "a slot the map learns"};
static void tex_part_inputs(const DsState* ds, int mapped, int map_state, u32 epoch, u64 in[VK_PART_INS]) {
    const u64 now[VK_PART_INS] = {(u64)(uintptr_t)ds,
                                  ds->bind.tex_pool,
                                  ds->bind.smp_pool,
                                  (u64)ds->bind.tex_max << 32 | ds->bind.smp_max,
                                  (u64)ds->bind.tex_bank << 8 | ds->bind.smp_mode,
                                  0, /* the GPU-side writes: asked of the part's own pages (tex_part_held) */
                                  atomic_load_explicit(&g_pend_any.adds, memory_order_acquire),
                                  vk_uma_writes(),
                                  vk_gfx_image_adds(),
                                  epoch,
                                  vk_ww_epoch(),
                                  vk_rt_take_gen(),
                                  g_vk_present,
                                  vk_frame_id(),
                                  vk_submit_number(),
                                  (u64)(u32)map_state,
                                  mapped ? vk_pool_gpu_gen() : 0};
    memcpy(in, now, sizeof now);
}
static u64 tex_part_key(u64 fixed, const u64 in[VK_PART_INS], const u32* hs, int nt) {
    u64 key = fixed;
    for (u32 k = 0; k < VK_PART_INS; k++) key = snx_fnv_step(key, in[k]);
    for (int i = 0; i < nt; i++) key = snx_fnv_step(key, hs[i]);
    return key | 1;
}
/* whether tp, the stage's kept part, holds for a draw whose part has this key and nt slots: each of its textures
   needs no check of its own (tex_resolve's tex_quiet_now, a target's layout) and keeps its image and lowest level (a
   shed of device memory, vk_tex_coarser, changes them and moves no stamp of the key). res, hs: the fragment stage's
   slots as fs_key resolved them for this draw, NULL for a stage before it. Where it holds, its textures are noted read
   and used as the part's lookups did */
/* whether a GPU-side write came over tp's pages since tp->gw: each slot's texture and sampler headers, by its handle
   in hs, and each texture's memory. Elsewhere the writes leave the part as it is, and its stamp moves to now */
static int tex_part_written(TexPart* tp, int nt, const u32* hs) {
    const u64 now = gpu_mem_generation(); /* before the asks: a write during them is newer than the stamp */
    if (now == tp->gw) return 0;
    const u64 since = tp->gw;
    for (int i = 0; i < nt; i++) {
        const u64 tic = hs[i] & 0xFFFFFu, own = hs[i] >> 20 & 0xFFFu, tsc = tp->smp_mode ? tic : own;
        if (!(tp->plain >> i & 1)) continue;
        if (gpu_mem_dirty_since(since, tp->tex_pool + tic * 32, 32) ||
            gpu_mem_dirty_since(since, tp->smp_pool + tsc * 32, 32) ||
            (tsc != own && gpu_mem_dirty_since(since, tp->smp_pool + own * 32, 32)))
            return 1;
    }
    for (u32 k = 0; k < tp->nbp; k++) {
        const Surf* b = tp->bp[k];
        if (b && !(b->gva >> 63) && gpu_mem_dirty_since(since, b->gva, b->is_rt ? vk_surf_guest_size(b) : b->size))
            return 1;
    }
    tp->gw = now;
    return 0;
}
/* set where tex_part_held found a GPU-side write over the part's pages: its row of what made a part again */
static _Thread_local int t_tex_part_written;
static int tex_part_held(TexPart* tp, u64 key, int nt, const TexRes* res, const u32* hs) {
    t_tex_part_written = 0;
    if (tp->key != key || tp->nt != (u32)nt) return 0;
    if (tex_part_written(tp, nt, hs)) {
        t_tex_part_written = 1;
        return 0;
    }
    /* the surface table as the key read it before the lock: no Surf of the part made or freed since */
    int held = atomic_load_explicit(&g_vk_surf_epoch, memory_order_relaxed) == tp->surf_epoch;
    /* a target's read check, as its lookup makes it (tex_resolve), before the checks that it can change */
    for (u32 k = 0; k < tp->nbp && held; k++)
        if (tp->bp[k] && tp->bp[k]->is_rt) note_read(tp->bp[k]); /* with its memo, as tex_resolve */
    const u32 ww = vk_ww_epoch();
    for (u32 k = 0; k < tp->nbp && held; k++) {
        const Surf* b = tp->bp[k];
        held = !b || (b->is_rt ? vk_surf_layout(b) != VK_IMAGE_LAYOUT_UNDEFINED : tex_quiet_now(b, ww));
    }
    for (u32 k = 0; k < tp->nuse && held; k++)
        held = tp->use[k]->img == tp->use_img[k] && tp->use[k]->lod_floor == tp->use_lod[k];
    /* the fragment stage's slots take what fs_key resolved for this draw: the same textures, and none kept
       over a target */
    for (u32 k = 0; res && k < tp->nuse && held; k++) {
        const TexRes* r = &res[tp->slot[k]];
        held = r->have && r->handle == hs[tp->slot[k]] && r->t == tp->bp[2 * k] && !(r->t && r->t->is_rt) && !r->over;
    }
    for (u32 k = 0; k < tp->nuse && held; k++)
        vk_surf_use_sampled_fast(tp->use[k], tp->use_layout[k], 1);
    return held;
}
/* the parts skipped, and made in full where one could be kept: the log reads their growth since its last read */
static _Atomic u64 g_tex_part_n[2];
/* draw_state_check=1: the kept parts made again in full and compared, and those that came out other */
static _Atomic u64 g_tex_part_chk[2];
static u64 g_tex_part_read[2]; /* what the log read of them last */
/* one more of count k: only the renderer thread writes it, so no locked add (one at each stage set) */
static void tex_part_count(u32 k) {
    _Atomic u64* c = &g_tex_part_n[k];
    atomic_store_explicit(c, atomic_load_explicit(c, memory_order_relaxed) + 1, memory_order_relaxed);
}
/* The state of each TIC index (tic_state, docs/dev/named-draws.md step 4, items 1 to 4). It keeps the work of a plain
   slot that the pool map serves: the texture, its view and sampler, and the headers that the resolve read. A slot whose
   state holds, is not hot and samples no target of its own draw (a cold slot) takes the map with no resolve, view or
   sampler. It still does what the full path does to the command stream and the draw's block: the layout use, the
   take and its touch, the own bits and the counts. Renderer thread only (t_rc 0), with the pool map on.

   A state holds while the stamps of its own memory stay as the full path left them. They are read before the work
   that makes the state (tic_pre), and the global ones are checked first, as TexRecent does. Where one moved, the
   state asks its own ranges:
   - the surface table at the texture's address (vk_surf_epoch_at, as the memo asks): no Surf made or freed there;
   - the results added (g_pend_any): the generations by GPU address of the headers and the texture, else no result
     pending over them now (pend_hit, as tex_memo_unpended asks);
   - the storage images added: none pending over the texture's memory (as the memo asks);
   - the GPU-side writes (gpu_mem_generation): none to the headers or the texture since its stamp (write_pages.c);
   - the targets taken (vk_rt_take_gen): no draw or write into a surface over the texture's memory (ADDR_GENS_WRITE,
     the texture events, which the TIC states turn on);
   - the CPU's write epoch and the present: the headers in memory the same words, and the texture's own check
     (vk_tex_recheck) gives the same Surf. That check also touches the texture once a present (the LRU);
   - the texture's image and lowest level (vk_tex_coarser changes them), and a target's layout still defined.
   A hot state takes the full path at each slot until the next present, when it is made again. */
enum {
    TIC_HOT_TARGET, /* a target of the slot's own draw: not marked on the state */
    TIC_HOT_SCALED, /* a surface at another scale */
    TIC_HOT_CLASS,  /* a class that sets a bit of FsKey: integer, unnormalized, a min or max sampler */
    TIC_HOT_UNKEPT, /* over a target, or not kept by the memo */
    TIC_HOT_OWN,    /* the full path did not give the map: a view of another surface, a layout, the null view */
    TIC_HOT_QUIET,  /* a texture checked in full at each lookup (tex_quiet_now) */
    TIC_HOT_N
};
enum {
    TIC_MADE_NEW,
    TIC_MADE_KEY,     /* another handle, pools, limits or way of sampling */
    TIC_MADE_SURFACE, /* the surface table at its address */
    TIC_MADE_PENDING, /* a result pending over its headers or texture */
    TIC_MADE_IMAGE,   /* a storage image pending over its texture */
    TIC_MADE_GPU,     /* a GPU-side write to its headers or texture */
    TIC_MADE_DRAWN,   /* a draw or write into a surface over its texture */
    TIC_MADE_HEADERS, /* its headers in memory changed */
    TIC_MADE_CHECK,   /* its texture's check gave another texture, or fs_key resolved another */
    TIC_MADE_IMG,     /* its image, lowest level or scale changed, or a target's layout is undefined */
    TIC_MADE_TAKE,    /* the map's record does not hold its view and sampler */
    TIC_MADE_HOT,     /* hot in an earlier present */
    TIC_MADE_N
};
#define TIC_COLD        (-1)
#define TIC_PAGE_SHIFT  8
#define TIC_PAGE        (1u << TIC_PAGE_SHIFT)
#define TIC_PAGES       ((1u << 20) >> TIC_PAGE_SHIFT)
typedef struct {
    u64 gw, adds, img_adds, take, present;
    u32 ww, surf;
} TicNow;
typedef struct {
    Surf* t;
    VkImageView view;
    VkSampler smp;
    VkImage img;
    u64 tex_pool, smp_pool;
    u64 gva, size; /* the texture's range, also kept for the next make's stamps where the state does not hold */
    TicNow at;     /* the global stamps it was checked with last (img_adds plus one, 0 for none) */
    u32 handle, how, tex_max, smp_max, lod;
    u32 tic[8], tsc[8];
    u32 memo; /* the resolve's way of the memo (TexRes.memo), for a resolution made of the state */
    u32 bucket, pgen, wgen;
    u8 ok, pgen_ok, wgen_ok, plain_num_ok;
    u8 hot; /* the reason plus one, 0 for none */
    u64 hot_present;
} TicState;
/* the stamps read before a make: the global ones, and the sums over the range of the state's last texture */
typedef struct {
    TicNow now;
    u64 gva, size;
    u32 pgen, wgen;
    u8 pgen_ok, wgen_ok;
} TicPre;
typedef struct {
    u64 cold, hot[TIC_HOT_N], made[TIC_MADE_N], checked, differ;
} TicCounts;
static struct {
    TicState* page[TIC_PAGES]; /* one state for each index (tic_state_at) */
    TicCounts n, was;
} g_tic;

/* the state of handle's TIC index: one for each index. A slot of another handle (the TSC index in its high bits) or
   way of sampling makes it again (tic_check). Two states for each index, each of its own key, cut the states made
   again for another key from 510 to 148 a present in one game's world, but each draw took 300 to 550 ns longer */
static TicState* tic_state_at(u32 handle) {
    TicState** p = &g_tic.page[(handle & 0xFFFFFu) >> TIC_PAGE_SHIFT];
    if (!*p && !(*p = calloc(TIC_PAGE, sizeof **p))) return NULL;
    return &(*p)[handle & (TIC_PAGE - 1)];
}
static TicNow tic_now(void) {
    return (TicNow){.gw = gpu_mem_generation(),
                    .adds = atomic_load_explicit(&g_pend_any.adds, memory_order_acquire) + (vk_uma_fast() ? vk_uma_writes() : 0),
                    .img_adds = vk_gfx_image_adds() + 1,
                    .take = vk_rt_take_gen(),
                    .present = g_vk_present,
                    .ww = vk_ww_epoch(),
                    .surf = atomic_load_explicit(&g_vk_surf_epoch, memory_order_relaxed)};
}
/* the generations by GPU address of the results pending over the headers and [gva, gva + size) */
static int tic_pgen(u64 tic_at, u64 tsc_at, u64 gva, u64 size, u32* g) {
    if (atomic_load_explicit(&g_pend_any.overflow, memory_order_relaxed)) return 0;
    return addr_gens_read_gpu3(tic_at, tsc_at, gva, size, g);
}
static TicPre tic_pre(const TicState* st, u64 tic_at, u64 tsc_at) {
    TicPre p = {.now = tic_now()};
    if (st->size) {
        p.gva = st->gva;
        p.size = st->size;
        p.pgen_ok = (u8)tic_pgen(tic_at, tsc_at, p.gva, p.size, &p.pgen);
        p.wgen_ok = (u8)addr_gens_read(ADDR_GENS_WRITE, p.gva, p.size, &p.wgen);
    }
    return p;
}
static int tic_scaled(const Surf* t) { return t->sw != t->w || t->sh != t->h; }
/* the way slot i of si samples, which a TIC state is kept for: its view type want, number type num, depth compare, min
   or max reduction and view class */
static u32 tic_how_of(const ShaderInfo* si, int i, VkImageViewType want, int num) {
    const ShTex* st = &si->tex[i];
    return (u32)want | (u32)num << 8 | (u32)(st->shadow != 0) << 16 | (u32)(si->tex_minmax_mask >> i & 1) << 17 |
           shader_map_class(st) << 20;
}
/* whether slot i of si, with handle, is one that a TIC state can serve: a plain slot of the map that is not a texel
   fetch or multisampled, that the program does not compare as depth on a color texture, and whose indices are in the
   pools of b */
static int tic_slot_plain(const ShaderInfo* si, int i, const DsBindings* b, u32 handle) {
    const ShTex* st = &si->tex[i];
    return shader_map_plain(st) && !(st->flags & 3) && !(si->tex_dc_color_mask >> i & 1) &&
           (handle & 0xFFFFFu) <= b->tex_max && ((handle >> 20) & 0xFFFu) <= b->smp_max;
}
/* whether st's work still holds for the TIC with handle, sampled the way how (TIC_COLD), else why not: a hot reason
   (below TIC_HOT_N), or TIC_HOT_N plus the reason to make it again. fr: what fs_key resolved for the slot. It asks
   nothing of the draw's targets or the map (tic_check) */
static int tic_holds(TicState* st, const DsState* ds, u32 handle, u32 how, const TexRes* fr, const TicNow* now_in) {
    const DsBindings* b = &ds->bind;
    if (!st->ok && !st->hot) return TIC_HOT_N + TIC_MADE_NEW;
    if (st->handle != handle || st->how != how || st->tex_pool != b->tex_pool || st->smp_pool != b->smp_pool ||
        st->tex_max != b->tex_max || st->smp_max != b->smp_max)
        return TIC_HOT_N + TIC_MADE_KEY;
    if (st->hot) return st->hot_present == g_vk_present ? st->hot - 1 : TIC_HOT_N + TIC_MADE_HOT;
    const TicNow now = now_in ? *now_in : tic_now(); /* before the checks: a write during them moves the stamps again */
    const u64 tic_at = b->tex_pool + (handle & 0xFFFFFu) * 32ull,
              tsc_at = b->smp_pool + ((handle >> 20) & 0xFFFu) * 32ull;
    /* no Surf made or freed at the texture's address: st->t is still the one the table holds */
    if (now.surf != st->at.surf) {
        if (vk_surf_epoch_at(st->gva) != st->bucket) return TIC_HOT_N + TIC_MADE_SURFACE;
        st->at.surf = now.surf;
    }
    if (fr && fr->t != st->t) return TIC_HOT_N + TIC_MADE_CHECK;
    if (now.adds != st->at.adds) {
        u32 g = 0;
        const int gens = tic_pgen(tic_at, tsc_at, st->gva, st->size, &g);
        if (!gens || !st->pgen_ok || g != st->pgen) {
            if (pend_hit(&g_pend_any, tic_at, 32) || pend_hit(&g_pend_any, tsc_at, 32) ||
                pend_hit(&g_pend_any, st->gva, st->size))
                return TIC_HOT_N + TIC_MADE_PENDING;
            st->pgen = g;
            st->pgen_ok = (u8)gens;
        }
        st->at.adds = now.adds;
    }
    if (now.img_adds != st->at.img_adds) {
        if (atomic_load_explicit(&g_gfx_img_any, memory_order_relaxed) &&
            vk_gfx_image_pending_besides(st->gva, st->size, st->t))
            return TIC_HOT_N + TIC_MADE_IMAGE;
        st->at.img_adds = now.img_adds;
    }
    if (now.gw != st->at.gw) {
        if (gpu_mem_dirty_since(st->at.gw, tic_at, 32) || gpu_mem_dirty_since(st->at.gw, tsc_at, 32) ||
            gpu_mem_dirty_since(st->at.gw, st->gva, st->size))
            return TIC_HOT_N + TIC_MADE_GPU;
        st->at.gw = now.gw;
    }
    if (now.take != st->at.take && !st->t->is_rt) {
        u32 g = 0;
        if (!st->wgen_ok || !addr_gens_read(ADDR_GENS_WRITE, st->gva, st->size, &g) || g != st->wgen)
            return TIC_HOT_N + TIC_MADE_DRAWN;
        st->at.take = now.take;
    }
    if (now.ww != st->at.ww || now.present != st->at.present) {
        u32 w[16];
        vk_gmem_words(tic_at, w, 8);
        vk_gmem_words(tsc_at, w + 8, 8);
        if (memcmp(w, st->tic, sizeof st->tic) || memcmp(w + 8, st->tsc, sizeof st->tsc))
            return TIC_HOT_N + TIC_MADE_HEADERS;
        if (!st->t->is_rt && vk_tex_recheck(st->t) != st->t) return TIC_HOT_N + TIC_MADE_CHECK;
        st->at.ww = now.ww;
        st->at.present = now.present;
    } else if (!st->t->is_rt && !tex_quiet_now(st->t, now.ww) && vk_tex_recheck(st->t) != st->t)
        return TIC_HOT_N + TIC_MADE_CHECK; /* as TexRecent: a texture not quiet now is checked at each lookup */
    Surf* t = st->t;
    if (t->img != st->img || t->lod_floor != st->lod || tic_scaled(t) ||
        (t->is_rt && vk_surf_layout(t) == VK_IMAGE_LAYOUT_UNDEFINED))
        return TIC_HOT_N + TIC_MADE_IMG;
    return TIC_COLD;
}
/* whether st's work still holds for the slot (TIC_COLD, with the map's slot of its view in *slot), else why not, as
   tic_holds gives it. A slot that samples a target of its own draw (rt, zt, n) is hot */
static int tic_check(TicState* st, const DsState* ds, u32 handle, u32 how, const TexRes* fr, Surf** rt, Surf* zt,
                     u32 n, u32 cls, int shadow, const TicNow* now_in, u32* slot) {
    const int why = tic_holds(st, ds, handle, how, fr, now_in);
    if (why != TIC_COLD) return why;
    Surf* t = st->t;
    if (is_target(t, rt, zt, n)) return TIC_HOT_TARGET;
    if (!vk_pool_gpu_take(handle, cls, shadow, st->view, st->smp, slot)) return TIC_HOT_N + TIC_MADE_TAKE;
    return TIC_COLD;
}
/* the full path's work of a slot, kept in st: map is whether it gave the map (VK_POOL_GPU_MAP), t the texture whose
   own view it bound. A slot that sampled a target of its own draw leaves st as it was */
static void tic_make(TicState* st, const TicPre* pre, const DsState* ds, u32 handle, u32 how, const TexRes* x, Surf* t,
                     VkImageView view, VkSampler smp, int map, int target) {
    if (target) return;
    const DsBindings* b = &ds->bind;
    st->handle = handle;
    st->how = how;
    st->tex_pool = b->tex_pool;
    st->smp_pool = b->smp_pool;
    st->tex_max = b->tex_max;
    st->smp_max = b->smp_max;
    st->ok = 0;
    st->hot_present = g_vk_present;
    if (!map || !t) {
        st->hot = TIC_HOT_OWN + 1;
        return;
    }
    st->t = t;
    st->view = view;
    st->smp = smp;
    st->img = t->img;
    st->lod = t->lod_floor;
    memcpy(st->tic, x->tic, sizeof st->tic);
    memcpy(st->tsc, x->tsc, sizeof st->tsc);
    st->memo = x->memo;
    st->gva = t->gva;
    st->size = vk_surf_guest_size(t);
    st->bucket = vk_surf_epoch_at(t->gva);
    st->at = pre->now;
    st->at.img_adds = 0; /* the first check asks for the storage images, as the memo's does */
    /* the sums count only where they were read over this texture's range, before the work */
    const int same = pre->size && pre->gva == st->gva && pre->size == st->size;
    st->pgen = pre->pgen;
    st->pgen_ok = (u8)(same && pre->pgen_ok);
    st->wgen = pre->wgen;
    st->wgen_ok = (u8)(same && pre->wgen_ok);
    st->hot = tic_scaled(t)                                                    ? TIC_HOT_SCALED + 1
              : t->f.is_int || vk_tic_unnormalized(x->tic) || (how >> 17 & 1) ? TIC_HOT_CLASS + 1
              : x->over || !x->memo                                            ? TIC_HOT_UNKEPT + 1
              : !t->is_rt && !tex_quiet_now(t, vk_ww_epoch())                  ? TIC_HOT_QUIET + 1
                                                                               : 0;
    st->ok = !st->hot;
    st->plain_num_ok =
        (u8)(st->ok && vk_tex_num(st->tic, st->t) == 0 &&
             vk_tex_minmax_in_program(st->tsc, st->tic, st->t, (VkImageViewType)(how & 0xFFu), 0) == 0);
}
/* draw_state_check=1: a cold slot made in full too, against what its state gave (was, and the map's slot) */
static void tic_compare(const TicState* was, u32 was_slot, int took, const Surf* t, VkImageView view, VkSampler smp,
                        u32 slot, int stage, int i, u32 handle) {
    g_tic.n.checked++;
    const char* why = !took               ? "no slot through the map"
                      : t != was->t       ? "another texture"
                      : view != was->view ? "another view"
                      : smp != was->smp   ? "another sampler"
                      : slot != was_slot  ? "another slot of the texture table"
                                          : NULL;
    if (!why) return;
    g_tic.n.differ++;
    WARN_LIMIT(16,
               "vulkan: draw_state_check: tic_state: slot %d of a stage %d program (handle %08x) took its TIC's state, "
               "and the full path gives %s\n",
               i, stage, handle, why);
}
void vk_tic_state_log(u64 presents) {
    if (!presents) return;
    const TicCounts* c = &g_tic.n;
    const TicCounts* w = &g_tic.was;
    const double p = (double)presents;
    u64 hot = 0;
    for (u32 k = 0; k < TIC_HOT_N; k++) hot += c->hot[k] - w->hot[k];
    double h[TIC_HOT_N], m[TIC_MADE_N];
    for (u32 k = 0; k < TIC_HOT_N; k++) h[k] = (double)(c->hot[k] - w->hot[k]) / p;
    for (u32 k = 0; k < TIC_MADE_N; k++) m[k] = (double)(c->made[k] - w->made[k]) / p;
    LOG("vulkan: tic state, a present: %.1f cold slots, %.1f hot (%.1f a target of the draw, %.1f scaled, %.1f a class "
        "of the fragment key, %.1f not kept by the memo, %.1f the full path gave no map, %.1f not quiet)\n",
        (double)(c->cold - w->cold) / p, (double)hot / p, h[TIC_HOT_TARGET], h[TIC_HOT_SCALED], h[TIC_HOT_CLASS],
        h[TIC_HOT_UNKEPT], h[TIC_HOT_OWN], h[TIC_HOT_QUIET]);
    LOG("vulkan: tic state, made again a present: %.1f new, %.1f another key, %.1f the surface table, %.1f results "
        "pending, %.1f a storage image, %.1f a GPU write, %.1f a target drawn over it, %.1f the headers, %.1f the "
        "texture's check, %.1f its image or level, %.1f the take refused, %.1f hot in an earlier present; the check: "
        "%.1f compared, %.2f different\n",
        m[TIC_MADE_NEW], m[TIC_MADE_KEY], m[TIC_MADE_SURFACE], m[TIC_MADE_PENDING], m[TIC_MADE_IMAGE],
        m[TIC_MADE_GPU], m[TIC_MADE_DRAWN], m[TIC_MADE_HEADERS], m[TIC_MADE_CHECK], m[TIC_MADE_IMG],
        m[TIC_MADE_TAKE], m[TIC_MADE_HOT], (double)(c->checked - w->checked) / p,
        (double)(c->differ - w->differ) / p);
    g_tic.was = g_tic.n;
}
static VkDescriptorSet stage_set_(const DsState* ds, int stage, VkSh* s, Surf** rt, Surf* zt, u32 n, int* zt_ro,
                                  u32* fb, u64* scaled, TexRes* res, const VkDrawStorage* draw, DrawImages* images,
                                  const ScreenSlots* screen, const XfbBind* xfb);
/* Whether the viewport covers the target t whole, so a fragment's position mapped onto [0, 1] is its pixel's centre in
   t: x from 0 over t's width, y from 0 down (a positive height) or up from its bottom (negative), as render_draw
   matched the sign to the vertex program's */
static int screen_covers(const VkViewport* vp, const Surf* t) {
    float w = (float)t->sw, h = (float)t->sh;
    return vp && vp->x == 0.0f && vp->width == w &&
           (vp->height > 0 ? vp->y == 0.0f && vp->height == h : vp->y == h && vp->height == -h);
}
/* The fragment program's samples at a generic's (x / w, y / w) read the own pixel's centre when the vertex program,
   the last stage (plain: no tessellation, geometry or swizzle), writes that generic as the position mapped onto
   [0, 1] with the y of the viewport's sign: stage_set_ checks the viewport covers the target. Its samples at a
   generic's (x, y) do when the vertex program writes its position from that generic, [0, 1] mapped onto the viewport
   with a w of 1, the y by the same sign. Samples at the x / w and y / w the fragment program maps onto [0, 1] itself
   (screen_ndc) do when the vertex program writes the generic as the position itself, its y mapped the same way:
   (w - y) / 2 and -y / w / 2 + 1/2 are one value. Not under a swizzle the program applies, which moves the position
   and not the generic */
static ScreenSlots screen_slots(const DsState* ds, const VkSh* fs, const VkSh* vs, int plain) {
    ScreenSlots screen = {0};
    if (!fs || !vs || !plain || vs->si.writes_viewport || !ds->vp.transform_on) return screen;
    u32 ndc = fs->si.screen_ndc;
    int by_w = fs->si.tex_screen_mask && ((ndc ? vs->si.pos_out_mask : vs->si.screen_out_mask) >> fs->si.screen_in & 1);
    int by_uv = fs->si.tex_uv_mask && (vs->si.uv_out_mask >> fs->si.uv_in & 1);
    int yneg = ndc ? ndc == 2 : (int)(vs->si.screen_out_yneg_mask >> fs->si.screen_in & 1);
    if (by_w || by_uv) screen.vp = vk_viewport_from(&ds->dyn, &ds->vp, 0);
    if (by_w && (yneg ? screen.vp.height < 0 : screen.vp.height > 0)) screen.slots |= fs->si.tex_screen_mask;
    if (by_uv && ((vs->si.uv_out_yneg_mask >> fs->si.uv_in & 1) ? screen.vp.height < 0 : screen.vp.height > 0))
        screen.slots |= fs->si.tex_uv_mask;
    return screen;
}
/* The fragment program's slots that read one of the draw's color targets at the own pixel, each fragment taking what
   the pixel held before the draw (ShaderInfo.predraw_slots, vk/predraw.c). Only a target the draw also writes: one it
   only reads holds what was there before the draw at every fragment, and needs no capture. 0 where the device has no
   fragment interlock or the program no room for the images: those slots read a copy of the target (stage_set_).
   fres: the slots' textures (fs_key), screen: the slots sampled at the own pixel's centre, which the viewport has to
   cover */
static u64 predraw_choose(const DsState* ds, const VkSh* fs0, const TexRes* fres, Surf* const* rt, u32 n,
                          const ScreenSlots* screen) {
    if (!fs0 || g_vk.feedback_mode != VK_FEEDBACK_INTERLOCK) return 0; /* NVIDIA's interlock (device.c) */
    u64 slots = 0;
    int nt = fs0->si.ntex > SH_MAXTEX ? SH_MAXTEX : fs0->si.ntex;
    for (int i = 0; i < nt; i++) {
        const Surf* t = fres[i].have ? fres[i].t : NULL;
        if (!t || !(fs0->si.tex_predraw_mask >> i & 1) || t->msaa || t->layers != 1 ||
            vk_surf_layout(t) == VK_IMAGE_LAYOUT_UNDEFINED)
            continue;
        if (!(fs0->si.tex_own_pixel_mask >> i & 1) && !((screen->slots >> i & 1) && screen_covers(&screen->vp, t)))
            continue;
        for (u32 j = 0; j < n; j++)
            if (rt[j] == t && (ds->blend.mask[j] & ((fs0->si.sph[18] >> (j * 4)) & 15))) slots |= 1ull << i;
    }
    u32 count = snx_popcount64(slots);
    if (count > SH_PREDRAW_MAX || (u32)fs0->si.nimg + 1 + count > g_vk.image_slots[ST_FS]) return 0;
    return slots;
}
/* scaled: a bit for each texture slot bound to a scaled render target (shader_scaled_fetch in shader/emit_texture.c),
   and in scaled[1] the ones of those whose target has the size of the draw's (own_size) */
/* screen: the slots sampled at the own pixel's centre where the draw's viewport covers their target (render_draw), NULL
   for none.
   xfb: the vertex stage's transform feedback stores (xfb_bind), NULL for none */
static VkDescriptorSet stage_set(const DsState* ds, int stage, VkSh* s, Surf** rt, Surf* zt, u32 n, int* zt_ro, u32* fb,
                                 u64* scaled, TexRes* res, const VkDrawStorage* draw, DrawImages* images,
                                 const ScreenSlots* screen, const XfbBind* xfb) {
    SNX_ZONE_TV(z, "shader: stage set", stage, "stage %d hash %016llx, %u targets, %d images", stage,
                 (unsigned long long)s->hash, n, s->si.nimg);
    const int timed = g_draw_depth == 1;
    const u64 t0 = timed ? ph_now() : 0;
    g_ph.in_sets = timed;
    g_ph.ss_m[0] = g_ph.ss_m[1] = g_ph.ss_m[2] = 0;
    VkDescriptorSet set = stage_set_(ds, stage, s, rt, zt, n, zt_ro, fb, scaled, res, draw, images, screen, xfb);
    g_ph.in_sets = 0;
    if (timed && g_ph.ss_m[0] && g_ph.ss_m[1] && g_ph.ss_m[2]) {
        g_ph.ss_n++;
        g_ph.ss[0] += g_ph.ss_m[0] - t0;
        g_ph.ss[1] += g_ph.ss_m[1] - g_ph.ss_m[0];
        g_ph.ss[2] += g_ph.ss_m[2] - g_ph.ss_m[1];
        g_ph.ss[3] += ph_now() - g_ph.ss_m[2];
    }
    SNX_ZONE_END(z);
    return set;
}
/* Constant buffers through windows of the staging ring (ShCaps.cb_windows): a vertex or fragment program's uniform
   bank binds up to 64 KiB of the ring chunk its copy is in, from an aligned base at or before it, and the program adds
   the copy's offset in that window (16-byte units) from push constants (SH_PUSH_CB_WINDOW). Each bank keeps its window
   while its copies land in it: a draw that writes new constants, about a copy a draw in one game, binds the same
   descriptor and keeps its set, where each new copy's offset made a new set. RPCS3's constant ring windows, the idea
   only. A copy that is in no chunk, or past where a window from it can reach, binds alone with offset 0. A window
   stays within its frame (frame, vk_frame_id() + 1): a chunk the frame copies into lives through it, and one destroyed
   later may give its handle to a smaller one.
   A buffer in no chunk and not the mirror (a region of guest memory read in place, the buffer cache's own) is in none
   until a chunk is made, which only then could take its handle: each bank keeps the last such buffer (none) and the
   rings' count of chunks made when it was searched for (none_made), and binds it alone again with no search. Read in
   place, every bank's buffer is such a one, and each bind searched the chunks for it */
typedef struct {
    VkBuffer b;
    u64 base, range, frame;
    VkBuffer none;
    u64 none_made;
} CbWindow;
/* bank 18: the texture words of a program that reads the texture table (ShCaps.tex_table, table_words) */
#define CB_WINDOW_WORDS 18
static CbWindow g_cb_windows[RC_SLOTS][2][19];
static u16 g_cb_offsets[RC_SLOTS][2][19]; /* the draw's offsets, by the stage's set (0 vertex, 1 fragment) and bank */
/* and each bank's guest size in 4-byte words, which an SM86 program reads 0 past (ShCaps.cb_sizes) */
static u16 g_cb_sizes[RC_SLOTS][2][18];
/* and with ShCaps.cb_address, each bank's device address (SH_DRAW_CB_BASE), and the banks that have one in this draw */
static u64 g_cb_base[RC_SLOTS][2][18];
static u32 g_cb_base_mask[RC_SLOTS][2];
/* the GPU resolve: the banks of g_cb_base_mask whose word in the block the GPU writes (vk_gmmu_resolve_blocks) */
static u32 g_cb_rec_mask[RC_SLOTS][2];
/* the device address of this draw's block, the last buffer's kept for each slot */
static u64 draw_block_address(void) {
    static VkBuffer last[RC_SLOTS];
    static u64 at[RC_SLOTS];
    if (last[t_rc] != g_draw_block[t_rc].b) {
        at[t_rc] = vk_buffer_address(g_draw_block[t_rc].b);
        last[t_rc] = g_draw_block[t_rc].b;
    }
    return at[t_rc] + g_draw_block[t_rc].base + (u64)g_draw_block[t_rc].at * 16;
}
/* the device address of buffer b, the last one asked for each slot kept */
static u64 cb_buffer_address(VkBuffer b) {
    static VkBuffer last[RC_SLOTS];
    static u64 at[RC_SLOTS];
    if (last[t_rc] != b) {
        at[t_rc] = vk_buffer_address(b);
        last[t_rc] = b;
    }
    return at[t_rc];
}
static int mirror_read(u64 gva, u64 len, u64 align, int kind, u64* cpu);
/* docs/dev/gpu-draw-path.md step 3: bank i of a stage that its program reads by device address (si.cb_sizes 2), its
   base and its size in words for the per-draw block. A bank in guest memory that the mirror serves takes the mirror's
   address of its bytes, with no copy. Any other takes the address of the copy that cb_get makes:
   an inline bank, a bank written in this submission, or one under a GPU result. sz is cb_range's */
static int cb_table_version(const DsState* ds, int stage, int i, u32 sz, VkBuffer* b, u64* o);
static int cb_address_(const DsState* ds, int stage, int i, u32 sz, u32 guest_size, int vs_fs, int known_way,
                       int* served_out) {
    const u64 a = ds->bind.cb_inline[stage][i] == DS_CB_MEMORY ? ds->bind.cb_addr[stage][i] : 0;
    u64 cpu = 0, at, block = 0;
    /* the word that the GPU writes, in the draw's first block only: a draw of many blocks takes the CPU's address */
    if (a && g_draw_block[t_rc].data && g_draw_block[t_rc].n == 1 && vk_gmmu_resolve_on()) {
        block = draw_block_address() + 4 * ((vs_fs ? SH_DRAW_CB_BASE_FS : SH_DRAW_CB_BASE) + 2 * (u32)i);
        g_cb_rec_mask[t_rc][vs_fs] |= 1u << i;
    }
    const u32 reads = sz < guest_size ? sz : guest_size;
    /* draw_state_check: a bank that the mirror serves is bound from its lookup (the path before), and the mirror's
       bytes at the draw's place are compared with it (vk_mirror_compare, kind 0) */
    /* D2: a bank whose pages a served ask set in the mirror's current span binds with no ask. The resolve writes its
       mirror address, so its expected one is the mirror's base, read only if the GPU's table has no run there */
    const int way = known_way >= 0 ? known_way : (block && g_draw_depth == 1 ? vk_mirror_blind(a, sz) : 0),
              blind = way == 1;
    /* D2b: a bank over the submission's inline words, composed by the resolve into a slot, with no ask */
    u64 slot = 0;
    u32 seq = 0;
    const int composed = way == 2 && !((a | reads) & 3) && reads && vk_cbv_compose_slot(reads, &slot, &seq);
    const int served = blind || (!composed && a && g_draw_depth == 1 && vk_mirror_bank(a, sz, &cpu));
    if (served_out) *served_out = (!g_settings.draw_state_check && served) ? 1 : 0;
    if (composed) {
        at = g_vk_mir_addr; /* the resolve writes the slot's address */
        if (!g_settings.draw_state_check && vk_gmmu_resolve_on_fast()) {
            if (g_vk_gt_nrec == g_vk_gt_caprec) vk_gmmu_rec_grow(1);
            g_vk_gt_rec[g_vk_gt_nrec++] =
                (VkGtRec){.gva = a, .expect = slot, .block = block, .size = reads, .served = 2, .clock = seq};
        } else {
            vk_gmmu_rec_compose(a, reads, slot, seq, block);
        }
    } else if (!g_settings.draw_state_check && served) {
        at = g_vk_mir_addr + cpu;
        if (block && !blind) {
            g_cb_rec_mask[t_rc][vs_fs] &= ~(1u << i);
        } else if (block) {
            if (vk_gmmu_resolve_on_fast()) {
                if (g_vk_gt_nrec == g_vk_gt_caprec) vk_gmmu_rec_grow(1);
                g_vk_gt_rec[g_vk_gt_nrec++] =
                    (VkGtRec){.gva = a, .expect = at, .block = block, .size = reads, .served = 1};
            } else {
                vk_gmmu_rec(a, reads, at, 1, block);
            }
        }
    } else {
        VkBuffer b;
        u64 o;
        /* a bank that the mirror refused: where only inline writes are newer, its version straight (cb_table_version) */
        if (!(a && !served && cb_table_version(ds, stage, i, sz, &b, &o)) && !cb_get(ds, stage, i, sz, 0, &b, &o))
            return 0;
        at = cb_buffer_address(b) + o;
        if ((g_settings.draw_state_check && a) || block) vk_gmmu_rec(a, reads, at, 0, block);
        if (served) vk_mirror_compare(cpu, reads, b, o, 0);
    }
    g_cb_base[t_rc][vs_fs][i] = at;
    g_cb_base_mask[t_rc][vs_fs] |= 1u << i;
    g_cb_sizes[t_rc][vs_fs][i] = (u16)((sz < guest_size ? sz : guest_size) >> 2);
    return 1;
}
static int cb_address(const DsState* ds, int stage, int i, u32 sz, u32 guest_size, int vs_fs) {
    return cb_address_(ds, stage, i, sz, guest_size, vs_fs, -1, NULL);
}
/* Batched blind/compose resolution for nb memory-backed by-address constant banks into g_cb_base/rec/sizes. */
static VkMirrorBlindStamp g_cb_many_stamp[RC_SLOTS];
static u8 g_cb_many_stamp_ok[RC_SLOTS];
static int cb_address_many(const DsState* ds, const u64* bgva, const u32* bsz, const u32* breads, const u32* bgsz,
                           const int* bstage, const u8* bv, const u8* bi, u32 nb, u8* bway_out) {
    int bway[36];
    u64 bcpu[36];
    u32 ndirect = 0;
    const u64 gmmu_gen = gmmu_changes();
    const u32 epoch = vk_ww_epoch();
    int have_cpu = 0;
    if (!g_cb_many_stamp_ok[t_rc])
        g_cb_many_stamp_ok[t_rc] = (u8)vk_mirror_blind_stamp_fast(&g_cb_many_stamp[t_rc], epoch, gmmu_gen);
    if (g_cb_many_stamp_ok[t_rc] &&
        vk_mirror_blind_update_many_fast(&g_cb_many_stamp[t_rc], bgva, bsz, bway, bcpu, nb, epoch, gmmu_gen)) {
        have_cpu = 1;
    } else if (vk_mirror_blind_stamp_fast(&g_cb_many_stamp[t_rc], epoch, gmmu_gen) &&
               vk_mirror_blind_update_many_fast(&g_cb_many_stamp[t_rc], bgva, bsz, bway, bcpu, nb, epoch, gmmu_gen)) {
        g_cb_many_stamp_ok[t_rc] = 1;
        have_cpu = 1;
    } else {
        vk_mirror_blind_many(bgva, bsz, bway, nb);
        g_cb_many_stamp_ok[t_rc] = (u8)vk_mirror_blind_stamp(&g_cb_many_stamp[t_rc]);
    }
    const u64 blk_base = draw_block_address(), mir_addr = g_vk_mir_addr;
    if (g_vk_gt_nrec + nb > g_vk_gt_caprec) vk_gmmu_rec_grow(nb);
    for (u32 k = 0; k < nb; k++) {
        const int v = bv[k], i = bi[k];
        const u32 reads = breads[k];
        const u64 block = blk_base + 4 * ((v ? SH_DRAW_CB_BASE_FS : SH_DRAW_CB_BASE) + 2 * (u32)i);
        if (bway[k] == 1) {
            u64 cpu = have_cpu ? bcpu[k] : ~0ull;
            if (cpu != ~0ull || (reads && gmmu_run(bgva[k], reads, &cpu) == reads)) {
                ndirect++;
                if (bway_out) bway_out[k] = 1;
                g_cb_base[t_rc][v][i] = mir_addr + cpu;
                g_cb_base_mask[t_rc][v] |= 1u << i;
                g_cb_sizes[t_rc][v][i] = (u16)(reads >> 2);
            } else {
                g_vk_gt_rec[g_vk_gt_nrec++] =
                    (VkGtRec){.gva = bgva[k], .expect = mir_addr, .block = block, .size = reads, .served = 1};
                ndirect++;
                if (bway_out) bway_out[k] = 3;
                g_cb_rec_mask[t_rc][v] |= 1u << i;
                g_cb_base[t_rc][v][i] = mir_addr;
                g_cb_base_mask[t_rc][v] |= 1u << i;
                g_cb_sizes[t_rc][v][i] = (u16)(reads >> 2);
            }
        } else {
            u64 slot = 0;
            u32 seq = 0;
            if (bway[k] == 2 && !((bgva[k] | reads) & 3) && reads && vk_cbv_compose_slot_fast(reads, &slot, &seq)) {
                g_vk_gt_rec[g_vk_gt_nrec++] =
                    (VkGtRec){.gva = bgva[k], .expect = slot, .block = block, .size = reads, .served = 2, .clock = seq};
                ndirect++;
                if (bway_out) bway_out[k] = 2;
                g_cb_rec_mask[t_rc][v] |= 1u << i;
                g_cb_base[t_rc][v][i] = mir_addr;
                g_cb_base_mask[t_rc][v] |= 1u << i;
                g_cb_sizes[t_rc][v][i] = (u16)(reads >> 2);
            } else {
                int served = 0;
                if (!cb_address_(ds, bstage[k], i, bsz[k], bgsz[k], v, 0, &served)) return 0;
                if (served) {
                    ndirect++;
                    if (bway_out) bway_out[k] = 1;
                } else if (bway_out)
                    bway_out[k] = 0;
            }
        }
    }
    return ndirect == nb ? 2 : 1;
}
/* the draw's dynamic offsets of the constant buffers that the vertex and fragment sets bind as dynamic uniform buffers
   (cb_dynamic.h), by the stage's set and slot: 0 for a slot the program has not, whose descriptor no draw reads */
static u32 g_cb_dyn[RC_SLOTS][2][VK_CB_DYNAMIC_SLOTS];
static u64 g_cb_dyn_misaligned; /* those not a multiple of minUniformBufferOffsetAlignment, which none should be */
/* the write of constant buffer slot i of the stage's set vs_fs, range bytes at off of b. A dynamic slot's descriptor
   takes off's 4 GiB, and the bind the rest (g_cb_dyn): the GPU reads the same bytes, and a set whose buffers only moved
   is the same set (desc_set_cached's key holds the descriptor's offset) */
static void dw_cbuf(DescWrites* d, VkDescriptorSet set, int vs_fs, int i, VkBuffer b, u64 off, u64 range) {
    vk_cb_dynamic_move(vs_fs, (u32)i, off);
    const VkDescriptorType type = vk_cb_dynamic_type(vs_fs, (u32)i);
    if (type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
        /* the same rule as a descriptor's own offset (VUID-VkWriteDescriptorSet-descriptorType-00327 and
           VUID-vkCmdBindDescriptorSets-pDynamicOffsets-01971): cb_get, cb_pad and cb_window_place align them */
        const u64 align = g_vk.props.limits.minUniformBufferOffsetAlignment;
        if (align && off % align && !g_cb_dyn_misaligned++)
            WARN("vulkan: constant buffer %d of set %d at offset %llu, not a multiple of the device's %llu\n", i, vs_fs,
                 (unsigned long long)off, (unsigned long long)align);
        g_cb_dyn[t_rc][vs_fs][i] = (u32)off;
        off &= ~(u64)UINT32_MAX;
    }
    dw_buffer(d, set, SNX_VKB_CB + (u32)i, type, b, off, range);
}
/* the dynamic offsets of set 0 (vertex) and, with fs, set 1 (fragment) into dyn, in the order of set and binding: the
   count */
/* The offsets probe: each bank a stage set binds, by why it is or isn't a window (0 a window, 1 a program without
   windows, 2 a bank past the uniform buffers, 3 a guest size under what the program reads, 4 a window that couldn't be
   placed), and of those the binds at another place than the slot's last, in a dynamic slot or not; the binds of each
   slot that took no window */
static struct {
    u64 binds[5], moves[5][2], last[2][18], slot[2][18];
    VkBuffer buf[2][18];
} g_cb_move;
static void cb_move_log(void) {
    static const char* const why[5] = {"windows", "programs without windows", "banks past the uniform buffers",
                                       "guest sizes under the reads", "windows not placed"};
    char line[600], slots[300];
    int at = 0, st = 0;
    for (int w = 0; w < 5; w++)
        at += snprintf(line + at, sizeof line - (size_t)at, "%s%s %llu (%llu moved, %llu of them dynamic)",
                       w ? ", " : "", why[w], (unsigned long long)g_cb_move.binds[w],
                       (unsigned long long)(g_cb_move.moves[w][0] + g_cb_move.moves[w][1]),
                       (unsigned long long)g_cb_move.moves[w][1]);
    for (int v = 0; v < 2; v++)
        for (int i = 0; i < 18 && st < (int)sizeof slots - 32; i++)
            if (g_cb_move.slot[v][i])
                st += snprintf(slots + st, sizeof slots - (size_t)st, " %s%d:%llu", v ? "f" : "v", i,
                               (unsigned long long)g_cb_move.slot[v][i]);
    LOG("vulkan: constant bank binds in the last 600 presents (offsets probe): %s; not windows by slot:%s\n", line,
        st ? slots : " none");
    memset(g_cb_move.binds, 0, sizeof g_cb_move.binds);
    memset(g_cb_move.moves, 0, sizeof g_cb_move.moves);
    memset(g_cb_move.slot, 0, sizeof g_cb_move.slot);
}
static u32 cb_dyn_offsets(u32* dyn, int fs) {
    u32 n = 0;
    for (int s = 0; s < 1 + !!fs; s++)
        for (u32 m = g_cb_dynamic.mask[s]; m; m &= m - 1) dyn[n++] = g_cb_dyn[t_rc][s][snx_ctz32(m)];
    return n;
}
/* vk_cb_window_epochs=1: one window of the staging ring for every bank of both stages' sets, the epoch, for each
   recording slot. Copies land in the ring's order, in the thread's one upload part (cb_page 0), after the epoch's
   base: a new copy past its 64 KiB starts the next epoch there, for every bank at once. A kept copy below the base
   (cb_get, cb_epoch_refuses) is copied again, at the head, so no bank pulls a window back. The GPU mirror's banks and
   the texture words, which have a part of their own (table_words), keep a window of their own */
static CbWindow g_cb_epoch[RC_SLOTS];
/* whether a kept copy of a windowed bank is out of the bank's window of this frame, where a fresh copy
   lands in it: binding the kept copy moved the window back, and the next fresh copy moved it on again, and with
   descriptor buffers or heaps each move is a new table (in one game's world a kept copy below the window was 294k of
   the 690k moves a 600 presents). A copy costs less than the table */
static int cb_window_refuses(int stage, int bank, VkBuffer b, u64 o, u32 sz, int windowed) {
    if (!windowed || (!g_vk.has_descriptor_buffers && !vk_heaps()) || (u32)bank >= DS_CBUFS) return 0;
    const int vs_fs = stage == 0 ? 0 : stage == 4 ? 1 : -1; /* the DS stages of the vertex and fragment sets */
    if (vs_fs < 0) return 0;
    const CbWindow* w = &g_cb_windows[t_rc][vs_fs][bank];
    return w->b && w->frame == vk_frame_id() + 1 && (w->b != b || o < w->base || o + sz > w->base + w->range);
}
static int cb_epoch_refuses(VkBuffer b, u64 o) {
    /* a ring chunk's (vk_stage_buffer_size), as the epoch's are: another chunk, or below the base */
    const CbWindow* e = &g_cb_epoch[t_rc];
    return g_settings.constant_buffer_window_epochs && e->b && e->frame == vk_frame_id() + 1 &&
           b != vk_mirror_buffer() && vk_stage_buffer_size(b) && (e->b != b || o < e->base);
}
/* page: the part of the draw thread's upload ring that the copy went into, cb_page(stage, bank) of its DS stage (a
   mesh program's too, whose set is the vertex one), or the texture words' own (VK_UPLOAD_WORDS + vs_fs) */
static int cb_window_place(int vs_fs, int bank, u32 page, VkBuffer b, u64 o, u32 sz, u64* base, u64* range) {
    CbWindow* w = &g_cb_windows[t_rc][vs_fs][bank];
    const u64 frame = vk_frame_id() + 1;
    const int epoch = g_settings.constant_buffer_window_epochs && b != vk_mirror_buffer() && bank != CB_WINDOW_WORDS;
    if (epoch) w = &g_cb_epoch[t_rc];
    if (w->b != b || w->frame != frame || o < w->base || o + sz > w->base + w->range) {
        /* the ring's chunks, and the GPU mirror, which is as big as guest memory (cb_get binds banks in it) */
        const VkBuffer mirror = vk_mirror_buffer();
        if (b != mirror && b == w->none && w->none_made == vk_ring_made()) {
            g_stats.n.cb_window[VK_CBW_ALONE]++;
            return 0;
        }
        if (b != mirror) g_stats.n.cb_window[VK_CBW_SEARCHED]++;
        const u64 size = b == mirror ? (u64)AS_SIZE : vk_stage_buffer_size(b),
                  align = g_vk.props.limits.minUniformBufferOffsetAlignment;
        u64 at = align ? o / align * align : o;
        /* a copy in the bank's part of the ring: the window starts at the part's start, and holds the whole part. At
           the copy, the part's copies before it were below the window (51k of 512k moves a 600 presents in one game's
           world), as were the copies that the draws kept from earlier in it */
        u64 start;
        if (!epoch && vk_stage_upload_part(page, b, o, &start) &&
            !(align && start % align) && o + sz <= start + 65536)
            at = start;
        if (!size) {
            w->none = b;
            w->none_made = vk_ring_made();
        }
        if (!size || at >= size || (o - at) & 15) {
            g_stats.n.cb_window[VK_CBW_ALONE]++;
            return 0;
        }
        const u64 reach = size - at < 65536 ? size - at : 65536;
        if (o + sz > at + reach) {
            g_stats.n.cb_window[VK_CBW_ALONE]++;
            return 0;
        }
        *w = (CbWindow){b, at, reach, frame, w->none, w->none_made};
    }
    *base = w->base;
    *range = w->range;
    g_stats.n.cb_window[VK_CBW_PLACED]++;
    return 1;
}
/* A program of the texture table (ShaderInfo.tex_table): its words, one for each plain texture slot, in a window of
   the staging ring at SNX_VKB_TEXWORDS (bank CB_WINDOW_WORDS of cb_window_place), the window's offset pushed at
   SH_PUSH_TEX_WORDS. The same words as the stage's last draw in this frame take the same bytes: the set and the push
   stay */
static struct {
    u32 words[SH_RECORD_FETCH_MAX + SH_MAXTEX], n;
    u64 frame;
    VkBuffer b;
    u64 o;
} g_table_words[RC_SLOTS][2];
static int table_words(DescWrites* d, VkDescriptorSet set, int vs_fs, const u32* words, u32 n) {
    const u32 bytes = (n * 4 + 15) & ~15u;
    const u64 frame = vk_frame_id() + 1;
    VkBuffer b;
    u64 o, base, range;
    if (g_table_words[t_rc][vs_fs].frame == frame && g_table_words[t_rc][vs_fs].n == n &&
        !memcmp(g_table_words[t_rc][vs_fs].words, words, n * 4)) {
        b = g_table_words[t_rc][vs_fs].b;
        o = g_table_words[t_rc][vs_fs].o;
    } else {
        /* in the stage's own part of the ring, where its window stays until the part is full: in the device ring the
           window moved after the 64 KiB of every other copy there (58k moves a 600 presents in one game's world) */
        u8* data = vk_stage_upload_own(bytes, 16, VK_UPLOAD_WORDS + (u32)vs_fs, &b, &o);
        if (!data) return 0;
        memset(data, 0, bytes);
        memcpy(data, words, n * 4);
        snx_le32_array(data, n);
        g_table_words[t_rc][vs_fs].frame = frame;
        g_table_words[t_rc][vs_fs].n = n;
        memcpy(g_table_words[t_rc][vs_fs].words, words, n * 4);
        g_table_words[t_rc][vs_fs].b = b;
        g_table_words[t_rc][vs_fs].o = o;
    }
    if (cb_window_place(vs_fs, CB_WINDOW_WORDS, VK_UPLOAD_WORDS + (u32)vs_fs, b, o, bytes, &base,
                        &range)) {
        g_cb_offsets[t_rc][vs_fs][CB_WINDOW_WORDS] = (u16)((o - base) >> 4);
        dw_buffer(d, set, SNX_VKB_TEXWORDS, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, b, base, (u32)range);
        return 1;
    }
    /* no window from it: bound alone, at the descriptor's alignment */
    if (o % vk_stage_align()) {
        u8* data = vk_stage(bytes, vk_stage_align(), &b, &o);
        if (!data) return 0;
        memset(data, 0, bytes);
        memcpy(data, words, n * 4);
        snx_le32_array(data, n);
        g_table_words[t_rc][vs_fs].frame = 0;
    }
    g_cb_offsets[t_rc][vs_fs][CB_WINDOW_WORDS] = 0;
    dw_buffer(d, set, SNX_VKB_TEXWORDS, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, b, o, bytes);
    return 1;
}
/* A draw's read-only storage buffer as the last lookup of its slot found it (vk_buf_get_storage), while nothing that
   lookup's checks read moved: in the same submission, no GPU-side write anywhere (gw), no write tracking epoch, no
   result added, no storage image, no surface and no write of the GPU mirror's programs since. The lookup would bind
   the same buffer and offset then. It found the guest run, checked the mirror's and the page cache's state and walked
   the granules of a range of about 6.5 MB, about 120 to 240 ns, once or twice a draw in one game. Kept only where the
   lookup bound the mirror, the page cache or a copy of the cache's own (vk_buf_kind): a pending graphics or compute
   result orders each read after its writer (a barrier, and the read noted for a later writer), and guest memory in
   place notes each read, which a hit would skip. A write in place through the page cache (vk_pages_written) moves
   nothing else */
typedef struct {
    u64 addr, align, sub, gw, adds, cs_adds, gfx_adds, img_adds, mirror_gen, pages_written, sync_wrote;
    u32 size, epoch, surf_epoch;
    VkBuffer b;
    u64 o;
} StorageRecent;
static StorageRecent g_storage_recent[RC_SLOTS][DS_GFX_STAGES][16];
static int storage_recent_same(const StorageRecent* a, const StorageRecent* b) {
    return a->addr == b->addr && a->size == b->size && a->align == b->align && a->sub == b->sub && a->gw == b->gw &&
           a->adds == b->adds && a->cs_adds == b->cs_adds && a->gfx_adds == b->gfx_adds && a->img_adds == b->img_adds &&
           a->mirror_gen == b->mirror_gen && a->pages_written == b->pages_written && a->epoch == b->epoch &&
           a->sync_wrote == b->sync_wrote && a->surf_epoch == b->surf_epoch;
}
/* with split sets (ShCaps.split_sets): the texture set stage_set_ made last for each stage's buffer set number (0 to 4) */
static VkDescriptorSet g_stage_tex_set[RC_SLOTS][5];
/* an indirect mesh draw's first group, which mesh_indirect copied for the draw: the uniform buffer stage_set binds */
static _Thread_local VkBuffer g_mesh_first; /* the draw's, as g_mesh_payload is */
static _Thread_local u64 g_mesh_first_off;
static void index_barrier(VkCommandBuffer cb, VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                          VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access);
/* The compute-task path's buffer for the draws of a frame (sm86.h): the record, the counts and the task programs'
   payloads, one buffer for each frame in flight and one for all of its draws, as the buffer's slots are cut to what a
   draw needs. g_mesh_payload is the frame's */
static VkBuffer g_mesh_payload_slot[VK_FRAMES];
/* the draw's: each thread's that sets up draws, as every draw clears them at its start */
static _Thread_local VkBuffer g_mesh_payload;
static _Thread_local u64 g_mesh_payload_bytes, g_mesh_groups, g_mesh_cap;
/* make the frame's buffer, once (it holds the most slots any task program's payload takes) */
static VkBuffer mesh_payload(void) {
    const u32 slot = vk_frame_slot();
    if (!g_mesh_payload_slot[slot]) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                 .size = SNX_MESH_PAYLOAD_BYTES,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                          VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                                 .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
        DevMemWant ai = {.at = DM_DEVICE};
        DevMem mem;
        if (VK_OK(vk_buffer_create(&bi, &ai, &g_mesh_payload_slot[slot], &mem, NULL)))
            vk_mem_track(mem, VK_OWN_ENCODER);
    }
    return g_mesh_payload_slot[slot];
}
/* the compute pipelines of the path's task programs: a program's compute module, in the layout a draw's sets bind
   (vk_playout of its arrays), which a pipeline keeps the sample of while a program is drawn */
typedef struct {
    const VkSh* sh;
    u32 arrays;
    VkPipeline pipe;
} MeshTaskPipe;
static MeshTaskPipe g_mesh_task_pipes[64];
static u32 g_mesh_task_pipe_n;
static VkPipeline mesh_task_pipe(const VkSh* sh, u32 arrays) {
    for (u32 i = 0; i < g_mesh_task_pipe_n; i++)
        if (g_mesh_task_pipes[i].sh == sh && g_mesh_task_pipes[i].arrays == arrays) return g_mesh_task_pipes[i].pipe;
    if (!sh || !sh->spv || g_mesh_task_pipe_n == sizeof g_mesh_task_pipes / sizeof g_mesh_task_pipes[0]) {
        LOG_LIMIT(4, "vulkan: a task program's compute module: %s\n",
                  !sh ? "no program" : !sh->spv ? "no SPIR-V kept" : "too many task programs");
        return VK_NULL_HANDLE;
    }
    VkPipeline p = VK_NULL_HANDLE;
    /* with descriptor buffers the pipeline reads them, and says so (VUID-vkCmdDispatch-None-08114). The task program's
       lanes are a warp's (sm86.h): a subgroup of 32, whole where the workgroup is */
    const VkPipelineCreateFlags flags =
        g_vk.has_descriptor_buffers ? VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT : 0;
    VkResult r = snx_vk_compute_pipeline_flags(g_vk.dev, vk_pipeline_cache(), vk_playout_compute(arrays), sh->spv,
                                               (size_t)sh->nspv * 4, 32, (sh->si.mesh.threads % 32) == 0, flags, &p);
    if (r != VK_SUCCESS) {
        LOG_LIMIT(4, "vulkan: a task program's compute pipeline failed: VkResult %d\n", (int)r);
        return VK_NULL_HANDLE;
    }
    g_mesh_task_pipes[g_mesh_task_pipe_n++] = (MeshTaskPipe){sh, arrays, p};
    return p;
}
/* The compute-task path's task program, dispatched before its mesh draw: the record at the buffer's first four words
   zeroed, the dispatch (groups task workgroups, the draw's first among them), and the barrier that makes the payloads,
   the counts and the record the mesh draw's. Recorded outside a render pass: a dispatch cannot be in one */
static int mesh_task_dispatch(const VkSh* task, u32 arrays, VkDescriptorSet set, int indirect, VkBuffer abuf, u64 aoff,
                              u32 groups) {
    VkPipeline pipe = mesh_task_pipe(task, arrays);
    if (!pipe || !set) {
        LOG_LIMIT(4, "vulkan: a mesh task dispatch: pipeline %d, set %d, %u task programs\n", pipe != VK_NULL_HANDLE,
                  set != VK_NULL_HANDLE, g_mesh_task_pipe_n);
        return 0;
    }
    vk_render_end();
    VkCommandBuffer cb = vk_cmd();
    /* The buffer is the frame's: the draw before this one read it, and a dispatch of a draw that ended between them
       (its pipeline could not be made) still writes it. Both go before the record's fill */
    index_barrier(cb,
                  VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT |
                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                  VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                      VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT,
                  VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    rec_CmdFillBuffer(cb, g_mesh_payload, 0, 16, 0);
    /* the fill, and an indirect draw's record that mesh_indirect copied (its own barrier is the draw's), reach the
       dispatch: its indirect count from the copy, the record and the buffer from the fill */
    index_barrier(cb, VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                  VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                      VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vk_descriptors_bind_compute(cb, vk_playout_compute(arrays), (u32)shader_vk_set(ST_TS), set);
    /* the vec4 at 0: the flag that makes the first workgroup the uniform buffer's (sm86.h's workgroup_index), and the
       slots the buffer holds above it */
    u32 pc[4] = {0, 0, SH_PUSH_GPU_MESH_FIRST | (u32)g_mesh_cap << 8, 0};
    rec_CmdPushConstants(cb, vk_playout_compute(arrays), VK_PUSH_STAGES, 0, sizeof pc, pc);
    if (indirect)
        rec_CmdDispatchIndirect(cb, abuf, aoff);
    else
        rec_CmdDispatch(cb, groups, 1, 1);
    index_barrier(cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                  VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                  VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                  VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT |
                      VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
    return 1;
}
/* whether a stage of the draw that binds its global memory by descriptor (tessellation, geometry, task, mesh) writes
   a buffer: the vertex and fragment stages' writable buffers then take the descriptor's alignment too, as repeated
   bindings of one writable range in a draw name one storage (vk_buf_copy_writable): read by address at any word, an
   earlier result could be taken in place where the descriptor's binding composes a copy, and the two land over each
   other */
static int draw_writes_by_descriptor(const VkDrawStorage* draw) {
    for (int st = 0; st < VK_DRAW_STAGES; st++) {
        if (st == ST_VS || st == ST_FS) continue;
        for (int i = 0; i < draw->n[st]; i++)
            if (draw->b[st][i].writable) return 1;
    }
    return 0;
}
/* Constant buffers by device address (ShaderInfo.cb_bda): each bank the program has gets its bytes as cb_get gives
   them, and the stage's table names them (SH_CB_TABLE_ENTRY: address, size, a zero word), in staging, which the draw
   pushes at SH_PUSH_CB_TABLE (g_cb_table). The program reads 0 past a bank's size, as a descriptor's range read 0, and
   no descriptor, window or dynamic offset is bound for a bank. A table the same as the stage's last in the frame is
   not staged again (vk_stage lives for the frame) */
static u64 g_cb_table[RC_SLOTS][5];
/* What a stage's table was made of: its banks (guest address, or inline block and generation, and size) and every
   count that cb_kept and cb_lives ask of a kept entry. While all hold, each bank's lookup would keep its entry, which
   binds what the table names: the table is taken with no lookup. While only some banks changed, the others take their
   entries from the last table with no lookup. A bank whose lookup kept no entry (a pending result: for this draw
   only) is looked up again by the next draw (ok, by bank) */
typedef struct {
    u64 a[18], gen[18];
    const u8* in[18];
    u32 sz[18];
    u32 banks, epoch, ok; /* ok: the banks whose entries hold while the counts do */
    u64 adds, gw, sub, frame, drops, present;
} CbTableKey;
static struct {
    u8 t[SH_CB_TABLE_BYTES];
    u32 bytes;
    u64 frame, at;
    CbTableKey key;
} g_cb_table_last[RC_SLOTS][5];
static void cb_table_key(const DsState* ds, int stage, const VkSh* s, u32 banks, CbTableKey* k) {
    k->banks = banks | (u32)stage << 24;
    for (u32 m = banks; m; m &= m - 1) {
        const u32 i = snx_ctz32(m);
        const DsCbBlock in = ds_cb_inline(ds, stage, i);
        k->in[i] = in.bytes;
        k->gen[i] = in.bytes ? ds_cb_inline_gen(ds, stage, i) : 0;
        k->a[i] = in.bytes ? 0 : ds->bind.cb_addr[stage][i];
        k->sz[i] = cb_range(ds, stage, s, (int)i);
    }
    k->epoch = vk_ww_epoch();
    k->adds = cb_adds();
    k->gw = gpu_mem_generation();
    k->sub = vk_submit_number();
    k->frame = vk_frame_id();
    k->drops = vk_buf_own_drops();
    k->present = g_vk_present;
}
/* the banks of y whose entries x, the last table's key, holds still */
static u32 cb_table_key_same(const CbTableKey* x, const CbTableKey* y) {
    if (!x->ok || (x->banks ^ y->banks) >> 24 || x->epoch != y->epoch || x->adds != y->adds || x->gw != y->gw ||
        x->sub != y->sub || x->frame != y->frame || x->drops != y->drops || x->present != y->present)
        return 0;
    u32 same = 0;
    for (u32 m = x->ok & y->banks & 0x3FFFFu; m; m &= m - 1) {
        const u32 i = snx_ctz32(m);
        if (x->a[i] == y->a[i] && x->in[i] == y->in[i] && x->gen[i] == y->gen[i] && x->sz[i] == y->sz[i])
            same |= 1u << i;
    }
    return same;
}
/* a memory bank of a stage's table that the mirror refused (cb_slot): where only the renderer's inline writes are
   newer than its guest bytes, its version (cbv_bank), as cb_get gives it at the end of its checks. The mirror's read
   already noted the bank's range for the sync (vk_mirror_track), cb_get keeps no entry of a bank with newer bytes, and
   cbv_bank checks that nothing else holds newer bytes of the bank (vk_cbv_alone, or vk_cbv_landed_alone where the
   entries landed since the ring's flush and the word log holds their words). Results of the compute queue there
   land first, as in cb_get. 0 where it is not such a version: cb_get looks the bank up. In one game's world about
   10,700 banks a present took cb_get's way at about 210 ns, and this way at about 175 */
static int cb_table_version(const DsState* ds, int stage, int i, u32 sz, VkBuffer* b, u64* o) {
    const u64 a = ds->bind.cb_inline[stage][i] == DS_CB_MEMORY ? ds->bind.cb_addr[stage][i] : 0;
    if (!a || g_settings.draw_state_check || g_draw_depth != 1 ||
        !(atomic_load_explicit(&g_cbv_any, memory_order_relaxed) || vk_cbv_landed_any()) || !vk_gmmu_resolve_on())
        return 0;
    u64 cpu = 0;
    if (gmmu_run(a, sz, &cpu) != sz) return 0;
    if (atomic_load_explicit(&g_cs_any, memory_order_relaxed)) vk_compute_mem_need(a, sz);
    return cbv_bank(stage, i, a, cpu, sz, vk_stage_align(), 0, b, o);
}
static int cb_table(const DsState* ds, int stage, const VkSh* s, int set) {
    const u32 banks = s->si.cbuf_mask & 0x3FFFFu;
    if ((u32)set >= 5) return 0;
    if (!banks) {
        g_cb_table[t_rc][set] = 0;
        return 1;
    }
    __typeof__(g_cb_table_last[0][0])* last = &g_cb_table_last[t_rc][set];
    const int memo = !g_settings.draw_state_check && (u32)stage < DS_GFX_STAGES;
    CbTableKey k;
    u32 same = 0;
    const u32 bytes = (32 - snx_clz32(banks)) * SH_CB_TABLE_ENTRY;
    if (memo) {
        cb_table_key(ds, stage, s, banks, &k);
        same = cb_table_key_same(&last->key, &k);
        if (same == banks && last->bytes == bytes) {
            g_cb_table[t_rc][set] = last->at;
            g_cb_tables_memo++;
            return 1;
        }
    }
    u8 t[SH_CB_TABLE_BYTES] = {0};
    u32 kept = same;
    for (u32 m = banks; m; m &= m - 1) {
        const int i = (int)snx_ctz32(m);
        if (same >> i & 1) { /* its entry in the last table holds */
            memcpy(t + i * SH_CB_TABLE_ENTRY, last->t + i * SH_CB_TABLE_ENTRY, SH_CB_TABLE_ENTRY);
            g_cb_banks_memo++;
            continue;
        }
        const u32 sz = cb_range(ds, stage, s, i);
        VkBuffer b;
        u64 o;
        if (!cb_get(ds, stage, i, sz, 0, &b, &o)) return last->key.ok = 0, 0;
        snx_st_le64(t + i * SH_CB_TABLE_ENTRY, vk_buffer_address(b) + o);
        snx_st_le32(t + i * SH_CB_TABLE_ENTRY + 8, sz);
        const CbEntry* e = &g_cb[t_rc].slot[stage][i];
        if (memo && (k.in[i] ? e->in == k.in[i] : e->a && e->a == k.a[i])) kept |= 1u << i;
    }
    const u64 frame = vk_frame_id();
    if (last->frame == frame && last->bytes == bytes && !memcmp(last->t, t, bytes)) {
        g_cb_table[t_rc][set] = last->at;
        g_cb_tables_kept++;
    } else {
        VkBuffer tb;
        u64 to;
        u8* p = vk_stage(bytes, 16, &tb, &to);
        last->key.ok = 0;
        if (!p) return 0;
        memcpy(p, t, bytes);
        memcpy(last->t, t, bytes);
        last->bytes = bytes;
        last->frame = frame;
        last->at = g_cb_table[t_rc][set] = vk_buffer_address(tb) + to;
        g_cb_tables_staged++;
    }
    /* The counts were taken before the lookups, and each only grows: a later draw that finds them all the same
       had nothing change since then, during the lookups too, and every entry they made or kept still holds */
    if (memo) {
        last->key = k;
        last->key.ok = kept;
    }
    return 1;
}
/* draw_slots (docs/dev/draw-path-rewrite.md, option A): the constant buffer slots of each graphics stage. A slot keeps
   the input it resolved (the guest address and size, or the inline block, its generation and size) and the device
   address its stage's table names for it, and a bit says it holds. Events clear the bits (slots_events): the clock of
   uma.c's events (vk_uma_slot_clock) ends every slot read in place, and a new frame every inline block's copy, whose
   ring part lives through its frame. A draw takes a slot whose bit is set and whose input is the same with no lookup,
   and looks up only the others, each alone. In place, the GPU reads guest memory itself when it runs the draw, as the
   console's GPU does: a CPU write is no event, and no copy is made. A bank that is read neither way (a result pending
   over it, a range in no region, the buffer cache's copy) is looked up at each draw (cb_get), as before */
enum { CBS_PLACE = 1, CBS_INLINE, CBS_MIRROR };
/* What keeps a slot read in place (slot_in_place_holds): its region (vk_uma_hold_check) and the region clock it saw,
   the count of writes in place it saw, and the submission and the barrier its read's stamps are of */
typedef struct {
    VkUmaHold hold;
    u64 rclock, writes, sub, bar, owned; /* owned: own_gen() it saw */
} SlotLife;
static SlotLife slot_life(const VkUmaHold* h, u64 rclock, u64 writes) {
    return (SlotLife){.hold = *h, .rclock = rclock, .writes = writes, .sub = vk_submit_number(),
                      .bar = vk_uma_barrier_no(), .owned = own_gen()};
}
typedef struct {
    u64 a, gen, dev, off;
    u64 cpu, c1, wgen; /* CBS_MIRROR: the bank's guest CPU address, and C1's generations when the mirror served it */
    SlotLife life; /* read in place */
    const u8* in;
    VkBuffer buf;
    u32 sz, kind;
} CbSlot;
static struct {
    CbSlot cb[DS_GFX_STAGES][18];
    u32 valid[DS_GFX_STAGES], inl[DS_GFX_STAGES]; /* the slots that hold, and which of them are inline blocks */
    u64 clock, frame; /* vk_uma_slot_clock() and vk_frame_id() + 1 when the bits last took the events */
    struct {
        u64 at, frame;
        u32 stage, banks;
    } table[5]; /* each set's last table: made in that frame of the stage's slots, while all of them held */
} g_slots[RC_SLOTS];
void vk_render_slot_counts(u64 n[40]) {
    for (u32 k = 0; k < 40; k++) n[k] = k < SLOT_N ? g_slot_total[k] + g_slot_n[k] : 0;
}
_Static_assert(SLOT_N <= 40 && SLOT_WRONG == VK_SLOT_N_TEST_WRONG && SLOT_SEAL_KEPT == VK_SLOT_N_TEST_SEAL_KEPT &&
                   SLOT_MIRROR == VK_SLOT_N_TEST_MIRROR,
               "vk_render_slot_counts' rows, as vk.h numbers them for the tests");
static void slot_wrong(const char* what) {
    g_slot_n[SLOT_WRONG]++;
    draw_differs(what);
}
/* the events since the last draw: the bits of the slots they end are cleared */
static void slots_events(void) {
    __typeof__(g_slots[0])* sl = &g_slots[t_rc];
    const u64 clock = vk_uma_slot_clock(), frame = vk_frame_id() + 1;
    if (sl->clock != clock || !clock) {
        for (u32 st = 0; st < DS_GFX_STAGES; st++) {
            g_slot_n[SLOT_EV_MAP] += snx_popcount64(sl->valid[st] & ~sl->inl[st]);
            sl->valid[st] &= sl->inl[st];
        }
        sl->clock = clock;
    }
    if (sl->frame != frame) {
        for (u32 st = 0; st < DS_GFX_STAGES; st++) sl->valid[st] &= ~sl->inl[st];
        sl->frame = frame;
    }
}
/* draw_state_check=1, for a slot read in place that a draw keeps: every check that would keep the range off guest
   memory in place asked again (vk_buf_fast_why: a result of any kind, the mirror's writes, a storage image, a release,
   bytes the GPU owns, the region), then the range read in place again with no memo, at the same buffer and offset,
   with no barrier that the kept slot left out */
static void slot_check(const char* what, u64 a, u64 len, VkBuffer buf, u64 off) {
    u64 cpu = 0, o;
    VkBuffer b;
    char line[160];
    const char* why = vk_buf_fast_why(a, len, buf, off);
    if (why) {
        snprintf(line, sizeof line, "%s slot, over %s", what, why);
        slot_wrong(line);
        return;
    }
    const u64 barriers = vk_uma_barrier_count();
    if (gmmu_run(a, len, &cpu) < len || !vk_uma_read_cpu(cpu, len, 1, 1, &b, &o) || b != buf || o != off) {
        snprintf(line, sizeof line, "%s slot, which is not read in place there now", what);
        slot_wrong(line);
    }
    if (vk_uma_barrier_count() != barriers) {
        snprintf(line, sizeof line, "%s slot, which left out a barrier", what);
        slot_wrong(line);
    }
}
/* A slot read in place holds past the events of other ranges: a change of another region or of other pages' blk bits,
   and a write in place elsewhere. A change of its own region or a blk bit on its own pages ends it. A new submission, a
   barrier, or a write in place over its pages since the last barrier only asks its read's stamps again
   (vk_uma_restamp: the region's use by the submission, the read for later writes, the barrier after a write): no
   lookup. Each kind is counted, and the slot asks its own pages only when its count moved */
static int slot_in_place_holds(SlotLife* l, u64 len) {
    const u64 w = vk_uma_writes(), r = vk_uma_region_clock(), sub = vk_submit_number(), bar = vk_uma_barrier_no();
    if (l->rclock != r) {
        if (!vk_uma_hold_check(&l->hold, len)) {
            g_slot_n[SLOT_EV_REGION]++;
            return 0;
        }
        l->rclock = r;
    }
    /* pages the GPU took since: where some of its own are owned, guest memory has not their newest bytes */
    const u64 og = own_gen();
    if (l->owned != og) {
        u64 h;
        if (own_any() && own_hash(l->hold.cpu, len, &h)) {
            g_slot_n[SLOT_EV_REGION]++;
            return 0;
        }
        l->owned = og;
    }
    int stamp = 0;
    if (l->writes != w) {
        if (vk_uma_written_since_barrier(l->hold.cpu, len)) stamp = SLOT_EV_WRITE;
        l->writes = w;
    }
    if (!stamp && l->sub != sub) stamp = SLOT_EV_SUB;
    if (!stamp && l->bar != bar) stamp = SLOT_EV_BAR;
    if (!stamp) return 1;
    g_slot_n[stamp]++;
    if (!vk_uma_restamp(&l->hold, len)) {
        g_slot_n[SLOT_EV_GONE]++;
        return 0;
    }
    l->sub = vk_submit_number();
    l->bar = vk_uma_barrier_no(); /* after the restamp's own barrier */
    return 1;
}
/* nvn_binds (option B of docs/dev/draw-path-rewrite.md, its first step): the guest address of [gva, gva + len) from
   the front end's translation at the bind, of base_len bytes at base_gva (DsBindings.cpu): 0 where there is none, it
   does not hold all of the range, or the mappings changed since it was made */
static u64 bind_hint(const DsState* ds, u64 base_gva, u64 base_cpu, u64 base_len, u64 gva, u64 len) {
    if (!g_settings.nvn_binds || !base_cpu || ds->bind.cpu.gen != gpu_map_gen_fast() || gva < base_gva ||
        gva - base_gva >= base_len || len > base_len - (gva - base_gva))
        return 0;
    return base_cpu + (gva - base_gva);
}
/* a slot's read in place of [gva, gva + len): vk_uma_read_at, or with nvn_binds=2 from the bind's translation hint, with
   no walk of the GMMU. With nvn_binds=1 the walk is made and compared with the hint */
static int slot_read_at(u64 gva, u64 hint, u64 len, u64 align, VkBuffer* b, u64* o, VkUmaHold* h) {
    if (g_settings.nvn_binds && !hint) g_slot_n[SLOT_B_NONE]++;
    if (hint && (g_settings.nvn_binds == 1 || g_settings.draw_state_check)) {
        u64 cpu = 0;
        if (gmmu_run(gva, len, &cpu) < len || cpu != hint)
            slot_wrong("the bind's translation");
        else if (g_settings.nvn_binds == 1)
            g_slot_n[SLOT_B_AGREE]++;
    }
    if (hint && g_settings.nvn_binds == 2) {
        g_slot_n[SLOT_B_TAKEN]++;
        return vk_uma_read_cpu_at(hint, len, align, b, o, h);
    }
    return vk_uma_read_at(gva, len, align, b, o, h);
}
/* bank i of the stage as its slot e has it, looked up again where it does not hold: its device address. 2 for a slot
   that held, 1 for one looked up again, 0 for a lookup that failed */
static int cb_slot(const DsState* ds, int stage, int i, u32 sz, CbSlot* e, u64* dev) {
    __typeof__(g_slots[0])* sl = &g_slots[t_rc];
    const DsCbBlock in = ds_cb_inline(ds, stage, (u32)i);
    const u64 a = in.bytes ? 0 : ds->bind.cb_addr[stage][i], gen = in.bytes ? ds_cb_inline_gen(ds, stage, (u32)i) : 0;
    const u32 bit = 1u << i;
    if ((sl->valid[stage] & bit) && e->a == a && e->in == in.bytes && e->gen == gen && e->sz == sz &&
        (e->kind != CBS_PLACE || slot_in_place_holds(&e->life, sz)) &&
        (e->kind != CBS_MIRROR ||
         (g_draw_depth == 1 && !g_settings.draw_state_check && c1_holds(e->c1, &e->wgen, e->cpu, sz)))) {
        g_slot_n[SLOT_KEPT]++;
        if (e->kind == CBS_MIRROR) g_c1_n[0]++; /* C1: the mirror's answer kept */
        if (e->kind == CBS_INLINE) { /* counted as cb_get counts a block it keeps */
            g_stats.n.cb[VK_CB_INLINE_KEPT]++;
            g_stats.n.inl[inline_kind(in, sz)][0]++;
        }
        if (g_settings.draw_state_check && e->kind == CBS_PLACE) slot_check("constant buffer", a, sz, e->buf, e->off);
        *dev = e->dev;
        return 2;
    }
    sl->valid[stage] &= ~bit;
    sl->inl[stage] &= ~bit;
    VkBuffer b;
    u64 o;
    /* the clock before the read: a change of the mappings during it (another thread) leaves the slot to the next
       draw. The counts the slot saw are taken before it too, and its stamps after it (its own barrier) */
    const u64 clock = sl->clock, writes = vk_uma_writes(), rclock = vk_uma_region_clock();
    VkUmaHold hold;
    u64 oh;
    const u64 bound = ds->bind.cb_size[stage][i] ? ds->bind.cb_size[stage][i] : 0x10000;
    if (a && clock && vk_uma() && !vk_uma_imports_dear() &&
        slot_read_at(a, bind_hint(ds, a, ds->bind.cpu.cb[stage][i], bound, a, sz), sz, 16, &b, &o, &hold) &&
        !(own_any() && own_hash(hold.cpu, sz, &oh))) {
        *e = (CbSlot){.a = a, .sz = sz, .kind = CBS_PLACE, .buf = b, .off = o, .life = slot_life(&hold, rclock, writes),
                      .dev = vk_buffer_address(b) + o};
        if (vk_uma_slot_clock() == clock) sl->valid[stage] |= bit;
        g_slot_n[SLOT_PLACE]++;
        *dev = e->dev;
        return 1;
    }
    /* a bank that the GPU mirror serves: the mirror's address of its bytes, as a bank read from the draw's block takes
       it (cb_address). cb_get would look it up in the buffer cache, as the mirror holds its pages, and with host
       imports read it in place: 56,235 ranges in 600 presents of one open world on an RTX 4090, against 1,563 */
    const u64 c1 = c1_gen(), w = vk_cbv_wgen(); /* before the mirror's answer */
    u64 mcpu = 0;
    if (a && g_draw_depth == 1 && !g_settings.draw_state_check && vk_mirror_bank(a, sz, &mcpu)) {
        g_slot_n[SLOT_MIRROR]++;
        *dev = vk_mirror_address() + mcpu;
        /* kept while C1's generations hold (c1_holds) */
        *e = (CbSlot){.a = a, .sz = sz, .kind = CBS_MIRROR, .dev = *dev, .cpu = mcpu, .c1 = c1, .wgen = w};
        sl->valid[stage] |= bit;
        return 1;
    }
    if (!cb_table_version(ds, stage, i, sz, &b, &o) && !cb_get(ds, stage, i, sz, 0, &b, &o)) return 0;
    *dev = vk_buffer_address(b) + o;
    if (in.bytes) { /* in this frame's ring (cb_get's CB_FRAME entry) */
        *e = (CbSlot){.in = in.bytes, .gen = gen, .sz = sz, .kind = CBS_INLINE, .dev = *dev};
        sl->valid[stage] |= bit;
        sl->inl[stage] |= bit;
        g_slot_n[SLOT_INLINE]++;
    } else {
        e->kind = 0;
        g_slot_n[SLOT_LOOKUP]++;
    }
    return 1;
}
/* cb_table with draw_slots: each bank from its slot, and the set's last table taken whole while every slot held */
static int cb_table_slots(const DsState* ds, int stage, const VkSh* s, int set) {
    const u32 banks = s->si.cbuf_mask & 0x3FFFFu;
    if ((u32)set >= 5 || (u32)stage >= DS_GFX_STAGES) return cb_table(ds, stage, s, set);
    if (!banks) {
        g_cb_table[t_rc][set] = 0;
        return 1;
    }
    __typeof__(g_slots[0])* sl = &g_slots[t_rc];
    slots_events();
    const u64 frame = vk_frame_id() + 1;
    u32 held = banks;
    u8 t[SH_CB_TABLE_BYTES] = {0};
    const u32 bytes = (32 - snx_clz32(banks)) * SH_CB_TABLE_ENTRY;
    for (u32 m = banks; m; m &= m - 1) {
        const int i = (int)snx_ctz32(m);
        const u32 sz = cb_range(ds, stage, s, i);
        u64 dev;
        const int got = cb_slot(ds, stage, i, sz, &sl->cb[stage][i], &dev);
        if (!got) return 0;
        if (got != 2) held &= ~(1u << i);
        snx_st_le64(t + i * SH_CB_TABLE_ENTRY, dev);
        snx_st_le32(t + i * SH_CB_TABLE_ENTRY + 8, sz);
    }
    /* every bank's slot held: the set's last table, if this stage made it in this frame of the same slots, names the
       same addresses */
    __typeof__(sl->table[0])* last = &sl->table[set];
    if (held == banks && last->frame == frame &&
        last->stage == (u32)stage && last->banks == banks && !g_settings.draw_state_check) {
        g_cb_table[t_rc][set] = last->at;
        g_slot_n[SLOT_TABLE_KEPT]++;
        return 1;
    }
    __typeof__(g_cb_table_last[0][0])* prev = &g_cb_table_last[t_rc][set];
    if (prev->frame == vk_frame_id() && prev->bytes == bytes && !memcmp(prev->t, t, bytes)) {
        g_cb_table[t_rc][set] = prev->at;
        g_slot_n[SLOT_TABLE_SAME]++;
    } else {
        VkBuffer tb;
        u64 to;
        u8* p = vk_stage(bytes, 16, &tb, &to);
        if (!p) return 0;
        memcpy(p, t, bytes);
        memcpy(prev->t, t, bytes);
        prev->bytes = bytes;
        prev->frame = vk_frame_id();
        prev->at = g_cb_table[t_rc][set] = vk_buffer_address(tb) + to;
        prev->key.ok = 0; /* cb_table's memo: not this table's */
        g_slot_n[SLOT_TABLE_STAGED]++;
    }
    *last = (__typeof__(*last)){.at = prev->at, .frame = frame, .stage = (u32)stage, .banks = banks};
    if ((sl->valid[stage] & banks) != banks) last->frame = 0; /* a bank looked up at each draw: no table kept */
    return 1;
}
/* draw_slots=2: the slots of a draw's other bindings read in place: its vertex streams (by binding), its index buffer,
   and each stage's read-only storage buffers. Each keeps its range, the buffer and offset it was read at and what
   holds it, as a constant buffer slot read in place does (the clock of uma.c's events, the region's generations, the
   writes in place). A slot holds a range at least as long as the draw asks of it, at the same address and alignment */
typedef struct {
    u64 gva, len, off;
    VkBuffer buf;
    SlotLife life;
} InSlot;
#define IN_SLOT_INDEX 32
typedef struct {
    InSlot s[IN_SLOT_INDEX + 1];
    u64 valid, clock;
} InSlots;
static InSlots g_in_slots[RC_SLOTS];                 /* the vertex streams and the index buffer */
static InSlots g_st_slots[RC_SLOTS][DS_GFX_STAGES]; /* each stage's read-only storage buffers */
/* slot i of sl for len bytes at gva, at an offset that is a multiple of align: kept, or read in place again. 0 where it
   is not read in place (a result pending over it, a range in no region, guest memory copied): the caller looks it up
   the old way. k: the count of kept slots, and k + 1 of those read in place */
static int in_slot_try(InSlots* sl, u32 i, u64 gva, u64 hint, u64 len, u64 align, const char* what, u32 k,
                       VkBuffer* buf, u64* off) {
    if (!gva || !len || len > 0xFFFFFFFFull || !vk_uma() || vk_uma_imports_dear())
        return 0;
    const u64 clock = vk_uma_slot_clock();
    if (sl->clock != clock || !clock) {
        g_slot_n[SLOT_EV_MAP] += snx_popcount64(sl->valid);
        sl->valid = 0;
        sl->clock = clock;
    }
    InSlot* e = &sl->s[i];
    const u64 bit = 1ull << i;
    if ((sl->valid & bit) && e->gva == gva && len <= e->len && !(e->off % align) &&
        slot_in_place_holds(&e->life, e->len)) {
        g_slot_n[k]++;
        if (g_settings.draw_state_check) slot_check(what, gva, e->len, e->buf, e->off);
        *buf = e->buf;
        *off = e->off;
        return 1;
    }
    sl->valid &= ~bit;
    if (!clock) return 0;
    const u64 writes = vk_uma_writes(), rclock = vk_uma_region_clock();
    VkUmaHold hold;
    u64 oh;
    if (!slot_read_at(gva, hint, len, align, buf, off, &hold)) return 0;
    if (own_any() && own_hash(hold.cpu, len, &oh)) return 0; /* the GPU owns some of its pages: the old lookup */
    *e = (InSlot){.gva = gva, .len = len, .off = *off, .buf = *buf, .life = slot_life(&hold, rclock, writes)};
    if (vk_uma_slot_clock() == clock) sl->valid |= bit;
    g_slot_n[k + 1]++;
    return 1;
}
/* the tests' slot (tests/vulkan_cb_slots.inc's check_slot_events): 2 where it held, 1 where it was read in place
   again, 0 where it is not read in place */
static InSlots g_test_slots;
int vk_render_slot_probe(u64 gva, u64 len, VkBuffer* buf, u64* off) {
    const u64 kept = g_slot_n[SLOT_IN_KEPT];
    if (!in_slot_try(&g_test_slots, 0, gva, 0, len, 4, "test", SLOT_IN_KEPT, buf, off)) return 0;
    return g_slot_n[SLOT_IN_KEPT] != kept ? 2 : 1;
}
/* a vertex stream's binding: its slot, else vin_get */
static int vin_slot_get_c1(u32 binding, u64 gva, u64 hint, u64 len, u64 align, u64 c1, VkBuffer* buf, u64* off) {
    if (binding < IN_SLOT_INDEX &&
        in_slot_try(&g_in_slots[t_rc], binding, gva, hint, len, align, "vertex stream", SLOT_IN_KEPT, buf, off))
        return 1;
    g_slot_n[SLOT_IN_LOOKUP]++;
    return vin_get_c1(gva, len, align, c1, buf, off);
}
static int vin_slot_get(u32 binding, u64 gva, u64 hint, u64 len, u64 align, VkBuffer* buf, u64* off) {
    return vin_slot_get_c1(binding, gva, hint, len, align, 0, buf, off);
}
/* a draw's indices, bytes of them at at of the index buffer the guest bound at ia, its last byte at end: the slot of the
   whole buffer (up to 16 MiB), which the draws that read other indices of it keep, else vin_get of the draw's own */
static int index_slot_get(const DsState* ds, u64 ia, u64 end, u64 at, u64 bytes, u64 align, VkBuffer* buf, u64* off) {
    const u64 whole = end >= ia ? end - ia + 1 : 0;
    const DsBindings* b = &ds->bind;
    if (whole && whole <= (16u << 20) && at + bytes <= whole &&
        in_slot_try(&g_in_slots[t_rc], IN_SLOT_INDEX, ia, bind_hint(ds, b->cpu.ix_addr, b->cpu.ix, b->cpu.ix_len, ia, whole),
                    whole, align, "index buffer", SLOT_IN_KEPT, buf, off)) {
        *off += at;
        return 1;
    }
    g_slot_n[SLOT_IN_LOOKUP]++;
    return vin_get(ia + at, bytes, align, buf, off);
}
static struct {
    u64 serial;
    int ok;
    u32 nb;
    u64 gva[18];
    u32 reads[18], gsz[18];
    u8 bi[18], way[18], has_tw;
} g_stage_cb[RC_SLOTS][2];
static VkDescriptorSet stage_set_(const DsState* ds, int stage, VkSh* s, Surf** rt, Surf* zt, u32 n, int* zt_ro,
                                  u32* fb, u64* scaled, TexRes* res, const VkDrawStorage* draw, DrawImages* images,
                                  const ScreenSlots* screen, const XfbBind* xfb) {
    VkDescriptorSetLayout layout = g_vk_dslayout[s->indexed][shader_vk_set(s->stage)];
    VkDescriptorSet set = VK_NULL_HANDLE; /* the writes take it once their contents are known (desc_set_cached) */
    DescWrites d;
    d.n = 0;
    d.cb_addr = vk_cb_addr_mask(&s->si);
    /* the profiler's zones of a stage's set: its constant buffers, storage buffers, textures and the set itself */
    SNX_ZONE_TV(zcb, "shader: stage set constants", s->si.cbuf_mask,
                 "stage %d, cb mask %08x, hash %016llx", stage, s->si.cbuf_mask, (unsigned long long)s->hash);
    const int vs_fs = shader_vk_set(s->stage);
    if ((u32)vs_fs < 2) {
        memset(g_cb_dyn[t_rc][vs_fs], 0, sizeof g_cb_dyn[t_rc][0]);
        g_cb_base_mask[t_rc][vs_fs] = 0;
        g_cb_rec_mask[t_rc][vs_fs] = 0;
        g_stage_cb[t_rc][vs_fs].serial = g_vk_drawing;
        g_stage_cb[t_rc][vs_fs].ok = 0;
        g_stage_cb[t_rc][vs_fs].nb = 0;
        g_stage_cb[t_rc][vs_fs].has_tw = 0;
    }
    if (s->si.cb_bda && !(g_settings.draw_slots ? cb_table_slots : cb_table)(ds, stage, s, vs_fs))
        return VK_NULL_HANDLE;
    u32 rest_banks = s->si.cb_bda ? 0 : s->si.cbuf_mask & 0x3FFFFu;
    if (rest_banks && s->si.cb_sizes == 2 && vs_fs < 2 && g_draw_block[t_rc].data && g_draw_block[t_rc].n == 1 &&
        vk_gmmu_resolve_on_fast() && g_draw_depth == 1 && !g_settings.draw_state_check) {
        const u32 addr_banks = rest_banks & ((1u << g_spirv_translate.uniform_cbufs) - 1u);
        rest_banks &= ~addr_banks;
        if (addr_banks) {
            u64 bgva[18];
            u32 bsz[18], breads[18], bgsz[18];
            int bstage[18];
            u8 bv[18], bi[18], bway_out[18];
            u32 nb = 0;
            int all_mem = 1;
            for (u32 banks = addr_banks; banks; banks &= banks - 1) {
                const int i = (int)snx_ctz32(banks);
                const u32 sz = cb_range(ds, stage, s, i);
                const u32 guest_size = ds->bind.cb_size[stage][i] && ds->bind.cb_size[stage][i] <= 65536
                                           ? ds->bind.cb_size[stage][i]
                                           : 65536;
                const u64 a = ds->bind.cb_inline[stage][i] == DS_CB_MEMORY ? ds->bind.cb_addr[stage][i] : 0;
                if (a) {
                    bgva[nb] = a;
                    bsz[nb] = sz;
                    breads[nb] = sz < guest_size ? sz : guest_size;
                    bgsz[nb] = guest_size;
                    bstage[nb] = stage;
                    bv[nb] = (u8)vs_fs;
                    bi[nb] = (u8)i;
                    nb++;
                } else {
                    all_mem = 0;
                    if (!cb_address(ds, stage, i, sz, guest_size, vs_fs)) return VK_NULL_HANDLE;
                }
            }
            const int rc = nb ? cb_address_many(ds, bgva, bsz, breads, bgsz, bstage, bv, bi, nb, bway_out) : 2;
            if (!rc) return VK_NULL_HANDLE;
            if (all_mem && rc == 2 && !rest_banks) {
                g_stage_cb[t_rc][vs_fs].ok = 1;
                g_stage_cb[t_rc][vs_fs].nb = nb;
                memcpy(g_stage_cb[t_rc][vs_fs].gva, bgva, nb * sizeof(u64));
                memcpy(g_stage_cb[t_rc][vs_fs].reads, breads, nb * sizeof(u32));
                memcpy(g_stage_cb[t_rc][vs_fs].gsz, bgsz, nb * sizeof(u32));
                memcpy(g_stage_cb[t_rc][vs_fs].bi, bi, nb);
                memcpy(g_stage_cb[t_rc][vs_fs].way, bway_out, nb);
            }
        }
    } else if ((u32)vs_fs < 2 && !s->si.cb_bda && !rest_banks && g_draw_block[t_rc].data && g_draw_block[t_rc].n == 1 &&
               vk_gmmu_resolve_on_fast() && g_draw_depth == 1 && !g_settings.draw_state_check) {
        g_stage_cb[t_rc][vs_fs].ok = 1;
        g_stage_cb[t_rc][vs_fs].nb = 0;
    }
    for (u32 banks = rest_banks; banks; banks &= banks - 1) { /* the banks the program has */
        const int i = (int)snx_ctz32(banks);
        u32 sz = cb_range(ds, stage, s, i);
        VkBuffer b;
        u64 o;
        u64 base, range;
        /* Only where the guest's bound size covers every byte the program can read of the bank (si.cbuf_max, 0 for
           any): a window reads on past the bank, into the ring's next bytes, where a descriptor of the bank's own
           size reads 0 (robustness), as the console does past a bank's size. A window's offset and size then fit its
           64 KiB, so the program's index stays in its 4096-element array (cb_window_place) */
        const u32 guest_size = ds->bind.cb_size[stage][i] && ds->bind.cb_size[stage][i] <= 65536
                                   ? ds->bind.cb_size[stage][i]
                                   : 65536,
                  reads = s->si.cbuf_max[i] ? s->si.cbuf_max[i] : 65536;
        if (s->si.cb_sizes == 2 && vs_fs < 2 && (u32)i < g_spirv_translate.uniform_cbufs) { /* by address */
            if (!cb_address(ds, stage, i, sz, guest_size, vs_fs)) return VK_NULL_HANDLE;
            continue;
        }
        /* a program that reads 0 past the bank's size (si.cb_sizes) takes the window whatever the guest's size */
        const int windowed = s->si.cb_window && vs_fs < 2 && (u32)i < g_spirv_translate.uniform_cbufs &&
                             (guest_size >= reads || s->si.cb_sizes);
        /* a windowed bank takes its bytes where the GPU mirror has them at any 16 bytes, which a descriptor of its
           own can't: the mirror copied them out instead, and ended the rendering pass for it (most of one game's
           pass ends). One whose window can't be placed takes them again at the descriptor's alignment */
        if (!cb_get(ds, stage, i, sz, windowed, &b, &o)) return VK_NULL_HANDLE;
        const int placed = windowed && cb_window_place(vs_fs, i, cb_page(stage, i), b, o, sz, &base, &range);
        if (!placed && o % vk_stage_align() && !cb_get(ds, stage, i, sz, 0, &b, &o))
            return VK_NULL_HANDLE;
        if (vs_fs < 2 && g_draw_depth == 1) { /* the offsets probe (cb_move_log) */
            const int why = placed                                   ? 0
                            : !s->si.cb_window                       ? 1
                            : (u32)i >= g_spirv_translate.uniform_cbufs ? 2
                            : guest_size < reads                     ? 3
                                                                     : 4;
            const u64 at = placed ? base : o;
            const int dyn = (g_cb_dynamic.mask[vs_fs] >> i & 1) != 0;
            g_cb_move.binds[why]++;
            if (g_cb_move.last[vs_fs][i] != at || g_cb_move.buf[vs_fs][i] != b) g_cb_move.moves[why][dyn]++;
            g_cb_move.last[vs_fs][i] = at;
            g_cb_move.buf[vs_fs][i] = b;
            if (!placed) g_cb_move.slot[vs_fs][i]++;
        }
        if (vs_fs < 2) /* a bank that binds alone: its descriptor's range ends it */
            g_cb_sizes[t_rc][vs_fs][i] = (u16)(placed ? (guest_size + 3) >> 2 : 16384);
        if (placed) {
            g_cb_offsets[t_rc][vs_fs][i] = (u16)((o - base) >> 4);
            dw_cbuf(&d, set, vs_fs, i, b, base, (u32)range);
        } else {
            if (vs_fs < 2) g_cb_offsets[t_rc][vs_fs][i] = 0;
            /* by address (with heaps, a bank that takes no window), every byte the shader reads is in the binding:
               past a short one, zeros */
            if ((d.cb_addr >> i & 1) && sz < vk_cb_range(s->si.cbuf_max[i]) &&
                !cb_pad(&b, &o, sz, vk_cb_range(s->si.cbuf_max[i])))
                return VK_NULL_HANDLE;
            dw_cbuf(&d, set, vs_fs, i, b, o, sz);
        }
    }
    if (s->si.root_max) {
        u32 sz = (s->si.root_max + 15u) & ~15u;
        VkBuffer b;
        u64 o;
        if (!root_get(ds, sz, &b, &o)) return VK_NULL_HANDLE;
        dw_buffer(&d, set, SNX_VKB_ROOT, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, b, o, sz);
    }
    /* Two draws' stores to one buffer are not ordered on the console: a game orders them with a barrier
       (WAIT_FOR_IDLE, FRAGMENT_BARRIER and the texture data cache invalidation of Maxwell, NVN's barriers), and
       method_barrier gives each of those. A read of an earlier draw's writes still gets its barrier here. One game
       draws about 600 times a frame into one result buffer, and each of those draws ended the pass for a barrier
       before it. nvn_storage_order 0 keeps that order for comparisons */
    SNX_ZONE_END(zcb);
    g_ph.ss_m[0] = ph_now();
    SNX_ZONE_TV(zsb, "shader: stage set storage", s->si.ngbuf, "stage %d, %d gbuf banks, hash %016llx", stage,
                 s->si.ngbuf, (unsigned long long)s->hash);
    int ordered = !g_settings.nvn_storage_ordering;
    /* The stage's record in its words' window (table_words): with gbuf_address, each global buffer slot's device
       address and length and the scratch words' address (SH_RECORD_GBUF), then the texture words. A program of
       gbuf_address takes its slots' addresses there, at any offset, where a descriptor was bound. A vertex program
       that fetches its own attributes has the words of those it reads after the global buffers' (SH_RECORD_ATTR,
       fetch_records), and its texture words after those */
    /* a Maxwell program has a record only where its vertex program fetches (ShCaps.vertex_fetch), and its other
       stages' texture words start at 0 */
    const int recorded = (g_spirv_translate.gbuf_address ||
                          (g_spirv_translate.vertex_fetch && s->si.vertex_fetch && s->stage == ST_VS)) &&
                         shader_vk_set(s->stage) < 2;
    const int addressed = recorded && s->si.gbuf_address;
    const int fetch = recorded && s->si.vertex_fetch && s->stage == ST_VS;
    const u32 tex_at = fetch      ? SH_RECORD_FETCH_TEX(snx_popcount64(s->si.fetch_attrs))
                       : recorded ? SH_RECORD_GBUF
                                  : 0;
    u32 rec[SH_RECORD_FETCH_MAX + SH_MAXTEX], rec_n = 0;
    if (addressed || fetch) {
        memset(rec, 0, SH_RECORD_GBUF * sizeof *rec);
        const u64 scratch = vk_table_scratch();
        rec[SH_RECORD_SCRATCH] = (u32)scratch;
        rec[SH_RECORD_SCRATCH + 1] = (u32)(scratch >> 32);
        u32* at = rec + SH_RECORD_ATTR;
        for (u32 m = fetch ? s->si.fetch_attrs : 0; m; m &= m - 1, at += SH_ATTR_WORDS) {
            const u32 i = snx_ctz32(m);
            at[0] = draw->attr[i][0], at[1] = draw->attr[i][1], at[2] = draw->attr[i][2], at[3] = draw->attr[i][3];
            at[4] = draw->divisor[i];
        }
        rec_n = tex_at;
    }
    StorageRecent sr_base = {0};
    int sr_have_base = 0;
    for (int i = 0; i < s->si.ngbuf && i < 16; i++) {
        const VkDrawGbuf* gb = &draw->b[stage][i];
        u64 addr = gb->addr;
        u32 size = gb->size;
        /* an earlier draw's result is read in place. By address a slot takes any word: a range in the GPU mirror at an
           offset no descriptor binds is bound in place, where it was copied out and ended the rendering pass */
        u64 sa = addressed ? 4 : g_vk.props.limits.minStorageBufferOffsetAlignment;
        VkBuffer b;
        u64 o;
        /* no address: a null buffer where the device has them, which reads zero, else a staging copy of zeros */
        /* the in-place storage path, as its last lookup found it while nothing it asks about moved */
        StorageRecent* sr = !gb->aliased && addr && !gb->writable && !gb->bare && (u32)stage < DS_GFX_STAGES &&
                                    !g_settings.draw_state_check
                                ? &g_storage_recent[t_rc][stage][i]
                                : NULL;
        StorageRecent now = {0};
        int hit = 0;
        /* draw_slots=2: a read-only binding's slot, read in place, in place of the counts StorageRecent compares */
        if (g_settings.draw_slots >= 2 && vk_uma_fast() && !gb->aliased && addr && !gb->writable && !gb->bare &&
            (u32)stage < DS_GFX_STAGES) {
            if (in_slot_try(&g_st_slots[t_rc][stage], (u32)i, addr, 0, size, sa, "read-only storage buffer",
                            SLOT_ST_KEPT, &b, &o)) {
                vk_buf_storage_in_place(size); /* in place, as vk_buf_get_storage counts it */
                hit = 1;
                sr = NULL;
            } else
                g_slot_n[SLOT_ST_LOOKUP]++;
        }
        if (sr && !hit) {
            if (!sr_have_base) {
                sr_base = (StorageRecent){.sub = vk_submit_number(),
                                          .gw = gpu_mem_generation(),
                                          .adds = cb_adds(),
                                          .cs_adds = vk_compute_adds(),
                                          .gfx_adds = vk_buf_adds(),
                                          .img_adds = vk_gfx_image_adds(),
                                          .mirror_gen = vk_mirror_write_gen(),
                                          .pages_written = vk_pages_written(),
                                          .sync_wrote = vk_mirror_sync_wrote(),
                                          .epoch = vk_ww_epoch(),
                                          .surf_epoch = atomic_load_explicit(&g_vk_surf_epoch, memory_order_relaxed)};
                sr_have_base = 1;
            }
            now = sr_base;
            now.addr = addr;
            now.align = sa;
            now.size = size;
            hit = sr->b && storage_recent_same(sr, &now);
        }
        if (hit && sr) {
            b = sr->b;
            o = sr->o;
            vk_pages_read(addr, size); /* the page cache's order of this read before a later write */
        }
        u64 mcpu = 0;
        const int served = !hit && !gb->aliased && !gb->writable && !gb->bare && mirror_read(addr, size, sa, 2, &mcpu);
        if (served && !g_settings.draw_state_check) {
            b = vk_mirror_buffer();
            o = mcpu;
        }
        int ok = hit || (served && !g_settings.draw_state_check) ? 1
                 : gb->aliased                                      ? (b = gb->buf, o = gb->off, 1)
                 : addr && gb->writable && addressed && !draw_writes_by_descriptor(draw)
                     ? vk_buf_copy_writable_word(addr, size, &b, &o, ordered)
                 : addr && gb->writable  ? vk_buf_copy_writable(addr, size, &b, &o, ordered)
                 : addr && gb->bare      ? vk_buf_get_window(addr, size, addressed ? 4 : 0, &b, &o)
                 : addr                  ? vk_buf_get_storage(addr, size, sa, &b, &o)
                 : vk_null_descriptors() ? (b = VK_NULL_HANDLE, o = 0, 1)
                                         : vk_buf_copy(0, size, &b, &o);
        if (!ok) return VK_NULL_HANDLE;
        if (served && g_settings.draw_state_check) vk_mirror_compare(mcpu, size, b, o, 2);
        if (sr && !hit) {
            /* the stamps read before the lookup: a write during it moves them, and the next looks again. A binding
               that orders or notes its reads isn't kept (above) */
            const u32 kind = vk_buf_kind();
            *sr = now;
            sr->b = (served && !g_settings.draw_state_check) || kind == 1 || kind == 2 || kind == 32 || kind == 64
                        ? b
                        : VK_NULL_HANDLE;
            sr->o = o;
        }
        u64 range = !b ? VK_WHOLE_SIZE : gb->aliased ? gb->range : size;
        if (addressed) { /* no buffer: length 0, each access takes the scratch words */
            const u64 at = b ? vk_buffer_address(b) + o : 0;
            rec[4 * i] = (u32)at;
            rec[4 * i + 1] = (u32)(at >> 32);
            rec[4 * i + 2] = b ? (u32)range : 0;
            continue;
        }
        dw_buffer(&d, set, SNX_VKB_SSBO + i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, b, o, range);
    }
    SNX_ZONE_END(zsb);
    /* each pointer table window's base and length, at its buffer's slot: 16 vec4 of words (SNX_VKB_MBASE, which is
       the fragment stage's SNX_VKB_RS: the translator makes no table for a fragment program) */
    u32 mb[64] = {0}, tables = 0;
    for (int i = 0; i < s->si.ngbuf && i < 16; i++)
        if (SH_GBUF_TABLE(s->si.gbuf_cbuf_off[i])) {
            mb[4 * i] = (u32)draw->b[stage][i].addr;
            mb[4 * i + 1] = (u32)(draw->b[stage][i].addr >> 32);
            mb[4 * i + 2] = draw->b[stage][i].size;
            tables = 1;
        }
    if (tables) {
        VkBuffer mbase;
        u64 mo;
        u8* p = vk_stage(sizeof mb, vk_stage_align(), &mbase, &mo);
        if (!p) return VK_NULL_HANDLE;
        memcpy(p, mb, sizeof mb);
        snx_le32_array(p, sizeof mb / 4); /* the shader reads the words little-endian */
        dw_buffer(&d, set, SNX_VKB_MBASE, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, mbase, mo, sizeof mb);
    }
    if (s->si.ngbuf)
        dw_buffer(&d, set, SNX_VKB_SMAP, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, draw->map_buf[stage], draw->map_off[stage],
                  draw->map_size[stage]);
    /* an Ounce draw's per-draw block, which each graphics stage reads (draw_block_take) */
    if (g_draw_block[t_rc].data)
        dw_buffer(&d, set, SNX_VKB_DRAW, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, g_draw_block[t_rc].b, g_draw_block[t_rc].base,
                  g_draw_block[t_rc].range);
    for (u32 b = 0; xfb && xfb->range.declared && b < 5; b++)
        if (b == 4 || xfb->range.declared >> b & 1)
            dw_buffer(&d, set, b == 4 ? SNX_VKB_XFB_PARAMS : SNX_VKB_XFB + b, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                      xfb->buf[b], xfb->off[b], xfb->size[b]);
    VkBuffer cb;
    u64 co;
    if (stage == 4 && frame_consts(&cb, &co))
        dw_buffer(&d, set, SNX_VKB_RS, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, cb, co, 16);
    /* a task or mesh program's first group of an indirect draw (mesh_indirect), any 16 bytes for a direct one */
    if ((stage == DS_TASK || stage == DS_MESH) && (g_mesh_first || frame_consts(&cb, &co)))
        dw_buffer(&d, set, SNX_VKB_RS, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, g_mesh_first ? g_mesh_first : cb,
                  g_mesh_first ? g_mesh_first_off : co, 16);
    /* the compute-task path's buffer, which the task program writes and the mesh program reads (sm86.h) */
    if (g_mesh_payload && s->si.mesh.payload_buf)
        dw_buffer(&d, set, SNX_VKB_MESHBUF, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, g_mesh_payload, 0, g_mesh_payload_bytes);
    if (stage == ST_FS && (s->si.advanced_blend_mask & SH_CAPTURE_TILED)) {
        if (!g_capture_draw.images || !g_capture_draw.images->tile_buffer) return VK_NULL_HANDLE;
        dw_buffer(&d, set, SNX_VKB_CAPTURE, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                    g_capture_draw.images->tile_buffer, 0, g_capture_draw.images->tile_bytes);
    }
    if (stage == ST_FS && s->si.late_depth) {
        const VkDescriptorBufferInfo* shadow = &g_capture_draw.shadow;
        if (!shadow->buffer || !shadow->range) return VK_NULL_HANDLE;
        dw_buffer(&d, set, SNX_VKB_CAPTURE, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                    shadow->buffer, shadow->offset, shadow->range);
    }
    if (stage == ST_FS && s->si.advanced_blend) {
        if (!n || !rt[0]) return VK_NULL_HANDLE;
        VkImageView view = vk_tex_storage_view(
            rt[0], s->si.advanced_blend_mask & SH_BLEND_ARRAY ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D);
        if (!view) return VK_NULL_HANDLE;
        u32 binding = SNX_VKB_BLEND + (u32)s->si.nimg;
        d.ii[binding] = (VkDescriptorImageInfo){VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
        d.w[d.n++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                            .dstSet = set,
                                            .dstBinding = binding,
                                            .descriptorCount = 1,
                                            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                            .pImageInfo = &d.ii[binding]};
    }
    /* the pre-draw capture's stamp and side images, after the program's own images (vk/predraw.c) */
    for (u32 k = 0; stage == ST_FS && s->si.predraw_slots && k <= snx_popcount64(s->si.predraw_slots); k++) {
        VkImageView view = vk_predraw_view(k);
        if (!view) return VK_NULL_HANDLE;
        u32 binding = SNX_VKB_IMG + (u32)s->si.nimg + k;
        d.ii[binding] = (VkDescriptorImageInfo){VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
        d.w[d.n++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                            .dstSet = set,
                                            .dstBinding = binding,
                                            .descriptorCount = 1,
                                            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                            .pImageInfo = &d.ii[binding]};
    }
    g_ph.ss_m[1] = ph_now();
    SNX_ZONE_TV(ztex, "shader: stage set textures", s->si.ntex, "stage %d, %d textures, hash %016llx", stage,
                 s->si.ntex, (unsigned long long)s->hash);
    u32 tcb = ds->bind.tex_bank;
    int nt = s->si.ntex > SH_MAXTEX ? SH_MAXTEX : s->si.ntex;
    int table_first[SH_INDEXED_TABLES] = {0}, table_count = 0;
    if (s->indexed || g_settings.draw_timing) {
        for (int i = 0; i < nt; i++) {
            ShTex* st = &s->si.tex[i];
            g_stats.n.slot[st->flags & SNX_TEX_INDEXED  ? VK_SLOT_INDEXED
                           : st->flags & SNX_TEX_MEMORY ? VK_SLOT_MEMORY
                           : st->bindless && st->bl2    ? VK_SLOT_BL2
                           : st->flags & 3              ? VK_SLOT_OTHER
                                                        : VK_SLOT_PLAIN]++;
            if (st->flags & SNX_TEX_INDEXED) {
                int table = 0;
                while (table < table_count && !shader_same_indexed_table(st, &s->si.tex[table_first[table]])) table++;
                if (table == table_count) {
                    if (table_count == SH_INDEXED_TABLES) return VK_NULL_HANDLE;
                    table_first[table_count++] = i;
                }
            }
        }
    }
    if (table_count &&
        !tex_tables_set(ds, stage, s, table_first, table_count, rt, zt, n,
                        images->sampled_general ? VK_IMAGE_LAYOUT_GENERAL : VK_LAYOUT(SHADER_READ_ONLY_OPTIMAL), &d, set))
        return VK_NULL_HANDLE;
    /* a stage fs_key didn't key: its handles in one read (tex_handles) */
    u32 handles[SH_MAXTEX];
    /* a program of the texture table: each plain slot's word, in place of its descriptor */
    const int table = s->si.tex_table && g_spirv_translate.tex_table && shader_vk_set(s->stage) < 2;
    u32* words = rec + tex_at; /* after the global buffers' part, and a fetching vertex program's attributes */
    /* a program that reads the pool map (ShCaps.pool_map): the draw's map at its first such stage, and the slots that
       learn their records after the table gives them their words */
    const int mapped = table && (s->si.tex_table & SH_TEX_TABLE_MAP) && (s->stage == ST_VS || s->stage == ST_FS) &&
                       g_draw_block[t_rc].data;
    const int own_at = s->stage == ST_VS ? 0 : 1;
    /* a Maxwell program reads its bound slots' handles in SH_MAP_BOUND_BANK: a draw of another bank takes no map */
    if (mapped && !g_map_draw.state)
        g_map_draw.state = (g_shader_sm86 || ds->bind.tex_bank == SH_MAP_BOUND_BANK) &&
                                         vk_pool_gpu_draw(ds->bind.tex_pool, ds->bind.tex_max, ds->bind.smp_pool, ds->bind.smp_max,
                                            &g_map_draw.address, &g_map_draw.header)
                               ? 1
                               : -1;
    u64 learn = 0;
    u32 learn_cls[SH_MAXTEX], learn_handle[SH_MAXTEX];
    /* the slots whose memo's entry gave their view, sampler and word (TexMemo.slot), and those whose entry the words
       fill after the loop. Not with the pool map, which takes the slots another way, nor where a check makes each
       again */
    const int slot_entries = table && !mapped && !g_settings.draw_state_check &&
                             !g_predraw[t_rc].phase && !g_capture_draw.images;
    const u64 slot_frame = vk_frame_id() + 1;
    u64 slot_given = 0, slot_fill = 0;
    TexMemo* slot_memo[SH_MAXTEX];
    const Surf* slot_t[SH_MAXTEX];
    u32 slot_how[SH_MAXTEX];
    VkImageView tviews[SH_MAXTEX];
    VkImageLayout tlayouts[SH_MAXTEX];
    VkSampler tsamplers[SH_MAXTEX];
    if (!res && nt) tex_handles(ds, stage, tcb, &s->si, nt, handles);
    /* each plain slot's handle, as the loop below takes it, and the key of the textures part (TexPart) */
    u32 hs[SH_MAXTEX];
    for (int i = 0; i < nt; i++)
        hs[i] = s->si.tex[i].flags & SNX_TEX_INDEXED ? 0
                : res && res[i].have                 ? res[i].handle
                : !res                               ? handles[i]
                                                     : tex_handle(ds, stage, tcb, &s->si, i);
    if ((u32)stage < DS_GFX_STAGES) g_tex_part_last[t_rc][stage] = NULL;
    TexPart* tp = NULL;
    /* also a program that reads the pool map, while no slot learns, and under draw_state_check a kept part is made
       again and compared (part_check). Under the pre-draw probe too (g_predraw.probe, each draw's where a draw that
       samples its target is drawn two times): the probe notes the slots that sample one of the draw's targets in
       place, which is no plain slot, and a part is kept only with every slot plain and for the same targets and
       handles, so a part that is taken has no slot for the probe to note */
    int part_keep = (u32)stage < DS_GFX_STAGES && nt && !g_predraw[t_rc].phase && !g_capture_draw.images &&
                    g_settings.shadows && (!mapped || vk_pool_gpu_gen());
    if (part_keep && stage == ST_FS && !state_check() && g_fs_part_miss[t_rc] >= 64 &&
        (++g_fs_part_probe[t_rc] & 63u) != 0)
        part_keep = 0;
    int part_check = 0;
    u64 own_set = 0, own_clr = 0; /* the own bits this part sets and clears, made in full (part_check) */
    TexPart* const part_was = &g_tex_part_was[t_rc];
    u64 part_key = 0, part_fixed = 0;
    u32 part_epoch = 0;
    u64 part_gw = 0;
    if (part_keep) {
        part_epoch = atomic_load_explicit(&g_vk_surf_epoch, memory_order_relaxed);
        part_gw = gpu_mem_generation(); /* before the part's lookups: a write during them is newer */
        part_fixed = tex_part_fixed(s, stage, rt, zt, n,
                                    (u32)images->sampled_general << 2 | (u32)(fb != NULL) << 1 | (u32)(scaled != NULL),
                                    (u32)table << 1 | (u32)(table && recorded && !addressed && !fetch), mapped);
        u64 part_in[VK_PART_INS];
        tex_part_inputs(ds, mapped, g_map_draw.state, part_epoch, part_in);
        part_key = tex_part_key(part_fixed, part_in, hs, nt);
        tp = &g_tex_part[t_rc][part_key & (TEX_PART_SLOTS - 1)];
        tp->drawn = 0;
        int held = tex_part_held(tp, part_key, nt, res, hs);
        if (g_settings.draw_timing) { /* the first input that is not the stage's last key's */
            if (!held) {
                u32 why = VK_PART_FIRST;
                if (tp->key == part_key) {
                    why = t_tex_part_written ? 5 : VK_PART_CHECK;
                } else if (tp->in_nt) {
                    why = VK_PART_UNKEPT;
                    if (tp->in_nt != nt || memcmp(tp->in_hs, hs, (size_t)nt * sizeof *hs)) why = VK_PART_HANDLE;
                    for (u32 k = VK_PART_INS; k-- > 0;)
                        if (tp->in[k] != part_in[k]) why = k;
                    if (tp->in_fixed != part_fixed) why = VK_PART_FIXED;
                }
                g_stats.n.part_made[why]++;
            }
            memcpy(tp->in, part_in, sizeof tp->in);
            memcpy(tp->in_hs, hs, (size_t)nt * sizeof *hs);
            tp->in_fixed = part_fixed;
            tp->in_nt = nt;
        }
        if (held && state_check()) { /* made again in full, and compared after the loop */
            part_check = 1;
            *part_was = *tp;
            held = 0;
        }
        if (held) {
            if (g_draw_depth == 1)
                for (u32 k = 0; k < tp->nbp; k++) bp_sampled(tp->bp[k]);
            if (scaled) {
                scaled[0] |= tp->scaled[0];
                scaled[1] |= tp->scaled[1];
            }
            for (u32 k = 0; k < tp->nw; k++) {
                const u32 b = tp->wbind[k];
                d.ii[b] = tp->wii[k];
                d.w[d.n++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                                    .dstSet = set,
                                                    .dstBinding = b,
                                                    .descriptorCount = 1,
                                                    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                                    .pImageInfo = &d.ii[b]};
            }
            if (table) {
                memcpy(words, tp->words, (size_t)nt * sizeof *words);
                if (recorded && !addressed && !fetch) memset(rec, 0, SH_RECORD_GBUF * sizeof *rec);
                rec_n = tex_at + (u32)nt;
            }
            if (mapped) { /* what the slots' takes did: the frame's slots touched, the block's own bits, the counts */
                for (u32 k = 0; k < tp->ntake; k++) vk_table_touch(tp->take[k]);
                g_map_draw.own[own_at] = (g_map_draw.own[own_at] & ~tp->own_clr) | tp->own_set;
                for (u32 k = 0; k < tp->nwhy; k++) vk_pool_gpu_count(tp->why[k]);
            }
            tex_part_count(0);
            if (stage == ST_FS) g_fs_part_miss[t_rc] = 0;
            tp->drawn = part_key;
            g_tex_part_last[t_rc][stage] = tp;
            goto tex_part_done;
        }
        tex_part_count(1);
        if (stage == ST_FS && g_fs_part_miss[t_rc] < 64) g_fs_part_miss[t_rc]++;
        tp->key = 0; /* made again below: only the counts, as the arrays are written before they are read */
        tp->gw = part_gw;
        tp->tex_pool = ds->bind.tex_pool;
        tp->smp_pool = ds->bind.smp_pool;
        tp->smp_mode = ds->bind.smp_mode;
        tp->plain = 0;
        for (int i = 0; i < nt; i++) tp->plain |= (u64) !(s->si.tex[i].flags & SNX_TEX_INDEXED) << i;
        tp->fixed = part_fixed;
        tp->mapped = mapped;
        tp->map_state = g_map_draw.state;
        tp->nt = (u32)nt;
        tp->nw = tp->nuse = tp->nbp = 0;
        tp->scaled[0] = tp->scaled[1] = 0;
        tp->own_set = tp->own_clr = 0;
        tp->ntake = tp->nwhy = 0;
    }
    /* tic_state: the plain slots of a mapped program may take their TIC's state (TicState), on the renderer thread,
       outside the captures and the pre-draw saves, where the slots sample in GENERAL as the map needs */
    const int tic_on = mapped && g_map_draw.state == 1 &&
                       !g_predraw[t_rc].phase && !g_predraw[t_rc].probe && !g_capture_draw.images &&
                       (images->sampled_general || g_vk.has_unified_layouts) /* the slot's layout is GENERAL */ &&
                       !ds->bind.smp_mode;
    TicNow tic_tnow = {0};
    int tic_have_now = 0;
    for (int i = 0; i < nt; i++) {
        ShTex* st = &s->si.tex[i];
        if (st->flags & SNX_TEX_INDEXED) continue;
        ShTex plain;
        if (st->shadow && (s->si.tex_dc_color_mask >> i & 1)) { /* compared in the shader: a plain sampler and view */
            plain = *st;
            plain.shadow = 0;
            st = &plain;
        }
        /* the fragment stage's handle as fs_key read it from the same constant buffer in this draw, which the key it
           made was built from */
        /* the save draw's fetch k takes the texture the guest's draw bound in place (predraw_run) */
        u32 predraw_k = st->cbuf_off - SNX_PREDRAW_HANDLE;
        int predrawn = g_predraw[t_rc].phase == 1 && stage == ST_FS && predraw_k < g_predraw[t_rc].n;
        u32 handle = predrawn                ? g_predraw[t_rc].tex[predraw_k].handle
                                             : hs[i];
        if (g_settings.draw_timing && (handle & 0xFFFFFu) <= ds->bind.tex_max &&
            g_tic_seen[t_rc][handle & 0xFFFFFu] != tic_stamp()) {
            g_tic_seen[t_rc][handle & 0xFFFFFu] = tic_stamp();
            g_stats.n.slot[VK_SLOT_TICS]++;
        }
        VkImageViewType want = vk_tex_view_type(st);
        int num = st->flags & 1                                    ? 1
                  : st->shadow || !((s->si.tex_int_mask >> i) & 1) ? 0
                  : ((s->si.tex_sint_mask >> i) & 1)               ? 2
                                                                   : 1;
        /* tic_state: a cold slot takes its TIC's state and the map, with what the full path does to the command
           stream and the draw's block. Under draw_state_check it is made in full too and compared (tic_chk). A
           state that does not hold is made again from this slot's full path, with the stamps read before it, and
           its own resolve after them (tic_mk) */
        TicState* tic = NULL;
        TicState tic_was;
        TicPre tic_pre_now;
        u32 tic_how = 0, tic_slot = 0;
        int tic_mk = 0, tic_chk = 0;
        if (tic_on && !predrawn && tic_slot_plain(&s->si, i, &ds->bind, handle) &&
            (tic = tic_state_at(handle))) {
            if (!tic_have_now) {
                tic_tnow = tic_now();
                tic_have_now = 1;
            }
            const u32 cls = shader_map_class(st);
            tic_how = tic_how_of(&s->si, i, want, num);
            const TexRes* fr = res && res[i].have && res[i].handle == handle ? &res[i] : NULL;
            const int why = tic_check(tic, ds, handle, tic_how, fr, rt, zt, n, cls, st->shadow != 0, &tic_tnow, &tic_slot);
            if (why != TIC_COLD) tic_have_now = 0;
            if (why == TIC_COLD && !state_check()) {
                g_tic.n.cold++;
                Surf* t = tic->t;
                const VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL;
                if (t->is_rt) note_read(t); /* as a target's lookup notes its read (TexRecent) */
                if (g_draw_depth == 1) bp_sampled(t);
                if (part_keep) tp->bp[tp->nbp++] = t;
                if (st->shadow && !g_settings.shadows) shadow_map_sampled(t);
                vk_surf_use_sampled_fast(t, layout, 1);
                if (part_keep) {
                    tp->use[tp->nuse] = t;
                    tp->slot[tp->nuse] = (u32)i;
                    tp->use_img[tp->nuse] = t->img;
                    tp->use_lod[tp->nuse] = t->lod_floor;
                    tp->use_layout[tp->nuse++] = layout;
                }
                tlayouts[i] = layout;
                tsamplers[i] = tic->smp;
                vk_table_touch(tic_slot); /* no frame in flight's slot goes back to the free stack */
                g_map_draw.own[own_at] &= ~(1ull << i);
                own_clr |= 1ull << i;
                tviews[i] = VK_NULL_HANDLE; /* no word: the map gives the slot */
                vk_pool_gpu_count(VK_POOL_GPU_MAP);
                if (part_keep) {
                    tp->take[tp->ntake++] = tic_slot;
                    tp->why[tp->nwhy++] = VK_POOL_GPU_MAP;
                }
                continue;
            }
            if (why == TIC_COLD) {
                g_tic.n.cold++;
                tic_chk = 1;
                tic_was = *tic;
            } else if (why < TIC_HOT_N)
                g_tic.n.hot[why]++;
            else {
                g_tic.n.made[why - TIC_HOT_N]++;
                tic_mk = 1;
                tic_pre_now = tic_pre(tic, ds->bind.tex_pool + (handle & 0xFFFFFu) * 32ull,
                                      ds->bind.smp_pool + ((handle >> 20) & 0xFFFu) * 32ull);
            }
        }
        /* what fs_key resolved, unless it is a render target or a copy of one: a crop of the same target at
           another size, for another stage, replaces it. Other textures stay until the next present. A TIC state
           made from this slot resolves after its stamps (tic_mk) */
        TexRes own, *x = predrawn ? &g_predraw[t_rc].tex[predraw_k] : res ? &res[i] : NULL;
        if (!predrawn && (tic_mk || !x || !x->have || x->handle != handle || (x->t && x->t->is_rt))) {
            x = &own;
            if (tex_ix_on())
                tex_ix_resolve(ds, handle, x);
            else
                tex_resolve(ds, handle, x);
        }
        /* a header with unnormalized coordinates that the program's key doesn't divide (vk_tic_unnormalized: another
           type than 2D, or a stage without the key) is sampled as normalized: said, not hidden */
        if (vk_tex_unnormalized_unheld(s, i, x->tic))
            LOG_LIMIT(4,
                      "vulkan: texture %d of a stage %d program (handle %08x, type %u) takes unnormalized coordinates, "
                      "which its samples don't divide by the size: sampled as normalized\n",
                      i, stage, handle, (x->tic[4] >> 23) & 0xF);
        Surf* t = capture_sample(x->t);
        if (stage == ST_FS) t = predraw_sample(i, t);
        /* a multisampled texture's program fetches its samples (flags bit 1), and an image of other samples than
           the program's reads zeros, as a missing texture does */
        int ms = (st->flags & 2) != 0;
        if (t && ms != (t->msaa != 0)) {
            LOG_LIMIT(4, "vulkan: a texture of %u samples bound where the program fetches %s (read as empty)\n",
                      ds_msaa_samples(t->msaa), ms ? "samples" : "pixels");
            t = NULL;
        }
        /* a stage before the fragment's has no fragment to place a fetch by: its fetches, its size queries and its
           raw loads count the guest's texels, as a compute program's do, so a scaled target comes to it as a copy
           of the guest's size (vk_tex_from_tic_guest), and as its scaled image only where none can be made */
        int guest = stage != ST_FS && t && t->is_rt && (t->sw != t->w || t->sh != t->h);
        if (guest) t = vk_tex_from_tic_guest(x->tic, 0);
        if (st->flags & 1) t = stage != ST_FS ? vk_tex_from_tic_guest(x->tic, 1) : vk_tex_from_tic_raw(x->tic);
        /* a raw load's header without 4-, 8- or 16-byte texels, or no header at all, reads zeros through the null
           view, as a missing texture does: the draw still runs (it was dropped, from one game's movie and gameplay
           passes) */
        if ((st->flags & 1) && !t)
            LOG_LIMIT(1,
                      "vulkan: a raw surface load's header %08x %08x %08x names no texture of 4-, 8- or 16-byte color "
                      "texels stored as they are: it reads zeros\n",
                      x->tic[0], x->tic[2], x->tic[4]);
        VkImageView view = VK_NULL_HANDLE;
        int own_view = 0; /* view is one tex_bind_view made of the resolve's texture */
        VkImageLayout layout = images->sampled_general ? VK_IMAGE_LAYOUT_GENERAL : VK_LAYOUT(SHADER_READ_ONLY_OPTIMAL);
        /* sampling the depth target needs it read-only: no depth writes, and no stencil writes on either face */
        int sten_w = zt && zt->f.stencil && ds->dyn.stencil_test &&
                     ((ds->dyn.face[0].wmask & 0xFF) || (ds->dyn.face[1].wmask & 0xFF));
        int depth_ro = t && t == zt && !ds->dyn.depth_write && !sten_w;
        /* the color slots t is bound to, when the fragment shader may sample it in place: only where each fragment
           reads its own pixel. Other pixels may be the draw's own writes already, in any order the GPU's tiles take,
           and so may the own pixel of a target the draw writes, where two primitives of the draw overlap: the guest's
           texture reads see what was there before the draw. So a slot whose target the draw writes is read in place
           only through the pre-draw capture (ShaderInfo.predraw_slots), and the others read a copy */
        u32 slots = 0;
        int plain_path = 0; /* the last path below: a part whose slots all take it is kept (TexPart) */
        if (t && fb && g_vk.has_feedback && vk_surf_layout(t) != VK_IMAGE_LAYOUT_UNDEFINED &&
            ((s->si.tex_own_pixel_mask >> i & 1) ||
             (screen && (screen->slots >> i & 1) && screen_covers(&screen->vp, t)))) {
            u32 written = 0;
            for (u32 j = 0; j < n; j++)
                if (rt[j] == t) {
                    slots |= 1u << j;
                    if (ds->blend.mask[j] & ((s->si.sph[18] >> (j * 4)) & 15)) written |= 1u << j;
                }
            /* with the interlock (g_vk.feedback_mode), a written slot without the capture reads a copy. The two draws
               sample in place: the guest's draw reads the save attachment, which it doesn't write */
            if (written && !(s->si.predraw_slots >> i & 1) && g_vk.feedback_mode == VK_FEEDBACK_INTERLOCK) slots = 0;
        }
        if (g_predraw[t_rc].phase && stage == ST_FS && t && !slots) {
            if (t->predraw) g_predraw_stats[t_rc].save_copied++;
            else if (predrawn) g_predraw_stats[t_rc].target_copied++;
        }
        g_stats.n.slot[VK_SLOT_FEEDBACK] += slots != 0;
        if (slots && predrawn) {
            /* the save draw copies the target's texels as they are, through a view of the format its save attachment
               is written in and none of the header's swizzle or sRGB reading: the guest's draw reads the save
               attachment through the header's view, which applies them once */
            const VkComponentMapping identity = {0};
            view = vk_tex_view(t, want, ds->tgt.srgb_write && vk_srgb_as(t->f.vk, 0) != t->f.vk, &identity, 0);
            if (view) *fb |= slots;
        } else if (slots) {
            /* the guest reads the target's previous contents during a draw that writes it: in place, in a feedback
               loop */
            view = tex_bind_view(x, t, want, num);
            if (view) *fb |= slots;
            if (view && stage == ST_FS) predraw_probe((u32)i, x, t);
        } else if (t && is_target(t, rt, zt, n) && !depth_ro) {
            /* The guest reads the target's previous contents during a draw that writes it. Without a feedback loop
               Vulkan can't bind one image for both uses here, so copy it before the draw starts and sample that
               copy. A slot the program reads no texel of asks only the size or the levels, which the copy answers
               as it is: nothing is copied into it */
            g_stats.n.slot[VK_SLOT_TARGET_COPY]++;
            int texels = !(s->si.tex_unread_mask >> i & 1);
            Surf* snap = vk_rt_snapshot(t, texels);
            if (snap != t) {
                t = snap;
                view = tex_bind_view(x, t, want, num);
                if (texels) g_vk_rt_copies++;
            } else
                LOG_LIMIT(1, "vulkan: a draw samples a target it renders to (read as empty)\n");
        } else {
            TexMemo* m = slot_entries && t && !predrawn ? tex_memo_of(x) : NULL;
            const u32 how = (u32)want | (u32)num << 8 | (u32)(st->shadow != 0) << 16 |
                            (u32)(s->si.tex_minmax_mask >> i & 1) << 17;
            if (m && m->slot.frame == slot_frame && m->slot.t == t && m->slot.img == t->img &&
                m->slot.floor == t->lod_floor && m->slot.how == how && m->slot.layout == layout) {
                view = m->slot.view;
                slot_given |= 1ull << i;
            } else {
                view = tex_bind_view(x, t, want, num);
                if (m) slot_fill |= 1ull << i;
            }
            slot_memo[i] = m;
            slot_t[i] = t;
            slot_how[i] = how;
            own_view = t == x->t; /* the resolve's own texture, nothing put in its place */
            plain_path = 1;
        }
        if (!plain_path || !view || guest || (st->flags & 1) || depth_ro || x->over || !x->memo) {
            if (part_keep && g_settings.draw_timing)
                g_stats.n.part_slot[!plain_path     ? 0
                                    : !view         ? 1
                                    : guest         ? 2
                                    : st->flags & 1 ? 3
                                    : depth_ro      ? 4
                                    : x->over       ? 5
                                                    : 6]++;
            part_keep = 0;
        }
        const Surf* sampled = view ? t : NULL; /* the texture whose own view is bound, for the sampler */
        if (g_draw_depth == 1) {
            bp_sampled(x->t);
            bp_sampled(t);
        }
        if (part_keep) {
            tp->bp[tp->nbp++] = x->t;
            tp->bp[tp->nbp++] = t;
        }
        if (sampled && st->shadow && !g_settings.shadows) shadow_map_sampled(sampled);
        if (scaled && sampled && (sampled->sw != sampled->w || sampled->sh != sampled->h)) {
            scaled[0] |= 1ull << i;
            if (part_keep) tp->scaled[0] |= 1ull << i;
            if (own_size(sampled, rt, zt, n)) {
                scaled[1] |= 1ull << i;
                if (part_keep) tp->scaled[1] |= 1ull << i;
            }
        }
        if (view && depth_ro) {
            g_stats.n.slot[VK_SLOT_DEPTH_RO]++;
            *zt_ro = 1; /* render_begin moves it to the read-only layout */
            layout = VK_LAYOUT(DEPTH_STENCIL_READ_ONLY_OPTIMAL);
        } else if (view && slots)
            layout = VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT; /* render_begin moves it there */
        else if (view) {
            /* with the pool map, a read whose surface's write a batch at the writer covers takes no barrier of its own
               (vk_surf_written_flush) */
            vk_surf_use_sampled_fast(t, layout, 1);
            if (part_keep) {
                tp->use[tp->nuse] = t;
                tp->slot[tp->nuse] = (u32)i;
                tp->use_img[tp->nuse] = t->img;
                tp->use_lod[tp->nuse] = t->lod_floor;
                tp->use_layout[tp->nuse++] = layout;
            }
        } else {
            const char* why = t ? vk_tex_view_refusal(t, want) : NULL;
            if (why)
                LOG_LIMIT(4,
                          "vulkan: texture %d of stage %d shader %016llx (handle %08x, header format %02x, type %u) "
                          "is read as %s, of a %ux%u %s %s of %u layers, and %s: it reads zeros\n",
                          i, stage, (unsigned long long)s->hash, handle, x->tic[0] & 0x7F, (x->tic[4] >> 23) & 0xF,
                          vk_view_type_name(want), t->w, t->h, vk_view_type_name(t->type),
                          t->is_rt ? "render target" : "texture", t->layers, why);
            else if (t)
                LOG_LIMIT(4,
                          "vulkan: texture %d of stage %d (header format %02x) has no %s view of its %s surface: it "
                          "reads zeros\n",
                          i, stage, x->tic[0] & 0x7F,
                          num == 2 ? "signed"
                          : num    ? "unsigned"
                                   : "float",
                          t->f.is_int ? (t->f.sint ? "signed" : "unsigned") : "float");
            view = vk_null_view(want, st->shadow ? 3 : num, ms);
            layout = VK_LAYOUT(SHADER_READ_ONLY_OPTIMAL);
            const u32 index = handle & 0xFFFFF;
            if (view && !x->t && index <= ds->bind.tex_max && vk_tic_names_none(x->tic) &&
                vk_null_header_first(ds->bind.tex_pool + index * 32ull))
                LOG("vulkan: texture %d of stage %d (handle %08x) names %s at %llx (word 0 %08x): it reads the null "
                    "texture, %s, and the draw goes on\n",
                    i, stage, handle, vk_tic_empty(x->tic) ? "an empty header" : "a header of no Vulkan format",
                    (unsigned long long)(ds->bind.tex_pool + index * 32ull), x->tic[0],
                    st->shadow ? "a depth of 1.0 to compare" : "zeros");
        }
        if (!view) return VK_NULL_HANDLE;
        VkSampler smp = slot_given >> i & 1
                            ? slot_memo[i]->slot.smp
                            : tex_bind_sampler(x, st, num, sampled, want, (int)(s->si.tex_minmax_mask >> i & 1));
        if (!smp) return VK_NULL_HANDLE;
        if (table) {
            tviews[i] = view, tlayouts[i] = layout, tsamplers[i] = smp; /* their words after the loop */
            const ShTex* orig = &s->si.tex[i];
            if (mapped && shader_map_plain(orig)) {
                /* a plain slot, which the program reads through the map unless its bit says otherwise */
                const u32 cls = shader_map_class(orig);
                const int why = g_map_draw.state != 1 ? VK_POOL_GPU_NONE
                                : (handle & 0xFFFFFu) > ds->bind.tex_max || ((handle >> 20) & 0xFFFu) > ds->bind.smp_max
                                    ? VK_POOL_GPU_PAST
                                : (s->si.tex_dc_color_mask >> i & 1) ? VK_POOL_GPU_COMPARE
                                : !own_view || predrawn || layout != VK_IMAGE_LAYOUT_GENERAL ? VK_POOL_GPU_VIEW
                                                                                            : VK_POOL_GPU_MAP;
                u32 slot = 0;
                const int took =
                    why == VK_POOL_GPU_MAP && vk_pool_gpu_take(handle, cls, orig->shadow != 0, view, smp, &slot);
                if (tic_chk) tic_compare(&tic_was, tic_slot, took, t, view, smp, slot, stage, i, handle);
                if (tic_mk)
                    tic_make(tic, &tic_pre_now, ds, handle, tic_how, x, t, view, smp, why == VK_POOL_GPU_MAP,
                             x->t && is_target(x->t, rt, zt, n));
                if (took) {
                    vk_table_touch(slot); /* no frame in flight's slot goes back to the free stack */
                    g_map_draw.own[own_at] &= ~(1ull << i);
                    own_clr |= 1ull << i;
                    tviews[i] = VK_NULL_HANDLE; /* no word: the map gives the slot */
                    vk_pool_gpu_count(VK_POOL_GPU_MAP);
                    if (part_keep) {
                        tp->take[tp->ntake++] = slot;
                        tp->why[tp->nwhy++] = VK_POOL_GPU_MAP;
                    }
                    continue;
                }
                const int counted = why == VK_POOL_GPU_MAP ? VK_POOL_GPU_MISS : why;
                vk_pool_gpu_count(counted);
                if (part_keep) tp->why[tp->nwhy++] = (u8)counted;
                g_map_draw.own[own_at] |= 1ull << i;
                own_set |= 1ull << i;
                if (why == VK_POOL_GPU_MAP) {
                    learn |= 1ull << i;
                    learn_cls[i] = cls;
                    learn_handle[i] = handle;
                }
            } else if (mapped) {
                vk_pool_gpu_count(VK_POOL_GPU_HANDLE);
                if (part_keep) tp->why[tp->nwhy++] = VK_POOL_GPU_HANDLE;
            }
            continue;
        }
        u32 b = SNX_VKB_TEX + i;
        d.ii[b] = (VkDescriptorImageInfo){smp, view, layout};
        if (part_keep) {
            tp->wbind[tp->nw] = b;
            tp->wii[tp->nw++] = d.ii[b];
        }
        d.w[d.n++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                            .dstSet = set,
                                            .dstBinding = b,
                                            .descriptorCount = 1,
                                            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                            .pImageInfo = &d.ii[b]};
    }
    if (table && nt) {
        for (int i = 0; i < nt; i++)
            if (s->si.tex[i].flags & SNX_TEX_INDEXED) tviews[i] = VK_NULL_HANDLE; /* in the stage's set: word 0 */
        /* the words the entries gave stay out of the lookup, and their slots stay the table's for this frame */
        for (u64 m = slot_given; m; m &= m - 1) tviews[snx_ctz64(m)] = VK_NULL_HANDLE;
        /* the near entries first (vk_table_words_near) */
        if (!vk_table_words_near(tviews, tlayouts, tsamplers, (u32)nt, words) &&
            !vk_table_words(tviews, tlayouts, tsamplers, (u32)nt, words))
            return VK_NULL_HANDLE;
        for (u64 m = slot_given; m; m &= m - 1) {
            const int i = (int)snx_ctz64(m);
            words[i] = slot_memo[i]->slot.word;
            tviews[i] = slot_memo[i]->slot.view;
            vk_table_touch(words[i] & (SNX_TABLE_IMAGES - 1));
        }
        for (u64 m = slot_fill; m; m &= m - 1) {
            const int i = (int)snx_ctz64(m);
            TexMemo* e = slot_memo[i];
            const Surf* t = slot_t[i];
            e->slot.frame = slot_frame;
            e->slot.t = t;
            e->slot.img = t->img;
            e->slot.floor = t->lod_floor;
            e->slot.how = slot_how[i];
            e->slot.layout = tlayouts[i];
            e->slot.view = tviews[i];
            e->slot.smp = tsamplers[i];
            e->slot.word = words[i];
        }
        /* the slots whose records did not hold their view and sampler: the records hold them for the draws after */
        for (u64 m = learn; m; m &= m - 1) {
            const int i = (int)snx_ctz64(m);
            vk_pool_gpu_learn(learn_handle[i], learn_cls[i], s->si.tex[i].shadow != 0, tviews[i], tsamplers[i],
                              words[i] & (SNX_TABLE_IMAGES - 1), words[i] >> SNX_TABLE_SAMPLER_SHIFT);
        }
        if (recorded && !addressed && !fetch) memset(rec, 0, SH_RECORD_GBUF * sizeof *rec);
        rec_n = tex_at + (u32)nt;
        if (part_keep && learn) {
            if (g_settings.draw_timing) g_stats.n.part_slot[7]++;
            part_keep = 0;
        }
        if (part_keep) memcpy(tp->words, words, (size_t)nt * sizeof *words);
    }
    if (part_keep) { /* each slot took the plain path: kept for the stage's next set */
        tp->own_set = own_set;
        tp->own_clr = own_clr;
        tp->key = tp->drawn = part_key;
        tp->surf_epoch = part_epoch;
        g_tex_part_last[t_rc][stage] = tp;
    }
    if (part_check) { /* the part as it was kept, against the part made in full */
        int same = part_keep && tp->nw == part_was->nw && tp->nuse == part_was->nuse && tp->ntake == part_was->ntake &&
                   tp->nwhy == part_was->nwhy && tp->own_set == part_was->own_set && tp->own_clr == part_was->own_clr &&
                   tp->scaled[0] == part_was->scaled[0] && tp->scaled[1] == part_was->scaled[1] &&
                   !memcmp(tp->take, part_was->take, tp->ntake * sizeof *tp->take) &&
                   !memcmp(tp->why, part_was->why, tp->nwhy) &&
                   (!table || !memcmp(tp->words, part_was->words, (size_t)nt * sizeof *words));
        for (u32 k = 0; same && k < tp->nw; k++)
            same = tp->wbind[k] == part_was->wbind[k] && tp->wii[k].imageView == part_was->wii[k].imageView &&
                   tp->wii[k].sampler == part_was->wii[k].sampler &&
                   tp->wii[k].imageLayout == part_was->wii[k].imageLayout;
        for (u32 k = 0; same && k < tp->nuse; k++)
            same = tp->use[k] == part_was->use[k] && tp->use_layout[k] == part_was->use_layout[k];
        atomic_fetch_add_explicit(&g_tex_part_chk[0], 1, memory_order_relaxed);
        if (!same) {
            atomic_fetch_add_explicit(&g_tex_part_chk[1], 1, memory_order_relaxed);
            LOG_LIMIT(8,
                      "vulkan: draw_state_check: a kept textures part of stage %d shader %016llx came out other made in "
                      "full (%s; own bits %llx/%llx against %llx/%llx, %u takes against %u)\n",
                      stage, (unsigned long long)s->hash, part_keep ? "the same slots' ways" : "a slot that cannot be kept",
                      (unsigned long long)own_set, (unsigned long long)own_clr, (unsigned long long)part_was->own_set,
                      (unsigned long long)part_was->own_clr, tp->ntake, part_was->ntake);
        }
    }
tex_part_done:
    if (rec_n) {
        if (!table_words(&d, set, shader_vk_set(s->stage), rec, rec_n)) return VK_NULL_HANDLE;
        if ((u32)vs_fs < 2) g_stage_cb[t_rc][vs_fs].has_tw = 1;
    }
    SNX_ZONE_END(ztex);
    g_ph.ss_m[2] = ph_now();
    /* by the bindings' stage (DsBindings): an Ounce's task and mesh programs' last */
    static const VkPipelineStageFlags2 image_stages[DS_GFX_STAGES] = {
        VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT,
        VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT, VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT,
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT,
        VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT};
    for (int i = 0; i < s->si.nimg; i++) {
        const u32 bank = s->si.img[i].bindless ? s->si.img[i].bl_cbuf : tcb;
        u64 cba = bank < 18 ? ds->bind.cb_addr[stage][bank] : 0;
        if ((!cba && !ds_cb_inline(ds, stage, bank).bytes) || !images) return VK_NULL_HANDLE;
        u32 handle = cb_word(ds, stage, bank, (u64)s->si.img[i].cbuf_off * 4);
        u64 tic_base = ds->bind.tex_pool;
        u32 tic[8];
        vk_gmem_words(tic_base + (handle & 0xFFFFF) * 32ull, tic, 8);
        int kind = s->si.img[i].kind;
        if (s->si.img[i].type == 1) {
            if (!dw_buffer_image(&d, set, stage, i, tic, tic_base + (handle & 0xFFFFF) * 32ull, kind, handle))
                return VK_NULL_HANDLE;
            continue;
        }
        /* a slot with nothing bound (an empty header): a null descriptor (vk_null_descriptors), or else an empty
           image, which nothing writes back, as a dispatch takes one (compute.c's vk_dispatch), where the draw was
           skipped */
        VkImageView null_view = VK_NULL_HANDLE;
        int null_slot = vk_tic_empty(tic) && vk_null_descriptors();
        Surf* null_image = vk_tic_empty(tic) && !null_slot
                               ? vk_null_storage(vk_storage_image_type(&s->si, i), kind, &null_view)
                               : NULL;
        if (null_image || null_slot) {
            if (null_image)
                vk_surf_use(vk_cmd(), null_image, VK_IMAGE_LAYOUT_GENERAL, image_stages[stage],
                            VK_STORAGE_IMAGE_ACCESS);
            u32 binding = SNX_VKB_IMG + (u32)i;
            d.ii[binding] = (VkDescriptorImageInfo){VK_NULL_HANDLE, null_view, VK_IMAGE_LAYOUT_GENERAL};
            d.w[d.n++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                                .dstSet = set,
                                                .dstBinding = binding,
                                                .descriptorCount = 1,
                                                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                                .pImageInfo = &d.ii[binding]};
            continue;
        }
        Surf* surf = vk_tex_from_tic_storage(tic);
        u64 size = vk_surf_guest_size(surf);
        /* a draw can't also write one of its own attachments through a storage image */
        VkImageView view =
            surf && is_target(surf, rt, zt, n) ? VK_NULL_HANDLE : vk_storage_image_view(surf, &s->si, i, &size);
        if (!view) {
            LOG_LIMIT(4,
                      "vulkan: unsupported storage image (draw skipped): %s handle %08x image %p format %u "
                      "raw %d integer %d storage %d levels %u depth %u size %llu target %d view type %d block "
                      "linear %d %ux%u at %ux%u, the program's surface type %d\n",
                      kind == 1 ? "atomic" : "store", handle, (void*)surf, surf ? surf->f.vk : 0,
                      surf ? surf->f.raw : 0, surf ? surf->f.is_int : 0, surf ? surf->storage_capable : 0,
                      surf ? surf->levels : 0, surf ? surf->depth3d : 0, (unsigned long long)size,
                      surf ? is_target(surf, rt, zt, n) : 0, surf ? (int)surf->type : -1, surf ? (int)surf->bl : -1,
                      surf ? surf->w : 0, surf ? surf->h : 0, surf ? surf->sw : 0, surf ? surf->sh : 0,
                      s->si.img[i].type);
            return VK_NULL_HANDLE;
        }
        int seen = 0;
        for (int j = 0; j < images->n; j++)
            if (images->surf[j] == surf) seen = 1;
        /* an earlier draw's writes to it wait for their copy (vk_gfx_image_unrecorded): that copy, recorded later,
           takes this draw's writes too, over the same bytes from before them. Reading guest memory for this draw's own
           would land those writes first, waiting for the GPU (once a frame in one game). One whose copy is recorded
           gives this draw those bytes as it lands (vk_gfx_image_after). A landing during the setup submits, and the
           setup starts over. One no other write-back is over stays on the GPU where it can (vk_surf_keep_begin), with
           no copy of its bytes from before the draw */
        images->after[images->n] = 0;
        images->keep[images->n] = (VkImageKeep){0};
        images->original[images->n] = NULL;
        if (!seen && !vk_gfx_image_unrecorded(surf) &&
            !(images->after[images->n] = vk_gfx_image_after(surf, (u32)size))) {
            if (vk_gfx_image_pending(surf->gva, size) || !vk_surf_keep_begin(surf, &images->keep[images->n])) {
                u8* original = malloc((size_t)size);
                if (!original) return VK_NULL_HANDLE;
                gmem_read(surf->gva, original, size);
                images->original[images->n] = original;
            }
        }
        images->surf[images->n] = surf;
        images->size[images->n] = (u32)size;
        images->n++;
        vk_surf_use(vk_cmd(), surf, VK_IMAGE_LAYOUT_GENERAL, image_stages[stage], VK_STORAGE_IMAGE_ACCESS);
        u32 binding = SNX_VKB_IMG + (u32)i;
        d.ii[binding] = (VkDescriptorImageInfo){VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
        d.w[d.n++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                            .dstSet = set,
                                            .dstBinding = binding,
                                            .descriptorCount = 1,
                                            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                            .pImageInfo = &d.ii[binding]};
    }
    SNX_ZONE_TV(zset, "shader: stage set descriptors", d.n, "stage %d, %u writes, hash %016llx", stage, d.n,
                 (unsigned long long)s->hash);
    if (!g_spirv_translate.split_sets) return desc_set_cached(layout, &d, stage);
    /* the textures' writes into a set of their own (shader_vk_tex_set), which a draw that changes only its constant
       buffers finds again in the set cache: one set for both was new at each of those draws */
    static DescWrites tex_slot[RC_SLOTS]; /* the writes alone: their infos stay in d, which outlives both lookups */
    DescWrites* const tex = &tex_slot[t_rc]; /* this thread's */
    u32 kept = 0;
    tex->n = 0;
    for (u32 k = 0; k < d.n; k++)
        if (vk_binding_is_texture(d.w[k].dstBinding))
            tex->w[tex->n++] = d.w[k];
        else
            d.w[kept++] = d.w[k];
    d.n = kept;
    const int stage_set_no = shader_vk_set(s->stage);
    /* each set kept as its stage's last apart (desc_set_cached): the textures' past the buffers'. A program of the
       texture table with no indexed textures reads nothing of the set: none is bound */
    VkDescriptorSet textures =
        table && !tex->n ? VK_NULL_HANDLE
                        : desc_set_cached(g_vk_dslayout[s->indexed][stage_set_no + 5], tex, stage + DS_GFX_STAGES);
    if (!textures && !(table && !tex->n)) return VK_NULL_HANDLE;
    g_stage_tex_set[t_rc][stage_set_no] = textures;
    return desc_set_cached(layout, &d, stage);
}

/* ------------------------------------------------------------ draws */
/* The dynamic state, pipeline and descriptor sets the previous draw recorded in the command buffer g_dyn[t_rc].cb names
   (vk_cb_begun): a draw records only what differs, where every draw set about 30 states again (one game: 6,700 draws a
   frame). Every draw pipeline has these states dynamic, so binding another one keeps them. The clear path and the
   on-screen controls set or bind otherwise and forget them (vk_render_forget_state) */
/* Maxwell's viewports, each with its own transform, clip and scissor (NVIDIA open-gpu-doc classes/3d/clb197.h):
   SET_VIEWPORT_SCALE_X(j) at method 0x0A00 + 32 j (register 0x280 + 8 j) for j < 16, then
   SET_VIEWPORT_CLIP_HORIZONTAL(j) at 0x0C00 + 16 j (0x300 + 4 j) and SET_SCISSOR_ENABLE(j) at 0x0E00 + 16 j
   (0x380 + 4 j). A program that writes the viewport index selects among them */
#define GUEST_VIEWPORTS 16
static struct {
    u32 cb;
    u64 heap_epoch;
    int heaps;
    VkPipeline pipe;
    VkPipelineLayout layout; /* the one sets were bound through: another may disturb them */
    VkDescriptorSet sets[11]; /* 5 to 9: the stages' texture sets with split sets; the texture table at table_set */
    u32 ndyn, dyn[2 * VK_CB_DYNAMIC_SLOTS]; /* the dynamic offsets sets 0 and 1 were bound with (cb_dyn_offsets) */
    u64 dyn_passes, dyn_clears; /* g_vk_passes and g_vk_clear_cmds when they were: the driver's own draws since */
    u64 set_binds; /* vk_rec_set_binds when sets were: a set bound the old way since unbinds descriptor buffers */
    u32 fb, cull, front, topo, restart, discard, bias_on, dt, dw, dcmp, dbounds, st;
    u32 polygon, clamp, clip, provoking, conservative, patch; /* g_vk.dyn_pr's, as PipeKey holds them */
    VkDepthClampRangeEXT clamp_range;                         /* with has_depth_clamp_range */
    u32 minus_one;                                      /* and its depth range, which no key holds: from -1 */
    VkViewport vp[GUEST_VIEWPORTS];
    VkRect2D sc[GUEST_VIEWPORTS];
    u32 viewports;
    float lw, bias[3], bc[4], depth_bounds[2];
    u32 sfront[7], sback[7];
    /* the vertex layout set as dynamic state, with its bindings' strides (vertex_input_set): vi_set once one is */
    int vi_set;
    VertexLayout vi;
    VkDeviceSize vi_stride[33];
    /* the vertex buffers bound last (render_draw), with the strides as dynamic state where they are */
    u32 vb_n;
    int vb_strided;
    VkBuffer vb_buf[33];
    VkDeviceSize vb_off[33], vb_size[33], vb_stride[33];
    /* the blending set as dynamic state (g_vk.dyn_blend): the targets' count, 0 for none since the last bind */
    u32 blend_n;
    VkPipelineColorBlendAttachmentState blend[8];
} g_dyn[RC_SLOTS];
#define DYN(field, value, call)                                                                                        \
    do {                                                                                                               \
        if (fresh || g_dyn[t_rc].field != (value)) {                                                                         \
            g_dyn[t_rc].field = (value);                                                                                     \
            call;                                                                                                      \
        }                                                                                                              \
    } while (0)
#define DYNV(field, value, call)                                                                                       \
    do {                                                                                                               \
        if (fresh || memcmp(&g_dyn[t_rc].field, &(value), sizeof g_dyn[t_rc].field)) {                                             \
            memcpy(&g_dyn[t_rc].field, &(value), sizeof g_dyn[t_rc].field);                                                        \
            call;                                                                                                      \
        }                                                                                                              \
    } while (0)
void vk_render_forget_state(void) { /* every slot's (RC_SLOTS) */
    for (u32 slot = 0; slot < RC_SLOTS; slot++) g_dyn[slot].cb = 0;
}
/* the pre-rasterization state a pipeline of libraries takes as dynamic (g_vk.dyn_pr), from the key it was made for:
   what a whole pipeline holds of k, the draw sets (fresh: all of it). And the clip volume's depth, from -w
   (minus_one) or from 0, which the device then makes in place of the last stage's (z + w) / 2 */
static void pr_dynamic(VkCommandBuffer cb, const PipeKey* k, int minus_one, int fresh) {
    u32 d = g_vk.dyn_pr;
    if (d & VK_DYN_PR_DEPTH_RANGE)
        DYN(minus_one, (u32)minus_one, rec_CmdSetDepthClipNegativeOneToOneEXT(cb, minus_one ? VK_TRUE : VK_FALSE));
    if (d & VK_DYN_PR_POLYGON) DYN(polygon, k->polygon, rec_CmdSetPolygonModeEXT(cb, (VkPolygonMode)k->polygon));
    if (d & VK_DYN_PR_DEPTH_CLAMP)
        DYN(clamp, k->depth_clamp, rec_CmdSetDepthClampEnableEXT(cb, k->depth_clamp ? VK_TRUE : VK_FALSE));
    if (d & VK_DYN_PR_DEPTH_CLIP)
        DYN(clip, k->depth_clip, rec_CmdSetDepthClipEnableEXT(cb, k->depth_clip == 2 ? VK_TRUE : VK_FALSE));
    if (d & VK_DYN_PR_PROVOKING)
        DYN(provoking, k->provoking_last,
            rec_CmdSetProvokingVertexModeEXT(cb, k->provoking_last ? VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT
                                                                   : VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT));
    if (d & VK_DYN_PR_CONSERVATIVE)
        DYN(conservative, k->conservative, {
            rec_CmdSetConservativeRasterizationModeEXT(cb, k->conservative
                                                               ? VK_CONSERVATIVE_RASTERIZATION_MODE_OVERESTIMATE_EXT
                                                               : VK_CONSERVATIVE_RASTERIZATION_MODE_DISABLED_EXT);
            rec_CmdSetExtraPrimitiveOverestimationSizeEXT(cb, vk_conservative_extra(k->conservative));
        });
    if ((d & VK_DYN_PR_PATCH) && k->tes) DYN(patch, k->patch, rec_CmdSetPatchControlPointsEXT(cb, k->patch));
}
/* the draws recorded by each thread that sets up draws (t_rc), each on a line of its own and written by that thread
   alone */
static struct {
    alignas(64) _Atomic u64 n;
} g_drawn_n[RC_SLOTS];
static u64 drawn_mine(void) { return atomic_load_explicit(&g_drawn_n[t_rc].n, memory_order_relaxed); }
static void drawn_set_mine(u64 v) { atomic_store_explicit(&g_drawn_n[t_rc].n, v, memory_order_relaxed); }
void vk_drawn_one(void) { drawn_set_mine(drawn_mine() + 1); }
u64 vk_drawn(void) {
    u64 n = 0;
    for (u32 i = 0; i < RC_SLOTS; i++) n += atomic_load_explicit(&g_drawn_n[i].n, memory_order_relaxed);
    return n;
}
u64 g_vk_skipped, g_vk_mesh_draws, g_vk_mesh_drawn, g_vk_mesh_task_compute;
/* The work each slot set up (t_rc): its draws, each on a line of its own. With g_vk_dispatches (the renderer thread's
   alone), they number the work being set up for the checks that ask whether a use is the same work's (vk_work_id).
   Apart from g_drawn_n, which a feedback draw's save draw and a capture's slices set back */
static struct {
    alignas(64) u64 n;
} g_work_n[RC_SLOTS];
u64 vk_work_id(void) { return (g_vk_dispatches + g_work_n[t_rc].n) << 2 | t_rc; }
static_assert(RC_SLOTS <= 4, "vk_work_id keeps the slot in two bits");
u64 g_vk_async_early;
/* why the draw being made now was skipped. render_draw saves and restores it so a draw inside a draw keeps its own
   reason; vk_render_draw labels the zone with the reason its draw returns. A short reason, not a zone of its own, so a
   game that skips most of its draws does not nest a zone per skip */
static _Thread_local const char* g_skip_why;
/* the key hash of the pipeline this draw bound, for its zone text. render_draw saves and restores it with g_skip_why
   so a draw inside a draw (a capture slice, a save draw) keeps its own. 0 when no pipeline was reached */
static _Thread_local u64 g_draw_pipe_hash;
static void draw_skip(const char* why) {
    g_vk_skipped++;
    g_skip_why = why;
}
/* draws whose depth the console both clips and clamps (its clamp off), and of them those that write their own depth or
   take a depth bias, whose depth may leave the viewport's range: undefined there without VK_EXT_depth_clip_enable */
u64 g_vk_depth_apart_draws, g_vk_depth_apart_moved;
u64 g_vk_capture_draws, g_vk_capture_primitives, g_vk_capture_capped;

/* The viewport's size with the transform off: the surface clip's, at most the device's viewport dimensions at the
   resolution scale (a game's driver leaves the clip at 16384 x 16384, past every target). The last stage divides
   the position by the same size (the push constant's w), so every pixel stays where it is */
static void window_size(const DsDynamic* d, u32* width, u32* height) {
    const u32* most = g_vk.props.limits.maxViewportDimensions;
    u32 w = (u32)((float)most[0] / g_vk_scale), h = (u32)((float)most[1] / g_vk_scale);
    *width = d->clip_width < w ? d->clip_width : w;
    *height = d->clip_height < h ? d->clip_height : h;
}
/* NVB197_SET_VIEWPORT_COORDINATE_SWIZZLE (0x0A18 + 32 j) gives each of the position's x, y, z and w one of its four
   components, negated or not, before clipping, the scale and the offset. NegativeY alone is a negative Vulkan height,
   the same mapping without changing texture coordinates or guest render-target contents. Any other swizzle the last
   stage before rasterization applies to the position it writes (shader/emit_io.c shader_vertex_position_fix, keyed
   by SNX_SH_SWIZZLE): clipped after it as the console clips, and faced as the picture it makes, as Vulkan faces the
   negative height. One for every viewport, viewport 0's, which a program that writes no viewport index draws with:
   a viewport the program selects that asks for another draws with it (vk_viewport_swizzle_drawn), and the draw logs
   both. VK_NV_viewport_swizzle, which would take each viewport's, is not used. Reference: NVIDIA
   open-gpu-doc/classes/3d/clb197.h. With the transform off (0x64B) the program's x and y are pixels, which its last
   stage takes to clip space by the surface clip's size (SNX_SH_WINDOW_XY): every viewport is the surface clip then,
   depth 0 to 1, the scale, offset and swizzle left to the transform, as Eden's UpdateViewportsState has it. */
u32 vk_viewport_swizzle_key(const DsViewports* v) {
    u32 s = v->swizzle[0] & DS_SWIZZLE_MASK;
    if (!v->transform_on || s == DS_SWIZZLE_IDENTITY || s == DS_SWIZZLE_NEGATIVE_Y) return 0;
    return SNX_SH_SWIZZLE | s << SNX_SH_SWIZZLE_SHIFT;
}
u32 vk_viewport_swizzle_drawn(const DsViewports* v, u32 index) {
    if (index >= DS_VIEWPORTS_MAX) fatal("vulkan: viewport %u of the %u the GPU has", index, DS_VIEWPORTS_MAX);
    u32 key = vk_viewport_swizzle_key(v), own = v->swizzle[index] & DS_SWIZZLE_MASK;
    if (key) return key >> SNX_SH_SWIZZLE_SHIFT & DS_SWIZZLE_MASK;
    return own == DS_SWIZZLE_NEGATIVE_Y ? own : DS_SWIZZLE_IDENTITY;
}
VkViewport vk_viewport_from(const DsDynamic* d, const DsViewports* v, u32 index) {
    if (index >= DS_VIEWPORTS_MAX) fatal("vulkan: viewport %u of the %u the GPU has", index, DS_VIEWPORTS_MAX);
    const float* vs = v->scale[index];
    const float* vt = v->translate[index];
    float sx = vs[0], sy = vs[1], tx = vt[0], ty = vt[1], ax = sx < 0 ? -sx : sx;
    VkViewport vp;
    if (!v->transform_on) {
        u32 w, h;
        window_size(d, &w, &h);
        LOG_LIMIT(1,
                  "vulkan: viewport transform off: positions are pixels of the %ux%u surface clip at (%u, %u), "
                  "the viewport %ux%u of it\n",
                  d->clip_width, d->clip_height, d->clip_x, d->clip_y, w, h);
        float x = vk_scf((float)d->clip_x), y = vk_scf((float)d->clip_y);
        vp = (VkViewport){x, y, vk_scf((float)w), vk_scf((float)h), 0, 1};
    } else
        vp = (VkViewport){vk_scf(tx - ax), vk_scf(ty - sy), vk_scf(2 * ax), vk_scf(2 * sy), 0, 1};
    /* A lower-left window measures y from the surface clip's bottom. Match the 3D blit path's conversion. */
    if (d->window_origin & DS_ORIGIN_LOWER_LEFT) {
        vp.y += vk_scf((float)d->clip_height);
        vp.height = -vp.height;
    }
    if (!v->transform_on) return vp;
    if (vk_viewport_swizzle_drawn(v, index) == DS_SWIZZLE_NEGATIVE_Y) {
        vp.y += vp.height;
        vp.height = -vp.height;
    }
    float zn = v->z_near[index], zf = v->z_far[index];
    if (vs[2] != 0.0f || vt[2] != 0.0f) {
        zn = vt[2] - (d->depth_mode ? 0.0f : vs[2]);
        zf = vt[2] + vs[2];
    }
    vp.minDepth = zn < 0 ? 0 : zn > 1 ? 1 : zn;
    vp.maxDepth = zf < 0 ? 0 : zf > 1 ? 1 : zf;
    return vp;
}
/* the vertices of the geometry program's input primitive: the tessellator's output primitive (0xC8: the domain in
   bits 0-1, isolines 0, and the output in bits 8-9, points 0), or the draw's topology */
static u32 gs_input_vertices(u32 topology, int tes_on, u32 params) {
    if (tes_on) return ((params >> 8) & 3) == 0 ? 1 : (params & 3) == 0 ? 2 : 3;
    return topology == 0                      ? 1
           : topology <= 3                    ? 2
           : topology == 10 || topology == 11 ? 4
           : topology == 12 || topology == 13 ? 6
                                              : 3;
}

/* WINDOW_ORIGIN_FLIP_Y reverses the facing over a negative viewport too: the guest's negative scale, NegativeY and
   the lower-left origin mirror the winding on the console as their negative Vulkan viewports do here (Eden's
   UpdateFrontFace) */
VkFrontFace vk_render_front_face(const DsDynamic* d) {
    int cw = d->front_cw;
    if (d->window_origin & DS_ORIGIN_FLIP_Y) cw = !cw;
    return cw ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
}

/* the Vulkan topology of a draw's (the 3D engine's numbers, 14 a patch list) */
static VkPrimitiveTopology topology_vk(u32 topology) {
    static const VkPrimitiveTopology adjacent[5] = {
        VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY,
        VK_PRIMITIVE_TOPOLOGY_PATCH_LIST};
    if (topology >= 10 && topology <= 14) return adjacent[topology - 10];
    switch (topology) {
        case 0: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        case 1: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        case 2: /* a line loop: a list of its sides where the CPU makes it (draw_edges), else open */
        case 3: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
        case 5:
        case 8: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; /* quad strips are triangle strips */
        case 6:
        case 9: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;   /* polygons are fans */
        default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; /* triangles, and quads made into them */
    }
}
/* ------------------------------------------------------------ a draw's shaders and pipeline, kept between draws */
/* the draw state's groups (their generations, and their bytes' hashes in DrawKey) a draw's shaders and pipeline key are
   made from, but the vertex format, whose change is looked at closer (vertex_format_holds) */
static const u8 g_draw_groups[] = {DS_PROGRAMS, DS_BLEND, DS_RASTER_KEY, DS_XFB, DS_TARGET_FORMATS};
/* the programs a draw's registers select */
typedef struct {
    VkSh *vs, *tcs, *tes, *gs; /* the stages between NULL when off */
    VkSh* fs0;                 /* the fragment program as it is, NULL when off: its textures pick the variant drawn */
    u32 attr_int, attr_sint;   /* the integer vertex attributes, of all 32, which key the vertex program */
    u32 rt_int, rt_sint;       /* the integer color targets the registers name (rt_int_targets) */
    u32 topology;              /* the draw's, every primitive a patch with tessellation */
    int xfb_on;                /* transform feedback captures */
    int window_xy;             /* the viewport transform is off: the last stage keyed SNX_SH_WINDOW_XY */
    u32 swizzle;               /* the last stage's viewport swizzle key (vk_viewport_swizzle_key) */
    /* an Ounce's mesh draw (DrawCall.mesh): vs is the mesh program and tcs its task program (NULL for none), and prim
       the generics the mesh program writes per primitive, which key fs0 */
    int mesh;
    u32 prim;
    /* the compute-task path (sm86.h): the task program is a compute dispatch that writes its payload buffer, whose
       slots are payload_stride words for each task workgroup */
    int task_compute;
    u32 payload_stride;
} DrawShaders;
/* a draw's vertex layout (vi, which the pipeline key holds too without dynamic vertex input) and its bindings, for
   finding their buffers each draw: binding b reads guest stream key[b] & 31 from its base offset key[b] >> 5 on, with
   pad bytes past its last stride when still inside the stream's limit, or the constants of the attributes without
   data when key[b] is ~0u. When the guest's stride isn't a multiple of its attributes' components (guest_stride[b],
   else 0), the binding reads a copy with the vertices stride[b] apart, rounded up to a multiple of 4 (restride) */
typedef struct {
    VertexLayout vi;
    u32 key[33], pad[33], guest_stride[33];
    VkDeviceSize stride[33];
    u32 used;  /* the streams whose limits the bindings were planned with */
    u32 empty; /* attributes whose relative offsets are outside their guest bindings */
    /* a vertex program that fetches its own attributes (fetch_plan): each attribute's format word (SH_ATTR_), and vi
       its bindings, one a stream, for the lookups. No vertex input state is made from vi then */
    u32 fetch[32];
    u32 divisor[32]; /* each attribute's instance divisor, 0 for one a vertex (the last of its SH_ATTR_WORDS) */
} VertexPlan;
/* pl's vertex layout as dynamic state, when the one the command buffer has (g_dyn) is another or none. Every draw
   pipeline takes it dynamic then, so binding another keeps it; a draw before it is set reads a layout of the driver's */
static void vertex_input_set(VkCommandBuffer cb, const VertexPlan* pl, int fresh) {
    const VertexLayout* vi = &pl->vi;
    if (!fresh && g_dyn[t_rc].vi_set && g_dyn[t_rc].vi.nbind == vi->nbind && g_dyn[t_rc].vi.nattr == vi->nattr &&
        !memcmp(g_dyn[t_rc].vi.bind, vi->bind, vi->nbind * sizeof *vi->bind) &&
        !memcmp(g_dyn[t_rc].vi.attr, vi->attr, vi->nattr * sizeof *vi->attr) &&
        !memcmp(g_dyn[t_rc].vi_stride, pl->stride, vi->nbind * sizeof *pl->stride))
        return;
    VkVertexInputBindingDescription2EXT b[33];
    VkVertexInputAttributeDescription2EXT a[32];
    for (u32 i = 0; i < vi->nbind; i++)
        b[i] = (VkVertexInputBindingDescription2EXT){
            .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT,
            .binding = i,
            .stride = (u32)pl->stride[i],
            .inputRate = vi->bind[i].divisor ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX,
            .divisor = vi->bind[i].divisor ? vi->bind[i].divisor : 1}; /* 1 per vertex, as Vulkan requires */
    for (u32 i = 0; i < vi->nattr; i++)
        a[i] =
            (VkVertexInputAttributeDescription2EXT){.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
                                                    .location = vi->attr[i].loc,
                                                    .binding = vi->attr[i].binding,
                                                    .format = (VkFormat)vi->attr[i].format,
                                                    .offset = vi->attr[i].offset};
    g_dyn[t_rc].vi_set = 1;
    g_dyn[t_rc].vi.nattr = vi->nattr;
    g_dyn[t_rc].vi.nbind = vi->nbind;
    if (vi->nattr) memcpy(g_dyn[t_rc].vi.attr, vi->attr, vi->nattr * sizeof *vi->attr);
    if (vi->nbind) {
        memcpy(g_dyn[t_rc].vi.bind, vi->bind, vi->nbind * sizeof *vi->bind);
        memcpy(g_dyn[t_rc].vi_stride, pl->stride, vi->nbind * sizeof *pl->stride);
    }
    rec_CmdSetVertexInputEXT(cb, vi->nbind, b, vi->nattr, a);
}
/* what a pipeline key takes from the surfaces drawn to: the color slots up to the last bound one, those drawn to,
   which of them are integer, their formats, and the depth target's */
typedef struct {
    u32 n, present, is_int, stencil;
    u32 color[8], depth;
    u32 samples, depth_samples; /* color count (depth count for depth-only); 0 when color counts differ */
} TargetFormats;
/* A key of what a draw's shaders and pipeline are made from, by content: a hash of each group of g_draw_groups (of
   their bytes, not their generations: a draw between two of the same draw gives the groups new generations and leaves
   their bytes), the owner of the state, the draw's topology before tessellation makes it a patch list, whether it is a
   mesh draw, and whether the descriptor heaps are on. All its bytes are set, for memcmp */
enum { DRAW_KEY_GROUPS = 5 };
typedef char draw_key_groups_check[sizeof g_draw_groups == DRAW_KEY_GROUPS ? 1 : -1];
typedef struct {
    u64 hash[DRAW_KEY_GROUPS][2]; /* vk_hash128 (draw_group_hash) */
    u32 owner, topology;
    u32 mesh, heaps;
} DrawKey;
/* What a draw made from its state, kept for later draws while nothing it was made from changed: the state's owner and
   its groups (g_draw_groups and the vertex format), the draw's topology, the shaders' code (trusted while nothing wrote
   it since the entry's marks, as vk_shader_get trusts it: draw_code_quiet) and the constant buffer words their
   translation read (checked each draw, as vk_shader_get checks them on a hit). What else goes into it is found each
   draw and compared: the fragment variant's key (its textures' formats), the targets' formats, which vertex streams
   are empty, and whether the draw samples a target it renders to. Draws made all of it again, a 1 KiB key built and
   compared included, for each of the ~3,400 draws a frame in one game, most of them with the state of the draw
   before. draw_state_check=1 makes it again for each draw that keeps it, and warns of any difference: a register
   missing from a group, or an input that isn't compared */
#define SEAL_SPANS 4 /* a fold seal's ranges of guest memory banks (DrawKept.seal) */
typedef struct {
    DrawKey key;           /* owner, topology and the groups' hashes */
    u64 gen[DS_GENS];      /* the state's generations at the last draw that made or took it */
    u32 epoch;             /* vk_ww_epoch */
    u32 used;              /* g_draw[t_rc].use when last made or taken: of a set's ways, the one used longest ago makes room */
    /* g_vk.shader_generation when made or last found to hold, and the write tracking's marks before its shaders were
       found. A new epoch (3 a frame) or a game's shader cache invalidation (NVN_BARRIER_INVALIDATE_SHADER_BIT, about
       22 a frame in one game's town) keeps the entry while nothing wrote its programs' code since the marks
       (draw_code_quiet), as vk_shader_get keeps the shader it found at an address. Without it, each made every kept
       draw again: 300 of a frame's 2,700 draws on the renderer thread, at 8 us each */
    u64 shader_generation;
    u64 code_gw;
    u32 code_wseen;
    /* A program can have more than one translation, each with other constant buffer words folded (cb_fold.h), and
       vk_shader_get takes the one that folds the most words of those that hold. A kept shader still holds when
       another translation of its program starts to hold, because it doesn't read the words that the other folds. So
       fold_gen is vk_shader_fold_gen when the state was kept (no translation came since), and not_top has a bit for
       each shader of used_shaders that another translation of its program folded more than then. draw_holds
       asks vk_shader_chosen for those. Without these checks, draw_state_check=1 found 0.22% of the kept draws in one
       game's town with a fragment program that folded no word, where a lookup gave one that folded a word: the game
       had set that word to the value the other translation folded */
    u32 fold_gen, not_top;
    DrawShaders sh; /* the rest holds when sh.vs is set */
    FsKey fkey;
    VkSh* fs;
    VertexPlan plan;
    TargetFormats tf;
    PipeKey k; /* k and pipe hold together whenever pipe is set */
    VkPipeline pipe;
    /* the vertex format the state was made from, for a change that leaves what it read as it was: attributes and
       streams the vertex program doesn't read. The attributes changed in a third of one game's draws, and comparing
       what was read kept 66% of its draws where the register groups alone kept 60% */
    DsVertexFormat vfmt;
    u32 vstreams; /* the streams the attributes the vertex program reads name */
    /* nvn_binds: the ids of the last vertex formats that held for the entry and that did not (DsVertexFormat.id), 0
       none: a format's answer depends on its bytes and the entry alone */
    u32 vf_held, vf_failed;
    /* draw_slots=3: each used shader's fold seal (fold_seal_holds): the bindings of the banks its translation read
       words of, and the write tracking's epoch and clock and the GPU-side writes' generation when its words held */
    struct {
        u64 bind, gw, padds, uma, bgen, wgen, mmu;
        u64 gva[SEAL_SPANS], cpu[SEAL_SPANS];
        u32 len[SEAL_SPANS];
        u32 epoch, wseen, ok, fold, spans, seen; /* spans: SEAL_SPANS + 1 when the banks' pages are not known */
    } seal[6];
} DrawKept;
/* a group's hash at a generation (g_draw[t_rc].group) */
typedef struct {
    u64 gen, hash[2];
} DrawGroupHash;
/* The kept draws, in a table by their key (DrawKey), in sets of DRAW_WAYS ways, where a draw finds what an earlier
   draw of the same state made in this epoch, with draws of other state between them (A, B, A) or not. A set can hold
   two entries of one key, made from other vertex formats (vertex_format_holds) */
#define DRAW_SET_BITS  10
#define DRAW_WAYS      4
#define DRAW_TABLE     1 /* the table's first entry: set s's way w is DRAW_TABLE + s * DRAW_WAYS + w */
#define DRAW_HASH_BITS 6
static struct {
    DrawKept e[DRAW_TABLE + (DRAW_WAYS << DRAW_SET_BITS)]; /* 0 is none */
    u64 tag[1u << DRAW_SET_BITS][DRAW_WAYS]; /* each way's key mixed (draw_key_mix), odd; 0 when the way is empty */
    /* each group's last hashes by generation: a generation is one state of one owner's group (ds_generation_next), so
       a group hashed at a generation is the same bytes while it lasts. 0, a state never synced, is hashed each time */
    DrawGroupHash group[DRAW_KEY_GROUPS][1u << DRAW_HASH_BITS];
    u32 last; /* the entry the last draw made or took, 0 for none */
    u32 use;  /* counts the entries made or taken */
    VkSh* fs; /* the fragment shader the last draw drew with, which a capture's resolve reads */
    int told; /* draw_state_check=1's line is in the log */
} g_draw[RC_SLOTS];
u64 g_vk_draw_kept, g_vk_draw_checked;

static void draw_differs(const char* what) {
    g_stats.n.differs++;
    WARN_LIMIT(32,
               "vulkan: draw_state_check=1: a draw that kept an earlier draw's state has another %s when it is made "
               "again (%llu draws checked)\n",
               what, (unsigned long long)g_vk_draw_checked);
}
/* the next draw keeps nothing of the last one's. The table's entries stay: only draws of the guest's own state make
   them, and each is checked as a draw takes it */
static void kr_forget(void);
static void kr_drop_found(u32 found);
static void kr_drop_all(u32 slot);
static void cont_hist_forget(void);
static void cont_hist_drop_found(u32 found);
static void cont_hist_flush(void);
static void draw_forget(void) {
    g_draw[t_rc].last = 0;
    kr_forget();
}
/* entry i was found wrong (draw_state_check=1): emptied, and out of its set */
static void draw_drop(u32 i) {
    if (!i) return;
    g_draw[t_rc].e[i].sh.vs = NULL;
    if (i >= DRAW_TABLE) g_draw[t_rc].tag[(i - DRAW_TABLE) / DRAW_WAYS][(i - DRAW_TABLE) % DRAW_WAYS] = 0;
    if (g_draw[t_rc].last == i) g_draw[t_rc].last = 0;
    kr_drop_found(i);
    cont_hist_drop_found(i);
}
const VkSh* vk_render_last_fs(void) { return g_draw[t_rc].fs; }
void vk_render_draws_forget(void) {
    for (u32 slot = 0; slot < RC_SLOTS; slot++) { /* every slot's (RC_SLOTS) */
        memset(g_draw[slot].tag, 0, sizeof g_draw[slot].tag);
        g_draw[slot].last = 0; /* draw_forget's */
        kr_drop_all(slot);
    }
    /* and the constant buffers, views and samplers a later draw takes past its submission or in its frame: a loaded
       state's surfaces and buffers can be other objects at the same addresses */
    memset(g_cb, 0, sizeof g_cb); /* every slot's (RC_SLOTS), as each one below */
    memset(g_dset, 0, sizeof g_dset);
    for (u32 slot = 0; slot < RC_SLOTS; slot++)
        for (u32 i = 0; i < 1u << TEX_MEMO_SET_BITS; i++)
            for (u32 w = 0; w < TEX_MEMO_WAYS; w++)
                g_tex_memo[slot].set[i][w].view.frame = g_tex_memo[slot].set[i][w].smp.frame =
                    g_tex_memo[slot].set[i][w].slot.frame = 0;
    /* and the caches in front of them, which keep Surfs, buffers and words by those addresses too */
    memset(g_tex_recent, 0, sizeof g_tex_recent); /* TEX_RECENT_NONE */
    for (u32 slot = 0; slot < RC_SLOTS; slot++) g_fs_last[slot].valid = 0;
    memset(g_storage_recent, 0, sizeof g_storage_recent);
    memset(g_cb_windows, 0, sizeof g_cb_windows);
    memset(g_table_words, 0, sizeof g_table_words);
    cont_hist_forget();
}
/* group i of g_draw_groups of ds hashed: the hash its generation had, or (check: also, to compare) its bytes'. The
   targets' formats have no struct: what target_formats_differ (gpu/maxwell/draw_state.c) compares is hashed */
static void draw_group_hash(const DsState* ds, u32 i, int check, u64 out[2]) {
    u64 gen = ds->gen[g_draw_groups[i]], h[2];
    DrawGroupHash* had = &g_draw[t_rc].group[i][gen & ((1u << DRAW_HASH_BITS) - 1)];
    int known = gen && had->gen == gen;
    if (known && !check) {
        out[0] = had->hash[0];
        out[1] = had->hash[1];
        return;
    }
    switch (g_draw_groups[i]) {
        case DS_PROGRAMS: vk_hash128(&ds->prog, sizeof ds->prog, h); break;
        case DS_BLEND: vk_hash128(&ds->blend, sizeof ds->blend, h); break;
        case DS_RASTER_KEY: vk_hash128(&ds->rkey, sizeof ds->rkey, h); break;
        case DS_XFB: vk_hash128(&ds->xfb, sizeof ds->xfb, h); break;
        default: {
            u32 w[3 + DS_TARGETS_MAX] = {ds->tgt.count, ds->tgt.srgb_write, ds->tgt.msaa};
            for (u32 t = 0; t < DS_TARGETS_MAX; t++) w[3 + t] = ds->tgt.color[t].format;
            vk_hash128(w, sizeof w, h);
        }
    }
    g_stats.n.hashed++;
    if (known && (h[0] != had->hash[0] || h[1] != had->hash[1])) draw_differs("draw state hash");
    had->gen = gen;
    had->hash[0] = out[0] = h[0];
    had->hash[1] = out[1] = h[1];
}
static void draw_memo_key(const DsState* ds, u32 topology, int mesh, int check, DrawKey* key) {
    for (u32 i = 0; i < DRAW_KEY_GROUPS; i++) draw_group_hash(ds, i, check, key->hash[i]);
    key->owner = ds->owner;
    key->topology = topology;
    key->mesh = (u32)mesh;
    key->heaps = (u32)vk_heaps();
}
/* a key's words mixed, odd: its set is the top DRAW_SET_BITS */
static u64 draw_key_mix(const DrawKey* key) {
    u64 m = (u64)key->owner << 32 ^ (u64)key->topology << 2 ^ (u64)key->mesh << 1 ^ key->heaps;
    for (u32 i = 0; i < DRAW_KEY_GROUPS; i++) m = (m ^ key->hash[i][0]) * VK_FIB_MULT;
    return m | 1;
}
static u32 draw_key_set(u64 mix) { return (u32)(mix >> (64 - DRAW_SET_BITS)); }
/* the kept shaders that hold their constant buffer words: the stages, the fragment program and its variant */
static void used_shaders(const DrawKept* e, const VkSh* used[6]) {
    const DrawShaders* s = &e->sh;
    used[0] = s->vs;
    used[1] = s->tcs;
    used[2] = s->tes;
    used[3] = s->gs;
    used[4] = s->fs0;
    used[5] = e->fs;
}
/* whether the vertex format f is, in what e read of it, the one e was made from: the attributes the vertex program
   reads, the streams they name, and which of all 32 attributes are integers (they key the program) */
static int vertex_format_holds(const DsVertexFormat* f, const DrawKept* e) {
    const DrawShaders* s = &e->sh;
    const DsVertexFormat* k = &e->vfmt;
    u32 in = s->vs->si.in_mask, st = e->vstreams;
    if (f->is_int != s->attr_int || f->is_sint != s->attr_sint || ((f->constant ^ k->constant) & in) ||
        ((f->bgra ^ k->bgra) & in) || ((f->stream_on ^ k->stream_on) & st) || ((f->instanced ^ k->instanced) & st))
        return 0;
    for (u32 m = in; m; m &= m - 1) {
        u32 i = snx_ctz32(m);
        if (f->stream[i] != k->stream[i] || f->size[i] != k->size[i] || f->type[i] != k->type[i] ||
            f->offset[i] != k->offset[i])
            return 0;
    }
    for (u32 m = st; m; m &= m - 1) {
        u32 i = snx_ctz32(m);
        if (f->stride[i] != k->stride[i] || f->divisor[i] != k->divisor[i]) return 0;
    }
    return 1;
}
/* the write tracking's marks at the start of this thread's draw, before its shaders are found (draw_find) */
static _Thread_local struct {
    u64 gw;
    u32 wseen;
} t_code_marks;
/* whether nothing wrote the code of e's programs since e's marks: the vertex and fragment programs of ds, the ones
   e's groups name. 0 for the other stages and paths, which take the draw's lookups again */
static int draw_code_quiet(const DrawKept* e, const DsState* ds) {
    const DrawShaders* s = &e->sh;
    const DsPrograms* p = &ds->prog;
    if (s->mesh || s->task_compute || s->tcs || s->tes || s->gs || vk_host_programs(p)) return 0;
    const u64 a = (p->on & 1) ? p->code[0] : 0;
    return vk_shader_code_quiet(s->vs, p->code[1], a, e->code_wseen, e->code_gw) &&
           (!s->fs0 || vk_shader_code_quiet(s->fs0, p->code[5], 0, e->code_wseen, e->code_gw)) &&
           (!e->fs || e->fs == s->fs0 || vk_shader_code_quiet(e->fs, p->code[5], 0, e->code_wseen, e->code_gw));
}
/* draw_slots=3: the words a kept shader's translation folds (its constant buffer reads) hold with no read of them
   while no event moved: the same bindings of their banks, the same write tracking epoch (the CPU's writes come in at
   an epoch's intake), no GPU-side write and no result added (one pending over the words is newer than guest memory,
   and the read lands it). Any of those reads the words again (vk_shader_cb_hold) and seals them anew. The write
   tracking's pages cannot tell more inside an epoch: a page written before the seal still counts as written since it
   until its scan takes it in. With draw_state_check, a seal that holds is checked against the words themselves.

   An inline constant buffer write over a range that a result already holds pending moves none of those: its range is
   added to the pending ones, and nothing lands until the read. In one game's world about 11 seals a present held over
   words that such a write had changed. So a seal keeps the pages of its memory banks' words (vk_shader_cb_spans), and
   holds while no inline write is newer on them (vk_cbv_since), as C1's answers do. A chosen translation's seal keeps
   the pages and the bindings of each translation of its program: the chooser reads their words too. No chosen seal is
   kept while a translation that folds more missed only on words a pending result holds (vk_shader_chosen_unsure):
   at the load of one game's world, 18 seals in 600 presents held over such a translation, which held once the result
   landed.

   A seal of folded words (not chosen) checks the bindings by their group's generation (DS_BIND), and the words of the
   inline blocks directly (vk_shader_cb_inline_hold): bank 0's generation moves at each draw, as it holds the base
   vertex. A chosen translation keeps the blocks' generations in its sum: with other words, another translation of
   the program can be the one chosen */
/* chosen 1: the same seal for a shader that is not its program's top translation (HOLD_CHOSEN): the translation the
   chooser gives (vk_shader_chosen) depends on the same words, and on the translations there are (vk_shader_fold_gen,
   which a new one moves) */
typedef __typeof__(((DrawKept*)0)->seal[0]) FoldSeal;
/* whether no inline write is newer on seal f's pages than its last check */
static int seal_pages_hold(FoldSeal* f) {
    const u64 w = vk_cbv_wgen();
    if (w == f->wgen) return 1;
    if (f->spans > SEAL_SPANS) return 0;
    for (u32 j = 0; j < f->spans; j++)
        if (pend_hit_guest(&g_vk_cbv_pend, f->cpu[j], f->len[j]) && vk_cbv_since(f->cpu[j], f->len[j], f->wgen))
            return 0;
    f->wgen = w;
    return 1;
}
typedef struct {
    int valid;
    const PendPages* cbv_p;
    u64 gw, padds, uma, mmu, wgen;
    u32 fold;
} FoldStamps;
static int fold_seal_holds(DrawKept* e, int i, const DsState* ds, const VkSh* s, u32 epoch, int chosen,
                           FoldStamps* fs) {
    FoldSeal* f = &e->seal[i];
    if (!fs->valid) {
        fs->cbv_p = vk_cbv_pend_table();
        const u64 cbv_adds = atomic_load_explicit(&fs->cbv_p->adds, memory_order_relaxed);
        fs->gw = gpu_mem_generation();
        fs->padds = atomic_load_explicit(&g_pend_any.adds, memory_order_acquire) - cbv_adds;
        fs->uma = vk_uma_fast() ? vk_uma_writes() : 0;
        fs->mmu = gmmu_changes();
        fs->fold = vk_shader_fold_gen();
        fs->wgen = vk_cbv_wgen();
        fs->valid = 1;
    }
    const u64 gw = fs->gw, padds = fs->padds, uma = fs->uma, mmu = fs->mmu;
    const u32 fold = fs->fold;
    const int k = chosen ? SLOT_CHOSEN_KEPT : SLOT_SEAL_KEPT;
    int have_seen = 0, have_bind = 0, same_spans = 0;
    u32 old_seen = 0;
    u64 cur_bind = 0;
    if (f->ok && f->fold == fold) {
        have_seen = 1;
        old_seen = f->seen;
        const int st = s->stage == ST_TS ? DS_TASK : s->stage == ST_MS ? DS_MESH : s->stage <= ST_FS ? s->stage : 0;
        int any_inline = 0;
        if (!chosen && f->bgen == ds->gen[DS_BIND]) {
            cur_bind = f->bind;
            have_bind = 1;
            for (u32 m = old_seen; m; m &= m - 1) {
                if (ds_cb_inline(ds, st, snx_ctz32(m)).bytes) {
                    any_inline = 1;
                    break;
                }
            }
        } else {
            u64 h = VK_FIB_MULT;
            for (u32 m = old_seen; m; m &= m - 1) {
                const u32 idx = snx_ctz32(m);
                const DsCbBlock in = ds_cb_inline(ds, st, idx);
                if (in.bytes) any_inline = 1;
                const u64 w[3] = {in.bytes ? (u64)idx | 1ull << 32 : idx,
                                  in.bytes ? ds->bind.cb_inline[st][idx] : ds->bind.cb_addr[st][idx],
                                  in.bytes ? (chosen ? ds_cb_inline_gen(ds, st, idx) : 0) : ds->bind.cb_size[st][idx]};
                for (u32 j = 0; j < 3; j++) h = (h ^ w[j]) * VK_FIB_MULT;
            }
            cur_bind = h;
            have_bind = 1;
            if (!chosen && cur_bind == f->bind) f->bgen = ds->gen[DS_BIND];
        }
        same_spans = cur_bind == f->bind && f->mmu == mmu;
        if (same_spans && (!f->spans || f->uma == uma) &&
            (chosen || !any_inline || vk_shader_cb_inline_hold(ds, s))) {
            int hold = 1;
            if (f->spans > SEAL_SPANS)
                hold = f->epoch == epoch && f->gw == gw && f->padds == padds && f->wgen == fs->wgen;
            else if (f->spans) {
                if (!seal_pages_hold(f)) hold = 0;
                if (hold && f->epoch != epoch) {
                    for (u32 j = 0; j < f->spans && hold; j++)
                        if (vk_written_since_nolock(GP(f->cpu[j]), f->len[j], f->wseen)) hold = 0;
                    if (hold) f->epoch = epoch;
                }
                if (hold && f->gw != gw) {
                    for (u32 j = 0; j < f->spans && hold; j++)
                        if (gpu_mem_dirty_since(f->gw, f->gva[j], f->len[j])) hold = 0;
                    if (hold) f->gw = gw;
                }
                if (hold && f->padds != padds) {
                    const PendPages* const cbv_p = fs->cbv_p;
                    for (u32 j = 0; j < f->spans && hold; j++)
                        if (pend_hit_beyond(&g_pend_any, cbv_p, f->cpu[j] >> 12,
                                            (f->cpu[j] + f->len[j] - 1) >> 12))
                            hold = 0;
                    if (hold) f->padds = padds;
                }
            }
            if (hold) {
                g_slot_n[k]++;
                if (g_settings.draw_state_check && !(chosen ? vk_shader_chosen(ds, s) : vk_shader_cb_hold(ds, s)))
                    slot_wrong(chosen ? "chosen translation" : "folded constant buffer words");
                return 1;
            }
        }
    }
    g_slot_n[k + 1]++;
    f->ok = 0;
    fs->valid = 0;
    const u64 wgen = fs->wgen; /* before the words are read */
    const u32 wseen = vk_ww_now();
    if (!(chosen ? vk_shader_chosen(ds, s) : vk_shader_cb_hold(ds, s))) return 0;
    const u32 seen = have_seen ? old_seen : vk_shader_cb_banks(s, chosen);
    const u64 bind = have_bind ? cur_bind : vk_shader_cb_bind_sum_mask(ds, s->stage, seen, chosen);
    f->ok = 1;
    f->bind = bind;
    f->bgen = ds->gen[DS_BIND];
    f->gw = gw;
    f->padds = padds;
    f->uma = uma;
    f->mmu = mmu;
    f->wgen = wgen;
    f->epoch = epoch;
    f->wseen = wseen;
    f->fold = fold;
    f->seen = seen;
    if (!same_spans) {
        /* defer vk_shader_cb_spans + gmmu_run until this binding is actually reused (avoids per-object UBO churn) */
        f->spans = SEAL_SPANS + 2;
    } else if (f->spans == SEAL_SPANS + 2) {
        f->spans = vk_shader_cb_spans(ds, s, chosen, f->gva, f->len, SEAL_SPANS);
        for (u32 j = 0; j < f->spans && f->spans <= SEAL_SPANS; j++)
            if (gmmu_run(f->gva[j], f->len[j], &f->cpu[j]) != f->len[j]) f->spans = SEAL_SPANS + 1;
    }
    if (chosen && vk_shader_chosen_unsure(ds, s)) f->ok = 0; /* this draw's, but the next one asks again */
    return 1;
}
/* whether entry e, whose groups' bytes are this draw's, holds for this draw of ds, as far as what is checked before
   drawing tells */
static int draw_shaders_hold(DrawKept* e, const DsState* ds, u32 epoch);
static int vertex_plan_make(const DsState* ds, const VkSh* vs, int mesh, PipeKey* k, VertexPlan* pl);
static u64 g_replans[2]; /* the entries' plans made again for another vertex format, and refused */
/* e failed the vertex format of ds. Where the format leaves e's pipeline and shaders as they are
   (dynamic vertex input, no named fetch formats, the same integer attributes), e takes a plan for this format and
   holds: one entry, pipeline and resolve for each draw, whatever vertex format its calls take, as DXVK keeps the
   vertex layout as dynamic state. The plan's format is e's from then on. In one game's world about 4,000 kept draws
   a present failed the vertex format, and about 1,100 entries a present took a plan here: 337 full draws a present
   became continuations, and the draws took 0.76 ms a present less */
static int vertex_format_replan(DrawKept* e, const DsState* ds) {
    const DrawShaders* s = &e->sh;
    if (!g_vk.vertex_input_dynamic || s->mesh || !s->vs || !e->pipe) return 0;
    if (s->vs->si.vertex_fetch && !g_vk.fetch_unnamed) return 0;
    if (ds->vfmt.is_int != s->attr_int || ds->vfmt.is_sint != s->attr_sint) {
        g_replans[1]++;
        return 0;
    }
    VertexPlan pl;
    if (e->k.fetch != (u32)(s->vs->si.vertex_fetch != 0) || !vertex_plan_make(ds, s->vs, 0, NULL, &pl)) {
        g_replans[1]++;
        return 0;
    }
    e->plan = pl;
    e->vfmt = ds->vfmt;
    e->vstreams = 0;
    for (u32 m = s->vs->si.in_mask; m; m &= m - 1) e->vstreams |= 1u << ds->vfmt.stream[snx_ctz32(m)];
    g_replans[0]++;
    return 1;
}
static int draw_holds(DrawKept* e, const DsState* ds, u32 topology, int mesh, u32 epoch) {
    const DrawShaders* s = &e->sh;
    /* a draw's path, as draw_shaders' mesh argument: 1 mesh, 2 the compute-task path (sm86.h) */
    if (!s->vs || (int)(s->mesh | (s->task_compute ? 2 : 0)) != mesh) return hold_no(HOLD_PATH);
    /* A translation came since the entry was kept. It ends the entry only for a program of its own: each used shader
       that another translation now folds more of is not the top one any more (not_top), and the loop below asks the
       lookup for it (vk_shader_chosen, fold_seal_holds), as draw_keep sets it for a new entry. One count for all the
       programs failed each kept entry once at each translation: about 770 checks a present in one game's world, and
       each made its entry again in another way of the set */
    const u32 fold_gen = vk_shader_fold_gen();
    if (e->fold_gen != fold_gen) {
        const VkSh* used[6];
        used_shaders(e, used);
        for (int i = 0; i < 6; i++)
            if (used[i] && !(e->not_top >> i & 1) && !vk_shader_fold_top(used[i])) e->not_top |= 1u << i;
        g_hold_fail[HOLD_FOLD]++; /* counted as a check that moved, not one that failed */
        e->fold_gen = fold_gen;
    }
    if (e->k.heaps != (u32)vk_heaps()) return hold_no(HOLD_HEAPS);
    if (e->key.owner != ds->owner || e->key.topology != topology) return hold_no(HOLD_KEY);
    if (e->gen[DS_VFORMAT] != ds->gen[DS_VFORMAT]) { /* the vertex format changed: what the state read may not have */
        /* nvn_binds: a format of the id that held before is the same bytes, and holds again with no compare. With
           nvn_binds=1 or draw_state_check, it is compared all the same */
        u32 id = g_settings.nvn_binds ? ds->vfmt.id : 0;
        const int by_id = id && (id == e->vf_held || id == e->vf_failed);
        int holds = id && id == e->vf_held;
        if (by_id) g_slot_n[SLOT_VF_BY_ID]++;
        if (!by_id || g_settings.nvn_binds == 1 || g_settings.draw_state_check) {
            g_slot_n[SLOT_VF_COMPARED]++;
            const int made = vertex_format_holds(&ds->vfmt, e);
            if (by_id && made != holds) slot_wrong("vertex format id");
            holds = made;
        }
        if (!holds && vertex_format_replan(e, ds)) { /* the same pipeline and shaders: a plan for this format */
            holds = 1;
            id = 0; /* the plan's format has no id to hold for */
        }
        if (!holds) {
            e->vf_failed = id;
            return hold_no(HOLD_VFORMAT);
        }
        e->gen[DS_VFORMAT] = ds->gen[DS_VFORMAT];
        e->vf_held = id;
    }
    if (s->xfb_on != xfb_wanted(ds->prog.xfb_on)) return hold_no(HOLD_XFB); /* capture began or ended */
    if (s->window_xy != !ds->vp.transform_on) return hold_no(HOLD_WINDOW);  /* the viewports' group keys no shader */
    if (s->swizzle != vk_viewport_swizzle_key(&ds->vp)) return hold_no(HOLD_SWIZZLE);
    if (e->epoch != epoch || e->shader_generation != g_vk.shader_generation) { /* last: it reads the write tracking */
        const u64 t = g_ph.in_find ? ph_now() : 0;
        const int quiet = draw_code_quiet(e, ds);
        if (t) g_ph.f_d[2] += ph_now() - t;
        if (!quiet) return hold_no(HOLD_CODE);
        e->epoch = epoch;
        e->shader_generation = g_vk.shader_generation;
        e->code_gw = t_code_marks.gw;
        e->code_wseen = t_code_marks.wseen;
    }
    const u64 ts = g_ph.in_find ? ph_now() : 0;
    const int held = draw_shaders_hold(e, ds, epoch);
    if (ts) g_ph.f_d[3] += ph_now() - ts;
    return held;
}
/* draw_holds' last check: each used shader is still the chosen one, and its constant words still hold */
static int draw_shaders_hold(DrawKept* e, const DsState* ds, u32 epoch) {
    const VkSh* used[6];
    used_shaders(e, used);
    FoldStamps fs = {.valid = 0};
    for (int i = 0; i < 6; i++) {
        if (!used[i] || (i == 5 && used[5] == used[4])) continue;
        if (e->not_top >> i & 1) {
            if (!(g_settings.draw_slots >= 3 ? fold_seal_holds(e, i, ds, used[i], epoch, 1, &fs)
                                             : vk_shader_chosen(ds, used[i])))
                return hold_no(HOLD_CHOSEN);
        } else if (used[i]->cbr.n && !(g_settings.draw_slots >= 3 ? fold_seal_holds(e, i, ds, used[i], epoch, 0, &fs)
                                                                  : vk_shader_cb_hold(ds, used[i])))
            return hold_no(HOLD_CB);
    }
    return 1;
}
/* draw_holds, with its ticks for the find's parts (draw_timing) */
static int draw_holds_timed(DrawKept* e, const DsState* ds, u32 topology, int mesh, u32 epoch) {
    if (!g_ph.in_find) return draw_holds(e, ds, topology, mesh, epoch);
    const u64 t = ph_now();
    const int r = draw_holds(e, ds, topology, mesh, epoch);
    g_ph.f_d[1] += ph_now() - t;
    return r;
}
/* The kept entry that holds for this draw of ds, 0 for none: the last draw's when the groups' generations are its, as
   they are for most draws in a row; else the table's latest entry of the draw's key that holds. *key is made when the
   table is looked in (*have set). check (draw_state_check=1): the groups are hashed again, and the last draw's entry's
   key is compared with them */
static u32 draw_find(const DsState* ds, u32 topology, int mesh, u32 epoch, int check, DrawKey* key, int* have) {
    u32 last = g_draw[t_rc].last;
    t_code_marks.gw = gpu_mem_generation();
    t_code_marks.wseen = vk_ww_now();
    *have = 0;
    g_stats.n.lookups++;
    if (last) {
        DrawKept* e = &g_draw[t_rc].e[last];
        int same = e->sh.vs != NULL;
        for (u32 i = 0; same && i < DRAW_KEY_GROUPS; i++)
            same = e->gen[g_draw_groups[i]] == ds->gen[g_draw_groups[i]];
        if (same && draw_holds_timed(e, ds, topology, mesh, epoch)) {
            if (check) {
                draw_memo_key(ds, topology, mesh, 1, key);
                *have = 1;
                if (memcmp(key, &e->key, sizeof *key)) draw_differs("draw state key");
            }
            g_stats.n.last++;
            return last;
        }
        /* A no past the owner's and topology's check, with the groups' generations the last draw's: the key is the
           last entry's. In one game's world about 620 draws a present took another vertex format than the last draw
           of the same state, and each made the key of its groups again */
        if (same && t_hold_why > HOLD_KEY && !check && e->key.mesh == (u32)mesh && e->key.heaps == (u32)vk_heaps()) {
            *key = e->key;
            *have = 1;
            g_key_kept++;
        }
    }
    if (!*have) {
        const u64 t = g_ph.in_find ? ph_now() : 0;
        draw_memo_key(ds, topology, mesh, check, key);
        if (t) g_ph.f_d[0] += ph_now() - t;
    }
    *have = 1;
    u64 mix = draw_key_mix(key);
    u32 set = draw_key_set(mix), found = 0, met = 0;
    for (u32 w = 0; w < DRAW_WAYS; w++) {
        u32 i = DRAW_TABLE + set * DRAW_WAYS + w;
        DrawKept* e = &g_draw[t_rc].e[i];
        if (g_draw[t_rc].tag[set][w] != mix || memcmp(&e->key, key, sizeof *key)) continue;
        met = 1;
        if (found && (i32)(e->used - g_draw[t_rc].e[found].used) < 0) continue; /* the latest of those that hold */
        if (draw_holds_timed(e, ds, topology, mesh, epoch))
            found = i;
        else if (t_hold_why == HOLD_CODE) {
            g_draw[t_rc].tag[set][w] = 0; /* code written since e's marks: e can never hold again */
            kr_drop_found(i);
        }
    }
    if (!met) g_hold_fail[HOLD_NONE]++;
    if (!found) return 0;
    DrawKept* e = &g_draw[t_rc].e[found];
    for (u32 i = 0; i < DRAW_KEY_GROUPS; i++) e->gen[g_draw_groups[i]] = ds->gen[g_draw_groups[i]];
    g_stats.n.table++;
    return found;
}
/* the entry a draw's state is kept in: found, which the draw found and couldn't take (of the same key), else an empty
   way of its key's set, else the way used longest ago */
static u32 draw_slot(const DrawKey* key, u32 found) {
    if (found >= DRAW_TABLE) return found;
    u64 mix = draw_key_mix(key);
    u32 set = draw_key_set(mix), w = 0;
    const DrawKept* ways = &g_draw[t_rc].e[DRAW_TABLE + set * DRAW_WAYS];
    for (u32 v = 1; v < DRAW_WAYS && g_draw[t_rc].tag[set][w]; v++)
        if (!g_draw[t_rc].tag[set][v] || (i32)(ways[v].used - ways[w].used) < 0) w = v;
    if (g_draw[t_rc].tag[set][w]) g_stats.n.evicted++;
    g_draw[t_rc].tag[set][w] = mix;
    return DRAW_TABLE + set * DRAW_WAYS + w;
}
/* What a draw made, kept in the table for later draws: in the entry found when it didn't hold, else in a way of its
   key's set. pipe: VK_NULL_HANDLE for a draw that drew with none of its own (a feedback draw's probe, render_draw_main),
   and the draw that takes the entry makes it from the entry's key. The entry */
static u32 draw_keep(const DsState* ds, const DrawKey* key, u32 found, u32 epoch, const DrawShaders* sh,
                     const FsKey* fk, VkSh* fs, const TargetFormats* tf, const VertexPlan* pl, const PipeKey* k,
                     VkPipeline pipe) {
    u32 slot = draw_slot(key, found);
    kr_drop_found(slot);
    DrawKept* e = &g_draw[t_rc].e[slot];
    e->key = *key;
    g_stats.n.made++;
    e->epoch = epoch;
    e->used = ++g_draw[t_rc].use;
    e->shader_generation = g_vk.shader_generation;
    e->code_gw = t_code_marks.gw;
    e->code_wseen = t_code_marks.wseen;
    /* the translations as they are after this draw's lookups, which can have made some */
    e->fold_gen = vk_shader_fold_gen();
    e->sh = *sh;
    e->fkey = *fk;
    e->fs = fs;
    const VkSh* used[6];
    used_shaders(e, used);
    e->not_top = 0;
    memset(e->seal, 0, sizeof e->seal); /* a new entry's shaders: no seal yet */
    for (int i = 0; i < 6; i++)
        if (used[i] && !vk_shader_fold_top(used[i])) e->not_top |= 1u << i;
    e->tf = *tf;
    if (pl != &e->plan) e->plan = *pl;
    if (k != &e->k) e->k = *k;
    e->pipe = pipe;
    memcpy(e->gen, ds->gen, sizeof e->gen);
    e->vfmt = ds->vfmt;
    e->vf_held = ds->vfmt.id;
    e->vf_failed = 0;
    e->vstreams = 0;
    for (u32 m = sh->vs->si.in_mask; m; m &= m - 1) e->vstreams |= 1u << ds->vfmt.stream[snx_ctz32(m)];
    return slot;
}
static int draw_shaders_same(const DrawShaders* a, const DrawShaders* b) {
    return a->vs == b->vs && a->tcs == b->tcs && a->tes == b->tes && a->gs == b->gs && a->fs0 == b->fs0 &&
           a->attr_int == b->attr_int && a->attr_sint == b->attr_sint && a->rt_int == b->rt_int &&
           a->rt_sint == b->rt_sint && a->topology == b->topology && a->xfb_on == b->xfb_on &&
           a->window_xy == b->window_xy && a->swizzle == b->swizzle && a->mesh == b->mesh && a->prim == b->prim &&
           a->task_compute == b->task_compute && a->payload_stride == b->payload_stride;
}
/* An Ounce's mesh draw's shaders (DrawCall.mesh): the mesh program in vs, its task program in tcs, and the fragment
   program keyed on the generics the mesh program writes per primitive. 0 when the draw is skipped, the reason logged
   once for each */
static int mesh_shaders(const DsState* ds, DrawShaders* o, int task_compute) {
    const DsPrograms* p = &ds->prog;
    const DsMeshKey* k = &p->mesh_key;
    u32 stride = 0;
    *o = (DrawShaders){.mesh = 1, .topology = 4, .attr_int = ds->vfmt.is_int, .attr_sint = ds->vfmt.is_sint};
    if (!g_vk.has_mesh) return 0; /* device.c's mesh_choose said why */
    if (!p->mesh || k->has_task != (p->task != 0)) {
        LOG_LIMIT(4, "vulkan: a mesh draw with %s mesh program and %s task program (skipped)\n", p->mesh ? "a" : "no",
                  p->task ? "a" : "no");
        return 0;
    }
    if (p->task && (!g_vk.has_task || g_vk_stage_sets <= (u32)shader_vk_set(ST_TS))) {
        LOG_LIMIT(1, "vulkan: this GPU has no task shaders, or too few descriptor sets for them: mesh draws with a "
                     "task program are skipped\n");
        return 0;
    }
    /* the compute-task path's slot: the larger of the two programs' payloads, as sm86.h's buffer has them */
    if (task_compute) {
        u32 task_words = ((u32)k->task_payload + 3u) / 4u, mesh_words = ((u32)k->mesh_payload + 3u) / 4u;
        stride = task_words > mesh_words ? task_words : mesh_words;
        if (!stride) {
            LOG_LIMIT(4, "vulkan: a mesh draw with a task program of no payload (drawn natively)\n");
            task_compute = 0;
        }
    }
    o->task_compute = task_compute;
    o->payload_stride = stride;
    o->vs = vk_shader_mesh(ds, p->mesh, ST_MS, k, stride, task_compute);
    o->tcs = p->task ? vk_shader_mesh(ds, p->task, ST_TS, k, stride, task_compute) : NULL;
    int bad = !o->vs || o->vs->failed ? 1 : p->task && (!o->tcs || o->tcs->failed) ? 2 : 0;
    if (bad) {
        const VkSh* s = bad == 1 ? o->vs : o->tcs;
        LOG_LIMIT(
            16,
            "vulkan: a mesh draw skipped: its %s program at %llx (%u and %u invocations, payload %#x, %u vertices "
            "and %u primitives, per-primitive SPH at %#x) %s%s\n",
            bad == 1 ? "mesh" : "task", (unsigned long long)(bad == 1 ? p->mesh : p->task), k->task_threads,
            k->mesh_threads, k->mesh_payload, k->max_vertices, k->max_primitives, k->prim_sph,
            s ? "isn't translated: " : "has no shader",
            !s                           ? ""
            : s->si.first_unsupported[0] ? s->si.first_unsupported
                                         : "unsupported feature");
        return 0;
    }
    o->prim = o->vs->si.prim_mask;
    o->fs0 = (p->on >> 5 & 1)
                 ? vk_shader_get(ds, p->code[5], 0, ST_FS, 0, 0, 0, 0, o->prim, 0, 0, 0, 0, NULL, NULL, 0, 0, 0, 0)
                 : NULL;
    if (o->fs0 && !o->fs0->failed && o->fs0->si.reads_primitive_id) {
        /* the mesh translation writes no PrimitiveId, which the fragment program would read undefined */
        LOG_LIMIT(4, "vulkan: a mesh draw whose fragment program at %llx reads the primitive's number, which the mesh "
                     "program doesn't write (skipped)\n",
                  (unsigned long long)p->code[5]);
        return 0;
    }
    rt_int_targets(&ds->tgt, &o->rt_int, &o->rt_sint);
    return 1;
}
/* the shaders of a draw of host programs (DS_HOST_PROGRAM): the vertex and fragment modules as they were given,
   nothing between them and no variant of either, which their GLSL decided. 0 when the draw is skipped (said once) */
static int host_shaders(const DsState* ds, u32 topology, DrawShaders* o) {
    const DsPrograms* p = &ds->prog;
    int fs_on = p->on >> 5 & 1;
    *o = (DrawShaders){.topology = topology,
                       .window_xy = !ds->vp.transform_on,
                       .attr_int = ds->vfmt.is_int,
                       .attr_sint = ds->vfmt.is_sint};
    if ((p->on & 0x1d) || p->xfb_on || vk_viewport_swizzle_key(&ds->vp)) {
        LOG_LIMIT(4,
                  "vulkan: a draw of host programs with program slots %#x on, capture %u and a viewport swizzle "
                  "(%#x) skipped: host programs take a vertex and a fragment stage, nothing more\n",
                  (unsigned)p->on, (unsigned)p->xfb_on, (unsigned)vk_viewport_swizzle_key(&ds->vp));
        return 0;
    }
    o->vs = vk_host_shader(p->code[1], ST_VS);
    o->fs0 = fs_on ? vk_host_shader(p->code[5], ST_FS) : NULL;
    if (!o->vs || (fs_on && !o->fs0)) {
        LOG_LIMIT(4, "vulkan: a draw skipped: its programs %llx and %llx aren't host programs the renderer was given\n",
                  (unsigned long long)p->code[1], (unsigned long long)p->code[5]);
        return 0;
    }
    rt_int_targets(&ds->tgt, &o->rt_int, &o->rt_sint);
    return 1;
}
/* the shaders of the programs, the vertex format and the targets of ds for a draw of topology: 0 when the draw is
   skipped */
static int draw_shaders(const DsState* ds, u32 topology, int mesh, DrawShaders* o) {
    const DsPrograms* p = &ds->prog;
    if (mesh) return mesh_shaders(ds, o, (mesh & 2) != 0);
    if (vk_host_programs(p)) return host_shaders(ds, topology, o);
    o->mesh = 0;
    o->prim = 0;
    const DsVertexFormat* vf = &ds->vfmt;
    /* shaders: VertexB always runs (after VertexA when that is on), the fragment stage when enabled */
    u32 attr_int = vf->is_int, attr_sint = vf->is_sint, clip;
    int tcs_on, tes_on, gs_on;
    /* the stages between: tessellation control and evaluation (program slots 2 and 3), geometry (slot 4) */
    tcs_on = p->on >> 2 & 1;
    tes_on = p->on >> 3 & 1;
    /* an SM86 tessellation control program that runs no invocation is the driver's stand-in for none: the
       passthrough below takes its place (sm86_tcs_empty) */
    if (tcs_on && g_shader_sm86 && sm86_tcs_empty(gmem_r32(p->code[2] + 8))) tcs_on = 0;
    gs_on = p->on >> 4 & 1;
    if ((tcs_on || tes_on || gs_on) && g_vk_stage_sets < 5) {
        LOG_LIMIT(1, "vulkan: this GPU binds too few descriptor sets for tessellation and geometry (draw skipped)\n");
        return 0;
    }
    if (tcs_on && !tes_on) {
        LOG_LIMIT(1, "vulkan: tessellation control without an evaluation program (draw skipped)\n");
        return 0;
    }
    if ((topology == 14 && !tes_on) || (topology >= 10 && topology <= 13 && !gs_on))
        return 0;              /* patches and adjacency need the stages above */
    if (tes_on) topology = 14; /* every primitive is a patch with tessellation, as Vulkan requires */
    /* a clip distance the program writes clips only when its bit is set, in the last stage before rasterization,
       which takes its position from pixels with the viewport transform off, and applies a swizzle the viewport can't */
    o->swizzle = vk_viewport_swizzle_key(&ds->vp);
    clip = p->clip_enable | (ds->vp.transform_on ? 0 : SNX_SH_WINDOW_XY) | o->swizzle;
    /* transform feedback: what the last stage before rasterization captures */
    const ShXfb* xfb = &ds->xfb;
    int xfb_on = xfb_wanted(p->xfb_on), xfb_key = xfb_on;
    if (xfb_on && !g_vk.has_xfb && (tes_on || gs_on)) { /* xfb_write stores from the vertex stage */
        LOG_LIMIT(1,
                  "vulkan: transform feedback after tessellation or geometry isn't captured without the extension\n");
        xfb_key = 0;
    }
    o->topology = topology;
    o->xfb_on = xfb_on;
    o->window_xy = !ds->vp.transform_on;
    o->attr_int = attr_int;
    o->attr_sint = attr_sint;
    o->vs = vk_shader_get(ds, p->code[1], (p->on & 1) ? p->code[0] : 0, ST_VS, attr_int, attr_sint, 0, 0,
                          tes_on || gs_on ? SNX_SH_NOT_LAST : clip, 0, 0, 0, 0,
                          xfb_key && !tes_on && !gs_on ? xfb : NULL, NULL, 0, 0, 0, 0);
    /* a vertex program's images and integer textures pick its variant as a fragment program's do (fs_key) */
    u32 vs_signed_images = 0, vs_signed_tex = 0;
    u32 vs_images = o->vs && !o->vs->failed && o->vs->si.nimg ? image_variant(ds, 0, o->vs, &vs_signed_images) : 0;
    u64 vs_rect = 0;
    u8 vs_query[SH_MAXTEX] = {0};
    int vs_queried = 0;
    u32 vs_tex = o->vs && !o->vs->failed && o->vs->si.ntex
                     ? vs_tex_variant(ds, o->vs, &vs_signed_tex, &vs_rect, vs_query, &vs_queried)
                     : 0;
    if (vs_images || vs_signed_images || vs_tex || vs_rect || vs_queried)
        o->vs = vk_shader_get(ds, p->code[1], (p->on & 1) ? p->code[0] : 0, ST_VS, attr_int, attr_sint, vs_images << 8,
                              vs_signed_images << 8, tes_on || gs_on ? SNX_SH_NOT_LAST : clip, 0, vs_tex, vs_signed_tex,
                              vs_rect, xfb_key && !tes_on && !gs_on ? xfb : NULL, vs_queried ? vs_query : NULL, 0, 0, vs_images, vs_signed_images);
    o->tcs = tcs_on
                 ? vk_shader_get(ds, p->code[2], 0, ST_TCS, 0, 0, 0, 0, SNX_SH_NOT_LAST, 0, 0, 0, 0, NULL, NULL, 0, 0, 0, 0)
                 : NULL;
    o->tes = tes_on
                 ? vk_shader_get(ds, p->code[3], 0, ST_TES, 0, 0, p->tess_params & 0x333, 0,
                                 gs_on ? SNX_SH_NOT_LAST : clip, 0, 0, 0, 0, xfb_key && !gs_on ? xfb : NULL, NULL, 0, 0, 0, 0)
                 : NULL;
    if (tes_on && !tcs_on)
        o->tcs = vk_tess_passthrough(ds->rkey.patch_vertices ? ds->rkey.patch_vertices : 1, o->vs, o->tes);
    /* the generics the stage before writes, which an SM86 passthrough program forwards (and no others). A Maxwell
       program doesn't read them: 0 keeps its key one for each program */
    const VkSh* before = tes_on ? o->tes : o->vs;
    u32 before_out = g_shader_sm86 && before && !before->failed ? before->si.out_mask : 0;
    o->gs = gs_on ? vk_shader_get(ds, p->code[4], 0, ST_GS, 0, 0, gs_input_vertices(topology, tes_on, p->tess_params),
                                  before_out, clip, 0, 0, 0, 0, xfb_key ? xfb : NULL, NULL, 0, 0, 0, 0)
                  : NULL;
    VkSh** middle[3] = {&o->tcs, &o->tes, &o->gs};
    for (int i = 0; i < 3; i++) {
        VkSh* base = *middle[i];
        if (!base || base->failed || !base->si.nimg) continue;
        u32 signed_images;
        u32 images = image_variant(ds, i + ST_TCS, base, &signed_images);
        if (!images && !signed_images) continue;
        *middle[i] = vk_shader_get(ds, p->code[i + 2], 0, i + ST_TCS, 0, 0, base->mask[4], base->mask[5],
                                   base->mask[6], 0, base->mask[9], base->mask[10], 0,
                                   (base->mask[7] || base->mask[8]) ? &base->si.xfb : NULL, NULL, 0, 0, images,
                                   signed_images);
    }
    {
        /* the first stage that has no shader to run: the draw is left out, and the log says which program and why */
        int bad = !o->vs || o->vs->failed                 ? 1
                  : tes_on && (!o->tcs || o->tcs->failed) ? 2
                  : tes_on && (!o->tes || o->tes->failed) ? 3
                  : gs_on && (!o->gs || o->gs->failed)    ? 4
                                                          : 0;
        static const char* const names[5] = {"", "vertex", "tessellation control", "tessellation evaluation",
                                             "geometry"};
        const VkSh* s = bad == 1 ? o->vs : bad == 2 ? o->tcs : bad == 3 ? o->tes : o->gs;
        /* each stage and address once, for the first 32: a run's skips can come from one program or from many */
        static u64 said[32];
        static u32 nsaid;
        u64 key = p->code[bad] << 3 | (u64)bad;
        u32 k;
        for (k = 0; bad && k < nsaid && said[k] != key; k++) {}
        if (bad && k == nsaid && nsaid < 32) {
            said[nsaid++] = key;
            LOG("vulkan: a draw skipped: its %s program at %llx %s%s\n", names[bad], (unsigned long long)p->code[bad],
                s ? "isn't translated: " : "has no shader: out of memory",
                !s                           ? ""
                : s->si.first_unsupported[0] ? s->si.first_unsupported
                                             : "unsupported feature or float controls");
        }
        if (bad) return 0;
    }
    o->fs0 =
        (p->on >> 5 & 1) ? vk_shader_get(ds, p->code[5], 0, ST_FS, 0, 0, 0, 0, 0, 0, 0, 0, 0, NULL, NULL, 0, 0, 0, 0) : NULL;
    rt_int_targets(&ds->tgt, &o->rt_int, &o->rt_sint);
    return 1;
}
/* The varying pass of a draw with shaders sh (ShaderInfo.varying, the fragment program's key): none where the host
   interpolates as the console does (g_vk.host_varying: NVIDIA's driver, which Eden leaves alone too). A pass needs
   the fragment program straight after the vertex program, whose position is the rasterizer's as written (no swizzle
   the program applies, the viewport transform on) in viewport 0, and triangles drawn filled. The per-vertex pass
   (per_vertex: the draw may take it) is for a draw of quads, the game's own topology, that culls no face, and
   captures nothing: the huge clipped primitives one game draws its sea of clouds and its sky with. Eden's rule (PR
   4575, vk_pipeline_cache.cpp):
   on every draw the pass cost two other games 4 and 7 points of GPU time for nothing visible. The position goes in
   the generic after the last one the two programs use, and the position inputs stay the position pass's. Every other
   draw takes the position pass, and so does a quad draw the device can do no better for */
static u32 draw_varying(const DsState* ds, const DrawShaders* sh, int per_vertex) {
    const VkSh *vs = sh->vs, *fs = sh->fs0;
    if (g_vk.host_varying || sh->mesh || sh->tcs || sh->tes || sh->gs || !fs ||
        vk_host_programs(&ds->prog)) /* a host program interpolates as its GLSL asks, as the device does */
        return 0;
    if (vs->si.writes_viewport || sh->window_xy || sh->swizzle || sh->topology < 4 || sh->topology > 9 ||
        ds->rkey.polygon != DS_POLYGON_FILL)
        return 0;
    u32 used = vs->si.out_mask | fs->si.in_mask, smooth = vs->si.out_mask & fs->si.smooth_in_mask;
    u32 positions = vs->si.pos_out_mask & fs->si.smooth_in_mask, slot = 32 - snx_clz32(used);
    if (per_vertex && (sh->topology == 7 || sh->topology == 8) && ds->dyn.cull == DS_CULL_NONE && !sh->xfb_on &&
        (smooth & ~positions) && !(used >> 31)) {
        if (g_vk.has_barycentric) return shader_varying_per_vertex(SH_VARYING_BARYCENTRIC, slot, positions);
        /* without them a geometry program hands the values over (vk_varying_geometry), which passes on a position
           and generics alone, and needs free generics for its copies and a descriptor set of its stage */
        u32 key = shader_varying_per_vertex(SH_VARYING_GEOMETRY, slot, positions);
        u32 taken = smooth & ~shader_varying_position_mask(key);
        if (g_vk.feat.geometryShader && g_vk_stage_sets >= 5 && !vs->si.writes_layer && !vs->si.writes_point_size &&
            !vs->si.uses_clip_mask && shader_varying_copy(taken, slot, 32, 0) <= 32)
            return key;
    }
    return shader_varying_positions(positions);
}
/* the vertex program vs of ds's draw in the variant that also writes its position to the generic slot, for a
   per-vertex pass: vs's own key, as draw_shaders gave it (no capture: draw_varying), and the slot */
static VkSh* vs_position_copy(const DsState* ds, const VkSh* vs, u32 slot) {
    const DsPrograms* p = &ds->prog;
    u8 query[SH_MAXTEX];
    int queried = 0;
    shader_query_hint_unpack(vs->mask + 14, query);
    for (int i = 0; i < SH_MAXTEX; i++) queried |= query[i] != 0;
    return vk_shader_get_ex(ds, p->code[1], (p->on & 1) ? p->code[0] : 0, ST_VS, vs->mask[0] | (u64)vs->mask[1] << 32,
                            vs->mask[2] | (u64)vs->mask[3] << 32, vs->mask[4], vs->mask[5], vs->mask[6], 0, vs->mask[9],
                            vs->mask[10], vs->mask[12] | (u64)vs->mask[13] << 32, NULL, queried ? query : NULL, 0, 0,
                            vs->mask[24] & 255, vs->mask[25], 1 + slot, 0, 0, 0);
}
/* stream s's address and bytes (to its limit, 0 when the limit is below) */
static u64 stream_start(const DsVertexBuffers* b, u32 s) { return b->addr[s]; }
static u64 stream_len(const DsVertexBuffers* b, u32 s) { return b->size[s]; }
/* the attributes whose offsets start outside their streams */
static u32 attributes_empty(const DsVertexBuffers* b, const DsVertexFormat* vf, u32 inputs) {
    u32 e = 0;
    while (inputs) {
        u32 i = snx_ctz32(inputs);
        inputs &= inputs - 1;
        if (stream_len(b, vf->stream[i]) <= vf->offset[i]) e |= 1u << i;
    }
    return e;
}
static void target_formats(Surf* const* rt, const Surf* zt, u32 n, TargetFormats* tf) {
    *tf = (TargetFormats){.n = n};
    u32 samples = ~0u;
    for (u32 i = 0; i < n; i++)
        if (rt[i]) {
            tf->present |= 1u << i;
            tf->is_int |= (rt[i]->f.is_int ? 1u : 0u) << i;
            tf->color[i] = rt[i]->f.vk;
            samples = samples == ~0u || samples == vk_surf_samples(rt[i]) ? vk_surf_samples(rt[i]) : 0;
        }
    if (zt) {
        tf->depth = zt->f.vk;
        tf->stencil = zt->f.stencil ? 1 : 0;
        tf->depth_samples = vk_surf_samples(zt);
        if (samples == ~0u) samples = tf->depth_samples;
    }
    tf->samples = samples == ~0u ? VK_SAMPLE_COUNT_1_BIT : samples;
}
/* the topology class of a pipeline drawing topo: adjacency and patches are their own, as the geometry program's input
   primitive is one of them */
static u32 topology_class(VkPrimitiveTopology topo) {
    return topo >= VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY ? topo
           : topo == VK_PRIMITIVE_TOPOLOGY_POINT_LIST             ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
           : topo <= VK_PRIMITIVE_TOPOLOGY_LINE_STRIP             ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                                                                  : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}
/* the polygon mode a pipeline takes for rk's: fill where the device has no other (draw_edges draws the others) */
static u32 polygon_mode(const DsRasterKey* rk) {
    return g_vk.feat.fillModeNonSolid ? rk->polygon : VK_POLYGON_MODE_FILL;
}
/* the size codes a vertex program fetches (sm86_translate.c's g_fetch_sizes) */
static int fetch_size_known(u32 size) {
    switch (size) {
        case 0x01:
        case 0x02:
        case 0x03:
        case 0x04:
        case 0x05:
        case 0x0A:
        case 0x0F:
        case 0x12:
        case 0x13:
        case 0x18:
        case 0x1B:
        case 0x1D:
        case 0x30:
        case 0x31: return 1;
    }
    return 0;
}
/* The vertex plan of a vertex program that fetches its own attributes (ShaderInfo.vertex_fetch): a binding for each
   stream with data, whose lookup gives the addresses of the attributes in it (fetch_records), and each attribute's
   format word (SH_ATTR_). It needs no vertex input state, no binding of its own for an offset or a stride the device
   can't fetch, and no restride: the program reads any byte, and also the 32-bit scaled formats that Vulkan doesn't
   have. 0 when the draw is skipped */
static int fetch_plan(const DsVertexFormat* vf, u32 in_mask, VertexPlan* pl) {
    VertexLayout* vi = &pl->vi;
    for (u32 m = in_mask; m; m &= m - 1) {
        const u32 i = snx_ctz32(m);
        const u32 sbuf = vf->stream[i], off = vf->offset[i], size = vf->size[i];
        u32 ty = vf->type[i];
        const int known = fetch_size_known(size) && ty >= 1 && ty <= 7 && !(size == 0x31 && (ty == 3 || ty == 4));
        if ((vf->constant >> i & 1) || !(vf->stream_on >> sbuf & 1) || !known) {
            pl->fetch[i] = SH_ATTR_CONSTANT; /* 0, 0, 0, 1 */
            continue;
        }
        const u32 stride = vf->stride[sbuf], asz = attr_bytes(size);
        if (stride > SH_ATTR_STRIDE_MASK) {
            LOG_LIMIT(1, "vulkan: a vertex stream with stride %u can't be fetched (draw skipped)\n", stride);
            return 0;
        }
        u32 b = 0;
        while (b < vi->nbind && pl->key[b] != sbuf) b++;
        if (b == vi->nbind) {
            /* the divisor whole, in the record's word of its own (the last of the attribute's SH_ATTR_WORDS) */
            const u32 div = (vf->instanced >> sbuf) & 1 ? (vf->divisor[sbuf] ? vf->divisor[sbuf] : 1) : 0;
            pl->key[b] = sbuf; /* from the stream's start: an attribute's offset is its own */
            pl->stride[b] = stride;
            vi->bind[b].divisor = div;
            vi->nbind++;
        }
        /* the stream's limit covers its last vertex's stride: an attribute reaching past the stride reads past it */
        const u32 pad = stride && off + asz > stride ? off + asz - stride : 0;
        if (pad > pl->pad[b]) pl->pad[b] = pad;
        pl->used |= 1u << sbuf;
        vi->attr[vi->nattr].loc = i;
        vi->attr[vi->nattr].binding = b;
        vi->attr[vi->nattr].format = 0;
        vi->attr[vi->nattr++].offset = off;
        /* float 8-bit and packed formats are unorm, as attr_format gives them, and B10G11R11 is a float of any type */
        if (ty == 7 && (attr_component_bytes(size) == 1 || size == 0x30)) ty = 2;
        if (size == 0x31) ty = 7;
        const u32 div = vi->bind[b].divisor;
        pl->fetch[i] = stride | size << SH_ATTR_SIZE_SHIFT | ty << SH_ATTR_TYPE_SHIFT |
                       (size == 0x0A && ty == 2 && (vf->bgra >> i & 1) ? SH_ATTR_BGRA : 0) |
                       (div ? SH_ATTR_INSTANCED : 0);
        pl->divisor[i] = div;
    }
    return 1;
}
/* the pipeline key of the shaders (fs the fragment variant drawn), the state ds and the targets' surfaces rt and zt, all but the feedback loop, and the vertex bindings it
   describes: 0 when the draw is skipped */
/* the vertex plan of vs over ds's vertex format and streams (pl), and what the pipeline key takes of them: fetch,
   vs_fetch, and vi without dynamic vertex input (k's other fields stay). 0 when the draw is skipped */
static int vertex_plan_make(const DsState* ds, const VkSh* vs, int mesh, PipeKey* k, VertexPlan* pl) {
    const DsVertexBuffers* vb = &ds->vbuf;
    const DsVertexFormat* vf = &ds->vfmt;
    *pl = (VertexPlan){0};
    if (k) {
        k->vi = (VertexLayout){0};
        for (u32 w = 0; w < 16; w++) k->vs_fetch[w] = 0;
    }
    /* vertex streams: each used guest stream is a binding, and so is an attribute at an offset past the device's
       limit or reaching past its stream's stride (it is read from its own offset there); one more holds the 0,0,0,1
       of attributes without data (an attribute marked constant, a stream disabled, or a format the device
       can't read) */
    const VkPhysicalDeviceLimits* lim = &g_vk.props.limits;
    u32 maxoff = lim->maxVertexInputAttributeOffset;
    u32 nloc = lim->maxVertexInputAttributes < 32 ? lim->maxVertexInputAttributes : 32;
    u32 maxbind = lim->maxVertexInputBindings < 33 ? lim->maxVertexInputBindings : 33;
    /* a vertex program that fetches its own attributes: the plan's bindings only find the streams (fetch_plan) */
    const int fetch = vs->si.vertex_fetch && !mesh;
    if (k) k->fetch = (u32)fetch;
    if (!fetch && nloc < 32 && (vs->si.in_mask >> nloc)) {
        LOG_LIMIT(1, "vulkan: a vertex shader reads attributes past the %u this GPU has (draw skipped)\n", nloc);
        return 0;
    }
    int cbind = -1, zbind = -1, over = 0;
    u32 align[33] = {0}; /* each binding's largest attribute component */
    VertexLayout* vi = &pl->vi;
    pl->empty = attributes_empty(vb, vf, vs->si.in_mask);
    if (fetch && !fetch_plan(vf, vs->si.in_mask, pl)) return 0;
    /* the fetch constants of a program that declares them take the plan's formats (an SM86 program declares none,
       and reads the record's) */
    if (k && fetch && (vs->si.spec & SH_SPEC_FETCH_DECLARED) && !g_vk.fetch_unnamed)
        vk_pipe_vs_fetch(vs->si.fetch_attrs, pl->fetch, k->vs_fetch);
    const u32 loc_mask = nloc < 32 ? ((1u << nloc) - 1u) : ~0u;
    for (u32 m = !fetch ? (vs->si.in_mask & loc_mask) : 0; m && !over; m &= m - 1) {
        const u32 i = snx_ctz32(m);
        u32 sbuf = vf->stream[i], off = vf->offset[i], size = vf->size[i], ty = vf->type[i];
        VkFormat fmt = attr_format(size, ty, (vf->bgra >> i) & 1);
        int is_int = ty == 3 || ty == 4,
            data = !((vf->constant >> i) & 1) && ((vf->stream_on >> sbuf) & 1) && vertex_format_ok(fmt);
        if (data) { pl->used |= 1u << sbuf; }
        if (data && (pl->empty & (1u << i))) {
            if (zbind < 0) {
                if (vi->nbind == maxbind) {
                    over = 1;
                    continue;
                }
                pl->key[vi->nbind] = ~1u;
                zbind = (int)vi->nbind++;
            }
            vi->attr[vi->nattr].loc = i;
            vi->attr[vi->nattr].binding = (u32)zbind;
            vi->attr[vi->nattr].format = fmt;
            vi->attr[vi->nattr++].offset = 0;
            continue;
        }
        if (!data) {
            if (cbind < 0) {
                if (vi->nbind == maxbind) {
                    over = 1;
                    continue;
                }
                pl->key[vi->nbind] = ~0u;
                cbind = (int)vi->nbind;
                vi->nbind++;
            }
            vi->attr[vi->nattr].loc = i;
            vi->attr[vi->nattr].binding = (u32)cbind;
            vi->attr[vi->nattr].format = is_int ? (ty == 3 ? VK_FORMAT_R32G32B32A32_SINT : VK_FORMAT_R32G32B32A32_UINT)
                                                : VK_FORMAT_R32G32B32A32_SFLOAT;
            vi->attr[vi->nattr].offset = is_int ? 16 : 0;
            vi->nattr++;
            continue;
        }
        u32 stride = vf->stride[sbuf], asz = attr_bytes(size);
        /* an attribute may be wider than its stream's stride (a game may read 8-byte attributes from
           6-byte strides, its world geometry): Maxwell reads the rest from the next vertex, and so does Vulkan,
           which allows it outside the portability subset (vertexAttributeAccessBeyondStride) */
        if (stride > lim->maxVertexInputBindingStride) {
            LOG_LIMIT(1, "vulkan: a vertex stream with stride %u can't be read (draw skipped)\n", stride);
            return 0;
        }
        /* an attribute past the stride, or past the offsets the GPU allows, gets a binding of its own starting at it */
        u32 base = off > maxoff || (stride && off + asz > stride) ? off : 0;
        u32 key = sbuf | base << 5, b = 0;
        while (b < vi->nbind && pl->key[b] != key) b++;
        if (b == vi->nbind) {
            if (b == maxbind) {
                over = 1;
                continue;
            }
            /* the stream's limit covers its last vertex's stride: an attribute reaching past the stride reads past it */
            pl->pad[b] = stride && base + asz > stride ? base + asz - stride : 0;
            pl->stride[b] = stride;
            pl->key[b] = key;
            u32 div = (vf->instanced >> sbuf) & 1 ? (vf->divisor[sbuf] ? vf->divisor[sbuf] : 1) : 0;
            if (div > 1 && !g_vk.has_divisor) div = 1;
            vi->bind[b].divisor = div;
            vi->bind[b].stride = g_vk.has_dynamic_stride ? 0 : stride;
            vi->nbind++;
        }
        vi->attr[vi->nattr].loc = i;
        vi->attr[vi->nattr].binding = b;
        vi->attr[vi->nattr].format = fmt;
        vi->attr[vi->nattr].offset = off - base;
        vi->nattr++;
        if (attr_component_bytes(size) > align[b]) align[b] = attr_component_bytes(size);
    }
    if (over) {
        LOG_LIMIT(1, "vulkan: a draw needs more vertex bindings than the %u this GPU has (draw skipped)\n", maxbind);
        return 0;
    }
    /* Maxwell reads an attribute at any byte, Vulkan only at a multiple of its components' size, which a stride like
       one game's 69 for 4-byte floats breaks every other vertex: RADV's fetches hung the GPU on them. With
       VK_EXT_legacy_vertex_attributes the device reads them at any byte too (components of 8 bytes excepted, which no
       attribute here has) */
    for (u32 b = 0; b < vi->nbind && !g_vk.has_legacy_vertex; b++) {
        u32 st = (u32)pl->stride[b], a = align[b];
        if (!st || a < 2 || !(st % a)) continue;
        pl->guest_stride[b] = st;
        pl->stride[b] = (st + 3) & ~3u; /* a multiple of 2 or 4, and of the words restride writes */
        if (!g_vk.has_dynamic_stride) vi->bind[b].stride = (u32)pl->stride[b];
    }
    if (k && !g_vk.vertex_input_dynamic && !fetch) k->vi = *vi;
    return 1;
}
static int draw_key(const DsState* ds, const DrawShaders* sh, const VkSh* fs, Surf* const* rt, const Surf* zt, u32 n,
                    PipeKey* k, VertexPlan* pl) {
    const DsVertexBuffers* vb = &ds->vbuf;
    const DsVertexFormat* vf = &ds->vfmt;
    const DsBlend* bl = &ds->blend;
    const DsRasterKey* rk = &ds->rkey;
    const DsTargets* tg = &ds->tgt;
    const VkSh* vs = sh->vs;
    u32 topology = sh->topology;
    memset(k, 0, sizeof *k);
    k->heaps = (u32)vk_heaps();
    memset(pl, 0, sizeof *pl);
    k->vs = vs->mod;
    k->fs = fs ? fs->mod : VK_NULL_HANDLE;
    /* with VK_EXT_depth_clip_enable, the clamp and the clip as the console has them apart; without it one switch,
       where clamping turns clipping off: a fragment's depth past the viewport's range is undefined then with the clamp
       off (the specification's Depth Clamping and Range Adjustment), which the console clamps to 0 to 1 */
    int clamp = g_vk.has_depth_clip_enable ? rk->depth_pixel_clamp : rk->depth_clamp;
    k->depth_clamp = g_vk.feat.depthClamp && clamp;
    if (g_vk.has_depth_clip_enable) k->depth_clip = rk->depth_no_clip ? 1 : 2;
    if (!g_vk.feat.depthClamp && clamp) LOG_LIMIT(1, "vulkan: depth clamp requested but unavailable on this device\n");
    k->provoking_last = rk->provoking_last && g_vk.has_provoking_last;
    if (rk->provoking_last && !g_vk.has_provoking_last)
        LOG_LIMIT(1, "vulkan: flat inputs take the first vertex of a primitive, not the last the game asks for\n");
    if (bl->logic_op) {
        if (g_vk.feat.logicOp)
            k->logic_op = bl->logic_op;
        else
            LOG_LIMIT(1, "vulkan: this GPU has no logic operations: targets are blended instead\n");
    }
    k->topo_class = topology_class(topology_vk(topology));
    k->tcs = sh->tcs ? sh->tcs->mod : VK_NULL_HANDLE;
    k->tes = sh->tes ? sh->tes->mod : VK_NULL_HANDLE;
    if (sh->mesh) { /* no input assembly: the mesh program's triangles, and no vertex input (it reads none) */
        k->topo_class = 0;
        /* the compute-task path: the task program is a dispatch before the draw, so the pipeline has no task stage */
        if (sh->task_compute) k->tcs = VK_NULL_HANDLE;
        k->mesh = 1u | (vs->si.mesh.threads % 32 ? 0 : PIPE_MESH_WHOLE(ST_MS)) |
                  (k->tcs && !(sh->tcs->si.mesh.threads % 32) ? PIPE_MESH_WHOLE(ST_TS) : 0) |
                  (sh->task_compute ? PIPE_MESH_TASK_COMPUTE : 0);
    }
    k->gs = sh->gs ? sh->gs->mod : VK_NULL_HANDLE;
    {
        const VkSh* stages[5] = {vs, fs, sh->tcs, sh->tes, sh->gs};
        for (int i = 0; i < 5; i++) {
            if (stages[i] && stages[i]->indexed) k->arrays |= 1u << shader_vk_set(stages[i]->stage);
            if (stages[i] && k->heaps) k->cb_addr[shader_vk_set(stages[i]->stage)] = vk_cb_addr_mask(&stages[i]->si);
        }
    }
    if (sh->tes) { /* the control points of a patch */
        k->patch = rk->patch_vertices ? rk->patch_vertices : 1;
        if (k->patch > g_vk.props.limits.maxTessellationPatchSize)
            k->patch = g_vk.props.limits.maxTessellationPatchSize;
    }
    k->polygon = polygon_mode(rk);

    if (!vertex_plan_make(ds, vs, sh->mesh, k, pl)) return 0;
    /* attachments and blending */
    k->ncolor = n;
    for (u32 i = 0; i < n; i++) {
        if (!rt[i]) continue; /* format UNDEFINED, nothing written */
        k->color[i] = tg->srgb_write ? rt[i]->f.vk : vk_srgb_as(rt[i]->f.vk, 0);
        k->blend[i].mask = bl->mask[i];
        if (bl->en[i] && !rt[i]->f.is_int) {
            k->blend[i].en = 1;
            k->blend[i].cop = bl->cop[i];
            k->blend[i].sc = bl->sc[i];
            k->blend[i].dc = bl->dc[i];
            k->blend[i].aop = bl->aop[i];
            k->blend[i].sa = bl->sa[i];
            k->blend[i].da = bl->da[i];
        }
    }
    if (zt) {
        k->depth = zt->f.vk;
        k->stencil = zt->f.stencil ? zt->f.vk : VK_FORMAT_UNDEFINED;
    }
    /* Color attachments share a count. The coverage key already validated a separate depth/raster count. */
    TargetFormats tf;
    target_formats(rt, zt, n, &tf);
    if (!tf.samples) {
        LOG_LIMIT(1, "vulkan: a draw's targets have different sample counts (skipped)\n");
        return 0;
    }
    k->samples = tf.samples;
    k->sample_off = ~rk->sample_mask & ((1u << k->samples) - 1);
    if (k->samples > 1) {
        k->alpha_to_coverage = rk->alpha_to_coverage && n && rt[0];
        k->alpha_to_one = rk->alpha_to_one && n && rt[0] && g_vk.feat.alphaToOne;
        k->sample_shading = rk->sample_shading && g_vk.feat.sampleRateShading;
        if (rk->sample_shading && !g_vk.feat.sampleRateShading)
            LOG_LIMIT(1,
                      "vulkan: this GPU has no sample shading: a program asked for per sample is shaded per pixel\n");
    }
    if (rk->conservative && g_vk.has_conservative) {
        k->conservative = rk->conservative;
        u8 bit = (u8)(1u << ((rk->conservative - 1) & 3));
        if (rk->conservative > 1 && !(g_vk.conservative_said & bit)) {
            char line[256];
            g_vk.conservative_said |= bit;
            vk_conservative_dilation(rk->conservative, g_vk.conservative_extra, line, sizeof line);
            if (line[0]) LOG("%s\n", line);
        }
    } else if (rk->conservative)
        LOG_LIMIT(1,
                  "vulkan: this GPU has no conservative rasterization: such draws cover only the pixels they center\n");
    return 1;
}

/* A range's highest index is kept until its memory is written (by the GPU or, through the write tracking, the CPU):
   scanning the indices of every draw was a tenth of one game's GPU thread, most of them meshes' that never change.
   The baselines are taken before the bytes are read, as buf_get takes them. One game reads about 1,900 index ranges a
   frame: 256 entries answered 55% of them, and scanning the rest again was a twentieth of a draw's setup. A range
   goes in a set of four by its address, the latest used first: with an entry for each address, two ranges of one
   slot put each other out, and a town scene of another game with 1,500 ranges a frame scanned 133,000 indices a
   frame for the fifth it missed. Four ways missed 3.5% and scanned 16,500. An entry's key is the range's address
   with its index size in the top byte (GPU addresses have 40 bits), its length and its restart index */
typedef struct {
    u64 key, gw;
    u32 n, ws, ri, top;
} TopMemo;
static TopMemo g_top_memo[RC_SLOTS][1024][4];
static u32 top_memo_set(u64 a) { return (u32)((a * 0x9E3779B97F4A7C15ull) >> 54); }
/* A draw's entry above and its indices' range in the buffer cache, fetched when the draw starts: each was a cache miss
   in the middle of its setup, the entry above the most frequent last-level miss in vk_render_draw's own code in one
   game */
static void draw_indices_prefetch(const DsIndex* ix, int indexed, u32 first, u32 count, int step) {
    u32 ifmt = ix->format, isz = ifmt == 0 ? 1 : ifmt == 1 ? 2 : 4;
    u64 a = ix->addr + (u64)first * isz;
    if (indexed != 1 && indexed != 2) return;
    if (!step) {
        __builtin_prefetch(&g_top_memo[t_rc][top_memo_set(a)][0]);
        __builtin_prefetch(&g_top_memo[t_rc][top_memo_set(a)][3]);
    }
    if (buf_prefetch_used() && !slots_in_place(2)) /* index_slot_get reads in place */
        vk_buf_prefetch(a, (u64)count * isz, step);
}
/* The last vertex a draw reads, for its streams' ranges, or ~0 when that isn't known: indices outside contiguous guest
   memory, or under results the GPU hasn't landed. A stream's limit is often the end of a ring the game streams
   vertices through, so its range from the draw's start to the limit was megabytes for a few hundred vertices: one
   game copied 100 to 360 MB a frame that way */
/* the bytes up to which a vertex stream binds whole, with no last vertex (render_draw) */
#define VB_WHOLE (1u << 20)
static u64 draw_last_vertex(const u32* inline_indices, const DsIndex* ix, int indexed, u32 first, u32 count,
                            u32 base_vertex) {
    u64 top = 0;
    if (!indexed) return (u64)first + count - 1;
    if (indexed == 3) { /* inline indices, 32-bit */
        for (u32 j = 0; j < count; j++)
            if (inline_indices[first + j] > top) top = inline_indices[first + j];
    } else {
        u32 ifmt = ix->format, isz = ifmt == 0 ? 1 : ifmt == 1 ? 2 : 4;
        u64 ia = ix->addr, iend = ix->end;
        if (iend < ia || first >= (iend - ia + 1) / isz) {
            g_stats.n.top[VK_TOP_UNKNOWN]++;
            return ~0ull;
        }
        u64 n = (iend - ia + 1) / isz - first, a = ia + (u64)first * isz;
        VkBuffer tb;
        u64 to;
        if (n > count) n = count;
        /* indices the GPU wrote and holds aren't read here either: landing them takes a submit and a wait for the GPU,
           and the draw reads them where their owner holds them (buffer.c buf_get_owned) */
        if (vk_buf_pending(a, n * isz) || vk_uma_pending(a, n * isz) || vk_compute_gpu_src(a, n * isz, &tb, &to) ||
            vk_buf_owned(a, n * isz)) {
            g_stats.n.top[VK_TOP_UNKNOWN]++;
            return ~0ull;
        }
        vk_compute_mem_need(a, n * isz);
        /* the restart index, and all ones where Vulkan restarts instead, mark no vertex: with the restart off its
           index is all ones too */
        u32 ones = isz == 1   ? 0xFFu
                   : isz == 2 ? 0xFFFFu
                              : 0xFFFFFFFFu,
            ri = ix->restart ? ix->restart_index & ones : ones, skip = ones;
        TopMemo* set = g_top_memo[t_rc][top_memo_set(a)];
        u64 key = a | (u64)isz << 56, gw = gpu_mem_generation();
        u32 way = 0, ws = vk_ww_now();
        const u8* p = gmem_ptr(a, n * isz);
        if (!p) {
            g_stats.n.top[VK_TOP_UNKNOWN]++;
            return ~0ull;
        }
        while (way < 3 && !(set[way].key == key && set[way].n == n && set[way].ri == ri)) way++;
        int hit = set[way].key == key && set[way].n == n && set[way].ri == ri &&
                  !gpu_mem_dirty_since(set[way].gw, a, n * isz) && vk_written_since(p, n * isz, set[way].ws) == 0;
        TopMemo e = set[way];
        for (; way > 0; way--) set[way] = set[way - 1]; /* the latest used first, the last way or the stale one out */
        g_stats.n.top[hit ? VK_TOP_KEPT : VK_TOP_SCANNED]++;
        if (hit)
            set[0] = e;
        else {
            g_stats.n.top_indices += n;
            /* a loop for each size, in signed arithmetic where the indices fit it, which SSE2 makes vector maxima of */
            if (isz == 4) {
                u32 m = 0;
                for (u64 j = 0; j < n; j++) {
                    u32 v = snx_ld_le32(p + j * 4);
                    v = v == ri || v == skip ? 0 : v;
                    m = v > m ? v : m;
                }
                top = m;
            } else {
                i32 m = 0, sri = (i32)ri, sskip = (i32)skip;
                if (isz == 1)
                    for (u64 j = 0; j < n; j++) {
                        i32 v = p[j];
                        v = v == sri || v == sskip ? 0 : v;
                        m = v > m ? v : m;
                    }
                else
                    for (u64 j = 0; j < n; j++) {
                        i32 v = snx_ld_le16(p + j * 2);
                        v = v == sri || v == sskip ? 0 : v;
                        m = v > m ? v : m;
                    }
                top = (u32)m;
            }
            set[0] = (TopMemo){.key = key, .gw = gw, .n = (u32)n, .ws = ws, .ri = ri, .top = (u32)top};
        }
        top = set[0].top;
    }
    i64 last = (i64)top + (i32)base_vertex;
    return last < 0 ? 0 : (u64)last;
}

/* Index buffers Vulkan can't read as they are, made on the GPU (texconv's TC_INDEX_* modes) in this frame's output
   ring: quads as triangles, 8-bit indices without VK_KHR_index_type_uint8, and a restart index other than all ones.
   The CPU made them for each draw before, reading guest memory an index at a time, and the restart rewrite read the
   output ring back, which can be device memory behind the BAR. Quads and quad strips of vertex numbers take one
   buffer for every draw of each kind and provoking vertex (QUADS_ flags, quad_indices.h's order), made once for each
   size it grows to, drawn from the draw's first vertex */
enum { QUADS_LAST = 1, QUADS_STRIP = 2 }; /* TC_INDEX_QUADS's const_a */
static struct {
    VkBuffer buf;
    DevMem mem;
    u32 quads; /* how many quads it has the indices of */
} g_quads[RC_SLOTS][4];
/* what the GPU wrote (src: the stage and access) before what reads it next (dst) */
static void index_barrier(VkCommandBuffer cb, VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                          VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access) {
    VkMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                          .srcStageMask = src_stage,
                          .srcAccessMask = src_access,
                          .dstStageMask = dst_stage,
                          .dstAccessMask = dst_access};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &b};
    rec_CmdPipelineBarrier2(cb, &d);
}
/* the len bytes of a vertex stream at gva, its vertices gstride apart, made on the GPU into this frame's output ring
   with them stride apart (a multiple of 4) instead: each vertex's stride bytes, so an attribute reaching past the
   guest's stride still reads the next vertex's first bytes, and 0 past the stream. The stream comes as the guest
   range's buffer (vk_buf_get), a GPU result that hasn't landed read where it is. Its words are bound whole: the range
   asked for starts and ends on them, which never takes in another page. The CPU made the copy before, a vertex at a
   time from a whole read of the stream, each draw */
/* The records of a vertex program that fetches its own attributes (ShaderInfo.vertex_fetch, SH_RECORD_ATTR): each
   attribute's address of its first element in the buffer its stream's lookup found, the bytes from there to the end
   of what the lookup bound (0 for none: the program reads zeros there), and its format word from the plan */
static void fetch_records(const VertexPlan* pl, const VkBuffer* vbuf, const VkDeviceSize* voff,
                          const VkDeviceSize* vsize, u32 rec[32][4], u32 divisor[32]) {
    u64 base[33];
    const VkBuffer mir_buf = vk_mirror_buffer();
    const u64 mir_addr = g_vk_mir_addr;
    for (u32 b = 0; b < pl->vi.nbind; b++)
        base[b] = vbuf[b] && vsize[b] ? (vbuf[b] == mir_buf ? mir_addr : vk_buffer_address(vbuf[b])) + voff[b] : 0;
    for (u32 i = 0; i < 32; i++) {
        rec[i][0] = rec[i][1] = rec[i][2] = 0;
        rec[i][3] = pl->fetch[i];
        divisor[i] = pl->divisor[i];
    }
    for (u32 a = 0; a < pl->vi.nattr; a++) {
        const u32 loc = pl->vi.attr[a].loc, b = pl->vi.attr[a].binding, off = pl->vi.attr[a].offset;
        if (!base[b] || vsize[b] <= off) continue;
        const u64 at = base[b] + off, bytes = vsize[b] - off;
        rec[loc][0] = (u32)at;
        rec[loc][1] = (u32)(at >> 32);
        rec[loc][2] = bytes > 0xFFFFFFFFu ? 0xFFFFFFFFu : (u32)bytes;
    }
}
static int restride(u64 gva, u64 len, u32 gstride, u32 stride, VkBuffer* buf, VkDeviceSize* off, VkDeviceSize* size) {
    u64 nv = (len + gstride - 1) / gstride, lo = gva & ~3ull, hi = (gva + len + 3) & ~3ull;
    g_stats.restrided++;
    VkBuffer src;
    u64 at;
    if (nv > 0xFFFFFFFFu || !vk_buf_get_input(lo, hi - lo, 4, &src, &at)) return 0;
    if (!vk_stage_output(nv * stride, vk_stage_align(), buf, off, NULL)) return 0;
    vk_render_end(); /* dispatches happen outside rendering passes */
    VkCommandBuffer cb = vk_cmd();
    if (!vk_tc_restride(cb, gstride, stride, (u32)nv, src, at + (gva - lo), len, *buf, *off)) return 0;
    index_barrier(cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                  VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT, VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT);
    *size = nv * stride;
    return 1;
}
static int quad_indices(u32 nq, u32 flags, VkBuffer* buf, u64* off) {
    if (nq > g_quads[t_rc][flags].quads) {
        u32 cap = g_quads[t_rc][flags].quads ? g_quads[t_rc][flags].quads : 16384;
        while (cap < nq) cap *= 2;
        VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                  .size = (u64)cap * 24,
                                  .usage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                  .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
        DevMemWant aci = {.at = DM_DEVICE};
        VkBuffer b;
        DevMem m;
        if (!VK_OK(vk_buffer_create(&bci, &aci, &b, &m, NULL))) return 0;
        vk_mem_track(m, VK_OWN_XFB);
        vk_render_end(); /* dispatches happen outside rendering passes */
        VkCommandBuffer cb = vk_cmd();
        /* the input is bound but not read: vertex numbers are their own indices */
        if (!vk_tc_index(cb, TC_INDEX_QUADS, 0, flags, cap, b, 0, 0, b, 0, (u64)cap * 24)) {
            vk_defer_buffer(b, m);
            return 0;
        }
        /* every later draw reads it, in this submission and the ones after (a barrier's second scope) */
        index_barrier(cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT, VK_ACCESS_2_INDEX_READ_BIT);
        if (g_quads[t_rc][flags].buf) /* earlier draws of this frame still read it */
            vk_defer_buffer(g_quads[t_rc][flags].buf, g_quads[t_rc][flags].mem);
        g_quads[t_rc][flags].buf = b;
        g_quads[t_rc][flags].mem = m;
        g_quads[t_rc][flags].quads = cap;
    }
    *buf = g_quads[t_rc][flags].buf;
    *off = 0;
    return 1;
}
/* An indexed draw's count indices drawn as quads (flags QUADS_) made into triangles here, into the staging ring, where
   the CPU has the indices: the draw's inline ones, or the guest's in one run of guest memory with no pending result
   over it and no part the GPU holds (reading those would wait for the GPU). The GPU's conversion is a dispatch, outside
   the rendering pass, so each such draw ended its pass: 235 a frame in one game's scene. Here alone a restart index
   (restart on, ri) ends a quad as the 3D engine does: the GPU's quads stay where they were. The quads made, or -1
   when the CPU hasn't the indices, or they're past QUAD_CPU_BYTES: the GPU makes them then */
#define QUAD_CPU_BYTES 16384
static int quad_cpu_reads(int inline_indices, u64 ia, u32 isz, u32 first, u32 count) {
    u64 len = (u64)count * (inline_indices ? 4 : isz), gva = ia + (u64)first * isz, cpu = 0; /* inline: host words */
    OwnRange held;
    if (!count || len > QUAD_CPU_BYTES) return 0;
    return inline_indices || !(vk_buf_pending(gva, len) || vk_uma_pending(gva, len) || vk_compute_pending(gva, len) ||
                               gmmu_run(gva, len, &cpu) < len || own_lookup(cpu, len, &held, 1));
}
static i64 quad_indices_cpu(const DrawCall* dc, int inline_indices, u64 ia, u32 isz, u32 first, u32 count, u32 flags,
                            int restart, u32 ri, VkBuffer* buf, u64* off) {
    u32 esz = inline_indices ? 4 : isz, nq = snx_quads_of(count, (flags & QUADS_STRIP) != 0);
    u8 in[QUAD_CPU_BYTES];
    if (!nq) return 0;
    if (!quad_cpu_reads(inline_indices, ia, isz, first, count)) return -1;
    if (inline_indices)
        for (u32 j = 0; j < count; j++) snx_st_le32(in + 4 * (size_t)j, dc->inline_indices[first + j]);
    else
        gmem_read_raw(ia + (u64)first * isz, in, (u64)count * esz);
    u8* out = vk_stage((u64)nq * 24, vk_stage_align(), buf, off);
    if (!out) return -1;
    return snx_quad_indices(in, esz, count, (flags & QUADS_STRIP) != 0, flags & QUADS_LAST, restart, ri, out);
}
/* Whether a draw goes as a list of lines or points made of its primitives (polygon_edges.h, edge_indices) instead of
   as Vulkan draws its topology: a line loop, which Vulkan has none of; polygons in the polygon mode Line or Point
   where the device has no mode but fill (fillModeNonSolid); and on every device quads, quad strips and polygons drawn
   as lines, whose outline the device's mode would cross with the diagonals of the triangles they become. Lines and
   points take no face culling and no depth bias: where the device has the mode, a draw that asks for either keeps
   it, diagonals and all, and elsewhere the log says the list takes neither. Only where the vertex program's
   primitives are the ones drawn (no stage after it, no mesh program; a geometry program takes a loop's sides as the
   lines they are), none are captured (transform feedback takes the primitives as they were) and the draw is direct
   (the CPU makes the list: an indirect draw's count is the GPU's); the others are drawn as before, and logged */
static int draw_edges(const DsState* ds, const DrawCall* dc, const DrawShaders* sh) {
    u32 t = sh->topology, mode = ds->rkey.polygon;
    int after = sh->tcs || sh->tes || sh->gs || sh->mesh, native = g_vk.feat.fillModeNonSolid != 0;
    int outline = !after && t >= 7 && t <= 9 && mode == DS_POLYGON_LINE;
    if (t != 2 && (mode == DS_POLYGON_FILL || (native && !outline) || (!after && (t < 4 || t > 9))))
        return 0; /* filled, or drawn by the device's mode, or points and lines, which take no polygon mode */
    const char *name = mode == DS_POLYGON_LINE ? "Line" : "Point", *as = mode == DS_POLYGON_LINE ? "lines" : "points";
    const char* what = t == 7 ? "quads" : t == 8 ? "a quad strip" : "a polygon";
    if (t == 2) { /* a geometry program takes its sides as the lines they are */
        if (!sh->xfb_on && !dc->indirect) return 1;
        LOG_LIMIT(1, "vulkan: a line loop %s is drawn open, without the side from its last vertex to its first\n",
                  sh->xfb_on ? "captured by transform feedback" : "of an indirect draw");
        return 0;
    }
    if (after) {
        LOG_LIMIT(1,
                  "vulkan: the device has no polygon mode %s (fillModeNonSolid): the polygons of a draw with "
                  "tessellation, geometry or a mesh program are drawn filled\n",
                  name);
        return 0;
    }
    if (sh->xfb_on || dc->indirect) {
        const char* why = sh->xfb_on ? "and captured by transform feedback" : "by an indirect draw";
        if (native)
            LOG_LIMIT(1, "vulkan: %s drawn as lines %s show the diagonals of the triangles they are drawn as\n", what,
                      why);
        else
            LOG_LIMIT(1,
                      "vulkan: the device has no polygon mode %s (fillModeNonSolid): polygons drawn as %s %s are drawn "
                      "filled\n",
                      name, as, why);
        return 0;
    }
    int culled = ds->dyn.cull != DS_CULL_NONE, biased = ds->dyn.bias_on >> (mode == DS_POLYGON_POINT ? 0 : 1) & 1;
    const char* taken = culled && biased ? "face culling and no depth bias" : culled ? "face culling" : "depth bias";
    if ((culled || biased) && native) {
        LOG_LIMIT(1,
                  "vulkan: %s drawn as lines with %s show the diagonals of the triangles they are drawn as: a list of "
                  "their sides would take no %s\n",
                  what,
                  culled && biased ? "face culling and a depth bias"
                  : culled         ? "face culling"
                                   : "a depth bias",
                  taken);
        return 0;
    }
    if (culled || biased)
        LOG_LIMIT(1,
                  "vulkan: the device has no polygon mode %s (fillModeNonSolid): polygons drawn as %s go as a list of "
                  "%s, which takes no %s\n",
                  name, as, as, taken);
    return 1;
}
/* what a draw of topology that draw_edges would draw as a list is drawn as when edge_indices can't make the list */
static const char* edges_instead(u32 topology) {
    return topology == 2 ? "open" : g_vk.feat.fillModeNonSolid ? "with the diagonals of its triangles" : "filled";
}
/* The list draw_edges draws a direct draw's count indices from first as (polygon_edges.h), made here into the staging
   ring and drawn indexed: from the guest's indices (isz bytes each), the draw's inline ones, or its vertex numbers
   counted from its first (the draw's vertex offset then). 1 with *n indices at *buf and *off; 0 when the CPU hasn't
   the guest's indices without waiting for the GPU (a result of its own over them), or they're more than EDGE_VERTICES:
   the draw is drawn as before then (edges_instead), logged; -1 when staging fails */
#define EDGE_VERTICES (1u << 20)
static int edge_indices(const DsState* ds, const DrawCall* dc, int indexed, u32 isz, u32 first, u32 count, u32 topology,
                        int points, VkBuffer* buf, u64* off, u32* n) {
    SnxEdgeIndices in = {0};
    const char* as = points ? "points" : "lines";
    if (count > EDGE_VERTICES) {
        LOG_LIMIT(1, "vulkan: a draw of %u vertices is past the %u the CPU makes into %s: drawn %s\n", count,
                  EDGE_VERTICES, as, edges_instead(topology));
        return 0;
    }
    if (indexed == 3)
        in.words = dc->inline_indices + first;
    else if (indexed) {
        u64 a = ds->index.addr + (u64)first * isz, len = (u64)count * isz, at;
        VkBuffer held;
        /* as draw_last_vertex reads them: landing what the GPU holds there takes a submit and a wait */
        if (vk_buf_pending(a, len) || vk_uma_pending(a, len) || vk_compute_gpu_src(a, len, &held, &at) ||
            vk_buf_owned(a, len)) {
            LOG_LIMIT(1, "vulkan: a draw whose indices the GPU wrote isn't made into %s on the CPU: drawn %s\n", as,
                      edges_instead(topology));
            return 0;
        }
        vk_compute_mem_need(a, len);
        in.bytes = gmem_ptr(a, len);
        in.size = isz;
        if (!in.bytes) {
            LOG_LIMIT(1,
                      "vulkan: a draw's %u indices at %llx aren't in one run of memory, which the CPU makes into %s: "
                      "drawn %s\n",
                      count, (unsigned long long)a, as, edges_instead(topology));
            return 0;
        }
    }
    u32 ones = isz == 1 ? 0xFFu : isz == 2 ? 0xFFFFu : 0xFFFFFFFFu;
    int restart = indexed && ds->index.restart;
    u32 ri = ds->index.restart_index & ones;
    *n = snx_polygon_edges(topology, &in, count, restart, ri, points, NULL);
    u8* out = vk_stage((u64)(*n ? *n : 1) * 4, vk_stage_align(), buf, off);
    if (!out) return -1;
    snx_polygon_edges(topology, &in, count, restart, ri, points, out);
    return 1;
}
/* n elements of mode (with remap and the restart index restart, as texconv_modes.glsl says) made from count indices of
   isz bytes from index first, the guest's at ia or the draw's inline ones, into out_bytes of the output ring: *buf
   and *off, which the draw binds */
static int index_convert(const DrawCall* dc, int inline_indices, u64 ia, u32 isz, u32 first, u32 count, u32 mode,
                         u32 remap, u32 restart, u32 n, u64 out_bytes, VkBuffer* buf, u64* off) {
    u64 in_bytes = (u64)count * isz, align = vk_stage_align();
    VkBuffer src;
    u64 at;
    if (inline_indices) { /* host words the pushbuffer gave, in the CPU's hands already: copied whole */
        u8* p = vk_stage(in_bytes, align, &src, &at);
        if (!p) return 0;
        memcpy(p, dc->inline_indices + first, (size_t)in_bytes);
        snx_le32_array(p, count); /* read by the device little-endian */
    } else if (!vk_buf_get_input(ia + (u64)first * isz, in_bytes, isz, &src, &at))
        return 0;
    vk_render_end(); /* copies and dispatches happen outside rendering passes */
    VkCommandBuffer cb = vk_cmd();
    if ((at | in_bytes) & 3) { /* the shader reads whole words: a copy of them that starts at one, rounded up */
        VkBuffer word_buf;
        u64 word_at;
        if (!vk_stage_output((in_bytes + 3) & ~3ull, align, &word_buf, &word_at, NULL)) return 0;
        VkBufferCopy c = {at, word_at, in_bytes};
        rec_CmdCopyBuffer(cb, src, word_buf, 1, &c);
        index_barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        src = word_buf;
        at = word_at;
    }
    if (!vk_stage_output(out_bytes, align, buf, off, NULL)) return 0;
    if (!vk_tc_index(cb, mode, remap, restart, n, src, at, in_bytes, *buf, *off, out_bytes)) return 0;
    index_barrier(cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                  VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT, VK_ACCESS_2_INDEX_READ_BIT);
    return 1;
}

/* An indirect mesh draw's record (DrawMeshTasksIndirect), its two words {count, first} as NV_mesh_shader's
   DrawMeshTasksIndirectCommandNV has them, which the driver hands the GPU as they are: guest memory the GPU reads
   (vk_buf_get), often a compute program's result. Vulkan's record is {x, y, z} and has no first group, so the words are
   copied on the GPU into one of this frame's staging, {count, 1, 1} at *off of *buf and first a uniform buffer's
   alignment after it, which the task program or the mesh program without one adds to its workgroup ID
   (SH_PUSH_GPU_MESH_FIRST, g_mesh_first that stage_set binds at SNX_VKB_RS). The copy ends the rendering pass, as an
   index conversion does. 0 when the record can't be had */
static int mesh_indirect(const DrawCall* dc, VkBuffer* buf, u64* off) {
    VkBuffer src;
    u64 at, align = g_vk.props.limits.minUniformBufferOffsetAlignment;
    if (align < 16) align = 16;
    if ((dc->indirect & 3) || !vk_buf_get_at(dc->indirect, 8, 4, &src, &at)) return 0;
    u8* p = vk_stage(2 * align, align, buf, off);
    if (!p) return 0;
    static const u32 record[4] = {0, 1, 1, 0};
    memset(p, 0, (size_t)(2 * align));
    memcpy(p, record, sizeof record);
    snx_le32_array(p, 4); /* the device reads them little-endian */
    vk_render_end(); /* copies happen outside rendering passes */
    VkCommandBuffer cb = vk_cmd();
    /* the program or copy that wrote the record before the copy reads it, and the draw after it */
    index_barrier(cb,
                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT |
                      VK_PIPELINE_STAGE_2_COPY_BIT,
                  VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
                  VK_ACCESS_2_TRANSFER_READ_BIT);
    VkBufferCopy c[2] = {{at, *off, 4}, {at + 4, *off + align, 4}};
    rec_CmdCopyBuffer(cb, src, *buf, 2, c);
    index_barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                  VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT |
                      (g_vk.has_task ? VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT : 0),
                  VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_UNIFORM_READ_BIT);
    g_mesh_first = *buf;
    g_mesh_first_off = *off + align;
    return 1;
}
/* An indirect draw's arguments, and its count: guest memory as buffers the GPU reads (vk_buf_get), which hold a
   compute program's or an earlier draw's results where they are. 0 when they can't be had or drawn here */
static int indirect_args(const DrawCall* dc, int indexed, VkBuffer* abuf, u64* aoff, VkBuffer* cbuf, u64* coff) {
    if (dc->xfb_control) return !indexed && vk_xfb_indirect(dc->xfb_control, abuf, aoff);
    u32 rec = indexed ? 20 : 16, n = dc->draw_count ? dc->draw_count : 1, stride = dc->stride ? dc->stride : rec;
    if ((dc->indirect & 3) || (dc->indirect_count & 3) || (n > 1 && (stride < rec || (stride & 3)))) {
        LOG_LIMIT(1, "vulkan: an indirect draw at %llx with stride %u isn't drawn\n", (unsigned long long)dc->indirect,
                  stride);
        return 0;
    }
    if (dc->indirect_count && !g_vk.has_draw_indirect_count) {
        LOG_LIMIT(1, "vulkan: an indirect draw with a count needs drawIndirectCount, which this GPU lacks\n");
        return 0;
    }
    if (!vk_buf_get_at(dc->indirect, (u64)(n - 1) * stride + rec, 4, abuf, aoff)) return 0;
    return !dc->indirect_count || vk_buf_get_at(dc->indirect_count, 4, 4, cbuf, coff);
}
/* an indirect draw's index buffer: from its address on, as far as its guest memory runs (DsIndex.end), in the
   type Vulkan reads. 0 when the GPU would need its indices made into others first */
static int indirect_indices(const DsIndex* ix, int restart, VkBuffer* buf, u64* off, VkIndexType* type) {
    u32 isz = ix->format == 0 ? 1 : ix->format == 1 ? 2 : 4, ones = isz == 1 ? 0xFFu : isz == 2 ? 0xFFFFu : ~0u;
    u64 len = ix->end >= ix->addr ? ix->end - ix->addr + 1 : 0;
    if ((isz == 1 && !g_vk.has_index8) || (ix->restart && restart && (ix->restart_index & ones) != ones) ||
        (isz == 1 && ix->restart && !restart) || len < isz || (ix->addr & (isz - 1)))
        return 0;
    *type = isz == 1 ? VK_INDEX_TYPE_UINT8_KHR : isz == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    if (len > (4u << 20)) len = 4u << 20; /* a window holds it, and the binding reads on to the window's end */
    return vk_buf_get_window_input(ix->addr, len, isz, buf, off);
}
/* An indirect draw's indices that Vulkan can't read as they are (8-bit ones without VK_KHR_index_type_uint8, or with
   a restart index that isn't all ones), made on the GPU as a direct draw's are (index_convert). Every index of the
   buffer is made, from its address to its end: the records' first index and count are the GPU's, and they stay as
   they are, counting from the same first index. 0 when they can't be made */
static int indirect_indices_made(const DrawCall* dc, const DsIndex* ix, int restart, VkBuffer* buf, u64* off,
                                 VkIndexType* type) {
    u32 isz = ix->format == 0 ? 1 : ix->format == 1 ? 2 : 4, ones = isz == 1 ? 0xFFu : isz == 2 ? 0xFFFFu : ~0u;
    u32 ri = ix->restart_index & ones;
    u64 len = ix->end >= ix->addr ? ix->end - ix->addr + 1 : 0, n = len / isz;
    if (!n || (ix->addr & (isz - 1))) return 0;
    /* what texconv's 32-bit counts and offsets reach: an output of 4 GiB */
    if (n > (isz == 4 ? 0x3FFFFFFFu : 0x7FFFFFFFu)) {
        LOG_LIMIT(1,
                  "vulkan: an indirect draw's index buffer of %llu indices of %u bytes is past the %u made into "
                  "others\n",
                  (unsigned long long)n, isz, isz == 4 ? 0x3FFFFFFFu : 0x7FFFFFFFu);
        return 0;
    }
    int made;
    u32 words = isz == 4 ? (u32)n : (u32)((n + 1) / 2);
    if (isz == 1) { /* widened to 16 bits, the restart index (when on, whatever the topology) becoming 0xFFFF */
        *type = VK_INDEX_TYPE_UINT16;
        made = index_convert(dc, 0, ix->addr, 1, 0, (u32)n, TC_INDEX_WIDEN8, ix->restart != 0, ri, words,
                             (u64)words * 4, buf, off);
    } else {
        if (!(ix->restart && restart && ri != ones)) return 0;
        *type = isz == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
        made = index_convert(dc, 0, ix->addr, isz, 0, (u32)n, isz == 2 ? TC_INDEX_RESTART16 : TC_INDEX_RESTART32, 0, ri,
                             words, (u64)words * 4, buf, off);
    }
    if (!made)
        LOG_LIMIT(1,
                  "vulkan: an indirect draw's index buffer of %llu indices of %u bytes couldn't be made into "
                  "others (%llu bytes)\n",
                  (unsigned long long)n, isz, (unsigned long long)words * 4);
    return made;
}
/* An indirect draw of quads: its records made the indexed records of their triangles on the GPU (vk_indirect_quads),
   since the counts that say how many are there; as many records as the draw may take (a count buffer cuts them at
   the draw, as before), 20 bytes apart then. Quads of vertices draw through the quad indices of vertex numbers
   (quad_indices), as many as the draw's streams hold vertices for (vertices; 0 when no stream tells), and quads of
   indices have theirs made from the whole index buffer, for a record that starts at any index. Past
   INDIRECT_QUAD_VERTICES vertices or indices, where a direct draw is cut too, the log says what is drawn. A restart
   index ends no quad here, as in a direct draw whose indices the CPU can't read. 0 when they can't be made */
#define INDIRECT_QUAD_VERTICES (1u << 24)
#define INDIRECT_QUAD_UNTOLD   (1u << 20) /* the vertices drawn of a record whose draw has no stream to tell */
static int indirect_quads(const DrawCall* dc, const DsState* ds, int indexed, u64 vertices, VkBuffer* abuf, u64* aoff,
                          VkBuffer* ibuf, u64* ioff) {
    const DsIndex* ix = &ds->index;
    const u32 flags = ds->rkey.provoking_last ? QUADS_LAST : 0, isz = ix->format == 0 ? 1 : ix->format == 1 ? 2 : 4;
    const u32 record = indexed ? 20 : 16, records = dc->xfb_control || !dc->draw_count ? 1 : dc->draw_count;
    const u32 stride = dc->xfb_control || !dc->stride ? record : dc->stride;
    VkBuffer source = VK_NULL_HANDLE;
    u64 source_at = 0, made_at, limit;
    if (indexed) {
        u64 len = ix->end >= ix->addr ? ix->end - ix->addr + 1 : 0;
        limit = len / isz;
        if (limit > INDIRECT_QUAD_VERTICES) {
            LOG_LIMIT(1, "vulkan: an indirect draw of quads reads the first %u of its index buffer's %llu indices\n",
                      INDIRECT_QUAD_VERTICES, (unsigned long long)limit);
            limit = INDIRECT_QUAD_VERTICES;
        }
        if (!limit || (ix->addr & (isz - 1)) || !vk_buf_get_input(ix->addr, limit * isz, isz, &source, &source_at))
            return 0;
        if ((source_at | (limit * isz)) &
            3) { /* the program reads whole words: a copy that starts at one, rounded up */
            VkBuffer words;
            u64 words_at;
            if (!vk_stage_output((limit * isz + 3) & ~3ull, vk_stage_align(), &words, &words_at, NULL)) return 0;
            vk_render_end(); /* copies happen outside rendering passes */
            VkCommandBuffer cb = vk_cmd();
            VkBufferCopy c = {source_at, words_at, limit * isz};
            rec_CmdCopyBuffer(cb, source, words, 1, &c);
            index_barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
            source = words;
            source_at = words_at;
        }
    } else {
        if (!vertices) {
            LOG_LIMIT(1,
                      "vulkan: an indirect draw of quads with no vertex stream draws %u vertices of a record at "
                      "most\n",
                      INDIRECT_QUAD_UNTOLD);
            vertices = INDIRECT_QUAD_UNTOLD;
        } else if (vertices > INDIRECT_QUAD_VERTICES) {
            LOG_LIMIT(1, "vulkan: an indirect draw of quads draws %u of the %llu vertices its streams hold at most\n",
                      INDIRECT_QUAD_VERTICES, (unsigned long long)vertices);
            vertices = INDIRECT_QUAD_VERTICES;
        }
        limit = vertices / 4 ? vertices / 4 : 1;
        if (!quad_indices((u32)limit, flags, ibuf, ioff)) return 0;
    }
    if (!vk_indirect_quads(*abuf, *aoff, stride, records, indexed ? isz : 0, source, source_at, (u32)limit,
                           flags & QUADS_LAST, abuf, aoff, &made_at)) {
        LOG_LIMIT(1, "vulkan: an indirect draw of quads of %u records and %llu %s couldn't be made into triangles\n",
                  records, (unsigned long long)limit, indexed ? "indices" : "quads");
        return 0;
    }
    if (indexed) {
        *ibuf = *abuf;
        *ioff = made_at;
    }
    return 1;
}
/* the draws: Vulkan's draw count past one needs multiDrawIndirect, else one call each */
static void draw_indirect(VkCommandBuffer cb, int indexed, VkBuffer abuf, u64 aoff, VkBuffer cbuf, u64 coff, u32 n,
                          u32 stride) {
    n = n ? n : 1;
    if (cbuf || n == 1 || g_vk.feat.multiDrawIndirect)
        rec_CmdDrawIndirect(cb, indexed, abuf, aoff, cbuf, coff, n, stride);
    else
        for (u32 i = 0; i < n; i++)
            rec_CmdDrawIndirect(cb, indexed, abuf, aoff + (u64)i * stride, VK_NULL_HANDLE, 0, 1, 0);
}
static const char* render_draw(const DsState* ds, const DrawCall* dc, DrawOwner* o, const DrawTexture* texture,
                               u64* pipe_hash);
static int capture_draw(const DsState* ds, const DrawCall* dc, DrawOwner* owner, Surf* target, u64 blend,
                         int coverage, const VkCoverage* mixed, VkCapture* prepared);
static int capture_supported(const DrawShaders* shaders, const DsState* ds, const DrawCall* dc, u32 colors) {
    if (!colors || colors > 7) return 0;
    u32 outputs = (1u << (colors * 4)) - 1;
    if (dc->indirect || dc->xfb_control || !dc->instances ||
        (u64)dc->base_instance + dc->instances - 1 > UINT32_MAX ||
        (u64)dc->first + dc->count > (u64)UINT32_MAX + 1 ||
        (dc->topology != 0 && dc->topology != 1 && dc->topology != 4) ||
        (dc->indexed && ds->index.restart) || shaders->tcs || shaders->tes || shaders->gs ||
        !shaders->fs0 || !shaders->vs->si.primitive_split_safe ||
        (shaders->fs0->si.sph[18] & ~outputs)) return 0;
    u32 vertices = dc->topology == 0 ? 1 : dc->topology == 1 ? 2 : 3;
    /* A complete non-indexed list presents each vertex once per instance. Shared indices can repeat vertex
       shader stores when split into primitives, and incomplete primitives need not invoke their vertices. */
    int unique_vertices = !dc->indexed && !(dc->count % vertices);
    if (!unique_vertices && (shaders->xfb_on || shaders->vs->si.gbuf_wmask || shaders->vs->si.nimg)) return 0;
    u64 primitives = (u64)dc->instances * (dc->count / vertices);
    if (primitives > VK_CAPTURE_PRIMITIVES_MAX) {
        g_vk_capture_capped++;
        LOG_LIMIT(4,
                  "vulkan: a draw of %llu primitives (%u per instance, %u instance%s) needs the ordered capture path, "
                  "which takes %u at most: draw skipped\n",
                  (unsigned long long)primitives, dc->count / vertices, dc->instances, dc->instances == 1 ? "" : "s",
                  VK_CAPTURE_PRIMITIVES_MAX);
        return 0;
    }
    return 1;
}
static int late_depth_supported(const DsState* ds, const DrawCall* dc, const DrawOwner* owner,
                                 const DrawShaders* shaders, const VkSh* last, const Surf* color, const Surf* depth) {
    if (!depth || !color || !shaders->fs0 || ds->prog.early_z || owner->pred ||
        vk_query_enabled(ds->owner) || !g_vk.has_depth_range_unrestricted || !g_vk_preserve_infnan ||
        !g_vk.has_fragment_interlock || !vk_capture_tiles_supported() ||
        color->layers != 1 || depth->layers != 1 || color->depth3d > 1 || depth->depth3d > 1 ||
        color->volume || depth->volume || color->msaa || depth->msaa || dc->raster_samples ||
        ds->rkey.depth_clamp || ds->rkey.conservative || ds->dyn.bias_on ||
        last->si.writes_layer || last->si.writes_viewport || (shaders->fs0->si.sph[19] & 2u) ||
        (ds->tgt.depth.format != 0x0a && ds->tgt.depth.format != 0x19) ||
        (depth->f.vk != VK_FORMAT_D32_SFLOAT && depth->f.vk != VK_FORMAT_D32_SFLOAT_S8_UINT)) return 0;
    /* Other stages and indexed tables do not retain all resolved sampled views for the alias proof below. */
    const VkSh* earlier[] = {shaders->vs, shaders->tcs, shaders->tes, shaders->gs};
    for (u32 i = 0; i < 4; i++) if (earlier[i] && earlier[i]->si.ntex) return 0;
    const VkSh* stages[] = {shaders->vs, shaders->tcs, shaders->tes, shaders->gs, shaders->fs0};
    for (u32 stage = 0; stage < 5; stage++)
        for (int i = 0; stages[stage] && i < stages[stage]->si.nimg; i++)
            if (stages[stage]->si.img[i].type == 1) return 0; /* texel-buffer ranges are not retained here */
    for (int i = 0; i < shaders->fs0->si.ntex; i++)
        if (shaders->fs0->si.tex[i].flags & SNX_TEX_INDEXED) return 0;
    VkViewport viewport = vk_viewport_from(&ds->dyn, &ds->vp, 0);
    return viewport.minDepth == 0 && viewport.maxDepth == 1;
}

/* a draw as a profiler zone, around its many ways out */
/* Feedback draws without fragment shader interlock. A draw that samples a color target T at its own pixel and writes T
   gets on the console the value of T from before the draw: its texture cache keeps it until a texture barrier. In
   place (feedback_order), a later primitive of the draw can read what an earlier one of the same draw wrote, and no
   barrier orders primitives inside one draw: one game's cobblestones had moving black and green specks from this.

   So the draw is drawn two times in the same pass. The save draw has the same vertex stages and geometry, with the
   depth, stencil and depth bounds tests off, so it covers each fragment that the guest's draw can have. Its fragment
   program (vk_predraw_fragment) fetches T at the own pixel in place and writes it to S (vk_rt_save), an extra color
   attachment of T's format. It writes nothing else, so all its fragments read T from before the draw. A by-region
   barrier follows (feedback_order, strict for S), then the guest's draw, whose texture of T is S (predraw_sample).
   The guest's draw does not read T, so the order of its primitives does not matter. Another barrier orders the reads
   of S before the next save draw writes S. This needs dynamicRenderingLocalRead for the barriers inside the pass, and
   neither interlock nor rasterization order attachment access. In a samples-passed query, the save draw ends the
   query's open segment (vk_query_pass_end), so its samples are not counted: each such draw takes one more segment of
   query.c's ring */
static int predraw_enabled(void) { return g_vk.feedback_mode == VK_FEEDBACK_PREDRAW; }
/* the slots of the pass that hold a target of the draw in two or its save: in the feedback-loop layout from the
   save draw on, so the guest's draw keeps the pass */
static u32 predraw_pass_slots(Surf* const* rt, u32 n) {
    u32 slots = 0;
    for (u32 i = 0; g_predraw[t_rc].phase && i < n; i++)
        for (u32 k = 0; k < g_predraw[t_rc].n; k++)
            if (rt[i] && (rt[i] == g_predraw[t_rc].target[k] || rt[i]->predraw)) slots |= 1u << i;
    return slots;
}
/* 1 when the draw writes a slot that holds a target it samples in place */
static int predraw_writes_sampled(const DsState* ds, const VkSh* fs, Surf* const* rt, u32 n) {
    for (u32 i = 0; i < n; i++)
        for (u32 k = 0; k < g_predraw[t_rc].n; k++)
            if (rt[i] == g_predraw[t_rc].target[k] && (ds->blend.mask[i] & (fs->si.sph[18] >> (i * 4) & 15))) return 1;
    return 0;
}
/* 1 when the stages before the fragment's store nothing, which a draw done two times would store two times */
static int predraw_pre_raster_pure(const VkSh* const stages[4]) {
    for (u32 i = 0; i < 4; i++)
        if (stages[i] && (stages[i]->si.nimg || stages[i]->si.gbuf_wmask)) return 0;
    return 1;
}
/* 1 when the save draw can keep the guest draw's depth test, read-only: each fragment that passes in the guest's draw
   then also passes against the depth from before the draw. That holds when the draw leaves depth as it was, and when
   its writes only make a less or greater test stricter. Not when the fragment program writes its own depth */
static int predraw_keeps_depth(const DsState* ds, const VkSh* fs) {
    if (!ds->dyn.depth_test || (fs->si.sph[19] & 2u)) return 0;
    VkCompareOp op = (VkCompareOp)ds->dyn.depth_cmp;
    return !ds->dyn.depth_write || op == VK_COMPARE_OP_LESS || op == VK_COMPARE_OP_LESS_OR_EQUAL ||
           op == VK_COMPARE_OP_GREATER || op == VK_COMPARE_OP_GREATER_OR_EQUAL || op == VK_COMPARE_OP_ALWAYS;
}
/* the save draw, then the guest's draw, with fs the guest's fragment program. free: the color slots the guest binds no
   target to, where the save attachments go (a guest may bind 8 slots and leave some without a format). NULL when
   done, else why the save draw wasn't drawn: the caller draws in place */
static const char* predraw_run(const DsState* ds, const DrawCall* dc, DrawOwner* o, u32 free, const VkSh* fs) {
    u32 m = g_predraw[t_rc].n, ints = 0, sints = 0, room = g_vk.props.limits.maxColorAttachments;
    if (room > DS_TARGETS_MAX) room = DS_TARGETS_MAX;
    u8 slots[DS_TARGETS_MAX];
    u32 c = 0;
    for (u32 j = 0; j < room; j++)
        if (free >> j & 1) slots[c++] = (u8)j;
    if (c < m) {
        static u8 said[DS_TARGETS_MAX + 1][DS_TARGETS_MAX + 1];
        if (!said[c][m]++)
            LOG("vulkan: a feedback draw samples %u of its targets in place, and its pass has %u color slots without "
                "a target (of %u): it is drawn in place\n", m, c, room);
        return "has no color slot left";
    }
    /* two sets where they fit: one by-region barrier for each feedback draw, not two. The save attachments of a set
       take its slots from the lowest up, in the order of the save program's outputs */
    g_predraw[t_rc].sets = c >= 2 * m ? 2 : 1;
    for (u32 s = 0; s < g_predraw[t_rc].sets; s++)
        for (u32 k = 0; k < m; k++) {
            g_predraw[t_rc].save[s][k] = vk_rt_save(g_predraw[t_rc].target[k], s);
            if (!g_predraw[t_rc].save[s][k]) return "samples a target that has no save attachment (layered, multisampled)";
            g_predraw[t_rc].slot[s][k] = slots[s * m + k];
        }
    for (u32 k = 0; k < m; k++) {
        if (g_predraw[t_rc].target[k]->f.is_int) ints |= 1u << k;
        if (g_predraw[t_rc].target[k]->f.sint) sints |= 1u << k;
    }
    u32 parity = g_predraw[t_rc].sets == 2 ? g_predraw[t_rc].parity ^ 1 : 0;
    g_predraw[t_rc].wmask = 0;
    for (u32 k = 0; k < m; k++) g_predraw[t_rc].wmask |= 1u << g_predraw[t_rc].slot[parity][k];
    g_predraw[t_rc].fs = vk_predraw_fragment(m, g_predraw[t_rc].wmask, ints, sints);
    if (!g_predraw[t_rc].fs || g_predraw[t_rc].fs->failed) return "has no save draw program (not translated)";
    g_predraw[t_rc].parity = parity;
    static DsState pre; /* under the renderer's lock, as each draw is */
    pre = *ds;
    /* the tests stay where they pass a superset of the guest draw's fragments: fewer fragments to save */
    int stencil_kept = !(ds->dyn.face[0].wmask & 0xFF) && !(ds->dyn.face[1].wmask & 0xFF) && !(fs->si.sph[19] & 2u);
    if (!predraw_keeps_depth(ds, fs)) pre.dyn.depth_test = 0;
    if (!stencil_kept) pre.dyn.stencil_test = 0;
    pre.dyn.depth_write = pre.dyn.alpha_test = 0;
    pre.rkey.alpha_to_coverage = pre.rkey.alpha_to_one = 0;
    pre.blend.logic_op = 0;
    memset(pre.blend.en, 0, sizeof pre.blend.en);
    DrawCall call = *dc;
    call.state_flags &= ~DS_DRAW_DEPTH_BOUNDS;
    u64 drawn = drawn_mine();
    g_predraw[t_rc].phase = 1;
    render_draw(&pre, &call, o, NULL, NULL);
    int saved = drawn_mine() != drawn;
    if (saved) {
        drawn_set_mine(drawn); /* the guest's draw is counted, not the save draw */
        g_predraw[t_rc].phase = 2;
        render_draw(ds, dc, o, NULL, NULL);
        if (drawn_mine() != drawn) g_vk_predraws++;
    }
    g_predraw[t_rc].phase = 0;
    g_predraw[t_rc].n = g_predraw[t_rc].in_place = 0;
    draw_forget(); /* the next draw keeps nothing of these two */
    return saved ? NULL : "had its save draw skipped (the log says why above)";
}
/* in a draw's setup, from its start (retry) to its check of the submission number (setup_frame), where it starts again
   when that changed: an upload's wait for the GPU there may let go of vk_lock (vk_submit_upload_wait). 0 past it, and
   once a draw inside a draw (a save draw, a captured primitive) ended, for the rest of the outer one's setup */
static int g_setup_restarts;
int vk_render_setup_restarts(void) { return g_setup_restarts; }

/* ------------------------------------------------------------ the kept resolve's stamps */
/* What a draw's resolve depends on outside its own state: each memo it takes asks these, and a kept resolve holds for
   the next draw only while none of them moved since it ended (kr_holds). All u64: compared as bytes */
typedef struct {
    u64 gw, adds, cs_adds, gfx_adds, img_adds, take, submit, mirror, pages, frame;
    u64 surf_epoch, ww_epoch, present, shader_gen, fold_gen, heaps;
} PrepStamps;
static void prep_stamps(PrepStamps* st) {
    *st = (PrepStamps){
        .gw = gpu_mem_generation(),
        .adds = atomic_load_explicit(&g_pend_any.adds, memory_order_acquire) + (vk_uma_fast() ? vk_uma_writes() : 0),
        .cs_adds = vk_compute_adds(),
        .gfx_adds = vk_buf_adds(),
        .img_adds = vk_gfx_image_adds(),
        .take = vk_rt_take_gen(),
        .submit = vk_submit_number(),
        .mirror = vk_mirror_write_gen(),
        .pages = vk_pages_written(),
        .frame = vk_frame_id(),
        .surf_epoch = atomic_load_explicit(&g_vk_surf_epoch, memory_order_relaxed),
        .ww_epoch = vk_ww_epoch(),
        .present = g_vk_present,
        .shader_gen = g_vk.shader_generation,
        .fold_gen = vk_shader_fold_gen(),
        .heaps = (u64)vk_heaps(),
    };
}
/* A draw's kept resolve: what render_draw_main's resolve (its start to the pipeline key) leaves for the rest of the
   draw, on the kept path only (an earlier draw's shaders, pipeline key and vertex plan) */
typedef struct {
    PrepStamps st; /* as the resolve ended */
    DrawKey key;
    int have_key;
    u32 found;
    DrawShaders sh;
    int xfb_on, points;
    Surf *rt[8], *zt;
    u32 n;
    VkSh *fs, *last;
    FsKey fk;
    int res_at, nf, nv; /* res: 0 fres, 1 vres, 2 none; the slots kept of each */
    TexRes fres[SH_MAXTEX], vres[SH_MAXTEX];
    VkExtent2D bound;
    int stores;
    TargetFormats tf;
    VkCoverage coverage;
    VkSampleLocations sample_locations;
    u32 raster_samples, fs_spec;
} DrawPrep;
static void prep_differs(const char* what) {
    WARN_LIMIT(32, "vulkan: draw_state_check=1: a kept resolve has another %s than its own resolve\n", what);
}
static int tex_res_same(const TexRes* a, const TexRes* b) {
    return a->have == b->have && (!a->have || (a->t == b->t && a->handle == b->handle &&
                                               !memcmp(a->tic, b->tic, sizeof a->tic) &&
                                               !memcmp(a->tsc, b->tsc, sizeof a->tsc)));
}

/* ------------------------------------------------------------ the kept resolve */
/* The last draw's resolve, kept for the next draw of the same state on the renderer thread: its result (DrawPrep,
   with the stamps as the resolve ended), and what the resolve read past the checks of the
   kept entry (draw_find): the groups but the bindings, vertex buffers, indices and inline blocks, the bindings past
   the banks, the draw's fields but its numbers (kr_call). The fragment program's handles are the fragment key memo's
   (g_fs_last), read again from the banks */
#define KR_FREE       (1u << DS_BIND | 1u << DS_VBUF | 1u << DS_INDEX | 1u << DS_INLINE | 1u << DS_VIEWPORTS)
#define KR_KEY_GROUPS (1u << DS_PROGRAMS | 1u << DS_BLEND | 1u << DS_RASTER_KEY | 1u << DS_XFB | 1u << DS_TARGET_FORMATS)
#define KR_SET_BITS   8
#define KR_SETS       (1u << KR_SET_BITS)
#define KR_WAYS       4
#define KR_SLOTS      (KR_SETS * KR_WAYS)
enum { KR_NONE, KR_ENTRY, KR_GROUPS, KR_CALL, KR_STAMPS, KR_HANDLES, KR_OTHER, KR_WHYS };
typedef struct {
    int valid, fvalid;
    u32 owner, used;
    const DsState* ds;
    u64 dyn_key;
    u64 gen[DS_GENS];
    DsBindings bind;
    DrawCall dc; /* kr_call's */
    u32 fhandles[SH_MAXTEX];
    TexOver fover[SH_MAXTEX];
    DrawPrep p;
} KeptResolve;
static struct {
    KeptResolve e[KR_SLOTS];
    u32 cur;
    int cur_valid;
    u32 use;
} g_kr[RC_SLOTS];
static KeptResolve g_kr_empty; /* always valid == 0 */
static KeptResolve* kr_last(void) { return g_kr[t_rc].cur_valid ? &g_kr[t_rc].e[g_kr[t_rc].cur] : &g_kr_empty; }
static u32 kr_set_idx(u32 found) { return ((found * 2654435761u) >> (32 - KR_SET_BITS)) * KR_WAYS; }
/* why a draw of the full setup kept no continuation for the draw after it (cont_keep), for the stats line: the first
   of these that holds */
enum {
    NK_KIND,
    NK_RUN,
    NK_INDEX,
    NK_DRAW,
    NK_VTEX,
    NK_BANKS,
    NK_STAGES,
    NK_KR_VTEX,
    NK_KR_VARIANT,
    NK_KR_NONE,
    NK_WRITABLE,
    NK_KEEP,
    NK_WHYS
};
/* the counts of the stats line: the draws that took it, those that compared it (draw_state_check=1), why the others didn't, and the resolves not kept because a stage before the
   fragment program reads textures */
static struct {
    u64 taken, checked, why[KR_WHYS], vtex;
    int unkept; /* why the last resolve was not kept: NK_KR_* */
} g_kr_stats;
static void kr_forget(void) { g_kr[t_rc].cur_valid = 0; }
static void kr_drop_all(u32 slot) {
    for (u32 i = 0; i < KR_SLOTS; i++) g_kr[slot].e[i].valid = 0;
    g_kr[slot].cur_valid = 0;
}
static void kr_drop_found(u32 found) {
    if (!found) return;
    const u32 base = kr_set_idx(found);
    for (u32 w = 0; w < KR_WAYS; w++) {
        const u32 idx = base + w;
        if (g_kr[t_rc].e[idx].valid && g_kr[t_rc].e[idx].p.found == found) {
            g_kr[t_rc].e[idx].valid = 0;
            if (g_kr[t_rc].cur_valid && g_kr[t_rc].cur == idx) g_kr[t_rc].cur_valid = 0;
        }
    }
}
static KeptResolve* kr_alloc(u32 found) {
    const u32 base = kr_set_idx(found);
    for (u32 w = 0; w < KR_WAYS; w++)
        if (g_kr[t_rc].e[base + w].valid && g_kr[t_rc].e[base + w].p.found == found) return &g_kr[t_rc].e[base + w];
    for (u32 w = 0; w < KR_WAYS; w++)
        if (!g_kr[t_rc].e[base + w].valid) return &g_kr[t_rc].e[base + w];
    u32 victim = 0;
    for (u32 w = 1; w < KR_WAYS; w++)
        if ((i32)(g_kr[t_rc].e[base + w].used - g_kr[t_rc].e[base + victim].used) < 0) victim = w;
    return &g_kr[t_rc].e[base + victim];
}
static u64 kr_dyn_key(const DsDynamic* d) {
    return (u64)(d->depth_test != 0) | ((u64)(d->depth_write != 0) << 1) | ((u64)(d->stencil_test != 0) << 2) |
           ((u64)(d->alpha_test != 0) << 3) | ((u64)((d->window_origin & DS_ORIGIN_LOWER_LEFT) != 0) << 4) |
           ((u64)d->alpha_func << 8) | ((u64)d->sprite_origin << 16) | ((u64)d->clip_height << 32);
}
static void kr_fs_notes(const KeptResolve* r) {
    const int nt = r->p.nf;
    for (int i = 0; i < nt; i++) {
        Surf* t = r->p.fres[i].t;
        if (t && t->is_rt && t->row && !(t->gva >> 63) && vk_surf_layout(t) != VK_IMAGE_LAYOUT_UNDEFINED)
            note_read(t);
        if (t && r->fover[i].rt && r->fover[i].copy) note_read(r->fover[i].rt);
    }
    g_stats.n.tex[VK_TEX_KEPT] += (u64)nt;
}
static DrawPrep g_kr_cmp; /* the kept resolve a draw compares with its own (draw_state_check=1) */
/* the draw's fields the resolve reads: all but its numbers, and whether it is indirect, not where */
static void kr_call(const DrawCall* dc, DrawCall* out) {
    memcpy(out, dc, sizeof *out); /* with its padding: compared as bytes */
    out->first = out->count = out->base_vertex = out->base_instance = out->instances = 0;
    out->inline_indices = NULL;
    out->indirect = dc->indirect != 0;
    out->indirect_count = dc->indirect_count != 0;
    out->xfb_control = dc->xfb_control != 0;
}
static int kr_call_same(const DrawCall* dc, const DrawCall* ref) {
    if (dc->topology != ref->topology || dc->indexed != ref->indexed ||
        (dc->indirect != 0) != (ref->indirect != 0) ||
        (dc->indirect_count != 0) != (ref->indirect_count != 0) ||
        (dc->xfb_control != 0) != (ref->xfb_control != 0))
        return 0;
    const u8* const a = (const u8*)&dc->draw_count;
    const u8* const b = (const u8*)&ref->draw_count;
    const size_t n = sizeof *dc - offsetof(DrawCall, draw_count);
    size_t off = 0;
    for (; off + 8 <= n; off += 8) {
        u64 va, vb;
        memcpy(&va, a + off, 8);
        memcpy(&vb, b + off, 8);
        if (va != vb) return 0;
    }
    for (; off < n; off++)
        if (a[off] != b[off]) return 0;
    return 1;
}
/* whether the fragment program's handles, read again from the banks, are the kept resolve's, and its textures quiet */
static int kr_handles_hold(KeptResolve* r, const DsState* ds) {
    const VkSh* s0 = r->p.sh.fs0;
    if (!s0) return 1;
    if (!r->fvalid || r->ds != ds) return 0;
    u32 h[SH_MAXTEX];
    tex_handles(ds, 4, ds->bind.tex_bank, &s0->si, r->p.nf, h);
    if (memcmp(h, r->fhandles, (size_t)r->p.nf * sizeof *h)) return 0;
    return fs_last_holds(r->p.fres, r->fover, r->p.nf, vk_ww_epoch());
}
static int g_kr_retexed; /* kr_retex gave the kept resolve new textures in the short setup (cont_ftex) */
static u64 g_cont_ftex[3]; /* taken, a slot not cold, no map for the program (cont_ftex) */
/* the short setup of a draw whose fragment program's handles moved since the kept resolve (another material of the
   same draw), and all the rest held. fs_key resolves the new handles' textures, as the full resolve does. Where they
   key the same variant, the kept resolve takes them in its slots and holds, and cont_ftex takes the slots' work: the
   setup binds the new textures, as DXVK binds a texture with no other state. Not where the kept fragment key read
   the textures past fs_key (a predraw save of a slot, programmable blending) or a new texture is a target of the
   draw. The full setup does not take it: about 480 full draws a present took the kept resolve so in one game's world,
   but the second fs_key made each kept draw 0.4 us slower, and the draws took the same time */
static int kr_retex_handles(KeptResolve* r, const DsState* ds, const u32* h) {
    const VkSh* s0 = r->p.sh.fs0;
    if (!s0 || !r->p.last || r->p.fk.predraw || r->p.fk.advanced_blend || !r->fvalid || r->ds != ds) return 0;
    const FsKey was = r->p.fk;
    TexRes res[SH_MAXTEX];
    FsKey k;
    fs_key_handles(ds, s0, h, res, r->p.last->si.out_mask, r->p.sh.rt_int, r->p.sh.rt_sint, r->p.rt, r->p.zt, r->p.n,
                   &k);
    int same = k.tm == was.tm && k.ts == was.ts && k.dm == was.dm && k.rect == was.rect && k.rm == was.rm &&
               k.rs == was.rs && k.df == was.df && k.unfed == was.unfed && k.minmax == was.minmax &&
               k.queried == was.queried && !memcmp(k.query, was.query, sizeof k.query);
    for (int i = 0; i < r->p.nf && same; i++) {
        const Surf* t = res[i].have ? res[i].t : NULL;
        for (u32 j = 0; t && j < r->p.n && same; j++) same = t != r->p.rt[j];
        if (t && t == r->p.zt) same = 0;
    }
    if (!same) {
        /* fs_key moved the memo to the new handles, and the kept resolve keeps the textures before: no memo, or the
           draw's full setup holds the kept resolve by the memo's handles and takes the old textures */
        g_fs_last[t_rc].valid = 0;
        return 0;
    }
    memcpy(r->p.fres, res, (size_t)r->p.nf * sizeof *res);
    const FsLast* const fl = &g_fs_last[t_rc];
    if (fl->valid && fl->s0 == s0 && fl->ds == ds && fl->nt == r->p.nf) {
        memcpy(r->fhandles, fl->handles, (size_t)r->p.nf * sizeof *r->fhandles);
        memcpy(r->fover, fl->over, (size_t)r->p.nf * sizeof *r->fover);
        r->fvalid = 1;
    } else {
        r->fvalid = 0;
    }
    g_kr_retexed = 1;
    return 1;
}
static __attribute__((noinline)) int kr_retex_from_host(KeptResolve* r, const DsState* ds, const u8* host, u32 lo) {
    const VkSh* s0 = r->p.sh.fs0;
    if (!s0 || !r->p.last || r->p.fk.predraw || r->p.fk.advanced_blend || !r->fvalid || r->ds != ds) return 0;
    u32 h[SH_MAXTEX];
    for (int i = 0; i < r->p.nf; i++) h[i] = snx_ld_le32(host + (s0->si.tex[i].cbuf_off - lo) * 4);
    return kr_retex_handles(r, ds, h);
}
static int kr_retex(KeptResolve* r, const DsState* ds) {
    const VkSh* s0 = r->p.sh.fs0;
    if (!s0 || !r->p.last || r->p.fk.predraw || r->p.fk.advanced_blend || !r->fvalid || r->ds != ds) return 0;
    u32 h[SH_MAXTEX];
    tex_handles(ds, 4, ds->bind.tex_bank, &s0->si, r->p.nf, h);
    if (!memcmp(h, r->fhandles, (size_t)r->p.nf * sizeof *h)) return 0;
    return kr_retex_handles(r, ds, h);
}
/* whether every fragment texture of a KeptResolve still holds via its per-texture tex_ix entry despite global stamp
   bumps (other buffers, surfaces, or unrelated textures) */
static int kr_tex_ix_holds_at(KeptResolve* r, const DsState* ds, const TexStamps* now) {
    if (!r->fvalid || r->ds != ds || ds->bind.smp_mode || !r->p.nf) return 0;
    if (g_settings.tex_ix >= 2) tex_ev_drain();
    u32 read_mark = 0;
    for (int i = 0; i < r->p.nf; i++) {
        TexRes* const fr = &r->p.fres[i];
        if (!fr->t || r->fover[i].rt) return 0;
        const u32 handle = r->fhandles[i];
        if ((handle & 0xFFFFF) > ds->bind.tex_max || ((handle >> 20) & 0xFFF) > ds->bind.smp_max) return 0;
        TexIx* e = NULL;
        if (tex_ix_gave(fr)) {
            TexIx* const cand = &g_tex_ix[t_rc].e[0][0] + (fr->slot - SH_MAXTEX - 1);
            if (tex_ix_is(cand, ds, handle) && tex_ix_holds_at(cand, ds, handle, now, &read_mark)) e = cand;
        } else {
            TexIx* const cand = tex_ix_find_at(ds, handle, now, &read_mark);
            if (cand && cand->sl.res.t == fr->t && !memcmp(cand->sl.res.tic, fr->tic, sizeof fr->tic) &&
                !memcmp(cand->sl.res.tsc, fr->tsc, sizeof fr->tsc)) {
                fr->slot = (u32)(cand - &g_tex_ix[t_rc].e[0][0]) + SH_MAXTEX + 1;
                e = cand;
            }
        }
        if (!e) return 0;
        if (e->rt && vk_surf_layout(e->sl.res.t) == VK_IMAGE_LAYOUT_UNDEFINED) return 0;
        e->used = ++g_tex_ix[t_rc].use;
    }
    return 1;
}
static int kr_tex_ix_holds(KeptResolve* r, const DsState* ds) {
    const TexStamps tnow = tex_stamps_now();
    return kr_tex_ix_holds_at(r, ds, &tnow);
}
/* whether the kept resolve entry r holds for this draw of ds, whose kept entry (draw_find) is found, ke */
/* retex: the short setup, whose slots cont_ftex takes where the fragment program's handles moved (kr_retex) */
struct ContState;
static int kr_retex_tic_fast(KeptResolve* r, const DsState* ds, const struct ContState* cs, const u8* host, u32 lo,
                             const u32* pre_h, int only_changed);
static int kr_entry_holds(KeptResolve* r, const DsState* ds, const DrawCall* dc, u32 found, const DrawKept* ke,
                          u32 free, int retex, const struct ContState* retex_cs, int* why_out) {
    int why = KR_NONE;
    if (r->valid) why = KR_ENTRY;
    if (r->valid && found && found == r->p.found && !memcmp(&ke->key, &r->p.key, sizeof ke->key)) {
        why = KR_GROUPS;
        u32 m = 0;
        for (int k = 0; k < DS_GENS; k++) m |= (u32)(ds->gen[k] != r->gen[k]) << k;
        /* a vertex format the draw's entry held for (draw_find, vertex_format_replan): the resolve reads none of it */
        if (!(m & ~(KR_FREE | KR_KEY_GROUPS | free | 1u << DS_VFORMAT | 1u << DS_DYNAMIC)) && ds->owner == r->owner &&
            (!(m & (1u << DS_DYNAMIC)) || kr_dyn_key(&ds->dyn) == r->dyn_key)) {
            why = KR_CALL;
            /* the bindings past the constant buffers, but the binds' translations (DsBindings.cpu, nvn_binds): they
               move with the addresses, which the kept resolve does not compare either */
            if (!memcmp(&ds->bind.tex_pool, &r->bind.tex_pool, offsetof(DsBindings, cpu) - offsetof(DsBindings, tex_pool)) &&
                kr_call_same(dc, &r->dc)) {
                why = KR_STAMPS;
                int stamps_ok;
                if (!r->p.nf) {
                    stamps_ok = atomic_load_explicit(&g_vk_surf_epoch, memory_order_relaxed) == r->p.st.surf_epoch &&
                                vk_ww_epoch() == r->p.st.ww_epoch && g_vk.shader_generation == r->p.st.shader_gen &&
                                vk_shader_fold_gen() == r->p.st.fold_gen && (u64)vk_heaps() == r->p.st.heaps;
                } else {
                    PrepStamps now;
                    prep_stamps(&now);
                    /* only uploads since the keep: the fragment program's handles are read again (kr_handles_hold), and
                       its headers checked here. The other stages' textures are no part of the resolve (kr_keep) */
                    if (now.gw != r->p.st.gw && r->p.sh.fs0 && r->fvalid &&
                        uploads_only_since(r->p.st.gw, &ds->bind, r->fhandles, r->p.nf)) {
                        now.gw = r->p.st.gw;
                    } else if (now.gw != r->p.st.gw && !r->p.sh.fs0 &&
                               uploads_only_since(r->p.st.gw, &ds->bind, NULL, 0))
                        now.gw = r->p.st.gw;
                    stamps_ok = !memcmp(&now, &r->p.st, sizeof now);
                    if (!stamps_ok && now.surf_epoch == r->p.st.surf_epoch && now.ww_epoch == r->p.st.ww_epoch &&
                        now.shader_gen == r->p.st.shader_gen && now.fold_gen == r->p.st.fold_gen &&
                        now.heaps == r->p.st.heaps && kr_tex_ix_holds(r, ds)) {
                        r->p.st = now;
                        stamps_ok = 1;
                    }
                }
                if (stamps_ok) {
                    why = KR_HANDLES;
                    if (kr_handles_hold(r, ds) ||
                        (retex && ((retex_cs && kr_retex_tic_fast(r, ds, retex_cs, NULL, 0, NULL, 0)) || kr_retex(r, ds)))) {
                        why = KR_OTHER;
                        int saves = 0; /* the open pass's save attachments, which the resolve merges (predraw_run) */
                        for (u32 j = 0; g_rp[t_rc].open && j < DS_TARGETS_MAX; j++)
                            saves |= g_rp[t_rc].rt[j] && g_rp[t_rc].rt[j]->predraw;
                        if (!saves && attributes_empty(&ds->vbuf, &ds->vfmt, r->p.sh.vs->si.in_mask) == ke->plan.empty)
                            return 1;
                    }
                }
            }
        }
    }
    *why_out = why;
    return 0;
}
static int kr_holds(const DsState* ds, const DrawCall* dc, u32 found, u32 last0, const DrawKept* ke, u32 free,
                    int retex) {
    (void)last0;
    int why = KR_NONE;
    if (kr_entry_holds(kr_last(), ds, dc, found, ke, free, retex, NULL, &why)) return 1;
    g_kr_stats.why[why]++;
    return 0;
}
static KeptResolve* kr_find(const DsState* ds, const DrawCall* dc, u32 found, const DrawKept* ke) {
    if (!found) {
        g_kr_stats.why[g_kr[t_rc].cur_valid ? KR_ENTRY : KR_NONE]++;
        return NULL;
    }
    KeptResolve* r = NULL;
    if (g_kr[t_rc].cur_valid && kr_last()->p.found == found)
        r = kr_last();
    else {
        const u32 base = kr_set_idx(found);
        for (u32 w = 0; w < KR_WAYS; w++) {
            KeptResolve* const e = &g_kr[t_rc].e[base + w];
            if (e->valid && e->p.found == found) {
                r = e;
                break;
            }
        }
    }
    if (!r) {
        g_kr_stats.why[g_kr[t_rc].cur_valid ? KR_ENTRY : KR_NONE]++;
        return NULL;
    }
    int why = KR_NONE;
    if (kr_entry_holds(r, ds, dc, found, ke, 0, 0, NULL, &why)) return r;
    g_kr_stats.why[why]++;
    return NULL;
}
/* the draw's resolve kept for the next draw (p filled at the end of the resolve), or none: one whose tessellation
   or geometry stages read textures, or whose fragment variant numbers its slots otherwise. A vertex program's
   textures are no part of the resolve of a draw that keeps its entry: its set looks them up at each draw (stage_set_),
   and a continuation draw checks them itself (cont_vtex) */
static void kr_keep(KeptResolve* r, const DsState* ds, const DrawCall* dc) {
    const DrawShaders* s = &r->p.sh;
    if ((s->tcs && s->tcs->si.ntex) || (s->tes && s->tes->si.ntex) || (s->gs && s->gs->si.ntex) || r->p.res_at == 1) {
        g_kr_stats.vtex++;
        g_kr_stats.unkept = r->p.res_at == 1 ? NK_KR_VARIANT : NK_KR_VTEX;
        r->valid = 0;
        g_kr[t_rc].cur_valid = 0;
        return;
    }
    prep_stamps(&r->p.st);
    r->owner = ds->owner;
    r->ds = ds;
    r->dyn_key = kr_dyn_key(&ds->dyn);
    memcpy(r->gen, ds->gen, sizeof r->gen);
    memcpy(&r->bind, &ds->bind, sizeof r->bind);
    kr_call(dc, &r->dc);
    if (!r->p.sh.fs0)
        r->fvalid = 1;
    else {
        const FsLast* const fl = &g_fs_last[t_rc];
        if (fl->valid && fl->s0 == r->p.sh.fs0 && fl->ds == ds && fl->nt == r->p.nf) {
            memcpy(r->fhandles, fl->handles, (size_t)r->p.nf * sizeof *r->fhandles);
            memcpy(r->fover, fl->over, (size_t)r->p.nf * sizeof *r->fover);
            r->fvalid = 1;
        } else {
            r->fvalid = 0;
        }
    }
    r->valid = 1;
    r->used = ++g_kr[t_rc].use;
    g_kr[t_rc].cur = (u32)(r - g_kr[t_rc].e);
    g_kr[t_rc].cur_valid = 1;
}
/* ------------------------------------------------------------ continuation draws */
/* A draw whose record comes right after the record of the draw before (gpu_ds_adjacent), of the same slot, which
   changed only the constant buffers' bindings, the inline blocks and the draw's numbers (docs/dev/draw-templates.md,
   change 4). The draw before's pipeline, sets, vertex buffers and pass are still bound: its draw is the last of the
   open draw run (run_draw), so nothing was recorded after it. Such a draw takes the resolve of the draw before
   (kr_holds), looks up its banks' addresses and its indices again, and writes its block from the draw before's, with
   its own bank words and first instance. These 60% of a scene's draws took 1,481 ns each through the full setup.
   What the draw before (the full setup's) kept for it: */
enum {
    CONT_NONE,
    CONT_ADJACENT,
    CONT_GROUPS,
    CONT_CALL,
    CONT_PASS,
    CONT_INDEX,
    CONT_RESOLVE,
    CONT_POOL,
    CONT_BLOCK,
    CONT_BANK,
    CONT_STORAGE,
    CONT_VERTEX,
    CONT_VARYING,
    CONT_FETCH,
    CONT_VTEX,
    CONT_FTEX,
    CONT_PREDRAW,
    CONT_FEEDBACK,
    CONT_WHYS
};
/* the groups a continuation draw can also change */
#define CONT_INPUTS (1u << DS_VBUF | 1u << DS_INDEX | 1u << DS_VFORMAT | 1u << DS_DYNAMIC | 1u << DS_VIEWPORTS)
#define CONT_PIPE_GROUPS (1u << DS_BLEND | 1u << DS_RASTER_KEY)
static struct ContState {
    int valid;
    const DsState* ds;
    u32 owner, found;
    u64 gen[DS_GENS];
    DrawCall dc; /* kr_call's */
    u64 submit, frame, passes;
    u32 begun, block_at;
    VkCommandBuffer cb;
    VkBuffer block_b;
    u64 block_base, block_range;
    u32 bytes;
    DrawShaders sh;
    VkSh *vs, *fs;
    int vs_bind;
    u32 isz;
    VkIndexType itype;
    int run_can;
    u32 run_off, run_push[4], push_at; /* push_at: the word of run_push that holds the block's place */
    u32 tags, n, writes;
    int zt_ro;
    /* a draw with no block (a Maxwell draw where the banks' reads from the block are off, cb_address): block holds its
       push constants, which the short setup pushes whole with its own words, in place of the open run */
    int push;
    u64 seq; /* g_rec_seq after its draw command */
    /* a vertex program that reads textures: its slots, and the key of its set's textures part as the draw before
       took or kept it (TexPart.drawn). The set stays bound while that part holds for the draw (cont_vtex) */
    int vnt;
    u64 vkey;
    TexPart* vtp;
    Surf *rt[8], *zt;
    int map_state;
    u64 map_address, map_own[2];
    int sampled_general; /* the draw before's sampled images in GENERAL (DrawImages.sampled_general) */
    u32 predraw;         /* the draw before's pre-draw capture number (vk/predraw.c), 0 for none */
    u32 fb;              /* the color slots the draw before sampled in a feedback loop (stage_set) */
    u32 map_header;
    /* the draw before's pipeline and entry (cur, found's draw or one of another vertex format),
       what its dynamic state took (draw_dynamic), whether its topology restarts in lists, its vertex program fetches
       its own attributes, its streams bind whole (draw_vbufs' fixed) and its fragment program takes a varying pass's
       viewport */
    VkPipeline pipe;
    u32 cur;
    VkPrimitiveTopology topo;
    u32 writes_viewport, polygon;
    int restart_ok, fs_depth, fetch, vb_fixed, varying;
    u64 vb_last_inst;
    /* a vertex program that fetches its attributes: whether its record (table_words) is the last one of its stage, in
       the stage's words window, so that a draw of other streams can write its record again there (cont_words) */
    int words_ok;
    /* the vertex and fragment programs' global buffers, as draw_storage_read gave them (cont_storage_same) */
    int gn[2];
    /* cached host pointers + raw descriptor words for fast cont_storage_same */
    u8 gb_fast, gb_nb, gb_nrec;
    u64 gb_mmu, gb_wgen, gb_adds, gb_lands, gb_no_cbv_adds;
    VkContWritable wr;
    /* cached fragment texture-handle bank span for fast kr_handles_hold in cont_draw */
    int ftex_ok, ftex_cbv, ftex_has_over, ftex_has_rt, sh_trivial, has_saves;
    u32 ftex_bank, ftex_lo, ftex_len;
    u8 ftex_nf;
    u64 ftex_addr, ftex_cpu, ftex_mmu, ftex_wgen, ftex_lands, ftex_no_cbv_adds, tex_epoch;
    const u8* ftex_host;
    /* cached blind/composed constant banks for cont_draw (mirror and UMA/dma-buf) */
    int cb_valid;
    u32 cb_nb, cb_nblind;
    u8 cb_vs_hi, cb_fs_hi, cb_uma;
    u64 cb_uma_c1, cb_uma_submit, cb_uma_rclock, cb_uma_gw;
    VkMirrorBlindStamp cb_stamp;
    /* descriptor sets, table-words window and epochs for Tier-2 history reuse (g_cont_hist) */
    VkDescriptorSet vset, fset, tset[2];
    int sets_lasting;
    u8 sets_not_last_why;
    u64 vset_h[2], fset_h[2], tset_h[2][2];
    u32 srgb_write, tgt_depth_fmt, ndyn;
    int heaps;
    u64 heap_epoch, set_binds, forgets;
    u32 tw_n;
    VkBuffer tw_b, words_b;
    u64 tw_o, words_base, words_range, fhandles_hash;
    u8 fixed_end;
    /* variable-sized payload copied conditionally by cont_state_copy */
    alignas(16) u8 block[SH_DRAW_BYTES_BASES]; /* its block as the full setup wrote it, which no draw reads back */
    u32 dyn[2 * VK_CB_DYNAMIC_SLOTS];
    u32 tw_words[SH_RECORD_FETCH_MAX + SH_MAXTEX];
    u16 ftex_off[SH_MAXTEX];
    struct {
        u64 gva;
        u32 reads, gsz, blk_off;
        u8 v, i, way, pad;
    } cb_ent[36];
    struct {
        u8 v, bank, cbv;
        u16 lo, len;
        u64 addr, cpu;
        const u8* host;
    } gb_bank[4];
    struct {
        u8 bi, nw;
        u16 off;
        u32 w[3];
    } gb_rec[32];
    VkDrawGbuf gb[2][16];
    /* the stats line's: the draws that took the short setup and their counter ticks, those compared with the full
       setup (draw_state_check=1) and their differences, and why the others took the full setup */
    u64 taken, ticks, checked, differs, differs_pass, why[CONT_WHYS], unkept[NK_WHYS];
    u64 hist_hits, hist_why[12], hist_sub[12], hist_nl[6], hist_save_ok, hist_save_skip, sub[6];
    int shadow, shadow_rebound; /* draw_state_check=1: the full setup of a draw the short one would take runs, then compares */
    u32 shadow_pc0, shadow_run_n;
    int shadow_words;
    u32 shadow_n, shadow_rec[SH_RECORD_FETCH_MAX + SH_MAXTEX];
} g_cont;
/* The kept entry that a continuation try found (cont_draw's draw_find) for the draw it then left to the full setup:
   render_draw_main takes it in place of a second draw_find of the same draw. About 1,090 draws a present in one
   game's world failed the try after its find (mostly at the kept resolve), and each looked the entry up again, about
   0.4 us. It holds for the draw of serial (g_vk_drawing) only, at the same write tracking epoch, of the same topology,
   with no mesh path and no state check: the arguments of the full setup's own draw_find then */
static struct {
    u64 serial;
    const DsState* ds;
    u32 found, topology, epoch;
    int have;
    DrawKey key;
} g_cont_find;
static u64 g_vk_finds_reused; /* the full setups that took it, for the stats line */
static alignas(16) u8 g_cont_shadow_block[SH_DRAW_BYTES_BASES];
#define CONT_HIST_BITS 10
#define CONT_HIST_WAYS 4
#define CONT_HIST_N    ((1u << CONT_HIST_BITS) * CONT_HIST_WAYS)
#define CONT_STATE_BYTES offsetof(struct ContState, taken)
static struct {
    struct ContState s;
    u64 use;
} g_cont_hist[CONT_HIST_N];
static u32 g_cont_hist_found[CONT_HIST_N];
static u64 g_cont_hist_use;
static int g_cont_hist_dirty;
static const DsState* g_rp_tgt_ds[RC_SLOTS];
static u64 g_rp_tgt_gen[RC_SLOTS];
static inline int map_own_any(u64 own, int nt) {
    return nt > 0 && (own & (nt >= 64 ? ~0ull : ((1ull << nt) - 1))) != 0;
}
static u32 cont_hist_set(u32 found) {
    return ((found * 2654435761u) >> (32 - CONT_HIST_BITS)) * CONT_HIST_WAYS;
}
static void cont_state_copy(struct ContState* dst, const struct ContState* src) {
    memcpy(dst, src, offsetof(struct ContState, fixed_end));
    const u32 bbytes = src->push ? SH_PUSH_BYTES_TABLE : src->bytes <= sizeof src->block ? src->bytes : sizeof src->block;
    if (bbytes) memcpy(dst->block, src->block, bbytes);
    if (src->ndyn) memcpy(dst->dyn, src->dyn, src->ndyn * sizeof src->dyn[0]);
    if (src->fetch && src->words_ok && src->tw_n)
        memcpy(dst->tw_words, src->tw_words, src->tw_n * sizeof src->tw_words[0]);
    if (src->ftex_ok && !src->ftex_cbv && src->ftex_nf)
        memcpy(dst->ftex_off, src->ftex_off, src->ftex_nf * sizeof src->ftex_off[0]);
    if (src->cb_valid && src->cb_nb)
        memcpy(dst->cb_ent, src->cb_ent, src->cb_nb * sizeof src->cb_ent[0]);
    if (src->gb_fast) {
        if (src->gb_nb) memcpy(dst->gb_bank, src->gb_bank, src->gb_nb * sizeof src->gb_bank[0]);
        if (src->gb_nrec) memcpy(dst->gb_rec, src->gb_rec, src->gb_nrec * sizeof src->gb_rec[0]);
    } else {
        if (src->gn[0] > 0) memcpy(dst->gb[0], src->gb[0], (u32)src->gn[0] * sizeof src->gb[0][0]);
        if (src->gn[1] > 0) memcpy(dst->gb[1], src->gb[1], (u32)src->gn[1] * sizeof src->gb[1][0]);
    }
}
static void cont_hist_save(void) {
    g_cont_hist_dirty = 0;
    if (!g_cont.valid || !g_cont.vset || (g_cont.fs && !g_cont.fset) || g_cont.has_saves) {
        g_cont.hist_save_skip++;
        return;
    }
    g_cont.hist_save_ok++;
    const u32 base = cont_hist_set(g_cont.found);
    u32 slot = base, victim = base;
    int have = 0;
    for (u32 w = 0; w < CONT_HIST_WAYS; w++) {
        const u32 i = base + w;
        if (g_cont_hist_found[i] == g_cont.found) {
            const struct ContState* const s = &g_cont_hist[i].s;
            if (s->valid && s->ds == g_cont.ds && s->owner == g_cont.owner &&
                s->block_b == g_cont.block_b &&
                (!s->fetch || (s->words_b == g_cont.words_b && s->words_base == g_cont.words_base)) &&
                s->n == g_cont.n && s->zt == g_cont.zt &&
                s->zt_ro == g_cont.zt_ro && s->srgb_write == g_cont.srgb_write &&
                s->tgt_depth_fmt == g_cont.tgt_depth_fmt && s->fb == g_cont.fb &&
                (!s->n || !memcmp(s->rt, g_cont.rt, s->n * sizeof(Surf*)))) {
                slot = i;
                have = 1;
                break;
            }
        }
        if (!g_cont_hist_found[i]) {
            slot = i;
            have = 1;
        } else if (!have && g_cont_hist[i].use < g_cont_hist[victim].use)
            victim = i;
    }
    if (!have) slot = victim;
    cont_state_copy(&g_cont_hist[slot].s, &g_cont);
    g_cont_hist_found[slot] = g_cont.found;
    g_cont_hist[slot].use = ++g_cont_hist_use;
}
static void cont_hist_flush(void) {
    if (g_cont_hist_dirty) cont_hist_save();
}
static void cont_hist_forget(void) {
    g_cont_hist_dirty = 0;
    g_cont.valid = 0;
    memset(g_cont_hist_found, 0, sizeof g_cont_hist_found);
}
static void cont_hist_drop_found(u32 found) {
    for (u32 i = 0; i < CONT_HIST_N; i++)
        if (g_cont_hist_found[i] == found) {
            g_cont_hist[i].s.valid = 0;
            g_cont_hist_found[i] = 0;
        }
}
static void vk_render_prep_log(void) {
    {
        const u64 tsc = __builtin_readcyclecounter(), ns = plat_ns();
        const double tick_ns = g_ph.tsc0 && tsc > g_ph.tsc0 ? (double)(ns - g_ph.ns0) / (double)(tsc - g_ph.tsc0) : 0;
        g_ph.tsc0 = tsc;
        g_ph.ns0 = ns;
        for (int c = 0; c < 2 && tick_ns; c++)
            if (g_ph.n[c]) {
                const double n = (double)g_ph.n[c];
                LOG("vulkan: draw phases on the renderer thread over the last 600 presents, %s: %llu draws, ns a "
                    "draw: resolve %.0f, setup to the binds %.0f, binds and record %.0f\n",
                    c ? "with the kept resolve" : "resolved there", (unsigned long long)g_ph.n[c],
                    (double)g_ph.resolve[c] * tick_ns / n, (double)g_ph.setup[c] * tick_ns / n,
                    (double)g_ph.binds[c] * tick_ns / n);
            }
        if (tick_ns && g_ph.rn) {
            const double rn = (double)g_ph.rn;
            LOG("vulkan: the resolve, ns a draw resolved there (%llu draws with a fragment key): the entry's find and "
                "the kept resolve's check %.0f, the shaders %.0f, the targets and the blend %.0f, fs_key %.0f (its "
                "tex_resolve %.0f), the fragment variant and the pipeline key %.0f\n",
                (unsigned long long)g_ph.rn, (double)g_ph.rsum[0] * tick_ns / rn, (double)g_ph.rsum[1] * tick_ns / rn,
                (double)g_ph.rsum[2] * tick_ns / rn, (double)g_ph.rsum[3] * tick_ns / rn,
                (double)g_ph.fk_tex * tick_ns / rn, (double)g_ph.rsum[4] * tick_ns / rn);
        }
        if (tick_ns && g_ph.rn) {
            const double rn = (double)g_ph.rn;
            LOG("vulkan: the find, ns a draw resolved there: the continuation's try and render_draw's start %.0f, "
                "render_draw_main's start %.0f, draw_find %.0f (the key's make %.0f, draw_holds %.0f: its code check "
                "%.0f, its shader checks %.0f), the kept resolve's check %.0f\n",
                (double)g_ph.fsum[0] * tick_ns / rn, (double)g_ph.fsum[1] * tick_ns / rn,
                (double)g_ph.fsum[2] * tick_ns / rn, (double)g_ph.f_sum[0] * tick_ns / rn,
                (double)g_ph.f_sum[1] * tick_ns / rn, (double)g_ph.f_sum[2] * tick_ns / rn,
                (double)g_ph.f_sum[3] * tick_ns / rn, (double)g_ph.fsum[3] * tick_ns / rn);
        }
        memset(g_ph.fsum, 0, sizeof g_ph.fsum);
        memset(g_ph.f_sum, 0, sizeof g_ph.f_sum);
        memset(g_ph.rsum, 0, sizeof g_ph.rsum);
        g_ph.rn = g_ph.fk_tex = 0;
        u64 part[2];
        for (u32 k = 0; k < 2; k++) {
            const u64 now = atomic_load_explicit(&g_tex_part_n[k], memory_order_relaxed);
            part[k] = now - g_tex_part_read[k];
            g_tex_part_read[k] = now;
        }
        if (part[0] + part[1])
            LOG("vulkan: stage sets' textures parts over the last 600 presents: %llu kept of %llu\n",
                (unsigned long long)part[0], (unsigned long long)(part[0] + part[1]));
        if (g_settings.draw_timing) { /* this thread's, since the last report (vk_render_stats_log) */
            char line[1200];
            int at = 0;
            for (u32 k = 0; k < VK_PART_N && at < (int)sizeof line - 100; k++) {
                const u64 made = g_stats.n.part_made[k] - g_stats.was.part_made[k];
                if (made)
                    at += snprintf(line + at, sizeof line - (size_t)at, "%s%s %llu", at ? ", " : "", g_tex_part_made[k],
                                   (unsigned long long)made);
            }
            if (at)
                LOG("vulkan: stage sets' textures parts made in full, by the first input of their key that is not "
                    "their stage's last: %s\n",
                    line);
            at = 0;
            for (u32 k = 0; k < VK_PART_SLOT_N && at < (int)sizeof line - 140; k++) {
                const u64 slots = g_stats.n.part_slot[k] - g_stats.was.part_slot[k];
                if (slots)
                    at += snprintf(line + at, sizeof line - (size_t)at, "%s%s %llu", at ? ", " : "", g_tex_part_slot[k],
                                   (unsigned long long)slots);
            }
            if (at) LOG("vulkan: stage sets' textures parts not kept for a slot of theirs: %s\n", line);
        }
        const u64 chk = atomic_exchange_explicit(&g_tex_part_chk[0], 0, memory_order_relaxed),
                  chk_bad = atomic_exchange_explicit(&g_tex_part_chk[1], 0, memory_order_relaxed);
        if (chk)
            LOG("vulkan: draw_state_check: %llu kept textures parts made again in full, %llu came out other\n",
                (unsigned long long)chk, (unsigned long long)chk_bad);
        {
            const u64* w = g_kr_stats.why;
            LOG("vulkan: kept resolves: %llu draws took the draw before's, %llu "
                "compared it; not the draw before's for %llu none kept, %llu another entry, %llu other groups, %llu other "
                "bindings or draw fields, %llu stamps moved, "
                "%llu other fragment handles, %llu save attachments or vertex inputs; %llu resolves not kept for "
                "textures before the fragment program\n",
                (unsigned long long)g_kr_stats.taken,
                (unsigned long long)g_kr_stats.checked,
                (unsigned long long)w[KR_NONE], (unsigned long long)w[KR_ENTRY], (unsigned long long)w[KR_GROUPS],
                (unsigned long long)w[KR_CALL], (unsigned long long)w[KR_STAMPS], (unsigned long long)w[KR_HANDLES],
                (unsigned long long)w[KR_OTHER], (unsigned long long)g_kr_stats.vtex);
            g_kr_stats = (__typeof__(g_kr_stats)){0};
            LOG("vulkan: draw entries: %llu took a plan for another vertex format, %llu could not\n",
                (unsigned long long)g_replans[0], (unsigned long long)g_replans[1]);
            g_replans[0] = g_replans[1] = 0;
            LOG("vulkan: short setups: %llu took new fragment textures; %llu had a slot that was not cold, %llu no "
                "map\n",
                (unsigned long long)g_cont_ftex[0], (unsigned long long)g_cont_ftex[1],
                (unsigned long long)g_cont_ftex[2]);
            g_cont_ftex[0] = g_cont_ftex[1] = g_cont_ftex[2] = 0;
        }
        {
            const u64* w = g_cont.why;
            LOG("vulkan: continuation draws: %llu took the short setup (%llu from history), %.0f ns each; %llu compared with the full "
                "setup, %llu differed (%llu of them in the pass or the run alone, which the compared draw's own full "
                "resolve ended); the full setup for %llu none kept, %llu not next, %llu other groups, %llu other "
                "draw fields, %llu another pass or submission, %llu indices cut, %llu resolve, %llu pool map, %llu "
                "block window, %llu bank, %llu storage, %llu vertex buffers, %llu a varying pass, %llu "
                "attributes fetched, %llu textures in the vertex program, %llu fragment textures not cold, %llu "
                "another capture number, %llu a feedback barrier or slots\n",
                (unsigned long long)g_cont.taken, (unsigned long long)g_cont.hist_hits,
                g_cont.taken ? (double)g_cont.ticks * tick_ns / (double)g_cont.taken : 0.0,
                (unsigned long long)g_cont.checked, (unsigned long long)g_cont.differs,
                (unsigned long long)g_cont.differs_pass, (unsigned long long)w[CONT_NONE],
                (unsigned long long)w[CONT_ADJACENT], (unsigned long long)w[CONT_GROUPS],
                (unsigned long long)w[CONT_CALL], (unsigned long long)w[CONT_PASS], (unsigned long long)w[CONT_INDEX],
                (unsigned long long)w[CONT_RESOLVE], (unsigned long long)w[CONT_POOL],
                (unsigned long long)w[CONT_BLOCK], (unsigned long long)w[CONT_BANK],
                (unsigned long long)w[CONT_STORAGE], (unsigned long long)w[CONT_VERTEX],
                (unsigned long long)w[CONT_VARYING], (unsigned long long)w[CONT_FETCH],
                (unsigned long long)w[CONT_VTEX], (unsigned long long)w[CONT_FTEX],
                (unsigned long long)w[CONT_PREDRAW], (unsigned long long)w[CONT_FEEDBACK]);
            LOG("vulkan: C1, a present: %.0f bank answers and %.0f vertex answers kept\n", (double)g_c1_n[0] / 600.0,
                (double)g_c1_n[1] / 600.0);
            memset(g_c1_n, 0, sizeof g_c1_n);
            const u64* u = g_cont.unkept;
            LOG("vulkan: draws that kept no continuation for the next: %llu not direct and indexed, %llu in no run, "
                "%llu indices not in place, %llu other draw state, %llu textures in the vertex program, %llu banks "
                "not by address, %llu other stage parts, %llu resolve not kept for textures before the fragment "
                "program, %llu for another fragment variant's slots, %llu no resolve kept, %llu buffers written, "
                "%llu not kept\n",
                (unsigned long long)u[NK_KIND], (unsigned long long)u[NK_RUN], (unsigned long long)u[NK_INDEX],
                (unsigned long long)u[NK_DRAW], (unsigned long long)u[NK_VTEX], (unsigned long long)u[NK_BANKS],
                (unsigned long long)u[NK_STAGES], (unsigned long long)u[NK_KR_VTEX],
                (unsigned long long)u[NK_KR_VARIANT], (unsigned long long)u[NK_KR_NONE],
                (unsigned long long)u[NK_WRITABLE], (unsigned long long)u[NK_KEEP]);
            memset(g_cont.unkept, 0, sizeof g_cont.unkept);
            LOG("vulkan: continuation history misses: pass_closed %llu, no_find %llu, no_cand %llu, no_kr %llu, "
                "frame_or_epoch %llu (not_last %llu [vs_tw %llu, fs_tw %llu, vset %llu, fset %llu, tset %llu, other %llu], "
                "forgets %llu, other %llu), same_tgt %llu "
                "(rt_zt_fb %llu [begin %llu, predraw %llu, fb %llu, tgt %llu], varying %llu, call %llu, cross_blk_set %llu), "
                "words_pool_stor %llu (words %llu, pool %llu, tex_ep %llu, wr %llu, stor %llu), "
                "kr_fail %llu (saved %llu, skipped %llu)\n",
                (unsigned long long)g_cont.hist_why[0], (unsigned long long)g_cont.hist_why[1],
                (unsigned long long)g_cont.hist_why[2], (unsigned long long)g_cont.hist_why[3],
                (unsigned long long)g_cont.hist_why[4], (unsigned long long)g_cont.hist_sub[5],
                (unsigned long long)g_cont.hist_nl[1], (unsigned long long)g_cont.hist_nl[2],
                (unsigned long long)g_cont.hist_nl[3], (unsigned long long)g_cont.hist_nl[4],
                (unsigned long long)g_cont.hist_nl[5], (unsigned long long)g_cont.hist_nl[0],
                (unsigned long long)g_cont.hist_sub[6], (unsigned long long)g_cont.hist_sub[7],
                (unsigned long long)g_cont.hist_why[5], (unsigned long long)g_cont.hist_why[11],
                (unsigned long long)g_cont.hist_sub[8], (unsigned long long)g_cont.hist_sub[9],
                (unsigned long long)g_cont.hist_sub[10], (unsigned long long)g_cont.hist_sub[11],
                (unsigned long long)g_cont.hist_why[8], (unsigned long long)g_cont.hist_why[9],
                (unsigned long long)g_cont.hist_why[10], (unsigned long long)g_cont.hist_why[6],
                (unsigned long long)g_cont.hist_sub[0], (unsigned long long)g_cont.hist_sub[1],
                (unsigned long long)g_cont.hist_sub[2], (unsigned long long)g_cont.hist_sub[3],
                (unsigned long long)g_cont.hist_sub[4], (unsigned long long)g_cont.hist_why[7],
                (unsigned long long)g_cont.hist_save_ok, (unsigned long long)g_cont.hist_save_skip);
            g_cont.hist_save_ok = g_cont.hist_save_skip = 0;
            memset(g_cont.hist_sub, 0, sizeof g_cont.hist_sub);
            memset(g_cont.hist_nl, 0, sizeof g_cont.hist_nl);
            if (g_settings.draw_timing && g_cont.taken && tick_ns) {
                const double k = tick_ns / (double)g_cont.taken;
                LOG("vulkan: continuation breakdown (ns each): find_kr %.0f, checks %.0f, streams_blk %.0f, "
                    "cb_idx %.0f, bind_draw %.0f, commit %.0f\n",
                    (double)g_cont.sub[0] * k, (double)g_cont.sub[1] * k, (double)g_cont.sub[2] * k,
                    (double)g_cont.sub[3] * k, (double)g_cont.sub[4] * k, (double)g_cont.sub[5] * k);
            }
            g_cont.taken = g_cont.ticks = g_cont.checked = g_cont.differs = g_cont.differs_pass = g_cont.hist_hits = 0;
            memset(g_cont.hist_why, 0, sizeof g_cont.hist_why);
            memset(g_cont.sub, 0, sizeof g_cont.sub);
            memset(g_cont.why, 0, sizeof g_cont.why);
            LOG("vulkan: full setups that took the continuation try's kept entry in place of a second find: %llu\n",
                (unsigned long long)g_vk_finds_reused);
            g_vk_finds_reused = 0;
        }
        if (tick_ns && g_ph.nparts)
            LOG("vulkan: the setup to the binds, ns a draw resolved there: vertex buffers %.0f, storage %.0f, stage "
                "sets %.0f, the rest (indices, the pass) %.0f; a stage set (%.2f a draw): constants %.0f, storage "
                "%.0f, textures %.0f, images and the set %.0f\n",
                (double)g_ph.vb * tick_ns / (double)g_ph.nparts, (double)g_ph.st * tick_ns / (double)g_ph.nparts,
                (double)g_ph.sets * tick_ns / (double)g_ph.nparts, (double)g_ph.rest * tick_ns / (double)g_ph.nparts,
                (double)g_ph.ss_n / (double)g_ph.nparts, g_ph.ss_n ? (double)g_ph.ss[0] * tick_ns / (double)g_ph.ss_n : 0,
                g_ph.ss_n ? (double)g_ph.ss[1] * tick_ns / (double)g_ph.ss_n : 0,
                g_ph.ss_n ? (double)g_ph.ss[2] * tick_ns / (double)g_ph.ss_n : 0,
                g_ph.ss_n ? (double)g_ph.ss[3] * tick_ns / (double)g_ph.ss_n : 0);
        LOG("vulkan: draws in a row, runs of 1, 2-3, 4-7, 8+ (draws in them): the same pipeline and sets in a pass "
            "%llu (%llu), %llu (%llu), %llu (%llu), %llu (%llu); the same pipeline in a pass %llu (%llu), %llu (%llu), "
            "%llu (%llu), %llu (%llu)\n",
            (unsigned long long)g_ph.hist[0], (unsigned long long)g_ph.hdraws[0], (unsigned long long)g_ph.hist[1],
            (unsigned long long)g_ph.hdraws[1], (unsigned long long)g_ph.hist[2], (unsigned long long)g_ph.hdraws[2],
            (unsigned long long)g_ph.hist[3], (unsigned long long)g_ph.hdraws[3], (unsigned long long)g_ph.lhist[0],
            (unsigned long long)g_ph.lhdraws[0], (unsigned long long)g_ph.lhist[1], (unsigned long long)g_ph.lhdraws[1],
            (unsigned long long)g_ph.lhist[2], (unsigned long long)g_ph.lhdraws[2], (unsigned long long)g_ph.lhist[3],
            (unsigned long long)g_ph.lhdraws[3]);
        if (tick_ns && g_ph.bn) {
            const double bn = (double)g_ph.bn;
            LOG("vulkan: the binds and record, ns a draw resolved there: pipeline, blend and sets %.0f, vertex input, "
                "buffers and dynamic state %.0f, push constants %.0f, the draw command %.0f, the commits after it %.0f\n",
                (double)g_ph.bsum[0] * tick_ns / bn, (double)g_ph.bsum[1] * tick_ns / bn,
                (double)g_ph.bsum[2] * tick_ns / bn, (double)g_ph.bsum[3] * tick_ns / bn,
                (double)g_ph.bsum[4] * tick_ns / bn);
        }
        {
            u64 dm[DM_N];
            const u64 dn = gpu_draw_marks_take(dm);
            if (tick_ns && dn)
                LOG("vulkan: a draw record's steps, ns each over %llu draws: the record's state applied %.0f, the "
                    "predicate %.0f, vk_lock %.0f, to render_draw %.0f, render_draw_main %.0f, after it to the end of "
                    "vk_render_draw %.0f, to vk_unlock %.0f, vk_unlock %.0f, the record's end %.0f\n",
                    (unsigned long long)dn, (double)dm[DM_APPLIED] * tick_ns / (double)dn,
                    (double)dm[DM_CALL] * tick_ns / (double)dn, (double)dm[DM_LOCKED] * tick_ns / (double)dn,
                    (double)dm[DM_RENDER] * tick_ns / (double)dn, (double)dm[DM_MAIN_DONE] * tick_ns / (double)dn,
                    (double)dm[DM_RENDER_DONE] * tick_ns / (double)dn, (double)dm[DM_UNLOCKING] * tick_ns / (double)dn,
                    (double)dm[DM_UNLOCKED] * tick_ns / (double)dn, (double)dm[0] * tick_ns / (double)dn);
        }
        if (tick_ns && g_ph.lk_n) {
            const double n = (double)g_ph.lk_n;
            LOG("vulkan: lookup gate, ns a draw: in the stage sets cb_get %.0f, tex_resolve %.0f, tex_bind_view %.0f, "
                "tex_bind_sampler %.0f, desc_set_cached %.0f (its key's build %.0f); the pass's begin %.0f\n",
                (double)g_ph.lk[0] * tick_ns / n, (double)g_ph.lk[1] * tick_ns / n, (double)g_ph.lk[2] * tick_ns / n,
                (double)g_ph.lk[3] * tick_ns / n, (double)g_ph.lk[4] * tick_ns / n, (double)g_ph.lk[6] * tick_ns / n,
                (double)g_ph.lk[5] * tick_ns / n);
        }
        memset(g_ph.lk, 0, sizeof g_ph.lk);
        g_ph.lk_n = 0;
        memset(g_ph.bsum, 0, sizeof g_ph.bsum);
        g_ph.bn = 0;
        if (g_ph.fkn[0] + g_ph.fkn[1] + g_ph.fkn[2] && tick_ns) {
            double ns[4];
            for (int k = 0; k < 4; k++) ns[k] = g_ph.fkn[k] ? (double)g_ph.fkt[k] * tick_ns / (double)g_ph.fkn[k] : 0;
            LOG("vulkan: the fragment key table, ns a lookup and count: a hit %.0f (%llu), a stale entry %.0f (%llu), "
                "no entry %.0f (%llu); the key made in full after a lookup %.0f (%llu)\n",
                ns[0], (unsigned long long)g_ph.fkn[0], ns[1], (unsigned long long)g_ph.fkn[1], ns[2],
                (unsigned long long)g_ph.fkn[2], ns[3], (unsigned long long)g_ph.fkn[3]);
        }
        memset(g_ph.fkt, 0, sizeof g_ph.fkt);
        memset(g_ph.fkn, 0, sizeof g_ph.fkn);
        g_ph.vb = g_ph.st = g_ph.sets = g_ph.rest = g_ph.nparts = g_ph.ss_n = 0;
        memset(g_ph.ss, 0, sizeof g_ph.ss);
        memset(g_ph.hist, 0, sizeof g_ph.hist);
        memset(g_ph.lhist, 0, sizeof g_ph.lhist);
        memset(g_ph.hdraws, 0, sizeof g_ph.hdraws);
        memset(g_ph.lhdraws, 0, sizeof g_ph.lhdraws);
        memset(g_ph.n, 0, sizeof g_ph.n);
        memset(g_ph.resolve, 0, sizeof g_ph.resolve);
        memset(g_ph.setup, 0, sizeof g_ph.setup);
        memset(g_ph.binds, 0, sizeof g_ph.binds);
    }
}
static void render_draw_main(const DsState* ds, const DrawCall* dc, DrawOwner* o, const DrawTexture* texture);
static int cont_draw(const DsState* ds, const DrawCall* dc, DrawOwner* o);
static int cont_stages_why(const VkSh* vs, const VkSh* fs);
static void cont_keep(const DsState* ds, const DrawCall* dc, const DrawShaders* sh, VkSh* vs, VkSh* fs, int vs_bind,
                      u32 isz, VkIndexType itype, u32 run_off, const u32 run_push[4], u32 tags, u32 n,
                      Surf* const* rt, Surf* zt, u32 writes, int zt_ro, u32 found, u32 block_at,
                      const VkDrawStorage* storage);
static void cont_compare(int unkept, const VkSh* vs, const VkSh* fs, u32 isz, VkIndexType itype, u32 run_off,
                         const u32 run_push[4], u32 tags, u32 n, Surf* const* rt, Surf* zt, u32 writes, int zt_ro,
                         const void* pushed);
static void draw_commit(const DsState* ds, const DrawOwner* o, const DrawShaders* sh, Surf* const* rt, Surf* zt,
                        u32 n, u32 writes, u32 fb, int zt_ro, int zt_undefined, int capture, u64 programmable_blend,
                        int mesh, DrawImages* images, u32 predraw);
static const char* render_draw(const DsState* ds, const DrawCall* dc, DrawOwner* o, const DrawTexture* texture,
                               u64* pipe_hash) {
    static _Thread_local u64 t_serial;
    const u64 was = g_vk_drawing; /* a draw recorded within another (its slices) */
    g_vk_drawing = ++t_serial;    /* the copies of targets it samples (texture.c copy_read) */
    const int top = !g_draw_depth && !texture;
    if (top) {
        bp_draw();
        g_ph.at[0] = ph_now();
        g_ph.at[1] = g_ph.at[2] = 0;
        g_ph.m_vb = g_ph.m_st = g_ph.m_sets = 0;
        memset(g_ph.rm, 0, sizeof g_ph.rm);
        memset(g_ph.fm, 0, sizeof g_ph.fm);
        memset(g_ph.f_d, 0, sizeof g_ph.f_d);
        memset(g_ph.bm, 0, sizeof g_ph.bm);
        g_ph.cls = 0;
    }
    if (top) g_draw_marks[DM_RENDER] = g_ph.at[0];
    g_draw_depth++;
    const char* outer_why = g_skip_why;
    u64 outer_hash = g_draw_pipe_hash;
    g_skip_why = NULL;
    g_draw_pipe_hash = 0;
    if (!top || !cont_draw(ds, dc, o)) {
        render_draw_main(ds, dc, o, texture);
        if (top) g_cont.shadow = 0; /* a draw that came to no draw command compares nothing */
    }
    g_draw_depth--;
    const u64 ended = top ? ph_now() : 0;
    if (top) g_draw_marks[DM_MAIN_DONE] = ended;
    if (top && g_ph.at[1] && g_ph.at[2]) { /* a draw that came to its binds */
        const int c = g_ph.cls;
        g_ph.n[c]++;
        g_ph.resolve[c] += g_ph.at[1] - g_ph.at[0];
        g_ph.setup[c] += g_ph.at[2] - g_ph.at[1];
        g_ph.binds[c] += ended - g_ph.at[2];
        if (!c && g_ph.rm[0] && g_ph.rm[1] && g_ph.rm[2] && g_ph.rm[3]) {
            g_ph.rn++;
            g_ph.rsum[0] += g_ph.rm[0] - g_ph.at[0];
            for (int k = 1; k < 4; k++) g_ph.rsum[k] += g_ph.rm[k] - g_ph.rm[k - 1];
            g_ph.rsum[4] += g_ph.at[1] - g_ph.rm[3];
            if (g_ph.fm[0] && g_ph.fm[1] && g_ph.fm[2]) {
                g_ph.fsum[0] += g_ph.fm[0] - g_ph.at[0];
                g_ph.fsum[1] += g_ph.fm[1] - g_ph.fm[0];
                g_ph.fsum[2] += g_ph.fm[2] - g_ph.fm[1];
                g_ph.fsum[3] += g_ph.rm[0] - g_ph.fm[2];
                for (int k = 0; k < 4; k++) g_ph.f_sum[k] += g_ph.f_d[k];
            }
        }
        if (!c && g_ph.bm[0] && g_ph.bm[1] && g_ph.bm[2] && g_ph.bm[3]) {
            g_ph.bn++;
            g_ph.bsum[0] += g_ph.bm[0] - g_ph.at[2];
            for (int k = 1; k < 4; k++) g_ph.bsum[k] += g_ph.bm[k] - g_ph.bm[k - 1];
            g_ph.bsum[4] += ended - g_ph.bm[3];
        }
        if (!c && g_ph.m_vb && g_ph.m_st && g_ph.m_sets) {
            g_ph.nparts++;
            g_ph.vb += g_ph.m_vb - g_ph.at[1];
            g_ph.st += g_ph.m_st - g_ph.m_vb;
            g_ph.sets += g_ph.m_sets - g_ph.m_st;
            g_ph.rest += g_ph.at[2] - g_ph.m_sets;
        }
    }
    const char* why = g_skip_why;
    if (pipe_hash) *pipe_hash = g_draw_pipe_hash;
    g_skip_why = outer_why;
    g_draw_pipe_hash = outer_hash;
    g_vk_drawing = was;
    g_setup_restarts = 0;
    return why;
}
void vk_render_draw(const DsState* ds, const DrawCall* dc, DrawOwner* o) {
    SNX_ZONE_V(z, "vk: draw", dc->count);
    const u8 heaps_off = g_vk.heaps_off[t_rc];
    u64 pipe_hash = 0;
    const char* why = render_draw(ds, dc, o, NULL, &pipe_hash);
    g_draw_marks[DM_RENDER_DONE] = DRAW_MARK();
    g_vk.heaps_off[t_rc] = heaps_off;
#if defined(SNX_TRACY)
    SNX_ZONE_TEXT(z, "n=%u inst=%u topo=%u pipe=%016llx%s%s", dc->count, dc->instances, dc->topology,
                  (unsigned long long)pipe_hash, why ? " skipped: " : "", why ? why : "");
#endif
    if (why) SNX_PLOT("vk pipe draw skipped", 1);
    SNX_ZONE_END(z);
}
/* each binding's buffer of the draw's vertex plan pl into vbuf, voff and vsize (33 each): all of them prefetched first
   (vk_buf_prefetch), then looked up. fetch: the vertex program fetches its own attributes. fixed: each stream binds
   whole, whatever the draw's vertices and instances. 0 where one can't be bound: skip names it */
static int draw_vbufs(const DsState* ds, const DrawCall* dc, const VertexPlan* pl, int fetch, int indexed, u32 first,
                      u32 count, u32 base_vertex, u32 base_instance, u32 instances, int skip, u64 c1_in, VkBuffer* vbuf,
                      VkDeviceSize* voff, VkDeviceSize* vsize, int* fixed) {
    struct {
        u64 gva, len;
        u32 b, base, s; /* s: the stream */
    } vq[33];
    u32 nvq = 0;
    /* each stream up to the last vertex or instance the draw reads, rather than to its limit, where the limit is far:
       a ring the game streams vertices through. A stream of VB_WHOLE bytes or less binds whole: a miss copies no more
       than the rounding below can, and an indexed draw then needs no scan of its indices for the last vertex, which
       was a quarter of one game's vertex buffer setup. The scan runs once, for the first stream that is larger */
    u64 last_vertex = ~0ull;
    *fixed = 1;
    int last_known = !pl->vi.nbind || dc->indirect;
    u64 last_instance = dc->indirect ? ~0ull : (u64)base_instance + instances - 1;
    for (u32 v = 0; v < pl->vi.nbind; v++) {
        if (pl->key[v] == ~0u || pl->key[v] == ~1u) {
            /* the constants: staging that fails skips the draw (it once drew without the attributes) */
            if (!frame_consts(&vbuf[v], &voff[v])) {
                if (skip) draw_skip("constant staging could not be made");
                return 0;
            }
            int zero = pl->key[v] == ~1u;
            voff[v] += zero ? 48 : 16;
            vsize[v] = zero ? 16 : 32; /* typed zero, or float/integer defaults */
            continue;
        }
        u32 sbuf = pl->key[v] & 31;
        /* up to a power of two of the bytes it reads: the cache keeps a range by its length, and draws of a mesh's parts
           that end at different vertices then share a few ranges, not one each */
        u64 limit = stream_len(&ds->vbuf, sbuf), len = limit;
        u64 gstride = pl->guest_stride[v] ? pl->guest_stride[v] : pl->stride[v];
        if (!last_known && !pl->vi.bind[v].divisor && limit > VB_WHOLE) {
            last_vertex = draw_last_vertex(dc->inline_indices, &ds->index, indexed, first, count, base_vertex);
            last_known = 1;
        }
        u64 last = pl->vi.bind[v].divisor ? last_instance : limit > VB_WHOLE ? last_vertex : ~0ull;
        if (!pl->vi.bind[v].divisor && limit > VB_WHOLE)
            *fixed = 0;
        else if (pl->vi.bind[v].divisor && *fixed == 1)
            *fixed = 2;
        if (last != ~0ull && gstride && last < len / gstride) {
            u64 need = (last + 1) * gstride, up = 4096;
            while (up < need) up <<= 1;
            if (up < len) len = up;
        }
        if (len > (64u << 20)) len = 64u << 20;
        /* Overlapping records can need the attribute's tail beyond a stride,
           but never beyond the guest binding's inclusive limit. */
        len += pl->pad[v] < limit - len ? pl->pad[v] : limit - len;
        u32 base = pl->key[v] >> 5;
        if (base >= len) {
            if (!frame_consts(&vbuf[v], &voff[v])) {
                if (skip) draw_skip("constant staging could not be made");
                return 0;
            }
            voff[v] += 48;
            vsize[v] = 0;
            continue;
        }
        vq[nvq].gva = stream_start(&ds->vbuf, sbuf);
        vq[nvq].len = len;
        vq[nvq].b = v;
        vq[nvq].base = base;
        vq[nvq].s = sbuf;
        nvq++;
    }
    if (buf_prefetch_used() && !slots_in_place(2)) { /* vin_slot_get reads in place */
        for (u32 q = 0; q < nvq; q++) vk_buf_prefetch(vq[q].gva, vq[q].len, 0);
        for (u32 q = 0; q < nvq; q++) vk_buf_prefetch(vq[q].gva, vq[q].len, 1);
    }
    const u64 c1 = nvq && g_draw_depth == 1 && !g_settings.draw_state_check ? (c1_in ? c1_in : c1_gen()) : 0;
    for (u32 q = 0; q < nvq; q++) {
        u32 b = vq[q].b;
        if (pl->guest_stride[b]) {
            if (!restride(vq[q].gva + vq[q].base, vq[q].len - vq[q].base, pl->guest_stride[b], (u32)pl->stride[b],
                          &vbuf[b], &voff[b], &vsize[b])) {
                if (skip) draw_skip("a vertex stream could not be restrided");
                return 0;
            }
            continue;
        }
        /* vertex formats have components of up to 4 bytes, which each attribute's address must be a multiple of. A
           program that fetches its own attributes loads the aligned words that hold them: its streams take the
           guest's 4-byte words around them, in the same pages, so that the word with a stream's last bytes is bound
           whole (the record's length stays the stream's own) */
        const u64 lead = fetch ? vq[q].gva & 3 : 0;
        const u64 gva = vq[q].gva - lead, glen = fetch ? ((vq[q].gva + vq[q].len + 3) & ~3ull) - gva : vq[q].len;
        const int slots = g_settings.draw_slots >= 2 && vk_uma_fast();
        const u32 sq = vq[q].s;
        if (!(slots ? vin_slot_get_c1(vq[q].b, gva,
                                      sq < 16 ? bind_hint(ds, ds->vbuf.addr[sq], ds->bind.cpu.vb[sq], ds->vbuf.size[sq], gva, glen)
                                              : 0,
                                      glen, 4, c1, &vbuf[vq[q].b], &voff[vq[q].b])
                    : vin_get_c1(gva, glen, 4, c1, &vbuf[vq[q].b], &voff[vq[q].b]))) {
            if (skip) draw_skip("a vertex buffer could not be bound");
            return 0;
        }
        voff[vq[q].b] += lead + vq[q].base;
        vsize[vq[q].b] = vq[q].len - vq[q].base;
    }
    return 1;
}
/* the draw's vertex input (with vertex_input_dynamic) and its vertex buffers, where they differ from the last draw's in
   this command buffer (g_dyn): render_draw_main's and cont_draw's */
static void vbufs_bind(VkCommandBuffer cb, const VertexPlan* pl, int fetch, int mesh, const VkBuffer* vbuf,
                       const VkDeviceSize* voff, const VkDeviceSize* vsize, int fresh) {
    static const VertexPlan no_vertices;
    if (g_vk.vertex_input_dynamic && !mesh) vertex_input_set(cb, fetch ? &no_vertices : pl, fresh);
    /* the strides: the layout's with dynamic vertex input, else dynamic state of their own where the device has it */
    /* bound again only where they differ from the last draw's in this command buffer: every draw bound them, and one
       game's draws bind the same streams as the draw before in most of them */
    const VkDeviceSize* strides = !g_vk.vertex_input_dynamic && g_vk.has_dynamic_stride ? pl->stride : NULL;
    const u32 nvb = fetch ? 0 : pl->vi.nbind; /* a program that fetches its attributes binds no vertex buffers */
    if (nvb && (fresh || g_dyn[t_rc].vb_n != nvb || (strides != NULL) != g_dyn[t_rc].vb_strided ||
                memcmp(g_dyn[t_rc].vb_buf, vbuf, nvb * sizeof *vbuf) || memcmp(g_dyn[t_rc].vb_off, voff, nvb * sizeof *voff) ||
                memcmp(g_dyn[t_rc].vb_size, vsize, nvb * sizeof *vsize) ||
                (strides && memcmp(g_dyn[t_rc].vb_stride, strides, nvb * sizeof *strides)))) {
        rec_CmdBindVertexBuffers2(cb, 0, nvb, vbuf, voff, vsize, strides);
        g_dyn[t_rc].vb_n = nvb;
        g_dyn[t_rc].vb_strided = strides != NULL;
        memcpy(g_dyn[t_rc].vb_buf, vbuf, nvb * sizeof *vbuf);
        memcpy(g_dyn[t_rc].vb_off, voff, nvb * sizeof *voff);
        memcpy(g_dyn[t_rc].vb_size, vsize, nvb * sizeof *vsize);
        if (strides) memcpy(g_dyn[t_rc].vb_stride, strides, nvb * sizeof *strides);
    }
}
/* the push words of the dynamic state and the viewports, PC_DYNAMIC_WORDS of them: the depth mode (snx_vp.y) for the
   vertex stage, 0 too where the device makes the range of -1 to 1 (VK_DYN_PR_DEPTH_RANGE). With the viewport transform
   off, the viewport's width and height (window_size), which the last stage before rasterization takes the position's
   pixels to clip space by (SNX_SH_WINDOW_XY). The alpha test's reference (its function is the pipeline's,
   vk_pipe_fs_spec), and the surface clip's height, which the fragment's y counts up from in a lower-left window
   (shader/emit_io.c's shader_frag_y_origin) */
static const u8 g_pc_dynamic[] = {1, 3, 6, 11};
#define PC_DYNAMIC_WORDS (sizeof g_pc_dynamic)
static void pc_dynamic(const DsState* ds, float* pc) {
    pc[1] = ds->dyn.depth_mode || (g_vk.dyn_pr & VK_DYN_PR_DEPTH_RANGE) ? 0.0f : 1.0f;
    u32 window_w = 0, window_h = 0;
    if (!ds->vp.transform_on) window_size(&ds->dyn, &window_w, &window_h);
    const u32 window_words = window_w | window_h << 16;
    memcpy(&pc[3], &window_words, sizeof(u32));
    memcpy(&pc[6], &ds->dyn.alpha_ref, 4);
    memcpy(&pc[11], &ds->dyn.clip_height, sizeof(u32));
}
/* the draw's viewports, scissors and the dynamic state of its raster, depth and stencil, where they differ from the
   last draw's in this command buffer (g_dyn): render_draw_main's, and a continuation draw's (cont_draw). viewport: the
   viewports set, GUEST_VIEWPORTS of them */
typedef struct {
    VkPrimitiveTopology topo;
    u32 writes_viewport, polygon;
    int restart, indexed, mesh, edges, late_depth, after_vs, fs_depth;
    Surf* zt;
} DrawDyn;
static void draw_dynamic(VkCommandBuffer cb, const DsState* ds, const DrawCall* dc, const DrawDyn* d, int fresh,
                         VkViewport* viewport) {
    u32 viewports = d->writes_viewport ? GUEST_VIEWPORTS : 1;
    /* Empty viewports still run pre-raster stages and transform feedback. The zero scissor below suppresses pixels. */
    VkRect2D scissor[GUEST_VIEWPORTS];
    u32 sub = g_vk.props.limits.viewportSubPixelBits < g_vk.props.limits.subPixelPrecisionBits
                  ? g_vk.props.limits.viewportSubPixelBits
                  : g_vk.props.limits.subPixelPrecisionBits; /* the points' nudge below */
    for (u32 i = 0; i < viewports; i++) {
        viewport[i] = vk_viewport_from(&ds->dyn, &ds->vp, i);
        if (ds->vp.transform_on && vk_viewport_swizzle_drawn(&ds->vp, i) != (ds->vp.swizzle[i] & DS_SWIZZLE_MASK))
            LOG_LIMIT(4,
                      "vulkan: viewport %u asks for the coordinate swizzle %04x and draws with %04x: a swizzle other "
                      "than NegativeY is applied only as viewport 0's (%04x), to every viewport\n",
                      i, ds->vp.swizzle[i] & DS_SWIZZLE_MASK, vk_viewport_swizzle_drawn(&ds->vp, i),
                      ds->vp.swizzle[0] & DS_SWIZZLE_MASK);
        /* A point a pixel wide covers the pixel its window position falls in on the console (OpenGL's aliased point
           rule), so one exactly on a pixel border goes to the pixel after it. Vulkan covers the pixels whose center is
           in the point's square, and leaves a center on its edge to the device: RADV takes the pixel before. One game
           projects a cube map onto spherical harmonics by drawing every sample as a point at the middle of an 8x8
           target, window (4, 4), and reads texel (4, 4) back on the CPU: its ambient light came out zero, and rooms
           lit by it black. Points move up the guest's window axes (down a lower-left window's y) by 1/128 pixel, too
           little to see, or by a step of the coarser of the device's viewport and rasterizer subpixel grids when that
           is larger (Vulkan only requires 4 bits of the rasterizer's and none of the viewport's): a smaller move
           rounds away. Not at all on a viewport without subpixel bits. Only in the modes that game draws them in,
           the OpenGL point center (0x597) and half-integer pixel centers (0x649): the others' rules aren't known */
        if (d->topo == VK_PRIMITIVE_TOPOLOGY_POINT_LIST && !d->after_vs && ds->dyn.point_nudge && sub) {
            float e = vk_scf(1.0f / (float)(1u << (sub < 7 ? sub : 7)));
            viewport[i].x += e;
            viewport[i].y += (ds->dyn.window_origin & DS_ORIGIN_LOWER_LEFT) ? -e : e;
        }
        /* the scene's jitter a hook module's upscale asked for (vk.h, g_vk_jitter): the draws that test depth, with a
           viewport of the render size, into the depth image given or another one of its size */
        float jw = viewport[i].width - (float)g_vk_jitter.size[0];
        float jh = (viewport[i].height < 0 ? -viewport[i].height : viewport[i].height) - (float)g_vk_jitter.size[1];
        if (g_vk_jitter.on && g_rp[t_rc].zt &&
            (g_rp[t_rc].zt->img == g_vk_jitter.depth ||
             (g_rp[t_rc].zt->sw == g_vk_jitter.dsize[0] && g_rp[t_rc].zt->sh == g_vk_jitter.dsize[1])) &&
            ds->dyn.depth_test && jw > -1.0f && jw < 1.0f && jh > -1.0f && jh < 1.0f) {
            viewport[i].x += g_vk_jitter.px[0];
            viewport[i].y += g_vk_jitter.px[1];
        }
        int area = viewport[i].width > 0 && viewport[i].height != 0;
        if (!area) /* An empty guest viewport clips everything. Vulkan still needs a valid transform. */
            viewport[i] = (VkViewport){0, 0, 1, 1, 0, 1};
        VkRect2D sc = {{0, 0}, area ? g_rp[t_rc].ext : (VkExtent2D){0, 0}};
        if (area && (ds->vp.scissor_on >> i & 1)) {
            u32 xs = ds->vp.scissor_x[i], ys = ds->vp.scissor_y[i];
            i32 x0 = (i32)vk_scf(xs & 0xFFFF), x1 = (i32)vk_scf(xs >> 16);
            i32 y0 = (i32)vk_scf(ys & 0xFFFF), y1 = (i32)vk_scf(ys >> 16);
            if (ds->dyn.window_origin & DS_ORIGIN_LOWER_LEFT) {
                i32 clip_height = (i32)vk_scf((float)ds->dyn.clip_height);
                i32 old_y0 = y0;
                y0 = clip_height - y1;
                y1 = clip_height - old_y0;
            }
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 > (i32)g_rp[t_rc].ext.width) x1 = (i32)g_rp[t_rc].ext.width;
            if (y1 > (i32)g_rp[t_rc].ext.height) y1 = (i32)g_rp[t_rc].ext.height;
            sc = x1 > x0 && y1 > y0 ? (VkRect2D){{x0, y0}, {(u32)(x1 - x0), (u32)(y1 - y0)}}
                                    : (VkRect2D){{0, 0}, {0, 0}};
        }
        scissor[i] = sc;
    }
    if (fresh || g_dyn[t_rc].viewports != viewports || memcmp(g_dyn[t_rc].vp, viewport, viewports * sizeof *viewport)) {
        memcpy(g_dyn[t_rc].vp, viewport, viewports * sizeof *viewport);
        rec_CmdSetViewportWithCount(cb, viewports, viewport);
    }
    if (fresh || g_dyn[t_rc].viewports != viewports || memcmp(g_dyn[t_rc].sc, scissor, viewports * sizeof *scissor)) {
        memcpy(g_dyn[t_rc].sc, scissor, viewports * sizeof *scissor);
        rec_CmdSetScissorWithCount(cb, viewports, scissor);
    }
    g_dyn[t_rc].viewports = viewports;
    /* The console clamps a fragment's depth to the viewport's clip range (SET_VIEWPORT_CLIP_MIN_Z and MAX_Z), which
       need not be the transform's minDepth to maxDepth: NVK, which drives the same registers, turns the clamp off on
       these GPUs by setting that range to -inf..inf. Where the clip control forces 0 to 1 (its bit 0, deko3d's clamp
       off) the range is that. Vulkan's range is one for every viewport: viewport 0's */
    if (g_vk.has_depth_clamp_range) {
        float zn = ds->rkey.depth_zero_one ? 0.0f : ds->vp.z_near[0],
              zf = ds->rkey.depth_zero_one ? 1.0f : ds->vp.z_far[0];
        VkDepthClampRangeEXT range = {zn < zf ? zn : zf, zn < zf ? zf : zn};
        int numbers = zn == zn && zf == zf;
        if (!g_vk.has_depth_range_unrestricted) {
            range.minDepthClamp = range.minDepthClamp < 0 ? 0 : range.minDepthClamp > 1 ? 1 : range.minDepthClamp;
            range.maxDepthClamp = range.maxDepthClamp < 0 ? 0 : range.maxDepthClamp > 1 ? 1 : range.maxDepthClamp;
        }
        if (!numbers) range = (VkDepthClampRangeEXT){0, 0}; /* the viewport's range: the mode below says so */
        if (!ds->rkey.depth_zero_one && viewports > 1 && (ds->vp.z_near[1] != zn || ds->vp.z_far[1] != zf))
            LOG_LIMIT(1,
                      "vulkan: viewport 1 clamps depth to %g..%g and viewport 0 to %g..%g: every viewport takes 0's\n",
                      (double)ds->vp.z_near[1], (double)ds->vp.z_far[1], (double)zn, (double)zf);
        DYNV(clamp_range, range,
             rec_CmdSetDepthClampRangeEXT(
                 cb, numbers ? VK_DEPTH_CLAMP_MODE_USER_DEFINED_RANGE_EXT : VK_DEPTH_CLAMP_MODE_VIEWPORT_RANGE_EXT,
                 &range));
    }
    /* Triangle facing has its own window-origin control, independent of viewport scale and swizzle. */
    {
        VkCullModeFlags cull = ds->dyn.cull;
        VkFrontFace front = vk_render_front_face(&ds->dyn);
        u32 prim_restart = d->restart && (d->indexed == 1 || d->indexed == 3);
        DYN(cull, cull, rec_CmdSetCullMode(cb, cull));
        DYN(front, front, rec_CmdSetFrontFace(cb, front));
        if (!d->mesh) {
            DYN(topo, d->topo, rec_CmdSetPrimitiveTopology(cb, d->topo));
            DYN(restart, prim_restart, rec_CmdSetPrimitiveRestartEnable(cb, prim_restart));
        }
        /* RASTERIZE_ENABLE (0xDF) off discards the primitives, after a capture or the vertex program's stores. One game
           draws points whose vertex program only stores to memory and writes no position: rasterized, they all lit
           the pixel in the middle of the screen. A channel starts with it on (reset_3d, as Eden's register defaults)
           (1 off, 2 on: 0 is a new command buffer's) */
        u32 discard = ds->dyn.discard ? 2 : 1;
        DYN(discard, discard, rec_CmdSetRasterizerDiscardEnable(cb, discard == 2));
    }
    {
        float lw = ds->dyn.line_width;
        lw = g_vk.feat.wideLines && lw > 0 && lw < 64 ? lw : 1.0f;
        DYNV(lw, lw, rec_CmdSetLineWidth(cb, lw));
    }
    /* depth bias: enabled per polygon mode (the key's, as the device draws it), and off for a list of lines or points
       made of polygons, which Vulkan biases only as polygons (draw_edges logs it); its values are ds_depth_bias's */
    {
        u32 bias_on = !d->edges && ds->dyn.bias_on >> (d->polygon == VK_POLYGON_MODE_POINT  ? 0
                                                    : d->polygon == VK_POLYGON_MODE_LINE ? 1
                                                                                         : 2) &
                                    1;
        DYN(bias_on, bias_on, rec_CmdSetDepthBiasEnable(cb, bias_on));
        if (ds->rkey.depth_pixel_clamp && !ds->rkey.depth_no_clip) {
            g_vk_depth_apart_draws++;
            if (bias_on || d->fs_depth) g_vk_depth_apart_moved++;
        }
    }
    {
        float bias[3];
        ds_depth_bias(&ds->dyn, g_vk_scale, bias);
        if (!g_vk.feat.depthBiasClamp) bias[1] = 0.0f;
        DYNV(bias, bias, rec_CmdSetDepthBias(cb, bias[0], bias[1], bias[2]));
    }
    DYNV(bc, ds->dyn.blend_const, rec_CmdSetBlendConstants(cb, ds->dyn.blend_const));
    /* depth and stencil */
    {
        u32 dt = !d->late_depth && d->zt && ds->dyn.depth_test, dw = !d->late_depth && d->zt && ds->dyn.depth_write;
        VkCompareOp dcmp = ds->dyn.depth_cmp;
        DYN(dt, dt, rec_CmdSetDepthTestEnable(cb, dt));
        DYN(dw, dw, rec_CmdSetDepthWriteEnable(cb, dw));
        DYN(dcmp, dcmp, rec_CmdSetDepthCompareOp(cb, dcmp));
        u32 bounds_on = !d->late_depth && d->zt && g_vk.feat.depthBounds && (dc->state_flags & DS_DRAW_DEPTH_BOUNDS);
        if (!d->late_depth && d->zt && (dc->state_flags & DS_DRAW_DEPTH_BOUNDS) && !g_vk.feat.depthBounds)
            LOG_LIMIT(1, "vulkan: depth bounds requested but unavailable on this device\n");
        float bounds[2] = {0, 1};
        if (bounds_on) {
            bounds[0] = dc->depth_bounds[0];
            bounds[1] = dc->depth_bounds[1];
            for (u32 i = 0; i < 2; i++) bounds[i] = bounds[i] > 1 ? 1 : bounds[i] >= 0 ? bounds[i] : 0;
        }
        DYN(dbounds, bounds_on, rec_CmdSetDepthBoundsTestEnable(cb, bounds_on));
        DYNV(depth_bounds, bounds, rec_CmdSetDepthBounds(cb, bounds[0], bounds[1]));
    }
    int stencil = !d->late_depth && d->zt && d->zt->f.stencil && ds->dyn.stencil_test;
    DYN(st, (u32)stencil, rec_CmdSetStencilTestEnable(cb, stencil));
    {
        /* per face: fail, pass and depth fail operations (vkCmdSetStencilOp's order), the compare op, reference,
           compare and write masks */
        u32 sf[7] = {ds->dyn.face[0].fail, ds->dyn.face[0].pass,  ds->dyn.face[0].zfail, ds->dyn.face[0].cmp,
                     ds->dyn.face[0].ref,  ds->dyn.face[0].cmask, ds->dyn.face[0].wmask};
        u32 sb[7] = {ds->dyn.face[1].fail, ds->dyn.face[1].pass,  ds->dyn.face[1].zfail, ds->dyn.face[1].cmp,
                     ds->dyn.face[1].ref,  ds->dyn.face[1].cmask, ds->dyn.face[1].wmask};
        DYNV(sfront, sf,
             (rec_CmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_BIT, sf[0], sf[1], sf[2], sf[3]),
              rec_CmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_BIT, sf[4]),
              rec_CmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_BIT, sf[5]),
              rec_CmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_BIT, sf[6])));
        DYNV(sback, sb,
             (rec_CmdSetStencilOp(cb, VK_STENCIL_FACE_BACK_BIT, sb[0], sb[1], sb[2], sb[3]),
              rec_CmdSetStencilReference(cb, VK_STENCIL_FACE_BACK_BIT, sb[4]),
              rec_CmdSetStencilCompareMask(cb, VK_STENCIL_FACE_BACK_BIT, sb[5]),
              rec_CmdSetStencilWriteMask(cb, VK_STENCIL_FACE_BACK_BIT, sb[6])));
    }
}
static void render_draw_main(const DsState* ds, const DrawCall* dc, DrawOwner* o, const DrawTexture* texture) {
    if (g_draw_depth == 1) g_ph.fm[0] = ph_now();
    /* use: the kept resolve this draw takes (restored), compare: the one it compares with its own resolve
       (draw_state_check=1) */
    const DrawPrep* use = NULL;
    int restored = 0;
    const DrawPrep* compare = NULL;
    /* pure: no step of this resolve is one that keeps it from the next draw (kr_keep).
       kr_tried: the kept resolve was looked at, once a draw: a retry resolves in full */
    int pure = 1, kr_tried = 0;
    DrawCall normalized;
    if (dc->xfb_control) {
        normalized = *dc;
        normalized.indirect = dc->xfb_control;
        dc = &normalized;
    }
    int indexed = (int)dc->indexed;
    u32 topology = dc->topology, first = dc->first, count = dc->count, base_vertex = dc->base_vertex,
        base_instance = dc->base_instance, instances = dc->instances;
    /* the stages between the vertex and fragment programs and their sets */
    int bset_ok, b;
    VkSh *vs, *tcs, *tes, *gs, *between[3];
    VkDescriptorSet bset[3];
    if (g_draw_depth == 1) {
        cont_hist_flush();
        g_cont.valid = 0; /* this draw's own keeps one (cont_keep) */
    }
    if (!count || !instances) return;
    vk_frame_check(); /* a frame's checks and its periodic submits */
    g_mesh_first = VK_NULL_HANDLE; /* an indirect mesh draw's first group is this draw's (mesh_indirect) */
    g_mesh_payload = VK_NULL_HANDLE; /* and so is the compute-task path's buffer (sm86.h) */
    g_memh_draw[t_rc]++; /* and so are the handles from memory (memh_handle) */
    /* an Ounce's mesh draw: the mesh program reads the vertex stage's set and push constants and has bindings of its
       own, the task program the tessellation control stage's set (shader_vk_set) */
    int mesh = dc->mesh != 0, vs_bind = mesh ? DS_MESH : 0;
    if (mesh) pure = 0;
    if (mesh) {
        g_vk_mesh_draws++;
        /* an indirect one of one record of two words (mesh_indirect), not the 3D form's x y z or a multi-draw's */
        if ((dc->indirect && (dc->stride != 8 || dc->indirect_count || dc->draw_count > 1)) ||
            count > g_vk.mesh_groups_max) {
            if (g_vk.has_mesh)
                LOG_LIMIT(1, "vulkan: %s (skipped)\n",
                          dc->indirect ? "an indirect mesh draw of the 3D form, or of several records"
                                       : "a mesh draw of more workgroups than this GPU launches");
            draw_skip(dc->indirect ? "an indirect mesh draw of the 3D form, or of several records"
                                   : "a mesh draw of more workgroups than this GPU launches");
            return;
        }
    }
    /* read each draw: a test turns them on and off */
    int check = g_settings.draw_state_check != 0;
    if (check && !g_draw[t_rc].told) {
        g_draw[t_rc].told = 1;
        LOG("vulkan: draw_state_check=1: draws that keep an earlier draw's shaders and pipeline make them again to "
            "compare\n");
    }
    /* the draw's path, as draw_shaders' mesh argument: a mesh draw is 1, and 2 more where its task program is a
       compute dispatch (g_vk.mesh_task_compute, sm86.h), which a direct draw and an indirect one both take */
    int mesh_path = mesh;
    if (mesh && g_vk.mesh_task_compute && ds->prog.task && ds->prog.mesh_key.has_task &&
        (ds->prog.mesh_key.task_payload || ds->prog.mesh_key.mesh_payload))
        mesh_path |= 2;
    /* a direct draw's task workgroups, cut to the buffer's slots; an indirect one's are the GPU's record's */
    u32 task_groups = mesh_path & 2 && !dc->indirect ? count : 0;
    u32 initial_first = first, initial_count = count, draw_topo = topology;
    int retries = 0, initial_indexed = indexed, predraw_refused = 0;
retry:
    restored = 0; /* a retry resolves in full: no kept resolve is put back over it */
    vk_buf_writable_abort();
    indexed = initial_indexed;
    first = initial_first;
    count = initial_count;
    u64 setup_frame = vk_submit_number();
    g_setup_restarts = 1;
    u32 epoch = vk_ww_epoch();
    if (epoch != g_stats.epoch) {
        g_stats.epoch = epoch;
        g_stats.n.epochs++;
    }
    /* kept: the state an earlier draw made (entry found, ke) holds for this one, as far as each check below tells. Each
       part is made here when it doesn't (and when draw_state_check compares). Only draws of the guest's own state look,
       and only they keep what they made: a draw of a texture, a capture's slices and a save draw draw other state,
       which a later draw of the same bytes must not take */
    int capture = g_capture_draw.images != NULL, own = !texture && !capture && !g_predraw[t_rc].phase;
    if (!own) pure = 0;
    DrawKey key;
    int have_key = 0;
    const u32 last0 = g_draw[t_rc].last; /* the last draw's entry, which the kept resolve is of */
    if (g_draw_depth == 1) g_ph.fm[1] = ph_now(), g_ph.in_find = g_settings.draw_timing;
    /* the continuation try's find of this draw, else its own */
    const int reuse = own && !check && !mesh_path && g_cont_find.serial == g_vk_drawing && g_cont_find.ds == ds &&
                      g_cont_find.topology == draw_topo && g_cont_find.epoch == epoch;
    g_cont_find.serial = 0; /* once: a retry finds again */
    if (reuse) {
        have_key = g_cont_find.have;
        if (have_key) key = g_cont_find.key;
        g_vk_finds_reused++;
    }
    u32 found = reuse ? g_cont_find.found : own ? draw_find(ds, draw_topo, mesh_path, epoch, check, &key, &have_key) : 0;
    if (g_draw_depth == 1) g_ph.fm[2] = ph_now(), g_ph.in_find = 0;
    DrawKept* ke = found ? &g_draw[t_rc].e[found] : NULL;
    int kept = found != 0;
    /* the last draw's resolve, where it holds for this draw: taken, or compared with this resolve
       (draw_state_check=1). Else none is the draw before's past this draw until its own resolve ends */
    if (own && !restored && !compare && !kr_tried && g_draw_depth == 1) {
        kr_tried = 1;
        KeptResolve* const kr = kr_find(ds, dc, found, ke);
        if (kr) {
            if (check) { /* a copy: this draw's own resolve is kept in its place at the end */
                g_kr_cmp = kr->p;
                compare = &g_kr_cmp;
                g_kr_stats.checked++;
            } else {
                g_kr_stats.taken++;
                kr->used = ++g_kr[t_rc].use;
                g_kr[t_rc].cur = (u32)(kr - g_kr[t_rc].e);
                g_kr[t_rc].cur_valid = 1;
                use = &kr->p;
                restored = 1;
                goto resolved;
            }
        } else
            g_kr[t_rc].cur_valid = 0;
    }
    if (g_draw_depth == 1) g_ph.rm[0] = ph_now();
    if (!kept) pure = 0;
    if (!kept && g_draw_depth == 1) g_bp.miss = 1;
    if (kept && check) g_vk_draw_checked++;
    DrawShaders sh;
    if (kept) sh = ke->sh;
    if (!kept || check) {
        DrawShaders made = {0};
        int shaders_ok;
        if (texture) {
            made.vs = vk_draw_texture_vertex();
            made.fs0 = vk_draw_texture_fragment(0, 0, 0, 0, 0, 0);
            made.topology = 5;
            rt_int_targets(&ds->tgt, &made.rt_int, &made.rt_sint);
            shaders_ok = made.vs && made.fs0;
        } else
            shaders_ok = draw_shaders(ds, draw_topo, mesh_path, &made);
        if (!shaders_ok) {
            if (kept) {
                draw_differs("shaders");
                draw_drop(found);
            }
            draw_skip("the shaders could not be made");
            return;
        }
        if (kept && !draw_shaders_same(&made, &sh)) {
            draw_differs("shaders");
            kept = 0;
        }
        sh = made;
    }
    topology = sh.topology;
    vs = sh.vs;
    tcs = sh.tcs;
    tes = sh.tes;
    gs = sh.gs;
    int xfb_on = sh.xfb_on;
    /* the draw as a list of lines or points made of its primitives (draw_edges), points for the polygon mode Point:
       until edge_indices finds the CPU can't make it, which draws its topology */
    int edges = !texture && !capture && draw_edges(ds, dc, &sh),
        points = ds->rkey.polygon == DS_POLYGON_POINT && topology != 2;
    if (edges) pure = 0;
    /* the fragment shader's variant, keyed on its textures each draw: they are resolved for stage_set anyway. fres is
       filled for the fragment program's textures (each resolved, have set), and read only for them: a clear of all
       SH_MAXTEX (10 KiB) and a check of all of them against each target were per draw */
    TexRes fres[SH_MAXTEX], vres[SH_MAXTEX];
    TexRes* res = fres; /* the variant's slots, as stage_set reads them */
    VkSh* last = gs ? gs : tes ? tes : vs;
    Surf* rt[8];
    Surf* zt;
    u32 n;
    if (g_draw_depth == 1) g_ph.rm[1] = ph_now();
    read_targets(ds, rt, &zt, &n);
    const DsSurf* requested_depth = &ds->tgt.depth;
    if (!zt && requested_depth->gva && requested_depth->width && requested_depth->height &&
        (ds->dyn.depth_test || ds->dyn.depth_write || ds->dyn.stencil_test ||
         (dc->state_flags & DS_DRAW_DEPTH_BOUNDS))) {
        pure = 0;
        LOG_LIMIT(4, "vulkan: a required depth/stencil target is unavailable, draw skipped\n");
        draw_skip("a required depth/stencil target is unavailable");
        return;
    }
    int alpha_integer = n && rt[0] && rt[0]->f.is_int; /* retain the guest primary type before capture's float scratch */
    int late_depth = 0;
    u32 ratio_one_flags = 0;
    if (dc->raster_samples) pure = 0;
    if (dc->raster_samples) {
        u32 color_samples = 0;
        int same = 1;
        for (u32 i = 0; i < n; i++)
            if (rt[i]) {
                u32 samples = vk_surf_samples(rt[i]);
                if (color_samples && samples != color_samples) same = 0;
                color_samples = samples;
            }
        VkCoverage equal;
        if (same && color_samples == dc->raster_samples &&
            vk_coverage_key(&equal, dc, color_samples, n, zt ? (u32)vk_surf_samples(zt) : 0,
                             g_vk.has_mixed_samples, g_vk.props.limits.framebufferNoAttachmentsSampleCounts) &&
            equal.table_enable)
            ratio_one_flags = shader_coverage_r1_flags(equal.mode, equal.table[0]);
        if (ratio_one_flags && !g_vk_preserve_infnan) {
            LOG_LIMIT(4, "vulkan: ratio-one modulation needs signed-zero/infinity/NaN preservation\n");
            draw_skip("ratio-one modulation needs signed-zero/NaN preservation");
            return;
        }
    }
    if (capture) {
        u32 colors = g_capture_draw.images->mixed_count ? g_capture_draw.images->mixed_count : 1;
        for (u32 i = 0; i < colors; i++) rt[i] = vk_capture_mixed_source(g_capture_draw.images, i);
        rt[colors] = &g_capture_draw.images->valid;
        n = colors + 1;
    }
    /* the save attachments of a feedback draw drawn two times, after the guest's slots (predraw_run). An ordinary draw
       of the same pass keeps them, with nothing written to them, so the pass doesn't end for it */
    if (g_predraw[t_rc].phase) {
        for (u32 s = 0; s < g_predraw[t_rc].sets; s++)
            for (u32 k = 0; k < g_predraw[t_rc].n; k++) {
                u32 j = g_predraw[t_rc].slot[s][k];
                rt[j] = g_predraw[t_rc].save[s][k];
                if (j + 1 > n) n = j + 1;
            }
    } else if (!capture && !texture && g_rp[t_rc].open) {
        /* the open pass differs from these targets only by save attachments in slots they leave empty */
        int keep = 0;
        for (u32 j = 0; j < DS_TARGETS_MAX; j++)
            if (g_rp[t_rc].rt[j] != rt[j]) {
                if (rt[j] || !g_rp[t_rc].rt[j] || !g_rp[t_rc].rt[j]->predraw) {
                    keep = 0;
                    break;
                }
                keep = 1;
            }
        if (keep) pure = 0;
        if (keep) {
            for (u32 j = 0; j < DS_TARGETS_MAX; j++)
                if (!rt[j]) rt[j] = g_rp[t_rc].rt[j];
            if (g_rp[t_rc].n > n) n = g_rp[t_rc].n;
        }
    }
    int saves = 0;
    for (u32 i = 0; i < n; i++)
        if (rt[i] && rt[i]->predraw) saves = 1;
    if (saves) kept = 0;
    u32 to_color = 0, shader_to_color = 0;
    if (saves) pure = 0;
    if (dc->multisample_flags & DS_MS_COVERAGE_TO_COLOR) pure = 0;
    if (dc->advanced_blend[0]) pure = 0;
    if (dc->multisample_flags & DS_MS_COVERAGE_TO_COLOR) {
        u32 location = dc->coverage_to_color_output;
        int valid = location < n && rt[location] && rt[location]->f.is_int &&
                    (rt[location]->f.vk == VK_FORMAT_R8_UINT || rt[location]->f.vk == VK_FORMAT_R8_SINT ||
                     rt[location]->f.vk == VK_FORMAT_R16_UINT || rt[location]->f.vk == VK_FORMAT_R16_SINT ||
                     rt[location]->f.vk == VK_FORMAT_R32_UINT || rt[location]->f.vk == VK_FORMAT_R32_SINT);
        /* Other formats leave coverage-to-color disabled. */
        if (valid && (ds->blend.mask[location] & 1)) {
            /* SampleMask is per invocation. With one raster sample its nonzero value is the whole pixel mask,
               even if the host splits invocations. Multiple samples still need the ordered capture union. */
            int single_sample = dc->raster_samples <= 1 && (!zt || !zt->msaa);
            for (u32 i = 0; i < n; i++)
                if (rt[i] && rt[i]->msaa) single_sample = 0;
            int post_depth_safe = single_sample && g_vk.has_post_depth_coverage && sh.fs0 &&
                                  !ds->rkey.alpha_to_coverage && !(sh.fs0->si.sph[19] & 3) &&
                                  ((!texture && ds->prog.early_z) ||
                                   (!sh.fs0->si.has_discard && !ds->dyn.alpha_test &&
                                    !sh.fs0->si.gbuf_wmask && !sh.fs0->si.nimg));
            if (g_vk.has_coverage_to_color)
                to_color = location + 1;
            else if (post_depth_safe)
                shader_to_color = SH_COVERAGE_TO_COLOR | location << SH_COVERAGE_OUTPUT_SHIFT | SH_BLEND_EARLY_TESTS;
            else if (!capture && !texture && n == 1 && location == 0 &&
                     late_depth_supported(ds, dc, o, &sh, last, rt[0], zt)) {
                late_depth = 1;
                shader_to_color = SH_COVERAGE_TO_COLOR;
            }
            else if (!capture) {
                if (!texture && location == 0 && n == 1 && !ds->blend.logic_op &&
                    capture_supported(&sh, ds, dc, 1) && capture_draw(ds, dc, o, rt[0], 0, 1, NULL, NULL)) return;
                LOG_LIMIT(4, "vulkan: coverage-to-color requires a native or ordered capture path for this draw\n");
                draw_skip("coverage-to-color needs a native or ordered capture path");
                return;
            } else {
                LOG_LIMIT(4, "vulkan: coverage-to-color needs native support or safe post-depth shader coverage\n");
                draw_skip("coverage-to-color needs native support or safe post-depth coverage");
                return;
            }
        }
    }
    u64 programmable_blend = 0;
    u32 programmable_flags = 0;
    VkAdvancedBlend native_blend = {0};
    DsBlend reduced_blend = ds->blend;
    int fixed_reduction = dc->advanced_blend[0] && nvn_blend_advanced(&reduced_blend, 0, dc->advanced_blend[0]);
    int any_advanced =
        dc->advanced_blend[0] && !capture && ds->blend.en[0] && !ds->blend.logic_op && n && rt[0] && !rt[0]->f.is_int;
    int only_first = 1;
    for (u32 i = 1; i < n; i++)
        if (rt[i] && ds->blend.mask[i]) only_first = 0;
    if (any_advanced && only_first)
        vk_advanced_blend_key(&native_blend, dc->advanced_blend[0], &g_vk.advanced_blend_caps, n, 0);
    int blend_early_safe = sh.fs0 &&
                           (ds->prog.early_z || (!sh.fs0->si.has_discard && !ds->dyn.alpha_test &&
                                                !sh.fs0->si.gbuf_wmask && !sh.fs0->si.nimg));
    int blend_shadow = any_advanced && only_first && !native_blend.operation && !fixed_reduction &&
                       !capture && !texture && n == 1 && !blend_early_safe &&
                       late_depth_supported(ds, dc, o, &sh, last, rt[0], zt);
    u32 blend_samples = rt[0] ? (u32)vk_surf_samples(rt[0]) : 1;
    if (any_advanced && only_first && !native_blend.operation && !fixed_reduction && g_vk.has_fragment_interlock &&
        g_vk.feat.fragmentStoresAndAtomics && g_vk.feat.shaderStorageImageReadWithoutFormat &&
        g_vk.feat.shaderStorageImageWriteWithoutFormat && (!zt || blend_early_safe || blend_shadow) &&
        (!ds->tgt.msaa || (g_vk.feat.shaderStorageImageMultisample && (!zt || g_vk.has_post_depth_coverage) &&
                           (g_vk.props.limits.framebufferNoAttachmentsSampleCounts & blend_samples))) &&
        !ds->rkey.alpha_to_coverage &&
        !ds->rkey.alpha_to_one && !dc->raster_samples && rt[0]->storage_capable && rt[0]->depth3d <= 1 &&
        sh.fs0 && !(sh.fs0->si.sph[19] & 3u) && !(sh.fs0->si.sph[18] & ~15u) && (u32)sh.fs0->si.nimg < g_vk.image_slots[ST_FS]) {
        programmable_blend = dc->advanced_blend[0];
        if (rt[0]->layers > 1 || last->si.writes_layer) programmable_flags |= SH_BLEND_ARRAY;
        if (ds->tgt.srgb_write && rt[0]->f.vk != vk_srgb_as(rt[0]->f.vk, 0)) programmable_flags |= SH_BLEND_SRGB;
        if (blend_samples > 1) programmable_flags |= SH_BLEND_MULTISAMPLE | blend_samples << 8;
        if (zt && blend_shadow) late_depth = 1;
        else if (zt) programmable_flags |= SH_BLEND_EARLY_TESTS;
    }
    if (any_advanced && only_first && !native_blend.operation && !fixed_reduction && !programmable_blend) {
        if (!texture && n == 1 && capture_supported(&sh, ds, dc, 1) &&
            capture_draw(ds, dc, o, rt[0], dc->advanced_blend[0], 0, NULL, NULL)) return;
        LOG_LIMIT(4, "vulkan: advanced blending needs a native, interlock or ordered capture path for this draw\n");
        draw_skip("advanced blending needs a native, interlock or capture path");
        return;
    }
    /* and the vertex program, or the geometry program, of a per-vertex pass (draw_varying) */
    VkSh *fs = NULL, *varying_vs = NULL, *varying_gs = NULL;
    FsKey fk = {0};
    if (sh.fs0) {
        if (texture) {
            tex_resolve(ds, texture->handle, &fres[0]);
            int num = vk_tex_num(fres[0].tic, fres[0].t);
            fk = (FsKey){.tm = num != 0, .ts = num == 2, .rm = sh.rt_int, .rs = sh.rt_sint};
        } else {
            const int timed = g_draw_depth == 1 && g_settings.draw_timing;
            if (timed) g_ph.rm[2] = ph_now(), g_ph.in_fk = 1;
            fs_key(ds, sh.fs0, fres, last->si.out_mask, sh.rt_int, sh.rt_sint, rt, zt, n, &fk);
            if (timed) g_ph.rm[3] = ph_now(), g_ph.in_fk = 0;
            /* the fragment key's slots that a pool map would leave to the draw's own path (VK_SLOT_DC_COLOR) */
            g_stats.n.slot[VK_SLOT_DC_COLOR] += snx_popcount64(fk.dm);
            g_stats.n.slot[VK_SLOT_MINMAX] += snx_popcount64(fk.minmax & ((1u << SH_MINMAX_SLOTS) - 1u));
            for (int i = 0; fk.queried && i < SH_MAXTEX; i++) g_stats.n.slot[VK_SLOT_QUERY] += fk.query[i] != 0;
            u32 varying = capture ? 0 : draw_varying(ds, &sh, 1);
            if (varying & 3) pure = 0;
            if ((varying & 3) == SH_VARYING_BARYCENTRIC) {
                varying_vs = vs_position_copy(ds, sh.vs, SH_VARYING_SLOT(varying));
                if (!varying_vs || varying_vs->failed) { /* its position's copy can't be: the position pass */
                    varying_vs = NULL;
                    varying = draw_varying(ds, &sh, 0);
                }
            } else if ((varying & 3) == SH_VARYING_GEOMETRY) {
                u32 taken = sh.vs->si.out_mask & sh.fs0->si.smooth_in_mask & ~shader_varying_position_mask(varying);
                varying_gs = vk_varying_geometry(sh.vs, taken, SH_VARYING_SLOT(varying));
                if (!varying_gs) varying = draw_varying(ds, &sh, 0);
            }
            fk.config |= varying << SH_FS_VARYING_SHIFT;
        }
        fk.prim = sh.prim;
        if (shader_to_color) {
            fk.rm |= 1u << dc->coverage_to_color_output;
            if (rt[dc->coverage_to_color_output]->f.sint) fk.rs |= 1u << dc->coverage_to_color_output;
            else fk.rs &= ~(1u << dc->coverage_to_color_output);
        }
        for (int i = 0; i < sh.fs0->si.ntex && programmable_blend; i++)
            if (!(sh.fs0->si.tex[i].flags & SNX_TEX_INDEXED) && fres[i].have && fres[i].t == rt[0])
                programmable_blend = 0;
        fk.advanced_blend = programmable_blend;
        fk.advanced_mask = programmable_blend ? (ds->blend.mask[0] & SH_BLEND_MASK) | programmable_flags : 0;
        fk.advanced_mask |= shader_to_color;
        if (late_depth) fk.config |= SH_FS_LATE_DEPTH;
        fk.advanced_mask |= ratio_one_flags;
        if (!alpha_integer && n && rt[0] && ds->rkey.alpha_to_one)
            fk.advanced_mask |= SH_ALPHA_TO_ONE;
        if (capture) {
            u32 colors = g_capture_draw.images->mixed_count ? g_capture_draw.images->mixed_count : 1;
            u32 floating = (1u << (colors + 1)) - 1;
            fk.rm &= ~floating;
            fk.rs &= ~floating;
            if (colors > 1) fk.config |= colors << SH_FS_CAPTURE_SHIFT;
            fk.advanced_mask |= SH_CAPTURE_SOURCE | g_capture_draw.images->flags;
        }
        u32 alpha_samples = rt[0] ? (u32)vk_surf_samples(rt[0]) : 1;
        if (dc->raster_samples > alpha_samples) alpha_samples = dc->raster_samples;
        /* Current pipelines use ordinary rasterization, with no RECTANGULAR_SMOOTH alpha factor after the FS.
           Coverage uses the original alpha before software alpha-to-one and equal-count modulation. */
        if (ds->rkey.alpha_to_coverage && !alpha_integer && n && rt[0] &&
            alpha_samples >= 1 && alpha_samples <= 16) {
            fk.advanced_mask |= SH_ALPHA_COVERAGE | alpha_samples << 8;
            if (dc->multisample_flags & DS_MS_A2C_DITHER) fk.advanced_mask |= SH_ALPHA_COVERAGE_DITHER;
        }
        /* overlapping primitives of the draw read what its targets held before it, not each other's writes */
        if (!texture && !fk.advanced_blend && !late_depth && !capture && !varying_vs && !varying_gs) {
            ScreenSlots early = screen_slots(ds, sh.fs0, sh.vs, !sh.tcs && !sh.tes && !sh.gs && !sh.swizzle);
            fk.predraw = predraw_choose(ds, sh.fs0, fres, rt, n, &early);
            /* the capture's stores would keep the GPU from culling hidden fragments early: where the guest's program
               can't discard or write depth, early tests give the same result, and the hidden fragments capture
               nothing a passing one wants */
            fk.early = fk.predraw && blend_early_safe && !(sh.fs0->si.sph[19] & 3u);
        }
        if (kept && memcmp(&fk, &ke->fkey, sizeof fk)) kept = 0;
        if (!kept) pure = 0;
        if (kept) fs = ke->fs;
        if (!kept || check) {
            VkSh* made = texture ? vk_draw_texture_fragment((u32)fk.tm, (u32)fk.ts, fk.rm, fk.rs, fk.advanced_blend,
                                                            fk.advanced_mask)
                         : vk_host_programs(&ds->prog) ? sh.fs0 /* its GLSL decided what it does */
                                                       : fs_variant(ds, ds->prog.code[5], sh.fs0, &fk);
            if (kept && made != fs) {
                /* what tells the two apart: their code hash, masks, folds and constant buffer reads, the key */
                WARN_LIMIT(16,
                           "vulkan: draw_state_check=1: the kept fragment shader %p (hash %016llx, mask %08x, %u "
                           "folds, broke %u, %u cb reads, %u words) and the one made %p (hash %016llx, mask %08x, %u "
                           "folds, broke %u, %u cb reads, %u words), code at %llx, fold generation %llu, key tm %llx ts "
                           "%llx rm %x rs %x\n",
                           (void*)fs, fs ? (unsigned long long)fs->hash : 0ull, fs ? fs->mask[0] : 0u,
                           fs ? fs->nfold : 0u, fs ? fs->fold_broke : 0u, fs ? fs->cbr.n : 0u, fs ? fs->clen : 0u,
                           (void*)made, made ? (unsigned long long)made->hash : 0ull, made ? made->mask[0] : 0u,
                           made ? made->nfold : 0u, made ? made->fold_broke : 0u, made ? made->cbr.n : 0u,
                           made ? made->clen : 0u, (unsigned long long)ds->prog.code[5],
                           (unsigned long long)vk_shader_fold_gen(), (unsigned long long)fk.tm,
                           (unsigned long long)fk.ts, (u32)fk.rm, (u32)fk.rs);
                draw_differs("fragment shader");
                kept = 0;
            }
            fs = made;
        }
        if (texture && !fs) { draw_skip("the texture's fragment shader was not made"); return; }
        if (fs && fs->failed) {
            LOG_LIMIT(4, "vulkan: the fragment program at %llx isn't translated (%s): draw skipped\n",
                      (unsigned long long)ds->prog.code[5], fs->si.first_unsupported);
            draw_skip("the fragment program is not translated");
            return;
        }
        if (!texture && fs && fs != sh.fs0) res = fs_slot_res(ds, sh.fs0, fres, fs, vres);
    }
    if (g_predraw[t_rc].phase == 1) {
        fs = g_predraw[t_rc].fs; /* the save draw's program, whose textures stage_set_ takes from g_predraw[t_rc] */
        res = NULL;
    }
    DrawShaders drawn = sh; /* the stages drawn: sh's, with a per-vertex pass's vertex or geometry program */
    if (varying_vs) drawn.vs = vs = last = varying_vs;
    if (varying_gs) drawn.gs = gs = last = varying_gs;
    /* a color target the fragment shader samples but doesn't write (no output for it, or a write mask of 0) is drawn
       without: a game's lighting passes may keep the whole G-buffer bound while they read some of it, which
       Maxwell allows, and Vulkan can't sample an attachment of the pass */
    VkExtent2D bound = target_extent(rt, zt, n); /* the render area should none of them stay */
    /* not for the save draw (predraw_run, res NULL): it samples the targets it doesn't write in place, and its pass is
       the guest draw's */
    if (fs && res)
        for (u32 j = 0; j < n; j++) {
            if (!rt[j] || (((fs->si.sph[18] >> (j * 4)) & 15) && ds->blend.mask[j])) continue;
            for (int i = 0; i < (fs->si.ntex > SH_MAXTEX ? SH_MAXTEX : fs->si.ntex); i++)
                if (res[i].have && res[i].t == rt[j]) {
                    rt[j] = NULL;
                    break;
                }
        }
    /* nothing drawn to, captured or stored. A program's stores to memory or images still run in a pass without
       attachments: a per-pixel pass may set every target's format to 0 and keep only what it stores */
    int stores = vs->si.gbuf_wmask || vs->si.nimg || (fs && (fs->si.gbuf_wmask || fs->si.nimg)) ||
                 (tcs && (tcs->si.gbuf_wmask || tcs->si.nimg)) ||
                 (tes && (tes->si.gbuf_wmask || tes->si.nimg)) || (gs && (gs->si.gbuf_wmask || gs->si.nimg));
    if (!n && !zt && !xfb_on && !stores) pure = 0;
    if (!n && !zt && !xfb_on && !stores) {
        draw_skip("no target, capture or store in the program");
        return;
    }
    if (!g_settings.shadows && !n && zt && shadow_map(zt)) pure = 0;
    if (!g_settings.shadows && !n && zt && shadow_map(zt)) {
        /* shadows=0: depth-only passes into a shadow map are skipped, and the map is cleared to far once a frame so it
           reads as fully lit. Other depth-only passes (a depth prepass, at any size) draw */
        static u32 cleared_frame = ~0u;
        static Surf* cleared;
        if (cleared_frame != g_vk_present || cleared != zt) {
            cleared_frame = g_vk_present;
            cleared = zt;
            if (render_begin(rt, zt, 0, 0, ds->tgt.srgb_write, 0, target_extent(rt, zt, 0))) {
                VkClearAttachment a = {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT |
                                                     (zt->f.stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0)};
                a.clearValue.depthStencil = (VkClearDepthStencilValue){1.0f, 0};
                VkClearRect cr = {{{0, 0}, g_rp[t_rc].ext}, 0, 1};
                rp_record();
                rec_CmdClearAttachments(vk_cmd(), 1, &a, 1, &cr);
                g_vk_clear_cmds++;
                target_written(zt);
            }
        }
        draw_skip("shadows are off: a depth-only pass into a shadow map");
        return;
    }

    /* the pipeline key and its vertex bindings: the kept ones when the targets' formats and the empty attributes are the
       same too */
    TargetFormats tf;
    target_formats(rt, zt, n, &tf);
    if (kept && (memcmp(&tf, &ke->tf, sizeof tf) ||
                 attributes_empty(&ds->vbuf, &ds->vfmt, sh.vs->si.in_mask) != ke->plan.empty))
        kept = 0;
    VkCoverage coverage;
    if (!vk_coverage_key(&coverage, dc, tf.samples ? tf.samples : 1, n, tf.depth_samples, g_vk.has_mixed_samples,
                         g_vk.props.limits.framebufferNoAttachmentsSampleCounts) ||
        (coverage.raster_samples > tf.samples && (ds->rkey.sample_shading || (fs && fs->si.uses_sample_id)))) {
        pure = 0;
        /* Capture at N samples, then reduce to one native color sample. A strict translator proof excludes
           invocation-dependent sources; keep the resource/input checks here as an additional interface gate. */
        const ShaderInfo* info = sh.fs0 ? &sh.fs0->si : NULL;
        int advanced = 0;
        int dual_source = 0;
        for (u32 i = 0; i < n; i++)
            if (rt[i] && ds->blend.mask[i] && ds->blend.en[i] && !ds->blend.logic_op) {
                if (dc->advanced_blend[i]) advanced = 1;
                if (ds->blend.sc[i] >= DS_FACTOR_SRC1_COLOR || ds->blend.dc[i] >= DS_FACTOR_SRC1_COLOR ||
                    ds->blend.sa[i] >= DS_FACTOR_SRC1_COLOR || ds->blend.da[i] >= DS_FACTOR_SRC1_COLOR) dual_source = 1;
            }
        VkCoverage portable;
        if (!capture && !texture && dc->topology == 4 && ds->rkey.polygon == DS_POLYGON_FILL &&
            n && n <= 7 && rt[0] && !rt[0]->msaa && !rt[0]->f.is_int &&
            rt[0]->layers == 1 && rt[0]->depth3d <= 1 && (!zt || tf.depth_samples == dc->raster_samples) &&
            !advanced && !dual_source &&
            (!ds->blend.logic_op || g_vk.feat.logicOp) && !last->si.writes_layer && info &&
            info->mixed_sample_invariant && !info->in_mask && !info->ntex && !info->nimg &&
            !info->ngbuf && !info->cbuf_mask && !info->uses_sample_id && !(info->sph[19] & 3u) &&
            vk_coverage_portable_key(&portable, dc, 1, n, tf.depth_samples, 1,
                                      g_vk.props.limits.framebufferNoAttachmentsSampleCounts) &&
            portable.raster_samples && vk_capture_mixed_outputs_supported(info->sph[18], n, &ds->blend) &&
            capture_supported(&sh, ds, dc, n) &&
            capture_draw(ds, dc, o, rt[0], 0, 0, &portable,
                         vk_capture_get_mixed_targets(rt, n, portable.raster_samples))) return;
        LOG_LIMIT(4, "vulkan: requested mixed-sample coverage is unsupported for these attachments or shaders\n");
        draw_skip("mixed-sample coverage is unsupported");
        return;
    }
    /* Do not ask the native coverage unit to repeat equal-count modulation. Some devices ignore that state;
       others may apply it, so the shader multiplier is the sole implementation on every host. */
    if (coverage.raster_samples == tf.samples) coverage = (VkCoverage){0};
    VkSampleLocations sample_locations;
    u32 raster_samples = coverage.raster_samples ? coverage.raster_samples : tf.samples ? tf.samples : 1;
    if (ds->rkey.conservative && (dc->subpixel_bias_x || dc->subpixel_bias_y))
        LOG_LIMIT(1, "vulkan: conservative raster precision bias uses the device precision\n");
    if (!vk_sample_locations_key(&sample_locations, dc, raster_samples, &g_vk.sample_locations,
                                  (ds->dyn.window_origin & DS_ORIGIN_LOWER_LEFT) != 0, ds->dyn.clip_height) ||
        (sample_locations.samples && zt && !zt->sample_locations_compatible)) {
        pure = 0;
        LOG_LIMIT(4, "vulkan: custom sample locations exceed this device's exact grid or depth-image support\n");
        draw_skip("custom sample locations exceed the device grid");
        return;
    }
    if (kept && memcmp(&coverage, &ke->k.coverage, sizeof coverage)) kept = 0;
    if (kept && (memcmp(&sample_locations, &ke->k.sample_locations, sizeof sample_locations) ||
                 to_color != ke->k.coverage_to_color)) kept = 0;
    if (kept && memcmp(&native_blend, &ke->k.advanced, sizeof native_blend)) kept = 0;
    /* a game's vertex program right before the fragment program, which writes the block's place (draw_index) */
    const int run_plain = !mesh && !tcs && !tes && !gs && vs && (vs->si.spec >> SH_SPEC_DRAW_VARYING & 1);
    u32 fs_spec = fs ? vk_pipe_fs_spec(fs->si.spec, ds->dyn.alpha_test, ds->dyn.alpha_func,
                                       (ds->dyn.window_origin & DS_ORIGIN_LOWER_LEFT) != 0, ds->dyn.sprite_origin,
                                       run_plain)
                     : 0;
    if (kept && fs_spec != ke->k.fs_spec) kept = 0;
    /* async_pipelines: a kept draw whose pipeline a worker still makes is dropped here, before its vertex buffers,
       storage, sets, per-draw block, indices and pass. The recording thread drops such a draw at its bind
       (rec_drop_draw), after all of that was made for it. The kept key is this draw's key but for the feedback loop,
       topology class and polygon mode, which are known only below. So only where those can't differ from the kept
       key's: feedback is either absent or dynamic state (0 in each key), and the draw isn't made into lines or points
       (edges, which stays 0 below when it is 0 here). Not a draw that captures transform feedback: its buffers'
       counters go on from what the draws before it bound */
    if (kept && !check && g_settings.async_pipelines && (!g_vk.has_feedback || g_vk.has_feedback_dynamic) && !edges &&
        !xfb_on && targets_skippable(rt, n, zt) &&
        ke->k.topo_class == (mesh ? 0 : topology_class(topology_vk(topology))) &&
        ke->k.polygon == polygon_mode(&ds->rkey)) {
        int pending;
        (void)vk_pipeline_now(ke->pipe, &pending);
        if (pending) {
            g_vk_draw_kept++;
            ke->used = ++g_draw[t_rc].use;
            g_draw[t_rc].last = found;
            g_draw[t_rc].fs = fs;
            g_vk_skipped++;
            if (g_vk_async_early++ % 1000 == 0)
                LOG("vulkan: %llu draws skipped before their setup while their pipelines were made (async_pipelines)\n",
                    (unsigned long long)g_vk_async_early);
            return;
        }
    }
    if (!kept) pure = 0;
    PipeKey made_k;
    VertexPlan made_pl;
    const PipeKey* k = kept ? &ke->k : &made_k;
    const VertexPlan* pl = kept ? &ke->plan : &made_pl;
    if (!kept || check) {
        if (!draw_key(ds, &drawn, fs, rt, zt, n, &made_k, &made_pl)) {
            if (kept) {
                draw_differs("pipeline key");
                draw_drop(found);
            }
            draw_skip("the pipeline key could not be made");
            return;
        }
        made_k.coverage = coverage;
        made_k.fs_spec = fs_spec;
        made_k.advanced = native_blend;
        made_k.sample_locations = sample_locations;
        made_k.coverage_to_color = to_color;
        if (capture) {
            made_k.logic_op = 0;
            for (u32 i = 0; i < n; i++) {
                memset(&made_k.blend[i], 0, sizeof made_k.blend[i]);
                made_k.blend[i].mask = i + 1 == n ? 15 : fs->si.sph[18] >> (i * 4) & 15;
            }
        }
        /* a save attachment: written only by the save draw, with no blend; and the save draw writes nothing else */
        if (saves || g_predraw[t_rc].phase == 1) {
            if (g_predraw[t_rc].phase == 1) made_k.logic_op = 0;
            for (u32 i = 0; i < n; i++) {
                int save = rt[i] && rt[i]->predraw;
                if (!save && g_predraw[t_rc].phase != 1) continue;
                memset(&made_k.blend[i], 0, sizeof made_k.blend[i]);
                made_k.blend[i].mask =
                    save && g_predraw[t_rc].phase == 1 && (g_predraw[t_rc].wmask >> i & 1) ? 15 : 0;
            }
        }
        if (programmable_blend) {
            made_k.ncolor = 0;
            memset(made_k.color, 0, sizeof made_k.color);
            memset(made_k.blend, 0, sizeof made_k.blend);
        }
        if (coverage.raster_samples) {
            made_k.sample_off = ~ds->rkey.sample_mask & ((1u << coverage.raster_samples) - 1);
            made_k.alpha_to_coverage = ds->rkey.alpha_to_coverage && n && rt[0];
            made_k.alpha_to_one = ds->rkey.alpha_to_one && n && rt[0] && g_vk.feat.alphaToOne;
        }
        if (alpha_integer || (fk.advanced_mask & SH_ALPHA_COVERAGE)) {
            made_k.alpha_to_coverage = 0;
            made_k.alpha_to_one = 0;
        }
        if (fk.advanced_mask & SH_ALPHA_TO_ONE) made_k.alpha_to_one = 0;
        if (ratio_one_flags && (dc->coverage_mode & 2)) made_k.alpha_to_one = 0;
        /* only now: a capture's or a save draw's targets, and alpha to coverage, are written where the guest's masks
           leave nothing, and a target left UNDEFINED that a draw writes is invalid (VUID-vkCmdDraw-pColorAttachments-08963) */
        if (g_vk.has_unused_attachments) vk_pipe_unwritten_targets(&made_k);
        if (kept && memcmp(&made_pl, pl, sizeof made_pl)) {
            draw_differs("vertex bindings");
            kept = 0;
        }
        k = &made_k;
        pl = &made_pl;
    }
    /* the end of the resolve: a pure resolve kept for the next draw (kr_keep) */
    const int kr_rec = pure && kept && own && !restored && g_draw_depth == 1 &&
                       !edges && !saves && !late_depth && !programmable_blend;
    if (!kr_rec && g_draw_depth == 1) {
        g_kr[t_rc].cur_valid = 0;
        g_kr_stats.unkept = NK_KR_NONE;
    }
    if (kr_rec) {
        KeptResolve* const kr_slot = kr_alloc(found);
        DrawPrep* p = &kr_slot->p;
        /* the entry's own key where draw_find took the last draw's entry and made none: the kept resolve is held by
           it (kr_holds) */
        if (have_key)
            p->key = key;
        else if (kept)
            p->key = ke->key;
        p->have_key = have_key;
        p->found = found;
        p->sh = sh;
        p->xfb_on = xfb_on;
        p->points = points;
        memcpy(p->rt, rt, sizeof p->rt);
        p->zt = zt;
        p->n = n;
        p->fs = fs;
        p->last = last;
        p->fk = fk;
        p->nf = sh.fs0 ? (sh.fs0->si.ntex > SH_MAXTEX ? SH_MAXTEX : sh.fs0->si.ntex) : 0;
        p->nv = fs && res == vres ? (fs->si.ntex > SH_MAXTEX ? SH_MAXTEX : fs->si.ntex) : 0;
        p->res_at = res == fres ? 0 : res == vres ? 1 : 2;
        for (int i = 0; i < p->nf; i++) p->fres[i] = fres[i];
        for (int i = 0; i < p->nv; i++) p->vres[i] = vres[i];
        p->bound = bound;
        p->stores = stores;
        p->tf = tf;
        p->coverage = coverage;
        p->sample_locations = sample_locations;
        p->raster_samples = raster_samples;
        p->fs_spec = fs_spec;
        kr_keep(kr_slot, ds, dc);
    }
resolved:
    if (g_draw_depth == 1 && !g_ph.at[1]) {
        g_ph.at[1] = ph_now();
        g_ph.cls = restored != 0;
    }
    if (restored) { /* the kept resolve (kr_holds held): as the kept path above would have left it */
        const DrawPrep* p = use;
        key = p->key;
        have_key = p->have_key;
        found = p->found;
        ke = &g_draw[t_rc].e[found];
        kept = 1;
        sh = p->sh;
        topology = sh.topology;
        vs = sh.vs;
        tcs = sh.tcs;
        tes = sh.tes;
        gs = sh.gs;
        xfb_on = p->xfb_on;
        edges = 0;
        points = p->points;
        for (int i = 0; i < p->nf; i++) fres[i] = p->fres[i];
        for (int i = 0; i < p->nv; i++) vres[i] = p->vres[i];
        res = p->res_at == 0 ? fres : p->res_at == 1 ? vres : NULL;
        last = p->last;
        memcpy(rt, p->rt, sizeof rt);
        zt = p->zt;
        n = p->n;
        late_depth = saves = 0;
        programmable_blend = 0;
        fs = p->fs;
        fk = p->fk;
        drawn = sh;
        bound = p->bound;
        stores = p->stores;
        tf = p->tf;
        coverage = p->coverage;
        sample_locations = p->sample_locations;
        raster_samples = p->raster_samples;
        fs_spec = p->fs_spec;
        k = &ke->k;
        pl = &ke->plan;
        /* the reads its memos' hits note on each draw, of the targets (read_targets) and of the fragment program's
           textures (fs_key) */
        if (g_targets[t_rc].gen != ds->gen[DS_TARGETS] || g_targets[t_rc].epoch != p->st.surf_epoch) {
            g_targets[t_rc].gen = ds->gen[DS_TARGETS];
            g_targets[t_rc].epoch = p->st.surf_epoch;
            g_targets[t_rc].n = p->n;
            memcpy(g_targets[t_rc].rt, p->rt, sizeof g_targets[t_rc].rt);
            g_targets[t_rc].zt = p->zt;
            g_targets[t_rc].noted = 0;
        }
        targets_note(p->rt, p->zt);
        kr_fs_notes(kr_last());
        g_stats.n.fs[VK_FS_KEPT]++;
    }
    if (compare) { /* draw_state_check=1: the kept resolve against this resolve */
        const DrawPrep* p = compare;
        if (p->found != found || !kept) prep_differs("kept entry");
        if (!draw_shaders_same(&p->sh, &sh)) prep_differs("shaders");
        if (memcmp(p->rt, rt, sizeof p->rt) || p->zt != zt || p->n != n) prep_differs("targets");
        if (p->fs != fs || memcmp(&p->fk, &fk, sizeof fk)) prep_differs("fragment program");
        int nf = sh.fs0 ? (sh.fs0->si.ntex > SH_MAXTEX ? SH_MAXTEX : sh.fs0->si.ntex) : 0;
        for (int i = 0; i < nf && i < p->nf; i++)
            if (!tex_res_same(&p->fres[i], &fres[i])) {
                prep_differs("texture");
                break;
            }
        if (memcmp(&p->tf, &tf, sizeof tf)) prep_differs("target formats");
        if (memcmp(&p->coverage, &coverage, sizeof coverage) ||
            memcmp(&p->sample_locations, &sample_locations, sizeof sample_locations) || p->fs_spec != fs_spec)
            prep_differs("coverage, sample locations or fragment constants");
        if (p->bound.width != bound.width || p->bound.height != bound.height || p->stores != stores)
            prep_differs("render area");
    }
    /* the constant buffers and indices prefetched, while the vertex buffers' lookups below run */
    cb_prefetch(ds, vs_bind, vs, 0);
    if (fs) cb_prefetch(ds, 4, fs, 0);
    if (!dc->indirect && !mesh) draw_indices_prefetch(&ds->index, indexed, first, count, 0);
    for (u32 i = 0; i < n; i++)
        if (trace_target(rt[i]))
            LOG_LIMIT(64,
                      "gpu-trace-target: draw color slot %u target=%llx %ux%u count=%u indexed=%d vs=%llx fs=%llx\n", i,
                      (unsigned long long)rt[i]->gva, rt[i]->w, rt[i]->h, count, indexed,
                      (unsigned long long)ds->prog.code[1], (unsigned long long)ds->prog.code[5]);
    if (trace_target(zt))
        LOG_LIMIT(64, "gpu-trace-target: draw depth target=%llx %ux%u count=%u indexed=%d vs=%llx fs=%llx\n",
                  (unsigned long long)zt->gva, zt->w, zt->h, count, indexed, (unsigned long long)ds->prog.code[1],
                  (unsigned long long)ds->prog.code[5]);
    /* async_pipelines: a kept draw whose pipeline a worker still makes is dropped here, before its vertex buffers,
       storage, sets, per-draw block, indices and pass. The recording thread drops such a draw at its bind
       (rec_drop_draw), after all of that was made for it. The kept key is this draw's key but for the feedback loop,
       topology class and polygon mode, which are known only below. So only where those can't differ from the kept
       key's: feedback is dynamic state (0 in each key), and the draw isn't made into lines or points (edges, which
       stays 0 below when it is 0 here). Not a draw that captures transform feedback: its buffers' counters go on
       from what the draws before it bound */
    if (kept && !check && g_settings.async_pipelines && g_vk.has_feedback_dynamic && !edges && !xfb_on &&
        targets_skippable(rt, n, zt) && ke->k.topo_class == (mesh ? 0 : topology_class(topology_vk(topology))) &&
        ke->k.polygon == polygon_mode(&ds->rkey)) {
        int pending;
        (void)vk_pipeline_now(ke->pipe, &pending);
        if (pending) {
            g_vk_draw_kept++;
            ke->used = ++g_draw[t_rc].use;
            g_draw[t_rc].last = found;
            g_draw[t_rc].fs = fs;
            g_vk_skipped++;
            if (g_vk_async_early++ % 1000 == 0)
                LOG("vulkan: %llu draws skipped before their setup while their pipelines were made (async_pipelines)\n",
                    (unsigned long long)g_vk_async_early);
            return;
        }
    }
    /* each binding's buffer (draw_vbufs) */
    VkBuffer vbuf[33];
    VkDeviceSize voff[33], vsize[33];
    int vb_fixed;
    if (!draw_vbufs(ds, dc, pl, k->fetch, indexed, first, count, base_vertex, base_instance, instances, 1, 0, vbuf, voff,
                    vsize, &vb_fixed))
        return;
    if (g_draw_depth == 1) g_ph.m_vb = ph_now();
    /* an indirect draw's arguments and count, as the GPU holds them (a compute program's results that haven't landed
       read where they are) */
    VkBuffer abuf = VK_NULL_HANDLE, cntbuf = VK_NULL_HANDLE;
    u32 astride = dc->stride; /* an indirect draw's bytes from a record to the next */
    u64 aoff = 0, cntoff = 0;
    if (dc->indirect &&
        (mesh ? !mesh_indirect(dc, &abuf, &aoff) : !indirect_args(dc, indexed, &abuf, &aoff, &cntbuf, &cntoff))) {
        draw_skip("the indirect arguments could not be read");
        return;
    }
    VkPrimitiveTopology topo = topology_vk(topology);

    /* descriptor sets (may record uploads and barriers, so before the pass opens) */
    cb_prefetch(ds, vs_bind, vs, 1);
    if (fs) cb_prefetch(ds, 4, fs, 1);
    if (!dc->indirect && !mesh) draw_indices_prefetch(&ds->index, indexed, first, count, 1);
    VkDrawStorage storage;
    VkSh* staged[VK_DRAW_STAGES] = {mesh ? NULL : vs, mesh ? NULL : tcs, tes, gs, fs};
    if (mesh) {
        staged[DS_MESH] = vs;
        staged[DS_TASK] = tcs;
    }
    draw_storage_read(ds, &storage, staged);
    if (k->fetch) fetch_records(pl, vbuf, voff, vsize, storage.attr, storage.divisor);
    if (late_depth) {
        int overlaps = 0;
        for (u32 stage = 0; stage < VK_DRAW_STAGES; stage++)
            for (int i = 0; i < storage.n[stage]; i++)
                if (vk_depth_shadow_range_aliases(zt, storage.b[stage][i].addr, storage.b[stage][i].size)) overlaps = 1;
        for (u32 i = 0; i < 4 && xfb_on; i++)
            if (ds->bind.xfb[i].on && (i32)ds->bind.xfb[i].size > 0 &&
                vk_depth_shadow_range_aliases(zt, ds->bind.xfb[i].addr, ds->bind.xfb[i].size)) overlaps = 1;
        if (overlaps) {
            draw_skip("a late-depth draw reads the shadow map it writes");
            return;
        }
    }
    int alias = vk_draw_storage_any(&storage) ? vk_buf_draw_has_alias(&storage) : 0;
    if (alias < 0) {
        draw_skip("a storage alias could not be looked up");
        return;
    }
    if (vk_draw_storage_any(&storage) && !vk_buf_draw_prepare(&storage)) {
        draw_skip("the storage buffers could not be prepared");
        return;
    }
    if (g_draw_depth == 1) g_ph.m_st = ph_now();
    if (late_depth && !vk_depth_shadow_reserve(zt, &g_capture_draw.shadow)) {
        vk_depth_shadow_cancel();
        draw_skip("the shadow map could not be reserved");
        return;
    }
    u32 predraw = 0; /* the draw's number for its pre-draw capture (vk/predraw.c), 0 for none */
    if (fs && fs->si.predraw_slots) {
        u32 w = 0, h = 0;
        for (u32 j = 0; j < n; j++) {
            if (rt[j] && rt[j]->sw > w) w = rt[j]->sw;
            if (rt[j] && rt[j]->sh > h) h = rt[j]->sh;
        }
        if (!vk_predraw_reserve(w, h, snx_popcount64(fs->si.predraw_slots))) {
            LOG_LIMIT(1, "vulkan: no images for the pre-draw capture of %ux%u: draws that read their targets are "
                         "skipped\n", w, h);
            draw_skip("no images for the pre-draw capture");
            return;
        }
        /* the captured slots' targets, in the order of their side images (shader/spirv_translate.c
           predraw_prologue), and what else decides the texel a slot fetches from its target: the header's swizzle
           (tex_map) and the sRGB reading (tex_srgb) */
        const Surf* targets[SH_PREDRAW_MAX];
        u32 views[SH_PREDRAW_MAX], ntargets = 0;
        for (int i = 0; i < SH_MAXTEX && ntargets < SH_PREDRAW_MAX; i++)
            if (fs->si.predraw_slots >> i & 1) {
                const TexRes* x = res && res[i].have ? &res[i] : NULL;
                views[ntargets] = x ? (x->tic[0] >> 19 & 0xFFFu) | (u32)tex_srgb(x->tic, x->tsc) << 12 : 0;
                targets[ntargets++] = x ? x->t : NULL;
            }
        predraw = vk_predraw_next(targets, views, ntargets);
    }
    int zt_ro = 0;
    u32 fb = 0;
    u64 scaled[2] = {0};
    DrawImages images; /* read below its count alone (a pattern past it with draw_state_check=1, as the storage) */
    if (g_settings.draw_state_check) memset(&images, 0xA5, sizeof images);
    images.n = images.sampled_general = 0;
    for (u32 i = 0; i < VK_DRAW_STAGES; i++)
        if (staged[i] && staged[i]->si.nimg) images.sampled_general = 1;
    /* transform feedback without the extension: the buffers the vertex program stores into */
    XfbBind xfb_stores = {0};
    if (xfb_on && !g_vk.has_xfb &&
        !xfb_bind(ds, o, vs, indexed, dc->indirect != 0, topology, first, count, base_instance, instances,
                  &xfb_stores)) {
        draw_skip("transform feedback buffers could not be made");
        return;
    }
    ScreenSlots screen = screen_slots(ds, fs, vs, !tcs && !tes && !sh.gs && !sh.swizzle);
    g_predraw[t_rc].probe = !predraw_refused && !g_predraw[t_rc].phase && !capture && !texture && !mesh && !programmable_blend && !late_depth &&
                      !xfb_on && predraw_enabled();
    if (!g_predraw[t_rc].phase) g_predraw[t_rc].n = g_predraw[t_rc].in_place = 0; /* the two draws keep what the probe found */
    /* The compute-task path's buffers for this draw: the payloads of its task workgroups, their counts and the draw's
       record (sm86.h), and the vec4 of the first workgroup and the groups the buffer holds, which both stages take
       from SNX_VKB_RS. Its task program's dispatch then writes them, before the pass opens */
    if (mesh && sh.task_compute) {
        VkBuffer ub = VK_NULL_HANDLE;
        u64 uo = 0;
        /* an indirect draw's first workgroup is its record's, which mesh_indirect copied and bound at SNX_VKB_RS */
        u8* host = dc->indirect ? NULL : vk_stage(16, vk_stage_align(), &ub, &uo);
        g_mesh_cap = sm86_mesh_task_cap(sh.payload_stride);
        g_mesh_payload = mesh_payload();
        if ((!dc->indirect && !host) || !g_mesh_payload || !g_mesh_cap) {
            draw_images_discard(&images);
            if (late_depth) vk_depth_shadow_cancel();
            g_vk_skipped++;
            return;
        }
        g_mesh_payload_bytes = SNX_MESH_PAYLOAD_BYTES;
        g_mesh_groups = task_groups > g_mesh_cap ? g_mesh_cap : task_groups;
        if (task_groups > g_mesh_cap)
            LOG_LIMIT(4,
                      "vulkan: a mesh draw of %u task workgroups keeps the first %llu, the most the compute-task path's "
                      "buffer holds for its payload\n",
                      task_groups, g_mesh_cap);
        if (host) {
            u32 words[4] = {first, 0, 0, 0};
            memcpy(host, words, sizeof words);
            snx_le32_array(host, 4); /* read by the device little-endian */
            g_mesh_first = ub, g_mesh_first_off = uo;
        }
    }
    /* an Ounce program's per-draw block: its place, which the sets bind (draw_block_take). A texture draw too: its vertex
       program is the renderer's own (draw_texture_shader.c), which reads the push, but its fragment program is the
       game's, which reads the block. Only a Maxwell one: its place is at byte SH_PUSH_BLOCK_AT, clear of the push words that
       the renderer's program reads, and an SM86 one's is at byte 0 */
    g_draw_block[t_rc].data = NULL;
    /* and a Maxwell draw's with cb_address: its banks' sizes and bases (SH_DRAW_CB_SIZES, SH_DRAW_CB_BASE) */
    const u32 blocks = draw_blocks(dc, mesh);
    if ((g_shader_sm86 || g_spirv_translate.cb_address) && (!texture || !g_shader_sm86) && (!blocks || !draw_block_take(blocks))) {
        if (!blocks)
            LOG_LIMIT(4, "vulkan: an indirect draw of %u records is skipped: their blocks don't fit the window\n",
                      dc->draw_count);
        draw_images_discard(&images);
        if (late_depth) vk_depth_shadow_cancel();
        g_vk_skipped++;
        return;
    }
    /* this draw's, which the nested draws of predraw_run do not change */
    u8* const block = g_draw_block[t_rc].data;
    const u32 block_at = g_draw_block[t_rc].at, block_n = block ? g_draw_block[t_rc].n : 1;
    VkDescriptorSet vset =
        stage_set(ds, vs_bind, vs, rt, zt, n, &zt_ro, NULL, NULL, NULL, &storage, &images, NULL, &xfb_stores);
    VkDescriptorSet fset = fs ? stage_set(ds, 4, fs, rt, zt, n, &zt_ro, &fb, scaled, res, &storage, &images,
                                          screen.slots ? &screen : NULL, NULL)
                              : VK_NULL_HANDLE;
    /* the sets of the stages between, at their stage's index (shader_vk_set) */
    between[0] = tcs;
    between[1] = tes;
    between[2] = gs;
    bset_ok = 1;
    for (b = 0; b < 3; b++) {
        bset[b] = VK_NULL_HANDLE;
        if (!between[b]) continue;
        bset[b] = stage_set(ds, mesh ? DS_TASK : b + 1, between[b], rt, zt, n, &zt_ro, NULL, NULL, NULL, &storage,
                            &images, NULL, NULL);
        if (!bset[b]) bset_ok = 0;
    }
    if (g_draw_depth == 1) g_ph.m_sets = ph_now();
    if (!vset || (fs && !fset) || !bset_ok) {
        draw_images_discard(&images);
        if (late_depth) vk_depth_shadow_cancel();
        if (vk_heaps()) {
            g_vk.heaps_off[t_rc] = 1; /* this draw, on this thread (vk_heaps) */
            vk_descriptor_heaps_invalidate();
            draw_forget();
            goto retry;
        }
        draw_skip("a descriptor set could not be made");
        return;
    }
    /* a draw that samples, at its own pixel, a target that it writes: drawn two times, the first saving what the second
       reads (predraw_run) */
    if (mesh && sh.task_compute &&
        !mesh_task_dispatch(tcs, k->arrays, bset[0], dc->indirect != 0, abuf, aoff, g_mesh_groups)) {
        draw_images_discard(&images);
        if (late_depth) vk_depth_shadow_cancel();
        LOG_LIMIT(1, "vulkan: a mesh draw's task program has no compute pipeline (skipped)\n");
        g_vk_skipped++;
        return;
    }
    if (g_predraw[t_rc].probe) {
        g_predraw[t_rc].probe = 0;
        const VkSh* staged_pre[] = {vs, tcs, tes, gs};
        /* the slots the guest binds no target to (read_targets keeps the last answer: no lookup again) */
        Surf* guest[8];
        Surf* guest_zt;
        u32 guest_n, free = 0;
        read_targets(ds, guest, &guest_zt, &guest_n);
        for (u32 j = 0; j < DS_TARGETS_MAX; j++)
            if (!guest[j]) free |= 1u << j;
        const char* why = !g_predraw[t_rc].n || !fs || !predraw_writes_sampled(ds, fs, rt, n) ? NULL
                          : !predraw_pre_raster_pure(staged_pre)                         ? "stores from its vertex stages"
                          : dc->raster_samples                                           ? "has more raster samples"
                          : dc->multisample_flags & DS_MS_COVERAGE_TO_COLOR              ? "writes coverage to color"
                          : dc->advanced_blend[0]                                        ? "blends in advanced modes"
                          : ds->rkey.alpha_to_coverage                                   ? "takes alpha to coverage"
                                                                                         : "";
        if (why && !*why) {
            /* the probe keeps what it made, as a draw that drew does: the two draws have states of their own and keep
               none, so the same draw's probe made its programs, plan and key again each time. With no pipeline: the
               probe made none, and a draw that takes the entry in place makes it */
            if (own && kept)
                ke->used = ++g_draw[t_rc].use;
            else if (own) {
                if (!have_key) draw_memo_key(ds, draw_topo, mesh_path, 0, &key);
                draw_keep(ds, &key, found, epoch, &sh, &fk, fs, &tf, pl, k, VK_NULL_HANDLE);
            }
            draw_images_discard(&images);
            why = predraw_run(ds, dc, o, free, fs);
            if (!why) return;
            g_predraw[t_rc].n = g_predraw[t_rc].in_place = 0; /* drawn once, in place, as before */
            predraw_refused = 1;
        }
        if (why) {
            predraw_refuse(why);
            if (predraw_refused) goto retry;
        }
        g_predraw[t_rc].n = g_predraw[t_rc].in_place = 0;
    }
    /* indices, up to the end of the index buffer (inclusive). What is made into other indices on the CPU (quads,
       8-bit indices, another restart index) is capped */
    VkBuffer ibuf = VK_NULL_HANDLE;
    u64 ioff = 0;
    VkIndexType itype = VK_INDEX_TYPE_UINT32;
    u32 ifmt = indexed == 3 ? 2 : ds->index.format, isz = ifmt == 0 ? 1 : ifmt == 1 ? 2 : 4;
    int plain_index = 0; /* the guest's indices bound in place */
    u64 ia = ds->index.addr, iend = ds->index.end;
    if (indexed && indexed != 3 && iend >= ia && (u64)first + count > (iend - ia + 1) / isz) {
        u64 avail = (iend - ia + 1) / isz;
        LOG_LIMIT(1, "vulkan: a draw reads indices %u..%u of an index buffer of %llu (cut there)\n", first,
                  first + count - 1, (unsigned long long)avail);
        if (first >= avail) {
            draw_images_discard(&images);
            if (late_depth) vk_depth_shadow_cancel();
            return;
        }
        count = (u32)(avail - first);
    }
    if ((topology == 7 || topology == 8 || (indexed && ifmt == 0)) && count > (1u << 24)) {
        LOG_LIMIT(1, "vulkan: a draw of %u vertices made into other indices (cut to %u)\n", count, 1u << 24);
        count = 1u << 24;
    }
    /* Vulkan restarts at all ones of the index type, in strips and fans, and in lists (patch lists apart) as the 3D
       engine does where the device has VK_EXT_primitive_topology_list_restart; the guest's restart index is 0x592 */
    int list = topo == VK_PRIMITIVE_TOPOLOGY_POINT_LIST || topo == VK_PRIMITIVE_TOPOLOGY_LINE_LIST ||
               topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST || topo == VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY ||
               topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY;
    int list_restart = topo == VK_PRIMITIVE_TOPOLOGY_PATCH_LIST ? g_vk.has_patch_list_restart : g_vk.has_list_restart;
    int restart = ds->index.restart && ((!list && topo != VK_PRIMITIVE_TOPOLOGY_PATCH_LIST) || list_restart);
    u32 icount = count;
    i32 voffset = (i32)base_vertex; /* the draw's vertexOffset */
    if (edges) {
        edges = edge_indices(ds, dc, indexed, isz, first, count, topology, points, &ibuf, &ioff, &icount);
        if (edges < 0) {
            draw_images_discard(&images);
            if (late_depth) vk_depth_shadow_cancel();
            return;
        }
        if (!edges) icount = count;
    }
    if (edges) {
        if (!indexed) voffset = (i32)first; /* the vertex numbers count from the draw's first */
        indexed = 2;                        /* drawn indexed, as a list without restart */
        itype = VK_INDEX_TYPE_UINT32;
        topo = points ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    } else if (dc->indirect) {
        int made = 1;
        if (topology == 7) { /* two triangles a quad, as a direct draw's (below) */
            /* the vertices the longest stream that steps by vertex holds: no record of vertices draws more */
            u64 held = 0;
            for (u32 v = 0; v < pl->vi.nbind; v++) {
                const u64 step = pl->guest_stride[v] ? pl->guest_stride[v] : pl->stride[v];
                if (pl->key[v] == ~0u || pl->key[v] == ~1u || pl->vi.bind[v].divisor || !step) continue;
                const u64 holds = stream_len(&ds->vbuf, pl->key[v] & 31) / step;
                held = holds > held ? holds : held;
            }
            made = indirect_quads(dc, ds, indexed, held, &abuf, &aoff, &ibuf, &ioff);
            astride = 20; /* the records made, one after another */
            indexed = 2;
            itype = VK_INDEX_TYPE_UINT32;
            topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        } else if (indexed)
            made = indirect_indices(&ds->index, restart, &ibuf, &ioff, &itype) ||
                   indirect_indices_made(dc, &ds->index, restart, &ibuf, &ioff, &itype);
        if (!made) {
            LOG_LIMIT(1, "vulkan: an indirect draw of %s isn't drawn\n",
                      topology == 7 ? "quads that can't be made into triangles"
                                    : "indices that can't be made into ones Vulkan reads");
            draw_images_discard(&images);
            if (late_depth) vk_depth_shadow_cancel();
            draw_skip("an indirect draw of quads or 8-bit indices isn't drawn");
            return;
        }
    } else if (topology == 7 || (topology == 8 && !(indexed && ds->index.restart &&
                                                    !quad_cpu_reads(indexed == 3, ia, isz, first, count)))) {
        /* quads, and quad strips, -> two triangles each that carry the quad's provoking vertex (quad_indices.h). A
           strip whose restart index only the GPU has stays the triangle strip it covers the same pixels as, which
           restarts there, its quads' second halves taking the colour of the vertex before their provoking one */
        u32 flags = (ds->rkey.provoking_last ? QUADS_LAST : 0) | (topology == 8 ? QUADS_STRIP : 0);
        u32 nq = snx_quads_of(count, topology == 8);
        u32 ones = isz == 1 ? 0xFFu : isz == 2 ? 0xFFFFu : 0xFFFFFFFFu;
        i64 made = -1;
        if (indexed) {
            made = quad_indices_cpu(dc, indexed == 3, ia, isz, first, count, flags, ds->index.restart != 0,
                                    ds->index.restart_index & ones, &ibuf, &ioff);
            if (made < 0 && ds->index.restart)
                LOG_LIMIT(1, "vulkan: quads of %u indices the CPU can't read take restart index %#x for a vertex\n",
                          count, ds->index.restart_index & ones);
            if (made < 0 && index_convert(dc, indexed == 3, ia, isz, first, count, TC_INDEX_QUADS, isz, flags, nq,
                                          (u64)nq * 24, &ibuf, &ioff))
                made = nq;
        } else if (quad_indices(nq, flags, &ibuf, &ioff))
            made = nq;
        if (made < 0) {
            draw_images_discard(&images);
            if (late_depth) vk_depth_shadow_cancel();
            return;
        }
        if (!indexed) voffset = (i32)first; /* the vertex numbers count from the draw's first */
        icount = (u32)made * 6;
        indexed = 2; /* drawn indexed, as triangles */
        topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        /* a strip's made indices hold no restart index, and a list restarts on few devices */
        if (topology == 8) restart = 0;
    } else if (indexed) {
        u32 ones = isz == 1 ? 0xFFu : isz == 2 ? 0xFFFFu : 0xFFFFFFFFu, ri = ds->index.restart_index & ones;
        u64 bytes = (u64)count * isz;
        itype = isz == 1 ? VK_INDEX_TYPE_UINT8_KHR : isz == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
        if (indexed == 3) { /* inline indices, host words: the guest's restart index made Vulkan's as they're copied */
            u32* o = (u32*)vk_stage(bytes, vk_stage_align(), &ibuf, &ioff);
            if (!o) {
                draw_images_discard(&images);
                if (late_depth) vk_depth_shadow_cancel();
                return;
            }
            if (restart && ri != ones)
                for (u32 j = 0; j < count; j++) {
                    u32 v = dc->inline_indices[first + j];
                    o[j] = snx_le32(v == ri ? ones : v);
                }
            else {
                memcpy(o, dc->inline_indices + first, (size_t)bytes);
                snx_le32_array(o, count); /* host words, read by the device little-endian */
            }
        } else if (isz == 1 && !(g_vk.has_index8 && (!ds->index.restart || (restart && ri == ones)))) {
            /* 8-bit indices Vulkan can't read, or whose restart index the guest has elsewhere: widened to 16 bits,
               the restart index (when on, whatever the topology) becoming 0xFFFF */
            if (!index_convert(dc, 0, ia, 1, first, count, TC_INDEX_WIDEN8, ds->index.restart != 0, ri, (count + 1) / 2,
                               ((u64)count + 1) / 2 * 4, &ibuf, &ioff)) {
                draw_images_discard(&images);
                if (late_depth) vk_depth_shadow_cancel();
                return;
            }
            itype = VK_INDEX_TYPE_UINT16;
        } else if (isz != 1 && restart && ri != ones && count <= (1u << 24)) { /* the restart index becomes Vulkan's */
            u32 n = isz == 2 ? (count + 1) / 2 : count;
            if (!index_convert(dc, 0, ia, isz, first, count, isz == 2 ? TC_INDEX_RESTART16 : TC_INDEX_RESTART32, 0, ri,
                               n, (u64)n * 4, &ibuf, &ioff)) {
                draw_images_discard(&images);
                if (late_depth) vk_depth_shadow_cancel();
                return;
            }
        } else if (!(g_settings.draw_slots >= 2 ? index_slot_get(ds, ia, ds->index.end, (u64)first * isz, bytes, isz, &ibuf, &ioff)
                                                : vin_get(ia + (u64)first * isz, bytes, isz, &ibuf, &ioff))) {
            draw_images_discard(&images);
            if (late_depth) vk_depth_shadow_cancel();
            return;
        } else
            plain_index = isz == 1 || !restart || ri == ones;
    }

    /* the transform feedback buffers (their enable, address, size and start offset), from the start offset on as
       Eden's UpdateTransformFeedbackBuffer binds them: a writable copy of guest memory each, which lands there and
       which later draws read on the GPU until then (vk_buf_copy_writable) */
    VkBuffer xbuf[4];
    VkDeviceSize xoff[4], xsize[4];
    u32 xbound = 0;
    for (int i = 0; i < 4 && xfb_on && g_vk.has_xfb; i++) {
        i32 size = (i32)ds->bind.xfb[i].size;
        u64 a = ds->bind.xfb[i].addr;
        if (!ds->bind.xfb[i].on || size <= 0) continue;
        if (!vk_buf_copy_writable(a, (u32)size, &xbuf[i], &xoff[i], 1)) {
            draw_images_discard(&images);
            if (late_depth) vk_depth_shadow_cancel();
            draw_skip("a transform feedback buffer copy could not be made");
            return;
        }
        xsize[i] = (u32)size;
        xbound |= 1u << i;
    }
    /* the feedback loop goes into the key last: stage_set found it. So do the topology class and polygon mode, which
       a draw made into lines or points changes (edge_indices) and the kept key may hold from the last draw */
    u32 feedback = fb && !g_vk.has_feedback_dynamic;
    u32 topo_class = edges ? (u32)topo : mesh ? 0 : topology_class(topology_vk(topology));
    u32 polygon = edges ? VK_POLYGON_MODE_FILL : polygon_mode(&ds->rkey);
    if (k == &made_k) {
        made_k.feedback = feedback;
        made_k.topo_class = topo_class;
        made_k.polygon = polygon;
    } else if (k->feedback != feedback || k->topo_class != topo_class || k->polygon != polygon) {
        made_k = *k;
        made_k.feedback = feedback;
        made_k.topo_class = topo_class;
        made_k.polygon = polygon;
        k = &made_k;
        kept = 0;
    }
    /* compared each draw, as above, where draw_state_check made the key again: a kept key of another feedback, topology
       class or polygon mode isn't a difference the check reports. The same state drawn directly and indirectly, or as
       polygons made into lines on the CPU and not, is one key of the table with two of these */
    if (kept && (ke->k.feedback != feedback || ke->k.topo_class != topo_class || ke->k.polygon != polygon)) kept = 0;
    if (kept && check && memcmp(k, &ke->k, sizeof *k)) {
        draw_differs("pipeline key");
        kept = 0;
    }
    /* the kept pipeline, or the found or the last draw's entry's when its key is the same (draws in a row mostly are):
       one comparison of the key, where the table hashed all of it each draw. Pipelines and modules live as long as the
       run, so the handle stays good, a stand-in for one still being made too (vk_pipeline_get_deferred) */
    VkPipeline pipe;
    const DrawKept* pe = ke ? ke : g_draw[t_rc].last ? &g_draw[t_rc].e[g_draw[t_rc].last] : NULL;
    if (kept) {
        if (!ke->pipe) ke->pipe = vk_pipeline_get_deferred(k); /* an entry a feedback draw's probe kept has none yet */
        pipe = ke->pipe;
        if (check) {
            VkPipeline made = vk_pipeline_get_deferred(k);
            if (vk_pipeline_ready(made) != vk_pipeline_ready(pipe)) {
                draw_differs("pipeline");
                kept = 0;
                pipe = made;
            }
        }
    } else if (pe && pe->pipe && !memcmp(k, &pe->k, sizeof *k))
        pipe = pe->pipe;
    else
        pipe = vk_pipeline_get_deferred(k);
    /* the fragment program's words a translation that folds more would hold, counted, and that translation's pipeline
       for this key made beside the draws once it is made. Before the check below: it can read guest memory */
    if (fs && !texture && !vk_host_programs(&ds->prog) && g_predraw[t_rc].phase != 1)
        vk_shader_fold_draw(ds, fs, ds->prog.code[5], pipe ? k : NULL);
    /* the pipeline's key hash, the one pipeline.c names its entry by, for the draw's zone text */
    if (snx_tracy_attached()) g_draw_pipe_hash = vk_hash(k, sizeof *k);
    if (!pipe) {
        draw_images_discard(&images);
        if (late_depth) vk_depth_shadow_cancel();
        draw_skip("the pipeline could not be made");
        return;
    }
    /* A guest read while preparing descriptors can submit and land an older graphics output into memory these
       descriptors and staged inputs were read from. Rebuild them before recording the draw. */
    g_setup_restarts = 0;
    if (setup_frame != vk_submit_number()) {
        draw_images_discard(&images);
        if (late_depth) vk_depth_shadow_cancel();
        if (++retries < 4) goto retry;
        draw_skip("the submission kept changing during setup");
        return;
    }
    /* kept for later draws: in the entry found when it didn't hold, else in a way of the table's set of the draw's
       key */
    g_draw[t_rc].fs = fs;
    if (found && !kept) g_stats.n.late++;
    if (kept) {
        g_vk_draw_kept++;
        ke->used = ++g_draw[t_rc].use;
        g_draw[t_rc].last = found;
    } else if (pipe && saves)
        draw_forget(); /* a draw with save attachments keeps nothing for the next draw (it has other targets) */
    else if (pipe && own) {
        if (!have_key) draw_memo_key(ds, draw_topo, mesh_path, 0, &key);
        g_draw[t_rc].last = draw_keep(ds, &key, found, epoch, &sh, &fk, fs, &tf, pl, k, pipe);
    }
    /* the color slots the draw writes */
    u32 writes = 0;
    if (fs)
        for (u32 i = 0; i < n; i++)
            if (rt[i] && (k->blend[i].mask & ((fs->si.sph[18] >> (i * 4)) & 15))) writes |= 1u << i;
    if (capture) writes |= 1u << (n - 1);
    /* a buffer that captured since its write pointer was loaded resumes from its counter, which the last capture's end
       wrote: the end is ordered before the begin outside a pass */
    u32 resume = xbound & o->xfb_started & ~o->xfb_reload;
    if (resume) {
        vk_render_end();
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFORM_FEEDBACK_BIT_EXT,
                               .srcAccessMask = VK_ACCESS_2_TRANSFORM_FEEDBACK_COUNTER_WRITE_BIT_EXT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFORM_FEEDBACK_BIT_EXT,
                               .dstAccessMask = VK_ACCESS_2_TRANSFORM_FEEDBACK_COUNTER_READ_BIT_EXT};
        VkDependencyInfo di = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        rec_CmdPipelineBarrier2(vk_cmd(), &di);
    }
    int zt_undefined = zt && vk_surf_layout(zt) == VK_IMAGE_LAYOUT_UNDEFINED;
    /* All graphics stages have resolved their views now. A later stage can snapshot RT0 or sample a surface an
       earlier stage stores. Use one layout for sampled/storage aliases and retain the draw's complete write scope. */
    for (int i = 0; i < images.n; i++) {
        int seen = 0;
        for (int j = 0; j < i; j++) if (images.surf[j] == images.surf[i]) { seen = 1; break; }
        if (!seen)
            vk_surf_use(vk_cmd(), images.surf[i], VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
                        VK_STORAGE_IMAGE_ACCESS | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    if (programmable_blend)
        vk_surf_use(vk_cmd(), rt[0], VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                    VK_STORAGE_IMAGE_ACCESS);
    if (late_depth) {
        /* Import only after all guest resources have resolved. It must follow earlier draws in this submission. */
        int alias = 0;
        for (int i = 0; i < images.n; i++)
            if (vk_depth_shadow_aliases(zt, images.surf[i])) alias = 1;
        for (int i = 0; fs && res && i < fs->si.ntex; i++)
            if (res[i].have && res[i].t &&
                vk_depth_shadow_aliases(zt, res[i].t)) alias = 1;
        VkDescriptorBufferInfo actual;
        if (alias || !vk_depth_shadow_prepare(zt, &ds->dyn, dc, ds->rkey.sample_mask, &actual) ||
            actual.buffer != g_capture_draw.shadow.buffer || actual.offset != g_capture_draw.shadow.offset ||
            actual.range != g_capture_draw.shadow.range) {
            vk_depth_shadow_cancel();
            draw_images_discard(&images);
            draw_skip("the late-depth shadow map could not be prepared");
            return;
        }
        zt_ro = 1;
    }
    int programmable_pass = 1;
    if (programmable_blend) {
        if (zt) {
            Surf* detached[8] = {0};
            /* The storage attachment is absent from the pass. Keep depth/stencil tests and their write ordering. */
            vk_render_end();
            programmable_pass = render_begin(detached, zt, 0, zt_ro, 0, 0, bound);
            if (g_rp[t_rc].layers > rt[0]->layers) g_rp[t_rc].layers = rt[0]->layers;
        } else
            programmable_pass = render_begin_empty_area(bound, rt[0]->layers);
    }
    /* Strict for a save draw (predraw_run), and for a feedback draw that the two draws could not take and samples in
       place: each reads the targets after every earlier draw of the pass wrote them. Between two of the game's
       barriers the console's draws all read the targets as they were at the barrier (feedback loops, above), and the
       interlock's capture gives them that (vk/predraw.c). Here a draw read in place what the draws just before it
       wrote or had not written yet: crossing rock props that blend into what lies under them read each other in one
       frame and the cliff in the next, in patches. Ordered, each reads the draws before it, as a copy of the target
       before each draw gives too, the same every frame. Only with dynamicRenderingLocalRead: without it the order
       would begin the pass again at each such draw */
    int strict_feedback = g_predraw[t_rc].phase == 1 || (!g_predraw[t_rc].phase && fb && g_vk.feedback_mode == VK_FEEDBACK_PREDRAW &&
                                                   g_vk.has_local_read);
    const u64 pass_t0 = g_draw_depth == 1 ? ph_now() : 0;
    g_rp[t_rc].rate_want = dc->shading_rate;
    int begun = programmable_blend ? programmable_pass
                : !n && !zt        ? render_begin_empty()
                                   : render_begin(rt, zt, n, zt_ro, ds->tgt.srgb_write, fb | predraw_pass_slots(rt, n),
                                                  bound) &&
                                  feedback_order(fb, writes, strict_feedback);
    g_rp[t_rc].rate_want = RATE_KEEP;
    if (pass_t0) {
        g_ph.lk[5] += ph_now() - pass_t0;
        g_ph.lk_n++;
    }
    if (begun) async_tell(!programmable_blend && targets_skippable(rt, n, zt));
    if (!begun) {
        draw_images_discard(&images);
        if (late_depth) vk_depth_shadow_cancel();
        return;
    }
    if (zt && zt->sample_locations_compatible)
        zt->sample_locations = sample_locations.samples ? sample_locations
                                                        : vk_sample_locations_standard(raster_samples);
    rp_record();
    VkCommandBuffer cb = vk_cmd();
    /* the buffers and textures the draw's ranges of guest memory were bound through, for its tag (rec_draw_tag) */
    const u32 tags = vk_buf_sources() | vk_tex_tags();
    /* the draws in a row of the same pipeline and sets: draw_timing's statistics (ph_now is 0 without it) */
    if (g_draw_depth == 1 && !g_ph.at[2] && g_settings.draw_timing) {
        g_ph.at[2] = ph_now();
        const u64 key[8] = {(u64)(uintptr_t)pipe, (u64)(uintptr_t)vset, (u64)(uintptr_t)fset, (u64)(uintptr_t)bset[0],
                            (u64)(uintptr_t)bset[1], (u64)(uintptr_t)bset[2], g_vk_passes, vk_cb_begun()};
        const u64 loose[3] = {(u64)(uintptr_t)pipe, g_vk_passes, vk_cb_begun()};
        if (g_ph.run && !memcmp(key, g_ph.key, sizeof key))
            g_ph.run++;
        else {
            run_close(g_ph.run, g_ph.hist, g_ph.hdraws);
            g_ph.run = 1;
            memcpy(g_ph.key, key, sizeof key);
        }
        if (g_ph.lrun && !memcmp(loose, g_ph.loose, sizeof loose))
            g_ph.lrun++;
        else {
            run_close(g_ph.lrun, g_ph.lhist, g_ph.lhdraws);
            g_ph.lrun = 1;
            memcpy(g_ph.loose, loose, sizeof loose);
        }
    }
    /* only what differs from the previous draw's in this command buffer (g_dyn) */
    u64 heap_epoch = vk_descriptor_heaps_epoch();
    int fresh = g_dyn[t_rc].cb != vk_cb_begun() || (vk_heaps() && g_dyn[t_rc].heap_epoch != heap_epoch) ||
                g_dyn[t_rc].heaps != vk_heaps();
    if (fresh) {
        memset(&g_dyn[t_rc], 0, sizeof g_dyn[t_rc]);
        g_dyn[t_rc].cb = vk_cb_begun();
        g_dyn[t_rc].heap_epoch = heap_epoch;
        g_dyn[t_rc].heaps = vk_heaps();
    }
    if (g_vk.has_descriptor_buffers && g_dyn[t_rc].set_binds != vk_rec_set_binds()) { /* the sets go again */
        memset(g_dyn[t_rc].sets, 0, sizeof g_dyn[t_rc].sets);
        g_dyn[t_rc].set_binds = vk_rec_set_binds();
    }
    if (fresh || g_dyn[t_rc].pipe != pipe) {
        g_dyn[t_rc].pipe = pipe;
        g_dyn[t_rc].blend_n = 0; /* a pipeline with its blend static, or shader objects' bind, set it over */
        rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        /* a mesh pipeline has no topology, restart or vertex input state: the next draw's pipeline that has them
           dynamic takes them again after it (dynamic state set before a pipeline that has it static is lost) */
        if (mesh) {
            g_dyn[t_rc].topo = g_dyn[t_rc].restart = ~0u;
            g_dyn[t_rc].vi_set = 0;
            g_dyn[t_rc].vb_n = 0; /* nor binding strides: the next draw with buffers binds them again */
        }
        /* nor has a pipeline whose vertex program fetches its own attributes vertex input or binding strides. With
           the vertex input dynamic it takes the empty layout as any draw takes its own (vbufs_bind), which the
           command buffer keeps from one such pipeline to the next: each vertex format is a pipeline there */
        if (k->fetch) {
            if (!g_vk.vertex_input_dynamic) g_dyn[t_rc].vi_set = 0;
            g_dyn[t_rc].vb_n = 0;
        }
    }
    if (g_vk.dyn_pr) pr_dynamic(cb, k, !ds->dyn.depth_mode, fresh);
    /* the draw's blending, where its pipeline takes it as dynamic state (vk_pipe_blend_key's keys) */
    if (g_vk.dyn_blend && k->ncolor && !k->advanced.operation) {
        VkPipelineColorBlendAttachmentState cba[8];
        vk_pipe_blend(k, cba);
        if (g_dyn[t_rc].blend_n != k->ncolor || memcmp(g_dyn[t_rc].blend, cba, k->ncolor * sizeof *cba)) {
            g_dyn[t_rc].blend_n = k->ncolor;
            memcpy(g_dyn[t_rc].blend, cba, k->ncolor * sizeof *cba);
            rec_CmdSetColorBlendState(cb, k->ncolor, cba);
        }
    }
    vk_vrs_draw(cb, dc->shading_rate);
    vk_descriptor_heaps_pipeline_state(vk_heaps());
    VkPipelineLayout layout = vk_pipeline_layout(pipe, k->arrays);
    if (g_vk.has_feedback_dynamic)
        DYN(fb, fb ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_NONE,
            rec_CmdSetAttachmentFeedbackLoopEnableEXT(cb, fb ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_NONE));
    VkDescriptorSet sets[2] = {vset, fset};
    if (g_dyn[t_rc].layout != layout) { /* the sets bound through another layout are bound again */
        memset(g_dyn[t_rc].sets, 0, sizeof g_dyn[t_rc].sets);
        g_dyn[t_rc].layout = layout;
    }
    /* the dynamic constant buffers' offsets: a set the same as the last draw's is bound again where they moved */
    u32 dyn[2 * VK_CB_DYNAMIC_SLOTS];
    const u32 ndyn = cb_dyn_offsets(dyn, fs != NULL);
    /* RADV (Mesa 26.2.6) draws a pass's clears and a clear command with a pipeline of its own, then binds the draw's
       shader objects again, and marks the dynamic buffers to be sent to the shaders only where the pipeline it leaves
       had some: its own has none. The next draw's shaders then read their constant buffers through the register its
       draw left, a clear's 1.0f taken as an address, and the device is lost. A bind of the sets marks them: with
       shader objects, sets 0 and 1 are bound again in each pass and after a clear command */
    const int driver_drew =
        g_vk.has_shader_objects && ndyn &&
        (g_dyn[t_rc].dyn_passes != g_vk_passes || g_dyn[t_rc].dyn_clears != g_vk_clear_cmds);
    if (fresh || g_dyn[t_rc].sets[0] != vset || (fs && g_dyn[t_rc].sets[1] != fset) || g_dyn[t_rc].ndyn != ndyn ||
        memcmp(g_dyn[t_rc].dyn, dyn, ndyn * sizeof *dyn) || driver_drew) {
        g_dyn[t_rc].sets[0] = vset;
        g_dyn[t_rc].sets[1] = fs ? fset : VK_NULL_HANDLE;
        g_dyn[t_rc].ndyn = ndyn;
        g_dyn[t_rc].dyn_passes = g_vk_passes;
        g_dyn[t_rc].dyn_clears = g_vk_clear_cmds;
        memcpy(g_dyn[t_rc].dyn, dyn, ndyn * sizeof *dyn);
        vk_descriptors_bind(cb, layout, 0, fs ? 2 : 1, sets, ndyn, dyn);
    }
    for (b = 0; b < 3; b++)
        if (bset[b] && (fresh || g_dyn[t_rc].sets[2 + b] != bset[b])) {
            g_dyn[t_rc].sets[2 + b] = bset[b];
            vk_descriptors_bind(cb, layout, (u32)b + 2, 1, &bset[b], 0, NULL);
        }
    /* split sets: each present stage's texture set, five after its buffers' (shader_vk_tex_set) */
    for (u32 t = 0; t < 5 && g_spirv_translate.split_sets; t++) {
        const int present = t == 0 || (t == 1 ? fs != NULL : bset[t - 2] != VK_NULL_HANDLE);
        if (present && g_stage_tex_set[t_rc][t] && (fresh || g_dyn[t_rc].sets[5 + t] != g_stage_tex_set[t_rc][t])) {
            g_dyn[t_rc].sets[5 + t] = g_stage_tex_set[t_rc][t];
            vk_descriptors_bind(cb, layout, 5 + t, 1, &g_stage_tex_set[t_rc][t], 0, NULL);
        }
    }
    /* the texture table, after the stages' sets (table.c) */
    if (g_spirv_translate.tex_table) {
        VkDescriptorSet table = vk_table_set();
        const u32 at = g_spirv_translate.table_set;
        if (fresh || g_dyn[t_rc].sets[at] != table) {
            g_dyn[t_rc].sets[at] = table;
            if (vk_heaps()) {
                /* none: the heaps' mappings name the table's runs with constant offsets */
            } else if (g_vk.has_descriptor_buffers)
                vk_descriptors_bind_table(cb, layout, at); /* its own buffer (table.c) */
            else
                vk_descriptors_bind(cb, layout, at, 1, &table, 0, NULL);
        }
    }
    /* a program that fetches its own attributes takes an empty layout, which its pipeline takes as dynamic state as
       every draw pipeline does (pipeline.c), and a vertex shader object needs (VUID-vkCmdDrawIndexed-None-04914) */
    if (g_draw_depth == 1) g_ph.bm[0] = ph_now();
    vbufs_bind(cb, pl, k->fetch, mesh, vbuf, voff, vsize, fresh);

    VkViewport viewport[GUEST_VIEWPORTS] = {{0}};
    {
        const DrawDyn dd = {topo, last->si.writes_viewport, (u32)k->polygon, restart, indexed, mesh, edges, late_depth,
                            gs || tes, sh.fs0 && (sh.fs0->si.sph[19] & 2u), zt};
        draw_dynamic(cb, ds, dc, &dd, fresh, viewport);
    }
    /* push constants: the depth mode (snx_vp.y) for the vertex stage, 0 too where the device makes the range of -1 to
       1 (VK_DYN_PR_DEPTH_RANGE), and the alpha test's reference for the fragment stage. Then the fragment stage's
       scaled textures (stage_set) and the surface clip's height, which the fragment's y counts up from in a lower-left
       window (shader/emit_io.c's shader_frag_y_origin). The test's function, the window's origin and the point
       sprite's T flip are the pipeline's (vk_pipe_fs_spec) */
    if (g_draw_depth == 1) g_ph.bm[1] = ph_now();
    float pc[SH_PUSH_BYTES_TABLE / 4] = {0};
    pc_dynamic(ds, pc);
    /* the instance ID: InstanceIndex less the base instance pushed (depth_word, the 3D engine's base instance), or
       with draw parameters less BaseInstance plus what the draw's first instance adds to the base instance: the
       3D engine's instanced draws continue from an earlier draw's instances, and an indirect draw's base instance is
       the GPU's */
    u32 pc0 = mesh                               ? first /* a mesh draw's first workgroup (sm86.h) */
              : !g_vk.has_shader_draw_parameters ? ds->dyn.depth_word
              : dc->indirect                     ? 0
                                                 : base_instance - ds->dyn.depth_word;
    memcpy(&pc[0], &pc0, sizeof(u32));
    /* an indirect draw's draw parameters that the vertex program takes from its record (DrawCall.params), and an
       indirect mesh draw's first group, which the task or mesh program takes from SNX_VKB_RS */
    u32 params = mesh && sh.task_compute            ? SH_PUSH_GPU_MESH_FIRST | g_mesh_cap << 8
                 : mesh && dc->indirect            ? SH_PUSH_GPU_MESH_FIRST
                 : dc->indirect                     ? dc->params
                                                    : 0;
    memcpy(&pc[2], &params, sizeof(u32));
    u32 scaled_words[2] = {(u32)scaled[0], (u32)(scaled[0] >> 32)};
    memcpy(&pc[8], scaled_words, sizeof scaled_words);
    /* and of those the ones whose target has the draw's size, in the uvec4 at byte 96: the one at byte 80 holds a
       texture draw's rectangle and a varying pass's viewport */
    u32 own_words[2] = {(u32)scaled[1], (u32)(scaled[1] >> 32)};
    memcpy(&pc[24], own_words, sizeof own_words);
    memcpy(&pc[26], &predraw, sizeof predraw); /* its z: the pre-draw capture's draw number */
    float point_size = (dc->state_flags & DS_DRAW_POINT_SIZE) ? dc->point_size : 1.0f;
    if (!g_vk.feat.largePoints || !(point_size > 0)) point_size = 1.0f;
    if (point_size < g_vk.props.limits.pointSizeRange[0]) point_size = g_vk.props.limits.pointSizeRange[0];
    if (point_size > g_vk.props.limits.pointSizeRange[1]) point_size = g_vk.props.limits.pointSizeRange[1];
    pc[12] = point_size;
    pc[14] = pc[15] = 1.0f;
    for (u32 i = 16; i < 20; i++) pc[i] = 1.0f;
    if (dc->state_flags & DS_DRAW_TESS_LEVELS) {
        memcpy(pc + 16, dc->tess_levels, 4 * sizeof pc[0]);
        memcpy(pc + 14, dc->tess_levels + 4, 2 * sizeof pc[0]);
    }
    if (capture) memcpy(&pc[28], &g_capture_draw.primitive, sizeof g_capture_draw.primitive);
    /* a varying pass's viewport (shader/emit_io.c's shader_frag_ndc): this draw's, as it was set above */
    int varying = fs && fs->si.varying;
    if (varying) {
        pc[20] = viewport[0].x;
        pc[21] = viewport[0].y;
        pc[22] = viewport[0].width;
        pc[23] = viewport[0].height;
    }
    /* the whole block: a Maxwell fragment program declares every member up to the capture's at byte 112
       (spirv_translate.c), and with descriptor heaps the validation layer wants each declared member pushed */
    /* the vertex and fragment programs' constant buffer window offsets (cb_window_place), two banks a word */
    if (g_spirv_translate.cb_windows)
        for (u32 st = 0; st < 2; st++)
            for (u32 w = 0; w < 9; w++) {
                const u32 packed = (u32)g_cb_offsets[t_rc][st][2 * w] | (u32)g_cb_offsets[t_rc][st][2 * w + 1] << 16;
                memcpy(&pc[(st ? SH_PUSH_CB_WINDOW_FS : SH_PUSH_CB_WINDOW) / 4 + w], &packed, sizeof packed);
            }
    /* with cb_bda, each stage's constant buffer table in their place (cb_table) */
    if (g_spirv_translate.cb_bda) memcpy(&pc[SH_PUSH_CB_TABLE / 4], g_cb_table[t_rc], sizeof g_cb_table[t_rc]);
    /* the vertex and fragment programs' texture words (table_words) */
    if (g_spirv_translate.tex_table)
        for (u32 st = 0; st < 2; st++) {
            const u32 at = g_cb_offsets[t_rc][st][CB_WINDOW_WORDS];
            memcpy(&pc[SH_PUSH_TEX_WORDS / 4 + st], &at, sizeof at);
        }
    if (texture) {
        Surf* source = fres[0].t;
        if (!source || !rt[0]) {
            draw_images_discard(&images);
            if (late_depth) vk_depth_shadow_cancel();
            return;
        }
        float width = (float)rt[0]->w, height = (float)rt[0]->h;
        float rectangle[8] = {2 * texture->x0 / width - 1, 2 * texture->y0 / height - 1,
            2 * (texture->x0 + texture->w) / width - 1, 2 * (texture->y0 + texture->h) / height - 1,
            texture->sx0 / source->w, texture->sy0 / source->h,
            (float)((texture->sx0 + texture->du * texture->w) / source->w),
            (float)((texture->sy0 + texture->dv * texture->h) / source->h)};
        /* at byte 80, which the texture draw's vertex program reads (draw_texture_shader.c), in place of the varying
           viewport and the own scaled words: a texture draw has neither */
        memcpy(&pc[20], rectangle, sizeof rectangle);
    }
    /* draw runs: a draw that may join a run: a vertex program that writes the block's place (run_plain), and a
       fragment program that takes it from it (SH_SPEC_DRAW_VARYING), or none */
    const int run_open = block && g_spirv_translate.draw_index && !mesh && !dc->indirect && !texture;
    const int run_can = run_open && run_plain && !o->pred && (!fs || (fs->si.spec >> SH_SPEC_DRAW_VARYING & 1));
    /* the draws whose push waits for the draw command (run_draw): an SM86 draw's push is its place alone. A Maxwell
       draw's whole push is read by programs that don't find their block by DrawIndex, so only one that can join
       waits, and pushes only the uvec4 of its words */
    const int run_hold = g_shader_sm86 ? run_open : run_can;
    u32 run_push[4] = {block_at, 0, 0, 0};
    if (run_hold && run_tex_words()) {
        memcpy(run_push, &pc[SH_PUSH_TEX_WORDS / 4], sizeof run_push);
        run_push[(SH_PUSH_BLOCK_AT - SH_PUSH_TEX_WORDS) / 4] = block_at;
    }
    const u32 run_off = g_shader_sm86                  ? 0
                        : g_spirv_translate.block_heaps ? SH_PUSH_BLOCK_AT_HEAPS
                                                        : SH_PUSH_TEX_WORDS;
    /* a continuation draw: the block is made in the continuation's copy, which the next draw can take, then copied whole */
    u8* const bw = block && g_draw_depth == 1 ? g_cont.block : block;
    if (block) {
        /* an Ounce draw: every graphics stage reads its pc[] words in the per-draw block, and the push is where the
           block starts in its window (the vec4 that the programs declare at byte 0) */
        memcpy(bw, pc, SH_PUSH_BYTES_TABLE);
        snx_le32_array(bw, SNX_DRAW_WORDS); /* read by the device little-endian */
        if (g_spirv_translate.pool_map) { /* the map's words: the empty map where the draw has none */
            u64 address = g_map_draw.address;
            u32 header = g_map_draw.header;
            if (g_map_draw.state != 1) address = vk_pool_gpu_empty(&header);
            const u32 tex_max = ds->bind.tex_max > 0xFFFFF ? 0xFFFFF : ds->bind.tex_max,
                      smp_max = ds->bind.smp_max > 0xFFF ? 0xFFF : ds->bind.smp_max;
            const u32 w[8] = {(u32)address,
                              (u32)(address >> 32),
                              header,
                              tex_max | smp_max << 20,
                              (u32)g_map_draw.own[0],
                              (u32)(g_map_draw.own[0] >> 32),
                              (u32)g_map_draw.own[1],
                              (u32)(g_map_draw.own[1] >> 32)};
            for (u32 k = 0; k < 8; k++) snx_st_le32(bw + SH_PUSH_BYTES_TABLE + 4 * k, w[k]);
        }
        if (g_spirv_translate.cb_sizes || g_spirv_translate.cb_address) /* each bank's guest size (SH_DRAW_CB_SIZES) */
            for (u32 st = 0; st < 2; st++)
                for (u32 w = 0; w < 9; w++)
                    snx_st_le32(bw + 4 * ((st ? SH_DRAW_CB_SIZES_FS : SH_DRAW_CB_SIZES) + w),
                                (u32)g_cb_sizes[t_rc][st][2 * w] | (u32)g_cb_sizes[t_rc][st][2 * w + 1] << 16);
        if (g_spirv_translate.cb_address) /* each bank's device address (SH_DRAW_CB_BASE) */
            for (u32 st = 0; st < 2; st++)
                for (u32 m = g_cb_base_mask[t_rc][st]; m; m &= m - 1) {
                    const u32 k = snx_ctz32(m), w = 4 * ((st ? SH_DRAW_CB_BASE_FS : SH_DRAW_CB_BASE) + 2 * k);
                    /* 0 where the GPU writes it: a draw that reads 0 shows a word it missed */
                    const u64 v = g_cb_rec_mask[t_rc][st] >> k & 1 ? 0 : g_cb_base[t_rc][st][k];
                    snx_st_le32(bw + w, (u32)v);
                    snx_st_le32(bw + w + 4, (u32)(v >> 32));
                }
        if (bw != block) memcpy(block, bw, draw_block_bytes());
        /* the copies that its other records read (draw_blocks) */
        for (u32 k = 1; k < block_n; k++)
            memcpy(block + (size_t)k * SH_DRAW_STRIDE * 16u, block, draw_block_bytes());
        if (run_hold) {
            /* the draw command pushes it, or joins the run before it (run_draw) */
        } else if (g_shader_sm86) {
            const u32 at[4] = {block_at, 0, 0, 0};
            rec_CmdPushConstants(cb, g_vk_playout, VK_PUSH_STAGES, 0, sizeof at, at);
        } else if (vk_heaps()) { /* a Maxwell draw with heaps: its place at SH_PUSH_BLOCK_AT_HEAPS */
            memcpy(&pc[SH_PUSH_BLOCK_AT_HEAPS / 4], &block_at, sizeof block_at);
            heaps_push(cb, pc, bset[0] != VK_NULL_HANDLE);
        } else { /* a Maxwell draw: its own push, with the block's place at byte SH_PUSH_BLOCK_AT */
            memcpy(&pc[SH_PUSH_BLOCK_AT / 4], &block_at, sizeof block_at);
            rec_CmdPushConstants(cb, g_vk_playout, VK_PUSH_STAGES, 0, vk_push_bytes(), pc);
        }
    } else if (vk_heaps())
        heaps_push(cb, pc, bset[0] != VK_NULL_HANDLE);
    else
        rec_CmdPushConstants(cb, g_vk_playout, VK_PUSH_STAGES, 0, vk_push_bytes(), pc);

    if (capture && !vk_heaps())
        rec_CmdPushConstants(cb, layout, VK_PUSH_STAGES, 112, sizeof g_capture_draw.primitive, &g_capture_draw.primitive);

    /* counted by the channel's samples-passed counter when it runs: the targets' samples, which the guest's are. Not
       the save draw (predraw_run): it ends the open query, and the guest's draw after it begins another */
    if (g_predraw[t_rc].phase == 1)
        vk_query_pass_end(cb);
    else
        vk_query_draw(cb, ds->owner);
    VkBuffer counters[4] = {g_xfb.buf, g_xfb.buf, g_xfb.buf, g_xfb.buf};
    u64 counter_base = xfb_counter_offset(ds->owner);
    VkDeviceSize counter_offs[4] = {counter_base, counter_base + 4, counter_base + 8, counter_base + 12};
    /* the buffers from 0 to the last one bound, as begin and end take the counters of: one between that isn't bound
       gets another's memory for 4 bytes, which nothing captures into (its layout has no words) */
    u32 xcount = xbound & 8 ? 4 : xbound & 4 ? 3 : xbound & 2 ? 2 : xbound & 1 ? 1 : 0;
    if (xcount) {
        VkBuffer from[4];
        int first = xbound & 1 ? 0 : xbound & 2 ? 1 : xbound & 4 ? 2 : 3;
        for (u32 i = 0; i < xcount; i++) {
            if (!(xbound >> i & 1)) {
                xbuf[i] = xbuf[first];
                xoff[i] = xoff[first];
                xsize[i] = 4;
            }
            from[i] = resume >> i & 1 ? g_xfb.buf : VK_NULL_HANDLE; /* none: from the bound offset */
        }
        rec_CmdBindTransformFeedbackBuffersEXT(cb, 0, xcount, xbuf, xoff, xsize);
        rec_CmdBeginTransformFeedbackEXT(cb, 0, xcount, from, counter_offs);
    }
    if (g_draw_depth == 1) g_ph.bm[2] = ph_now();
    /* the vertex or mesh program, the fragment program, and where the draw's ranges of guest memory were bound */
    rec_draw_tag(vs ? vs->hash : 0, fs ? fs->hash : 0, tags);
    /* outside the predication: a predicated region writes no timestamp. Only a Tracy client times a draw
       (gpuprof.c), so a build without Tracy makes no call per draw */
#if defined(SNX_TRACY)
    int zoned = vk_gpuprof_op_begin(cb, VK_OP_DRAW, (vs ? vs->hash : 0) * 31 + (fs ? fs->hash : 0), 0);
#else
    const int zoned = 0;
#endif
    if (g_draw_depth == 1 && !t_rc && (mesh || dc->indirect || !indexed)) g_cont.unkept[NK_KIND]++;
    pred_begin(cb, o->pred);
    if (mesh && sh.task_compute)
        rec_CmdDrawMeshTasksIndirect(cb, g_mesh_payload, 0); /* the task dispatch's record */
    else if (mesh && dc->indirect)
        rec_CmdDrawMeshTasksIndirect(cb, abuf, aoff);
    else if (mesh)
        rec_CmdDrawMeshTasks(cb, count);
    else if (dc->indirect) {
        if (indexed) index_bind(cb, ibuf, ioff, itype, 0); /* the guest's records hold their first index */
        draw_indirect(cb, indexed, abuf, aoff, cntbuf, cntoff, dc->draw_count, astride);
    } else if (indexed) {
        /* a continuation draw: what the next draw can take of this one's, and a compare with the short setup's */
        const int stages = cont_stages_why(vs, fs);
        VkContWritable cont_wr = {0};
        u32 wr_n = 0;
        if ((vs && vs->si.gbuf_wmask) || (fs && fs->si.gbuf_wmask)) {
            const int wr_st[2] = {ST_VS, ST_FS};
            for (int v = 0; v < 2; v++)
                for (int i = 0; i < storage.n[wr_st[v]]; i++)
                    if (storage.b[wr_st[v]][i].addr && storage.b[wr_st[v]][i].writable) wr_n++;
        }
        /* with no block: a Maxwell draw whose push constants the next draw pushes again with its own words */
        const int push_cont = !block && !g_shader_sm86 && !run_hold && !vk_heaps() && g_draw_depth == 1 && !t_rc &&
                              (!vs || vs->si.cb_bda || !(vs->si.cbuf_mask & 0x3FFFFu)) &&
                              (!fs || fs->si.cb_bda || !(fs->si.cbuf_mask & 0x3FFFFu));
        const int unkept = !push_cont && (bw == block || !run_hold || !run_can) ? NK_RUN
                           : indexed != 1 || !plain_index                       ? NK_INDEX
                           : !own || edges || xcount || late_depth || programmable_blend || capture ||
                                   (fb && g_vk.feedback_mode == VK_FEEDBACK_PREDRAW) ||
                                   images.n || o->pred || tcs || tes || gs || xfb_stores.range.declared
                               ? NK_DRAW
                           : stages >= 0                                                       ? stages
                           : !kr_last()->valid                                                 ? g_kr_stats.unkept
                           : (wr_n && alias) || !vk_buf_cont_writable_capture(&cont_wr, wr_n) ? NK_WRITABLE
                                                                                               : -1;
        const int cont = unkept < 0;
        if (!cont && g_draw_depth == 1 && !t_rc) g_cont.unkept[unkept]++;
        if (g_cont.shadow && g_draw_depth == 1)
            cont_compare(unkept, vs, fs, isz, itype, run_off, run_push, tags, n, rt, zt, writes, zt_ro,
                         block ? NULL : pc);
        const u32 first_index = index_bind(cb, ibuf, ioff, itype, 1);
        if (run_hold)
            run_draw(cb, 1, icount, instances, first_index, voffset, base_instance, block_at, run_can, run_off,
                     run_push);
        else
            rec_CmdDrawIndexed(cb, icount, instances, first_index, voffset, base_instance);
        if (cont) {
            g_cont.push = push_cont; /* before cont_keep: it asks for no open run then */
            g_cont.fetch = k->fetch;
            cont_keep(ds, dc, &sh, vs, fs, vs_bind, isz, itype, run_off, run_push, tags, n, rt, zt, writes, zt_ro,
                      found, block_at, &storage);
            g_cont.wr = cont_wr;
            if (push_cont && g_cont.valid) { /* its push constants, little-endian as a block holds them */
                memcpy(g_cont.block, pc, SH_PUSH_BYTES_TABLE);
                snx_le32_array(g_cont.block, SNX_DRAW_WORDS);
            }
            g_cont.pipe = pipe;
            g_cont.cur = found;
            g_cont.topo = topo;
            g_cont.writes_viewport = last->si.writes_viewport;
            g_cont.polygon = (u32)k->polygon;
            g_cont.restart_ok = (!list && topo != VK_PRIMITIVE_TOPOLOGY_PATCH_LIST) || list_restart;
            g_cont.fs_depth = sh.fs0 && (sh.fs0->si.sph[19] & 2u);
            g_cont.vb_fixed = vb_fixed;
            g_cont.vb_last_inst = (u64)base_instance + instances;
            g_cont.varying = fs && fs->si.varying;
            g_cont.sampled_general = images.sampled_general;
            g_cont.predraw = predraw;
            g_cont.fb = fb;
            g_cont.vset = vset;
            g_cont.fset = fset;
            g_cont.tset[0] = g_spirv_translate.split_sets ? g_stage_tex_set[t_rc][0] : VK_NULL_HANDLE;
            g_cont.tset[1] = g_spirv_translate.split_sets && fs ? g_stage_tex_set[t_rc][1] : VK_NULL_HANDLE;
            g_cont.srgb_write = ds->tgt.srgb_write;
            g_cont.ndyn = cb_dyn_offsets(g_cont.dyn, fs != NULL);
            g_cont.heaps = vk_heaps();
            g_cont.heap_epoch = g_cont.heaps ? vk_descriptor_heaps_epoch() : 0;
            g_cont.set_binds = g_vk.has_descriptor_buffers ? vk_rec_set_binds() : 0;
            g_cont.forgets = vk_descriptor_heaps_forgets();
            const int vs_tw_ok = !g_stage_cb[t_rc][0].has_tw ||
                                 (g_cont.fetch && g_cont.words_ok && !g_cont.vnt && !g_cont.gn[0] &&
                                  (!g_cont.vs || !g_cont.vs->si.gbuf_address));
            const int fs_tw_ok = !g_cont.fs || !g_stage_cb[t_rc][1].has_tw ||
                                 (!g_settings.draw_state_check && g_cont.map_state == 1 &&
                                  !map_own_any(g_cont.map_own[1], kr_last()->p.nf) && !g_cont.gn[1] &&
                                  !g_cont.fs->si.gbuf_address);
            const int v_li = vk_rec_lasting_info(g_cont.vset, g_cont.vset_h);
            const int f_li = !g_cont.fs || vk_rec_lasting_info(g_cont.fset, g_cont.fset_h);
            const int t_li = (!g_cont.tset[0] || vk_rec_lasting_info(g_cont.tset[0], g_cont.tset_h[0])) &&
                             (!g_cont.tset[1] || vk_rec_lasting_info(g_cont.tset[1], g_cont.tset_h[1]));
            g_cont.sets_lasting = !g_cont.heaps && !g_vk.has_descriptor_buffers && vs_tw_ok && fs_tw_ok &&
                                  v_li && f_li && t_li;
            g_cont.sets_not_last_why = g_cont.sets_lasting ? 0
                                       : !vs_tw_ok         ? 1
                                       : !fs_tw_ok         ? 2
                                       : !v_li             ? 3
                                       : !f_li             ? 4
                                       : !t_li             ? 5
                                                           : 0;
            if (g_cont.words_ok) {
                g_cont.tw_n = g_table_words[t_rc][0].n;
                g_cont.tw_b = g_table_words[t_rc][0].b;
                g_cont.tw_o = g_table_words[t_rc][0].o;
                const CbWindow* const ww = &g_cb_windows[t_rc][0][CB_WINDOW_WORDS];
                g_cont.words_b = ww->b;
                g_cont.words_base = ww->base;
                g_cont.words_range = ww->range;
                memcpy(g_cont.tw_words, g_table_words[t_rc][0].words, g_cont.tw_n * sizeof g_cont.tw_words[0]);
            }
            if (!g_cont.valid)
                g_cont.unkept[g_cont.vnt && !g_cont.vkey ? NK_VTEX : NK_KEEP]++;
            else
                g_cont_hist_dirty = 1;
        }
    } else if (run_hold)
        run_draw(cb, 0, count, instances, first, 0, base_instance, block_at, run_can, run_off, run_push);
    else
        rec_CmdDraw(cb, count, instances, first, base_instance);
    pred_end(cb, o->pred);
    if (g_draw_depth == 1) g_ph.bm[3] = ph_now();
    if (zoned) vk_gpuprof_op_end(cb);
    rec_draw_tag(0, 0, 0); /* the runtime's own draws after it (clears, blits) name no program */
    if (xcount) {
        rec_CmdEndTransformFeedbackEXT(cb, 0, xcount, counters, counter_offs);
        o->xfb_started = (u8)((o->xfb_started | xbound) & 15);
        o->xfb_reload = (u8)(o->xfb_reload & ~xbound);
        vk_render_end(); /* the next capture's begin waits for this end outside a pass, and readers for its writes */
    }
    if (late_depth) vk_depth_shadow_finish(zt);
    if (xfb_stores.range.declared) xfb_bind_done(o, &xfb_stores);
    if (own && g_rp[t_rc].open) {
        g_rp_tgt_ds[t_rc] = ds;
        g_rp_tgt_gen[t_rc] = ds->gen[DS_TARGETS];
    }
    draw_commit(ds, o, &sh, rt, zt, n, writes, fb, zt_ro, zt_undefined, capture, programmable_blend, mesh, &images,
                predraw);
}
/* what a draw wrote, for what reads it after: its buffers' writes, the feedback loop's slots and its targets */
static void draw_commit(const DsState* ds, const DrawOwner* o, const DrawShaders* sh, Surf* const* rt, Surf* zt,
                        u32 n, u32 writes, u32 fb, int zt_ro, int zt_undefined, int capture, u64 programmable_blend,
                        int mesh, DrawImages* images, u32 predraw) {
    vk_buf_writable_commit();
    draw_images_commit(images);
    feedback_done(fb, writes);
    if (fb && g_predraw[t_rc].phase != 1) g_vk_fb_draws++; /* the guest's draws: a save draw is the renderer's own */
    if (predraw) vk_predraw_drawn();
    for (u32 i = 0; i < n; i++)
        if ((writes >> i & 1) && !capture && !g_rp[t_rc].rt[i]->predraw) target_written(g_rp[t_rc].rt[i]);
    if (programmable_blend && ds->blend.mask[0]) target_written(rt[0]);
    if (zt && !zt_ro &&
        (ds->dyn.depth_write ||
         (ds->dyn.stencil_test && ((ds->dyn.face[0].wmask & 0xFF) || (ds->dyn.face[1].wmask & 0xFF)))) &&
        zt_written(zt, o->pred, zt_undefined))
        target_written(zt);
    vk_drawn_one();
    g_work_n[t_rc].n++;
    if (mesh) g_vk_mesh_drawn++;
    if (sh->task_compute) g_vk_mesh_task_compute++;
}

/* ------------------------------------------------------------ continuation draws: the short setup */
/* whether a stage's sets and block hold nothing that the draw's banks or numbers change, past its global buffers'
   places (cont_storage_same) and its vertex program's textures (cont_vtex): each bank read by device address
   (cb_address), no global buffers it writes, root tables or storage images. -1, or why not (NK_*) */
static int cont_stages_why(const VkSh* vs, const VkSh* fs) {
    const VkSh* const st[2] = {vs, fs};
    for (int i = 0; i < 2; i++) {
        const VkSh* s = st[i];
        if (!s) continue;
        const u32 banks = s->si.cbuf_mask & 0x3FFFFu;
        if ((s->si.gbuf_wmask && !g_settings.nvn_storage_ordering) || s->si.root_max || s->si.nimg ||
            shader_vk_set(s->stage) != i)
            return NK_STAGES;
        /* a stage that reads no bank has no bank sizes in the block (cb_sizes 0), and nothing to look up again. One
           that reads them through its table of addresses (cb_bda) binds none in its set either */
        if (banks && s->si.cb_sizes != 2 && !s->si.cb_bda) return NK_BANKS;
        if (!s->si.cb_bda && banks >> g_spirv_translate.uniform_cbufs) return NK_BANKS; /* past them: in the set */
        /* a vertex program's textures stay in its set while the set's textures part holds (cont_vtex): not an
           indexed table, which a set takes whole from the bank at each draw, nor a handle the program loads from
           memory, nor more slots than a part holds */
        for (int k = 0; i == 0 && k < s->si.ntex; k++)
            if (k >= SH_MAXTEX || (s->si.tex[k].flags & (SNX_TEX_INDEXED | SNX_TEX_MEMORY))) return NK_VTEX;
    }
    return vs ? -1 : NK_STAGES;
}
static u64 fhandles_hash_of(const KeptResolve* kr) {
    if (!kr || !kr->fvalid || !kr->p.nf) return 0;
    u64 h = VK_FIB_MULT ^ (u64)kr->p.nf;
    for (int i = 0; i < kr->p.nf; i++) h = (h ^ kr->fhandles[i]) * VK_FIB_MULT;
    return h ? h : 1;
}
static void cont_ftex_capture(const DsState* ds, const KeptResolve* kr) {
    g_cont.ftex_ok = 0;
    g_cont.ftex_has_over = 0;
    g_cont.ftex_has_rt = 1;
    g_cont.fhandles_hash =
        (g_cont.map_state != 1 || map_own_any(g_cont.map_own[1], kr ? kr->p.nf : 0)) && g_cont.fs && kr && kr->p.nf
            ? fhandles_hash_of(kr)
            : 0;
    const VkSh* const s0 = kr->valid ? kr->p.sh.fs0 : NULL;
    if (!s0) {
        g_cont.ftex_has_rt = 0;
        return;
    }
    if (!kr->fvalid || kr->ds != ds) return;
    const u32 tcb = ds->bind.tex_bank;
    u32 lo = ~0u, hi = 0;
    int all_plain = 1;
    g_cont.ftex_has_rt = 0;
    for (int i = 0; i < kr->p.nf; i++) {
        if (kr->fover[i].rt) g_cont.ftex_has_over = 1;
        if ((kr->p.fres[i].t && kr->p.fres[i].t->is_rt) || (kr->fover[i].rt && kr->fover[i].copy))
            g_cont.ftex_has_rt = 1;
        if (!tex_handle_plain(&s0->si.tex[i], tcb))
            all_plain = 0;
        else {
            if (s0->si.tex[i].cbuf_off < lo) lo = s0->si.tex[i].cbuf_off;
            if (s0->si.tex[i].cbuf_off > hi) hi = s0->si.tex[i].cbuf_off;
        }
    }
    const u64 a = tcb < DS_CBUFS ? ds->bind.cb_addr[4][tcb] : 0;
    if (all_plain && lo <= hi && hi - lo < TEX_HANDLE_SPAN && a && !ds_cb_inline(ds, 4, tcb).bytes) {
        const u64 gva = a + (u64)lo * 4;
        const u32 len = (hi - lo + 1) * 4;
        u64 cpu = 0;
        if (gmmu_run(gva, len, &cpu) == len) {
            if (!vk_cbv_covers(cpu, len)) {
                const u8* host = gmem_host(gva, len);
                if (host) {
                    g_cont.ftex_ok = 1;
                    g_cont.ftex_cbv = 0;
                    g_cont.ftex_nf = (u8)kr->p.nf;
                    for (int i = 0; i < kr->p.nf; i++)
                        g_cont.ftex_off[i] = (u16)((s0->si.tex[i].cbuf_off - lo) * 4u);
                    g_cont.ftex_bank = tcb;
                    g_cont.ftex_addr = a;
                    g_cont.ftex_lo = lo;
                    g_cont.ftex_len = len;
                    g_cont.ftex_cpu = cpu;
                    g_cont.ftex_host = host;
                    g_cont.ftex_mmu = gmmu_changes();
                    g_cont.ftex_wgen = vk_cbv_wgen();
                    g_cont.ftex_no_cbv_adds = cbv_adds_now() + 1;
                }
            } else if (vk_cbv_alone(gva, cpu, len)) {
                int all_masked = 1;
                for (int i = 0; i < kr->p.nf; i++) {
                    const u32 rel = (s0->si.tex[i].cbuf_off - lo) * 4u;
                    if (!vk_cbv_word_masked(cpu + rel)) {
                        all_masked = 0;
                        break;
                    }
                }
                if (all_masked) {
                    g_cont.ftex_ok = 1;
                    g_cont.ftex_cbv = 1;
                    g_cont.ftex_bank = tcb;
                    g_cont.ftex_addr = a;
                    g_cont.ftex_lo = lo;
                    g_cont.ftex_len = len;
                    g_cont.ftex_cpu = cpu;
                    g_cont.ftex_host = NULL;
                    g_cont.ftex_mmu = gmmu_changes();
                    g_cont.ftex_wgen = vk_cbv_wgen();
                    g_cont.ftex_lands = vk_cbv_lands();
                }
            }
        }
    }
}
static void cont_keep(const DsState* ds, const DrawCall* dc, const DrawShaders* sh, VkSh* vs, VkSh* fs, int vs_bind,
                      u32 isz, VkIndexType itype, u32 run_off, const u32 run_push[4], u32 tags, u32 n,
                      Surf* const* rt, Surf* zt, u32 writes, int zt_ro, u32 found, u32 block_at,
                      const VkDrawStorage* storage) {
    g_cont.ds = ds;
    g_cont.owner = ds->owner;
    g_cont.found = found;
    memcpy(g_cont.gen, ds->gen, sizeof g_cont.gen);
    kr_call(dc, &g_cont.dc);
    g_cont.submit = vk_submit_number();
    g_cont.frame = vk_frame_id();
    g_cont.passes = g_vk_passes;
    g_cont.begun = vk_cb_begun();
    g_cont.cb = vk_cmd();
    g_cont.block_at = block_at;
    g_cont.block_b = g_draw_block[t_rc].b;
    g_cont.block_base = g_draw_block[t_rc].base;
    g_cont.block_range = g_draw_block[t_rc].range;
    g_cont.bytes = draw_block_bytes();
    g_cont.sh = *sh;
    g_cont.vs = vs;
    g_cont.fs = fs;
    g_cont.vs_bind = vs_bind;
    g_cont.isz = isz;
    g_cont.itype = itype;
    g_cont.run_off = run_off;
    memcpy(g_cont.run_push, run_push, sizeof g_cont.run_push);
    g_cont.push_at = run_tex_words() ? (SH_PUSH_BLOCK_AT - SH_PUSH_TEX_WORDS) / 4 : 0;
    g_cont.tags = tags;
    g_cont.n = n;
    memcpy(g_cont.rt, rt, sizeof g_cont.rt);
    g_cont.zt = zt;
    g_cont.writes = writes;
    g_cont.zt_ro = zt_ro;
    g_cont.tgt_depth_fmt = ds->tgt.depth.format;
    g_cont.map_state = g_map_draw.state;
    g_cont.map_address = g_map_draw.address;
    g_cont.map_header = g_map_draw.header;
    g_cont.map_own[0] = g_map_draw.own[0];
    g_cont.map_own[1] = g_map_draw.own[1];
    for (int v = 0; v < 2; v++) {
        const int st = v ? ST_FS : ST_VS;
        g_cont.gn[v] = (v ? fs : vs) ? storage->n[st] : 0;
        for (int i = 0; i < g_cont.gn[v]; i++) g_cont.gb[v][i] = storage->b[st][i];
    }
    g_cont.gb_fast = 0;
    if (g_cont.gn[0] || g_cont.gn[1]) {
        const VkSh* const gb_sh[2] = {vs, fs};
        const int gb_st[2] = {vs_bind, 4};
        u8 nb = 0, nrec = 0;
        int ok = 1;
        u16 bhi[4] = {0, 0, 0, 0};
        for (int v = 0; v < 2 && ok; v++) {
            for (int i = 0; i < g_cont.gn[v] && ok; i++) {
                const u32 desc = gb_sh[v]->si.gbuf_cbuf_off[i];
                if (SH_GBUF_TABLE_SSBO(desc) || SH_GBUF_INDIRECT(desc)) {
                    ok = 0;
                    break;
                }
                const u8 bk = (u8)SH_GBUF_BANK(desc);
                const u32 off = SH_GBUF_OFFSET(desc);
                const u8 nw = bk ? 2 : 3;
                if (off + nw * 4 > 0xFFFFu) {
                    ok = 0;
                    break;
                }
                u8 bi = nb;
                for (u8 b = 0; b < nb; b++)
                    if (g_cont.gb_bank[b].v == (u8)v && g_cont.gb_bank[b].bank == bk) {
                        bi = b;
                        break;
                    }
                if (bi == nb) {
                    if (nb >= 4) {
                        ok = 0;
                        break;
                    }
                    const int st = gb_st[v];
                    if (ds->bind.cb_inline[st][bk] != DS_CB_MEMORY || !ds->bind.cb_addr[st][bk]) {
                        ok = 0;
                        break;
                    }
                    g_cont.gb_bank[nb].v = (u8)v;
                    g_cont.gb_bank[nb].bank = bk;
                    g_cont.gb_bank[nb].lo = (u16)off;
                    bhi[nb] = (u16)(off + nw * 4);
                    g_cont.gb_bank[nb].addr = ds->bind.cb_addr[st][bk];
                    nb++;
                } else {
                    if (off < g_cont.gb_bank[bi].lo) g_cont.gb_bank[bi].lo = (u16)off;
                    if (off + nw * 4 > bhi[bi]) bhi[bi] = (u16)(off + nw * 4);
                }
                g_cont.gb_rec[nrec].bi = bi;
                g_cont.gb_rec[nrec].nw = nw;
                g_cont.gb_rec[nrec].off = (u16)off;
                nrec++;
            }
        }
        for (u8 b = 0; b < nb && ok; b++) {
            const u16 len = (u16)(bhi[b] - g_cont.gb_bank[b].lo);
            const u64 gva = g_cont.gb_bank[b].addr + g_cont.gb_bank[b].lo;
            u64 cpu = 0;
            if (!len || gmmu_run(gva, len, &cpu) != len) {
                ok = 0;
                break;
            }
            if (!vk_cbv_covers(cpu, len)) {
                const u8* host = gmem_host(gva, len);
                if (!host) {
                    ok = 0;
                    break;
                }
                g_cont.gb_bank[b].cbv = 0;
                g_cont.gb_bank[b].host = host;
            } else if (vk_cbv_alone(gva, cpu, len)) {
                int all_masked = 1;
                for (u8 k = 0; k < nrec && all_masked; k++) {
                    if (g_cont.gb_rec[k].bi != b) continue;
                    const u32 rel = g_cont.gb_rec[k].off - g_cont.gb_bank[b].lo;
                    for (u32 w = 0; w < g_cont.gb_rec[k].nw; w++)
                        if (!vk_cbv_word_masked(cpu + rel + w * 4u)) {
                            all_masked = 0;
                            break;
                        }
                }
                if (!all_masked) {
                    ok = 0;
                    break;
                }
                g_cont.gb_bank[b].cbv = 1;
                g_cont.gb_bank[b].host = NULL;
            } else {
                ok = 0;
                break;
            }
            g_cont.gb_bank[b].len = len;
            g_cont.gb_bank[b].cpu = cpu;
        }
        if (ok) {
            for (u8 k = 0; k < nrec; k++) {
                const u8 bi = g_cont.gb_rec[k].bi;
                g_cont.gb_rec[k].off = (u16)(g_cont.gb_rec[k].off - g_cont.gb_bank[bi].lo);
                g_cont.gb_rec[k].w[2] = 0;
                if (!g_cont.gb_bank[bi].cbv)
                    memcpy(g_cont.gb_rec[k].w, g_cont.gb_bank[bi].host + g_cont.gb_rec[k].off, g_cont.gb_rec[k].nw * 4u);
            }
            g_cont.gb_nb = nb;
            g_cont.gb_nrec = nrec;
            g_cont.gb_mmu = gmmu_changes();
            g_cont.gb_wgen = vk_cbv_wgen();
            g_cont.gb_lands = vk_cbv_lands();
            g_cont.gb_no_cbv_adds = cbv_adds_now() + 1;
            g_cont.gb_adds =
                atomic_load_explicit(&g_pend_any.adds, memory_order_acquire) + (vk_uma_fast() ? vk_uma_writes() : 0);
            g_cont.gb_fast = 1;
        }
    }
    const CbWindow* const ww = &g_cb_windows[t_rc][0][CB_WINDOW_WORDS];
    const u64 frame = vk_frame_id() + 1, wo = g_table_words[t_rc][0].o;
    const u32 wbytes = (g_table_words[t_rc][0].n * 4 + 15) & ~15u;
    g_cont.words_ok = g_cont.fetch && g_spirv_translate.tex_table && g_table_words[t_rc][0].frame == frame &&
                      g_table_words[t_rc][0].n >= SH_RECORD_FETCH_TEX(snx_popcount64(vs->si.fetch_attrs)) &&
                      ww->b == g_table_words[t_rc][0].b && ww->frame == frame && wo >= ww->base &&
                      wo + wbytes <= ww->base + ww->range &&
                      g_cb_offsets[t_rc][0][CB_WINDOW_WORDS] == (u16)((wo - ww->base) >> 4);
    g_cont.vnt = vs->si.ntex;
    TexPart* const vtp = g_tex_part_last[t_rc][vs_bind];
    g_cont.vtp = vtp;
    g_cont.vkey = g_cont.vnt && vtp && vtp->nt == (u32)g_cont.vnt ? vtp->drawn : 0;
    {
        const DrawKept* const fk = &g_draw[t_rc].e[found];
        g_cont.sh_trivial = fk->fold_gen == vk_shader_fold_gen() && !fk->not_top &&
                            (!fk->sh.vs || !fk->sh.vs->cbr.n) && (!fk->sh.fs0 || !fk->sh.fs0->cbr.n) &&
                            (!fk->fs || !fk->fs->cbr.n);
    }
    g_cont.has_saves = 0;
    g_cont.cb_valid = 0;
    g_cont.cb_uma = 0;
    if (!g_cont.push && g_stage_cb[t_rc][0].serial == g_vk_drawing && g_stage_cb[t_rc][0].ok &&
        (!fs || (g_stage_cb[t_rc][1].serial == g_vk_drawing && g_stage_cb[t_rc][1].ok)) &&
        vk_mirror_blind_stamp(&g_cont.cb_stamp)) {
        u32 nb = 0, nblind = 0;
        u8 vs_hi = 0, fs_hi = 0;
        for (int v = 0; v < (fs ? 2 : 1); v++) {
            for (u32 j = 0; j < g_stage_cb[t_rc][v].nb; j++) {
                const u8 i = g_stage_cb[t_rc][v].bi[j];
                const u8 way = g_stage_cb[t_rc][v].way[j];
                g_cont.cb_ent[nb] = (__typeof__(g_cont.cb_ent[0])){
                    .gva = g_stage_cb[t_rc][v].gva[j],
                    .reads = g_stage_cb[t_rc][v].reads[j],
                    .gsz = g_stage_cb[t_rc][v].gsz[j],
                    .blk_off = 4u * ((v ? SH_DRAW_CB_BASE_FS : SH_DRAW_CB_BASE) + 2u * (u32)i),
                    .v = (u8)v,
                    .i = i,
                    .way = way,
                };
                if (v == 0 && i + 1 > vs_hi) vs_hi = (u8)(i + 1);
                if (v == 1 && i + 1 > fs_hi) fs_hi = (u8)(i + 1);
                if (way == 1) nblind++;
                nb++;
            }
        }
        g_cont.cb_nb = nb;
        g_cont.cb_nblind = nblind;
        g_cont.cb_vs_hi = vs_hi;
        g_cont.cb_fs_hi = fs_hi;
        g_cont.cb_valid = 1;
    }
    g_cont.tex_epoch = atomic_load_explicit(&g_vk_texture_epoch, memory_order_relaxed);
    for (u32 j = 0; g_rp[t_rc].open && j < DS_TARGETS_MAX; j++)
        if (g_rp[t_rc].rt[j] && g_rp[t_rc].rt[j]->predraw) g_cont.has_saves = 1;
    cont_ftex_capture(ds, kr_last());
    g_cont.valid = g_cont.bytes <= sizeof g_cont.block && (g_cont.push || g_draw_run) && (!g_cont.vnt || g_cont.vkey);
    g_cont.seq = g_rec_seq;
}
/* whether the textures of the draw before's vertex program are this draw's: the handles read again from the bank, as
   stage_set_ reads them, make the key of the textures part that the draw before's set took or kept, and that part
   holds (tex_part_held: its textures quiet, noted read and used as its lookups did). Then the set, and the texture
   words of a program of the texture table, are this draw's too */
static int cont_vtex(const DsState* ds) {
    TexPart* tp = g_cont.vtp;
    if (!tp || tp->key != g_cont.vkey) return 0; /* made again since */
    u32 hs[SH_MAXTEX];
    tex_handles(ds, g_cont.vs_bind, ds->bind.tex_bank, &g_cont.vs->si, g_cont.vnt, hs);
    /* the draw's map is the draw before's (cont_draw checked its words), so the state the stage found is too */
    u64 in[VK_PART_INS];
    tex_part_inputs(ds, tp->mapped, tp->map_state, atomic_load_explicit(&g_vk_surf_epoch, memory_order_relaxed), in);
    const u64 key = tex_part_key(tp->fixed, in, hs, g_cont.vnt);
    if (!tex_part_held(tp, key, g_cont.vnt, NULL, hs)) return 0;
    /* what a set that takes the kept part does past its descriptors (stage_set_) */
    for (u32 k = 0; k < tp->nbp; k++) bp_sampled(tp->bp[k]);
    for (u32 k = 0; tp->mapped && k < tp->ntake; k++) vk_table_touch(tp->take[k]);
    for (u32 k = 0; tp->mapped && k < tp->nwhy; k++) vk_pool_gpu_count(tp->why[k]);
    return 1;
}
/* whether the draw's global buffers are where the draw before's were: then the sets that bind them hold. They are
   read again from the banks, as draw_storage_read reads them (with its mirror's need of the descriptors) */
static int cont_storage_same_s(const DsState* ds, struct ContState* s) {
    if (!s->gn[0] && !s->gn[1]) return 1;
    if (s->gb_fast && gmmu_changes() == s->gb_mmu) {
        const u64 adds =
            atomic_load_explicit(&g_pend_any.adds, memory_order_acquire) + (vk_uma_fast() ? vk_uma_writes() : 0);
        const int stage_of[2] = {s->vs_bind, 4};
        const u64 w = vk_cbv_wgen(), lands = vk_cbv_lands();
        const u64 cbv_adds_key = cbv_adds_now() + 1;
        const int gb_no_cbv = s->gb_no_cbv_adds == cbv_adds_key;
        int ok = 1;
        for (u32 b = 0; b < s->gb_nb && ok; b++) {
            const int st = stage_of[s->gb_bank[b].v];
            const u32 bk = s->gb_bank[b].bank;
            if (ds->bind.cb_inline[st][bk] != DS_CB_MEMORY || ds->bind.cb_addr[st][bk] != s->gb_bank[b].addr) {
                ok = 0;
            } else if (s->gb_bank[b].cbv) {
                if (lands != s->gb_lands ||
                    (w != s->gb_wgen && pend_hit_guest(&g_vk_cbv_pend, s->gb_bank[b].cpu, s->gb_bank[b].len) &&
                     vk_cbv_since(s->gb_bank[b].cpu, s->gb_bank[b].len, s->gb_wgen)))
                    ok = 0;
            } else {
                if (adds != s->gb_adds &&
                    (pend_hit_guest(&g_pend_any, s->gb_bank[b].cpu, s->gb_bank[b].len) ||
                     (vk_uma_fast() && vk_uma_pending_cpu(s->gb_bank[b].cpu, s->gb_bank[b].len))))
                    ok = 0;
                else if (!gb_no_cbv && w != s->gb_wgen &&
                         pend_hit_guest(&g_vk_cbv_pend, s->gb_bank[b].cpu, s->gb_bank[b].len) &&
                         vk_cbv_since(s->gb_bank[b].cpu, s->gb_bank[b].len, s->gb_wgen))
                    ok = 0;
            }
        }
        if (ok) {
            if (!gb_no_cbv) {
                int all_clear = 1;
                for (u32 b = 0; b < s->gb_nb; b++)
                    if (!s->gb_bank[b].cbv && pend_hit_guest(&g_vk_cbv_pend, s->gb_bank[b].cpu, s->gb_bank[b].len)) {
                        all_clear = 0;
                        break;
                    }
                if (all_clear) s->gb_no_cbv_adds = cbv_adds_key;
            }
            s->gb_wgen = w;
            s->gb_adds = adds;
            for (u32 k = 0; k < s->gb_nrec; k++) {
                const u8 bi = s->gb_rec[k].bi;
                if (s->gb_bank[bi].cbv) continue;
                const u8* p = s->gb_bank[bi].host + s->gb_rec[k].off;
                if (memcmp(p, s->gb_rec[k].w, s->gb_rec[k].nw * 4u)) return 0;
            }
            return 1;
        }
    }
    VkDrawStorage now;
    VkSh* staged[VK_DRAW_STAGES] = {s->vs, NULL, NULL, NULL, s->fs};
    draw_storage_read(ds, &now, staged);
    for (int v = 0; v < 2; v++) {
        const int st = v ? ST_FS : ST_VS;
        if ((s->gn[v] || (v ? s->fs : s->vs)) && now.n[st] != s->gn[v]) return 0;
        for (int i = 0; i < s->gn[v]; i++) {
            const VkDrawGbuf* a = &now.b[st][i];
            const VkDrawGbuf* b = &s->gb[v][i];
            if (a->addr != b->addr || a->size != b->size || a->bare != b->bare || a->writable != b->writable) return 0;
        }
    }
    return 1;
}
static int cont_storage_same(const DsState* ds) { return cont_storage_same_s(ds, &g_cont); }
#define CONT_IB_N 8
static struct {
    u64 ia, end, c1, off, wgen, no_cbv_adds, uma_submit, uma_rclock;
    VkBuffer buf;
    VkUmaHold uma_hold;
} g_cont_ib[RC_SLOTS][CONT_IB_N];
static u32 g_cont_ib_next[RC_SLOTS], g_cont_ib_last[RC_SLOTS];
static int cont_no(int why) {
    cont_hist_flush();
    g_cont.why[why]++;
    g_stats.n.cont[1]++;
    g_cont.valid = 0;
    return 0;
}
/* the first instance's word of the block (pc[0], render_draw_main's pc0) for this draw */
static u32 cont_pc0(const DsState* ds, const DrawCall* dc) {
    return !g_vk.has_shader_draw_parameters ? ds->dyn.depth_word : dc->base_instance - ds->dyn.depth_word;
}
/* whether the open pass and run are the draw before's, as it left them: nothing was recorded after its draw. Or,
   the run ended with only the ends and begins of query segments recorded since
   (g_rec_seq): a reset or report of the samples passed between the two draws. The pass, pipeline, sets and buffers
   are still bound, and run_draw begins the draw's own run with its push */
static int cont_pass_same(VkCommandBuffer cb) {
    if (vk_submit_number() != g_cont.submit || vk_frame_id() != g_cont.frame || cb != g_cont.cb ||
        vk_cb_begun() != g_cont.begun || g_vk_passes != g_cont.passes || !g_rp[t_rc].open || !g_rp[t_rc].begun)
        return 0;
    if (g_draw_run)
        return !g_cont.push && g_run.cb == cb && g_run.begun == g_cont.begun && g_run.n &&
               g_run.first_at + (g_run.n - 1) * SH_DRAW_STRIDE == g_cont.block_at;
    return (g_cont.push || !t_rc) && g_rec_seq == g_cont.seq; /* no command since its draw's */
}
/* draw_state_check=1: the full setup of a draw that the short setup would take, at its draw command, against what
   the short setup takes from the draw before. Its block words but the banks' are the draw before's, but the first
   instance's, and nothing was recorded since the draw before's draw. The check resolves each kept draw in full,
   which the kept resolve does not: at a scene's load that resolve's uploads end the pass in about 1 compare in 500,
   which shows as another pass */
static void cont_compare(int unkept, const VkSh* vs, const VkSh* fs, u32 isz, VkIndexType itype, u32 run_off,
                         const u32 run_push[4], u32 tags, u32 n, Surf* const* rt, Surf* zt, u32 writes, int zt_ro,
                         const void* pushed) {
    (void)tags; /* the tag names where the ranges came from: another lookup may name another */
    const int rebound_cmp = g_cont.shadow_rebound;
    g_cont.shadow = g_cont.shadow_rebound = 0;
    g_cont.checked++;
    const char* what = NULL;
    /* the programs, indices, push and targets the same, and the pass or the run ended: by the compared draw's own
       full resolve, which the kept resolve does not make */
    u32 pass_only = 0;
    static const char* const nk[NK_WHYS] = {"not direct and indexed",
                                            "in no run",
                                            "indices not in place",
                                            "other draw state",
                                            "vertex textures",
                                            "banks",
                                            "other stage parts",
                                            "resolve not kept (textures)",
                                            "resolve not kept (fragment variant)",
                                            "no resolve kept",
                                            "buffers written",
                                            "not kept"};
    u32 push[4];
    memcpy(push, g_cont.run_push, sizeof push);
    push[g_cont.push_at] = g_draw_block[t_rc].at;
    /* a record written again lands where the upload ring gives it: its words, not its offset, are compared */
    const int words = g_cont.shadow_words;
    g_cont.shadow_words = 0;
    if (words) {
        u32 at;
        memcpy(&at, g_cont.block + SH_PUSH_TEX_WORDS, sizeof at);
        snx_st_le32(g_cont_shadow_block + SH_PUSH_TEX_WORDS, snx_le32(at));
        if (run_tex_words()) push[0] = run_push[0];
    }
    if (rebound_cmp && run_tex_words()) {
        /* a rebound draw's full-setup compare re-stages identical table_words at a new ring offset */
        memcpy(g_cont_shadow_block + SH_PUSH_TEX_WORDS, g_cont.block + SH_PUSH_TEX_WORDS, 8);
        push[0] = run_push[0];
        push[1] = run_push[1];
    }
    if (unkept >= 0)
        what = "draw that keeps no continuation";
    else if (vs != g_cont.vs || fs != g_cont.fs) what = "program";
    else if (isz != g_cont.isz || itype != g_cont.itype) what = "index type";
    else if (run_off != g_cont.run_off || memcmp(run_push, push, sizeof push)) what = "push";
    else if (n != g_cont.n || memcmp(rt, g_cont.rt, sizeof g_cont.rt) || zt != g_cont.zt) what = "target";
    else if (writes != g_cont.writes || zt_ro != g_cont.zt_ro) what = "target writes";
    else if (!rebound_cmp && g_vk_passes != g_cont.passes) {
        what = "pass";
        pass_only = 1;
    } else if (!rebound_cmp && !g_cont.push && !g_draw_run) {
        what = "command before it (the run ended)";
        pass_only = 1;
    } else if (!rebound_cmp && !g_cont.push && g_run.n != g_cont.shadow_run_n)
        what = "run";
    else if (words && (g_table_words[t_rc][0].n != g_cont.shadow_n ||
                       memcmp(g_table_words[t_rc][0].words, g_cont.shadow_rec, g_cont.shadow_n * 4)))
        what = "fetch record";
    else {
        /* the block: the words but the banks' sizes and bases. With no block, the push constants. Not the stages'
           tables of bank addresses (cb_bda), which each draw stages again */
        u8 own[SH_PUSH_BYTES_TABLE];
        if (pushed) {
            memcpy(own, pushed, sizeof own);
            snx_le32_array(own, SNX_DRAW_WORDS);
        }
        const u8* made = pushed ? own : g_cont.block; /* the full setup wrote this draw's block here (bw) */
        const u32 sizes = pushed ? vk_push_bytes() : 4 * SH_DRAW_CB_SIZES;
        const u32 t0 = g_spirv_translate.cb_bda ? SH_PUSH_CB_TABLE : sizes,
                  t1 = g_spirv_translate.cb_bda ? SH_PUSH_CB_TABLE + (u32)sizeof g_cb_table[0] : sizes;
        u32 pc0;
        memcpy(&pc0, made, sizeof pc0);
        if (snx_le32(pc0) != g_cont.shadow_pc0) what = "first instance word";
        else if (memcmp(made + 4, g_cont_shadow_block + 4, (t0 < sizes ? t0 : sizes) - 4) ||
                 (t1 < sizes && memcmp(made + t1, g_cont_shadow_block + t1, sizes - t1)))
            what = pushed ? "push constants" : "block";
    }
    if (what) {
        g_cont.differs++;
        g_cont.differs_pass += pass_only;
        /* the pass and run differences apart: about 1 compare in 100 of an open-world game's, which used up the
           warnings before a difference of the draw's state could be named */
        if (pass_only)
            WARN_LIMIT(8, "vulkan: draw_state_check=1: a continuation draw has another %s than its full setup\n", what);
        else
            WARN_LIMIT(32,
                       "vulkan: draw_state_check=1: a continuation draw has another %s than its full setup (the "
                       "full setup's reason to keep no continuation: %s)\n",
                       what, unkept >= 0 ? nk[unkept] : "none");
    }
}
/* whether ke, an entry of another vertex format than k0's (the draw before's), draws with k0's pipeline, shaders,
   fragment key and target formats, and has its empty attributes as this draw's are (kr_holds' check) */
static int cont_entry_same_s(const DsState* ds, const DrawKept* ke, const DrawKept* k0, int allow_pipe,
                             const struct ContState* s) {
    if (!ke->pipe || (!allow_pipe && ke->pipe != s->pipe)) return 0;
    if (ke->pipe != s->pipe &&
        (ke->k.advanced.operation || ke->k.logic_op || ke->k.ncolor != k0->k.ncolor || ke->k.samples != k0->k.samples ||
         ke->k.coverage_to_color != k0->k.coverage_to_color || ke->k.fs_spec != k0->k.fs_spec ||
         memcmp(&ke->k.coverage, &k0->k.coverage, sizeof ke->k.coverage) ||
         memcmp(&ke->k.sample_locations, &k0->k.sample_locations, sizeof ke->k.sample_locations) ||
         (s->fetch && !g_vk.vertex_input_dynamic)))
        return 0;
    return draw_shaders_same(&ke->sh, &s->sh) && ke->fs == s->fs && ke->k.fetch == s->fetch &&
           !memcmp(&ke->fkey, &k0->fkey, sizeof ke->fkey) && !memcmp(&ke->tf, &k0->tf, sizeof ke->tf) &&
           attributes_empty(&ds->vbuf, &ds->vfmt, s->vs->si.in_mask) == ke->plan.empty;
}
static int cont_entry_same(const DsState* ds, const DrawKept* ke, const DrawKept* k0, int allow_pipe) {
    return cont_entry_same_s(ds, ke, k0, allow_pipe, &g_cont);
}
/* the streams of a draw that moved them, as the full setup's draw_vbufs takes them. A stream of another stride than
   the guest's is copied by a dispatch (restride), which ends the pass: the full setup takes those */
static int cont_streams(const DsState* ds, const DrawCall* dc, const VertexPlan* pl, u64 c1, VkBuffer* vbuf,
                        VkDeviceSize* voff, VkDeviceSize* vsize, int* fixed) {
    for (u32 b = 0; b < pl->vi.nbind; b++)
        if (pl->guest_stride[b]) return 0;
    return draw_vbufs(ds, dc, pl, g_cont.fetch, 1, dc->first, dc->count, dc->base_vertex, dc->base_instance,
                      dc->instances, 0, c1, vbuf, voff, vsize, fixed);
}
/* the record of the draw before's vertex program (table_words' last of the stage), with these streams' attribute
   words (fetch_records), as stage_set writes them at SH_RECORD_ATTR. Its global buffers, scratch and texture words
   stay: the binds did not move. It gives the record's words */
static u32 cont_record(const VertexPlan* pl, const VkBuffer* vbuf, const VkDeviceSize* voff,
                       const VkDeviceSize* vsize, u32* rec) {
    u32 attr[32][4], divisor[32];
    fetch_records(pl, vbuf, voff, vsize, attr, divisor);
    const u32 n = g_table_words[t_rc][0].n;
    memcpy(rec, g_table_words[t_rc][0].words, n * sizeof *rec);
    u32* at = rec + SH_RECORD_ATTR;
    for (u32 m = g_cont.vs->si.fetch_attrs; m; m &= m - 1, at += SH_ATTR_WORDS) {
        const u32 i = snx_ctz32(m);
        at[0] = attr[i][0], at[1] = attr[i][1], at[2] = attr[i][2], at[3] = attr[i][3];
        at[4] = divisor[i];
    }
    return n;
}
/* the record written again (cont_record) in the vertex stage's own part of the ring, as table_words writes it. The
   copy must land in the stage's words window, which the bound set holds: a window that moves needs a new set. It
   gives the copy's place in the window, in 16-byte units (SH_PUSH_TEX_WORDS) */
static int cont_words(const VertexPlan* pl, const VkBuffer* vbuf, const VkDeviceSize* voff,
                      const VkDeviceSize* vsize, u32* words_at) {
    u64 base[33];
    const VkBuffer mir_buf = vk_mirror_buffer();
    const u64 mir_addr = g_vk_mir_addr;
    for (u32 b = 0; b < pl->vi.nbind; b++)
        base[b] = vbuf[b] && vsize[b] ? (vbuf[b] == mir_buf ? mir_addr : vk_buffer_address(vbuf[b])) + voff[b] : 0;
    u32 loc_addr[32][3];
    const u32 fetch_attrs = g_cont.vs->si.fetch_attrs;
    for (u32 m = fetch_attrs; m; m &= m - 1) {
        const u32 i = snx_ctz32(m);
        loc_addr[i][0] = loc_addr[i][1] = loc_addr[i][2] = 0;
    }
    for (u32 a = 0; a < pl->vi.nattr; a++) {
        const u32 loc = pl->vi.attr[a].loc, b = pl->vi.attr[a].binding, off = pl->vi.attr[a].offset;
        if (!(fetch_attrs >> loc & 1) || !base[b] || vsize[b] <= off) continue;
        const u64 at = base[b] + off, len = vsize[b] - off;
        loc_addr[loc][0] = (u32)at;
        loc_addr[loc][1] = (u32)(at >> 32);
        loc_addr[loc][2] = len > 0xFFFFFFFFu ? 0xFFFFFFFFu : (u32)len;
    }
    u32 attrs[32 * SH_ATTR_WORDS];
    u32 na = 0;
    for (u32 m = fetch_attrs; m; m &= m - 1, na++) {
        const u32 i = snx_ctz32(m);
        u32* const dst = attrs + na * SH_ATTR_WORDS;
        dst[0] = loc_addr[i][0];
        dst[1] = loc_addr[i][1];
        dst[2] = loc_addr[i][2];
        dst[3] = pl->fetch[i];
        dst[4] = pl->divisor[i];
    }
    const u32 n = g_table_words[t_rc][0].n, bytes = (n * 4 + 15) & ~15u;
    VkBuffer b = g_table_words[t_rc][0].b;
    u64 o = g_table_words[t_rc][0].o;
    if (b != g_cb_windows[t_rc][0][CB_WINDOW_WORDS].b || g_table_words[t_rc][0].frame != vk_frame_id() + 1 ||
        (na && memcmp(attrs, g_table_words[t_rc][0].words + SH_RECORD_ATTR, na * SH_ATTR_WORDS * 4))) {
        u8* data = vk_stage_upload_own(bytes, 16, VK_UPLOAD_WORDS, &b, &o);
        if (!data) return 0;
        if (na) memcpy(g_table_words[t_rc][0].words + SH_RECORD_ATTR, attrs, na * SH_ATTR_WORDS * 4);
        memcpy(data, g_table_words[t_rc][0].words, n * 4);
        if (bytes > n * 4) memset(data + n * 4, 0, bytes - n * 4);
        snx_le32_array(data, n);
        g_table_words[t_rc][0].frame = vk_frame_id() + 1;
        g_table_words[t_rc][0].b = b;
        g_table_words[t_rc][0].o = o;
        g_cont.tw_b = b;
        g_cont.tw_o = o;
    }
    const CbWindow* const w = &g_cb_windows[t_rc][0][CB_WINDOW_WORDS];
    if (w->b != b || w->frame != vk_frame_id() + 1 || o < w->base || o + bytes > w->base + w->range ||
        ((o - w->base) & 15)) {
        g_cont.words_ok = 0;
        return 0;
    }
    *words_at = (u32)((o - w->base) >> 4);
    g_cb_offsets[t_rc][0][CB_WINDOW_WORDS] = (u16)*words_at;
    return 1;
}
/* the block's words of the dynamic state and the viewports (pc_dynamic), little-endian */
static void cont_pc_dynamic(const DsState* ds, u8* block) {
    float pc[SH_PUSH_BYTES_TABLE / 4] = {0};
    pc_dynamic(ds, pc);
    for (u32 i = 0; i < PC_DYNAMIC_WORDS; i++) {
        u32 w;
        memcpy(&w, &pc[g_pc_dynamic[i]], sizeof w);
        snx_st_le32(block + 4 * g_pc_dynamic[i], w);
    }
}
/* vk_cont_retex: the short setup of a draw whose fragment textures moved (kr_retex gave the kept resolve the new
   ones, of the same fragment variant). Each slot of the program must be one that the pool map serves with its TIC's
   state (tic_check, TIC_COLD): no descriptor and no texture word of the slot changes then, and the fragment set, its
   words and the block's own bits stay the draw before's. The slots' work is what stage_set_ does for a cold slot: the
   read notes, the layout use, the touch of the map's slot and the count. Else the full setup. In one game's world 930
   draws a present took the full setup only because their fragment textures moved. Here about 910 a present take the
   short setup at about 2.15 us, where the full setup took about 5 us: fs_key in kr_retex is most of the rest */
static int cont_ftex(const DsState* ds) {
    const VkSh* fs = g_cont.fs;
    const KeptResolve* r = kr_last();
    if (!fs || g_cont.map_state != 1 || map_own_any(g_cont.map_own[1], r->p.nf) || g_predraw[t_rc].phase ||
        g_predraw[t_rc].probe || g_capture_draw.images || !(g_cont.sampled_general || g_vk.has_unified_layouts) ||
        ds->bind.smp_mode || !g_spirv_translate.tex_table || !(fs->si.tex_table & SH_TEX_TABLE_MAP)) {
        g_cont_ftex[2]++;
        return 0;
    }
    const int nt = fs->si.ntex > SH_MAXTEX ? SH_MAXTEX : fs->si.ntex;
    u32 slot[SH_MAXTEX];
    TicState* tics[SH_MAXTEX];
    if (nt != r->p.nf) {
        g_cont_ftex[1]++;
        return 0;
    }
    const TicNow tnow = tic_now();
    for (int i = 0; i < nt; i++) {
        const ShTex* st = &fs->si.tex[i];
        const TexRes* fr = &r->p.fres[i];
        if ((st->flags & SNX_TEX_INDEXED) || !fr->have || !tic_slot_plain(&fs->si, i, &ds->bind, fr->handle)) {
            g_cont_ftex[1]++;
            return 0;
        }
        const int num = st->flags & 1                                     ? 1
                        : st->shadow || !((fs->si.tex_int_mask >> i) & 1) ? 0
                        : ((fs->si.tex_sint_mask >> i) & 1)               ? 2
                                                                          : 1;
        const u32 how = tic_how_of(&fs->si, i, vk_tex_view_type(st), num);
        tics[i] = tic_state_at(fr->handle);
        if (!tics[i] || tic_check(tics[i], ds, fr->handle, how, fr, g_cont.rt, g_cont.zt, g_cont.n,
                                  shader_map_class(st), st->shadow != 0, &tnow, &slot[i]) != TIC_COLD) {
            g_cont_ftex[1]++;
            return 0;
        }
    }
    for (int i = 0; i < nt; i++) { /* stage_set_'s cold slot */
        Surf* t = tics[i]->t;
        if (t->is_rt) note_read(t);
        bp_sampled(t);
        if (fs->si.tex[i].shadow && !g_settings.shadows) shadow_map_sampled(t);
        vk_surf_use_sampled_fast(t, VK_IMAGE_LAYOUT_GENERAL, 0);
        vk_table_touch(slot[i]);
        vk_pool_gpu_count(VK_POOL_GPU_MAP);
        g_tic.n.cold++;
    }
    if (g_tex_part_last[t_rc][ST_FS]) {
        g_tex_part_last[t_rc][ST_FS]->key = 0; /* the stage's kept part is of the textures before */
        g_tex_part_last[t_rc][ST_FS] = NULL;
    }
    g_cont_ftex[0]++;
    return 1;
}
/* fused kr_retex + cont_ftex fast path when pool_map is active, no slot uses its own word, no feedback loop or
   draw_state_check is active, and every new fragment handle is TIC_COLD with a trivial FsKey */
static __attribute__((noinline)) int kr_retex_tic_fast(KeptResolve* r, const DsState* ds, const struct ContState* cs,
                                                       const u8* host, u32 lo, const u32* pre_h, int only_changed) {
    const VkSh* const s0 = r->p.sh.fs0;
    const VkSh* const fs = cs->fs;
    if (!s0 || !fs || !r->p.last || cs->map_state != 1 || cs->fb || g_settings.draw_state_check ||
        g_predraw[t_rc].phase || g_predraw[t_rc].probe || g_capture_draw.images ||
        !(cs->sampled_general || g_vk.has_unified_layouts) || ds->bind.smp_mode ||
        !g_spirv_translate.tex_table || !(fs->si.tex_table & SH_TEX_TABLE_MAP) || s0->si.nimg ||
        s0->si.tex_query_mask || r->p.fk.predraw || r->p.fk.advanced_blend || r->p.fk.tm || r->p.fk.ts ||
        r->p.fk.dm || r->p.fk.rect || r->p.fk.df || r->p.fk.minmax || r->p.fk.queried || !r->fvalid || r->ds != ds)
        return 0;
    const int nt = fs->si.ntex > SH_MAXTEX ? SH_MAXTEX : fs->si.ntex;
    const int n0 = s0->si.ntex > SH_MAXTEX ? SH_MAXTEX : s0->si.ntex;
    if (nt != r->p.nf || nt != n0 || map_own_any(cs->map_own[1], nt)) return 0;
    if (!vk_pool_gpu_same(vk_frame_id(), cs->map_address, cs->map_header)) return 0;
    u32 h_buf[SH_MAXTEX];
    const u32* h = pre_h;
    if (!h) {
        if (host) {
            for (int i = 0; i < nt; i++) h_buf[i] = snx_ld_le32(host + (s0->si.tex[i].cbuf_off - lo) * 4);
        } else {
            tex_handles(ds, 4, ds->bind.tex_bank, &s0->si, nt, h_buf);
            if (!memcmp(h_buf, r->fhandles, (size_t)nt * sizeof *h_buf)) return 0;
        }
        h = h_buf;
    }
    const TicNow tnow = tic_now();
    TicState* tics[SH_MAXTEX];
    u32 slot[SH_MAXTEX];
    u64 chg_mask = 0;
    for (int i = 0; i < nt; i++) {
        if (only_changed && h[i] == r->fhandles[i]) continue;
        chg_mask |= 1ull << i;
        const ShTex* const st = &fs->si.tex[i];
        if (fs != s0 && !tex_same_handle(st, &s0->si.tex[i])) return 0;
        if (!tic_slot_plain(&fs->si, i, &ds->bind, h[i])) return 0;
        const VkImageViewType want = vk_tex_view_type(st);
        const int num = st->flags & 1                                     ? 1
                        : st->shadow || !((fs->si.tex_int_mask >> i) & 1) ? 0
                        : ((fs->si.tex_sint_mask >> i) & 1)               ? 2
                                                                          : 1;
        const u32 how = tic_how_of(&fs->si, i, want, num);
        TicState* const tc = tic_state_at(h[i]);
        if (!tc || tic_check(tc, ds, h[i], how, NULL, (Surf**)cs->rt, cs->zt, cs->n, shader_map_class(st),
                             st->shadow != 0, &tnow, &slot[i]) != TIC_COLD)
            return 0;
        if (st->shadow ? !tc->t->f.depth : !tc->plain_num_ok) return 0;
        tics[i] = tc;
    }
    for (int i = 0; i < nt; i++) {
        if (!(chg_mask >> i & 1)) continue;
        Surf* const t = tics[i]->t;
        if (t->is_rt) note_read(t);
        bp_sampled(t);
        if (fs->si.tex[i].shadow && !g_settings.shadows) shadow_map_sampled(t);
        vk_surf_use_sampled_fast(t, VK_IMAGE_LAYOUT_GENERAL, 0);
        vk_table_touch(slot[i]);
        vk_pool_gpu_count(VK_POOL_GPU_MAP);
        g_tic.n.cold++;
        r->fhandles[i] = h[i];
        r->fover[i] = (TexOver){0};
        TexRes* const fr = &r->p.fres[i];
        fr->t = t;
        fr->handle = h[i];
        fr->have = 1;
        fr->over = 0;
        fr->slot = 0;
        fr->memo = tics[i]->memo;
        memcpy(fr->tic, tics[i]->tic, sizeof fr->tic);
        memcpy(fr->tsc, tics[i]->tsc, sizeof fr->tsc);
    }
    if (g_tex_part_last[t_rc][ST_FS]) {
        g_tex_part_last[t_rc][ST_FS]->key = 0;
        g_tex_part_last[t_rc][ST_FS] = NULL;
    }
    g_stats.n.tex[VK_TEX_KEPT] += (u64)nt;
    g_cont_ftex[0]++;
    g_kr_retexed = 2;
    return 1;
}
/* fast kr_holds for cont_draw when found == g_cont.found and last0 == g_cont.cur: skips checks cont_draw already made
   (groups, owner, kr_call, pass saves) and reads plain fragment texture handles directly from cached host memory */
static int cont_kr_holds(const DsState* ds, const DrawCall* dc, const DrawKept* k0, u32 m, u32 moved, u32 epoch) {
    KeptResolve* const r = kr_last();
    if (!r->valid || r->p.found != g_cont.found || g_cont.has_saves)
        return kr_holds(ds, dc, g_cont.found, g_cont.found, k0, CONT_INPUTS & ~KR_FREE, 1);
    if ((m & (1u << DS_BIND)) &&
        memcmp(&ds->bind.tex_pool, &r->bind.tex_pool, offsetof(DsBindings, cpu) - offsetof(DsBindings, tex_pool))) {
        g_kr_stats.why[KR_CALL]++;
        return 0;
    }
    if (ds->gen[DS_DYNAMIC] != r->gen[DS_DYNAMIC] && kr_dyn_key(&ds->dyn) != r->dyn_key) {
        g_kr_stats.why[KR_GROUPS]++;
        return 0;
    }
    int need_ix = 0;
    const u64 cur_surf = atomic_load_explicit(&g_vk_surf_epoch, memory_order_relaxed);
    const u64 cur_shgen = g_vk.shader_generation, cur_fold = vk_shader_fold_gen(), cur_heaps = (u64)vk_heaps();
    PrepStamps cur_st;
    int have_cur_st = 0;
    if (!r->p.nf) {
        if (r->p.st.ww_epoch != epoch || r->p.st.shader_gen != cur_shgen || cur_surf != r->p.st.surf_epoch ||
            r->p.st.fold_gen != cur_fold || r->p.st.heaps != cur_heaps) {
            g_kr_stats.why[KR_STAMPS]++;
            return 0;
        }
    } else {
        const u64 gw = gpu_mem_generation();
        if (r->p.st.ww_epoch != epoch || r->p.st.shader_gen != cur_shgen || cur_surf != r->p.st.surf_epoch ||
            r->p.st.fold_gen != cur_fold || r->p.st.heaps != cur_heaps) {
            g_kr_stats.why[KR_STAMPS]++;
            return 0;
        }
        const u64 cur_adds =
            atomic_load_explicit(&g_pend_any.adds, memory_order_acquire) + (vk_uma_fast() ? vk_uma_writes() : 0);
        const u64 cur_cs = vk_compute_adds(), cur_gfx = vk_buf_adds(), cur_img = vk_gfx_image_adds(),
                  cur_take = vk_rt_take_gen(), cur_mirror = vk_mirror_write_gen(), cur_pages = vk_pages_written();
        const u64 cur_pres = g_vk_present;
        if (gw != r->p.st.gw || r->p.st.submit != g_cont.submit || r->p.st.frame != g_cont.frame ||
            r->p.st.present != cur_pres || cur_adds != r->p.st.adds || cur_cs != r->p.st.cs_adds ||
            cur_gfx != r->p.st.gfx_adds || cur_img != r->p.st.img_adds || cur_take != r->p.st.take ||
            cur_mirror != r->p.st.mirror || cur_pages != r->p.st.pages) {
            need_ix = 1;
            cur_st = (PrepStamps){.gw = gw,
                                  .adds = cur_adds,
                                  .cs_adds = cur_cs,
                                  .gfx_adds = cur_gfx,
                                  .img_adds = cur_img,
                                  .take = cur_take,
                                  .submit = vk_submit_number(),
                                  .mirror = cur_mirror,
                                  .pages = cur_pages,
                                  .frame = vk_frame_id(),
                                  .surf_epoch = cur_surf,
                                  .ww_epoch = epoch,
                                  .present = cur_pres,
                                  .shader_gen = cur_shgen,
                                  .fold_gen = cur_fold,
                                  .heaps = cur_heaps};
            have_cur_st = 1;
        }
    }
    const VkSh* const s0 = r->p.sh.fs0;
    if (s0) {
        int handled = 0;
        if (r->fvalid && r->ds == ds && g_cont.ftex_ok && ds->bind.tex_bank == g_cont.ftex_bank &&
            !ds_cb_inline(ds, 4, g_cont.ftex_bank).bytes && gmmu_changes() == g_cont.ftex_mmu) {
            const u64 cbv_adds_key = cbv_adds_now() + 1;
            const u64 cur_a = ds->bind.cb_addr[4][g_cont.ftex_bank];
            int ftex_ready = cur_a == g_cont.ftex_addr;
            if (!ftex_ready && !g_cont.ftex_cbv && cur_a) {
                const u64 gva = cur_a + (u64)g_cont.ftex_lo * 4;
                const u32 len = g_cont.ftex_len;
                u64 cpu = 0;
                if (gmmu_run(gva, len, &cpu) == len && !pend_hit_guest(&g_vk_cbv_pend, cpu, len) &&
                    !pend_hit_guest(&g_pend_any, cpu, len) && (!own_any() || !own_trapped(cpu, len))) {
                    g_cont.ftex_addr = cur_a;
                    g_cont.ftex_cpu = cpu;
                    g_cont.ftex_host = GP(cpu);
                    g_cont.ftex_wgen = vk_cbv_wgen();
                    g_cont.ftex_no_cbv_adds = cbv_adds_key;
                    ftex_ready = 1;
                }
            }
            if (ftex_ready) {
                int cbv_ok = !g_cont.ftex_cbv && g_cont.ftex_no_cbv_adds == cbv_adds_key;
                if (!cbv_ok) {
                    const u64 w = vk_cbv_wgen();
                    if (!g_cont.ftex_cbv || vk_cbv_lands() == g_cont.ftex_lands) {
                        if (w == g_cont.ftex_wgen) {
                            cbv_ok = 1;
                        } else if (!pend_hit_guest(&g_vk_cbv_pend, g_cont.ftex_cpu, g_cont.ftex_len)) {
                            g_cont.ftex_wgen = w;
                            if (!g_cont.ftex_cbv) g_cont.ftex_no_cbv_adds = cbv_adds_key;
                            cbv_ok = 1;
                        } else if (!vk_cbv_since(g_cont.ftex_cpu, g_cont.ftex_len, g_cont.ftex_wgen)) {
                            g_cont.ftex_wgen = w;
                            cbv_ok = 1;
                        }
                    }
                }
                if (cbv_ok) {
                int same = 1;
                if (!g_cont.ftex_cbv) {
                    const u8* const fhost = g_cont.ftex_host;
                    const u16* const foff = g_cont.ftex_off;
                    for (int i = 0; i < r->p.nf; i++) {
                        if (snx_ld_le32(fhost + foff[i]) != r->fhandles[i]) {
                            same = 0;
                            break;
                        }
                    }
                }
                if (same) {
                    if (need_ix) {
                        const TexStamps tnow = {.gw = cur_st.gw,
                                                .adds = cur_st.adds,
                                                .img_adds = cur_st.img_adds,
                                                .take = cur_st.take,
                                                .present = cur_st.present,
                                                .surf_epoch = cur_st.surf_epoch,
                                                .ww_epoch = epoch,
                                                .map = gpu_map_gen_fast()};
                        if (!kr_tex_ix_holds_at(r, ds, &tnow)) {
                            if (g_cont.map_state != 1 || map_own_any(g_cont.map_own[1], r->p.nf) ||
                                !kr_retex_tic_fast(r, ds, &g_cont, g_cont.ftex_host, g_cont.ftex_lo, NULL, 0)) {
                                g_kr_stats.why[KR_STAMPS]++;
                                return 0;
                            }
                        }
                        r->p.st = cur_st;
                    }
                    if (g_cont.ftex_has_over && !fs_last_holds(r->p.fres, r->fover, r->p.nf, epoch)) {
                        g_kr_stats.why[KR_HANDLES]++;
                        return 0;
                    }
                    handled = 1;
                } else {
                    if (g_cont.map_state != 1 || map_own_any(g_cont.map_own[1], r->p.nf) ||
                        (!kr_retex_tic_fast(r, ds, &g_cont, g_cont.ftex_host, g_cont.ftex_lo, NULL, !need_ix) &&
                         !kr_retex_from_host(r, ds, g_cont.ftex_host, g_cont.ftex_lo))) {
                        g_kr_stats.why[KR_HANDLES]++;
                        return 0;
                    }
                    if (need_ix) {
                        if (have_cur_st)
                            r->p.st = cur_st;
                        else
                            prep_stamps(&r->p.st);
                    }
                    if (r->fvalid) {
                        g_cont.ftex_has_over = 0;
                        g_cont.ftex_has_rt = 0;
                        for (int i = 0; i < r->p.nf; i++) {
                            if (r->fover[i].rt) g_cont.ftex_has_over = 1;
                            if ((r->p.fres[i].t && r->p.fres[i].t->is_rt) || (r->fover[i].rt && r->fover[i].copy))
                                g_cont.ftex_has_rt = 1;
                        }
                    } else {
                        g_cont.ftex_has_over = 1;
                        g_cont.ftex_has_rt = 1;
                    }
                    handled = 1;
                }
            }
            }
        }
        if (!handled) {
            int retexed = 0;
            if (need_ix) {
                const TexStamps tnow = {.gw = cur_st.gw,
                                        .adds = cur_st.adds,
                                        .img_adds = cur_st.img_adds,
                                        .take = cur_st.take,
                                        .present = cur_st.present,
                                        .surf_epoch = cur_st.surf_epoch,
                                        .ww_epoch = epoch,
                                        .map = gpu_map_gen_fast()};
                if (!kr_tex_ix_holds_at(r, ds, &tnow)) {
                    if (g_cont.map_state != 1 || map_own_any(g_cont.map_own[1], r->p.nf) ||
                        (!kr_retex_tic_fast(r, ds, &g_cont, NULL, 0, NULL, 0) && !kr_retex(r, ds))) {
                        g_kr_stats.why[KR_STAMPS]++;
                        return 0;
                    }
                    retexed = 1;
                }
                r->p.st = cur_st;
            }
            if (!retexed) {
                int h_ok = 0, h_same = 0;
                u32 h[SH_MAXTEX];
                int have_h = 0;
                if (r->fvalid && r->ds == ds) {
                    tex_handles(ds, 4, ds->bind.tex_bank, &s0->si, r->p.nf, h);
                    have_h = 1;
                    if (!memcmp(h, r->fhandles, (size_t)r->p.nf * sizeof *h)) {
                        h_same = 1;
                        h_ok = fs_last_holds(r->p.fres, r->fover, r->p.nf, epoch);
                    }
                }
                if (!h_ok) {
                    if (g_cont.map_state != 1 || map_own_any(g_cont.map_own[1], r->p.nf) ||
                        (!kr_retex_tic_fast(r, ds, &g_cont, NULL, 0, have_h ? h : NULL, !need_ix && !h_same) &&
                         !(have_h ? kr_retex_handles(r, ds, h) : kr_retex(r, ds)))) {
                        g_kr_stats.why[KR_HANDLES]++;
                        return 0;
                    }
                }
            }
            cont_ftex_capture(ds, r);
        }
    }
    if ((moved & (1u << DS_VBUF | 1u << DS_VFORMAT)) &&
        attributes_empty(&ds->vbuf, &ds->vfmt, r->p.sh.vs->si.in_mask) != k0->plan.empty) {
        g_kr_stats.why[KR_OTHER]++;
        return 0;
    }
    return 1;
}
static KeptResolve* kr_lookup_found(u32 found) {
    if (!found) return NULL;
    if (g_kr[t_rc].cur_valid && kr_last()->p.found == found) return kr_last();
    const u32 base = kr_set_idx(found);
    for (u32 w = 0; w < KR_WAYS; w++) {
        KeptResolve* const e = &g_kr[t_rc].e[base + w];
        if (e->valid && e->p.found == found) return e;
    }
    return NULL;
}
static int cont_surf_compat(const Surf* a, const Surf* b) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    return a->w == b->w && a->h == b->h && a->sw == b->sw && a->sh == b->sh &&
           a->msaa == b->msaa && a->f.vk == b->f.vk && !a->predraw && !b->predraw;
}
static __attribute__((noinline)) int cont_hist_match(const DsState* ds, const DrawCall* dc, VkCommandBuffer cb,
                                                     u32 epoch, u32* found_io, int* have_key_io, int do_find,
                                                     u32* m_out, u32* writes_out, int* need_begin_out,
                                                     Surf** out_rt, Surf** out_zt, u32* out_n) {
    *need_begin_out = 0;
    if (epoch != g_stats.epoch || dc->shading_rate) {
        g_cont.hist_why[0]++;
        return -1;
    }
    if (do_find) {
        *found_io = draw_find(ds, dc->topology, 0, epoch, 0, &g_cont_find.key, have_key_io);
        g_cont_find.serial = g_vk_drawing;
        g_cont_find.ds = ds;
        g_cont_find.found = *found_io;
        g_cont_find.topology = dc->topology;
        g_cont_find.epoch = epoch;
        g_cont_find.have = *have_key_io;
    }
    const u32 f = *found_io;
    if (!f) {
        g_cont.hist_why[1]++;
        return -1;
    }
    const u32 base = cont_hist_set(f);
    const u64 frame = vk_frame_id();
    const int heaps = vk_heaps();
    int cand[CONT_HIST_WAYS], ncand = 0, any_found = 0;
    int pre_sub = -1, pre_nl = 0;
    for (u32 w = 0; w < CONT_HIST_WAYS; w++) {
        const u32 c = base + w;
        if (g_cont_hist_found[c] != f) continue;
        any_found = 1;
        const struct ContState* const s = &g_cont_hist[c].s;
        if (!s->valid || s->ds != ds || s->owner != ds->owner) {
            if (pre_sub < 0) pre_sub = 7;
            continue;
        }
        if (s->frame != frame && (heaps || g_vk.has_descriptor_buffers || !s->sets_lasting)) {
            pre_sub = !s->sets_lasting ? 5 : 7;
            pre_nl = !s->sets_lasting && s->sets_not_last_why < 6 ? (int)s->sets_not_last_why : 0;
            continue;
        }
        cand[ncand++] = (int)c;
    }
    if (!any_found) {
        g_cont.hist_why[2]++;
        return -1;
    }
    if (!ncand) {
        g_cont.hist_why[4]++;
        if (pre_sub >= 0) g_cont.hist_sub[pre_sub]++;
        if (pre_sub == 5) g_cont.hist_nl[pre_nl]++;
        return -1;
    }
    const DrawKept* const k0 = &g_draw[t_rc].e[f];
    if (!k0->sh.vs) {
        g_cont.hist_why[3]++;
        return -1;
    }
    KeptResolve* const r = kr_lookup_found(f);
    if (!r) {
        g_cont.hist_why[3]++;
        return -1;
    }
    const int pass_open = g_rp[t_rc].open && g_rp[t_rc].begun && cb == vk_cmd_fast();
    const int pass_tgt_ok = pass_open && g_rp_tgt_ds[t_rc] == ds && g_rp_tgt_gen[t_rc] == ds->gen[DS_TARGETS];
    const u32 srgb = ds->tgt.srgb_write;
    Surf *want_rt[8], *want_zt;
    u32 want_n;
    int need_begin = 0;
    if (pass_tgt_ok) {
        want_n = g_rp[t_rc].n;
        memcpy(want_rt, g_rp[t_rc].rt, sizeof want_rt);
        want_zt = g_rp[t_rc].zt;
    } else {
        read_targets(ds, want_rt, &want_zt, &want_n);
        const int same_open = pass_open && want_n == g_rp[t_rc].n && want_zt == g_rp[t_rc].zt &&
                              srgb == g_rp[t_rc].srgb_write &&
                              (!want_n || !memcmp(want_rt, g_rp[t_rc].rt, want_n * sizeof(Surf*)));
        if (!same_open) {
            if (g_settings.draw_state_check || (!want_n && !want_zt) ||
                (want_zt && want_zt->sample_locations_compatible) ||
                (!g_settings.shadows && !want_n && want_zt && shadow_map(want_zt))) {
                g_cont.hist_why[0]++;
                return -1;
            }
            need_begin = 1;
        }
    }
    const u64 heap_epoch = heaps ? vk_descriptor_heaps_epoch() : 0;
    const u64 set_binds = g_vk.has_descriptor_buffers ? vk_rec_set_binds() : 0;
    const u64 forgets = vk_descriptor_heaps_forgets();
    const u32 inputs = CONT_INPUTS, pipe_groups = CONT_PIPE_GROUPS;
    for (int i = 1; i < ncand; i++) {
        const int key = cand[i];
        const u64 ku = g_cont_hist[key].use;
        int j = i - 1;
        while (j >= 0 && g_cont_hist[cand[j]].use < ku) {
            cand[j + 1] = cand[j];
            j--;
        }
        cand[j + 1] = key;
    }
    int best_miss = 4, best_sub = -1, best_nl = 0;
    for (int idx = 0; idx < ncand; idx++) {
        const int c = cand[idx];
        struct ContState* const s = &g_cont_hist[c].s;
        if (!s->valid || s->ds != ds || s->owner != ds->owner) {
            if (best_miss == 4 && best_sub < 0) best_sub = 7;
            continue;
        }
        const int cross_frame = s->frame != frame;
        if (cross_frame && (heaps || g_vk.has_descriptor_buffers || !s->sets_lasting)) {
            if (best_miss == 4) {
                best_sub = !s->sets_lasting ? 5 : 7;
                best_nl = !s->sets_lasting && s->sets_not_last_why < 6 ? (int)s->sets_not_last_why : 0;
            }
            continue;
        }
        if (s->heaps != heaps || s->heap_epoch != heap_epoch || s->set_binds != set_binds ||
            ((heaps || g_vk.has_descriptor_buffers || !s->sets_lasting) && s->forgets != forgets)) {
            if (best_miss == 4) best_sub = s->forgets != forgets ? 6 : 7;
            continue;
        }
        if (cross_frame && !s->push) {
            const int ring_match = !t_rc && g_draw_ring.b && s->block_b == g_draw_ring.b && s->block_base == 0 &&
                                   s->block_range == g_draw_ring.size;
            if (!ring_match &&
                (g_draw_block[t_rc].frame != frame + 1 || g_draw_block[t_rc].b != s->block_b ||
                 g_draw_block[t_rc].base != s->block_base || g_draw_block[t_rc].range != s->block_range)) {
                if (best_miss < 10) best_miss = 10;
                continue;
            }
        }
        const int want_zt_ro = need_begin ? 0 : g_rp[t_rc].zt_ro;
        const int exact_tgt = s->n == want_n && s->zt == want_zt &&
                              (!s->n || !memcmp(s->rt, want_rt, s->n * sizeof(Surf*)));
        int compat_tgt = 0;
        if (!exact_tgt && !need_begin && !s->fb && !s->predraw && !s->ftex_has_rt && !s->has_saves &&
            !g_rp[t_rc].fb && s->srgb_write == srgb && s->tgt_depth_fmt == ds->tgt.depth.format &&
            s->n == want_n && s->zt_ro == want_zt_ro && cont_surf_compat(s->zt, want_zt)) {
            compat_tgt = 1;
            for (u32 ti = 0; ti < want_n; ti++)
                if (!cont_surf_compat(s->rt[ti], want_rt[ti])) {
                    compat_tgt = 0;
                    break;
                }
        }
        const int same_tgt = s->gen[DS_TARGETS] == ds->gen[DS_TARGETS] || pass_tgt_ok ||
                             (s->tgt_depth_fmt == ds->tgt.depth.format && s->srgb_write == srgb &&
                              s->zt_ro == want_zt_ro && (exact_tgt || compat_tgt));
        if (!same_tgt) {
            if (best_miss < 5) best_miss = 5;
            continue;
        }
        if (need_begin) {
            if (s->ftex_has_rt || s->vnt || s->fb || s->zt_ro || s->predraw || s->has_saves || s->wr.n ||
                ((s->gn[0] || s->gn[1]) &&
                 (s->submit != vk_submit_number() || !s->gb_fast ||
                  s->gb_adds != atomic_load_explicit(&g_pend_any.adds, memory_order_acquire) +
                                    (vk_uma_fast() ? vk_uma_writes() : 0))) ||
                s->srgb_write != srgb || s->tgt_depth_fmt != ds->tgt.depth.format || !exact_tgt) {
                if (best_miss < 11) {
                    best_miss = 11;
                    best_sub = 8;
                }
                continue;
            }
        } else {
            const int fb_bad = s->fb && (g_vk.feedback_mode == VK_FEEDBACK_PREDRAW || (s->fb & ~g_rp[t_rc].fb) ||
                                         (!g_vk.has_local_read && feedback_due(s->fb, s->writes, 0)));
            const int pre_bad = s->predraw && !vk_predraw_holds(s->predraw);
            if (s->srgb_write != srgb || s->tgt_depth_fmt != ds->tgt.depth.format || fb_bad || pre_bad ||
                s->has_saves || s->zt_ro != want_zt_ro || !(exact_tgt || compat_tgt)) {
                if (best_miss < 11) {
                    best_miss = 11;
                    best_sub = pre_bad ? 9 : fb_bad ? 10 : 11;
                }
                continue;
            }
        }
        if (s->fetch) {
            const CbWindow* const ww = &g_cb_windows[t_rc][0][CB_WINDOW_WORDS];
            if (!s->words_ok || !ww->b || ww->frame != frame + 1 ||
                ww->b != s->words_b || ww->base != s->words_base || ww->range != s->words_range) {
                if (best_miss < 6) {
                    best_miss = 6;
                    best_sub = 0;
                }
                continue;
            }
        }
        u32 hm = 0;
        for (int k = 0; k < DS_GENS; k++) hm |= (u32)(ds->gen[k] != s->gen[k]) << k;
        if (s->varying && (hm & (1u << DS_DYNAMIC | 1u << DS_VIEWPORTS))) {
            if (best_miss < 8) best_miss = 8;
            continue;
        }
        if (!kr_call_same(dc, &s->dc)) {
            if (best_miss < 9) best_miss = 9;
            continue;
        }
        if (s->map_state == 1) {
            const u64 mframe = cross_frame ? frame : s->frame;
            if (!vk_pool_gpu_same(mframe, s->map_address, s->map_header)) {
                u64 address;
                u32 header;
                if (!cross_frame ||
                    !vk_pool_gpu_draw(ds->bind.tex_pool, ds->bind.tex_max, ds->bind.smp_pool, ds->bind.smp_max,
                                      &address, &header)) {
                    if (best_miss < 6) {
                        best_miss = 6;
                        best_sub = 1;
                    }
                    continue;
                }
                if (address != s->map_address || header != s->map_header) {
                    if (s->push || !g_spirv_translate.pool_map) {
                        if (best_miss < 6) {
                            best_miss = 6;
                            best_sub = 1;
                        }
                        continue;
                    }
                    s->map_address = address;
                    s->map_header = header;
                    snx_st_le32(s->block + SH_PUSH_BYTES_TABLE, (u32)address);
                    snx_st_le32(s->block + SH_PUSH_BYTES_TABLE + 4, (u32)(address >> 32));
                    snx_st_le32(s->block + SH_PUSH_BYTES_TABLE + 8, header);
                }
            }
        }
        if ((s->ftex_has_rt || s->vnt) &&
            atomic_load_explicit(&g_vk_texture_epoch, memory_order_relaxed) != s->tex_epoch) {
            if (best_miss < 6) {
                best_miss = 6;
                best_sub = 2;
            }
            continue;
        }
        if (s->wr.n && !vk_buf_cont_writable_holds(&s->wr)) {
            if (best_miss < 6) {
                best_miss = 6;
                best_sub = 3;
            }
            continue;
        }
        if ((s->gn[0] || s->gn[1]) && !cont_storage_same_s(ds, s)) {
            if (best_miss < 6) {
                best_miss = 6;
                best_sub = 4;
            }
            continue;
        }
        if ((cross_frame || s->forgets != forgets) && s->sets_lasting) {
            if (!(vk_rec_lasting_hold(s->vset, s->vset_h) && (!s->fs || vk_rec_lasting_hold(s->fset, s->fset_h)) &&
                  (!s->tset[0] || vk_rec_lasting_hold(s->tset[0], s->tset_h[0])) &&
                  (!s->tset[1] || vk_rec_lasting_hold(s->tset[1], s->tset_h[1])))) {
                s->sets_lasting = 0;
                if (best_miss < 10) best_miss = 10;
                continue;
            }
            s->forgets = forgets;
        }
        u32 kr_free = (inputs | pipe_groups) & ~KR_FREE;
        if (compat_tgt || (r->p.n == want_n && r->p.zt == want_zt &&
                           (!r->p.n || !memcmp(r->p.rt, want_rt, r->p.n * sizeof(Surf*)))))
            kr_free |= 1u << DS_TARGETS;
        if ((s->map_state != 1 || map_own_any(s->map_own[1], r->p.nf)) && s->fs && r->p.nf &&
            (!s->fhandles_hash || !r->fvalid || fhandles_hash_of(r) != s->fhandles_hash)) {
            best_miss = 7;
            continue;
        }
        int why = KR_NONE;
        g_kr_retexed = 0;
        const int can_retex = !need_begin && !compat_tgt && !s->fb && s->map_state == 1 &&
                              !map_own_any(s->map_own[1], r->p.nf);
        if (!kr_entry_holds(r, ds, dc, f, k0, kr_free, can_retex, can_retex ? s : NULL, &why)) {
            best_miss = 7;
            continue;
        }
        g_kr[t_rc].cur = (u32)(r - g_kr[t_rc].e);
        g_kr[t_rc].cur_valid = 1;
        *m_out = hm;
        u32 wmask = s->writes;
        if (hm & (1u << DS_BLEND)) {
            wmask = 0;
            for (u32 ti = 0; ti < want_n; ti++)
                if (want_rt[ti] && (ds->blend.mask[ti] & 0xF)) wmask |= 1u << ti;
        }
        *writes_out = wmask;
        *need_begin_out = need_begin;
        if (out_n) {
            *out_n = want_n;
            *out_zt = want_zt;
            for (u32 ti = 0; ti < 8; ti++) out_rt[ti] = ti < want_n ? want_rt[ti] : NULL;
        }
        return c;
    }
    g_cont.hist_why[best_miss]++;
    if (best_sub >= 0 && ((best_miss == 4 && best_sub >= 5 && best_sub <= 7) ||
                          (best_miss == 6 && best_sub >= 0 && best_sub <= 4) ||
                          (best_miss == 11 && best_sub >= 8 && best_sub <= 11))) {
        g_cont.hist_sub[best_sub]++;
        if (best_miss == 4 && best_sub == 5) g_cont.hist_nl[best_nl]++;
    }
    return -1;
}
static __attribute__((noinline)) int cont_rebound_activate(const DsState* ds, const DrawCall* dc,
                                                           VkCommandBuffer* cb_io, u32 epoch, u32* found_io,
                                                           int* have_key_io, int do_find, u32* m_out, u32* writes_out,
                                                           int* need_begin_out) {
    if ((!g_rp[t_rc].open || !g_rp[t_rc].begun || *cb_io != vk_cmd_fast()) && ds->tgt.depth.format &&
        ds->tgt.depth.gva && g_vk.sample_locations.available && !g_vk.props.limits.standardSampleLocations) {
        g_cont.hist_why[0]++;
        return 0;
    }
    cont_hist_flush();
    int need_begin = 0;
    Surf *want_rt[8], *want_zt = NULL;
    u32 want_n = 0;
    const int hist_i = cont_hist_match(ds, dc, *cb_io, epoch, found_io, have_key_io, do_find, m_out, writes_out,
                                       &need_begin, want_rt, &want_zt, &want_n);
    if (hist_i < 0) return 0;
    *need_begin_out = need_begin;
    cont_state_copy(&g_cont, &g_cont_hist[hist_i].s);
    g_cont.n = want_n;
    g_cont.zt = want_zt;
    memcpy(g_cont.rt, want_rt, sizeof g_cont.rt);
    g_cont_hist[hist_i].use = ++g_cont_hist_use;
    const u64 frame = vk_frame_id();
    if (g_cont.fetch) {
        g_table_words[t_rc][0].n = g_cont.tw_n;
        g_table_words[t_rc][0].frame = g_cont.frame + 1;
        g_table_words[t_rc][0].b = g_cont.tw_b;
        g_table_words[t_rc][0].o = g_cont.tw_o;
        memcpy(g_table_words[t_rc][0].words, g_cont.tw_words,
               g_cont.tw_n * sizeof g_table_words[t_rc][0].words[0]);
        if (g_cont.frame != frame) {
            const CbWindow* const ww = &g_cb_windows[t_rc][0][CB_WINDOW_WORDS];
            g_cont.words_b = ww->b;
            g_cont.words_base = ww->base;
            g_cont.words_range = ww->range;
        }
    }
    if (g_cont.frame != frame) {
        g_cont.frame = frame;
        g_cont.submit = vk_submit_number();
    }
    g_cont_hist_dirty = 0;
    return 1;
}
static __attribute__((noinline)) void cont_rebound_bind(VkCommandBuffer cb, const DsState* ds, const DrawCall* dc,
                                                        const DrawKept* ke, const VkBuffer* vbuf,
                                                        const VkDeviceSize* voff, const VkDeviceSize* vsize,
                                                        int restart) {
    vk_draw_run_end();
    if (g_cont.fb && g_vk.has_local_read && g_vk.feedback_mode == VK_FEEDBACK_INTERLOCK)
        feedback_order(g_cont.fb, g_cont.writes, 0);
    const u64 heap_epoch = vk_descriptor_heaps_epoch();
    const int fresh = g_dyn[t_rc].cb != vk_cb_begun() ||
                      (vk_heaps() && g_dyn[t_rc].heap_epoch != heap_epoch) ||
                      g_dyn[t_rc].heaps != vk_heaps();
    if (fresh) {
        memset(&g_dyn[t_rc], 0, sizeof g_dyn[t_rc]);
        g_dyn[t_rc].cb = vk_cb_begun();
        g_dyn[t_rc].heap_epoch = heap_epoch;
        g_dyn[t_rc].heaps = vk_heaps();
    }
    if (g_vk.has_descriptor_buffers && g_dyn[t_rc].set_binds != vk_rec_set_binds()) {
        memset(g_dyn[t_rc].sets, 0, sizeof g_dyn[t_rc].sets);
        g_dyn[t_rc].set_binds = vk_rec_set_binds();
    }
    if (fresh || g_dyn[t_rc].pipe != ke->pipe) {
        g_dyn[t_rc].pipe = ke->pipe;
        g_dyn[t_rc].blend_n = 0;
        rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, ke->pipe);
        if (ke->k.fetch) {
            if (!g_vk.vertex_input_dynamic) g_dyn[t_rc].vi_set = 0;
            g_dyn[t_rc].vb_n = 0;
        }
        g_cont.pipe = ke->pipe;
    }
    if (g_vk.dyn_pr) pr_dynamic(cb, &ke->k, !ds->dyn.depth_mode, fresh);
    if (g_vk.dyn_blend && ke->k.ncolor && !ke->k.advanced.operation) {
        VkPipelineColorBlendAttachmentState cba[8];
        vk_pipe_blend(&ke->k, cba);
        if (fresh || g_dyn[t_rc].blend_n != ke->k.ncolor ||
            memcmp(g_dyn[t_rc].blend, cba, ke->k.ncolor * sizeof *cba)) {
            g_dyn[t_rc].blend_n = ke->k.ncolor;
            memcpy(g_dyn[t_rc].blend, cba, ke->k.ncolor * sizeof *cba);
            rec_CmdSetColorBlendState(cb, ke->k.ncolor, cba);
        }
    }
    vk_vrs_draw(cb, dc->shading_rate);
    vk_descriptor_heaps_pipeline_state(vk_heaps());
    VkPipelineLayout layout = vk_pipeline_layout(ke->pipe, ke->k.arrays);
    if (g_vk.has_feedback_dynamic) {
        const VkImageAspectFlags fb_aspect = g_cont.fb ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_NONE;
        DYN(fb, fb_aspect, rec_CmdSetAttachmentFeedbackLoopEnableEXT(cb, fb_aspect));
    }
    if (g_dyn[t_rc].layout != layout) {
        memset(g_dyn[t_rc].sets, 0, sizeof g_dyn[t_rc].sets);
        g_dyn[t_rc].layout = layout;
    }
    VkDescriptorSet sets[2] = {g_cont.vset, g_cont.fset};
    if (fresh || g_dyn[t_rc].sets[0] != g_cont.vset ||
        (g_cont.fs && g_dyn[t_rc].sets[1] != g_cont.fset) || g_dyn[t_rc].ndyn != g_cont.ndyn ||
        memcmp(g_dyn[t_rc].dyn, g_cont.dyn, g_cont.ndyn * sizeof *g_cont.dyn) ||
        (g_vk.has_shader_objects &&
         (g_dyn[t_rc].dyn_passes != g_vk_passes || g_dyn[t_rc].dyn_clears != g_vk_clear_cmds))) {
        g_dyn[t_rc].sets[0] = g_cont.vset;
        g_dyn[t_rc].sets[1] = g_cont.fs ? g_cont.fset : VK_NULL_HANDLE;
        g_dyn[t_rc].ndyn = g_cont.ndyn;
        g_dyn[t_rc].dyn_passes = g_vk_passes;
        g_dyn[t_rc].dyn_clears = g_vk_clear_cmds;
        if (g_cont.ndyn) memcpy(g_dyn[t_rc].dyn, g_cont.dyn, g_cont.ndyn * sizeof *g_cont.dyn);
        vk_descriptors_bind(cb, layout, 0, g_cont.fs ? 2 : 1, sets, g_cont.ndyn, g_cont.dyn);
    }
    for (u32 t = 0; t < 2 && g_spirv_translate.split_sets; t++) {
        const int present = t == 0 || g_cont.fs != NULL;
        if (present && g_cont.tset[t] && (fresh || g_dyn[t_rc].sets[5 + t] != g_cont.tset[t])) {
            g_dyn[t_rc].sets[5 + t] = g_cont.tset[t];
            vk_descriptors_bind(cb, layout, 5 + t, 1, &g_cont.tset[t], 0, NULL);
        }
    }
    if (g_spirv_translate.tex_table) {
        VkDescriptorSet table = vk_table_set();
        const u32 at = g_spirv_translate.table_set;
        if (fresh || g_dyn[t_rc].sets[at] != table) {
            g_dyn[t_rc].sets[at] = table;
            if (vk_heaps()) {
            } else if (g_vk.has_descriptor_buffers)
                vk_descriptors_bind_table(cb, layout, at);
            else
                vk_descriptors_bind(cb, layout, at, 1, &table, 0, NULL);
        }
    }
    g_cont.polygon = (u32)ke->k.polygon;
    vbufs_bind(cb, &ke->plan, g_cont.fetch, 0, vbuf, voff, vsize, fresh);
    VkViewport viewport[GUEST_VIEWPORTS];
    const DrawDyn dd = {g_cont.topo, g_cont.writes_viewport, g_cont.polygon, restart, 1, 0, 0, 0, 0,
                        g_cont.fs_depth, g_cont.zt};
    draw_dynamic(cb, ds, dc, &dd, fresh, viewport);
}
static int cont_draw(const DsState* ds, const DrawCall* dc, DrawOwner* o) {
    const u64 t0 = __builtin_readcyclecounter();
    const u32 inputs = CONT_INPUTS, pipe_groups = CONT_PIPE_GROUPS;
    const u32 dyn_vp = 1u << DS_DYNAMIC | 1u << DS_VIEWPORTS;
    u32 m = 0, moved = 0, writes = 0;
    int vb_new = 0, rebound = 0, need_begin = 0, tier1_why = -1;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (!g_cont.valid)
        tier1_why = CONT_NONE;
    else if (!gpu_ds_adjacent())
        tier1_why = CONT_ADJACENT;
    else {
        for (int k = 0; k < DS_GENS; k++) m |= (u32)(ds->gen[k] != g_cont.gen[k]) << k;
        if (ds != g_cont.ds || ds->owner != g_cont.owner ||
            (m & ~(1u << DS_BIND | 1u << DS_INLINE | inputs | pipe_groups)))
            tier1_why = CONT_GROUPS;
        else {
            moved = m & (inputs | pipe_groups);
            if ((m & pipe_groups) &&
                (ds->blend.logic_op || dc->advanced_blend[0] || (dc->multisample_flags & DS_MS_COVERAGE_TO_COLOR) ||
                 ds->rkey.conservative || ds->rkey.depth_pixel_clamp || g_cont.varying || g_settings.draw_state_check))
                tier1_why = CONT_GROUPS;
            else {
                writes = g_cont.writes;
                if (m & (1u << DS_BLEND)) {
                    writes = 0;
                    for (u32 i = 0; i < g_cont.n; i++)
                        if (g_cont.rt[i] && (ds->blend.mask[i] & 0xF)) writes |= 1u << i;
                    if (g_cont.fb && writes != g_cont.writes) tier1_why = CONT_FEEDBACK;
                }
                if (tier1_why < 0) {
                    const u64 cur_last_inst = (u64)dc->base_instance + dc->instances;
                    vb_new = (moved & (1u << DS_VBUF | 1u << DS_VFORMAT)) ||
                             (!g_cont.vb_fixed || (g_cont.vb_fixed == 2 && cur_last_inst != g_cont.vb_last_inst));
                    if (g_cont.varying && (moved & (1u << DS_DYNAMIC | 1u << DS_VIEWPORTS)))
                        tier1_why = CONT_VARYING;
                    else if (g_cont.fetch && vb_new && !g_cont.words_ok)
                        tier1_why = CONT_FETCH;
                    else if (!dc->count || !dc->instances || dc->indexed != 1 || dc->indirect || dc->mesh ||
                             dc->xfb_control || o->pred || !kr_call_same(dc, &g_cont.dc))
                        tier1_why = CONT_CALL;
                    else {
                        if (!(g_cont.taken & 15u) || g_settings.submit_every || vk_uma_fast() || g_settings.draw_state_check)
                            vk_frame_check(); /* periodic submits: cont_draw uses ~512 B/draw and no sets */
                        cb = vk_cmd_fast();
                        if (!cont_pass_same(cb)) tier1_why = CONT_PASS;
                    }
                }
            }
        }
    }
    const u32 epoch = vk_ww_epoch();
    int have_key = 0;
    u32 found = 0;
    if (tier1_why >= 0) {
        if (!dc->count || !dc->instances || dc->indexed != 1 || dc->indirect || dc->mesh || dc->xfb_control ||
            o->pred) {
            if (tier1_why == CONT_NONE) {
                g_cont.why[CONT_NONE]++;
                return 0;
            }
            cont_hist_flush();
            return cont_no(tier1_why);
        }
        cb = vk_cmd_fast();
        if (g_settings.draw_state_check && (!g_rp[t_rc].open || !g_rp[t_rc].begun)) {
            g_cont.hist_why[0]++;
            if (tier1_why == CONT_NONE) {
                g_cont.why[CONT_NONE]++;
                g_cont.valid = 0;
                return 0;
            }
            cont_hist_flush();
            return cont_no(tier1_why);
        }
        if (!cont_rebound_activate(ds, dc, &cb, epoch, &found, &have_key, 1, &m, &writes, &need_begin)) {
            if (tier1_why == CONT_NONE) {
                g_cont.why[CONT_NONE]++;
                g_cont.valid = 0;
                return 0;
            }
            return cont_no(tier1_why);
        }
        if (tier1_why != CONT_PASS &&
            (!(g_cont.hist_hits & 15u) || g_settings.submit_every || vk_uma_fast() || g_settings.draw_state_check)) {
            vk_frame_check();
            if (need_begin)
                cb = vk_cmd_fast();
            else if (!g_rp[t_rc].open || !g_rp[t_rc].begun || vk_cmd_fast() != cb)
                return cont_no(CONT_PASS);
        }
        moved = m & (inputs | pipe_groups);
        vb_new = 1;
        rebound = 1;
    }
    /* the index type, which a draw that moved the indices takes again: only one Vulkan reads in place (the full
       setup's plain_index) */
    u32 isz = g_cont.isz;
    VkIndexType itype = g_cont.itype;
    int restart = ds->index.restart && g_cont.restart_ok;
    if (moved & 1u << DS_INDEX) {
        isz = ds->index.format == 0 ? 1 : ds->index.format == 1 ? 2 : 4;
        const u32 ones = isz == 1 ? 0xFFu : isz == 2 ? 0xFFFFu : 0xFFFFFFFFu, ri = ds->index.restart_index & ones;
        if (isz == 1 ? !(g_vk.has_index8 && (!ds->index.restart || (restart && ri == ones))) : restart && ri != ones)
            return cont_no(CONT_INDEX);
        itype = isz == 1 ? VK_INDEX_TYPE_UINT8_KHR : isz == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    }
    const u64 ia = ds->index.addr, iend = ds->index.end;
    if (iend < ia || (u64)dc->first + dc->count > ((iend - ia + 1) >> (isz >> 1)) || (isz == 1 && dc->count > (1u << 24)))
        return cont_no(CONT_INDEX);
    if (!rebound) {
        /* the draw before's resolve, by its checks (render_draw_main's) */
        if (epoch != g_stats.epoch) return cont_no(CONT_RESOLVE);
        const u32 last0 = g_draw[t_rc].last;
        /* fast path when the draw's groups, vertex format and viewports are all the draw before's (g_cont.found):
           skips draw_find's redundant group-gen, owner, topology, viewport and epoch checks */
        if (last0 && last0 == g_cont.cur && last0 == g_cont.found &&
            !(moved & (1u << DS_VIEWPORTS | pipe_groups))) {
            DrawKept* const e = &g_draw[t_rc].e[last0];
            if (e->sh.vs && e->fold_gen == vk_shader_fold_gen() && e->k.heaps == (u32)vk_heaps() &&
                e->epoch == epoch && e->shader_generation == g_vk.shader_generation) {
                int vf_ok = !(moved & (1u << DS_VFORMAT));
                if (!vf_ok) {
                    if (vertex_format_holds(&ds->vfmt, e)) {
                        e->gen[DS_VFORMAT] = ds->gen[DS_VFORMAT];
                        vf_ok = 1;
                    } else if (vertex_format_replan(e, ds)) {
                        e->gen[DS_VFORMAT] = ds->gen[DS_VFORMAT];
                        e->vf_held = 0;
                        vf_ok = 1;
                    }
                }
                if (vf_ok && ((g_cont.sh_trivial && !e->not_top) || draw_shaders_hold(e, ds, epoch))) {
                    g_stats.n.lookups++;
                    g_stats.n.last++;
                    found = last0;
                }
            }
        }
        if (!found) found = draw_find(ds, dc->topology, 0, epoch, 0, &g_cont_find.key, &have_key);
        g_cont_find.serial = g_vk_drawing;
        g_cont_find.ds = ds;
        g_cont_find.found = found;
        g_cont_find.topology = dc->topology;
        g_cont_find.epoch = epoch;
        g_cont_find.have = have_key;
        DrawKept* const ke0 = found ? &g_draw[t_rc].e[found] : NULL;
        const DrawKept* const k0 = &g_draw[t_rc].e[g_cont.found];
        g_kr_retexed = 0;
        int tier1_res_ok = 1, try_rebound = 1;
        if (!found || (found != g_cont.found && !cont_entry_same(ds, ke0, k0, (m & pipe_groups) != 0)))
            tier1_res_ok = 0;
        else if (found == g_cont.found && last0 == g_cont.cur) {
            if (!cont_kr_holds(ds, dc, k0, m, moved, epoch)) {
                tier1_res_ok = 0;
                try_rebound = 0;
            }
        } else if (!kr_holds(ds, dc, g_cont.found, last0 == g_cont.cur ? g_cont.found : last0, k0,
                             (inputs | pipe_groups) & ~KR_FREE, 1))
            tier1_res_ok = 0;
        if (!tier1_res_ok) {
            if (!try_rebound || !cont_rebound_activate(ds, dc, &cb, epoch, &found, &have_key, 0, &m, &writes, &need_begin)) {
                if (!try_rebound) cont_hist_flush();
                return cont_no(CONT_RESOLVE);
            }
            moved = m & (inputs | pipe_groups);
            vb_new = 1;
            rebound = 1;
            isz = g_cont.isz;
            itype = g_cont.itype;
            restart = ds->index.restart && g_cont.restart_ok;
            if (moved & 1u << DS_INDEX) {
                isz = ds->index.format == 0 ? 1 : ds->index.format == 1 ? 2 : 4;
                const u32 ones = isz == 1 ? 0xFFu : isz == 2 ? 0xFFFFu : 0xFFFFFFFFu,
                          ri = ds->index.restart_index & ones;
                if (isz == 1 ? !(g_vk.has_index8 && (!ds->index.restart || (restart && ri == ones)))
                             : restart && ri != ones)
                    return cont_no(CONT_INDEX);
                itype = isz == 1 ? VK_INDEX_TYPE_UINT8_KHR : isz == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
            }
            if (iend < ia || (u64)dc->first + dc->count > ((iend - ia + 1) >> (isz >> 1)) ||
                (isz == 1 && dc->count > (1u << 24)))
                return cont_no(CONT_INDEX);
        }
    }
    DrawKept* const ke = &g_draw[t_rc].e[found];
    const u64 ts1 = g_settings.draw_timing ? __builtin_readcyclecounter() : 0;
    /* the pool map's words, as the fragment set takes them (stage_set_): its page marks are taken there */
    if (g_cont.map_state == 1 && !vk_pool_gpu_same(g_cont.frame, g_cont.map_address, g_cont.map_header)) {
        u64 address;
        u32 header;
        if (!vk_pool_gpu_draw(ds->bind.tex_pool, ds->bind.tex_max, ds->bind.smp_pool, ds->bind.smp_max, &address,
                              &header))
            return cont_no(CONT_POOL);
        if (address != g_cont.map_address || header != g_cont.map_header) {
            if (g_cont.push || !g_spirv_translate.pool_map) return cont_no(CONT_POOL);
            g_cont.map_address = address;
            g_cont.map_header = header;
            snx_st_le32(g_cont.block + SH_PUSH_BYTES_TABLE, (u32)address);
            snx_st_le32(g_cont.block + SH_PUSH_BYTES_TABLE + 4, (u32)(address >> 32));
            snx_st_le32(g_cont.block + SH_PUSH_BYTES_TABLE + 8, header);
        }
    }
    if ((g_cont.ftex_has_rt || g_cont.vnt) &&
        atomic_load_explicit(&g_vk_texture_epoch, memory_order_relaxed) != g_cont.tex_epoch)
        return cont_no(g_cont.vnt ? CONT_VTEX : CONT_FTEX);
    if (!cont_storage_same(ds)) return cont_no(CONT_STORAGE);
    if (g_cont.wr.n && !vk_buf_cont_writable_holds(&g_cont.wr)) return cont_no(CONT_STORAGE);
    if (g_cont.vnt && !cont_vtex(ds)) return cont_no(CONT_VTEX);
    if (g_kr_retexed == 1 && !cont_ftex(ds)) return cont_no(CONT_FTEX);
    /* vk_cont_predraw: a draw that captures its targets before it draws (vk/predraw.c) takes the draw before's
       capture number, which its block holds, while no texture barrier or capture of other targets came since: the
       draws between two barriers share one number. Its side images and stamps stay bound. In one game's world 840 draws
       a present took the full setup only because the draw before them captured */
    if (g_cont.predraw && !vk_predraw_holds(g_cont.predraw)) return cont_no(CONT_PREDRAW);
    /* a feedback loop: the pass, its feedback slots and the dynamic state stay the draw before's. New fragment
       textures can move the slots, and a guest fragment barrier since the draw before asks for feedback_order's
       barrier, which ends the run: the full setup takes both */
    if (g_cont.fb && (g_kr_retexed || feedback_due(g_cont.fb, g_cont.writes, 0))) return cont_no(CONT_FEEDBACK);
    const int check = g_settings.draw_state_check != 0;
    if (check) { /* the full setup draws it, and compares (cont_compare) */
        memcpy(g_cont_shadow_block, g_cont.block, sizeof g_cont_shadow_block);
        if (moved & dyn_vp) cont_pc_dynamic(ds, g_cont_shadow_block);
        g_cont.isz = isz;
        g_cont.itype = itype;
        g_cont.shadow_words = 0;
        if (g_cont.fetch && vb_new) {
            VkBuffer vbuf[33];
            VkDeviceSize voff[33], vsize[33];
            int fixed;
            if (!cont_streams(ds, dc, &ke->plan, 0, vbuf, voff, vsize, &fixed)) return cont_no(CONT_VERTEX);
            g_cont.shadow_n = cont_record(&ke->plan, vbuf, voff, vsize, g_cont.shadow_rec);
            g_cont.shadow_words = 1;
        }
        g_cont.shadow = 1;
        g_cont.shadow_rebound = rebound;
        if (rebound) g_cont.passes = g_vk_passes;
        g_cont.shadow_pc0 = cont_pc0(ds, dc);
        g_cont.shadow_run_n = g_run.n;
        g_cont.valid = 0;
        return 0;
    }
    const u64 ts2 = g_settings.draw_timing ? __builtin_readcyclecounter() : 0;
    const u64 draw_gmmu = gmmu_changes();
    const u64 draw_pend_adds = atomic_load_explicit(&g_pend_any.adds, memory_order_acquire);
    const u64 draw_uma_w = vk_uma_fast() ? vk_uma_writes() : 0;
    const u64 draw_cbv_adds = cbv_adds_now();
    const u64 c1 = g_draw_depth == 1 && !g_settings.draw_state_check
                       ? c1_gen_fast(epoch, draw_gmmu, draw_pend_adds, draw_uma_w, draw_cbv_adds)
                       : 0;
    g_memh_draw[t_rc]++;
    /* the streams again: of a vertex format or buffers that moved, or that bind up to the draw's last vertex */
    VkBuffer vbuf[33];
    VkDeviceSize voff[33], vsize[33];
    int vb_fixed = g_cont.vb_fixed;
    if (vb_new && !cont_streams(ds, dc, &ke->plan, c1, vbuf, voff, vsize, &vb_fixed)) return cont_no(CONT_VERTEX);
    /* a program that fetches its attributes: its record again, with the streams' addresses, in its words window */
    u32 words_at = 0;
    if (g_cont.fetch && vb_new && !cont_words(&ke->plan, vbuf, voff, vsize, &words_at)) return cont_no(CONT_FETCH);
    /* the kept resolve's notes, as render_draw_main's restored */
    if (g_targets[t_rc].noted && g_targets[t_rc].noted_present == g_vk_present &&
        g_targets[t_rc].noted_gen == gpu_mem_generation())
        g_vk_targets_kept++;
    else
        targets_note(g_targets[t_rc].rt, g_targets[t_rc].zt);
    if (g_cont.ftex_has_rt || g_kr_retexed)
        kr_fs_notes(kr_last());
    else
        g_stats.n.tex[VK_TEX_KEPT] += (u64)kr_last()->p.nf;
    g_stats.n.fs[VK_FS_KEPT]++;
    g_draw[t_rc].fs = g_cont.fs;
    g_vk_draw_kept++;
    ke->used = ++g_draw[t_rc].use;
    g_draw[t_rc].last = found;
    if (g_cont.fs &&
        (atomic_load_explicit(&g_cont.fs->fold_job, memory_order_relaxed) ||
         !atomic_load_explicit(&g_cont.fs->fold_asked, memory_order_relaxed)) &&
        g_predraw[t_rc].phase != 1 && !vk_host_programs(&ds->prog))
        vk_shader_fold_draw(ds, g_cont.fs, ds->prog.code[5], &ke->k);
    /* the block, in the window the sets bind */
    if (!g_cont.push) {
        const u32 bbytes = (g_cont.bytes + 15u) & ~15u;
        const u32 slot = vk_frame_slot();
        const u64 f1 = vk_frame_id() + 1;
        const u64 slice = g_draw_ring.size / VK_FRAMES;
        if (!t_rc && g_draw_ring.b && g_draw_ring.frame[slot] == f1 &&
            (u64)g_draw_ring.used[slot] + bbytes <= slice && g_cont.block_b == g_draw_ring.b &&
            g_cont.block_base == 0 && g_cont.block_range == g_draw_ring.size &&
            g_draw_block[0].b == g_draw_ring.b && g_draw_block[0].frame == f1) {
            const u64 off = (u64)slot * slice + g_draw_ring.used[slot];
            g_draw_ring.used[slot] += bbytes;
            g_draw_block[0].data = g_draw_ring.p + off;
            g_draw_block[0].at = (u32)(off >> 4);
            g_draw_block[0].n = 1;
        } else {
            if (!draw_block_take(1)) return cont_no(CONT_BLOCK);
            if (g_draw_block[t_rc].b != g_cont.block_b || g_draw_block[t_rc].base != g_cont.block_base ||
                g_draw_block[t_rc].range != g_cont.block_range)
                return cont_no(CONT_BLOCK);
        }
        g_map_draw.state = g_cont.map_state;
        g_map_draw.address = g_cont.map_address;
        g_map_draw.header = g_cont.map_header;
        g_map_draw.own[0] = g_cont.map_own[0];
        g_map_draw.own[1] = g_cont.map_own[1];
    }
    const u64 ts3 = g_settings.draw_timing ? __builtin_readcyclecounter() : 0;
    /* the banks by address, as stage_set_ takes them: from the stage's table (cb_bda), or in the block */
    const VkSh* const st[2] = {g_cont.vs, g_cont.fs};
    const int stage_of[2] = {g_cont.vs_bind, 4};
    int cb_reused = 0, cb_cacheable = 0;
    if (!g_cont.push && g_draw_block[t_rc].data && g_draw_block[t_rc].n == 1 && vk_gmmu_resolve_on_fast() &&
        g_draw_depth == 1 && !g_settings.draw_state_check) {
        if (g_cont.cb_valid) {
            u32 chg_k[36], chg_sz[36], chg_reads[36], chg_gsz[36], nchg = 0;
            u64 chg_gva[36];
            int chg_way[36];
            int inc_ok = 1;
            if (m & (1u << DS_BIND)) {
                const DsBindings* const b = &ds->bind;
                for (u32 k = 0; k < g_cont.cb_nb; k++) {
                    const __typeof__(g_cont.cb_ent[0])* const ce = &g_cont.cb_ent[k];
                    const int v = ce->v, i = ce->i, stage = stage_of[v];
                    const u64 a = b->cb_inline[stage][i] == DS_CB_MEMORY ? b->cb_addr[stage][i] : 0;
                    const u32 rsz = b->cb_size[stage][i];
                    const u32 gsz = rsz && rsz <= 65536 ? rsz : 65536;
                    if (a == ce->gva && gsz == ce->gsz) continue;
                    if (!a) {
                        inc_ok = 0;
                        break;
                    }
                    const u32 sz = cb_range(ds, stage, st[v], i);
                    chg_k[nchg] = k;
                    chg_gva[nchg] = a;
                    chg_sz[nchg] = sz;
                    chg_reads[nchg] = sz < gsz ? sz : gsz;
                    chg_gsz[nchg] = gsz;
                    nchg++;
                }
            }
            if (inc_ok && !nchg) {
                if (vk_mirror_blind_stamp_same_fast(&g_cont.cb_stamp, g_cont.cb_nblind, epoch, draw_gmmu)) {
                    if (g_cont.cb_nblind == g_cont.cb_nb) {
                        cb_reused = 1;
                        cb_cacheable = 1;
                    } else {
                        u64 cslot[36];
                        u32 cseq[36];
                        int comp_ok = 1;
                        for (u32 k = 0; k < g_cont.cb_nb; k++) {
                            if (g_cont.cb_ent[k].way == 2 &&
                                !vk_cbv_compose_slot_fast(g_cont.cb_ent[k].reads, &cslot[k], &cseq[k])) {
                                comp_ok = 0;
                                break;
                            }
                        }
                        if (comp_ok) {
                            const u32 nrec = g_cont.cb_nb - g_cont.cb_nblind;
                            const u64 blk_base = draw_block_address(), mir_addr = g_vk_mir_addr;
                            if (g_vk_gt_nrec + nrec > g_vk_gt_caprec) vk_gmmu_rec_grow(nrec);
                            VkGtRec* dst = &g_vk_gt_rec[g_vk_gt_nrec];
                            for (u32 k = 0; k < g_cont.cb_nb; k++) {
                                const __typeof__(g_cont.cb_ent[0])* const ce = &g_cont.cb_ent[k];
                                if (ce->way == 1) continue;
                                const u64 blk = blk_base + ce->blk_off;
                                *dst++ = ce->way == 3
                                             ? (VkGtRec){.gva = ce->gva,
                                                         .expect = mir_addr,
                                                         .block = blk,
                                                         .size = ce->reads,
                                                         .served = 1}
                                             : (VkGtRec){.gva = ce->gva,
                                                         .expect = cslot[k],
                                                         .block = blk,
                                                         .size = ce->reads,
                                                         .served = 2,
                                                         .clock = cseq[k]};
                            }
                            g_vk_gt_nrec += nrec;
                            cb_reused = 1;
                            cb_cacheable = 1;
                        }
                    }
                }
            } else if (inc_ok) {
                u64 chg_addr[36], chg_cpu[36];
                if (vk_mirror_blind_update_many_fast(&g_cont.cb_stamp, chg_gva, chg_sz, chg_way, chg_cpu, nchg, epoch,
                                                     draw_gmmu)) {
                    const u64 mir_addr = g_vk_mir_addr;
                    for (u32 j = 0; j < nchg; j++) {
                        if (chg_way[j] == 1) {
                            u64 cpu = chg_cpu[j];
                            if (cpu != ~0ull || (chg_reads[j] && gmmu_run(chg_gva[j], chg_reads[j], &cpu) == chg_reads[j]))
                                chg_addr[j] = mir_addr + cpu;
                            else
                                chg_way[j] = 3;
                        } else if (!(chg_way[j] == 2 && !((chg_gva[j] | chg_reads[j]) & 3) && chg_reads[j])) {
                            inc_ok = 0;
                            break;
                        }
                    }
                } else
                    inc_ok = 0;
                if (inc_ok) {
                    int all_blind_fast = g_cont.cb_nblind == g_cont.cb_nb;
                    for (u32 j = 0; j < nchg && all_blind_fast; j++)
                        if (chg_way[j] != 1) all_blind_fast = 0;
                    u64 cslot[36];
                    u32 cseq[36];
                    u32 new_nblind = g_cont.cb_nb;
                    if (!all_blind_fast) {
                        u8 new_way[36];
                        u32 new_reads[36];
                        for (u32 k = 0; k < g_cont.cb_nb; k++) {
                            new_way[k] = g_cont.cb_ent[k].way;
                            new_reads[k] = g_cont.cb_ent[k].reads;
                        }
                        for (u32 j = 0; j < nchg; j++) {
                            const u32 k = chg_k[j];
                            new_way[k] = (u8)chg_way[j];
                            new_reads[k] = chg_reads[j];
                        }
                        new_nblind = 0;
                        for (u32 k = 0; k < g_cont.cb_nb; k++) {
                            if (new_way[k] == 1)
                                new_nblind++;
                            else if (new_way[k] == 2 && !vk_cbv_compose_slot_fast(new_reads[k], &cslot[k], &cseq[k])) {
                                inc_ok = 0;
                                break;
                            }
                        }
                    }
                    if (inc_ok) {
                        g_cont_hist_dirty = 0;
                        g_cont.cb_nblind = new_nblind;
                        for (u32 j = 0; j < nchg; j++) {
                            const u32 k = chg_k[j];
                            __typeof__(g_cont.cb_ent[0])* const ce = &g_cont.cb_ent[k];
                            ce->gva = chg_gva[j];
                            ce->gsz = chg_gsz[j];
                            ce->way = (u8)chg_way[j];
                            if (chg_way[j] == 1) {
                                snx_st_le32(g_cont.block + ce->blk_off, (u32)chg_addr[j]);
                                snx_st_le32(g_cont.block + ce->blk_off + 4, (u32)(chg_addr[j] >> 32));
                            }
                            if (ce->reads != chg_reads[j]) {
                                ce->reads = chg_reads[j];
                                const u32 v = ce->v, i = ce->i;
                                const u32 off =
                                    4u * ((v ? SH_DRAW_CB_SIZES_FS : SH_DRAW_CB_SIZES) + (i >> 1)) + 2u * (i & 1u);
                                const u16 val = (u16)(chg_reads[j] >> 2);
                                g_cont.block[off] = (u8)val;
                                g_cont.block[off + 1] = (u8)(val >> 8);
                            }
                        }
                        if (new_nblind < g_cont.cb_nb) {
                            const u32 nrec = g_cont.cb_nb - new_nblind;
                            const u64 blk_base = draw_block_address(), mir_addr = g_vk_mir_addr;
                            if (g_vk_gt_nrec + nrec > g_vk_gt_caprec) vk_gmmu_rec_grow(nrec);
                            VkGtRec* dst = &g_vk_gt_rec[g_vk_gt_nrec];
                            for (u32 k = 0; k < g_cont.cb_nb; k++) {
                                const __typeof__(g_cont.cb_ent[0])* const ce = &g_cont.cb_ent[k];
                                if (ce->way == 1) continue;
                                const u64 blk = blk_base + ce->blk_off;
                                *dst++ = ce->way == 3
                                             ? (VkGtRec){.gva = ce->gva,
                                                         .expect = mir_addr,
                                                         .block = blk,
                                                         .size = ce->reads,
                                                         .served = 1}
                                             : (VkGtRec){.gva = ce->gva,
                                                         .expect = cslot[k],
                                                         .block = blk,
                                                         .size = ce->reads,
                                                         .served = 2,
                                                         .clock = cseq[k]};
                            }
                            g_vk_gt_nrec += nrec;
                        }
                        cb_reused = 1;
                        cb_cacheable = 1;
                    }
                }
            }
        }
        if (!cb_reused) {
            g_cont.cb_valid = 0;
    g_cont.cb_uma = 0;
            u64 bgva[36];
            u32 bsz[36], breads[36], bgsz[36];
            int bstage[36];
            u8 bv[36], bi[36], bway_out[36];
            u32 nb = 0;
            int all_mem = 1;
            for (int v = 0; v < 2; v++) {
                g_cb_base_mask[t_rc][v] = 0;
                g_cb_rec_mask[t_rc][v] = 0;
                const VkSh* sh = st[v];
                if (!sh) continue;
                const int stage = stage_of[v];
                if (sh->si.cb_bda) {
                    all_mem = 0;
                    if (!(g_settings.draw_slots ? cb_table_slots : cb_table)(ds, stage, sh, v)) return cont_no(CONT_BANK);
                    continue;
                }
                for (u32 banks = sh->si.cbuf_mask & 0x3FFFFu; banks; banks &= banks - 1) {
                    const int i = (int)snx_ctz32(banks);
                    const u32 sz = cb_range(ds, stage, sh, i);
                    const u32 guest_size = ds->bind.cb_size[stage][i] && ds->bind.cb_size[stage][i] <= 65536
                                               ? ds->bind.cb_size[stage][i]
                                               : 65536;
                    const u64 a = ds->bind.cb_inline[stage][i] == DS_CB_MEMORY ? ds->bind.cb_addr[stage][i] : 0;
                    if (a) {
                        bgva[nb] = a;
                        bsz[nb] = sz;
                        breads[nb] = sz < guest_size ? sz : guest_size;
                        bgsz[nb] = guest_size;
                        bstage[nb] = stage;
                        bv[nb] = (u8)v;
                        bi[nb] = (u8)i;
                        nb++;
                    } else {
                        all_mem = 0;
                        if (!cb_address(ds, stage, i, sz, guest_size, v)) return cont_no(CONT_BANK);
                    }
                }
            }
            const int rc = nb ? cb_address_many(ds, bgva, bsz, breads, bgsz, bstage, bv, bi, nb, bway_out) : 2;
            if (!rc) return cont_no(CONT_BANK);
            if (all_mem && rc == 2 && vk_mirror_blind_stamp(&g_cont.cb_stamp)) {
                g_cont.cb_nb = nb;
                u32 nblind = 0;
                u8 vs_hi = 0, fs_hi = 0;
                for (u32 k = 0; k < nb; k++) {
                    g_cont.cb_ent[k] = (__typeof__(g_cont.cb_ent[0])){
                        .gva = bgva[k],
                        .reads = breads[k],
                        .gsz = bgsz[k],
                        .blk_off = 4u * ((bv[k] ? SH_DRAW_CB_BASE_FS : SH_DRAW_CB_BASE) + 2u * (u32)bi[k]),
                        .v = bv[k],
                        .i = bi[k],
                        .way = bway_out[k],
                    };
                    if (bv[k] == 0 && bi[k] + 1 > vs_hi) vs_hi = (u8)(bi[k] + 1);
                    if (bv[k] == 1 && bi[k] + 1 > fs_hi) fs_hi = (u8)(bi[k] + 1);
                    if (bway_out[k] == 1) nblind++;
                }
                g_cont.cb_nblind = nblind;
                g_cont.cb_vs_hi = vs_hi;
                g_cont.cb_fs_hi = fs_hi;
                g_cont.cb_uma = 0;
                cb_cacheable = 1;
            }
        }
    } else if (vk_uma_fast() && !g_cont.push && g_draw_block[t_rc].data && g_draw_block[t_rc].n == 1 &&
               g_draw_depth == 1 && !g_settings.draw_state_check && c1) {
        const u64 uma_sub = vk_submit_number(), uma_rc = vk_uma_region_clock(), uma_gw = gpu_mem_generation();
        if (g_cont.cb_valid && g_cont.cb_uma && g_cont.cb_uma_c1 == c1 && g_cont.cb_uma_submit == uma_sub &&
            g_cont.cb_uma_rclock == uma_rc && g_cont.cb_uma_gw == uma_gw) {
            int inc_ok = 1;
            if (m & (1u << DS_BIND)) {
                const DsBindings* const b = &ds->bind;
                for (u32 k = 0; k < g_cont.cb_nb; k++) {
                    __typeof__(g_cont.cb_ent[0])* const ce = &g_cont.cb_ent[k];
                    const int v = ce->v, i = ce->i, stage = stage_of[v];
                    const u64 a = b->cb_inline[stage][i] == DS_CB_MEMORY ? b->cb_addr[stage][i] : 0;
                    const u32 rsz = b->cb_size[stage][i];
                    const u32 gsz = rsz && rsz <= 65536 ? rsz : 65536;
                    if (a == ce->gva && gsz == ce->gsz) continue;
                    if (!a) {
                        inc_ok = 0;
                        break;
                    }
                    const u32 sz = cb_range(ds, stage, st[v], i);
                    if (!cb_address(ds, stage, i, sz, gsz, v)) return cont_no(CONT_BANK);
                    const u64 new_at = g_cb_base[t_rc][v][i];
                    const u32 reads = sz < gsz ? sz : gsz;
                    g_cont_hist_dirty = 0;
                    ce->gva = a;
                    ce->gsz = gsz;
                    snx_st_le32(g_cont.block + ce->blk_off, (u32)new_at);
                    snx_st_le32(g_cont.block + ce->blk_off + 4, (u32)(new_at >> 32));
                    if (ce->reads != reads) {
                        ce->reads = reads;
                        const u32 off =
                            4u * ((v ? SH_DRAW_CB_SIZES_FS : SH_DRAW_CB_SIZES) + ((u32)i >> 1)) + 2u * ((u32)i & 1u);
                        const u16 val = (u16)(reads >> 2);
                        g_cont.block[off] = (u8)val;
                        g_cont.block[off + 1] = (u8)(val >> 8);
                    }
                }
            }
            if (inc_ok) {
                cb_reused = 1;
                cb_cacheable = 1;
            }
        }
        if (!cb_reused) {
            g_cont.cb_valid = 0;
            u32 nb = 0;
            u8 vs_hi = 0, fs_hi = 0;
            int all_mem = 1;
            for (int v = 0; v < 2; v++) {
                g_cb_base_mask[t_rc][v] = 0;
                g_cb_rec_mask[t_rc][v] = 0;
                const VkSh* sh = st[v];
                if (!sh) continue;
                const int stage = stage_of[v];
                if (sh->si.cb_bda) {
                    all_mem = 0;
                    if (!(g_settings.draw_slots ? cb_table_slots : cb_table)(ds, stage, sh, v)) return cont_no(CONT_BANK);
                    continue;
                }
                for (u32 banks = sh->si.cbuf_mask & 0x3FFFFu; banks; banks &= banks - 1) {
                    const int i = (int)snx_ctz32(banks);
                    const u32 sz = cb_range(ds, stage, sh, i);
                    const u32 guest_size = ds->bind.cb_size[stage][i] && ds->bind.cb_size[stage][i] <= 65536
                                               ? ds->bind.cb_size[stage][i]
                                               : 65536;
                    const u64 a = ds->bind.cb_inline[stage][i] == DS_CB_MEMORY ? ds->bind.cb_addr[stage][i] : 0;
                    if (!cb_address(ds, stage, i, sz, guest_size, v)) return cont_no(CONT_BANK);
                    if (a && nb < 36) {
                        const u32 reads = sz < guest_size ? sz : guest_size;
                        g_cont.cb_ent[nb++] = (__typeof__(g_cont.cb_ent[0])){
                            .gva = a,
                            .reads = reads,
                            .gsz = guest_size,
                            .blk_off = 4u * ((v ? SH_DRAW_CB_BASE_FS : SH_DRAW_CB_BASE) + 2u * (u32)i),
                            .v = (u8)v,
                            .i = (u8)i,
                            .way = 1,
                        };
                        if (v == 0 && i + 1 > vs_hi) vs_hi = (u8)(i + 1);
                        if (v == 1 && i + 1 > fs_hi) fs_hi = (u8)(i + 1);
                    } else
                        all_mem = 0;
                }
            }
            if (all_mem) {
                g_cont.cb_nb = nb;
                g_cont.cb_nblind = nb;
                g_cont.cb_vs_hi = vs_hi;
                g_cont.cb_fs_hi = fs_hi;
                g_cont.cb_uma = 1;
                g_cont.cb_uma_c1 = c1;
                g_cont.cb_uma_submit = uma_sub;
                g_cont.cb_uma_rclock = uma_rc;
                g_cont.cb_uma_gw = uma_gw;
                cb_cacheable = 1;
            }
        }
    } else {
        for (int v = 0; v < 2; v++) {
            g_cb_base_mask[t_rc][v] = 0;
            g_cb_rec_mask[t_rc][v] = 0;
            const VkSh* sh = st[v];
            if (!sh) continue;
            const int stage = stage_of[v];
            if (sh->si.cb_bda) {
                if (!(g_settings.draw_slots ? cb_table_slots : cb_table)(ds, stage, sh, v)) return cont_no(CONT_BANK);
                continue;
            }
            for (u32 banks = sh->si.cbuf_mask & 0x3FFFFu; banks; banks &= banks - 1) {
                const int i = (int)snx_ctz32(banks);
                const u32 sz = cb_range(ds, stage, sh, i);
                const u32 guest_size = ds->bind.cb_size[stage][i] && ds->bind.cb_size[stage][i] <= 65536
                                           ? ds->bind.cb_size[stage][i]
                                           : 65536;
                if (!cb_address(ds, stage, i, sz, guest_size, v)) return cont_no(CONT_BANK);
            }
        }
    }
    /* the indices, in place */
    VkBuffer ibuf;
    u64 ioff;
    {
        const u64 i_at = ia + (u64)dc->first * isz, i_bytes = (u64)dc->count * isz;
        int ib_hit = 0;
        if (c1) {
            const u64 cbv_adds_key = draw_cbv_adds + 1;
            const u32 last = g_cont_ib_last[t_rc];
            const u64 uma_sub = vk_uma_fast() ? vk_submit_number() : 0;
            const u64 uma_rc = vk_uma_fast() ? vk_uma_region_clock() : 0;
            for (u32 k = 0; k < CONT_IB_N; k++) {
                const u32 ci = (last + k) & (CONT_IB_N - 1);
                __typeof__(g_cont_ib[0][0])* const cib = &g_cont_ib[t_rc][ci];
                if (cib->buf && i_at >= cib->ia && i_at + i_bytes <= cib->end) {
                    const u64 off = cib->off + (i_at - cib->ia);
                    if (!(off & (isz - 1))) {
                        if (cib->uma_hold.rid) {
                            if (cib->c1 == c1 && cib->uma_submit == uma_sub &&
                                (cib->uma_rclock == uma_rc || vk_uma_hold_check(&cib->uma_hold, cib->end - cib->ia))) {
                                cib->uma_rclock = uma_rc;
                                g_cont_ib_last[t_rc] = ci;
                                ibuf = cib->buf;
                                ioff = off;
                                ib_hit = 1;
                                break;
                            }
                            continue;
                        }
                        if (cib->c1 == c1 && cib->no_cbv_adds == cbv_adds_key) {
                            g_cont_ib_last[t_rc] = ci;
                            ibuf = cib->buf;
                            ioff = off;
                            ib_hit = 1;
                            break;
                        }
                        u64 w = cib->wgen;
                        if (c1_holds_at(cib->c1, c1, &w, off, i_bytes)) {
                            if (!pend_hit_guest(&g_vk_cbv_pend, cib->off, cib->end - cib->ia)) {
                                cib->wgen = w;
                                cib->no_cbv_adds = cbv_adds_key;
                            }
                            g_cont_ib_last[t_rc] = ci;
                            ibuf = cib->buf;
                            ioff = off;
                            ib_hit = 1;
                            break;
                        }
                    }
                }
            }
        }
        if (!ib_hit) {
            const u64 g_base = i_at & ~((2ull << 20) - 1);
            const u64 g_lo = g_base < ia ? ia : g_base;
            const u64 g_hi = g_base + (2ull << 20) > iend + 1 ? iend + 1 : g_base + (2ull << 20);
            u64 r_lo = g_lo, r_len = g_hi > g_lo ? g_hi - g_lo : 0, rcpu = 0;
            if (c1 && r_len) {
                u64 got_len = gmmu_run(r_lo, r_len, &rcpu);
                if (got_len < (i_at - r_lo) + i_bytes) {
                    r_lo = i_at & ~0xFFFull;
                    if (r_lo < ia) r_lo = ia;
                    r_len = g_hi > r_lo ? g_hi - r_lo : 0;
                    got_len = r_len ? gmmu_run(r_lo, r_len, &rcpu) : 0;
                }
                r_len = got_len;
            } else
                r_len = 0;
            u64 mcpu = 0;
            const u64 w = c1 ? vk_cbv_wgen() : 0;
            VkBuffer ubuf = VK_NULL_HANDLE;
            u64 uoff = 0;
            VkUmaHold uhold = {0};
            if (c1 && r_len >= (i_at - r_lo) + i_bytes && mirror_read(r_lo, r_len, isz, 1, &mcpu)) {
                const u32 ci = g_cont_ib_next[t_rc]++ & (CONT_IB_N - 1);
                __typeof__(g_cont_ib[0][0])* const cib = &g_cont_ib[t_rc][ci];
                cib->ia = r_lo;
                cib->end = r_lo + r_len;
                cib->c1 = c1;
                cib->buf = vk_mirror_buffer();
                cib->off = mcpu;
                cib->wgen = w;
                cib->no_cbv_adds = !pend_hit_guest(&g_vk_cbv_pend, mcpu, r_len) ? draw_cbv_adds + 1 : 0;
                cib->uma_hold = (VkUmaHold){0};
                g_cont_ib_last[t_rc] = ci;
                ibuf = cib->buf;
                ioff = mcpu + (i_at - r_lo);
            } else if (c1 && vk_uma_fast() && r_len >= (i_at - r_lo) + i_bytes &&
                       vk_uma_read_cpu_at(rcpu, r_len, isz, &ubuf, &uoff, &uhold)) {
                const u32 ci = g_cont_ib_next[t_rc]++ & (CONT_IB_N - 1);
                __typeof__(g_cont_ib[0][0])* const cib = &g_cont_ib[t_rc][ci];
                cib->ia = r_lo;
                cib->end = r_lo + r_len;
                cib->c1 = c1;
                cib->buf = ubuf;
                cib->off = uoff;
                cib->wgen = w;
                cib->no_cbv_adds = 0;
                cib->uma_hold = uhold;
                cib->uma_submit = vk_submit_number();
                cib->uma_rclock = vk_uma_region_clock();
                g_cont_ib_last[t_rc] = ci;
                ibuf = ubuf;
                ioff = uoff + (i_at - r_lo);
            } else if (!vin_get_c1(i_at, i_bytes, isz, c1, &ibuf, &ioff))
                return cont_no(CONT_INDEX);
        }
    }
    /* the block: the draw before's, with this draw's first instance and banks */
    g_cont_hist_dirty = 0; /* g_cont.block below is live-mutated for this draw; restored dirty on success */
    u8* const bw = g_cont.block;
    snx_st_le32(bw, cont_pc0(ds, dc));
    if (g_spirv_translate.cb_bda) /* each stage's table, as the full setup's push words have them */
        for (u32 k = 0; k < sizeof g_cb_table[0] / sizeof g_cb_table[0][0]; k++) {
            snx_st_le32(bw + SH_PUSH_CB_TABLE + 8 * k, (u32)g_cb_table[t_rc][k]);
            snx_st_le32(bw + SH_PUSH_CB_TABLE + 8 * k + 4, (u32)(g_cb_table[t_rc][k] >> 32));
        }
    if (!cb_reused)
        for (u32 v = 0; v < 2 && !g_cont.push; v++) {
            for (u32 w = 0; w < 9; w++)
                snx_st_le32(bw + 4 * ((v ? SH_DRAW_CB_SIZES_FS : SH_DRAW_CB_SIZES) + w),
                            (u32)g_cb_sizes[t_rc][v][2 * w] | (u32)g_cb_sizes[t_rc][v][2 * w + 1] << 16);
            for (u32 k = g_cb_base_mask[t_rc][v]; k; k &= k - 1) {
                const u32 i = snx_ctz32(k), w = 4 * ((v ? SH_DRAW_CB_BASE_FS : SH_DRAW_CB_BASE) + 2 * i);
                const u64 a = g_cb_rec_mask[t_rc][v] >> i & 1 ? 0 : g_cb_base[t_rc][v][i];
                snx_st_le32(bw + w, (u32)a);
                snx_st_le32(bw + w + 4, (u32)(a >> 32));
            }
        }
    if (moved & dyn_vp) cont_pc_dynamic(ds, bw);
    if (g_cont.fetch && vb_new) {
        snx_st_le32(bw + SH_PUSH_TEX_WORDS, words_at);
        if (run_tex_words()) g_cont.run_push[0] = words_at; /* the uvec4 from SH_PUSH_TEX_WORDS: the vertex's first */
    }
    if (!g_cont.push) {
        u8* const dst_blk = g_draw_block[t_rc].data;
        if (cb_reused && g_cont.bytes > SH_DRAW_CB_BASE * 4) {
            const u32 vs_end = SH_DRAW_CB_BASE * 4 + (u32)g_cont.cb_vs_hi * 8u;
            memcpy(dst_blk, bw, vs_end < g_cont.bytes ? vs_end : g_cont.bytes);
            if (g_cont.cb_fs_hi) {
                const u32 fs_off = SH_DRAW_CB_BASE_FS * 4;
                const u32 fs_len = (u32)g_cont.cb_fs_hi * 8u;
                if (fs_off + fs_len <= g_cont.bytes) memcpy(dst_blk + fs_off, bw + fs_off, fs_len);
            }
        } else {
            memcpy(dst_blk, bw, g_cont.bytes);
        }
    }
    const u64 ts4 = g_settings.draw_timing ? __builtin_readcyclecounter() : 0;
    /* the draw, as render_draw_main's indexed draw of a run */
    const u32 block_at = g_cont.push ? 0 : g_draw_block[t_rc].at;
    u32 push[4];
    memcpy(push, g_cont.run_push, sizeof push);
    push[g_cont.push_at] = block_at;
    /* the lookups since the check above can end the pass: a texture upload, a pass for other targets, a submit. The
       draw then goes to the full setup, which opens its pass after its lookups. Drawn here, it had no pass, and its
       query began outside one: one game's device was lost at its first scene */
    const int zt_undefined = g_cont.zt && vk_surf_layout(g_cont.zt) == VK_IMAGE_LAYOUT_UNDEFINED;
    if (need_begin) {
        g_rp[t_rc].rate_want = dc->shading_rate;
        const int begun = render_begin(g_cont.rt, g_cont.zt, g_cont.n, 0, g_cont.srgb_write,
                                       predraw_pass_slots(g_cont.rt, g_cont.n),
                                       target_extent(g_cont.rt, g_cont.zt, g_cont.n));
        g_rp[t_rc].rate_want = RATE_KEEP;
        if (!begun) return cont_no(CONT_PASS);
        async_tell(targets_skippable(g_cont.rt, g_cont.n, g_cont.zt));
        if (g_cont.zt && g_cont.zt->sample_locations_compatible) {
            const KeptResolve* const r = kr_last();
            g_cont.zt->sample_locations = r->p.sample_locations.samples
                                              ? r->p.sample_locations
                                              : vk_sample_locations_standard(r->p.raster_samples);
        }
        rp_record();
        cb = vk_cmd();
        g_rp_tgt_ds[t_rc] = ds;
        g_rp_tgt_gen[t_rc] = ds->gen[DS_TARGETS];
    } else if (rebound ? (!g_rp[t_rc].open || !g_rp[t_rc].begun || cb != vk_cmd_fast())
                       : (g_vk_passes != g_cont.passes || !g_rp[t_rc].open || !g_rp[t_rc].begun ||
                          (g_draw_run
                               ? (g_cont.push || g_run.cb != cb || g_run.begun != g_cont.begun || !g_run.n ||
                                  g_run.first_at + (g_run.n - 1) * SH_DRAW_STRIDE != g_cont.block_at)
                               : (!(g_cont.push || !t_rc) || g_rec_seq != g_cont.seq))))
        return cont_no(CONT_PASS);
    if (g_cont.push) { /* the draw before's push constants with this draw's words, whole as the full setup pushes */
        u32 words[SNX_DRAW_WORDS];
        memcpy(words, bw, sizeof words);
        snx_le32_array(words, SNX_DRAW_WORDS);
        rec_CmdPushConstants(cb, g_vk_playout, VK_PUSH_STAGES, 0, vk_push_bytes(), words);
    }
    vk_query_draw(cb, ds->owner);
    const int fast_run_join = !g_cont.push && !rebound && g_draw_run && g_run.cb == cb &&
                              g_run.begun == vk_cb_begun() && g_run.indexed == 1 && g_run.n < RUN_MAX &&
                              block_at == g_run.first_at + g_run.n * SH_DRAW_STRIDE &&
                              (dc->base_instance == 0 || g_vk.feat.drawIndirectFirstInstance);
    if (!fast_run_join) {
        const u32 tags = g_cont.tags | vk_buf_sources() | vk_tex_tags();
        rec_draw_tag(g_cont.vs->hash, g_cont.fs ? g_cont.fs->hash : 0, tags);
    }
#if defined(SNX_TRACY)
    const int zoned = vk_gpuprof_op_begin(cb, VK_OP_DRAW, g_cont.vs->hash * 31 + (g_cont.fs ? g_cont.fs->hash : 0), 0);
#endif
    if (rebound)
        cont_rebound_bind(cb, ds, dc, ke, vbuf, voff, vsize, restart);
    else {
        if (vb_new && !g_cont.fetch) vbufs_bind(cb, &ke->plan, 0, 0, vbuf, voff, vsize, 0);
        const int pipe_moved = ke->pipe != g_cont.pipe;
        if (pipe_moved) {
            g_dyn[t_rc].pipe = ke->pipe;
            g_dyn[t_rc].blend_n = 0;
            rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, ke->pipe);
            if (ke->k.fetch) g_dyn[t_rc].vb_n = 0;
            g_cont.pipe = ke->pipe;
        }
        if ((m & pipe_groups) || pipe_moved) {
            g_cont.polygon = (u32)ke->k.polygon;
            if (g_vk.dyn_pr) pr_dynamic(cb, &ke->k, !ds->dyn.depth_mode, 0);
            if (g_vk.dyn_blend && ke->k.ncolor && !ke->k.advanced.operation) {
                VkPipelineColorBlendAttachmentState cba[8];
                vk_pipe_blend(&ke->k, cba);
                if (g_dyn[t_rc].blend_n != ke->k.ncolor || memcmp(g_dyn[t_rc].blend, cba, ke->k.ncolor * sizeof *cba)) {
                    g_dyn[t_rc].blend_n = ke->k.ncolor;
                    memcpy(g_dyn[t_rc].blend, cba, ke->k.ncolor * sizeof *cba);
                    rec_CmdSetColorBlendState(cb, ke->k.ncolor, cba);
                }
            }
        }
        if (moved & dyn_vp) {
            if (g_vk.dyn_pr && !((m & pipe_groups) || pipe_moved)) pr_dynamic(cb, &ke->k, !ds->dyn.depth_mode, 0);
            VkViewport viewport[GUEST_VIEWPORTS];
            const DrawDyn dd = {g_cont.topo, g_cont.writes_viewport, g_cont.polygon, restart, 1, 0, 0, 0, 0,
                                g_cont.fs_depth, g_cont.zt};
            draw_dynamic(cb, ds, dc, &dd, 0, viewport);
        } else if (moved & (1u << DS_INDEX)) {
            const int fresh = 0;
            const u32 prim_restart = (u32)(restart != 0);
            DYN(restart, prim_restart, rec_CmdSetPrimitiveRestartEnable(cb, prim_restart));
        }
    }
    const u32 first_index = index_bind(cb, ibuf, ioff, itype, 1);
    if (g_cont.push)
        rec_CmdDrawIndexed(cb, dc->count, dc->instances, first_index, (i32)dc->base_vertex, dc->base_instance);
    else
        run_draw(cb, 1, dc->count, dc->instances, first_index, (i32)dc->base_vertex, dc->base_instance, block_at, 1,
                 g_cont.run_off, push);
    g_cont.seq = g_rec_seq; /* after its draw command, as cont_keep takes it */
    const u64 ts5 = g_settings.draw_timing ? __builtin_readcyclecounter() : 0;
#if defined(SNX_TRACY)
    if (zoned) vk_gpuprof_op_end(cb);
#endif
    if (!fast_run_join) rec_draw_tag(0, 0, 0);
    Surf* const zt = g_cont.zt;
    if (g_cont.wr.n) vk_buf_cont_writable_commit(&g_cont.wr);
    g_cont.writes = writes;
    if (g_cont.fb || g_rp[t_rc].fb) {
        feedback_done(g_cont.fb, g_cont.writes);
        if (g_cont.fb && g_predraw[t_rc].phase != 1) g_vk_fb_draws++;
    }
    if (g_cont.predraw) vk_predraw_drawn();
    for (u32 i = 0; i < g_cont.n; i++) {
        if ((g_cont.writes >> i & 1) && !g_rp[t_rc].rt[i]->predraw) {
            Surf* s = g_rp[t_rc].rt[i];
            if (g_draw_depth) bp_wrote(s);
            vk_surf_wrote_cont(s);
            if (s->fb_snap[t_rc]) vk_rt_copy_drawn(s);
        }
    }
    if (zt && !g_cont.zt_ro &&
        (ds->dyn.depth_write ||
         (ds->dyn.stencil_test && ((ds->dyn.face[0].wmask & 0xFF) || (ds->dyn.face[1].wmask & 0xFF)))) &&
        zt_written(zt, o->pred, zt_undefined)) {
        if (g_draw_depth) bp_wrote(zt);
        vk_surf_wrote_cont(zt);
        if (zt->fb_snap[t_rc]) vk_rt_copy_drawn(zt);
    }
    vk_drawn_one();
    g_work_n[t_rc].n++;
    g_cont.block_at = block_at;
    g_cont.gen[DS_BIND] = ds->gen[DS_BIND];
    g_cont.cb_valid = cb_cacheable;
    g_cont.gen[DS_INLINE] = ds->gen[DS_INLINE];
    for (u32 um = moved; um; um &= um - 1) {
        const int k = (int)snx_ctz32(um);
        g_cont.gen[k] = ds->gen[k];
    }
    g_cont.isz = isz;
    g_cont.itype = itype;
    g_cont.cur = found;
    g_cont.vb_fixed = vb_fixed;
    g_cont.vb_last_inst = (u64)dc->base_instance + dc->instances;
    if (g_cont.fetch && vb_new) {
        g_cont.tw_b = g_table_words[t_rc][0].b;
        g_cont.tw_o = g_table_words[t_rc][0].o;
        memcpy(g_cont.tw_words, g_table_words[t_rc][0].words, g_cont.tw_n * sizeof g_cont.tw_words[0]);
    }
    if (rebound) {
        memcpy(g_cont.gen, ds->gen, sizeof g_cont.gen);
        g_cont.passes = g_vk_passes;
        g_cont.begun = vk_cb_begun();
        g_cont.cb = cb;
        g_cont.frame = vk_frame_id();
        g_cont.submit = vk_submit_number();
        g_cont.hist_hits++;
    }
    g_cont.taken++;
    g_stats.n.cont[0]++;
    g_cont_hist_dirty = 1;
    const u64 t_end = __builtin_readcyclecounter();
    g_cont.ticks += t_end - t0;
    if (g_settings.draw_timing) {
        g_cont.sub[0] += ts1 - t0;
        g_cont.sub[1] += ts2 - ts1;
        g_cont.sub[2] += ts3 - ts2;
        g_cont.sub[3] += ts4 - ts3;
        g_cont.sub[4] += ts5 - ts4;
        g_cont.sub[5] += t_end - ts5;
    }
    return 1;
}

/* Late tests stay native. Resolve each primitive before the next so noncommutative blend equations and
   coverage masks preserve overlap order. The normal native/interlock paths do not pay this fallback's cost. */
static int capture_draw(const DsState* ds, const DrawCall* dc, DrawOwner* owner, Surf* target, u64 blend,
                         int coverage, const VkCoverage* mixed, VkCapture* prepared) {
    if (!mixed && dc->raster_samples > (u32)vk_surf_samples(target)) return 0;
    VkCapture* images = mixed ? prepared : vk_capture_get(target);
    if (!images) return 0;
    DrawCall slice = *dc;
    slice.multisample_flags &= ~DS_MS_COVERAGE_TO_COLOR;
    if (mixed) {
        /* The scratch attachments store every raster sample. Apply the original N/C table only in the final
           color pass, not as a second ratio-one modulation of the captured source. */
        slice.coverage_mode = 0;
        slice.coverage_table_enable = 0;
    }
    memset(slice.advanced_blend, 0, sizeof slice.advanced_blend);
    u32 vertices = dc->topology == 0 ? 1 : dc->topology == 1 ? 2 : 3;
    slice.count = vertices;
    slice.instances = 1;
    u64 before = drawn_mine(); /* this thread's count, which it sets below */
    g_capture_draw.images = images;
    g_capture_draw.snapshot = NULL;
    int complete = 1;
    /* Vulkan primitive order places every primitive of the earlier instance before the next instance. Keep
       firstInstance on each slice so attributes and guest instance IDs retain their original indices. */
    for (u32 instance = 0; instance < dc->instances && complete; instance++) {
        slice.base_instance = dc->base_instance + instance;
        for (u32 primitive = 0; primitive < dc->count / vertices; primitive++) {
            u64 first = (u64)dc->first + (u64)primitive * vertices;
            if (first > UINT32_MAX || !vk_capture_clear(images)) { complete = 0; break; }
            slice.first = (u32)first;
            g_capture_draw.primitive = primitive;
            u64 drawn = drawn_mine();
            render_draw(ds, &slice, owner, NULL, NULL);
            if (drawn_mine() != drawn + 1) { complete = 0; break; }
            u32 flags = images->flags | (ds->blend.mask[0] & 15);
            if (ds->tgt.srgb_write && target->f.vk != vk_srgb_as(target->f.vk, 0)) flags |= SH_BLEND_SRGB;
            int resolved = mixed ? vk_capture_mixed_resolve(images, mixed, ds, g_draw[t_rc].fs->si.sph[18])
                                  : vk_capture_resolve(images, blend, flags, coverage);
            if (!resolved) { complete = 0; break; }
        }
    }
    g_capture_draw.images = NULL;
    g_capture_draw.snapshot = NULL;
    draw_forget();
    if (complete) {
        drawn_set_mine(before + 1);
        g_vk_capture_draws++;
        g_vk_capture_primitives += (u64)dc->instances * (dc->count / vertices);
    }
    return complete;
}

/* DrawTexture uses the raster path so fragment tests, masks, blends and the sampler apply. */
void vk_render_draw_texture(const DsState* ds, const DrawTexture* texture) {
    if (!(texture->w > 0 && texture->h > 0)) return;
    TexRes source;
    tex_resolve(ds, texture->handle, &source);
    Surf *targets[8], *depth;
    u32 count;
    read_targets(ds, targets, &depth, &count);
    if (!source.t || !count || !targets[0]) return;
    if (source.t->msaa || source.t->depth3d > 1 || source.t->layers > 1) {
        LOG_LIMIT(4, "vulkan: DrawTexture needs a single-sample 2D texture\n");
        return;
    }
    /* Built-in programs have no guest attributes, constant buffers or storage bindings. Keep those large blocks
       zeroed instead of copying the caller's inline banks and immediately unused program/vertex state each draw.
       Renderer calls hold vk_lock; this scratch object is consumed before the call returns. */
    static DsState state;
    state.owner = ds->owner;
    state.blend = ds->blend;
    state.rkey = ds->rkey;
    state.tgt = ds->tgt;
    state.dyn = ds->dyn;
    state.vp = ds->vp;
    state.bind.tex_pool = ds->bind.tex_pool;
    state.bind.smp_pool = ds->bind.smp_pool;
    state.bind.tex_max = ds->bind.tex_max;
    state.bind.smp_max = ds->bind.smp_max;
    state.bind.smp_mode = ds->bind.smp_mode;
    state.bind.tex_bank = ds->bind.tex_bank;
    state.tgt.count = 1;
    state.tgt.depth.gva = 0;
    state.tgt.depth.format = 0;
    state.rkey.polygon = 0;
    state.rkey.conservative = 0;
    state.rkey.depth_clamp = 0;
    state.dyn.cull = DS_CULL_NONE;
    state.dyn.discard = 0;
    state.dyn.bias_on = 0;
    state.dyn.depth_test = state.dyn.depth_write = state.dyn.stencil_test = 0;
    state.dyn.depth_mode = 1;
    state.dyn.point_nudge = 0;
    state.vp.transform_on = 1;
    state.vp.scale[0][0] = state.vp.translate[0][0] = (float)targets[0]->w * 0.5f;
    state.vp.scale[0][1] = state.vp.translate[0][1] = (float)targets[0]->h * 0.5f;
    state.vp.scale[0][2] = state.vp.translate[0][2] = 0;
    state.vp.swizzle[0] = DS_SWIZZLE_IDENTITY;
    state.vp.z_near[0] = 0;
    state.vp.z_far[0] = 1;
    u64 generation = ds_generation_next();
    for (u32 i = 0; i < DS_GENS; i++) state.gen[i] = generation;
    DrawCall call = texture->state;
    call.topology = 5;
    call.first = 0;
    call.count = 4;
    call.instances = 1;
    call.indexed = 0;
    call.indirect = 0;
    call.xfb_control = 0;
    DrawOwner owner = texture->owner;
    const u8 heaps_off = g_vk.heaps_off[t_rc];
    render_draw(&state, &call, &owner, texture, NULL);
    g_vk.heaps_off[t_rc] = heaps_off;
    draw_forget();
}
