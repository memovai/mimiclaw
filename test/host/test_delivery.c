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
#define ESP_ERR_NVS_NOT_FOUND 0x1102
static esp_err_t open_err, read_err, commit_err;
static int64_t owner_disk;
#define nvs_open(...) open_err
#define nvs_close(...) ((void)0)
#define nvs_set_str(...) ESP_OK
#define nvs_get_str(...) ESP_FAIL
#define nvs_get_i64(handle,key,out) (read_err ? read_err : owner_disk ? (*(out) = owner_disk, ESP_OK) : ESP_ERR_NVS_NOT_FOUND)
#define nvs_erase_key(handle,key) (owner_disk = 0, ESP_OK)
#define nvs_commit(...) commit_err
static int64_t persisted, mock_time;
#define nvs_set_i64(handle, key, value) (*(!strcmp(key, "owner_id") ? &owner_disk : &persisted) = (value), ESP_OK)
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
/* Telegram advances time on each call. Cron polls here occur at one instant. */
#undef esp_timer_get_time
#define esp_timer_get_time() mock_time
#define TAG cron_tag
#include "cron/cron_service.c"
#undef TAG

int main(void)
{
    char desc[8];
    assert(!tg_response_is_ok("{\"ok\":false,\"description\":\"bad markup\"}", desc, sizeof(desc)));
    assert(!strcmp(desc, "bad mar"));  /* valid beyond parsed response lifetime */
    assert(tg_response_is_ok("{\"ok\":true}", desc, sizeof(desc)) && !desc[0]);

    owner_load();
    assert(telegram_owner_get() == 0);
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

    time_t synced = 1800000000;
    cron_job_t once = {.kind=CRON_KIND_AT, .next_run=100};
    assert(!job_due(&once, 500, 123));
    assert(job_due(&once, synced, 124));
    cron_job_t interval = {.kind=CRON_KIND_EVERY, .interval_s=60};
    assert(!job_due(&interval, 0, 1000) && !interval.next_run);
    assert(!job_due(&interval, synced, 1001000) && interval.next_run == synced + 59);
    assert(!job_due(&interval, synced + 99999, 2001000));
    assert(job_due(&interval, synced - 100, 60001000));
    cron_job_t restored = {.kind=CRON_KIND_EVERY, .interval_s=600, .next_run=synced+30};
    assert(!job_due(&restored, 1, 1000) && restored.next_run == synced+30);
    assert(!job_due(&restored, synced, 2000) && restored.deadline_us == 30002000);
    assert(job_due(&restored, synced, 30002000));
    restored = (cron_job_t){.kind=CRON_KIND_EVERY, .interval_s=30, .next_run=synced+10};
    assert(!job_due(&restored, 1, 1000));
    assert(job_due(&restored, 31, 30001000));
    puts("Clock gating, interval continuity and restart reconciliation: PASS");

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
    assert(telegram_owner_set("5000000000") == ESP_OK);
    owner_id = -1;
    owner_load();
    assert(telegram_owner_get() == 5000000000LL);
    const char *invalid[] = {"", "-1", "+1", " 1", "0", "5.0", "123x",
                             "9007199254740992", "9999999999999999999999"};
    for (size_t i = 0; i < sizeof(invalid)/sizeof(*invalid); ++i)
        assert(telegram_owner_set(invalid[i]) == ESP_ERR_INVALID_ARG);
    assert(telegram_owner_get() == 5000000000LL);
    const char *restricted = "{\"ok\":true,\"result\":["
        "{\"update_id\":15,\"message\":{\"chat\":{\"type\":\"group\",\"id\":5000000000},\"from\":{\"id\":5000000000},\"text\":\"g\"}},"
        "{\"update_id\":16,\"message\":{\"chat\":{\"type\":\"private\",\"id\":5000000000},\"from\":{\"id\":123},\"text\":\"x\"}},"
        "{\"update_id\":17,\"message\":{\"chat\":{\"type\":\"private\",\"id\":123},\"from\":{\"id\":5000000000},\"text\":\"x\"}},"
        "{\"update_id\":18,\"message\":{\"chat\":{\"type\":\"private\",\"id\":5000000000},\"text\":\"x\"}},"
        "{\"update_id\":19,\"message\":{\"chat\":{\"type\":\"private\",\"id\":5000000000},\"from\":{\"id\":5000000000},\"message_id\":77,\"text\":\"o\"}}]}";
    capacity = 0;
    process_updates(restricted);
    assert(persisted == 19 && s_update_offset == 19 && accepted == 6);
    capacity = 4;
    open_err = ESP_FAIL;
    owner_load();
    assert(telegram_owner_get() == -1);
    open_err = ESP_OK;
    read_err = ESP_FAIL;
    owner_load();
    assert(telegram_owner_get() == -1);
    read_err = ESP_OK;
    commit_err = ESP_FAIL;
    assert(telegram_owner_set(NULL) == ESP_FAIL);
    process_updates(restricted);
    assert(telegram_owner_get() == -1 && s_update_offset == 19 && accepted == 6);
    commit_err = ESP_OK;
    assert(telegram_owner_set("5000000000") == ESP_OK);
    process_updates(restricted);
    assert(persisted == 20 && !strcmp(delivered, "abcdefo"));
    assert(telegram_owner_set(NULL) == ESP_OK);
    owner_load();
    assert(telegram_owner_get() == 0);
    puts("Telegram owner policy, offset/dedup retry and cron queue recovery: PASS");
}
