#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
json="${IDF_PATH:?Set IDF_PATH to ESP-IDF 5.5}/components/json/cJSON"
touch "$out"/{nvs,sdkconfig}.h
# Use the deployed field names without reading a developer's secret header.
cp main/mimi_config.h "$out/"
touch "$out/mimi_secrets.h"
"${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror -Wno-deprecated-declarations \
    -O1 -g -fsanitize=address,undefined -I"$out" -Itest/host/shim -Imain -I"$json" \
    test/host/test_config.c "$json/cJSON.c" -lm -o "$out/test"
"$out/test"
