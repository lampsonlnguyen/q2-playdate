#pragma once

#include <stdint.h>

/* The launch animation: a .q2la file (tools/launch_anim.py makes one from
 * a GIF) played on the 375 x 320 view when a game opens. Frames stay
 * zlib-compressed in memory and are inflated one at a time. */
typedef struct LaunchAnim LaunchAnim;

/* NULL if the file is missing or not a valid .q2la. */
LaunchAnim *launch_anim_load(const char *path);
void launch_anim_free(LaunchAnim *anim);

int launch_anim_frames(const LaunchAnim *anim);
int launch_anim_delay(const LaunchAnim *anim, int frame);
/* Inflate one frame; 0 on success. */
int launch_anim_decode(LaunchAnim *anim, int frame);
/* The decoded frame's colour (0xRRGGBB) at view (x, y), 0..374 x 0..319;
 * outside the picture, the backdrop. */
uint32_t launch_anim_pixel(const LaunchAnim *anim, int x, int y);
