#include "config_fields.h"
#include "mimi_config.h"
#include "nvs.h"
#include "llm/key_store.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Limits are payload bytes, excluding the consuming module's terminating NUL.
 * Write-only fields never need a default value in this module. */
typedef struct {
    const char *name, *ns, *key;
    size_t limit;
    const char *public_default;
} field_t;

static const field_t fields[] = {
    {"ssid", MIMI_NVS_WIFI, MIMI_NVS_KEY_SSID, 31, MIMI_SECRET_WIFI_SSID},
    {"password", MIMI_NVS_WIFI, MIMI_NVS_KEY_PASS, 63, NULL},
    {"model", MIMI_NVS_LLM, MIMI_NVS_KEY_MODEL, 63, MIMI_SECRET_MODEL},
    {"provider", MIMI_NVS_LLM, MIMI_NVS_KEY_PROVIDER, 15, MIMI_SECRET_MODEL_PROVIDER},
    {"oai_url", MIMI_NVS_LLM, LLM_OAI_URL, 159, NULL},
    /* Write the key after selecting its destination. */
    {"api_key", MIMI_NVS_LLM, MIMI_NVS_KEY_API_KEY, 319, NULL},
    {"tg_token", MIMI_NVS_TG, MIMI_NVS_KEY_TG_TOKEN, 127, NULL},
    {"feishu_app_id", MIMI_NVS_FEISHU, MIMI_NVS_KEY_FEISHU_APP_ID, 63, MIMI_SECRET_FEISHU_APP_ID},
    {"feishu_app_secret", MIMI_NVS_FEISHU, MIMI_NVS_KEY_FEISHU_APP_SECRET, 127, NULL},
    {"proxy_host", MIMI_NVS_PROXY, MIMI_NVS_KEY_PROXY_HOST, 63, MIMI_SECRET_PROXY_HOST},
    {"proxy_port", MIMI_NVS_PROXY, MIMI_NVS_KEY_PROXY_PORT, 5, MIMI_SECRET_PROXY_PORT},
    {"proxy_type", MIMI_NVS_PROXY, MIMI_NVS_KEY_PROXY_TYPE, 7, MIMI_SECRET_PROXY_TYPE},
    {"search_key", MIMI_NVS_SEARCH, MIMI_NVS_KEY_API_KEY, 127, NULL},
    {"tavily_key", MIMI_NVS_SEARCH, MIMI_NVS_KEY_TAVILY_KEY, 127, NULL},
};
#define FIELD_COUNT (sizeof(fields) / sizeof(fields[0]))

cJSON *onboard_public_config(void)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;
    for (size_t i = 0; i < FIELD_COUNT; ++i) {
        const field_t *f = &fields[i];
        if (!f->public_default) continue;
        char value[64] = {0};
        nvs_handle_t h;
        esp_err_t err = nvs_open(f->ns, NVS_READONLY, &h);
        if (err == ESP_OK) {
            if (!strcmp(f->name, "proxy_port")) {
                uint16_t port;
                err = nvs_get_u16(h, f->key, &port);
                if (err == ESP_OK) snprintf(value, sizeof(value), "%u", (unsigned)port);
            } else {
                size_t len = sizeof(value);
                err = nvs_get_str(h, f->key, value, &len);
            }
            nvs_close(h);
        }
        if ((err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) ||
            !cJSON_AddStringToObject(root, f->name, err == ESP_OK ? value : f->public_default)) {
            cJSON_Delete(root);
            return NULL;
        }
    }
    // Show the destination, without returning a private gateway path.
    char address[160] = MIMI_OPENAI_API_URL;
    nvs_handle_t h;
    esp_err_t err = nvs_open(MIMI_NVS_LLM, NVS_READONLY, &h);
    if (err == ESP_OK) {
        size_t n = sizeof(address);
        err = nvs_get_str(h, LLM_OAI_URL, address, &n);
        nvs_close(h);
    }
    llm_endpoint_t ep;
    const char *url = err == ESP_ERR_NVS_NOT_FOUND ? MIMI_OPENAI_API_URL : address;
    const char *host = (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) &&
        llm_parse_endpoint(url, &ep) ? ep.authority : "invalid";
    if (!cJSON_AddStringToObject(root, "openai_host", host)) {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

static bool valid_value(const field_t *f, const cJSON *item)
{
    if (cJSON_IsNull(item)) return true; /* explicit reset */
    if (!cJSON_IsString(item)) return false;
    const char *s = item->valuestring;
    if (!*s) return true; /* no change */
    if (strlen(s) > f->limit || strpbrk(s, "\r\n")) return false;
    if (!strcmp(f->name, "proxy_port"))
        return strspn(s, "0123456789") == strlen(s) && strtoul(s, NULL, 10) > 0 &&
               strtoul(s, NULL, 10) <= UINT16_MAX;
    if (!strcmp(f->name, "proxy_type")) return !strcmp(s, "http") || !strcmp(s, "socks5");
    if (!strcmp(f->name, "provider"))
        return llm_valid_provider(s);
    if (!strcmp(f->name, "oai_url")) {
        llm_endpoint_t ep;
        return llm_parse_endpoint(s, &ep);
    }
    if (!strcmp(f->name, "model") || !strcmp(f->name, "api_key"))
        return llm_valid_field(s, f->limit + 1);
    return true;
}

static esp_err_t write_field(const field_t *f, const cJSON *item)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(f->ns, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    if (!strcmp(f->name, "provider") || !strcmp(f->name, "oai_url")) {
        err = llm_pin_old_key(h);
        if (err != ESP_OK) { nvs_close(h); return err; }
    }
    if (cJSON_IsNull(item)) {
        err = nvs_erase_key(h, f->key);
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    } else if (!strcmp(f->name, "api_key")) {
        err = llm_store_key(h, item->valuestring);
    } else if (!strcmp(f->name, "proxy_port")) {
        err = nvs_set_u16(h, f->key, (uint16_t)strtoul(item->valuestring, NULL, 10));
    } else {
        err = nvs_set_str(h, f->key, item->valuestring);
    }
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

/* Reject nested structures before recursive parsing on the HTTP task stack.
 * cJSON decodes escaped NUL into C strings, which could silently truncate fields. */
static bool flat_object(const char *body, size_t len)
{
    bool quoted = false, opened = false;
    for (size_t i = 0; i < len; ++i) {
        char c = body[i];
        if (quoted && c == '\\') {
            if (++i >= len || (len - i >= 5 && !memcmp(body + i, "u0000", 5))) return false;
        } else if (c == '"') quoted = !quoted;
        else if (!quoted && (c == '[' || c == '{')) {
            if (opened || c == '[') return false;
            opened = true;
        }
    }
    return opened && !quoted;
}

esp_err_t onboard_apply_config(const char *body, size_t len)
{
    if (!body || !len || memchr(body, 0, len) || !flat_object(body, len))
        return ESP_ERR_INVALID_ARG;
    cJSON *root = cJSON_ParseWithOpts(body, NULL, true);
    esp_err_t result = ESP_ERR_INVALID_ARG;
    const cJSON *values[FIELD_COUNT] = {0};
    if (!cJSON_IsObject(root)) goto done;
    const cJSON *item;
    cJSON_ArrayForEach(item, root) {
        size_t i = 0;
        while (i < FIELD_COUNT && strcmp(fields[i].name, item->string)) ++i;
        if (i == FIELD_COUNT || values[i] || !valid_value(&fields[i], item)) goto done;
        values[i] = item;
    }
    const cJSON *url = cJSON_GetObjectItemCaseSensitive(root, "oai_url");
    const cJSON *provider = cJSON_GetObjectItemCaseSensitive(root, "provider");
    if (cJSON_IsString(url) && *url->valuestring &&
        (!cJSON_IsString(provider) || strcmp(provider->valuestring, "openai"))) goto done;
    /* Validate the entire request before touching any NVS namespace. */
    for (size_t i = 0; i < FIELD_COUNT; ++i) {
        item = values[i];
        if (!item || (cJSON_IsString(item) && !item->valuestring[0])) continue;
        result = write_field(&fields[i], item);
        if (result != ESP_OK) break;
    }
done:
    cJSON_Delete(root);
    return result;
}
