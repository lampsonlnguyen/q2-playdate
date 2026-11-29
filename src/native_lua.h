/* playdate->lua: Lua+C games (native_lua.c). */
#pragma once

#include <stdint.h>
#include "lua.h"

/* The Lua screen, for C code that draws: pull copies it into the native
 * frame buffer (LCD_ROWSIZE bytes a row, 1 = white); push copies back the
 * bytes of `packed` that differ from `before`. */
typedef struct NativeScreen {
    void (*pull)(uint8_t *packed);
    void (*push)(const uint8_t *packed, const uint8_t *before);
} NativeScreen;

/* Make `lua` the game's Lua state and send kEventInitLua (the game
 * registers its functions and classes). Returns 0, or -1 on a game error. */
int native_lua_attach(lua_State *lua, const NativeScreen *screen);
void native_lua_detach(void);
int native_lua_active(void);
/* End of a Lua frame: copy anything C callbacks drew to the Lua screen. */
void native_lua_frame_done(void);

/* For native_gfx.c: C code is about to use the frame buffer (touch), or
 * has been given a pointer to it (expose). */
void native_lua_touch_frame(void);
void native_lua_expose_frame(void);
