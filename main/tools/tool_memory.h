#pragma once

#include "esp_err.h"
#include <stddef.h>

/**
 * Slot-based memory tools.
 *
 * These replace the read-modify-write discipline over MEMORY.md for facts
 * that belong in a slot: the model names a key and a value, and the store
 * replaces that key. Nothing has to be read before writing, so recording a
 * fact costs no extra cloud call and cannot append a contradiction.
 */

/* memory_set: insert or replace one profile slot. */
esp_err_t tool_memory_set_execute(const char *input_json, char *output, size_t output_size);

/* memory_set_many: write several facts in one call. */
esp_err_t tool_memory_set_many_execute(const char *input_json, char *output, size_t output_size);

/* memory_get: read one slot, or list keys when no key is given. */
esp_err_t tool_memory_get_execute(const char *input_json, char *output, size_t output_size);

/* memory_forget: delete one slot. */
esp_err_t tool_memory_forget_execute(const char *input_json, char *output, size_t output_size);

/* memory_search: look through everything remembered, past the prompt budget. */
esp_err_t tool_memory_search_execute(const char *input_json, char *output, size_t output_size);

/* event_add: record something that happened, with its time. */
esp_err_t tool_memory_add_execute(const char *input_json, char *output,
                                  size_t output_size);

esp_err_t tool_event_add_execute(const char *input_json, char *output, size_t output_size);

extern const char *const TOOL_MEMORY_SET_SCHEMA;
extern const char *const TOOL_MEMORY_SET_MANY_SCHEMA;
extern const char *const TOOL_MEMORY_GET_SCHEMA;
extern const char *const TOOL_MEMORY_FORGET_SCHEMA;
extern const char *const TOOL_MEMORY_SEARCH_SCHEMA;
extern const char *const TOOL_MEMORY_ADD_SCHEMA;
extern const char *const TOOL_EVENT_ADD_SCHEMA;
