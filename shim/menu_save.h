#pragma once
/*
 * The boot menu's saved settings (2026-12-16): one 512-byte sector, the last one of the "misc" partition. Written by the
 * shim (menu_hw.c), by the kernel (bsd/dev/op2_emmc.c, only tries = 0) and by tools/op2menu.py in TWRP.
 */
#include <stdint.h>

#define SAVED_MAGIC	"OP2SAVE1"
#define SAVED_WORDS	496

struct op2_saved {
	char magic[8];
	uint32_t sum;			/* FNV-1a over everything behind it */
	uint32_t tries;			/* starts with these settings since iOS last came up; the kernel sets it to 0 */
	char words[SAVED_WORDS];	/* boot-args that differ from the image's: "wifi=0 cpus=4", zeros behind */
};

struct menu_disk {
	int (*read)(void *sector);		/* 0: good */
	int (*write)(const void *sector);	/* 0: written and read back; negative: an error */
	uint32_t (*lba)(void);
	void (*log)(const char *s);
};

struct menu_result {
	int original;				/* the image's own settings were used */
	int saved;				/* 0: nothing to write, 1: written, 10 + n: write error -n */
};

/* the whole menu: read the saved settings, show it, save what changed. Returns MENU_START, MENU_RECOVERY or another action */
struct menu_io;
int menu_session(const struct menu_io *io, const struct menu_disk *disk, const char *base, char *out, unsigned wait_s,
    struct menu_result *res);

uint32_t saved_sum(const struct op2_saved *s);
int saved_valid(const struct op2_saved *s);
void saved_fill(struct op2_saved *s, const char *words, uint32_t tries);
/* puts the saved words into line; returns how many were refused (unsafe, or no room) */
int saved_apply(char *line, int max, const char *words);
/* the words to save for line: the menu's options that differ from base, and what else old had */
void saved_make(char *words, int max, const char *base, const char *line, const char *old);
