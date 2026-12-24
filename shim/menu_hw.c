/*
 * The boot menu's screen and keys on the phone (2026-12-16). Every register here is one our kernel uses the same way:
 * the panel as OP2Framebuffer.cpp sets it up at its start, the keys as OP2Buttons.cpp reads them through the PMIC
 * arbiter (OP2Battery.cpp spmiRead). The PMIC is only read. The settings are
 * kept in one sector of the eMMC (menu_save.h).
 */
#include "menu.h"
#include "menu_hw.h"
#include "menu_save.h"
#include "sdhci.h"


#define REG(a)		(*(volatile uint32_t *)(uintptr_t)(a))
#define CTL0		0xfd902000UL
#define VIG0		0xfd905000UL
#define RGB0		0xfd915000UL
#define SPMI		0xfc4cf800UL	/* arbiter channel 0: ours */

#define FB		0x03400000UL	/* Little Kernel's picture, and the kernel's first one */
#define FB_STRIDE_B	4352
#define SIZE_WH		((1920u << 16) | 1080u)

static uint64_t ticks(void)
{
	uint64_t t;
	__asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(t));
	return t;
}

static void wait_us(uint32_t us)
{
	uint64_t t = ticks();
	while ((ticks() - t) * 10 < (uint64_t)us * 192)
		;
}

static uint64_t hw_ms(void)
{
	return ticks() / 19200;
}

static void hw_show(void)
{
	static int set;
	__asm__ volatile("dsb sy" ::: "memory");
	if (!set) {		/* Little Kernel's layer is 24-bit, 3240 bytes a line: to 32-bit, as the kernel does */
		set = 1;
		REG(VIG0 + 0x00) = SIZE_WH;
		REG(VIG0 + 0x04) = SIZE_WH;
		REG(VIG0 + 0x08) = 0;
		REG(VIG0 + 0x0c) = SIZE_WH;
		REG(VIG0 + 0x10) = 0;
		REG(VIG0 + 0x14) = (uint32_t)FB;
		REG(VIG0 + 0x24) = FB_STRIDE_B;
		REG(VIG0 + 0x30) = 0x000236ffu;
		REG(VIG0 + 0x34) = 0x03020001u;
		REG(VIG0 + 0x204) = 0;
		__asm__ volatile("dsb sy" ::: "memory");
	}
	REG(CTL0 + 0x18) = 0x00020041;	/* flush: VIG0, mixer 0, CTL */
	__asm__ volatile("dsb sy" ::: "memory");
	REG(CTL0 + 0x1c) = 1;		/* start: the panel keeps its own copy, one transfer a picture */
	__asm__ volatile("dsb sy" ::: "memory");
	wait_us(33000);			/* a transfer takes 12 to 15 ms; the next one must not start before */
}

static int pmic_read(uint32_t addr, uint32_t *val)
{
	REG(SPMI + 0x00) = (1u << 27) | (addr << 4);	/* read one byte, slave 0 (PM8994) */
	for (int i = 0; i < 2000; i++) {
		uint32_t st = REG(SPMI + 0x08);
		if (st & 1) {
			*val = REG(SPMI + 0x18) & 0xff;
			return (st & 0xe) == 0;
		}
		wait_us(1);
	}
	return 0;
}

static unsigned presses, unread;

static int hw_key(void)
{
	static const struct { uint16_t addr; uint8_t pressed, key; } keys[3] = {
		{ 0xc210, 0, KEY_UP }, { 0xc110, 0, KEY_DOWN }, { 0x0810, 1, KEY_OK } };
	static uint8_t last[3], down[3], usable[3];
	int got = KEY_NONE;

	wait_us(25000);
	for (int i = 0; i < 3; i++) {
		uint32_t v;
		if (!pmic_read(keys[i].addr, &v)) {
			if (unread++ == 0)
				ramoops_puts("[MENU] a key could not be read\n");
			continue;
		}
		uint8_t now = (v & 1) == keys[i].pressed;
		int steady = now == last[i];
		last[i] = now;
		if (!steady)
			continue;
		if (!usable[i]) {	/* held since before the menu: counts once it has been let go */
			usable[i] = !now;
			continue;
		}
		if (now && !down[i]) {
			presses++;
			if (got == KEY_NONE)
				got = keys[i].key;
		}
		down[i] = now;
	}
	return got;
}

int menu_boot(const char *base, char *out, unsigned wait_s)
{
	static const struct menu_io io = { (volatile uint32_t *)FB, FB_STRIDE_B / 4, hw_show, hw_key, hw_ms };

	for (int i = 0; i < MENU_LINE; i++)
		out[i] = 0;
	for (int i = 0; i < MENU_LINE - 1 && base[i]; i++)
		out[i] = base[i];
	if (wait_s == 0)
		return MENU_START;
	/* only over the one picture we know how to replace */
	if (REG(RGB0 + 0x14) != 0 || REG(VIG0 + 0x14) != FB || REG(VIG0 + 0x00) != SIZE_WH) {
		ramoops_puts("[MENU] skipped: the screen is not as Little Kernel usually leaves it: VIG0 0x");
		ramoops_hex(REG(VIG0 + 0x14), 8);
		ramoops_puts(" size 0x");
		ramoops_hex(REG(VIG0 + 0x00), 8);
		ramoops_puts(" RGB0 0x");
		ramoops_hex(REG(RGB0 + 0x14), 8);
		ramoops_puts("\n");
		return MENU_START;
	}
	static const struct menu_disk disk = { sdhci_saved_read, sdhci_saved_write, sdhci_saved_lba, ramoops_puts };
	struct menu_result res;
	uint64_t t = hw_ms();
	int r = menu_session(&io, &disk, base, out, wait_s, &res);

	/* for the kernel's log: op2menu=shown,<ms>,<presses>,<failed key reads>,<1 original>,<0 no write, 1 saved, 11+ error> */
	char note[56] = "shown,";
	int n = put_num(note, 6, sizeof(note), (unsigned)(hw_ms() - t));
	const unsigned more[4] = { presses, unread, (unsigned)res.original, (unsigned)res.saved };
	for (int i = 0; i < 4; i++) {
		note[n++] = ',';
		n = put_num(note, n, sizeof(note), more[i]);
	}
	line_set(out, MENU_LINE, "op2menu", note);
	const char *what = r == MENU_START ? "[MENU] start" : r == MENU_RECOVERY ? "[MENU] recovery chosen" :
	    r == MENU_FASTBOOT ? "[MENU] fastboot chosen" : r == MENU_EDL ? "[MENU] EDL chosen" :
	    r == MENU_REBOOT ? "[MENU] reboot chosen" : "[MENU] power off chosen";
	ramoops_puts(what);
	ramoops_puts(" after 0x");
	ramoops_hex(hw_ms() - t, 6);
	ramoops_puts(" ms\n");
	return r;
}
