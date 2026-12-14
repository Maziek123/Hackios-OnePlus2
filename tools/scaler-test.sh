#!/usr/bin/env bash
# Run the scaler stand-in's copy code (OP2Scaler.cpp, between its begin/end marks) on the Mac: tiles of a picture must
# land in their own place, areas outside a surface must be refused, plain scaling must work as before.
set -euo pipefail
cd "$(dirname "$0")/.."
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
{ echo '#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>'
sed -n '/-- begin: built on the Mac/,/-- end --/p' xnu/xnu-8020.140.41/iokit/Kernel/arm/OP2Scaler.cpp
cat <<'C'
static int bad; static void ok(const char *n, bool v) { printf("%s %s\n", v ? "PASS" : "FAIL", n); bad |= !v; }
int main() {
	const uint32_t N = 2592, BPR = 12288, T = 512;
	uint8_t *pic = (uint8_t *)calloc(1, BPR * (size_t)N + 64);
	memset(pic + BPR * (size_t)N, 0xa5, 64);
	uint32_t *tile = (uint32_t *)malloc(T * T * 4);
	for (uint32_t ty = 0; ty < N; ty += T) for (uint32_t tx = 0; tx < N; tx += T) {
		for (uint32_t y = 0; y < T; y++) for (uint32_t x = 0; x < T; x++) tile[y * T + x] = (tx + x) << 16 | (ty + y);
		op2_sc_area s = { 0, 0, N - tx < T ? N - tx : T, N - ty < T ? N - ty : T }, d = { tx, ty, s.w, s.h };
		if (!op2_sc_area_ok(&s, T, T) || !op2_sc_area_ok(&d, N, N)) { ok("tile area", false); return 1; }
		op2_sc_blit((uint8_t *)tile, T * 4, s, pic, BPR, d);
	}
	bool good = true;
	for (uint32_t y = 0; y < N; y++) for (uint32_t x = 0; x < N; x++)
		good &= ((uint32_t *)(void *)(pic + (size_t)y * BPR))[x] == (x << 16 | y);
	ok("36 tiles make the 2592x2592 picture", good);
	good = true;
	for (uint32_t y = 0; y < N; y++) for (uint32_t x = N * 4; x < BPR; x++) good &= pic[(size_t)y * BPR + x] == 0;
	for (int i = 0; i < 64; i++) good &= pic[BPR * (size_t)N + i] == 0xa5;
	ok("nothing written outside the picture", good);
	op2_sc_area z = { 0, 0, 0, 0 };
	ok("no area = the whole surface", op2_sc_area_ok(&z, 1080, 1920) && z.w == 1080 && z.h == 1920);
	op2_sc_area b[] = { { 2560, 0, 33, 1 }, { 2592, 0, 1, 1 }, { 0, 0, 2593, 1 }, { 0xffffffff, 0, 2, 1 }, { 1, 0, 0xffffffff, 1 }, { 5, 5, 0, 4 } };
	good = true; for (auto &a : b) good &= !op2_sc_area_ok(&a, N, N);
	ok("areas outside are refused", good);
	uint32_t *s = (uint32_t *)malloc(1088 * 4 * 1920), *d = (uint32_t *)calloc(816 * 4, 1440); good = true;
	for (uint32_t y = 0; y < 1920; y++) for (uint32_t x = 0; x < 1080; x++) s[y * 1088 + x] = x << 16 | y;
	op2_sc_blit((uint8_t *)s, 1088 * 4, { 0, 0, 1080, 1920 }, (uint8_t *)d, 816 * 4, { 0, 0, 810, 1440 });
	for (uint32_t y = 0; y < 1440; y++) for (uint32_t x = 0; x < 810; x++) {
		uint32_t v = d[y * 816 + x]; good &= abs((int)(v >> 16) - (int)(x * 4 / 3)) <= 1 && (v & 0xffff) == y * 4 / 3; }
	ok("1080x1920 -> 810x1440 as before", good);
	return bad;
}
C
} > "$T/t.cpp"
clang++ -std=c++14 -O1 -g -Wall -fsanitize=address,undefined -o "$T/t" "$T/t.cpp" && "$T/t"
