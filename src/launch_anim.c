#include "launch_anim.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

enum {
    VIEW_W = LAUNCH_VIEW_W, VIEW_H = LAUNCH_VIEW_H,
    AREA_H = LAUNCH_NAME_Y - 8,     /* the console stands above the game's name */
    MAX_FRAMES = 600, MAX_FILE = 16 << 20, HEADER = 27
};

typedef struct {
    int delay, colours;
    uint32_t palette[256];   /* 0xAARRGGBB */
    const uint8_t *data;
    uint32_t length;
} AnimFrame;

struct LaunchAnim {
    uint8_t *file;
    int width, height, left, top, count, decoded;
    int sx, sy, sw, sh, title_from;
    uint32_t paper, ink;
    AnimFrame *frames;
    uint8_t *pixels;
};

static unsigned u16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t u32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t rgb(const uint8_t *p) { return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2]; }

uint32_t launch_mix(uint32_t a, uint32_t b, unsigned t)
{
    if (t > 256)
        t = 256;
    uint32_t out = 0;
    for (int shift = 0; shift <= 16; shift += 8) {
        unsigned x = a >> shift & 255, y = b >> shift & 255;
        out |= (uint32_t)((x * (256 - t) + y * t) >> 8) << shift;
    }
    return out;
}

void launch_theme_read(LaunchTheme *theme, const char *env)
{
    *theme = (LaunchTheme){.box = 0x16171b, .title = 0xffffff, .text = 0x9a9ca3, .pick = 0x8a8f99};
    char style[16];
    unsigned c[6];
    if (env && sscanf(env, "%15s %x %x %x %x %x %x", style, &c[0], &c[1], &c[2], &c[3], &c[4], &c[5]) == 7) {
        theme->box = c[0] & 0xffffff;
        theme->title = c[2] & 0xffffff;
        theme->text = c[3] & 0xffffff;
        theme->pick = c[4] & 0xffffff;
    }
    unsigned lum = ((theme->box >> 16 & 255) * 3 + (theme->box >> 8 & 255) * 6 + (theme->box & 255)) / 10;
    theme->light = lum > 128;
}

/* As N64 draws behind its console: the background a touch lighter at the
 * top, and a soft pool of the accent's light behind the console. */
void launch_backdrop(const LaunchTheme *t, uint32_t *out)
{
    uint32_t top = launch_mix(t->box, t->light ? 0x000000 : 0xffffff, t->light ? 10 : 12);
    uint32_t glow = t->light ? launch_mix(t->box, t->pick, 60)
                             : launch_mix(launch_mix(t->box, 0xffffff, 60), t->pick, 120);
    int strength = t->light ? 115 : 154;   /* of 256 */
    for (int y = 0; y < VIEW_H; y++) {
        uint32_t base = launch_mix(top, t->box, (unsigned)(y * 256 / VIEW_H));
        for (int x = 0; x < VIEW_W; x++) {
            /* r2 = (dx / 200)^2 + (dy / 150)^2 in 1/4096ths */
            int dx = x - VIEW_W / 2, dy = y - AREA_H / 2;
            int r2 = dx * dx * 4096 / (200 * 200) + dy * dy * 4096 / (150 * 150);
            unsigned k = 0;
            if (r2 < 4096) {
                int f = 4096 - r2;
                k = (unsigned)((int64_t)f * f / 4096 * strength / 4096);
            }
            out[y * VIEW_W + x] = launch_mix(base, glow, k);
        }
    }
}

void launch_anim_free(LaunchAnim *anim)
{
    if (!anim)
        return;
    free(anim->file);
    free(anim->frames);
    free(anim->pixels);
    free(anim);
}

LaunchAnim *launch_anim_load(const char *path)
{
    FILE *fh = fopen(path, "rb");
    if (!fh)
        return NULL;
    LaunchAnim *anim = calloc(1, sizeof *anim);
    long size = -1;
    if (anim && fseek(fh, 0, SEEK_END) == 0)
        size = ftell(fh);
    if (size < HEADER || size > MAX_FILE || fseek(fh, 0, SEEK_SET) != 0 ||
        !(anim->file = malloc((size_t)size)) || fread(anim->file, 1, (size_t)size, fh) != (size_t)size) {
        fclose(fh);
        launch_anim_free(anim);
        return NULL;
    }
    fclose(fh);

    const uint8_t *p = anim->file, *end = anim->file + size;
    if (memcmp(p, "Q2LA", 4) || p[4] != 2)
        goto bad;
    anim->width = (int)u16(p + 5);
    anim->height = (int)u16(p + 7);
    anim->count = (int)u16(p + 9);
    anim->sx = (int)u16(p + 11);
    anim->sy = (int)u16(p + 13);
    anim->sw = (int)u16(p + 15);
    anim->sh = (int)u16(p + 17);
    anim->title_from = (int)u16(p + 19);
    anim->paper = rgb(p + 21);
    anim->ink = rgb(p + 24);
    if (anim->width < 1 || anim->width > VIEW_W || anim->height < 1 || anim->height > AREA_H ||
        anim->count < 1 || anim->count > MAX_FRAMES)
        goto bad;
    if (anim->sw < 1 || anim->sh < 1 || anim->sx + anim->sw > anim->width || anim->sy + anim->sh > anim->height)
        anim->sw = anim->sh = 0;
    anim->left = (VIEW_W - anim->width) / 2;
    anim->top = (AREA_H - anim->height) / 2;
    anim->frames = calloc((size_t)anim->count, sizeof *anim->frames);
    anim->pixels = malloc((size_t)anim->width * anim->height);
    if (!anim->frames || !anim->pixels)
        goto bad;
    anim->decoded = -1;

    p += HEADER;
    for (int i = 0; i < anim->count; i++) {
        AnimFrame *f = &anim->frames[i];
        if (end - p < 4)
            goto bad;
        f->delay = (int)u16(p);
        f->colours = (int)u16(p + 2);
        p += 4;
        if (f->colours < 1 || f->colours > 256 || end - p < 4 * f->colours + 4)
            goto bad;
        for (int c = 0; c < f->colours; c++, p += 4)
            f->palette[c] = (uint32_t)p[3] << 24 | rgb(p);
        f->length = u32(p);
        p += 4;
        if ((uint64_t)(end - p) < f->length)
            goto bad;
        f->data = p;
        p += f->length;
        if (f->delay < 20)
            f->delay = 20;
    }
    if (p != end)
        goto bad;
    return anim;

bad:
    launch_anim_free(anim);
    return NULL;
}

int launch_anim_frames(const LaunchAnim *anim) { return anim ? anim->count : 0; }

int launch_anim_delay(const LaunchAnim *anim, int frame)
{
    return anim && frame >= 0 && frame < anim->count ? anim->frames[frame].delay : 0;
}

int launch_anim_screen(const LaunchAnim *anim, int *width, int *height)
{
    *width = anim ? anim->sw : 0;
    *height = anim ? anim->sh : 0;
    return *width > 0;
}

static int decode(LaunchAnim *anim, int frame)
{
    if (anim->decoded == frame)
        return 0;
    const AnimFrame *f = &anim->frames[frame];
    uLongf size = (uLongf)anim->width * anim->height, want = size;
    if (uncompress(anim->pixels, &size, f->data, f->length) != Z_OK || size != want) {
        anim->decoded = -1;
        return -1;
    }
    /* Indices past the palette are see-through, never stray memory. */
    for (uLongf i = 0; i < size; i++)
        if (anim->pixels[i] >= f->colours)
            anim->pixels[i] = 0;
    anim->decoded = frame;
    return 0;
}

int launch_anim_compose(LaunchAnim *anim, int frame, const uint32_t *backdrop,
                        const uint8_t *card, uint32_t *out)
{
    if (!anim || frame < 0 || frame >= anim->count || decode(anim, frame) != 0)
        return -1;
    memcpy(out, backdrop, sizeof *out * VIEW_W * VIEW_H);
    const uint32_t *palette = anim->frames[frame].palette;
    for (int y = 0; y < anim->height; y++) {
        uint32_t *row = out + (anim->top + y) * VIEW_W + anim->left;
        const uint8_t *src = anim->pixels + y * anim->width;
        for (int x = 0; x < anim->width; x++) {
            uint32_t p = palette[src[x]];
            unsigned a = p >> 24;
            if (a)
                row[x] = a == 255 ? p & 0xffffff : launch_mix(row[x], p, a + (a >> 7));
        }
    }
    if (card && anim->sw && frame >= anim->title_from) {
        for (int y = 0; y < anim->sh; y++) {
            uint32_t *row = out + (anim->top + anim->sy + y) * VIEW_W + anim->left + anim->sx;
            for (int x = 0; x < anim->sw; x++)
                row[x] = launch_mix(anim->paper, anim->ink, card[y * anim->sw + x]);
        }
    }
    return 0;
}
