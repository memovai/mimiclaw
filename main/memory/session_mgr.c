#include "session_mgr.h"
#include "mimi_config.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <dirent.h>
#include <time.h>
#include "esp_log.h"
#include "cJSON.h"

static const char *TAG = "session";

static void session_path(const char *chat_id, char *buf, size_t size)
{
    snprintf(buf, size, "%s/tg_%s.jsonl", MIMI_SPIFFS_SESSION_DIR, chat_id);
}

esp_err_t session_mgr_init(void)
{
    ESP_LOGI(TAG, "Session manager initialized at %s", MIMI_SPIFFS_SESSION_DIR);
    return ESP_OK;
}

esp_err_t session_append(const char *chat_id, const char *role, const char *content)
{
    char path[64];
    session_path(chat_id, path, sizeof(path));

    if (!role || !content || strlen(content) > MIMI_SESSION_RECORD_LIMIT ||
        strlen(role) > MIMI_SESSION_RECORD_LIMIT) {
        return ESP_ERR_INVALID_ARG;
    }
    cJSON *obj = cJSON_CreateObject();
    if (!obj || !cJSON_AddStringToObject(obj, "role", role) ||
        !cJSON_AddStringToObject(obj, "content", content) ||
        !cJSON_AddNumberToObject(obj, "ts", (double)time(NULL))) {
        cJSON_Delete(obj);
        return ESP_ERR_NO_MEM;
    }
    char *line = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!line) return ESP_ERR_NO_MEM;
    size_t len = strlen(line);
    if (len > MIMI_SESSION_RECORD_LIMIT) {
        cJSON_free(line);
        return ESP_ERR_INVALID_ARG;
    }

    /* Separate the next record from a partial write left by a power loss. */
    FILE *f = fopen(path, "a+");
    esp_err_t result = ESP_FAIL;
    if (f && fseek(f, 0, SEEK_END) == 0) {
        long end = ftell(f);
        int last = '\n';
        if (end > 0) {
            last = fseek(f, end - 1, SEEK_SET) == 0 ? fgetc(f) : EOF;
        }
        if (end >= 0 && last != EOF && fseek(f, 0, SEEK_END) == 0 &&
            (last == '\n' || fputc('\n', f) != EOF) &&
            fwrite(line, 1, len, f) == len && fputc('\n', f) != EOF && !ferror(f)) {
            result = ESP_OK;
        }
    }
    cJSON_free(line);
    if (f && fclose(f) != 0) result = ESP_FAIL;
    if (result != ESP_OK) ESP_LOGE(TAG, "Cannot append to %s", path);
    return result;
}

/* Read backwards so a long-running session only parses its newest records.
 * Consume an oversized record all the way to its delimiter before resuming. */
static cJSON *read_tail(FILE *f, int remaining)
{
    if (fseek(f, 0, SEEK_END) != 0) return cJSON_CreateArray();
    long pos = ftell(f);
    if (pos <= 0) return cJSON_CreateArray();

    size_t cap = (size_t)pos < MIMI_SESSION_RECORD_LIMIT ? (size_t)pos : MIMI_SESSION_RECORD_LIMIT;
    char *line = malloc(cap + 1);
    if (!line) return NULL;
    line[cap] = '\0';
    size_t len = 0;
    char block[1024];
    cJSON *arr = cJSON_CreateArray();
    while (arr && remaining && pos > 0) {
        size_t n = (size_t)pos < sizeof(block) ? (size_t)pos : sizeof(block);
        pos -= (long)n;
        if (fseek(f, pos, SEEK_SET) != 0 || fread(block, 1, n, f) != n) {
            cJSON_Delete(arr);
            arr = cJSON_CreateArray();
            break;
        }
        while (n && remaining) {
            char ch = block[--n];
            if (ch != '\n') {
                if (len < cap) line[cap - len - 1] = ch;
                len++;
                if (pos || n) continue;
            }
            size_t bytes = len;
            len = 0;
            if (!bytes || bytes > cap) continue;
            const char *start = line + cap - bytes;
            if (memchr(start, 0, bytes)) continue;
            cJSON *obj = cJSON_ParseWithOpts(start, NULL, 1);
            cJSON *role = cJSON_GetObjectItemCaseSensitive(obj, "role");
            cJSON *content = cJSON_GetObjectItemCaseSensitive(obj, "content");
            if (!cJSON_IsObject(obj) || !cJSON_IsString(role) || !cJSON_IsString(content)) {
                cJSON_Delete(obj);
                continue;
            }
            /* Keep only the two message fields, without copying long strings. */
            cJSON *item = obj->child;
            while (item) {
                cJSON *next = item->next;
                if (item != role && item != content) {
                    cJSON_Delete(cJSON_DetachItemViaPointer(obj, item));
                }
                item = next;
            }
            cJSON_InsertItemInArray(arr, 0, obj);
            remaining--;
        }
    }
    free(line);
    return arr;
}

cJSON *session_get_history(const char *chat_id, int max_msgs)
{
    if (max_msgs <= 0 || max_msgs > MIMI_SESSION_MAX_MSGS) {
        max_msgs = MIMI_SESSION_MAX_MSGS;
    }

    char path[64];
    session_path(chat_id, path, sizeof(path));

    FILE *f = fopen(path, "r");
    if (!f) {
        /* No history yet */
        return cJSON_CreateArray();
    }

    cJSON *arr = read_tail(f, max_msgs);
    fclose(f);
    return arr;
}

esp_err_t session_get_history_json(const char *chat_id, char *buf, size_t size, int max_msgs)
{
    if (!buf || size < 3) return ESP_ERR_INVALID_ARG;
    cJSON *arr = session_get_history(chat_id, max_msgs);
    if (!arr) {
        snprintf(buf, size, "[]");
        return ESP_ERR_NO_MEM;
    }

    char *json_str = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);

    if (!json_str || strlen(json_str) >= size) {
        cJSON_free(json_str);
        memcpy(buf, "[]", 3);
        return ESP_ERR_NO_MEM;
    }
    strcpy(buf, json_str);
    cJSON_free(json_str);
    return ESP_OK;
}

esp_err_t session_clear(const char *chat_id)
{
    char path[64];
    session_path(chat_id, path, sizeof(path));

    if (remove(path) == 0) {
        ESP_LOGI(TAG, "Session %s cleared", chat_id);
        return ESP_OK;
    }
    return ESP_ERR_NOT_FOUND;
}

void session_list(void)
{
    DIR *dir = opendir(MIMI_SPIFFS_SESSION_DIR);
    if (!dir) {
        /* SPIFFS is flat, so list all files matching pattern */
        dir = opendir(MIMI_SPIFFS_BASE);
        if (!dir) {
            ESP_LOGW(TAG, "Cannot open SPIFFS directory");
            return;
        }
    }

    struct dirent *entry;
    int count = 0;
    while ((entry = readdir(dir)) != NULL) {
        if (strstr(entry->d_name, "tg_") && strstr(entry->d_name, ".jsonl")) {
            ESP_LOGI(TAG, "  Session: %s", entry->d_name);
            count++;
        }
    }
    closedir(dir);

    if (count == 0) {
        ESP_LOGI(TAG, "  No sessions found");
    }
}
