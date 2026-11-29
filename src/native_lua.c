/* playdate->lua for games that mix Lua and C: a pdex.bin whose C code
 * registers functions and classes for the main.pdz Lua code to call.
 *
 * The Lua side is the player's own Lua runtime (card.c); a registered C
 * function becomes a Lua closure that runs the game's lua_CFunction under
 * Unicorn with the calling Lua state current, so getArg* read that call's
 * arguments and push* push its results. Objects (pushObject) are full
 * userdata holding the game's pointer, with the class's metatable.
 *
 * Both sides draw to one screen. Lua draws into the card's logical frame
 * buffer and C into the native frame buffer (guest memory), so a C call
 * that touches the frame first copies the Lua screen in, and on return
 * the bytes it changed are copied back out.
 *
 * The behaviour follows Panic's published "Inside Playdate with C"
 * documentation; no Panic code is used. */
#include "native_api.h"
#include "native_lua.h"
#include "image.h"
#include "lauxlib.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* enum LuaType */
enum { T_NIL, T_BOOL, T_INT, T_FLOAT, T_STRING, T_TABLE, T_FUNCTION, T_THREAD, T_OBJECT };
/* enum l_valtype */
enum { V_INT, V_FLOAT, V_STR };

enum { KIND_LUAOBJ = 110 };
#define REG_CLASSES "q2.native.classes"     /* class name -> metatable */
#define REG_OBJECT "q2.native.object"       /* marks userdata made by pushObject */

/* What the game sees as a LuaUDObject*: a handle for this. */
typedef struct {
    lua_State *lua;
    int self;           /* registry ref while retained */
    int retains;
} LuaObj;

/* The userdata block behind each object. */
typedef struct {
    uint32_t object;    /* the game's pointer */
    uint32_t handle;    /* its LuaUDObject handle */
} Udata;

/* The Lua call a C function is answering. */
typedef struct {
    lua_State *lua;
    int base;           /* stack index of argument 1, less one */
    int nargs;
    uint32_t strings[32];   /* guest copies made by getArgString/Bytes */
    int string_count;
} Frame;

static lua_State *root;     /* the game's Lua state, between calls */
static Frame *frame;        /* the innermost call, or NULL */
static const NativeScreen *screen;
static int pulled;          /* the native frame holds the Lua screen */
static int frame_exposed;   /* the game has a frame pointer (getFrame) */
static uint8_t shadow[LCD_ROWS * LCD_ROWSIZE];

/* ---- the shared screen ------------------------------------------------ */
void native_lua_touch_frame(void)
{
    if (!root || !screen || pulled)
        return;
    uint8_t *packed = native_gfx_frame();
    if (!packed)
        return;
    screen->pull(packed);
    memcpy(shadow, packed, sizeof shadow);
    pulled = 1;
}

void native_lua_expose_frame(void)
{
    frame_exposed = 1;
    native_lua_touch_frame();
}

/* After C code ran: copy what it changed back to the Lua screen. */
static void push_screen(void)
{
    if (!pulled)
        return;
    pulled = 0;
    const uint8_t *packed = native_gfx_frame();
    if (!packed || !memcmp(packed, shadow, sizeof shadow))
        return;
    screen->push(packed, shadow);
}

/* ---- helpers ------------------------------------------------------------ */
static lua_State *L(void) { return frame ? frame->lua : root; }

static int index_of(int pos) { return frame ? frame->base + pos : pos; }

static void put32(uint32_t address, uint32_t value)
{
    uint8_t *p = address ? native_host(nat, address, 4) : NULL;
    if (p)
        memcpy(p, &value, 4);
}

static uint32_t get32(uint32_t address)
{
    uint8_t *p = address ? native_host(nat, address, 4) : NULL;
    uint32_t v = 0;
    if (p)
        memcpy(&v, p, 4);
    return v;
}

static void set_err(uint32_t out, const char *message)
{
    static uint32_t guest;
    if (!out)
        return;
    if (!message) {
        put32(out, 0);
        return;
    }
    if (guest)
        native_free(nat, guest);
    guest = native_strdup(nat, message);
    put32(out, guest);
}

/* Walk or create the tables of a dotted name ("lib3d.scene"), leaving the
 * table that holds the last part on the stack; returns the last part. */
static const char *open_path(lua_State *lua, const char *name, char *last, size_t size)
{
    lua_pushglobaltable(lua);
    const char *dot;
    while ((dot = strchr(name, '.')) != NULL) {
        size_t n = (size_t)(dot - name);
        if (!n || n >= size)
            return NULL;
        memcpy(last, name, n);
        last[n] = 0;
        lua_getfield(lua, -1, last);
        if (!lua_istable(lua, -1)) {
            lua_pop(lua, 1);
            lua_newtable(lua);
            lua_pushvalue(lua, -1);
            lua_setfield(lua, -3, last);
        }
        lua_remove(lua, -2);
        name = dot + 1;
    }
    if (!*name || strlen(name) >= size)
        return NULL;
    snprintf(last, size, "%s", name);
    return last;
}

/* ---- calling C from Lua ------------------------------------------------- */
static int run_c(lua_State *lua, uint32_t function)
{
    if (!nat)
        return luaL_error(lua, "the game's C code is not running");
    Frame here = {lua, 0, lua_gettop(lua), {0}, 0};
    Frame *outer = frame;
    frame = &here;
    if (frame_exposed)
        native_lua_touch_frame();
    uint64_t args[1] = {0x00000001u};   /* lua_State*: opaque to games */
    int results = (int)native_invoke(nat, function, "p", args, 'i', NULL);
    push_screen();
    for (int i = 0; i < here.string_count; i++)
        native_free(nat, here.strings[i]);
    frame = outer;
    if (native_error(nat)[0])
        return luaL_error(lua, "%s", native_error(nat));
    int top = lua_gettop(lua) - here.nargs;
    if (results < 0)
        results = 0;
    if (results > top)
        results = top;
    return results;
}

static int c_closure(lua_State *lua)
{
    return run_c(lua, (uint32_t)lua_tointeger(lua, lua_upvalueindex(1)));
}

static void push_c(lua_State *lua, uint32_t function)
{
    lua_pushinteger(lua, function);
    lua_pushcclosure(lua, c_closure, 1);
}

/* __gc for objects: the class's own __gc (upvalue 1, may be 0), then the handle. */
static int object_gc(lua_State *lua)
{
    Udata *ud = lua_touserdata(lua, 1);
    if (!ud)
        return 0;
    uint32_t game_gc = (uint32_t)lua_tointeger(lua, lua_upvalueindex(1));
    if (game_gc && nat) {
        lua_settop(lua, 1);
        run_c(lua, game_gc);
    }
    LuaObj *o = nat ? nobj_get(ud->handle, KIND_LUAOBJ) : NULL;
    if (o) {
        nobj_free(ud->handle, KIND_LUAOBJ);
        free(o);
    }
    ud->handle = 0;
    return 0;
}

/* ---- playdate->lua ------------------------------------------------------ */
static void l_add_function(NativeCall *c)
{
    lua_State *lua = L();
    char last[128];
    const char *name = arg_s(c, 1);
    if (!lua || !name || !open_path(lua, name, last, sizeof last)) {
        if (lua && name)
            lua_pop(lua, 1);
        set_err(arg_p(c, 2), "invalid function name");
        ret_i(c, 0);
        return;
    }
    push_c(lua, arg_p(c, 0));
    lua_setfield(lua, -2, last);
    lua_pop(lua, 1);
    set_err(arg_p(c, 2), NULL);
    ret_i(c, 1);
}

static void l_register_class(NativeCall *c)
{
    lua_State *lua = L();
    const char *name = arg_s(c, 0);
    uint32_t reg = arg_p(c, 1), vals = arg_p(c, 2);
    int is_static = arg_i(c, 3);
    char last[128];
    if (!lua || !name || !open_path(lua, name, last, sizeof last)) {
        if (lua && name)
            lua_pop(lua, 1);
        set_err(arg_p(c, 4), "invalid class name");
        ret_i(c, 0);
        return;
    }
    int holder = lua_gettop(lua);
    lua_newtable(lua);
    int table = lua_gettop(lua);
    uint32_t game_gc = 0;
    for (int i = 0; reg && i < 256; i++) {
        uint32_t entry = reg + 8u * (uint32_t)i;
        uint32_t fname = get32(entry), fn = get32(entry + 4);
        const char *field = fname ? native_string(nat, fname) : NULL;
        if (!field)
            break;
        if (!strcmp(field, "__gc")) {
            game_gc = fn;
            continue;
        }
        push_c(lua, fn);
        lua_setfield(lua, table, field);
    }
    for (int i = 0; vals && i < 256; i++) {
        uint32_t entry = vals + 12u * (uint32_t)i;
        uint32_t vname = get32(entry);
        const char *field = vname ? native_string(nat, vname) : NULL;
        if (!field)
            break;
        uint32_t type = get32(entry + 4), v = get32(entry + 8);
        if (type == V_INT)
            lua_pushinteger(lua, (int32_t)v);
        else if (type == V_FLOAT)
            lua_pushnumber(lua, bits_float(v));
        else {
            const char *s = v ? native_string(nat, v) : NULL;
            lua_pushstring(lua, s ? s : "");
        }
        lua_setfield(lua, table, field);
    }
    if (!is_static) {
        /* Objects of the class index the class table. */
        lua_getfield(lua, table, "__index");
        if (lua_isnil(lua, -1)) {
            lua_pushvalue(lua, table);
            lua_setfield(lua, table, "__index");
        }
        lua_pop(lua, 1);
        lua_pushinteger(lua, game_gc);
        lua_pushcclosure(lua, object_gc, 1);
        lua_setfield(lua, table, "__gc");
        lua_pushstring(lua, name);
        lua_setfield(lua, table, "__name");
        luaL_getsubtable(lua, LUA_REGISTRYINDEX, REG_CLASSES);
        lua_pushvalue(lua, table);
        lua_setfield(lua, -2, name);
        lua_pop(lua, 1);
    }
    lua_setfield(lua, holder, last);
    lua_settop(lua, holder - 1);
    set_err(arg_p(c, 4), NULL);
    ret_i(c, 1);
}

static void l_push_function(NativeCall *c)
{
    if (L())
        push_c(L(), arg_p(c, 0));
}

/* For a class's __index: look the key (argument 2) up in the object's
 * metatable first. */
static void l_index_metatable(NativeCall *c)
{
    lua_State *lua = L();
    ret_i(c, 0);
    if (!lua || !frame || !lua_getmetatable(lua, index_of(1)))
        return;
    lua_pushvalue(lua, index_of(2));
    lua_rawget(lua, -2);
    if (lua_isnil(lua, -1)) {
        lua_pop(lua, 2);
        return;
    }
    lua_remove(lua, -2);
    ret_i(c, 1);
}

static void l_nothing(NativeCall *c) { (void)c; }

static void l_arg_count(NativeCall *c) { ret_i(c, frame ? frame->nargs : 0); }

static int is_object(lua_State *lua, int index)
{
    if (lua_type(lua, index) != LUA_TUSERDATA || !lua_getmetatable(lua, index))
        return 0;
    lua_getfield(lua, -1, "__name");
    luaL_getsubtable(lua, LUA_REGISTRYINDEX, REG_CLASSES);
    lua_pushvalue(lua, -2);
    lua_rawget(lua, -2);
    int ok = lua_rawequal(lua, -1, -4);
    lua_pop(lua, 4);
    return ok;
}

static void l_arg_type(NativeCall *c)
{
    lua_State *lua = L();
    int k = index_of(arg_i(c, 0));
    uint32_t out_class = arg_p(c, 1);
    int type = T_NIL;
    if (lua && frame && arg_i(c, 0) >= 1 && arg_i(c, 0) <= frame->nargs) {
        switch (lua_type(lua, k)) {
        case LUA_TBOOLEAN: type = T_BOOL; break;
        case LUA_TNUMBER: type = lua_isinteger(lua, k) ? T_INT : T_FLOAT; break;
        case LUA_TSTRING: type = T_STRING; break;
        case LUA_TTABLE: type = T_TABLE; break;
        case LUA_TFUNCTION: type = T_FUNCTION; break;
        case LUA_TTHREAD: type = T_THREAD; break;
        case LUA_TUSERDATA: case LUA_TLIGHTUSERDATA: type = T_OBJECT; break;
        }
    }
    if (out_class) {
        uint32_t name = 0;
        if (type == T_OBJECT && lua_getmetatable(lua, k)) {
            lua_getfield(lua, -1, "__name");
            const char *s = lua_tostring(lua, -1);
            if (s && frame->string_count < 32)
                name = frame->strings[frame->string_count++] = native_strdup(nat, s);
            lua_pop(lua, 2);
        }
        put32(out_class, name);
    }
    ret_i(c, type);
}

static int arg_valid(int pos) { return L() && frame && pos >= 1 && pos <= frame->nargs; }

static void l_arg_is_nil(NativeCall *c)
{
    int pos = arg_i(c, 0);
    ret_i(c, !arg_valid(pos) || lua_isnil(L(), index_of(pos)));
}

static void l_arg_bool(NativeCall *c)
{
    int pos = arg_i(c, 0);
    ret_i(c, arg_valid(pos) && lua_toboolean(L(), index_of(pos)));
}

static void l_arg_int(NativeCall *c)
{
    int pos = arg_i(c, 0);
    lua_State *lua = L();
    if (!arg_valid(pos)) {
        ret_i(c, 0);
        return;
    }
    int k = index_of(pos);
    ret_i(c, lua_isinteger(lua, k) ? (int32_t)lua_tointeger(lua, k) : (int32_t)lua_tonumber(lua, k));
}

static void l_arg_float(NativeCall *c)
{
    int pos = arg_i(c, 0);
    ret_f(c, arg_valid(pos) ? (float)lua_tonumber(L(), index_of(pos)) : 0.0f);
}

static uint32_t guest_bytes(const char *s, size_t n)
{
    if (!frame || frame->string_count >= 32)
        return 0;
    uint32_t g = native_alloc(nat, n + 1);
    uint8_t *p = g ? native_host(nat, g, n + 1) : NULL;
    if (!p)
        return 0;
    memcpy(p, s, n);
    p[n] = 0;
    frame->strings[frame->string_count++] = g;
    return g;
}

static void l_arg_string(NativeCall *c)
{
    int pos = arg_i(c, 0);
    size_t n = 0;
    const char *s = arg_valid(pos) && lua_type(L(), index_of(pos)) == LUA_TSTRING
                    ? lua_tolstring(L(), index_of(pos), &n) : NULL;
    ret_u(c, s ? guest_bytes(s, n) : 0);
}

static void l_arg_bytes(NativeCall *c)
{
    int pos = arg_i(c, 0);
    size_t n = 0;
    const char *s = arg_valid(pos) && lua_type(L(), index_of(pos)) == LUA_TSTRING
                    ? lua_tolstring(L(), index_of(pos), &n) : NULL;
    put32(arg_p(c, 1), s ? (uint32_t)n : 0);
    ret_u(c, s ? guest_bytes(s, n) : 0);
}

static void l_arg_object(NativeCall *c)
{
    int pos = arg_i(c, 0);
    const char *type = arg_p(c, 1) ? arg_s(c, 1) : NULL;
    uint32_t out = arg_p(c, 2);
    ret_u(c, 0);
    put32(out, 0);
    lua_State *lua = L();
    if (!arg_valid(pos) || !is_object(lua, index_of(pos)))
        return;
    int k = index_of(pos);
    if (type) {
        lua_getmetatable(lua, k);
        lua_getfield(lua, -1, "__name");
        int same = lua_tostring(lua, -1) && !strcmp(lua_tostring(lua, -1), type);
        lua_pop(lua, 2);
        if (!same)
            return;
    }
    Udata *ud = lua_touserdata(lua, k);
    put32(out, ud->handle);
    ret_u(c, ud->object);
}

/* Bitmaps cross as copies: the Lua side has its own image objects. */
static void l_get_bitmap(NativeCall *c)
{
    int pos = arg_i(c, 0);
    ret_u(c, 0);
    lua_State *lua = L();
    if (!arg_valid(pos) || !image_is(lua, index_of(pos)))
        return;
    Image *img = lua_touserdata(lua, index_of(pos));
    uint32_t handle = native_bitmap_new(img->width, img->height, 0, img->mask != NULL);
    Image *dst = handle ? native_bitmap(handle) : NULL;
    if (!dst)
        return;
    DrawTarget t = {dst->bitmap, dst->mask, dst->width, dst->height, dst->rowbytes, 1, 0};
    draw_target_clear(&t, img->mask ? 2 : 1);
    image_blit(&t, img, 0, 0, 0, 0, 0, 0, 1, 0, 0, -1, -1);
    ret_u(c, handle);
}

static void l_push_bitmap(NativeCall *c)
{
    lua_State *lua = L();
    Image *src = native_bitmap(arg_p(c, 0));
    if (!lua)
        return;
    Image *copy = src ? image_copy(src) : NULL;
    if (!copy) {
        lua_pushnil(lua);
        return;
    }
    image_push(lua, copy);
    free(copy);
}

static void l_get_sprite(NativeCall *c) { ret_u(c, 0); }
static void l_push_nil(NativeCall *c) { (void)c; if (L()) lua_pushnil(L()); }
static void l_push_bool(NativeCall *c) { if (L()) lua_pushboolean(L(), arg_i(c, 0)); }
static void l_push_int(NativeCall *c) { if (L()) lua_pushinteger(L(), arg_i(c, 0)); }
static void l_push_float(NativeCall *c) { if (L()) lua_pushnumber(L(), arg_f(c, 0)); }

static void l_push_string(NativeCall *c)
{
    const char *s = arg_p(c, 0) ? arg_s(c, 0) : NULL;
    if (!L())
        return;
    if (s)
        lua_pushstring(L(), s);
    else
        lua_pushnil(L());
}

static void l_push_bytes(NativeCall *c)
{
    uint32_t n = arg_u(c, 1);
    const char *p = n ? native_host(nat, arg_p(c, 0), n) : "";
    if (L())
        lua_pushlstring(L(), p ? p : "", p ? n : 0);
}

static void l_push_object(NativeCall *c)
{
    lua_State *lua = L();
    const char *type = arg_s(c, 1);
    int values = arg_i(c, 2);
    ret_u(c, 0);
    if (!lua || !type)
        return;
    if (values < 0)
        values = 0;
    LuaObj *o = calloc(1, sizeof *o);
    uint32_t handle = o ? nobj_new(KIND_LUAOBJ, o) : 0;
    if (!handle) {
        free(o);
        lua_pushnil(lua);
        return;
    }
    o->lua = lua;
    o->self = LUA_NOREF;
    Udata *ud = lua_newuserdatauv(lua, sizeof *ud, values);
    ud->object = arg_p(c, 0);
    ud->handle = handle;
    luaL_getsubtable(lua, LUA_REGISTRYINDEX, REG_CLASSES);
    lua_getfield(lua, -1, type);
    lua_remove(lua, -2);
    if (lua_istable(lua, -1))
        lua_setmetatable(lua, -2);
    else
        lua_pop(lua, 1);
    ret_u(c, handle);
}

/* Find the userdata of an object handle: pushes it (or nothing). */
static LuaObj *object_of(uint32_t handle) { return nobj_get(handle, KIND_LUAOBJ); }

static void l_retain(NativeCall *c)
{
    LuaObj *o = object_of(arg_p(c, 0));
    ret_u(c, arg_p(c, 0));
    if (!o || !frame)
        return;
    if (o->retains++ == 0) {
        /* The object is usually argument 1 or the value just pushed. */
        lua_State *lua = L();
        for (int k = lua_gettop(lua); k >= 1; k--) {
            Udata *ud = lua_type(lua, k) == LUA_TUSERDATA ? lua_touserdata(lua, k) : NULL;
            if (ud && is_object(lua, k) && ud->handle == arg_p(c, 0)) {
                lua_pushvalue(lua, k);
                o->self = luaL_ref(lua, LUA_REGISTRYINDEX);
                return;
            }
        }
    }
}

static void l_release(NativeCall *c)
{
    LuaObj *o = object_of(arg_p(c, 0));
    if (!o || o->retains <= 0)
        return;
    if (--o->retains == 0 && o->self != LUA_NOREF) {
        luaL_unref(root ? root : o->lua, LUA_REGISTRYINDEX, o->self);
        o->self = LUA_NOREF;
    }
}

/* Push the object's userdata: from its registry ref, or the stack. */
static int push_object(lua_State *lua, uint32_t handle)
{
    LuaObj *o = object_of(handle);
    if (!o)
        return 0;
    if (o->self != LUA_NOREF) {
        lua_rawgeti(lua, LUA_REGISTRYINDEX, o->self);
        return 1;
    }
    for (int k = lua_gettop(lua); k >= 1; k--) {
        Udata *ud = lua_type(lua, k) == LUA_TUSERDATA ? lua_touserdata(lua, k) : NULL;
        if (ud && is_object(lua, k) && ud->handle == handle) {
            lua_pushvalue(lua, k);
            return 1;
        }
    }
    return 0;
}

static void l_set_user_value(NativeCall *c)
{
    lua_State *lua = L();
    if (!lua || lua_gettop(lua) < 1)
        return;
    if (!push_object(lua, arg_p(c, 0))) {
        lua_pop(lua, 1);
        return;
    }
    lua_insert(lua, -2);
    lua_setiuservalue(lua, -2, (int)arg_u(c, 1));
    lua_pop(lua, 1);
}

static void l_get_user_value(NativeCall *c)
{
    lua_State *lua = L();
    ret_i(c, T_NIL);
    if (!lua)
        return;
    if (!push_object(lua, arg_p(c, 0))) {
        lua_pushnil(lua);
        return;
    }
    int t = lua_getiuservalue(lua, -1, (int)arg_u(c, 1));
    lua_remove(lua, -2);
    switch (t) {
    case LUA_TBOOLEAN: ret_i(c, T_BOOL); break;
    case LUA_TNUMBER: ret_i(c, lua_isinteger(lua, -1) ? T_INT : T_FLOAT); break;
    case LUA_TSTRING: ret_i(c, T_STRING); break;
    case LUA_TTABLE: ret_i(c, T_TABLE); break;
    case LUA_TFUNCTION: ret_i(c, T_FUNCTION); break;
    case LUA_TUSERDATA: ret_i(c, T_OBJECT); break;
    }
}

static int call_lua(NativeCall *c, const char *name, int nargs, uint32_t out_err)
{
    lua_State *lua = L();
    if (!lua || !name) {
        set_err(out_err, "no Lua state");
        return 0;
    }
    if (nargs < 0 || nargs > lua_gettop(lua))
        nargs = 0;
    /* Look the (possibly dotted) name up from the globals. */
    lua_pushglobaltable(lua);
    char part[128];
    const char *p = name;
    for (;;) {
        const char *dot = strchr(p, '.');
        size_t n = dot ? (size_t)(dot - p) : strlen(p);
        if (n >= sizeof part) {
            lua_pop(lua, 1);
            lua_pushnil(lua);
            break;
        }
        memcpy(part, p, n);
        part[n] = 0;
        if (lua_istable(lua, -1))
            lua_getfield(lua, -1, part);
        else
            lua_pushnil(lua);
        lua_remove(lua, -2);
        if (!dot)
            break;
        p = dot + 1;
    }
    if (!lua_isfunction(lua, -1)) {
        lua_pop(lua, 1 + nargs);
        char message[192];
        snprintf(message, sizeof message, "%s is not a function", name);
        set_err(out_err, message);
        return 0;
    }
    lua_insert(lua, -1 - nargs);
    /* The Lua code may draw: let it see what C drew so far. */
    push_screen();
    if (lua_pcall(lua, nargs, 0, 0) != LUA_OK) {
        set_err(out_err, lua_tostring(lua, -1));
        lua_pop(lua, 1);
        return 0;
    }
    (void)c;
    set_err(out_err, NULL);
    return 1;
}

static void l_call_function(NativeCall *c)
{
    ret_i(c, call_lua(c, arg_s(c, 0), arg_i(c, 1), arg_p(c, 2)));
}

static void l_call_function_deprecated(NativeCall *c)
{
    call_lua(c, arg_s(c, 0), arg_i(c, 1), 0);
}

const NativeBinding native_lua_bindings[] = {
    {"playdate_lua_addFunction", l_add_function},
    {"playdate_lua_registerClass", l_register_class},
    {"playdate_lua_pushFunction", l_push_function},
    {"playdate_lua_indexMetatable", l_index_metatable},
    {"playdate_lua_stop", l_nothing},
    {"playdate_lua_start", l_nothing},
    {"playdate_lua_getArgCount", l_arg_count},
    {"playdate_lua_getArgType", l_arg_type},
    {"playdate_lua_argIsNil", l_arg_is_nil},
    {"playdate_lua_getArgBool", l_arg_bool},
    {"playdate_lua_getArgInt", l_arg_int},
    {"playdate_lua_getArgFloat", l_arg_float},
    {"playdate_lua_getArgString", l_arg_string},
    {"playdate_lua_getArgBytes", l_arg_bytes},
    {"playdate_lua_getArgObject", l_arg_object},
    {"playdate_lua_getBitmap", l_get_bitmap},
    {"playdate_lua_getSprite", l_get_sprite},
    {"playdate_lua_pushNil", l_push_nil},
    {"playdate_lua_pushBool", l_push_bool},
    {"playdate_lua_pushInt", l_push_int},
    {"playdate_lua_pushFloat", l_push_float},
    {"playdate_lua_pushString", l_push_string},
    {"playdate_lua_pushBytes", l_push_bytes},
    {"playdate_lua_pushBitmap", l_push_bitmap},
    {"playdate_lua_pushSprite", l_push_nil},
    {"playdate_lua_pushObject", l_push_object},
    {"playdate_lua_retainObject", l_retain},
    {"playdate_lua_releaseObject", l_release},
    {"playdate_lua_setUserValue", l_set_user_value},
    {"playdate_lua_getUserValue", l_get_user_value},
    {"playdate_lua_callFunction_deprecated", l_call_function_deprecated},
    {"playdate_lua_callFunction", l_call_function},
    {NULL, NULL},
};

int native_lua_attach(lua_State *lua, const NativeScreen *shared)
{
    root = lua;
    screen = shared;
    frame = NULL;
    pulled = frame_exposed = 0;
    native_event(nat, NATIVE_EVENT_INIT_LUA, 0);
    return native_error(nat)[0] ? -1 : 0;
}

void native_lua_frame_done(void)
{
    /* Code outside a Lua call (a C callback) may have drawn. */
    push_screen();
}

void native_lua_detach(void)
{
    root = NULL;
    screen = NULL;
    frame = NULL;
    pulled = frame_exposed = 0;
}

int native_lua_active(void) { return root != NULL; }
