#include "clock_service.h"
#include "mimi_config.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include <stdlib.h>

void clock_service_init(void)
{
    setenv("TZ", MIMI_TIMEZONE, 1);
    tzset();
}

void clock_service_start(void)
{
    /* Start once after first IP. Never block boot waiting for UDP or DNS. */
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    config.wait_for_sync = false;
    esp_err_t err = esp_netif_sntp_init(&config);
    if (err != ESP_OK) {
        ESP_LOGW("clock", "SNTP unavailable (%s). get_current_time can use HTTP.",
                 esp_err_to_name(err));
    }
}
