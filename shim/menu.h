#pragma once
/*
 * The boot menu (2026-12-16). menu.c draws and decides and touches no hardware itself, so the same file runs on the Mac
 * (shim/menu_test.c). The hardware is in menu_hw.c.
 */
#include <stdint.h>

#define MENU_W		1080
#define MENU_H		1920
#define MENU_LINE	608	/* xnu-8020's BOOT_LINE_LENGTH */

enum { KEY_NONE, KEY_UP, KEY_DOWN, KEY_OK };
enum { MENU_START, MENU_RECOVERY, MENU_FASTBOOT, MENU_EDL, MENU_REBOOT, MENU_SHUTDOWN };

struct menu_io {
	volatile uint32_t *fb;			/* 0xAARRGGBB */
	uint32_t stride;			/* pixels a line */
	void (*show)(void);			/* send the picture to the panel; returns when it has gone out */
	int (*key)(void);			/* one new key press, or KEY_NONE; waits about 25 ms */
	uint64_t (*ms)(void);			/* milliseconds, counting up */
};

/*
 * base: the image's boot-args. line (MENU_LINE bytes): in: with the saved settings, out: the line to boot with.
 * wait_s: seconds until it starts by itself. failed: the last start with the saved settings did not get to the home
 * screen: the original settings are the ones that start by themselves. *original: 1 when they were used.
 */
int menu_run(const struct menu_io *io, const char *base, char *line, unsigned wait_s, int failed, int *original);

const char *menu_option_key(int i);					/* the i-th option's boot-arg, 0 behind the last */
int menu_option_same(int i, const char *a, const char *b);		/* the option has the same value in both lines */

/* v in decimal at dst[at]; returns the new end */
int put_num(char *dst, int at, int max, unsigned v);

/* boot-arg helpers, also used by the loader and the tests */
int line_get(const char *line, const char *key, char *val, int max);		/* 1: found */
int line_set(char *line, int max, const char *key, const char *val);		/* 0: no room, line unchanged */
unsigned line_num(const char *line, const char *key, unsigned dflt);
