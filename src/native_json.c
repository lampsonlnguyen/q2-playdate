/* playdate->json for native games: the streaming decoder (the game's
 * json_decoder callbacks are called as values are read) and the encoder
 * (initEncoder fills a json_encoder whose functions are answered here).
 *
 * The behaviour follows Panic's published "Inside Playdate with C"
 * documentation; no Panic code is used. */
#include "native_api.h"
#include "native_table.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* json_value_type */
enum { J_NULL, J_TRUE, J_FALSE, J_INT, J_FLOAT, J_STRING, J_ARRAY, J_TABLE };

/* json_decoder field offsets */
enum { D_ERROR = 0, D_WILL_SUBLIST = 4, D_SHOULD_KEY = 8, D_DID_TABLE = 12,
       D_SHOULD_INDEX = 16, D_DID_ARRAY = 20, D_DID_SUBLIST = 24, D_USERDATA = 28,
       D_RETURN_STRING = 32, D_PATH = 36 };

enum { JSON_MAX_DEPTH = 64, JSON_MAX_INPUT = 4 << 20 };

static uint32_t rd32(uint32_t address)
{
    uint8_t *p = address ? native_host(nat, address, 4) : NULL;
    uint32_t v = 0;
    if (p)
        memcpy(&v, p, 4);
    return v;
}

static void wr32(uint32_t address, uint32_t value)
{
    uint8_t *p = address ? native_host(nat, address, 4) : NULL;
    if (p)
        memcpy(p, &value, 4);
}

/* ---- decoding ----------------------------------------------------------- */
typedef struct {
    const char *s, *end;
    int line;
    uint32_t decoder;
    char error[128];
    int failed;
    /* guest strings handed to callbacks, freed when decoding ends */
    uint32_t *temps;
    int temp_count, temp_cap;
    char path[512];
} Parser;

static uint32_t temp_string(Parser *p, const char *s, size_t n)
{
    uint32_t g = native_alloc(nat, n + 1);
    uint8_t *h = g ? native_host(nat, g, n + 1) : NULL;
    if (!h)
        return 0;
    memcpy(h, s, n);
    h[n] = 0;
    if (p->temp_count == p->temp_cap) {
        int cap = p->temp_cap ? p->temp_cap * 2 : 64;
        uint32_t *t = realloc(p->temps, sizeof *t * (size_t)cap);
        if (!t) {
            native_free(nat, g);
            return 0;
        }
        p->temps = t;
        p->temp_cap = cap;
    }
    p->temps[p->temp_count++] = g;
    return g;
}

static void fail(Parser *p, const char *message)
{
    if (!p->failed) {
        p->failed = 1;
        snprintf(p->error, sizeof p->error, "%s", message);
    }
}

static void skip_space(Parser *p)
{
    while (p->s < p->end && isspace((unsigned char)*p->s)) {
        if (*p->s == '\n')
            p->line++;
        p->s++;
    }
}

static uint32_t callback(Parser *p, int offset) { return rd32(p->decoder + offset); }

static void set_path(Parser *p)
{
    wr32(p->decoder + D_PATH, temp_string(p, p->path, strlen(p->path)));
}

static void put_utf8(char **out, unsigned cp)
{
    char *o = *out;
    if (cp < 0x80) {
        *o++ = (char)cp;
    } else if (cp < 0x800) {
        *o++ = (char)(0xc0 | cp >> 6);
        *o++ = (char)(0x80 | (cp & 0x3f));
    } else if (cp < 0x10000) {
        *o++ = (char)(0xe0 | cp >> 12);
        *o++ = (char)(0x80 | (cp >> 6 & 0x3f));
        *o++ = (char)(0x80 | (cp & 0x3f));
    } else {
        *o++ = (char)(0xf0 | cp >> 18);
        *o++ = (char)(0x80 | (cp >> 12 & 0x3f));
        *o++ = (char)(0x80 | (cp >> 6 & 0x3f));
        *o++ = (char)(0x80 | (cp & 0x3f));
    }
    *out = o;
}

static int hex4(const char *s, unsigned *out)
{
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        int c = s[i], d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return -1;
        v = v << 4 | (unsigned)d;
    }
    *out = v;
    return 0;
}

/* Read a string (at the opening quote) into a malloc'd buffer. */
static char *parse_string(Parser *p, size_t *length)
{
    p->s++;
    char *out = malloc((size_t)(p->end - p->s) + 1), *o = out;
    if (!out) {
        fail(p, "out of memory");
        return NULL;
    }
    while (p->s < p->end && *p->s != '"') {
        char c = *p->s++;
        if (c == '\n')
            p->line++;
        if (c != '\\') {
            *o++ = c;
            continue;
        }
        if (p->s >= p->end)
            break;
        c = *p->s++;
        switch (c) {
        case 'n': *o++ = '\n'; break;
        case 't': *o++ = '\t'; break;
        case 'r': *o++ = '\r'; break;
        case 'b': *o++ = '\b'; break;
        case 'f': *o++ = '\f'; break;
        case 'u': {
            unsigned cp;
            if (p->end - p->s < 4 || hex4(p->s, &cp)) {
                fail(p, "invalid \\u escape");
                free(out);
                return NULL;
            }
            p->s += 4;
            if (cp >= 0xd800 && cp < 0xdc00 && p->end - p->s >= 6 && p->s[0] == '\\' && p->s[1] == 'u') {
                unsigned low;
                if (!hex4(p->s + 2, &low) && low >= 0xdc00 && low < 0xe000) {
                    cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                    p->s += 6;
                }
            }
            put_utf8(&o, cp);
            break;
        }
        default: *o++ = c; break;
        }
    }
    if (p->s >= p->end) {
        fail(p, "unterminated string");
        free(out);
        return NULL;
    }
    p->s++;
    *o = 0;
    *length = (size_t)(o - out);
    return out;
}

static int match(Parser *p, const char *word)
{
    size_t n = strlen(word);
    if ((size_t)(p->end - p->s) < n || memcmp(p->s, word, n))
        return 0;
    p->s += n;
    return 1;
}

/* Skip a value without reporting it (a key or index the game declined). */
static void skip_value(Parser *p, int depth);

static void skip_value(Parser *p, int depth)
{
    skip_space(p);
    if (p->s >= p->end || depth > JSON_MAX_DEPTH) {
        fail(p, depth > JSON_MAX_DEPTH ? "nested too deeply" : "unexpected end of input");
        return;
    }
    char c = *p->s;
    if (c == '"') {
        size_t n;
        free(parse_string(p, &n));
    } else if (c == '{' || c == '[') {
        char close = c == '{' ? '}' : ']';
        p->s++;
        skip_space(p);
        if (p->s < p->end && *p->s == close) {
            p->s++;
            return;
        }
        while (!p->failed) {
            if (c == '{') {
                skip_space(p);
                if (p->s >= p->end || *p->s != '"') {
                    fail(p, "expected a key");
                    return;
                }
                size_t n;
                free(parse_string(p, &n));
                skip_space(p);
                if (p->s >= p->end || *p->s++ != ':') {
                    fail(p, "expected ':'");
                    return;
                }
            }
            skip_value(p, depth + 1);
            skip_space(p);
            if (p->s < p->end && *p->s == ',') {
                p->s++;
                continue;
            }
            if (p->s < p->end && *p->s == close) {
                p->s++;
                return;
            }
            fail(p, "expected ',' or a closing bracket");
        }
    } else if (match(p, "true") || match(p, "false") || match(p, "null")) {
    } else {
        const char *start = p->s;
        while (p->s < p->end && (isdigit((unsigned char)*p->s) || strchr("+-.eE", *p->s)))
            p->s++;
        if (p->s == start)
            fail(p, "unexpected character");
    }
}

/* Parse one value into out[2] (a json_value's two words). Containers
 * report their members and become didDecodeSublist's result. */
static void parse_value(Parser *p, const char *name, uint32_t out[2], int depth);

static void parse_container(Parser *p, const char *name, uint32_t out[2], int depth)
{
    int table = *p->s == '{';
    int type = table ? J_TABLE : J_ARRAY;
    const char *start = p->s;
    uint32_t guest_name = temp_string(p, name, strlen(name));
    set_path(p);
    uint32_t fn = callback(p, D_WILL_SUBLIST);
    if (fn) {
        uint64_t args[3] = {p->decoder, guest_name, (uint32_t)type};
        native_invoke(nat, fn, "ppi", args, 'n', NULL);
    }
    if (rd32(p->decoder + D_RETURN_STRING)) {
        skip_value(p, depth);
        out[0] = J_STRING;
        out[1] = temp_string(p, start, (size_t)(p->s - start));
        return;
    }
    size_t path_length = strlen(p->path);
    p->s++;
    skip_space(p);
    char close = table ? '}' : ']';
    int empty = p->s < p->end && *p->s == close;
    if (empty)
        p->s++;
    for (int index = 1; !empty && !p->failed && !native_error(nat)[0]; index++) {
        char *key = NULL;
        size_t key_length = 0;
        if (table) {
            skip_space(p);
            if (p->s >= p->end || *p->s != '"') {
                fail(p, "expected a key");
                break;
            }
            key = parse_string(p, &key_length);
            if (!key)
                break;
            skip_space(p);
            if (p->s >= p->end || *p->s++ != ':') {
                free(key);
                fail(p, "expected ':'");
                break;
            }
            snprintf(p->path + path_length, sizeof p->path - path_length, ".%s", key);
        } else {
            snprintf(p->path + path_length, sizeof p->path - path_length, "[%d]", index);
        }
        set_path(p);
        uint32_t guest_key = key ? temp_string(p, key, key_length) : 0;
        int wanted = 1;
        fn = callback(p, table ? D_SHOULD_KEY : D_SHOULD_INDEX);
        if (fn) {
            uint64_t args[2] = {p->decoder, table ? guest_key : (uint32_t)index};
            wanted = (int)native_invoke(nat, fn, table ? "pp" : "pi", args, 'i', NULL) != 0;
        }
        if (wanted) {
            char index_name[16];
            snprintf(index_name, sizeof index_name, "%d", index);
            uint32_t value[2] = {J_NULL, 0};
            parse_value(p, key ? key : index_name, value, depth + 1);
            fn = callback(p, table ? D_DID_TABLE : D_DID_ARRAY);
            if (fn && !p->failed) {
                p->path[path_length] = 0;
                set_path(p);
                uint64_t args[3] = {p->decoder, table ? guest_key : (uint32_t)index,
                                    (uint64_t)(uintptr_t)value};
                native_invoke(nat, fn, table ? "pp2" : "pi2", args, 'n', NULL);
            }
        } else {
            skip_value(p, depth + 1);
        }
        free(key);
        p->path[path_length] = 0;
        skip_space(p);
        if (p->s < p->end && *p->s == ',') {
            p->s++;
            continue;
        }
        if (p->s < p->end && *p->s == close) {
            p->s++;
            break;
        }
        fail(p, table ? "expected ',' or '}'" : "expected ',' or ']'");
    }
    p->path[path_length] = 0;
    set_path(p);
    out[0] = (uint32_t)type;
    out[1] = 0;
    fn = callback(p, D_DID_SUBLIST);
    if (fn && !p->failed) {
        uint64_t args[3] = {p->decoder, guest_name, (uint32_t)type};
        out[1] = (uint32_t)native_invoke(nat, fn, "ppi", args, 'p', NULL);
    }
}

static void parse_value(Parser *p, const char *name, uint32_t out[2], int depth)
{
    skip_space(p);
    out[0] = J_NULL;
    out[1] = 0;
    if (p->s >= p->end) {
        fail(p, "unexpected end of input");
        return;
    }
    if (depth > JSON_MAX_DEPTH) {
        fail(p, "nested too deeply");
        return;
    }
    char c = *p->s;
    if (c == '{' || c == '[') {
        parse_container(p, name, out, depth);
    } else if (c == '"') {
        size_t n;
        char *s = parse_string(p, &n);
        if (s) {
            out[0] = J_STRING;
            out[1] = temp_string(p, s, n);
            free(s);
        }
    } else if (match(p, "true")) {
        out[0] = J_TRUE;
    } else if (match(p, "false")) {
        out[0] = J_FALSE;
    } else if (match(p, "null")) {
        out[0] = J_NULL;
    } else if (c == '-' || isdigit((unsigned char)c)) {
        const char *start = p->s;
        int is_float = 0;
        while (p->s < p->end && (isdigit((unsigned char)*p->s) || strchr("+-.eE", *p->s))) {
            if (strchr(".eE", *p->s))
                is_float = 1;
            p->s++;
        }
        char number[64];
        size_t n = (size_t)(p->s - start);
        if (n >= sizeof number) {
            fail(p, "number too long");
            return;
        }
        memcpy(number, start, n);
        number[n] = 0;
        char *end;
        if (!is_float) {
            long long v = strtoll(number, &end, 10);
            if (*end == 0 && v >= INT_MIN && v <= INT_MAX) {
                out[0] = J_INT;
                out[1] = (uint32_t)(int32_t)v;
                return;
            }
        }
        double d = strtod(number, &end);
        if (*end) {
            fail(p, "invalid number");
            return;
        }
        out[0] = J_FLOAT;
        out[1] = float_bits((float)d);
    } else {
        fail(p, "unexpected character");
    }
}

static int decode_text(uint32_t decoder, const char *text, size_t length, uint32_t outval)
{
    Parser p = {0};
    p.s = text;
    p.end = text + length;
    p.line = 1;
    p.decoder = decoder;
    snprintf(p.path, sizeof p.path, "_root");
    uint32_t value[2] = {J_NULL, 0};
    skip_space(&p);
    int root_container = p.s < p.end && (*p.s == '{' || *p.s == '[');
    parse_value(&p, "_root", value, 0);
    if (!p.failed) {
        skip_space(&p);
        if (p.s < p.end)
            fail(&p, "unexpected text after the value");
    }
    if (!p.failed && !root_container) {
        uint32_t fn = callback(&p, D_DID_ARRAY);
        if (fn) {
            uint64_t args[3] = {decoder, 0, (uint64_t)(uintptr_t)value};
            native_invoke(nat, fn, "pi2", args, 'n', NULL);
        }
    }
    if (p.failed) {
        uint32_t fn = callback(&p, D_ERROR);
        if (fn) {
            uint32_t message = temp_string(&p, p.error, strlen(p.error));
            uint64_t args[3] = {decoder, message, (uint32_t)p.line};
            native_invoke(nat, fn, "ppi", args, 'n', NULL);
        }
    }
    if (outval) {
        /* A string result stays allocated: the caller owns it now. */
        wr32(outval, p.failed ? J_NULL : value[0]);
        wr32(outval + 4, p.failed ? 0 : value[1]);
    }
    wr32(decoder + D_PATH, 0);
    for (int i = 0; i < p.temp_count; i++)
        if (p.failed || value[0] != J_STRING || p.temps[i] != value[1])
            native_free(nat, p.temps[i]);
    free(p.temps);
    return p.failed || native_error(nat)[0] ? 0 : 1;
}

static void j_decode_string(NativeCall *c)
{
    const char *text = arg_p(c, 1) ? arg_s(c, 1) : NULL;
    if (!text) {
        ret_i(c, 0);
        return;
    }
    char *copy = strdup(text);     /* guest memory can move as callbacks allocate */
    ret_i(c, copy ? decode_text(arg_p(c, 0), copy, strlen(copy), arg_p(c, 2)) : 0);
    free(copy);
}

/* decode(functions, json_reader {userdata, read}, outval) */
static void j_decode(NativeCall *c)
{
    uint32_t read = c->words[1][0], userdata = c->words[1][1];   /* json_reader {read, userdata} */
    ret_i(c, 0);
    if (!read)
        return;
    enum { CHUNK = 1024 };
    uint32_t buffer = native_alloc(nat, CHUNK);
    if (!buffer)
        return;
    char *text = NULL;
    size_t length = 0;
    for (;;) {
        uint64_t args[3] = {userdata, buffer, CHUNK};
        int n = (int)native_invoke(nat, read, "ppi", args, 'i', NULL);
        if (n <= 0 || native_error(nat)[0])
            break;
        if (n > CHUNK)
            n = CHUNK;
        if (length + (size_t)n > JSON_MAX_INPUT)
            break;
        char *grown = realloc(text, length + (size_t)n + 1);
        if (!grown)
            break;
        text = grown;
        memcpy(text + length, native_host(nat, buffer, (size_t)n), (size_t)n);
        length += (size_t)n;
    }
    native_free(nat, buffer);
    if (!native_error(nat)[0])
        ret_i(c, decode_text(arg_p(c, 0), text ? text : "", length, arg_p(c, 2)));
    free(text);
}

/* ---- encoding ------------------------------------------------------------ */
enum { E_WRITE = 0, E_USERDATA = 4, E_BITS = 8, E_FUNCS = 12 };
enum { B_PRETTY = 1, B_TABLE = 2, B_ARRAY = 4, DEPTH_SHIFT = 3 };

static const char *const encoder_funcs[] = {
    "json_encoder_startArray", "json_encoder_addArrayMember", "json_encoder_endArray",
    "json_encoder_startTable", "json_encoder_addTableMember", "json_encoder_endTable",
    "json_encoder_writeNull", "json_encoder_writeFalse", "json_encoder_writeTrue",
    "json_encoder_writeInt", "json_encoder_writeDouble", "json_encoder_writeString",
};

static void j_init_encoder(NativeCall *c)
{
    uint32_t e = arg_p(c, 0);
    if (!native_host(nat, e, E_FUNCS + 4 * 12))
        return;
    wr32(e + E_WRITE, arg_u(c, 1));
    wr32(e + E_USERDATA, arg_p(c, 2));
    wr32(e + E_BITS, arg_i(c, 3) ? B_PRETTY : 0);
    for (int f = 0; f < 12; f++)
        for (int i = 0; i < NATIVE_FUNC_COUNT; i++)
            if (!strcmp(native_funcs[i].name, encoder_funcs[f])) {
                wr32(e + E_FUNCS + 4u * (uint32_t)f, NATIVE_FUNCS + 2u * (uint32_t)i + 1u);
                break;
            }
}

static void emit(uint32_t e, const char *s, size_t n)
{
    uint32_t write = rd32(e + E_WRITE);
    if (!write || !n)
        return;
    uint32_t g = native_alloc(nat, n + 1);
    uint8_t *h = g ? native_host(nat, g, n + 1) : NULL;
    if (!h)
        return;
    memcpy(h, s, n);
    h[n] = 0;
    uint64_t args[3] = {rd32(e + E_USERDATA), g, (uint32_t)n};
    native_invoke(nat, write, "ppi", args, 'n', NULL);
    native_free(nat, g);
}

static void emits(uint32_t e, const char *s) { emit(e, s, strlen(s)); }

static int bits(uint32_t e) { return (int)rd32(e + E_BITS); }
static int depth_of(uint32_t e) { return bits(e) >> DEPTH_SHIFT; }
static void set_bits(uint32_t e, int flags, int depth)
{
    wr32(e + E_BITS, (uint32_t)((flags & 7) | depth << DEPTH_SHIFT));
}

static void newline(uint32_t e)
{
    if (!(bits(e) & B_PRETTY))
        return;
    char line[1 + 2 * 32];
    int d = depth_of(e);
    if (d > 32)
        d = 32;
    line[0] = '\n';
    memset(line + 1, ' ', (size_t)(2 * d));
    emit(e, line, (size_t)(1 + 2 * d));
}

static void start(uint32_t e, const char *open, int flag)
{
    emits(e, open);
    set_bits(e, (bits(e) & B_PRETTY) | flag, depth_of(e) + 1);
}

static void member(uint32_t e, int flag)
{
    int b = bits(e);
    if (!(b & flag))
        emits(e, ",");
    set_bits(e, b & B_PRETTY, depth_of(e));
    newline(e);
}

static void finish(uint32_t e, const char *close, int flag)
{
    int b = bits(e), empty = b & flag;
    set_bits(e, b & B_PRETTY, depth_of(e) > 0 ? depth_of(e) - 1 : 0);
    if (!empty)
        newline(e);
    emits(e, close);
}

static void write_quoted(uint32_t e, const char *s, int n)
{
    size_t cap = (size_t)n * 6 + 3, o = 0;
    char *out = malloc(cap);
    if (!out)
        return;
    out[o++] = '"';
    for (int i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        switch (ch) {
        case '"': out[o++] = '\\'; out[o++] = '"'; break;
        case '\\': out[o++] = '\\'; out[o++] = '\\'; break;
        case '\n': out[o++] = '\\'; out[o++] = 'n'; break;
        case '\r': out[o++] = '\\'; out[o++] = 'r'; break;
        case '\t': out[o++] = '\\'; out[o++] = 't'; break;
        default:
            if (ch < 0x20)
                o += (size_t)snprintf(out + o, cap - o, "\\u%04x", ch);
            else
                out[o++] = (char)ch;
        }
    }
    out[o++] = '"';
    emit(e, out, o);
    free(out);
}

static const char *guest_text(uint32_t address, int n)
{
    return n > 0 && address ? native_host(nat, address, (size_t)n) : "";
}

static void e_start_array(NativeCall *c) { start(arg_p(c, 0), "[", B_ARRAY); }
static void e_add_array_member(NativeCall *c) { member(arg_p(c, 0), B_ARRAY); }
static void e_end_array(NativeCall *c) { finish(arg_p(c, 0), "]", B_ARRAY); }
static void e_start_table(NativeCall *c) { start(arg_p(c, 0), "{", B_TABLE); }

static void e_add_table_member(NativeCall *c)
{
    uint32_t e = arg_p(c, 0);
    member(e, B_TABLE);
    int n = arg_i(c, 2);
    const char *name = guest_text(arg_p(c, 1), n);
    write_quoted(e, name ? name : "", name ? n : 0);
    emits(e, bits(e) & B_PRETTY ? ": " : ":");
}

static void e_end_table(NativeCall *c) { finish(arg_p(c, 0), "}", B_TABLE); }
static void e_null(NativeCall *c) { emits(arg_p(c, 0), "null"); }
static void e_false(NativeCall *c) { emits(arg_p(c, 0), "false"); }
static void e_true(NativeCall *c) { emits(arg_p(c, 0), "true"); }

static void e_int(NativeCall *c)
{
    char s[16];
    snprintf(s, sizeof s, "%d", arg_i(c, 1));
    emits(arg_p(c, 0), s);
}

static void e_double(NativeCall *c)
{
    char s[40];
    double d = arg_d(c, 1);
    if (d != d || d - d != 0)
        snprintf(s, sizeof s, "null");      /* NaN and infinities are not JSON */
    else
        snprintf(s, sizeof s, "%.9g", d);
    emits(arg_p(c, 0), s);
}

static void e_string(NativeCall *c)
{
    int n = arg_i(c, 2);
    const char *s = guest_text(arg_p(c, 1), n);
    write_quoted(arg_p(c, 0), s ? s : "", s ? n : 0);
}

const NativeBinding native_json_bindings[] = {
    {"playdate_json_initEncoder", j_init_encoder},
    {"playdate_json_decode", j_decode},
    {"playdate_json_decodeString", j_decode_string},
    {"json_encoder_startArray", e_start_array},
    {"json_encoder_addArrayMember", e_add_array_member},
    {"json_encoder_endArray", e_end_array},
    {"json_encoder_startTable", e_start_table},
    {"json_encoder_addTableMember", e_add_table_member},
    {"json_encoder_endTable", e_end_table},
    {"json_encoder_writeNull", e_null},
    {"json_encoder_writeFalse", e_false},
    {"json_encoder_writeTrue", e_true},
    {"json_encoder_writeInt", e_int},
    {"json_encoder_writeDouble", e_double},
    {"json_encoder_writeString", e_string},
    {NULL, NULL},
};
