#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_err.h"
#include "proxy/http_proxy.h"
#include "cJSON.h"

/* Only this translation unit sees the fake ESP transport, clock and NVS. */
#define ESP_ERR_NVS_NOT_FOUND ESP_ERR_NOT_FOUND
#define MIMI_SECRET_SEARCH_KEY ""
#define MIMI_SECRET_TAVILY_KEY ""
#define MIMI_NVS_SEARCH "search_config"
#define MIMI_NVS_KEY_API_KEY "api_key"
#define MIMI_NVS_KEY_TAVILY_KEY "tavily_key"
#define MIMI_NVS_KEY_CONTEXT_KEY "context_key"
#define ESP_ERROR_CHECK(x) assert((x) == ESP_OK)
#define ESP_ERR_HTTP_CONNECT ESP_FAIL
#define ESP_ERR_HTTP_WRITE_DATA ESP_FAIL
#define MALLOC_CAP_SPIRAM 1
#define heap_caps_calloc(n, size, caps) calloc(n, size)
#define NVS_READONLY 0
#define NVS_READWRITE 1
typedef int nvs_handle_t;
static char saved[128];
static bool fail_commit, remove_key;
static esp_err_t nvs_open(const char *ns, int mode, int *handle)
{
    assert(!strcmp(ns, "search_config"));
    *handle = mode;
    return ESP_OK;
}
static esp_err_t nvs_get_str(int h, const char *k, char *v, size_t *len)
{
    assert(!h);
    if (strcmp(k, "context_key") || !*saved) return ESP_ERR_NOT_FOUND;
    assert(*len > strlen(saved));
    strcpy(v, saved);
    return ESP_OK;
}
static esp_err_t nvs_set_str(int h, const char *k, const char *v)
{
    assert(h);
    if (!strcmp(k, "context_key") && !fail_commit) strcpy(saved, v);
    return ESP_OK;
}
static esp_err_t nvs_erase_key(int h, const char *k)
{
    assert(h && !strcmp(k, "context_key"));
    if (!*saved) return ESP_ERR_NVS_NOT_FOUND;
    *saved = 0;
    return ESP_OK;
}
static esp_err_t nvs_commit(int h) { assert(h); return fail_commit ? ESP_FAIL : ESP_OK; }
static void nvs_close(int h) { (void)h; }

static bool proxy;
bool http_proxy_is_enabled(void) { return proxy; }
#define proxy_conn_open(...) (abort(), (proxy_conn_t *)NULL)
#define proxy_conn_close(conn) ((void)(conn))
#define proxy_conn_write(conn, data, len) ((void)(len), -1)
#define proxy_conn_read(...) (-1)

enum { HTTP_EVENT_ON_DATA, HTTP_METHOD_POST };
typedef struct {
    void *user_data;
    int event_id, data_len;
    char *data;
} esp_http_client_event_t;
typedef struct {
    const char *url;
    int method, timeout_ms, buffer_size;
    bool disable_auto_redirect;
    void *user_data;
    int (*event_handler)(esp_http_client_event_t *);
    void *crt_bundle_attach;
} esp_http_client_config_t;
typedef esp_http_client_config_t *esp_http_client_handle_t;
static int bundle;
#define esp_crt_bundle_attach (&bundle)
static int64_t now, delay;
static int64_t esp_timer_get_time(void) { return now; }
static int calls, cleaned, status = 200, headers, pos, declared, writes;
static bool incomplete, short_write;
static const char *reply, *expected_key = "Bearer initial-fixture";
static const char *expected_host = "https://api.context.dev/v1/search";
static esp_http_client_handle_t esp_http_client_init(esp_http_client_config_t *c)
{
    assert(!strncmp(c->url, expected_host, strlen(expected_host)));
    if (strstr(c->url, "context.dev")) {
        assert(!strcmp(c->url, expected_host) && c->method == HTTP_METHOD_POST);
        assert(c->disable_auto_redirect && c->crt_bundle_attach == &bundle);
    }
    calls++;
    pos = headers = 0;
    return c;
}
static int esp_http_client_set_header(esp_http_client_handle_t c, const char *k, const char *v)
{
    if (!strstr(c->url, "context.dev")) return ESP_OK;
    if (!strcmp(k, "Authorization")) { assert(!strcmp(v, expected_key)); headers |= 1; }
    else if (!strcmp(k, "Content-Type")) { assert(!strcmp(v, "application/json")); headers |= 2; }
    else assert(!strcmp(k, "Accept"));
    return ESP_OK;
}
#define esp_http_client_set_method(c, method) ((void)0)
#define esp_http_client_set_post_field(c, p, n) ((void)0)
static int esp_http_client_get_status_code(esp_http_client_handle_t c) { assert(c); return status; }
#define esp_http_client_cleanup(c) ((void)++cleaned)
static int esp_http_client_perform(esp_http_client_handle_t c)
{
    char data[] = "{\"results\":[]}";
    esp_http_client_event_t event = {c->user_data, HTTP_EVENT_ON_DATA, sizeof(data)-1, data};
    return c->event_handler(&event);
}
static int esp_http_client_set_timeout_ms(esp_http_client_handle_t c, int ms)
{
    assert(c && ms > 0 && ms <= 15000);
    return ESP_OK;
}
static int esp_http_client_open(esp_http_client_handle_t c, int len)
{
    assert(c && headers == 3 && len > 0);
    return ESP_OK;
}
static int esp_http_client_write(esp_http_client_handle_t c, const char *p, int len)
{
    assert(c && len == (int)strlen(p));
    cJSON *json = cJSON_Parse(p);
    assert(cJSON_GetArraySize(json) == 2);
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(json, "query")), "a\"b"));
    assert(cJSON_GetObjectItem(json, "limit")->valueint == 5);
    cJSON_Delete(json);
    writes++;
    return len - short_write;
}
#define esp_http_client_fetch_headers(c) declared
#define esp_http_client_is_complete_data_received(c) (!incomplete && pos == (int)strlen(reply))
static int esp_http_client_read(esp_http_client_handle_t c, char *out, int len)
{
    assert(c && len > 0);
    now += delay;
    if (remove_key) *saved = 0;
    int n = strlen(reply) - pos;
    if (n > len) n = len;
    if (n > 17) n = 17;
    memcpy(out, reply + pos, n);
    pos += n;
    return n;
}

#include "../../main/tools/tool_web_search.c"

#define QUERY "{\"query\":\"a\\\"b\"}"
#define EXPLICIT "{\"query\":\"a\\\"b\",\"provider\":\"context\"}"
static char out[512];
static void search(const char *input, int requests, bool success)
{
    int before = calls;
    assert((tool_web_search_execute(input, out, sizeof(out)) == ESP_OK) == success);
    assert(calls == before + requests && cleaned == calls);
    assert(!strstr(out, "fixture"));
}

int main(void)
{
    search(EXPLICIT, 0, false);
    assert(tool_web_search_init() == ESP_OK);
    search(QUERY, 0, false);
    assert(tool_web_search_set_context_key("initial-fixture") == ESP_OK);
    reply = "{\"results\":[{\"title\":\"A\",\"url\":\"https://example.org/a\","
            "\"description\":\"preferred\",\"snippet\":\"ignored\"},"
            "{\"url\":\"http://example.com\",\"snippet\":\"fallback\"}]}";
    search(QUERY, 1, true);
    assert(strstr(out, "1. A") && strstr(out, "preferred") && strstr(out, "fallback"));
    assert(!strstr(out, "ignored"));
    declared = strlen(reply);
    search(EXPLICIT, 1, true);
    declared++;
    search(EXPLICIT, 1, false);
    declared = 0;
    search("{\"query\":\"a\",\"provider\":\"brave\"}", 0, false);
    search("{\"query\":\"a\",\"provider\":false}", 0, false);
    assert(tool_web_search_set_context_key("bad\r\nheader") == ESP_ERR_INVALID_ARG);
    char large[16385];
    memset(large, 'x', sizeof(large)-1);
    large[sizeof(large)-1] = 0;
    assert(tool_web_search_set_context_key(large) == ESP_ERR_INVALID_ARG);
    assert(tool_web_search_set_context_key("saved-fixture") == ESP_OK);
    expected_key = "Bearer saved-fixture";
    assert(tool_web_search_init() == ESP_OK);
    fail_commit = true;
    assert(tool_web_search_set_context_key("failed-fixture") == ESP_FAIL);
    fail_commit = false;
    search(EXPLICIT, 1, true);

    assert(tool_web_search_set_key("brave-fixture") == ESP_OK);
    expected_host = "https://api.search.brave.com/";
    search(QUERY, 1, true);
    assert(tool_web_search_set_tavily_key("tavily-fixture") == ESP_OK);
    expected_host = "https://api.tavily.com/search";
    search(QUERY, 1, true);
    search("{\"query\":\"a\",\"provider\":\"other\"}", 0, false);
    expected_host = "https://api.context.dev/v1/search";
    reply = "{\"results\":[{\"url\":\"javascript:alert(1)\"},{\"url\":\"https://a@b.com\"},"
            "{\"url\":\"https://bad.org/\\n\"},{\"url\":\"http://127.0.0.1\"},"
            "{\"url\":\"https://ok.org\",\"title\":\"saved-fixture\",\"snippet\":\"brave-fixture\"}]}";
    search(EXPLICIT, 1, true);
    assert(!strcmp(out, "1. (no title)\n   https://ok.org\n   \n\n"));
    reply = "{\"results\":[]}";
    search(EXPLICIT, 1, true);
    assert(!strcmp(out, "No web results found."));
    proxy = true;
    search(EXPLICIT, 0, false);
    proxy = false;
    status = 302;
    search(EXPLICIT, 1, false);
    const int errors[] = {401, 402, 403, 429, 500, 503};
    for (size_t i = 0; i < sizeof(errors) / sizeof(errors[0]); i++) {
        status = errors[i];
        search(EXPLICIT, 1, false);
    }
    status = 200;
    short_write = true;
    search(EXPLICIT, 1, false);
    short_write = false;
    incomplete = true;
    search(EXPLICIT, 1, false);
    incomplete = false;
    delay = 16000000;
    search(EXPLICIT, 1, false);
    delay = 0;
    declared = 16384;
    search(EXPLICIT, 1, false);
    declared = 0;
    reply = large;
    search(EXPLICIT, 1, false);
    reply = "{}";
    search(EXPLICIT, 1, false);
    reply = "{\"results\":[]}junk";
    search(EXPLICIT, 1, false);
    reply = "{\"results\":[{\"url\":\"https://ok.org\\u0000@bad.org\"}]}";
    search(EXPLICIT, 1, false);
    reply = "[[[[[[[[[[[[[[[[[[]]]]]]]]]]]]]]]]]]";
    search(EXPLICIT, 1, false);
    reply = "{\"results\":[{\"url\":\"https://one.org\"},{\"url\":\"https://two.org\"},"
            "{\"url\":\"https://three.org\"},{\"url\":\"https://four.org\"},"
            "{\"url\":\"https://five.org\"},{\"url\":\"https://six.org\"}]}";
    search(EXPLICIT, 1, true);
    assert(strstr(out, "https://five.org") && !strstr(out, "six.org"));
    char tiny[20];
    assert(tool_web_search_execute(EXPLICIT, tiny, sizeof(tiny)) == ESP_OK);
    assert(!strstr(tiny, "https:"));
    assert(writes == calls - 2);
    assert(!safe_result_url("http://127.1/"));
    assert(!safe_result_url("https://10.1"));
    assert(!safe_result_url("http://[::1]"));
    assert(!safe_result_url("https://2130706433"));
    assert(!safe_result_url("http://dev.LOCALHOST/"));
    assert(!safe_result_url("https://example.local/path"));
    assert(!safe_result_url("//example.com/path"));
    assert(safe_result_url("https://docs.espressif.com/projects/esp-idf/"));
    reply = "{\"results\":[{\"title\":\"Électricité 電気\",\"url\":\"https://example.org/path\"}]}";
    search(EXPLICIT, 1, true);
    assert(strstr(out, "Électricité 電気"));
    assert(tool_web_search_set_context_key("") == ESP_ERR_INVALID_ARG);
    remove_key = true;
    search(EXPLICIT, 1, false);
    remove_key = false;
    search(EXPLICIT, 0, false);
    assert(tool_web_search_set_context_key("new-fixture") == ESP_OK);
    assert(tool_web_search_set_context_key(NULL) == ESP_OK);
    assert(tool_web_search_set_context_key(NULL) == ESP_OK);
    search(EXPLICIT, 0, false);
    puts("web_search fixtures passed");
}
