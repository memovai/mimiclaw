#include "telegram_bot.h"
#include "mimi_config.h"
#include "bus/message_bus.h"
#include "proxy/http_proxy.h"

#include <string.h>
#include <pthread.h>
#include <inttypes.h>
#include <strings.h>
#include <stdlib.h>
#include <stdbool.h>
#include <ctype.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "nvs.h"
#include "cJSON.h"

static const char *TAG = "telegram";

static char s_bot_token[128] = MIMI_SECRET_TG_TOKEN;
static char s_bot_mention[64] = {0};   /* "@username" from getMe */
static int64_t s_bot_id = 0;
static int64_t s_update_offset = 0;
static int64_t s_last_saved_offset = -1;
static int64_t s_last_offset_save_us = 0;

#define TG_OFFSET_NVS_KEY            "update_offset"
#define TG_DEDUP_CACHE_SIZE          64
#define TG_OFFSET_SAVE_INTERVAL_US   (5LL * 1000 * 1000)
#define TG_OFFSET_SAVE_STEP          10

static uint64_t s_seen_msg_keys[TG_DEDUP_CACHE_SIZE] = {0};
static size_t s_seen_msg_idx = 0;

/* Hold the policy stable through queue handoff. A serial reconfiguration
 * waits for any in-flight enqueue, but never for the long poll itself. */
/* Keep access policy independent of config_reset and token rotation. */
#define TG_OWNER_NS "mimi_tg_owner"
#define TG_OWNER_KEY "owner_id"
#define TG_MAX_EXACT_ID INT64_C(9007199254740991) /* cJSON stores numbers as double */
static pthread_mutex_t owner_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t owner_id = -1;

static void owner_load(void)
{
    nvs_handle_t nvs;
    int64_t id = -1;
    esp_err_t err = nvs_open(TG_OWNER_NS, NVS_READONLY, &nvs);
    if (err == ESP_OK) {
        err = nvs_get_i64(nvs, TG_OWNER_KEY, &id);
        nvs_close(nvs);
    }
    if (err == ESP_ERR_NVS_NOT_FOUND) owner_id = 0;
    else if (err == ESP_OK && id > 0 && id <= TG_MAX_EXACT_ID) owner_id = id;
    else {
        owner_id = -1;
        ESP_LOGE(TAG, "Telegram inbound blocked. Check storage and use tg_owner set.");
    }
}

int64_t telegram_owner_get(void)
{
    if (pthread_mutex_lock(&owner_lock)) return -1;
    int64_t id = owner_id;
    pthread_mutex_unlock(&owner_lock);
    return id;
}

esp_err_t telegram_owner_set(const char *user_id)
{
    int64_t id = 0;
    if (user_id) {
        if (!*user_id || strspn(user_id, "0123456789") != strlen(user_id))
            return ESP_ERR_INVALID_ARG;
        id = strtoll(user_id, NULL, 10);
        if (id <= 0 || id > TG_MAX_EXACT_ID) return ESP_ERR_INVALID_ARG;
    }
    if (pthread_mutex_lock(&owner_lock)) return ESP_FAIL;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(TG_OWNER_NS, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        if (id) err = nvs_set_i64(nvs, TG_OWNER_KEY, id);
        else {
            err = nvs_erase_key(nvs, TG_OWNER_KEY);
            if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
        }
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    owner_id = err == ESP_OK ? id : -1;
    pthread_mutex_unlock(&owner_lock);
    return err;
}

static bool owner_matches(const cJSON *message, const cJSON *chat)
{
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(chat, "type");
    const cJSON *cid = cJSON_GetObjectItemCaseSensitive(chat, "id");
    const cJSON *from = cJSON_GetObjectItemCaseSensitive(message, "from");
    const cJSON *uid = cJSON_GetObjectItemCaseSensitive(from, "id");
    return cJSON_IsString(type) && !strcmp(type->valuestring, "private") &&
           cJSON_IsNumber(cid) && cid->valuedouble == (double)owner_id &&
           cJSON_IsNumber(uid) && uid->valuedouble == (double)owner_id;
}

/* HTTP response accumulator */
typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} http_resp_t;

static uint64_t fnv1a64(const char *s)
{
    uint64_t h = 1469598103934665603ULL;
    if (!s) {
        return h;
    }
    while (*s) {
        h ^= (unsigned char)(*s++);
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t make_msg_key(const char *chat_id, int msg_id)
{
    uint64_t h = fnv1a64(chat_id);
    return (h << 16) ^ (uint64_t)(msg_id & 0xFFFF) ^ ((uint64_t)msg_id << 32);
}

static bool seen_msg_contains(uint64_t key)
{
    for (size_t i = 0; i < TG_DEDUP_CACHE_SIZE; i++) {
        if (s_seen_msg_keys[i] == key) {
            return true;
        }
    }
    return false;
}

static void seen_msg_insert(uint64_t key)
{
    s_seen_msg_keys[s_seen_msg_idx] = key;
    s_seen_msg_idx = (s_seen_msg_idx + 1) % TG_DEDUP_CACHE_SIZE;
}

static void save_update_offset_if_needed(bool force)
{
    if (s_update_offset <= 0) {
        return;
    }

    int64_t now = esp_timer_get_time();
    bool should_save = force;
    if (!should_save && s_last_saved_offset >= 0) {
        if ((s_update_offset - s_last_saved_offset) >= TG_OFFSET_SAVE_STEP) {
            should_save = true;
        } else if ((now - s_last_offset_save_us) >= TG_OFFSET_SAVE_INTERVAL_US) {
            should_save = true;
        }
    } else if (!should_save) {
        should_save = true;
    }

    if (!should_save) {
        return;
    }

    nvs_handle_t nvs;
    if (nvs_open(MIMI_NVS_TG, NVS_READWRITE, &nvs) != ESP_OK) {
        return;
    }

    if (nvs_set_i64(nvs, TG_OFFSET_NVS_KEY, s_update_offset) == ESP_OK) {
        if (nvs_commit(nvs) == ESP_OK) {
            s_last_saved_offset = s_update_offset;
            s_last_offset_save_us = now;
        }
    }
    nvs_close(nvs);
}

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    http_resp_t *resp = (http_resp_t *)evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA) {
        if (resp->len + evt->data_len >= resp->cap) {
            size_t new_cap = resp->cap * 2;
            if (new_cap < resp->len + evt->data_len + 1) {
                new_cap = resp->len + evt->data_len + 1;
            }
            char *tmp = realloc(resp->buf, new_cap);
            if (!tmp) return ESP_ERR_NO_MEM;
            resp->buf = tmp;
            resp->cap = new_cap;
        }
        memcpy(resp->buf + resp->len, evt->data, evt->data_len);
        resp->len += evt->data_len;
        resp->buf[resp->len] = '\0';
    }
    return ESP_OK;
}

/* ── Proxy path: manual HTTP over CONNECT tunnel ────────────── */

static char *tg_api_call_via_proxy(const char *path, const char *post_data)
{
    proxy_conn_t *conn = proxy_conn_open("api.telegram.org", 443,
                                          (MIMI_TG_POLL_TIMEOUT_S + 5) * 1000);
    if (!conn) return NULL;

    /* Build HTTP request */
    char header[512];
    int hlen;
    if (post_data) {
        hlen = snprintf(header, sizeof(header),
            "POST /bot%s/%s HTTP/1.1\r\n"
            "Host: api.telegram.org\r\n"
            "Content-Type: application/json\r\n"
            "Content-Length: %d\r\n"
            "Connection: close\r\n\r\n",
            s_bot_token, path, (int)strlen(post_data));
    } else {
        hlen = snprintf(header, sizeof(header),
            "GET /bot%s/%s HTTP/1.1\r\n"
            "Host: api.telegram.org\r\n"
            "Connection: close\r\n\r\n",
            s_bot_token, path);
    }

    if (proxy_conn_write(conn, header, hlen) < 0) {
        proxy_conn_close(conn);
        return NULL;
    }
    if (post_data && proxy_conn_write(conn, post_data, strlen(post_data)) < 0) {
        proxy_conn_close(conn);
        return NULL;
    }

    /* Read response — accumulate until connection close */
    size_t cap = 4096, len = 0;
    char *buf = calloc(1, cap);
    if (!buf) { proxy_conn_close(conn); return NULL; }

    int timeout = (MIMI_TG_POLL_TIMEOUT_S + 5) * 1000;
    while (1) {
        if (len + 1024 >= cap) {
            cap *= 2;
            char *tmp = realloc(buf, cap);
            if (!tmp) break;
            buf = tmp;
        }
        int n = proxy_conn_read(conn, buf + len, cap - len - 1, timeout);
        if (n <= 0) break;
        len += n;
    }
    buf[len] = '\0';
    proxy_conn_close(conn);

    /* Skip HTTP headers — find \r\n\r\n */
    char *body = strstr(buf, "\r\n\r\n");
    if (!body) { free(buf); return NULL; }
    body += 4;

    /* Return just the body */
    char *result = strdup(body);
    free(buf);
    return result;
}

/* ── Direct path: esp_http_client ───────────────────────────── */

static char *tg_api_call_direct(const char *method, const char *post_data)
{
    char url[256];
    snprintf(url, sizeof(url), "https://api.telegram.org/bot%s/%s", s_bot_token, method);

    http_resp_t resp = {
        .buf = calloc(1, 4096),
        .len = 0,
        .cap = 4096,
    };
    if (!resp.buf) return NULL;

    esp_http_client_config_t config = {
        .url = url,
        .event_handler = http_event_handler,
        .user_data = &resp,
        .timeout_ms = (MIMI_TG_POLL_TIMEOUT_S + 5) * 1000,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        free(resp.buf);
        return NULL;
    }

    if (post_data) {
        esp_http_client_set_method(client, HTTP_METHOD_POST);
        esp_http_client_set_header(client, "Content-Type", "application/json");
        esp_http_client_set_post_field(client, post_data, strlen(post_data));
    }

    esp_err_t err = esp_http_client_perform(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP request failed: %s", esp_err_to_name(err));
        free(resp.buf);
        return NULL;
    }

    return resp.buf;
}

static char *tg_api_call(const char *method, const char *post_data)
{
    if (http_proxy_is_enabled()) {
        return tg_api_call_via_proxy(method, post_data);
    }
    return tg_api_call_direct(method, post_data);
}

static bool tg_response_is_ok(const char *resp, char *description, size_t size)
{
    description[0] = '\0';
    if (!resp) {
        return false;
    }

    cJSON *root = cJSON_Parse(resp);
    if (root) {
        cJSON *ok_field = cJSON_GetObjectItem(root, "ok");
        bool ok = cJSON_IsTrue(ok_field);
        if (!ok) {
            cJSON *desc = cJSON_GetObjectItem(root, "description");
            if (desc && cJSON_IsString(desc)) {
                snprintf(description, size, "%s", desc->valuestring);
            }
        }
        cJSON_Delete(root);
        return ok;
    }

    /* Proxy or gateway can occasionally return non-standard payload framing. */
    if (strstr(resp, "\"ok\":true") != NULL) {
        return true;
    }

    return false;
}

/* Case-insensitive @mention check with word boundary */
static bool text_mentions_bot(const char *text)
{
    if (!s_bot_mention[0]) return false;
    size_t mlen = strlen(s_bot_mention);
    for (const char *p = text; *p; p++) {
        if (strncasecmp(p, s_bot_mention, mlen) == 0) {
            char prev = (p == text) ? ' ' : p[-1];
            char next = p[mlen];
            if (!isalnum((unsigned char)prev) && prev != '_' &&
                !isalnum((unsigned char)next) && next != '_') return true;
        }
    }
    return false;
}

static void fetch_bot_identity(void)
{
    char *resp = tg_api_call("getMe", NULL);
    if (!resp) return;

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (!root) return;

    cJSON *ok = cJSON_GetObjectItem(root, "ok");
    cJSON *result = cJSON_GetObjectItem(root, "result");
    if (cJSON_IsTrue(ok) && result) {
        cJSON *id = cJSON_GetObjectItem(result, "id");
        cJSON *username = cJSON_GetObjectItem(result, "username");
        if (cJSON_IsNumber(id)) {
            s_bot_id = (int64_t)id->valuedouble;
        }
        if (username && cJSON_IsString(username) && username->valuestring[0]) {
            snprintf(s_bot_mention, sizeof(s_bot_mention), "@%s", username->valuestring);
            ESP_LOGI(TAG, "Bot identity: %s (id %" PRId64 ")", s_bot_mention, s_bot_id);
        }
    }
    cJSON_Delete(root);
}

static void process_updates(const char *json_str)
{
    cJSON *root = cJSON_Parse(json_str);
    if (!root) return;

    cJSON *ok = cJSON_GetObjectItem(root, "ok");
    if (!cJSON_IsTrue(ok)) {
        cJSON_Delete(root);
        return;
    }

    cJSON *result = cJSON_GetObjectItem(root, "result");
    if (!cJSON_IsArray(result)) {
        cJSON_Delete(root);
        return;
    }

    cJSON *update;
    cJSON_ArrayForEach(update, result) {
        /* Track offset and skip stale/duplicate updates */
        cJSON *update_id = cJSON_GetObjectItem(update, "update_id");
        int64_t uid = -1;
        if (cJSON_IsNumber(update_id)) {
            uid = (int64_t)update_id->valuedouble;
        }
        if (uid < s_update_offset) continue;

        if (pthread_mutex_lock(&owner_lock)) break;
        if (owner_id < 0) {
            pthread_mutex_unlock(&owner_lock);
            break;  /* Storage error: leave pending updates unconfirmed. */
        }
        /* Extract message */
        cJSON *message = cJSON_GetObjectItem(update, "message");
        if (!message) goto acknowledge;

        cJSON *text = cJSON_GetObjectItem(message, "text");
        if (!text || !cJSON_IsString(text)) goto acknowledge;

        cJSON *chat = cJSON_GetObjectItem(message, "chat");
        if (!chat || (owner_id && !owner_matches(message, chat))) goto acknowledge;

        /* In groups, only react when @mentioned or replied to */
        cJSON *chat_type = cJSON_GetObjectItem(chat, "type");
        bool is_group = chat_type && cJSON_IsString(chat_type) &&
                        (strcmp(chat_type->valuestring, "group") == 0 ||
                         strcmp(chat_type->valuestring, "supergroup") == 0);
        if (is_group && s_bot_mention[0] == '\0') {
            static bool warned;
            if (!warned) {
                ESP_LOGW(TAG, "Bot identity unknown (getMe pending), group filtering inactive");
                warned = true;
            }
        }
        if (is_group && s_bot_mention[0]) {
            bool addressed = text_mentions_bot(text->valuestring);
            if (!addressed) {
                cJSON *reply = cJSON_GetObjectItem(message, "reply_to_message");
                cJSON *from = reply ? cJSON_GetObjectItem(reply, "from") : NULL;
                cJSON *from_id = from ? cJSON_GetObjectItem(from, "id") : NULL;
                addressed = from_id && cJSON_IsNumber(from_id) &&
                            (int64_t)from_id->valuedouble == s_bot_id;
            }
            if (!addressed) goto acknowledge;
        }

        cJSON *chat_id = cJSON_GetObjectItem(chat, "id");
        if (!chat_id) goto acknowledge;

        int msg_id_val = -1;
        cJSON *message_id = cJSON_GetObjectItem(message, "message_id");
        if (cJSON_IsNumber(message_id)) {
            msg_id_val = (int)message_id->valuedouble;
        }

        char chat_id_str[32];
        if (cJSON_IsString(chat_id) && chat_id->valuestring) {
            strncpy(chat_id_str, chat_id->valuestring, sizeof(chat_id_str) - 1);
            chat_id_str[sizeof(chat_id_str) - 1] = '\0';
        } else if (cJSON_IsNumber(chat_id)) {
            snprintf(chat_id_str, sizeof(chat_id_str), "%.0f", chat_id->valuedouble);
        } else {
            goto acknowledge;
        }

        uint64_t msg_key = 0;
        if (msg_id_val >= 0) {
            msg_key = make_msg_key(chat_id_str, msg_id_val);
            if (seen_msg_contains(msg_key)) {
                ESP_LOGW(TAG, "Drop duplicate message update_id=%" PRId64 " chat=%s message_id=%d",
                         uid, chat_id_str, msg_id_val);
                goto acknowledge;
            }
        }

        ESP_LOGI(TAG, "Message update_id=%" PRId64 " message_id=%d from chat %s: %.40s...",
                 uid, msg_id_val, chat_id_str, text->valuestring);

        /* Push to inbound bus */
        mimi_msg_t msg = {0};
        strncpy(msg.channel, MIMI_CHAN_TELEGRAM, sizeof(msg.channel) - 1);
        strncpy(msg.chat_id, chat_id_str, sizeof(msg.chat_id) - 1);
        msg.content = strdup(text->valuestring);
        if (!msg.content || message_bus_push_inbound(&msg) != ESP_OK) {
            free(msg.content);
            pthread_mutex_unlock(&owner_lock);
            /* A later offset would confirm this update too. Retry the entire
             * unprocessed suffix on the next poll, without marking it seen. */
            ESP_LOGW(TAG, "Cannot queue update %" PRId64 ", will retry", uid);
            break;
        }
        if (msg_id_val >= 0) seen_msg_insert(msg_key);

acknowledge:
        pthread_mutex_unlock(&owner_lock);
        /* Includes intentionally ignored updates, e.g. non-text messages. */
        s_update_offset = uid + 1;
        save_update_offset_if_needed(false);
    }

    cJSON_Delete(root);
}

static void telegram_poll_task(void *arg)
{
    ESP_LOGI(TAG, "Telegram polling task started");

    while (1) {
        if (telegram_owner_get() < 0) {
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        if (s_bot_token[0] == '\0') {
            ESP_LOGW(TAG, "No bot token configured, waiting...");
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }

        if (s_bot_mention[0] == '\0') {
            fetch_bot_identity();
        }

        char params[128];
        snprintf(params, sizeof(params),
                 "getUpdates?offset=%" PRId64 "&timeout=%d",
                 s_update_offset, MIMI_TG_POLL_TIMEOUT_S);

        char *resp = tg_api_call(params, NULL);
        if (resp) {
            process_updates(resp);
            free(resp);
        } else {
            /* Back off on error */
            vTaskDelay(pdMS_TO_TICKS(3000));
        }
    }
}

/* --- Public API --- */

esp_err_t telegram_bot_init(void)
{
    owner_load();
    /* NVS overrides take highest priority (set via CLI) */
    nvs_handle_t nvs;
    if (nvs_open(MIMI_NVS_TG, NVS_READONLY, &nvs) == ESP_OK) {
        char tmp[128] = {0};
        size_t len = sizeof(tmp);
        if (nvs_get_str(nvs, MIMI_NVS_KEY_TG_TOKEN, tmp, &len) == ESP_OK && tmp[0]) {
            strncpy(s_bot_token, tmp, sizeof(s_bot_token) - 1);
        }

        int64_t offset = 0;
        if (nvs_get_i64(nvs, TG_OFFSET_NVS_KEY, &offset) == ESP_OK && offset > 0) {
            s_update_offset = offset;
            s_last_saved_offset = offset;
            ESP_LOGI(TAG, "Loaded Telegram update offset: %" PRId64, s_update_offset);
        }
        nvs_close(nvs);
    }

    /* s_bot_token is already initialized from MIMI_SECRET_TG_TOKEN as fallback */

    if (s_bot_token[0]) {
        ESP_LOGI(TAG, "Telegram bot token loaded (len=%d)", (int)strlen(s_bot_token));
    } else {
        ESP_LOGW(TAG, "No Telegram bot token. Use CLI: set_tg_token <TOKEN>");
    }
    return ESP_OK;
}

esp_err_t telegram_bot_start(void)
{
    BaseType_t ret = xTaskCreatePinnedToCore(
        telegram_poll_task, "tg_poll",
        MIMI_TG_POLL_STACK, NULL,
        MIMI_TG_POLL_PRIO, NULL, MIMI_TG_POLL_CORE);

    return (ret == pdPASS) ? ESP_OK : ESP_FAIL;
}

esp_err_t telegram_send_message(const char *chat_id, const char *text)
{
    if (s_bot_token[0] == '\0') {
        ESP_LOGW(TAG, "Cannot send: no bot token");
        return ESP_ERR_INVALID_STATE;
    }

    /* Split long messages at 4096-char boundary */
    size_t text_len = strlen(text);
    size_t offset = 0;
    int all_ok = 1;

    while (offset < text_len) {
        size_t chunk = text_len - offset;
        if (chunk > MIMI_TG_MAX_MSG_LEN) {
            chunk = MIMI_TG_MAX_MSG_LEN;
        }

        /* Build JSON body */
        cJSON *body = cJSON_CreateObject();
        cJSON_AddStringToObject(body, "chat_id", chat_id);

        /* Create null-terminated chunk */
        char *segment = malloc(chunk + 1);
        if (!segment) {
            cJSON_Delete(body);
            return ESP_ERR_NO_MEM;
        }
        memcpy(segment, text + offset, chunk);
        segment[chunk] = '\0';

        cJSON_AddStringToObject(body, "text", segment);
        cJSON_AddStringToObject(body, "parse_mode", "Markdown");

        char *json_str = cJSON_PrintUnformatted(body);
        cJSON_Delete(body);
        free(segment);

        if (!json_str) {
            all_ok = 0;
            offset += chunk;
            continue;
        }

        ESP_LOGI(TAG, "Sending telegram chunk to %s (%d bytes)", chat_id, (int)chunk);
        char *resp = tg_api_call("sendMessage", json_str);
        free(json_str);

        int sent_ok = 0;
        bool markdown_failed = false;
        char desc[128];
        if (resp) {
            sent_ok = tg_response_is_ok(resp, desc, sizeof(desc));
            if (!sent_ok) {
                markdown_failed = true;
                ESP_LOGI(TAG, "Markdown rejected by Telegram for %s: %s",
                         chat_id, desc[0] ? desc : "unknown");
            }
        }

        if (!sent_ok) {
            /* Retry without parse_mode */
            cJSON *body2 = cJSON_CreateObject();
            cJSON_AddStringToObject(body2, "chat_id", chat_id);
            char *seg2 = malloc(chunk + 1);
            if (seg2) {
                memcpy(seg2, text + offset, chunk);
                seg2[chunk] = '\0';
                cJSON_AddStringToObject(body2, "text", seg2);
                free(seg2);
            }
            char *json2 = cJSON_PrintUnformatted(body2);
            cJSON_Delete(body2);
            if (json2) {
                char *resp2 = tg_api_call("sendMessage", json2);
                free(json2);
                if (resp2) {
                    sent_ok = tg_response_is_ok(resp2, desc, sizeof(desc));
                    if (!sent_ok) {
                        ESP_LOGE(TAG, "Plain send failed: %s", desc[0] ? desc : "unknown");
                        ESP_LOGE(TAG, "Telegram raw response: %.300s", resp2);
                    }
                    free(resp2);
                } else {
                    ESP_LOGE(TAG, "Plain send failed: no HTTP response");
                }
            } else {
                ESP_LOGE(TAG, "Plain send failed: no JSON body");
            }
        }

        if (!sent_ok) {
            all_ok = 0;
        } else {
            if (markdown_failed) {
                ESP_LOGI(TAG, "Plain-text fallback succeeded for %s", chat_id);
            }
            ESP_LOGI(TAG, "Telegram send success to %s (%d bytes)", chat_id, (int)chunk);
        }

        free(resp);
        offset += chunk;
    }

    return all_ok ? ESP_OK : ESP_FAIL;
}

esp_err_t telegram_set_token(const char *token)
{
    nvs_handle_t nvs;
    ESP_ERROR_CHECK(nvs_open(MIMI_NVS_TG, NVS_READWRITE, &nvs));
    ESP_ERROR_CHECK(nvs_set_str(nvs, MIMI_NVS_KEY_TG_TOKEN, token));
    ESP_ERROR_CHECK(nvs_commit(nvs));
    nvs_close(nvs);

    strncpy(s_bot_token, token, sizeof(s_bot_token) - 1);
    ESP_LOGI(TAG, "Telegram bot token saved");
    return ESP_OK;
}
