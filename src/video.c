/* Playdate video (.pdv) for Lua games: playdate.graphics.video.
 *
 * The .pdv layout, as documented by the community
 * (github.com/cranksters/playdate-reverse-engineering, formats/pdv.md)
 * and decoded the same way by FFmpeg's pdv decoder: "Playdate VID", u32 0,
 * u16 frame count, u16 0, float frame rate, u16 width, u16 height; then
 * count+1 u32 entries (offset << 2 | type) and the frame data. Each frame
 * is zlib-compressed 1-bit rows of (width + 7) / 8 bytes, 1 = white.
 * Type 1 is a whole frame (I), type 2 the XOR of the change from the
 * previous frame (P), type 3 both: a u16 length, that many bytes of I
 * data, then the P data. Written for q2-playdate; no Panic code is used. */
#include "video.h"
#include "image.h"
#include "lauxlib.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <zlib.h>

enum { HEADER = 28, MAX_FILE = 32 << 20, MAX_SIDE = 2048, MAX_FRAMES = 65535 };

struct Pdv {
    int width, height, rowbytes, count;
    float rate;
    uint8_t *file;
    size_t size;
    uint32_t *entry;        /* count+1 table entries */
    size_t data;            /* where frame data starts */
    uint8_t *pixels, *scratch;
    int current;            /* frame in pixels, -1 none */
};

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static unsigned le16(const uint8_t *p) { return p[0] | p[1] << 8; }

Pdv *pdv_open(const char *path, char *error, size_t error_size)
{
    FILE *f = fopen(path, "rb");
    struct stat st;
    if (!f || fstat(fileno(f), &st) != 0 || st.st_size < HEADER || st.st_size > MAX_FILE) {
        if (f)
            fclose(f);
        snprintf(error, error_size, "could not open %s", path);
        return NULL;
    }
    Pdv *v = calloc(1, sizeof *v);
    if (v)
        v->file = malloc((size_t)st.st_size);
    if (!v || !v->file || fread(v->file, 1, (size_t)st.st_size, f) != (size_t)st.st_size) {
        fclose(f);
        pdv_close(v);
        snprintf(error, error_size, "could not read %s", path);
        return NULL;
    }
    fclose(f);
    v->size = (size_t)st.st_size;
    const uint8_t *h = v->file;
    if (memcmp(h, "Playdate VID", 12) != 0) {
        snprintf(error, error_size, "%s is not a Playdate video", path);
        pdv_close(v);
        return NULL;
    }
    v->count = (int)le16(h + 16);
    uint32_t rate_bits = le32(h + 20);
    memcpy(&v->rate, &rate_bits, 4);
    v->width = (int)le16(h + 24);
    v->height = (int)le16(h + 26);
    v->rowbytes = (v->width + 7) / 8;
    size_t table = HEADER + 4u * ((size_t)v->count + 1);
    if (!v->count || !v->width || !v->height || v->width > MAX_SIDE || v->height > MAX_SIDE ||
        table > v->size) {
        snprintf(error, error_size, "%s: bad video header", path);
        pdv_close(v);
        return NULL;
    }
    v->entry = malloc(4u * ((size_t)v->count + 1));
    size_t bytes = (size_t)v->rowbytes * (size_t)v->height;
    v->pixels = calloc(1, bytes);
    v->scratch = malloc(bytes);
    if (!v->entry || !v->pixels || !v->scratch) {
        snprintf(error, error_size, "out of memory");
        pdv_close(v);
        return NULL;
    }
    for (int i = 0; i <= v->count; i++)
        v->entry[i] = le32(h + HEADER + 4 * i);
    v->data = table;
    v->current = -1;
    return v;
}

void pdv_close(Pdv *v)
{
    if (!v)
        return;
    free(v->file);
    free(v->entry);
    free(v->pixels);
    free(v->scratch);
    free(v);
}

int pdv_width(const Pdv *v) { return v->width; }
int pdv_height(const Pdv *v) { return v->height; }
int pdv_rowbytes(const Pdv *v) { return v->rowbytes; }
int pdv_frame_count(const Pdv *v) { return v->count; }
float pdv_frame_rate(const Pdv *v) { return v->rate; }

static int frame_type(const Pdv *v, int n) { return (int)(v->entry[n] & 3); }

/* Frame n's stored bytes. The next entry with data marks its end. */
static int frame_bytes(const Pdv *v, int n, const uint8_t **data, size_t *length)
{
    size_t start = v->data + (v->entry[n] >> 2);
    size_t end = v->size;
    for (int k = n + 1; k <= v->count; k++) {
        size_t next = v->data + (v->entry[k] >> 2);
        if (next > start) {
            end = next;
            break;
        }
    }
    if (start > v->size || end > v->size || end <= start)
        return -1;
    *data = v->file + start;
    *length = end - start;
    return 0;
}

static int inflate_to(const uint8_t *in, size_t length, uint8_t *out, size_t out_size)
{
    uLongf size = (uLongf)out_size;
    int z = uncompress(out, &size, in, (uLong)length);
    if (z != Z_OK && z != Z_BUF_ERROR)
        return -1;
    if (size < out_size)
        memset(out + size, 0xff, out_size - size);
    return 0;
}

/* Apply frame n: whole = 1 takes its I data (types 1 and 3), else its P
 * data XORed onto the frame before (types 2 and 3). */
static int apply(Pdv *v, int n, int whole)
{
    size_t bytes = (size_t)v->rowbytes * (size_t)v->height;
    const uint8_t *data;
    size_t length;
    int type = frame_type(v, n);
    if (type == 0 || frame_bytes(v, n, &data, &length) != 0)
        return -1;
    if (type == 3) {
        if (length < 2)
            return -1;
        size_t ilen = le16(data);
        if (2 + ilen > length)
            return -1;
        if (whole)
            return inflate_to(data + 2, ilen, v->pixels, bytes);
        data += 2 + ilen;
        length -= 2 + ilen;
    } else if (type == 1) {
        return inflate_to(data, length, v->pixels, bytes);
    } else if (whole) {
        return -1;
    }
    if (inflate_to(data, length, v->scratch, bytes) != 0)
        return -1;
    for (size_t i = 0; i < bytes; i++)
        v->pixels[i] ^= v->scratch[i];
    return 0;
}

const uint8_t *pdv_frame(Pdv *v, int n)
{
    if (n < 0 || n >= v->count)
        return NULL;
    if (n == v->current)
        return v->pixels;
    int start;
    if (v->current >= 0 && n == v->current + 1) {
        start = n;
        int type = frame_type(v, n);
        if (apply(v, n, type == 1) != 0)
            goto broken;
        v->current = n;
        return v->pixels;
    }
    /* Seek: back to the nearest whole frame, then forward. */
    for (start = n; start > 0 && frame_type(v, start) != 1 && frame_type(v, start) != 3; start--)
        ;
    if (frame_type(v, start) == 2) {
        memset(v->pixels, 0xff, (size_t)v->rowbytes * (size_t)v->height);
        if (apply(v, start, 0) != 0)
            goto broken;
    } else if (apply(v, start, 1) != 0) {
        goto broken;
    }
    for (int k = start + 1; k <= n; k++)
        if (apply(v, k, frame_type(v, k) == 1) != 0)
            goto broken;
    v->current = n;
    return v->pixels;
broken:
    v->current = -1;
    return NULL;
}

/* ---- Lua: playdate.graphics.video ----------------------------------------- */
#define REG_VIDEO "q2.video"

typedef struct {
    Pdv *pdv;
    int context;    /* registry ref of the image, LUA_NOREF for the screen */
} LuaVideo;

extern DrawTarget *gfx_target(void);

static LuaVideo *check_video(lua_State *lua)
{
    LuaVideo *v = luaL_checkudata(lua, 1, REG_VIDEO);
    if (!v->pdv)
        luaL_error(lua, "video is closed");
    return v;
}

static int video_new(lua_State *lua)
{
    const char *name = luaL_checkstring(lua, 1);
    if (strstr(name, ".."))
        return luaL_error(lua, "invalid video path");
    char path[1200], error[256];
    if (image_resolve_path(name, ".pdv", path, sizeof path) != 0) {
        lua_pushnil(lua);
        lua_pushfstring(lua, "could not find video %s", name);
        return 2;
    }
    Pdv *pdv = pdv_open(path, error, sizeof error);
    if (!pdv) {
        lua_pushnil(lua);
        lua_pushstring(lua, error);
        return 2;
    }
    LuaVideo *v = lua_newuserdata(lua, sizeof *v);
    v->pdv = pdv;
    v->context = LUA_NOREF;
    luaL_setmetatable(lua, REG_VIDEO);
    return 1;
}

static int video_gc(lua_State *lua)
{
    LuaVideo *v = luaL_checkudata(lua, 1, REG_VIDEO);
    pdv_close(v->pdv);
    v->pdv = NULL;
    luaL_unref(lua, LUA_REGISTRYINDEX, v->context);
    v->context = LUA_NOREF;
    return 0;
}

static int video_size(lua_State *lua)
{
    LuaVideo *v = check_video(lua);
    lua_pushinteger(lua, pdv_width(v->pdv));
    lua_pushinteger(lua, pdv_height(v->pdv));
    return 2;
}

static int video_count(lua_State *lua)
{
    lua_pushinteger(lua, pdv_frame_count(check_video(lua)->pdv));
    return 1;
}

static int video_rate(lua_State *lua)
{
    lua_pushnumber(lua, pdv_frame_rate(check_video(lua)->pdv));
    return 1;
}

static int video_set_context(lua_State *lua)
{
    LuaVideo *v = check_video(lua);
    image_check(lua, 2);
    luaL_unref(lua, LUA_REGISTRYINDEX, v->context);
    lua_pushvalue(lua, 2);
    v->context = luaL_ref(lua, LUA_REGISTRYINDEX);
    return 0;
}

static int video_get_context(lua_State *lua)
{
    LuaVideo *v = check_video(lua);
    if (v->context == LUA_NOREF) {
        Image *img = image_new_blank(pdv_width(v->pdv), pdv_height(v->pdv), 1);
        if (!img)
            return luaL_error(lua, "out of memory");
        image_push(lua, img);
        free(img);
        lua_pushvalue(lua, -1);
        v->context = luaL_ref(lua, LUA_REGISTRYINDEX);
        return 1;
    }
    lua_rawgeti(lua, LUA_REGISTRYINDEX, v->context);
    return 1;
}

static int video_use_screen(lua_State *lua)
{
    LuaVideo *v = check_video(lua);
    luaL_unref(lua, LUA_REGISTRYINDEX, v->context);
    v->context = LUA_NOREF;
    return 0;
}

static int video_render(lua_State *lua)
{
    LuaVideo *v = check_video(lua);
    int n = (int)luaL_checkinteger(lua, 2);
    const uint8_t *bits = pdv_frame(v->pdv, n);
    if (!bits)
        return luaL_error(lua, "could not decode video frame %d", n);
    int w = pdv_width(v->pdv), h = pdv_height(v->pdv), rb = pdv_rowbytes(v->pdv);
    if (v->context == LUA_NOREF) {
        DrawTarget *t = gfx_target();
        for (int y = 0; y < h && y < t->height; y++)
            for (int x = 0; x < w && x < t->width; x++)
                image_set_pixel(t, x, y, (bits[y * rb + x / 8] >> (7 - x % 8)) & 1);
        return 0;
    }
    lua_rawgeti(lua, LUA_REGISTRYINDEX, v->context);
    Image *img = image_check(lua, -1);
    /* Write the whole bitmap: a trimmed image's offset is dropped. */
    DrawTarget t = {img->bitmap, img->mask, img->bw, img->bh, img->rowbytes, 1, 0};
    for (int y = 0; y < h && y < img->bh; y++) {
        if (img->bw == w && img->rowbytes >= rb && !img->xoff) {
            memcpy(img->bitmap + (size_t)y * (size_t)img->rowbytes, bits + (size_t)y * (size_t)rb, (size_t)rb);
            if (img->mask)
                memset(img->mask + (size_t)y * (size_t)img->rowbytes, 0xff, (size_t)rb);
            continue;
        }
        for (int x = 0; x < w && x < img->bw; x++)
            image_set_pixel(&t, x, y, (bits[y * rb + x / 8] >> (7 - x % 8)) & 1);
    }
    lua_pop(lua, 1);
    return 0;
}

void video_install(lua_State *lua)
{
    static const luaL_Reg methods[] = {
        {"getSize", video_size}, {"getFrameCount", video_count}, {"getFrameRate", video_rate},
        {"setContext", video_set_context}, {"getContext", video_get_context},
        {"useScreenContext", video_use_screen}, {"renderFrame", video_render},
        {NULL, NULL},
    };
    luaL_newmetatable(lua, REG_VIDEO);
    lua_newtable(lua);
    luaL_setfuncs(lua, methods, 0);
    lua_setfield(lua, -2, "__index");
    lua_pushcfunction(lua, video_gc);
    lua_setfield(lua, -2, "__gc");
    lua_pop(lua, 1);

    lua_getfield(lua, -1, "graphics");
    lua_newtable(lua);
    lua_pushcfunction(lua, video_new);
    lua_setfield(lua, -2, "new");
    lua_setfield(lua, -2, "video");
    lua_pop(lua, 1);
}
