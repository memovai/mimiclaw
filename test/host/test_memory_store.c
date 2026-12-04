/* Host tests for the MEMORY.md tail reader.
 *
 * The head-window read in the old context builder silently hid everything
 * written after the first window. These tests pin the replacement. */

#include "memory_store.h"
#include "mimi_config.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>

static int g_fail, g_run;
#define CHECK(cond, ...) do {                                   \
    g_run++;                                                    \
    if (!(cond)) { g_fail++;                                    \
        printf("  FAIL %s:%d  ", __FILE__, __LINE__);           \
        printf(__VA_ARGS__); printf("\n"); }                    \
} while (0)

static void write_memory(const char *content)
{
    mkdir(MIMI_SPIFFS_BASE, 0777);
    FILE *f = fopen(MIMI_MEMORY_FILE, "w");
    fputs(content, f);
    fclose(f);
}

int main(void)
{
    char buf[512];

    printf("memory_store host tests\n");

    /* Missing file reports not-found and leaves an empty buffer. */
    remove(MIMI_MEMORY_FILE);
    CHECK(memory_read_long_term_tail(buf, sizeof(buf)) == ESP_ERR_NOT_FOUND,
          "missing file not reported");
    CHECK(buf[0] == '\0', "buffer not cleared on miss");

    /* A file that fits comes back whole, with no elision note. */
    write_memory("short memory\n");
    CHECK(memory_read_long_term_tail(buf, sizeof(buf)) == ESP_OK, "read failed");
    CHECK(strcmp(buf, "short memory\n") == 0, "got '%s'", buf);
    CHECK(strstr(buf, "elided") == NULL, "spurious elision note");

    /* The bug this fixes: an oversized file must yield the NEWEST content,
       flagged, rather than the oldest silently. */
    {
        char big[4096];
        memset(big, 'A', sizeof(big));
        memcpy(big, "OLDEST-CONTENT", 14);
        memcpy(big + sizeof(big) - 15, "NEWEST-CONTENT", 14);
        big[sizeof(big) - 1] = '\0';
        write_memory(big);

        CHECK(memory_read_long_term_tail(buf, sizeof(buf)) == ESP_OK, "read failed");
        CHECK(strlen(buf) < sizeof(buf), "overflowed buffer");
        CHECK(strstr(buf, "NEWEST-CONTENT") != NULL,
              "tail read lost the newest content");
        CHECK(strstr(buf, "OLDEST-CONTENT") == NULL,
              "tail read returned the head");
        CHECK(strstr(buf, "elided") != NULL,
              "dropped content without saying so");
    }

    /* A buffer too small even for the note must not overflow. */
    {
        char tiny[8];
        memset(tiny, 0x7f, sizeof(tiny));
        CHECK(memory_read_long_term_tail(tiny, sizeof(tiny)) == ESP_OK, "read failed");
        CHECK(strlen(tiny) < sizeof(tiny), "overflowed tiny buffer");
    }

    CHECK(memory_read_long_term_tail(NULL, 10) == ESP_ERR_INVALID_ARG, "NULL accepted");
    CHECK(memory_read_long_term_tail(buf, 0) == ESP_ERR_INVALID_ARG, "zero size accepted");

    remove(MIMI_MEMORY_FILE);
    printf("  tail reader                      %s\n", g_fail ? "FAILED" : "ok");
    printf("\n%d checks, %d failures\n", g_run, g_fail);
    return g_fail ? 1 : 0;
}
