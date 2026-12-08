#define _POSIX_C_SOURCE 200809L

#include "card.h"
#include "file.h"
#include <dirent.h>
#include <sys/stat.h>
#include "bundle.h"
#include "image.h"
#include "picker.h"
#include "itch.h"
#include "native_api.h"
#include "native_lua.h"
#include "video.h"
#include "runtime.h"
#include "launch_anim.h"
#include "library.h"
#include "pad.h"
#include "compat_lua.h"
#include "lauxlib.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <math.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define INPUT_PATH "/tmp/q2-playdate.input.sock"

enum {
    SOURCE_WIDTH = 400, SOURCE_HEIGHT = 240,
    COLOR_BLACK = 0, COLOR_WHITE = 1,
    TOUCH_NONE = 0, TOUCH_DPAD, TOUCH_A, TOUCH_B, TOUCH_CRANK, TOUCH_MENU,
    BACK_KEY = 170, PLAY_KEY = 171, CENTRE_KEY = 218,
    LEFT = 1, RIGHT = 2, UP = 4, DOWN = 8, B = 16, A = 32
};

static uint8_t frame[SOURCE_HEIGHT][SOURCE_WIDTH];
/* Logical framebuffer: the surface games draw into. Its size is
 * 400/scale x 240/scale (400x240 at scale 1); after each update it is
 * upscaled nearest-neighbour into `frame`, inverted to the frame's
 * 1=black convention. Byte values here follow the Playdate convention:
 * 1=white, 0=black. */
static uint8_t logical[SOURCE_HEIGHT][SOURCE_WIDTH];
static int logical_w = SOURCE_WIDTH, logical_h = SOURCE_HEIGHT;
static int display_scale = 1;
static int display_inverted;
static int refresh_rate = 30;

typedef struct GfxSaved {
    DrawTarget target;
    int color, draw_mode, offset_x, offset_y;
    int clip_x, clip_y, clip_w, clip_h;
    int line_width, stroke_location;
    int focus_ref;
    int full;
    /* Current draw pattern (see GfxContext). */
    uint8_t pattern[8], pattern_mask[8];
    int pattern_fg, pattern_bg_paints, pattern_on;
    int line_cap_style;
} GfxSaved;

typedef struct GfxContext {
    DrawTarget target;
    int color, draw_mode, offset_x, offset_y;
    int clip_x, clip_y, clip_w, clip_h;
    int line_width, stroke_location;
    int focus_ref;
    int background_color;
    int stencil_ref;
    /* The stencil: drawing lands only where it is white. */
    Image *stencil;
    int stencil_tile;
    /* Current draw pattern. setColor(), setPattern() and
     * setDitherPattern() are mutually exclusive (Inside Playdate 7.20):
     * setting one replaces the other, so only one of `color` and the
     * pattern is live at a time; `pattern_on` says which.
     * pattern[] holds the 8 row bytes of the 8x8 pattern (MSB-first,
     * bit 1 = foreground pixel); pattern_mask[] holds an 8-row alpha
     * mask (bit 1 = paint this pixel, 0 = leave it alone);
     * pattern_fg is the colour painted where the pattern bit is 1
     * (0 black / 1 white); pattern_bg_paints says whether a 0 bit
     * paints the opposite colour (setPattern: fills paint both black
     * and white pixels) or is transparent (setDitherPattern: only the
     * dithered pixels are drawn). */
    uint8_t pattern[8], pattern_mask[8];
    int pattern_fg, pattern_bg_paints, pattern_on;
    /* Line cap style for drawLine endpoints: 0 butt (flat), 1 square
     * (extend by half the line width), 2 round (semicircle caps).
     * SDK constants kLineCapStyleButt/Square/Round. */
    int line_cap_style;
    GfxSaved stack[32];
    int stack_top;
} GfxContext;

static GfxContext gfx;
static double crank_change;
static int traceback_handler(lua_State *lua);
static int update_game(lua_State *lua);
/* The crank's turn this frame (crank_change is what getCrankChange has
 * not taken yet), and a game's exitToLauncher. */
static double crank_frame;
static int exit_requested;
static unsigned physical, touch, pad_held, pressed, released;
/* The buttons held: the Q2's keys, touch controls and a controller. */
#define HELD() (physical | touch | pad_held)
/* Where the crank's handle is drawn (degrees, clockwise from up). */
static double crank_shown;

static void add_crank(double degrees)
{
    crank_change += degrees;
    crank_frame += degrees;
    crank_shown = fmod(crank_shown + degrees, 360.0);
    if (crank_shown < 0)
        crank_shown += 360.0;
}

/* The screen drawing target, rebuilt whenever the scale changes. */
static void gfx_use_screen(void)
{
    gfx.target.bits = &logical[0][0];
    gfx.target.mask = NULL;
    gfx.target.width = logical_w;
    gfx.target.height = logical_h;
    gfx.target.stride = SOURCE_WIDTH;
    gfx.target.packed = 0;
    gfx.target.screen = 1;
    gfx.focus_ref = LUA_NOREF;
}

/* Reset the graphics state (called on launch, when the previous Lua
 * state has been closed, so any stored registry refs are already dead). */
static void gfx_reset(void)
{
    gfx.stack_top = 0;
    gfx_use_screen();
    gfx.color = 0;  /* the SDK draws in black until told otherwise */
    gfx.draw_mode = 0;
    gfx.offset_x = gfx.offset_y = 0;
    gfx.clip_x = gfx.clip_y = 0;
    gfx.clip_w = gfx.clip_h = -1;
    gfx.line_width = 1;
    gfx.stroke_location = 1;
    gfx.background_color = 1;
    gfx.stencil_ref = LUA_NOREF;
    gfx.stencil = NULL;
    gfx.pattern_on = 0;
    gfx.line_cap_style = 0;
}

/* Current graphics state, for image.c's image/tilemap drawing. */
DrawTarget *gfx_target(void) { return &gfx.target; }
int gfx_draw_mode(void) { return gfx.draw_mode; }
void gfx_offset(int *x, int *y) { *x = gfx.offset_x; *y = gfx.offset_y; }
void gfx_clip(int *x, int *y, int *w, int *h)
{
    *x = gfx.clip_x;
    *y = gfx.clip_y;
    *w = gfx.clip_w;
    *h = gfx.clip_h;
}

/* The Lua screen as the native frame buffer sees it (Lua+C games). */
static void screen_pull(uint8_t *packed)
{
    for (int y = 0; y < LCD_ROWS; y++)
        for (int bx = 0; bx < LCD_ROWSIZE; bx++) {
            unsigned byte = 0;
            for (int b = 0; b < 8; b++) {
                int x = bx * 8 + b;
                int white = x >= LCD_COLUMNS || y >= logical_h || x >= logical_w || logical[y][x];
                byte |= (unsigned)white << (7 - b);
            }
            packed[y * LCD_ROWSIZE + bx] = (uint8_t)byte;
        }
}

static void screen_push(const uint8_t *packed, const uint8_t *before)
{
    for (int y = 0; y < LCD_ROWS && y < logical_h; y++)
        for (int bx = 0; bx < LCD_ROWSIZE; bx++) {
            int i = y * LCD_ROWSIZE + bx;
            if (packed[i] == before[i])
                continue;
            for (int b = 0; b < 8; b++) {
                int x = bx * 8 + b;
                if (x < LCD_COLUMNS && x < logical_w)
                    logical[y][x] = (uint8_t)((packed[i] >> (7 - b)) & 1);
            }
        }
}

const NativeScreen card_screen = {screen_pull, screen_push};

/* Headless runs: Q2_FRAME_OUT names a PBM for the Lua screen. */
void card_frame_out(void)
{
    const char *out = getenv("Q2_FRAME_OUT");
    FILE *file = out ? fopen(out, "wb") : NULL;
    if (!file)
        return;
    fprintf(file, "P4\n%d %d\n", SOURCE_WIDTH, SOURCE_HEIGHT);
    for (int y = 0; y < SOURCE_HEIGHT; y++)
        for (int x = 0; x < SOURCE_WIDTH; x += 8) {
            unsigned char byte = 0;
            for (int b = 0; b < 8; b++)
                byte |= (unsigned char)(logical[y][x + b] ? 0 : 0x80 >> b);
            fputc(byte, file);
        }
    fclose(file);
}

/* Upscale the logical buffer into the physical frame (nearest neighbour,
 * inverted to the frame's 1=black convention). */
static void gfx_upscale(void)
{
    for (int fy = 0; fy < SOURCE_HEIGHT; fy++) {
        int ly = fy * logical_h / SOURCE_HEIGHT;
        for (int fx = 0; fx < SOURCE_WIDTH; fx++) {
            int lx = fx * logical_w / SOURCE_WIDTH;
            int white = logical[ly][lx] != 0;
            if (display_inverted)
                white = !white;
            frame[fy][fx] = (uint8_t)(white ? 0 : 1);
        }
    }
}

/* Plot one pixel in the current colour, applying the draw offset and
 * the clip rect. Coordinates are in the current target's space. */
static void gfx_put(int x, int y)
{
    DrawTarget *target = &gfx.target;
    if (target->screen) {
        x += gfx.offset_x;
        y += gfx.offset_y;
    }
    if (gfx.clip_w >= 0 && (x < gfx.clip_x || x >= gfx.clip_x + gfx.clip_w ||
                            y < gfx.clip_y || y >= gfx.clip_y + gfx.clip_h))
        return;
    if (x < 0 || y < 0 || x >= target->width || y >= target->height)
        return;
    if (gfx.stencil && gfx_stencil_blocks(x, y))
        return;
    if (gfx.pattern_on) {
        /* The pattern tiles every 8 pixels, anchored to the current
         * target's origin (x, y are already post-offset here). */
        int bit = 1 << (7 - (x & 7));
        if (!(gfx.pattern_mask[y & 7] & bit))
            return; /* transparent under the pattern */
        if (gfx.pattern[y & 7] & bit) {
            image_set_pixel(target, x, y, gfx.pattern_fg);
        } else if (gfx.pattern_bg_paints) {
            image_set_pixel(target, x, y, 1 - gfx.pattern_fg);
        }
        return;
    }
    if (gfx.color == 3) {
        int current = image_pixel(target, x, y);
        image_set_pixel(target, x, y, current < 0 ? 0 : 1 - current);
    } else {
        image_set_pixel(target, x, y, gfx.color);
    }
}

static int clamp(int64_t value, int limit)
{
    if (value < 0)
        return 0;
    return value > limit ? limit : (int)value;
}

static void set_buttons(unsigned *source, unsigned state)
{
    unsigned before = HELD();
    *source = state;
    unsigned after = HELD();
    pressed |= after & ~before;
    released |= before & ~after;
}

/* SDK: buttonIsPressed / buttonJustPressed / buttonJustReleased take a
 * kButton* constant or one of the strings "a", "b", "up", "down", "left",
 * "right" (Inside Playdate 6.9). Match case-insensitively: Frogger
 * passes "A" on the title screen but "UP" / "LEFT" / "RIGHT" / "DOWN"
 * (all caps) for movement, so a lower/Titlecase-only match silently
 * drops every direction press. An unknown string matches nothing (the
 * SDK fails silently on a typo'd string). */
static unsigned check_button(lua_State *lua, int index)
{
    /* NB: lua_isstring() is also true for numbers, so test the type
     * directly: a kButton* constant (an integer) must not fall into
     * the string branch, where lua_tostring() would turn 32 into "32"
     * and match nothing. That broke every game that passes constants
     * (Celeste reads buttons only via kButtonA etc., so its title
     * stopped responding to A entirely). */
    if (lua_type(lua, index) == LUA_TSTRING) {
        const char *name = lua_tostring(lua, index);
        static const struct {
            const char *name;
            unsigned mask;
        } buttons[] = {
            {"a", 32}, {"b", 16}, {"up", 4},
            {"down", 8}, {"left", 1}, {"right", 2},
        };
        for (size_t i = 0; i < sizeof buttons / sizeof *buttons; i++) {
            if (strcasecmp(name, buttons[i].name) == 0)
                return buttons[i].mask;
        }
        return 0;
    }
    return (unsigned)luaL_checkinteger(lua, index);
}

static int button_pressed(lua_State *lua)
{
    unsigned mask = check_button(lua, 1);
    lua_pushboolean(lua, ((HELD()) & mask) != 0);
    return 1;
}

static int button_just_pressed(lua_State *lua)
{
    lua_pushboolean(lua, (pressed & check_button(lua, 1)) != 0);
    return 1;
}

static int button_just_released(lua_State *lua)
{
    lua_pushboolean(lua, (released & check_button(lua, 1)) != 0);
    return 1;
}

static int clear_frame(lua_State *lua)
{
    draw_target_clear(&gfx.target, luaL_optinteger(lua, 1, gfx.background_color));
    return 0;
}

static int set_color(lua_State *lua)
{
    int color = luaL_checkinteger(lua, 1);
    if (color < 0 || color > 3)
        return luaL_argerror(lua, 1, "invalid color");
    gfx.color = color;
    gfx.pattern_on = 0; /* setColor() replaces any pattern */
    return 0;
}

static int set_background_color(lua_State *lua)
{
    int color = luaL_checkinteger(lua, 1);
    if (color < 0 || color > 2)
        return luaL_argerror(lua, 1, "invalid color");
    gfx.background_color = color;
    return 0;
}

static int get_background_color(lua_State *lua)
{
    lua_pushinteger(lua, gfx.background_color);
    return 1;
}

/* One pixel of an image, as lua_image_get_pixel reports it: 0 black,
 * 1 white, 2 clear (outside the image, outside the trimmed bitmap, or
 * masked out). Used by the setPattern(image) form. */
static int pattern_image_pixel(const Image *image, int x, int y)
{
    if (x < 0 || y < 0 || x >= image->width || y >= image->height)
        return 2;
    int sx = x - image->xoff, sy = y - image->yoff;
    if (sx < 0 || sy < 0 || sx >= image->bw || sy >= image->bh)
        return 2;
    if (image->mask &&
        !((image->mask[sy * image->rowbytes + sx / 8] >> (7 - sx % 8)) & 1))
        return 2;
    int value = (image->bitmap[sy * image->rowbytes + sx / 8] >> (7 - sx % 8)) & 1;
    return image->inverted ? 1 - value : value;
}

/* SDK: playdate.graphics.setPattern(pattern) / setPattern(image, [x, y]).
 * The table form is 8 numbers, one row byte each (bit set = white, MSB
 * first); an optional second 8 numbers form an alpha mask. The image
 * form takes the 8x8 block at (x, y) of the image (white pixel = set
 * bit, anything else = clear bit, fully opaque mask). A set pattern
 * replaces the current colour. Frogger calls the table form twice per
 * frame (background band, timer bar). */
static int set_pattern(lua_State *lua)
{
    if (image_is(lua, 1)) {
        Image *image = image_check(lua, 1);
        int ox = (int)luaL_optinteger(lua, 2, 0);
        int oy = (int)luaL_optinteger(lua, 3, 0);
        for (int row = 0; row < 8; row++) {
            uint8_t bits = 0;
            for (int col = 0; col < 8; col++)
                if (pattern_image_pixel(image, ox + col, oy + row) == 1)
                    bits |= (uint8_t)(1 << (7 - col));
            gfx.pattern[row] = bits;
            gfx.pattern_mask[row] = 0xff;
        }
    } else {
        luaL_checktype(lua, 1, LUA_TTABLE);
        lua_Integer len = lua_rawlen(lua, 1);
        if (len < 8)
            return luaL_argerror(lua, 1, "pattern needs 8 numbers");
        for (int row = 0; row < 8; row++) {
            lua_rawgeti(lua, 1, row + 1);
            if (!lua_isinteger(lua, -1))
                return luaL_argerror(lua, 1, "pattern entries must be integers");
            gfx.pattern[row] = (uint8_t)(lua_tointeger(lua, -1) & 0xff);
            lua_pop(lua, 1);
            if (len >= 16) {
                lua_rawgeti(lua, 1, row + 9);
                if (!lua_isinteger(lua, -1))
                    return luaL_argerror(lua, 1, "pattern mask entries must be integers");
                gfx.pattern_mask[row] = (uint8_t)(lua_tointeger(lua, -1) & 0xff);
                lua_pop(lua, 1);
            } else {
                gfx.pattern_mask[row] = 0xff;
            }
        }
    }
    gfx.pattern_fg = 1; /* bit set = white, bit clear = black */
    gfx.pattern_bg_paints = 1;
    gfx.pattern_on = 1;
    return 0;
}

/* SDK: playdate.graphics.getPattern() — the current pattern as a table
 * of 8 row bytes, or nil when a solid colour is set. For a dither
 * pattern this is the computed 8x8 dither mask (bit 1 = drawn pixel). */
static int get_pattern(lua_State *lua)
{
    if (!gfx.pattern_on) {
        lua_pushnil(lua);
        return 1;
    }
    lua_newtable(lua);
    for (int row = 0; row < 8; row++) {
        lua_pushinteger(lua, gfx.pattern[row]);
        lua_rawseti(lua, -2, row + 1);
    }
    return 1;
}

/* SDK: playdate.graphics.setDitherPattern(alpha, [ditherType]).
 * The dither type is one of playdate.graphics.image.kDitherType*
 * (0 none, 1 diagonal line, 2 vertical line, 3 horizontal line,
 * 4 screen, 5 Bayer 2x2, 6 Bayer 4x4, 7 Bayer 8x8; the error-diffusion
 * types 8-10 are treated as Bayer 8x8, which the SDK itself calls
 * "very unpredictable" here). The default type is Bayer 8x8.
 * The pattern is computed from image_dither_value() (same thresholds
 * as drawFaded): a pixel is drawn when dither_value < alpha for a
 * black pattern, and when dither_value >= alpha for a white one —
 * the SDK inverts alpha when the current colour is white (a known
 * bug, kept: 1.0 transparent, 0 opaque). Only the dithered pixels
 * are painted; the rest stay transparent. XTRIS uses this for its
 * background (0.8), toast drop shadows (0.25) and menu pages (0.5),
 * all Bayer 8x8. */
static int set_dither_pattern(lua_State *lua)
{
    double alpha = luaL_checknumber(lua, 1);
    int type = (int)luaL_optinteger(lua, 2, 7);
    if (type < 0 || type > 10)
        return luaL_argerror(lua, 2, "invalid dither type");
    if (type >= 8)
        type = 7; /* error-diffusion dithers: fall back to Bayer 8x8 */
    if (alpha < 0)
        alpha = 0;
    if (alpha > 1)
        alpha = 1;
    int white = gfx.color == 1; /* current colour decides the dither colour */
    for (int y = 0; y < 8; y++) {
        uint8_t bits = 0;
        for (int x = 0; x < 8; x++) {
            double value = image_dither_value(type, x, y);
            int drawn = white ? value >= alpha : value < alpha;
            if (drawn)
                bits |= (uint8_t)(1 << (7 - x));
        }
        gfx.pattern[y] = bits;
        gfx.pattern_mask[y] = bits; /* only the dithered pixels paint */
    }
    gfx.pattern_fg = white ? 1 : 0;
    gfx.pattern_bg_paints = 0;
    gfx.pattern_on = 1;
    return 0;
}

/* Fill a rectangle in the current target, applying the draw offset and
 * the clip rect. */
/* Coordinates arrive as floats from games; the SDK truncates them. */
static int check_coord(lua_State *lua, int index)
{
    return (int)luaL_checknumber(lua, index);
}

static int fill_rect(lua_State *lua)
{
    rect_expand(lua, 1);
    int64_t x = check_coord(lua, 1);
    int64_t y = check_coord(lua, 2);
    int64_t width = check_coord(lua, 3);
    int64_t height = check_coord(lua, 4);
    DrawTarget *target = &gfx.target;
    if (target->screen) {
        x += gfx.offset_x;
        y += gfx.offset_y;
    }
    if (gfx.clip_w >= 0) {
        int64_t cx = gfx.clip_x, cy = gfx.clip_y;
        int64_t cr = cx + gfx.clip_w, cb = cy + gfx.clip_h;
        if (x < cx) { width -= cx - x; x = cx; }
        if (y < cy) { height -= cy - y; y = cy; }
        if (x + width > cr) width = cr - x;
        if (y + height > cb) height = cb - y;
    }
    int left = clamp(x, target->width);
    int top = clamp(y, target->height);
    int right = clamp(x + width, target->width);
    int bottom = clamp(y + height, target->height);
    if (right <= left || bottom <= top)
        return 0;
    /* The memset fast path paints a solid colour; a pattern must go
     * through gfx_put so each pixel is looked up in the pattern. */
    if (!gfx.pattern_on && !gfx.stencil && !target->packed && (gfx.color == 0 || gfx.color == 1)) {
        for (int row = top; row < bottom; row++)
            memset(&target->bits[row * target->stride + left],
                   gfx.color, (size_t)(right - left));
        return 0;
    }
    for (int row = top; row < bottom; row++)
        for (int col = left; col < right; col++)
            gfx_put(col, row);
    return 0;
}

static int draw_rect(lua_State *lua)
{
    rect_expand(lua, 1);
    int64_t x = check_coord(lua, 1), y = check_coord(lua, 2);
    int64_t w = check_coord(lua, 3), h = check_coord(lua, 4);
    if (w <= 0 || h <= 0)
        return 0;
    for (int64_t col = x; col < x + w; col++) {
        gfx_put((int)col, (int)y);
        gfx_put((int)col, (int)(y + h - 1));
    }
    for (int64_t row = y + 1; row < y + h - 1; row++) {
        gfx_put((int)x, (int)row);
        gfx_put((int)(x + w - 1), (int)row);
    }
    return 0;
}

/* Plot one point of a stroked line, applying the line width as a
 * square brush (the SDK's wide lines are square-ish; the brush is
 * centred on the point). */
static void fill_ellipse(int x, int y, int w, int h);

static void draw_line_point(int x, int y)
{
    if (gfx.line_width <= 1) {
        gfx_put(x, y);
        return;
    }
    int half = gfx.line_width / 2;
    for (int oy = -half; oy <= half; oy++)
        for (int ox = -half; ox <= half; ox++)
            gfx_put(x + ox, y + oy);
}

static void draw_line_points(int x, int y, int end_x, int end_y)
{
    int start_x = x, start_y = y;
    /* Square caps extend the line by half the width at each end;
     * round caps draw a disc of the line width at each end. */
    if (gfx.line_cap_style == 1 && gfx.line_width > 1) {
        double len = sqrt((double)(end_x - x) * (end_x - x) +
                          (double)(end_y - y) * (end_y - y));
        if (len > 0) {
            int half = gfx.line_width / 2;
            int ex = (int)llround((end_x - x) / len * half);
            int ey = (int)llround((end_y - y) / len * half);
            x -= ex;
            y -= ey;
            end_x += ex;
            end_y += ey;
        }
    }
    int dx = abs(end_x - x), dy = -abs(end_y - y);
    int sx = x < end_x ? 1 : -1, sy = y < end_y ? 1 : -1;
    int error = dx + dy;
    for (;;) {
        draw_line_point(x, y);
        if (x == end_x && y == end_y)
            break;
        int twice = 2 * error;
        if (twice >= dy) {
            error += dy;
            x += sx;
        }
        if (twice <= dx) {
            error += dx;
            y += sy;
        }
    }
    if (gfx.line_cap_style == 2 && gfx.line_width > 1) {
        int half = gfx.line_width / 2;
        fill_ellipse(start_x - half, start_y - half, 2 * half + 1, 2 * half + 1);
        fill_ellipse(end_x - half, end_y - half, 2 * half + 1, 2 * half + 1);
    }
}

/* SDK: playdate.graphics.setLineCapStyle(style) / getLineCapStyle().
 * 0 butt, 1 square, 2 round (kLineCapStyleButt/Square/Round). */
static int set_line_cap_style(lua_State *lua)
{
    int style = luaL_checkinteger(lua, 1);
    if (style < 0 || style > 2)
        return luaL_argerror(lua, 1, "invalid line cap style");
    gfx.line_cap_style = style;
    return 0;
}

static int get_line_cap_style(lua_State *lua)
{
    lua_pushinteger(lua, gfx.line_cap_style);
    return 1;
}

/* Read a rect argument: either 4 numbers (x, y, w, h) starting at
 * `index`, or a playdate.geometry.rect at `index` with `radius` as
 * the next argument. Returns the radius. */
static double check_round_rect(lua_State *lua, int index,
                               int *x, int *y, int *w, int *h)
{
    if (lua_isnumber(lua, index)) {
        *x = check_coord(lua, index);
        *y = check_coord(lua, index + 1);
        *w = check_coord(lua, index + 2);
        *h = check_coord(lua, index + 3);
        return luaL_checknumber(lua, index + 4);
    }
    lua_getfield(lua, index, "x");
    lua_getfield(lua, index, "y");
    lua_getfield(lua, index, "w");
    lua_getfield(lua, index, "h");
    *x = (int)luaL_checknumber(lua, -4);
    *y = (int)luaL_checknumber(lua, -3);
    *w = (int)luaL_checknumber(lua, -2);
    *h = (int)luaL_checknumber(lua, -1);
    lua_pop(lua, 4);
    return luaL_checknumber(lua, index + 1);
}

/* SDK: playdate.graphics.fillRoundRect(x, y, w, h, radius) /
 * fillRoundRect(rect, radius). Row-scan fill: the middle rows span
 * the full width; the corner rows shrink by the corner-circle
 * half-chord. Same half-pixel convention as fill_ellipse. */
static int fill_round_rect(lua_State *lua)
{
    int x, y, w, h;
    double radius = check_round_rect(lua, 1, &x, &y, &w, &h);
    if (w <= 0 || h <= 0)
        return 0;
    double r = radius;
    if (r < 0)
        r = 0;
    if (r > w / 2.0)
        r = w / 2.0;
    if (r > h / 2.0)
        r = h / 2.0;
    for (int row = y; row < y + h; row++) {
        double cy = row + 0.5;
        int left = x, right = x + w - 1;
        if (r > 0) {
            double top_c = y + r, bot_c = y + h - r;
            double dy = 0;
            if (cy < top_c)
                dy = top_c - cy;
            else if (cy > bot_c)
                dy = cy - bot_c;
            if (dy > 0) {
                double half = sqrt(r * r - dy * dy);
                left = (int)ceil(x + r - half);
                right = (int)floor(x + w - r + half);
            }
        }
        for (int col = left; col <= right; col++)
            gfx_put(col, row);
    }
    return 0;
}

/* SDK: playdate.graphics.drawRoundRect(x, y, w, h, radius) /
 * drawRoundRect(rect, radius). Four straight edges plus four
 * quarter-ellipse arcs sampled by angle. */
static int draw_round_rect(lua_State *lua)
{
    int x, y, w, h;
    double radius = check_round_rect(lua, 1, &x, &y, &w, &h);
    if (w <= 0 || h <= 0)
        return 0;
    double r = radius;
    if (r < 0)
        r = 0;
    if (r > w / 2.0)
        r = w / 2.0;
    if (r > h / 2.0)
        r = h / 2.0;
    int ir = (int)llround(r);
    if (ir <= 0) {
        /* No rounding: a plain rect outline. */
        for (int col = x; col < x + w; col++) {
            gfx_put(col, y);
            gfx_put(col, y + h - 1);
        }
        for (int row = y + 1; row < y + h - 1; row++) {
            gfx_put(x, row);
            gfx_put(x + w - 1, row);
        }
        return 0;
    }
    /* Straight edges, inset by the radius. */
    draw_line_points(x + ir, y, x + w - ir, y);
    draw_line_points(x + ir, y + h - 1, x + w - ir, y + h - 1);
    draw_line_points(x, y + ir, x, y + h - ir);
    draw_line_points(x + w - 1, y + ir, x + w - 1, y + h - ir);
    /* Quarter arcs: sample every ~4 degrees, more for large radii. */
    int steps = ir * 2 + 8;
    if (steps < 12)
        steps = 12;
    if (steps > 64)
        steps = 64;
    double cx[4] = {x + r, x + w - r, x + w - r, x + r};
    double cy[4] = {y + r, y + r, y + h - r, y + h - r};
    double start[4] = {180, 270, 0, 90};
    for (int corner = 0; corner < 4; corner++) {
        for (int i = 0; i <= steps; i++) {
            double angle = (start[corner] + 90.0 * i / steps) * 3.141592653589793 / 180.0;
            int px = (int)llround(cx[corner] + r * cos(angle));
            int py = (int)llround(cy[corner] + r * sin(angle));
            draw_line_point(px, py);
        }
    }
    return 0;
}

static int draw_line(lua_State *lua)
{
    int xy[4];
    for (int i = 0; i < 4; i++) {
        lua_Number value = luaL_checknumber(lua, i + 1);
        if (value < -4096 || value > 4096)
            return luaL_argerror(lua, i + 1, "line coordinate out of range");
        xy[i] = (int)value;
    }
    draw_line_points(xy[0], xy[1], xy[2], xy[3]);
    return 0;
}

/* Ellipse helpers: the ellipse inscribed in the rect (x, y, w, h). */
static void fill_ellipse(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0)
        return;
    double cx = x + w / 2.0, cy = y + h / 2.0;
    double rx = w / 2.0, ry = h / 2.0;
    for (int row = y; row < y + h; row++) {
        double ny = (row + 0.5 - cy) / ry;
        if (ny < -1 || ny > 1)
            continue;
        double half = rx * sqrt(1 - ny * ny);
        int left = (int)ceil(cx - half);
        int right = (int)floor(cx + half);
        for (int col = left; col <= right; col++)
            gfx_put(col, row);
    }
}

static void draw_ellipse(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0)
        return;
    double cx = x + w / 2.0, cy = y + h / 2.0;
    double rx = w / 2.0, ry = h / 2.0;
    for (int row = y; row < y + h; row++) {
        double ny = (row + 0.5 - cy) / ry;
        if (ny < -1 || ny > 1)
            continue;
        double half = rx * sqrt(1 - ny * ny);
        gfx_put((int)ceil(cx - half), row);
        gfx_put((int)floor(cx + half), row);
    }
}

static int draw_circle_at_point(lua_State *lua)
{
    int x = check_coord(lua, 1);
    int y = check_coord(lua, 2);
    int radius = check_coord(lua, 3);
    draw_ellipse(x - radius, y - radius, 2 * radius + 1, 2 * radius + 1);
    return 0;
}

static int fill_circle_at_point(lua_State *lua)
{
    int x = check_coord(lua, 1);
    int y = check_coord(lua, 2);
    int radius = check_coord(lua, 3);
    fill_ellipse(x - radius, y - radius, 2 * radius + 1, 2 * radius + 1);
    return 0;
}

static int draw_ellipse_in_rect(lua_State *lua)
{
    draw_ellipse(check_coord(lua, 1), check_coord(lua, 2),
                 check_coord(lua, 3), check_coord(lua, 4));
    return 0;
}

static int fill_ellipse_in_rect(lua_State *lua)
{
    fill_ellipse(check_coord(lua, 1), check_coord(lua, 2),
                 check_coord(lua, 3), check_coord(lua, 4));
    return 0;
}

static int set_line_width(lua_State *lua)
{
    gfx.line_width = check_coord(lua, 1);
    if (gfx.line_width < 1)
        gfx.line_width = 1;
    return 0;
}

static int get_line_width(lua_State *lua)
{
    lua_pushinteger(lua, gfx.line_width);
    return 1;
}

static int set_stroke_location(lua_State *lua)
{
    gfx.stroke_location = luaL_checkinteger(lua, 1);
    return 0;
}

static int get_stroke_location(lua_State *lua)
{
    lua_pushinteger(lua, gfx.stroke_location);
    return 1;
}

/* setClipRect takes world coordinates: the rect moves with the draw
 * offset as it is now. setScreenClipRect takes the screen's. */
static int set_screen_clip_rect(lua_State *lua)
{
    rect_expand(lua, 1);
    gfx.clip_x = check_coord(lua, 1);
    gfx.clip_y = check_coord(lua, 2);
    gfx.clip_w = check_coord(lua, 3);
    gfx.clip_h = check_coord(lua, 4);
    return 0;
}

static int set_clip_rect(lua_State *lua)
{
    rect_expand(lua, 1);
    set_screen_clip_rect(lua);
    if (gfx.target.screen) {
        gfx.clip_x += gfx.offset_x;
        gfx.clip_y += gfx.offset_y;
    }
    return 0;
}

static int clear_clip_rect(lua_State *lua)
{
    (void)lua;
    gfx.clip_w = gfx.clip_h = -1;
    return 0;
}

static int get_clip_rect(lua_State *lua)
{
    if (gfx.clip_w < 0) {
        /* No clip rect set: the SDK reports the full display. */
        lua_pushinteger(lua, 0);
        lua_pushinteger(lua, 0);
        lua_pushinteger(lua, logical_w);
        lua_pushinteger(lua, logical_h);
        return 4;
    }
    lua_pushinteger(lua, gfx.clip_x - (gfx.target.screen ? gfx.offset_x : 0));
    lua_pushinteger(lua, gfx.clip_y - (gfx.target.screen ? gfx.offset_y : 0));
    lua_pushinteger(lua, gfx.clip_w);
    lua_pushinteger(lua, gfx.clip_h);
    return 4;
}

static int get_screen_clip_rect(lua_State *lua)
{
    if (gfx.clip_w < 0) {
        lua_pushinteger(lua, 0);
        lua_pushinteger(lua, 0);
        lua_pushinteger(lua, logical_w);
        lua_pushinteger(lua, logical_h);
        return 4;
    }
    lua_pushinteger(lua, gfx.clip_x);
    lua_pushinteger(lua, gfx.clip_y);
    lua_pushinteger(lua, gfx.clip_w);
    lua_pushinteger(lua, gfx.clip_h);
    return 4;
}

static int set_image_draw_mode(lua_State *lua)
{
    gfx.draw_mode = luaL_checkinteger(lua, 1);
    if (gfx.draw_mode < 0 || gfx.draw_mode > 7)
        return luaL_argerror(lua, 1, "invalid draw mode");
    return 0;
}

static int get_image_draw_mode(lua_State *lua)
{
    lua_pushinteger(lua, gfx.draw_mode);
    return 1;
}

static int set_draw_offset(lua_State *lua)
{
    gfx.offset_x = check_coord(lua, 1);
    gfx.offset_y = check_coord(lua, 2);
    return 0;
}

static int get_draw_offset(lua_State *lua)
{
    lua_pushinteger(lua, gfx.offset_x);
    lua_pushinteger(lua, gfx.offset_y);
    return 2;
}

/* Install an image as the current draw target. The image's mask is
 * allocated here if it has none, so the target's mask pointer stays in
 * sync with the image for the whole focus session. */
static void gfx_focus_image(lua_State *lua, Image *image, int index)
{
    if (!image->mask) {
        size_t bytes = (size_t)image->bh * image->rowbytes;
        image->mask = malloc(bytes);
        if (image->mask)
            memset(image->mask, 0xff, bytes);
    }
    gfx.target.bits = image->bitmap;
    gfx.target.mask = image->mask;
    gfx.target.width = image->width;
    gfx.target.height = image->height;
    gfx.target.stride = image->rowbytes;
    gfx.target.packed = 1;
    gfx.target.screen = 0;
    lua_pushvalue(lua, index);
    gfx.focus_ref = luaL_ref(lua, LUA_REGISTRYINDEX);
}

static int push_context(lua_State *lua, int full)
{
    /* SDK: pushContext([image]) — with no image (or nil) the target
     * stays the display framebuffer; the call only saves the graphics
     * state (and, for pushContext, resets it). XTRIS's background()
     * does exactly this: pushContext() with no argument, dither-fill
     * the screen, popContext(). Previously image_check() rejected the
     * missing argument with "image expected". */
    Image *image = NULL;
    if (!lua_isnoneornil(lua, 1))
        image = image_check(lua, 1);
    if (gfx.stack_top >= (int)(sizeof gfx.stack / sizeof *gfx.stack))
        return luaL_error(lua, "graphics context stack overflow");
    GfxSaved *saved = &gfx.stack[gfx.stack_top++];
    saved->target = gfx.target;
    saved->color = gfx.color;
    saved->draw_mode = gfx.draw_mode;
    saved->offset_x = gfx.offset_x;
    saved->offset_y = gfx.offset_y;
    saved->clip_x = gfx.clip_x;
    saved->clip_y = gfx.clip_y;
    saved->clip_w = gfx.clip_w;
    saved->clip_h = gfx.clip_h;
    saved->line_width = gfx.line_width;
    saved->stroke_location = gfx.stroke_location;
    saved->focus_ref = gfx.focus_ref;
    saved->full = full;
    memcpy(saved->pattern, gfx.pattern, sizeof gfx.pattern);
    memcpy(saved->pattern_mask, gfx.pattern_mask, sizeof gfx.pattern_mask);
    saved->pattern_fg = gfx.pattern_fg;
    saved->pattern_bg_paints = gfx.pattern_bg_paints;
    saved->pattern_on = gfx.pattern_on;
    saved->line_cap_style = gfx.line_cap_style;
    if (image) {
        gfx_focus_image(lua, image, 1);
    } else {
        /* No new target: leave gfx.target alone and clear the focus
         * ref so pop_context() does not unref the outer context's
         * image ref (which the saved entry still holds). */
        gfx.focus_ref = LUA_NOREF;
    }
    if (full) {
        gfx.color = 0;
        gfx.draw_mode = 0;
        gfx.offset_x = gfx.offset_y = 0;
        gfx.clip_x = gfx.clip_y = 0;
        gfx.clip_w = gfx.clip_h = -1;
        gfx.line_width = 1;
        gfx.stroke_location = 1;
        gfx.pattern_on = 0;
        gfx.line_cap_style = 0;
    }
    return 0;
}

static int lua_push_context(lua_State *lua) { return push_context(lua, 1); }
static int pop_context(lua_State *lua);

/* lockFocus(image) is not a stack: a second lockFocus moves the focus to
 * the new image, and unlockFocus goes back to where drawing was before
 * the first (DrumMachine locks its grid image again before unlocking). */
static int lua_lock_focus(lua_State *lua)
{
    if (gfx.stack_top > 0 && gfx.stack[gfx.stack_top - 1].full == 2) {
        Image *image = image_check(lua, 1);
        if (gfx.focus_ref != LUA_NOREF)
            luaL_unref(lua, LUA_REGISTRYINDEX, gfx.focus_ref);
        gfx_focus_image(lua, image, 1);
        return 0;
    }
    push_context(lua, 0);
    gfx.stack[gfx.stack_top - 1].full = 2;
    return 0;
}

static int lua_unlock_focus(lua_State *lua)
{
    if (gfx.stack_top > 0 && gfx.stack[gfx.stack_top - 1].full == 2)
        return pop_context(lua);
    return 0;
}

static int pop_context(lua_State *lua)
{
    if (gfx.stack_top <= 0)
        return luaL_error(lua, "graphics context stack underflow");
    GfxSaved *saved = &gfx.stack[--gfx.stack_top];
    if (gfx.focus_ref != LUA_NOREF)
        luaL_unref(lua, LUA_REGISTRYINDEX, gfx.focus_ref);
    gfx.target = saved->target;
    gfx.color = saved->color;
    gfx.draw_mode = saved->draw_mode;
    gfx.offset_x = saved->offset_x;
    gfx.offset_y = saved->offset_y;
    gfx.clip_x = saved->clip_x;
    gfx.clip_y = saved->clip_y;
    gfx.clip_w = saved->clip_w;
    gfx.clip_h = saved->clip_h;
    gfx.line_width = saved->line_width;
    gfx.stroke_location = saved->stroke_location;
    gfx.focus_ref = saved->focus_ref;
    memcpy(gfx.pattern, saved->pattern, sizeof gfx.pattern);
    memcpy(gfx.pattern_mask, saved->pattern_mask, sizeof gfx.pattern_mask);
    gfx.pattern_fg = saved->pattern_fg;
    gfx.pattern_bg_paints = saved->pattern_bg_paints;
    gfx.pattern_on = saved->pattern_on;
    gfx.line_cap_style = saved->line_cap_style;
    return 0;
}

static int set_stencil_image(lua_State *lua)
{
    Image *image = image_check(lua, 1);
    if (gfx.stencil_ref != LUA_NOREF)
        luaL_unref(lua, LUA_REGISTRYINDEX, gfx.stencil_ref);
    lua_pushvalue(lua, 1);
    gfx.stencil_ref = luaL_ref(lua, LUA_REGISTRYINDEX);
    gfx.stencil = image;
    gfx.stencil_tile = lua_toboolean(lua, 2);
    return 0;
}

/* Whether the stencil keeps drawing off target pixel (x, y). */
int gfx_stencil_blocks(int x, int y)
{
    const Image *s = gfx.stencil;
    if (!s)
        return 0;
    if (gfx.stencil_tile && s->width > 0 && s->height > 0) {
        x %= s->width;
        y %= s->height;
        if (x < 0) x += s->width;
        if (y < 0) y += s->height;
    }
    int sx = x - s->xoff, sy = y - s->yoff;
    if (sx < 0 || sy < 0 || sx >= s->bw || sy >= s->bh)
        return 1;
    if (s->mask && !((s->mask[sy * s->rowbytes + sx / 8] >> (7 - sx % 8)) & 1))
        return 1;
    int white = (s->bitmap[sy * s->rowbytes + sx / 8] >> (7 - sx % 8)) & 1;
    if (s->inverted)
        white = !white;
    return !white;
}

static int clear_stencil(lua_State *lua)
{
    gfx.stencil = NULL;
    if (gfx.stencil_ref != LUA_NOREF) {
        luaL_unref(lua, LUA_REGISTRYINDEX, gfx.stencil_ref);
        gfx.stencil_ref = LUA_NOREF;
    }
    return 0;
}

static int draw_text_stub(lua_State *lua)
{
    return font_current_text(lua, 1);
}

static int get_text_size(lua_State *lua)
{
    return font_current_text(lua, 0);
}

static int get_font(lua_State *lua)
{
    lua_getfield(lua, LUA_REGISTRYINDEX, "q2.current.font");
    return 1;
}

static int set_font(lua_State *lua)
{
    if (lua_isnil(lua, 1)) {
        /* Reset to the default font. */
        lua_getfield(lua, LUA_REGISTRYINDEX, "q2.default.font");
        lua_setfield(lua, LUA_REGISTRYINDEX, "q2.current.font");
        return 0;
    }
    lua_pushvalue(lua, 1);
    lua_setfield(lua, LUA_REGISTRYINDEX, "q2.current.font");
    return 0;
}

static int draw_fps(lua_State *lua)
{
    (void)lua;
    return 0;
}

/* --- playdate.display -------------------------------------------------- */

static int display_set_scale(lua_State *lua)
{
    int scale = luaL_checkinteger(lua, 1);
    if (scale < 1 || scale > 8)
        return luaL_argerror(lua, 1, "scale must be 1..8");
    display_scale = scale;
    logical_w = SOURCE_WIDTH / scale;
    logical_h = SOURCE_HEIGHT / scale;
    memset(logical, 1, sizeof logical);
    if (gfx.target.screen)
        gfx_use_screen();
    return 0;
}

static int display_get_scale(lua_State *lua)
{
    lua_pushinteger(lua, display_scale);
    return 1;
}

static int display_get_width(lua_State *lua)
{
    lua_pushinteger(lua, logical_w);
    return 1;
}

static int display_get_height(lua_State *lua)
{
    lua_pushinteger(lua, logical_h);
    return 1;
}

static int display_get_size(lua_State *lua)
{
    lua_pushinteger(lua, logical_w);
    lua_pushinteger(lua, logical_h);
    return 2;
}

static int display_get_rect(lua_State *lua)
{
    rect_push(lua, 0, 0, logical_w, logical_h);
    return 1;
}

static int display_set_offset(lua_State *lua)
{
    return set_draw_offset(lua);
}

static int display_get_offset(lua_State *lua)
{
    return get_draw_offset(lua);
}

static int display_set_refresh_rate(lua_State *lua)
{
    /* The runner ticks at 30 fps regardless; the rate is stored only. */
    refresh_rate = luaL_checkinteger(lua, 1);
    return 0;
}

static int display_get_refresh_rate(lua_State *lua)
{
    lua_pushinteger(lua, refresh_rate);
    return 1;
}

static int display_set_inverted(lua_State *lua)
{
    display_inverted = lua_toboolean(lua, 1);
    return 0;
}

static int display_get_inverted(lua_State *lua)
{
    lua_pushboolean(lua, display_inverted);
    return 1;
}

static int display_flush(lua_State *lua)
{
    (void)lua;
    return 0;
}

static int display_set_mosaic(lua_State *lua)
{
    (void)lua;
    return 0;
}

static int display_get_mosaic(lua_State *lua)
{
    lua_pushinteger(lua, 0);
    lua_pushinteger(lua, 0);
    return 2;
}

static int display_set_flipped(lua_State *lua)
{
    (void)lua;
    return 0;
}

static int get_crank_change(lua_State *lua)
{
    lua_pushnumber(lua, crank_change);
    crank_change = 0;
    return 1;
}

static int helper_pressed(lua_State *lua) { lua_pushinteger(lua, pressed); return 1; }
static int helper_released(lua_State *lua) { lua_pushinteger(lua, released); return 1; }

static int helper_clock(lua_State *lua)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    lua_pushinteger(lua, (lua_Integer)now.tv_sec * 1000 + now.tv_nsec / 1000000);
    return 1;
}

static int helper_unix_time(lua_State *lua)
{
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    lua_pushinteger(lua, (lua_Integer)now.tv_sec);
    lua_pushinteger(lua, now.tv_nsec / 1000000);
    return 2;
}

/* The local zone's offset from UTC, in seconds. */
static int helper_zone_offset(lua_State *lua)
{
    time_t now = time(NULL);
    struct tm local, utc;
    localtime_r(&now, &local);
    gmtime_r(&now, &utc);
    utc.tm_isdst = local.tm_isdst;
    /* mktime reads the UTC fields as local time: the difference is the
     * zone's offset. */
    lua_pushinteger(lua, (lua_Integer)(now - mktime(&utc)));
    return 1;
}

/* playdate.wait: blocks, as on the Playdate (capped at 10 s). */
static int helper_wait(lua_State *lua)
{
    lua_Integer ms = luaL_optinteger(lua, 1, 0);
    if (ms > 10000)
        ms = 10000;
    if (ms > 0 && !getenv("Q2_FRAMES")) {
        struct timespec delay = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
        nanosleep(&delay, NULL);
    }
    return 0;
}

/* A userdata holding a table (its user value), with the given
 * metatable: src/compat.lua's geometry objects. */
static int helper_box(lua_State *lua)
{
    luaL_checktype(lua, 1, LUA_TTABLE);
    luaL_checktype(lua, 2, LUA_TTABLE);
    lua_newuserdatauv(lua, 0, 1);
    lua_pushvalue(lua, 2);
    lua_setiuservalue(lua, -2, 1);
    lua_pushvalue(lua, 1);
    lua_setmetatable(lua, -2);
    return 1;
}

/* Test switches for the compatibility report (Q2_DEBUG_...). */
static int helper_env(lua_State *lua)
{
    const char *name = luaL_checkstring(lua, 1);
    if (strncmp(name, "Q2_DEBUG_", 9) != 0)
        return 0;
    const char *value = getenv(name);
    if (!value)
        return 0;
    lua_pushstring(lua, value);
    return 1;
}

/* Black pixels on the screen now (for Q2_DEBUG_SPRITES). */
static int helper_screen_black(lua_State *lua)
{
    lua_Integer black = 0;
    for (int y = 0; y < SOURCE_HEIGHT; y++)
        for (int x = 0; x < SOURCE_WIDTH; x++)
            black += logical[y][x] == 0;
    lua_pushinteger(lua, black);
    return 1;
}

/* Where drawing goes now, and the context stack depth (for debugging). */
static int helper_target(lua_State *lua)
{
    lua_pushboolean(lua, gfx.target.screen);
    lua_pushinteger(lua, gfx.stack_top);
    lua_pushinteger(lua, gfx.offset_x);
    lua_pushinteger(lua, gfx.offset_y);
    return 4;
}

static int helper_exit(lua_State *lua)
{
    (void)lua;
    exit_requested = 1;
    return 0;
}

void card_lua_init(lua_State *lua)
{
    /* Headless runs never launch through the library: set up the screen. */
    if (!gfx.target.bits) {
        memset(logical, 1, sizeof logical);
        gfx_reset();
    }
    static const luaL_Reg graphics[] = {
        {"clear", clear_frame}, {"setColor", set_color}, {"fillRect", fill_rect},
        {"setPattern", set_pattern}, {"getPattern", get_pattern},
        {"setDitherPattern", set_dither_pattern},
        {"drawLine", draw_line}, {"drawRect", draw_rect},
        {"drawCircleAtPoint", draw_circle_at_point},
        {"fillCircleAtPoint", fill_circle_at_point},
        {"drawEllipseInRect", draw_ellipse_in_rect},
        {"fillEllipseInRect", fill_ellipse_in_rect},
        {"drawCircleInRect", draw_ellipse_in_rect},
        {"fillCircleInRect", fill_ellipse_in_rect},
        {"setLineWidth", set_line_width}, {"getLineWidth", get_line_width},
        {"setLineCapStyle", set_line_cap_style},
        {"getLineCapStyle", get_line_cap_style},
        {"fillRoundRect", fill_round_rect},
        {"drawRoundRect", draw_round_rect},
        {"setStrokeLocation", set_stroke_location},
        {"getStrokeLocation", get_stroke_location},
        {"setBackgroundColor", set_background_color},
        {"getBackgroundColor", get_background_color},
        {"setClipRect", set_clip_rect}, {"clearClipRect", clear_clip_rect},
        {"getClipRect", get_clip_rect},
        {"setScreenClipRect", set_screen_clip_rect}, {"getScreenClipRect", get_screen_clip_rect},
        {"setImageDrawMode", set_image_draw_mode},
        {"getImageDrawMode", get_image_draw_mode},
        {"setDrawOffset", set_draw_offset}, {"getDrawOffset", get_draw_offset},
        {"pushContext", lua_push_context}, {"popContext", pop_context},
        {"lockFocus", lua_lock_focus}, {"unlockFocus", lua_unlock_focus},
        {"setStencilImage", set_stencil_image}, {"clearStencil", clear_stencil},
        {"drawText", draw_text_stub}, {"drawTextInRect", draw_text_stub},
        {"getTextSize", get_text_size},
        {"getFont", get_font}, {"setFont", set_font},
        {"setFontTracking", gfx_set_font_tracking}, {"getFontTracking", gfx_get_font_tracking},
        {"drawFPS", draw_fps},
        {NULL, NULL}
    };
    static const luaL_Reg display[] = {
        {"setScale", display_set_scale}, {"getScale", display_get_scale},
        {"getWidth", display_get_width}, {"getHeight", display_get_height},
        {"getSize", display_get_size}, {"getRect", display_get_rect},
        {"setOffset", display_set_offset}, {"getOffset", display_get_offset},
        {"setRefreshRate", display_set_refresh_rate},
        {"getRefreshRate", display_get_refresh_rate},
        {"setInverted", display_set_inverted},
        {"getInverted", display_get_inverted},
        {"flush", display_flush},
        {"setMosaic", display_set_mosaic},
        {"getMosaic", display_get_mosaic},
        {"setFlipped", display_set_flipped},
        {NULL, NULL}
    };
    static const char *names[] = {
        "kButtonLeft", "kButtonRight", "kButtonUp", "kButtonDown", "kButtonB", "kButtonA"
    };
    for (unsigned i = 0; i < sizeof names / sizeof *names; i++) {
        lua_pushinteger(lua, 1u << i);
        lua_setfield(lua, -2, names[i]);
    }
    lua_pushcfunction(lua, button_pressed);
    lua_setfield(lua, -2, "buttonIsPressed");
    lua_pushcfunction(lua, button_just_pressed);
    lua_setfield(lua, -2, "buttonJustPressed");
    lua_pushcfunction(lua, button_just_released);
    lua_setfield(lua, -2, "buttonJustReleased");
    lua_pushcfunction(lua, get_crank_change);
    lua_setfield(lua, -2, "getCrankChange");
    luaL_newlib(lua, graphics);
    lua_pushinteger(lua, COLOR_WHITE);
    lua_setfield(lua, -2, "kColorWhite");
    lua_pushinteger(lua, COLOR_BLACK);
    lua_setfield(lua, -2, "kColorBlack");
    lua_pushinteger(lua, 2);
    lua_setfield(lua, -2, "kColorClear");
    lua_pushinteger(lua, 3);
    lua_setfield(lua, -2, "kColorXOR");
    lua_pushinteger(lua, 0);
    lua_setfield(lua, -2, "kDrawModeCopy");
    lua_pushinteger(lua, 1);
    lua_setfield(lua, -2, "kDrawModeWhiteTransparent");
    lua_pushinteger(lua, 2);
    lua_setfield(lua, -2, "kDrawModeBlackTransparent");
    lua_pushinteger(lua, 3);
    lua_setfield(lua, -2, "kDrawModeFillWhite");
    lua_pushinteger(lua, 4);
    lua_setfield(lua, -2, "kDrawModeFillBlack");
    lua_pushinteger(lua, 5);
    lua_setfield(lua, -2, "kDrawModeXOR");
    lua_pushinteger(lua, 6);
    lua_setfield(lua, -2, "kDrawModeNXOR");
    lua_pushinteger(lua, 7);
    lua_setfield(lua, -2, "kDrawModeInverted");
    lua_pushinteger(lua, 0);
    lua_setfield(lua, -2, "kStrokeInside");
    lua_pushinteger(lua, 1);
    lua_setfield(lua, -2, "kStrokeCentered");
    lua_pushinteger(lua, 2);
    lua_setfield(lua, -2, "kStrokeOutside");
    lua_pushinteger(lua, 0);
    lua_setfield(lua, -2, "kLineCapStyleButt");
    lua_pushinteger(lua, 1);
    lua_setfield(lua, -2, "kLineCapStyleSquare");
    lua_pushinteger(lua, 2);
    lua_setfield(lua, -2, "kLineCapStyleRound");
    lua_setfield(lua, -2, "graphics");
    luaL_newlib(lua, display);
    lua_setfield(lua, -2, "display");
    image_install(lua);
    video_install(lua);
    runtime_install(lua);

    /* src/compat.lua: input callbacks and handlers, the crank, system
     * functions, table helpers. */
    static const luaL_Reg helpers[] = {
        {"pressed", helper_pressed}, {"released", helper_released},
        {"takeCrank", get_crank_change}, {"clock", helper_clock},
        {"unixTime", helper_unix_time}, {"zoneOffset", helper_zone_offset}, {"wait", helper_wait},
        {"exitToLauncher", helper_exit}, {"box", helper_box}, {"env", helper_env}, {"screenBlack", helper_screen_black}, {"target", helper_target},
        {NULL, NULL}
    };
    if (luaL_loadbuffer(lua, compat_lua, sizeof compat_lua - 1, "=q2-compat") == LUA_OK) {
        lua_pushvalue(lua, -2);
        luaL_newlib(lua, helpers);
        if (lua_pcall(lua, 2, 0, 0) != LUA_OK) {
            fprintf(stderr, "Q2 Lua compat: %s\n", lua_tostring(lua, -1));
            lua_pop(lua, 1);
        }
    } else {
        fprintf(stderr, "Q2 Lua compat: %s\n", lua_tostring(lua, -1));
        lua_pop(lua, 1);
    }
}

/* Headless runs (runner.c): one frame of a Lua game with these buttons
 * down and the crank turned this far, as the card runs it. 0, or -1 with
 * the error in `error`. */
int card_lua_step(lua_State *lua, unsigned buttons, double crank, char *error, size_t size)
{
    set_buttons(&physical, buttons);
    crank_change += crank;
    crank_frame += crank;
    native_game_lua_frame(HELD(), (float)crank);
    lua_pushcfunction(lua, traceback_handler);
    lua_pushcfunction(lua, update_game);
    int result = 0;
    if (lua_pcall(lua, 0, 0, -2) != LUA_OK) {
        const char *message = lua_tostring(lua, -1);
        snprintf(error, size, "%s", message ? message : "Lua update failed");
        result = -1;
        lua_pop(lua, 1);
    }
    lua_pop(lua, 1);
    runtime_tick();
    pressed = released = 0;
    return result;
}

static int open_input(void)
{
    struct sockaddr_un address = {.sun_family = AF_UNIX, .sun_path = INPUT_PATH};
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    unlink(INPUT_PATH);
    if (bind(fd, (struct sockaddr *)&address, sizeof address) == 0)
        return fd;
    close(fd);
    return -1;
}

static int64_t now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static unsigned key_mask(int key)
{
    switch (key) {
    case BACK_KEY: return UP;
    case PLAY_KEY: return DOWN;
    case 172: case 222: return LEFT;
    case 173: case 223: return RIGHT;
    case CENTRE_KEY: return A;
    }
    return 0;
}

static void move_selection(Picker *picker, int direction)
{
    if (direction > 0 && picker->selected + 1 < picker->count)
        picker->selected++;
    if (direction < 0 && picker->selected > 0)
        picker->selected--;
}

/* Append a line to last-error.txt on the card (and stderr), so a game or
 * start-up failure can be read back without a console. */
static void card_log(const char *stage, const char *message)
{
    fprintf(stderr, "q2-playdate %s: %s\n", stage, message);
    FILE *log = fopen(DATA_ROOT "/last-error.txt", "a");
    if (log) {
        fprintf(log, "%s: %s\n", stage, message);
        fclose(log);
    }
}

static void card_fail(const char *stage)
{
    char message[256];
    snprintf(message, sizeof message, "%s (uid %d)", strerror(errno), (int)getuid());
    card_log(stage, message);
}

static void report_run(unsigned frames, int64_t work, int64_t peak)
{
    FILE *log = fopen(DATA_ROOT "/last-run.txt", "w");
    if (!log)
        return;
    struct rusage usage = {0};
    getrusage(RUSAGE_SELF, &usage);
    fprintf(log, "Frames: %u\nMean update and render: %.2f ms\n"
            "Peak update and render: %lld ms\nPeak RSS: %ld KiB\n",
            frames, frames ? (double)work / frames : 0, (long long)peak, usage.ru_maxrss);
    fclose(log);
}

typedef struct {
    int fd;
    uint32_t *mapping;
    size_t stride;
    struct fb_var_screeninfo var;
    unsigned visible;
    unsigned page_rows;
    int portrait;
    int can_pan;
} Display;

#include "display_scale.h"
static int filter_mode = FILTER_AREA, maximum_size = 1;
static int game_width = 375, game_height = 225;
static int source_step = 1;
static ScaleSample scale_cols[375], scale_rows[225];
static int scale_ready;
static const char *const filter_names[] = {"Area","Auto","Integer","Sharp bilinear","Nearest"};
static void load_display_settings(void)
{
    FILE *f = fopen(DATA_ROOT "/display.cfg", "r");
    int mode, size;
    if (f) {
        if (fscanf(f,"%d %d",&mode,&size)==2 && mode>=0 && mode<FILTER_COUNT && (size==0 || size==1))
            filter_mode=mode, maximum_size=size;
        fclose(f);
    }
}
static void save_display_settings(void)
{
    FILE *f=fopen(DATA_ROOT "/display.cfg.tmp","w");
    if(!f) return;
    int ok=fprintf(f,"%d %d\n",filter_mode,maximum_size)>0;
    if(fclose(f)) ok=0;
    if(ok) rename(DATA_ROOT "/display.cfg.tmp",DATA_ROOT "/display.cfg");
}
static void configure_scale(void)
{
    int logical_scale = native_game_running() ? 1 : display_scale;
    /* Only use exact logical grids that divide both source dimensions. */
    if (SOURCE_WIDTH % logical_scale || SOURCE_HEIGHT % logical_scale) logical_scale=1;
    int width=scale_width(maximum_size?375:320,logical_scale,filter_mode);
    int step=(filter_mode==FILTER_AUTO || filter_mode==FILTER_INTEGER) &&
             width>=SOURCE_WIDTH/logical_scale && width%(SOURCE_WIDTH/logical_scale)==0 ? logical_scale:1;
    if(scale_ready && game_width==width && source_step==step) return;
    game_width=width; game_height=width*3/5; source_step=step;
    int sw=SOURCE_WIDTH/step, sh=SOURCE_HEIGHT/step;
    for(int i=0;i<game_width;i++) scale_cols[i]=scale_axis(i,sw,game_width,filter_mode);
    for(int i=0;i<game_height;i++) scale_rows[i]=scale_axis(i,sh,game_height,filter_mode);
    scale_ready=1;
}

/* In a game: the touch controls round the picture (src/library.c), and
 * where the picture sits (lower with a controller, centred). */
static uint32_t controls_view[VIEW_W * VIEW_H];
static int game_top = CTRL_TOP_TOUCH;
static int pad_in_use, menu_down;

static void update_controls(void)
{
    static ControlsView drawn;
    static int ready;
    ControlsView now = {.touch = !pad_in_use, .game_top = pad_in_use ? (VIEW_H-game_height)/2 : 0, .game_width=game_width, .game_height=game_height,
                        .held = HELD(), .crank = floor(crank_shown / 3) * 3, .menu_down = menu_down};
    if (!now.touch)
        now.held = 0, now.crank = 0;
    game_top = now.game_top;
    if (ready && memcmp(&now, &drawn, sizeof now) == 0)
        return;
    library_draw_controls(controls_view, &now);
    drawn = now;
    ready = 1;
}

static uint32_t screen_color(uint8_t picture[SOURCE_HEIGHT][SOURCE_WIDTH],
                             int x, int y, int game)
{
    int vx = x;
    int top = game ? game_top : (VIEW_H-game_height)/2;
    x -= (VIEW_W-game_width)/2;
    if (x >= 0 && x < game_width && y >= top && y < top + game_height) {
        ScaleSample col=scale_cols[x], row=scale_rows[y-top];
        int sx=col.pixel*source_step, sy=row.pixel*source_step;
        int nx=sx+source_step<SOURCE_WIDTH?sx+source_step:sx;
        int ny=sy+source_step<SOURCE_HEIGHT?sy+source_step:sy;
        /* Strict integer reduction averages a 2x2 source footprint. */
        unsigned ink=scale_ink(picture[sy][sx],picture[sy][nx],picture[ny][sx],picture[ny][nx],col,row);
        unsigned grey=255-ink;
        return grey*0x010101u;
    }
    if (game)
        return controls_view[y * VIEW_W + vx];
    return 0;
}

typedef struct {
    uint8_t (*picture)[SOURCE_WIDTH];
    int game;
} FrameSource;

static uint32_t frame_color(void *context, int x, int y)
{
    FrameSource *source = context;
    return screen_color(source->picture, x, y, source->game);
}

/* Draw the 375 x 320 view, one colour per pixel, into the back page and
 * show it. */
static void display_paint(Display *display, uint32_t (*color)(void *, int, int), void *context)
{
    size_t stride = display->stride;
    unsigned page = display->can_pan ? display->page_rows - display->visible : display->visible;
    uint32_t *pixels = display->mapping + page * stride;
    /* Portrait panel mapping: logical (x,y) -> (row=x,col=319-y). */
    unsigned columns = display->var.xres;
    for (unsigned row = 0; row < display->page_rows; row++) {
        uint32_t *line = pixels + row * stride;
        for (unsigned col = 0; col < columns; col++)
            line[col] = 0xff000000u | color(context,
                display->portrait ? row : col, display->portrait ? SCREEN_HEIGHT - 1 - col : row);
    }
    if (!display->can_pan)
        return;

    struct fb_var_screeninfo next = display->var;
    next.yoffset = page;
    if (ioctl(display->fd, FBIOPAN_DISPLAY, &next) == 0) {
        display->visible = page;
    } else {
        display->can_pan = 0;
        uint32_t *visible = display->mapping + display->visible * stride;
        for (unsigned row = 0; row < display->page_rows; row++)
            memcpy(visible + row * stride, pixels + row * stride, columns * sizeof *pixels);
    }
}

static void display_frame(Display *display, uint8_t picture[SOURCE_HEIGHT][SOURCE_WIDTH], int game)
{
    configure_scale();
    if (game)
        update_controls();
    FrameSource source = {picture, game};
    display_paint(display, frame_color, &source);
}

/* The launch animation: .emuhub/q2-playdate/launch.q2la if the player
 * made their own (tools/launch_anim.py), else the one beside the program.
 * .emuhub/q2-playdate/launch-off turns it off. Loaded once. */
static const char *launch_file;   /* card_launch_preview's */

static LaunchAnim *launch_animation(void)
{
    static int tried;
    static LaunchAnim *anim;
    if (tried)
        return anim;
    tried = 1;
    if (launch_file)
        return anim = launch_anim_load(launch_file);
    if (access(DATA_ROOT "/launch-off", F_OK) == 0)
        return NULL;
    anim = launch_anim_load(DATA_ROOT "/launch.q2la");
    if (anim)
        return anim;
    char path[512];
    ssize_t length = readlink("/proc/self/exe", path, sizeof path - 16);
    if (length > 0) {
        path[length] = '\0';
        char *slash = strrchr(path, '/');
        if (slash) {
            strcpy(slash + 1, "launch.q2la");
            anim = launch_anim_load(path);
        }
    }
    return anim;
}

static void bundle_details(const char *bundle, char *name, size_t name_size,
                           char *images, size_t images_size)
{
    library_bundle_details(bundle, name, name_size, NULL, 0, images, images_size);
}
#define text_map library_text_map
#define fit_map library_fit_map

/* What the console's display shows for a game: its launcher card, or its
 * name. Width x height ink levels, malloc'd; NULL without a display. */
static uint8_t *launch_card(const LaunchAnim *anim, const char *bundle, const char *name,
                            const char *images)
{
    int width, height;
    if (!launch_anim_screen(anim, &width, &height))
        return NULL;
    uint8_t *card = calloc((size_t)width * height, 1);
    if (!card)
        return NULL;
    Image *image = NULL;
    char path[700];
    const char *folders[] = {images, "launcher", "images/launcher"};
    for (int i = 0; i < 3 && !image; i++) {
        if (!folders[i][0])
            continue;
        snprintf(path, sizeof path, "%s/%s/card.pdi", bundle, folders[i]);
        if (image_load_file(path, &image) != 0)
            image = NULL;
    }
    if (image && image->width > 0 && image->height > 0 && image->width <= 1024 && image->height <= 1024) {
        int w = image->width, h = image->height;
        uint8_t *ink = calloc((size_t)w * h, 1);
        if (ink) {
            for (int y = 0; y < image->bh; y++)
                for (int x = 0; x < image->bw; x++) {
                    int lx = x + image->xoff, ly = y + image->yoff;
                    if (lx >= w || ly >= h)
                        continue;
                    int bit = 7 - x % 8;
                    int opaque = !image->mask || (image->mask[y * image->rowbytes + x / 8] >> bit & 1);
                    int white = image->bitmap[y * image->rowbytes + x / 8] >> bit & 1;
                    if (image->inverted)
                        white = !white;
                    ink[ly * w + lx] = opaque && !white;
                }
            fit_map(ink, w, h, card, width, height, 1);
            free(ink);
        }
        image_free(image);
        return card;
    }
    if (image)
        image_free(image);
    /* No card: the game's name, on two lines when it is long. */
    char text[160];
    snprintf(text, sizeof text, "%s", name);
    size_t length = strlen(text);
    if (length > 14) {
        char *space = NULL;
        for (char *p = text; *p; p++)
            if (*p == ' ' && (!space || labs((long)(p - text) - (long)length / 2) <
                                        labs((long)(space - text) - (long)length / 2)))
                space = p;
        if (space)
            *space = '\n';
    }
    int w, h;
    uint8_t *ink = text_map(text, &w, &h);
    if (ink) {
        int pad = 6;
        uint8_t *framed = calloc((size_t)(w + 2 * pad) * (h + 2 * pad), 1);
        if (framed) {
            for (int y = 0; y < h; y++)
                memcpy(framed + (y + pad) * (w + 2 * pad) + pad, ink + y * w, (size_t)w);
            fit_map(framed, w + 2 * pad, h + 2 * pad, card, width, height, 2);
            free(framed);
        }
        free(ink);
    }
    return card;
}

/* The game's name below the console, in the theme's title colour. */
static void draw_launch_name(uint32_t *view, const char *name, uint32_t colour)
{
    char text[160];
    snprintf(text, sizeof text, "%s", name);
    for (char *p = text; *p; p++)
        if (*p == '\n')
            *p = ' ';
    int w, h;
    uint8_t *ink = text_map(text, &w, &h);
    size_t length = strlen(text);
    while (ink && w > LAUNCH_VIEW_W - 24 && length > 4) {
        free(ink);
        /* Shorten on a character boundary and end with "...". */
        length--;
        while (length > 1 && ((unsigned char)text[length] & 0xc0) == 0x80)
            length--;
        strcpy(text + length, "...");
        ink = text_map(text, &w, &h);
    }
    if (!ink)
        return;
    int left = (LAUNCH_VIEW_W - w) / 2, top = LAUNCH_NAME_Y + (LAUNCH_VIEW_H - LAUNCH_NAME_Y - h) / 2;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            if (ink[y * w + x] && left + x >= 0 && left + x < LAUNCH_VIEW_W && top + y >= 0 && top + y < LAUNCH_VIEW_H)
                view[(top + y) * LAUNCH_VIEW_W + left + x] = colour;
    free(ink);
}

typedef struct {
    const uint32_t *from, *to;
    unsigned t;
} Blend;

static uint32_t blend_color(void *context, int x, int y)
{
    Blend *blend = context;
    size_t i = (size_t)y * LAUNCH_VIEW_W + x;
    return blend->t >= 256 ? blend->to[i] : launch_mix(blend->from[i], blend->to[i], blend->t);
}

/* Waits until `until` for a key or a tap: 1 pressed, 0 time's up, -1 the
 * input socket failed. */
static int launch_wait(int fd, int64_t until)
{
    if (fd < 0)
        return 0;
    for (;;) {
        int64_t remaining = until - now_ms();
        if (remaining <= 0)
            return 0;
        struct pollfd input = {.fd = fd, .events = POLLIN};
        int ready = poll(&input, 1, (int)remaining);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0 || (ready > 0 && !(input.revents & POLLIN)))
            return -1;
        if (!ready)
            return 0;
        char message[64], type;
        int value, axis;
        ssize_t length = recv(fd, message, sizeof message - 1, 0);
        if (length <= 0)
            continue;
        message[length] = '\0';
        if ((sscanf(message, "k %c %d", &type, &value) == 2 && type == 'u') ||
            (sscanf(message, "t %c %d %d", &type, &value, &axis) == 3 && type == 'u'))
            return 1;
    }
}

/* Where the launch animation goes: the screen, or numbered PPM files
 * (card_launch_preview), each named with how long it stays up. */
typedef struct {
    Display *display;
    const char *outdir;
    int count;
} LaunchShow;

static void launch_present(LaunchShow *show, Blend *blend, int ms)
{
    if (show->display) {
        display_paint(show->display, blend_color, blend);
        return;
    }
    char path[600];
    snprintf(path, sizeof path, "%s/%03d-%d.ppm", show->outdir, show->count++, ms);
    FILE *out = fopen(path, "wb");
    if (!out)
        return;
    fprintf(out, "P6\n%d %d\n255\n", LAUNCH_VIEW_W, LAUNCH_VIEW_H);
    for (int y = 0; y < LAUNCH_VIEW_H; y++)
        for (int x = 0; x < LAUNCH_VIEW_W; x++) {
            uint32_t c = blend_color(blend, x, y);
            fputc((int)(c >> 16 & 255), out);
            fputc((int)(c >> 8 & 255), out);
            fputc((int)(c & 255), out);
        }
    fclose(out);
}

/* Before a game opens, as N64 inserts its cartridge: the library fades
 * into the console on the theme's background, the console plays its
 * animation, and its display then shows the game's card, with the game's
 * name below. Any key or tap skips to the end. 0: open the game, -1: the
 * input socket failed. */
static int play_launch(int fd, LaunchShow *show, const uint32_t *library, const char *bundle)
{
    LaunchAnim *anim = launch_animation();
    int count = launch_anim_frames(anim);
    if (!count)
        return 0;
    static uint32_t stage[LAUNCH_VIEW_W * LAUNCH_VIEW_H], shown[LAUNCH_VIEW_W * LAUNCH_VIEW_H],
                    before[LAUNCH_VIEW_W * LAUNCH_VIEW_H];
    LaunchTheme theme;
    launch_theme_read(&theme, getenv("Q2_POPUP"));
    launch_backdrop(&theme, stage);
    char name[256], images[256];
    bundle_details(bundle, name, sizeof name, images, sizeof images);
    draw_launch_name(stage, name, theme.title);
    uint8_t *card = launch_card(anim, bundle, name, images);
    memcpy(before, library, sizeof before);

    int result = 0, pressed = 0;
    Blend blend = {before, shown, 0};
    if (launch_anim_compose(anim, 0, stage, card, shown) != 0)
        goto done;
    /* The library fades into the console. */
    for (int step = 1; step <= 6 && !pressed; step++) {
        int64_t start = now_ms();
        blend.t = (unsigned)(step * 256 / 6);
        launch_present(show, &blend, 35);
        pressed = launch_wait(fd, start + 35);
        if (pressed < 0) {
            result = -1;
            goto done;
        }
    }
    blend.t = 256;
    for (int i = 0; i < count && !pressed; i++) {
        int64_t start = now_ms();
        if (launch_anim_compose(anim, i, stage, card, shown) != 0)
            goto done;
        launch_present(show, &blend, i == count - 1 ? 400 : launch_anim_delay(anim, i));
        pressed = launch_wait(fd, start + launch_anim_delay(anim, i));
        if (pressed < 0) {
            result = -1;
            goto done;
        }
    }
    if (pressed && launch_anim_compose(anim, count - 1, stage, card, shown) == 0)
        launch_present(show, &blend, 250);
    /* A moment on the last frame, then the game loads. */
    if (launch_wait(fd, now_ms() + (pressed ? 250 : 400)) < 0)
        result = -1;
done:
    free(card);
    return result;
}

/* Headless: the launch animation for a bundle, as PPM files in outdir
 * (q2-playdate --launch-preview game.pdx outdir [anim.q2la]). */
int card_launch_preview(const char *bundle, const char *outdir, const char *anim)
{
    launch_file = anim;
    if (!launch_animation())
        return 1;
    static uint32_t library[VIEW_W * VIEW_H];
    static Picker picker;
    picker.count = 1;
    snprintf(picker.games[0], sizeof picker.games[0], "%s", bundle);
    LibraryState state = {0};
    library_draw(library, &picker, &state);
    LaunchShow show = {.outdir = outdir};
    return play_launch(-1, &show, library, bundle) != 0 || show.count == 0;
}

static void write_view(const char *path, const uint32_t *view)
{
    FILE *out = fopen(path, "wb");
    if (!out)
        return;
    fprintf(out, "P6\n%d %d\n255\n", VIEW_W, VIEW_H);
    for (int i = 0; i < VIEW_W * VIEW_H; i++) {
        fputc((int)(view[i] >> 16 & 255), out);
        fputc((int)(view[i] >> 8 & 255), out);
        fputc((int)(view[i] & 255), out);
    }
    fclose(out);
}

/* Headless: the library, pause menu and error screen as PPM files in
 * outdir (q2-playdate --library-preview outdir selected game.pdx...). */
int card_library_preview(const char *outdir, int selected, int count, char **bundles)
{
    static uint32_t view[VIEW_W * VIEW_H];
    static Picker picker;
    char path[600];
    for (int i = 0; i < count && i < 64; i++)
        snprintf(picker.games[picker.count++], sizeof picker.games[0], "%s", bundles[i]);
    if (!picker.count)
        return 1;
    picker.selected = selected >= 0 && (size_t)selected < picker.count ? (size_t)selected : 0;
    LibraryState state = {.pos = (double)picker.selected};
    library_draw(view, &picker, &state);
    snprintf(path, sizeof path, "%s/library.ppm", outdir);
    write_view(path, view);
    /* mid-scroll, halfway to the next game */
    if (picker.selected + 1 < picker.count) {
        state.pos = picker.selected + 0.5;
        library_draw(view, &picker, &state);
        snprintf(path, sizeof path, "%s/library-scroll.ppm", outdir);
        write_view(path, view);
    }
    char items[3][32] = {"Restart Level", "Sound: On"};
    LibraryState menu = {.menu_row = 1};
    library_draw_menu(view, &menu, "Crankin's Time Travel Adventure", items, 2);
    snprintf(path, sizeof path, "%s/menu.ppm", outdir);
    write_view(path, view);
    library_draw_error(view, "main.lua:251: bad argument #1 to 'open' (string expected, got "
                       "q2.playdate.file)\nstack traceback:\n\t[C]: in function 'open'\n"
                       "\tjson.lua:251: in function 'decodeFile'\n\tmain.lua:40: in main chunk",
                       Q2_BUILD_ID);
    snprintf(path, sizeof path, "%s/error.ppm", outdir);
    write_view(path, view);
    static const char *const titles[] = {"Bloom", "Crankin's Time Travel Adventure", "Daily Driver",
                                         "Pick Pack Pup", "Saturday Edition", "Whitewater Wipeout",
                                         "Lost Your Marbles", ""};
    static const int kinds[] = {0, 0, 0, 0, 0, 0, 0, 1};
    StoreView store = {titles, kinds, 8, 1, 1, 0, "Added to your library", 0};
    library_draw_store(view, &store);
    snprintf(path, sizeof path, "%s/store.ppm", outdir);
    write_view(path, view);
    store.busy = 2;
    store.tick = 20;
    store.message = "";
    library_draw_store(view, &store);
    snprintf(path, sizeof path, "%s/store-download.ppm", outdir);
    write_view(path, view);
    ControlsView controls = {.touch = 1, .game_top = CTRL_TOP_TOUCH, .held = CTRL_RIGHT | CTRL_A, .crank = 60};
    library_draw_controls(view, &controls);
    snprintf(path, sizeof path, "%s/controls-touch.ppm", outdir);
    write_view(path, view);
    ControlsView pad = {.touch = 0, .game_top = CTRL_TOP_PAD};
    library_draw_controls(view, &pad);
    snprintf(path, sizeof path, "%s/controls-pad.ppm", outdir);
    write_view(path, view);
    return 0;
}

static uint32_t view_color(void *context, int x, int y)
{
    return ((const uint32_t *)context)[y * VIEW_W + x];
}

static void present_browser(void *context, const uint32_t *view)
{
    display_paint(context, view_color, (void *)view);
}

static int traceback_handler(lua_State *lua)
{
    const char *message = lua_tostring(lua, 1);
    luaL_traceback(lua, lua, message, 1);
    return 1;
}

/* Calls playdate.<name>() if the game defined it; errors are logged, not
 * fatal (the game is pausing or closing). */
static void playdate_callback(lua_State *lua, const char *name)
{
    if (!lua)
        return;
    lua_getglobal(lua, "playdate");
    if (lua_istable(lua, -1)) {
        lua_getfield(lua, -1, name);
        if (lua_isfunction(lua, -1)) {
            if (lua_pcall(lua, 0, 0, 0) != LUA_OK) {
                fprintf(stderr, "q2-playdate %s: %s\n", name, lua_tostring(lua, -1));
                lua_pop(lua, 1);
            }
        } else {
            lua_pop(lua, 1);
        }
    }
    lua_pop(lua, 1);
}

/* A Lua game's System-menu items (src/compat.lua keeps them): their
 * labels, at most three, and choosing one. */
static int lua_menu_labels(lua_State *lua, char labels[3][32])
{
    int count = 0;
    lua_getglobal(lua, "playdate");
    lua_getfield(lua, -1, "_q2menuLabels");
    if (lua_isfunction(lua, -1) && lua_pcall(lua, 0, 1, 0) == LUA_OK && lua_istable(lua, -1)) {
        for (int i = 1; i <= 3; i++) {
            lua_rawgeti(lua, -1, i);
            const char *label = lua_tostring(lua, -1);
            if (label)
                snprintf(labels[count++], 32, "%s", label);
            lua_pop(lua, 1);
        }
    }
    lua_pop(lua, 2);
    return count;
}

static void lua_menu_select(lua_State *lua, int index)
{
    lua_getglobal(lua, "playdate");
    lua_getfield(lua, -1, "_q2menuSelect");
    if (lua_isfunction(lua, -1)) {
        lua_pushinteger(lua, index + 1);
        if (lua_pcall(lua, 1, 0, 0) != LUA_OK) {
            fprintf(stderr, "q2-playdate menu item: %s\n", lua_tostring(lua, -1));
            lua_pop(lua, 1);
        }
    } else {
        lua_pop(lua, 1);
    }
    lua_pop(lua, 1);
}

static int update_game(lua_State *lua)
{
    lua_getglobal(lua, "playdate");
    if (!lua_istable(lua, -1))
        return luaL_error(lua, "game replaced the playdate table");
    /* Button and crank callbacks first (src/compat.lua), as the SDK
     * calls them before update. */
    lua_getfield(lua, -1, "_q2input");
    if (lua_isfunction(lua, -1)) {
        lua_pushinteger(lua, HELD());
        lua_pushinteger(lua, pressed);
        lua_pushinteger(lua, released);
        lua_pushnumber(lua, crank_frame);
        crank_frame = 0;
        lua_call(lua, 4, 0);
    } else {
        lua_pop(lua, 1);
    }
    lua_getfield(lua, -1, "_q2stopped");
    if (lua_isfunction(lua, -1)) {
        lua_call(lua, 0, 1);
        int stopped = lua_toboolean(lua, -1);
        lua_pop(lua, 1);
        if (stopped)
            return 0;
    } else {
        lua_pop(lua, 1);
    }
    /* The SDK clears the clip rect at the start of each update. */
    gfx.clip_w = gfx.clip_h = -1;
    lua_getfield(lua, -1, "update");
    if (!lua_isfunction(lua, -1))
        return luaL_error(lua, "game did not define playdate.update");
    lua_call(lua, 0, 0);
    /* Contexts a frame left pushed are dropped, so drawing goes back to
     * the screen (Core Fault pushes twice where it means to pop). */
    while (gfx.stack_top > 0)
        pop_context(lua);
    return 0;
}

/* ---- in-game touch controls and a controller ---- */

static int touch_target;
static double touch_angle;

static double sq(double v) { return v * v; }

static int control_at(int x, int y)
{
    if(y<game_top+game_height) return TOUCH_NONE;
    if (sq(x - CTRL_PAD_X) + sq(y - CTRL_PAD_Y) <= sq(CTRL_PAD_R + 10))
        return TOUCH_DPAD;
    if (sq(x - CTRL_A_X) + sq(y - CTRL_A_Y) <= sq(CTRL_BTN_R + 10))
        return TOUCH_A;
    if (sq(x - CTRL_B_X) + sq(y - CTRL_B_Y) <= sq(CTRL_BTN_R + 10))
        return TOUCH_B;
    if (sq(x - CTRL_CRANK_X) + sq(y - CTRL_CRANK_Y) <= sq(CTRL_CRANK_R + 10))
        return TOUCH_CRANK;
    if (x >= CTRL_MENU_X - 8 && x < CTRL_MENU_X + CTRL_MENU_W + 8 &&
        y >= CTRL_MENU_Y - 6 && y < CTRL_MENU_Y + CTRL_MENU_H + 8)
        return TOUCH_MENU;
    return TOUCH_NONE;
}

/* The D-pad under a finger: eight ways, with a small dead centre. */
static unsigned dpad_bits(int x, int y)
{
    double dx = x - CTRL_PAD_X, dy = y - CTRL_PAD_Y;
    if (dx * dx + dy * dy < 8 * 8)
        return 0;
    int sector = (int)lround(atan2(dy, dx) / (3.14159265358979 / 4));   /* 0 right, 2 down */
    static const unsigned ways[] = {RIGHT, RIGHT | DOWN, DOWN, DOWN | LEFT, LEFT, LEFT | UP, UP, UP | RIGHT};
    return ways[(sector + 8) % 8];
}

static double crank_angle_at(int x, int y)
{
    return atan2(x - CTRL_CRANK_X, -(y - CTRL_CRANK_Y)) * 180.0 / 3.14159265358979;
}

static double angle_step(double from, double to)
{
    double d = fmod(to - from, 360.0);
    if (d > 180) d -= 360;
    if (d < -180) d += 360;
    return d;
}

/* A touch in a game (view coordinates). 1: open the pause menu. */
static int game_touch(char type, int x, int y)
{
    if (pad_in_use) {
        /* Touching the screen brings the touch controls back. */
        if (type == 'd') {
            pad_in_use = 0;
            set_buttons(&pad_held, 0);
        }
        return 0;
    }
    if (type == 'd')
        touch_target = control_at(x, y);
    if (type == 'u') {
        int target = touch_target;
        touch_target = TOUCH_NONE;
        set_buttons(&touch, 0);
        menu_down = 0;
        return target == TOUCH_MENU && control_at(x, y) == TOUCH_MENU;
    }
    switch (touch_target) {
    case TOUCH_DPAD: set_buttons(&touch, dpad_bits(x, y)); break;
    case TOUCH_A: set_buttons(&touch, A); break;
    case TOUCH_B: set_buttons(&touch, B); break;
    case TOUCH_MENU: menu_down = control_at(x, y) == TOUCH_MENU; break;
    case TOUCH_CRANK: {
        double angle = crank_angle_at(x, y);
        if (type == 'm')
            add_crank(angle_step(touch_angle, angle));
        touch_angle = angle;
        break;
    }
    }
    return 0;
}

static Pad gamepad;

/* The controller's crank, each frame: the right stick turns it to where it
 * points (like holding the handle), the triggers wind it. */
static void pad_crank(void)
{
    if (!pad_in_use || !gamepad.connected)
        return;
    double rx = gamepad.rx, ry = gamepad.ry;
    if (rx * rx + ry * ry > 20000.0 * 20000.0)
        add_crank(angle_step(crank_shown, atan2(rx, -ry) * 180.0 / 3.14159265358979));
    if (gamepad.rt > 40 || gamepad.lt > 40)
        add_crank((gamepad.rt - gamepad.lt) * 12.0 / 1023.0);
}

/* A controller's buttons in a game. */
static unsigned pad_game_bits(const Pad *pad)
{
    unsigned d = pad_directions(pad), bits = 0;
    if (d & PAD_LEFT) bits |= LEFT;
    if (d & PAD_RIGHT) bits |= RIGHT;
    if (d & PAD_UP) bits |= UP;
    if (d & PAD_DOWN) bits |= DOWN;
    if (pad->buttons & (PAD_A | PAD_Y)) bits |= A;
    if (pad->buttons & (PAD_B | PAD_X)) bits |= B;
    return bits;
}

static void pause_game(lua_State *lua)
{
    runtime_silence();
    native_game_pause(1);
    physical = touch = pad_held = pressed = released = 0;
    crank_change = crank_frame = 0;
    touch_target = TOUCH_NONE;
    menu_down = 0;
    playdate_callback(lua, "gameWillPause");
}

/* The running game's System-menu items: a C game's, else a Lua game's. */
static int game_menu_items(lua_State *lua, char labels[3][32])
{
    int items = native_game_running() ? native_game_menu_count() : 0;
    if (items > 3)
        items = 3;
    for (int i = 0; i < items; i++)
        native_game_menu_label(i, labels[i], 32);
    if (lua && !native_game_running())
        items = lua_menu_labels(lua, labels);
    return items;
}

static int display_menu_items(lua_State *lua, char labels[5][32])
{
    snprintf(labels[0],32,"Filter: %s",filter_names[filter_mode]);
    snprintf(labels[1],32,"Size: %s",maximum_size?"Maximum":"Standard");
    return 2+game_menu_items(lua,labels+2);
}

static int run_library(int fd, Display *display)
{
    load_display_settings();
    static uint32_t view[VIEW_W * VIEW_H];
    LibraryState shelf = {0};
    char game_name[128] = "";
    int shown = 0, pick_row = -1;
    unsigned long drawn = 0;
    Picker picker = {0};
    picker_scan(&picker);
    char error[256] = "";
    lua_State *lua = NULL;
    int menu = 0, wheel = 0, touch_start = -1, result = 0, open_menu = 0;
    int pad_fd = pad_open();
    /* Controller presses outside a game become the Q2's keys. */
    char queued[8][16];
    int queue_head = 0, queue_count = 0;
    int64_t back_since = -1;
    unsigned frames = 0;
    int64_t work = 0, peak = 0;

    for (;;) {
        int64_t start = now_ms();
        if (back_since >= 0 && start - back_since >= 700)
            break;
        if ((lua || native_game_running()) && !menu)
            pad_crank();
        if (native_game_running() && !menu) {
            native_game_input(HELD(), (float)crank_change);
            crank_change = 0;
            int shown = native_game_update();
            if (shown < 0) {
                snprintf(error, sizeof error, "%s", native_game_error());
                fprintf(stderr, "q2-playdate native game error:\n%s\n", error);
                card_log("Update", error);
                report_run(frames, work, peak);
                native_game_close();
            } else {
                runtime_tick();
                native_game_frame(frame);
                display_frame(display, frame, 1);
                int64_t elapsed = now_ms() - start;
                work += elapsed;
                if (elapsed > peak)
                    peak = elapsed;
                frames++;
            }
            pressed = released = 0;
        }
        if (lua && !menu) {
            native_game_lua_frame(HELD(), (float)crank_change);
            lua_pushcfunction(lua, traceback_handler);
            lua_pushcfunction(lua, update_game);
            if (lua_pcall(lua, 0, 0, -2) != LUA_OK) {
                const char *message = lua_tostring(lua, -1);
                fprintf(stderr, "q2-playdate update error:\n%s\n",
                        message ? message : "Lua update failed");
                snprintf(error, sizeof error, "%s", message ? message : "Lua update failed");
                card_log("Update", error);
                report_run(frames, work, peak);
                runtime_silence();
                lua_close(lua);
                lua = NULL;
            } else {
                runtime_tick();
                gfx_upscale();
                display_frame(display, frame, 1);
                int64_t elapsed = now_ms() - start;
                work += elapsed;
                if (elapsed > peak)
                    peak = elapsed;
                frames++;
            }
            pressed = released = 0;
        }
        int playing = lua || native_game_running();
        if (!playing || menu) {
            char labels[5][32];
            int items = menu ? display_menu_items(lua, labels) : 0;
            int moving = !menu && !error[0] && library_animate(&shelf, &picker);
            /* Repaint only when something on screen changed: a full
             * frame is ~120k pixels through the portrait rotation. */
            unsigned long state = picker.selected * 131u + (unsigned)menu * 7u +
                                  (unsigned)shelf.menu_row * 17u + (unsigned)items * 3u +
                                  (unsigned)error[0] * 1009u + strlen(error) * 31u;
            if (!shown || moving || state != drawn) {
                if (error[0])
                    library_draw_error(view, error, Q2_BUILD_ID);
                else if (menu)
                    library_draw_menu(view, &shelf, game_name, labels, items);
                else
                    library_draw(view, &picker, &shelf);
                display_paint(display, view_color, view);
                drawn = state;
                shown = 1;
            }
        } else {
            shown = 0;
        }

        int launch = 0, library = 0, quit = 0, get_games = 0;
        /* Frame budget: the game's refresh rate (30 fps by default). */
        int budget = 33;
        if (native_game_running() && !menu) {
            float rate = native_game_refresh_rate();
            budget = rate >= 1 ? (int)(1000.0f / rate) : 20;
            if (budget < 20)
                budget = 20;
        }
        /* do-while, not while: the poll must run at least once per frame
         * even when the update overran the 33 ms budget. With a plain
         * while, a slow game (Frogger's title took ~57 ms/frame before
         * drawRotated was fixed-point) never entered the poll at all, so
         * no key or touch ever reached it. An overrun frame still polls
         * once with timeout 0 and drains one pending message. */
        do {
            if (open_menu) {
                open_menu = 0;
                if (playing && !menu) {
                    menu = 1;
                    shelf.menu_row = 0;
                    pause_game(lua);
                }
            }
            char message[64], type;
            int value, axis;
            if (queue_count) {
                snprintf(message, sizeof message, "%s", queued[queue_head]);
                queue_head = (queue_head + 1) % 8;
                queue_count--;
            } else {
            struct pollfd input[2] = {{.fd = fd, .events = POLLIN}, {.fd = pad_fd, .events = POLLIN}};
            int64_t remaining = start + budget - now_ms();
            int ready = poll(input, pad_fd >= 0 ? 2 : 1, remaining > 0 ? (int)remaining : 0);
            if (ready < 0 && errno == EINTR)
                continue;
            if (ready < 0 || (input[0].revents & (POLLERR | POLLHUP | POLLNVAL))) {
                result = 1;
                quit = 1;
                break;
            }
            if (!ready)
                break;
            if (pad_fd >= 0 && (input[1].revents & POLLIN)) {
                char line[96];
                ssize_t n = recv(pad_fd, line, sizeof line - 1, 0);
                Pad before = gamepad;
                if (n > 0 && (line[n] = '\0', pad_parse(&gamepad, line))) {
                    unsigned was = before.buttons | pad_directions(&before);
                    unsigned now = gamepad.buttons | pad_directions(&gamepad);
                    unsigned down = now & ~was;
                    if (!gamepad.connected) {
                        pad_in_use = 0;
                        set_buttons(&pad_held, 0);
                    } else if (down || gamepad.rt > 40 || gamepad.lt > 40 ||
                               (double)gamepad.rx * gamepad.rx + (double)gamepad.ry * gamepad.ry > 20000.0 * 20000.0) {
                        pad_in_use = 1;
                    }
                    if (playing && !menu) {
                        set_buttons(&pad_held, gamepad.connected ? pad_game_bits(&gamepad) : 0);
                        if (down & (PAD_MENU | PAD_VIEW | PAD_XBOX))
                            open_menu = 1;
                    } else {
                        int keys[4], k = 0;
                        if (error[0]) {
                            if (down & (PAD_A | PAD_B))
                                keys[k++] = CENTRE_KEY;
                        } else if (menu) {
                            if (down & (PAD_UP | PAD_LEFT)) keys[k++] = 172;
                            if (down & (PAD_DOWN | PAD_RIGHT)) keys[k++] = 173;
                            if (down & PAD_A) keys[k++] = CENTRE_KEY;
                            if (down & (PAD_B | PAD_MENU | PAD_VIEW)) keys[k++] = BACK_KEY;
                        } else {
                            if (down & (PAD_UP | PAD_LEFT)) keys[k++] = 172;
                            if (down & (PAD_DOWN | PAD_RIGHT)) keys[k++] = 173;
                            if (down & PAD_A) keys[k++] = CENTRE_KEY;
                            if (down & (PAD_Y | PAD_MENU)) keys[k++] = PLAY_KEY;
                        }
                        for (int i = 0; i < k && queue_count < 8; i++, queue_count++)
                            snprintf(queued[(queue_head + queue_count) % 8], sizeof queued[0], "k u %d", keys[i]);
                    }
                }
            }
            if (!(input[0].revents & POLLIN))
                continue;
            ssize_t length = recv(fd, message, sizeof message - 1, 0);
            if (length <= 0)
                continue;
            message[length] = '\0';
            }
            if (sscanf(message, "w %d", &value) == 1 && value >= -2000 && value <= 2000) {
                if (playing && !menu) {
                    add_crank(-value * 1.8);
                } else if (menu) {
                    char unused[5][32];
                    int rows = library_menu_rows(display_menu_items(lua, unused));
                    wheel -= value;
                    while (wheel >= 26 || wheel <= -26) {
                        int direction = wheel > 0 ? 1 : -1;
                        shelf.menu_row += direction;
                        if (shelf.menu_row < 0)
                            shelf.menu_row = 0;
                        if (shelf.menu_row >= rows)
                            shelf.menu_row = rows - 1;
                        wheel -= direction * 26;
                    }
                } else if (!playing && !error[0]) {
                    wheel -= value;
                    while (wheel >= 26 || wheel <= -26) {
                        int direction = wheel > 0 ? 1 : -1;
                        move_selection(&picker, direction);
                        wheel -= direction * 26;
                    }
                }
                continue;
            }

            if (sscanf(message, "k %c %d", &type, &value) == 2 &&
                (type == 'd' || type == 'u')) {
                if (value == BACK_KEY) {
                    if (type == 'd' && back_since < 0)
                        back_since = now_ms();
                    if (type == 'u') {
                        if (back_since >= 0 && now_ms() - back_since >= 700)
                            quit = 1;
                        back_since = -1;
                    }
                }
                if (playing && !menu) {
                    unsigned bit = key_mask(value);
                    set_buttons(&physical, type == 'd' ? physical | bit : physical & ~bit);
                } else if (type == 'u' && error[0]) {
                    if (value == BACK_KEY || value == CENTRE_KEY)
                        error[0] = '\0';
                } else if (type == 'u' && menu) {
                    unsigned bit = key_mask(value);
                    if (value == BACK_KEY)
                        pick_row = 0;
                    if (value == CENTRE_KEY)
                        pick_row = shelf.menu_row;
                    if (bit == LEFT || bit == RIGHT) {
                        char unused[5][32];
                        int rows = library_menu_rows(display_menu_items(lua, unused));
                        shelf.menu_row += bit == LEFT ? -1 : 1;
                        if (shelf.menu_row < 0)
                            shelf.menu_row = 0;
                        if (shelf.menu_row >= rows)
                            shelf.menu_row = rows - 1;
                    }
                } else if (type == 'u') {
                    unsigned bit = key_mask(value);
                    if (value == BACK_KEY)
                        quit = 1;
                    if (value == CENTRE_KEY)
                        launch = 1;
                    if (value == PLAY_KEY)
                        get_games = 1;
                    if (bit == LEFT || bit == RIGHT)
                        move_selection(&picker, bit == LEFT ? -1 : 1);
                }
                continue;
            }

            if (sscanf(message, "t %c %d %d", &type, &value, &axis) != 3 ||
                value < 0 || value >= SCREEN_WIDTH || axis < 0 || axis >= SCREEN_HEIGHT)
                continue;
            /* Firmware touch coordinates are landscape column and row. */
            if (playing && !menu) {
                if (game_touch(type, value, axis))
                    open_menu = 1;
            } else if (type == 'd') {
                touch_start = value;
            } else if (type == 'u' && touch_start >= 0) {
                /* The library and menu are laid out in view coordinates. */
                int dx = value - touch_start;
                touch_start = -1;
                if (error[0]) {
                    error[0] = '\0';
                } else if (menu) {
                    char unused[5][32];
                    int row = library_hit_menu(value, axis, library_menu_rows(display_menu_items(lua, unused)));
                    if (row >= 0)
                        pick_row = row;
                } else if (dx < -30 || dx > 30) {
                    move_selection(&picker, dx < 0 ? 1 : -1);
                } else if (axis < LIB_BAR_H && value >= LIB_GET_X - 6) {
                    get_games = 1;
                } else {
                    int card = library_hit_card(value, axis);
                    if (card == 0)
                        launch = 1;
                    else if (card != LIB_MISS)
                        move_selection(&picker, card);
                }
            }
        } while (now_ms() < start + budget && !launch && !library && !quit && !get_games && pick_row < 0);
        if (open_menu && (lua || native_game_running()) && !menu) {
            open_menu = 0;
            menu = 1;
            shelf.menu_row = 0;
            pause_game(lua);
        }
        open_menu = 0;
        if (pick_row >= 0 && menu) {
            /* Resume, Game Library, Exit to Q2 Pod, or a game's own item. */
            if (pick_row == 1) {
                library = 1;
            } else if (pick_row == 2) {
                quit = 1;
            } else if (pick_row == 3 || pick_row == 4) {
                if(pick_row==3) filter_mode=(filter_mode+1)%FILTER_COUNT;
                else maximum_size=!maximum_size;
                scale_ready=0;
                save_display_settings();
                shown=0;
            } else {
                menu = 0;
                native_game_pause(0);
                if (pick_row >= 5 && native_game_running())
                    native_game_menu_select(pick_row - 5);
                else if (pick_row >= 5 && lua)
                    lua_menu_select(lua, pick_row - 5);
                playdate_callback(lua, "gameWillResume");
            }
        }
        pick_row = -1;
        if (exit_requested && lua) {
            exit_requested = 0;
            library = 1;
        }
        if (quit)
            break;
        if (library) {
            report_run(frames, work, peak);
            playdate_callback(lua, "gameWillTerminate");
            if (lua)
                lua_close(lua);
            lua = NULL;
            native_game_close();
            menu = 0;
        }
        if (get_games) {
            itch_browse(fd, pad_fd, present_browser, display);
            picker_scan(&picker);
            library_forget();
            if (picker.selected >= picker.count)
                picker.selected = picker.count - 1;
            shelf.pos = (double)picker.selected;
            shown = 0;
            wheel = 0;
            back_since = -1;
        }
        if (launch) {
            char path[512];
            picker_path(&picker, path, sizeof path);
            LaunchShow show = {.display = display};
            library_bundle_details(path, game_name, sizeof game_name, NULL, 0, NULL, 0);
            if (play_launch(fd, &show, view, path) < 0) {
                result = 1;
                break;
            }
            back_since = -1;
            physical = touch = pad_held = pressed = released = 0;
            crank_change = crank_frame = 0;
            crank_shown = 0;
            touch_target = TOUCH_NONE;
            menu_down = 0;
            exit_requested = 0;
            frames = 0;
            work = peak = 0;
            display_scale = 1;
            logical_w = SOURCE_WIDTH;
            logical_h = SOURCE_HEIGHT;
            display_inverted = 0;
            memset(logical, 1, sizeof logical);
            memset(frame, 0, sizeof frame);
            gfx_reset();
            runtime_configure(path);
            FILE *log = fopen(DATA_ROOT "/last-error.txt", "w");
            if (log) {
                fprintf(log, "Build: %s\nGame: %s\n", Q2_BUILD_ID, path);
                fclose(log);
            }
            int kind = bundle_is_native(path), mixed = 0;
            if (kind == 2) {
                /* Lua and C: C runs the game if it sets the update
                 * callback, Lua otherwise. */
                runtime_set_mixer(native_sound_mix, native_sound_active);
                mixed = native_game_open_mixed(path, error, sizeof error);
                if (mixed < 0)
                    card_log("Launch", error);
            }
            if (kind == 1) {
                runtime_set_mixer(native_sound_mix, native_sound_active);
                if (bundle_open_native(path, error, sizeof error) != 0)
                    card_log("Launch", error);
            } else if (kind == 2 && mixed == 1) {
                lua = bundle_open(path, card_lua_init, error, sizeof error);
                if (!lua) {
                    card_log("Launch", error);
                    native_game_close();
                }
            } else if (kind == 0) {
                runtime_set_mixer(NULL, NULL);
                lua = bundle_open(path, card_lua_init, error, sizeof error);
                if (!lua)
                    card_log("Launch", error);
            }
        }
    }

    if (lua || native_game_running())
        report_run(frames, work, peak);
    playdate_callback(lua, "gameWillTerminate");
    if (lua)
        lua_close(lua);
    native_game_close();
    runtime_silence();
    pad_close(pad_fd);
    return result;
}

/* Preserve bundle trees and save trees; do not replace existing files.
 * Interrupted copies remain hidden until renamed into place. */
static int import_tree(const char *src, const char *dst)
{
    struct stat st;
    if (lstat(src, &st)) return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode)) return -1;
    if (file_mkdir_parents(dst)) return -1;
    DIR *dir = opendir(src);
    if (!dir) return -1;
    int ok = 0;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        const char *name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..") ||
            !strncmp(name, ".pd-import-", 11)) continue;
        char from[1024], to[1024], temp[1056];
        if (snprintf(from, sizeof from, "%s/%s", src, name) >= (int)sizeof from ||
            snprintf(to, sizeof to, "%s/%s", dst, name) >= (int)sizeof to) {
            ok = -1; continue;
        }
        if (lstat(from, &st)) { ok = -1; continue; }
        if (S_ISDIR(st.st_mode)) {
            if (import_tree(from, to)) ok = -1;
            continue;
        }
        if (!S_ISREG(st.st_mode)) continue;
        if (!lstat(to, &st)) { if (!S_ISREG(st.st_mode)) ok = -1; continue; }
        if (errno != ENOENT) { ok = -1; continue; }
        snprintf(temp, sizeof temp, "%s/.pd-import-XXXXXX", dst);
        FILE *in = fopen(from, "rb");
        if (!in) { ok = -1; continue; }
        int fd = mkstemp(temp);
        FILE *out = fd < 0 ? NULL : fdopen(fd, "wb");
        int copied = out != NULL;
        if (out) {
            char buffer[8192]; size_t n;
            while ((n = fread(buffer, 1, sizeof buffer, in)))
                if (fwrite(buffer, 1, n, out) != n) { copied = 0; break; }
            if (ferror(in) || fflush(out) || fsync(fd)) copied = 0;
            if (fclose(out)) copied = 0;
        } else if (fd >= 0) close(fd);
        fclose(in);
        if (copied && lstat(to, &st) && errno == ENOENT)
            copied = rename(temp, to) == 0;
        else copied = 0;
        if (fd >= 0) unlink(temp);
        if (!copied) ok = -1;
    }
    closedir(dir);
    return ok;
}

static int prepare_library(void)
{
    if (file_mkdir_parents(ROM_ROOT) || file_mkdir_parents(DATA_ROOT "/saves")) return -1;
    const char *marker = DATA_ROOT "/.emuhub-library-imported";
    if (!access(marker, F_OK)) return 0;
    int ok = 0;
    if (import_tree("/mnt/mmc/ROMs/playdate", ROM_ROOT)) ok = -1;
    if (import_tree("/mnt/mmc/q2-playdate/saves", DATA_ROOT "/saves")) ok = -1;
    if (import_tree(CARD_ROOT "/games", ROM_ROOT)) ok = -1;
    if (import_tree(CARD_ROOT "/saves", DATA_ROOT "/saves")) ok = -1;
    if (import_tree("/mnt/mmc/.emuhub/emus/playdate/games", ROM_ROOT)) ok = -1;
    if (import_tree("/mnt/mmc/.emuhub/emus/playdate/saves", DATA_ROOT "/saves")) ok = -1;
    if (ok) return -1;
    int fd = open(marker, O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (fd < 0) return -1;
    int rc = fsync(fd);
    close(fd);
    return rc;
}

int card_run(void)
{
    if (prepare_library()) {
        card_log("Library migration", "Incomplete; original files retained. Check SD card free space.");
        return 1;
    }
    /* Start a fresh log: anything below is why the app could not start. */
    FILE *log = fopen(DATA_ROOT "/last-error.txt", "w");
    if (log) {
        fprintf(log, "Build: %s\nStarted as uid %d\n", Q2_BUILD_ID, (int)getuid());
        fclose(log);
    }
    int fb = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fb < 0) {
        card_fail("Open /dev/fb0");
        return 1;
    }

    struct fb_var_screeninfo var;
    struct fb_fix_screeninfo fix;
    if (ioctl(fb, FBIOGET_VSCREENINFO, &var) < 0 ||
        ioctl(fb, FBIOGET_FSCREENINFO, &fix) < 0) {
        card_fail("Read the framebuffer layout");
        close(fb);
        return 1;
    }
    int portrait = var.xres == SCREEN_HEIGHT && var.yres == SCREEN_WIDTH;
    int landscape = var.xres == SCREEN_WIDTH && var.yres == SCREEN_HEIGHT;
    if ((!portrait && !landscape) || var.bits_per_pixel != 32 || var.xoffset != 0 ||
        fix.line_length % sizeof(uint32_t) ||
        fix.line_length < var.xres * sizeof(uint32_t) ||
        (uint64_t)var.yoffset + var.yres > fix.smem_len / fix.line_length) {
        char message[160];
        snprintf(message, sizeof message, "%ux%u, %u bpp, stride %u",
                 var.xres, var.yres, var.bits_per_pixel, fix.line_length);
        card_log("Unsupported framebuffer layout", message);
        close(fb);
        return 1;
    }

    uint32_t *mapping = mmap(NULL, fix.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fb, 0);
    if (mapping == MAP_FAILED) {
        card_fail("Map the framebuffer");
        close(fb);
        return 1;
    }

    int result = 1;
    int input = open_input();
    if (input >= 0) {
        unsigned rows = fix.smem_len / fix.line_length;
        if (rows > var.yres_virtual)
            rows = var.yres_virtual;
        Display display = {
            .fd = fb, .mapping = mapping, .stride = fix.line_length / sizeof(uint32_t),
            .var = var, .visible = var.yoffset, .page_rows = var.yres, .portrait = portrait,
            .can_pan = rows >= 2 * var.yres &&
                       (var.yoffset == 0 || var.yoffset == var.yres),
        };
        result = run_library(input, &display);
        if (display.visible != var.yoffset)
            ioctl(fb, FBIOPAN_DISPLAY, &display.var);
        close(input);
        unlink(INPUT_PATH);
    } else {
        card_fail("Bind " INPUT_PATH);
    }

    munmap(mapping, fix.smem_len);
    close(fb);
    return result;
}
