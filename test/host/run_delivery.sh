#!/usr/bin/env bash
# Run the firmware's actual Telegram and cron handlers with a bounded mock queue.
set -euo pipefail
cd "$(dirname "$0")/../.."
json="${IDF_PATH:?Set IDF_PATH to ESP-IDF 5.5}/components/json/cJSON"
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
mkdir "$out/freertos"
# Declarations for the firmware dependencies live in test_delivery.c.
for header in freertos/{FreeRTOS,queue,task} esp_{timer,http_client,crt_bundle,random} nvs; do
    touch "$out/$header.h"
done
ldflags=(-Wl,--gc-sections)
if [[ $(uname) == Darwin ]]; then ldflags=(-Wl,-dead_strip); fi
"${CC:-cc}" -std=gnu11 -pthread -O1 -g -fsanitize=address,undefined -ffunction-sections \
    "${ldflags[@]}" -I"$out" -Itest/host/shim -Imain -I"$json" \
    test/host/test_delivery.c "$json/cJSON.c" -lm -o "$out/test_delivery"
(cd "$out" && ./test_delivery)
