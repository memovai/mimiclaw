#include "profile_store.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>

/* Measurement code is enabled only in the isolated experiment worktree. */

#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "mimi_config.h"
static const char *TAG = "profile";
#define PROF_LOGI(...) ESP_LOGI(TAG, __VA_ARGS__)
#define PROF_LOGW(...) ESP_LOGW(TAG, __VA_ARGS__)
#define PROF_ALLOC(n)  heap_caps_calloc(1, (n), MALLOC_CAP_SPIRAM)
#define DEFAULT_PATH   MIMI_PROFILE_FILE
#else
#include <stdarg.h>
static void prof_log(const char *fmt, ...) { (void)fmt; }
#define PROF_LOGI(...) prof_log(__VA_ARGS__)
#define PROF_LOGW(...) prof_log(__VA_ARGS__)
#define PROF_ALLOC(n)  calloc(1, (n))
#define DEFAULT_PATH   "profile.tsv"
#endif

/* A slot line is at most key+val+ts+hits+3 tabs+nl; round up for the reader. */
#define LINE_MAX (PROFILE_KEY_MAX + PROFILE_VAL_MAX + 32)

static profile_slot_t *s_slots;
static size_t          s_count;
/* A set that lands on an existing key replaces its value. That is the
 * design: fixed-arity slots keep the store bounded. It also means a second
 * fact under the same key destroys the first, so count them and find out how
 * much recall the bound is costing. */
/* A free-form memory has no key of its own. It gets a unique one so the table
   can evict and persist it like any other, marked so rendering knows not to
   print it and grouping knows not to gather by it. A tenth of keyed facts were
   filed under the wrong person, because person.topic makes the writer decide
   whose fact it is before anything depends on the answer; a sentence carries
   its subject and needs no such decision. */
#define FREE_PREFIX "f."
static uint32_t        s_free_seq;
/* Vectors sit beside the slots rather than inside them: the slot table is
   persisted as TSV and a 1.5 KB field a row would make that unreadable, and
   most of the table is often unembedded anyway. Index matches s_slots. */
static int8_t         *s_vecs;
static bool            s_has_vec[PROFILE_MAX_SLOTS];
static uint32_t        s_sets;
static uint32_t        s_overwrites;
static uint32_t        s_dirty;
static char            s_path[128] = DEFAULT_PATH;

/* Ablation state. Defaults are the full design; the ladder turns them down. */
static bool     s_query_ranking   = true;
static uint32_t s_flush_threshold = 1;   /* firmware raises this at L4 */
static uint32_t s_flush_count;

/* ---------------------------------------------------------------- helpers */

static int64_t now_secs(void)
{
    return (int64_t)time(NULL);
}

/* Keys are normalised to lower case so "Work.Role" and "work.role" are one
   slot rather than two. Illegal characters are dropped. */
static bool normalise_key(const char *in, char *out, size_t out_size)
{
    if (!in || !out || out_size == 0) return false;
    size_t w = 0;
    for (const char *p = in; *p && w + 1 < out_size; p++) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c)) {
            out[w++] = (char)tolower(c);
        } else if (c == '.' || c == '_') {
            out[w++] = (char)c;
        } else if (c == ' ' || c == '-' || c == '/') {
            out[w++] = '_';
        }
        /* anything else is dropped */
    }
    out[w] = '\0';
    return w > 0;
}

/* Values must survive a TSV round trip, so separators become spaces. */
static void sanitise_value(const char *in, char *out, size_t out_size)
{
    size_t w = 0;
    if (!in) { out[0] = '\0'; return; }
    for (const char *p = in; *p && w + 1 < out_size; p++) {
        unsigned char c = (unsigned char)*p;
        out[w++] = (c == '\t' || c == '\n' || c == '\r') ? ' ' : (char)c;
    }
    while (w > 0 && out[w - 1] == ' ') w--;   /* trim trailing padding */
    out[w] = '\0';
}

static int find_slot(const char *norm_key)
{
    for (size_t i = 0; i < s_count; i++) {
        if (strcmp(s_slots[i].key, norm_key) == 0) return (int)i;
    }
    return -1;
}

/* ------------------------------------------------------------------ score */

static int recency_bucket(int64_t age)
{
    if (age < 0)        return 40;      /* clock skew: treat as fresh */
    if (age < 86400)    return 40;
    if (age < 604800)   return 25;
    if (age < 2592000)  return 12;
    return 0;
}

static int class_weight(const char *key)
{
    static const struct { const char *prefix; int w; } tbl[] = {
        { "identity.", 20 }, { "basic.", 20 }, { "contact.", 18 },
        { "pref.",     15 }, { "health.", 15 }, { "work.",   12 },
        { "misc.",      5 },
    };
    for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++) {
        size_t n = strlen(tbl[i].prefix);
        if (strncmp(key, tbl[i].prefix, n) == 0) return tbl[i].w;
    }
    return 10;
}

static bool contains_ci(const char *hay, const char *needle, size_t nlen)
{
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == nlen) return true;
    }
    return false;
}

/* Count query words that appear in the slot's key or value.
   Two characters is the floor rather than three: ages, quarters and day
   numbers ("18", "Q2", "on the 4th") carry real signal and were being
   discarded, which a search test caught. */
static int lexical_overlap(const char *query, const profile_slot_t *s)
{
    if (!query || !*query) return 0;
    int hits = 0;
    const char *p = query;
    while (*p) {
        while (*p && !isalnum((unsigned char)*p)) p++;
        const char *start = p;
        while (*p && isalnum((unsigned char)*p)) p++;
        size_t len = (size_t)(p - start);
        if (len >= 2) {
            if (contains_ci(s->key, start, len) || contains_ci(s->value, start, len)) {
                if (++hits >= 4) break;   /* cap so one word cannot dominate */
            }
        }
    }
    return hits;
}

static int slot_score(const profile_slot_t *s, const char *query, int64_t now)
{
    int h = s->hits > 10 ? 10 : (int)s->hits;
    int relevance = s_query_ranking ? 100 * lexical_overlap(query, s) : 0;
    return relevance
         + recency_bucket(now - s->updated_ts)
         + class_weight(s->key)
         + 2 * h;
}

/* --------------------------------------------------------------- lifecycle */

void profile_store_set_path(const char *path)
{
    if (!path) return;
    snprintf(s_path, sizeof(s_path), "%s", path);
}

static void load_from_disk(void)
{
    FILE *f = fopen(s_path, "r");
    if (!f) return;

    char line[LINE_MAX];
    while (s_count < PROFILE_MAX_SLOTS && fgets(line, sizeof(line), f)) {
        /* Drop the newline; a line longer than the buffer is skipped whole. */
        size_t len = strlen(line);
        if (len == 0) continue;
        if (line[len - 1] != '\n' && !feof(f)) {
            int c; while ((c = fgetc(f)) != EOF && c != '\n') { }
            continue;
        }
        if (len && line[len - 1] == '\n') line[--len] = '\0';
        if (len == 0) continue;

        char *k = line;
        char *v = strchr(k, '\t');   if (!v) continue; *v++ = '\0';
        char *t = strchr(v, '\t');   if (!t) continue; *t++ = '\0';
        char *h = strchr(t, '\t');   if (h) *h++ = '\0';

        char nk[PROFILE_KEY_MAX];
        if (!normalise_key(k, nk, sizeof(nk))) continue;
        if (find_slot(nk) >= 0) continue;   /* first wins; file is unique */

        profile_slot_t *s = &s_slots[s_count];
        snprintf(s->key, sizeof(s->key), "%s", nk);
        sanitise_value(v, s->value, sizeof(s->value));
        s->updated_ts = (int64_t)strtoll(t, NULL, 10);
        s->hits       = h ? (uint32_t)strtoul(h, NULL, 10) : 0;
        s_count++;
    }
    fclose(f);
    PROF_LOGI("loaded %d slots from %s", (int)s_count, s_path);
}

static void resync_free_seq(void)
{
    for (size_t i = 0; i < s_count; i++) {
        if (!profile_key_is_free(s_slots[i].key)) continue;
        unsigned long n = strtoul(s_slots[i].key + sizeof(FREE_PREFIX) - 1,
                                  NULL, 10);
        if (n + 1 > s_free_seq) s_free_seq = (uint32_t)(n + 1);
    }
}

esp_err_t profile_store_init(void)
{
    if (s_slots) return ESP_OK;

    s_slots = PROF_ALLOC(sizeof(profile_slot_t) * PROFILE_MAX_SLOTS);
    if (!s_slots) {
        PROF_LOGW("cannot allocate slot table");
        return ESP_ERR_NO_MEM;
    }
    s_count = 0;
    s_dirty = 0;
    s_free_seq = 0;
    load_from_disk();
    resync_free_seq();   /* so a reload does not reissue a handle in use */
    return ESP_OK;
}

void profile_store_deinit(void)
{
    free(s_slots);
    s_slots = NULL;
    s_count = 0;
    s_dirty = 0;
}

/* ------------------------------------------------------------------ access */

/* Notes arrive as one block because a model writes a list more readily than a
   JSON array of strings. It does not always put line breaks in, though: one run
   wrote a paragraph a session and every one became a single fact cut off at the
   value limit, 18 facts from 19 sessions. So a segment too long to store is
   split again at a sentence end, and the store stops depending on the model's
   formatting. */
int profile_add_notes(const char *text)
{
    if (!s_slots || !text) return 0;
    int stored = 0;
    const char *p = text;
    while (*p) {
        while (*p == '\n' || *p == '\r') p++;
        const char *eol = p;
        while (*eol && *eol != '\n' && *eol != '\r') eol++;
        size_t len = (size_t)(eol - p);
        while (len && (*p == '-' || *p == '*' || *p == ' ' || *p == '\t')) {
            p++; len--;
        }
        while (len && (p[len - 1] == ' ' || p[len - 1] == '\t')) len--;

        while (len >= 3) {
            size_t take = len;
            if (take > PROFILE_VAL_MAX - 1) {
                take = PROFILE_VAL_MAX - 1;
                size_t cut = 0;
                for (size_t k = 0; k + 1 < take; k++) {
                    if ((p[k] == '.' || p[k] == '!' || p[k] == '?' ||
                         p[k] == ';') &&
                        (p[k + 1] == ' ' || p[k + 1] == '\t')) {
                        cut = k + 1;
                    }
                }
                if (!cut) {                  /* no sentence end: break on a word */
                    for (size_t k = 0; k < take; k++) {
                        if (p[k] == ' ') cut = k;
                    }
                }
                if (cut) take = cut;
            }
            size_t w = take;
            while (w && (p[w - 1] == ' ' || p[w - 1] == '\t')) w--;
            if (w >= 3) {
                char fact[PROFILE_VAL_MAX];
                memcpy(fact, p, w);
                fact[w] = '\0';
                if (profile_add(fact) == ESP_OK) stored++;
            }
            p += take;
            len -= take;
            while (len && (*p == ' ' || *p == '\t')) { p++; len--; }
        }
        p = eol;
    }
    return stored;
}

esp_err_t profile_set_vector(const char *key, const int8_t *vec, size_t dim)
{
    if (!s_slots || !vec) return ESP_ERR_INVALID_STATE;
    if (dim != PROFILE_EMBED_DIM) return ESP_ERR_INVALID_ARG;

    char nk[PROFILE_KEY_MAX];
    if (!normalise_key(key, nk, sizeof(nk))) return ESP_ERR_INVALID_ARG;
    int idx = find_slot(nk);
    if (idx < 0) return ESP_ERR_NOT_FOUND;

    if (!s_vecs) {
        s_vecs = PROF_ALLOC((size_t)PROFILE_MAX_SLOTS * PROFILE_EMBED_DIM);
        if (!s_vecs) {
            PROF_LOGW("cannot allocate vector table");
            return ESP_ERR_NO_MEM;
        }
    }
    memcpy(s_vecs + (size_t)idx * PROFILE_EMBED_DIM, vec, PROFILE_EMBED_DIM);
    s_has_vec[idx] = true;
    return ESP_OK;
}

/* Every key, one a line, whatever the rendering does with it. Grouped members
   render under a shared header and lose their own key, which is fine for a
   reader and not fine for anything that needs to address a fact: half the store
   was unreachable when vectors had to be attached by key. */
size_t profile_each(char *buf, size_t size)
{
    if (!buf || size == 0) return 0;
    buf[0] = '\0';
    if (!s_slots) return 0;
    size_t off = 0;
    for (size_t i = 0; i < s_count && off + 1 < size; i++) {
        int n = snprintf(buf + off, size - off, "%s\t%s\n",
                         s_slots[i].key, s_slots[i].value);
        if (n < 0 || (size_t)n >= size - off) break;
        off += (size_t)n;
    }
    return off;
}

size_t profile_vector_count(void)
{
    size_t n = 0;
    for (size_t i = 0; i < s_count; i++) if (s_has_vec[i]) n++;
    return n;
}

/* int8 dot product. The vectors are quantised the same way on both sides, so
   the magnitudes cancel and only the ordering matters. 256 of these is
   arithmetic the CPU does not notice. */
static int32_t vec_dot(const int8_t *a, const int8_t *b)
{
    int32_t acc = 0;
    for (size_t i = 0; i < PROFILE_EMBED_DIM; i++) acc += (int32_t)a[i] * b[i];
    return acc;
}

size_t profile_render_by_vector(char *buf, size_t size, size_t budget,
                                const int8_t *query, size_t dim)
{
    if (!buf || size == 0) return 0;
    buf[0] = '\0';
    if (!s_slots || s_count == 0) return 0;
    if (!query || dim != PROFILE_EMBED_DIM || !s_vecs) {
        return profile_render(buf, size, budget, NULL);
    }
    if (budget > size - 1) budget = size - 1;

    static int32_t sim[PROFILE_MAX_SLOTS];
    static bool    used[PROFILE_MAX_SLOTS];
    int64_t now = now_secs();
    for (size_t i = 0; i < s_count; i++) {
        used[i] = false;
        /* A slot with no vector still has to be rankable, or a store that is
           only partly embedded would render nothing but its embedded half. */
        sim[i] = s_has_vec[i]
               ? vec_dot(query, s_vecs + i * PROFILE_EMBED_DIM)
               : (int32_t)slot_score(&s_slots[i], NULL, now);
    }

    size_t off = 0;
    for (;;) {
        int best = -1;
        for (size_t i = 0; i < s_count; i++) {
            if (!used[i] && (best < 0 || sim[i] > sim[best])) best = (int)i;
        }
        if (best < 0) break;
        used[best] = true;

        const profile_slot_t *sl = &s_slots[best];
        size_t need = strlen(sl->value) + strlen(sl->key) + 5;
        if (off + need > budget) continue;
        int n = profile_key_is_free(sl->key)
              ? snprintf(buf + off, size - off, "- %s\n", sl->value)
              : snprintf(buf + off, size - off, "- %s: %s\n", sl->key, sl->value);
        if (n < 0 || (size_t)n >= size - off) break;
        off += (size_t)n;
        if (s_slots[best].hits < UINT32_MAX) s_slots[best].hits++;
    }
    buf[off] = '\0';
    return off;
}

bool profile_key_is_free(const char *key)
{
    return key && strncmp(key, FREE_PREFIX, sizeof(FREE_PREFIX) - 1) == 0;
}

esp_err_t profile_add(const char *fact)
{
    if (!s_slots) return ESP_ERR_INVALID_STATE;
    if (!fact || !*fact) return ESP_ERR_INVALID_ARG;

    char key[PROFILE_KEY_MAX];
    for (uint32_t tries = 0; tries < PROFILE_MAX_SLOTS + 1u; tries++) {
        snprintf(key, sizeof(key), FREE_PREFIX "%lu",
                 (unsigned long)(s_free_seq++));
        if (find_slot(key) < 0) return profile_set(key, fact);
    }
    return ESP_ERR_NO_MEM;
}

esp_err_t profile_set(const char *key, const char *value)
{
    if (!s_slots) return ESP_ERR_INVALID_STATE;

    char nk[PROFILE_KEY_MAX];
    if (!normalise_key(key, nk, sizeof(nk))) return ESP_ERR_INVALID_ARG;

    int idx = find_slot(nk);
    s_sets++;
    if (idx >= 0) s_overwrites++;
    if (idx < 0) {
        if (s_count < PROFILE_MAX_SLOTS) {
            idx = (int)s_count++;
        } else {
            /* Full: evict the weakest slot, ignoring query relevance. */
            int worst = 0, worst_score = slot_score(&s_slots[0], NULL, now_secs());
            for (size_t i = 1; i < s_count; i++) {
                int sc = slot_score(&s_slots[i], NULL, now_secs());
                if (sc < worst_score) { worst_score = sc; worst = (int)i; }
            }
            PROF_LOGW("table full, evicting %s", s_slots[worst].key);
            idx = worst;
        }
        snprintf(s_slots[idx].key, sizeof(s_slots[idx].key), "%s", nk);
        s_slots[idx].hits = 0;
    }

    sanitise_value(value, s_slots[idx].value, sizeof(s_slots[idx].value));
    s_slots[idx].updated_ts = now_secs();
    s_dirty++;
    return ESP_OK;
}

esp_err_t profile_get(const char *key, char *buf, size_t size)
{
    if (!s_slots || !buf || size == 0) return ESP_ERR_INVALID_ARG;
    buf[0] = '\0';

    char nk[PROFILE_KEY_MAX];
    if (!normalise_key(key, nk, sizeof(nk))) return ESP_ERR_INVALID_ARG;

    int idx = find_slot(nk);
    if (idx < 0) return ESP_ERR_NOT_FOUND;

    snprintf(buf, size, "%s", s_slots[idx].value);
    return ESP_OK;
}

esp_err_t profile_delete(const char *key)
{
    if (!s_slots) return ESP_ERR_INVALID_STATE;

    char nk[PROFILE_KEY_MAX];
    if (!normalise_key(key, nk, sizeof(nk))) return ESP_ERR_INVALID_ARG;

    int idx = find_slot(nk);
    if (idx < 0) return ESP_ERR_NOT_FOUND;

    s_slots[idx] = s_slots[--s_count];   /* order carries no meaning */
    s_dirty++;
    return ESP_OK;
}

size_t   profile_count(void)       { return s_count; }
bool     profile_is_dirty(void)    { return s_dirty > 0; }
uint32_t profile_dirty_count(void) { return s_dirty; }

esp_err_t profile_clear(void)
{
    if (!s_slots) return ESP_ERR_INVALID_STATE;
    s_free_seq = 0;
    memset(s_has_vec, 0, sizeof(s_has_vec));
    s_count = 0;
    s_dirty++;
    return profile_flush();
}

void profile_store_set_query_ranking(bool enabled) { s_query_ranking = enabled; }
bool profile_store_query_ranking(void)             { return s_query_ranking; }

void profile_store_set_flush_threshold(uint32_t sets)
{
    s_flush_threshold = sets ? sets : 1;
}
uint32_t profile_store_flush_threshold(void) { return s_flush_threshold; }
uint32_t profile_store_flush_count(void)     { return s_flush_count; }

uint32_t profile_store_set_count(void) { return s_sets; }
uint32_t profile_store_overwrite_count(void) { return s_overwrites; }

void profile_store_reset_stats(void)
{
    s_sets = 0;
    s_overwrites = 0;
    s_flush_count = 0;
    for (size_t i = 0; i < s_count; i++) s_slots[i].hits = 0;
}

/**
 * Flush if the buffered-write threshold has been reached. Callers use this
 * after a set so the policy lives in one place.
 */
esp_err_t profile_flush_if_due(void)
{
    if (s_dirty >= s_flush_threshold) return profile_flush();
    return ESP_OK;
}

/* ------------------------------------------------------------------ render */

/* A value may begin with an ISO date, which is how a fact carries when it
   happened. Month precision ("2023-07") and year precision ("2023") are
   accepted and padded, because the model writes them when the conversation is
   that vague and treating them as undated sorted them after everything dated,
   which put a July fact behind an October one. */
/* Precision of a leading date: 0 none, 4 year, 7 month, 10 day. */
static int value_date_prec(const char *v)
{
    if (!v) return 0;
    for (int n = 0; n < 4; n++) if (v[n] < '0' || v[n] > '9') return 0;
    if (!(v[4] == '-' && v[5] >= '0' && v[5] <= '9' && v[6] >= '0' && v[6] <= '9'))
        return 4;
    if (!(v[7] == '-' && v[8] >= '0' && v[8] <= '9' && v[9] >= '0' && v[9] <= '9'))
        return 7;
    return 10;
}

/* A partial date denotes an interval, so a range test has to compare against
   its ends. "2023" covers all of 2023 and must match a range over that year;
   padding it to 2023-00-00 and comparing directly excluded it. */
static void value_date_span(const char *v, char lo[11], char hi[11])
{
    int prec = value_date_prec(v);
    memcpy(lo, "0000-00-00", 11);
    memcpy(hi, "9999-99-99", 11);
    if (prec == 0) return;
    memcpy(lo, v, 4); memcpy(hi, v, 4);
    if (prec == 4) {
        memcpy(lo + 4, "-01-01", 7);
        memcpy(hi + 4, "-12-31", 7);
        return;
    }
    memcpy(lo + 4, v + 4, 3); memcpy(hi + 4, v + 4, 3);
    if (prec == 7) {
        memcpy(lo + 7, "-01", 4);
        memcpy(hi + 7, "-31", 4);
        return;
    }
    memcpy(lo + 7, v + 7, 3); lo[10] = '\0';
    memcpy(hi + 7, v + 7, 3); hi[10] = '\0';
}

static bool value_date(const char *v, char out[11])
{
    if (!v) return false;
    for (int n = 0; n < 4; n++) {
        if (v[n] < '0' || v[n] > '9') return false;
    }
    memcpy(out, v, 4);
    out[4] = '-';

    bool has_month = (v[4] == '-' && v[5] >= '0' && v[5] <= '9'
                                  && v[6] >= '0' && v[6] <= '9');
    if (!has_month) {
        memcpy(out + 5, "00-00", 6);           /* year precision */
        return true;
    }
    memcpy(out + 5, v + 5, 2);
    out[7] = '-';

    bool has_day = (v[7] == '-' && v[8] >= '0' && v[8] <= '9'
                                && v[9] >= '0' && v[9] <= '9');
    if (!has_day) {
        memcpy(out + 8, "00", 3);              /* month precision */
        return true;
    }
    memcpy(out + 8, v + 8, 2);
    out[10] = '\0';
    return true;
}


/* ------------------------------------------------------------- grouping */

/* Facts about one storyline arrive under sibling keys: adoption,
   adoption_event, adoption_applied, adoption_mentor, adoption_interview. Shown
   as separate lines scattered through a flat list they are five similar facts
   with no order, and the model picks among them badly. The group key is the
   person plus the subtopic up to its first underscore, which brings siblings
   together. */
/* The part of a key that the group header does not already carry. A group of
   nate.favorite_movie, nate.favorite_dessert and nate.favorite_game renders
   under one "nate.favorite" header, and printing only the values leaves three
   bare strings with no way to tell which is the film and which is the game.
   Asked for the favourite game, a reader picks one of the three. */
static const char *key_suffix(const char *key, const char *gk)
{
    size_t n = strlen(gk);
    if (strncmp(key, gk, n) != 0) return NULL;
    const char *rest = key + n;
    while (*rest == '_' || *rest == '.') rest++;
    return *rest ? rest : NULL;
}

static void group_key(const char *key, char *out, size_t out_size)
{
    size_t w = 0;
    if (profile_key_is_free(key)) {        /* unique: groups with nothing */
        snprintf(out, out_size, "%s", key);
        return;
    }
    const char *p = key;
    for (; *p && *p != '.' && w + 1 < out_size; p++) out[w++] = *p;   /* person */
    if (*p == '.' && w + 1 < out_size) {
        out[w++] = *p++;
        for (; *p && *p != '_' && w + 1 < out_size; p++) out[w++] = *p;
    }
    out[w] = '\0';
}

/* Sort key for ordering within a group: a dated fact sorts by its date, an
   undated one sorts last so the sequence reads forward. */
static void order_key(const profile_slot_t *s, char out[11])
{
    if (!value_date(s->value, out)) {
        memcpy(out, "9999-99-99", 11);
    }
}

size_t profile_search(char *buf, size_t size, const char *query, size_t top_k,
                      const char *since, const char *until)
{
    if (!buf || size == 0) return 0;
    buf[0] = '\0';
    if (!s_slots || s_count == 0) return 0;
    if (top_k == 0 || top_k > s_count) top_k = s_count;

    int64_t now = now_secs();
    static int  scores[PROFILE_MAX_SLOTS];
    static bool taken[PROFILE_MAX_SLOTS];
    static bool keep[PROFILE_MAX_SLOTS];

    for (size_t i = 0; i < s_count; i++) {
        taken[i] = false;
        keep[i]  = true;
        if (since || until) {
            if (value_date_prec(s_slots[i].value) == 0) {
                keep[i] = false;                 /* undated cannot match a range */
            } else {
                char lo[11], hi[11];
                value_date_span(s_slots[i].value, lo, hi);
                /* Overlap, not containment: a month-precision fact inside the
                   range counts even though its exact day is unknown. */
                if (since && strcmp(hi, since) < 0) keep[i] = false;
                if (until && strcmp(lo, until) > 0) keep[i] = false;
            }
        }
        /* Relevance is always used here: a search is a query by definition,
           independent of whether the ladder level ranks the prompt render. */
        int h = s_slots[i].hits > 10 ? 10 : (int)s_slots[i].hits;
        scores[i] = 100 * lexical_overlap(query, &s_slots[i])
                  + recency_bucket(now - s_slots[i].updated_ts)
                  + class_weight(s_slots[i].key)
                  + 2 * h;
    }

    size_t off = 0, emitted = 0;
    while (emitted < top_k) {
        int best = -1;
        for (size_t i = 0; i < s_count; i++) {
            if (!taken[i] && keep[i] && (best < 0 || scores[i] > scores[best])) {
                best = (int)i;
            }
        }
        if (best < 0) break;
        taken[best] = true;

        /* A fact stored without a key prints as itself; the handle the table
           needed is not something the reader should see. */
        int n = profile_key_is_free(s_slots[best].key)
              ? snprintf(buf + off, size - off, "- %s\n", s_slots[best].value)
              : snprintf(buf + off, size - off, "- %s: %s\n",
                         s_slots[best].key, s_slots[best].value);
        if (n < 0 || (size_t)n >= size - off) break;
        off += (size_t)n;
        emitted++;
        if (s_slots[best].hits < UINT32_MAX) s_slots[best].hits++;
    }

    buf[off] = '\0';
    return off;
}

size_t profile_render(char *buf, size_t size, size_t budget, const char *query)
{
    return profile_render_counted(buf, size, budget, query, NULL, NULL);
}

typedef struct {
    int scores[PROFILE_MAX_SLOTS];
    bool taken[PROFILE_MAX_SLOTS];
} render_work_t;

static size_t render_slots(char *buf, size_t size, size_t budget, const char *query,
                           size_t *out_shown, size_t *out_total,
                           profile_slot_t *slots, size_t count, render_work_t *work,
                           profile_decision_fn report, void *ctx)
{
    if (out_shown) *out_shown = 0;
    if (out_total) *out_total = slots ? count : 0;
    if (!buf || size == 0) return 0;
    buf[0] = '\0';
    if (!slots || count == 0) return 0;

    if (budget > size - 1) budget = size - 1;
    size_t shown = 0;

    int64_t now = now_secs();
    int *scores = work->scores;
    bool *taken = work->taken;

    for (size_t i = 0; i < count; i++) {
        scores[i] = slot_score(&slots[i], query, now);
        taken[i]  = false;
    }

    size_t off = 0;
    for (size_t picked = 0; picked < count; picked++) {
        int best = -1;
        for (size_t i = 0; i < count; i++) {
            if (!taken[i] && (best < 0 || scores[i] > scores[best])) best = (int)i;
        }
        if (best < 0) break;

        /* Gather every sibling of the winner, so a storyline is presented
           whole and in order rather than as scattered near-duplicates. */
        char gk[PROFILE_KEY_MAX];
        group_key(slots[best].key, gk, sizeof(gk));

        int members[PROFILE_MAX_SLOTS];
        size_t n_members = 0;
        for (size_t i = 0; i < count; i++) {
            if (taken[i]) continue;
            char k[PROFILE_KEY_MAX];
            group_key(slots[i].key, k, sizeof(k));
            if (strcmp(k, gk) == 0) members[n_members++] = (int)i;
        }
        for (size_t i = 0; i < n_members; i++) taken[members[i]] = true;

        /* Chronological within the group: relevance chooses what to show,
           order decides how it reads. */
        for (size_t a = 1; a < n_members; a++) {
            int v = members[a];
            char ka[11]; order_key(&slots[v], ka);
            size_t b = a;
            while (b > 0) {
                char kb[11]; order_key(&slots[members[b - 1]], kb);
                if (strcmp(kb, ka) <= 0) break;
                members[b] = members[b - 1];
                b--;
            }
            members[b] = v;
        }

        if (n_members == 1) {
            const profile_slot_t *sl = &slots[members[0]];
            size_t need = strlen(sl->key) + strlen(sl->value) + 4;
            if (report) report(sl->key, scores[best], lexical_overlap(query, sl),
                               1, need, budget - off, ctx);
            if (off + need > budget) continue;
            int n = profile_key_is_free(sl->key)
                  ? snprintf(buf + off, size - off, "- %s\n", sl->value)
                  : snprintf(buf + off, size - off, "- %s: %s\n",
                             sl->key, sl->value);
            if (n < 0 || (size_t)n >= size - off) break;
            off += (size_t)n;
            shown++;
            if (slots[members[0]].hits < UINT32_MAX) slots[members[0]].hits++;
            continue;
        }

        /* A header once, then the members, which also costs fewer bytes than
           repeating the shared prefix on every line. */
        size_t need = strlen(gk) + 4;
        for (size_t i = 0; i < n_members; i++) {
            const char *sfx = key_suffix(slots[members[i]].key, gk);
            need += strlen(slots[members[i]].value) + 6
                  + (sfx ? strlen(sfx) + 2 : 0);
        }
        if (report) report(slots[best].key, scores[best], lexical_overlap(query, &slots[best]),
                           n_members, need, budget - off, ctx);
        if (off + need > budget) continue;

        int n = snprintf(buf + off, size - off, "- %s:\n", gk);
        if (n < 0 || (size_t)n >= size - off) break;
        off += (size_t)n;
        for (size_t i = 0; i < n_members; i++) {
            const profile_slot_t *sl = &slots[members[i]];
            /* Dropping the suffix saved the bytes of a repeated prefix and
               cost the label that made the fact answerable. Keeping it costs
               about eight bytes a line. */
            const char *sfx = key_suffix(sl->key, gk);
            n = sfx ? snprintf(buf + off, size - off, "    %s: %s\n",
                               sfx, sl->value)
                    : snprintf(buf + off, size - off, "    %s\n", sl->value);
            if (n < 0 || (size_t)n >= size - off) break;
            off += (size_t)n;
            shown++;
            if (slots[members[i]].hits < UINT32_MAX) slots[members[i]].hits++;
        }
    }

    buf[off] = '\0';
    if (out_shown) *out_shown = shown;
    return off;
}

size_t profile_render_counted(char *buf, size_t size, size_t budget,
                              const char *query,
                              size_t *out_shown, size_t *out_total)
{
    static render_work_t work;
    return render_slots(buf, size, budget, query, out_shown, out_total,
                        s_slots, s_count, &work, NULL, NULL);
}

esp_err_t profile_preview(char *buf, size_t size, size_t budget, const char *query,
                          size_t *shown, size_t *total, profile_decision_fn report,
                          void *ctx)
{
    if (!buf || !size) return ESP_ERR_INVALID_ARG;
    buf[0] = '\0';
    if (!s_slots) return ESP_ERR_INVALID_STATE;
    /* Serial printing may block. Do not reuse the agent's working arrays or
       let its next turn change the rows being explained during printing. */
    size_t count = s_count;
    struct preview {
        render_work_t work;
        profile_slot_t slots[];
    } *copy = PROF_ALLOC(sizeof(struct preview) + count * sizeof(profile_slot_t));
    if (!copy) return ESP_ERR_NO_MEM;
    if (count) memcpy(copy->slots, s_slots, count * sizeof(profile_slot_t));
    render_slots(buf, size, budget, query, shown, total, copy->slots, count,
                 &copy->work, report, ctx);
    free(copy);
    return ESP_OK;
}

#ifdef MIMI_MEMORY_EXPERIMENTS
#include "../../experiments/memory-evidence/profile_bench.inc"
#include "../../experiments/memory-mechanism/selector.inc"
#endif

/* ------------------------------------------------------------------- flush */

esp_err_t profile_flush(void)
{
    if (!s_slots) return ESP_ERR_INVALID_STATE;
    if (s_dirty == 0) return ESP_OK;

    char tmp[sizeof(s_path) + 8];
    snprintf(tmp, sizeof(tmp), "%s.tmp", s_path);

    FILE *f = fopen(tmp, "w");
    if (!f) {
        PROF_LOGW("cannot open %s", tmp);
        return ESP_FAIL;
    }
    for (size_t i = 0; i < s_count; i++) {
        fprintf(f, "%s\t%s\t%lld\t%u\n",
                s_slots[i].key, s_slots[i].value,
                (long long)s_slots[i].updated_ts, (unsigned)s_slots[i].hits);
    }
    if (fclose(f) != 0) {
        PROF_LOGW("cannot close %s", tmp);
        remove(tmp);
        return ESP_FAIL;
    }

    /* Rename is the atomic step: a power loss leaves the old file or the new
       one, never a half-written table. */
    remove(s_path);                 /* SPIFFS rename does not replace */
    if (rename(tmp, s_path) != 0) {
        PROF_LOGW("cannot rename %s -> %s", tmp, s_path);
        remove(tmp);
        return ESP_FAIL;
    }

    PROF_LOGI("flushed %d slots after %u changes", (int)s_count, (unsigned)s_dirty);
    s_dirty = 0;
    s_flush_count++;
    return ESP_OK;
}
