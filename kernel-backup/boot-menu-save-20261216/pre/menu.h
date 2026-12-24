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
enum { MENU_START, MENU_RECOVERY };

struct menu_io {
	volatile uint32_t *fb;			/* 0xAARRGGBB */
	uint32_t stride;			/* pixels a line */
	void (*show)(void);			/* send the picture to the panel; returns when it has gone out */
	int (*key)(void);			/* one new key press, or KEY_NONE; waits about 25 ms */
	uint64_t (*ms)(void);			/* milliseconds, counting up */
};

/* base: the image's boot-args. out (MENU_LINE bytes): the line to boot with. wait_s: seconds until it starts by itself. */
/* v in decimal at dst[at]; returns the new end */
int put_num(char *dst, int at, int max, unsigned v);
int menu_run(const struct menu_io *io, const char *base, char *out, unsigned wait_s);

/* boot-arg helpers, also used by the loader and the tests */
int line_get(const char *line, const char *key, char *val, int max);		/* 1: found */
int line_set(char *line, int max, const char *key, const char *val);		/* 0: no room, line unchanged */
unsigned line_num(const char *line, const char *key, unsigned dflt);
