#pragma once

/**
 * The RQ2a memory ladder.
 *
 * Each level adds one mechanism to the level below it, so the difference
 * between two adjacent levels is the price of exactly one mechanism. This is
 * the ablation the chapter reports.
 *
 * The mechanisms are runtime-switchable rather than compile-time, so one
 * board sweeps the whole ladder from the console instead of being reflashed
 * per level. Every run records the active level, so a measurement can always
 * be attributed to a configuration.
 *
 *   L0  MEMORY.md window only              (pre-change baseline)
 *   L1  + slot store, recency/class order
 *   L2  + decaying event log
 *   L3  + query-ranked budget rendering    (shipped default)
 *   L4  + buffered batched extraction
 */

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** Apply a level's mechanism settings. @return ESP_ERR_INVALID_ARG if out of range. */
esp_err_t mem_level_set(int level);

/** Currently active level. */
int mem_level_get(void);

/** Whether slot memory is rendered into the prompt at all (L1+). */
bool mem_level_slots_enabled(void);

/** Whether the event log is rendered (L2+). */
bool mem_level_events_enabled(void);

/** One-line description of the active configuration, for run records. */
void mem_level_describe(char *buf, size_t size);
