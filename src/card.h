#pragma once

#include "lua.h"

#ifndef CARD_ROOT
#define CARD_ROOT "/mnt/mmc/.playdate"
#endif

#ifndef ROM_ROOT
#define ROM_ROOT "/mnt/mmc/.emuhub/ROMs/playdate"
#endif
#ifndef DATA_ROOT
#define DATA_ROOT "/mnt/mmc/.emuhub/q2-playdate"
#endif

enum {
    SCREEN_WIDTH = 375, SCREEN_HEIGHT = 320,
    GAME_WIDTH = 320, GAME_HEIGHT = 192,
    GAME_LEFT = (SCREEN_WIDTH - GAME_WIDTH) / 2,
    GAME_TOP = (SCREEN_HEIGHT - GAME_HEIGHT) / 2
};

int card_run(void);
/* Headless: one frame of a Lua game with these buttons and crank turn. */
int card_lua_step(lua_State *lua, unsigned buttons, double crank, char *error, size_t size);
/* Headless: the launch animation for a bundle as PPM files (see card.c). */
int card_launch_preview(const char *bundle, const char *outdir, const char *anim);
int card_library_preview(const char *outdir, int selected, int count, char **bundles);
/* Install the playdate API (graphics, display, runtime) on the
 * playdate table at the top of the stack. */
void card_lua_init(lua_State *lua);
/* The Lua screen, shared with a Lua+C game's C code (native_lua.h). */
struct NativeScreen;
extern const struct NativeScreen card_screen;
/* Headless runs: write the Lua screen to $Q2_FRAME_OUT (PBM), if set. */
void card_frame_out(void);
