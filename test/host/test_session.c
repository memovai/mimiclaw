#include "session_mgr.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static const char *message(cJSON *arr, int index)
{
    cJSON *item = cJSON_GetArrayItem(arr, index);
    assert(cJSON_IsObject(item));
    assert(cJSON_GetArraySize(item) == 2);
    return cJSON_GetStringValue(cJSON_GetObjectItem(item, "content"));
}

int main(void)
{
    char text[30001] = {0};
    for (int i = 0; i < 1000; i++) strcat(text, "你好\n\"🦞");
    assert(session_append("demo", "user", "short") == ESP_OK);
    assert(session_append("demo", "assistant", text) == ESP_OK);
    cJSON *arr = session_get_history("demo", 20);
    assert(cJSON_GetArraySize(arr) == 2);
    assert(!strcmp(message(arr, 0), "short"));
    assert(!strcmp(message(arr, 1), text));
    cJSON_Delete(arr);

    FILE *f = fopen("tg_demo.jsonl", "a");
    assert(f);
    for (size_t i = 0; i < MIMI_SESSION_RECORD_LIMIT + 1; ++i) fputc(' ', f);
    fputs("{\"role\":\"user\",\"content\":\"suffix\"}\n"
          "{\"role\":\"user\",\"content\":3}\n"
          "{\"role\":\"user\",\"content\":\"junk\"}garbage\n"
          "{\"role\":\"user\",\"content\":\"partial", f);
    assert(!fclose(f));
    assert(session_append("demo", "user", "last") == ESP_OK);
    arr = session_get_history("demo", 2);
    assert(cJSON_GetArraySize(arr) == 2);
    assert(!strcmp(message(arr, 0), text));
    assert(!strcmp(message(arr, 1), "last"));
    cJSON_Delete(arr);

    char buf[3];
    assert(session_get_history_json("demo", buf, sizeof(buf), 1) != ESP_OK);
    assert(!strcmp(buf, "[]"));
    memset(text, 1, sizeof(text) - 1); /* Escaping exceeds the on-disk limit. */
    assert(session_append("demo", "user", text) == ESP_ERR_INVALID_ARG);
    assert(session_append("missing/dir", "user", "test") == ESP_FAIL);
    for (int i = 0; i < 25; ++i) {
        snprintf(text, sizeof(text), "%d", i);
        assert(session_append("demo", "user", text) == ESP_OK);
    }
    arr = session_get_history("demo", 0);
    assert(cJSON_GetArraySize(arr) == 20);
    assert(!strcmp(message(arr, 0), "5"));
    assert(!strcmp(message(arr, 19), "24"));
    cJSON_Delete(arr);
    assert(session_clear("demo") == ESP_OK);
    assert(session_clear("demo") == ESP_ERR_NOT_FOUND);
    /* Five 28 KiB rows fit in two generations but exceed one. */
    memset(text, 'z', 28000);
    text[28000] = 0;
    for (int i = 0; i < 9; ++i) {
        text[0] = '0' + i;
        assert(session_append("rotate", "user", text) == ESP_OK);
    }
    arr = session_get_history("rotate", 20);
#if CONFIG_MIMI_SESSION_ROTATE_KIB
    assert(cJSON_GetArraySize(arr) == 5);
    assert(message(arr, 0)[0] == '4');
    assert(message(arr, 4)[0] == '8');
    cJSON_Delete(arr);
    arr = session_get_history("rotate", 2);
    assert(cJSON_GetArraySize(arr) == 2 && message(arr, 0)[0] == '7');
    cJSON_Delete(arr);
    /* Simulate an interruption after rename but before active file creation. */
    assert(remove("tg_rotate.jsonl") == 0);
    arr = session_get_history("rotate", 1);
    assert(cJSON_GetArraySize(arr) == 1 && message(arr, 0)[0] == '7');
#else
    assert(cJSON_GetArraySize(arr) == 9);
#endif
    cJSON_Delete(arr);
    assert(session_clear("rotate") == ESP_OK);
    arr = session_get_history("rotate", 20);
    assert(cJSON_GetArraySize(arr) == 0);
    cJSON_Delete(arr);
    printf("session history (rotation %d KiB): PASS\n", CONFIG_MIMI_SESSION_ROTATE_KIB);
}
