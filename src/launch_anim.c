#include "launch_anim.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

enum { VIEW_W = 375, VIEW_H = 320, MAX_FRAMES = 600, MAX_FILE = 16 << 20 };

typedef struct {
    int delay, colours;
    uint32_t palette[256];
    const uint8_t *data;
    uint32_t length;
} AnimFrame;

struct LaunchAnim {
    uint8_t *file;
    int width, height, left, top, count, decoded;
    uint32_t backdrop;
    AnimFrame *frames;
    uint8_t *pixels;
};

static unsigned u16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t u32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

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
    if (size < 14 || size > MAX_FILE || fseek(fh, 0, SEEK_SET) != 0 ||
        !(anim->file = malloc((size_t)size)) || fread(anim->file, 1, (size_t)size, fh) != (size_t)size) {
        fclose(fh);
        launch_anim_free(anim);
        return NULL;
    }
    fclose(fh);

    const uint8_t *p = anim->file, *end = anim->file + size;
    if (memcmp(p, "Q2LA", 4) || p[4] != 1)
        goto bad;
    anim->width = (int)u16(p + 5);
    anim->height = (int)u16(p + 7);
    anim->count = (int)u16(p + 9);
    anim->backdrop = (uint32_t)p[11] << 16 | (uint32_t)p[12] << 8 | p[13];
    if (anim->width < 1 || anim->width > VIEW_W || anim->height < 1 || anim->height > VIEW_H ||
        anim->count < 1 || anim->count > MAX_FRAMES)
        goto bad;
    anim->left = (VIEW_W - anim->width) / 2;
    anim->top = (VIEW_H - anim->height) / 2;
    anim->frames = calloc((size_t)anim->count, sizeof *anim->frames);
    anim->pixels = malloc((size_t)anim->width * anim->height);
    if (!anim->frames || !anim->pixels)
        goto bad;
    anim->decoded = -1;

    p += 14;
    for (int i = 0; i < anim->count; i++) {
        AnimFrame *f = &anim->frames[i];
        if (end - p < 4)
            goto bad;
        f->delay = (int)u16(p);
        f->colours = (int)u16(p + 2);
        p += 4;
        if (f->colours < 1 || f->colours > 256 || end - p < 3 * f->colours + 4)
            goto bad;
        for (int c = 0; c < f->colours; c++, p += 3)
            f->palette[c] = (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
        f->length = u32(p);
        p += 4;
        if ((uint64_t)(end - p) < f->length)
            goto bad;
        f->data = p;
        p += f->length;
        if (f->delay < 20)
            f->delay = 20;
    }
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

int launch_anim_decode(LaunchAnim *anim, int frame)
{
    if (!anim || frame < 0 || frame >= anim->count)
        return -1;
    if (anim->decoded == frame)
        return 0;
    const AnimFrame *f = &anim->frames[frame];
    uLongf size = (uLongf)anim->width * anim->height;
    uLongf want = size;
    if (uncompress(anim->pixels, &size, f->data, f->length) != Z_OK || size != want) {
        anim->decoded = -1;
        return -1;
    }
    /* Indices past the palette show the backdrop, never stray memory. */
    for (uLongf i = 0; i < size; i++)
        if (anim->pixels[i] >= f->colours)
            anim->pixels[i] = 0;
    anim->decoded = frame;
    return 0;
}

uint32_t launch_anim_pixel(const LaunchAnim *anim, int x, int y)
{
    x -= anim->left;
    y -= anim->top;
    if (anim->decoded < 0 || x < 0 || y < 0 || x >= anim->width || y >= anim->height)
        return anim->backdrop;
    return anim->frames[anim->decoded].palette[anim->pixels[y * anim->width + x]];
}
