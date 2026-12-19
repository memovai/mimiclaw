#include "activity.h"
#include "cli/offline_skill.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdatomic.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"

/* One writer (agent loop), one reader (HTTP task). Counters are independent
 * snapshots. No history, identifiers or payloads are retained. */
static atomic_uint current, turns, calls, tools;

void activity_mark(activity_stage_t stage)
{
    if (stage == ACTIVITY_CONTEXT) turns++;
    if (stage == ACTIVITY_MODEL) calls++;
    if (stage == ACTIVITY_TOOL) tools++;
    current = stage;
}

static esp_err_t page(httpd_req_t *req)
{
    extern const char html[] asm("_binary_activity_html_start");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, html);
}

static esp_err_t snapshot(httpd_req_t *req)
{
    static const char *const states[] = {
        [ACTIVITY_IDLE] = "Idle", [ACTIVITY_CONTEXT] = "Preparing context",
        [ACTIVITY_MODEL] = "Calling model", [ACTIVITY_TOOL] = "Running tool",
        [ACTIVITY_REPLY] = "Preparing reply"
    };
    unsigned runs;
    const char *local = offline_skill_status(&runs);
    char buf[256];
    int n = snprintf(buf, sizeof(buf),
        "{\"local\":\"%s\",\"runs\":%u,"
        "\"stage\":\"%s\",\"turns\":%u,\"calls\":%u,\"tools\":%u,"
        "\"uptime\":%" PRId64 ",\"internal\":%zu,\"psram\":%zu}",
        local, runs, states[atomic_load(&current)], atomic_load(&turns), atomic_load(&calls),
        atomic_load(&tools), (int64_t)(esp_timer_get_time() / 1000000),
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
        heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    if (n < 0 || (size_t)n >= sizeof(buf)) return httpd_resp_send_500(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, buf, n);
}

esp_err_t activity_register(httpd_handle_t server)
{
    const httpd_uri_t live = {.uri = "/live", .method = HTTP_GET, .handler = page};
    const httpd_uri_t metrics = {.uri = "/live.json", .method = HTTP_GET, .handler = snapshot};
    esp_err_t ret = httpd_register_uri_handler(server, &metrics);
    if (ret == ESP_OK) ret = httpd_register_uri_handler(server, &live);
    return ret;
}
