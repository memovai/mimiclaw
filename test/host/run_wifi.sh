#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
mkdir "$out/freertos"
touch "$out"/{esp_event,esp_timer,esp_wifi,esp_netif,nvs_flash,nvs,freertos/FreeRTOS,freertos/event_groups}.h
"${CC:-cc}" -std=gnu11 -O1 -g -fsanitize=address,undefined -I"$out" -Itest/host/shim -Imain \
    test/host/test_wifi.c -o "$out/test"
"$out/test"
