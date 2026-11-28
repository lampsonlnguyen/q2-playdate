#pragma once

#include <stddef.h>
#include "lua.h"

/* Bundle directory used to resolve file paths (set by bundle_open,
 * alongside image_set_bundle). Also records the per-game saves
 * directory (CARD_ROOT/saves/<builtin|game>-<name>) used as the
 * writable data folder. */
void file_set_bundle(const char *bundle);

/* Install playdate.file and playdate.metadata on the playdate table
 * at the top of the Lua stack (same discipline as runtime_install). */
void file_install(lua_State *lua);

/* For the native API: the current bundle and saves directories, and the
 * same path normalization the Lua API uses (0 on success). */
const char *file_bundle_dir(void);
const char *file_saves_dir(void);
int file_normalize(const char *given, char *rel, size_t size);
/* Resolve a game path (already normalized) for reading: the saves dir
 * first, then (unless data_only) the bundle. 0 with the full path. */
int file_resolve_read(const char *rel, int data_only, char *out, size_t size);
/* Resolve for writing in the saves dir, creating parent directories. */
int file_resolve_write(const char *rel, char *out, size_t size);
int file_join_path(const char *base, const char *rel, char *out, size_t size);
int file_mkdir_parents(const char *path);
int file_remove_recursive(const char *path);
