/* Host tests for the decaying event log (memory ladder L2). */

#include "event_log.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>

static int g_fail, g_run;
#define CHECK(cond, ...) do {                                   \
    g_run++;                                                    \
    if (!(cond)) { g_fail++;                                    \
        printf("  FAIL %s:%d  ", __FILE__, __LINE__);           \
        printf(__VA_ARGS__); printf("\n"); }                    \
} while (0)

static const char *TMP = "/tmp/mimi_events_test.tsv";
#define DAY 86400

static void fresh(void)
{

    event_log_deinit();
    remove(TMP);
    { char t[160]; snprintf(t, sizeof(t), "%s.tmp", TMP); remove(t); }
    event_log_set_path(TMP);
    event_log_init();
}

int main(void)
{
    int64_t now = (int64_t)time(NULL);
    char buf[4096];

    printf("event_log host tests\n");

    /* Append and render, newest first. */
    fresh();
    event_append_at(now - 2 * DAY, "older thing");
    event_append_at(now,           "newest thing");
    event_append_at(now - DAY,     "middle thing");
    CHECK(event_count() == 3, "count=%zu", event_count());

    event_render(buf, sizeof(buf), sizeof(buf) - 1);
    char *newest = strstr(buf, "newest thing");
    char *middle = strstr(buf, "middle thing");
    char *older  = strstr(buf, "older thing");
    CHECK(newest && middle && older, "an event went missing:\n%s", buf);
    CHECK(newest < middle && middle < older,
          "render is not newest-first:\n%s", buf);

    /* Budget is never exceeded. */
    fresh();
    for (int i = 0; i < 100; i++) {
        char t[64]; snprintf(t, sizeof(t), "event number %d with some text", i);
        event_append_at(now - i * 60, t);
    }
    size_t budgets[] = { 0, 1, 32, 128, 512, 2048 };
    for (size_t i = 0; i < sizeof(budgets) / sizeof(budgets[0]); i++) {
        size_t n = event_render(buf, sizeof(buf), budgets[i]);
        CHECK(n <= budgets[i], "budget %zu produced %zu bytes", budgets[i], n);
        CHECK(strlen(buf) == n, "length disagrees at budget %zu", budgets[i]);
    }

    /* A small buffer clamps the budget instead of overflowing. */
    {
        char small[48];
        memset(small, 0x7f, sizeof(small));
        size_t n = event_render(small, sizeof(small), 100000);
        CHECK(n < sizeof(small), "wrote %zu into %zu", n, sizeof(small));
    }

    /* Rollup: recent days stay verbatim, older days collapse to one row. */
    fresh();
    for (int i = 0; i < 5; i++) {            /* today, verbatim */
        char t[64]; snprintf(t, sizeof(t), "today event %d", i);
        event_append_at(now - i * 60, t);
    }
    for (int i = 0; i < 6; i++) {            /* 10 days ago, must collapse */
        char t[64]; snprintf(t, sizeof(t), "old event %d", i);
        event_append_at(now - 10 * DAY + i * 60, t);
    }
    size_t before = event_count();
    size_t removed = event_rollup();
    CHECK(removed == 5, "collapsed %zu rows of a 6-event day", removed);
    CHECK(event_count() == before - 5, "count=%zu before=%zu",
          event_count(), before);

    event_render(buf, sizeof(buf), sizeof(buf) - 1);
    CHECK(strstr(buf, "today event 0") != NULL, "recent day was collapsed");
    CHECK(strstr(buf, "(6 events)") != NULL,
          "digest missing its event count:\n%s", buf);

    /* Rollup is idempotent: running it again must change nothing. */
    size_t after_first = event_count();
    CHECK(event_rollup() == 0, "second rollup collapsed more rows");
    CHECK(event_count() == after_first, "second rollup changed the count");

    /* Persistence, including the digest kind. */
    CHECK(event_flush() == ESP_OK, "flush failed");
    event_log_deinit();
    event_log_set_path(TMP);
    event_log_init();
    CHECK(event_count() == after_first, "reload changed the count");
    event_render(buf, sizeof(buf), sizeof(buf) - 1);
    CHECK(strstr(buf, "(6 events)") != NULL, "digest lost across reload");
    CHECK(event_rollup() == 0, "reloaded digest was rolled up again");

    /* The log is bounded: it drops oldest, never grows past the cap. */
    fresh();
    for (int i = 0; i < EVENT_MAX_ROWS + 100; i++) {
        char t[64]; snprintf(t, sizeof(t), "e%d", i);
        event_append_at(now + i, t);         /* strictly increasing */
    }
    CHECK(event_count() == EVENT_MAX_ROWS, "count=%zu cap=%d",
          event_count(), EVENT_MAX_ROWS);
    event_render(buf, sizeof(buf), sizeof(buf) - 1);
    char last[32]; snprintf(last, sizeof(last), "e%d", EVENT_MAX_ROWS + 99);
    CHECK(strstr(buf, last) != NULL, "dropped the newest event, not the oldest");

    /* Separators must not survive into the TSV. */
    fresh();
    event_append_at(now, "has\ttab and\nnewline");
    event_flush();
    event_log_deinit();
    event_log_set_path(TMP);
    event_log_init();
    CHECK(event_count() == 1, "sanitisation broke the round trip: %zu rows",
          event_count());

    /* Empty input is rejected rather than stored. */
    CHECK(event_append(NULL) == ESP_ERR_INVALID_ARG, "NULL accepted");
    CHECK(event_append("")   == ESP_ERR_INVALID_ARG, "empty accepted");

    fresh();
    /* An event recalled after the fact must land on the day it happened, not
       the day it was read, or every "when" answer is off by the gap. */
    {
        int64_t ts = 0;
        CHECK(event_parse_date("2023-10-15", &ts) == ESP_OK, "parse ymd");
        CHECK(ts > 0, "ymd non-zero");
        int64_t ym = 0;
        CHECK(event_parse_date("2023-10", &ym) == ESP_OK, "parse ym");
        CHECK(event_parse_date("2023", &ts) == ESP_OK, "parse y");
        CHECK(event_parse_date("nope", &ts) != ESP_OK, "reject junk");
        CHECK(event_parse_date("2023-13-01", &ts) != ESP_OK, "reject month 13");

        event_append_at(ym, "Melanie moved house");
        char buf[512];
        size_t n = event_render(buf, sizeof(buf), sizeof(buf) - 1);
        CHECK(n > 0, "renders dated event");
        CHECK(strstr(buf, "2023-10") != NULL, "renders the event's own date");
        CHECK(strstr(buf, "Melanie moved house") != NULL, "renders the text");
    }

    /* A case must not start with the previous case's events in the log. */
    fresh();
    event_append_at(now, "left over from the last run");
    CHECK(event_count() == 1, "setup");
    CHECK(event_clear() == ESP_OK, "clear failed");
    CHECK(event_count() == 0, "clear left %zu rows", event_count());
    event_log_deinit();
    event_log_set_path(TMP);
    event_log_init();
    CHECK(event_count() == 0, "cleared log came back with %zu rows",
          event_count());

    /* An event recorded without a date must not claim one. Printing the
       clock in front of it answers "when did this happen" with the day it was
       read. */
    fresh();
    event_append("met friends and family");
    event_append_at(now, "went to the conference");
    {
        char buf[512];
        size_t n = event_render(buf, sizeof(buf), sizeof(buf) - 1);
        CHECK(n > 0, "rendered nothing");
        CHECK(strstr(buf, "(recorded ") != NULL,
              "undated event lost its recording date: %s", buf);
        CHECK(strstr(buf, ") met friends and family") != NULL,
              "undated event not labelled: %s", buf);
        const char *dated = strstr(buf, "went to the conference");
        CHECK(dated != NULL, "dated event missing");
        CHECK(dated - buf > 10, "dated event lost its stamp: %s", buf);
    }

    event_log_deinit();
    remove(TMP);
    printf("  event log                        %s\n", g_fail ? "FAILED" : "ok");

    printf("\n%d checks, %d failures\n", g_run, g_fail);
    return g_fail ? 1 : 0;
}
