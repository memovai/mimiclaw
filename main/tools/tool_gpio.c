#include "tools/tool_gpio.h"
#include "tools/gpio_policy.h"
#include "mimi_config.h"

#include "driver/gpio.h"
#include "esp_log.h"
#include "cJSON.h"

#include <string.h>
#include <stdio.h>

static const char *TAG = "tool_gpio";

esp_err_t tool_gpio_init(void)
{
    ESP_LOGI(TAG, "GPIO tool initialized (pin range %d-%d)",
             MIMI_GPIO_MIN_PIN, MIMI_GPIO_MAX_PIN);
    return ESP_OK;
}

esp_err_t tool_gpio_write_execute(const char *input_json, char *output, size_t output_size)
{
    cJSON *root = cJSON_Parse(input_json);
    if (!root) {
        snprintf(output, output_size, "Error: invalid JSON input");
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *pin_obj = cJSON_GetObjectItem(root, "pin");
    cJSON *state_obj = cJSON_GetObjectItem(root, "state");

    if (!cJSON_IsNumber(pin_obj) || pin_obj->valuedouble != pin_obj->valueint) {
        snprintf(output, output_size, "Error: 'pin' required (integer)");
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }
    if (!cJSON_IsNumber(state_obj) ||
        (state_obj->valuedouble != 0 && state_obj->valuedouble != 1)) {
        snprintf(output, output_size, "Error: 'state' required (0 or 1)");
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }

    int pin = pin_obj->valueint;
    int state = state_obj->valueint;

    if (!gpio_policy_pin_is_allowed(pin)) {
        if (gpio_policy_pin_forbidden_hint(pin, output, output_size)) {
            cJSON_Delete(root);
            return ESP_ERR_INVALID_ARG;
        }
        if (MIMI_GPIO_ALLOWED_CSV[0] != '\0') {
            snprintf(output, output_size, "Error: pin %d is not in allowed list", pin);
        } else {
            snprintf(output, output_size, "Error: pin must be %d-%d",
                     MIMI_GPIO_MIN_PIN, MIMI_GPIO_MAX_PIN);
        }
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }

    if (gpio_set_direction(pin, GPIO_MODE_INPUT_OUTPUT) != ESP_OK ||
        gpio_set_level(pin, state ? 1 : 0) != ESP_OK) {
        snprintf(output, output_size, "Error: failed to configure/write pin %d", pin);
        cJSON_Delete(root);
        return ESP_FAIL;
    }

    snprintf(output, output_size, "Pin %d set to %s", pin, state ? "HIGH" : "LOW");
    ESP_LOGI(TAG, "gpio_write: pin %d -> %s", pin, state ? "HIGH" : "LOW");

    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t tool_gpio_read_execute(const char *input_json, char *output, size_t output_size)
{
    cJSON *root = cJSON_Parse(input_json);
    if (!root) {
        snprintf(output, output_size, "Error: invalid JSON input");
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *pin_obj = cJSON_GetObjectItem(root, "pin");
    if (!cJSON_IsNumber(pin_obj) || pin_obj->valuedouble != pin_obj->valueint) {
        snprintf(output, output_size, "Error: 'pin' required (integer)");
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }

    int pin = pin_obj->valueint;

    if (!gpio_policy_pin_is_allowed(pin)) {
        if (gpio_policy_pin_forbidden_hint(pin, output, output_size)) {
            cJSON_Delete(root);
            return ESP_ERR_INVALID_ARG;
        }
        if (MIMI_GPIO_ALLOWED_CSV[0] != '\0') {
            snprintf(output, output_size, "Error: pin %d is not in allowed list", pin);
        } else {
            snprintf(output, output_size, "Error: pin must be %d-%d",
                     MIMI_GPIO_MIN_PIN, MIMI_GPIO_MAX_PIN);
        }
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }

    /* Selecting input-only mode disables an existing output driver. */
    esp_err_t err = gpio_input_enable(pin);
    if (err != ESP_OK) {
        snprintf(output, output_size, "Error: failed to enable input on pin %d", pin);
        cJSON_Delete(root);
        return err;
    }
    int level = gpio_get_level(pin);

    snprintf(output, output_size, "Pin %d = %s", pin, level ? "HIGH" : "LOW");
    ESP_LOGI(TAG, "gpio_read: pin %d = %s", pin, level ? "HIGH" : "LOW");

    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t tool_gpio_read_all_execute(const char *input_json, char *output, size_t output_size)
{
    (void)input_json;

    if (!output || !output_size) return ESP_ERR_INVALID_ARG;
    size_t off = 0;
    int count = 0;
    /* Let policy own range and allowlist handling for every target. */
    for (int pin = 0; pin < GPIO_NUM_MAX; ++pin) {
        if (!gpio_policy_pin_is_allowed(pin)) continue;
        esp_err_t err = gpio_input_enable(pin);
        if (err != ESP_OK) {
            snprintf(output, output_size, "Error: failed to enable input on pin %d", pin);
            return err;
        }
        int n = snprintf(output + off, output_size - off, "%s%d=%s",
                         count ? ", " : "GPIO states: ", pin,
                         gpio_get_level(pin) ? "HIGH" : "LOW");
        if (n < 0 || (size_t)n >= output_size - off) {
            output[0] = '\0';
            return ESP_ERR_NO_MEM;
        }
        off += (size_t)n;
        ++count;
    }

    if (count == 0) {
        snprintf(output, output_size, "Error: no allowed GPIO pins configured");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "gpio_read_all: %d pins read", count);
    return ESP_OK;
}
