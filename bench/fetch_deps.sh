#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
THIRD_PARTY_DIR="$ROOT_DIR/bench/third_party"
YYJSON_VERSION="0.10.0"
RAPIDJSON_REF="24b5e7a8b27f42fa16b96fc70aade9106cf7102f"

mkdir -p "$THIRD_PARTY_DIR"

fetch_yyjson() {
    local dst="$THIRD_PARTY_DIR/yyjson"
    if [[ -f "$dst/yyjson.h" && -f "$dst/yyjson.c" ]]; then
        echo "[yyjson] already present in $dst"
        return 0
    fi
    echo "[yyjson] fetching v${YYJSON_VERSION}..."
    mkdir -p "$dst"
    local base_url="https://raw.githubusercontent.com/ibireme/yyjson/${YYJSON_VERSION}/src"
    curl -fsSL "${base_url}/yyjson.h" -o "$dst/yyjson.h"
    curl -fsSL "${base_url}/yyjson.c" -o "$dst/yyjson.c"
    echo "[yyjson] saved yyjson.h and yyjson.c to $dst"
}

fetch_rapidjson() {
    local dst="$THIRD_PARTY_DIR/rapidjson"
    if [[ -f "$dst/include/rapidjson/document.h" ]]; then
        echo "[rapidjson] already present in $dst"
        return 0
    fi
    echo "[rapidjson] fetching headers (${RAPIDJSON_REF:0:8})..."
    local tmp_tar="$THIRD_PARTY_DIR/rapidjson.tar.gz"
    mkdir -p "$dst/include"
    curl -fsSL "https://github.com/Tencent/rapidjson/archive/${RAPIDJSON_REF}.tar.gz" -o "$tmp_tar"
    tar -xzf "$tmp_tar" -C "$dst/include" --strip-components=2 "rapidjson-${RAPIDJSON_REF}/include/rapidjson"
    rm -f "$tmp_tar"
    echo "[rapidjson] saved headers to $dst/include/rapidjson"
}

fetch_yyjson
fetch_rapidjson

echo ""
echo "Summary of detected libraries:"
[[ -f "$THIRD_PARTY_DIR/yyjson/yyjson.h" ]] && echo "  - yyjson:        OK (vendored v${YYJSON_VERSION})" || echo "  - yyjson:        MISSING"
[[ -f "$THIRD_PARTY_DIR/rapidjson/include/rapidjson/document.h" ]] && echo "  - rapidjson:     OK (vendored ${RAPIDJSON_REF:0:8})" || echo "  - rapidjson:     MISSING"
pkg-config --exists simdjson 2>/dev/null && echo "  - simdjson:      OK ($(pkg-config --modversion simdjson))" || echo "  - simdjson:      not found via pkg-config"
pkg-config --exists libcjson 2>/dev/null && echo "  - cJSON:         OK ($(pkg-config --modversion libcjson))" || echo "  - cJSON:         not found via pkg-config"
pkg-config --exists nlohmann_json 2>/dev/null && echo "  - nlohmann_json: OK ($(pkg-config --modversion nlohmann_json))" || echo "  - nlohmann_json: not found via pkg-config"
