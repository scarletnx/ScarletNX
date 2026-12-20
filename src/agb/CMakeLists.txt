# SPDX-License-Identifier: MPL-2.0
# Copyright 2026 the mGBA contributors
# Copyright 2026 the ScarletNX contributors
# The AGB (Game Boy Advance) board runtime: the board emulation scarletnx-agb runs GBA ROMs on. The board
# library is independent of the NX and GNU ABI runtimes; the executable is its system type entry point.
#
#   scarletnx-agb-runtime   the board: cartridge, memory map, devices, and the AOT recompiler
#   snx_agb_program         the runner: the board in a window, and its command line, which scarletnx runs as
#                           scarletnx-agb (src/multicall)

# The ARM and Thumb recompiler of src/common/cpu/arm, the same one the other system types use.
if(NOT TARGET snx_arm_decode)
    add_subdirectory("${PROJECT_SOURCE_DIR}/src/common/cpu/arm" agb-arm-backend)
endif()

add_library(scarletnx-agb STATIC board/board.c board/memory.c board/dma.c board/timers.c board/save.c board/gpio.c
                                 board/mobile.c
                                 cartridge/cartridge.c bios/bios.c bios/bios_time.c ppu/ppu.c apu/apu.c cpu/memmap.c cpu/recomp.c
                                 cpu/cpu.c cpu/timing.c)
set_target_properties(scarletnx-agb PROPERTIES OUTPUT_NAME scarletnx-agb-runtime C_STANDARD 23 C_STANDARD_REQUIRED ON)
# The recompiler (snx_recompiler_jit, which the Switch driver's tree, the GNU ABI runtime's or the top level
# configures): the module's objects and their helpers (armlib.c) linked by its linker, and the blocks a run reaches
# compiled in this process by its executor (exec.c), as the 3DS and the Vita do
target_link_libraries(scarletnx-agb PUBLIC scarletnx-common snx_arm_decode snx_arm_rt snx_recompiler_jit)
# the Mobile Adapter GB on the link port (board/mobile.c): libmobile, its sockets on the emulated network stack
target_link_libraries(scarletnx-agb PRIVATE snx_libmobile scarletnx-net)
target_compile_options(scarletnx-agb PRIVATE -Wall -Wextra -Werror)

# the runner: the board in a window, with sound and the keypad (runtime/host.c), SDL here and never in the board. Its
# command line goes beside every GBA game (recompiled/<name>/<name>, its .ini saying system=gba), and reads the
# settings it takes by their names on a command line (snx_settings' settings_arg)
add_library(snx_agb_program STATIC runtime/host.c runtime/main.c runtime/vk.c runtime/state.c "${volk_SOURCE_DIR}/volk.c")
target_link_libraries(snx_agb_program PUBLIC scarletnx-agb SDL3::SDL3 snx_window_icon snx_pad_sdl snx_build_info
                      snx_settings snx_notice snx_vpad_sdl snx_vpad_consoles)
target_link_libraries(snx_agb_program PUBLIC snx_state_file) # the save states (runtime/state.c), the Switch's file
# the window through Vulkan (runtime/vk.c), as the other consoles' windows; volk's loader compiled here, as every
# frontend does. snx_settings_runtime: the vk_ext_* table (g_vk_extension_settings) its device takes
target_link_libraries(snx_agb_program PUBLIC snx_vk_common snx_vk_renderdoc snx_menu Vulkan::Headers snx_settings_runtime)
target_include_directories(snx_agb_program PUBLIC "${volk_SOURCE_DIR}")
set_source_files_properties("${volk_SOURCE_DIR}/volk.c" PROPERTIES COMPILE_OPTIONS "${snx_third_party_flags}")
set_target_properties(snx_agb_program PROPERTIES C_STANDARD 23 C_STANDARD_REQUIRED ON)
include("${PROJECT_SOURCE_DIR}/tests/cmake/agb.cmake") # its tests
# a stop noted for the error's panel, which the program shows once this driver returned (error_kind.h)
target_link_libraries(snx_agb_program PUBLIC snx_error)
