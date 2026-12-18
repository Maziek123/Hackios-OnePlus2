/* Runs the kernel's sound code (bsd/dev/op2_snd_core.h) against a pretend ADSP that checks every message. */
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../xnu/xnu-8020.140.41/bsd/dev/op2_snd_core.h"
#define F 0x2000
static _Alignas(64) uint8_t ch[40], fifo[2 * F], mem[SND_MAP];
static struct op2_snd S; static struct op2_ring R; static int quiet;
/* the pretend ADSP */
static uint32_t atail, ahead, q[64], qn, plays, fail_op, mute_op, silent; static int ready_in = 3; static int st_clk, st_i2s, st_afe, st_asm, st_adm, st_route, st_fmt, st_run, now, opened; static int16_t rec[48000 * 8]; static uint32_t recn;
static uint32_t rd32(uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void answer(uint32_t svc, uint32_t sp, uint32_t dp, uint32_t tok, uint32_t op, const uint32_t *pl, int n) {
	int x = rand() % 4 != 0;   /* mostly the real ADSP's 6-word header */
	uint32_t w[32] = { 20 + (n + x) * 4, 0, 0, 0, 0, 0x100 | (5 + x) << 4 | (20 + (n + x) * 4) << 16, svc | 4 << 8 | sp << 16, svc | 5 << 8 | dp << 16, tok, op, 0x4000101 }; memcpy(w + 10 + x, pl, n * 4); n += x;
	uint32_t t = rd32(ch + 32); assert(((F - 1) - ((ahead - t) & (F - 1))) >= 40u + n * 4);
	for (int i = 0; i < 10 + n; i++) { wr32(fifo + F + ahead, w[i]); ahead = (ahead + 4) & (F - 1); } wr32(ch + 36, ahead); }
static void adsp(void) {
	if (rd32(ch) == 1 && rd32(ch + 20) == 1) wr32(ch + 20, 2);
	if (rd32(ch) != 2 || silent) return;
	if (!opened) { opened = 1; assert(ch[4] && ch[5] && ch[6]); }
	for (;;) {
		uint32_t h = rd32(ch + 16), have = (h - atail) & (F - 1); if (!have) break;
		uint32_t m[64], len = rd32(fifo + atail); assert(have >= 20 + len && len <= 84 && len % 4 == 0);
		for (uint32_t i = 0; i < len / 4; i++) m[i] = rd32(fifo + ((atail + 20 + i * 4) & (F - 1)));
		atail = (atail + 20 + len) & (F - 1); wr32(ch + 12, atail);
		assert(m[0] == (0x250 | len << 16) && ((m[1] >> 8) & 255) == 5 && ((m[2] >> 8) & 255) == 4 && (m[1] & 255) == (m[2] & 255));
		uint32_t svc = m[1] & 255, sp = m[1] >> 16, dp = m[2] >> 16, op = m[4], *p = m + 5, n = len / 4 - 5, r[2] = { op, 0 };
		if (op == mute_op) continue;
		if (op == fail_op) { r[1] = 3; answer(svc, dp, sp, m[3], 0x110e8, r, 2); continue; }
		switch (op) {
		case 0x1290c: assert(svc == 3 && n == 0); r[0] = ready_in ? (ready_in--, 0) : 1; answer(3, 0, 0, 0, 0x1290d, r, 1); continue;
		case 0x10d92: assert(svc == 7 && n == 5 && p[0] == 0x10003 && p[2] == 0xdf400000 && p[4] == SND_MAP); r[0] = 0x1234; answer(7, 0, 0, m[3], 0x10d93, r, 1); continue;
		case 0x100ef: assert(svc == 4 && n == 12 && p[0] == (0x1006 | 32 << 16) && p[4] == 0x1020c && p[6] == 20);
			if (p[5] == 0x10238) { assert(p[7] == 1 && (p[8] == 1536000 || p[8] == 0) && p[10] == 1 && p[11] == 1); st_clk = p[8] != 0; if (!st_clk) assert(!st_afe); }
			else { assert(p[5] == 0x1020d && st_clk && p[8] == 0x10010 && p[9] == 0x10001 && p[10] == 48000 && p[11] == 0); st_i2s = 1; } break;
		case 0x100e5: assert(st_i2s && !st_afe && n == 1 && p[0] == 0x1006); st_afe = 1; break;
		case 0x100e6: assert(st_afe && !st_asm && n == 1); st_afe = 0; break;
		case 0x10db3: assert(svc == 7 && sp == 0x101 && n == 4 && !st_asm && p[1] == 16 << 16 && p[2] == 0x10c68 && p[3] == 0x10da5); st_asm = 1; break;
		case 0x10326: assert(svc == 8 && sp == 0x1006 && n == 7 && p[0] == 1 << 16 && p[1] == 0xffff1006 && p[3] == (2 | 16 << 16) && p[4] == 48000 && !st_adm); st_adm = 1; r[0] = 0; r[1] = 5; answer(8, dp, sp, m[3], 0x10329, r, 2); continue;
		case 0x10327: assert(dp == 5 && st_adm); st_adm = st_route = 0; break;
		case 0x10325: assert(n == 4 && p[0] == 0 && p[1] == 1 && p[2] == 0x10001 && p[3] == 5 && st_adm && st_asm); st_route = 1; break;
		case 0x10d98: assert(n == 6 && p[0] == 20 && p[1] == (2 | 16 << 16) && p[2] == 48000 && p[4] == 0x201); st_fmt = 1; break;
		case 0x10dab: assert(n == 8 && st_fmt && p[2] == 0x1234 && p[3] == SND_BYTES && (p[0] - 0xdf400000) % 4096 == 0 && m[3] == (p[0] - 0xdf400000) / 4096 && qn < SND_BUFS); q[qn++] = m[3]; continue;
		case 0x10daa: assert(st_route && qn == SND_BUFS); st_run = 1; break;
		case 0x10bcd: assert(st_asm); st_asm = st_run = st_fmt = 0; qn = 0; break;
		default: assert(!"unknown command"); }
		answer(svc, dp, sp, m[3], 0x110e8, r, 2);
	}
	static int due; if (!st_run) { due = now + 10; return; }
	while (now >= due && qn) { uint32_t i = q[0]; memmove(q, q + 1, --qn * 4);
		if (recn + SND_FRAMES <= sizeof rec / 2) for (unsigned k = 0; k < SND_FRAMES; k++) { int16_t v[2]; memcpy(v, mem + i * 4096 + k * 4, 4); assert(v[0] == v[1]); rec[recn++] = v[0]; }
		uint32_t r[4] = { 0xdf400000 + i * 4096, 0, 0x1234, 0 }; answer(7, 0x101, 0x101, i, 0x10d99, r, 4); plays++; due += 10; }
	if (now - due > 10) due = now; }
static int feed, feed_hz = 1000, feed_amp = 32767, feed_block = 1024; static double feed_t, feed_phase;
static void sl(uint32_t ms) { while (ms--) { now++; if (feed) { feed_t += 48; while (feed_t >= feed_block) { static int16_t b[2 * 4096]; for (int i = 0; i < feed_block; i++) { b[2 * i] = b[2 * i + 1] = (int16_t)lrint(feed_amp * sin(feed_phase)); feed_phase += 2 * M_PI * feed_hz / 48000; } R.block = feed_block; ring_write(&R, (uint8_t *)b, feed_block); feed_t -= feed_block; } } adsp(); } }
static void kick(void) {} static void lg(const char *w, uint32_t a, uint32_t b) { if (!quiet) printf("  log: %s %#x %#x\n", w, a, b); }
static void fill(int16_t *o) { ring_fill(&R, o); }
static void reset(void) { memset(&S, 0, sizeof S); memset(&R, 0, sizeof R); memset(ch, 0, 40); memset(fifo, 0, sizeof fifo); atail = ahead = qn = plays = fail_op = mute_op = silent = recn = 0; opened = st_clk = st_i2s = st_afe = st_asm = st_adm = st_route = st_fmt = st_run = feed = 0; feed_t = feed_phase = 0; wr32(ch + 20, 1);
	S.ch = ch; S.fifo = fifo; S.fifo_size = F; S.buf = mem; S.buf_pa = 0xdf400000; S.kick = kick; S.sleep_ms = sl; S.log = lg; S.fill = fill; }
static void runms(int ms) { for (int e = now + ms; now < e;) { assert(snd_pump(&S) == 0); sl(1 + rand() % 5); } }
static int peak(uint32_t a, uint32_t b) { int m = 0; for (uint32_t i = a; i < b; i++) if (abs(rec[i]) > m) m = abs(rec[i]); return m; }
static void boot(void) { reset(); assert(snd_open(&S) == 0 && snd_setup(&S) == 0); }
int main(void) {
	srand(7); boot(); assert(snd_start(&S) == 0);
	/* tone: soft start, right pitch, right level, silence after */
	ring_tone(&R, 2000); runms(2300); assert(peak(0, 2000) < 400); int p = peak(20000, 60000); printf("tone peak %d\n", p); assert(p > 2300 && p < 2700);
	int z = 0; for (uint32_t i = 48000; i < 96000; i++) z += rec[i - 1] < 0 && rec[i] >= 0; printf("tone pitch %d Hz\n", z); assert(z >= 347 && z <= 353);
	int step = 0; for (uint32_t i = 1; i < recn; i++) if (abs(rec[i] - rec[i - 1]) > step) step = abs(rec[i] - rec[i - 1]); printf("largest step %d\n", step); assert(step < 130);
	assert(peak(recn - 4800, recn) == 0);
	/* iOS sound at full scale with several block sizes: level limited, no gaps */
	int blocks[] = { 256, 512, 1024, 4096 };
	for (int k = 0; k < 4; k++) { snd_stop(&S); assert(!st_clk && !st_afe && !st_asm && !st_adm); R.flowing = false; R.rd = R.wr; assert(snd_start(&S) == 0); recn = 0; R.under = R.skipped = 0; feed = 1; feed_block = blocks[k]; R.block = blocks[k]; feed_t = 0; runms(4000); printf("block %d: peak %d, dry %u, skipped %u, held %u\n", blocks[k], peak(48000, recn), R.under, R.skipped, R.wr - R.rd); assert(R.under == 0 && R.skipped == 0 && peak(48000, recn) <= 8191 && peak(48000, recn) > 7000);
		/* a sine has no jumps: a gap or a swapped buffer would show */ int st = 0; for (uint32_t i = 48001; i < recn; i++) if (abs(rec[i] - rec[i - 1]) > st) st = abs(rec[i] - rec[i - 1]); assert(st < 1200); feed = 0; runms(300); assert(peak(recn - 480, recn) == 0); }
	/* bass is cut */ snd_stop(&S); assert(!snd_start(&S)); recn = 0; feed = 1; feed_hz = 60; feed_phase = 0; runms(2000); printf("60 Hz at full scale: peak %d\n", peak(40000, recn)); assert(peak(40000, recn) < 700); feed = 0; feed_hz = 1000;
	/* every command refused or unanswered: a clean stop, then it works again */
	quiet = 1; uint32_t ops[] = { 0x100ef, 0x100e5, 0x10db3, 0x10326, 0x10325, 0x10d98, 0x10daa };
	for (int mode = 0; mode < 2; mode++) for (int k = 0; k < 7; k++) { boot(); if (mode) mute_op = ops[k]; else fail_op = ops[k]; assert(snd_start(&S) == k + 1 + (k > 0) + (k > 5) || k == 0); fail_op = mute_op = 0; assert(!S.running && !S.asm_on && !S.afe_on); if (!mode) { assert(snd_start(&S) == 0); runms(100); snd_stop(&S); } }
	boot(); mute_op = 0x10d92; reset(); mute_op = 0x10d92; assert(snd_open(&S) == 0 && snd_setup(&S) == 2);
	/* the ADSP crashes, or sends nonsense */
	boot(); assert(!snd_start(&S)); runms(50); wr32(ch + 20, 0); assert(snd_pump(&S) == 1 && S.dead); snd_stop(&S); assert(snd_start(&S) != 0);
	for (int t = 0; t < 20000; t++) { boot(); assert(!snd_start(&S)); for (int k = 0; k < 64; k++) fifo[F + rand() % F] = rand(); wr32(ch + 36, rand() % 3 ? (rand() & (F - 4)) : rand()); silent = 1; for (int i = 0; i < 40 && !snd_pump(&S); i++) { } }
	puts("all ok"); return 0; }
