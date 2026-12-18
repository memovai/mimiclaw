/* Host tests for the slotted profile store.
 *
 * Build and run:  test/host/run_tests.sh
 *
 * These cover the properties the design actually claims, so a regression in
 * any of them invalidates a claim in docs/design/slotted-memory.md.
 */

#include "profile_store.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

static int g_fail;
static int g_run;

#define CHECK(cond, ...) do {                                       \
    g_run++;                                                        \
    if (!(cond)) {                                                  \
        g_fail++;                                                   \
        printf("  FAIL %s:%d  ", __FILE__, __LINE__);               \
        printf(__VA_ARGS__); printf("\n");                          \
    }                                                               \
} while (0)

#define TEST(name) static void name(void)

static const char *TMP = "/tmp/mimi_profile_test.tsv";

static void fresh(void)
{
    profile_store_deinit();
    remove(TMP);
    { char t[160]; snprintf(t, sizeof(t), "%s.tmp", TMP); remove(t); }
    profile_store_set_path(TMP);
    profile_store_init();
}

/* ---------------------------------------------------------------------- */

TEST(test_set_get_roundtrip)
{
    fresh();
    CHECK(profile_set("work.role", "SWE at Acme") == ESP_OK, "set failed");

    char v[PROFILE_VAL_MAX];
    CHECK(profile_get("work.role", v, sizeof(v)) == ESP_OK, "get failed");
    CHECK(strcmp(v, "SWE at Acme") == 0, "got '%s'", v);
    CHECK(profile_count() == 1, "count=%zu", profile_count());
}

/* The central claim: an update REPLACES, so memory is O(schema) not
   O(history), and two contradicting facts cannot coexist. */
TEST(test_update_replaces_not_appends)
{
    fresh();
    profile_set("work.role", "SWE at Acme");
    profile_set("work.role", "Staff SWE at Globex");
    profile_set("work.role", "Director at Initech");

    CHECK(profile_count() == 1, "three writes to one key made %zu slots",
          profile_count());

    char v[PROFILE_VAL_MAX];
    profile_get("work.role", v, sizeof(v));
    CHECK(strcmp(v, "Director at Initech") == 0, "stale value '%s'", v);
}

/* Keys normalise, so the model writing "Work.Role" does not fork the slot. */
TEST(test_key_normalisation)
{
    fresh();
    profile_set("Work.Role", "a");
    profile_set("work.role", "b");
    profile_set("WORK.ROLE", "c");
    CHECK(profile_count() == 1, "case variants made %zu slots", profile_count());

    profile_set("user name", "eric");          /* space -> underscore */
    char v[PROFILE_VAL_MAX];
    CHECK(profile_get("user_name", v, sizeof(v)) == ESP_OK, "space not folded");

    CHECK(profile_set("", "x") == ESP_ERR_INVALID_ARG, "empty key accepted");
    CHECK(profile_set("!!!", "x") == ESP_ERR_INVALID_ARG, "junk key accepted");
}

/* Values must survive the TSV round trip. */
TEST(test_value_sanitisation_and_persistence)
{
    fresh();
    profile_set("note.x", "line1\nline2\tcol");
    CHECK(profile_flush() == ESP_OK, "flush failed");

    profile_store_deinit();
    profile_store_set_path(TMP);
    profile_store_init();

    char v[PROFILE_VAL_MAX];
    CHECK(profile_get("note.x", v, sizeof(v)) == ESP_OK, "lost across reload");
    CHECK(strchr(v, '\n') == NULL && strchr(v, '\t') == NULL,
          "separators survived: '%s'", v);
    CHECK(strcmp(v, "line1 line2 col") == 0, "got '%s'", v);
}

TEST(test_persistence_roundtrip)
{
    fresh();
    for (int i = 0; i < 20; i++) {
        char k[32], v[64];
        snprintf(k, sizeof(k), "topic%d.sub", i);
        snprintf(v, sizeof(v), "value number %d", i);
        profile_set(k, v);
    }
    size_t before = profile_count();
    profile_flush();

    profile_store_deinit();
    profile_store_set_path(TMP);
    profile_store_init();

    CHECK(profile_count() == before, "%zu slots became %zu",
          before, profile_count());
    char v[PROFILE_VAL_MAX];
    profile_get("topic7.sub", v, sizeof(v));
    CHECK(strcmp(v, "value number 7") == 0, "got '%s'", v);
}

/* Long keys and values must be truncated, never overflow. */
TEST(test_oversize_inputs_are_clamped)
{
    fresh();
    char big_key[512], big_val[4096];
    memset(big_key, 'k', sizeof(big_key) - 1); big_key[sizeof(big_key) - 1] = '\0';
    memset(big_val, 'v', sizeof(big_val) - 1); big_val[sizeof(big_val) - 1] = '\0';

    CHECK(profile_set(big_key, big_val) == ESP_OK, "oversize set failed");

    char v[PROFILE_VAL_MAX];
    char k[PROFILE_KEY_MAX];
    memset(k, 'k', sizeof(k) - 1); k[sizeof(k) - 1] = '\0';
    CHECK(profile_get(k, v, sizeof(v)) == ESP_OK, "truncated key not findable");
    CHECK(strlen(v) == PROFILE_VAL_MAX - 1, "value len %zu", strlen(v));
}

/* The table is bounded: writing past capacity evicts, never grows. */
TEST(test_capacity_is_bounded)
{
    fresh();
    for (int i = 0; i < PROFILE_MAX_SLOTS + 50; i++) {
        char k[32];
        snprintf(k, sizeof(k), "misc.k%d", i);
        profile_set(k, "v");
    }
    CHECK(profile_count() == PROFILE_MAX_SLOTS,
          "count %zu exceeds cap %d", profile_count(), PROFILE_MAX_SLOTS);
}

/* Render must never exceed the byte budget it is given. */
TEST(test_render_respects_budget)
{
    fresh();
    for (int i = 0; i < 60; i++) {
        char k[32], v[64];
        snprintf(k, sizeof(k), "topic%d.sub", i);
        snprintf(v, sizeof(v), "a reasonably long value for slot %d", i);
        profile_set(k, v);
    }

    char buf[8192];
    size_t budgets[] = { 0, 1, 16, 64, 256, 1024, 4096 };
    for (size_t i = 0; i < sizeof(budgets) / sizeof(budgets[0]); i++) {
        size_t n = profile_render(buf, sizeof(buf), budgets[i], NULL);
        CHECK(n <= budgets[i], "budget %zu produced %zu bytes", budgets[i], n);
        CHECK(strlen(buf) == n, "length disagrees with return at budget %zu",
              budgets[i]);
    }
}

/* A tiny buffer must clamp the budget rather than overflow. */
TEST(test_render_respects_buffer_over_budget)
{
    fresh();
    for (int i = 0; i < 30; i++) {
        char k[32];
        snprintf(k, sizeof(k), "topic%d.sub", i);
        profile_set(k, "some value here");
    }
    char small[64];
    memset(small, 0x7f, sizeof(small));
    size_t n = profile_render(small, sizeof(small), 100000, NULL);
    CHECK(n < sizeof(small), "wrote %zu into a %zu buffer", n, sizeof(small));
    CHECK(small[sizeof(small) - 1] == 0x7f || small[n] == '\0',
          "buffer not terminated safely");
}

/* The mechanism the chapter measures: the same store renders differently
   for different queries, because relevance outranks the default order. */
TEST(test_render_is_query_sensitive)
{
    fresh();
    profile_set("health.diet",  "vegetarian, allergic to peanuts");
    profile_set("work.role",    "software engineer at Acme");
    profile_set("pref.music",   "jazz and ambient");
    for (int i = 0; i < 40; i++) {          /* filler to force competition */
        char k[32];
        snprintf(k, sizeof(k), "misc.f%d", i);
        profile_set(k, "filler value");
    }

    char buf[256];
    profile_render(buf, sizeof(buf), 120, "what should I cook, any allergies?");
    CHECK(strstr(buf, "health.diet") != NULL,
          "diet slot missing for a food query:\n%s", buf);

    profile_render(buf, sizeof(buf), 120, "who do I work for these days?");
    CHECK(strstr(buf, "work.role") != NULL,
          "work slot missing for a work query:\n%s", buf);
}

/* Flush is atomic via rename, and a stale temp file must not be left behind. */
TEST(test_flush_is_atomic_and_clean)
{
    fresh();
    profile_set("a.b", "c");
    CHECK(profile_flush() == ESP_OK, "flush failed");

    char tmp[160];
    snprintf(tmp, sizeof(tmp), "%s.tmp", TMP);
    CHECK(access(tmp, F_OK) != 0, "temp file left behind");
    CHECK(access(TMP, F_OK) == 0, "target file missing");
}

/* Reads must not cost flash writes: rendering cannot dirty the table. */
TEST(test_render_does_not_dirty)
{
    fresh();
    profile_set("a.b", "c");
    profile_flush();
    CHECK(!profile_is_dirty(), "dirty right after flush");

    char buf[256];
    for (int i = 0; i < 50; i++) profile_render(buf, sizeof(buf), 200, "a");
    CHECK(!profile_is_dirty(), "%u renders dirtied the table",
          profile_dirty_count());
}

/* Writes buffer: N sets cost one flash write, not N. */
TEST(test_writes_buffer_before_flush)
{
    fresh();
    for (int i = 0; i < 25; i++) {
        char k[32];
        snprintf(k, sizeof(k), "topic%d.s", i);
        profile_set(k, "v");
    }
    CHECK(profile_dirty_count() == 25, "dirty=%u", profile_dirty_count());
    CHECK(access(TMP, F_OK) != 0, "flash written before flush");

    profile_flush();
    CHECK(profile_dirty_count() == 0, "still dirty after flush");
    CHECK(access(TMP, F_OK) == 0, "flush wrote nothing");
}

TEST(test_delete)
{
    fresh();
    profile_set("a.b", "1");
    profile_set("c.d", "2");
    profile_set("e.f", "3");
    CHECK(profile_delete("c.d") == ESP_OK, "delete failed");
    CHECK(profile_count() == 2, "count=%zu", profile_count());

    char v[PROFILE_VAL_MAX];
    CHECK(profile_get("c.d", v, sizeof(v)) == ESP_ERR_NOT_FOUND, "still there");
    CHECK(profile_get("a.b", v, sizeof(v)) == ESP_OK, "neighbour lost");
    CHECK(profile_get("e.f", v, sizeof(v)) == ESP_OK, "swapped slot lost");
    CHECK(profile_delete("zz.zz") == ESP_ERR_NOT_FOUND, "phantom delete ok'd");
}

/* A corrupt or truncated file must load what it can and drop the rest. */
TEST(test_malformed_file_is_survivable)
{
    profile_store_deinit();
    remove(TMP);
    FILE *f = fopen(TMP, "w");
    fprintf(f, "good.key\tgood value\t1700000000\t3\n");
    fprintf(f, "no tabs at all\n");
    fprintf(f, "missing.ts\tvalue\n");
    fprintf(f, "\n");
    fprintf(f, "another.key\tv2\t1700000001\t0\n");
    fclose(f);

    profile_store_set_path(TMP);
    CHECK(profile_store_init() == ESP_OK, "init failed on malformed file");

    char v[PROFILE_VAL_MAX];
    CHECK(profile_get("good.key", v, sizeof(v)) == ESP_OK, "lost good row");
    CHECK(strcmp(v, "good value") == 0, "got '%s'", v);
    CHECK(profile_get("another.key", v, sizeof(v)) == ESP_OK,
          "lost row after a malformed one");
    CHECK(profile_count() == 2, "count=%zu, expected 2", profile_count());
}

/* An over-long line must not desynchronise the reader. */
TEST(test_overlong_line_is_skipped_whole)
{
    profile_store_deinit();
    remove(TMP);
    FILE *f = fopen(TMP, "w");
    fprintf(f, "first.key\tfine\t1700000000\t0\n");
    fprintf(f, "huge.key\t");
    for (int i = 0; i < 4000; i++) fputc('x', f);
    fprintf(f, "\t1700000000\t0\n");
    fprintf(f, "last.key\talso fine\t1700000000\t0\n");
    fclose(f);

    profile_store_set_path(TMP);
    profile_store_init();

    char v[PROFILE_VAL_MAX];
    CHECK(profile_get("first.key", v, sizeof(v)) == ESP_OK, "lost first row");
    CHECK(profile_get("last.key", v, sizeof(v)) == ESP_OK,
          "reader desynchronised after an over-long line");
}

/* Clearing must empty the table and survive a reload, because experiments
   rely on it to stop one case answering another's probe. */
TEST(test_clear)
{
    fresh();
    profile_set("a.b", "1");
    profile_set("c.d", "2");
    CHECK(profile_clear() == ESP_OK, "clear failed");
    CHECK(profile_count() == 0, "count=%zu after clear", profile_count());

    char v[PROFILE_VAL_MAX];
    CHECK(profile_get("a.b", v, sizeof(v)) == ESP_ERR_NOT_FOUND, "slot survived");

    profile_store_deinit();
    profile_store_set_path(TMP);
    profile_store_init();
    CHECK(profile_count() == 0, "cleared slots came back after reload");
}

/* Search must reach past the prompt budget: that is its whole purpose. */
TEST(test_search_ignores_render_budget)
{
    fresh();
    /* One distinctive slot buried under many that share no words with the
       query, so what is measured is reach past the budget rather than the
       tokeniser. */
    profile_set("misc.needle", "the pangolin lives in Ouagadougou");
    for (int i = 0; i < 60; i++) {
        char k[32];
        snprintf(k, sizeof(k), "topic%d.sub", i);
        profile_set(k, "routine filler content");
    }
    char rendered[2048], found[2048];
    size_t shown = 0, total = 0;
    profile_render_counted(rendered, sizeof(rendered), 200, NULL, &shown, &total);
    CHECK(shown < total, "budget did not exclude anything (%zu of %zu)",
          shown, total);

    profile_search(found, sizeof(found), "pangolin", 5, NULL, NULL);
    CHECK(strstr(found, "misc.needle") != NULL,
          "search could not reach a slot the budget excluded:\n%s", found);
}

/* Search reports how many it returns and respects top_k. */
TEST(test_search_top_k)
{
    fresh();
    for (int i = 0; i < 40; i++) {
        char k[32];
        snprintf(k, sizeof(k), "misc.k%d", i);
        profile_set(k, "shared word here");
    }
    char buf[4096];
    size_t ks[] = {1, 3, 10};
    for (size_t i = 0; i < sizeof(ks) / sizeof(ks[0]); i++) {
        size_t k = ks[i];
        size_t n = profile_search(buf, sizeof(buf), "shared", k, NULL, NULL);
        size_t lines = 0;
        for (const char *p = buf; *p; p++) if (*p == '\n') lines++;
        CHECK(lines == k, "top_k=%zu produced %zu lines", k, lines);
        CHECK(n == strlen(buf), "length mismatch at top_k=%zu", k);
    }
}

/* A date range filters on the ISO prefix a dated fact carries. */
TEST(test_search_date_range)
{
    fresh();
    profile_set("a.early", "2023-01-15 went to Lisbon");
    profile_set("a.mid",   "2023-06-20 started pottery");
    profile_set("a.late",  "2023-11-02 moved to Berlin");
    profile_set("a.undated", "likes jazz");

    char buf[1024];
    profile_search(buf, sizeof(buf), "", 10, "2023-05-01", "2023-08-01");
    CHECK(strstr(buf, "a.mid") != NULL, "in-range fact missing:\n%s", buf);
    CHECK(strstr(buf, "a.early") == NULL, "fact before the range included");
    CHECK(strstr(buf, "a.late") == NULL, "fact after the range included");
    CHECK(strstr(buf, "a.undated") == NULL, "undated fact matched a range");

    profile_search(buf, sizeof(buf), "", 10, NULL, NULL);
    CHECK(strstr(buf, "a.undated") != NULL, "undated fact lost without a range");
}

/* The render must report what it could not fit, so the prompt can say so. */
TEST(test_render_counts_omissions)
{
    fresh();
    for (int i = 0; i < 50; i++) {
        char k[32];
        snprintf(k, sizeof(k), "topic%d.sub", i);
        profile_set(k, "a value of some length here");
    }
    char buf[4096];
    size_t shown = 0, total = 0;
    profile_render_counted(buf, sizeof(buf), 200, NULL, &shown, &total);
    CHECK(total == 50, "total reported %zu", total);
    CHECK(shown > 0 && shown < total, "shown=%zu of %zu at a 200 byte budget",
          shown, total);

    profile_render_counted(buf, sizeof(buf), sizeof(buf) - 1, NULL, &shown, &total);
    CHECK(shown == total, "a large budget still omitted (%zu of %zu)", shown, total);
}

/* Siblings of one storyline must render together, in date order, under a
   single header. Scattered near-duplicates are what the model picks among
   badly. */
TEST(test_render_groups_siblings_chronologically)
{
    fresh();
    profile_set("caroline.adoption_interview", "2023-10-20 completed agency interviews");
    profile_set("caroline.adoption",           "2023-05-25 started the adoption process");
    profile_set("caroline.adoption_event",     "2023-07-15 attended an adoption session");
    profile_set("caroline.job",                "works as a counsellor");

    char buf[2048];
    size_t n = profile_render(buf, sizeof(buf), sizeof(buf) - 1, "adoption");
    CHECK(n > 0, "nothing rendered");

    CHECK(strstr(buf, "- caroline.adoption:\n") != NULL,
          "no group header:\n%s", buf);
    const char *a = strstr(buf, "2023-05-25");
    const char *b = strstr(buf, "2023-07-15");
    const char *c = strstr(buf, "2023-10-20");
    CHECK(a && b && c, "a member went missing:\n%s", buf);
    CHECK(a < b && b < c, "group is not in date order:\n%s", buf);

    /* The unrelated single fact still renders on its own line. */
    CHECK(strstr(buf, "- caroline.job: works as a counsellor") != NULL,
          "singleton lost its inline form:\n%s", buf);
}

/* A group renders under a shared header, and printing only the values left the
   reader unable to tell which member answers which question. Profiling the
   benchmark put 36% of failures on exactly that: the store held the fact and
   the answer reported a different member of its group. */
TEST(test_group_members_keep_their_label)
{
    fresh();
    profile_set("nate.favorite_movie", "Inception");
    profile_set("nate.favorite_game",  "Xenoblade Chronicles");
    profile_set("nate.favorite_food",  "chocolate mousse");

    char buf[2048];
    size_t n = profile_render(buf, sizeof(buf), sizeof(buf) - 1, NULL);
    CHECK(n > 0, "nothing rendered");
    CHECK(strstr(buf, "- nate.favorite:\n") != NULL, "no group header:\n%s", buf);
    CHECK(strstr(buf, "game: Xenoblade Chronicles") != NULL,
          "member lost its label:\n%s", buf);
    CHECK(strstr(buf, "movie: Inception") != NULL,
          "member lost its label:\n%s", buf);
    CHECK(strstr(buf, "food: chocolate mousse") != NULL,
          "member lost its label:\n%s", buf);
}

/* A fact stored without a key must render as itself, group with nothing, and
   survive a reload without its generated handle being reissued. 10.4% of keyed
   facts were filed under the wrong person; a sentence carries its subject. */
TEST(test_free_form_facts)
{
    fresh();
    CHECK(profile_add("Melanie ran a charity race for mental health") == ESP_OK,
          "add failed");
    CHECK(profile_add("Melanie plays the violin to unwind") == ESP_OK,
          "add failed");
    CHECK(profile_add("") != ESP_OK, "empty fact accepted");
    CHECK(profile_count() == 2, "count is %zu", profile_count());

    char buf[1024];
    size_t n = profile_render(buf, sizeof(buf), sizeof(buf) - 1, NULL);
    CHECK(n > 0, "nothing rendered");
    CHECK(strstr(buf, "- Melanie ran a charity race for mental health") != NULL,
          "fact did not render as itself:\n%s", buf);
    CHECK(strstr(buf, "f.0") == NULL && strstr(buf, "f.1") == NULL,
          "the generated handle leaked into the prompt:\n%s", buf);
    CHECK(strstr(buf, "violin") != NULL, "second fact missing:\n%s", buf);

    /* Two free-form facts must not be gathered under a shared header. */
    CHECK(strstr(buf, ":\n    ") == NULL,
          "free-form facts were grouped:\n%s", buf);

    profile_flush();
    profile_store_deinit();
    profile_store_set_path(TMP);
    profile_store_init();
    CHECK(profile_count() == 2, "reload lost facts: %zu", profile_count());
    CHECK(profile_add("Caroline volunteers at a youth centre") == ESP_OK,
          "add after reload failed");
    CHECK(profile_count() == 3, "reissued a handle in use: %zu",
          profile_count());
}

/* A model writes a list more readily than a JSON array, but does not always put
   the line breaks in. One run wrote a paragraph a session and each became a
   single fact cut off at the value limit: 18 facts from 19 sessions. */
TEST(test_notes_split_into_facts)
{
    fresh();
    CHECK(profile_add_notes("- Melanie ran a charity race on 2023-05-20\n"
                            "- Caroline plays the violin\n"
                            "  * Melanie has a son called Oliver\n") == 3,
          "line splitting stored %zu", profile_count());
    CHECK(profile_count() == 3, "count is %zu", profile_count());

    /* One paragraph, no line breaks, several slots long. Built from the cap so
       the assertion does not go stale when the cap moves. */
    fresh();
    char para[PROFILE_VAL_MAX * 4];
    int w = snprintf(para, sizeof(para),
                     "Caroline attended an LGBTQ support group on 2023-05-07 "
                     "and found it powerful. ");
    while ((size_t)w < PROFILE_VAL_MAX * 2) {
        w += snprintf(para + w, sizeof(para) - w,
                      "Melanie ran a charity race for mental health and "
                      "realised self-care matters. ");
    }
    snprintf(para + w, sizeof(para) - w,
             "Caroline plays the violin to stay present.");
    int n = profile_add_notes(para);
    CHECK(n >= 3, "a paragraph of %d bytes became %d facts", w, n);
    char buf[2048];
    size_t r = profile_render(buf, sizeof(buf), sizeof(buf) - 1, NULL);
    CHECK(r > 0, "nothing rendered");
    CHECK(strstr(buf, "violin") != NULL,
          "the tail of the paragraph was dropped:\n%s", buf);
    CHECK(strstr(buf, "charity race") != NULL,
          "the middle of the paragraph was dropped:\n%s", buf);

    /* A single word longer than a slot must not loop forever or vanish. */
    fresh();
    char huge[400];
    memset(huge, 'x', sizeof(huge) - 1);
    huge[sizeof(huge) - 1] = '\0';
    n = profile_add_notes(huge);
    CHECK(n >= 1, "an over-long word stored nothing");
    CHECK(profile_count() >= 1, "count is %zu", profile_count());
}

/* Semantic ranking is what makes a bounded store usable once it holds more than
   it can show: on the growth-regime store at a 2.4 KB allowance, word overlap
   scored 49.34 and this 64.47, against 71.05 for showing all 17 KB. */
TEST(test_vector_ranking)
{
    fresh();
    profile_set("caroline.job",  "works as a counsellor");
    profile_set("melanie.pet",   "has a dog called Oscar");
    profile_set("caroline.music", "plays the violin");

    static int8_t v_job[PROFILE_EMBED_DIM], v_pet[PROFILE_EMBED_DIM];
    static int8_t v_music[PROFILE_EMBED_DIM], q[PROFILE_EMBED_DIM];
    for (size_t i = 0; i < PROFILE_EMBED_DIM; i++) {
        v_job[i]   = (i % 3 == 0) ? 100 : 0;
        v_pet[i]   = (i % 3 == 1) ? 100 : 0;
        v_music[i] = (i % 3 == 2) ? 100 : 0;
        q[i]       = (i % 3 == 1) ? 100 : 0;      /* nearest to the pet */
    }
    CHECK(profile_set_vector("caroline.job", v_job, PROFILE_EMBED_DIM) == ESP_OK,
          "set_vector failed");
    CHECK(profile_set_vector("melanie.pet", v_pet, PROFILE_EMBED_DIM) == ESP_OK,
          "set_vector failed");
    CHECK(profile_set_vector("caroline.music", v_music, PROFILE_EMBED_DIM) == ESP_OK,
          "set_vector failed");
    CHECK(profile_vector_count() == 3, "counted %zu vectors",
          profile_vector_count());
    CHECK(profile_set_vector("nobody.here", v_job, PROFILE_EMBED_DIM)
          == ESP_ERR_NOT_FOUND, "accepted a vector for a missing slot");
    CHECK(profile_set_vector("caroline.job", v_job, 8) == ESP_ERR_INVALID_ARG,
          "accepted the wrong dimension");

    /* Only the nearest fits, so it must be the one chosen. */
    char buf[64];
    size_t n = profile_render_by_vector(buf, sizeof(buf), 40, q,
                                        PROFILE_EMBED_DIM);
    CHECK(n > 0, "rendered nothing");
    CHECK(strstr(buf, "Oscar") != NULL,
          "the nearest fact was not chosen:\n%s", buf);

    /* No query, or the wrong size, falls back to the ordinary rendering. */
    char big[2048];
    size_t m = profile_render_by_vector(big, sizeof(big), sizeof(big) - 1, NULL, 0);
    CHECK(m > 0 && strstr(big, "counsellor") != NULL,
          "fallback lost the store:\n%s", big);

    /* A slot with no vector still has to rank, or a half-embedded store would
       render only its embedded half. */
    profile_set("melanie.book", "is reading Project Hail Mary");
    m = profile_render_by_vector(big, sizeof(big), sizeof(big) - 1, q,
                                 PROFILE_EMBED_DIM);
    CHECK(strstr(big, "Project Hail Mary") != NULL,
          "an unembedded slot was dropped:\n%s", big);

    profile_clear();
    CHECK(profile_vector_count() == 0, "clear left %zu vectors",
          profile_vector_count());
}

/* Grouping must not cost more bytes than the flat form it replaces. */
TEST(test_grouping_is_not_more_expensive)
{
    fresh();
    for (int i = 0; i < 6; i++) {
        char k[48], v[64];
        snprintf(k, sizeof(k), "caroline.project_step%d", i);
        snprintf(v, sizeof(v), "2023-0%d-01 did step %d of the project", i + 1, i);
        profile_set(k, v);
    }
    char buf[2048];
    size_t grouped = profile_render(buf, sizeof(buf), sizeof(buf) - 1, NULL);

    size_t flat = 0;
    for (int i = 0; i < 6; i++) {
        char k[48], v[64];
        snprintf(k, sizeof(k), "caroline.project_step%d", i);
        snprintf(v, sizeof(v), "2023-0%d-01 did step %d of the project", i + 1, i);
        flat += strlen(k) + strlen(v) + 4;
    }
    CHECK(grouped < flat, "grouped %zu bytes vs flat %zu", grouped, flat);
}

/* An undated member sorts last so the sequence still reads forward. */
TEST(test_undated_member_sorts_last)
{
    fresh();
    profile_set("m.trip_b", "2023-03-01 went to Osaka");
    profile_set("m.trip_a", "likes travelling");
    profile_set("m.trip_c", "2023-09-01 went to Bergen");

    char buf[1024];
    profile_render(buf, sizeof(buf), sizeof(buf) - 1, NULL);
    const char *mar = strstr(buf, "2023-03-01");
    const char *sep = strstr(buf, "2023-09-01");
    const char *und = strstr(buf, "likes travelling");
    CHECK(mar && sep && und, "member missing:\n%s", buf);
    CHECK(mar < sep && sep < und, "undated member did not sort last:\n%s", buf);
}

/* Month- and year-precision dates must sort with the full ones, not after
   them: a July fact was landing behind an October one. */
TEST(test_partial_dates_sort_correctly)
{
    fresh();
    profile_set("c.x_d", "2023-10-20 finished interviews");
    profile_set("c.x_a", "2023-05-25 started the process");
    profile_set("c.x_b", "2023-07 attended a seminar");
    profile_set("c.x_c", "2023-08 applied to agencies");
    profile_set("c.x_e", "undated note about the same thread");

    char buf[1024];
    profile_render(buf, sizeof(buf), sizeof(buf) - 1, NULL);
    const char *p05 = strstr(buf, "2023-05-25");
    const char *p07 = strstr(buf, "2023-07 ");
    const char *p08 = strstr(buf, "2023-08 ");
    const char *p10 = strstr(buf, "2023-10-20");
    const char *und = strstr(buf, "undated note");
    CHECK(p05 && p07 && p08 && p10 && und, "member missing:\n%s", buf);
    CHECK(p05 < p07 && p07 < p08 && p08 < p10,
          "partial dates out of order:\n%s", buf);
    CHECK(p10 < und, "undated member did not sort last:\n%s", buf);
}

/* A date range must also match month and year precision. */
TEST(test_search_range_matches_partial_dates)
{
    fresh();
    profile_set("a.m", "2023-07 a month-precision fact");
    profile_set("a.y", "2023 a year-precision fact");
    profile_set("a.out", "2024-02-01 out of range");

    char buf[1024];
    profile_search(buf, sizeof(buf), "", 10, "2023-01-01", "2023-12-31");
    CHECK(strstr(buf, "a.m") != NULL, "month precision excluded:\n%s", buf);
    CHECK(strstr(buf, "a.y") != NULL, "year precision excluded:\n%s", buf);
    CHECK(strstr(buf, "a.out") == NULL, "out-of-range fact included");
}

/* ---------------------------------------------------------------------- */

struct decisions { int count; };

static void check_decision(const char *leader, int score, int matches,
                           size_t members, size_t required, size_t left, void *ctx)
{
    struct decisions *d = ctx;
    if (d->count++ == 0) {
        CHECK(!strcmp(leader, "sam.favorite_book"), "wrong leader %s", leader);
        CHECK(members == 2 && required > left, "expected oversized pair");
        CHECK(matches == 1, "wrong match count %d", matches);
        CHECK(score >= 100, "query contribution missing");
    } else {
        CHECK(members == 1 && required <= left, "short slot should fit");
    }
}

TEST(test_preview)
{
    fresh();
    char preview[128], real[128];
    size_t shown, total;
    CHECK(profile_preview(preview, sizeof(preview), 20, NULL, &shown, &total,
                          NULL, NULL) == ESP_OK && !shown && !total && !*preview, "empty");
    profile_set("sam.favorite_book", "Dune");
    profile_set("sam.favorite_movie", "Heat");
    profile_set("basic.city", "Tokyo");
    unsigned dirty = profile_dirty_count();
    struct decisions d = {0};
    CHECK(profile_preview(preview, sizeof(preview), 20, "Dune", &shown, &total,
                          check_decision, &d) == ESP_OK, "preview");
    CHECK(shown == 1 && total == 3 && d.count == 2, "group counts");
    CHECK(!strcmp(preview, "- basic.city: Tokyo\n"), "got %s", preview);
    CHECK(profile_dirty_count() == dirty, "dirty changed");
    CHECK(profile_flush() == ESP_OK, "flush");
    FILE *f = fopen(TMP, "r");
    CHECK(f, "read slots");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            char *hits = strrchr(line, '\t');
            CHECK(hits && !strcmp(hits, "\t0\n"), "preview added hits");
        }
        fclose(f);
    }
    profile_render(real, sizeof(real), 20, "Dune");
    CHECK(!strcmp(real, preview), "preview differs from live render");
    CHECK(profile_preview(preview, sizeof(preview), 100, "Dune", &shown, &total,
                          NULL, NULL) == ESP_OK && shown == 3, "larger preview");
    profile_render(real, sizeof(real), 100, "Dune");
    CHECK(!strcmp(real, preview), "grouped render differs");
}

int main(void)
{
    struct { const char *name; void (*fn)(void); } tests[] = {
        { "read-only preview",            test_preview },
        { "set/get roundtrip",            test_set_get_roundtrip },
        { "update replaces, not appends", test_update_replaces_not_appends },
        { "key normalisation",            test_key_normalisation },
        { "value sanitisation",           test_value_sanitisation_and_persistence },
        { "persistence roundtrip",        test_persistence_roundtrip },
        { "oversize inputs clamped",      test_oversize_inputs_are_clamped },
        { "capacity bounded",             test_capacity_is_bounded },
        { "render respects budget",       test_render_respects_budget },
        { "render respects buffer",       test_render_respects_buffer_over_budget },
        { "render is query sensitive",    test_render_is_query_sensitive },
        { "flush atomic and clean",       test_flush_is_atomic_and_clean },
        { "render does not dirty",        test_render_does_not_dirty },
        { "writes buffer before flush",   test_writes_buffer_before_flush },
        { "delete",                       test_delete },
        { "malformed file survivable",    test_malformed_file_is_survivable },
        { "overlong line skipped",        test_overlong_line_is_skipped_whole },
        { "clear",                        test_clear },
        { "search ignores budget",        test_search_ignores_render_budget },
        { "search top_k",                 test_search_top_k },
        { "search date range",            test_search_date_range },
        { "render counts omissions",      test_render_counts_omissions },
        { "groups siblings by date",      test_render_groups_siblings_chronologically },
        { "group members keep labels",    test_group_members_keep_their_label },
        { "free-form facts",              test_free_form_facts },
        { "notes split into facts",       test_notes_split_into_facts },
        { "vector ranking",               test_vector_ranking },
        { "grouping is not costlier",     test_grouping_is_not_more_expensive },
        { "undated member sorts last",    test_undated_member_sorts_last },
        { "partial dates sort right",      test_partial_dates_sort_correctly },
        { "range matches partial dates",  test_search_range_matches_partial_dates },
    };

    printf("profile_store host tests\n");
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        int before = g_fail;
        tests[i].fn();
        printf("  %-32s %s\n", tests[i].name,
               g_fail == before ? "ok" : "FAILED");
    }
    profile_store_deinit();
    remove(TMP);


    printf("\n%d checks, %d failures\n", g_run, g_fail);
    return g_fail ? 1 : 0;
}
