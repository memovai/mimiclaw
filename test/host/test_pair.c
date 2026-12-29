#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "esp_err.h"
typedef struct {const char *header; int denied;} httpd_req_t;
typedef struct {const char *command, *help; int (*func)(int, char **);} esp_console_cmd_t;
static int esp_console_cmd_register(const esp_console_cmd_t *cmd) {return cmd->func ? 0 : -1;}
static int rng, counter;
static void bootloader_random_enable(void){rng=1;}
static void bootloader_random_disable(void){rng=0;}
static void esp_fill_random(unsigned char *data, size_t n) {
    assert(rng);
    while (n--) *data++ = counter++;
}
static size_t httpd_req_get_hdr_value_len(httpd_req_t *req, const char *key) {
    assert(!strcmp(key, "Authorization"));
    return strlen(req->header);
}
static int httpd_req_get_hdr_value_str(httpd_req_t *req, const char *key, char *buf, size_t size) {
    assert(size > strlen(req->header));
    strcpy(buf, req->header);
    return ESP_OK;
}
#define httpd_resp_set_status(req,status) ((req)->denied++)
#define httpd_resp_set_hdr(...) ((void)0)
#define httpd_resp_sendstr(...) ((void)0)
#include "onboard/device_pair.c"
int main(void) {
    httpd_req_t req = {.header=""};
    assert(device_pair_authorize(&req) == ESP_FAIL);
    device_pair_init();
    assert(!rng && strlen(device_pair_ap_password()) == 20 && strlen(token) == 32);
    char auth[48];
    snprintf(auth, sizeof(auth), "Bearer %s", token);
    req.header = auth;
    assert(device_pair_authorize(&req) == ESP_OK);
    auth[0]='X';
    assert(device_pair_authorize(&req) == ESP_FAIL);
    auth[0]='B';
    strcat(auth,"1");
    assert(device_pair_authorize(&req) == ESP_FAIL);
    auth[39]=0;
    device_pair_init();
    assert(device_pair_authorize(&req) == ESP_FAIL && req.denied == 4);
    puts("Pairing, bootstrap and boot credential rotation: PASS");
}
