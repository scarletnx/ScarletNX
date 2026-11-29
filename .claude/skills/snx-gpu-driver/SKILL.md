---
name: snx-gpu-driver
description: "Cover the boundary between the runtime and a GPU driver. It gives the drivers of each host, the way that the runtime picks one, and the build of a driver that the runtime carries. It also gives the layer that owns a refused shader or a lost device. Use it when a driver refuses a shader module, or when it loses the device. Use it when a host has more than one driver and a fault moves between them. Use it before you build or deploy a driver that the runtime carries."
---

# Work at the driver boundary

The runtime writes Vulkan calls. A driver of the host implements them. The drivers are not in this repository. The one
exception is KosmicKrisp, which the project keeps in a Mesa fork (`scarletnx/mesa`).

Most hosts have more than one driver. The host has its own, the runtime can carry one, a player can add a package, and
a test can use a software driver. This skill covers the choice between them and the layer that owns a fault.

This skill does not cover the runtime's own Vulkan code. A defect there is a question for `snx-vulkan-expert`. On
Apple hardware the host API is Metal, which is the subject of `snx-metal-expert`.

## The drivers of each host

| Host | The drivers |
| --- | --- |
| Windows | The vendor driver of the GPU: AMD, NVIDIA or Intel. |
| Linux | Mesa's driver for the GPU (`radv`, `anv`, `agx`, `panvk`), or the NVIDIA driver. `lavapipe` is a software driver for a test. |
| macOS | KosmicKrisp, which is experimental, or MoltenVK. The two go over Metal. |
| iOS | MoltenVK, which the app links. The system loads no Vulkan driver from a file. |
| Android | The system's driver, or a driver package in place of it: Turnip for an Adreno, PanVK for a Mali, RADV's port for an Xclipse. |

`docs/layers/gpu/driver-quirks.md` gives what each driver gets wrong, what the renderer does about it, and the ban
table that holds it. Read that page before you call a behaviour a driver defect.

## The way that the runtime picks a driver

- The `vulkan_driver` setting (`auto`, `moltenvk` or `kosmickrisp`) selects the driver on macOS. `docs/user/settings.md`
  gives the details.
- The `gpu_driver` setting selects a driver package on Android. The launcher's **GPU Drivers** page adds a zip to
  `gpu_drivers/` of the data folder. The zip holds `meta.json` and the driver's libraries, in libadrenotools' format.
  The runtime loads one in a linker namespace of its own (`src/common/gpu/vk/gpu_driver_android.c`). A package loads
  on Android 9 or later, on arm64, with an Adreno, a Mali or an Xclipse GPU.
- The Vita runtime takes the same setting (`--gpu-driver=`), through the same loader. A driver without
  `VK_EXT_external_memory_host` makes it copy guest memory, which is slower.
- `VK_DRIVER_FILES` or `VK_ICD_FILENAMES` names an ICD, and any host takes it. The runtime loads that ICD before the
  others.
- `SDL_VULKAN_LIBRARY` names the Vulkan library itself. `vulkan_driver=auto` leaves that library alone, and a
  checkout's test uses this variable.
- A host can also run another installed driver with no setting at all. A package can replace the system's driver, and
  a second ICD can sit beside it. `lavapipe` is a software driver for a test.
- The first `vulkan:` line of the log gives the driver that runs, and the reason. Read that line first.
- `VK_LOADER_DEBUG=driver,layer` shows the ICD files that the loader read, and the layer that it loaded.

## The layer that owns the fault

Run one build, one save and one script on two drivers. That comparison decides the owner:

- One driver draws and the other refuses or faults: the runtime and the game are sound enough, and the driver is the
  suspect.
- Both drivers fail in the same way: read the runtime first.
- The host has one driver only: use `--vk_validation=1` and the validation layer. It names the call and the rule.

A driver must refuse what the Vulkan specification forbids. Do not accept a module to make a game run. A refusal
usually names a caller bug.

## A refused shader module

1. Run with `--vk_validation=1` and the validation layer. The Vulkan SDK installs the layer. If it is absent, ask the
   owner to install the SDK, and give the reason. Do not install it yourself.
2. Take the module. `--shader_corpus=DIR` records each translated program that the runtime sends, as
   `<key>_<stage>.snxs` (`src/nx/gpu/shader/corpus.c`). A driver that dumps its own stages gives a better file. On
   KosmicKrisp, `MESA_KK_DEBUG=msl` logs the MSL that the driver emits.
3. Run `spirv-val` on the module. An invalid module is the runtime's bug. A valid module that the driver refuses is a
   driver bug.
4. Run the same module on a second driver. That run names the side of the boundary.

## A lost device

The runtime logs `vulkan:` with the `VkResult` and the call that returned it. The host names the reason:

- macOS and iOS: the Metal error of the driver, for example `MTL4CommandQueueErrorTimeout` from KosmicKrisp.
- Linux: the kernel log has a line from `amdgpu`, `i915` or the NVIDIA module.
- Windows: the event log of the vendor driver has the fault.

Read that line before you form a theory. `--vk_checkpoints=1` also writes the draw or the dispatch that each queue
reached, on a driver with `VK_NV_device_diagnostic_checkpoints`.

## A driver that the runtime carries

Only Apple carries one today. The macOS app holds KosmicKrisp or MoltenVK, and each game folder holds its own copy.
The build writes that copy, so a fresh build replaces it, and a stale copy makes a change look inert. Check the
timestamp before you debug.

The game folder is `recompiled/<id>/` of the data folder (`SNX_RECOMPILED_DIR`). Run the game from that folder, not
from the build tree. The build tree's ICD can be stale, and the runtime then stops with
`VK_ERROR_INCOMPATIBLE_DRIVER`.

## Measure

Change one thing. Keep the save, the script, the resolution and the driver the same. Do not build while a game runs.
The two share the GPU, and every number is wrong.

- `perf: N frames a second over N s` gives the frame rate.
- `--stats` gives the draws, the dispatches and the waits, by caller.
- Give the whole series of five-second windows, not only the best window.

## Rules

- A driver must refuse what the specification forbids. Fix the caller.
- Advertise a new extension only behind the driver's experimental flag, until its pipeline path exists.
- Do not add a driver to the ban table without a measurement and a test that holds it.
- Keep a software driver for a test. Do not let it be the default where hardware exists.

## Hardware codecs

Use the hardware unit where the host has one. On Apple that is VideoToolbox, on Linux VA-API or V4L2, on Windows
Media Foundation. Keep one software fallback, for a codec or a format that the hardware refuses. Log the path that
ran, one time. Do not let a software path be the default where hardware exists.

`src/nx/gpu/video/nvdec.c` decodes H.264 and VP9 with FFmpeg on the CPU today. On Apple, VideoToolbox is the candidate
for that work.
