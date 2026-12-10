#include "experiment_probe.h"
#include "llm_proxy.h"
#include "mimi_config.h"
#include "proxy/http_proxy.h"

#include <inttypes.h>
#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "nvs.h"
#include "cJSON.h"

static const char *TAG = "llm";

#define LLM_API_KEY_MAX_LEN 320
#define LLM_MODEL_MAX_LEN   64
#define LLM_REGION_MAX_LEN  16
#define LLM_DUMP_MAX_BYTES   (16 * 1024)
#define LLM_DUMP_CHUNK_BYTES 320

static char s_api_key[LLM_API_KEY_MAX_LEN] = {0};
static float s_temperature = -1.0f;   /* <0: provider default */
static char s_model[LLM_MODEL_MAX_LEN] = MIMI_LLM_DEFAULT_MODEL;
static bool s_model_configured = false;
static char s_provider[16] = MIMI_LLM_PROVIDER_DEFAULT;
static char s_minimax_region[LLM_REGION_MAX_LEN] = MIMI_MINIMAX_REGION_DEFAULT;
/* OpenAI-compatible endpoint override (for Gemini/other OpenAI-compat APIs).
   host: bare hostname; url: full https URL; path: request path for proxy mode. */
static char s_oai_host[80] = "api.openai.com";
static char s_oai_url[160]  = "https://api.openai.com/v1/chat/completions";
static char s_oai_path[80]  = "/v1/chat/completions";

static void llm_log_payload(const char *label, const char *payload)
{
    if (!payload) {
        ESP_LOGI(TAG, "%s: <null>", label);
        return;
    }

    size_t total = strlen(payload);
#if MIMI_LLM_LOG_VERBOSE_PAYLOAD
    size_t shown = total > LLM_DUMP_MAX_BYTES ? LLM_DUMP_MAX_BYTES : total;
    ESP_LOGI(TAG, "%s (%u bytes)%s",
             label,
             (unsigned)total,
             (shown < total) ? " [truncated]" : "");

    char chunk[LLM_DUMP_CHUNK_BYTES + 1];
    for (size_t off = 0; off < shown; off += LLM_DUMP_CHUNK_BYTES) {
        size_t n = shown - off;
        if (n > LLM_DUMP_CHUNK_BYTES) {
            n = LLM_DUMP_CHUNK_BYTES;
        }
        memcpy(chunk, payload + off, n);
        chunk[n] = '\0';
        ESP_LOGI(TAG, "%s[%u]: %s", label, (unsigned)off, chunk);
    }
#else
    if (MIMI_LLM_LOG_PREVIEW_BYTES > 0) {
        size_t shown = total > MIMI_LLM_LOG_PREVIEW_BYTES ? MIMI_LLM_LOG_PREVIEW_BYTES : total;
        char preview[MIMI_LLM_LOG_PREVIEW_BYTES + 1];
        memcpy(preview, payload, shown);
        preview[shown] = '\0';
        for (size_t i = 0; i < shown; i++) {
            if (preview[i] == '\n' || preview[i] == '\r' || preview[i] == '\t') {
                preview[i] = ' ';
            }
        }
        ESP_LOGI(TAG, "%s (%u bytes): %s%s",
                 label,
                 (unsigned)total,
                 preview,
                 (shown < total) ? " ..." : "");
    } else {
        ESP_LOGI(TAG, "%s (%u bytes)", label, (unsigned)total);
    }
#endif
}

static void safe_copy(char *dst, size_t dst_size, const char *src)
{
    if (!dst || dst_size == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = strnlen(src, dst_size - 1);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* ── Response buffer ──────────────────────────────────────────── */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
    /* E2 latency decomposition (direct path only; proxy path leaves these 0) */
    int64_t t_connected;   /* TCP+TLS established (ON_CONNECTED)   */
    int64_t t_first_hdr;   /* first response header ~ TTFB (ON_HEADER) */
    int64_t t_first_data;  /* first body byte (ON_DATA)           */
    int64_t t_finish;      /* transfer complete (ON_FINISH)       */
    int64_t t_sent;        /* request fully written (proxy path)  */
} resp_buf_t;

static esp_err_t resp_buf_init(resp_buf_t *rb, size_t initial_cap)
{
    /* Zero the phase timestamps too: a stack resp_buf_t otherwise carries
       garbage into the latency log lines. */
    memset(rb, 0, sizeof(*rb));
    rb->data = heap_caps_calloc(1, initial_cap, MALLOC_CAP_SPIRAM);
    if (!rb->data) return ESP_ERR_NO_MEM;
    rb->len = 0;
    rb->cap = initial_cap;
    return ESP_OK;
}

static esp_err_t resp_buf_append(resp_buf_t *rb, const char *data, size_t len)
{
    while (rb->len + len >= rb->cap) {
        size_t new_cap = rb->cap * 2;
        char *tmp = heap_caps_realloc(rb->data, new_cap, MALLOC_CAP_SPIRAM);
        if (!tmp) return ESP_ERR_NO_MEM;
        rb->data = tmp;
        rb->cap = new_cap;
    }
    memcpy(rb->data + rb->len, data, len);
    rb->len += len;
    rb->data[rb->len] = '\0';
    return ESP_OK;
}

static void resp_buf_free(resp_buf_t *rb)
{
    free(rb->data);
    rb->data = NULL;
    rb->len = 0;
    rb->cap = 0;
}

/* ── Chunked transfer encoding decoder ───────────────────────── */

static void resp_buf_decode_chunked(resp_buf_t *rb)
{
    if (!rb->data || rb->len == 0) return;

    /* Quick check: if body starts with '{' or '[', it's not chunked */
    size_t i = 0;
    while (i < rb->len && (rb->data[i] == ' ' || rb->data[i] == '\t')) i++;
    if (i < rb->len && (rb->data[i] == '{' || rb->data[i] == '[')) return;

    /* Try to decode chunked encoding in-place */
    char *src = rb->data;
    char *dst = rb->data;
    char *end = rb->data + rb->len;

    while (src < end) {
        /* Parse hex chunk size */
        char *line_end = strstr(src, "\r\n");
        if (!line_end) break;

        unsigned long chunk_size = strtoul(src, NULL, 16);
        if (chunk_size == 0) break;  /* terminal chunk */

        src = line_end + 2;  /* skip past \r\n after size */

        if (src + chunk_size > end) {
            /* Incomplete chunk, copy what we have */
            size_t avail = end - src;
            memmove(dst, src, avail);
            dst += avail;
            break;
        }

        memmove(dst, src, chunk_size);
        dst += chunk_size;
        src += chunk_size;

        /* Skip trailing \r\n after chunk data */
        if (src + 2 <= end && src[0] == '\r' && src[1] == '\n') {
            src += 2;
        }
    }

    rb->len = dst - rb->data;
    rb->data[rb->len] = '\0';
}

/* ── HTTP event handler (for esp_http_client direct path) ─────── */

/* Persistent keep-alive client for the direct path. Reused across the tool
 * iterations of a turn so the TLS handshake is paid once per turn, not once
 * per LLM call. s_rb is the response accumulator for the current perform()
 * (the client's user_data is fixed at init, but the target changes per call). */
static esp_http_client_handle_t s_client = NULL;
static resp_buf_t *s_rb = NULL;

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    resp_buf_t *rb = s_rb;
    if (!rb) return ESP_OK;
    switch (evt->event_id) {
        case HTTP_EVENT_ON_CONNECTED:
            if (rb && !rb->t_connected) rb->t_connected = esp_timer_get_time();
            break;
        case HTTP_EVENT_ON_HEADER:
            if (rb && !rb->t_first_hdr) rb->t_first_hdr = esp_timer_get_time();
            break;
        case HTTP_EVENT_ON_DATA:
            if (rb && !rb->t_first_data) rb->t_first_data = esp_timer_get_time();
            resp_buf_append(rb, (const char *)evt->data, evt->data_len);
            break;
        case HTTP_EVENT_ON_FINISH:
            if (rb) rb->t_finish = esp_timer_get_time();
            break;
        default:
            break;
    }
    return ESP_OK;
}

/* ── Provider helpers ──────────────────────────────────────────── */

static bool provider_is_gemini(void)
{
    return strcmp(s_provider, "gemini") == 0;
}

/* Gemini is served over an OpenAI-compatible surface, so it shares the whole
   request and response format and differs only in host, path, and key. */
static bool provider_is_openai(void)
{
    return strcmp(s_provider, "openai") == 0 || provider_is_gemini();
}

static bool provider_is_minimax(void)
{
    return strcmp(s_provider, "minimax") == 0;
}

/* MiniMax speaks the OpenAI-compatible chat-completions protocol, so every
 * branch that asks "is this provider OpenAI-shaped?" must also count MiniMax. */
static bool provider_is_openai_compat(void)
{
    return provider_is_openai() || provider_is_minimax();
}

/* MiniMax is reachable through two regional endpoints selected at runtime:
 * "global_en" (api.minimax.io) and "cn_zh" (api.minimaxi.com). Any value other
 * than "cn_zh" falls back to the global endpoint. */
static bool minimax_region_is_cn(void)
{
    return strcmp(s_minimax_region, "cn_zh") == 0;
}

/* Both transports read the endpoint from these, so calling a second endpoint
   means redirecting them for the duration of the call. The agent loop is the
   only caller and it is single-threaded, so an override held across one request
   is contained; it is set and cleared inside llm_embed and nowhere else. */
static const char *s_url_override;
static const char *s_path_override;

static const char *llm_api_url(void)
{
    /* The configurable OpenAI endpoint is how the benchmark arms point at
       different providers; the override is how the embedding call reaches a
       second path on the same host. Both are needed. */
    if (s_url_override) return s_url_override;
    if (provider_is_minimax()) {
        return minimax_region_is_cn() ? MIMI_MINIMAX_API_URL_CN
                                       : MIMI_MINIMAX_API_URL_GLOBAL;
    }
    if (provider_is_gemini()) return MIMI_GEMINI_API_URL;
    return provider_is_openai() ? s_oai_url : MIMI_LLM_API_URL;
}

static const char *llm_api_host(void)
{
    if (provider_is_minimax()) {
        return minimax_region_is_cn() ? MIMI_MINIMAX_API_HOST_CN
                                       : MIMI_MINIMAX_API_HOST_GLOBAL;
    }
    if (provider_is_gemini()) return MIMI_GEMINI_API_HOST;
    return provider_is_openai() ? s_oai_host : "api.anthropic.com";
}

static const char *llm_api_path(void)
{
    if (s_path_override) return s_path_override;
    if (provider_is_minimax()) return MIMI_MINIMAX_API_PATH;
    if (provider_is_gemini()) return MIMI_GEMINI_API_PATH;
    return provider_is_openai() ? s_oai_path : "/v1/messages";
}

/* ── Init ─────────────────────────────────────────────────────── */

const char *llm_model_name(void)    { return s_model; }
const char *llm_provider_name(void) { return s_provider; }

/* Below zero leaves the field out and takes the provider default. */
void llm_proxy_set_temperature(float t)
{
    s_temperature = t;
}

float llm_proxy_temperature(void)
{
    return s_temperature;
}

esp_err_t llm_proxy_init(void)
{
    s_model_configured = false;

    /* Start with build-time defaults */
    if (MIMI_SECRET_API_KEY[0] != '\0') {
        safe_copy(s_api_key, sizeof(s_api_key), MIMI_SECRET_API_KEY);
    }
    if (MIMI_SECRET_MODEL[0] != '\0') {
        safe_copy(s_model, sizeof(s_model), MIMI_SECRET_MODEL);
        s_model_configured = true;
    }
    if (MIMI_SECRET_MODEL_PROVIDER[0] != '\0') {
        safe_copy(s_provider, sizeof(s_provider), MIMI_SECRET_MODEL_PROVIDER);
    }
    if (MIMI_SECRET_MINIMAX_REGION[0] != '\0') {
        safe_copy(s_minimax_region, sizeof(s_minimax_region), MIMI_SECRET_MINIMAX_REGION);
    }

    /* NVS overrides take highest priority (set via CLI) */
    nvs_handle_t nvs;
    if (nvs_open(MIMI_NVS_LLM, NVS_READONLY, &nvs) == ESP_OK) {
        char tmp[LLM_API_KEY_MAX_LEN] = {0};
        size_t len = sizeof(tmp);
        if (nvs_get_str(nvs, MIMI_NVS_KEY_API_KEY, tmp, &len) == ESP_OK && tmp[0]) {
            safe_copy(s_api_key, sizeof(s_api_key), tmp);
        }
        char model_tmp[LLM_MODEL_MAX_LEN] = {0};
        len = sizeof(model_tmp);
        if (nvs_get_str(nvs, MIMI_NVS_KEY_MODEL, model_tmp, &len) == ESP_OK && model_tmp[0]) {
            safe_copy(s_model, sizeof(s_model), model_tmp);
            s_model_configured = true;
        }
        char provider_tmp[16] = {0};
        len = sizeof(provider_tmp);
        if (nvs_get_str(nvs, MIMI_NVS_KEY_PROVIDER, provider_tmp, &len) == ESP_OK && provider_tmp[0]) {
            safe_copy(s_provider, sizeof(s_provider), provider_tmp);
        }
        char region_tmp[LLM_REGION_MAX_LEN] = {0};
        len = sizeof(region_tmp);
        if (nvs_get_str(nvs, MIMI_NVS_KEY_MINIMAX_REGION, region_tmp, &len) == ESP_OK && region_tmp[0]) {
            safe_copy(s_minimax_region, sizeof(s_minimax_region), region_tmp);
        }
        char oai_url[160] = {0}; len = sizeof(oai_url);
        if (nvs_get_str(nvs, "oai_url", oai_url, &len) == ESP_OK && oai_url[0]) {
            safe_copy(s_oai_url, sizeof(s_oai_url), oai_url);
            /* derive host and path from the url */
            const char *h = strstr(oai_url, "://");
            h = h ? h + 3 : oai_url;
            const char *slash = strchr(h, '/');
            if (slash) {
                size_t hl = slash - h;
                if (hl < sizeof(s_oai_host)) { memcpy(s_oai_host, h, hl); s_oai_host[hl] = 0; }
                safe_copy(s_oai_path, sizeof(s_oai_path), slash);
            }
        }
        nvs_close(nvs);
    }

    if (!s_model_configured && provider_is_minimax()) {
        safe_copy(s_model, sizeof(s_model), MIMI_MINIMAX_DEFAULT_MODEL);
    }

    if (s_api_key[0]) {
        if (provider_is_minimax()) {
            ESP_LOGI(TAG, "LLM proxy initialized (provider: %s, region: %s, model: %s)",
                     s_provider, s_minimax_region, s_model);
        } else {
            ESP_LOGI(TAG, "LLM proxy initialized (provider: %s, model: %s)", s_provider, s_model);
        }
    } else {
        ESP_LOGW(TAG, "No API key. Use CLI: set_api_key <KEY>");
    }
    return ESP_OK;
}

/* ── Direct path: persistent keep-alive esp_http_client ──────── */

static esp_err_t ensure_client(void)
{
    if (s_client) return ESP_OK;

    esp_http_client_config_t config = {
        .url = llm_api_url(),
        .event_handler = http_event_handler,
        .timeout_ms = 120 * 1000,
        .buffer_size = 4096,
        .buffer_size_tx = 4096,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .keep_alive_enable = true,
    };

    s_client = esp_http_client_init(&config);
    if (!s_client) return ESP_FAIL;

    /* Headers are stable for the life of the connection (endpoint + creds). */
    esp_http_client_set_method(s_client, HTTP_METHOD_POST);
    esp_http_client_set_header(s_client, "Content-Type", "application/json");
    if (provider_is_openai_compat()) {
        if (s_api_key[0]) {
            char auth[LLM_API_KEY_MAX_LEN + 16];
            snprintf(auth, sizeof(auth), "Bearer %s", s_api_key);
            esp_http_client_set_header(s_client, "Authorization", auth);
        }
    } else {
        esp_http_client_set_header(s_client, "x-api-key", s_api_key);
        esp_http_client_set_header(s_client, "anthropic-version", MIMI_LLM_API_VERSION);
    }
    return ESP_OK;
}

/* Close the persistent connection. Call at the end of a turn, and whenever
 * the endpoint or credentials change. Safe when no client exists. */
void llm_proxy_close_connection(void)
{
    if (s_client) {
        esp_http_client_close(s_client);
        esp_http_client_cleanup(s_client);
        s_client = NULL;
        ESP_LOGD(TAG, "LLM connection closed");
    }
}

static esp_err_t llm_http_direct(const char *post_data, resp_buf_t *rb, int *out_status)
{
    esp_err_t err = ensure_client();
    if (err != ESP_OK) return err;

    /* A keep-alive socket left idle since the previous iteration (e.g. across
     * a long tool call) may have been dropped by the server. Try once on the
     * reused connection; on transport failure, rebuild and retry once. */
    err = ESP_FAIL;
    for (int attempt = 0; attempt < 2; attempt++) {
        rb->len = 0;
        if (rb->data) rb->data[0] = '\0';

        esp_http_client_set_post_field(s_client, post_data, strlen(post_data));
        s_rb = rb;
        err = esp_http_client_perform(s_client);
        s_rb = NULL;

        if (err == ESP_OK) break;

        ESP_LOGW(TAG, "perform failed (%s); connection dropped (attempt %d/2)",
                 esp_err_to_name(err), attempt + 1);
        llm_proxy_close_connection();
        if (attempt + 1 < 2 && ensure_client() != ESP_OK) return ESP_FAIL;
    }

    if (err == ESP_OK) {
        *out_status = esp_http_client_get_status_code(s_client);
    }
    return err;
}

/* ── Proxy path: manual HTTP over CONNECT tunnel ────────────── */

static esp_err_t llm_http_via_proxy(const char *post_data, resp_buf_t *rb, int *out_status)
{
    proxy_conn_t *conn = proxy_conn_open(llm_api_host(), 443, 30000);
    if (!conn) return ESP_ERR_HTTP_CONNECT;
    rb->t_connected = esp_timer_get_time();   /* TCP + CONNECT tunnel + TLS */

    int body_len = strlen(post_data);
    char header[1024];
    int hlen = 0;
    if (provider_is_openai_compat()) {
        hlen = snprintf(header, sizeof(header),
            "POST %s HTTP/1.1\r\n"
            "Host: %s\r\n"
            "Content-Type: application/json\r\n"
            "Authorization: Bearer %s\r\n"
            "Content-Length: %d\r\n"
            "Connection: close\r\n\r\n",
            llm_api_path(), llm_api_host(), s_api_key, body_len);
    } else {
        hlen = snprintf(header, sizeof(header),
            "POST %s HTTP/1.1\r\n"
            "Host: %s\r\n"
            "Content-Type: application/json\r\n"
            "x-api-key: %s\r\n"
            "anthropic-version: %s\r\n"
            "Content-Length: %d\r\n"
            "Connection: close\r\n\r\n",
            llm_api_path(), llm_api_host(), s_api_key, MIMI_LLM_API_VERSION, body_len);
    }

    if (proxy_conn_write(conn, header, hlen) < 0 ||
        proxy_conn_write(conn, post_data, body_len) < 0) {
        proxy_conn_close(conn);
        return ESP_ERR_HTTP_WRITE_DATA;
    }
    rb->t_sent = esp_timer_get_time();

    /* Read full response into buffer */
    char tmp[4096];
    while (1) {
        int n = proxy_conn_read(conn, tmp, sizeof(tmp), 120000);
        if (n <= 0) break;
        if (!rb->t_first_data) rb->t_first_data = esp_timer_get_time();
        if (resp_buf_append(rb, tmp, n) != ESP_OK) break;
    }
    rb->t_finish = esp_timer_get_time();
    proxy_conn_close(conn);

    /* Parse status line */
    *out_status = 0;
    if (rb->len > 5 && strncmp(rb->data, "HTTP/", 5) == 0) {
        const char *sp = strchr(rb->data, ' ');
        if (sp) *out_status = atoi(sp + 1);
    }

    /* Strip HTTP headers, keep body only. A tunnel that opens and returns
       nothing leaves rb->data unallocated, and this dereferenced it: the status
       parse above guards on rb->len and this did not. The embedding calls were
       the first to reach that path, through a proxy that was no longer
       answering, and the device panicked instead of reporting a failed call. */
    if (!rb->data || rb->len == 0) {
        return *out_status ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
    }
    char *body = strstr(rb->data, "\r\n\r\n");
    if (body) {
        body += 4;
        size_t blen = rb->len - (body - rb->data);
        memmove(rb->data, body, blen);
        rb->len = blen;
        rb->data[rb->len] = '\0';
    }

    /* Decode chunked transfer encoding if present */
    resp_buf_decode_chunked(rb);

    return ESP_OK;
}

/* ── Shared HTTP dispatch ─────────────────────────────────────── */

static esp_err_t llm_http_call(const char *post_data, resp_buf_t *rb, int *out_status)
{
    if (http_proxy_is_enabled()) {
        return llm_http_via_proxy(post_data, rb, out_status);
    } else {
        return llm_http_direct(post_data, rb, out_status);
    }
}

/* One embedding, quantised to int8 as the store keeps them. Magnitudes cancel
   in the dot product because both sides are quantised the same way, so only the
   ordering matters and the largest component sets the scale. */
esp_err_t llm_embed(const char *text, int8_t *out, size_t dim)
{
    if (!text || !out || dim == 0) return ESP_ERR_INVALID_ARG;
    if (strcmp(s_provider, "openai") || strcmp(s_oai_host, "api.openai.com"))
        return ESP_ERR_NOT_SUPPORTED;
    if (s_api_key[0] == '\0') return ESP_ERR_INVALID_STATE;

    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "model", MIMI_EMBED_MODEL);
    cJSON_AddStringToObject(body, "input", text);
    cJSON_AddNumberToObject(body, "dimensions", (double)dim);
    char *post = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!post) return ESP_ERR_NO_MEM;

    resp_buf_t rb = {0};
    if (resp_buf_init(&rb, 4096) != ESP_OK) {
        free(post);
        return ESP_ERR_NO_MEM;
    }
    int status = 0;
    llm_proxy_close_connection();
    s_url_override  = MIMI_OPENAI_EMBED_URL;
    s_path_override = MIMI_OPENAI_EMBED_PATH;
    esp_err_t err = llm_http_call(post, &rb, &status);
    llm_proxy_close_connection();
    s_url_override  = NULL;
    s_path_override = NULL;
    free(post);

    if (err != ESP_OK || status < 200 || status >= 300) {
        ESP_LOGW(TAG, "embedding call failed: err=%d status=%d", (int)err, status);
        free(rb.data);
        return err != ESP_OK ? err : ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(rb.data ? rb.data : "");
    free(rb.data);
    if (!root) return ESP_ERR_INVALID_RESPONSE;

    cJSON *arr = cJSON_GetObjectItem(root, "data");
    cJSON *first = arr ? cJSON_GetArrayItem(arr, 0) : NULL;
    cJSON *vec = first ? cJSON_GetObjectItem(first, "embedding") : NULL;
    if (!cJSON_IsArray(vec) || (size_t)cJSON_GetArraySize(vec) != dim) {
        ESP_LOGW(TAG, "embedding response has %d values, wanted %u",
                 vec ? cJSON_GetArraySize(vec) : -1, (unsigned)dim);
        cJSON_Delete(root);
        return ESP_ERR_INVALID_RESPONSE;
    }

    double peak = 0.0;
    for (size_t i = 0; i < dim; i++) {
        double v = cJSON_GetArrayItem(vec, (int)i)->valuedouble;
        if (v < 0) v = -v;
        if (v > peak) peak = v;
    }
    if (peak == 0.0) peak = 1.0;
    for (size_t i = 0; i < dim; i++) {
        double v = cJSON_GetArrayItem(vec, (int)i)->valuedouble / peak * 127.0;
        int q = (int)(v < 0 ? v - 0.5 : v + 0.5);
        out[i] = (int8_t)(q > 127 ? 127 : (q < -127 ? -127 : q));
    }
    cJSON_Delete(root);
    return ESP_OK;
}

static cJSON *convert_tools_openai(const char *tools_json)
{
    if (!tools_json) return NULL;
    cJSON *arr = cJSON_Parse(tools_json);
    if (!arr || !cJSON_IsArray(arr)) {
        cJSON_Delete(arr);
        return NULL;
    }
    cJSON *out = cJSON_CreateArray();
    cJSON *tool;
    cJSON_ArrayForEach(tool, arr) {
        cJSON *name = cJSON_GetObjectItem(tool, "name");
        cJSON *desc = cJSON_GetObjectItem(tool, "description");
        cJSON *schema = cJSON_GetObjectItem(tool, "input_schema");
        if (!name || !cJSON_IsString(name)) continue;

        cJSON *func = cJSON_CreateObject();
        cJSON_AddStringToObject(func, "name", name->valuestring);
        if (desc && cJSON_IsString(desc)) {
            cJSON_AddStringToObject(func, "description", desc->valuestring);
        }
        if (schema) {
            cJSON_AddItemToObject(func, "parameters", cJSON_Duplicate(schema, 1));
        }

        cJSON *wrap = cJSON_CreateObject();
        cJSON_AddStringToObject(wrap, "type", "function");
        cJSON_AddItemToObject(wrap, "function", func);
        cJSON_AddItemToArray(out, wrap);
    }
    cJSON_Delete(arr);
    return out;
}

static cJSON *convert_messages_openai(const char *system_prompt, cJSON *messages)
{
    cJSON *out = cJSON_CreateArray();
    if (system_prompt && system_prompt[0]) {
        cJSON *sys = cJSON_CreateObject();
        cJSON_AddStringToObject(sys, "role", "system");
        cJSON_AddStringToObject(sys, "content", system_prompt);
        cJSON_AddItemToArray(out, sys);
    }

    if (!messages || !cJSON_IsArray(messages)) return out;

    cJSON *msg;
    cJSON_ArrayForEach(msg, messages) {
        cJSON *role = cJSON_GetObjectItem(msg, "role");
        cJSON *content = cJSON_GetObjectItem(msg, "content");
        if (!role || !cJSON_IsString(role)) continue;

        /* Keep MiniMax reasoning and tool calls intact between tool turns. */
        if (provider_is_minimax() && strcmp(role->valuestring, "assistant") == 0 &&
            (cJSON_GetObjectItem(msg, "tool_calls") || cJSON_GetObjectItem(msg, "reasoning_content"))) {
            cJSON_AddItemToArray(out, cJSON_Duplicate(msg, 1));
            continue;
        }

        if (content && cJSON_IsString(content)) {
            cJSON *m = cJSON_CreateObject();
            cJSON_AddStringToObject(m, "role", role->valuestring);
            cJSON_AddStringToObject(m, "content", content->valuestring);
            cJSON_AddItemToArray(out, m);
            continue;
        }

        if (!content || !cJSON_IsArray(content)) continue;

        if (strcmp(role->valuestring, "assistant") == 0) {
            cJSON *m = cJSON_CreateObject();
            cJSON_AddStringToObject(m, "role", "assistant");

            /* collect text */
            char *text_buf = NULL;
            size_t off = 0;
            cJSON *block;
            cJSON *tool_calls = NULL;
            cJSON_ArrayForEach(block, content) {
                cJSON *btype = cJSON_GetObjectItem(block, "type");
                if (btype && cJSON_IsString(btype) && strcmp(btype->valuestring, "text") == 0) {
                    cJSON *text = cJSON_GetObjectItem(block, "text");
                    if (text && cJSON_IsString(text)) {
                        size_t tlen = strlen(text->valuestring);
                        char *tmp = realloc(text_buf, off + tlen + 1);
                        if (tmp) {
                            text_buf = tmp;
                            memcpy(text_buf + off, text->valuestring, tlen);
                            off += tlen;
                            text_buf[off] = '\0';
                        }
                    }
                } else if (btype && cJSON_IsString(btype) && strcmp(btype->valuestring, "tool_use") == 0) {
                    if (!tool_calls) tool_calls = cJSON_CreateArray();
                    cJSON *id = cJSON_GetObjectItem(block, "id");
                    cJSON *name = cJSON_GetObjectItem(block, "name");
                    cJSON *input = cJSON_GetObjectItem(block, "input");
                    if (!name || !cJSON_IsString(name)) continue;

                    cJSON *tc = cJSON_CreateObject();
                    if (id && cJSON_IsString(id)) {
                        cJSON_AddStringToObject(tc, "id", id->valuestring);
                    }
                    cJSON_AddStringToObject(tc, "type", "function");
                    cJSON *func = cJSON_CreateObject();
                    cJSON_AddStringToObject(func, "name", name->valuestring);
                    if (input) {
                        char *args = cJSON_PrintUnformatted(input);
                        if (args) {
                            cJSON_AddStringToObject(func, "arguments", args);
                            free(args);
                        }
                    }
                    cJSON_AddItemToObject(tc, "function", func);
                    /* Echo the Gemini 3.x thought_signature back, or the next
                       request with tools is rejected with a 400. */
                    cJSON *sig = cJSON_GetObjectItem(block, "thought_signature");
                    if (sig && cJSON_IsString(sig)) {
                        cJSON *extra = cJSON_CreateObject();
                        cJSON *ggl = cJSON_CreateObject();
                        cJSON_AddStringToObject(ggl, "thought_signature",
                                                sig->valuestring);
                        cJSON_AddItemToObject(extra, "google", ggl);
                        cJSON_AddItemToObject(tc, "extra_content", extra);
                    }
                    cJSON_AddItemToArray(tool_calls, tc);
                }
            }
            if (text_buf) {
                cJSON_AddStringToObject(m, "content", text_buf);
            } else {
                cJSON_AddStringToObject(m, "content", "");
            }
            if (tool_calls) {
                cJSON_AddItemToObject(m, "tool_calls", tool_calls);
            }
            cJSON_AddItemToArray(out, m);
            free(text_buf);
        } else if (strcmp(role->valuestring, "user") == 0) {
            /* tool_result blocks become role=tool */
            cJSON *block;
            bool has_user_text = false;
            char *text_buf = NULL;
            size_t off = 0;
            cJSON_ArrayForEach(block, content) {
                cJSON *btype = cJSON_GetObjectItem(block, "type");
                if (btype && cJSON_IsString(btype) && strcmp(btype->valuestring, "tool_result") == 0) {
                    cJSON *tool_id = cJSON_GetObjectItem(block, "tool_use_id");
                    cJSON *tcontent = cJSON_GetObjectItem(block, "content");
                    if (!tool_id || !cJSON_IsString(tool_id)) continue;
                    cJSON *tm = cJSON_CreateObject();
                    cJSON_AddStringToObject(tm, "role", "tool");
                    cJSON_AddStringToObject(tm, "tool_call_id", tool_id->valuestring);
                    if (tcontent && cJSON_IsString(tcontent)) {
                        cJSON_AddStringToObject(tm, "content", tcontent->valuestring);
                    } else {
                        cJSON_AddStringToObject(tm, "content", "");
                    }
                    cJSON_AddItemToArray(out, tm);
                } else if (btype && cJSON_IsString(btype) && strcmp(btype->valuestring, "text") == 0) {
                    cJSON *text = cJSON_GetObjectItem(block, "text");
                    if (text && cJSON_IsString(text)) {
                        size_t tlen = strlen(text->valuestring);
                        char *tmp = realloc(text_buf, off + tlen + 1);
                        if (tmp) {
                            text_buf = tmp;
                            memcpy(text_buf + off, text->valuestring, tlen);
                            off += tlen;
                            text_buf[off] = '\0';
                        }
                        has_user_text = true;
                    }
                }
            }
            if (has_user_text) {
                cJSON *um = cJSON_CreateObject();
                cJSON_AddStringToObject(um, "role", "user");
                cJSON_AddStringToObject(um, "content", text_buf);
                cJSON_AddItemToArray(out, um);
            }
            free(text_buf);
        }
    }

    return out;
}

/* ── Public: chat with tools (non-streaming) ──────────────────── */

void llm_response_free(llm_response_t *resp)
{
    cJSON_Delete(resp->assistant_message);
    resp->assistant_message = NULL;
    free(resp->text);
    resp->text = NULL;
    resp->text_len = 0;
    for (int i = 0; i < resp->call_count; i++) {
        free(resp->calls[i].input);
        resp->calls[i].input = NULL;
        free(resp->calls[i].thought_signature);
        resp->calls[i].thought_signature = NULL;
    }
    resp->call_count = 0;
    resp->tool_use = false;
}

/* tau-full instrumentation (log only): one machine-readable line per model
   call. All phase times are in ms from the request start (t_start, just before
   the connection is opened); -1 marks a phase that was not observed. Tokens
   come from the response `usage` object; reasoning_tokens is taken from
   completion_tokens_details when the provider reports it, else -1 (Gemini's
   OpenAI-compatible surface reports it only as total - prompt - completion). */
typedef struct {
    int prompt, completion, reasoning, total;
} llm_usage_t;

static void llm_usage_parse(cJSON *root, llm_usage_t *u)
{
    u->prompt = u->completion = u->reasoning = u->total = -1;
    cJSON *usage = root ? cJSON_GetObjectItem(root, "usage") : NULL;
    if (!usage) return;
    cJSON *v;
    if ((v = cJSON_GetObjectItem(usage, "prompt_tokens")) && cJSON_IsNumber(v)) u->prompt = v->valueint;
    else if ((v = cJSON_GetObjectItem(usage, "input_tokens")) && cJSON_IsNumber(v)) u->prompt = v->valueint;
    if ((v = cJSON_GetObjectItem(usage, "completion_tokens")) && cJSON_IsNumber(v)) u->completion = v->valueint;
    else if ((v = cJSON_GetObjectItem(usage, "output_tokens")) && cJSON_IsNumber(v)) u->completion = v->valueint;
    if ((v = cJSON_GetObjectItem(usage, "total_tokens")) && cJSON_IsNumber(v)) u->total = v->valueint;
    cJSON *d = cJSON_GetObjectItem(usage, "completion_tokens_details");
    if (d && (v = cJSON_GetObjectItem(d, "reasoning_tokens")) && cJSON_IsNumber(v)) u->reasoning = v->valueint;
}

static void llm_stats_log(int64_t t_entry, int64_t t_start, int64_t t_end_http,
                          const resp_buf_t *rb, unsigned up, unsigned down, int status,
                          const llm_usage_t *u)
{
    int64_t now = esp_timer_get_time();
#define REL(t) ((t) ? ((t) - t_start) / 1000 : (int64_t)-1)
    int64_t ttfb = rb->t_first_hdr ? REL(rb->t_first_hdr) : REL(rb->t_first_data);
    int64_t first_body = rb->t_first_data ? rb->t_first_data : rb->t_first_hdr;
    int64_t transfer = (first_body && rb->t_finish) ? (rb->t_finish - first_body) / 1000 : (int64_t)-1;
    ESP_LOGI(TAG, "LLM stats: call_ms=%" PRId64 " connect_ms=%" PRId64 " sent_ms=%" PRId64 " ttfb_ms=%" PRId64 " "
             "transfer_ms=%" PRId64 " build_ms=%" PRId64 " parse_ms=%" PRId64 " up_B=%u down_B=%u status=%d "
             "prompt_tokens=%d completion_tokens=%d reasoning_tokens=%d total_tokens=%d t_us=%" PRId64,
             (t_end_http - t_start) / 1000, REL(rb->t_connected), REL(rb->t_sent), ttfb,
             transfer, (t_start - t_entry) / 1000, (now - t_end_http) / 1000,
             up, down, status, u->prompt, u->completion, u->reasoning, u->total,
             t_start);
#undef REL
}

static esp_err_t llm_chat_tools_impl(const char *system_prompt,
                         cJSON *messages,
                         const char *tools_json,
                         llm_response_t *resp)
{
    memset(resp, 0, sizeof(*resp));
    const int64_t t_entry = esp_timer_get_time();
    llm_usage_t usage = { -1, -1, -1, -1 };

    if (s_api_key[0] == '\0') return ESP_ERR_INVALID_STATE;

    /* Build request body (non-streaming) */
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "model", s_model);
    if (provider_is_openai_compat()) {
        cJSON_AddNumberToObject(body, "max_completion_tokens", MIMI_LLM_MAX_TOKENS);
    } else {
        cJSON_AddNumberToObject(body, "max_tokens", MIMI_LLM_MAX_TOKENS);
    }
    /* Left unset, the request takes the provider default, which is 1.0 for the
       OpenAI models. Extraction is a sampled generation like any other, so the
       same conversation stored between 69 and 92 facts across runs, and a
       measured difference of that size swamps anything an experiment is trying
       to see. Pinning it makes a run repeatable. */
    if (s_temperature >= 0.0f) {
        cJSON_AddNumberToObject(body, "temperature", s_temperature);
    }

    if (provider_is_openai_compat()) {
        if (provider_is_minimax()) {
            cJSON_AddBoolToObject(body, "reasoning_split", true);
        }
        cJSON *openai_msgs = convert_messages_openai(system_prompt, messages);
        cJSON_AddItemToObject(body, "messages", openai_msgs);

        if (tools_json) {
            cJSON *tools = convert_tools_openai(tools_json);
            if (tools) {
                cJSON_AddItemToObject(body, "tools", tools);
                cJSON_AddStringToObject(body, "tool_choice", "auto");
            }
        }
    } else {
        cJSON_AddStringToObject(body, "system", system_prompt);

        /* Attach by reference: printing walks the caller's array, while
           deleting body frees only the reference node, so the caller keeps
           ownership without a deep copy of the whole history. */
        cJSON_AddItemReferenceToObject(body, "messages", messages);

        /* Add tools array if provided */
        if (tools_json) {
            cJSON *tools = cJSON_Parse(tools_json);
            if (tools) {
                cJSON_AddItemToObject(body, "tools", tools);
            }
        }
    }

    char *post_data = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!post_data) return ESP_ERR_NO_MEM;

    unsigned up_bytes = (unsigned)strlen(post_data);
    ESP_LOGI(TAG, "Calling LLM API with tools (provider: %s, model: %s, body: %d bytes)",
             s_provider, s_model, (int)up_bytes);
    llm_log_payload("LLM tools request", post_data);

    /* HTTP call */
    resp_buf_t rb;
    if (resp_buf_init(&rb, MIMI_LLM_STREAM_BUF_SIZE) != ESP_OK) {
        free(post_data);
        return ESP_ERR_NO_MEM;
    }

    resource_mark("json_serialized");
    int status = 0;
    int64_t t_start = esp_timer_get_time();
    esp_err_t err = llm_http_call(post_data, &rb, &status);
    const int64_t t_end_http = esp_timer_get_time();
    const unsigned down_bytes = (unsigned)rb.len;
    int64_t call_ms = (t_end_http - t_start) / 1000;
    resource_mark("http_completed");
    /* E2: one machine-readable line per LLM call for latency/byte decomposition */
    ESP_LOGI(TAG, "LLM call: %" PRId64 " ms, status %d, %u B up, %u B down",
             call_ms, status, up_bytes, (unsigned)rb.len);
    if (rb.t_connected && rb.t_first_hdr) {
        ESP_LOGI(TAG, "LLM phases: connect %" PRId64 " ms, ttfb %" PRId64 " ms, transfer %" PRId64 " ms",
                 (rb.t_connected - t_start) / 1000,
                 (rb.t_first_hdr - rb.t_connected) / 1000,
                 (rb.t_finish ? (rb.t_finish - rb.t_first_data) / 1000 : 0));
    }
    free(post_data);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP request failed: %s", esp_err_to_name(err));
        llm_log_payload("LLM tools partial response", rb.data);
        llm_stats_log(t_entry, t_start, t_end_http, &rb, up_bytes, down_bytes, status, &usage);
        resp_buf_free(&rb);
        return err;
    }

    llm_log_payload("LLM tools raw response", rb.data);

    if (status != 200) {
        ESP_LOGE(TAG, "API error %d: %.500s", status, rb.data ? rb.data : "");
        llm_stats_log(t_entry, t_start, t_end_http, &rb, up_bytes, down_bytes, status, &usage);
        resp_buf_free(&rb);
        return ESP_FAIL;
    }

    /* Parse full JSON response */
    cJSON *root = cJSON_Parse(rb.data);
    resp_buf_t rb_times = rb;   /* timestamps only; data freed below */
    resp_buf_free(&rb);

    if (!root) {
        ESP_LOGE(TAG, "Failed to parse API response JSON");
        llm_stats_log(t_entry, t_start, t_end_http, &rb_times, up_bytes, down_bytes, status, &usage);
        return ESP_FAIL;
    }
    llm_usage_parse(root, &usage);

    if (provider_is_openai_compat()) {
        cJSON *choices = cJSON_GetObjectItem(root, "choices");
        cJSON *choice0 = choices && cJSON_IsArray(choices) ? cJSON_GetArrayItem(choices, 0) : NULL;
        if (choice0) {
            cJSON *finish = cJSON_GetObjectItem(choice0, "finish_reason");
            if (finish && cJSON_IsString(finish)) {
                resp->tool_use = (strcmp(finish->valuestring, "tool_calls") == 0);
                resp->truncated = (strcmp(finish->valuestring, "length") == 0);
                if (resp->truncated) {
                    ESP_LOGW(TAG, "completion cut off by the output token cap (%d)", MIMI_LLM_MAX_TOKENS);
                }
            }

            cJSON *message = cJSON_GetObjectItem(choice0, "message");
            if (message) {
                cJSON *content = cJSON_GetObjectItem(message, "content");
                if (content && cJSON_IsString(content)) {
                    size_t tlen = strlen(content->valuestring);
                    resp->text = calloc(1, tlen + 1);
                    if (resp->text) {
                        memcpy(resp->text, content->valuestring, tlen);
                        resp->text_len = tlen;
                    }
                }

                cJSON *tool_calls = cJSON_GetObjectItem(message, "tool_calls");
                if (tool_calls && cJSON_IsArray(tool_calls)) {
                    cJSON *tc;
                    cJSON_ArrayForEach(tc, tool_calls) {
                        if (resp->call_count >= MIMI_MAX_TOOL_CALLS) break;
                        llm_tool_call_t *call = &resp->calls[resp->call_count];
                        cJSON *id = cJSON_GetObjectItem(tc, "id");
                        cJSON *func = cJSON_GetObjectItem(tc, "function");
                        if (id && cJSON_IsString(id)) {
                            strncpy(call->id, id->valuestring, sizeof(call->id) - 1);
                        }
                        if (func) {
                            cJSON *name = cJSON_GetObjectItem(func, "name");
                            cJSON *args = cJSON_GetObjectItem(func, "arguments");
                            if (name && cJSON_IsString(name)) {
                                strncpy(call->name, name->valuestring, sizeof(call->name) - 1);
                            }
                            if (args && cJSON_IsString(args)) {
                                call->input = strdup(args->valuestring);
                                if (call->input) {
                                    call->input_len = strlen(call->input);
                                }
                            }
                        }
                        /* Gemini 3.x returns a thought_signature that must be
                         * echoed back on the next request or tools break (400). */
                        cJSON *extra = cJSON_GetObjectItem(tc, "extra_content");
                        cJSON *ggl = extra ? cJSON_GetObjectItem(extra, "google") : NULL;
                        cJSON *sig = ggl ? cJSON_GetObjectItem(ggl, "thought_signature") : NULL;
                        if (sig && cJSON_IsString(sig)) {
                            call->thought_signature = strdup(sig->valuestring);
                        }
                        resp->call_count++;
                    }
                    if (resp->call_count > 0) {
                        resp->tool_use = true;
                    }
                }
                if (provider_is_minimax()) {
                    /* Only the parsed calls will acquire a matching tool result.
                     * Preserve the provider's reasoning and all other message fields. */
                    while (cJSON_IsArray(tool_calls) && cJSON_GetArrayItem(tool_calls, resp->call_count)) {
                        cJSON_DeleteItemFromArray(tool_calls, resp->call_count);
                    }
                    resp->assistant_message = cJSON_DetachItemViaPointer(choice0, message);
                }
            }
        }
    } else {
        /* stop_reason */
        cJSON *stop_reason = cJSON_GetObjectItem(root, "stop_reason");
        if (stop_reason && cJSON_IsString(stop_reason)) {
            resp->tool_use = (strcmp(stop_reason->valuestring, "tool_use") == 0);
        }

        /* Iterate content blocks */
        cJSON *content = cJSON_GetObjectItem(root, "content");
        if (content && cJSON_IsArray(content)) {
            /* Accumulate total text length first */
            size_t total_text = 0;
            cJSON *block;
            cJSON_ArrayForEach(block, content) {
                cJSON *btype = cJSON_GetObjectItem(block, "type");
                if (btype && strcmp(btype->valuestring, "text") == 0) {
                    cJSON *text = cJSON_GetObjectItem(block, "text");
                    if (text && cJSON_IsString(text)) {
                        total_text += strlen(text->valuestring);
                    }
                }
            }

            /* Allocate and copy text */
            if (total_text > 0) {
                resp->text = calloc(1, total_text + 1);
                if (resp->text) {
                    cJSON_ArrayForEach(block, content) {
                        cJSON *btype = cJSON_GetObjectItem(block, "type");
                        if (!btype || strcmp(btype->valuestring, "text") != 0) continue;
                        cJSON *text = cJSON_GetObjectItem(block, "text");
                        if (!text || !cJSON_IsString(text)) continue;
                        size_t tlen = strlen(text->valuestring);
                        memcpy(resp->text + resp->text_len, text->valuestring, tlen);
                        resp->text_len += tlen;
                    }
                    resp->text[resp->text_len] = '\0';
                }
            }

            /* Extract tool_use blocks */
            cJSON_ArrayForEach(block, content) {
                cJSON *btype = cJSON_GetObjectItem(block, "type");
                if (!btype || strcmp(btype->valuestring, "tool_use") != 0) continue;
                if (resp->call_count >= MIMI_MAX_TOOL_CALLS) break;

                llm_tool_call_t *call = &resp->calls[resp->call_count];

                cJSON *id = cJSON_GetObjectItem(block, "id");
                if (id && cJSON_IsString(id)) {
                    strncpy(call->id, id->valuestring, sizeof(call->id) - 1);
                }

                cJSON *name = cJSON_GetObjectItem(block, "name");
                if (name && cJSON_IsString(name)) {
                    strncpy(call->name, name->valuestring, sizeof(call->name) - 1);
                }

                cJSON *input = cJSON_GetObjectItem(block, "input");
                if (input) {
                    char *input_str = cJSON_PrintUnformatted(input);
                    if (input_str) {
                        call->input = input_str;
                        call->input_len = strlen(input_str);
                    }
                }

                resp->call_count++;
            }
        }
    }

    cJSON_Delete(root);
    llm_stats_log(t_entry, t_start, t_end_http, &rb_times, up_bytes, down_bytes, status, &usage);

    ESP_LOGI(TAG, "Response: %d bytes text, %d tool calls, stop=%s",
             (int)resp->text_len, resp->call_count,
             resp->tool_use ? "tool_use" : "end_turn");

    return ESP_OK;
}

/* ── NVS helpers ──────────────────────────────────────────────── */

esp_err_t llm_set_api_key(const char *api_key)
{
    nvs_handle_t nvs;
    ESP_ERROR_CHECK(nvs_open(MIMI_NVS_LLM, NVS_READWRITE, &nvs));
    ESP_ERROR_CHECK(nvs_set_str(nvs, MIMI_NVS_KEY_API_KEY, api_key));
    ESP_ERROR_CHECK(nvs_commit(nvs));
    nvs_close(nvs);

    safe_copy(s_api_key, sizeof(s_api_key), api_key);
    llm_proxy_close_connection();  /* auth header changed; rebuild on next call */
    ESP_LOGI(TAG, "API key saved");
    return ESP_OK;
}

esp_err_t llm_set_model(const char *model)
{
    nvs_handle_t nvs;
    ESP_ERROR_CHECK(nvs_open(MIMI_NVS_LLM, NVS_READWRITE, &nvs));
    ESP_ERROR_CHECK(nvs_set_str(nvs, MIMI_NVS_KEY_MODEL, model));
    ESP_ERROR_CHECK(nvs_commit(nvs));
    nvs_close(nvs);

    safe_copy(s_model, sizeof(s_model), model);
    s_model_configured = true;
    ESP_LOGI(TAG, "Model set to: %s", s_model);
    return ESP_OK;
}

esp_err_t llm_set_openai_url(const char *url)
{
    nvs_handle_t nvs;
    ESP_ERROR_CHECK(nvs_open(MIMI_NVS_LLM, NVS_READWRITE, &nvs));
    ESP_ERROR_CHECK(nvs_set_str(nvs, "oai_url", url));
    ESP_ERROR_CHECK(nvs_commit(nvs));
    nvs_close(nvs);
    safe_copy(s_oai_url, sizeof(s_oai_url), url);
    llm_proxy_close_connection();
    const char *h = strstr(url, "://"); h = h ? h + 3 : url;
    const char *slash = strchr(h, '/');
    if (slash) {
        size_t hl = slash - h;
        if (hl < sizeof(s_oai_host)) { memcpy(s_oai_host, h, hl); s_oai_host[hl] = 0; }
        safe_copy(s_oai_path, sizeof(s_oai_path), slash);
    }
    ESP_LOGI(TAG, "OpenAI base URL set: %s (host %s)", s_oai_url, s_oai_host);
    return ESP_OK;
}

esp_err_t llm_set_provider(const char *provider)
{
    nvs_handle_t nvs;
    ESP_ERROR_CHECK(nvs_open(MIMI_NVS_LLM, NVS_READWRITE, &nvs));
    ESP_ERROR_CHECK(nvs_set_str(nvs, MIMI_NVS_KEY_PROVIDER, provider));
    ESP_ERROR_CHECK(nvs_commit(nvs));
    nvs_close(nvs);

    bool was_minimax = provider_is_minimax();
    safe_copy(s_provider, sizeof(s_provider), provider);
    if (!s_model_configured && (provider_is_minimax() || was_minimax)) {
        safe_copy(s_model, sizeof(s_model), provider_is_minimax()
                  ? MIMI_MINIMAX_DEFAULT_MODEL : MIMI_LLM_DEFAULT_MODEL);
    }
    llm_proxy_close_connection();  /* endpoint + auth scheme changed; rebuild */
    ESP_LOGI(TAG, "Provider set to: %s", s_provider);
    return ESP_OK;
}

esp_err_t llm_set_minimax_region(const char *region)
{
    nvs_handle_t nvs;
    ESP_ERROR_CHECK(nvs_open(MIMI_NVS_LLM, NVS_READWRITE, &nvs));
    ESP_ERROR_CHECK(nvs_set_str(nvs, MIMI_NVS_KEY_MINIMAX_REGION, region));
    ESP_ERROR_CHECK(nvs_commit(nvs));
    nvs_close(nvs);

    safe_copy(s_minimax_region, sizeof(s_minimax_region), region);
    llm_proxy_close_connection();
    ESP_LOGI(TAG, "MiniMax region set to: %s", s_minimax_region);
    return ESP_OK;
}

esp_err_t llm_chat_tools(const char *system_prompt,
                         cJSON *messages,
                         const char *tools_json,
                         llm_response_t *resp)
{
 resource_begin("llm_json_tls_response");
 esp_err_t e=llm_chat_tools_impl(system_prompt,messages,tools_json,resp);
 resource_end(e);return e;
}
