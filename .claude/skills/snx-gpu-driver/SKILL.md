---
name: snx-gpu-driver
description: Build the KosmicKrisp driver, deploy it into a game folder, and diagnose a refusal or a device lost. Use it when you change the Metal driver on an Apple platform. Use it when a driver refuses a shader module. Use it when the GPU fails, or when a driver feature needs measurement against the emulated path.
---

# Work on the graphics driver

## Scope

This skill covers the Metal path: **macOS on Apple Silicon** and **iOS/iPadOS**. KosmicKrisp is a Mesa driver for
Apple's GPU family, so it runs on those hosts only.

It does not cover these hosts:

- **Linux**, Linux on an Intel Mac and Linux on Apple Silicon (Asahi). Those use a native Vulkan driver from
  Mesa (radv, anv, agx) and have no Metal layer. Do not deploy a dylib there, and do not expect Metal diagnostics.
- **An Intel Mac that runs macOS.** Metal exists, but Apple's GPU family and this driver's assumptions do not apply.

The hardware-codec rule below follows the same boundary: VideoToolbox on Apple platforms, and the platform's own
decoder (VA-API or V4L2) on Linux.

The driver is KosmicKrisp, a Mesa driver that implements Vulkan on Metal. The fork is outside the ScarletNX
repository.

## Build
```sh
cd ~/Projects/Emulation/mesa
export PATH="/opt/homebrew/opt/llvm/bin:$PATH"   # meson configured with llvm-ar; it is not on PATH by default
ninja -C build-kk
```
A build without that PATH fails at the archive step with `llvm-ar: command not found`. The object files still build, so
the failure looks unrelated.

## Deploy
Two copies exist. A game folder has its own driver, and `build/macos` in the ScarletNX tree has another. A stale copy
makes an instrumentation change look inert.
```sh
G="$HOME/Library/Application Support/scarletnx/recompiled/<id>"
cp build-kk/src/kosmickrisp/vulkan/libvulkan_kosmickrisp.dylib "$G/libvulkan_kosmickrisp.dylib"
```
Run a game from its own folder, not from the ScarletNX build folder. The build folder's ICD is often stale, and the
runtime then stops with `VK_ERROR_INCOMPATIBLE_DRIVER`.

## After a runtime build, the shader cache is cold
A rebuilt runtime makes the game's shader cache cold. The first run then spends minutes on pipeline compiles.
Cached pipelines cost 1.3 to 1.7 seconds each in this tree, and fresh ones up to 10 seconds. Do not read a low
frame rate in that window as a regression.

## Dump and validate a module the driver refused
The shared layer has a dump on the pipeline path. Set `MESA_KK_DUMP_SPIRV` to a folder.
It writes each module that `spirv_to_nir` refused, named `pipeline-fail-NNN.spv`, and logs the stage and the entry
point. Then:
```sh
SDK=~/VulkanSDK/1.4.363.0/macOS/bin
"$SDK/spirv-val" /tmp/kk-spv/pipeline-fail-000.spv
"$SDK/spirv-dis" /tmp/kk-spv/pipeline-fail-000.spv | head -40
```
An invalid module is the runtime's bug, not the driver's. A valid module that the driver refuses is a driver bug.

## Separate a device lost from a heap problem
Read these lines in order. They answer most losses without more work.
- `submission N took X ms, N encoders, N barriers`: one submission held the GPU too long.
- `command queue error`: the platform refused or timed out the queue.
- `device lost: heap 0 in use A of B MiB`: a heap near its budget points at memory, a heap at a third does not.
- `vk_sub_report`: the last submissions with their draw, dispatch and pass counts, and the host stack.

## Measure
Run the same route with and without the change. Keep the save, the script and the driver the same.
Take the frame rate from the `perf:` lines, and the draws from the `draws, N skipped` lines.
Report the share of five-second windows at or above the target, not only the best window.

## Rules
- A driver must refuse what the specification forbids. Fix the caller.
- Advertise a new extension only behind the experimental flag until its pipeline path exists.
- Do not build while a game runs. The two share the GPU, and every number is wrong.

## Hardware codecs

Use the hardware unit when the host has one. On macOS, video decode and encode go through VideoToolbox
(`VTDecompressionSession` and `VTCompressionSession`), not through a software codec. The same rule holds for every
conversion with a hardware path: the GPU's compute, the VideoToolbox blocks, and the media engines of the host.

- Check the host first. Ask VideoToolbox whether it supports the codec, the profile and the pixel format.
- Keep one software fallback, for a codec or format that hardware refuses. Log which path ran, once.
- Never let a software path be the default when hardware exists. The frame cost is the reason this project exists.
- A software path that stays needs a measurement that names its share of a frame. Record the measurement beside it.

Today `src/nx/gpu/video/nvdec.c` decodes H.264, VP8 and VP9 with FFmpeg's libavcodec on the CPU. On macOS that is a
VideoToolbox candidate. `vic.c` composes on the GPU already.

## Tools to reach for

- **Vulkan validation**: search for `VkLayer_khronos_validation.json` under `/usr/local/share/vulkan`,
  `/opt/homebrew/share/vulkan` and `$HOME/VulkanSDK`, then run with `VK_LAYER_PATH=<that directory>
  VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation` and `--vk_validation=1`. If the layer is absent, ask the owner to
  install the Vulkan SDK and say why. A validation message names the call and the VUID. This driver needs it, because
  its failures are usually a rule the application broke.
- **Metal API validation**: `MTL_DEBUG_LAYER=1 MTL_DEBUG_LAYER_ERROR_MODE=nslog` (modes: ignore, assert, nslog, oslog,
  exception). Any other value aborts inside Metal). Read it with `log stream`.
- **Metal shader validation**: `MTL_SHADER_VALIDATION=1 MTL_SHADER_VALIDATION_REPORT_TO_STDERR=1`.
- **GPU timeline**: `xctrace record --template 'Metal System Trace' --launch -- ./<game> ...`, then `open -a Instruments`.
  `xctrace list templates` shows what the host has.
- **Offline shader check**: `xcrun metal -x metal -std=metal3.0 -c file.msl`, `spirv-val` for the SPIR-V. Both come with
  the Xcode command line tools and the Vulkan SDK. If either is absent, ask the owner to install it and say why.
