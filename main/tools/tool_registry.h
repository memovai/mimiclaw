#pragma once

#include "esp_err.h"
#include <stddef.h>
#include <stdbool.h>

typedef struct {
    const char *name;
    const char *description;
    const char *input_schema_json;  /* JSON Schema string for input */
    esp_err_t (*execute)(const char *input_json, char *output, size_t output_size);
    /* Lowest memory-ladder level at which this tool exists. Tools above the
       active level are neither advertised nor executable, so an ablation that
       turns a mechanism off also removes the model's ability to reach it by
       hand. 0 means always available. */
    int min_mem_level;
    /* Highest level that still advertises this tool; 0 means no ceiling. L5
       replaces the keyed writers with memory_add rather than adding to them,
       and a run that offered both shapes could not be attributed to either. */
    int max_mem_level;
} mimi_tool_t;

/**
 * Initialize tool registry and register all built-in tools.
 */
esp_err_t tool_registry_init(void);

/**
 * Rebuild the advertised tool list for the active memory-ladder level.
 * Called when the level changes.
 */
void tool_registry_rebuild_json(void);

/**
 * Get the pre-built tools JSON array string for the API request.
 * Returns NULL if no tools are registered.
 */
const char *tool_registry_get_tools_json(void);

/**
 * Execute a tool by name.
 *
 * @param name         Tool name (e.g. "web_search")
 * @param input_json   JSON string of tool input
 * @param output       Output buffer for tool result text
 * @param output_size  Size of output buffer
 * @return ESP_OK on success, ESP_ERR_NOT_FOUND if tool unknown
 */
esp_err_t tool_registry_execute(const char *name, const char *input_json,
                                char *output, size_t output_size);

/** Enable or disable the scripted-skill tier (lua_* tools) at runtime. */
void tool_registry_set_lua_enabled(bool on);
bool tool_registry_lua_enabled(void);

/* Chapter 5 experiment switches (persisted in NVS). */
void tool_registry_set_plan(bool on);
bool tool_registry_plan_enabled(void);
void tool_registry_set_plan_k(int k);
int  tool_registry_plan_k(void);
void tool_registry_set_plan_guards(bool on);
bool tool_registry_plan_guards(void);
void tool_registry_set_fault_permille(int permille);
int  tool_registry_fault_permille(void);
unsigned tool_registry_faults_injected(void);

/* Count of successful write_file/edit_file calls since boot, including steps inside plans. */
unsigned tool_registry_output_writes(void);
