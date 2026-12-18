#pragma once

/**
 * Slotted profile store.
 *
 * Long-term memory as a fixed-arity table of typed slots instead of a
 * growing Markdown file. An update replaces its slot, so the store is
 * O(schema) rather than O(history), and a bounded render window is
 * sufficient rather than merely tolerable.
 *
 * See docs/design/slotted-memory.md for the reasoning.
 *
 * Persistent form: one TSV line per slot,
 *     <key>\t<value>\t<updated_ts>\t<hits>\n
 * Working form: one table allocated at init and reused for the life of the
 * system. Flash is written on flush, not on every set.
 */

#include "esp_err.h"
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#define PROFILE_KEY_MAX   32   /* including NUL */
/* Tried 160 to let a fact carry its date. Measured worse on LoCoMo, 39.13 to
   29.17: longer values mean fewer facts fit the fixed render budget, and
   within that budget more facts beats richer facts. */
/* A keyed value did not carry its subject; the key did. A keyless fact carries
   its own, and 96 bytes then cut a third of them mid-sentence, leaving lines
   like "suggesting she would make a" / "great counselor." The 95th percentile
   of what the model writes is 110 bytes. Raising this costs 16 KB of PSRAM
   across the whole table and nothing in the prompt, which only grows for the
   facts that needed the room. */
#define PROFILE_VAL_MAX  160   /* including NUL */
/* 128 was already 71 percent full after nineteen sessions of one LoCoMo
   conversation, and the longest in that set has thirty-two, so the cap would
   have started evicting facts mid-run and looked like a memory failure. The
   table is one PSRAM allocation: 256 slots is 34 KB of an 8 MB pool. */
#define PROFILE_MAX_SLOTS 256

/* Dimensions of the embedding the device stores per fact, quantised to int8.
   text-embedding-3-small returns 1536 floats and will return fewer on request.
   Measured on the growth-regime store at the device's allowance: word overlap
   50.00, 1536 dimensions 65.13, 256 dimensions 63.82, 128 dimensions 61.18. So
   256 keeps 91% of the gain for a sixth of the space, which is 64 KB for a full
   table against 384 KB, and a sixth of the bytes to get onto the device.

   The vectors live in a parallel array, not in the slot struct, because the
   table is persisted as TSV and a 256-byte field a row would make it
   unreadable. */
#define PROFILE_EMBED_DIM 256

#ifdef MIMI_MEMORY_EXPERIMENTS
size_t profile_eval_render(char *buf, size_t size, size_t budget, const char *query);
size_t profile_mechanism_render(char *buf, size_t size, size_t budget, const char *query, int mode);
int profile_bench_run(unsigned count, unsigned budget, bool vector,
                      bool grouped, unsigned repeats);
#endif

/** One slot. Values are sanitised of tab and newline on the way in. */
typedef struct {
    char     key[PROFILE_KEY_MAX];
    char     value[PROFILE_VAL_MAX];
    int64_t  updated_ts;   /* unix seconds; basis of recency and of update */
    uint32_t hits;         /* times rendered; proven usefulness */
} profile_slot_t;

/**
 * Allocate the slot table once and load profile.tsv if present.
 * Safe to call twice; the second call is a no-op.
 */
esp_err_t profile_store_init(void);

/** Release the table. Mainly for host tests. */
void profile_store_deinit(void);

/**
 * Insert or replace a slot.
 *
 * Replacement is the point: writing a key that already exists overwrites its
 * value and stamps it, so the store can never hold two contradicting facts
 * about the same key.
 *
 * @param key   "topic.subtopic", [a-z0-9_.], truncated at PROFILE_KEY_MAX-1
 * @param value truncated at PROFILE_VAL_MAX-1; tabs/newlines become spaces
 * @return ESP_OK, ESP_ERR_INVALID_ARG on an empty/illegal key,
 *         ESP_ERR_NO_MEM when the table is full and no slot can be evicted
 */
esp_err_t profile_set(const char *key, const char *value);

/**
 * Store a fact with no key of its own.
 *
 * A key is person.topic, so writing one requires deciding whose fact it is
 * before anything depends on the answer, and 10.4% of stored facts were filed
 * under the wrong person. A sentence carries its subject. The table still needs
 * a unique handle to evict and persist by, so one is generated; rendering
 * prints the sentence alone and grouping leaves it on its own.
 */
esp_err_t profile_add(const char *fact);

/**
 * Store a block of notes, one fact a line, and return how many were stored.
 *
 * A model writes a list more readily than a JSON array of strings, but does not
 * always put the line breaks in. A segment too long for a slot is split again
 * at a sentence end rather than truncated, because a run that truncated instead
 * kept 18 facts from 19 sessions.
 */
int profile_add_notes(const char *text);

/**
 * Attach an embedding to a stored fact, quantised to int8 by the caller.
 *
 * The device cannot run the model that produces these; it calls one, as it
 * already calls a chat model, and keeps the result. The cost falls on writes,
 * one small request a fact, and none on reads.
 */
esp_err_t profile_set_vector(const char *key, const int8_t *vec, size_t dim);

/**
 * Rank slots against a query embedding and render the best under a budget.
 *
 * Word overlap scored 49.34 on the growth-regime store at a 2.4 KB allowance
 * and this scored 64.47, against 71.05 for showing the whole 17 KB. Slots with
 * no vector fall back to the lexical score so a partly embedded store still
 * ranks sensibly.
 */
size_t profile_render_by_vector(char *buf, size_t size, size_t budget,
                                const int8_t *query, size_t dim);

/**
 * Every slot as key<TAB>value, one a line.
 *
 * The rendering gathers siblings under a shared header and drops their keys,
 * which suits a reader and defeats anything that addresses a fact by key: two
 * thirds of the store could not be given a vector because its keys never
 * appeared in any output.
 */
size_t profile_each(char *buf, size_t size);

/** How many stored facts carry an embedding. */
size_t profile_vector_count(void);

/** True for a key generated by profile_add rather than chosen by the model. */
bool profile_key_is_free(const char *key);

/**
 * Read one slot's value.
 * @return ESP_OK, or ESP_ERR_NOT_FOUND
 */
esp_err_t profile_get(const char *key, char *buf, size_t size);

/** Remove a slot. @return ESP_OK, or ESP_ERR_NOT_FOUND */
esp_err_t profile_delete(const char *key);

/** Number of occupied slots. */
size_t profile_count(void);

/**
 * Render the highest-priority slots that fit in `budget` bytes.
 *
 * Priority is recomputed per call against `query` (the current user
 * message, may be NULL), so the same store renders differently for
 * different turns:
 *
 *   score = 100 * lexical overlap(query, key+value)
 *         + recency bucket(now - updated_ts)
 *         + class weight(topic)
 *         + 2 * min(hits, 10)
 *
 * Emits "- key: value\n" per slot, in descending score, and stops before
 * exceeding `budget`. Slots that are rendered have their hit count bumped.
 *
 * @param buf    output, always NUL-terminated
 * @param size   size of buf
 * @param budget maximum bytes to emit (clamped to size-1)
 * @param query  current message for relevance, or NULL
 * @return bytes written (excluding NUL)
 */
size_t profile_render(char *buf, size_t size, size_t budget, const char *query);

/**
 * As profile_render, and also reports how much of the store did not fit.
 *
 * The prompt can then say so, which turns a silently dropped fact into one the
 * model knows to go looking for. Either out pointer may be NULL.
 */
size_t profile_render_counted(char *buf, size_t size, size_t budget,
                              const char *query,
                              size_t *out_shown, size_t *out_total);

/** One decision per candidate group, in selection order. The leader is the
 * highest-scoring key. "required" is the selector's conservative byte estimate.
 * Strings are valid only during the callback. */
typedef void (*profile_decision_fn)(const char *leader, int score, int matches,
                                    size_t members, size_t required, size_t left,
                                    void *ctx);

/** Preview the prompt slot selection on a private copy without recording hits.
 * The callback and its context are optional. */
esp_err_t profile_preview(char *buf, size_t size, size_t budget, const char *query,
                          size_t *shown, size_t *total, profile_decision_fn report,
                          void *ctx);

/**
 * Search the whole store, ignoring the prompt budget.
 *
 * The budget bounds what memory costs every model call; it should not bound
 * what the agent can ever reach. This is the archival half of the split Letta
 * makes between an always-resident core and a searchable store, done with a
 * lexical scan because an embedding index does not fit on the device.
 *
 * @param query   what to look for; scored as in rendering
 * @param top_k   maximum matches to return (clamped to the table size)
 * @param since   ISO date "YYYY-MM-DD", or NULL: keep values dated on or after
 * @param until   ISO date, or NULL: keep values dated on or before
 * @return bytes written, excluding NUL
 */
size_t profile_search(char *buf, size_t size, const char *query, size_t top_k,
                      const char *since, const char *until);

/**
 * Write the table to flash if dirty, via a temp file and rename so a power
 * loss leaves either the old file or the new one.
 * @return ESP_OK (including when not dirty), or ESP_FAIL
 */
esp_err_t profile_flush(void);

/**
 * Flush only if the buffered-write threshold has been reached, so the write
 * policy lives in one place rather than at each call site.
 */
esp_err_t profile_flush_if_due(void);

/** True when there are unflushed changes. */
bool profile_is_dirty(void);

/** Sets since the last flush. Reported as a flash-wear metric. */
uint32_t profile_dirty_count(void);

/**
 * Override the file path. Host tests only; must be called before init.
 */
void profile_store_set_path(const char *path);

/* ---------------------------------------------------------------------
 * Ablation switches.
 *
 * The RQ2a ladder measures one mechanism at a time. Making the mechanisms
 * runtime-switchable rather than compile-time means one board can sweep the
 * whole ladder, instead of reflashing per level; the active level is recorded
 * with each run. Compile-time defaults come from MIMI_MEM_LEVEL.
 * ------------------------------------------------------------------- */

/**
 * Rank slots against the current message (L3+), or by recency and class
 * weight alone (L1/L2). Off is the honest "no relevance signal" baseline.
 */
void profile_store_set_query_ranking(bool enabled);
bool profile_store_query_ranking(void);

/**
 * Sets between flash writes. 1 is write-through, the pre-L4 baseline;
 * higher values buffer, trading a loss window for flash write life.
 */
void profile_store_set_flush_threshold(uint32_t sets);
uint32_t profile_store_flush_threshold(void);

/** Flash writes since boot. Reported as the wear metric of the ladder. */
uint32_t profile_store_flush_count(void);

/** Sets attempted, and those that overwrote a live slot. The gap between
 *  them is recall the fixed-arity bound gave up. */
uint32_t profile_store_set_count(void);
uint32_t profile_store_overwrite_count(void);

/** Reset counters between measured runs, leaving the table intact. */
void profile_store_reset_stats(void);

/**
 * Drop every slot and persist the empty table.
 *
 * Experiments need this between cases so one case cannot answer another's
 * probe. It bypasses the memory tools deliberately, because those are gated by
 * ladder level and the reset has to work at every level.
 */
esp_err_t profile_clear(void);
