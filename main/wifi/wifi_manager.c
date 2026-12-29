#include "wifi_manager.h"
#include "mimi_config.h"

#include <string.h>
#include <stdlib.h>
#include <stdatomic.h>
#include "esp_timer.h"
#include <inttypes.h>
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "nvs.h"

static const char *TAG = "wifi";

static EventGroupHandle_t s_wifi_event_group;
static esp_timer_handle_t s_retry_timer;
ESP_EVENT_DEFINE_BASE(MIMI_WIFI_RETRY);
static uint32_t s_retry_ms = MIMI_WIFI_RETRY_BASE_MS;
static char s_ip_str[16] = "0.0.0.0";
static atomic_bool s_reconnect_enabled;

static const char *wifi_reason_to_str(wifi_err_reason_t reason)
{
    switch (reason) {
    case WIFI_REASON_AUTH_EXPIRE: return "AUTH_EXPIRE";
    case WIFI_REASON_AUTH_FAIL: return "AUTH_FAIL";
    case WIFI_REASON_ASSOC_EXPIRE: return "ASSOC_EXPIRE";
    case WIFI_REASON_ASSOC_FAIL: return "ASSOC_FAIL";
    case WIFI_REASON_HANDSHAKE_TIMEOUT: return "HANDSHAKE_TIMEOUT";
    case WIFI_REASON_NO_AP_FOUND: return "NO_AP_FOUND";
    case WIFI_REASON_BEACON_TIMEOUT: return "BEACON_TIMEOUT";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT: return "4WAY_HANDSHAKE_TIMEOUT";
    case WIFI_REASON_MIC_FAILURE: return "MIC_FAILURE";
    case WIFI_REASON_CONNECTION_FAIL: return "CONNECTION_FAIL";
    default: return "UNKNOWN";
    }
}

/* Keep STA operations serialized on the default event loop. The timer only
 * posts work and never blocks the timer task or calls the Wi-Fi driver. */
static void retry_timer(void *arg)
{
    if (s_reconnect_enabled && esp_event_post(MIMI_WIFI_RETRY, 0, NULL, 0, 0) != ESP_OK) {
        esp_timer_start_once(s_retry_timer, 1000000);
    }
}

static void schedule_retry(void)
{
    if (!s_reconnect_enabled || esp_timer_is_active(s_retry_timer)) return;
    ESP_LOGW(TAG, "Retrying WiFi in %" PRIu32 "ms", s_retry_ms);
    esp_err_t err = esp_timer_start_once(s_retry_timer, (uint64_t)s_retry_ms * 1000);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "WiFi retry timer: %s", esp_err_to_name(err));
        return;
    }
    if (s_retry_ms < MIMI_WIFI_RETRY_MAX_MS) {
        s_retry_ms *= 2;
        if (s_retry_ms > MIMI_WIFI_RETRY_MAX_MS) s_retry_ms = MIMI_WIFI_RETRY_MAX_MS;
    }
}

static void event_handler(void *arg, esp_event_base_t event_base,
                          int32_t event_id, void *event_data)
{
    if ((event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) ||
        event_base == MIMI_WIFI_RETRY) {
        if (s_reconnect_enabled && !wifi_manager_is_connected() &&
            esp_wifi_connect() != ESP_OK) schedule_retry();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)event_data;
        if (disc) {
            ESP_LOGW(TAG, "Disconnected (reason=%d:%s)", disc->reason, wifi_reason_to_str(disc->reason));
        }
        schedule_retry();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "Connected! IP: %s", s_ip_str);
        s_retry_ms = MIMI_WIFI_RETRY_BASE_MS;
        esp_timer_stop(s_retry_timer);

        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

esp_err_t wifi_manager_init(void)
{
    s_wifi_event_group = xEventGroupCreate();
    if (!s_wifi_event_group) return ESP_ERR_NO_MEM;
    const esp_timer_create_args_t timer = {.callback = retry_timer, .name = "wifi_retry"};
    ESP_ERROR_CHECK(esp_timer_create(&timer, &s_retry_timer));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        MIMI_WIFI_RETRY, 0, &event_handler, NULL, NULL));

    ESP_ERROR_CHECK(esp_netif_init());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    /* App NVS owns STA credentials. Keep the per-boot setup AP in RAM. */
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL, NULL));

    ESP_LOGI(TAG, "WiFi manager initialized");
    return ESP_OK;
}

esp_err_t wifi_manager_start(void)
{
    wifi_config_t wifi_cfg = {0};
    bool found = false;

    /* NVS overrides take highest priority (set via CLI) */
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(MIMI_NVS_WIFI, NVS_READONLY, &nvs);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) return err;
    if (err == ESP_OK) {
        char ssid[sizeof(wifi_cfg.sta.ssid) + 1] = {0};
        char pass[sizeof(wifi_cfg.sta.password) + 1] = {0};
        size_t len = sizeof(ssid);
        err = nvs_get_str(nvs, MIMI_NVS_KEY_SSID, ssid, &len);
        if (err == ESP_OK && ssid[0]) {
            len = sizeof(pass);
            err = nvs_get_str(nvs, MIMI_NVS_KEY_PASS, pass, &len);
            memcpy(wifi_cfg.sta.ssid, ssid, sizeof(wifi_cfg.sta.ssid));
            memcpy(wifi_cfg.sta.password, pass, sizeof(wifi_cfg.sta.password));
            found = true;
        }
        nvs_close(nvs);
        if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) return err;
    }

    /* Fall back to build-time secrets */
    if (!found) {
        if (MIMI_SECRET_WIFI_SSID[0] != '\0') {
            if (strlen(MIMI_SECRET_WIFI_SSID) > sizeof(wifi_cfg.sta.ssid) ||
                strlen(MIMI_SECRET_WIFI_PASS) > sizeof(wifi_cfg.sta.password)) {
                return ESP_ERR_INVALID_ARG;
            }
            memcpy(wifi_cfg.sta.ssid, MIMI_SECRET_WIFI_SSID, strlen(MIMI_SECRET_WIFI_SSID));
            memcpy(wifi_cfg.sta.password, MIMI_SECRET_WIFI_PASS, strlen(MIMI_SECRET_WIFI_PASS));
            found = true;
        }
    }

    if (!found) {
        ESP_LOGW(TAG, "No WiFi credentials. Use CLI: set_wifi <SSID> <PASS>");
        return ESP_ERR_NOT_FOUND;
    }

    s_reconnect_enabled = true;
    ESP_LOGI(TAG, "Connecting to configured network");

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    return ESP_OK;
}

esp_err_t wifi_manager_wait_connected(uint32_t timeout_ms)
{
    TickType_t ticks = (timeout_ms == UINT32_MAX) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    EventBits_t bits = xEventGroupWaitBits(
        s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
        pdFALSE, pdFALSE, ticks);

    if (bits & WIFI_CONNECTED_BIT) {
        return ESP_OK;
    }
    return ESP_ERR_TIMEOUT;
}

bool wifi_manager_is_connected(void)
{
    return (xEventGroupGetBits(s_wifi_event_group) & WIFI_CONNECTED_BIT) != 0;
}

const char *wifi_manager_get_ip(void)
{
    return wifi_manager_is_connected() ? s_ip_str : "0.0.0.0";
}

esp_err_t wifi_manager_set_credentials(const char *ssid, const char *password)
{
    if (!ssid || !*ssid || !password || strlen(ssid) > 32 || strlen(password) > 64)
        return ESP_ERR_INVALID_ARG;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(MIMI_NVS_WIFI, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    err = nvs_set_str(nvs, MIMI_NVS_KEY_SSID, ssid);
    if (err == ESP_OK) err = nvs_set_str(nvs, MIMI_NVS_KEY_PASS, password);
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

EventGroupHandle_t wifi_manager_get_event_group(void)
{
    return s_wifi_event_group;
}

void wifi_manager_scan_and_print(void)
{
    wifi_scan_config_t scan_cfg = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = true,
    };

    ESP_LOGI(TAG, "Scanning nearby APs...");

    /* A manual survey must not tear down the active connection. If the
     * driver is still connecting, report busy and leave recovery alone. */
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Scan failed: %s", esp_err_to_name(err));
        return;
    }

    uint16_t ap_count = 0;
    esp_wifi_scan_get_ap_num(&ap_count);
    if (ap_count == 0) {
        ESP_LOGW(TAG, "No APs found");
        return;
    }

    wifi_ap_record_t *ap_list = calloc(ap_count, sizeof(wifi_ap_record_t));
    if (!ap_list) {
        ESP_LOGE(TAG, "Out of memory for AP list");
        return;
    }

    uint16_t ap_max = ap_count;
    if (esp_wifi_scan_get_ap_records(&ap_max, ap_list) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get AP records");
        free(ap_list);
        return;
    }

    ESP_LOGI(TAG, "Found %u APs:", ap_max);
    for (uint16_t i = 0; i < ap_max; i++) {
        const wifi_ap_record_t *ap = &ap_list[i];
        ESP_LOGI(TAG, "  [%u] SSID=%s RSSI=%d CH=%d Auth=%d",
                 i + 1, (const char *)ap->ssid, ap->rssi, ap->primary, ap->authmode);
    }

    free(ap_list);
}

bool wifi_manager_has_credentials(void)
{
    /* Check NVS first */
    nvs_handle_t nvs;
    if (nvs_open(MIMI_NVS_WIFI, NVS_READONLY, &nvs) == ESP_OK) {
        char ssid[33] = {0};
        size_t len = sizeof(ssid);
        esp_err_t err = nvs_get_str(nvs, MIMI_NVS_KEY_SSID, ssid, &len);
        nvs_close(nvs);
        if (err == ESP_OK && ssid[0] != '\0') return true;
    }

    /* Fall back to build-time secrets */
    if (MIMI_SECRET_WIFI_SSID[0] != '\0') return true;

    return false;
}

esp_err_t wifi_manager_stop(void)
{
    s_reconnect_enabled = false;
    esp_wifi_disconnect();
    esp_wifi_stop();
    esp_timer_stop(s_retry_timer);
    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
    ESP_LOGI(TAG, "WiFi stopped");
    return ESP_OK;
}

void wifi_manager_set_reconnect_enabled(bool enabled)
{
    s_reconnect_enabled = enabled;
    if (!enabled) {
        esp_timer_stop(s_retry_timer);
    }
}
