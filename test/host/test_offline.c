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
#define ESP_ERR_NVS_NOT_FOUND 0x1102
typedef int nvs_handle_t;
static unsigned char blob[128];
static size_t stored;
static bool io_fail;
#define nvs_open(ns, mode, handle) (*(handle)=1, ESP_OK)
#define nvs_close(h) ((void)0)
#define nvs_commit(h) ESP_OK
static int nvs_set_blob(int h, const char *key, const void *src, size_t len)
{
    if (io_fail) return ESP_FAIL;
    assert(len <= sizeof(blob));
    memcpy(blob, src, len);
    stored = len;
    return ESP_OK;
}
static int nvs_get_blob(int h, const char *key, void *dest, size_t *len)
{
    if (!stored) return ESP_ERR_NVS_NOT_FOUND;
    assert(*len >= stored);
    memcpy(dest, blob, stored);
    *len = stored;
    return ESP_OK;
}
static int nvs_erase_key(int h, const char *key)
{
    if (io_fail) return ESP_FAIL;
    stored = 0;
    return ESP_OK;
}
#define ESP_ERROR_CHECK(expr) assert((expr) == ESP_OK)
#include "heuge/adapter.c"
#include "cli/offline_skill.c"
#undef MIMI_SPIFFS_BASE
#define MIMI_SPIFFS_BASE "."
#include "cli/skill_version.c"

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
    heuge_register();
    assert(command(2, (char *[]){"heuge","list"}) == 1);
    script("assert(gpio and not storage and not skill and not tool and not io and not os) "
           "local ok,msg = heuge.observe('temp','1100') "
           "assert(ok and msg:find('collecting')) "
           "assert(not heuge.observe('temp','1102')) "
           "local p,n,m = heuge.fit_threshold('0000ff01','1100ee01') "
           "assert(p=='8000' and n==2 and m==2 and heuge.run('threshold',p..'c8')==1) "
           "local row = string.rep('0',12)..'fff'..string.rep('0',13) "
           "local pad = string.rep('0',112) "
           "local value, gap = heuge.run('mnist',pad..row:rep(20)..pad) "
           "assert(value == 1 and gap > 0)");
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
    assert(!stored);
    enabled = true;
    char *save[] = {"offline", "save", "demo", "10"};
    char *stop[] = {"offline", "stop"};
    script("return 1");
    assert(cmd_skill_version(3, (char *[]){"skill_version","save","demo"}) == 0);
    io_fail = true;
    assert(offline_cmd(4, save) == 1 && !stored && state == IDLE);
    io_fail = false;
    assert(offline_cmd(4, save) == 0 && stored && state == ACTIVE);
    free(pending); /* reboot */
    state = IDLE;
    enabled = false;
    restore_job();
    assert(state == IDLE && stored);
    enabled = true;
    script("return 2");
    restore_job();
    assert(state == IDLE && stored);
    assert(offline_cmd(4, start) == 1);
    /* Rollback itself never runs code. Restoring the pinned bytes makes
     * the existing approval valid again on the next simulated boot. */
    assert(cmd_skill_version(3, (char *[]){"skill_version","restore","demo"}) == 0);
    assert(state == IDLE && stored);
    restore_job();
    assert(state == ACTIVE && ((job_t *)pending)->restoring);
    io_fail = true;
    assert(offline_cmd(2, stop) == 1 && stored);
    worker(pending);
    assert(state == IDLE && !completed);
    io_fail = false;
    delays = 0;
    restore_job();
    assert(state == ACTIVE);
    worker(pending);
    assert(completed == 1 && delays == 11 && !stored && state == IDLE);
    restore_job();
    assert(state == IDLE);
    stored = 1;
    restore_job();
    assert(state == IDLE && offline_cmd(2, stop) == 0 && !stored);
    puts("Offline scheduling, pinned restart and Lua sandbox: PASS");
}
