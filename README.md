# Q2 Playdate

**Storage update:** On-device ROMs now live in `.emuhub/ROMs/playdate` and persistent data in `.emuhub/q2-playdate/`, even when launched standalone. Playdate remains Coming Soon in EmuHub; the standalone executable remains in .playdate. No additional stable release is implied by this source change.

A Playdate player for the Shanling Q2 running Q2 Pod. It runs unpacked, unencrypted `.pdx` games from the microSD card as a card app under **Library → Games**: Lua games through a Playdate-compatible Lua runtime, C games (`pdex.bin`, ARM Thumb code) under the Unicorn CPU emulator with the Playdate C API answered by the player, and games that mix the two.

**Status:** C games and Lua+C games run in desktop and MIPS emulation, including the Playdate SDK's C examples (Hello World, Life, Sprite Game, Sprite Collisions, Tilemap, bach.mid, JSON, networking, and the Lua+C 3D library, Array, Particles and Exposure). Physical Q2 testing of this build is pending: frame times for C games on the Q2's CPU are not measured yet. Earlier builds did not start on the Q2: they were static legacy-NaN binaries, which the X2000's kernel will not run. The card is now built for the Q2's nan2008/FP64 glibc like other Q2 Pod apps.

<!-- q2-readme-screenshots -->
## Screenshots

Actual runtime captures from the Playdate SDK example tests (native 400 × 240 game frames, not photographs of the Q2).

<p align="center">
  <img src="docs/screenshots/3d-library.png" width="240" alt="3D library example">
  <img src="docs/screenshots/particles.png" width="240" alt="Particles example">
  <img src="docs/screenshots/tilemap.png" width="240" alt="Tilemap example">
</p>

<!-- /q2-readme-screenshots -->

## Install

Download `q2-playdate-card.zip` from the latest successful **Build Q2 Playdate** run (or a release) and extract it to the microSD root, keeping the hidden `.playdate` folder. In Q2 Pod, open **Library → Games → Q2 Playdate**. Copy unpacked games to `.emuhub/ROMs/playdate/<title>.pdx/` and reopen the app to refresh the library. The built-in Crank Demo is always the first card. On first card launch, legacy game bundles and save trees are copied into the shared library and persistent data folder without replacing existing files. Keep the original files until the migration is verified. Free itch.io downloads use `.emuhub/ROMs/playdate/` too. The library holds up to 63 user bundles.

If the app does not start or a game fails, read `.emuhub/q2-playdate/last-error.txt` on the card: start-up failures (framebuffer, input socket, user id) and game errors are written there. `.emuhub/q2-playdate/last-run.txt` records frame timing and peak memory.

### Touch controls

In a game the picture sits at the top of the screen in a bezel, with Playdate controls below it, drawn in the Q2 Pod theme: a **D-pad** (eight ways; slide your finger to change direction), **B** and **A** placed as on the Playdate, the **crank** (put a finger on the dial and turn it; its yellow handle shows where the crank points), and **Menu** for the pause menu. The Q2 reports one touch at a time, so two touch controls can't be held together; the Q2's own buttons and wheel work alongside them.

| Q2 control | Library | In a game |
| --- | --- | --- |
| Wheel | Browse covers | Crank |
| Previous / Next | Browse covers | Left / Right |
| Return / Play-Pause | Exit / Get Games | Up / Down |
| Centre | Open selected game | A |
| Touch | Swipe, tap side covers, tap the centre cover to play, or tap Get Games | D-pad, A, B, crank, Menu |
| Hold Return | Exit | Exit |

### Bluetooth controllers

Like the N64 and PS1 apps, Playdate takes a Bluetooth gamepad through Q2 Pod's **Devices** app (the App Store installs it with Playdate, `needs=devices`). Pair an Xbox controller (or another Bluetooth Classic gamepad) in **System settings → Bluetooth**. When you press a button on it, the touch controls hide and the picture moves to the middle of the screen. They come back when the controller disconnects or you touch the screen.

| Controller | Playdate |
| --- | --- |
| D-pad, left stick | D-pad |
| A, Y | A |
| B, X | B |
| Right stick | Crank: the crank turns to where the stick points, like holding its handle |
| RT / LT | Wind the crank forward / back (harder pull, faster) |
| Menu, View, Xbox button | Pause menu |

In the library the D-pad or stick browses, A plays and Menu or Y opens Get Games. In the pause menu the D-pad moves, A chooses and B or Menu resumes. In Get Games the D-pad moves, A downloads and B goes back. A or B dismisses an error.

The library is drawn in colour in the Q2 Pod theme (Light Mode too), like the N64 and PS1 players: a Cover Flow of each game's launcher card on a Playdate-screen frame (silver paper, dark ink, a bezel ringed in the theme's accent when selected), side covers smaller and faded, sliding as you browse, with the game's name and author from `pdxinfo` below, position dots, and the controls along the bottom. A game without a launcher card shows its name on the screen instead.

The in-game menu (tap **Menu**, or a controller's Menu button) is a themed panel over the same background: Resume, Game Library, Exit to Q2 Pod, then up to three of the game's own System-menu items. Choose with the wheel or Previous/Next and press **Centre**, or tap a row; **Return** resumes. C games get the pause and resume events. A game error opens a themed panel with the message and the build; **Centre**, **Return** or a tap dismisses it. The 400 × 240 game picture scales to 320 × 192 with centred bilinear smoothing and is drawn 90° clockwise on the 320 × 375 panel, as q2-pico8 does.

## Launch animation

Opening a game plays a launch animation, the way N64 inserts its cartridge: the library fades into a Playdate standing on the Q2 Pod theme's background (its colour, with a soft pool of its accent behind the console, in Light Mode too), the console goes from its menu through a loading screen, and its display then shows the game you picked, with the game's name written below in the theme's colours. The display shows the game's launcher card (`card.pdi` in the folder that `pdxinfo`'s `imagePath` names, or `launcher/`), or the game's name when it has none. It takes about 3.5 seconds; any key or tap skips to the end.

The console is `launch.q2la` beside the program, made from `assets/launch.gif` by `make launch-anim`: `tools/launch_anim.py` cuts the GIF's plain backdrop away (keeping the console's shadow), crops and scales it to stand above the name, and records where the console's display is and from which frame it shows the game's card.

To use your own console, make a `.q2la` and put it at `.emuhub/q2-playdate/launch.q2la`, where it survives updates:

```sh
python3 tools/launch_anim.py my-console.gif launch.q2la --screen X,Y,W,H --title-from N
```

`--screen` is the console's display in the GIF in pixels, and `--title-from` the first frame on which the game's card replaces what the GIF shows (leave both out to play the GIF as it is). The tool needs Pillow and NumPy. An empty file named `.emuhub/q2-playdate/launch-off` turns the animation off.

`q2-playdate --launch-preview Game.pdx outdir [launch.q2la]` writes the animation for a game as PPM files, named with how long each stays up (`Q2_POPUP` sets the theme). `q2-playdate --library-preview outdir N Game.pdx...` writes the library (with game N selected, and mid-slide), the pause menu, the error screen and Get Games.

## Lua games

The Lua API beyond what CoreLibs (which pdc compiles into every game) provides is in `src/compat.lua`, `src/runtime.c`, `src/card.c` and `src/image.c`:

- **Input:** button `Down`/`Up`/`Held` callbacks and `cranked`, through the `playdate.inputHandlers` stack (with masking); `getButtonState`, `getCrankPosition`, `getCrankChange` with its accelerated change; `stop`/`start`/`wait`, `exitToLauncher`, `gameWillPause`/`Resume`/`Terminate`. A game's System-menu items (plain, checkmark and options) appear in the Q2 pause menu.
- **Sprites:** the display list with dirty-rect redraw over the background colour or `setBackgroundDrawingCallback`; `draw(x, y, w, h)` in the sprite's own coordinates with the game's graphics state; subclassed sprites (CoreLibs `class`), tags, rotation and scale, flips (also named), group masks, collide rects (`getCollideRect` returns a rect), queries (in rect, at point, along a line, with entry and exit points), `setAlwaysRedraw`, wall and empty collision sprites, `spriteWithText`. The runtime keeps its state in `_q2...` fields, so a game's own fields can't collide with it.
- **Geometry:** `vector2D`, `lineSegment`, `arc`, `polygon` and `affineTransform` (userdata, as CoreLibs expects), plus point and rect extras.
- **Drawing:** polygons (even-odd and non-zero fill), triangles, arcs, pixels, sine waves, stencil images and patterns, `perlin`, named draw modes, `imagetable[n]`, `image.width`/`height`, `drawCentered`/`Anchored`/`Tiled`, `transformedImage`/`drawWithTransform`, `blurredImage`, `blendWithImage`, `drawSampled` (an approximation of the tilt), `checkAlphaCollision`, `imageWithText`. `setDrawOffset` moves drawing the right way, the default colour is black, `setClipRect` is in world coordinates and `setScreenClipRect` in the screen's; a frame's unpopped graphics contexts are dropped.
- **Sound:** synths play their waveform (square, triangle, sine, noise, sawtooth) through an ADSR envelope, up to 24 notes at once; instruments pick a synth by note range; sequences play MIDI files (or tracks a game builds) through each track's instrument, with tempo, loops and a finish callback. LFOs, envelopes as modulators and effects are accepted silently.
- **Other:** `pathfinder` graphs with A*, `playdate.file.run` for pdc-compiled `.pdz` files, the runtime's `table` helpers and `printTable`, GMT and epoch time, image and imagetable paths with `.png` or `-table-W-H`.

The **Game compatibility** workflow (`tests/compat.py`) builds the Playdate SDK's Lua examples and a list of open-source games with the real `pdc` and runs each headless for 900 frames with buttons pressed and the crank turning. Its log reports, per game, whether it runs, the error and the source lines it points at, how much of the screen is black over time, the display list and drawing calls at a sample frame, and the last frame as text. Headless runs take `Q2_FRAMES`, `Q2_BUTTONS`, `Q2_CRANK`, `Q2_FRAME_OUT` and `Q2_FRAME_EVERY` for Lua games as for C games.

## C games

A C game's `pdex.bin` is loaded at the Playdate's addresses, relocated, and run as Cortex-M7 Thumb code in Unicorn. API calls land on an unmapped trap page; the player decodes the arguments with the ARM hard-float calling convention (floats and `PDRect` in VFP registers, variadic calls in core registers) and answers them on the host. Implemented:

- **system:** `realloc` (a 16 MB game heap), formatted logging and `formatString`, `error`, time and epoch functions, the update and button callbacks, buttons, crank change and angle, System-menu items, elapsed time, date conversion, `exitToLauncher`.
- **graphics:** bitmaps (new, load `.pdi`, copy, rotate, masks, pixels, `getBitmapData`), bitmap tables (`.pdt`), fonts (`.pft`, with a built-in system font), drawing contexts and stencils, draw modes, clip rects, draw offset, patterns, lines with caps and widths, rects, round rects, ellipses and arcs, triangles, polygons, text (also in a rect, with wrapping), tilemaps, the frame and display buffers, `display`, `drawFPS`.
- **display:** refresh rate, scale, inversion, flip, offset, mosaic.
- **file:** open, read, write, seek, stat, listfiles, mkdir, unlink, rename; reads look in the saves folder, then the bundle.
- **sprite:** the display list with dirty-rect redraw, draw and update functions, z-order, clip rects, tilemaps, and collisions (`moveWithCollisions`, `checkCollisions`, queries along lines, in rects and at points) with slide, freeze, overlap and bounce responses.
- **lua:** for games that mix Lua and C (below).
- **json:** the streaming decoder (`decode` with a reader, `decodeString`, every `json_decoder` callback, `path` and `returnString`) and the encoder (`initEncoder`, compact or pretty).
- **video:** `.pdv` playback (`loadVideo`, `renderFrame` into a bitmap or the frame buffer, `getInfo`, `getContext`).
- **sound:** samples and sample players, file players (PCM and ADPCM `.pda`/`.wav`, and MP3 through minimp3), synths with square, triangle, sine, noise and sawtooth waves and an ADSR envelope, channels with volume and pan, and game-supplied callback sources, mixed at 48 kHz into the headphone output. Sequences, instruments, effects and modulators are accepted silently.

Not yet: networking, scoreboards, video streams.

### Lua and C together

A bundle with both `pdex.bin` and `main.pdz` gets `kEventInit`; if its C code sets the update callback, C runs the game. Otherwise the C code gets `kEventInitLua`, registers its functions and classes with `playdate->lua`, and `main.pdz` runs with them. Supported: `addFunction` and `registerClass` (dotted names, methods, constants, `__gc`, `__index` with `indexMetatable`), every `getArg*` and `push*` call, objects with user values, `retainObject`/`releaseObject`, and `callFunction` back into Lua. Bitmaps cross between the two as copies; sprites don't cross. Lua and C draw to one screen: a C call that draws first takes in what Lua drew, and what it changes is copied back.

Run a C game headless on the desktop:

```sh
Q2_FRAMES=120 Q2_CRANK=3 Q2_BUTTONS="30:32,32:0" Q2_FRAME_OUT=frame.pbm build/host/q2-playdate Game.pdx
```

`Q2_BUTTONS` lists `frame:mask` changes (Left 1, Right 2, Up 4, Down 8, B 16, A 32); the last displayed frame is written as a PBM.

## Download free games from itch.io

Connect the Q2 to Wi-Fi. In the game library, press **Play/Pause** or tap **Get Games** to open itch.io's free Playdate catalog, drawn in the same theme as the library: a list of titles with the page number, a moving bar while a page loads or a game downloads, and a green "Added to your library" when it is done. Browse with the wheel or Previous/Next, press **Centre** (or tap a row) to download, and press **Return** to go back or cancel. The library refreshes when you return.

The downloader accepts guest-accessible ZIPs containing one unpacked bundle: a Lua game with `main.pdz`, a C game with `pdex.bin`, or one with both. It skips paid downloads and encrypted bundles. A downloaded game may still require Playdate APIs the player does not implement. Only launch games from creators you trust. Downloads are staged on the microSD card, with a 48 MiB download and 64 MiB unpacked limit. Existing installs are preserved. The helper uses the packaged TLS trust bundle, which can be supplied at build time with `Q2_CA_BUNDLE`.

Run `make check-itch` for the host-side downloader checks.

## M4 compatibility

| Bundle | Exercises | Status |
| --- | --- | --- |
| Crank Demo | Wheel, D-pad, simultaneous A and crank, rectangle graphics | Desktop simulation |
| Save and Tone | A presses, procedural sprite, one-shot timer, saves and square-wave audio | Desktop simulation with a PCM test sink |

In **Save and Tone**, press Centre to advance the marker and play a note. Reopen the game to check that the marker is restored. An underline below the markers indicates a save error. Saves stay in `.emuhub/q2-playdate/saves/` and are scoped to the bundle folder name. The player supports `playdate.datastore.read/write` for nested tables, booleans, finite numbers and strings, with a 64 KiB file limit.

The audio path targets the built-in headphone jack via ALSA at 48 kHz. Lua sound plays samples (`playdate.sound.sample`, `.pda`/`.wav`), sample players (play count, rate, play range, offset, volume, finish callbacks) and file players (`.pda`, `.wav` and MP3 streamed; loops, offset, volume fades, finish callbacks); synths play one square-wave voice, and channels, effects and modulators are silent. Bluetooth and USB audio are pending. Sprites collide with `moveWithCollisions` / `checkCollisions` and the slide, freeze, overlap and bounce responses (`collisionResponse` as a constant, a string or a method), honour `setGroups` / `setCollidesWithGroups`, and report the SDK's collision fields (`normal`, `touch`, `move`, `slide`, `bounce`, `ti`, rects); only sprites with a collide rect collide. `playdate.graphics.video` plays `.pdv` files into an image or onto the screen. The accelerometer reads as lying flat (the Q2 has none). SDK CoreLibs can be imported when bundled, but modules that depend on missing native APIs can still fail. The procedural sprite subset supports custom drawing and position/size changes. The timer subset supports callbacks and repeating timers advanced by `playdate.timer.updateTimers()`. Images support `draw`, `drawScaled`, `drawRotated` (centered, nearest sampling, angle in degrees, optional scales) and `drawFaded`. The Lua `debug` library is open, matching the device runtime — official CoreLibs such as `CoreLibs/utilities/where` (which calls `debug.getinfo`) depend on it. The `json` global supports `encode`, `encodePretty`, `decode`, `decodeFile` and `encodeToFile(path, [pretty], table)` (the file forms go through `playdate.file`), plus `json.null`. `buttonIsPressed` / `buttonJustPressed` / `buttonJustReleased` accept the `kButton*` constants or the strings `"a"`, `"b"`, `"up"`, `"down"`, `"left"`, `"right"` (any case — Frogger passes all-caps `"UP"` / `"LEFT"` for movement). Draw patterns: `setPattern(table)` (8 row bytes, bit set = white, optional second 8 numbers as an alpha mask) and `setPattern(image, [x, y])` (8x8 block of the image), `getPattern()`, and `setDitherPattern(alpha, [ditherType])` (default Bayer 8x8; the `kDitherType*` constants live on `playdate.graphics.image`). `setColor` / `setPattern` / `setDitherPattern` are mutually exclusive, per the SDK. A dither uses the current colour: black draws `alpha` of the pixels, white inverts it (the SDK's known bug: 1.0 transparent, 0 opaque). Round rects (`fillRoundRect` / `drawRoundRect`, 5 numbers or a rect) and line caps (`setLineCapStyle` / `getLineCapStyle`, `kLineCapStyleButt` / `Square` / `Round`) are implemented. Images support masks (`addMask` / `removeMask` / `hasMask` / `clearMask` / `setMaskImage` / `getMaskImage`; `getMaskImage` returns a copy, not a live view). Fonts support embedded PDZ imports and compressed external PFT fonts, height, leading, tracking, and on-demand bitmap glyph drawing. Kerning, default fallback glyph rendering, and advanced text layout remain pending.

## playdate.file

`playdate.file` is implemented with a two-root path model. Reads check the per-game saves directory first, then the bundle directory (matching the SDK's `kFileRead` rule: Data folder first, then the `.pdx`). Writes, `mkdir`, `delete`, and `rename` operate only in the saves directory; bundles are read-only on the device. A leading `/` maps to the saves root, so XTRIS's `/Shared/...` lands in `.emuhub/q2-playdate/saves/Shared/...`. Paths with `..` components are rejected. Supported: `open` (`kFileRead` = 1, `kFileReadData` = 2, `kFileWrite` = 4, `kFileAppend` = 8), file `read` / `readline` / `write` / `flush` / `seek` / `tell` / `close`, plus `exists`, `isdir`, `listFiles` (merged bundle + saves listing, directories with a trailing `/`), `mkdir`, `delete`, `getSize`, `getType` (`"file"` / `"directory"`), `modtime`, and `rename`. `read(n)` returns up to `n` bytes; `read()` with no argument reads the rest of the file; both return `nil` at end of file. Each read is capped at 1 MiB and at most 64 files may be open at once. `playdate.metadata` is populated from the bundle's `pdxinfo` (bundleID, version, buildNumber, and the other keys as strings); a missing `pdxinfo` yields an empty table. `playdate.file.load` / `run` (`.pdz` loading) is not implemented.

## Build

Desktop build and tests (Git, Make, CMake, a C compiler, Python 3 with Pillow, zlib headers; `arm-none-eabi-gcc` or clang with ld.lld for the native test game):

```sh
make check
```

The Q2 build uses clang and ld.lld against a sysroot made from the stock firmware: glibc 2.28 headers from Debian buster and the firmware's own nan2008 libraries.

```sh
tools/q2-sysroot.sh 'Q2 Firmware V1.36.zip' build/q2-sysroot
make q2-toolchain BUILD=build/q2 Q2_SYSROOT=$PWD/build/q2-sysroot
# build zlib with CC=build/q2/q2-cc (see .github/workflows), then:
make card BUILD=build/q2 Q2_SYSROOT=$PWD/build/q2-sysroot CPPFLAGS=-I<zlib>/include LDFLAGS=-L<zlib>/lib
```

`tools/q2-cc.in` becomes the compiler wrapper: MIPS32r2, `-mnan=2008 -mfp64`, linked dynamically with `/lib/ld-linux-mipsn8.so.1`, with q2-playdate's own start-up code (`src/q2_crt.c`) and 64-bit atomics (`src/q2_atomic.c`) in place of Debian's legacy-NaN `crt1.o` and libatomic. With QEMU user mode, `make check ... RUNNER="qemu-mipsel -L build/q2-sysroot"` runs every test against the Q2 binary. CI does all of this, builds the Playdate SDK's C examples with `pdc` and runs them, and uploads the card ZIP.

## Upstream projects

- [Cranked](https://github.com/TheLogicMaster/Cranked) (MIT) loads Playdate bundles under Unicorn. q2-playdate takes the `pdex.bin` layout, memory map and the C API table layout from it (`tools/gen_native_table.py`); the API implementation is q2-playdate's own.
- [Unicorn](https://github.com/unicorn-engine/unicorn) (GPLv2) emulates the ARM CPU. The card binary links it, so the binary as distributed falls under the GPLv2; Unicorn's licence files ship in the card ZIP. [minimp3](https://github.com/lieff/minimp3) (CC0) decodes MP3. The system font is rendered from DejaVu Sans Bold (`licenses/DejaVu-LICENSE.txt`).
- [Q2 Arcade](https://github.com/lampsonlnguyen/q2-arcade) provides a reference for the MIPS32 card app launcher, Linux framebuffer, and Q2 Pod input socket.
- [CrankBoy](https://github.com/CrankBoyHQ/crankboy-app) runs Game Boy and Game Boy Color games on a Playdate. It is a separate port candidate for Game Boy emulation.
- [Playdate SDK documentation](https://sdk.play.date/inside-playdate) describes the graphics, input, audio, and file APIs the runtime needs to support.

## Milestones

- [x] **M0 — Source investigation.** Identify a runtime that loads Playdate bundles, review its dependencies, and find a Q2 Pod app to use as a platform reference.
- [ ] **M1 — Lua-only MIPS32 build.** Make Cranked's Lua path build without Unicorn or the desktop frontend. Verify that the cross-compiled executable starts on the Q2 and loads a minimal, unencrypted Lua-only `.pdx` directory.
- [ ] **M2 — First playable demo.** Package the runtime as a Q2 Pod card app. Render the Playdate's 400 × 240 frame at 320 × 192, map wheel deltas to crank rotation, and test a demo that uses sprites and the crank. Record frame time and peak RSS on a physical Q2 and verify that Back exits cleanly to Q2 Pod.
- [x] **M3 — Controls and game library.** Add a microSD game picker, map D-pad and A/B inputs, test games that combine button presses with crank movement, and return a clear error for unsupported bundles.
- [ ] **M4 — Audio, persistence, and Lua compatibility.** Add Q2 audio output and per-game save data. Test graphics, sprites, timers, input, and save/relaunch behavior across several unencrypted Lua homebrew titles. Document supported titles and their limitations.
- [x] **M5 — Native ARM games.** C games run under Unicorn with the Playdate C API bridge (system, graphics, display, file, sprites, sound); the SDK's C examples run in CI on the desktop and the Q2 build passes the native tests under QEMU. Measure frame time on a physical Q2.
- [ ] **M6 — First public release.** Publish a reproducible MIPS build and installable microSD ZIP, with installation steps, controls, and a compatibility list based on hardware testing. A Lua-only release can ship if M5 remains experimental.

## Hardware and compatibility

The [Q2 has 128 MB of RAM with no swap](https://github.com/DiamondBond/q2-pod/blob/main/docs/hardware.md). Measure runtime memory and frame pacing alongside Q2 Pod on physical hardware. The touch wheel can stand in for crank rotation, while games that require precise crank angles or simultaneous D-pad input need individual testing.

Games must be unpacked and unencrypted; encrypted Catalog games are unsupported. C games run under emulation, so heavy games may run below full speed on the Q2's CPU.

## Languages

The menus show the language Q2 Pod is set to, in 33 languages. The translations are part of the app; see
[lang/README.md](lang/README.md) to correct one.
