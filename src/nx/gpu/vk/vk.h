/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Vulkan renderer: shared state and the interfaces between its parts. Functions are loaded through volk from the
   loader the window backend gives (SDL's), or from libvulkan itself in headless runs (vk_init), so nothing links
   against a Vulkan library.

   device.c    instance, device, queues, swapchain
   devmem.c    device memory: blocks from the driver, handed out in ranges (space.c)
   memory.c    the cap on one allocation, and images bigger than it bound in pieces (sparse binding); textures
               that guest memory maps in part, with memory only where it maps them (sparse residency); the device
               memory budget the caches keep within (surface.c vk_mem_trim), and the present clock
   cmd.c       frames in flight: the command buffer being recorded, staging and readback rings, deferred destruction
   record.c    recording the frame's command buffer on a thread of its own
   format.c    guest render target and texture formats -> Vulkan formats
   surface.c   render targets by guest address (a table textures share), loads from and write-backs to guest memory
   writeback.c landing compute and graphics storage results in guest memory
   texture.c   textures from the guest's texture headers (TIC), views and samplers (TSC)
   astc.c      compute decoding of ASTC texture blocks during upload
   buffer.c    vertex, index, constant and storage buffers from guest memory
   pipeline.c  translated shaders, the pipeline layout and pipelines by state
   pipeline_file.c  the shaders and pipelines kept across runs, made again at startup (pipeline_file.h), and the
                    shaders of the programs the game ships (<game>.vkshipped, translated by the pass over its files
                    in gpu/shipped_pass.c), read as the draws ask for them
   render.c    the render target set (dynamic rendering), clears and draws
   compute.c   compute dispatches (on a queue of their own when there is one), landing their results in guest memory
   renderer.c  the renderer interface the GPU front end calls (gpu/renderer.h) and presenting
   renderdoc.c RenderDoc captures of chosen frames (renderdoc) and of the capture key's
   ui.c        the on-screen controls and the game's menu, drawn over the swapchain image

   Everything that records commands runs under vk_lock(), which is reentrant: submits and presents come from the GPU
   thread (gpu/gpu.c, hle/services/vi.c's present_queued), the menu's refresh from the main thread, and compute results
   land on whichever thread reads their memory first. */
#ifndef SNX_VK_H
#define SNX_VK_H
#include "common/cpu/aarch64/cpu.h"
#include "common/gpu/vk/device.h"
#include "common/utilities/endian.h"
#include "nx/gpu/gpu.h"
#include "nx/gpu/draw_state.h"
#include "nx/gpu/texture/astc_bc.h"
#include "nx/gpu/vk/coverage.h"
#include "nx/gpu/vk/sample_locations.h"
#include "nx/gpu/vk/advanced_blend.h"
#include "nx/gpu/vk/redraw.h"
#include "nx/runtime/platform/plat.h"
#include "nx/runtime/platform/tracy.h"
#include "volk.h"
#include "common/gpu/vk/vk_common.h"
#include "nx/gpu/vk/devmem.h"
#include "nx/gpu/shader/shader.h"

#define VK_FRAMES          2  /* frames in flight */
#define VK_FRAME_RING_CAPS 4  /* a frame ends once it has written this many allocations to its rings (vk_frame_check) */
#define VK_POOL_FRAMES     8  /* the rings' pool keeps, per slot, the most chunks a frame of the last this many took */
#define VK_SC_MAX          16 /* swapchain images */
/* a transfer bigger than one allocation (g_vk.alloc_cap) goes in parts of at most this share of it: the rows a band
   or a readback part needs on both sides and in scratch fit the cap together (vk_band, surface.c) */
#define VK_PART_SHARE      4

typedef struct {
    VkInstance instance;
    VkDebugUtilsMessengerEXT debug;
    int driver_debug; /* MoltenVK's debug mode in place of the layer: each pipeline bind adds a signpost */
    VkSurfaceKHR surface;
    VkPhysicalDevice phys;
    VkPhysicalDeviceProperties props;
    /* the Vulkan version the renderer runs at: 1.3, or 1.2 with the extensions 1.3 took in (device.c g_vk12), their
       commands under the core names */
    u32 api;
    u32 api_cap;           /* the most it takes, 0 for 1.3: vk_api=1.2 runs the 1.2 way on a newer device */
    u32 driver_id;         /* VkDriverId: whose driver runs, which keeps a shader cache of its own (pipeline.c) */
    char driver_name[256]; /* its own name for itself (VkPhysicalDeviceDriverProperties) */
    /* the driver takes every import's pages again at each submission (uma.c's vk_uma_imports_dear; the extension
       bans' off lines on VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT) */
    int imports_dear;
    /* the extension bans' line that holds for the constant buffers' windows on this driver, 0 for none (pipeline.c,
       cb_windows.h; maxPushConstantsSize) */
    u32 cb_windows_ban;
    /* the rings the CPU fills take cached host memory by default (cmd.c's stage_cached; the extension bans' prefer
       lines on VK_MEMORY_PROPERTY_HOST_CACHED_BIT) */
    int stage_cached;
    /* a fragment input is the driver's own interpolation: no varying pass (render.c's draw_varying; the extension
       bans' prefer lines on Location) */
    int host_varying;
    u64 shader_generation; /* shader instruction invalidations, separate from memory epochs */
    int has_descriptor_buffers;
    /* VK_KHR_copy_memory_indirect with device addresses: many buffer copies in one command, from a list the GPU reads
       (owned.c's reads of GPU-owned results) */
    int has_copy_indirect;
    int has_inplace_loads; /* block linear loads read GPU results by device address (vk_bl_move_src) */
    int has_descriptor_heaps;
    /* the draws that fell back from heaps (render.c's retry), by the recording slot (VK_RC_SLOTS). vk_heaps() reads it */
    u8 heaps_off[1];
    int cb_address; /* the vk_cb_address setting: with heaps, constant buffers by address (vk_cb_addr_mask) */
    int has_descriptor_heap_support; /* enabled device feature, retained during a draw's buffer fallback */
    VkPhysicalDeviceDescriptorBufferPropertiesEXT descriptor_props;
    VkPhysicalDeviceDescriptorHeapPropertiesEXT descriptor_heap_props;
    VkPipelineLayout cs_playout;
    VkDescriptorSetLayout cs_dslayout;
    VkDevice dev;
    /* compute is a second queue of the graphics family, or of a compute-only family, when the device has one; else
       it is the graphics queue itself */
    u32 gfx_family, compute_family;
    VkQueue gfx, compute;
    u32 gfx_queues; /* the queues made of the graphics family (2 when compute is the second) */
    /* Vulkan Video's decode queue, of a family of its own (~0u without one), made when the vulkan_video setting asks
       for it (experimental), and the codecs it decodes of H.264 and AV1 (VK_VIDEO_CODEC_OPERATION_DECODE_*), each with
       its extension enabled: FFmpeg's Vulkan decoder decodes on it (vk/nvdec.c), told of the device by the extensions
       and features enabled */
    u32 video_family;
    VkVideoCodecOperationFlagsKHR video_codecs;
    const char* dev_ext[SNX_VK_CHOICE_EXTENSIONS]; /* as common/gpu/vk/device.c made the device */
    u32 dev_ext_n;
    VkPhysicalDeviceFeatures2 feat2; /* feat, with the 1.1 to 1.3 features enabled chained (to 1.2 on a 1.2 device) */
    VkPhysicalDeviceVulkan11Features feat11;
    VkPhysicalDeviceVulkan12Features feat12;
    VkPhysicalDeviceVulkan13Features feat13; /* on a 1.2 device, what its extensions enabled of these */
    /* swapchain */
    VkSwapchainKHR swapchain;
    VkExtent2D sc_extent;
    int sc_win_w, sc_win_h; /* the window size it was made for (sc_extent: that as the surface takes it) */
    int sc_srgb;            /* its format is sRGB: what presented frames in sRGB formats are blitted to */
    u32 sc_space;           /* what its images take (gpu/hdr_output.h): SNX_HDR_SPACE_SRGB unless it was made for a
                               game's HDR frames, whose values the present's pass then writes as they are */
    u32 sc_made;            /* the swapchains made so far: what one was given (its HDR metadata) is the next one's
                               to be given again */
    VkFormat sc_format;     /* its images' format, which the on-screen controls draw to (gpu/vk/ui.c) */
    int sc_vsync;  /* the vsync setting it was made for (1: FIFO; 0 is FIFO too on a surface with nothing else) */
    int sc_turned; /* upright on a display held another way: Android calls each present suboptimal for it */
    int sc_lost;   /* the last create found the surface lost: show() has it made anew */
    int sc_clock;  /* how display.c learns when its presents are displayed (VkClock) */
    /* its presents can be held until a time (display.c's targets, CLOCK_MONOTONIC): with VK_CLOCK_WAIT2 in the time
       domain sc_time_domain, the present stage sc_time_stage's own clock (0 for CLOCK_MONOTONIC itself) */
    int sc_hold;
    u64 sc_time_domain;
    u32 sc_time_stage;
    u32 sc_count;
    /* taken around the swapchain's externally synchronized calls, on the GPU thread (its acquire, create and destroy,
       under vk_lock), the recording thread (its presents, record.c) and display.c's (its present waits) */
    PMutex sc_lock;
    VkImage sc_images[VK_SC_MAX];
    VkSemaphore sc_done[VK_SC_MAX]; /* per swapchain image: rendering into it finished, it can be presented */
    /* optional features that were enabled */
    VkPhysicalDeviceFeatures feat;
    int has_divisor;    /* VK_EXT_vertex_attribute_divisor: instance divisors above 1 */
    int astc_bc7_could; /* the GPU samples BCn but not ASTC: astc_textures=2 holds its ASTC textures as BC7 */
    /* the images ran short of memory (surface.c's trim): with bcn_astc's Auto the BC1 textures made from now on are
       ETC2 RGB8A1, half ASTC 4x4's bytes (format.c). A texture keeps the format it was made with, so ETC2 takes
       ASTC's place as textures are evicted and loaded again */
    int bc1_tight;
    /* shaderIntegerDotProduct is on and the GPU says its packed unsigned one is accelerated: astc_bc7.comp's builds
       that use it (astc.c's bc7_pipe) */
    int bc7_dot;
    /* the block formats the device samples, whether turned on or not (vk_blocks_want): VK_BLOCKS_* bits */
    u32 blocks_have;
    /* ASTC held as BC7 is encoded as each texture loads, with no RGBA8 image before it: astc_textures=2 (texture.c's
       tex_create) */
    int astc_at_load;
    /* VK_EXT_vertex_input_dynamic_state in effect (vertex_input.h's choice): each draw sets its vertex layout, which
       pipelines leave out of their keys */
    int vertex_input_dynamic;
    int has_dynamic_stride; /* a binding's stride is dynamic state, which MoltenVK refuses: a pipeline holds it then */
    /* a test's: linked pipelines are never optimized, so every draw binds the link (pipeline.c) */
    int gpl_hold;
    /* 1 (a test sets 0): no pipeline names the formats a vertex program fetches (PipeKey.vs_fetch
       stays zero), so the program takes them from each draw's record */
    int fetch_unnamed;
    /* per pipeline, exact zero/default components for out-of-range vertex fetches: only where device-wide
       robustBufferAccess2 (robust_buffer2) does not already give them */
    int has_vertex_robustness2;
    /* VK_EXT_robustness2's features in effect (device.c): buffer reads past the bound range are zero and writes there
       dropped, image reads out of bounds are zero (an alpha of 1 where the format has none), and descriptors may be
       null. A uniform range is checked in steps of robust_ubo_align bytes (vk_cb_range), a storage range in
       robust_ssbo_align (vk_sb_round) */
    int robust_buffer2, robust_image2, null_descriptor;
    u32 robust_ubo_align, robust_ssbo_align;
    /* VK_EXT_depth_clip_enable in use: depth clipping and clamping each as the console sets them (PipeKey.depth_clip) */
    int has_depth_clip_enable;
    /* VK_EXT_depth_clamp_control in use: a clamped depth stays in the viewport's clip range (SET_VIEWPORT_CLIP_MIN_Z,
       MAX_Z), as the console clamps it, not in the transform's, every draw pipeline with the range as dynamic state */
    int has_depth_clamp_range;
    int has_calibrated_host;    /* VK_EXT_calibrated_timestamps with CLOCK_MONOTONIC_RAW: the GPU's clock goes next to
                                the client's, one driver call (gpuprof.c's calibration) */
    int has_portability;        /* a portability driver (MoltenVK): the device lists VK_KHR_portability_subset */
    int has_xfb;                /* VK_EXT_transform_feedback (without it, g_spirv_translate.xfb_stores) */
    int has_mixed_samples;      /* VK_NV_framebuffer_mixed_samples: coverage at more samples than color storage */
    /* VK_NV_device_diagnostic_checkpoints, enabled with vk_checkpoints=1 where the device has it: the draw or dispatch a
       GPU fault hangs on (record.c's vk_checkpoint_dump). has_checkpoints below is checkpoints.c's markers, on it too */
    int has_nv_checkpoints;
    int has_nv_diag_config; /* VK_NV_device_diagnostics_config, with vk_checkpoints=1 */
    int has_fault; /* VK_EXT_device_fault: the GPU's own report of a fault, at a lost device */
    int has_coverage_to_color, has_post_depth_coverage;
    VkSampleLocationCaps sample_locations;
    VkAdvancedBlendCaps advanced_blend_caps;
    int has_fragment_interlock; /* ordered pixel storage-image read/modify/write */
    int has_sample_interlock;
    int has_geometry_streams;
    int geometry_streams_lines_triangles;
    u32 image_slots[5], buffer_image_slots[5]; /* descriptor capacity by shader stage, after the pipeline-wide limit */
    int has_border_color;       /* VK_EXT_custom_border_color */
    /* VK_EXT_image_view_min_lod: a view sampled no finer than a level, as a texture too big for the device's memory
       is (texture.c resident_floor) */
    int has_view_min_lod;
    u32 border_color_max;       /* maxCustomBorderColorSamplers: past it, samplers take the nearest built-in color */
    int has_mirror_clamp;       /* samplerMirrorClampToEdge: VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE */
    /* filterMinmaxImageComponentMapping: a min/max sampler reads a view of any swizzle. Without it the view's r must
       be the identity, and the other components are poison */
    int has_minmax_swizzle;
    int has_shader_draw_parameters; /* shaders take an instance's ID from BaseInstance (spirv_translate.c) */
    int has_draw_indirect_count;    /* drawIndirectCount: an indirect draw's count from the GPU's memory */
    u64 alloc_cap;                  /* the most one device memory allocation may be (memory.c): it comes down when
                                       the driver gives less at once (vk_alloc_cap_lower) */
    u64 max_buffer_size;            /* the biggest buffer the device makes (maintenance4's maxBufferSize) */
    int sparse; /* sparseBinding on the graphics queue: images bigger than alloc_cap are bound in pieces */
    /* sparse residency of 2D or 3D images too, what isn't bound reading as zeros: a texture with holes in its mapping
       has memory only where it is mapped (memory.c vk_resident_shape says for which) */
    int resident;
    /* VK_EXT_attachment_feedback_loop_layout: a draw samples a color target it renders to in place (gpu/vk/render.c),
       with the loop enabled per draw by dynamic state (VK_EXT_attachment_feedback_loop_dynamic_state) or else by a
       pipeline flag, and ordered within the pass by a barrier there (dynamicRenderingLocalRead) or else by beginning
       the pass again */
    int has_feedback, has_feedback_dynamic, has_local_read;
    /* VK_KHR_unified_image_layouts: GENERAL serves each use as well as its own layout, so the renderer keeps its images
       in GENERAL (VK_LAYOUT), and a read after a read of another kind takes no layout change */
    int has_unified_layouts;
    /* the features of the texture table (table.c) that an SM86 game asked of the device: partially bound sets, sampled
       image updates after bind and while unused descriptors are pending, and arrays indexed by a uniform value */
    int has_table_features;
    /* bufferDeviceAddress and shaderInt64 for an SM86 game: global memory by device address (ShCaps.gbuf_address)
       may be on, and the buffers its bindings come from get device addresses */
    int has_gbuf_address;
    /* the vk_cb_bda setting where the device has bufferDeviceAddress and 64-bit integers: the buffers a constant
       buffer can be in get device addresses, and vk_pipeline_init decides with the other caps (ShCaps.cb_bda) */
    int cb_bda;
    int feedback_mode; /* VK_FEEDBACK_*: how a draw reads a color target it writes, at its own pixel (device.c) */
    /* VK_EXT_conditional_rendering: a render enable comparing a samples-passed count not known yet with zero
       predicates its draws on the GPU (gpu/vk/query.c) instead of waiting for the count */
    int has_cond_render;
    /* VK_EXT_provoking_vertex's provokingVertexLast: flat inputs take a primitive's last vertex, as the 3D engine's
       PROVOKING_VERTEX (0x5A1) can ask */
    int has_provoking_last;
    /* VK_EXT_mesh_shader's meshShader (and taskShader for has_task), with a required subgroup size of 32 in full
       subgroups for both stages: an Ounce's mesh draws (render.c). mesh_stages: the stage bits that the sets and the
       push constants of the graphics pipelines' layouts add for them (VK_PUSH_STAGES), 0 without */
    int has_mesh, has_task;
    /* the compute-task path (sm86.h's sm86_mesh_task_cap): a mesh draw with a task program runs the task program as a
       compute dispatch and draws the mesh program with no task stage, where the native task+mesh gang is not safe on
       this device (device.c's mesh_choose, vk_mesh_path) */
    int mesh_task_compute;
    /* compute pipelines can ask for subgroups of 32 (subgroupSizeControl and computeFullSubgroups, 32 within the
       sizes and compute among requiredSubgroupSizeStages): those of the programs that use other lanes' values do
       (compute.c's cs_make) */
    int has_cs_warp32;
    /* the way an SM86 HMMA takes off the matrix unit by the device's rules (shader_hmma_rule), which hmma_mode's Auto
       keeps where its bench cannot run (hmma_pick.c) */
    int hmma_rule;
    VkShaderStageFlags mesh_stages;
    u32 mesh_groups_max; /* the most workgroups a mesh draw launches: maxTaskWorkGroupCount[0], with maxMesh...'s */
    /* maxMeshOutputMemorySize and the granules that sm86_mesh_output_bytes counts vertices and primitives in */
    u32 mesh_output_bytes_max, mesh_vertex_granule, mesh_primitive_granule;
    /* VK_KHR_fragment_shader_barycentric's fragmentShaderBarycentric: a fragment program reads its inputs' values at
       the triangle's three vertices (render.c's draw_varying, the per-vertex pass) */
    int has_barycentric;
    /* VK_EXT_primitive_topology_list_restart: the guest's restart index restarts lists as it does strips (render.c),
       and patch lists with its patch list feature */
    int has_list_restart, has_patch_list_restart;
    /* VK_EXT_legacy_vertex_attributes' legacyVertexAttributes, with the vertex layout as dynamic state: an attribute is
       read at any byte, so a stream whose stride isn't a multiple of its components is bound as it is (render.c) */
    int has_legacy_vertex;
    /* VK_EXT_dynamic_rendering_unused_attachments' dynamicRenderingUnusedAttachments: a pipeline's color format is
       UNDEFINED at a target its draws write nothing to, whatever the pass has there (vk_pipe_unwritten_targets) */
    int has_unused_attachments;
    /* VK_EXT_conservative_rasterization: conservative rasterization (CONSERVATIVE_RASTER, 0x452), dilated by at most
       conservative_extra pixels (maxExtraPrimitiveOverestimationSize) */
    int has_conservative;
    int has_depth_range_unrestricted; /* raw D32F copies retain every imported bit */
    u32 gvk_nonuniform; /* enabled buffer descriptor indexing features (GVK_SPIRV_*) */
    int gvk_host_sets; /* host-only descriptor pools on (VK_EXT_mutable_descriptor_type): gvk's twin sets */
    float conservative_extra;
    /* how an Ounce's shading rate image lowers the rate of its draws (shading_rate.c): VK_VRS_NV with
       VK_NV_shading_rate_image, VK_VRS_KHR with the attachment of VK_KHR_fragment_shading_rate, VK_VRS_NONE (each
       pixel shaded) without either. vrs_texel: the pixels that one texel of the device's rate image covers */
    int vrs;
    VkExtent2D vrs_texel;
    u8 conservative_said; /* the dilations whose cut the log has said (a bit a quarter pixel): each once */
    /* VK_EXT_graphics_pipeline_library with fast linking (pipeline_parts.h's vk_gpl_choose): a new pipeline links
       parts of its shaders that compile once, and an optimized one is made after it (pipeline.c) */
    int has_gpl;
    /* Vulkan 1.3's pipelineCreationCacheControl: a pipeline made from the pipeline cache alone, or not at all
       (VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT, pipeline.c's gpl_cached) */
    int has_cache_control;
    /* vkCreatePipelineCache is off on this driver (extension_bans.txt): pipelines are made with VK_NULL_HANDLE */
    int no_pipeline_cache;
    /* VK_KHR_pipeline_executable_properties, on only for the pipeline_stats setting (pipeline_stats.c) */
    int has_exec_stats;
    /* VK_EXT_shader_object (shader_objects.c): draws bind shaders, and the device's binaries are of this uuid and
       version, as a file of them keeps them between runs */
    int has_shader_objects;
    u8 so_binary_uuid[VK_UUID_SIZE];
    u32 so_binary_version;
    u32 dyn_pr; /* VK_DYN_PR_*: the pre-rasterization state those pipelines take as dynamic state */
    /* the three blend members of VK_EXT_extended_dynamic_state3 (enable, equation, write mask): a draw's pipeline
       takes its blending as dynamic state (PIPE_BLEND_DYNAMIC), set by the draw (render.c), so one pipeline serves
       every blend its programs are drawn with */
    int dyn_blend;
    /* VK_KHR_index_type_uint8 (or the EXT before it): 8-bit index buffers bound as they are */
    int has_index8;
    /* VK_KHR_present_id and VK_KHR_present_wait: presents carry ids, and display.c learns when each is displayed */
    int has_present_wait;
    /* VK_KHR_present_id2, VK_KHR_present_wait2 and VK_EXT_present_timing's presentAtAbsoluteTime (with
       VK_KHR_get_surface_capabilities2): a present can be held until a time, on a surface that says so (sc_hold) */
    int has_present_timing;
    /* VK_NV_low_latency2, for its lowLatencyBoost on each swapchain: gpu_pstate holds an NVIDIA GPU's clocks with it
       (common/gpu/vk/gpu_pstate.h) */
    int has_low_latency2;
    int has_calibrated_mono; /* CLOCK_MONOTONIC among the calibrateable time domains */
    /* QueryPerformanceCounter among them (Windows), VK_EXT_calibrated_timestamps on for it: plat_ns's clock, which the
       GPU profile's idle times are put on there (gpuprof.c) */
    int has_calibrated_qpc;
    int has_surface_caps2;   /* the instance's VK_KHR_get_surface_capabilities2, which present timing is asked by */
    /* VK_EXT_swapchain_colorspace (the instance's) and VK_EXT_hdr_metadata (the device's): an HDR10 swapchain, and
       the light level its metadata names */
    int has_swapchain_colorspace;
    int has_hdr_metadata;
    /* A game is told the display is HDR, and its HDR frames get a swapchain of their own space: the hdr_game setting
       with both extensions on a surface that lists both HDR spaces (hdr_swapchain.h vk_hdr_display), as the last
       vk_swapchain_create found it. Atomic: the display session's thread reads it */
    _Atomic int hdr_display;
    u32 gfx_timestamp_bits;  /* the graphics queue family's timestampValidBits: 0 where it writes no timestamps */
    u32 compute_timestamp_bits; /* the compute queue family's (astc.c's stream times its encodes there) */
    int has_host_query_reset; /* Vulkan 1.2's hostQueryReset, on: stamp.c resets its timestamps from the host */
    /* VK_EXT_memory_budget: the driver tells each heap's use and budget (devmem.c reads them, and guesses without) */
    int has_budget;
    /* VK_EXT_pageable_device_local_memory with VK_EXT_memory_priority: where the GPU's own memory is short, the driver
       moves memory of a low priority to system memory first. devmem.c keeps its own use under the driver's budget, so
       this occurs when the budget falls: other programs or the desktop take video memory. devmem.c gives each block
       the priority of what it holds (vk_devmem_priority) */
    int has_pageable;
    int has_checkpoints; /* vk_checkpoints=1 on a driver that has them (checkpoints.c) */
    /* VK_GOOGLE_display_timing, enabled without present waits (Android): presents carry ids and times to be shown at,
       and the swapchain tells when each was */
    int has_display_timing;
    /* the device's memory (uma.c): VK_MEM_*, and how guest buffers reach it, VK_MEM_PATH_* (the vk_memory setting) */
    int mem_model, mem_path;
    char start_failure[1024]; /* why vk_init found no device it runs on, with each device's Vulkan version */
} VkState;
enum { VK_MEM_SMALL_BAR, VK_MEM_REBAR, VK_MEM_UMA };
enum { VK_MEM_PATH_COPY, VK_MEM_PATH_UMA };
enum { VK_VRS_NONE, VK_VRS_NV, VK_VRS_KHR }; /* VkState.vrs */
extern VkState g_vk;
/* The layout of an image for a use, VK_IMAGE_LAYOUT_<name>: GENERAL with unified image layouts. Each layout the
   renderer names for its own images goes through this, so an image's barriers, attachments and descriptors agree.
   Images that other code writes descriptors or barriers for keep their own layouts: FFmpeg's decoded frames (nvdec.c)
   and FSR 2's inputs (upscale.c). Feedback loops keep ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT, and present PRESENT_SRC */
#define VK_LAYOUT(name) (g_vk.has_unified_layouts ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_##name)

/* the swapchain's display clock (sc_clock): none; present ids and waits; their second versions, which a swapchain made
   for VK_EXT_present_timing takes; VK_GOOGLE_display_timing's past presentation timings */
typedef enum { VK_CLOCK_NONE, VK_CLOCK_WAIT, VK_CLOCK_WAIT2, VK_CLOCK_GOOGLE } VkClock;

/* device.c */
int vk_init(void);
/* why vk_init found no device it runs on, with each device's Vulkan version; "" when it did not say */
const char* vk_start_failure(void);
/* why a swapchain could not be made, into out: the device, its driver ("" for its driver) and r with its number */
void vk_swapchain_failure(char* out, size_t size, const char* device, const char* driver, VkResult r);
/* how many of the extensions a Vulkan 1.2 device runs the renderer with (1.3's, device.c) e lacks, their names in out
   (size bytes, may be 0) comma separated */
u32 vk_1_2_missing(const SnxVkExtensions* e, char* out, size_t size);
/* on a Vulkan 1.1 device, what the 1.2 way takes there: a timeline semaphore and the driver's identity, which 1.2
   made core, and those; how many e lacks, named in out the same way */
u32 vk_1_1_missing(const SnxVkExtensions* e, char* out, size_t size);
/* the vk_api setting's text as the most Vulkan version the renderer takes, *cap (0 for auto, the device's up to 1.3):
   1, or 0 with why (n bytes) naming the value and the ones it takes */
int vk_api_setting(const char* text, u32* cap, char* why, size_t n);
/* (re)creates the swapchain at the window's size, of a kind: 8 bits a channel in a UNORM format, or in an sRGB one
   where the surface has one, or for a game's HDR10 or scRGB frames where hdr_display holds (else the UNORM one, said
   in the log), with the present mode the vsync setting asks for, recorded in sc_vsync (show() makes a new one when the
   setting moves). 0 while the window has no area (minimized) or its surface can't be queried, the old swapchain
   staying, or when the create failed: then there is none. A lost surface sets sc_lost; the next present tries again */
enum { VK_SC_UNORM, VK_SC_SRGB, VK_SC_PQ, VK_SC_SCRGB };
int vk_swapchain_create(int kind);
int vk_surface_recreate(void);
/* Renderer.release_window, for a fatal error's screen (sdl3.c): 1 when the swapchain and the surface are gone, 0 when a
   thread holding the renderer, a queue or the swapchain did not let go in time, and the window stays as it is */
int vk_window_release(void);
/* logs a failed call with where it happened; evaluates to 1 on success */
#define VK_OK(call) vk_ok_((call), #call, __FILE__, __LINE__)
int vk_ok_(VkResult r, const char* what, const char* file, int line);
/* messages the validation layer's debug messenger logged (0 without vk_validation): a test that enables the layer
   holds a path to zero more of them */
extern u32 g_vk_validation_messages;
/* The renderer's lock, reentrant on the thread that holds it. The outermost vk_unlock, once the lock is let go,
   signals the event slots this thread's syncpoint releases under it reached (vk_release_events): that takes nvdrv's
   nvev_lk and the kernel's lock, so a hold that performs releases is never let go under either */
void vk_lock(void);
void vk_unlock(void);
int vk_trylock(void);    /* vk_lock unless another thread holds it: 1 when taken */
u32 vk_lock_owner(void); /* the thread (plat_tid) holding vk_lock, 0 when none */
void vk_lock_log(void);  /* the contended waits since the last report, by where the holder took it */
int vk_lock_held(void);  /* this thread holds vk_lock */
/* The outermost hold kept past its end, as if let go and taken again at once: what the outermost vk_unlock does
   before it lets go is done, and the lock stays this thread's. 0 when it can't be kept, and nothing is done: a hold
   inside another, a thread that waits for the lock, or events that vk_release_events must signal with no lock held.
   The caller then lets go with vk_unlock */
int vk_lock_keep(void);
void vk_rec_release(void);
int vk_query_open(void); /* a samples-passed query segment is open (query.c) */
struct Surf;
/* a surface's layout */
VkImageLayout vk_surf_layout(const struct Surf* s);
/* the slot of the per-draw memos this thread uses (render.c's RC_SLOTS): always 0 */
#define VK_RC_SLOTS 1
extern _Thread_local u32 g_vk_slot; /* render.c's t_rc */
static inline u32 vk_render_slot(void) { return g_vk_slot; }
static_assert(sizeof g_vk.heaps_off == VK_RC_SLOTS, "a heaps_off for each recording slot");
/* whether this thread's draw records with descriptor heaps */
static inline int vk_heaps(void) { return g_vk.has_descriptor_heaps && !g_vk.heaps_off[g_vk_slot]; }
/* Lets go of vk_lock for work that needs nothing it guards, when this thread holds it once (an outer hold can't be let
   go of here): 1 when it let go. vk_lock_resume(that) takes it again. What the hold saw before can have changed when
   the work ends */
int vk_lock_pause(void);
void vk_lock_resume(int paused);

/* memory.c. vk_mem_init once the device exists, before the allocator (devmem.c keeps its blocks within the cap):
   sparse_queue is whether the graphics queue's family can bind sparse memory */
void vk_mem_init(int sparse_queue);
/* an image with its memory: one allocation in mem, or, past g_vk.alloc_cap, pieces (mem stays VK_NULL_HANDLE).
   0 on failure. Destroyed with vk_image_destroy (vk_defer_image does that), never vk_devmem_image_destroy */
int vk_image_create(const VkImageCreateInfo* ii, VkImage* img, DevMem* mem);
/* the same, entered in the byte ledger under owner (ledger.h's VK_OWN_*; vk_image_create's are VK_OWN_IMAGE_OTHER),
   with the result of the call that failed in res (VK_ERROR_OUT_OF_DEVICE_MEMORY: no memory for it) */
int vk_image_create_r(const VkImageCreateInfo* ii, VkImage* img, DevMem* mem, u32 owner, VkResult* res);
void vk_image_destroy(VkImage img, DevMem mem);
/* An image with memory only where it is bound, what isn't reading as zeros (g_vk.resident). vk_resident_shape: how the
   device would bind an image made as ii that way (the texels of its blocks, its first level in the mip tail, its mip
   tails), 0 when it can't. vk_image_create_resident: such an image, of that shape (which it is refused without), with
   none bound; destroyed with vk_image_destroy. Its blocks, each a page, go layer by layer, in a layer level by level
   up to the mip tail, in a level x first, then y, then z; after them its mip tails, each a page bound whole.
   vk_image_resident binds memory to its pages whose want[] is set and releases it from the others (n: all of them),
   after the work recorded before, which it submits; the commands recorded after it see the new bindings, and the
   memory released goes once the GPU is done with it. A page that got memory has its want[] made 2: its texels are
   undefined until they are loaded. keys (NULL for none): a number for each page that says what its texels show, 0
   for a page like no other. Where the device binds memory to more than one place of an image, the pages with one key
   are bound to the same memory: a page that joins one has that memory's texels (its want[] stays 1), what is loaded
   into one is in all of them, and a page whose key changed is bound again. *bytes gets the memory bound, each
   allocation once. 0 when memory ran out: the pages that got memory are bound, the others as they were */
typedef struct {
    VkExtent3D block; /* the texels of a block */
    u32 tail_first;   /* the first level in the mip tail, the image's levels when there is none */
    u32 tails;        /* mip tails: 0, 1 for all the layers, or one a layer */
} VkResidentShape;
int vk_resident_shape(const VkImageCreateInfo* ii, VkResidentShape* s);
int vk_image_create_resident(const VkImageCreateInfo* ii, const VkResidentShape* s, VkImage* img);
int vk_image_resident(VkImage img, u8* want, const u64* keys, u32 n, u64* bytes);
/* pages first to first + n of such an image all have memory */
int vk_image_resident_has(VkImage img, u32 first, u32 n);
/* the bytes such a bind allocates: what the budget must have room for before it */
u64 vk_image_resident_need(VkImage img, const u8* want, const u64* keys, u32 n);
/* the sparse binds made since the last submission, to the graphics queue in one batch before it (cmd.c's submit). 1
   when the submission has to wait for one, which *wait then holds */
int vk_sparse_flush(VkSemaphoreSubmitInfo* wait);
/* the sparse binds a present, and the submissions that waited for one (vk_sparse_flush): the counters for the
   "submitted, not started" idle of the GPU profile, reset by gpuprof.c's report */
extern u64 g_vk_sparse_binds, g_vk_sparse_waits;
/* one range of a sparse buffer bound to memory (or, bind's memory VK_NULL_HANDLE, let go of) in the same batch as
   the images' binds: it goes to the queue ahead of the next submission, which waits for it, so nothing waits for a
   fence. gone: the memory the range had (VK_NULL_HANDLE none), size bytes, freed once the batch is done. readers:
   work submitted before may still read the range, and the batch waits for it. The batch's number, 0 when there is no
   memory for a batch */
u64 vk_buffer_sparse_bind(VkBuffer buf, const VkSparseMemoryBind* bind, DevMem gone, u64 size, int readers);
/* readers of a bind: VK_BIND_GFX, the work the graphics queue has been given may read the range. VK_BIND_MOVE, a
   defrag's move: the compute queue's work too, as a dispatch reads the buffer cache's buffers in place */
#define VK_BIND_GFX  1
#define VK_BIND_MOVE 3
/* img has binds in a batch that hasn't gone to the queue yet, which goes ahead of the next submission */
int vk_sparse_unissued(VkImage img);
/* Sparse residency (memory.c), for a texture that guest memory maps only in part. vk_sparse_supported: the device
   makes an image of ii's format, type and usage with sparse residency. vk_image_create_sparse: such an image, with no
   memory bound yet (destroyed by vk_image_destroy with no allocation). 0 when the device can't, or when the image is
   too small to save memory.
   Its sparse blocks are in the order of VkSparseShape: layer by layer, in a layer level by level up to the mip tail,
   in a level slice by slice, row by row, left to right. vk_image_sparse_bind binds memory to the blocks whose bit is
   set in bits (block b: bit b & 7 of bits[b >> 3]) and to the mip tail, which is bound always. It releases the memory
   of the other blocks. It gives -1 when memory ran out (nothing changed), 0 when nothing had to change, 1 when the
   binds changed, with the bytes bound now in *bytes. keys (NULL for none): a number for each block that says what
   its texels show, 0 for a block like no other. Blocks with one key bind the same memory where the device allows it
   (sparseResidencyAliased), so what is copied to one is in all of them, and a block whose key changed is bound
   again. vk_image_sparse_need: the bytes that such a bind adds.
   vk_image_sparse_bound: a block of the level's texel rows y0 to y1 and slices z0 to z1 has memory (all: each block
   has), or the level is in the mip tail */
#define VK_SPARSE_LEVELS 16
typedef struct {
    VkExtent3D gran;                 /* a sparse block, in texels */
    u32 layers, levels, tail_first;  /* tail_first: the mip tail's first level, levels when there is none */
    u32 per_layer;                   /* the blocks of a layer */
    u32 first[VK_SPARSE_LEVELS + 1]; /* level l's first block in its layer */
    u32 bx[VK_SPARSE_LEVELS], by[VK_SPARSE_LEVELS], bz[VK_SPARSE_LEVELS]; /* level l's blocks across, down, deep */
} VkSparseShape;
int vk_sparse_supported(const VkImageCreateInfo* ii);
int vk_image_create_sparse(const VkImageCreateInfo* ii, VkImage* img);
/* the same from min bytes of memory, where vk_image_create_sparse takes 4 MiB (texture.c's shed textures) */
int vk_image_create_sparse_min(const VkImageCreateInfo* ii, VkImage* img, u64 min);
const VkSparseShape* vk_image_sparse_shape(VkImage img); /* NULL for an image without sparse residency */
int vk_image_sparse_bind(VkImage img, const u8* bits, const u64* keys, u64* bytes);
u64 vk_image_sparse_need(VkImage img, const u8* bits, const u64* keys);
int vk_image_sparse_bound(VkImage img, u32 layer, u32 level, u32 y0, u32 y1, u32 z0, u32 z1, int all);
/* the blocks the binds after it give memory take system memory (system 1, texture.c's levels moved out of the GPU's
   memory) or the GPU's (0, as made); a mip tail takes the GPU's always. vk_image_sparse_level_bytes: the bytes of the
   blocks of its levels before `levels`, every layer */
void vk_image_sparse_place(VkImage img, int system);
/* Blocks that move when their device memory block is emptied (devmem.h). vk_image_sparse_mover: the allocations of
   img's blocks and mip tails have mover as their owner, which vk_devmem_moving gives back; NULL: none moves
   (vk_defer_image sets it). vk_image_sparse_move_begin: for allocation a of img, the regions whose texels it holds
   (*n of them, max at most: one of the blocks it holds, as all of them show its texels, or a mip tail's levels) and
   new memory in a block that is there (DevMemWant.existing): 1 with *to, 0 when no run holds it, -1 when a is not one
   of img's allocations now or has more regions. The owner copies the regions' texels out and submits that;
   vk_image_sparse_move_end binds a's blocks or tail to `to` in the batch, which waits for that work, and frees a
   after it, and the owner copies the texels back in after the batch. It gives 0 when a is gone meanwhile: `to` is
   freed and nothing moved. A move not ended frees `to` (vk_devmem_free). Each region holds 64 KiB of texels at most,
   and a move has VK_SPARSE_MOVE_REGIONS at most: a mip tail with more gets no owner */
#define VK_SPARSE_MOVE_REGIONS 16u
/* the most memory of a block, a brick or a mip tail that moves: each region's texels fit in a slot of this many bytes
   of the defrag's scratch (texture.c). One with more memory gets no owner */
#define VK_SPARSE_MOVE_BYTES (64u << 10)
void vk_image_sparse_mover(VkImage img, void* mover);
int vk_image_sparse_move_begin(VkImage img, DevMem a, DevMem* to, VkSparseImageMemoryBind* regions, u32 max,
                               u32* n);
int vk_image_sparse_move_end(VkImage img, DevMem a, DevMem to);
/* the sparse binds waiting in the batch go to the queue now: a batch binds a range once, and a move's binds go after
   them */
void vk_sparse_batch_flush(void);
/* the last sparse batch that the GPU did, and until batch is done (given to the queue first if it is still in the
   batch that collects the binds): 0 when the device was lost. A bind that goes to the queue directly
   (vk_host_bind_sparse) over a range that a batch still to come unbinds must wait for that batch */
u64 vk_sparse_batch_done(void);
int vk_sparse_batch_wait(u64 batch);
u64 vk_image_sparse_level_bytes(VkImage img, u32 levels);
void vk_sparse_stats(u64* binds, u64* bind_ns); /* statistics: sparse binds, and the host's wait for them */
/* statistics: the blocks and mip tails with memory now of an image of either kind above, 0 for another image */
u32 vk_image_bound_blocks(VkImage img);
/* and the allocations those are bound to: fewer where blocks that show the same bytes share one */
u32 vk_image_bound_memory(VkImage img);
/* ledger.h: vk_mem_track and vk_mem_untrack enter each allocation in the byte ledger under its owner */
/* uma.c: the device's memory model, and guest memory that the GPU reads in place (vk_memory) */
/* before the device is made: the extension to enable, VK_UMA_WITH_* (VK_EXT_external_memory_host, Android's
   VK_ANDROID_external_memory_android_hardware_buffer, or VK_KHR_external_memory_fd with VK_EXT_external_memory_dma_buf
   for Linux's udmabuf). has_dmabuf: the device has those two */
enum { VK_UMA_WITH_NONE, VK_UMA_WITH_HOST, VK_UMA_WITH_AHB, VK_UMA_WITH_DMABUF };
int vk_uma_choose(int has_import, int has_ahb, int has_placed, int has_dmabuf);
/* what vk_uma_choose takes for vk_memory want (0 auto, 1 copy, 2 UMA) and uma_memory how (0 auto, 1 imported only, 2
   moved only) on a device of model VK_MEM_*, where guest memory can move into dma-bufs (has_dmabuf) and the driver's
   imports cost each submission (dear): VK_UMA_WITH_* */
int vk_uma_way(int want, int how, int model, int has_import, int has_ahb, int has_dmabuf, int dear, int host_discrete,
               int capture);
void vk_uma_init(void); /* after it */
int vk_uma(void);       /* guest ranges are read in place where they can be */
#define vk_uma_fast() (g_vk.mem_path == VK_MEM_PATH_UMA)
int vk_uma_get(u64 gva, u64 len, u64 align, VkBuffer* buf, u64* off);
/* 1 where the driver takes every import's pages again at each submission (amdgpu's user pointers): an import costs
   every submission, and vertices, indices and constant buffers are copied instead (buffer.c) */
int vk_uma_imports_dear(void);
u64 vk_uma_bound(void); /* the submit that last read guest memory in place */
int vk_uma_storage_copied(void); /* read-only storage is copied as vertices are where imports are dear (uma.c) */
int vk_uma_through_dmabuf(void);  /* guest memory reaches the GPU through dma-bufs (uma.c) */
void vk_uma_frame(void);
void vk_uma_forget_all(void);
/* tests: the imports the table takes, n of them, or 0 for its own number */
void vk_uma_table_max(u32 n);
void vk_uma_owning(u64 cpu, u64 size);        /* that guest memory becomes GPU-owned next, trapped (vk_own_publish) */
void vk_uma_mapping_begin(u64 cpu, u64 size); /* mem.c changes that guest memory next (size ~0: all) */
void vk_uma_mapping_end(void);                /* they changed: before anything else is submitted */
void vk_uma_before_write(u64 gva, u64 len);
/* a run of the runtime's writes under one hold of vk_lock begins (1) or ends (0): front_write keeps the pages it found
   needing no wait for the run (release.c) */
void vk_uma_front_batch(int on);   /* the runtime writes GPU range [gva, gva + len) next (vk_lock held) */
/* Storage and transform feedback written in place: [gva, gva + len) bound where it is for a draw or dispatch to write,
   the write pending once the draw is recorded (vk_uma_writes_commit) until its submit is done. 0 when it is copied out
   as a pending result instead (buffer.c). vk_lock held */
int vk_uma_write(u64 gva, u64 len, u64 align, int ordered, VkBuffer* buf, u64* off);
/* the front end's storage barriers for the writes in place (order): one asked for, which the next write over the
   pages read or written since gets; one recorded from all commands, which orders all of them */
void vk_uma_order_request(void);
void vk_uma_ordered(void);
u64 vk_uma_barrier_count(void); /* the barriers order recorded, for the tests */
/* why a write in place was refused, for the statistics every 600 presents: a result of the renderer pending over the
   range, bytes the GPU owns, a compute result pending, a storage image not published, a queued release (buffer.c's
   checks before vk_uma_write), and vk_uma_write's own: not one run of guest memory, the draw's table full, bytes the
   runtime wrote (front), no import holding it at the alignment */
enum {
    VK_UMA_REFUSED_RESULT,
    VK_UMA_REFUSED_OWNED,
    VK_UMA_REFUSED_COMPUTE,
    VK_UMA_REFUSED_IMAGE,
    VK_UMA_REFUSED_RELEASE,
    VK_UMA_REFUSED_RUN,
    VK_UMA_REFUSED_FULL,
    VK_UMA_REFUSED_FRONT,
    VK_UMA_REFUSED_REGION,
    VK_UMA_REFUSED_N
};
void vk_uma_refused(int why);
void vk_uma_writes_commit(void);                         /* the draw or dispatch was recorded */
/* the compute program whose writes vk_uma_writes_commit takes next, 0 for a draw's (compute.c sets it around the
   commit); vk_uma_read_soon(prog): a CPU reader waited for its writes while they were unsubmitted, and one waited for
   a write of it in the last 600 presents, so its dispatches go to the GPU at once */
void vk_uma_writer(u64 prog);
int vk_uma_read_soon(u64 prog);
void vk_uma_writes_abort(void);                          /* it wasn't */
/* An aliasing draw's group of storage bindings bound in place (buffer.c's alias_in_place), vk_lock held: the writes in
   place of the draw so far (mark), and those after it undone when the group goes to the atlas after all; no wait in
   imp_get while no_wait is on; a count that moves at each region made or gone; the one region over guest memory
   [cpu, cpu + len), made with no wait: 1 with its buffer and cpu's offset in it, 0 for none, -1 when it would need a
   wait */
u32 vk_uma_prep_mark(void);
void vk_uma_writes_rollback(u32 mark);
void vk_uma_no_wait(int on);
u64 vk_uma_regions(void);
int vk_uma_cover(u64 cpu, u64 len, VkBuffer* buf, u64* off);
void vk_uma_frame_done(u64 frame);                      /* that submit is done: its in-place writes are in memory */
void vk_uma_host_barrier(VkCommandBuffer cb, u64 frame); /* at that submit's end: its writes visible to the host */
int vk_uma_pending(u64 gva, u64 len);                    /* an in-place write is pending over GPU range [gva, +len) */
int vk_uma_pending_cpu(u64 cpu, u64 len);                /* the same by guest address */
/* GPU range [gva, gva + len) read where it is in a region, at an offset that is a multiple of align, with no
   other check: no page of it has newer bytes elsewhere (blk), and the barrier and the stamps of a read in place are
   recorded. 1 with the region's buffer and offset; 0 for buffer.c's chain (vk_lock held) */
int vk_uma_read(u64 gva, u64 len, u64 align, VkBuffer* buf, u64* off);
/* What a read in place was given, for a draw's slot that keeps it (render.c's draw_slots): the guest address of its
   first byte, and its region with the region's generations then */
typedef struct {
    u64 cpu, gen, bgen;
    u32 rid;
} VkUmaHold;
int vk_uma_read_at(u64 gva, u64 len, u64 align, VkBuffer* buf, u64* off, VkUmaHold* h);
/* vk_uma_read_at of a range whose guest address the caller has, of the mappings as they are now (a front end's
   translation at the bind, DsBindings.cpu): no walk of the GMMU */
int vk_uma_read_cpu_at(u64 cpu, u64 len, u64 align, VkBuffer* buf, u64* off, VkUmaHold* h);
/* whether what the read of len bytes that h names gave holds past a move of vk_uma_region_clock: its region the same,
   and no page of the range with a blk bit (a newer copy elsewhere). h takes the region's new blk generation */
int vk_uma_hold_check(VkUmaHold* h, u64 len);
/* moves when a region is made or goes, or a page of one gains a blk bit: a kept read asks vk_uma_hold_check then */
u64 vk_uma_region_clock(void);
u64 vk_uma_barrier_no(void); /* moves at each barrier that orders reads and writes in place */
/* the stamps of a kept read of len bytes that h names made again, as vk_uma_read makes them: the region's use by the
   submission being recorded, the read for later writes in place, and the barrier after a write in place over its
   pages. 0 where the region changed or no import or chunk holds it now: the read is looked up again */
int vk_uma_restamp(VkUmaHold* h, u64 len);
/* The clock of the events that end every read in place that a draw's slot keeps (render.c's draw_slots): a change of
   the GPU's mappings. 0 while a region that went is still left (the fast path refuses then): no slot holds. A kept
   read also asks vk_uma_hold_check after a move of vk_uma_region_clock, and vk_uma_restamp after a new submission, a
   barrier or a write in place over its pages (vk_lock held) */
u64 vk_uma_slot_clock(void);
/* a write in place reached a page of guest memory [cpu, cpu + len) since the last barrier: a read there needs one */
int vk_uma_written_since_barrier(u64 cpu, u64 len);
/* draw_slots' counts since the start (render.c's SLOT_*: constant buffers kept, read in place, inline, looked up; tables
   taken whole, the same as the last, staged; slots found wrong; vertex streams and index buffers kept, read in place,
   looked up; read-only storage kept, read in place, looked up), for the tests */
void vk_render_slot_counts(u64 n[40]);
/* rows of vk_render_slot_counts the tests read */
enum { VK_SLOT_N_TEST_WRONG = 7, VK_SLOT_N_TEST_SEAL_KEPT = 25, VK_SLOT_N_TEST_MIRROR = 38 };
/* a slot of the tests read in place (draw_slots=2's): 2 where it held, 1 where it was read again, 0 where it is not read
   in place (vk_lock held) */
int vk_render_slot_probe(u64 gva, u64 len, VkBuffer* buf, u64* off);
/* the same by guest CPU address, for a range that a load or a copy reads once (owned.c): no memo, and the fast path's
   counts left alone. ordered 0 for a read recorded ahead of the submission's work (vk_cmd_upload), where no write in
   place is pending over the range: no barrier then */
int vk_uma_read_cpu(u64 cpu, u64 len, u64 align, int ordered, VkBuffer* buf, u64* off);
void vk_uma_fast_counts(u64* hits, u64* blk); /* the fast path's reads bound, and those a blk page sent to the chain */
/* the questions about the pages read or written in place (order's, the hazard count's, front_write's) that walked the
   tables of the pages in no region, since the last statistics: for the tests */
u64 vk_uma_old_walks(void);
/* draw_state_check=1, for a read the fast path bound at buf, off: uma.c's own reason the old chain would not have,
   NULL for none; a difference found (counted, and said in the log), and their count */
const char* vk_uma_read_differs(u64 gva, u64 len, VkBuffer buf, u64 off);
/* the same, with the buffer cache's own reasons first (a pending result, the mirror's writes, a storage image, a queued
   release, bytes the GPU owns): what draw_state_check=1 asks of a read in place that no draw makes (buffer.c) */
const char* vk_buf_fast_why(u64 gva, u64 len, VkBuffer buf, u64 off);
/* a draw's read-only storage buffer of its own size (render.c), at align: read in place where it can be, else copied
   as vertices are (buffer.c) */
int vk_buf_get_storage(u64 gva, u64 len, u64 align, VkBuffer* buf, u64* off);
/* the draws' read-only storage lookups since the last statistics line: [0] their count, [1] their bytes, by how they
   were bound: in place, a pending result, else copied because a copy was asked for, imports are dear, the fast path
   refused them, or there is no unified memory */
enum { VK_SREAD_IN_PLACE, VK_SREAD_PENDING, VK_SREAD_ASKED, VK_SREAD_DEAR, VK_SREAD_REFUSED, VK_SREAD_OFF, VK_SREAD_N };
void vk_buf_storage_counts(u64 counts[2][VK_SREAD_N]);
void vk_buf_storage_in_place(u64 len); /* one bound in place by its slot (render.c), counted the same */
void vk_uma_check_diff(const char* what, u64 gva, u64 len);
u64 vk_uma_check_diffs(void);
/* the writes in place added so far, which the page model leaves out of vk_buf_adds and g_pend_any.adds (but not out
   of g_pend_any's pages): a cache that adds it looks again for a result over its bytes */
u64 vk_uma_writes(void);
/* the waits for a submit with an in-place write since the last statistics line (every 600 presents): a test tells by a
   change in it that a read waited, where a write the GPU finished meanwhile is no longer pending either */
u64 vk_uma_out_waits(void);
/* the runtime's CPU is about to read [gva, gva + len): the in-place writes pending there are done first (gmem_need's
   hook), unless the calling thread copies them on the GPU (vk_uma_gpu_reads) */
void vk_uma_mem_need(u64 gva, u64 len);
void vk_uma_mem_need_cpu(u64 cpu, u64 len); /* the same by guest address, whichever thread */
void vk_uma_gpu_reads(int on);
/* the import that guest memory [cpu, cpu + len) is written in place in, while a write there is pending: a GPU copy from
   it reads the write, after it (vk_lock held) */
int vk_uma_copy_pending(u64 cpu, u64 len, VkBuffer* buf, u64* off);
/* An engine's result (src at off) over guest memory [cpu, cpu + len) that an import holds already: copied there on the
   GPU in stream order, a write in place pending until its submit is done, with no trap and the import kept
   (vk_own_publish). 0 elsewhere: then it is published GPU-owned, as without UMA. vk_lock held */
int vk_uma_publish(u64 cpu, u64 len, VkBuffer src, u64 off);
int vk_uma_held(u64 cpu, u64 len); /* one import holds guest memory [cpu, cpu + len) now (vk_lock held) */
/* dma-buf regions (udmabuf) hold all of guest memory [cpu, cpu + len) now, one or more of them side by side, and no
   placed chunk is there (vk_lock held). The driver pinned their pages when it imported them and leaves the CPU's
   page table alone, so a trap of the CPU's mapping there leaves the GPU's pages as they are. An import of guest
   memory where it is (a host pointer) is not one: amdgpu takes its pages again at each submission */
int vk_uma_region_held(u64 cpu, u64 len);
/* why no region holds guest memory [cpu, cpu + len), for the log's counts: unified memory is off, or a region holds it,
   or the windows it touches meet placed memory, have a trapped page, have pages not mapped or that can't move, are
   over the cap of a region, or are a span the driver refused; else nothing stops a region there, which no read in
   place has made yet (vk_lock held) */
enum {
    VK_UMA_NONE_OFF,
    VK_UMA_NONE_HELD,
    VK_UMA_NONE_PLACED,
    VK_UMA_NONE_TRAPPED,
    VK_UMA_NONE_UNMOVABLE,
    VK_UMA_NONE_CAP,
    VK_UMA_NONE_FAILED,
    VK_UMA_NONE_UNASKED,
    VK_UMA_NONE_N
};
int vk_uma_none_why(u64 cpu, u64 len);
/* the first part of guest memory [cpu, cpu + len): up to where the import holding cpu ends (*held 1), or up to where
   the next import begins when none holds cpu (*held 0). 0 where it can't tell (no unified memory, placed memory).
   vk_lock held */
u64 vk_uma_import_part(u64 cpu, u64 len, int* held);
int vk_uma_gpu_write(u64 cpu, u64 len, VkBuffer* buf, u64* off);
void vk_uma_gpu_wrote(u64 cpu, u64 len);
/* placed maps (uma.c): whether the device can map the heap's windows as GPU memory where they are; turning it on
   (returning what it was), which takes the windows the heap and physical memory commit whole from then on; and
   whether one chunk of it holds [cpu, cpu + len) (vk_lock held) */
int vk_uma_can_place(void);
int vk_uma_placed(int on);
int vk_uma_placed_at(u64 cpu, u64 len);
/* whether the device exports a chunk as a dma-buf (VK_KHR_external_memory_fd, VK_EXT_external_memory_dma_buf), told
   before it is made: a view of the heap (MapMemory's) then maps the chunk's pages again, else it is a copy */
void vk_uma_dmabuf(int has);
int vk_uma_can_view(void);
void vk_uma_settle(u64 ended);         /* a draw or dispatch begins: the ones before it recorded up to submit ended */
u32 vk_uma_imports(u64 cpu, u64 size); /* the imports the driver holds over guest memory [cpu, cpu + size) (vk_lock) */
/* the first import the driver holds over guest memory [cpu, end), on any thread: where it starts there, with where it
   ends in *hi (end at most); end for none. Write tracking leaves those pages alone */
u64 vk_uma_import_in(u64 cpu, u64 end, u64* hi);
/* guest memory moves into regions of buffers of their own (the migrate way) from now on, or with on 0 is imported
   where it is, the other way's imports let go first: 0 without guest memory in place. Tests run the migrate way off
   Android with memfd regions the driver imports as host memory (on 1) or as dma-bufs of udmabuf (on 2, 0 where
   vk_uma_can_dmabuf says it can't) (vk_lock) */
int vk_uma_migrate(int on);
int vk_uma_can_dmabuf(void);

/* The caches of textures, render targets and buffers are kept within the driver's budget for the heap images go to
   (VK_EXT_memory_budget, devmem.c; vk_budget_mb lowers it, for testing): past it the driver pages memory out,
   which took 160 ms frames and then the device in one game. Ages are kept in presents, and measured in time as well
   as presents, the frame rate being anything from 5 to 144 a second.
   vk_mem_use: that heap's use as the caches count it, and its budget. vk_mem_present: at each present, after
   g_vk_present moved. vk_present_before: the present before which an entry last used then has gone unused for at
   least ago_ns and at least `presents` presents (0: none has) */
void vk_mem_use(u64* usage, u64* budget);
/* what the frame rings may still take before the budget's headroom ends: UINT64_MAX without a live budget (memory.c) */
u64 vk_mem_staging_room(void);
/* the main heap's use as the driver counts it, the free space inside the renderer's blocks with it (vk_mem_use
   counts that space as room), less what frees release once their frames are done */
u64 vk_mem_heap_use(void);
int vk_mem_heap(void); /* that heap's index */
u64 vk_mem_budget_cap(u64 bytes); /* vk_budget_mb's cap set to bytes (0: none), the one it had back */
/* moves whenever the budget vk_mem_use gives can have moved since: the driver's budgets asked again
   (vk_devmem_fetches), the cap set, or on Android the system's budget measured again. vk_mem_use itself asks the
   driver after every 30 requests for device memory, so a budget kept by this lags those at most until the next ask */
u32 vk_mem_budget_gen(void);
/* that heap's use by this process and its budget as the driver tells them (VK_EXT_memory_budget), for the stats box;
   without the extension, *ours set: what the process took from the heap and the heap's size */
void vk_mem_driver_use(u64* usage, u64* budget, int* ours);
void vk_mem_present(void);
u32 vk_present_before(u64 ago_ns, u32 presents);

/* cmd.c */
void vk_cmd_init(void);
VkCommandBuffer vk_cmd(void); /* the current frame's command buffer, begun on first use */
extern VkCommandBuffer g_vk_rec_cb;
#define vk_cmd_fast() (g_vk_rec_cb ? g_vk_rec_cb : vk_cmd())
/* the calls of vk_cmd so far. Each command in the frame's command buffer comes after one of them: when the count and
   vk_submit_number did not change, no command was recorded there */
u64 vk_cmd_uses(void);
/* The current submission's upload command buffer, begun on first use: the submission runs it before the frame's
   (vk_cmd), and its copies before any command recorded there, the rendering pass open now and the draws before it
   too, so they need not end that pass. For copies whose sources were written before the submission and whose
   destinations nothing in it has used: the CPU's bytes in staging (flushed at the submit) into a new buffer, say. gpu:
   their sources are also what earlier submissions wrote on the GPU, which they wait for. The submission's commands
   wait for every copy recorded here */
VkCommandBuffer vk_cmd_upload(int gpu);
VkCommandBuffer vk_cmd_upload_recording(void); /* that command buffer while it is begun, else VK_NULL_HANDLE */
/* size bytes of the current frame's mapped staging memory (flushed when the frame is submitted), valid until
   that frame's work is done. NULL past g_vk.alloc_cap: a big upload stages in parts */
u8* vk_stage(u64 size, u64 align, VkBuffer* buf, u64* off);
u64 vk_stage_buffer_size(VkBuffer b); /* a ring chunk's size, 0 for another buffer */
/* the most a request to a frame ring takes out of a pooled chunk: a bigger one gets a pooled big buffer of its size
   class */
u64 vk_stage_chunk(void);
/* Streamed buffer snapshots in host RAM, with the same frame lifetime as vk_stage. */
u8* vk_stage_upload(u64 size, u64 align, VkBuffer* buf, u64* off);
/* as vk_stage_upload: out of this thread's part of the ring. page picks the part: 0 the thread's shared one, 1 to VK_UPLOAD_PAGES - 1 one of their
   own, which the copies of one constant bank take (render.c's cb_get_) */
#define VK_UPLOAD_PAGES (1 + DS_GFX_STAGES * DS_CBUFS + 3)
/* the parts of the texture words of the vertex and fragment stages (render.c's table_words) */
#define VK_UPLOAD_WORDS (1 + DS_GFX_STAGES * DS_CBUFS)
/* the part of the indirect records of runs of draws (render.c's draw runs) */
#define VK_UPLOAD_RUNS (VK_UPLOAD_WORDS + 2)
u8* vk_stage_upload_own(u64 size, u64 align, u32 page, VkBuffer* buf, u64* off);
/* whether off in buf is in this thread's part page of this frame (vk_stage_upload_own): 1 and the part's start in
   *start. A window that starts there holds every copy of the part, as a part is a window's 64 KiB */
int vk_stage_upload_part(u32 page, VkBuffer buf, u64 off, u64* start);
/* the host's writes to staging made visible to the GPU before a submission to another queue reads them */
void vk_stage_flush(void);
/* the waits a graphics submission takes at most (cmd.c's submit, record.c's copy of them): vk_submit_after's or the
   present's acquire, the compute batch's, the ASTC stream's and the sparse binds' */
#define VK_SUBMIT_WAITS 4
/* what is recorded goes to the GPU with no landing and no wait: the first half of the BC7 encoder's pace (astc.c),
   which can run in a draw's setup, as vk_submit_upload_wait can */
void vk_submit_pace(void);
/* a buffer's or an image's sharing for the graphics and the compute queue both, with no ownership transfers */
void vk_both_queues(VkSharingMode* mode, u32* count, const u32** families);
/* As vk_stage_upload, for bytes that only work recorded now reads: a copy, a dispatch or a draw recorded before the
   submission being recorded goes, or the one after it, or the ones that follow a vk_submit_split each. The memory
   is no frame's (cmd.c's stream): it is handed out again once that work is done, so nothing may keep the buffer and
   offset past it. With vk_stream_ring=0 it is vk_stage_upload */
u8* vk_stream_upload(u64 size, u64 align, VkBuffer* buf, u64* off);
/* One-use guest input: host staging for CPU-only bytes, output staging when GPU-owned or in-place writes cover it. */
u8* vk_stage_guest_input(u64 gva, u64 source_size, u64 bytes, VkBuffer* buf, u64* off);
/* GPU-written storage, device-local when host-visible memory and its budget allow;
   includes the allocation for invalidation after its frame fence. */
u8* vk_stage_output(u64 size, u64 align, VkBuffer* buf, u64* off, DevMem* mem);
/* Host-cached memory for the current frame's GPU -> host copies, read after its fence once invalidated. */
u8* vk_stage_back(u64 size, VkBuffer* buf, u64* off, DevMem* mem);
/* Device memory for the current frame's data that the GPU writes and reads itself, with the same lifetime as vk_stage:
   0 when none could be made */
int vk_stage_device_at(const char* file, int line, u64 size, u64 align, VkBuffer* buf, u64* off);
/* each call's bytes are counted for its call site, which the ring statistics list (vk_buffer_stats) */
#define vk_stage_device(size, align, buf, off) vk_stage_device_at(__FILE__, __LINE__, (size), (align), (buf), (off))
/* logs what each ring handed out since the last report, by where its memory is (vk_buffer_stats) */
void vk_stage_report(void);
/* ends and submits the commands recorded since the last submit, waiting for wait (at wait_stage) and signaling signal.
   The frame goes on: its staging, pools and deferred resources live until vk_frame_next and its slot's next use.
   Either semaphore may be VK_NULL_HANDLE */
void vk_submit(VkSemaphore wait, VkPipelineStageFlags2 wait_stage, VkSemaphore signal);
/* the commands recorded since the last submission submitted, when a command buffer is begun: what a change of an
   image's sparse binding has to follow (memory.c) */
void vk_submit_recorded(void);
/* the same, and waits for the GPU, landing nothing: an upload's own pace. upto: the submission to wait for (0: this
   one, all of the GPU's work). let_go: with vk_lock let go meanwhile where it can be (then 1), for an upload that holds
   nothing of the frame's slot across it, in a setup that starts again */
int vk_submit_upload_wait(int let_go, u64 upto);
int vk_upload_letting_go(void); /* vk_submit_upload_wait has let go of vk_lock (read under vk_lock) */
/* vk_cmd() returns without waiting: the frame slot is recording, or the GPU is done with its last use */
int vk_cmd_ready(void);
/* vk_checkpoints=1: what the GPU reached when the device was lost (checkpoints.c) */
enum {
    VK_CK_ASTC,
    VK_CK_BC7,
    VK_CK_COPY,
    VK_CK_STRIP_DONE,
    VK_CK_DESWIZZLE,
    VK_CK_CONVERT,
    VK_CK_DISPATCH,
    VK_CK_PASS,
    VK_CK_SUBMIT,
    VK_CK_KINDS
};
void vk_ck_init(void);
void vk_ck_(VkCommandBuffer cb, u32 kind, u32 a, u32 b, u32 c, u32 d);
void vk_ck_report(void); /* logs them, once: before the fatal error of a lost or stopped device */
#define vk_ck(cb, kind, a, b, c, d)                                                                                    \
    do {                                                                                                               \
        if (g_vk.has_checkpoints) vk_ck_((cb), (kind), (a), (b), (c), (d));                                            \
    } while (0)
/* the next submission waits for a timeline semaphore of someone else's (FFmpeg's picture's) at one value and signals
   it at another: whichever submit comes next takes them, so commands recorded from now on never run before the wait */
void vk_submit_after(VkSemaphore sem, u64 wait, u64 signal);
/* submits and waits until the GPU has done everything, and lands every result. The caller's file and line count the
   finishes it made, which the stats every 600 presents name (vk_finishes_log), by their number and their wait */
void vk_finish_at(const char* file, int line);
#define vk_finish() vk_finish_at(__FILE__, __LINE__)
/* vk_finish, letting go of vk_lock while it waits for the GPU when this thread holds it once, outside a landing or a
   recycling (vk_submit_upload_wait's rule): for a caller whose state other threads may change meanwhile, which lands
   what was submitted up to its own submission */
void vk_finish_letting_go_at(const char* file, int line);
#define vk_finish_letting_go() vk_finish_letting_go_at(__FILE__, __LINE__)
void vk_finishes_log(void);
/* this thread's reason for what a finish lands (a guest write, a read of guest memory, ...), for vk_finishes_log's
   sites: the renderer's hooks set it around the calls that land images, and surf_flush names it in its log line */
extern _Thread_local const char* g_vk_finish_who;
/* a save state's load (Renderer.reset): every surface, buffer and sample counter kept of the old guest memory goes */
void vk_surf_forget_all(void);
void vk_buf_forget_all(void);
void vk_query_forget_all(void);
u32 vk_rt_flush_all(void); /* a save: every render target's pixels written back where it can be, the count */
/* a save state's depth targets (surface.c): every live one's pixels into io, read back (0, or -1); a load's, kept for
   the targets the loaded game makes of the same place, format and size; and those dropped */
struct StateIo;
int vk_zt_save(struct StateIo* io);
int vk_zt_load(struct StateIo* io);
void vk_zt_forget(void);
extern u64 g_vk_finishes, g_vk_finish_ns; /* statistics: vk_finish calls and their wait (the GPU thread idles) */
void vk_frame_next(void);                 /* ends the frame (a present): the next records in the other slot */
void vk_frame_check(void); /* at the start of a draw or dispatch, between a copy's bands: ends a frame grown too big */
u64 vk_ring_bytes(void);                  /* the rings' memory: the slots' chunks and big buffers, the pool's */
u64 vk_ring_made(void);                   /* the rings' chunks and big buffers made since the start */
/* a buffer for GPU -> host copies: record the copy into it, vk_finish(), vk_readback_ready(), then read */
u8* vk_readback_buffer(u64 size, VkBuffer* buf);
void vk_readback_ready(void);
/* destroyed once the frame being recorded now is done (the GPU may still use them until then) */
void vk_defer_image(VkImage img, DevMem a, VkImageView v1, VkImageView v2);
void vk_defer_buffer(VkBuffer b, DevMem a);
void vk_defer_buffer_view(VkBufferView v);
/* bytes of device memory the resources just deferred release, and all deferred releases still to come: an evicted
   entry's memory counts as gone from when it is deferred (vk_mem_trim) */
void vk_defer_bytes(u64 bytes);
u64 vk_deferred_bytes(void);
/* bytes of this frame's vk_defer_bytes whose memory is in a block being emptied (devmem.c vk_devmem_moving): released
   there, where no request takes them, so a trim for an allocation does not count on them (surface.c vk_mem_trim) */
void vk_defer_moved(u64 bytes);
u64 vk_deferred_moved(void);
void vk_defer_call(void (*fn)(void*), void* arg); /* fn(arg) then */
/* the submission being recorded (a number that grows at every submit: what a submit may have changed, results landed,
   is checked against it), and the frame (grows at vk_frame_next: frame f's work is done once f + VK_FRAMES started) */
u64 vk_submit_number(void);
extern _Atomic u64 g_vk_gval, g_vk_frame_id;
extern u32 g_vk_cb_begun;
#define vk_submit_number_fast() (atomic_load_explicit(&g_vk_gval, memory_order_relaxed) + 1)
#define vk_frame_id_fast()      atomic_load_explicit(&g_vk_frame_id, memory_order_relaxed)
#define vk_cb_begun_fast()      g_vk_cb_begun
/* iOS takes the GPU from an app in the background: a submit then loses the device ("Insufficient Permission (to submit
   GPU work from background)"). Holds the caller until the app is shown again, or the game is leaving. Returns at once
   everywhere else */
void vk_wait_foreground(void);
u32 vk_cb_begun(void); /* command buffers begun so far: changes when a new one starts recording */
u32 vk_frame_recycles(void); /* frame slots recycled so far: a slot's previous use ended and its new one started */
u64 vk_submits(int why);     /* submissions so far whose reason is why (VK_SUB_*) */
u64 vk_frame_id(void);
/* the submission being recorded reads buffers in frame frame_id's rings: that frame's slot isn't reused until it is
   done. Only the frame before the current one can be held: older slots were reused already */
void vk_frame_hold(u64 frame_id);
u64 vk_last_submit(void);          /* the last submission's number, which its completion signals */
VkSemaphore vk_gfx_timeline(void); /* the timeline those numbers are values of: another queue can wait for one */
void vk_submit_progress(u64* submitted, u64* done); /* the last submission and the last done (any thread) */
void vk_submit_progress_raw(u64* submitted, u64* done); /* the same, with no stop on a lost device */
/* a lost device's stop: the fault and checkpoint reports, then fatal(msg). One thread reports, others wait for it */
[[noreturn]] void vk_lost_stop(const char* msg);
/* until the GPU has done that submission (any thread, without vk_lock). The caller's file and line name the wait in
   the stats at log=2 (vk_waits_log) */
void vk_wait_submit_at(u64 value, const char* file, int line);
#define vk_wait_submit(value) vk_wait_submit_at(value, __FILE__, __LINE__)
/* the same, under vk_lock: lets go of it while it waits, as vk_finish_letting_go does, for a caller whose state other
   threads may change meanwhile */
void vk_wait_submit_letting_go(u64 value);
/* The call sites that count something since the last stats (a site is its file's literal and a line): each table has
   one writer at a time. vk_site_add adds to the site's entry, and gives 0 once the table is full. vk_site_take gives
   the entry with the largest n (NULL for none) and zeroes its count, so each call gives the next one */
typedef struct {
    const char* file;
    int line;
    u64 n, ns;
} VkSite;
int vk_site_add(VkSite* t, u32 cap, const char* file, int line, u64 ns);
const VkSite* vk_site_take(VkSite* t, u32 cap, u64* n, u64* ns);
/* the GPU thread's blocking waits for the GPU (graphics, compute, an ownership readback) by call site, counted and
   logged with the stats at log=2 only. A vk_finish counts in vk_finishes_log's table alone */
void vk_wait_site(const char* file, int line, u64 ns);
void vk_waits_log(void);
/* until sem reaches value, in slices: a GPU whose semaphore stops moving for 15 s ends the run with its hang logged
   (cmd.c), where a wait for good froze the game */
void vk_wait_semaphore(VkSemaphore sem, u64 value);
/* A timeline semaphore of one path that the CPU waits for (a sparse bind, a granule of the mirror, a landing), in place
   of a fence for each submission: no fence to make, reset or destroy, and the wait is vk_wait_semaphore's. Each
   submission signals the next value, and a timeline's values must be signaled in increasing order. A queue does not
   promise that across its batches (sparse binds are not ordered against command buffers, nor batches in how they
   complete), so each timeline has one kind of batch on one queue, and one batch of it in flight at a time: its path
   holds a lock from vk_host_next to the end of vk_host_wait. The paths here hold vk_lock */
typedef struct {
    VkSemaphore sem; /* made at the first vk_host_next */
    u64 value;       /* the last value given */
} VkHostTimeline;
/* the value that the next submission signals on t->sem, 0 when the semaphore can't be made */
u64 vk_host_next(VkHostTimeline* t);
/* until t reaches value, as vk_wait_semaphore waits: 0 when the device was lost */
int vk_host_wait(const VkHostTimeline* t, u64 value);
/* bi's binds (with no semaphores of their own) on the graphics queue, signaling t, and waited for: 0 when the bind
   failed or the device was lost */
int vk_host_bind_sparse(VkHostTimeline* t, const VkBindSparseInfo* bi);
/* Flush recorded work without frame recycling or guest result callbacks, under
   vk_lock, before an ownership readback uses the graphics queue directly. */
void vk_submit_for_readback(void);
/* the same without waiting for the recording thread: the commands being recorded, if any, handed to it (vk_lock) */
void vk_submit_open(void);
/* the commands being recorded, if any, handed to the GPU as a submission of their own between two pieces of one long
   piece of work (astc.c's strips), so that no submission runs past the driver's job timeout. Nothing lands and the
   frame keeps its slot, so a draw's or a dispatch's setup can call it (they set themselves up again after a submit).
   The caller records the rest in the next vk_cmd, a new command buffer */
void vk_submit_split(void);
/* the same for a piece of a background encode, after a present's submission (astc.c), counted apart */
void vk_submit_background(void);
/* the renderer's ready (renderer.h): the GPU's work on the slot the next frame records in, waited for without vk_lock
   (none when this thread holds it) */
void vk_frame_ready(void);
void vk_land_through(u64 value); /* the results of the submissions up to value, done, into guest memory (vk_lock) */
void vk_barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkPipelineStageFlags2 src_stage,
                VkAccessFlags2 src_access, VkImageLayout from, VkPipelineStageFlags2 dst_stage,
                VkAccessFlags2 dst_access, VkImageLayout to);
/* a descriptor set from the current frame's pools, freed when the frame is reused */
VkDescriptorSet vk_desc_alloc(VkDescriptorSetLayout layout);
/* a pool for 1024 sets of the stage or compute layouts, array_sets of them with the texture arrays (vk_pool_sizes). A
   set a frame's pool can't hold goes to the frame's next pool, made for VK_POOL_ARRAY_SETS of them, or for
   VK_POOL_ARRAY_SETS_MORE when a set with the arrays is what didn't fit */
VkDescriptorPool vk_desc_pool_new(u32 array_sets);
/* vk_desc_pool_new's pool with flags (VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT for sets that last: record.c) */
VkDescriptorPool vk_desc_pool_make(u32 array_sets, VkDescriptorPoolCreateFlags flags);
#define VK_POOL_ARRAY_SETS             64
#define VK_POOL_ARRAY_SETS_MORE        256
#define VK_POOL_ARRAY_SETS_FOR(layout) (vk_dslayout_arrays(layout) ? VK_POOL_ARRAY_SETS_MORE : VK_POOL_ARRAY_SETS)
u32 vk_desc_pools(void);                 /* the pools that exist, made on any thread */
/* A frame slot's pools past the most that its last VK_DESC_POOL_USES uses took go, at its reset (vk_desc_pools_keep):
   a load's burst of sets made pools that its steady frames never reach again. Long, as making a pool again is a
   hitch: 18-32 ms for a frame's pool on Qualcomm's driver, and with 64 uses a game's steady frames made one again
   every few seconds */
#define VK_DESC_POOL_USES 512
void vk_desc_pools_keep(VkDescriptorPool* pools, int* npool, int* peak, u32* uses, int took);
void vk_desc_taken(VkDescriptorSetLayout layout, u32 n); /* n sets of layout taken from a frame's pools */
u64 vk_desc_array_sets(void);                            /* the sets of the arrays layouts taken so far */
int vk_dslayout_arrays(VkDescriptorSetLayout layout);    /* one of the stage layouts with the texture arrays */
int vk_binding_is_texture(u32 binding); /* a binding of the textures' own set with split sets */
u32 vk_texture_array_elements(void); /* each texture array's elements, 0 where the device takes none (pipeline.c) */
/* each heap's use and budget and the descriptor pools, as text for a line: any thread, also one that never calls
   Vulkan */
void vk_memory_text(char* out, size_t size);
u64 vk_memory_blocks(void);              /* the bytes of devmem.c's blocks in all heaps, any thread */
extern u32 g_vk_cur_slot;
u32 vk_frame_slot(void);                 /* the frame slot being recorded */
#define vk_frame_slot_fast() g_vk_cur_slot
u32 vk_frame_cbs(void);                  /* the command buffers the slot being recorded has */
/* A descriptor pool's sizes (VK_POOL_TYPES entries) for `sets` stage or auxiliary sets, array_sets of them with the
   texture arrays (gpu/vk/pipeline.c). The count of them the pool takes: the last, the dynamic uniform buffers
   (cb_dynamic.h), only where the layouts have some */
#define VK_POOL_TYPES 7 /* uniform/storage buffers, combined textures, storage images/texels, sampled images, dynamic */
u32 vk_pool_sizes(VkDescriptorPoolSize* sz, u32 sets, u32 array_sets);
extern u32 g_vk_buffer_image_slots; /* storage texel buffer bindings in a set, from SNX_VKB_IMGBUF */
VkDescriptorType
vk_cbuf_type(u32 slot); /* the descriptor type of a constant buffer slot (g_spirv_translate.uniform_cbufs) */
/* The constant buffer slots of a stage that descriptor heaps map by address (VK_DESCRIPTOR_MAPPING_SOURCE_INDIRECT_
   ADDRESS_EXT), with no descriptor: uniform buffers the shader reads only at constant offsets (cbuf_max under 64 KiB),
   whose binding then covers every byte it reads (render.c's stage_set_). An address has no range: a read at an offset
   from a register, which the translator doesn't bound, keeps the descriptor and its robust range. The pipeline's
   mappings (PipeKey.cb_addr) and the draw's table take the mask from the same ShaderInfo */
static inline u32 vk_cb_addr_mask(const ShaderInfo* si) {
    u32 m = 0;
    if (!vk_heaps() || !g_vk.cb_address) return 0;
    for (u32 b = si->cbuf_mask & 0x3FFFFu; b; b &= b - 1) {
        u32 i = snx_ctz32(b);
        if (si->cbuf_max[i] && si->cbuf_max[i] < 0x10000 && vk_cbuf_type(i) == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)
            m |= 1u << i;
    }
    return m;
}
/* A buffer image: the texels a buffer header describes, bound as a storage texel buffer over their copy. Raw loads
   and atomics view it as R32_UINT, as the console reads it for them whatever its format. Formatted loads and stores
   see the format itself, of the number type the program was keyed on (kind 0 float, 2 unsigned, 3 signed); unkeyed,
   a 32-bit float one is viewed as the integer format of the same bits, which register bits match. 0 for a header
   that isn't one, or a format this GPU can't load and store so */
typedef struct {
    u64 gva;
    u32 bytes;
    VkFormat fmt;
} VkBufImg;
int vk_buffer_image(const u32* tic, int kind, VkBufImg* out);
/* A buffer image slot whose header names no texture (vk_tic_names_none): one texel of zeros of its own, which the
   caller takes from staging or its arena and writes back nowhere, viewed by the slot's kind as a load reads zero in
   every component (RGBA32 float, unsigned or signed; an atomic's R32_UINT). gva 0 marks it */
void vk_null_buffer_image(int kind, VkBufImg* out);
/* the staging alignment that suits every use: uniform, storage, vertex and index buffers */
extern u64 g_vk_stage_align;
u64 vk_stage_align(void);
static inline u64 vk_stage_align_fast(void) { return g_vk_stage_align ? g_vk_stage_align : vk_stage_align(); }
u64 vk_hash(const void* p, u64 size);
void vk_hash128(const void* p, u64 size, u64 hash[2]);
u64 vk_hash_copy(void* dst, const void* src, u64 size); /* vk_hash(src, size), with src copied into dst on the way */
/* a hash of guest memory: all of it when small, else its ends and 62 samples between them */
u64 vk_sample_hash(u64 gva, u64 len);
/* frames presented: what the caches check memory against once a frame, beside the write epoch (vk_ww_epoch) */
extern u32 g_vk_present;

/* record.c: the frame's command buffer is recorded on a thread of its own. rec_Cmd* take vkCmd*'s arguments and
   record into that command buffer from the ring, or into any other one at once */
void vk_rec_init(void);
int vk_rec_threaded(void); /* the frame's commands go through the recording thread */
int vk_rec_ring(VkCommandBuffer cb); /* cb's commands go through that thread's ring (vk_lock) */
u64 vk_rec_behind(void);   /* bytes of commands handed to the recording thread and not recorded yet (any thread) */
u64 vk_rec_gfx_queued(void); /* the graphics timeline value of the last submission on the queue (any thread) */
/* the slots' command buffers grown in use, each after a wait for the recording thread (cmd.c vk_cmd; vk_lock) */
extern u64 g_vk_cb_grows_waited;
void vk_rec_begin(VkCommandBuffer cb); /* begins cb, the frame's command buffer from now on */
void vk_rec_begin_upload(VkCommandBuffer cb); /* begins cb, the submission's upload command buffer (vk_cmd_upload) */
/* ends and submits up (the upload command buffer, VK_NULL_HANDLE for none) and then cb with those semaphores (s[0]
   the graphics timeline's) */
void vk_rec_submit(VkCommandBuffer up, VkCommandBuffer cb, const VkSemaphoreSubmitInfo* w, u32 nw,
                   const VkSemaphoreSubmitInfo* s, u32 ns);
void vk_rec_sync(void);       /* until everything queued is recorded and submitted */
/* vk_rec_sync's wait, given up at until (plat_ns; VK_REC_FOREVER: never): 1 when the ring drained, 0 when it had not by
   then. The window's release for a fatal error waits this way (vk_window_release): an error or a crash on the
   recording thread stops it inside a packet for good, and the ring never drains */
#define VK_REC_FOREVER (~0ull)
int vk_rec_sync_until(u64 until);
/* Runs fn(arg) on the recording thread, after what the ring already holds, and returns when it has run. This is how a
   check puts a call where the fatal path calls from (submit_run): vk_rec_sync there must not wait for the thread it
   runs on (tests/vulkan_headless.c's check_recorder_self_sync). A call from the recording thread itself returns at
   once (vk_rec_sync), so fn would run after it: the caller is another thread */
void vk_rec_run(void (*fn)(void*), void* arg);
/* before submitting to or presenting on q outside the ring (vk_lock): the submissions the ring holds are on q first */
void vk_rec_queue(VkQueue q);
/* fn with a copy of size bytes of arg (a quarter of the ring at most), on the recording thread in order with the
   commands, submissions and presents queued around it (vk_lock); at once without that thread */
void vk_rec_call(void (*fn)(const void* arg), const void* arg, u64 size);
/* vkCmdCopyMemoryIndirectKHR: count copies listed at the device address range (g_vk.has_copy_indirect) */
void rec_CmdCopyMemoryIndirectKHR(VkCommandBuffer cb, const VkCopyMemoryIndirectInfoKHR* info);
/* Around every call on the graphics or the compute queue: a submit, a sparse bind, a present, a device wait. Vulkan
   requires a queue's calls to be externally synchronized, and they come from more than one thread: the recording
   thread submits and presents the frames and binds sparse memory (record.c, memory.c) without vk_lock, which the GPU
   thread holds while it submits compute. A leaf lock: taken with vk_lock held or not, never the other way */
void vk_queue_lock(VkQueue q);
int vk_queue_trylock(VkQueue q); /* vk_queue_lock unless another thread holds it: 1 when taken */
void vk_queue_unlock(VkQueue q);
/* presents image idx of sc once wait is signaled, in order after the submissions queued before it (vk_lock). The
   result is this present's without the recording thread, otherwise that of an earlier one which wasn't VK_SUCCESS,
   or VK_SUCCESS: a swapchain out of date shows a frame later */
/* id: the present's id (display.c's), 0 none; with sc_hold, target: not shown before then (CLOCK_MONOTONIC ns), 0 at
   once */
VkResult vk_rec_present(VkSwapchainKHR sc, u32 idx, VkSemaphore wait, u64 id, u64 target);
/* takes the queued presents' result that wasn't VK_SUCCESS, if any (after a drain: a new swapchain drops the old's) */
VkResult vk_rec_present_result(void);
/* a new descriptor set of layout with those writes, for commands of the frame's command buffer only: allocated and
   written on the recording thread, a stand-in handle until then (vk_lock) */
VkDescriptorSet vk_rec_new_set(VkDescriptorSetLayout layout, u32 n, const VkWriteDescriptorSet* w);
/* Descriptor sets that last from frame to frame, by the hash of their writes (render.c desc_set_cached): the
   renderer thread's alone, with the recording thread, for layouts with no texture arrays. _find gives the one an
   earlier draw made, whose objects are all still there, else VK_NULL_HANDLE. _make makes one, else VK_NULL_HANDLE:
   then a set of the frame's (vk_rec_new_set) */
VkDescriptorSet vk_rec_lasting_find(VkDescriptorSetLayout layout, const u64 hash[2]);
VkDescriptorSet vk_rec_lasting_make(VkDescriptorSetLayout layout, u32 n, const VkWriteDescriptorSet* w,
                                    const u64 hash[2]);
int vk_rec_lasting_info(VkDescriptorSet s, u64 h[2]);
int vk_rec_lasting_hold(VkDescriptorSet s, const u64 h[2]);
/* the counts of the sets that last since the last call: found again, made, ended by a forget, no free entry, and the
   finds that looked at the objects (one went since the entry's last look) */
void vk_rec_lasting_stats(u64 out[5]);
void vk_rec_frame_reset(u32 slot); /* the slot's new sets are done with: its pools are reset in order */
u32 vk_rec_frame_sets(u32 slot);   /* new sets made in the slot since its reset */
/* A run of draws that render.c holds back to record as one indirect draw (docs/dev/gpu-draw-path.md step
   5): set while one is pending. It is one for the ring, not one for each thread, as each thread that records holds
   vk_lock: the next command of any thread (a pass's end on another, a submit) records the run first (rec_run_end), so
   the run's draws keep their place. A thread's own run went into a command buffer that another had ended */
extern int g_draw_run;
/* the commands recorded into the ring so far, by the threads that hold vk_lock, other than a run's own draws and
   the ends and begins of occlusion query segments (t_rec_neutral, the thread's depth of calls whose commands
   change no binding). A continuation draw whose count is still the one after the draw before's draw command
   follows it with the draw before's pass, pipeline and sets still bound (render.c cont_pass_same): with no run
   between them, or after the draw before's run ended for a reset or report of the samples passed */
extern u64 g_rec_seq;
extern _Thread_local u32 t_rec_neutral;
void vk_draw_run_end(void);
static inline void rec_run_end(void) {
    if (!t_rec_neutral) g_rec_seq++;
    if (g_draw_run) vk_draw_run_end();
}
void rec_CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline pipe);
void rec_async_pass(VkCommandBuffer cb, int may_skip); /* async_pipelines may skip the next draws (render.c) */
void rec_CmdBindIndexBuffer(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, VkIndexType type);
void rec_CmdDraw(VkCommandBuffer cb, u32 count, u32 instances, u32 first, u32 first_instance);
void rec_CmdDrawIndexed(VkCommandBuffer cb, u32 count, u32 instances, u32 first, i32 vertex_offset, u32 first_instance);
void rec_CmdDrawMeshTasks(VkCommandBuffer cb, u32 groups); /* vkCmdDrawMeshTasksEXT(groups, 1, 1) */
/* vkCmdDrawMeshTasksIndirectEXT of the one record at off */
void rec_CmdDrawMeshTasksIndirect(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off);
/* the programs of the draws recorded next (the vertex or mesh program's hash, the fragment program's), which their
   checkpoints name in vk_checkpoint_dump */
void rec_draw_tag(u64 first, u64 second, u32 sources);
/* max draws of the arguments at buf + off, stride bytes apart (vkCmdDraw[Indexed]Indirect), or with count_buf, as
   many as the 32-bit count at count_buf + count_off says (their Count forms) */
void rec_CmdDrawIndirect(VkCommandBuffer cb, int indexed, VkBuffer buf, VkDeviceSize off, VkBuffer count_buf,
                         VkDeviceSize count_off, u32 max, u32 stride);
void rec_CmdDispatch(VkCommandBuffer cb, u32 x, u32 y, u32 z);
void rec_CmdSetCheckpointNV(VkCommandBuffer cb, const void* marker);
void rec_CmdDispatchIndirect(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off);
void rec_CmdDispatchKey(VkCommandBuffer cb, u32 x, u32 y, u32 z, u64 key, u64 addr); /* the game's: names the shader in a fault */
void rec_CmdDispatchIndirectKey(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, u64 key, u64 addr);
void rec_CmdFillBuffer(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, VkDeviceSize size, u32 data);
/* NV diagnostic checkpoints: a hang or device-lost names the last draw or dispatch the GPU reached (record.c sets one
   before each). Reads and logs both queues' checkpoint markers */
void vk_checkpoint_dump(const char* why);
void rec_CmdEndRendering(VkCommandBuffer cb);
void rec_CmdSetCullMode(VkCommandBuffer cb, VkCullModeFlags mode);
void rec_CmdSetFrontFace(VkCommandBuffer cb, VkFrontFace face);
void rec_CmdSetPrimitiveTopology(VkCommandBuffer cb, VkPrimitiveTopology topo);
void rec_CmdSetPrimitiveRestartEnable(VkCommandBuffer cb, VkBool32 on);
void rec_CmdSetRasterizerDiscardEnable(VkCommandBuffer cb, VkBool32 on);
void rec_CmdSetLineWidth(VkCommandBuffer cb, float width);
void rec_CmdSetDepthBiasEnable(VkCommandBuffer cb, VkBool32 on);
void rec_CmdSetDepthBias(VkCommandBuffer cb, float constant, float clamp, float slope);
void rec_CmdSetDepthTestEnable(VkCommandBuffer cb, VkBool32 on);
void rec_CmdSetDepthWriteEnable(VkCommandBuffer cb, VkBool32 on);
void rec_CmdSetDepthCompareOp(VkCommandBuffer cb, VkCompareOp op);
void rec_CmdSetDepthBoundsTestEnable(VkCommandBuffer cb, VkBool32 on);
void rec_CmdSetDepthBounds(VkCommandBuffer cb, float lo, float hi);
void rec_CmdSetStencilTestEnable(VkCommandBuffer cb, VkBool32 on);
void rec_CmdSetStencilOp(VkCommandBuffer cb, VkStencilFaceFlags face, VkStencilOp fail, VkStencilOp pass,
                         VkStencilOp depth_fail, VkCompareOp op);
void rec_CmdSetStencilReference(VkCommandBuffer cb, VkStencilFaceFlags face, u32 v);
void rec_CmdSetStencilCompareMask(VkCommandBuffer cb, VkStencilFaceFlags face, u32 v);
void rec_CmdSetStencilWriteMask(VkCommandBuffer cb, VkStencilFaceFlags face, u32 v);
void rec_CmdSetAttachmentFeedbackLoopEnableEXT(VkCommandBuffer cb, VkImageAspectFlags aspect);
/* the pre-rasterization state pipelines of libraries take as dynamic state (g_vk.dyn_pr) */
void rec_CmdSetPolygonModeEXT(VkCommandBuffer cb, VkPolygonMode mode);
void rec_CmdSetDepthClampEnableEXT(VkCommandBuffer cb, VkBool32 on);
void rec_CmdSetDepthClipEnableEXT(VkCommandBuffer cb, VkBool32 on);
void rec_CmdSetDepthClampRangeEXT(VkCommandBuffer cb, VkDepthClampModeEXT mode, const VkDepthClampRangeEXT* range);
void rec_CmdSetProvokingVertexModeEXT(VkCommandBuffer cb, VkProvokingVertexModeEXT mode);
void rec_CmdSetConservativeRasterizationModeEXT(VkCommandBuffer cb, VkConservativeRasterizationModeEXT mode);
void rec_CmdSetExtraPrimitiveOverestimationSizeEXT(VkCommandBuffer cb, float size);
void rec_CmdSetPatchControlPointsEXT(VkCommandBuffer cb, u32 points);
void rec_CmdSetDepthClipNegativeOneToOneEXT(VkCommandBuffer cb, VkBool32 on);
void rec_CmdResetQueryPool(VkCommandBuffer cb, VkQueryPool pool, u32 first, u32 count);
void rec_CmdWriteTimestamp2(VkCommandBuffer cb, VkPipelineStageFlags2 stage, VkQueryPool pool, u32 query);
void rec_CmdBeginQuery(VkCommandBuffer cb, VkQueryPool pool, u32 query, VkQueryControlFlags flags);
void rec_CmdEndQuery(VkCommandBuffer cb, VkQueryPool pool, u32 query);
/* vkCmdBeginConditionalRenderingEXT on the word at buf + off, flags its VkConditionalRenderingBeginInfoEXT's */
void rec_CmdBeginConditionalRenderingEXT(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off,
                                         VkConditionalRenderingFlagsEXT flags);
void rec_CmdEndConditionalRenderingEXT(VkCommandBuffer cb);
void rec_CmdCopyQueryPoolResults(VkCommandBuffer cb, VkQueryPool pool, u32 first, u32 count, VkBuffer dst,
                                 VkDeviceSize off, VkDeviceSize stride, VkQueryResultFlags flags);
void rec_CmdSetBlendConstants(VkCommandBuffer cb, const float c[4]);
/* data is host-order 32-bit words (every block the runtime pushes is), stored little-endian for the device */
void rec_CmdPushConstants(VkCommandBuffer cb, VkPipelineLayout layout, VkShaderStageFlags stages, u32 offset, u32 size,
                          const void* data);
void rec_CmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, u32 first, u32 n,
                               const VkDescriptorSet* sets, u32 ndyn, const u32* dyn);
/* descriptor sets bound so far (rec_CmdBindDescriptorSets): one bound for any pipeline unbinds the descriptor buffers
   the draws' sets are in (descriptors.c), so a draw after it binds them again */
u64 vk_rec_set_binds(void);
/* Runs of direct draws that one Vulkan call could take (record.c), counted with vk_draw_runs=1 since the start: the
   draws, and for each key the runs they fall in and the longest since the last log. Key 0: nothing recorded between
   two draws. Key 1: the index buffer's offset alone. Key 2: descriptors, push constants and vertex buffer offsets too */
#define VK_REC_RUN_KEYS 5
typedef struct {
    u64 draws, runs[VK_REC_RUN_KEYS], longest[VK_REC_RUN_KEYS];
} VkRecRuns;
void vk_rec_runs(VkRecRuns* runs);
void vk_rec_runs_log(void); /* the last 600 presents' in the log */
void rec_CmdBindVertexBuffers2(VkCommandBuffer cb, u32 first, u32 n, const VkBuffer* bufs, const VkDeviceSize* offs,
                               const VkDeviceSize* sizes, const VkDeviceSize* strides);
void rec_CmdBindVertexBuffers(VkCommandBuffer cb, u32 first, u32 n, const VkBuffer* bufs, const VkDeviceSize* offs);
void rec_CmdSetVertexInputEXT(VkCommandBuffer cb, u32 nb, const VkVertexInputBindingDescription2EXT* b, u32 na,
                              const VkVertexInputAttributeDescription2EXT* a);
void rec_CmdBindTransformFeedbackBuffersEXT(VkCommandBuffer cb, u32 first, u32 n, const VkBuffer* bufs,
                                            const VkDeviceSize* offs, const VkDeviceSize* sizes);
void rec_CmdBeginTransformFeedbackEXT(VkCommandBuffer cb, u32 first, u32 n, const VkBuffer* counters,
                                      const VkDeviceSize* offs);
void rec_CmdEndTransformFeedbackEXT(VkCommandBuffer cb, u32 first, u32 n, const VkBuffer* counters,
                                    const VkDeviceSize* offs);
void rec_CmdSetViewportWithCount(VkCommandBuffer cb, u32 n, const VkViewport* v);
void rec_CmdSetViewport(VkCommandBuffer cb, u32 first, u32 n, const VkViewport* v);
void rec_CmdSetScissorWithCount(VkCommandBuffer cb, u32 n, const VkRect2D* r);
void rec_CmdSetScissor(VkCommandBuffer cb, u32 first, u32 n, const VkRect2D* r);
void rec_CmdCopyBuffer(VkCommandBuffer cb, VkBuffer src, VkBuffer dst, u32 n, const VkBufferCopy* r);
void rec_CmdCopyImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, u32 n,
                      const VkImageCopy* r);
void rec_CmdBlitImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, u32 n,
                      const VkImageBlit* r, VkFilter filter);
void rec_CmdResolveImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, u32 n,
                         const VkImageResolve* r);
void rec_CmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer src, VkImage dst, VkImageLayout dl, u32 n,
                              const VkBufferImageCopy* r);
void rec_CmdCopyImageToBuffer(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkBuffer dst, u32 n,
                              const VkBufferImageCopy* r);
void rec_CmdClearColorImage(VkCommandBuffer cb, VkImage img, VkImageLayout l, const VkClearColorValue* c, u32 n,
                            const VkImageSubresourceRange* r);
void rec_CmdClearDepthStencilImage(VkCommandBuffer cb, VkImage img, VkImageLayout l, const VkClearDepthStencilValue* c,
                                   u32 n, const VkImageSubresourceRange* r);
void rec_CmdClearAttachments(VkCommandBuffer cb, u32 na, const VkClearAttachment* a, u32 nr, const VkClearRect* r);
void rec_CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo* d);
void rec_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo* ri);

/* format.c */
typedef struct {
    VkFormat vk;
    u8 bpp; /* bytes per pixel (per block for compressed formats) */
    u8 bw, bh;
    u8 depth, stencil, is_int;
    u8 raw;  /* guest memory holds exactly the Vulkan format's bytes: it can be copied both ways */
    u8 sint; /* signed integer (is_int) */
    u8 conv; /* textures: converted on upload (VKC_*), the Vulkan format is what it converts to */
    u8 bgra; /* stored B, G, R, A in memory: a texture header's swizzle swaps R and B */
} VkFmt;
enum {
    VKC_NONE,
    VKC_ASTC,
    VKC_RGBA4,
    VKC_RGB5A1,
    VKC_RGB32F,
    VKC_A5B5G5R1,
    VKC_D24S8,
    VKC_S8D24,
    VKC_D24X8,
    VKC_D32S8,
    /* ETC2 and EAC decoded where the GPU lacks textureCompressionETC2, in texconv's TC_ETC2_RGB to TC_EAC_RG_SNORM
       order */
    VKC_ETC2,
    VKC_ETC2_PTA,
    VKC_ETC2_RGBA,
    VKC_EAC_R,
    VKC_EAC_R_SNORM,
    VKC_EAC_RG,
    VKC_EAC_RG_SNORM,
    /* BC1 to BC7 decoded where the GPU lacks textureCompressionBC, in texconv's TC_BC1 to TC_BC7 order */
    VKC_BC1,
    VKC_BC2,
    VKC_BC3,
    VKC_BC4,
    VKC_BC4_SNORM,
    VKC_BC5,
    VKC_BC5_SNORM,
    VKC_BC6H_UF,
    VKC_BC6H_SF,
    VKC_BC7
};
VkFmt vk_rt_format(u32 fmt);
VkFmt vk_zt_format(u32 fmt);
VkFmt vk_tic_format(u32 w0, int srgb); /* bpp 0: not supported */
/* g_vk.blocks_have's bits */
enum { VK_BLOCKS_ASTC = 1, VK_BLOCKS_ETC2 = 2, VK_BLOCKS_BC = 4 };
/* the block formats' features to turn on of those the device has (have): BCn wherever it has them, ASTC LDR and ETC2
   where native_astc and native_etc2 ask as well */
void vk_blocks_want(const VkPhysicalDeviceFeatures* have, VkPhysicalDeviceFeatures* want);
/* the log's line for each family of block textures (ASTC, ETC2 and EAC, BCn): sampled as the games' blocks, encoded
   again on the GPU, or decoded, and into what; a warning where a setting asks for what the GPU lacks. Once the device
   is made and astc_textures chosen */
void vk_blocks_say(void);
/* the ASTC textures the GPU decodes are held as BC7: astc_textures's BC7 or BC7 at load (gpu/texture/astc_bc.h) */
int vk_astc_bc7(void);
/* the images ran short of memory, why said: g_vk.bc1_tight from now on (format.c). 1 when that changes what BC1
   textures become, which the log then says */
int vk_bc1_tight(const char* why);
/* the GPU's memory is under pressure (surface.c): its use at 90% of the budget or more, or it ran short in the last
   300 presents (an image found none, a trim found too little to free or left the caches past their budget). What
   texture_half_res and astc_lines_bc1's Auto go by */
int vk_mem_pressed(void);
/* the encoder BCn is encoded again as ASTC 4x4 with on a GPU of Vulkan vendor ID vendor (texconv.c's builds,
   texconv.glsl's SNX_ASTC_VENDOR): Arm's Mali (0x13B5) and Qualcomm's Adreno (0x5143) have one each
   (gpu/texture/astc_encode_arm.glsl, astc_encode_qcom.glsl), any other GPU the generic one (astc_encode.glsl) */
enum { VK_ASTC_ENC_GENERIC, VK_ASTC_ENC_ARM, VK_ASTC_ENC_QCOM };
static inline int vk_astc_encoder(u32 vendor) {
    return vendor == 0x13B5u ? VK_ASTC_ENC_ARM : vendor == 0x5143u ? VK_ASTC_ENC_QCOM : VK_ASTC_ENC_GENERIC;
}
/* vk_tic_format for a 3D image: ASTC and ETC2 blocks decoded where the device can't make 3D images of them */
VkFmt vk_tic_format_3d(u32 w0, int srgb);
/* The device and optimal-tiling format both support writes without a shader format. */
int vk_format_storage_write(VkFormat f);
/* whether a sampler may take the least or greatest of the texels its linear filter reads of f (min/max reduction) */
/* optimal-tiling images of format f can be color attachments, or depth attachments with depth */
int vk_format_attachable(VkFormat f, int depth);
int vk_format_minmax_filter(VkFormat f);
/* the header component (its swizzle's 2 R or 3 G) a depth and stencil texture format keeps its stencil in, 0 for none;
   and whether a header's first component is that one: a view of the stencil */
u32 vk_tic_stencil_component(u32 format);
int vk_tic_reads_stencil(const u32* tic);
/* sRGB and linear views of the same bytes: the twin of a color format, or the format itself when it has none */
VkFormat vk_srgb_as(VkFormat f, int srgb);
typedef struct {
    VkImageFormatListCreateInfo list;
    VkFormat f[3];
} VkViewFormats;
/* an image of a color format that has an sRGB twin is viewed as both, and as raw (not VK_FORMAT_UNDEFINED, the
   unsigned format of its texels' bytes, vk_raw_format): sets MUTABLE_FORMAT and chains the list of them to ii (vf has
   to live until the image is created) */
void vk_view_formats(VkImageCreateInfo* ii, VkViewFormats* vf, VkFormat raw);
/* the unsigned integer format whose texels are bpp bytes (1, 2, 4, 8 or 16): the same bytes as any color format of
   that size, which a view of it moves without converting them. VK_FORMAT_UNDEFINED for other sizes */
VkFormat vk_raw_format(u32 bpp);

/* gpu/vk/surface.c: a render target or a texture */
typedef struct {
    u64 key; /* view type | swizzle << 4 | format << 20 | stencil << 60 | single mip << 61 (vk_tex_view) */
    VkImageView v;
} SurfView;
/* the most levels a texture has: a texture header's count of them is 4 bits */
#define VK_TEX_MAX_LEVELS 16
typedef struct Surf {
    u64 gva;
    u32 w, h, layers, levels;
    u32 sw, sh;  /* the image's size: render targets are w x h times the resolution scale */
    u32 depth3d; /* 3D textures: depth (layers is 1) */
    u32 fkey;    /* render targets: guest format | 0x10000 for depth. Textures: TIC word 0's format bits (0x7FFFF), sRGB
                    in bit 31, raw (vk_tex_from_tic_raw) in bit 30 */
    VkFmt f;
    u32 bl, bh, bd, pitch; /* guest layout: block linear with block height 2^bh GOBs, or pitch linear */
    u32 tile_w;            /* a sparse texture's tile width (log2 GOBs): its levels at least a tile in size have rows
                              of whole tiles (the header's TILE_WIDTH_IN_GOBS) */
    u64 layer_size;        /* bytes from one layer to the next in guest memory */
    u64 rt_size;           /* a render target's guest bytes, all layers (its shape is fixed when it is made) */
    int is_rt;
    int storage_capable;  /* image was created with VK_IMAGE_USAGE_STORAGE_BIT */
    int sample_locations_compatible; /* depth image carries sample-location layout metadata */
    VkSampleLocations sample_locations;
    int volume;           /* render target layers use 3D block-linear memory rather than array strides */
    u8 msaa;              /* DS_MSAA_: a multisampled image's sample layout. w and h count its pixels, the guest's
                             memory its samples (w << ds_msaa_log2_x(msaa) by h << ds_msaa_log2_y(msaa) texels) */
    u8 ms_raw;            /* multisampled: its samples move to and from guest memory (gpu/vk/msaa.c) */
    VkImageViewType type; /* what it was created as */
    VkImage img;
    DevMem mem;
    VkImageView att;        /* level 0: the attachment */
    VkImageView att_linear; /* same storage without sRGB conversion */
    VkImageView present;    /* level 0's layer 0 as its bytes (its sRGB twin's UNORM), sampled: the window's present
                               (present_quad.c), made at its first */
    u32 present_serial;     /* that view's number among all made, which a set holding it is known by: unlike its
                               handle, never another view's */
    VkImageLayout layout;   /* the whole image is kept in one layout */
    VkPipelineStageFlags2 stage;
    VkAccessFlags2 access;
    /* the barriers at the writer (writer_barriers, surface.c vk_surf_written_flush): its place in the written list plus
       one (0 for none), and whether a batch of that list made its last write visible to every later read */
    u32 written_at;
    u8 written_batched;
    u64 last_used;
    u32 wgen;    /* render targets: bumped when drawn to */
    u32 takes;   /* textures: the drawn targets copied into it (texture.c mark_copied), for the texture events */
    /* Render targets as views of their textures (docs/dev/one-image.md, where the device has unified image layouts). A target that a
       texture hosts draws into a level and layers of the texture's image: img is the host's, it has no memory of its
       own (mem 0), and host_level and host_layer are where it is in that image. The host's state (layout, stage,
       access) is the image's, which vk_surf_use keeps for both. A texture's hosted list holds its targets, which it
       gives images of their own before its image goes (rt_unhost) */
    struct Surf* host;
    u32 host_level, host_layer;
    struct Surf* hosted;    /* textures: the first target hosted */
    struct Surf* host_next; /* render targets: the next target of the same host */
    u8 att_capable;         /* textures: the image has the attachment usage a hosted target needs */
    SnxVkRedraw redraw; /* render targets: drawn every frame, which async_pipelines asks (redraw.h) */
    u64 wseq;    /* when its image last changed, counted across surfaces: of two over the same bytes, the higher
                       holds them (vk_surf_wrote) */
    u64 discard_wseq; /* a render target discarded (vk_render_discard) at this wseq: its next pass loads it as
                         DONT_CARE while nothing wrote it since */
    u8 discarded;
    u32 drawn_at;  /* render targets: g_vk_present when last drawn to */
    u8 compared;   /* depth targets: a draw sampled it with a compare while shadows=0 (render.c shadow_map_sampled) */
    u32 compared_at; /* g_vk_present at the last such sample */
    u64 draw_wseq; /* render targets: wseq at its last draw or clear (vk_rt_drawn), 0 before one */
    int in_drawn;  /* in surface.c's list of drawn targets, entered at drawn_from */
    int take_seen; /* render targets: vk_rt_drawn_in gave it to a texture's search since its last write */
    /* the texture events: addr_gens_reads(ADDR_GENS_WRITE) at its last bump, and whether it had one. A draw into it
       bumps again only after a read since (ev_bump) */
    u32 ev_reads;
    u8 ev_bumped;
    int in_linear; /* a pitch-linear target in surface.c's list of those drawn since the last release */
    int in_bl;     /* a block linear target in surface.c's other list of those */
    u32 cpu_asked; /* the present, plus one, at which a CPU access last had it published (vk_rt_watch_hit): 0 never */
    u64 drawn_from;
    u64 draw_gw;    /* guest-memory generation at the first draw this present or since a full replacement */
    u64 draw_hash;  /* fallback guest-memory hash at that baseline */
    u32 draw_wseen; /* CPU write-tracking clock at that baseline, zero after a reload */
    /* the clock when guest memory last held the image (a load, a write-back) or the image last replaced all of it (a
       full clear or draw): zero when unknown. A write-back keeps the CPU's pages written since (surface.c cpu_newer) */
    u32 mem_wseen;
    int draw_has_hash;
    int feeds_tex; /* a texture asked for its pixels (vk_rt_drawn_fresh): without write tracking, its baselines are hashed */
    /* render targets: the two textures last copied from it (gpu/vk/texture.c), with its wgen and the texture's upload
       generation then, so two textures over one target don't copy it again on each other's binds */
    struct {
        struct Surf* t;
        u32 wgen, tgen;
    } copied[2];
    u32 mem_wgen; /* render targets: wgen when guest memory last held the same (written back or loaded) */
    u64 gw;       /* gpu_mem_generation() when it last matched guest memory or its unchanged range was checked */
    /* textures: views by type and swizzle, and the change check (gpu/vk/texture.c) */
    SurfView sv[6];
    int nsv;
    u64 size, hash, shash;
    int upload_valid; /* textures: every subresource was uploaded (a failed upload is retried) */
    int piecewise;    /* textures: holes in its mapping when made, loaded a piece at a time (texture.c tex_patch) */
    u32 checked, next_check, stable, tfull;
    u32 wseen;    /* write-tracking clock when it last matched memory */
    u32 ww_epoch; /* the write epoch (vk_ww_epoch) of its last check for CPU writes */
    /* textures: its last full check left it whole (texture.c tex_check_counted); the present of its last load of
       pieces plus one, and how many presents in a row had one (the log's counts) */
    u64 quiet;
    u64 q_gw;               /* its granules' generation at its last full check */
    u32 q_present, q_epoch; /* and the present and the write tracking epoch of that check */
    u32 patched, patch_run;
    /* copies of regions of this render target for texture headers or feedback draws, one per size, linked through next
       (gpu/vk/texture.c rt_crop) */
    struct Surf* crop;
    u32 crop_gen;
    u64 crop_epoch; /* a snapshot's g_vk_texture_epoch when it was last copied (vk_rt_snapshot) */
    /* a copy's (a crop or a snapshot): its target's wgen when it was copied, or after the last draw that sampled the
       copy and wrote the target (vk_rt_copy_drawn) */
    u32 fb_gen;
    /* render targets: for each draw thread (vk_render_slot), the copy the draw g_vk_drawing samples of it, while that
       draw is recorded */
    struct Surf* fb_snap[VK_RC_SLOTS];
    u64 fb_draw[VK_RC_SLOTS];
    u8 predraw;     /* a copy in crop that is a feedback draw's save attachment of set predraw - 1 (vk_rt_save) */
    u8 corner;      /* a copy in crop that a texture reads as a corner or in another format (rt_crop): its why + 1 */
    u8 copy_why;    /* a copy in crop: the VK_RT_COPY_ reason it was made for (a later bind may reuse it), a feedback
                       draw's save copy VK_RT_COPY_FEEDBACK */
    struct Surf* next; /* copies: the next copy of the same render target */
    /* its row in surface.c's table, 0 when it is in none (copies, the CPU frame). The row holds its hash chain, its
       recency list and its place in the list of ended textures */
    u32 row;
    u64 bytes; /* the device memory its image takes */
    int took_drawn; /* textures: pixels copied from render targets since the last upload (memory may not have them) */
    u64 took_wseq;  /* textures: the surfaces' write count (wseq) at its last take of a target's pixels (vk_tex_took) */
    /* storage images: the serial of the owner the last publish put over its texels (vk_surf_publish), 0 before one.
       Bytes that owner still holds are the image's own (texture.c pieces_published) */
    u64 pub_serial;
    /* textures: vk_rt_take_gen() and wgen when the search for drawn targets over it (texture.c tex_take_drawn) last left
       nothing it could take: it searches again only once either moved */
    u64 take_gen;
    u32 take_wgen;
    /* and the generation of its range by the targets over it (addr_gens.h ADDR_GENS_TAKE) then, read before that search,
       with take_rgen_ok: a later search is passed over while that sum holds, whatever the count did elsewhere */
    u32 take_rgen;
    u8 take_rgen_ok;
    u8 take_said; /* textures: the log said once what that search found (texture.c take_say) */
    /* textures whose image has memory only where they are mapped (vk_image_create_resident): in each layer, bricks of
       grain texels, each brick_bytes of the guest's layout in one range, level by level up to tail_first, x first,
       then y, then z; bricks of them a layer, 0 for every other image. The levels from tail_first on are in mip tails,
       tails of them: 0, 1 for all the layers, or one a layer */
    u32 bricks, brick_bytes, tail_first, tails;
    VkExtent3D grain;
    /* such a texture's finest level with memory, its views sampled no finer (texture.c resident_floor): 0 but where
       the device's memory has no room for all it maps */
    u32 lod_floor;
    /* textures: an image with sparse residency, memory bound only for the levels that guest memory maps
       (gpu/vk/texture.c tex_bind). mem is VK_NULL_HANDLE, and bytes counts the memory bound now */
    u8 sparse;
    /* its image is in system memory (texture.c vk_tex_demote, a render target's surface.c rt_demote), bytes 0 while it
       is: sys_bytes its size; sys_read_at / sys_reads count touches in the current present (PCIe read pressure) */
    u8 demoted;
    u32 sys_read_at, sys_reads;
    u64 sys_bytes;
    /* render targets the caches would have let go with pixels memory lacks, kept (surface.c rt_aside): the guest's
       memory as of then, its write-tracking clock (aside_wseen, 0 without tracking: aside_hash its bytes' hash), so
       that its next use loads memory again where the guest wrote it since, as a target made after an eviction would */
    u8 aside;
    u32 aside_wseen;
    u64 aside_hash;
    /* textures sparse for their levels (shed): its finest levels in system memory, the GPU's own having no room
       (vk_tex_coarser with texture_sysmem) */
    u8 sys_levels;
    /* textures: sparse for its levels alone (texture.c tex_create's shed): mapped whole, with every level from
       lod_floor on bound, its finest going where the device's memory runs short (vk_tex_coarser) and coming back
       when it has room (vk_tex_finer) */
    u8 shed;
    /* textures: its image can move to other device memory when its block is emptied (texture.c vk_tex_defrag_frame):
       the allocation's owner in devmem.c is the texture */
    u8 movable;
    /* textures: made again within 300 presents of the cache's eviction of its key (texture.c): a trim's first step,
       for headroom, leaves it (surface.c vk_mem_trim) */
    u8 came_back;
    /* depth targets: undefined but for draws and clears predicated on the GPU, which may not have run, so they count
       as no draw (render.c zt_written) */
    int pred_undefined;
    /* textures: an ASTC one held as BC7 whose image is RGBA8 until the BC7 encoder has made its BC7 one between frames
       (texture.c vk_tex_later_frame), and again each time the game writes it whole */
    u8 bc7_later;
    /* held Exact for its writes (texture.c later_wrote): the game wrote it again before the encoder could have made its
       BC7 image, so it stays RGBA8 until it goes unwritten a while (later_cool); and the present it was last written
       in, plus one (0: never) */
    u8 bc7_hot;
    u32 bc7_wrote;
    /* textures: an ASTC one under astc_textures's BC7 whose blocks' kind the GPU reads (texture.c's kind_frame), made in
       BC7, as one of unknown kind, its blocks kept (bc7.kept) for the read and for the BC1, BC4 or BC5
       image made from them where the kind takes one. kind_want: the read is to come or on its way (the texture is in
       kind_frame's queue); kind_tries: the reads recorded; kind_slot: the one on its way (astc.c's slot plus one, 0:
       none), of the blocks of write generation kind_wgen; kind_key: the kind memo's key of the bytes it was made from
       (0: none); kind_ns: the CPU's time on it so far; kind_again: loaded again while held as BC1, BC4 or BC5, that
       format's vk_astc_bcn (0: its first load) */
    u8 kind_want, kind_tries, kind_again;
    u32 kind_slot, kind_wgen;
    u64 kind_key, kind_ns;
    /* that BC7 image while it is made (VK_NULL_HANDLE before the encoder starts on it), its memory, and how far the
       encoder got: level, then slice (a layer, or a 3D level's depth slice) and row of ASTC blocks, from the blocks
       kept of write generation wgen. queued: in the encoder's queue */
    struct {
        VkImage img;
        DevMem mem;
        u64 bytes;
        u32 level, slice, row, wgen;
        int queued;
        /* the ASTC blocks the RGBA8 image was decoded from, kept on the GPU while the texture is RGBA8 (astc.c's
           vk_astc_keep): what the BC7 image is made from, as an upload straight to BC7 makes it */
        VkBuffer kept;
        DevMem kept_mem;
        u64 kept_bytes;
        /* the BC7 cache's key of each level (keyed: a bit a level), from the guest bytes the RGBA8 image was loaded
           from: the encoder's levels are read back into the cache, and a level the cache has is copied from it */
        u32 keyed;
        u64 key[VK_TEX_MAX_LEVELS][2];
    } bc7;
    /* the batch probe (render.c): the present and the batch of the last guest draw that wrote it */
    u64 probe_frame, probe_batch;
} Surf;
enum { VK_LRU_NONE, VK_LRU_TEX, VK_LRU_RT };
/* resolution= in the .ini: render targets are made this much bigger (read once, at startup) */
extern float g_vk_scale;
/* The scene's jitter the runtime adds for a hook module that asks for it (upscale.c, GPU_UPSCALE_RUNTIME_JITTER): the
   draws that test depth, with a viewport of the render size, into the depth image given or another one of its size,
   move by px pixels of ours (the frame's sub-pixel offset), while on. A game may draw a depth pass into one image and
   test a later pass against another: moving only one of them whitened a whole picture */
extern struct VkJitter {
    int on;
    VkImage depth;
    float px[2];
    u32 size[2];  /* the render size in our pixels */
    u32 dsize[2]; /* the depth image's size */
} g_vk_jitter;
u32 vk_sc(u32 v);      /* a size or coordinate scaled, at least 1 */
float vk_scf(float v); /* the same for viewport values */
/* a resolution multiplier asked for after the renderer started (a hook module's): taken until the first render target
   (surface.c), then refused. The multiplier in effect after the call */
float vk_scale_request(float scale);
/* w in pixels; pitch: bytes per row of a pitch-linear target (the register holds it in place of the width) */
Surf* vk_rt(u64 gva, u32 w, u32 h, u32 fmt, u32 tile, int depth, u32 pitch);
/* the array and depth targets: w and h in pixels, of the sample layout msaa (DS_MSAA_) */
Surf* vk_rt_array(u64 gva, u32 w, u32 h, u32 fmt, u32 tile, u32 pitch, u32 layers, u64 layer_size, int volume,
                  u32 msaa);
Surf* vk_zt_array(u64 gva, u32 w, u32 h, u32 fmt, u32 tile, u32 layers, u64 layer_size, u32 msaa);
/* a surface's sample count */
static inline VkSampleCountFlagBits vk_surf_samples(const Surf* s) {
    return (VkSampleCountFlagBits)ds_msaa_samples(s->msaa);
}
/* whether the device makes images of format f, usage and flags with samples of the sample layout msaa */
int vk_ms_supported(VkFormat f, VkImageUsageFlags usage, VkImageCreateFlags flags, u32 msaa);
Surf* vk_rt_find(u64 gva);
int vk_rt_same_layout(const Surf* s, u32 w, u32 h, int bl, u32 bh, u32 pitch); /* a header with s's pixels */
/* a copy of a target, for a draw that samples it while writing it. pixels: the target's pixels are brought into the
   copy; 0 for a program that only asks the texture's size or levels, which takes the copy as it is */
Surf* vk_rt_snapshot(Surf* rt, int pixels);
/* rt's copies that a texture read as a corner or in another format (rt_crop) in this present or the one before, made
   again where rt was drawn since: called outside a pass, after one that drew rt ended (render.c's render_begin) */
void vk_rt_corners_refresh(Surf* rt);
/* a draw wrote rt: when it sampled a copy of rt (a crop or a snapshot), the copy stands for rt with that draw's writes
   as well */
void vk_rt_copy_drawn(Surf* rt);
extern _Thread_local u64 g_vk_drawing; /* the draw being recorded (render.c render_draw), counted from 1; 0 outside one */
Surf* vk_rt_save(Surf* rt, u32 set);
Surf* vk_rt_for_cpu(u64 cpu_addr, u32 w, u32 h); /* the render target the guest presents from that memory */
/* a render target read where its guest memory is (a texture, a present): reload it if the GPU wrote its memory */
void vk_rt_note_read(Surf* s);
/* The guest (or a GPU engine's result) writes [gva, gva + size): every pending target over those bytes goes to
   memory first, except one the write covers whole when whole says the caller writes every byte of its range. Such a
   target's image has nothing of its own to give back, so it is dropped instead: memory is the truth (rt_cover.h) */
void vk_rt_before_write(u64 gva, u64 size, int whole);
void vk_rt_before_publish_cpu(u64 cpu, u64 size);
void vk_rt_before_write_cpu(u64 cpu, u64 size);
/* whether a render target that is not parked covers any of guest memory [cpu, cpu + size), through any GPU address
   that maps it, pending or not (a superset of what vk_rt_before_write_cpu writes back): where none does,
   vk_rt_before_write_cpu over a part of it does nothing */
int vk_rt_pending_cpu(u64 cpu, u64 size);
/* whether a render target not parked covers a GPU page of the range: pend_lock (or vk_lock) held */
int vk_rt_pages_hit(u64 gva, u64 size);
/* an image of a scaled target's format at the guest's size with that many layers, a transfer's source and
   destination: to move it to and from guest memory, or into a texture a blit can't reach. VK_NULL_HANDLE on failure */
VkImage vk_unscaled_image(const Surf* s, u32 layers, DevMem* mem);
/* moves a surface into a layout for a use, with the barrier that needs (which ends an open rendering pass) */
/* a surface's first level and layer in its image: a hosted target's place in its host's, else 0 */
static inline u32 vk_surf_level0(const Surf* s) { return s->host ? s->host_level : 0; }
static inline u32 vk_surf_layer0(const Surf* s) { return s->host ? s->host_layer : 0; }
/* the size of a surface's view of its image: a hosted target's level's, which a target padded to whole GOBs is wider
   than (a 48x22 target over a level of 40x22), else its own (scaled) */
static inline u32 vk_surf_view_w(const Surf* s) {
    if (!s->host) return s->sw;
    const u32 lw = s->host->w >> s->host_level ? s->host->w >> s->host_level : 1;
    return lw < s->sw ? lw : s->sw;
}
static inline u32 vk_surf_view_h(const Surf* s) {
    if (!s->host) return s->sh;
    const u32 lh = s->host->h >> s->host_level ? s->host->h >> s->host_level : 1;
    return lh < s->sh ? lh : s->sh;
}
/* render targets as views of their textures (surface.c): vk_rt_host makes target s a view of level level and layers
   from layer of texture t's image, its own image let go (its pixels must be in t's there already). vk_rt_own gives a
   hosted target an image of its own again with its pixels: what reads or writes a target's image as level 0 and
   layers from 0 calls it first. vk_tex_unhost does it for each target t hosts, before t's image goes. 0 when it
   couldn't (no memory): the target stays hosted */
void vk_rt_host(Surf* s, Surf* t, u32 level, u32 layer);
int vk_rt_own_(Surf* s, const char* why);
#define vk_rt_own(s) vk_rt_own_((s), __func__)
void vk_tex_unhost(Surf* t);
/* an image of its own for a texture surface s (texture.c), as tex_create makes a storage surface's: vk_rt_own's */
int vk_tex_image_own(Surf* s, VkImage* img, DevMem* mem, u64* bytes);
/* texture a, one level of layers of texture t (a cube seen alone and in an array of cubes), made a view of t's image
   at level and layer, with its pixels copied there once and the targets it hosts moved into t (surface.c) */
void vk_tex_join(Surf* a, Surf* t, u32 level, u32 layer);
void vk_rt_host_counts(u64* hosted, u64* unhosted);
void vk_surf_use(VkCommandBuffer cb, Surf* s, VkImageLayout layout, VkPipelineStageFlags2 stage, VkAccessFlags2 access);
/* The barriers at the writer (docs/dev/draw-cost.md, item 7, step 4; the setting writer_barriers, with unified image
   layouts). A surface that a pass, a copy, an upload or a storage write of the frame's command buffer changes goes on
   the written list. A rendering pass's start (render.c render_begin) calls vk_surf_written_flush first, outside any
   pass: one barrier call makes the last write of each surface on the list visible to every later read, but for the
   pass's own attachments (rt, n, zt), which stay on the list. The surfaces' recorded state does not change, so the
   reader barriers of vk_surf_use still run: this step adds barriers and counts what they cover */
void vk_surf_written_flush(VkCommandBuffer cb, Surf* const* rt, u32 n, const Surf* zt);
typedef struct {
    u64 batches, batched; /* the batch calls made, and the surfaces in them */
    u64 readers;          /* vk_surf_use's reader barriers after a write, in GENERAL */
    u64 covered;          /* of those, the surfaces that a batch covered, or that the next pass's batch covers */
    u64 compute;          /* of those, readers in compute alone, which no pass's batch comes before */
    u64 full;             /* writes not listed: the list was full */
    u64 dropped;          /* reader barriers a draw left out, which a batch covers (vk_surf_read_covered) */
} VkWriterCounts;
void vk_surf_writer_counts(VkWriterCounts* c);
/* With the pool map: whether a draw's sample of s needs no barrier of its own, as a batch at the writer covers s's
   last write, one recorded already or the pass's that the draw begins; s's stages then hold the sample's, which a
   later write waits for. 0 where the draw makes the barrier itself (vk_surf_use) */
int vk_surf_read_covered(Surf* s);
/* vk_surf_use's barriers between these two in one barrier call, at the end: for uses of different surfaces that
   nothing is recorded between (a pass's targets, a copy's two surfaces) */
void vk_surf_batch_begin(void);
void vk_surf_batch_end(void);
/* the stages a texture moved to SHADER_READ_ONLY_OPTIMAL is made visible to: all that sample, since a later read in
   the same layout gets no barrier of its own */
#define VK_SAMPLED_STAGES (VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT)
VkImageView vk_rt_attachment(Surf* s, int srgb_write);
void vk_rt_flush(u64 gva);
/* A draw's or a dispatch's storage image kept on the GPU (vk_surf_keep_begin): held, the owner of its span from the
   bind on, with a reference, its bytes from before the draw from off on; made: the bind made it, the CPU staging the
   span. why: what the bind did with it (VkImageKeepWhy), a refusal's reason where held is NULL. compute: a dispatch's,
   whose publishes when read are counted apart */
typedef struct {
    struct VkOwnRes* held;
    u64 off;
    int made, why, compute;
} VkImageKeep;
/* what a bind did with a storage image (vk_gfx_image_report counts a dispatch's): kept, or joined to the write-back of
   its image that waits; else published at the dispatch, as before, because it is a render target, over another image
   of the same dispatch, under another's write-back, over 4 GB, or what vk_surf_keep_begin refused: no traps of guest
   memory, a parked or unpublishable surface, a span of part pages or of more than one run, a span the CPU read lately,
   no owner to be had (or memory landed over it) */
enum {
    VK_IMG_KEEP_KEPT,
    VK_IMG_KEEP_JOINED,
    VK_IMG_KEEP_TARGET,
    VK_IMG_KEEP_OVERLAP,
    VK_IMG_KEEP_PENDING,
    VK_IMG_KEEP_BIG,
    VK_IMG_KEEP_NO_TRAPS,
    VK_IMG_KEEP_UNPUBLISHABLE,
    VK_IMG_KEEP_UNALIGNED,
    VK_IMG_KEEP_RUNS,
    VK_IMG_KEEP_CPU_READ,
    VK_IMG_KEEP_NO_OWNER,
    VK_IMG_KEEP_N
};
void vk_gfx_image_keep_note(int why); /* a dispatch's storage image's bind, counted for vk_gfx_image_report */
/* the binds counted so far by what each did, and the kept dispatches' images published since when something read them */
void vk_gfx_image_keep_stats(u64 why[VK_IMG_KEEP_N], u64* compute_published);
/* a draw's writes to s's storage image, size bytes, to write back over original, s's bytes from before the draw
   (the queue frees it), or over the bytes the write-back after leaves; or kept (keep, its held reference the
   queue's), published at the release */
void vk_gfx_image_record(Surf* s, u8* original, u32 size, u64 after, const VkImageKeep* keep);
/* statistics: guest bytes copied on the CPU for draws' storage images to merge with (the bytes from before a draw),
   their bytes copied back from the GPU to land, and the images published over their bytes GPU-owned instead, since the
   start; the report LOGs them since the last one */
void vk_gfx_image_stats(u64* copied, u64* read_back, u64* published);
void vk_gfx_image_report(void);
/* the write-back a draw's writes to s go on from (its landed bytes become their original, NULL until then), 0: none */
u64 vk_gfx_image_after(Surf* s, u32 size);
int vk_gfx_image_unrecorded(const Surf* s); /* s has a write-back whose copy isn't recorded: a draw's writes join it */
void vk_gfx_image_mem_need(u64 gva, u64 size);
void vk_gfx_image_guest_need(u64 cpu, u64 size); /* by guest memory (size ~0: all of it) */
int vk_gfx_image_pending(u64 gva, u64 size);
/* the same, but for the entries of self: its own writes are in self, which a texture of self samples as they are */
int vk_gfx_image_pending_besides(u64 gva, u64 size, const Surf* self);
/* the entries added so far, and pages they gained by a GMMU change: unchanged, no entry is pending where none was */
extern u64 g_vk_img_adds_unused;
u64 vk_gfx_image_adds(void);
#define vk_gfx_image_adds_fast() atomic_load_explicit(&g_vk_img_pages.adds, memory_order_acquire)
void vk_gfx_image_land(void);
/* at a release: the storage images' write-backs recorded, to land once their submit is done (vk_lock). A kept one
   whose span the CPU hasn't touched stays kept, its image published when something needs its bytes */
void vk_gfx_image_put_aside(void);
/* the CPU is about to touch guest memory [cpu, cpu + size) (own.c's landing): the kept storage images a release
   passed over there published first (vk_lock) */
void vk_gfx_image_cpu_need(u64 cpu, u64 size);
/* a draw reads [gva, gva + size) as a buffer (buffer.c buf_get): the kept storage images a release passed over there
   published first, as their owner holds the bytes from before their draws (vk_lock) */
void vk_gfx_image_read_need(u64 gva, u64 size);
/* a recorded write-back waits to land (unsubmitted: in the submit being recorded) */
int vk_gfx_image_in_flight(int unsubmitted);
/* the submissions up to sub are done: the write-backs recorded in them land (cmd.c's landing, vk_lock) */
void vk_gfx_image_frame_done(u64 sub);
int vk_gfx_image_holds(const Surf* s); /* s has a storage result waiting to land in memory */
/* depth_pack.c: a zeta format's packing of depth and stencil, -1 for one that doesn't pack; layer of the packed target
   s (unscaled, single-sampled, in TRANSFER_SRC_OPTIMAL) into buf at at in the guest's layout, rows pitch bytes apart:
   1, or 0 when it can't */
int vk_depth_pack_mode(u32 zeta);
int vk_depth_pack(VkCommandBuffer cb, const Surf* s, u32 layer, VkBuffer buf, u64 at, u32 pitch);
/* upscale.c: renderer.h's upscale (a DLSS evaluation through FSR 2), under vk_lock: 1 when the output was written */
int vk_upscale(const GpuUpscale* u);
/* a save state's load: the upscaler's history is of the old picture, so the next evaluation starts it again */
void vk_upscale_forget(void);
u64 vk_surf_guest_size(const Surf* s);
int vk_surf_can_writeback(const Surf* s);
void vk_surf_flush(Surf* s, const u8* original); /* original preserves newer guest writes for storage images */
/* s's pixels published over its guest bytes, GPU-owned and not waited for: 1, or 0 when only vk_surf_flush can */
int vk_surf_publish(Surf* s);
/* a draw's storage image s kept on the GPU until the CPU touches its bytes, its span GPU-owned from the bind on: 1
   with k filled, 0 when it takes the write-back (surface.c says when). vk_surf_keep_end, at the release or when
   something needs its bytes sooner, takes k's reference: 1 when s is published, its span untouched since the bind;
   0 when the CPU touched it, *original then the bytes from before the draw for the write-back's merge (malloc'd, or
   NULL when they couldn't be read back) */
int vk_surf_keep_begin(Surf* s, VkImageKeep* k);
int vk_surf_keep_end(Surf* s, const VkImageKeep* k, u8** original);
/* k's owner still owns s's span whole: the CPU hasn't touched it since the bind (vk_lock) */
int vk_surf_keep_whole(const Surf* s, const VkImageKeep* k);
/* a release: the pitch-linear color targets drawn since the last one published, for the CPU to read. The block linear
   color targets drawn since then, which the CPU reads only now and then, are watched (own_watch): the CPU's first
   access publishes them (vk_rt_watch_hit). One the CPU read lately is published at once, as the pitch-linear ones */
void vk_rt_publish_drawn(void);
/* own.c's resolve: the CPU touched watched guest memory [cpu, cpu + size): the targets pending there are published
   over it (vk_lock held, by a thread that did not hold it before) */
void vk_rt_watch_hit(u64 cpu, u64 size);
/* the targets pending over guest memory [cpu, cpu + size) published, with no CPU access: the pages under their watches
   move (uma.c's imp_let_go), and a copy of a trapped page would fault. Not a CPU read for cpu_asked: they are watched
   again at later releases. vk_lock held */
void vk_rt_publish_over(u64 cpu, u64 size);
/* the outermost vk_unlock's, with the lock still held: the targets pending over the watched bytes that this hold read
   with no publish (own.c owes them, own_owed_take) are watched again (rt_watch), so the CPU's next access publishes
   them. It copies nothing, and does not count as the CPU asking for them (cpu_asked) */
void vk_rt_watch_owed(void);
/* the watches that releases armed over targets, the CPU accesses that published them, and the targets that releases
   published at once because the CPU read them lately: the statistics, and the tests */
/* why a render target was published (vk_surf_publish): a release's, as the CPU read it lately (cpu_asked) or as an
   import holds its memory (rt_watch); the CPU's access to a watched page (vk_rt_watch_hit); a release's with no traps
   (a linear target, vk_rt_publish_drawn); any other caller (a dispatch's storage image, a write-back's, an overlay's) */
enum { VK_PUB_CPU_LATELY, VK_PUB_IMPORT, VK_PUB_CPU_ACCESS, VK_PUB_NO_TRAPS, VK_PUB_OTHER, VK_PUB_N };
typedef struct {
    u64 arms, hits, publishes;
    /* since the last report: publishes that ran by why, with their bytes and the CPU's time in them */
    u64 by[VK_PUB_N], bytes[VK_PUB_N], ns[VK_PUB_N];
} VkRtWatchStats;
extern VkRtWatchStats g_vk_rt_watch;
extern u64 g_vk_surf_wseq;
extern u32 g_vk_surf_gen;
extern u64 g_vk_tex_wgen_gen;
void vk_surf_wrote(Surf* s); /* its image changed: its copies are out of date (wgen), and it is the newest (wseq) */
void vk_surf_wrote_cont(Surf* s); /* fast vk_surf_wrote + vk_rt_drawn for a continuation draw in the same pass */
u32 vk_surf_gen(void);       /* a write generation no image has held yet */
u32 vk_surf_gen_now(void);   /* the last write generation vk_surf_gen gave */
/* vk_surf_flush in two halves, the GPU not waited for: the bytes a write-back of s copies (0 for none), its copy
   recorded into buf at at (host-readable once the submit being recorded is done), and its landing from those bytes p,
   as of the write generation the copy was recorded at */
/* the render targets over [gva, gva + size) that hold what guest memory doesn't yet (drawn since their last
   writeback): their bytes recorded over buf's copy of the range (at `at`), on the GPU, swizzled as guest memory lays
   them out, the oldest image first so the newest is on top; a target reaching past the range is written back to guest
   memory instead (g_vk_rt_readbacks counts those). How many were recorded: the caller orders their writes (a barrier)
   before what reads buf */
int vk_rt_overlay(u64 gva, u64 size, VkBuffer buf, u64 at);
/* whether vk_rt_overlay has a render target to record over [gva, gva + size) */
int vk_rt_over(u64 gva, u64 size);
extern u64 g_vk_rt_readbacks;
/* render targets dropped instead of written back: the guest wrote every byte of them, so memory is the truth */
extern u64 g_vk_rt_dropped;
/* render targets that went as the GPU mapping under them changed (vk_rt_remap_end) */
extern u64 g_vk_rt_remapped;
u64 vk_surf_flush_size(const Surf* s);
void vk_surf_flush_record(Surf* s, VkBuffer buf, u64 at);
/* keep: when non-NULL (and original is), the image's bytes as the landing leaves them, malloc'd, keep_size of them */
void vk_surf_flush_land(Surf* s, const u8* p, const u8* original, u64 wgen, u8** keep, u64* keep_size);
void vk_tex_note_writeback(Surf* s);
/* A DMA copy's rows of block linear destination gva (wb bytes a row, blocks 2^bh GOBs high), line_bytes of each from
   byte ox of row oy on, as they are at rows_at in buf (rows_pitch bytes apart): copied into each texture at tex whose
   level `level` of layer `layer` is that surface, so its image keeps them without loading those pieces again (the
   console's copy changes those bytes only). The copy writes the guest bytes [lo, lo + span). A texture qualifies when
   no engine wrote its memory since its last check (what it lacks would be lost), it is 2D, of one sample, and loaded
   as memory holds it, and its image has memory where the rows go. Into hit (max of them), for vk_tex_dma_seen once
   the copy's write is published; how many */
int vk_tex_dma_rows(u64 tex, u32 level, u32 layer, u64 gva, u64 lo, u64 span, u32 wb, u32 bh, u32 ox, u32 oy,
                    u32 line_bytes, u32 rows, VkBuffer buf, u64 rows_at,
                    u32 rows_pitch, Surf** hit, int max);
void vk_tex_dma_seen(Surf** hit, int n); /* their memory as of now is the copy's, which they hold */
void vk_rt_drawn(Surf* s);               /* a render target was drawn to (gpu/vk/render.c) */
void vk_rt_drawn_full(Surf* s);          /* a full clear or blit replaced every pixel */
int vk_rt_drawn_fresh(Surf* s);          /* no guest-memory write has replaced the target since its last draw */
/* the same for its bytes [at, at + size) alone (a texture's level in one of its layers that the target gives): a
   write past them, in the rows that a taller block height puts after the level, leaves the level as it was */
int vk_rt_drawn_fresh_in(Surf* s, u64 at, u64 size);
/* whether the writers bump the texture events by address (ADDR_GENS_WRITE): always, for the TIC states */
int vk_tex_events_on(void);
/* the counts of the state of each TIC (render.c, tic_state), with the render statistics */
void vk_tic_state_log(u64 presents);
/* a storage image surface published after a dispatch wrote it (compute.c): its texels are guest memory's now, and a
   texture over that memory takes them on the GPU as it takes a drawn target's (texture.c tex_take_drawn) */
void vk_surf_stored(Surf* s);
int vk_rt_drawn_in(u64 lo, u64 hi, Surf** out, int max); /* count drawn in [lo, hi), write up to max */
/* a count that moves whenever what vk_rt_drawn_in returns, or the pixels of a target it returned, can have changed */
u64 vk_rt_take_gen(void);
extern u64 g_vk_take_gen;
#define vk_rt_take_gen_fast() g_vk_take_gen
void vk_rt_reload(u64 gva);
/* the reloads asked for between the two wait (a clear's lookup of its targets): at the end, those of the targets in
   covered (the clear writes them whole) are left out, their contents undefined, and the others made. The count of
   those left out */
void vk_rt_reloads_defer(void);
void vk_rt_reloads_end(Surf* const* covered, u32 ncovered);
u64 vk_rt_reloads_skipped(void);
/* textures share the surface table. g_vk_surf_epoch changes whenever a surface enters it, leaves it or moves (a
   target parked or taken back), so what was found there can be kept until it changes */
extern _Atomic u32 g_vk_surf_epoch;
u32 vk_surf_epoch_at(u64 gva); /* the same, for the surfaces of gva's bucket of the table only */
/* a change of the table at gva that no surface of the table made: a copy of a target freed (texture.c rt_copy), which
   a texture memo can hold */
void vk_surf_changed(u64 gva);
/* the surfaces of gva's bucket of the table: vk_surf_first, then vk_surf_next until NULL */
Surf* vk_surf_first(u64 gva);
Surf* vk_surf_next(const Surf* s);
void vk_surf_add(Surf* s); /* a texture, into the table and the textures' recency list */
/* s used now: last_used is this present, and it moves to the recent end of its list */
void vk_surf_touch(Surf* s);
/* s's pixels can be had again now: off the list of old ones whose pixels would be lost, if it is on it */
void vk_surf_relist(Surf* s);
VkImageAspectFlags vk_aspect(const VkFmt* f);
/* frees textures (VK_LRU_TEX) or render targets (VK_LRU_RT), the least recently used first, last used before the
   present `before`, until `want` bytes went. lossy says which: VK_RECLAIM_LOSSLESS only those whose pixels can be had
   again (textures loaded from memory, render targets memory holds), VK_RECLAIM_IDLE the others too but for a target
   holding a draw memory lacks, which a texture made at its address takes, VK_RECLAIM_ANY everything. Returns the
   bytes freed */
#define VK_RECLAIM_LOSSLESS 0
#define VK_RECLAIM_IDLE     1
#define VK_RECLAIM_ANY      2
u64 vk_surf_reclaim(int kind, u32 before, u64 want, int lossy);
/* the render targets later ones drew all over (no pixels to lose), last used before `before`, up to `want` bytes */
u64 vk_rt_reclaim_superseded(u32 before, u64 want);
/* the presents a copy of a render target (texture.c rt_copy) stays with no bind asking for it, before rt_copy lets it
   go when its target is asked for another copy */
#define VK_RT_COPY_PRESENTS 60u
/* the presents a copy of a live render target stays with no bind asking for it, before a trim under pressure lets it
   go (surface.c rt_copies_reclaim): a game at a dynamic resolution asks again for the copies of the sizes it goes back
   to, and at 60 presents one racing game's copies were let go and made again 5,792 times in five minutes, 12 GB */
#define VK_RT_COPY_TRIM_PRESENTS 600u
/* a copy of a render target, already off its target's list: its image and views go when the frames are done */
void vk_rt_copy_free(Surf* x);
/* the textures that took pixels from targets and whose memory later targets drew all over since, last used before
   `before`, up to `want` bytes */
u64 vk_tex_reclaim_superseded(u32 before, u64 want);
/* t took pixels from a target now: only targets drawn after this cover its memory (vk_tex_reclaim_superseded) */
void vk_tex_took(Surf* t);
void vk_surf_stats(int kind, u32* count, u64* bytes, u32* parked);
/* Why a render target's pixels were copied into another image: a texture reads its bytes as another color format of
   the same texel size, a corner of it, or both (texture.c rt_crop); a draw samples the target it renders to where no
   feedback loop takes it (vk_rt_snapshot); a program that counts texels reads a scaled target at the guest's size
   (rt_guest); a target taking an address starts from the pixels of the one in another format that it parks there
   (surface.c rt_take_pixels). Which of them a view of the target could replace, and what each costs a frame in copies
   and in rendering passes ended, decides whether targets take other formats' views */
enum {
    VK_RT_COPY_FORMAT,
    VK_RT_COPY_CROP,
    VK_RT_COPY_FORMAT_CROP,
    VK_RT_COPY_FEEDBACK,
    VK_RT_COPY_GUEST,
    VK_RT_COPY_TAKE,
    VK_RT_COPY_N
};
/* statistics: the caches' textures and render targets by what their images hold (vk_surf_census_kind), how many, the
   bytes of the GPU's own memory they take and those of system memory (demoted); a target's copies are the targets'
   line's (vk_rt_census) */
enum {
    VK_CENSUS_ASTC_DECODED, /* ASTC decoded (to RGBA8 for LDR) */
    VK_CENSUS_ASTC_BC7,     /* ASTC held as BC7 */
    VK_CENSUS_ASTC_BCN,     /* ASTC held as BC1, BC4 or BC5 by its blocks' kind */
    VK_CENSUS_ASTC,         /* ASTC as it is, where the GPU samples it */
    VK_CENSUS_BC,           /* BC1 to BC7 as they are */
    VK_CENSUS_DECODED,      /* another format converted on upload (ETC2, EAC, BC the GPU lacks, 16-bit packings) */
    VK_CENSUS_PLAIN,        /* uncompressed, as the guest has it */
    VK_CENSUS_RT,           /* render targets */
    VK_CENSUS_KINDS
};
typedef struct {
    u32 n[VK_CENSUS_KINDS];
    u64 bytes[VK_CENSUS_KINDS], sys[VK_CENSUS_KINDS];
} VkSurfCensus;
int vk_surf_census_kind(const Surf* s);
const char* vk_surf_census_name(int kind);
void vk_surf_census(VkSurfCensus* c);
/* the census as one log line, saying when (every 600 presents, an allocation found no memory, the GPU was lost); 0
   when the caches hold none, or when this thread does not hold vk_lock exclusively */
int vk_surf_census_log(const char* when);
/* statistics: the caches' render targets by what they hold: [0] nothing, as later ones drew all over them
   (rt_superseded), [1] what memory holds or nothing at all, [2] pixels memory lacks; how many of each are parked; and
   the copies of them (texture.c rt_copy), which go with them, also by the reason each was made for, and those let go so
   far as no bind asked for them (surface.c rt_copies_let_go) */
typedef struct {
    u32 n[3], parked[3];
    u64 bytes[3];
    u32 copies;
    u64 copy_bytes, copies_gone, copies_gone_bytes;
    u32 copies_by[VK_RT_COPY_N]; /* the copies by the reason they were made for (Surf.copy_why) */
    u64 copy_bytes_by[VK_RT_COPY_N];
} VkRtKinds;
void vk_rt_kinds(VkRtKinds* k);
/* statistics: each texture (VK_LRU_TEX) or render target (VK_LRU_RT) of the caches given to fn, which changes none */
void vk_surf_each(int kind, void (*fn)(void* ctx, const Surf* s), void* ctx);
/* fn on each texture of the caches with ctx, the least recently used first: it may change one, not free or add one */
void vk_surf_textures(void (*fn)(Surf* t, void* ctx), void* ctx);
/* each present, while memory is short: the textures whose texture object the game ended go, once memory can give
   them again and a grace period passed with no object made at their address (a game that ends a texture and makes
   it again there with the same bytes still finds it) */
void vk_surf_ended_frame(void);
u64 vk_surf_ended_freed(void); /* statistics: their bytes freed so far */
/* the game changed the GPU mapping of [gva, gva + size): where its front end has no texture objects, a texture
   whose memory it unmapped is one it ended (the renderer's bracket of a GMMU change, at its end) */
void vk_surf_mapping_changed(u64 gva, u64 size);
/* the bracket of a GMMU change over [gva, gva + size), inside the renderer's: begin, once the targets there went to
   memory, notes the live render targets it covers and the memory they show; end lets go of those whose pages show
   other memory (or none) now, as they describe memory that is gone */
void vk_rt_remap_begin(u64 gva, u64 size);
void vk_rt_remap_end(void);
/* frees cache entries (surfaces and own buffers), the least recently used first, when the heap's use with `extra`
   bytes more would be past vk_mem_trim_start: idle lossless ones down to two heads under the budget, the lossless
   working set to half a head under it, then lossy ones (vk_surf_reclaim). Only entries unused for the last two presents
   go, so the caller may hold any surface it used in them. With force (an allocation found no memory), `extra` bytes go
   even under the marks, less what is being released already, once a present */
void vk_mem_trim(u64 extra, int force);
/* the use past which vk_mem_trim frees, for a budget: the budget less a head (surface.c's trim_head, a 16th of the
   budget from 128 to 256 MiB, a quarter of it at most) */
u64 vk_mem_trim_start(u64 budget);
/* an image of the caches that found no memory: textures bound by tiles (texture.c resident_floor) made a level
   coarser, the biggest first, until about need bytes go. Once a present: what they release goes when the frame is
   done. The bytes released (surface.c) */
u64 vk_tex_shed(u64 need);
int vk_tex_can_coarsen(const Surf* t); /* texture.c: t is such a texture with a coarser level to go to */
u64 vk_tex_coarser(Surf* t);           /* texture.c: t a level coarser, the bytes that released */
/* texture.c: a shed texture a level finer where the heap has room for it (a fifth of the budget left after it), its
   next use loading it again: 1 when it took one */
int vk_tex_finer(Surf* t);
/* texture.c: t's image moved into system memory, where the GPU still samples it (over the bus), in place of an
   eviction: its texels kept, no load or encode again at its next use. The GPU memory bytes it lets go, 0 when it
   can't be (texture_sysmem=0, not a plain image, no system memory for it). vk_tex_promote: back into the GPU's memory,
   1 when it went. vk_tex_sysmem_stats: textures moved out and back, and the bytes in system memory now */
u64 vk_tex_demote(Surf* t);
int vk_tex_promote(Surf* t);
void vk_tex_sys_left(Surf* t);
void vk_tex_sysmem_stats(u64* out, u64* back, u64* bytes);
u64 vk_mirror_system(void); /* mirror.c: its granules that took system memory so far */
/* surface.c: once a present, the demoted textures the last presents used moved back while the GPU's memory has room */
void vk_tex_promote_frame(void);
/* surface.c: render targets whose pixels exist only on the GPU, moved into system memory where the caches would let
   them go (rt_demote). Once a present, those used lately go back while the GPU's memory has room, and the oldest go
   while the system heap they went to is short */
void vk_rt_sys_frame(void);
typedef struct {
    u64 out, back; /* moved there and back so far */
    u64 n, bytes;  /* there now, and their bytes */
    /* targets that went with pixels memory lacks so far: none could move, or the system heap was short */
    u64 lost, lost_bytes;
    /* targets kept so far where the caches would have let them go, and those of them loaded again at their next use,
       as the guest had written their memory meanwhile */
    u64 kept, reloads;
} VkRtSysStats;
/* Size buckets for system-memory residency and CPU<->GPU bus transfers: < 64 KiB, < 1 MiB, < 16 MiB, >= 16 MiB */
enum { VK_BUS_LT64K, VK_BUS_LT1M, VK_BUS_LT16M, VK_BUS_GE16M, VK_BUS_BUCKETS };
static inline u32 vk_bus_bucket(u64 bytes) {
    return bytes < (64ull << 10)   ? VK_BUS_LT64K
           : bytes < (1ull << 20)  ? VK_BUS_LT1M
           : bytes < (16ull << 20) ? VK_BUS_LT16M
                                   : VK_BUS_GE16M;
}
typedef struct {
    u32 frames;       /* presents with at least one GPU use of a demoted surface since the last report */
    u64 touches;      /* total touches of demoted surfaces since the last report */
    u64 unique_bytes; /* sum of per-present unique bytes of demoted surfaces touched */
    u64 peak_bytes;   /* peak single-present unique bytes touched */
    u64 bw_promotes;  /* promotions made under PCIe read-bandwidth pressure */
    u64 bucket_touches[VK_BUS_BUCKETS];      /* touches per size bucket since the last report */
    u64 bucket_unique_bytes[VK_BUS_BUCKETS]; /* sum of per-present unique bytes touched per size bucket */
} VkSysBwStats;
void vk_sys_bw_stats(VkSysBwStats* st);
void vk_rt_sys_stats(VkRtSysStats* st);
/* surface.c: once a present, shed textures used lately a level finer while the heap has room */
void vk_tex_refine_frame(void);
/* texture.c: the shed textures made, their bytes as made whole, and the levels shed and taken back so far */
void vk_tex_shed_stats(u64* made, u64* bytes, u64* coarser, u64* finer);
/* the textures made at half their resolution under memory pressure (texture_half_res), and their finest levels' bytes
   never bound */
void vk_tex_half_stats(u64* made, u64* bytes);
u64 vk_mem_trimmed(void); /* statistics: the bytes vk_mem_trim freed */
/* the system's word that its memory runs short (why, its words), from any thread; at the renderer's next present
   (vk_mem_release_run, under vk_lock) the caches free all they can make again that the last two presents didn't use,
   whatever the budget, and four presents later the log says how much went and how far the renderer's memory blocks
   went down (vk_memory_blocks) */
void vk_mem_release_ask(const char* why);
void vk_mem_release_run(void);
/* the releases run so far, and what the last freed (textures, buffers, render targets) */
u32 vk_mem_release_stats(u64 by[3]);
/* vk_image_create for a surface of the caches, with room made for it first (vk_mem_trim). When no memory is found, a
   forced trim makes room for later, and images as big fail at once for the rest of the present: render targets and
   images the GPU writes (owner with VK_OWN_WRITTEN) counted apart from the others. bytes: the device memory it takes */
#define VK_OWN_WRITTEN 0x100u
/* with the owner: the image's owner says it can move it when its block is emptied (vk_devmem_owner, DevMemWant.moves) */
#define VK_OWN_MOVES 0x200u
int vk_cache_image_create(const VkImageCreateInfo* ii, VkImage* img, DevMem* mem, u32 owner, u64* bytes);
/* the device memory a surface of the caches takes now: an image whose memory follows its mapping grows and shrinks */
void vk_surf_bytes(Surf* s, u64 bytes);
u64 vk_rt_bytes(const Surf* s); /* the bytes of guest memory a render target covers */
int vk_blit2d(const Surf2D* s, const Surf2D* d, int dx, int dy, int dw, int dh, double sx, double sy, double sdx,
              double sdy);
int vk_blit2d_filter(const Surf2D* s, const Surf2D* d, int dx, int dy, int dw, int dh, double sx, double sy, double sdx,
                     double sdy, int linear);

/* blocklinear.c: a block linear surface's rows moved between its layout and linear rows on the GPU
   (gpu/texture/blocklinear.comp). The surface is row_bytes wide (texels or compressed blocks times their bytes),
   height rows high, in blocks of 2^bh GOBs high and 2^bd deep, already shrunk for small surfaces as the hardware
   does; the move takes rows y0 to y0 + rows of slices z0 to z0 + slices. Its linear rows are lin_pitch bytes apart
   (a multiple of 16, at least row_bytes rounded up to 16: whole 16 byte pieces move, so a row's last one carries
   padding along), a slice's rows after another's. gobs_x: the GOBs across a row of blocks when there are more than
   row_bytes takes (a sparse texture's rows of whole tiles, or some of a row's GOB columns, the move's bl_at then
   at the first one's block), else 0 */
typedef struct {
    u32 row_bytes, height, bh, bd;
    u32 y0, rows, z0, slices;
    u32 lin_pitch;
    u32 gobs_x;
} VkBlMove;
/* the layout's bytes [*lo, *hi) the move reads or writes: whole rows of blocks */
void vk_bl_range(const VkBlMove* m, u64* lo, u64* hi);
/* records the move, into block linear when to_bl, else out of it: the layout's byte lo (vk_bl_range) at bl_at in bl,
   the first linear row at lin_at in lin, both multiples of 16. 0 when the device's limits don't allow it (said once).
   Moves go between vk_bl_barrier(cb, 1) and vk_bl_barrier(cb, 0), several of them between one pair when they write
   different bytes */
int vk_bl_move(VkCommandBuffer cb, const VkBlMove* m, int to_bl, VkBuffer bl, u64 bl_at, VkBuffer lin, u64 lin_at);
/* a run of a staged range that a GPU result holds, read there in place: 16 byte units [start, end) from the range's
   first byte, at device address addr. blocklinear.comp's InRun, member for member */
typedef struct {
    u32 start, end;
    VkDeviceAddress addr;
} VkInRun;
/* the source of a move out of block linear: the layout's byte lo at at in buf, and n runs (a table of VkInRun at
   tab_at in tab) that the move reads in place from their results, not from buf */
typedef struct {
    VkBuffer buf, tab;
    u64 at, tab_at;
    u32 n;
} VkBlSrc;
/* vk_bl_move out of block linear from s */
int vk_bl_move_src(VkCommandBuffer cb, const VkBlMove* m, const VkBlSrc* s, VkBuffer lin, u64 lin_at);
/* before moves (1): after the transfers and dispatches that used either side's buffers; after them (0): before the
   transfers, dispatches and host reads of what they wrote */
void vk_bl_barrier(VkCommandBuffer cb, int before);
void vk_bl_scratch_reuse(VkCommandBuffer cb);
/* a device-local buffer of size bytes or more for the linear side, *cap of them, the same one until a bigger one is
   asked for (vk_bl_barrier orders its uses; the old one lives until the frame's work is done); VK_NULL_HANDLE with *cap
   0 past g_vk.alloc_cap or when memory ran out, the one there was kept for what fits it. vk_bl_scratch_asked: the most bytes asked of it since the last call, which
   counts again from 0: what a test sees of a request the buffer already held */
VkBuffer vk_bl_scratch(u64 size, u64* cap);
u64 vk_bl_scratch_asked(void);
void vk_bl_scratch_trim(void); /* once a present: the scratch buffer goes when it is far bigger than asked lately */

/* owned.c: guest memory the GPU holds (memory/own.c, docs/layers/gpu/ownership.md). An engine's result (VIC's planes, a
   DMA copy's destination, a 2D blit's, inline-to-memory) is a resource: a device-local buffer in the guest's own
   layout, published over the guest bytes it holds. The CPU sees it only when it touches those bytes: the trap lands
   it then. vk_own_init after the device and the frames exist: 0 when the host traps guest memory */
typedef struct VkOwnRes {
    VkBuffer buf;
    DevMem mem;
    u64 size;
    _Atomic u64
        written; /* the graphics submission its last publish's writes were recorded in: a landing waits for that one */
    _Atomic u64
        serial;  /* new with each write: what its bytes hash as (vk_guest_peek), never its address, a freed one's */
    u64 read;    /* buffer.c's count of reads where it is when a draw or dispatch last read it there (buf_get_owned) */
    _Atomic u32 refs; /* the creator's, and one an owned range */
    u32 born;    /* the present it was made at, for the statistics of how long results are kept */
    u32 used;    /* the present it was last written or read at: one left alone for long lands when memory is short
                    (vk_own_trim) */
    u8 borrowed; /* buf is another's (the GPU mirror's): letting go of the last reference frees only this record */
    u8 by;       /* VK_OWN_BY_*: what made it, for the statistics */
    u8 host;     /* buf is in system memory, for want of the device's: not pooled when it is let go */
    u8 no_pool;  /* landed by vk_own_trim for the budget: deferred back to the heap instead of pooled */
    u8 landed;   /* a landing copied from it (owned.c land_note), for the statistics of results let go unread */
    /* Its bytes copied early into host-cached memory (owned.c early_copy): the copy recorded right after the writes,
       in submission early_value, of [early_off, early_off + early_size) of buf. A landing takes them while serial is
       still early_serial (no write since) and that submission is done. early_key is the key it was hot by */
    VkBuffer early;
    DevMem early_mem;
    u8* early_ptr;
    u64 early_off, early_size, early_serial, early_value, early_key;
    struct VkOwnRes* later; /* owned.c's list of those released while another thread held vk_lock */
    /* buf's device address, 0 until an indirect copy or an in-place read asks for it (owned.c res_addr) */
    VkDeviceAddress addr;
} VkOwnRes;
/* owned.c: the resources released while another thread held vk_lock, freed by the next outermost vk_unlock */
extern _Atomic u32 g_vk_own_later_n;
extern _Atomic u32 g_vk_own_held_any;
int vk_own_later_any(void);
static inline int vk_own_later_any_fast(void) {
    return atomic_load_explicit(&g_vk_own_later_n, memory_order_acquire) != 0;
}
void vk_own_release_later(void); /* under vk_lock */
/* this thread's results held while commands not recorded yet read them by address (owned.c res_hold): let go at
   the end of its hold of vk_lock (not at vk_lock_pause), under it */
int vk_own_held_any(void);
static inline int vk_own_held_any_fast(void) {
    return atomic_load_explicit(&g_vk_own_held_any, memory_order_acquire) && vk_own_held_any();
}
void vk_own_release_held(void);
/* what makes a kept result: a dispatch, a draw that writes guest memory, a copy engine, the video engines, a render
   target written back */
enum { VK_OWN_BY_COMPUTE, VK_OWN_BY_DRAW, VK_OWN_BY_COPY, VK_OWN_BY_VIDEO, VK_OWN_BY_TARGET, VK_OWN_BY_N };
/* a resource whose bytes are in buf, at the guest address of each range it owns (the GPU mirror's): one reference */
VkOwnRes* vk_own_res_borrow(VkBuffer buf);
/* r's bytes over [cpu, cpu + size) from off on, published as vk_own_publish_owned does, written by the submission
   r->written names (submitted already: a landing waits for it and nothing recorded since) */
void vk_own_publish_submitted(u64 cpu, u64 size, VkOwnRes* r, u64 off);
/* mirror.c: the pages the mirror took in once their programs were done, published GPU-owned. Where nothing is being
   recorded (a draw being set up, a submission): at the end of a GPU job or a wait, and before the CPU reads them */
void vk_mirror_publish(void);
/* in vk_mirror_publish, which lands the results deferred inside it at its end (vk_buf_land_deferred) */
int vk_mirror_publishing(void);
void vk_buf_land_deferred(void);
/* cmd.c: 1 inside a landing, a frame's recycling or a submission, where nothing may be recorded or submitted */
int vk_rec_unsafe(void);
/* mirror.c: guest memory [cpu, cpu + size) landed from an owner: the mirror's shadow of its pages goes */
void vk_mirror_landed(u64 cpu, u64 size);
/* owned.c: the device address of an owned part's first byte (own_lookup's, own_stage's) in its producer's resource */
u64 vk_own_address(void* res, u64 res_off);
int vk_own_init(void);
void vk_own_log(void); /* statistics: the kept results in use, and the freed buffers in the pool */
/* once a present, with nothing of a draw being set up: the freed buffers no result took for a while go, and when
   device memory is short or the results hold more than an eighth of its budget, the largest results left alone land
   in guest memory, a few a present (owned.c) */
/* memory.c: size bytes of system memory in one allocation found none with room in the heap: 1 when g_vk.alloc_cap
   came down for it, and the caller asks again within the cap */
int vk_alloc_cap_lower(u64 size);
void vk_own_trim(void);
/* at a job's start (a dispatch, a copy), nothing of it set up: with device memory short, the submission being recorded
   ends when it holds freed result buffers the job's results could take (owned.c) */
void vk_own_room(void);
/* for another owner that found no device memory: the pool's free buffers go back to the heap, those the GPU still
   uses in a submission it has waited for first when none is free. 1 when the heap got memory back (vk_lock held) */
int vk_own_make_room(void);
/* guest memory [cpu, cpu + size) watched for the CPU (own_watch), as vk_own_publish traps an owner's: 0, or -1 where it
   can't be (no traps, memory an import holds, memory not in the pool). vk_lock held */
int vk_own_watch(u64 cpu, u64 size);
/* whether the CPU made GPU-owned bytes of guest memory [cpu, cpu + size) land within the last presents presents, or
   touched them under a draw's storage image kept on the GPU (vk_own_cpu_touched) */
int vk_own_cpu_read(u64 cpu, u64 size, u32 presents);
void vk_own_cpu_touched(u64 cpu, u64 size);
VkOwnRes* vk_own_res_new(u64 size, u32 by); /* with the caller's reference; NULL when out of memory */
void vk_own_res_ref(VkOwnRes* r);
void vk_own_res_unref(VkOwnRes* r);
/* r's bytes are written by work recorded in the submission being recorded: a landing of them waits for that
   submission (owned.c own_land). vk_own_publish does it. A writer that keeps an owned range in place, with no new
   publish, calls it itself. Every writer of r records its writes outside rendering passes, after a barrier from what
   read r before (a new r has no readers), and a barrier to all later work before it calls this: what reads r later,
   inside a pass too, reads it where it is with no barrier of its own (buffer.c buf_get_owned, compute.c res_bind).
   The one exception, a draw writing r in place (buffer.c keep_new), stays a pending result until its submission is
   done, and what reads r meanwhile reads that result, with the barriers it takes (gfx_gpu_src). Under vk_lock */
void vk_own_res_wrote(VkOwnRes* r);
/* the guest CPU bytes [cpu, cpu + size) hold r's bytes from off on once the work recorded so far is done: owned, or,
   where the host can't trap them, landed at once (the GPU waited for). With unified memory, copied there on the GPU
   (vk_uma_publish) where one import holds them. Under vk_lock */
void vk_own_publish(u64 cpu, u64 size, VkOwnRes* r, u64 off);
/* the same, owned whatever the memory path: what vk_own_publish does where unified memory can't publish in place, which
   the owned path's own checks take with unified memory too */
void vk_own_publish_owned(u64 cpu, u64 size, VkOwnRes* r, u64 off);
/* guest bytes [gva, gva + size) (by GPU address) for the GPU to read, without landing what it holds: the CPU's
   copied into host (staging memory at `at` in buf), the GPU's copied into buf there by the GPU, recorded in the
   frame's command buffer with the barriers that order them. vk_cpu_read is the same by guest CPU address. Under
   vk_lock */
void vk_guest_read(u64 gva, u64 size, u8* host, VkBuffer buf, u64 at);
/* vk_guest_read for a dispatch that reads the range: up to max runs that results hold, 16 byte aligned, are noted in
   runs (from at, with their device addresses) and not copied, with a barrier recorded before the dispatch's reads of
   them. The count noted (g_vk.has_inplace_loads) */
u32 vk_guest_read_inplace(u64 gva, u64 size, u8* host, VkBuffer buf, u64 at, VkInRun* runs, u32 max);
extern u64 g_vk_inplace_runs, g_vk_inplace_bytes; /* owned.c: runs of results read in place, and their bytes */
void vk_cpu_read(u64 cpu, u64 size, u8* host, VkBuffer buf, u64 at);
/* the guest bytes those reads and vk_guest_read_device took since the last statistics line (vk_own_log), by where they
   came from: copied by the CPU into staging (and of them, those a region of unified memory holds), copied on the GPU
   from their owners (memory/own.c), from regions, from the import of a write in place pending, or from the results
   the renderer has pending (buffer.c), bound where they are, and unmapped (zero). [0] the host staging's, [1] device
   memory's. Under vk_lock */
enum {
    VK_GREAD_CPU,
    VK_GREAD_CPU_REGION,
    VK_GREAD_OWNERS,
    VK_GREAD_REGIONS,
    VK_GREAD_PENDING,
    VK_GREAD_RESULTS,
    VK_GREAD_BOUND,
    VK_GREAD_ZERO,
    VK_GREAD_N
};
void vk_guest_read_counts(u64 counts[2][VK_GREAD_N]);
/* guest bytes [gva, gva + size) for the GPU to read where they are, in place of vk_guest_read's staging: one run of
   guest memory in a region with no page whose newer bytes are elsewhere (uma.c's vk_uma_read_cpu, whose barrier puts
   the read after the writes in place before it), at an offset that is a multiple of align. 1 with the region's buffer
   and the offset; 0 where they are to be staged. Under vk_lock */
int vk_guest_in_place(u64 gva, u64 size, u64 align, VkBuffer* buf, u64* off);
/* the same into device memory (buf, which the CPU doesn't map): 0 when staging has no room */
int vk_guest_read_device(u64 gva, u64 size, VkBuffer buf, u64 at);
/* as vk_guest_read_device into a kept result's buffer: its copies from other results go in one indirect copy where
   the device has them (g_vk.has_copy_indirect) */
int vk_guest_read_owned(u64 gva, u64 size, VkOwnRes* dst, u64 at);
/* the runs [runs[i][0], runs[i][1]) of guest [gva, ...) into dst at the same offsets, with one barrier after them */
int vk_guest_read_owned_runs(u64 gva, const u64 (*runs)[2], u32 n, VkOwnRes* dst);
extern u64 g_vk_publish_reads_cut, g_vk_publish_bytes_skipped; /* surface.c: publishes that read their gaps alone */
extern u64 g_vk_copy_indirect_cmds, g_vk_copy_indirect_copies; /* owned.c: indirect copies, and the copies in them */
/* the same in the submission's upload command buffer (vk_cmd_upload), ahead of its rendering passes, when every byte
   was written before this submission; 0 with nothing recorded otherwise, or when staging has no room */
int vk_guest_read_ahead(u64 gva, u64 size, VkBuffer buf, u64 at);
/* guest bytes [gva, gva + size) into device memory as the GPU sees them: vk_guest_read_device, with the render targets
   drawn over them (vk_rt_overlay). 0 when there is no room */
int vk_guest_read_seen(u64 gva, u64 size, VkBuffer buf, u64 at);
/* guest bytes [gva, gva + size) into dst for change detection, as gmem_read reads them, except that bytes the GPU
   holds come back as a pattern of their owner (which a new owner changes, and the CPU's own bytes replace once it
   touches them): nothing lands */
void vk_guest_peek(u64 gva, void* dst, u64 size);
/* 1 when one GPU-owned range holds all of guest bytes [gva, gva + size), one run of the GPU's page table, with *tag its
   identity at gva as vk_guest_peek writes it there (its owner's serial, the offset in it); else 0 */
int vk_guest_owned_whole(u64 gva, u64 size, u64* tag);
/* 1 when one GPU-owned range holds all of guest bytes [gva, gva + size), one run of the GPU's page table, and its
   owner's serial is serial (that owner, not written since it had that serial); else 0. Under vk_lock */
int vk_guest_owned_by(u64 gva, u64 size, u64 serial);
/* everything recorded so far done before what follows reads or writes what it did (the engines' steps) */
void vk_all_barrier(VkCommandBuffer cb);
/* the same, counted for the statistics by the file that asks (vk_all_barrier_log) */
enum {
    VK_BAR_BLIT,
    VK_BAR_BUFFER,
    VK_BAR_COMPUTE,
    VK_BAR_DMA,
    VK_BAR_NVDEC,
    VK_BAR_PAGESPACE,
    VK_BAR_RENDER,
    VK_BAR_SURFACE,
    VK_BAR_TEXTURE,
    VK_BAR_UMA,
    VK_BAR_N
};
void vk_all_barrier_by(int site, VkCommandBuffer cb);
void vk_all_barrier_log(void);
/* The stages that read or write buffers: indirect arguments, vertex and index input, every shader, the transfers, and
   transform feedback, conditional rendering and indirect copies where the device has them. A barrier between buffers'
   writers and readers names these, not ALL_COMMANDS, which also waits for the color and depth targets' output (images
   alone write there, behind barriers of their own) */
VkPipelineStageFlags2 vk_buffer_stages(void);
/* rows rows of row_bytes from src (rows src_pitch apart) over dst's rows (dst_pitch apart), a region a row; a negative
   pitch steps down from row 0's offset */
void vk_copy_rows(VkCommandBuffer cb, VkBuffer src, u64 src_at, i64 src_pitch, VkBuffer dst, u64 dst_at, i64 dst_pitch,
                  u32 row_bytes, u32 rows);

/* texconv.c: a format the host can't take as it is (f->conv but ASTC, and packed depth and stencil), converted on the
   GPU (gpu/texture/texconv.comp) from linear rows of its guest texels or blocks into rows a copy into the image
   takes */
int vk_tc_converts(const VkFmt* f);
/* the conversion's shape for a row w texels wide: units (invocations) a row, the output's row in texels (padded to
   whole units: a copy's bufferRowLength) and its bytes a texel (a depth aspect's for depth), output rows a row of
   units (4 for a row of blocks), whether a stencil aspect follows the depth one, what the input's pitch must be
   a multiple of (the input rows are read in whole units), and the units of it one submission may hold (0: any; an
   encoder's, whose rows go in pieces then, vk_submit_split between them) */
typedef struct {
    u32 units, out_texels, out_bpp, out_rows, stencil, in_align, submit_units;
} VkTcShape;
VkTcShape vk_tc_shape(const VkFmt* f, u32 w);
/* the output's bytes for rows rows of units of slices slices: depth rows, then as many of stencil bytes */
u64 vk_tc_out_size(const VkTcShape* s, u32 rows, u32 slices);
/* records the conversion of rows rows of units (of texels, or blocks) of slices slices, w texels wide, from rows
   in_pitch bytes apart at in_at in in to out_at in out (offsets and pitch multiples of 4). Between vk_bl_barrier
   calls as vk_bl_move is. 0 when the device's limits don't allow it (said once) */
int vk_tc_convert(VkCommandBuffer cb, const VkFmt* f, u32 w, u32 rows, u32 slices, VkBuffer in, u64 in_at, u32 in_pitch,
                  VkBuffer out, u64 out_at);
/* the same for a frame vi presents from memory, of vi's pixel format fmt (Android's: 2 RGBX8888, 4 RGB565, 5
   BGRA8888, 6 RGBA5551, 7 RGBA4444) to RGBA8 rows of the shape's out_texels; vk_tc_vi_converts is 0 for RGBA8888,
   which needs no conversion, and formats vi doesn't have */
/* NV12's chroma rows from FFmpeg's U and V planes (rows in_pitch bytes apart at u_at and v_at in in): pairs pairs a
   row, rows rows, into out at out_at, rows out_pitch bytes apart (offsets and pitches multiples of 4; the rows are
   written in whole words: pairs rounded up to 4). 0 past the device's limits */
int vk_tc_nv12_uv(VkCommandBuffer cb, u32 pairs, u32 rows, VkBuffer in, u64 u_at, u64 v_at, u32 in_pitch, VkBuffer out,
                  u64 out_at, u32 out_pitch);
/* the bytes of SPIR-V the pipeline of a conversion of mode (texconv_modes.glsl's TC_*) compiles from, its first pass's
   for the ASTC build */
u64 vk_tc_spirv_bytes(u32 mode);
/* what the build f's conversion runs in its pass `pass` is, as its errors name it: "" for the plain one, " (its ASTC
   build's third pass for Mali, with packed dot products)" (the ASTC build's passes are 0 to 2, the others' 0) */
const char* vk_tc_build_name(const VkFmt* f, int pass);
/* the DMA copy engine's remap (gpu.h's GpuDmaOp) of lines lines: each line in at in_at + y * in_pitch (bytes, any
   alignment), out at out_at + y * out_pitch (words), which holds the destination's own bytes already for the
   components that keep them. 0 past the device's limits */
int vk_tc_dma_remap(VkCommandBuffer cb, const GpuDmaOp* o, u32 lines, VkBuffer in, u64 in_at, i64 in_pitch,
                    VkBuffer out, u64 out_at, u32 out_pitch);
/* the 2D blit's gather (gpu.h's GpuBlit): rows rows of nb bytes into out at out_at (rows out_pitch bytes apart, a
   multiple of 4), pixels of bpp bytes from source rows in_pitch bytes apart at src_at in in, through the column and
   row tables at col_at and row_at in in (words, multiples of 4), converted between float formats when fmt is
   GpuBlit's (GPU_BLIT_FLOAT). in is bound from 0. 0 past the device's limits */
int vk_tc_blit(VkCommandBuffer cb, u32 bpp, u32 fmt, u32 nb, u32 rows, VkBuffer in, u64 in_size, u64 src_at,
               u32 in_pitch, u64 col_at, u64 row_at, VkBuffer out, u64 out_at, u32 out_pitch);
/* index buffers Vulkan can't read (texconv_modes.glsl's TC_INDEX_*): n elements (index pairs, indices or quads) from
   in_size bytes at in_at in in into out_size bytes at out_at in out, with the guest's restart index restart and
   remap as the mode says (offsets multiples of 4; in_size 0 binds a word). 0 past the device's limits */
int vk_tc_index(VkCommandBuffer cb, u32 mode, u32 remap, u32 restart, u32 n, VkBuffer in, u64 in_at, u64 in_size,
                VkBuffer out, u64 out_at, u64 out_size);
/* a vertex stream of len bytes at in_at in in, its vertices in_stride bytes apart, written to out at out_at with them
   out_stride apart (a multiple of 4: TC_RESTRIDE), nv vertices. in must hold every word the stream touches; out_at is
   a multiple of 4. 0 past the device's limits */
int vk_tc_restride(VkCommandBuffer cb, u32 in_stride, u32 out_stride, u32 nv, VkBuffer in, u64 in_at, u64 len,
                   VkBuffer out, u64 out_at);
int vk_tc_vi_converts(u32 fmt);
VkTcShape vk_tc_vi_shape(u32 fmt, u32 w);
int vk_tc_convert_vi(VkCommandBuffer cb, u32 fmt, u32 w, u32 rows, VkBuffer in, u64 in_at, u32 in_pitch, VkBuffer out,
                     u64 out_at);

/* astc.c: decode a level of one layer of t, or a region of it, w x h x depth texels at (x, y) of it, into it: x and y
   on its blocks, and on 4x4 ones for a BC7 image, whose region ends on them too or at the level's edge (astc_bc7.comp
   encodes a block from its own texels, the last one repeated past a strip's edge). The blocks come from rows(ctx, cb,
   z, nz, y, n, &buf, &off): block rows y to y + n (of the region) of slices z to z + nz, tightly packed, 16 bytes a
   block, a slice's after another's, in buf at off (aligned for a storage buffer) once what rows recorded into cb is
   done. They are asked for
   a strip at a time, so a level is never all in memory at once. 0 when staging ran out (the level is left out, and
   the caller tries again later); rows returns 0 for that too. The caller ends rendering and moves t to
   TRANSFER_DST_OPTIMAL first. A guest read while staging lands GPU results, and landing can submit the frame's
   command buffer, which ends the one cb names: rows then stores the buffer recording now through cb, and the caller
   records the rest of the strip there. content: for a whole level into a BC7 image that vk_astc_cached takes, the
   part of its BC7 key its guest bytes make (texture.c's astc_content), else NULL. With it the level's blocks come from
   the BC7 cache when they are there, with no decode and no encode, and an encode's blocks go into the cache once its
   submission is done (vk_astc_frame_done) */
typedef int (*VkAstcRows)(void* ctx, VkCommandBuffer* cb, u32 z, u32 nz, u32 y, u32 n, VkBuffer* buf, u64* off);
/* The ASTC stream: the uploads of new ASTC textures recorded for the compute queue, where the device has one of its
   own, so that their decodes and encodes run beside the graphics queue's work and an upload's pace waits for them
   alone. Each graphics submission submits what the stream recorded first and waits for it (cmd.c's submit), so the
   frame's staging, descriptor sets and readback ring that the stream uses live until it is done. Only a texture that
   no graphics work has used yet (layout undefined) goes there, its guest bytes all the CPU's (texture.c's
   astc_stream_guest): nothing on the graphics queue writes what the stream reads, or reads what it writes.
   vk_astc_stream_fits: t can go to the stream; vk_astc_stream_cmd: the stream's command buffer, begun;
   vk_astc_stream_on: cb is it; vk_astc_stream_submit: what it recorded to the compute queue, the next graphics
   submission waiting for it (g_vk_astc_sem at g_vk_astc_wait_value); vk_astc_stream_bl: the stream's own scratch
   buffer for the block linear moves of its uploads (vk_bl_scratch's) */
int vk_astc_stream_fits(const Surf* t);
VkCommandBuffer vk_astc_stream_cmd(void);
int vk_astc_stream_on(VkCommandBuffer cb);
void vk_astc_stream_submit(void);
VkBuffer vk_astc_stream_bl(u64 size, u64* cap_out);
extern VkSemaphore g_vk_astc_sem;
extern u64 g_vk_astc_wait_value;
int vk_astc_upload(VkCommandBuffer cb, Surf* t, u32 x, u32 y, u32 w, u32 h, u32 depth, u32 level, u32 layer,
                   VkAstcRows rows, void* ctx, const u64* content);
/* the same for a whole level of layers layers of a 2D array from layer, as a 3D level's slices: rows's z and nz count
   layers from layer, and a strip takes as many as the scratch holds. A layer at a time, a small level is too little
   work to fill the GPU and each layer's encoder dispatch waits for the one before (docs/layers/gpu/astc.md) */
int vk_astc_upload_layers(VkCommandBuffer cb, Surf* t, u32 w, u32 h, u32 level, u32 layer, u32 layers, VkAstcRows rows,
                          void* ctx, const u64* content);
/* The ASTC blocks a texture held as BC7 keeps while its image is RGBA8, for its BC7 image made between frames
   (texture.c's vk_tex_later_frame): vk_astc_keep gives t the buffer for them (1 when it has one), and from then on
   vk_astc_upload and vk_astc_upload_layers copy each strip they decode into its place there, a region's too.
   vk_astc_unkeep lets it go, once what the GPU still does with it is done. vk_astc_kept_bytes: the bytes kept now.
   vk_bc7_encode_kept: slices z to z + nz of level `level` of t (its layers, or a 3D level's depth slices), ASTC block
   rows y to y + n of them, from what t keeps straight into BC7 blocks (astc_bc7.comp), copied into the same place of
   dst, a BC7 image of t's shape in TRANSFER_DST_OPTIMAL: the blocks an upload straight to BC7 makes. y is a multiple
   of vk_bc7_kept_unit(t), the block rows after which a 4x4 block starts on a block row again (1, 2 or 4), and n too
   unless the strip ends the level; more than one slice are whole ones; the strip's BC7 blocks are vk_bc7_strip_blocks
   at most. 0 when no descriptor set is left. vk_bc7_encode_kept_levels: levels whole levels from `level` on, every
   slice and row of each, the same way in one encode and one copy where each level took its own: levels of one
   encoder build (vk_bc7_build), vk_bc7_strip_blocks at most in all */
int vk_astc_keep(Surf* t);
void vk_astc_unkeep(Surf* t);
u64 vk_astc_kept_bytes(void);
u32 vk_bc7_kept_unit(const Surf* t);
int vk_bc7_encode_kept(VkCommandBuffer cb, Surf* t, VkImage dst, u32 level, u32 z, u32 nz, u32 y, u32 n);
int vk_bc7_encode_kept_levels(VkCommandBuffer cb, Surf* t, VkImage dst, u32 level, u32 levels);
/* The same blocks kept, while it is not known yet, for the GPU's read of what they hold (texture.c's kind_frame,
   gpu/texture/astc_kind.h). vk_astc_kind_read: astc_kind.comp over every level of every layer of what t keeps, after
   the copies into it, its words (four a level of each layer, layer after layer: the first block of each kind bit in
   the CPU walk's order, ~0u for none) on their way back to the host in the readback ring: its slot plus one, 0 when
   none was recorded (no memory, staging or descriptor set, or past the device's limits). vk_astc_kind_words: the
   words, once the submission recorded then is done (vk_astc_frame_done); NULL before. vk_astc_kind_release: the slot
   free again. vk_astc_bcn_kept: every level of every layer of dst, an image of t's shape in BC1, BC4 or BC5 (kind 1, 4
   or 5) in TRANSFER_DST_OPTIMAL, made from what t keeps (astc_bcn.comp): the blocks an upload straight to that format
   makes. 0 when a level is past the device's limits or no descriptor set is left */
u32 vk_astc_kind_read(VkCommandBuffer cb, const Surf* t);
const u32* vk_astc_kind_words(u32 slot);
void vk_astc_kind_release(u32 slot);
int vk_astc_bcn_kept(VkCommandBuffer cb, Surf* t, VkImage dst, u32 kind);
/* A level of ASTC encoded again as BC7 with VK_BC7_FAST_TEXELS texels or more takes the encoder's fast build, which
   keeps mode 6 where it is close and tries every mode on the other blocks, and one of VK_BC7_MODE6_TEXELS or more its
   build of mode 6 alone (bc7_encode.glsl's SNX_BC7_FAST). vk_bc7_build: the build for a level of w x h texels and d
   slices of a volume (1 else): 0 the full one, 1 the fast one, 2 mode 6 alone (3, the quick one, is astc.c's for a very
   large level: vk_astc_quick). VK_BC7_FAST_TEXELS 0: every level takes
   the fast build, which a batch of small levels encoded with the full one held a frame for seconds without. The fast
   build is about 15 times faster than the full one, for the loss that docs/layers/gpu/astc.md measures (50.7 vs 53.8
   dB) */
#define VK_BC7_FAST_TEXELS  0u
#define VK_BC7_MODE6_TEXELS (8192u * 8192u)
u32 vk_bc7_build(u32 w, u32 h, u32 d);

/* bc7_cache.c: the BC7 blocks of ASTC levels encoded before, kept in memory while the game runs: the levels used
   most, up to a bound. VK_BC7_ENCODER_VERSION goes into every key: bump it when what the encoder writes changes, as a
   level's choice of build does */
#define VK_BC7_ENCODER_VERSION 2
/* content (two words, zero to start) with n bytes at p mixed in: an ASTC level's guest bytes and its layout's words */
void vk_bc7_content(u64 content[2], const void* p, u64 n);
/* what else changes a level's blocks: its size, its slices (depth) or layers, the footprint, the sRGB decode mode and
   the encoder's build (vk_bc7_build) */
typedef struct {
    u32 w, h, depth, layers, bw, bh, srgb, build;
} VkBc7Level;
void vk_bc7_key(const u64 content[2], const VkBc7Level* lv, u64 key[2]);
/* the cache started, empty, holding max bytes of blocks at most (0: an eighth of the machine's memory, from 64 MiB to
   2 GiB, 256 MiB where the system doesn't tell): 0 when there is none (no memory for its table) */
int vk_bc7_cache_open(u64 max);
void vk_bc7_cache_close(void);
/* a file an earlier version kept the cache in (shader_cache/<game>.vkbc7, its .idx), where there is one at path: said
   in the log with its path and size, and left as it is. 1 when there was one */
int vk_bc7_cache_old_file(const char* path);
u64 vk_bc7_cache_max(void);              /* the bound of the cache that is open, 0 with none */
u64 vk_bc7_cache_find(const u64 key[2]); /* the bytes of key's blocks, 0 when they aren't held */
/* key's blocks, size bytes of them, into dst: 0 when they aren't held */
int vk_bc7_cache_read(const u64 key[2], u8* dst, u64 size);
/* key's blocks, size bytes of them, put into dst on the recording thread, then copied from buf (dst is at off in mem
   and buf) into img, in layout, by copy there (none when img is VK_NULL_HANDLE): before the commands that cb gets after
   this, and before its submission. cb must go through that thread (vk_rec_ring). 1 when it is queued; 0 when they
   aren't held (the level is encoded then); -1 when there is no such thread (read them with vk_bc7_cache_read) */
int vk_bc7_cache_read_later(VkCommandBuffer cb, const u64 key[2], u64 size, u8* dst, DevMem mem, u64 off, VkBuffer buf,
                            VkImage img, VkImageLayout layout, const VkBufferImageCopy* copy);
/* key's blocks, size bytes at p, counted as a use of the level and kept where they have room: the room left under the
   bound, or that of held levels used less, none of which the last two presents used. Not kept otherwise */
void vk_bc7_cache_put(const u64 key[2], const u8* p, u64 size);
/* the blocks of every level last used before the present `before` (vk_present_before) freed, their counts kept: the
   bytes that went (vk_mem_release_run, at the system's low memory word) */
u64 vk_bc7_cache_release(u32 before);
typedef struct {
    u64 hits, stored;  /* reads; levels whose blocks were kept */
    u64 evicted;       /* levels whose blocks went for one used more */
    u64 refused;       /* encodes not kept: no held level was used less */
    u64 released;      /* bytes freed at the system's low memory word */
    u64 bytes, levels; /* held now; keys met, held or not */
} VkBc7CacheStats;
void vk_bc7_cache_stats(VkBc7CacheStats* s);
/* bc7_choices.c: the BC7 encoder's choices by level (vk_bc7_key's key), a word a block, 0 where none is known: the
   level's words, NULL where none are kept for a level of n blocks (find), or made zero for one (take: NULL where
   there is no memory); a strip's come back from its encode (put: count words from block first); a strip's blocks
   given choices, of which known had one (given); the levels and bytes kept, and the blocks given and known so far
   (stats); the game's file read as the device starts (load: the levels read; its path kept) and written there at the
   exit (save) */
u16* vk_bc7_choices_find(const u64 key[2], u64 n);
u16* vk_bc7_choices_take(const u64 key[2], u64 n);
void vk_bc7_choices_put(const u64 key[2], u64 n, u64 first, const void* got, u64 count);
void vk_bc7_choices_given(u64 blocks, u64 known);
void vk_bc7_choices_stats(u64* levels, u64* bytes, u64* given, u64* known);
/* the bytes the BC7 encoder's kept choices may take, in memory and in the game's file (bc7_choices.c) */
u64 vk_bc7_choices_cap(void);
/* The encoder's strips between frames (the levels a texture keeps for its BC7 image) timed on the GPU since the
   start, as the fast build's are (VK_BC7_TIMED more pairs): the strips and the ns, blocks and blocks given a kept
   choice of those, and apart the strips whose every block had a kept choice and those with none (the whole search);
   untimed: strips that found no pair free */
typedef struct {
    u64 strips, ns, blocks, known, all_ns, all_blocks, none_ns, none_blocks, untimed;
} VkBc7LaterTime;
void vk_bc7_later_time(VkBc7LaterTime* t);
u64 vk_bc7_choices_load(const char* path);
void vk_bc7_choices_save(void);
u64 vk_bc7_strip_blocks(void); /* the BC7 blocks vk_bc7_encode_kept makes at once at most */
/* the image levels (or regions of them) uploaded as BC7 so far, the levels the BC7 cache gave (here or between frames),
   their bytes, and the bytes they would have taken as RGBA8 */
void vk_astc_stats(u64* levels, u64* hits, u64* bytes, u64* rgba8_bytes);
u64 vk_astc_bc7_copies(void); /* BC7 levels copied from another texture's image in place of a BC7 cache read */
/* An ASTC texture whose blocks hold no more than BC1, BC4 or BC5 do (gpu/texture/astc_kind.h; texture.c picks it under
   astc_textures's BC7) is held in that format, uploaded straight to it by vk_astc_upload (astc_bcn.comp), no RGBA8 image
   before it: its encoders are a pass each, near the decoder's cost. vk_astc_bcn: 1, 4 or 5 for such a texture's image
   format, BC1 (RGBA, sRGB or not), BC4 or BC5 (UNORM), 0 for any other; vk_astc_bcn_name its name. vk_astc_bcn_stats:
   the levels (or regions) uploaded as BC1, BC4 and BC5 so far, their bytes and what they would take as RGBA8 */
u32 vk_astc_bcn(VkFormat f);
const char* vk_astc_bcn_name(u32 kind);
void vk_astc_bcn_stats(u64 levels[3], u64 bytes[3], u64 rgba8_bytes[3]);
/* What astc_textures's BC7 found an ASTC texture's blocks to hold, read from their endpoint modes on the GPU after it is
   made or loaded again (texture.c's vk_tex_kind_frame, gpu/texture/astc_kind.h): the BCn format they take (luminance in
   sRGB BC1, as BC4 has no sRGB), or why none does and the texture is held as BC7 as the rest (colour with alpha,
   colour on more than one line a 4x4 block, luminance with alpha in sRGB, which BC5 has not, the error colour or HDR,
   or blocks not read: a sparse texture, no room to keep its blocks, or reads that never came back) */
enum {
    VK_ASTC_KIND_BC4,
    VK_ASTC_KIND_BC5,
    VK_ASTC_KIND_BC1,
    VK_ASTC_KIND_SRGB_GREY,
    VK_ASTC_KIND_COLOUR_ALPHA,
    VK_ASTC_KIND_LINES,
    VK_ASTC_KIND_SRGB_ALPHA,
    VK_ASTC_KIND_OTHER,
    VK_ASTC_KIND_UNREAD,
    VK_ASTC_KIND_N
};
/* a texture's blocks read in ns of the CPU's time: as it is made, its kind from the GPU or the memo of bytes read
   before (again 0), or loaded whole again while held as BC1, BC4 or BC5 (1 the same format, 2 another);
   vk_astc_kind_name: what the log calls an outcome; vk_astc_kind_say: their counts, the time and the memory, with the
   stats every 600 presents */
void vk_astc_kind_seen(int outcome, u64 ns, int again);
const char* vk_astc_kind_name(int outcome);
void vk_astc_kind_say(void);
/* The BC7 cache of ASTC levels (astc.c over bc7_cache.c). vk_astc_cache_open: the cache started, empty (pipeline.c,
   where the GPU samples BCn but not ASTC). vk_astc_cached: a level of w x h texels and
   depth slices or layers goes through it (the cache open, its blocks VK_BC7_CAPTURE_BYTES or less).
   vk_bc7_level_key: the key of a level of that shape, footprint bw x bh, sRGB decode mode and encoder build (from
   content, its guest bytes' part). vk_astc_frame_done: the submission sub is done, and the blocks encodes in it read
   back go into the cache (cmd.c's landing). vk_bc7_cache_level: level `level` of t's BC7 image
   (TRANSFER_DST_OPTIMAL), w x h texels and slices layers or 3D slices, copied from the cache: 0 when its blocks aren't
   there.
   vk_bc7_capture_level: that level's blocks, which the encoder wrote whole (texture.c, between frames), read back for
   the cache: 0 when there is no room for them now. VK_BC7_CAPTURE_BYTES bounds the blocks read back at once, which
   bounds the readback ring's growth and is the most a level's blocks are to be cached */
#define VK_BC7_CAPTURE_BYTES (32ull << 20)
void vk_astc_cache_open(void);
/* the game's BC7 cache opened, where pipeline.c put it off (Auto holding them as RGBA8 as the device started): once */
void vk_pipeline_bc7_cache(void);
int vk_astc_cached(u32 w, u32 h, u32 depth);
void vk_bc7_level_key(const u64 content[2], u32 w, u32 h, u32 depth, u32 layers, u32 bw, u32 bh, int srgb, u32 build,
                      u64 key[2]);
void vk_astc_frame_done(u64 sub);
int vk_bc7_cache_level(VkCommandBuffer cb, Surf* t, const u64 key[2], u32 level, u32 w, u32 h, u32 slices, int is3d);
int vk_bc7_capture_level(VkCommandBuffer cb, VkImage img, const u64 key[2], u32 level, u32 w, u32 h, u32 slices,
                         int is3d);
u64 vk_astc_dispatches(void); /* the BC7 encoder's dispatches so far */
u64 vk_astc_barriers(void);   /* the barriers astc.c recorded so far */
/* A very large level (astc_quick_mtexels or more megatexels, every layer of a 2D array and slice of a 3D level
   counted) held as BC7 at load takes the encoder's quick build in the frame that uploads it, and its fast build is made
   in the background (astc.c). vk_astc_quick: whether a level of w x h texels and depth slices or layers is one, with
   the BC7 cache open, whose fast build goes into the cache in pieces whatever its size (texture.c keys it as it keys a
   level vk_astc_cached takes). vk_astc_background: after a present's submission (vk_lock), the levels whose pieces are
   all stored ended (their snapshots freed), and with astc_background on a piece encoded on the GPU in a submission of
   its own once the last one is done. vk_astc_background_drain: until every
   background encode is done (tests: there are no presents). vk_astc_forget: t's image no longer holds what the upload
   of a level wrote there (another upload of it), or of any (~0u: t is freed), so the background encodes of those
   levels go on into the cache alone. g_vk_astc_hit_ns: the time a very large level's hit may take reading its pieces,
   ns (astc.c's BG_HIT_NS; tests set it) */
int vk_astc_quick(u32 w, u32 h, u32 depth);
void vk_astc_background(void);
void vk_astc_background_drain(void);
void vk_astc_forget(const Surf* t, u32 level);
/* very large levels encoded quickly, those given to the background and those it finished, those still in it, and
   those whose fast build came from the cache; the pieces stored, the pieces the GPU encoded, and those loaded from the
   cache after a hit ran out of time */
typedef struct {
    u64 quick, made, finished, pending, hits, stored, gpu_pieces, loaded;
} VkAstcBackground;
void vk_astc_background_stats(VkAstcBackground* s);
extern u64 g_vk_astc_hit_ns;
/* The size from which a level held as BC7 at load is very large (astc_quick_mtexels, gpu/texture/astc_bc.h
   snx_astc_quick_texels): the encoder's fast build is timed on the GPU, a pair of timestamps around a dispatch,
   up to VK_BC7_TIMED at once, and each pair's time goes in when its submission is done (vk_astc_frame_done).
   vk_astc_quick_timed: a dispatch of the fast build took ns of the GPU's time over texels (the landing's, or a test's
   own times). vk_astc_quick_texels: the size in effect, in texels (0: never), and the times summed so far.
   vk_astc_quick_say: the size and where it came from, for the stats of the last 600 presents.
   vk_astc_quick_measure(0) keeps the setting's size whatever was timed and times nothing, for the tests whose levels
   are made to sit on either side of it, and 1 goes back to the times (the default); it gives what it had */
#define VK_BC7_TIMED 32
void vk_astc_quick_timed(u64 ns, u64 texels);
u64 vk_astc_quick_texels(u64* ns, u64* texels);
void vk_astc_quick_say(void);
int vk_astc_quick_measure(int on);
/* Internal ASTC, BC7, block-linear, conversion, multisample and depth-packing pipelines, apart from guest shaders.
   Both functions run under vk_lock. Cumulative time is in nanoseconds, including time inside the driver. */
void vk_texture_pipeline_made(u64 ns);
void vk_texture_pipeline_stats(u64* count, u64* ns);
/* the bytes of the ASTC textures decoded to RGBA8 so far (astc_textures=1, or a GPU without BCn) */
u64 vk_astc_rgba8_bytes(void);

/* vic.c: the VIC composition as a compute shader, recorded in the frame's command buffer, its output planes
   published (vk_own_publish): 1 when composed, 0 when rows of it could not be (said, with the bytes they lacked). A
   job bigger than one buffer goes in bands of rows. Takes vk_lock */
int vk_vic_compose(const VicJob* j);
/* nvdec.c: an NVDEC picture into its surfaces on the GPU (gpu.h's NvdecPic): staged rows (chroma interleaved there)
   or a Vulkan Video picture's planes copied out of its image, both planes swizzled there, the surfaces published
   (vk_own_publish). 1 when written; takes vk_lock. vk_nvdec_hw_device: the renderer's nvdec_hw_device */
int vk_nvdec_write(const NvdecPic* p);
void* vk_nvdec_hw_device(u32 codec);
/* dma.c: a launch of the DMA copy engine on the GPU (gpu.h's GpuDmaOp), its destination published: 1 when done, 0
   when it could not be (said, with the bytes it lacked). A launch bigger than one allocation, or whose scratch is
   bigger than VK_PART_SHARE of one, goes in bands of lines. Takes vk_lock. vk_dma_stats: the launches so far, the
   bands the big ones took, and the guest bytes they read and wrote: a pitch linear side's lines, a block linear one's
   tiles (the blocks of its lines' GOB columns) */
int vk_dma_copy(const GpuDmaOp* o);
void vk_dma_stats(u64* copies, u64* bands, u64* bytes);
void vk_dma_log(void); /* the statistics of the launches since the last report, with those apart from the one before */
/* A transfer that may be more than one buffer can hold (cap: g_vk.alloc_cap, or less), taken in bands of lines: the
   DMA's copies, the 2D engine's blits (blit.c), VIC's jobs (vic.c). need(user, y, n): the most bytes one of the
   buffers of lines [y, y + n) takes. A band ends where its end, counted from base, is a multiple of unit (a block
   linear side's rows of blocks). split: in bands even when all the lines fit the cap, for a transfer that would grow a
   buffer which stays (the scratch of the DMA's copies and of the blits) */
typedef struct {
    u64 cap;
    u32 unit, base;
    u64 (*need)(const void* user, u32 y, u32 n);
    const void* user;
    int split;
} VkBands;
/* the lines from y on (left of them) the next band takes: all of them when they are the first, fit the cap and b
   isn't split, else as many as fit VK_PART_SHARE of it, at least a unit. *most: the bytes the band needs, more than
   the cap when even a unit is */
u32 vk_band(const VkBands* b, u32 y, u32 left, u64* most);
/* memory for the DMA engine's copies of sources at submission, which the copy reads in place (Renderer.snap_alloc and
   snap_free, from any thread), and the bytes it holds */
u8* vk_snap_alloc(u64 len, u64* id);
void vk_snap_free(u64 id);
u64 vk_snap_bytes(void);
/* blit.c: a 2D blit from memory on the GPU (gpu.h's GpuBlit), its destination published: 1 when done, 0 when rows of
   it could not be (said, with the bytes they lacked). A blit bigger than one allocation goes in bands of rows. Takes
   vk_lock */
int vk_blit_mem(const GpuBlit* b);
/* msaa.c: a multisampled surface's samples moved between its image and the guest's layout of them (sample i of pixel
   (x, y) at texel (x X + i % X, y Y + i / X) of a surface X by Y times its size, DS_MSAA_), through a single-sampled
   image of that size (the grid), by draws. Under vk_lock, outside a rendering pass (they end an open one) */
int vk_ms_moves(const Surf* s); /* s's samples can move: multisampled, unscaled, with a raw view (Surf.ms_raw) */
/* rows of layer's samples from the guest's row y0 drawn into a new grid of s's move format, rows high (its row 0 is
   row y0), left in TRANSFER_SRC_OPTIMAL for copies recorded in this frame (it is freed with it): VK_NULL_HANDLE when
   they can't be */
VkImage vk_ms_unpack(VkCommandBuffer cb, Surf* s, u32 layer, u32 y0, u32 rows);
u64 vk_ms_unpacked(void); /* the grid texels vk_ms_unpack has drawn so far (tests) */
/* layer's samples drawn from a grid loaded with rows of pitch bytes from off in buf: 0 when they can't be (a depth
   surface's never are) */
int vk_ms_pack(VkCommandBuffer cb, Surf* s, u32 layer, VkBuffer buf, u64 off, u32 pitch);
/* surface.c: a multisampled surface's samples loaded from guest memory (a texture's upload): 0 when they can't be */
int vk_ms_load(Surf* s);

/* n little-endian words of a texture or sampler header in guest memory at gva as host numbers, as gmem_read reads them.
   No program writes headers, so a program's pending write in place that covers them isn't waited for: one game's
   dispatches found one over their headers in each frame, and the wait held the GPU thread for about 20 ms of each
   frame with the GPU idle behind it */
static inline void vk_gmem_words(u64 gva, u32* w, u32 n) {
    vk_uma_gpu_reads(1);
    gmem_read(gva, w, (u64)n * 4);
    vk_uma_gpu_reads(0);
    snx_le32_array(w, n);
}

/* texture.c */
void vk_render_forget_state(void);     /* the next draw sets all its state again (another pipeline or state was set) */
Surf* vk_tex_from_tic(const u32* tic); /* tic: the header's words as host numbers */
/* whether t is one of render target rt's copies (its crops, rt_guest's), which a lookup refreshes from rt's pixels */
int vk_tex_is_copy_of(const Surf* t, const Surf* rt);
/* Writable resolution bypasses read-only render-target crop snapshots. */
Surf* vk_tex_from_tic_storage(const u32* tic);
/* a texture vk_tex_from_tic returned for an unchanged header, checked again as it would be: memory written since, what
   targets drew into it. NULL when it can't be drawn now */
Surf* vk_tex_recheck(Surf* t);
Surf* vk_tex_from_tic_raw(const u32* tic); /* UINT view of raw RGBA8 texel bytes */
/* vk_tex_from_tic, or with raw vk_tex_from_tic_raw, for a compute program or a stage before the fragment's, whose
   fetches, size queries and storage images count the guest's texels: a scaled render target (resolution= other than
   1) comes as a copy of the guest's size, and as the scaled image itself only where no such copy can be made */
Surf* vk_tex_from_tic_guest(const u32* tic, int raw);
/* a view of s as the shader declares it, sRGB or linear (color formats that have both), with a component mapping;
   VK_NULL_HANDLE when the image can't be viewed that way */
/* stencil: a depth/stencil surface's stencil aspect instead of its depth */
VkImageView vk_tex_view(Surf* s, VkImageViewType type, int srgb, const VkComponentMapping* map, int stencil);
/* why s has no view of type, NULL when it can have one: what vk_tex_view checks before it asks the driver */
const char* vk_tex_view_refusal(const Surf* s, VkImageViewType type);
/* a view type's name in a message: "2D", "cube array"... */
const char* vk_view_type_name(VkImageViewType type);
/* the format of s's views, its sRGB form when srgb (a depth format stays) */
VkFormat vk_tex_view_format(const Surf* s, int srgb);
int vk_tex_storage_alias(VkFormat f);
/* One selected mip for storage; the sampled view retains the complete chain. */
VkImageView vk_tex_storage_view(Surf* s, VkImageViewType type);
/* an empty texture of a view type: num 0 float, 1 unsigned, 2 signed integer, 3 depth at 1.0 (shadow samplers);
   ms: a multisampled one (2D and 2D array views, not depth) */
VkImageView vk_null_view(VkImageViewType type, int num, int ms);
/* Whether the header tic names no texture by itself: an empty one (word 0 nought, whose four swizzles read zero on
   the console whatever its format) or one of a format the renderer has no Vulkan format for. A sampled slot reads the
   null texture (vk_null_view) in its place, and the draw goes on */
int vk_tic_names_none(const u32* tic);
/* 1 the first time a slot reads the null texture for the header at tic_at, for the first 64 headers: the caller says
   which slot, the header's address and what it reads in its place, once for each header */
int vk_null_header_first(u64 tic_at);
/* no header said yet: a test's checks of those lines start from none */
void vk_null_headers_forget(void);
/* The texture table (table.c): the set of ShCaps.tex_table, with a slot for each sampled view in a layout and for each
   sampler. vk_table_init says if the device can hold it (and why not, in why), and makes it */
int vk_table_init(char* why, size_t size);
/* the bytes of the table's own descriptor buffer, 0 without one: they count in the device's descriptor buffer address
   spaces with the arena's (descriptors.c's arena_shared, after vk_table_init) */
VkDeviceSize vk_table_descriptor_bytes(void);
/* the push constant bytes of a draw's pipeline layouts (pipeline.c) */
u32 vk_push_bytes(void);
/* With ShCaps.gbuf_address (table.c): the scratch words that an access past a global buffer's length goes to, made
   by vk_table_scratch_init, and a buffer's device address */
int vk_table_scratch_init(void);
u64 vk_table_scratch(void);
u64 vk_buffer_address(VkBuffer b);
VkDescriptorSetLayout vk_table_layout(void);
VkDescriptorSet vk_table_set(void);
/* each texture's word, view slot | sampler slot << SNX_TABLE_SAMPLER_SHIFT, under one lock: 0 where views[i] is 0. 0
   when the table is full */
int vk_table_words(const VkImageView* views, const VkImageLayout* layouts, const VkSampler* samplers, u32 n,
                   u32* words);
/* vk_table_words where each view and sampler already has its near entry: 0 where one hasn't */
int vk_table_words_near(const VkImageView* views, const VkImageLayout* layouts, const VkSampler* samplers, u32 n,
                        u32* words);
/* a view that is destroyed now (vk_image_view_destroy): its slots are free again */
void vk_table_forget_view(VkImageView view);
/* The pool map's use of the table (ShCaps.pool_map): image slot 0 and sampler slot 0 kept for the null texture and
   the default sampler (vk_table_reserve_null, at the table's start, before any slot is given), written by
   vk_table_null once; and a slot a draw took through the map, which keeps it from going back to the free stack while
   frames in flight read it (vk_table_touch) */
void vk_table_reserve_null(void);
int vk_table_null(VkImageView view, VkSampler sampler);
extern u64 g_vk_table_slot_frame[];
void vk_table_touch(u32 image_slot);
#define vk_table_touch_fast(slot)                                                                                      \
    do {                                                                                                               \
        const u32 s_ = (slot);                                                                                         \
        if (s_ < SNX_TABLE_IMAGES) g_vk_table_slot_frame[s_] = vk_frame_id_fast();                                     \
    } while (0)
/* An image slot a program declares whose header is empty (word 0 zero: no format, nothing bound there): a 1x1 storage
   image of zeros, its format by the slot's kind (ShaderInfo.img[].kind), viewed as type (2D, 2D array or 3D) in
   *view. The caller makes it ready for its stage (vk_surf_use, layout GENERAL) and writes nothing of it back. NULL
   when it can't be made */
Surf* vk_null_storage(VkImageViewType type, int kind, VkImageView* view);
/* a storage image header with nothing bound: no format and no component types in word 0 */
static inline int vk_tic_empty(const u32* tic) { return tic[0] == 0; }
/* An empty storage image or storage buffer slot takes a null descriptor (VK_EXT_robustness2's nullDescriptor): its
   reads are zero, its writes and atomics are dropped, and no image or buffer needs barriers for it. A sampled slot
   keeps vk_null_view's 1x1 image: a size query of an empty header reads 1x1 on the console, and 0 from a null
   descriptor. Not with descriptor heaps yet: their writes take a NULL resource for a null descriptor too, which
   descriptor_heaps.c does not write */
static inline int vk_null_descriptors(void) { return g_vk.null_descriptor && !vk_heaps(); }
/* the step robustBufferAccess2 checks uniform ranges in: 16, or the device's alignment where that is larger */
static inline u32 vk_cb_step(void) {
    return g_vk.robust_buffer2 && g_vk.robust_ubo_align > 16 ? g_vk.robust_ubo_align : 16;
}
/* bytes rounded up to a whole uniform step (a power of two) */
static inline u32 vk_cb_round(u32 bytes) {
    u32 step = vk_cb_step();
    return (bytes + step - 1) & ~(step - 1);
}
/* A constant buffer's bound range: a whole number of checked steps, at least one (so an empty binding reads zeros
   across the whole step, not a neighbour's bytes in staging), within maxUniformBufferRange rounded down to a step.
   Reads inside the last step get the bytes its binding put there: zeros past the guest's in a compute or inline
   one, the guest's next bytes in a graphics one read from guest memory (cb_get). Where the limit is smaller than a
   step (no real device), the limit wins: a valid range over an aligned one */
static inline u32 vk_cb_range(u32 bytes) {
    u32 step = vk_cb_step(), max = g_vk.props.limits.maxUniformBufferRange;
    u32 range = vk_cb_round(bytes);
    if (range < step) range = step;
    if (range > max) range = max >= step ? max & ~(step - 1) : max;
    return range;
}
/* a storage buffer's bound range rounded to the step robustBufferAccess2 checks storage ranges in. Only bind this
   where the binding zero-fills the tail and nothing writes it back: a writable copy would write the tail back, and a
   window of real guest memory reads its true neighbour (as the console does), which needs no rounding */
static inline u32 vk_sb_round(u32 bytes) {
    u32 step = g_vk.robust_buffer2 && g_vk.robust_ssbo_align > 1 ? g_vk.robust_ssbo_align : 1;
    return (bytes + step - 1) & ~(step - 1);
}
/* the sampler for a TSC: raise lets anisotropy= raise its filtering (a 2D texture with mipmaps), integer gives its
   border color as integers (an integer texture) */
VkSampler vk_sampler(const u32* tsc, int raise, int integer);
extern int g_vk_anisotropy; /* anisotropy=, read once at start: the sampler table keeps the samplers it made */
void vk_tex_frame(void);    /* a frame was presented: evicts what wasn't used for a while */
/* After a frame's present, its own submission: the BC7 encoder makes the BC7 images of ASTC textures held as BC7 from
   their RGBA8 ones, VK_BC7_LATER_BLOCKS blocks at most, a texture at a time in the order they were loaded, and puts
   each in its texture's place once whole. Nothing when vk_cmd would wait for the GPU first */
void vk_tex_later_frame(void);
/* After a frame's present, before the BC7 encoder: the reads of ASTC textures' blocks' kinds whose submissions are
   done (texture.c's kind_frame) take each texture to its BC1, BC4 or BC5 image where the kind says so, made from its
   blocks, VK_KIND_FRAME_BLOCKS 4x4 blocks a frame at most, a texture at a time; a read is recorded again for a texture
   written since its read. Nothing when vk_cmd would wait for the GPU first */
void vk_tex_kind_frame(void);
#define VK_KIND_FRAME_BLOCKS (1u << 18)
/* After that, its own submission too: the textures in the block of device memory that is being emptied move to other
   blocks, DEFRAG_BYTES at most (texture.c), and DEFRAG_BYTES_LATE after a frame that came later than the game's pace:
   frame_ns since the game's last frame, period_ns its pace (0 for none). Nothing on a GPU that shares the system's
   memory (devmem.c) */
void vk_tex_defrag_frame(u64 frame_ns, u64 period_ns);
/* An owner that can move its allocation (vk_devmem_owner) is one of these, by its low two bits: a texture (Surf*,
   00), an own buffer of the buffer cache (its entry's index, 01), a block, brick or mip tail of a texture with memory
   where it is bound (its Surf*, 10: vk_image_sparse_mover), or a granule of the buffer cache's pages (pagespace.c's,
   11: vk_pages_move_begin). The pointers are of malloc, whose low two bits are clear */
#define VK_MOVE_BUF(i)          ((void*)(((uintptr_t)(i) << 2) | 1u))
#define VK_MOVE_IS_BUF(o)       (((uintptr_t)(o) & 3u) == 1u)
#define VK_MOVE_BUF_INDEX(o)    ((u32)((uintptr_t)(o) >> 2))
#define VK_MOVE_SPARSE(t)       ((void*)((uintptr_t)(t) | 2u))
#define VK_MOVE_IS_SPARSE(o)    (((uintptr_t)(o) & 3u) == 2u)
#define VK_MOVE_SPARSE_SURF(o)  ((Surf*)(void*)((uintptr_t)(o) & ~(uintptr_t)3u))
#define VK_MOVE_PAGE(q)         ((void*)((uintptr_t)(q) | 3u))
#define VK_MOVE_IS_PAGE(o)      (((uintptr_t)(o) & 3u) == 3u)
/* pagespace.c: a granule of the buffer cache's pages (owner VK_MOVE_PAGE) moved out of a block that is emptied, as a
   sparse texture's block is (vk_tex_defrag_frame). vk_pages_move_begin: the sparse buffer and the offset of the
   granule whose memory is a, and new memory in a block that is there: 1 with *to, 0 when no run holds it, -1 when the
   granule has gone or a draw wrote it. vk_pages_move_end binds it to `to` in the batch, which waits for the work
   submitted before it, and frees a after the batch: 0 when the granule has gone meanwhile (`to` is freed). Its bytes
   are copied as the texels of a texture's block are, out before and back after */
int vk_pages_move_begin(void* owner, DevMem a, DevMem* to, VkBuffer* buf, u64* offset);
int vk_pages_move_end(void* owner, DevMem a, DevMem to);
/* buffer.c: own buffer i, whose memory is from, made again in a run of another block (DevMemWant.existing) and copied
   there on cb, the old one freed when the frames in flight are done. 1 with *bytes, 0 when no run held it, -1 when
   the entry no longer has that memory */
int vk_buf_move(VkCommandBuffer cb, u32 i, DevMem from, u64* bytes);
/* surface.c: render target s's image made again in a run of another block and copied there on cb, with its attachment
   view, in the layout it had; the old image and its views go when the frames in flight are done. 1 with *bytes, 0
   when no run held it, -1 when it cannot move now (a storage result of it still lands, or its image is in system
   memory, which no block being emptied holds) */
int vk_rt_move(VkCommandBuffer cb, Surf* s, u64* bytes);
/* the encoder's blocks a frame: 3.3 ms of an RX 6700 XT, which encodes 10 million a second (docs/layers/gpu/astc.md), a tenth of
   a frame at 30 fps */
#define VK_BC7_LATER_BLOCKS (1u << 15)
/* s goes: its place in the queue and the BC7 image being made for it with it (surface.c surf_free) */
void vk_tex_later_forget(Surf* s);
/* the bytes of the ASTC textures held as BC7 images now. A walk over the textures, under vk_lock */
u64 vk_tex_astc_bc7_bytes(void);
/* statistics since the start: textures made BC7, the RGBA8 bytes that freed, encodes started over for a write or
   given up, blocks encoded, textures held Exact for their writes and made BC7 again after; and now: textures waiting,
   the bytes their RGBA8 images take, textures held Exact for their writes */
typedef struct {
    u64 made, freed, restarted, blocks, waiting_bytes, went_hot, cooled;
    u32 waiting, hot;
} VkLaterStats;
void vk_tex_later_stats(VkLaterStats* s);

/* gpu/vk/buffer.c: guest memory [gva, gva + len) as a buffer the GPU reads, valid until the next submit */
int vk_buf_get(u64 gva, u64 len, VkBuffer* buf, u64* off);
/* vk_buf_get for a use that takes any offset that is a multiple of align: an indirect draw's or dispatch's records and
   count, and a copy's source, take 4 (Vulkan's rule for them). At the uniform and storage alignment, the GPU mirror's
   records at a 4-byte address were copied out, and each copy ended the rendering pass (most of one game's pass ends) */
int vk_buf_get_at(u64 gva, u64 len, u64 align, VkBuffer* buf, u64* off);
/* the same for a vertex, index or storage buffer, whose offset needs only to be a multiple of align (a power of two) */
int vk_buf_get_input(u64 gva, u64 len, u64 align, VkBuffer* buf, u64* off);
/* the same inside a window shared with the ranges it overlaps (a storage buffer with no size of its own): *off is the
   range's offset in it, a multiple of minStorageBufferOffsetAlignment */
/* align: the binding's offset alignment, 0 for a storage buffer descriptor's (4 for one read by device address) */
int vk_buf_get_window(u64 gva, u64 len, u64 align, VkBuffer* buf, u64* off);
int vk_buf_get_window_input(u64 gva, u64 len, u64 align, VkBuffer* buf, u64* off);
/* the cache lines vk_buf_get(gva, len) will read, fetched ahead: step 0 its index slot, step 1 (after step 0 for every
   range) its entry. For a caller with several ranges to look up, so their misses overlap */
void vk_buf_prefetch(u64 gva, u64 len, int step);
u64 vk_buf_prefetched(void);       /* the entries it fetched ahead (step 1) so far, for the tests */
void vk_buf_mapping_changed(void); /* the GPU mappings or the guest memory under them changed: translations go */
int vk_buf_get_uniform(u64 gva, u64 len, VkBuffer* buf, u64* off); /* a constant buffer: in place where it can be */
/* vk_buf_get_uniform for a binding that takes any offset that is a multiple of align: a constant buffer bound through
   a window (render.c cb_window_place) takes 16, where a descriptor of its own takes minUniformBufferOffsetAlignment.
   The GPU mirror's bytes at such an offset are bound where they are, not copied (which ends the rendering pass) */
int vk_buf_get_uniform_at(u64 gva, u64 len, u64 align, VkBuffer* buf, u64* off);
/* The buffer of its own of the cache's entry for the range that the last lookup (vk_buf_get_uniform and the others)
   bound: the entry's index, and in *id that buffer's number. 0 when the lookup bound something else: a copy in the
   stream, the page cache, guest memory in place, the mirror, a pending result, which live for their submission only.
   The token holds while the entry keeps that buffer (vk_buf_own_holds), across submissions and frames: the buffer
   holds the bytes the entry was checked against, and goes only through drop_own */
u32 vk_buf_own_got(u64* id);
/* whether entry i still has the buffer of its own numbered id: then the entry is used in this present, as a lookup
   would use it (the own buffers least used go first, vk_buf_reclaim) */
int vk_buf_own_holds(u32 i, u64 id);
/* a count that grows at each end of a token (an own buffer dropped, an entry freed): a token
   that held when the count was n holds while it is n. Read with no lock (render.c's memos) */
u64 vk_buf_own_drops(void);
u32 vk_buf_map_gen(void); /* moves at each change of the GPU's or guest memory's mappings (vk_buf_mapping_changed) */
/* a dispatch's read-only storage buffer: no delayed content checks, and in place where it can be, as a constant buffer */
int vk_buf_get_strict(u64 gva, u64 len, VkBuffer* buf, u64* off);
/* a copy engine's source (DMA, 2D): as strict, and on pool pages compared by contents rather than trusted to the
   write tracking, since what a copy lands in keeps a stale byte for good. vk_buf_copy_src_read: the bytes such
   sources were read on the CPU so far, to be compared or copied */
int vk_buf_get_copy_src(u64 gva, u64 len, VkBuffer* buf, u64* off);
u64 vk_buf_copy_src_read(void);
/* a copy of len bytes made now (data that changes within a frame), or of zeros when gva is 0 */
int vk_buf_copy(u64 gva, u64 len, VkBuffer* buf, u64* off);
/* ordered=0 only for a front end that supplies execution and shader-data barriers explicitly. */
/* A compute program's write log (writelog.c, shader.h's SH_WLOG_*): host memory the GPU writes, from a pool. get
   gives a clear one of parts parts with one reference, the caller's; put gives back one no recorded work used; unref
   drops a reference, and the last, once the work that wrote it is done, clears what was written and gives it back.
   get_gpu gives one in the GPU's memory, for work whose log only the GPU reads (the mirror's folds): its readers are
   recorded, then vk_wlog_clear clears it on the GPU, in the same command buffer, but the parts in cleared (a bit for
   each), which they left clear themselves (vk_mirror_fold); the CPU never reads it
   (vk_wlog_runs refuses it), and unref only gives it back. vk_wlog_ready says that clear is recorded: get_gpu then
   gives the same log, with a reference more, to the next work, which must be recorded after it on the same queue */
typedef struct VkWriteLog VkWriteLog;
VkWriteLog* vk_wlog_get(u32 parts);
VkWriteLog* vk_wlog_get_gpu(u32 parts);
int vk_wlog_on_gpu(const VkWriteLog* l);
void vk_wlog_clear(VkCommandBuffer cb, VkWriteLog* l, u32 cleared);
void vk_wlog_ready(VkWriteLog* l);
u64 vk_wlog_again(void); /* the logs get_gpu gave out again clear, so far */
VkBuffer vk_wlog_buffer(const VkWriteLog* l);
u64 vk_wlog_size(const VkWriteLog* l);
void vk_wlog_ref(VkWriteLog* l);
void vk_wlog_unref(VkWriteLog* l);
void vk_wlog_put(VkWriteLog* l);
/* a run of bytes [from, to) of a range, from its start */
typedef struct {
    u32 from, to;
} VkRun;
typedef void (*VkRunFn)(void* user, u32 from, u32 to);
/* the bytes part of l logs for a binding of size bytes, once its work is done: fn gets each run, in order, runs that
   meet joined. The windows that were written */
u32 vk_wlog_runs(VkWriteLog* l, u32 part, u32 size, VkRunFn fn, void* user);
/* the same bytes of [from, to) of the binding written on the GPU, in the command buffer being recorded: from src, where
   the work wrote the binding from src_off on, into dst, which holds the binding's byte from at dst_off
   (wlog_merge.comp), every other byte of dst kept. from, to, src_off and dst_off are multiples of 4; the caller orders
   it after that work and before what uses dst. 0 when it can't be (no descriptor set left), with nothing recorded */
int vk_wlog_merge(VkWriteLog* l, u32 part, u32 from, u32 to, VkBuffer src, u64 src_off, VkBuffer dst, u64 dst_off);
/* len bytes of a pending result over guest memory as the CPU's landing would leave them, in the command buffer being
   recorded (result_merge.comp): the result's bytes from res_off in res, the original bytes from in_off in in, guest
   memory's bytes after them from in_off + gap, into out from out_off, which can be res_off in res itself when that is
   a multiple of 4. The bytes around the range in out keep theirs. in_off is a multiple of the storage offset
   alignment, gap and out_off of 4. The caller orders it after the result's writer and before what reads out. 0 when
   it can't be (no descriptor set left), with nothing recorded */
int vk_result_merge(VkBuffer res, u64 res_off, VkBuffer in, u64 in_off, u64 gap, VkBuffer out, u64 out_off, u64 len);
/* whether vk_result_merge's alignments and the device's limits take that merge, with nothing recorded */
int vk_result_merge_fits(u64 res_off, u64 in_off, u64 gap, u64 out_off, u64 len);
void vk_wlog_stats(u64* logs, u64* bytes, u64* in_use, u64* windows);
/* the host logs cleared at their last unref so far, the window flags those clears read, and the windows cleared */
void vk_wlog_clear_stats(u64* unrefs, u64* scanned, u64* cleared);
void vk_wlog_trim(void); /* the logs the pool hasn't given out for a while go */
/* The GPU mirror of guest memory (mirror.c): whether it is on, its buffer and its mask (a bit a byte) */
int vk_mirror_on(void);
extern VkBuffer g_vk_mir_buf;
VkBuffer vk_mirror_buffer(void);
static inline VkBuffer vk_mirror_buffer_fast(void) { return g_vk_mir_buf; }
VkBuffer vk_mirror_mask(void);
/* [gva, gva + len), one run of guest memory, up to date in the mirror for the work recorded next: the mirror in *buf,
   at *off, which is the guest address of gva. 0 when it can't be (not one run, the mirror off) */
int vk_mirror_slice(u64 gva, u64 len, VkBuffer* buf, u64* off);
/* vk_mirror_slice with the run's guest address cpu, which gmmu_run gave for all of [gva, gva + len) */
int vk_mirror_slice_at(u64 gva, u64 cpu, u64 len, VkBuffer* buf, u64* off);
/* a program recorded now writes [cpu, cpu + len) of the mirror: pending until the submit's harvest lands it */
void vk_mirror_wrote(u64 cpu, u64 len);
/* a buffer in the mirror that a dispatch writes: its guest bytes [cpu, cpu + len) and its part of the write log */
typedef struct {
    u64 cpu;
    u32 len, part;
} VkMirFold;
/* recorded into cb after a dispatch: the bytes its write log (log, log_size bytes) gives for each of its n buffers in
   the mirror, set in the mirror's mask (mirror_fold.comp), and their ranges pending (vk_mirror_wrote). The submit's
   harvest lands those bytes and no others. The log's parts the folds read are left clear: a bit for each, which
   vk_wlog_clear takes */
u32 vk_mirror_fold(VkCommandBuffer cb, VkBuffer log, u64 log_size, const VkMirFold* f, u32 n);
/* a count of the programs' writes of the mirror recorded so far (each vk_mirror_fold): a read of the mirror in place
   needs a barrier only after it moved */
u64 vk_mirror_write_gen(void);
extern u64 g_vk_mir_gen;
#define vk_mirror_write_gen_fast() g_vk_mir_gen
/* whether pending writes of the mirror are behind [gva, gva + len); a read of guest memory there lands them first */
int vk_mirror_pending(u64 gva, u64 len);
/* whether the mirror owns a part of [gva, gva + len), one run of guest memory: written by its programs and landed
   only as far as the CPU touched it (vk_mirror_publish). The mirror holds the range's bytes then, guest memory not */
int vk_mirror_holds(u64 gva, u64 len);
int vk_mirror_holds_at(u64 cpu, u64 len); /* vk_mirror_holds of the run at guest address cpu */
/* each page of guest [cpu, cpu + len) has a copy in the mirror that a sync recorded */
int vk_mirror_synced(u64 cpu, u64 len);
/* vk_mirror_scan_written over guest [cpu, cpu + len) alone: its held pages written since the last scan, to fn */
void vk_mirror_scan_range(u64 cpu, u64 len, void (*fn)(u64 cpu, u64 n));
int vk_mirror_owns_any(void);             /* the mirror is made and owns pages: makes nothing, as vk_mirror_on() can */
void vk_mirror_mem_need(u64 gva, u64 len);
/* at a submit, recorded into cb: the pages its programs wrote, copied for landing; and once submissions up to done are,
   their landing in guest memory */
void vk_mirror_harvest(VkCommandBuffer cb, u64 submit);
void vk_mirror_done(u64 done);
void vk_mirror_diff_log(void); /* the time and the bytes of its compares of CPU-written pages, since the last */
void vk_mirror_stats(u64* granules, u64* harvests, u64* pages, u64* landed, u64* overflows, u32* room);
/* statistics: the granules with memory that no binding took in the last presents presents */
u64 vk_mirror_idle(u32 presents);
/* once every few presents: the granules no binding took for long give their memory back when the device's memory is
   short. And how many did so far */
void vk_mirror_trim(void);
/* The GPU mirror sync (docs/dev/gpu-draw-path.md, step 1): a draw's binding of guest range [gva, gva + len) held in the
   mirror (vk_lock held); the runtime's write of guest memory [cpu, cpu + n), any
   thread (uma.c's write watch); the copies of the held pages written since the last sync, recorded before a submit;
   the counts since the last report */
void vk_mirror_track(u64 gva, u64 len);
/* docs/dev/gpu-draw-path.md steps 2 and 3: a draw's read-only range of kind 0 (a constant bank), 1 (vertices or
   indices) or 2 (storage) held in the mirror, and where ask, whether the mirror serves it at its guest CPU address
   *cpu, a multiple of align; the mirror's device address (with the sync on); a range it served that a GPU result over it takes back (counted); the count of the runtime's
   writes over held pages, a stamp for the memos of bindings; with draw_state_check=1, a range it serves compared on
   the GPU with the bytes its lookup bound (b at o), at its place in the stream */
int vk_mirror_read(u64 gva, u64 len, u64 align, int kind, int ask, u64* cpu);
/* vk_mirror_read of a constant bank (align 4, kind 0, asked), with vk_uma_pending's refusal, through the memo of
   served banks */
int vk_mirror_bank(u64 gva, u64 len, u64* cpu);
/* D2 of the G2 design: 1 where a served ask in the mirror's current span (no sync, granule gone or drop since, the
   same write tracking epoch) set the bank's pages, and no inline word or landing came over them since: the bank binds
   at the mirror with no ask, its address from the GPU resolve. 0 under draw_state_check, which compares the same test
   with each ask */
int vk_mirror_blind(u64 gva, u64 len);
/* batched vk_mirror_blind for up to n constant banks of one draw (hoists stamps and caches the 2 MiB leaf) */
void vk_mirror_blind_many(const u64* gva, const u32* len, int* out, u32 n);
#define VK_MIR_PAGES 512
typedef struct {
    _Atomic u64 bits[VK_MIR_PAGES / 64];
    _Atomic u64 cur[VK_MIR_PAGES / 64];
    _Atomic u64 span[VK_MIR_PAGES / 64];
    u64 events;
    u64 run_gva, run_end, run_delta; /* contiguous GPU->CPU run verified at l->gen: cpu = gva + run_delta */
    u64 used_present;                /* g_vk_present when granules covering this leaf were last marked used */
    u32 gen, epoch, reset;
    u8 run_partial;
} VkSrvLeaf;
typedef struct {
    u32 gen, epoch, reset;
    u64 events, clears;
} VkMirrorBlindStamp;
extern _Atomic u64 g_vk_srv_events, g_vk_srv_cur_clears;
extern _Atomic u32 g_vk_srv_reset;
extern VkSrvLeaf* _Atomic* _Atomic g_vk_srv;
extern int g_vk_srv_ready, g_vk_mir_sync_on;
extern u64 g_vk_mir_memo_gmmu, g_vk_mir_memo_own, g_vk_srv_blind_extra, g_vk_srv_compose_extra, g_vk_srv_asked_extra;
extern u32 g_vk_mir_memo_gen;
int vk_mirror_blind_stamp(VkMirrorBlindStamp* out);
int vk_mirror_blind_stamp_same(const VkMirrorBlindStamp* s, u32 count);
int vk_mirror_blind_stamp_same_at(const VkMirrorBlindStamp* s, u32 count, u32 epoch, u64 gmmu);
int vk_mirror_blind_update_many(const VkMirrorBlindStamp* s, const u64* gva, const u32* len, int* out, u32 n);
int vk_mirror_blind_update_many_at(const VkMirrorBlindStamp* s, const u64* gva, const u32* len, int* out, u32 n,
                                   u32 epoch, u64 gmmu);
/* (vk_mirror_blind's 2: no ask either, but the GPU composes the bank from the mirror and the word log, D2b.) A slot of
   size bytes for such a bank in this submission: its offset, and the word log's length at its place. 0 where there is
   no room, and the bank asks */
extern u64 g_vk_comp_bytes;
extern u32 g_vk_comp_n, g_vk_ring_nlog;
extern int g_vk_ring_pipe_on, g_vk_devmem_coherent;
#define vk_devmem_coherent_fast() g_vk_devmem_coherent
int vk_cbv_compose_slot(u32 size, u64* off, u32* seq);
static inline int vk_cbv_compose_slot_fast(u32 size, u64* off, u32* seq) {
    if (g_vk_ring_pipe_on < 0 || !g_vk_devmem_coherent || g_vk_comp_bytes + size > (8u << 20)) return 0;
    *off = g_vk_comp_bytes;
    *seq = g_vk_ring_nlog;
    g_vk_comp_bytes += (size + 255u) & ~255u;
    g_vk_comp_n++;
    return 1;
}
/* the composed banks' slots and the word log, staged at the ring's flush, for the resolve's block pass: 0 where none */
void vk_cbv_compose_params(u64* slots, u64* log, u64* bytes);
/* a record for the resolve's block pass of a bank that it composes into its slot (gmmu_resolve.comp) */
void vk_gmmu_rec_compose(u64 gva, u32 size, u64 slot, u32 seq, u64 block);
/* the cur bits of D2 off: at each GPU address of guest page cpu (a new inline word there, cbver.c), and everywhere
   (the inline words copied into the mirror went with a granule) */
void vk_mirror_srv_inline(u64 cpu);
void vk_mirror_srv_new(void);
void vk_mirror_srv_clear(u64 cpu, u64 n);
u64 vk_mirror_banks_served(void); /* tests: the constant banks the mirror served so far, by whichever path asked */
/* whether the mirror serves len bytes at gva for a read of kind (0 a constant bank, 1 vertices or indices, 2 storage)
   at its CPU address *cpu, a multiple of 4, with no write in place pending over it: the memo's answer where it holds
   */
int vk_mirror_served(u64 gva, u64 len, int kind, u64* cpu);
int vk_mirror_served_align(u64 gva, u64 len, u64 align, int kind, u64* cpu);
extern u64 g_vk_mir_addr;
u64 vk_mirror_address(void);
/* gmmu_table.c (docs/dev/gpu-draw-path.md step 7f, A1 and A2): the GPU's copy of the GPU MMU's table, made again over
   a change of a mapping (under vk_lock); with draw_state_check=1, a bank's record of the CPU's answer (the mirror's
   address it served, or its copy's), each submission's resolve and compare of them, and its line in the log */
void vk_gmmu_table_changed(u64 gva, u64 size);
typedef struct {
    u64 gva, expect;
    u64 block; /* the GPU resolve: the device address of the bank's word in its draw's block */
    u32 size, log, served, flags;
    u64 cpu;          /* a copied bank's guest CPU address, where its GPU range is one run, else 0 */
    u32 clock, epoch; /* the write tracking's clock and its newest epoch (vk_ww_epoch_newest) at the record */
} VkGtRec;
extern VkGtRec* g_vk_gt_rec;
extern u32 g_vk_gt_nrec, g_vk_gt_caprec;
void vk_gmmu_rec_grow(u32 need);
void vk_gmmu_rec(u64 gva, u32 size, u64 expect, int served, u64 block);
/* batched vk_gmmu_rec for blind mirror-served banks (when !draw_state_check && vk_gmmu_resolve_on()) */
void vk_gmmu_rec_blind_many(const u64* gva, const u32* size, const u64* block, u64 mirror_addr, u32 n);
/* 1 where the GPU resolve runs: the mirror sync is on (it sends the records at each submission) and the table is made.
   A draw leaves a bank's word in its block for the GPU only then, or the program reads the bank at address 0 */
int vk_gmmu_resolve_on(void);
extern int g_vk_gmmu_on;
#define vk_gmmu_resolve_on_fast() (g_vk_gmmu_on > 0 ? 1 : vk_gmmu_resolve_on())
int vk_mirror_sync_on(void); /* mirror.c: the mirror sync is on, made at the first ask */
/* the GPU resolve: the dispatch that writes the banks' addresses into the draws' blocks, in the upload command buffer up */
void vk_gmmu_resolve_blocks(VkCommandBuffer up);
void vk_gmmu_log_write(u64 cpu, u64 n); /* a write of guest memory into the write log, with its bytes now */
/* cbver.c's copy of inline write words into the mirror, in the submission: each run's guest range, then the end of
   the copy. With draw_state_check=1, a copied bank recorded before it over such a run is not compared (REC_LATER) */
void vk_gmmu_copy_in(u64 cpu, u64 size);
void vk_gmmu_copy_in_end(void);
/* mirror.c: fn for each run of held pages that the game's CPU wrote since the sync, or since the last scan of this
   submission */
void vk_mirror_scan_written(void (*fn)(u64 cpu, u64 n));
void vk_gmmu_resolve_submit(void);
void vk_gmmu_log(double presents);
void vk_gmmu_log_exit(void); /* the check's last report, as the game closes */
void vk_mirror_read_pending(int kind);
extern _Atomic u64 g_vk_sync_wrote;
extern _Atomic u64 g_vk_sync_events;
u64 vk_mirror_sync_wrote(void);
u64 vk_mirror_events(void); /* moves at each sync, each granule that goes and each drop of pages from the copies */
#define vk_mirror_sync_wrote_fast() atomic_load_explicit(&g_vk_sync_wrote, memory_order_relaxed)
#define vk_mirror_events_fast()     atomic_load_explicit(&g_vk_sync_events, memory_order_acquire)
void vk_mirror_compare(u64 cpu, u64 len, VkBuffer b, u64 o, int kind);
void vk_mirror_runtime_wrote(u64 cpu, u64 n);
void vk_mirror_submit_sync(void);
void vk_mirror_sync_log(void);
/* cbver.c: the versions of the pages that inline constant buffer writes gave, kept out of guest memory until they
   land (G2 of docs/dev/named-draws.md). All with vk_lock held */
enum {
    VK_CBV_LAND_SUBMIT, /* a submission, before the mirror's sync */
    VK_CBV_LAND_RELEASE, /* a release or a syncpoint increment that the stream holds no more */
    VK_CBV_LAND_WRITE,   /* another write over the bytes (vkr_before_write) */
    VK_CBV_LAND_READ,    /* a read that lands what is pending (vkr_gfx_mem_need) */
    VK_CBV_LAND_GAIN,    /* another result or a render target gained the pages */
    VK_CBV_LAND_OWN,     /* an owner or a watch comes on the pages (owned.c) */
    VK_CBV_LAND_MAP,     /* a mapping change */
    VK_CBV_LAND_FULL,    /* the table is full */
    VK_CBV_LAND_OFF,     /* the way of guest memory no longer copies the banks */
    VK_CBV_LAND_SIGNAL,  /* a point the game can observe (gpu_signal_point, a syncpoint wait) */
    VK_CBV_LAND_RUNTIME, /* the runtime writes guest memory itself (gpu_mem_will_write_cpu) */
    VK_CBV_LAND_N
};
void vk_cbv_init(void); /* the hooks of gpu.c and pending_pages.c */
int vk_cbv_way(void);   /* 1 where the writes are kept as versions: the banks are copied */
void vk_cbv_land(u64 cpu, u64 len, int why); /* the entries over guest memory [cpu, cpu + len) land (len ~0: all) */
void vk_cbv_land_all(int why);
/* those behind GPU range [gva, gva + len); site: the code that asked, for the log (its return address) */
void vk_cbv_land_gva(u64 gva, u64 len, int why, const void* site);
/* draw_state_check: this thread writes guest memory for a run that the entries take after it (cbv_write) */
int vk_cbv_twin(void);
/* [gva, gva + len) read with the entries' words where they are alone there (vk_lock held): 1 when read, 0 when the
   caller reads guest memory as before */
int vk_cbv_read(u64 gva, void* dst, u64 len);
int vk_cbv_covers(u64 cpu, u64 len);              /* an entry is on a page of [cpu, cpu + len) */
/* an entry is there and nothing else holds newer bytes of the range: its version is the guest bytes with the entries'
   words over them (vk_cbv_patch) */
int vk_cbv_alone(u64 gva, u64 cpu, u64 len);
/* S1b of the G2 design: entries landed on a page of the range since the ring's last flush, and nothing else holds newer
   bytes of it. The ring's word log has their words, and guest memory has them: a version there is as one of
   vk_cbv_alone's (vk_lock held) */
int vk_cbv_landed_alone(u64 gva, u64 cpu, u64 len);
int vk_cbv_landed_any(void); /* a page is landed on since the ring's last flush (any thread) */
/* entries landed on guest page `page` since the ring's last flush, or more pages than the list keeps did (vk_lock
   held) */
int vk_cbv_landed_page(u64 page);
u64 vk_cbv_wgen(void);  /* moves at each write into an entry */
u64 vk_cbv_lands(void); /* moves at each landing */
extern u64 g_vk_cbv_wgen, g_vk_cbv_lands;
#define vk_cbv_wgen_fast()  g_vk_cbv_wgen
#define vk_cbv_lands_fast() g_vk_cbv_lands
#define vk_cbv_pend_table_fast() (&g_vk_cbv_pend)
int vk_cbv_since(u64 cpu, u64 len, u64 wgen); /* an entry on a page of the range was written after wgen */
int vk_cbv_word_masked(u64 cpu); /* 1 if the 4-byte word at guest CPU address cpu is present in a CbvPage mask */
void vk_cbv_patch(u64 cpu, u64 len, u8* dst); /* the entries' words over [cpu, cpu + len) into dst, its copy */
/* a bank taken from a version, made now or from the memo; with draw_state_check, bytes compared with guest memory */
void vk_cbv_version_made(int made, u64 cpu, u64 len, const u8* bytes);
void vk_cbv_log(void);
/* the entries' table of pending pages: the mirror does not count it as a GPU result (mirror.c) */
const struct PendPages* vk_cbv_pend_table(void);
/* whether the mirror may serve guest range [cpu, cpu + len) as for the entries there: 1 with none, 2 when each one's
   words are in a copy recorded into the mirror with no write since, 0 when not (vk_lock held) */
int vk_cbv_mirror_ready(u64 cpu, u64 len);
void vk_cbv_mirror_served(void); /* counts a range the mirror served over copied entries */
/* the words written into the entries since their last copy, into the mirror: one copy, in cb outside a pass, before
   the pass that it begins (render.c, before vk_predraw_pass_begin) */
void vk_cbv_mirror_copy(VkCommandBuffer cb);
/* whether the mirror has memory bound under guest range [cpu, cpu + len) */
int vk_mirror_bound(u64 cpu, u64 len);
/* n regions {offset from so in sb, guest address, bytes} copied from staging buffer sb into the mirror, in cb outside a
   pass, with the barriers before and after (mirror.c) */
void vk_mirror_copy_in(VkCommandBuffer cb, VkBuffer sb, u64 so, const u64 (*r)[3], u32 n);
/* Part 3 (cbver.c): the ring of bank copies. Why a bank did not come from the ring (vk_mirror_ring_source's causes,
   then cbver.c's own) */
enum {
    VK_RING_FB_OFF,      /* no mirror sync */
    VK_RING_FB_UNMAPPED, /* not mapped in one run */
    VK_RING_FB_ALIGN,    /* not on a word */
    VK_RING_FB_FRESH,    /* the mirror has no copy of a page yet */
    VK_RING_FB_RESULT,   /* under a GPU result */
    VK_RING_FB_DIRTY,    /* the runtime wrote since the sync */
    VK_RING_FB_WRITTEN,  /* the CPU wrote since the sync */
    VK_RING_FB_OWNED,    /* owned by the GPU */
    VK_RING_FB_INPLACE,  /* a write in place pending */
    VK_RING_FB_SLOT,     /* no slot or no device address */
    VK_RING_FB_N
};
/* whether the mirror holds guest bytes of [gva, gva + len) for a ring copy, the inline constant buffer writes there
   aside: 0 with the guest address in *cpu, else a VK_RING_FB_ cause plus one (mirror.c) */
int vk_mirror_ring_source(u64 gva, u64 len, u64* cpu);
/* the guest writes that this thread reports next are landings of inline words (cbver.c), until 0: the ring's word log
   holds their words (mirror.c) */
void vk_mirror_cbv_landing(int on);
/* draw_state_check=1, under vk_lock: the check's twin write of an inline constant buffer run (cbver.c) over guest page
   `page`, before it and after it (changed: the page's bytes are not those before with the run over them), and a
   landing of the entries of a page. The ring source of a check run then takes the pages the twin alone wrote */
void vk_mirror_twin_begin(u64 page);
void vk_mirror_twin_end(u64 page, int changed);
void vk_mirror_cbv_landed(u64 page);
/* the check (draw_state_check=1): the ring slot at device address at, compared on the GPU with the bytes b holds at o
   (the old path's), at the draw's place (mirror.c) */
void vk_mirror_compare_ring(u64 cpu, u64 len, u64 at, VkBuffer b, u64 o);
/* the version of bank [cpu, cpu + sz) into the ring slot at off of buf: a copy from the mirror, and the word log's
   words before this place over it on the GPU (cbv_words.comp), recorded at the submission's sync (vk_cbv_ring_flush).
   1 when listed */
int vk_cbv_ring(u64 cpu, u32 sz, VkBuffer buf, u64 off);
void vk_cbv_ring_refused(int why); /* counts a bank that the ring did not take, by VK_RING_FB_ cause */
/* the ring's copies of the submission, into up (the upload command buffer), after the mirror's first copies */
void vk_cbv_ring_flush(VkCommandBuffer up);
/* the bank path's count and time: kind 0 a CPU version made, 1 one from the memo, 2 a ring version; ns 0 when not
   timed (one in 16 is, its time counted 16 times) */
void vk_cbv_bank_note(int kind, u64 ns);
u64 vk_mirror_released(void);
/* the bytes of a result at res a writer logged (n sorted runs that don't meet, from addr), into guest memory: as
   vk_write_changed lands what it finds changed. The runs whose guest pages the CPU wrote since the write tracking
   clock since, which the GPU's bytes then win over: their count */
u32 vk_write_runs(u64 addr, const u8* res, const VkRun* runs, u32 n, u32 since);
/* the writer vk_buf_copy_writable bound last logs its writes in part of l: the result it writes lands those of all of
   its writers and no other bytes, once its commit gives it a reference to l. A writer that logs nothing (a draw, a
   buffer image) has its result compared with its original bytes as before */
int vk_buf_copy_writable_logged(u64 gva, u32 len, VkBuffer* buf, u64* off, int ordered, VkWriteLog* l, u32 part,
                                int no_read); /* no_read: the program writes but never reads it, so its input is not
                                                 copied */
/* the dispatch's own reference to l, dropped once the submit being recorded is done */
void vk_buf_log_retire(VkWriteLog* l);
int vk_buf_copy_writable(u64 gva, u32 len, VkBuffer* buf, u64* off, int ordered);
/* the same for a binding read by device address: an earlier result is taken in place at any word */
int vk_buf_copy_writable_word(u64 gva, u32 len, VkBuffer* buf, u64* off, int ordered);
/* Shader-data invalidation needs writes only. Execution order also covers reads before an in-place writer. */
int vk_buf_order_pending(int writes_only);
void vk_buf_order_request(int writes_only);
void vk_buf_ordered(void);
typedef struct {
    u64 addr;
    u32 size;
    int writable, aliased;
    int bare; /* its address has no size beside it (SH_GBUF_*): bound in a shared window */
    VkBuffer buf;
    u64 off, range;
} VkDrawGbuf;
/* a draw's global memory, by the bindings of the stage that reads it (DsBindings'): vertex, the two tessellation
   stages, geometry, fragment (ST_VS to ST_FS), then an Ounce's task and mesh stages (DS_TASK, DS_MESH) */
#define VK_DRAW_STAGES DS_GFX_STAGES
typedef struct {
    int n[VK_DRAW_STAGES];
    VkBuffer map_buf[VK_DRAW_STAGES];
    u64 map_off[VK_DRAW_STAGES], map_size[VK_DRAW_STAGES];
    /* a vertex program that fetches its own attributes (ShaderInfo.vertex_fetch): each attribute's address, length
       and format and its instance divisor, which render.c's fetch_records fills from the draw's vertex streams. The
       record takes those of the attributes the program reads (ShaderInfo.fetch_attrs, SH_RECORD_ATTR) */
    u32 attr[32][4];
    u32 divisor[32];
    /* last: a draw clears what is above and the n[stage] buffers each stage has (render.c's draw_storage_read), not
       the 5 KiB of all of them. Nothing reads a stage's buffers past its count */
    VkDrawGbuf b[VK_DRAW_STAGES][16];
} VkDrawStorage;
/* whether any stage of the draw reads or writes global memory */
static inline int vk_draw_storage_any(const VkDrawStorage* draw) {
    for (int s = 0; s < VK_DRAW_STAGES; s++)
        if (draw->n[s]) return 1;
    return 0;
}
int vk_buf_draw_has_alias(const VkDrawStorage* draw);
int vk_buf_draw_prepare(VkDrawStorage* draw);
/* Why an aliasing draw's group of bindings went to the page atlas, not in place (buffer.c's alias_in_place): the way
   is off (no unified memory, uma_copies=2); a binding not one run of mapped guest memory; the
   group in no one region; a region that a wait would make; an offset off the storage alignment; a write over newer
   bytes elsewhere or refused by vk_uma_write; a read over newer bytes elsewhere or refused by vk_uma_get; two buffers;
   a region made or gone while the group was bound */
enum {
    VK_ALIAS_OFF,
    VK_ALIAS_RUN,
    VK_ALIAS_REGION,
    VK_ALIAS_WAIT,
    VK_ALIAS_ALIGN,
    VK_ALIAS_WRITE,
    VK_ALIAS_READ,
    VK_ALIAS_SPLIT,
    VK_ALIAS_CHANGED,
    VK_ALIAS_N
};
/* the aliasing draws so far: those given the atlas and its pages, those bound in place, and each fallback's why */
void vk_buf_alias_counts(u64* atlas, u64* pages, u64* inplace, u64 why[VK_ALIAS_N]);
void vk_buf_writable_abort(void);
int vk_buf_writable_none(void); /* the draw being set up has no write waiting for its commit */
void vk_buf_writable_commit(void);
/* Continuation draws reusing existing writable storage outputs in the same submission (nvn_storage_ordering=1). */
typedef struct {
    u64 out_gen;
    u32 n;
    void* out[8];
} VkContWritable;
int vk_buf_cont_writable_capture(VkContWritable* dst, u32 expected);
int vk_buf_cont_writable_holds(const VkContWritable* w);
void vk_buf_cont_writable_commit(const VkContWritable* w);
/* the commits that left the host a result to read so far (pending in staging, or an output reused): a dispatch whose
   commit moved it staged one */
u64 vk_buf_commits_staged(void);
void vk_buf_mem_need(u64 gva, u64 len);
/* own buffers last used before `before` whose guest GPU mapping is gone, oldest first, up to `want` bytes */
u64 vk_buf_reclaim_ended(u32 before, u64 want);
/* own buffers last used before the present `before`, the least recently used first, dropped until `want` bytes went
   (their ranges are copied again when next read). Returns the bytes */
u64 vk_buf_reclaim(u32 before, u64 want);
void vk_buf_stats(u32* count, u64* bytes);
/* writable storage bindings since the start: guest bytes copied for them before their draws (their original bytes and
   their output's fill), their results' bytes copied back from the GPU to land, and the results landed by comparing
   them with their original bytes. buffer_copy_stats LOGs them every 600 presents */
void vk_buf_writable_stats(u64* copied, u64* read_back, u64* merged);
/* temporary writeback diagnosis: bytes compared (memcmp) and bytes actually changed and written back */
void vk_writeback_diag(u64* cmp, u64* chg);
/* guest memory checked by its contents so far: compared with a pending result's original bytes, hashed whole, and
   sampled (tests count them: write tracking's answers stand in for them) */
void vk_buf_checks(u64* compares, u64* hashes, u64* samples);
u64 vk_buf_ahead(void); /* buffers filled ahead of their submission's rendering passes (vk_cmd_upload) so far */
int vk_buf_pending(u64 gva, u64 len); /* a pending graphics result overlaps the range */
/* GPU-owned bytes are on the range's pages (memory/own.c): reading them on the CPU lands them, a wait for the GPU */
int vk_buf_owned(u64 gva, u64 len);
u32 vk_buf_sources(void);             /* where the ranges bound since the last call came from (buffer.c) */
u32 vk_buf_kind(void);                /* where the last range buf_get bound came from: one bit of vk_buf_sources' */
u32 vk_tex_tags(void);                /* and what the textures looked up since then were (texture.c) */
#define vk_tex_tags_fast() (g_vk.has_nv_checkpoints ? vk_tex_tags() : 0u)
u64 vk_buf_adds(void);                /* graphics results committed so far: as vk_compute_adds */
#define vk_buf_adds_fast() atomic_load_explicit(&g_vk_out_pages.adds, memory_order_acquire)
int vk_buf_pending_any(void);         /* any graphics result is pending */
int vk_buf_pending_unsubmitted(void); /* one is in the commands recorded since the last submit */
/* graphics results that searches for the ones over a range gave their callers to compare so far: each search looks at
   the results on the range's pages alone (tests count them) */
u64 vk_buf_pending_inspected(void);
/* renderdoc.c: RenderDoc loaded before the instance exists, with renderdoc set, or taken where RenderDoc's program
   started the game (load); the frames renderdoc_frames names and the capture key asks for captured (present, at each
   present under vk_lock, where RenderDoc writes each, the game stopped, a thread of its own saying how long). capture:
   whether a capture can be taken (RenderDoc is in the process), and with ask, the frame after the next present
   captured, said in the log and over the game; the renderer's capture. Any thread */
#include "common/gpu/vk/renderdoc.h" /* SNX_VK_RENDERDOC_LIBRARY, and what the three below give the Switch's */
void vk_renderdoc_load(void);
int vk_renderdoc_capture(int ask);
void vk_renderdoc_present(u64 present);

/* release.c: releases the game can observe, once the results before them land (renderer.h release_write) */
void vk_release_write(u64 gva, const void* data, u32 len);
void vk_release_incr(u32 id);
/* a samples-passed report: len bytes at gva (4, or 16 with ticks after the count), the count of query.c's counter's
   segments [first, end), once the GPU has done the submit being recorded */
void vk_release_samples(u64 gva, u32 len, u32 counter, u64 first, u64 end, u64 ticks);
/* renderer.h release_stamp: a 16-byte timestamp report, its ticks at offset 8 from stamp.c once its submission is done
   (top: NVN's TIMESTAMP_TOP, the time the work reached the top of the pipe) */
void vk_release_stamp(u64 gva, const void* data, int top);
/* renderer.h release_stamp_sync (gpu_release_stamp_sync): with no fix pending for cpu's tag, it returns at once without
   vk_lock */
int vk_release_stamp_sync(u64 cpu, int may_wait);
void vk_release_stamp_reset(void); /* drop pending fixups on save-state load (vkr_reset) */
void vk_release_queued(u64* n, u64* gate, u64* cgate); /* the queue's length and its oldest's gates (any thread) */
void vk_release_submit(void); /* the GPFIFO submission ended or waits: a release gated on the recording submits */
/* Counts the points after which a draw must see in its textures what earlier draws wrote: the guest's texture barriers
   (NVN's INVALIDATE_TEXTURE, renderer.c's barrier kind 0), the 3D engine's texture data cache invalidation (kind 2),
   the end or a wait of a GPFIFO submission, and each present.
   Between two of them the console's texture caches may still hold what was there before, so a snapshot of a target a
   draw samples while rendering to it (vk_rt_snapshot) is reused. Atomic */
extern _Atomic u64 g_vk_texture_epoch;
void vk_release_need(u64 gva, u64 len);
int vk_release_read(u64 gva, void* dst, u64 len);
int vk_release_pending(u64 gva, u64 len); /* a queued release's payload covers GPU range [gva, gva + len) (vk_lock) */
/* a samples-passed report a draw reads before it is performed: its count, len bytes (4 or 8) at byte at of what was
   read, is counter's segments [first, end), written there on the GPU (vk_query_counts) */
typedef struct {
    u32 counter, at, len;
    u64 first, end;
} SamplesCount;
/* vk_release_read's, with the samples-passed reports queued over the range that the GPU can write there left out of dst
   (zeros) and listed in counts, at most max of them, *n set: no wait for those */
int vk_release_read_counts(u64 gva, void* dst, u64 len, SamplesCount* counts, u32 max, u32* n);
extern _Atomic u64 g_vk_release_forwards;   /* statistics: reads vk_release_read answered */
extern u64 g_vk_dset_new, g_vk_dset_reused; /* statistics: descriptor sets written, reused for the same contents */
extern u64 g_vk_itable_uploads, g_vk_itable_reused, g_vk_itable_bytes; /* indexed uniform staging statistics */
void vk_render_upload_cache_reset(void); /* renderer start: invalidate staging addresses from an earlier device */
u32 vk_release_value(u32 id);
u32 vk_release_value_at_least(u32 id);
/* the event slots the syncpoint increments this thread performed under vk_lock reached, signaled (nvdrv.c's
   syncpt_events): the outermost vk_unlock's, after the lock goes */
void vk_release_events(void);
int vk_release_events_due(void); /* this thread has events for vk_release_events to signal */
/* renderer.h render_predicate and render_predicate_drop. A predicate is its slot + 1 (query.c), with VK_PRED_EQUAL for
   a draw when the count is zero */
#define VK_PRED_EQUAL 0x80000000u
int vk_render_predicate(u64 a, int equal, u32* pred);
void vk_render_predicate_drop(u32 pred);
/* the cases of vk_render_predicate since the last stats, counted under vk_lock and logged at log=2 only. A "CPU" case
   is a -1: the caller (nvn_draw.c) reads the counts, and waits for them to land */
void vk_render_predicate_log(void);
void vk_release_retire(u32 id);
int vk_release_wait(u32 id, u32 thresh, int block); /* renderer.h's release_wait */
void vk_release_drain(void);
/* the queued releases whose payloads meet GPU range [gva, gva + size), with all queued before them: performed before
   the GMMU changes that range. A release writes its payload, and takes its pages' counts back, through the GMMU when
   it is performed, so a change of its own range in between would point both at other memory. A release elsewhere
   keeps its place in the queue: a map of fresh GPU memory waited for all of the GPU's queued work, with vk_lock held,
   up to half a second at a time while one game streamed in its scenery */
void vk_release_drain_gpu(u64 gva, u64 size);
/* query.c: the samples-passed counter with occlusion queries (renderer.h samples_*), under vk_lock. vk_query_draw before
   a game's draw in a rendering pass, vk_query_pass_end before the pass ends or a draw of the renderer's own in it
   (render.c), vk_query_flush outside a pass before a submit (cmd.c), where the reports' copies are recorded */
extern int g_vk_query_any;
void vk_query_draw(VkCommandBuffer cb, u32 owner); /* counted as the targets' samples, the guest's */
#define vk_query_draw_fast(cb, owner)                                                                                  \
    do {                                                                                                               \
        if (g_vk_query_any) vk_query_draw((cb), (owner));                                                              \
    } while (0)
void vk_query_pass_end(VkCommandBuffer cb);
void vk_query_flush(VkCommandBuffer cb);
void vk_query_reset(u32 owner);
void vk_query_enable(u32 owner, int on);
int vk_query_enabled(u32 owner);
int vk_query_report(u32 owner, u64 gva, u32 len, u64 ticks);
/* a report performed (release.c): the count of counter's segments [first, end) */
u64 vk_query_value(u32 counter, u64 first, u64 end);
u64 vk_query_peek(u32 counter, u64 first, u64 end); /* the same, out of order, changing nothing */
/* writes the n counts of reports not performed yet into buf, whose bytes from off on were read at their at: 1, or 0
   when they can't be counted on the GPU (the caller then reads the reports performed) */
int vk_query_counts(VkBuffer buf, u64 off, const SamplesCount* counts, u32 n);
extern _Atomic u64 g_vk_counts_on_gpu; /* statistics: the counts vk_query_counts wrote */
#define VK_QUERY_COUNTERS 8    /* query.c's samples-passed counters, a draw owner's each */
/* render enable predicates (release.c's vk_render_predicate): a queued report of counter's segments [first, end) gets
   a predicate slot, held once, that the next vk_query_pred_flush writes (2, *slot set), or its count is known now: 1
   not zero, 0 zero. -1 when there can be no predicate: the device can't make them, or there's no memory for the
   batch. The reports of a counter come in their queue order, each with what the one before it in its epoch, still
   queued, is known to be (prev, ending at prev_end): the count up to there, which it goes on from. first may be the
   end of an earlier report of the epoch: the predicate is then whether the two reports' counts differ */
enum { VK_PRED_PREV_NONE, VK_PRED_PREV_ZERO, VK_PRED_PREV_NONZERO, VK_PRED_PREV_SLOT };
int vk_query_pred_ok(void); /* the device makes predicates (VK_EXT_conditional_rendering); makes the shader */
int vk_query_pred_job(u32 counter, u64 first, u64 end, u64 prev_end, int prev, u32 prev_slot, u32* slot);
int vk_query_pred_flush(void); /* records the batch's shader; 0 without memory, its slots let go */
void vk_query_pred_hold(u32 slot);
void vk_query_pred_drop(u32 slot);
VkBuffer vk_query_pred_buffer(void); /* a predicate's word is at slot * 4 */
/* a predicate slot, held once, that the GPU writes now with whether the 64-bit values at a and a + 16 differ: 1, or 0
   when it can't be made */
int vk_query_pred_compare(u64 a, u32* slot);
void vk_buf_mem_need_map(u64 gva, u64 len);
void vk_buf_before_write(u64 gva, u64 len);
void vk_buf_land(void);
void vk_buf_land_syncwait(void);
void vk_buf_land_map(void);
void vk_buf_frame_done(u64 frame);
void vk_buf_frame_done_log(void); /* the time of its parts since the last report */
void vk_buf_host_barrier(VkCommandBuffer cb, u64 frame);
void vk_buf_frame(void);
/* Land GPU-written bytes only where guest memory still matches the shader's input snapshot. */
void vk_result_begin(void);
void vk_result_end(void);
int vk_result_landing(void);
void vk_write_changed(u64 addr, const u8* res, const u8* org, u32 size);
/* the same, telling run each run of changed granules: the 8-byte pieces of the result from its start on (the last may be
   shorter) where res and org differ, merged when they touch, in order */
typedef void (*VkChangedRun)(void* user, u32 from, u32 to);
void vk_write_changed_runs(u64 addr, const u8* res, const u8* org, u32 size, VkChangedRun run, void* user);
/* 1 if [host, host+len) was written since the write-tracking clock read `since`, 0 if not, -1 when write tracking
   can't tell (no host pointer, or not available): then check the contents */
int vk_written_since(const u8* host, u64 len, u32 since);
/* vk_written_since with no lock when nothing needs taking in, else -2 */
int vk_written_since_nolock(const u8* host, u64 len, u32 since);
/* nonzero when [host, host + len) needs nothing taken in for vk_written_since: safe with no lock */
int vk_ww_settled(const u8* host, u64 len);
/* vk_written_since where it needs no scan: its 4 MiB leaves taken in for this epoch already (by an earlier query), no
   alias of guest memory and no import over the range. -1 where it would scan or can't tell: vk_written_since asks then */
int vk_written_quick(const u8* host, u64 len, u32 since);
/* fn(user, at, n) for each run of [host, host + len) on pages written after since, at the range's byte offset at: for
   a range vk_written_since(host, len, since) has just found written, so its pages are marked */
void vk_written_runs(const u8* host, u64 len, u32 since, void (*fn)(void*, u64, u64), void* user);
u32 vk_ww_now(void);
extern _Atomic u32 g_vk_wclock;
#define vk_ww_now_fast() atomic_load_explicit(&g_vk_wclock, memory_order_acquire)
/* nonzero when the tracking can mark nothing new since a query that left the clock at clock in epoch epoch: the same
   epoch (its leaves taken in stay taken in), the same clock (no page stamped since), and no change waiting to be
   taken in. A query of a range whose leaves that query took in then finds no page written after clock */
int vk_ww_quiet(u32 epoch, u32 clock);
/* the generations by guest address (addr_gens.h) of the pages under [host, host + len) into *gen: 1, or 0 where they
   tell nothing (no host pointer, or a range too wide). They move when the tracking stamps one of those pages written,
   which it does when it takes a scan in (vk_ww_take): take the range in first */
int vk_ww_gen(const u8* host, u64 len, u32* gen);
/* vk_written_since without its answer: the scans and changes over [host, host + len) taken in, so the stamps and the
   dirty bits of its pages are up to date. 0, or -1 where vk_written_since is -1. Under vk_lock */
int vk_ww_take(const u8* host, u64 len);
/* 1 if the page at guest address cpu was stamped written after the clock read since (as vk_written_since asks) */
int vk_ww_page_after(u64 cpu, u32 since);
/* The page cache's dirty bits, a bit a 4 KiB page of guest memory, set with each stamp of the write tracking and
   cleared by the page cache when it takes a page's bytes. vk_ww_dirty_init makes them (0, or -1 when there is no
   memory: then no bits are set). vk_ww_dirty_any is 1 if a page of [cpu, cpu + len) has its bit (and always 1 with no
   bits), and vk_ww_dirty_clear clears those of [cpu, cpu + len). Under vk_lock */
int vk_ww_dirty_init(void);
int vk_ww_dirty_any(u64 cpu, u64 len);
void vk_ww_dirty_clear(u64 cpu, u64 len);
/* [host, host + len)'s hot pages (write_tracking_hot_pages, plat_ww_cool), and those at its pages' other addresses, protected
   again and taken in as written, so the next vk_ww_now is a baseline after which "written" stands for a write: for a
   render target, whose write-back keeps memory's bytes on the pages written since its baseline. A hot page reads as
   written at every scan. Called after the range's writes were taken in (vk_written_since), whose scan may leave a page
   hot itself. Under vk_lock */
void vk_ww_cool(const u8* host, u64 len);
void vk_ww_new_epoch(void); /* the CPU may have written what a GPU stream reads next: write tracking scans again */
/* The epoch of the CPU's writes the calling thread's checks see: a cache that trusts a check for the rest of its epoch
   stamps this one, read before the check (or the read of memory) it stands for. A job's checks see the epoch it began
   in, not a later submission's: a check stamped with that one would vouch for writes it never looked for */
u32 vk_ww_epoch(void);
u32 vk_ww_epoch_newest(void); /* the newest epoch, which a thread that runs a stream's job may not see yet */
/* the calling thread runs a job of a stream (1: its checks see the CPU's writes from before the newest epoch now, and
   from before the waits it ends) or stops (0: they see every epoch's) */
void vk_ww_stream(int on);
void vk_ww_seen(void);                 /* renderer.h mem_seen: the running job's checks take in the newest epoch */
void vk_mem_changed(u64 cpu, u64 len); /* gpu.c's g_gpu_mem_changed: the range counts as written */
/* own.c's landed hook: host pages [cpu, cpu + size) a landing wrote, with their bytes then, whose next report as
   written counts only if those changed */
void vk_ww_landed(u64 cpu, u64 size, const u8* bytes);
/* own.c's open hook: the pages of a watch in place open by go(ctx), with no report as written but of those whose bytes
   changed as they opened (bytes: their place in their buffer's view) */
void vk_ww_open(u64 lo, u64 hi, const u8* bytes, void (*go)(void* ctx), void* ctx);
/* the host pages [lo, hi) are trapped in place next, where no scan looks: what the CPU wrote there so far is noted as a
   scan finds it. Under vk_lock */
void vk_ww_watching(u64 lo, u64 hi);
void vk_ww_stats(u32 presents); /* the stats: the write tracking's epochs and scans since the last, a line */
/* tests: the landed pages' list sorted as a scan's take sorts it, its length, or ~0u when it isn't one entry a page in
   the pages' order; and the hash kept for the host page at cpu (0 for none) */
u32 vk_ww_landed_check(void);
u64 vk_ww_landed_hash(u64 cpu);

/* pipeline.c */
/* the constant buffer words a translation read (the translator resolves BRX jump tables through them): what it made
   is only reused while they still hold the same */
typedef struct {
    u32 idx, off, ok, v;
} VkCbRead;
typedef struct {
    VkCbRead* r;
    u32 n;
} VkCbReads;
/* a translation's count of the submits whose first draw found the same words a fold would take (cb_fold.h,
   vk_cb_stable_note) */
typedef struct {
    u64 words, submit; /* the hash of the words the last draw counted found (vk_cb_fold_words), and its submit */
    u32 same;          /* the submits in a row that found them */
} VkCbStable;
typedef int (*VkCbReader)(u32 idx, u32 off, u32* out);
/* the window of a program's bytes that vk_shader_get reads from its SPH (pipeline.c says why it is this wide) */
#define SH_CODE 0x100000u
/* Read/hash a program into code, SH_CODE bytes zero-padded, without cohering unrelated trailing data. Holds
   vk_lock. */
void vk_shader_read_code(u64 gva, u8* code, u32* len, VkCbReader read);
u32* vk_translate_spirv(const u8* code, u32 max_bytes, int stage, ShaderInfo* si, size_t* words, VkCbReader read,
                        VkCbReads* reads);
/* A compute pipeline kept across runs in the pipeline file (pipeline_file.h's PF_CSPIPE). vk_pf_cspipe (pipeline.c):
   one made this run, of key, launch (the block's threads x y z, its shared memory bytes, then the program's address
   less 80, which a program of absolute branches is translated at: CsPipe's flow_base), the reads cbr its
   translation made, nkey bytes of compute.c's variant key and ncode bytes of its program window. vk_cs_pipe_load
   (compute.c), on the file's reading thread: one of an earlier run translated again with its reads and made, then put
   where the dispatches find it; with record, kept in the file again too (a file of another build being rebuilt). 1
   when it was made */
void vk_pf_cspipe(u64 key, const u32 launch[5], const VkCbReads* cbr, const void* vkey, u32 nkey, const u8* code,
                  u32 ncode);
int vk_cs_pipe_load(const u32 launch[5], const u32* cbr, u32 ncbr, const u8* vkey, u32 nkey, const u8* code, u32 ncode,
                    int record);
/* why the device can't take the module: a capability it declares (Float64, Int64) whose feature is off, or NULL */
const char* vk_spirv_unavailable(const u32* spv, size_t words);
u64 vk_shader_hash(const u8* code, u32 max_bytes, u32* out_len, VkCbReader read); /* BRX tables through read */
/* where each new shader's snx-shaderc corpus entry goes: shader_corpus, else with diag=1 captures/shaders beside
   the games; NULL for neither */
const char* vk_corpus_dir(void);
int vk_cb_reads_hold(const VkCbReads* reads, VkCbReader read);
typedef struct VkSh {
    u64 hash;
    u32 mask[SH_KEY_WORDS]; /* vk_shader_get's masks, including the geometry passthrough skip mask */
    int stage;
    VkCbReads cbr;
    ShaderInfo si;
    VkShaderModule mod;
    /* a task program of the compute-task path: its SPIR-V, whose entry point is a compute one, kept for the compute
       pipeline the draw dispatches it with (render.c's mesh_task_pipe) */
    u32* spv;
    u32 nspv;
    int indexed; /* it reads indexed textures: its set needs the texture array bindings (vk_playout) */
    int failed;
    int shipped; /* a program the game ships, translated before a draw asked for it: 2 once one found it */
    int texture_draw; /* the renderer's texture draw program (draw_texture_shader.c): its coordinates come divided by
                         the texture's size (render.c's rectangle), whatever the header says of them */
    u32 clen, clen_a;
    u64 qh, qh_a;
    /* cb_fold.h: the constant buffer words the translation holds as constants; whether its draws were asked whether
       one that folds more is to be made; whether those words stopped holding once; the slot + 1 of the one that folds
       more being made from its draws' words (pipeline.c's fold jobs), 0 for none; its draws' words, counted */
    u32 nfold;
    _Atomic u8 fold_asked, fold_job; /* stored atomically: a draw reads them with no lock */
    u8 fold_broke;
    VkCbStable fold_stable;
    struct VkSh* next;
} VkSh;
/* Generated graphics modules share the persistent shader/pipeline ownership and cache. Caller holds vk_lock. */
VkSh* vk_shader_generated_find(u64 hash, int stage, const u32 mask[SH_KEY_WORDS]);
void vk_shader_generated_record(VkSh* shader, const u32* spv, size_t words, const u8* source, u32 bytes);

/* the pipeline layout whose sets have no texture array bindings: compute's, and the one push constants go through
   (every layout has the same push constant range) */
extern VkPipelineLayout g_vk_playout;
VkPipelineLayout vk_playout(u32 arrays); /* arrays: a bit per set (shader_vk_set) that has them */
/* the layout of a compute dispatch's sets: vk_playout's, without the independent sets that a graphics pipeline
   library's parts use (the compute-task path's task program, render.c) */
VkPipelineLayout vk_playout_compute(u32 arrays);
VkShaderStageFlags vk_set_stages(int set); /* the stages that see descriptor set set (pipeline.c) */
int vk_graphics_playout_is(VkPipelineLayout layout);
extern int g_vk_preserve_infnan;
extern int g_vk_preserve_infnan64;
extern int g_vk_flush_denorm;
/* SH_FTZ_*: how translations get the console's FP32 flush to zero, from g_vk_flush_denorm and vk_ftz_native */
extern int g_vk_ftz;
/* whether the translations made from now on fold constant buffer words (cb_fold.h): they do, but in a test of the
   difference */
void vk_cb_fold_switch(int on);
/* ftz_probe.c: 1 when the device flushes FP32 subnormals in FADD, FMUL and FFMA as the console's FTZ does, in a module
   that declares no denormal mode (it runs a compute shader and waits for it: at the renderer's start only) */
int vk_ftz_native(void);
/* hmma_pick.c: the way an SM86 compute program's HMMA takes off the matrix unit, by hmma_mode: Auto's from the file
   the HMMA bench keeps in cache_dir for the driver (driver_tag), or from the bench, which it runs and waits for where
   the file is not this driver's (at the renderer's start only, before any translation) */
void vk_hmma_pick(const char* cache_dir, const char* driver_tag);
extern VkShaderStageFlags g_vk_subgroup_stages;
/* the stages whose subgroups hold whole quads, of any size from 4 lanes, with shuffles: a fragment program's reads
   inside its quad, where g_vk_subgroup_stages has not the stage. And the lanes of the device's subgroups */
extern VkShaderStageFlags g_vk_quad_stages;
extern u32 g_vk_subgroup_lanes;
/* what a log line says after a refusal for a warp's other lanes, the lanes of the device's subgroups beside the 32 that a
   warp has, into out, which it returns: nothing after another refusal. The reason itself is kept in the corpus and has a
   fixed length (ShaderInfo.first_unsupported) */
const char* vk_lane_note(char out[32], const ShaderInfo* si);
/* by set, shader_vk_set(stage): [0] without the indexed texture arrays, [1] with them. A set holding 512 array
   descriptors cost the driver twice the time to bind (one game's 6,700 draws a frame), so only an indexed shader's has
   them */
extern VkDescriptorSetLayout g_vk_dslayout[2][10];
/* a hash of what the layouts of g_vk_dslayout are made of (pipeline.c), in the key of a shader object's binary */
extern u64 g_vk_dslayout_hash;
extern u32 g_vk_stage_sets; /* sets in the pipeline layout: 5, or 2 without the tessellation and geometry stages */
/* the stages that read the push constants: every graphics stage reads the viewport/depth parameters in pc[0..3]
   (the last one before rasterization applies them); fragment reads the alpha test in pc[4..6] and sprite T flip
   in pc[7]. The task and mesh stages, where the device has them (g_vk.mesh_stages), read the first workgroup in
   pc[0] and the depth fix in pc[1] */
#define VK_PUSH_STAGES                                                                                                 \
    (VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT |                                           \
     VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT | VK_SHADER_STAGE_GEOMETRY_BIT | VK_SHADER_STAGE_FRAGMENT_BIT |       \
     g_vk.mesh_stages |                                                                                               \
     /* the compute-task path's task program, a compute dispatch of the same layout (sm86.h) */                        \
     VK_SHADER_STAGE_COMPUTE_BIT)
void vk_pipeline_init(void);
/* the shader at gva (after a VertexA program at gva_a, or 0). The masks key integer inputs: attributes for the
   vertex stage, textures and render target outputs for the fragment stage. dc_funcs and unfed, the fragment stage's,
   key the vertex stage's unsigned and signed textures (its first 32). rt_int keys the primitives of the
   tessellation evaluation and geometry stages (ShaderInfo.rt_int_mask). clip: the clip distances the 3D engine
   enables, and SNX_SH_NOT_LAST (the stages before rasterization). xfb: what transform feedback captures of the last stage before
   rasterization's outputs (ShaderInfo.xfb), NULL for none. ds: the draw state whose programs key a fragment program
   (its early fragment tests) and a geometry program (its passthrough mask), and whose bound constant buffers the
   translator reads to resolve indirect branches. NULL for none. rect: the textures a fragment or vertex program
   samples whose headers take unnormalized coordinates (ShaderInfo.tex_rect_mask) */
VkSh* vk_shader_get(const DsState* ds, u64 gva, u64 gva_a, int stage, u64 int_mask, u64 sint_mask, u32 rt_int,
                    u32 rt_sint, u32 clip, u64 dc_color, u32 dc_funcs, u32 unfed, u64 rect, const ShXfb* xfb,
                    const u8* query_hint, u64 advanced_blend, u32 advanced_mask, u32 img_int, u32 img_sint);
/* vk_shader_get with a fragment program's configuration (SH_FS_CONFIG_MASK) or a vertex program's position copy
   (fs_config), and a fragment program's min/max textures (minmax: the first SH_MINMAX_SLOTS slots of
   ShaderInfo.tex_minmax_mask, then theirs of tex_minmax_max from bit SH_MINMAX_SLOTS on), and a fragment program's
   ShaderInfo.predraw_slots (predraw). early: the fragment program declares early fragment tests though the guest
   didn't ask, where they give the same result (a pre-draw capture's stores would otherwise stop the GPU's early
   depth culling) */
VkSh* vk_shader_get_ex(const DsState* ds, u64 gva, u64 gva_a, int stage, u64 int_mask, u64 sint_mask, u32 rt_int,
                       u32 rt_sint, u32 clip, u64 dc_color, u32 dc_funcs, u32 unfed, u64 rect, const ShXfb* xfb,
                       const u8* query_hint, u64 advanced_blend, u32 advanced_mask, u32 img_int, u32 img_sint,
                       u32 fs_config, u32 minmax, u64 predraw, int early);
/* An Ounce's task or mesh program at gva (stage ST_TS or ST_MS), with the fields of its key k: vk_shader_get with the
   fields in the key's words, and the per-primitive SPH that k names read from the program's code area. A fragment
   program drawn after a mesh program takes the generics that it writes per primitive (ShaderInfo.prim_mask) in the
   clip word of its key */
VkSh* vk_shader_mesh(const DsState* ds, u64 gva, int stage, const DsMeshKey* k, u32 payload_stride, int task_compute);
/* whether the constant buffer words s's translation read still hold in ds's bound buffers (vk_shader_get's check on
   a hit, for a caller that kept s) */
int vk_shader_cb_hold(const DsState* ds, const VkSh* s);
/* whether nothing wrote the code of s at gva (and its VertexA's at gva_a, 0 for none) since wseen (vk_ww_now) and gw
   (gpu_mem_generation): vk_shader_get's own check of a shader it found at that address before */
int vk_shader_code_quiet(const VkSh* s, u64 gva, u64 gva_a, u32 wseen, u64 gw);
/* counts the translations put in the shader table: after a new one, vk_shader_get can give another translation of
   a program than it gave before */
u32 vk_shader_fold_gen(void);
extern _Atomic u32 g_vk_fold_gen;
#define vk_shader_fold_gen_fast() atomic_load_explicit(&g_vk_fold_gen, memory_order_acquire)
/* draw_slots=3's fold seals (render.c): a sum of what binds the banks whose words a translation read. With chosen, of
   each translation of its program, and with the inline blocks' generations */
u32 vk_shader_cb_banks(const VkSh* s, int chosen);
u64 vk_shader_cb_bind_sum_mask(const DsState* ds, int stage, u32 seen, int chosen);
u64 vk_shader_cb_bind_sum(const DsState* ds, const VkSh* s, int chosen);
/* whether the words a translation read or folded from ds's inline blocks are still those it read */
int vk_shader_cb_inline_hold(const DsState* ds, const VkSh* s);
/* whether a translation of a program that folds more than s missed only on words that can't be read without a
   landing: the chooser can take it after the landing, with no other event */
int vk_shader_chosen_unsure(const DsState* ds, const VkSh* s);
/* the GPU ranges of ds's guest memory banks that a translation read or folded words of (with all, any translation of
   its program), one for each bank from its first word to its last: their count, max + 1 when there are more than max */
u32 vk_shader_cb_spans(const DsState* ds, const VkSh* s, int all, u64* gva, u32* len, u32 max);
/* whether no other translation of s's program folds more constant buffer words than s (cb_fold.h) */
int vk_shader_fold_top(const VkSh* s);
/* whether s is the translation of its program that vk_shader_get takes for ds: it holds, and no translation that
   folds more words holds. For a caller that kept s, where vk_shader_fold_top(s) is 0 */
int vk_shader_chosen(const DsState* ds, const VkSh* s);
/* a draw's vertex layout: attributes by location and the bindings they read, as a pipeline's vertex input state
   holds them or vkCmdSetVertexInputEXT sets them */
typedef struct {
    u32 nattr, nbind;
    struct {
        u32 loc, binding, format, offset;
    } attr[32];
    struct {
        u32 divisor; /* 0: per vertex */
        u32 stride;  /* only without has_dynamic_stride, else 0 */
    } bind[33];      /* bindings 0..nbind-1: a binding per attribute at most, and one for constant attributes */
} VertexLayout;
typedef struct {
    VkShaderModule vs, fs;
    VkShaderModule tcs, tes, gs; /* tessellation control and evaluation, geometry: VK_NULL_HANDLE when off */
    u32 patch;                   /* control points of a patch, with tessellation */
    /* bit 0: an Ounce's mesh pipeline. vs is its mesh shader and tcs its task shader (VK_NULL_HANDLE for none), and
       it has no vertex input, input assembly or tessellation state (topo_class and vi stay 0). Bits 1 and 2 (PIPE_
       MESH_WHOLE): the mesh and the task workgroup are whole subgroups, which the pipeline then requires */
    u32 mesh;
    /* POINT_LIST, LINE_LIST, TRIANGLE_LIST, their adjacency forms or PATCH_LIST: the topology is dynamic within its
       class */
    u32 topo_class;
    u32 polygon;
    u32 depth_clamp;
    /* with has_depth_clip_enable, whether the geometry is clipped against the depth planes apart from the clamp: 1 not,
       2 clipped (VkPipelineRasterizationDepthClipStateCreateInfoEXT); 0 without it, depth_clamp deciding both */
    u32 depth_clip;
    /* all zero with dynamic vertex input (g_vk.vertex_input_dynamic): each draw sets its own (render.c), and one
       pipeline serves every layout its programs are drawn with */
    VertexLayout vi;
    /* the vertex program fetches its own attributes (ShaderInfo.vertex_fetch): vi is all zero, and the pipeline has
       an empty vertex input state, none of it dynamic */
    u32 fetch;
    u32 ncolor;
    u32 color[8];
    u32 depth, stencil;
    struct {
        u32 en, sc, dc, cop, sa, da, aop, mask;
    } blend[8];
    VkAdvancedBlend advanced;
    u32 feedback; /* VK_PIPELINE_CREATE_COLOR_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT, without the dynamic state for it */
    u32 provoking_last;  /* the last vertex provokes (has_provoking_last) */
    u32 logic_op;        /* 0, or the VkLogicOp the color targets take in place of blending, plus 1 */
    u32 arrays;          /* the sets with texture arrays: its layout, vk_playout(arrays) */
    u32 heaps;           /* graphics descriptor heap mappings instead of descriptor-set layouts */
    u32 cb_addr[5];      /* with heaps, by set: the constant buffer slots mapped by address (vk_cb_addr_mask) */
    u32 samples;         /* the targets' VkSampleCountFlagBits (0 taken as 1) */
    VkCoverage coverage; /* color-only target-independent rasterization, all zero for ordinary multisampling */
    VkSampleLocations sample_locations;
    u32 coverage_to_color; /* zero off, else the integer color attachment index+1 */
    /* with several samples, DsRasterKey's: the samples the sample mask leaves out, alpha to coverage and to one */
    u32 sample_off, alpha_to_coverage, alpha_to_one;
    u32 sample_shading; /* every sample is shaded (sampleRateShading), with several samples */
    u32 conservative;   /* DsRasterKey's (has_conservative): 0 off, else 1 plus the dilation in quarter pixels */
    /* what the pipeline gives the fragment module's specialization constants (shader.h's SH_SPEC_), of those the
       module declares; 0 is every constant at its default, a pipeline with none given. PIPE_SPEC_ALPHA's bits: the
       alpha test's function, as its difference from always (SH_SPEC_ALPHA_ALWAYS ^ the function). Then a bit each for
       the lower-left window origin and the point sprite's flipped T */
    u32 fs_spec;
    /* what the pipeline gives the vertex module's fetch constants (shader.h's SH_SPEC_FETCH): the format of each
       attribute a vertex program that fetches reads, 16 bits an attribute and two attributes a word
       (vk_pipe_vs_fetch); all zero for a program that fetches none */
    u32 vs_fetch[16];
} PipeKey;
/* a write mask of PipeKey.blend that marks the key's blending as dynamic state (vk_pipe_blend_key): every target's
   blend and write mask are set by the draw, which no static mask (4 bits) can be taken for */
#define PIPE_BLEND_DYNAMIC 0x10u
/* recorded: the blend enables, equations and write masks of a draw's n color targets as dynamic state (cba as
   vk_pipe_blend gives them) */
void rec_CmdSetColorBlendState(VkCommandBuffer cb, u32 n, const VkPipelineColorBlendAttachmentState* cba);
#define PIPE_SPEC_ALPHA       7u
#define PIPE_SPEC_LOWER_LEFT  8u
#define PIPE_SPEC_SPRITE_FLIP 16u
#define PIPE_SPEC_DRAW_VARYING 32u /* the vertex program right before the fragment program gives its block (draw_index) */
/* the overestimation of conservative rasterization of a PipeKey.conservative, within the device's most (pipeline.c) */
float vk_conservative_extra(u32 conservative);
#define PIPE_MESH_WHOLE(stage) (2u << ((stage) == ST_TS)) /* PipeKey.mesh's bit of a whole stage's workgroup */
/* PipeKey.mesh's bit of the compute-task path: the draw's vs is the mesh program and there is no task stage (its task
   program is dispatched before the draw, render.c's mesh_task_dispatch) */
#define PIPE_MESH_TASK_COMPUTE 8u
/* the pipeline for k, made when new and waited for while a worker makes it: NULL only when it can't be made */
VkPipeline vk_pipeline_get(const PipeKey* k);
/* the key a file of earlier runs' shaders and pipelines must have to be read: the device, the build, and what changes
   what a pipeline key means (dynamic vertex input among them), into out; the length of its guest part, which the
   pipelines depend on, in *guest */
void vk_pipeline_file_key(char* out, size_t n, size_t* guest);
/* a draw's pipeline: the pipeline, or a stand-in the recording thread waits for at its bind (vk_pipeline_resolve, the
   pipeline a stand-in names, or h itself) */
VkPipeline vk_pipeline_get_deferred(const PipeKey* k);
VkPipeline vk_pipeline_resolve(VkPipeline h);
/* The presents a link of pipeline libraries is drawn in before its optimized pipeline is made. The optimized one is
   the pipeline compiled again, seconds of a worker for a large program, and a first run queued one for every link,
   those of a scene drawn once included (a loading screen's, the shader file's that no draw asks for again). A link
   drawn in three presents is one the game keeps drawing */
#define PIPE_OPT_PRESENTS 3u
/* h bound to a graphics command buffer (rec_CmdBindPipeline, under vk_lock): a stand-in of a link counts the presents
   it is drawn in, and its optimized pipeline is made once they are PIPE_OPT_PRESENTS (pipeline.c) */
void vk_pipeline_bound(VkPipeline h);
/* the links whose optimized pipeline was asked for so far: drawn in that many presents, or by a draw that binds the
   link's own handle (vk_pipeline_get) */
u64 vk_pipeline_opt_asked(void);
/* h, resolved (vk_pipeline_resolve or vk_pipeline_now), bound to cb: a pipeline, or a draw's shader objects with the
   state of its key (shader_objects.c) */
void vk_pipeline_bind(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline h);
/* the layout a draw of handle h binds its sets with: a draw with shader objects has one of no independent sets */
VkPipelineLayout vk_pipeline_layout(VkPipeline h, u32 arrays);
/* the color targets' blend states of k, as a draw pipeline has them (pipeline.c) */
void vk_pipe_blend(const PipeKey* k, VkPipelineColorBlendAttachmentState cba[8]);
/* the pipeline h names when it is ready, else h itself, without waiting: a stand-in and its pipeline are one */
VkPipeline vk_pipeline_ready(VkPipeline h);
/* h's pipeline if it is ready, else VK_NULL_HANDLE, *pending saying whether a worker still makes it */
VkPipeline vk_pipeline_now(VkPipeline h, int* pending);
/* so far: pipelines made, how many of them the pipeline cache had, ms the workers took making them, ms the GPU thread
   waited for new ones, shaders translated, ms translating them */
void vk_pipeline_stats(u64* pipes, u64* hits, u64* make_ms, u64* wait_ms, u64* shaders, u64* shader_ms);
/* the shader cache of earlier runs (the pipeline file) as it was read: 1 when it held no shader and no pipeline,
   which this run then translates and makes as draws ask; 0 when it held some, or when none is kept (shaders
   recorded); -1 while it is still being read */
int vk_pipeline_cache_cold(void);
/* of those shaders, the ones translated beside a translation of their program that held, to hold more of a draw's
   constant buffer words as constants (cb_fold.h) */
u64 vk_shader_folds(void);
/* A draw of s, a translation of the fragment program at gva, with the pipeline of key k (NULL for none), after its
   pipeline and before what its setup read is checked (it can read guest memory). s's first draw in each submit counts
   the words a translation that folds more would hold (cb_fold.h); after SH_CB_FOLD_STABLE submits in a row of the same
   words, that translation is made on the pipeline workers, then its pipelines with the keys of s's draws, and it goes
   in the tables once they are made: the draws go on with s meanwhile, and the one that takes it waits for nothing */
void vk_shader_fold_draw(const DsState* ds, VkSh* s, u64 gva, const PipeKey* k);
/* so far: the translations that fold a program's draws' words made beside the draws (vk_shader_folds), the pipelines
   made for them before a draw took one, and those dropped (their words gone, or a pipeline of theirs not made) */
void vk_shader_fold_stats(u64* made, u64* twins, u64* dropped);
/* with pipeline libraries, so far: the parts made by part (vertex input, pre-rasterization, fragment shader,
   fragment output), how many of them the pipeline cache had and ms making them; the fast links and their ms; the
   optimized pipelines made in the background and their ms */
void vk_pipeline_lib_stats(u64 made[4], u64 hits[4], u64 make_ms[4], u64* links, u64* link_ms, u64* opts,
                           u64* opt_ms);
/* so far: the draws' new pipelines that waited in the workers' queue, the ms they waited, the ms of those queued while
   every worker was busy with one or more on an optimized pipeline, and the longest wait; the most workers that made
   optimized pipelines at once */
void vk_pipeline_lib_waits(u64* waits, u64* wait_ms, u64* behind_opt_ms, u64* max_ms, int* opt_workers);
/* the shipped programs' parts warmed into the pipeline cache ahead of their draws: made, those the cache had, their ms */
/* the optimized links asked of the pipeline cache alone before a fast link, those it had, and the ms of the asks */
void vk_pipeline_lib_cached_stats(u64* tries, u64* cached, u64* ms);
void vk_pipeline_lib_warm_stats(u64* made, u64* hit, u64* ms);
void vk_tex_stats(u64* uploads, u64* bytes); /* texture uploads from guest memory so far, and their bytes */
u64 vk_tex_hashes(void); /* texture memory hashed so far, whole or sampled, to learn whether it changed */
u64 vk_rt_made(void);                        /* render targets made so far */
VkPipelineCache vk_pipeline_cache(void);     /* for pipelines made elsewhere (compute) */
/* of vk_tex_stats' uploads, the ones of some blocks alone (texture.c tex_patch): the blocks of the pages that changed
   since the last check, or that a texture with holes in its mapping has mapped */
void vk_tex_partial_stats(u64* loads, u64* bytes);
/* the log lines of the texture checks over the last 600 presents (texture.c tex_check), whose counts start over */
void vk_tex_check_log(void);
/* the log line of what textures took from drawn targets and storage image surfaces (texture.c tex_take_drawn) */
void vk_tex_take_log(void);
/* those counts since the last log: targets and storage surfaces taken, refused for their format class, scaled, at no
   level or layer, with newer memory, then the loads of pieces that left some out and their bytes */
void vk_tex_take_counts(u64 out[8]);
/* the drawn targets a texture did not take because their level had no memory and found none (tex_take_drawn), so far */
u64 vk_tex_take_unbound(void);
/* since the last log: the texture checks, those quiet (one compare), and those draw_state_check=1 found changed */
void vk_tex_check_counts(u64* checks, u64* quiet, u64* quiet_wrong);
/* the full checks since the last log by what ended the quiet: never quiet, a present, an epoch, a write; then the epochs
   and the presents a texture stayed quiet over */
void vk_tex_full_counts(u64 out[6]);
void vk_pipeline_save(int at_exit);
/* the shaders and pipelines this session made, held in memory while the game ran, written to the shader cache's file
   (pipeline_file.h's pf_save): when the game closes, and when the app leaves the screen. Any thread. A level of 0
   packs with zstd's highest */
void vk_pipeline_file_save(int level);
/* that save as it goes and its stop, from any thread (pipeline_file.h's pf_saving and pf_save_stop) */
void vk_pipeline_file_saving(u64* total, u64* packed, u64* kept);
void vk_pipeline_file_save_stop(void);
VkShaderModule vk_module_spv(const u32* words, size_t count);
VkShaderModule vk_module_spv_location(const u32* words, size_t count, u32 location);
/* pipelines of earlier runs made in the background: made so far, how many the pipeline cache had, and still to make */
void vk_pipeline_prewarm_stats(u64* made, u64* hits, u64* left);
/* the pipelines made in under 5 ms, the draws' and the file's: from a cache, whatever the driver's feedback says; and
   the draws' made as shader objects, which no pipeline cache serves */
void vk_pipeline_fast_stats(u64* fast, u64* early_fast, u64* so);
/* until the workers have made every queued pipeline and wait for more: none is inside the driver then. A process that
   returns from main sooner can run the driver's exit handlers under a worker's vkCreateGraphicsPipelines (any thread,
   without vk_lock) */
void vk_pipeline_quiesce(void);
/* a test's: on, the workers take no job, so a draw's new pipeline stays pending (async_pipelines); off lets them go */
void vk_pipeline_hold(int on);
/* a test's: on, async_pipelines may skip a draw into any target, as one the game regenerates every frame */
void vk_async_every(int on);
/* what is made before the game draws, so far (the renderer's prepare) */
struct RendererPrepare;
void vk_pipeline_prepare(struct RendererPrepare* p);

/* display.c: the display's clock (sc_clock). vk_display_id gives the next present's id (0 without a clock),
   vk_display_presented hands a present queued with it to the thread that learns when
   it is displayed (game: a frame of the game's, released by it at released_ns), on the GPU thread under vk_lock.
   syncpt (0 none) is incremented once it is displayed or let go: a frame with no id (not presented, or no clock) is
   handed over too, and its syncpoint goes up once the presents before it are done with. vk_display_fifo
   says whether the swapchain shows each present for a refresh at least (FIFO), which pacing on the display needs.
   vk_display_wait is renderer.h's display_wait */
u64 vk_display_id(void);
void vk_display_dropped(void); /* a game frame not shown: no swapchain image was free (GPU thread) */
/* with sc_hold, a game frame's display target for a frame period of period_ns (0 for none): the refresh it goes
   to, held there, in CLOCK_MONOTONIC ns (vk_rec_present's target), 0 to show it at once. GPU thread */
u64 vk_display_target(u64 period_ns);
void vk_display_presented(VkSwapchainKHR sc, u64 id, int game, u64 released_ns, u32 syncpt);
/* the present with that id (vk_display_presented before) was made, with that result: display.c waits for it only
   then (a present wait 2 for an id not presented yet is invalid). Any thread */
void vk_display_made(u64 id, VkResult r);
void vk_display_fifo(int fifo);
int vk_display_wait(u64 deadline_ns, u64* refresh_ns);
/* the game frames presented so far: the last one's number, which vk_display_wait_frame takes (any thread) */
u64 vk_display_frames(void);
/* until game frame number frame is displayed or let go: 1, 0 at deadline_ns, -1 at once where the display doesn't
   pace the game (no FIFO, frame_pacing off), as vk_display_wait */
int vk_display_wait_frame(u64 frame, u64 deadline_ns);

/* compute.c */
void vk_dispatch(const DispatchState* d);
void vk_compute_land(void); /* pending compute results into guest memory, now */
/* the compute results so far, submitted and put aside to land later: the batch to wait for (0: none pending) */
u64 vk_compute_put_aside(void);
/* until the compute batch is done (any thread, without vk_lock). The site as vk_wait_submit's */
void vk_compute_wait_at(u64 value, const char* file, int line);
#define vk_compute_wait(value) vk_compute_wait_at(value, __FILE__, __LINE__)
void vk_compute_progress(u64* submitted, u64* done); /* the last batch and the last done (any thread) */
/* the batch that holds the dispatches recorded so far: the one being recorded, else the last submitted (vk_lock held) */
u64 vk_compute_number(void);
void vk_compute_land_through(u64 value);             /* the batches up to it, done, land (vk_lock) */
void vk_compute_before_write(u64 gva, u64 size);     /* gpu.c's g_gpu_before_write */
void vk_compute_mem_need(u64 a, u64 n);              /* a read of [a, a + n): land results there first */
void vk_compute_mem_need_map(u64 a, u64 n);          /* the GMMU changes [a, a + n): land results there first */
int vk_compute_pending(u64 a, u64 n);                /* a pending result covers a guest page of [a, a + n) */
/* compute results recorded so far (pending_pages adds): a check without a hit holds while this is unchanged */
u64 vk_compute_adds(void);
#define vk_compute_adds_fast() atomic_load_explicit(&g_vk_cs_pages.adds, memory_order_acquire)
extern u64 g_vk_pages_writes;
#define vk_pages_written_fast() g_vk_pages_writes
/* a pending compute result covering [gva, gva + len): the arena buffer and offset to read it from on the GPU */
int vk_compute_gpu_src(u64 gva, u64 len, VkBuffer* buf, u64* off);
/* The windows of a pointer table (SH_GBUF_TABLE), base[w] and len[w] for each of windows, from the n words at v (which
   it sorts; those that can't be the GPU's addresses are no pointers): each run of memory mapped from the lowest
   pointer not in an earlier run (at most 16 MiB, as vk_gbuf_desc binds a bare address, or reach bytes past each
   pointer in it where reach isn't 0) holds those below its end. With more runs than windows, the two runs closest
   together are bound as one, the memory between them too (with whole, only where that is all mapped), until they
   fit. A window the table has no run for has base 0, with the 16 bytes an unbound buffer gets. Returns 0, or the runs
   found where the windows can't hold them */
u32 vk_pointer_windows(u64* v, u32 n, u32 windows, u32 reach, int whole, u64* base, u32* len);
extern VkSemaphore g_vk_csem;  /* timeline semaphore the compute queue signals */
/* compute.c: the compute timeline's value of its last batch submitted, 0 none. vk_compute_after_gfx: the next batch
   waits for that graphics timeline value (a defrag's copies back of what a dispatch may read in place) */
u64 vk_compute_submitted(void);
void vk_compute_after_gfx(u64 value);
extern u64 g_vk_cs_wait_value; /* the value graphics work waits for before reading compute results */
/* cmd.c: the submissions that waited for compute results and for ASTC uploads (the "submitted, not started" idle) */
extern u64 g_vk_cs_waits, g_vk_astc_waits;
/* record.c: where a submission's time goes on the recording thread (reset by gpuprof.c's report) */
extern u64 g_submit_end_ns, g_submit_queue_ns, g_submit_uploads, g_submit_count;
/* record.c: the submission's dwell in the ring before the recorder runs it, and the ring backlog (vk_rec_behind) when
   the GPU thread made it: where the "submitted, not started" idle goes (reset by gpuprof.c's report) */
extern u64 g_submit_dwell_ns, g_submit_backlog, g_submit_backlog_max;
/* record.c: log and reset the command kinds the recording thread drained (the "submitted, not started" idle). count:
   the recording thread counts them until the next report (the GPU profile is on) */
void vk_rec_command_report(double presents, int count);
extern u64 g_barrier_merged; /* barriers that shared a vkCmdPipelineBarrier2 with an earlier one */
extern _Atomic u64 g_desc_merged; /* descriptor writes that shared a vkUpdateDescriptorSets with an earlier one */
extern u64 g_vk_dispatches, g_vk_cs_batches;
extern _Atomic u64 g_vk_cs_wait_ns; /* statistics */
extern u64 g_vk_cs_cpu_reads; /* dispatches kept on the compute queue because the CPU reads what they write */
/* the submission a unified memory dispatch was left in for the stream's end to submit (vk_release_submit), and how many
   were left so (statistics) */
extern u64 g_vk_cs_open, g_vk_cs_left;

/* the dispatches skipped so far; why (size bytes) gets their reasons with each one's count, " (12 not translated, 3
   a texture not bound)", or "" when none was */
u64 vk_cs_skipped(char* why, size_t size);
/* the dispatches whose bindings took more of the compute arena than its space check counted (0 where it counts each
   binding as the arena takes it), the first four said by a log line */
u64 vk_cs_arena_short(void);

/* render.c */
/* ends the dynamic rendering pass, if one is open. The caller's file and line count the passes it ended, which the
   stats every 600 presents name (vk_pass_ends_log): what splits a frame into many passes */
void vk_render_end_at(const char* file, int line);
#define vk_render_end() vk_render_end_at(__FILE__, __LINE__)
int vk_render_begun(void); /* a rendering pass is open with commands or clears in it: vk_render_end ends one */
/* the guest's fragment barrier (NVN's ORDER_FRAGMENTS or INVALIDATE_TEXTURE, the 3D engine's): the open pass's later
   draws in a feedback loop see what its earlier draws wrote (feedback_order) */
void vk_render_fragment_barrier(void);
void vk_pass_ends_log(void);
/* the on-screen controls and the game's menu over a swapchain image in TRANSFER_DST_OPTIMAL, which it stays in;
   safe is the picture's part clear of the system's bars (gpu/vk/ui.c) */
void vk_ui_draw(VkCommandBuffer cb, VkImage sc, const int safe[4]);
/* The window's one pass over sc, which the acquire waits for at the colour output: cleared to black, src's crop drawn
   at to (transform's flips, then its quarter turn), and the on-screen layer over it; sc ends ready to present. src is
   sampled through its bytes' view into a UNORM swapchain, so nothing converts sRGB; NULL for black alone */
void vk_ui_present(VkCommandBuffer cb, VkImage sc, Surf* src, VkRect2D crop, VkRect2D to, u32 transform,
                   const int safe[4]);
void vk_ui_swapchain_gone(void); /* its images' views go before the swapchain does */
/* Whether the on-screen layer is another than the one the last pass drew: its parts are made as a frame makes them
   (what they write is kept for the next pass, which sends it), and 1 when a quad was written, their number or what the
   shaders take beside them changed, the atlas or the picture is a newer one, or no pass drew it on this swapchain yet;
   1 from then until a pass draws it. For the refresh of a game that shows nothing new (renderer.c), which draws the
   window again only for a layer that changed. Under the Vulkan lock */
int vk_ui_changed(void);
void vk_render_clear(const DsState* ds, const DrawClear* c, const DrawOwner* o);
/* viewport index of a draw's state with the resolution scale, and the draw's facing */
VkViewport vk_viewport_from(const DsDynamic* d, const DsViewports* v, u32 index);
/* the viewport coordinate swizzle the last stage before rasterization applies, as its key's SNX_SH_SWIZZLE and
   fields: 0 where the viewport applies it (render.c). And the swizzle (DS_SWIZZLE_) viewport index draws with */
u32 vk_viewport_swizzle_key(const DsViewports* v);
u32 vk_viewport_swizzle_drawn(const DsViewports* v, u32 index);
VkFrontFace vk_render_front_face(const DsDynamic* d);
void vk_render_draw_texture(const DsState* ds, const DrawTexture* t);
void vk_render_discard(const DsState* ds, u32 targets);
void vk_render_draw(const DsState* ds, const DrawCall* dc, DrawOwner* o);
/* in a draw's setup that starts again when the submission number changes (render.c) */
int vk_render_setup_restarts(void);
int vk_render_xfb_control(u32 owner, u64 control, u32 what, u32 stride, DrawOwner* o);
int vk_xfb_control_buffer(VkBuffer counters, u64 counter_offset, u64 control, u32 what, u32 stride);
int vk_xfb_indirect(u64 control, VkBuffer* arguments, u64* offset);
/* An indirect draw of quads, its records from record_at of record on, stride bytes apart (16 bytes each of a draw
   of vertices, 20 of one of indices), made the indexed records of their triangles, 20 bytes apart from *arguments_at
   of *arguments on, on the GPU. size 0: quads of vertices, drawn with the renderer's quad indices of vertex numbers,
   which hold limit quads. Else quads of indices of size bytes, limit of them from indices_at of indices on: their
   triangles' 32-bit indices are made from *made_at of *arguments on, for a record that starts at any index, and that
   is where the draw binds its index buffer. last: the quad's last vertex provokes. A record past limit draws the
   quads limit allows. 0 when they can't be made */
int vk_indirect_quads(VkBuffer record, u64 record_at, u32 stride, u32 records, u32 size, VkBuffer indices,
                      u64 indices_at, u32 limit, int last, VkBuffer* arguments, u64* arguments_at, u64* made_at);
/* a texture binding, for draws and compute: the view type a declaration takes, the view of t with the header's
   swizzle (VK_NULL_HANDLE when t is NULL or not of the number type num: 0 float, 1 unsigned, 2 signed integer), and
   the header's sampler with the declaration's comparison (integer textures unfiltered). The sampler's t and want,
   the texture whose own view is bound (NULL for none) and its view type, say whether anisotropy= may raise it, and
   with tic (unread when t is NULL) whether its view's format and swizzle take the TSC's min/max reduction;
   in_program, that the program takes the reduction itself, which the sampler then leaves to it.
   vk_tex_minmax_in_program: whether a fragment program takes it (1 the least, 2 the greatest, 0 not), and
   vk_tex_minmax_in_program_tic a compute program, by the header */
VkImageViewType vk_tex_view_type(const ShTex* st);
VkImageView vk_tex_bind_view(Surf* t, VkImageViewType want, const u32* tic, const u32* tsc, int num);
VkSampler vk_tex_bind_sampler(const u32* tsc, const u32* tic, const ShTex* st, int num, const Surf* t,
                              VkImageViewType want, int in_program);
int vk_tex_minmax_in_program(const u32* tsc, const u32* tic, const Surf* t, VkImageViewType want, int num);
int vk_tex_minmax_in_program_tic(const u32* tsc, const u32* tic, VkImageViewType want, int num);
/* Draws and compute key, read and bind their programs' resources alike, here, so that the two don't drift apart.
   vk_tex_num: the number type num a texture is declared with (ShaderInfo.tex_int_mask and tex_sint_mask, 0 float,
   1 unsigned, 2 signed) for its header tic, matching what vk_tex_bind_view binds. t is the surface the header resolves
   to, which can be a depth target of another type than the header's; NULL takes the type a surface made from the
   header has (tex_from_tic copies a target of another color format into the header's).
   Storage image stores are translated unsigned when bindless and float when bound (spirv_translate.c's image kinds).
   vk_image_keyable: whether slot i of an unkeyed program is one whose declaration follows its image, a 2D, 2D array or 3D
   store. Atomics need an unsigned image whatever the header says, and buffer images (bound by compute only) take a
   view in the format the unkeyed kind needs instead (cs_buffer_image). vk_image_key: whether such a slot's header
   names an image of the other class, so that the program is translated again with bit 8 + i of rt_int_mask set.
   Signed image stores also set bit 8 + i of rt_sint_mask. The header has the class of the surface
   vk_storage_image_view checks (tex_from_tic keeps it).
   vk_storage_image_view: the view storage image slot i of the keyed program si binds t through, or VK_NULL_HANDLE when
   it can't: the first selected level of a mip chain (a 2D view, every layer for a 2D array slot, or a 3D volume)
   that lands back in guest memory as it is: R32_UINT for atomics, an unsigned integer format for unsigned stores,
   a signed integer format for signed stores and a float format for float stores. Stores declare no shader format
   and require the device and view format to support that. *bytes covers the selected level of every layer,
   including the intervening mip data that writeback preserves.
   A draw also refuses its own attachments, which a dispatch, outside any rendering pass, can write.
   vk_gbuf_desc: a storage buffer's address (*addr) and size from its descriptor's words {address low, address high,
   size} at off (SH_GBUF_*), where shader_gbuf_tag (shader/forms.c) found it for stage (ST_VS, ST_FS or ST_CS).
   No size takes 16 bytes, and sizes are capped at 16 MiB and rounded up to words. A bare address in a program's own
   constant buffer (shader_gbuf_tag_any, v[2] unread) takes what is mapped from it on, to the cap. */
int vk_tex_num(const u32* tic, const Surf* t);
/* the header's dimension as ShaderInfo.tex_query_hint takes it (1 + ShTex type, + 4 for an array) */
u8 vk_tic_query_hint(const u32* tic);
/* whether a texture header takes unnormalized coordinates (word 5 bit 31 clear: NVN's rectangle textures): 1 for a 2D
   one, which the translator normalizes (ShaderInfo.tex_rect_mask), 2 for another type, which it can't (texture type
   in word 4 bits 23-26; buffers' word 5 holds no such bit), 0 for none */
int vk_tic_unnormalized(const u32* tic);
/* whether slot i of program s samples the header tic as normalized where the header takes texels: a header that takes
   unnormalized coordinates whose slot the program's key doesn't divide (ShaderInfo.tex_rect_mask), in a program that
   gets no coordinates divided already (VkSh.texture_draw) and fetches no texel by its index (ShTex flags bits 0-1) */
int vk_tex_unnormalized_unheld(const VkSh* s, int i, const u32* tic);
int vk_image_keyable(const ShaderInfo* si, int i);
int vk_image_key(const ShaderInfo* si, int i, const u32* tic);
VkImageView vk_storage_image_view(Surf* t, const ShaderInfo* si, int i, u64* bytes);
/* the view type of storage image slot i of si: 3D for a volume, 2D array for an array (1D too), else 2D */
VkImageViewType vk_storage_image_type(const ShaderInfo* si, int i);
u32 vk_gbuf_desc(int stage, u32 off, const u32* v, u64* addr);
/* The handles of si's texture slots that the program loads from memory (SNX_TEX_MEMORY), into out[i] for slot i (0 for
   the others): ShaderInfo.memh run by sm86_eval with io (sm86.h). Returns how many. vk_memh_mem is io's guest memory
   reader, a pending write landed first */
struct Sm86EvalIo;
u32 vk_memory_handles(const ShaderInfo* si, const struct Sm86EvalIo* io, u32* out);
int vk_memh_mem(void* user, u64 address, u32* words, u32 count);
/* the access a storage image is moved to GENERAL with: image atomics read it as well as write it, and only the
   accesses a barrier names see the writes before it */
#define VK_STORAGE_IMAGE_ACCESS (VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT)
extern u64 g_vk_skipped; /* draws skipped (unsupported topology, failed shader) */
/* the draws recorded, by every thread that sets up draws (render.c: each one counts its own) */
u64 vk_drawn(void);
void vk_drawn_one(void); /* a draw recorded, counted on this thread's own count */
u64 vk_work_id(void); /* the draw or dispatch being set up on this thread: a number no other work has (render.c) */
/* vertex streams restrided on the GPU for a draw so far (render.c's restride): a stride that isn't a multiple of its
   attributes' components, without VK_EXT_legacy_vertex_attributes */
u64 vk_render_restrided(void);
/* draws whose depth the console clips and clamps, and of them those that write depth or take a depth bias (render.c) */
extern u64 g_vk_depth_apart_draws, g_vk_depth_apart_moved;
extern u64 g_vk_mesh_draws, g_vk_mesh_drawn; /* of them, an Ounce's mesh draws, and those recorded */
extern u64 g_vk_mesh_task_compute; /* of those, the ones whose task program was a compute dispatch */
/* The ordered capture fallback (render.c capture_draw) records a clear, a draw and a resolve for every primitive: past
   this many primitives a draw is skipped instead. Statistics: draws captured, their primitives, the draws skipped */
#define VK_CAPTURE_PRIMITIVES_MAX 256u
extern u64 g_vk_capture_draws, g_vk_capture_primitives, g_vk_capture_capped;
/* draws that kept an earlier draw's shaders and pipeline key, and those of them draw_state_check made again to
   compare */
extern u64 g_vk_draw_kept, g_vk_draw_checked;
/* kept draws async_pipelines dropped on the GPU thread, before their setup, while their pipelines were made */
extern u64 g_vk_async_early;
/* What the lookups of the draws found, counted since the start (gpu/vk/render.c). A constant buffer slot: its inline
   block kept or staged again, a kept range (before or after the check for pending results), its bytes copied from the
   CPU, a range from the buffer cache, or a range under a pending result (not kept); and of the kept ones, those kept
   past the submission they were made in. A texture slot: its handle kept, resolved again, or past the limits of its
   pools; its view and its sampler kept; and the lookups that went through the memo, kept or not */
enum { VK_CB_INLINE_KEPT, VK_CB_INLINE_STAGED, VK_CB_KEPT, VK_CB_KEPT_CHECKED, VK_CB_COPIED, VK_CB_CACHE, VK_CB_PENDING,
       VK_CB_PAST_SUBMIT, VK_CB_IN_PLACE, VK_CB_N };
enum { VK_TEX_KEPT, VK_TEX_RESOLVED, VK_TEX_PAST, VK_TEX_VIEW_KEPT, VK_TEX_SAMPLER_KEPT, VK_TEX_MEMO, VK_TEX_N };
/* A draw's fragment key (render.c's fs_key): the draw before's, or made again for the first of these that held it
   back, in the order fs_key asks them; then the keys made again that weren't kept for the next draw, and why */
enum {
    VK_FS_KEPT,
    VK_FS_NONE,    /* the draw before kept none */
    VK_FS_PROGRAM, /* another draw state or program, its slots, the outputs before it or the targets' integer outputs */
    VK_FS_POOLS,   /* the pools, their limits, the sampler mode or the texture bank */
    VK_FS_GPU,     /* a GPU-side write */
    VK_FS_RESULTS, /* a result added, or a write in place */
    VK_FS_IMAGES,  /* a storage image added */
    VK_FS_TAKE,    /* a target taken */
    VK_FS_SURFACES,        /* the surface table */
    VK_FS_EPOCH,           /* a write tracking epoch */
    VK_FS_PRESENT,         /* a present */
    VK_FS_HANDLES,         /* other handle words */
    VK_FS_QUIET,           /* a slot's target undefined, its texture not quiet now, or the target it is over drawn to */
    VK_FS_UNKEPT_IMAGES,   /* not kept: the program has images, which image_variant reads each draw */
    VK_FS_UNKEPT_TEXTURES, /* not kept: a slot's texture isn't one the texture memo keeps */
    VK_FS_N
};
/* The measure of bindless textures (docs/dev/draw-cost.md, item 7). A stage's texture slots by where the program
   takes the handle (render.c stage_set_): one constant buffer word, two words ORed (bl2), an indexed table, guest
   memory (an Ounce's), or one word for a raw load or a multisample fetch (other). Then the slots that a pool map
   would leave to each draw's own path: a target the draw renders to, sampled in a feedback loop, through a copy, or as
   its read-only depth; and the fragment key's color depth compares, min or max reductions in the program and query
   hints (fs_key). Then the TIC indices that the draws named, each counted once a present */
enum {
    VK_SLOT_PLAIN,
    VK_SLOT_BL2,
    VK_SLOT_INDEXED,
    VK_SLOT_MEMORY,
    VK_SLOT_OTHER,
    VK_SLOT_FEEDBACK,
    VK_SLOT_TARGET_COPY,
    VK_SLOT_DEPTH_RO,
    VK_SLOT_DC_COLOR,
    VK_SLOT_MINMAX,
    VK_SLOT_QUERY,
    VK_SLOT_TICS,
    VK_SLOT_N
};
/* The headers that the texture memo checked again after a write tracking epoch (render.c tex_memo_unwritten): those
   on a page that the CPU wrote, and of those, the ones whose bytes changed, by pool */
enum { VK_POOL_TIC_WRITTEN, VK_POOL_TSC_WRITTEN, VK_POOL_TIC_CHANGED, VK_POOL_TSC_CHANGED, VK_POOL_N };
/* The texture memo's checks after a write tracking epoch (tex_memo_unwritten) and after a result added anywhere
   (tex_memo_unpended): kept by the generations of the addresses the memo read (addr_gens.h), with no other check, or
   checked as before (the generations moved, were not taken yet, or tell nothing). A kept texture's lookup with
   tex_events: kept by its events with no check, checked (a new present or epoch, or an event moved), or with
   draw_state_check=1 kept and checked as well, and of those the ones the check changed */
enum {
    VK_GENS_HEADERS_KEPT,
    VK_GENS_HEADERS_CHECKED,
    VK_GENS_RESULTS_KEPT,
    VK_GENS_RESULTS_CHECKED,
    VK_GENS_EVENTS_KEPT,
    VK_GENS_EVENTS_CHECKED,
    VK_GENS_EVENTS_CROSSED,
    VK_GENS_EVENTS_WRONG,
    VK_GENS_N
};
/* An indexed draw's highest index (render.c's draw_last_vertex): kept from an earlier draw of the range, found by
   scanning its indices again, or not known */
enum { VK_TOP_KEPT, VK_TOP_SCANNED, VK_TOP_UNKNOWN, VK_TOP_N };
/* A windowed constant buffer bank's binding (render.c's cb_window_place): in a window, or bound alone; and the searches
   of the rings' chunks for the buffer a window would be in */
enum { VK_CBW_PLACED, VK_CBW_ALONE, VK_CBW_SEARCHED, VK_CBW_N };
/* draw_timing: why a stage set's textures part was made in full (render.c's stage_set_): the first input of its key
   that is not the stage's last key's (VK_PART_INS of them, tex_part_inputs), or the program, stage or targets, a
   handle, no part before it, a part before it that was none to keep, or the same key with a texture that takes a check
   of its own */
enum {
    VK_PART_INS = 17,
    VK_PART_FIXED = VK_PART_INS,
    VK_PART_HANDLE,
    VK_PART_FIRST,
    VK_PART_UNKEPT,
    VK_PART_CHECK,
    VK_PART_N
};
enum { VK_PART_SLOT_N = 8 }; /* and what of a slot made a part none to keep */
typedef struct {
    u64 lookups; /* draws that looked for a kept state */
    u64 last;    /* of them, those that took the last draw's */
    u64 table;   /* those that took an earlier draw's from the table */
    u64 late;    /* those that found one, but a later check of the draw made it again */
    u64 made;    /* states kept in the table */
    u64 evicted; /* of those, the ones that put another out */
    u64 hashed;  /* draw state groups hashed for a key */
    u64 differs; /* the differences draw_state_check=1 found */
    u64 epochs;  /* write tracking epochs with draws */
    u64 sets_last; /* descriptor sets a stage took again from its last one, with no hash or lookup */
    u64 cont[2];   /* draws that found a continuation kept (render.c's cont_draw): those that took the short setup, and
                      those that a check of it gave to the full setup */
    u64 cb[VK_CB_N], tex[VK_TEX_N], fs[VK_FS_N];
    u64 slot[VK_SLOT_N], pool[VK_POOL_N], gens[VK_GENS_N];
    u64 top[VK_TOP_N], top_indices; /* the index ranges' lookups, and the indices of those scanned again */
    u64 cb_window[VK_CBW_N];
    u64 part_made[VK_PART_N], part_slot[VK_PART_SLOT_N]; /* draw_timing: textures parts made in full, and why */
    u64 inl[4][2]; /* the inline blocks' lookups (render.c's cb_get, root_get), each kept or staged again: bank 0 copies
                      that reach its base vertex and base instance words (SH_CB0_BASE_VERTEX), bank 0 copies that end
                      before them, bank 2, the root tables */
} VkDrawCounts;
void vk_draw_counts(VkDrawCounts* c);
void vk_render_stats_log(void); /* the counts of the last 600 presents in the log (each 600 presents) */
void vk_render_draws_forget(void); /* no draw keeps an earlier draw's state (a save state's load) */
const VkSh* vk_render_last_fs(void); /* tests: the fragment translation the last draw drew with, NULL for none */
/* draws, clears and the like that kept the last one's render targets, found again through the surface table before */
extern u64 g_vk_targets_kept;
/* draws that sampled a color target they render to in place, the barriers ordering them within a pass, the passes
   begun again for them (a target's layout, or ordering without those barriers), and draws that sampled a target
   through a copy instead (gpu/vk/render.c); the times a target's pixels were copied into a copy of it, for those draws
   and for textures that read a target as another size or format (gpu/vk/texture.c) */
extern u64 g_vk_fb_draws, g_vk_fb_barriers, g_vk_fb_restarts, g_vk_rt_copies, g_vk_rt_copy_writes;
#define VK_RT_COPY_PAIRS 8
typedef struct {
    u64 written[VK_RT_COPY_N]; /* copies whose pixels were copied (a copy reused as it is counts nothing) */
    u64 ended[VK_RT_COPY_N];   /* of those, the ones whose barriers ended a rendering pass with work in it */
    u64 bytes[VK_RT_COPY_N];   /* their texels' bytes, every sample and layer */
    /* copies made after another with no draw or dispatch recorded between them (one draw's textures), and of those the
       ones that ended a pass: one pass ended for several copies is already the case where this is 0 */
    u64 again, again_ended;
    u64 presents;         /* presents counted in (vk_tex_frame) */
    u64 most, most_ended; /* the most copies, and passes they ended, of one present */
    /* the formats the copies that read another one went between (from the target's, to the copy's), the first
       VK_RT_COPY_PAIRS seen with their counts, and the copies of the pairs past them */
    struct {
        u32 from, to; /* VkFormat */
        u64 n;
    } pair[VK_RT_COPY_PAIRS];
    u64 pairs_past;
} VkRtCopyCounts;
/* a copy for why (VK_RT_COPY_*) written: ended, its barriers ended a pass with work in it (vk_render_begun before them
   and not after); bytes its texels'; from and to the formats it went between */
void vk_rt_copy_count(int why, int ended, u64 bytes, VkFormat from, VkFormat to);
void vk_rt_copy_counts(VkRtCopyCounts* out); /* since the last stats line */
const char* vk_rt_copy_why(int why);         /* a VK_RT_COPY_ reason's name for the log */
void vk_rt_copy_log(void);                   /* a stats line of them, a present, then counted again from 0 */
/* statistics: the guest's full barriers not recorded, as no command came after the one before them in the submission
   (renderer.c vkr_method_barrier) */
extern u64 g_vk_barriers_merged;
/* statistics: the guest's fragment barriers and texture data cache invalidations that stayed in the pass, as nothing
   before them needed a barrier from all work (renderer.c vkr_method_barrier) */
extern u64 g_vk_barriers_in_pass;
/* g_vk.feedback_mode, from the device's features and the extension bans' prefer lines (device.c): in place
   (attachment feedback loops), the two draws of render.c predraw_run, or in place with the pre-draw capture in a
   fragment interlock (vk/predraw.c) */
#define VK_FEEDBACK_IN_PLACE  0
#define VK_FEEDBACK_PREDRAW   1
#define VK_FEEDBACK_INTERLOCK 2
/* the key of the prefer lines that name the drivers taking the capture (extension_bans.txt) */
#define VK_FEEDBACK_CAPTURE   "VK_EXT_fragment_shader_interlock.fragmentShaderPixelInterlock"
/* The mode a device takes: the capture where a prefer line holds for its driver (prefer) and it has the fragment
   interlock with attachment feedback loops and fragment stores, the two draws on the others with dynamic rendering
   local read */
static inline int vk_feedback_choice(int prefer, int feedback, int interlock, int stores, int local_read) {
    const int capture = prefer && feedback && interlock && stores;
    return capture ? VK_FEEDBACK_INTERLOCK : local_read ? VK_FEEDBACK_PREDRAW : VK_FEEDBACK_IN_PLACE;
}
extern u64 g_vk_predraws;        /* feedback draws drawn two times (render.c predraw_run) */
extern u64 g_vk_predraw_refused; /* and those that stayed in place, which the log says why of */
void vk_predraw_report(void);   /* logs the counts of each reason (render.c) */
/* rendering passes begun; clears recorded as vkCmdClearAttachments; attachments a pass began by clearing (its load
   op) and by loading as DONT_CARE */
extern u64 g_vk_passes, g_vk_clear_cmds, g_vk_clear_loads, g_vk_dontcare_loads;

/* gpuprof.c, vk_gpu_profile=1 or log=3: GPU time per rendering pass, summed per target and logged every 10 s, with
   the slowest passes and what they held */
/* the Tracy GPU track's contexts, one per queue: the graphics queue's render passes, the compute queue's batches */
#define VK_GPU_CTX_GRAPHICS 1
#define VK_GPU_CTX_COMPUTE  2
void vk_gpuprof_pass_begin(VkCommandBuffer cb, const Surf* rt, const Surf* zt);
void vk_gpuprof_pass_end(VkCommandBuffer cb);
/* why cmd.c submitted the frame's commands: a present, a vk_finish, the 1 ms of recording a submission holds at most
   (vk_frame_check), a readback of GPU-owned memory, the end of a frame's slot, a long piece of work cut into
   submissions (vk_submit_split), a background encode's piece (vk_submit_background), the GPU about to run out
   of work while work waits to be submitted (vk_frame_check), or anything else */
enum {
    VK_SUB_OTHER,
    VK_SUB_PRESENT,
    VK_SUB_FINISH,
    VK_SUB_PERIODIC,
    VK_SUB_READBACK,
    VK_SUB_FRAME,
    VK_SUB_SPLIT,
    VK_SUB_BACKGROUND,
    VK_SUB_IDLE,
    VK_SUB_N
};
/* the one name of each reason for a submission: cmd.c's zone and gpuprof.c's log use it, so a reason reads the same in
   both */
extern const char* const g_vk_sub_name[VK_SUB_N];
/* what the GPU thread waits for the graphics timeline for: a vk_finish, a frame slot's previous use, or one submission
   (a release's gate, a result's landing: vk_wait_submit) */
enum { VK_WAIT_FINISH, VK_WAIT_RECYCLE, VK_WAIT_SUBMIT, VK_WAIT_N };
extern u64 g_vk_wait_ns[VK_WAIT_N], g_vk_waits[VK_WAIT_N]; /* cmd.c: the GPU thread's waits, by kind */
/* the one name of each kind of the CPU's wait for the graphics timeline: cmd.c's zone, gpuprof.c's log and plots all
   use it, so a kind reads the same in every report */
extern const char* const g_vk_wait_name[VK_WAIT_N];
/* Each dispatch recorded into the frame's command buffer, timed (record.c's rec_CmdDispatch): begin before it, 1 when
   it is timed, end after it. tag names the next one: a compute program's key, or the VK_PROF_* of one of the
   renderer's own pipelines */
int vk_gpuprof_dispatch_begin(VkCommandBuffer cb);
void vk_gpuprof_dispatch_end(VkCommandBuffer cb);
void vk_gpuprof_tag(u64 key);
/* the same, with where the next dispatch was asked for (its caller's return address): one of the renderer's own
   pipelines that many places use (a block linear move) is summed by each of them */
void vk_gpuprof_tag_at(u64 key, const void* site);
/* any operation the same way: kind VK_OP_*, key what it is (a copy's, fill's, blit's, clear's or resolve's: where it
   was recorded, from vk_gpuprof_base) */
enum {
    VK_OP_DISPATCH,
    VK_OP_COPY,
    VK_OP_TO_IMAGE,
    VK_OP_TO_BUFFER,
    VK_OP_IMAGE,
    VK_OP_DRAW,
    VK_OP_FILL,
    VK_OP_BLIT,
    VK_OP_CLEAR,
    VK_OP_RESOLVE,
    VK_OP_N
};
typedef struct {
    u32 qi;
    u32 kind; /* VK_OP_* */
    u64 key, bytes;
    i64 site; /* a tagged dispatch's vk_gpuprof_tag_at site, from vk_gpuprof_base; 0 none */
    u16 q0, q1;
    u64 ep;
} GpOp;
/* a batch lands after the frame slot that would hold it may be reused: it has a pool of its own */
typedef struct {
    GpOp* op;
    u32 cap, nop;
    VkQueryPool pool;
    u32 queries, used;
    int reset;
    u16 span0, span1;
    u64 span_ep;
} GpOps;
#define VK_GP_OPS 256
#define VK_GP_QUERIES (2 + 2 * VK_GP_OPS)
void vk_gpuprof_compute_begin(GpOps* o, VkCommandBuffer cb);
void vk_gpuprof_compute_submit(GpOps* o, VkCommandBuffer cb);
void vk_gpuprof_compute_land(GpOps* o);
int vk_gpuprof_op_begin(VkCommandBuffer cb, u32 kind, u64 key, u64 bytes);
void vk_gpuprof_op_end(VkCommandBuffer cb);
const void* vk_gpuprof_base(void);
int vk_gpuprof_profiled(VkCommandBuffer cb); /* cb is one of the command buffers the profile times */
/* the renderer's own compute pipelines, a tag each, which gpuprof.c names: small numbers, which no program's key is in
   practice. A dispatch recorded with no tag counts as VK_PROF_NONE */
enum {
    VK_PROF_NONE,
    VK_PROF_ASTC,            /* the ASTC decode (astc.comp) */
    VK_PROF_BC7,             /* ASTC blocks made BC7 blocks (astc_bc7.comp) */
    VK_PROF_BC7_BACKGROUND,  /* a very large level's decode and fast build in the background (astc.c) */
    VK_PROF_MIRROR_FOLD,     /* a dispatch's write log into the GPU mirror's mask (mirror_fold.comp) */
    VK_PROF_MIRROR_HARVEST,  /* the mirror's pages written in a submit, out for landing (mirror_harvest.comp) */
    VK_PROF_WLOG_MERGE,      /* a logged result written back on the GPU (wlog_merge.comp) */
    VK_PROF_RESULT_MERGE,    /* a pending result over the CPU's later writes, for a read (result_merge.comp) */
    VK_PROF_BL_MOVE,         /* a block linear move (blocklinear.c) */
    VK_PROF_DEPTH_PACK,      /* a depth target packed into guest layout (depth_pack.comp) */
    VK_PROF_TEXCONV,         /* a texture format converted (texconv.comp) */
    VK_PROF_VIC,             /* a VIC composition (vic.c) */
    VK_PROF_XFB_INDIRECT,    /* a transform feedback counter's draw arguments (xfb_indirect.comp) */
    VK_PROF_INDIRECT_QUADS,  /* an indirect draw of quads made one of triangles (indirect_quads.comp) */
    VK_PROF_QUERY_PREDICATE, /* the queries' predicates (query_predicate.comp) */
    VK_PROF_QUERY_COMPARE,   /* a query compare (query_compare.comp) */
    VK_PROF_QUERY_COUNT,     /* the queries' counts (query_count.comp) */
    VK_PROF_SHADING_RATE,    /* an Ounce's shading rate image made the device's (shading_rate.comp) */
    VK_PROF_ASTC_KIND,       /* what an ASTC texture's blocks hold, read (astc_kind.comp) */
    VK_PROF_N
};
void vk_gpuprof_cb_begin(VkCommandBuffer cb);
void vk_gpuprof_cb_end(VkCommandBuffer cb, int why, u64 value);
void vk_gpuprof_waited(u64 value, int kind);
void vk_gpuprof_frame_done(u32 slot);
/* The stats box's GPU line (common/utilities/stats.c): while stats is on, each command buffer of the frame gets a
   timestamp at its begin and its end, and no pass does unless the profile asks. vk_gpuprof_timed: whether the graphics
   queue can be timed. vk_gpuprof_busy_ns: the time it was busy with the frames timed, summed, read when each frame
   slot is reused (its work is done then: no wait). g_vk_timestamps: the timestamps written, none while stats and the
   profile are off. g_vk_timestamps_read: those read back at the slots' reuse, which a use not timed leaves out */
int vk_gpuprof_timed(void);
u64 vk_gpuprof_busy_ns(void);
/* vk_gpu_profile's submissions placed on the CPU's clock since the start, and the idle their unsubmitted commands left
   (gpuprof_gap.h's fill) */
void vk_gpuprof_fill_totals(u64* subs, u64* fill_ns);
extern u64 g_vk_timestamps, g_vk_timestamps_read;
/* the device's timestamps next to the client's clock (VK_EXT_calibrated_timestamps with a host time domain) */
int vk_gpuprof_calibrated(void);
/* stamp.c: the timestamps of NVN's timestamp reports from the host GPU's busy time. A command buffer's start (vk_cmd)
   and its end (submitted as the graphics timeline's value). A report's timestamp in the command buffer being recorded:
   0 for none, and the report keeps the GPU thread's time. Its value in GPU ticks: 1 with it, -1 while its submission
   isn't done, 0 when it has none. The submissions done through done fold their timestamps into values */
void vk_stamp_cb_begin(VkCommandBuffer cb);
void vk_stamp_cb_end(VkCommandBuffer cb, u64 value);
u64 vk_stamp_report(int top);
int vk_stamp_ticks(u64 n, u64* ticks);
/* submission number on the graphics timeline that holds timestamp n (submitting the open command buffer if n is in it),
   0 if already folded or unknown */
u64 vk_stamp_submit_of(u64 n);
void vk_stamp_fold(u64 done);
/* the runtime's own GPU work recorded between these, which the reports' times leave out (stamp.c); they nest */
void vk_stamp_runtime_begin(void);
void vk_stamp_runtime_end(void);
/* those stretches so far: the ones marked, the ones whose mark found every timestamp of the pool waiting for its
   submission (their GPU time stays in the reports' spans), and the GPU time left out, in ns. vk_stamp_log: a line of
   the three over the last presents presents, when any stretch was made */
void vk_stamp_runtime_stats(u64* marks, u64* lost, u64* ns);
void vk_stamp_log(u32 presents);
void vk_stamp_reset(void); /* clear timeline epoch on save-state load (vkr_reset) */
/* a fresh pair of the GPU's clock and the client's, for the track's calibration (0 without the extension) */
int vk_gpuprof_clock(i64* cpu, i64* gpu);
extern u64 g_rec_xfers, g_rec_barriers;         /* record.c: copies and blits, and barriers, put in the frame's ring */
extern u64 g_rec_barriers_synced;               /* record.c: barriers with a pNext chain, after the ring drained */
extern u64 g_rec_xfer_kind[3], g_rec_buf_bytes; /* buffer, buffer-image, image copies; buffer copies' bytes */

#endif
