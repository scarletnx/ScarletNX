# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
# The tests of the Switch runtime (src/nx), included by src/nx/CMakeLists.txt where they were: they run in its scope, so
# its variables hold here, and a relative path is from src/nx
if(BUILD_TESTING)
    # snx-vk-replay RECORD: a pipeline record (pipeline_records, gpu/vk/pipeline_record.h) made again away from the game;
    # its refusals here, which open no driver
    add_executable(snx-vk-replay "${PROJECT_SOURCE_DIR}/tests/vk_pipeline_replay.c"
        "${CMAKE_CURRENT_SOURCE_DIR}/gpu/vk/pipeline_replay.c" "${volk_SOURCE_DIR}/volk.c")
    snx_test_target(snx-vk-replay gnu23)
    target_link_libraries(snx-vk-replay PRIVATE snx_nx_flags snx_vk_common ${CMAKE_DL_LIBS})
    add_test(NAME vk_replay_usage COMMAND snx-vk-replay)
    set_tests_properties(vk_replay_usage PROPERTIES PASS_REGULAR_EXPRESSION "usage: snx-vk-replay RECORD")
    add_test(NAME vk_replay_bogus COMMAND snx-vk-replay --bogus)
    set_tests_properties(vk_replay_bogus PROPERTIES PASS_REGULAR_EXPRESSION "unknown option: --bogus")
    add_test(NAME vk_replay_no_record COMMAND snx-vk-replay "${CMAKE_CURRENT_BINARY_DIR}")
    set_tests_properties(vk_replay_no_record PROPERTIES PASS_REGULAR_EXPRESSION "device.txt is neither in ")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # a host without a Vulkan loader, as a macOS runner is: glibc's loader stops at the first libvulkan it finds
        # in LD_LIBRARY_PATH, and this one is no library. The record is read first all the same
        set(snx_no_vulkan "${CMAKE_CURRENT_BINARY_DIR}/no-vulkan")
        file(WRITE "${snx_no_vulkan}/libvulkan.so.1" "not a library\n")
        file(WRITE "${snx_no_vulkan}/libvulkan.so" "not a library\n")
        file(WRITE "${snx_no_vulkan}/record/device.txt" "vendorID 0\n")
        file(WRITE "${snx_no_vulkan}/record/pipeline.txt" "pipelines 0\n")
        add_test(NAME vk_replay_no_loader COMMAND snx-vk-replay "${CMAKE_CURRENT_BINARY_DIR}")
        set_tests_properties(vk_replay_no_loader PROPERTIES ENVIRONMENT "LD_LIBRARY_PATH=${snx_no_vulkan}"
            PASS_REGULAR_EXPRESSION "device.txt is neither in ")
        add_test(NAME vk_replay_no_loader_record COMMAND snx-vk-replay "${snx_no_vulkan}/record")
        set_tests_properties(vk_replay_no_loader_record PROPERTIES ENVIRONMENT "LD_LIBRARY_PATH=${snx_no_vulkan}"
            PASS_REGULAR_EXPRESSION "no Vulkan loader on this system")
    endif()
    add_executable(snx-test-shader-direct "${PROJECT_SOURCE_DIR}/tests/shader_direct.c")
    snx_test_target(snx-test-shader-direct gnu23)
    target_link_libraries(snx-test-shader-direct PRIVATE snx_shader)
    if(NOT WIN32)
        target_link_libraries(snx-test-shader-direct PRIVATE Threads::Threads m)
    endif()
    add_test(NAME shader_direct_structure COMMAND $<TARGET_FILE:snx-test-shader-direct> --check-only)
    add_executable(snx-test-shader-direct-regressions "${PROJECT_SOURCE_DIR}/tests/shader_direct_regressions.c"
                   "${PROJECT_SOURCE_DIR}/tests/support/spv_eval.c")
    snx_test_target(snx-test-shader-direct-regressions gnu23)
    target_link_libraries(snx-test-shader-direct-regressions PRIVATE snx_shader)
    if(NOT WIN32)
        target_link_libraries(snx-test-shader-direct-regressions PRIVATE Threads::Threads m)
    endif()
    add_test(NAME shader_direct_regressions COMMAND $<TARGET_FILE:snx-test-shader-direct-regressions>)
    add_executable(snx-test-shader-mixed-sample-safe "${PROJECT_SOURCE_DIR}/tests/shader_mixed_sample_safe.c")
    snx_test_target(snx-test-shader-mixed-sample-safe gnu23)
    target_link_libraries(snx-test-shader-mixed-sample-safe PRIVATE snx_shader)
    if(NOT WIN32)
        target_link_libraries(snx-test-shader-mixed-sample-safe PRIVATE Threads::Threads m)
    endif()
    add_test(NAME shader_mixed_sample_safe COMMAND $<TARGET_FILE:snx-test-shader-mixed-sample-safe>)
    add_executable(snx-test-shader-float-rounding "${PROJECT_SOURCE_DIR}/tests/shader_float_rounding.c")
    snx_test_target(snx-test-shader-float-rounding gnu23)
    target_link_libraries(snx-test-shader-float-rounding PRIVATE snx_shader)
    if(NOT WIN32)
        target_link_libraries(snx-test-shader-float-rounding PRIVATE Threads::Threads m)
    endif()
    add_test(NAME shader_float_rounding COMMAND $<TARGET_FILE:snx-test-shader-float-rounding>)
    # snx-shaderc --sm86 on a compute program that starts past its own length in its window (shaderc_sm86_corpus.c)
    add_executable(snx-test-shaderc-sm86-corpus "${PROJECT_SOURCE_DIR}/tests/shaderc_sm86_corpus.c")
    snx_test_target(snx-test-shaderc-sm86-corpus c23)
    target_link_libraries(snx-test-shaderc-sm86-corpus PRIVATE snx_shader)
    if(NOT WIN32)
        target_link_libraries(snx-test-shaderc-sm86-corpus PRIVATE Threads::Threads m)
    endif()
    set(snx_shaderc_corpus "${CMAKE_CURRENT_BINARY_DIR}/shaderc-sm86-corpus")
    add_test(NAME shaderc_sm86_corpus COMMAND $<TARGET_FILE:snx-test-shaderc-sm86-corpus> "${snx_shaderc_corpus}")
    set_tests_properties(shaderc_sm86_corpus PROPERTIES FIXTURES_SETUP shaderc_sm86)
    add_test(NAME shaderc_sm86 COMMAND $<TARGET_FILE:snx-shaderc> "${snx_shaderc_corpus}" --sm86)
    set_tests_properties(shaderc_sm86 PROPERTIES FIXTURES_REQUIRED shaderc_sm86 TIMEOUT 60
        PASS_REGULAR_EXPRESSION "2 shaders: 2 translated, 0 unsupported, 0 failed")
    # the same through the texture table, and through the pool map in a storage buffer and by device address
    # (ShCaps.pool_map), and with constant banks by address (ShCaps.cb_address), each module checked by the spirv-val that snx-shaderc runs from PATH, where there is one
    find_program(SNX_SHADERC_SPIRV_VAL spirv-val)
    if(SNX_SHADERC_SPIRV_VAL)
        foreach(form "tex-table" "pool-map" "gbuf-address" "cb-address")
            set(snx_form_args --${form})
            if(form STREQUAL "gbuf-address" OR form STREQUAL "cb-address")
                set(snx_form_args --pool-map --${form})
            endif()
            add_test(NAME shaderc_sm86_${form} COMMAND $<TARGET_FILE:snx-shaderc> "${snx_shaderc_corpus}" --sm86
                                                       --validate ${snx_form_args})
            set_tests_properties(shaderc_sm86_${form} PROPERTIES FIXTURES_REQUIRED shaderc_sm86 TIMEOUT 60
                PASS_REGULAR_EXPRESSION "2 shaders: 2 translated, 0 unsupported, 0 failed")
        endforeach()
    endif()
    add_executable(snx-test-shader-indexed-ms "${PROJECT_SOURCE_DIR}/tests/shader_indexed_ms.c")
    snx_test_target(snx-test-shader-indexed-ms gnu23)
    target_link_libraries(snx-test-shader-indexed-ms PRIVATE snx_shader)
    if(NOT WIN32)
        target_link_libraries(snx-test-shader-indexed-ms PRIVATE Threads::Threads m)
    endif()
    add_test(NAME shader_indexed_ms COMMAND $<TARGET_FILE:snx-test-shader-indexed-ms>)
    add_executable(snx-test-shader-integer-half "${PROJECT_SOURCE_DIR}/tests/shader_integer_half.c")
    snx_test_target(snx-test-shader-integer-half gnu23)
    target_link_libraries(snx-test-shader-integer-half PRIVATE snx_shader)
    if(NOT WIN32)
        target_link_libraries(snx-test-shader-integer-half PRIVATE Threads::Threads m)
    endif()
    add_test(NAME shader_integer_half COMMAND $<TARGET_FILE:snx-test-shader-integer-half>)
    add_executable(snx-test-shader-tcs-dead-outputs "${PROJECT_SOURCE_DIR}/tests/shader_tcs_dead_outputs.c")
    snx_test_target(snx-test-shader-tcs-dead-outputs gnu23)
    target_link_libraries(snx-test-shader-tcs-dead-outputs PRIVATE snx_shader)
    if(NOT WIN32)
        target_link_libraries(snx-test-shader-tcs-dead-outputs PRIVATE Threads::Threads m)
    endif()
    add_test(NAME shader_tcs_dead_outputs COMMAND $<TARGET_FILE:snx-test-shader-tcs-dead-outputs>)
    add_executable(snx-test-shader-blend-images "${PROJECT_SOURCE_DIR}/tests/shader_blend_images.c")
    snx_test_target(snx-test-shader-blend-images gnu23)
    target_link_libraries(snx-test-shader-blend-images PRIVATE snx_shader)
    if(NOT WIN32)
        target_link_libraries(snx-test-shader-blend-images PRIVATE Threads::Threads m)
    endif()
    add_test(NAME shader_blend_images COMMAND $<TARGET_FILE:snx-test-shader-blend-images>)
    add_executable(snx-test-shader-half-native "${PROJECT_SOURCE_DIR}/tests/shader_half_native.c")
    snx_test_target(snx-test-shader-half-native gnu23)
    target_link_libraries(snx-test-shader-half-native PRIVATE snx_shader)
    if(NOT WIN32)
        target_link_libraries(snx-test-shader-half-native PRIVATE Threads::Threads m)
    endif()
    add_test(NAME shader_half_native COMMAND $<TARGET_FILE:snx-test-shader-half-native>)
    add_executable(snx-test-shader-txd-uniform "${PROJECT_SOURCE_DIR}/tests/shader_txd_uniform.c")
    snx_test_target(snx-test-shader-txd-uniform gnu23)
    target_link_libraries(snx-test-shader-txd-uniform PRIVATE snx_shader)
    if(NOT WIN32)
        target_link_libraries(snx-test-shader-txd-uniform PRIVATE Threads::Threads m)
    endif()
    add_test(NAME shader_txd_uniform COMMAND $<TARGET_FILE:snx-test-shader-txd-uniform>)
    add_executable(snx-test-shader-half-packing "${PROJECT_SOURCE_DIR}/tests/shader_half_packing.c")
    snx_test_target(snx-test-shader-half-packing gnu23)
    target_link_libraries(snx-test-shader-half-packing PRIVATE snx_shader)
    if(NOT WIN32)
        target_link_libraries(snx-test-shader-half-packing PRIVATE Threads::Threads m)
    endif()
    add_test(NAME shader_half_packing COMMAND $<TARGET_FILE:snx-test-shader-half-packing>)
    foreach(fixture texture_limits alpha_coverage coverage_resolve blend_resolve known_bits capture_tiles fragment_mask mixed_coverage depth_stencil cast_cache)
        string(REPLACE "_" "-" name "${fixture}")
        add_executable(snx-test-shader-${name} "${PROJECT_SOURCE_DIR}/tests/shader_${fixture}.c")
        snx_test_target(snx-test-shader-${name} gnu23)
        target_link_libraries(snx-test-shader-${name} PRIVATE snx_shader)
        if(NOT WIN32)
            target_link_libraries(snx-test-shader-${name} PRIVATE Threads::Threads m)
        endif()
        add_test(NAME shader_${fixture} COMMAND $<TARGET_FILE:snx-test-shader-${name}>)
    endforeach()
    add_executable(snx-test-shader-shared-reach "${PROJECT_SOURCE_DIR}/tests/shader_shared_reach.c")
    snx_test_target(snx-test-shader-shared-reach gnu23)
    target_link_libraries(snx-test-shader-shared-reach PRIVATE snx_shader)
    if(NOT WIN32)
        target_link_libraries(snx-test-shader-shared-reach PRIVATE Threads::Threads m)
    endif()
    add_test(NAME shader_shared_reach COMMAND $<TARGET_FILE:snx-test-shader-shared-reach>)
    add_test(NAME runtime_settings_list COMMAND "${CMAKE_COMMAND}" "-DSNX_TRACY=${SNX_TRACY}"
             "-DSNX_VITA_LOCKSTEP=${SNX_VITA_LOCKSTEP}"
             -DRUNTIME=$<TARGET_FILE:scarletnx>
             -DAPPLE_HOST=$<BOOL:${APPLE}> -P "${PROJECT_SOURCE_DIR}/tests/settings_list.cmake")
    add_test(NAME runtime_unknown_option COMMAND "${CMAKE_COMMAND}" -DRUNTIME=$<TARGET_FILE:scarletnx>
             -P "${PROJECT_SOURCE_DIR}/tests/unknown_option.cmake")
    add_test(NAME runtime_tracy_version COMMAND "${CMAKE_COMMAND}" -DRUNTIME=$<TARGET_FILE:scarletnx>
             "-DTRACY_VERSION=${SNX_TRACY_VERSION}" -P "${PROJECT_SOURCE_DIR}/tests/tracy_version.cmake")
    add_test(NAME runtime_recompile_settings COMMAND "${CMAKE_COMMAND}" -DRUNTIME=$<TARGET_FILE:scarletnx>
             -P "${PROJECT_SOURCE_DIR}/tests/recompile_settings.cmake")
    if(NOT WIN32) # Windows' error box would wait for a click
        add_test(NAME runtime_game_copy COMMAND "${CMAKE_COMMAND}" -DRUNTIME=$<TARGET_FILE:scarletnx>
                 -P "${PROJECT_SOURCE_DIR}/tests/game_copy.cmake")
    endif()
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND) # scarletnx --mcp over stdio (runtime/driver/mcp.c)
        add_test(NAME mcp COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/mcp_test.py"
                 $<TARGET_FILE:scarletnx>)
    endif()
    if(Python3_Interpreter_FOUND)
        include("${PROJECT_SOURCE_DIR}/cmake/spirv_tools.cmake")
    endif()
    if(TARGET snx-spirv-dis AND Python3_Interpreter_FOUND)
        add_test(NAME shader_direct COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/shader_direct_test.py"
            --generator $<TARGET_FILE:snx-test-shader-direct> --validator $<TARGET_FILE:snx-spirv-val>
            --disassembler $<TARGET_FILE:snx-spirv-dis>
            --regressions $<TARGET_FILE:snx-test-shader-direct-regressions>)
    else()
        message(STATUS "Skipping shader_direct: Python 3 and spirv-dis are required")
    endif()
endif()

# Opt-in because normal unit-test runs need neither an ICD nor a GPU. All rendering uses the real runtime.
# the block linear scratch buffer when the device refuses a larger one (vk_bl_scratch), over an allocator the test plays:
# blocklinear.c included whole, and the SPIR-V it names. No device: every machine runs it
if(BUILD_TESTING)
    add_executable(snx-test-vk-bl-scratch "${PROJECT_SOURCE_DIR}/tests/vk_bl_scratch.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/blocklinear_spv.c" "${PROJECT_BINARY_DIR}/generated/spirv/blocklinear_runs_spv.c"
        "${volk_SOURCE_DIR}/volk.c") # the Vulkan entry points snx_vk_common names, none called
    snx_test_target(snx-test-vk-bl-scratch gnu23)
    target_link_libraries(snx-test-vk-bl-scratch PRIVATE snx_nx_flags snx_vk_common ${CMAKE_DL_LIBS})
    add_test(NAME vk_bl_scratch COMMAND snx-test-vk-bl-scratch)
    set_tests_properties(vk_bl_scratch PROPERTIES TIMEOUT 30)
endif()
if(BUILD_TESTING AND SNX_TEST_VULKAN)
    # the SM86 translator on the device against the CPU reference (tests/support/sm86_ref.c), whose rounding modes
    # come from fesetround: -frounding-math keeps the compiler from folding them away
    add_executable(snx-test-shader-sm86-gpu "${PROJECT_SOURCE_DIR}/tests/shader_sm86_gpu.c"
        "${PROJECT_SOURCE_DIR}/tests/support/sm86_ref.c" "${volk_SOURCE_DIR}/volk.c")
    target_include_directories(snx-test-shader-sm86-gpu PRIVATE "${PROJECT_SOURCE_DIR}/tests")
    target_link_libraries(snx-test-shader-sm86-gpu PRIVATE snx_nx_flags snx_shader ${CMAKE_DL_LIBS})
    set_source_files_properties("${PROJECT_SOURCE_DIR}/tests/support/sm86_ref.c" PROPERTIES COMPILE_OPTIONS
                                "-frounding-math")
    if(NOT WIN32)
        target_link_libraries(snx-test-shader-sm86-gpu PRIVATE m)
    endif()
    add_test(NAME shader_sm86_gpu COMMAND snx-test-shader-sm86-gpu)
    set_tests_properties(shader_sm86_gpu PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
    # the BC7 encoder run on the CPU (tests/glsl/bc7_cpu.cpp): what the encoder's blocks between frames are held to
    # (tests/vulkan_astc_later.inc)
    add_executable(snx-test-vulkan "${PROJECT_SOURCE_DIR}/tests/vulkan_headless.c"
        "${PROJECT_SOURCE_DIR}/tests/spirv_emitter_fixture.c" "${PROJECT_SOURCE_DIR}/tests/support/nvdec_ref.c"
        "${PROJECT_SOURCE_DIR}/tests/support/vic_ref.c" "${PROJECT_SOURCE_DIR}/tests/support/dma_ref.c"
        "${PROJECT_SOURCE_DIR}/tests/support/fermi2d_ref.c" "${PROJECT_SOURCE_DIR}/tests/support/half.c"
        "${PROJECT_SOURCE_DIR}/tests/support/sm86_ref.c" "${PROJECT_SOURCE_DIR}/tests/glsl/bc7_cpu.cpp"
        "${PROJECT_SOURCE_DIR}/tests/glsl/astc_bc7_cpu.cpp" "${PROJECT_SOURCE_DIR}/tests/glsl/astc_bcn_cpu.cpp"
        "${PROJECT_SOURCE_DIR}/tests/support/bcn.c"
        "${PROJECT_SOURCE_DIR}/tests/support/ui_shape_ref.c" "${CMAKE_CURRENT_SOURCE_DIR}/gpu/vk/pipeline_replay.c")
    target_include_directories(snx-test-vulkan PRIVATE "${PROJECT_SOURCE_DIR}/tests")
    target_link_libraries(snx-test-vulkan PRIVATE snx_nx_flags ${components} snx_driver snx_glslc FFmpeg::avutil
                                                  Threads::Threads ${CMAKE_DL_LIBS})
    target_include_directories(snx-test-vulkan PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/hookgen/snx_gpu"
                                                       "${PROJECT_SOURCE_DIR}/tests/glsl")
    set_target_properties(snx-test-vulkan PROPERTIES LINKER_LANGUAGE CXX)
    if(WIN32)
        target_link_libraries(snx-test-vulkan PRIVATE user32)
    else()
        target_link_libraries(snx-test-vulkan PRIVATE m)
    endif()
    target_link_libraries(snx-test-vulkan PRIVATE SDL3::SDL3)
    if(SNX_JEMALLOC AND NOT ANDROID)
        # the renderer reads the heap jemalloc's mallctl keeps (common/memory/jemalloc.c)
        target_link_libraries(snx-test-vulkan PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,snx_jemalloc>")
    endif()
    add_test(NAME vulkan_headless COMMAND snx-test-vulkan -H)
    # an Ounce game's mesh draws (check_mesh_draws) with VK_EXT_mesh_shader over any ban on it: the retest of its lines in
    # src/common/gpu/vk/extension_bans.txt. vulkan_headless draws them too where no ban holds
    add_test(NAME vulkan_headless_mesh COMMAND snx-test-vulkan -H --vk-ext-mesh-shader=on)
    set_tests_properties(vulkan_headless_mesh PROPERTIES TIMEOUT 60
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # the same draws with the task and mesh stages in one submission (vk_mesh_path=native): the native path is still
    # the one a measured device takes, and the check draws through both
    add_test(NAME vulkan_headless_mesh_native COMMAND snx-test-vulkan -H --vk-ext-mesh-shader=on --vk-mesh-path=native)
    set_tests_properties(vulkan_headless_mesh_native PROPERTIES TIMEOUT 60
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # a vertex stream whose stride isn't a multiple of its components (check_vertex_restride) both ways, under the
    # validation layer when it is installed: bound as it is with VK_EXT_legacy_vertex_attributes, restrided on the GPU
    # without it (the default run takes the extension where the device has it)
    add_test(NAME vulkan_vertex_restride COMMAND snx-test-vulkan -H --vk-validation=1)
    add_test(NAME vulkan_vertex_restride_off COMMAND snx-test-vulkan -H --vk-validation=1
                                                     --vk-ext-legacy-vertex-attributes=off)
    set_tests_properties(vulkan_vertex_restride vulkan_vertex_restride_off PROPERTIES TIMEOUT 60
        ENVIRONMENT "SNX_TEST_NVN_CASE=vertex_restride;VK_KHRONOS_VALIDATION_REPORT_FLAGS=error"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # each vertex attribute format a float input reads (check_vertex_formats) under the validation layer: through the
    # vertex program's own fetch where the device has it, else the device's vertex input
    add_test(NAME vulkan_vertex_formats COMMAND snx-test-vulkan -H --vk-validation=1)
    set_tests_properties(vulkan_vertex_formats PROPERTIES TIMEOUT 60
        ENVIRONMENT "SNX_TEST_NVN_CASE=vertex_formats;VK_KHRONOS_VALIDATION_REPORT_FLAGS=error"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # the index draws where a draw that samples its target is drawn two times (no fragment interlock), each draw under
    # the pre-draw probe: a stage's textures part is kept there too, and a continuation draw keeps a vertex texture
    add_test(NAME vulkan_index_draws_predraw COMMAND snx-test-vulkan -H --vk-ext-fragment-shader-interlock=off)
    set_tests_properties(vulkan_index_draws_predraw PROPERTIES TIMEOUT 120
        ENVIRONMENT "SNX_TEST_NVN_CASE=index_draws")
    # the mesh draws alone under the validation layer when it is installed, with the mesh and task stages as shader
    # objects where the device draws with them (gpu/vk/shader_objects.c): their stages, flags and binds checked
    add_test(NAME vulkan_mesh_shader_objects COMMAND snx-test-vulkan -H --vk-ext-mesh-shader=on --vk-validation=1)
    add_test(NAME vulkan_mesh_shader_objects_native COMMAND snx-test-vulkan -H --vk-ext-mesh-shader=on
                                                            --vk-mesh-path=native --vk-validation=1)
    set_tests_properties(vulkan_mesh_shader_objects vulkan_mesh_shader_objects_native PROPERTIES TIMEOUT 60
        ENVIRONMENT "SNX_TEST_NVN_CASE=mesh_draws;VK_KHRONOS_VALIDATION_REPORT_FLAGS=error"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR;went through a pipeline")
    # an Ounce fragment program's colour into integer targets (tests/vulkan_ounce_int_targets.inc) under the validation
    # layer when it is installed, which reports a float output in an integer attachment
    add_test(NAME vulkan_ounce_int_targets COMMAND snx-test-vulkan -H --vk-validation=1)
    set_tests_properties(vulkan_ounce_int_targets PROPERTIES TIMEOUT 60
        ENVIRONMENT "SNX_TEST_OUNCE_INT_ONLY=1"
        PASS_REGULAR_EXPRESSION "PASS headless Vulkan Ounce integer targets only"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # a save state of a game whose NVN the runtime runs, saved and loaded through state.c: the frame before the save
    # comes back after the load (tests/vulkan_nvn_savestate.inc). Alone, as the load replaces the guest memory. With
    # new memory filled (jemalloc's junk, under either name of its options' variable, and glibc's MALLOC_PERTURB_):
    # memory a load reads that nothing wrote, as the buffer cache's entry 0, isn't zero by chance
    add_test(NAME vulkan_nvn_savestate COMMAND snx-test-vulkan -H)
    set_tests_properties(vulkan_nvn_savestate PROPERTIES TIMEOUT 60
        ENVIRONMENT "SNX_TEST_NVN_CASE=savestate;MALLOC_CONF=junk:true;JE_MALLOC_CONF=junk:true;MALLOC_PERTURB_=90"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    add_test(NAME vulkan_storage_lookup COMMAND snx-test-vulkan -H --vk-memory=1 --bench-storage-lookup)
    set_tests_properties(vulkan_storage_lookup PROPERTIES TIMEOUT 60
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    if(SNX_TEST_AV1_VECTORS)
        # the native video service's AV1 decoder on AOMedia's test vectors, each picture against the MD5 its list gives
        # (tests/vulkan_video_av1.inc): with Vulkan Video where the device decodes AV1, on the CPU elsewhere, and a
        # monochrome vector that Vulkan Video refuses on any device. The vectors and their lists come from libaom's
        # test data, downloaded once into CPM_SOURCE_CACHE: snx_av1_<name> and snx_av1_<name>_md5 in cpmfile.json, for
        # each name here. Off by default, as the VP9 vectors are (tests/CMakeLists.txt)
        set(snx_av1_vectors
            av1-1-b8-01-size-66x66.ivf av1-1-b8-05-mv.ivf av1-1-b8-23-film_grain-50.ivf
            av1-1-b8-24-monochrome.ivf)
        set(snx_av1_paths "")
        foreach(name IN LISTS snx_av1_vectors)
            string(REGEX REPLACE "^av1-1-|\\.ivf$" "" short "${name}")
            snx_package_file(snx_av1_${short})
            snx_package_file(snx_av1_${short}_md5)
            string(APPEND snx_av1_paths "${snx_av1_${short}_SOURCE_DIR}/${name}\n"
                                        "${snx_av1_${short}_md5_SOURCE_DIR}/${name}.md5\n")
        endforeach()
        file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/vulkan_video_av1.txt" "${snx_av1_paths}")
        add_test(NAME vulkan_video_av1 COMMAND snx-test-vulkan -H)
        set_tests_properties(vulkan_video_av1 PROPERTIES TIMEOUT 60
            ENVIRONMENT "SNX_TEST_AV1_VECTORS=${CMAKE_CURRENT_BINARY_DIR}/vulkan_video_av1.txt"
            FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    endif()
    # 120 as its variants: the aarch64 runner's lavapipe takes 55 to 58 s for it
    set_tests_properties(vulkan_headless PROPERTIES TIMEOUT 120
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # the recording thread's own vk_rec_sync must return: the fatal path of a lost device calls it from that thread, and
    # a wait there waits for the thread that runs it (record.c); and the window's release for the error's screen must
    # return while that thread is stopped in a packet. These need no shaders, so they run on any driver, and a run
    # that hangs fails at the timeout
    add_test(NAME vulkan_recorder COMMAND snx-test-vulkan -H)
    set_tests_properties(vulkan_recorder PROPERTIES TIMEOUT 30 ENVIRONMENT "SNX_TEST_RECORDER_ONLY=1"
        PASS_REGULAR_EXPRESSION "PASS headless Vulkan recorder only")
    # pipeline_records (check_pipeline_records): a pipeline the driver fails on purpose kept whole and made again by the
    # replay, the failure's message naming the record; the PASS line and no line of a failed check
    add_test(NAME vulkan_pipeline_records COMMAND snx-test-vulkan -H
        "--pipeline-records=${CMAKE_CURRENT_BINARY_DIR}/vulkan_pipeline_records")
    set_tests_properties(vulkan_pipeline_records PROPERTIES TIMEOUT 60 ENVIRONMENT "SNX_TEST_PIPELINE_RECORDS_ONLY=1"
        PASS_REGULAR_EXPRESSION "failed a graphics pipeline with VK_ERROR_OUT_OF_DEVICE_MEMORY \\(-2\\): the record is in "
        FAIL_REGULAR_EXPRESSION "vulkan_headless:[0-9]+:;vulkan validation:;pipeline records: ")
    # pipeline_stats' rows of compute pipelines (check_pipeline_stats_compute), where the driver has the statistics
    add_test(NAME vulkan_pipeline_stats COMMAND snx-test-vulkan -H
        "--pipeline-stats=${CMAKE_CURRENT_BINARY_DIR}/vulkan_pipeline_stats.csv")
    set_tests_properties(vulkan_pipeline_stats PROPERTIES TIMEOUT 60 ENVIRONMENT "SNX_TEST_PIPELINE_STATS_ONLY=1"
        SKIP_REGULAR_EXPRESSION "SKIP pipeline stats" FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # the writable storage buffers' check (tests/vulkan_storage_buffer_keep.inc) with guest buffers copied: the default
    # run takes unified memory on an integrated device and on lavapipe, which writes them in guest memory instead of
    # keeping them on the GPU. A run that hangs fails at the timeout
    add_test(NAME vulkan_storage_buffer_keep COMMAND snx-test-vulkan -H --vk-memory=1)
    set_tests_properties(vulkan_storage_buffer_keep PROPERTIES TIMEOUT 60 ENVIRONMENT "SNX_TEST_BUFFER_KEEP_ONLY=1"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # guest memory read with the renderer's lock held on pages the GPU owns bytes of (tests/vulkan_owned_page_reads.inc),
    # with guest buffers copied, as a discrete GPU and Android without host imports have them: the default run takes
    # unified memory on lavapipe, whose reads take other paths. Traps by userfaultfd, and by page protection as Android's
    add_test(NAME vulkan_owned_page_reads COMMAND snx-test-vulkan -H --vk-memory=1)
    add_test(NAME vulkan_owned_page_reads_protection COMMAND snx-test-vulkan -H --vk-memory=1 --memory-traps=1)
    set_tests_properties(vulkan_owned_page_reads vulkan_owned_page_reads_protection PROPERTIES TIMEOUT 60
        ENVIRONMENT "SNX_TEST_NVN_CASE=owned_page_reads" SKIP_REGULAR_EXPRESSION "SKIP owned page reads"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # the targets a release watches and the CPU's first read lands, color and depth (check_rt_watch, check_zt_watch),
    # with guest memory copied as on a discrete GPU: on unified memory they are skipped, as lavapipe's default run takes it
    add_test(NAME vulkan_rt_watch COMMAND snx-test-vulkan -H --vk-memory=1)
    set_tests_properties(vulkan_rt_watch PROPERTIES TIMEOUT 60 ENVIRONMENT "SNX_TEST_RT_WATCH_ONLY=1"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR;watch: needs traps")
    # the barriers at the writer (writer_barriers, gpu/vk/surface.c vk_surf_written_flush) under the validation layer
    # with its synchronization checks, when it is installed: a pass's target, an upload and a storage write, each
    # sampled after (tests/vulkan_draw_memo.inc writer_cases, tests/vulkan_cross_stage_alias.inc check_writer_storage)
    add_test(NAME vulkan_writer_barriers COMMAND snx-test-vulkan -H --vk-validation=1)
    set_tests_properties(vulkan_writer_barriers PROPERTIES TIMEOUT 300
        ENVIRONMENT "SNX_TEST_NVN_CASE=draw_memo;VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    add_test(NAME vulkan_writer_storage COMMAND snx-test-vulkan -H --vk-validation=1)
    set_tests_properties(vulkan_writer_storage PROPERTIES TIMEOUT 120
        ENVIRONMENT "SNX_TEST_NVN_CASE=writer_storage;VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # a buffer-to-texture copy into the level and layer it names (tests/vulkan_dma_named.inc)
    add_test(NAME vulkan_dma_named COMMAND snx-test-vulkan -H --vk-validation=1)
    set_tests_properties(vulkan_dma_named PROPERTIES TIMEOUT 60
        ENVIRONMENT "SNX_TEST_NVN_CASE=dma_named;VK_KHRONOS_VALIDATION_REPORT_FLAGS=error"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # the pool map that Ounce programs read (tests/vulkan_pool_map.inc), the renderer started with the SM86 frontend
    # and the setting on, under the validation layer with its synchronization checks when it is installed
    add_test(NAME vulkan_pool_map COMMAND snx-test-vulkan -H --vk-validation=1 --pool-map=1)
    set_tests_properties(vulkan_pool_map PROPERTIES TIMEOUT 300
        ENVIRONMENT "SNX_TEST_SM86_TABLE=1;SNX_TEST_NVN_CASE=pool_map;VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR" SKIP_REGULAR_EXPRESSION "SKIP pool map")
    # a write log in host memory comes back from its pool clear (tests/vulkan_wlog_clear.inc): the unref clears the
    # windows its readers found, and reads the flags past them
    add_test(NAME vulkan_wlog_clear COMMAND snx-test-vulkan -H)
    set_tests_properties(vulkan_wlog_clear PROPERTIES TIMEOUT 60
        ENVIRONMENT "SNX_TEST_NVN_CASE=wlog_clear" FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # the budget's trim alone (tests/vulkan_trim.inc): a trim that wants more than everything held would take what the
    # other checks hold
    add_test(NAME vulkan_trim COMMAND snx-test-vulkan -H)
    set_tests_properties(vulkan_trim PROPERTIES TIMEOUT 30 ENVIRONMENT "SNX_TEST_TRIM_ONLY=1"
        PASS_REGULAR_EXPRESSION "PASS headless Vulkan trim only" FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # every check again with graphics descriptors in descriptor buffers (gpu/vk/descriptors.c, vk_descriptors_mode),
    # also with guest memory read in place, under the validation layer when it is installed. A device without
    # VK_EXT_descriptor_buffer skips them (77). The layer reports errors only: the targetless-stores check draws with
    # a fragment output and no color target, as the console does, which the layer warns about with sets too
    add_test(NAME vulkan_headless_descriptor_buffers
        COMMAND snx-test-vulkan -H --vk-descriptors-mode=1 --vk-validation=1)
    add_test(NAME vulkan_headless_descriptor_buffers_uma
        COMMAND snx-test-vulkan -H --vk-descriptors-mode=1 --vk-memory=2 --vk-validation=1)
    set_tests_properties(vulkan_headless_descriptor_buffers vulkan_headless_descriptor_buffers_uma PROPERTIES
        TIMEOUT 120 SKIP_RETURN_CODE 77 ENVIRONMENT "VK_KHRONOS_VALIDATION_REPORT_FLAGS=error"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # every check again with the constant buffers in windows of the staging ring on lavapipe, which Automatic leaves
    # out there (gpu/vk/cb_windows.h): its linear rasterizer, which they overrun, off. With descriptor buffers, and
    # with heaps (lavapipe's Automatic), whose sets' addresses go in the push slots the windows leave free. A line that
    # says they are bound one by one fails it
    add_test(NAME vulkan_headless_cb_windows
        COMMAND snx-test-vulkan -H --vk-descriptors-mode=1 --vk-cb-windows=1 --vk-validation=1)
    add_test(NAME vulkan_headless_cb_windows_heaps
        COMMAND snx-test-vulkan -H --vk-descriptors-mode=2 --vk-cb-windows=1 --vk-validation=1)
    set_tests_properties(vulkan_headless_cb_windows vulkan_headless_cb_windows_heaps PROPERTIES TIMEOUT 120
        SKIP_RETURN_CODE 77 ENVIRONMENT "LP_PERF=no_rast_linear;VK_KHRONOS_VALIDATION_REPORT_FLAGS=error"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR;constant buffers bound one by one")
    # every check again with each Maxwell graphics program's constant buffers read by device address, from its stage's
    # table (vk_cb_bda, gpu/vk/render.c cb_table), with descriptor sets and windows' push block. A line that says it is
    # off fails it
    add_test(NAME vulkan_headless_cb_bda
        COMMAND snx-test-vulkan -H --vk-descriptors-mode=0 --vk-cb-windows=1 --vk-cb-bda=1 --vk-validation=1)
    set_tests_properties(vulkan_headless_cb_bda PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77
        ENVIRONMENT "LP_PERF=no_rast_linear;VK_KHRONOS_VALIDATION_REPORT_FLAGS=error"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR;constant buffers by device address: off")
    # the constant buffer slots of draw_slots (gpu/vk/render.c cb_table_slots): the CPU's writes between submissions,
    # the slots a second draw keeps, under validation, and again with draw_state_check, which resolves each kept slot
    # again and compares
    add_test(NAME vulkan_headless_draw_slots COMMAND snx-test-vulkan -H --vk-descriptors-mode=0 --vk-cb-windows=1
        --draw-slots=1 --vk-validation=1)
    add_test(NAME vulkan_headless_draw_slots_uma COMMAND snx-test-vulkan -H --vk-descriptors-mode=0 --vk-cb-windows=1
        --draw-slots=2 --vk-memory=2 --uma-copies=1 --vk-validation=1)
    add_test(NAME vulkan_headless_draw_slots_check COMMAND snx-test-vulkan -H --vk-descriptors-mode=0
        --vk-cb-windows=1 --draw-slots=2 --vk-memory=2 --uma-copies=1 --draw-state-check=1)
    set_tests_properties(vulkan_headless_draw_slots vulkan_headless_draw_slots_uma PROPERTIES TIMEOUT 120
        SKIP_RETURN_CODE 77
        ENVIRONMENT "SNX_TEST_NVN_CASE=cb_slots;LP_PERF=no_rast_linear;VK_KHRONOS_VALIDATION_REPORT_FLAGS=error"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR;SKIP constant buffer slots")
    set_tests_properties(vulkan_headless_draw_slots_uma PROPERTIES FAIL_REGULAR_EXPRESSION
        "vulkan validation:;failed: VK_ERROR;SKIP constant buffer slots;SKIP slot events")
    set_tests_properties(vulkan_headless_draw_slots_check PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77
        ENVIRONMENT "SNX_TEST_NVN_CASE=cb_slots;LP_PERF=no_rast_linear"
        FAIL_REGULAR_EXPRESSION "failed: VK_ERROR;SKIP constant buffer slots;SKIP slot events;draw_state_check=1: a draw")
    # every check again with graphics descriptors in heaps (vk_descriptors_mode=2), which the default, Automatic, takes
    # only on a GPU that shares the system's memory: a discrete GPU runs the default with sets. A device without
    # VK_EXT_descriptor_heap skips it, as the buffers' tests do without VK_EXT_descriptor_buffer
    add_test(NAME vulkan_headless_descriptor_heaps COMMAND snx-test-vulkan -H --vk-descriptors-mode=2)
    set_tests_properties(vulkan_headless_descriptor_heaps PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # the same with draw_state_check=1: each word a stage's table keeps from its last table (memo_get) is found
    # again the full way, and one that differs fails the test
    add_test(NAME vulkan_headless_descriptor_heaps_check COMMAND snx-test-vulkan -H --vk-descriptors-mode=2
        --draw-state-check=1)
    set_tests_properties(vulkan_headless_descriptor_heaps_check PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR;a descriptor kept from the stage's last table")
    # the flags of a pipeline of heaps, its parts and its links (check_heap_pipeline_flags), pipeline_stats' among them
    # where the driver has its statistics, under the validation layer when it is installed: the draw's ask of the
    # pipeline cache compiles nothing, and the statistics are read only of a pipeline made to keep them
    add_test(NAME vulkan_heap_pipeline_flags COMMAND snx-test-vulkan -H --vk-descriptors-mode=2 --vk-validation=1
        "--pipeline-stats=${CMAKE_CURRENT_BINARY_DIR}/vulkan_heap_pipeline_flags.csv")
    set_tests_properties(vulkan_heap_pipeline_flags PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77
        ENVIRONMENT "SNX_TEST_NVN_CASE=heap_pipeline_flags;VK_KHRONOS_VALIDATION_REPORT_FLAGS=error"
        SKIP_REGULAR_EXPRESSION "SKIP descriptor heap pipeline flags"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # the shader objects of a draw of heaps (check_heap_shader_objects) under the validation layer when it is installed:
    # the heaps' flag and each stage's mapping of its set in place of the set layouts, apart from those of sets
    add_test(NAME vulkan_heap_shader_objects COMMAND snx-test-vulkan -H --vk-descriptors-mode=2 --vk-validation=1)
    set_tests_properties(vulkan_heap_shader_objects PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77
        ENVIRONMENT "SNX_TEST_NVN_CASE=heap_shader_objects;VK_KHRONOS_VALIDATION_REPORT_FLAGS=error"
        SKIP_REGULAR_EXPRESSION "SKIP descriptor heap shader objects"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # every check again the Vulkan 1.2 way on a newer device, as a game's .ini with vk_api=1.2 asks (gpu/vk/device.c
    # vk12_extensions): the 1.3 commands by their extensions' names, shaders in SPIR-V 1.5, under the validation layer
    # when it is installed, which takes the instance's 1.2 as the version and flags any 1.3 use left
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/vulkan_headless_vk12.ini" "[Debug]\nvk_api=1.2\n")
    add_test(NAME vulkan_headless_vk12 COMMAND snx-test-vulkan -H
        "--settings-ini=${CMAKE_CURRENT_BINARY_DIR}/vulkan_headless_vk12.ini" --vk-validation=1)
    set_tests_properties(vulkan_headless_vk12 PROPERTIES TIMEOUT 120
        ENVIRONMENT "VK_KHRONOS_VALIDATION_REPORT_FLAGS=error" FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # vk_api=1.1 on a device with more, which runs as auto: the setting takes in only a Vulkan 1.1 device
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/vulkan_headless_vk11.ini" "[Debug]\nvk_api=1.1\n")
    add_test(NAME vulkan_headless_vk11 COMMAND snx-test-vulkan -H
        "--settings-ini=${CMAKE_CURRENT_BINARY_DIR}/vulkan_headless_vk11.ini")
    set_tests_properties(vulkan_headless_vk11 PROPERTIES TIMEOUT 120 FAIL_REGULAR_EXPRESSION "failed: VK_ERROR")
    # every check again on a device made again without VK_EXT_depth_clamp_control and VK_EXT_conditional_rendering,
    # whose commands vk_debug_hide_commands has the check of each extension's commands take as missing (gpu/vk/device.c):
    # each extension off, the log saying the command and the driver (tests/vulkan_hidden_commands.inc). A driver that
    # would have neither on skips (77)
    add_test(NAME vulkan_headless_hidden_commands COMMAND snx-test-vulkan -H
             --vk-debug-hide-commands=vkCmdSetDepthClampRangeEXT,vkCmdBeginConditionalRenderingEXT)
    set_tests_properties(vulkan_headless_hidden_commands PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # what the player gave that does not read stops the game (FATAL), saying the value given and what holds: a
    # vulkan_ban_ignore key the table has not, a hidden command no extension requires, and off for an extension a
    # Vulkan 1.2 device can't run without (common/gpu/vk/device.c, gpu/vk/device.c create_device)
    add_test(NAME vulkan_headless_bad_ban_key COMMAND snx-test-vulkan -H --vulkan-ban-ignore=VK_KHR_present_id3)
    set_tests_properties(vulkan_headless_bad_ban_key PROPERTIES TIMEOUT 60 PASS_REGULAR_EXPRESSION
        "FATAL: settings: vulkan_ban_ignore=VK_KHR_present_id3: VK_KHR_present_id3 is no key of the extension bans. the nearest it has: VK_KHR_present_id2")
    add_test(NAME vulkan_headless_bad_hidden_command COMMAND snx-test-vulkan -H --vk-debug-hide-commands=vkCmdNope)
    set_tests_properties(vulkan_headless_bad_hidden_command PROPERTIES TIMEOUT 60 PASS_REGULAR_EXPRESSION
        "FATAL: settings: vk_debug_hide_commands=vkCmdNope: vkCmdNope is no device command a Vulkan extension requires")
    add_test(NAME vulkan_headless_needed_off COMMAND snx-test-vulkan -H --vk-api=1.2 --vk-khr-synchronization2=off)
    set_tests_properties(vulkan_headless_needed_off PROPERTIES TIMEOUT 60 PASS_REGULAR_EXPRESSION
        "FATAL: settings: vk_khr_synchronization2=off turns off VK_KHR_synchronization2, which ScarletNX can't run without on this device: the device has Vulkan 1.2")
    # every check again with each vertex layout in its pipeline: the default run sets it as dynamic state where the
    # device has VK_EXT_vertex_input_dynamic_state (gpu/vk/vertex_input.c), and both find each draw's own layout
    add_test(NAME vulkan_headless_vertex_input_off COMMAND snx-test-vulkan -H --vertex-input-dynamic-state=off)
    # every check again under the validation layer with graphics pipeline libraries (pipeline_libraries=1, where the
    # device has them) and without them: the parts, their layouts and their dynamic state checked by the layer
    add_test(NAME vulkan_headless_libraries COMMAND snx-test-vulkan -H --pipeline-libraries=1 --vk-validation=1
                                                    --vk-ext-shader-object=off)
    add_test(NAME vulkan_headless_libraries_off COMMAND snx-test-vulkan -H --pipeline-libraries=0 --vk-validation=1
                                                        --vk-ext-shader-object=off)
    set_tests_properties(vulkan_headless_libraries vulkan_headless_libraries_off PROPERTIES TIMEOUT 120
        ENVIRONMENT "VK_KHRONOS_VALIDATION_REPORT_FLAGS=error" FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    set_tests_properties(vulkan_headless_vertex_input_off PROPERTIES TIMEOUT 120
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # every check again with each draw binding the pipeline linked from its parts, never the one made whole, under the
    # validation layer when it is installed (gpu/vk/pipeline.c, VK_EXT_graphics_pipeline_library; a device that
    # doesn't link them skips, 77); and with each pipeline made whole, with the dynamic state the libraries gave
    add_test(NAME vulkan_headless_pipeline_library_linked COMMAND snx-test-vulkan -H --vk-validation=1
                                                                  --vk-ext-shader-object=off)
    add_test(NAME vulkan_headless_pipeline_library_whole COMMAND snx-test-vulkan -H --vk-ext-shader-object=off)
    set_tests_properties(vulkan_headless_pipeline_library_linked PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77
        ENVIRONMENT "SNX_TEST_GPL=linked;VK_KHRONOS_VALIDATION_REPORT_FLAGS=error"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    set_tests_properties(vulkan_headless_pipeline_library_whole PROPERTIES TIMEOUT 120 ENVIRONMENT "SNX_TEST_GPL=whole"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # every check again under the validation layer with each draw's shader objects (gpu/vk/shader_objects.c,
    # VK_EXT_shader_object): their dynamic state and the layout their sets are bound with checked by the layer. A device
    # that draws through pipelines, for any reason its log line gives, skips. The pipeline tests above turn them off, so that they still test pipelines
    add_test(NAME vulkan_headless_shader_objects COMMAND snx-test-vulkan -H --vk-validation=1)
    set_tests_properties(vulkan_headless_shader_objects PROPERTIES TIMEOUT 120
        ENVIRONMENT "VK_KHRONOS_VALIDATION_REPORT_FLAGS=error"
        SKIP_REGULAR_EXPRESSION "draws go through pipelines:"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR;refused a shader object")
    # a vk_gpu_profile pool smaller than asked for, which a driver gave (check_gpuprof_small_pool)
    add_test(NAME vulkan_gpuprof_pool COMMAND snx-test-vulkan -H --vk-gpu-profile=1 --vk-validation=1)
    set_tests_properties(vulkan_gpuprof_pool PROPERTIES TIMEOUT 60
        ENVIRONMENT "SNX_TEST_GPUPROF_POOL_ONLY=1;VK_KHRONOS_VALIDATION_REPORT_FLAGS=error"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # the on-screen layer's pass (gpu/vk/ui.c, tests/vulkan_ui.inc) under the validation layer when it is installed:
    # quads as instances, sampled in texels, and the device's buffer given only the quads that changed
    add_test(NAME vulkan_ui COMMAND snx-test-vulkan -H --vk-validation=1)
    set_tests_properties(vulkan_ui PROPERTIES TIMEOUT 60
        ENVIRONMENT "SNX_TEST_UI_ONLY=1;VK_KHRONOS_VALIDATION_REPORT_FLAGS=error"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # the window's upscaler and anti-aliasing, recorded between the recording thread's commands
    add_test(NAME vulkan_present_effects COMMAND snx-test-vulkan -H --vk_validation=1)
    set_tests_properties(vulkan_present_effects PROPERTIES TIMEOUT 60
        ENVIRONMENT "SNX_TEST_PRESENT_EFFECTS_ONLY=1;VK_KHRONOS_VALIDATION_REPORT_FLAGS=error"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # the texture arrays of 32 elements a device that binds 128 samplers a stage gets (PanVK on Bifrost;
    # gpu/vk/texture_arrays.h), under the validation layer: their layouts, pools and the draws that index them
    add_test(NAME vulkan_texture_arrays COMMAND snx-test-vulkan -H --vk-validation=1)
    set_tests_properties(vulkan_texture_arrays PROPERTIES TIMEOUT 60
        ENVIRONMENT "SNX_TEST_TEX_ARRAY=32;VK_KHRONOS_VALIDATION_REPORT_FLAGS=error"
        PASS_REGULAR_EXPRESSION "PASS headless Vulkan texture arrays of 32"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # every check again with guest memory read in place where the device can import it (gpu/vk/uma.c)
    add_test(NAME vulkan_headless_uma COMMAND snx-test-vulkan -H --vk-memory=2)
    set_tests_properties(vulkan_headless_uma PROPERTIES TIMEOUT 120
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # every check again with the guest memory that draws read kept by page in sparse buffers, and what draws write to
    # guest memory kept there too (gpu/vk/pagespace.c). A device without sparse buffers or write tracking runs the
    # checks as before
    add_test(NAME vulkan_headless_pages COMMAND snx-test-vulkan -H --vk-buffer-pages=2 --vk-memory=1)
    set_tests_properties(vulkan_headless_pages PROPERTIES TIMEOUT 180
        FAIL_REGULAR_EXPRESSION "failed: VK_ERROR")
    # every check again with the page cache's bytes in slabs, its way on a device without sparse buffers
    # (gpu/vk/pagespace.c's slab_join), forced where the device has them
    add_test(NAME vulkan_headless_slabs COMMAND snx-test-vulkan -H --vk-buffer-pages=1 --vk-buffer-slabs=1 --vk-memory=1)
    set_tests_properties(vulkan_headless_slabs PROPERTIES TIMEOUT 180
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # every check again with the bytes that work recorded at once reads in the frame's rings, as before the stream
    # (gpu/vk/cmd.c's vk_stream_upload)
    add_test(NAME vulkan_headless_frame_rings COMMAND snx-test-vulkan -H --vk-stream-ring=0)
    set_tests_properties(vulkan_headless_frame_rings PROPERTIES TIMEOUT 180
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # and with guest memory kept by the range each draw asks for, as with the page cache off
    add_test(NAME vulkan_headless_ranges COMMAND snx-test-vulkan -H --vk-buffer-pages=0 --vk-memory=1)
    set_tests_properties(vulkan_headless_ranges PROPERTIES TIMEOUT 180
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # every check again with the rings that the CPU fills in cached host memory (vk_stage_memory, cmd.c's chunk_new),
    # which is the default only on Intel's Mesa driver
    add_test(NAME vulkan_headless_stage_cached COMMAND snx-test-vulkan -H --vk-stage-memory=2)
    set_tests_properties(vulkan_headless_stage_cached PROPERTIES TIMEOUT 180
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # every check again with the write tracking by page protection and its hot pages (write_tracking_hot_pages): each
    # render target's baseline cools its pages, or its write-back keeps the CPU's old bytes over its pixels
    add_test(NAME vulkan_headless_hot COMMAND snx-test-vulkan -H --write-tracking=1 --write-tracking-hot-pages=1)
    set_tests_properties(vulkan_headless_hot PROPERTIES TIMEOUT 120
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # every check again with draw_state_check=1: a kept state that differs when it is made again fails it, and so does
    # a read past the count a draw has of its buffers or images, which hold a pattern there (draw_storage_read)
    add_test(NAME vulkan_headless_draw_state_check COMMAND snx-test-vulkan -H --draw-state-check=1)
    set_tests_properties(vulkan_headless_draw_state_check PROPERTIES TIMEOUT 180
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR;draw_state_check=1: a draw that kept")
    # the checks of guest memory read in place again with the write tracking by page protection: the driver takes an
    # import's pages for writing, and amdgpu refuses those a scan left protected (VK_ERROR_INVALID_EXTERNAL_HANDLE)
    add_test(NAME vulkan_uma_hot
        COMMAND snx-test-vulkan -H --vk-memory=2 --write-tracking=1 --write-tracking-hot-pages=1)
    set_tests_properties(vulkan_uma_hot PROPERTIES TIMEOUT 60 ENVIRONMENT "SNX_TEST_UMA_ONLY=1"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # a dma-buf region (udmabuf) keeps the GPU's pages while the CPU's mapping is trapped, the ground of the watch
        # over one in docs/dev/draw-cost.md's item 8: uma_copies=2 takes the dma-buf way on any discrete GPU, and the
        # check skips where the device or the kernel has none
        add_test(NAME vulkan_uma_region_dmabuf_trap COMMAND snx-test-vulkan -H --uma-copies=2)
        set_tests_properties(vulkan_uma_region_dmabuf_trap PROPERTIES TIMEOUT 60 ENVIRONMENT "SNX_TEST_UMA_ONLY=region_dmabuf_trap"
            FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
        # the watch itself: a render target there is watched at a release, not published, and the CPU's read publishes
        # it in place
        add_test(NAME vulkan_uma_region_watch COMMAND snx-test-vulkan -H --uma-copies=2)
        set_tests_properties(vulkan_uma_region_watch PROPERTIES TIMEOUT 60 ENVIRONMENT "SNX_TEST_UMA_ONLY=region_watch"
            FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
        # a region let go, idle and dead, while a watch is on its pages: the move back copies no trapped page
        add_test(NAME vulkan_uma_region_letgo COMMAND snx-test-vulkan -H --uma-copies=2)
        set_tests_properties(vulkan_uma_region_letgo PROPERTIES TIMEOUT 60 ENVIRONMENT "SNX_TEST_UMA_ONLY=region_letgo"
            FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
        # a region dead under a watch: a bind meanwhile publishes nothing, reads stay current, the present lets it go
        add_test(NAME vulkan_uma_region_dead_bind COMMAND snx-test-vulkan -H --uma-copies=2)
        set_tests_properties(vulkan_uma_region_dead_bind PROPERTIES TIMEOUT 60
            ENVIRONMENT "SNX_TEST_UMA_ONLY=region_dead_bind"
            FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
        # what comes after the watch: a target drawn over it again keeps its drawing in memory and in its image, and the
        # write tracking finds what the CPU wrote to its pages and nothing else; an engine's result over it waits for
        # nothing
        # a full table of imports lets go of the oldest one that no watch traps (gpu/vk/uma.c imp_get)
        add_test(NAME vulkan_uma_region_table COMMAND snx-test-vulkan -H --uma-copies=2)
        set_tests_properties(vulkan_uma_region_table PROPERTIES TIMEOUT 60 ENVIRONMENT "SNX_TEST_UMA_ONLY=region_table"
            FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
        # a region over a view's source takes the pool's pages where they are (gpu/vk/uma.c region_make): a write
        # through the view is found and read at the source, the GPU's write there is read through the view, and the
        # view's end puts the source's pages back with it
        add_test(NAME vulkan_uma_region_view COMMAND snx-test-vulkan -H --uma-copies=2)
        set_tests_properties(vulkan_uma_region_view PROPERTIES TIMEOUT 60 ENVIRONMENT "SNX_TEST_UMA_ONLY=region_view"
            FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
        # a region that the host has no room to move back stays with its pages (gpu/vk/uma.c imp_let_go)
        add_test(NAME vulkan_uma_region_stays COMMAND snx-test-vulkan -H --uma-copies=2)
        set_tests_properties(vulkan_uma_region_stays PROPERTIES TIMEOUT 60 ENVIRONMENT "SNX_TEST_UMA_ONLY=region_stays"
            FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
        foreach(snx_watch frames writes engine)
            add_test(NAME vulkan_uma_region_watch_${snx_watch} COMMAND snx-test-vulkan -H --uma-copies=2)
            set_tests_properties(vulkan_uma_region_watch_${snx_watch} PROPERTIES TIMEOUT 60
                ENVIRONMENT "SNX_TEST_UMA_ONLY=region_watch_${snx_watch}"
                FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
        endforeach()
    endif()
    # the write tracking's contract alone (tests/vulkan_write_tracking.inc), with each way the host tracks: its own
    # (userfaultfd on Linux), page protection and the fault handler for the tracking and the traps (macOS, FreeBSD,
    # Android, older Linux), without and with its hot pages (write_tracking_hot_pages 0 and 1), unified memory's reads
    # in place, and none (the caches compare contents: the cases that need the tracking skip, the others check the
    # comparisons)
    add_test(NAME vulkan_write_tracking COMMAND snx-test-vulkan -H)
    add_test(NAME vulkan_write_tracking_protection
        COMMAND snx-test-vulkan -H --write-tracking=1 --memory-traps=1 --write-tracking-hot-pages=0)
    add_test(NAME vulkan_write_tracking_hot
        COMMAND snx-test-vulkan -H --write-tracking=1 --memory-traps=1 --write-tracking-hot-pages=1)
    add_test(NAME vulkan_write_tracking_uma COMMAND snx-test-vulkan -H --vk-memory=2)
    add_test(NAME vulkan_write_tracking_off COMMAND snx-test-vulkan -H --write-tracking=2)
    set_tests_properties(vulkan_write_tracking vulkan_write_tracking_protection vulkan_write_tracking_hot
        vulkan_write_tracking_uma vulkan_write_tracking_off PROPERTIES
        TIMEOUT 120 ENVIRONMENT "SNX_TEST_WW_ONLY=1" FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # a texture's changes loaded a block at a time (tests/vulkan_tex_partial.inc), apart from vulkan_headless: with
    # each way the host tracks writes, and without write tracking, where they load the whole texture. The ASTC cases,
    # which lavapipe decodes and encodes as BC7 in software, run with the host's own tracking, as long as astc_vulkan
    add_test(NAME vulkan_tex_partial COMMAND snx-test-vulkan -H)
    add_test(NAME vulkan_tex_partial_protection
        COMMAND snx-test-vulkan -H --write-tracking=1 --memory-traps=1 --write-tracking-hot-pages=0)
    add_test(NAME vulkan_tex_partial_untracked COMMAND snx-test-vulkan -H --write-tracking=2)
    set_tests_properties(vulkan_tex_partial PROPERTIES TIMEOUT 300 ENVIRONMENT "SNX_TEST_TEX_PARTIAL_ONLY=1"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    set_tests_properties(vulkan_tex_partial_protection vulkan_tex_partial_untracked PROPERTIES
        TIMEOUT 120 ENVIRONMENT "SNX_TEST_TEX_PARTIAL_ONLY=no-astc"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # an argument the test doesn't take stops it, named, before any device is made; the setting before it, as
    # the runtime takes it, goes through
    add_test(NAME vulkan_headless_options COMMAND snx-test-vulkan -H --memory-traps=2 --memory_trap=2)
    set_tests_properties(vulkan_headless_options PROPERTIES TIMEOUT 10
        PASS_REGULAR_EXPRESSION "--memory_trap=2 is not an option it takes")
    # VIC only, under the validation layer when it is installed: its job binds the same buffer as a uniform and a
    # storage buffer, which the layer checks against the buffer's usage flags (VUID-VkWriteDescriptorSet-
    # descriptorType-00330). Without the layer this is VIC's own checks again.
    add_test(NAME vulkan_headless_vic_validation COMMAND snx-test-vulkan -H --vk-validation=1)
    set_tests_properties(vulkan_headless_vic_validation PROPERTIES TIMEOUT 60
        ENVIRONMENT "SNX_TEST_VIC_ONLY=1"
        FAIL_REGULAR_EXPRESSION "vulkan validation:;failed: VK_ERROR")
    # the ASTC upload against the CPU decoder, block linear moves on the GPU against bl_offset's layout and texture
    # conversions (the blits between pixel formats too) against the CPU's, with the
    # backend's own frames, staging and allocations and the SPIR-V
    # the build makes (the file snx_glsl_spirv generated for snx_vk above). Again under a 4 MiB allocation cap, so
    # images in pieces are tested too. `snx-test-astc-vulkan --large` decodes two 512 MiB textures (minutes on lavapipe)
    # cmd.c records the frame's commands through record.c's thread, with the platform's threads and locks
    if(WIN32)
        set(snx_astc_plat runtime/platform/plat_win32.c runtime/platform/plat_sdl.c)
    else()
        set(snx_astc_plat runtime/platform/plat_posix.c runtime/platform/plat_sdl.c)
    endif()
    # support/fatal_kind.c: cmd.c's and astc.c's stops with a kind of error, through the test's own fatal
    add_executable(snx-test-astc-vulkan "${PROJECT_SOURCE_DIR}/tests/astc_vulkan.c" "${PROJECT_SOURCE_DIR}/tests/tracy_stubs.c"
        "${PROJECT_SOURCE_DIR}/tests/support/fatal_kind.c"
        "${PROJECT_SOURCE_DIR}/tests/support/astc.c" gpu/vk/astc.c gpu/vk/bc7_cache.c gpu/vk/bc7_choices.c
        gpu/vk/blocklinear.c gpu/texture/blocklinear.c gpu/vk/texconv.c "${PROJECT_SOURCE_DIR}/tests/support/etc2.c"
        "${PROJECT_SOURCE_DIR}/tests/support/bcn.c"
        gpu/vk/cmd.c gpu/vk/descriptors.c gpu/vk/descriptor_heaps.c gpu/vk/descriptor_objects.c
        gpu/vk/memory.c gpu/vk/ledger.c gpu/vk/resource_stats.c gpu/vk/record.c gpu/vk/checkpoints.c gpu/vk/devmem.c gpu/vk/space.c ${snx_astc_plat} "${volk_SOURCE_DIR}/volk.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/astc_spv.c" "${PROJECT_BINARY_DIR}/generated/spirv/blocklinear_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/blocklinear_runs_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/texconv_spv.c" "${PROJECT_BINARY_DIR}/generated/spirv/texconv_etc2_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/texconv_convert_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/texconv_nv12_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/texconv_astc_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/texconv_astc_b_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/texconv_astc_c_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/texconv_astc_arm_b_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/texconv_astc_arm_c_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/texconv_astc_arm_b_dot_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/texconv_astc_arm_c_dot_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/texconv_astc_qcom_b_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/texconv_astc_qcom_c_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/texconv_astc_qcom_b_dot_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/texconv_astc_qcom_c_dot_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/texconv_etc2_dot_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/astc_bc7_a_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/astc_bc7_b_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/astc_bc7_fast_a_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/astc_bc7_fast_b_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/astc_bc7_mode6_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/astc_bc7_quick_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/astc_bc7_a_dot_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/astc_bc7_b_dot_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/astc_bc7_fast_a_dot_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/astc_bc7_fast_b_dot_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/astc_bc7_mode6_dot_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/astc_bc7_quick_dot_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/astc_bc1_spv.c" "${PROJECT_BINARY_DIR}/generated/spirv/astc_bc4_spv.c"
        "${PROJECT_BINARY_DIR}/generated/spirv/astc_bc5_spv.c" "${PROJECT_BINARY_DIR}/generated/spirv/astc_kind_spv.c"
        "${PROJECT_SOURCE_DIR}/tests/glsl/bc7_cpu.cpp" "${PROJECT_SOURCE_DIR}/tests/glsl/astc_bc7_cpu.cpp"
        "${PROJECT_SOURCE_DIR}/tests/glsl/astc_bcn_cpu.cpp"
        "${PROJECT_SOURCE_DIR}/tests/glsl/bcn_etc2_cpu.cpp" "${PROJECT_SOURCE_DIR}/tests/glsl/bcn_astc_cpu.cpp"
        "${PROJECT_SOURCE_DIR}/tests/glsl/astc_vendor_cpu.cpp" "${PROJECT_SOURCE_DIR}/tests/glsl/blit_convert_cpu.cpp")
    target_include_directories(snx-test-astc-vulkan PRIVATE "${PROJECT_SOURCE_DIR}/tests/glsl")
    # snx_settings_runtime: the settings the renderer reads
    target_link_libraries(snx-test-astc-vulkan PRIVATE snx_nx_flags snx_settings_runtime scarletnx-filesystem snx_xxhash
                                                      snx_vk_common Threads::Threads SDL3::SDL3 ${CMAKE_DL_LIBS})
    if(WIN32)
        target_link_libraries(snx-test-astc-vulkan PRIVATE powrprof)
    endif()
    if(APPLE AND NOT IOS) # plat_posix.c's power source: IOKit's notifications on CoreFoundation's run loop
        target_link_libraries(snx-test-astc-vulkan PRIVATE "-framework IOKit" "-framework CoreFoundation")
    endif()
    set_target_properties(snx-test-astc-vulkan PROPERTIES LINKER_LANGUAGE CXX)
    add_test(NAME astc_vulkan COMMAND snx-test-astc-vulkan)
    add_test(NAME astc_vulkan_pieces COMMAND snx-test-astc-vulkan --vk_max_allocation_mb=4)
    add_test(NAME astc_vulkan_upload_wait COMMAND snx-test-astc-vulkan --upload-wait)
    add_test(NAME astc_vulkan_upload_retire COMMAND snx-test-astc-vulkan --upload-retire)
    set_tests_properties(astc_vulkan_upload_wait astc_vulkan_upload_retire PROPERTIES SKIP_RETURN_CODE 77)
    # pieces, and then the line the program prints only once every comparison passed: a pass expression alone
    # passes the test whatever the exit code
    set_tests_properties(astc_vulkan_pieces PROPERTIES PASS_REGULAR_EXPRESSION
                         "memory in pieces.*All ASTC Vulkan comparisons passed")
    set_tests_properties(astc_vulkan astc_vulkan_pieces astc_vulkan_upload_wait astc_vulkan_upload_retire
        PROPERTIES TIMEOUT 300)
    # the BCn to ASTC transcoder alone with packed dot products, which a device runs where it says it has an instruction
    # for them (lavapipe says not, and has them): every vendor's builds of its later passes that take them
    add_test(NAME astc_vulkan_encode_dot COMMAND snx-test-astc-vulkan --astc-encode)
    # every comparison again with the uploads on the ASTC stream, the compute queue's (gpu/vk/astc.c), where the device
    # has a second queue for compute: its images and staging shared by both queues, the graphics submissions waiting
    # for it
    add_test(NAME astc_vulkan_stream COMMAND snx-test-astc-vulkan --stream)
    # and under a 4 MiB allocation cap, where the images in pieces stay on the graphics queue
    add_test(NAME astc_vulkan_stream_pieces COMMAND snx-test-astc-vulkan --stream --vk_max_allocation_mb=4)
    set_tests_properties(astc_vulkan_stream astc_vulkan_stream_pieces PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77)
    set_tests_properties(astc_vulkan_encode_dot PROPERTIES TIMEOUT 120 ENVIRONMENT "SNX_TEST_BC7_DOT=1"
        SKIP_RETURN_CODE 77 PASS_REGULAR_EXPRESSION "BC7 encoder: packed dot products.*by each vendor's encoder")
    # the same under the validation layer's synchronization checks, whose hazards a driver that runs commands
    # abreast shows as wrong results (skipped where the layer isn't installed)
    add_test(NAME astc_vulkan_sync COMMAND snx-test-astc-vulkan)
    set_tests_properties(astc_vulkan_sync PROPERTIES
        ENVIRONMENT "VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation;VK_LAYER_VALIDATE_SYNC=1"
        SKIP_RETURN_CODE 77 TIMEOUT 600)
endif()
if(BUILD_TESTING)
    snx_sanitizer_path() # tests/CMakeLists.txt: this folder's tests
endif()
