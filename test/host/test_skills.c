#include <assert.h>
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include "mimi_config.h"
#include "tools/tool_registry.h"

/* Emulate SPIFFS flat directory entries, but read the actual bundled files. */
#undef MIMI_SPIFFS_BASE
#define MIMI_SPIFFS_BASE "spiffs_data"
static char **files;
static bool lua = true;
bool tool_registry_lua_enabled(void) { return lua; }

static struct dirent *next_skill(DIR *dir)
{
    (void)dir;
    static struct dirent entry;
    if (!*files) return NULL;
    const char *name = *files++ + sizeof(MIMI_SPIFFS_BASE);
    assert(strlen(name) < sizeof(entry.d_name));
    strcpy(entry.d_name, name);
    return &entry;
}

#include "esp_log.h"
#undef ESP_LOGI
#define ESP_LOGI(tag, ...) do { (void)(tag); if (0) printf(__VA_ARGS__); } while (0)
#define readdir next_skill
#include "../../main/skills/skill_loader.c"

int main(int argc, char **argv)
{
    char buf[4097];
    assert(argc > 1);
    files = argv + 1;
    size_t n = skill_loader_build_summary(buf, sizeof(buf));
    assert(n && n == strlen(buf));
    for (int i = 1; i < argc; i++) assert(strstr(buf, argv[i]));
    assert(!strstr(buf, ":  ("));
    assert(!strstr(buf, "---"));
    assert(strstr(buf, "LED Blink: Blink an LED"));
    assert(strstr(buf, "bgp-policy: Detect BGP"));
    printf("Skills: %d entries in %zu bytes\n", argc - 1, n);

    files = argv + 1;
    assert(skill_loader_build_summary(buf, 8) == 0 && !buf[0]);
    files = argv + 1;
    lua = false;
    assert(skill_loader_build_summary(buf, sizeof(buf)) == 0);

    FILE *f = tmpfile();
    assert(f);
    fputs("# Title\r\n \t\r\n\r\nFirst\r\nsecond\n\nIgnored\n", f);
    rewind(f);
    char title[SKILL_TITLE_SIZE], desc[SKILL_DESC_SIZE];
    assert(read_summary(f, title, desc));
    assert(!strcmp(title, "Title") && !strcmp(desc, "First second"));
    fclose(f);
    copy_prefix(desc, 6, "中文");
    assert(!strcmp(desc, "中"));
    return 0;
}
