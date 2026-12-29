#include <assert.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#include "bus/message_bus.h"

/* The HTTP task is manually stepped so a pending send can cross a disconnect. */
#define MIMI_WS_MAX_CLIENTS 4
#define MIMI_WS_PORT 18789
typedef void *QueueHandle_t;
#define pdTRUE 1
#define pdMS_TO_TICKS(ms) (ms)
#define xQueueCreate(...) ((void *)1)
#define xQueueSend(...) 0
#define xQueueReceive(...) 0
typedef void *httpd_handle_t;
typedef struct {
    httpd_handle_t handle;
    int method;
    void *sess_ctx;
    void (*free_ctx)(void *);
} httpd_req_t;
typedef struct {
    const char *uri;
    int method;
    esp_err_t (*handler)(httpd_req_t *);
    bool is_websocket;
    esp_err_t (*ws_pre_handshake_cb)(httpd_req_t *);
} httpd_uri_t;
typedef struct { int server_port, ctrl_port, max_open_sockets; } httpd_config_t;
typedef struct { int type; uint8_t *payload; size_t len; } httpd_ws_frame_t;
#define HTTPD_DEFAULT_CONFIG() ((httpd_config_t){0})
enum { HTTP_GET = 1, HTTPD_WS_CLIENT_WEBSOCKET = 2, HTTPD_WS_TYPE_TEXT = 3 };
#define httpd_start(server, config) (*(server)=(void *)1, ESP_OK)
#define httpd_stop(server) ((void)0)
#define httpd_req_to_sockfd(req) 12
#define httpd_ws_get_fd_info(server, fd) socket_type
#define httpd_ws_send_frame(req, pkt) ESP_OK
#define httpd_register_uri_handler(server, uri) (route=*(uri), ESP_OK)
static int socket_type;
static httpd_uri_t route;
static void (*work)(void *);
static void *work_arg;
static int sends;
static const char *in;
static char received[96];

static esp_err_t device_pair_authorize(httpd_req_t *req) { return ESP_FAIL; }
esp_err_t activity_register(httpd_handle_t server) { return ESP_OK; }
static void esp_fill_random(void *p, size_t len)
{
    static int next;
    memset(p, ++next, len);
}
static esp_err_t httpd_ws_recv_frame(httpd_req_t *r, httpd_ws_frame_t *pkt, size_t size)
{
    pkt->len = strlen(in);
    if (size) memcpy(pkt->payload, in, size);
    return ESP_OK;
}
static esp_err_t httpd_queue_work(httpd_handle_t h, void (*fn)(void *), void *arg)
{
    work = fn;
    work_arg = arg;
    return ESP_OK;
}
static esp_err_t httpd_ws_send_frame_async(httpd_handle_t h, int fd, httpd_ws_frame_t *frame)
{
    assert(fd == 12 && frame->len);
    ++sends;
    return ESP_OK;
}
esp_err_t message_bus_push_inbound(const mimi_msg_t *msg)
{
    strcpy(received, msg->chat_id);
    free(msg->content);
    return ESP_OK;
}
#include "gateway/ws_server.c"

int main(void)
{
    assert(ws_server_start() == ESP_OK);
#ifndef CONFIG_HTTPD_WS_PRE_HANDSHAKE_CB_SUPPORT
    assert(!route.handler);
    puts("WS disabled without pre-handshake support: PASS");
#else
    assert(route.is_websocket && route.ws_pre_handshake_cb == device_pair_authorize);
    httpd_req_t req = {.method = HTTP_GET};
    assert(route.handler(&req) != ESP_OK && !req.sess_ctx);
    socket_type = HTTPD_WS_CLIENT_WEBSOCKET;
    assert(route.handler(&req) == ESP_OK);
    req.method = 0;
    in = "{\"type\":\"message\",\"chat_id\":\"chosen\",\"content\":\"test\"}";
    assert(route.handler(&req) == ESP_OK && !strncmp(received, "ws_", 3));
    char old[96];
    strcpy(old, received);
    assert(ws_server_send(old, "delayed") == ESP_OK);
    req.free_ctx(req.sess_ctx);
    req = (httpd_req_t){.method = HTTP_GET};
    assert(route.handler(&req) == ESP_OK);
    req.method = 0;
    assert(route.handler(&req) == ESP_OK && strcmp(old, received));
    work(work_arg);
    assert(!sends);
    assert(ws_server_send(received, "ok") == ESP_OK);
    work(work_arg);
    assert(sends == 1);
#if MIMI_BENCHMARK_ENABLED
    in = "{\"type\":\"episode_start\",\"chat_id\":\"chosen\"}";
    assert(route.handler(&req) == ESP_OK && ws_episode_active());
    assert(!strcmp(received, ws_episode_chat_id()) && !strncmp(received, "ws_", 3));
#endif
    req.free_ctx(req.sess_ctx);
    assert(!ws_episode_active());
    puts("WS callback, connection identity and delayed replies: PASS");
#endif
}
