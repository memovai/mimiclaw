/* Host tests for the RQ2a memory ladder.
 *
 * Each level must differ from its neighbour in exactly one mechanism,
 * otherwise the ablation attributes a cost to the wrong change. */

#include "mem_level.h"
#include "profile_store.h"

#include <stdio.h>
#include <string.h>

static int g_fail, g_run;
#define CHECK(cond, ...) do {                                   \
    g_run++;                                                    \
    if (!(cond)) { g_fail++;                                    \
        printf("  FAIL %s:%d  ", __FILE__, __LINE__);           \
        printf(__VA_ARGS__); printf("\n"); }                    \
} while (0)

static const char *TMP = "/tmp/mimi_memlevel_test.tsv";

static void fresh(void)
{
    profile_store_deinit();
    remove(TMP);
    { char t[160]; snprintf(t, sizeof(t), "%s.tmp", TMP); remove(t); }
    profile_store_set_path(TMP);
    profile_store_init();
}

int main(void)
{
    printf("mem_level host tests\n");

    /* Range. */
    CHECK(mem_level_set(-1) == ESP_ERR_INVALID_ARG, "accepted -1");
    CHECK(mem_level_set(6)  == ESP_ERR_INVALID_ARG, "accepted 6");
    /* L5 replaces the keyed writers with memory_add rather than adding a
       mechanism, so it is a rung like any other and must be settable. */
    for (int i = 0; i <= 5; i++) {
        CHECK(mem_level_set(i) == ESP_OK, "rejected level %d", i);
        CHECK(mem_level_get() == i, "level %d did not stick", i);
    }

    /* L5 keeps everything L4 has; what changes is the write shape. */
    mem_level_set(5);
    CHECK(mem_level_slots_enabled(),  "L5 dropped slots");
    CHECK(mem_level_events_enabled(), "L5 dropped events");
    CHECK(profile_store_query_ranking(), "L5 dropped ranking");

    /* Gating: slots from L1, events from L2. */
    mem_level_set(0);
    CHECK(!mem_level_slots_enabled(),  "L0 renders slots");
    CHECK(!mem_level_events_enabled(), "L0 renders events");
    mem_level_set(1);
    CHECK(mem_level_slots_enabled(),   "L1 does not render slots");
    CHECK(!mem_level_events_enabled(), "L1 renders events");
    mem_level_set(2);
    CHECK(mem_level_events_enabled(),  "L2 does not render events");

    /* Query ranking arrives at L3 and only at L3. */
    for (int i = 0; i <= 2; i++) {
        mem_level_set(i);
        CHECK(!profile_store_query_ranking(), "L%d ranks by query", i);
    }
    mem_level_set(3);
    CHECK(profile_store_query_ranking(), "L3 does not rank by query");
    mem_level_set(4);
    CHECK(profile_store_query_ranking(), "L4 lost query ranking");

    /* Write buffering arrives at L4 and only at L4, so the flash-wear delta
       between L3 and L4 is attributable to that one change. */
    for (int i = 0; i <= 3; i++) {
        mem_level_set(i);
        CHECK(profile_store_flush_threshold() == 1,
              "L%d buffers writes (threshold %u)", i,
              (unsigned)profile_store_flush_threshold());
    }
    mem_level_set(4);
    CHECK(profile_store_flush_threshold() > 1, "L4 does not buffer writes");

    /* The mechanism difference must be observable, not just configured:
       at L3 a query reorders the render; at L1 it cannot. */
    {
        fresh();
        /* The relevant fact carries the LOWEST class weight, so default order
           buries it. Only query relevance can lift it into a tight budget;
           that is precisely the mechanism L3 adds. */
        profile_set("misc.peanut", "severe peanut allergy");
        for (int i = 0; i < 12; i++) {
            char k[32];
            snprintf(k, sizeof(k), "basic.f%d", i);   /* class weight 20 */
            profile_set(k, "high priority filler");
        }

        char at_l1[512], at_l3[512];
        const char *query = "can I eat this peanut sauce?";

        mem_level_set(1);
        profile_render(at_l1, sizeof(at_l1), 90, query);
        mem_level_set(3);
        profile_render(at_l3, sizeof(at_l3), 90, query);

        CHECK(strstr(at_l1, "misc.peanut") == NULL,
              "L1 surfaced the buried slot without a relevance signal:\n%s", at_l1);
        CHECK(strstr(at_l3, "misc.peanut") != NULL,
              "L3 failed to surface the relevant slot:\n%s", at_l3);
        CHECK(strcmp(at_l1, at_l3) != 0,
              "L1 and L3 rendered identically, so the ablation measures nothing");
    }

    /* Write-through vs buffered must show in the flash write count. */
    {
        fresh();
        mem_level_set(3);                 /* write-through */
        profile_store_reset_stats();
        for (int i = 0; i < 10; i++) {
            char k[32]; snprintf(k, sizeof(k), "a%d.k", i);
            profile_set(k, "v");
            profile_flush_if_due();
        }
        uint32_t writes_l3 = profile_store_flush_count();

        fresh();
        mem_level_set(4);                 /* buffered */
        profile_store_reset_stats();
        for (int i = 0; i < 10; i++) {
            char k[32]; snprintf(k, sizeof(k), "b%d.k", i);
            profile_set(k, "v");
            profile_flush_if_due();
        }
        uint32_t writes_l4 = profile_store_flush_count();

        CHECK(writes_l3 == 10, "L3 made %u flash writes for 10 sets", writes_l3);
        CHECK(writes_l4 < writes_l3,
              "L4 (%u writes) did not reduce wear vs L3 (%u)", writes_l4, writes_l3);
    }

    profile_store_deinit();
    remove(TMP);
    printf("  ladder                           %s\n", g_fail ? "FAILED" : "ok");
    printf("\n%d checks, %d failures\n", g_run, g_fail);
    return g_fail ? 1 : 0;
}
