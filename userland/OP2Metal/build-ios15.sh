#!/usr/bin/env bash
# Branch ios15: build OP2Metal.bundle for iOS 15 (Xcode 13.4.1, iPhoneOS 15.5 SDK, minimum iOS 15.0) into
# out/op2metal-ios15. Same source as build.sh (main, iOS 12). tools/mkop2root15.py puts it into a zero-padded 1 MiB
# slot (as main's tools/rootfs_g5.py) so later builds are copied over it in place (tools/op2hfsw.py write).
set -euo pipefail
cd "$(dirname "$0")"
DEV="$HOME/xcode-13.4.1/Xcode.app/Contents/Developer"
SDK="$DEV/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS15.5.sdk"
CC="$DEV/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang"
O=../../out/op2metal-ios15/OP2Metal.bundle
rm -rf "$O"; mkdir -p "$O"
"$CC" -arch arm64 -isysroot "$SDK" -miphoneos-version-min=15.0 -bundle -fobjc-arc -Oz \
  -Wl,-dead_strip -fvisibility=hidden -I../op2mtl -Wall -Wno-deprecated-declarations \
  OP2Metal.m op2_metallib.c op2_msl.c op2_keyboard.m \
  -framework Foundation -framework Metal -framework QuartzCore -framework IOSurface -framework IOKit \
  -o "$O/OP2Metal"
cp Info.plist "$O/Info.plist"
cp OP2Metal.clients "$O/OP2Metal.clients"
strip -x "$O/OP2Metal"
codesign -s - --force "$O/OP2Metal"
ls -l "$O"
