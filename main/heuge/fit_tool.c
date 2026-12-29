#include "fit_tool.h"
#include "heuge.h"
#include "cJSON.h"
#include <stdio.h>
#include <string.h>

static esp_err_t fit_tool(const char *input, char *output, size_t size)
{
    if (!input || !output || !size) return ESP_ERR_INVALID_ARG;
    cJSON *root = strlen(input) <= 2304 && !strstr(input, "\\u0000") ?
        cJSON_ParseWithOpts(input, NULL, true) : NULL;
    const cJSON *train = cJSON_GetObjectItemCaseSensitive(root, "train");
    const cJSON *valid = cJSON_GetObjectItemCaseSensitive(root, "valid");
    heuge_fit_t fit;
    int status = 0;
    if (cJSON_IsObject(root) && cJSON_GetArraySize(root) == 2 &&
        cJSON_IsString(train) && cJSON_IsString(valid))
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
