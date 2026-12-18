#pragma once

#include "esp_err.h"
#include <stdint.h>

/**
 * Initialize the Telegram bot.
 */
esp_err_t telegram_bot_init(void);

/**
 * Start the Telegram polling task (long polling on Core 0).
 */
esp_err_t telegram_bot_start(void);

/**
 * Send a text message to a Telegram chat.
 * Automatically splits messages longer than 4096 chars.
 * @param chat_id  Telegram chat ID (numeric string)
 * @param text     Message text (supports Markdown)
 */
esp_err_t telegram_send_message(const char *chat_id, const char *text);

/**
 * Save the Telegram bot token to NVS.
 */
esp_err_t telegram_set_token(const char *token);


/* Inbound Telegram only. 0 means unrestricted, -1 blocks on storage error. */
int64_t telegram_owner_get(void);
/* Pass a positive decimal user ID, or NULL to explicitly remove the filter. */
esp_err_t telegram_owner_set(const char *user_id);
