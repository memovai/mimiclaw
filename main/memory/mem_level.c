#include "mem_level.h"
#include "profile_store.h"
#ifdef ESP_PLATFORM
#include "tools/tool_registry.h"
#endif

#include <stdio.h>

#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "mimi_config.h"
static const char *TAG = "mem_level";
#define LVL_LOGI(...) ESP_LOGI(TAG, __VA_ARGS__)
#else
#include <stddef.h>
#define LVL_LOGI(...) do {} while (0)
#define MIMI_MEM_LEVEL              3
#define MIMI_PROFILE_FLUSH_THRESHOLD 8
#endif

#define LEVEL_MIN 0
#define LEVEL_MAX 5

static int s_level = MIMI_MEM_LEVEL;

esp_err_t mem_level_set(int level)
{
    if (level < LEVEL_MIN || level > LEVEL_MAX) return ESP_ERR_INVALID_ARG;
    s_level = level;

    /* Query ranking arrives at L3. Below it, slots are ordered by recency and
       class weight alone, which is the honest "no relevance signal" baseline. */
    profile_store_set_query_ranking(level >= 3);

    /* Write buffering arrives at L4. Below it, every set writes through, so
       the flash-wear difference between L3 and L4 is attributable. */
    profile_store_set_flush_threshold(level >= 4 ? MIMI_PROFILE_FLUSH_THRESHOLD : 1);
    /* L5 replaces the write shape rather than adding a mechanism: memory_add
       comes in and the keyed writers go, because a run should use one shape or
       the other and mixing them makes the result unattributable. */

#ifdef ESP_PLATFORM
    /* An ablation that removes a mechanism must also remove the model's
       ability to reach it by hand, so the advertised tools follow the level. */
    tool_registry_rebuild_json();
#endif

    LVL_LOGI("memory level L%d (slots=%d events=%d ranked=%d flush_every=%u)",
             level, mem_level_slots_enabled(), mem_level_events_enabled(),
             profile_store_query_ranking(),
             (unsigned)profile_store_flush_threshold());
    return ESP_OK;
}

int  mem_level_get(void)            { return s_level; }
bool mem_level_slots_enabled(void)  { return s_level >= 1; }
bool mem_level_events_enabled(void) { return s_level >= 2; }

void mem_level_describe(char *buf, size_t size)
{
    static const char *names[] = {
        "L0 markdown-only", "L1 slots", "L2 slots+events",
        "L3 ranked", "L4 ranked+batched", "L5 keyless facts",
    };
    snprintf(buf, size, "%s (ranked=%s flush_every=%u writes=%u)",
             names[s_level < 0 ? 0 : (s_level > LEVEL_MAX ? LEVEL_MAX : s_level)],
             profile_store_query_ranking() ? "yes" : "no",
             (unsigned)profile_store_flush_threshold(),
             (unsigned)profile_store_flush_count());
}
