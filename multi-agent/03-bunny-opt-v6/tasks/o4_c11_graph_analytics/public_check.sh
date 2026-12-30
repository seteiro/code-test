#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TMP_BIN="$(mktemp "${TMPDIR:-/tmp}/o4_c11_public_XXXXXX")"
trap 'rm -f "$TMP_BIN"' EXIT

if [ -d /Library/Developer/CommandLineTools/SDKs/MacOSX.sdk ]; then
    if [ -z "${SDKROOT:-}" ] || [[ "${SDKROOT}" == *MacOSX27* ]]; then
        export SDKROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk
    fi
fi

clang -O3 -std=c11 -Wall -Wextra -Werror=implicit-function-declaration \
    -I"$SCRIPT_DIR" \
    "$SCRIPT_DIR/public_test.c" "$SCRIPT_DIR/solution.c" \
    -pthread -lm -o "$TMP_BIN"

"$TMP_BIN"
