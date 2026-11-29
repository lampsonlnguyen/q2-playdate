/* Internals shared by the native API implementation files and the
 * interface card.c and runner.c use to play a native game. */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "image.h"
#include "native.h"

typedef struct { const char *name; NativeHandler handler; } NativeBinding;

extern Native *nat;                 /* the running game */

/* Object handles: a guest pointer naming a host object of some kind
 * (kinds below 100 belong to graphics/sprites/sound, 100+ to the rest). */
uint32_t nobj_new(int kind, void *ptr);
void *nobj_get(uint32_t handle, int kind);
void nobj_set(uint32_t handle, int kind, void *ptr);
void nobj_free(uint32_t handle, int kind);
void nobj_each(int kind, void (*fn)(uint32_t handle, void *ptr));

/* Each API area lists its handlers; native_api_bind matches them by name. */
extern const NativeBinding native_sys_bindings[];
extern const NativeBinding native_gfx_bindings[];
extern const NativeBinding native_sprite_bindings[];
extern const NativeBinding native_sound_bindings[];
extern const NativeBinding native_lua_bindings[];
extern const NativeBinding native_json_bindings[];

/* Graphics (native_gfx.c) */
enum { LCD_COLUMNS = 400, LCD_ROWS = 240, LCD_ROWSIZE = 52 };
void native_gfx_start(void);
void native_gfx_stop(void);
void native_gfx_begin_frame(void);
/* The frame buffer games draw into (guest memory, LCD_ROWSIZE per row). */
uint8_t *native_gfx_frame(void);
/* The displayed frame (getDisplayFrame), also guest memory. */
uint8_t *native_gfx_display(void);
/* Bitmaps: a guest handle for a host Image whose pixels live in guest memory. */
Image *native_bitmap(uint32_t handle);
uint32_t native_bitmap_new(int width, int height, int color, int with_mask);
void native_bitmap_free(uint32_t handle);
void native_gfx_draw_bitmap(uint32_t handle, int x, int y, int flip);
void native_gfx_set_draw_mode(int mode);
int native_gfx_draw_mode(void);
void native_gfx_text(const char *text, int x, int y);
/* Draw the frame rate counter at (x, y) when the game asked for it. */
void native_gfx_fps(int x, int y, float fps);

/* For the sprite system: the draw offset, a clip pushed on the context
 * stack (target coordinates, intersected with the current clip), the
 * background fill for dirty rects, and tilemap drawing. */
void native_gfx_get_offset(int *x, int *y);
void native_gfx_set_offset(int x, int y);
void native_gfx_push_clip(int x, int y, int w, int h);
void native_gfx_pop_clip(void);
void native_gfx_fill_background(int x, int y, int w, int h);
void native_tilemap_draw(uint32_t tilemap, float x, float y);

/* Sprites (native_sprite.c) */
void native_sprite_start(void);
void native_sprite_stop(void);

/* Sound (native_sound.c). The mixer runs at 48 kHz on the game thread:
 * native_sound_mix adds `frames` stereo frames into mix; callbacks raised
 * while mixing are delivered by native_sound_callbacks. */
void native_sound_start(void);
void native_sound_stop(void);
void native_sound_mix(int32_t *mix, unsigned frames);
int native_sound_active(void);
void native_sound_callbacks(void);

/* --- for card.c and runner.c ----------------------------------------- */
/* Load and initialise a native game. Returns 0, or -1 with error set. */
int native_game_open(const char *bundle, char *error, size_t error_size);
/* As native_game_open, for a bundle that also has main.pdz: returns 1
 * when the C code set no update callback, so Lua runs the game (see
 * native_lua.h; native_game_running() stays 0 and the native side only
 * answers calls), 0 when C runs it, -1 on an error. */
int native_game_open_mixed(const char *bundle, char *error, size_t error_size);
/* A Lua+C game whose C code is open and waiting for its Lua state. */
int native_lua_ready(void);
/* Per Lua frame of a Lua+C game: input, sound callbacks. */
void native_game_lua_frame(unsigned buttons, float crank_degrees);
/* Run one frame: the update callback. Returns 1 when the screen changed,
 * 0 when not, -1 on an error (native_game_error says which). */
int native_game_update(void);
/* Input before the frame: held buttons (PDButtons bits) and crank travel
 * in degrees since the last frame. */
void native_game_input(unsigned buttons, float crank_degrees);
/* The displayed screen as 400x240 bytes in card.c's convention
 * (1 = black ink, 0 = white), after scale, offset, flip and inversion. */
void native_game_frame(uint8_t out[LCD_ROWS][LCD_COLUMNS]);
/* Copy the frame buffer to the display (graphics->display, end of frame). */
void native_game_present(void);
/* The displayed frame, packed like the frame buffer. */
const uint8_t *native_game_shown(void);
/* The game's System-menu items (up to three). */
int native_game_menu_count(void);
void native_game_menu_label(int index, char *out, size_t size);
void native_game_menu_select(int index);
void native_game_pause(int paused);
void native_game_close(void);
const char *native_game_error(void);
float native_game_refresh_rate(void);
int native_game_running(void);
