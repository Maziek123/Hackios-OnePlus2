/*
 * The boot menu on the Mac: the same menu.c, with a picture in memory and scripted keys (2026-12-16).
 *   clang -fsanitize=address,undefined -I xnu/xnu-8020.140.41/iokit/Kernel/arm shim/menu_test.c shim/menu.c shim/menu_save.c -o /tmp/menu_test
 *   /tmp/menu_test OUTDIR     checks everything, writes the screens as OUTDIR/N.ppm (half size)
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "menu.h"
#include "menu_save.h"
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
static struct op2_saved card;		/* the pretended sector */
static int writes, write_error, read_error;
static int d_read(void *s) { if (read_error) return -1; memcpy(s, &card, 512); return 0; }
static int d_write(const void *s) { if (write_error) return write_error; writes++; memcpy(&card, s, 512); return 0; }
static uint32_t d_lba(void) { return 123456; }
static void d_log(const char *s) { (void)s; }
static const struct menu_disk disk = { d_read, d_write, d_lba, d_log };
static struct menu_result res;
static void wipe(void) { memset(&card, 0, sizeof card); writes = 0; write_error = read_error = 0; }
static void ios_up(void) { if (card.tries) { card.tries = 0; card.sum = saved_sum(&card); } }	/* the kernel's part */
static int has(const char *line, const char *word) { char a[700], b[100]; snprintf(a, sizeof a, " %s ", line); snprintf(b, sizeof b, " %s ", word); return strstr(a, b) != 0; }
static int keep;			/* 0: each run starts with an empty sector */
static int run(const char *base, const char *keys, unsigned wait)
{
	struct menu_io io = { fb, STRIDE, show, key, ms };
	script = keys; shows = 0;
	for (int i = 0; i < STRIDE * MENU_H; i++) fb[i] = 0xdeadbeef;
	if (!keep) wipe();
	int r = menu_session(&io, &disk, base, out, wait, &res);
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
	if (!setjmp(cut)) { menu_session(&io, &disk, base, out, 10, &res); }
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
	/* up from the first row: Recovery opens its list, then TWRP is the first item */
	assert(run(B, "uoo", 10) == MENU_RECOVERY);
	/* the LK2ND items: fastboot, EDL, reboot, power off; Back returns to row 4 on the main page */
	assert(run(B, "uodo", 10) == MENU_FASTBOOT);
	assert(run(B, "uoddo", 10) == MENU_EDL);
	assert(run(B, "uodddo", 10) == MENU_REBOOT);
	assert(run(B, "uoddddo", 10) == MENU_SHUTDOWN);
	assert(run(B, "uouooo", 10) == MENU_RECOVERY);
	/* letting the menu time out inside the list still starts iOS with the usual line */
	assert(run(B, "uod.", 10) == MENU_START && !strcmp(out, B));
	/* options: cores 3 -> 4, Wi-Fi off, back, start */
	assert(run(B, "ddoododddddoo", 10) == MENU_START);
	assert(!strcmp(out, "-v debug=0x8 serial=3 cpus=4 keepsyms=1 op2_deadline=480 rd=emmcroot0 metal=3 op2nudge=0 gpu_wc=6 op2remote=1 op2caport=1 wifi=0 op2save=123456"));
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
	/* ---- saving ---- */
	keep = 1; wipe();
	assert(sizeof(struct op2_saved) == 512);
	run(B, "", 10); assert(writes == 0 && res.saved == 0 && !strcmp(out, B));			/* untouched: nothing is ever written */
	run(B, "uoo", 10); assert(writes == 0);
	run(B, "ddododddddoo", 10); assert(writes == 1 && res.saved == 1 && has(out, "wifi=0") && has(out, "op2save=123456"));
	assert(saved_valid(&card) && !strcmp(card.words, "wifi=0") && card.tries == 1);
	ios_up(); assert(saved_valid(&card) && card.tries == 0);
	run(B, "", 10); assert(has(out, "wifi=0") && !res.original && card.tries == 1);			/* the next start, nothing pressed */
	run(B, "", 10); assert(!strcmp(out, B) && res.original && card.tries == 1 && !strcmp(card.words, "wifi=0"));	/* it hung: original, record kept */
	run(B, "", 10); assert(!strcmp(out, B));
	run(B, "uoo", 10); assert(has(out, "wifi=0") && card.tries == 2);				/* chosen by hand: tried again */
	ios_up(); run(B, "", 10); assert(has(out, "wifi=0")); ios_up();
	writes = 0; run(B, "do", 10); assert(!strcmp(out, B) && writes == 0 && !strcmp(card.words, "wifi=0"));	/* original once */
	run(B, "ddododddddoo", 10); assert(!strcmp(out, B) && writes == 1 && !card.words[0] && saved_valid(&card));	/* switched back: empty record */
	run(B, "", 10); assert(writes == 1);								/* and no write after that */
	run(B, "ddoodo" "dddddo" "uoo", 10); assert(card.tries == 0 && !strcmp(card.words, "cpus=4 wifi=0"));
	wipe(); run(B, "ddoo" "uo" "uoo", 10); assert(run(B, "uoo", 10) == MENU_RECOVERY);		/* recovery keeps changes, not a start */
	assert(!strcmp(card.words, "cpus=4") && card.tries == 0);
	/* the failure notice goes away when the settings are changed */
	wipe(); saved_fill(&card, "cpus=4", 1); run(B, "do" "do" "dddddo" "o", 10); assert(!res.original && has(out, "wifi=0") && has(out, "cpus=4") && card.tries == 1);
	/* a write that fails: the choice still counts this once, the kernel is not told of a record */
	wipe(); write_error = -8; run(B, "ddododddddoo", 10); assert(has(out, "wifi=0") && res.saved == 18 && !strstr(out, "op2save"));
	wipe(); saved_fill(&card, "wifi=0", 0); read_error = 1; run(B, "", 10); assert(!strcmp(out, B));
	/* a damaged record counts as none, whichever bit it is */
	for (int b = 0; b < 4096; b++) { wipe(); saved_fill(&card, "wifi=0 cpus=2", 0); ((uint8_t *)&card)[b / 8] ^= 1 << b % 8; assert(!saved_valid(&card)); }
	wipe(); memset(&card, 'x', 512); run(B, "", 10); assert(!strcmp(out, B));
	/* boot-args saved from the Mac stay when an option is changed; unsafe ones never reach the kernel */
	wipe(); saved_fill(&card, "gpu_wc=2 -x foo=1 op2_therm=0 op2_thot=90 op2_deadline=480k emmcroot=boot rd=md0 op2menu=0 op2_cpuboost=1 debug=0x144", 0);
	run(B, "ddododddddoo", 10);
	assert(has(out, "gpu_wc=2") && has(out, "-x") && has(out, "foo=1") && has(out, "debug=0x144") && has(out, "wifi=0") && has(out, "op2_deadline=480") && has(out, "rd=emmcroot0"));
	assert(!strstr(out, "therm") && !strstr(out, "thot") && !strstr(out, "boost") && !strstr(out, "md0") && !strstr(out, "op2menu") && !strstr(out, "emmcroot=boot"));
	assert(has(card.words, "gpu_wc=2") && has(card.words, "-x") && has(card.words, "foo=1") && has(card.words, "wifi=0") && !strstr(card.words, "therm"));
	const char *bad[] = { "0", "", "-1", "299", "901", "0x1e0", "0480", "99999", "480 480" "0", "4e2" };
	for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++) { char w[64]; snprintf(w, sizeof w, "op2_deadline=%s", bad[i]); strcpy(t, B); saved_apply(t, MENU_LINE, w); assert(has(t, "op2_deadline=480")); }
	strcpy(t, B); assert(saved_apply(t, MENU_LINE, "op2_deadline") == 1 && saved_apply(t, MENU_LINE, "op2_deadline=900") == 0 && has(t, "op2_deadline=900"));
	/* a full record of long words: no overflow, the deadline stays */
	{ char w[SAVED_WORDS] = ""; for (int i = 0; i < 60; i++) { char x2[16]; snprintf(x2, sizeof x2, "k%02d=abc ", i); strncat(w, x2, sizeof w - strlen(w) - 1); }
	  wipe(); saved_fill(&card, w, 0); run(B, "ddododddddoo", 10); assert(strlen(out) < MENU_LINE && has(out, "op2_deadline=480") && saved_valid(&card)); }
	/* random sessions with random starts that fail: always ends, always a good deadline, always a valid or empty record */
	wipe();
	for (int i = 0; i < 250; i++) {
		char q[60]; int n = rand() % 59; for (int k = 0; k < n; k++) q[k] = "uddo."[rand() % 5]; q[n] = 0;
		write_error = rand() % 9 == 0 ? -4 : 0;
		run(B, q, 10); unsigned d = line_num(out, "op2_deadline", 0); assert(d == 300 || d == 480 || d == 900);
		assert(saved_valid(&card) || !card.magic[0]);
		if (rand() % 3) ios_up();
	}
	keep = 0;
	wipe();
	if (c > 1) { shot(v[1], 1, B, ""); shot(v[1], 2, B, "d."); shot(v[1], 3, B, "ddo."); shot(v[1], 4, B, "ddodo.");
		wipe(); shot(v[1], 5, B, "uo."); shot(v[1], 7, B, "uod.");
		wipe(); saved_fill(&card, "wifi=0", 1); shot(v[1], 6, B, "."); }
	puts("menu_test OK");
	return 0;
}
