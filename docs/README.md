<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright 2026 the ScarletNX contributors -->
# ScarletNX documentation

## Index

* [Using ScarletNX](#using-scarletnx)
* [Development](#development)
* [Guest platforms](#guest-platforms)
* [Shared layers](#shared-layers)
* [Host systems](#host-systems)
* [History](#history)
* [Moved pages](#moved-pages)
* [License](#license)

New here? Start with [Install](user/install.md), then the [GUI launcher](user/gui.md) or [Usage](user/usage.md). To
build ScarletNX yourself, see [Build](dev/build.md).

The documents are in six folders. `user/` is for players, `dev/` for those who build and change ScarletNX.
`platforms/` has one folder for each guest system that ScarletNX runs, `layers/` has the parts that several of them
share (the CPU translator, the GPU, video), and `hosts/` has the systems that ScarletNX itself runs on. `history/`
keeps audits and measurements as they were taken.

## Using ScarletNX

- [Install](user/install.md): the downloads for each system, keys and games, and the first start
- [GUI launcher](user/gui.md): the menu, its games, settings, themes and languages
- [Usage](user/usage.md): extract, recompile and play from the command line, with updates, DLC, mods, cheats, NROs,
  GDB, folders, users and the keys in a game
- [Settings](user/settings.md): every key of a game's `.ini` and of the launcher, with its default
- [NVIDIA DLSS](user/dlss.md): DLSS on Windows, with NVIDIA's runtime that you download
- [AOT packs](user/aot-packs.md): a game build that links in the functions the JIT compiled while it played
- [What ScarletNX isolates](user/security.md): a game runs as a program of your user, what the services give it, and
  what the launcher downloads
- [Testing and reporting](user/testing.md): how to test a build, and the form a report takes
- [Deprecations](user/deprecations.md): what an older version used, how a run tells you, and how it goes away

## Development

- [Build](dev/build.md): prerequisites and builds on Linux, FreeBSD, macOS and Windows, build variants, installing
- [Development](dev/development.md): checks, running and diagnosing a game, profiling, shaders and SVCs
- [Profiling](dev/profiling.md): a walkthrough of the CPU and GPU profilers for a recompiled game, and how to read them
- [Architecture](dev/architecture.md): AArch64 to a native module, the runtimes' boundaries and what each owns
- [The recompiler as a library](dev/library.md): building, using and the limits of `libscarletnx-recompiler`
- [Amberlith](dev/amberlith.md) (Amberlith): the hardware probes CI runs against a baseline
- [Coverage](dev/coverage.md): which of the runtime's code Amberlith, the tests and a game run, and the paths none of them reach
- [Status and roadmap](dev/roadmap.md): what is next
- [The CPU cost of a draw](dev/draw-cost.md): the plan to cut the GPU thread's work for each draw
- [Render targets as views of their textures](dev/one-image.md): one image for each guest surface, in place of the copies of drawn targets into textures
- [A draw-level fast path](dev/draw-fast-path.md): what a draw keeps from the draw before, the phases of a draw, and part D's measured ceilings
- [A draw path that reads guest memory on the GPU](dev/gpu-draw-path.md): the mirror synced at each submit, constant banks by address, and the per-draw block (design, built in part)
- [Draw templates and draws that the GPU expands](dev/draw-templates.md): the kept resolve, continuation draws, and runs of draws as one indirect draw (design, built in part)
- [Draws that the CPU only names](dev/named-draws.md): fragment programs that read their texture kinds, no stage sets for each draw, packets that the GPU expands, and state found by content ID (design)
- [Parallel draw preparation](dev/parallel-draw-prep.md): the next draw resolved on a second thread (built behind `draw_prep`), and why it lost time
- [Parallel draw batches](dev/parallel-draw-batches.md): a design for setting up whole batches of draws on worker threads
- [A rewrite of the draw path](dev/draw-path-rewrite.md): what repeats from draw to draw and frame to frame, and three designs that keep each binding valid by events in place of checks at each draw
- [Contributing](../CONTRIBUTING.md): game data, checks, commits and pull requests

## Guest platforms

- [Switch](platforms/nx/README.md): the Switch runtime's layers, and its own parts
  - [IPC interfaces](platforms/nx/ipc.md): the services a game talks to, their language, layout and results
  - [Hooks](platforms/nx/hooks.md): native handlers for functions a game exports, declaring and checking one
  - [NCE](platforms/nx/nce.md): the game's code on an AArch64 host's own CPU, Android's design calls and their limits
  - [Filesystem](platforms/nx/filesystem.md): paths, saves and file I/O, and the shared fonts' stand-ins
  - [NRO files](platforms/nx/nro.md): NRO programs, and the NROs a game loads through `ldr:ro`
  - [Networking](platforms/nx/networking.md): sockets, translation tables and their limits
  - [Memory accounting](platforms/nx/memory-accounting.md): the application's memory budget
  - [Code memory](platforms/nx/code-memory.md): the SVCs that publish a program's own memory as code
  - [Ounce bring-up](platforms/nx/ounce.md): what the captures of the first Ounce game proved, its shaders and surfaces
- [3DS](platforms/3ds/README.md): the 3DS driver, its status, building and testing
  - [CTR IPC and startup services](platforms/3ds/ipc.md): the wire, the generator subset and the services implemented
  - [SuperTux target](platforms/3ds/supertux.md): the pinned homebrew, how to reproduce its run, and its baseline
- [PS Vita](platforms/vita/README.md): the Vita driver, its shader corpus and its limits
- [Game Boy Advance](platforms/agb/README.md): the AGB board, playing a ROM, its devices and tests
- [DS](platforms/nds/README.md): the NDS driver, its compiled module, the ARM7's services and the display on
  the GPU
- [Linux AArch64 programs (GNU ABI)](platforms/gnuabi/README.md): the sysroot, how code runs, processes and the
  system calls
- [Android apps](platforms/android-apps/README.md): `scarletnx-android`, which runs an Android app's code on a
  desktop's JVM, and its DEX translator. This is a guest platform. For the ScarletNX app that plays Switch games on a
  phone, see [Android host](hosts/android-app.md).
  - [Interfaces](platforms/android-apps/interfaces.md): each layer of Android an app reaches, and how far the runtime
    emulates it
  - [HWUI](platforms/android-apps/hwui.md): the display lists and their Vulkan renderer
  - [The native bridge](platforms/android-apps/native.md): an app's AArch64 libraries run through the recompiler,
    their imports answered by the host

## Shared layers

- CPU (`layers/cpu/`)
  - [CPU implementation plan](layers/cpu/plan.md): Rosetta 2's design, part by part, applied to ScarletNX
  - [Working on the plan](layers/cpu/guide.md): setup, rules, how work is handed back, and the first milestone
  - [Sail native back end instruction density](layers/cpu/sail-native-density.md): how the x86-64 back end's host
    instructions per guest word are counted and held
- GPU (`layers/gpu/`)
  - [NVN](layers/gpu/nvn.md): how games draw through NVN, and how the runtime replays it
  - [Upscalers](layers/gpu/upscalers.md): the one interface a DLSS evaluation and a hook module upscale through, its
    backends and its fallback rule
  - [GPU-owned guest memory](layers/gpu/ownership.md): the design of memory the GPU keeps, guest buffers on
    unified memory, and its phases
  - [Regression inventory for the buffer cache rewrite](layers/gpu/buffer-rewrite-inventory.md): the behaviors
    that the rewrite of the buffer cache, the rings and the texture trim must keep, from the comments of the code
  - [Graphics pipeline libraries](layers/gpu/pipeline-libraries.md): the design of pipelines linked from shader parts,
    and the optimized pipeline made after them
  - [Driver quirks](layers/gpu/driver-quirks.md): what each GPU driver gets wrong, where that is known from, and how
    the renderer works around it
  - [GPU clocks](layers/gpu/gpu-clocks.md): the GPU's clocks held up while a game runs (`gpu_pstate`), the way on
    each system and why some have none
  - [ASTC compute uploads](layers/gpu/astc.md)
  - [Block linear surfaces and texture conversions on the GPU](layers/gpu/blocklinear.md)
  - [BCn without BCn: ETC2 and EAC on phone GPUs](layers/gpu/bcn.md)
  - [glslc](layers/gpu/glslc.md): GLSL ES into SPIR-V, for the backends that run OpenGL ES programs on Vulkan
  - [The shared SPIR-V optimizer](layers/gpu/spirv-opt.md): the passes a layer runs on the module it translated
  - [Constant buffer words folded into a translation](layers/gpu/constant-buffer-folds.md): which words a
    fragment program's translation holds as constants, how many translations a program takes, what a draw pays
- Video (`layers/media/`)
  - [VIC composition on the GPU](layers/media/vic.md)

## Host systems

- [Android host](hosts/android-app.md): the ScarletNX app that plays Switch games on a phone, its keys, and building
  and signing it
- [macOS and iOS](hosts/apple.md): the frontend, playing a game on an iPhone, and what is missing
- [PowerPC64](hosts/ppc64.md): building, running a game under qemu, and big-endian hosts
- [RISC-V and LoongArch](hosts/riscv-loongarch.md): building, and what differs from the other hosts
- [MIPS64](hosts/mips64.md): mips64 and mips64el, built from their presets, and what differs from the other hosts
- [s390x](hosts/s390x.md): IBM Z, built from its preset, and what differs from the other hosts
- [NetBSD](hosts/netbsd.md): x86-64, cross-built from Linux with its preset, and what differs from the other hosts

## History

Audits and measurements, kept as they were when they were taken. The code has changed since.

- [Cortex-A57 divergences](history/divergences.md): the old audit of the instruction semantics against Unicorn
- [CPU progress and measurements](history/cpu-translator-progress.md): preparing plan items and measuring candidates
- [The NVN investigation](history/nvn-investigation.md): the first replay, the driver's measured answers, and the
  fixes it left
- [NVN rendering audit](history/gpu-rendering-audit.md): corrected state and copy semantics, exact GPU checks, and
  open gaps
- [GPU preparation benchmarks](history/gpu-hotpath-bench.md): exact paired tests of CPU work before GPU submission
- [NVN to Vulkan optimization results](history/nvn-vulkan-optimization.md): measured components, samples and
  validation
- [Graphics descriptor measurements](history/gpu-descriptor-bench.md): descriptor backends, cache memory and paired
  timings
- [The 3DS staged roadmap](history/3ds-staged-roadmap.md): the first plan of the 3DS driver, which the parity
  roadmap replaced
- [NVDEC H.264 packet submission audit](history/nvdec-audit.md)
- [The LDSM tile-address study](history/hmma-ldsm-layout-study.md): what a row-major tile would save, and why
  games swizzle theirs
- [Shader corrections, batch 001](history/shader-audit/fixes-001.md)

## Moved pages

These short pages stay at their old paths, because files that older versions wrote and older release notes link to
them. Each one points to its new place.

- [USAGE.md](USAGE.md), now [Usage](user/usage.md)
- [ANDROID.md](ANDROID.md), now [Android host](hosts/android-app.md)
- [DEPRECATIONS.md](DEPRECATIONS.md), now [Deprecations](user/deprecations.md)

## License

- [Licenses and credits](CREDITS.md): the components, the code ported from other projects, and special thanks
- [GPL-3.0-or-later](../LICENSE)
