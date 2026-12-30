#include "heuge.h"
#include "search.h"
#include "mimi_lua.h"
#include "lauxlib.h"
#include "esp_console.h"
#include "tools/tool_registry.h"
#include <stdio.h>
#include <string.h>

static int run(lua_State *L)
{
    size_t n, h;
    const char *name = luaL_checklstring(L, 1, &n);
    const char *hex = luaL_checklstring(L, 2, &h);
    double value, margin;
    if (strlen(name) != n || strlen(hex) != h || !tool_registry_lua_enabled() ||
        heuge_predict(name, hex, &value, &margin))
        return luaL_error(L, "Heuge inference failed");
    lua_pushnumber(L, value);
    lua_pushnumber(L, margin);
    return 2;
}

static int fit(lua_State *L)
{
    size_t n, m;
    const char *train = luaL_checklstring(L, 1, &n);
    const char *valid = luaL_checklstring(L, 2, &m);
    if (n != strlen(train) || m != strlen(valid) || !tool_registry_lua_enabled())
        return luaL_error(L, "invalid samples or Lua disabled");
    heuge_fit_t result;
    int status = heuge_fit(train, valid, &result);
    if (status != 1) {
        lua_pushnil(L);
        lua_pushstring(L, status ? "no_fit" : "invalid_samples");
        return 2;
    }
    lua_pushstring(L, result.params);
    lua_pushinteger(L, result.correct);
    lua_pushinteger(L, result.total);
    return 3;
}

static int observe(lua_State *L)
{
    size_t n, m;
    const char *task = luaL_checklstring(L, 1, &n);
    const char *sample = luaL_checklstring(L, 2, &m);
    if (n != strlen(task) || m != strlen(sample) || !tool_registry_lua_enabled())
        return luaL_error(L, "invalid observation or Lua disabled");
    char out[256];
    int status = heuge_observe(task, sample, out, sizeof(out));
    lua_pushboolean(L, !status);
    lua_pushstring(L, out);
    return 2;
}

static int open_heuge(lua_State *L)
{
    lua_newtable(L);
    lua_pushcfunction(L, observe);
    lua_setfield(L, -2, "observe");
    lua_pushcfunction(L, fit);
    lua_setfield(L, -2, "fit_threshold");
    lua_pushcfunction(L, run);
    lua_setfield(L, -2, "run");
    return 1;
}

static int command(int argc, char **argv)
{
    if (!tool_registry_lua_enabled()) {
        puts("HEUGE {\"error\":\"lua_disabled\"}");
        return 1;
    }
    return heuge_command(argc, argv);
}

void heuge_register(void)
{
    heuge_restore();
    const esp_console_cmd_t cmd = {
        .command = "heuge", .help = "heuge list | run <model> <hex> | fit/build <train> <valid> | observe <task> <sample> | history | forget <task> | status | approve <params> <holdout> | reject <params> | rollback | stage/trial/discard", .func = command
    };
    ESP_ERROR_CHECK(mimi_lua_register_module("heuge", open_heuge));
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}
