/*
 * The boot menu on the Mac: the same menu.c, with a picture in memory and scripted keys (2026-12-16).
 *   clang -fsanitize=address,undefined -I xnu/xnu-8020.140.41/iokit/Kernel/arm shim/menu_test.c shim/menu.c -o /tmp/menu_test
 *   /tmp/menu_test OUTDIR     checks everything, writes the screens as OUTDIR/N.ppm (half size)
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "menu.h"
#define STRIDE 1088
static uint32_t *fb;
static uint64_t now_ms;
static const char *script;
static unsigned shows;
static void show(void) { shows++; now_ms += 33; }
static uint64_t ms(void) { return now_ms; }
static int key(void)
{
	now_ms += 25;
	if (!*script) return KEY_NONE;
	char c = *script++;
	return c == 'u' ? KEY_UP : c == 'd' ? KEY_DOWN : c == 'o' ? KEY_OK : KEY_NONE;
}
static char out[MENU_LINE];
static int run(const char *base, const char *keys, unsigned wait)
{
	struct menu_io io = { fb, STRIDE, show, key, ms };
	script = keys; shows = 0;
	for (int i = 0; i < STRIDE * MENU_H; i++) fb[i] = 0xdeadbeef;
	int r = menu_run(&io, base, out, wait);
	for (int y = 0; y < MENU_H; y++) {
		for (int x = 0; x < MENU_W; x++) assert(fb[y * STRIDE + x] >> 24 == 0xff && fb[y * STRIDE + x] != 0xdeadbeef);
		for (int x = MENU_W; x < STRIDE; x++) assert(fb[y * STRIDE + x] == 0xdeadbeef);   /* nothing beside the picture */
	}
	return r;
}
/* the picture after the keys: a run that is cut off when the script ends */
#include <setjmp.h>
static jmp_buf cut;
static int key_cut(void) { if (!*script) longjmp(cut, 1); return key(); }
static void shot(const char *dir, int n, const char *base, const char *keys)
{
	static struct menu_io io;
	io = (struct menu_io){ fb, STRIDE, show, key_cut, ms };
	script = keys;
	if (!setjmp(cut)) { menu_run(&io, base, out, 10); }
	char p[300]; snprintf(p, sizeof p, "%s/%d.ppm", dir, n); FILE *f = fopen(p, "wb"); assert(f);
	fprintf(f, "P6\n%d %d\n255\n", MENU_W / 2, MENU_H / 2);
	for (int y = 0; y < MENU_H; y += 2) for (int x = 0; x < MENU_W; x += 2) for (int s = 16; s >= 0; s -= 8) {
		unsigned v = 0; for (int k = 0; k < 4; k++) v += fb[(y + (k >> 1)) * STRIDE + x + (k & 1)] >> s & 255;
		fputc((int)(v / 4), f); }
	fclose(f);
}
int main(int c, char **v)
{
	const char *B = "-v debug=0x8 serial=3 cpus=3 keepsyms=1 op2_deadline=480 rd=emmcroot0 metal=3 op2nudge=0 gpu_wc=6 op2remote=1 op2caport=1 wifi=12";
	char t[MENU_LINE], x[32];
	fb = malloc(STRIDE * MENU_H * 4);

	/* boot-args */
	strcpy(t, "a=1 wifi=12 nowifi=3 -v wifi2=4"); assert(line_get(t, "wifi", x, 32) && !strcmp(x, "12"));
	assert(line_get(t, "-v", x, 32) && !*x); assert(!line_get(t, "ifi", x, 32)); assert(!line_get(t, "wif", x, 32));
	assert(line_set(t, MENU_LINE, "wifi", "0") && !strcmp(t, "a=1 wifi=0 nowifi=3 -v wifi2=4"));
	assert(line_set(t, MENU_LINE, "wifi2", "12345") && !strcmp(t, "a=1 wifi=0 nowifi=3 -v wifi2=12345"));
	assert(line_set(t, MENU_LINE, "z", "9") && !strcmp(t, "a=1 wifi=0 nowifi=3 -v wifi2=12345 z=9"));
	assert(!line_set(t, (int)strlen(t) + 4, "y", "12") && line_set(t, (int)strlen(t) + 6, "y", "12"));
	t[0] = 0; assert(line_set(t, MENU_LINE, "q", "1") && !strcmp(t, "q=1")); assert(line_num(t, "q", 7) == 1 && line_num(t, "r", 7) == 7);

	/* nothing pressed: the image's own line, after 10 s */
	now_ms = 1000; assert(run(B, "", 10) == MENU_START && !strcmp(out, B)); assert(now_ms >= 11000 && now_ms < 11300);
	assert(run(B, "o", 10) == MENU_START && !strcmp(out, B));
	/* up from the first row: recovery */
	assert(run(B, "uo", 10) == MENU_RECOVERY);
	/* options: cores 3 -> 4, Wi-Fi off, back, start */
	assert(run(B, "ddoododddddoo", 10) == MENU_START);
	assert(!strcmp(out, "-v debug=0x8 serial=3 cpus=4 keepsyms=1 op2_deadline=480 rd=emmcroot0 metal=3 op2nudge=0 gpu_wc=6 op2remote=1 op2caport=1 wifi=0"));
	/* the same, then "original settings" */
	assert(run(B, "ddoododddddo" "do", 10) == MENU_START && !strcmp(out, B));
	/* the light is not in the line: on -> off adds it; the time limit goes 8 -> 15 -> 5 min */
	assert(run(B, "ddo" "dddo" "ddoo" "do" "o", 10) == MENU_START);
	assert(strstr(out, " op2light=0") && strstr(out, " op2_deadline=300 "));
	/* the menu ends by itself: 60 s after the last key, and never later than 300 s */
	now_ms = 0; assert(run(B, "d", 10) == MENU_START); assert(now_ms > 60000 && now_ms < 62000);
	static char many[40000]; memset(many, 'd', sizeof many - 1); now_ms = 0; assert(run(B, many, 10) == MENU_START); assert(now_ms >= 300000 && now_ms < 301000);
	/* random keys: no crash, the deadline always one of ours, the line never too long */
	srand(3);
	for (int i = 0; i < 150; i++) {
		char r[200]; int n = rand() % 199; for (int k = 0; k < n; k++) r[k] = "uddo."[rand() % 5]; r[n] = 0;
		run(B, r, 10); unsigned d = line_num(out, "op2_deadline", 0); assert(d == 300 || d == 480 || d == 900); assert(strlen(out) < 256);
		assert(strstr(out, "rd=emmcroot0") && !strstr(out, "op2_t"));
	}
	if (c > 1) { shot(v[1], 1, B, ""); shot(v[1], 2, B, "d."); shot(v[1], 3, B, "ddo."); shot(v[1], 4, B, "ddodo.");
		run(B, "", 0); shot(v[1], 5, B, "uo..."); }
	puts("menu_test OK");
	return 0;
}
