#pragma once

#include "esp_err.h"

/**
 * Initialize the agent loop.
 */
esp_err_t agent_loop_init(void);

/**
 * Start the agent loop task (runs on Core 1).
 * Consumes from inbound queue, calls Claude API, pushes to outbound queue.
 */
esp_err_t agent_loop_start(void);

#include <stdbool.h>
/* Within-turn compaction of older tool results (Chapter 4, T1). */
void agent_loop_set_compact(bool on);
bool agent_loop_compact_enabled(void);
