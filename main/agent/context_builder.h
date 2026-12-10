#pragma once

#include "esp_err.h"
#include <stddef.h>
#include <stdbool.h>

/**
 * Build the system prompt from bootstrap files (SOUL.md, USER.md), slot
 * memory, recent daily notes, and the skill summary.
 *
 * @param buf   Output buffer (caller allocates, recommend MIMI_CONTEXT_BUF_SIZE)
 * @param size  Buffer size
 */
esp_err_t context_build_system_prompt(char *buf, size_t size);

/**
 * As above, but ranks slot memory against the current user message.
 *
 * Slot priority is recomputed per turn, so passing the message lets the
 * fixed render budget be spent on the facts most likely to matter now.
 * Passing NULL falls back to recency and class weight alone.
 */
esp_err_t context_build_system_prompt_for(char *buf, size_t size, const char *query);

/**
 * Include recalled memory in the system prompt, or leave it out.
 *
 * Extraction and recall want opposite things from the prompt. Measured while
 * writing memory, the model carried 6.3 KB of its own earlier output inside a
 * 9.5 KB prompt, and wrote about five facts a session against eleven when it
 * carried none. Eight attempts to move that by rewording the instructions did
 * nothing, because the instructions are 600 bytes arguing against 6300.
 */
void context_set_recall_enabled(bool enabled);
bool context_recall_enabled(void);
