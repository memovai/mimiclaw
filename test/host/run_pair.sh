#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
touch "$out"/{esp_http_server,bootloader_random,esp_random,esp_console}.h
"${CC:-cc}" -std=gnu11 -O1 -g -Wall -Werror -fsanitize=address,undefined \
    -I"$out" -Itest/host/shim -Imain test/host/test_pair.c -o "$out/test"
"$out/test"
