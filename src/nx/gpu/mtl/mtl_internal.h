/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Internal state shared by the native Metal renderer (src/nx/gpu/mtl/). */
#ifndef SNX_MTL_INTERNAL_H
#define SNX_MTL_INTERNAL_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdatomic.h>
#include "nx/gpu/renderer.h"
#include "nx/gpu/shader/shader.h"

#define MTL_FRAMES_IN_FLIGHT 3
#define MTL_STAGING_CHUNK    (48u * 1024u * 1024u)
#define MTL_MAX_TEX_SLOTS    32


typedef struct MtlStagingSlot {
    id<MTLBuffer> buf;
    size_t size;
    size_t used;
    u8* ptr;
} MtlStagingSlot;

typedef struct MtlReleaseEntry {
    u64 event_val;
    u64 gva;
    u32 len;
    u32 syncpt_id;
    u8 data[16];
    int is_syncpt;
    u32* slots; /* a samples-passed report: the visibility slots whose sum is data's first len bytes (8 at most) */
    u32 slot_count;
    struct MtlReleaseEntry* next;
} MtlReleaseEntry;

/* what the conversion to Metal text gives beside the text. mtl_shader_file.m keeps both */
typedef struct MtlBinds {
    /* Reflected MSL binding indices for SNX_VKB_* slots (UINT32_MAX = unused) */
    u32 cb_bind[18];
    u32 ssbo_bind[16];
    u32 tex_bind[MTL_MAX_TEX_SLOTS];
    u32 smp_bind[MTL_MAX_TEX_SLOTS];
    u32 img_bind[8];
    u32 in_loc_mask, out_loc_mask; /* the user varying locations the compiled program reads, and writes */
    u32 rs_bind;
    u32 smap_bind;
    u32 pc_bind;
    /* Compact active binding lists built once at compile time */
    u8 cb_slots[18];
    u8 ncb_active;
    u8 ssbo_slots[16];
    u8 nssbo_active;
    u8 tex_slots[MTL_MAX_TEX_SLOTS];
    u8 ntex_active;
} MtlBinds;
typedef struct MtlShader {
    u64 key;
    int stage;
    int failed;
    ShaderInfo si;
    id<MTLLibrary> lib;
    id<MTLFunction> fn;
    MtlBinds binds;
    struct MtlShader* next;
} MtlShader;

typedef struct MtlTex {
    u64 gva;
    u32 w, h;
    u32 orig_w, orig_h;
    u32 nvn_fmt;
    u32 is_depth;
    MTLPixelFormat mtl_fmt;
    id<MTLTexture> tex;
    id<MTLTexture> stencil_view;
    id<MTLTexture> stencil_f32_tex;
    int stencil_dirty;
    u64 last_used_frame;
    int discarded;
    int has_draws;
    /* a texture made from guest memory: what it was made of, and since when the bytes have not changed */
    int uploaded;
    u32 up_type, up_depth, up_levels, up_view;
    u32 up_written; /* vk_ww_now, before the bytes were read */
    u32 up_epoch;   /* the epoch of the last check */
    u64 up_gen;     /* gpu_mem_generation, before the bytes were read */
    u64 up_size;
    const u8* up_host; /* NULL where the range has no contiguous host address */
    /* a render target whose rows are padded to whole GOBs is wider than the texture that a shader samples: the part that
       the texture's descriptor names, copied (mtl_tex_crop) */
    struct MtlTex* crop;
    u32 version, crop_version; /* counts what wrote the target. In a crop: the target's when it was copied */
    struct MtlTex* next;
} MtlTex;

/* what the GPU thread did in a frame that a draw had to wait for, for the line that a late frame logs (mtl_present.m) */
enum { MTL_SLOW_TRANSLATE, MTL_SLOW_CROSS, MTL_SLOW_TEXT, MTL_SLOW_COMPILE, MTL_SLOW_PIPELINE, MTL_SLOW_TEXTURE, MTL_SLOW_WAIT, MTL_SLOW_KINDS };
void mtl_slow(int kind, u64 since_ns);
extern _Thread_local int mtl_mem_releasing; /* a write of the GPU's own release: mtl_mem_before_write */
/* mtl_ui.m: the controls, the stats and the menu over the picture */
void mtl_ui_frame(u64 now);
void mtl_ui_draw(id<MTLRenderCommandEncoder> enc, MTLPixelFormat target, int sw, int sh);
void mtl_ui_shutdown(void);

typedef struct MtlState {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLSharedEvent> event;
    MTLSharedEventListener* event_listener;
    dispatch_queue_t event_queue;

    /* presentation (mtl_present.m) */
    void* metal_view;
    CAMetalLayer* layer;
    id<MTLRenderPipelineState> present_pso;
    id<MTLSamplerState> present_sampler;
    id<MTLTexture> present_tex;
    id<MTLTexture> last_display_tex;
    u32 present_tex_w, present_tex_h;
    MTLPixelFormat present_tex_fmt;
    u32 last_drawable_w, last_drawable_h;
    u32 last_pres_vp_w, last_pres_vp_h;
    _Atomic u64 last_present_ns;
    _Atomic u64 last_refresh_ns;
    _Atomic u64 frames_presented;
    _Atomic u64 frames_completed;
    _Atomic u64 gpu_busy_ns;

    /* frame pacing / ring */
    dispatch_semaphore_t inflight_sem;
    u64 last_present_rt_gva;
    u32 frame_idx;
    MtlStagingSlot staging[MTL_FRAMES_IN_FLIGHT];
    _Atomic u64 total_upload_bytes;
    _Atomic u64 nocopy_wraps;

    /* command buffer & timeline sync */
    pthread_mutex_t lock;
    id<MTLCommandBuffer> active_cb;
    _Atomic u64 next_event_val;
    _Atomic u64 done_event_val;
    pthread_mutex_t rel_lock; /* the list below: the end of a command buffer does not wait for a draw */
    MtlReleaseEntry* rel_head;
    MtlReleaseEntry* rel_tail;
    _Atomic u32 syncpt_queued[64];
    _Atomic u32 syncpt_done[64];

    /* active render pass (mtl_render.m) */
    id<MTLRenderCommandEncoder> active_rp;
    u64 rp_color_gva[DS_TARGETS_MAX];
    u32 rp_color_count;
    u64 rp_depth_gva;
    u32 rp_w, rp_h;
    u32 rp_orig_w, rp_orig_h;
    u32 rp_discard_mask;

    /* phase 2 counters */
    _Atomic u64 stat_draws;
    _Atomic u64 stat_clears;
    _Atomic u64 stat_dispatches;
    _Atomic u64 stat_passes;
    _Atomic u64 stat_shaders_ok;
    _Atomic u64 stat_shaders_fail;
    _Atomic u64 stat_pso_ok;
    _Atomic u64 stat_pso_fail;

    char device_name[256];
    char start_failure[256];
    int headless;
} MtlState;
extern MtlState g_mtl;

/* mtl_memory.m */
int mtl_mem_init(void);
void mtl_mem_shutdown(void);
void mtl_mem_begin_frame(u32 slot);
id<MTLBuffer> mtl_mem_stage(u32 slot, const void* src, size_t len, size_t align, size_t* out_offset);
id<MTLBuffer> mtl_mem_snapshot(u32 slot, u64 gva, size_t len, size_t align, size_t* out_offset);
id<MTLBuffer> mtl_mem_stage_guest(u32 slot, u64 gva, size_t len, size_t align, size_t* out_offset);
id<MTLBuffer> mtl_mem_gpu_buf(u64 gva, size_t len, int create, size_t* out_offset);
u32 mtl_mem_stage_gen(void);
id<MTLBuffer> mtl_mem_guest_buf(u64 gva, size_t len, int write, size_t* out_offset);
id<MTLBuffer> mtl_mem_wrap_nocopy(void* host_ptr, size_t len, size_t* out_offset);
void mtl_mem_text(char* out, size_t size);
u64 mtl_mem_blocks(void);

/* mtl_present.m */
int mtl_present_init(void);
void mtl_present_shutdown(void);
int mtl_present_release_window(void);
void mtl_present_buffer(u64 cpu_addr, u32 w, u32 h, u32 pitch, u32 layout, u32 bhl, u32 fmt,
                        const i32 crop[4], u32 transform, u64 released_ns, u64 period_ns, u32 shown_syncpt);
void mtl_present_refresh(void);
int mtl_present_display_wait(u64 deadline_ns, u64* refresh_ns);
int mtl_present_blit_tex(id<MTLCommandBuffer> cb, id<MTLTexture> src, id<MTLTexture> dst,
                         int dx, int dy, int dw, int dh, double sx, double sy, double sdx, double sdy);

/* mtl_shader.m */
int mtl_shader_init(void);
void mtl_shader_shutdown(void);
/* mtl_shader_file.m: the text of earlier runs. find gives the library, and the bindings with it */
void mtl_text_open(void);
void mtl_text_close(void);
id<MTLLibrary> mtl_text_compile(NSString* src, int stage, NSError** err);
u64 mtl_text_key(const u32* spv, size_t words, int stage);
id<MTLLibrary> mtl_text_find(u64 key, int stage, MtlBinds* binds);
void mtl_text_keep(u64 key, int stage, const MtlBinds* binds, NSString* src);
void mtl_prepare(RendererPrepare* p);
MtlShader* mtl_shader_get_graphics(u64 code_gva, int stage, u32 max_bytes);
/* A fragment program's variant for integer render targets and integer textures (bit n of each mask: color target n,
   texture slot n), as the translator's key words give them. All zero is the plain program. */
typedef struct MtlFsVar {
    u32 rt_int, rt_sint;
    u64 tex_int, tex_sint;
    u32 in_unfed, pad; /* generic inputs that the vertex program does not write: they read 0, 0, 0, 1 */
} MtlFsVar;
MtlShader* mtl_shader_get_fs_variant(u64 code_gva, const DsState* ds, const MtlFsVar* fv);
/* 0 for a float or normalized format, 1 for an unsigned and 2 for a signed integer one */
int mtl_pixel_format_int_class(MTLPixelFormat f);
MtlShader* mtl_shader_get_graphics_ds(u64 code_gva, int stage, u32 max_bytes, const DsState* ds);
MtlShader* mtl_shader_get_compute(u64 code_gva, u32 max_bytes);
MtlShader* mtl_shader_get_compute_ds(u64 code_gva, u32 max_bytes, const DispatchState* d);
u32 mtl_shader_host_program(int stage, const u32* spirv, size_t words, const ShaderInfo* si);
MtlShader* mtl_shader_get_host(u32 id);

/* mtl_texture.m */
int mtl_tex_init(void);
void mtl_tex_shutdown(void);
MTLPixelFormat mtl_rt_pixel_format(u32 nvn_fmt, int* out_is_depth);
MtlTex* mtl_tex_get_rt(const DsSurf* s);
void mtl_samples_reset(u32 owner);
void mtl_samples_enable(u32 owner, int on);
u32* mtl_samples_take(u32 owner, u32* count);
u64 mtl_samples_sum(const u32* slots, u32 count);
MtlTex* mtl_tex_find_by_gva(u64 gva, u32 w, u32 h);
void mtl_tex_invalidate(u64 gva);
id<MTLTexture> mtl_tex_image(u64 tex_pool, u32 tex_max, u32 handle);
MtlTex* mtl_tex_for_cpu(u64 cpu_addr, u32 w, u32 h);
id<MTLTexture> mtl_tex_for_handle(u64 tex_pool, u32 tex_max, u32 handle);
id<MTLTexture> mtl_tex_for_handle_ex(u64 tex_pool, u32 tex_max, u32 handle, int* out_scaled);
id<MTLTexture> mtl_tex_texels(u64 tex_pool, u32 tex_max, u32 handle, int int_typed);
id<MTLTexture> mtl_tex_fallback(void);
id<MTLTexture> mtl_tex_fallback_3d(void);
id<MTLTexture> mtl_tex_fallback_cube(void);
id<MTLSamplerState> mtl_tex_default_sampler(void);
/* BCn for a GPU that does not sample it (mtl_texconv.m). A level's blocks are rows with no padding at the byte at of the
   input buffer. mtl_tc_upload takes 0 when it could not */
typedef struct MtlTcLevel {
    size_t at;
    u32 w, h, slice, level, z;
} MtlTcLevel;
MTLPixelFormat mtl_tc_format(u32 fmt7, u32 ctype, u32 srgb, u32* block_bytes);
int mtl_tc_upload(id<MTLTexture> tex, u32 fmt7, u32 ctype, id<MTLBuffer> in, const MtlTcLevel* lv, u32 n);
id<MTLSamplerState> mtl_sampler_for_tsc(u64 pool, u32 max, u32 idx, int shadow);
void mtl_tex_sync_stencil(MtlTex* mt);
void mtl_tex_crop(u64 tex_pool, u32 tex_max, u32 handle);

/* mtl_render.m */
int mtl_render_init(void);
void mtl_render_shutdown(void);
void mtl_render_end(void);
void mtl_render_texture_barrier(void);
void mtl_render_clear(const DsState* ds, const DrawClear* c, const DrawOwner* o);
void mtl_render_draw(const DsState* ds, const DrawCall* dc, DrawOwner* o);
void mtl_render_draw_texture(const DsState* ds, const DrawTexture* t);
void mtl_render_discard(const DsState* ds, u32 targets);

/* mtl_compute.m */
int mtl_compute_init(void);
void mtl_compute_shutdown(void);
void mtl_compute_dispatch(const DispatchState* d);

/* mtl_renderer.m sync helpers */
id<MTLCommandBuffer> mtl_cmd_get(void);
void mtl_cmd_commit(void);
void mtl_cmd_wait_idle(void);
void mtl_release_drain_done(u64 completed_val);

#endif
