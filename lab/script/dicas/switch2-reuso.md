# Code to reuse for the Switch 2 gaps of ScarletNX

Research date: 2026-11-01. Read-only research with `gh api` and the web. No code went into the repo.

The most important result: Eden-NS2 (github.com/0x2593/Eden-NS2) reports Pokopia (`0400A3A01EE4C000`) as
"Playable; stable 60 FPS" (from README only). Its gsv server has all six of the first commands that ScarletNX needs
(4, 11, 101, 1501, 1502, 1402). I read these handlers in code. Eglantine cannot run Pokopia from its files ("main/sdk/subsdk0
fail LZ4 and SHA-256 checks", from its notes only), and it has no handler for 11, 1501 or 1502.

All Eden forks are C++, and ScarletNX is C99. "Port" here means that you write the logic again in C, keep the
copyright line, and add an entry to `docs/CREDITS.md`. Do not port the special case for a title ID in Eden-NS2
`IGraphicsSupervisor::Initialize` (it changes the shader profile for one game). CLAUDE.md forbids that.

## Table of finds

Size is the line count of the file that I downloaded, unless the cell says "bytes".

| Gap | Project | Path in the repo | License | Size (lines) | Language | What it does | Can ScarletNX port it |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | Eden-NS2 | `src/core/hle/service/am/service/graphics_supervisor.cpp` | GPL-3.0-or-later (SPDX in file) | 2714 | C++ | `IGraphicsSupervisor`, the gsv user session. It has a phase machine: 4 Initialize (process handle, ARUID, flags) to 11 BindProcess (copy handle of the process) to 101 CompleteBootstrap to 1501 and 1502 (image context) to 1402 GetNvidiaDriver. 1402 checks header word 0x58a, and gives a MOVE handle to an nvdrv session ("nvdrv:gsv"). It also has 201, 202, 204, 301, 305, 401, 402, 423 to 435, 497, 9xx video, 1101, 1111, 1121, 120x, 1510. The `IVi2Session` and `ISyncpointSupervisor` sub-sessions are in the same file | Yes, with credit |
| 1 | Eden-NS2 | `src/core/hle/service/am/service/graphics_supervisor_protocol.h` | GPL-3.0-or-later | 259 | C++ | Decoders of the request packets (header words, payload checks) for bootstrap, video, vi2 monitors and the 1201 to 1203 sequence commands | Yes, with credit |
| 1 | Eden-NS2 | `src/tests/core/graphics_supervisor.cpp` | GPL-3.0-or-later | about 500 (19447 bytes) | C++ | Unit tests of the gsv protocol. Good source for ScarletNX test cases (not read in detail) | Yes, with credit |
| 1 | Switchbrew | wiki page "Switch 2: GSV services" | not stated on the page | not applicable | wiki | Names of the UserSession commands: 4 BootWithRemoteMemory, 11 SetCurrentProcessHandle, 101 CreateContext, 1402 CreateNvDrv2UserSessionWithRemoteMemory, 1501 CreateInterModuleImageContext, 1502 InitializeInterModuleImageContext. Also the GpuSession and KUserWorkerSession names, with the 19.x and 20.x numbers | Facts only. Use the names. Do not copy the text |
| 1 | Eglantine | `src/core/hle/service/nx2_gsv.h` | GPL-3.0-or-later (repo LICENSE GPL-3.0, Eden base) | 2839 | C++ | `INx2GraphicsSystemSession`. 4 and 101 are stubs. No 11, 1501 or 1502. 1402 gives a placeholder nvsrv with no handlers | Yes, but Eden-NS2 is better for gap 1 |
| 1 | Eglantine | `NX2_NOTES.md` | GPL-3.0 | 277 | Markdown | A log of about 150 blockers, each with its cause and fix, for four Switch 2 titles | Read it. Facts, not code |
| 2 | Eden-NS2 | `src/core/hle/service/am/service/gpu_session.cpp` | GPL-3.0-or-later | 750 | C++ | `IGpuSession` (11, 12, 21, 22, 33, 41, 42, 202, 203) and `IGpuWorker`: 101 CreateGpuAccessibleMemory, 102, 211 NormalMapGpuMemory4K, 212, 213, 214 CreateSparseRegion, 215, 216 ExecuteSparseMapRequests | Yes, with credit |
| 2 | Eden-NS2 | `graphics_supervisor.cpp` (classes `ISyncpointSupervisor`, `IVi2Session`) | GPL-3.0-or-later | in the 2714 above | C++ | syncpt 1, 21, 22, 103, 201, 202. vi2 1 to 354, with 229 PresentClientBuffer and the 31 and 32 events | Yes, with credit |
| 2 | Eglantine | `nx2_gsv.h` (classes `INx2SyncptSession`, `INx2GpuSession`, `INx2Vi2Session`) | GPL-3.0-or-later | in the 2839 above | C++ | The same sub-sessions. The comments give the layout of the gsv 204 shared page and the reply words of 211 and 214 | Yes, with credit. Use the comments to check Eden-NS2 |
| 3 | Eden-NS2 | `src/core/hle/service/nvdrv/devices/native_gpu_characteristics.h` | GPL-3.0-or-later | 83 | C++ | Makes the 0xD0 (or 0xD8) characteristics block: arch 0x170 and impl 0xE (chip 0x17E), SM profile 0x807 or 0x808 at +0x3C and +0x40, page size 0x1000, flag bits 8, 22, 26, 34, 35, 40 to 43, the s16 ioctl levels at +0x70, 64 subcontexts at +0xB4 | Yes, with credit |
| 3 | Eden-NS2 | `src/core/hle/service/nvdrv/devices/nvhost_tsg_gpu.cpp` and `nvhost_ctrl_gpu.cpp` | GPL-3.0-or-later | 89 and 439 | C++ | TSG ioctl 0xB BIND_CHANNEL_EX and no-op ioctls 3 to 10. The ctrl-gpu ioctl gives the native block for ioctl 0xc0e84705 | Yes, with credit |
| 3 | Eden-NS2 | `src/core/hle/service/nvdrv/devices/native_sparse_remap.h`, `native_gpu_kind.h` | GPL-3.0-or-later | 96 and 59 | C++ | The sparse remap and the memory kinds of the native SDK | Yes, with credit |
| 3 | OE4T/linux-nvgpu (mirror of NVIDIA nvgpu) | `include/uapi/linux/nvgpu-ctrl.h`, `nvgpu.h`, `nvgpu-as.h` (branch `patches-rel-36`) | GPL-2.0-only (header text: "version 2") | 1304, 1584, 592 | C | `struct nvgpu_gpu_characteristics`, `NVGPU_GPU_FLAGS_SUPPORT_TSG_SUBCONTEXTS` (bit 22), the TSG subcontext ioctls of the Tegra Ampere driver | No. Read only |
| 4 | NVIDIA open-gpu-doc | `classes/3d/clc797.h`, `clc797sph.h`, `clc797tex.h` | MIT | 4827, 878, about 2500 | C header | The methods of the Ampere 3D class C797, the SPH layout and the texture header layout | Yes, with credit |
| 4 | NVIDIA open-gpu-doc | `classes/compute/clc7c0.h`, `clc7c0qmd.h`, `clc6c0qmd.h` | MIT | 848, 771, about 1300 | C header | The methods of the compute class C7C0 and the QMD layout (QMDV03_00) | Yes, with credit |
| 4 | NVIDIA open-gpu-doc | `classes/dma-copy/clc7b5.h`, `classes/host/clc76f.h` | MIT | 304, 370 | C header | The copy class C7B5 and the host (GPFIFO) class C76F | Yes, with credit |
| 4 | NVIDIA open-gpu-doc | `MME-MacroMethodExpander/tu104/` (`op.h`, `reg.h`, `pred.h`, `out.h`, `mmebitset.h`, `MME64Group_init.cpp`) | MIT | 513 in total | C, C++ | The MME64 instruction format of Turing and later (ops, registers, predicates, outputs) | Yes, with credit |
| 4 | Mesa | `src/nouveau/mme/mme_tu104_sim.c`, `mme_tu104.c`, `mme_tu104.h` | MIT (SPDX in file, Collabora) | 660, 610, 201 | C | A full simulator, decoder and printer for MME64 macros. Eden-NS2 `macro_turing.h` says that it adapts its semantics from these files | Yes, with credit. It is C, so this is the closest to a direct port |
| 4 | Mesa NAK | `src/nouveau/compiler/nak/qmd.rs` | MIT | 1188 | Rust | QMD writers for versions 1.x to 5.x, with `Qmd3_0` for the C6C0 and C7C0 classes | Yes, with credit. Use it as a reference for the field set |
| 4 | Eden-NS2 | `src/video_core/macro_turing.h`, `macro_turing_jit.h`, `native_qmd.h` | GPL-3.0-or-later | 274, 662, 131 | C++ | The Turing MME interpreter and JIT, and the QMD 3.0 scheduler with release slots 24, 28 and 52. Notes say that each channel needs its own MME data RAM | Yes, with credit |
| 5 | Eden-NS2 | `src/shader_recompiler/frontend/ampere/` (25 files, with `lower_to_maxwell.h`, `ampere_isa_table.h`, `ops_*.cpp`) | GPL-3.0-or-later | 10783 in total (4020 in `lower_to_maxwell.h`) | C++ | It lowers SM86 SASS to the Maxwell ISA, so that the Maxwell translator of Eden makes SPIR-V. Notes say that 390 of 394 shaders of one game lower. Encodings come from Mesa NAK `sm70_encode.rs` | Yes, with credit. This fits ScarletNX, which has a Maxwell to SPIR-V translator |
| 5 | Eglantine | `src/shader_recompiler/frontend/ampere/lower_to_maxwell.h` | GPL-3.0-or-later | about 3000 (146132 bytes) | C++ | An older copy of the same lowering | Yes, but use Eden-NS2 |
| 5 | Mesa NAK | `src/nouveau/compiler/nak/sm70_encode.rs`, `sm80_instr_latencies.rs`, `ir.rs` | MIT | 4846, 1641, not counted | Rust | The SM70 to SM86 encoder (bit fields of each op) and the instruction semantics. It is an encoder, so you must read it backward to get a decoder | Yes, with credit |
| 5 | oboromi | `core/src/gpu/sm86.rs`, `sm86_decoder_generated.rs`, `spirv.rs` | GPL-3.0 (license.txt, "or any later version" clause present) | 4230, 2552, 1087 | Rust | An SM86 decoder and a start of an SM86 to SPIR-V translator. 197 of the 206 op handlers end in `todo!()`. Only the field decode is done | Possible, but small value. The decoder table comes from `scripts/sm_86_instructions.txt`, an NVIDIA machine description with no clear source. Do not port that table |
| 6 | Eden-NS2 | `src/core/hle/service/audio/audio.cpp` (`INativeAudioManager`) | GPL-3.0-or-later | 269 | C++ | `aud:u` with 0 GetAudioInManager, 1 GetAudioOutManager, 2 GetAudioRendererManager, over TIPC | Yes, with credit |
| 6 | Eden-NS2 | `src/audio_core/common/feature_support.h` | GPL-3.0-or-later | not counted | C++ | The "REv" revision magic (native revision 16) against "REV" | Yes, with credit |
| 6 | Eden-NS2 | `src/core/hle/service/ns/platform_service_manager.cpp`, `builtin_font.h` | GPL-3.0-or-later | 251 and 29 | C++ | `pl:u` 2000 GetBuiltInFontSharedMemory and 2010 GetBuiltInFontData, with the 12-byte descriptor {type, flags, u16, u32 offset, u32 size} | Yes, with credit |
| 6 | Eglantine | `src/core/hle/service/nx2_streamplay.h`, `audio/nx2_audio_user_client.h` | GPL-3.0-or-later | 65 and 55 | C++ | `stpl:u` 0 GetUserService and 300 GetEvent (guessed names). `aud:u` 2 | Yes, with credit |
| 6 | Eglantine, Eden-NS2 | `src/core/hle/service/sm/sm.cpp` | GPL-3.0-or-later | not counted | C++ | A Switch 2 process that asks for an unknown service (for example `audsmx:u` or `auddmg:u`) gets a stub session. I found no real code for `audsmx:u` or `auddmg:u` | Yes, the idea. No real protocol exists to port |
| all | Apollo422/PokeDinner (mirror of Franseven's Eglantine fork) | macOS build scripts, `ampere` and `nvdrv` commits | GPL-3.0 | not counted | C++ | A macOS Apple Silicon build of Eglantine through MoltenVK, with more lowering fixes. Pokopia not named (from README only) | Yes, with credit. Low value |
| all | 969981/Eden-NS2, zortos293/Eglantine | CI and fork commits | GPL-3.0 | not counted | C++ | macOS release builds of the two forks (Vulkan libraries bundled for macOS) | Yes, with credit. Look at them for MoltenVK problems |

### Checked and rejected

| Project | Why |
| --- | --- |
| NeXoNetwork/NeXo2-emu (GPL-3.0) | Switch 1 homebrew only. Switch 2 content is three docs files (`docs/05-switch2-system/`). No gsv, Ampere or SM86 code |
| EglantineEmu/Eglantine-Switch-Emulator (MIT) | Files of 30 to 70 bytes. No real code |
| Hassaku-Emulator, Axiom4912/Axiom | No license, 5 to 6 KB of content. No code |
| jeremy516/eden-ns2-mac ("macOS build with Pokopia fixes") | No license, one README of 70 bytes. Read only, and nothing to read |
| Ree2Jinx/Ree2Jinx-old | 25 KB, NOASSERTION license, older than the console. No code |
| ShadyHero/Eden-NS2, oekports67/Eden-NS2-android | Mirrors or ports of 0x2593/Eden-NS2. Use the upstream |
| pragma-pro, Aurae, Dekopon (Switch 2) | GitHub search found no repo for these names |
| NVIDIA open-gpu-kernel-modules | Not checked in detail. open-gpu-doc has the same class headers under MIT and is smaller |

## The five best finds, ranked for the next blockers

1. **Eden-NS2 `graphics_supervisor.cpp` and `graphics_supervisor_protocol.h`** (gap 1, GPL-3.0-or-later). It has the
   exact handlers for 4, 11, 101, 1501, 1502 and 1402, in the order of a phase machine. 1402 gives a MOVE handle to an
   nvdrv session, so nvsrv is the nvdrv protocol. Eden-NS2 runs Pokopia (from README only).
   https://github.com/0x2593/Eden-NS2/blob/main/src/core/hle/service/am/service/graphics_supervisor.cpp
2. **Eden-NS2 `gpu_session.cpp`, with `ISyncpointSupervisor` and `IVi2Session`** (gap 2, GPL-3.0-or-later). These
   are the sub-sessions that come next: CreateGpuAccessibleMemory, NormalMapGpuMemory4K, CreateSparseRegion, the
   syncpt events and the vi2 present.
   https://github.com/0x2593/Eden-NS2/blob/main/src/core/hle/service/am/service/gpu_session.cpp
3. **Eden-NS2 `native_gpu_characteristics.h` and `nvhost_tsg_gpu.cpp`** (gap 3, GPL-3.0-or-later). The 0xD0
   block for chip 0x17E, the ioctl levels, and the 64 subcontexts of the TSG. Use linux-nvgpu (GPL-2.0-only) only to
   read the field names.
   https://github.com/0x2593/Eden-NS2/blob/main/src/core/hle/service/nvdrv/devices/native_gpu_characteristics.h
4. **Mesa `src/nouveau/mme/mme_tu104_sim.c`, with NVIDIA open-gpu-doc `clc797.h`, `clc7c0qmd.h` and `clc7b5.h`**
   (gap 4, MIT). The MME64 simulator is C, so the port is almost direct. The class headers are the official
   layouts of C797, C7C0, its QMD, and C7B5.
   https://gitlab.freedesktop.org/mesa/mesa/-/blob/main/src/nouveau/mme/mme_tu104_sim.c and
   https://github.com/NVIDIA/open-gpu-doc/tree/master/classes
5. **Eden-NS2 `src/shader_recompiler/frontend/ampere/`** (gap 5, GPL-3.0-or-later). It lowers SM86 to the Maxwell
   ISA, so the Maxwell to SPIR-V translator of ScarletNX can stay. Mesa NAK `sm70_encode.rs` (MIT) gives the bit
   fields to check it.
   https://github.com/0x2593/Eden-NS2/tree/main/src/shader_recompiler/frontend/ampere

## Claims from README or notes only

- Eden-NS2 runs Pokopia at 60 FPS: from README only.
- Eglantine cannot load the Pokopia ExeFS: from `NX2_NOTES.md` only.
- 390 of 394 shaders lower in Eden-NS2: from `docs/ns2/NOTES.md` only.
- Each GPU channel needs its own MME data RAM: from the notes of both forks only.
- PokeDinner runs on macOS through MoltenVK: from README only.
