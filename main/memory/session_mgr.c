#include "session_mgr.h"
#include "mimi_config.h"

#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#include <dirent.h>
#include <time.h>
#include <errno.h>
#include <pthread.h>
#include "esp_log.h"
#include "cJSON.h"

#ifndef CONFIG_MIMI_SESSION_ROTATE_KIB
#define CONFIG_MIMI_SESSION_ROTATE_KIB 0
#endif

static const char *TAG = "session";

/* Serialize rotation with console clears and history reads. */
static pthread_mutex_t session_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    char active[72];
    char previous[72];
} session_files_t;

static bool session_files(const char *id, session_files_t *files)
{
    if (!id || !*id) return false;
    int n = snprintf(files->active, sizeof(files->active), "%s/tg_%s.jsonl",
                     MIMI_SPIFFS_SESSION_DIR, id);
    if (n < 0 || (size_t)n >= sizeof(files->active)) return false;
    snprintf(files->previous, sizeof(files->previous), "%s/tg_%s.prev",
             MIMI_SPIFFS_SESSION_DIR, id);
    return true;
}

esp_err_t session_mgr_init(void)
{
    ESP_LOGI(TAG, "Session manager initialized at %s", MIMI_SPIFFS_SESSION_DIR);
    return ESP_OK;
}

esp_err_t session_append(const char *chat_id, const char *role, const char *content)
{
    session_files_t files;
    if (!session_files(chat_id, &files)) return ESP_ERR_INVALID_ARG;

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
    if (pthread_mutex_lock(&session_lock) != 0) {
        cJSON_free(line);
        return ESP_FAIL;
    }
    FILE *f = fopen(files.active, "a+");
    esp_err_t result = ESP_FAIL;
    if (f && fseek(f, 0, SEEK_END) == 0) {
        long end = ftell(f);
        /* SPIFFS rename requires a free destination. If interrupted between
         * rename and create, reads still find the previous generation. */
        const size_t limit = CONFIG_MIMI_SESSION_ROTATE_KIB * 1024U;
        if (limit && end > 0 && (size_t)end + len + 1 > limit) {
            int close_rc = fclose(f);
            f = NULL;
            if (close_rc || (remove(files.previous) != 0 && errno != ENOENT) ||
                rename(files.active, files.previous) != 0) goto done;
            f = fopen(files.active, "a+");
            if (!f) goto done;
            end = 0;
        }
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
done:
    cJSON_free(line);
    if (f && fclose(f) != 0) result = ESP_FAIL;
    pthread_mutex_unlock(&session_lock);
    if (result != ESP_OK) ESP_LOGE(TAG, "Cannot append to %s", files.active);
    return result;
}

/* Read backwards so a long-running session only parses its newest records.
 * Consume an oversized record all the way to its delimiter before resuming. */
static cJSON *read_tail(FILE *f, int remaining, cJSON *arr)
{
    if (fseek(f, 0, SEEK_END) != 0) return arr;
    long pos = ftell(f);
    if (pos <= 0) return arr;

    size_t cap = (size_t)pos < MIMI_SESSION_RECORD_LIMIT ? (size_t)pos : MIMI_SESSION_RECORD_LIMIT;
    char *line = malloc(cap + 1);
    if (!line) { cJSON_Delete(arr); return NULL; }
    line[cap] = '\0';
    size_t len = 0;
    char block[1024];
    while (arr && remaining && pos > 0) {
        size_t n = (size_t)pos < sizeof(block) ? (size_t)pos : sizeof(block);
        pos -= (long)n;
        if (fseek(f, pos, SEEK_SET) != 0 || fread(block, 1, n, f) != n) {
            /* Keep any newer records already recovered. */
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

    cJSON *arr = cJSON_CreateArray();
    session_files_t files;
    if (!arr || !session_files(chat_id, &files) || pthread_mutex_lock(&session_lock)) return arr;
    const char *paths[] = { files.active, files.previous };
    for (int i = 0; i < 2 && arr; ++i) {
        int remaining = max_msgs - cJSON_GetArraySize(arr);
        if (!remaining) break;
        FILE *f = fopen(paths[i], "r");
        if (!f) {
            if (errno == ENOENT) continue;
            break;
        }
        arr = read_tail(f, remaining, arr);
        fclose(f);
    }
    pthread_mutex_unlock(&session_lock);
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
    session_files_t files;
    if (!session_files(chat_id, &files)) return ESP_ERR_INVALID_ARG;
    if (pthread_mutex_lock(&session_lock)) return ESP_FAIL;
    esp_err_t result = ESP_ERR_NOT_FOUND;
    const char *paths[] = { files.previous, files.active };
    for (int i = 0; i < 2; ++i) {
        if (remove(paths[i]) == 0) result = ESP_OK;
        else if (errno != ENOENT) { result = ESP_FAIL; break; }
    }
    pthread_mutex_unlock(&session_lock);
    return result;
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
        if (strstr(entry->d_name, "tg_") && (strstr(entry->d_name, ".jsonl") || strstr(entry->d_name, ".prev"))) {
            ESP_LOGI(TAG, "  Session: %s", entry->d_name);
            count++;
        }
    }
    closedir(dir);

    if (count == 0) {
        ESP_LOGI(TAG, "  No sessions found");
    }
}
