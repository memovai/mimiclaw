#include "ws_server.h"
#include "activity.h"
#include "onboard/device_pair.h"
#include "esp_random.h"
#include <stdio.h>
#include "mimi_config.h"
#include "bus/message_bus.h"

#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdatomic.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "cJSON.h"

static const char *TAG = "ws";

static httpd_handle_t s_server = NULL;

/* Simple client tracking */
typedef struct {
    int fd;
    char chat_id[32];
    bool active;
} ws_client_t;

static ws_client_t s_clients[MIMI_WS_MAX_CLIENTS];

static ws_client_t *find_client_by_chat_id(const char *chat_id)
{
    for (int i = 0; i < MIMI_WS_MAX_CLIENTS; i++) {
        if (s_clients[i].active && strcmp(s_clients[i].chat_id, chat_id) == 0) {
            return &s_clients[i];
        }
    }
    return NULL;
}

static ws_client_t *add_client(int fd)
{
    for (int i = 0; i < MIMI_WS_MAX_CLIENTS; i++) {
        if (!s_clients[i].active) {
            s_clients[i].fd = fd;
            uint32_t id[3];
            esp_fill_random(id, sizeof(id));
            snprintf(s_clients[i].chat_id, sizeof(s_clients[i].chat_id),
                     "ws_%08x%08x%08x", (unsigned)id[0], (unsigned)id[1], (unsigned)id[2]);
            s_clients[i].active = true;
            ESP_LOGI(TAG, "Client connected: %s (fd=%d)", s_clients[i].chat_id, fd);
            return &s_clients[i];
        }
    }
    ESP_LOGW(TAG, "Max clients reached, rejecting fd=%d", fd);
    return NULL;
}

/* ── tau-bench episode bridge ─────────────────────────────────────
 * The laptop holds the tau-bench env; the device is the policy. On
 * episode_start the device uses the supplied wiki as its system prompt and its
 * own registered tools; each tool call is emitted as an action over WS and the
 * device blocks for the matching observation instead of executing locally. */
typedef struct { char *content; bool done; } ws_obs_t;
static QueueHandle_t s_obs_q = NULL;
static char *s_episode_wiki = NULL;
static char *s_episode_tools = NULL;   /* tool schemas for this episode (registry-format array) */
static char  s_episode_chat[32] = {0};
static atomic_bool s_episode_active;
static atomic_bool s_episode_aborted;
static int s_episode_fd = -1;

/* forward: raw JSON send to a client by chat_id */
static esp_err_t ws_send_raw(const char *chat_id, char *json_str /* freed here */);

bool ws_episode_active(void) { return s_episode_active && !s_episode_aborted; }
const char *ws_episode_wiki(void) { return s_episode_wiki; }
const char *ws_episode_tools(void) { return s_episode_tools; }
const char *ws_episode_chat_id(void) { return s_episode_chat; }

esp_err_t ws_episode_send_action(const char *name, const char *args_json)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "type", "action");
    cJSON *a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "name", name);
    cJSON *args = cJSON_Parse(args_json ? args_json : "{}");
    cJSON_AddItemToObject(a, "arguments", args ? args : cJSON_CreateObject());
    cJSON_AddItemToObject(o, "action", a);
    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return ws_send_raw(s_episode_chat, s);
}

esp_err_t ws_episode_send_done(void)
{
    char chat[sizeof(s_episode_chat)];
    memcpy(chat, s_episode_chat, sizeof(chat));
    s_episode_active = false;
    char *s = strdup("{\"type\":\"episode_done\"}");
    return ws_send_raw(chat, s);
}

/* Block up to timeout_ms for the next observation. On success returns a
 * heap-allocated content string (caller frees) and the done flag. */
bool ws_episode_wait_obs(char **content, bool *done, int timeout_ms)
{
    ws_obs_t obs = {0};
    if (s_obs_q && xQueueReceive(s_obs_q, &obs, pdMS_TO_TICKS(timeout_ms)) == pdTRUE) {
        *content = obs.content;
        *done = obs.done;
        return true;
    }
    return false;
}

/* httpd owns the connection context and runs this even on abrupt disconnect.
 * Only the HTTP task ever touches the client table. */
static void release_client(void *ctx)
{
    ws_client_t *client = ctx;
    if (s_episode_active && s_episode_fd == client->fd) {
        s_episode_fd = -1;
        s_episode_aborted = true;
        ws_obs_t end = {.done = true};
        if (s_obs_q) xQueueSend(s_obs_q, &end, 0);
    }
    memset(client, 0, sizeof(*client));
}

static esp_err_t ws_handler(httpd_req_t *req)
{
    int fd = httpd_req_to_sockfd(req);
    if (req->method == HTTP_GET) {
        /* Plain HTTP GET also matches this URI but has not passed the WS hook. */
        if (httpd_ws_get_fd_info(req->handle, fd) != HTTPD_WS_CLIENT_WEBSOCKET)
            return ESP_FAIL;
        req->sess_ctx = add_client(fd);
        if (!req->sess_ctx) return ESP_FAIL;
        req->free_ctx = release_client;
        return ESP_OK;
    }

    ws_client_t *client = req->sess_ctx;
    if (!client || !client->active || client->fd != fd) return ESP_FAIL;

    /* Receive WebSocket frame */
    httpd_ws_frame_t ws_pkt = {0};
    ws_pkt.type = HTTPD_WS_TYPE_TEXT;

    /* Get frame length */
    esp_err_t ret = httpd_ws_recv_frame(req, &ws_pkt, 0);
    if (ret != ESP_OK) return ret;

    if (ws_pkt.len == 0) return ESP_OK;

    ws_pkt.payload = calloc(1, ws_pkt.len + 1);
    if (!ws_pkt.payload) return ESP_ERR_NO_MEM;

    ret = httpd_ws_recv_frame(req, &ws_pkt, ws_pkt.len);
    if (ret != ESP_OK) {
        free(ws_pkt.payload);
        return ret;
    }

    /* Parse JSON message */
    cJSON *root = cJSON_Parse((char *)ws_pkt.payload);
    free(ws_pkt.payload);

    if (!root) {
        ESP_LOGW(TAG, "Invalid JSON from fd=%d", fd);
        return ESP_OK;
    }

    cJSON *type = cJSON_GetObjectItem(root, "type");
    cJSON *content = cJSON_GetObjectItem(root, "content");
    const char *tstr = (type && cJSON_IsString(type)) ? type->valuestring : "";

    /* tau-bench: episode_start — arm episode mode and inject the first user turn */
    if (MIMI_BENCHMARK_ENABLED && strcmp(tstr, "episode_start") == 0) {
        if (s_episode_active) {
            cJSON_Delete(root);
            return ESP_ERR_INVALID_STATE;
        }
        cJSON *wiki = cJSON_GetObjectItem(root, "system");
        cJSON *user = cJSON_GetObjectItem(root, "user");
        const char *cid = client->chat_id;
        free(s_episode_wiki);
        s_episode_wiki = (wiki && cJSON_IsString(wiki)) ? strdup(wiki->valuestring) : strdup("");
        free(s_episode_tools);
        s_episode_tools = NULL;
        cJSON *jtools = cJSON_GetObjectItem(root, "tools");
        if (jtools && cJSON_IsArray(jtools)) s_episode_tools = cJSON_PrintUnformatted(jtools);
        if (!s_episode_wiki || (cJSON_IsArray(jtools) && !s_episode_tools)) {
            cJSON_Delete(root);
            return ESP_ERR_NO_MEM;
        }
        strncpy(s_episode_chat, cid, sizeof(s_episode_chat) - 1);
        s_episode_fd = fd;
        s_episode_aborted = false;
        s_episode_active = true;
        /* drain any stale observations */
        if (s_obs_q) { ws_obs_t o; while (xQueueReceive(s_obs_q, &o, 0) == pdTRUE) free(o.content); }
        mimi_msg_t msg = {0};
        strncpy(msg.channel, MIMI_CHAN_EPISODE, sizeof(msg.channel) - 1);
        strncpy(msg.chat_id, cid, sizeof(msg.chat_id) - 1);
        msg.content = strdup((user && cJSON_IsString(user)) ? user->valuestring : "");
        if (!msg.content || message_bus_push_inbound(&msg) != ESP_OK) {
            free(msg.content);
            s_episode_active = false;
            cJSON_Delete(root);
            return ESP_FAIL;
        }
        ESP_LOGI(TAG, "episode_start (chat=%s, wiki %d B)", cid, (int)strlen(s_episode_wiki));
        cJSON_Delete(root);
        return ESP_OK;
    }

    /* tau-full: episode_abort — the host gave up on this episode (transport
       error or step budget); release a loop blocked on an observation. */
    if (MIMI_BENCHMARK_ENABLED && strcmp(tstr, "episode_abort") == 0) {
        if (!s_episode_active || fd != s_episode_fd) {
            cJSON_Delete(root);
            return ESP_ERR_INVALID_STATE;
        }
        s_episode_aborted = true;
        ws_obs_t obs = { .content = strdup(""), .done = true };
        if (s_obs_q && obs.content) {
            if (xQueueSend(s_obs_q, &obs, pdMS_TO_TICKS(1000)) != pdTRUE) free(obs.content);
        } else {
            free(obs.content);
        }
        ESP_LOGW(TAG, "episode_abort received");
        cJSON_Delete(root);
        return ESP_OK;
    }

    /* tau-bench: observation — hand the env's reply to the waiting episode loop */
    if (MIMI_BENCHMARK_ENABLED && strcmp(tstr, "observation") == 0) {
        if (!ws_episode_active() || fd != s_episode_fd) {
            cJSON_Delete(root);
            return ESP_ERR_INVALID_STATE;
        }
        ws_obs_t obs = {0};
        obs.content = strdup((content && cJSON_IsString(content)) ? content->valuestring : "");
        cJSON *jdone = cJSON_GetObjectItem(root, "done");
        obs.done = jdone && cJSON_IsTrue(jdone);
        if (s_obs_q && obs.content) {
            if (xQueueSend(s_obs_q, &obs, pdMS_TO_TICKS(1000)) != pdTRUE) free(obs.content);
        } else {
            free(obs.content);
        }
        cJSON_Delete(root);
        return ESP_OK;
    }

    if (type && cJSON_IsString(type) && strcmp(type->valuestring, "message") == 0
        && content && cJSON_IsString(content)) {

        /* Inbound chat_id is never a routing credential. */
        const char *chat_id = client->chat_id;

        /* Push to inbound bus */
        mimi_msg_t msg = {0};
        strncpy(msg.channel, MIMI_CHAN_WEBSOCKET, sizeof(msg.channel) - 1);
        strncpy(msg.chat_id, chat_id, sizeof(msg.chat_id) - 1);
        msg.content = strdup(content->valuestring);
        if (!msg.content || message_bus_push_inbound(&msg) != ESP_OK) {
            free(msg.content);
            cJSON_Delete(root);
            static const char busy[] = "{\"type\":\"error\",\"code\":\"busy\",\"retryable\":true}";
            httpd_ws_frame_t reply = {
                .type = HTTPD_WS_TYPE_TEXT,
                .payload = (uint8_t *)busy,
                .len = sizeof(busy) - 1,
            };
            return httpd_ws_send_frame(req, &reply);
        }
    }

    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t ws_server_start(void)
{
    memset(s_clients, 0, sizeof(s_clients));

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = MIMI_WS_PORT;
    config.ctrl_port = MIMI_WS_PORT + 1;
    config.max_open_sockets = MIMI_WS_MAX_CLIENTS;

    esp_err_t ret = httpd_start(&s_server, &config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start WebSocket server: %s", esp_err_to_name(ret));
        return ret;
    }

    if (MIMI_BENCHMARK_ENABLED && !s_obs_q) {
        s_obs_q = xQueueCreate(4, sizeof(ws_obs_t));
        if (!s_obs_q) return ESP_ERR_NO_MEM;
    }

    /* Register WebSocket URI */
    httpd_uri_t ws_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = ws_handler,
        .is_websocket = true,
#ifdef CONFIG_HTTPD_WS_PRE_HANDSHAKE_CB_SUPPORT
        .ws_pre_handshake_cb = device_pair_authorize,
#endif
    };
#ifdef CONFIG_HTTPD_WS_PRE_HANDSHAKE_CB_SUPPORT
    ret = httpd_register_uri_handler(s_server, &ws_uri);
    if (ret != ESP_OK) return ret;
    ESP_LOGI(TAG, "WebSocket server started on port %d", MIMI_WS_PORT);
#else
    (void)ws_uri;
    ESP_LOGE(TAG, "WebSocket disabled: enable CONFIG_HTTPD_WS_PRE_HANDSHAKE_CB_SUPPORT");
#endif

#if !MIMI_BENCHMARK_ENABLED
    if (activity_register(s_server) != ESP_OK) {
        ESP_LOGW(TAG, "Live activity unavailable");
    }
#endif
    return ESP_OK;
}

esp_err_t ws_server_send(const char *chat_id, const char *text)
{
    if (!s_server) return ESP_ERR_INVALID_STATE;

    /* Build response JSON */
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddStringToObject(resp, "type", "response");
    cJSON_AddStringToObject(resp, "content", text);
    cJSON_AddStringToObject(resp, "chat_id", chat_id);

    char *json_str = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);

    return ws_send_raw(chat_id, json_str);
}

typedef struct {
    char chat_id[sizeof(s_clients[0].chat_id)];
    char *json;
} ws_reply_t;

/* Resolve the connection on the HTTP task, immediately before sending.
 * A newly connected client can reuse a socket descriptor but not its ID. */
static void send_reply(void *arg)
{
    ws_reply_t *reply = arg;
    ws_client_t *client = find_client_by_chat_id(reply->chat_id);
    if (client && httpd_ws_get_fd_info(s_server, client->fd) == HTTPD_WS_CLIENT_WEBSOCKET) {
        httpd_ws_frame_t frame = {
            .type = HTTPD_WS_TYPE_TEXT,
            .payload = (uint8_t *)reply->json,
            .len = strlen(reply->json),
        };
        if (httpd_ws_send_frame_async(s_server, client->fd, &frame) != ESP_OK) {
            ESP_LOGW(TAG, "WebSocket send failed");
        }
    }
    free(reply->json);
    free(reply);
}

/* Transfer the payload to the HTTP task only if queueing succeeds. */
static esp_err_t ws_send_raw(const char *chat_id, char *json_str)
{
    if (!json_str) return ESP_ERR_NO_MEM;
    if (!s_server) { free(json_str); return ESP_ERR_INVALID_STATE; }
    if (!chat_id || strlen(chat_id) >= sizeof(s_clients[0].chat_id)) {
        free(json_str);
        return ESP_ERR_INVALID_ARG;
    }
    ws_reply_t *reply = malloc(sizeof(*reply));
    if (!reply) { free(json_str); return ESP_ERR_NO_MEM; }
    strcpy(reply->chat_id, chat_id);
    reply->json = json_str;
    esp_err_t err = httpd_queue_work(s_server, send_reply, reply);
    if (err != ESP_OK) {
        free(json_str);
        free(reply);
    }
    return err;
}

esp_err_t ws_server_stop(void)
{
    if (s_server) {
        httpd_stop(s_server);
        s_server = NULL;
        ESP_LOGI(TAG, "WebSocket server stopped");
    }
    return ESP_OK;
}
