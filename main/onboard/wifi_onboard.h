#pragma once

#include "esp_err.h"

typedef enum {
    WIFI_ONBOARD_MODE_CAPTIVE = 0,
    WIFI_ONBOARD_MODE_ADMIN,
} wifi_onboard_mode_t;

/**
 * Start WiFi onboarding/configuration portal.
 * CAPTIVE mode opens DNS hijack + config page and blocks forever.
 * ADMIN mode serves the portal over the connected LAN without opening an AP.
 */
esp_err_t wifi_onboard_start(wifi_onboard_mode_t mode);
