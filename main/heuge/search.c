#include "search.h"
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#if defined(ESP_PLATFORM) || defined(HEUGE_TEST_NVS)
#include "nvs.h"
#endif

// A threshold uses [lo,256), an interval [lo,hi). Both can invert labels.
// For packed records hi=0 denotes the implicit upper bound 256.
typedef struct {
    uint8_t lo, hi, invert;
} rule_t;
typedef struct {
    uint16_t bins[2][256];
    int count[2];
} split_t;
typedef struct {
    rule_t rule;
    int score, gap, correct[2];
} candidate_t;

static atomic_uint current;
static uint32_t previous;
static atomic_flag gate = ATOMIC_FLAG_INIT;
typedef struct {
    candidate_t choices[2];
    int winner, counts[2], trials;
    uint32_t train_id, valid_id;
    char task[17];
    uint32_t shadow_id;
    int shadow[2], totals[2];
} proposal_t;
static proposal_t pending;
#define STREAMS 4
typedef struct {
    char name[17], rows[81];
    int count;
    proposal_t candidate;
} stream_t;
static stream_t streams[STREAMS];

static uint32_t pack(rule_t r)
{
    return 0x48000000u | (unsigned)r.invert << 16 | (unsigned)r.hi << 8 | r.lo;
}

static rule_t unpack(uint32_t word)
{
    return (rule_t){word & 255, (word >> 8) & 255, (word >> 16) & 255};
}

static void format(rule_t r, char params[7])
{
    if (r.hi)
        snprintf(params, 7, "%02x%02x%02x", r.lo, r.hi, r.invert);
    else
        snprintf(params, 7, "%02x%02x", r.lo, r.invert);
}

bool heuge_active(char params[7])
{
    uint32_t word = atomic_load(&current);
    if (!word)
        return false;
    format(unpack(word), params);
    return true;
}

#if defined(ESP_PLATFORM) || defined(HEUGE_TEST_NVS)
static bool valid_word(uint32_t word)
{
    rule_t r = unpack(word);
    return !word || (pack(r) == word && r.lo && (!r.hi || r.lo < r.hi) && r.invert <= 1);
}
#endif

void heuge_restore(void)
{
    // Before registering any callers. Only approved records survive boot.
    memset(&pending, 0, sizeof(pending));
    memset(streams, 0, sizeof(streams));
    previous = 0;
    atomic_store(&current, 0);
#if defined(ESP_PLATFORM) || defined(HEUGE_TEST_NVS)
    nvs_handle_t h;
    if (nvs_open("heuge", NVS_READONLY, &h) != ESP_OK)
        return;
    uint64_t pair;
    esp_err_t err = nvs_get_u64(h, "rules_v1", &pair);
    nvs_close(h);
    if (err == ESP_OK && valid_word((uint32_t)pair) && valid_word(pair >> 32)) {
        previous = pair >> 32;
        atomic_store(&current, (uint32_t)pair);
    }
#endif
}

static bool publish(uint32_t next, uint32_t old)
{
#if defined(ESP_PLATFORM) || defined(HEUGE_TEST_NVS)
    // One NVS integer keeps both versions together on power loss.
    nvs_handle_t h;
    if (nvs_open("heuge", NVS_READWRITE, &h) != ESP_OK)
        return false;
    esp_err_t err = nvs_set_u64(h, "rules_v1", ((uint64_t)old << 32) | next);
    if (err == ESP_OK)
        err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK)
        return false;
#endif
    previous = old;
    atomic_store(&current, next);
    memset(&pending, 0, sizeof(pending));
    return true;
}

static int parse(const char *hex, split_t *s, uint32_t *id)
{
    if (!hex)
        return 0;
    size_t n = strlen(hex);
    if (!n || n % 4 || n > 1024 || strspn(hex, "0123456789abcdefABCDEF") != n)
        return 0;
    memset(s, 0, sizeof(*s));
    for (size_t i = 0; i < n; i += 4) {
        if (hex[i + 2] != '0' || hex[i + 3] > '1')
            return 0;
        int label = hex[i + 3] - '0';
        char byte[] = {hex[i], hex[i + 1], 0};
        int x = (int)strtol(byte, NULL, 16);
        s->bins[label][x]++;
        s->count[label]++;
    }
    // Catch accidental split reuse even if rows were reordered.
    uint32_t hash = 2166136261u;
    for (int y = 0; y < 2; y++)
        for (int x = 0; x < 256; x++)
            hash = (hash ^ s->bins[y][x]) * 16777619u;
    *id = hash;
    return s->count[0] && s->count[1];
}

// Maximize balanced accuracy. Between consecutive observed readings all
// cuts are equivalent on training data, so test only the central cut.
static int optimize(const split_t *s, candidate_t best[2])
{
    int trials = 0, left = -1, count = 0;
    uint8_t cuts[255], gaps[255];
    for (int x = 0; x < 256; x++) {
        if (!s->bins[0][x] && !s->bins[1][x])
            continue;
        if (left >= 0) {
            cuts[count] = (left + x + 1) / 2;
            gaps[count++] = x - left;
        }
        left = x;
    }
    int n0 = s->count[0], n1 = s->count[1], base = n0 * n1;
    // Prefix sums of weighted label differences let each interval cost O(1).
    int prefix[257] = {0};
    for (int x = 0; x < 256; x++)
        prefix[x + 1] = prefix[x] + n0 * s->bins[1][x] - n1 * s->bins[0][x];
    for (int i = 0; i < count; i++) {
        for (int j = i + 1; j <= count; j++) {
            int hi = j == count ? 256 : cuts[j];
            int delta = prefix[hi] - prefix[cuts[i]];
            int gap = j < count && gaps[j] < gaps[i] ? gaps[j] : gaps[i];
            candidate_t *c = &best[j < count];
            int score = base + abs(delta);
            trials += 2;
            if (delta && (score > c->score || (score == c->score && gap > c->gap))) {
                c->rule = (rule_t){cuts[i], hi == 256 ? 0 : hi, delta < 0};
                c->score = score;
                c->gap = gap;
            }
        }
    }
    return trials;
}

static void evaluate(candidate_t *c, const split_t *s, bool require_majority)
{
    c->score = c->correct[0] = c->correct[1] = 0;
    if (!c->rule.lo)
        return;
    rule_t r = c->rule;
    for (int x = 0; x < 256; x++) {
        int label = (x >= r.lo && (!r.hi || x < r.hi)) ^ r.invert;
        c->correct[label] += s->bins[label][x];
    }
    if (!require_majority || (2 * c->correct[0] > s->count[0] && 2 * c->correct[1] > s->count[1]))
        c->score = c->correct[0] * s->count[1] + c->correct[1] * s->count[0];
}

static void report(char *out, size_t size)
{
    candidate_t *a = &pending.choices[0], *b = &pending.choices[1];
    candidate_t *c = &pending.choices[pending.winner];
    char params[7];
    format(c->rule, params);
    snprintf(out, size,
             "{\"state\":\"pending\",\"model\":\"%s\",\"params\":\"%s\","
             "\"trials\":%d,\"classes\":[%d,%d],\"threshold\":[%d,%d],\"interval\":[%d,%d]}",
             c->rule.hi ? "interval" : "threshold", params, pending.trials, pending.counts[0],
             pending.counts[1], a->correct[0], a->correct[1], b->correct[0], b->correct[1]);
    if (pending.task[0]) {
        size_t n = strlen(out) - 1;
        snprintf(out + n, size - n, ",\"task\":\"%s\",\"shadow\":[%d,%d],\"shadow_classes\":[%d,%d]}",
                 pending.task, pending.shadow[0], pending.shadow[1], pending.totals[0],
                 pending.totals[1]);
    }
}

static const char *select_rule(const char *train, const char *valid, proposal_t *result, int min_count)
{
    split_t split;
    uint32_t a, b;
    candidate_t choices[2] = {0};
    if (!parse(train, &split, &a))
        return "invalid_samples";
    if (split.count[0] < min_count || split.count[1] < min_count)
        return "insufficient_classes";
    int trials = optimize(&split, choices);
    if (!parse(valid, &split, &b))
        return "invalid_samples";
    if (a == b)
        return "reused_split";
    if (split.count[0] < min_count || split.count[1] < min_count)
        return "insufficient_classes";
    if (result->trials)
        return result->train_id == a && result->valid_id == b ? NULL : "review_pending";
    evaluate(&choices[0], &split, true);
    evaluate(&choices[1], &split, true);
    int winner = choices[1].score > choices[0].score;
    if (!choices[winner].score)
        return "no_fit";
    if (pack(choices[winner].rule) == atomic_load(&current))
        return "already_active";
    result->winner = winner;
    result->train_id = a;
    result->valid_id = b;
    result->trials = trials;
    memcpy(result->choices, choices, sizeof(choices));
    memcpy(result->counts, split.count, sizeof(split.count));
    return NULL;
}

// All accesses are under gate. Keep the first twelve observations frozen
// while the next eight arrive. Neither predictions nor messages enter here.
static bool valid_task(const char *task)
{
    return task && task[0] >= 'a' && task[0] <= 'z' && strlen(task) <= 16 &&
           strspn(task, "abcdefghijklmnopqrstuvwxyz0123456789_-") == strlen(task);
}

static const char *collect(const char *task, const char *sample, char *out, size_t size)
{
    if (!valid_task(task) || !sample || strlen(sample) != 4 ||
        strspn(sample, "0123456789abcdefABCDEF") != 4 || sample[2] != '0' || sample[3] > '1')
        return "invalid_observation";
    stream_t *s = NULL;
    for (size_t i = 0; i < STREAMS; i++) {
        if (!strcmp(streams[i].name, task)) {
            s = &streams[i];
            break;
        }
        if (!streams[i].name[0] && !s)
            s = &streams[i];
    }
    if (!s)
        return "history_full";
    if (pending.trials && (s->count == 19 || !strcmp(pending.task, task)))
        return "review_pending";
    strcpy(s->name, task);
    memcpy(s->rows + 4 * s->count++, sample, 4);
    s->rows[4 * s->count] = 0;
    const char *reason = NULL;
    if (s->count == 12) {
        char train[33] = {0};
        memcpy(train, s->rows, 32);
        reason = select_rule(train, s->rows + 32, &s->candidate, 2);
    } else if (s->count == 20) {
        proposal_t *p = &s->candidate;
        split_t test;
        candidate_t next = {.rule = p->choices[p->winner].rule},
                    old = {.rule = unpack(atomic_load(&current))};
        if (!parse(s->rows + 48, &test, &p->shadow_id) || test.count[0] < 2 || test.count[1] < 2)
            reason = "insufficient_classes";
        else if (p->shadow_id == p->train_id)
            reason = "reused_split";
        else {
            evaluate(&next, &test, true);
            evaluate(&old, &test, false);
            if (pack(next.rule) == atomic_load(&current))
                reason = "already_active";
            else if (next.score < old.score || 4 * next.correct[0] < 3 * test.count[0] ||
                     4 * next.correct[1] < 3 * test.count[1])
                reason = "shadow_failed";
            else {
                strcpy(p->task, task);
                for (int i = 0; i < 2; i++) {
                    p->shadow[i] = next.correct[i];
                    p->totals[i] = test.count[i];
                }
                pending = *p;
                memset(s, 0, sizeof(*s));
                report(out, size);
                return NULL;
            }
        }
    }
    if (reason) {
        // Keep the newest eight for training. Require fresh validation and shadow data.
        memmove(s->rows, s->rows + 4 * (s->count - 8), 32);
        memset(s->rows + 32, 0, sizeof(s->rows) - 32);
        s->count = 8;
        memset(&s->candidate, 0, sizeof(s->candidate));
    }
    snprintf(out, size,
             "{\"task\":\"%s\",\"state\":\"%s\",\"samples\":%d,\"remaining\":%d,\"reason\":\"%s\"}",
             task, s->count >= 12 ? "shadow" : "collecting", s->count,
             (s->count >= 12 ? 20 : 12) - s->count, reason ? reason : "");
    return NULL;
}

int heuge_observe(const char *task, const char *sample, char *out, size_t size)
{
    if (!out || size < 256)
        return 1;
    if (atomic_flag_test_and_set(&gate)) {
        snprintf(out, size, "{\"error\":\"busy\"}");
        return 1;
    }
    const char *err = collect(task, sample, out, size);
    if (err)
        snprintf(out, size, "{\"error\":\"%s\"}", err);
    atomic_flag_clear(&gate);
    return err != NULL;
}

static void history(void)
{
    const char *sep = "";
    printf("HEUGE {\"history\":[");
    for (size_t i = 0; i < STREAMS; i++) {
        stream_t *s = &streams[i];
        if (!s->name[0])
            continue;
        printf("%s{\"task\":\"%s\",\"samples\":%d,\"state\":\"%s\"}", sep, s->name, s->count,
               s->count >= 12 ? "shadow" : "collecting");
        sep = ",";
    }
    puts("]}");
}

int heuge_build(const char *train, const char *valid, char *out, size_t size)
{
    if (!out || size < 192)
        return 1;
    if (atomic_flag_test_and_set(&gate)) {
        snprintf(out, size, "{\"error\":\"busy\"}");
        return 1;
    }
    const char *error = pending.task[0] ? "review_pending" : select_rule(train, valid, &pending, 1);
    if (error)
        snprintf(out, size, "{\"error\":\"%s\"}", error);
    else
        report(out, size);
    atomic_flag_clear(&gate);
    return error != NULL;
}

static const char *review(const char *params, const char *holdout)
{
    if (!pending.trials)
        return "no_pending";
    rule_t r = pending.choices[pending.winner].rule;
    char expected[7];
    format(r, expected);
    if (strcmp(params, expected))
        return "stale_candidate";
    if (!holdout) {
        memset(&pending, 0, sizeof(pending));
        return NULL;
    }
    split_t test;
    uint32_t id;
    if (!parse(holdout, &test, &id))
        return "invalid_samples";
    if (id == pending.train_id || id == pending.valid_id || (pending.task[0] && id == pending.shadow_id))
        return "reused_split";
    candidate_t next = {.rule = r}, old = {.rule = unpack(atomic_load(&current))};
    evaluate(&next, &test, true);
    evaluate(&old, &test, false);
    if (!next.score || next.score < old.score) {
        memset(&pending, 0, sizeof(pending));
        return "holdout_failed";
    }
    return publish(pack(r), atomic_load(&current)) ? NULL : "storage_error";
}

int heuge_owner(int argc, char **argv)
{
    if (atomic_flag_test_and_set(&gate)) {
        puts("HEUGE {\"error\":\"busy\"}");
        return 1;
    }
    const char *err = NULL;
    if (argc == 2 && !strcmp(argv[1], "history")) {
        history();
        atomic_flag_clear(&gate);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "forget")) {
        err = "unknown_task";
        for (size_t i = 0; i < STREAMS; i++) {
            if (valid_task(argv[2]) && !strcmp(argv[2], streams[i].name)) {
                memset(&streams[i], 0, sizeof(streams[i]));
                err = NULL;
                break;
            }
        }
    } else if (argc == 4 && !strcmp(argv[1], "approve"))
        err = review(argv[2], argv[3]);
    else if (argc == 3 && !strcmp(argv[1], "reject"))
        err = review(argv[2], NULL);
    else if (argc == 2 && !strcmp(argv[1], "rollback")) {
        if (pending.trials)
            err = "review_pending";
        else if (!atomic_load(&current))
            err = "no_active";
        else if (!publish(previous, 0))
            err = "storage_error";
    } else if (argc != 2 || strcmp(argv[1], "status"))
        err = "usage";
    if (!err) {
        char params[7] = "", details[256] = "null";
        heuge_active(params);
        if (pending.trials)
            report(details, sizeof(details));
        printf("HEUGE {\"active\":\"%s\",\"previous\":%s,\"pending\":%s}\n", params,
               previous ? "true" : "false", details);
    } else
        printf("HEUGE {\"error\":\"%s\"}\n", err);
    atomic_flag_clear(&gate);
    return err != NULL;
}
