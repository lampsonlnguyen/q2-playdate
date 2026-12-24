#define _POSIX_C_SOURCE 200809L

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <zlib.h>

#include "lauxlib.h"
#include "lualib.h"
#include "card.h"
#include "bundle.h"
#include "file.h"
#include "image.h"
#include "native_api.h"
#include "native_lua.h"
#include "q2_lang.h"
#include "runtime.h"

enum { MAX_PDZ = 8 * 1024 * 1024, MAX_CHUNK = 2 * 1024 * 1024 };

static uint32_t read_le32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static const char *index_chunks(lua_State *lua, const unsigned char *pdz, size_t size)
{
    if (size < 16 || memcmp(pdz, "Playdate PDZ", 12) != 0)
        return "invalid PDZ header";
    if (read_le32(pdz + 12) & 0x40000000u)
        return "encrypted PDZ is unsupported";

    for (size_t pos = 16; pos < size;) {
        if (size - pos < 4)
            return "truncated PDZ entry header";
        uint32_t entry = read_le32(pdz + pos);
        pos += 4;
        const unsigned char *name = pdz + pos;
        const unsigned char *end = memchr(name, 0, size - pos);
        if (!end)
            return "unterminated PDZ entry name";
        pos = ((size_t)(end - pdz) + 4) & ~(size_t)3;
        size_t length = entry >> 8;
        if (pos > size || length > size - pos)
            return "truncated PDZ entry";
        if ((entry & 15) == 1 || (entry & 15) == 2 || (entry & 15) == 3 || (entry & 15) == 5 || (entry & 15) == 7) {
            lua_getfield(lua, -1, (const char *)name);
            int duplicate = !lua_isnil(lua, -1);
            lua_pop(lua, 1);
            if (duplicate)
                return "duplicate PDZ entry";
            lua_pushinteger(lua, (lua_Integer)(name - pdz - 4));
            lua_setfield(lua, -2, (const char *)name);
        }
        pos += length;
    }
    return NULL;
}

/* Locate a PDZ entry's data and decompress it if needed. On success
 * returns NULL and sets *data_out (pointing into the PDZ, or into a
 * malloc'd buffer owned by *decoded_out, which is NULL when the entry
 * was stored uncompressed), *length_out and *flag_out. */
static const char *entry_data(const unsigned char *pdz, size_t offset,
                              const unsigned char **data_out, size_t *length_out,
                              int *flag_out, unsigned char **decoded_out)
{
    uint32_t entry = read_le32(pdz + offset);
    size_t end = offset + 4 + strlen((const char *)pdz + offset + 4);
    const unsigned char *data = pdz + ((end + 4) & ~(size_t)3);
    size_t length = entry >> 8;
    *flag_out = entry & 15;
    *decoded_out = NULL;
    if (entry & 128) {
        /* Compressed PDA entries retain their four-byte audio header
         * before the decompressed-size field and zlib stream. */
        size_t prefix = *flag_out == 5 ? 4 : 0;
        if (length < prefix + 4)
            return "invalid compressed PDZ entry";
        unsigned long expected = read_le32(data + prefix);
        if (expected == 0 || expected > MAX_CHUNK)
            return "PDZ entry exceeds probe limit or is empty";
        unsigned char *decoded = malloc(expected + prefix);
        if (!decoded)
            return "out of memory";
        if (prefix)
            memcpy(decoded, data, prefix);
        unsigned long actual = expected;
        if (uncompress(decoded + prefix, &actual, data + prefix + 4, length - prefix - 4) != Z_OK ||
            actual != expected) {
            free(decoded);
            return "failed to decompress PDZ entry";
        }
        data = decoded;
        length = actual + prefix;
        *decoded_out = decoded;
    }
    if (length > MAX_CHUNK) {
        free(*decoded_out);
        *decoded_out = NULL;
        return "PDZ entry exceeds probe limit";
    }
    *data_out = data;
    *length_out = length;
    return NULL;
}

static const char *load_chunk(lua_State *lua, const unsigned char *pdz,
                              size_t offset, const char *name)
{
    const unsigned char *chunk;
    size_t chunk_size;
    int flag;
    unsigned char *decoded = NULL;
    const char *error = entry_data(pdz, offset, &chunk, &chunk_size, &flag, &decoded);
    if (error)
        return error;
    if (flag != 1) {
        free(decoded);
        return "PDZ entry is not a Lua chunk";
    }
    int status = luaL_loadbufferx(lua, (const char *)chunk, chunk_size, name, "b");
    free(decoded);
    if (status != LUA_OK)
        return lua_tostring(lua, -1);
    return NULL;
}

/* Look up a PDZ image/imagetable entry by name and return its raw
 * (decompressed) payload in a malloc'd buffer. Returns 0 on success,
 * -1 when there is no such entry or it is not an image entry. */
static int bundle_asset_payload(lua_State *lua, const char *name, int *type,
                         uint8_t **payload, size_t *payload_len)
{
    lua_getfield(lua, LUA_REGISTRYINDEX, "q2.pdz.index");
    if (!lua_istable(lua, -1)) {
        lua_pop(lua, 1);
        return -1;
    }
    lua_getfield(lua, -1, name);
    if (lua_isnil(lua, -1)) {
        lua_pop(lua, 2);
        return -1;
    }
    size_t offset = (size_t)lua_tointeger(lua, -1);
    lua_pop(lua, 1);
    lua_getfield(lua, LUA_REGISTRYINDEX, "q2.pdz.data");
    const unsigned char *pdz = lua_touserdata(lua, -1);
    if (!pdz) {
        lua_pop(lua, 2);
        return -1;
    }
    const unsigned char *data;
    size_t length;
    int flag;
    unsigned char *decoded = NULL;
    const char *error = entry_data(pdz, offset, &data, &length, &flag, &decoded);
    lua_pop(lua, 2);
    if (error) {
        free(decoded);
        return -1;
    }
    if (flag != 2 && flag != 3 && flag != 7) {
        free(decoded);
        return -1;
    }
    uint8_t *copy = malloc(length ? length : 1);
    if (!copy) {
        free(decoded);
        return -1;
    }
    memcpy(copy, data, length);
    free(decoded);
    *type = flag;
    *payload = copy;
    *payload_len = length;
    return 0;
}

int bundle_image_payload(lua_State *lua, const char *name, int *is_table,
                         uint8_t **payload, size_t *payload_len)
{
    int type;
    if (bundle_asset_payload(lua, name, &type, payload, payload_len) != 0)
        return -1;
    if (type != 2 && type != 3) {
        free(*payload);
        *payload = NULL;
        return -1;
    }
    *is_table = type == 3;
    return 0;
}

int bundle_font_payload(lua_State *lua, const char *name,
                        uint8_t **payload, size_t *payload_len)
{
    int type;
    if (bundle_asset_payload(lua, name, &type, payload, payload_len) != 0)
        return -1;
    if (type != 7) {
        free(*payload);
        *payload = NULL;
        return -1;
    }
    return 0;
}

static int import_chunk(lua_State *lua)
{
    size_t length;
    const char *requested = luaL_checklstring(lua, 1, &length);
    char name[256];
    if (length >= sizeof name || strlen(requested) != length)
        return luaL_error(lua, "invalid import name");
    if (length > 4 && strcmp(requested + length - 4, ".lua") == 0)
        length -= 4;
    memcpy(name, requested, length);
    name[length] = 0;

    lua_getfield(lua, lua_upvalueindex(2), name);
    if (lua_isnil(lua, -1))
        return luaL_error(lua, "missing Lua import: %s", name);
    size_t offset = (size_t)lua_tointeger(lua, -1);
    lua_pop(lua, 1);

    const unsigned char *pdz = lua_touserdata(lua, lua_upvalueindex(1));
    int flag = read_le32(pdz + offset) & 15;
    lua_getfield(lua, lua_upvalueindex(3), name);
    if (lua_toboolean(lua, -1)) {
        /* Already imported: a Lua file gives what it returned the first
         * time (true if nothing). */
        if (flag == 1 && lua_isboolean(lua, -1))
            return 0;
        return 1;
    }
    lua_pop(lua, 1);
    lua_pushboolean(lua, 1);
    lua_setfield(lua, lua_upvalueindex(3), name);

    if (flag == 2 || flag == 3 || flag == 5 || flag == 7) {
        /* Image / imagetable entry: decode the raw PDI/PDT payload
         * and return the userdata (import's return value). */
        const unsigned char *data;
        size_t length;
        int actual_flag;
        unsigned char *decoded = NULL;
        const char *entry_error = entry_data(pdz, offset, &data, &length,
                                             &actual_flag, &decoded);
        if (entry_error) {
            free(decoded);
            lua_pushnil(lua);
            lua_setfield(lua, lua_upvalueindex(3), name);
            return luaL_error(lua, "%s: %s", name, entry_error);
        }
        if (actual_flag == 5) {
            /* Audio has a four-byte rate/format header before the sample data.
             * The uncompressed entry contains it directly. */
            int ok = runtime_push_sample(lua, data, length);
            free(decoded);
            if (!ok) {
                lua_pushnil(lua);
                lua_setfield(lua, lua_upvalueindex(3), name);
                return luaL_error(lua, "%s: invalid audio data", name);
            }
            lua_pushvalue(lua, -1);
            lua_setfield(lua, lua_upvalueindex(3), name);
            return 1;
        }
        if (actual_flag == 7) {
            int ok = font_push_payload(lua, name, data, length);
            free(decoded);
            if (!ok) {
                lua_pushnil(lua);
                lua_setfield(lua, lua_upvalueindex(3), name);
                return luaL_error(lua, "%s: invalid font data", name);
            }
            lua_pushvalue(lua, -1);
            lua_setfield(lua, lua_upvalueindex(3), name);
            return 1;
        }
        if (actual_flag == 2) {
            Image image;
            if (image_decode_payload(data, length, 0, 0, &image) != 0) {
                free(decoded);
                lua_pushnil(lua);
                lua_setfield(lua, lua_upvalueindex(3), name);
                return luaL_error(lua, "%s: invalid image data", name);
            }
            free(decoded);
            image_push(lua, &image);
            lua_pushvalue(lua, -1);
            lua_setfield(lua, lua_upvalueindex(3), name);
            return 1;
        }
        Imagetable table;
        if (imagetable_decode_payload(data, length, 0, 0, &table) != 0) {
            free(decoded);
            lua_pushnil(lua);
            lua_setfield(lua, lua_upvalueindex(3), name);
            return luaL_error(lua, "%s: invalid imagetable data", name);
        }
        free(decoded);
        imagetable_push(lua, &table);
        lua_pushvalue(lua, -1);
        lua_setfield(lua, lua_upvalueindex(3), name);
        return 1;
    }

    /* import returns what the file returns (Playnote Studio registers its
     * scenes as `home = import "scenes/Home"`). */
    const char *error = load_chunk(lua, pdz, offset, name);
    if (!error && lua_pcall(lua, 0, 1, 0) == LUA_OK) {
        if (lua_isnil(lua, -1))
            return 0;
        lua_pushvalue(lua, -1);
        lua_setfield(lua, lua_upvalueindex(3), name);
        return 1;
    }

    lua_pushnil(lua);
    lua_setfield(lua, lua_upvalueindex(3), name);
    if (error)
        return luaL_error(lua, "%s: %s", name, error);
    return lua_error(lua);
}

static void open_game_libraries(lua_State *lua)
{
    luaL_requiref(lua, "_G", luaopen_base, 1);
    lua_pop(lua, 1);
    /* collectgarbage is kept: the device runtime has it, and Playorama
     * calls it at start-up. */
    const char *restricted[] = {"dofile", "loadfile", "load"};
    for (size_t i = 0; i < sizeof restricted / sizeof *restricted; i++) {
        lua_pushnil(lua);
        lua_setglobal(lua, restricted[i]);
    }

    const luaL_Reg libraries[] = {
        {LUA_MATHLIBNAME, luaopen_math}, {LUA_STRLIBNAME, luaopen_string},
        {LUA_TABLIBNAME, luaopen_table}, {LUA_UTF8LIBNAME, luaopen_utf8},
        /* The debug library: the real Playdate runtime ships it, and
         * official CoreLibs need it (CoreLibs/utilities/where calls
         * debug.getinfo; XTRIS imports where at load). */
        {LUA_DBLIBNAME, luaopen_debug},
    };
    for (size_t i = 0; i < sizeof libraries / sizeof *libraries; i++) {
        luaL_requiref(lua, libraries[i].name, libraries[i].func, 1);
        lua_pop(lua, 1);
    }
}

static int initialization_traceback(lua_State *lua)
{
    const char *message = lua_tostring(lua, 1);
    luaL_traceback(lua, lua, message ? message : "Lua initialization failed", 1);
    fprintf(stderr, "q2-playdate initialization:\n%s\n", lua_tostring(lua, -1));
    FILE *log = fopen(DATA_ROOT "/last-error.txt", "a");
    if (log) {
        fprintf(log, "%s\n", lua_tostring(lua, -1));
        fclose(log);
    }
    /* Preserve the concise original error for the on-screen picker. */
    lua_pop(lua, 1);
    return 1;
}

static void limit_instructions(lua_State *lua, lua_Debug *debug)
{
    (void)debug;
    luaL_error(lua, "probe instruction limit exceeded");
}


/* playdate.file.run(path, [env]): runs a .pdz that pdc compiled from a
 * stray .lua file (LDtk keeps precomputed levels so). The path is in the
 * bundle, with or without .pdz (or with .lua). Returns what the chunk
 * returns. */
static int file_run(lua_State *lua)
{
    const char *given = luaL_checkstring(lua, 1);
    if (strstr(given, ".."))
        return luaL_error(lua, "file.run: bad path %s", given);
    char base[1024];
    snprintf(base, sizeof base, "%s", given[0] == '/' ? given + 1 : given);
    size_t blen = strlen(base);
    if (blen > 4 && strcmp(base + blen - 4, ".lua") == 0)
        base[blen - 4] = '\0';
    const char *dir = image_bundle_dir();
    char path[2048];
    FILE *file = NULL;
    for (int attempt = 0; attempt < 2 && !file; attempt++) {
        snprintf(path, sizeof path, "%s/%s%s", dir ? dir : ".", base, attempt ? ".pdz" : "");
        struct stat info;
        if (stat(path, &info) == 0 && S_ISREG(info.st_mode))
            file = fopen(path, "rb");
    }
    if (!file)
        return luaL_error(lua, "file.run: no such file %s", given);
    struct stat info;
    if (fstat(fileno(file), &info) != 0 || info.st_size < 16 || info.st_size > MAX_PDZ) {
        fclose(file);
        return luaL_error(lua, "file.run: bad file %s", given);
    }
    size_t size = (size_t)info.st_size;
    unsigned char *pdz = lua_newuserdatauv(lua, size, 0);
    int ok = fread(pdz, 1, size, file) == size;
    fclose(file);
    if (!ok || memcmp(pdz, "Playdate PDZ", 12) != 0 || (read_le32(pdz + 12) & 0x40000000u))
        return luaL_error(lua, "file.run: %s is not a readable pdz", given);
    size_t offset = 0;
    for (size_t pos = 16; pos + 4 <= size;) {
        uint32_t entry = read_le32(pdz + pos);
        const unsigned char *name = pdz + pos + 4;
        const unsigned char *end = memchr(name, 0, size - pos - 4);
        if (!end)
            break;
        size_t data = ((size_t)(end - pdz) + 4) & ~(size_t)3;
        if ((entry & 15) == 1) {
            offset = pos;
            break;
        }
        pos = data + (entry >> 8);
    }
    if (!offset)
        return luaL_error(lua, "file.run: no Lua in %s", given);
    const char *error = load_chunk(lua, pdz, offset, base);
    if (error)
        return luaL_error(lua, "file.run: %s", error);
    if (lua_istable(lua, 2)) {
        lua_pushvalue(lua, 2);
        if (!lua_setupvalue(lua, -2, 1))
            lua_pop(lua, 1);
    }
    int before = lua_gettop(lua) - 1;
    lua_call(lua, 0, LUA_MULTRET);
    return lua_gettop(lua) - before;
}

int bundle_is_native(const char *bundle)
{
    char path[4096];
    struct stat info;
    snprintf(path, sizeof path, "%s/pdex.bin", bundle);
    if (stat(path, &info) != 0 || !S_ISREG(info.st_mode))
        return 0;
    snprintf(path, sizeof path, "%s/main.pdz", bundle);
    return stat(path, &info) != 0 ? 1 : 2;
}

int bundle_open_native(const char *bundle, char *error, size_t error_size)
{
    int kind = bundle_is_native(bundle);
    if (native_game_open(bundle, error, error_size) == 0)
        return 0;
    if (kind == 2 && !strstr(error, "mixes Lua and C")) {
        char reason[256];
        snprintf(reason, sizeof reason, "%s", error);
        snprintf(error, error_size, "This game mixes Lua and C, which is not supported yet (%s)", reason);
    }
    return -1;
}

lua_State *bundle_open(const char *bundle, void (*setup)(lua_State *),
                       char *error, size_t error_size)
{
    image_set_bundle(bundle);
    file_set_bundle(bundle);
    char path[4096];
    int length = snprintf(path, sizeof(path), "%s/pdex.bin", bundle);
    if (length < 0 || (size_t)length >= sizeof(path)) {
        snprintf(error, error_size, "Bundle path is too long");
        return NULL;
    }
    struct stat info;
    int mixed = stat(path, &info) == 0;
    if (mixed && (bundle_is_native(bundle) == 1 || !native_lua_ready())) {
        snprintf(error, error_size, bundle_is_native(bundle) == 1
                 ? "This is a C game; it runs in the native player"
                 : "Open this Lua+C game with native_game_open_mixed first");
        return NULL;
    }

    snprintf(path, sizeof(path), "%s/main.pdz", bundle);
    FILE *file = fopen(path, "rb");
    if (!file) {
        snprintf(error, error_size, "Bundle has no readable main.pdz");
        return NULL;
    }
    if (fstat(fileno(file), &info) != 0 || !S_ISREG(info.st_mode) ||
        info.st_size < 16 || info.st_size > MAX_PDZ) {
        snprintf(error, error_size, "main.pdz must be a regular file between 16 bytes and 8 MiB");
        fclose(file);
        return NULL;
    }
    size_t size = (size_t)info.st_size;
    lua_State *lua = luaL_newstate();
    if (!lua) {
        fclose(file);
        snprintf(error, error_size, "Could not create the Lua VM");
        return NULL;
    }

    unsigned char *pdz = lua_newuserdatauv(lua, size, 0);
    int read_ok = fread(pdz, 1, size, file) == size;
    fclose(file);
    lua_newtable(lua);
    const char *problem = read_ok ? index_chunks(lua, pdz, size) : "Could not read main.pdz";
    if (!problem) {
        /* Keep the PDZ data and index reachable for image.new() lookups. */
        lua_pushvalue(lua, 1);
        lua_setfield(lua, LUA_REGISTRYINDEX, "q2.pdz.data");
        lua_pushvalue(lua, 2);
        lua_setfield(lua, LUA_REGISTRYINDEX, "q2.pdz.index");
        lua_getfield(lua, 2, "main");
        if (lua_isnil(lua, -1))
            problem = "PDZ has no main Lua chunk";
        size_t main_offset = (size_t)lua_tointeger(lua, -1);
        lua_pop(lua, 1);
        if (!problem) {
            open_game_libraries(lua);
            lua_newtable(lua);
            lua_pushboolean(lua, 1);
            lua_setfield(lua, -2, "main");
            lua_pushcclosure(lua, import_chunk, 3);
            lua_setglobal(lua, "import");
            lua_newtable(lua);
            if (setup)
                setup(lua);
            lua_getfield(lua, -1, "file");
            if (lua_istable(lua, -1)) {
                lua_pushcfunction(lua, file_run);
                lua_setfield(lua, -2, "run");
            }
            lua_pop(lua, 1);
            lua_setglobal(lua, "playdate");
            /* kEventInitLua: the C code registers its functions before
             * main.lua runs. */
            if (mixed && native_lua_attach(lua, &card_screen) != 0)
                problem = native_error(nat)[0] ? native_error(nat) : "the game's C code failed";
        }
        if (!problem) {
            /* Bound the load only (400M instructions: games generate
             * levels and starfields at load; Propeller Rat passed 2M),
             * so a load that never ends still fails.
             * The hook is cleared once the main chunk has run. */
            lua_sethook(lua, limit_instructions, LUA_MASKCOUNT, 400000000);
            lua_pushcfunction(lua, initialization_traceback);
            int handler = lua_gettop(lua);
            problem = load_chunk(lua, pdz, main_offset, "@main");
            if (!problem && lua_pcall(lua, 0, 0, handler) != LUA_OK) {
                problem = lua_tostring(lua, -1);
                if (!problem)
                    problem = "Lua initialization failed";
            }
            lua_sethook(lua, NULL, 0, 0);
            lua_remove(lua, handler);
        }
    }

    if (problem) {
        snprintf(error, error_size, "%s", problem);
        if (lua)
            lua_close(lua);
        return NULL;
    }
    return lua;
}

/* Headless native run: Q2_FRAMES frames (default 5) with the crank
 * turning Q2_CRANK degrees a frame and buttons from Q2_BUTTONS
 * ("frame:mask,frame:mask,..." -- the mask holds until the next entry).
 * Q2_FRAME_OUT writes the last displayed frame as a PBM. */
static int run_native_headless(const char *bundle)
{
    char error[512];
    if (bundle_open_native(bundle, error, sizeof error) != 0) {
        fprintf(stderr, "%s\n", error);
        return EXIT_FAILURE;
    }
    const char *env = getenv("Q2_FRAMES");
    int frames = env ? atoi(env) : 5;
    env = getenv("Q2_CRANK");
    float crank = env ? (float)atof(env) : 0.0f;
    const char *script = getenv("Q2_BUTTONS");
    unsigned buttons = 0;
    int frame = 0, shown = 0;
    for (; frame < frames; frame++) {
        for (const char *p = script; p && *p;) {
            int at = atoi(p);
            const char *colon = strchr(p, ':');
            if (!colon)
                break;
            if (at == frame)
                buttons = (unsigned)strtoul(colon + 1, NULL, 0);
            const char *comma = strchr(colon, ',');
            p = comma ? comma + 1 : NULL;
        }
        native_game_input(buttons, crank);
        int result = native_game_update();
        if (result < 0) {
            fprintf(stderr, "frame %d: %s\n", frame, native_game_error());
            native_game_close();
            return EXIT_FAILURE;
        }
        shown += result;
        /* Advance the sound clock by one 30 fps frame. */
        static int32_t mix[1600 * 2];
        memset(mix, 0, sizeof mix);
        native_sound_mix(mix, 1600);
    }
    const char *out = getenv("Q2_FRAME_OUT");
    if (out) {
        static uint8_t picture[LCD_ROWS][LCD_COLUMNS];
        native_game_frame(picture);
        FILE *file = fopen(out, "wb");
        if (file) {
            fprintf(file, "P4\n%d %d\n", LCD_COLUMNS, LCD_ROWS);
            for (int y = 0; y < LCD_ROWS; y++)
                for (int x = 0; x < LCD_COLUMNS; x += 8) {
                    unsigned char byte = 0;
                    for (int b = 0; b < 8; b++)
                        byte |= (unsigned char)(picture[y][x + b] ? 0x80 >> b : 0);
                    fputc(byte, file);
                }
            fclose(file);
        }
    }
    native_game_close();
    printf("Ran native game (%d frames, %d displayed)\n", frame, shown);
    return EXIT_SUCCESS;
}

int main(int argc, char **argv)
{
    (void)q2l_init_app();   /* the language Q2 Pod is set to; English without one */
    if (argc == 2 && strcmp(argv[1], "--version") == 0) {
        puts(Q2_BUILD_ID);
        return 0;
    }
    /* Q2 Pod supplies an audio device and, on some routes, a volume. */
    if (argc == 1 || (argc <= 3 &&
        (strcmp(argv[1], "plughw:0,0") == 0 || strcmp(argv[1], "usb") == 0 ||
         strcmp(argv[1], "plug:bluealsa") == 0))) {
        runtime_set_output(argc > 1 ? argv[1] : NULL);
        return card_run();
    }
    if ((argc == 4 || argc == 5) && strcmp(argv[1], "--launch-preview") == 0)
        return card_launch_preview(argv[2], argv[3], argc == 5 ? argv[4] : NULL);
    if (argc >= 5 && strcmp(argv[1], "--library-preview") == 0)
        return card_library_preview(argv[2], atoi(argv[3]), argc - 4, argv + 4);
    if (argc != 2) {
        fprintf(stderr, "usage: %s path/to/game.pdx\n", argv[0]);
        return EXIT_FAILURE;
    }
    char error[256];
    /* C games, and games whose C side runs the game (a pdex.bin that sets
     * the update callback, beside a main.pdz). */
    int kind = bundle_is_native(argv[1]);
    if (kind == 1)
        return run_native_headless(argv[1]);
    if (kind == 2) {
        int mixed = native_game_open_mixed(argv[1], error, sizeof error);
        if (mixed < 0) {
            fprintf(stderr, "%s\n", error);
            return EXIT_FAILURE;
        }
        if (mixed == 0) {
            native_game_close();
            return run_native_headless(argv[1]);
        }
    }
    lua_State *lua = bundle_open(argv[1], card_lua_init, error, sizeof error);
    if (!lua) {
        fprintf(stderr, "%s\n", error);
        native_game_close();
        return EXIT_FAILURE;
    }
    /* Headless run: Q2_FRAMES frames (default 5) through the card's own
     * frame step (input callbacks, playdate.update, the game clock), with
     * buttons from Q2_BUTTONS and the crank turning Q2_CRANK degrees a
     * frame, as for native games. */
    const char *env = getenv("Q2_FRAMES");
    int total = env ? atoi(env) : 5;
    env = getenv("Q2_CRANK");
    double crank = env ? atof(env) : 0.0;
    const char *script = getenv("Q2_BUTTONS");
    unsigned buttons = 0;
    int frames = 0;
    lua_getglobal(lua, "playdate");
    lua_getfield(lua, -1, "update");
    int has_update = lua_isfunction(lua, -1);
    lua_pop(lua, 2);
    for (; has_update && frames < total; frames++) {
        for (const char *p = script; p && *p;) {
            int at = atoi(p);
            const char *colon = strchr(p, ':');
            if (!colon)
                break;
            if (at == frames)
                buttons = (unsigned)strtoul(colon + 1, NULL, 0);
            const char *comma = strchr(colon, ',');
            p = comma ? comma + 1 : NULL;
        }
        char failure[2048];
        /* Q2_FRAME_EVERY=N with Q2_FRAME_OUT: also frame-<n>.pbm every N
         * frames beside it, to see a run over time. */
        const char *every = getenv("Q2_FRAME_EVERY");
        const char *out = getenv("Q2_FRAME_OUT");
        if (every && out && atoi(every) > 0 && frames > 0 && frames % atoi(every) == 0) {
            char saved[1024], path[1100];
            snprintf(saved, sizeof saved, "%s", out);
            snprintf(path, sizeof path, "%s-%d.pbm", saved, frames);
            setenv("Q2_FRAME_OUT", path, 1);
            card_frame_out();
            setenv("Q2_FRAME_OUT", saved, 1);
        }
        if (card_lua_step(lua, buttons, crank, failure, sizeof failure) != 0) {
            fprintf(stderr, "frame %d: %s\n", frames, failure);
            card_frame_out();
            lua_close(lua);
            native_game_close();
            return EXIT_FAILURE;
        }
    }
    card_frame_out();
    lua_close(lua);
    native_game_close();
    printf("Executed main Lua chunk (%d frames)\n", frames);
    return EXIT_SUCCESS;
}
