#pragma once

#include "esp_err.h"
#include <stddef.h>
#include "cJSON.h"

/* On-disk JSON bytes, excluding the newline. */
#define MIMI_SESSION_RECORD_LIMIT (64U * 1024U)

/**
 * Initialize session manager.
 */
esp_err_t session_mgr_init(void);

/**
 * Append a message to a session file (JSONL format).
 * Oversized records return ESP_ERR_INVALID_ARG without modifying the file.
 * @param chat_id   Session identifier (e.g., "12345")
 * @param role      "user" or "assistant"
 * @param content   Message text
 */
esp_err_t session_append(const char *chat_id, const char *role, const char *content);

/**
 * Load session history as a cJSON array suitable for LLM messages:
 * [{"role":"user","content":"..."},{"role":"assistant","content":"..."},...]
 * Returns the last max_msgs messages (clamped to MIMI_SESSION_MAX_MSGS).
 * Skip malformed or oversized records. Caller owns the returned array; never returns NULL on I/O errors,
 * an empty array is returned instead. Returns NULL only on OOM.
 *
 * @param chat_id   Session identifier
 * @param max_msgs  Maximum number of messages to return
 */
cJSON *session_get_history(const char *chat_id, int max_msgs);

/**
 * Load session history as a JSON array string suitable for LLM messages.
 * String form of session_get_history() for callers that need text.
 *
 * @param chat_id   Session identifier
 * @param buf       Output buffer (caller allocates)
 * @param size      Buffer size
 * @param max_msgs  Maximum number of messages to return
 */
esp_err_t session_get_history_json(const char *chat_id, char *buf, size_t size, int max_msgs);

/**
 * Clear a session (delete the file).
 */
esp_err_t session_clear(const char *chat_id);

/**
 * List all session files (prints to log).
 */
void session_list(void);
