#include "experiment_probe.h"
#include "tool_registry.h"
#include "mimi_config.h"
#include "tools/tool_web_search.h"
#include "tools/tool_get_time.h"
#include "tools/tool_files.h"
#include "tools/tool_cron.h"
#include "tools/tool_gpio.h"
#include "tools/tool_rgb_led.h"
#include "tools/data/dataproc_tools.h"
#include "tools/tool_memory.h"
#include "memory/mem_level.h"
#include "tools/tool_lua.h"
#include "tools/tool_plan.h"
#include "esp_random.h"

#include <string.h>
#include "nvs.h"
#include "esp_log.h"

#define LUA_NVS_NS   "mimi_exp"
#define LUA_NVS_KEY  "lua_tools"
#include "esp_log.h"
#include "cJSON.h"

static const char *TAG = "tools";

/* Two toolsets now share the table: the streaming data tools the benchmark
   needs and the memory tools. Twenty static registrations plus what
   dataproc_tools returns went past 24 and the overflow is silent. */
#define MAX_TOOLS 40

static mimi_tool_t s_tools[MAX_TOOLS];

/* Runtime switch for the scripted-skill tier. An arm that removes Lua must
   also remove the model's ability to reach it, so lua_* tools are neither
   advertised nor executable while this is off. */
static bool s_lua_enabled = true;
static bool is_lua_tool(const mimi_tool_t *t) { return strncmp(t->name, "lua_", 4) == 0; }
void tool_registry_set_lua_enabled(bool on)
{
    s_lua_enabled = on;
    tool_registry_rebuild_json();
    /* Persist: the switch selects an experiment arm and must survive a reboot,
     * otherwise a crash mid-run silently returns the device to the default. */
    nvs_handle_t nvs;
    if (nvs_open(LUA_NVS_NS, NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u8(nvs, LUA_NVS_KEY, on ? 1 : 0);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

static void lua_enabled_load(void)
{
    nvs_handle_t nvs;
    uint8_t v = 1;
    if (nvs_open(LUA_NVS_NS, NVS_READONLY, &nvs) == ESP_OK) {
        if (nvs_get_u8(nvs, LUA_NVS_KEY, &v) == ESP_OK) s_lua_enabled = (v != 0);
        nvs_close(nvs);
    }
    ESP_LOGI("tools", "lua tools %s (persisted)", s_lua_enabled ? "on" : "off");
}
bool tool_registry_lua_enabled(void) { return s_lua_enabled; }

/* Chapter 5 switches: the guarded-plan tool, its step cap, its guards, and a
   controlled fault injector. Each selects an experiment arm, so each is
   persisted and re-read like the Lua switch. Defaults are the shipped
   behaviour: no plan tool, no faults. */
static bool s_plan_enabled = false;
static int  s_plan_k = 8;
static bool s_plan_guards = true;
static int  s_fault_permille = 0;
static unsigned s_faults_injected = 0;
static unsigned s_output_writes = 0;   /* successful write_file/edit_file, from any caller */

static void exp_set_u16(const char *key, uint16_t v)
{
    nvs_handle_t nvs;
    if (nvs_open(LUA_NVS_NS, NVS_READWRITE, &nvs) == ESP_OK) { nvs_set_u16(nvs, key, v); nvs_commit(nvs); nvs_close(nvs); }
}
static void plan_settings_load(void)
{
    nvs_handle_t nvs;
    if (nvs_open(LUA_NVS_NS, NVS_READONLY, &nvs) == ESP_OK) {
        uint16_t v;
        if (nvs_get_u16(nvs, "plan_tool", &v) == ESP_OK) s_plan_enabled = v != 0;
        if (nvs_get_u16(nvs, "plan_k", &v) == ESP_OK && v >= 1 && v <= 32) s_plan_k = v;
        if (nvs_get_u16(nvs, "plan_guard", &v) == ESP_OK) s_plan_guards = v != 0;
        if (nvs_get_u16(nvs, "fault_pm", &v) == ESP_OK && v <= 1000) s_fault_permille = v;
        nvs_close(nvs);
    }
    ESP_LOGI("tools", "plan tool %s k=%d guards %s fault %d/1000 (persisted)",
             s_plan_enabled ? "on" : "off", s_plan_k, s_plan_guards ? "on" : "off", s_fault_permille);
}
void tool_registry_set_plan(bool on) { s_plan_enabled = on; exp_set_u16("plan_tool", on); tool_registry_rebuild_json(); }
bool tool_registry_plan_enabled(void) { return s_plan_enabled; }
void tool_registry_set_plan_k(int k) { if (k >= 1 && k <= 32) { s_plan_k = k; exp_set_u16("plan_k", k); } }
int  tool_registry_plan_k(void) { return s_plan_k; }
void tool_registry_set_plan_guards(bool on) { s_plan_guards = on; exp_set_u16("plan_guard", on); }
bool tool_registry_plan_guards(void) { return s_plan_guards; }
void tool_registry_set_fault_permille(int pm) { if (pm >= 0 && pm <= 1000) { s_fault_permille = pm; exp_set_u16("fault_pm", pm); } }
int  tool_registry_fault_permille(void) { return s_fault_permille; }
unsigned tool_registry_faults_injected(void) { return s_faults_injected; }
unsigned tool_registry_output_writes(void) { return s_output_writes; }
static bool is_plan_tool(const mimi_tool_t *t) { return strcmp(t->name, "run_plan") == 0; }
static int s_tool_count = 0;
static char *s_tools_json = NULL;  /* cached JSON array string */

static void register_tool(const mimi_tool_t *tool)
{
    if (s_tool_count >= MAX_TOOLS) {
        ESP_LOGE(TAG, "Tool registry full");
        return;
    }
    s_tools[s_tool_count++] = *tool;
    ESP_LOGI(TAG, "Registered tool: %s", tool->name);
}

static void build_tools_json(void)
{
    cJSON *arr = cJSON_CreateArray();

    int emitted = 0;
    for (int i = 0; i < s_tool_count; i++) {
        if (!dr_tool_allowed(s_tools[i].name)) continue;
        if (s_tools[i].min_mem_level > mem_level_get()) continue;
        if (s_tools[i].max_mem_level &&
            s_tools[i].max_mem_level < mem_level_get()) continue;
        if (!s_lua_enabled && is_lua_tool(&s_tools[i])) continue;
        if (!s_plan_enabled && is_plan_tool(&s_tools[i])) continue;
        emitted++;
        cJSON *tool = cJSON_CreateObject();
        cJSON_AddStringToObject(tool, "name", s_tools[i].name);
        const char *desc=s_tools[i].description;
        if (dr_mode() && !strcmp(s_tools[i].name,"read_file")) desc=dr_mode()==1 ? "Read a file under /spiffs/." : "Read a file under /spiffs/. Each call returns at most 8192 data bytes. When truncated, the marker gives the next byte offset.";
        cJSON_AddStringToObject(tool, "description", desc);

        cJSON *schema = cJSON_Parse(s_tools[i].input_schema_json);
        if (schema) {
            if (dr_mode()==1 && !strcmp(s_tools[i].name,"read_file")) {
                cJSON *props=cJSON_GetObjectItem(schema,"properties");
                cJSON_DeleteItemFromObject(props,"offset");cJSON_DeleteItemFromObject(props,"length");
            }
            cJSON_AddItemToObject(tool, "input_schema", schema);
        }

        cJSON_AddItemToArray(arr, tool);
    }

    /* Publish the new string before releasing the old one, so a reader that
       already holds the old pointer keeps a valid allocation for as long as
       possible. Readers fetch per call, which closes the window in practice. */
    char *fresh = cJSON_PrintUnformatted(arr);
    char *stale = s_tools_json;
    s_tools_json = fresh;
    free(stale);
    cJSON_Delete(arr);

    ESP_LOGI(TAG, "Tools JSON built (%d of %d tools advertised)", emitted, s_tool_count);
}

esp_err_t tool_registry_init(void)
{
    s_tool_count = 0;
    lua_enabled_load();
    plan_settings_load();

    /* Register web_search */
    tool_web_search_init();

    mimi_tool_t ws = {
        .name = "web_search",
        .description = "Search the web for current information via Tavily (preferred) or Brave when configured.",
        .input_schema_json =
            "{\"type\":\"object\","
            "\"properties\":{\"query\":{\"type\":\"string\",\"description\":\"The search query\"}},"
            "\"required\":[\"query\"]}",
        .execute = tool_web_search_execute,
    };
    register_tool(&ws);

    /* Register get_current_time */
    mimi_tool_t gt = {
        .name = "get_current_time",
        .description = "Get the current date and time. Also sets the system clock. Call this when you need to know what time or date it is.",
        .input_schema_json =
            "{\"type\":\"object\","
            "\"properties\":{},"
            "\"required\":[]}",
        .execute = tool_get_time_execute,
    };
    register_tool(&gt);

    /* Register read_file */
    mimi_tool_t rf = {
        .name = "read_file",
        .description = "Read a file from SPIFFS storage. Path must start with " MIMI_SPIFFS_BASE "/. Large files return a page plus a marker; use offset/length to page through them. For CSV analysis prefer csv_stats/csv_select instead of reading the whole file.",
        .input_schema_json =
            "{\"type\":\"object\","
            "\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Absolute path starting with " MIMI_SPIFFS_BASE "/\"},"
            "\"offset\":{\"type\":\"integer\",\"description\":\"Byte offset to start reading from (default 0)\"},"
            "\"length\":{\"type\":\"integer\",\"description\":\"Max bytes to return this call (default: as much as fits)\"}},"
            "\"required\":[\"path\"]}",
        .execute = tool_read_file_execute,
    };
    register_tool(&rf);

    /* Register write_file */
    mimi_tool_t wf = {
        .name = "write_file",
        .description = "Write or overwrite a file on SPIFFS storage. Path must start with " MIMI_SPIFFS_BASE "/.",
        .input_schema_json =
            "{\"type\":\"object\","
            "\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Absolute path starting with " MIMI_SPIFFS_BASE "/\"},"
            "\"content\":{\"type\":\"string\",\"description\":\"File content to write\"}},"
            "\"required\":[\"path\",\"content\"]}",
        .execute = tool_write_file_execute,
    };
    register_tool(&wf);

    /* Register edit_file */
    mimi_tool_t ef = {
        .name = "edit_file",
        .description = "Find and replace text in a file on SPIFFS. Replaces first occurrence of old_string with new_string.",
        .input_schema_json =
            "{\"type\":\"object\","
            "\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Absolute path starting with " MIMI_SPIFFS_BASE "/\"},"
            "\"old_string\":{\"type\":\"string\",\"description\":\"Text to find\"},"
            "\"new_string\":{\"type\":\"string\",\"description\":\"Replacement text\"}},"
            "\"required\":[\"path\",\"old_string\",\"new_string\"]}",
        .execute = tool_edit_file_execute,
    };
    register_tool(&ef);

    /* Register list_dir */
    mimi_tool_t ld = {
        .name = "list_dir",
        .description = "List files on SPIFFS storage, optionally filtered by path prefix.",
        .input_schema_json =
            "{\"type\":\"object\","
            "\"properties\":{\"prefix\":{\"type\":\"string\",\"description\":\"Optional path prefix filter, e.g. " MIMI_SPIFFS_BASE "/memory/\"}},"
            "\"required\":[]}",
        .execute = tool_list_dir_execute,
    };
    register_tool(&ld);

    /* Register cron_add */
    mimi_tool_t ca = {
        .name = "cron_add",
        .description = "Schedule a recurring or one-shot task. The message will trigger an agent turn when the job fires.",
        .input_schema_json =
            "{\"type\":\"object\","
            "\"properties\":{"
            "\"name\":{\"type\":\"string\",\"description\":\"Short name for the job\"},"
            "\"schedule_type\":{\"type\":\"string\",\"description\":\"'every' for recurring interval or 'at' for one-shot at a unix timestamp\"},"
            "\"interval_s\":{\"type\":\"integer\",\"description\":\"Interval in seconds (required for 'every')\"},"
            "\"at_epoch\":{\"type\":\"integer\",\"description\":\"Unix timestamp to fire at (required for 'at')\"},"
            "\"message\":{\"type\":\"string\",\"description\":\"Message to inject when the job fires, triggering an agent turn\"},"
            "\"channel\":{\"type\":\"string\",\"description\":\"Optional reply channel (e.g. 'telegram'). If omitted, current turn channel is used when available\"},"
            "\"chat_id\":{\"type\":\"string\",\"description\":\"Optional reply chat_id. Required when channel='telegram'. If omitted during a Telegram turn, current chat_id is used\"}"
            "},"
            "\"required\":[\"name\",\"schedule_type\",\"message\"]}",
        .execute = tool_cron_add_execute,
    };
    register_tool(&ca);

    /* Register cron_list */
    mimi_tool_t cl = {
        .name = "cron_list",
        .description = "List all scheduled cron jobs with their status, schedule, and IDs.",
        .input_schema_json =
            "{\"type\":\"object\","
            "\"properties\":{},"
            "\"required\":[]}",
        .execute = tool_cron_list_execute,
    };
    register_tool(&cl);

    /* Register cron_remove */
    mimi_tool_t cr = {
        .name = "cron_remove",
        .description = "Remove a scheduled cron job by its ID.",
        .input_schema_json =
            "{\"type\":\"object\","
            "\"properties\":{\"job_id\":{\"type\":\"string\",\"description\":\"The 8-character job ID to remove\"}},"
            "\"required\":[\"job_id\"]}",
        .execute = tool_cron_remove_execute,
    };
    register_tool(&cr);

    /* Register GPIO tools */
    tool_gpio_init();

    mimi_tool_t gw = {
        .name = "gpio_write",
        .description = "Set a GPIO pin HIGH or LOW. Controls LEDs, relays, and other digital outputs.",
        .input_schema_json =
            "{\"type\":\"object\","
            "\"properties\":{\"pin\":{\"type\":\"integer\",\"description\":\"GPIO pin number\"},"
            "\"state\":{\"type\":\"integer\",\"description\":\"1 for HIGH, 0 for LOW\"}},"
            "\"required\":[\"pin\",\"state\"]}",
        .execute = tool_gpio_write_execute,
    };
    register_tool(&gw);

    mimi_tool_t gr = {
        .name = "gpio_read",
        .description = "Read a GPIO pin state. Returns HIGH or LOW. Use for checking switches, sensors, and digital inputs.",
        .input_schema_json =
            "{\"type\":\"object\","
            "\"properties\":{\"pin\":{\"type\":\"integer\",\"description\":\"GPIO pin number\"}},"
            "\"required\":[\"pin\"]}",
        .execute = tool_gpio_read_execute,
    };
    register_tool(&gr);

    mimi_tool_t ga = {
        .name = "gpio_read_all",
        .description = "Read all allowed GPIO pin states in a single call. Returns each pin's HIGH/LOW state.",
        .input_schema_json =
            "{\"type\":\"object\","
            "\"properties\":{},"
            "\"required\":[]}",
        .execute = tool_gpio_read_all_execute,
    };
    register_tool(&ga);

    /* Register streaming data-processing tools (csv_*, grep, wc) */
    int ndp = 0;
    const mimi_tool_t *dp = dataproc_tools(&ndp);
    for (int i = 0; i < ndp; i++) register_tool(&dp[i]);


    /* Slot memory. Replaces read-modify-write over MEMORY.md for anything
       that fits a key: no read is needed before a write, so recording a
       fact costs no extra cloud call. */
    mimi_tool_t ms = {
        .name = "memory_set",
        .description =
            "Remember ONE fact under its own key. Call this once per fact, not once "
            "per conversation. The key is topic.subtopic in lower case; when the "
            "facts concern named people, put the person first, like caroline.job, "
            "melanie.children, caroline.moved_city. The value is a single short "
            "fact and is CUT OFF after about 150 characters, so never pack several "
            "facts into one value and never use a catch-all key like misc.notes. "
            "When the fact has a date, start the value with it as YYYY-MM-DD. "
            "Writing a key that already exists REPLACES it, so use this to correct "
            "a fact rather than storing a second version. Prefer this over editing "
            "MEMORY.md.",
        .input_schema_json = TOOL_MEMORY_SET_SCHEMA,
        .execute = tool_memory_set_execute,
        .min_mem_level = 1,
        .max_mem_level = 4,
    };
    register_tool(&ms);

    mimi_tool_t msm = {
        .name = "memory_set_many",
        .description =
            "Remember SEVERAL facts in one call. Prefer this over repeated "
            "memory_set when a message contains more than one fact: pass every "
            "fact worth keeping as one array. A long conversation usually yields "
            "eight to fifteen. Same key rules as memory_set, and a key that "
            "already exists is replaced.",
        .input_schema_json = TOOL_MEMORY_SET_MANY_SCHEMA,
        .execute = tool_memory_set_many_execute,
        .min_mem_level = 1,
        .max_mem_level = 4
    };
    register_tool(&msm);

    mimi_tool_t mg = {
        .name = "memory_get",
        .description =
            "Look up a remembered fact by key, or omit the key to list everything "
            "currently remembered about the user.",
        .input_schema_json = TOOL_MEMORY_GET_SCHEMA,
        .execute = tool_memory_get_execute,
            .min_mem_level = 1,
};
    register_tool(&mg);

    mimi_tool_t mf = {
        .name = "memory_forget",
        .description =
            "Delete a remembered fact by key. Use when the user asks you to forget "
            "something or when a fact no longer applies and has no replacement.",
        .input_schema_json = TOOL_MEMORY_FORGET_SCHEMA,
        .execute = tool_memory_forget_execute,
            .min_mem_level = 1,
};
    register_tool(&mf);

    mimi_tool_t msr = {
        .name = "memory_search",
        .description =
            "Look through everything remembered, including facts that did not fit "
            "in the prompt. The list shown to you is only the part that fits a byte "
            "budget; when it says facts are not shown, or when you cannot find "
            "something you would expect to know, search here before saying you do "
            "not know. Optional since/until filter by the date a fact carries.",
        .input_schema_json = TOOL_MEMORY_SEARCH_SCHEMA,
        .execute = tool_memory_search_execute,
        /* Measured worse and left out of the advertised set. Retrieval was not
           the binding failure: the store holds several near-duplicate facts per
           storyline and search surfaces more of them, giving the model more ways
           to pick the wrong one. Kept because a larger store would need it. */
        .min_mem_level = 9,
    };
    register_tool(&msr);

    /* The keyed tools make the model decide whose fact it is before anything
       depends on the answer, and a tenth of what they stored went under the
       wrong person. This one takes the sentence. Advertised above the keyed
       tools' level so a run uses one shape or the other, not both. */
    mimi_tool_t ma = {
        .name = "memory_add",
        .description =
            "Remember what matters from this. Write one fact a line, each a "
            "short sentence naming who it is about, so it still makes sense "
            "read on its own months later. Write as many lines as the "
            "conversation is worth.",
        .input_schema_json = TOOL_MEMORY_ADD_SCHEMA,
        .execute = tool_memory_add_execute,
        .min_mem_level = 5,
    };
    register_tool(&ma);

    mimi_tool_t ea = {
        .name = "event_add",
        .description =
            "Record that something happened, with its time. Use for events and "
            "changes ('moved to Berlin', 'started the new job'), and memory_set for "
            "facts that are simply true now. Events answer questions about when.",
        .input_schema_json = TOOL_EVENT_ADD_SCHEMA,
        .execute = tool_event_add_execute,
            .min_mem_level = 2,
};
    register_tool(&ea);
    /* Guarded plan (Chapter 5). Advertised only when the plan switch is on. */
    mimi_tool_t rp = {
        .name = "run_plan",
        .description = "Run several tool calls in one step, in order, on the device. Use it for steps you can "
                       "predict without first seeing each result, e.g. reading several files, or a sequence whose "
                       "later arguments do not depend on earlier outputs. Each step is {tool, args, expect}; after "
                       "each step the device checks that it succeeded and, if expect is given, that its output "
                       "contains / does not contain a string, has at least min_bytes, or is valid json. The first "
                       "failed check stops the plan. Returns every step's output. Only file and data tools that "
                       "say so return JSON; csv_* tools and read_file return plain text, so check them with "
                       "contains or min_bytes, not json. write_file returns \"OK: wrote N bytes to PATH\" and "
                       "list_dir returns one path per line. contains checks ignore case.",
        .input_schema_json =
            "{\"type\":\"object\",\"properties\":{\"steps\":{\"type\":\"array\",\"items\":{\"type\":\"object\","
            "\"properties\":{\"tool\":{\"type\":\"string\"},\"args\":{\"type\":\"object\"},"
            "\"expect\":{\"type\":\"object\",\"properties\":{\"contains\":{\"type\":\"string\"},"
            "\"not_contains\":{\"type\":\"string\"},\"min_bytes\":{\"type\":\"integer\"},\"json\":{\"type\":\"boolean\"}}}},"
            "\"required\":[\"tool\",\"args\"]}}},\"required\":[\"steps\"]}",
        .execute = tool_plan_execute,
    };
    register_tool(&rp);

    /* Register Lua scripting tools */
    tool_lua_init();

    mimi_tool_t lc = {
        .name = "lua_check",
        .description = "Compile-check a Lua script on SPIFFS without executing it. "
                       "Returns OK or the compile error with its line number. "
                       "Always check a script after writing it and before running it.",
        .input_schema_json =
            "{\"type\":\"object\","
            "\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Script path starting with " MIMI_SPIFFS_BASE "/\"}},"
            "\"required\":[\"path\"]}",
        .execute = tool_lua_check_execute,
    };
    register_tool(&lc);

    mimi_tool_t lr = {
        .name = "lua_run_script",
        .description = "Run a sandboxed Lua script from SPIFFS. Available modules: gpio (policy-checked), "
                       "json, log, timer, arg_schema, and tool.invoke(name,args) to call any registered tool; "
                       "the JSON 'args' object becomes "
                       "the global 'args' table. Returns the script's return value as JSON plus captured print() output.",
        .input_schema_json =
            "{\"type\":\"object\","
            "\"properties\":{"
            "\"path\":{\"type\":\"string\",\"description\":\"Script path starting with " MIMI_SPIFFS_BASE "/\"},"
            "\"args\":{\"type\":\"object\",\"description\":\"Arguments passed to the script as the global 'args' table\"},"
            "\"timeout_ms\":{\"type\":\"integer\",\"description\":\"Execution timeout in ms (default 10000, max 30000)\"}"
            "},"
            "\"required\":[\"path\"]}",
        .execute = tool_lua_run_execute,
    };
    register_tool(&lr);

    tool_rgb_led_init();
    mimi_tool_t rgb = {
        .name = "rgb_set_color",
        .description = "Control onboard RGB lamp. color: orange, merah, hijau, biru, kuning, ungu, putih, pink, cyan, tosca, mati, auto.",
        .input_schema_json = "{\"type\":\"object\",\"properties\":{\"color\":{\"type\":\"string\"}},\"required\":[\"color\"]}",
        .execute = tool_rgb_set_color_execute,
    };
    register_tool(&rgb);
    mimi_tool_t home = {
        .name = "home_control",
        .description = "Read home status or control fan. action: status, fan_on, fan_off, fan_auto. Modes 0 off 1 on 2 auto. If fan_enabled=0 fan is disconnected.",
        .input_schema_json = "{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\"}},\"required\":[\"action\"]}",
        .execute = home_execute,
    };
    register_tool(&home);
    build_tools_json();

    ESP_LOGI(TAG, "Tool registry initialized");
    return ESP_OK;
}

void tool_registry_rebuild_json(void)
{
    build_tools_json();
    ESP_LOGI(TAG, "tool list rebuilt for memory level %d", mem_level_get());
}

const char *tool_registry_get_tools_json(void)
{
    return s_tools_json;
}

esp_err_t tool_registry_execute(const char *name, const char *input_json,
                                char *output, size_t output_size)
{
    for (int i = 0; i < s_tool_count; i++) {
        if (strcmp(s_tools[i].name, name) == 0) {
            if (!dr_tool_allowed(name)) { snprintf(output,output_size,"Error: tool unavailable");return ESP_ERR_INVALID_STATE; }
            if (s_tools[i].max_mem_level &&
                s_tools[i].max_mem_level < mem_level_get()) {
                continue;
            }
            if ((!s_lua_enabled && is_lua_tool(&s_tools[i])) ||
                (!s_plan_enabled && is_plan_tool(&s_tools[i]))) {
                snprintf(output, output_size,
                         "Error: %s is not available in this configuration", name);
                return ESP_ERR_INVALID_STATE;
            }
            /* Controlled fault injection: the call fails before it runs, so it
               has no side effect. Applied to every tool except the plan
               container itself, whose steps pass back through here. */
            if (s_fault_permille > 0 && !is_plan_tool(&s_tools[i]) &&
                (int)(esp_random() % 1000) < s_fault_permille) {
                s_faults_injected++;
                ESP_LOGW(TAG, "fault: injected into %s (%u so far)", name, s_faults_injected);
                snprintf(output, output_size, "Error: transient failure (injected); %s did not run, retry it", name);
                return ESP_FAIL;
            }
            if (s_tools[i].min_mem_level > mem_level_get()) {
                ESP_LOGW(TAG, "Tool %s disabled at memory level %d",
                         name, mem_level_get());
                snprintf(output, output_size,
                         "Error: %s is not available in this configuration", name);
                return ESP_ERR_INVALID_STATE;
            }
            ESP_LOGI(TAG, "Executing tool: %s", name);
            resource_begin(name);
            esp_err_t r = s_tools[i].execute(input_json, output, output_size);
            resource_end(r);
            if (r == ESP_OK && (strcmp(name, "write_file") == 0 || strcmp(name, "edit_file") == 0) &&
                strncmp(output, "Error", 5) != 0) {
                s_output_writes++;
            }
            return r;
        }
    }

    ESP_LOGW(TAG, "Unknown tool: %s", name);
    snprintf(output, output_size, "Error: unknown tool '%s'", name);
    return ESP_ERR_NOT_FOUND;
}
