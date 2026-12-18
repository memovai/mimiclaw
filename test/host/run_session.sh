#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
json="${IDF_PATH:?Set IDF_PATH to an ESP-IDF v5.5 checkout}/components/json/cJSON"
for limit in 0 128; do
"${CC:-cc}" -pthread -DCONFIG_MIMI_SESSION_ROTATE_KIB=$limit -std=c11 -Wall -Wextra -Werror -Wno-deprecated-declarations -O1 -g -fsanitize=address,undefined \
    -Itest/host/shim -Imain/memory -I"$json" -DMIMI_SESSION_MAX_MSGS=20 \
    '-DMIMI_SPIFFS_SESSION_DIR="."' test/host/test_session.c \
    main/memory/session_mgr.c "$json/cJSON.c" -lm -o "$out/test_session"
mkdir "$out/$limit"
(cd "$out/$limit" && ../test_session)
done
