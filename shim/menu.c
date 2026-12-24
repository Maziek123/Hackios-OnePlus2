#include "menu.h"
#include "menu_font.h"
#include "apple_logo.h"

#define BG		0xff000000u
#define CARD		0xff1c1c1eu
#define GREEN		0xff55cc6eu	/* the hackios logo's */
#define INK		0xff06210cu	/* text on green */
#define INK2		0xff123f1cu
#define WHITE		0xffffffffu
#define GREY		0xff9a9aa0u
#define DIM		0xff3a3a3cu

#define CARD_X		60
#define CARD_W		(MENU_W - 2 * CARD_X)
#define RADIUS		36

#define IDLE_S		60	/* after a key press: starts by itself when nothing is pressed for this long */
#define TOTAL_S		300	/* however often a key is pressed: the menu never holds the phone longer */

static const struct menu_io *io;
static uint8_t corner[RADIUS][RADIUS];	/* 0..16: how much of the pixel is inside the quarter circle */

/* ---- text helpers ---- */

static int len(const char *s)
{
	int n = 0;
	while (s[n])
		n++;
	return n;
}

static int same(const char *a, const char *b)
{
	while (*a && *a == *b)
		a++, b++;
	return *a == *b;
}

static int put(char *dst, int at, int max, const char *s)
{
	while (*s && at < max - 1)
		dst[at++] = *s++;
	dst[at] = 0;
	return at;
}

int put_num(char *dst, int at, int max, unsigned v)
{
	char t[12];
	int n = sizeof(t) - 1;
	t[n] = 0;
	do {
		t[--n] = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	return put(dst, at, max, t + n);
}

/* ---- boot-args: words separated by spaces, "key=value" or "key"; the kernel takes the first match ---- */

static int line_find(const char *line, const char *key, int *val, int *end)
{
	int k = len(key);
	for (int i = 0; line[i];) {
		while (line[i] == ' ')
			i++;
		int s = i;
		while (line[i] && line[i] != ' ')
			i++;
		int j = 0;
		while (j < k && s + j < i && line[s + j] == key[j])
			j++;
		if (j == k && k > 0 && s < i && (s + k == i || line[s + k] == '=')) {
			*val = s + k < i ? s + k + 1 : i;
			*end = i;
			return s;
		}
	}
	return -1;
}

int line_get(const char *line, const char *key, char *val, int max)
{
	int v, e;
	if (line_find(line, key, &v, &e) < 0)
		return 0;
	int n = 0;
	while (v < e && n < max - 1)
		val[n++] = line[v++];
	val[n] = 0;
	return 1;
}

unsigned line_num(const char *line, const char *key, unsigned dflt)
{
	char v[16];
	unsigned n = 0;
	if (!line_get(line, key, v, sizeof(v)) || v[0] < '0' || v[0] > '9')
		return dflt;
	for (int i = 0; v[i] >= '0' && v[i] <= '9' && n < 100000000; i++)
		n = n * 10 + (unsigned)(v[i] - '0');
	return n;
}

int line_set(char *line, int max, const char *key, const char *val)
{
	int v, e, n = len(line), s = line_find(line, key, &v, &e);
	int word = len(key) + 1 + len(val);
	int old = s < 0 ? 0 : e - s, gap = s < 0 && n > 0;
	if (n - old + word + gap > max - 1)
		return 0;
	if (s < 0) {
		n = put(line, n, max, gap ? " " : "");
		n = put(line, n, max, key);
		n = put(line, n, max, "=");
		put(line, n, max, val);
		return 1;
	}
	int shift = word - old;
	if (shift > 0) {
		for (int i = n; i >= e; i--)
			line[i + shift] = line[i];
	} else if (shift < 0) {
		for (int i = e; i <= n; i++)
			line[i + shift] = line[i];
	}
	for (int i = 0; key[i]; i++)
		line[s++] = key[i];
	line[s++] = '=';
	for (int i = 0; val[i]; i++)
		line[s++] = val[i];
	return 1;
}

/* ---- the options: only boot-args that have been used on the phone; never the heat limits ---- */

struct option {
	const char *name, *note, *key;
	const char *absent;		/* the value the kernel uses when the key is not in the line */
	const char *val[4], *shown[4];
};

static const struct option options[] = {
	{ "Processor cores", "4 runs hotter and is no faster", "cpus", "4",
	  { "2", "3", "4" }, { "2", "3", "4" } },
	{ "Wi-Fi", "Joins about 3 minutes after the start", "wifi", "0",
	  { "0", "12" }, { "Off", "On" } },
	{ "Graphics chip", "Off is very slow, for fault finding", "metal", "0",
	  { "3", "2", "0" }, { "All apps", "System", "Off" } },
	{ "Notification light", "The small light above the screen", "op2light", "1",
	  { "0", "1" }, { "Off", "On" } },
	{ "USB remote control", "Taps and screenshots from the Mac", "op2remote", "0",
	  { "0", "1" }, { "Off", "On" } },
	{ "Back to recovery after", "Always on: the way out of a hang", "op2_deadline", "40",
	  { "300", "480", "900" }, { "5 min", "8 min", "15 min" } },
};
#define OPTIONS ((int)(sizeof(options) / sizeof(options[0])))

static int option_index(const struct option *o, const char *line)
{
	char v[16];
	const char *now = line_get(line, o->key, v, sizeof(v)) ? v : o->absent;
	for (int i = 0; i < 4 && o->val[i]; i++) {
		if (same(o->val[i], now))
			return i;
	}
	return -1;
}

static void option_text(const struct option *o, const char *line, char *t, int max)
{
	int i = option_index(o, line);
	if (i >= 0) {
		put(t, 0, max, o->shown[i]);
	} else if (!line_get(line, o->key, t, max)) {
		put(t, 0, max, o->absent);
	}
}

static int option_next(const struct option *o, char *line)
{
	int i = option_index(o, line) + 1;
	if (i > 3 || !o->val[i])
		i = 0;
	return line_set(line, MENU_LINE, o->key, o->val[i]);
}

const char *menu_option_key(int i)
{
	return i < OPTIONS ? options[i].key : 0;
}

int menu_option_same(int i, const char *a, const char *b)
{
	char va[16], vb[16];
	const struct option *o = &options[i];
	if (!line_get(a, o->key, va, sizeof(va)))
		put(va, 0, sizeof(va), o->absent);
	if (!line_get(b, o->key, vb, sizeof(vb)))
		put(vb, 0, sizeof(vb), o->absent);
	return same(va, vb);
}

/* ---- drawing ---- */

static void fill(int x, int y, int w, int h, uint32_t c)
{
	for (int j = y; j < y + h; j++) {
		volatile uint32_t *p = io->fb + (uint32_t)j * io->stride + x;
		int n = w;
		if (((uintptr_t)p & 4) && n > 0) {
			*p++ = c;
			n--;
		}
		volatile uint64_t *q = (volatile uint64_t *)p;
		uint64_t cc = (uint64_t)c << 32 | c;
		for (; n >= 8; n -= 8, q += 4) {
			q[0] = cc;
			q[1] = cc;
			q[2] = cc;
			q[3] = cc;
		}
		for (p = (volatile uint32_t *)q; n > 0; n--)
			*p++ = c;
	}
}

/* a/of parts of fg over bg */
static uint32_t mix(uint32_t bg, uint32_t fg, uint32_t a, uint32_t of)
{
	uint32_t r = 0xff000000u;
	for (int s = 0; s < 24; s += 8) {
		uint32_t b = bg >> s & 255, f = fg >> s & 255;
		r |= ((b * (of - a) + f * a + of / 2) / of) << s;
	}
	return r;
}

static void corners_make(void)
{
	for (int y = 0; y < RADIUS; y++) {
		for (int x = 0; x < RADIUS; x++) {
			int n = 0;
			for (int k = 0; k < 16; k++) {	/* 4 x 4 points in the pixel, in eighths */
				int dx = 8 * (RADIUS - x) - (1 + 2 * (k & 3)), dy = 8 * (RADIUS - y) - (1 + 2 * (k >> 2));
				n += dx * dx + dy * dy <= 64 * RADIUS * RADIUS;
			}
			corner[y][x] = (uint8_t)n;
		}
	}
}

static void card(int x, int y, int w, int h, uint32_t c, uint32_t bg)
{
	fill(x + RADIUS, y, w - 2 * RADIUS, RADIUS, c);
	fill(x, y + RADIUS, w, h - 2 * RADIUS, c);
	fill(x + RADIUS, y + h - RADIUS, w - 2 * RADIUS, RADIUS, c);
	for (int j = 0; j < RADIUS; j++) {
		for (int i = 0; i < RADIUS; i++) {
			uint32_t p = mix(bg, c, corner[j][i], 16);
			volatile uint32_t *top = io->fb + (uint32_t)(y + j) * io->stride;
			volatile uint32_t *bot = io->fb + (uint32_t)(y + h - 1 - j) * io->stride;
			top[x + i] = p;
			top[x + w - 1 - i] = p;
			bot[x + i] = p;
			bot[x + w - 1 - i] = p;
		}
	}
}

static int text_w(const struct menu_font *f, const char *s)
{
	int w = 0;
	for (; *s; s++) {
		if (*s >= 32 && *s < 127)
			w += f->glyph[*s - 32].adv;
	}
	return w;
}

/* y: the baseline */
static void text(const struct menu_font *f, int x, int y, const char *s, uint32_t fg, uint32_t bg)
{
	uint32_t shade[16];
	for (uint32_t a = 0; a < 16; a++)
		shade[a] = mix(bg, fg, a, 15);
	for (; *s; s++) {
		if (*s < 32 || *s >= 127)
			continue;
		const struct menu_glyph *g = &f->glyph[*s - 32];
		const uint8_t *b = f->bits + g->at;
		for (int j = 0; j < g->h; j++, b += (g->w + 1) / 2) {
			int py = y - g->y + j;
			if (py < 0 || py >= MENU_H)
				continue;
			volatile uint32_t *p = io->fb + (uint32_t)py * io->stride;
			for (int i = 0; i < g->w; i++) {
				uint32_t a = i & 1 ? b[i / 2] >> 4 : b[i / 2] & 15;
				int px = x + g->x + i;
				if (a && px >= 0 && px < MENU_W)
					p[px] = shade[a];
			}
		}
		x += g->adv;
	}
}

static void text_mid(const struct menu_font *f, int y, const char *s, uint32_t fg)
{
	text(f, (MENU_W - text_w(f, s)) / 2, y, s, fg, BG);
}

static void logo(int top)
{
	int x0 = (MENU_W - APPLE_LOGO_WIDTH) / 2;
	for (int y = 0; y < APPLE_LOGO_HEIGHT; y++) {
		volatile uint32_t *p = io->fb + (uint32_t)(top + y) * io->stride + x0;
		const uint8_t *c = &apple_logo_rgb[y * APPLE_LOGO_WIDTH * 3];
		for (int x = 0; x < APPLE_LOGO_WIDTH; x++, c += 3)
			p[x] = 0xff000000u | (uint32_t)c[0] << 16 | (uint32_t)c[1] << 8 | c[2];
	}
}

/* ---- the pages ---- */

enum { PAGE_MAIN, PAGE_OPTIONS, PAGE_RECOVERY_LIST };
enum { ROW_START, ROW_ORIGINAL, ROW_OPTIONS, ROW_RECOVERY, MAIN_ROWS };

/* after LK2ND's boot menu (Reboot, Recovery, Bootloader, EDL, Shutdown), with Back to our own menu */
static const struct { const char *name, *note; int result; } recovery_items[] = {
	{ "Recovery (TWRP)", "Restarts into the TWRP recovery", MENU_RECOVERY },
	{ "Fastboot", "Bootloader mode, for fastboot commands", MENU_FASTBOOT },
	{ "EDL (9008)", "Qualcomm emergency download mode", MENU_EDL },
	{ "Reboot", "Restarts the phone", MENU_REBOOT },
	{ "Power off", "Turns the phone off", MENU_SHUTDOWN },
};
#define RECOVERY_N ((int)(sizeof(recovery_items) / sizeof(recovery_items[0])))

static int row_y(int page, int i)
{
	return page != PAGE_MAIN ? 400 + i * 176 : 590 + i * 220;
}

static void summary(const char *line, char *t, int max)
{
	char v[16];
	int n = 0;
	option_text(&options[0], line, v, sizeof(v));
	n = put(t, n, max, v);
	n = put(t, n, max, " cores, Wi-Fi ");
	option_text(&options[1], line, v, sizeof(v));
	n = put(t, n, max, same(v, "On") ? "on" : same(v, "Off") ? "off" : v);
	n = put(t, n, max, ", graphics ");
	option_text(&options[2], line, v, sizeof(v));
	put(t, n, max, same(v, "All apps") ? "for all apps" : same(v, "System") ? "for the system" : "off");
}

static void draw_row(int page, int i, int on, const char *line)
{
	int y = row_y(page, i), h = page != PAGE_MAIN ? 156 : 196;
	uint32_t bg = on ? GREEN : CARD, fg = on ? INK : WHITE, fg2 = on ? INK2 : GREY;
	char t[64], v[24];
	const char *name, *note;

	v[0] = 0;
	if (page == PAGE_OPTIONS && i == OPTIONS) {
		name = "Back";
		note = "Keeps these settings from now on";
	} else if (page == PAGE_OPTIONS) {
		name = options[i].name;
		note = options[i].note;
		option_text(&options[i], line, v, sizeof(v));
	} else if (page == PAGE_RECOVERY_LIST && i == RECOVERY_N) {
		name = "Back";
		note = "Returns to the boot menu";
	} else if (page == PAGE_RECOVERY_LIST) {
		name = recovery_items[i].name;
		note = recovery_items[i].note;
	} else if (i == ROW_START) {
		name = "Start iOS";
		summary(line, t, sizeof(t));
		note = t;
	} else if (i == ROW_ORIGINAL) {
		name = "Start with original settings";
		note = "Ignores the saved settings this once";
	} else if (i == ROW_OPTIONS) {
		name = "Options";
		note = "Cores, Wi-Fi, graphics, time limit";
	} else {
		name = "Recovery";
		note = "TWRP, fastboot, EDL and more";
	}
	card(CARD_X, y, CARD_W, h, bg, BG);
	text(&menu_row, CARD_X + 44, y + h / 2 - 8, name, fg, bg);
	text(&menu_sub, CARD_X + 44, y + h / 2 + 48, note, fg2, bg);
	if (v[0])
		text(&menu_row, CARD_X + CARD_W - 44 - text_w(&menu_row, v), y + h / 2 - 8, v, on ? INK : GREEN, bg);
}

static void draw_footer(unsigned left, unsigned of)
{
	char t[48];
	int n = put(t, 0, sizeof(t), "Starts by itself in ");
	n = put_num(t, n, sizeof(t), left);
	put(t, n, sizeof(t), left == 1 ? " second" : " seconds");
	fill(0, 1690, MENU_W, 190, BG);
	fill(CARD_X, 1700, CARD_W, 6, DIM);
	if (of > 0 && left <= of)
		fill(CARD_X, 1700, (int)((uint32_t)CARD_W * left / of), 6, GREEN);
	text_mid(&menu_sub, 1766, t, WHITE);
	text_mid(&menu_sub, 1826, "Volume: move     Power: choose", GREY);
}

static int page_rows(int page)
{
	return page == PAGE_OPTIONS ? OPTIONS + 1 : page == PAGE_RECOVERY_LIST ? RECOVERY_N + 1 : MAIN_ROWS;
}

static void draw_page(int page, int sel, const char *line, int failed)
{
	fill(0, 0, MENU_W, MENU_H, BG);
	if (page == PAGE_OPTIONS) {
		text_mid(&menu_big, 260, "Options", WHITE);
		text_mid(&menu_sub, 326, "Saved on the phone when iOS starts", GREY);
	} else if (page == PAGE_RECOVERY_LIST) {
		text_mid(&menu_big, 260, "Recovery and restart", WHITE);
		text_mid(&menu_sub, 326, "TWRP, fastboot, EDL, reboot or power off", GREY);
	} else {
		logo(140);
		text_mid(&menu_big, 490, "iOS on OnePlus 2", WHITE);
		if (failed)
			text_mid(&menu_sub, 552, "The last start did not reach the home screen", WHITE);
	}
	for (int i = 0; i < page_rows(page); i++)
		draw_row(page, i, i == sel, line);
}

/* ---- */

static void copy_line(char *dst, const char *src)
{
	put(dst, 0, MENU_LINE, src);
}

int menu_run(const struct menu_io *with, const char *base, char *out, unsigned wait_s, int failed, int *original)
{
	int page = 0, sel = failed ? ROW_ORIGINAL : ROW_START, result = MENU_START, timeout = 0;
	unsigned of = wait_s, shown = ~0u;

	io = with;
	*original = 0;
	corners_make();
	uint64_t begin = io->ms(), last = begin;
	draw_page(page, sel, out, failed);

	for (;;) {
		uint64_t now = io->ms();
		uint64_t end = last + (uint64_t)of * 1000;
		if (end > begin + TOTAL_S * 1000ULL)
			end = begin + TOTAL_S * 1000ULL;
		if (now >= end) {
			timeout = 1;
			break;
		}
		unsigned left = (unsigned)((end - now + 999) / 1000);
		if (left != shown) {
			shown = left;
			draw_footer(left, of);
			io->show();
		}

		int k = io->key();
		if (k == KEY_NONE)
			continue;
		last = io->ms();
		of = IDLE_S;
		shown = ~0u;			/* footer and picture again */
		int rows = page_rows(page), was = sel;
		if (k == KEY_UP || k == KEY_DOWN) {
			sel = (sel + (k == KEY_DOWN ? 1 : rows - 1)) % rows;
			draw_row(page, was, 0, out);
			draw_row(page, sel, 1, out);
		} else if (page == PAGE_OPTIONS && sel < OPTIONS) {
			option_next(&options[sel], out);
			failed = 0;		/* other settings than the ones that failed */
			draw_row(page, sel, 1, out);
		} else if (page == PAGE_RECOVERY_LIST && sel < RECOVERY_N) {
			result = recovery_items[sel].result;
			break;
		} else if (page == PAGE_RECOVERY_LIST) {
			page = PAGE_MAIN;
			sel = ROW_RECOVERY;
			draw_page(page, sel, out, failed);
		} else if (page == PAGE_OPTIONS) {
			page = PAGE_MAIN;
			sel = failed ? ROW_ORIGINAL : ROW_START;
			draw_page(page, sel, out, failed);
		} else if (sel == ROW_OPTIONS) {
			page = PAGE_OPTIONS;
			sel = 0;
			draw_page(page, sel, out, failed);
		} else if (sel == ROW_RECOVERY) {
			page = PAGE_RECOVERY_LIST;
			sel = 0;
			draw_page(page, sel, out, failed);
		} else {
			*original = sel == ROW_ORIGINAL;
			break;
		}
	}

	if (timeout && failed)
		*original = 1;
	if (*original)
		copy_line(out, base);

	/* the same picture the kernel draws first: the logo in the middle, no jump */
	fill(0, 0, MENU_W, MENU_H, BG);
	logo(960 - APPLE_LOGO_HEIGHT / 2);
	const char *bye = result == MENU_RECOVERY ? "Restarting into recovery" :
	    result == MENU_FASTBOOT ? "Restarting into fastboot" :
	    result == MENU_EDL ? "Restarting into EDL (9008)" :
	    result == MENU_REBOOT ? "Restarting the phone" :
	    result == MENU_SHUTDOWN ? "Turning the phone off" : 0;
	if (bye)
		text_mid(&menu_sub, 1180, bye, GREY);
	io->show();
	return result;
}
