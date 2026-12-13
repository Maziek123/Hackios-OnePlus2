#!/usr/bin/env bash
# The identity both shader caches on the phone are keyed by (2026-12-13): op2mtl's translations and ir3's programs.
# It was the dylib's LC_UUID, so every new op2mtl.dylib began with empty caches: 1.5 s a pipeline on backboardd's
# render thread, about 25 s in all. Now it is a hash of what a cached shader depends on: the compiler's sources
# (src/compiler, src/freedreno, src/util), op2mtl.c between CACHE-ID-BEGIN and CACHE-ID-END, and the C compiler.
# tools/mesa-op2/cache-id-known.txt gives a hash the id of an earlier build that had the same compiler.
#
#   bash tools/mesa-cache-id.sh <mesa source folder>    -> <src>/src/freedreno/ir3/op2_cache_id.h
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SRC=$1
OUT=$SRC/src/freedreno/ir3/op2_cache_id.h
SUM=$( {
	(cd "$SRC/src" && find compiler freedreno util -type f ! -name 'op2mtl*' ! -name 'air_run*' ! -name op2_cache_id.h \
		! -name '*.orig' ! -name '*.rej' ! -name .DS_Store -print0 | LC_ALL=C sort -z | xargs -0 shasum -a 256)
	sed -n '/^\/\* CACHE-ID-BEGIN/,/^\/\* CACHE-ID-END/p' "$ROOT/userland/op2mtl/op2mtl.c"
	/usr/bin/clang --version | head -1
} | shasum -a 256 | cut -d' ' -f1)
[ "$(grep -c '^/\* CACHE-ID-BEGIN' "$ROOT/userland/op2mtl/op2mtl.c")" = "$(grep -c '^/\* CACHE-ID-END' "$ROOT/userland/op2mtl/op2mtl.c")" ] ||
	{ echo "mesa-cache-id.sh: op2mtl.c: CACHE-ID-BEGIN and -END do not match" >&2; exit 1; }
KNOWN=$(awk -v s="$SUM" '$1 == s { print $2; exit }' "$ROOT/tools/mesa-op2/cache-id-known.txt" 2>/dev/null || true)
ID=${KNOWN:-${SUM:0:32}}
[ ${#ID} = 32 ] || { echo "mesa-cache-id.sh: bad id '$ID'" >&2; exit 1; }
NEW="#define OP2_CACHE_ID { $(echo "$ID" | sed -E 's/(..)/0x\1, /g; s/, $//') }   /* sources $SUM */"
[ "$(cat "$OUT" 2>/dev/null)" = "$NEW" ] || echo "$NEW" > "$OUT"
echo "shader cache id: $ID (sources ${SUM:0:16}$([ -n "$KNOWN" ] && echo ", known: the caches of an earlier build go on"))"
