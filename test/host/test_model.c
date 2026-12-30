// Local model simulation: real wire converters, JSON parser and Heuge fitter.
// HTTP, device clock and NVS are deterministic stand-ins. No secrets or sockets.
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "esp_err.h"
#include "proxy/http_proxy.h"
#include "heuge/fit_tool.h"
#define ESP_LOGD(...) ((void)0)
#define ESP_ERROR_CHECK(e) assert((e)==ESP_OK)
#define ESP_ERR_HTTP_CONNECT 101
#define ESP_ERR_HTTP_WRITE_DATA 102
#define ESP_ERR_NOT_SUPPORTED 103
#define ESP_ERR_INVALID_RESPONSE 104
#define ESP_ERR_NVS_NOT_FOUND 105
#define ESP_ERR_NVS_INVALID_LENGTH 106
#define heap_caps_calloc(n,s,c) calloc(n,s)
#define heap_caps_realloc(p,s,c) realloc(p,s)
#define esp_timer_get_time() 42LL
typedef int nvs_handle_t;
#define NVS_READONLY 0
#define NVS_READWRITE 1
#define nvs_open(ns,mode,h) (*(h)=1,ESP_OK)
#define nvs_close(h) ((void)0)
static int storage_error;
#define nvs_commit(h) storage_error
static struct {char key[20], value[512];} entries[10];
static int nvs_set_str(int h, const char *key, const char *value) {
    if (storage_error) return storage_error;
    for (int i=0;i<10;i++) if (!*entries[i].key || !strcmp(key,entries[i].key)) {
        assert(strlen(key)<20 && strlen(value)<512);
        strcpy(entries[i].key,key);
        strcpy(entries[i].value,value);
        return ESP_OK;
    }
    return ESP_FAIL;
}
static int nvs_get_str(int h, const char *key, char *out, size_t *n) {
    for (int i=0;i<10;i++) if (!strcmp(key,entries[i].key)) {
        if (strlen(entries[i].value)>=*n) return ESP_ERR_NVS_INVALID_LENGTH;
        strcpy(out,entries[i].value);
        return ESP_OK;
    }
    return ESP_ERR_NVS_NOT_FOUND;
}
enum {HTTP_EVENT_ON_CONNECTED,HTTP_EVENT_ON_HEADER,HTTP_EVENT_ON_DATA,HTTP_EVENT_ON_FINISH};
typedef struct {int event_id; const char *data; int data_len;} esp_http_client_event_t;
typedef struct {const char *url; int timeout_ms,buffer_size,buffer_size_tx,crt_bundle_attach;
    bool keep_alive_enable,disable_auto_redirect;
    int (*event_handler)(esp_http_client_event_t *);} esp_http_client_config_t;
typedef esp_http_client_config_t *esp_http_client_handle_t;
static esp_http_client_config_t mock_config;
static const char *reply;
static int mock_status=200;
static char post[8192],auth[360];
#define esp_crt_bundle_attach 1
#define esp_http_client_init(c) (mock_config=*(c),&mock_config)
#define esp_http_client_set_method(...) ((void)0)
#define esp_http_client_close(...) ((void)0)
#define esp_http_client_cleanup(...) ((void)0)
#define esp_http_client_get_status_code(c) mock_status
static int esp_http_client_set_header(void *c,const char *key,const char *v) {
    if (!strcmp(key,"Authorization") || !strcmp(key,"x-api-key")) strcpy(auth,v);
    return 0;
}
static void esp_http_client_set_post_field(void *c,const char *data,int n) {
    if (n<0) n=strlen(data);
    assert(n<sizeof(post));
    assert(snprintf(post, sizeof(post), "%s", data) == n);
}
static int esp_http_client_perform(void *c) {
    return mock_config.event_handler(&(esp_http_client_event_t){HTTP_EVENT_ON_DATA,reply,strlen(reply)});
}
static bool proxy_enabled, delivered;
static char proxy_header[1024];
bool http_proxy_is_enabled(void) { return proxy_enabled; }
proxy_conn_t *proxy_conn_open(const char *host,int port,int t) {
    assert(!strcmp(host,"gateway.local") && port==8443);
    delivered = false;
    return (proxy_conn_t *)&proxy_header;
}
int proxy_conn_write(proxy_conn_t *c,const char *s,int n) {
    if (!strncmp(s,"POST ",5)) snprintf(proxy_header,sizeof(proxy_header),"%s",s);
    return n;
}
int proxy_conn_read(proxy_conn_t *c,char *s,int n,int t) {
    if (delivered) return 0;
    delivered=true;
    return snprintf(s,n,"HTTP/1.1 200 OK\r\n\r\n%s",reply);
}
void proxy_conn_close(proxy_conn_t *c) {}

#define nvs_get_u16(h,k,p) ESP_ERR_NVS_NOT_FOUND
#define nvs_set_u16(h,k,v) ESP_FAIL
static int nvs_erase_key(int h, const char *key) {
    for (int i=0;i<10;i++) if (!strcmp(entries[i].key,key)) {
        entries[i].key[0]=0;
        return ESP_OK;
    }
    return ESP_ERR_NVS_NOT_FOUND;
}
#include "llm/llm_proxy.c"
#include "onboard/config_fields.c"
#include "heuge_http_fixture.h"

static void simulate_prediction(cJSON *messages, bool anthropic)
{
    llm_response_t response;
    char schema[1024];
    const char *saved = reply;
    int n = snprintf(schema,sizeof(schema),
        "[{\"name\":\"%s\",\"description\":\"%s\",\"input_schema\":%s}]",
        heuge_build_tool.name,heuge_build_tool.description,heuge_build_tool.input_schema_json);
    assert(n>0 && n<(int)sizeof(schema));
    reply = anthropic ?
        "{\"stop_reason\":\"tool_use\",\"content\":[{\"type\":\"tool_use\",\"id\":\"c1\","
        "\"name\":\"heuge_build\",\"input\":{\"train\":\"0000ff01\",\"valid\":\"1200ee01\"}}]}" :
        "{\"choices\":[{\"finish_reason\":\"tool_calls\",\"message\":{\"tool_calls\":["
        "{\"id\":\"c1\",\"type\":\"function\",\"function\":{\"name\":\"heuge_build\","
        "\"arguments\":\"{\\\"train\\\":\\\"0000ff01\\\",\\\"valid\\\":\\\"1200ee01\\\"}\"}}]}}]}";
    assert(llm_chat_tools("Fit on supplied splits",messages,schema,&response)==ESP_OK);
    assert(strstr(post,"heuge_build") && response.call_count==1);
    assert(!strcmp(response.calls[0].name,heuge_build_tool.name));
    char fit[256];
    assert(heuge_build_tool.execute(response.calls[0].input,fit,sizeof(fit))==ESP_OK);
    assert(strstr(fit,"\"params\":\"8000\"") && strstr(fit,"\"pending"));
    llm_response_free(&response);
    n = snprintf(schema,sizeof(schema),
        "[{\"name\":\"%s\",\"description\":\"%s\",\"input_schema\":%s}]",
        heuge_run_tool.name,heuge_run_tool.description,heuge_run_tool.input_schema_json);
    assert(n>0 && n<(int)sizeof(schema));
    reply = anthropic ?
        "{\"stop_reason\":\"tool_use\",\"content\":[{\"type\":\"tool_use\",\"id\":\"c2\","
        "\"name\":\"heuge_run\",\"input\":{\"model\":\"threshold\",\"input\":\"8000c8\"}}]}" :
        "{\"choices\":[{\"finish_reason\":\"tool_calls\",\"message\":{\"tool_calls\":["
        "{\"id\":\"c2\",\"type\":\"function\",\"function\":{\"name\":\"heuge_run\","
        "\"arguments\":\"{\\\"model\\\":\\\"threshold\\\",\\\"input\\\":\\\"8000c8\\\"}\"}}]}}]}";
    assert(llm_chat_tools("Use the supplied reading",messages,schema,&response)==ESP_OK);
    assert(strstr(post,"heuge_run") && strstr(post,anthropic ? "input_schema" : "parameters"));
    assert(response.call_count==1 && !strcmp(response.calls[0].name,heuge_run_tool.name));
    char result[192];
    assert(heuge_run_tool.execute(response.calls[0].input,result,sizeof(result))==ESP_OK);
    assert(strstr(result,"\"value\":1,") && strstr(result,"\"margin\":72.5"));
    printf("Simulated %s (%s) -> heuge_build -> heuge_run -> %s\n",llm_provider_name(),llm_authority(),result);
    llm_response_free(&response);
    reply = saved;
}

int main(void) {
    check_local_api();
    assert(llm_proxy_init()==ESP_OK);

    assert(llm_use("openai","gpt-6.3-astra",NULL)==ESP_OK);
    assert(llm_set_api_key("local-fixture")==ESP_OK);
    cJSON *messages = cJSON_Parse("[{\"role\":\"user\",\"content\":\"Fit a threshold. Train 0000ff01, validate 1200ee01\"}]");
    llm_response_t response;
    reply = "{\"choices\":[{\"finish_reason\":\"tool_calls\",\"message\":{\"tool_calls\":["
        "{\"id\":\"c1\",\"type\":\"function\",\"function\":{\"name\":\"heuge_fit\","
        "\"arguments\":\"{\\\"train\\\":\\\"0000ff01\\\",\\\"valid\\\":\\\"1200ee01\\\"}\"}}]}}]}";
    cJSON *tools = cJSON_CreateArray();
    cJSON *tool = cJSON_CreateObject();
    cJSON_AddItemToArray(tools,tool);
    cJSON_AddStringToObject(tool,"name",heuge_fit_tool.name);
    cJSON_AddStringToObject(tool,"description",heuge_fit_tool.description);
    cJSON_AddItemToObject(tool,"input_schema",cJSON_Parse(heuge_fit_tool.input_schema_json));
    char *schema = cJSON_PrintUnformatted(tools);
    assert(llm_chat_tools("Fit only on supplied labels", messages,schema,&response)==ESP_OK);
    free(schema);
    cJSON_Delete(tools);
    assert(!strcmp(auth,"Bearer local-fixture") && !strcmp(mock_config.url,MIMI_OPENAI_API_URL));
    assert(strstr(post,"gpt-6.3-astra") && strstr(post,"heuge_fit"));
    assert(response.call_count==1 && !strcmp(response.calls[0].name,"heuge_fit"));
    assert(mock_config.disable_auto_redirect);
    char result[256];
    assert(heuge_fit_tool.execute(response.calls[0].input,result,sizeof(result))==ESP_OK);
    assert(strstr(result,"8000") && strstr(result,"\"correct\":2"));
    printf("Simulated model -> %s -> %s\n", response.calls[0].name,result);
    cJSON *tool_result = cJSON_Parse("{\"role\":\"user\",\"content\":[{\"type\":\"tool_result\",\"tool_use_id\":\"c1\"}]}");
    cJSON_AddStringToObject(cJSON_GetArrayItem(cJSON_GetObjectItem(tool_result,"content"),0),"content",result);
    cJSON_AddItemToArray(messages,cJSON_Parse("{\"role\":\"assistant\",\"content\":[{\"type\":\"tool_use\",\"id\":\"c1\",\"name\":\"heuge_fit\",\"input\":{\"train\":\"0000ff01\",\"valid\":\"1200ee01\"}}]}"));
    cJSON_AddItemToArray(messages,tool_result);
    llm_response_free(&response);
    reply = "{\"choices\":[{\"finish_reason\":\"stop\",\"message\":{\"content\":\"Fitted\"}}]}";
    assert(llm_chat_tools("",messages,NULL,&response)==ESP_OK);
    assert(strstr(post,"\"tool_call_id\":\"c1\"") && strstr(post,"8000"));
    assert(!strcmp(response.text,"Fitted"));
    simulate_prediction(messages,false);
    llm_response_free(&response);
    cJSON_Delete(messages);
    messages = cJSON_CreateArray();

    assert(llm_set_provider("openai-typo")==ESP_ERR_INVALID_ARG);
    assert(llm_set_model("bad\nname")==ESP_ERR_INVALID_ARG);
    assert(llm_set_api_key("invalid\r\nkey")==ESP_ERR_INVALID_ARG);
    assert(llm_use("gemini","test","https://wrong.local")==ESP_ERR_INVALID_ARG);
    const char *bad[]={"http://a","https://","https://a?secret","https://a:0",
        "https://a:x","https://a:65536","https://a@b","https://a/x#fragment","https://a/x y"};
    for (size_t i=0;i<sizeof(bad)/sizeof(*bad);i++)
        assert(llm_set_openai_url(bad[i])==ESP_ERR_INVALID_ARG);
    assert(llm_key_configured() && !strcmp(llm_model_name(),"gpt-6.3-astra"));
    assert(llm_try_lock());
    assert(llm_set_model("other")==ESP_ERR_INVALID_STATE);
    llm_unlock();
    storage_error=ESP_FAIL;
    assert(llm_set_model("other")==ESP_FAIL);
    storage_error=0;
    assert(!strcmp(llm_model_name(),"gpt-6.3-astra"));

    assert(llm_use("openai","local","https://gateway.local:8443/api/v1/")==ESP_OK);
    assert(!llm_key_configured() && !s_client);
    assert(llm_chat_tools("",messages,NULL,&response)==ESP_ERR_INVALID_STATE);
    assert(llm_last_result()==MODEL_KEY);
    assert(llm_set_api_key("gateway-fixture")==ESP_OK);
    assert(llm_proxy_init()==ESP_OK);
    assert(llm_chat_tools("",messages,NULL,&response)==ESP_OK);
    llm_response_free(&response);
    assert(!strcmp(mock_config.url,"https://gateway.local:8443/api/v1/chat/completions"));
    assert(!strcmp(auth,"Bearer gateway-fixture"));
    simulate_prediction(messages,false);
    proxy_enabled=true;
    assert(llm_chat_tools("",messages,NULL,&response)==ESP_OK);
    assert(strstr(proxy_header,"POST /api/v1/chat/completions HTTP/1.1\r\nHost: gateway.local:8443\r\n"));
    llm_response_free(&response);
    proxy_enabled=false;

    assert(llm_use("openai","other",NULL)==ESP_OK);
    assert(!llm_key_configured() && !strcmp(llm_api_url(),MIMI_OPENAI_API_URL));
    assert(llm_use("gemini","gemini-fixture",NULL)==ESP_OK);
    assert(llm_set_api_key("google-test")==ESP_OK);
    assert(llm_chat_tools("",messages,NULL,&response)==ESP_OK);
    assert(!strcmp(mock_config.url,MIMI_GEMINI_API_URL));
    simulate_prediction(messages,false);
    llm_response_free(&response);
    assert(llm_use("anthropic","claude-fixture",NULL)==ESP_OK);
    assert(!llm_key_configured());
    assert(llm_set_api_key("anthropic-test")==ESP_OK);
    reply="{\"stop_reason\":\"end_turn\",\"content\":[{\"type\":\"text\",\"text\":\"ok\"}]}";
    assert(llm_chat_tools("",messages,NULL,&response)==ESP_OK);
    assert(!strcmp(mock_config.url,MIMI_LLM_API_URL) && !strcmp(auth,"anthropic-test"));
    assert(!strcmp(response.text,"ok") && strstr(post,"\"max_tokens\""));
    simulate_prediction(messages,true);
    llm_response_free(&response);
    mock_status=401;
    assert(llm_chat_tools("",messages,NULL,&response)==ESP_FAIL);
    assert(llm_last_result()==MODEL_AUTH);
    llm_proxy_close_connection();
    cJSON_Delete(messages);
    const char *patch = "{\"api_key\":\"portal-key\",\"provider\":\"openai\","
                        "\"model\":\"local\",\"oai_url\":\"https://relay.local/v1\"}";
    assert(onboard_apply_config(patch,strlen(patch))==ESP_OK);
    assert(llm_proxy_init()==ESP_OK);
    assert(llm_key_configured() && !strcmp(s_api_key,"portal-key"));
    assert(!strcmp(llm_api_url(),"https://relay.local/v1/chat/completions"));
    cJSON *public = onboard_public_config();
    assert(!strcmp(cJSON_GetObjectItem(public,"openai_host")->valuestring,"relay.local"));
    assert(!cJSON_GetObjectItem(public,"api_key") && !cJSON_GetObjectItem(public,"oai_url"));
    cJSON_Delete(public);
    patch = "{\"oai_url\":null}";
    assert(onboard_apply_config(patch,strlen(patch))==ESP_OK);
    assert(llm_proxy_init()==ESP_OK && !llm_key_configured());
    assert(!strcmp(llm_api_url(),MIMI_OPENAI_API_URL));
    // Upgrade from a legacy single key, without a stored route.
    assert(nvs_erase_key(1,LLM_KEY_ROUTE)==ESP_OK);
    assert(llm_proxy_init()==ESP_OK && llm_key_configured());
    assert(llm_use("gemini","fixture",NULL)==ESP_OK && !llm_key_configured());
    assert(llm_use("openai","fixture",NULL)==ESP_OK && llm_key_configured());
    assert(llm_set_openai_url("https://relay.local")==ESP_OK && !llm_key_configured());
    assert(!strcmp(llm_api_url(),"https://relay.local/v1/chat/completions"));
    assert(heuge_fit_tool.execute("{}",result,sizeof(result))==ESP_ERR_INVALID_ARG);
    assert(heuge_run_tool.execute("{\"model\":\"threshold\",\"input\":\"00\"}",result,sizeof(result))==ESP_ERR_INVALID_ARG);
    assert(heuge_run_tool.execute("{\"model\":\"missing\",\"input\":\"8000c8\"}",result,sizeof(result))==ESP_ERR_INVALID_ARG);
    assert(heuge_run_tool.execute("{\"model\":\"threshold\",\"input\":\"8000c8\\u0000a\"}",result,sizeof(result))==ESP_ERR_INVALID_ARG);
    puts("Provider switching, endpoint/key isolation, proxy routing and error handling: PASS");
    return 0;
}
