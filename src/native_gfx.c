/* playdate->graphics for native games: bitmaps, tables, fonts, the
 * drawing context stack, shapes, text and the frame buffer.
 *
 * Everything the game can read back (bitmap pixels and masks, the frame
 * buffer, patterns) lives in guest memory; host structs only describe it.
 * Pixels are 1 bit, MSB first, 1 = white, like the Playdate's own. */
#define _GNU_SOURCE

#include "native_api.h"
#include "native_lua.h"
#include "video.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { KIND_BITMAP = 1, KIND_TABLE, KIND_FONT, KIND_TILEMAP, KIND_VIDEO };
enum { COLOR_BLACK, COLOR_WHITE, COLOR_CLEAR, COLOR_XOR };
enum { MAX_CONTEXTS = 32, PATTERN_RING = 64 };

typedef struct {
    Image img;              /* bitmap/mask point into guest memory */
    uint32_t data, mask;    /* guest addresses */
    int borrowed;           /* data belongs to someone else */
    uint32_t handle;
} Bitmap;

typedef struct {
    int count, width, height, columns;
    uint32_t *cells;        /* bitmap handles */
} Table;

typedef struct {
    FontData data;
    uint8_t *owned;
} NFont;

typedef struct {
    int width, height;
    uint16_t *tiles;
    uint32_t table;
} NTilemap;

typedef struct {
    uint32_t target;        /* bitmap handle, 0 = the frame buffer */
    int mode, ox, oy;
    int clip_x, clip_y, clip_w, clip_h;   /* target coordinates; w < 0 = none */
    uint32_t font;
    int tracking, leading, cap;
    uint32_t stencil;
    int stencil_tile;
} Context;

static struct {
    uint32_t frame, display, display_bitmap;
    Context stack[MAX_CONTEXTS];
    int top;
    int background;
    uint32_t patterns[PATTERN_RING];
    int next_pattern;
    NFont system;
} S;

#define CTX (S.stack[S.top])

/* ---- bitmaps ---------------------------------------------------------- */
static Bitmap *bitmap_of(uint32_t handle) { return nobj_get(handle, KIND_BITMAP); }

Image *native_bitmap(uint32_t handle)
{
    Bitmap *b = bitmap_of(handle);
    return b ? &b->img : NULL;
}

static int row_bytes(int width) { return ((width + 31) / 32) * 4; }

static int ensure_mask(Bitmap *b)
{
    if (b->img.mask)
        return 0;
    size_t bytes = (size_t)b->img.rowbytes * (size_t)b->img.height;
    b->mask = native_alloc(nat, bytes ? bytes : 1);
    uint8_t *m = b->mask ? native_host(nat, b->mask, bytes) : NULL;
    if (!m)
        return -1;
    memset(m, 0xff, bytes);
    b->img.mask = m;
    return 0;
}

static Bitmap *bitmap_new(int width, int height)
{
    if (width < 0 || height < 0 || width > 4096 || height > 4096)
        return NULL;
    Bitmap *b = calloc(1, sizeof *b);
    if (!b)
        return NULL;
    int rowbytes = row_bytes(width);
    size_t bytes = (size_t)rowbytes * (size_t)height;
    b->data = native_alloc(nat, bytes ? bytes : 1);
    b->img.bitmap = b->data ? native_host(nat, b->data, bytes ? bytes : 1) : NULL;
    b->handle = b->img.bitmap ? nobj_new(KIND_BITMAP, b) : 0;
    if (!b->handle) {
        native_free(nat, b->data);
        free(b);
        return NULL;
    }
    b->img.width = b->img.bw = width;
    b->img.height = b->img.bh = height;
    b->img.rowbytes = rowbytes;
    memset(b->img.bitmap, 0xff, bytes);
    return b;
}

static void bitmap_destroy(Bitmap *b)
{
    if (!b)
        return;
    nobj_free(b->handle, KIND_BITMAP);
    if (!b->borrowed) {
        native_free(nat, b->data);
        native_free(nat, b->mask);
    }
    free(b);
}

/* A guest bitmap with the same pixels as a host image (untrimmed). */
static Bitmap *bitmap_from_image(const Image *img)
{
    Bitmap *b = bitmap_new(img->width, img->height);
    if (!b)
        return NULL;
    int trimmed = img->bw != img->width || img->bh != img->height || img->xoff || img->yoff;
    if ((img->mask || trimmed) && ensure_mask(b) != 0) {
        bitmap_destroy(b);
        return NULL;
    }
    for (int y = 0; y < img->height; y++)
        for (int x = 0; x < img->width; x++) {
            int sx = x - img->xoff, sy = y - img->yoff, value = -1;
            if (sx >= 0 && sy >= 0 && sx < img->bw && sy < img->bh &&
                (!img->mask || ((img->mask[sy * img->rowbytes + sx / 8] >> (7 - sx % 8)) & 1))) {
                value = (img->bitmap[sy * img->rowbytes + sx / 8] >> (7 - sx % 8)) & 1;
                if (img->inverted)
                    value = !value;
            }
            uint8_t bit = (uint8_t)(0x80u >> (x % 8));
            size_t at = (size_t)y * b->img.rowbytes + x / 8;
            if (value < 0) {
                b->img.mask[at] &= (uint8_t)~bit;
                b->img.bitmap[at] &= (uint8_t)~bit;
            } else {
                if (value)
                    b->img.bitmap[at] |= bit;
                else
                    b->img.bitmap[at] &= (uint8_t)~bit;
            }
        }
    return b;
}

static Bitmap *bitmap_copy(const Bitmap *src)
{
    Bitmap *b = bitmap_new(src->img.width, src->img.height);
    if (!b)
        return NULL;
    size_t bytes = (size_t)src->img.rowbytes * (size_t)src->img.height;
    memcpy(b->img.bitmap, src->img.bitmap, bytes);
    if (src->img.mask) {
        if (ensure_mask(b) != 0) {
            bitmap_destroy(b);
            return NULL;
        }
        memcpy(b->img.mask, src->img.mask, bytes);
    }
    return b;
}

uint32_t native_bitmap_new(int width, int height, int color, int with_mask)
{
    Bitmap *b = bitmap_new(width, height);
    if (!b)
        return 0;
    if (with_mask)
        ensure_mask(b);
    (void)color;
    return b->handle;
}

void native_bitmap_free(uint32_t handle) { bitmap_destroy(bitmap_of(handle)); }

/* Set *outerr (a guest const char **) to a guest copy of message. */
static void set_out_error(uint32_t outerr, const char *message)
{
    uint32_t *p = outerr ? native_host(nat, outerr, 4) : NULL;
    if (!p)
        return;
    static uint32_t last;
    if (last)
        native_free(nat, last);
    last = message ? native_strdup(nat, message) : 0;
    *p = last;
}

/* Strip an image extension the source asset had (pdc compiles foo.png
 * to foo.pdi; games may still ask for "foo.png"). */
static void asset_name(const char *path, char *out, size_t size)
{
    snprintf(out, size, "%s", path ? path : "");
    char *dot = strrchr(out, '.');
    char *slash = strrchr(out, '/');
    if (dot && (!slash || dot > slash) &&
        (!strcmp(dot, ".png") || !strcmp(dot, ".gif") || !strcmp(dot, ".pdi") || !strcmp(dot, ".pdt")))
        *dot = '\0';
}

static Bitmap *load_bitmap(const char *path, uint32_t outerr)
{
    char name[512];
    Image *img = NULL;
    char full[1200];
    asset_name(path, name, sizeof name);
    if (image_resolve_path(name, ".pdi", full, sizeof full) != 0 || image_load_file(full, &img) != 0) {
        char message[600];
        snprintf(message, sizeof message, "could not load image %s", path ? path : "");
        fprintf(stderr, "native: %s\n", message);
        set_out_error(outerr, message);
        return NULL;
    }
    Bitmap *b = bitmap_from_image(img);
    image_free(img);
    if (!b)
        set_out_error(outerr, "out of memory");
    else
        set_out_error(outerr, NULL);
    return b;
}

/* ---- the drawing surface ------------------------------------------------ */
uint8_t *native_gfx_frame(void)
{
    return S.frame ? native_host(nat, S.frame, LCD_ROWS * LCD_ROWSIZE) : NULL;
}

static int surface(uint32_t target, DrawTarget *t)
{
    memset(t, 0, sizeof *t);
    Bitmap *b = target ? bitmap_of(target) : NULL;
    if (b) {
        t->bits = b->img.bitmap;
        t->mask = b->img.mask;
        t->width = b->img.width;
        t->height = b->img.height;
        t->stride = b->img.rowbytes;
    } else {
        native_lua_touch_frame();
        t->bits = native_gfx_frame();
        t->width = LCD_COLUMNS;
        t->height = LCD_ROWS;
        t->stride = LCD_ROWSIZE;
    }
    t->packed = 1;
    return t->bits ? 0 : -1;
}

static int stencil_allows(int x, int y)
{
    Bitmap *s = CTX.stencil ? bitmap_of(CTX.stencil) : NULL;
    if (!s)
        return 1;
    if (CTX.stencil_tile) {
        x %= s->img.width;
        y %= s->img.height;
        if (x < 0) x += s->img.width;
        if (y < 0) y += s->img.height;
    } else if (x < 0 || y < 0 || x >= s->img.width || y >= s->img.height) {
        return 0;
    }
    size_t at = (size_t)y * s->img.rowbytes + x / 8;
    uint8_t bit = (uint8_t)(0x80u >> (x % 8));
    if (s->img.mask && !(s->img.mask[at] & bit))
        return 0;
    return (s->img.bitmap[at] & bit) != 0;
}

/* Paint one pixel in target coordinates with an LCDColor. */
typedef struct {
    DrawTarget t;
    Bitmap *bitmap;         /* the target bitmap, NULL for the screen */
    uint32_t color;
    const uint8_t *pattern; /* 16 bytes, or NULL */
    int cx0, cy0, cx1, cy1; /* clip, inclusive-exclusive */
} Painter;

static int painter(Painter *p, uint32_t color)
{
    memset(p, 0, sizeof *p);
    if (surface(CTX.target, &p->t) != 0)
        return -1;
    p->bitmap = CTX.target ? bitmap_of(CTX.target) : NULL;
    p->color = color;
    if (color > COLOR_XOR)
        p->pattern = native_host(nat, color, 16);
    p->cx0 = 0;
    p->cy0 = 0;
    p->cx1 = p->t.width;
    p->cy1 = p->t.height;
    if (CTX.clip_w >= 0) {
        if (CTX.clip_x > p->cx0) p->cx0 = CTX.clip_x;
        if (CTX.clip_y > p->cy0) p->cy0 = CTX.clip_y;
        if (CTX.clip_x + CTX.clip_w < p->cx1) p->cx1 = CTX.clip_x + CTX.clip_w;
        if (CTX.clip_y + CTX.clip_h < p->cy1) p->cy1 = CTX.clip_y + CTX.clip_h;
    }
    return 0;
}

static void paint(Painter *p, int x, int y)
{
    if (x < p->cx0 || y < p->cy0 || x >= p->cx1 || y >= p->cy1)
        return;
    if (CTX.stencil && !stencil_allows(x, y))
        return;
    size_t at = (size_t)y * p->t.stride + x / 8;
    uint8_t bit = (uint8_t)(0x80u >> (x % 8));
    int value;
    if (p->pattern) {
        if (!(p->pattern[8 + (y & 7)] & (0x80u >> (x & 7))))
            return;
        value = (p->pattern[y & 7] >> (7 - (x & 7))) & 1;
    } else if (p->color == COLOR_XOR) {
        value = !(p->t.bits[at] & bit);
    } else if (p->color == COLOR_CLEAR) {
        if (!p->bitmap)
            return;
        if (!p->t.mask) {
            if (ensure_mask(p->bitmap) != 0)
                return;
            p->t.mask = p->bitmap->img.mask;
        }
        p->t.mask[at] &= (uint8_t)~bit;
        return;
    } else {
        value = p->color == COLOR_WHITE;
    }
    if (p->t.mask)
        p->t.mask[at] |= bit;
    if (value)
        p->t.bits[at] |= bit;
    else
        p->t.bits[at] &= (uint8_t)~bit;
}

static void span(Painter *p, int x0, int x1, int y)
{
    if (y < p->cy0 || y >= p->cy1)
        return;
    if (x0 < p->cx0) x0 = p->cx0;
    if (x1 > p->cx1) x1 = p->cx1;
    if (x0 >= x1)
        return;
    /* Fast path: solid black/white, no stencil, no mask. */
    if (!p->pattern && p->color <= COLOR_WHITE && !CTX.stencil && !p->t.mask) {
        uint8_t *row = p->t.bits + (size_t)y * p->t.stride;
        int x = x0;
        for (; x < x1 && (x & 7); x++)
            paint(p, x, y);
        for (; x + 8 <= x1; x += 8)
            row[x / 8] = p->color == COLOR_WHITE ? 0xff : 0x00;
        for (; x < x1; x++)
            paint(p, x, y);
        return;
    }
    for (int x = x0; x < x1; x++)
        paint(p, x, y);
}

static void fill_rect(Painter *p, int x, int y, int w, int h)
{
    if (w < 0) { x += w; w = -w; }
    if (h < 0) { y += h; h = -h; }
    for (int row = y; row < y + h; row++)
        span(p, x, x + w, row);
}

/* ---- shapes ------------------------------------------------------------ */
static void thin_line(Painter *p, int x0, int y0, int x1, int y1)
{
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (int guard = 0; guard < 100000; guard++) {
        paint(p, x0, y0);
        if (x0 == x1 && y0 == y1)
            break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

/* Scanline polygon fill; points as doubles, nonzero or even-odd rule. */
static void fill_poly(Painter *p, const double *xs, const double *ys, int n, int nonzero)
{
    if (n < 3)
        return;
    double miny = ys[0], maxy = ys[0];
    for (int i = 1; i < n; i++) {
        if (ys[i] < miny) miny = ys[i];
        if (ys[i] > maxy) maxy = ys[i];
    }
    int y0 = (int)floor(miny), y1 = (int)ceil(maxy);
    if (y0 < p->cy0) y0 = p->cy0;
    if (y1 > p->cy1) y1 = p->cy1;
    double hits[64];
    int dirs[64];
    for (int y = y0; y < y1; y++) {
        double sy = y + 0.5;
        int count = 0;
        for (int i = 0; i < n && count < 64; i++) {
            int j = (i + 1) % n;
            double ay = ys[i], by = ys[j];
            if ((ay <= sy && by > sy) || (by <= sy && ay > sy)) {
                hits[count] = xs[i] + (sy - ay) * (xs[j] - xs[i]) / (by - ay);
                dirs[count++] = by > ay ? 1 : -1;
            }
        }
        /* Sort crossings by x (insertion sort, few points). */
        for (int a = 1; a < count; a++)
            for (int b = a; b > 0 && hits[b] < hits[b - 1]; b--) {
                double th = hits[b]; hits[b] = hits[b - 1]; hits[b - 1] = th;
                int td = dirs[b]; dirs[b] = dirs[b - 1]; dirs[b - 1] = td;
            }
        int winding = 0;
        for (int k = 0; k + 1 < count + 1 && k < count; k++) {
            winding += nonzero ? dirs[k] : 1;
            int inside = nonzero ? winding != 0 : (winding & 1);
            if (inside && k + 1 < count)
                span(p, (int)ceil(hits[k] - 0.5), (int)ceil(hits[k + 1] - 0.5), y);
        }
    }
}

static void fill_circle(Painter *p, double cx, double cy, double r)
{
    for (int y = (int)floor(cy - r); y <= (int)ceil(cy + r); y++) {
        double dy = y + 0.5 - cy;
        if (dy * dy > r * r)
            continue;
        double dx = sqrt(r * r - dy * dy);
        span(p, (int)ceil(cx - dx - 0.5), (int)ceil(cx + dx - 0.5), y);
    }
}

static void wide_line(Painter *p, int x0, int y0, int x1, int y1, int width)
{
    if (width <= 1) {
        thin_line(p, x0, y0, x1, y1);
        return;
    }
    double ax = x0 + 0.5, ay = y0 + 0.5, bx = x1 + 0.5, by = y1 + 0.5;
    double dx = bx - ax, dy = by - ay, len = sqrt(dx * dx + dy * dy);
    double half = width / 2.0;
    if (len < 1e-9) {
        if (CTX.cap == 2)
            fill_circle(p, ax, ay, half);
        else
            fill_rect(p, (int)floor(ax - half), (int)floor(ay - half), width, width);
        return;
    }
    double ux = dx / len, uy = dy / len, nx = -uy * half, ny = ux * half;
    if (CTX.cap == 1) {     /* square: extend by half the width */
        ax -= ux * half; ay -= uy * half;
        bx += ux * half; by += uy * half;
    }
    double xs[4] = {ax + nx, bx + nx, bx - nx, ax - nx};
    double ys[4] = {ay + ny, by + ny, by - ny, ay - ny};
    fill_poly(p, xs, ys, 4, 1);
    if (CTX.cap == 2) {
        fill_circle(p, ax, ay, half);
        fill_circle(p, bx, by, half);
    }
}

/* Angle test for ellipse arcs: 0 degrees is up, clockwise. */
static int in_arc(double dx, double dy, double start, double end)
{
    if (start == end)
        return 1;
    double a = atan2(dx, -dy) * 180.0 / M_PI;
    if (a < 0)
        a += 360.0;
    start = fmod(start, 360.0);
    if (start < 0) start += 360.0;
    end = fmod(end, 360.0);
    if (end < 0) end += 360.0;
    if (start < end)
        return a >= start && a <= end;
    return a >= start || a <= end;
}

static void ellipse(Painter *p, int x, int y, int w, int h, int line, double start, double end, int fill)
{
    if (w < 0) { x += w; w = -w; }
    if (h < 0) { y += h; h = -h; }
    if (w == 0 || h == 0)
        return;
    double rx = w / 2.0, ry = h / 2.0, cx = x + rx, cy = y + ry;
    double irx = rx - line, iry = ry - line;
    for (int py = y; py < y + h; py++) {
        if (py < p->cy0 || py >= p->cy1)
            continue;
        double dy = py + 0.5 - cy;
        for (int px = x; px < x + w; px++) {
            double dx = px + 0.5 - cx;
            if ((dx * dx) / (rx * rx) + (dy * dy) / (ry * ry) > 1.0)
                continue;
            if (!fill && irx > 0 && iry > 0 &&
                (dx * dx) / (irx * irx) + (dy * dy) / (iry * iry) < 1.0)
                continue;
            if (!in_arc(dx, dy, start, end))
                continue;
            paint(p, px, py);
        }
    }
}

static void round_rect(Painter *p, int x, int y, int w, int h, int r, int line, int fill)
{
    if (w < 0) { x += w; w = -w; }
    if (h < 0) { y += h; h = -h; }
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    if (r < 0) r = 0;
    for (int py = y; py < y + h; py++) {
        if (py < p->cy0 || py >= p->cy1)
            continue;
        for (int px = x; px < x + w; px++) {
            /* Distance outside the rounded rect's inner rect corner. */
            double qx = px + 0.5, qy = py + 0.5;
            double ex = qx < x + r ? x + r - qx : qx > x + w - r ? qx - (x + w - r) : 0;
            double ey = qy < y + r ? y + r - qy : qy > y + h - r ? qy - (y + h - r) : 0;
            double d = sqrt(ex * ex + ey * ey);
            if (r > 0 ? d > r : 0)
                continue;
            if (!fill) {
                int inner = px >= x + line && px < x + w - line && py >= y + line && py < y + h - line;
                if (r > line) {
                    if (ex > 0 && ey > 0)
                        inner = d <= r - line;
                }
                if (inner)
                    continue;
            }
            paint(p, px, py);
        }
    }
}

/* ---- bitmap drawing ------------------------------------------------------ */
static void blit_args(DrawTarget *t, int *cx, int *cy, int *cw, int *ch)
{
    surface(CTX.target, t);
    *cx = CTX.clip_x;
    *cy = CTX.clip_y;
    *cw = CTX.clip_w;
    *ch = CTX.clip_h;
}

/* Fast copy for unmasked, uninverted bitmaps in copy mode. */
static int fast_blit(DrawTarget *t, const Image *img, int x, int y, int flip, int mode,
                     int cx, int cy, int cw, int ch)
{
    if (mode != 0 || flip || img->mask || img->inverted || t->mask || CTX.stencil ||
        img->bw != img->width || img->bh != img->height || img->xoff || img->yoff)
        return 0;
    int x0 = x, y0 = y, x1 = x + img->width, y1 = y + img->height;
    int lx = 0, ly = 0, hx = t->width, hy = t->height;
    if (cw >= 0) {
        if (cx > lx) lx = cx;
        if (cy > ly) ly = cy;
        if (cx + cw < hx) hx = cx + cw;
        if (cy + ch < hy) hy = cy + ch;
    }
    if (x0 < lx) x0 = lx;
    if (y0 < ly) y0 = ly;
    if (x1 > hx) x1 = hx;
    if (y1 > hy) y1 = hy;
    for (int dy = y0; dy < y1; dy++) {
        const uint8_t *src = img->bitmap + (size_t)(dy - y) * img->rowbytes;
        uint8_t *dst = t->bits + (size_t)dy * t->stride;
        int sx = x0 - x;
        int dx = x0;
        /* Byte-aligned middle when source and destination share phase. */
        if (((sx ^ dx) & 7) == 0) {
            for (; dx < x1 && (dx & 7); dx++, sx++) {
                uint8_t bit = (uint8_t)(0x80u >> (dx & 7));
                if (src[sx / 8] & (0x80u >> (sx & 7))) dst[dx / 8] |= bit;
                else dst[dx / 8] &= (uint8_t)~bit;
            }
            int bytes = (x1 - dx) / 8;
            if (bytes > 0) {
                memcpy(dst + dx / 8, src + sx / 8, (size_t)bytes);
                dx += bytes * 8;
                sx += bytes * 8;
            }
        }
        for (; dx < x1; dx++, sx++) {
            uint8_t bit = (uint8_t)(0x80u >> (dx & 7));
            if (src[sx / 8] & (0x80u >> (sx & 7))) dst[dx / 8] |= bit;
            else dst[dx / 8] &= (uint8_t)~bit;
        }
    }
    return 1;
}

void native_gfx_draw_bitmap(uint32_t handle, int x, int y, int flip)
{
    Bitmap *b = bitmap_of(handle);
    if (!b)
        return;
    DrawTarget t;
    int cx, cy, cw, ch;
    blit_args(&t, &cx, &cy, &cw, &ch);
    if (!t.bits)
        return;
    x += CTX.ox;
    y += CTX.oy;
    if (fast_blit(&t, &b->img, x, y, flip, CTX.mode, cx, cy, cw, ch))
        return;
    image_blit(&t, &b->img, x, y, flip, CTX.mode, 0, 0, 1, cx, cy, cw, ch);
    /* A target bitmap with a mask: image_blit marks the pixels opaque. */
}

void native_gfx_set_draw_mode(int mode) { CTX.mode = mode & 7; }
int native_gfx_draw_mode(void) { return CTX.mode; }

/* ---- text ---------------------------------------------------------------- */
static const FontData *font_data(uint32_t handle)
{
    NFont *f = handle ? nobj_get(handle, KIND_FONT) : NULL;
    return f ? &f->data : &S.system.data;
}

/* The game's text (len characters in the given encoding) as UTF-8. */
static char *text_utf8(uint32_t text, uint32_t len, int encoding)
{
    size_t cap = (size_t)len * 4 + 1;
    if (len > 65536)
        return NULL;
    char *out = malloc(cap);
    if (!out)
        return NULL;
    size_t o = 0;
    if (encoding == 2) {
        const uint8_t *p = native_host(nat, text, (size_t)len * 2);
        for (uint32_t i = 0; p && i < len; i++) {
            unsigned cp = p[2 * i] | p[2 * i + 1] << 8;
            if (!cp)
                break;
            if (cp < 0x80) {
                out[o++] = (char)cp;
            } else if (cp < 0x800) {
                out[o++] = (char)(0xc0 | cp >> 6);
                out[o++] = (char)(0x80 | (cp & 63));
            } else {
                out[o++] = (char)(0xe0 | cp >> 12);
                out[o++] = (char)(0x80 | ((cp >> 6) & 63));
                out[o++] = (char)(0x80 | (cp & 63));
            }
        }
    } else {
        const char *s = native_string(nat, text);
        const unsigned char *u = (const unsigned char *)(s ? s : "");
        /* len counts characters; stop at NUL either way. */
        for (uint32_t i = 0; *u && i < len; i++) {
            if (encoding == 0) {
                out[o++] = (char)(*u++ & 0x7f);
                continue;
            }
            const unsigned char *start = u;
            font_utf8_next(&u);
            while (start < u && o + 1 < cap)
                out[o++] = (char)*start++;
        }
    }
    out[o] = '\0';
    return out;
}

static int text_draw(const FontData *base, const char *s, int x, int y, int draw, int *height)
{
    FontData f = *base;
    f.tracking = CTX.tracking;
    f.leading = CTX.leading;
    if (!draw)
        return font_data_text(&f, s, 0, 0, NULL, 0, 0, 0, 0, 0, -1, -1, height);
    DrawTarget t;
    int cx, cy, cw, ch;
    blit_args(&t, &cx, &cy, &cw, &ch);
    if (!t.bits)
        return 0;
    return font_data_text(&f, s, x + CTX.ox, y + CTX.oy, &t, CTX.mode, 0, 0, cx, cy, cw, ch, height);
}

void native_gfx_text(const char *text, int x, int y)
{
    text_draw(&S.system.data, text, x, y, 1, NULL);
}

void native_gfx_fps(int x, int y, float fps)
{
    char text[16];
    snprintf(text, sizeof text, "%d", (int)(fps + 0.5f));
    Context saved = CTX;
    CTX.target = 0;
    CTX.ox = CTX.oy = 0;
    CTX.clip_w = -1;
    CTX.stencil = 0;
    CTX.mode = 0;
    CTX.tracking = CTX.leading = 0;
    int h;
    int w = text_draw(&S.system.data, text, 0, 0, 0, &h);
    Painter p;
    if (painter(&p, COLOR_WHITE) == 0)
        fill_rect(&p, x, y, w + 4, h + 2);
    text_draw(&S.system.data, text, x + 2, y + 1, 1, NULL);
    CTX = saved;
}

/* Width of the first `bytes` bytes of s. */
static int measure(const FontData *f, const char *s, size_t bytes)
{
    char buf[1024];
    if (bytes >= sizeof buf)
        bytes = sizeof buf - 1;
    memcpy(buf, s, bytes);
    buf[bytes] = '\0';
    return text_draw(f, buf, 0, 0, 0, NULL);
}

/* Break text into lines no wider than width. Calls emit(line, bytes)
 * for each; returns the line count. wrap: 0 clip, 1 character, 2 word. */
static int wrap_lines(const FontData *f, const char *s, int width, int wrap,
                      void (*emit)(void *ctx, const char *line, size_t bytes), void *ctx)
{
    int lines = 0;
    while (*s) {
        const char *nl = strchr(s, '\n');
        size_t para = nl ? (size_t)(nl - s) : strlen(s);
        const char *p = s, *end = s + para;
        if (p == end) {
            if (emit) emit(ctx, p, 0);
            lines++;
        }
        while (p < end) {
            size_t take = (size_t)(end - p);
            if (wrap != 0 && measure(f, p, take) > width) {
                /* Longest prefix that fits, by whole characters. */
                const unsigned char *u = (const unsigned char *)p, *fit = u;
                while ((const char *)u < end) {
                    const unsigned char *next = u;
                    font_utf8_next(&next);
                    if (measure(f, p, (size_t)((const char *)next - p)) > width)
                        break;
                    u = next;
                    fit = u;
                }
                take = (size_t)((const char *)fit - p);
                if (wrap == 2) {
                    size_t space = take;
                    while (space > 0 && p[space] != ' ' && p[space - 1] != ' ')
                        space--;
                    if (space > 0)
                        take = space;
                }
                if (take == 0) {
                    const unsigned char *next = (const unsigned char *)p;
                    font_utf8_next(&next);
                    take = (size_t)((const char *)next - p);
                }
            }
            size_t shown = take;
            while (wrap == 2 && shown > 0 && p[shown - 1] == ' ')
                shown--;
            if (emit) emit(ctx, p, shown);
            lines++;
            p += take;
            while (wrap == 2 && p < end && *p == ' ')
                p++;
        }
        s = nl ? nl + 1 : end;
        if (nl && !*s) {
            if (emit) emit(ctx, s, 0);
            lines++;
        }
    }
    return lines;
}

typedef struct {
    const FontData *font;
    int x, y, width, align, line_height, row;
} RectText;

static void emit_rect_line(void *ctx, const char *line, size_t bytes)
{
    RectText *r = ctx;
    char buf[1024];
    if (bytes >= sizeof buf)
        bytes = sizeof buf - 1;
    memcpy(buf, line, bytes);
    buf[bytes] = '\0';
    int w = text_draw(r->font, buf, 0, 0, 0, NULL);
    int x = r->x;
    if (r->align == 1)
        x += (r->width - w) / 2;
    else if (r->align == 2)
        x += r->width - w;
    text_draw(r->font, buf, x, r->y + r->row * r->line_height, 1, NULL);
    r->row++;
}

/* ---- API handlers ------------------------------------------------------------ */
static void g_nothing(NativeCall *c) { (void)c; }

static void g_clear(NativeCall *c)
{
    Painter p;
    if (painter(&p, arg_u(c, 0)) != 0)
        return;
    p.cx0 = p.cy0 = 0;
    p.cx1 = p.t.width;
    p.cy1 = p.t.height;
    uint32_t stencil = CTX.stencil;
    CTX.stencil = 0;
    fill_rect(&p, 0, 0, p.t.width, p.t.height);
    CTX.stencil = stencil;
}

static void g_set_background(NativeCall *c) { S.background = arg_i(c, 0); }

static void g_set_stencil(NativeCall *c)
{
    CTX.stencil = arg_p(c, 0);
    CTX.stencil_tile = 0;
}

static void g_set_stencil_image(NativeCall *c)
{
    CTX.stencil = arg_p(c, 0);
    CTX.stencil_tile = arg_i(c, 1);
}

static void g_set_draw_mode(NativeCall *c)
{
    ret_i(c, CTX.mode);
    CTX.mode = arg_i(c, 0) & 7;
}

static void g_set_draw_offset(NativeCall *c)
{
    CTX.ox = arg_i(c, 0);
    CTX.oy = arg_i(c, 1);
}

static void g_set_clip_rect(NativeCall *c)
{
    CTX.clip_x = arg_i(c, 0) + CTX.ox;
    CTX.clip_y = arg_i(c, 1) + CTX.oy;
    CTX.clip_w = arg_i(c, 2) < 0 ? 0 : arg_i(c, 2);
    CTX.clip_h = arg_i(c, 3) < 0 ? 0 : arg_i(c, 3);
}

static void g_set_screen_clip_rect(NativeCall *c)
{
    CTX.clip_x = arg_i(c, 0);
    CTX.clip_y = arg_i(c, 1);
    CTX.clip_w = arg_i(c, 2) < 0 ? 0 : arg_i(c, 2);
    CTX.clip_h = arg_i(c, 3) < 0 ? 0 : arg_i(c, 3);
}

static void g_clear_clip_rect(NativeCall *c)
{
    (void)c;
    CTX.clip_w = CTX.clip_h = -1;
}

static void g_set_line_cap(NativeCall *c) { CTX.cap = arg_i(c, 0); }
static void g_set_font(NativeCall *c) { CTX.font = arg_p(c, 0); }
static void g_set_tracking(NativeCall *c) { CTX.tracking = arg_i(c, 0); }
static void g_get_tracking(NativeCall *c) { ret_i(c, CTX.tracking); }
static void g_set_leading(NativeCall *c) { CTX.leading = arg_i(c, 0); }

static void context_reset(Context *ctx, uint32_t target)
{
    memset(ctx, 0, sizeof *ctx);
    ctx->target = target;
    ctx->clip_w = ctx->clip_h = -1;
}

static void g_push_context(NativeCall *c)
{
    if (S.top + 1 >= MAX_CONTEXTS)
        return;
    Context next = CTX;
    uint32_t target = arg_p(c, 0);
    next.target = target && bitmap_of(target) ? target : 0;
    if (next.target != CTX.target) {
        next.clip_w = next.clip_h = -1;
        next.ox = next.oy = 0;
        next.stencil = 0;
    }
    S.stack[++S.top] = next;
}

static void g_pop_context(NativeCall *c)
{
    (void)c;
    if (S.top > 0)
        S.top--;
}

static void g_draw_bitmap(NativeCall *c)
{
    native_gfx_draw_bitmap(arg_p(c, 0), arg_i(c, 1), arg_i(c, 2), arg_i(c, 3));
}

static void g_tile_bitmap(NativeCall *c)
{
    Bitmap *b = bitmap_of(arg_p(c, 0));
    if (!b || b->img.width <= 0 || b->img.height <= 0)
        return;
    int x = arg_i(c, 1), y = arg_i(c, 2), w = arg_i(c, 3), h = arg_i(c, 4), flip = arg_i(c, 5);
    Context saved = CTX;
    /* Clip to the tiled rect (target coordinates) as well. */
    int rx = x + CTX.ox, ry = y + CTX.oy;
    int x0 = rx, y0 = ry, x1 = rx + w, y1 = ry + h;
    if (CTX.clip_w >= 0) {
        if (CTX.clip_x > x0) x0 = CTX.clip_x;
        if (CTX.clip_y > y0) y0 = CTX.clip_y;
        if (CTX.clip_x + CTX.clip_w < x1) x1 = CTX.clip_x + CTX.clip_w;
        if (CTX.clip_y + CTX.clip_h < y1) y1 = CTX.clip_y + CTX.clip_h;
    }
    CTX.clip_x = x0;
    CTX.clip_y = y0;
    CTX.clip_w = x1 > x0 ? x1 - x0 : 0;
    CTX.clip_h = y1 > y0 ? y1 - y0 : 0;
    for (int ty = y; ty < y + h; ty += b->img.height)
        for (int tx = x; tx < x + w; tx += b->img.width)
            native_gfx_draw_bitmap(b->handle, tx, ty, flip);
    CTX = saved;
}

static void g_draw_line(NativeCall *c)
{
    Painter p;
    if (painter(&p, arg_u(c, 5)) != 0)
        return;
    wide_line(&p, arg_i(c, 0) + CTX.ox, arg_i(c, 1) + CTX.oy,
              arg_i(c, 2) + CTX.ox, arg_i(c, 3) + CTX.oy, arg_i(c, 4));
}

static void g_fill_triangle(NativeCall *c)
{
    Painter p;
    if (painter(&p, arg_u(c, 6)) != 0)
        return;
    double xs[3], ys[3];
    for (int i = 0; i < 3; i++) {
        xs[i] = arg_i(c, 2 * i) + CTX.ox + 0.5;
        ys[i] = arg_i(c, 2 * i + 1) + CTX.oy + 0.5;
    }
    fill_poly(&p, xs, ys, 3, 1);
}

static void g_draw_rect(NativeCall *c)
{
    Painter p;
    if (painter(&p, arg_u(c, 4)) != 0)
        return;
    int x = arg_i(c, 0) + CTX.ox, y = arg_i(c, 1) + CTX.oy, w = arg_i(c, 2), h = arg_i(c, 3);
    if (w < 0) { x += w; w = -w; }
    if (h < 0) { y += h; h = -h; }
    if (w <= 0 || h <= 0)
        return;
    span(&p, x, x + w, y);
    if (h > 1)
        span(&p, x, x + w, y + h - 1);
    for (int row = y + 1; row < y + h - 1; row++) {
        paint(&p, x, row);
        if (w > 1)
            paint(&p, x + w - 1, row);
    }
}

static void g_fill_rect(NativeCall *c)
{
    Painter p;
    if (painter(&p, arg_u(c, 4)) != 0)
        return;
    fill_rect(&p, arg_i(c, 0) + CTX.ox, arg_i(c, 1) + CTX.oy, arg_i(c, 2), arg_i(c, 3));
}

static void g_draw_ellipse(NativeCall *c)
{
    Painter p;
    if (painter(&p, arg_u(c, 7)) != 0)
        return;
    int line = arg_i(c, 4);
    ellipse(&p, arg_i(c, 0) + CTX.ox, arg_i(c, 1) + CTX.oy, arg_i(c, 2), arg_i(c, 3),
            line < 1 ? 1 : line, arg_f(c, 5), arg_f(c, 6), 0);
}

static void g_fill_ellipse(NativeCall *c)
{
    Painter p;
    if (painter(&p, arg_u(c, 6)) != 0)
        return;
    ellipse(&p, arg_i(c, 0) + CTX.ox, arg_i(c, 1) + CTX.oy, arg_i(c, 2), arg_i(c, 3),
            0, arg_f(c, 4), arg_f(c, 5), 1);
}

static void g_draw_round_rect(NativeCall *c)
{
    Painter p;
    if (painter(&p, arg_u(c, 6)) != 0)
        return;
    int line = arg_i(c, 5);
    round_rect(&p, arg_i(c, 0) + CTX.ox, arg_i(c, 1) + CTX.oy, arg_i(c, 2), arg_i(c, 3),
               arg_i(c, 4), line < 1 ? 1 : line, 0);
}

static void g_fill_round_rect(NativeCall *c)
{
    Painter p;
    if (painter(&p, arg_u(c, 5)) != 0)
        return;
    round_rect(&p, arg_i(c, 0) + CTX.ox, arg_i(c, 1) + CTX.oy, arg_i(c, 2), arg_i(c, 3),
               arg_i(c, 4), 0, 1);
}

static void g_fill_polygon(NativeCall *c)
{
    int n = arg_i(c, 0);
    if (n < 3 || n > 1024)
        return;
    const int32_t *pts = native_host(c->native, arg_p(c, 1), 8u * (unsigned)n);
    Painter p;
    if (!pts || painter(&p, arg_u(c, 2)) != 0)
        return;
    double *xs = malloc(sizeof(double) * 2 * (size_t)n);
    if (!xs)
        return;
    double *ys = xs + n;
    for (int i = 0; i < n; i++) {
        xs[i] = pts[2 * i] + CTX.ox + 0.5;
        ys[i] = pts[2 * i + 1] + CTX.oy + 0.5;
    }
    fill_poly(&p, xs, ys, n, arg_i(c, 3) == 0);
    free(xs);
}

static void g_set_pixel(NativeCall *c)
{
    Painter p;
    if (painter(&p, arg_u(c, 2)) == 0)
        paint(&p, arg_i(c, 0) + CTX.ox, arg_i(c, 1) + CTX.oy);
}

static void g_draw_scaled_bitmap(NativeCall *c)
{
    Bitmap *b = bitmap_of(arg_p(c, 0));
    if (!b)
        return;
    DrawTarget t;
    int cx, cy, cw, ch;
    blit_args(&t, &cx, &cy, &cw, &ch);
    float xs = arg_f(c, 3), ys = arg_f(c, 4);
    int x = arg_i(c, 1) + CTX.ox, y = arg_i(c, 2) + CTX.oy;
    if (!t.bits || xs == 0 || ys == 0)
        return;
    int flip = (xs < 0 ? 1 : 0) | (ys < 0 ? 2 : 0);
    if (flip) {
        /* Negative scales flip about the draw point. */
        Bitmap *flipped = bitmap_new(b->img.width, b->img.height);
        if (!flipped)
            return;
        Context saved = CTX;
        context_reset(&CTX, flipped->handle);
        if (b->img.mask) ensure_mask(flipped);
        if (flipped->img.mask) memset(flipped->img.mask, 0, (size_t)flipped->img.rowbytes * flipped->img.height);
        native_gfx_draw_bitmap(b->handle, 0, 0, flip);
        CTX = saved;
        double ax = fabs(xs), ay = fabs(ys);
        int ox = xs < 0 ? x - (int)(b->img.width * ax) : x;
        int oy = ys < 0 ? y - (int)(b->img.height * ay) : y;
        image_blit_scaled(&t, &flipped->img, ox, oy, ax, ay, CTX.mode, 0, 0, 1, cx, cy, cw, ch);
        bitmap_destroy(flipped);
        return;
    }
    image_blit_scaled(&t, &b->img, x, y, xs, ys, CTX.mode, 0, 0, 1, cx, cy, cw, ch);
}

static void g_draw_rotated_bitmap(NativeCall *c)
{
    Bitmap *b = bitmap_of(arg_p(c, 0));
    if (!b)
        return;
    DrawTarget t;
    int cx, cy, cw, ch;
    blit_args(&t, &cx, &cy, &cw, &ch);
    if (!t.bits)
        return;
    double angle = arg_f(c, 3), ax = arg_f(c, 4), ay = arg_f(c, 5);
    double xs = arg_f(c, 6), ys = arg_f(c, 7);
    if (xs <= 0 || ys <= 0)
        return;
    /* image_blit_rotated centres the image on the point; move the centre
     * so the (ax, ay) anchor lands on (x, y) instead. */
    double vx = (0.5 - ax) * b->img.width * xs, vy = (0.5 - ay) * b->img.height * ys;
    double r = angle * M_PI / 180.0;
    double px = arg_i(c, 1) + CTX.ox + vx * cos(r) - vy * sin(r);
    double py = arg_i(c, 2) + CTX.oy + vx * sin(r) + vy * cos(r);
    image_blit_rotated(&t, &b->img, (int)lround(px), (int)lround(py), angle, xs, ys,
                       CTX.mode, 0, 0, 1, cx, cy, cw, ch);
}

static void g_draw_text(NativeCall *c)
{
    char *s = text_utf8(arg_p(c, 0), arg_u(c, 1), arg_i(c, 2));
    if (!s) {
        ret_i(c, 0);
        return;
    }
    ret_i(c, text_draw(font_data(CTX.font), s, arg_i(c, 3), arg_i(c, 4), 1, NULL));
    free(s);
}

static void g_new_bitmap(NativeCall *c)
{
    Bitmap *b = bitmap_new(arg_i(c, 0), arg_i(c, 1));
    if (!b) {
        ret_u(c, 0);
        return;
    }
    uint32_t color = arg_u(c, 2);
    if (color != COLOR_WHITE) {
        Context saved = CTX;
        context_reset(&CTX, b->handle);
        Painter p;
        if (painter(&p, color == COLOR_XOR ? COLOR_BLACK : color) == 0)
            fill_rect(&p, 0, 0, b->img.width, b->img.height);
        CTX = saved;
    }
    ret_u(c, b->handle);
}

static void g_free_bitmap(NativeCall *c) { bitmap_destroy(bitmap_of(arg_p(c, 0))); }

static void g_load_bitmap(NativeCall *c)
{
    Bitmap *b = load_bitmap(arg_s(c, 0), arg_p(c, 1));
    ret_u(c, b ? b->handle : 0);
}

static void g_copy_bitmap(NativeCall *c)
{
    Bitmap *src = bitmap_of(arg_p(c, 0));
    Bitmap *b = src ? bitmap_copy(src) : NULL;
    ret_u(c, b ? b->handle : 0);
}

/* Replace dst's pixels with src's (sizes may differ), keeping dst's handle. */
static void bitmap_take(Bitmap *dst, Bitmap *src)
{
    if (!dst->borrowed) {
        native_free(nat, dst->data);
        native_free(nat, dst->mask);
    }
    uint32_t handle = dst->handle;
    *dst = *src;
    dst->handle = handle;
    nobj_free(src->handle, KIND_BITMAP);
    free(src);
}

static void g_load_into_bitmap(NativeCall *c)
{
    Bitmap *dst = bitmap_of(arg_p(c, 1));
    Bitmap *b = dst ? load_bitmap(arg_s(c, 0), arg_p(c, 2)) : NULL;
    if (b)
        bitmap_take(dst, b);
}

static void put_word(uint32_t address, uint32_t value)
{
    uint32_t *p = address ? native_host(nat, address, 4) : NULL;
    if (p)
        *p = value;
}

static void g_get_bitmap_data(NativeCall *c)
{
    Bitmap *b = bitmap_of(arg_p(c, 0));
    if (!b)
        return;
    put_word(arg_p(c, 1), (uint32_t)b->img.width);
    put_word(arg_p(c, 2), (uint32_t)b->img.height);
    put_word(arg_p(c, 3), (uint32_t)b->img.rowbytes);
    put_word(arg_p(c, 4), b->img.mask ? b->mask : 0);
    put_word(arg_p(c, 5), b->data);
}

static void g_clear_bitmap(NativeCall *c)
{
    Bitmap *b = bitmap_of(arg_p(c, 0));
    if (!b)
        return;
    Context saved = CTX;
    context_reset(&CTX, b->handle);
    Painter p;
    if (painter(&p, arg_u(c, 1)) == 0)
        fill_rect(&p, 0, 0, b->img.width, b->img.height);
    CTX = saved;
}

static void g_rotated_bitmap(NativeCall *c)
{
    Bitmap *b = bitmap_of(arg_p(c, 0));
    Image *img = b ? image_rotated_copy(&b->img, arg_f(c, 1), arg_f(c, 2), arg_f(c, 3),
                                        b->img.width / 2.0, b->img.height / 2.0) : NULL;
    Bitmap *out = img ? bitmap_from_image(img) : NULL;
    image_free(img);
    if (out)
        put_word(arg_p(c, 4), (uint32_t)((size_t)out->img.rowbytes * out->img.height * 2));
    ret_u(c, out ? out->handle : 0);
}

/* ---- tables -------------------------------------------------------------- */
static Table *table_of(uint32_t handle) { return nobj_get(handle, KIND_TABLE); }

static void table_destroy(uint32_t handle, Table *t)
{
    if (!t)
        return;
    for (int i = 0; i < t->count; i++)
        bitmap_destroy(bitmap_of(t->cells[i]));
    free(t->cells);
    free(t);
    nobj_free(handle, KIND_TABLE);
}

static Table *table_new(int count, int width, int height)
{
    if (count < 0 || count > 65536)
        return NULL;
    Table *t = calloc(1, sizeof *t);
    if (!t)
        return NULL;
    t->cells = calloc((size_t)(count ? count : 1), sizeof *t->cells);
    t->width = width;
    t->height = height;
    t->columns = count;
    return t;
}

static void g_new_table(NativeCall *c)
{
    int count = arg_i(c, 0);
    Table *t = table_new(count, arg_i(c, 1), arg_i(c, 2));
    uint32_t handle = t ? nobj_new(KIND_TABLE, t) : 0;
    if (t && !handle) {
        free(t->cells);
        free(t);
        t = NULL;
    }
    for (int i = 0; t && i < count; i++) {
        Bitmap *b = bitmap_new(t->width, t->height);
        if (!b)
            break;
        t->cells[i] = b->handle;
        t->count = i + 1;
    }
    ret_u(c, handle);
}

static void g_free_table(NativeCall *c) { table_destroy(arg_p(c, 0), table_of(arg_p(c, 0))); }

static Table *load_table(const char *path, uint32_t outerr)
{
    char name[512];
    Imagetable *it = NULL;
    char full[1200];
    asset_name(path, name, sizeof name);
    if (image_resolve_path(name, ".pdt", full, sizeof full) != 0 || imagetable_load_file(full, &it) != 0) {
        char message[600];
        snprintf(message, sizeof message, "could not load image table %s", path ? path : "");
        fprintf(stderr, "native: %s\n", message);
        set_out_error(outerr, message);
        return NULL;
    }
    Table *t = table_new(it->count, it->width, it->height);
    for (int i = 0; t && i < it->count; i++) {
        Bitmap *b = bitmap_from_image(&it->cells[i]);
        if (!b)
            break;
        t->cells[i] = b->handle;
        t->count = i + 1;
    }
    imagetable_free(it);
    set_out_error(outerr, t ? NULL : "out of memory");
    return t;
}

static void g_load_table(NativeCall *c)
{
    Table *t = load_table(arg_s(c, 0), arg_p(c, 1));
    uint32_t handle = t ? nobj_new(KIND_TABLE, t) : 0;
    ret_u(c, handle);
}

static void g_load_into_table(NativeCall *c)
{
    uint32_t handle = arg_p(c, 1);
    Table *old = table_of(handle);
    Table *t = old ? load_table(arg_s(c, 0), arg_p(c, 2)) : NULL;
    if (!t)
        return;
    for (int i = 0; i < old->count; i++)
        bitmap_destroy(bitmap_of(old->cells[i]));
    free(old->cells);
    free(old);
    nobj_set(handle, KIND_TABLE, t);
}

static void g_table_bitmap(NativeCall *c)
{
    Table *t = table_of(arg_p(c, 0));
    int i = arg_i(c, 1);
    ret_u(c, t && i >= 0 && i < t->count ? t->cells[i] : 0);
}

static void g_table_info(NativeCall *c)
{
    Table *t = table_of(arg_p(c, 0));
    put_word(arg_p(c, 1), t ? (uint32_t)t->count : 0);
    put_word(arg_p(c, 2), t ? (uint32_t)t->columns : 0);
}

/* ---- fonts ---------------------------------------------------------------- */
static uint32_t font_new(const uint8_t *payload, size_t size, uint8_t *owned)
{
    NFont *f = calloc(1, sizeof *f);
    if (!f)
        return 0;
    f->data.payload = payload;
    f->data.size = size;
    f->owned = owned;
    uint32_t handle = nobj_new(KIND_FONT, f);
    if (!handle)
        free(f);
    return handle;
}

static void g_load_font(NativeCall *c)
{
    char name[512];
    uint8_t *payload = NULL;
    size_t size = 0;
    snprintf(name, sizeof name, "%s", arg_s(c, 0) ? arg_s(c, 0) : "");
    /* The Playdate's own fonts (/System/Fonts/...) are not on the Q2:
     * stand in the built-in system font for all of them. */
    if (!strncmp(name, "/System/Fonts/", 14)) {
        set_out_error(arg_p(c, 1), NULL);
        ret_u(c, font_new(system_font, system_font_size, NULL));
        return;
    }
    char *dot = strrchr(name, '.');
    if (dot && (!strcmp(dot, ".fnt") || !strcmp(dot, ".pft")))
        *dot = '\0';
    if (font_load_file(name, &payload, &size) != 0) {
        char message[600];
        snprintf(message, sizeof message, "could not load font %s", name);
        fprintf(stderr, "native: %s\n", message);
        set_out_error(arg_p(c, 1), message);
        ret_u(c, 0);
        return;
    }
    set_out_error(arg_p(c, 1), NULL);
    uint32_t handle = font_new(payload, size, payload);
    if (!handle)
        free(payload);
    ret_u(c, handle);
}

static void g_make_font_from_data(NativeCall *c)
{
    uint32_t data = arg_p(c, 0);
    /* The payload's size is not given: allow up to the end of its region. */
    size_t size = 68;
    if (!native_host(c->native, data, size)) {
        ret_u(c, 0);
        return;
    }
    while (size < (8u << 20) && native_host(c->native, data, size * 2))
        size *= 2;
    for (size_t step = size / 2; step >= 1; step /= 2)
        if (native_host(c->native, data, size + step))
            size += step;
    ret_u(c, font_new(native_host(c->native, data, size), size, NULL));
}

static void g_font_height(NativeCall *c)
{
    const FontData *f = font_data(arg_p(c, 0));
    ret_u(c, f->payload && f->size > 1 ? f->payload[1] : 0);
}

static void g_text_width(NativeCall *c)
{
    char *s = text_utf8(arg_p(c, 1), arg_u(c, 2), arg_i(c, 3));
    if (!s) {
        ret_i(c, 0);
        return;
    }
    FontData f = *font_data(arg_p(c, 0));
    f.tracking = arg_i(c, 4);
    ret_i(c, font_data_text(&f, s, 0, 0, NULL, 0, 0, 0, 0, 0, -1, -1, NULL));
    free(s);
}

static void g_draw_text_in_rect(NativeCall *c)
{
    char *s = text_utf8(arg_p(c, 0), arg_u(c, 1), arg_i(c, 2));
    if (!s)
        return;
    const FontData *f = font_data(CTX.font);
    int x = arg_i(c, 3), y = arg_i(c, 4), w = arg_i(c, 5), h = arg_i(c, 6);
    RectText r = {f, x, y, w, arg_i(c, 8), (f->payload ? f->payload[1] : 16) + CTX.leading, 0};
    Context saved = CTX;
    int rx = x + CTX.ox, ry = y + CTX.oy;
    int x0 = rx, y0 = ry, x1 = rx + w, y1 = ry + h;
    if (CTX.clip_w >= 0) {
        if (CTX.clip_x > x0) x0 = CTX.clip_x;
        if (CTX.clip_y > y0) y0 = CTX.clip_y;
        if (CTX.clip_x + CTX.clip_w < x1) x1 = CTX.clip_x + CTX.clip_w;
        if (CTX.clip_y + CTX.clip_h < y1) y1 = CTX.clip_y + CTX.clip_h;
    }
    CTX.clip_x = x0;
    CTX.clip_y = y0;
    CTX.clip_w = x1 > x0 ? x1 - x0 : 0;
    CTX.clip_h = y1 > y0 ? y1 - y0 : 0;
    wrap_lines(f, s, w, arg_i(c, 7), emit_rect_line, &r);
    CTX = saved;
    free(s);
}

static void g_text_height_for_width(NativeCall *c)
{
    char *s = text_utf8(arg_p(c, 1), arg_u(c, 2), arg_i(c, 4));
    if (!s) {
        ret_i(c, 0);
        return;
    }
    FontData f = *font_data(arg_p(c, 0));
    int saved_tracking = CTX.tracking, saved_leading = CTX.leading;
    CTX.tracking = arg_i(c, 6);
    CTX.leading = arg_i(c, 7);
    int lines = wrap_lines(&f, s, arg_i(c, 3), arg_i(c, 5), NULL, NULL);
    CTX.tracking = saved_tracking;
    CTX.leading = saved_leading;
    int fh = f.payload ? f.payload[1] : 16;
    ret_i(c, lines ? lines * fh + (lines - 1) * arg_i(c, 7) : 0);
    free(s);
}

/* getFontPage / getPageGlyph / getFontGlyph / getGlyphKerning: glyph
 * objects are rarely used; return the glyph advance through getFontGlyph
 * and no kerning. */
static void g_font_glyph(NativeCall *c)
{
    const FontData *f = font_data(arg_p(c, 0));
    size_t len;
    const uint8_t *g = font_data_glyph(f, arg_u(c, 1), &len);
    put_word(arg_p(c, 2), 0);
    put_word(arg_p(c, 3), g ? g[0] : 0);
    ret_u(c, 0);
}

/* ---- frame buffer ------------------------------------------------------- */
static void g_get_frame(NativeCall *c)
{
    native_lua_expose_frame();
    ret_u(c, S.frame);
}

static void g_get_display_frame(NativeCall *c) { ret_u(c, S.display); }

uint8_t *native_gfx_display(void)
{
    return S.display ? native_host(nat, S.display, LCD_ROWS * LCD_ROWSIZE) : NULL;
}

static void g_copy_frame_bitmap(NativeCall *c)
{
    Bitmap *b = bitmap_new(LCD_COLUMNS, LCD_ROWS);
    native_lua_touch_frame();
    uint8_t *frame = native_gfx_frame();
    if (b && frame)
        for (int y = 0; y < LCD_ROWS; y++)
            memcpy(b->img.bitmap + (size_t)y * b->img.rowbytes, frame + y * LCD_ROWSIZE, LCD_ROWSIZE);
    ret_u(c, b ? b->handle : 0);
}

static void g_display_buffer_bitmap(NativeCall *c)
{
    if (!S.display_bitmap) {
        Bitmap *b = calloc(1, sizeof *b);
        if (b) {
            b->borrowed = 1;
            b->data = S.display;
            b->img.bitmap = native_host(c->native, S.display, LCD_ROWS * LCD_ROWSIZE);
            b->img.width = b->img.bw = LCD_COLUMNS;
            b->img.height = b->img.bh = LCD_ROWS;
            b->img.rowbytes = LCD_ROWSIZE;
            b->handle = nobj_new(KIND_BITMAP, b);
            S.display_bitmap = b->handle;
            if (!b->handle)
                free(b);
        }
    }
    g_get_display_frame(c);
    ret_u(c, S.display_bitmap);
}

static void g_display(NativeCall *c)
{
    (void)c;
    native_game_present();
}

static void g_set_color_to_pattern(NativeCall *c)
{
    Bitmap *b = bitmap_of(arg_p(c, 1));
    uint32_t pattern = S.patterns[S.next_pattern];
    S.next_pattern = (S.next_pattern + 1) % PATTERN_RING;
    uint8_t *p = native_host(c->native, pattern, 16);
    if (!b || !p)
        return;
    int x = arg_i(c, 2), y = arg_i(c, 3);
    for (int row = 0; row < 8; row++) {
        uint8_t bits = 0, mask = 0;
        for (int col = 0; col < 8; col++) {
            int px = ((x + col) % b->img.width + b->img.width) % b->img.width;
            int py = ((y + row) % b->img.height + b->img.height) % b->img.height;
            size_t at = (size_t)py * b->img.rowbytes + px / 8;
            uint8_t bit = (uint8_t)(0x80u >> (px % 8));
            if (b->img.bitmap[at] & bit)
                bits |= (uint8_t)(0x80u >> col);
            if (!b->img.mask || (b->img.mask[at] & bit))
                mask |= (uint8_t)(0x80u >> col);
        }
        p[row] = bits;
        p[8 + row] = mask;
    }
    put_word(arg_p(c, 0), pattern);
}

static int opaque(const Bitmap *b, int flip, int x, int y)
{
    if (x < 0 || y < 0 || x >= b->img.width || y >= b->img.height)
        return 0;
    if (flip & 1) x = b->img.width - 1 - x;
    if (flip & 2) y = b->img.height - 1 - y;
    if (!b->img.mask)
        return 1;
    return (b->img.mask[(size_t)y * b->img.rowbytes + x / 8] >> (7 - x % 8)) & 1;
}

static void g_check_mask_collision(NativeCall *c)
{
    Bitmap *a = bitmap_of(arg_p(c, 0)), *b = bitmap_of(arg_p(c, 4));
    if (!a || !b) {
        ret_i(c, 0);
        return;
    }
    int ax = arg_i(c, 1), ay = arg_i(c, 2), af = arg_i(c, 3);
    int bx = arg_i(c, 5), by = arg_i(c, 6), bf = arg_i(c, 7);
    /* LCDRect { left, right, top, bottom } (right/bottom exclusive). */
    int32_t left = (int32_t)c->words[8][0], right = (int32_t)c->words[8][1];
    int32_t top = (int32_t)c->words[8][2], bottom = (int32_t)c->words[8][3];
    int x0 = ax > bx ? ax : bx, y0 = ay > by ? ay : by;
    int x1 = ax + a->img.width < bx + b->img.width ? ax + a->img.width : bx + b->img.width;
    int y1 = ay + a->img.height < by + b->img.height ? ay + a->img.height : by + b->img.height;
    if (x0 < left) x0 = left;
    if (y0 < top) y0 = top;
    if (x1 > right) x1 = right;
    if (y1 > bottom) y1 = bottom;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
            if (opaque(a, af, x - ax, y - ay) && opaque(b, bf, x - bx, y - by)) {
                ret_i(c, 1);
                return;
            }
    ret_i(c, 0);
}

static void g_set_bitmap_mask(NativeCall *c)
{
    Bitmap *b = bitmap_of(arg_p(c, 0)), *m = bitmap_of(arg_p(c, 1));
    if (!b || !m || m->img.width != b->img.width || m->img.height != b->img.height) {
        ret_i(c, 0);
        return;
    }
    if (ensure_mask(b) != 0) {
        ret_i(c, 0);
        return;
    }
    memcpy(b->img.mask, m->img.bitmap, (size_t)b->img.rowbytes * b->img.height);
    ret_i(c, 1);
}

static void g_get_bitmap_mask(NativeCall *c)
{
    Bitmap *b = bitmap_of(arg_p(c, 0));
    if (!b || !b->img.mask) {
        ret_u(c, 0);
        return;
    }
    Bitmap *m = calloc(1, sizeof *m);
    if (!m) {
        ret_u(c, 0);
        return;
    }
    m->borrowed = 1;
    m->data = b->mask;
    m->img = b->img;
    m->img.bitmap = b->img.mask;
    m->img.mask = NULL;
    m->img.inverted = 0;
    m->handle = nobj_new(KIND_BITMAP, m);
    if (!m->handle)
        free(m);
    ret_u(c, m->handle ? m->handle : 0);
}

static void g_bitmap_pixel(NativeCall *c)
{
    Bitmap *b = bitmap_of(arg_p(c, 0));
    int x = arg_i(c, 1), y = arg_i(c, 2);
    if (!b || x < 0 || y < 0 || x >= b->img.width || y >= b->img.height) {
        ret_i(c, COLOR_CLEAR);
        return;
    }
    size_t at = (size_t)y * b->img.rowbytes + x / 8;
    uint8_t bit = (uint8_t)(0x80u >> (x % 8));
    if (b->img.mask && !(b->img.mask[at] & bit))
        ret_i(c, COLOR_CLEAR);
    else
        ret_i(c, (b->img.bitmap[at] & bit) ? COLOR_WHITE : COLOR_BLACK);
}

/* ---- tilemaps ----------------------------------------------------------- */
static NTilemap *tilemap_of(uint32_t handle) { return nobj_get(handle, KIND_TILEMAP); }

static void tm_new(NativeCall *c)
{
    NTilemap *t = calloc(1, sizeof *t);
    uint32_t handle = t ? nobj_new(KIND_TILEMAP, t) : 0;
    if (t && !handle)
        free(t);
    ret_u(c, handle);
}

static void tm_free(NativeCall *c)
{
    NTilemap *t = tilemap_of(arg_p(c, 0));
    if (!t)
        return;
    nobj_free(arg_p(c, 0), KIND_TILEMAP);
    free(t->tiles);
    free(t);
}

static void tm_set_table(NativeCall *c)
{
    NTilemap *t = tilemap_of(arg_p(c, 0));
    if (t)
        t->table = arg_p(c, 1);
}

static void tm_get_table(NativeCall *c)
{
    NTilemap *t = tilemap_of(arg_p(c, 0));
    ret_u(c, t ? t->table : 0);
}

static int tm_resize(NTilemap *t, int w, int h)
{
    if (w < 0 || h < 0 || (int64_t)w * h > 1 << 20)
        return -1;
    uint16_t *tiles = calloc((size_t)(w * h > 0 ? w * h : 1), sizeof *tiles);
    if (!tiles)
        return -1;
    for (int y = 0; y < h && y < t->height; y++)
        for (int x = 0; x < w && x < t->width; x++)
            tiles[y * w + x] = t->tiles[y * t->width + x];
    free(t->tiles);
    t->tiles = tiles;
    t->width = w;
    t->height = h;
    return 0;
}

static void tm_set_size(NativeCall *c)
{
    NTilemap *t = tilemap_of(arg_p(c, 0));
    if (t)
        tm_resize(t, arg_i(c, 1), arg_i(c, 2));
}

static void tm_get_size(NativeCall *c)
{
    NTilemap *t = tilemap_of(arg_p(c, 0));
    put_word(arg_p(c, 1), t ? (uint32_t)t->width : 0);
    put_word(arg_p(c, 2), t ? (uint32_t)t->height : 0);
}

static void tm_get_pixel_size(NativeCall *c)
{
    NTilemap *t = tilemap_of(arg_p(c, 0));
    Table *table = t ? table_of(t->table) : NULL;
    put_word(arg_p(c, 1), table ? (uint32_t)(t->width * table->width) : 0);
    put_word(arg_p(c, 2), table ? (uint32_t)(t->height * table->height) : 0);
}

static void tm_set_tiles(NativeCall *c)
{
    NTilemap *t = tilemap_of(arg_p(c, 0));
    int count = arg_i(c, 2), width = arg_i(c, 3);
    const uint16_t *src = count > 0 ? native_host(c->native, arg_p(c, 1), 2u * (unsigned)count) : NULL;
    if (!t || width <= 0 || count < 0)
        return;
    if (tm_resize(t, width, (count + width - 1) / width) != 0)
        return;
    memset(t->tiles, 0, (size_t)t->width * t->height * sizeof *t->tiles);
    for (int i = 0; src && i < count; i++)
        t->tiles[i] = src[i];
}

static void tm_set_tile(NativeCall *c)
{
    NTilemap *t = tilemap_of(arg_p(c, 0));
    int x = arg_i(c, 1), y = arg_i(c, 2);
    if (t && x >= 0 && y >= 0 && x < t->width && y < t->height)
        t->tiles[y * t->width + x] = (uint16_t)arg_u(c, 3);
}

static void tm_get_tile(NativeCall *c)
{
    NTilemap *t = tilemap_of(arg_p(c, 0));
    int x = arg_i(c, 1), y = arg_i(c, 2);
    ret_i(c, t && x >= 0 && y >= 0 && x < t->width && y < t->height ? t->tiles[y * t->width + x] : -1);
}

static void tm_draw(NativeCall *c)
{
    NTilemap *t = tilemap_of(arg_p(c, 0));
    Table *table = t ? table_of(t->table) : NULL;
    if (!table || table->width <= 0 || table->height <= 0)
        return;
    int x = (int)floorf(arg_f(c, 1)), y = (int)floorf(arg_f(c, 2));
    for (int ty = 0; ty < t->height; ty++)
        for (int tx = 0; tx < t->width; tx++) {
            int index = t->tiles[ty * t->width + tx];
            /* Tile indices in the C API are 0-based; 0xffff = empty. */
            if (index == 0xffff || index >= table->count)
                continue;
            native_gfx_draw_bitmap(table->cells[index], x + tx * table->width, y + ty * table->height, 0);
        }
}

/* ---- video (.pdv, decoded by video.c) ------------------------------------- */
typedef struct {
    Pdv *pdv;
    uint32_t context;       /* bitmap handle, 0 for the frame buffer */
    int current;
    uint32_t error;         /* guest string, or 0 */
} Video;

static Video *video_of(uint32_t handle) { return nobj_get(handle, KIND_VIDEO); }

static void video_error(Video *v, const char *message)
{
    if (v->error)
        native_free(nat, v->error);
    v->error = message ? native_strdup(nat, message) : 0;
}

static void v_load(NativeCall *c)
{
    ret_u(c, 0);
    char full[1200], error[256];
    const char *path = arg_s(c, 0);
    if (!path || image_resolve_path(path, ".pdv", full, sizeof full) != 0) {
        fprintf(stderr, "native: could not find video %s\n", path ? path : "");
        return;
    }
    Pdv *pdv = pdv_open(full, error, sizeof error);
    Video *v = pdv ? calloc(1, sizeof *v) : NULL;
    uint32_t handle = v ? nobj_new(KIND_VIDEO, v) : 0;
    if (!handle) {
        fprintf(stderr, "native: %s\n", pdv ? "out of memory" : error);
        pdv_close(pdv);
        free(v);
        return;
    }
    v->pdv = pdv;
    v->current = -1;
    ret_u(c, handle);
}

static void v_free(NativeCall *c)
{
    Video *v = video_of(arg_p(c, 0));
    if (!v)
        return;
    pdv_close(v->pdv);
    video_error(v, NULL);
    nobj_free(arg_p(c, 0), KIND_VIDEO);
    free(v);
}

static void v_set_context(NativeCall *c)
{
    Video *v = video_of(arg_p(c, 0));
    Bitmap *b = bitmap_of(arg_p(c, 1));
    ret_i(c, 0);
    if (!v)
        return;
    if (!b) {
        video_error(v, "not a bitmap");
        return;
    }
    v->context = b->handle;
    ret_i(c, 1);
}

static void v_use_screen(NativeCall *c)
{
    Video *v = video_of(arg_p(c, 0));
    if (v)
        v->context = 0;
}

static void v_get_context(NativeCall *c)
{
    Video *v = video_of(arg_p(c, 0));
    ret_u(c, 0);
    if (!v)
        return;
    if (!v->context || !bitmap_of(v->context)) {
        Bitmap *b = bitmap_new(pdv_width(v->pdv), pdv_height(v->pdv));
        if (!b)
            return;
        v->context = b->handle;
    }
    ret_u(c, v->context);
}

static void v_render(NativeCall *c)
{
    Video *v = video_of(arg_p(c, 0));
    ret_i(c, 0);
    if (!v)
        return;
    int n = arg_i(c, 1);
    const uint8_t *bits = pdv_frame(v->pdv, n);
    if (!bits) {
        video_error(v, "could not decode the frame");
        return;
    }
    DrawTarget t;
    if (surface(v->context, &t) != 0)
        return;
    int w = pdv_width(v->pdv), h = pdv_height(v->pdv), rb = pdv_rowbytes(v->pdv);
    for (int y = 0; y < h && y < t.height; y++) {
        uint8_t *row = t.bits + (size_t)y * (size_t)t.stride;
        if (w <= t.width && w % 8 == 0) {
            memcpy(row, bits + (size_t)y * (size_t)rb, (size_t)rb);
            if (t.mask)
                memset(t.mask + (size_t)y * (size_t)t.stride, 0xff, (size_t)rb);
            continue;
        }
        for (int x = 0; x < w && x < t.width; x++)
            image_set_pixel(&t, x, y, (bits[y * rb + x / 8] >> (7 - x % 8)) & 1);
    }
    v->current = n;
    ret_i(c, 1);
}

static void v_error(NativeCall *c)
{
    Video *v = video_of(arg_p(c, 0));
    ret_u(c, v ? v->error : 0);
}

static void v_info(NativeCall *c)
{
    Video *v = video_of(arg_p(c, 0));
    if (!v)
        return;
    uint32_t out[5] = {(uint32_t)pdv_width(v->pdv), (uint32_t)pdv_height(v->pdv),
                       float_bits(pdv_frame_rate(v->pdv)), (uint32_t)pdv_frame_count(v->pdv),
                       (uint32_t)v->current};
    for (int k = 0; k < 5; k++) {
        uint32_t *p = arg_p(c, k + 1) ? native_host(nat, arg_p(c, k + 1), 4) : NULL;
        if (p)
            memcpy(p, &out[k], 4);
    }
}

const NativeBinding native_gfx_bindings[] = {
    {"playdate_graphics_clear", g_clear},
    {"playdate_graphics_setBackgroundColor", g_set_background},
    {"playdate_graphics_setStencil", g_set_stencil},
    {"playdate_graphics_setStencilImage", g_set_stencil_image},
    {"playdate_graphics_setDrawMode", g_set_draw_mode},
    {"playdate_graphics_setDrawOffset", g_set_draw_offset},
    {"playdate_graphics_setClipRect", g_set_clip_rect},
    {"playdate_graphics_setScreenClipRect", g_set_screen_clip_rect},
    {"playdate_graphics_clearClipRect", g_clear_clip_rect},
    {"playdate_graphics_setLineCapStyle", g_set_line_cap},
    {"playdate_graphics_setFont", g_set_font},
    {"playdate_graphics_setTextTracking", g_set_tracking},
    {"playdate_graphics_getTextTracking", g_get_tracking},
    {"playdate_graphics_setTextLeading", g_set_leading},
    {"playdate_graphics_pushContext", g_push_context},
    {"playdate_graphics_popContext", g_pop_context},
    {"playdate_graphics_drawBitmap", g_draw_bitmap},
    {"playdate_graphics_tileBitmap", g_tile_bitmap},
    {"playdate_graphics_drawLine", g_draw_line},
    {"playdate_graphics_fillTriangle", g_fill_triangle},
    {"playdate_graphics_drawRect", g_draw_rect},
    {"playdate_graphics_fillRect", g_fill_rect},
    {"playdate_graphics_drawEllipse", g_draw_ellipse},
    {"playdate_graphics_fillEllipse", g_fill_ellipse},
    {"playdate_graphics_drawRoundRect", g_draw_round_rect},
    {"playdate_graphics_fillRoundRect", g_fill_round_rect},
    {"playdate_graphics_fillPolygon", g_fill_polygon},
    {"playdate_graphics_setPixel", g_set_pixel},
    {"playdate_graphics_drawScaledBitmap", g_draw_scaled_bitmap},
    {"playdate_graphics_drawRotatedBitmap", g_draw_rotated_bitmap},
    {"playdate_graphics_drawText", g_draw_text},
    {"playdate_graphics_drawTextInRect", g_draw_text_in_rect},
    {"playdate_graphics_getTextHeightForMaxWidth", g_text_height_for_width},
    {"playdate_graphics_newBitmap", g_new_bitmap},
    {"playdate_graphics_freeBitmap", g_free_bitmap},
    {"playdate_graphics_loadBitmap", g_load_bitmap},
    {"playdate_graphics_copyBitmap", g_copy_bitmap},
    {"playdate_graphics_loadIntoBitmap", g_load_into_bitmap},
    {"playdate_graphics_getBitmapData", g_get_bitmap_data},
    {"playdate_graphics_clearBitmap", g_clear_bitmap},
    {"playdate_graphics_rotatedBitmap", g_rotated_bitmap},
    {"playdate_graphics_newBitmapTable", g_new_table},
    {"playdate_graphics_freeBitmapTable", g_free_table},
    {"playdate_graphics_loadBitmapTable", g_load_table},
    {"playdate_graphics_loadIntoBitmapTable", g_load_into_table},
    {"playdate_graphics_getTableBitmap", g_table_bitmap},
    {"playdate_graphics_getBitmapTableInfo", g_table_info},
    {"playdate_graphics_loadFont", g_load_font},
    {"playdate_graphics_makeFontFromData", g_make_font_from_data},
    {"playdate_graphics_makeFontFromData_deprecated", g_make_font_from_data},
    {"playdate_graphics_getFontHeight", g_font_height},
    {"playdate_graphics_getTextWidth", g_text_width},
    {"playdate_graphics_getFontGlyph", g_font_glyph},
    {"playdate_graphics_getFrame", g_get_frame},
    {"playdate_graphics_getDisplayFrame", g_get_display_frame},
    {"playdate_graphics_copyFrameBufferBitmap", g_copy_frame_bitmap},
    {"playdate_graphics_getDisplayBufferBitmap", g_display_buffer_bitmap},
    {"playdate_graphics_markUpdatedRows", g_nothing},
    {"playdate_graphics_display", g_display},
    {"playdate_graphics_setColorToPattern", g_set_color_to_pattern},
    {"playdate_graphics_checkMaskCollision", g_check_mask_collision},
    {"playdate_graphics_setBitmapMask", g_set_bitmap_mask},
    {"playdate_graphics_getBitmapMask", g_get_bitmap_mask},
    {"playdate_graphics_getBitmapPixel", g_bitmap_pixel},
    {"playdate_tilemap_newTilemap", tm_new},
    {"playdate_tilemap_freeTilemap", tm_free},
    {"playdate_tilemap_setImageTable", tm_set_table},
    {"playdate_tilemap_getImageTable", tm_get_table},
    {"playdate_tilemap_setSize", tm_set_size},
    {"playdate_tilemap_getSize", tm_get_size},
    {"playdate_tilemap_getPixelSize", tm_get_pixel_size},
    {"playdate_tilemap_setTiles", tm_set_tiles},
    {"playdate_tilemap_setTileAtPosition", tm_set_tile},
    {"playdate_tilemap_getTileAtPosition", tm_get_tile},
    {"playdate_tilemap_drawAtPoint", tm_draw},
    {"playdate_video_loadVideo", v_load},
    {"playdate_video_freePlayer", v_free},
    {"playdate_video_setContext", v_set_context},
    {"playdate_video_useScreenContext", v_use_screen},
    {"playdate_video_renderFrame", v_render},
    {"playdate_video_getError", v_error},
    {"playdate_video_getInfo", v_info},
    {"playdate_video_getContext", v_get_context},
    {NULL, NULL},
};

/* ---- lifecycle ----------------------------------------------------------------- */
void native_gfx_start(void)
{
    memset(&S, 0, sizeof S);
    S.frame = native_alloc(nat, LCD_ROWS * LCD_ROWSIZE);
    S.display = native_alloc(nat, LCD_ROWS * LCD_ROWSIZE);
    uint8_t *frame = native_gfx_frame(), *display = native_gfx_display();
    if (frame)
        memset(frame, 0xff, LCD_ROWS * LCD_ROWSIZE);
    if (display)
        memset(display, 0xff, LCD_ROWS * LCD_ROWSIZE);
    for (int i = 0; i < PATTERN_RING; i++)
        S.patterns[i] = native_alloc(nat, 16);
    S.system.data.payload = system_font;
    S.system.data.size = system_font_size;
    S.background = COLOR_WHITE;
    context_reset(&S.stack[0], 0);
}

static void free_bitmap_slot(uint32_t handle, void *ptr) { (void)handle; free(ptr); }

static void free_table_slot(uint32_t handle, void *ptr)
{
    (void)handle;
    Table *t = ptr;
    free(t->cells);
    free(t);
}

static void free_font_slot(uint32_t handle, void *ptr)
{
    (void)handle;
    NFont *f = ptr;
    free(f->owned);
    free(f);
}

static void free_tilemap_slot(uint32_t handle, void *ptr)
{
    (void)handle;
    NTilemap *t = ptr;
    free(t->tiles);
    free(t);
}

static void free_video_slot(uint32_t handle, void *ptr)
{
    (void)handle;
    Video *v = ptr;
    pdv_close(v->pdv);
    free(v);
}

void native_gfx_stop(void)
{
    /* Guest memory goes with the game; free the host side only. */
    nobj_each(KIND_BITMAP, free_bitmap_slot);
    nobj_each(KIND_TABLE, free_table_slot);
    nobj_each(KIND_FONT, free_font_slot);
    nobj_each(KIND_TILEMAP, free_tilemap_slot);
    nobj_each(KIND_VIDEO, free_video_slot);
    memset(&S, 0, sizeof S);
}

void native_gfx_begin_frame(void) {}

void native_gfx_get_offset(int *x, int *y)
{
    *x = CTX.ox;
    *y = CTX.oy;
}

void native_gfx_set_offset(int x, int y)
{
    CTX.ox = x;
    CTX.oy = y;
}

void native_gfx_push_clip(int x, int y, int w, int h)
{
    if (S.top + 1 >= MAX_CONTEXTS)
        return;
    Context next = CTX;
    int x1 = x + w, y1 = y + h;
    if (next.clip_w >= 0) {
        if (next.clip_x > x) x = next.clip_x;
        if (next.clip_y > y) y = next.clip_y;
        if (next.clip_x + next.clip_w < x1) x1 = next.clip_x + next.clip_w;
        if (next.clip_y + next.clip_h < y1) y1 = next.clip_y + next.clip_h;
    }
    next.clip_x = x;
    next.clip_y = y;
    next.clip_w = x1 > x ? x1 - x : 0;
    next.clip_h = y1 > y ? y1 - y : 0;
    S.stack[++S.top] = next;
}

void native_gfx_pop_clip(void)
{
    if (S.top > 0)
        S.top--;
}

void native_gfx_fill_background(int x, int y, int w, int h)
{
    if (S.background == COLOR_CLEAR)
        return;
    Painter p;
    uint32_t stencil = CTX.stencil;
    CTX.stencil = 0;
    if (painter(&p, (uint32_t)S.background) == 0)
        fill_rect(&p, x, y, w, h);
    CTX.stencil = stencil;
}

void native_tilemap_draw(uint32_t tilemap, float x, float y)
{
    NativeCall call;
    memset(&call, 0, sizeof call);
    call.native = nat;
    call.arg[0] = tilemap;
    call.arg[1] = float_bits(x);
    call.arg[2] = float_bits(y);
    tm_draw(&call);
}
