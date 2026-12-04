#pragma once
/* Minimal esp_err shim so firmware modules with no ESP dependency other than
   the error type can be compiled and tested on the host. */
#include <stdint.h>

typedef int esp_err_t;

#define ESP_OK                    0
#define ESP_FAIL                 -1
#define ESP_ERR_NO_MEM            0x101
#define ESP_ERR_INVALID_ARG       0x102
#define ESP_ERR_INVALID_STATE     0x103
#define ESP_ERR_NOT_FOUND         0x105
