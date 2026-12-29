#pragma once

#include "esp_err.h"
#include "cJSON.h"
#include <stddef.h>

/* Returns an owned object containing only non-secret settings. */
cJSON *onboard_public_config(void);

/* Apply a flat JSON patch. The caller provides a NUL at body[len]. */
esp_err_t onboard_apply_config(const char *body, size_t len);
