#!/usr/bin/env bash
set -euo pipefail
if [ -d /Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk ]; then
  export SDKROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk
fi
make clean >/dev/null 2>&1 || true
make test
