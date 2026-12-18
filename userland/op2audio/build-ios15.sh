#!/usr/bin/env bash
# Branch ios15: build OP2NullAudio.driver for iOS 15 (Xcode 13.4.1, iPhoneOS 15.5 SDK, minimum iOS 15.0) into
# out/op2audio-ios15. Same source as build.sh (main, iOS 12); tools/mkop2root15.py installs it into the root image.
set -euo pipefail
cd "$(dirname "$0")"
DEV="$HOME/xcode-13.4.1/Xcode.app/Contents/Developer"
SDK="$DEV/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS15.5.sdk"
O=../../out/op2audio-ios15/OP2NullAudio.driver
rm -rf "$O"; mkdir -p "$O"
"$DEV/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang" -arch arm64 -isysroot "$SDK" \
  -miphoneos-version-min=15.0 -O2 -Wall -Wextra -Iinclude -bundle -DOP2_IOS15 \
  -framework CoreFoundation -framework IOKit -o "$O/OP2NullAudio" OP2NullAudio.c
cp Info.plist "$O/Info.plist"
codesign -s - --force "$O/OP2NullAudio"
ls -l "$O"

# 2026-12-16: the bundle that starts Apple's VirtualAudio with the right model (virtualaudio/OP2VirtualAudio.c)
V=../../out/op2audio-ios15/VirtualAudio.plugin
rm -rf "$V"; mkdir -p "$V"
"$DEV/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang" -arch arm64 -isysroot "$SDK" \
  -miphoneos-version-min=15.0 -O2 -Wall -Wextra -bundle -fvisibility=hidden \
  -framework CoreFoundation -framework IOKit -o "$V/VirtualAudio" virtualaudio/OP2VirtualAudio.c
cp virtualaudio/Info.plist "$V/Info.plist"
codesign -s - --force "$V/VirtualAudio"
ls -l "$V"
