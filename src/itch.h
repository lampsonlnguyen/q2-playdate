#pragma once

#include <stdint.h>

/* Shows a 375 x 320 colour view (src/library.h). */
typedef void (*ItchPresent)(void *context, const uint32_t *view);

void itch_browse(int input, ItchPresent present, void *context);
