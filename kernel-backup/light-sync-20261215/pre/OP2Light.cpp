/*
 * OnePlus 2 notification light (2026-12-15): red, green and blue LED on the PMI8994 (SPMI slave 3).
 *
 * Registers and values as TWRP's leds-qpnp/qpnp-pwm drivers leave them with one colour on (read through debugfs): each
 * colour has a PWM channel (red 0xb300, green 0xb200, blue 0xb100) with 0x40..0x43 = 10 13 43 20, the 9-bit level at
 * 0x44/0x45 and 0x84 (on) or 0x04 (off) at 0x46; 0xd045 = 01 (supply) and 0xd046 bits 7/6/5 switch red/green/blue. The
 * level is written once more after the channel is on, as Linux does. 0xd047 (the charger's own light) is left alone.
 *
 * What it shows, most important first:
 *   blue, green, red       iOS is starting, the lock screen is not up yet (a stuck start keeps blinking). Test of
 *                          2026-12-15, no light was seen in iOS: each colour with another PWM clock (19.2 MHz as TWRP,
 *                          32 kHz, 1 kHz), at full level, and the registers are read back into the log
 *   white, short blink     screen off and something woke it meanwhile: a notification (op2_screen_on), until a touch or key
 *   red, short blink       battery below 15 %, not on the charger
 *   orange / green         charging / full
 * Boot-arg op2light=0: off (nothing is written).
 */
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
extern "C" {
#include <kern/thread.h>
#include <mach/mach_time.h>
}

extern "C" bool op2_spmi_read(uint8_t sid, uint16_t addr, uint8_t *buf, uint32_t len);
extern "C" bool op2_spmi_write(uint8_t sid, uint16_t addr, const uint8_t *buf, uint32_t len);   /* OP2Battery.cpp */
extern "C" bool op2_fb_lock_up(void);        /* OP2Framebuffer.cpp */
extern "C" bool op2_screen_is_dark(void);    /* OP2Framebuffer.cpp */

extern "C" void op2_light_start(void);
extern "C" void op2_light_battery(uint32_t percent, bool external, bool charging, bool full);
extern "C" void op2_light_woken(void);
extern "C" void op2_light_seen(void);

#define LIGHT_SID 3
#define LIGHT_S 19200000ULL   /* mach ticks per second */

struct op2_rgb {
	uint16_t c[3];   /* red, green, blue: 0..511 */
};
static const uint16_t light_ch[3] = { 0xb300, 0xb200, 0xb100 };
static const uint8_t light_bit[3] = { 0x80, 0x40, 0x20 };

static volatile bool light_known, light_ext, light_chg, light_full, light_notice;
static volatile uint32_t light_pct;
static volatile uint64_t light_ext_abs;   /* the charger was plugged in or out */

static bool
light_w(uint16_t addr, const uint8_t *b, uint32_t n)
{
	return op2_spmi_write(LIGHT_SID, addr, b, n);
}

static bool
light_set(const op2_rgb *v)
{
	static const uint8_t cfg[3][4] = {        /* by colour: 19.2 MHz / 5 / 8 (TWRP), 32 kHz, 1 kHz; 9 bits */
		{ 0x10, 0x11, 0x00, 0x20 }, { 0x10, 0x12, 0x00, 0x20 }, { 0x10, 0x13, 0x43, 0x20 } };
	static const uint8_t src = 0x01, on = 0x84, off = 0x04;
	static uint32_t sReads;
	static bool ready;
	bool ok = true;
	uint8_t en = 0;

	if (!ready) {
		for (int i = 0; i < 3; i++) {
			ok = light_w(light_ch[i] + 0x40, cfg[i], 4) && ok;
		}
		ready = ok = light_w(0xd045, &src, 1) && ok;
	}
	for (int i = 0; i < 3; i++) {
		if (v->c[i] != 0) {
			uint8_t lv[2] = { (uint8_t)v->c[i], (uint8_t)(v->c[i] >> 8) };
			ok = light_w(light_ch[i] + 0x44, lv, 2) && light_w(light_ch[i] + 0x46, &on, 1) &&
			    light_w(light_ch[i] + 0x44, lv, 2) && ok;
			en |= light_bit[i];
		}
	}
	ok = light_w(0xd046, &en, 1) && ok;
	for (int i = 0; en != 0 && i < 3; i++) {
		uint8_t l[7] = {}, g[3] = {};
		if ((en & light_bit[i]) && sReads < 8) {
			sReads++;
			bool rd = op2_spmi_read(LIGHT_SID, light_ch[i] + 0x40, l, 7) && op2_spmi_read(LIGHT_SID, 0xd045, g, 3);
			IOLog("OP2 LIGHT: read back 0x%04x: %02x %02x %02x %02x %02x %02x %02x, 0xd045: %02x %02x %02x%s\n",
			    light_ch[i] + 0x40, l[0], l[1], l[2], l[3], l[4], l[5], l[6], g[0], g[1], g[2], rd ? "" : " (READ FAILED)");
		}
	}
	for (int i = 0; i < 3; i++) {
		if (v->c[i] == 0) {
			ok = light_w(light_ch[i] + 0x46, &off, 1) && ok;
		}
	}
	return ok;
}

static void light_thread(void *param, wait_result_t wr) __attribute__((noreturn));

static void
light_thread(__unused void *param, __unused wait_result_t wr)
{
	static const op2_rgb kOff = { { 0, 0, 0 } }, kWhite = { { 0x1ff, 0x1ff, 0x1ff } },
	    kRed = { { 0x1ff, 0, 0 } }, kOrange = { { 0x1ff, 0x60, 0 } }, kGreen = { { 0, 0x1ff, 0 } },
	    kStart[3] = { { { 0, 0, 0x1ff } }, { { 0, 0x1ff, 0 } }, { { 0x1ff, 0, 0 } } };
	op2_rgb now = { { 0xffff, 0, 0 } };   /* unknown: written once at the start */
	const char *last = "";
	uint32_t fails = 0;

	IOLog("OP2 LIGHT: notification light on duty\n");
	for (uint32_t t = 0;; t++) {          /* 0.1 s steps */
		const op2_rgb *want = &kOff;
		const char *why = "off";
		if (!op2_fb_lock_up()) {
			why = "starting (blue, green, red)";
			want = (t % 20) < 15 ? &kStart[(t / 20) % 3] : &kOff;
		} else if (light_known) {
			if (light_ext) {
				want = light_full ? &kGreen : (light_chg ? &kOrange : &kOff);
				why = light_full ? "full (green)" : (light_chg ? "charging (orange)" : "off");
			} else if (light_pct < 15) {
				want = (t % 50) < 2 ? &kRed : &kOff;
				why = "battery low (red)";
			}
			if (light_notice && op2_screen_is_dark()) {
				if ((t % 30) < 3) {
					want = &kWhite;
				}
				why = "notification (white)";
			}
		}
		if (memcmp(want, &now, sizeof(now)) != 0) {
			if (light_set(want)) {
				now = *want;
			} else if (++fails <= 5) {
				IOLog("OP2 LIGHT: SPMI write failed (#%u)\n", fails);
			}
		}
		if (why != last) {
			last = why;
			IOLog("OP2 LIGHT: %s\n", why);
		}
		IOSleep(fails > 50 ? 5000 : 100);
	}
}

/* OP2Battery, once it has mapped the bus */
void
op2_light_start(void)
{
	int on = 1;
	thread_t th;
	PE_parse_boot_argn("op2light", &on, sizeof(on));
	if (!on) {
		IOLog("OP2 LIGHT: off (op2light=0)\n");
		return;
	}
	if (kernel_thread_start(light_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}

/* OP2Battery: every published state */
void
op2_light_battery(uint32_t percent, bool external, bool charging, bool full)
{
	if (!light_known || external != light_ext) {
		light_ext_abs = mach_absolute_time();
	}
	light_pct = percent;
	light_ext = external;
	light_chg = charging;
	light_full = full;
	light_known = true;
}

/* OP2Framebuffer: iOS lights a dark screen and nobody touched the phone. The charger does that too: not a notification */
void
op2_light_woken(void)
{
	if (mach_absolute_time() - light_ext_abs > 8 * LIGHT_S) {
		light_notice = true;
		IOLog("OP2 LIGHT: iOS lit the dark screen by itself: taken as a notification\n");
	}
}

/* a touch or a key: seen */
void
op2_light_seen(void)
{
	light_notice = false;
}
