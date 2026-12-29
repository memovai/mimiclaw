#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
json="${IDF_PATH:?Set IDF_PATH to ESP-IDF 5.5}/components/json/cJSON"
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
mkdir "$out/driver"
cat > "$out/driver/gpio.h" <<'MOCK'
#pragma once
#include "esp_err.h"
typedef int gpio_num_t;
enum { GPIO_NUM_MAX = 49, GPIO_MODE_INPUT_OUTPUT = 3 };
esp_err_t gpio_input_enable(int pin);
esp_err_t gpio_set_direction(int pin, int mode);
esp_err_t gpio_set_level(int pin, int level);
int gpio_get_level(int pin);
MOCK
lua=components/lua
core=()
for file in "$lua"/lua/*.c; do
    case ${file##*/} in
        lua.c|luac.c|linit.c|liolib.c|loslib.c|loadlib.c|ldblib.c|lcorolib.c|lutf8lib.c) continue ;;
    esac
    core+=("$file")
done
"${CC:-cc}" -std=gnu11 -O1 -g -fsanitize=address,undefined -Wno-deprecated-declarations \
    -DCONFIG_IDF_TARGET_ESP32S3 -I"$out" -Itest/host/shim -Imain -I"$json" -I"$lua/include" -I"$lua/lua" \
    test/host/test_gpio.c main/tools/{gpio_policy,tool_gpio,lua_mod_gpio}.c \
    "${core[@]}" "$json/cJSON.c" -lm -o "$out/test"
"$out/test"
