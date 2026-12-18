#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
    -Itest/host/shim -Imain test/host/test_skills.c -o "$out/test_skills"
"$out/test_skills" spiffs_data/skills/*/SKILL.md
