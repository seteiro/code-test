#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TMP_BIN="$(mktemp -t o3_public_test.XXXXXX)"
trap 'rm -f "$TMP_BIN"' EXIT

SDK_FLAGS=()
if [[ -z "${SDKROOT:-}" && -d "/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk" ]]; then
    SDK_FLAGS=(-isysroot /Library/Developer/CommandLineTools/SDKs/MacOSX.sdk)
fi

clang "${SDK_FLAGS[@]}" -O3 -std=c11 -Wall -Wextra -Werror=implicit-function-declaration \
    "$SCRIPT_DIR/solution.c" "$SCRIPT_DIR/public_test.c" \
    -pthread -lm -o "$TMP_BIN"

"$TMP_BIN"
