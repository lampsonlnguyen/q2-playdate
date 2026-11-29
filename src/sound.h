/* Audio decoding shared by the native player (native_sound.c) and the Lua
 * runtime's sound objects (lua_sound.c). */
#pragma once

#include <stdint.h>
#include "lua.h"

/* Load a .pda or .wav sample from the bundle (the extension may be left
 * off). *pcm is malloc'd, interleaved int16. Returns 0 on success. */
int sound_load_pcm(const char *path, int16_t **pcm, uint32_t *frames, int *channels, int *rate);

/* A file player's decoder: .pda/.wav, or MP3 decoded as it plays. */
typedef struct SoundStream SoundStream;
SoundStream *sound_stream_open(const char *path);
void sound_stream_close(SoundStream *stream);
/* Next stereo frame at the stream's rate; 0 at the end. */
int sound_stream_next(SoundStream *stream, int16_t out[2]);
void sound_stream_rewind(SoundStream *stream);
int sound_stream_rate(const SoundStream *stream);
uint32_t sound_stream_total(const SoundStream *stream);   /* frames, 0 unknown */

/* Lua: playdate.sound.sample, .sampleplayer and .fileplayer, on the
 * playdate.sound table at the top of the stack. */
void lua_sound_install(lua_State *lua);
/* Mix `frames` 48 kHz stereo frames of the playing Lua sounds into mix. */
void lua_sound_mix(int32_t *mix, unsigned frames);
int lua_sound_active(void);
/* Deliver finish callbacks the mix raised (game thread, outside Lua). */
void lua_sound_callbacks(void);
/* The game's Lua state is going away: stop everything. */
void lua_sound_reset(void);
