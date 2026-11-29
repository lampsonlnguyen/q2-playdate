/* q2-playdate's Lua+C test game: the C side registers functions and a
 * class in kEventInitLua for tests/mixed_smoke.py's main.lua to call, and
 * exercises playdate->json. A failed check calls system->error.
 *
 * Built freestanding for the Playdate's Cortex-M7 (see tests/mixed_smoke.py). */
#include "pd_api_q2.h"

typedef unsigned int u32;
typedef unsigned char u8;

typedef int (*lua_CFunction)(void *L);
typedef struct { const char *name; lua_CFunction func; } lua_reg;
typedef struct { const char *name; int type; union { u32 i; float f; const char *s; } v; } lua_val;
typedef struct { char type; union { int i; float f; char *s; void *p; } data; } json_value;
typedef struct json_decoder {
    void (*decodeError)(struct json_decoder *, const char *, int);
    void (*willDecodeSublist)(struct json_decoder *, const char *, int);
    int (*shouldDecodeTableValueForKey)(struct json_decoder *, const char *);
    void (*didDecodeTableValue)(struct json_decoder *, const char *, json_value);
    int (*shouldDecodeArrayValueAtIndex)(struct json_decoder *, int);
    void (*didDecodeArrayValue)(struct json_decoder *, int, json_value);
    void *(*didDecodeSublist)(struct json_decoder *, const char *, int);
    void *userdata;
    int returnString;
    const char *path;
} json_decoder;
typedef struct {
    void *write;
    void *userdata;
    u32 bits;
    void (*startArray)(void *);
    void (*addArrayMember)(void *);
    void (*endArray)(void *);
    void (*startTable)(void *);
    void (*addTableMember)(void *, const char *, int);
    void (*endTable)(void *);
    void (*writeNull)(void *);
    void (*writeFalse)(void *);
    void (*writeTrue)(void *);
    void (*writeInt)(void *, int);
    void (*writeDouble)(void *, double);
    void (*writeString)(void *, const char *, int);
} json_encoder_t;

static struct PlaydateAPI *pd;

void *memset(void *dst, int value, unsigned n)
{
    u8 *p = dst;
    while (n--)
        *p++ = (u8)value;
    return dst;
}

void *memcpy(void *dst, const void *src, unsigned n)
{
    u8 *d = dst;
    const u8 *s = src;
    while (n--)
        *d++ = *s++;
    return dst;
}

static int streq(const char *a, const char *b)
{
    while (*a && *a == *b)
        a++, b++;
    return *a == *b;
}

static unsigned slen(const char *s)
{
    unsigned n = 0;
    while (s[n])
        n++;
    return n;
}

#define CHECK(cond, what) \
    do { \
        if (!(cond)) \
            pd->system->error("check failed: %s (line %d)", what, __LINE__); \
    } while (0)

/* mix.add(a, b) */
static int add(void *L)
{
    (void)L;
    CHECK(pd->lua->getArgCount() == 2, "two arguments");
    pd->lua->pushInt(pd->lua->getArgInt(1) + pd->lua->getArgInt(2));
    return 1;
}

/* mix.describe(x): type, then float * 2 for numbers */
static int describe(void *L)
{
    (void)L;
    int type = pd->lua->getArgType(1, 0);
    pd->lua->pushInt(type);
    pd->lua->pushFloat(pd->lua->getArgFloat(1) * 2.0f);
    return 2;
}

/* mix.echo(s): s .. "!" and its length */
static int echo(void *L)
{
    (void)L;
    const char *s = pd->lua->getArgString(1);
    unsigned n = 0;
    const char *b = pd->lua->getArgBytes(1, &n);
    char out[64];
    unsigned i = 0;
    for (; s[i] && i < 60; i++)
        out[i] = s[i];
    out[i++] = '!';
    out[i] = 0;
    CHECK(b && n == slen(s), "getArgBytes length");
    pd->lua->pushString(out);
    pd->lua->pushInt((int)n);
    return 2;
}

/* mix.box(x, y): a 20x20 black square drawn by C */
static int box(void *L)
{
    (void)L;
    pd->graphics->fillRect(pd->lua->getArgInt(1), pd->lua->getArgInt(2), 20, 20, 0);
    return 0;
}

/* mix.poke(x, y): one black pixel through the frame pointer */
static int poke(void *L)
{
    (void)L;
    u8 *frame = pd->graphics->getFrame();
    int x = pd->lua->getArgInt(1), y = pd->lua->getArgInt(2);
    frame[y * 52 + x / 8] &= (u8)~(0x80 >> (x % 8));
    return 0;
}

/* mix.call(): calls the Lua global answer(7) */
static int call(void *L)
{
    (void)L;
    const char *err = 0;
    pd->lua->pushInt(7);
    int ok = pd->lua->callFunction("answer", 1, &err);
    CHECK(ok && !err, "callFunction answer");
    ok = pd->lua->callFunction("missing.function", 0, &err);
    CHECK(!ok && err, "callFunction reports a missing function");
    return 0;
}

/* The counter class. */
typedef struct { int count; } Counter;
static int counters_freed;

static int counter_new(void *L)
{
    (void)L;
    Counter *c = pd->system->realloc(0, sizeof *c);
    c->count = pd->lua->argIsNil(1) ? 0 : pd->lua->getArgInt(1);
    pd->lua->pushObject(c, "mix.counter", 1);
    return 1;
}

static Counter *self(void)
{
    void *ud = 0;
    Counter *c = pd->lua->getArgObject(1, "mix.counter", &ud);
    CHECK(c && ud, "getArgObject");
    return c;
}

static int counter_inc(void *L) { (void)L; self()->count++; return 0; }
static int counter_get(void *L) { (void)L; pd->lua->pushInt(self()->count); return 1; }

static int counter_gc(void *L)
{
    (void)L;
    Counter *c = pd->lua->getArgObject(1, "mix.counter", 0);
    if (c) {
        pd->system->realloc(c, 0);
        counters_freed++;
    }
    return 0;
}

static int freed(void *L) { (void)L; pd->lua->pushInt(counters_freed); return 1; }

/* ---- json ---- */
static int json_sum, json_keys, json_items, json_error_line;
static char json_name[16];

static void j_error(json_decoder *d, const char *error, int line) { (void)d; (void)error; json_error_line = line; }
static int j_should(json_decoder *d, const char *key) { (void)d; return !streq(key, "skip"); }

static void j_table(json_decoder *d, const char *key, json_value v)
{
    (void)d;
    json_keys++;
    if (v.type == 3)
        json_sum += v.data.i;
    if (streq(key, "name") && v.type == 5)
        for (unsigned i = 0; i < 15 && (json_name[i] = v.data.s[i]); i++)
            ;
}

static void j_array(json_decoder *d, int pos, json_value v)
{
    (void)d;
    if (pos > 0)
        json_items++;
    if (v.type == 3)
        json_sum += v.data.i * 100;
}

static void *j_sublist(json_decoder *d, const char *name, int type)
{
    (void)d; (void)name;
    return (void *)(u32)(type == 6 ? 0x600 : 0x700);
}

static char encoded[128];
static unsigned encoded_len;

static void j_write(void *userdata, const char *s, int n)
{
    CHECK(userdata == (void *)0x55, "encoder userdata");
    for (int i = 0; i < n && encoded_len < sizeof encoded - 1; i++)
        encoded[encoded_len++] = s[i];
    encoded[encoded_len] = 0;
}

/* A json_reader that hands out a string three bytes at a time. */
static const char *reader_text = "[10, {\"k\": 5}]";
static unsigned reader_at;

static int reader(void *userdata, u8 *buf, int size)
{
    CHECK(userdata == (void *)0x77, "reader userdata");
    int n = 0;
    while (n < size && n < 3 && reader_text[reader_at])
        buf[n++] = (u8)reader_text[reader_at++];
    return n;
}

static void json_checks(void)
{
    json_decoder d;
    memset(&d, 0, sizeof d);
    d.decodeError = j_error;
    d.shouldDecodeTableValueForKey = j_should;
    d.didDecodeTableValue = j_table;
    d.didDecodeArrayValue = j_array;
    d.didDecodeSublist = j_sublist;
    json_value out;
    int ok = pd->json->decodeString(&d,
        "{\"a\": 1, \"b\": [2, 3], \"skip\": 50, \"name\": \"q2\\u00e9\", \"f\": 1.5, \"t\": true}", &out);
    CHECK(ok, "decodeString");
    CHECK(json_sum == 1 + 200 + 300, "decoded integers");
    CHECK(json_keys == 5 && json_items == 2, "decoded members");
    CHECK(streq(json_name, "q2\xc3\xa9"), "decoded string");
    CHECK(out.type == 7 && out.data.p == (void *)0x700, "root table result");
    ok = pd->json->decodeString(&d, "{\"a\": 1,\n \"b\" 2}", &out);
    CHECK(!ok && json_error_line == 2, "decode error and line");
    json_sum = 0;
    struct { int (*read)(void *, u8 *, int); void *userdata; } r = {reader, (void *)0x77};
    PDStruct2 rs;
    memcpy(&rs, &r, sizeof rs);
    ok = pd->json->decode(&d, rs, &out);
    CHECK(ok && json_sum == 1000 + 5 && out.type == 6, "decode with a reader");
    json_sum = 0;
    ok = pd->json->decodeString(&d, "42", &out);
    CHECK(ok && out.type == 3 && out.data.i == 42 && json_sum == 4200, "bare value");

    json_encoder_t e;
    pd->json->initEncoder(&e, (u32)j_write, (void *)0x55, 0);
    e.startTable(&e);
    e.addTableMember(&e, "a", 1);
    e.writeInt(&e, 1);
    e.addTableMember(&e, "b", 1);
    e.startArray(&e);
    e.addArrayMember(&e);
    e.writeTrue(&e);
    e.addArrayMember(&e);
    e.writeNull(&e);
    e.addArrayMember(&e);
    e.writeString(&e, "x\"y", 3);
    e.endArray(&e);
    e.addTableMember(&e, "c", 1);
    e.startArray(&e);
    e.endArray(&e);
    e.endTable(&e);
    CHECK(streq(encoded, "{\"a\":1,\"b\":[true,null,\"x\\\"y\"],\"c\":[]}"), "encoded JSON");
}

/* The C video player, on tests/video_smoke.py's clip.pdv (20x16, 3 frames). */
static void video_checks(void)
{
    void *v = pd->graphics->video->loadVideo("clip");
    CHECK(v != 0, "loadVideo");
    int w = 0, h = 0, count = 0, current = 0;
    float rate = 0;
    pd->graphics->video->getInfo(v, &w, &h, &rate, &count, &current);
    CHECK(w == 20 && h == 16 && count == 3 && rate == 12.5f, "video info");
    void *ctx = pd->graphics->video->getContext(v);
    CHECK(ctx != 0, "video context");
    CHECK(pd->graphics->video->renderFrame(v, 1), "renderFrame");
    int bw = 0, bh = 0, rowbytes = 0;
    u8 *data = 0;
    pd->graphics->getBitmapData(ctx, &bw, &bh, &rowbytes, 0, &data);
    CHECK(bw == 20 && data, "context bitmap");
    /* Frame 1: x < 10 or y < 4 black. */
    CHECK(!(data[1 * rowbytes + 2] & 0x80) && (data[10 * rowbytes + 2] & 0x80), "video pixels");
    pd->graphics->video->getInfo(v, 0, 0, 0, 0, &current);
    CHECK(current == 1, "current frame");
    CHECK(!pd->graphics->video->loadVideo("missing"), "missing video");
    pd->graphics->video->freePlayer(v);
}

static int encoded_json(void *L) { (void)L; pd->lua->pushString(encoded); return 1; }

int eventHandler(struct PlaydateAPI *api, int event, u32 arg)
{
    (void)arg;
    if (event == 0) {
        pd = api;
        json_checks();
        video_checks();
        return 0;
    }
    if (event != 1)     /* kEventInitLua */
        return 0;
    const char *err = 0;
    CHECK(pd->lua->addFunction((u32)add, "mix.add", &err) && !err, "addFunction");
    pd->lua->addFunction((u32)describe, "mix.describe", &err);
    pd->lua->addFunction((u32)echo, "mix.echo", &err);
    pd->lua->addFunction((u32)box, "mix.box", &err);
    pd->lua->addFunction((u32)poke, "mix.poke", &err);
    pd->lua->addFunction((u32)call, "mix.call", &err);
    pd->lua->addFunction((u32)freed, "mix.freed", &err);
    pd->lua->addFunction((u32)encoded_json, "mix.json", &err);
    static const lua_reg methods[] = {
        {"new", counter_new}, {"inc", counter_inc}, {"get", counter_get},
        {"__gc", counter_gc}, {0, 0},
    };
    static const lua_val values[] = {{"limit", 0, {.i = 9}}, {"label", 2, {.s = "ctr"}}, {0, 0, {0}}};
    CHECK(pd->lua->registerClass("mix.counter", (void *)methods, (void *)values, 0, &err) && !err, "registerClass");
    return 0;
}
