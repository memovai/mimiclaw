#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
touch "$out"/{mimi_config,esp_http_client,esp_crt_bundle,esp_heap_caps,nvs,esp_timer}.h
if [[ -n ${IDF_PATH:-} ]]; then
    json="$IDF_PATH/components/json/cJSON"
    flags=(-I"$json" "$json/cJSON.c")
else
    pkg_flags=$(pkg-config --cflags --libs libcjson)
    read -ra flags <<< "$pkg_flags"
fi
"${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
    -I"$out" -Itest/host/shim -Imain test/host/test_web_search.c "${flags[@]}" -lm -o "$out/test"
"$out/test"
