#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cp -R heuge/models "$out/models"
mkdir "$out/models/probe"
echo '{"version":2,"input_bytes":1,"encoding":"uint8","output":"scalar"}' > "$out/models/probe/manifest.json"
cat > "$out/models/probe/model.lua" <<'LUA'
assert(not gpio and not tool and not io and not os and not heuge and not load)
if input == "ff" then while true do end end
if input == "fe" then return string.rep("a", 200000), 1 end
if input == "fd" then return 0/0, 1 end
return tonumber(input, 16) * 2, 0
LUA
bash heuge/build.sh "$out" "$out/models"
PYTHONPATH=experiments/heuge python3 test/host/test_heuge.py "$out/host"
PYTHONPATH=experiments/heuge python3 test/host/test_gateway.py "$out/host"
touch "$out/nvs.h"
cc -std=gnu11 -Wall -Wextra -Werror -fsanitize=address,undefined \
    -I"$out" -Itest/host/shim -Imain test/host/test_search_store.c -o "$out/test_store"
"$out/test_store"
PYTHONPATH=experiments/heuge python3 test/host/test_discover.py "$out/host"
