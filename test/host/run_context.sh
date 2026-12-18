#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
touch "$out/sdkconfig.h"
cat > "$out/mimi_config.h" <<'CONFIG'
#define MIMI_SPIFFS_BASE "."
#define MIMI_SPIFFS_MEMORY_DIR "."
#define MIMI_MEMORY_FILE "MEMORY.md"
#define MIMI_USER_FILE "USER.md"
#define MIMI_SOUL_FILE "SOUL.md"
#define MIMI_SKILLS_PREFIX "skills/"
#define MIMI_PROFILE_RENDER_BUDGET 2048
#define MIMI_EVENTS_RENDER_BUDGET 1024
#define MIMI_MEMORY_MD_BUDGET 4096
#define MIMI_NOTES_BUDGET 2048
CONFIG
"${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
    -I"$out" -Itest/host/shim -Imain test/host/test_context.c \
    main/agent/context_builder.c main/memory/memory_store.c -o "$out/test"
(cd "$out" && ./test)
