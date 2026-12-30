# Switch 2 (Ounce) hints

Since 2026-11-05 the base is fuddlesworth's branch feat/ounce (origin). It draws the title screen of a Switch 2 game
through an HLE of the NVN loader, with an SM86 shader frontend. Read docs/OUNCE.md of that branch first. The notes
below come from the older branch switch2/pokopia-boot, which served the gsv protocol by hand. Its facts about the
SDK stay true, but its file and function names may not exist in feat/ounce.

State on 2026-11-06 01:20 (ounce/pokopia, 051cb6b6): the memory callback, stpl:u, the vi2 player displays, the SM86
fallback without shaderFloat64, F2FP.MERGE_C, HMUL2 and ATOMS are done. The game draws its load icon (0 draws skipped)
and stays on it. The 'MAssetMgr' thread polls 0x89650a0(x22, 0, x21, 0) at 0x87fe4e0 with sleeps of 0.1 ms, and all
file reads end in the first 10 s.
Measured with the 6d hook (pcs-at.patch, 2026-11-06 01:30): in the poll, the task that never ends has the stage
function 0x8ca9b64, stage 0, object 0x11d9956f70, and returns 0 on every pass. It returns 0 at 0x8ca9bb0, where
0x87f96e0(resource manager [[x3+0x28]+8], x2) gives 0. 0x87f96e0 resolves a resource handle (atomic references at
[x0], a table at [x1+0x208..0x230]). So a resource that the task asks for is never resident. Not the cause: the 'File'
thread (an idle queue worker, 1 ms sleeps), and the only fs errors, 4 x IFileSystem OpenFile -> 0x202 for the save
files /G00/CMNDAT.BIN, /G00/SCSHDAT.BIN and /S00/SYDAT.BIN (normal on a first start, the game makes a new save).
Measured further (2026-11-06 02:50, the 6d hook with memory dumps in the test tree):
- The stuck task (x3 = 0x11d9956f70) asks for the resource at [[x3+0x28]+8] = 0x11f3fe89b8: alive (refs 0x121000001),
  id 0xcd2c353f in the high word of its hash, type 0x786dcd84 in the low word.
- 0x87f96e0 keeps two bit tables per slot (at the address from 0x9f2187c): "loading" (tested at 0x87f97b4) and
  "loaded". This resource has the "loading" bit, so the call returns 0 with no new request (0x87f97f0 never runs).
- A resource with 0 references goes to 0x9f2343c, which queues the load and signals the LightEvent of the thread
  'KIDSResourceScheduler' (0x11f39cefc8, nn::os::SignalLightEvent at sdk+0x144240, from 0x9f2347c). A second caller,
  0x9f286c4, is probably the end of a load.
- All the signals of that event come in the first 2 s of the run, from one thread, and none after. The scheduler then
  waits on it (WaitForAddress type 2, value 1) for good.
- So the load of resource 0xcd2c353f started and its completion never came. The file reads show no error but the 3
  missing save files. HYPOTHESIS (not tested): the resource depends on the save data (SYDAT, CMNDAT), which the game
  does not create on this first start.

State on 2026-11-05, 16:45 (branch ounce/pokopia in wt-switch2, on top of feat/ounce, with gsv 1501, 1502 and the
0x18-byte 204 request): the game passes its graphics boot, gets a 10160 MB heap, reads its RomFS, and its NVN makes the
1920x1080 window with 3 textures, the queue and the texture and sampler pools. Then it calls a null function pointer:
"missed code at 0", lr 0x90760ac (in main), x8 0. The likely cause is an NVN proc that the HLE of feat/ounce does not
give (the nvnLoadCProcs table). tools/nvn_missing.py of the branch lists the NVN functions that the game resolves and
that the HLE lacks. Look at the caller at 0x90760a8 first.

Measured on 2026-11-05 17:10 (disassembly): the null call is NOT an NVN proc. The function at 0x9076070 (main) takes
w1 and x3, and calls the callback at [x3+0xe8] (w1 0) or [x3+0xf0] (w1 1), with x0 = x3 and x1 = sp+8. x3 is
0x121cdb43c0, 0x150 bytes before the NVN queue 0x121cdb4510, so it is a game object that holds the queue. Its callback
at +0xe8 or +0xf0 is 0. No direct bl reaches 0x9076070: it is called through a pointer. Find the code that writes
+0xe8 and +0xf0 of that object (the constructor of the object that holds the NVN queue), and the NVN call or reply
whose result it stores there. A patch to nvn_loader.c take() did not change the failure (3 runs).
Not the cause either (checked 2026-11-05 17:58): an NVN object write that passes its end. The runtime's NvnQueue is
32 bytes (nvn_obj.h), written at the queue address (nvn_queue.c:184), and the callbacks are 0x68 bytes BEFORE the
queue (x3+0xe8, the queue at x3+0x150). Look for the game code that stores to +0xe8 and +0xf0 of the object, and
for the condition that skipped that store.

THE MECHANISM (found 2026-11-05 19:05, disassembly of main, high confidence): 0x9076070 is the game's NVN command buffer
MEMORY CALLBACK (cmdbuf, event, size, userdata): event 0 = out of command memory goes to [userdata+0xe8], event 1 = out
of control memory goes to [userdata+0xf0]. The object is the game's nn::gfx command buffer wrapper (0x160 bytes,
alloc 0x96dc994, init 0x96dca74), and userdata is wrapper+0x10. The "queue at +0x150" is only the next heap chunk.
The init 0x96dca74 does, in order: register the callback (0x9075f90, +0xe8 and +0xf0 zeroed), add the command memory
(0x96dcba8), add the control memory (0x907615c at 0x96dcb5c), and ONLY THEN store the two handlers (0x96dcb70,
0x96dcb80). No branch of the game skips the stores.
So the runtime calls the callback too early. In feat/ounce, src/nx/gpu/nvn/nvn_cmd.c calls it whenever the room is
short: ctl_count (line 431, event 1) and count (line 684, event 0), with no check of o->recording (NvnCmdBuf has the
field, nvn_obj.h). A real driver calls the memory callback only while a recording is open. The fix to try: call the
callback in ctl_count and count only when CB(cb)->recording is set. Check it with a LOG of the caller of guest_call.

# Prior art for Switch 2 games (hints, not facts)

Two forks of Eden run Switch 2 games: Eglantine (github.com/Djihads80/Eglantine, `NX2_NOTES.md` and
`src/core/hle/service/nx2_gsv.h`) and Eden-NS2 (github.com/0x2593/Eden-NS2, `docs/ns2/NOTES.md`). Both are
GPL-3.0-or-later. ScarletNX can port their code with the copyright line and an entry in `docs/CREDITS.md`. Their names
for commands are guesses unless they say otherwise. Check each hint against the game's own SDK code
(`tools/disasm.py`) and against this run's log before you use it.

## Done in ScarletNX already (branch switch2/pokopia-boot)

- A64: the switch2 decode target, PAuth as disabled keys, LSE and LDAPR.
- Kernel: 6 cores, svcGetInfo 29 to 33.
- am: appletOE 10 = OpenApplicationProxy. ISelfController 2000 gives a COPY handle to a raw TIPC session,
  `nn::gsv::IUserSession` in am.swipc. Its commands answer success with zeros now (stub_ok).

## The best source for the gsv session: Eden-NS2

Eden-NS2 says that it plays Pokopia (README only). Its gsv server is
`src/core/hle/service/am/service/graphics_supervisor.cpp` (2714 lines) with `graphics_supervisor_protocol.h`, both
GPL-3.0-or-later. It handles all six commands that the Pokopia run sent, as a phase machine
(Created, Initialized, ProcessBound, Ready). Each command checks the phase and answers InvalidState when the phase is
wrong:
- 4 (two words in, 0x80000000 and 2): Initialized to ProcessBound.
- 11 (two u64 in, a result and one u64 back).
- 101: ProcessBound to Ready.
- 1501 and 1502: InitializeImageContext, only in Ready.
- 1402: GetNvidiaDriver, only in Ready with an nvdrv module. It gives a MOVE handle to an nvdrv session.
Its sub-sessions are in `gpu_session.cpp` (ISyncpointSupervisor, IVi2Session), and the Ampere chip block is in
`native_gpu_characteristics.h` and `nvhost_tsg_gpu.cpp`. More finds are in `dicas/switch2-reuso.md`.

## The gsv user session (TIPC), from Eglantine's INx2GraphicsSystemSession

A reply that gives a session puts the handle at message word 3 and the result at word 4.

| Cmd | Eglantine name | What the SDK expects |
| --- | --- | --- |
| 4 | Boot (guessed) | success |
| 101 | Unknown101 | success |
| 202 | OpenSyncptSession | a session handle (nn::syncpt::sdk::InitializeEx) |
| 204 | AttachSyncptMemory | two transfer memories (0x1000 RW, then 0x2000 that the client maps read-only); the server writes a header in the second: u32 version 1 at +0, base id at +4, count at +8, then the offsets of the u64 values (+0xc), RW summary (+0x10), RO summary (+0x14), RW armed bits (+0x18), RO bits (+0x1c). Two events in the reply, the first writable |
| 305 | OpenViSession | a session handle (nn::vi2::sdk::Initialize), one u64 in |
| 497 | OpenGpuSession | a session handle (nn::gpu::sdk::BootWithRemoteMemory), one u64 in |
| 1402 | OpenNvsrvSession | a session handle. nvsrv speaks the nvdrv INvDrvServices protocol (Open, Ioctl, Close; 13 = SetGraphicsFirmwareMemoryMarginEnabled). Eglantine serves it with its nvdrv |
| 1510 | CalculateRequirements | u64 size, u64 alignment of a block-linear image (a size of 0 makes the window init fail) |
| 111, 112, 114 | Create/Destroy/BindNativeMemory | |
| 429, 430, 435 | Create/DestroyNativeImage, CalculateNativeImageSize | |

The Pokopia run sent 4, 11, 101, 1501, 1502 and 1402 and then aborted in BootGraphicsSystem. Eglantine has no 11,
1501 or 1502 on this session.

State on 2026-11-05 (wt-switch2, not committed yet): 1402 is declared in `am.swipc` as `OpenNvsrvSession`. Its handler
in `am.c` calls `nvdrv_service_new()`, which `nvdrv.h` declares (it was the static `new_nvdrv` in `nvdrv.c`). No
function named `nn_nvdrv_detail_INvDrvServices_new` or `nns_nvdrv_INvDrvServices_new` can be called from `am.c`. The
game now sends nvdrv command 13 on that session, then gsv 201, 202 and 204, and then aborts in BootGraphicsSystem+0x88
(the call after BootWithRemoteMemory). Later on 2026-11-05: 202, 204, 497, 305 and IApplicationProxy 40 and 60 are served, and the pool is 9809 MiB. The game stops in NvRmGpuDeviceOpen: the GPU characteristics are GM20B (0xA0 bytes), and the SDK asks for 0xd0 bytes of an Ampere chip (0x17e). Then (commit 5cb42036) the T239 block and ioctl 0x13 are served, the device opens, and the game stops after IGpuSession 41, 33, 202, 203 and gsv 434.

## Sub-sessions, from Eglantine

- syncpt: 0 Handshake, 1 GetCount (a u32 < 0x400), 22 GetSlotEvent (an event), 103 QueryCounter, 201 and 202 request and cancel a slot signal.
- gpu: 11 GetIdRange, 12 GetIdEvent (an event), 21 Start, 22 OpenSubSession. Sub-session: 101 CreateGpuAccessibleMemory (reply word 3 = handle), 211 NormalMapGpuMemory4K, 213 unmap, 214 CreateSparseRegion, 215 DestroySparseRegion. Memory that 101 registers is used at GPU VA == CPU VA.
- vi2: 1, 3, 5 give small u32s (5 = timestamp recorder count, 7 works), 11, 31, 32 give events, 228 and 229 cancel and present a client buffer.

## Later blockers that Eglantine and Eden-NS2 found, in the order a game hit them

- NvRm asks for a 0xD0-byte characteristics block and needs the Ampere chip 0x17E, interface versions >= 6.
- The GPU binds the Ampere classes C797 (3D), C7C0 (compute), C7B5 (copy) and class 0. NVN2 uploads Turing MME64 macros.
- A submit with increment_value (bit 8) signals completion only with semaphore releases.
- pl:u 2010 GetBuiltInFontData and 2000 (font shared memory and size).
- The heap: nninitStartup sizes a heap as total - used - 0x195000000. A Switch 2 process counts the alias region in its most memory. The heap region is 16 GiB, not 8.
- aud:u is the Switch 2 audio entry: 1 gives an IAudioOutManager, 2 an IAudioRendererManager. The renderer's update magic is "REv?" where the init uses "REV?": compare the revision numbers, not the magics.
- stpl:u 0 gives a user service whose command 300 returns an event.
- Shaders are SM86 (Ampere). Both forks lower them to the Maxwell ISA before their Maxwell translator.


## State on 2026-11-05, 16:40

The game makes its window and stops in a loop of the vi2 display setup. gsv 1510 (CalculateRequirements) must give
the size and the alignment of a block-linear image (a size of 0 makes the window init fail). Then the native images
(gsv 111, 112, 114, 423, 429, 430, 435) and the vi2 229 present follow. Lichii's NX2_NOTES.md (rows 33, 47, 48) has
them. Eden-NS2's CalculateImageRequirements is in graphics_supervisor.cpp.

## The services that answer zeros, checked against Lichii, Eglantine and Eden-NS2 (2026-11-06)

- stpl:u IUserService 300: Lichii (nx2_streamplay.h, ngc/guest_hid.h, GPL-3.0-or-later, 2026-11-06) answers
  GetGuestHidSharedMemory: u64 size 0x9b000, u64 offset 0, and a COPY handle to a shared memory of 0x9b000 bytes (RW for
  the service, R for the game), made one time and given again. Its docs/STARFOX_COMMUNITY_CRASHES.md read the SDK: the
  command-300 wrapper reads the two u64 and the handle, and nn::streamplay::detail::HidApplicationResourceHolder maps it
  with nn::os::MapSharedMemory. Done in ounce/pokopia 25c7c8db (2026-11-06): served as Lichii does. It did NOT end the stuck load (the same file
  reads, the same Ditto at 120 s).
  Eglantine (older) gave an event, which Lichii replaced.
- ssl:s 5 is SetInterfaceVersion (no output) and hid 3136 to 3139 are StubReplyZeroed in all three: zeros are right.
- The syncpoint cache ack (RO +0x640 and +0x648, the completed event): only Eden-NS2 (RefreshSyncpointCache). Done in
  ounce/pokopia cc2f6e68, at each vsync. NOT the cause: the game writes no request in the RW page (both read 0).
- The save files on a first start: none of the three does anything special for SYDAT or CMNDAT.

## Tests of 2026-11-06 13:00 (none ended the load)

- Save folders and empty save files: the game reads the files and stays on the load screen. Not the cause.
- --docked=1 and --network=1: no change.
- The two upstream commits of 11-06 02:58 (kernel fault yield, vk landing): no change.
- Land all GPU results at each present (vk_compute_land, vk_buf_land): no change. Not a GPU result.
- Real audio (CoreAudio) in place of SDL dummy: no change.
- NOTE: memory_fit_mode=0 (Auto) tells the game less memory when the Mac is busy (6827 MiB at 13:10), and the game then
  exits at boot. Run the tests with --memory_fit_mode=1.

## The mechanism of the stop, measured (2026-11-06)

- The MAIN thread runs the loader at 0x88026c0..0x8802c40 (frame #6 0x8802ab4, from nnMain). It sets bit 21 (0x200000)
  of manager+0x1e8 at 0x8802760 (the only writer), takes bit 27, and then loops at 0x8802a04 while
  0x9f0e2a4(manager, 0, 1, 0) returns 1. That call pumps the loads on the main thread and draws the load screen.
- With bit 21 set, 0x87f96e0 and 0x9f28684 neither queue a load nor wake 'KIDSResourceScheduler' (tbnz w8, #0x15).
  So the resource 0xcd2c353f that is marked "loading" must end inside the main thread's pump, and it never does.
- manager+0x1e8 reads 0x08001f at 1.3 s and 0x28001f from 2.48 s on. manager+0x2c0 reads 0x0a000002.
- Leads not tested yet: the 'VideoPlay' thread waits on a condition variable (a boot movie?), and the AudioOut gets 4
  appends and a RegisterBufferEvent but no Start and no GetReleasedAudioOutBuffers in the whole run. The renderer
  manager of aud:u gets only command 4 (GetAudioDeviceServiceWithRevisionInfo), never OpenAudioRenderer.

## A thread that spins with no SVC (measured 2026-11-09, sw2-macos bde536dcf)

- Thread 131 'KIDSTaskScheduler3' (prio 44, core 2) is out of an SVC for 53.7 s of a 60 s run. It uses 36.9 s of host
  CPU in 42 s. Source: threads.txt at second 60 (log=2), the "cpu: ... the busiest" line of game.log.
- Its pc is 0x9f20e08, in the load pump at 0x9f20cc0. x25 = [x0+0x88] is the inner manager with +0x1e8 and +0x2c0.
- The pump takes bit 23 of +0x2c0 as a try-lock (0x9f20d04). Its outer loop at 0x9f20dc0 runs while
  +0x2c0 & 0x187c0000 is not zero (bits 18 to 22, 27 and 28).
- The 6-step table at 0xabb524c has bits 22, 21, 20, 19, 18 and 28. Each match clears the bit and does a stage.
- Bit 27 is not in the table. With +0x2c0 = 0x0a000002, only bit 27 keeps the loop alive, so the thread spins.
- Writers that set bit 27 of +0x2c0: 0x9f23e04 (in 0x9f23680) and 0x9f28664 (in 0x9f28580). They set it after a read
  of the two bit words of a resource. No clear of bit 27 of +0x2c0 is in 0x9e00000..0x9fa0000 as an immediate
  (0xf7ffffff). The clear can use a mask in a register. Find it with a write watch on +0x2c0.
- While thread 131 holds bit 23, each other call of 0x9f20cc0 returns 0 at once.
- CORRECTION: 0x9f286c4 is not the end of a load. It is the shared return of 0x9f28580 and 0x9f28684 (retab).
- Next measurement: a write watch on inner+0x2c0 (thread, pc, lr, old and new value), and the two bit words of
  resource 0xcd2c353f. Then find which code must clear bit 27, and what it waits for.

## The cause of the load stop, measured with probes (2026-11-09, sw2-macos bde536dcf)

- CORRECTION to the section above: the table at 0xabb524c has 7 masks, and the 7th is bit 27. Index 6 of the pump
  clears bit 27 and scans the resource words (0x9f2100c). The re-set comes from the retry, not from a producer.
- The probes at the 14 places that set bit 27 stop at about 6.5 s. The scan at 0x9f2100c runs 8.4 million times.
- The scan calls CreateResource 0x9f27390 at 0x9f213e8 (w3 = nResFileID). It returns false for nResFileID 0x2dd1.
- On false, 0x9f215c4 sets bit 31 of +0x2c0, logs "CResourceDatabase::DeqCreate CreateResource failed.
  [nResFileID:%d]" (0xa6b132e, through the no-op 0x9f0f79c), calls 0xa677fb0(1000000) and tries again without end.
  0xa677fb0 does no SVC: the thread stays out of an SVC.
- Inside 0x9f27390, the failure log at 0x9f2792c is "can't create resource Name[%s] Hash[0x%08x]". The probe read
  Name "Unknown" and Hash 0x272c6efb at 10.54 s, on thread 132.
- Hash 0x272c6efb is the RomFS file 0x272c6efb.file of 924420.8 KB that the game reads at 7.56 s. So the game cannot
  create the resource of its largest file. Next: find why 0x9f27390 fails for it. Look first at an allocation of about
  903 MiB (the heap size, memory_fit_mode) and at the reply of the file read.
- The probe code is in logcls/experimentos/bit27/probe-bit27.diff (on top of pcs-at.patch, codegen half).

## The root cause and a test that ends the stop (2026-11-09, sw2-macos bde536dcf)

- The type 0x0d34474d ("TSRS" data, the sound bank 0x272c6efb.file) has a handler object with a null +0x38. Its init
  0x9f03738 (main thread, 6.33 s) calls 0x908b270, and that call gives -51 (0xffffffcd). So +0x38 stays null.
- In those 70 ms the game opens aud:u and the AudioOut, then calls hwopus GetWorkBufferSizeForMultiStreamExEx (cmd 9)
  two times: 48 kHz, 2 channels, streams 2 + stereo 0, and streams 1 + stereo 1.
- The runtime gave 0x8000 + 0x8000 for each stream (0x18000 and 0x10000). That is too large for the sound init.
- TEST (wt-test-switch2, not committed): sizes near Eden's (0x7f7c for each stereo stream, 0x55bc for each mono
  stream). The init gives 0, the threads KTSL2* run, the file reads go on, and the game shows its language menu at
  15 fps (90 s run). This confirms the theory sw2-hwopus-size (Eglantine adae763, bb5be44).
- The fix needs the formula of the console, not these constants.
- FIXED (2026-11-09): nukualofa sw2-macos bf77edaa3 "[audio] Give hwopus the console's work buffer sizes" (Ryujinx's
  formula, ExEx with no decoder state: 0x1ac0 and 0x1500 for this game). 3 runs of 90 s reach the language menu.
  main and feat/ounce still have the old 0x8000 sizes.

## The image is too dark or white on macOS (2026-11-10, MELHORIAS M640, now discarded there)

- After the hwopus fix, some scenes are almost black and others almost white, in a window and in the headless runs.
  The log gives no skipped draw. Examples: logcls/experimentos/bit27/tela-escura-2026-11-09.png and
  tela-branca-2026-11-10.png.
- Not the cause: --shadows=0, PR #1524 (mp/oot-fixes-1), and the commits 214f86443 and 6f6ae9f78 of mp/ounce2. With the
  roteiro, they give the same shots, frame for frame.
- Leads, not proved: an automatic exposure (a compute pass) that gets a wrong value. Also the log line "a stage's
  descriptor set (... 64 textures ...) is past this GPU's per-stage limits (31, 31, 16, 256)": MoltenVK takes 16
  sampled images per stage, and the game's programs use up to 64.
- To check: ask a player with the right image which GPU and OS they use. Linux or AMD points to MoltenVK.

## The reference video (2026-11-10): the 3D scene is missing, the UI is right

- logcls referencias/0400A3A01EE4C000/ holds 1 frame a second of the first 30 min of a gameplay video (not in git).
  referencia.py compara matches the captures of a run against it, by shape, with the brightness apart. The exploratory
  pass (SNX_EXPLORA) runs it in step 2.
- With the roteiro on sw2-macos 99fc15a1e: the Caution screen and the menus match (correlation 0.93 to 0.99, the same
  brightness to 2 of 255). From 0:17 of the video on, no capture matches.
- At "Rise and shine!", the video shows the 3D scene: a dark teal background, a spot of light and Ditto. The run shows
  only the dialog box on white (experimentos/bit27/referencia-rise-and-shine.png). The Pokedex scene of the video is a
  red Pokedex on the teal background. The run shows a white background and a dark Pokedex. The ruins scene (0:30 of the
  video, "Hohoho! I've found quite the haul") is black in the run, with its dialog.
- So the UI pass draws, and the 3D scene does not reach the screen: it is white or black. Look at the passes of the 3D
  scene (the render targets, the composition into the frame, the clear values) before the lighting math.
- Synced by the dialog lines (OCR of the video and of the captures, 2026-11-10): the run shows "Rise and shine!" at video
  0:32 and "Hm? Are you looking for something?" at 0:36, both on white. The video shows the 3D scene with Ditto behind
  the same lines (experimentos/bit27/referencia-hm-are-you.png). The brightness of the run is 79 of 255 above the video
  in those captures.

## A 4x1 target in each frame (the exploratory night of 2026-11-12 to 13)

- The probe draw-targets: at each present, 146 draws go to a target of 4x1 pixels at 41f090000, format c0 (a float
  format), beside the 1920x1080 targets (e0, d6). A target that small is how a game keeps its average brightness for an
  automatic exposure (inferred). The white scene fits an exposure value that the runtime gets wrong.
- Next: log the texels of that 4x1 target at the presents of the white scene (captures 79 to 146 of the roteiro), and
  find which program reads it and how. A value of 0 or NaN there makes the scale of the tone map wrong (inferred).
