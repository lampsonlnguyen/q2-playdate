Q2 Playdate v0.2.0 gets a **new look**, **on-screen controls**, **Bluetooth controllers** and a **launch animation**, plus a large Lua compatibility pass.

- **Colour library:** your games in a Cover Flow of their launcher cards on Playdate screens, in the Q2 Pod theme (Light Mode too), with name, author and position dots, like the N64 and PS1 apps.
- **Launch animation:** opening a game plays a Playdate animation on the theme's background, ending with the game's card on its screen. Any key or tap skips it.
- **Touch controls:** in a game the picture sits at the top with a D-pad, B and A, a crank dial you turn with a finger, and Menu below it.
- **Bluetooth controllers:** through Q2 Pod's Devices app (installed with Playdate). The D-pad/left stick, A/Y, B/X, right stick or triggers for the crank, and Menu to pause. The touch controls hide while a controller is in use.
- **Themed screens:** the pause menu (with the game's own menu items), the error panel and Get Games (itch.io) match the library.
- **Lua compatibility:** input callbacks, a full sprite library rewrite, geometry types, synths, instruments and MIDI sequences, menu items, A* pathfinding, time and date functions, stencils, image effects, `import` return values, and `json` file handles. 44 of 60 SDK and open-source games tested in CI reach gameplay.

Install: extract `q2-playdate-card.zip` to the microSD root (keep the hidden `.playdate` folder) and open **Library → Games → Q2 Playdate**. Games go in `.emuhub/ROMs/playdate/`. Not yet timed on a physical Q2; report problems with `.emuhub/q2-playdate/last-error.txt`.
