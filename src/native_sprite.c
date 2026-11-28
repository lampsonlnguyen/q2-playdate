/* playdate->sprite for native games: the display list, dirty-rect
 * redraw, and collisions in the style of the Playdate's bump.lua-derived
 * system (swept axis-aligned rects with slide, freeze, overlap and bounce
 * responses). A fresh implementation from the published API docs. */
#define _GNU_SOURCE

#include "native_api.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { KIND_SPRITE = 10, KIND_BITMAP = 1, KIND_TILEMAP = 4 };
enum { RESPONSE_SLIDE, RESPONSE_FREEZE, RESPONSE_OVERLAP, RESPONSE_BOUNCE };

typedef struct { float x, y, w, h; } Rect;

typedef struct Sprite {
    uint32_t handle;
    float x, y, w, h, cx, cy;
    int sized;              /* setSize/setBounds chose the size */
    uint32_t image, tilemap;
    int flip, z, mode;
    int visible, updates, collisions, opaque, ignore_offset;
    uint32_t tag;
    uint32_t update_fn, draw_fn, response_fn, userdata;
    Rect collide;
    int has_collide;
    int clip, clip_x, clip_y, clip_w, clip_h;
    int in_list;
    unsigned order;
    Rect drawn;             /* bounds when last drawn */
    int was_drawn;
    int dirty;
} Sprite;

static struct {
    Sprite **list;
    int count, capacity;
    unsigned next_order;
    int always_redraw;
    Rect dirty[32];
    int dirty_count, all_dirty;
} L;

static Sprite *sprite_of(uint32_t handle) { return nobj_get(handle, KIND_SPRITE); }

static Rect bounds(const Sprite *s)
{
    return (Rect){s->x - s->cx * s->w, s->y - s->cy * s->h, s->w, s->h};
}

static void add_dirty(Rect r)
{
    if (L.all_dirty || r.w <= 0 || r.h <= 0)
        return;
    if (L.dirty_count == 32) {
        L.all_dirty = 1;
        return;
    }
    L.dirty[L.dirty_count++] = r;
}

/* Bounds on screen: world bounds plus the draw offset. */
static Rect screen_bounds(const Sprite *s)
{
    Rect b = bounds(s);
    if (!s->ignore_offset) {
        int ox, oy;
        native_gfx_get_offset(&ox, &oy);
        b.x += (float)ox;
        b.y += (float)oy;
    }
    return b;
}

static void mark(Sprite *s)
{
    if (!s->in_list)
        return;
    s->dirty = 1;
    if (s->was_drawn)
        add_dirty(s->drawn);
    add_dirty(screen_bounds(s));
}

static void image_size(Sprite *s)
{
    Image *img = s->image ? native_bitmap(s->image) : NULL;
    if (img && !s->sized) {
        s->w = (float)img->width;
        s->h = (float)img->height;
    }
}

static Sprite *sprite_new(void)
{
    Sprite *s = calloc(1, sizeof *s);
    if (!s)
        return NULL;
    s->cx = s->cy = 0.5f;
    s->visible = s->updates = s->collisions = 1;
    s->handle = nobj_new(KIND_SPRITE, s);
    if (!s->handle) {
        free(s);
        return NULL;
    }
    return s;
}

static void list_remove(Sprite *s)
{
    if (!s->in_list)
        return;
    mark(s);
    for (int i = 0; i < L.count; i++)
        if (L.list[i] == s) {
            memmove(L.list + i, L.list + i + 1, (size_t)(L.count - i - 1) * sizeof *L.list);
            L.count--;
            break;
        }
    s->in_list = 0;
    s->was_drawn = 0;
}

static int by_z(const void *a, const void *b)
{
    const Sprite *x = *(Sprite *const *)a, *y = *(Sprite *const *)b;
    if (x->z != y->z)
        return x->z < y->z ? -1 : 1;
    return x->order < y->order ? -1 : x->order > y->order;
}

static void sort_list(void)
{
    qsort(L.list, (size_t)L.count, sizeof *L.list, by_z);
}

/* ---- the display list ------------------------------------------------- */
static void sp_set_always_redraw(NativeCall *c) { L.always_redraw = arg_i(c, 0); }

static Rect rect_arg(NativeCall *c, int k)
{
    return (Rect){bits_float(c->words[k][0]), bits_float(c->words[k][1]),
                  bits_float(c->words[k][2]), bits_float(c->words[k][3])};
}

static void sp_add_dirty_rect(NativeCall *c)
{
    /* LCDRect { left, right, top, bottom } */
    int32_t l = (int32_t)c->words[0][0], r = (int32_t)c->words[0][1];
    int32_t t = (int32_t)c->words[0][2], b = (int32_t)c->words[0][3];
    add_dirty((Rect){(float)l, (float)t, (float)(r - l), (float)(b - t)});
}

static void put_rect(NativeCall *c, Rect r)
{
    c->ret_words[0] = float_bits(r.x);
    c->ret_words[1] = float_bits(r.y);
    c->ret_words[2] = float_bits(r.w);
    c->ret_words[3] = float_bits(r.h);
}

static int intersects(Rect a, Rect b)
{
    return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}

static Rect intersection(Rect a, Rect b)
{
    float x0 = fmaxf(a.x, b.x), y0 = fmaxf(a.y, b.y);
    float x1 = fminf(a.x + a.w, b.x + b.w), y1 = fminf(a.y + a.h, b.y + b.h);
    return (Rect){x0, y0, fmaxf(0, x1 - x0), fmaxf(0, y1 - y0)};
}

static void draw_sprite(Sprite *s, Rect area)
{
    Rect b = bounds(s);
    int ox, oy;
    native_gfx_get_offset(&ox, &oy);
    if (s->ignore_offset)
        native_gfx_set_offset(0, 0);
    else {
        area.x -= (float)ox;
        area.y -= (float)oy;
    }
    if (s->draw_fn) {
        uint32_t rb[4] = {float_bits(b.x), float_bits(b.y), float_bits(b.w), float_bits(b.h)};
        uint32_t ra[4] = {float_bits(area.x), float_bits(area.y), float_bits(area.w), float_bits(area.h)};
        uint64_t args[3] = {s->handle, (uint64_t)(uintptr_t)rb, (uint64_t)(uintptr_t)ra};
        native_invoke(nat, s->draw_fn, "pFF", args, 'n', NULL);
        native_gfx_set_offset(ox, oy);
        return;
    }
    int saved = native_gfx_draw_mode();
    native_gfx_set_draw_mode(s->mode);
    int x = (int)floorf(b.x), y = (int)floorf(b.y);
    if (s->image) {
        native_gfx_draw_bitmap(s->image, x, y, s->flip);
    } else if (s->tilemap) {
        native_tilemap_draw(s->tilemap, b.x, b.y);
    }
    native_gfx_set_draw_mode(saved);
    native_gfx_set_offset(ox, oy);
}

static void draw_sprites(void)
{
    sort_list();
    Rect screen = {0, 0, LCD_COLUMNS, LCD_ROWS};
    static int last_ox, last_oy;
    int ox, oy;
    native_gfx_get_offset(&ox, &oy);
    int full = L.always_redraw || L.all_dirty || ox != last_ox || oy != last_oy;
    last_ox = ox;
    last_oy = oy;
    Rect areas[32];
    int count = 0;
    if (full) {
        areas[count++] = screen;
    } else {
        for (int i = 0; i < L.dirty_count; i++)
            areas[count++] = L.dirty[i];
    }
    for (int a = 0; a < count; a++) {
        Rect area = areas[a];
        area.x = floorf(area.x);
        area.y = floorf(area.y);
        area.w = ceilf(area.w) + 1;
        area.h = ceilf(area.h) + 1;
        area = intersection(area, screen);
        if (area.w <= 0 || area.h <= 0)
            continue;
        native_gfx_push_clip((int)area.x, (int)area.y, (int)area.w, (int)area.h);
        native_gfx_fill_background((int)area.x, (int)area.y, (int)area.w, (int)area.h);
        for (int i = 0; i < L.count; i++) {
            Sprite *s = L.list[i];
            if (!s->visible || (!s->image && !s->tilemap && !s->draw_fn))
                continue;
            Rect b = screen_bounds(s);
            if (!intersects(b, area))
                continue;
            if (s->clip)
                native_gfx_push_clip(s->clip_x, s->clip_y, s->clip_w, s->clip_h);
            draw_sprite(s, intersection(b, area));
            if (s->clip)
                native_gfx_pop_clip();
        }
        native_gfx_pop_clip();
    }
    for (int i = 0; i < L.count; i++) {
        Sprite *s = L.list[i];
        s->drawn = screen_bounds(s);
        s->was_drawn = 1;
        s->dirty = 0;
    }
    L.dirty_count = 0;
    L.all_dirty = 0;
}

static void sp_draw_sprites(NativeCall *c)
{
    (void)c;
    draw_sprites();
}

static void sp_update_and_draw(NativeCall *c)
{
    (void)c;
    sort_list();
    /* Updates may add or remove sprites: walk a snapshot. */
    int count = L.count;
    uint32_t *handles = malloc(sizeof *handles * (size_t)(count ? count : 1));
    if (!handles)
        return;
    for (int i = 0; i < count; i++)
        handles[i] = L.list[i]->handle;
    for (int i = 0; i < count; i++) {
        Sprite *s = sprite_of(handles[i]);
        if (!s || !s->in_list || !s->updates || !s->update_fn)
            continue;
        uint64_t args[1] = {s->handle};
        native_invoke(nat, s->update_fn, "p", args, 'n', NULL);
        if (native_error(nat)[0])
            break;
    }
    free(handles);
    draw_sprites();
}

static void sp_new(NativeCall *c)
{
    Sprite *s = sprite_new();
    ret_u(c, s ? s->handle : 0);
}

static void sp_free(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    if (!s)
        return;
    list_remove(s);
    nobj_free(s->handle, KIND_SPRITE);
    free(s);
}

static void sp_copy(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    Sprite *n = s ? sprite_new() : NULL;
    if (n) {
        uint32_t handle = n->handle;
        *n = *s;
        n->handle = handle;
        n->in_list = 0;
        n->was_drawn = 0;
    }
    ret_u(c, n ? n->handle : 0);
}

static void sp_add(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    if (!s || s->in_list)
        return;
    if (L.count == L.capacity) {
        int capacity = L.capacity ? L.capacity * 2 : 64;
        Sprite **grown = realloc(L.list, (size_t)capacity * sizeof *grown);
        if (!grown)
            return;
        L.list = grown;
        L.capacity = capacity;
    }
    L.list[L.count++] = s;
    s->in_list = 1;
    s->order = L.next_order++;
    mark(s);
}

static void sp_remove(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    if (s)
        list_remove(s);
}

static void sp_remove_sprites(NativeCall *c)
{
    int count = arg_i(c, 1);
    const uint32_t *handles = count > 0 ? native_host(c->native, arg_p(c, 0), 4u * (unsigned)count) : NULL;
    for (int i = 0; handles && i < count; i++) {
        Sprite *s = sprite_of(handles[i]);
        if (s)
            list_remove(s);
    }
}

static void sp_remove_all(NativeCall *c)
{
    (void)c;
    while (L.count)
        list_remove(L.list[L.count - 1]);
}

static void sp_count(NativeCall *c) { ret_i(c, L.count); }

static void sp_set_bounds(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    if (!s)
        return;
    Rect r = rect_arg(c, 1);
    mark(s);
    s->w = r.w;
    s->h = r.h;
    s->sized = 1;
    s->x = r.x + s->cx * r.w;
    s->y = r.y + s->cy * r.h;
    mark(s);
}

static void sp_get_bounds(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    put_rect(c, s ? bounds(s) : (Rect){0, 0, 0, 0});
}

static void sp_move_to(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    if (!s)
        return;
    mark(s);
    s->x = arg_f(c, 1);
    s->y = arg_f(c, 2);
    mark(s);
}

static void sp_move_by(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    if (!s)
        return;
    mark(s);
    s->x += arg_f(c, 1);
    s->y += arg_f(c, 2);
    mark(s);
}

static void sp_set_image(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    if (!s)
        return;
    mark(s);
    s->image = arg_p(c, 1);
    s->flip = arg_i(c, 2);
    s->sized = 0;
    image_size(s);
    mark(s);
}

static void sp_get_image(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    ret_u(c, s ? s->image : 0);
}

static void sp_set_size(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    if (!s)
        return;
    mark(s);
    s->w = arg_f(c, 1);
    s->h = arg_f(c, 2);
    s->sized = 1;
    mark(s);
}

static void sp_set_z(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    if (!s)
        return;
    s->z = (int16_t)arg_i(c, 1);
    mark(s);
}

static void sp_get_z(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    ret_i(c, s ? s->z : 0);
}

#define SPRITE_SETTER(name, field, expr) \
    static void name(NativeCall *c) \
    { \
        Sprite *s = sprite_of(arg_p(c, 0)); \
        if (s) { s->field = (expr); mark(s); } \
    }
#define SPRITE_GETTER(name, field) \
    static void name(NativeCall *c) \
    { \
        Sprite *s = sprite_of(arg_p(c, 0)); \
        ret_i(c, s ? (int32_t)s->field : 0); \
    }

SPRITE_SETTER(sp_set_draw_mode, mode, arg_i(c, 1) & 7)
SPRITE_SETTER(sp_set_flip, flip, arg_i(c, 1) & 3)
SPRITE_GETTER(sp_get_flip, flip)
SPRITE_SETTER(sp_set_updates, updates, arg_i(c, 1) != 0)
SPRITE_GETTER(sp_get_updates, updates)
SPRITE_SETTER(sp_set_collisions, collisions, arg_i(c, 1) != 0)
SPRITE_GETTER(sp_get_collisions, collisions)
SPRITE_SETTER(sp_set_visible, visible, arg_i(c, 1) != 0)
SPRITE_GETTER(sp_get_visible, visible)
SPRITE_SETTER(sp_set_opaque, opaque, arg_i(c, 1) != 0)
SPRITE_SETTER(sp_set_tag, tag, arg_u(c, 1) & 255)
SPRITE_SETTER(sp_set_ignores_offset, ignore_offset, arg_i(c, 1) != 0)
SPRITE_SETTER(sp_set_update_fn, update_fn, arg_p(c, 1))
SPRITE_SETTER(sp_set_draw_fn, draw_fn, arg_p(c, 1))
SPRITE_SETTER(sp_set_response_fn, response_fn, arg_p(c, 1))
SPRITE_SETTER(sp_set_userdata, userdata, arg_p(c, 1))

static void sp_get_tag(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    ret_u(c, s ? s->tag : 0);
}

static void sp_get_userdata(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    ret_u(c, s ? s->userdata : 0);
}

static void sp_mark_dirty(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    if (s)
        mark(s);
}

static void sp_mark_dirty_rect(NativeCall *c) { add_dirty(rect_arg(c, 1)); }

static void sp_set_clip(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    if (!s)
        return;
    int32_t l = (int32_t)c->words[1][0], r = (int32_t)c->words[1][1];
    int32_t t = (int32_t)c->words[1][2], b = (int32_t)c->words[1][3];
    s->clip = 1;
    s->clip_x = l;
    s->clip_y = t;
    s->clip_w = r - l;
    s->clip_h = b - t;
    mark(s);
}

static void sp_clear_clip(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    if (s) {
        s->clip = 0;
        mark(s);
    }
}

static void sp_set_clips_in_range(NativeCall *c)
{
    int32_t l = (int32_t)c->words[0][0], r = (int32_t)c->words[0][1];
    int32_t t = (int32_t)c->words[0][2], b = (int32_t)c->words[0][3];
    int lo = arg_i(c, 1), hi = arg_i(c, 2);
    for (int i = 0; i < L.count; i++) {
        Sprite *s = L.list[i];
        if (s->z < lo || s->z > hi)
            continue;
        s->clip = 1;
        s->clip_x = l;
        s->clip_y = t;
        s->clip_w = r - l;
        s->clip_h = b - t;
        mark(s);
    }
}

static void sp_clear_clips_in_range(NativeCall *c)
{
    int lo = arg_i(c, 0), hi = arg_i(c, 1);
    for (int i = 0; i < L.count; i++)
        if (L.list[i]->z >= lo && L.list[i]->z <= hi) {
            L.list[i]->clip = 0;
            mark(L.list[i]);
        }
}

static void put_float(uint32_t address, float value)
{
    uint32_t *p = address ? native_host(nat, address, 4) : NULL;
    if (p)
        *p = float_bits(value);
}

static void put_u32(uint32_t address, uint32_t value)
{
    uint32_t *p = address ? native_host(nat, address, 4) : NULL;
    if (p)
        *p = value;
}

static void sp_get_position(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    put_float(arg_p(c, 1), s ? s->x : 0);
    put_float(arg_p(c, 2), s ? s->y : 0);
}

static void sp_set_center(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    if (!s)
        return;
    mark(s);
    s->cx = arg_f(c, 1);
    s->cy = arg_f(c, 2);
    mark(s);
}

static void sp_get_center(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    put_float(arg_p(c, 1), s ? s->cx : 0);
    put_float(arg_p(c, 2), s ? s->cy : 0);
}

static void sp_set_tilemap(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    if (!s)
        return;
    mark(s);
    s->tilemap = arg_p(c, 1);
    mark(s);
}

static void sp_get_tilemap(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    ret_u(c, s ? s->tilemap : 0);
}

static void sp_nothing(NativeCall *c) { (void)c; }

/* ---- collisions -------------------------------------------------------- */
static void sp_set_collide_rect(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    if (!s)
        return;
    s->collide = rect_arg(c, 1);
    s->has_collide = 1;
}

static void sp_get_collide_rect(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    put_rect(c, s && s->has_collide ? s->collide : (Rect){0, 0, 0, 0});
}

static void sp_clear_collide_rect(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    if (s)
        s->has_collide = 0;
}

static int collidable(const Sprite *s)
{
    return s->in_list && s->collisions && s->has_collide && s->collide.w > 0 && s->collide.h > 0;
}

static Rect world_collide(const Sprite *s)
{
    Rect b = bounds(s);
    return (Rect){b.x + s->collide.x, b.y + s->collide.y, s->collide.w, s->collide.h};
}

typedef struct {
    Sprite *other;
    int response, overlaps;
    float ti;
    float move_x, move_y;
    int normal_x, normal_y;
    float touch_x, touch_y;
    Rect self, them;
} Hit;

/* Sweep rect a by (dx, dy) against b: time of first contact in [0, 1],
 * the contact normal and position. Returns 0 when they never touch. */
static int sweep(Rect a, float dx, float dy, Rect b, Hit *hit)
{
    /* Already overlapping? */
    if (a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h) {
        hit->overlaps = 1;
        hit->ti = 0;
        /* Push out along the axis of least penetration. */
        float left = a.x + a.w - b.x, right = b.x + b.w - a.x;
        float up = a.y + a.h - b.y, down = b.y + b.h - a.y;
        float m = fminf(fminf(left, right), fminf(up, down));
        hit->normal_x = m == left ? -1 : m == right ? 1 : 0;
        hit->normal_y = hit->normal_x ? 0 : m == up ? -1 : 1;
        hit->touch_x = a.x + (m == left ? -left : m == right ? right : 0);
        hit->touch_y = a.y + (hit->normal_x ? 0 : m == up ? -up : down);
        return 1;
    }
    float tx_in, tx_out, ty_in, ty_out;
    if (dx > 0) {
        tx_in = (b.x - (a.x + a.w)) / dx;
        tx_out = (b.x + b.w - a.x) / dx;
    } else if (dx < 0) {
        tx_in = (b.x + b.w - a.x) / dx;
        tx_out = (b.x - (a.x + a.w)) / dx;
    } else {
        if (a.x + a.w <= b.x || b.x + b.w <= a.x)
            return 0;
        tx_in = -INFINITY;
        tx_out = INFINITY;
    }
    if (dy > 0) {
        ty_in = (b.y - (a.y + a.h)) / dy;
        ty_out = (b.y + b.h - a.y) / dy;
    } else if (dy < 0) {
        ty_in = (b.y + b.h - a.y) / dy;
        ty_out = (b.y - (a.y + a.h)) / dy;
    } else {
        if (a.y + a.h <= b.y || b.y + b.h <= a.y)
            return 0;
        ty_in = -INFINITY;
        ty_out = INFINITY;
    }
    float t_in = fmaxf(tx_in, ty_in), t_out = fminf(tx_out, ty_out);
    if (t_in >= t_out || t_in < 0 || t_in >= 1)
        return 0;
    /* Edge-only contact (touching, not entering) does not count. */
    hit->overlaps = 0;
    hit->ti = t_in;
    if (tx_in > ty_in) {
        hit->normal_x = dx > 0 ? -1 : 1;
        hit->normal_y = 0;
    } else {
        hit->normal_x = 0;
        hit->normal_y = dy > 0 ? -1 : 1;
    }
    hit->touch_x = a.x + dx * t_in;
    hit->touch_y = a.y + dy * t_in;
    return 1;
}

static int response_for(Sprite *s, Sprite *other)
{
    if (!s->response_fn)
        return RESPONSE_FREEZE;
    uint64_t args[2] = {s->handle, other->handle};
    return (int)native_invoke(nat, s->response_fn, "pp", args, 'i', NULL);
}

/* Resolve a move of s's collide rect to (goal_x, goal_y). Hits go to
 * the out array; returns the count and writes the final rect origin. */
static int resolve(Sprite *s, float goal_x, float goal_y, Hit *out, int max, float *end_x, float *end_y)
{
    Rect r = world_collide(s);
    float gx = goal_x, gy = goal_y;
    int count = 0;
    Sprite *visited[64];
    int nvisited = 0;
    for (int pass = 0; pass < 16; pass++) {
        float dx = gx - r.x, dy = gy - r.y;
        Hit best = {0};
        int found = 0;
        for (int i = 0; i < L.count; i++) {
            Sprite *o = L.list[i];
            if (o == s || !collidable(o))
                continue;
            int seen = 0;
            for (int v = 0; v < nvisited; v++)
                if (visited[v] == o)
                    seen = 1;
            if (seen)
                continue;
            Hit h = {0};
            if (!sweep(r, dx, dy, world_collide(o), &h))
                continue;
            if (!found || h.ti < best.ti) {
                best = h;
                best.other = o;
                found = 1;
            }
        }
        if (!found)
            break;
        if (nvisited < 64)
            visited[nvisited++] = best.other;
        best.response = response_for(s, best.other);
        if (native_error(nat)[0])
            break;
        best.self = r;
        best.them = world_collide(best.other);
        best.move_x = gx - r.x;
        best.move_y = gy - r.y;
        if (best.response == RESPONSE_OVERLAP) {
            if (count < max)
                out[count++] = best;
            continue;
        }
        r.x = best.touch_x;
        r.y = best.touch_y;
        if (best.response == RESPONSE_FREEZE) {
            gx = r.x;
            gy = r.y;
        } else if (best.response == RESPONSE_SLIDE) {
            if (best.normal_x)
                gx = r.x;
            if (best.normal_y)
                gy = r.y;
        } else if (best.response == RESPONSE_BOUNCE) {
            if (best.normal_x)
                gx = r.x - (gx - r.x);
            if (best.normal_y)
                gy = r.y - (gy - r.y);
        }
        if (count < max)
            out[count++] = best;
    }
    *end_x = gx;
    *end_y = gy;
    return count;
}

/* struct SpriteCollisionInfo (76 bytes): sprite, other, responseType,
 * overlaps (u8 + pad), ti, move{x,y}, normal{x,y} (ints), touch{x,y},
 * spriteRect, otherRect. */
static uint32_t write_hits(NativeCall *c, Sprite *s, const Hit *hits, int count)
{
    if (!count)
        return 0;
    uint32_t out = native_alloc(c->native, 76u * (unsigned)count);
    uint8_t *p = out ? native_host(c->native, out, 76u * (unsigned)count) : NULL;
    if (!p)
        return 0;
    for (int i = 0; i < count; i++, p += 76) {
        const Hit *h = &hits[i];
        uint32_t w[19] = {
            s->handle, h->other->handle, (uint32_t)h->response, (uint32_t)h->overlaps,
            float_bits(h->ti), float_bits(h->move_x), float_bits(h->move_y),
            (uint32_t)h->normal_x, (uint32_t)h->normal_y,
            float_bits(h->touch_x), float_bits(h->touch_y),
            float_bits(h->self.x), float_bits(h->self.y), float_bits(h->self.w), float_bits(h->self.h),
            float_bits(h->them.x), float_bits(h->them.y), float_bits(h->them.w), float_bits(h->them.h),
        };
        memcpy(p, w, sizeof w);
    }
    return out;
}

static void collide(NativeCall *c, int move)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    float goal_x = arg_f(c, 1), goal_y = arg_f(c, 2);
    if (!s) {
        put_u32(arg_p(c, 5), 0);
        ret_u(c, 0);
        return;
    }
    Hit hits[32];
    int count = 0;
    float ax = goal_x, ay = goal_y;
    if (collidable(s)) {
        Rect b = bounds(s);
        /* Goal for the collide rect, from the goal for the position. */
        float ox = b.x + s->collide.x - s->x, oy = b.y + s->collide.y - s->y;
        float ex, ey;
        count = resolve(s, goal_x + ox, goal_y + oy, hits, 32, &ex, &ey);
        ax = ex - ox;
        ay = ey - oy;
    }
    if (move) {
        mark(s);
        s->x = ax;
        s->y = ay;
        mark(s);
    }
    put_float(arg_p(c, 3), ax);
    put_float(arg_p(c, 4), ay);
    put_u32(arg_p(c, 5), (uint32_t)count);
    ret_u(c, write_hits(c, s, hits, count));
}

static void sp_check_collisions(NativeCall *c) { collide(c, 0); }
static void sp_move_with_collisions(NativeCall *c) { collide(c, 1); }

/* Return a guest array of sprite handles. */
static void sprite_array(NativeCall *c, Sprite **found, int count, uint32_t len_out)
{
    put_u32(len_out, (uint32_t)count);
    if (!count) {
        ret_u(c, 0);
        return;
    }
    uint32_t out = native_alloc(c->native, 4u * (unsigned)count);
    uint32_t *p = out ? native_host(c->native, out, 4u * (unsigned)count) : NULL;
    for (int i = 0; p && i < count; i++)
        p[i] = found[i]->handle;
    ret_u(c, p ? out : 0);
}

static Sprite **scratch(int n)
{
    static Sprite **buf;
    static int cap;
    if (n > cap) {
        Sprite **grown = realloc(buf, sizeof *grown * (size_t)n);
        if (!grown)
            return NULL;
        buf = grown;
        cap = n;
    }
    return buf;
}

static void sp_query_point(NativeCall *c)
{
    float x = arg_f(c, 0), y = arg_f(c, 1);
    Sprite **found = scratch(L.count + 1);
    int n = 0;
    for (int i = 0; found && i < L.count; i++) {
        if (!collidable(L.list[i]))
            continue;
        Rect r = world_collide(L.list[i]);
        if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h)
            found[n++] = L.list[i];
    }
    sprite_array(c, found, n, arg_p(c, 2));
}

static void sp_query_rect(NativeCall *c)
{
    Rect q = {arg_f(c, 0), arg_f(c, 1), arg_f(c, 2), arg_f(c, 3)};
    Sprite **found = scratch(L.count + 1);
    int n = 0;
    for (int i = 0; found && i < L.count; i++)
        if (collidable(L.list[i]) && intersects(q, world_collide(L.list[i])))
            found[n++] = L.list[i];
    sprite_array(c, found, n, arg_p(c, 4));
}

/* Segment vs rect: entry/exit parameters (Liang-Barsky). */
static int segment_hits(float x1, float y1, float x2, float y2, Rect r, float *t0, float *t1)
{
    float dx = x2 - x1, dy = y2 - y1, lo = 0, hi = 1;
    float p[4] = {-dx, dx, -dy, dy};
    float q[4] = {x1 - r.x, r.x + r.w - x1, y1 - r.y, r.y + r.h - y1};
    for (int i = 0; i < 4; i++) {
        if (p[i] == 0) {
            if (q[i] < 0)
                return 0;
            continue;
        }
        float t = q[i] / p[i];
        if (p[i] < 0) {
            if (t > lo) lo = t;
        } else if (t < hi) {
            hi = t;
        }
    }
    if (lo > hi)
        return 0;
    *t0 = lo;
    *t1 = hi;
    return 1;
}

static void sp_query_line(NativeCall *c)
{
    float x1 = arg_f(c, 0), y1 = arg_f(c, 1), x2 = arg_f(c, 2), y2 = arg_f(c, 3);
    Sprite **found = scratch(L.count + 1);
    int n = 0;
    float t0, t1;
    for (int i = 0; found && i < L.count; i++)
        if (collidable(L.list[i]) && segment_hits(x1, y1, x2, y2, world_collide(L.list[i]), &t0, &t1))
            found[n++] = L.list[i];
    sprite_array(c, found, n, arg_p(c, 4));
}

/* struct SpriteQueryInfo { sprite; ti1, ti2; entryPoint{x,y}; exitPoint{x,y} } */
static void sp_query_line_info(NativeCall *c)
{
    float x1 = arg_f(c, 0), y1 = arg_f(c, 1), x2 = arg_f(c, 2), y2 = arg_f(c, 3);
    int n = 0;
    uint32_t out = L.count ? native_alloc(c->native, 28u * (unsigned)L.count) : 0;
    uint32_t *p = out ? native_host(c->native, out, 28u * (unsigned)L.count) : NULL;
    float t0, t1;
    for (int i = 0; p && i < L.count; i++) {
        if (!collidable(L.list[i]) || !segment_hits(x1, y1, x2, y2, world_collide(L.list[i]), &t0, &t1))
            continue;
        uint32_t *e = p + 7 * n++;
        e[0] = L.list[i]->handle;
        e[1] = float_bits(t0);
        e[2] = float_bits(t1);
        e[3] = float_bits(x1 + (x2 - x1) * t0);
        e[4] = float_bits(y1 + (y2 - y1) * t0);
        e[5] = float_bits(x1 + (x2 - x1) * t1);
        e[6] = float_bits(y1 + (y2 - y1) * t1);
    }
    put_u32(arg_p(c, 4), (uint32_t)n);
    if (!n && out) {
        native_free(c->native, out);
        out = 0;
    }
    ret_u(c, out);
}

static void sp_overlapping(NativeCall *c)
{
    Sprite *s = sprite_of(arg_p(c, 0));
    Sprite **found = scratch(L.count + 1);
    int n = 0;
    if (s && collidable(s)) {
        Rect r = world_collide(s);
        for (int i = 0; found && i < L.count; i++)
            if (L.list[i] != s && collidable(L.list[i]) && intersects(r, world_collide(L.list[i])))
                found[n++] = L.list[i];
    }
    sprite_array(c, found, n, arg_p(c, 1));
}

static void sp_all_overlapping(NativeCall *c)
{
    int cap = 64, n = 0;
    Sprite **pairs = malloc(sizeof *pairs * (size_t)cap);
    for (int i = 0; pairs && i < L.count; i++) {
        if (!collidable(L.list[i]))
            continue;
        for (int j = i + 1; j < L.count; j++) {
            if (!collidable(L.list[j]) || !intersects(world_collide(L.list[i]), world_collide(L.list[j])))
                continue;
            if (n + 2 > cap) {
                cap *= 2;
                Sprite **grown = realloc(pairs, sizeof *pairs * (size_t)cap);
                if (!grown)
                    break;
                pairs = grown;
            }
            pairs[n++] = L.list[i];
            pairs[n++] = L.list[j];
        }
    }
    sprite_array(c, pairs, pairs ? n : 0, arg_p(c, 0));
    free(pairs);
}

static void sp_reset_world(NativeCall *c) { (void)c; }

const NativeBinding native_sprite_bindings[] = {
    {"playdate_sprite_setAlwaysRedraw", sp_set_always_redraw},
    {"playdate_sprite_addDirtyRect", sp_add_dirty_rect},
    {"playdate_sprite_drawSprites", sp_draw_sprites},
    {"playdate_sprite_updateAndDrawSprites", sp_update_and_draw},
    {"playdate_sprite_newSprite", sp_new},
    {"playdate_sprite_freeSprite", sp_free},
    {"playdate_sprite_copy", sp_copy},
    {"playdate_sprite_addSprite", sp_add},
    {"playdate_sprite_removeSprite", sp_remove},
    {"playdate_sprite_removeSprites", sp_remove_sprites},
    {"playdate_sprite_removeAllSprites", sp_remove_all},
    {"playdate_sprite_getSpriteCount", sp_count},
    {"playdate_sprite_setBounds", sp_set_bounds},
    {"playdate_sprite_getBounds", sp_get_bounds},
    {"playdate_sprite_moveTo", sp_move_to},
    {"playdate_sprite_moveBy", sp_move_by},
    {"playdate_sprite_setImage", sp_set_image},
    {"playdate_sprite_getImage", sp_get_image},
    {"playdate_sprite_setSize", sp_set_size},
    {"playdate_sprite_setZIndex", sp_set_z},
    {"playdate_sprite_getZIndex", sp_get_z},
    {"playdate_sprite_setDrawMode", sp_set_draw_mode},
    {"playdate_sprite_setImageFlip", sp_set_flip},
    {"playdate_sprite_getImageFlip", sp_get_flip},
    {"playdate_sprite_setStencil", sp_nothing},
    {"playdate_sprite_setClipRect", sp_set_clip},
    {"playdate_sprite_clearClipRect", sp_clear_clip},
    {"playdate_sprite_setClipRectsInRange", sp_set_clips_in_range},
    {"playdate_sprite_clearClipRectsInRange", sp_clear_clips_in_range},
    {"playdate_sprite_setUpdatesEnabled", sp_set_updates},
    {"playdate_sprite_updatesEnabled", sp_get_updates},
    {"playdate_sprite_setCollisionsEnabled", sp_set_collisions},
    {"playdate_sprite_collisionsEnabled", sp_get_collisions},
    {"playdate_sprite_setVisible", sp_set_visible},
    {"playdate_sprite_isVisible", sp_get_visible},
    {"playdate_sprite_setOpaque", sp_set_opaque},
    {"playdate_sprite_markDirty", sp_mark_dirty},
    {"playdate_sprite_setTag", sp_set_tag},
    {"playdate_sprite_getTag", sp_get_tag},
    {"playdate_sprite_setIgnoresDrawOffset", sp_set_ignores_offset},
    {"playdate_sprite_setUpdateFunction", sp_set_update_fn},
    {"playdate_sprite_setDrawFunction", sp_set_draw_fn},
    {"playdate_sprite_getPosition", sp_get_position},
    {"playdate_sprite_resetCollisionWorld", sp_reset_world},
    {"playdate_sprite_setCollideRect", sp_set_collide_rect},
    {"playdate_sprite_getCollideRect", sp_get_collide_rect},
    {"playdate_sprite_clearCollideRect", sp_clear_collide_rect},
    {"playdate_sprite_setCollisionResponseFunction", sp_set_response_fn},
    {"playdate_sprite_checkCollisions", sp_check_collisions},
    {"playdate_sprite_moveWithCollisions", sp_move_with_collisions},
    {"playdate_sprite_querySpritesAtPoint", sp_query_point},
    {"playdate_sprite_querySpritesInRect", sp_query_rect},
    {"playdate_sprite_querySpritesAlongLine", sp_query_line},
    {"playdate_sprite_querySpriteInfoAlongLine", sp_query_line_info},
    {"playdate_sprite_overlappingSprites", sp_overlapping},
    {"playdate_sprite_allOverlappingSprites", sp_all_overlapping},
    {"playdate_sprite_setStencilPattern", sp_nothing},
    {"playdate_sprite_clearStencil", sp_nothing},
    {"playdate_sprite_setUserdata", sp_set_userdata},
    {"playdate_sprite_getUserdata", sp_get_userdata},
    {"playdate_sprite_setStencilImage", sp_nothing},
    {"playdate_sprite_setCenter", sp_set_center},
    {"playdate_sprite_getCenter", sp_get_center},
    {"playdate_sprite_setTilemap", sp_set_tilemap},
    {"playdate_sprite_getTilemap", sp_get_tilemap},
    {"playdate_sprite_markDirtyRect", sp_mark_dirty_rect},
    {NULL, NULL},
};

void native_sprite_start(void)
{
    memset(&L, 0, sizeof L);
}

static void free_sprite(uint32_t handle, void *ptr)
{
    (void)handle;
    free(ptr);
}

void native_sprite_stop(void)
{
    nobj_each(KIND_SPRITE, free_sprite);
    free(L.list);
    memset(&L, 0, sizeof L);
}
