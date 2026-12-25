#!/usr/bin/env bash
# Build libop2video.dylib (software H.264 + HEVC VideoToolbox decoder) against FFmpeg in out/ffmpeg/ios.
#   bash userland/op2video/build-ffmpeg.sh first (FFmpeg 6.1.2, H.264 + HEVC decoders only, LGPL)
# iOS 15: the kernel inserts it into the processes that decode (op2_dyld_insert); iOS 12 loaded libop2h264.dylib
# from OP2NullAudio (same source; the old name is still built for that).
set -euo pipefail
cd "$(dirname "$0")"; source ../../tools/env.sh
F=../../out/ffmpeg/ios
O=../../out/op2video; mkdir -p "$O"
for name in libop2video libop2h264; do
  /usr/bin/clang -arch arm64 -isysroot "$IPHONEOS_SDK" -miphoneos-version-min=12.0 -Os -Wall -dynamiclib -Wl,-dead_strip -Wl,-no_function_starts -Wl,-exported_symbol,_op2_h264_register -Wl,-exported_symbol,_op2_video_log \
    -I"$F/include" -install_name /usr/local/lib/$name.dylib \
    -framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox -framework IOKit \
    -framework ImageIO -framework CoreGraphics -framework Foundation -o "$O/$name.dylib" OP2H264Decoder.c op2imgtrace.c op2selftest.c op2heictest.c op2ringerhook.m op2torchhook.m "$F/lib/libavcodec.a" "$F/lib/libavutil.a"
  strip -x "$O/$name.dylib" 2>/dev/null   # local symbols out: it is rewritten in place on the phone
  codesign -s - --force "$O/$name.dylib"
done
ls -l "$O"/*.dylib
