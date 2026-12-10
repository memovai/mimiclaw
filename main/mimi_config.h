#pragma once

#include "sdkconfig.h"
#ifdef CONFIG_MIMI_BENCHMARK
#define MIMI_BENCHMARK_ENABLED 1
#else
#define MIMI_BENCHMARK_ENABLED 0
#endif

/* MimiClaw Global Configuration */

/* Build-time secrets (highest priority, override NVS) */
#if __has_include("mimi_secrets.h")
#include "mimi_secrets.h"
#endif

#ifndef MIMI_SECRET_WIFI_SSID
#define MIMI_SECRET_WIFI_SSID       ""
#endif
#ifndef MIMI_SECRET_WIFI_PASS
#define MIMI_SECRET_WIFI_PASS       ""
#endif
#ifndef MIMI_SECRET_TG_TOKEN
#define MIMI_SECRET_TG_TOKEN        ""
#endif
#ifndef MIMI_SECRET_API_KEY
#define MIMI_SECRET_API_KEY         ""
#endif
#ifndef MIMI_SECRET_MODEL
#define MIMI_SECRET_MODEL           ""
#endif
#ifndef MIMI_SECRET_MODEL_PROVIDER
#define MIMI_SECRET_MODEL_PROVIDER  "anthropic"
#endif
#ifndef MIMI_SECRET_MINIMAX_REGION
#define MIMI_SECRET_MINIMAX_REGION  "global_en"
#endif
#ifndef MIMI_SECRET_PROXY_HOST
#define MIMI_SECRET_PROXY_HOST      ""
#endif
#ifndef MIMI_SECRET_PROXY_PORT
#define MIMI_SECRET_PROXY_PORT      ""
#endif
#ifndef MIMI_SECRET_PROXY_TYPE
#define MIMI_SECRET_PROXY_TYPE      ""
#endif
#ifndef MIMI_SECRET_SEARCH_KEY
#define MIMI_SECRET_SEARCH_KEY      ""
#endif
#ifndef MIMI_SECRET_FEISHU_APP_ID
#define MIMI_SECRET_FEISHU_APP_ID   ""
#endif
#ifndef MIMI_SECRET_FEISHU_APP_SECRET
#define MIMI_SECRET_FEISHU_APP_SECRET ""
#endif
#ifndef MIMI_SECRET_TAVILY_KEY
#define MIMI_SECRET_TAVILY_KEY      ""
#endif

/* WiFi */
#define MIMI_WIFI_MAX_RETRY          10
#define MIMI_WIFI_RETRY_BASE_MS      1000
#define MIMI_WIFI_RETRY_MAX_MS       30000

/* Telegram Bot */
#define MIMI_TG_POLL_TIMEOUT_S       30
#define MIMI_TG_MAX_MSG_LEN          4096
#define MIMI_TG_POLL_STACK           (12 * 1024)
#define MIMI_TG_POLL_PRIO            5
#define MIMI_TG_POLL_CORE            0
#define MIMI_TG_CARD_SHOW_MS         3000
#define MIMI_TG_CARD_BODY_SCALE      3

/* Feishu Bot */
#define MIMI_FEISHU_MAX_MSG_LEN          4096
#define MIMI_FEISHU_POLL_STACK           (12 * 1024)
#define MIMI_FEISHU_POLL_PRIO            5
#define MIMI_FEISHU_POLL_CORE            0
#define MIMI_FEISHU_WEBHOOK_PORT         18790
#define MIMI_FEISHU_WEBHOOK_PATH         "/feishu/events"
#define MIMI_FEISHU_WEBHOOK_MAX_BODY     (16 * 1024)

/* Agent Loop */
#define MIMI_AGENT_STACK             (24 * 1024)
#define MIMI_AGENT_PRIO              6
#define MIMI_AGENT_CORE              1
#define MIMI_AGENT_MAX_HISTORY       20
/* Thinking models issue one tool call per step and work forward in small
   moves, so a task a batching model finishes in a handful of calls can take
   fifteen or twenty. Ten ended such turns before they produced an answer. */
#define MIMI_AGENT_MAX_TOOL_ITER     24
/* A response carrying neither text nor a tool call ends the turn with an
   error, and current Gemini models emit one intermittently (the documented
   MALFORMED_FUNCTION_CALL). Retrying the same request costs one call and
   usually succeeds, where giving up costs the whole task. */
#define MIMI_AGENT_MAX_EMPTY_RETRY   3
#define MIMI_AGENT_MAX_HTTP_RETRY    2      /* re-send a failed LLM call, not the turn */
#define MIMI_AGENT_COMPACT_DEFAULT   true   /* truncate older tool results in-turn (T1) */
#define MIMI_AGENT_COMPACT_KEEP      1000   /* bytes kept per older tool result (head 600 + tail 200) */
#define MIMI_AGENT_EMPTY_RETRY_MS    400
/* A thinking model narrates between tool calls, and a turn carrying only that
   narration was read as the final answer: the loop stopped, and the file the
   task asked for was never written. 19 of 156 PinchBench runs ended that way,
   in under 50 seconds with a 236-character reply, against 1540 characters and
   0.638 for the runs that finished. A reply shorter than this, arriving after a
   tool has already run, is treated as a thought and the loop continues. */
#define MIMI_AGENT_THOUGHT_MAX_CHARS 600
/* How many times a turn may continue past such a reply before it is taken at
   face value, so a genuinely short answer still ends the turn. */
#define MIMI_AGENT_MAX_THOUGHT_NUDGE 3
/* Not ending a turn on a thought also stops a hopeless task ending early, and
   four PinchBench tasks went from failing in 12 to 39 seconds to failing in
   1054 to 2254. The ones that were merely stopping early finish in 60 and 111,
   so a turn that has run this long is not about to succeed. */
#define MIMI_AGENT_MAX_TURN_MS (8 * 60 * 1000)
#define MIMI_MAX_TOOL_CALLS          4
#define MIMI_AGENT_SEND_WORKING_STATUS 1

/* Timezone (POSIX TZ format) */
#define MIMI_TIMEZONE                "PST8PDT,M3.2.0,M11.1.0"

/* LLM */
#define MIMI_LLM_DEFAULT_MODEL       "claude-opus-4-5"
#define MIMI_LLM_PROVIDER_DEFAULT    "anthropic"
#define MIMI_LLM_MAX_TOKENS          16384   /* reasoning tokens count against this; 4096 cut off long scripts */
#define MIMI_LLM_API_URL             "https://api.anthropic.com/v1/messages"
#define MIMI_OPENAI_API_URL          "https://api.openai.com/v1/chat/completions"
/* MiniMax — OpenAI-compatible endpoint. Two regions are available and selected
 * at runtime: "global_en" (api.minimax.io) and "cn_zh" (api.minimaxi.com).
 * Default model is MiniMax-M3.1-Flash, with MiniMax-M3 and MiniMax-M4 as alternatives. */
#define MIMI_MINIMAX_DEFAULT_MODEL   "MiniMax-M3.1-Flash"
#define MIMI_MINIMAX_REGION_DEFAULT  "global_en"
#define MIMI_MINIMAX_API_URL_GLOBAL  "https://api.minimax.io/v1/chat/completions"
#define MIMI_MINIMAX_API_URL_CN      "https://api.minimaxi.com/v1/chat/completions"
#define MIMI_MINIMAX_API_HOST_GLOBAL "api.minimax.io"
#define MIMI_MINIMAX_API_HOST_CN     "api.minimaxi.com"
#define MIMI_MINIMAX_API_PATH        "/v1/chat/completions"

/* Embeddings come from a model the device cannot run but can call. Ranking by
   them scored 55.92 against word overlap's 38.16 on the device's own 2 KB
   budget, so the call buys 17.8 points. 256 dimensions keeps 91% of what 1536
   gives for a sixth of the storage. */
#define MIMI_OPENAI_EMBED_URL        "https://api.openai.com/v1/embeddings"
#define MIMI_OPENAI_EMBED_PATH       "/v1/embeddings"
#define MIMI_EMBED_MODEL             "text-embedding-3-small"
/* Google serves an OpenAI-compatible surface, so the OpenAI request and
   response format is reused and only the host and path differ. */
#define MIMI_GEMINI_API_URL          "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions"
#define MIMI_GEMINI_API_HOST         "generativelanguage.googleapis.com"
#define MIMI_GEMINI_API_PATH         "/v1beta/openai/chat/completions"
#define MIMI_LLM_API_VERSION         "2023-06-01"
#define MIMI_LLM_STREAM_BUF_SIZE     (32 * 1024)
#define MIMI_LLM_LOG_VERBOSE_PAYLOAD 0
#define MIMI_LLM_LOG_PREVIEW_BYTES   160

/* Message Bus */
#define MIMI_BUS_QUEUE_LEN           16
#define MIMI_OUTBOUND_STACK          (12 * 1024)
#define MIMI_OUTBOUND_PRIO           5
#define MIMI_OUTBOUND_CORE           0

/* Memory / SPIFFS */
#define MIMI_SPIFFS_BASE             "/spiffs"
#define MIMI_SPIFFS_CONFIG_DIR       MIMI_SPIFFS_BASE "/config"
#define MIMI_SPIFFS_MEMORY_DIR       MIMI_SPIFFS_BASE "/memory"
#define MIMI_SPIFFS_SESSION_DIR      MIMI_SPIFFS_BASE "/sessions"
#define MIMI_MEMORY_FILE             MIMI_SPIFFS_MEMORY_DIR "/MEMORY.md"
#define MIMI_SOUL_FILE               MIMI_SPIFFS_CONFIG_DIR "/SOUL.md"
#define MIMI_USER_FILE               MIMI_SPIFFS_CONFIG_DIR "/USER.md"
#define MIMI_CONTEXT_BUF_SIZE        (16 * 1024)
#define MIMI_SESSION_MAX_MSGS        20

/* Slotted profile memory (docs/design/slotted-memory.md).
   Memory bytes entering the prompt are re-uploaded on every model call, so
   the render budget, not the store size, is the resource being managed. */
#define MIMI_PROFILE_FILE            MIMI_SPIFFS_MEMORY_DIR "/profile.tsv"
#define MIMI_PROFILE_RENDER_BUDGET   2048   /* bytes of prompt per turn      */
#define MIMI_PROFILE_FLUSH_THRESHOLD 8      /* sets before a flash write     */
#define MIMI_MEMORY_MD_BUDGET        4096   /* legacy MEMORY.md tail window  */
#define MIMI_NOTES_BUDGET            2048   /* recent daily notes window     */
#define MIMI_EVENTS_FILE             MIMI_SPIFFS_MEMORY_DIR "/events.tsv"
#define MIMI_EVENTS_RENDER_BUDGET    1024   /* event log prompt window       */

/* RQ2a memory ladder. Each level adds one mechanism to the level below, and
   the levels are the ablation builds the chapter reports. The mechanisms are
   runtime-switchable (see profile_store.h), so one board sweeps the ladder
   with `mem_level N` on the console; this is only the boot default. */
#define MIMI_MEM_L0_MARKDOWN  0   /* MEMORY.md window only, no slots          */
#define MIMI_MEM_L1_SLOTS     1   /* + slot store, recency/class order        */
#define MIMI_MEM_L2_EVENTS    2   /* + decaying event log                     */
#define MIMI_MEM_L3_RANKED    3   /* + query-ranked budget rendering          */
#define MIMI_MEM_L4_BATCHED   4   /* + buffered batched extraction            */

#ifndef MIMI_MEM_LEVEL
#define MIMI_MEM_LEVEL        MIMI_MEM_L3_RANKED
#endif

/* Cron / Heartbeat */
#define MIMI_CRON_FILE               MIMI_SPIFFS_BASE "/cron.json"
#define MIMI_CRON_MAX_JOBS           16
#define MIMI_CRON_CHECK_INTERVAL_MS  (60 * 1000)
#define MIMI_HEARTBEAT_FILE          MIMI_SPIFFS_BASE "/HEARTBEAT.md"
#define MIMI_HEARTBEAT_INTERVAL_MS   (30 * 60 * 1000)

/* GPIO */
#define MIMI_GPIO_CONFIG_SECTION     1   /* enable GPIO tools */

/* Skills */
#define MIMI_SKILLS_PREFIX           MIMI_SPIFFS_BASE "/skills/"

/* Lua scripting (sandboxed skill scripts) */
#define MIMI_LUA_HEAP_MAX            (1024 * 1024) /* interpreter heap cap, PSRAM; 64 KB was hit by 8 KB model-written scripts */
#define MIMI_LUA_TIMEOUT_MS_DEFAULT  10000
#define MIMI_LUA_TIMEOUT_MS_MAX      30000
#define MIMI_LUA_PRINT_CAP           1024          /* captured print() bytes */

/* WebSocket Gateway */
#define MIMI_WS_PORT                 18789
#define MIMI_WS_MAX_CLIENTS          4

/* Serial CLI */
#define MIMI_CLI_STACK               (4 * 1024)
#define MIMI_CLI_PRIO                3
#define MIMI_CLI_CORE                0

/* NVS Namespaces */
#define MIMI_NVS_WIFI                "wifi_config"
#define MIMI_NVS_TG                  "tg_config"
#define MIMI_NVS_FEISHU              "feishu_config"
#define MIMI_NVS_LLM                 "llm_config"
#define MIMI_NVS_PROXY               "proxy_config"
#define MIMI_NVS_SEARCH              "search_config"

/* NVS Keys */
#define MIMI_NVS_KEY_SSID            "ssid"
#define MIMI_NVS_KEY_PASS            "password"
#define MIMI_NVS_KEY_TG_TOKEN        "bot_token"
#define MIMI_NVS_KEY_FEISHU_APP_ID   "app_id"
#define MIMI_NVS_KEY_FEISHU_APP_SECRET "app_secret"
#define MIMI_NVS_KEY_API_KEY         "api_key"
#define MIMI_NVS_KEY_TAVILY_KEY      "tavily_key"
#define MIMI_NVS_KEY_MODEL           "model"
#define MIMI_NVS_KEY_PROVIDER        "provider"
#define MIMI_NVS_KEY_MINIMAX_REGION  "mm_region"
#define MIMI_NVS_KEY_PROXY_HOST      "host"
#define MIMI_NVS_KEY_PROXY_PORT      "port"
#define MIMI_NVS_KEY_PROXY_TYPE      "proxy_type"

/* WiFi Onboarding (Captive Portal) */
#define MIMI_ONBOARD_AP_PREFIX    "MimiClaw-"
#define MIMI_ONBOARD_AP_PASS      ""          /* open network */
#define MIMI_ONBOARD_HTTP_PORT    80
#define MIMI_ONBOARD_DNS_STACK    (4 * 1024)
#define MIMI_ONBOARD_MAX_SCAN     20
