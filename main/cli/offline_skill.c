#include "offline_skill.h"
#include "mimi_config.h"
#include "mimi_lua.h"
#include "tools/tool_registry.h"
#include "esp_console.h"
#include "mbedtls/sha256.h"
#include "nvs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_SOURCE (16 * 1024)
#define USAGE "offline start|save <skill> <seconds 10..86400> | status | stop"

/* One versioned NVS value keeps name, interval and approval together. */
#define OFFLINE_NS "mimi_offline"
#define JOB_KEY "job_v1"
typedef struct {
    uint32_t seconds;
    char skill[48];
    unsigned char digest[32];
} saved_job_t;

static esp_err_t read_saved(saved_job_t *record)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(OFFLINE_NS, NVS_READONLY, &nvs);
    if (err != ESP_OK) return err;
    size_t size = sizeof(*record);
    err = nvs_get_blob(nvs, JOB_KEY, record, &size);
    nvs_close(nvs);
    if (err == ESP_OK && (size != sizeof(*record) ||
        !memchr(record->skill, 0, sizeof(record->skill)))) return ESP_FAIL;
    return err;
}

/* NULL disarms even an unreadable or invalid record. */
static esp_err_t persist(const saved_job_t *record)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(OFFLINE_NS, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    err = record ? nvs_set_blob(nvs, JOB_KEY, record, sizeof(*record))
                 : nvs_erase_key(nvs, JOB_KEY);
    if (!record && err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

typedef struct {
    unsigned seconds;
    bool restoring;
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
        if (!job->restoring && mimi_lua_run_local(job->source, job->len) != ESP_OK) {
            failed = true;
            break;
        }
        if (!job->restoring) atomic_fetch_add(&completed, 1);
        job->restoring = false;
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

static int launch(const char *skill, unsigned long seconds, bool save, const saved_job_t *restore)
{
    if (!*skill || strlen(skill) >= sizeof(((saved_job_t *)0)->skill) ||
        strspn(skill, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != strlen(skill)) {
        puts(USAGE);
        return 1;
    }
    char path[64];
    int n = snprintf(path, sizeof(path), MIMI_SKILLS_PREFIX "%s/scripts/main.lua", skill);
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
    job->restoring = restore != NULL;
    job->len = fread(job->source, 1, MAX_SOURCE + 1, f);
    bool valid = !ferror(f) && job->len && job->len <= MAX_SOURCE;
    fclose(f);
    if (!valid) {
        free(job);
        puts("Expected a nonempty script up to 16 KiB");
        return 1;
    }
    if (save || restore) {
        saved_job_t record = {.seconds = seconds};
        strcpy(record.skill, skill);
        if (mbedtls_sha256((const unsigned char *)job->source, job->len, record.digest, 0) ||
            (restore && memcmp(record.digest, restore->digest, sizeof(record.digest)))) {
            free(job);
            puts("Offline script verification failed. Review the file before saving again.");
            return 1;
        }
        if (save && persist(&record) != ESP_OK) {
            free(job);
            puts("Offline save failed. Run offline stop to ensure restart is disarmed.");
            return 1;
        }
    }
    atomic_store(&completed, 0);
    atomic_store(&state, ACTIVE);
    if (xTaskCreate(worker, "offline", MIMI_AGENT_STACK, job, 4, NULL) != pdPASS) {
        free(job);
        atomic_store(&state, FAILED);
        puts("Offline worker creation failed.");
        if (save && persist(NULL) != ESP_OK) puts("Saved job may restart. Retry offline stop.");
        return 1;
    }
    printf("Started %s with %lu s between runs\n", skill, seconds);
    return 0;
}

static int offline_cmd(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "stop")) {
        int expected = ACTIVE;
        atomic_compare_exchange_strong(&state, &expected, STOPPING);
        if (persist(NULL) != ESP_OK) {
            puts("Stop requested, but job may restart on boot. Retry offline stop.");
            return 1;
        }
        puts("Offline restart disarmed.");
        return 0;
    }
    saved_job_t saved;
    esp_err_t err = read_saved(&saved);
    if (argc == 1 || (argc == 2 && !strcmp(argv[1], "status"))) {
        unsigned runs;
        const char *label = offline_skill_status(&runs);
        printf("offline %s, completed=%u, saved=%s\n", label, runs,
               err == ESP_OK ? saved.skill : err == ESP_ERR_NVS_NOT_FOUND ? "none" : "unreadable");
        return 0;
    }
    if (argc != 4 || (strcmp(argv[1], "start") && strcmp(argv[1], "save")) ||
        strspn(argv[3], "0123456789") != strlen(argv[3])) {
        puts(USAGE);
        return 1;
    }
    if (err != ESP_ERR_NVS_NOT_FOUND) {
        puts("Saved job present or unreadable. Use offline stop first.");
        return 1;
    }
    return launch(argv[2], strtoul(argv[3], NULL, 10), !strcmp(argv[1], "save"), NULL);
}

static void restore_job(void)
{
    saved_job_t saved;
    esp_err_t err = read_saved(&saved);
    if (err == ESP_ERR_NVS_NOT_FOUND) return;
    if (err != ESP_OK || launch(saved.skill, saved.seconds, false, &saved)) {
        puts("Offline restore skipped. Use offline status or offline stop.");
    }
}

esp_err_t offline_skill_register(void)
{
    const esp_console_cmd_t cmd = {.command = "offline", .help = USAGE, .func = offline_cmd};
    esp_err_t err = esp_console_cmd_register(&cmd);
    if (err == ESP_OK) restore_job();
    return err;
}
