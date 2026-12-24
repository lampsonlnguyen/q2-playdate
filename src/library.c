/* The game library, pause menu and error screen in colour, in the Q2 Pod
 * theme's colours: a Cover Flow of the games' launcher cards, each on a
 * Playdate-screen frame (after N64's Cover Flow of cartridges). */
#include "library.h"

#include "card.h"
#include "image.h"
#include "q2_lang.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* The Playdate's screen: silvery paper, near-black ink. */
static const uint32_t PAPER = 0xb1afa8, INK = 0x312f28, BEZEL = 0x1c1c1e;

/* ---- text ---------------------------------------------------------------- */

uint8_t *library_text_map(const char *text, int *width, int *height)
{
    FontData font = {system_font, system_font_size, 2, 0};
    int h = 0, w = font_data_text(&font, text, 0, 0, NULL, 0, 0, 0, 0, 0, -1, -1, &h);
    if (w <= 0 || h <= 0 || w > 4000 || h > 400)
        return NULL;
    uint8_t *bits = malloc((size_t)w * h);
    if (!bits)
        return NULL;
    memset(bits, 1, (size_t)w * h);
    DrawTarget target = {.bits = bits, .width = w, .height = h, .stride = w};
    font_data_text(&font, text, 0, 0, &target, 0, 0, 0, 0, 0, w, h, &h);
    for (int i = 0; i < w * h; i++)
        bits[i] = bits[i] == 0;
    *width = w;
    *height = h;
    return bits;
}

void library_fit_map(const uint8_t *src, int sw, int sh, uint8_t *out, int width, int height, int most)
{
    memset(out, 0, (size_t)width * height);
    int fw = width, fh = sh * width / sw;
    if (fh > height) {
        fh = height;
        fw = sw * height / sh;
    }
    if (fw > sw * most || fh > sh * most) {
        fw = sw * most;
        fh = sh * most;
    }
    if (fw < 1 || fh < 1)
        return;
    int ox = (width - fw) / 2, oy = (height - fh) / 2;
    for (int y = 0; y < fh; y++) {
        int y0 = y * sh / fh, y1 = (y + 1) * sh / fh;
        if (y1 <= y0)
            y1 = y0 + 1;
        for (int x = 0; x < fw; x++) {
            int x0 = x * sw / fw, x1 = (x + 1) * sw / fw;
            if (x1 <= x0)
                x1 = x0 + 1;
            int ink = 0;
            for (int yy = y0; yy < y1; yy++)
                for (int xx = x0; xx < x1; xx++)
                    ink += src[yy * sw + xx];
            out[(oy + y) * width + ox + x] = (uint8_t)(ink * 255 / ((x1 - x0) * (y1 - y0)));
        }
    }
}

/* ---- pixels -------------------------------------------------------------- */

static void blend(uint32_t *view, int x, int y, uint32_t colour, unsigned alpha)
{
    if (x < 0 || y < 0 || x >= VIEW_W || y >= VIEW_H || !alpha)
        return;
    uint32_t *p = &view[y * VIEW_W + x];
    *p = alpha >= 255 ? colour : launch_mix(*p, colour, alpha + (alpha >> 7));
}

static void fill(uint32_t *view, int x, int y, int w, int h, uint32_t colour, unsigned alpha)
{
    for (int yy = y < 0 ? 0 : y; yy < y + h && yy < VIEW_H; yy++)
        for (int xx = x < 0 ? 0 : x; xx < x + w && xx < VIEW_W; xx++)
            blend(view, xx, yy, colour, alpha);
}

/* A rounded rectangle with anti-aliased corners. */
static void round_rect(uint32_t *view, int x, int y, int w, int h, int r, uint32_t colour, unsigned alpha)
{
    if (w <= 0 || h <= 0)
        return;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    for (int yy = 0; yy < h; yy++) {
        for (int xx = 0; xx < w; xx++) {
            int cx = xx < r ? r - 1 - xx : xx >= w - r ? xx - (w - r) : -1;
            int cy = yy < r ? r - 1 - yy : yy >= h - r ? yy - (h - r) : -1;
            unsigned a = alpha;
            if (cx >= 0 && cy >= 0) {
                /* coverage of the corner pixel, from its centre's distance */
                double d = sqrt((cx + 0.5) * (cx + 0.5) + (cy + 0.5) * (cy + 0.5)) - r;
                if (d >= 0.5)
                    continue;
                if (d > -0.5)
                    a = (unsigned)(alpha * (0.5 - d));
            }
            blend(view, x + xx, y + yy, colour, a);
        }
    }
}

/* The Q2 Pod language's texts (q2_lang.h), in its own type at about the system font's size.
 * Names of games and their own menu items are never looked up. */
typedef struct {
    uint32_t *view, colour;
} LangInk;

static void lang_put(void *context, int x, int y, unsigned alpha)
{
    const LangInk *ink = context;
    blend(ink->view, x, y, ink->colour, alpha);
}

static int lang_size(int percent) { return percent >= 100 ? 20 : percent >= 88 ? 16 : percent >= 76 ? 14 : 13; }

/* A text already in the language: smaller when it's wider than max_width. */
static int lang_text(uint32_t *view, const char *s, int x, int y, uint32_t colour, int percent,
                     int align, int max_width)
{
    LangInk ink = {view, colour};
    int slot = lang_size(percent), size = max_width > 0 ? q2l_fit(s, slot, max_width) : slot;
    int w = q2l_width(s, size);
    if (max_width > 0 && w > max_width)
        w = max_width;
    int left = align == 1 ? x - w / 2 : align == 2 ? x - w : x;
    q2l_draw(s, size, slot, left, y, left + w, lang_put, &ink);
    return w;
}

/* Text at (x, y) (its top), shrunk to `percent` of the font's size;
 * align 0 left, 1 centre, 2 right of x. Clipped to max_width (with ...).
 * Returns the width drawn. */
static int text_plain(uint32_t *view, const char *s, int x, int y, uint32_t colour, int percent,
                      int align, int max_width)
{
    char buffer[256];
    snprintf(buffer, sizeof buffer - 3, "%s", s);   /* room for the "..." */
    int w, h;
    uint8_t *ink = library_text_map(buffer, &w, &h);
    size_t length = strlen(buffer);
    while (ink && max_width > 0 && w * percent / 100 > max_width && length > 3) {
        free(ink);
        length--;
        while (length > 1 && ((unsigned char)buffer[length] & 0xc0) == 0x80)
            length--;
        strcpy(buffer + length, "...");
        length = strlen(buffer) - 3;
        ink = library_text_map(buffer, &w, &h);
    }
    if (!ink)
        return 0;
    int dw = w * percent / 100, dh = h * percent / 100;
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    uint8_t *levels = malloc((size_t)dw * dh);
    if (!levels) {
        free(ink);
        return 0;
    }
    library_fit_map(ink, w, h, levels, dw, dh, 1);
    int left = align == 1 ? x - dw / 2 : align == 2 ? x - dw : x;
    for (int yy = 0; yy < dh; yy++)
        for (int xx = 0; xx < dw; xx++)
            blend(view, left + xx, y + yy, colour, levels[yy * dw + xx]);
    free(levels);
    free(ink);
    return dw;
}

/* The same for one of our own words, in the language Q2 Pod is set to. */
static int text(uint32_t *view, const char *s, int x, int y, uint32_t colour, int percent,
                int align, int max_width)
{
    const char *translated = q2l_text(s);
    if (translated != s)
        return lang_text(view, translated, x, y, colour, percent, align, max_width);
    return text_plain(view, s, x, y, colour, percent, align, max_width);
}

/* Text made from one of our formats, so already in the language when there is one. */
static int text_made(uint32_t *view, const char *s, int x, int y, uint32_t colour, int percent,
                     int align, int max_width)
{
    return (q2l_on() ? lang_text : text)(view, s, x, y, colour, percent, align, max_width);
}

static int text_width(const char *s, int percent)
{
    const char *translated = q2l_text(s);
    if (translated != s)
        return q2l_width(translated, lang_size(percent));
    int w, h;
    uint8_t *ink = library_text_map(s, &w, &h);
    free(ink);
    return ink ? w * percent / 100 : 0;
}

/* ---- theme and backdrop -------------------------------------------------- */

static LaunchTheme theme;
static uint32_t backdrop[VIEW_W * VIEW_H];
static char theme_key[160];

static void ensure_theme(void)
{
    const char *env = getenv("Q2_POPUP");
    char key[160];
    snprintf(key, sizeof key, "%s", env ? env : "");
    if (backdrop[0] && strcmp(key, theme_key) == 0)
        return;
    snprintf(theme_key, sizeof theme_key, "%s", key);
    launch_theme_read(&theme, env);
    launch_backdrop(&theme, backdrop);
    if (!backdrop[0])
        backdrop[0] = 1;   /* mark it made, even for a black theme */
}

/* ---- games: names, authors, cards ---------------------------------------- */

void library_bundle_details(const char *bundle, char *name, size_t name_size,
                            char *author, size_t author_size,
                            char *images, size_t images_size)
{
    const char *base = strrchr(bundle, '/');
    snprintf(name, name_size, "%s", base ? base + 1 : bundle);
    size_t length = strlen(name);
    if (length > 4 && strcasecmp(name + length - 4, ".pdx") == 0)
        name[length - 4] = '\0';
    if (author)
        author[0] = '\0';
    if (images)
        images[0] = '\0';
    char path[600];
    snprintf(path, sizeof path, "%s/pdxinfo", bundle);
    FILE *info = fopen(path, "r");
    if (!info)
        return;
    char line[256];
    while (fgets(line, sizeof line, info)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strncmp(line, "name=", 5) == 0 && line[5])
            snprintf(name, name_size, "%s", line + 5);
        else if (author && strncmp(line, "author=", 7) == 0)
            snprintf(author, author_size, "%s", line + 7);
        else if (images && strncmp(line, "imagePath=", 10) == 0 && line[10] && !strstr(line, ".."))
            snprintf(images, images_size, "%s", line + 10);
    }
    fclose(info);
}

/* A bundle's launcher card (card.pdi) as width x height ink levels;
 * NULL if it has none. */
static uint8_t *card_ink(const char *bundle, const char *images, int width, int height)
{
    Image *image = NULL;
    char path[700];
    const char *folders[] = {images, "launcher", "images/launcher", "Images/launcher"};
    for (int i = 0; i < 4 && !image; i++) {
        if (!folders[i] || !folders[i][0])
            continue;
        snprintf(path, sizeof path, "%s/%s/card.pdi", bundle, folders[i]);
        if (image_load_file(path, &image) != 0)
            image = NULL;
    }
    if (!image)
        return NULL;
    uint8_t *out = NULL;
    int w = image->width, h = image->height;
    if (w > 0 && h > 0 && w <= 1024 && h <= 1024) {
        uint8_t *ink = calloc((size_t)w * h, 1);
        out = calloc((size_t)width * height, 1);
        if (ink && out) {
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
            library_fit_map(ink, w, h, out, width, height, 1);
        } else {
            free(out);
            out = NULL;
        }
        free(ink);
    }
    image_free(image);
    return out;
}

/* The name, on one or two lines, filling a card that has no picture. */
static uint8_t *name_card(const char *name, int width, int height)
{
    char t[160];
    snprintf(t, sizeof t, "%s", name);
    size_t length = strlen(t);
    if (length > 12) {
        char *space = NULL;
        for (char *p = t; *p; p++)
            if (*p == ' ' && (!space || labs((long)(p - t) - (long)length / 2) <
                                        labs((long)(space - t) - (long)length / 2)))
                space = p;
        if (space)
            *space = '\n';
    }
    int w, h;
    uint8_t *ink = library_text_map(t, &w, &h);
    uint8_t *out = calloc((size_t)width * height, 1);
    if (ink && out) {
        int pad = 10;
        uint8_t *framed = calloc((size_t)(w + 2 * pad) * (h + 2 * pad), 1);
        if (framed) {
            for (int y = 0; y < h; y++)
                memcpy(framed + (y + pad) * (w + 2 * pad) + pad, ink + y * w, (size_t)w);
            library_fit_map(framed, w + 2 * pad, h + 2 * pad, out, width, height, 2);
            free(framed);
        }
    }
    free(ink);
    return out;
}

typedef struct {
    char key[256];
    char name[128], author[96];
    uint8_t *ink;       /* LIB_CARD_W x LIB_CARD_H */
    int loaded;
} Game;

static Game games[64];

void library_forget(void)
{
    for (size_t i = 0; i < sizeof games / sizeof *games; i++) {
        free(games[i].ink);
        memset(&games[i], 0, sizeof games[i]);
    }
}

static Game *game_at(const Picker *picker, size_t index)
{
    if (index >= picker->count || index >= sizeof games / sizeof *games)
        return NULL;
    Game *g = &games[index];
    if (g->loaded && strcmp(g->key, picker->games[index]) == 0)
        return g;
    free(g->ink);
    memset(g, 0, sizeof *g);
    snprintf(g->key, sizeof g->key, "%s", picker->games[index]);
    char path[512], images[128];
    if (picker->games[index][0] == '/') {
        snprintf(path, sizeof path, "%s", picker->games[index]);   /* previews */
    } else {
        Picker one = *picker;
        one.selected = index;
        picker_path(&one, path, sizeof path);
    }
    library_bundle_details(path, g->name, sizeof g->name, g->author, sizeof g->author,
                           images, sizeof images);
    if (index == 0 && strcmp(g->name, "demo") == 0)
        snprintf(g->name, sizeof g->name, "Crank Demo");
    g->ink = card_ink(path, images, LIB_CARD_W, LIB_CARD_H);
    if (!g->ink)
        g->ink = name_card(g->name, LIB_CARD_W, LIB_CARD_H);
    g->loaded = 1;
    return g;
}

/* ---- the library --------------------------------------------------------- */

int library_animate(LibraryState *state, const Picker *picker)
{
    double target = (double)picker->selected;
    double d = target - state->pos;
    if (fabs(d) < 0.004) {
        state->pos = target;
        return 0;
    }
    /* ease out: a third of the way each frame, quick across many games */
    state->pos += d * 0.38;
    return 1;
}

/* One card: its Playdate screen in a dark bezel, `scale` of full size,
 * centred at (cx, cy), faded `dim` (0..256) into the background. */
static void draw_card(uint32_t *view, const Game *g, int cx, int cy, double scale, unsigned dim,
                      int selected)
{
    int sw = (int)(LIB_CARD_W * scale + 0.5), sh = (int)(LIB_CARD_H * scale + 0.5);
    int bezel = (int)(8 * scale + 0.5);
    int fw = sw + 2 * bezel, fh = sh + 2 * bezel;
    int fx = cx - fw / 2, fy = cy - fh / 2;
    uint32_t paper = launch_mix(PAPER, theme.box, dim), ink = launch_mix(INK, theme.box, dim);
    uint32_t frame = launch_mix(BEZEL, theme.box, dim);
    /* shadow, then the bezel, then the selection ring */
    round_rect(view, fx + 2, fy + 5, fw, fh, 12, 0x000000, theme.light ? 40 : 90);
    if (selected)
        round_rect(view, fx - 3, fy - 3, fw + 6, fh + 6, 15, theme.pick, 255);
    round_rect(view, fx, fy, fw, fh, (int)(12 * scale + 0.5), frame, 255);
    /* the screen */
    int x0 = fx + bezel, y0 = fy + bezel;
    for (int y = 0; y < sh; y++) {
        int sy0 = y * LIB_CARD_H / sh, sy1 = (y + 1) * LIB_CARD_H / sh;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        for (int x = 0; x < sw; x++) {
            int sx0 = x * LIB_CARD_W / sw, sx1 = (x + 1) * LIB_CARD_W / sw;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            unsigned level = 0, n = 0;
            if (g && g->ink)
                for (int yy = sy0; yy < sy1; yy++)
                    for (int xx = sx0; xx < sx1; xx++, n++)
                        level += g->ink[yy * LIB_CARD_W + xx];
            level = n ? level / n : 0;
            blend(view, x0 + x, y0 + y, launch_mix(paper, ink, level), 255);
        }
    }
    /* a little sheen along the top of the bezel */
    fill(view, fx + 10, fy + 1, fw - 20, 1, 0xffffff, selected ? 40 : 20);
}

static void hint(uint32_t *view, int *x, int y, const char *key, const char *label)
{
    uint32_t chip = theme.light ? launch_mix(theme.box, 0x000000, 26) : launch_mix(theme.box, 0xffffff, 34);
    if (q2l_on()) {   /* three of them share the line, whatever the language */
        enum { KEY = 50, LABEL = 46 };
        const char *k = q2l_text(key);
        int kw = q2l_width(k, q2l_fit(k, lang_size(72), KEY));
        if (kw > KEY)
            kw = KEY;
        round_rect(view, *x, y, kw + 12, 18, 6, chip, 255);
        text_made(view, k, *x + 6, y + 3, theme.title, 72, 0, KEY);
        *x += kw + 12 + 4;
        *x += text_made(view, q2l_text(label), *x, y + 3, theme.text, 72, 0, *x > 200 ? VIEW_W - 20 - *x : LABEL) + 7;
        return;
    }
    int kw = text_width(key, 72) + 12;
    round_rect(view, *x, y, kw, 18, 6, chip, 255);
    text(view, key, *x + 6, y + 3, theme.title, 72, 0, 0);
    *x += kw + 5;
    *x += text(view, label, *x, y + 3, theme.text, 72, 0, 0) + 14;
}

/* The bar's right side: one of our words, or a line made from one of our formats. */
static void text_right(uint32_t *view, const char *s)
{
    const char *translated = q2l_text(s);
    if (q2l_on())
        lang_text(view, translated, VIEW_W - 14, 13, theme.text, 76, 2, 130);
    else
        text(view, s, VIEW_W - 14, 13, theme.text, 76, 2, 0);
}

static void top_bar(uint32_t *view, const char *title, const char *right)
{
    uint32_t bar = theme.light ? launch_mix(theme.box, 0x000000, 14) : launch_mix(theme.box, 0x000000, 90);
    fill(view, 0, 0, VIEW_W, LIB_BAR_H, bar, 255);
    fill(view, 0, LIB_BAR_H, VIEW_W, 1, theme.light ? 0x000000 : 0xffffff, 22);
    text(view, title, 14, 11, theme.title, 100, 0, 220);
    if (right)
        text_right(view, right);
}

void library_draw(uint32_t *view, const Picker *picker, const LibraryState *state)
{
    ensure_theme();
    memcpy(view, backdrop, sizeof backdrop);

    /* Top bar: the title, how many games, and Get Games. */
    top_bar(view, "Playdate", NULL);
    char count[64];
    if (q2l_on())
        snprintf(count, sizeof count, q2l_format("%zu games"), picker->count);
    else
        snprintf(count, sizeof count, "%zu game%s", picker->count, picker->count == 1 ? "" : "s");
    text_made(view, count, 100, 14, theme.text, 76, 0, q2l_on() ? LIB_GET_X - 108 : 0);
    round_rect(view, LIB_GET_X, LIB_GET_Y, LIB_GET_W, LIB_GET_H, 12, theme.pick, 255);
    text(view, "Get Games", LIB_GET_X + LIB_GET_W / 2, LIB_GET_Y + 5, 0xffffff, 82, 1, q2l_on() ? LIB_GET_W - 12 : 0);

    /* Cover flow: farthest first, the selected card last (on top). */
    int cy = LIB_CARD_Y + (LIB_CARD_H + 16) / 2;
    int order[9], n = 0;
    int centre = (int)floor(state->pos + 0.5);
    for (int d = 4; d >= 1; d--) {
        if (centre - d >= 0) order[n++] = centre - d;
        if (centre + d < (int)picker->count) order[n++] = centre + d;
    }
    if (centre >= 0 && centre < (int)picker->count)
        order[n++] = centre;
    for (int k = 0; k < n; k++) {
        int i = order[k];
        double d = i - state->pos, a = fabs(d);
        double near = a < 1 ? a : 1;
        double scale = 1.0 - 0.44 * near - (a > 1 ? 0.08 * (a - 1) : 0);
        double offset = (a < 1 ? a * LIB_SIDE_DX : LIB_SIDE_DX + (a - 1) * 70) * (d < 0 ? -1 : 1);
        if (scale < 0.3)
            continue;
        unsigned dim = (unsigned)(near * 150 + (a > 1 ? (a - 1) * 60 : 0));
        if (dim > 220)
            dim = 220;
        int x = VIEW_W / 2 + (int)lround(offset);
        draw_card(view, game_at(picker, (size_t)i), x, cy, scale, dim, a < 0.5);
    }

    /* The selected game's name and author. */
    const Game *g = game_at(picker, picker->selected);
    int ty = LIB_CARD_Y + LIB_CARD_H + 16 + 20;
    if (g) {
        text_plain(view, g->name, VIEW_W / 2, ty, theme.title, 112, 1, VIEW_W - 40);
        if (g->author[0])
            text_plain(view, g->author, VIEW_W / 2, ty + 26, theme.text, 80, 1, VIEW_W - 60);
    }
    /* position dots */
    if (picker->count > 1 && picker->count <= 24) {
        int dots = (int)picker->count, spacing = 9;
        int x0 = VIEW_W / 2 - (dots - 1) * spacing / 2;
        for (int i = 0; i < dots; i++)
            round_rect(view, x0 + i * spacing - 2, ty + 50, 5, 5, 3,
                       (size_t)i == picker->selected ? theme.pick : theme.text,
                       (size_t)i == picker->selected ? 255 : 110);
    } else if (picker->count > 24) {
        char where[32];
        snprintf(where, sizeof where, q2l_format("%zu of %zu"), picker->selected + 1, picker->count);
        text_made(view, where, VIEW_W / 2, ty + 48, theme.text, 72, 1, 0);
    }

    /* Hints. */
    int hx = 14;
    hint(view, &hx, VIEW_H - 28, "Wheel", "Choose");
    hint(view, &hx, VIEW_H - 28, "Centre", "Play");
    hint(view, &hx, VIEW_H - 28, "Play/Pause", "Get Games");
}

int library_hit_card(int x, int y)
{
    int cy = LIB_CARD_Y + (LIB_CARD_H + 16) / 2;
    if (y < cy - (LIB_CARD_H + 16) / 2 - 6 || y > cy + (LIB_CARD_H + 16) / 2 + 6)
        return LIB_MISS;
    int dx = x - VIEW_W / 2;
    if (dx >= -(LIB_CARD_W + 16) / 2 && dx <= (LIB_CARD_W + 16) / 2)
        return 0;
    return dx < 0 ? -1 : 1;
}

/* ---- pause menu ---------------------------------------------------------- */

static const char *const menu_labels[] = {"Resume", "Game Library", "Exit to Q2 Pod"};

int library_menu_rows(int game_items) { return 3 + (game_items > 3 ? 3 : game_items); }

void library_draw_menu(uint32_t *view, const LibraryState *state, const char *game,
                       char items[][32], int game_items)
{
    ensure_theme();
    memcpy(view, backdrop, sizeof backdrop);
    top_bar(view, game && game[0] ? game : "Paused", "Paused");
    int rows = library_menu_rows(game_items);
    int panel_h = rows * LIB_ROW_H + 16 + (game_items ? 10 : 0);
    uint32_t panel = theme.light ? launch_mix(theme.box, 0xffffff, 150) : launch_mix(theme.box, 0xffffff, 26);
    round_rect(view, LIB_MENU_X + 2, LIB_MENU_Y + 5, LIB_MENU_W, panel_h, 14, 0x000000, 60);
    round_rect(view, LIB_MENU_X, LIB_MENU_Y, LIB_MENU_W, panel_h, 14, panel, 255);
    for (int r = 0; r < rows; r++) {
        int y = LIB_MENU_Y + 8 + r * LIB_ROW_H + (r >= 3 && game_items ? 10 : 0);
        const char *label = r < 3 ? menu_labels[r] : items[r - 3];
        int on = r == state->menu_row;
        if (r == 3)
            fill(view, LIB_MENU_X + 16, y - 6, LIB_MENU_W - 32, 1, theme.text, 70);
        if (on)
            round_rect(view, LIB_MENU_X + 8, y, LIB_MENU_W - 16, LIB_ROW_H - 4, 9, theme.pick, 255);
        if (r < 3)
            text(view, label, LIB_MENU_X + 22, y + 8, on ? 0xffffff : theme.title, 92, 0, LIB_MENU_W - 44);
        else   /* the game's own item: as the game wrote it */
            text_plain(view, label, LIB_MENU_X + 22, y + 8, on ? 0xffffff : theme.title, 92, 0, LIB_MENU_W - 44);
    }
    int hx = 14;
    hint(view, &hx, VIEW_H - 28, "Wheel", "Choose");
    hint(view, &hx, VIEW_H - 28, "Centre", "Select");
    hint(view, &hx, VIEW_H - 28, "Return", "Resume");
}

int library_hit_menu(int x, int y, int rows)
{
    if (x < LIB_MENU_X || x >= LIB_MENU_X + LIB_MENU_W)
        return -1;
    for (int r = 0; r < rows; r++) {
        int top = LIB_MENU_Y + 8 + r * LIB_ROW_H + (r >= 3 ? 10 : 0);
        if (y >= top && y < top + LIB_ROW_H - 4)
            return r;
    }
    return -1;
}

/* ---- error --------------------------------------------------------------- */

void library_draw_error(uint32_t *view, const char *error, const char *build)
{
    ensure_theme();
    memcpy(view, backdrop, sizeof backdrop);
    top_bar(view, "Couldn't run this game", build);
    uint32_t panel = theme.light ? launch_mix(theme.box, 0xffffff, 150) : launch_mix(theme.box, 0xffffff, 26);
    int px = 16, py = LIB_BAR_H + 14, pw = VIEW_W - 32, ph = VIEW_H - LIB_BAR_H - 62;
    round_rect(view, px, py, pw, ph, 12, panel, 255);
    /* Word-wrap the message (the first lines; tracebacks run long). */
    int line_h = 15, max_w = pw - 28, y = py + 12, lines = 0;
    const char *p = error;
    while (*p && lines < (ph - 20) / line_h) {
        char line[200];
        size_t used = 0, last_break = 0;
        const char *q = p;
        while (*q && *q != '\n' && used < sizeof line - 1) {
            line[used++] = *q == '\t' ? ' ' : *q;
            line[used] = '\0';
            if (*q == ' ')
                last_break = used;
            if (text_width(line, 72) > max_w) {
                if (last_break > 0) {
                    used = last_break;
                    q = p + last_break - 1;
                } else {
                    used--;
                    q--;
                }
                line[used] = '\0';
                break;
            }
            q++;
        }
        text(view, line, px + 14, y, lines == 0 ? theme.title : theme.text, 72, 0, 0);
        y += line_h;
        lines++;
        p = q;
        while (*p == ' ' || *p == '\n')
            p++;
    }
    int hx = 14;
    hint(view, &hx, VIEW_H - 28, "Centre", "Dismiss");
    hint(view, &hx, VIEW_H - 28, "Return", "Dismiss");
}

/* ---- Get Games ----------------------------------------------------------- */

/* A small Playdate standing in for a game's icon: the console's yellow
 * body and a screen with the title's first letter. */
static void store_icon(uint32_t *view, int x, int y, const char *title, unsigned dim)
{
    round_rect(view, x, y, 26, 26, 6, launch_mix(0xffc500, theme.box, dim), 255);
    round_rect(view, x + 4, y + 4, 18, 14, 2, launch_mix(PAPER, theme.box, dim), 255);
    char letter[8] = "?";
    for (const char *p = title; *p; p++)
        if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9')) {
            letter[0] = (char)(*p >= 'a' && *p <= 'z' ? *p - 32 : *p);
            letter[1] = 0;
            break;
        }
    text(view, letter, x + 13, y + 5, launch_mix(INK, theme.box, dim), 62, 1, 0);
}

void library_draw_store(uint32_t *view, const StoreView *store)
{
    ensure_theme();
    memcpy(view, backdrop, sizeof backdrop);
    char right[64];
    snprintf(right, sizeof right, q2l_format("itch.io  -  Page %d"), store->page > 0 ? store->page : 1);
    top_bar(view, "Get Games", right);

    uint32_t panel = theme.light ? launch_mix(theme.box, 0xffffff, 150) : launch_mix(theme.box, 0xffffff, 22);
    int px = 12, pw = VIEW_W - 24, ph = STORE_ROWS * STORE_ROW_H + 8;
    round_rect(view, px + 2, STORE_TOP + 4, pw, ph, 14, 0x000000, 50);
    round_rect(view, px, STORE_TOP, pw, ph, 14, panel, 255);

    int first = store->selected / STORE_ROWS * STORE_ROWS;
    for (int r = 0; r < STORE_ROWS && first + r < store->rows; r++) {
        int item = first + r, on = item == store->selected;
        int y = STORE_TOP + 4 + r * STORE_ROW_H;
        int kind = store->kinds[item];
        if (on)
            round_rect(view, px + 4, y, pw - 8, STORE_ROW_H - 2, 10, theme.pick, 255);
        else if (r > 0 && item - 1 != store->selected)
            fill(view, px + 44, y - 1, pw - 60, 1, theme.text, 40);
        uint32_t ink = on ? 0xffffff : theme.title;
        if (kind == 0) {
            store_icon(view, px + 10, y + 2, store->labels[item], 0);
            int busy_here = on && store->busy == 2;
            text_plain(view, store->labels[item], px + 46, y + 8, ink, 90, 0, pw - 60 - (on ? 90 : 0));
            if (on && !busy_here)
                text(view, "Download", px + pw - 14, y + 9, 0xffffff, 74, 2, q2l_on() ? 82 : 0);
        } else {
            const char *label = kind == 1 ? "Next page  >" : "<  Previous page";
            text(view, label, px + pw / 2, y + 8, on ? 0xffffff : theme.pick, 90, 1, q2l_on() ? pw - 40 : 0);
        }
    }
    if (store->rows > STORE_ROWS) {
        /* a scroll thumb along the panel's right edge */
        int track = ph - 24, pages = (store->rows + STORE_ROWS - 1) / STORE_ROWS;
        int thumb = track / pages, at = first / STORE_ROWS;
        round_rect(view, px + pw - 5, STORE_TOP + 12 + at * thumb, 3, thumb, 2, theme.text, 120);
    }

    /* The status line: loading or downloading (with a moving bar), or a
     * message such as "Added to your library". */
    int sy = STORE_TOP + ph + 10;
    if (store->busy) {
        const char *what = store->busy == 2 ? "Downloading" : "Loading itch.io";
        char line[160];
        if (store->busy == 2 && store->selected < store->rows)
            snprintf(line, sizeof line, q2l_on() ? "%s: %s" : "%s %s", q2l_text(what), store->labels[store->selected]);
        else
            snprintf(line, sizeof line, "%s", q2l_text(what));
        text_made(view, line, 16, sy - 2, theme.title, 78, 0, VIEW_W - 32);
        int bx = 16, bw = VIEW_W - 32, by = sy + 16;
        round_rect(view, bx, by, bw, 5, 3, theme.text, 60);
        int seg = bw / 4, pos = (int)(store->tick * 6 % (unsigned)(bw + seg)) - seg;
        int l = pos < 0 ? 0 : pos, rr = pos + seg > bw ? bw : pos + seg;
        if (rr > l)
            round_rect(view, bx + l, by, rr - l, 5, 3, theme.pick, 255);
    } else if (store->message && store->message[0]) {
        int ok = strstr(store->message, "Added") != NULL;
        int w = text_width(store->message, 80) + 28;
        if (w > VIEW_W - 32)
            w = VIEW_W - 32;
        uint32_t chip = ok ? 0x30d158 : theme.light ? launch_mix(theme.box, 0x000000, 26) : launch_mix(theme.box, 0xffffff, 34);
        round_rect(view, (VIEW_W - w) / 2, sy - 4, w, 24, 12, chip, 255);
        text(view, store->message, VIEW_W / 2, sy + 1, ok ? 0xffffff : theme.title, 80, 1, w - 20);
    }

    int hx = 14;
    if (store->busy) {
        hint(view, &hx, VIEW_H - 28, "Return", "Cancel");
    } else {
        hint(view, &hx, VIEW_H - 28, "Wheel", "Choose");
        hint(view, &hx, VIEW_H - 28, "Centre", "Download");
        hint(view, &hx, VIEW_H - 28, "Return", "Back");
    }
}

int library_hit_store(int x, int y)
{
    if (x < 12 || x >= VIEW_W - 12 || y < STORE_TOP + 4)
        return -1;
    int row = (y - STORE_TOP - 4) / STORE_ROW_H;
    return row < STORE_ROWS ? row : -1;
}

/* ---- in-game controls ---------------------------------------------------- */

static void disc(uint32_t *view, double cx, double cy, double r, uint32_t colour, unsigned alpha)
{
    for (int y = (int)(cy - r - 1); y <= (int)(cy + r + 1); y++)
        for (int x = (int)(cx - r - 1); x <= (int)(cx + r + 1); x++) {
            double d = sqrt((x + 0.5 - cx) * (x + 0.5 - cx) + (y + 0.5 - cy) * (y + 0.5 - cy)) - r;
            if (d < 0.5)
                blend(view, x, y, colour, d <= -0.5 ? alpha : (unsigned)(alpha * (0.5 - d)));
        }
}

/* A small arrow pointing (dx, dy) at (cx, cy). */
static void arrow(uint32_t *view, int cx, int cy, int dx, int dy, uint32_t colour)
{
    for (int i = 0; i < 6; i++)
        for (int j = -i; j <= i; j++) {
            int along = 3 - i;
            int x = cx + dx * along + (dx ? 0 : j), y = cy + dy * along + (dy ? 0 : j);
            blend(view, x, y, colour, 255);
        }
}

void library_draw_controls(uint32_t *view, const ControlsView *c)
{
    ensure_theme();
    memcpy(view, backdrop, sizeof backdrop);
    /* the picture's bezel */
    round_rect(view, CTRL_GAME_X - 6 + 2, c->game_top - 6 + 4, CTRL_GAME_W + 12, CTRL_GAME_H + 12, 10,
               0x000000, theme.light ? 40 : 80);
    round_rect(view, CTRL_GAME_X - 6, c->game_top - 6, CTRL_GAME_W + 12, CTRL_GAME_H + 12, 10, BEZEL, 255);
    if (!c->touch) {
        text(view, "Controller:  Menu pauses  -  right stick or triggers crank", VIEW_W / 2,
             c->game_top + CTRL_GAME_H + 22, theme.text, 70, 1, VIEW_W - 20);
        return;
    }
    uint32_t body = theme.light ? launch_mix(theme.box, 0x000000, 40) : launch_mix(theme.box, 0xffffff, 46);
    uint32_t mark = theme.light ? launch_mix(theme.box, 0x000000, 150) : launch_mix(theme.box, 0xffffff, 170);

    /* D-pad: a cross whose pressed arms light in the accent. */
    int h = CTRL_ARM / 2, R = CTRL_PAD_R;
    round_rect(view, CTRL_PAD_X - R + 1, CTRL_PAD_Y - h + 3, 2 * R, CTRL_ARM, 7, 0x000000, 50);
    round_rect(view, CTRL_PAD_X - h + 1, CTRL_PAD_Y - R + 3, CTRL_ARM, 2 * R, 7, 0x000000, 50);
    round_rect(view, CTRL_PAD_X - R, CTRL_PAD_Y - h, 2 * R, CTRL_ARM, 7, body, 255);
    round_rect(view, CTRL_PAD_X - h, CTRL_PAD_Y - R, CTRL_ARM, 2 * R, 7, body, 255);
    struct { unsigned bit; int x, y, w, hh, dx, dy; } arms[] = {
        {CTRL_LEFT, CTRL_PAD_X - R, CTRL_PAD_Y - h, R - h, CTRL_ARM, -1, 0},
        {CTRL_RIGHT, CTRL_PAD_X + h, CTRL_PAD_Y - h, R - h, CTRL_ARM, 1, 0},
        {CTRL_UP, CTRL_PAD_X - h, CTRL_PAD_Y - R, CTRL_ARM, R - h, 0, -1},
        {CTRL_DOWN, CTRL_PAD_X - h, CTRL_PAD_Y + h, CTRL_ARM, R - h, 0, 1},
    };
    for (int i = 0; i < 4; i++) {
        int on = (c->held & arms[i].bit) != 0;
        if (on)
            round_rect(view, arms[i].x, arms[i].y, arms[i].w, arms[i].hh, 7, theme.pick, 255);
        arrow(view, arms[i].x + arms[i].w / 2, arms[i].y + arms[i].hh / 2, arms[i].dx, arms[i].dy,
              on ? 0xffffff : mark);
    }
    disc(view, CTRL_PAD_X, CTRL_PAD_Y, 7, theme.light ? launch_mix(body, 0x000000, 30) : launch_mix(body, 0x000000, 60), 255);

    /* B and A, as on the Playdate: B to the left, A higher on the right. */
    struct { unsigned bit; int x, y; const char *label; } buttons[] = {
        {CTRL_B, CTRL_B_X, CTRL_B_Y, "B"}, {CTRL_A, CTRL_A_X, CTRL_A_Y, "A"}};
    for (int i = 0; i < 2; i++) {
        int on = (c->held & buttons[i].bit) != 0;
        disc(view, buttons[i].x + 1, buttons[i].y + 3, CTRL_BTN_R, 0x000000, 50);
        disc(view, buttons[i].x, buttons[i].y, CTRL_BTN_R, on ? theme.pick : body, 255);
        text(view, buttons[i].label, buttons[i].x, buttons[i].y - 9, on ? 0xffffff : theme.title, 120, 1, 0);
    }

    /* The crank: a dial with the Playdate's yellow handle at its angle. */
    double a = c->crank * 3.14159265358979 / 180.0;
    double kx = CTRL_CRANK_X + sin(a) * (CTRL_CRANK_R - 7), ky = CTRL_CRANK_Y - cos(a) * (CTRL_CRANK_R - 7);
    disc(view, CTRL_CRANK_X + 1, CTRL_CRANK_Y + 3, CTRL_CRANK_R, 0x000000, 50);
    disc(view, CTRL_CRANK_X, CTRL_CRANK_Y, CTRL_CRANK_R, body, 255);
    disc(view, CTRL_CRANK_X, CTRL_CRANK_Y, CTRL_CRANK_R - 3, launch_mix(body, theme.box, 110), 255);
    for (double t = 0; t <= 1.0; t += 0.04)
        disc(view, CTRL_CRANK_X + (kx - CTRL_CRANK_X) * t, CTRL_CRANK_Y + (ky - CTRL_CRANK_Y) * t, 2, mark, 255);
    disc(view, CTRL_CRANK_X, CTRL_CRANK_Y, 4, mark, 255);
    disc(view, kx, ky, 6, 0xffc500, 255);

    /* Menu */
    round_rect(view, CTRL_MENU_X, CTRL_MENU_Y, CTRL_MENU_W, CTRL_MENU_H, 12,
               c->menu_down ? theme.pick : body, 255);
    text(view, "Menu", CTRL_MENU_X + CTRL_MENU_W / 2, CTRL_MENU_Y + 5,
         c->menu_down ? 0xffffff : theme.title, 78, 1, q2l_on() ? CTRL_MENU_W - 8 : 0);
}
