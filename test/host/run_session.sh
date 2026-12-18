#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
json="${IDF_PATH:?Set IDF_PATH to an ESP-IDF v5.5 checkout}/components/json/cJSON"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -Wno-deprecated-declarations -O1 -g -fsanitize=address,undefined \
    -Itest/host/shim -Imain/memory -I"$json" -DMIMI_SESSION_MAX_MSGS=20 \
    '-DMIMI_SPIFFS_SESSION_DIR="."' test/host/test_session.c \
    main/memory/session_mgr.c "$json/cJSON.c" -lm -o "$out/test_session"
(cd "$out" && ./test_session)
