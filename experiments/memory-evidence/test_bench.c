#include "profile_store.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    profile_store_set_path("/nonexistent/memory-evidence-test.tsv");
    assert(profile_store_init() == ESP_OK);
    assert(profile_set("basic.name", "original-state") == ESP_OK);
    int8_t v[PROFILE_EMBED_DIM]; memset(v, 1, sizeof(v));
    assert(profile_set_vector("basic.name", v, sizeof(v)) == ESP_OK);
    profile_store_set_query_ranking(false);
    unsigned sets = profile_store_set_count(), dirty = profile_dirty_count();
    unsigned writes = profile_store_flush_count();
    assert(profile_bench_run(256, 512, false, true, 3) == 0);
    assert(profile_bench_run(256, 8192, true, false, 3) == 0);
    assert(profile_bench_run(257, 512, false, false, 3) != 0);
    assert(profile_bench_run(32, 9000, false, false, 3) != 0);
    char buf[256];
    assert(profile_get("basic.name", buf, sizeof(buf)) == ESP_OK);
    assert(!strcmp(buf, "original-state"));
    assert(profile_count() == 1 && profile_vector_count() == 1);
    assert(profile_store_set_count() == sets && profile_dirty_count() == dirty);
    assert(profile_store_flush_count() == writes && !profile_store_query_ranking());
    assert(profile_render_by_vector(buf, sizeof(buf), 255, v, sizeof(v)) > 0);
    assert(strstr(buf, "original-state"));
    profile_store_deinit();
    puts("benchmark preserves the pre-existing store, vectors, counters, and configuration");
}
