# The AGB board

## Index

* [Layers](#layers)
* [Playing](#playing)
* [Status](#status)
* [The display device](#the-display-device)
* [The sound hardware](#the-sound-hardware)
* [The memory map](#the-memory-map)
* [The HLE BIOS](#the-hle-bios)
* [The recompiled ROM](#the-recompiled-rom)
* [The ROM header](#the-rom-header)
* [Save states](#save-states)
* [Tests](#tests)

`scarletnx-agb` is the Game Boy Advance system type. It loads a GBA ROM image
(`.gba`) onto an emulated AGB board, the codename of the console's hardware, and
runs it with the same static recompiler the other system types use. The board
library under `src/agb/` is CPU-only: it links `scarletnx-common` and nothing of
`src/nx/` or `src/gnuabi/`, so the board builds without the Switch runtime's
graphics and media packages. Its runner's save states take the Switch's state
file (`src/nx/runtime/state_file.c`, the `snx_state_file` library). Its files whose header names the mGBA contributors
are MPL-2.0 ([Licenses and credits](../../CREDITS.md)).

```sh
cmake -S . -B build/agb -DSNX_BUILD_NX=OFF -DSNX_BUILD_AGB=ON
cmake --build build/agb
build/agb/scarletnx-agb Game.gba
```

`scarletnx-agb` is also a menu entry of `scarletnx-gui` ("Load GBA/MultiBoot ROM"), next
to the Switch, Linux and 3DS loaders.

## Layers

| Layer | Code | Documents |
| --- | --- | --- |
| Loader | the ROM and its header (`src/agb/cartridge/`) | [The ROM header](#the-rom-header) |
| CPU | the ROM's ARM and Thumb code through the block compiler (`src/agb/cpu/`, `src/common/cpu/arm/`) | [The recompiled ROM](#the-recompiled-rom) |
| Kernel and HLE | the BIOS calls as board routines (`src/agb/bios/`), the board's memory, DMA, timers and saves (`src/agb/board/`) | [The HLE BIOS](#the-hle-bios), [The memory map](#the-memory-map) |
| GPU | the display device, drawn on the CPU (`src/agb/ppu/`) | [The display device](#the-display-device) |
| Audio | the sound hardware and its mixer (`src/agb/apu/`) | [The sound hardware](#the-sound-hardware) |
| Input | the keypad from the keyboard, the gamepads and the on-screen controls (`src/agb/runtime/host.c`) | [Playing](#playing) |
| Platform | the SDL window and the run (`src/agb/runtime/`), and the host layer that every driver shares (`src/common/platform/`) | [Build](../../dev/build.md) |

## Playing

`scarletnx-agb` takes the [common options](../../user/usage.md#common-options) that fit it: `-r`, `--game`, `--data`,
`--outdir`, `--output`, `--frames`, `--shot`, `--script`, `-f`, `-h` and the recompile's (`-O`, `--jobs`, `--chunk`,
`--jit-cache`, `--jit-only`, `--keep-ir`, `-q`), each value as `--option VALUE` or `--option=VALUE`. A ROM's code is
one module compiled on one thread as one unit, so `--jobs`, `--chunk` and `--aot-threads-most` change nothing, which
the recompile says; `--jit-cache` names another game folder's `<name>_code.map`, and `--jit-only` plays with no
module. A stop (a ROM it cannot read, code it cannot run) shows the error's panel
([When a game stops](../../user/usage.md#when-a-game-stops)), unless the run is a recompile, headless or has a number
of frames.

A MultiBoot ROM (`.mb`) is a program the console receives through the link cable, as a GameCube game or another
console sends one: `scarletnx-agb Program.mb` plays it with no cartridge, from EWRAM, where the BIOS puts it (256 KiB
at most), starting at 0x020000C0 when that word is not zero, else at EWRAM's start, as mGBA does. It has no save
memory.

`scarletnx-agb Game.gba` plays the ROM in a window four times the console's
screen, scaled by whole steps when it is resized, with the console's sound and
its 59.73 frames a second. `-f` (or `--fullscreen=1`) starts it fullscreen, and F11 or Alt+Return
switches. Esc twice within 3 seconds closes it (the runtime's keys, as a Switch game takes them:
[On-screen controls](../../user/usage.md#on-screen-controls)), a first press warning on the
terminal and in a line over the game, as a Switch game's notices show. The screen goes through Vulkan, as the
other consoles' windows, where the host has a Vulkan 1.3 device that presents to the window; without one, through
SDL's renderer, which the start says, the same pixels either way. The keyboard is the Switch runtime's: the arrows are the D-pad, X or
Space A, Z B, Q L, E R, Enter Start and Backspace Select. A gamepad's buttons are
where the console has them (A east, B south), its shoulders and triggers L and
R, its left stick the D-pad. The ten keys are on the screen too, over the picture, for fingers and
the mouse's left button ([On-screen controls](../../user/usage.md#on-screen-controls)): shown on a touch
screen while no gamepad is connected, or as `--controls=` says, their layout edited with F2.
`--script ms:hex,...` presses keys unattended, as the
3DS and Vita drivers take it: each press at its time in ms from the start of the
run, by the console's frames (the same with a window or without), its keys in
KEYINPUT's bits (1 A, 2 B, 4 Select, 8 Start, 10 Right, 20 Left, 40 Up, 80 Down,
100 R, 200 L), held for `--press-len=` ms (300). `--gba-color=gba` (the default)
shows the colours as the original GBA's unlit screen did, near's color emulation
formula; `--gba-color=raw` as the game writes them, as mGBA without a shader
(Settings > GBA > Colors).

The game's folder is `recompiled/<name>/` of the data folder (`--data`, else the
user's), named after the ROM's file, or `<name>/` of `--outdir`, or the folder
`--output` names. It holds the
module, the save (`<name>.sav`), a copy of the runtime named after the game
(`<name>`, `<name>.exe` on Windows), the DLLs beside that copy on Windows, which
the copy loads, and `<name>.ini`, whose `source=` names the ROM and `system=gba`
the console the launcher plays it with, as a 3DS or Vita game's folder does;
the ROM's folder stays as it is. The copy plays its game
alone, from the ROM its `.ini` names, and `scarletnx-agb --game=recompiled/<name>`
plays it the same way; `-r` compiles the module again without playing. A build
copies its runner beside every GBA game again (`cmake/deploy.cmake`), which it
tells by that `system=gba`. A
`<ROM>.sav` beside the ROM, which another emulator keeps, is read once, when the
folder has none. What the game writes to its SRAM or flash reaches the disk a
second after it writes, and when the window closes.

## Status

The board is under construction, piece by piece:

| Part | State |
| --- | --- |
| Cartridge and ROM header | done: header parsing and validation |
| Memory map | done: every region and mirror, the I/O window as plain storage |
| HLE BIOS interface | mostly done: the software interrupts run as board routines, the waits and sound driver stubs |
| PPU and display | done: the text, affine and bitmap layers, sprites, windows and blending |
| APU (audio) | done: the four PSG channels, the two FIFOs at their timer's rate and the stereo mixer |
| Keypad (HID) | done: KEYINPUT and the KEYCNT interrupt, from the keyboard, the gamepads and the on-screen controls |
| Save memory | SRAM and flash, kept in the game's folder; EEPROM not yet |
| CPU, DMA, timers, interrupts | done, and the BIOS's IntrWait waits for the game's handler to flag the interrupt |
| Serial (link) | no cable: answers as a console with none plugged, where a transfer that waits for a partner never ends. With `gba_mobile=1` the Mobile Adapter GB is on it (libmobile, `src/agb/board/mobile.c`): each byte or word the game clocks in the Normal mode gets the adapter's answer, for REON's service |

A ROM is recompiled when it is loaded, the same process the other system
types use, and runs on the board from its native module.

## The display device

`ppu/ppu.c` owns the LCD controller's registers at 0x04000000 and its timing,
308 dots of four cycles a scanline and 228 scanlines a frame, with the blanking
flags in DISPSTAT and the vblank, hblank and vcount interrupts. Each visible
line is drawn into the 240 by 160 RGBA frame the host presents: the text,
affine and bitmap background layers, the sprites with their affine forms, the
windows, and the colour special effects (alpha blending and brightness). Mosaic
is the one display feature still missing.

## The sound hardware

`apu/apu.c` owns the sound registers and the mixer: the two square channels with
their envelopes, length counters and sweep, the wave channel with its two banks
of four bit digits, the noise channel with its feedback register, and the two
direct sound FIFOs the audio DMA fills. The mixer samples at 32768 Hz and
produces the interleaved stereo stream the host plays, with the SOUNDCNT_L and
SOUNDCNT_H volume and panning settings applied.

## The memory map

`board/memory.c` owns the address space the CPU will run on: work RAM (256 KiB
at 0x02000000 and 32 KiB at 0x03000000), the palette, VRAM and OAM, the save
memory at 0x0E000000 and the cartridge window at 0x08000000, each with the
mirrors the console decodes. The I/O window at 0x04000000 is plain register
storage so far. The devices replace their registers with real behaviour as they
land.

Some reads see the bus rather than memory. The BIOS can only be read by the
BIOS itself, so a read from anywhere else returns the opcode the BIOS fetched
last. That opcode is fixed for the four ways control leaves the BIOS (after the
boot, after a software interrupt, inside an interrupt handler, after its
return), and the board keeps it in `AgbBoard.bios_prefetch`. Each of the three
cartridge windows holds the image once. Past the image the cartridge drives no
data and a read returns the halfword address the cartridge latched, address / 2.
A 32 KiB SRAM has no 16th address line, so it repeats twice in the 64 KiB save
window.

## The HLE BIOS

The console's BIOS is not shipped with the emulator. The software interrupts run
as board routines (`bios/bios.c`), the way the Switch runtime turns SVC calls
into HLE and the GNU ABI runtime turns `SVC #0` into Linux system calls. Div,
Sqrt, ArcTan and ArcTan2 compute in fixed point, CpuSet and CpuFastSet move
memory, the LZ77, Huffman, run length and difference calls decompress,
BitUnPack widens packed fields, and BgAffineSet and ObjAffineSet build the
rotation matrices.
RegisterRamReset clears the memories it is asked to and puts the registers back
to the BIOS's values (RCNT 0x8000, SOUNDBIAS 0x200, the affine identities), and
SoftReset starts the machine again from EWRAM or the cartridge, as the byte at
0x03007FFA says. Halt and Stop halt the machine until an interrupt, and
IntrWait and VBlankIntrWait until the game's handler flags it in the BIOS's
flags at 0x03007FF8. SoundBias and the sound driver's calls are known stubs.
Each call takes the time the code of mGBA's HLE BIOS takes for it, replayed on
the same bus (`bios/bios_time.c`): its dispatch, the math's and LZ77's stall,
CpuSet's and CpuFastSet's loops, Halt, and IntrWait, whose return comes 5 cycles
later on the console.

Angles are turns in 16 bits, the way the BIOS counts them, and the affine matrix
drops the low byte of the rotation angle, giving 256 steps around the circle.
The trigonometry cuts its sines toward zero in 1.14 fixed point, as the BIOS's
own table has them, and BgAffineSet's start point comes from that matrix.

## The recompiled ROM

`cpu/recomp.c` takes the ROM's ARM and Thumb code through the host's native back
end, block by block (`src/common/cpu/arm/aot.h`; the recompile says how many it made, and why it refused one). It
links the objects with the helpers they call (`armlib.c`) into a native module with the recompiler's own linker
(`src/common/cpu/recompiler/object/link.c`), as the Switch's 32-bit modules are: no C
compiler is needed. Loading a ROM does this
automatically and caches the module in the game's folder as `<name>_code.so`,
as the NX system type caches `<Game>_code.so`; `-r` rebuilds it. Blocks the
discovery step does not reach, a branch through a register or the instruction
after one the board interpreted, are compiled when they are first dispatched.
The miss starts a discovery walk of its own, and each block it finds is
compiled in the process at its first dispatch (`src/common/cpu/arm/exec.c`), so
a miss costs that block and not the whole ROM.
When the run ends, the blocks it compiled are kept in the map as hints, at once,
as the 3DS and Vita drivers keep theirs: the next run compiles them again in the
process when it reaches them, and a recompile (`-r`, R in the launcher) builds
every block the runs reached into the module. A block built from RAM
runs while RAM holds the words it was built from, and is built again once the
game writes over them; the map names the ROM's hash, and a map of another ROM is
refused with both.

The CPU state is the recompiler's `SnxArmCPU` on a flat window (`cpu/memmap.c`)
where the board's regions live at their canonical addresses with the console's
mirrors mapped to the same pages, so generated code reaches everything with
one pointer add. Each region is a host memory object (`src/common/memory/host.c`,
as the 3DS's RAM) mapped at every mirror at the host's page size; a host whose
pages are past 32 KiB keeps each mirror as RAM of its own, and the runner says so. The blocks are compiled with the backend's ARM7TDMI profile
(`src/common/cpu/arm/README.md`), which follows the console's CPU where ARMv8-A
differs (rotated misaligned loads, PC + 12 stores, POP {pc} without
interworking) and sends the BIOS, I/O window, palette, VRAM, OAM and save memory
accesses to the board's bus hook. The privileged instructions the recompiler refuses, the mode
switching MSR/MRS forms, SWP and the exception return, are interpreted against
the banked register state. Software interrupts go to the HLE BIOS and
interrupts follow the entry and return the BIOS stub performs. The board starts
with the registers as the BIOS leaves them (forced blank, the serial port's
general purpose mode, the sound's bias at its middle, POSTFLG), which a game reads
to tell a link boot from its own. A block's time is replayed from the trace it
leaves (`cpu/timing.c`, NanoBoyAdvance's model of the bus): each fetch, load and
store at its region's wait states from WAITCNT, the cartridge's prefetch unit
and the internal cycles. An access to the I/O window first runs the board up to
its own cycle, so a timer read, a DMA or an interrupt lands inside the block
where the console has it; near an interrupt the block runs an instruction at a
time. The save memory width rules are approximations.

## The ROM header

Every GBA ROM image starts with a header the cartridge presents to the console:
an ARM branch at offset 0, the boot logo, the title at 0xA0, the game code at
0xAC, the maker code at 0xB0, the fixed byte 0x96 at 0xB2 and the complement
check at 0xBD over the title block. `cartridge/cartridge.c` validates the branch,
the fixed byte and the complement check, and keeps the parsed fields beside the
image. A ROM the console would reject is refused with the failing byte named.

## Save states

A state is the whole console at one moment, in the Switch's state file
(`src/nx/runtime/state_file.h`): the header and the 320 by 180 thumbnail the
launcher and the game's menu read, then three sections, each with a hash of the
names and types of what it holds (`src/agb/runtime/state.c`):

| Section | What it holds |
| --- | --- |
| BOARD | the `AgbBoard`: the devices' registers, the display's frame, the timers, DMA, the sound's channels and FIFOs, the cartridge's clock and save chip's protocol |
| CPU | the `AgbCpu`: the registers and their banks, the bus and the prefetch unit, the BIOS's time owed |
| MEMORY | EWRAM, IWRAM, the palette, VRAM and OAM |

The runner keeps what is its own: the cartridge image (the header names the ROM
by its FNV-1a, as the recompiled module's map does), the flat window, the
`gba_color` setting. The cartridge's save memory is the game's save file,
`<name>.sav`, as a Switch game's save files are: a state does not hold it, and a
load leaves it as it is. The recompiled blocks are no part of a state: a block
built from RAM a load changed is built again at its next dispatch.

`snx_agb_state_save` and `snx_agb_state_load` (`src/agb/runtime/state.h`) take
the board and the CPU between two frames. A load reads and checks every section
before it changes anything, and refuses another ROM's state (both hashes named),
another `SNX_AGB_STATE_VERSION` (both versions named), a section of another
layout (both hashes named), and a file that is damaged or cut short. The test's
ROM, which keeps every device busy, makes a state of 306 KiB, 225 KiB of it the
thumbnail, saved and loaded in a few milliseconds (`agb_state`).

## Tests

The board's unit tests are `tests/agb_*.c`. `agb_state` (`tests/agb_state.c`)
runs a ROM it makes, saves a state, and checks that the 30 frames after a load,
in the same machine and in a fresh one, give the same pictures, sound and state
word for word as the run that went on, and that a state of another ROM, version
or layout, damaged or cut short, is refused with the machine left as it was. A test build also downloads
[jsmolka's gba-tests](https://github.com/jsmolka/gba-tests) (pinned in `cpmfile.json`)
and runs each ROM as a test of its own, `agb_gba_<rom>` (`tests/agb_gba_tests.py`).
The ROMs check the ARM and Thumb instruction sets, the BIOS's open bus, the
memory map, the save memory and the display. A self-checking ROM leaves the
number of its first failed test in a register, which `scarletnx-agb --registers`
prints at the end of the run. The display ROMs are checked against the picture
their source draws.

It downloads [DenSinH's FuzzARM](https://github.com/DenSinH/FuzzARM) too, five
ROMs of 10000 random ARM and Thumb instructions each, `agb_fuzzarm_<rom>`
(`tests/agb_fuzzarm.py`). A ROM whose instructions all gave the values its
generator computed ends in the loop after its tests with "End of testing" alone
on its top line; one that met a difference waits for a key with the instruction
on its screen.

With `-DSNX_TEST_AGB_MGBA_SUITE=ON` it downloads mGBA's test suite too (the ROM of
mgba-emu/suite `e694203`, pinned in scarletnx/mgba-suite-rom's release), its 13
sections each a test, `agb_mgba_<section>`, labelled `mgba-suite`
(`tests/agb_mgba_suite.py`). Its results were measured on the console; a section
short of all of them passes at the count it reaches today, its issue named, and
fails at any other. It is off by default: the 13 take about 90 s.

```sh
ctest --test-dir build/agb -R 'agb_(gba|fuzzarm)'
ctest --test-dir build/agb -L mgba-suite    # with SNX_TEST_AGB_MGBA_SUITE=ON
```
