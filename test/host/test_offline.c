#include <assert.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#define MIMI_SKILLS_PREFIX "skills/"
#define MIMI_AGENT_STACK 24576
#define heap_caps_malloc(n,f) malloc(n)
#define heap_caps_calloc(n,s,f) calloc(n,s)
#define heap_caps_free(p) free(p)
#define heap_caps_realloc(p,n,f) realloc(p,n)
static int64_t now;
static int64_t esp_timer_get_time(void) { return now += 1000; }
static bool enabled;
bool tool_registry_lua_enabled(void) { return enabled; }
typedef struct { const char *command, *help; int (*func)(int,char **); } esp_console_cmd_t;
#define esp_console_cmd_register(cmd) ESP_OK
static void *pending;
#define pdPASS 1
#define xTaskCreate(fn,name,stack,arg,prio,handle) (pending = (arg), pdPASS)
#define vTaskDelete(t) ((void)0)
#define pdMS_TO_TICKS(ms) (ms)
static void vTaskDelay(unsigned ms);
#include "../../components/lua/src/mimi_lua.c"
#include "cli/offline_skill.c"

static int delays;
static void vTaskDelay(unsigned ms)
{
    if (ms == 1000 && ++delays == 11) {
        char *argv[] = {"offline", "stop"};
        assert(offline_cmd(2,argv) == 0);
    }
}
int mimi_luaopen_storage(lua_State *L) { abort(); }
int mimi_luaopen_skill(lua_State *L) { abort(); }
static int gpio_stub(lua_State *L) { lua_newtable(L); return 1; }
static void script(const char *s)
{
    FILE *f = fopen("skills/demo/scripts/main.lua", "w");
    assert(f && fputs(s, f) >= 0 && fclose(f) == 0);
}

int main(void)
{
    assert(mimi_lua_register_module("tool", mimi_luaopen_storage) == ESP_OK);
    assert(mimi_lua_register_module("gpio", gpio_stub) == ESP_OK);
    script("assert(gpio and not storage and not skill and not tool and not io and not os)");
    char *start[] = {"offline", "start", "demo", "10"};
    assert(offline_cmd(4,start) == 1);
    enabled = true;
    assert(offline_cmd(4,(char *[]){ "offline","start","../demo","10" }) == 1);
    assert(offline_cmd(4,(char *[]){ "offline","start","demo","9" }) == 1);
    assert(offline_cmd(4,start) == 0);
    assert(offline_cmd(4,start) == 1);
    script("error('changed')");
    worker(pending);
    assert(state == IDLE && completed == 2 && delays == 11);
    unsigned runs;
    assert(!strcmp(offline_skill_status(&runs), "idle") && runs == 2);
    assert(offline_cmd(4,start) == 0);
    worker(pending);
    assert(state == FAILED && completed == 0);
    assert(offline_cmd(4,start) == 0);
    enabled = false;
    worker(pending);
    assert(state == IDLE && completed == 0);
    puts("Offline scheduling and Lua sandbox: PASS");
}
