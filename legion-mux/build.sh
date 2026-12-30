#!/bin/bash
# Copyright 2026 KSLengYu
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
R="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$R/.." && pwd)"
DIST="$ROOT/dist"
SDK="$(xcrun --show-sdk-path)"
mkdir -p "$DIST"
xcrun clang -arch x86_64 -isysroot "$SDK" -O2 -Wall -Wextra -Werror \
  -I"$ROOT/mux-core" \
  "$R/legion-mux.c" \
  -framework CoreFoundation -framework CoreGraphics -framework IOKit \
  -o "$DIST/legion-mux"
xcrun clang -O2 -Wall -Wextra -Werror \
  -I"$ROOT/mux-core" \
  "$ROOT/mux-core/test_mux_fsm.c" \
  -o "$DIST/test_mux_fsm"
"$DIST/test_mux_fsm"
echo "built $DIST/legion-mux ($(shasum -a 256 "$DIST/legion-mux" | cut -c1-12))"
