#pragma once
#include "endpoint.h"
#include "nvs.h"

#define LLM_KEY_ROUTE "key_route"
#define LLM_OAI_URL "oai_url"

// The single key slot belongs to one endpoint. Keep an existing unbound
// installation working until its first route change, then pin the old key.
static inline esp_err_t llm_saved_route(nvs_handle_t h, char route[160])
{
    char provider[16];
    size_t n = sizeof(provider);
    esp_err_t err = nvs_get_str(h, MIMI_NVS_KEY_PROVIDER, provider, &n);
    const char *name = err == ESP_ERR_NVS_NOT_FOUND ? MIMI_SECRET_MODEL_PROVIDER : provider;
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) return err;
    if (!*name) name = MIMI_LLM_PROVIDER_DEFAULT;
    if (strcmp(name, "openai")) {
        snprintf(route, 160, "%s", llm_valid_provider(name) ? name : "invalid");
        return ESP_OK;
    }
    char url[160];
    n = sizeof(url);
    err = nvs_get_str(h, LLM_OAI_URL, url, &n);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) return err;
    llm_endpoint_t ep;
    const char *raw = err == ESP_OK && *url ? url : MIMI_OPENAI_API_URL;
    snprintf(route, 160, "%s", llm_parse_endpoint(raw, &ep) ? ep.url : "invalid");
    return ESP_OK;
}

static inline esp_err_t llm_pin_old_key(nvs_handle_t h)
{
    char route[160];
    size_t n = sizeof(route);
    esp_err_t err = nvs_get_str(h, LLM_KEY_ROUTE, route, &n);
    if (err != ESP_ERR_NVS_NOT_FOUND) return err;
    err = llm_saved_route(h, route);
    if (err == ESP_OK) err = nvs_set_str(h, LLM_KEY_ROUTE, route);
    if (err == ESP_OK) err = nvs_commit(h);
    return err;
}

static inline esp_err_t llm_store_key(nvs_handle_t h, const char *key)
{
    char route[160];
    esp_err_t err = llm_saved_route(h, route);
    if (err != ESP_OK) return err;
    if (!strcmp(route, "invalid")) return ESP_ERR_INVALID_ARG;
    // Failed or interrupted updates must not bind the previous key to a new host.
    err = nvs_set_str(h, LLM_KEY_ROUTE, "pending");
    if (err == ESP_OK) err = nvs_commit(h);
    if (err == ESP_OK) err = nvs_set_str(h, MIMI_NVS_KEY_API_KEY, key);
    if (err == ESP_OK) err = nvs_commit(h);
    if (err == ESP_OK) err = nvs_set_str(h, LLM_KEY_ROUTE, route);
    if (err == ESP_OK) err = nvs_commit(h);
    return err;
}
