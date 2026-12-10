#include <stdbool.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "mimi_lua_internal.h"

#include <stdio.h>
#include <string.h>
#include <dirent.h>

#include "lua.h"
#include "lauxlib.h"

/* SPIFFS is the only writable root scripts may touch. Enforced here in C. */
#define STORAGE_ROOT     "/spiffs/"
#define STORAGE_ROOT_LEN 8
#define STORAGE_READ_MAX  (256 * 1024)

static const char *checked_path(lua_State *L, int idx)
{
    const char *p = luaL_checkstring(L, idx);
    if (strncmp(p, STORAGE_ROOT, STORAGE_ROOT_LEN) != 0) {
        luaL_error(L, "storage: path must start with %s", STORAGE_ROOT);
    }
    return p;
}

static int st_read(lua_State *L)
{
    const char *path = checked_path(L, 1);
    /* storage.read(path) reads a whole file of at most STORAGE_READ_MAX bytes.
       storage.read(path, offset[, length]) reads one window of a larger file:
       at most `length` (default and ceiling STORAGE_READ_MAX) bytes from
       `offset`, returning the bytes and the file's total size, so a script
       can stream an input that does not fit one read. */
    bool windowed = !lua_isnoneornil(L, 2);
    lua_Integer offset = windowed ? luaL_checkinteger(L, 2) : 0;
    lua_Integer want = luaL_optinteger(L, 3, STORAGE_READ_MAX);
    if (offset < 0) return luaL_error(L, "storage.read: offset must be >= 0");
    if (want < 0) want = 0;
    if (want > STORAGE_READ_MAX) want = STORAGE_READ_MAX;
    FILE *f = fopen(path, "r");
    if (!f) {
        lua_pushnil(L);
        lua_pushfstring(L, "cannot open %s", path);
        return 2;
    }
    long total_size = -1;
    if (fseek(f, 0, SEEK_END) == 0) total_size = ftell(f);
    fseek(f, windowed ? (long)offset : 0, SEEK_SET);
    luaL_Buffer b;
    luaL_buffinit(L, &b);
    char chunk[512];
    size_t total = 0, n;
    size_t cap = windowed ? (size_t)want : (size_t)STORAGE_READ_MAX + 1;
    while (total < cap && (n = fread(chunk, 1, (cap - total) < sizeof(chunk) ? (cap - total) : sizeof(chunk), f)) > 0) {
        total += n;
        if (!windowed && total > STORAGE_READ_MAX) {
            fclose(f);
            return luaL_error(L, "storage.read: file exceeds %d bytes; read it in windows with storage.read(path, offset, length)", STORAGE_READ_MAX);
        }
        luaL_addlstring(&b, chunk, n);
    }
    fclose(f);
    luaL_pushresult(&b);
    if (windowed) {
        lua_pushinteger(L, (lua_Integer)total_size);
        return 2;
    }
    return 1;
}

static int st_size(lua_State *L)
{
    const char *path = checked_path(L, 1);
    FILE *f = fopen(path, "r");
    if (!f) { lua_pushnil(L); lua_pushfstring(L, "cannot open %s", path); return 2; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fclose(f);
    lua_pushinteger(L, (lua_Integer)sz);
    return 1;
}

/* Every successful write is noted in the registry so the runtime can tell the
   caller which files this run produced. A model that cannot see a script's
   side effects spends its next iterations checking whether the write took. */
static void note_write(lua_State *L, const char *path, size_t len, const char *mode)
{
    lua_getfield(L, LUA_REGISTRYINDEX, "mimi.storage.writes");
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setfield(L, LUA_REGISTRYINDEX, "mimi.storage.writes");
    }
    lua_pushfstring(L, "%s %s(%d B)", path, mode[0] == 'a' ? "+" : "", (int)len);
    lua_rawseti(L, -2, (lua_Integer)lua_rawlen(L, -2) + 1);
    lua_pop(L, 1);
}

static int write_mode(lua_State *L, const char *mode)
{
    const char *path = checked_path(L, 1);
    size_t len;
    const char *content = luaL_checklstring(L, 2, &len);
    FILE *f = fopen(path, mode);
    if (!f) {
        lua_pushnil(L);
        lua_pushfstring(L, "cannot open %s for writing", path);
        return 2;
    }
    note_write(L, path, len, mode);
    /* Lua strings live in PSRAM. Handing a large PSRAM buffer to one fwrite makes the
       flash driver bounce the whole of it through internal RAM, and when that allocation
       fails the write comes back short (measured on the device: 9 of 9 single 66 KB writes
       failed, 4 KB pieces never did). Copy through a small internal buffer instead. */
    static char *bounce = NULL;
    if (!bounce) bounce = heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t wrote = 0;
    if (bounce) {
        while (wrote < len) {
            size_t n = len - wrote < 4096 ? len - wrote : 4096;
            memcpy(bounce, content + wrote, n);
            size_t w = fwrite(bounce, 1, n, f);
            wrote += w;
            if (w != n) break;
        }
    } else {
        wrote = fwrite(content, 1, len, f);
    }
    fclose(f);
    if (wrote != len) {
        lua_pushnil(L);
        lua_pushstring(L, "short write (storage full?)");
        return 2;
    }
    lua_pushboolean(L, 1);
    return 1;
}

static int st_write(lua_State *L)  { return write_mode(L, "w"); }
static int st_append(lua_State *L) { return write_mode(L, "a"); }

static int st_exists(lua_State *L)
{
    const char *path = checked_path(L, 1);
    FILE *f = fopen(path, "r");
    if (f) { fclose(f); lua_pushboolean(L, 1); }
    else   { lua_pushboolean(L, 0); }
    return 1;
}

static int st_list(lua_State *L)
{
    const char *prefix = luaL_optstring(L, 1, "");
    /* SPIFFS is flat: readdir on the mount returns path-like names. Accept a
     * prefix relative to the mount (e.g. "skills/") for filtering. */
    DIR *dir = opendir("/spiffs");
    lua_newtable(L);
    if (!dir) return 1;
    struct dirent *ent;
    int i = 1;
    size_t plen = strlen(prefix);
    while ((ent = readdir(dir)) != NULL) {
        if (plen == 0 || strncmp(ent->d_name, prefix, plen) == 0) {
            lua_pushstring(L, ent->d_name);
            lua_rawseti(L, -2, i++);
        }
    }
    closedir(dir);
    return 1;
}

int mimi_luaopen_storage(lua_State *L)
{
    static const luaL_Reg fns[] = {
        {"read",   st_read},
        {"write",  st_write},
        {"append", st_append},
        {"exists", st_exists},
        {"size",   st_size},
        {"list",   st_list},
        {NULL, NULL},
    };
    luaL_newlib(L, fns);
    return 1;
}
