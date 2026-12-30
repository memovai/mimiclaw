#include <assert.h>
#include "esp_err.h"
typedef int nvs_handle_t;
enum { NVS_READONLY, NVS_READWRITE };
static uint64_t staged, saved;
static int fail_commit;

static int nvs_open(const char *name, int mode, int *h)
{
    (void)name;
    *h = mode;
    return ESP_OK;
}
static void nvs_close(int h) { (void)h; }
static int nvs_get_u64(int h, const char *key, uint64_t *pair)
{
    assert(h == NVS_READONLY && key);
    *pair = saved;
    return ESP_OK;
}
static int nvs_set_u64(int h, const char *key, uint64_t pair)
{
    assert(h == NVS_READWRITE && key);
    staged = pair;
    return ESP_OK;
}
static int nvs_commit(int h)
{
    assert(h == NVS_READWRITE);
    if (fail_commit) return ESP_FAIL;
    saved = staged;
    return ESP_OK;
}

#define HEUGE_TEST_NVS 1
#include "heuge/search.c"

int main(void)
{
    char train[1025], out[192], params[7];
    for (int x = 0; x < 256; x++)
        snprintf(train + 4*x, 5, "%02x%02x", x, x >= 128);
    assert(!heuge_build(train, "1200ee01", out, sizeof(out)));
    assert(strstr(out, "\"trials\":65280"));
    assert(!review("8000", "2000df01"));
    heuge_restore();
    assert(heuge_active(params) && !strcmp(params, "8000"));
    assert(!heuge_build("00008001ff00", "10007001ef00", out, sizeof(out)));
    fail_commit = 1;
    assert(!strcmp(review("40c000", "20009001df00"), "storage_error"));
    assert(heuge_active(params) && !strcmp(params, "8000"));
    fail_commit = 0;
    assert(!review("40c000", "20009001df00"));
    heuge_restore();
    assert(heuge_active(params) && !strcmp(params, "40c000"));
    char *rollback[] = {"heuge", "rollback"};
    assert(!heuge_owner(2, rollback));
    heuge_restore();
    assert(heuge_active(params) && !strcmp(params, "8000") && !previous);
    saved = UINT64_MAX;
    heuge_restore();
    assert(!heuge_active(params));
    puts("Heuge search bounds, storage failure, restart and rollback: PASS");
}
