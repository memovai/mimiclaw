/*
 * run_plan: the guarded-plan mechanism of Chapter 5 as a tool.
 *
 * A plan is one model response: an ordered list of {tool, args, expect}. The
 * device executes the steps through the same registry entry point as any tool
 * call (same policy, same fault injection), evaluates a post-guard after each
 * step, and stops at the first failure. The result lists every committed step
 * with its (budgeted) output and, on a stop, the failing step and why; that
 * is the replan payload the model sees on its next call.
 *
 * Switches (tool_registry): plan cap k, guards on/off. With guards off the
 * plan is open-loop: a failed step is recorded and the rest still run.
 */
#include "tools/tool_plan.h"
#include "tools/tool_registry.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include <string.h>
#include <stdio.h>
#include <stdbool.h>
#include <ctype.h>

static const char *TAG = "plan";
#define STEP_BUF (16 * 1024)

/* case-insensitive substring search: tool outputs do not promise a case */
static const char *stristr_(const char *h, const char *n)
{
    size_t nl = strlen(n);
    if (!nl) return h;
    for (; *h; h++) {
        size_t i = 0;
        while (i < nl && h[i] && tolower((unsigned char)h[i]) == tolower((unsigned char)n[i])) i++;
        if (i == nl) return h;
    }
    return NULL;
}

static bool output_is_error(const char *out)
{
    while (*out == ' ' || *out == '\n' || *out == '\r') out++;
    return strncmp(out, "Error", 5) == 0;
}

/* returns NULL when the guard holds, else a static reason */
static const char *check_guard(esp_err_t err, const char *out, const cJSON *expect, char *why, size_t why_sz)
{
    if (err != ESP_OK || output_is_error(out)) {
        snprintf(why, why_sz, "tool reported an error");
        return why;
    }
    if (!expect || !cJSON_IsObject(expect)) return NULL;
    const cJSON *c = cJSON_GetObjectItem(expect, "contains");
    if (cJSON_IsString(c) && !stristr_(out, c->valuestring)) {
        snprintf(why, why_sz, "expected output to contain \"%.40s\"", c->valuestring);
        return why;
    }
    const cJSON *nc = cJSON_GetObjectItem(expect, "not_contains");
    if (cJSON_IsString(nc) && stristr_(out, nc->valuestring)) {
        snprintf(why, why_sz, "expected output not to contain \"%.40s\"", nc->valuestring);
        return why;
    }
    const cJSON *mb = cJSON_GetObjectItem(expect, "min_bytes");
    if (cJSON_IsNumber(mb) && (double)strlen(out) < mb->valuedouble) {
        snprintf(why, why_sz, "expected at least %d bytes of output, got %d", (int)mb->valuedouble, (int)strlen(out));
        return why;
    }
    const cJSON *js = cJSON_GetObjectItem(expect, "json");
    if (cJSON_IsTrue(js)) {
        cJSON *p = cJSON_Parse(out);
        if (!p) { snprintf(why, why_sz, "expected JSON output"); return why; }
        cJSON_Delete(p);
    }
    return NULL;
}

/* append at most `budget` bytes of s: head and tail with an omission note */
static size_t append_budgeted(char *dst, size_t off, size_t cap, const char *s, size_t budget)
{
    size_t n = strlen(s);
    if (off >= cap) return off;
    if (n <= budget) {
        return off + snprintf(dst + off, cap - off, "%s", s);
    }
    size_t head = budget * 3 / 4, tail = budget - head;
    off += snprintf(dst + off, cap - off, "%.*s", (int)head, s);
    if (off < cap) off += snprintf(dst + off, cap - off, "\n...[%d bytes omitted]...\n", (int)(n - head - tail));
    if (off < cap) off += snprintf(dst + off, cap - off, "%s", s + n - tail);
    return off;
}

esp_err_t tool_plan_execute(const char *input_json, char *output, size_t output_size)
{
    cJSON *root = cJSON_Parse(input_json);
    cJSON *steps = root ? cJSON_GetObjectItem(root, "steps") : NULL;
    if (!cJSON_IsArray(steps) || cJSON_GetArraySize(steps) == 0) {
        snprintf(output, output_size, "Error: run_plan needs {\"steps\": [{\"tool\": ..., \"args\": {...}}, ...]}");
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }
    int n = cJSON_GetArraySize(steps);
    int cap = tool_registry_plan_k();
    bool guards = tool_registry_plan_guards();
    int run = n < cap ? n : cap;

    char *buf = heap_caps_malloc(STEP_BUF, MALLOC_CAP_SPIRAM);
    if (!buf) { cJSON_Delete(root); snprintf(output, output_size, "Error: out of memory"); return ESP_ERR_NO_MEM; }

    size_t off = 0;
    size_t per_step = (output_size > 1024 ? output_size - 1024 : output_size / 2) / (run ? run : 1);
    int committed = 0, failed_at = -1, failures = 0;
    char why[96];

    for (int i = 0; i < run; i++) {
        cJSON *st = cJSON_GetArrayItem(steps, i);
        const cJSON *tool = cJSON_GetObjectItem(st, "tool");
        const cJSON *args = cJSON_GetObjectItem(st, "args");
        const cJSON *expect = cJSON_GetObjectItem(st, "expect");
        const char *name = cJSON_IsString(tool) ? tool->valuestring : "";
        const char *reason = NULL;
        esp_err_t err = ESP_FAIL;
        buf[0] = '\0';
        if (!name[0]) {
            snprintf(why, sizeof(why), "step has no tool name"); reason = why;
        } else if (strcmp(name, "run_plan") == 0 || strncmp(name, "lua_", 4) == 0) {
            snprintf(why, sizeof(why), "%s cannot run inside a plan", name); reason = why;
        } else {
            char *a = args ? cJSON_PrintUnformatted(args) : strdup("{}");
            err = tool_registry_execute(name, a ? a : "{}", buf, STEP_BUF);
            free(a);
            reason = check_guard(err, buf, guards ? expect : NULL, why, sizeof(why));
        }
        if (reason) {
            failures++;
            ESP_LOGW(TAG, "plan step %d %s failed: %s", i + 1, name[0] ? name : "?", reason);
        }
        off += snprintf(output + off, off < output_size ? output_size - off : 0, "[%d] %s %s: ",
                        i + 1, name[0] ? name : "?", reason ? "FAILED" : "ok");
        if (reason && off < output_size) off += snprintf(output + off, output_size - off, "(%s) ", reason);
        off = append_budgeted(output, off, output_size, buf, per_step);
        if (off < output_size) off += snprintf(output + off, output_size - off, "\n");
        if (reason && guards) { failed_at = i + 1; break; }
        if (!reason) committed++;
    }

    const char *tail;
    char tailbuf[200];
    if (failed_at > 0) {
        snprintf(tailbuf, sizeof(tailbuf), "plan stopped at step %d of %d (%d committed); steps after it did not run",
                 failed_at, n, committed);
        tail = tailbuf;
    } else if (run < n) {
        snprintf(tailbuf, sizeof(tailbuf), "plan ran %d of %d steps: the device runs at most %d per plan; steps %d-%d did not run",
                 run, n, cap, run + 1, n);
        tail = tailbuf;
    } else {
        snprintf(tailbuf, sizeof(tailbuf), "plan complete: %d of %d steps ran%s", run, n,
                 failures ? " (open-loop: failed steps did not stop the plan)" : "");
        tail = tailbuf;
    }
    if (off < output_size) snprintf(output + off, output_size - off, "%s", tail);
    ESP_LOGI(TAG, "plan: n=%d ran=%d committed=%d failed_at=%d failures=%d cap=%d guards=%s",
             n, failed_at > 0 ? failed_at : run, committed, failed_at, failures, cap, guards ? "on" : "off");
    heap_caps_free(buf);
    cJSON_Delete(root);
    return ESP_OK;
}
