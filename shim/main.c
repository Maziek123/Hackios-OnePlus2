/*
 * OnePlus 2 (MSM8994) Boot Shim Main Entry Point
 */
#include <stdint.h>
#include "console.h"
#include "menu.h"
#include "menu_hw.h"
#include "fdt.h"
#include "loader.h"
#include "sdhci.h"

#define RAMOOPS_CONSOLE	0xac0be000UL
#define RAMOOPS_SIG	0x43474244U

void *memcpy(void *dest, const void *src, unsigned long n)
{
	char *d = dest;
	const char *s = src;
	while (n--)
		*d++ = *s++;
	return dest;
}

void *memset(void *s, int c, unsigned long n)
{
	char *p = s;
	while (n--)
		*p++ = (char)c;
	return s;
}

struct persistent_ram_buffer {
	uint32_t sig;
	uint32_t start;
	uint32_t size;
	char data[];
};

int is_qemu = 0;

static void ramoops_init(void)
{
	if (is_qemu) return;
	volatile struct persistent_ram_buffer *buf = (volatile void *)RAMOOPS_CONSOLE;
	buf->sig = RAMOOPS_SIG;
	buf->start = 0;
	buf->size = 0;
}

void ramoops_putc(char c)
{
	if (is_qemu) {
		*(volatile uint32_t *)0x09000000UL = (uint32_t)(unsigned char)c;
		return;
	}
	volatile struct persistent_ram_buffer *buf = (volatile void *)RAMOOPS_CONSOLE;
	uint32_t sz = buf->size;
	if (sz < 260000) {
		buf->data[sz] = c;
		buf->start = sz + 1;
		buf->size = sz + 1;
	}
}

void ramoops_puts(const char *s)
{
	while (*s)
		ramoops_putc(*s++);
}

void ramoops_hex(uint64_t v, int digits)
{
	static const char hex[] = "0123456789ABCDEF";
	for (int i = 0; i < digits; i++)
		ramoops_putc(hex[(v >> (4 * (digits - 1 - i))) & 0xf]);
}

static inline uint32_t get_current_el(void)
{
	uint64_t el;
	__asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
	return (uint32_t)(el >> 2);
}

static inline uint64_t get_cntvct(void)
{
	uint64_t val;
	__asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(val));
	return val;
}

static void delay_sec(uint32_t sec)
{
	if (is_qemu) return;
	uint64_t start = get_cntvct();
	uint64_t ticks = (uint64_t)sec * 19200000ULL;
	while (get_cntvct() - start < ticks) {
		__asm__ volatile("isb");
	}
}

static int str_contains(const char *haystack, const char *needle)
{
	for (int i = 0; haystack[i] != '\0'; i++) {
		int j = 0;
		while (needle[j] != '\0' && haystack[i + j] == needle[j])
			j++;
		if (needle[j] == '\0')
			return 1;
	}
	return 0;
}

static void watchdog_arm(uint32_t seconds)
{
	if (is_qemu) return;
	volatile uint32_t *wdt = (volatile uint32_t *)0xf9017000UL;
	uint32_t ticks = seconds * 32765U;
	wdt[0x10 / 4] = ticks;                  /* WDT0_BARK_TIME */
	wdt[0x14 / 4] = ticks + (5U * 32765U);  /* WDT0_BITE_TIME (+5s) */
	wdt[0x08 / 4] = 1;                     /* WDT0_EN */
	wdt[0x04 / 4] = 1;                     /* WDT0_RST */
	__asm__ volatile("dmb sy" ::: "memory");
	ramoops_puts("[SHIM] Hardware Watchdog armed (bite timeout = ");
	ramoops_hex(seconds + 5, 2);
	ramoops_puts("s at 0xf9017000)\n");
}

static void drop_ps_hold(void)
{
	__asm__ volatile("dmb sy" ::: "memory");
	*(volatile uint32_t *)0xfc4ab000UL = 0;
	for (;;)
		__asm__ volatile("wfe");
}

/* PM8994 over SPMI, the way LK's pmic_arb_write_cmd / pm8994_reset_configure do it (channel 0 at 0xfc4cf800) */
static void pmic_write(uint32_t addr, uint32_t slave, uint8_t val)
{
	volatile uint32_t *spmi = (volatile uint32_t *)0xfc4cf800UL;
	spmi[0x10 / 4] = val;					/* WDATA0 */
	spmi[0] = (addr << 4) | (slave << 20);			/* opcode 0 (extended write, byte count 0 = 1 byte) */
	for (int i = 0; i < 20000; i++) {
		uint32_t st = spmi[2];				/* STATUS */
		if (st & 1)
			return;
	}
}

static void delay_us(uint32_t us)
{
	uint64_t start = get_cntvct();
	while (get_cntvct() - start < (uint64_t)us * 192ULL)
		;
}

/* reset_type: 1 = warm reset, 4 = shutdown (dev/pmic/pm8x41/pm8x41.c pm8994_reset_configure) */
static void pm8994_reset_configure(uint8_t reset_type)
{
	for (uint32_t s = 0; s <= 2; s += 2)
		pmic_write(0x85b, s, 0);			/* PON_PS_HOLD_RESET_CTL2 */
	delay_us(300);
	for (uint32_t s = 0; s <= 2; s += 2)
		pmic_write(0x85a, s, reset_type);		/* PON_PS_HOLD_RESET_CTL */
	for (uint32_t s = 0; s <= 2; s += 2)
		pmic_write(0x85b, s, 0x80);			/* S2_RESET_EN */
}

static void reset_to_recovery(void)
{
	if (is_qemu) {
		ramoops_puts("\n[SHIM] QEMU execution halted.\n");
		for (;;) __asm__ volatile("wfi");
	}
	ramoops_puts("\n[SHIM] Setting restart_reason to RECOVERY (0x77665502)...\n");
	/* Write recovery reboot cookie to IMEM restart_reason (0xfe87f65c) */
	*(volatile uint32_t *)0xfe87f65cUL = 0x77665502;

	ramoops_puts("[SHIM] Deasserting PS_HOLD (0xfc4ab000) for PMIC reset...\n");
	drop_ps_hold();
}

/* Menu's Recovery list (lk2nd's items): never returns. Values from target/msm8994/init.c and dload_util.c. */
static void menu_action_reboot(int action)
{
	if (is_qemu) {
		ramoops_puts("\n[SHIM] QEMU menu action, execution halted.\n");
		for (;;) __asm__ volatile("wfi");
	}
	if (action == MENU_RECOVERY)
		reset_to_recovery();
	if (action == MENU_FASTBOOT) {
		ramoops_puts("\n[SHIM] Restarting into FASTBOOT (0x77665500, warm reset)\n");
		*(volatile uint32_t *)0xfe87f65cUL = 0x77665500U;
		pm8994_reset_configure(1);
		drop_ps_hold();
	}
	if (action == MENU_EDL) {
		ramoops_puts("\n[SHIM] Restarting into EDL (emergency download, 0xF0000002 + IMEM cookie)\n");
		volatile uint32_t *cookie = (volatile uint32_t *)0xfe87ffe0UL;
		cookie[0] = 0x322A4F99U;
		cookie[1] = 0xC67E4350U;
		cookie[2] = 0x77777777U;
		*(volatile uint32_t *)0xfe87f65cUL = 0xF0000002U;
		pm8994_reset_configure(1);
		drop_ps_hold();
	}
	if (action == MENU_REBOOT) {
		ramoops_puts("\n[SHIM] Restarting the phone (restart_reason 0)\n");
		*(volatile uint32_t *)0xfe87f65cUL = 0;
		drop_ps_hold();
	}
	/* MENU_SHUTDOWN */
	ramoops_puts("\n[SHIM] Powering off (PON_PSHOLD_SHUTDOWN)\n");
	pm8994_reset_configure(4);
	drop_ps_hold();
}

void shim_main(uint64_t fdt_addr, uint64_t entry_pc)
{
	is_qemu = (entry_pc >= 0x40000000UL);
	/* 1. Initialize Ramoops console */
	ramoops_init();
	ramoops_puts("\n=======================================================\n");
	ramoops_puts("  [ONEPLUS2-SHIM] M2 Bootloader & XNU Stage Active\n");
	ramoops_puts("=======================================================\n");

	uint32_t el = get_current_el();
	ramoops_puts("  Actual Entry PC : 0x");
	ramoops_hex(entry_pc, 16);
	ramoops_puts("\n  CurrentEL       : EL");
	ramoops_putc('0' + el);
	ramoops_puts("\n  FDT Pointer (x0): 0x");
	ramoops_hex(fdt_addr, 16);
	ramoops_puts("\n");

	uint32_t fdt_magic = *(volatile uint32_t *)fdt_addr;
	ramoops_puts("  FDT Header Magic: 0x");
	ramoops_hex(__builtin_bswap32(fdt_magic), 8);
	ramoops_puts("\n");

	/* 2. Check for OP2XNU01 payload in ramdisk */
	uint64_t rd_start = 0, rd_end = 0;
	if (fdt_chosen_u64(fdt_addr, "linux,initrd-start", &rd_start) &&
	    fdt_chosen_u64(fdt_addr, "linux,initrd-end", &rd_end)) {
		ramoops_puts("  Initrd Start    : 0x");
		ramoops_hex(rd_start, 16);
		ramoops_puts("\n  Initrd End      : 0x");
		ramoops_hex(rd_end, 16);
		ramoops_puts(" (Length: ");
		ramoops_hex(rd_end - rd_start, 8);
		ramoops_puts(" bytes)\n");

		const char *magic = (const char *)rd_start;
		if (magic[0] == 'O' && magic[1] == 'P' && magic[2] == '2' &&
		    magic[3] == 'X' && magic[4] == 'N' && magic[5] == 'U' &&
		    magic[6] == '0' && magic[7] == '1') {
			if (!is_qemu) {
				/* Set restart reason to RECOVERY (0x77665502) in IMEM so any reset reboots to TWRP */
				*(volatile uint32_t *)0xfe87f65cUL = 0x77665502;

				const char *cmdline = (const char *)(rd_start + 0x48);
				if (str_contains(cmdline, "wdt=1") || str_contains(cmdline, "wdt_en=1")) {
					watchdog_arm(30);
				} else {
					ramoops_puts("[SHIM] Hardware Watchdog disabled (prevents PMIC emergency latch off)\n");
				}
			}

			/* Milestone 5: Bare-metal eMMC / SDHCI Probe */
			sdhci_probe();

			ramoops_puts("\n[SHIM] Initiating Darwin/XNU payload boot sequence...\n");
			/* The boot menu (menu.c): op2menu=N waits N seconds, op2menu=0 skips it; 10 when not given */
			static char line[MENU_LINE];
			const char *base = (const char *)(rd_start + 0x48);
			int menu_rc = menu_boot(base, line, is_qemu ? 0 : line_num(base, "op2menu", 10));
			if (menu_rc != MENU_START)
				menu_action_reboot(menu_rc);
			/* never without the way out of a hang, whatever was chosen */
			if (line_num(line, "op2_deadline", 0) < 30 && !is_qemu)
				line_set(line, MENU_LINE, "op2_deadline", "480");
			const char *err = loader_boot(fdt_addr, line);
			ramoops_puts("\n[SHIM] loader_boot error: ");
			ramoops_puts(err);
			ramoops_puts("\n");
		} else {
			ramoops_puts("  Ramdisk payload : (diagnostic/stock ramdisk, no OP2XNU01 header)\n");
		}
	} else {
		ramoops_puts("  No ramdisk present in /chosen.\n");
	}

	char cmdline[608];
	if (fdt_chosen_str(fdt_addr, "bootargs", cmdline, sizeof(cmdline))) {
		ramoops_puts("  Bootargs        : ");
		ramoops_puts(cmdline);
		ramoops_puts("\n");
	}

	/* 3. Comprehensive FDT Dump (/memory, /reserved-memory, /cpus) */
	fdt_dump_all(fdt_addr);

	/* 4. Quick delay before safe fast-loop recovery reboot */
	ramoops_puts("\n[SHIM] Fast-loop rebooting directly into TWRP Recovery...\n");
	delay_sec(2);
	reset_to_recovery();
}
