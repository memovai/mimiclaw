#!/usr/bin/env bash
# Compile and run the host-side tests for firmware modules that have no
# hardware dependency. No ESP-IDF or board required.
set -euo pipefail
cd "$(dirname "$0")/../.."

CC=${CC:-cc}
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT

FLAGS="-std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined"

run() {
  local name=$1; shift
  echo "=== $name ==="
  $CC $FLAGS -Itest/host/shim -Imain/memory "$@" -o "$OUT/$name"
  "$OUT/$name"
  echo
}

run test_profile_store test/host/test_profile_store.c main/memory/profile_store.c
run test_memory_store  test/host/test_memory_store.c  main/memory/memory_store.c
run test_mem_level     test/host/test_mem_level.c     main/memory/mem_level.c main/memory/profile_store.c
run test_event_log     test/host/test_event_log.c     main/memory/event_log.c
run test_profile_bench -DMIMI_MEMORY_EXPERIMENTS experiments/memory-evidence/test_bench.c main/memory/profile_store.c
run test_selector -DMIMI_MEMORY_EXPERIMENTS experiments/memory-mechanism/test_selector.c main/memory/profile_store.c
run test_diagnostic test/host/test_diagnostic.c
