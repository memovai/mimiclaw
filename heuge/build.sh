#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
out=${1:-build/heuge}
mkdir -p "$out"
python3 heuge/pack.py "${2:-heuge/models}" "$out/heuge_models.inc"
crypto=(-lm)
if [[ $(uname) != Darwin ]]; then
    if [[ -n ${IDF_PATH:-} ]]; then
        tls="$IDF_PATH/components/mbedtls/mbedtls"
        echo '#define MBEDTLS_SHA256_C' > "$out/sha_config.h"
        crypto=(-lm -DHEUGE_MBEDTLS '-DMBEDTLS_CONFIG_FILE="sha_config.h"' -I"$tls/include"
                "$tls/library/sha256.c" "$tls/library/platform_util.c")
    else
        crypto=(-lm -lcrypto)
    fi
fi
"${CC:-cc}" -O2 -std=gnu11 -Icomponents/lua/lua -Imain/heuge -I"$out" \
    heuge/host.c main/heuge/heuge.c main/heuge/build.c main/heuge/search.c components/lua/lua/*.c "${crypto[@]}" -o "$out/host"
