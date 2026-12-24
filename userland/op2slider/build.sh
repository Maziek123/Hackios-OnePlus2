#!/usr/bin/env bash
# Build the alert-slider Focus daemon into out/op2slider/op2sliderd. Nothing written to the phone here.
set -euo pipefail
cd "$(dirname "$0")/../.."
source tools/env.sh
op2_require_xcode
CC="$XCODE_ROOT/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang"
O=out/op2slider
mkdir -p "$O"
"$CC" -arch arm64 -isysroot "$IPHONEOS_SDK" -miphoneos-version-min=12.0 -O2 -Wall -Wextra -fobjc-arc \
  -framework Foundation -framework CoreFoundation \
  -weak_framework UIKit -weak_framework QuartzCore \
  -o "$O/op2sliderd" userland/op2slider/OP2SliderFocus.m
strip -x "$O/op2sliderd"
codesign -s - -i com.op2.sliderd --entitlements userland/op2slider/op2sliderd.ent.plist --force "$O/op2sliderd"
codesign -d --entitlements :- "$O/op2sliderd" 2>/dev/null | head -5
ls -l "$O/op2sliderd"
