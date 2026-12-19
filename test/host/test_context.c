#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "agent/context_builder.h"
#include "memory/memory_store.h"
#include "memory/profile_store.h"
#include "memory/event_log.h"
#include "mimi_config.h"

/* Use a single whole profile row and one skill to exercise tight budgets. */
bool mem_level_slots_enabled(void) { return true; }
bool mem_level_events_enabled(void) { return true; }
int mem_level_get(void) { return 3; }
bool tool_registry_lua_enabled(void) { return true; }
static bool rows;
static size_t row(char *buf, size_t size, const char *text)
{
    if (!rows || size <= strlen(text)) return 0;
    strcpy(buf, text);
    return strlen(text);
}
size_t profile_render_counted(char *buf, size_t size, size_t budget,
                              const char *q, size_t *shown, size_t *total)
{
    (void)q; (void)shown; (void)total;
    assert(size == budget + 1);
    return row(buf, size, "ALL_PROFILE");
}
size_t event_render(char *buf, size_t size, size_t budget)
{
    assert(size == budget + 1);
    return row(buf, size, "ALL_EVENT");
}
size_t skill_loader_build_summary(char *buf, size_t size)
{
    return row(buf, size, "ALL_SKILL");
}

static void write_note(int days, const char *text)
{
    time_t t = time(NULL) - days * 86400;
    char name[32];
    strftime(name, sizeof(name), "%Y-%m-%d.md", localtime(&t));
    FILE *f = fopen(name, "w");
    assert(f && fputs(text, f) >= 0 && !fclose(f));
}

int main(void)
{
    char buf[16384];
    assert(context_build_system_prompt(buf, sizeof(buf)) == ESP_OK);
    size_t base = strlen(buf);
    assert(base > 0 && base + 512 < sizeof(buf));
    rows = true;
    for (size_t extra = 1; extra <= 400; ++extra) {
        size_t cap = base + extra;
        buf[cap] = '!';
        assert(context_build_system_prompt(buf, cap) == ESP_OK);
        assert(strlen(buf) < cap && buf[cap] == '!');
        const char *suffix = buf + base;
        assert(!!strstr(suffix, "## What") == !!strstr(suffix, "ALL_PROFILE"));
        assert(!!strstr(suffix, "## Recent events") == !!strstr(suffix, "ALL_EVENT"));
        assert(!!strstr(suffix, "## Available Skills") == !!strstr(suffix, "ALL_SKILL"));
    }
    assert(strstr(buf, "ALL_SKILL"));
    size_t used = strlen(buf);
    char big[512];
    memset(big, 'x', sizeof(big));
    strcpy(big + 500, "NEWEST");
    assert(memory_write_long_term(big) == ESP_OK);
    assert(context_build_system_prompt(buf, used + 96) == ESP_OK);
    assert(strstr(buf, "NEWEST"));
    assert(memory_write_long_term("甲乙丙") == ESP_OK);
    assert(memory_read_long_term_tail(buf, 6) == ESP_OK && !strcmp(buf, "丙"));
    write_note(0, "X");
    write_note(1, "中文");
    for (size_t size = 1; size < 16; ++size) {
        buf[size] = '!';
        assert(memory_read_recent(buf, size, 2) == ESP_OK);
        assert(buf[size] == '!' && strlen(buf) < size);
        assert(!strcmp(buf, size == 1 ? "" : size < 10 ? "X" :
                            size < 13 ? "X\n---\n中" : "X\n---\n中文"));
    }
    context_set_recall_enabled(false);
    assert(context_build_system_prompt(buf, sizeof(buf)) == ESP_OK);
    assert(strstr(buf, "ALL_SKILL") && !strstr(buf, "ALL_EVENT") &&
           !strstr(buf, "ALL_PROFILE") && !strstr(buf, "甲乙丙") &&
           !strstr(buf, "中文"));
    puts("Context section budgets, recall toggle and UTF-8 windows: PASS");
}
