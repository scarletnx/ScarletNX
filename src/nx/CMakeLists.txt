# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
# The runtime: one object library per component, linked into scarletnx. Each component sees src/nx/ as its include
# root (#include "hle/kernel/kernel.h"), and the flags and third-party headers every component shares (snx_nx_flags).
#
#   core      startup, options, the game module, crash reports      kernel    threads, sync, memory, IPC
#   hle       the services the game talks to                         video     NVDEC and VIC (host1x)
#   gpu       the GPU front end: GPFIFO, engines, the renderer interface
#   shader    Maxwell shaders to SPIR-V
#   vk        the renderer                                            platform  the OS layer and a window backend

add_library(snx_nx_flags INTERFACE)
target_link_libraries(snx_nx_flags INTERFACE scarletnx-common scarletnx-net scarletnx-ldn scarletnx-filesystem
                                           snx_settings snx_tracy snx_tracy_client) # cmake/tracy.cmake
# Every function and global used across files is declared once, in the header of the file that defines it, and
# everything else is static: a declaration that disagrees with the definition is then a compile error instead of a
# miscompile. Third-party sources keep their own warnings off.
target_compile_options(snx_nx_flags INTERFACE
                       $<$<COMPILE_LANGUAGE:C>:-Werror=missing-prototypes -Werror=missing-variable-declarations>)
target_compile_definitions(snx_nx_flags INTERFACE VK_NO_PROTOTYPES)
target_link_libraries(snx_nx_flags INTERFACE Vulkan::Headers)
target_include_directories(snx_nx_flags BEFORE INTERFACE "${volk_SOURCE_DIR}" "${renderdoc_app_SOURCE_DIR}")

function(snx_component name)
    add_library(snx_${name} OBJECT ${ARGN})
    target_link_libraries(snx_${name} PUBLIC snx_nx_flags)
endfunction()

snx_component(core runtime/main.c runtime/arm.c runtime/loader.c runtime/linker.c runtime/rtapi.c runtime/hints.c runtime/clock.c runtime/pause.c runtime/state.c runtime/state_fns.c runtime/crash.c runtime/options.c runtime/deprecated_env.c
              runtime/startup.c runtime/gdbstub.c runtime/present.c runtime/guest_jit.c runtime/guest_stats.c
              runtime/cheats.c runtime/nce/nce.c runtime/nce/nce_host.c runtime/nce/nce_net.c)
target_link_libraries(snx_core PRIVATE snx_driver snx_lz4 snx_zstd snx_build_info snx_state_file)
target_link_libraries(snx_core PUBLIC snx_settings_runtime) # the game's .ini's tables (cmake/settings.cmake)
if(APPLE)
    # main.c's weak snx_module_static, which no build defines yet: ld64 refuses an undefined symbol, weak or not,
    # unless told it is resolved at run time
    target_link_options(snx_core INTERFACE "LINKER:-U,_snx_module_static")
endif()
snx_component(kernel hle/hle.c hle/kernel/kernel.c hle/kernel/thread.c hle/kernel/sync.c hle/svc/svc.c hle/svc/svc_mem.c hle/kernel/debug.c
              memory/mem.c memory/own.c hle/kernel/ipc.c hle/result.c)
# the SVC dispatch, generated from hle/svc/hos.svc
include("${PROJECT_SOURCE_DIR}/cmake/svcgen.cmake")
snx_svcgen(snx_kernel)
snx_component(hle hle/services/services.c hle/services/audren.c hle/services/audren_dsp.c hle/services/sm.c hle/services/am.c hle/services/gsv.c hle/services/native_video.c hle/services/native_video_core.c hle/services/native_video_decoder.c hle/services/set.c  hle/services/acc.c hle/services/users.c hle/services/audio.c
              hle/services/misc.c hle/services/ldr.c hle/services/network/bsd.c hle/services/network/dns.c
              hle/services/network/nifm.c hle/services/network/ssl.c hle/services/network/ldn.c hle/services/network/room.c hle/filesystem/fs.c hle/services/hid.c hle/services/hid_motion.c hle/services/hid_touch.c hle/services/vi.c hle/services/nvdrv.c
              nn/hook.c nn/module.c nn/module_lib.c nn/family.c nn/jump.c nn/ext_skyline.c nn/libc.c nn/alloc.c nn/sync.c nn/os_sync.c nn/libc_std.c nn/libc_wide.c nn/libc_fmt.c nn/libcxx_string.c nn/gs.c nn/diag.c nn/guest_call.c nn/audio_stream.c nn/verify.c nn/version.c
              nn/ro.c nn/fs.c nn/time.c nn/pl.c nn/pl_font.c nn/pctl.c nn/nsd.c nn/ngc.c nn/prepo.c
              nn/audio.c nn/audio_renderer.c nn/codec.c nn/tvmr_jpeg.c)
# the shared fonts' stand-ins (cmake/shared_fonts.cmake), which nn/pl.c hands out
target_sources(snx_hle PRIVATE "${PROJECT_BINARY_DIR}/generated/shared_fonts.c")
if(APPLE)
    # the media engine's AV1 decoder (hle/services/native_video_vt.c): VideoToolbox decodes and hands back CVPixelBuffers,
    # which is a macOS or iOS library, and no other build has the file
    target_sources(snx_hle PRIVATE hle/services/native_video_vt.c)
    target_link_libraries(snx_hle PUBLIC "-framework VideoToolbox" "-framework CoreMedia" "-framework CoreVideo")
endif()
# the hooks' adapters and table, generated from nn/hooks.hook and the game patches' address hooks
# (patches/*.hook), whose handlers are the .c files beside them. patches/modules.c lists the hook modules
# (nn/module.h)
include("${PROJECT_SOURCE_DIR}/cmake/hookgen.cmake")
snx_hookgen(snx_hle A32_MARKED)
# the native hooks of mods' trampolines (nn/ext_skyline.hooks), a table of their own for ext_skyline.c
snx_hookgen(snx_hle SPEC "${CMAKE_CURRENT_SOURCE_DIR}/nn/ext_skyline.hooks" PREFIX skyline
            NAME nn/ext_skyline.hooks)
file(GLOB snx_patch_handlers CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/patches/*.c")
target_sources(snx_hle PRIVATE ${snx_patch_handlers})
# the IPC interfaces of the services (docs/platforms/nx/ipc.md): their dispatchers are generated, the handlers are in the services'
# files. A type is defined before the files that use it
include("${PROJECT_SOURCE_DIR}/cmake/swipc.cmake")
snx_swipc(snx_hle FNS ROOT "${CMAKE_CURRENT_SOURCE_DIR}" FILES
          hle/services/types.swipc hle/services/sm.swipc hle/services/set.swipc hle/services/acc.swipc
          hle/services/audio.swipc hle/services/ldr.swipc
          hle/services/misc.swipc hle/services/am.swipc hle/services/native_video.swipc hle/services/gsv.swipc hle/services/hid.swipc
          hle/services/vi.swipc hle/services/nvdrv.swipc hle/services/network/bsd.swipc
          hle/services/network/dns.swipc hle/services/network/nifm.swipc hle/services/network/ssl.swipc
          hle/services/network/ldn.swipc)
snx_component(video gpu/video/host1x.c gpu/video/nvdec.c gpu/video/vp9_rebuild.cpp gpu/video/vic.c)
target_link_libraries(snx_video PRIVATE FFmpeg::avcodec)
# hwopus (hle/services/audio.c) decodes Opus with FFmpeg too; acc's user picture is a splash drawing (cmake/splash.cmake)
include("${PROJECT_SOURCE_DIR}/cmake/splash.cmake")
target_link_libraries(snx_hle PRIVATE FFmpeg::avcodec OpenSSL::SSL snx_splash)
snx_component(gpu gpu/gpu.c gpu/gpu_queue.c gpu/guest_pools.c gpu/guest_textures.c gpu/maxwell/engines.c gpu/maxwell/mme.c gpu/maxwell/compute.c gpu/maxwell/fermi2d.c gpu/maxwell/dma.c gpu/maxwell/write_pages.c gpu/draw_state.c gpu/maxwell/draw_state.c gpu/maxwell/maxwell3d.c gpu/renderer.c
              gpu/nvn/nvn_loader.c gpu/nvn/nvn_object.c gpu/nvn/nvn_cmd.c gpu/nvn/nvn_queue.c gpu/nvn/nvn_dlss.c
              gpu/nvn/nvn_tex.c gpu/nvn/nvn_driver.c gpu/nvn/nvn_tic.c gpu/nvn/nvn_replay.c gpu/nvn/nvn_trace.c gpu/nvn/nvn_draw.c gpu/nvn/nvn_copy.c gpu/nvn/nvn_state.c
              gpu/nvn/nvn_save.c
              gpu/gl/gl_census.c
              gpu/gl/gl_loader.c gpu/gl/gl_egl.c gpu/gl/gl_calls.c gpu/gl/gl_program_calls.c gpu/gl/gl_host_program.c gpu/gl/gl_object_calls.c
              gpu/gl/gl_texture_calls.c gpu/gl/gl_framebuffer_calls.c
              gpu/gl/gl_sync_calls.c gpu/gl/gl_draw.c
              gpu/gl/gl_host_nx.c
              gpu/shipped_pass.c gpu/gvk/gvk.c gpu/gvk/gvk_api.c gpu/gvk/gvk_spirv.c)
# the NVN functions nvn implements: their adapters and table, generated from gpu/nvn/nvn.hook
target_link_libraries(snx_gpu PRIVATE snx_zstd) # an Ounce game's .zs shader files (gpu/shipped_pass.c)
snx_hookgen(snx_gpu SPEC "${CMAKE_CURRENT_SOURCE_DIR}/gpu/nvn/nvn.hook" PREFIX nvn NAME gpu/nvn/nvn.hook A32)
# the EGL and GL functions the GL layer implements (gpu/gl/gl.hook), over the shared layer's state machine (snx_gl)
snx_hookgen(snx_gpu SPEC "${CMAKE_CURRENT_SOURCE_DIR}/gpu/gl/gl.hook" PREFIX gl NAME gpu/gl/gl.hook)
target_link_libraries(snx_gpu PRIVATE snx_gl)
include("${PROJECT_SOURCE_DIR}/cmake/ship_walk.cmake")
snx_ship_walk(gpu/shipped_pass.c)

include("${PROJECT_SOURCE_DIR}/cmake/gui_themes.cmake")
set(platform runtime/platform/log.c runtime/platform/plat_sdl.c runtime/platform/unattended.c
             runtime/platform/backend/sdl3.c runtime/platform/audio_downmix.c
             runtime/platform/backend/gamepad.c runtime/platform/connect.c
             runtime/platform/ctrl_applet.c runtime/platform/ctrl_request.c runtime/platform/ctrl_scan.c
             runtime/platform/joycon2.c runtime/platform/joycon2_sdl.c runtime/platform/joycon2_session.c
             runtime/platform/joycon2_proto.c runtime/platform/joycon2_att.c runtime/platform/joycon2_link.c
             runtime/platform/joycon2_known.c
             runtime/platform/hud.c runtime/platform/overlay_host.c
             runtime/platform/touch.c
             runtime/platform/ui.c
             runtime/platform/prepare_screen.c runtime/platform/wait_screen.c runtime/platform/resources.c)
if(WIN32)
    list(APPEND platform runtime/platform/plat_win32.c runtime/platform/profiler_win32.c)
else()
    list(APPEND platform runtime/platform/plat_posix.c)
endif()
if(APPLE)
    # the activity a title takes so App Nap leaves it alone (runtime/platform/plat_apple.m), which is Objective-C
    enable_language(OBJC)
    list(APPEND platform runtime/platform/plat_apple.m)
    # under ARC, as gui/apple.m is: the global that holds the activity's token keeps it
    set_source_files_properties(runtime/platform/plat_apple.m PROPERTIES COMPILE_OPTIONS -fobjc-arc)
endif()
snx_component(platform ${platform})
# the microphone a game hears, which every console's shares (src/common/utilities/mic.h, cmake/mic.cmake)
target_link_libraries(snx_platform PUBLIC snx_mic)
# the GPU driver a run asks for (src/common/gpu/vk/gpu_driver_load.h), which the other renderers share
target_link_libraries(snx_platform PRIVATE snx_vk_common)
# the on-screen controls, which the other consoles' windows share (src/common/utilities/vpad.h, vpad_sdl.h)
target_link_libraries(snx_platform PUBLIC snx_vpad snx_vpad_sdl snx_menu)
# what stops a game, its kinds and actions (src/common/utilities/error_kind.h)
target_link_libraries(snx_platform PUBLIC snx_error snx_error_sdl)

snx_component(shader gpu/shader/shader.c gpu/shader/decode.c gpu/shader/corpus.c gpu/shader/shipped.c
                     gpu/shader/spirv_translate.c gpu/shader/spirv_compute.c gpu/shader/structure.c
                     gpu/shader/shared_reach.c gpu/shader/registers.c gpu/shader/forms.c gpu/shader/dataflow.c
                     gpu/shader/direct_eval.c
                     gpu/shader/emit_int.c gpu/shader/emit_float.c gpu/shader/emit_memory.c gpu/shader/emit_texture.c
                     gpu/shader/emit_io.c gpu/shader/emit_flow.c gpu/shader/fuse.c gpu/shader/vertex_fetch.c
                     gpu/shader/warp_idioms.c gpu/shader/sm86_lone.c
                     gpu/shader/sm86_decode.c gpu/shader/sm86_translate.c gpu/shader/sm86_eval.c gpu/shader/advanced_blend_spirv.c
                     gpu/shader/coverage_spirv.c gpu/shader/capture_tiles_spirv.c gpu/shader/depth_stencil_spirv.c gpu/shader/write_log.c
                     gpu/shader/minmax_spirv.c gpu/shader/hmma_bench.c gpu/shader/sm53_sail.c)
# decode.c and sm86_decode.c include the Maxwell and SM86 decoders tools/decodetree makes from gpu/shader/sm53.decode
# and sm86.decode (cmake/decodetree.cmake)
include("${PROJECT_SOURCE_DIR}/cmake/decodetree.cmake")
snx_decodetree(snx_shader OUTPUT decode-sm53.inc DECODE "${CMAKE_CURRENT_SOURCE_DIR}/gpu/shader/sm53.decode"
               OPTIONS -w 16 --static-decode=decode_sm53)
snx_decodetree(snx_shader OUTPUT decode-sm86.inc DECODE "${CMAKE_CURRENT_SOURCE_DIR}/gpu/shader/sm86.decode"
               OPTIONS -w 16 --static-decode=decode_sm86)
# sm86_translate.c and sm53_sail.c include the instructions sailgen's GPU mode writes from gpu/shader/sail/sm86.sail
# and sm53.sail
# (cmake/sailgen.cmake)
include("${PROJECT_SOURCE_DIR}/cmake/sailgen.cmake")
snx_sailgen_gpu(snx_shader sm86)
snx_sailgen_gpu(snx_shader sm53)
snx_component(vk gpu/vk/renderer.c gpu/vk/device.c gpu/vk/descriptors.c gpu/vk/descriptor_heaps.c gpu/vk/descriptor_objects.c gpu/vk/cmd.c gpu/vk/record.c gpu/vk/format.c gpu/vk/surface.c gpu/vk/texture.c
                 gpu/vk/buffer.c gpu/vk/writeback.c gpu/vk/writelog.c gpu/vk/mirror.c gpu/vk/gmmu_table.c gpu/vk/pipeline.c gpu/vk/pipeline_file.c gpu/vk/render.c gpu/vk/release.c gpu/vk/query.c gpu/vk/table.c gpu/vk/xfb.c gpu/vk/indirect_quads.c gpu/vk/display.c gpu/vk/compute.c
                 gpu/vk/pending_pages.c gpu/vk/addr_gens.c gpu/vk/pool_map_gpu.c gpu/vk/checkpoints.c gpu/vk/image_out.c gpu/vk/depth_pack.c gpu/vk/shading_rate.c gpu/vk/shading_rate_table.c gpu/vk/upscale.c gpu/vk/memory.c gpu/vk/ledger.c gpu/vk/pagespace.c gpu/vk/range_shape.c gpu/vk/tex_census.c gpu/vk/tex_report.c gpu/vk/resource_stats.c gpu/vk/renderdoc.c gpu/vk/astc.c gpu/vk/bc7_cache.c gpu/vk/bc7_choices.c gpu/vk/blocklinear.c gpu/vk/texconv.c gpu/vk/owned.c gpu/vk/nvdec.c gpu/vk/dma.c gpu/vk/blit.c gpu/vk/msaa.c gpu/vk/ui.c gpu/vk/hdr_swapchain.c gpu/texture/blocklinear.c gpu/texture/depth.c gpu/vk/vic.c gpu/vk/devmem.c gpu/vk/space.c gpu/vk/gpuprof.c gpu/vk/stamp.c gpu/vk/uma.c gpu/vk/cbver.c
                 gpu/vk/ftz_probe.c gpu/vk/hmma_pick.c gpu/vk/vertex_input.c gpu/vk/pipeline_parts.c gpu/vk/pipeline_stats.c gpu/vk/shader_objects.c gpu/vk/cb_fold.c gpu/vk/cb_dynamic.c
                 gpu/vk/draw_texture.c gpu/vk/draw_texture_shader.c gpu/vk/host_program.c gpu/vk/tess_passthrough.c gpu/vk/varying_geometry.c gpu/vk/present_quad.c gpu/vk/capture.c gpu/vk/depth_shadow.c gpu/vk/predraw.c
                 "${volk_SOURCE_DIR}/volk.c")
# the ASTC decoder's, the block linear deswizzle and swizzle's, the texture conversions', the VIC composition's and
# the render enable predicates' SPIR-V, compiled from their GLSL at build time (cmake/glsl.cmake). The VIC shader is
# built twice: for word aligned rows, and for the rest
# (gpu/video/vic_compose.glsl)
include("${PROJECT_SOURCE_DIR}/cmake/glsl.cmake")
# vk_hash (gpu/vk/cmd.c); the device setup the 3DS and the Vita share (src/common/gpu/vk); the shader file's units
# and its records' framing, checks and packing, every prepared file's (gpu/vk/pipeline_file.c)
target_link_libraries(snx_vk PUBLIC snx_xxhash snx_vk_common snx_vk_renderdoc snx_fsr2 snx_upscaler
                      PRIVATE snx_zstd snx_prepared)
# the vk_ext_* table (g_vk_extension_settings) its device takes (gpu/vk/device.c, common/gpu/vk/device_settings.h)
target_link_libraries(snx_vk PUBLIC snx_settings_runtime)
# AMD FidelityFX Super Resolution 2.2.1 (cmake/dependencies.cmake): AMD's library and Vulkan backend as they are
# (C++, third-party flags, gpu/vk/fsr2/fsr2_compat.h before them for the MSVC names they use), with our shader blobs
# (gpu/vk/fsr2/fsr2_blobs.c over the passes cmake/fsr2_shaders.cmake compiles) and C interface (gpu/vk/fsr2/fsr2.cpp)
set(snx_fsr2_spv "${PROJECT_BINARY_DIR}/generated/spirv/fsr2_spv.c")
file(GLOB snx_fsr2_shader_sources CONFIGURE_DEPENDS "${snx_fsr2_api_dir}/shaders/*.glsl" "${snx_fsr2_api_dir}/shaders/*.h")
add_custom_command(OUTPUT "${snx_fsr2_spv}"
    COMMAND "${CMAKE_COMMAND}" "-DGLSLANG=${SNX_GLSLANG}" "-DSPIRV_OPT=$<TARGET_FILE:snx-spirv-opt>"
            "-DSPIRV_VAL=$<TARGET_FILE:snx-spirv-val>"
            "-DSHADERS=${snx_fsr2_api_dir}/shaders" "-DWORK=${PROJECT_BINARY_DIR}/generated/spirv/fsr2"
            "-DOUT=${snx_fsr2_spv}" -P "${PROJECT_SOURCE_DIR}/cmake/fsr2_shaders.cmake"
    DEPENDS "${PROJECT_SOURCE_DIR}/cmake/fsr2_shaders.cmake" ${snx_fsr2_shader_sources} snx-spirv-opt snx-spirv-val
    COMMENT "Compiling FSR 2.2.1's passes to SPIR-V"
    VERBATIM)
set(snx_fsr2_amd "${snx_fsr2_api_dir}/ffx_fsr2.cpp" "${snx_fsr2_api_dir}/ffx_assert.cpp"
                 "${snx_fsr2_api_dir}/vk/ffx_fsr2_vk.cpp")
add_library(snx_fsr2 STATIC ${snx_fsr2_amd} gpu/vk/fsr2/fsr2_blobs.c gpu/vk/fsr2/fsr2.cpp "${snx_fsr2_spv}")
set_target_properties(snx_fsr2 PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
target_compile_definitions(snx_fsr2 PRIVATE VK_NO_PROTOTYPES FFX_GCC)
target_include_directories(snx_fsr2 PRIVATE "${snx_fsr2_api_dir}" "${PROJECT_SOURCE_DIR}/src")
set_source_files_properties(${snx_fsr2_amd} PROPERTIES COMPILE_OPTIONS
                            "${snx_third_party_flags};-include;${CMAKE_CURRENT_SOURCE_DIR}/gpu/vk/fsr2/fsr2_compat.h")
target_link_libraries(snx_fsr2 PUBLIC snx_vk_common)
# the runtime's upscalers behind one interface (gpu/vk/upscaler, docs/layers/gpu/upscalers.md): FSR 2 through snx_fsr2,
# the filtered copy and the spatial upscaler. Their compute passes are compiled from GLSL at build time, the spatial
# ones with AMD's FSR 1 header from FSR 2's package, patched (.patch/fidelityfx-fsr2/0002-fsr1-easu-glsl.patch). Like
# snx_fsr2 it knows no renderer, so tests/vk_upscaler.c links it alone
add_library(snx_upscaler STATIC gpu/vk/upscaler/upscaler.c gpu/vk/upscaler/passes.c gpu/vk/upscaler/reproject.c
                          gpu/vk/upscaler/dlss.cpp)
target_link_libraries(snx_upscaler PUBLIC snx_fsr2 snx_vk_common)
# DLSS through NVIDIA Streamline (gpu/vk/upscaler/dlss.cpp) in a Windows build: Streamline's headers only, its loader
# taken from the user's folder at run time. Windows' own libraries check NVIDIA's signature
if(WIN32)
    target_include_directories(snx_upscaler SYSTEM PRIVATE "${snx_streamline_include}")
    target_compile_definitions(snx_upscaler PRIVATE SNX_STREAMLINE)
    target_link_libraries(snx_upscaler PRIVATE wintrust crypt32)
endif()
foreach(snx_pass copy easu rcas)
    snx_glsl_spirv(snx_upscaler SOURCE gpu/vk/upscaler/up_${snx_pass}.comp NAME up_${snx_pass}_spv
                   HEADER nx/gpu/vk/upscaler/upscaler_spv.h DEFINES FFX_GLSL=1 FFX_GPU=1 FFX_HALF=0
                   INCLUDES "${snx_fsr2_api_dir}/shaders")
endforeach()
# motion vectors from depth and a camera matrix (gpu/vk/upscaler/reproject.c), for callers without motion vectors
snx_glsl_spirv(snx_upscaler SOURCE gpu/vk/upscaler/up_reproject.comp NAME up_reproject_spv
               HEADER nx/gpu/vk/upscaler/upscaler_spv.h)
# SMAA before a copy or a spatial upscale (cmake/dependencies.cmake), the passes of one source (up_smaa.comp): the
# picture's copy (3), the edges (0), the blending weights (1, with SMAA_FAST for the Low and Medium presets), the
# blending (2, with SMAA_REPROJECTION for T2x), T2x's velocity (4) and its resolve (5). The C side takes the area and
# search textures
foreach(snx_smaa prep:3: edges:0: weights:1: weights_fast:1:SMAA_FAST=1 blend:2: blend_t2x:2:SMAA_REPROJECTION=1
                 velocity:4: resolve:5:SMAA_REPROJECTION=1)
    string(REPLACE ":" ";" snx_smaa "${snx_smaa}")
    list(GET snx_smaa 0 snx_smaa_name)
    list(GET snx_smaa 1 snx_smaa_pass)
    list(GET snx_smaa 2 snx_smaa_more)
    snx_glsl_spirv(snx_upscaler SOURCE gpu/vk/upscaler/up_smaa.comp NAME up_smaa_${snx_smaa_name}_spv
                   HEADER nx/gpu/vk/upscaler/upscaler_spv.h DEFINES SMAA_PASS=${snx_smaa_pass} ${snx_smaa_more}
                   INCLUDES "${SMAAShader_SOURCE_DIR}")
endforeach()
target_include_directories(snx_upscaler SYSTEM PRIVATE "${SMAAAreaTex_SOURCE_DIR}" "${SMAASearchTex_SOURCE_DIR}")
snx_glsl_spirv(snx_vk SOURCE gpu/texture/astc.comp NAME astc_spv HEADER nx/gpu/texture/astc_spv.h)
# ASTC blocks straight into BC7 blocks, for a GPU that samples BC7 and not ASTC (gpu/vk/astc.c), in the encoder's
# builds: the full one; the fast one, every mode only where mode 6 is not close, for large levels; mode 6 alone for the
# largest; and mode 6 from its first line alone, a very large level's quick encode until the background's fast build is
# in the cache. The full and the fast one are two passes each (SNX_BC7_PASS 1 and 2, gpu/texture/astc_bc7.glsl), and
# the fast one's second pass, the search, takes what the ASTC blocks say of each block (SNX_BC7_HINTS). Then
# all of them with SPIR-V's packed dot product (Vulkan 1.3's shaderIntegerDotProduct), for a GPU that says it has an
# instruction for it: the same blocks
snx_glsl_spirv(snx_vk SOURCE gpu/texture/astc_bc7.comp NAME astc_bc7_a_spv HEADER nx/gpu/texture/astc_bc7_spv.h
               DEFINES SNX_BC7_PASS=1)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/astc_bc7.comp NAME astc_bc7_b_spv HEADER nx/gpu/texture/astc_bc7_spv.h
               DEFINES SNX_BC7_PASS=2)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/astc_bc7.comp NAME astc_bc7_fast_a_spv HEADER nx/gpu/texture/astc_bc7_spv.h
               DEFINES SNX_BC7_FAST=1 SNX_BC7_PASS=1)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/astc_bc7.comp NAME astc_bc7_fast_b_spv HEADER nx/gpu/texture/astc_bc7_spv.h
               DEFINES SNX_BC7_FAST=1 SNX_BC7_PASS=2 SNX_BC7_HINTS=1)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/astc_bc7.comp NAME astc_bc7_mode6_spv HEADER nx/gpu/texture/astc_bc7_spv.h
               DEFINES SNX_BC7_FAST=2)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/astc_bc7.comp NAME astc_bc7_quick_spv HEADER nx/gpu/texture/astc_bc7_spv.h
               DEFINES SNX_BC7_FAST=3)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/astc_bc7.comp NAME astc_bc7_a_dot_spv HEADER nx/gpu/texture/astc_bc7_spv.h
               TARGET vulkan1.3 DEFINES SNX_BC7_PASS=1 SNX_BC7_DOT=1)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/astc_bc7.comp NAME astc_bc7_b_dot_spv HEADER nx/gpu/texture/astc_bc7_spv.h
               TARGET vulkan1.3 DEFINES SNX_BC7_PASS=2 SNX_BC7_DOT=1)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/astc_bc7.comp NAME astc_bc7_fast_a_dot_spv HEADER nx/gpu/texture/astc_bc7_spv.h
               TARGET vulkan1.3 DEFINES SNX_BC7_FAST=1 SNX_BC7_PASS=1 SNX_BC7_DOT=1)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/astc_bc7.comp NAME astc_bc7_fast_b_dot_spv HEADER nx/gpu/texture/astc_bc7_spv.h
               TARGET vulkan1.3 DEFINES SNX_BC7_FAST=1 SNX_BC7_PASS=2 SNX_BC7_HINTS=1 SNX_BC7_DOT=1)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/astc_bc7.comp NAME astc_bc7_mode6_dot_spv HEADER nx/gpu/texture/astc_bc7_spv.h
               TARGET vulkan1.3 DEFINES SNX_BC7_FAST=2 SNX_BC7_DOT=1)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/astc_bc7.comp NAME astc_bc7_quick_dot_spv HEADER nx/gpu/texture/astc_bc7_spv.h
               TARGET vulkan1.3 DEFINES SNX_BC7_FAST=3 SNX_BC7_DOT=1)
# ASTC blocks straight into BC1, BC4 or BC5 blocks, for the textures whose blocks hold no more than one of them
# (gpu/texture/astc_kind.h, gpu/vk/astc.c): one build each
snx_glsl_spirv(snx_vk SOURCE gpu/texture/astc_bcn.comp NAME astc_bc1_spv HEADER nx/gpu/texture/astc_bcn_spv.h
               DEFINES SNX_BCN_KIND=1)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/astc_bcn.comp NAME astc_bc4_spv HEADER nx/gpu/texture/astc_bcn_spv.h
               DEFINES SNX_BCN_KIND=4)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/astc_bcn.comp NAME astc_bc5_spv HEADER nx/gpu/texture/astc_bcn_spv.h
               DEFINES SNX_BCN_KIND=5)
# what those textures' blocks hold, read on the GPU from the blocks a texture keeps as it loads (gpu/texture/astc_kind.h,
# gpu/vk/astc.c's vk_astc_kind_read)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/astc_kind.comp NAME astc_kind_spv HEADER nx/gpu/texture/astc_kind_spv.h)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/blocklinear.comp NAME blocklinear_spv HEADER nx/gpu/texture/blocklinear_spv.h)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/blocklinear.comp NAME blocklinear_runs_spv
               HEADER nx/gpu/texture/blocklinear_runs_spv.h DEFINES BL_RUNS=1)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/texconv.comp NAME texconv_spv HEADER nx/gpu/texture/texconv_spv.h)
# its ETC2 build: BCn encoded again as ETC2 and EAC, for a GPU that samples those and not BCn (gpu/vk/texconv.c)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/texconv.comp NAME texconv_etc2_spv HEADER nx/gpu/texture/texconv_spv.h
               DEFINES SNX_TC_ETC2)
# and again with SPIR-V's packed dot product (gpu/texture/etc2_encode.glsl's et_dot, Vulkan 1.3's
# shaderIntegerDotProduct) for the GPUs that say they have an instruction for it: the encoder compares each texel
# with four colours by their dot products
snx_glsl_spirv(snx_vk SOURCE gpu/texture/texconv.comp NAME texconv_etc2_dot_spv HEADER nx/gpu/texture/texconv_spv.h
               TARGET vulkan1.3 DEFINES SNX_TC_ETC2 SNX_BC7_DOT=1)
# its ASTC build: BC2, BC3 and BC7 encoded again as ASTC 4x4, for a GPU that samples ASTC and not BCn
# (gpu/texture/astc_encode.glsl over bc7_encode.glsl's fitter)
# in three passes (gpu/texture/texconv.glsl's SNX_ASTC_PASS): the blocks that are an ASTC layout as they stand, moved
# with no texel decoded; then those the BCn block's own lines settle; then the search for the rest
snx_glsl_spirv(snx_vk SOURCE gpu/texture/texconv.comp NAME texconv_astc_spv HEADER nx/gpu/texture/texconv_spv.h
               DEFINES SNX_TC_ASTC SNX_ASTC_ENC=1 SNX_ASTC_PASS=1)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/texconv.comp NAME texconv_astc_b_spv HEADER nx/gpu/texture/texconv_spv.h
               DEFINES SNX_TC_ASTC SNX_ASTC_ENC=1 SNX_ASTC_PASS=2)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/texconv.comp NAME texconv_astc_c_spv HEADER nx/gpu/texture/texconv_spv.h
               DEFINES SNX_TC_ASTC SNX_ASTC_ENC=1 SNX_ASTC_PASS=3)
# and its second and third passes with the encoder of the GPU's vendor (gpu/texture/texconv.glsl's SNX_ASTC_VENDOR,
# which gpu/vk/texconv.c picks by the device's vendor): Mali's (gpu/texture/astc_encode_arm.glsl, 1) and Adreno's
# (astc_encode_qcom.glsl, 2). Each again with SPIR-V's packed dot product (bc7_encode.glsl's SNX_BC7_DOT, Vulkan 1.3's
# shaderIntegerDotProduct) for the GPUs of theirs that say they have an instruction for it: the fitter's inner loop is
# dot products of packed bytes
foreach(vendor IN ITEMS arm qcom)
    if(vendor STREQUAL "arm")
        set(snx_astc_vendor 1)
    else()
        set(snx_astc_vendor 2)
    endif()
    foreach(pass IN ITEMS b c)
        if(pass STREQUAL "b")
            set(snx_astc_pass 2)
        else()
            set(snx_astc_pass 3)
        endif()
        snx_glsl_spirv(snx_vk SOURCE gpu/texture/texconv.comp NAME texconv_astc_${vendor}_${pass}_spv
                       HEADER nx/gpu/texture/texconv_spv.h
                       DEFINES SNX_TC_ASTC SNX_ASTC_ENC=1 SNX_ASTC_PASS=${snx_astc_pass}
                               SNX_ASTC_VENDOR=${snx_astc_vendor})
        snx_glsl_spirv(snx_vk SOURCE gpu/texture/texconv.comp NAME texconv_astc_${vendor}_${pass}_dot_spv
                       HEADER nx/gpu/texture/texconv_spv.h TARGET vulkan1.3
                       DEFINES SNX_TC_ASTC SNX_ASTC_ENC=1 SNX_ASTC_PASS=${snx_astc_pass}
                               SNX_ASTC_VENDOR=${snx_astc_vendor} SNX_BC7_DOT=1)
    endforeach()
endforeach()
# and its conversion build: the blits that convert between pixel formats, which a driver's compiler refused inside the
# plain build (gpu/vk/texconv.c)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/texconv.comp NAME texconv_convert_spv HEADER nx/gpu/texture/texconv_spv.h
               DEFINES SNX_TC_CONVERT)
# and its NV12 build: a CPU decoded picture's chroma interleaved, which a movie's first picture needs and the plain
# build is a long compile for on a slow GPU (gpu/vk/texconv.c)
snx_glsl_spirv(snx_vk SOURCE gpu/texture/texconv.comp NAME texconv_nv12_spv HEADER nx/gpu/texture/texconv_spv.h
               DEFINES SNX_TC_NV12)
snx_glsl_spirv(snx_vk SOURCE gpu/video/vic.comp NAME vic_spv HEADER nx/gpu/video/vic_spv.h)
snx_glsl_spirv(snx_vk SOURCE gpu/video/vic.comp NAME vic_unaligned_spv HEADER nx/gpu/video/vic_spv.h
               DEFINES VIC_UNALIGNED)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/query_predicate.comp NAME query_predicate_spv
               HEADER nx/gpu/vk/query_predicate_spv.h)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/query_count.comp NAME query_count_spv HEADER nx/gpu/vk/query_count_spv.h)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/xfb_indirect.comp NAME xfb_indirect_spv HEADER nx/gpu/vk/xfb_indirect_spv.h)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/indirect_quads.comp NAME indirect_quads_spv HEADER nx/gpu/vk/indirect_quads_spv.h)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/depth_pack.comp NAME depth_pack_spv HEADER nx/gpu/vk/depth_pack_spv.h)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/shading_rate.comp NAME shading_rate_spv HEADER nx/gpu/vk/shading_rate_spv.h)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/mirror_harvest.comp NAME mirror_harvest_spv HEADER nx/gpu/vk/mirror_harvest_spv.h)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/mirror_fold.comp NAME mirror_fold_spv HEADER nx/gpu/vk/mirror_fold_spv.h)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/gmmu_resolve.comp NAME gmmu_resolve_spv HEADER nx/gpu/vk/gmmu_resolve_spv.h
               TARGET vulkan1.2)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/cbv_words.comp NAME cbv_words_spv HEADER nx/gpu/vk/cbv_words_spv.h
               TARGET vulkan1.2)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/mirror_check.comp NAME mirror_check_spv HEADER nx/gpu/vk/mirror_check_spv.h
               TARGET vulkan1.2)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/wlog_merge.comp NAME wlog_merge_spv HEADER nx/gpu/vk/wlog_merge_spv.h)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/result_merge.comp NAME result_merge_spv HEADER nx/gpu/vk/result_merge_spv.h)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/query_compare.comp NAME query_compare_spv
               HEADER nx/gpu/vk/query_compare_spv.h)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/ftz_probe.comp NAME ftz_probe_spv HEADER nx/gpu/vk/ftz_probe_spv.h)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/msaa.vert NAME msaa_vert_spv HEADER nx/gpu/vk/msaa_spv.h)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/shaders/ui.vert NAME snx_ui_vs_spv HEADER nx/gpu/vk/ui_spv.h)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/shaders/ui.frag NAME snx_ui_fs_spv HEADER nx/gpu/vk/ui_spv.h)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/present_quad.vert NAME present_quad_vert_spv HEADER nx/gpu/vk/present_quad_spv.h)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/present_quad.frag NAME present_quad_frag_spv HEADER nx/gpu/vk/present_quad_spv.h)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/msaa.frag NAME msaa_unpack_spv HEADER nx/gpu/vk/msaa_spv.h DEFINES MS_UNPACK)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/msaa.frag NAME msaa_unpack_depth_spv HEADER nx/gpu/vk/msaa_spv.h
               DEFINES MS_UNPACK_DEPTH)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/msaa.frag NAME msaa_pack_spv HEADER nx/gpu/vk/msaa_spv.h DEFINES MS_PACK)
# the built-in modules: depth-only passes' empty fragment shader (gpu/vk/pipeline.c), and the masked clears' triangle
# and color in each number type (gpu/vk/render.c). Vulkan 1.2's SPIR-V 1.5, for the vertex shader's gl_Layer
snx_glsl_spirv(snx_vk SOURCE gpu/vk/null.frag NAME snx_null_fs_spv HEADER nx/gpu/vk/internal_spv.h TARGET vulkan1.2)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/clear.vert NAME snx_clear_vs_spv HEADER nx/gpu/vk/internal_spv.h TARGET vulkan1.2)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/clear.frag NAME snx_clear_fs_float_spv HEADER nx/gpu/vk/internal_spv.h
               TARGET vulkan1.2)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/clear.frag NAME snx_clear_fs_uint_spv HEADER nx/gpu/vk/internal_spv.h
               TARGET vulkan1.2 DEFINES CLEAR_UINT)
snx_glsl_spirv(snx_vk SOURCE gpu/vk/clear.frag NAME snx_clear_fs_sint_spv HEADER nx/gpu/vk/internal_spv.h
               TARGET vulkan1.2 DEFINES CLEAR_SINT)
set(components core kernel hle video gpu platform shader vk)
if(APPLE)
    snx_component(mtl gpu/mtl/mtl_renderer.m gpu/mtl/mtl_memory.m gpu/mtl/mtl_present.m
                      gpu/mtl/mtl_shader.m gpu/mtl/mtl_texture.m gpu/mtl/mtl_render.m gpu/mtl/mtl_compute.m
                      gpu/mtl/mtl_texconv.m gpu/mtl/mtl_shader_file.m gpu/mtl/mtl_ui.m)
    # the text that mtl_shader_file.m keeps is of the converter and of the passes over its output: their hash
    set(mtl_text_sources "${CMAKE_CURRENT_SOURCE_DIR}/gpu/mtl/mtl_shader.m" "${PROJECT_SOURCE_DIR}/cmake/dependencies.cmake"
                         "${PROJECT_SOURCE_DIR}/cpmfile.json")
    snx_ship_walk_hash(mtl_text ${mtl_text_sources})
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${mtl_text_sources})
    set_property(SOURCE gpu/mtl/mtl_shader_file.m APPEND PROPERTY COMPILE_DEFINITIONS "SNX_MTL_TEXT=\"${mtl_text}\"")
    target_compile_options(snx_mtl PRIVATE -fobjc-arc)
    target_compile_definitions(snx_mtl PUBLIC SNX_WITH_MTL)
    target_link_libraries(snx_mtl PUBLIC snx_spirv_cross snx_prepared "-framework Metal" "-framework QuartzCore" "-framework Foundation")
    target_compile_definitions(snx_gpu PUBLIC SNX_WITH_MTL)
    target_compile_definitions(snx_platform PUBLIC SNX_WITH_MTL)
    target_compile_definitions(snx_vk PUBLIC SNX_WITH_MTL)
    list(APPEND components mtl)
endif()
# third-party code, cmake/dependencies.cmake
set_source_files_properties("${volk_SOURCE_DIR}/volk.c" PROPERTIES COMPILE_OPTIONS
                            "${snx_third_party_flags}")

if(ANDROID)
    # the menu runs the program (src/multicall's libscarletnx.so) as libscarletnx-run.so, an executable named for the
    # app's libraries folder, which takes only lib*.so
    add_executable(scarletnx-run runtime/platform/android_run.c)
    set_target_properties(scarletnx-run PROPERTIES OUTPUT_NAME libscarletnx-run.so RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
    target_link_libraries(scarletnx-run PRIVATE ${CMAKE_DL_LIBS})
    if(SNX_JEMALLOC)
        # jemalloc's malloc for the driver's whole process, its recompiles' compile threads among it
        # (cmake/jemalloc.cmake): the C library's own calls to malloc and free and libscarletnx.so's bind to the ones
        # the program exports
        target_link_libraries(scarletnx-run PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,snx_jemalloc>")
        list(TRANSFORM SNX_JEMALLOC_EXPORTS PREPEND "LINKER:--export-dynamic-symbol="
             OUTPUT_VARIABLE snx_jemalloc_exports)
        target_link_options(scarletnx-run PRIVATE ${snx_jemalloc_exports})
    endif()
    install(TARGETS scarletnx-run RUNTIME DESTINATION lib/${ANDROID_ABI})
    # the GPU driver loader's hook library (scarletnx-gpu-hook) is src/common's, shared with the other renderers
endif()
list(TRANSFORM components PREPEND snx_)
add_library(scarletnx-nx STATIC)
set_target_properties(scarletnx-nx PROPERTIES LINKER_LANGUAGE CXX)
target_link_libraries(scarletnx-nx PUBLIC snx_nx_flags ${components} snx_driver)
if(CMAKE_SYSTEM_NAME STREQUAL "NetBSD")
    target_link_libraries(scarletnx-nx PUBLIC execinfo) # backtrace, for the crash report's host frames (crash.c)
endif()
# The Switch driver's entry (runtime/entry.c's snx_switch_main), which scarletnx runs (src/multicall). Started with
# nothing to run it opens the menu (src/gui), which runs games with it; Android's app has the menu as a library of its
# own
add_library(snx_switch_program STATIC runtime/entry.c)
target_link_libraries(snx_switch_program PUBLIC scarletnx-nx SDL3::SDL3)
if(TARGET scarletnx-gui AND NOT ANDROID)
    target_link_libraries(snx_switch_program PUBLIC scarletnx-gui)
    target_compile_definitions(snx_switch_program PRIVATE SNX_WITH_GUI)
endif()

# SDL3 is either the system package or the pinned static source build (cmake/dependencies.cmake)
include("${PROJECT_SOURCE_DIR}/cmake/window_icon.cmake")
include("${PROJECT_SOURCE_DIR}/cmake/build_info.cmake")
include("${PROJECT_SOURCE_DIR}/cmake/pad_sdl.cmake")
target_link_libraries(snx_platform PRIVATE SDL3::SDL3 snx_window_icon snx_build_info snx_pad_sdl snx_splash snx_notice)
# the controller applet's dialog listens for Joy-Con 2 adverts while it shows (ctrl_scan.h)
target_link_libraries(snx_platform PRIVATE snx_ble_system)
if(WIN32)
    target_link_libraries(snx_platform PUBLIC synchronization powrprof) # plat_wait_word's WaitOnAddress, the power notification
endif()
if(APPLE AND NOT IOS) # plat_posix.c's power source: IOKit's notifications on CoreFoundation's run loop
    target_link_libraries(snx_platform PUBLIC "-framework IOKit" "-framework CoreFoundation" "-framework Foundation")
endif()
# the build is part of the key of the shader files, .vkshaders and .vkshipped (gpu/vk/pipeline.c)
target_link_libraries(snx_vk PRIVATE snx_build_info FFmpeg::avutil) # vk/nvdec.c: FFmpeg's Vulkan device and pictures
# iOS: renderdoc.c's captures are Metal's (gpu/vk/capture_metal.m), where the top CMakeLists.txt enables OBJC
if(IOS AND (NOT DEFINED SNX_BUILD_GUI OR SNX_BUILD_GUI))
    target_sources(snx_vk PRIVATE gpu/vk/capture_metal.m)
    set_source_files_properties(gpu/vk/capture_metal.m PROPERTIES COMPILE_OPTIONS -fobjc-arc)
    target_link_libraries(snx_vk PUBLIC "-framework Metal" "-framework Foundation")
endif()
# and so are the translator's compile flags, where they aren't a normal build's
include("${PROJECT_SOURCE_DIR}/cmake/shader_flags.cmake")
snx_shader_flags_of(gpu/vk/pipeline.c)
# the game's menu in YoRHa's colours, from src/gui/themes/yorha/theme.ini (cmake/gui_themes.cmake), and the shader
# loading screen's when the launcher's theme can't be read
target_include_directories(snx_platform PRIVATE "${PROJECT_BINARY_DIR}/generated")

include("${PROJECT_SOURCE_DIR}/tests/cmake/nx.cmake") # its tests
