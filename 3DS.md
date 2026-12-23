# The 3DS target

`make 3ds` builds *Sonic Adventure* for the New 3DS: the game's C, as the PC's
native slice compiles it, with devkitARM for the console's ARM11, linked with
the engine's runtime core, SA1's adapter and client, and a citro3d backend for
the PICA200. The matching reconstruction and the Dreamcast port are untouched:
`make` and `make dc` read none of the 3DS target's make file or sources.

[ENGINE.md](ENGINE.md#build-goals) lists every build goal, and
[PORTS.md](PORTS.md) covers the Dreamcast port.

## Quick start: from your disc to a New 3DS

You need your own copy of the game: the Japanese release, HDR-0001, version
1.007. Nothing from the disc is in this repository, and nothing the build
makes from it may be shared.

1. Put the disc's files in `orig/`, named as on the disc (`1ST_READ.BIN`,
   `LOADER.BIN`, `SONICADV/` and the rest), or its `.gdi` and tracks.
2. Enter the tools: `nix-shell` in the checkout on Nix or NixOS. Elsewhere,
   install GNU make, Python 3, clang, a C++ compiler, curl, ImageMagick,
   ffmpeg (for the CIA's movies) and patchelf (the last for NixOS's loader
   only).
3. `make devkitarm` fetches devkitARM through Nix ([The toolchain](#the-toolchain)).
4. `make pc` reads the disc into `build/gen/`, which the 3DS build reads, and
   builds the PC game on the way.
5. `make 3ds-cia` builds `build/3ds/sa3ds.cia`, about 1.2 GB with the disc's
   files inside it.
6. Copy the CIA to the SD card and install it with a title manager such as FBI
   on a New 3DS (or New 2DS XL) with custom firmware. Put the DSP's firmware at
   `3ds/dspfirm.cdc` (DSP1 dumps it), or the game is silent.

The game runs from the HOME Menu with no settings. An Old 3DS lacks the memory
and refuses it. `sa3ds/game.log` on the SD card holds each run's log, which is
what to send with a bug report.

## Goals

| Command | What it builds or checks |
|---|---|
| `make 3ds` | `build/3ds/sa3ds.3dsx`, and the probe |
| `make 3ds-image` | `build/3ds/sa3ds.3dsx` alone |
| `make 3ds-cia` | `build/3ds/sa3ds.cia`, which a title manager such as FBI installs to the HOME Menu |
| `make 3ds-sd` | an SD card's tree under `build/3ds/sd` (`3DS_SD=DIR` for another) |
| `make 3ds-probe` | `build/3ds/sa3ds-probe.3dsx`, which needs no disc |
| `make 3ds-check` | Which sources compile, and which wait on the disc |
| `make devkitarm` | devkitARM from devkitNix, linked as `tools/devkitpro` |

The image reads the disc's data under `build/gen/`, which `make pc` writes from
the disc in `orig/`. The host tools it runs need GNU make, Python 3 and a C++
compiler; on NixOS, `nix-shell` in the checkout gives them (`shell.nix`).

The `.3dsx` and the `.cia` hold data from your disc in their RomFS, and the
icon is the disc's label, and the banner the game's logo from the disc's web
pages (`ICO_ADV.GIF`) with the opening of its title theme
(`engine/3ds/host/art.cpp`), so they are for your own use: don't share them. A
picture of your own at `art/3ds/banner.png` (which git ignores) takes the
logo's place, fitted to 256 by 128 on clear.
The icon can't be clear: the HOME Menu's icons hold no alpha, so the label
lies on white.

The CIA's exheader is a New 3DS title's: platform SNAKE with a KTR- product
code, the Old 3DS's standard 64 MB mode, and the New 3DS's 124 MB, 804 MHz and
L2 cache. Its icon carries no New 3DS only flag (0x1000), which an Old 3DS
refuses a title for: the probes below got 124 MB with it and without. A
title ID marked New 3DS only (`000400002F5A3100`, makerom's `UseKtrProgramId`)
fails to install with AM's 0xD8E0806A, so the ID stays `000400000F5A3100`. An
Old 3DS mode other than the standard one, a developer unit's layout, made the
HOME Menu restart the console to launch it. Where a console gives the game too
little memory all the same, it says so on the screen, with the figures.

The exheader also maps the DSP's memory and VRAM, as devkitPro's template
does: Azahar maps them for any title, a console only for one that asks, and
without the DSP's the game stopped at its first sound, a data abort the HOME
Menu reports as "An error has occurred ... The system will now restart". The
game's own log, `sa3ds/game.log` on the SD card, names such a fault.

`make 3ds-probes` builds `build/3ds/probes/probe-{flag,plain,big}.cia`, the
probe under the game's exheader with its own title ID: with the icon's flag,
without it, and with the game's 46 MB of data. Each writes its memory mode and
limit to `sa3ds/probe-<name>.log`, which tells a launch the exheader fails
from one the game fails.

The CIA takes makerom (Project_CTR's) and bannertool (carstene1ns's fork),
which nixpkgs doesn't package: `make 3ds-cia` fetches each release's Linux
build into `tools/3ds-tools/`, checks it by its sum, and on NixOS patches its
loader with patchelf, so run it in `nix-shell`. The CIA's exheader asks for the
New 3DS's 124 MB, 804 MHz and L2 cache (`engine/3ds/sa3ds.rsf`). The CIA also
carries the disc's files in its RomFS, about 1.1 GB in all, so it needs nothing
on the SD card but the DSP's firmware; the game reads `romfs:/disc` where it is
there, and else the SD card's `sa3ds/disc/`, as the `.3dsx` does.

## Running it

The 3DS wide projection uses the top screen's 5:3 aspect. For a 640 by
480 source projected to 400 by 240, the horizontal scale is 0.8, so each
axis maps to half a physical pixel per source pixel. The same scale drives
visibility tests. The demo and recording rules still select the 4:3 window.

To add English, put a US disc descriptor and its tracks under `orig-us/`
and run `make us`. The importer accepts a CUE or a GDI with a raw 2352-byte
data track starting at sector 45000 and offset zero. Copy `build/us/` to
`sa3ds/us/` for SD builds. The CIA build includes it beside the disc.
English voices and text default on with these files. Unmatched lines keep
the original audio or text. New VMU game transfers use the English
`SAMP_LCD.PRS` when available. An existing VMU game keeps its language.

In the Chao Garden, tap the VMU display to switch between the tinted LCD and black-and-white
Digital palettes. The choice lives in `sa3ds/vmu-display.txt`, separately
from the memory card. In VMU GAME, press A+B to start Chao Adventure and
hold SELECT for MODE to save and exit.

The SD card holds:

| Path | What |
|---|---|
| `3ds/sa3ds.3dsx` | the game, which the Homebrew Launcher lists (not needed with the CIA installed) |
| `sa3ds/disc/` | the disc's files: `1ST_READ.BIN`, `SONICADV/` and the rest (not needed with the CIA) |
| `3ds/dspfirm.cdc` | the DSP's firmware, which DSP1 dumps; without it the game is silent |
| `sa3ds/card.bin` | the memory card, which the game makes on its first run |
| `sa3ds/game.log` | the run's log |
| `sa3ds/settings.txt` | optional settings, below |

`settings.txt` takes a setting a line:

| Line | Does |
|---|---|
| `voices japanese` | use the original voices even with the US files present |
| `text japanese` | use the original text and VMU program for new transfers |
| `stage N` and `act N` | begin that act as the opening ends, as the PC's `make play` does (`stage 1` `act 0` is Emerald Coast) |
| `keys PATH` | play a script of keys, as the PC's `--keys` does |
| `keyclock frames` | time the script of keys by the game's frames (each counts its interval's vsyncs) in place of the vsyncs as they pass, so a frame that runs late, as on an Old 3DS or while a screenshot writes, moves no later line. Scripts recorded under one clock replay only under the same clock. Under Azahar, runs with the same settings replay bit for bit (Sonic's position matched over 1,300 frames in four Emerald Coast runs) when nothing writes to the SD card during play. A screenshot or other file write mid-run, or Azahar's Old 3DS mode in place of the New, can change one float result by its last bit, and the paths then part (the Old 3DS run of `ec1_route.keys` ends beside the hotel, the New 3DS run on the second beach). A trace of every game function's entry and exit found the first such result in `_in_atans`, under `pad_read_sticks`: the same operands and the same FPSCR gave a different quotient, so the difference lies in the emulation, not the game's state. Take benchmark screenshots only at the end of a run, and compare timings within one emulated model |
| `shots N` or `shots N FROM` | write the top screen to `sa3ds/shots/` every N vsyncs, from vsync FROM if given. A `.txt` beside it identifies the available scene tick, step, camera and vertex hash; the BMP remains an asynchronous framebuffer grab |
| `fps 30` | hold every frame at one picture (by default the game splits a frame into two pictures, 60 a second with its logic at 30, wherever the last frames show a split one fits) |
| `profile 1` | enable detailed model, capture and GPU timing; off by default because the hot-path clock reads add CPU work. Coarse frame times, memory, load and audio diagnostics stay on |
| `taskprofile 1` or `taskprofile 1 FROM UNTIL` | with `profile 1`, attribute callback time in the chosen vsync window (default 600 to 1200); off by default |
| `route 1` | pause at the key script's end to learn a route through `engine/tools/route3ds.py`; forces 30 FPS and drawing on the game thread; disable for performance replay |
| `aa 0` | draw the top screen without its 2x1 supersampling (on by default) |
| `thread 1` or `thread 0` | draw on a thread of its own (the New 3DS's third core, or an Old 3DS's system core), or on the game's thread (by default a New 3DS console draws on the third core with the sound on the system core, Azahar's New 3DS on the game's thread, and an Old 3DS on the system core with the sound on the game's core) |

The 3DS's A, B, X, Y, START and the D-pad are the Dreamcast pad's; L or ZL is
the left trigger and R or ZR the right; the circle pad is the stick. HOME and
the power button work as in any application.

Under Azahar (nixpkgs' `azahar`), boot the `.3dsx` with its SD directory holding
the tree above. Azahar emulates the old 3DS's 268 MHz by default; at its CPU
clock setting of 300% it runs as fast as a New 3DS's 804 MHz, where the game
holds its 30 frames a second in Emerald Coast. Azahar's HLE DSP plays sound
with any file at `3ds/dspfirm.cdc`.

## Measured performance and coverage

These measurements use the local experimental Old-model worktree/build
profile: 64 MiB, 268 MHz (Azahar CPU 100%), `fps 30`, `thread 0`, default
antialiasing and detailed timing off. Audio output is muted, not removed
from the workload. The normal release configuration remains New 3DS only.
No physical Old 3DS result or continuous level clear has been verified.

| Emerald Coast sample | Measured average | Scope |
|---|---|---|
| Act 1 early movement | 19.4 FPS | Short scripted section; not the whole act |
| Act 1 standing before spindash | 19.6 FPS | 90 grounded frame intervals at one location |
| Act 1 spindash charge | 16.0 FPS | 29 grounded frame intervals; 95th percentile 80.5 ms, worst 80.9 ms |
| Act 1 rolling after release | 18.1 FPS | 65 grounded frame intervals; position and camera change |
| Act 1 route (`ec1_route.keys`, `keyclock frames`), vsyncs 600 to 1200 | 23.4 FPS | 21.34 ms a vsync: the game 10.02, records and scene 6.43, the GPU's submission 4.83, waiting 0.05; two runs within 0.04 ms |
| Same route, vsyncs 1200 to 1800 | 20.3 FPS | 24.58 ms a vsync: the game 10.23, records and scene 8.02, the GPU's submission 6.10 |
| Same route, vsyncs 1800 to 2400 | 21.2 FPS | 23.62 ms a vsync; Sonic's path has parted from the New 3DS run's by here (below) |
| Act 2 starting corridor, standing | 30 FPS | Final 600-vsync window; 17,661 vertices and 499 batches in its final picture |
| Act 1 bridge, orca, loop and exit | Not measured as a route | Required coverage remains open |
| Act 1 to Act 2 transition | Not verified | Starting Act 2 directly does not test the transition |
| Act 2 later sections, goal and results | Not verified | Required coverage remains open |
| Continuous start-to-clear run | Not verified | Required before claiming whole-level performance |

Where the Old 3DS route's frame goes (vsyncs 1200 to 1800, `profile 1`,
per 30 FPS frame of 49 ms against a 33 ms budget): the game's own logic about
7 ms; the adapter's capture of its draws about 13.6 ms, the land's alone 6.5
ms; the scene's records, which transform and light each mesh's points on the
CPU, 16 ms; and the GPU's submission 12.2 ms, about 740 draws a picture with a
texture bound for nearly each, the corners copied once more on the way. Each
stage has had its own passes, so the next large step is the PICA200 taking the
transform and the light for every draw, as `resident 1` does for opaque
palette draws (worth 2 to 3% alone on this route). The task profiler ranks the
game's callbacks: `world_land_step` 7.3 ms a frame, mostly capture, then
`sonic_step` 6.9, `footprints_run` 2.3 and `camera_task_step` 1.3.

The spindash sample verifies Sonic's actual charge and dash modes and the
grounded flag. It records timings in RAM and writes them after the window;
no screenshot is taken inside the measured section. The temporary observation
hooks are removed from the normal build. The alternating expensive charge
frames warrant profiling [Sonic's animated trail copies](src/player/sonic.c).

The short movement sample remains useful for comparing individual changes.
It must not stand in for the full route, transitions, heavy actions or clear.

### Emerald Coast geometry-overflow regression

In a disposable Azahar profile with your usual disc data in place, select
Old 3DS at stock clock. Copy `engine/tests/fixtures/emerald-face.settings.txt`
to `sdmc/sa3ds/settings.txt` and `engine/tests/fixtures/emerald-face.keys`
to `sdmc/sa3ds/audit.keys`. Start the 3DS build and let it run until
`sa3ds/shots/000660.bmp` and its `.txt` sidecar exist. Do not give manual
input. Run `python3 engine/tools/check_3ds_geometry.py PATH_TO_SDMC/sa3ds`.
Check the BMP for Sonic's face and the palm fronds: the counter catches
corner-buffer loss, not every visual difference or the exact GPU display
transfer associated with a snapshot.

For a positive control, use a fresh profile (or clear only the test's own
logs and screenshots), add `resident 1` and `corners 16384` to the settings,
and pass `--expect-overflow` to the checker. That restores the frame corner
limit the first Old 3DS resident path had, whose overflow skipped Sonic's
face and the palms from the draw list's end; the resident path now keeps
32,768 frame corners. Check `resident 1` without `corners` the same way as
the default run.

The resident path is on by default on an Old 3DS and off on a New 3DS;
`resident 0` or `resident 1` in the settings overrides either. It takes env-mapped
opaque palette draws too (the rings among them), their uv made by the lit
shader from each normal, and a draw's rows, light and env rows go to the GPU
in one command write. On the Old 3DS route's vsyncs 600 to 1200 it runs
19.62 ms a vsync against 21.34 without it; a picture at vsync 600 matches the
plain path's to 66 dB. Later windows aren't comparable, as the run's path
parts from the plain run's (above). Its corners share
the Old 3DS's linear memory with the textures: with 98,304 corners of 32
bytes, the textures Emerald Coast loads as its hotel comes into view found
no room (`engine: no room for a ... texture` in the log), and the hotel and
the road's edge drew untextured. The resident area now holds 65,536 corners
of 28 bytes, its normals in 16 bits, which leaves those textures room; at
vsync 660 the picture matches the default path's within 0.004% of bytes.
Mystic Ruins still ran short with the area in linear memory: 42 `no room`
lines for 16 to 64 texel textures and 0.8 MB of linear memory free at the
least, against 1.7 MB on the plain path. The area now lies in VRAM, which an
Old 3DS's single-size top target leaves about 4 MB of, and falls back to
linear memory only where VRAM has no room (the log's `resident corners in
VRAM` line says which). Mystic Ruins then kept 2.6 MB of linear memory free
and no `no room` line, and the Old route's vsyncs 600 to 1200 ran 19.60 ms a
vsync, the same as with the area in linear memory.

An unscripted sweep on Azahar's Old 3DS mode (the settings' stage, no keys
past the opening's, about 150 seconds each, resident on and off) found no
`no room` line with the area in VRAM, no geometry overflow and nothing drawn
wrong in the screenshots of Windy Valley, Twinkle Park, Speed Highway, Red
Mountain, Sky Deck, Lost World, Ice Cap, Casinopolis, Final Egg, Hot Shelter,
Station Square and Mystic Ruins. Ice Cap ran 24.6 ms a vsync against 26.9
off, Final Egg 17.0 against 18.2, Mystic Ruins 22.2 against 22.7; the
stages that already held 30 fps standing still stayed there. Sonic stood
still in these runs, so they test memory and drawing, not a level's busiest
moments.

The resident path is a visual approximation, not the plain path's colors:
the plain path looks up each corner's palette color and blends the colors
across a triangle, while the lit shader blends the palette coordinate and
samples the palette texture (nearest) at each pixel. The corners match, but
inside a triangle a palette that isn't a straight ramp can show colors the
plain path's blend never makes. That is why it stays off on a New 3DS.

The resident path keeps the GPU's limits: a draw's rows, light and env rows
must be finite and short of 2^24, as a placed corner must, or the draw goes
undrawn, as `guard` collapses a corner it can't take. The ring of resident
corners never overwrites an entry the open picture or the one before it
draws, since the GPU may still read the last picture's until
`C3D_FrameBegin` waits for it, and the palette texture's texels are written
after that wait for the same reason.

A run with resident lighting should still show no `no room` lines. The new
`geometry overflow` log counts these separately from GPU command-buffer
drops. A zero command-buffer drop count alone does not establish parity.

### Recording a route

Use a fresh isolated emulator SD/profile and a copied card. `--data` is its
`sdmc/sa3ds` directory. Initialize it before launching, then set `route 1` and
`keys sdmc:/sa3ds/route-seed.keys` in that profile's settings. The seed pauses
at vsync 300. These commands inspect and extend a recording:

```sh
python3 engine/tools/route3ds.py --data PATH init
python3 engine/tools/route3ds.py --data PATH observe
python3 engine/tools/route3ds.py --data PATH step 120 --y -127
python3 engine/tools/route3ds.py --data PATH step 2 --buttons 0x4 --y -127
python3 engine/tools/route3ds.py --data PATH export ROUTE.keys
```

Durations count the game's original 59.94 Hz vsync ticks, not rendered frames.
Each completed chunk pauses, saves the framebuffer and reports copied player,
camera, stage and character state. Desktop input is unused. The controller
preserves commands and their starting observations, rejects a new command
while one is pending, and exports only completed chunks. `init --seed FILE`
can resume an exported neutral-ended prefix in a fresh profile.

Recordings and captures belong outside the checkout. For performance, replay
with ordinary `keys ROUTE.keys`, `route 0` and the target's normal settings.
Paused learning is not a timing result. A focused pad test covers ordinary
EOF and continued press/release behavior (`gmake engine-test-pads`). A short
stepped/exported prefix reached matching gameplay states with position
variation below 0.0002 units; this does not establish pixel parity or a level
clear. Full-route and whole-game acceptance remain open.

## Callback CPU attribution

For one diagnostic run, enable `profile 1` and `taskprofile 1 FROM UNTIL`.
The window includes FROM and excludes UNTIL; omitting both uses 600 to 1200.
`sa3ds/task-profile.csv` reports callback addresses, call counts, inclusive and
exclusive ticks, time outside model/sprite/triangle capture, and the largest
exclusive call. Exclusive time removes nested callbacks and their profiling
bookkeeping; outside-capture time also removes that callback's own measured
capture. The remainder can include animation and drawing preparation, so it
is not a physics-only measurement. Match addresses to the ELF used for the run,
for example with `arm-none-eabi-addr2line -f -C -e BUILD.elf ADDRESS`.

The report is written once after UNTIL, deferred until measured callbacks
finish. A route-learning script should end after UNTIL (1202 for the default
window), allowing the report before its intentional pause. There is no
per-callback I/O. Samples spanning a vsync or capture-counter reset are
discarded; bounded-table and nesting overflows are counted in the CSV.
Keep this diagnostic off for FPS acceptance. `gmake engine-test-task-profile`
checks nested timing, capture subtraction, custom windows and disabled paths
without owner data or the 3DS SDK. A native moving Emerald Coast bridge sample
produced the callback report with no row/depth overflow or cross-vsync discard;
this is attribution evidence, not a continuous level-clear or hardware result.

## What the target does

### The game's C

The target builds what `make pc` builds: every image's C, 1ST_READ.BIN's and
each program the loader reads, the SDK's C the slice takes, SHC's runtime, the
disc's content, `asm2c.py`'s C and play math. Each source goes through make
dc's float pass and `marks.py arm`, the PC's mark pass without the marks: the
adapter's hooks, SHC's `long float` and the float pass's constants, and the
SH-4 layouts' asserts. A pointer, a `long` and an address are 32 bits on the
ARM11 as on the SH-4, so no pointer needs widening.

The VFP runs in RunFast mode, flush-to-zero and default NaN, rounding toward
zero as the SH-4 does: outside RunFast the ARM11 bounces operations to support
code that the 3DS's kernel doesn't give.

### Fixed addresses

A `.3dsx` or a CIA always loads at `0x00100000`
([the memory domain](#the-memory-domain)). `rambase.py` rewrites
the marked tree, and `--casts` each preprocessed unit, so that:

- main RAM, the game's `0x0c000000` and its `0x8c` and `0xac` views, is 16 MiB
  at `3DS_RAM`, `0x0c000000` itself, which `__system_allocateHeaps` allocates
  at that address in the heap's region as the program starts. The disc's
  files hold pointers into themselves, as Station Square's crowd messages do,
  and at the Dreamcast's own address they stand as they are. (At `0x02000000`
  Azahar read them as zeros, so the crowd never spoke, and a console faulted
  as Sonic's story opened);
- a pointer cast of an SH-4 register or a Dreamcast device's address points
  into `sa3ds_devices`, a megabyte of zeros, as the PC maps zeros there;
- the store queues, which Ninja's drawers write vertices through, point into
  `sa3ds_store_queue`;
- `syCacheICI`'s call through the SH-4's P2 view is a plain call.

The disc's data under `build/gen/` does hold RAM addresses, as pointer casts
(the camera layouts name their files' areas); words that merely look like
addresses, as the fonts', stay.

### Programs

The PC links every program at once, its data resident: some 63 MB. Two images
the Dreamcast loads at one origin are never live together (the memory
contract's colive), so `overlays.py` gives each origin a region as long as its
largest program's data and bss, about 6 MB in all. A program's initial data
lies in the RomFS, `romfs:/programs/NAME.bin`, and `loads.c` copies it in as the
game's loader reads the program's file.

### The runner and the engine

`engine/3ds/` holds the target's own sources:

| Source | Does |
|---|---|
| `main.c` | the runner: the log, the settings, faults, the RAM map, the game's main |
| `front.c` | the front end: the engine, SA1's client, pacing at 59.94 Hz, the pad |
| `backend.cpp` | the engine's services on citro3d, HID, the SD card and the DSP |
| `threads.c` | the game's threads, switched by an ARM context switch |
| `loads.c` | the programs' data, from the RomFS |
| `symbols.c` | the statics the adapter finds by name, from `romfs:/symbols.bin` |
| `draw.v.pica` | the vertex shader, with the stereoscopic eye shift |
| `host/index.cpp` | the host's index of the disc's textures, `romfs:/textures.idx` |
| `host/pack.cpp`, `host/etc1.h`, `texels.h` | the disc's textures as the GPU reads them, `romfs:/textures.gpu` |

The sound mixes the Dreamcast's AICA: its voices, the ADX music and the DSP's
128-step effects program (reverb and echo), at 44.1 kHz. The effects are
about four fifths of the mixing's cost, more than a core's share in Azahar.
The mixer runs only the DSP steps whose results something reads, and times
each buffer it mixes: where mixing passes 90% of the buffer's playing time,
the effects go and the voices and music play on, which keeps the sound from
breaking up. They come back to try again after ten seconds, longer after
each failure. The log names each time they go.

The textures come ready from the host. `make` packs each texture of the index
once (about a minute on all the host's cores): one at least 64 on each side
as ETC1, 4 bits a texel, or ETC1A4 where it has alpha, and a smaller one,
such as the HUD's, in the 16 bits the backend gives. The client copies a
texture from the pack as the game asks for it, in place of reading its PVM,
decoding it and converting it on the ARM11, and the GPU's memory holds a
quarter of the bytes for each large one. A movie's frames, and the textures
the programs' data carry, are still converted as they come.

Drawing reuses the PC's CPU side: `engine/pc/scene.cpp` lights and places each
point as the game does and sorts the blend list (by triangle, as the PICA200
can't sort per pixel). The backend carries the corners into clip space and
draws the batches through the texture combiner. The game draws its 16:9
picture onto the top screen's 400 by 240. With the 3D slider up, each eye's
picture shifts by depth in the vertex shader; the 2D layer stays at the
screen. In play, the HUD, each 2D sprite the game pins to an edge of the
screen (its rings, lives and time, a boss's gauge, Knuckles' radar), goes to
the bottom screen at 1.6 times its size, over a blue gradient that stands
there in every mode; the rest of the 2D, a tally's or a menu's, stays on top.

The 3DS front end opts into current-picture-only capture: calls already
flagged `SA_DRAW_OUT` keep their picture boundaries, part matching and
instance/thing/nth bookkeeping, but prepare no mesh, material, shade or
palette records. The backend already discarded those calls. Full capture
remains the default for PC clients and interpolated worlds, which may need
hidden objects. The regression compares visible records after hidden calls
byte for byte and checks an all-hidden picture.

When capture and the client share a thread, capture can borrow the client's
retained inline mesh record for an exact comparison before rehashing it.
Points, normals, meshset headers, polygon words, UVs, counts, center and radius
must match; missing or changed snapshots use the original hash path. Only
512 model/hash/id entries are added (8 KiB on ARM), with no second geometry
copy. Setting the callback clears them, and threaded drawing leaves it off.
The adapter fixture writes identical capture files with snapshots on and off.

Palette-lit points keep their prepared base and offset colors in RGBA order,
so each corner need not convert them again. Ordinary opaque palette meshsets
also gather their points without the per-corner material/shading branches;
constant tint, white, unlit and environment-mapped cases retain their required
overrides. No scratch array is added. Before/after vertex and batch bytes
matched across all four blend modes and material-flag combinations. The
focused material-color regression and native image build passed.

Ordinary translucent palette meshsets use the same gather, replacing the
base alpha with the material's before the existing triangle sort. Constant,
white, unlit and environment cases keep the general path. A before/after
comparison matched vertex bytes in 131,072 material, alpha, normal and stored-UV
cases. The native build passed; an Old-model Azahar spindash profile at 100%
CPU, with audio mixing and antialiasing enabled, reduced mesh-point work from
6.67 to 6.33 ms per vsync. The ending state and screenshot matched with no
dropped geometry. Diagnostic profiling was enabled; this is neither a stable
30 FPS result nor a hardware measurement.

A replay copies each retained blended-triangle span in one vector insertion,
then refreshes its view depths in place. Its state, corner bytes and ordering
are unchanged. The focused scene test compares cached and fresh frames while
forcing buffer growth and changing the view depth; a separate before/after
comparison matched all four blend modes. The native image build passed.

Newly built translucent meshsets also gather directly into their final sorting
span, removing temporary corner copies and per-triangle vector appends. Their
depth calculations and order stay the same. Before/after vertex and batch
bytes matched across all four sort modes, buffer growth, retained frames and
131,072 material/alpha cases. The native build passed. In the same Old-model
Azahar diagnostic spindash sequence, mesh-point work fell from 6.37 to 6.09 ms
per vsync; seven captured images and the ending state matched exactly. GPU
command usage stayed at 22% with no dropped geometry. Profiling and identical
capture writes were enabled, so this is not a stable-FPS or hardware result.

A temporary two-frame trace at tick 1193 found 4678 points reused, 184 missed
for changed geometry, 2028 for changed pose/light and 526 for other shading
state. It found no misses explained solely by UV changes, mesh identity or
cache-grid matching. These are one-frame diagnostic counts, not whole-stage
coverage; they support reducing placement/copy cost rather than loosening
the cache tolerances. The temporary trace is removed from normal gameplay.

The adapter tracks occupied resource slots in a bitmap, so aging reads only
live entries instead of all table keys. It keeps ascending slot order and
the same retention rules, including scene-held resources. The bitmaps cost
10 KiB with the 3DS table sizes; the adapter regression's captured bytes
are unchanged.

On ARM, the scene cache rounds its matrix/light grid with VFP in nearest
mode, avoiding fifteen calls per draw to newlib's software `lrintf` path.
Other rounding modes retain `lrintf`; a native Azahar probe compared 800,800
inputs across all four modes against that linked library. The grid scale,
cache keys and reuse tolerances are unchanged.

Meshes with finite source positions within +/-2^20 can carry a conservative
position bound through the scene. Matrix coefficients within +/-2^10 and
translations within +/-2^30 keep their world corners short of 2^33; a camera
within +/-2^33 keeps the submitted coordinates well below the 2^40 guard.
Those batches omit the repeated coordinate checks. Mesh loading also checks
whether every stored UV component lies strictly inside (-256,256); absent
UVs produce zero. These coordinates need neither shifting nor rejection by
the upstream guard. Environment maps generate different UVs and keep that
guard. Each unproved position or UV span still takes its original checks;
only batches with both proofs omit the triangle scan. Both proofs share
existing ARM mesh-view padding and change no vertex values.

Blend sort keys use two words instead of three: depth stays a float, and
screen space occupies the otherwise unused high bit of the triangle index.
This saves 32 KiB for the 3DS's initial 8192 keys. The original floating-point
comparisons and stable tie order remain. An ARM probe matched 32,768 sorted
entries against the original comparator, including subnormals, signed zero,
infinities and NaNs, in four rounding modes with flush-to-zero on and off.
Focused scene/replay checks, byte comparisons in all four blend modes and
the native image build passed. No FPS improvement is established for this
memory reduction.

Opaque meshsets allocate their final corner span once and fill it directly,
rather than append a temporary three-corner array for every triangle. Blended
triangles retain their original sort path. A before/after synthetic comparison
of mixed meshsets, shading modes, absent normals, incomplete corner groups
and repeated cached draws produced identical vertex and batch bytes. The
focused scene and replay checks and the native image build passed.

Triangle submission keeps citro3d's state and uniform updates, then copies
its fixed array-draw command packet in one block instead of making eleven
small command writes. The first draw of each framebuffer uses
`C3D_DrawArrays` and verifies the packet against the installed library; a
mismatch keeps that draw list on the ordinary path. This uses citro3d's
exported internal `C3Di_UpdateContext` entry point. Draw order, vertex data,
textures, depth and blending remain under the same rules.

Backend-owned 2D textures retain the eight words that bind texture unit zero.
Only the sampler word changes during drawing. The descriptor is lent only
for that context update; address and metadata mismatches use citro3d. The
first eligible bind runs the installed library and compares its actual
packet; a mismatch disables the shortcut. Texture-cache and context handling
remain in citro3d. The packet follows
[citro3d 1.7.1's texture binder](https://github.com/devkitPro/citro3d/blob/v1.7.1/source/texture.c)
and costs 36 bytes per texture slot. An ARM probe matched 4000 prepared and
fallback cases; its 200,000-bind sample took about 40% fewer ticks. The native
build and runtime packet check passed, with no dropped geometry in the
movement sample.

Inside a batch list, placement and eye changes still flush uniforms through
citro3d. Batches that change neither can omit its two uniform-table scans,
after the first ordinary draw has synchronized shader constants. Shader
reload/restore flags force the normal path. The first proposed omission is
checked against the installed library and a nonempty update disables it for
that shader. This depends on the dirty-flag contract in
[citro3d 1.7.1's uniform updater](https://github.com/devkitPro/citro3d/blob/v1.7.1/source/uniforms.c).
New uniform writes in the batch loop must also mark its uniforms changed.
The top screen is supersampled 2x1 for antialiasing. Where the last frames
show a split one fits, the game's 30 frames a second each split into two
pictures, 60 a second with the logic still at 30.

Play math (`engine/numeric/`) keeps the SH-4's bits but for FIPR and FTRV,
which the 3DS build (`SA_NUMERIC_NATIVE`) computes with the VFP's own
arithmetic: their exact forms took about a third of the ARM11's time in play.

The FTRC fast path truncates binary32 operands with 32-bit integer words
and one guarded mantissa shift. Its saturation and NaN rules match the
retained reference, with no host float arithmetic. `gmake engine-test-ftrc`
compares 4,022,528 inputs per numeric build across four rounding modes. An
Old-mode ARM probe matched another 824,576 cases with flush-to-zero on/off;
its two-million-call sample took about 28% fewer emulated ticks. The native
image build and Emerald Coast sample passed. The conversion benchmark is
not a whole-game speedup or hardware result.

Sound is the PC's AICA engine, `engine/pc/sound.cpp`, rendered on a thread of
its own into the DSP's buffers: on the system core where the drawing takes the
third, else on the third. Music and voices stream from the RomFS through a
32 KB window rather than whole.

Worker placement checks the console model before the backend starts audio.
Only a New 3DS is asked for its third core. An Old 3DS (or a failed model
query) draws on the system core instead, at the 80% of its time an
application may take, and mixes the sound on the game's core above the
game's thread; `thread 0` keeps the drawing on the game thread, with the
sound on the system core. In Azahar's Old 3DS mode, standing at Emerald
Coast's start, a vsync took 16.9 ms drawing on the system core against 21.0
on the game thread, though Azahar runs the system core slower than the
game's. It hasn't been tried on a console yet. A failed drawing-thread creation also updates the pacing flag
to reflect that drawing remains on the game thread.

On a New 3DS the drawing runs on the third core, beside the game's
thread on the first. The log reports every ten seconds where a vsync's time
went, by part, and a watchdog logs where each thread stands if the vsyncs stop.

## Not done yet

- Fog, and the points' offset colors (specular highlights), aren't drawn.
- Rumble: the 3DS has none.
- Speed: a console holds 30 in the menus, but in the larger stages the
  drawing's thread takes longer than a frame, so the game slows by up to a
  quarter. The log's breakdown says where; building the scene from the
  records and the points' work are the largest parts.
- The DSP's effects drop out wherever the sound's mixing can't keep up, as
  above.
- Play math's results may differ from the Dreamcast's where the SH-4 fuses a
  multiply and add, which the ARM11's VFPv2 can't, so recorded demos may part
  from their recording.

## The memory domain

A `.3dsx` or a CIA loads its image at `0x00100000` whatever its ELF says, and
a homebrew linked elsewhere runs there all the same. Past the image, the
application's heap region, from `0x08000000`, takes an allocation at a fixed
address. The game keeps its logical 16 MiB window at `0x0c000000`, while
`svcControlMemory(MEMOP_ALLOC)` backs only its first 64 KiB and the range
from the task heap through the loader's last work area. The native executable
holds the original main program's code and statics elsewhere, so its old
address range needs no backing. `overlays.py` derives the upper allocation's
start from the fixed areas in the memory contract, all program origins and
`heap_arena`; changes to those placements extend the allocation automatically.
The boot log reports both ranges. File pointers retain their original values.

The current native build backs 8,589,312 bytes of that window, saving
8,187,904 bytes compared with mapping all 16 MiB. This reduces the fixed RAM
requirement; it does not by itself enable Old 3DS or prove a frame rate.
The ordinary heap remains below it. The linear heap, the GPU's, lies apart
from both, and takes the application's memory that 48 MB of ordinary heap
leave.

## The toolchain

devkitARM is the only toolchain that builds libctru: its newlib carries
devkitPro's OS-device patches. `make devkitarm` runs

```sh
nix build --no-link --print-out-paths github:bandithedoge/devkitNix#devkitARM
```

and links `tools/devkitpro` to the output's `opt/devkitpro`, keeping the store
path in `tools/devkitpro.txt`. `DEVKITPRO` names the tree, and defaults to that
link.

## Touch camera

In normal follow views, slide left or right to orbit and up or down to
raise or lower the camera. Hold L before touching and drag up to zoom in
or down to zoom out. Double-tap near the same spot within 300 ms to reset
behind the player. Move to resume following after a short hold. The usual
shoulder controls remain available without touch. The VMU and Chao Adventure
are exclusive to the Chao Garden. Tap the VMU there to switch display modes.

Optional lines in /sa3ds/settings.txt, read at startup (defaults shown):

    touchcamera 1
    camsensitivity 100
    caminvertx 0
    caminverty 0

Use 0 to disable touch camera, 25–200 for sensitivity, and 1 to invert an
orbit axis. Scripted, fixed, boss and demo cameras keep their original controls.

## Garden Black Market (experimental)

In a Chao Garden, stay near the merchant by the entrance and tap SHOP.
Choose Buy or Sell, then confirm. Use touch or D-pad up and down, A to select and B to back out. Leave the shop to pick up fruit.
GARDEN FRUIT costs 10 rings, SPECIAL FRUIT 20 and a regular egg 100.
Carry a fruit to sell it for 5 rings. Pets and eggs cannot be sold.
Purchased fruit drops near the player. The garden's normal saving rules
apply to an egg. Leave the garden normally so it can save.

The action-stage results screen credits the rings you finish with.
All characters on this SD installation share a separate wallet. Back up
/sa3ds/rings0.dat and /sa3ds/rings1.dat together with your card. Wallet
changes are written immediately, so quitting without saving the garden
can lose an item without undoing its cost. There is no DX data dependency.
The merchant is a display-only child Chao using the garden model.

### English mission cards and menus
The US disc importer (make us) now also creates UI_EN.BIN. Keep it in
/sa3ds/us/ alongside TEXT_EN.BIN. The pack covers mission cards and selected
menu, stage, tutorial and results graphics. Unmatched images stay Japanese.
Use text japanese in /sa3ds/settings.txt for the original graphics and text.
