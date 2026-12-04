/* Included by profile_store.c only in the experiment build. Uses the actual
 * render functions with temporary in-RAM fixtures; never writes SPIFFS.
 * Run on an idle board. Serial output and fixture/reset work are outside timing.
 */
#ifdef ESP_PLATFORM
#include "esp_timer.h"
#else
#include <sys/time.h>
#endif

static int64_t bench_clock_us(void)
{
#ifdef ESP_PLATFORM
    return esp_timer_get_time();
#else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
#endif
}

static uint32_t bench_hash(const char *s, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ (unsigned char)s[i]) * 16777619u;
    return h;
}

/* Idle-board evaluation: query order must not accumulate renderer hits. */
size_t profile_eval_render(char *buf, size_t size, size_t budget, const char *query)
{
    uint32_t hits[PROFILE_MAX_SLOTS];
    for (size_t i = 0; i < s_count; i++) hits[i] = s_slots[i].hits;
    size_t n = profile_render(buf, size, budget, query);
    for (size_t i = 0; i < s_count; i++) s_slots[i].hits = hits[i];
    return n;
}

int profile_bench_run(unsigned count, unsigned budget, bool vector,
                      bool grouped, unsigned repeats)
{
    if (!s_slots || count < 1 || count > PROFILE_MAX_SLOTS || budget < 32 ||
        budget > 8192 || repeats < 1 || repeats > 500) return 1;
    profile_slot_t *fixture = PROF_ALLOC(sizeof(*fixture) * PROFILE_MAX_SLOTS);
    int8_t *vectors = PROF_ALLOC(PROFILE_MAX_SLOTS * PROFILE_EMBED_DIM);
    char *buf = PROF_ALLOC(budget + 1);
    int64_t *times = PROF_ALLOC(sizeof(*times) * repeats);
    if (!fixture || !vectors || !buf || !times) {
        free(fixture); free(vectors); free(buf); free(times); return 2;
    }
    int8_t query_vec[PROFILE_EMBED_DIM];
    uint32_t random = 20260927u;
    for (unsigned i = 0; i < PROFILE_MAX_SLOTS * PROFILE_EMBED_DIM; i++) {
        random = 1664525u * random + 1013904223u;
        vectors[i] = (int8_t)((int)((random >> 24) % 255) - 127);
    }
    memcpy(query_vec, vectors, sizeof(query_vec));
    const int64_t now = now_secs();
    for (unsigned i = 0; i < count; i++) {
        if (grouped) snprintf(fixture[i].key, sizeof(fixture[i].key),
                              "p%02u.topic_event%03u", i / 8, i);
        else snprintf(fixture[i].key, sizeof(fixture[i].key), "p%03u.fact", i);
        snprintf(fixture[i].value, sizeof(fixture[i].value),
                 "2023-07-%02u Person %03u visited %s and recorded item %03u during the afternoon.",
                 i % 28 + 1, i, i % 3 ? "London" : "Oxford", i);
        fixture[i].updated_ts = now - (int64_t)(i % 23) * 3600;
        fixture[i].hits = i % 11;
    }
    profile_slot_t *saved_slots = s_slots;
    int8_t *saved_vecs = s_vecs;
    const size_t saved_count = s_count;
    const bool saved_ranking = s_query_ranking;
    bool saved_has[PROFILE_MAX_SLOTS];
    memcpy(saved_has, s_has_vec, sizeof(saved_has));
    s_slots = fixture; s_vecs = vectors; s_count = count; s_query_ranking = true;
    memset(s_has_vec, 1, sizeof(s_has_vec));
    size_t bytes = 0, min_bytes = budget + 1, max_bytes = 0;
    uint32_t hash = 0;
    bool stable = true, bounded = true;
    for (unsigned r = 0; r < repeats + 20; r++) {
        for (unsigned i = 0; i < count; i++) fixture[i].hits = i % 11;
        const int64_t t0 = bench_clock_us();
        bytes = vector ? profile_render_by_vector(buf, budget + 1, budget,
                                                  query_vec, PROFILE_EMBED_DIM)
                       : profile_render(buf, budget + 1, budget, "Oxford afternoon");
        const int64_t elapsed = bench_clock_us() - t0;
        const uint32_t h = bench_hash(buf, bytes);
        if (!r) hash = h;
        else if (hash != h) stable = false;
        if (bytes > budget || strlen(buf) != bytes) bounded = false;
        if (r >= 20) {
            times[r - 20] = elapsed;
            if (bytes < min_bytes) min_bytes = bytes;
            if (bytes > max_bytes) max_bytes = bytes;
        }
    }
    /* Restore every global changed by the fixture before emitting output. */
    s_slots = saved_slots; s_vecs = saved_vecs; s_count = saved_count;
    s_query_ranking = saved_ranking;
    memcpy(s_has_vec, saved_has, sizeof(saved_has));
    free(fixture); free(vectors); free(buf);
    const size_t report_size = 1024 + repeats * 24;
    char *report = PROF_ALLOC(report_size);
    if (!report) { free(times); return 2; }
    size_t pos = (size_t)snprintf(report, report_size, "BENCH {\"kind\":\"render_microbench\",\"n\":%u,\"budget\":%u,"
           "\"mode\":\"%s\",\"fixture\":\"%s\",\"warmup\":20,\"repeats\":%u,"
           "\"min_bytes\":%u,\"max_bytes\":%u,\"output_fnv\":\"%08x\","
           "\"stable\":%s,\"bounded\":%s,\"slot_table_bytes\":%u,"
           "\"vector_table_bytes\":%u,\"samples_us\":[",
           count, budget, vector ? "vector" : "lexical", grouped ? "grouped" : "flat", repeats,
           (unsigned)min_bytes, (unsigned)max_bytes, (unsigned)hash,
           stable ? "true" : "false", bounded ? "true" : "false",
           (unsigned)(sizeof(profile_slot_t) * PROFILE_MAX_SLOTS),
           PROFILE_MAX_SLOTS * PROFILE_EMBED_DIM);
    for (unsigned r = 0; r < repeats; r++)
        pos += (size_t)snprintf(report + pos, report_size - pos, "%s%lld", r ? "," : "", (long long)times[r]);
    snprintf(report + pos, report_size - pos, "]}");
    printf("%s\n", report); /* One stdio call prevents log insertion between samples. */
    free(report); free(times);
    return bounded && stable ? 0 : 3;
}
