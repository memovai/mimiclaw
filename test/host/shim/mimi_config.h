#pragma once
/* Host-test stand-in for the firmware config: redirects SPIFFS paths to /tmp
   so storage modules can be exercised without a device. */
#define MIMI_SPIFFS_BASE        "/tmp/mimi_test"
#define MIMI_SPIFFS_MEMORY_DIR  MIMI_SPIFFS_BASE
#define MIMI_MEMORY_FILE        MIMI_SPIFFS_BASE "/MEMORY.md"
#define MIMI_PROFILE_FILE       MIMI_SPIFFS_BASE "/profile.tsv"
