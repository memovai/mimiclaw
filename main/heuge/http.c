#include "http.h"
#include "fit_tool.h"
#include "onboard/device_pair.h"
#include "mimi_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <stdlib.h>
#include <string.h>

// Keep the large Lua stack off the resident HTTP task. The synchronous
// handler owns the job and input until the worker signals completion.
typedef struct {
    const mimi_tool_t *tool;
    char *input;
    char output[256];
    SemaphoreHandle_t done;
    esp_err_t status;
} inference_t;

static void infer(void *arg)
{
    inference_t *job = arg;
    job->status = job->tool->execute(job->input, job->output, sizeof(job->output));
    xSemaphoreGive(job->done);
    vTaskDelete(NULL);
}

static esp_err_t reject(httpd_req_t *req, const char *status, const char *body)
{
    httpd_resp_set_status(req, status);
    httpd_resp_sendstr(req, body);
    return ESP_FAIL; // close even when the request body has not been drained
}

static esp_err_t handle(httpd_req_t *req)
{
    if (device_pair_authorize(req) != ESP_OK) return ESP_FAIL;
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (!tool_registry_lua_enabled())
        return reject(req, "403 Forbidden", "{\"error\":\"lua_disabled\"}");
    size_t n = req->content_len;
    if (!n || n > 2304)
        return reject(req, "400 Bad Request", "{\"error\":\"invalid_length\"}");
    inference_t job = {.tool = req->user_ctx, .input = calloc(1, n+1)};
    if (!job.input) goto busy;
    for (size_t off = 0; off < n;) {
        int got = httpd_req_recv(req, job.input+off, n-off);
        if (got <= 0) {
            free(job.input);
            return ESP_FAIL;
        }
        off += (size_t)got;
    }
    if (memchr(job.input, 0, n)) {
        free(job.input);
        return reject(req, "400 Bad Request", "{\"error\":\"invalid_input\"}");
    }
    job.done = xSemaphoreCreateBinary();
    if (!job.done || xTaskCreate(infer, "heuge_http", MIMI_AGENT_STACK, &job, 4, NULL) != pdPASS)
        goto busy;
    while (xSemaphoreTake(job.done, portMAX_DELAY) != pdTRUE) {}
    vSemaphoreDelete(job.done);
    free(job.input);
    if (job.status != ESP_OK) httpd_resp_set_status(req, "400 Bad Request");
    return httpd_resp_sendstr(req, job.output);

busy:
    if (job.done) vSemaphoreDelete(job.done);
    free(job.input);
    return reject(req, "503 Service Unavailable", "{\"error\":\"busy\"}");
}

esp_err_t heuge_http_register(httpd_handle_t server)
{
    const httpd_uri_t routes[] = {
        {.uri="/v1/heuge/fit", .method=HTTP_POST, .handler=handle, .user_ctx=(void *)&heuge_fit_tool},
        {.uri="/v1/heuge/run", .method=HTTP_POST, .handler=handle, .user_ctx=(void *)&heuge_run_tool},
        {.uri="/v1/heuge/observe", .method=HTTP_POST, .handler=handle, .user_ctx=(void *)&heuge_observe_tool},
        {.uri="/v1/heuge/build", .method=HTTP_POST, .handler=handle, .user_ctx=(void *)&heuge_build_tool},
    };
    for (size_t i = 0; i < sizeof(routes)/sizeof(routes[0]); i++) {
        esp_err_t err = httpd_register_uri_handler(server, &routes[i]);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}
