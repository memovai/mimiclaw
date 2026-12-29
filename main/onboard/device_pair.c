#include "device_pair.h"
#include "bootloader_random.h"
#include "esp_random.h"
#include "esp_console.h"
#include <stdio.h>
#include <string.h>

static char ap_password[21];
static char token[33];

static void random_hex(char *dest, size_t bytes)
{
    static const char digits[] = "0123456789abcdef";
    unsigned char data[16];
    esp_fill_random(data, bytes);
    for (size_t i = 0; i < bytes; ++i) {
        dest[2*i] = digits[data[i] >> 4];
        dest[2*i+1] = digits[data[i] & 15];
    }
    dest[2*bytes] = 0;
}

void device_pair_init(void)
{
    bootloader_random_enable();
    random_hex(ap_password, (sizeof(ap_password)-1)/2);
    random_hex(token, (sizeof(token)-1)/2);
    bootloader_random_disable();
}

const char *device_pair_ap_password(void) { return ap_password; }

static int pair_cmd(int argc, char **argv)
{
    if (!token[0]) return 1;
    printf("Private for this boot. Do not share or include in logs.\n"
           "Setup WiFi password: %s\nDevice token: %s\n", ap_password, token);
    return 0;
}

esp_err_t device_pair_register(void)
{
    const esp_console_cmd_t cmd = {
        .command = "pair", .help = "Show private setup password and device token for this boot",
        .func = pair_cmd,
    };
    return esp_console_cmd_register(&cmd);
}

esp_err_t device_pair_authorize(httpd_req_t *req)
{
    static const char prefix[] = "Bearer ";
    char auth[sizeof(prefix) - 1 + sizeof(token)];
    if (token[0] && httpd_req_get_hdr_value_len(req, "Authorization") == sizeof(auth)-1 &&
        httpd_req_get_hdr_value_str(req, "Authorization", auth, sizeof(auth)) == ESP_OK &&
        !memcmp(auth, prefix, sizeof(prefix)-1)) {
        volatile unsigned diff = 0;
        for (size_t i = 0; i < sizeof(token)-1; ++i)
            diff |= (unsigned char)auth[sizeof(prefix)-1+i] ^ (unsigned char)token[i];
        if (!diff) return ESP_OK;
    }
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Bearer");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr(req, "Device token required");
    return ESP_FAIL;
}
