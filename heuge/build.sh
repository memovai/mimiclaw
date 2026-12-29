#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
out=${1:-build/heuge}
mkdir -p "$out"
python3 heuge/pack.py "${2:-heuge/models}" "$out/heuge_models.inc"
"${CC:-cc}" -O2 -std=gnu11 -Icomponents/lua/lua -Imain/heuge -I"$out" \
    heuge/host.c main/heuge/heuge.c components/lua/lua/*.c -lm -o "$out/host"
