#include "heuge.h"
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_timer.h"
#else
#include <time.h>
#endif

typedef struct {
    const char *name, *encoding, *output;
    unsigned version, bytes;
    const char *source;
} model_t;

static const model_t models[] = {
#include "heuge_models.inc"
};
#define COUNT (sizeof(models) / sizeof(models[0]))
#define HEAP_LIMIT (128 * 1024)

typedef struct {
    size_t live, peak;
    const model_t *model;
    const char *hex;
} context_t;

static void *allocate(void *ud, void *ptr, size_t old, size_t size)
{
    context_t *c = ud;
    size_t base = c->live - (ptr ? old : 0);
    if (!size) {
        free(ptr);
        c->live = base;
        return NULL;
    }
    if (size > HEAP_LIMIT - base) return NULL;
#ifdef ESP_PLATFORM
    void *next = heap_caps_realloc(ptr, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    void *next = realloc(ptr, size);
#endif
    if (next) {
        c->live = base + size;
        if (c->live > c->peak) c->peak = c->live;
    }
    return next;
}

static void limit(lua_State *L, lua_Debug *ar)
{
    (void)ar;
    luaL_error(L, "instruction limit");
}

// Initialization is also protected by pcall. This state never sees MimiClaw
// modules, files, GPIO or the parent Lua state.
static int evaluate(lua_State *L)
{
    context_t *c = lua_touserdata(L, 1);
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    lua_pop(L, 1);
    const char *deny[] = {"load", "loadfile", "dofile", "pcall", "xpcall", "print",
                          "warn", "collectgarbage", "setmetatable", "getmetatable"};
    for (size_t i = 0; i < sizeof(deny)/sizeof(deny[0]); i++) {
        lua_pushnil(L);
        lua_setglobal(L, deny[i]);
    }
    luaL_requiref(L, "math", luaopen_math, 1);
    lua_pushnil(L);
    lua_setfield(L, -2, "random");
    lua_pushnil(L);
    lua_setfield(L, -2, "randomseed");
    lua_pop(L, 1);
    luaL_requiref(L, "string", luaopen_string, 1);
    lua_pop(L, 1);
    lua_pushstring(L, c->hex);
    lua_setglobal(L, "input");
    if (luaL_loadbufferx(L, c->model->source, strlen(c->model->source),
                         c->model->name, "t") != LUA_OK) return lua_error(L);
    lua_sethook(L, limit, LUA_MASKCOUNT, 500000);
    lua_call(L, 0, 2);
    return 2;
}

static const model_t *lookup(const char *name)
{
    for (size_t i = 0; i < COUNT; i++)
        if (!strcmp(name, models[i].name)) return models+i;
    return NULL;
}

static const char *predict(context_t *c, double *value, double *margin)
{
    if (!c->model) return "unknown_model";
    size_t n = strlen(c->hex);
    if (n != 2*c->model->bytes || strspn(c->hex, "0123456789abcdefABCDEF") != n)
        return "invalid_input";
    lua_State *L = lua_newstate(allocate, c);
    if (!L) return "out_of_memory";
    lua_pushcfunction(L, evaluate);
    lua_pushlightuserdata(L, c);
    int status = lua_pcall(L, 1, 2, 0);
    const char *error = "model_error";
    if (status == LUA_OK && lua_type(L,-2) == LUA_TNUMBER && lua_type(L,-1) == LUA_TNUMBER) {
        *value = lua_tonumber(L,-2);
        *margin = lua_tonumber(L,-1);
        if (isfinite(*value) && isfinite(*margin) && *margin >= 0) error = NULL;
    }
    lua_close(L);
    return error;
}

int heuge_predict(const char *name, const char *hex, double *value, double *margin)
{
    context_t c = {.model = lookup(name), .hex = hex};
    return predict(&c, value, margin) ? 1 : 0;
}

static long long now_us(void)
{
#ifdef ESP_PLATFORM
    return esp_timer_get_time();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000 + ts.tv_nsec/1000;
#endif
}

int heuge_command(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "list")) {
        printf("HEUGE {\"models\":[");
        for (size_t i = 0; i < COUNT; i++) {
            const model_t *m = models+i;
            printf("%s{\"model\":\"%s\",\"version\":%u,\"input_bytes\":%u,"
                   "\"encoding\":\"%s\",\"output\":\"%s\",\"source_bytes\":%zu}",
                   i ? "," : "", m->name, m->version, m->bytes, m->encoding,
                   m->output, strlen(m->source));
        }
        puts("]}");
        return 0;
    }
    if (argc != 4 || strcmp(argv[1], "run")) {
        puts("HEUGE {\"error\":\"usage\"}");
        return 1;
    }
    context_t c = {.model = lookup(argv[2]), .hex = argv[3]};
    double value, margin;
    long long start = now_us();
    const char *error = predict(&c, &value, &margin);
    if (error) {
        printf("HEUGE {\"error\":\"%s\"}\n", error);
        return 1;
    }
    printf("HEUGE {\"model\":\"%s\",\"version\":%u,\"value\":%.17g,\"margin\":%.9g,"
           "\"elapsed_us\":%lld,\"peak_lua_bytes\":%zu}\n",
           c.model->name, c.model->version, value, margin, now_us()-start, c.peak);
    return 0;
}
