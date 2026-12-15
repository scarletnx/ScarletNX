---
name: snx-run
description: "Run a recompiled game unattended and judge the result. It covers scripted button input, a timed exit, screenshots, the log, and repeat runs for intermittent crashes. Use it when you verify a runtime change or reproduce a bug. Use it also to check that a scene renders or to measure a crash rate. Use it when the user asks to run or test the game, and before any test that repeats. A save state reaches gameplay in seconds where a cold run takes minutes."
---

# Run the game

## One command

Use independent files in a test copy of a game's data folder. The file tree rejects symbolic links and hard links.

```bash
tools/run_game.py <id> --dump work/<Game>                 # 60 s with the default script
tools/run_game.py <id> --runs 5 --dump work/<Game>        # crash rate
tools/run_game.py <id> --seconds 20 --script "" --out "$SCRATCH/boot"  # boot only, no input
```

`<id>` is the folder of the game in `recompiled/`. For a game that an older version made in `games/`, it is the folder
there. The folder name is the title ID, or the name of the recompile (`scarletnx -r work/<Game> NAME`). `work/<Game>`
is the extracted dump.

`$SCRATCH` is the scratchpad directory of the session. Keep `--out` there, never in `/tmp` or in the repo. Without
`--out`, the script makes a new folder in `/tmp`.

The script runs the game from its folder, `recompiled/<id>/`. For each run, it writes `runN.log` and `runN.png`, which
is the last frame. The script converts `runN.png` from the `.ppm` of the runtime when Pillow is on the machine. If
Pillow is not there, `runN.ppm` stays and the script says so one time.

For each run, the script prints one line with these items:
- The exit code (or `timeout`).
- `ok`, the crash site or the `svcBreak` reason. The crash site is the signal from the `*** Crash` header and the
  `pc`/`lr` of the thread with the fault after it. `--dump` gives names to these addresses.
- The frame count with the average FPS over `--seconds`.

The script gives the options that it does not know (`--fps_limit=0`, `-v`...) to the runtime. Look at the picture
with the Read tool. A frame that "rendered" can still be black or garbage, and only the picture shows it.

For CPU time per frame, read process-wide CPU counters at each frame report.
Use the same reported-frame delta for the denominator.
Do not combine counters and frames from different time windows.

These are the runtime options behind the script, for a run by hand from `recompiled/<id>/` (`./<id> --seconds=60 ...`):

| Option | Effect |
| --- | --- |
| `--seconds=N` | Exit after N seconds. At exit, the runtime prints `frames=N hash=...` (the hash of the last frame) and writes `--shot`. The seconds count from the start of the game, after the shader load screen (`prepare_shaders=2`). That screen also ends after N seconds. The first run after a rebuild translates the shaders of the game again on that screen (seconds, or a minute in a big game). |
| `--frames=N` | Exit after N presented frames |
| `--shot=PATH` | Write a screenshot to `PATH.ppm` at exit |
| `--shot_every=N` | Also write a numbered screenshot every N frames (`PATH_0000.ppm`, ...). It needs `--shot`. |
| `--script=ms:hex,...` | Press buttons at those times. The runtime holds each press for 300 ms (`--press_len=ms` changes it). `Nf:hex` presses at the Nth presented frame instead. One press is a script of one entry: `--script=5000:1` |
| `--swkbd_text=TEXT` | The software keyboard answers TEXT and does not open a dialog |
| `--pause=at:len,...` | Pause the whole game at `at` ms for `len` ms. Each pause logs if guest memory and guest time stayed unchanged (`grep "pause:"`). |
| `--state_save=at:slot,...`, `--state_load=at:slot,...` | Save the game to a save state slot, or load a slot, at `at` ms (`grep "state:"`). A later run can load a slot that an earlier run saved. A slot that names a file (`0:/path/x.snxstate`) is that file. |
| `--state_check=at,...` | A save state round trip at `at` ms. The runtime saves, loads the state again immediately, and logs `state: check:`. The log tells if guest memory and guest time came back the same. |
| `-v` | Log every IPC call (`IPC <interface> cmd N`, `nn::audio::detail::IAudioOut` for an audout). The log gets very large, so use grep on it. |
| `--fps_limit=0` | No limit on the frame rate |
| `--game=PATH` | Run the game that PATH names, not the game that gives the runtime its name. `recompiled/<id>`, the folder, runs `recompiled/<id>/<id>_code.so`. The log, caches and captures still go to the folders of the game that gives the runtime its name. |

The time, screenshot, press and script options come from `platform/unattended.c`. The SDL3 and headless backends
share that file, so a headless build also takes `--script`. With `--seconds` or `--frames`, the window does not go
fullscreen. The SDL3 backend runs on Wayland when the desktop has it. `SDL_VIDEO_DRIVER=x11` runs it on X11 instead.
Test a platform change on both.

The buttons have these hex values: A 1, B 2, X 4, Y 8, L 40, R 80, ZL 100 and ZR 200. Plus is 400, Minus 800,
Left 1000, Up 2000, Right 4000 and Down 8000. Combine buttons with addition.

The values are 64-bit. Bits 40 to 47 push the sticks all the way. Bit 40 pushes the left stick to the left
(`10000000000`), 41 up, 42 right and 43 down. Bits 44 to 47 do the same for the right stick (`800000000000` is right
stick down). Bit 48 (`1000000000000`) is Home. It opens the menu of the game, and closes it.

While the menu is open, the scripted A, B and D-pad move in it, as the buttons of a pad do. The Save states page of
the menu holds the game while the page shows.

The default script of `run_game.py` is for the boot of one game to its first cutscene. It presses Plus at 15 s, A at
16 s, Plus at 18 s, then A at 21, 31, 36, 40 and 44 s. Any other game needs its own `--script`. With save data from
earlier runs, the screens come in a different order. Thus check the screenshots before you trust a script.

## Read the log

In a checkout, the log of the game is `recompiled/<id>/<id>.log`. A data folder keeps it in its state folder
(`docs/user/usage.md`, "Folders"). The game log and the run log grow to megabytes. Never print a log whole.

- `grep -n "Crash\|svcBreak\|FATAL" run1.log` finds the failure. Then use `sed -n` to read the lines around it.
- The log has no FPS line. To get the average frame rate, divide `frames=N` at the end of a `--seconds` run by the
  seconds. `run_game.py` prints it.
- `grep "vulkan:" run1.log | tail -3` shows a line for every 600 presents. The line gives the draws and the skipped
  draws. It also gives the compute dispatches and batches, with the time that the runtime waited on them, and the
  skipped dispatches. `WARN` lines with `vulkan: shader ... didn't compile` or `untranslated instructions` show bugs
  in the renderer.
- `video:` lines show NVDEC and VIC jobs. `romfs:` lines show the files that the game opened (movies are `.usm`).
- `threads.txt`, next to the log of the game, gives the state and wait of every guest thread. The runtime writes it
  again every 15 s. Read a hang from this file.
- `diag=1` in the `.ini` of the game saves the QMD and program of each new compute shader (the first 32) to
  `recompiled/<id>/captures/compute/`. F5 writes the state of every game thread to the log at any time.
- RenderDoc (the user installs it): `--renderdoc=$SCRATCH/cap --renderdoc_frames=500,800` captures those presents to
  `$SCRATCH/cap_capture*.rdc`. Each present is one guest frame. `45s` is the first frame after 45 s on the `--script`
  clock, which is steadier on a machine with a high load. The log says `renderdoc: captured present N`.

  RenderDoc has no Wayland surface. On Wayland, `vkCreateInstance` fails with VK_ERROR_EXTENSION_NOT_PRESENT. Thus
  run it with `SDL_VIDEO_DRIVER=x11`. The capture layer slows the game (to about 20 fps in one test). Thus pick
  presents that the run gets to. Expect a few hundred MB for each capture.

  Captures hold the textures and buffers of the game. They stay on this machine. A capture stops the GPU thread for
  seconds. A game can wait only 1 s for its frame fences and then continue. Such a game can crash a short time after
  a capture (one test game found its arena deleter lists overwritten). That crash comes from the capture.

  To replay from scripts, use the Python module of RenderDoc. The Arch package does not include it. Build it from the
  same tag with `-DENABLE_QRENDERDOC=OFF -DENABLE_PYRENDERDOC=ON`, outside the repo. Put its `lib/` on `sys.path`.
  With 1.46 on Arch, the configure works with
  `-DENABLE_GL=OFF -DENABLE_GLES=OFF -DENABLE_EGL=OFF -DENABLE_WAYLAND=OFF`. The module then builds in about
  10 minutes (it fetches its own SWIG).

  Run scripts with `PYTHONPATH` and `LD_LIBRARY_PATH` both set to that `lib/`. `ReplayController` lists actions
  (`GetRootActions`), saves targets (`SaveTexture`) and reads buffers (`GetBufferData`). It also has `PixelHistory`,
  `DebugPixel` with `ContinueDebug`, and `GetPostVSData`. A pixel trace of the samples of a pass finds the wrong input
  faster than a read of its SPIR-V. Under the layer, a game runs about 3x slower. Thus a scene comes later on the `s`
  clock and also in presents.

  Capture a few points across a long run.

For crash reports, use the `snx-crash` skill.

## Intermittent bugs

- One clean run proves nothing. Measure the rate before the fix and after it, with the same script and run count.
  Put both rates in the commit message (for example "crashed 4 of 6 runs before, 0 of 20 after").
- Save data from earlier runs (`recompiled/<id>/<id>_data/save/`) changes what the game does at boot. Do not compare
  a rate from one save state with a rate from another. To start fresh, move the save folder aside (outside
  `recompiled/`). Never delete it before you ask the user.
- Do not build or run a heavy job while you measure. Any change in speed changes the rate.
- Do the runs one after the other. Two games at the same time share the GPU and the saves.

## Save states for a fast loop

Use a state for every test that repeats: a load reaches gameplay in seconds where a cold run takes minutes. The
table above lists the flags. These rules add the workflow that the table does not carry.

**Look for a state that already exists before you save one.** The folder usually holds states from earlier work, and a
state is 2.3 GB and a minute to write.

`scripts/state-info.sh <game folder>` reads the 512-byte header of each state, with no load and no write. It prints the
guest time of the save, the title, the layout, the ABI, the runtime that wrote it, and the thumbnail size. It ends with
a verdict. The verdict compares the header with the game folder's `<id>.abi` and with this source tree's layout. So you
learn before a run, not after one, that this build cannot load the state.

Treat a player's states as read-only. A load changes nothing on disk, so a state that holds the scene you need is free
to use. A save is different: see "Slots, and the player's states" for the slot that has no file, and for the count to
put back.

- The clock counts from the run's start, not from the guest's time.
- A refusal names its cause: a movie that a state cannot hold, local play with other people, or an NVN queue that still
  has work. Choose another moment.
- A socket never blocks a save. A state holds no connection, and the game opens another after the load.
- On a host with 16 KiB pages the load copies pages into guest memory. It works and it takes seconds. The alias pool
  cannot exist there, so the copy path is the one that runs.
- A loaded state can still abort with `nn::diag 2010-0212` while the NVN restore is incomplete. That is a defect of the
  restore, not of the state. Name it as such in the report.

### What a state holds, and when a replay tells the truth

A state holds the guest, in seven sections: `HLE HEAP GPU VIDEO NVN SURF TEMP`, plus guest memory and the files it had
open. The GPU section goes as the guest wrote it: channel bytes, the queue's items in order, each job's entries, the words
fetched at submission. It also holds the submission scans and the copy snapshots. What the renderer derives from that work stays out.

So a replay is exact for what the guest asks the GPU to do, and for the frame rate of that work.

A replay is not exact for anything that grows across a session. That includes heap fragmentation, residency, queue depth, and a shader
or pipeline cache that a real run fills. A replay can therefore run faster than the session it came from, because the
cache stays warm. That is a false negative for startup cost, never proof that a stall ended.

### Bug investigation: the loop a session should use

A bug investigation is the case where the boot costs the most, because every question needs the same scene again.

1. `scripts/state-info.sh <game folder>` and pick a state at or before the scene of interest.
2. `scripts/state-run.sh <game folder> load <ms>:<slot> --seconds=<n> --log=<level>` once, and confirm `state: loaded`.
3. Every later question is the same command with one setting or one build changed.

**A fault that repeats at a moment becomes a state.** When the log shows the failure at a repeatable time, that time is a
save point, not a destination:

1. Take the time from the run that failed: the `perf:` lines, the frame count in `shown in all`, or the guest clock.
2. `scripts/state-run.sh <game folder> save <ms>:<slot> --seconds=<a little more than ms>`, with `<ms>` a few seconds
   **before** the failure and a slot that holds no file, above the player's `state_slots`.
3. Load it for every later test: `scripts/state-run.sh <game folder> load <ms>:<slot>`. The fault is then seconds away, not a
   boot and a route away, and one run per question becomes several a minute.
4. Delete the state when the work ends, and put `state_slots` back.

**If a pre-fault state does not reproduce the fault, that is a result about the fault, and it narrows it.** A state
holds the guest and the GPU work as the guest wrote it, plus the memory it had. It does not hold the host's shader and
pipeline caches, the device's own state, the session's history or the host's load.

**Randomness is the exception to that result.** A state fixes the guest's memory, not the game's next random number if
the game draws it from the host. The seed can come from the host: the host clock, host entropy, an uninitialised word,
or a generator the runtime feeds from the host.

A fault can depend on where the wind blows, which way an AI turns, or which of two branches a random draw takes. A whole
sequence of replays that start from the same state can then miss it, even though the cause is inside the guest. So a
state that misses such a fault proves **nothing** about the guest side.

What to do about it:
- Find out what the runtime gives the game for randomness: `svcGetSystemTick`, `svcGetRandomBytes`, `nn::csrng`'s
  `GenerateRandomBytes`, `randomGet`. `rg -n "RandomBytes|randomGet|csrng" src/` names them, and the implementation says
  whether the seed comes from the host or from the guest's own clock. **On this runtime `nn::spl`'s `GenerateRandomBytes` is
  OpenSSL's `RAND_bytes`**, so it is host entropy and a state does not hold it.
- This base has no seed setting for that service (`grep -rn random_seed src/` finds none), so a state replay and a cold
  run draw different numbers. When a fault could depend on a random draw, say so in the report.
- A guest-clock seed is inside the state and replays identically. A host seed is not, and a replay's draws differ.
- With a host seed, a missed fault is not evidence. Measure cold runs and give a rate.

So a state that does not reproduce the fault **eliminates everything the state does hold**, when the fault does not also depend
on randomness. The steps below assume that you made that check.

So a state that does not reproduce the fault **eliminates everything the state does hold**. That covers the guest's code
and data, its memory, its command buffers, its scene, and the driver work through them. What remains is the short list
above.

Say which class the fault is in. Then test the host side directly: clear or warm the caches, change the driver, or
measure a cold run's rate over several. (MoltenVK is the other implementation of the same API.) For that issue a state is
not a valid instrument, so measure with cold runs and give the rate. Do not tune the state until it fails, and do not
conclude that the fault ended.


Two things make a load look broken when it is not. First, the runtime schedules the load on the run's clock
(`--state_load=500:1` means 500 ms after the run starts). Second, a runtime structure that changed size since the last
save makes the state refusable. The first is a number to change. The second is a reason to save a fresh state, not to go
back to cold boots.

A run that hangs before its scheduled load is the separate guest-park fault. Stop it with `pgrep -x <id>` and a `kill`.

### What a state does not hold

A state holds guest memory and the GPU work as the guest wrote it. These stay on the host, and each one can mislead a
measurement:

- **Host caches.** Shader and pipeline caches, compiled binaries, residency and descriptor state are not in the state. A load
  finds them warm, so its first frames are cheaper than a cold start's. Do not measure startup or pipeline cost from a
  replay.
- **Host handles and sockets.** A state stores no connection and no file that the runtime holds open on the host. The game
  opens another after the load, and the runtime keeps the live sockets and shared-memory views it already had.
- **Renderer-derived state.** Surfaces, render passes, argument tables and owned buffers are rebuilt on demand. The frames
  right after a load are not representative. Drop them from a rate.
- **Time and rhythm.** The load itself takes seconds (about 8.5 s for 2.3 GB on a host with 16 KiB pages). The frame
  rhythm of the host is not part of the state.
- **The build's layout.** A runtime structure that changes size or order makes every older state refusable
  (`another layout, or is damaged`). That is a warning about the build, not about the state. Save again after such a change.
- **Host threads.** Thread wakes, core placement and races resume from the guest's state, not the host's. A replay can
  still win a race that a cold run loses, and the reverse.

Say which kind of run produced a number. A replay answers "which work, in what order, and at what rate for the guest". A
cold run answers "does it survive a session".

**A replay that does not hit the bug does not clear the bug.** Some faults need what a state does not hold. They include
a stall that needs many frames of accumulated work. They also include a device lost that depends on the session's
history, and a fault under a full GPU queue or a loaded host.

A load can run the same code and never see them. That is a result about the state, not about the fix:

- Say it in the report: which symptom a replay reproduced, and which one it did not.
- For a symptom that needs the session's history or the host's load, go back to cold runs. Measure the rate over several
  of them (the "Intermittent bugs" rules above).
- Do not close an issue because a replay is clean.

Rules:
- Use a replay to bisect guest work: which pass, which draw, which shader.
- A cold run judges a cold start, a memory fault, or a device lost that depends on session history. Skip it when a replay
  shows the same symptom at the same point.
- Say which kind of run produced a number, in the report and in a commit message.

### Slots, and the player's states

A state lives in the game folder as `states/<id>.<slot>.snxstate`, about 2.3 GB each. `state_slots` in the game's `.ini`
(`config/recompiled/<id>/<id>.ini`) is how many slots the player has: 1 to 32, ten by default.

**The states and the `.ini` belong to the player.** These steps keep them intact:

1. **Look before you choose.** `ls "<game folder>/states"` and write down the slots that already have a file. A slot in use
   is never yours, even when it is one that sounds spare.
2. **Take a slot that has no file.** Prefer a number above the player's `state_slots`, so the two sets cannot meet.
3. **Let the helper raise the count.** `scripts/state-run.sh <folder> save AT:SLOT` (and `load`, `check`) records
   `state_slots`, raises it to `SLOT` for that run only, and puts the exact value back afterwards. It prints
   `state_slots N -> M for this run` and `state_slots back to N`.
   - If you must edit the `.ini` yourself, copy it aside first and `diff` it after the run, so the number ends where it
     started.
   - The helper also writes the player's number beside the `.ini` as `<id>.ini.state-run`. A run that a kill ends before
     its trap heals at the next start: `state-run: the last run did not finish, state_slots back to N`. A test with a
     stub program, a kill -9 and a second run checked that, not a read of the code.
4. **Delete only what you made.** At the end of the work, remove the `states/<id>.<slot>.snxstate` files that this session
   wrote, and no others. Check that `state_slots` reads the number you recorded at step 3.
5. **Say the numbers.** The report names the slot you used, the `state_slots` value before and after, and which files you
   deleted. The player reads that to trust the folder.

Disk space is the reason this section is exact. A state is about 2.3 GB, and `scripts/state-info.sh <game folder>` ends
with the count and the total the folder holds. Before you save one, look at that total and at the free space
(`df -h` on the folder). Delete a state the moment another test does not need it, and at the latest when the work ends:

- Delete only the files this session wrote, and only the slots you recorded before you wrote them. That recorded list is
  the whole test. A slot that already held a file when you started belongs to the player, whatever its age or name says.
  If you did not write the list down before you saved, you cannot tell which files are yours, so delete nothing and say so.
- Keep every state the player made, even after this session no longer needs it. A player's state is not garbage because you
  did not create it.
- The report names what remains: the slot you used, the files you deleted, the total before and after, and `state_slots`
  as you found it.

## Stop a game

Run `pgrep -a` with the first 15 characters of the title ID (Linux keeps 15 characters of a process name). Then run
`kill PID`. Never use `pkill`, because it matches the shell that runs it.
