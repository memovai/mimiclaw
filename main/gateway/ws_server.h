#pragma once

#include "esp_err.h"

/**
 * Initialize and start the WebSocket server on MIMI_WS_PORT.
 * Allows external clients to interact with the Agent via JSON messages.
 *
 * Protocol:
 *   Inbound:  {"type":"message","content":"hello","chat_id":"ws_client1"}
 *   Outbound: {"type":"response","content":"Hi!","chat_id":"ws_client1"}
 */
esp_err_t ws_server_start(void);

/**
 * Send a text message to a specific WebSocket client by chat_id.
 * @param chat_id  Client identifier (assigned on connection)
 * @param text     Message text
 */
esp_err_t ws_server_send(const char *chat_id, const char *text);

/**
 * Stop the WebSocket server.
 */
esp_err_t ws_server_stop(void);

/* ── tau-bench episode bridge ──────────────────────────────────────
 * The laptop holds the tau-bench env; the device is the policy. Episode mode is
 * armed by an "episode_start" message and runs one episode: the device uses the
 * supplied wiki as system prompt, emits each tool call as an "action" and blocks
 * for the matching "observation", and emits its final text as a respond action.
 */
#include <stdbool.h>
bool        ws_episode_active(void);
const char *ws_episode_wiki(void);
const char *ws_episode_tools(void);
const char *ws_episode_chat_id(void);
esp_err_t   ws_episode_send_action(const char *name, const char *args_json);
esp_err_t   ws_episode_send_done(void);
bool        ws_episode_wait_obs(char **content, bool *done, int timeout_ms);
