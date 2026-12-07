#pragma once

#include <stdint.h>

/* The launch animation (after N64's cartridge insert): a console, cut out of
 * a GIF by tools/launch_anim.py (a .q2la file), played over the Q2 Pod
 * theme's background when a game opens. From a set frame on, the console's
 * display shows the chosen game's card. Frames stay zlib-compressed in
 * memory and are inflated one at a time. */
enum { LAUNCH_VIEW_W = 375, LAUNCH_VIEW_H = 320, LAUNCH_NAME_Y = 270 };

typedef struct LaunchAnim LaunchAnim;

/* The Q2 Pod theme as Q2 Pod hands it to a card game (Q2_POPUP:
 * "<style> <box> <frame> <title> <text> <pick> <pick_text>"); NULL or
 * unreadable gives a dark theme. Colours are 0xRRGGBB. */
typedef struct {
    uint32_t box, title, text, pick;
    int light;
} LaunchTheme;

void launch_theme_read(LaunchTheme *theme, const char *env);
/* The theme's background with a soft pool of its accent behind the
 * console, LAUNCH_VIEW_W x LAUNCH_VIEW_H. */
void launch_backdrop(const LaunchTheme *theme, uint32_t *out);
uint32_t launch_mix(uint32_t a, uint32_t b, unsigned t); /* t 0..256 */

/* NULL if the file is missing or not a valid .q2la. */
LaunchAnim *launch_anim_load(const char *path);
void launch_anim_free(LaunchAnim *anim);

int launch_anim_frames(const LaunchAnim *anim);
int launch_anim_delay(const LaunchAnim *anim, int frame);
/* The size of the console's display, for the game's card; 0 if it has none. */
int launch_anim_screen(const LaunchAnim *anim, int *width, int *height);

/* Frame `frame` over `backdrop` into `out` (both LAUNCH_VIEW_W x
 * LAUNCH_VIEW_H). `card` (screen width x height ink levels, 0 paper ..
 * 255 ink, or NULL) is shown on the console's display from the
 * animation's title frame on. 0 on success. */
int launch_anim_compose(LaunchAnim *anim, int frame, const uint32_t *backdrop,
                        const uint8_t *card, uint32_t *out);
