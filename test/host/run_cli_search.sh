#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
mkdir "$out/freertos"
touch "$out"/freertos/{FreeRTOS,task,semphr}.h
"${CC:-cc}" -std=c11 -O1 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
    -I"$out" -Itest/host/shim -Imain test/host/test_cli_search.c -o "$out/test"
"$out/test"
