Q2 Playdate now runs **C games** (`pdex.bin`) as well as Lua games, and is built the way the Q2 needs.

- **Fixes the app not starting:** earlier cards were static legacy-NaN binaries, which the Q2's X2000 kernel refuses to run. This card is built with clang for the Q2's nan2008/FP64 glibc, like other Q2 Pod apps. If anything still fails, `.playdate/last-error.txt` on the card says why.
- **C games:** ARM code runs under the Unicorn emulator with the Playdate C API implemented by the player: system, graphics (bitmaps, tables, fonts, shapes, text, tilemaps), display, files, sprites with collisions, and sound (samples, file players with PCM/ADPCM/MP3, synths). The Playdate SDK's C examples run in CI.
- **Get Games** installs C games too. Games that mix Lua and C are not supported yet.
- Trimmed images with a left margin now draw in the right place in Lua games too.

Install: extract `q2-playdate-card.zip` to the microSD root (keep the hidden `.playdate` folder) and open **Library → Games → Q2 Playdate**. C games run under emulation and have not been timed on a physical Q2 yet.
