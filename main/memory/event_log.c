#include "event_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <ctype.h>
#include <time.h>

#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "mimi_config.h"
static const char *TAG = "events";
#define EV_LOGI(...) ESP_LOGI(TAG, __VA_ARGS__)
#define EV_LOGW(...) ESP_LOGW(TAG, __VA_ARGS__)
#define EV_ALLOC(n)  heap_caps_calloc(1, (n), MALLOC_CAP_SPIRAM)
#define DEFAULT_PATH MIMI_EVENTS_FILE
#else
#define EV_LOGI(...) do {} while (0)
#define EV_LOGW(...) do {} while (0)
#define EV_ALLOC(n)  calloc(1, (n))
#define DEFAULT_PATH "events.tsv"
#endif

#define LINE_MAX (EVENT_TEXT_MAX + 48)
#define DAY_SECS 86400

typedef struct {
    int64_t ts;
    char    kind;                    /* 'e' verbatim, 'd' daily digest,
                                        'u' verbatim with no known date */
    char    text[EVENT_TEXT_MAX];
} event_row_t;

static event_row_t *s_rows;
static size_t       s_count;
static uint32_t     s_dirty;
static uint32_t     s_flush_count;
static char         s_path[128] = DEFAULT_PATH;

/* ---------------------------------------------------------------- helpers */

static int64_t now_secs(void) { return (int64_t)time(NULL); }

/* Days since the epoch, in local time, so a "day" matches the daily notes. */
static long day_index(int64_t ts)
{
    time_t t = (time_t)ts;
    struct tm tm;
    localtime_r(&t, &tm);
    tm.tm_hour = 0; tm.tm_min = 0; tm.tm_sec = 0;
    time_t midnight = mktime(&tm);
    return (long)(midnight / DAY_SECS);
}

static void sanitise(const char *in, char *out, size_t out_size)
{
    size_t w = 0;
    if (!in) { out[0] = '\0'; return; }
    for (const char *p = in; *p && w + 1 < out_size; p++) {
        unsigned char c = (unsigned char)*p;
        out[w++] = (c == '\t' || c == '\n' || c == '\r') ? ' ' : (char)c;
    }
    while (w > 0 && out[w - 1] == ' ') w--;
    out[w] = '\0';
}

/* Rows are kept sorted by timestamp so rollup and render need no sort. */
static size_t insert_pos(int64_t ts)
{
    size_t i = s_count;
    while (i > 0 && s_rows[i - 1].ts > ts) i--;
    return i;
}

static esp_err_t insert_row(int64_t ts, char kind, const char *text)
{
    if (!s_rows) return ESP_ERR_INVALID_STATE;

    if (s_count >= EVENT_MAX_ROWS) {
        /* Oldest first: a full log drops history, never recent events. The
           rollup normally keeps the log well under this bound. */
        memmove(&s_rows[0], &s_rows[1], sizeof(event_row_t) * (EVENT_MAX_ROWS - 1));
        s_count--;
        EV_LOGW("log full, dropped oldest event");
    }

    size_t pos = insert_pos(ts);
    if (pos < s_count) {
        memmove(&s_rows[pos + 1], &s_rows[pos],
                sizeof(event_row_t) * (s_count - pos));
    }
    s_rows[pos].ts   = ts;
    s_rows[pos].kind = kind;
    sanitise(text, s_rows[pos].text, EVENT_TEXT_MAX);
    s_count++;
    s_dirty++;
    return ESP_OK;
}

/* --------------------------------------------------------------- lifecycle */

void event_log_set_path(const char *path)
{
    if (path) snprintf(s_path, sizeof(s_path), "%s", path);
}

static void load_from_disk(void)
{
    FILE *f = fopen(s_path, "r");
    if (!f) return;

    char line[LINE_MAX];
    while (s_count < EVENT_MAX_ROWS && fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        if (len == 0) continue;
        if (line[len - 1] != '\n' && !feof(f)) {
            int c; while ((c = fgetc(f)) != EOF && c != '\n') { }
            continue;                       /* skip an over-long line whole */
        }
        if (len && line[len - 1] == '\n') line[--len] = '\0';
        if (len == 0) continue;

        char *ts_s = line;
        char *kind = strchr(ts_s, '\t');  if (!kind) continue; *kind++ = '\0';
        char *text = strchr(kind, '\t');  if (!text) continue; *text++ = '\0';

        insert_row((int64_t)strtoll(ts_s, NULL, 10),
                   (*kind == 'd') ? 'd' : ((*kind == 'u') ? 'u' : 'e'),
                   text);
    }
    fclose(f);
    s_dirty = 0;                            /* loading is not a change */
    EV_LOGI("loaded %d events", (int)s_count);
}

esp_err_t event_log_init(void)
{
    if (s_rows) return ESP_OK;
    s_rows = EV_ALLOC(sizeof(event_row_t) * EVENT_MAX_ROWS);
    if (!s_rows) return ESP_ERR_NO_MEM;
    s_count = 0;
    s_dirty = 0;
    load_from_disk();
    return ESP_OK;
}

void event_log_deinit(void)
{
    free(s_rows);
    s_rows = NULL;
    s_count = 0;
    s_dirty = 0;
}

/* ------------------------------------------------------------------ append */

esp_err_t event_append(const char *text)
{
    /* No date was given, so the row is ordered by arrival but does not claim to
       have happened then. Stamping the clock on it asserts a date nobody
       supplied, and a reader told to go by the timestamps reads the assertion:
       asked when someone met their friends, it answered with the day the
       conversation was read. */
    if (!text || !*text) return ESP_ERR_INVALID_ARG;
    return insert_row(now_secs(), 'u', text);
}

esp_err_t event_append_at(int64_t ts, const char *text)
{
    if (!text || !*text) return ESP_ERR_INVALID_ARG;
    return insert_row(ts, 'e', text);
}

size_t   event_count(void)       { return s_count; }
uint32_t event_flush_count(void) { return s_flush_count; }

/* ------------------------------------------------------------------ render */

/* An event recorded from a conversation carries the date it happened, written
   into the text by whoever recorded it. Stamping the ingest wall-clock in front
   of that dates every such event to the day it was read rather than the day it
   occurred, and a reader told to go by the timestamps then gets them all wrong.
   So the stamp is for events that do not already say when. */
/* Accepts YYYY-MM-DD, and YYYY-MM or YYYY for a date known only that far, so a
   partially dated recollection still lands in the right period instead of
   today. */
esp_err_t event_parse_date(const char *s, int64_t *out)
{
    if (!s || !out) return ESP_ERR_INVALID_ARG;
    while (*s == ' ') s++;
    int y = 0, mo = 1, da = 1;
    int n = sscanf(s, "%4d-%2d-%2d", &y, &mo, &da);
    if (n < 1 || y < 1900 || y > 2200) return ESP_ERR_INVALID_ARG;
    if (mo < 1 || mo > 12 || da < 1 || da > 31) return ESP_ERR_INVALID_ARG;
    struct tm tm = {0};
    tm.tm_year = y - 1900; tm.tm_mon = mo - 1; tm.tm_mday = da; tm.tm_hour = 12;
    tm.tm_isdst = -1;
    time_t t = mktime(&tm);
    if (t == (time_t)-1) return ESP_ERR_INVALID_ARG;
    *out = (int64_t)t;
    return ESP_OK;
}

static bool text_leads_with_date(const char *t)
{
    while (*t == ' ') t++;
    if (!strncmp(t, "On ", 3)) t += 3;          /* "On 2023-10-15, ..." */
    int d = 0;
    for (; d < 4; d++) if (t[d] < '0' || t[d] > '9') return false;
    return t[4] == '-';
}

size_t event_render(char *buf, size_t size, size_t budget)
{
    if (!buf || size == 0) return 0;
    buf[0] = '\0';
    if (!s_rows || s_count == 0) return 0;

    if (budget > size - 1) budget = size - 1;

    /* Newest first: recency is the whole point of an event log, and a budget
       spent on the oldest entries would be spent on the least useful ones. */
    size_t off = 0;
    for (size_t i = s_count; i-- > 0; ) {
        time_t t = (time_t)s_rows[i].ts;
        struct tm tm;
        localtime_r(&t, &tm);

        char stamp[16];
        strftime(stamp, sizeof(stamp), "%Y-%m-%d", &tm);
        bool dated = s_rows[i].kind != 'u'
                  && !text_leads_with_date(s_rows[i].text);

        size_t need = strlen(stamp) + strlen(s_rows[i].text) + 4;
        if (off + need > budget) break;      /* older entries are only smaller
                                                in value, so stop here */

        /* Dropping the stamp entirely stopped the store asserting a wrong
           date and also threw away the ordering it did carry. Labelling it
           keeps both: the reader can see the event was recorded then without
           reading that as when it happened. */
        int n = dated
              ? snprintf(buf + off, size - off, "- %s %s\n", stamp,
                         s_rows[i].text)
              : (s_rows[i].kind == 'u'
                 ? snprintf(buf + off, size - off, "- (recorded %s) %s\n",
                            stamp, s_rows[i].text)
                 : snprintf(buf + off, size - off, "- %s\n", s_rows[i].text));
        if (n < 0 || (size_t)n >= size - off) break;
        off += (size_t)n;
    }

    buf[off] = '\0';
    return off;
}

/* ------------------------------------------------------------------ rollup */

/**
 * Collapse each day older than EVENT_VERBATIM_DAYS into a single digest row.
 *
 * The digest keeps the count and as many leading gists as fit, so a day that
 * mattered stays visible as a day that mattered, at a fixed cost per day
 * rather than a cost per event.
 */
size_t event_rollup(void)
{
    if (!s_rows || s_count == 0) return 0;

    long cutoff = day_index(now_secs()) - EVENT_VERBATIM_DAYS;
    size_t removed = 0;
    size_t w = 0;                            /* write cursor for compaction */
    size_t i = 0;

    while (i < s_count) {
        long d = day_index(s_rows[i].ts);

        if (d > cutoff || s_rows[i].kind == 'd') {
            s_rows[w++] = s_rows[i++];       /* recent, or already a digest */
            continue;
        }

        /* Gather the whole day. Rows are timestamp-sorted, so it is a run. */
        size_t start = i, n_events = 0;
        while (i < s_count && day_index(s_rows[i].ts) == d) { n_events++; i++; }

        char digest[EVENT_TEXT_MAX];
        int off = snprintf(digest, sizeof(digest), "(%d events)", (int)n_events);
        for (size_t j = start; j < i && off > 0 && (size_t)off < sizeof(digest) - 1; j++) {
            int n = snprintf(digest + off, sizeof(digest) - (size_t)off,
                             " %s;", s_rows[j].text);
            if (n < 0 || (size_t)n >= sizeof(digest) - (size_t)off) {
                digest[sizeof(digest) - 1] = '\0';
                break;
            }
            off += n;
        }

        s_rows[w].ts   = s_rows[start].ts;
        s_rows[w].kind = 'd';
        sanitise(digest, s_rows[w].text, EVENT_TEXT_MAX);
        w++;
        removed += n_events - 1;
    }

    if (removed > 0) {
        s_count = w;
        s_dirty++;
        EV_LOGI("rollup collapsed %d rows, %d remain", (int)removed, (int)s_count);
    }
    return removed;
}

/* ------------------------------------------------------------------- flush */

/* Experiments run back to back, and an event log that survives one case into
   the next lets the first case answer the second one's questions. The profile
   store was already cleared between cases; the log was not, so a repeat of the
   same run started with the previous run's events still in it. */
esp_err_t event_clear(void)
{
    if (!s_rows) return ESP_ERR_INVALID_STATE;
    s_count = 0;
    s_dirty = 1;
    return event_flush();
}

esp_err_t event_flush(void)
{
    if (!s_rows) return ESP_ERR_INVALID_STATE;
    if (s_dirty == 0) return ESP_OK;

    char tmp[sizeof(s_path) + 8];
    snprintf(tmp, sizeof(tmp), "%s.tmp", s_path);

    FILE *f = fopen(tmp, "w");
    if (!f) return ESP_FAIL;
    for (size_t i = 0; i < s_count; i++) {
        fprintf(f, "%lld\t%c\t%s\n",
                (long long)s_rows[i].ts, s_rows[i].kind, s_rows[i].text);
    }
    if (fclose(f) != 0) { remove(tmp); return ESP_FAIL; }

    remove(s_path);
    if (rename(tmp, s_path) != 0) { remove(tmp); return ESP_FAIL; }

    s_dirty = 0;
    s_flush_count++;
    return ESP_OK;
}
