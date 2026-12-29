#include "esp_err.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

enum { COMPLETE, TIMEOUT, SIGNAL_AT_TIMEOUT, NO_SEMAPHORE, NO_TASK };
static int mode, created, deleted;
static esp_err_t result;
typedef int *SemaphoreHandle_t;
static void (*pending)(void *);
static void *context;

#define pdPASS 1
#define pdTRUE 1
#define pdMS_TO_TICKS(ms) (ms)
#define esp_err_to_name(err) ((err) ? "error" : "ok")
#define vTaskDelete(task) ((void)0)
#define xTaskCreate(fn, name, size, arg, prio, handle) start(fn, arg)

static SemaphoreHandle_t xSemaphoreCreateBinary(void)
{
    if (mode == NO_SEMAPHORE) return NULL;
    created++;
    return calloc(1, sizeof(int));
}

static void vSemaphoreDelete(SemaphoreHandle_t sem)
{
    deleted++;
    free(sem);
}

static int start(void (*fn)(void *), void *arg)
{
    if (mode == NO_TASK) return 0;
    pending = fn;
    context = arg;
    return pdPASS;
}

static void xSemaphoreGive(SemaphoreHandle_t sem) { *sem = 1; }

static int xSemaphoreTake(SemaphoreHandle_t sem, unsigned ticks)
{
    assert(ticks == 45000);
    if (mode == TIMEOUT) return 0;
    pending(context);
    assert(*sem == 1);
    return mode == COMPLETE;
}

#include "cli/cli_search.c"

esp_err_t tool_web_search_execute(const char *input, char *output, size_t cap)
{
    assert(!strcmp(input, "query") && cap == 4096);
    strcpy(output, "answer");
    return result;
}

int main(void)
{
    mode = NO_SEMAPHORE;
    assert(cli_web_search("query") == 1 && created == deleted);
    mode = NO_TASK;
    assert(cli_web_search("query") == 1 && created == deleted);
    mode = TIMEOUT;
    char query[] = "query";
    assert(cli_web_search(query) == 1 && created == deleted + 1);
    query[0] = 'X';
    assert(cli_web_search("blocked") == 1 && created == deleted + 1);
    pending(context);
    assert(created == deleted);
    mode = SIGNAL_AT_TIMEOUT;
    assert(cli_web_search("query") == 1 && created == deleted);
    mode = COMPLETE;
    result = ESP_FAIL;
    assert(cli_web_search("query") == 1 && created == deleted);
    result = ESP_OK;
    assert(cli_web_search("query") == 0 && created == deleted);
    puts("CLI search task ownership: PASS");
}
