#include "offline_skill.h"
#include "mimi_config.h"
#include "mimi_lua.h"
#include "tools/tool_registry.h"
#include "esp_console.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_SOURCE (16 * 1024)
#define USAGE "offline start <skill> <seconds 10..86400> | status | stop"

typedef struct {
    unsigned seconds;
    size_t len;
    char source[];
} job_t;

/* The serial REPL owns start/stop. Only the worker releases a started job. */
enum { IDLE, ACTIVE, STOPPING, FAILED };
static atomic_int state = IDLE;
static atomic_uint completed;

static void worker(void *arg)
{
    job_t *job = arg;
    bool failed = false;
    while (atomic_load(&state) == ACTIVE && tool_registry_lua_enabled()) {
        if (mimi_lua_run_local(job->source, job->len) != ESP_OK) {
            failed = true;
            break;
        }
        atomic_fetch_add(&completed, 1);
        /* Bound cancellation latency and avoid long tick conversions. */
        for (unsigned i = 0; i < job->seconds; ++i) {
            if (atomic_load(&state) != ACTIVE || !tool_registry_lua_enabled()) goto done;
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
done:
    free(job);
    atomic_store(&state, failed ? FAILED : IDLE);
    vTaskDelete(NULL);
}

const char *offline_skill_status(unsigned *runs)
{
    static const char *const labels[] = {"idle", "active", "stopping", "failed"};
    *runs = atomic_load(&completed);
    return labels[atomic_load(&state)];
}

static int offline_cmd(int argc, char **argv)
{
    if (argc == 1 || (argc == 2 && !strcmp(argv[1], "status"))) {
        unsigned runs;
        const char *label = offline_skill_status(&runs);
        printf("offline %s, completed=%u\n", label, runs);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "stop")) {
        int expected = ACTIVE;
        atomic_compare_exchange_strong(&state, &expected, STOPPING);
        return 0;
    }
    if (argc != 4 || strcmp(argv[1], "start") || !*argv[2] ||
        strspn(argv[2], "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != strlen(argv[2]) ||
        strspn(argv[3], "0123456789") != strlen(argv[3])) {
        puts(USAGE);
        return 1;
    }
    unsigned long seconds = strtoul(argv[3], NULL, 10);
    char path[64];
    int n = snprintf(path, sizeof(path), MIMI_SKILLS_PREFIX "%s/scripts/main.lua", argv[2]);
    if (seconds < 10 || seconds > 86400 || n < 0 || (size_t)n >= sizeof(path)) {
        puts(USAGE);
        return 1;
    }
    int current = atomic_load(&state);
    if (current == ACTIVE || current == STOPPING || !tool_registry_lua_enabled()) {
        puts("Stop the current job and enable lua_tools before starting.");
        return 1;
    }
    FILE *f = fopen(path, "rb");
    if (!f) { puts("Skill script unavailable"); return 1; }
    job_t *job = malloc(sizeof(*job) + MAX_SOURCE + 1);
    if (!job) { fclose(f); return 1; }
    job->seconds = seconds;
    job->len = fread(job->source, 1, MAX_SOURCE + 1, f);
    bool valid = !ferror(f) && job->len && job->len <= MAX_SOURCE;
    fclose(f);
    if (!valid) {
        free(job);
        puts("Expected a nonempty script up to 16 KiB");
        return 1;
    }
    atomic_store(&completed, 0);
    atomic_store(&state, ACTIVE);
    if (xTaskCreate(worker, "offline", MIMI_AGENT_STACK, job, 4, NULL) != pdPASS) {
        free(job);
        atomic_store(&state, FAILED);
        return 1;
    }
    printf("Started %s with %lu s between runs\n", argv[2], seconds);
    return 0;
}

esp_err_t offline_skill_register(void)
{
    const esp_console_cmd_t cmd = {.command = "offline", .help = USAGE, .func = offline_cmd};
    return esp_console_cmd_register(&cmd);
}
