#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bus/message_bus.h"

/* Platform declarations for unused firmware paths stripped at link time. */
#define MIMI_CRON_FILE "cron.json"
#define MIMI_CRON_MAX_JOBS 16
#define MIMI_CRON_CHECK_INTERVAL_MS 60000
#define MIMI_SECRET_TG_TOKEN ""
#define MIMI_TG_POLL_TIMEOUT_S 10
#define MIMI_TG_MAX_MSG_LEN 4096
#define MIMI_NVS_TG "telegram"
#define MIMI_NVS_KEY_TG_TOKEN "token"
#define ESP_ERROR_CHECK(x) assert((x) == ESP_OK)
typedef void *TaskHandle_t;
typedef int BaseType_t;
#define pdPASS 1
#define vTaskDelay(...) ((void)0)
#define vTaskDelete(...) ((void)0)
#define xTaskCreate(...) pdPASS
#define xTaskCreatePinnedToCore(...) pdPASS
#define esp_random() 42
typedef struct { void *user_data, *data; int event_id, data_len; } esp_http_client_event_t;
typedef struct {
    const char *url;
    esp_err_t (*event_handler)(esp_http_client_event_t *);
    void *user_data, *crt_bundle_attach;
    int timeout_ms, buffer_size, buffer_size_tx;
} esp_http_client_config_t;
typedef void *esp_http_client_handle_t;
#define HTTP_EVENT_ON_DATA 1
#define esp_crt_bundle_attach NULL
#define esp_http_client_init(...) NULL
#define esp_http_client_set_method(...) ((void)0)
#define esp_http_client_set_header(...) ((void)0)
#define esp_http_client_set_post_field(...) ((void)0)
#define esp_http_client_perform(...) ESP_FAIL
#define esp_http_client_cleanup(...) ((void)0)

typedef int nvs_handle_t;
#define nvs_open(...) ESP_OK
#define nvs_close(...) ((void)0)
#define nvs_set_str(...) ESP_OK
#define nvs_get_str(...) ESP_FAIL
#define nvs_get_i64(...) ESP_FAIL
#define nvs_commit(...) ESP_OK
static int64_t persisted, mock_time;
#define nvs_set_i64(handle, key, value) (persisted = (value), ESP_OK)
#define esp_timer_get_time() (mock_time += 6000000)

static int capacity, accepted;
static char delivered[16];
esp_err_t message_bus_push_inbound(const mimi_msg_t *msg)
{
    if (!capacity) return ESP_ERR_NO_MEM;
    capacity--;
    delivered[accepted++] = msg->content[0];
    free(msg->content);
    return ESP_OK;
}

#include "channels/telegram/telegram_bot.c"
#define TAG cron_tag
#include "cron/cron_service.c"
#undef TAG

int main(void)
{
    char desc[8];
    assert(!tg_response_is_ok("{\"ok\":false,\"description\":\"bad markup\"}", desc, sizeof(desc)));
    assert(!strcmp(desc, "bad mar"));  /* valid beyond parsed response lifetime */
    assert(tg_response_is_ok("{\"ok\":true}", desc, sizeof(desc)) && !desc[0]);

    const char *batch = "{\"ok\":true,\"result\":["
        "{\"update_id\":10},"
        "{\"update_id\":11,\"message\":{\"chat\":{\"id\":7},\"message_id\":1,\"text\":\"a\"}},"
        "{\"update_id\":12,\"message\":{\"chat\":{\"id\":7},\"message_id\":2,\"text\":\"b\"}},"
        "{\"update_id\":13,\"message\":{\"chat\":{\"id\":7},\"message_id\":3,\"text\":\"c\"}},"
        "{\"update_id\":14,\"message\":{\"chat\":{\"id\":7},\"message_id\":2,\"text\":\"b\"}}]}";
    capacity = 1;
    process_updates(batch);
    assert(persisted == 12 && s_update_offset == 12 && !strcmp(delivered, "a"));
    capacity = 4;
    process_updates(batch);
    assert(persisted == 15 && s_update_offset == 15 && !strcmp(delivered, "abc"));

    s_job_count = 3;
    s_jobs[0] = (cron_job_t){.enabled=true, .kind=CRON_KIND_AT, .next_run=1,
                              .delete_after_run=true, .message="d"};
    s_jobs[1] = (cron_job_t){.enabled=true, .kind=CRON_KIND_AT, .next_run=1, .message="e"};
    s_jobs[2] = (cron_job_t){.enabled=true, .kind=CRON_KIND_EVERY, .next_run=1,
                              .interval_s=600, .message="f"};
    capacity = 0;
    cron_process_due_jobs();
    assert(s_job_count == 3);
    for (int i = 0; i < 3; i++) {
        assert(s_jobs[i].enabled && s_jobs[i].next_run == 1 && !s_jobs[i].last_run);
    }
    capacity = 4;
    cron_process_due_jobs();
    cron_process_due_jobs();
    assert(!strcmp(delivered, "abcdef"));
    assert(s_job_count == 2 && !s_jobs[0].enabled && s_jobs[1].enabled);
    assert(s_jobs[1].last_run > 0 && s_jobs[1].next_run == s_jobs[1].last_run + 600);
    puts("Telegram offset/dedup retry and cron queue recovery: PASS");
}
