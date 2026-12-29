#include "cli_search.h"
#include "tools/tool_web_search.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    atomic_uint refs;
    SemaphoreHandle_t done;
    esp_err_t err;
    char output[4096];
    char input[];
} search_job_t;

/* A timed-out request can still own a 20 KiB stack and an HTTP client.
 * Keep repeated console commands from accumulating background workers. */
static atomic_flag busy = ATOMIC_FLAG_INIT;

static void release(search_job_t *job)
{
    if (atomic_fetch_sub(&job->refs, 1) == 1) {
        vSemaphoreDelete(job->done);
        free(job);
        atomic_flag_clear(&busy);
    }
}

static void search_worker(void *arg)
{
    search_job_t *job = arg;
    job->err = tool_web_search_execute(job->input, job->output, sizeof(job->output));
    xSemaphoreGive(job->done);
    release(job);
    vTaskDelete(NULL);
}

int cli_web_search(const char *input_json)
{
    if (atomic_flag_test_and_set(&busy)) {
        puts("Previous web search is still running.");
        return 1;
    }
    size_t len = strlen(input_json) + 1;
    search_job_t *job = calloc(1, sizeof(*job) + len);
    if (!job || !(job->done = xSemaphoreCreateBinary())) {
        free(job);
        atomic_flag_clear(&busy);
        puts("Out of memory.");
        return 1;
    }
    memcpy(job->input, input_json, len);
    /* The console and worker can finish in either order, including when a
     * semaphore give wakes the console before the worker returns from give. */
    atomic_init(&job->refs, 2);
    if (xTaskCreate(search_worker, "cli_web_search", 20 * 1024, job, 5, NULL) != pdPASS) {
        /* No worker took the second reference. */
        atomic_store(&job->refs, 1);
        release(job);
        puts("Failed to start web_search task.");
        return 1;
    }

    int status = 1;
    if (xSemaphoreTake(job->done, pdMS_TO_TICKS(45000)) == pdTRUE) {
        printf("web_search status: %s\n", esp_err_to_name(job->err));
        puts(job->output[0] ? job->output : "(empty)");
        status = job->err == ESP_OK ? 0 : 1;
    } else {
        puts("web_search status: timeout");
    }
    release(job);
    return status;
}
