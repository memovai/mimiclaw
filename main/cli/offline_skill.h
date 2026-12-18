#pragma once
#include "esp_err.h"

esp_err_t offline_skill_register(void);

/* Anonymous counters for the local dashboard. */
const char *offline_skill_status(unsigned *runs);
