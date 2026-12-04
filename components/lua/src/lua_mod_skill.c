#include "mimi_lua_internal.h"

#include <stdio.h>
#include <string.h>

#include "lua.h"
#include "lauxlib.h"

/* skill module: the sandbox's substitute for `require`.
 *
 * A host interpreter resolves modules along a search path the operating system
 * supplies. There is no such path here and no reason to have one: every skill
 * lives at a fixed place on flash, so a script asks for a skill by name and the
 * runtime loads exactly one file, /spiffs/skills/<name>/scripts/lib.lua, as
 * text, in the calling state. What that file returns (normally a table of
 * functions) is what the caller gets. Loading is cached per state, so a skill
 * that two scripts both load in one run is compiled once.
 *
 * The composition story for scripted skills rests on this: a packaged skill
 * exposes a library, and a model-written script (or another skill) calls it. */

#define SKILL_ROOT "/spiffs/skills/"

static int sk_load(lua_State *L)
{
    const char *name = luaL_checkstring(L, 1);
    size_t n = strlen(name);
    if (n == 0 || n > 40 || strpbrk(name, "/\\. ") != NULL) {
        return luaL_error(L, "skill.load: bad skill name '%s'", name);
    }

    /* per-state cache in the registry */
    lua_getfield(L, LUA_REGISTRYINDEX, "mimi.skill.loaded");
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setfield(L, LUA_REGISTRYINDEX, "mimi.skill.loaded");
    }
    lua_getfield(L, -1, name);
    if (!lua_isnil(L, -1)) {
        return 1;                       /* cached module table */
    }
    lua_pop(L, 1);

    char path[128];
    snprintf(path, sizeof(path), SKILL_ROOT "%s/scripts/lib.lua", name);
    if (luaL_loadfilex(L, path, "t") != LUA_OK) {
        return lua_error(L);            /* compile error, with line number */
    }
    lua_call(L, 0, 1);                  /* run the chunk; it returns the module */
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
    }
    lua_pushvalue(L, -1);
    lua_setfield(L, -3, name);          /* cache */
    return 1;
}

static int sk_exists(lua_State *L)
{
    const char *name = luaL_checkstring(L, 1);
    char path[128];
    snprintf(path, sizeof(path), SKILL_ROOT "%s/scripts/lib.lua", name);
    FILE *f = fopen(path, "r");
    if (f) fclose(f);
    lua_pushboolean(L, f != NULL);
    return 1;
}

int mimi_luaopen_skill(lua_State *L)
{
    static const luaL_Reg fns[] = {
        {"load",   sk_load},
        {"exists", sk_exists},
        {NULL, NULL},
    };
    luaL_newlib(L, fns);
    return 1;
}
