/*
 * Flashlight (torch) for iOS on the OnePlus 2, 2026-12-25.
 *
 * Hardware: PMI8994 QPNP flash LED block at SPMI SID 3, base 0xd300 (qcom,pmi8994@3 -> qcom,leds@d300 in live.dts),
 * two torch channels (LED0 trigger 0x80, LED1 trigger 0x40). Register sequence follows Linux leds-qpnp-flash.c:
 * secure unlock 0xd3d0=0xa5, torch mode 0xd3e4, current codes 0xd342/0xd343, torch max code 0xd341=0x0f, module
 * enable 0xd346 (0x80 on / 0x60 off, mask 0xe0), strobe 0xd347 (0xc0 on / 0x00 off, mask 0xc0). Headroom sense 0xd35c/0xd35d.
 *
 * Two rails the torch nodes reference in DT:
 *   pon_spare_reg          SID 2, PON base 0x800 + offset 0x8c = 0x88c, bit index 1 -> mask 0x02 (BIT(1))
 *   pmi8994_boostbypass    RPM SMD "bbyb" (0x62796262), id 1, voltage 3.6 V, swen 0/1 (active set)
 *
 * /dev/op2torch (mode 0666):
 *   write 4 binary bytes: uint32 level in 0..1000 (0 = off; small integers 0..1000 in native uint32 always contain
 *        NUL bytes, so ASCII text is never confused with binary) OR ASCII text ("on", "off", "0", "1", or 0..1000;
 *        ASCII "1"/"on" means full default level 1000, numbers 2..1000 are thousandths).
 *   read  4 binary bytes: uint32 current desired level in 0..1000 (0 after auto-off).
 *
 * All hardware I/O runs on a dedicated kernel worker thread (never blocks callers on RPM ACKs). First power-on also
 * applies the DT-derived flash init settings. Torch never touches registers at boot until turned on once.
 * Safety: max continuous on time op2torchmaxsec (default 180 s); on timeout the light turns off and stays off until a
 * 0 is written. Default brightness at 1000 is code op2torchcode (default 10 of 15, ~133 mA per channel; DT nominal 120 mA
 * is code 9, max torch current in DT is 200 mA, never the 1000 mA flash strobe). Boot-arg op2torch=0 disables the device.
 *
 * Notification light (OP2Light.cpp) is completely separate and untouched.
 */
#if defined(ARM64_BOARD_CONFIG_MSM8994)

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <sys/proc.h>
#include <sys/errno.h>
#include <sys/ioctl.h>
#include <kern/thread.h>
#include <kern/locks.h>
#include <pexpert/pexpert.h>
#include <miscfs/devfs/devfs.h>
#include <libkern/libkern.h>
#include <libkern/OSAtomic.h>

extern void IOSleep(unsigned int milliseconds);
extern bool op2_spmi_read(uint8_t sid, uint16_t addr, uint8_t *buf, uint32_t len);
extern bool op2_spmi_write(uint8_t sid, uint16_t addr, const uint8_t *buf, uint32_t len);
extern bool op2_rpm_set_enable(uint32_t rsc_type, uint32_t rsc_id, bool enable);
extern bool op2_rpm_set_voltage(uint32_t rsc_type, uint32_t rsc_id, uint32_t uv);
extern void op2_keep(const char *fmt, ...) __printflike(1, 2);

#define TSAY(f, ...) do { op2_keep(f, ##__VA_ARGS__); printf(f "\n", ##__VA_ARGS__); } while (0)

#define FL_SID_FLASH 3
#define FL_BASE      0xd300
#define FL_SID_PON   2
#define FL_PON_SPARE 0x88c
#define FL_PON_MASK  0x02
#define RPM_RSC_BBYB 0x62796262U   /* "bbyb" */
#define RPM_BBYB_ID  1U
#define RPM_BBYB_UV  3600000U

static lck_mtx_t *torch_mtx;
static volatile uint32_t want_permille;     /* requested 0..1000 */
static uint32_t hw_permille;                /* last applied to PMIC by worker */
static bool hw_reg_on;                      /* regulators currently enabled for torch */
static bool cfg_done;                       /* init settings written once */
static bool off_latched;                    /* auto-off latched until a 0 is written */
static uint32_t on_ticks;                   /* 50 ms ticks while on */
static uint32_t max_on_ticks = 180 * 20;    /* 180 s */
static int max_code = 10;                   /* torch current code at 1000 (1..15) */
static volatile uint32_t apply_fails;

static bool
fl_w(uint16_t addr, uint8_t val)
{
	return op2_spmi_write(FL_SID_FLASH, addr, &val, 1);
}

static bool
fl_rw(uint16_t addr, uint8_t mask, uint8_t val)
{
	uint8_t r = 0;
	if (!op2_spmi_read(FL_SID_FLASH, addr, &r, 1)) return false;
	r = (uint8_t)((r & ~mask) | (val & mask));
	return op2_spmi_write(FL_SID_FLASH, addr, &r, 1);
}

static bool
pon_spare_set(bool on)
{
	uint8_t r = 0;
	if (!op2_spmi_read(FL_SID_PON, FL_PON_SPARE, &r, 1)) return false;
	r = on ? (uint8_t)(r | FL_PON_MASK) : (uint8_t)(r & ~FL_PON_MASK);
	return op2_spmi_write(FL_SID_PON, FL_PON_SPARE, &r, 1);
}

static bool
rails_set(bool on)
{
	bool ok = true;
	if (on) {
		(void)op2_rpm_set_voltage(RPM_RSC_BBYB, RPM_BBYB_ID, RPM_BBYB_UV);
		if (!op2_rpm_set_enable(RPM_RSC_BBYB, RPM_BBYB_ID, true)) {
			TSAY("OP2 TORCH: bbyb enable vote failed (continuing)");
			ok = false;
		}
		if (!pon_spare_set(true)) ok = false;
	} else {
		(void)op2_rpm_set_enable(RPM_RSC_BBYB, RPM_BBYB_ID, false);
		(void)pon_spare_set(false);
	}
	return ok;
}

/* Derived from live.dts qcom,leds@d300 and leds-qpnp-flash.c init_settings */
static bool
fl_init_settings(void)
{
	bool ok = true;
	ok = fl_rw(0x46, 0xE0, 0x60) && ok;          /* module default/disabled */
	ok = fl_rw(0x47, 0xC0, 0x00) && ok;          /* strobe off */
	ok = fl_rw(0x48, 0x03, 0x00) && ok;          /* safety timer mode (flash only) */
	ok = fl_rw(0x4A, 0x03, 0x03) && ok;          /* headroom 500 mV: 500/100 - 2 = 3 */
	ok = fl_rw(0x4B, 0x03, 0x03) && ok;          /* startup delay 128 us -> 3 */
	ok = fl_rw(0x44, 0x7F, (uint8_t)(200 * 0x4F / 1000)) && ok; /* clamp 200 mA */
	ok = fl_rw(0x4F, 0xC0, 0x40) && ok;          /* VREG OK force (pmic-charger-support) */
	ok = fl_rw(0x51, 0x80, 0x80) && ok;          /* fault/self-check enable */
	ok = fl_rw(0x4C, 0xE0, 0x20) && ok;          /* mask module ctrl2 */
	cfg_done = ok;
	return ok;
}

static bool
torch_hw_set(uint32_t permille)
{
	uint16_t b = FL_BASE;

	if (permille == 0) {
		if (hw_permille == 0 && !hw_reg_on) return true;   /* nothing on: touch nothing */
		(void)fl_rw(b + 0x47, 0xC0, 0x00);                 /* strobe off */
		IOSleep(3);                                        /* >= 2160 us ramp-down */
		(void)fl_rw(b + 0x5C, 0x81, 0x01);
		(void)fl_rw(b + 0x5D, 0x81, 0x01);
		(void)fl_rw(b + 0xD0, 0xFF, 0xA5);                 /* unlock */
		(void)fl_rw(b + 0xE4, 0x03, 0x03);                 /* torch mode disable */
		(void)fl_rw(b + 0x46, 0xE0, 0x60);                 /* module ctrl default */
		(void)fl_rw(b + 0x42, 0x7F, 0x00);
		(void)fl_rw(b + 0x43, 0x7F, 0x00);
		rails_set(false);
		hw_reg_on = false;
		hw_permille = 0;
		on_ticks = 0;
		uint8_t st = 0, mod = 0;
		(void)op2_spmi_read(FL_SID_FLASH, b + 0x47, &st, 1);
		(void)op2_spmi_read(FL_SID_FLASH, b + 0x46, &mod, 1);
		TSAY("OP2 TORCH: off (strobe=0x%02x mod=0x%02x)", st, mod);
		return true;
	}

	uint8_t code = (uint8_t)((permille * (uint32_t)max_code + 500) / 1000);
	if (code < 1) code = 1;
	if (code > 15) code = 15;

	if (!rails_set(true)) {
		/* retry next tick; do not leave half-powered */
	}
	hw_reg_on = true;
	if (!cfg_done && !fl_init_settings()) {
		if (++apply_fails < 5 || apply_fails % 20 == 0) TSAY("OP2 TORCH: init settings failed (retry #%u)", apply_fails);
		return false;
	}

	(void)fl_rw(b + 0xD0, 0xFF, 0xA5);                     /* secure unlock */
	(void)fl_rw(b + 0xE4, 0x03, 0x00);                     /* torch mode enable */
	(void)fl_rw(b + 0x42, 0x7F, code);                     /* LED0 torch current code */
	(void)fl_rw(b + 0x43, 0x7F, code);                     /* LED1 torch current code */
	(void)fl_rw(b + 0x41, 0x7F, 0x0F);                     /* torch max current level = 15 */
	(void)fl_rw(b + 0x46, 0xE0, 0x80);                     /* module enable */
	(void)fl_rw(b + 0x5C, 0x81, 0x81);                     /* headroom sense ch0 */
	(void)fl_rw(b + 0x5D, 0x81, 0x81);                     /* headroom sense ch1 */
	bool ok = fl_rw(b + 0x47, 0xC0, 0xC0);                 /* strobe LED0 + LED1 (torch) */

	if (!ok) {
		if (++apply_fails < 5 || apply_fails % 20 == 0) TSAY("OP2 TORCH: strobe write failed (retry)");
		return false;
	}
	if (hw_permille != permille || apply_fails != 0) {
		uint8_t st = 0, mod = 0, c0 = 0;
		(void)op2_spmi_read(FL_SID_FLASH, b + 0x47, &st, 1);
		(void)op2_spmi_read(FL_SID_FLASH, b + 0x46, &mod, 1);
		(void)op2_spmi_read(FL_SID_FLASH, b + 0x42, &c0, 1);
		TSAY("OP2 TORCH: ON level=%u/1000 code=%u (0x47=0x%02x 0x46=0x%02x 0x42=0x%02x)", permille, code, st, mod, c0);
	}
	apply_fails = 0;
	hw_permille = permille;
	return true;
}

static void torch_thread(void *param, wait_result_t wr) __attribute__((noreturn));

static void
torch_thread(__unused void *param, __unused wait_result_t wr)
{
	for (;;) {
		IOSleep(50);
		lck_mtx_lock(torch_mtx);
		uint32_t want = want_permille;
		if (hw_permille != 0 && want != 0) {
			if (++on_ticks >= max_on_ticks) {
				want_permille = 0;
				off_latched = true;
				want = 0;
				TSAY("OP2 TORCH: auto-off after max duration; write 0 to re-enable");
			}
		} else if (want == 0) {
			on_ticks = 0;
		}
		lck_mtx_unlock(torch_mtx);

		if (want != hw_permille || (want != 0 && on_ticks == 1)) {
			(void)torch_hw_set(want);
		}
	}
}

static int
torch_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return torch_mtx ? 0 : ENXIO;
}

static int
torch_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static int
torch_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	if (uio_resid(uio) < (user_ssize_t)sizeof(uint32_t)) return EINVAL;
	uint32_t v;
	lck_mtx_lock(torch_mtx);
	v = want_permille;
	lck_mtx_unlock(torch_mtx);
	return uiomove((const char *)&v, (int)sizeof(v), uio);
}

static void
torch_set_permille(uint32_t v)
{
	if (v > 1000) v = 1000;
	lck_mtx_lock(torch_mtx);
	if (v == 0) {
		want_permille = 0;
		off_latched = false;
	} else if (!off_latched) {
		want_permille = v;
	}
	lck_mtx_unlock(torch_mtx);
}

static int
torch_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	user_ssize_t n = uio_resid(uio);
	if (n <= 0 || n > 64) return EINVAL;
	char buf[65];
	int rc = uiomove(buf, (int)n, uio);
	if (rc != 0) return rc;
	buf[n] = '\0';

	bool is_ascii = true;
	for (user_ssize_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)buf[i];
		if (c < 0x20 || c > 0x7e) { is_ascii = false; break; }
	}
	if (!is_ascii) {
		if (n != (user_ssize_t)sizeof(uint32_t)) return EINVAL;
		uint32_t v = 0;
		memcpy(&v, buf, sizeof(v));
		torch_set_permille(v);
		return 0;
	}
	/* trim whitespace */
	char *s = buf;
	while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
	char *e = s + strlen(s);
	while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n' || e[-1] == '\r')) *--e = '\0';

	if (strcmp(s, "on") == 0 || strcmp(s, "1") == 0) {
		torch_set_permille(1000);
	} else if (strcmp(s, "off") == 0 || strcmp(s, "0") == 0) {
		torch_set_permille(0);
	} else {
		long v = 0;
		if (*s < '0' || *s > '9') return EINVAL;
		for (char *p = s; *p; p++) {
			if (*p < '0' || *p > '9') return EINVAL;
			v = v * 10 + (*p - '0');
			if (v > 1000) return EINVAL;
		}
		torch_set_permille((uint32_t)v);
	}
	return 0;
}

static const struct cdevsw torch_cdevsw = {
	.d_open = torch_open, .d_close = torch_close, .d_read = torch_read, .d_write = torch_write, .d_ioctl = eno_ioctl,
	.d_stop = eno_stop, .d_reset = eno_reset, .d_ttys = NULL, .d_select = eno_select, .d_mmap = eno_mmap,
	.d_strategy = eno_strat, .d_reserved_1 = eno_getc, .d_reserved_2 = eno_putc, .d_type = 0,
};

void op2_torch_init(void);

void
op2_torch_init(void)
{
	int on = 1, ms = 180000, code = 10;
	PE_parse_boot_argn("op2torch", &on, sizeof(on));
	if (!on) {
		TSAY("OP2 TORCH: off (op2torch=0)");
		return;
	}
	if (PE_parse_boot_argn("op2torchmaxsec", &ms, sizeof(ms))) {
		if (ms < 10) ms = 10;
		if (ms > 600) ms = 600;
	}
	max_on_ticks = (uint32_t)ms * 20 / 1000;
	if (PE_parse_boot_argn("op2torchcode", &code, sizeof(code))) {
		if (code < 1) code = 1;
		if (code > 15) code = 15;
	}
	max_code = code;

	lck_grp_t *grp = lck_grp_alloc_init("op2_torch", LCK_GRP_ATTR_NULL);
	torch_mtx = grp ? lck_mtx_alloc_init(grp, LCK_ATTR_NULL) : NULL;
	if (!torch_mtx) return;
	int major = cdevsw_add(-1, &torch_cdevsw);
	if (major < 0 || !devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "op2torch")) {
		TSAY("OP2 TORCH: failed to create /dev/op2torch");
		return;
	}
	thread_t th = NULL;
	if (kernel_thread_start(torch_thread, NULL, &th) == KERN_SUCCESS && th) {
		thread_deallocate(th);
	}
	TSAY("OP2 TORCH: /dev/op2torch ready (code=%d, max on %d s)", max_code, ms / 1000);
}

#endif /* ARM64_BOARD_CONFIG_MSM8994 */
