#!/usr/bin/env bash
# OpenGL ES bridge (Mesa st/mesa on fd4 + EAGLContext macro-context hooks) for SystemCheck.
# Builds into userland/op2gles/obj/op2gles.dylib without touching tools/mesa-ios15.sh or its patches.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
export PATH="$ROOT/out/mesa-host/tools/bin:$ROOT/out/mesa-host/venv/bin:$PATH"
XCODE="$HOME/xcode-13.4.1/Xcode.app/Contents/Developer"
SDK="$XCODE/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS15.5.sdk"
B="$ROOT/out/mesa-ios15/build"
M="$ROOT/out/mesa-ios15/mesa-25.0.7"
OBJ="$HERE/obj"
MKEAGL="/Users/admin/OP2-OC/hakios-xnu-kernel/userland/userland/mkeagl.py"
[ -f "$MKEAGL" ] || MKEAGL="$ROOT/reference/hakios-xnu-kernel/userland/userland/mkeagl.py"

mkdir -p "$OBJ"
EXTRA_LIBS=(
	"$B/src/compiler/glsl/libglsl.a"
	"$B/src/compiler/glsl/libglsl_util.a"
	"$B/src/compiler/glsl/glcpp/libglcpp.a"
	"$B/src/compiler/spirv/libvtn.a"
)
ninja -C "$B" src/mesa/libmesa.a src/mapi/shared-glapi/libglapi.a src/mapi/glapi/libglapi_bridge.a 	src/compiler/glsl/libglsl.a src/compiler/glsl/libglsl_util.a src/compiler/glsl/glcpp/libglcpp.a 	src/compiler/spirv/libvtn.a

nm -gU "$B/src/mapi/glapi/libglapi_bridge.a" | awk '$2=="T"{n=$3; sub(/^_/, "", n); if (n ~ /^gl/) print n}' | sort -u > "$OBJ/exported.txt"
python3 "$MKEAGL" "$HERE/eagl_slots_ios15.txt" "$M/src/mapi/glapi/registry/gl.xml" \
	"$OBJ/exported.txt" "$HERE/slots.c" > "$OBJ/eagl_gen.h"

cd "$B"
MFLAGS=()
while IFS= read -r line; do MFLAGS+=("$line"); done < <(python3 - <<'EOF'
import shlex
lines = open('build.ninja').read().splitlines()
for i, l in enumerate(lines):
    if l.startswith('build src/gallium/drivers/freedreno/op2mtl.dylib.p/') and 'op2mtl.c.o:' in l:
        for j in range(i, i + 6):
            if lines[j].startswith(' ARGS = '):
                for t in shlex.split(lines[j][7:]):
                    if t.startswith('-I') or t.startswith('-D'):
                        print(t)
                break
        break
EOF
)
LIBS=()
while IFS= read -r line; do LIBS+=("$line"); done < <(python3 - <<'EOF'
lines = open('build.ninja').read().splitlines()
for i, l in enumerate(lines):
    if l.startswith('build src/gallium/drivers/freedreno/op2mtl.dylib:'):
        for j in range(i, i + 6):
            if lines[j].startswith(' LINK_ARGS = '):
                for t in lines[j][12:].split():
                    if t.endswith('.a') or t in ('-lm', '-lz'):
                        print(t)
                break
        break
EOF
)

CC=(/usr/bin/clang -target arm64-apple-ios15.0 -isysroot "$SDK" -O2 -Wall -Wno-unused-variable -Wno-unused-but-set-variable -idirafter "$B/iokit-include")
"${CC[@]}" "${MFLAGS[@]}" -I"$HERE" -c "$HERE/op2gles.c" -o "$OBJ/op2gles.o"
"${CC[@]}" -I"$OBJ" -c "$HERE/slots.c" -o "$OBJ/slots.o"
"${CC[@]}" -fno-objc-arc -c "$HERE/eagl_bridge.m" -o "$OBJ/eagl_bridge.o"

/usr/bin/clang++ -target arm64-apple-ios15.0 -isysroot "$SDK" -stdlib=libc++ -dynamiclib \
	-Wl,-install_name,/usr/local/lib/op2gles.dylib -Wl,-dead_strip -Wl,-dead_strip_dylibs \
	-o "$OBJ/op2gles.dylib" \
	"$OBJ/op2gles.o" "$OBJ/slots.o" "$OBJ/eagl_bridge.o" \
	src/mesa/libmesa.a src/mapi/shared-glapi/libglapi.a src/mapi/glapi/libglapi_bridge.a \
	"${EXTRA_LIBS[@]}" "${LIBS[@]}" "${EXTRA_LIBS[@]}" "${LIBS[@]}" "${EXTRA_LIBS[@]}" \
	-lm -lz -lobjc -lc++ -framework Foundation -framework QuartzCore -framework CoreGraphics \
	-framework OpenGLES -framework CoreFoundation -framework IOKit

codesign -s - --force "$OBJ/op2gles.dylib"
ls -lh "$OBJ/op2gles.dylib"
echo "undefined non-system symbols:"
nm -u "$OBJ/op2gles.dylib" | head -20
