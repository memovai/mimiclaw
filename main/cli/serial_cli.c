#include "experiment_probe.h"
#include "serial_cli.h"
#include "offline_skill.h"
#include "mimi_config.h"
#include "memory/mem_level.h"
#include "agent/context_builder.h"
#include "agent/agent_loop.h"
#include "bus/message_bus.h"
#include "memory/profile_store.h"
#include "memory/event_log.h"
#include "wifi/wifi_manager.h"
#include "channels/telegram/telegram_bot.h"
#include "channels/feishu/feishu_bot.h"
#include "llm/llm_proxy.h"
#include "esp_timer.h"
#include "memory/memory_store.h"
#include "memory/session_mgr.h"
#include "proxy/http_proxy.h"
#include "tools/tool_registry.h"
#include "tools/tool_web_search.h"
#include "cron/cron_service.h"
#include "heartbeat/heartbeat.h"
#include "skills/skill_loader.h"
#include "skill_version.h"

#include <string.h>
#include <inttypes.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <dirent.h>
#include "esp_log.h"
#include "esp_console.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "mbedtls/base64.h"
#include "esp_spiffs.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "argtable3/argtable3.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "cli";

#ifdef MIMI_MEMORY_EXPERIMENTS
static int cmd_mem_import(int argc, char **argv)
{
    (void)argc;(void)argv;
    FILE *f=fopen("/spiffs/mechanism-store.json","r"); if(!f) return 1;
    fseek(f,0,SEEK_END);long len=ftell(f);rewind(f);
    if(len<2 || len>131072){fclose(f);return 1;}
    char *text=heap_caps_calloc(1,(size_t)len+1,MALLOC_CAP_SPIRAM);if(!text){fclose(f);return 2;}
    size_t got=fread(text,1,(size_t)len,f);fclose(f);
    cJSON *root=got==(size_t)len?cJSON_Parse(text):NULL;free(text);if(!root)return 1;
    cJSON *facts=cJSON_GetObjectItem(root,"facts");int count=cJSON_GetArraySize(facts);
    if(count<1||count>PROFILE_MAX_SLOTS){cJSON_Delete(root);return 1;}
    int rc=profile_clear(); cJSON *item;
    cJSON_ArrayForEach(item,facts){
        const char *key=cJSON_GetStringValue(cJSON_GetObjectItem(item,"key"));
        const char *value=cJSON_GetStringValue(cJSON_GetObjectItem(item,"value"));
        if(!key||!value||strlen(key)>=PROFILE_KEY_MAX||strlen(value)>=PROFILE_VAL_MAX){rc=1;break;}
        if(profile_set(key,value)!=ESP_OK){rc=1;break;}
    }
    if(!rc)rc=profile_flush();
    if(!rc){profile_store_deinit();rc=profile_store_init();}
    printf("IMPORT rc=%d count=%u expected=%d\n",rc,(unsigned)profile_count(),count);
    cJSON_Delete(root);return rc;
}

static int cmd_mem_measure(int argc, char **argv)
{
    if (argc < 3 || argc > 4) return 1;
    unsigned budget = (unsigned)atoi(argv[2]);
    if (budget < 32 || budget > 65536) return 1;
    char *buf = heap_caps_calloc(1, budget + 1, MALLOC_CAP_SPIRAM);
    if (!buf) return 2;
    int64_t t0 = esp_timer_get_time();
    size_t n = 0;
    if (!strcmp(argv[1], "lexical")) {
        n = profile_eval_render(buf, budget + 1, budget, argc > 3 ? argv[3] : "");
    } else if (!strcmp(argv[1], "recent_tail") || !strcmp(argv[1], "no_query") ||
               !strcmp(argv[1], "query_flat") || !strcmp(argv[1], "query_group")) {
        int mode=!strcmp(argv[1], "recent_tail") ? 0 : !strcmp(argv[1], "no_query") ? 1 : !strcmp(argv[1], "query_flat") ? 2 : 3;
        n=profile_mechanism_render(buf,budget+1,budget,argc>3?argv[3]:"",mode);
    } else if (!strcmp(argv[1], "notes")) {
        memory_read_long_term_tail(buf, budget + 1);
        n = strlen(buf);
    } else if (!strcmp(argv[1], "all")) {
        n = profile_each(buf, budget + 1);
    } else { free(buf); return 1; }
    int64_t elapsed = esp_timer_get_time() - t0;
    cJSON *r = cJSON_CreateObject();
    if (!r) { free(buf); return 2; }
    cJSON_AddNumberToObject(r, "bytes", n);
    cJSON_AddNumberToObject(r, "budget", budget);
    cJSON_AddNumberToObject(r, "device_us", elapsed);
    cJSON_AddStringToObject(r, "mode", argv[1]);
    cJSON_AddStringToObject(r, "text", buf);
    char *json = cJSON_PrintUnformatted(r);
    if (json) printf("MEASURE %s\nMEASURE_END\n", json);
    int rc = json ? 0 : 2;
    free(json); cJSON_Delete(r); free(buf);
    return rc;
}

static int cmd_mem_bench(int argc, char **argv)
{
    if (argc != 6 || (strcmp(argv[3], "lexical") && strcmp(argv[3], "vector")) ||
        (strcmp(argv[4], "flat") && strcmp(argv[4], "grouped"))) {
        printf("usage: mem_bench N budget lexical|vector flat|grouped repeats\n");
        return 1;
    }
    int rc = profile_bench_run((unsigned)atoi(argv[1]), (unsigned)atoi(argv[2]),
                              !strcmp(argv[3], "vector"), !strcmp(argv[4], "grouped"),
                              (unsigned)atoi(argv[5]));
    printf("BENCH_END rc=%d\n", rc);
    return rc;
}
#endif

/* --- wifi_set command --- */
static struct {
    struct arg_str *ssid;
    struct arg_str *password;
    struct arg_end *end;
} wifi_set_args;

static int cmd_wifi_set(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&wifi_set_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, wifi_set_args.end, argv[0]);
        return 1;
    }
    wifi_manager_set_credentials(wifi_set_args.ssid->sval[0],
                                  wifi_set_args.password->sval[0]);
    printf("WiFi credentials saved. Restart to apply.\n");
    return 0;
}

/* --- wifi_status command --- */
static int cmd_wifi_status(int argc, char **argv)
{
    printf("WiFi connected: %s\n", wifi_manager_is_connected() ? "yes" : "no");
    printf("IP: %s\n", wifi_manager_get_ip());
    return 0;
}

static int cmd_tg_owner(int argc, char **argv)
{
    bool set = argc == 3 && !strcmp(argv[1], "set");
    bool clear = argc == 2 && !strcmp(argv[1], "clear");
    if (set || clear) {
        esp_err_t err = telegram_owner_set(set ? argv[2] : NULL);
        if (err != ESP_OK) {
            printf("Owner change failed (%s). Check tg_owner status.\n", esp_err_to_name(err));
            return 1;
        }
    } else if (argc != 1 && !(argc == 2 && !strcmp(argv[1], "status"))) {
        puts("Usage: tg_owner status | set <telegram_user_id> | clear");
        return 1;
    }
    int64_t id = telegram_owner_get();
    if (id < 0) puts("Telegram inbound blocked (storage error).");
    else if (!id) puts("Telegram owner filter off.");
    else printf("Telegram private messages only from %" PRId64 "\n", id);
    return id < 0;
}

/* --- set_tg_token command --- */
static struct {
    struct arg_str *token;
    struct arg_end *end;
} tg_token_args;

static int cmd_set_tg_token(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&tg_token_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, tg_token_args.end, argv[0]);
        return 1;
    }
    telegram_set_token(tg_token_args.token->sval[0]);
    printf("Telegram bot token saved.\n");
    return 0;
}

/* --- set_feishu_creds command --- */
static struct {
    struct arg_str *app_id;
    struct arg_str *app_secret;
    struct arg_end *end;
} feishu_creds_args;

/* --- feishu_send command --- */
static struct {
    struct arg_str *receive_id;
    struct arg_str *text;
    struct arg_end *end;
} feishu_send_args;

static int cmd_set_feishu_creds(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&feishu_creds_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, feishu_creds_args.end, argv[0]);
        return 1;
    }
    feishu_set_credentials(feishu_creds_args.app_id->sval[0],
                          feishu_creds_args.app_secret->sval[0]);
    printf("Feishu credentials saved.\n");
    return 0;
}

static int cmd_feishu_send(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&feishu_send_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, feishu_send_args.end, argv[0]);
        return 1;
    }

    esp_err_t err = feishu_send_message(feishu_send_args.receive_id->sval[0],
                                        feishu_send_args.text->sval[0]);
    printf("feishu_send status: %s\n", esp_err_to_name(err));
    return (err == ESP_OK) ? 0 : 1;
}

/* --- set_api_key command --- */
static struct {
    struct arg_str *key;
    struct arg_end *end;
} api_key_args;

static int cmd_set_api_key(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&api_key_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, api_key_args.end, argv[0]);
        return 1;
    }
    llm_set_api_key(api_key_args.key->sval[0]);
    printf("API key saved.\n");
    return 0;
}

/* --- set_model command --- */
static struct {
    struct arg_str *model;
    struct arg_end *end;
} model_args;

static int cmd_set_model(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&model_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, model_args.end, argv[0]);
        return 1;
    }
    llm_set_model(model_args.model->sval[0]);
    printf("Model set.\n");
    return 0;
}

/* --- set_model_provider command --- */
static struct {
    struct arg_str *provider;
    struct arg_end *end;
} provider_args;

static int cmd_set_model_provider(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&provider_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, provider_args.end, argv[0]);
        return 1;
    }
    llm_set_provider(provider_args.provider->sval[0]);
    printf("Model provider set.\n");
    return 0;
}

/* --- memory_read command --- */

/* --- cat: print a SPIFFS file (for benchmark result retrieval) --- */
static struct { struct arg_str *path; struct arg_end *end; } cat_args;
static int cmd_cat(int argc, char **argv) {
    int nerr = arg_parse(argc, argv, (void**)&cat_args);
    if (nerr) { arg_print_errors(stderr, cat_args.end, argv[0]); return 1; }
    FILE *fp = fopen(cat_args.path->sval[0], "r");
    if (!fp) { printf("CAT_ERR: not found\n"); return 0; }
    printf("CAT_BEGIN %s\n", cat_args.path->sval[0]);
    char buf[512]; size_t r;
    while ((r = fread(buf, 1, sizeof(buf)-1, fp)) > 0) { buf[r]='\0'; printf("%s", buf); }
    fclose(fp);
    printf("\nCAT_END\n");
    return 0;
}


/* catb <path> <offset> <len>: one window of a file, base64-encoded, with the file's
   total size, so the harness can read back outputs of any size in verified pieces
   (a single cat of more than ~32 KB does not survive the console reliably). */
static struct { struct arg_str *path; struct arg_int *offset; struct arg_int *len; struct arg_end *end; } catb_args;
static int cmd_catb(int argc, char **argv) {
    int nerr = arg_parse(argc, argv, (void**)&catb_args);
    if (nerr) { arg_print_errors(stderr, catb_args.end, argv[0]); return 1; }
    FILE *fp = fopen(catb_args.path->sval[0], "rb");
    if (!fp) { printf("CATB_ERR: not found\n"); return 0; }
    fseek(fp, 0, SEEK_END);
    long total = ftell(fp);
    long off = catb_args.offset->ival[0];
    int want = catb_args.len->ival[0];
    if (want < 0) want = 0;
    if (want > 12288) want = 12288;
    unsigned char *raw = heap_caps_malloc(12288, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    unsigned char *enc = heap_caps_malloc(16400, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!raw || !enc) { free(raw); free(enc); fclose(fp); printf("CATB_ERR: no memory\n"); return 0; }
    fseek(fp, off, SEEK_SET);
    size_t n = fread(raw, 1, (size_t)want, fp);
    fclose(fp);
    size_t olen = 0;
    mbedtls_base64_encode(enc, 16400, &olen, raw, n);
    enc[olen] = '\0';
    printf("CATB_BEGIN %ld %ld %u\n", total, off, (unsigned)n);
    fwrite(enc, 1, olen, stdout);
    printf("\nCATB_END\n");
    fflush(stdout);
    free(raw); free(enc);
    return 0;
}

/* spiffs [gc]: partition size and bytes in use (SPIFFS counts deleted pages until they
   are collected); "spiffs gc" runs a full garbage collection first. */
static struct { struct arg_str *op; struct arg_end *end; } spiffs_args;
static int cmd_spiffs(int argc, char **argv) {
    int nerr = arg_parse(argc, argv, (void**)&spiffs_args);
    if (nerr) { arg_print_errors(stderr, spiffs_args.end, argv[0]); return 1; }
    size_t total = 0, used = 0;
    esp_spiffs_info(NULL, &total, &used);
    if (spiffs_args.op->count && strcmp(spiffs_args.op->sval[0], "check") == 0) {
        esp_err_t e = esp_spiffs_check(NULL);   /* consistency check and repair */
        size_t used2 = 0; esp_spiffs_info(NULL, &total, &used2);
        printf("SPIFFS check=%s total=%u used_before=%u used=%u\n", esp_err_to_name(e), (unsigned)total, (unsigned)used, (unsigned)used2);
    } else if (spiffs_args.op->count && strcmp(spiffs_args.op->sval[0], "gc") == 0) {
        esp_err_t e = esp_spiffs_gc(NULL, total);   /* try to free as much as possible */
        size_t used2 = 0; esp_spiffs_info(NULL, &total, &used2);
        printf("SPIFFS gc=%s total=%u used_before=%u used=%u\n", esp_err_to_name(e), (unsigned)total, (unsigned)used, (unsigned)used2);
    } else {
        printf("SPIFFS total=%u used=%u\n", (unsigned)total, (unsigned)used);
    }
    return 0;
}

/* fnv <path>: size and FNV-1a 32 of a file, so the harness can skip re-staging an
   input that is already on flash byte for byte. */
static struct { struct arg_str *path; struct arg_end *end; } fnv_args;
static int cmd_fnv(int argc, char **argv) {
    int nerr = arg_parse(argc, argv, (void**)&fnv_args);
    if (nerr) { arg_print_errors(stderr, fnv_args.end, argv[0]); return 1; }
    FILE *fp = fopen(fnv_args.path->sval[0], "rb");
    if (!fp) { printf("FNV_ERR: not found\n"); return 0; }
    uint32_t h = 2166136261u; unsigned char buf[512]; size_t r, total = 0;
    while ((r = fread(buf, 1, sizeof(buf), fp)) > 0) {
        for (size_t i = 0; i < r; i++) { h ^= buf[i]; h *= 16777619u; }
        total += r;
    }
    fclose(fp);
    printf("FNV %u %08lx\n", (unsigned)total, (unsigned long)h);
    return 0;
}

/* --- rm / ls / lua_tools: what an experiment harness needs between arms --- */
static struct { struct arg_str *path; struct arg_end *end; } rm_args;
static int cmd_rm(int argc, char **argv) {
    int nerr = arg_parse(argc, argv, (void**)&rm_args);
    if (nerr) { arg_print_errors(stderr, rm_args.end, argv[0]); return 1; }
    printf(remove(rm_args.path->sval[0]) == 0 ? "RM_OK\n" : "RM_ERR\n");
    return 0;
}
static struct { struct arg_str *prefix; struct arg_end *end; } ls_args;
static int cmd_ls(int argc, char **argv) {
    int nerr = arg_parse(argc, argv, (void**)&ls_args);
    if (nerr) { arg_print_errors(stderr, ls_args.end, argv[0]); return 1; }
    const char *prefix = ls_args.prefix->count ? ls_args.prefix->sval[0] : "";
    if (strncmp(prefix, "/spiffs/", 8) == 0) prefix += 8;
    DIR *d = opendir("/spiffs");
    if (!d) { printf("LS_ERR\n"); return 0; }
    printf("LS_BEGIN\n");
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, prefix, strlen(prefix)) != 0) continue;
        char full[300]; snprintf(full, sizeof(full), "/spiffs/%s", e->d_name);
        struct stat st; long sz = (stat(full, &st) == 0) ? (long)st.st_size : -1;
        printf("%s\t%ld\n", e->d_name, sz);
    }
    closedir(d);
    printf("LS_END\n");
    return 0;
}
static struct { struct arg_str *state; struct arg_end *end; } compact_args;
static int cmd_compact(int argc, char **argv) {
    int nerr = arg_parse(argc, argv, (void**)&compact_args);
    if (nerr) { arg_print_errors(stderr, compact_args.end, argv[0]); return 1; }
    if (compact_args.state->count) {
        const char *s = compact_args.state->sval[0];
        agent_loop_set_compact(strcmp(s, "on") == 0 || strcmp(s, "1") == 0);
    }
    printf("compact=%s\n", agent_loop_compact_enabled() ? "on" : "off");
    return 0;
}
static struct { struct arg_str *state; struct arg_end *end; } luat_args;
static int cmd_uptime(int argc, char **argv) {
    (void)argc; (void)argv;
    static const char *reasons[] = {"unknown", "poweron", "ext", "sw", "panic", "int_wdt", "task_wdt", "wdt",
                                    "deepsleep", "brownout", "sdio", "usb", "jtag", "efuse", "pwr_glitch", "cpu_lockup"};
    int r = (int)esp_reset_reason();
    printf("uptime_ms=%lld reset_reason=%s\n", esp_timer_get_time() / 1000,
           (r >= 0 && r < (int)(sizeof(reasons) / sizeof(reasons[0]))) ? reasons[r] : "?");
    return 0;
}

/* exp [plan=on|off] [k=N] [guards=on|off] [fault=PERMILLE] [lua=on|off]
 * Sets any given experiment switch and always prints all of them, so a
 * harness can set an arm and read it back in one exchange. */
static int cmd_exp(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (!eq) continue;
        *eq = '\0';
        const char *k = argv[i], *v = eq + 1;
        bool on = strcmp(v, "on") == 0 || strcmp(v, "1") == 0;
        if (strcmp(k, "plan") == 0) tool_registry_set_plan(on);
        else if (strcmp(k, "k") == 0) tool_registry_set_plan_k(atoi(v));
        else if (strcmp(k, "guards") == 0) tool_registry_set_plan_guards(on);
        else if (strcmp(k, "fault") == 0) tool_registry_set_fault_permille(atoi(v));
        else if (strcmp(k, "lua") == 0) tool_registry_set_lua_enabled(on);
    }
    printf("EXP plan=%s k=%d guards=%s fault=%d injected=%u lua=%s\n",
           tool_registry_plan_enabled() ? "on" : "off", tool_registry_plan_k(),
           tool_registry_plan_guards() ? "on" : "off", tool_registry_fault_permille(),
           tool_registry_faults_injected(), tool_registry_lua_enabled() ? "on" : "off");
    return 0;
}

static int cmd_lua_tools(int argc, char **argv) {
    int nerr = arg_parse(argc, argv, (void**)&luat_args);
    if (nerr) { arg_print_errors(stderr, luat_args.end, argv[0]); return 1; }
    if (luat_args.state->count) {
        const char *s = luat_args.state->sval[0];
        tool_registry_set_lua_enabled(strcmp(s, "on") == 0 || strcmp(s, "1") == 0);
    }
    printf("lua_tools=%s\n", tool_registry_lua_enabled() ? "on" : "off");
    return 0;
}

/* --- chunked file writer: stage benchmark input files into SPIFFS --- */
/* wf_open <path>  -> truncate/open; wf_data <b64> -> append decoded bytes;
   wf_close -> flush+close. Keeps chunks under the linenoise line limit. */
static FILE *s_wf = NULL;
static int b64val(char c){
    if (c>='A'&&c<='Z') return c-'A';
    if (c>='a'&&c<='z') return c-'a'+26;
    if (c>='0'&&c<='9') return c-'0'+52;
    if (c=='+') return 62;
    if (c=='/') return 63;
    return -1;
}
static struct { struct arg_str *path; struct arg_end *end; } wfopen_args;
static int cmd_wf_open(int argc, char **argv){
    int nerr = arg_parse(argc, argv, (void**)&wfopen_args);
    if (nerr){ arg_print_errors(stderr, wfopen_args.end, argv[0]); return 1; }
    if (s_wf){ fclose(s_wf); s_wf=NULL; }
    s_wf = fopen(wfopen_args.path->sval[0], "w");
    printf(s_wf ? "WF_OK\n" : "WF_ERR open\n");
    return 0;
}
static struct { struct arg_str *b64; struct arg_end *end; } wfdata_args;
static int cmd_wf_data(int argc, char **argv){
    int nerr = arg_parse(argc, argv, (void**)&wfdata_args);
    if (nerr){ arg_print_errors(stderr, wfdata_args.end, argv[0]); return 1; }
    if (!s_wf){ printf("WF_ERR noopen\n"); return 0; }
    const char *s = wfdata_args.b64->sval[0];
    int acc=0, nb=0;
    for (const char *p=s; *p; ++p){
        if (*p=='='||*p==' '||*p=='\r'||*p=='\n') continue;
        int v=b64val(*p); if (v<0) continue;
        acc=(acc<<6)|v; nb+=6;
        if (nb>=8){ nb-=8; unsigned char byte=(acc>>nb)&0xFF; fputc(byte, s_wf); }
    }
    printf("WF_OK\n");
    return 0;
}
static int cmd_wf_close(int argc, char **argv){
    (void)argc;(void)argv;
    if (s_wf){ fclose(s_wf); s_wf=NULL; printf("WF_OK\n"); }
    else printf("WF_ERR noopen\n");
    return 0;
}

/* --- set_openai_url: configure OpenAI-compatible base URL (e.g. Gemini) --- */
static struct { struct arg_str *url; struct arg_end *end; } oaiurl_args;
static int cmd_set_openai_url(int argc, char **argv) {
    int nerr = arg_parse(argc, argv, (void**)&oaiurl_args);
    if (nerr) { arg_print_errors(stderr, oaiurl_args.end, argv[0]); return 1; }
    llm_set_openai_url(oaiurl_args.url->sval[0]);
    printf("OpenAI-compatible URL set. Restart to fully apply.\n");
    return 0;
}

static int cmd_memory_read(int argc, char **argv)
{
    char *buf = malloc(4096);
    if (!buf) {
        printf("Out of memory.\n");
        return 1;
    }
    if (memory_read_long_term(buf, 4096) == ESP_OK && buf[0]) {
        printf("=== MEMORY.md ===\n%s\n=================\n", buf);
    } else {
        printf("MEMORY.md is empty or not found.\n");
    }
    free(buf);
    return 0;
}

/* --- memory_write command --- */
static struct {
    struct arg_str *content;
    struct arg_end *end;
} memory_write_args;

static int cmd_memory_write(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&memory_write_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, memory_write_args.end, argv[0]);
        return 1;
    }
    memory_write_long_term(memory_write_args.content->sval[0]);
    printf("MEMORY.md updated.\n");
    return 0;
}

/* --- session_list command --- */
static int cmd_session_list(int argc, char **argv)
{
    printf("Sessions:\n");
    session_list();
    return 0;
}

/* --- session_clear command --- */
static struct {
    struct arg_str *chat_id;
    struct arg_end *end;
} session_clear_args;

static int cmd_session_clear(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&session_clear_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, session_clear_args.end, argv[0]);
        return 1;
    }
    if (session_clear(session_clear_args.chat_id->sval[0]) == ESP_OK) {
        printf("Session cleared.\n");
    } else {
        printf("Session not found.\n");
    }
    return 0;
}

/* --- heap_info command --- */
static int cmd_heap_info(int argc, char **argv)
{
    printf("Internal free: %d bytes\n",
           (int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    printf("PSRAM free:    %d bytes\n",
           (int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    printf("Total free:    %d bytes\n",
           (int)esp_get_free_heap_size());
    return 0;
}

/* --- set_proxy command --- */
static struct {
    struct arg_str *host;
    struct arg_int *port;
    struct arg_str *type;
    struct arg_end *end;
} proxy_args;

static int cmd_set_proxy(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&proxy_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, proxy_args.end, argv[0]);
        return 1;
    }
    const char *proxy_type = "http";
    if (proxy_args.type->count > 0 && proxy_args.type->sval[0] && proxy_args.type->sval[0][0]) {
        proxy_type = proxy_args.type->sval[0];
    }
    if (strcmp(proxy_type, "http") != 0 && strcmp(proxy_type, "socks5") != 0) {
        printf("Invalid proxy type: %s. Use http or socks5.\n", proxy_type);
        return 1;
    }

    http_proxy_set(proxy_args.host->sval[0], (uint16_t)proxy_args.port->ival[0], proxy_type);
    printf("Proxy set. Restart to apply.\n");
    return 0;
}

/* --- clear_proxy command --- */
static int cmd_clear_proxy(int argc, char **argv)
{
    http_proxy_clear();
    printf("Proxy cleared. Restart to apply.\n");
    return 0;
}

/* --- set_search_key command --- */
static struct {
    struct arg_str *key;
    struct arg_end *end;
} search_key_args;

static int cmd_set_search_key(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&search_key_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, search_key_args.end, argv[0]);
        return 1;
    }
    tool_web_search_set_key(search_key_args.key->sval[0]);
    printf("Search API key saved.\n");
    return 0;
}

static int cmd_set_context_key(int argc, char **argv)
{
    /* Read outside the REPL so the key never enters line editing or history. */
    (void)argv;
    if (argc != 1) {
        printf("Run set_context_key without arguments.\n");
        return 1;
    }
    printf("Context.dev key (hidden): ");
    fflush(stdout);
    char key[128];
    size_t len = 0;
    int ch;
    bool invalid = false;
    while ((ch = getchar()) != EOF && ch != '\n' && ch != '\r') {
        if (ch < 33 || ch > 126 || len == sizeof(key) - 1) invalid = true;
        else key[len++] = (char)ch;
    }
    printf("\n");
    key[len] = '\0';
    if (invalid || ch == EOF || tool_web_search_set_context_key(key) != ESP_OK) {
        printf("Failed to save Context.dev key.\n");
        return 1;
    }
    printf("Context.dev key saved.\n");
    return 0;
}

static int cmd_clear_context_key(int argc, char **argv)
{
    (void)argv;
    if (argc != 1 || tool_web_search_set_context_key(NULL) != ESP_OK) {
        printf("Failed to remove Context.dev key. Run clear_context_key without arguments.\n");
        return 1;
    }
    printf("Context.dev key removed.\n");
    return 0;
}

/* --- set_tavily_key command --- */
static struct {
    struct arg_str *key;
    struct arg_end *end;
} tavily_key_args;

static int cmd_set_tavily_key(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&tavily_key_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, tavily_key_args.end, argv[0]);
        return 1;
    }
    tool_web_search_set_tavily_key(tavily_key_args.key->sval[0]);
    printf("Tavily API key saved.\n");
    return 0;
}

/* --- wifi_scan command --- */
static int cmd_wifi_scan(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    wifi_manager_scan_and_print();
    return 0;
}

/* --- skill_list command --- */
static int cmd_skill_list(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    char *buf = malloc(4096);
    if (!buf) {
        printf("Out of memory.\n");
        return 1;
    }

    size_t n = skill_loader_build_summary(buf, 4096);
    if (n == 0) {
        printf("No skills found under " MIMI_SKILLS_PREFIX ".\n");
    } else {
        printf("=== Skills ===\n%s", buf);
    }
    free(buf);
    return 0;
}

/* --- skill_show command --- */
static struct {
    struct arg_str *name;
    struct arg_end *end;
} skill_show_args;

static bool has_md_suffix(const char *name)
{
    size_t len = strlen(name);
    return (len >= 3) && strcmp(name + len - 3, ".md") == 0;
}

static bool build_skill_path(const char *name, char *out, size_t out_size)
{
    if (!name || !name[0]) return false;
    if (strstr(name, "..") != NULL) return false;
    if (strchr(name, '/') != NULL || strchr(name, '\\') != NULL) return false;

    if (has_md_suffix(name)) {
        snprintf(out, out_size, MIMI_SKILLS_PREFIX "%s", name);
    } else {
        snprintf(out, out_size, MIMI_SKILLS_PREFIX "%s.md", name);
    }
    return true;
}

static int cmd_skill_show(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&skill_show_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, skill_show_args.end, argv[0]);
        return 1;
    }

    char path[128];
    if (!build_skill_path(skill_show_args.name->sval[0], path, sizeof(path))) {
        printf("Invalid skill name.\n");
        return 1;
    }

    FILE *f = fopen(path, "r");
    if (!f) {
        printf("Skill not found: %s\n", path);
        return 1;
    }

    printf("=== %s ===\n", path);
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        fputs(line, stdout);
    }
    fclose(f);
    printf("\n============\n");
    return 0;
}

/* --- skill_search command --- */
static struct {
    struct arg_str *keyword;
    struct arg_end *end;
} skill_search_args;

static bool contains_nocase(const char *text, const char *keyword)
{
    if (!text || !keyword || !keyword[0]) return false;

    size_t key_len = strlen(keyword);
    for (const char *p = text; *p; p++) {
        size_t i = 0;
        while (i < key_len && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)keyword[i])) {
            i++;
        }
        if (i == key_len) return true;
    }
    return false;
}

static int cmd_skill_search(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&skill_search_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, skill_search_args.end, argv[0]);
        return 1;
    }

    const char *keyword = skill_search_args.keyword->sval[0];
    DIR *dir = opendir(MIMI_SPIFFS_BASE);
    if (!dir) {
        printf("Cannot open " MIMI_SPIFFS_BASE ".\n");
        return 1;
    }

    const char *prefix = "skills/";
    const size_t prefix_len = strlen(prefix);
    int matches = 0;

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        const char *name = ent->d_name;
        size_t name_len = strlen(name);

        if (strncmp(name, prefix, prefix_len) != 0) continue;
        if (name_len < prefix_len + 4) continue;
        if (strcmp(name + name_len - 3, ".md") != 0) continue;

        char full_path[296];
        snprintf(full_path, sizeof(full_path), MIMI_SPIFFS_BASE "/%s", name);

        bool file_matched = contains_nocase(name, keyword);
        int matched_line = 0;

        FILE *f = fopen(full_path, "r");
        if (!f) continue;

        char line[256];
        int line_no = 0;
        while (!file_matched && fgets(line, sizeof(line), f)) {
            line_no++;
            if (contains_nocase(line, keyword)) {
                file_matched = true;
                matched_line = line_no;
            }
        }
        fclose(f);

        if (file_matched) {
            matches++;
            if (matched_line > 0) {
                printf("- %s (matched at line %d)\n", full_path, matched_line);
            } else {
                printf("- %s (matched in filename)\n", full_path);
            }
        }
    }

    closedir(dir);
    if (matches == 0) {
        printf("No skills matched keyword: %s\n", keyword);
    } else {
        printf("Total matches: %d\n", matches);
    }
    return 0;
}

/* --- config_show command --- */
static void print_config(const char *label, const char *ns, const char *key,
                         const char *build_val, bool mask)
{
    char nvs_val[128] = {0};
    const char *source = "not set";
    const char *display = "(empty)";

    /* NVS takes highest priority */
    nvs_handle_t nvs;
    if (nvs_open(ns, NVS_READONLY, &nvs) == ESP_OK) {
        size_t len = sizeof(nvs_val);
        if (nvs_get_str(nvs, key, nvs_val, &len) == ESP_OK && nvs_val[0]) {
            source = "NVS";
            display = nvs_val;
        }
        nvs_close(nvs);
    }

    /* Fall back to build-time value */
    if (strcmp(source, "not set") == 0 && build_val[0] != '\0') {
        source = "build";
        display = build_val;
    }

    if (mask && strlen(display) > 6 && strcmp(display, "(empty)") != 0) {
        printf("  %-14s: %.4s****  [%s]\n", label, display, source);
    } else {
        printf("  %-14s: %s  [%s]\n", label, display, source);
    }
}

static void print_config_u16(const char *label, const char *ns, const char *key,
                             const char *build_val)
{
    char nvs_val[16] = {0};
    const char *source = "not set";
    const char *display = "(empty)";

    nvs_handle_t nvs;
    if (nvs_open(ns, NVS_READONLY, &nvs) == ESP_OK) {
        uint16_t value = 0;
        if (nvs_get_u16(nvs, key, &value) == ESP_OK && value > 0) {
            snprintf(nvs_val, sizeof(nvs_val), "%u", (unsigned)value);
            source = "NVS";
            display = nvs_val;
        }
        nvs_close(nvs);
    }

    if (strcmp(source, "not set") == 0 && build_val[0] != '\0') {
        source = "build";
        display = build_val;
    }

    printf("  %-14s: %s  [%s]\n", label, display, source);
}

static int cmd_config_show(int argc, char **argv)
{
    printf("=== Current Configuration ===\n");
    print_config("WiFi SSID",  MIMI_NVS_WIFI,   MIMI_NVS_KEY_SSID,     MIMI_SECRET_WIFI_SSID,  false);
    print_config("WiFi Pass",  MIMI_NVS_WIFI,   MIMI_NVS_KEY_PASS,     MIMI_SECRET_WIFI_PASS,  true);
    print_config("TG Token",   MIMI_NVS_TG,     MIMI_NVS_KEY_TG_TOKEN, MIMI_SECRET_TG_TOKEN,   true);
    print_config("API Key",    MIMI_NVS_LLM,    MIMI_NVS_KEY_API_KEY,  MIMI_SECRET_API_KEY,    true);
    print_config("Model",      MIMI_NVS_LLM,    MIMI_NVS_KEY_MODEL,    MIMI_SECRET_MODEL,      false);
    print_config("Provider",   MIMI_NVS_LLM,    MIMI_NVS_KEY_PROVIDER, MIMI_SECRET_MODEL_PROVIDER, false);
    print_config("Proxy Host", MIMI_NVS_PROXY,  MIMI_NVS_KEY_PROXY_HOST, MIMI_SECRET_PROXY_HOST, false);
    print_config_u16("Proxy Port", MIMI_NVS_PROXY, MIMI_NVS_KEY_PROXY_PORT, MIMI_SECRET_PROXY_PORT);
    print_config("Search Key", MIMI_NVS_SEARCH, MIMI_NVS_KEY_API_KEY,  MIMI_SECRET_SEARCH_KEY, true);
    print_config("Tavily Key", MIMI_NVS_SEARCH, MIMI_NVS_KEY_TAVILY_KEY, MIMI_SECRET_TAVILY_KEY, true);
    printf("=============================\n");
    return 0;
}

/* --- config_reset command --- */
static int cmd_config_reset(int argc, char **argv)
{
    const char *namespaces[] = {
        MIMI_NVS_WIFI, MIMI_NVS_TG, MIMI_NVS_LLM, MIMI_NVS_PROXY, MIMI_NVS_SEARCH
    };
    for (int i = 0; i < 5; i++) {
        nvs_handle_t nvs;
        if (nvs_open(namespaces[i], NVS_READWRITE, &nvs) == ESP_OK) {
            nvs_erase_all(nvs);
            nvs_commit(nvs);
            nvs_close(nvs);
        }
    }
    printf("Connection reset requested. Telegram owner and saved offline job unchanged.\n");
    return 0;
}

/* --- heartbeat_trigger command --- */
static int cmd_heartbeat_trigger(int argc, char **argv)
{
    printf("Checking HEARTBEAT.md...\n");
    if (heartbeat_trigger()) {
        printf("Heartbeat: agent prompted with pending tasks.\n");
    } else {
        printf("Heartbeat: no actionable tasks found.\n");
    }
    return 0;
}

/* --- cron_start command --- */
static int cmd_cron_start(int argc, char **argv)
{
    esp_err_t err = cron_service_start();
    if (err == ESP_OK) {
        printf("Cron service started.\n");
        return 0;
    }

    printf("Failed to start cron service: %s\n", esp_err_to_name(err));
    return 1;
}

static int cmd_tool_exec(int argc, char **argv)
{
    if (argc < 2) {
        printf("Usage: tool_exec <name> [json]\n");
        return 1;
    }

    const char *tool_name = argv[1];
    const char *input_json = (argc >= 3) ? argv[2] : "{}";

    char *output = calloc(1, 4096);
    if (!output) {
        printf("Out of memory.\n");
        return 1;
    }

    esp_err_t err = tool_registry_execute(tool_name, input_json, output, 4096);
    printf("tool_exec status: %s\n", esp_err_to_name(err));
    printf("%s\n", output[0] ? output : "(empty)");
    free(output);
    return (err == ESP_OK) ? 0 : 1;
}

/* --- web_search command --- */
static struct {
    struct arg_lit *context;
    struct arg_str *query;
    struct arg_end *end;
} web_search_args;

typedef struct {
    const char *input_json;
    char *output;
    size_t output_size;
    esp_err_t err;
    SemaphoreHandle_t done;
} web_search_task_ctx_t;

static void web_search_task(void *arg)
{
    web_search_task_ctx_t *task_ctx = (web_search_task_ctx_t *)arg;
    task_ctx->err = tool_web_search_execute(task_ctx->input_json, task_ctx->output, task_ctx->output_size);
    xSemaphoreGive(task_ctx->done);
    vTaskDelete(NULL);
}

static bool json_escape_string(const char *in, char *out, size_t out_size)
{
    if (!in || !out || out_size == 0) return false;
    size_t o = 0;
    for (size_t i = 0; in[i] != '\0'; ++i) {
        const char c = in[i];
        const char *esc = NULL;
        switch (c) {
            case '\\': esc = "\\\\"; break;
            case '\"': esc = "\\\""; break;
            case '\n': esc = "\\n"; break;
            case '\r': esc = "\\r"; break;
            case '\t': esc = "\\t"; break;
            default: break;
        }
        if (esc) {
            size_t n = strlen(esc);
            if (o + n >= out_size) return false;
            memcpy(&out[o], esc, n);
            o += n;
            continue;
        }
        if ((unsigned char)c < 0x20) {
            continue;
        }
        if (o + 1 >= out_size) return false;
        out[o++] = c;
    }
    out[o] = '\0';
    return true;
}

static int cmd_web_search(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&web_search_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, web_search_args.end, argv[0]);
        return 1;
    }

    char escaped_query[512];
    if (!json_escape_string(web_search_args.query->sval[0], escaped_query, sizeof(escaped_query))) {
        printf("Query too long.\n");
        return 1;
    }

    char input_json[640];
    int n = snprintf(input_json, sizeof(input_json), "{\"query\":\"%s\"%s}", escaped_query,
                     web_search_args.context->count ? ",\"provider\":\"context\"" : "");
    if (n <= 0 || n >= (int)sizeof(input_json)) {
        printf("Query too long.\n");
        return 1;
    }

    char *output = calloc(1, 4096);
    if (!output) {
        printf("Out of memory.\n");
        return 1;
    }

    web_search_task_ctx_t *ctx = calloc(1, sizeof(*ctx));
    char *input_copy = strdup(input_json);
    if (!ctx || !input_copy) {
        free(input_copy);
        free(ctx);
        free(output);
        printf("Out of memory.\n");
        return 1;
    }

    ctx->input_json = input_copy;
    ctx->output = output;
    ctx->output_size = 4096;
    ctx->done = xSemaphoreCreateBinary();
    if (!ctx->done) {
        free(input_copy);
        free(ctx);
        free(output);
        printf("Out of memory.\n");
        return 1;
    }

    if (xTaskCreate(web_search_task, "cli_web_search", 20 * 1024, ctx, 5, NULL) != pdPASS) {
        vSemaphoreDelete(ctx->done);
        free(input_copy);
        free(ctx);
        free(output);
        printf("Failed to start web_search task.\n");
        return 1;
    }

    if (xSemaphoreTake(ctx->done, pdMS_TO_TICKS(45000)) != pdTRUE) {
        printf("web_search status: timeout\n");
        vSemaphoreDelete(ctx->done);
        free(input_copy);
        free(ctx);
        free(output);
        return 1;
    }
    esp_err_t err = ctx->err;
    vSemaphoreDelete(ctx->done);
    free(input_copy);
    free(ctx);

    printf("web_search status: %s\n", esp_err_to_name(err));
    printf("%s\n", output[0] ? output : "(empty)");
    free(output);
    return (err == ESP_OK) ? 0 : 1;
}

/* --- restart command --- */
static int cmd_restart(int argc, char **argv)
{
    printf("Restarting...\n");
    esp_restart();
    return 0;  /* unreachable */
}

/* ── Memory ladder (RQ2a ablation) ─────────────────────────────
   Levels are runtime-switchable so one board sweeps the ladder instead of
   being reflashed per level. `mem_stat` prints the line that goes into the
   run record, so every measurement can be attributed to a configuration. */

static int cmd_mem_level(int argc, char **argv)
{
    if (argc < 2) {
        char desc[128];
        mem_level_describe(desc, sizeof(desc));
        printf("memory level: %s\n", desc);
        printf("usage: mem_level <0..5>\n");
        printf("  0  MEMORY.md window only (baseline)\n");
        printf("  1  + slot store, recency/class order\n");
        printf("  2  + decaying event log\n");
        printf("  3  + query-ranked budget rendering (default)\n");
        printf("  4  + buffered batched extraction\n");
        printf("  5  + keyless fact insertion\n");
        return 0;
    }

    int level = atoi(argv[1]);
    if (mem_level_set(level) != ESP_OK) {
        printf("error: level must be 0..5\n");
        return 1;
    }

    char desc[128];
    mem_level_describe(desc, sizeof(desc));
    printf("memory level set: %s\n", desc);
    return 0;
}

/* Extraction is a sampled generation, so the same conversation stored a third
   more facts on one run than another. A benchmark that cannot repeat its own
   ingestion cannot attribute a change to anything. */
static int cmd_llm_info(int argc, char **argv)
{
    (void)argc; (void)argv;
    float t = llm_proxy_temperature();
    printf("provider=%s model=%s temperature=", llm_provider_name(),
           llm_model_name());
    if (t < 0) printf("default\n"); else printf("%.2f\n", t);
    return 0;
}

static int cmd_llm_temp(int argc, char **argv)
{
    if (argc < 2) {
        float t = llm_proxy_temperature();
        if (t < 0) printf("temperature: provider default\n");
        else       printf("temperature: %.2f\n", t);
        printf("usage: llm_temp <value|default>\n");
        return 0;
    }
    float t = (strcmp(argv[1], "default") == 0) ? -1.0f : (float)atof(argv[1]);
    llm_proxy_set_temperature(t);
    if (t < 0) printf("temperature: provider default\n");
    else       printf("temperature: %.2f\n", t);
    return 0;
}

/* Extraction and recall want opposite prompts, and the ladder cannot express
   that because it is one setting for the whole run. */
/* The prompt's tool list is written by hand and the array sent to the model is
   built from the registry; they have already disagreed once, and nothing could
   show the difference. This prints what the model is actually offered. */
static int cmd_tools_dump(int argc, char **argv)
{
    (void)argc; (void)argv;
    const char *json = tool_registry_get_tools_json();
    if (!json) { printf("(no tools)\n"); return 0; }
    const char *p = json;
    int n = 0;
    while ((p = strstr(p, "\"name\"")) != NULL) {
        p = strchr(p + 6, '"');
        if (!p) break;
        const char *e = strchr(++p, '"');
        if (!e) break;
        printf("%.*s ", (int)(e - p), p);
        n++;
        p = e;
    }
    printf("\n(%d tools, %d bytes)\n", n, (int)strlen(json));
    return 0;
}

/* Vectors come from a model the device cannot run. Until it calls one itself,
   the harness computes them and pushes them here, which is enough to measure
   whether the ranking is worth the call: base64 of PROFILE_EMBED_DIM signed
   bytes, the same quantisation on both sides so magnitudes cancel. */
static int b64_to_bytes(const char *in, int8_t *out, size_t max)
{
    static const signed char T[256] = {
        ['A']=0,['B']=1,['C']=2,['D']=3,['E']=4,['F']=5,['G']=6,['H']=7,
        ['I']=8,['J']=9,['K']=10,['L']=11,['M']=12,['N']=13,['O']=14,['P']=15,
        ['Q']=16,['R']=17,['S']=18,['T']=19,['U']=20,['V']=21,['W']=22,['X']=23,
        ['Y']=24,['Z']=25,['a']=26,['b']=27,['c']=28,['d']=29,['e']=30,['f']=31,
        ['g']=32,['h']=33,['i']=34,['j']=35,['k']=36,['l']=37,['m']=38,['n']=39,
        ['o']=40,['p']=41,['q']=42,['r']=43,['s']=44,['t']=45,['u']=46,['v']=47,
        ['w']=48,['x']=49,['y']=50,['z']=51,['0']=52,['1']=53,['2']=54,['3']=55,
        ['4']=56,['5']=57,['6']=58,['7']=59,['8']=60,['9']=61,['+']=62,['/']=63,
    };
    uint32_t acc = 0; int bits = 0; size_t n = 0;
    for (const char *q = in; *q && *q != '='; q++) {
        unsigned char c = (unsigned char)*q;
        if (c != 'A' && T[c] == 0) continue;
        acc = (acc << 6) | (uint32_t)T[c];
        bits += 6;
        if (bits >= 8 && n < max) {
            bits -= 8;
            out[n++] = (int8_t)((acc >> bits) & 0xFF);
        }
    }
    return (int)n;
}

/* The device embedding its own store, rather than being handed vectors. One
   call a fact, which is where the cost belongs: memory is read far more often
   than it is written, and a question then costs no radio at all. */
static int cmd_mem_embed(int argc, char **argv)
{
    (void)argc; (void)argv;
    /* 24 KB of internal RAM held for the whole run left too little for the TLS
       handshake this command then performs, and the symptom was the radio
       dropping rather than an allocation failure. PSRAM, and freed before the
       calls begin would be better still; holding it is acceptable because the
       text is what is being embedded. */
    char *buf = heap_caps_malloc(24 * 1024, MALLOC_CAP_SPIRAM);
    if (!buf) { printf("cannot allocate\n"); return 1; }
    size_t n = profile_each(buf, 24 * 1024);
    if (!n) { printf("nothing stored\n"); free(buf); return 0; }

    static int8_t vec[PROFILE_EMBED_DIM];
    int done = 0, failed = 0;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = '\0';
        esp_err_t e = llm_embed(tab + 1, vec, PROFILE_EMBED_DIM);
        if (e == ESP_OK && profile_set_vector(line, vec,
                                              PROFILE_EMBED_DIM) == ESP_OK) {
            done++;
        } else {
            failed++;
        }
        if ((done + failed) % 10 == 0) {
            printf("  %d embedded, %d failed\n", done, failed);
        }
    }
    printf("embedded %d of %d slots, %d failed\n", done,
           (int)profile_count(), failed);
    free(buf);
    return 0;
}

static int cmd_mem_keys(int argc, char **argv)
{
    (void)argc; (void)argv;
    char *buf = heap_caps_malloc(24 * 1024, MALLOC_CAP_SPIRAM);
    if (!buf) { printf("cannot allocate\n"); return 1; }
    size_t n = profile_each(buf, 24 * 1024);
    printf("=== %d slots ===\n%s=== END ===\n", (int)profile_count(),
           n ? buf : "");
    free(buf);
    return 0;
}

static int cmd_mem_vec(int argc, char **argv)
{
    if (argc < 3) {
        printf("usage: mem_vec <key|?query> <base64 of %d int8>\n",
               PROFILE_EMBED_DIM);
        printf("vectors: %d of %d slots\n", (int)profile_vector_count(),
               (int)profile_count());
        return 0;
    }
    static int8_t vec[PROFILE_EMBED_DIM];
    int n = b64_to_bytes(argv[2], vec, sizeof(vec));
    if (n != PROFILE_EMBED_DIM) {
        printf("error: decoded %d bytes, need %d\n", n, PROFILE_EMBED_DIM);
        return 1;
    }
    if (argv[1][0] == '?') {          /* a query: rank and print, store nothing */
        static char buf[MIMI_PROFILE_RENDER_BUDGET + 1];
        size_t r = profile_render_by_vector(buf, sizeof(buf),
                                            MIMI_PROFILE_RENDER_BUDGET,
                                            vec, PROFILE_EMBED_DIM);
        printf("--- %d bytes ranked by vector ---\n%s=== END ===\n",
               (int)r, r ? buf : "");
        return 0;
    }
    esp_err_t e = profile_set_vector(argv[1], vec, PROFILE_EMBED_DIM);
    printf("%s (%d of %d slots have vectors)\n",
           e == ESP_OK ? "ok" : "no such key", (int)profile_vector_count(),
           (int)profile_count());
    return e == ESP_OK ? 0 : 1;
}

static int cmd_mem_recall(int argc, char **argv)
{
    if (argc > 1) {
        context_set_recall_enabled(strcmp(argv[1], "off") != 0);
    }
    printf("recall in prompt: %s\n", context_recall_enabled() ? "on" : "off");
    return 0;
}

static int cmd_mem_stat(int argc, char **argv)
{
    (void)argc; (void)argv;
    char desc[128];
    mem_level_describe(desc, sizeof(desc));
    /* A silent reboot resets the counters and reloads the store from flash,
       which reads as a run that wrote far less than its slot count. Uptime
       shorter than the run says that is what happened. */
    printf("level=%d config=%s slots=%d/%d dirty=%u flash_writes=%u "
           "sets=%u overwrites=%u events=%u uptime=%llus\n",
           mem_level_get(), desc, (int)profile_count(), PROFILE_MAX_SLOTS,
           (unsigned)profile_dirty_count(), (unsigned)profile_store_flush_count(),
           (unsigned)profile_store_set_count(),
           (unsigned)profile_store_overwrite_count(),
           (unsigned)event_count(),
           (unsigned long long)(esp_timer_get_time() / 1000000));
    return 0;
}

static void print_decision(const char *leader, int score, int matches,
                           size_t members, size_t required, size_t left, void *ctx)
{
    (void)ctx;
    printf("%-4s score=%d matches=%d slots=%zu need=%zu left=%zu lead=%s\n",
           required <= left ? "KEEP" : "SKIP", score, matches, members, required, left, leader);
}

static int cmd_mem_explain(int argc, char **argv)
{
    long budget = MIMI_PROFILE_RENDER_BUDGET;
    char *end = NULL;
    if (argc == 3) budget = strtol(argv[2], &end, 10);
    if (argc > 3 || (end && *end) || budget <= 0 || budget > MIMI_PROFILE_RENDER_BUDGET) {
        printf("Usage: mem_explain [\"query\"] [bytes from 1 to %d]\n", MIMI_PROFILE_RENDER_BUDGET);
        return 1;
    }
    char *buf = heap_caps_malloc(budget + 1, MALLOC_CAP_SPIRAM);
    if (!buf) { puts("Out of memory."); return 1; }
    printf("Profile preview L%d, query ranking %s, budget %ld bytes\n",
           mem_level_get(), profile_store_query_ranking() ? "on" : "off", budget);
    if (!mem_level_slots_enabled() || !context_recall_enabled())
        puts("Profile recall is disabled. This preview is hypothetical.");
    size_t shown, total;
    esp_err_t err = profile_preview(buf, budget + 1, budget, argc > 1 ? argv[1] : NULL,
                                    &shown, &total, print_decision, NULL);
    if (err == ESP_OK) {
        printf("Selected %zu/%zu slots, %zu/%ld bytes\n%s", shown, total, strlen(buf), budget, buf);
    } else {
        printf("Cannot preview profile: %s\n", esp_err_to_name(err));
    }
    free(buf);
    return err == ESP_OK ? 0 : 1;
}

static int cmd_mem_dump(int argc, char **argv)
{
    /* Renders through the ordinary budget path, so what is printed is exactly
       what a turn would put in the prompt. An optional query shows how the
       ranking responds to a message. */
    const char *query = (argc > 1) ? argv[1] : NULL;
    static char buf[MIMI_PROFILE_RENDER_BUDGET + MIMI_EVENTS_RENDER_BUDGET + 2];
    size_t n = profile_render(buf, sizeof(buf), MIMI_PROFILE_RENDER_BUDGET, query);
    /* A turn carries the event log as well as the slots, each under its own
       budget. Printing the slots alone showed a prompt the device never
       builds, and understated it by everything episodic. */
    size_t m = 0;
    if (event_count()) {
        m = event_render(buf + n, sizeof(buf) - n, MIMI_EVENTS_RENDER_BUDGET);
    }
    printf("--- %d bytes rendered%s%s ---\n", (int)(n + m),
           query ? " for query: " : "", query ? query : "");
    printf("%s", (n + m) ? buf : "(empty)\n");
    return 0;
}

/* mem_dump renders under the prompt budget, so it cannot show a store larger
   than that. A diagnostic that needs to know whether a fact was ever written
   has to see all of it. */
static int cmd_mem_dump_all(int argc, char **argv)
{
    (void)argc; (void)argv;
    static char buf[16 * 1024];
    size_t n = profile_render(buf, sizeof(buf), sizeof(buf) - 1, NULL);
    printf("=== ALL %d slots, %d bytes ===\n%s", (int)profile_count(),
           (int)n, n ? buf : "");
    /* The slot store holds what is true of someone; the event log holds what
       happened to them. Rendering only the slots hid every episodic fact the
       model wrote, which is most of what a conversation benchmark asks about. */
    if (event_count()) {
        size_t m = event_render(buf, sizeof(buf), sizeof(buf) - 1);
        printf("--- %d events ---\n%s", (int)event_count(), m ? buf : "");
    }
    printf("=== END ===\n");
    return 0;
}

/* The system prompt is never logged, so there is no way to confirm from the
   outside what the model was actually told. This prints it. */
static int cmd_prompt_dump(int argc, char **argv)
{
    const char *q = (argc > 1) ? argv[1] : NULL;
    char *buf = heap_caps_calloc(1, MIMI_CONTEXT_BUF_SIZE, MALLOC_CAP_SPIRAM);
    if (!buf) { printf("error: out of memory\n"); return 1; }
    context_build_system_prompt_for(buf, MIMI_CONTEXT_BUF_SIZE, q);
    printf("=== PROMPT %d bytes ===\n%s\n=== END PROMPT ===\n",
           (int)strlen(buf), buf);
    free(buf);
    return 0;
}

static int cmd_mem_flush(int argc, char **argv)
{
    (void)argc; (void)argv;
    esp_err_t err = profile_flush();
    printf("flush: %s (flash writes since boot: %u)\n",
           err == ESP_OK ? "ok" : "failed",
           (unsigned)profile_store_flush_count());
    return err == ESP_OK ? 0 : 1;
}

static int cmd_mem_clear(int argc, char **argv)
{
    (void)argc; (void)argv;
    esp_err_t err = profile_clear();
    /* Clearing only the slots left the event log standing, so a case began
       with the previous case's events and could answer from them. */
    esp_err_t eerr = event_clear();
    profile_store_reset_stats();
    printf("memory cleared: %s (%d slots, %d events)\n",
           (err == ESP_OK && eerr == ESP_OK) ? "ok" : "failed",
           (int)profile_count(), (int)event_count());
    return (err == ESP_OK && eerr == ESP_OK) ? 0 : 1;
}

static int cmd_mem_reset_stats(int argc, char **argv)
{
    (void)argc; (void)argv;
    profile_store_reset_stats();
    printf("counters reset; slot table left intact\n");
    return 0;
}

/* Drive one agent turn from the console.

   The WebSocket gateway is the usual benchmark attachment point, but it needs
   the host to reach the device over the LAN. The console works whenever the
   board is plugged in, so memory experiments can run even when inbound network
   access does not. The reply is printed by the outbound dispatcher between
   <<<REPLY markers. */
static struct {
    struct arg_str *text;
    struct arg_str *chat_id;   /* optional; separate sessions for experiments */
    struct arg_end *end;
} chat_args;

static int cmd_chat(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&chat_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, chat_args.end, argv[0]);
        return 1;
    }

    const char *text = chat_args.text->sval[0];
    if (!text || !*text) {
        printf("usage: chat \"your message\"\n");
        return 1;
    }

    /* A conversation id can be given so an experiment can plant facts in one
       session and probe from another, which is the only way to be sure an
       answer came from memory and not from the session window. */
    const char *chat_id = "console";
    if (chat_args.chat_id->count > 0 && chat_args.chat_id->sval[0][0]) {
        chat_id = chat_args.chat_id->sval[0];
    }

    mimi_msg_t msg = {0};
    strncpy(msg.channel, MIMI_CHAN_CLI, sizeof(msg.channel) - 1);
    strncpy(msg.chat_id, chat_id, sizeof(msg.chat_id) - 1);
    msg.content = strdup(text);
    if (!msg.content) {
        printf("error: out of memory\n");
        return 1;
    }

    if (message_bus_push_inbound(&msg) != ESP_OK) {
        free(msg.content);          /* a failed push leaves ownership with us */
        printf("error: inbound queue full\n");
        return 1;
    }

    printf("queued; reply will print between <<<REPLY markers\n");
    return 0;
}

/* Chunked message input.

   The console line limit makes a long message impossible to send in one
   command, and large lines are unreliable on this link even when the limit is
   raised, so a message is accumulated from small chunks and then sent as one
   agent turn. This is what lets a benchmark feed the device a whole
   conversation session. */
/* A LoCoMo session is 3 to 6 KB and fitted; a LongMemEval one runs to 21 KB and
   37 of 38 did not, so every ingest failed its checksum and the run measured
   what survives a failed transfer. The buffer is in PSRAM, where 64 KB is
   nothing, and the checksum is what turned a silent bad run into a visible
   one. */
#define CHAT_BUF_MAX (64 * 1024)

static char  *s_chat_buf;
static size_t s_chat_len;

static struct {
    struct arg_str *text;
    struct arg_end *end;
} chat_buf_args;

static struct {
    struct arg_str *chat_id;
    struct arg_end *end;
} chat_send_args;

static int cmd_chat_buf(int argc, char **argv)
{
    if (arg_parse(argc, argv, (void **)&chat_buf_args) != 0) {
        arg_print_errors(stderr, chat_buf_args.end, argv[0]);
        return 1;
    }
    if (!s_chat_buf) {
        s_chat_buf = heap_caps_calloc(1, CHAT_BUF_MAX, MALLOC_CAP_SPIRAM);
        if (!s_chat_buf) {
            printf("error: cannot allocate message buffer\n");
            return 1;
        }
        s_chat_len = 0;
    }

    /* The console tokenizer consumes backslash escapes before this sees them,
       so a newline sent as \n arrived as nothing at all: one byte lost per
       line, on top of the raw newlines that ended the command outright. Rather
       than match the tokenizer's rules, the harness sends base64 and this
       decodes it, which no console quirk can reach. Text without the prefix is
       still taken literally, so the command stays usable by hand. */
    static char decoded[CHAT_BUF_MAX];
    const char *raw = chat_buf_args.text->sval[0];
    if (!raw) raw = "";
    size_t n = 0;
    const char *t;
    if (!strncmp(raw, "b64:", 4)) {
        static const signed char T[256] = {
            ['A']=0,['B']=1,['C']=2,['D']=3,['E']=4,['F']=5,['G']=6,['H']=7,
            ['I']=8,['J']=9,['K']=10,['L']=11,['M']=12,['N']=13,['O']=14,
            ['P']=15,['Q']=16,['R']=17,['S']=18,['T']=19,['U']=20,['V']=21,
            ['W']=22,['X']=23,['Y']=24,['Z']=25,['a']=26,['b']=27,['c']=28,
            ['d']=29,['e']=30,['f']=31,['g']=32,['h']=33,['i']=34,['j']=35,
            ['k']=36,['l']=37,['m']=38,['n']=39,['o']=40,['p']=41,['q']=42,
            ['r']=43,['s']=44,['t']=45,['u']=46,['v']=47,['w']=48,['x']=49,
            ['y']=50,['z']=51,['0']=52,['1']=53,['2']=54,['3']=55,['4']=56,
            ['5']=57,['6']=58,['7']=59,['8']=60,['9']=61,['+']=62,['/']=63,
        };
        uint32_t acc = 0;
        int bits = 0;
        for (const char *p = raw + 4; *p && *p != '='; p++) {
            unsigned char c = (unsigned char)*p;
            if (c != 'A' && T[c] == 0) continue;          /* skip padding, junk */
            acc = (acc << 6) | (uint32_t)T[c];
            bits += 6;
            if (bits >= 8 && n + 1 < sizeof(decoded)) {
                bits -= 8;
                decoded[n++] = (char)((acc >> bits) & 0xFF);
            }
        }
        decoded[n] = '\0';
        t = decoded;
    } else {
        t = raw;
        n = strlen(t);
    }
    if (s_chat_len + n + 1 >= CHAT_BUF_MAX) {
        printf("error: message buffer full (%u bytes)\n", (unsigned)s_chat_len);
        return 1;
    }
    memcpy(s_chat_buf + s_chat_len, t, n);
    s_chat_len += n;
    s_chat_buf[s_chat_len] = '\0';
    /* The sender cannot otherwise tell what arrived. It could not before: a
       3140-byte conversation reached the model as 1426 bytes for as long as
       newlines went unescaped, and every device measurement was taken from a
       fraction of its input. The checksum makes that provable in one line. */
    uint32_t sum = 2166136261u;
    for (size_t i = 0; i < s_chat_len; i++) {
        sum = (sum ^ (unsigned char)s_chat_buf[i]) * 16777619u;
    }
    printf("buffered %u fnv %08x\n", (unsigned)s_chat_len, (unsigned)sum);
    return 0;
}

static int cmd_chat_send(int argc, char **argv)
{
    if (arg_parse(argc, argv, (void **)&chat_send_args) != 0) {
        arg_print_errors(stderr, chat_send_args.end, argv[0]);
        return 1;
    }
    if (!s_chat_buf || s_chat_len == 0) {
        printf("error: nothing buffered\n");
        return 1;
    }

    const char *chat_id = "console";
    if (chat_send_args.chat_id->count > 0 && chat_send_args.chat_id->sval[0][0]) {
        chat_id = chat_send_args.chat_id->sval[0];
    }

    mimi_msg_t msg = {0};
    strncpy(msg.channel, MIMI_CHAN_CLI, sizeof(msg.channel) - 1);
    strncpy(msg.chat_id, chat_id, sizeof(msg.chat_id) - 1);
    msg.content = strdup(s_chat_buf);
    s_chat_len = 0;
    s_chat_buf[0] = '\0';

    if (!msg.content) {
        printf("error: out of memory\n");
        return 1;
    }
    if (message_bus_push_inbound(&msg) != ESP_OK) {
        free(msg.content);
        printf("error: inbound queue full\n");
        return 1;
    }
    printf("queued; reply will print between <<<REPLY markers\n");
    return 0;
}

static int cmd_chat_reset(int argc, char **argv)
{
    (void)argc; (void)argv;
    s_chat_len = 0;
    if (s_chat_buf) s_chat_buf[0] = '\0';
    printf("message buffer cleared\n");
    return 0;
}

esp_err_t serial_cli_init(void)
{
    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_config.prompt = "mimi> ";
    repl_config.max_cmdline_length = 4096;  /* wf_data and chat_buf chunks */
    /* A command that calls the network needs room for a TLS handshake, and the
       default console task has nowhere near it: mem_embed took the link down
       every time and returned in ten seconds with nothing, which is what a
       stack overflow in this task looks like from outside. The same fault
       silenced prompt_dump earlier in this work. */
    repl_config.task_stack_size = 24 * 1024;

#if CONFIG_ESP_CONSOLE_UART_DEFAULT || CONFIG_ESP_CONSOLE_UART_CUSTOM
    esp_console_dev_uart_config_t hw_config = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_uart(&hw_config, &repl_config, &repl));
#elif CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    esp_console_dev_usb_serial_jtag_config_t hw_config =
        ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_usb_serial_jtag(&hw_config, &repl_config, &repl));
#elif CONFIG_ESP_CONSOLE_USB_CDC
    esp_console_dev_usb_cdc_config_t hw_config = ESP_CONSOLE_DEV_CDC_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_usb_cdc(&hw_config, &repl_config, &repl));
#else
    ESP_LOGE(TAG, "No supported console backend is enabled");
    return ESP_ERR_NOT_SUPPORTED;
#endif

    /* Register commands */
    esp_console_register_help_command();

    /* set_wifi */
    wifi_set_args.ssid = arg_str1(NULL, NULL, "<ssid>", "WiFi SSID");
    wifi_set_args.password = arg_str1(NULL, NULL, "<password>", "WiFi password");
    wifi_set_args.end = arg_end(2);
    esp_console_cmd_t wifi_set_cmd = {
        .command = "set_wifi",
        .help = "Set WiFi SSID and password (e.g. set_wifi MySSID MyPass)",
        .func = &cmd_wifi_set,
        .argtable = &wifi_set_args,
    };
    esp_console_cmd_register(&wifi_set_cmd);

    chat_args.text    = arg_str1(NULL, NULL, "<message>", "Message to send to the agent");
    chat_args.chat_id = arg_str0(NULL, NULL, "[chat_id]", "Conversation id (default: console)");
    chat_args.end     = arg_end(2);
    esp_console_cmd_t chat_cmd = {
        .command = "chat",
        .help = "Drive one agent turn from the console (reply prints between <<<REPLY markers)",
        .func = &cmd_chat,
        .argtable = &chat_args,
    };
    esp_console_cmd_register(&chat_cmd);

    chat_buf_args.text = arg_str1(NULL, NULL, "<chunk>", "Append a chunk to the pending message");
    chat_buf_args.end  = arg_end(2);
    esp_console_cmd_t chat_buf_cmd = {
        .command = "chat_buf",
        .help = "Append a chunk to the pending message (for messages too long for one line)",
        .func = &cmd_chat_buf,
        .argtable = &chat_buf_args,
    };
    esp_console_cmd_register(&chat_buf_cmd);

    chat_send_args.chat_id = arg_str0(NULL, NULL, "[chat_id]", "Conversation id (default: console)");
    chat_send_args.end     = arg_end(2);
    esp_console_cmd_t chat_send_cmd = {
        .command = "chat_send",
        .help = "Send the buffered message as one agent turn",
        .func = &cmd_chat_send,
        .argtable = &chat_send_args,
    };
    esp_console_cmd_register(&chat_send_cmd);

    esp_console_cmd_t chat_reset_cmd = {
        .command = "chat_reset",
        .help = "Discard the pending buffered message",
        .func = &cmd_chat_reset,
    };
    esp_console_cmd_register(&chat_reset_cmd);

    /* Memory ladder */
#ifdef MIMI_MEMORY_EXPERIMENTS
    esp_console_cmd_t mem_bench_cmd = {
        .command = "mem_bench",
        .help = "Idle-board benchmark with temporary RAM fixtures (no flash writes)",
        .func = &cmd_mem_bench,
    };
    esp_console_cmd_register(&mem_bench_cmd);
    esp_console_cmd_t mem_import_cmd={.command="mem_import",.help="Import frozen mechanism store",.func=&cmd_mem_import};
    esp_console_cmd_register(&mem_import_cmd);
    esp_console_cmd_t mem_measure_cmd = {
        .command = "mem_measure",
        .help = "Read-only fact memory: notes|lexical|all budget [query]",
        .func = &cmd_mem_measure,
    };
    esp_console_cmd_register(&mem_measure_cmd);
#endif
    esp_console_cmd_t mem_level_cmd = {
        .command = "mem_level",
        .help = "Get or set the memory ladder level 0..5",
        .func = &cmd_mem_level,
    };
    esp_console_cmd_register(&mem_level_cmd);

    esp_console_cmd_t mem_stat_cmd = {
        .command = "mem_stat",
        .help = "Print memory config, slot count, and flash write count",
        .func = &cmd_mem_stat,
    };
    esp_console_cmd_register(&mem_stat_cmd);

    esp_console_cmd_t mem_explain_cmd = {
        .command = "mem_explain",
        .help = "Preview profile selection without recording hits: [quoted query] [bytes]",
        .func = &cmd_mem_explain,
    };
    esp_console_cmd_register(&mem_explain_cmd);

    esp_console_cmd_t mem_dump_cmd = {
        .command = "mem_dump",
        .help = "Render slot memory as a turn would (optional query argument)",
        .func = &cmd_mem_dump,
    };
    esp_console_cmd_register(&mem_dump_cmd);

    esp_console_cmd_t prompt_dump_cmd = {
        .command = "prompt_dump",
        .help = "Print the system prompt the device would build (optional query)",
        .func = &cmd_prompt_dump,
    };
    esp_console_cmd_register(&prompt_dump_cmd);

    esp_console_cmd_t tools_dump_cmd = {
        .command = "tools_dump",
        .help = "Print the tool names actually sent to the model",
        .func = &cmd_tools_dump,
    };
    esp_console_cmd_register(&tools_dump_cmd);

    esp_console_cmd_t mem_embed_cmd = {
        .command = "mem_embed",
        .help = "Embed every stored fact by calling the embedding model",
        .func = &cmd_mem_embed,
    };
    esp_console_cmd_register(&mem_embed_cmd);

    esp_console_cmd_t mem_keys_cmd = {
        .command = "mem_keys",
        .help = "Every slot as key<TAB>value, bypassing the grouped rendering",
        .func = &cmd_mem_keys,
    };
    esp_console_cmd_register(&mem_keys_cmd);

    esp_console_cmd_t mem_vec_cmd = {
        .command = "mem_vec",
        .help = "Attach an embedding to a slot, or rank by one with ?query",
        .func = &cmd_mem_vec,
    };
    esp_console_cmd_register(&mem_vec_cmd);

    esp_console_cmd_t mem_recall_cmd = {
        .command = "mem_recall",
        .help = "Include recalled memory in the prompt (on|off)",
        .func = &cmd_mem_recall,
    };
    esp_console_cmd_register(&mem_recall_cmd);

    esp_console_cmd_t llm_info_cmd = {
        .command = "llm_info",
        .help = "Report the provider, model and temperature in use",
        .func = &cmd_llm_info,
    };
    esp_console_cmd_register(&llm_info_cmd);

    esp_console_cmd_t llm_temp_cmd = {
        .command = "llm_temp",
        .help = "Pin the sampling temperature, or 'default' to unset it",
        .func = &cmd_llm_temp,
    };
    esp_console_cmd_register(&llm_temp_cmd);

    esp_console_cmd_t mem_dump_all_cmd = {
        .command = "mem_dump_all",
        .help = "Print every slot, ignoring the prompt render budget",
        .func = &cmd_mem_dump_all,
    };
    esp_console_cmd_register(&mem_dump_all_cmd);

    esp_console_cmd_t mem_flush_cmd = {
        .command = "mem_flush",
        .help = "Force slot memory to flash now",
        .func = &cmd_mem_flush,
    };
    esp_console_cmd_register(&mem_flush_cmd);

    esp_console_cmd_t mem_clear_cmd = {
        .command = "mem_clear",
        .help = "Drop every memory slot (works at any ladder level)",
        .func = &cmd_mem_clear,
    };
    esp_console_cmd_register(&mem_clear_cmd);

    esp_console_cmd_t mem_reset_cmd = {
        .command = "mem_reset_stats",
        .help = "Reset measurement counters, keeping the slot table",
        .func = &cmd_mem_reset_stats,
    };
    esp_console_cmd_register(&mem_reset_cmd);

    /* wifi_status */
    esp_console_cmd_t wifi_status_cmd = {
        .command = "wifi_status",
        .help = "Show WiFi connection status",
        .func = &cmd_wifi_status,
    };
    esp_console_cmd_register(&wifi_status_cmd);
    oaiurl_args.url = arg_str1(NULL, NULL, "<url>", "Full OpenAI-compatible chat completions URL");
    oaiurl_args.end = arg_end(1);
    const esp_console_cmd_t oaiurl_cmd = {
        .command = "set_openai_url", .help = "Set OpenAI-compatible base URL (Gemini etc.)",
        .func = &cmd_set_openai_url, .argtable = &oaiurl_args,
    };
    esp_console_cmd_register(&oaiurl_cmd);

    spiffs_args.op = arg_str0(NULL, NULL, "[gc|check]", "collect garbage, or check and repair");
    spiffs_args.end = arg_end(1);
    const esp_console_cmd_t spiffs_cmd = {
        .command = "spiffs", .help = "SPIFFS size and use; 'spiffs gc' collects first",
        .func = &cmd_spiffs, .argtable = &spiffs_args,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&spiffs_cmd));
    fnv_args.path = arg_str1(NULL, NULL, "<path>", "SPIFFS file path");
    fnv_args.end = arg_end(1);
    const esp_console_cmd_t fnv_cmd = {
        .command = "fnv", .help = "Size and FNV-1a hash of a SPIFFS file",
        .func = &cmd_fnv, .argtable = &fnv_args,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&fnv_cmd));
    catb_args.path = arg_str1(NULL, NULL, "<path>", "SPIFFS file path");
    catb_args.offset = arg_int1(NULL, NULL, "<offset>", "byte offset");
    catb_args.len = arg_int1(NULL, NULL, "<len>", "bytes (max 12288)");
    catb_args.end = arg_end(3);
    const esp_console_cmd_t catb_cmd = {
        .command = "catb", .help = "Print one base64 window of a SPIFFS file",
        .func = &cmd_catb, .argtable = &catb_args,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&catb_cmd));
    cat_args.path = arg_str1(NULL, NULL, "<path>", "SPIFFS file path");
    cat_args.end = arg_end(1);
    const esp_console_cmd_t cat_cmd = {
        .command = "cat", .help = "Print a SPIFFS file",
        .func = &cmd_cat, .argtable = &cat_args,
    };
    esp_console_cmd_register(&cat_cmd);

    rm_args.path = arg_str1(NULL, NULL, "<path>", "SPIFFS file to delete");
    rm_args.end = arg_end(1);
    const esp_console_cmd_t rm_cmd = { .command = "rm", .help = "Delete a SPIFFS file",
        .func = &cmd_rm, .argtable = &rm_args };
    esp_console_cmd_register(&rm_cmd);
    ls_args.prefix = arg_str0(NULL, NULL, "<prefix>", "path prefix, e.g. output/");
    ls_args.end = arg_end(1);
    const esp_console_cmd_t ls_cmd = { .command = "ls", .help = "List SPIFFS files with sizes",
        .func = &cmd_ls, .argtable = &ls_args };
    esp_console_cmd_register(&ls_cmd);
    compact_args.state = arg_str0(NULL, NULL, "<on|off>", "in-turn compaction of older tool results");
    compact_args.end = arg_end(1);
    const esp_console_cmd_t compact_cmd = { .command = "compact", .help = "Show or set within-turn compaction",
        .func = &cmd_compact, .argtable = &compact_args };
    esp_console_cmd_register(&compact_cmd);
    luat_args.state = arg_str0(NULL, NULL, "<on|off>", "enable or disable the Lua tools");
    luat_args.end = arg_end(1);
    const esp_console_cmd_t luat_cmd = { .command = "lua_tools", .help = "Show or set the scripted-skill tier",
        .func = &cmd_lua_tools, .argtable = &luat_args };
    esp_console_cmd_register(&luat_cmd);
    if (!MIMI_BENCHMARK_ENABLED) {
        const esp_console_cmd_t version_cmd = {
            .command = "skill_version",
            .help = "skill_version save|status|restore <skill> (Lua script only)",
            .func = cmd_skill_version,
        };
        ESP_ERROR_CHECK(esp_console_cmd_register(&version_cmd));
    }
    const esp_console_cmd_t exp_cmd = { .command = "exp",
        .help = "exp [plan=on|off] [k=N] [guards=on|off] [fault=permille] [lua=on|off]: set and show experiment switches",
        .func = &cmd_exp };
    esp_console_cmd_register(&exp_cmd);
    const esp_console_cmd_t up_cmd = { .command = "uptime", .help = "Uptime in ms and the last reset reason",
        .func = &cmd_uptime };
    esp_console_cmd_register(&up_cmd);

    /* chunked file writer: wf_open / wf_data / wf_close */
    wfopen_args.path = arg_str1(NULL, NULL, "<path>", "SPIFFS file path");
    wfopen_args.end = arg_end(1);
    const esp_console_cmd_t wfopen_cmd = {
        .command = "wf_open", .help = "Open/truncate a SPIFFS file for chunked write",
        .func = &cmd_wf_open, .argtable = &wfopen_args,
    };
    esp_console_cmd_register(&wfopen_cmd);
    wfdata_args.b64 = arg_str1(NULL, NULL, "<b64>", "base64 chunk to append");
    wfdata_args.end = arg_end(1);
    const esp_console_cmd_t wfdata_cmd = {
        .command = "wf_data", .help = "Append a base64-decoded chunk",
        .func = &cmd_wf_data, .argtable = &wfdata_args,
    };
    esp_console_cmd_register(&wfdata_cmd);
    const esp_console_cmd_t wfclose_cmd = {
        .command = "wf_close", .help = "Close the chunked-write file",
        .func = &cmd_wf_close,
    };
    esp_console_cmd_register(&wfclose_cmd);


    /* wifi_scan */
    esp_console_cmd_t wifi_scan_cmd = {
        .command = "wifi_scan",
        .help = "Scan and list nearby WiFi APs",
        .func = &cmd_wifi_scan,
    };
    esp_console_cmd_register(&wifi_scan_cmd);

    const esp_console_cmd_t owner_cmd = {
        .command = "tg_owner",
        .help = "Telegram inbound filter: status | set <user_id> | clear",
        .func = &cmd_tg_owner,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&owner_cmd));

    /* set_tg_token */
    tg_token_args.token = arg_str1(NULL, NULL, "<token>", "Telegram bot token");
    tg_token_args.end = arg_end(1);
    esp_console_cmd_t tg_token_cmd = {
        .command = "set_tg_token",
        .help = "Set Telegram bot token",
        .func = &cmd_set_tg_token,
        .argtable = &tg_token_args,
    };
    esp_console_cmd_register(&tg_token_cmd);

    /* set_feishu_creds */
    feishu_creds_args.app_id = arg_str1(NULL, NULL, "<app_id>", "Feishu App ID");
    feishu_creds_args.app_secret = arg_str1(NULL, NULL, "<app_secret>", "Feishu App Secret");
    feishu_creds_args.end = arg_end(2);
    esp_console_cmd_t feishu_creds_cmd = {
        .command = "set_feishu_creds",
        .help = "Set Feishu app credentials (app_id app_secret)",
        .func = &cmd_set_feishu_creds,
        .argtable = &feishu_creds_args,
    };
    esp_console_cmd_register(&feishu_creds_cmd);

    /* feishu_send */
    feishu_send_args.receive_id = arg_str1(NULL, NULL, "<receive_id>", "Feishu open_id/chat_id");
    feishu_send_args.text = arg_str1(NULL, NULL, "<text>", "Text message (quote if contains spaces)");
    feishu_send_args.end = arg_end(2);
    esp_console_cmd_t feishu_send_cmd = {
        .command = "feishu_send",
        .help = "Send Feishu text: feishu_send <open_id|chat_id> \"hello\"",
        .func = &cmd_feishu_send,
        .argtable = &feishu_send_args,
    };
    esp_console_cmd_register(&feishu_send_cmd);

    /* set_api_key */
    api_key_args.key = arg_str1(NULL, NULL, "<key>", "LLM API key");
    api_key_args.end = arg_end(1);
    esp_console_cmd_t api_key_cmd = {
        .command = "set_api_key",
        .help = "Set LLM API key",
        .func = &cmd_set_api_key,
        .argtable = &api_key_args,
    };
    esp_console_cmd_register(&api_key_cmd);

    /* set_model */
    model_args.model = arg_str1(NULL, NULL, "<model>", "Model identifier");
    model_args.end = arg_end(1);
    esp_console_cmd_t model_cmd = {
        .command = "set_model",
        .help = "Set LLM model (default: " MIMI_LLM_DEFAULT_MODEL ")",
        .func = &cmd_set_model,
        .argtable = &model_args,
    };
    esp_console_cmd_register(&model_cmd);

    /* set_model_provider */
    provider_args.provider = arg_str1(NULL, NULL, "<provider>", "Model provider (anthropic|openai|gemini)");
    provider_args.end = arg_end(1);
    esp_console_cmd_t provider_cmd = {
        .command = "set_model_provider",
        .help = "Set LLM model provider (default: " MIMI_LLM_PROVIDER_DEFAULT ")",
        .func = &cmd_set_model_provider,
        .argtable = &provider_args,
    };
    esp_console_cmd_register(&provider_cmd);

    /* skill_list */
    esp_console_cmd_t skill_list_cmd = {
        .command = "skill_list",
        .help = "List installed skills from " MIMI_SKILLS_PREFIX,
        .func = &cmd_skill_list,
    };
    esp_console_cmd_register(&skill_list_cmd);

    /* skill_show */
    skill_show_args.name = arg_str1(NULL, NULL, "<name>", "Skill name (e.g. weather or weather.md)");
    skill_show_args.end = arg_end(1);
    esp_console_cmd_t skill_show_cmd = {
        .command = "skill_show",
        .help = "Print full content of one skill file",
        .func = &cmd_skill_show,
        .argtable = &skill_show_args,
    };
    esp_console_cmd_register(&skill_show_cmd);

    /* skill_search */
    skill_search_args.keyword = arg_str1(NULL, NULL, "<keyword>", "Keyword to search in skills");
    skill_search_args.end = arg_end(1);
    esp_console_cmd_t skill_search_cmd = {
        .command = "skill_search",
        .help = "Search skill files by keyword (filename + content)",
        .func = &cmd_skill_search,
        .argtable = &skill_search_args,
    };
    esp_console_cmd_register(&skill_search_cmd);

    /* memory_read */
    esp_console_cmd_t mem_read_cmd = {
        .command = "memory_read",
        .help = "Read MEMORY.md",
        .func = &cmd_memory_read,
    };
    esp_console_cmd_register(&mem_read_cmd);

    /* memory_write */
    memory_write_args.content = arg_str1(NULL, NULL, "<content>", "Content to write");
    memory_write_args.end = arg_end(1);
    esp_console_cmd_t mem_write_cmd = {
        .command = "memory_write",
        .help = "Write to MEMORY.md",
        .func = &cmd_memory_write,
        .argtable = &memory_write_args,
    };
    esp_console_cmd_register(&mem_write_cmd);

    /* session_list */
    esp_console_cmd_t sess_list_cmd = {
        .command = "session_list",
        .help = "List all sessions",
        .func = &cmd_session_list,
    };
    esp_console_cmd_register(&sess_list_cmd);

    /* session_clear */
    session_clear_args.chat_id = arg_str1(NULL, NULL, "<chat_id>", "Chat ID to clear");
    session_clear_args.end = arg_end(1);
    esp_console_cmd_t sess_clear_cmd = {
        .command = "session_clear",
        .help = "Clear a session",
        .func = &cmd_session_clear,
        .argtable = &session_clear_args,
    };
    esp_console_cmd_register(&sess_clear_cmd);

    /* heap_info */
    esp_console_cmd_t heap_cmd = {
        .command = "heap_info",
        .help = "Show heap memory usage",
        .func = &cmd_heap_info,
    };
    esp_console_cmd_register(&heap_cmd);

    /* set_search_key */
    search_key_args.key = arg_str1(NULL, NULL, "<key>", "Brave Search API key");
    search_key_args.end = arg_end(1);
    esp_console_cmd_t search_key_cmd = {
        .command = "set_search_key",
        .help = "Set Brave Search API key for web_search tool",
        .func = &cmd_set_search_key,
        .argtable = &search_key_args,
    };
    esp_console_cmd_register(&search_key_cmd);

    esp_console_cmd_t context_key_cmd = {
        .command = "set_context_key",
        .help = "Set Context.dev API key for web_search",
        .func = &cmd_set_context_key,
    };
    esp_console_cmd_register(&context_key_cmd);
    esp_console_cmd_t clear_context_key_cmd = {
        .command = "clear_context_key",
        .help = "Remove the Context.dev web search key",
        .func = &cmd_clear_context_key,
    };
    esp_console_cmd_register(&clear_context_key_cmd);

    /* set_tavily_key */
    tavily_key_args.key = arg_str1(NULL, NULL, "<key>", "Tavily Search API key");
    tavily_key_args.end = arg_end(1);
    esp_console_cmd_t tavily_key_cmd = {
        .command = "set_tavily_key",
        .help = "Set Tavily API key for web_search tool",
        .func = &cmd_set_tavily_key,
        .argtable = &tavily_key_args,
    };
    esp_console_cmd_register(&tavily_key_cmd);

    /* set_proxy */
    proxy_args.host = arg_str1(NULL, NULL, "<host>", "Proxy host/IP");
    proxy_args.port = arg_int1(NULL, NULL, "<port>", "Proxy port");
    proxy_args.type = arg_str0(NULL, NULL, "<type>", "Proxy type: http|socks5 (default: http)");
    proxy_args.end = arg_end(3);
    esp_console_cmd_t proxy_cmd = {
        .command = "set_proxy",
        .help = "Set proxy (e.g. set_proxy 192.168.1.83 7897 [http|socks5])",
        .func = &cmd_set_proxy,
        .argtable = &proxy_args,
    };
    esp_console_cmd_register(&proxy_cmd);

    /* clear_proxy */
    esp_console_cmd_t clear_proxy_cmd = {
        .command = "clear_proxy",
        .help = "Remove proxy configuration",
        .func = &cmd_clear_proxy,
    };
    esp_console_cmd_register(&clear_proxy_cmd);

    /* config_show */
    esp_console_cmd_t config_show_cmd = {
        .command = "config_show",
        .help = "Show current configuration (build-time + NVS)",
        .func = &cmd_config_show,
    };
    esp_console_cmd_register(&config_show_cmd);

    /* config_reset */
    esp_console_cmd_t config_reset_cmd = {
        .command = "config_reset",
        .help = "Reset connection settings, preserving Telegram owner and offline job",
        .func = &cmd_config_reset,
    };
    esp_console_cmd_register(&config_reset_cmd);

    /* heartbeat_trigger */
    esp_console_cmd_t heartbeat_cmd = {
        .command = "heartbeat_trigger",
        .help = "Manually trigger a heartbeat check",
        .func = &cmd_heartbeat_trigger,
    };
    esp_console_cmd_register(&heartbeat_cmd);

    /* cron_start */
    esp_console_cmd_t cron_start_cmd = {
        .command = "cron_start",
        .help = "Start cron scheduler timer now",
        .func = &cmd_cron_start,
    };
    esp_console_cmd_register(&cron_start_cmd);

    /* tool_exec */
    esp_console_cmd_t tool_exec_cmd = {
        .command = "tool_exec",
        .help = "Execute a registered tool: tool_exec <name> '{...json...}'",
        .func = &cmd_tool_exec,
    };
    esp_console_cmd_register(&tool_exec_cmd);

    /* web_search */
    web_search_args.context = arg_lit0(NULL, "context", "Use Context.dev only");
    web_search_args.query = arg_str1(NULL, NULL, "<query>", "Search query");
    web_search_args.end = arg_end(1);
    esp_console_cmd_t web_search_cmd = {
        .command = "web_search",
        .help = "Run web search tool directly (e.g. web_search \"latest esp-idf\")",
        .func = &cmd_web_search,
        .argtable = &web_search_args,
    };
    esp_console_cmd_register(&web_search_cmd);

    /* restart */
    esp_console_cmd_t restart_cmd = {
        .command = "restart",
        .help = "Restart the device",
        .func = &cmd_restart,
    };
    esp_console_cmd_register(&restart_cmd);

    /* Start REPL */
    if (!MIMI_BENCHMARK_ENABLED) ESP_ERROR_CHECK(offline_skill_register());
    experiment_register_cli();
    ESP_ERROR_CHECK(esp_console_start_repl(repl));
    ESP_LOGI(TAG, "Serial CLI started");

    return ESP_OK;
}
