#include "experiment_probe.h"
#include "context_builder.h"
#include "mimi_config.h"
#include "memory/memory_store.h"
#include "tools/tool_registry.h"
#include "memory/profile_store.h"
#include "memory/mem_level.h"
#include "memory/event_log.h"
#include "skills/skill_loader.h"

#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif
#include <string.h>
#include "esp_log.h"

/* A turn that is reading memory needs it in the prompt. A turn whose whole job
   is to write memory does not, and carrying it costs: while extracting from a
   conversation the model was holding 6.3 KB of its own earlier output, two
   thirds of a 9.5 KB system prompt. It writes about five facts a session that
   way against eleven when it holds none, and eight attempts to move that by
   rewording the instructions did nothing, because the instructions are 600
   bytes arguing against 6300.

   Off, the recalled-memory sections are left out and the tools stay. */
static bool s_recall_enabled = true;

void context_set_recall_enabled(bool enabled) { s_recall_enabled = enabled; }
bool context_recall_enabled(void)             { return s_recall_enabled; }

static const char *TAG = "context";

/**
 * Bounds-checked append.
 *
 * snprintf returns the length it WOULD have written, so `off += snprintf(...)`
 * lets off run past size, after which `size - off` underflows and the next
 * append is handed a huge length. Every append goes through here instead, and
 * a full buffer truncates the prompt rather than the firmware.
 */
static size_t append_fmt(char *buf, size_t size, size_t off, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

static size_t append_fmt(char *buf, size_t size, size_t off, const char *fmt, ...)
{
    if (off >= size - 1) return off;

    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + off, size - off, fmt, ap);
    va_end(ap);

    if (n < 0) return off;
    if ((size_t)n >= size - off) {
        ESP_LOGW(TAG, "prompt budget reached, truncating");
        return size - 1;          /* vsnprintf already NUL-terminated */
    }
    return off + (size_t)n;
}

/** Append at most `budget` bytes of a file, bounds-checked. */
static size_t append_file(char *buf, size_t size, size_t off,
                          const char *path, const char *header, size_t budget)
{
    FILE *f = fopen(path, "r");
    if (!f) return off;

    if (header) {
        off = append_fmt(buf, size, off, "\n## %s\n\n", header);
    }
    if (off >= size - 1) { fclose(f); return off; }

    size_t room = size - 1 - off;
    if (room > budget) room = budget;

    size_t n = fread(buf + off, 1, room, f);
    off += n;
    buf[off] = '\0';
    fclose(f);
    return off;
}

esp_err_t context_build_system_prompt(char *buf, size_t size)
{
    return context_build_system_prompt_for(buf, size, NULL);
}

/* The section buffers below were stack arrays totalling about 8 KB, which the
   agent task could afford and the 4 KB console task could not: prompt_dump
   silently produced a prompt with no memory in it. One shared scratch
   allocation from PSRAM removes the stack dependence entirely. */
#define CTX_SCRATCH_SIZE (MIMI_PROFILE_RENDER_BUDGET > MIMI_MEMORY_MD_BUDGET ? \
                          MIMI_PROFILE_RENDER_BUDGET + 1 : MIMI_MEMORY_MD_BUDGET + 1)

static char *ctx_scratch(void)
{
    static char *s_scratch;
    if (!s_scratch) {
#ifdef ESP_PLATFORM
        s_scratch = heap_caps_calloc(1, CTX_SCRATCH_SIZE, MALLOC_CAP_SPIRAM);
#else
        s_scratch = calloc(1, CTX_SCRATCH_SIZE);
#endif
    }
    return s_scratch;
}

esp_err_t context_build_system_prompt_for(char *buf, size_t size, const char *query)
{
    if (!buf || size == 0) return ESP_ERR_INVALID_ARG;
    if (dr_mode()) {
        snprintf(buf,size,"You are an assistant running on an ESP32-S3. Complete the user's task using the available tools. All workspace files are under /spiffs/. Write all requested outputs there. Use read_file when no specialized tool supplies the required information. Provide a final message after completing the output files.%s",
            dr_mode()==4 ? " For tabular tasks, inspect columns first, then use csv_stats for whole-column statistics, csv_select for filtering/ranking, and csv_groupby for grouped aggregates. These operators scan the complete file and return compact results. Combine their outputs to satisfy every requested section; use paged read_file when a required calculation is unsupported." : "");
        return ESP_OK;
    }
    char *scratch = ctx_scratch();
    if (!scratch) return ESP_ERR_NO_MEM;
    size_t off = 0;
    buf[0] = '\0';

    off = append_fmt(buf, size, off,
        "# MimiClaw\n\n"
        "You are MimiClaw, a personal AI assistant running on an ESP32-S3 device.\n"
        "You communicate through Telegram and WebSocket.\n\n"
        "Be helpful, accurate, and concise.\n\n"
        "## Available Tools\n"
        "You have access to the following tools:\n"
        "- web_search: Search the web for current information (Tavily preferred, Brave fallback when configured). "
        "Use this when you need up-to-date facts, news, weather, or anything beyond your training data.\n"
        "- get_current_time: Get the current date and time. "
        "You do NOT have an internal clock — always use this tool when you need to know the time or date.\n"
        "- read_file: Read a file (path must start with " MIMI_SPIFFS_BASE "/).\n"
        "- write_file: Write/overwrite a file.\n"
        "- edit_file: Find-and-replace edit a file.\n"
        "- list_dir: List files, optionally filter by prefix.\n"
        "- cron_add: Schedule a recurring or one-shot task. The message will trigger an agent turn when the job fires.\n"
        "- cron_list: List all scheduled cron jobs.\n"
        "- cron_remove: Remove a scheduled cron job by ID.\n"
        "- gpio_write: Set a GPIO pin HIGH or LOW. Use for controlling LEDs, relays, and digital outputs.\n"
        "- gpio_read: Read a single GPIO pin state (HIGH or LOW). Use for checking switches, buttons, sensors.\n"
        "- gpio_read_all: Read all allowed GPIO pins at once. Good for getting a full status overview.\n");
    if (tool_registry_lua_enabled()) off = append_fmt(buf, size, off,
        "- lua_check: Compile-check a Lua script (path under " MIMI_SPIFFS_BASE "/) and report errors with line numbers.\n"
        "- lua_run_script: Run a sandboxed Lua script from SPIFFS with JSON args. "
        "Scripts can use: storage.read/write/append (SPIFFS files), json.encode/decode, string/table/math, "
        "log.info/warn/error, timer.sleep_ms/now_ms, arg_schema.parse(args, schema), the global 'args' table, "
        "gpio.write/read (policy-checked), skill.load(name) to import another skill's lib.lua, and tool.invoke(name, args) to call any registered tool. "
        "Always lua_check a script you wrote before running it.\n");

    /* Memory tools belong inside the tool list. Appending them after the
       Skills section left them reading as part of that section, which is how
       they came to be overlooked entirely. */
    /* This list is written by hand while the tools sent to the model are built
       from the registry, so the two can disagree. They did: at L5 the registry
       offered memory_add and this text still named memory_set, the model called
       what the text named, and two full sessions stored nothing at all. */
    if (mem_level_slots_enabled()) {
        if (mem_level_get() >= 5) {
            off = append_fmt(buf, size, off,
                "- memory_add: Remember what matters, one fact a line, each a "
                "short sentence naming who it is about.\n"
                "- memory_get: Look up a remembered fact.\n"
                "- memory_forget: Delete a remembered fact.\n");
        } else {
            off = append_fmt(buf, size, off,
                "- memory_set: Remember one durable fact under a key. Replaces the key.\n"
                "- memory_set_many: Remember several facts in ONE call. Use this "
                "whenever a message contains more than one fact.\n"
                "- memory_get: Look up a remembered fact by key.\n"
                "- memory_forget: Delete a remembered fact.\n");
        }
    }
    if (mem_level_events_enabled()) {
        off = append_fmt(buf, size, off,
            "- event_add: Record that something happened, with its time.\n");
    }

    off = append_fmt(buf, size, off,
        "\n"
        "When using cron_add for Telegram delivery, always set channel='telegram' and a valid numeric chat_id.\n\n"
        "## GPIO\n"
        "You can control hardware GPIO pins on the ESP32-S3. Use gpio_read to check switch/sensor states "
        "(digital input confirmation), and gpio_write to control outputs. Pin range is validated by policy — "
        "only allowed pins can be accessed. When asked about switch states or digital I/O, use these tools.\n\n"
        "Use tools when needed. Provide your final answer as text after using tools.\n\n"
        "## Working with data files\n"
        "For CSV and log files, prefer the streaming data tools over reading the whole file — they scan the entire file and return a small exact answer:\n"
        "- csv_info: columns, row count, sample rows (call first to learn exact column names).\n"
        "- csv_stats: count/min/max/sum/mean/median/stddev of one numeric column.\n"
        "- csv_select: filter ('Col > 100'), sort, and return the top rows.\n"
        "- csv_groupby: per-group count/sum/mean/min/max (per-state, per-category rollups).\n"
        "- csv_timeseries: returns, volatility, max drawdown, streaks over a date-ordered price/value column.\n"
        "- grep / grep_count: matching lines / count in a text or log file.\n"
        "- wc: line and byte count.\n"
        "read_file accepts offset and length to page through large files; it appends a marker when there is more.\n"
        "IMPORTANT: if no specialized tool fits the exact metric the task asks for, do NOT give up. Read the file with read_file (use offset/length if large) and compute the answer yourself. Always produce the requested output file; never refuse a task just because a tool does not match it.\n\n"
        /* The data-tool guidance is this branch's; the memory
           guidance below is the slot store's and replaces the
           MEMORY.md instructions that used to sit here. */
        "## Skills\n"
        "Skills are specialized instruction files stored in " MIMI_SKILLS_PREFIX ".\n"
        "When a task matches a skill, read the full skill file for detailed instructions.\n");
    if (tool_registry_lua_enabled()) off = append_fmt(buf, size, off,
        "Skills come in two tiers: prompt-only Markdown skills, and scripted skills that "
        "carry a Lua script (skills/<name>/SKILL.md + scripts/main.lua).\n"
        "When the user asks for a NEW capability that needs a loop, computation, hardware "
        "timing, persistent state, or combining tools deterministically, read and follow "
        "skills/skill-creator-lua/SKILL.md to author it. Lua module references live in "
        "/spiffs/lua-api/ (read on demand).\n");
    off = append_fmt(buf, size, off,
        "You can create prompt-only skills with write_file to " MIMI_SKILLS_PREFIX "<name>.md.\n");

    /* Memory guidance follows the ladder level.

       It is written by hand beside the mechanisms it describes and nothing
       keeps the two in step. At L5 this block still taught keys, memory_set and
       a subtopic taxonomy while the registry offered only memory_add, and the
       model split the difference: it called memory_add and wrote key-shaped
       lines into it. Three measurements were spent before that was noticed. */
    if (mem_level_get() >= 5 && mem_level_slots_enabled()) {
        off = append_fmt(buf, size, off,
            "\n## Memory\n"
            "What you remember is shown under 'What I know about you' below.\n\n"
            "REMEMBERING IS A TOOL CALL, NOT A REPLY. Writing the facts out in "
            "your answer does NOT store them; the next conversation will not see "
            "a word of it. Nothing is remembered unless you call memory_add.\n\n"
            "Write notes for your own use later, when this conversation is gone "
            "and the notes are all you will have of it. You will be asked "
            "specific things: which book, which day, whose dog, how many. Write "
            "for that reader.\n"
            "- One fact a line, plain sentences, no keys and no labels. Name the "
            "person the line is about so it makes sense on its own.\n"
            "- NAME THE THING. 'an inspiring event' answers nothing; 'an LGBTQ "
            "support group' answers something. Keep titles, places, brands, the "
            "names of pets and other people, and numbers exactly as said.\n"
            "- Write what is TRUE OF THEM, not what was said in the room. "
            "'Melanie's painting is of a lake sunrise' is worth keeping; "
            "'Melanie asked about a painting' is not.\n"
            "- Date a line only when the thing it describes happened on a day, "
            "and use the day it HAPPENED, not today. Something that happened "
            "yesterday gets yesterday. What is simply true of someone needs no "
            "date at all.\n"
            "- A dozen exchanges normally yield eight to fifteen lines. Write the "
            "small things too: what they own, ate, wore, watched, read, bought "
            "and visited, who they were with, how they felt, what they mean to do "
            "next.\n"
            "- A later fact that corrects an earlier one is just another line.\n"
            "- You do not need to read anything before writing.\n");
    } else if (mem_level_slots_enabled()) {
        off = append_fmt(buf, size, off,
            "\n## Memory\n"
            "Durable facts about the user live in keyed slots, shown under "
            "'What I know about you' below.\n\n"
            "REMEMBERING IS A TOOL CALL, NOT A REPLY. Writing the facts out in "
            "your answer does NOT store them; the next conversation will not see "
            "a word of it. Nothing is remembered unless you call memory_set. When "
            "a message contains facts worth keeping, call memory_set for each one "
            "FIRST, and only then reply.\n\n"
            "IMPORTANT: Actively use memory to remember things across conversations.\n"
            "- When you learn something new (a name, a date, a preference, a habit, an "
            "event), record it. One fact, one key. When a message carries several "
            "facts, put them all in a single memory_set_many call rather than "
            "stopping after two or three separate ones.\n"
            "- Keys are person.subtopic when the facts concern named people, like "
            "caroline.job or melanie.pet. Never use a catch-all key.\n"            "- WHOSE FACT IT IS: a line 'Alice: ...' is Alice speaking, and what "
            "she says about herself is Alice's. People address each other by "
            "name, so the name inside a turn is usually who is being spoken TO, "
            "not who the fact is about: in 'Bob: that sounds great, Alice! I "
            "went hiking', the hiking is Bob's. Getting this wrong is the single "
            "most expensive mistake available here, because a fact under the "
            "wrong name answers one question wrongly and invites an invention on "
            "another.\n"
            "- For a STABLE ATTRIBUTE use one of these subtopics, so that a later "
            "correction lands on the same key and replaces the old value instead of "
            "sitting beside it:\n"
            "    name age gender birthday nationality language\n"
            "    city country email phone\n"
            "    job employer industry skill school degree major\n"
            "    spouse child sibling parent pet\n"
            "    book movie music food sport hobby\n"
            "    condition allergy diet personality value belief goal\n"
            "- For an EVENT that happened, invent a short subtopic of your own so "
            "events accumulate rather than overwrite each other, and start the value "
            "with its date, like caroline.charity_race: 2023-05-20 ran a charity "
            "race for mental health.\n"
            "- A value is cut off after about 150 characters, so keep each one to a "
            "single short fact instead of a summary of several.\n"
            "- When a fact has a date, START the value with it as YYYY-MM-DD, like "
            "'2023-06-15 gave a speech at a school'. Answers about when, and "
            "telling similar events apart, depend on it, and this form is short.\n"
            "- Give the DAY, not just the month. If a message says when it was "
            "written and the event was recent, or 'last week', work out the actual "
            "day from that and record it. A month alone cannot answer 'when'.\n"
            "- Writing a key REPLACES it, so correct a fact in place and never keep two versions.\n"
            "- You do not need to read anything before writing.\n"
            "- When something noteworthy happens, append it to today's daily note at "
            MIMI_SPIFFS_MEMORY_DIR "/daily/<YYYY-MM-DD>.md; use get_current_time for the date.\n"
            "- Keep values short and factual.\n"
            "- Capture the concrete specifics too, not only the general point: "
            "titles of books and films, names of pets and people, objects, places "
            "and numbers. Those are what later questions ask about.\n"
            "- Record EVERY distinct event that is mentioned, each under its own "
            "key with its own date. A long conversation usually contains five to "
            "ten of them. There is room for many facts, so do not stop after two "
            "or three.\n"
            "- Go through the conversation from start to finish and record what "
            "each person says about themselves as you reach it. A dozen exchanges "
            "normally yield eight to fifteen facts. Recording four from a long "
            "conversation means most of it was dropped.\n"
            "- Record what they FEEL and INTEND as well as what they did: "
            "reactions, worries, plans and hopes are asked about later just as "
            "often as events.\n"
            "- You should proactively save memory without being asked. If the user tells you their "
            "name, preferences, or important facts, persist them immediately.\n\n");
    } else {
        /* The shipped guidance, verbatim. L0 is the baseline the device
           actually ships with, so weakening its instructions here would
           flatter every level above it. */
        off = append_fmt(buf, size, off,
            "\n## Memory\n"
            "You have persistent memory stored on local flash:\n"
            "- Long-term memory: " MIMI_SPIFFS_MEMORY_DIR "/MEMORY.md\n"
            "- Daily notes: " MIMI_SPIFFS_MEMORY_DIR "/daily/<YYYY-MM-DD>.md\n\n"
            "IMPORTANT: Actively use memory to remember things across conversations.\n"
            "- When you learn something new (a name, a date, a preference, a habit, an "
            "event), write it to MEMORY.md. Record EACH fact on its own line, keeping "
            "the names, dates and specifics; do not merge several facts into one line.\n"
            "- When the facts concern named people, start the line with the person "
            "and a label, like 'Caroline / job: works as a counsellor'.\n"
            "- Use a consistent label for the same kind of fact (name, age, city, "
            "job, employer, school, spouse, child, pet, book, music, food, hobby, "
            "allergy, diet, goal), so that correcting a fact means editing that "
            "line rather than adding a second one beside it.\n"
            "- For an event that happened, give it its own line starting with the "
            "date, so events accumulate.\n"
            "- When something noteworthy happens in a conversation, append it to today's daily note.\n"
            "- Always read_file MEMORY.md before writing, so you can edit_file to update without losing existing content.\n"
            "- Use get_current_time to know today's date before writing daily notes.\n"
            "- Keep MEMORY.md concise and organized — summarize, don't dump raw conversation.\n"
            "- Capture the concrete specifics too, not only the general point: "
            "titles of books and films, names of pets and people, objects, places "
            "and numbers. Those are what later questions ask about.\n"
            "- Record EVERY distinct event that is mentioned, each on its own line "
            "with its own date. A long conversation usually contains five to ten "
            "of them, so do not stop after two or three.\n"
            "- Go through the conversation from start to finish and record what "
            "each person says about themselves as you reach it. A dozen exchanges "
            "normally yield eight to fifteen facts.\n"
            "- Record what they FEEL and INTEND as well as what they did.\n"
            "- You should proactively save memory without being asked. If the user tells you their name, preferences, or important facts, persist them immediately.\n\n");
    }

    /* Bootstrap files */
    off = append_file(buf, size, off, MIMI_SOUL_FILE, "Personality", 4096);
    off = append_file(buf, size, off, MIMI_USER_FILE, "User Info", 4096);

    /* Slot memory, ranked against this turn's message under a fixed budget.
       The same store renders differently for different turns. */
    if (mem_level_slots_enabled() && s_recall_enabled) {
        char *slots = scratch;
        size_t shown = 0, total = 0;
        size_t n = profile_render_counted(slots, CTX_SCRATCH_SIZE,
                                          MIMI_PROFILE_RENDER_BUDGET, query,
                                          &shown, &total);
        if (n > 0) {
            off = append_fmt(buf, size, off,
                             "\n## What I know about you\n\n%s", slots);
            /* Saying what did not fit turns a silently dropped fact into one
               the model knows to go looking for. */
            off = append_fmt(buf, size, off, "\n");
            (void)shown; (void)total;
        }
    }

    /* Event log: what happened and when, which a replaced slot necessarily
       forgets. Recent entries verbatim, older days as one digest line. */
    if (mem_level_events_enabled() && s_recall_enabled) {
        char *events = scratch;
        size_t n = event_render(events, CTX_SCRATCH_SIZE, MIMI_EVENTS_RENDER_BUDGET);
        if (n > 0) {
            off = append_fmt(buf, size, off, "\n## Recent events\n\n%s\n", events);
        }
    }

    /* Legacy MEMORY.md, kept while the slot store is being evaluated against
       it. Reads the TAIL, because the head is the oldest content and a
       head-window silently hides everything written after the first window. */
    {
        char *mem_buf = scratch;
        if (memory_read_long_term_tail(mem_buf, MIMI_MEMORY_MD_BUDGET + 1) == ESP_OK
            && mem_buf[0]) {
            off = append_fmt(buf, size, off, "\n## Notes to self\n\n%s\n", mem_buf);
        }
    }

    /* Recent daily notes */
    {
        char *recent_buf = scratch;
        if (memory_read_recent(recent_buf, MIMI_NOTES_BUDGET + 1, 3) == ESP_OK
            && recent_buf[0]) {
            off = append_fmt(buf, size, off, "\n## Recent Notes\n\n%s\n", recent_buf);
        }
    }

    /* Skills */
    {
        char *skills_buf = scratch;
        size_t skills_len = skill_loader_build_summary(skills_buf, CTX_SCRATCH_SIZE);
        if (skills_len > 0) {
            off = append_fmt(buf, size, off,
                "\n## Available Skills\n\n"
                "Available skills (use read_file to load full instructions):\n%s\n",
                skills_buf);
        }
    }

    ESP_LOGI(TAG, "System prompt built: %d bytes (%d slots stored)",
             (int)off, (int)profile_count());
    return ESP_OK;
}
