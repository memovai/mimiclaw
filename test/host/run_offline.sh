#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
json="${IDF_PATH:?Set IDF_PATH to ESP-IDF 5.5}/components/json/cJSON"
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
mkdir -p "$out/freertos" "$out/skills/demo/scripts"
touch "$out"/{esp_heap_caps,esp_timer,esp_console,freertos/FreeRTOS,freertos/task}.h
lua=components/lua
core=()
for file in "$lua"/lua/*.c; do
    case ${file##*/} in
        lua.c|luac.c|linit.c|liolib.c|loslib.c|loadlib.c|ldblib.c|lcorolib.c|lutf8lib.c) continue ;;
    esac
    core+=("$file")
done
"${CC:-cc}" -std=gnu11 -O1 -g -fsanitize=address,undefined -Wno-deprecated-declarations \
    -I"$out" -Itest/host/shim -Imain -I"$json" -I"$lua/include" -I"$lua/lua" \
    test/host/test_offline.c "${core[@]}" "$json/cJSON.c" "$lua/src/lua_mod_json.c" \
    "$lua/src/lua_mod_log.c" -lm -o "$out/test"
(cd "$out" && ./test)
