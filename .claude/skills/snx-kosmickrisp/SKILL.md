---
name: snx-kosmickrisp
description: Work on KosmicKrisp, the Vulkan driver that ScarletNX uses on macOS (Mesa fork under Projects/Emulation/mesa). Build it. Deploy it into a game folder. Switch on its experimental extensions. Diagnose a draw that Metal refuses, or a device that Metal loses. Load it for any driver change, any MTL4 question, or any run on macOS.
---

# KosmicKrisp

KosmicKrisp is Mesa's Vulkan driver for Apple hardware: macOS on Apple Silicon, and iOS/iPadOS. ScarletNX loads it
through a Vulkan loader and an ICD JSON that sits in the game folder. MoltenVK is the other driver on those hosts, and
it is the reference for behaviour, not for features.

Nothing here applies to Linux. Linux on an Intel Mac or on Apple Silicon is no exception. That host uses a native Mesa Vulkan
driver and has no Metal layer.

## Where the pieces are

| Piece | Path |
| --- | --- |
| Driver source | `~/Projects/Emulation/mesa/src/kosmickrisp/` (`vulkan/`, `bridge/`, `compiler/`) |
| Build directory | `~/Projects/Emulation/mesa/build-kk` |
| Built driver | `build-kk/src/kosmickrisp/vulkan/libvulkan_kosmickrisp.dylib` |
| Deployed copy | `~/Library/Application Support/scarletnx/recompiled/<id>/libvulkan_kosmickrisp.dylib` |
| ICD | `.../recompiled/<id>/libkosmickrisp_icd.json` |

## Build and deploy

```
export PATH="/opt/homebrew/opt/llvm/bin:$PATH"   # llvm-ar is not on PATH by default
ninja -C ~/Projects/Emulation/mesa/build-kk
cp build-kk/src/kosmickrisp/vulkan/libvulkan_kosmickrisp.dylib "<game folder>/"
```

Keep the previous dylib as a backup before the copy. A stale copy in the game folder is the usual reason a change
"does nothing": check the timestamp first.

## Switch an experimental extension on

`kk_debug.c` holds `experimental_flags[]`, and `MESA_KK_EXPERIMENTAL` names one or more tokens. No test can reach
an enum bit with no token. `kk_debug.h` lists the bits. Today: `all`, `custom_border`, `image_view_min_lod`,
`optimize_e5b9g9r9`, `mesh_shader`.

## MTL4 facts that cost time to learn

- `MTLIndexType` has **only** `UInt16 = 0` and `UInt32 = 1`. There is no 8-bit index type, so never advertise
  `VK_EXT_index_type_uint8` or `VK_KHR_index_type_uint8`. The caller widens instead.
- MTL4 descriptors carry **no depth or stencil pixel format**. Depth and stencil are encoder state in Metal 4.
- A mesh pipeline takes `metal::mesh<Vertex, Primitive, NV, NP, topology>` **by value**. The primitive type may be
  `void`. A mesh function returns `void`.
- The task payload uses the `object_data` address space: `object_data T &payload [[payload]]` to write,
  `const object_data T &payload [[payload]]` to read.
- `mesh_grid_properties` is a plain parameter of an **object** function only, with no attribute.
- `maxTotalThreadsPerObjectThreadgroup` must be **0** when the pipeline has no object function.
- Buffers reach the GPU as raw addresses (`MTLGPUAddress`). A resource must be in the device's residency set, which
  `kk_bo.c` does at creation.

## How to find a refused draw

1. Turn the driver's own path into evidence. Put a capped `fprintf(stderr, ...)` in the bridge function that Metal
   refuses (`bridge/mtl_encoder.m` for draws). Print the values it passes.
2. Compare with MoltenVK on the same runtime build: `--vulkan_driver=moltenvkv`. If MoltenVK draws and KosmicKrisp
   faults, the runtime is sound and the driver is not. That single run removes half the suspects.
3. The runtime's `--log=2` prints SVCs, IPC and draw records. `tools/disasm.py <exefs> <start> <end>` reads guest code,
   and needs `PATH="/opt/homebrew/opt/llvm/bin:$PATH"`.
4. A fault address that is small and fixed (for example `0xa00`) is a field read through a nil object. Find which
   object the call depends on, then log its handle. A call that fails names that object in the log.

## Pitfalls

- Do not insert a block into an `if / else if` chain. It silently changes control flow and looks like a game bug.
- Do not add fields to a struct that a save state records. It invalidates every state and the loader says "another
  layout".
- Guard every temporary trace. Detail goes behind `log_level=2`, and the default run stays quiet.
- Gate anything above Vulkan 1.2 behind a capability check. ScarletNX runs on a 1.2 floor.

## Diagnostic tools

Use these before you guess. Each one names a rule or a timeline that a read of the source cannot show.

### Vulkan validation

Find the layer first, since its directory differs by host:

```
ls /usr/local/share/vulkan/explicit_layer.d /opt/homebrew/share/vulkan/explicit_layer.d \
   "$HOME/VulkanSDK"/*/share/vulkan/explicit_layer.d 2>/dev/null | grep -i validation
```

If it is there, point the loader at its directory:

```
VK_LAYER_PATH=<that directory> VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation \
./<game> -H --seconds=20 --vk_validation=1
```

A message names the call and the VUID. That is minutes against hours of source study. It finds bad buffer ranges,
absent pipeline binds and invalid index types.

If it is **not** there, ask the owner to install the validation layer. The Vulkan SDK carries it, or the host's
package manager does. Say why. Without the layer the driver gives no rule name, only a fault address. This driver's
failures are almost always a rule that the application broke.

### Metal API validation

Metal validation ships with Xcode and needs no install.

```
MTL_DEBUG_LAYER=1 MTL_DEBUG_LAYER_ERROR_MODE=nslog ./<game> ...
```

`MTL_DEBUG_LAYER_ERROR_MODE` takes `ignore`, `assert`, `nslog`, `oslog` or `exception`. Any other value aborts the
process inside Metal. Read the messages from the unified log:

```
log stream --predicate 'process == "<game>"' --style compact
```

`MTL_SHADER_VALIDATION=1` turns on shader validation, and `MTL_SHADER_VALIDATION_REPORT_TO_STDERR=1` sends its findings to
stderr, where a run's log already keeps them.

If `xcrun metal` or `xctrace` is absent, the Xcode command line tools are absent. Ask the owner to install them.
Say why. Without them, you cannot compile or disassemble the driver's emitted MSL at all.

### A Metal frame capture without code changes

```
xctrace record --template 'Metal System Trace' --launch -- ./<game> -H --seconds=20
open -a Instruments <trace>
```

`xctrace list templates` shows which templates the host has (`Metal System Trace`, `Game Performance`). The trace gives
the GPU timeline per encoder, which answers where a draw's milliseconds go.

`MTL_HUD_ENABLED=1` shows a frame-time overlay, in a windowed run only.

### Shaders

`xcrun metal -x metal -std=metal3.0 -c file.msl` compiles our emitted MSL offline and is the fastest check that the
driver's output is valid Metal. `spirv-val` checks the SPIR-V that feeds it.
