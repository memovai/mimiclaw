#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
json="${IDF_PATH:?Set IDF_PATH to ESP-IDF 5.5}/components/json/cJSON"
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
mkdir -p "$out/freertos" "$out/skills/demo/scripts"
tls="$IDF_PATH/components/mbedtls/mbedtls"
echo '#define MBEDTLS_SHA256_C' >"$out/sha_config.h"
touch "$out"/{nvs,esp_heap_caps,esp_timer,esp_console,freertos/FreeRTOS,freertos/task}.h
python3 heuge/pack.py heuge/models "$out/heuge_models.inc"
lua=components/lua
core=()
for file in "$lua"/lua/*.c; do
    case ${file##*/} in
        lua.c|luac.c|linit.c|liolib.c|loslib.c|loadlib.c|ldblib.c|lcorolib.c|lutf8lib.c) continue ;;
    esac
    core+=("$file")
done
"${CC:-cc}" -std=gnu11 -DHEUGE_MBEDTLS -O1 -g -fsanitize=address,undefined -Wno-deprecated-declarations \
    '-DMBEDTLS_CONFIG_FILE="sha_config.h"' -I"$tls/include" \
    "$tls/library/sha256.c" "$tls/library/platform_util.c" \
    -I"$out" -Itest/host/shim -Imain -I"$json" -I"$lua/include" -I"$lua/lua" \
    test/host/test_offline.c main/heuge/heuge.c main/heuge/build.c main/heuge/search.c "${core[@]}" "$json/cJSON.c" "$lua/src/lua_mod_json.c" \
    "$lua/src/lua_mod_log.c" -lm -o "$out/test"
(cd "$out" && ./test)
