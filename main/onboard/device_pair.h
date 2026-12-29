#pragma once
#include "esp_http_server.h"

/* Initialize once before WiFi, ADC and the console. Secrets live only in RAM. */
void device_pair_init(void);
esp_err_t device_pair_register(void);
const char *device_pair_ap_password(void);
esp_err_t device_pair_authorize(httpd_req_t *req);
