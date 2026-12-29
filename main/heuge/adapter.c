#include "heuge.h"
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

static int open_heuge(lua_State *L)
{
    lua_newtable(L);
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
    const esp_console_cmd_t cmd = {
        .command = "heuge", .help = "heuge list | heuge run <model> <hex>", .func = command
    };
    ESP_ERROR_CHECK(mimi_lua_register_module("heuge", open_heuge));
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}
