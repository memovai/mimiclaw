#include "fit_tool.h"
#include "heuge.h"
#include "search.h"
#include "cJSON.h"
#include <stdio.h>
#include <string.h>

// All Heuge tools take exactly two scalar fields. Reject nesting before parsing
// so model input cannot produce deep recursion on the device stack.
static cJSON *model_args(const char *input)
{
    const char *start = strchr(input, '{');
    if (!start || strlen(input) > 2304 || strpbrk(start + 1, "[{") ||
        strchr(input, '[') || strstr(input, "\\u0000")) return NULL;
    cJSON *root = cJSON_ParseWithOpts(input, NULL, true);
    if (cJSON_IsObject(root) && cJSON_GetArraySize(root) == 2) return root;
    cJSON_Delete(root);
    return NULL;
}

static esp_err_t fit_tool(const char *input, char *output, size_t size)
{
    if (!input || !output || !size) return ESP_ERR_INVALID_ARG;
    cJSON *root = model_args(input);
    const cJSON *train = cJSON_GetObjectItemCaseSensitive(root, "train");
    const cJSON *valid = cJSON_GetObjectItemCaseSensitive(root, "valid");
    heuge_fit_t fit;
    int status = 0;
    if (cJSON_IsString(train) && cJSON_IsString(valid))
        status = heuge_fit(train->valuestring, valid->valuestring, &fit);
    cJSON_Delete(root);
    if (status != 1) {
        snprintf(output, size, "{\"error\":\"%s\"}", status ? "no_fit" : "invalid_samples");
        return ESP_ERR_INVALID_ARG;
    }
    int n = snprintf(output, size,
        "{\"model\":\"threshold\",\"params\":\"%s\",\"correct\":%d,\"total\":%d}",
        fit.params, fit.correct, fit.total);
    return n >= 0 && (size_t)n < size ? ESP_OK : ESP_ERR_NO_MEM;
}

const mimi_tool_t heuge_fit_tool = {
    .name = "heuge_fit",
    .description = "Fit a local uint8 binary threshold from two independent labeled splits. "
        "Each split is 2-256 concatenated hex records (two digits reading, then 00 or 01 label). "
        "Use only provided readings and labels. Ask for missing data. Does not install or actuate.",
    .input_schema_json = "{\"type\":\"object\",\"properties\":{"
        "\"train\":{\"type\":\"string\"},\"valid\":{\"type\":\"string\"}},"
        "\"required\":[\"train\",\"valid\"],\"additionalProperties\":false}",
    .execute = fit_tool,
};

static esp_err_t build_tool(const char *input, char *output, size_t size)
{
    if (!input || !output || !size) return ESP_ERR_INVALID_ARG;
    cJSON *root = model_args(input);
    const cJSON *train = cJSON_GetObjectItemCaseSensitive(root,"train");
    const cJSON *valid = cJSON_GetObjectItemCaseSensitive(root,"valid");
    if (!cJSON_IsString(train) || !cJSON_IsString(valid)) {
        cJSON_Delete(root);
        snprintf(output,size,"{\"error\":\"invalid_samples\"}");
        return ESP_ERR_INVALID_ARG;
    }
    if (size < 192) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }
    int error = heuge_build(train->valuestring,valid->valuestring,output,size);
    cJSON_Delete(root);
    return error ? ESP_ERR_INVALID_ARG : ESP_OK;
}

const mimi_tool_t heuge_build_tool = {
    .name = "heuge_build",
    .description = "Search threshold and interval rules on labeled uint8 data and request owner "
        "review. Use only supplied independent train and valid splits, each 2-256 concatenated "
        "hex records (two digits reading then 00/01 label). Ask for missing data. Counts are "
        "correct per class versus classes totals. Pending does not mean deployed. USB approval only.",
    .input_schema_json = "{\"type\":\"object\",\"properties\":{"
        "\"train\":{\"type\":\"string\"},\"valid\":{\"type\":\"string\"}},"
        "\"required\":[\"train\",\"valid\"],\"additionalProperties\":false}",
    .execute = build_tool,
};

static esp_err_t run_tool(const char *input, char *output, size_t size)
{
    if (!input || !output || !size) return ESP_ERR_INVALID_ARG;
    cJSON *root = model_args(input);
    const cJSON *model = cJSON_GetObjectItemCaseSensitive(root, "model");
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "input");
    double value, margin;
    if (!cJSON_IsString(model) || !cJSON_IsString(data) ||
        heuge_predict(model->valuestring, data->valuestring, &value, &margin)) {
        cJSON_Delete(root);
        snprintf(output, size, "{\"error\":\"invalid_model_or_input\"}");
        return ESP_ERR_INVALID_ARG;
    }
    // heuge_predict only admits registered model names and finite results.
    int n = snprintf(output, size, "{\"model\":\"%s\",\"value\":%.17g,\"margin\":%.9g}",
                     model->valuestring, value, margin);
    cJSON_Delete(root);
    return n >= 0 && (size_t)n < size ? ESP_OK : ESP_ERR_NO_MEM;
}

const mimi_tool_t heuge_run_tool = {
    .name = "heuge_run",
    .description = "Run offline. For active use a two-digit reading. For interval append it to six hex "
        "digits from heuge_build. For threshold concatenate four hex "
        "digits from heuge_fit params and two hex digits for the reading. For mnist use "
        "784 row-major hex grayscale pixels. Never invent samples. Margin is not a probability.",
    .input_schema_json = "{\"type\":\"object\",\"properties\":{"
        "\"model\":{\"type\":\"string\"},\"input\":{\"type\":\"string\"}},"
        "\"required\":[\"model\",\"input\"],\"additionalProperties\":false}",
    .execute = run_tool,
};

static esp_err_t observe_tool(const char *input, char *output, size_t size)
{
    if (!input || !output) return ESP_ERR_INVALID_ARG;
    if (size < 256) return ESP_ERR_NO_MEM;
    cJSON *root = model_args(input);
    const cJSON *task = cJSON_GetObjectItemCaseSensitive(root, "task");
    const cJSON *sample = cJSON_GetObjectItemCaseSensitive(root, "sample");
    int error = heuge_observe(cJSON_GetStringValue(task), cJSON_GetStringValue(sample), output, size);
    cJSON_Delete(root);
    return error ? ESP_ERR_INVALID_ARG : ESP_OK;
}

const mimi_tool_t heuge_observe_tool = {
    .name = "heuge_observe",
    .description = "Only when asked to log confirmed labels, record one new observation per event. "
        "Use a stable lowercase task ID (1-16 chars) and sample (two hex reading digits then 00 or 01). "
        "Never invent labels, train on predictions or replay history. Report pending proposals for USB review.",
    .input_schema_json = "{\"type\":\"object\",\"properties\":{"
        "\"task\":{\"type\":\"string\"},\"sample\":{\"type\":\"string\"}},"
        "\"required\":[\"task\",\"sample\"],\"additionalProperties\":false}",
    .execute = observe_tool,
};
