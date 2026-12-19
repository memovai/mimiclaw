#include "memory_store.h"
#include "utf8_boundary.h"
#include "mimi_config.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include "esp_log.h"

static const char *TAG = "memory";

static void get_date_str(char *buf, size_t size, int days_ago)
{
    time_t now;
    time(&now);
    now -= days_ago * 86400;
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(buf, size, "%Y-%m-%d", &tm);
}

esp_err_t memory_store_init(void)
{
    /* SPIFFS is flat — no real directory creation needed.
       Just verify we can open the base path. */
    ESP_LOGI(TAG, "Memory store initialized at %s", MIMI_SPIFFS_BASE);
    return ESP_OK;
}

esp_err_t memory_read_long_term(char *buf, size_t size)
{
    FILE *f = fopen(MIMI_MEMORY_FILE, "r");
    if (!f) {
        buf[0] = '\0';
        return ESP_ERR_NOT_FOUND;
    }

    size_t n = fread(buf, 1, size - 1, f);
    buf[n] = '\0';
    fclose(f);
    return ESP_OK;
}

esp_err_t memory_read_long_term_tail(char *buf, size_t size)
{
    if (!buf || size == 0) return ESP_ERR_INVALID_ARG;
    buf[0] = '\0';

    FILE *f = fopen(MIMI_MEMORY_FILE, "r");
    if (!f) return ESP_ERR_NOT_FOUND;

    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return ESP_FAIL; }
    long total = ftell(f);
    if (total < 0) { fclose(f); return ESP_FAIL; }

    const char *elided = "[earlier memory elided]\n";
    size_t note_len = strlen(elided);
    size_t room = size - 1;
    size_t off = 0;

    if ((size_t)total > room) {
        /* Keep the newest bytes and say so, instead of silently dropping. */
        if (room > note_len) {
            memcpy(buf, elided, note_len);
            off = note_len;
            room -= note_len;
        }
        if (fseek(f, total - (long)room, SEEK_SET) != 0) { fclose(f); return ESP_FAIL; }
    } else {
        rewind(f);
    }

    size_t n = fread(buf + off, 1, room, f);
    /* The tail window may start in the middle of a UTF-8 code point. */
    size_t skip = 0;
    while (skip < n && ((unsigned char)buf[off + skip] & 0xc0) == 0x80) skip++;
    if (skip) memmove(buf + off, buf + off + skip, n - skip);
    buf[off + utf8_complete_prefix(buf + off, n - skip)] = '\0';
    fclose(f);
    return ESP_OK;
}

esp_err_t memory_write_long_term(const char *content)
{
    FILE *f = fopen(MIMI_MEMORY_FILE, "w");
    if (!f) {
        ESP_LOGE(TAG, "Cannot write %s", MIMI_MEMORY_FILE);
        return ESP_FAIL;
    }
    fputs(content, f);
    fclose(f);
    ESP_LOGI(TAG, "Long-term memory updated (%d bytes)", (int)strlen(content));
    return ESP_OK;
}

esp_err_t memory_append_today(const char *note)
{
    char date_str[16];
    get_date_str(date_str, sizeof(date_str), 0);

    char path[64];
    snprintf(path, sizeof(path), "%s/%s.md", MIMI_SPIFFS_MEMORY_DIR, date_str);

    FILE *f = fopen(path, "a");
    if (!f) {
        /* Try creating — if file doesn't exist yet, write header */
        f = fopen(path, "w");
        if (!f) {
            ESP_LOGE(TAG, "Cannot open %s", path);
            return ESP_FAIL;
        }
        fprintf(f, "# %s\n\n", date_str);
    }

    fprintf(f, "%s\n", note);
    fclose(f);
    return ESP_OK;
}

esp_err_t memory_read_recent(char *buf, size_t size, int days)
{
    if (!buf || !size) return ESP_ERR_INVALID_ARG;
    static const char separator[] = "\n---\n";
    size_t offset = 0;
    buf[0] = '\0';

    for (int i = 0; i < days && offset < size - 1; i++) {
        char date_str[16];
        get_date_str(date_str, sizeof(date_str), i);

        char path[64];
        snprintf(path, sizeof(path), "%s/%s.md", MIMI_SPIFFS_MEMORY_DIR, date_str);

        FILE *f = fopen(path, "r");
        if (!f) continue;

        size_t gap = offset ? sizeof(separator) - 1 : 0;
        size_t left = size - 1 - offset;
        if (left <= gap) {
            fclose(f);
            break;
        }
        char *start = buf + offset + gap;
        size_t n = fread(start, 1, left - gap, f);
        fclose(f);
        size_t whole = utf8_complete_prefix(start, n);
        if (whole) {
            if (gap) memcpy(buf + offset, separator, gap);
            offset += gap + whole;
        }
        buf[offset] = '\0';
        if (whole != n) break;
    }

    return ESP_OK;
}
