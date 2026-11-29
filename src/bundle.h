#pragma once

#include <stddef.h>
#include <stdint.h>
#include "lua.h"

lua_State *bundle_open(const char *path, void (*setup)(lua_State *),
                       char *error, size_t error_size);

/* Look up a PDZ image/imagetable entry by name and return its raw
 * (decompressed) payload in a malloc'd buffer. Returns 0 on success,
 * -1 when there is no such entry or it is not an image entry. */
int bundle_image_payload(lua_State *lua, const char *name, int *is_table,
                         uint8_t **payload, size_t *payload_len);

int bundle_font_payload(lua_State *lua, const char *name,
                        uint8_t **payload, size_t *payload_len);

/* 0 for a Lua game, 1 for a C game (pdex.bin, no main.pdz), 2 for a
 * bundle with both: open it with native_game_open_mixed first; the C
 * code runs the game when it sets the update callback, and otherwise
 * bundle_open runs main.pdz with the C functions registered. */
int bundle_is_native(const char *bundle);
/* Open a bundle in the native player (see native_api.h); for a bundle
 * with both pdex.bin and main.pdz, failures say it mixes Lua and C. */
int bundle_open_native(const char *bundle, char *error, size_t error_size);
