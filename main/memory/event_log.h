#pragma once

/**
 * Event log (memory ladder L2).
 *
 * The slot profile holds facts that are true now. Events hold what happened
 * and when, which is what temporal questions need and what a replaced slot
 * necessarily forgets.
 *
 * Resolution decays with age: recent events stay verbatim, older ones are
 * rolled up into one digest line per day. This is the chapter's compaction
 * ladder applied to the time axis instead of the within-turn tool trace, and
 * it is what keeps an append-only log bounded.
 *
 * Persistent form: one TSV line per entry, newest last,
 *     <ts>\t<kind>\t<text>\n
 * where kind is 'e' for a verbatim event and 'd' for a rolled-up daily digest.
 */

#include "esp_err.h"
#include <stddef.h>
#include <stdint.h>

#define EVENT_TEXT_MAX   128   /* including NUL */
#define EVENT_MAX_ROWS   256   /* hard bound on the in-RAM log */

/** Days kept verbatim before a day is collapsed into one digest line. */
#define EVENT_VERBATIM_DAYS 3

esp_err_t event_log_init(void);
void      event_log_deinit(void);

/** Append an event stamped now. Text is truncated and sanitised. */
esp_err_t event_append(const char *text);

/** Append with an explicit timestamp. For tests and for replayed history. */
esp_err_t event_append_at(int64_t ts, const char *text);

/** Parse YYYY-MM-DD (or YYYY-MM, YYYY) into a timestamp. */
esp_err_t event_parse_date(const char *s, int64_t *out);

/**
 * Render the most recent events that fit in `budget` bytes, newest first.
 * @return bytes written, excluding NUL
 */
size_t event_render(char *buf, size_t size, size_t budget);

/**
 * Collapse events older than EVENT_VERBATIM_DAYS into one digest line per
 * day, carrying the day's event count and leading gists. Idempotent.
 * @return number of rows removed by the rollup
 */
size_t event_rollup(void);

size_t   event_count(void);
/** Drop every event and persist the empty log. For use between
 *  experiment cases, so one cannot answer another's questions. */
esp_err_t event_clear(void);

esp_err_t event_flush(void);
uint32_t  event_flush_count(void);

/** Host tests only; call before init. */
void event_log_set_path(const char *path);
