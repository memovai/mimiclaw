// Run board HTTP handlers against the production Heuge functions, with
// synchronous task scheduling and deliberately fragmented request bodies.
typedef struct {
    const char *body, *status;
    size_t content_len, offset;
    void *user_ctx;
    char response[256];
    bool authorized;
} httpd_req_t;
typedef int httpd_handle_t;
typedef struct {
    const char *uri;
    int method;
    esp_err_t (*handler)(httpd_req_t *);
    void *user_ctx;
} httpd_uri_t;
typedef int SemaphoreHandle_t;
static int route_count, busy, lua_enabled=1, signaled;
static httpd_uri_t routes[4];
#define HTTP_POST 1
#define pdTRUE 1
#define pdPASS 1
#define httpd_resp_set_type(...) ((void)0)
#define httpd_resp_set_hdr(...) ((void)0)
#define httpd_resp_set_status(req,code) ((req)->status=(code))
#define xSemaphoreCreateBinary() 1
#define xSemaphoreGive(s) (signaled=1)
#define xSemaphoreTake(s,t) (signaled)
#define vSemaphoreDelete(s) (signaled=0)
#define xTaskCreate(fn,n,stack,arg,p,h) (busy ? 0 : (fn(arg),1))
#define vTaskDelete(t) ((void)0)
static int httpd_register_uri_handler(int server,const httpd_uri_t *route) {
    assert(route_count < 4 && route->method == HTTP_POST);
    routes[route_count++] = *route;
    return ESP_OK;
}
static int httpd_req_recv(httpd_req_t *req,char *out,size_t n) {
    if(n>5) n=5;
    memcpy(out,req->body+req->offset,n);
    req->offset+=n;
    return (int)n;
}
static int httpd_resp_sendstr(httpd_req_t *req,const char *body) {
    snprintf(req->response,sizeof(req->response),"%s",body);
    return ESP_OK;
}
esp_err_t device_pair_authorize(httpd_req_t *req) {return req->authorized ? ESP_OK : ESP_FAIL;}
bool tool_registry_lua_enabled(void) {return lua_enabled;}
#include "heuge/http.c"

static void check_local_api(void)
{
    assert(heuge_http_register(1)==ESP_OK && route_count==4);
    assert(!strcmp(routes[0].uri,"/v1/heuge/fit") && !strcmp(routes[1].uri,"/v1/heuge/run"));
    httpd_req_t req = {.user_ctx=routes[0].user_ctx,
                       .body="{\"train\":\"0000ff01\",\"valid\":\"1200ee01\"}"};
    req.content_len = strlen(req.body);
    assert(routes[0].handler(&req)==ESP_FAIL && req.offset==0);
    req.authorized=true;
    lua_enabled=0;
    assert(routes[0].handler(&req)==ESP_FAIL && strstr(req.response,"lua_disabled"));
    lua_enabled=1;
    assert(routes[0].handler(&req)==ESP_OK && strstr(req.response,"8000"));
    req.offset=0;
    req.user_ctx=routes[2].user_ctx;
    assert(!strcmp(routes[2].uri,"/v1/heuge/observe"));
    const char *saved = req.body;
    req.body="{\"task\":\"light\",\"sample\":\"1000\"}";
    req.content_len=strlen(req.body);
    assert(routes[2].handler(&req)==ESP_OK && strstr(req.response,"collecting"));
    req.offset=0;
    req.body=saved;
    req.content_len=strlen(req.body);
    req.user_ctx=routes[3].user_ctx;
    assert(!strcmp(routes[3].uri,"/v1/heuge/build"));
    assert(routes[3].handler(&req)==ESP_OK && strstr(req.response,"pending"));
    req.user_ctx=routes[1].user_ctx;
    req.body="{\"model\":\"threshold\",\"input\":\"8000c8\"}";
    req.offset=0;
    req.content_len=strlen(req.body);
    assert(routes[1].handler(&req)==ESP_OK && strstr(req.response,"\"value\":1,"));
    req.offset=0;
    busy=1;
    assert(routes[1].handler(&req)==ESP_FAIL && strstr(req.response,"busy"));
    req.offset=0;
    req.content_len=3000;
    assert(routes[1].handler(&req)==ESP_FAIL && !req.offset);
    busy=0;
    puts("Paired local API fit, prediction, disabled Lua, busy and limits: PASS");
}
