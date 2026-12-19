#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "mimi_config.h"
#undef MIMI_SPIFFS_BASE
#define MIMI_SPIFFS_BASE "."
#define MIMI_SKILLS_PREFIX "./skills/"

static int fail_write, fail_install;
static int test_rename(const char *from, const char *to)
{
    if (fail_install && strstr(from, ".tmp")) { errno = EIO; return -1; }
    return rename(from, to);
}
static size_t test_write(const void *ptr, size_t size, size_t count, FILE *f)
{
    return fwrite(ptr, size, fail_write ? count - 1 : count, f);
}
#define rename test_rename
#define fwrite test_write
#include "../../main/cli/skill_version.c"
#undef fwrite
#undef rename

#define LIVE "./skills/demo/scripts/main.lua"
#define BAK "./.sv-demo.bak"
#define RUN(op) cmd_skill_version(3, (char*[]){"skill_version", op, "demo"})
static void put(const char *text)
{
    FILE *f = fopen(LIVE, "wb");
    assert(f && fputs(text, f) >= 0 && !fclose(f));
}
static void check(const char *path, const char *text)
{
    char buf[64] = {0};
    FILE *f = fopen(path, "rb");
    assert(f && fread(buf, 1, sizeof(buf), f) == strlen(text));
    assert(!fclose(f) && !strcmp(buf, text));
}
int main(void)
{
    assert(cmd_skill_version(3, (char*[]){"skill_version","save","../demo"}));
    assert(cmd_skill_version(3, (char*[]){"skill_version","save",""}));
    put("v1");
    assert(RUN("restore"));
    check(LIVE, "v1");
    assert(!RUN("save") && !RUN("status"));
    put("v2");
    fail_write = 1;
    assert(RUN("restore") && RUN("save"));
    fail_write = 0;
    fail_install = 1;
    assert(RUN("restore") && RUN("save"));
    fail_install = 0;
    check(LIVE, "v2");
    check(BAK, "v1");
    assert(!RUN("save"));
    put("v3");
    assert(!RUN("restore"));
    check(LIVE, "v2");
    check(BAK, "v2");
    assert(!rename(LIVE, "./.sv-demo.lua-old"));
    assert(!RUN("save"));
    check(LIVE, "v2");
    assert(!remove(LIVE) && !RUN("restore"));
    check(LIVE, "v2");
    put("");
    assert(RUN("save"));
    FILE *f = fopen(LIVE, "wb");
    assert(f);
    for (unsigned i = 0; i <= MAX_SCRIPT; ++i) assert(fputc('a', f) != EOF);
    assert(!fclose(f) && RUN("save"));
    check(BAK, "v2");
    puts("Skill version save, restore and failure handling: PASS");
}
