#include "agent_loop.h"
#include "agent/context_builder.h"
#include "mimi_config.h"
#include "bus/message_bus.h"
#include "llm/llm_proxy.h"
#include "memory/session_mgr.h"
#include "tools/tool_registry.h"
#include "gateway/ws_server.h"
#include "gateway/activity.h"

#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "cJSON.h"

static const char *TAG = "agent";

#define TOOL_OUTPUT_SIZE  (16 * 1024)

/* Build the assistant content array from llm_response_t for the messages history.
 * Returns a cJSON array with text and tool_use blocks. */
static cJSON *build_assistant_content(const llm_response_t *resp)
{
    cJSON *content = cJSON_CreateArray();

    /* Text block */
    if (resp->text && resp->text_len > 0) {
        cJSON *text_block = cJSON_CreateObject();
        cJSON_AddStringToObject(text_block, "type", "text");
        cJSON_AddStringToObject(text_block, "text", resp->text);
        cJSON_AddItemToArray(content, text_block);
    }

    /* Tool use blocks */
    for (int i = 0; i < resp->call_count; i++) {
        const llm_tool_call_t *call = &resp->calls[i];
        cJSON *tool_block = cJSON_CreateObject();
        cJSON_AddStringToObject(tool_block, "type", "tool_use");
        cJSON_AddStringToObject(tool_block, "id", call->id);
        cJSON_AddStringToObject(tool_block, "name", call->name);

        cJSON *input = cJSON_Parse(call->input);
        if (input) {
            cJSON_AddItemToObject(tool_block, "input", input);
        } else {
            cJSON_AddItemToObject(tool_block, "input", cJSON_CreateObject());
        }
        /* Carry the Gemini 3.x thought_signature so the follow-up request
           keeps it; without it the next call is rejected with a 400. */
        if (call->thought_signature) {
            cJSON_AddStringToObject(tool_block, "thought_signature",
                                    call->thought_signature);
        }

        cJSON_AddItemToArray(content, tool_block);
    }

    return content;
}

static void json_set_string(cJSON *obj, const char *key, const char *value)
{
    if (!obj || !key || !value) {
        return;
    }
    cJSON_DeleteItemFromObject(obj, key);
    cJSON_AddStringToObject(obj, key, value);
}

static void append_turn_context_prompt(char *prompt, size_t size, const mimi_msg_t *msg)
{
    if (!prompt || size == 0 || !msg) {
        return;
    }

    size_t off = strnlen(prompt, size - 1);
    if (off >= size - 1) {
        return;
    }

    int n = snprintf(
        prompt + off, size - off,
        "\n## Current Turn Context\n"
        "- source_channel: %s\n"
        "- source_chat_id: %s\n"
        "- If using cron_add for Telegram in this turn, set channel='telegram' and chat_id to source_chat_id.\n"
        "- Never use chat_id 'cron' for Telegram messages.\n",
        msg->channel[0] ? msg->channel : "(unknown)",
        msg->chat_id[0] ? msg->chat_id : "(empty)");

    if (n < 0 || (size_t)n >= (size - off)) {
        prompt[size - 1] = '\0';
    }
}

static char *patch_tool_input_with_context(const llm_tool_call_t *call, const mimi_msg_t *msg)
{
    if (!call || !msg || strcmp(call->name, "cron_add") != 0) {
        return NULL;
    }

    cJSON *root = cJSON_Parse(call->input ? call->input : "{}");
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        root = cJSON_CreateObject();
    }
    if (!root) {
        return NULL;
    }

    bool changed = false;

    cJSON *channel_item = cJSON_GetObjectItem(root, "channel");
    const char *channel = cJSON_IsString(channel_item) ? channel_item->valuestring : NULL;

    if ((!channel || channel[0] == '\0') && msg->channel[0] != '\0') {
        json_set_string(root, "channel", msg->channel);
        channel = msg->channel;
        changed = true;
    }

    if (channel && strcmp(channel, MIMI_CHAN_TELEGRAM) == 0 &&
        strcmp(msg->channel, MIMI_CHAN_TELEGRAM) == 0 && msg->chat_id[0] != '\0') {
        cJSON *chat_item = cJSON_GetObjectItem(root, "chat_id");
        const char *chat_id = cJSON_IsString(chat_item) ? chat_item->valuestring : NULL;
        if (!chat_id || chat_id[0] == '\0' || strcmp(chat_id, "cron") == 0) {
            json_set_string(root, "chat_id", msg->chat_id);
            changed = true;
        }
    }

    char *patched = NULL;
    if (changed) {
        patched = cJSON_PrintUnformatted(root);
        if (patched) {
            ESP_LOGI(TAG, "Patched cron_add target to %s:%s", msg->channel, msg->chat_id);
        }
    }

    cJSON_Delete(root);
    return patched;
}

/* Build the user message with tool_result blocks */
static cJSON *build_tool_results(const llm_response_t *resp, const mimi_msg_t *msg,
                                 char *tool_output, size_t tool_output_size)
{
    cJSON *content = cJSON_CreateArray();

    for (int i = 0; i < resp->call_count; i++) {
        const llm_tool_call_t *call = &resp->calls[i];
        const char *tool_input = call->input ? call->input : "{}";
        char *patched_input = patch_tool_input_with_context(call, msg);
        if (patched_input) {
            tool_input = patched_input;
        }

        /* Execute tool. A completion the provider cut off at the output
         * token cap carries truncated arguments; running them would fail
         * with an unhelpful parse error, so tell the model what happened. */
        tool_output[0] = '\0';
        if (resp->truncated) {
            snprintf(tool_output, tool_output_size,
                     "Error: this tool call was cut off by the output token limit (%d tokens, "
                     "including reasoning); %d bytes of arguments arrived. Send shorter content: "
                     "split a long file across several write_file calls, or shorten the script.",
                     MIMI_LLM_MAX_TOKENS, (int)strlen(tool_input));
        } else {
            activity_mark(ACTIVITY_TOOL);
            tool_registry_execute(call->name, tool_input, tool_output, tool_output_size);
        }
        free(patched_input);

        ESP_LOGI(TAG, "Tool %s result: %d bytes: %.200s", call->name, (int)strlen(tool_output), tool_output);

        /* Build tool_result block */
        cJSON *result_block = cJSON_CreateObject();
        cJSON_AddStringToObject(result_block, "type", "tool_result");
        cJSON_AddStringToObject(result_block, "tool_use_id", call->id);
        cJSON_AddStringToObject(result_block, "content", tool_output);
        cJSON_AddItemToArray(content, result_block);
    }

    return content;
}

/* ---- within-turn compaction, the T1 rung of Chapter 4's trace ladder ----
 *
 * Every iteration re-sends the whole message array, so a long task's upload
 * grows with every tool result it has ever received. A run that iterated nine
 * Lua scripts sent 1.6 MB over 25 calls and its last requests hung to the HTTP
 * timeout. Once an iteration is no longer the most recent, its tool results
 * are cut to a head and a tail with the error status kept, which is the
 * weakest assumption on the ladder: the middle of an over-long result is
 * dispensable. Idempotent, so it runs after every step. */
static bool s_compact_enabled = MIMI_AGENT_COMPACT_DEFAULT;
void agent_loop_set_compact(bool on) { s_compact_enabled = on; }
bool agent_loop_compact_enabled(void) { return s_compact_enabled; }

static size_t compact_old_tool_results(cJSON *messages)
{
    if (!s_compact_enabled) return 0;
    int n = cJSON_GetArraySize(messages);
    size_t saved = 0;
    /* keep the newest assistant+result pair verbatim: the last two entries */
    for (int m = 0; m < n - 2; m++) {
        cJSON *msg = cJSON_GetArrayItem(messages, m);
        cJSON *content = cJSON_GetObjectItem(msg, "content");
        if (!cJSON_IsArray(content)) continue;
        cJSON *block;
        cJSON_ArrayForEach(block, content) {
            cJSON *type = cJSON_GetObjectItem(block, "type");
            if (!cJSON_IsString(type) || strcmp(type->valuestring, "tool_result") != 0) continue;
            cJSON *c = cJSON_GetObjectItem(block, "content");
            if (!cJSON_IsString(c)) continue;
            size_t len = strlen(c->valuestring);
            if (len <= MIMI_AGENT_COMPACT_KEEP) continue;
            const size_t head = MIMI_AGENT_COMPACT_KEEP * 3 / 5, tail = MIMI_AGENT_COMPACT_KEEP / 5;
            char *out = malloc(head + tail + 64);
            if (!out) continue;
            memcpy(out, c->valuestring, head);
            int k = snprintf(out + head, 64, "\n...[%u bytes omitted]...\n",
                             (unsigned)(len - head - tail));
            memcpy(out + head + k, c->valuestring + len - tail, tail);
            out[head + k + tail] = '\0';
            saved += len - strlen(out);
            cJSON_SetValuestring(c, out);
            free(out);
        }
    }
    if (saved) ESP_LOGI(TAG, "compaction: %u bytes removed from older tool results", (unsigned)saved);
    return saved;
}

/* ── tau-bench episode loop ────────────────────────────────────────
 * Runs one episode as pure policy: the wiki is the system prompt, the device's
 * registered tools supply the schemas, each tool call is emitted as an action
 * and its result awaited as an observation, and the final text is a respond
 * action. Termination follows the env's done flag. */
#define MIMI_EPISODE_MAX_STEPS   30
#define MIMI_EPISODE_OBS_TMO_MS  180000

static cJSON *assistant_text_msg(const char *text)
{
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "role", "assistant");
    cJSON *arr = cJSON_CreateArray();
    cJSON *blk = cJSON_CreateObject();
    cJSON_AddStringToObject(blk, "type", "text");
    cJSON_AddStringToObject(blk, "text", text ? text : "");
    cJSON_AddItemToArray(arr, blk);
    cJSON_AddItemToObject(m, "content", arr);
    return m;
}

static void agent_episode_run(const mimi_msg_t *msg)
{
    const char *wiki = ws_episode_wiki();
    /* Use the schemas supplied with the episode (domain-agnostic: retail,
     * airline, ...); fall back to the registry if none were sent. */
    const char *tools_json = ws_episode_tools();
    if (!tools_json || !tools_json[0]) tools_json = tool_registry_get_tools_json();
    cJSON *messages = cJSON_CreateArray();
    cJSON *u = cJSON_CreateObject();
    cJSON_AddStringToObject(u, "role", "user");
    cJSON_AddStringToObject(u, "content", msg->content ? msg->content : "");
    cJSON_AddItemToArray(messages, u);

    const int64_t ep_start_us = esp_timer_get_time();
    ESP_LOGI(TAG, "tau episode start t_us=%lld", (long long)ep_start_us);
    int steps_run = 0;
    for (int step = 0; step < MIMI_EPISODE_MAX_STEPS && ws_episode_active(); step++) {
        /* tau-full instrumentation (log only): step boundaries in µs */
        const int64_t st_us = esp_timer_get_time();
        ESP_LOGI(TAG, "tau step %d start t_us=%lld", step, (long long)st_us);
        steps_run = step + 1;
        llm_response_t resp;
        esp_err_t lerr = llm_chat_tools(wiki, messages, tools_json, &resp);
        /* Same transport-retry policy as the chat loop: re-send the call, not
           the episode. */
        for (int http_retry = 0; lerr != ESP_OK && http_retry < MIMI_AGENT_MAX_HTTP_RETRY; http_retry++) {
            ESP_LOGW(TAG, "LLM call failed (%s); retry %d/%d",
                     esp_err_to_name(lerr), http_retry + 1, MIMI_AGENT_MAX_HTTP_RETRY);
            vTaskDelay(pdMS_TO_TICKS(2000));
            lerr = llm_chat_tools(wiki, messages, tools_json, &resp);
        }
        const int64_t llm_end_us = esp_timer_get_time();
        /* Match the thesis episode protocol's fresh connection per action. */
        llm_proxy_close_connection();
        if (lerr != ESP_OK) {
            ESP_LOGE(TAG, "episode: LLM call failed");
            ESP_LOGI(TAG, "tau step %d end t_us=%lld llm_ms=%lld obs_wait_ms=0 tool_calls=0 action=llm_error",
                     step, (long long)llm_end_us, (long long)((llm_end_us - st_us) / 1000));
            break;
        }
        char *obs = NULL; bool done = false;
        const int n_calls_returned = resp.call_count;
        const char *action_name = "respond";

        if (resp.tool_use && resp.call_count > 0) {
            /* one tool per step (tau convention); free the dropped calls' strings */
            for (int k = 1; k < resp.call_count; k++) {
                free(resp.calls[k].input); resp.calls[k].input = NULL;
                free(resp.calls[k].thought_signature); resp.calls[k].thought_signature = NULL;
            }
            resp.call_count = 1;
            action_name = resp.calls[0].name;
            const llm_tool_call_t *call = &resp.calls[0];
            ws_episode_send_action(call->name, call->input);
            cJSON *am = cJSON_CreateObject();
            cJSON_AddStringToObject(am, "role", "assistant");
            cJSON_AddItemToObject(am, "content", build_assistant_content(&resp));
            cJSON_AddItemToArray(messages, am);
            if (!ws_episode_wait_obs(&obs, &done, MIMI_EPISODE_OBS_TMO_MS)) {
                ESP_LOGW(TAG, "episode: observation timeout"); llm_response_free(&resp); break;
            }
            cJSON *rm = cJSON_CreateObject();
            cJSON_AddStringToObject(rm, "role", "user");
            cJSON *rc = cJSON_CreateArray();
            cJSON *rb = cJSON_CreateObject();
            cJSON_AddStringToObject(rb, "type", "tool_result");
            cJSON_AddStringToObject(rb, "tool_use_id", call->id);
            cJSON_AddStringToObject(rb, "content", obs ? obs : "");
            cJSON_AddItemToArray(rc, rb);
            cJSON_AddItemToObject(rm, "content", rc);
            cJSON_AddItemToArray(messages, rm);
            const int64_t en_us = esp_timer_get_time();
            ESP_LOGI(TAG, "tau step %d end t_us=%lld llm_ms=%lld obs_wait_ms=%lld tool_calls=%d action=%s",
                     step, (long long)en_us, (long long)((llm_end_us - st_us) / 1000),
                     (long long)((en_us - llm_end_us) / 1000), n_calls_returned, action_name);
        } else {
            const char *text = resp.text ? resp.text : "";
            cJSON *args = cJSON_CreateObject();
            cJSON_AddStringToObject(args, "content", text);
            char *aj = cJSON_PrintUnformatted(args);
            cJSON_Delete(args);
            ws_episode_send_action("respond", aj);
            free(aj);
            cJSON_AddItemToArray(messages, assistant_text_msg(text));
            if (!ws_episode_wait_obs(&obs, &done, MIMI_EPISODE_OBS_TMO_MS)) {
                ESP_LOGW(TAG, "episode: observation timeout"); llm_response_free(&resp); break;
            }
            cJSON *um = cJSON_CreateObject();
            cJSON_AddStringToObject(um, "role", "user");
            cJSON_AddStringToObject(um, "content", obs ? obs : "");
            cJSON_AddItemToArray(messages, um);
            const int64_t en_us = esp_timer_get_time();
            ESP_LOGI(TAG, "tau step %d end t_us=%lld llm_ms=%lld obs_wait_ms=%lld tool_calls=0 action=respond",
                     step, (long long)en_us, (long long)((llm_end_us - st_us) / 1000),
                     (long long)((en_us - llm_end_us) / 1000));
        }
        llm_response_free(&resp);
        free(obs);
        if (done) break;
        ESP_LOGI(TAG, "Free PSRAM: %d", (int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    }
    cJSON_Delete(messages);
    ws_episode_send_done();
    ESP_LOGI(TAG, "episode finished steps=%d elapsed_ms=%lld", steps_run,
             (long long)((esp_timer_get_time() - ep_start_us) / 1000));
}

static void agent_loop_task(void *arg)
{
    ESP_LOGI(TAG, "Agent loop started on core %d", xPortGetCoreID());

    /* Allocate large buffers from PSRAM */
    char *system_prompt = heap_caps_calloc(1, MIMI_CONTEXT_BUF_SIZE, MALLOC_CAP_SPIRAM);
    char *tool_output = heap_caps_calloc(1, TOOL_OUTPUT_SIZE, MALLOC_CAP_SPIRAM);

    if (!system_prompt || !tool_output) {
        ESP_LOGE(TAG, "Failed to allocate PSRAM buffers");
        vTaskDelete(NULL);
        return;
    }

    /* Fetched per turn, not once: the registry rebuilds this string when the
       advertised tool set changes, and a cached pointer would be left
       dangling at the old allocation. */

    while (1) {
        mimi_msg_t msg;
        esp_err_t err = message_bus_pop_inbound(&msg, UINT32_MAX);
        if (err != ESP_OK) continue;

        ESP_LOGI(TAG, "Processing message from %s:%s", msg.channel, msg.chat_id);

        /* tau-bench episode bridge: policy-only mode, tools executed remotely */
        if (MIMI_BENCHMARK_ENABLED && strcmp(msg.channel, MIMI_CHAN_EPISODE) == 0) {
            agent_episode_run(&msg);
            free(msg.content);
            continue;
        }

        activity_mark(ACTIVITY_CONTEXT);
        /* 1. Build system prompt */
        /* Pass the message so slot memory is ranked against this turn. */
        /* Leave space for routing instructions even with a full memory store. */
        system_prompt[0] = '\0';
        context_build_system_prompt_for(system_prompt, MIMI_CONTEXT_BUF_SIZE - 384,
                                        msg.content);
        append_turn_context_prompt(system_prompt, MIMI_CONTEXT_BUF_SIZE, &msg);
        ESP_LOGI(TAG, "LLM turn context: channel=%s chat_id=%s", msg.channel, msg.chat_id);

        /* 2. Load session history directly as a cJSON array */
        cJSON *messages = session_get_history(msg.chat_id, MIMI_AGENT_MAX_HISTORY);
        if (!messages) messages = cJSON_CreateArray();

        /* 3. Append current user message */
        cJSON *user_msg = cJSON_CreateObject();
        cJSON_AddStringToObject(user_msg, "role", "user");
        cJSON_AddStringToObject(user_msg, "content", msg.content);
        cJSON_AddItemToArray(messages, user_msg);

        /* 4. ReAct loop */
        char *final_text = NULL;
        int iteration = 0;
        int experiment_api_calls = 0;
        int empty_retries = 0;
        int thought_nudges = 0;
        const int64_t turn_start_us = esp_timer_get_time();
        bool any_tool_ran = false;
        unsigned writes_at_start = tool_registry_output_writes();
        bool sent_working_status = false;
        model_result_t failure = MODEL_EMPTY;

        while (iteration < MIMI_AGENT_MAX_TOOL_ITER &&
               (!MIMI_BENCHMARK_ENABLED || experiment_api_calls < 24)) {
            if ((esp_timer_get_time() - turn_start_us) / 1000
                > MIMI_AGENT_MAX_TURN_MS) {
                ESP_LOGW(TAG, "Turn exceeded %d ms, stopping",
                         MIMI_AGENT_MAX_TURN_MS);
                break;
            }
            /* Send "working" indicator before each API call */
#if MIMI_AGENT_SEND_WORKING_STATUS
            if (!sent_working_status && strcmp(msg.channel, MIMI_CHAN_SYSTEM) != 0) {
                mimi_msg_t status = {0};
                strncpy(status.channel, msg.channel, sizeof(status.channel) - 1);
                strncpy(status.chat_id, msg.chat_id, sizeof(status.chat_id) - 1);
                status.content = strdup("\xF0\x9F\x90\xB1mimi is working...");
                if (status.content) {
                    if (message_bus_push_outbound(&status) != ESP_OK) {
                        ESP_LOGW(TAG, "Outbound queue full, drop working status");
                        free(status.content);
                    } else {
                        sent_working_status = true;
                    }
                }
            }
#endif

            llm_response_t resp;
            const char *tools_json = tool_registry_get_tools_json();
            experiment_api_calls++;
            activity_mark(ACTIVITY_MODEL);
            err = llm_chat_tools(system_prompt, messages, tools_json, &resp);

            /* A transport failure on one call is not a reason to abandon a
               turn that has run nine tool steps. A request that hung to the
               HTTP timeout on the tenth call ended a task with "Sorry, I
               encountered an error"; the same request re-sent would have
               succeeded. Retry the call, not the turn. */
            for (int http_retry = 0;
                 err != ESP_OK && (MIMI_BENCHMARK_ENABLED || model_can_retry(resp.result)) &&
                 http_retry < MIMI_AGENT_MAX_HTTP_RETRY &&
                 (!MIMI_BENCHMARK_ENABLED || experiment_api_calls < 24);
                 http_retry++) {
                ESP_LOGW(TAG, "LLM call failed (%s); retry %d/%d",
                         esp_err_to_name(err), http_retry + 1, MIMI_AGENT_MAX_HTTP_RETRY);
                vTaskDelay(pdMS_TO_TICKS(2000));
                experiment_api_calls++;
                activity_mark(ACTIVITY_MODEL);
                err = llm_chat_tools(system_prompt, messages, tools_json, &resp);
            }

            if (err != ESP_OK) {
                failure = resp.result;
                ESP_LOGE(TAG, "LLM call failed: %s", esp_err_to_name(err));
                break;
            }

            if (!resp.tool_use) {
                if (resp.text && resp.text_len > 0) {
                    /* A thinking model narrates between tool calls. Taking that
                       narration as the answer ends the turn with the work half
                       done, which is how a task that ran one csv_groupby and
                       then stopped scored zero. Short text arriving after a
                       tool has run is a thought: put it in the transcript and
                       let the model carry on. */
                    /* Once the turn has written its output, a short reply is
                       the model reporting completion, not narrating: nudging
                       it then costs calls and made it rewrite finished files. */
                    bool wrote_output = tool_registry_output_writes() != writes_at_start;
                    if (any_tool_ran && !wrote_output
                        && resp.text_len < MIMI_AGENT_THOUGHT_MAX_CHARS
                        && thought_nudges < MIMI_AGENT_MAX_THOUGHT_NUDGE) {
                        thought_nudges++;
                        ESP_LOGW(TAG, "Short reply after a tool call (%d chars), "
                                 "continuing %d/%d", (int)resp.text_len,
                                 thought_nudges, MIMI_AGENT_MAX_THOUGHT_NUDGE);
                        cJSON *note = cJSON_CreateObject();
                        cJSON_AddStringToObject(note, "role", "assistant");
                        cJSON_AddStringToObject(note, "content", resp.text);
                        cJSON_AddItemToArray(messages, note);
                        cJSON *push = cJSON_CreateObject();
                        cJSON_AddStringToObject(push, "role", "user");
                        cJSON_AddStringToObject(push, "content",
                            "Continue. If the task asks for an output file, "
                            "write it now with write_file before replying.");
                        cJSON_AddItemToArray(messages, push);
                        llm_response_free(&resp);
                        continue;
                    }
                    /* Normal completion */
                    final_text = strdup(resp.text);
                    llm_response_free(&resp);
                    break;
                }

                /* Neither text nor a tool call. Left alone this ends the turn
                   as a failure, so retry the same request a bounded number of
                   times before giving up. The retry does not consume a tool
                   iteration, because no tool ran. */
                llm_response_free(&resp);
                if (++empty_retries <= MIMI_AGENT_MAX_EMPTY_RETRY) {
                    ESP_LOGW(TAG, "Empty response, retry %d/%d",
                             empty_retries, MIMI_AGENT_MAX_EMPTY_RETRY);
                    vTaskDelay(pdMS_TO_TICKS(MIMI_AGENT_EMPTY_RETRY_MS));
                    continue;
                }
                ESP_LOGE(TAG, "Empty response after %d retries, giving up",
                         MIMI_AGENT_MAX_EMPTY_RETRY);
                break;
            }
            empty_retries = 0;
            any_tool_ran = true;

            ESP_LOGI(TAG, "Tool use iteration %d: %d calls", iteration + 1, resp.call_count);

            /* Append assistant message with content array */
            cJSON *asst_msg = cJSON_CreateObject();
            cJSON_AddStringToObject(asst_msg, "role", "assistant");
            cJSON_AddItemToObject(asst_msg, "content", build_assistant_content(&resp));
            cJSON_AddItemToArray(messages, asst_msg);

            /* Execute tools and append results */
            cJSON *tool_results = build_tool_results(&resp, &msg, tool_output, TOOL_OUTPUT_SIZE);
            cJSON *result_msg = cJSON_CreateObject();
            cJSON_AddStringToObject(result_msg, "role", "user");
            cJSON_AddItemToObject(result_msg, "content", tool_results);
            cJSON_AddItemToArray(messages, result_msg);
            compact_old_tool_results(messages);

            llm_response_free(&resp);
            iteration++;
        }

        cJSON_Delete(messages);

        /* Turn done with the LLM: release the keep-alive connection that was
         * reused across this turn's tool iterations. */
        llm_proxy_close_connection();

        activity_mark(ACTIVITY_REPLY);
        /* 5. Send response */
        if (final_text && final_text[0]) {
            /* Save to session (only user text + final assistant text) */
            esp_err_t save_user = session_append(msg.chat_id, "user", msg.content);
            esp_err_t save_asst = session_append(msg.chat_id, "assistant", final_text);
            if (save_user != ESP_OK || save_asst != ESP_OK) {
                ESP_LOGW(TAG, "Session save failed for chat %s (user=%s, assistant=%s)",
                         msg.chat_id,
                         esp_err_to_name(save_user),
                         esp_err_to_name(save_asst));
            } else {
                ESP_LOGI(TAG, "Session saved for chat %s", msg.chat_id);
            }

            /* Push response to outbound */
            mimi_msg_t out = {0};
            strncpy(out.channel, msg.channel, sizeof(out.channel) - 1);
            strncpy(out.chat_id, msg.chat_id, sizeof(out.chat_id) - 1);
            out.content = final_text;  /* transfer ownership */
            ESP_LOGI(TAG, "Queue final response to %s:%s (%d bytes)",
                     out.channel, out.chat_id, (int)strlen(final_text));
            if (message_bus_push_outbound(&out) != ESP_OK) {
                ESP_LOGW(TAG, "Outbound queue full, drop final response");
                free(final_text);
            } else {
                final_text = NULL;
            }
        } else {
            /* Error or empty response */
            free(final_text);
            mimi_msg_t out = {0};
            strncpy(out.channel, msg.channel, sizeof(out.channel) - 1);
            strncpy(out.chat_id, msg.chat_id, sizeof(out.chat_id) - 1);
            out.content = strdup(MIMI_BENCHMARK_ENABLED ? "Sorry, I encountered an error." : model_hint(failure));
            if (out.content) {
                if (message_bus_push_outbound(&out) != ESP_OK) {
                    ESP_LOGW(TAG, "Outbound queue full, drop error response");
                    free(out.content);
                }
            }
        }

        activity_mark(ACTIVITY_IDLE);
        /* Free inbound message content */
        free(msg.content);

        /* Log memory status */
        ESP_LOGI(TAG, "Free PSRAM: %d bytes",
                 (int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    }
}

esp_err_t agent_loop_init(void)
{
    ESP_LOGI(TAG, "Agent loop initialized");
    return ESP_OK;
}

esp_err_t agent_loop_start(void)
{
    const uint32_t stack_candidates[] = {
        MIMI_AGENT_STACK,
        20 * 1024,
        16 * 1024,
        14 * 1024,
        12 * 1024,
    };

    for (size_t i = 0; i < (sizeof(stack_candidates) / sizeof(stack_candidates[0])); i++) {
        uint32_t stack_size = stack_candidates[i];
        BaseType_t ret = xTaskCreatePinnedToCore(
            agent_loop_task, "agent_loop",
            stack_size, NULL,
            MIMI_AGENT_PRIO, NULL, MIMI_AGENT_CORE);

        if (ret == pdPASS) {
            ESP_LOGI(TAG, "agent_loop task created with stack=%u bytes", (unsigned)stack_size);
            return ESP_OK;
        }

        ESP_LOGW(TAG,
                 "agent_loop create failed (stack=%u, free_internal=%u, largest_internal=%u), retrying...",
                 (unsigned)stack_size,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    }

    return ESP_FAIL;
}
