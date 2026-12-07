#pragma once

#include <stddef.h>
#include <stdint.h>

#include "launch_anim.h"
#include "picker.h"

/* The game library, pause menu and error screen, drawn in colour on the
 * 375 x 320 view in the Q2 Pod theme's colours (after N64's Cover Flow):
 * each game's launcher card on a Playdate-screen frame. */
enum { VIEW_W = LAUNCH_VIEW_W, VIEW_H = LAUNCH_VIEW_H };

/* Where things are, for touch. */
enum {
    LIB_BAR_H = 36,
    LIB_GET_X = VIEW_W - 112, LIB_GET_Y = 6, LIB_GET_W = 100, LIB_GET_H = 24,
    LIB_CARD_W = 232, LIB_CARD_H = 103,          /* the selected card's screen */
    LIB_CARD_Y = 64,                              /* top of the selected card's frame */
    LIB_SIDE_DX = 158,                            /* centre to the next card's centre */
    LIB_MENU_X = 46, LIB_MENU_Y = 62, LIB_MENU_W = VIEW_W - 92, LIB_ROW_H = 34,
};

typedef struct {
    double pos;          /* scroll position, eased towards the selection */
    int menu_row;        /* the highlighted pause-menu row */
} LibraryState;

/* Forget cached cards, names and authors (after a rescan). */
void library_forget(void);

/* The game's name, author and launcher folder from its pdxinfo. */
void library_bundle_details(const char *bundle, char *name, size_t name_size,
                            char *author, size_t author_size,
                            char *images, size_t images_size);

/* Text in the system font as a byte map, 1 where there is ink. */
uint8_t *library_text_map(const char *text, int *width, int *height);
/* Shrink (or grow up to `most` times) an ink map to fit, centred, as
 * ink levels 0..255. */
void library_fit_map(const uint8_t *src, int sw, int sh, uint8_t *out, int width, int height, int most);

/* Advance the scroll animation; 1 while it is still moving. */
int library_animate(LibraryState *state, const Picker *picker);

/* The library: cover flow, the selected game's name and author, hints. */
void library_draw(uint32_t *view, const Picker *picker, const LibraryState *state);
/* The pause menu: Resume, Game Library, Exit, and the game's own items. */
int library_menu_rows(int game_items);
void library_draw_menu(uint32_t *view, const LibraryState *state, const char *game,
                       char items[][32], int game_items);
/* A game that could not run, with the reason. */
void library_draw_error(uint32_t *view, const char *error, const char *build);

/* Touch: which card a tap at (x, y) lands on, as an offset from the
 * selected one (0 the selected card), or LIB_MISS. */
enum { LIB_MISS = 99 };
int library_hit_card(int x, int y);
/* Which pause-menu row a tap lands on, or -1. */
int library_hit_menu(int x, int y, int rows);

/* Get Games (itch.io): a page of titles, then "Next page" / "Previous
 * page" rows (kind 1 / 2; 0 is a game). busy: 0 idle, 1 loading the
 * page, 2 downloading the selected game; tick animates it. */
enum { STORE_ROWS = 6, STORE_TOP = LIB_BAR_H + 12, STORE_ROW_H = 31 };
typedef struct {
    const char *const *labels;
    const int *kinds;
    int rows, selected, page, busy;
    const char *message;
    unsigned tick;
} StoreView;
void library_draw_store(uint32_t *view, const StoreView *store);
/* The visible row (0..STORE_ROWS-1) at a point, or -1. */
int library_hit_store(int x, int y);
