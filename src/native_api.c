/* The Playdate C API for native games: the system, display and file
 * tables, the object handles shared by the other API files, and the
 * game interface card.c and runner.c drive.
 *
 * The behaviour follows Panic's published "Inside Playdate with C"
 * documentation; no Panic code is used. */
#define _GNU_SOURCE

#include "native_api.h"
#include "native_table.h"
#include "file.h"
#include "native_lua.h"

#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

Native *nat;

/* ---- object handles ---------------------------------------------------
 * The game sees every API object (bitmap, font, menu item, file, sprite,
 * sound object...) as a pointer. Each handle is a small guest block that
 * names its slot here, so a stale or foreign pointer is rejected rather
 * than trusted. */
typedef struct {
    int kind;
    void *ptr;
    uint32_t handle;
} Slot;

static Slot *slots;
static int slot_count, slot_free_hint;

enum { HANDLE_MAGIC = 0x51324f00u };   /* "\0O2Q" + kind */

uint32_t nobj_new(int kind, void *ptr)
{
    int index = -1;
    for (int i = slot_free_hint; i < slot_count; i++)
        if (!slots[i].kind) {
            index = i;
            break;
        }
    if (index < 0) {
        int count = slot_count ? slot_count * 2 : 256;
        Slot *grown = realloc(slots, (size_t)count * sizeof *grown);
        if (!grown)
            return 0;
        memset(grown + slot_count, 0, (size_t)(count - slot_count) * sizeof *grown);
        slots = grown;
        index = slot_count;
        slot_count = count;
    }
    uint32_t handle = native_alloc(nat, 16);
    uint32_t *words = handle ? native_host(nat, handle, 16) : NULL;
    if (!words)
        return 0;
    words[0] = HANDLE_MAGIC | (uint32_t)kind;
    words[1] = (uint32_t)index;
    words[2] = words[3] = 0;
    slots[index] = (Slot){kind, ptr, handle};
    slot_free_hint = index + 1;
    return handle;
}

static Slot *slot_of(uint32_t handle, int kind)
{
    if (!handle || !nat)
        return NULL;
    uint32_t *words = native_host(nat, handle, 8);
    if (!words || words[0] != (HANDLE_MAGIC | (uint32_t)kind) ||
        words[1] >= (uint32_t)slot_count)
        return NULL;
    Slot *slot = &slots[words[1]];
    return slot->kind == kind && slot->handle == handle ? slot : NULL;
}

void *nobj_get(uint32_t handle, int kind)
{
    Slot *slot = slot_of(handle, kind);
    return slot ? slot->ptr : NULL;
}

void nobj_set(uint32_t handle, int kind, void *ptr)
{
    Slot *slot = slot_of(handle, kind);
    if (slot)
        slot->ptr = ptr;
}

void nobj_free(uint32_t handle, int kind)
{
    Slot *slot = slot_of(handle, kind);
    if (!slot)
        return;
    uint32_t *words = native_host(nat, handle, 8);
    words[0] = 0;
    native_free(nat, handle);
    int index = (int)(slot - slots);
    *slot = (Slot){0, NULL, 0};
    if (index < slot_free_hint)
        slot_free_hint = index;
}

void nobj_each(int kind, void (*fn)(uint32_t handle, void *ptr))
{
    for (int i = 0; i < slot_count; i++)
        if (slots[i].kind == kind)
            fn(slots[i].handle, slots[i].ptr);
}

static void nobj_reset(void)
{
    free(slots);
    slots = NULL;
    slot_count = slot_free_hint = 0;
}

/* ---- game state ----------------------------------------------------- */
typedef struct {
    uint32_t handle;
    int kind;               /* 0 normal, 1 checkmark, 2 options */
    char title[64];
    uint32_t title_guest;   /* getMenuItemTitle's copy */
    uint32_t callback, userdata;
    int value;
    int option_count;
    char options[8][32];
} MenuItem;

enum { MAX_MENU_ITEMS = 3 };

static struct {
    char bundle[1024];
    char error[512];
    uint32_t update, update_userdata;
    uint32_t button_callback, button_userdata;
    unsigned buttons, pushed, released, reported;
    float crank_change, crank_angle;
    int crank_sounds_disabled;
    int64_t start_ms;
    double elapsed_base;
    float refresh_rate;
    int scale, inverted, flip_x, flip_y, offset_x, offset_y, mosaic_x, mosaic_y;
    int fps_x, fps_y, fps_on;
    float fps;
    int64_t fps_window_ms;
    int fps_frames;
    int paused, exited, running, lua_hosted;
    MenuItem menu[MAX_MENU_ITEMS];
    uint32_t file_error;    /* guest string for file->geterr */
    uint32_t system_info;
} G;

enum { KIND_MENU = 100, KIND_FILE = 101 };

static int64_t now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static double now_seconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + now.tv_nsec / 1e9;
}

/* ---- playdate->system ----------------------------------------------- */
static void sys_realloc(NativeCall *c)
{
    uint32_t p = arg_p(c, 0);
    uint32_t size = arg_u(c, 1);
    if (!size) {
        native_free(c->native, p);
        ret_u(c, 0);
        return;
    }
    ret_u(c, native_realloc(c->native, p, size));
}

/* Format with the call's variadic arguments into a fresh guest string. */
static uint32_t format_guest(NativeCall *c, const char *format, int *length)
{
    char small[1024];
    int reg = c->va_reg;
    uint32_t addr = c->va_addr;
    int n = native_format(c, format, small, sizeof small);
    if (n < 0)
        n = 0;
    uint32_t out = native_alloc(c->native, (size_t)n + 1);
    char *p = out ? native_host(c->native, out, (size_t)n + 1) : NULL;
    if (!p)
        return 0;
    if ((size_t)n < sizeof small) {
        memcpy(p, small, (size_t)n + 1);
    } else {
        c->va_reg = reg;
        c->va_addr = addr;
        native_format(c, format, p, (size_t)n + 1);
    }
    if (length)
        *length = n;
    return out;
}

static void sys_format_string(NativeCall *c)
{
    uint32_t *out = native_host(c->native, arg_p(c, 0), 4);
    int length = 0;
    uint32_t text = format_guest(c, arg_s(c, 1), &length);
    if (out)
        *out = text;
    else
        native_free(c->native, text);
    ret_i(c, text ? length : -1);
}

static void sys_log(NativeCall *c)
{
    char text[1024];
    native_format(c, arg_s(c, 0), text, sizeof text);
    fprintf(stderr, "%s\n", text);
}

static void sys_error(NativeCall *c)
{
    char text[512];
    native_format(c, arg_s(c, 0), text, sizeof text);
    fprintf(stderr, "game error: %s\n", text);
    native_set_error(c->native, "%s", text);
}

static void sys_get_language(NativeCall *c) { ret_i(c, 0); }

static void sys_current_ms(NativeCall *c) { ret_u(c, (uint32_t)(now_ms() - G.start_ms)); }

/* The Playdate epoch is 2000-01-01 00:00:00 UTC. */
enum { PLAYDATE_EPOCH = 946684800 };

static void sys_seconds_since_epoch(NativeCall *c)
{
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    uint32_t *ms = native_host(c->native, arg_p(c, 0), 4);
    if (ms)
        *ms = (uint32_t)(now.tv_nsec / 1000000);
    ret_u(c, (uint32_t)(now.tv_sec - PLAYDATE_EPOCH));
}

static void sys_draw_fps(NativeCall *c)
{
    G.fps_on = 1;
    G.fps_x = arg_i(c, 0);
    G.fps_y = arg_i(c, 1);
}

static void sys_set_update_callback(NativeCall *c)
{
    G.update = arg_p(c, 0);
    G.update_userdata = arg_p(c, 1);
}

static void sys_get_button_state(NativeCall *c)
{
    uint32_t values[3] = {G.buttons, G.pushed, G.released};
    for (int k = 0; k < 3; k++) {
        uint32_t *p = native_host(c->native, arg_p(c, k), 4);
        if (p)
            *p = values[k];
    }
}

static void sys_nothing(NativeCall *c) { (void)c; }

static void sys_get_accelerometer(NativeCall *c)
{
    /* Lying flat, screen up. */
    float values[3] = {0.0f, 0.0f, -1.0f};
    for (int k = 0; k < 3; k++) {
        uint32_t *p = native_host(c->native, arg_p(c, k), 4);
        if (p)
            *p = float_bits(values[k]);
    }
}

static void sys_crank_change(NativeCall *c) { ret_f(c, G.crank_change); }
static void sys_crank_angle(NativeCall *c) { ret_f(c, G.crank_angle); }
static void sys_zero(NativeCall *c) { ret_i(c, 0); }

static void sys_set_crank_sounds_disabled(NativeCall *c)
{
    ret_i(c, G.crank_sounds_disabled);
    G.crank_sounds_disabled = arg_i(c, 0);
}

static MenuItem *menu_item(uint32_t handle)
{
    return nobj_get(handle, KIND_MENU);
}

static uint32_t add_menu(NativeCall *c, int kind, const char *title, uint32_t callback,
                         uint32_t userdata, int value)
{
    for (int i = 0; i < MAX_MENU_ITEMS; i++) {
        MenuItem *item = &G.menu[i];
        if (item->handle)
            continue;
        memset(item, 0, sizeof *item);
        item->kind = kind;
        snprintf(item->title, sizeof item->title, "%s", title ? title : "");
        item->callback = callback;
        item->userdata = userdata;
        item->value = value;
        item->handle = nobj_new(KIND_MENU, item);
        return item->handle;
    }
    (void)c;
    return 0;
}

static void sys_add_menu_item(NativeCall *c)
{
    ret_u(c, add_menu(c, 0, arg_s(c, 0), arg_p(c, 1), arg_p(c, 2), 0));
}

static void sys_add_checkmark_menu_item(NativeCall *c)
{
    ret_u(c, add_menu(c, 1, arg_s(c, 0), arg_p(c, 2), arg_p(c, 3), arg_i(c, 1) != 0));
}

static void sys_add_options_menu_item(NativeCall *c)
{
    uint32_t handle = add_menu(c, 2, arg_s(c, 0), arg_p(c, 3), arg_p(c, 4), 0);
    MenuItem *item = menu_item(handle);
    int count = arg_i(c, 2);
    if (item) {
        uint32_t *titles = native_host(c->native, arg_p(c, 1), 4u * (count > 0 ? (unsigned)count : 1));
        for (int i = 0; titles && i < count && i < 8; i++) {
            const char *option = native_string(c->native, titles[i]);
            snprintf(item->options[i], sizeof item->options[i], "%s", option ? option : "");
            item->option_count = i + 1;
        }
    }
    ret_u(c, handle);
}

static void remove_menu(MenuItem *item)
{
    if (!item)
        return;
    nobj_free(item->handle, KIND_MENU);
    if (item->title_guest)
        native_free(nat, item->title_guest);
    memset(item, 0, sizeof *item);
}

static void sys_remove_all_menu_items(NativeCall *c)
{
    (void)c;
    for (int i = 0; i < MAX_MENU_ITEMS; i++)
        if (G.menu[i].handle)
            remove_menu(&G.menu[i]);
}

static void sys_remove_menu_item(NativeCall *c) { remove_menu(menu_item(arg_p(c, 0))); }

static void sys_get_menu_value(NativeCall *c)
{
    MenuItem *item = menu_item(arg_p(c, 0));
    ret_i(c, item ? item->value : 0);
}

static void sys_set_menu_value(NativeCall *c)
{
    MenuItem *item = menu_item(arg_p(c, 0));
    if (item)
        item->value = arg_i(c, 1);
}

static void sys_get_menu_title(NativeCall *c)
{
    MenuItem *item = menu_item(arg_p(c, 0));
    if (!item) {
        ret_u(c, 0);
        return;
    }
    if (item->title_guest)
        native_free(c->native, item->title_guest);
    item->title_guest = native_strdup(c->native, item->title);
    ret_u(c, item->title_guest);
}

static void sys_set_menu_title(NativeCall *c)
{
    MenuItem *item = menu_item(arg_p(c, 0));
    const char *title = arg_s(c, 1);
    if (item)
        snprintf(item->title, sizeof item->title, "%s", title ? title : "");
}

static void sys_get_menu_userdata(NativeCall *c)
{
    MenuItem *item = menu_item(arg_p(c, 0));
    ret_u(c, item ? item->userdata : 0);
}

static void sys_set_menu_userdata(NativeCall *c)
{
    MenuItem *item = menu_item(arg_p(c, 0));
    if (item)
        item->userdata = arg_p(c, 1);
}

static void sys_elapsed(NativeCall *c) { ret_f(c, (float)(now_seconds() - G.elapsed_base)); }
static void sys_reset_elapsed(NativeCall *c) { (void)c; G.elapsed_base = now_seconds(); }
static void sys_battery_percentage(NativeCall *c) { ret_f(c, 100.0f); }
static void sys_battery_voltage(NativeCall *c) { ret_f(c, 4.2f); }

static void sys_timezone_offset(NativeCall *c)
{
    time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    ret_i(c, (int32_t)local.tm_gmtoff);
}

/* struct PDDateTime { uint16_t year; uint8_t month, day, weekday, hour,
 * minute, second; } -- weekday 1 = Monday .. 7 = Sunday. */
static void sys_epoch_to_datetime(NativeCall *c)
{
    time_t t = (time_t)arg_u(c, 0) + PLAYDATE_EPOCH;
    struct tm tm;
    gmtime_r(&t, &tm);
    uint8_t *p = native_host(c->native, arg_p(c, 1), 8);
    if (!p)
        return;
    unsigned year = (unsigned)tm.tm_year + 1900;
    p[0] = (uint8_t)year;
    p[1] = (uint8_t)(year >> 8);
    p[2] = (uint8_t)(tm.tm_mon + 1);
    p[3] = (uint8_t)tm.tm_mday;
    p[4] = (uint8_t)(tm.tm_wday ? tm.tm_wday : 7);
    p[5] = (uint8_t)tm.tm_hour;
    p[6] = (uint8_t)tm.tm_min;
    p[7] = (uint8_t)tm.tm_sec;
}

static void sys_datetime_to_epoch(NativeCall *c)
{
    const uint8_t *p = native_host(c->native, arg_p(c, 0), 8);
    if (!p) {
        ret_u(c, 0);
        return;
    }
    struct tm tm = {0};
    tm.tm_year = (p[0] | p[1] << 8) - 1900;
    tm.tm_mon = p[2] - 1;
    tm.tm_mday = p[3];
    tm.tm_hour = p[5];
    tm.tm_min = p[6];
    tm.tm_sec = p[7];
    ret_u(c, (uint32_t)(timegm(&tm) - PLAYDATE_EPOCH));
}

static void sys_set_button_callback(NativeCall *c)
{
    G.button_callback = arg_p(c, 0);
    G.button_userdata = arg_p(c, 1);
}

static void sys_va_format_string(NativeCall *c)
{
    uint32_t *out = native_host(c->native, arg_p(c, 0), 4);
    int length = 0;
    uint32_t text = format_guest(c, arg_s(c, 1), &length);
    if (out)
        *out = text;
    ret_i(c, text ? length : -1);
}

static void sys_delay(NativeCall *c)
{
    uint32_t ms = arg_u(c, 0);
    if (ms > 1000)
        ms = 1000;
    struct timespec wait = {0, (long)ms * 1000000L};
    nanosleep(&wait, NULL);
}

static void sys_get_server_time(NativeCall *c)
{
    uint64_t args[2] = {0, native_strdup(c->native, "No network on Q2")};
    native_invoke(c->native, arg_p(c, 0), "pp", args, 'n', NULL);
    native_free(c->native, (uint32_t)args[1]);
}

static void sys_restart_game(NativeCall *c)
{
    (void)c;
    G.exited = 1;
    native_request_stop(1);
}

static void sys_get_system_info(NativeCall *c)
{
    /* struct PDInfo { uint32_t osversion; PDLanguage language; } */
    if (!G.system_info) {
        G.system_info = native_alloc(c->native, 8);
        uint32_t *p = native_host(c->native, G.system_info, 8);
        if (p) {
            p[0] = 0x00030000u;
            p[1] = 0;
        }
    }
    ret_u(c, G.system_info);
}

static void sys_localized_text(NativeCall *c) { ret_u(c, arg_p(c, 0)); }
static void sys_volume(NativeCall *c) { ret_f(c, 1.0f); }

static void sys_exit_to_launcher(NativeCall *c)
{
    (void)c;
    G.exited = 1;
    native_request_stop(1);
}

/* ---- playdate->display ---------------------------------------------- */
static void display_width(NativeCall *c) { ret_i(c, LCD_COLUMNS / G.scale); }
static void display_height(NativeCall *c) { ret_i(c, LCD_ROWS / G.scale); }

static void display_set_refresh_rate(NativeCall *c)
{
    float rate = arg_f(c, 0);
    G.refresh_rate = rate < 0 ? 30 : rate > 50 ? 50 : rate;
}

static void display_set_inverted(NativeCall *c) { G.inverted = arg_i(c, 0) != 0; }

static void display_set_scale(NativeCall *c)
{
    unsigned s = arg_u(c, 0);
    G.scale = s == 2 || s == 4 || s == 8 ? (int)s : 1;
}

static void display_set_mosaic(NativeCall *c)
{
    G.mosaic_x = (int)(arg_u(c, 0) & 3);
    G.mosaic_y = (int)(arg_u(c, 1) & 3);
}

static void display_set_flipped(NativeCall *c)
{
    G.flip_x = arg_i(c, 0) != 0;
    G.flip_y = arg_i(c, 1) != 0;
}

static void display_set_offset(NativeCall *c)
{
    G.offset_x = arg_i(c, 0);
    G.offset_y = arg_i(c, 1);
}

static void display_refresh_rate(NativeCall *c) { ret_f(c, G.refresh_rate); }
static void display_fps(NativeCall *c) { ret_f(c, G.fps); }

/* ---- playdate->file ------------------------------------------------- */
enum { FILE_READ = 1, FILE_READ_DATA = 2, FILE_WRITE = 4, FILE_APPEND = 8 };

static void file_fail(const char *what, const char *path)
{
    char text[512];
    snprintf(text, sizeof text, "%s %s: %s", what, path ? path : "", strerror(errno ? errno : ENOENT));
    if (G.file_error)
        native_free(nat, G.file_error);
    G.file_error = native_strdup(nat, text);
}

static void file_geterr(NativeCall *c)
{
    if (!G.file_error)
        G.file_error = native_strdup(c->native, "");
    ret_u(c, G.file_error);
}

static int game_path(const char *given, char *rel, size_t size)
{
    errno = EINVAL;
    return file_normalize(given, rel, size);
}

typedef struct {
    char **names;
    int count, capacity;
} NameList;

static void add_name(NameList *list, const char *name)
{
    for (int i = 0; i < list->count; i++)
        if (!strcmp(list->names[i], name))
            return;
    if (list->count == list->capacity) {
        int capacity = list->capacity ? list->capacity * 2 : 32;
        char **grown = realloc(list->names, (size_t)capacity * sizeof *grown);
        if (!grown)
            return;
        list->names = grown;
        list->capacity = capacity;
    }
    list->names[list->count] = strdup(name);
    if (list->names[list->count])
        list->count++;
}

static void collect(NameList *list, const char *base, const char *rel, int hidden)
{
    char dir_path[1600];
    if (file_join_path(base, rel, dir_path, sizeof dir_path) != 0)
        return;
    DIR *dir = opendir(dir_path);
    if (!dir)
        return;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        if (!hidden && entry->d_name[0] == '.')
            continue;
        char child[2200], name[300];
        struct stat sb;
        snprintf(child, sizeof child, "%s/%s", dir_path, entry->d_name);
        int is_dir = stat(child, &sb) == 0 && S_ISDIR(sb.st_mode);
        snprintf(name, sizeof name, "%s%s", entry->d_name, is_dir ? "/" : "");
        add_name(list, name);
    }
    closedir(dir);
}

static int compare_names(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void file_listfiles(NativeCall *c)
{
    char rel[300];
    if (game_path(arg_s(c, 0), rel, sizeof rel) != 0) {
        file_fail("listfiles", arg_s(c, 0));
        ret_i(c, -1);
        return;
    }
    NameList list = {0};
    collect(&list, file_saves_dir(), rel, arg_i(c, 3));
    collect(&list, file_bundle_dir(), rel, arg_i(c, 3));
    qsort(list.names, (size_t)list.count, sizeof *list.names, compare_names);
    uint32_t callback = arg_p(c, 1), userdata = arg_p(c, 2);
    for (int i = 0; i < list.count; i++) {
        uint32_t name = native_strdup(c->native, list.names[i]);
        uint64_t args[2] = {name, userdata};
        native_invoke(c->native, callback, "pp", args, 'n', NULL);
        native_free(c->native, name);
        free(list.names[i]);
    }
    free(list.names);
    ret_i(c, 0);
}

static int lookup(const char *rel, struct stat *sb, char *full, size_t size)
{
    if (file_join_path(file_saves_dir(), rel, full, size) == 0 && stat(full, sb) == 0)
        return 0;
    if (file_join_path(file_bundle_dir(), rel, full, size) == 0 && stat(full, sb) == 0)
        return 0;
    errno = ENOENT;
    return -1;
}

static void file_stat(NativeCall *c)
{
    char rel[300], full[1600];
    struct stat sb;
    if (game_path(arg_s(c, 0), rel, sizeof rel) != 0 || lookup(rel, &sb, full, sizeof full) != 0) {
        file_fail("stat", arg_s(c, 0));
        ret_i(c, -1);
        return;
    }
    /* struct FileStat { int isdir; unsigned size; int m_year, m_month,
     * m_day, m_hour, m_minute, m_second; } */
    int32_t *p = native_host(c->native, arg_p(c, 1), 32);
    if (p) {
        struct tm tm;
        localtime_r(&sb.st_mtime, &tm);
        p[0] = S_ISDIR(sb.st_mode);
        p[1] = (int32_t)sb.st_size;
        p[2] = tm.tm_year + 1900;
        p[3] = tm.tm_mon + 1;
        p[4] = tm.tm_mday;
        p[5] = tm.tm_hour;
        p[6] = tm.tm_min;
        p[7] = tm.tm_sec;
    }
    ret_i(c, 0);
}

static void file_mkdir(NativeCall *c)
{
    char rel[300], full[1600];
    if (game_path(arg_s(c, 0), rel, sizeof rel) != 0 ||
        file_join_path(file_saves_dir(), rel, full, sizeof full) != 0 ||
        file_mkdir_parents(full) != 0) {
        file_fail("mkdir", arg_s(c, 0));
        ret_i(c, -1);
        return;
    }
    ret_i(c, 0);
}

static void file_unlink(NativeCall *c)
{
    char rel[300], full[1600];
    struct stat sb;
    if (game_path(arg_s(c, 0), rel, sizeof rel) != 0 || !rel[0] ||
        file_join_path(file_saves_dir(), rel, full, sizeof full) != 0 ||
        lstat(full, &sb) != 0 ||
        (arg_i(c, 1) ? file_remove_recursive(full) : remove(full)) != 0) {
        file_fail("unlink", arg_s(c, 0));
        ret_i(c, -1);
        return;
    }
    ret_i(c, 0);
}

static void file_rename(NativeCall *c)
{
    char from_rel[300], to_rel[300], from[1600], to[1600];
    if (game_path(arg_s(c, 0), from_rel, sizeof from_rel) != 0 ||
        game_path(arg_s(c, 1), to_rel, sizeof to_rel) != 0 ||
        file_join_path(file_saves_dir(), from_rel, from, sizeof from) != 0 ||
        file_resolve_write(to_rel, to, sizeof to) != 0 ||
        rename(from, to) != 0) {
        file_fail("rename", arg_s(c, 0));
        ret_i(c, -1);
        return;
    }
    ret_i(c, 0);
}

static void file_open(NativeCall *c)
{
    char rel[300], full[1600];
    const char *name = arg_s(c, 0);
    int mode = arg_i(c, 1);
    const char *how = NULL;
    if (game_path(name, rel, sizeof rel) != 0 || !rel[0]) {
        file_fail("open", name);
        ret_u(c, 0);
        return;
    }
    if (mode & (FILE_WRITE | FILE_APPEND)) {
        how = mode & FILE_APPEND ? "ab" : "wb";
        if (file_resolve_write(rel, full, sizeof full) != 0) {
            file_fail("open", name);
            ret_u(c, 0);
            return;
        }
    } else {
        how = "rb";
        int found;
        if ((mode & FILE_READ_DATA) && !(mode & FILE_READ))
            found = file_resolve_read(rel, 1, full, sizeof full);
        else if ((mode & FILE_READ) && !(mode & FILE_READ_DATA))
            found = file_join_path(file_bundle_dir(), rel, full, sizeof full) == 0 &&
                    access(full, R_OK) == 0 ? 0 : -1;
        else
            found = file_resolve_read(rel, 0, full, sizeof full);
        if (found != 0) {
            errno = ENOENT;
            file_fail("open", name);
            ret_u(c, 0);
            return;
        }
    }
    FILE *file = fopen(full, how);
    if (!file) {
        file_fail("open", name);
        ret_u(c, 0);
        return;
    }
    uint32_t handle = nobj_new(KIND_FILE, file);
    if (!handle)
        fclose(file);
    ret_u(c, handle);
}

static FILE *file_of(NativeCall *c)
{
    FILE *file = nobj_get(arg_p(c, 0), KIND_FILE);
    if (!file) {
        errno = EBADF;
        file_fail("file", "");
    }
    return file;
}

static void file_close(NativeCall *c)
{
    FILE *file = file_of(c);
    if (!file) {
        ret_i(c, -1);
        return;
    }
    nobj_free(arg_p(c, 0), KIND_FILE);
    ret_i(c, fclose(file) == 0 ? 0 : -1);
}

static void file_read(NativeCall *c)
{
    FILE *file = file_of(c);
    uint32_t length = arg_u(c, 2);
    void *buffer = length ? native_host(c->native, arg_p(c, 1), length) : NULL;
    if (!file || (length && !buffer)) {
        ret_i(c, -1);
        return;
    }
    size_t got = length ? fread(buffer, 1, length, file) : 0;
    if (got < length && ferror(file)) {
        file_fail("read", "");
        ret_i(c, -1);
        return;
    }
    ret_i(c, (int32_t)got);
}

static void file_write(NativeCall *c)
{
    FILE *file = file_of(c);
    uint32_t length = arg_u(c, 2);
    const void *buffer = length ? native_host(c->native, arg_p(c, 1), length) : NULL;
    if (!file || (length && !buffer)) {
        ret_i(c, -1);
        return;
    }
    size_t put = length ? fwrite(buffer, 1, length, file) : 0;
    if (put < length) {
        file_fail("write", "");
        ret_i(c, -1);
        return;
    }
    ret_i(c, (int32_t)put);
}

static void file_flush(NativeCall *c)
{
    FILE *file = file_of(c);
    ret_i(c, file && fflush(file) == 0 ? 0 : -1);
}

static void file_tell(NativeCall *c)
{
    FILE *file = file_of(c);
    ret_i(c, file ? (int32_t)ftell(file) : -1);
}

static void file_seek(NativeCall *c)
{
    FILE *file = file_of(c);
    int whence = arg_i(c, 2);
    ret_i(c, file && whence >= 0 && whence <= 2 &&
                     fseek(file, arg_i(c, 1), whence == 0 ? SEEK_SET : whence == 1 ? SEEK_CUR : SEEK_END) == 0
                 ? 0 : -1);
}

static void close_file(uint32_t handle, void *ptr)
{
    (void)handle;
    fclose(ptr);
}

/* ---- binding ---------------------------------------------------------- */
const NativeBinding native_sys_bindings[] = {
    {"playdate_sys_realloc", sys_realloc},
    {"playdate_sys_formatString", sys_format_string},
    {"playdate_sys_logToConsole", sys_log},
    {"playdate_sys_error", sys_error},
    {"playdate_sys_getLanguage", sys_get_language},
    {"playdate_sys_getCurrentTimeMilliseconds", sys_current_ms},
    {"playdate_sys_getSecondsSinceEpoch", sys_seconds_since_epoch},
    {"playdate_sys_drawFPS", sys_draw_fps},
    {"playdate_sys_setUpdateCallback", sys_set_update_callback},
    {"playdate_sys_getButtonState", sys_get_button_state},
    {"playdate_sys_setPeripheralsEnabled", sys_nothing},
    {"playdate_sys_getAccelerometer", sys_get_accelerometer},
    {"playdate_sys_getCrankChange", sys_crank_change},
    {"playdate_sys_getCrankAngle", sys_crank_angle},
    {"playdate_sys_isCrankDocked", sys_zero},
    {"playdate_sys_setCrankSoundsDisabled", sys_set_crank_sounds_disabled},
    {"playdate_sys_getFlipped", sys_zero},
    {"playdate_sys_setAutoLockDisabled", sys_nothing},
    {"playdate_sys_setMenuImage", sys_nothing},
    {"playdate_sys_addMenuItem", sys_add_menu_item},
    {"playdate_sys_addCheckmarkMenuItem", sys_add_checkmark_menu_item},
    {"playdate_sys_addOptionsMenuItem", sys_add_options_menu_item},
    {"playdate_sys_removeAllMenuItems", sys_remove_all_menu_items},
    {"playdate_sys_removeMenuItem", sys_remove_menu_item},
    {"playdate_sys_getMenuItemValue", sys_get_menu_value},
    {"playdate_sys_setMenuItemValue", sys_set_menu_value},
    {"playdate_sys_getMenuItemTitle", sys_get_menu_title},
    {"playdate_sys_setMenuItemTitle", sys_set_menu_title},
    {"playdate_sys_getMenuItemUserdata", sys_get_menu_userdata},
    {"playdate_sys_setMenuItemUserdata", sys_set_menu_userdata},
    {"playdate_sys_getReduceFlashing", sys_zero},
    {"playdate_sys_getElapsedTime", sys_elapsed},
    {"playdate_sys_resetElapsedTime", sys_reset_elapsed},
    {"playdate_sys_getBatteryPercentage", sys_battery_percentage},
    {"playdate_sys_getBatteryVoltage", sys_battery_voltage},
    {"playdate_sys_getTimezoneOffset", sys_timezone_offset},
    {"playdate_sys_shouldDisplay24HourTime", sys_zero},
    {"playdate_sys_convertEpochToDateTime", sys_epoch_to_datetime},
    {"playdate_sys_convertDateTimeToEpoch", sys_datetime_to_epoch},
    {"playdate_sys_clearICache", sys_nothing},
    {"playdate_sys_setButtonCallback", sys_set_button_callback},
    {"playdate_sys_setSerialMessageCallback", sys_nothing},
    {"playdate_sys_vaFormatString", sys_va_format_string},
    {"playdate_sys_delay", sys_delay},
    {"playdate_sys_getServerTime", sys_get_server_time},
    {"playdate_sys_restartGame", sys_restart_game},
    {"playdate_sys_getLaunchArgs", sys_zero},
    {"playdate_sys_sendMirrorData", sys_zero},
    {"playdate_sys_getSystemInfo", sys_get_system_info},
    {"playdate_sys_getLocalizedText", sys_localized_text},
    {"playdate_sys_getVolume", sys_volume},
    {"playdate_sys_getPowerStatus", sys_zero},
    {"playdate_sys_exitToLauncher", sys_exit_to_launcher},
    {"playdate_display_getWidth", display_width},
    {"playdate_display_getHeight", display_height},
    {"playdate_display_setRefreshRate", display_set_refresh_rate},
    {"playdate_display_setInverted", display_set_inverted},
    {"playdate_display_setScale", display_set_scale},
    {"playdate_display_setMosaic", display_set_mosaic},
    {"playdate_display_setFlipped", display_set_flipped},
    {"playdate_display_setOffset", display_set_offset},
    {"playdate_display_getRefreshRate", display_refresh_rate},
    {"playdate_display_getFPS", display_fps},
    {"playdate_file_geterr", file_geterr},
    {"playdate_file_listfiles", file_listfiles},
    {"playdate_file_stat", file_stat},
    {"playdate_file_mkdir", file_mkdir},
    {"playdate_file_unlink", file_unlink},
    {"playdate_file_rename", file_rename},
    {"playdate_file_open", file_open},
    {"playdate_file_close", file_close},
    {"playdate_file_read", file_read},
    {"playdate_file_write", file_write},
    {"playdate_file_flush", file_flush},
    {"playdate_file_tell", file_tell},
    {"playdate_file_seek", file_seek},
    {NULL, NULL},
};

void native_api_bind(NativeHandler handlers[])
{
    const NativeBinding *lists[] = {native_sys_bindings, native_gfx_bindings,
                                    native_sprite_bindings, native_sound_bindings,
                                    native_lua_bindings, native_json_bindings};
    for (size_t l = 0; l < sizeof lists / sizeof *lists; l++)
        for (const NativeBinding *b = lists[l]; b->name; b++) {
            int found = 0;
            size_t n = strlen(b->name);
            int wildcard = n && b->name[n - 1] == '*';
            for (int i = 0; i < NATIVE_FUNC_COUNT; i++)
                if (wildcard ? !handlers[i] && !strncmp(native_funcs[i].name, b->name, n - 1)
                             : !strcmp(native_funcs[i].name, b->name)) {
                    handlers[i] = b->handler;
                    found = 1;
                }
            if (!found)
                fprintf(stderr, "native: no API slot for %s\n", b->name);
        }
}

/* ---- the game interface ----------------------------------------------- */
static void fail(const char *message)
{
    if (!G.error[0])
        snprintf(G.error, sizeof G.error, "%s", message);
}

static int check(void)
{
    if (nat && native_error(nat)[0]) {
        fail(native_error(nat));
        return -1;
    }
    return G.error[0] ? -1 : 0;
}

static int game_open(const char *bundle, char *error, size_t error_size, int mixed);

int native_game_open(const char *bundle, char *error, size_t error_size)
{
    return game_open(bundle, error, error_size, 0) == 0 ? 0 : -1;
}

int native_game_open_mixed(const char *bundle, char *error, size_t error_size)
{
    return game_open(bundle, error, error_size, 1);
}

int native_lua_ready(void) { return nat && G.lua_hosted; }

void native_game_lua_frame(unsigned buttons, float crank_degrees)
{
    if (!nat || !native_lua_active())
        return;
    native_game_input(buttons, crank_degrees);
    native_sound_callbacks();
    native_lua_frame_done();
}

static int game_open(const char *bundle, char *error, size_t error_size, int mixed)
{
    native_game_close();
    memset(&G, 0, sizeof G);
    snprintf(G.bundle, sizeof G.bundle, "%s", bundle);
    G.scale = 1;
    G.refresh_rate = 30;
    G.start_ms = G.fps_window_ms = now_ms();
    G.elapsed_base = now_seconds();
    native_request_stop(0);
    file_set_bundle(bundle);
    image_set_bundle(bundle);

    nat = native_open(bundle, error, error_size);
    if (!nat)
        return -1;
    G.running = 1;
    native_gfx_start();
    native_sprite_start();
    native_sound_start();
    native_gfx_begin_frame();
    native_event(nat, NATIVE_EVENT_INIT, 0);
    if (check() != 0 || G.exited) {
        snprintf(error, error_size, "%s", G.error[0] ? G.error : "The game exited during start-up");
        native_game_close();
        return -1;
    }
    if (!G.update) {
        if (mixed) {
            /* Lua runs the game; C answers its calls. */
            G.running = 0;
            G.lua_hosted = 1;
            return 1;
        }
        snprintf(error, error_size, "This game uses Lua as well as C; open it with its main.pdz");
        native_game_close();
        return -1;
    }
    return 0;
}

void native_game_input(unsigned buttons, float crank_degrees)
{
    unsigned before = G.buttons;
    G.pushed = buttons & ~before;
    G.released = before & ~buttons;
    G.buttons = buttons;
    G.crank_change = crank_degrees;
    G.crank_angle = fmodf(G.crank_angle + crank_degrees, 360.0f);
    if (G.crank_angle < 0)
        G.crank_angle += 360.0f;
    if (!nat || !G.button_callback)
        return;
    /* setButtonCallback: one call per change; a nonzero return from the
     * callback would stop the button from reaching getButtonState. */
    unsigned changed = G.pushed | G.released;
    for (unsigned bit = 1; bit <= 32; bit <<= 1) {
        if (!(changed & bit))
            continue;
        uint64_t args[4] = {bit, (buttons & bit) != 0, (uint32_t)(now_ms() - G.start_ms),
                            G.button_userdata};
        native_invoke(nat, G.button_callback, "iiup", args, 'i', NULL);
    }
}

int native_game_update(void)
{
    if (!nat || !G.running)
        return -1;
    if (G.paused)
        return 0;
    native_sound_callbacks();
    if (check() != 0)
        return -1;
    native_gfx_begin_frame();
    uint64_t args[1] = {G.update_userdata};
    uint64_t changed = native_invoke(nat, G.update, "p", args, 'i', NULL);
    if (check() != 0)
        return -1;
    if (G.exited) {
        fail("The game exited");
        return -1;
    }
    int64_t now = now_ms();
    G.fps_frames++;
    if (now - G.fps_window_ms >= 1000) {
        G.fps = (float)(G.fps_frames * 1000.0 / (double)(now - G.fps_window_ms));
        G.fps_frames = 0;
        G.fps_window_ms = now;
    }
    if (!(uint32_t)changed)
        return 0;
    if (G.fps_on)
        native_gfx_fps(G.fps_x, G.fps_y, G.fps);
    native_game_present();
    return 1;
}

void native_game_present(void)
{
    uint8_t *frame = native_gfx_frame(), *display = native_gfx_display();
    if (frame && display)
        memcpy(display, frame, LCD_ROWS * LCD_ROWSIZE);
}

/* The displayed frame lives in guest memory (getDisplayFrame returns it,
 * and games such as Life write to it). */
const uint8_t *native_game_shown(void)
{
    static uint8_t white[LCD_ROWS * LCD_ROWSIZE];
    const uint8_t *display = nat ? native_gfx_display() : NULL;
    if (display)
        return display;
    memset(white, 0xff, sizeof white);
    return white;
}

void native_game_frame(uint8_t out[LCD_ROWS][LCD_COLUMNS])
{
    const uint8_t *shown = native_game_shown();
    int scale = G.scale;
    for (int y = 0; y < LCD_ROWS; y++) {
        int sy = y - G.offset_y;
        if (G.flip_y)
            sy = LCD_ROWS - 1 - sy;
        sy /= scale;
        if (G.mosaic_y)
            sy -= sy % (G.mosaic_y + 1);
        for (int x = 0; x < LCD_COLUMNS; x++) {
            int sx = x - G.offset_x;
            if (G.flip_x)
                sx = LCD_COLUMNS - 1 - sx;
            int white = 0;
            if (sx >= 0 && sy >= 0 && sx < LCD_COLUMNS && sy < LCD_ROWS) {
                sx /= scale;
                if (G.mosaic_x)
                    sx -= sx % (G.mosaic_x + 1);
                white = (shown[sy * LCD_ROWSIZE + sx / 8] >> (7 - sx % 8)) & 1;
            }
            if (G.inverted)
                white = !white;
            out[y][x] = (uint8_t)!white;    /* card frames: 1 = ink */
        }
    }
}

void native_game_pause(int paused)
{
    if (!nat || !G.running || G.paused == !!paused)
        return;
    G.paused = !!paused;
    native_event(nat, paused ? NATIVE_EVENT_PAUSE : NATIVE_EVENT_RESUME, 0);
    check();
}

int native_game_menu_count(void)
{
    int count = 0;
    for (int i = 0; i < MAX_MENU_ITEMS; i++)
        if (G.menu[i].handle)
            count++;
    return count;
}

static MenuItem *nth_menu(int index)
{
    for (int i = 0; i < MAX_MENU_ITEMS; i++)
        if (G.menu[i].handle && index-- == 0)
            return &G.menu[i];
    return NULL;
}

void native_game_menu_label(int index, char *out, size_t size)
{
    MenuItem *item = nth_menu(index);
    if (!item) {
        snprintf(out, size, "%s", "");
        return;
    }
    if (item->kind == 1)
        snprintf(out, size, "%s: %s", item->title, item->value ? "on" : "off");
    else if (item->kind == 2 && item->option_count)
        snprintf(out, size, "%s: %s", item->title,
                 item->options[item->value >= 0 && item->value < item->option_count ? item->value : 0]);
    else
        snprintf(out, size, "%s", item->title);
}

void native_game_menu_select(int index)
{
    MenuItem *item = nth_menu(index);
    if (!item || !nat)
        return;
    if (item->kind == 1)
        item->value = !item->value;
    else if (item->kind == 2 && item->option_count)
        item->value = (item->value + 1) % item->option_count;
    uint64_t args[1] = {item->userdata};
    native_invoke(nat, item->callback, "p", args, 'n', NULL);
    check();
}

void native_game_close(void)
{
    if (!nat)
        return;
    if ((G.running || G.lua_hosted) && !native_error(nat)[0] && !G.exited) {
        native_request_stop(0);
        native_event(nat, NATIVE_EVENT_TERMINATE, 0);
    }
    native_request_stop(0);
    native_lua_detach();
    nobj_each(KIND_FILE, close_file);
    native_sound_stop();
    native_sprite_stop();
    native_gfx_stop();
    native_close(nat);
    nat = NULL;
    nobj_reset();
    G.running = G.lua_hosted = 0;
}

const char *native_game_error(void) { return G.error; }
float native_game_refresh_rate(void) { return G.refresh_rate; }
int native_game_running(void) { return nat && G.running; }
