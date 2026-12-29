/* Exercise the actual retry handler with deterministic driver and timer events. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "esp_err.h"
#define MIMI_WIFI_RETRY_BASE_MS 1000
#define MIMI_WIFI_RETRY_MAX_MS 30000
#define MIMI_SECRET_WIFI_SSID ""
#define MIMI_SECRET_WIFI_PASS ""
#define MIMI_NVS_KEY_SSID "ssid"
#define MIMI_NVS_KEY_PASS "pass"
#define ESP_ERROR_CHECK(x) assert((x) == ESP_OK)
#define ESP_ERR_NVS_NOT_FOUND 55
#define ESP_ERR_TIMEOUT 56
#define ESP_EVENT_DEFINE_BASE(name) static int name = 3
#define BIT0 1
#define BIT1 2
#define portMAX_DELAY UINT32_MAX
#define pdMS_TO_TICKS(v) (v)
#define IPSTR "%d.%d.%d.%d"
#define IP2STR(ip) 10,0,0,42
typedef int esp_event_base_t, EventGroupHandle_t, esp_timer_handle_t, nvs_handle_t;
typedef unsigned EventBits_t, TickType_t;
typedef int wifi_err_reason_t, wifi_init_config_t, ip_event_got_ip_t;
typedef struct {int reason;} wifi_event_sta_disconnected_t;
typedef struct {struct {char ssid[32], password[64];} sta;} wifi_config_t;
typedef struct {char *ssid, *bssid; int channel; bool show_hidden;} wifi_scan_config_t;
typedef int wifi_ap_record_t;
typedef struct { void (*callback)(void *); const char *name; } esp_timer_create_args_t;
enum {WIFI_EVENT=1, IP_EVENT, WIFI_EVENT_STA_START, WIFI_EVENT_STA_DISCONNECTED,
      IP_EVENT_STA_GOT_IP, WIFI_REASON_AUTH_EXPIRE, WIFI_REASON_AUTH_FAIL,
      WIFI_REASON_ASSOC_EXPIRE, WIFI_REASON_ASSOC_FAIL, WIFI_REASON_HANDSHAKE_TIMEOUT,
      WIFI_REASON_NO_AP_FOUND, WIFI_REASON_BEACON_TIMEOUT, WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT,
      WIFI_REASON_MIC_FAILURE, WIFI_REASON_CONNECTION_FAIL};
static unsigned bits, attempts, delay_us;
static bool post_failed, connect_failed;
static const char *mock_ssid;
#define xEventGroupCreate() 1
#define xEventGroupSetBits(g,v) (bits |= (v))
#define xEventGroupClearBits(g,v) (bits &= ~(v))
#define xEventGroupWaitBits(...) bits
#define xEventGroupGetBits(g) bits
#define esp_timer_create(...) ESP_OK
#define esp_timer_is_active(t) (delay_us != 0)
#define esp_timer_start_once(t,us) (delay_us=(us), ESP_OK)
#define esp_timer_stop(t) (delay_us=0)
#define esp_event_post(...) (post_failed ? ESP_FAIL : ESP_OK)
#define esp_event_handler_instance_register(...) ESP_OK
#define esp_netif_init() ESP_OK
#define esp_netif_create_default_wifi_sta() ((void)0)
#define WIFI_INIT_CONFIG_DEFAULT() 0
#define esp_wifi_init(c) ESP_OK
#define esp_wifi_set_storage(c) ESP_OK
#define esp_wifi_set_mode(...) ESP_OK
#define esp_wifi_set_config(...) ESP_OK
#define esp_wifi_start() ESP_OK
#define esp_wifi_stop() ((void)0)
#define esp_wifi_connect() (++attempts, connect_failed ? ESP_FAIL : ESP_OK)
#define esp_wifi_disconnect() ((void)0)
#define esp_wifi_scan_start(...) ESP_FAIL
#define esp_wifi_scan_get_ap_num(...) ((void)0)
#define esp_wifi_scan_get_ap_records(...) ESP_FAIL
#define nvs_open(...) ESP_OK
#define nvs_get_str(h,k,d,n) (!mock_ssid ? ESP_ERR_NVS_NOT_FOUND : (strcpy(d,strcmp(k,"ssid") ? "" : mock_ssid), ESP_OK))
#define nvs_set_str(...) ESP_OK
#define nvs_close(h) ((void)0)
static esp_err_t commit_result = ESP_OK;
#define nvs_commit(h) commit_result
#include "wifi/wifi_manager.c"

static void fire(void)
{
    assert(delay_us);
    delay_us = 0;
    retry_timer(NULL);
    if (!post_failed) event_handler(NULL, MIMI_WIFI_RETRY, 0, NULL);
}

int main(void)
{
    assert(wifi_manager_init() == ESP_OK);
    assert(wifi_manager_set_credentials("", "") == ESP_ERR_INVALID_ARG);
    assert(wifi_manager_set_credentials("123456789012345678901234567890123", "") == ESP_ERR_INVALID_ARG);
    commit_result = ESP_FAIL;
    assert(wifi_manager_set_credentials("home", "password") == ESP_FAIL);
    commit_result = ESP_OK;
    assert(wifi_manager_set_credentials("home", "password") == ESP_OK);
    assert(wifi_manager_start() == ESP_ERR_NOT_FOUND);
    mock_ssid = "";
    assert(wifi_manager_start() == ESP_ERR_NOT_FOUND);
    mock_ssid = "12345678901234567890123456789012";
    assert(wifi_manager_start() == ESP_OK);
    event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_START, NULL);
    assert(attempts == 1);
    for (int i = 0; i < 40; ++i) {
        event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, NULL);
        assert(delay_us == (i < 5 ? 1000000u << i : 30000000u));
        fire();
    }
    assert(attempts == 41);
    event_handler(NULL, IP_EVENT, IP_EVENT_STA_GOT_IP, NULL);
    assert(wifi_manager_is_connected() && !strcmp(wifi_manager_get_ip(), "10.0.0.42"));
    event_handler(NULL, MIMI_WIFI_RETRY, 0, NULL);
    assert(attempts == 41);
    event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, NULL);
    assert(!wifi_manager_is_connected() && delay_us == 1000000);
    assert(!strcmp(wifi_manager_get_ip(), "0.0.0.0"));
    post_failed = true;
    fire();
    assert(delay_us == 1000000 && attempts == 41);
    post_failed = false;
    connect_failed = true;
    fire();
    assert(delay_us == 2000000 && attempts == 42);
    wifi_manager_stop();
    event_handler(NULL, MIMI_WIFI_RETRY, 0, NULL);
    assert(!delay_us && attempts == 42);
    puts("Wi-Fi startup, capped retries, event congestion, disconnect and stop: PASS");
}
