#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
json="${IDF_PATH:?Set IDF_PATH to ESP-IDF 5.5}/components/json/cJSON"
touch "$out"/{nvs,sdkconfig,esp_timer,esp_http_client,esp_crt_bundle,esp_heap_caps,mimi_secrets}.h
cp main/mimi_config.h "$out/"
tls="$IDF_PATH/components/mbedtls/mbedtls"
echo '#define MBEDTLS_SHA256_C' > "$out/sha_config.h"
"${CC:-cc}" -std=gnu11 -O1 -g -fsanitize=address,undefined -Wno-deprecated-declarations \
    -DHEUGE_MBEDTLS '-DMBEDTLS_CONFIG_FILE="sha_config.h"' -I"$tls/include" \
    "$tls/library/sha256.c" "$tls/library/platform_util.c" \
    -I"$out" -Itest/host/shim -Imain -I"$json" \
    test/host/test_model.c main/heuge/build.c main/heuge/fit_tool.c "$json/cJSON.c" -lm -o "$out/test"
"$out/test"
