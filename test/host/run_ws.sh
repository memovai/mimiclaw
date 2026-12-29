#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
json="${IDF_PATH:?Set IDF_PATH to ESP-IDF 5.5}/components/json/cJSON"
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
mkdir -p "$out"/{freertos,onboard}
touch "$out"/{esp_random,esp_http_server,freertos/FreeRTOS,freertos/queue,onboard/device_pair}.h
cc="${CC:-cc}"
flags=(-std=gnu11 -O1 -g -fsanitize=address,undefined -Wno-deprecated-declarations)
"$cc" "${flags[@]}" -I"$json" -c "$json/cJSON.c" -o "$out/json.o"
for mode in normal benchmark legacy; do
    defs=()
    [[ "$mode" == legacy ]] || defs+=(-DCONFIG_HTTPD_WS_PRE_HANDSHAKE_CB_SUPPORT=1)
    if [[ "$mode" == benchmark ]]; then defs+=(-DMIMI_BENCHMARK_ENABLED=1)
    else defs+=(-DMIMI_BENCHMARK_ENABLED=0); fi
    "$cc" "${flags[@]}" "${defs[@]}" -I"$out" -Itest/host/shim -Imain -I"$json" \
        test/host/test_ws.c "$out/json.o" -lm -o "$out/test"
    "$out/test"
done
