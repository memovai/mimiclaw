#include <assert.h>
#include <string.h>
#include "driver/gpio.h"
#include "tools/tool_gpio.h"
#include "tools/lua_mod_gpio.h"
#include "mimi_lua.h"
#include "lua.h"
#include "lauxlib.h"

static int direction_changes, input_enabled[GPIO_NUM_MAX], levels[GPIO_NUM_MAX], fail_pin = -1;
static mimi_lua_openf_t open_module;

esp_err_t mimi_lua_register_module(const char *name, mimi_lua_openf_t fn)
{
    assert(!strcmp(name, "gpio"));
    open_module = fn;
    return ESP_OK;
}
esp_err_t gpio_input_enable(int pin)
{
    if (pin == fail_pin) return ESP_FAIL;
    input_enabled[pin] = 1;
    return ESP_OK;
}
esp_err_t gpio_set_direction(int pin, int mode)
{
    assert(mode == GPIO_MODE_INPUT_OUTPUT);
    direction_changes++;
    return ESP_OK;
}
esp_err_t gpio_set_level(int pin, int level)
{
    levels[pin] = level;
    return ESP_OK;
}
int gpio_get_level(int pin)
{
    assert(input_enabled[pin] && pin != fail_pin);
    return levels[pin];
}

int main(void)
{
    char buf[512];
    const char *pin = "{\"pin\":38}";
    assert(tool_gpio_write_execute("{\"pin\":38,\"state\":1}", buf, sizeof(buf)) == ESP_OK);
    assert(tool_gpio_read_execute(pin, buf, sizeof(buf)) == ESP_OK && strstr(buf,"HIGH"));
    assert(tool_gpio_read_all_execute("{}", buf, sizeof(buf)) == ESP_OK);
    assert(strstr(buf,"38=HIGH") && !input_enabled[19] && !input_enabled[20]);
    assert(tool_gpio_read_all_execute("{}", buf, 8) == ESP_ERR_NO_MEM && !*buf);
    assert(tool_gpio_read_execute("{\"pin\":1.5}", buf, sizeof(buf)) == ESP_ERR_INVALID_ARG);
    assert(tool_gpio_write_execute("{\"pin\":38,\"state\":2}", buf, sizeof(buf)) == ESP_ERR_INVALID_ARG);
    assert(lua_mod_gpio_register() == ESP_OK);
    lua_State *L = luaL_newstate();
    luaL_requiref(L, "gpio", open_module, 1);
    assert(luaL_dostring(L, "return gpio.read(38)") == LUA_OK && lua_tointeger(L, -1) == 1);
    assert(luaL_dostring(L, "gpio.write(38, 2)") != LUA_OK);
    assert(luaL_dostring(L, "gpio.read(19)") != LUA_OK);
    fail_pin = 38;
    assert(luaL_dostring(L, "gpio.read(38)") != LUA_OK);
    assert(tool_gpio_read_execute(pin, buf, sizeof(buf)) == ESP_FAIL);
    assert(tool_gpio_read_all_execute("{}", buf, sizeof(buf)) == ESP_FAIL);
    assert(strstr(buf,"pin 38") && direction_changes == 1 && levels[38] == 1);
    lua_close(L);
    puts("C and Lua GPIO reads preserve output mode and propagate failures: PASS");
}
