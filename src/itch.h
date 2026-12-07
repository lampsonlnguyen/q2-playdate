#pragma once

#include <stdint.h>

/* Shows a 375 x 320 colour view (src/library.h). */
typedef void (*ItchPresent)(void *context, const uint32_t *view);

/* pad: the controller feed (src/pad.h), or -1. */
void itch_browse(int input, int pad, ItchPresent present, void *context);
