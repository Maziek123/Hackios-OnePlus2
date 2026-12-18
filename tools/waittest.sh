#!/usr/bin/env bash
# waittest (userland/OP2Metal/waittest.m): does OP2Metal keep its promises when commits do not wait for the GPU?
#   bash tools/waittest.sh host    on the Mac: the real OP2Metal.m over a pretend GPU (waittest_mock.c), then the thread checker
#   bash tools/waittest.sh phone   builds out/waittest/ for the phone: waittest, cleartest.metallib, OP2Metal new and old (2 MiB)
set -euo pipefail
R=$(cd "$(dirname "$0")/.." && pwd); U=$R/userland/OP2Metal; O=$R/out/waittest; mkdir -p "$O"
ML=$R/out/cleartest/cleartest.metallib
case "${1:-}" in
host)
	B=$O/host; rm -rf "$B"; mkdir -p "$B"
	# the pretend driver's path, every process served as with metal=3, and the one ARM-only sampler call left out
	sed -e "s|/usr/local/lib/op2mtl.dylib|$B/mock.dylib|" -e 's/int level = 1;/int level = 3;/' "$U/OP2Metal.m" > "$B/OP2Metal.m"
	cat > "$B/host.h" <<'H'
#include <mach/mach.h>
#ifndef ARM_THREAD_STATE64
#define ARM_THREAD_STATE64 x86_THREAD_STATE64
#define ARM_THREAD_STATE64_COUNT x86_THREAD_STATE64_COUNT
typedef struct { uint64_t __pc, __lr, __fp, pad[64]; } arm_thread_state64_t;
#endif
H
	for SAN in "" "-fsanitize=thread"; do
		C="clang -g -O1 $SAN -w -I$U -I$R/userland/op2mtl"
		$C -dynamiclib "$U/waittest_mock.c" -framework IOSurface -framework CoreFoundation -o "$B/mock.dylib"
		$C -include "$B/host.h" -bundle -fobjc-arc "$B/OP2Metal.m" "$U/op2_metallib.c" "$U/op2_msl.c" "$U/op2_keyboard.m" \
			-framework Foundation -framework Metal -framework QuartzCore -framework IOSurface -framework IOKit -o "$B/OP2Metal"
		$C -fobjc-arc "$U/waittest.m" -framework Foundation -framework Metal -framework IOSurface -framework QuartzCore -o "$B/waittest"
		for MODE in old new two; do
			N=$B/$MODE${SAN:+-tsan}.txt
			case $MODE in old) V="OP2METAL_WAIT=1";; new) V="A=1";; two) V="A=2";; esac
			[ $MODE = two ] && sed -i '' 's/gNoWait = 1;/gNoWait = 2;/' "$B/OP2Metal.m" && $C -include "$B/host.h" -bundle -fobjc-arc \
				"$B/OP2Metal.m" "$U/op2_metallib.c" "$U/op2_msl.c" "$U/op2_keyboard.m" -framework Foundation -framework Metal -framework QuartzCore \
				-framework IOSurface -framework IOKit -o "$B/OP2Metal"
			env $V OP2MTL_NOTRACE=1 "$B/waittest" "$B/OP2Metal" "$ML" > "$N" 2>&1 || true
			echo "== $MODE${SAN:+ (thread checker)}: $(tail -1 "$N"); races $(grep -c 'WARNING: ThreadSanitizer' "$N" || true)"
			grep -E '^(time|FAIL)' "$N" | head -12 || true
		done
		sed -i '' 's/gNoWait = 2;/gNoWait = 1;/' "$B/OP2Metal.m"
		for MODE in new two; do
			cmp <(grep '^result' "$B/old${SAN:+-tsan}.txt") <(grep '^result' "$B/$MODE${SAN:+-tsan}.txt") && echo "result lines: old = $MODE"
		done
		[ -n "$SAN" ] || env MOCK_EARLY=1 OP2MTL_NOTRACE=1 "$B/waittest" "$B/OP2Metal" "$ML" > "$B/early.txt" 2>&1 || true
	done
	# shaders that come as source (op2_msl.c), with the thread checker's build from above
	$C -fobjc-arc "$U/srctest.m" -framework Foundation -framework Metal -o "$B/srctest"
	OP2MTL_NOTRACE=1 "$B/srctest" "$B/OP2Metal" > "$B/srctest.txt" 2>&1 || true
	echo "== shaders as source: $(tail -1 "$B/srctest.txt"); races $(grep -c 'WARNING: ThreadSanitizer' "$B/srctest.txt" || true)"
	echo "== a driver that does not wait (must fail): $(tail -1 "$B/early.txt"), $(grep -c '^FAIL' "$B/early.txt") checks failed"
	;;
phone)
	DEV="$HOME/xcode-13.4.1/Xcode.app/Contents/Developer"
	SDK="$DEV/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS15.5.sdk"
	"$DEV/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang" -arch arm64 -isysroot "$SDK" -miphoneos-version-min=15.0 -O2 -Wall \
		-fobjc-arc "$U/waittest.m" -framework Foundation -framework Metal -framework IOSurface -o "$O/waittest"
	codesign -s - --force "$O/waittest" 2>/dev/null
	cp "$ML" "$O/cleartest.metallib"
	pad() { cp "$1" "$2"; truncate -s 2097152 "$2" 2>/dev/null || python3 -c "import sys;open(sys.argv[1],'r+b').truncate(2097152)" "$2"; chmod 755 "$2"; }
	pad "$R/out/op2metal-ios15/OP2Metal.bundle/OP2Metal" "$O/OP2Metal-new"
	pad "$R/kernel-backup/gpu-nowait-20261217/pre/OP2Metal.bundle/OP2Metal" "$O/OP2Metal-old"
	# the same driver over a copy of op2mtl.dylib in the test folder, to try a new one before it is installed
	T=$(mktemp -d); cp "$U"/*.[chm] "$T/"; sed -i '' 's|"/usr/local/lib/op2mtl.dylib"|"/private/var/tmp/op2/op2mtl-try.dylib"|' "$T/OP2Metal.m"
	"$DEV/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang" -arch arm64 -isysroot "$SDK" -miphoneos-version-min=15.0 -bundle -fobjc-arc \
		-Oz -Wl,-dead_strip -fvisibility=hidden -I"$R/userland/op2mtl" -w "$T/OP2Metal.m" "$T/op2_metallib.c" "$T/op2_msl.c" "$T/op2_keyboard.m" \
		-framework Foundation -framework Metal -framework QuartzCore -framework IOSurface -framework IOKit -o "$O/OP2Metal-try"
	rm -rf "$T"; codesign -s - --force "$O/OP2Metal-try" 2>/dev/null
	cp "$R/out/mesa-ios15/out/op2mtl.dylib" "$O/op2mtl-try.dylib"
	(cd "$O" && shasum -a 256 waittest cleartest.metallib OP2Metal-new OP2Metal-old OP2Metal-try op2mtl-try.dylib | tee SHA256)
	;;
*) echo "usage: $0 host|phone"; exit 2;;
esac
