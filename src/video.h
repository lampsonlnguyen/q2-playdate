/* Playdate .pdv video: a decoder (video.c) and playdate.graphics.video. */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "lua.h"

typedef struct Pdv Pdv;

Pdv *pdv_open(const char *path, char *error, size_t error_size);
void pdv_close(Pdv *video);
int pdv_width(const Pdv *video);
int pdv_height(const Pdv *video);
int pdv_rowbytes(const Pdv *video);
int pdv_frame_count(const Pdv *video);
float pdv_frame_rate(const Pdv *video);
/* Frame n (0-based) as height rows of rowbytes bytes, MSB first, 1 =
 * white; NULL if it can't be decoded. Valid until the next call. */
const uint8_t *pdv_frame(Pdv *video, int n);

/* Add playdate.graphics.video to the playdate table at the top of the stack. */
void video_install(lua_State *lua);
