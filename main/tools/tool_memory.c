#include "tools/tool_memory.h"
#include "memory/profile_store.h"
#include "memory/event_log.h"
#include "mimi_config.h"

#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "cJSON.h"

static const char *TAG = "tool_memory";

const char *const TOOL_MEMORY_SET_SCHEMA =
    "{\"type\":\"object\",\"properties\":{"
    "\"key\":{\"type\":\"string\",\"description\":\"Slot key as topic.subtopic, "
    "lower case, e.g. basic.name, work.role, pref.music, health.diet. "
    "Use misc.<something> when nothing else fits.\"},"
    "\"value\":{\"type\":\"string\",\"description\":\"The fact, stated compactly. "
    "Kept short; long values are truncated.\"}},"
    "\"required\":[\"key\",\"value\"]}";

const char *const TOOL_MEMORY_SET_MANY_SCHEMA =
    "{\"type\":\"object\",\"properties\":{"
    "\"facts\":{\"type\":\"array\",\"description\":\"Every fact worth keeping "
    "from this message. A long conversation usually yields eight to fifteen.\","
    "\"items\":{\"type\":\"object\",\"properties\":{"
    "\"key\":{\"type\":\"string\",\"description\":\"person.subtopic\"},"
    "\"value\":{\"type\":\"string\",\"description\":\"the fact, starting with "
    "its date as YYYY-MM-DD when it has one\"}},"
    "\"required\":[\"key\",\"value\"]}}},"
    "\"required\":[\"facts\"]}";

const char *const TOOL_MEMORY_GET_SCHEMA =
    "{\"type\":\"object\",\"properties\":{"
    "\"key\":{\"type\":\"string\",\"description\":\"Slot key to read. "
    "Omit to list all known keys.\"}}}";

const char *const TOOL_MEMORY_FORGET_SCHEMA =
    "{\"type\":\"object\",\"properties\":{"
    "\"key\":{\"type\":\"string\",\"description\":\"Slot key to delete.\"}},"
    "\"required\":[\"key\"]}";

const char *const TOOL_MEMORY_SEARCH_SCHEMA =
    "{\"type\":\"object\",\"properties\":{"
    "\"query\":{\"type\":\"string\",\"description\":\"What to look for, in "
    "words likely to appear in the fact itself.\"},"
    "\"top_k\":{\"type\":\"integer\",\"description\":\"How many matches to "
    "return. Default 8.\"},"
    "\"since\":{\"type\":\"string\",\"description\":\"Only facts dated on or "
    "after this YYYY-MM-DD.\"},"
    "\"until\":{\"type\":\"string\",\"description\":\"Only facts dated on or "
    "before this YYYY-MM-DD.\"}},"
    "\"required\":[\"query\"]}";

/* A JSON array of twenty strings is a harder thing to emit than twenty lines of
   text, and the model writes fewer of them: the same conversation yielded 215
   facts written as prose and 99 through an array. So the tool takes one block
   of text and the device splits it. */
const char *const TOOL_MEMORY_ADD_SCHEMA =
    "{\"type\":\"object\",\"properties\":{"
    "\"notes\":{\"type\":\"string\",\"description\":\"What to remember, "
    "one fact per line. Each line a short sentence naming who it is about, so "
    "it still makes sense read on its own later. Write as many lines as the "
    "conversation is worth; there is no need to be brief.\"}},"
    "\"required\":[\"notes\"]}";

const char *const TOOL_EVENT_ADD_SCHEMA =
    "{\"type\":\"object\",\"properties\":{"
    "\"text\":{\"type\":\"string\",\"description\":\"What happened, in one short "
    "sentence, naming who it happened to.\"},"
    "\"date\":{\"type\":\"string\",\"description\":\"When it happened, as "
    "YYYY-MM-DD. Give this whenever the day is known, including when recording "
    "something that happened in the past; without it the event is filed under "
    "today, which will answer 'when' questions wrongly.\"}},"
    "\"required\":[\"text\"]}";

/* Writes buffer in RAM; flash is written once per MIMI_PROFILE_FLUSH_THRESHOLD
   changes so that recording facts does not cost a flash write per turn. */
static void maybe_flush(void)
{
    profile_flush_if_due();
}

static cJSON *parse_or_fail(const char *input_json, char *output, size_t output_size)
{
    cJSON *root = cJSON_Parse(input_json);
    if (!root) {
        snprintf(output, output_size, "Error: invalid JSON input");
    }
    return root;
}

esp_err_t tool_memory_set_execute(const char *input_json, char *output, size_t output_size)
{
    cJSON *root = parse_or_fail(input_json, output, output_size);
    if (!root) return ESP_ERR_INVALID_ARG;

    const cJSON *k = cJSON_GetObjectItem(root, "key");
    const cJSON *v = cJSON_GetObjectItem(root, "value");
    if (!cJSON_IsString(k) || !cJSON_IsString(v)) {
        snprintf(output, output_size, "Error: 'key' and 'value' must be strings");
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = profile_set(k->valuestring, v->valuestring);
    if (err == ESP_ERR_INVALID_ARG) {
        snprintf(output, output_size,
                 "Error: '%s' is not a usable key. Use letters, digits, dots "
                 "and underscores, like work.role", k->valuestring);
    } else if (err != ESP_OK) {
        snprintf(output, output_size, "Error: could not store the fact");
    } else {
        char stored[PROFILE_VAL_MAX];
        profile_get(k->valuestring, stored, sizeof(stored));
        snprintf(output, output_size, "Remembered %s: %s (%d slots used)",
                 k->valuestring, stored, (int)profile_count());
        ESP_LOGI(TAG, "set %s", k->valuestring);
        maybe_flush();
    }

    cJSON_Delete(root);
    return err;
}

esp_err_t tool_memory_get_execute(const char *input_json, char *output, size_t output_size)
{
    cJSON *root = cJSON_Parse(input_json);
    const cJSON *k = root ? cJSON_GetObjectItem(root, "key") : NULL;

    if (!cJSON_IsString(k) || k->valuestring[0] == '\0') {
        /* No key: render the whole store so the model can see what it knows.
           Uses the ordinary budget path, so this cannot blow the buffer. */
        size_t n = profile_render(output, output_size,
                                  output_size > 1 ? output_size - 1 : 0, NULL);
        if (n == 0) {
            snprintf(output, output_size, "No facts stored yet.");
        }
        if (root) cJSON_Delete(root);
        return ESP_OK;
    }

    char value[PROFILE_VAL_MAX];
    esp_err_t err = profile_get(k->valuestring, value, sizeof(value));
    if (err == ESP_OK) {
        snprintf(output, output_size, "%s: %s", k->valuestring, value);
    } else {
        snprintf(output, output_size, "No fact stored under '%s'", k->valuestring);
        err = ESP_OK;   /* a miss is an answer, not a tool failure */
    }

    cJSON_Delete(root);
    return err;
}

esp_err_t tool_memory_forget_execute(const char *input_json, char *output, size_t output_size)
{
    cJSON *root = parse_or_fail(input_json, output, output_size);
    if (!root) return ESP_ERR_INVALID_ARG;

    const cJSON *k = cJSON_GetObjectItem(root, "key");
    if (!cJSON_IsString(k)) {
        snprintf(output, output_size, "Error: 'key' must be a string");
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = profile_delete(k->valuestring);
    if (err == ESP_OK) {
        snprintf(output, output_size, "Forgot %s (%d slots used)",
                 k->valuestring, (int)profile_count());
        maybe_flush();
    } else {
        snprintf(output, output_size, "No fact stored under '%s'", k->valuestring);
        err = ESP_OK;
    }

    cJSON_Delete(root);
    return err;
}

/* Storing through a key means choosing whose fact it is before anything depends
   on the answer, and a tenth of facts stored that way went under the wrong
   person. This takes the sentence and keeps it. */
esp_err_t tool_memory_add_execute(const char *input_json, char *output,
                                  size_t output_size)
{
    cJSON *root = parse_or_fail(input_json, output, output_size);
    if (!root) return ESP_ERR_INVALID_ARG;

    const cJSON *n = cJSON_GetObjectItem(root, "notes");
    if (!cJSON_IsString(n)) {
        snprintf(output, output_size, "Error: 'notes' must be a string");
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }

    int stored = profile_add_notes(n->valuestring);
    int failed = 0;
    maybe_flush();
    if (failed) {
        snprintf(output, output_size, "Remembered %d (%d could not be stored)",
                 stored, failed);
    } else {
        snprintf(output, output_size, "Remembered %d", stored);
    }
    ESP_LOGI(TAG, "%d free-form facts stored", stored);
    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t tool_event_add_execute(const char *input_json, char *output, size_t output_size)
{
    cJSON *root = parse_or_fail(input_json, output, output_size);
    if (!root) return ESP_ERR_INVALID_ARG;

    const cJSON *t = cJSON_GetObjectItem(root, "text");
    if (!cJSON_IsString(t)) {
        snprintf(output, output_size, "Error: 'text' must be a string");
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }

    /* Without a date an event is filed under the moment it was read, which is
       the wrong day for anything recalled after the fact, and a reader going by
       the timestamps then gets every "when" question wrong. */
    const cJSON *d = cJSON_GetObjectItem(root, "date");
    int64_t when = 0;
    if (cJSON_IsString(d)) {
        event_parse_date(d->valuestring, &when);   /* unparseable: fall back */
    }
    esp_err_t err = when ? event_append_at(when, t->valuestring)
                         : event_append(t->valuestring);
    if (err == ESP_OK) {
        snprintf(output, output_size, "Recorded (%d events kept)", (int)event_count());
        ESP_LOGI(TAG, "event recorded");
    } else {
        snprintf(output, output_size, "Error: could not record the event");
    }

    cJSON_Delete(root);
    return err;
}

esp_err_t tool_memory_search_execute(const char *input_json, char *output, size_t output_size)
{
    cJSON *root = parse_or_fail(input_json, output, output_size);
    if (!root) return ESP_ERR_INVALID_ARG;

    const cJSON *q = cJSON_GetObjectItem(root, "query");
    if (!cJSON_IsString(q)) {
        snprintf(output, output_size, "Error: 'query' must be a string");
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }
    const cJSON *k = cJSON_GetObjectItem(root, "top_k");
    const cJSON *since = cJSON_GetObjectItem(root, "since");
    const cJSON *until = cJSON_GetObjectItem(root, "until");

    size_t top_k = (cJSON_IsNumber(k) && k->valueint > 0) ? (size_t)k->valueint : 8;
    size_t n = profile_search(output, output_size, q->valuestring, top_k,
                              cJSON_IsString(since) ? since->valuestring : NULL,
                              cJSON_IsString(until) ? until->valuestring : NULL);
    if (n == 0) {
        snprintf(output, output_size,
                 "Nothing remembered matches that. %d facts are stored in total.",
                 (int)profile_count());
    }
    ESP_LOGI(TAG, "search '%.30s' -> %d bytes", q->valuestring, (int)n);
    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t tool_memory_set_many_execute(const char *input_json, char *output, size_t output_size)
{
    cJSON *root = parse_or_fail(input_json, output, output_size);
    if (!root) return ESP_ERR_INVALID_ARG;

    const cJSON *arr = cJSON_GetObjectItem(root, "facts");
    if (!cJSON_IsArray(arr)) {
        snprintf(output, output_size, "Error: 'facts' must be an array");
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }

    int stored = 0, rejected = 0;
    const cJSON *it = NULL;
    cJSON_ArrayForEach(it, arr) {
        const cJSON *k = cJSON_GetObjectItem(it, "key");
        const cJSON *v = cJSON_GetObjectItem(it, "value");
        if (!cJSON_IsString(k) || !cJSON_IsString(v)) { rejected++; continue; }
        if (profile_set(k->valuestring, v->valuestring) == ESP_OK) stored++;
        else rejected++;
    }

    snprintf(output, output_size,
             "Remembered %d fact%s%s. %d slots used in total.",
             stored, stored == 1 ? "" : "s",
             rejected ? " (some entries were unusable)" : "",
             (int)profile_count());
    ESP_LOGI(TAG, "set_many stored %d rejected %d", stored, rejected);
    maybe_flush();
    cJSON_Delete(root);
    return ESP_OK;
}
