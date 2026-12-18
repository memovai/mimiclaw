#include "skills/skill_loader.h"
#include "tools/tool_registry.h"
#include "mimi_config.h"

#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include "esp_log.h"

static const char *TAG = "skills";

/*
 * Skills are stored as markdown files in spiffs_data/skills/
 * and flashed into the SPIFFS partition at build time.
 */

esp_err_t skill_loader_init(void)
{
    ESP_LOGI(TAG, "Initializing skills system");

    DIR *dir = opendir(MIMI_SPIFFS_BASE);
    if (!dir) {
        ESP_LOGW(TAG, "Cannot open SPIFFS — skills may not be available");
        return ESP_OK;
    }

    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        const char *name = ent->d_name;
        size_t len = strlen(name);
        if (strncmp(name, "skills/", 7) == 0 && len > 10 &&
            strcmp(name + len - 3, ".md") == 0) {
            count++;
        }
    }
    closedir(dir);

    ESP_LOGI(TAG, "Skills system ready (%d skills on SPIFFS)", count);
    return ESP_OK;
}

/* ── Build skills summary for system prompt ──────────────────── */

/* Leave room for every bundled entry in the 4 KiB summary. */
#define SKILL_TITLE_SIZE 64
#define SKILL_DESC_SIZE 105

static char *trim(char *line)
{
    line += strspn(line, " \t");
    size_t n = strlen(line);
    while (n && strchr(" \t\r\n", line[n - 1])) line[--n] = '\0';
    return line;
}

/* Preserve valid UTF-8 when the prompt budget cuts through a codepoint. */
static void copy_prefix(char *out, size_t size, const char *text)
{
    size_t n = strlen(text);
    if (n >= size) {
        n = size - 1;
        while (n && ((unsigned char)text[n] & 0xc0) == 0x80) n--;
    }
    memcpy(out, text, n);
    out[n] = '\0';
}

/* Accept a Markdown heading + first paragraph, or the simple single-line
   name/description front matter used by the bundled scripted skills. */
static bool read_summary(FILE *f, char *title, char *desc)
{
    char line[256];
    if (!fgets(line, sizeof(line), f)) return false;
    char *header = trim(line);
    title[0] = desc[0] = '\0';
    if (strcmp(header, "---") == 0) {
        while (fgets(line, sizeof(line), f)) {
            char *field = trim(line);
            if (strcmp(field, "---") == 0) break;
            if (strncmp(field, "name:", 5) == 0)
                copy_prefix(title, SKILL_TITLE_SIZE, trim(field + 5));
            if (strncmp(field, "description:", 12) == 0)
                copy_prefix(desc, SKILL_DESC_SIZE, trim(field + 12));
            if (title[0] && desc[0]) break;
        }
        return title[0] != '\0';
    }

    copy_prefix(title, SKILL_TITLE_SIZE, strncmp(header, "# ", 2) == 0 ? header + 2 : header);
    while (fgets(line, sizeof(line), f)) {
        char *text = trim(line);
        if (!*text && !desc[0]) continue;
        if (!*text || strncmp(text, "##", 2) == 0) break;

        size_t off = strlen(desc);
        if (off) desc[off++] = ' ';
        size_t room = SKILL_DESC_SIZE - off;
        copy_prefix(desc + off, room, text);
        if (strlen(text) >= room - 1) break;
    }
    return title[0] != '\0';
}

size_t skill_loader_build_summary(char *buf, size_t size)
{
    if (!buf || !size) return 0;
    DIR *dir = opendir(MIMI_SPIFFS_BASE);
    if (!dir) {
        ESP_LOGW(TAG, "Cannot open SPIFFS for skill enumeration");
        buf[0] = '\0';
        return 0;
    }

    size_t off = 0;
    struct dirent *ent;
    /* SPIFFS readdir returns path-like names relative to the mount point.
       Two skill layouts are recognized:
         L0 prompt-only:  skills/<name>.md
         L2 scripted:     skills/<name>/SKILL.md
       Anything deeper (script files, reference docs, assets) is part of a
       skill, not a skill itself, and must not be listed. */
    const char *skills_subdir = "skills/";
    const size_t subdir_len = strlen(skills_subdir);

    while ((ent = readdir(dir)) != NULL && off < size - 1) {
        const char *name = ent->d_name;

        if (strncmp(name, skills_subdir, subdir_len) != 0) continue;

        size_t name_len = strlen(name);
        if (name_len < subdir_len + 4) continue;
        if (strcmp(name + name_len - 3, ".md") != 0) continue;

        const char *rel = name + subdir_len;              /* after "skills/" */
        const char *slash = strchr(rel, '/');
        if (slash == NULL) {
            /* L0: exactly skills/<name>.md, no further slashes — accept. */
        } else {
            /* L2: must be skills/<name>/SKILL.md, exactly one slash. */
            if (strchr(slash + 1, '/') != NULL) continue;  /* deeper nesting */
            if (strcmp(slash + 1, "SKILL.md") != 0) continue;
            if (!tool_registry_lua_enabled()) continue;    /* tier switched off */
        }

        /* Build full path */
        char full_path[296];
        snprintf(full_path, sizeof(full_path), "%s/%s", MIMI_SPIFFS_BASE, name);

        FILE *f = fopen(full_path, "r");
        if (!f) continue;

        char title[SKILL_TITLE_SIZE], desc[SKILL_DESC_SIZE];
        bool valid = read_summary(f, title, desc);
        fclose(f);
        if (!valid) continue;

        /* Append to summary */
        int written = snprintf(buf + off, size - off,
            "- %s: %s (%s)\n",
            title, desc, full_path);
        if (written < 0 || (size_t)written >= size - off) break;
        off += (size_t)written;
    }

    closedir(dir);

    buf[off] = '\0';
    ESP_LOGI(TAG, "Skills summary: %d bytes", (int)off);
    return off;
}
