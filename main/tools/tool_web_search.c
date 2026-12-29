#include "tool_web_search.h"
#include "mimi_config.h"
#include "proxy/http_proxy.h"

#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <ctype.h>
#include "esp_timer.h"
#include <stdlib.h>
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "nvs.h"
#include "cJSON.h"

static const char *TAG = "web_search";

typedef enum {
    SEARCH_PROVIDER_NONE = 0,
    SEARCH_PROVIDER_BRAVE,
    SEARCH_PROVIDER_TAVILY,
    SEARCH_PROVIDER_CONTEXT,
} search_provider_t;

static char s_brave_key[128] = {0};
static char s_tavily_key[128] = {0};
#define CONTEXT_KEY_SIZE 128

#define SEARCH_BUF_SIZE     (16 * 1024)
#define SEARCH_RESULT_COUNT 5

/* ── Response accumulator ─────────────────────────────────────── */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} search_buf_t;

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    search_buf_t *sb = (search_buf_t *)evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA) {
        size_t needed = sb->len + evt->data_len;
        if (needed < sb->cap) {
            memcpy(sb->data + sb->len, evt->data, evt->data_len);
            sb->len += evt->data_len;
            sb->data[sb->len] = '\0';
        }
    }
    return ESP_OK;
}

/* ── Init ─────────────────────────────────────────────────────── */

static bool valid_context_key(const char *key)
{
    return key && *key && strlen(key) < CONTEXT_KEY_SIZE &&
           strspn(key, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
                       "0123456789-._~+/=") == strlen(key);
}

/* Read on demand so config_reset and key removal also affect running devices. */
static bool read_context_key(char key[CONTEXT_KEY_SIZE])
{
    nvs_handle_t nvs;
    size_t len = CONTEXT_KEY_SIZE;
    if (nvs_open(MIMI_NVS_SEARCH, NVS_READONLY, &nvs) != ESP_OK) return false;
    esp_err_t err = nvs_get_str(nvs, MIMI_NVS_KEY_CONTEXT_KEY, key, &len);
    nvs_close(nvs);
    return err == ESP_OK && valid_context_key(key);
}

esp_err_t tool_web_search_set_context_key(const char *api_key)
{
    if (api_key && !valid_context_key(api_key)) return ESP_ERR_INVALID_ARG;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(MIMI_NVS_SEARCH, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    if (api_key) {
        err = nvs_set_str(nvs, MIMI_NVS_KEY_CONTEXT_KEY, api_key);
    } else {
        err = nvs_erase_key(nvs, MIMI_NVS_KEY_CONTEXT_KEY);
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    }
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

static search_provider_t select_provider(cJSON *requested, char key[CONTEXT_KEY_SIZE])
{
    const char *name = cJSON_GetStringValue(requested);
    if (requested && !name) return SEARCH_PROVIDER_NONE;
    if (*s_tavily_key && (!name || !strcmp(name, "tavily"))) return SEARCH_PROVIDER_TAVILY;
    if (*s_brave_key && (!name || !strcmp(name, "brave"))) return SEARCH_PROVIDER_BRAVE;
    if ((!name || !strcmp(name, "context")) && read_context_key(key)) return SEARCH_PROVIDER_CONTEXT;
    return SEARCH_PROVIDER_NONE;
}

esp_err_t tool_web_search_init(void)
{
    /* Start with build-time defaults */
    if (MIMI_SECRET_SEARCH_KEY[0] != '\0') {
        strncpy(s_brave_key, MIMI_SECRET_SEARCH_KEY, sizeof(s_brave_key) - 1);
    }
    if (MIMI_SECRET_TAVILY_KEY[0] != '\0') {
        strncpy(s_tavily_key, MIMI_SECRET_TAVILY_KEY, sizeof(s_tavily_key) - 1);
    }

    /* NVS overrides take highest priority (set via CLI) */
    nvs_handle_t nvs;
    if (nvs_open(MIMI_NVS_SEARCH, NVS_READONLY, &nvs) == ESP_OK) {
        char tmp[128] = {0};
        size_t len = sizeof(tmp);
        if (nvs_get_str(nvs, MIMI_NVS_KEY_API_KEY, tmp, &len) == ESP_OK && tmp[0]) {
            strncpy(s_brave_key, tmp, sizeof(s_brave_key) - 1);
        }
        memset(tmp, 0, sizeof(tmp));
        len = sizeof(tmp);
        if (nvs_get_str(nvs, MIMI_NVS_KEY_TAVILY_KEY, tmp, &len) == ESP_OK && tmp[0]) {
            strncpy(s_tavily_key, tmp, sizeof(s_tavily_key) - 1);
        }
        nvs_close(nvs);
    }

    char key[CONTEXT_KEY_SIZE];
    if (select_provider(NULL, key) == SEARCH_PROVIDER_NONE) {
        ESP_LOGW(TAG, "No search key. Use set_search_key, set_tavily_key or set_context_key");
    }
    return ESP_OK;
}

/* ── URL-encode a query string ────────────────────────────────── */

static size_t url_encode(const char *src, char *dst, size_t dst_size)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t pos = 0;

    for (; *src && pos < dst_size - 3; src++) {
        unsigned char c = (unsigned char)*src;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            dst[pos++] = c;
        } else if (c == ' ') {
            dst[pos++] = '+';
        } else {
            dst[pos++] = '%';
            dst[pos++] = hex[c >> 4];
            dst[pos++] = hex[c & 0x0F];
        }
    }
    dst[pos] = '\0';
    return pos;
}

/* ── Format results as readable text ──────────────────────────── */

static void format_results(cJSON *root, char *output, size_t output_size)
{
    cJSON *web = cJSON_GetObjectItem(root, "web");
    if (!web) {
        snprintf(output, output_size, "No web results found.");
        return;
    }

    cJSON *results = cJSON_GetObjectItem(web, "results");
    if (!results || !cJSON_IsArray(results) || cJSON_GetArraySize(results) == 0) {
        snprintf(output, output_size, "No web results found.");
        return;
    }

    size_t off = 0;
    int idx = 0;
    cJSON *item;
    cJSON_ArrayForEach(item, results) {
        if (idx >= SEARCH_RESULT_COUNT) break;
        if (off >= output_size - 1) break;

        cJSON *title = cJSON_GetObjectItem(item, "title");
        cJSON *url = cJSON_GetObjectItem(item, "url");
        cJSON *desc = cJSON_GetObjectItem(item, "description");

        int written = snprintf(output + off, output_size - off,
            "%d. %s\n   %s\n   %s\n\n",
            idx + 1,
            (title && cJSON_IsString(title)) ? title->valuestring : "(no title)",
            (url && cJSON_IsString(url)) ? url->valuestring : "",
            (desc && cJSON_IsString(desc)) ? desc->valuestring : "");

        if (written < 0) break;
        if ((size_t)written >= output_size - off) {
            off = output_size - 1;
            break;
        }
        off += (size_t)written;
        idx++;
    }
}

static void format_tavily_results(cJSON *root, char *output, size_t output_size)
{
    cJSON *results = cJSON_GetObjectItem(root, "results");
    if (!results || !cJSON_IsArray(results) || cJSON_GetArraySize(results) == 0) {
        snprintf(output, output_size, "No web results found.");
        return;
    }

    size_t off = 0;
    int idx = 0;
    cJSON *item;
    cJSON_ArrayForEach(item, results) {
        if (idx >= SEARCH_RESULT_COUNT) break;
        if (off >= output_size - 1) break;

        cJSON *title = cJSON_GetObjectItem(item, "title");
        cJSON *url = cJSON_GetObjectItem(item, "url");
        cJSON *content = cJSON_GetObjectItem(item, "content");

        int written = snprintf(output + off, output_size - off,
            "%d. %s\n   %s\n   %s\n\n",
            idx + 1,
            (title && cJSON_IsString(title)) ? title->valuestring : "(no title)",
            (url && cJSON_IsString(url)) ? url->valuestring : "",
            (content && cJSON_IsString(content)) ? content->valuestring : "");

        if (written < 0) break;
        if ((size_t)written >= output_size - off) {
            off = output_size - 1;
            break;
        }
        off += (size_t)written;
        idx++;
    }
}

static char *build_tavily_payload(const char *query)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;
    cJSON_AddStringToObject(root, "query", query);
    cJSON_AddNumberToObject(root, "max_results", SEARCH_RESULT_COUNT);
    cJSON_AddBoolToObject(root, "include_answer", false);
    cJSON_AddStringToObject(root, "search_depth", "basic");
    char *payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return payload;
}

/* ── Direct HTTPS request ─────────────────────────────────────── */

static esp_err_t brave_search_direct(const char *url, search_buf_t *sb)
{
    esp_http_client_config_t config = {
        .url = url,
        .event_handler = http_event_handler,
        .user_data = sb,
        .timeout_ms = 15000,
        .buffer_size = 4096,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return ESP_FAIL;

    esp_http_client_set_header(client, "Accept", "application/json");
    esp_http_client_set_header(client, "X-Subscription-Token", s_brave_key);

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK) return err;
    if (status != 200) {
        ESP_LOGE(TAG, "Search API returned %d", status);
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* ── Proxy HTTPS request ──────────────────────────────────────── */

static esp_err_t brave_search_via_proxy(const char *path, search_buf_t *sb)
{
    proxy_conn_t *conn = proxy_conn_open("api.search.brave.com", 443, 15000);
    if (!conn) return ESP_ERR_HTTP_CONNECT;

    char header[512];
    int hlen = snprintf(header, sizeof(header),
        "GET %s HTTP/1.1\r\n"
        "Host: api.search.brave.com\r\n"
        "Accept: application/json\r\n"
        "X-Subscription-Token: %s\r\n"
        "Connection: close\r\n\r\n",
        path, s_brave_key);

    if (proxy_conn_write(conn, header, hlen) < 0) {
        proxy_conn_close(conn);
        return ESP_ERR_HTTP_WRITE_DATA;
    }

    /* Read full response */
    char tmp[4096];
    size_t total = 0;
    while (1) {
        int n = proxy_conn_read(conn, tmp, sizeof(tmp), 15000);
        if (n <= 0) break;
        size_t copy = (total + n < sb->cap - 1) ? (size_t)n : sb->cap - 1 - total;
        if (copy > 0) {
            memcpy(sb->data + total, tmp, copy);
            total += copy;
        }
    }
    sb->data[total] = '\0';
    sb->len = total;
    proxy_conn_close(conn);

    /* Check status */
    int status = 0;
    if (total > 5 && strncmp(sb->data, "HTTP/", 5) == 0) {
        const char *sp = strchr(sb->data, ' ');
        if (sp) status = atoi(sp + 1);
    }

    /* Strip headers */
    char *body = strstr(sb->data, "\r\n\r\n");
    if (body) {
        body += 4;
        size_t blen = total - (body - sb->data);
        memmove(sb->data, body, blen);
        sb->len = blen;
        sb->data[sb->len] = '\0';
    }

    if (status != 200) {
        ESP_LOGE(TAG, "Search API returned %d via proxy", status);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t tavily_search_direct(const char *query, search_buf_t *sb)
{
    char *payload = build_tavily_payload(query);
    if (!payload) return ESP_ERR_NO_MEM;

    esp_http_client_config_t config = {
        .url = "https://api.tavily.com/search",
        .event_handler = http_event_handler,
        .user_data = sb,
        .timeout_ms = 15000,
        .buffer_size = 4096,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        free(payload);
        return ESP_FAIL;
    }

    esp_http_client_set_method(client, HTTP_METHOD_POST);
    esp_http_client_set_header(client, "Accept", "application/json");
    esp_http_client_set_header(client, "Content-Type", "application/json");
    char auth[192];
    snprintf(auth, sizeof(auth), "Bearer %s", s_tavily_key);
    esp_http_client_set_header(client, "Authorization", auth);
    esp_http_client_set_post_field(client, payload, strlen(payload));

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    free(payload);

    if (err != ESP_OK) return err;
    if (status != 200) {
        ESP_LOGE(TAG, "Tavily API returned %d", status);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t tavily_search_via_proxy(const char *query, search_buf_t *sb)
{
    proxy_conn_t *conn = proxy_conn_open("api.tavily.com", 443, 15000);
    if (!conn) return ESP_ERR_HTTP_CONNECT;

    char *payload = build_tavily_payload(query);
    if (!payload) {
        proxy_conn_close(conn);
        return ESP_ERR_NO_MEM;
    }

    char header[768];
    int hlen = snprintf(header, sizeof(header),
        "POST /search HTTP/1.1\r\n"
        "Host: api.tavily.com\r\n"
        "Accept: application/json\r\n"
        "Content-Type: application/json\r\n"
        "Authorization: Bearer %s\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n\r\n",
        s_tavily_key, (int)strlen(payload));

    if (proxy_conn_write(conn, header, hlen) < 0 ||
        proxy_conn_write(conn, payload, strlen(payload)) < 0) {
        free(payload);
        proxy_conn_close(conn);
        return ESP_ERR_HTTP_WRITE_DATA;
    }
    free(payload);

    char tmp[4096];
    size_t total = 0;
    while (1) {
        int n = proxy_conn_read(conn, tmp, sizeof(tmp), 15000);
        if (n <= 0) break;
        size_t copy = (total + n < sb->cap - 1) ? (size_t)n : sb->cap - 1 - total;
        if (copy > 0) {
            memcpy(sb->data + total, tmp, copy);
            total += copy;
        }
    }
    sb->data[total] = '\0';
    sb->len = total;
    proxy_conn_close(conn);

    int status = 0;
    if (total > 5 && strncmp(sb->data, "HTTP/", 5) == 0) {
        const char *sp = strchr(sb->data, ' ');
        if (sp) status = atoi(sp + 1);
    }

    char *body = strstr(sb->data, "\r\n\r\n");
    if (body) {
        body += 4;
        size_t blen = total - (body - sb->data);
        memmove(sb->data, body, blen);
        sb->len = blen;
        sb->data[sb->len] = '\0';
    }

    if (status != 200) {
        ESP_LOGE(TAG, "Tavily API returned %d via proxy", status);
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* Cap recursive cJSON stack use and reject embedded NULs before decoding
 * strings. A truncated string could otherwise change a URL or provider. */
static bool bounded_json(const char *s)
{
    unsigned depth = 0;
    bool quoted = false;
    for (; *s; s++) {
        if (quoted && *s == '\\') {
            if (!*++s || !strncmp(s, "u0000", 5)) return false;
        } else if (*s == '"') {
            quoted = !quoted;
        } else if (!quoted && (*s == '[' || *s == '{')) {
            if (++depth > 16) return false;
        } else if (!quoted && (*s == ']' || *s == '}')) {
            if (!depth) return false;
            depth--;
        }
    }
    return !quoted && !depth;
}

/* Streaming avoids automatic retries and keeps headers out of the body buffer. */
static bool set_remaining_timeout(esp_http_client_handle_t client, int64_t deadline)
{
    int64_t ms = (deadline - esp_timer_get_time()) / 1000;
    return ms > 0 && esp_http_client_set_timeout_ms(client, (int)ms) == ESP_OK;
}

static esp_err_t context_search(const char *query, search_buf_t *sb, const char *key)
{
    if (http_proxy_is_enabled()) return ESP_ERR_INVALID_STATE;
    cJSON *body = cJSON_CreateObject();
    char *payload = NULL;
    if (body && cJSON_AddStringToObject(body, "query", query) &&
        cJSON_AddNumberToObject(body, "limit", SEARCH_RESULT_COUNT)) {
        payload = cJSON_PrintUnformatted(body);
    }
    cJSON_Delete(body);
    if (!payload) return ESP_ERR_NO_MEM;

    esp_http_client_config_t config = {
        .url = "https://api.context.dev/v1/search",
        .method = HTTP_METHOD_POST,
        .disable_auto_redirect = true,
        .timeout_ms = 15000,
        .buffer_size = 4096,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_err_t err = ESP_FAIL;
    int64_t deadline = esp_timer_get_time() + 15000000;
    esp_http_client_handle_t client = esp_http_client_init(&config);
    char auth[CONTEXT_KEY_SIZE + 7];
    snprintf(auth, sizeof(auth), "Bearer %s", key);
    int len = strlen(payload);
    if (!client ||
        esp_http_client_set_header(client, "Authorization", auth) != ESP_OK ||
        esp_http_client_set_header(client, "Content-Type", "application/json") != ESP_OK ||
        esp_http_client_set_header(client, "Accept", "application/json") != ESP_OK ||
        !set_remaining_timeout(client, deadline) ||
        esp_http_client_open(client, len) != ESP_OK ||
        !set_remaining_timeout(client, deadline) ||
        esp_http_client_write(client, payload, len) != len ||
        !set_remaining_timeout(client, deadline)) goto done;

    int64_t length = esp_http_client_fetch_headers(client);
    if (length < 0 || length >= (int64_t)sb->cap ||
        esp_http_client_get_status_code(client) != 200) goto done;
    do {
        if (!set_remaining_timeout(client, deadline)) goto done;
        size_t room = sb->cap - sb->len;
        int n = esp_http_client_read(client, sb->data + sb->len, room > 1024 ? 1024 : room);
        if (n < 0) goto done;
        if (!n) break;
        sb->len += n;
        if (sb->len >= sb->cap) goto done;
        /* The parser can finish before cached chunked bytes are drained. */
    } while (!length || sb->len < (size_t)length);

    if (esp_http_client_is_complete_data_received(client) &&
        esp_timer_get_time() < deadline && sb->len &&
        (!length || sb->len == (size_t)length) && !memchr(sb->data, 0, sb->len)) err = ESP_OK;
done:
    if (client) esp_http_client_cleanup(client);
    free(payload);
    return err;
}

/* Display only HTTP(S) links with DNS-style hosts. Never fetch result URLs. */
static bool safe_result_url(const char *url)
{
    const char *host;
    if (!strncmp(url, "https://", 8)) host = url + 8;
    else if (!strncmp(url, "http://", 7)) host = url + 7;
    else return false;

    const char *end = host + strcspn(host, "/?#");
    if (end - host > 253) return false;
    const char *label = host;
    for (const char *p = host; p <= end; p++) {
        if (p == end || *p == '.') {
            if (p == label || p - label > 63 || *label == '-' || p[-1] == '-') return false;
            if (p == end) break;
            label = p + 1;
        } else if (!isalnum((unsigned char)*p) && *p != '-') return false;
    }
    if (label == host || !isalpha((unsigned char)*label) ||
        (end - label == 5 && !strncasecmp(label, "local", 5)) ||
        (end - label == 9 && !strncasecmp(label, "localhost", 9))) return false;
    for (const char *p = end; *p; p++) {
        if (*p <= ' ' || (unsigned char)*p >= 127 || strchr("\\<>\"", *p)) return false;
    }
    return true;
}

static const char *context_field(cJSON *item, const char *key, const char *name)
{
    const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(item, name));
    if (!s || !*s || strstr(s, key) ||
        (*s_brave_key && strstr(s, s_brave_key)) ||
        (*s_tavily_key && strstr(s, s_tavily_key))) return NULL;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (iscntrl(*p)) return NULL;
    }
    return s;
}

static void format_context_results(cJSON *results, char *output, size_t size, const char *key)
{
    size_t used = 0;
    int count = 0;
    cJSON *item;
    cJSON_ArrayForEach(item, results) {
        const char *url = context_field(item, key, "url");
        if (!url || !safe_result_url(url)) continue;
        const char *title = context_field(item, key, "title");
        const char *desc = context_field(item, key, "description");
        if (!desc) desc = context_field(item, key, "snippet");
        int n = snprintf(output + used, size - used, "%d. %s\n   %s\n   %s\n\n",
                         count + 1, title ? title : "(no title)", url, desc ? desc : "");
        if (n < 0 || (size_t)n >= size - used) {
            output[used] = '\0';
            break;
        }
        used += n;
        if (++count == SEARCH_RESULT_COUNT) break;
    }
    if (!count) snprintf(output, size, "No web results found.");
}

/* ── Execute ──────────────────────────────────────────────────── */

esp_err_t tool_web_search_execute(const char *input_json, char *output, size_t output_size)
{
    if (!input_json || !output || !output_size) return ESP_ERR_INVALID_ARG;

    /* Parse input to get query */
    cJSON *input = bounded_json(input_json) ? cJSON_ParseWithOpts(input_json, NULL, true) : NULL;
    if (!input) {
        snprintf(output, output_size, "Error: Invalid input JSON");
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *query = cJSON_GetObjectItem(input, "query");
    if (!query || !cJSON_IsString(query) || query->valuestring[0] == '\0') {
        cJSON_Delete(input);
        snprintf(output, output_size, "Error: Missing 'query' field");
        return ESP_ERR_INVALID_ARG;
    }

    char key[CONTEXT_KEY_SIZE];
    search_provider_t provider = select_provider(cJSON_GetObjectItem(input, "provider"), key);
    if (provider == SEARCH_PROVIDER_NONE) {
        cJSON_Delete(input);
        snprintf(output, output_size, "Error: Unknown search provider or missing API key");
        return ESP_ERR_INVALID_STATE;
    }
    if (provider == SEARCH_PROVIDER_CONTEXT && strlen(query->valuestring) >= 256) {
        cJSON_Delete(input);
        snprintf(output, output_size, "Error: Search query too long");
        return ESP_ERR_INVALID_ARG;
    }

    /* Build URL/query fields */
    char encoded_query[256];
    url_encode(query->valuestring, encoded_query, sizeof(encoded_query));
    char query_copy[256];
    snprintf(query_copy, sizeof(query_copy), "%s", query->valuestring);
    cJSON_Delete(input);

    /* Allocate response buffer from PSRAM */
    search_buf_t sb = {0};
    sb.data = heap_caps_calloc(1, SEARCH_BUF_SIZE, MALLOC_CAP_SPIRAM);
    if (!sb.data) {
        snprintf(output, output_size, "Error: Out of memory");
        return ESP_ERR_NO_MEM;
    }
    sb.cap = SEARCH_BUF_SIZE;

    /* Make HTTP request */
    esp_err_t err;
    if (provider == SEARCH_PROVIDER_CONTEXT) {
        err = context_search(query_copy, &sb, key);
        char current[CONTEXT_KEY_SIZE];
        if (err == ESP_OK && (!read_context_key(current) || strcmp(current, key))) {
            err = ESP_ERR_INVALID_STATE;
        }
    } else if (provider == SEARCH_PROVIDER_TAVILY) {
        if (http_proxy_is_enabled()) {
            err = tavily_search_via_proxy(query_copy, &sb);
        } else {
            err = tavily_search_direct(query_copy, &sb);
        }
    } else {
        char path[384];
        snprintf(path, sizeof(path),
                 "/res/v1/web/search?q=%s&count=%d", encoded_query, SEARCH_RESULT_COUNT);
        if (http_proxy_is_enabled()) {
            err = brave_search_via_proxy(path, &sb);
        } else {
            char url[512];
            snprintf(url, sizeof(url), "https://api.search.brave.com%s", path);
            err = brave_search_direct(url, &sb);
        }
    }

    if (err != ESP_OK) {
        free(sb.data);
        snprintf(output, output_size, "Error: Search request failed");
        return err;
    }

    /* Parse and format results */
    cJSON *root = NULL;
    if (provider != SEARCH_PROVIDER_CONTEXT) {
        root = cJSON_Parse(sb.data);
    } else if (bounded_json(sb.data)) {
        root = cJSON_ParseWithOpts(sb.data, NULL, true);
    }
    free(sb.data);

    if (!root) {
        snprintf(output, output_size, "Error: Failed to parse search results");
        return ESP_FAIL;
    }

    if (provider == SEARCH_PROVIDER_CONTEXT) {
        cJSON *results = cJSON_GetObjectItemCaseSensitive(root, "results");
        if (!cJSON_IsArray(results)) {
            cJSON_Delete(root);
            snprintf(output, output_size, "Error: Invalid search response");
            return ESP_FAIL;
        }
        format_context_results(results, output, output_size, key);
    } else if (provider == SEARCH_PROVIDER_TAVILY) {
        format_tavily_results(root, output, output_size);
    } else {
        format_results(root, output, output_size);
    }
    cJSON_Delete(root);

    ESP_LOGI(TAG, "Search complete, %d bytes result", (int)strlen(output));
    return ESP_OK;
}

esp_err_t tool_web_search_set_key(const char *api_key)
{
    nvs_handle_t nvs;
    ESP_ERROR_CHECK(nvs_open(MIMI_NVS_SEARCH, NVS_READWRITE, &nvs));
    ESP_ERROR_CHECK(nvs_set_str(nvs, MIMI_NVS_KEY_API_KEY, api_key));
    ESP_ERROR_CHECK(nvs_commit(nvs));
    nvs_close(nvs);

    strncpy(s_brave_key, api_key, sizeof(s_brave_key) - 1);
    ESP_LOGI(TAG, "Search API key saved");
    return ESP_OK;
}

esp_err_t tool_web_search_set_tavily_key(const char *api_key)
{
    nvs_handle_t nvs;
    ESP_ERROR_CHECK(nvs_open(MIMI_NVS_SEARCH, NVS_READWRITE, &nvs));
    ESP_ERROR_CHECK(nvs_set_str(nvs, MIMI_NVS_KEY_TAVILY_KEY, api_key));
    ESP_ERROR_CHECK(nvs_commit(nvs));
    nvs_close(nvs);

    strncpy(s_tavily_key, api_key, sizeof(s_tavily_key) - 1);
    ESP_LOGI(TAG, "Tavily API key saved");
    return ESP_OK;
}
