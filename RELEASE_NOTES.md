Q2 Playdate now runs **games that mix Lua and C**, plays **video**, and Lua games get **real sound** and **sprite collisions**.

- **Lua + C games:** a `pdex.bin` beside `main.pdz` registers its functions and classes in `kEventInitLua` and the Lua code calls them (`playdate->lua`: arguments, results, objects, `callFunction`). Both sides draw to one screen. Get Games installs these games too.
- **Video:** `.pdv` files play in Lua (`playdate.graphics.video`) and C (`playdate->graphics->video`). This was Playorama's blocker.
- **Lua sound:** samples, sample players and file players (`.pda`, `.wav`, MP3) play through the headphone jack, with volume, rate, offsets, loops and finish callbacks. They were silent before.
- **Sprite collisions in Lua:** `moveWithCollisions` / `checkCollisions` with slide, freeze, overlap and bounce, group masks and the SDK's collision info. Only sprites with a collide rect collide now, as on the Playdate.
- **C JSON:** `playdate->json` decoding (streaming callbacks) and encoding.
- Smaller: `gfx.drawRect` / `fillRect` accept a rect; the accelerometer reads as lying flat.

Install: extract `q2-playdate-card.zip` to the microSD root (keep the hidden `.playdate` folder) and open **Library → Games → Q2 Playdate**. C code runs under emulation and has not been timed on a physical Q2 yet.
