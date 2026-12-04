#pragma once
#include "esp_err.h"
#include <stddef.h>

/* Guarded plan: one model response names several tool calls; the device runs
 * them in order through tool_registry_execute, checks a guard after each, and
 * returns to the model at the end of the plan or at the first failed guard. */
esp_err_t tool_plan_execute(const char *input_json, char *output, size_t output_size);
