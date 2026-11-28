#pragma once

#include "lua.h"
#include <stddef.h>

void runtime_set_output(const char *device);
void runtime_configure(const char *bundle);
void runtime_install(lua_State *lua);
void runtime_tick(void);
/* Native games' mixer: adds frames of 48 kHz stereo into mix. */
#include <stdint.h>
void runtime_set_mixer(void (*mix)(int32_t *mix, unsigned frames), int (*active)(void));
void runtime_silence(void);

int runtime_push_sample(lua_State *lua, const unsigned char *data, size_t length);
