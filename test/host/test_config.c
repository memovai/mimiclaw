#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "esp_err.h"

#define ESP_ERR_NVS_NOT_FOUND 0x1102
#define NVS_READONLY 0
#define NVS_READWRITE 1
#define MIMI_SECRET_WIFI_PASS "build-secret"
#define MIMI_SECRET_MODEL "build-model"
typedef const char *nvs_handle_t;
static int writes, erases;
static esp_err_t commit_result;
static int nvs_open(const char *ns, int mode, nvs_handle_t *h)
{
    (void)mode;
    *h = ns;
    return ESP_OK;
}
static int nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len)
{
    (void)h;
    assert(strcmp(key, "password") && strcmp(key, "api_key") && strcmp(key, "app_secret")
           && strcmp(key, "bot_token") && strcmp(key, "tavily_key"));
    if (strcmp(key, "ssid")) return ESP_ERR_NVS_NOT_FOUND;
    assert(*len > 4);
    strcpy(out, "home");
    return ESP_OK;
}
static int nvs_set_str(nvs_handle_t h, const char *key, const char *v)
{
    assert(!strcmp(h, "wifi_config") && !strcmp(key, "password"));
    assert(!strcmp(v, " pass "));
    writes++;
    return ESP_OK;
}
static int nvs_get_u16(nvs_handle_t h, const char *key, uint16_t *out)
{
    assert(!strcmp(h, "proxy_config") && !strcmp(key, "port"));
    *out = 7890;
    return ESP_OK;
}
static int nvs_set_u16(nvs_handle_t h, const char *key, uint16_t v)
{
    assert(!strcmp(h, "proxy_config") && !strcmp(key, "port") && v == 65535);
    writes++;
    return ESP_OK;
}
static int nvs_erase_key(nvs_handle_t h, const char *key)
{
    assert(!strcmp(h, "tg_config") && !strcmp(key, "bot_token"));
    erases++;
    return ESP_OK;
}
#define nvs_commit(h) commit_result
#define nvs_close(h) ((void)0)
#include "onboard/config_fields.c"
#define APPLY(s) onboard_apply_config(s, sizeof(s)-1)

int main(void)
{
    cJSON *obj = onboard_public_config();
    assert(obj && cJSON_GetArraySize(obj) == 8);
    assert(!strcmp(cJSON_GetObjectItem(obj, "ssid")->valuestring, "home"));
    assert(!strcmp(cJSON_GetObjectItem(obj, "model")->valuestring, "build-model"));
    assert(!strcmp(cJSON_GetObjectItem(obj, "proxy_port")->valuestring, "7890"));
    assert(!strcmp(cJSON_GetObjectItem(obj, "openai_host")->valuestring, "api.openai.com"));
    assert(!cJSON_GetObjectItem(obj, "oai_url"));
    const char *secrets[] = {"password","api_key","tg_token","feishu_app_secret","search_key","tavily_key"};
    for (size_t i = 0; i < 6; ++i) assert(!cJSON_GetObjectItem(obj, secrets[i]));
    cJSON_Delete(obj);
    assert(APPLY("{\"password\":\" pass \",\"proxy_port\":\"65536\"}") == ESP_ERR_INVALID_ARG);
    assert(APPLY("{\"model\":\"a\",\"model\":\"b\"}") == ESP_ERR_INVALID_ARG);
    assert(APPLY("{\"password\":\"\",\"api_key\":\"\"}") == ESP_ERR_INVALID_ARG);
    assert(APPLY("{\"unexpected\":\"name\"}") == ESP_ERR_INVALID_ARG);
    assert(APPLY("{\"model\":{}}") == ESP_ERR_INVALID_ARG);
    assert(APPLY("{\"model\":1}") == ESP_ERR_INVALID_ARG);
    assert(APPLY("{\"model\":\"ok\"} extra") == ESP_ERR_INVALID_ARG);
    assert(APPLY("{\"model\":\"A\\u0000B\"}") == ESP_ERR_INVALID_ARG);
    assert(APPLY("{\"oai_url\":\"https://example.test/v1\"}") == ESP_ERR_INVALID_ARG);
    assert(APPLY("{\"provider\":\"openai\",\"oai_url\":\"http://example.test\"}") == ESP_ERR_INVALID_ARG);
    assert(!writes && !erases);
    assert(APPLY("{\"password\":\" pass \",\"api_key\":\"\",\"tg_token\":null,\"proxy_port\":\"65535\"}") == ESP_OK);
    assert(writes == 2 && erases == 1);
    commit_result = ESP_FAIL;
    assert(APPLY("{\"tg_token\":null}") == ESP_FAIL);
    puts("Portal public config, preflight validation, preserve and explicit reset: PASS");
}
