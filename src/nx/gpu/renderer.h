/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The renderer interface: what the GPU front end (gpu.c, engines.c, maxwell3d.c) and the window backends ask of the
   Vulkan renderer (gpu/vk/renderer.c). It works with a window or offscreen without a swapchain. */
#ifndef SNX_RENDERER_H
#define SNX_RENDERER_H
#include "common/cpu/aarch64/cpu.h"
#include "nx/gpu/gpu.h"
#include "nx/gpu/hdr_output.h"

/* present_buffer's fmt for the frames of an HDR window (Android's pixel formats, as vi's are): 10 bits a channel with
   2 of alpha, and four half floats. Shown from the render target over the buffer alone, never from its bytes */
#define RENDERER_FORMAT_RGBA_FP16    0x16
#define RENDERER_FORMAT_RGBA_1010102 0x2B

/* What the renderer makes before the game draws, for the screen main.c shows while it does: the shader programs the
   game ships in its RomFS and executables, found and translated, and the pipelines of earlier runs. done once the
   pass over them ended (finished, stopped, or not run) and those pipelines are made */
typedef struct RendererPrepare {
    u32 files, files_seen;       /* the RomFS's files and the executables' segments, and those the pass looked at */
    u32 programs, programs_done; /* the programs found in them (once all were looked at, when they are counted first:
                                    prepare_shaders 2), and those handed on to be translated (the ones translated
                                    before and those left out included) */
    u32 shipped;                 /* the programs it translated, this run */
    u32 shaders;                 /* shaders of earlier runs, theirs included */
    u32 pipes, pipes_made;       /* pipelines of earlier runs, and those made */
    int scanning;                /* the pass runs */
    int loaded;                  /* the shader files of earlier runs are read */
    int done;
#define RENDERER_FILE_SIZE 96      /* a name's bytes, as the pass keeps them (shipped_pass.c's Source) */
    char file[RENDERER_FILE_SIZE]; /* the file or segment the pass looks in now, "" once it has looked in every one */
#define RENDERER_NOTES     48
#define RENDERER_NOTE_SIZE 256                     /* a line's bytes: as wide as a wide window's row, which cuts it */
    char note[RENDERER_NOTES][RENDERER_NOTE_SIZE]; /* the pass's latest lines, oldest first (the log has every one) */
    int notes;
} RendererPrepare;

typedef struct Renderer {
    const char* name;
    int (*start)(void); /* 0 when it can't run here */
    /* after a start that returned 0: why, with the values that decided it (a device's Vulkan version), or "" */
    const char* (*start_failure)(void);
    /* the device it draws on, as its driver names it: "" before a start that found one; NULL in a renderer without */
    const char* (*device_name)(void);
    /* guest memory may have changed since the renderer's caches last checked it: a submission came (on the
       submitting thread), or a stream goes on after a wait (gpu_park, on the GPU thread) that the CPU may have ended
       after writing data. Caches read guest memory again. Any thread */
    void (*mem_may_have_changed)(void);
    /* a stream goes on after a wait of its own that the GPU's work released, or the CPU through gpu_cpu_signal, which
       started an epoch of its own (nvn_replay.c): the caches' checks take in what mem_may_have_changed has started so
       far, which holds the CPU's writes from before every submission and signal, without starting more. Without it,
       mem_may_have_changed. On the GPU thread */
    void (*mem_seen)(void);
    /* the GPU thread starts running a job (1) or stops (0): the caches' checks while it runs need the CPU's writes from
       before the submissions and wait ends so far (mem_may_have_changed), and from before those its own waits end,
       but not those a later submission makes meanwhile */
    void (*stream_run)(int on);
    /* the GPU thread is about to run a call or a job, with no lock held: what its next command waits for anyway (the
       GPU's work on the frame slot it records in next) is waited for here, not with the renderer's lock held.
       Optional */
    void (*ready)(void);
    /* the 3D engine (maxwell3d.c) */
    /* A draw, a clear and a texture draw (DRAW_TEXTURE: a texture's rectangle onto color target 0, NULL: not drawn)
       of the state ds (gpu/draw_state.h): everything they read but their own arguments, the resource bindings
       included. The front end brings it up to date before each call (a GPU channel's mx_draw_state_sync, the NVN
       replay's own fill) and gives each group whose bytes changed a new generation (DsState.gen, the renderer keeps
       what it made from a group while its generation holds); the renderer only reads it. ds->owner names the
       front end's queue: the renderer keys what it keeps between draws, and the samples-passed counter, by it.
       Constant buffers are guest memory (DsBindings.cb_addr) or blocks of ds->inl (cb_inline, NVN's driver banks:
       storage buffer addresses in bank 0, texture and image handles in bank 2 with tex_bank 2, the application's
       uniform buffer r at slot 3 + r). Texture handles name the TIC and TSC entries of the pools in guest memory.
       A draw's inline indices come with it (DrawCall.inline_indices). The owner o is shared with the front end: it
       sets o->pred (the render predicate) and the capture buffers to start over (o->xfb_reload), and the renderer
       clears what it took of those and keeps which buffers' capture began (o->xfb_started). Called on the GPU
       thread */
    void (*clear)(const DsState* ds, const DrawClear* c, const DrawOwner* o);
    void (*draw)(const DsState* ds, const DrawCall* dc, DrawOwner* o);
    /* NVN capture control: Begin 0, End 1, Pause 2, Resume 3. Save/import the GPU byte counters without a host read. */
    int (*xfb_control)(u32 owner, u64 control, u32 what, u32 stride, DrawOwner* o);
    void (*draw_texture)(const DsState* ds, const DrawTexture* t);
    /* the end of a record of one of the calls above (clear, draw, xfb_control, draw_texture, discard): more when the
       same thread runs another such record next, so what the renderer took for this one can stay for it. NULL: none */
    void (*record_end)(int more);
    /* A program given as SPIR-V (the GL layer's, compiled from GLSL), which a draw names in DsPrograms.code[] as
       DS_HOST_PROGRAM | id: a vertex (ST_VS) or fragment (ST_FS) module whose resources take shader.h's bindings
       (SNX_VKB_) in its stage's descriptor set, as si describes them (the constant buffers and texture slots it reads,
       its attributes and outputs, its header's output map). The id, the same for the same module; 0 when the renderer
       can't make it (said in the log). NULL in a renderer without them. On the GPU thread */
    u32 (*host_program)(int stage, const u32* spirv, size_t words, const ShaderInfo* si);
    /* the contents of the targets ds names in targets (bit i color slot i, bit 8 depth and stencil) no longer matter
       (NVN's DiscardColor and DiscardDepthStencil): the renderer may leave them undefined, at the latest when they are
       next loaded. NULL: they are kept */
    void (*discard)(const DsState* ds, u32 targets);
    /* Maxwell ordering methods: 0 texture barrier, 1 tiled barrier, 2 data-cache invalidate,
       3 descriptor-cache invalidate, 4 wait for idle, 5 shader instruction invalidate.
       6 explicit execution and memory order, 7 shader-data visibility when pending shader writes exist. */
    void (*method_barrier)(int kind);
    /* the 2D engine: 1 when the renderer did the blit on the GPU, 0 to do it in guest memory */
    int (*blit)(const Surf2D* s, const Surf2D* d, int dx, int dy, int dw, int dh, double sx, double sy, double sdx,
                double sdy);
    /* An upscale (a Switch 2 game's DLSS evaluation, or a hook module's, GpuUpscale): 1 when the renderer wrote the
       output, 0 for the caller's own fallback (the front end's filtered copy, for a DLSS evaluation and a module's
       recorded upscale alike). NULL in a renderer without one */
    int (*upscale)(const GpuUpscale* u);
    /* An Ounce's shading rate image (GpuShadingRate) for the draws after it: the id they give in DrawCall.shading_rate,
       0 when they shade each pixel (a renderer or device without it, an image it can't take). A later call can give
       the image other texels, and the draws of an earlier id then shade each pixel. NULL in a renderer without it */
    u32 (*shading_rate)(const GpuShadingRate* r);
    /* A resolution multiplier asked for (a hook module's, from the internal resolution target): every render target
       made after it is the game's size times scale. It is taken until the renderer makes its first render target.
       The multiplier in effect after the call, scale when taken. NULL in a renderer without one */
    float (*scale_request)(float scale);
    /* NVN copies choose their filter explicitly; source steps can be negative to mirror an axis. */
    int (*blit_filter)(const Surf2D* s, const Surf2D* d, int dx, int dy, int dw, int dh, double sx, double sy,
                       double sdx, double sdy, int linear);
    /* the VIC composition (gpu/video/vic.c), on the GPU, its picture kept there (docs/layers/gpu/ownership.md): 0 when
       the job exceeds the device (it is skipped) */
    int (*vic_compose)(const VicJob* j);
    /* an NVDEC picture laid out in its surfaces on the GPU, kept there as VIC's picture is: 0 when it couldn't be */
    int (*nvdec_write)(const NvdecPic* p);
    /* a new reference to an FFmpeg device (an AVBufferRef of an AVHWDeviceContext) that decodes codec (NVDEC_HW_*)
       with Vulkan Video on this renderer's GPU, for NVDEC's H.264 decoder and the native video service's AV1 one, whose
       pictures then reach nvdec_write as GPU images: NULL when the GPU has no decode queue for that codec or the
       vulkan_video setting is off */
    void* (*nvdec_hw_device)(u32 codec);
    /* a launch of the DMA copy engine on the GPU, its destination kept there: 0 when it couldn't be. It takes over
       o->snap_id's memory, used or not */
    int (*dma_copy)(const GpuDmaOp* o);
    /* memory for the DMA engine's copies of linear sources at submission (maxwell/dma.c), which the GPU reads in place,
       from any thread: len bytes, *id naming them; NULL when there is none (the caller allocates its own then).
       snap_free lets go of a copy no launch used */
    u8* (*snap_alloc)(u64 len, u64* id);
    void (*snap_free)(u64 id);
    /* a 2D blit the GPU's own blit can't do (its source isn't a render target) done on the GPU from memory, its
       destination kept there: 0 when it couldn't be */
    int (*blit_mem)(const GpuBlit* b);
    void (*rt_flush)(u64 gva);  /* a render target at gva is about to be read from guest memory: write it back */
    void (*rt_reload)(u64 gva); /* guest memory under a render target changed: load it again */
    /* A compute dispatch of the state d (gpu/draw_state.h), which the front end fills for the call (the compute
       engine's launch description, the NVN replay's own fill) and the renderer only reads: the program, the grid,
       block and shared memory, the constant buffers (guest memory or d's inline blocks: NVN's driver banks, the
       dispatch size at 0x200 of bank 0, the uniform buffer table from 0x210, storage buffers from 0x310 and texture
       handles in bank 2 with tex_bank 2), and the texture and sampler pools in guest memory. Storage buffers are read
       through constant buffer 0 as a draw's are. Called on the GPU thread */
    void (*dispatch)(const DispatchState* d);
    /* gmem_read and gmem_ptr land pending compute or graphics storage writes before reading memory */
    void (*cs_mem_need)(u64 a, u64 n);
    /* 0 when no pending result or queued release covers [a, a + n): a read needs none of the mem_need hooks */
    int (*mem_pending)(u64 a, u64 n);
    /* 1 when results of the GPU over the GPU range [a, a + n) are not in guest memory yet: pending results, queued
       releases, render targets not written back, which a change of the range's mapping lands there first. Any thread.
       Optional */
    int (*gpu_holds)(u64 a, u64 n);
    void (*gfx_mem_need)(u64 a, u64 n);
    void (*before_syncwait)(void); /* the stream is about to wait on a syncpoint: flush everything in flight */
    void (*stream_incr)(u32 id);   /* a syncpoint increment in the stream, after everything before it is done */
    /* a semaphore or report the game can poll: len bytes written at gva once everything before it is done (it may
       happen later, in order with the other releases). data is guest bytes, its numbers little-endian already: the
       front end converted them. NULL: written now, after landing everything */
    void (*release_write)(u64 gva, const void* data, u32 len);
    /* a 16-byte timestamp report, as release_write, with the time the host GPU reached it at offset 8 in place of the
       ticks there (top: the time the work reached the top of the pipe). NULL: release_write */
    void (*release_stamp)(u64 gva, const void* data, int top);
    /* a timestamp report at guest address cpu gets the GPU's time before a counter read (gpu_release_stamp_sync) */
    int (*release_stamp_sync)(u64 cpu, int may_wait);
    /* the stream reads or writes [a, a + n): a release still waiting to write there happens first */
    void (*release_need)(u64 a, u64 n);
    /* the stream reads [a, a + n) as it stands after every release before it: 1 when it read guest memory with the
       payloads of the releases queued over it, without waiting for them; 0 when no queued release is there (the caller
       reads as usual, nothing to wait for from them); -1 when one is there that can't be read past now (a samples-passed
       count not known yet, another pending result there, the same memory through another GPU address), and the caller
       waits for it (release_need). dst gets guest bytes, as from gmem_read */
    int (*release_read)(u64 a, void* dst, u64 n);
    u32 (*release_value)(u32 id); /* completed and queued increments, read consistently */
    /* release_value read with no lock: never less than it, more while an increment moves from queued to completed.
       For a check that only says when the value is short (gpu.c's job_end, after each submission), which waited for the
       release thread's lock in one game's busy scene. Optional */
    u32 (*release_value_at_least)(u32 id);
    /* the render enable (3D 0x556 IF_EQUAL when equal is set, else IF_NOT_EQUAL) compares the count at a with the one
       at a + 16, one side a samples-passed count not known yet, the other zero or a count of the same counter not
       known yet either: NVN's occlusion test. Values that results the GPU hasn't landed hold (a compute program's)
       are compared on the GPU as well. -1 when neither is so here (the caller reads both and compares, waiting for
       what is pending); 0 or 1, the comparison's result when it is known without the GPU; 2 when the GPU makes it,
       *pred the predicate the draws and clears under it run on (the channel's render_pred), held until
       render_predicate_drop */
    int (*render_predicate)(u64 a, int equal, u32* pred);
    void (*render_predicate_drop)(u32 pred);
    /* the 3D engine's samples-passed counter (occlusion queries), one per draw owner (DsState.owner: a channel's
       id, another front end's queue): it counts that owner's draws from its reset, while SampleCounterEnable is on. A
       report writes the count at gva as a release, len 4 (the count's low word) or 16 (the count, then ticks).
       samples_report 0: no count to give (no reset yet), and the caller writes a value of its own. A render enable on a
       report's count is render_predicate's, whichever owner made the report */
    void (*samples_reset)(u32 owner);
    void (*samples_enable)(u32 owner, int on);
    int (*samples_report)(u32 owner, u64 gva, u32 len, u64 ticks);
    /* a GPFIFO submission ran to its end or waits (gpu_park): what the guest may look at now goes to the GPU */
    void (*stream_end)(void);
    void (*release_retire)(u32 id); /* finish this syncpoint's queued releases before its id is reused */
    /* a syncpoint wait's (nvdrv.c syncpt_wait): the queued increments of syncpoint id up to the one that brings it to
       thresh, with the releases before them, performed on the waiting thread once their GPU work is done, which it
       waits for only with block. 1 when it performed them */
    int (*release_wait)(u32 id, u32 thresh, int block);
    void (*report_stall)(void); /* the stall watchdog: what the renderer holds back. Any thread, unlocked */
    /* what the renderer's memory holds, as text for the line of a low memory warning. Any thread, also one that never
       calls Vulkan, unlocked */
    void (*memory_text)(char* out, size_t size);
    /* the bytes of the renderer's memory blocks in all heaps, 0 before they exist. Any thread, unlocked */
    u64 (*memory_blocks)(void);
    /* the system says its memory runs short (why, its words): what the renderer can make again goes at its next frame,
       and its blocks emptied go back. Any thread, unlocked */
    void (*memory_release)(const char* why);
    /* a game pause (gpu_hold): everything recorded is submitted and done on the GPU, its results landed and every queued
       release performed, so nothing of the renderer's writes guest memory until the next job. The GPU thread, between
       jobs. NULL when the renderer has nothing in flight */
    void (*idle)(void);
    /* a save state's load, the GPU held and guest memory about to be replaced: every surface, buffer and counter kept
       of guest memory goes, so each later use reads the state's memory. NULL when the renderer keeps nothing */
    void (*reset)(void);
    /* a save state's save, the GPU held: every render target's pixels written back to guest memory where they can be,
       so the state holds them. NULL when the renderer keeps none */
    void (*flush_targets)(void);
    /* a save state's render targets whose pixels guest memory doesn't hold (the depth targets), read back into io (0,
       or -1), and after the load's reset those of a state, for the targets the loaded game makes. NULL when the
       renderer keeps none */
    int (*save_targets)(struct StateIo* io);
    int (*load_targets)(struct StateIo* io);
    /* presenting a guest framebuffer */
    /* crop: the part shown (left, top, right, bottom), all 0 for the whole buffer */
    /* transform: Android buffer flags, bit 0 horizontal flip and bit 1 vertical flip */
    /* released_ns: when the game was given the buffer to draw the frame in (plat_ns), 0 unknown: the log's display
       times count from there. period_ns: the game's own pace, a frame every period (its swap interval), 0 for none
       (fps_limit not game, or a swap interval of 0): a renderer that can holds each frame until its refresh.
       shown_syncpt: a syncpoint the renderer increments once the frame is on the display, or once it knows the frame
       won't be (not shown, or no display clock to say), the frames in the order they were given (0: none) */
    void (*present_buffer)(u64 cpu_addr, u32 w, u32 h, u32 pitch, u32 layout, u32 bhl, u32 fmt, const i32 crop[4],
                           u32 transform, u64 released_ns, u64 period_ns, u32 shown_syncpt);
    /* presenting an image of the renderer's own device, which the game drew with the host's Vulkan (gpu/gvk/gvk.c):
       image is its VkImage, of VkFormat fmt and w x h, in VK_IMAGE_LAYOUT_GENERAL (it is no swapchain's), its 2D
       level 0 layer 0 shown. The work that drew it is on the graphics queue before the call, and the copy of it waits
       for that work. The image can be drawn again once a submission on that queue after the call finishes */
    void (*present_image)(u64 image, u32 fmt, u32 w, u32 h, const i32 crop[4]);
    /* What the next present_buffer's frame holds, and its window's HDR metadata (gpu/hdr_output.h): on the presenting
       thread, before that present. A present without it is an SDR frame's. NULL: every frame is shown as SDR */
    void (*present_hdr)(const SnxHdrFrame* frame);
    /* Whether the display shows a game's HDR frames as HDR: 1 with the peak and the paper white the game is to be
       told, in nits, 0 with neither. Any thread, unlocked. NULL: never */
    int (*hdr_display)(u32* peak, u32* paper_white);
    /* the display's clock, before the game is given a buffer for its next frame at its own pace: waits until the
       game's frames presented have been displayed (all but one where the display doesn't hold them until their
       refresh, and one more when deadline_ns has passed already), or until deadline_ns (plat_ns), and sets
       *refresh_ns to the display's refresh period (0 not known). 1 when they have; 0 at the deadline; -1 when the
       renderer can't tell or isn't to (frame_pacing 0, no display clock, a present mode that doesn't show every
       frame, nothing presented yet). Any thread; NULL for none */
    int (*display_wait)(u64 deadline_ns, u64* refresh_ns);
    u64 (*screenshot)(const char* path); /* the hash of the frame it saved */
    /* RenderDoc's capture of a frame: whether one can be taken (RenderDoc is in the process), and with ask a frame
       captured, the capture key's or the menu's: the one after the next present, so the notice that the game stops
       while it is written shows meanwhile. What it does, or that it can't, said in the log. Any thread */
    int (*capture)(int ask);
    /* the last presented frame scaled to w x h RGBA8 (a save state's thumbnail): 0, or -1 when there is none */
    int (*thumbnail)(u8* rgba, u32 w, u32 h);
    /* the window again, its last frame (or black) under the on-screen controls and the game's menu, for when the game
       has shown nothing for a while: the frontend's loop calls it while either shows. NULL when there is no window */
    void (*refresh)(void);
    /* writes what should outlive the process (the pipeline cache): asked every 5 s from the frontend loop, where it may
       wait for a quiet moment, and before an exit (at_exit), which writes it now. Any thread, while the others still
       run. NULL when the renderer keeps nothing */
    void (*save)(int at_exit);
    /* how far save(1) has gone, from another thread while it runs, for the screen the game closes on: the bytes of the
       shaders and pipelines this session made that it packs, those packed so far, and those it wrote once it is done;
       0 of 0 before it starts. saving_stop ends it at its next step (what it packed by then written, the rest not, the
       log says both). NULL when the renderer packs nothing as the game closes */
    void (*saving)(u64* total, u64* packed, u64* kept);
    void (*saving_stop)(void);
    /* the window given up for a fatal error's screen (log.c's fatal, backend/sdl3.c): the swapchain and the surface go,
       as nothing else can draw in a window something presents to. Called on the failing thread, which never returns to
       its callers, so it keeps no lock. 0 when another thread held the renderer too long. NULL without a window */
    int (*release_window)(void);
    /* RendererPrepare's progress, any thread. What isn't done when the game starts goes on in the background. NULL when
       the renderer makes nothing before */
    void (*prepare)(RendererPrepare* p);
    /* the upscaler's (which 0) or the anti-aliasing's (1) next step for this run, the shortcuts' (hotkey_upscaler,
       hotkey_anti_aliasing): its label, NULL when the renderer has none. Any thread */
    const char* (*step_effect)(int which);
} Renderer;

extern const Renderer vk_renderer;
/* the Vulkan renderer, windowed or headless */
extern const Renderer* g_renderer;

/* shared state (gpu/renderer.c) */
extern int g_renderer_up; /* the renderer started */
extern u64 g_draws; /* the draws given to the renderer (gpu_draw), for the counters a report makes up */
/* the front end's draw and dispatch: what the front end counts and holds back is done here, on its side, and the
   renderer's call does only the renderer's work */
void gpu_draw(const DsState* ds, const DrawCall* dc, DrawOwner* o);
/* For a thread that resolves the next draw ahead of the renderer's side, while that side runs a draw (vk/prep.c):
   the next record when it is a draw, applied to that thread's own copy of its state (gpu_ds_peek_draw, 0 for
   none); the renderer's copy that one stands for (gpu_ds_canonical, ds itself for any other); whether the two hold
   the same bytes (gpu_ds_ahead_same); the record the renderer's side runs now (gpu_ds_running) */
int gpu_ds_peek_draw(const DsState** ds, DrawCall* dc, const void** record);
const DsState* gpu_ds_canonical(const DsState* ds);
int gpu_ds_ahead_same(const DsState* ds);
const void* gpu_ds_running(void);
/* whether the running draw record came right after a draw record of the same slot, with no record between them, and
   is not a fresh one (draw_cont) */
int gpu_ds_adjacent(void);
/* batches of draws for a worker: the draw records after the running one (up to max, their count), each one's state
   in the worker's copy (0 where the render enable skips it), and the count of them the worker drew */
u32 gpu_ds_batch(const void** recs, u8* defer, u32 max);
int gpu_ds_batch_draw(const void* rec, const DsState** ds, DrawCall* dc, DrawOwner** own);
void gpu_ds_batch_done(u32 draws);
/* draw_batches=2: the worker's copies taken now (the renderer's side runs records meanwhile), a record applied to them
   but not drawn, the owners back to the renderer's side after the batch, and the call at the draw record where the
   worker's draws start (rec) */
void gpu_ds_batch_snapshot(const void* const* recs, const u8* defer, u32 n);
const DsState* gpu_ds_batch_apply(const void* rec); /* the copy it applied to */
void gpu_ds_batch_end(void);
u32 gpu_ds_record_owner(const void* rec); /* a draw record's owner (DsState.owner) */
void gpu_ds_join_at(const void* rec, void (*fn)(void));
/* draw_batches=2 also carries records that aren't draws: with defer given, gpu_ds_batch sets defer[i] for each, which
   the worker leaves to its splice, where gpu_ds_batch_run runs it. gpu_ds_batch_carries: a front end's record function
   a batch may carry so (its own state the renderer's side alone keeps). gpu_ds_batch_skip: what such a record's
   function asks first on the renderer's side, 1 when the batch took it */
void gpu_ds_batch_carries(void (*fn)(const void* arg, u64 bytes));
void gpu_ds_batch_run(const void* rec);
int gpu_ds_batch_skip(const void* rec);
/* A probe of a draw record's steps on the renderer's side: counter ticks at each mark of the draw being run (0 where it
   didn't come there), summed by ds_run for each draw that reached them all. gpu_draw_marks_take: the sums since the
   last take, and the draws */
enum { DM_START, DM_APPLIED, DM_CALL, DM_LOCKED, DM_RENDER, DM_MAIN_DONE, DM_RENDER_DONE, DM_UNLOCKING, DM_UNLOCKED,
       DM_N };
extern u64 g_draw_marks[DM_N];
/* a mark's ticks, where the draw_timing setting is on (0, no mark, where it is off). The file that uses it includes
   nx/runtime/options.h */
#define DRAW_MARK() (g_settings.draw_timing ? __builtin_readcyclecounter() : 0)
u64 gpu_draw_marks_take(u64 sums[DM_N]);
void gpu_ds_peek_log(void); /* the stats line of the records found after a draw */
void gpu_clear(const DsState* ds, const DrawClear* c, const DrawOwner* o);
void gpu_draw_texture(const DsState* ds, const DrawTexture* t);
void gpu_discard(const DsState* ds, u32 targets);
/* the front end changed len bytes at off of ds's inline group (DsState.inl), which had the generation before: the
   next draw record of ds sends those bytes in place of the whole group. A change of more ranges names the first with
   the old generation and the others with the new one */
void gpu_ds_inline_changed(const DsState* ds, u64 before, u32 off, u32 len);
void gpu_dispatch(const DispatchState* d);
/* the state's copies start over after a state load (gpu.c) */
void gpu_draw_states_reset(void);
/* the renderer's calls without a result, queued in their order */
void gpu_method_barrier(int kind);
void gpu_stream_incr(u32 id);
/* on the front end: release_value(id) with the increments still queued for the renderer counted, with no drain */
u32 gpu_release_value(u32 id);
void gpu_stream_end(void);
void gpu_mem_seen(void);
void gpu_ready(void);
void gpu_stream_run(int on);
void gpu_samples_reset(u32 owner);
void gpu_samples_enable(u32 owner, int on);
void gpu_predicate_drop(u32 pred);
/* the renderer's side: 1 when owner's draws are off, 0 when on (with *pred the GPU's predicate, 0 for none), -1 when
   no render enable of the 3D engine decided it (maxwell/engines.c); and every decision dropped */
int gpu_render_state(u32 owner, u32* pred);
/* NVN's SetRenderEnable (modes 2, 3) and SetRenderEnableConditional (0, 1) for owner's draws, decided on the
   renderer's side as the 3D engine's render enable is (maxwell/engines.c) */
void gpu_render_enable_nvn(u32 owner, u32 mode, u64 a);
/* a samples-passed report at a of owner: the renderer's count when counted and it has one, else value, with ticks */
void gpu_report_samples(u32 owner, u64 a, int counted, u64 value);
/* a transform feedback control of the owner of ds (renderer.h xfb_control), in its place among the draws */
void gpu_xfb_control(const DsState* ds, DrawOwner* o, u64 control, u32 what, u32 stride);
void gpu_render_states_reset(void);
/* the renderer for any other call of the front end: after every queued record */
const Renderer* gpu_renderer_now_at(const char* file, int line);
#define gpu_renderer_now() gpu_renderer_now_at(__FILE__, __LINE__) /* counted by where it is asked (gq_drain_at) */
/* The shading rate id (Renderer.shading_rate) for the draws after it, from a record in its place in the queue: the
   renderer's side keeps the id of its last call, and a draw that gives GPU_RATE_LAST in DrawCall.shading_rate takes
   it there. The draws after the call run after it, so each takes the id the call gave, as the front end would have
   had it after a drain. 0 with no shading_rate in the renderer */
#define GPU_RATE_LAST 0xffffffffu
u32 gpu_shading_rate(const GpuShadingRate* r);
extern _Atomic int g_cs_any;      /* compute results are pending somewhere */
extern _Atomic int g_gfx_any;     /* graphics storage-buffer results are pending somewhere */
extern _Atomic int g_gfx_img_any; /* graphics storage-image results are pending somewhere */
extern _Atomic int g_uma_any;     /* writes into guest memory in place are pending somewhere (gpu/vk/uma.c) */
extern _Atomic int g_mir_any;     /* writes of the GPU mirror's programs are pending somewhere (gpu/vk/mirror.c) */
extern _Atomic u64 g_tex_cache_hits, g_tex_cache_misses, g_tex_upload_bytes, g_tex_frees; /* added to atomically */

#endif
