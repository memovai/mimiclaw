#pragma once

#include "esp_err.h"
#include "cJSON.h"
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include "mimi_config.h"

/**
 * Initialize the LLM proxy. Reads API key and model from build-time secrets, then NVS.
 */
esp_err_t llm_proxy_init(void);

/**
 * Save the LLM API key to NVS.
 */
esp_err_t llm_set_api_key(const char *api_key);

/**
 * Save the LLM provider to NVS. (e.g. "anthropic", "openai")
 */
esp_err_t llm_set_provider(const char *provider);
esp_err_t llm_set_openai_url(const char *url);

/**
 * Save the model identifier to NVS.
 */
esp_err_t llm_set_model(const char *model);

/**
 * Save the MiniMax region to NVS. ("global_en" -> api.minimax.io,
 * "cn_zh" -> api.minimaxi.com). Only affects the MiniMax provider.
 */
esp_err_t llm_set_minimax_region(const char *region);

/**
 * Sampling temperature for every chat request.
 *
 * Negative leaves the field out, taking the provider default, which is 1.0 for
 * the OpenAI models. Pin it to 0 when a run has to repeat: writing memory is a
 * sampled generation, and the same conversation stored between 69 and 92 facts
 * across runs at the default, which is larger than any effect an experiment on
 * the memory is trying to measure.
 */
/** The model and provider in use. Every measured run should be
 *  attributable to a configuration, and nothing reported these. */
const char *llm_model_name(void);
const char *llm_provider_name(void);

/**
 * Embed one string, quantised to int8 as the slot store keeps them.
 *
 * The device cannot run the model; it calls one, the way it calls a chat model,
 * and the cost falls on writes. Ranking by these scored 55.92 on the device's
 * own 2 KB budget against word overlap's 38.16.
 *
 * OpenAI only for now, since that is the endpoint shape implemented.
 */
esp_err_t llm_embed(const char *text, int8_t *out, size_t dim);

void llm_proxy_set_temperature(float t);
float llm_proxy_temperature(void);

/* ── Tool Use Support ──────────────────────────────────────────── */

typedef struct {
    char id[64];        /* "toolu_xxx" */
    char name[32];      /* "web_search" */
    char *input;        /* heap-allocated JSON string */
    size_t input_len;
    char *thought_signature;  /* Gemini 3.x: must be echoed back on follow-up */
} llm_tool_call_t;

typedef struct {
    cJSON *assistant_message;                    /* MiniMax reasoning and the tool calls the device executes */
    char *text;                                  /* accumulated text blocks */
    size_t text_len;
    llm_tool_call_t calls[MIMI_MAX_TOOL_CALLS];
    int call_count;
    bool tool_use;                               /* stop_reason == "tool_use" */
    bool truncated;                              /* finish_reason == "length": output hit the token cap */
} llm_response_t;

void llm_response_free(llm_response_t *resp);

/**
 * Send a chat completion request with tools to the configured LLM API (non-streaming).
 *
 * @param system_prompt  System prompt string
 * @param messages       cJSON array of messages (caller owns)
 * @param tools_json     Pre-built JSON string of tools array, or NULL for no tools
 * @param resp           Output: structured response with text and tool calls
 * @return ESP_OK on success
 */
esp_err_t llm_chat_tools(const char *system_prompt,
                         cJSON *messages,
                         const char *tools_json,
                         llm_response_t *resp);

/**
 * Close the persistent keep-alive connection to the LLM API (direct path).
 * The connection is otherwise reused across the tool iterations of a turn;
 * call this at the end of a turn to release the socket. Safe to call when no
 * connection is open. No-op for the proxy path.
 */
void llm_proxy_close_connection(void);
