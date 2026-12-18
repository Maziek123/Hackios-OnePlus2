/* The boot menu's saved settings: checks and text only, no hardware; tested on the Mac by menu_test.c */
#include "menu.h"
#include "menu_save.h"

_Static_assert(sizeof(struct op2_saved) == 512, "one sector");

uint32_t saved_sum(const struct op2_saved *s)
{
	const uint8_t *b = (const uint8_t *)s;
	uint32_t h = 2166136261u;
	for (int i = 12; i < 512; i++)
		h = (h ^ b[i]) * 16777619u;
	return h;
}

int saved_valid(const struct op2_saved *s)
{
	for (int i = 0; i < 8; i++) {
		if (s->magic[i] != SAVED_MAGIC[i])
			return 0;
	}
	if (s->words[SAVED_WORDS - 1] != 0 || s->sum != saved_sum(s))
		return 0;
	for (int i = 0; s->words[i]; i++) {
		if (s->words[i] < 32 || s->words[i] > 126)
			return 0;
	}
	return 1;
}

void saved_fill(struct op2_saved *s, const char *words, uint32_t tries)
{
	for (int i = 0; i < 8; i++)
		s->magic[i] = SAVED_MAGIC[i];
	s->tries = tries;
	int n = 0;
	for (; n < SAVED_WORDS - 1 && words[n]; n++)
		s->words[n] = words[n];
	for (; n < SAVED_WORDS; n++)
		s->words[n] = 0;
	s->sum = saved_sum(s);
}

/* the next word from *at: key and value ("" without '='); 0 at the end, -1 for a word that does not fit */
static int next_word(const char *words, int *at, char *key, int kmax, char *val, int vmax, int *flag)
{
	int i = *at, k = 0, v = 0, bad = 0;
	while (words[i] == ' ')
		i++;
	if (!words[i])
		return 0;
	for (; words[i] && words[i] != ' ' && words[i] != '='; i++) {
		if (k < kmax - 1)
			key[k++] = words[i];
		else
			bad = 1;
	}
	*flag = words[i] != '=';
	if (!*flag) {
		for (i++; words[i] && words[i] != ' '; i++) {
			if (v < vmax - 1)
				val[v++] = words[i];
			else
				bad = 1;
		}
	}
	key[k] = val[v] = 0;
	*at = i;
	return bad || k == 0 ? -1 : 1;
}

static int equal(const char *a, const char *b)
{
	while (*a && *a == *b)
		a++, b++;
	return *a == *b;
}

static int allowed(const char *key, const char *val, int flag)
{
	/* the heat limits, the disk and the menu itself are the image's business */
	static const char *const never[] = { "op2_therm", "op2_thot", "op2_tcrit", "op2_cpuboost", "op2menu", "op2save",
	    "rd", "emmcroot" };
	for (unsigned i = 0; i < sizeof(never) / sizeof(never[0]); i++) {
		if (equal(key, never[i]))
			return 0;
	}
	if (equal(key, "op2_deadline")) {	/* digits only: the kernel would read 480k as 491520 */
		unsigned n = 0;
		for (int i = 0; val[i]; i++) {
			if (val[i] < '0' || val[i] > '9' || i > 3)
				return 0;
			n = n * 10 + (unsigned)(val[i] - '0');
		}
		return !flag && val[0] != '0' && n >= 300 && n <= 900;
	}
	return 1;
}

static int length(const char *s)
{
	int n = 0;
	while (s[n])
		n++;
	return n;
}

/* adds a word without '=' (such as -v) when it is not there yet */
static int add_flag(char *line, int max, const char *key)
{
	char t[2];
	int n = length(line), k = length(key);
	if (line_get(line, key, t, sizeof(t)))
		return 1;
	if (n + k + 1 > max - 1)
		return 0;
	if (n)
		line[n++] = ' ';
	for (int i = 0; i <= k; i++)
		line[n + i] = key[i];
	return 1;
}

int saved_apply(char *line, int max, const char *words)
{
	char key[40], val[160];
	int at = 0, r, flag, refused = 0;
	while ((r = next_word(words, &at, key, sizeof(key), val, sizeof(val), &flag)) != 0) {
		if (r < 0 || !allowed(key, val, flag) || !(flag ? add_flag(line, max, key) : line_set(line, max, key, val)))
			refused++;
	}
	return refused;
}

void saved_make(char *words, int max, const char *base, const char *line, const char *old)
{
	char key[40], val[160];
	const char *opt;
	int at = 0, r, flag;
	words[0] = 0;
	while ((r = next_word(old, &at, key, sizeof(key), val, sizeof(val), &flag)) != 0) {
		int is_option = 0;
		for (int i = 0; (opt = menu_option_key(i)) != 0; i++)
			is_option |= equal(opt, key);
		if (r < 0 || is_option || !allowed(key, val, flag))
			continue;
		if (flag)
			add_flag(words, max, key);
		else
			line_set(words, max, key, val);
	}
	for (int i = 0; (opt = menu_option_key(i)) != 0; i++) {
		if (!menu_option_same(i, base, line) && line_get(line, opt, val, sizeof(val)))
			line_set(words, max, opt, val);
	}
}

int menu_session(const struct menu_io *io, const struct menu_disk *disk, const char *base, char *out, unsigned wait_s,
    struct menu_result *res)
{
	static struct op2_saved rec __attribute__((aligned(64)));
	static char before[SAVED_WORDS], after[SAVED_WORDS], old[SAVED_WORDS];
	uint32_t tries = 0;
	int n;

	for (n = 0; n < MENU_LINE - 1 && base[n]; n++)
		out[n] = base[n];
	out[n] = 0;
	old[0] = 0;
	res->saved = 0;
	if (disk->read(&rec) == 0 && saved_valid(&rec)) {
		tries = rec.tries;
		for (int i = 0; i < SAVED_WORDS; i++)
			old[i] = rec.words[i];
		disk->log("[MENU] saved settings: ");
		disk->log(old);
		disk->log(tries ? " (the last start did not finish)\n" : "\n");
		if (saved_apply(out, MENU_LINE, old) != 0)
			disk->log("[MENU] some saved words were refused\n");
	}
	saved_make(before, sizeof(before), base, out, old);

	int r = menu_run(io, base, out, wait_s, tries > 0 && before[0], &res->original);
	if (res->original)
		return r;		/* this once: the saved settings stay as they are */

	/*
	 * Written only when something changed, and before each start that uses saved settings (tries: the kernel sets it
	 * back to 0 once the home screen's service is there).
	 */
	saved_make(after, sizeof(after), base, out, old);
	int changed = !equal(before, after), use = r == MENU_START && after[0];
	if (!changed && !use)
		return r;
	saved_fill(&rec, after, (changed ? 0 : tries) + (use ? 1 : 0));
	int e = disk->write(&rec);
	res->saved = e == 0 ? 1 : 10 - e;
	disk->log(e == 0 ? "[MENU] settings written\n" : "[MENU] settings NOT written\n");
	if (e == 0 && use) {
		char lba[12];
		put_num(lba, 0, sizeof(lba), disk->lba());
		line_set(out, MENU_LINE, "op2save", lba);	/* where the kernel finds the record */
	}
	return r;
}
