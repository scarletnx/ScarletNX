---
name: snx-kosmickrisp
description: "Work on KosmicKrisp, Mesa's experimental Vulkan driver for macOS on Apple silicon, which the macOS app carries. It gives the source tree, the build and the deploy. It also gives the experimental extensions, the Metal 4 facts, and the way to find a refused draw or a lost device. Use it for a change to that driver, or for a new extension in it. Use it also for a fault on macOS that MoltenVK does not show. Use `snx-gpu-driver` for the boundary between the runtime and a driver."
---

# KosmicKrisp

KosmicKrisp is Mesa's Vulkan driver for macOS on Apple silicon. Mesa implements it on Metal 4, and it needs macOS 26
or later. It is the driver that the project intends to run everywhere on Apple hardware. MoltenVK runs on the same
hosts and is the interim driver. Mesa has no iOS support for KosmicKrisp today, and its driver page says that its
design considered iOS. When that support arrives, this skill covers it too.

The driver belongs to a host. The project keeps a fork of Mesa at `scarletnx/mesa`, and `<mesa>` below is a checkout of
it. Ask the owner for the path of the checkout when the task needs the source, and do not assume one.

## Where the pieces are

| Piece | Path |
| --- | --- |
| Driver source | `<mesa>/src/kosmickrisp/` (`vulkan/`, `bridge/`, `compiler/`, `clc/`, `libkk/`, `util/`) |
| Build directory | the meson build, for example `<mesa>/build-kk` |
| Built driver | `<build>/src/kosmickrisp/vulkan/libvulkan_kosmickrisp.dylib` |
| Deployed copy | `recompiled/<id>/libvulkan_kosmickrisp.dylib` of the data folder (`SNX_RECOMPILED_DIR`) |
| ICD | the game folder's `libkosmickrisp_icd.json`, which the build makes (`cmake/apple_package.cmake`) |

`snx-gpu-driver` gives the game folder, the deploy step, and the way that the runtime picks a driver.

## Build and deploy

The meson setup uses LLVM's tools, and they are not on `PATH` by default. Homebrew's `llvm` has them:

```sh
export PATH="$(brew --prefix llvm)/bin:$PATH"   # llvm-ar lives here
ninja -C <build>
```

A build without that `PATH` fails at the archive step with `llvm-ar: command not found`. The object files still build,
so the failure looks unrelated.

Keep the previous dylib as a backup before the copy. A stale copy in the game folder is the usual reason that a change
"does nothing". Check the timestamp first.

## Switch an experimental extension on

`vulkan/kk_debug.c` holds `experimental_flags[]`, and `MESA_KK_EXPERIMENTAL` names one or more tokens:

```sh
MESA_KK_EXPERIMENTAL=all ./<game>
```

The table holds `all`, `custom_border`, `image_view_min_lod` and `optimize_e5b9g9r9`. No test can reach an enum bit
with no token. `vulkan/kk_debug.h` lists the bits.

`MESA_KK_DEBUG` takes `nir`, `msl`, `force_robustness` and `all`. `msl` logs the MSL that the driver emits, and
`force_robustness` turns robustness on. The driver reads no `nir` bit today.

## Metal 4 facts that cost time to learn

The SDK headers do not carry the stage attributes. Apple's Metal Shading Language specification gives them, sections
5.1.7 and 5.1.8.

- `MTLIndexType` has **only** `UInt16 = 0` and `UInt32 = 1`. There is no 8-bit index type, so never advertise
  `VK_EXT_index_type_uint8` or `VK_KHR_index_type_uint8`. The caller widens instead.
- MTL4 descriptors carry **no depth or stencil pixel format**. Depth and stencil are encoder state in Metal 4.
- A mesh function takes an argument of type `metal::mesh<V, P, NV, NP, t>`, which carries the exported mesh data, and
  it returns `void`. The primitive type `P` may be `void`.
- The task payload uses the `object_data` address space: `object_data T &payload [[payload]]` to write,
  `const object_data T &payload [[payload]]` to read.
- `mesh_grid_properties` is a plain parameter of an **object** function only, with no attribute.
- `maxTotalThreadsPerObjectThreadgroup` must be **0** when the pipeline has no object function.
- Buffers reach the GPU as raw addresses (`MTLGPUAddress`). A resource must be in the device's residency set, which
  `kk_bo.c` does at creation.

## How to find a refused draw

1. Turn the driver's own path into evidence. Put a capped `fprintf(stderr, ...)` in the bridge function that Metal
   refuses (`bridge/mtl_encoder.m` for draws). Print the values that it passes.
2. Compare with MoltenVK on the same runtime build: `--vulkan_driver=moltenvk`. If MoltenVK draws and KosmicKrisp
   faults, the runtime is sound and the driver is not. That single run removes half the suspects.
3. The runtime's `--log=2` prints the SVCs, the IPC and the draw records. `tools/disasm.py <game folder> <start> <end>`
   reads guest code, and needs `llvm-objcopy` and `llvm-objdump` on `PATH`.
4. A fault address that is small and fixed (for example `0xa00`) is a field read through a nil object. Find the object
   that the call depends on, then log its handle. A call that fails names that object in the log.

## Pitfalls

- Do not insert a block into an `if / else if` chain. It changes the control flow without a message and looks like a
  game bug.
- Do not add fields to a struct that a save state records. It invalidates every state, and the loader says "another
  layout".
- Guard every temporary trace. Detail goes behind `--log=2`, and the default run stays quiet.
- The runtime asks for Vulkan 1.3, and the `vk_api` setting can hold it to 1.2. Gate a 1.3 feature behind the version
  that the device negotiated.

## Diagnostic tools

Use these before you guess. Each one names a rule or a timeline that a read of the source cannot show. The Vulkan
validation layer, its VUIDs and the shader corpus are in `snx-gpu-driver`.

### Metal API validation

Metal validation ships with Xcode and needs no install.

```sh
MTL_DEBUG_LAYER=1 MTL_DEBUG_LAYER_ERROR_MODE=nslog ./<game>
```

`MTL_DEBUG_LAYER_ERROR_MODE` takes `assert`, `ignore` or `nslog`, and `man MetalValidation` lists every validation
variable and its values. Read the messages from the unified log:

```sh
log stream --predicate 'process == "<game>"' --style compact
```

`MTL_SHADER_VALIDATION=1` turns on shader validation, and `MTL_SHADER_VALIDATION_REPORT_TO_STDERR=1` sends the result
to stderr, where the log of a run already keeps it.

If `xcrun metal` or `xctrace` is absent, the Xcode command line tools are absent. Ask the owner to install them, and
give the reason. Without them, you cannot compile or disassemble the MSL that the driver emits.

### A Metal frame capture without a code change

```sh
xctrace record --template 'Metal System Trace' --launch -- ./<game> -H --seconds=20
open -a Instruments <trace>
```

`xctrace list templates` gives the templates that the host has (`Metal System Trace`, `Game Performance`). The trace
gives the GPU timeline for each encoder, which answers where the milliseconds of a draw go.

`MTL_HUD_ENABLED=1` gives a frame-time overlay, in a windowed run only.

### Shaders

`xcrun metal -x metal -std=metal3.0 -c file.msl` compiles the emitted MSL offline, and it is the fastest check that
the output of the driver is valid Metal.
