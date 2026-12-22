/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The GPU front end: the channels and their engines' registers, guest memory as the GPU sees it, the GPFIFO queue
   and its GPU thread, and the structures the 2D engine and VIC hand the renderer */
#ifndef SNX_GPU_H
#define SNX_GPU_H
#include "nx/gpu/texture/pixel_format.h"
#include "common/cpu/aarch64/cpu.h"
#include "nx/gpu/pushbuffer.h"
#include "nx/gpu/draw_state.h"

/* The pushbuffer's decode state (Eden's DmaPusher::DmaState): the command header whose data words are still coming.
   A header's count can run past the end of its GPFIFO entry into the next one, so the state belongs to the channel,
   not to the entry */
typedef struct {
    u32 mode;         /* the header's PB_MODE_* while words are owed: INCREASING, NON_INCREASING or INCREASE_ONCE */
    u32 subchannel;   /* its subchannel */
    u32 method;       /* the method the next word goes to */
    u32 method_count; /* the words still owed */
} PbState;
/* a word of the stream: 1 when it is a method call (*sub, *m, *v, and *last, its header's last word), 0 for a header */
int pb_decode(PbState* b, u32 w, u32* sub, u32* m, u32* v, int* last);
/* whether an engine here runs the class a subchannel binds */
int gpu_class_known(u32 cls);

/* The macro engine (mme.c) of a channel, kept between steps: a method a macro sends can make the stream wait
   (gpu_park), and the macro goes on from here (mme_resume) once the wait ends */
typedef struct {
    u32 regs[8];  /* r0 reads as 0 */
    u32 carry;    /* of the last add or subtract */
    u32 method;   /* where the next send goes */
    u32 incr;     /* how far the method moves after a send */
    u32 pc;       /* the next instruction, a word index into the channel's macro memory */
    u32 target;   /* where a taken branch goes once its delay slot has run */
    u32 np, next; /* the parameters of the call (in the channel's mme_params) and the next one to fetch */
    u32 steps;    /* instructions run in this call, against a macro that never ends */
    int running;  /* a call started and not ended: a wait stopped it */
    int branch;   /* a branch was taken: after the next instruction, its delay slot, pc becomes target */
    int slot;     /* the next instruction is a delay slot, whose exit bit doesn't count */
    int exiting;  /* the call ends after the next instruction, the exit's delay slot */
} GpuMme;

/* Inline-to-memory (Eden's engine_upload.h): the methods at 0x60-0x6D of the 3D, compute and inline-to-memory
   classes (maxwell/inline_to_memory_regs.h). A launch (exec_upload, i2m_launch) latches the registers' destination,
   and the data words (data_upload, i2m_data) fill the buffer; the last byte writes it to memory */
typedef struct {                    /* Eden's Upload::Registers, as the launch found them */
    u32 line_length_in, line_count; /* bytes a line, and lines */
    struct {
        u64 address;
        u32 pitch;                     /* pitch linear: bytes from a line to the next */
        u32 block_height, block_depth; /* block linear: the block, log2 GOBs high and deep */
        u32 width, height, layer;      /* the surface's width in bytes, height in rows, and the slice written */
        u32 x, y;                      /* the origin, x in bytes */
    } dest;
} GpuUploadRegs;
typedef struct { /* Eden's Upload::State */
    GpuUploadRegs regs;
    u8* inner_buffer;
    u32 capacity;     /* bytes inner_buffer has room for */
    u32 copy_size;    /* the bytes the launch wants */
    u32 write_offset; /* and those that came */
    int is_linear;    /* the destination is pitch linear (exec_upload's linear bit), else block linear */
} GpuI2m;

/* The register files a channel keeps of each engine, by method index (byte offset / 4) */
#define GPU_ENGINE_METHODS     0x1000 /* a command header's 12-bit method (pushbuffer.h) reaches all of them */
#define PULLER_NUM_REGS        PULLER_NON_PULLER_METHODS /* Eden's Puller::Regs::NUM_REGS */
#define MAXWELL3D_NUM_REGS     0xE00 /* Eden's Maxwell3D::Regs::NUM_REGS: the registers, and the macro calls above */
#define KEPLER_COMPUTE_METHODS GPU_ENGINE_METHODS /* Eden's NUM_REGS is 0xCF8: compute_method takes all 12 bits */
#define FERMI2D_METHODS        0x400 /* the 2D engine's methods kept (Eden's Fermi2D::Regs::NUM_REGS is 0x258) */
#define MAXWELL_DMA_METHODS    0x200 /* the copy engine's methods kept (its registers end below 0x1D0) */
#define KEPLER_I2M_METHODS     0x80  /* the inline-to-memory class's (Eden's KeplerMemory::Regs::NUM_REGS is 0x7F) */
#define GPU_CHANNELS 128 /* channels, one per syncpoint id: nvdrv hands out ids below 128 (NvRmStream's tables) */

/* Groups of the 3D engine's registers, a bit each in GpuChannel.r3d_dirty: maxwell3d_method sets a group's bit when
   a method changes the value of one of its registers (g_m3d_group in maxwell/engines.c), after the shadow RAM's
   replay. A group holds the registers one thing the renderer derives is read from, so that thing is made again only
   when its groups changed. A register may be in several groups. A write that leaves a value as it was sets nothing */
enum {
    R3D_SHADER = 1u << 0,   /* the programs: code address 0x582-0x583, the slots 0x800-0x85F, early fragment tests
                               0x084 */
    R3D_VATTR = 1u << 1,    /* the vertex attributes 0x458-0x477 */
    R3D_VFORMAT = 1u << 2,  /* the vertex streams' stride and enable (0x700 + 4 * i), divisor (0x703 + 4 * i), and
                               whether each is per instance (0x620-0x63F): not their addresses or limits */
    R3D_RTFORMAT = 1u << 3, /* RT_CONTROL 0x487, each color target's format (0x204 + 0x10 * i), the MSAA mode 0x574 */
    R3D_BLEND = 1u << 4,    /* blending 0x4B9, 0x4D0-0x4DF, 0x780-0x7BF, color masks 0x3E4 and
                               0x680-0x687, the logic operation 0x671-0x672 */
    R3D_PIPEMISC = 1u << 5, /* the rest of the pipeline key and the programs' keys: polygon mode 0x36B, patch size
                               0x373, tessellation parameters 0xC8, user clip enable 0x544, the geometry passthrough
                               mask 0x490-0x497, the provoking vertex 0x5A1, the clip mode 0x64F, alpha to coverage
                               0x54F, conservative rasterization 0x452 */
    R3D_XFB = 1u << 6,      /* transform feedback: enable 0x1D1, buffer controls 0x1C0-0x1CF, layouts 0xA00-0xA7F */
    /* the rest of what the draw state (maxwell/draw_state.c) reads */
    R3D_TARGETS = 1u << 7,   /* RT_CONTROL 0x487, the color targets' first 8 words (0x200 + 0x10 * i), the depth
                                target 0x3F8-0x3FC and 0x48A-0x48C, its enable 0x54E, sRGB writes 0x56E, the MSAA
                                mode 0x574 */
    R3D_DYNAMIC = 1u << 8,   /* what mx_draw_dynamic reads: cull and facing, rasterizer discard, depth bias, line
                                widths, depth and stencil, alpha test, blend constants, the window origin, the surface
                                clip, the point sprite origin, the depth mode */
    R3D_VIEWPORTS = 1u << 9, /* viewports 0x280-0x2FF and 0x300-0x33F, scissors 0x380-0x3BF, transforms on 0x64B */
    R3D_VBUF = 1u << 10,     /* the vertex streams' addresses (0x701 + 4 * i, 2 words) and limits 0x7C0-0x7FF */
    R3D_INDEX = 1u << 11,    /* the index buffer 0x5F2-0x5F6, primitive restart 0x591-0x592 */
    R3D_BIND = 1u << 12,     /* the texture bank 0x982, the TIC and TSC pools 0x557-0x559 and 0x55D-0x55F, the
                                sampler index mode 0x48D, the capture buffers 0xE0-0xFF and their layouts 0x1C0-0x1CF */
    R3D_CBIND = 1u << 13     /* a constant buffer bound (3D 0x904 + 8 * stage, written into GpuChannel.ds by
                                r3d_cb_bind), not a register's change */
};

/* A GPU channel: an nvhost-gpu fd's state, named by its syncpoint id. It is made at the channel's first submission
   and dropped when nvdrv closes it (gpu_channel_close) */
typedef struct GpuChannel {
    u32 id;
    u32 sub_class[GPU_SUBCHANNELS]; /* the class bound to each subchannel (PULLER_BIND_OBJECT) */
    PbState pb;
    u32 puller[PULLER_NUM_REGS]; /* the puller's registers (PULLER_*) */
    /* the engines' registers, by method */
    u32 r3d[GPU_ENGINE_METHODS]; /* the 3D engine's. MAXWELL3D_NUM_REGS up are the macro calls' */
    /* the register groups (R3D_*) a method changed a register of since the renderer last took them (all of them
       after a reset): what it derived from the other groups' registers still holds */
    u32 r3d_dirty;
    DsState ds; /* what a draw reads of the registers, for the renderer (maxwell/draw_state.c mx_draw_state_sync) */
    u32 r3d_shadow[MAXWELL3D_NUM_REGS]; /* the MME shadow RAM (SET_MME_SHADOW_RAM_CONTROL, 3D 0x49) */
    u32 shadow_mode;                    /* 0 or 1 track, 2 passthrough, 3 replay */
    u32 rcomp[KEPLER_COMPUTE_METHODS];  /* compute's (maxwell/kepler_compute_regs.h) */
    u32 r2d[FERMI2D_METHODS];
    u32 rdma[MAXWELL_DMA_METHODS];
    u32 ri2m[KEPLER_I2M_METHODS];
    GpuI2m i2m;
    /* macros: the code and start addresses uploaded (3D 0x45-0x48), and the call the stream is collecting the
       parameters of (0xE00 up): a call runs at its batch's last word */
    u32 mme_code[0x2000];
    u32 mme_start[0x80];
    /* a macro's native implementation is chosen by the hash of its code from its start to the end of the upload batch
       that wrote it (mme.c): the batch each code word came in (0 never uploaded; batches count 0x45 writes), and per
       slot 0 when not chosen since the code or the starts changed, 1 for the interpreter, else a native one's index + 2 */
    u32 mme_upload, mme_start_ptr;
    u32 mme_params[0x10000];
    u32 mme_nparams;
    int mme_collecting;
    u32 mme_index;
    GpuMme mme; /* the macro running, or one a wait stopped after the method that asked for it */
    /* constant buffer data (3D 0x8E4-0x8F3) a batch is still sending: written to memory in one go */
    u64 cb_addr;
    u32 cb_n;
    u32 cb_words[256];
    int render_off; /* SetRenderEnable (3D 0x554-0x556) or its override (0x651) turned drawing off */
    /* the render enable's comparison made on the GPU (pred: its draws and clears run on it), and transform feedback's
       buffers whose write pointer was loaded (3D 0xE4 + 8 * i) since their last capture (xfb_reload) */
    DrawOwner owner;
    /* counter reports (3D 0x6C3 operation 2): g_draws at each selector's last reset, and the selectors reset */
    u64 counter_base[32];
    u32 counter_reset;
    u32 instance_count;  /* the instance the next draw is: BEGIN's next-instance bit and the SUBSEQUENT methods count */
    u32* inline_indices; /* the 3D inline index methods' indices, widened to u32 (host numbers), until END draws them */
    u32 inline_n, inline_cap;
    /* the copy engine's launches of the job running: a submission-time copy of a linear source belongs to one */
    u64 dma_job_id;
    u32 dma_launch_index;
    /* what the stream waits for before its next method (gpu_park). The GPU thread runs other channels meanwhile, as
       the GPU's host interface (PFIFO) switches channels on an acquire that fails */
    _Atomic u32 park;      /* GPU_PARK_*, or 0 */
    _Atomic u32 park_val;  /* the value compared with, or the syncpoint's threshold */
    _Atomic int park_geq;  /* reach park_val (a wrapping compare) instead of equalling it */
    _Atomic u64 park_addr; /* the semaphore's GPU address, or the syncpoint id */
    u64 park_end;  /* the plat_ns() past which the stream goes on anyway */
} GpuChannel;
/* A verify channel (gpu/nvn/nvn_verify.c): the game's NVN driver's stream, decoded into its registers on the GPU
   thread for nvn_verify_shadow_draw to compare, with no effect anywhere else (no draw, write, release, barrier or
   syncpoint). Its id, from GPU_VERIFY_ID, is no syncpoint's, and it is no channel of g_gpu's */
#define GPU_VERIFY_ID 0x40000000u
static inline int gpu_channel_verify(const GpuChannel* ch) { return ch->id >= GPU_VERIFY_ID; }
enum {
    GPU_PARK_SEMAPHORE = 1, /* the puller's SemaphoreOperation acquire */
    GPU_PARK_REPORT,        /* the 3D or compute engine's report semaphore acquire */
    GPU_PARK_SYNCPOINT,     /* the puller's syncpoint wait */
    GPU_PARK_FENCE          /* a submission's fence, waited for before its first entry */
};
typedef struct {
    GpuChannel* chan[GPU_CHANNELS]; /* by syncpoint id */
    int nchan;
} GpuState;
extern GpuState g_gpu;

/* a 2D engine surface, the source or destination of a blit (2D 0x80-0x89 and 0x8C-0x95) */
typedef struct {
    u32 format, linear, bh, depth, layer, pitch, width, height;
    u64 addr;
} Surf2D;

/* An upscale (renderer.h's upscale, docs/layers/gpu/upscalers.md): the frame's color at the render size, with its depth
   and motion vectors where has_depth and has_motion say so, onto the output at out from out_base. jitter: the camera's
   offset in render pixels (the picture moved by +jitter). motion_scale brings a motion vector to pixels of the motion
   vectors' size: render pixels, or output pixels for vectors at the output's size (DLSS without flag 2). flags: below,
   the low ones a DLSS network's builder flags taken as NGX's feature bits. render_max: the largest render size a dynamic
   resolution may give (the network's), 0 when not known. near_plane, far_plane and fov_y (radians): the camera, 0 when
   not known. The renderer picks the upscaler from the settings among those the caller accepts (flags) */
typedef struct {
    Surf2D color, depth, motion, exposure, reactive, output;
    int has_depth, has_motion, has_exposure, has_reactive;
    u32 render[2], out[2], render_max[2];
    i32 out_base[2];
    f32 jitter[2], motion_scale[2], pre_exposure;
    f32 near_plane, far_plane, fov_y;
    int reset;
    u32 flags;
    const char** ran; /* where the renderer writes the name of the upscaler that ran, NULL for nowhere */
    /* with GPU_UPSCALE_REPROJECTED_MOTION: this frame's render pixel (x, y as -1 to 1, y down, depth as stored) to
       the frame before's, row-major (nn/snx_hook_module.h's SnxHookRecordedUpscale) */
    f32 reprojection[16];
} GpuUpscale;
enum {
    /* NGX's feature bits, as a DLSS network's builder flags give them */
    GPU_UPSCALE_HDR = 1,
    GPU_UPSCALE_RENDER_MOTION = 2,   /* motion vectors at the render size */
    GPU_UPSCALE_JITTERED_MOTION = 4, /* motion vectors that include the jitter */
    GPU_UPSCALE_INVERTED_DEPTH = 8,
    GPU_UPSCALE_AUTO_EXPOSURE = 0x40,
    /* the runtime's own: motion vectors made from depth and the reprojection matrix (a hook module's, without motion
       vectors of its own) */
    GPU_UPSCALE_REPROJECTED_MOTION = 0x100,
    /* the runtime's own: the runtime jitters the scene's draws (those into the depth given) and the upscaler gets it */
    GPU_UPSCALE_RUNTIME_JITTER = 0x200,
    /* the runtime's own: GPU_UPSCALE_HDR says the color's range (else its format does: a float format is HDR) */
    GPU_UPSCALE_RANGE_GIVEN = 1u << 16,
    /* a hook module's upscale (docs/platforms/nx/hooks.md), not a DLSS evaluation, which runs no upscaler with the
       render_upscaler setting at None */
    GPU_UPSCALE_MODULE = 1u << 17,
    /* the kinds of upscaler the caller takes besides a temporal one, which every caller takes */
    GPU_UPSCALE_SPATIAL_OK = 1u << 18,
    GPU_UPSCALE_COPY_OK = 1u << 19,
};

/* An Ounce's shading rate image, for the draws after its bind (NVN's BindShadingRateImage): its texture header (tic,
   a TIC entry's words as host numbers, which the renderer looks up as a draw's texture) and its GPU address (addr, 0
   with none bound). Each texel covers texel by texel pixels, and holds an index into the palette of the viewport
   that a primitive goes to. A palette has
   16 entries, entry i in bits 4i to 4i+3: a rate as the hardware numbers it, the numbers of
   VkShadingRatePaletteEntryNV (0 no invocations, 1 to 4 16 to 2 invocations for each pixel, 5 one for each pixel,
   6 one for 2x1 pixels, 7 1x2, 8 2x2, 9 4x2, 10 2x4, 11 4x4). new_image: the texels may have changed since the last
   call, which only changed a palette */
typedef struct {
    u32 tic[8];
    u64 addr;
    u32 texel;
    int new_image;
    u64 palette[16];
} GpuShadingRate;

/* the VIC composition (gpu/video/vic.c): a surface plane as VIC addresses it (pitch linear rows or block linear
   GOBs), a slot's resolved rectangles and color matrix, and a job's planes and slots. The renderer's vic_compose
   runs the composition as a compute shader (gpu/vk/vic.c); when it returns 0 the caller composes in guest memory */
typedef struct VicPlane {
    u8* p;   /* the plane's bytes in guest memory */
    u64 lim; /* bytes p may touch */
    u32 pitch, h, blk, bh;
} VicPlane;
typedef struct VicSlot {
    int on;                               /* the slot composes */
    u32 sx0, sy0, dx0, dy0, w, h;         /* the resolved rectangles: source start, destination start and size */
    int mat[3][4], mat_shift, mat_enable; /* the color matrix, out = (R*c0 + G*c1 + B*c2) >> shift, + c3, >> 8 */
    u32 alpha, clamp_lo, clamp_hi;        /* the planar alpha and the soft clamp range (10 bit) */
    u32 vu; /* input format 0x43 (Y8___U8V8_N420): V in each chroma pair's even byte, U in the odd one */
    VicPlane iy, ic;
} VicSlot;
typedef struct VicJob {
    u32 fmt, sw, sh;
    u32 tx0, ty0, tw, th; /* the target rectangle the background colour fills, in the surface; tw 0: none. The
                             slots lie inside it (vic.c's slot_resolve clips them) */
    u32 bg[4];            /* the background colour: R, G, B, A, 10 bit */
    VicPlane oy, oc;      /* oc.p is NULL when the format has no chroma */
    VicSlot slots[8];
} VicJob;
/* An NVDEC picture for its surfaces (gpu/video/nvdec.c): FFmpeg's planar 4:2:0 rows, w x h of them written into NV12
   surfaces, block linear, at guest CPU addresses luma and chroma: widths pitch_y and pitch_c bytes, the luma surface
   surf_h rows high (the chroma's half of that, rounded up), blocks 2^bh GOBs high. The surfaces' extents (whole GOBs
   wide, whole blocks high) are ext_y and ext_c bytes. Only the picture's bytes are written: in a row's last 16
   bytes, those past its width keep their values. A picture Vulkan Video decoded (the vulkan_video setting) is FFmpeg's
   AVFrame of format AV_PIX_FMT_VULKAN in hw instead, its NV12 planes in a GPU image, and plane is unused */
enum { NVDEC_HW_H264, NVDEC_HW_AV1 }; /* the codecs Vulkan Video decodes (Renderer.nvdec_hw_device) */
typedef struct NvdecPic {
    const u8* plane[3]; /* Y, U, V */
    int stride[3];
    u32 w, h;
    u64 luma, chroma, ext_y, ext_c;
    u32 pitch_y, pitch_c, surf_h, bh;
    const void* hw;
    /* the surfaces are NV12 rows pitch_y and pitch_c bytes apart (the Ounce's video images), not block linear: bh and
       surf_h aren't read */
    int pitch_linear;
    /* plane[1] is a semi-planar picture's chroma (NV12): Cb and Cr interleaved, two bytes of a pair, stride[1] bytes a
       row. The Apple media engine's pictures are (hle/services/native_video_vt.c) */
    int semi;
} NvdecPic;
/* A launch of the DMA copy engine (maxwell/dma.c), for the renderer, which does it on the GPU: lines of width
   elements from src to dst, each side pitch linear (rows pitch bytes apart from addr: the register is a signed 32-bit
   number, and a negative one steps down, line k at addr + k * pitch, as a copy with FlipY does) or block linear (a
   surface wb bytes wide and h rows high, blocks 2^bh GOBs high and 2^bd deep, slice z, from the origin ox bytes in,
   oy rows down; rows from h on read as zero and take no writes). With remap, an element is ns components of cs bytes
   in and nd out, component k of it from sel[k] (0-3 a source component, 4 constant A, 5 constant B, 6 and 7 the
   destination's own bytes); fill: nothing is read. snap: the source's bytes as read at submission (pitch linear, its
   span from its lowest byte, gpu_dma_low, or its lines alone, line k at k * line_in, when gpu_dma_sparse), or NULL;
   snap_id: nonzero when they are the renderer's (Renderer.snap_alloc), which dma_copy takes over */
typedef struct {
    u64 addr;
    int bl;
    u32 pitch, wb, h, z, bh, bd, ox, oy;
} GpuDmaSide;
/* a pitch linear side's step from a line to the next, in bytes */
static inline i64 gpu_dma_pitch(const GpuDmaSide* s) { return (i32)s->pitch; }
/* where a pitch linear side's lines of line bytes start, from addr: 0, or (lines - 1) * pitch when the pitch steps
   down; and the bytes they span from there */
static inline i64 gpu_dma_low(const GpuDmaSide* s, u32 lines) {
    i64 p = gpu_dma_pitch(s);
    return p < 0 && lines ? p * (i64)(lines - 1) : 0;
}
static inline u64 gpu_dma_span(const GpuDmaSide* s, u32 lines, u32 line) {
    i64 p = gpu_dma_pitch(s);
    return lines ? (u64)(p < 0 ? -p : p) * (lines - 1) + line : 0;
}
/* the guest bytes [b[0], b[1]) that a side can touch, with lines of line bytes, or more: a pitch linear side's span, or
   a block linear surface from its start to the end of the slab of slice z. The sizes are the game's: a range past 0
   or 2^64 ends at the bottom or the top of the address space */
static inline void gpu_dma_side_bounds(const GpuDmaSide* s, u32 lines, u32 line, u64 b[2]) {
    if (!s->bl) {
        const u64 down = (u64)-gpu_dma_low(s, lines); /* gpu_dma_low is 0 or less, and above INT64_MIN */
        b[0] = s->addr >= down ? s->addr - down : 0;
        if (__builtin_add_overflow(b[0], gpu_dma_span(s, lines, line), &b[1])) b[1] = ~0ull;
        return;
    }
    const u64 gob = 8ull << s->bh, rows = ((u64)s->h + gob - 1) / gob * gob,
              depth = (((u64)s->z >> s->bd) + 1) << s->bd;
    u64 bytes;
    b[0] = s->addr;
    if (__builtin_mul_overflow(((u64)s->wb + 63) / 64 * 64, rows, &bytes) ||
        __builtin_mul_overflow(bytes, depth, &bytes) || __builtin_add_overflow(s->addr, bytes, &b[1]))
        b[1] = ~0ull;
}
/* whether a pitch linear source's lines are read one by one, packed (line k at k * line), and not as their span: when
   the span is more than twice their bytes. A 256x256 region of an 8192 texel wide RGBA8 surface is 256 lines of
   1 KiB, 32 KiB apart: 256 KiB read for its lines, 8 MiB for its span */
static inline int gpu_dma_sparse(const GpuDmaSide* s, u32 lines, u32 line) {
    return lines > 1 && gpu_dma_span(s, lines, line) / 2 > (u64)lines * line;
}
/* the bytes a pitch linear source's read holds: its lines packed when sparse, else its span */
static inline u64 gpu_dma_read_bytes(const GpuDmaSide* s, u32 lines, u32 line) {
    return gpu_dma_sparse(s, lines, line) ? (u64)lines * line : gpu_dma_span(s, lines, line);
}
typedef struct {
    int multi, remap, fill, shuffle, keep;
    u32 cs, ns, nd, sel[4], const_a, const_b;
    u32 width, lines, line_in, line_out; /* elements a line, lines, a line's bytes in and out */
    GpuDmaSide src, dst;
    const u8* snap;
    u64 snap_id;
    /* the texture the front end copies into, when it names one (NVN's buffer-to-texture copy): its first byte, and the
       level and layer of it that dst is. tex 0: none named, and a texture at dst.addr is taken as its level 0 of
       layer 0 (vk_tex_dma_rows) */
    u64 tex;
    u32 tex_level, tex_layer;
} GpuDmaOp;
/* A 2D engine blit (maxwell/fermi2d.c) the renderer does on the GPU: each destination pixel of columns x0 to x1 - 1
   and rows y0 to y1 - 1 the source pixel at column scol[x - x0] and row srow[y - y0] (nearest sampled, the tables
   the engine works out), bpp bytes each. The sides are surface planes as the DMA engine's are (no origin). fmt 0
   copies the pixels' bytes; else both are float formats (GPU_BLIT_FLOAT) and each component is converted */
typedef struct {
    GpuDmaSide src, dst;
    u32 bpp, x0, x1, y0, y1;
    const u32* scol;
    const u32* srow;
    u32 fmt;
} GpuBlit;
/* a blit's fmt between float formats: the source's components (1 to 4) of sb bytes (2 or 4), the destination's (dn
   of db bytes), sx when the source's fourth component is padding. A component the source lacks is 0, its alpha 1.
   bpp is the source's pixel, sn * sb bytes. texconv.glsl's TC_BLIT_FLOAT takes it as it is */
#define GPU_BLIT_FLOAT(sn, sb, dn, db, sx) ((sn) | (sb) << 4 | (dn) << 8 | (db) << 12 | (u32)(sx) << 16)
/* the bytes of a blit's destination pixel */
#define GPU_BLIT_DST_BPP(b)                                                                                            \
    (((b)->fmt & GPU_BLIT_CONVERT_BIT) ? GPU_PIXEL_BYTES((b)->fmt >> 16)                                               \
     : (b)->fmt                        ? ((b)->fmt >> 8 & 15) * ((b)->fmt >> 12 & 15)                                  \
                                       : (b)->bpp)

/* ---- gpu.c: guest memory through the GPU's address space. A read lands the renderer's pending results over the
   range first, a write lets it land what would overwrite the write later, and records the write (gpu_mem_written).
   Unmapped pages read as zero and take no writes; the int calls return -1 when any page was unmapped */
int gmem_read(u64 gva, void* dst, u64 size);
int gmem_write(u64 gva, const void* src, u64 size);
/* gmem_write, the write recorded as gpu_mem_written_by's of that writer */
int gmem_write_by(u64 gva, const void* src, u64 size, int kind, u32 format, u64 surface);
/* a constant buffer upload (LOAD_CONSTANT_BUFFER): gmem_write, stamped with gpu_mem_written_cb */
int gmem_write_cb(u64 gva, const void* src, u64 size);
int gmem_write_cb_run(u32 n, const u64* gva, const u8* const* src, const u64* size, u64 lo, u64 hi, int whole);
/* gmem_read and gmem_write in halves, for a copy made of many small runs (a block linear row's 16 byte runs): the
   hooks once over the span the runs fall in (gmem_need before reading it, gmem_before_write before writing it and
   gpu_mem_written after), then the runs without them */
void gmem_need(u64 gva, u64 size);
void gmem_read_raw(u64 gva, void* dst, u64 size);
/* whole: the caller writes every byte of [gva, gva + size), which is what lets a render target there be dropped
   instead of written back (vk_rt_before_write). A write of the lines in a span of rows of blocks, or a change of the
   mapping under them, writes a part of its range and gives 0 */
void gmem_before_write(u64 gva, u64 size, int whole);
void gmem_write_raw(u64 gva, const void* src, u64 size);
/* a shader program: up to size bytes, stopping at the first page with no guest memory behind it, zeros after */
void gmem_read_code(u64 gva, void* dst, u64 size);
/* the same with nothing landed (memory/own.c): from the first byte the GPU holds on, zeros. How many bytes are the
   CPU's (size when the GPU holds none) */
u64 gmem_read_code_cpu(u64 gva, void* dst, u64 size);
/* whether a program shader_hash measured len bytes long in a buffer whose bytes from cpu on gmem_read_code_cpu made
   zero may go on into them (size: the buffer's): the scan ends at a zero word, which a control word can precede, so
   one starting within two words of the end may be a zero of ours. No program in the CPU's bytes (len 0) is in the
   GPU's: one game copies its programs into their pool on the GPU, and a compute window, whose 80 zero bytes come
   before the code, read none of them, so its dispatches were skipped. Then gmem_read_code reads it with them landed */
int gmem_code_cut(u64 len, u64 cpu, u64 size);
/* the host address of [gva, gva + size) when it is contiguous in guest memory, after landing pending results over
   it; NULL otherwise */
u8* gmem_ptr(u64 gva, u64 size);
/* the same without landing anything: only for comparing a pending result's original guest bytes */
u8* gmem_ptr_untracked(u64 gva, u64 size);
/* the host address of [gva, gva + size) when contiguous, nothing landed and nothing acquired: only to name the range
   (a write-watch scan), never to read or write through, as GPU-owned bytes there are trapped (memory/own.c) */
u8* gmem_host(u64 gva, u64 size);
/* a word of guest memory as a number (little-endian there) */
u32 gmem_r32(u64 gva);
/* the host address of [gva, gva + size) to read, when the CPU alone holds those bytes and they are contiguous. NULL
   where a queued release, a pending result or an owner on the GPU may hold some of them, which gmem_read lands to
   read: for a reader that can do without the bytes */
const u8* gmem_cpu_bytes(u64 gva, u64 size);
void gmem_w32(u64 gva, u32 v);
/* the byte offset of (x_bytes, y, z) in a block linear surface width_bytes wide and height rows high, with blocks of
   2^bh_log2 GOBs high and 2^bd_log2 deep (the caller shrinks them for small surfaces, as the hardware does). The
   layout is texture/blocklinear.h's */
u64 bl_offset(u32 x_bytes, u32 y, u32 z, u32 width_bytes, u32 height, u32 bh_log2, u32 bd_log2);
/* an inline-to-memory launch from an engine's registers (Eden's ProcessExec: regs[base] is the upload block,
   I2M_UPLOAD_REGS, so regs[base + UPLOAD_EXEC] is the launch), and its data words (ProcessData) */
void i2m_launch(GpuChannel* ch, u32* regs, int base);
void i2m_data(GpuChannel* ch, u32 v);
/* For the statistics: the writes that the command stream makes into guest memory, by kind (an inline-to-memory
   launch to a pitch linear or a block linear destination, NVN's uniform buffer update). Each counts its bytes, and the
   landings of GPU-owned memory that came while it wrote (any thread's: a write over an owned or pending range lands
   it first) with their bytes and nanoseconds */
enum { GPU_INLINE_LINEAR, GPU_INLINE_BLOCK, GPU_INLINE_UB, GPU_INLINE_N };
typedef struct {
    _Atomic u64 n, bytes, forced, forced_bytes, forced_ns;
} GpuInlineStat;
extern GpuInlineStat g_gpu_inline[GPU_INLINE_N];
typedef struct {
    u64 lands, land_bytes, t0;
} GpuInlineMark;
GpuInlineMark gpu_inline_begin(void);
/* For the statistics: NVN's render enable records by how they were decided (nvn_draw.c render_enable): a fixed mode,
   a predicate the renderer knew, a predicate left to the GPU, the CPU's reads of the counts. Then the nanoseconds of
   those reads */
enum { GPU_RCOND_FIXED, GPU_RCOND_KNOWN, GPU_RCOND_GPU, GPU_RCOND_CPU, GPU_RCOND_N };
extern _Atomic u64 g_gpu_rcond[GPU_RCOND_N], g_gpu_rcond_cpu_ns;
void gpu_inline_end(int kind, u64 bytes, GpuInlineMark m);
u32 gpu_color_bpp(u32 format); /* bytes per pixel of a color format (render targets and 2D surfaces share them) */
void gpu_signal_point(void);   /* the GPU is about to do something the game can observe */
/* a semaphore or report payload the game can poll: it happens once everything before it in the stream is done. data is
   the bytes as guest memory gets them, so its numbers are little-endian already */
void gpu_release_write(u64 gva, const void* data, u32 len);
/* a 16-byte timestamp report (NVN's timestamp counter): as gpu_release_write, with the time the host GPU reached it
   in place of the ticks at offset 8 where the renderer can time it (renderer.h release_stamp). top: TIMESTAMP_TOP */
void gpu_release_stamp(u64 gva, const void* data, int top);
/* a timestamp report at guest address cpu gets the GPU's time before the game reads it. may_wait 0: it does what needs
   no wait, and returns 1 when the report still waits for its submission. may_wait 1: it waits for that submission, so
   the caller leaves the guest core first. Returns 0 when nothing is left to do */
int gpu_release_stamp_sync(u64 cpu, int may_wait);
/* a release of 16 bytes: the 8 at data, then the GPU's timestamp (gpu_ticks), read where the renderer's side performs
   the release, in its place among the draws. With gpu_split the front end is ahead of them: read as it queued the
   release, the two timestamps a game puts around a frame's draws were the front end's few milliseconds apart whatever
   the draws took, and a game that sizes its picture by that time drew at its largest */
void gpu_release_write_stamped(u64 gva, const void* data);

/* the engines' methods (engines.c, compute.c, fermi2d.c, dma.c): m is the method, last marks a batch's last word */
void maxwell3d_method(GpuChannel* ch, u32 m, u32 v, int last);
void compute_method(GpuChannel* ch, u32 m, u32 v, int last);
void kepler_i2m_method(GpuChannel* ch, u32 m, u32 v);
void fermi2d_method(GpuChannel* ch, u32 m, u32 v);
void dma_method(GpuChannel* ch, u32 m, u32 v);
/* dma.c: the linear source of a LAUNCH_DMA (v) with registers r, read now for the channel's copy to use when it runs:
   called in the channel's submit order, for every launch the stream will run (gpu_submit) */
void dma_snap_launch(u32 channel, u64 job_id, u32 launch_index, const u32* r, u32 v);
void dma_snap_finish(u32 channel, u64 job_id); /* the job ended: what it left goes */
void dma_snap_reset(u32 channel);              /* the channel closed: what it queued goes */
/* save states (runtime/state.c), with the GPU thread held: the channels, the queue, the scans and the copy snapshots
   into the state (0, or -1). A load reads them first into a staged copy (NULL when the section is damaged), which a
   refused load frees, and puts it in place once the running game is gone, every channel and queued item there was
   dropped first */
struct StateIo;
typedef struct GpuStaged GpuStaged;
int gpu_state_save(struct StateIo* io);
GpuStaged* gpu_state_parse(struct StateIo* io);
void gpu_state_install(GpuStaged* s);
void gpu_state_staged_free(GpuStaged* s);
/* the layout of what gpu_state_save writes as raw bytes beyond GpuChannel, into the save state's schema hash at h, dump
   taking each struct's walk (state_io.h's StateSchemaFn) */
void gpu_state_schema(int (*dump)(u64* h, const char* fmt, ...), u64* h);
typedef struct DmaStaged DmaStaged;
int dma_snap_save(struct StateIo* io);
DmaStaged* dma_snap_parse(struct StateIo* io);
void dma_snap_install(DmaStaged* d);
void dma_snap_staged_free(DmaStaged* d);

/* maxwell3d.c: the record of GPU-side writes. Each write stamps a new generation on the pages it covers, by GPU
   address and by the guest pages behind them */
void gpu_mem_written(u64 gva, u64 size);
/* the same for a constant buffer upload, whose pages gpu_mem_dirty_since keeps apart (maxwell3d.c) */
void gpu_mem_written_cb(u64 gva, u64 size);
void gpu_mem_written_shader(u64 gva, u64 size); /* a shader's result landing in guest memory */
/* the GPU's pages [gva, gva + size) map other guest memory now (nvdrv.c's mapping changes): they alone read as
   written, as no guest byte changed */
void gpu_mem_remapped(u64 gva, u64 size);
/* guest CPU bytes [cpu, cpu + size) written by an engine that doesn't go through the GPU's address space (VIC's
   picture, published over them, memory/own.c): what is built from them checks them again */
void gpu_mem_written_cpu(u64 cpu, u64 size);
/* fn(cpu, n) for each run of guest memory that a GPU-side write above changes (gpu/vk/uma.c's hazard count) */
void gpu_set_write_watch(void (*fn)(u64 cpu, u64 n));
/* fn(gva, n) for each run of GPU addresses a GPU-side write above stamps (its own range and the other GPU addresses of
   its guest memory), once the write's generation is published: gpu_mem_dirty_since sees it before fn is called */
void gpu_set_gva_watch(void (*fn)(u64 gva, u64 n));
u64 gpu_mem_generation(void);   /* the last generation fully published */
#ifndef __cplusplus
extern _Atomic u64 g_gpu_wgen;
#define gpu_mem_gen_fast() atomic_load_explicit(&g_gpu_wgen, memory_order_acquire)
#endif
/* the last generation published by a write other than a constant buffer upload (gpu_mem_written_cb): at or below a
   generation g, every write since g was an upload, and gpu_mem_dirty_since(g, ...) tells the ranges they touched */
u64 gpu_mem_generation_other(void);
/* [gva, gva + size) watched from now: a GPU-side write on a page of its 2 MiB granules moves
   gpu_mem_granules_generation. 0 where it can't be (gpu_page_check=1, or past the GPU's addresses) */
int gpu_mem_watch(u64 gva, u64 size);
/* the newest generation that wrote a page of the watched granules of [gva, gva + size), published after
   gpu_mem_generation reached it; ~0 where one of them is not watched */
u64 gpu_mem_granules_generation(u64 gva, u64 size);
/* what made a GPU-side write: gpu_mem_written_cb, gpu_mem_written, gpu_mem_written_shader, gpu_mem_remapped,
   gpu_mem_written_cpu, gpu_mem_written_all; then each writer that gpu_mem_written_by names */
enum {
    GPU_WRITE_CB = 1,
    GPU_WRITE_ENGINE,
    GPU_WRITE_SHADER,
    GPU_WRITE_REMAP,
    GPU_WRITE_RESULT,
    GPU_WRITE_ALL,
    GPU_WRITE_RUNTIME, /* gmem_write: the runtime's own write */
    GPU_WRITE_INLINE,  /* the inline engine's data */
    GPU_WRITE_CLEAR,   /* the 3D engine's clear of memory before the renderer runs */
    GPU_WRITE_2D,      /* a blit of the 2D engine */
    GPU_WRITE_DMA,     /* a copy of the copy engine */
    GPU_WRITE_COMPUTE, /* a dispatch's storage */
    GPU_WRITE_TARGET,  /* a render target's write-back */
    GPU_WRITE_IMAGE,   /* a storage image's publish */
    GPU_WRITE_RELEASE, /* a semaphore or report release */
    GPU_WRITE_KINDS
};
/* gpu_mem_written of a writer of kind GPU_WRITE_RUNTIME or after, for the log's counts; for a surface's write (a target's
   write-back, a storage image's publish), its format (VkFormat) and address, else 0 and 0 */
void gpu_mem_written_by(u64 gva, u64 size, int kind, u32 format, u64 surface);
/* the kind of the newest GPU-side write on a page of [a, a + sz), 0 where none or too long ago to tell */
int gpu_mem_newest_kind(u64 a, u64 sz);
/* the same, with the format and address of the surface that wrote it (gpu_mem_written_by), 0 and 0 for another writer */
int gpu_mem_newest_write(u64 a, u64 sz, u32* format, u64* surface);
void gpu_mem_written_all(void); /* a save state's load: every page written, after anything asked before */
int gpu_mem_dirty_since(u64 since, u64 a, u64 sz); /* a GPU-side write after since touched [a, a + sz) */
/* fn(ctx, at, n) for each run of [a, a + sz) on the GPU pages a GPU-side write after since touched, in order: what
   gpu_mem_dirty_since finds by GPU address (not its SNX_ALIAS_CHECK answers) */
void gpu_mem_dirty_runs(u64 since, u64 a, u64 sz, void (*fn)(void* ctx, u64 at, u64 n), void* ctx);

/* ---- gpu.c: GPFIFO submission and the GPU thread's queue */
void gpu_init(void);
/* queues GPFIFO entries for the GPU thread, which waits for the fence (wait_id ~0: none) as the stream's first
   method, runs them on channel (the channel's syncpoint id), then increments the syncpoint incs times, after which it
   should be at expect (the fence nvdrv promised). The entries are u64s at any alignment. A channel's jobs run in
   order, and another channel's may run before them while they wait (gpu_park) */
void gpu_submit(const void* entries, u32 n, u32 channel, u32 incs, u32 wait_id, u32 wait_val, u32 expect);
/* calls fn(arg) on the GPU thread in order with the other calls, once the jobs queued before it on channels
   chans[0..nchans) (n at most 4) are done. Other channels' jobs, queued before or after it, don't hold it back */
void gpu_call(void (*fn)(void*), void* arg, const u32* chans, u32 nchans);
/* the same, for a call that reads none of the front end's state (a present): it runs on the renderer's side in its
   place in the queue (gpu_queue.c), and the GPU thread goes on without a wait */
void gpu_call_renderer(void (*fn)(void*), void* arg, const u32* chans, u32 nchans);
/* Cooperative calls return 0 while waiting and 1 when complete. A lane's calls stay ordered; other lanes and
   ordinary calls can run while it waits. The callback owns its resume cursor. Lane is in [0,63]. */
void gpu_call_poll(int (*fn)(void*), void* arg, u32 lane);
/* The arguments of the runtime's own cooperative calls (the NVN jobs): the save leaves out an entry of the queue whose
   argument is in [lo, hi), because it names the saving process */
void gpu_set_coop_range(const void* lo, const void* hi);
/* whether lane has a cooperative call queued or running */
int gpu_lane_busy(u32 lane);
/* a verify channel with its id (from GPU_VERIFY_ID), reset as a new channel is, and freed; and a word of its stream,
   decoded at once: its 3D engine's methods only, the puller's binds, and the 3D engine's held constants and draw
   flushed before any other engine's method, as method_call does. On the GPU thread */
GpuChannel* gpu_verify_channel_new(u32 id);
/* where a verify channel's draws (with the DsState its registers give, ch->ds) and constant buffer data (host-order
   words) go: nvn_verify's, set before it makes a channel (maxwell/maxwell3d.c) */
extern void (*g_gpu_verify_draw)(GpuChannel* ch, const DrawCall* dc);
extern void (*g_gpu_verify_cb)(u64 gva, const u32* words, u32 n);
void gpu_verify_channel_free(GpuChannel* ch);
void gpu_verify_word(GpuChannel* ch, u32 w);
void gpu_channel_close(u32 channel);  /* nvdrv closed the channel: a new one with the same id starts from reset */
void gpu_release_retire(u32 channel); /* complete pending syncpoint releases before nvdrv reuses its id */
int gpu_release_wait(u32 id, u32 thresh, int block); /* the renderer's release_wait, 0 without one */
/* the channel's stream waits for the u32 at GPU address addr (a syncpoint's id for the syncpoint kinds) to equal val,
   or reach it (geq), before its next method. Met already, nothing waits. Otherwise the method that asked returns and
   the stream stops after it (a macro after the method too, mme_resume), and the GPU thread goes on with other
   channels until it's met */
void gpu_park(GpuChannel* ch, u32 kind, u64 addr, u32 val, int geq);
/* something a parked channel may wait for changed (a syncpoint increment, on the GPU thread or off it): look again.
   Any thread */
void gpu_kick(void);
/* gpu_kick, only while a poll of the GPU thread (gpu_call_poll) waits: a write to guest memory that such a wait may
   look at, made off the GPU thread with no kick of its own (vk/release.c's releases). Any thread, after the write */
void gpu_kick_polls(void);
/* why a poll returns 0, said by the poll before it returns (the GPU thread): what gpu_poll_stats counts */
enum { GPU_POLL_OTHER, GPU_POLL_EVENT, GPU_POLL_SYNC, GPU_POLL_SETTLE, GPU_POLL_PRESENT, GPU_POLL_N };
void gpu_poll_why(u32 why);
/* the GPU thread's sleeps after a pass that ran nothing, by what ended them (0 a kick, 1 a new item, 2 neither: the
   timeout), their counts and ns, and the polls that returned 0 by why */
typedef struct {
    u64 sleeps[3], sleep_ns[3], misses[GPU_POLL_N];
    u32 last; /* what ended the newest sleep */
} GpuPollStats;
void gpu_poll_stats(GpuPollStats* s);
/* the GPU thread's wall time outside its wait for work so far, in ns: replay, setup and recording, the waits inside
   them (locks, fences) included */
u64 gpu_thread_busy_ns(void);
/* the guest time at which the work the GPU thread runs became ready: its queueing, or the end of a wait it was held
   for, 0 before any. A console's GPU starts work then or when the work before it ends, whichever is later, and report
   timestamps place the host GPU's work so (vk/stamp.c). Any thread */
u64 gpu_ready_ns(void);
/* the CPU signals what a GPU stream may wait for (an NVN event, a syncpoint increment through nvhost-ctrl): what it
   wrote before is for the work after the wait to see (renderer.h mem_may_have_changed). Before the signal, any thread */
void gpu_cpu_signal(void);
/* a game pause, with no guest thread left to submit: the GPU thread runs what is queued up to now (channels waiting on
   the CPU stay parked), the renderer finishes (Renderer.idle), and the thread waits until gpu_release. 0, or -1 when it
   didn't get there within timeout_ms (and won't stop when it does) */
int gpu_hold(int timeout_ms);
void gpu_release(void);
extern volatile u64 g_gpu_submits;
/* the blocking wait the GPU thread is in, for the stall report: what it waits for (a string that lives on) and a number
   that names it, before the wait, and NULL after. Ignored on other threads: 1 on the GPU thread */
int gpu_wait_note(const char* what, u64 value);
int gpu_on_thread(void); /* 1 on the GPU thread */
/* the stall watchdog's report of what the GPU thread and each channel with queued jobs are doing. Any thread */
void gpu_report_stall(void);
/* guest memory [cpu_addr, cpu_addr + len) changed without a write the host's write tracking sees: decommitted pages,
   which now read as zero (memory/mem.c). Caches over that memory check it again. Any thread */
void gpu_mem_changed(u64 cpu_addr, u64 len);
extern void (*g_gpu_mem_changed)(u64 cpu_addr, u64 len); /* the renderer's side of it, set when it starts */
/* the renderer lands pending shader results before the stream goes on past them: before a write of memory those
   results overlap (size > 0), and before anything the game can observe (gpu_signal_point, size 0). whole: the caller
   writes every byte of [gva, gva + size) (gmem_write, gmem_before_write's own argument) */
extern void (*g_gpu_before_write)(u64 gva, u64 size, int whole);
/* The renderer's side of a run of n inline constant buffer writes (gmem_write_cb_run, gmem_write_cb_now), each
   size[i] bytes at src[i] for gva[i]. after 0: before the write of guest memory, 1 when the renderer took them (guest
   memory is not written now). after 1: after that write, for a renderer that takes them also where it writes guest
   memory (its check). NULL where the renderer has none */
extern int (*g_gpu_cb_write)(u32 n, const u64* gva, const u8* const* src, const u64* size, int after);
/* The renderer's read of [gva, gva + size) into dst where it holds inline constant buffer writes there that guest
   memory does not have: 1 when it read them, 0 when the caller reads as it would (which lands them) */
extern int (*g_gpu_cb_read)(u64 gva, void* dst, u64 size);
/* The renderer's side of a write of guest memory [cpu, cpu + size) that the runtime is about to make itself (not
   through gmem_write and its gmem_before_write): the inline constant buffer writes that it holds there land first, as
   the runtime's write is the newer. site is the code that writes. NULL where the renderer has none */
extern void (*g_gpu_cb_land)(u64 cpu, u64 size, const void* site);
/* call before the runtime writes guest memory [cpu, cpu + size) directly, with memcpy to GP() and a
   gpu_mem_written_cpu after it */
void gpu_mem_will_write_cpu(u64 cpu, u64 size);
extern _Atomic int g_gpu_releases; /* the renderer holds releases waiting to happen (renderer.h release_need) */
/* what a change of backing changes (g_gpu_mapping_begin's kind) */
enum {
    GPU_MAPPING_GMMU = 0,  /* the GPU address space: gva and size are its GPU range */
    GPU_MAPPING_GUEST = 1, /* guest pages, whose GPU aliases are unknown: gva and size the guest range (size ~0: any) */
    /* guest pages as GPU_MAPPING_GUEST, where the change lands or drops GPU-owned memory only on the host pages of
       [gva, gva + size): one that nothing of the renderer covers waits for no renderer work */
    GPU_MAPPING_GUEST_ONLY = 2
};
/* the renderer's memory lock held across a change of backing, of the kind above. Begin is taken before the memory
   manager's own lock */
extern void (*g_gpu_mapping_begin)(u64 gva, u64 size, int kind);
extern void (*g_gpu_mapping_end)(void);
/* begin is about to wait for the renderer, which the console's change of memory never does: for its lock, which another
   thread holds, or for results of the GPU to land in the pages changed. The kernel's side (core_leave_waiting), set
   when it starts: a thread in a memory SVC holds its core until this is called */
extern void (*g_gpu_mapping_waits)(void);

/* ---- engines.c: the 3D engine's methods and the report semaphores */
u64 gpu_ticks(void); /* the GPU's timestamp: 614.4 MHz ticks of the guest clock */
/* draws that differ only in their instance are merged into one instanced draw while they come in. The merged draw
   is sent before anything that could see it is missing (another method, another channel, the stream's end) */
void r3d_pending_flush(void);
int r3d_pending_on(void);
/* mme.c: a macro a wait stopped (ch->mme.running) goes on, until it ends or waits again */
void mme_resume(GpuChannel* ch);

/* ---- maxwell3d.c: the 3D engine's side of the renderer */
void r3d_clear(GpuChannel* ch, u32 v);
/* a clear is cut to scissor 0 when CLEAR_FLAGS (3D 0x43E) has SCISSOR, bit 8, and that scissor is enabled. Bit 4,
   CLEAR_RECT, is another bound (nouveau names the bits; Eden reads the scissor from bit 8 too) */
static inline int r3d_clear_scissored(const u32* r) { return (r[0x43E] & 0x100) && (r[0x380] & 1); }
void r3d_draw_texture(GpuChannel* ch); /* DRAW_TEXTURE (3D 0x420-0x42B) */
/* a draw: indexed 0 none, 1 the index buffer, 3 the channel's inline indices */
void r3d_draw(GpuChannel* ch, int indexed, u32 topology, u32 first, u32 count, u32 base_vertex, u32 base_instance,
              u32 instances);
void r3d_cb_bind(GpuChannel* ch, int stage, u32 v); /* records the binding in ch->ds.bind */
void r3d_const_upload(GpuChannel* ch, u32 v, int last);
void r3d_const_flush(GpuChannel* ch); /* writes the constant buffer data r3d_const_upload is holding */
int r3d_blit(const Surf2D* s, const Surf2D* d, int dx, int dy, int dw, int dh, double sx, double sy, double sdx,
             double sdy);
#endif
