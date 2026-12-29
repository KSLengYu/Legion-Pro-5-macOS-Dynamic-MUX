#!/bin/bash
# Copyright 2026 KSLengYu
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
R="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$R/.." && pwd)"
APP="$ROOT/dist/LegionMuxMenu.app"
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
xcrun clang -arch x86_64 -mmacosx-version-min=15.0 -O2 -fobjc-arc \
  -Wall -Wextra -Werror \
  "$R/LegionMuxMenu.m" \
  -framework Cocoa -framework IOKit -framework CoreGraphics -framework UniformTypeIdentifiers \
  -o "$APP/Contents/MacOS/LegionMuxMenu"
cp "$R/Info.plist" "$APP/Contents/Info.plist"
cp "$R/assets/AppIcon.icns" "$APP/Contents/Resources/AppIcon.icns"
cp "$R/assets/"tray*Template*.png "$APP/Contents/Resources/"
codesign -s - -f --deep "$APP" >/dev/null
BIN="$APP/Contents/MacOS/LegionMuxMenu"
echo "LegionMuxMenu $(shasum -a 256 "$BIN" | cut -c1-12) $(stat -f %z "$BIN") B -> $APP"
