#pragma once
#include <stdbool.h>
#include "esp_err.h"

typedef enum {
    MODEL_UNTESTED, MODEL_OK, MODEL_KEY, MODEL_AUTH, MODEL_DENIED, MODEL_RATE,
    MODEL_REQUEST, MODEL_BUSY, MODEL_NETWORK, MODEL_JSON, MODEL_MEMORY, MODEL_EMPTY
} model_result_t;

static inline model_result_t model_classify(esp_err_t err, int http)
{
    if (err == ESP_OK) return MODEL_OK;
    if (err == ESP_ERR_NO_MEM) return MODEL_MEMORY;
    if (err == ESP_ERR_INVALID_STATE) return MODEL_KEY;
    if (http <= 0) return MODEL_NETWORK;
    if (http == 200) return MODEL_JSON;
    if (http == 401) return MODEL_AUTH;
    if (http == 403) return MODEL_DENIED;
    if (http == 429) return MODEL_RATE;
    if (http == 408 || (http >= 500 && http < 600)) return MODEL_BUSY;
    return MODEL_REQUEST;
}

static inline bool model_can_retry(model_result_t result)
{
    return result == MODEL_NETWORK || result == MODEL_BUSY;
}

static inline const char *model_hint(model_result_t result)
{
    switch (result) {
    case MODEL_UNTESTED: return "No model call since startup.";
    case MODEL_OK: return "Last model request succeeded.";
    case MODEL_KEY: return "Model key missing. Configure it on the device.";
    case MODEL_AUTH: return "Model authentication failed. Check the API key on the device.";
    case MODEL_DENIED: return "Provider denied access. Check model permissions.";
    case MODEL_RATE: return "Model rate limit reached. Try again later.";
    case MODEL_REQUEST: return "Provider rejected the request. Check the model and endpoint.";
    case MODEL_BUSY: return "Model service temporarily unavailable. Try again later.";
    case MODEL_NETWORK: return "Cannot reach the model. Check WiFi, DNS and proxy settings.";
    case MODEL_JSON: return "Invalid model reply. Check the API protocol and response size.";
    case MODEL_MEMORY: return "Device memory low. Try a shorter request.";
    default: return "No final answer. Check the device console with doctor.";
    }
}
