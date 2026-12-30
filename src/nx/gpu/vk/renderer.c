/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Vulkan renderer: the renderer interface (vk_renderer, the vkr_ functions it points to) and presenting.

   Render targets, clears, draws (gpu/vk/render.c), compute (gpu/vk/compute.c), write-backs to and reloads from
   guest memory, and presenting the game's framebuffer from its render target (or from memory, converted on the CPU,
   when no render target holds it). Everything that records runs under vk_lock(), which is reentrant: submissions and
   presents on the GPU thread (gpu/gpu.c), the menu's refresh on the main thread (vkr_refresh), screenshots on the
   thread asking, and shader results landing on whichever thread reads their memory first. Acquiring a swapchain image
   never waits for the display: with every image still on it or queued for it, that frame isn't shown (counted). */
#include "common/memory/jemalloc.h"
#include "common/utilities/bits.h"
#include "common/utilities/common.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "nx/runtime/main.h"
#include "nx/runtime/options.h"
#include "nx/gpu/gpu.h"
#include "nx/gpu/renderer.h"
#include "nx/hle/kernel/kernel.h"
#include "nx/hle/services/nvdrv.h"
#include "nx/runtime/platform/backend.h"
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/plat.h"
#include "common/utilities/stats.h"
#include "common/utilities/overlay.h"
#include "nx/runtime/platform/prepare_screen.h"
#include "nx/runtime/guest_stats.h"
#include "nx/gpu/vk/cb_dynamic.h"
#include "nx/gpu/vk/host_program.h"
#include "nx/gpu/vk/vk.h"
#include "nx/gpu/vk/shader_objects.h"
#include "nx/gpu/vk/ledger.h"
#include "nx/gpu/vk/shading_rate.h"
#include "nx/gpu/vk/descriptors.h"
#include "nx/gpu/vk/pagespace.h"
#include "nx/gpu/vk/hdr_swapchain.h"
#include "nx/gpu/vk/resource_stats.h"
#include "nx/gpu/vk/tex_report.h"
#include "nx/gpu/gpu_queue.h"
#include "nx/memory/mem.h"
#include "nx/memory/own.h"
#include "nx/gpu/vk/pending_pages.h"
#include "nx/gpu/vk/present_quad.h"
#include "nx/gpu/renderer.h"
#include "nx/runtime/platform/tracy.h"

static VkSemaphore g_acquired[VK_FRAMES];
/* the CPU fallback's image, the copy of the game's own Vulkan image (vkr_present_image), and the last presented frame
   for screenshots */
static Surf* g_cpu_img;
static Surf* g_gvk_img;
static Surf* g_last;
static u32 g_last_x, g_last_y, g_last_w, g_last_h;
static u32 g_last_transform;
/* vk_lock once around the hooks: each takes it again only as a depth count. Each took and dropped it on its own, and
   every drop let the lock go (vk_let_go) on the GPU thread's writes, the constant buffer uploads before most draws */
/* Each hook below only lands what the renderer holds over the bytes and hasn't written to guest memory yet: buffer and
   compute results, storage images, the mirror's writes, queued releases (all of them count their pages in g_pend_any),
   render targets (g_rt_pages), and unified memory's imports. Where none covers the bytes, every hook does nothing, so
   the write doesn't take vk_lock for them: the GPU thread's constant buffer uploads, 14,000 a frame of one or two words
   in one game's town, took it and asked each hook in turn, about 43 ns each. The tables are read under pend_lock, as
   vkr_mem_pending reads them: their changes take it too. A result added after the answer and before the write is the
   race there was after vk_unlock below, before the write, too */
static int before_write_needed(u64 gva, u64 size) {
    if (!size || vk_uma()) return 1;
    /* a thread holding vk_lock reads the tables as they are, as vkr_mem_pending does: every change holds vk_lock too.
       The release thread writes each report under vk_lock, about 1,300 a frame in one game, and took the tables' lock
       for each: when a game thread held it for a read, the release thread waited with vk_lock held, and the renderer
       thread waited behind it, about 0.9 ms a frame */
    if (vk_lock_held()) return pend_hit(&g_pend_any, gva, size) || vk_rt_pages_hit(gva, size);
    pend_lock();
    int hit = pend_hit(&g_pend_any, gva, size) || vk_rt_pages_hit(gva, size);
    pend_unlock();
    return hit;
}
static void vkr_before_write(u64 gva, u64 size, int whole) {
    if (!before_write_needed(gva, size)) return;
    vk_lock();
    const char* was = g_vk_finish_who;
    if (size) {
        vk_release_need(gva, size);
        vk_buf_before_write(gva, size);
        vk_uma_before_write(gva, size); /* what reads it in place runs first */
        g_vk_finish_who = "a guest write over a storage image's bytes";
        vk_gfx_image_mem_need(gva, size);
    } else
        vk_gfx_image_land();
    g_vk_finish_who = "a guest write over a compute result's bytes";
    vk_compute_before_write(gva, size);
    g_vk_finish_who = "a guest write over a render target's bytes";
    vk_rt_before_write(gva, size, whole);
    g_vk_finish_who = was;
    /* last: each word of an inline constant buffer write the renderer keeps is newer than the results above */
    if (size) {
        /* not the check's own write of a run the entries take after it (cbver.c's twin) */
        if (!vk_cbv_twin()) vk_cbv_land_gva(gva, size, VK_CBV_LAND_WRITE, __builtin_return_address(0));
    } else
        vk_cbv_land_all(VK_CBV_LAND_SIGNAL);
    vk_unlock();
}
/* pending compute and graphics results, storage images and queued releases all count their pages in g_pend_any
   (pending_pages.h) */
static int vkr_mem_pending(u64 gva, u64 size) {
    int hit;
    /* every change of the tables holds vk_lock as well (pending_pages.h): a thread that holds it reads them as they
       are. The renderer's thread asks this of the guest memory each draw reads, and took the tables' lock for it:
       about 1.5% of its time in one game's busy scene was the system's code for that lock, and the game's threads
       waited for it there */
    if (vk_lock_held()) return pend_hit(&g_pend_any, gva, size);
    /* the tables' lock, not vk_lock: the game's threads ask this of each read they make through the GPU's address
       space (gmem_read), and waited here for vk_lock while the GPU thread held it across its waits for the GPU */
    pend_lock();
    hit = pend_hit(&g_pend_any, gva, size);
    pend_unlock();
    return hit;
}
static int vkr_gpu_holds(u64 gva, u64 size) {
    pend_lock();
    int hit = pend_hit(&g_pend_any, gva, size) || vk_rt_pages_hit(gva, size);
    pend_unlock();
    return hit;
}
static void vkr_gfx_mem_need(u64 gva, u64 size) {
    vk_mirror_mem_need(gva, size); /* the GPU mirror's programs' writes there landed */
    vk_buf_mem_need(gva, size);
    vk_uma_mem_need(gva, size); /* the in-place writes there done */
    const char* was = g_vk_finish_who;
    g_vk_finish_who = "a read of guest memory a storage image covers";
    vk_gfx_image_mem_need(gva, size);
    g_vk_finish_who = was;
    if (atomic_load_explicit(&g_cbv_any, memory_order_relaxed)) { /* last, as in vkr_before_write */
        vk_lock();
        vk_cbv_land_gva(gva, size, VK_CBV_LAND_READ, __builtin_return_address(0));
        vk_unlock();
    }
}
/* the GPU range a mapping change is changing, from its begin to its end (size 0 for a change of guest memory) */
static u64 g_mapping_gva, g_mapping_size;
/* whether the renderer holds anything over guest memory [a, a + size), with pend_lock held: pending results or
   GPU-owned memory on its host pages, which land there, or a GPU mapping of it, through which the renderer reads and
   writes it (gmmu_run, then the bytes, with vk_lock held). Storage images and render targets write back through their
   GPU mapping too */
static void alias_seen(void* ctx, u64 gva, u64 n) {
    (void)gva;
    (void)n;
    *(int*)ctx = 1;
}
static int guest_held(u64 a, u64 size) {
    u64 page = plat_vm_page(), lo = a & ~(page - 1), hi = (a + size + page - 1) & ~(page - 1);
    int mapped = 0;
    if (pend_hit_guest(&g_pend_any, a, size) || own_trapped(lo, hi - lo)) return 1;
    gmmu_aliases(a, size, alias_seen, &mapped);
    return mapped;
}
/* whether it may: unified memory reads guest memory in place, and its imports aren't looked at here */
static int guest_covered(u64 a, u64 size) {
    if (vk_uma() || size == ~0ull || a + size < a) return 1;
    return guest_held(a, size);
}
/* whether a change that takes vk_lock waits for results of the GPU, in its begin or in mem.c's change, with pend_lock
   held. A change of guest pages alone (GPU_MAPPING_GUEST_ONLY): when the renderer holds something over them. Another
   change of guest memory lands what the GPU holds of other pages too (a view's source), so: when anything pends or is
   owned at all. A change of the GPU's address space has its callers off their cores already */
static int mapping_lands(u64 gva, u64 size, int kind) {
    if (kind == GPU_MAPPING_GMMU) return 0;
    if (kind == GPU_MAPPING_GUEST || size == ~0ull || gva + size < gva)
        return atomic_load_explicit(&g_pend_any.total, memory_order_relaxed) || own_any() || atomic_load_explicit(&g_gfx_img_any, memory_order_relaxed);
    return guest_held(gva, size);
}
/* The brackets of this thread that skipped vk_lock, a bit each by depth: mem.c's brackets don't nest, the GMMU's
   may run inside one of the renderer's own (vk_lock held there already) */
static _Thread_local u32 t_mapping_depth, t_mapping_quick;
/* Locks, in order: vk_lock, then pend_lock (pending_pages.h), then mem.c's (memory/own.c has the rest). Every change
   holds pend_lock while it changes memory, from the end of its begin to its end, so nothing the renderer holds over
   guest memory comes meanwhile: pending results (pend_add), GPU-owned memory (owned.c) and GPU mappings (this bracket,
   for a GMMU change). A change of guest memory alone (GPU_MAPPING_GUEST_ONLY) that nothing covers takes no more. In one
   game's menus its memory thread's MapPhysicalMemory and UnmapPhysicalMemory waited 59 s of 130 for vk_lock, up to 7.9
   s at a time, while a landing held it waiting for a pipeline */
static void vkr_mapping_begin(u64 gva, u64 size, int kind) {
    u32 bit = 1u << (t_mapping_depth++ & 31);
    pend_lock();
    if (kind == GPU_MAPPING_GUEST_ONLY && !guest_covered(gva, size)) {
        t_mapping_quick |= bit;
        return;
    }
    t_mapping_quick &= ~bit;
    int full = kind != GPU_MAPPING_GMMU;
    int lands = mapping_lands(gva, size, kind);
    /* taken again after vk_lock, in order, and once what lands here has landed: a landing may wait for the GPU, and
       held pend_lock meanwhile, which the quick changes of other guest memory and the game's reads wait for. Each
       change of the tables takes it on its own until then */
    pend_unlock();
    /* the kernel hears of a wait before it starts (g_gpu_mapping_waits), and of none where the lock is free and
       nothing lands: a thread in a memory SVC then keeps its core to the SVC's end, as on the console */
    if (lands || !vk_trylock()) {
        if (g_gpu_mapping_waits) g_gpu_mapping_waits();
        vk_lock();
    }
    g_mapping_gva = full ? 0 : gva;
    g_mapping_size = full ? 0 : size;
    /* the inline constant buffer writes kept: their pages and their GPU addresses are those of the mappings now */
    vk_cbv_land_all(VK_CBV_LAND_MAP);
    if (full) {
        /* A change of guest memory changes only its own guest pages, and a result pending elsewhere lands there as
           before. So the queued releases (their payloads count in g_pend_any), the buffer and compute results land,
           all of them as before, only when one covers a page of the change, and storage images when their bytes are
           there. svcMapPhysicalMemory maps fresh memory, where none is pending: landing every result made each map
           wait for all of the GPU's work, and one game's memory thread waited so with its core held */
        int hit = pend_hit_guest(&g_pend_any, gva, size);
        if (hit) vk_release_drain();
        if (hit) vk_buf_land_map();
        if (hit) vk_mirror_mem_need(0, ~0ull); /* the GPU mirror's programs' writes, all of them */
        vk_gfx_image_guest_need(gva, size);
        if (hit) vk_compute_land();
        /* last, as the landings may submit: mem.c's change of guest memory [gva, gva + size), whose in-place readers
           run and reach the driver first */
        vk_uma_mapping_begin(gva, size);
    } else {
        vk_release_drain_gpu(gva, size); /* before the range's translation changes: a payload there loses its pages */
        vk_buf_mem_need_map(gva, size);
        vk_mirror_mem_need(gva, size);
        vk_gfx_image_mem_need(gva, size);
        vk_compute_mem_need_map(gva, size);
        /* Images still describe the old backing until the page table changes: the targets there go to memory, and
           none is dropped, as nothing says every byte of them is written */
        vk_rt_before_write(gva, size, 0);
        vk_rt_remap_begin(gva, size); /* and which memory each shows, to tell which show other memory at the end */
    }
    pend_lock();
}
/* the pages changed count what is pending at the guest pages they show now. A change of guest memory (full) leaves
   the GMMU as it was: pending pages are compared by address, and freed memory is landed first */
static void vkr_mapping_end(void) {
    u32 bit = 1u << (--t_mapping_depth & 31);
    /* no GPU mapping shows the pages: no pending page count changes, and nothing the buffers keep describes them
       (vk_buf_mapping_changed) */
    if (t_mapping_quick & bit) {
        pend_unlock();
        return;
    }
    vk_uma_mapping_end(); /* first: what follows may submit */
    vk_buf_mapping_changed();
    if (g_mapping_size) {
        vk_surf_mapping_changed(g_mapping_gva, g_mapping_size);
        vk_rt_remap_end();
        vk_gmmu_table_changed(g_mapping_gva, g_mapping_size);
    }
    pend_remap(g_mapping_gva, g_mapping_size);
    g_mapping_size = 0;
    pend_unlock();
    vk_unlock();
}

/* a hook module's multiplier was asked for, before the renderer started too (it then keeps it) */
static int g_vk_scale_asked;
/* 0 when Vulkan can't run here */
static int vkr_start(void) {
    SNX_SECTION_SCOPED_C(sec_start, "vk renderer startup", 7); /* one phase: the device, the caches and the shader pipeline */
    if (!vk_init()) return 0;
    if (!g_vk_scale_asked) g_vk_scale = g_settings.resolution_scale; /* within 0.25 to 16 (options.c) */
    g_vk_anisotropy = g_settings.anisotropic_filtering; /* the sampler table keeps what it makes: anisotropy applies at start */
    if (g_vk_anisotropy > 1 && !g_vk.feat.samplerAnisotropy)
        LOG("vulkan: this GPU has no anisotropic filtering, so anisotropy=%d does nothing\n", g_vk_anisotropy);
    if (g_vk_scale != 1.0f) LOG("vulkan: render targets at %.2fx\n", g_vk_scale);
    if (!g_opt_headless) vk_present_quad_effects_init();
    vk_cmd_init();
    vk_render_upload_cache_reset();
    vk_pipeline_init();
    vk_own_init(); /* GPU engines' results stay on the GPU where guest memory can be trapped (memory/own.c) */
    g_gpu_before_write = vkr_before_write;
    vk_cbv_init(); /* inline constant buffer writes as versions of their pages (G2) */
    g_gpu_mapping_begin = vkr_mapping_begin;
    g_gpu_mapping_end = vkr_mapping_end;
    g_gpu_mem_changed = vk_mem_changed;
    VkSemaphoreCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    if (!g_opt_headless)
        for (int i = 0; i < VK_FRAMES; i++)
            if (!VK_OK(vkCreateSemaphore(g_vk.dev, &sci, NULL, &g_acquired[i]))) return 0;
    g_renderer_up = 1; /* a renderer is active */
    return 1;
}

/* ------------------------------------------------------------ the front end's calls */
/* a new epoch: the caches that trust what they checked in this one (buffers, constant buffers, shaders) check again */
static void vkr_mem_may_have_changed(void) { vk_ww_new_epoch(); }
/* The draw records' hold of vk_lock, kept from one record to the next while the renderer thread runs them in a row
   (vkr_record_end): a take and a let go of the lock for each draw were about 3% of that thread in one game's world.
   Held: the hold the last record kept, which the next record takes as its own (rec_lock). It is let go when the next
   record is not a draw record, when the ring has no next one, or when another thread waits for the lock
   (vk_lock_keep) */
static _Thread_local int t_rec_held;
static void rec_lock(void) {
    if (t_rec_held)
        t_rec_held = 0;
    else
        vk_lock();
}
static void rec_unlock(void) { t_rec_held = 1; } /* vkr_record_end lets go or keeps it */
static void vkr_record_end(int more) {
    if (!t_rec_held) return;
    if (more && vk_lock_keep()) return;
    t_rec_held = 0;
    vk_unlock();
}
void vk_rec_release(void) {
    if (!t_rec_held) return;
    t_rec_held = 0;
    vk_unlock();
}
static void vkr_draw_texture(const DsState* ds, const DrawTexture* t) {
    rec_lock();
    vk_render_draw_texture(ds, t);
    rec_unlock();
}
static void vkr_discard(const DsState* ds, u32 targets) {
    rec_lock();
    vk_render_discard(ds, targets);
    rec_unlock();
}
static void vkr_clear(const DsState* ds, const DrawClear* c, const DrawOwner* o) {
    rec_lock();
    vk_render_clear(ds, c, o);
    rec_unlock();
}
static void vkr_draw(const DsState* ds, const DrawCall* dc, DrawOwner* o) {
    rec_lock();
    g_draw_marks[DM_LOCKED] = DRAW_MARK();
    vk_render_draw(ds, dc, o);
    g_draw_marks[DM_UNLOCKING] = DRAW_MARK();
    rec_unlock();
    g_draw_marks[DM_UNLOCKED] = DRAW_MARK();
}
static u32 vkr_host_program(int stage, const u32* spirv, size_t words, const ShaderInfo* si) {
    vk_lock();
    u32 id = vk_host_program(stage, spirv, words, si);
    vk_unlock();
    return id;
}
static void vkr_samples_reset(u32 owner) {
    vk_lock();
    vk_query_reset(owner);
    vk_unlock();
}
static int vkr_xfb_control(u32 owner_id, u64 control, u32 what, u32 stride, DrawOwner* owner) {
    rec_lock();
    int result = vk_render_xfb_control(owner_id, control, what, stride, owner);
    rec_unlock();
    return result;
}
static void vkr_samples_enable(u32 owner, int on) {
    vk_lock();
    vk_query_enable(owner, on);
    vk_unlock();
}
static int vkr_samples_report(u32 owner, u64 gva, u32 len, u64 ticks) {
    vk_lock();
    int r = vk_query_report(owner, gva, len, ticks);
    vk_unlock();
    return r;
}
/* where vkr_method_barrier recorded its last full barrier: the submission, and vk_cmd_uses after it (vk_lock) */
static struct {
	u64 submit, uses;
	u64 images; /* vk_gfx_image_adds after it */
} g_full_barrier;
u64 g_vk_barriers_merged, g_vk_barriers_in_pass;
static void vkr_method_barrier(int kind)
{
	/* a fragment barrier, and the 3D engine's texture data cache invalidation (kind 2), make earlier draws' writes
	 * visible to texture reads (vk_rt_snapshot) */
	if (kind == 0 || kind == 2) atomic_fetch_add_explicit(&g_vk_texture_epoch, 1, memory_order_relaxed);
	VkMemoryBarrier2 mb = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
		.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
		.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
		.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
		.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT |
				 VK_ACCESS_2_MEMORY_WRITE_BIT,
	};
	VkDependencyInfo di = {
		.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
		.memoryBarrierCount = 1,
		.pMemoryBarriers = &mb,
	};

	/* Texture descriptors are read at every bind. Surface transitions and
	 * memory write tracking supply their ordering without expiring caches.
	 * A fragment barrier (NVN's ORDER_FRAGMENTS and INVALIDATE_TEXTURE)
	 * mostly orders what the renderer orders itself: a target sampled after
	 * it was drawn gets its barrier when it is bound (vk_surf_use), one
	 * sampled while it is drawn gets one in the pass after this barrier
	 * (vk_render_fragment_barrier, feedback_order), and
	 * draws that read results of earlier ones get one there (buffer.c
	 * gfx_gpu_src). The texture data cache invalidation (kind 2) orders the
	 * same reads. Where the device runs graphics descriptor buffers or heaps,
	 * a fragment barrier stays in the pass as it always did.
	 *
	 * Elsewhere, the barrier from all work stays after storage writes or reads
	 * still pending since the last such barrier (vk_buf_order_pending: storage
	 * and texel buffers, transform feedback), guest memory bound in place in
	 * this submission (vk_pages_order_pending), and storage image results added
	 * since this function's last barrier (vk_gfx_image_adds). Without any of
	 * them, what came before it is ordered elsewhere: targets and storage
	 * images where a later command binds them (vk_surf_use), buffer results
	 * where a draw reads them (gfx_gpu_src), and DMA, 2D and query copies by
	 * their own barriers. That is what a fragment barrier on descriptor buffers
	 * or heaps always relied on, so the pass stays open. In one game's open
	 * world, 97.7% of these barriers came after none of them, and they made
	 * 730 barrier gaps a frame against 120.
	 */
	if (kind == 0 || kind == 2) {
		vk_lock();
		if ((kind == 0 && (g_vk.has_descriptor_buffers || g_vk.has_descriptor_heap_support)) ||
		    !(vk_buf_order_pending(0) || vk_pages_order_pending() ||
		      vk_gfx_image_adds() != g_full_barrier.images)) {
			const int adj = !vk_buf_order_pending(0);
			vk_render_fragment_barrier();
			/* the storage writes before it, which later draws' writes no longer order (render.c stage_set_) */
			vk_buf_order_request(0);
			g_vk_barriers_in_pass++;
			vk_unlock();
			if (adj) gpu_ds_adjacent_pass();
			return;
		}
		vk_unlock();
	}
	if (kind == 1 || kind == 3) {
		gpu_ds_adjacent_pass();
		return;
	}

	vk_lock();
	if ((kind == 6 || kind == 7) && g_settings.nvn_storage_ordering == 2) {
		vk_buf_order_request(kind == 7);
		vk_unlock();
		gpu_ds_adjacent_pass();
		return;
	}
	/* Surface and copy consumers retain their own dependencies. NVN's points need an additional buffer
	 * barrier only after a shader write or a pending read that a later in-place writer could overwrite. */
	if ((kind == 6 || kind == 7) && !vk_buf_order_pending(kind == 7)) {
		vk_uma_order_request(); /* the writes in place: at the next write over them (uma.c's order) */
		vk_unlock();
		gpu_ds_adjacent_pass();
		return;
	}
	if (kind == 5) {
		/* Content caches keep their modules. Only address shortcuts expire. */
		g_vk.shader_generation++;
		vk_unlock();
		return;
	}
	vk_render_end();
	/* The barrier is from all commands to all commands. When nothing was recorded since the last one in this
	 * submission, the last one already orders all that this one would, and the pass stays ended. One game's open
	 * world gives a texture data cache invalidation just after each of its fragment barriers. */
	if (g_full_barrier.submit != vk_submit_number() || g_full_barrier.uses != vk_cmd_uses()) {
		/* CPU-visible releases wait for completion in the release path. */
		rec_CmdPipelineBarrier2(vk_cmd(), &di);
		g_full_barrier.submit = vk_submit_number();
		g_full_barrier.uses = vk_cmd_uses();
		g_full_barrier.images = vk_gfx_image_adds();
	} else {
		g_vk_barriers_merged++;
	}
	vk_buf_ordered();
	vk_unlock();
}
static int vkr_blit(const Surf2D* s, const Surf2D* d, int dx, int dy, int dw, int dh, double sx, double sy, double sdx,
                    double sdy) {
    vk_lock();
    int r = vk_blit2d(s, d, dx, dy, dw, dh, sx, sy, sdx, sdy);
    vk_unlock();
    return r; /* 0: the front end copies through memory, with the renderer's rt_flush and rt_reload around it */
}
static float vkr_scale_request(float scale) {
    g_vk_scale_asked = 1;
    return vk_scale_request(scale);
}
static int vkr_upscale(const GpuUpscale* u) {
    vk_lock();
    int result = vk_upscale(u);
    vk_unlock();
    return result;
}
static u32 vkr_shading_rate(const GpuShadingRate* r) {
    vk_lock();
    u32 id = vk_shading_rate(r);
    vk_unlock();
    return id;
}
static int vkr_blit_filter(const Surf2D* s, const Surf2D* d, int dx, int dy, int dw, int dh, double sx, double sy,
                           double sdx, double sdy, int linear) {
    vk_lock();
    int result = vk_blit2d_filter(s, d, dx, dy, dw, dh, sx, sy, sdx, sdy, linear);
    vk_unlock();
    return result;
}
static int vkr_vic_compose(const VicJob* j) { return vk_vic_compose(j); } /* it takes vk_lock */
static int vkr_nvdec_write(const NvdecPic* p) { return vk_nvdec_write(p); }   /* it takes vk_lock */
static void* vkr_nvdec_hw_device(u32 codec) { return vk_nvdec_hw_device(codec); }
static int vkr_dma_copy(const GpuDmaOp* o) { return vk_dma_copy(o); }         /* it takes vk_lock */
static int vkr_blit_mem(const GpuBlit* b) { return vk_blit_mem(b); }          /* it takes vk_lock */
static void vkr_rt_flush(u64 gva) {
    const char* was = g_vk_finish_who;
    vk_lock();
    g_vk_finish_who = "the front end's flush of a target";
    vk_gfx_image_mem_need(gva, 1);
    vk_rt_flush(gva);
    g_vk_finish_who = was;
    vk_unlock();
}
static void vkr_rt_reload(u64 gva) {
    vk_lock();
    vk_rt_reload(gva);
    vk_unlock();
}
static void vkr_dispatch(const DispatchState* d) {
    if (!g_settings.compute_dispatches) return;
    vk_lock();
    vk_dispatch(d);
    vk_unlock();
}
/* Pending shader results land before the stream signals or waits. */
static void vkr_before_syncwait(void) {
    SNX_ZONE(z, "vk before syncwait");
    vk_buf_land_syncwait();
    vk_gfx_image_land();
    vk_compute_land();
    vk_lock();
    vk_cbv_land_all(VK_CBV_LAND_SIGNAL);
    vk_unlock();
}
static void vkr_stream_incr(u32 id) { vk_release_incr(id); }

/* ------------------------------------------------------------ presenting */
/* the frame from memory when no render target holds it (the game drew it on the CPU, or a video frame): staged as it
   is, deswizzled and converted on the GPU (vk/blocklinear.c, vk/texconv.c) */
static Surf* cpu_frame(u64 cpu_addr, u32 w, u32 h, u32 pitch, u32 layout, u32 bhl, u32 fmt) {
    SNX_SECTION_SCOPED_C(sec_cpu_frame, "vk CPU frame setup", 7); /* stage, deswizzle and convert one presented frame */
    if (g_cpu_img && (g_cpu_img->w != w || g_cpu_img->h != h)) {
        vk_defer_image(g_cpu_img->img, g_cpu_img->mem, VK_NULL_HANDLE, g_cpu_img->att);
        if (g_last == g_cpu_img) g_last = NULL;
        free(g_cpu_img);
        g_cpu_img = NULL;
    }
    if (!g_cpu_img) {
        g_cpu_img = calloc(1, sizeof *g_cpu_img);
        if (!g_cpu_img) return NULL;
        g_cpu_img->w = g_cpu_img->sw = w;
        g_cpu_img->h = g_cpu_img->sh = h;
        g_cpu_img->f = vk_rt_format(0xD5); /* RGBA8 */
        g_cpu_img->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                .imageType = VK_IMAGE_TYPE_2D,
                                .format = VK_FORMAT_R8G8B8A8_UNORM,
                                .extent = {w, h, 1},
                                .mipLevels = 1,
                                .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                         VK_IMAGE_USAGE_SAMPLED_BIT,
                                .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
        DevMemWant aci = {.at = DM_DEVICE};
        if (!VK_OK(vk_devmem_image(&ii, &aci, &g_cpu_img->img, &g_cpu_img->mem))) {
            free(g_cpu_img);
            g_cpu_img = NULL;
            return NULL;
        }
        vk_mem_track(g_cpu_img->mem, VK_OWN_UI);
    }
    /* its bytes, staged as they are: a block linear one's whole rows of blocks, a pitch linear one's rows (and
       16 bytes, as a conversion reads whole words and a row of 2 byte pixels may end inside one) */
    u32 bpp = fmt == 4 || fmt == 6 || fmt == 7 ? 2 : 4, row_bytes = w * bpp;
    u32 stride = pitch > row_bytes ? pitch : row_bytes, bl = layout == 3; /* libnx's NvLayout: 3 block linear */
    VkBlMove m = {stride, h, bhl, 0, 0, h, 0, 1, (stride + 15) & ~15u};
    u64 lo = 0, hi = (u64)stride * h, at, cap;
    if (bl) vk_bl_range(&m, &lo, &hi);
    if (cpu_addr >= AS_SIZE || hi > AS_SIZE - cpu_addr) {
        WARN_LIMIT(5, "vi: buffer at %llx runs outside guest memory, not shown\n", (unsigned long long)cpu_addr);
        return NULL;
    }
    /* a pitch linear one whose rows don't start on words is staged a row at a time into rows that do */
    u32 in_pitch = bl ? m.lin_pitch : stride % 4 ? (row_bytes + 3) & ~3u : stride;
    u64 staged_size = bl || in_pitch == stride ? hi : (u64)in_pitch * h;
    VkBuffer staged;
    u8* p = vk_stage(staged_size + 16, vk_stage_align(), &staged, &at);
    if (!p) return NULL;
    /* a CPU address (nvmap's), in the guest's address space: what the GPU holds of it (VIC's picture) is copied on
       the GPU */
    if (bl || in_pitch == stride)
        vk_cpu_read(cpu_addr, hi, p, staged, at);
    else
        for (u32 y = 0; y < h; y++)
            vk_cpu_read(cpu_addr + (u64)y * stride, row_bytes, p + (u64)y * in_pitch, staged, at + (u64)y * in_pitch);
    memset(p + staged_size, 0, 16);
    /* deswizzled and converted to RGBA8 on the GPU, in the scratch buffer: the linear rows, then the converted ones */
    int conv = vk_tc_vi_converts(fmt);
    VkTcShape tc = conv ? vk_tc_vi_shape(fmt, w) : (VkTcShape){.out_texels = in_pitch / 4};
    u64 lin = bl ? (u64)m.lin_pitch * h : 0, out = (lin + 15) & ~15ull;
    u64 need = out + (conv ? (u64)tc.out_texels * 4 * h : 0);
    VkBuffer scratch = need ? vk_bl_scratch(need, &cap) : VK_NULL_HANDLE;
    if (need && !scratch) return NULL;
    VkCommandBuffer cb = vk_cmd();
    VkBuffer from = staged;
    u64 from_at = at;
    if (bl || conv) vk_bl_barrier(cb, 1);
    if (bl) {
        if (!vk_bl_move(cb, &m, 0, staged, at, scratch, 0)) return NULL;
        vk_bl_barrier(cb, 0);
        from = scratch;
        from_at = 0;
    }
    if (conv) {
        if (!vk_tc_convert_vi(cb, fmt, w, h, from, from_at, in_pitch, scratch, out)) return NULL;
        vk_bl_barrier(cb, 0);
        from = scratch;
        from_at = out;
    }
    vk_surf_use(cb, g_cpu_img, VK_LAYOUT(TRANSFER_DST_OPTIMAL), VK_PIPELINE_STAGE_2_COPY_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkBufferImageCopy c = {.bufferOffset = from_at,
                           .bufferRowLength = tc.out_texels,
                           .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                           .imageExtent = {w, h, 1}};
    rec_CmdCopyBufferToImage(cb, from, g_cpu_img->img, VK_LAYOUT(TRANSFER_DST_OPTIMAL), 1, &c);
    return g_cpu_img;
}

static int is_srgb(VkFormat f) {
    return f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_SRGB || f == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
}

static int g_sc_kind; /* the VK_SC_ kind the swapchain was asked for (the surface may not have it) */
/* what the next present's frame holds (vkr_present_hdr), and what the last frame shown does, for its refreshes */
static SnxHdrFrame g_next_hdr, g_last_hdr;
/* the swapchain for a frame: an HDR frame's own kind, else the 8-bit one every other frame's bytes go to as they are */
static int frame_kind(const SnxHdrFrame* hdr) {
    return hdr->space == SNX_HDR_SPACE_PQ ? VK_SC_PQ : hdr->space == SNX_HDR_SPACE_SCRGB ? VK_SC_SCRGB : VK_SC_UNORM;
}
/* the window's surface: lost while the app is in the background (Android), made anew when it comes back */
static u32 g_generation;
static int g_lost;
static _Atomic u64 g_shown_ns; /* when the game last gave the window a frame (atomic: vkr_refresh reads it unlocked) */
/* The HDR metadata of the game's window, given to the swapchain made for its frames: once the swapchain is made,
   and again whenever the game's window names other values */
static void hdr_metadata(const SnxHdrFrame* hdr) {
    static u32 told; /* the swapchain (g_vk.sc_made) that has sent */
    static f32 sent[12];
    const f32* m = hdr->metadata;
    int given;
    if (g_vk.sc_space == SNX_HDR_SPACE_SRGB || hdr->space != g_vk.sc_space) return;
    if (told == g_vk.sc_made && !memcmp(sent, m, sizeof sent)) return;
    told = g_vk.sc_made;
    memcpy(sent, m, sizeof sent);
    pm_lock(&g_vk.sc_lock);
    given = vk_hdr_metadata_set(g_vk.dev, g_vk.swapchain, hdr);
    pm_unlock(&g_vk.sc_lock);
    LOG_LIMIT(16,
              "vulkan: the window's HDR metadata %s: red %g,%g green %g,%g blue %g,%g white %g,%g, %g to %g nits, "
              "content up to %g nits and %g a frame on average\n",
              given ? "given to the swapchain" : "names no display, and the swapchain is given none", m[0], m[1], m[2],
              m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11]);
}
/* a blit's source flipped as the frame's Android transform says (FlipH 1, FlipV 2): the endpoints swapped */
static void flip_src(VkImageBlit* b, u32 transform) {
    if (transform & 1) {
        i32 x = b->srcOffsets[0].x;
        b->srcOffsets[0].x = b->srcOffsets[1].x;
        b->srcOffsets[1].x = x;
    }
    if (transform & 2) {
        i32 y = b->srcOffsets[0].y;
        b->srcOffsets[0].y = b->srcOffsets[1].y;
        b->srcOffsets[1].y = y;
    }
}

/* a frame image's size: small enough that a trace holds a frame's pictures, large enough to read a scene */
#define FRAME_IMAGE_W 320
#define FRAME_IMAGE_H 180
static void frame_image(void); /* after surf_read, whose readback it asks for */
/* One name for each resource category, for the slow-frame log. The plots below name the same categories in their
   own table, since a plot's name is the full text the profiler shows. */
static const char* const g_resource_name[VK_RESOURCE_N] = {
    [VK_RESOURCE_IMAGE_QUERY] = "image requirements",
    [VK_RESOURCE_IMAGE_CREATE] = "image allocation",
    [VK_RESOURCE_IMAGE_DESTROY] = "image destruction",
    [VK_RESOURCE_SURFACE_CREATE] = "target setup",
    [VK_RESOURCE_RT_RELOAD] = "target reload",
    [VK_RESOURCE_SURFACE_RECLAIM] = "surface reclaim",
    [VK_RESOURCE_BUFFER_MAINTENANCE] = "buffer maintenance",
    [VK_RESOURCE_BUFFER_CACHE_BUILD] = "buffer cache build",
    [VK_RESOURCE_CMD_RESET] = "command resets"};
#if defined(SNX_TRACY)
/* The heap the caches manage, as vk_mem_use reads it for their own trimming, in bytes (the plot is a Memory one). */
static void gpu_memory_plots(void) {
    u64 used, budget;
    vk_mem_use(&used, &budget);
    SNX_PLOT("gpu memory", used);
    SNX_PLOT("gpu memory budget", budget);
    /* the free space inside devmem.c's blocks on that heap: the driver's memory held here that no allocation holds
       yet, the same holes vk_mem_use leaves out of its use. block_bytes minus allocated_bytes is the accessor for
       it (vk_devmem_budgets), the one the ledger's log uses too */
    DevMemBudget b[VK_MAX_MEMORY_HEAPS];
    vk_devmem_budgets(b);
    const int heap = vk_mem_heap();
    SNX_PLOT("gpu block free", heap >= 0 ? b[heap].block_bytes - b[heap].allocated_bytes : 0);
}
/* the host's heap, its footprint and the memory the system can still give: once a second, as the footprint reads a
   file on Linux and the available memory a whole /proc/meminfo. What a leak or a GC shows is here, not in the GPU's */
static void host_memory_plots(void) {
    static u64 last;
    u64 now = plat_ns(), free;
    if (last && now - last < 1000000000ull) return;
    last = now;
    SNX_PLOT("host heap", snx_heap_used());
    SNX_PLOT("host rss", snx_footprint());
    if (snx_memory_available(&free)) SNX_PLOT("host free", free);
}
/* The CPU time the renderer spends in each resource category, per frame. The slow-frame log showed only the
   categories over 1 ms; a plot keeps the small ones too, and a rank uses the same names as the log. */
static const char* const g_resource_plot[VK_RESOURCE_N] = {
    [VK_RESOURCE_IMAGE_QUERY] = "vk resource: image requirements ms",
    [VK_RESOURCE_IMAGE_CREATE] = "vk resource: image allocation ms",
    [VK_RESOURCE_IMAGE_DESTROY] = "vk resource: image destruction ms",
    [VK_RESOURCE_SURFACE_CREATE] = "vk resource: target setup ms",
    [VK_RESOURCE_RT_RELOAD] = "vk resource: target reload ms",
    [VK_RESOURCE_SURFACE_RECLAIM] = "vk resource: surface reclaim ms",
    [VK_RESOURCE_BUFFER_MAINTENANCE] = "vk resource: buffer maintenance ms",
    [VK_RESOURCE_BUFFER_CACHE_BUILD] = "vk resource: buffer cache build ms",
    [VK_RESOURCE_CMD_RESET] = "vk resource: command resets ms"};
/* the plot name of each wait kind, from vk.h's one name of the kind instead of a second table */
static char g_wait_plot[VK_WAIT_N][64];
static const char* wait_plot_name(u32 k) {
    if (!g_wait_plot[k][0]) snprintf(g_wait_plot[k], sizeof g_wait_plot[k], "gpu wait: %s ms", g_vk_wait_name[k]);
    return g_wait_plot[k];
}
static void resource_plots(const VkResourceStats* is, const VkResourceStats* was) {
    for (u32 k = 0; k < VK_RESOURCE_N; k++)
        SNX_PLOT(g_resource_plot[k], (double)(is->ns[k] - was->ns[k]) / 1e6);
}
#endif

/* The window's image: src's g_last_ rectangle (a frame of fw x fh, flipped by transform) letterboxed on black, or
   black alone, with the on-screen controls and the game's menu over it; then the frame's commands are submitted and
   the image presented. A game's frame (game, which the game released at released_ns, 0 unknown, at its pace of a
   frame every period_ns, 0 none) also moves the per-present bookkeeping, and without src shows nothing; its
   shown_syncpt (0 none) goes up once it is displayed, or known not to be (renderer.h). hdr says what src holds
   (g_last_hdr). Under vk_lock */
static void show(Surf* src, const SnxHdrFrame* hdr, u32 fw, u32 fh, u32 transform, int game, u64 released_ns,
                 u64 period_ns, u32 shown_syncpt) {
    static u32 res_mark;           /* the present the CPU resource window began at */
    static int res_have;           /* the first window only starts the count: what ran before it is not a steady frame */
    /* a target dropped for a guest write over it holds nothing to show, as surf_read says: the frame is the layer's,
       and of the kind this frame had, so that a refresh of an HDR frame keeps the swapchain it needs. A frame with no
       source of its own (none yet, or none of the size asked) keeps the layer's kind */
    int void_frame = src && src->layout == VK_IMAGE_LAYOUT_UNDEFINED;
    if (void_frame) src = NULL;
    /* the present's own finish time: a finish blocks, so its cost goes in a plot, not a zone. A message names the
       rare decision that asked for it (which GPU wait held this present back and why). The zone below starts after
       the two finishes that can open this function, so neither is charged to it. */
    u64 finish_ns = 0; /* the finish plot's alone: its clock reads only with a client */
    if (transform & 4) { u32 w = fw; fw = fh; fh = w; }
    /* the size the swapchain was made for, not the extent the surface clamped it to: that can stay different */
    int ww, wh, kind = (src || void_frame) && hdr ? frame_kind(hdr) : g_sc_kind, shown = backend_window_shown();
    backend_window_size(&ww, &wh);
    if (shown && (g_lost || backend_window_generation() != g_generation)) {
        SNX_MSG("vk pres: finish for a lost or renewed window", sizeof("vk pres: finish for a lost or renewed window") - 1);
        u64 t_fin = snx_tracy_attached() ? plat_ns() : 0;
        vk_finish();
        if (t_fin) finish_ns += plat_ns() - t_fin;
        g_lost = !vk_surface_recreate();
        g_generation = backend_window_generation();
    }
    shown = shown && !g_lost;
    int tried = 0; /* a create already ran this frame: one that failed waits for the next frame */
    /* the layer can report its old size for a while after a turn, so the swapchain takes that extent: one new swapchain
       for each window size that it does not match, not one per frame */
    static u64 retried_size;
    const u64 size_key = (u64)(u32)ww << 32 | (u32)wh;
    const int extent_off = ww > 0 && wh > 0 && (g_vk.sc_extent.width != (u32)ww || g_vk.sc_extent.height != (u32)wh) &&
                           retried_size != size_key;
    /* a new vsync in the .ini takes a new swapchain, as a new size does, and a frame of another kind: a game's HDR
       frames after its SDR ones, or back */
    if (shown && ww > 0 && wh > 0 &&
        (ww != g_vk.sc_win_w || wh != g_vk.sc_win_h || kind != g_sc_kind || extent_off ||
         atomic_load_explicit((_Atomic int*)&g_settings.vsync, memory_order_relaxed) != g_vk.sc_vsync)) {
        if (extent_off) {
            retried_size = size_key;
            LOG("vk pres: the swapchain is %ux%u, the window %dx%d: a new swapchain\n", g_vk.sc_extent.width,
                g_vk.sc_extent.height, ww, wh);
        }
        SNX_MSG("vk pres: finish for a new swapchain (size, kind or vsync)",
                sizeof("vk pres: finish for a new swapchain (size, kind or vsync)") - 1);
        u64 t_fin = snx_tracy_attached() ? plat_ns() : 0;
        vk_finish();
        if (t_fin) finish_ns += plat_ns() - t_fin;
        g_sc_kind = kind;
        vk_swapchain_create(kind);
        tried = 1;
    }
    SNX_ZONE_TV(z_show, "vk show", (u64)fw * fh, "%ux%u xform %u kind %d game %d syncpt %u", fw, fh, transform,
                 kind, game, shown_syncpt); /* the present's CPU work; the finishes that block are in the plot, not in here */
    VkSemaphore wait = VK_NULL_HANDLE, signal = VK_NULL_HANDLE;
    u32 idx = 0;
    int recreate = 0;
    int acq_out = 0; /* 0 image got, 1 none free, 2 out of date, 3 surface lost: why this present went as it did */
    if (shown && (src || !game) && (g_vk.swapchain || (!tried && vk_swapchain_create(kind)))) {
        if (src) hdr_metadata(hdr);
        VkCommandBuffer cb = vk_cmd(); /* waits for this frame slot, so its acquire semaphore is free */
        VkSemaphore acq = g_acquired[vk_frame_id() % VK_FRAMES];
        /* no wait: vk_lock is held (guest threads mapping memory take it too), and the game's pace is present_pace's.
           Every image still on the display or queued for it (FIFO behind) leaves this frame unshown */
        pm_lock(&g_vk.sc_lock);
        VkResult r = vkAcquireNextImageKHR(g_vk.dev, g_vk.swapchain, 0, acq, VK_NULL_HANDLE, &idx);
        pm_unlock(&g_vk.sc_lock);
        if (r == VK_NOT_READY || r == VK_TIMEOUT) {
            /* the game faster than the display (vsync=1 with fps_limit over its refresh, or a 59.94 Hz one) */
            acq_out = 1; /* no image free: the display held them all */
            static u64 dropped;
            if (game) vk_display_dropped();
            if (game && ++dropped % 600 == 1)
                LOG("vulkan: %llu frames not shown, the display had every swapchain image\n",
                    (unsigned long long)dropped);
        } else if (r == VK_ERROR_OUT_OF_DATE_KHR) {
            acq_out = 2;
            SNX_MSG("vk pres: acquire found the swapchain out of date",
                    sizeof("vk pres: acquire found the swapchain out of date") - 1);
            recreate = 1;
        } else if (r == VK_ERROR_SURFACE_LOST_KHR) {
            acq_out = 3;
            SNX_MSG("vk pres: acquire found the surface lost", sizeof("vk pres: acquire found the surface lost") - 1);
            g_lost = 1;
        } else if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
            wait = acq;
            signal = g_vk.sc_done[idx];
            VkImage sc = g_vk.sc_images[idx];
            /* letterbox: the largest rectangle of the frame's aspect that fits the window's part clear of the system's
               bars, centered there; the clear part scales with the extent the surface may have clamped */
            u32 sw = g_vk.sc_extent.width, sh = g_vk.sc_extent.height, cx = 0, cy = 0, cw = sw, ch = sh, dw, dh;
            int sx, sy, sww, swh;
            VkRect2D crop = {0}, to = {0};
            Surf* framed = NULL; /* src, where it has a frame to draw */
            backend_window_safe(&sx, &sy, &sww, &swh);
            if (g_vk.sc_win_w > 0 && g_vk.sc_win_h > 0 && sww > 0 && swh > 0 && sx + sww <= g_vk.sc_win_w &&
                sy + swh <= g_vk.sc_win_h) {
                cx = (u32)((u64)sw * (u32)sx / (u32)g_vk.sc_win_w);
                cy = (u32)((u64)sh * (u32)sy / (u32)g_vk.sc_win_h);
                cw = (u32)((u64)sw * (u32)sww / (u32)g_vk.sc_win_w);
                ch = (u32)((u64)sh * (u32)swh / (u32)g_vk.sc_win_h);
            }
            if (src && fw && fh) {
                dw = cw;
                dh = (u32)((u64)cw * fh / fw);
                if (dh > ch) {
                    dh = ch;
                    dw = (u32)((u64)ch * fw / fh);
                }
                i32 dx = (i32)(cx + (cw - dw) / 2), dy = (i32)(cy + (ch - dh) / 2);
                crop = (VkRect2D){{(i32)g_last_x, (i32)g_last_y}, {g_last_w, g_last_h}};
                to = (VkRect2D){{dx, dy}, {dw, dh}};
                framed = src;
            }
            { /* one pass: black, the frame, the on-screen layer */
                int safe[4] = {(int)cx, (int)cy, (int)cw, (int)ch};
                vk_ui_present(cb, sc, framed, crop, to, transform, safe);
            }
        } else
            VK_OK(r);
        SNX_PLOT("vk pres acquire outcome", (double)acq_out);
    }
    if (game) {
        /* the time from the last present, for the stats line: frames slower than 50 ms (a hitch at any pace a game
           runs at) and the slowest, since the last line */
        static u64 last_present_ns, slow_frames, slowest_ns;
#if defined(SNX_TRACY)
        /* A hitch arms deep detail for a few frames, so the next hitch's callstacks and allocations are in the trace.
           show() holds vk_lock, so only this thread reads or writes this state; the gates themselves are atomic. The
           saved values are the live ones at arm time: the parameter callback can have changed two of them since the
           settings were read. */
        static int deep_zone_callstack, deep_memory_detail, deep_memory_callstack, deep_gpu_zone_callstack;
        static int deep_frame_images, deep_armed;
        static u64 deep_deadline_ns, deep_frames_left;
#endif
        [[maybe_unused]] static u64 was_drawn; /* the draws plot's base; only the profiler reads it */
        /* the counters as of the last present: a slow frame says what it did, which names what a hitch waited for */
        static u64 was[15];
        static VkResourceStats resource_was;
        VkResourceStats resource_is = g_vk_resource_stats;
        u64 now_ns = plat_ns(), is[15] = {0};
        vk_pipeline_stats(&is[0], &is[1], &is[2], &is[3], &is[4], &is[5]);
        vk_tex_stats(&is[6], &is[7]);
        is[8] = vk_rt_made();
        is[9] = g_vk_finish_ns / 1000000;
        vk_texture_pipeline_stats(&is[10], &is[11]);
        for (u32 k = 0; k < VK_WAIT_N; k++) is[12 + k] = g_vk_wait_ns[k];
#if defined(SNX_TRACY)
        /* Lazy disarm: the deadline and the frame budget are checked on the next presents, using the clock read above
           for this one. The stores are relaxed: a gate is only a number a reader loads on its own. */
        if (deep_armed && (now_ns >= deep_deadline_ns || --deep_frames_left == 0)) {
            atomic_store_explicit(&snx_tracy_zone_callstack, deep_zone_callstack, memory_order_relaxed);
            atomic_store_explicit(&snx_tracy_memory_detail, deep_memory_detail, memory_order_relaxed);
            atomic_store_explicit(&snx_tracy_memory_callstack, deep_memory_callstack, memory_order_relaxed);
            atomic_store_explicit(&snx_tracy_gpu_zone_callstack, deep_gpu_zone_callstack, memory_order_relaxed);
            atomic_store_explicit(&snx_tracy_frame_images_live, deep_frame_images, memory_order_relaxed);
            deep_armed = 0;
        }
#endif
        if (last_present_ns) {
            u64 d = now_ns - last_present_ns;
            SNX_PLOT("frame ms", (double)d / 1e6);
#if defined(SNX_TRACY)
            gpu_memory_plots();
            host_memory_plots();
            resource_plots(&resource_is, &resource_was);
            frame_image();
            /* what the CPU has put in the queues and the GPU hasn't got through: the CPU running ahead of the GPU
               (a submit backlog), and the compute batches waiting to land */
            {
                u64 sub, done, csub, cdone;
                vk_submit_progress(&sub, &done);
                SNX_PLOT("submits pending", (double)(sub - done));
                vk_compute_progress(&csub, &cdone);
                SNX_PLOT("compute pending", (double)(csub - cdone));
                static u64 was_dispatches, was_reads;
                SNX_PLOT("dispatches", (double)(g_vk_dispatches - was_dispatches));
                was_dispatches = g_vk_dispatches;
                SNX_PLOT("compute cpu reads", (double)(g_vk_cs_cpu_reads - was_reads));
                was_reads = g_vk_cs_cpu_reads;
            }
#endif
            SNX_PLOT("draws", (double)(vk_drawn() - was_drawn));
            SNX_PLOT("shaders", (double)(is[4] - was[4]));
            SNX_PLOT("pipelines", (double)(is[0] - was[0]));
            SNX_PLOT("pipeline cache hits", (double)(is[1] - was[1]));
            SNX_PLOT("pipeline make ms", (double)(is[2] - was[2]));
            SNX_PLOT("pipeline wait ms", (double)(is[3] - was[3]));
            SNX_PLOT("texture uploads", is[7] - was[7]);
            /* The slow-frame log's other counters, kept as plots so a hitch's neighbours show without waiting for a
               slow frame to log them. is[5] is already ms; is[11] and the waits are ns. */
            SNX_PLOT("shader translate ms", (double)(is[5] - was[5]));
            SNX_PLOT("texture upload count", (double)(is[6] - was[6]));
            SNX_PLOT("render targets made", (double)(is[8] - was[8]));
            SNX_PLOT("vk finish ms", (double)(is[9] - was[9]));
            SNX_PLOT("texture pipeline count", (double)(is[10] - was[10]));
            SNX_PLOT("texture pipeline ms", (double)(is[11] - was[11]) / 1e6);
#if defined(SNX_TRACY)
            for (u32 k = 0; k < VK_WAIT_N; k++)
                SNX_PLOT(wait_plot_name(k), (double)(is[12 + k] - was[12 + k]) / 1e6);
#endif
            was_drawn = vk_drawn();
            if (d > 50000000) {
                slow_frames++;
#if defined(SNX_TRACY)
                /* The first hitch of a burst turns on the detail that makes the next one's cause visible. One message
                   marks the arm on the timeline; no zone brackets it and no clock is read here. */
                if (snx_tracy_attached() && !deep_armed) {
                    deep_zone_callstack = atomic_load_explicit(&snx_tracy_zone_callstack, memory_order_relaxed);
                    deep_memory_detail = atomic_load_explicit(&snx_tracy_memory_detail, memory_order_relaxed);
                    deep_memory_callstack = atomic_load_explicit(&snx_tracy_memory_callstack, memory_order_relaxed);
                    deep_gpu_zone_callstack = atomic_load_explicit(&snx_tracy_gpu_zone_callstack, memory_order_relaxed);
                    deep_frame_images = atomic_load_explicit(&snx_tracy_frame_images_live, memory_order_relaxed);
                    atomic_store_explicit(&snx_tracy_zone_callstack, 8, memory_order_relaxed);
                    atomic_store_explicit(&snx_tracy_memory_detail, 1, memory_order_relaxed);
                    atomic_store_explicit(&snx_tracy_memory_callstack, 8, memory_order_relaxed);
                    atomic_store_explicit(&snx_tracy_gpu_zone_callstack, 8, memory_order_relaxed);
                    atomic_store_explicit(&snx_tracy_frame_images_live, 1, memory_order_relaxed);
                    deep_deadline_ns = now_ns + 1000000000ull;
                    deep_frames_left = 5;
                    deep_armed = 1;
                    SNX_MSG("vulkan: deep Tracy detail armed for the next hitches",
                            sizeof("vulkan: deep Tracy detail armed for the next hitches") - 1);
                }
#endif
                LOG_LIMIT(200,
                          "vulkan: a %llu ms frame: %llu shaders translated (%llu ms), %llu pipelines made (%llu ms waited "
                          "for), %llu render targets made, %llu texture uploads (%llu KB), %llu ms in finishes; "
                          "%llu internal texture pipelines (%llu ms); GPU waits finish/recycle/submit %llu/%llu/%llu ms\n",
                          (unsigned long long)(d / 1000000), (unsigned long long)(is[4] - was[4]),
                          (unsigned long long)(is[5] - was[5]), (unsigned long long)(is[0] - was[0]),
                          (unsigned long long)(is[3] - was[3]), (unsigned long long)(is[8] - was[8]),
                          (unsigned long long)(is[6] - was[6]), (unsigned long long)((is[7] - was[7]) >> 10),
                          (unsigned long long)(is[9] - was[9]),
                          (unsigned long long)(is[10] - was[10]),
                          (unsigned long long)((is[11] - was[11]) / 1000000),
                          (unsigned long long)((is[12 + VK_WAIT_FINISH] - was[12 + VK_WAIT_FINISH]) / 1000000),
                          (unsigned long long)((is[12 + VK_WAIT_RECYCLE] - was[12 + VK_WAIT_RECYCLE]) / 1000000),
                          (unsigned long long)((is[12 + VK_WAIT_SUBMIT] - was[12 + VK_WAIT_SUBMIT]) / 1000000));
                /* These CPU categories exclude nested resource categories. Pipeline and wait counters above can
                   overlap them, so the two groups must not be added as independent parts of a frame. */
                for (u32 k = 0; k < VK_RESOURCE_N; k++) {
                    u64 ns = resource_is.ns[k] - resource_was.ns[k];
                    if (ns >= 1000000)
                        LOG_LIMIT(400, "vulkan: frame resource CPU: %s %llu ms (%llu calls)\n", g_resource_name[k],
                                  (unsigned long long)(ns / 1000000),
                                  (unsigned long long)(resource_is.calls[k] - resource_was.calls[k]));
                }
#if defined(SNX_TRACY)
                /* The message pane's at-a-glance cause of a hitch: the frame's time and its largest costs, each with
                   its unit. One category can contain another (a resource call inside a wait or pipeline work), so
                   these values are not summed. The class is the numeric cause of the winning row for the plot:
                   1 shader, 2 pipeline build, 3 pipeline wait, 4 finish, 5 resource upload, 6 texture pipeline,
                   0 any other cost (the GPU waits here). */
                if (snx_tracy_attached()) {
                    struct {
                        u64 ns;
                        const char* name;
                        int cls;
                    } hc[7], hswap;
                    u32 hn = 0, hi, hj;
#define HITCH_COST(ns_, name_, cls_)                                                                                   \
    do {                                                                                                               \
        u64 hns_ = (ns_);                                                                                              \
        if (hns_ >= 1000000ull) { /* a cost under a millisecond reads as 0 ms */                                     \
            hc[hn].ns = hns_;                                                                                          \
            hc[hn].name = (name_);                                                                                     \
            hc[hn].cls = (cls_);                                                                                       \
            hn++;                                                                                                      \
        }                                                                                                              \
    } while (0)
                    /* the same per-present deltas as the log: the ms counters scaled to ns so all costs rank alike */
                    HITCH_COST((is[2] - was[2]) * 1000000ull, "pipeline make", 2);
                    HITCH_COST((is[3] - was[3]) * 1000000ull, "pipeline wait", 3);
                    HITCH_COST((is[5] - was[5]) * 1000000ull, "shader translate", 1);
                    HITCH_COST((is[9] - was[9]) * 1000000ull, "finish", 4);
                    HITCH_COST(is[11] - was[11], "texture pipeline", 6);
                    { /* the wait and the resource category that cost the most this frame */
                        u32 w = 0, r = 0;
                        for (u32 k = 1; k < VK_WAIT_N; k++)
                            if (is[12 + k] - was[12 + k] > is[12 + w] - was[12 + w]) w = k;
                        for (u32 k = 1; k < VK_RESOURCE_N; k++)
                            if (resource_is.ns[k] - resource_was.ns[k] > resource_is.ns[r] - resource_was.ns[r]) r = k;
                        HITCH_COST(is[12 + w] - was[12 + w], g_vk_wait_name[w], 0);
                        HITCH_COST(resource_is.ns[r] - resource_was.ns[r], g_resource_name[r], 5);
                    }
#undef HITCH_COST
                    for (hi = 0; hi < hn; hi++) /* largest first */
                        for (hj = hi + 1; hj < hn; hj++)
                            if (hc[hj].ns > hc[hi].ns) {
                                hswap = hc[hi];
                                hc[hi] = hc[hj];
                                hc[hj] = hswap;
                            }
                    char htext[256];
                    size_t hused = (size_t)snprintf(htext, sizeof htext, "%llu ms frame:",
                                                    (unsigned long long)(d / 1000000));
                    for (hi = 0; hi < hn && hused < sizeof htext - 1; hi++) {
                        int added = snprintf(htext + hused, sizeof htext - hused, " %s %llu ms", hc[hi].name,
                                             (unsigned long long)(hc[hi].ns / 1000000));
                        if (added <= 0 || (size_t)added >= sizeof htext - hused) break;
                        hused += (size_t)added;
                    }
                    SNX_MSG(htext, hused);
                    /* one number for the cause, for a plot of a run's hitches; 0 when no cost reached a millisecond */
                    SNX_PLOT("hitch class", (double)(hn ? hc[0].cls : 0));
                }
#endif
            }
            if (d > slowest_ns) slowest_ns = d;
        }
        /* log_level 3: the CPU work a resource category takes over 600 presents, which is where a steady scene's
           time goes: a slow frame's line only says what one frame did. The window is counted from a mark rather than
           by the present's number, so no window is longer than a steady 600: the first one would otherwise hold what
           ran before it, and a window the setting was off for would count its presents too */
        if (g_vk_present + 1u - res_mark >= 600) {
            static VkResourceStats res_was;
            const u32 span = g_vk_present + 1u - res_mark; /* unsigned: a wrapped present's number still counts on */
            if (g_settings.log_level >= 3 && res_have) {
                for (u32 k = 0; k < VK_RESOURCE_N; k++) {
                    u64 ns = resource_is.ns[k] - res_was.ns[k], n = resource_is.calls[k] - res_was.calls[k];
                    if (ns < 10000000 || !n) continue;
                    LOG("vulkan: CPU a frame over %u presents: %s %.2f ms (%llu calls, %.3f ms each)\n", span,
                        g_resource_name[k], (double)ns / 1e6 / (double)span, (unsigned long long)n,
                        (double)ns / 1e6 / (double)n);
                }
            }
            res_mark = g_vk_present + 1u, res_was = resource_is, res_have = 1;
        }
        memcpy(was, is, sizeof was);
        resource_was = resource_is;
        last_present_ns = now_ns;
        g_vk_present++;
        gq_present();
        atomic_fetch_add_explicit(&g_vk_texture_epoch, 1,
                                  memory_order_relaxed); /* a frame's snapshots never outlive it */
        {
            SnxStatsGpu gpu = {0};
            if (atomic_load_explicit((_Atomic int*)&g_settings.stats,
                                     memory_order_relaxed)) { /* read only while the box shows */
                gpu.busy_ns = vk_gpuprof_busy_ns();
                gpu.timed = vk_gpuprof_timed();
                vk_mem_driver_use(&gpu.vram, &gpu.vram_budget, &gpu.vram_ours);
                gpu.compiled = is[0]; /* vk_pipeline_stats' pipelines made */
                gpu.encoded = vk_astc_dispatches();
            }
            stats_frame(now_ns, &gpu);
        }
        { /* the shader cache of earlier runs found empty, and the BC7 cache, which starts empty in every run where
             it runs: said over the game once, as the frames to come wait for the work */
            static int cold_said;
            if (!cold_said) {
                const int shaders = vk_pipeline_cache_cold(), textures = vk_bc7_cache_max() != 0;
                if ((cold_said = overlay_cold_cache(shaders, textures)))
                    LOG("vulkan: %s%s%s: \"%s\" over the game\n",
                        shaders ? "the shader cache started empty (no shader or pipeline of an earlier run)" : "",
                        shaders && textures ? ", and " : "",
                        textures ? "the BC7 cache starts empty, as in every run" : "",
                        overlay_cold_cache_words(shaders, textures));
            }
        }
        if (g_vk_present == 1 || g_vk_present % 600 == 0) {
            guest_stats_log(now_ns, g_vk_present);
            gq_stats_log(g_vk_present == 1 ? 0 : 600);
            ipc_stats_log(now_ns);
        }
        /* What resource maintenance cost this frame. A trim can land results and wait for the GPU, so this is a plot
           with a start time, not a zone. The existing "vk resource" plots give the categories; this is their sum. */
        u64 t_maint = snx_tracy_attached() ? plat_ns() : 0; /* a plot's alone */
        vk_mem_present();
        if (g_last) vk_surf_touch(g_last); /* what screenshots read stays */
        vk_tex_frame();
        vk_buf_frame();
        vk_own_trim(); /* before the caches' trim: what it lands is room the trim then need not make */
        vk_bl_scratch_trim();
        vk_mem_release_run();
        vk_mem_trim(0, 0);
        SNX_PLOT("vk pres maintenance ms", (double)(plat_ns() - t_maint) / 1e6);
        if (g_vk_present % 600 == 0) {
            char cs_why[256];
            u64 cs_skipped = vk_cs_skipped(cs_why, sizeof cs_why);
            LOG("vulkan: %llu draws, %llu skipped (%llu mesh draws, %llu skipped, %llu with a compute task); %llu "
                "dispatches in %llu batches "
                "(%llu ms waiting), %llu skipped%s; "
                "%llu finishes (%llu ms); %llu reads past queued releases (%llu samples counts written on the GPU); "
                "%llu descriptor sets written, %llu reused (%u descriptor pools, %llu sets with texture arrays taken "
                "from them); "
                "%llu draws kept an earlier one's shaders and pipeline (%llu checked), %llu the last one's targets\n",
                (unsigned long long)vk_drawn(), (unsigned long long)g_vk_skipped, (unsigned long long)g_vk_mesh_draws,
                (unsigned long long)(g_vk_mesh_draws - g_vk_mesh_drawn), (unsigned long long)g_vk_mesh_task_compute,
                (unsigned long long)g_vk_dispatches,
                (unsigned long long)g_vk_cs_batches,
                (unsigned long long)(atomic_load_explicit(&g_vk_cs_wait_ns, memory_order_relaxed) / 1000000),
                (unsigned long long)cs_skipped, cs_why, (unsigned long long)g_vk_finishes,
                (unsigned long long)(g_vk_finish_ns / 1000000),
                (unsigned long long)atomic_load_explicit(&g_vk_release_forwards, memory_order_relaxed),
                (unsigned long long)atomic_load_explicit(&g_vk_counts_on_gpu, memory_order_relaxed),
                (unsigned long long)g_vk_dset_new, (unsigned long long)g_vk_dset_reused, vk_desc_pools(),
                (unsigned long long)vk_desc_array_sets(), (unsigned long long)g_vk_draw_kept,
                (unsigned long long)g_vk_draw_checked, (unsigned long long)g_vk_targets_kept);
            {
                /* the GPU thread's cost of the work it replays, a measure that doesn't hang on how fast the scene
                   runs: its busy time a present, and that time over the draws and dispatches it set up */
                static u64 busy_was, drawn_was, disp_was;
                const u64 busy = gpu_thread_busy_ns() - busy_was, drawn = vk_drawn() - drawn_was,
                          disp = g_vk_dispatches - disp_was;
                if (drawn + disp)
                    LOG("vulkan: the GPU thread over the last 600 presents: busy %.2f ms a present, %.2f us a draw "
                        "or dispatch (%.1f draws and %.1f dispatches a present)\n",
                        (double)busy / 1e6 / 600, (double)busy / 1e3 / (double)(drawn + disp), (double)drawn / 600,
                        (double)disp / 600);
                busy_was += busy;
                drawn_was = vk_drawn();
                disp_was = g_vk_dispatches;
            }
            vk_render_stats_log();
            if (g_settings.draw_run_stats) vk_rec_runs_log();
            gmmu_alias_log();
            if (g_vk_depth_apart_draws) {
                static u64 apart_was, moved_was;
                LOG("vulkan: %llu draws of the last 600 frames clip and clamp depth, as the console's clamp off does, "
                    "%llu of them writing their own depth or taking a depth bias: depth past the viewport's range %s\n",
                    (unsigned long long)(g_vk_depth_apart_draws - apart_was),
                    (unsigned long long)(g_vk_depth_apart_moved - moved_was),
                    g_vk.has_depth_clip_enable ? "is clamped (VK_EXT_depth_clip_enable)"
                                               : "is undefined without VK_EXT_depth_clip_enable");
                apart_was = g_vk_depth_apart_draws;
                moved_was = g_vk_depth_apart_moved;
            }
            {
                static u64 synced_was;
                if (g_rec_barriers_synced != synced_was)
                    LOG("vulkan: %llu barriers of the last 600 frames waited for the recording thread to finish its "
                        "ring, for a structure chained to them\n",
                        (unsigned long long)(g_rec_barriers_synced - synced_was));
                synced_was = g_rec_barriers_synced;
            }
            {
                u64 pipes, hits, make_ms, pipe_ms, shaders, shader_ms, uploads, upload_bytes, partial, partial_bytes;
                vk_pipeline_stats(&pipes, &hits, &make_ms, &pipe_ms, &shaders, &shader_ms);
                u64 fast, early_fast, so;
                vk_pipeline_fast_stats(&fast, &early_fast, &so);
                vk_tex_stats(&uploads, &upload_bytes);
                vk_tex_partial_stats(&partial, &partial_bytes);
                LOG("vulkan: %llu shaders translated (%llu ms), %llu pipelines made (%llu of them shader "
                    "objects, which no pipeline cache serves; %llu from the cache by the driver's word, %llu in under "
                    "5 ms; %llu ms making, %llu ms waited for), %llu render targets made, %llu texture uploads (%llu MB), %llu of "
                    "them some blocks alone (%llu MB); %llu frames over 50 ms in the last 600, the slowest %llu ms\n",
                    (unsigned long long)shaders, (unsigned long long)shader_ms, (unsigned long long)pipes,
                    (unsigned long long)so, (unsigned long long)hits, (unsigned long long)fast,
                    (unsigned long long)make_ms, (unsigned long long)pipe_ms, (unsigned long long)vk_rt_made(),
                    (unsigned long long)uploads, (unsigned long long)(upload_bytes >> 20), (unsigned long long)partial,
                    (unsigned long long)(partial_bytes >> 20), (unsigned long long)slow_frames,
                    (unsigned long long)(slowest_ns / 1000000));
                vk_tex_check_log();
                vk_tex_take_log();
                vk_stamp_log(600);
                u64 folds, fold_pipes, fold_dropped;
                vk_shader_fold_stats(&folds, &fold_pipes, &fold_dropped);
                if (folds)
                    LOG("vulkan: %llu of those shaders translated again on the pipeline workers, to hold as constants "
                        "the constant buffer words their draws found %u submits in a row, %llu of them dropped; %llu "
                        "pipelines made for them before a draw took one\n",
                        (unsigned long long)folds, SH_CB_FOLD_STABLE, (unsigned long long)fold_dropped,
                        (unsigned long long)fold_pipes);
                slow_frames = slowest_ns = 0;
                if (g_vk.has_gpl) {
                    u64 made[4], hits[4], make_ms[4], links, link_ms, opts, opt_ms;
                    vk_pipeline_lib_stats(made, hits, make_ms, &links, &link_ms, &opts, &opt_ms);
                    LOG("vulkan: pipeline libraries: %llu pre-rasterization and %llu fragment shader parts made (%llu "
                        "and %llu from the cache, %llu and %llu ms), %llu vertex input and %llu fragment output parts "
                        "(%llu ms); %llu links (%llu ms); %llu optimized pipelines made in the background (%llu ms), "
                        "for %llu links drawn in %u presents or more\n",
                        (unsigned long long)made[1], (unsigned long long)made[2], (unsigned long long)hits[1],
                        (unsigned long long)hits[2], (unsigned long long)make_ms[1], (unsigned long long)make_ms[2],
                        (unsigned long long)made[0], (unsigned long long)made[3],
                        (unsigned long long)(make_ms[0] + make_ms[3]), (unsigned long long)links,
                        (unsigned long long)link_ms, (unsigned long long)opts, (unsigned long long)opt_ms,
                        (unsigned long long)vk_pipeline_opt_asked(), PIPE_OPT_PRESENTS);
                    if (g_vk.has_shader_objects) {
                        u64 so_made, so_binary, so_ms, so_mb;
                        vk_so_stats(&so_made, &so_binary, &so_ms, &so_mb);
                        LOG("vulkan: shader objects: %llu made (%llu from the binaries of earlier runs, %llu ms), "
                            "%llu MB of SPIR-V kept for them\n",
                            (unsigned long long)so_made, (unsigned long long)so_binary, (unsigned long long)so_ms,
                            (unsigned long long)so_mb);
                    }
                    u64 cached_tries, cached, cached_ms;
                    vk_pipeline_lib_cached_stats(&cached_tries, &cached, &cached_ms);
                    if (cached_tries)
                        LOG("vulkan: %llu of %llu new pipelines were optimized ones from the pipeline cache, with no "
                            "link (%llu ms asking it)\n",
                            (unsigned long long)cached, (unsigned long long)cached_tries,
                            (unsigned long long)cached_ms);
                    u64 warm_made, warm_hit, warm_ms;
                    vk_pipeline_lib_warm_stats(&warm_made, &warm_hit, &warm_ms);
                    if (warm_made)
                        LOG("vulkan: %llu shipped programs' parts warmed ahead of their draws (%llu from the cache, "
                            "%llu ms)\n",
                            (unsigned long long)warm_made, (unsigned long long)warm_hit,
                            (unsigned long long)warm_ms);
                    u64 waits, wait_ms, behind_ms, max_ms;
                    int opt_workers;
                    vk_pipeline_lib_waits(&waits, &wait_ms, &behind_ms, &max_ms, &opt_workers);
                    LOG("vulkan: %llu new pipelines of draws waited %llu ms for a worker (%llu ms of it with every "
                        "worker busy and one or more on an optimized pipeline), the longest %llu ms; %d worker(s) at "
                        "most on optimized pipelines\n",
                        (unsigned long long)waits, (unsigned long long)wait_ms, (unsigned long long)behind_ms,
                        (unsigned long long)max_ms, opt_workers);
                }
                u64 bc7_levels, bc7_hits, bc7_bytes, bc7_rgba8;
                VkBc7CacheStats cache;
                vk_astc_stats(&bc7_levels, &bc7_hits, &bc7_bytes, &bc7_rgba8);
                vk_bc7_cache_stats(&cache);
                if (bc7_levels)
                    LOG("vulkan: %llu ASTC texture levels or regions uploaded straight to BC7, %llu MB where RGBA8 "
                        "takes %llu MB; %llu encoder dispatches in all\n",
                        (unsigned long long)bc7_levels, (unsigned long long)(bc7_bytes >> 20),
                        (unsigned long long)(bc7_rgba8 >> 20), (unsigned long long)vk_astc_dispatches());
                if (cache.levels)
                    LOG("vulkan: the BC7 cache gave %llu levels, and %llu more were copied from textures that held "
                        "them; of %llu levels met it holds %llu MB (%llu at most): it kept %llu encodes, let %llu go "
                        "for levels used more, did not keep %llu, and freed %llu MB at low memory words\n",
                        (unsigned long long)bc7_hits, (unsigned long long)vk_astc_bc7_copies(),
                        (unsigned long long)cache.levels, (unsigned long long)(cache.bytes >> 20),
                        (unsigned long long)(vk_bc7_cache_max() >> 20), (unsigned long long)cache.stored,
                        (unsigned long long)cache.evicted, (unsigned long long)cache.refused,
                        (unsigned long long)(cache.released >> 20));
                u64 choice_levels, choice_bytes, choice_given, choice_known;
                vk_bc7_choices_stats(&choice_levels, &choice_bytes, &choice_given, &choice_known);
                if (choice_levels || choice_given)
                    LOG("vulkan: the BC7 encoder's choices: %llu of the %llu blocks of kept levels encoded since the start took a kept "
                        "one in place of the search; %llu levels' kept (%llu KB), written at the exit\n",
                        (unsigned long long)choice_known, (unsigned long long)choice_given,
                        (unsigned long long)choice_levels, (unsigned long long)(choice_bytes >> 10));
                VkBc7LaterTime lt;
                vk_bc7_later_time(&lt);
                if (lt.strips || lt.untimed)
                    LOG("vulkan: the BC7 encoder between frames on the GPU since the start: %llu strips, %.1f ms for "
                        "%llu blocks (%.0f ns a block), %llu of them given a kept choice; strips whose every block had "
                        "one %.0f ns a block (%llu blocks), strips with none %.0f ns a block (%llu blocks); %llu strips "
                        "found no timestamps free\n",
                        (unsigned long long)lt.strips, (double)lt.ns / 1e6, (unsigned long long)lt.blocks,
                        lt.blocks ? (double)lt.ns / (double)lt.blocks : 0.0, (unsigned long long)lt.known,
                        lt.all_blocks ? (double)lt.all_ns / (double)lt.all_blocks : 0.0,
                        (unsigned long long)lt.all_blocks,
                        lt.none_blocks ? (double)lt.none_ns / (double)lt.none_blocks : 0.0,
                        (unsigned long long)lt.none_blocks, (unsigned long long)lt.untimed);
                VkLaterStats later;
                vk_tex_later_stats(&later);
                if (later.made || later.waiting || later.restarted || later.went_hot)
                    LOG("vulkan: %llu ASTC textures made BC7 between frames (%llu MB of RGBA8 freed, %llu blocks "
                        "encoded, %llu encodes started over for a write); %u waiting, %llu MB as RGBA8; %u held "
                        "Exact for their writes (%llu went so, %llu made BC7 again)\n",
                        (unsigned long long)later.made, (unsigned long long)(later.freed >> 20),
                        (unsigned long long)later.blocks, (unsigned long long)later.restarted, later.waiting,
                        (unsigned long long)(later.waiting_bytes >> 20), later.hot, (unsigned long long)later.went_hot,
                        (unsigned long long)later.cooled);
                VkAstcBackground bg;
                vk_astc_background_stats(&bg);
                if (bg.quick || bg.hits)
                    LOG("vulkan: %llu very large ASTC levels encoded quickly, %llu given their fast build in the "
                        "background (%llu done, %llu going: %llu pieces stored, %llu pieces on the GPU, %llu loaded "
                        "from the cache), %llu whose fast build came from the cache\n",
                        (unsigned long long)bg.quick, (unsigned long long)bg.made, (unsigned long long)bg.finished,
                        (unsigned long long)bg.pending, (unsigned long long)bg.stored,
                        (unsigned long long)bg.gpu_pieces, (unsigned long long)bg.loaded, (unsigned long long)bg.hits);
                vk_astc_kind_say();
                vk_astc_quick_say();
                u64 sparse_binds, sparse_ns;
                vk_sparse_stats(&sparse_binds, &sparse_ns);
                if (sparse_binds)
                    LOG("vulkan: %llu sparse binds of the textures mapped in part (%llu ms waited for)\n",
                        (unsigned long long)sparse_binds, (unsigned long long)(sparse_ns / 1000000));
                u64 early_made, early_hits, early_left;
                vk_pipeline_prewarm_stats(&early_made, &early_hits, &early_left);
                if (early_made || early_left)
                    LOG("vulkan: %llu pipelines of earlier runs made in the background (%llu from the cache by the "
                        "driver's word, %llu in under 5 ms), %llu still to make\n",
                        (unsigned long long)early_made, (unsigned long long)early_hits, (unsigned long long)early_fast,
                        (unsigned long long)early_left);
            }
            {
                /* each memory heap's use and the driver's budget for it (VK_EXT_memory_budget), and our own memory in
                   it (devmem.c's blocks): past the budget the driver moves memory, and the heap the CPU maps (the BAR window)
                   is the one to watch. NVIDIA counts the whole system's use of the window as ours, and budgets what
                   is left of it (cmd.c bar_room) */
                DevMemBudget b[VK_MAX_MEMORY_HEAPS];
                const VkPhysicalDeviceMemoryProperties* mp;
                char line[256];
                size_t at = 0;
                vk_devmem_budgets(b);
                mp = vk_devmem_props();
                for (u32 q = 0; q < mp->memoryHeapCount && at < sizeof line; q++)
                    at += (size_t)snprintf(
                        line + at, sizeof line - at, "%s heap %u %llu of %llu MB (%llu ours, %llu of it allocated)",
                        q ? "," : "", q, (unsigned long long)(b[q].usage >> 20),
                        (unsigned long long)(b[q].budget >> 20), (unsigned long long)(b[q].block_bytes >> 20),
                        (unsigned long long)(b[q].allocated_bytes >> 20));
                LOG("vulkan: memory used and budgeted:%s\n", line);
            }
            vk_ledger_log();
            vk_own_log();
            vk_all_barrier_log();
            vk_dma_log();
            vk_buf_frame_done_log();
            vk_lock_log();
            vk_mirror_diff_log();
            vk_mirror_sync_log();
            vk_cbv_log();
            {
                /* what the caches hold, which vk_mem_trim keeps within the budget */
                u32 nrt, ntex, nbuf, parked, none;
                u64 brt, btex, bbuf, usage, budget, trimmed;
                vk_surf_stats(VK_LRU_RT, &nrt, &brt, &parked);
                vk_surf_stats(VK_LRU_TEX, &ntex, &btex, &none);
                vk_buf_stats(&nbuf, &bbuf);
                vk_mem_use(&usage, &budget);
                trimmed = vk_mem_trimmed();
                LOG("vulkan: caches: %u render targets (%llu MB, %u parked), %u textures (%llu MB), %u buffers (%llu "
                    "MB); %llu of %llu MB in use as they count it, %llu MB freed for the budget so far; %llu MB of "
                    "textures freed so far because the game ended them\n",
                    nrt, (unsigned long long)(brt >> 20), parked, ntex, (unsigned long long)(btex >> 20), nbuf,
                    (unsigned long long)(bbuf >> 20), (unsigned long long)(usage >> 20),
                    (unsigned long long)(budget >> 20), (unsigned long long)(trimmed >> 20),
                    (unsigned long long)(vk_surf_ended_freed() >> 20));
                /* the same textures and targets by what their images hold: where the GPU's memory goes by format */
                if (g_settings.vram_by_format) vk_surf_census_log("every 600 presents, vram_by_format=1");
                VkRtKinds k;
                vk_rt_kinds(&k);
                /* the copies held by the reason they were made for: a corner, a draw sampling its target... */
                char by[512] = "";
                int at = 0;
                for (int w = 0; w < VK_RT_COPY_N && at >= 0 && (size_t)at < sizeof by; w++)
                    if (k.copies_by[w])
                        at +=
                            snprintf(by + at, sizeof by - (size_t)at, "%s%u for %s (%llu MB)", at ? ", " : "",
                                     k.copies_by[w], vk_rt_copy_why(w), (unsigned long long)(k.copy_bytes_by[w] >> 20));
                LOG("vulkan: render targets by what they hold: %u that later ones drew all over (%llu MB, %u parked), "
                    "%u that memory holds or that hold nothing (%llu MB, %u parked), %u with pixels memory lacks (%llu "
                    "MB, %u parked); %u copies of them (%llu MB%s%s), %llu let go so far as no bind asked for them "
                    "(%llu MB); %llu MB let go that the frames in flight still hold\n",
                    k.n[0], (unsigned long long)(k.bytes[0] >> 20), k.parked[0], k.n[1],
                    (unsigned long long)(k.bytes[1] >> 20), k.parked[1], k.n[2], (unsigned long long)(k.bytes[2] >> 20),
                    k.parked[2], k.copies, (unsigned long long)(k.copy_bytes >> 20), at ? ": " : "", by,
                    (unsigned long long)k.copies_gone, (unsigned long long)(k.copies_gone_bytes >> 20),
                    (unsigned long long)(vk_deferred_bytes() >> 20));
            }
            vk_tex_report_log();
            LOG("vulkan: %llu draws sampled a target they render to in place (%llu barriers in passes, %llu passes "
                "begun again, %llu drawn two times, %llu feedback draws kept in place), %llu through a copy; %llu "
                "copies of targets written; %llu guest barriers that the barrier before them covered, %llu kept in the "
                "pass with nothing for a barrier from all work to order\n",
                (unsigned long long)g_vk_fb_draws, (unsigned long long)g_vk_fb_barriers,
                (unsigned long long)g_vk_fb_restarts, (unsigned long long)g_vk_predraws,
                (unsigned long long)g_vk_predraw_refused,
                (unsigned long long)g_vk_rt_copies, (unsigned long long)g_vk_rt_copy_writes,
                (unsigned long long)g_vk_barriers_merged, (unsigned long long)g_vk_barriers_in_pass);
            vk_predraw_report();
            vk_rt_copy_log();
            if (g_vk_capture_draws || g_vk_capture_capped)
                LOG("vulkan: %llu draws captured a primitive at a time (%llu primitives), %llu skipped past %u "
                    "primitives\n",
                    (unsigned long long)g_vk_capture_draws, (unsigned long long)g_vk_capture_primitives,
                    (unsigned long long)g_vk_capture_capped, VK_CAPTURE_PRIMITIVES_MAX);
            LOG("vulkan: %llu rendering passes, %llu clear commands, %llu attachments cleared and %llu left undefined "
                "by their load op; %llu buffers filled ahead of the passes\n",
                (unsigned long long)g_vk_passes, (unsigned long long)g_vk_clear_cmds,
                (unsigned long long)g_vk_clear_loads, (unsigned long long)g_vk_dontcare_loads,
                (unsigned long long)vk_buf_ahead());
            vk_pass_ends_log();
            vk_vrs_log();
            vk_finishes_log();
            vk_waits_log();
            vk_render_predicate_log();
            vk_ww_stats(600);
            {
                GpuPollStats ps;
                gpu_poll_stats(&ps);
                LOG("gpu: the GPU thread slept %llu times after a kick (%.1f ms), %llu after new work (%.1f ms), %llu to "
                    "the timeout (%.1f ms); polls not done: %llu at an event, %llu at a sync wait, %llu settling, %llu "
                    "for a present's turn, %llu other\n",
                    (unsigned long long)ps.sleeps[0], (double)ps.sleep_ns[0] / 1e6, (unsigned long long)ps.sleeps[1],
                    (double)ps.sleep_ns[1] / 1e6, (unsigned long long)ps.sleeps[2], (double)ps.sleep_ns[2] / 1e6,
                    (unsigned long long)ps.misses[GPU_POLL_EVENT], (unsigned long long)ps.misses[GPU_POLL_SYNC],
                    (unsigned long long)ps.misses[GPU_POLL_SETTLE], (unsigned long long)ps.misses[GPU_POLL_PRESENT],
                    (unsigned long long)ps.misses[GPU_POLL_OTHER]);
            }
            vk_descriptors_stats();
            static u64 cut_was, skipped_was;
            if (g_vk_publish_reads_cut != cut_was)
                LOG("vulkan: %llu publishes read only the bytes their flush leaves, %.1f MB not read\n",
                    (unsigned long long)(g_vk_publish_reads_cut - cut_was),
                    (double)(g_vk_publish_bytes_skipped - skipped_was) / 1048576.0);
            cut_was = g_vk_publish_reads_cut;
            skipped_was = g_vk_publish_bytes_skipped;
            static u64 inplace_runs_was, inplace_bytes_was;
            if (g_vk_inplace_runs != inplace_runs_was)
                LOG("vulkan: texture loads read %llu runs of GPU results in place, %.1f MB not copied\n",
                    (unsigned long long)(g_vk_inplace_runs - inplace_runs_was),
                    (double)(g_vk_inplace_bytes - inplace_bytes_was) / 1048576.0);
            inplace_runs_was = g_vk_inplace_runs;
            inplace_bytes_was = g_vk_inplace_bytes;
            static u64 indirect_cmds_was, indirect_copies_was;
            if (g_vk_copy_indirect_cmds != indirect_cmds_was)
                LOG("vulkan: %llu indirect copies took %llu copies of kept results\n",
                    (unsigned long long)(g_vk_copy_indirect_cmds - indirect_cmds_was),
                    (unsigned long long)(g_vk_copy_indirect_copies - indirect_copies_was));
            indirect_cmds_was = g_vk_copy_indirect_cmds;
            indirect_copies_was = g_vk_copy_indirect_copies;
            /* what the GPU engines keep on the GPU (docs/layers/gpu/ownership.md), and what the CPU had to wait for */
            u64 by[OWN_BY_N];
            own_landings_by(by);
            LOG("vulkan: GPU-owned guest memory landed for the CPU %llu times (%llu for the runtime's own access, "
                "%llu for a read of the game's code, %llu for a write of it), render targets written back for an "
                "engine %llu times, %llu dropped for a guest write over all of them, %llu for a GPU mapping change "
                "under them; block linear targets watched %llu times, published for a CPU access %llu times and at a "
                "release %llu times\n",
                (unsigned long long)own_landings(), (unsigned long long)by[OWN_BY_RUNTIME],
                (unsigned long long)by[OWN_BY_READ], (unsigned long long)by[OWN_BY_WRITE],
                (unsigned long long)g_vk_rt_readbacks, (unsigned long long)g_vk_rt_dropped,
                (unsigned long long)g_vk_rt_remapped, (unsigned long long)g_vk_rt_watch.arms,
                (unsigned long long)g_vk_rt_watch.hits, (unsigned long long)g_vk_rt_watch.publishes);
            /* the command stream's own writes to guest memory, and the landings that they forced (gpu.c) */
            static const char* const inline_kind[GPU_INLINE_N] = {
                "inline-to-memory pitch linear", "inline-to-memory block linear", "NVN uniform buffer updates"};
            static u64 inline_was[GPU_INLINE_N][5];
            for (u32 k = 0; k < GPU_INLINE_N; k++) {
                const GpuInlineStat* st = &g_gpu_inline[k];
                u64 now[5] = {atomic_load_explicit(&st->n, memory_order_relaxed),
                              atomic_load_explicit(&st->bytes, memory_order_relaxed),
                              atomic_load_explicit(&st->forced, memory_order_relaxed),
                              atomic_load_explicit(&st->forced_bytes, memory_order_relaxed),
                              atomic_load_explicit(&st->forced_ns, memory_order_relaxed)};
                if (now[0] != inline_was[k][0])
                    LOG("vulkan: %s: %llu writes (%.2f MB), %llu landings while they wrote (%.2f MB, %.2f ms)\n",
                        inline_kind[k], (unsigned long long)(now[0] - inline_was[k][0]),
                        (double)(now[1] - inline_was[k][1]) / 1048576.0,
                        (unsigned long long)(now[2] - inline_was[k][2]),
                        (double)(now[3] - inline_was[k][3]) / 1048576.0, (double)(now[4] - inline_was[k][4]) / 1e6);
                for (u32 j = 0; j < 5; j++) inline_was[k][j] = now[j];
            }
            static u64 rcond_was[GPU_RCOND_N + 1];
            u64 rcond[GPU_RCOND_N + 1], rcond_any = 0;
            for (u32 k = 0; k < GPU_RCOND_N; k++)
                rcond[k] = atomic_load_explicit(&g_gpu_rcond[k], memory_order_relaxed);
            rcond[GPU_RCOND_N] = atomic_load_explicit(&g_gpu_rcond_cpu_ns, memory_order_relaxed);
            for (u32 k = 0; k < GPU_RCOND_N; k++) rcond_any |= rcond[k] - rcond_was[k];
            if (rcond_any)
                LOG("vulkan: NVN render enables: %llu of a fixed mode, %llu the renderer knew, %llu left to the GPU, "
                    "%llu read on the CPU (%.3f ms)\n",
                    (unsigned long long)(rcond[GPU_RCOND_FIXED] - rcond_was[GPU_RCOND_FIXED]),
                    (unsigned long long)(rcond[GPU_RCOND_KNOWN] - rcond_was[GPU_RCOND_KNOWN]),
                    (unsigned long long)(rcond[GPU_RCOND_GPU] - rcond_was[GPU_RCOND_GPU]),
                    (unsigned long long)(rcond[GPU_RCOND_CPU] - rcond_was[GPU_RCOND_CPU]),
                    (double)(rcond[GPU_RCOND_N] - rcond_was[GPU_RCOND_N]) / 1e6);
            for (u32 k = 0; k <= GPU_RCOND_N; k++) rcond_was[k] = rcond[k];
            /* the render targets published, a present over the 600, by why (vk.h's VK_PUB_*) */
            static const char* const why[VK_PUB_N] = {"the CPU read it lately", "an import holds it",
                                                      "the CPU touched it", "no traps", "other callers"};
            char line[512];
            int at = 0;
            for (int k = 0; k < VK_PUB_N && at < (int)sizeof line; k++)
                at += snprintf(line + at, sizeof line - (size_t)at, "%s%s %.1f (%.2f MB, %.3f ms)", k ? ", " : "",
                               why[k], (double)g_vk_rt_watch.by[k] / 600.0,
                               (double)g_vk_rt_watch.bytes[k] / 600.0 / 1e6, (double)g_vk_rt_watch.ns[k] / 600.0 / 1e6);
            LOG("vulkan: render targets published a present, by why: %s\n", line);
            for (int k = 0; k < VK_PUB_N; k++)
                g_vk_rt_watch.by[k] = g_vk_rt_watch.bytes[k] = g_vk_rt_watch.ns[k] = 0;
        }
    }
    /* Offscreen frames still submit and advance the frame ring. g_last remains available for readback. */
    vk_submit(wait, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, signal); /* the window's pass, vk_ui_present */
    if (game) vk_renderdoc_present(g_vk_present);
    /* after the frame's submission, so that the GPU's piece of a background encode never holds up the present */
    vk_astc_background();
    vk_frame_next(); /* every show used this frame's slot and acquire semaphore, the menu's own too */
    if (signal) {
        /* after the frame's submission, whose semaphore it waits on, without waiting for its recording */
        /* display.c watches for it before it is made, which says so (vk_display_made) */
        u64 id = vk_display_id(), target = game && id ? vk_display_target(period_ns) : 0;
        vk_display_presented(g_vk.swapchain, id, game, released_ns, shown_syncpt);
        VkResult r = vk_rec_present(g_vk.swapchain, idx, signal, id, target);
        if (r == VK_ERROR_OUT_OF_DATE_KHR || (r == VK_SUBOPTIMAL_KHR && !g_vk.sc_turned))
            recreate = 1;
        else if (r == VK_ERROR_SURFACE_LOST_KHR)
            g_lost = 1;
        else
            VK_OK(r);
    } else /* not presented: displayed never, once the presents before it are done with */
        vk_display_presented(VK_NULL_HANDLE, 0, game, released_ns, shown_syncpt);
    /* the ASTC textures whose blocks' kind came back, to BC1, BC4 or BC5 where it says so, then the BC7 encoder's share
       of the frame after its present, which they never hold back */
    vk_tex_kind_frame();
    vk_tex_later_frame();
    {
        static u64 last_game_ns; /* the game's last frame shown, for the defrag's share of this one */
        u64 frame_ns = 0;
        if (game) {
            const u64 now = plat_ns();
            frame_ns = last_game_ns ? now - last_game_ns : 0;
            last_game_ns = now;
        }
        vk_tex_defrag_frame(frame_ns, game ? period_ns : 0);
    }
    if (recreate && !g_lost && !g_vk.sc_lost) { /* not when this frame's create found the surface lost */
        SNX_MSG("vk pres: finish to recreate after the present", sizeof("vk pres: finish to recreate after the present") - 1);
        SNX_ZONE_END(z_show); /* vk_finish blocks: its cost is in the plot, not in this zone */
        u64 t_fin = snx_tracy_attached() ? plat_ns() : 0;
        vk_finish();
        if (t_fin) finish_ns += plat_ns() - t_fin;
        vk_swapchain_create(kind);
    }
    if (g_vk.sc_lost) { /* a create found the surface lost: the next frame makes it anew */
        g_vk.sc_lost = 0;
        g_lost = 1;
    }
    SNX_PLOT("vk pres finish ms", (double)finish_ns / 1e6); /* the waits above that held this present back */
}

/* the game queued a buffer for display: show it, letterboxed to the window. A frame that can't be shown (minimized,
   no image to draw to) is still submitted, with the per-present bookkeeping, so frames don't pile up */
static void vkr_present_buffer(u64 cpu_addr, u32 w, u32 h, u32 pitch, u32 layout, u32 bhl, u32 fmt, const i32 crop[4],
                               u32 transform, u64 released_ns, u64 period_ns, u32 shown_syncpt) {
    SNX_ZONE_TV(z_present, "vk: present", (u64)w * h,
                 "%ux%u pitch %u fmt %#x layout %u bhl %u xform %u @%llx syncpt %u", w, h, pitch, fmt, layout, bhl,
                 transform, (unsigned long long)cpu_addr, shown_syncpt);
    vk_lock();
    vk_buf_writable_abort(); /* a draw abandoned during setup has no shader writes to land */
    vk_render_end();
    Surf* src = NULL;
    if (w && h && w <= g_vk.props.limits.maxImageDimension2D && h <= g_vk.props.limits.maxImageDimension2D) {
        src = vk_rt_for_cpu(cpu_addr, w, h);
        if (src && !src->f.is_int) {
        } else if (fmt == RENDERER_FORMAT_RGBA_1010102 || fmt == RENDERER_FORMAT_RGBA_FP16) {
            /* cpu_frame converts vi's 8-bit and 16-bit formats to RGBA8, which holds neither of these */
            LOG_LIMIT(4, "vulkan: a %ux%u frame of format %#x with no render target over its buffer is shown black\n",
                      w, h, fmt);
            src = NULL;
        } else
            src = cpu_frame(cpu_addr, w, h, pitch, layout, bhl, fmt);
    }
    /* the part of the buffer shown: vi's crop, or all of it */
    u32 x0 = 0, y0 = 0, x1 = w, y1 = h;
    if (crop[2] > crop[0] && crop[3] > crop[1] && crop[0] >= 0 && crop[1] >= 0) {
        x0 = (u32)crop[0] < w ? (u32)crop[0] : 0;
        y0 = (u32)crop[1] < h ? (u32)crop[1] : 0;
        x1 = (u32)crop[2] < w ? (u32)crop[2] : w;
        y1 = (u32)crop[3] < h ? (u32)crop[3] : h;
    }
    if (src) { /* the render target found for the buffer can be smaller than it: a crop outside it shows all of it */
        if (x1 > src->w) x1 = src->w;
        if (y1 > src->h) y1 = src->h;
        if (x1 <= x0 || y1 <= y0) {
            x0 = y0 = 0;
            x1 = w < src->w ? w : src->w;
            y1 = h < src->h ? h : src->h;
        }
    }
    SnxHdrFrame hdr = g_next_hdr; /* this present's alone: the next one's is an SDR frame's until it is said */
    g_next_hdr = (SnxHdrFrame){0};
    if (src) { /* in its pixels: targets are scaled */
        g_last = src;
        g_last_hdr = hdr;
        g_last_transform = transform;
        g_last_x = (u32)((u64)src->sw * x0 / src->w);
        g_last_y = (u32)((u64)src->sh * y0 / src->h);
        g_last_w = (u32)((u64)src->sw * x1 / src->w) - g_last_x;
        g_last_h = (u32)((u64)src->sh * y1 / src->h) - g_last_y;
    }
    if (prepare_screen_shown()) { /* a program switch's screen gives way before the game's frame takes its layer */
        ui_lock();
        prepare_screen_game_drew();
        ui_unlock();
    }
    if (src && overlay_loading_shown()) { /* and so does a loaded save state's box, before its first frame */
        ui_lock();
        overlay_game_drew();
        ui_unlock();
    }
    if (src && overlay_settings_waiting()) { /* the settings off their default, named from the game's first frame */
        ui_lock();
        overlay_settings_start(plat_ns());
        ui_unlock();
    }
    show(src, &hdr, x1 - x0, y1 - y0, transform, 1, released_ns, period_ns, shown_syncpt);
    atomic_store_explicit(&g_shown_ns, plat_ns(), memory_order_relaxed);
    vk_unlock();
}

/* the copy of a game's own image, w x h, in an sRGB format when srgb: made anew when either changes */
static Surf* gvk_frame(u32 w, u32 h, int srgb) {
    VkFormat vf = srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    if (g_gvk_img && (g_gvk_img->w != w || g_gvk_img->h != h || g_gvk_img->f.vk != vf)) {
        vk_defer_image(g_gvk_img->img, g_gvk_img->mem, g_gvk_img->present, g_gvk_img->att);
        if (g_last == g_gvk_img) g_last = NULL;
        free(g_gvk_img);
        g_gvk_img = NULL;
    }
    if (g_gvk_img) return g_gvk_img;
    Surf* s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->w = s->sw = w;
    s->h = s->sh = h;
    s->f = vk_rt_format(srgb ? 0xD6 : 0xD5); /* A8B8G8R8, sRGB or not */
    s->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    /* the window's pass samples an sRGB copy through a view of its bytes (present_quad.c), of the UNORM twin */
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                            .flags = srgb ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0,
                            .imageType = VK_IMAGE_TYPE_2D,
                            .format = vf,
                            .extent = {w, h, 1},
                            .mipLevels = 1,
                            .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                     VK_IMAGE_USAGE_SAMPLED_BIT,
                            .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    DevMemWant want = {.at = DM_DEVICE};
    if (!VK_OK(vk_devmem_image(&ii, &want, &s->img, &s->mem))) {
        free(s);
        return NULL;
    }
    vk_mem_track(s->mem, VK_OWN_UI);
    g_gvk_img = s;
    return s;
}

/* a game's own Vulkan image (renderer.h): blitted into the renderer's copy, which show() draws, after the game's work
   on the queue before it (the barrier's first scope), and given back to the game in its present layout */
static void vkr_present_image(u64 image, u32 fmt, u32 w, u32 h, const i32 crop[4]) {
    SNX_ZONE(z_present, "present image");
    vk_lock();
    vk_buf_writable_abort();
    vk_render_end();
    Surf* src = NULL;
    if (w && h && w <= g_vk.props.limits.maxImageDimension2D && h <= g_vk.props.limits.maxImageDimension2D)
        src = gvk_frame(w, h, is_srgb((VkFormat)fmt));
    u32 x0 = 0, y0 = 0, x1 = w, y1 = h;
    if (crop && crop[2] > crop[0] && crop[3] > crop[1] && crop[0] >= 0 && crop[1] >= 0) {
        x0 = (u32)crop[0] < w ? (u32)crop[0] : 0;
        y0 = (u32)crop[1] < h ? (u32)crop[1] : 0;
        x1 = (u32)crop[2] < w ? (u32)crop[2] : w;
        y1 = (u32)crop[3] < h ? (u32)crop[3] : h;
    }
    if (src) {
        VkCommandBuffer cb = vk_cmd();
        VkImage img = (VkImage)(uintptr_t)image;
        vk_barrier(cb, img, VK_IMAGE_ASPECT_COLOR_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                   VK_ACCESS_2_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_BLIT_BIT,
                   VK_ACCESS_2_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL);
        vk_surf_use(cb, src, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_BLIT_BIT,
                    VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkImageBlit b = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                         .srcOffsets = {{(i32)x0, (i32)y0, 0}, {(i32)x1, (i32)y1, 1}},
                         .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                         .dstOffsets = {{(i32)x0, (i32)y0, 0}, {(i32)x1, (i32)y1, 1}}};
        rec_CmdBlitImage(cb, img, VK_IMAGE_LAYOUT_GENERAL, src->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b,
                         VK_FILTER_NEAREST);
        g_last = src;
        g_last_hdr = (SnxHdrFrame){0};
        g_last_transform = 0;
        g_last_x = x0;
        g_last_y = y0;
        g_last_w = x1 - x0;
        g_last_h = y1 - y0;
    }
    if (prepare_screen_shown()) {
        ui_lock();
        prepare_screen_game_drew();
        ui_unlock();
    }
    if (src && overlay_settings_waiting()) { /* the settings off their default, named from the game's first frame */
        ui_lock();
        overlay_settings_start(plat_ns());
        ui_unlock();
    }
    SnxHdrFrame hdr = {0};
    show(src, &hdr, w, h, 0, 1, 0, 0, 0);
    atomic_store_explicit(&g_shown_ns, plat_ns(), memory_order_relaxed);
    vk_unlock();
}
/* the presenting thread's, before its present: nothing else reads g_next_hdr */
static void vkr_present_hdr(const SnxHdrFrame* frame) { g_next_hdr = *frame; }
/* what the display session tells a game (vi2's GetHdrStatus and GetHdrPaperWhite), any thread */
static int vkr_hdr_display(u32* peak, u32* paper_white) {
    if (!atomic_load_explicit(&g_vk.hdr_display, memory_order_relaxed)) return 0;
    *peak = (u32)g_settings.hdr_peak;
    *paper_white = snx_hdr_paper_white(g_settings.hdr_paper_white);
    return 1;
}

/* whether the window needs its picture drawn again though the game gave no frame: the on-screen layer is another
   (vk_ui_changed), or the window is: its surface, its size or the .ini's vsync (what show makes a swapchain for), or an
   event of its own came (uncovered, moved, back from behind) */
static int refresh_due(void) {
    static u32 seen = ~0u; /* the window's events at the last refresh drawn */
    u32 events = backend_window_changes();
    int ww, wh, due;
    backend_window_size(&ww, &wh);
    due = g_lost || backend_window_generation() != g_generation || ww != g_vk.sc_win_w || wh != g_vk.sc_win_h ||
          atomic_load_explicit((_Atomic int*)&g_settings.vsync, memory_order_relaxed) != g_vk.sc_vsync ||
          events != seen;
    if (vk_ui_changed()) due = 1; /* asked whatever the window says: it makes the layer's parts, as a frame does */
    if (due) seen = events;
    return due;
}
static const char* vkr_device_name(void) { return g_vk.props.deviceName; }
/* The last frame again, under the controls and the menu, while the game shows none: a game loading, stuck, or drawing
   nothing still has them. Not before a quarter second without a frame (a slow game's own come between), at 30 a second
   at most, only when the GPU thread holds no Vulkan work (then the next call tries again), and only when the layer or
   the window changed: a still layer over a still frame is on the window already */
static void vkr_refresh(void) {
    static u64 last;
    u64 now = plat_ns();
    if (!backend_window_shown() || now - atomic_load_explicit(&g_shown_ns, memory_order_relaxed) < 250000000ull ||
        now - last < 33000000ull)
        return;
    if (!vk_trylock()) return;
    /* nor while the GPU thread waits in a draw's setup with the lock let go (vk_upload_letting_go): a show advances
       the frame, and two would recycle the slot that setup holds */
    if (vk_upload_letting_go()) {
        vk_unlock();
        return;
    }
    last = now;
    if (refresh_due()) {
        vk_render_end();
        show(g_last, &g_last_hdr, g_last_w, g_last_h, g_last_transform, 0, 0, 0, 0);
    }
    vk_unlock();
}

/* a part of a surface (x, y, w x h), blitted to RGBA8 at dw x dh, scaled on the GPU, and read back: the pixels, good
   until the next readback, or NULL */
/* With no device memory for surf_read's image (a game that fills the GPU's: one on 2 GB got no
   screenshot after its first, and the driver puts no such image in system memory): an RGBA8 surface's part read as
   it is, its pixels taken nearest to the size asked on the CPU. NULL where it is turned, or of another format */
static const u8* surf_read_direct(Surf* s, u32 x, u32 y, u32 w, u32 h, u32 transform, u32 dw, u32 dh) {
    /* a hosted target, read as level 0 of its own image here: given one first (docs/dev/one-image.md) */
    if (s->host && !vk_rt_own(s)) return NULL;
    static u8* sized;
    static u64 sized_cap;
    if (transform || s->msaa != DS_MSAA_1X1 ||
        (s->f.vk != VK_FORMAT_R8G8B8A8_UNORM && s->f.vk != VK_FORMAT_R8G8B8A8_SRGB))
        return NULL;
    /* x, y, w and h are in the image's own pixels (a scaled target's, as presents keep them) */
    const u32 sx = x, sy = y, sw = w, sh = h;
    if (!sw || !sh || sx + sw > s->sw || sy + sh > s->sh) return NULL;
    VkBuffer buf;
    u8* p = vk_readback_buffer((u64)sw * sh * 4, &buf);
    if (!p) return NULL;
    vk_render_end();
    VkCommandBuffer cb = vk_cmd();
    vk_surf_use(cb, s, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), VK_PIPELINE_STAGE_2_COPY_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT);
    VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                           .imageOffset = {(i32)sx, (i32)sy, 0},
                           .imageExtent = {sw, sh, 1}};
    rec_CmdCopyImageToBuffer(cb, s->img, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), buf, 1, &c);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                           .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                           .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    rec_CmdPipelineBarrier2(cb, &di);
    vk_finish();
    vk_readback_ready();
    if (sw == dw && sh == dh) return p;
    const u64 need = (u64)dw * dh * 4;
    if (need > sized_cap) {
        u8* n = realloc(sized, need);
        if (!n) return NULL;
        sized = n;
        sized_cap = need;
    }
    for (u32 j = 0; j < dh; j++)
        for (u32 i = 0; i < dw; i++)
            memcpy(sized + ((u64)j * dw + i) * 4, p + ((u64)(j * sh / dh) * sw + i * sw / dw) * 4, 4);
    return sized;
}
static const u8* surf_read(Surf* s, u32 x, u32 y, u32 w, u32 h, u32 transform, u32 dw, u32 dh) {
    /* a hosted target, read as level 0 of its own image here: given one first (docs/dev/one-image.md) */
    if (s->host && !vk_rt_own(s)) return NULL;
    /* an image dropped for a guest write over it holds none of its bytes: its pixels now are memory's, and a copy of
       the image would show what is not the target's any more. The present resolves the frame through vk_rt_for_cpu,
       which loads such a target; this reads the one kept (g_last) */
    if (s->layout == VK_IMAGE_LAYOUT_UNDEFINED) return NULL;
    /* blit to an RGBA8 image, whatever the target's format, then read that back. sRGB to sRGB, so the bytes stay
       encoded as the display shows them */
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                            .imageType = VK_IMAGE_TYPE_2D,
                            .format = is_srgb(s->f.vk) ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM,
                            .extent = {dw, dh, 1},
                            .mipLevels = 1,
                            .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                            .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    DevMemWant aci = {.at = DM_DEVICE};
    VkImage tmp;
    DevMem tmem;
    if (!VK_OK(vk_devmem_image(&ii, &aci, &tmp, &tmem))) return surf_read_direct(s, x, y, w, h, transform, dw, dh);
    vk_mem_track(tmem, VK_OWN_IMAGE_OTHER);
    VkBuffer buf;
    u8* p = vk_readback_buffer((u64)dw * dh * 4, &buf);
    if (!p) {
        vk_mem_untrack(tmem);
        vk_devmem_image_destroy(tmp, tmem);
        return NULL;
    }
    vk_render_end(); /* the blit, the copy and their barriers can't be recorded inside a rendering pass */
    VkCommandBuffer cb = vk_cmd();
    vk_surf_use(cb, s, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), VK_PIPELINE_STAGE_2_BLIT_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT);
    vk_barrier(cb, tmp, VK_IMAGE_ASPECT_COLOR_BIT, VK_PIPELINE_STAGE_2_BLIT_BIT, 0, VK_IMAGE_LAYOUT_UNDEFINED,
               VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_LAYOUT(TRANSFER_DST_OPTIMAL));
    VkImageBlit blit = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                        .srcOffsets = {{(i32)x, (i32)y, 0}, {(i32)(x + w), (i32)(y + h), 1}},
                        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                        .dstOffsets = {{0, 0, 0}, {(i32)dw, (i32)dh, 1}}};
    if (transform & 4) {
        VkRect2D crop = {{(i32)x, (i32)y}, {w, h}}, destination = {{0, 0}, {dw, dh}};
        /* The raster copy covers the whole temporary image. Its LOAD still requires defined contents. */
        VkClearColorValue black = {{0, 0, 0, 1}};
        VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        rec_CmdClearColorImage(cb, tmp, VK_LAYOUT(TRANSFER_DST_OPTIMAL), &black, 1, &all);
        if (!vk_present_quad(s, tmp, ii.format, (VkExtent2D){dw, dh}, crop, destination, transform,
                             dw != h || dh != w)) {
            vk_defer_image(tmp, tmem, VK_NULL_HANDLE, VK_NULL_HANDLE);
            return NULL;
        }
    } else {
        flip_src(&blit, transform);
        rec_CmdBlitImage(cb, s->img, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), tmp, VK_LAYOUT(TRANSFER_DST_OPTIMAL), 1,
                        &blit, dw == w && dh == h ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    }
    vk_barrier(cb, tmp, VK_IMAGE_ASPECT_COLOR_BIT, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
               VK_LAYOUT(TRANSFER_DST_OPTIMAL), VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
               VK_LAYOUT(TRANSFER_SRC_OPTIMAL));
    VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {dw, dh, 1}};
    rec_CmdCopyImageToBuffer(cb, tmp, VK_LAYOUT(TRANSFER_SRC_OPTIMAL), buf, 1, &c);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                           .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                           .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    rec_CmdPipelineBarrier2(cb, &di);
    vk_finish();
    vk_readback_ready();
    vk_mem_untrack(tmem);
    vk_devmem_image_destroy(tmp, tmem);
    return p;
}
/* the frame's picture on the trace's timeline (tracy_frame_images' seconds): a readback of what was just
   presented, which stops the frame it lands in, so a default run pays none of it */
static void frame_image(void) {
    static u64 last;
    u32 secs = atomic_load_explicit(&snx_tracy_frame_images_live, memory_order_relaxed);
    const u8* px;
    u64 now;
    if (!secs || !g_last) return;
    now = plat_ns();
    if (last && now - last < (u64)secs * 1000000000ull) return;
    last = now;
    px = surf_read(g_last, g_last_x, g_last_y, g_last_w, g_last_h, g_last_transform, FRAME_IMAGE_W, FRAME_IMAGE_H);
    if (px) snx_tracy_frame_image(px, FRAME_IMAGE_W, FRAME_IMAGE_H);
}
/* a part of a surface, blitted to RGBA8 and read back: its hash, and a .ppm at path if given */
static u64 surf_save(Surf* s, u32 x, u32 y, u32 w, u32 h, u32 transform, const char* path) {
    u64 hash = 1469598103934665603ull;
    u32 dw = transform & 4 ? h : w, dh = transform & 4 ? w : h;
    const u8* px = surf_read(s, x, y, w, h, transform, dw, dh);
    if (!px) return hash;
    /* the pixels as the device wrote them, little-endian words: the hash is the same on every host */
    for (u64 i = 0; i < (u64)w * h; i++) hash = snx_fnv_step(hash, snx_ld_le32(px + i * 4));
    if (path) {
        char fn[1100];
        snprintf(fn, sizeof fn, "%s.ppm", path);
        FILE* f = fopen(fn, "wb");
        int ok = f != NULL;
        if (f) {
            ok = !snx_ppm_write(f, dw, dh, px, 4, (ptrdiff_t)dw * 4, SNX_PPM_RGBA);
            ok = fclose(f) == 0 && ok;
        }
        if (!ok) WARN_LIMIT(1, "vulkan: the screenshot %s couldn't be written\n", fn);
    }
    return hash;
}
/* the last presented frame as PPM (path.ppm), and a hash of its pixels */
static u64 vkr_screenshot(const char* path) {
    vk_lock();
    u64 hash = g_last ? surf_save(g_last, g_last_x, g_last_y, g_last_w, g_last_h, g_last_transform, path)
                      : 1469598103934665603ull;
    vk_unlock();
    return hash;
}

/* the last presented frame scaled to w x h, RGBA8 as the display shows it, into rgba: 0, or -1 with none shown */
static int vkr_thumbnail(u8* rgba, u32 w, u32 h) {
    const u8* px = NULL;
    vk_lock();
    /* a quarter turn shows the frame on its side: the thumbnail is of the picture as the player sees it */
    if (g_last) px = surf_read(g_last, g_last_x, g_last_y, g_last_w, g_last_h, g_last_transform, w, h);
    if (px) memcpy(rgba, px, (size_t)w * h * 4);
    vk_unlock();
    return px ? 0 : -1;
}

/* the stall watchdog: the releases queued and how far the submissions they wait for have got */
static void vk_report_stall(void) {
    static u64 last_gdone, last_cdone;
    static int have;
    u64 n, gate, cgate, gsub, gdone, csub, cdone;
    vk_release_queued(&n, &gate, &cgate);
    vk_submit_progress(&gsub, &gdone);
    vk_compute_progress(&csub, &cdone);
    WARN("vulkan: %llu releases queued (the oldest waits for graphics submission %llu and compute batch %llu), "
         "graphics submissions done %llu of %llu, compute batches %llu of %llu, %llu bytes of commands not recorded\n",
         (unsigned long long)n, (unsigned long long)gate, (unsigned long long)cgate, (unsigned long long)gdone,
         (unsigned long long)gsub, (unsigned long long)cdone, (unsigned long long)csub,
         (unsigned long long)vk_rec_behind());
    /* a wedge is a GPU whose done count stopped moving, not merely one that is behind: name its last draw then */
    if (have && ((gdone < gsub && gdone == last_gdone) || (cdone < csub && cdone == last_cdone)))
        vk_checkpoint_dump("stall");
    last_gdone = gdone;
    last_cdone = cdone;
    have = 1;
}
static void vkr_idle(void) {
    vk_lock();
    vk_buf_land_syncwait(); /* results recorded since the last release, which a finish alone leaves pending */
    vk_gfx_image_land();
    vk_compute_land();
    vk_finish();
    vk_release_drain();
    vk_unlock();
}
static void vkr_flush_targets(void) {
    u32 n;
    vk_lock();
    n = vk_rt_flush_all();
    vk_finish();
    vk_unlock();
    LOG("vulkan: %u render targets written back for a save state\n", n);
}
static int vkr_save_targets(struct StateIo* io) {
    int r;
    vk_lock();
    r = vk_zt_save(io);
    vk_unlock();
    return r;
}
static int vkr_load_targets(struct StateIo* io) {
    int r;
    vk_lock();
    r = vk_zt_load(io);
    vk_unlock();
    return r;
}
static void vkr_reset(void) {
    vk_lock();
    vk_render_end();
    vk_render_forget_state();
    vk_render_draws_forget();
    vk_zt_forget();
    /* the reset discards every surface at once: both host pools go, not one object at a time (texture.c's
       SNX_MEM_ALLOC_D names them) */
    SNX_MEM_DISCARD("texture objects");
    SNX_MEM_DISCARD("render targets");
    vk_surf_forget_all();
    vk_buf_forget_all();
    vk_query_forget_all();
    vk_stamp_reset();
    vk_release_stamp_reset();
    vk_upscale_forget();
    if (g_cpu_img) {
        vk_defer_image(g_cpu_img->img, g_cpu_img->mem, VK_NULL_HANDLE, g_cpu_img->att);
        free(g_cpu_img);
        g_cpu_img = NULL;
    }
    if (g_gvk_img) {
        vk_defer_image(g_gvk_img->img, g_gvk_img->mem, g_gvk_img->present, g_gvk_img->att);
        free(g_gvk_img);
        g_gvk_img = NULL;
    }
    g_last = NULL;
    g_vk.shader_generation++; /* the shaders found at guest addresses: the code there is the state's */
    vk_unlock();
}
/* renderer.h's save: before an exit the GPU resolve check's last report (draw_state_check=1), the shaders and pipelines the session made, which nothing wrote while the game ran
   (pipeline_file.h), then the driver's pipeline cache as at its quiet times */
static void vk_save(int at_exit) {
    if (at_exit == 1) vk_gmmu_log_exit();
    /* save(2), the app in the background: zstd's level 1, as the system gives it seconds before it may end it */
    if (at_exit) vk_pipeline_file_save(at_exit == 2 ? 1 : 0);
    if (at_exit) vk_cb_dynamic_save(); /* the constant buffers' moves, which the next start chooses from */
    if (at_exit) vk_bc7_choices_save(); /* the BC7 encoder's choices, which the next start skips the search with */
    vk_pipeline_save(at_exit);
}
const Renderer vk_renderer = {
    .name = "Vulkan",
    .start = vkr_start,
    .start_failure = vk_start_failure,
    .device_name = vkr_device_name,
    .mem_may_have_changed = vkr_mem_may_have_changed,
    .stream_run = vk_ww_stream,
    .mem_seen = vk_ww_seen,
    .ready = vk_frame_ready,
    .clear = vkr_clear,
    .draw_texture = vkr_draw_texture,
    .host_program = vkr_host_program,
    .discard = vkr_discard,
    .draw = vkr_draw,
    .record_end = vkr_record_end,
    .xfb_control = vkr_xfb_control,
    .method_barrier = vkr_method_barrier,
    .blit = vkr_blit,
    .blit_filter = vkr_blit_filter,
    .upscale = vkr_upscale,
    .shading_rate = vkr_shading_rate,
    .scale_request = vkr_scale_request,
    .vic_compose = vkr_vic_compose,
    .nvdec_write = vkr_nvdec_write,
    .nvdec_hw_device = vkr_nvdec_hw_device,
    .dma_copy = vkr_dma_copy,
    .snap_alloc = vk_snap_alloc,
    .snap_free = vk_snap_free,
    .blit_mem = vkr_blit_mem,
    .rt_flush = vkr_rt_flush,
    .rt_reload = vkr_rt_reload,
    .dispatch = vkr_dispatch,
    .cs_mem_need = vk_compute_mem_need,
    .mem_pending = vkr_mem_pending,
    .gpu_holds = vkr_gpu_holds,
    .gfx_mem_need = vkr_gfx_mem_need,
    .before_syncwait = vkr_before_syncwait,
    .stream_incr = vkr_stream_incr,
    .release_write = vk_release_write,
    .release_stamp = vk_release_stamp,
    .release_stamp_sync = vk_release_stamp_sync,
    .release_need = vk_release_need,
    .release_read = vk_release_read,
    .release_value = vk_release_value,
    .release_value_at_least = vk_release_value_at_least,
    .render_predicate = vk_render_predicate,
    .render_predicate_drop = vk_render_predicate_drop,
    .release_retire = vk_release_retire,
    .release_wait = vk_release_wait,
    .report_stall = vk_report_stall,
    .memory_text = vk_memory_text,
    .memory_blocks = vk_memory_blocks,
    .memory_release = vk_mem_release_ask,
    .idle = vkr_idle,
    .reset = vkr_reset,
    .flush_targets = vkr_flush_targets,
    .save_targets = vkr_save_targets,
    .load_targets = vkr_load_targets,
    .samples_reset = vkr_samples_reset,
    .samples_enable = vkr_samples_enable,
    .samples_report = vkr_samples_report,
    .stream_end = vk_release_submit,
    .present_buffer = vkr_present_buffer,
    .present_image = vkr_present_image,
    .present_hdr = vkr_present_hdr,
    .hdr_display = vkr_hdr_display,
    .display_wait = vk_display_wait,
    .screenshot = vkr_screenshot,
    .capture = vk_renderdoc_capture,
    .thumbnail = vkr_thumbnail,
    .refresh = vkr_refresh,
    .save = vk_save,
    .saving = vk_pipeline_file_saving,
    .saving_stop = vk_pipeline_file_save_stop,
    .release_window = vk_window_release,
    .prepare = vk_pipeline_prepare,
    .step_effect = vk_present_quad_effects_step,
};
const Renderer* g_renderer = &vk_renderer;
