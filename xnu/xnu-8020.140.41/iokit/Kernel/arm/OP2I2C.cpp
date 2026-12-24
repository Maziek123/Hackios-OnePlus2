/*
 * Polled BLSP1 QUP2 I2C master for OnePlus 2 (MSM8994) + Synaptics S3320 probe.
 *
 * Touch controller: Synaptics S3320 (RMI4) at 7-bit addr 0x20 on i2c_2
 * (BLSP1 QUP2, base 0xf9924000, 400 kHz from 19.2 MHz XO-derived core clk).
 * I2C pins GPIO 6 (SDA) / GPIO 7 (SCL), func 3. ATTN on GPIO 96.
 * Reference: OnePlusOSS android_kernel_oneplus_msm8994 (5.1.1):
 *   drivers/i2c/busses/i2c-qup.c (QUP programming),
 *   drivers/clk/qcom/clock-gcc-8994.c + clock-local2.c (GCC CBCR/RCG),
 *   arch/arm64/boot/dts/14049_HW_14 device trees (bus/pins/GPIOs).
 *
 * iOS 15 (I9 step D5, 2026-12-05): main's driver as it was, minus the chin Home key (GPIO 41/89/90 setup and the GPIO 90
 * poll), which OP2Buttons.cpp owns on this branch.
 *
 * Stage 1: pinmux + clocks + QUP init + RMI4 PDT/F01/F11 probe, all polled
 * (no interrupts). Evidence goes to the kernel log (ramoops).
 *
 * 2026-12-08 (capkeys): the two capacitive keys either side of the chin Home key are NOT on the S3320. They are a
 * separate Synaptics S1302 (RMI4 0D key controller, "touchkey,s1302") at 7-bit 0x20 on i2c_6 = BLSP1 QUP6
 * (0xf9928000, pins GPIO 27/28 func 3, ATTN GPIO 67 active low). OnePlusOSS 5.1.1
 * drivers/input/touchscreen/synaptics_driver_s1302.c: F01 data at page 0 0x13 (status) / 0x14 (irq, bit 0x10 =
 * keys); key state = page 2 register 0x00: bit0 BACK, bit1 MENU/recent (driver text: menu key on the left by
 * default), bit2 HOME (KEY_HOMEPAGE channel, unused on OnePlus 2 as far as known). Read here in the same poll
 * thread; any of the keys in op2capkeyhome (default 7 = all) acts as Home. op2capkeys=0 off, 1 on (default), 2 on
 * without the "finger on the touchscreen" rejection. Read-only apart from the RMI4 page-select register (0xFF, as
 * Linux does on every key interrupt) and, only if F01 ctrl0 shows the chip asleep, Linux's own resume value 0x80.
 */

#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_MSM8994)
#include <IOKit/IOService.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" void op2_digitizer_post(uint32_t touchDown, uint32_t x_fp16, uint32_t y_fp16, uint32_t z_raw);
extern "C" void op2_home_button_post(uint32_t down);
extern "C" void op2_screen_user_input(void);    /* OP2Framebuffer: a real touch, the idle timer may turn the screen off */
extern "C" bool op2_fb_is_power_off(void);
extern "C" bool op2_fb_ios_asleep(void);   /* OP2Framebuffer: iOS asked for display sleep (op2fb_keepon keeps it lit) */
extern "C" uint64_t op2_fb_get_last_kick(void);
extern "C" void op2_keep(const char *fmt, ...) __printflike(1, 2);

/* Physical bases (MSM8994) */
#define OP2_QUP2_PHYS           0xf9924000ULL
#define OP2_QUP2_SIZE           0x1000
#define OP2_QUP6_PHYS           0xf9928000ULL   /* BLSP1 QUP6 = i2c_6: S1302 cap keys @0x20, VL6180 ToF @0x29 */
#define OP2_QUP6_SIZE           0x1000
#define OP2_GCC_PHYS            0xfc400000ULL
#define OP2_GCC_SIZE            0x2000
#define OP2_TLMM_PHYS           0xfd510000ULL
#define OP2_TLMM_SIZE           0x4000

/* GCC registers (clock-gcc-8994.c) */
#define OP2_GCC_BLSP1_AHB_CBCR          0x05C4
#define OP2_GCC_BLSP1_QUP2_I2C_CBCR     0x06C8
#define OP2_GCC_BLSP1_QUP2_I2C_CMD_RCGR 0x06E0
#define OP2_GCC_BLSP1_QUP2_I2C_CFG_RCGR 0x06E4
#define OP2_GCC_BLSP1_QUP6_I2C_CBCR     0x08C8   /* clock-gcc-8994.c BLSP1_QUP6_I2C_APPS_CBCR */
#define OP2_GCC_BLSP1_QUP6_I2C_CMD_RCGR 0x08E0
#define OP2_GCC_BLSP1_QUP6_I2C_CFG_RCGR 0x08E4
/* 2026-12-16: loudspeaker amplifier TFA9890 @0x36 on i2c_5 = BLSP2 QUP5, pins GPIO 83/84 func 3 (docs/SOUND-PLAN.md) */
#define OP2_QUP_AMP_PHYS                0xf9967000ULL
#define OP2_GCC_BLSP2_AHB_CBCR          0x0944
#define OP2_GCC_BLSP2_QUP5_I2C_CBCR     0x0B88
#define OP2_GCC_BLSP2_QUP5_I2C_CFG_RCGR 0x0BA4
#define OP2_GCC_BRANCH_ENA_VOTE         0x1484
#define OP2_GCC_VOTE_BLSP2_AHB          (1U << 15)
#define OP2_TFA_ADDR                    0x36
#define OP2_GCC_CBCR_ENABLE             (1U << 0)
#define OP2_GCC_CBCR_CLK_OFF            (1U << 31)

/* TLMM (pinctrl-msm-tlmm.c, 8974 family: gp offset 0x1000, stride 0x10) */
#define OP2_TLMM_GP_OFF(pin)    (0x1000 + (pin) * 0x10)
#define OP2_TLMM_CFG(pin)       (OP2_TLMM_GP_OFF(pin) + 0x0)
#define OP2_TLMM_INOUT(pin)     (OP2_TLMM_GP_OFF(pin) + 0x4)
#define OP2_TLMM_CFG_FUNC_SHFT  2
#define OP2_TLMM_CFG_DRV_SHFT   6

/* QUP registers (i2c-qup.c) */
enum {
	kQupConfig       = 0x00,
	kQupState        = 0x04,
	kQupIoMode       = 0x08,
	kQupSwReset      = 0x0C,
	kQupOperational  = 0x18,
	kQupErrorFlags   = 0x1C,
	kQupErrorFlagsEn = 0x20,
	kQupOutFifoCnt   = 0x10C,
	kQupOutFifoBase  = 0x110,
	kQupMxReadCnt    = 0x208,
	kQupInFifoCnt    = 0x214,
	kQupInFifoBase   = 0x218,
	kQupI2cClkCtl    = 0x400,
	kQupI2cStatus    = 0x404,
};

enum {
	kQupResetState   = 0,
	kQupRunState     = 1,
	kQupPauseState   = 3,
	kQupStateMask    = 3,
	kQupStateValid   = 1U << 2,
	kQupOpReset      = 0xFF0,
	kQupI2cStatReset = 0xFFFFFC,
	kQupOutSvc       = 1U << 8,
	kQupInSvc        = 1U << 9,
	kQupMxInputDone  = 1U << 11,
	kQupPackEn       = 1U << 15,
	kQupUnpackEn     = 1U << 14,
	kQupMiniCoreI2c  = 2U << 8,
	kQupNVal         = 0xF,
	kQupOutStart     = 1U << 8,
	kQupOutData      = 2U << 8,
	kQupOutStop      = 3U << 8,
	kQupOutRec       = 4U << 8,
	kQupI2cNack      = 1U << 3,
	kQupInNotEmpty   = 1U << 5,
	kQupErrEn        = 0x7C,
	kI2cStatBusActive = 1U << 8,
	kI2cStatErrMask  = 0x38000FC,
};

/* 400 kHz from 19.2 MHz: fs_div = (19200000/400000/2)-3 = 21, hs_div = 3 */
#define OP2_QUP_CLK_CTL_400K    ((3U << 8) | 21U)
#define OP2_QUP_CLK_CTL_100K    ((3U << 8) | 93U)   /* Android's speed for the amplifier */
#define OP2_SYNA_ADDR           0x20
#define OP2_S1302_ADDR          0x20   /* same 7-bit address, other bus (QUP6) */
#define OP2_S1302_ATTN_GPIO     67

class OP2I2C : public IOService {
	OSDeclareDefaultStructors(OP2I2C);

	volatile uint32_t *fQup;
	volatile uint32_t *fGcc;
	volatile uint32_t *fTlmm;
	volatile uint32_t *fQup6;      /* S1302 cap keys; NULL when off */
	volatile uint32_t *fQupAmp;    /* loudspeaker amplifier; NULL when off */
	void ampProbe(void);
	bool ampBus(bool on);
	int  ampRd(uint8_t reg);
	bool ampWr(uint8_t reg, uint16_t v);
public:
	int  ampOn(void);
	void ampOff(void);
private:
	bool fCapOn;
	uint32_t fQFail, fQFailA, fQFailB;   /* 2026-12-08: last qupWrRd failure: step (1 RUN1, 2 PAUSE, 3 RUN2, 4 I2C_STATUS, 5 ERROR_FLAGS, 6 timeout, 7 IN underrun) and its registers */
	uint8_t fCapF01Data;           /* S1302 F01 data base, page 0 (0x13 on OnePlus 2) */
	uint8_t fCapF01Ctrl;

	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;

	static inline uint32_t rd(volatile uint32_t *b, uint32_t off);
	static inline void wr(volatile uint32_t *b, uint32_t off, uint32_t v);
	bool gccBranchOn(uint32_t cbcr);
	bool qupPollState(volatile uint32_t *q, uint32_t want);
	bool qupSetState(volatile uint32_t *q, uint32_t state);
	void qupReset(volatile uint32_t *q);
	/* Combined write-then-read (repeated START, no STOP between).
	 * Returns 0 on success, 1 on NACK (no device), -1 on HW error. q NULL = QUP2 (S3320). */
	int qupWrRd(uint8_t addr, const uint8_t *wbuf, uint32_t wlen,
	    uint8_t *rbuf, uint32_t rlen, volatile uint32_t *q = NULL);
	int synaRead(uint8_t reg, uint8_t *buf, uint32_t len);
	int synaWrite(uint8_t reg, uint8_t val);
	void synaProbe(void);
	bool synaInit(void);
	int capRead(uint8_t reg, uint8_t *buf, uint32_t len);
	int capWrite(uint8_t reg, uint8_t val);
	int capReadKeys(uint8_t *keys);
	bool capInit(void);
	void pollLoop(void) __attribute__((noreturn));
	static void pollThread(void *param, wait_result_t res) __attribute__((noreturn));
};

OSDefineMetaClassAndStructors(OP2I2C, IOService);

uint32_t
OP2I2C::rd(volatile uint32_t *b, uint32_t off)
{
	__asm__ volatile("dsb sy" ::: "memory");
	return b[off / 4];
}

void
OP2I2C::wr(volatile uint32_t *b, uint32_t off, uint32_t v)
{
	b[off / 4] = v;
	__asm__ volatile("dsb sy" ::: "memory");
}

bool
OP2I2C::gccBranchOn(uint32_t cbcr)
{
	uint32_t v = rd(fGcc, cbcr);
	IOLog("OP2I2C: GCC CBCR 0x%x before 0x%08x\n", cbcr, v);
	wr(fGcc, cbcr, v | OP2_GCC_CBCR_ENABLE);
	for (int i = 0; i < 1000; i++) {
		v = rd(fGcc, cbcr);
		if ((v & OP2_GCC_CBCR_CLK_OFF) == 0) {
			IOLog("OP2I2C: GCC CBCR 0x%x on (0x%08x)\n", cbcr, v);
			return true;
		}
		IOSleep(1);
	}
	IOLog("OP2I2C: GCC CBCR 0x%x stuck OFF (0x%08x)\n", cbcr, v);
	return false;
}

/*
 * The loudspeaker amplifier (TFA9890 on its own bus). One caller at a time: first start(), later only the sound thread.
 * Its permanent memory (registers 0x0b, 0x62, 0x80) is never written.
 */
bool
OP2I2C::ampBus(bool on)
{
	if (!on) {
		wr(fGcc, OP2_GCC_BLSP2_QUP5_I2C_CBCR, rd(fGcc, OP2_GCC_BLSP2_QUP5_I2C_CBCR) & ~OP2_GCC_CBCR_ENABLE);
		wr(fGcc, OP2_GCC_BRANCH_ENA_VOTE, rd(fGcc, OP2_GCC_BRANCH_ENA_VOTE) & ~OP2_GCC_VOTE_BLSP2_AHB);
		return true;
	}
	uint32_t rcg = rd(fGcc, OP2_GCC_BLSP2_QUP5_I2C_CFG_RCGR), ahb = 0;
	if (!fQupAmp || (rcg & 0x71F) > 1) {        /* source XO, divider 1: 19.2 MHz */
		op2_keep("OP2I2C: amplifier: bus clock setting 0x%x is not 19.2 MHz", rcg);
		return false;
	}
	wr(fGcc, OP2_GCC_BRANCH_ENA_VOTE, rd(fGcc, OP2_GCC_BRANCH_ENA_VOTE) | OP2_GCC_VOTE_BLSP2_AHB);
	for (int i = 0; i < 100; i++) {
		ahb = rd(fGcc, OP2_GCC_BLSP2_AHB_CBCR);
		if (!(ahb & OP2_GCC_CBCR_CLK_OFF)) {
			break;
		}
		IOSleep(1);
	}
	if ((ahb & OP2_GCC_CBCR_CLK_OFF) || !gccBranchOn(OP2_GCC_BLSP2_QUP5_I2C_CBCR)) {
		op2_keep("OP2I2C: amplifier: bus clock does not start (0x%x)", ahb);
		ampBus(false);
		return false;
	}
	for (int pin = 83; pin <= 84; pin++) {      /* function 3, 2 mA, no pull */
		wr(fTlmm, OP2_TLMM_CFG(pin), (rd(fTlmm, OP2_TLMM_CFG(pin)) & ~0x3FFU) | (3U << OP2_TLMM_CFG_FUNC_SHFT));
	}
	return true;
}

/* -1 = failed */
int
OP2I2C::ampRd(uint8_t reg)
{
	uint8_t v[2] = { 0, 0 };
	return qupWrRd(OP2_TFA_ADDR, &reg, 1, v, 2, fQupAmp) == 0 ? (v[0] << 8 | v[1]) : -1;
}

bool
OP2I2C::ampWr(uint8_t reg, uint16_t v)
{
	uint8_t b[3] = { reg, (uint8_t)(v >> 8), (uint8_t)v };
	return qupWrRd(OP2_TFA_ADDR, b, 3, NULL, 0, fQupAmp) == 0;
}

/*
 * On, without the chip's own sound processor and with its voltage booster off: Linux's tfa989x.c, TFA9890. Quieter than
 * Android, and the chip does not watch the loudspeaker: op2_snd_core.h limits the level. The sound clock must run.
 */
int
OP2I2C::ampOn(void)
{
	int rc = 1, v, st = 0;
	if (!ampBus(true)) {
		return 1;
	}
	if ((v = ampRd(0x03)) < 0 || (v & 0xff) != 0x80) {
		op2_keep("OP2I2C: amplifier: revision 0x%x", v);
		rc = 2;
	} else if (!ampWr(0x09, 0x0002)) {                               /* reset its registers */
		rc = 3;
	} else {
		IOSleep(2);
		bool ok = ampWr(0x40, 0x5a6b) && (v = ampRd(0x59)) >= 0 && ampWr(0x59, (uint16_t)(v | 3)) &&
		    ampWr(0x40, 0) && ampWr(0x46, 0x7be1);
		ok = ok && (v = ampRd(0x04)) >= 0 && ampWr(0x04, (uint16_t)((v & 0x0f3f) | 0x8000));   /* 48 kHz, left input, direct */
		ok = ok && (v = ampRd(0x0a)) >= 0 && ampWr(0x0a, (uint16_t)((v & ~0x7e00) | 0x0200));  /* 8 ohm, booster follows */
		ok = ok && (v = ampRd(0x09)) >= 0 && ampWr(0x09, (uint16_t)((v & ~0x005c) | 0x0001));  /* all off, still asleep */
		/* nothing is switched on unless the booster and the chip's own processor really are off */
		ok = ok && (v = ampRd(0x09)) >= 0 && (v & 0x005d) == 0x0001;
		ok = ok && ampWr(0x09, (uint16_t)(v & ~0x0001));              /* wake */
		for (int i = 0; ok && i < 50; i++) {                          /* its clock follows ours */
			st = ampRd(0x00);
			if (st >= 0 && (st & 0x0002)) {
				break;
			}
			IOSleep(2);
		}
		if (!ok) {
			rc = 4;
		} else if (st < 0 || !(st & 0x0002)) {
			rc = 5;                                                   /* no sound clock */
		} else if (!ampWr(0x09, (uint16_t)((v & ~0x0001) | 0x0008))) { /* output on */
			rc = 6;
		} else {
			IOSleep(10);
			op2_keep("OP2I2C: amplifier on: status 0x%04x, 0x04=%04x 0x06=%04x 0x09=%04x 0x0a=%04x 0x80=%04x", ampRd(0x00),
			    ampRd(0x04), ampRd(0x06), ampRd(0x09), ampRd(0x0a), ampRd(0x80));
			rc = 0;
		}
	}
	if (rc) {
		op2_keep("OP2I2C: amplifier: switching on failed (%d), status 0x%x", rc, st);
		ampOff();
	}
	return rc;
}

void
OP2I2C::ampOff(void)
{
	int v = ampRd(0x09);
	bool ok = v >= 0 && ampWr(0x09, (uint16_t)(v & ~0x0008));
	IOSleep(2);
	ok = ok && ampWr(0x09, (uint16_t)((v & ~0x0008) | 0x0001));
	if (!ok) {
		op2_keep("OP2I2C: amplifier: switching off failed");
	}
	ampBus(false);
}

static OP2I2C *op2_amp_owner;

extern "C" int op2_amp_on(void);
extern "C" void op2_amp_off(void);
int
op2_amp_on(void)
{
	return op2_amp_owner ? op2_amp_owner->ampOn() : -1;
}

void
op2_amp_off(void)
{
	if (op2_amp_owner) {
		op2_amp_owner->ampOff();
	}
}

/* At start: reads revision and status, writes nothing to the amplifier. op2adsp=0 skips it. */
void
OP2I2C::ampProbe(void)
{
	uint32_t on = 1;
	PE_parse_boot_argn("op2adsp", &on, sizeof(on));
	fQupAmp = on ? (volatile uint32_t *)ml_io_map(OP2_QUP_AMP_PHYS, 0x1000) : NULL;
	if (!fQupAmp || !ampBus(true)) {
		return;
	}
	int rev = ampRd(0x03), st = ampRd(0x00);
	ampBus(false);
	op2_keep("OP2I2C: amplifier TFA9890: revision 0x%04x (expected 0x0080), status 0x%04x", rev, st);
	if (rev >= 0 && (rev & 0xff) == 0x80) {
		op2_amp_owner = this;
	}
}

bool
OP2I2C::qupPollState(volatile uint32_t *q, uint32_t want)
{
	for (int i = 0; i < 2000; i++) {
		uint32_t s = rd(q, kQupState);
		if ((s & kQupStateValid) && ((s & kQupStateMask) == want)) {
			return true;
		}
		if ((i & 0xFF) == 0xFF) {
			IOSleep(1);
		}
	}
	return false;
}

bool
OP2I2C::qupSetState(volatile uint32_t *q, uint32_t state)
{
	wr(q, kQupState, state);
	return qupPollState(q, state);
}

void
OP2I2C::qupReset(volatile uint32_t *q)
{
	wr(q, kQupSwReset, 1);
	qupPollState(q, kQupResetState);
	wr(q, kQupConfig, 0);
	wr(q, kQupOperational, kQupOpReset);
	wr(q, kQupErrorFlagsEn, kQupErrEn);
	wr(q, kQupConfig, kQupMiniCoreI2c | kQupNVal);
	wr(q, kQupI2cClkCtl, 0);
	wr(q, kQupI2cStatus, kQupI2cStatReset);
}

int
OP2I2C::qupWrRd(uint8_t addr, const uint8_t *wbuf, uint32_t wlen,
    uint8_t *rbuf, uint32_t rlen, volatile uint32_t *q)
{
	uint16_t entries[40];
	uint32_t n = 0;

	if (q == NULL) {
		q = fQup;
	}
	if (wlen + rlen + 4 > sizeof(entries) / sizeof(entries[0])) {
		return -1;
	}
	/* Write phase: START+W, DATA..., last DATA (rd follows) or STOP */
	entries[n++] = (uint16_t)(kQupOutStart | (uint16_t)(addr << 1));
	for (uint32_t i = 0; i < wlen; i++) {
		uint16_t tag = kQupOutData;
		if (i == wlen - 1 && rlen == 0) {
			tag = kQupOutStop;
		}
		entries[n++] = (uint16_t)(tag | wbuf[i]);
	}
	/* Read phase: START+R, REC+len */
	if (rlen > 0) {
		entries[n++] = (uint16_t)(kQupOutStart | (uint16_t)(addr << 1) | 1);
		entries[n++] = (uint16_t)(kQupOutRec | (rlen & 0xFF));
	}

	qupReset(q);
	wr(q, kQupIoMode, kQupPackEn | kQupUnpackEn);
	if (rlen > 0) {
		wr(q, kQupMxReadCnt, rlen);
	}
	if (!qupSetState(q, kQupRunState)) {
		fQFail = 1; fQFailA = rd(q, kQupState); fQFailB = rd(q, kQupErrorFlags);
		IOLog("OP2I2C: RUN(1) failed, state 0x%x\n",
		    rd(q, kQupState));
		return -1;
	}
	wr(q, kQupI2cClkCtl, q == fQupAmp ? OP2_QUP_CLK_CTL_100K : OP2_QUP_CLK_CTL_400K);
	if (!qupSetState(q, kQupPauseState)) {
		fQFail = 2; fQFailA = rd(q, kQupState); fQFailB = rd(q, kQupErrorFlags);
		IOLog("OP2I2C: PAUSE failed, state 0x%x\n",
		    rd(q, kQupState));
		return -1;
	}
	/* Fill OUT FIFO: two 16-bit entries per 32-bit write, low first */
	for (uint32_t i = 0; i < n; i += 2) {
		uint32_t w = entries[i];
		if (i + 1 < n) {
			w |= (uint32_t)entries[i + 1] << 16;
		}
		wr(q, kQupOutFifoBase, w);
	}
	if (!qupSetState(q, kQupRunState)) {
		fQFail = 3; fQFailA = rd(q, kQupState); fQFailB = rd(q, kQupErrorFlags);
		IOLog("OP2I2C: RUN(2) failed, state 0x%x\n",
		    rd(q, kQupState));
		return -1;
	}

	/* Poll completion: service flags or bus idle; watch error regs */
	uint32_t want = (rlen > 0) ? (kQupMxInputDone | kQupInSvc) : kQupOutSvc;
	bool done = false;
	uint32_t istatus = 0, estatus = 0, op = 0;
	for (int i = 0; i < 500; i++) {
		istatus = rd(q, kQupI2cStatus);
		estatus = rd(q, kQupErrorFlags);
		op = rd(q, kQupOperational);
		if (istatus & kI2cStatErrMask) {
			break;
		}
		if (estatus & 0x7F) {
			break;
		}
		if (op & want) {
			done = true;
			break;
		}
		IOSleep(1);
	}
	/* Ack (W1C) service flags */
	wr(q, kQupOperational, kQupOutSvc | kQupInSvc);
	if (istatus & kI2cStatErrMask) {
		fQFail = 4; fQFailA = istatus; fQFailB = estatus;
		IOLog("OP2I2C: I2C_STATUS error 0x%08x (NACK=%d)\n",
		    istatus, (estatus & kQupI2cNack) != 0);
		/* 2026-12-08: I2C_STATUS bit 3 is PACKET_NACKED (i2c-msm-v2.h); ERROR_FLAGS can stay 0 with it (QUP6) */
		return ((estatus & kQupI2cNack) || (istatus & 0x8)) ? 1 : -1;
	}
	if (estatus & 0x7F) {
		fQFail = 5; fQFailA = istatus; fQFailB = estatus;
		IOLog("OP2I2C: QUP ERROR_FLAGS 0x%08x (NACK=%d)\n",
		    estatus, (estatus & kQupI2cNack) != 0);
		return (estatus & kQupI2cNack) ? 1 : -1;
	}
	if (!done) {
		fQFail = 6; fQFailA = op; fQFailB = istatus;
		IOLog("OP2I2C: timeout op=0x%x istatus=0x%x\n", op, istatus);
		return -1;
	}

	/* Drain IN FIFO (UNPACK strips tags; 2 bytes per word) */
	if (rlen > 0) {
		uint32_t pos = 0;
		uint32_t dval = 0;
		for (uint32_t i = 0; i < rlen; i++) {
			if ((i & 1) == 0) {
				if ((rd(q, kQupOperational) & kQupInNotEmpty) == 0) {
					fQFail = 7; fQFailA = i; fQFailB = rlen;
					IOLog("OP2I2C: IN FIFO underrun at %u/%u\n",
					    i, rlen);
					return -1;
				}
				dval = rd(q, kQupInFifoBase);
				rbuf[pos++] = (uint8_t)(dval & 0xFF);
			} else {
				rbuf[pos++] = (uint8_t)((dval >> 16) & 0xFF);
			}
		}
	}
	return 0;
}

int
OP2I2C::synaRead(uint8_t reg, uint8_t *buf, uint32_t len)
{
	return qupWrRd(OP2_SYNA_ADDR, &reg, 1, buf, len);
}

int
OP2I2C::synaWrite(uint8_t reg, uint8_t val)
{
	uint8_t w[2] = { reg, val };
	return qupWrRd(OP2_SYNA_ADDR, w, 2, NULL, 0);
}

/* S1302 cap keys on QUP6 (see the header comment) */
int
OP2I2C::capRead(uint8_t reg, uint8_t *buf, uint32_t len)
{
	return qupWrRd(OP2_S1302_ADDR, &reg, 1, buf, len, fQup6);
}

int
OP2I2C::capWrite(uint8_t reg, uint8_t val)
{
	uint8_t w[2] = { reg, val };
	return qupWrRd(OP2_S1302_ADDR, w, 2, NULL, 0, fQup6);
}

/* Key state as Linux int_key() reads it: page 2, register 0x00; page 0 again after. 0 ok, else the failing rc. */
int
OP2I2C::capReadKeys(uint8_t *keys)
{
	int rc = capWrite(0xFF, 0x02);
	if (rc != 0) {
		return rc;
	}
	int rr = capRead(0x00, keys, 1);
	int rb = capWrite(0xFF, 0x00);
	return (rr != 0) ? rr : rb;
}

bool
OP2I2C::capInit(void)
{
	fQup6 = NULL;
	fCapOn = false;
	fCapF01Data = 0x13;
	fCapF01Ctrl = 0;

	uint32_t mode = 1;
	PE_parse_boot_argn("op2capkeys", &mode, sizeof(mode));
	if (mode == 0) {
		IOLog("OP2I2C: capkeys off (op2capkeys=0)\n");
		return false;
	}
	volatile uint32_t *q6 = (volatile uint32_t *)ml_io_map(OP2_QUP6_PHYS, OP2_QUP6_SIZE);
	if (q6 == NULL) {
		IOLog("OP2I2C: capkeys: QUP6 mapping failed\n");
		return false;
	}

	/* Clock: the QUP2 path relies on the RCG left at XO 19.2 MHz (CFG 0); the 400 kHz divider assumes it. */
	uint32_t rcgCfg = rd(fGcc, OP2_GCC_BLSP1_QUP6_I2C_CFG_RCGR);
	uint32_t rcgCmd = rd(fGcc, OP2_GCC_BLSP1_QUP6_I2C_CMD_RCGR);
	IOLog("OP2I2C: capkeys: QUP6 RCG CFG=0x%x CMD=0x%x\n", rcgCfg, rcgCmd);
	if ((rcgCfg & 0x71F) != 0) {   /* SRC_SEL bits 8..10, SRC_DIV bits 0..4: not plain XO */
		IOLog("OP2I2C: capkeys: QUP6 RCG not XO/bypass, cap keys off (no clock writes)\n");
		return false;
	}
	if (!gccBranchOn(OP2_GCC_BLSP1_QUP6_I2C_CBCR)) {
		return false;
	}

	/* Pins GPIO 27/28 (i2c_6, msm8994-pinctrl.dtsi pmx_i2c_6: func 3, 2 mA, no pull). Only the function and pull
	 * fields are changed, and only if the function is not 3 yet (LK does not use this bus as far as known). */
	uint32_t c27 = rd(fTlmm, OP2_TLMM_CFG(27)), c28 = rd(fTlmm, OP2_TLMM_CFG(28));
	for (uint32_t pin = 27; pin <= 28; pin++) {
		uint32_t c = rd(fTlmm, OP2_TLMM_CFG(pin));
		if (((c >> OP2_TLMM_CFG_FUNC_SHFT) & 0xF) != 3) {
			wr(fTlmm, OP2_TLMM_CFG(pin), (c & ~0x3FU) | (3U << OP2_TLMM_CFG_FUNC_SHFT));
		}
	}
	uint32_t attn = rd(fTlmm, OP2_TLMM_INOUT(OP2_S1302_ATTN_GPIO)) & 1;
	IOLog("OP2I2C: capkeys: gpio27/28 CFG %08x/%08x -> %08x/%08x, ATTN67=%u\n", c27, c28,
	    rd(fTlmm, OP2_TLMM_CFG(27)), rd(fTlmm, OP2_TLMM_CFG(28)), attn);

	fQup6 = q6;
	IOLog("OP2I2C: capkeys: QUP6 IO_MODE=0x%x STATE=0x%x\n", rd(fQup6, kQupIoMode), rd(fQup6, kQupState));
	qupReset(fQup6);

	/* Page 0 (RMI4 page-select register 0xFF; Linux does the same in synaptics_read_register_map) */
	fQFail = 0; fQFailA = 0; fQFailB = 0;
	int rc = capWrite(0xFF, 0x00);
	/* 2026-12-08: the first boot saw a NACK at 7 s with the bus lines high: retry for ~1 s (a chip still starting) */
	for (int t = 0; rc != 0 && t < 5; t++) {
		IOSleep(200);
		rc = capWrite(0xFF, 0x00);
	}
	if (rc != 0) {
		/* who answers on this bus at all? (read-only probe: START+W, then START+R of one byte; the VL6180 laser
		 * sensor at 0x29 should). Lists the 7-bit addresses that ACK, into the kept log. */
		char found[160];
		size_t fl = 0;
		found[0] = '\0';
		for (uint8_t a = 0x08; a < 0x78; a++) {
			uint8_t b = 0;
			if (qupWrRd(a, NULL, 0, &b, 1, q6) == 0 && fl + 4 < sizeof(found)) {
				fl += (size_t)snprintf(found + fl, sizeof(found) - fl, " %02x", a);
			}
		}
		op2_keep("OP2I2C: capkeys: QUP6 bus scan, addresses that answer:%s", fl ? found : " none");
		IOLog("OP2I2C: capkeys: S1302 page-select rc=%d (1 = NACK: no chip / no pull-ups), cap keys off\n", rc);
		op2_keep("OP2I2C: capkeys: S1302 not answering on QUP6 (rc %d), off", rc);
		/* 2026-12-08: why, in the kept log (the console wraps before it is pulled) */
		op2_keep("OP2I2C: capkeys: fail step %u regs %08x/%08x; RCG CFG %x CMD %x CBCR %08x; gpio27/28 CFG %08x/%08x "
		    "IO %08x/%08x; ATTN67 %u; QUP6 STATE %x ERR %x I2C_STATUS %x",
		    fQFail, fQFailA, fQFailB, rcgCfg, rcgCmd, rd(fGcc, OP2_GCC_BLSP1_QUP6_I2C_CBCR),
		    rd(fTlmm, OP2_TLMM_CFG(27)), rd(fTlmm, OP2_TLMM_CFG(28)),
		    rd(fTlmm, OP2_TLMM_INOUT(27)), rd(fTlmm, OP2_TLMM_INOUT(28)), attn,
		    rd(fQup6, kQupState), rd(fQup6, kQupErrorFlags), rd(fQup6, kQupI2cStatus));
		fQup6 = NULL;
		return false;
	}
	/* PDT (S1302, Linux: 0xDD = "F11" 0D/2D, 0xE3 = F01, 0xE9 = F34; page 1 0xE9 = F51; dmesg on this phone:
	 * F11 q=95 c=6e ctrl=3d data=15) */
	uint8_t dDD[6] = { 0 }, dE3[6] = { 0 }, dE9[6] = { 0 };
	capRead(0xDD, dDD, 6);
	capRead(0xE3, dE3, 6);
	capRead(0xE9, dE9, 6);
	IOLog("OP2I2C: capkeys: PDT p0 DD=%02x %02x %02x %02x %02x fn=%02x E3=%02x %02x %02x %02x %02x fn=%02x "
	    "E9=%02x %02x %02x %02x %02x fn=%02x\n", dDD[0], dDD[1], dDD[2], dDD[3], dDD[4], dDD[5],
	    dE3[0], dE3[1], dE3[2], dE3[3], dE3[4], dE3[5], dE9[0], dE9[1], dE9[2], dE9[3], dE9[4], dE9[5]);
	if (dE3[5] == 0x01) {
		fCapF01Data = dE3[3];
		fCapF01Ctrl = dE3[2];
	} else {
		IOLog("OP2I2C: capkeys: no F01 at 0xE3, using Linux's fixed data base 0x13, no ctrl access\n");
	}
	/* Page 2 PDT (the key data's function; expect 0x1A = 0D buttons with data base 0x00) - reads only */
	uint8_t p2[6] = { 0 };
	if (capWrite(0xFF, 0x02) == 0) {
		capRead(0xE9, p2, 6);
		capWrite(0xFF, 0x00);
	}
	IOLog("OP2I2C: capkeys: PDT p2 E9=%02x %02x %02x %02x %02x fn=%02x\n", p2[0], p2[1], p2[2], p2[3], p2[4], p2[5]);

	uint8_t prod[11] = { 0 };
	if (dE3[5] == 0x01) {
		capRead((uint8_t)(dE3[0] + 11), prod, 10);   /* F01 query 11..20 = product id ("s1302") */
	}
	uint8_t st[2] = { 0xEE, 0xEE }, ctrl0 = 0xEE, keys = 0xEE;
	capRead(fCapF01Data, st, 2);                        /* status, irq (read clears the irq bits) */
	if (fCapF01Ctrl != 0) {
		capRead(fCapF01Ctrl, &ctrl0, 1);
	}
	int rk = capReadKeys(&keys);
	IOLog("OP2I2C: capkeys: S1302 prod=%.10s F01 data=%02x ctrl=%02x status=%02x irq=%02x ctrl0=%02x keys=%02x (rc %d)\n",
	    (const char *)prod, fCapF01Data, fCapF01Ctrl, st[0], st[1], ctrl0, keys, rk);

	/* Only write: if F01 ctrl0's sleep-mode bits (1..0) say "asleep", wake it with Linux's resume value 0x80
	 * (synaptics_ts_resume: F01 ctrl0 = 0x80 = normal operation + configured). Linux never writes it at probe. */
	/* 2026-12-08: also when F01 status bit 7 (UNCONFIGURED, after a reset) is set: the boot of 11:23 read status 81
	 * (reset + unconfigured) and ctrl0 00; Linux's resume value 0x80 sets CONFIGURED with normal operation. */
	if (fCapF01Ctrl != 0 && ctrl0 != 0xEE && ((ctrl0 & 0x03) != 0 || (st[0] != 0xEE && (st[0] & 0x80)))) {
		int rw = capWrite(fCapF01Ctrl, (uint8_t)((ctrl0 & ~0x03) | 0x80));
		uint8_t c2 = 0xEE, s2[2] = { 0xEE, 0xEE };
		capRead(fCapF01Ctrl, &c2, 1);
		capRead(fCapF01Data, s2, 2);
		IOLog("OP2I2C: capkeys: S1302 ctrl0 %02x status %02x: wrote %02x (rc %d), ctrl0 now %02x status %02x\n", ctrl0,
		    st[0], (ctrl0 & ~0x03) | 0x80, rw, c2, s2[0]);
		op2_keep("OP2I2C: capkeys: configured: ctrl0 %02x -> %02x (rc %d), status %02x -> %02x", ctrl0, c2, rw, st[0],
		    s2[0]);
	}
	op2_keep("OP2I2C: capkeys: S1302 '%.10s' on QUP6, F01 data %02x ctrl0 %02x status %02x, p2 fn %02x, keys %02x (rc %d)",
	    (const char *)prod, fCapF01Data, ctrl0, st[0], p2[5], keys, rk);
	fCapOn = (rk == 0);
	return fCapOn;
}

/* S3320 register map (fixed, from synaptics_driver_s3320.c) */
enum {
	kSynaF01Data = 0x04, /* data0=status, data1=irq flags */
	kSynaF01Ctrl = 0x0E, /* ctrl0=device control */
	kSynaF01Cmd  = 0x26, /* cmd0: 0x01 = soft reset */
	kSynaF12Data = 0x06, /* 8 bytes/finger, 10 fingers */
	kSynaF12Irq  = 0x04, /* F12 interrupt flag bit in data01 */
};

bool
OP2I2C::synaInit(void)
{
	/* Device control: normal operation + nosleep + configured (0x84).
	 * Writing the configured bit clears "reset occurred" status. */
	uint8_t ctrl0 = 0;
	if (synaRead(kSynaF01Ctrl, &ctrl0, 1) != 0) {
		IOLog("OP2I2C: init: ctrl0 read failed\n");
		return false;
	}
	uint8_t mode = (uint8_t)((ctrl0 & 0xF8) | 0x84);
	if (synaWrite(kSynaF01Ctrl, mode) != 0) {
		IOLog("OP2I2C: init: mode write failed\n");
		return false;
	}
	/* Clear pending interrupts, then enable all sources (0x7F) */
	uint8_t clr = 0;
	if (synaRead((uint8_t)(kSynaF01Data + 1), &clr, 1) != 0) {
		IOLog("OP2I2C: init: irq clear failed\n");
		return false;
	}
	if (synaWrite((uint8_t)(kSynaF01Ctrl + 1), 0x7F) != 0) {
		IOLog("OP2I2C: init: irq enable failed\n");
		return false;
	}
	uint8_t st[2] = { 0xA5, 0xA5 };
	if (synaRead(kSynaF01Data, st, 2) != 0) {
		IOLog("OP2I2C: init: status re-read failed\n");
		return false;
	}
	uint32_t attn = rd(fTlmm, OP2_TLMM_INOUT(96)) & 1;
	IOLog("OP2I2C: init done: ctrl0 %02x->%02x status=%02x irq=%02x ATTN=%u (want status 00 ATTN 1)\n",
	    ctrl0, mode, st[0], st[1], attn);
	return st[0] == 0;
}

void
OP2I2C::pollThread(void *param, wait_result_t res)
{
	(void)res;
	((OP2I2C *)param)->pollLoop();
}

void
OP2I2C::pollLoop(void)
{
	bool prevDown = false;
	bool homeTouch = false;
	/* 1885: narrow virtual Home strip along the very bottom center edge (glass bezel) */
	uint32_t kHomeStripY = 1885;
	PE_parse_boot_argn("op2_homey", &kHomeStripY, sizeof(kHomeStripY));
	/* Virtual Home strip is off by default (op2hs=1 turns it on): its bottom-center touches were swallowed as Home
	 * presses, which stopped Control Center from opening when swiping up from the bottom center (2026-12-23). */
	uint32_t homeStrip = 0;
	PE_parse_boot_argn("op2hs", &homeStrip, sizeof(homeStrip));
	IOLog("OP2I2C: virtual Home strip %s (y >= %u)\n", homeStrip ? "on" : "off", kHomeStripY);
	uint32_t lastX = 0, lastY = 0;
	uint32_t polls = 0, posts = 0, moveLogs = 0;
	uint32_t errCount = 0;
	/*
	 * Wake and unlock with one tap (boot-arg op2wakeunlock=0: off). While iOS has the display asleep (with
	 * op2fb_keepon the panel still shows the last frame, so it looks frozen) any touch is a Home press: it wakes the
	 * lock screen. iOS 12's lock screen wants a second Home press to open, and with touches not counted as activity
	 * it falls asleep again within seconds, so once iOS reports the display on (within 3 s of the tap) the second
	 * press is sent here, 0.6 s after the tap. Only after a tap-to-wake: Home presses on the strip stay single.
	 */
	uint32_t wakeUnlock = 1;
	PE_parse_boot_argn("op2wakeunlock", &wakeUnlock, sizeof(wakeUnlock));
	bool wokeByTap = false;            /* the current touch is a tap-to-wake */
	uint32_t unlockState = 0;          /* 1: second press pending, 2: its release at the next poll */
	uint32_t unlockPolls = 0;          /* polls since the tap-to-wake touch ended */

	/*
	 * Cap keys (S1302, capInit). A key change counts once two reads in a row agree (20 ms apart). Keys are read on
	 * the S1302's key interrupt bit (0x10), while any key is down, and every 0.5 s regardless (in case the bit is
	 * masked). op2capkeys=1: a key that goes down while a finger is on the touchscreen is ignored until it is
	 * released (LineageOS does the same: synaptics_input_event "Disable capacitive keys when user's finger is on
	 * touchscreen"); 2: no such rejection. A key held 10 s counts as stuck: Home is released and the key ignored
	 * until it reads up. Any key in op2capkeyhome (bit0 back, bit1 recent, bit2 the S1302's HOME channel) is Home.
	 */
	uint32_t capMode = 1;
	PE_parse_boot_argn("op2capkeys", &capMode, sizeof(capMode));
	uint32_t capHomeMask = 7;
	PE_parse_boot_argn("op2capkeyhome", &capHomeMask, sizeof(capHomeMask));
	static const char *const kCapName[3] = { "back", "recent", "home-ch" };
	uint8_t capRaw = 0, capStable = 0, capIgnored = 0;
	uint32_t capHeld[3] = { 0, 0, 0 };
	bool capHome = false, capWake = false, capNoIrqLogged = false;
	uint32_t capErrs = 0, capErrTotal = 0, capPresses = 0, capStatusLogs = 0, capEdgeKeeps = 0;
	uint8_t capLastStatus = 0xEE, capLastIrq = 0, capLastKeys = 0xEE;
	if (fCapOn) {
		IOLog("OP2I2C: capkeys on (mode %u, Home mask 0x%x)\n", capMode, capHomeMask);
	}

	/*
	 * 2026-12-08 (greyprobe): Setup's idle timer. Setup dims the screen (a 35% black layer over Hello: the "grey
	 * Hello") and then asks for display sleep about 60 s after backboardd starts, before anyone could touch it: our boot
	 * shows Hello ~50 s after backboardd, a real phone within seconds. Auto-Lock does not apply in Setup (Never in
	 * UserSettings.plist: still dimmed, logs/daily-20261208-131241.log). So until the first real touch or key press, a
	 * 20 ms tap in the top-right corner (status bar: no control there in Setup) every 15 s from 40 s to 600 s of uptime
	 * counts as user activity. op2nudge=0: off.
	 */
	uint32_t nudgeOn = 1;
	PE_parse_boot_argn("op2nudge", &nudgeOn, sizeof(nudgeOn));
	uint64_t nudgeLast = 0;
	uint32_t nudgeCount = 0;
	bool nudgeDown = false, nudgeStopped = false;
	uint32_t nudgePostsAtStart = 0xffffffff;

	thread_set_thread_name(current_thread(), "op2.touch");
	IOLog("OP2I2C: touch poll thread started (20ms)\n");
	for (;;) {
		IOSleep(20);
		polls++;
		if (nudgeOn && !nudgeStopped) {
			uint64_t nowS = mach_absolute_time() / 19200000ULL;
			if (nudgePostsAtStart == 0xffffffff) {
				nudgePostsAtStart = posts;
			}
			if (nudgeDown) {
				op2_digitizer_post(0, 62259, 655, 0);   /* lift at the same point */
				nudgeDown = false;
			} else if (posts != nudgePostsAtStart || capPresses != 0 || nowS >= 600) {
				nudgeStopped = true;
				IOLog("OP2I2C: keep-awake taps stopped at %llu s after %u (%s)\n", nowS, nudgeCount,
				    nowS >= 600 ? "600 s" : "the user touched or pressed a key");
				op2_keep("OP2I2C: keep-awake taps stopped at %llu s after %u", nowS, nudgeCount);
			} else if (nowS >= 40 && !prevDown && (nudgeLast == 0 || nowS - nudgeLast >= 15)) {
				nudgeLast = nowS;
				nudgeCount++;
				op2_digitizer_post(1, 62259, 655, 30);  /* x 0.95, y 0.01 of the panel */
				nudgeDown = true;
				if (nudgeCount <= 3 || (nudgeCount % 10) == 0) {
					IOLog("OP2I2C: keep-awake tap #%u at %llu s (Setup idle timer; stops at the first real input)\n",
					    nudgeCount, nowS);
				}
			}
		}
		if (unlockState == 2) {
			op2_home_button_post(0);
			unlockState = 0;
		} else if (unlockState == 1 && ++unlockPolls >= 30) {   /* 0.6 s */
			if (!op2_fb_ios_asleep()) {
				op2_home_button_post(1);
				IOLog("OP2I2C: tap-to-wake: display on, second Home press opens the lock screen\n");
				unlockState = 2;
			} else if (unlockPolls >= 150) {   /* 3 s and still asleep: the wake did not take; nothing more */
				IOLog("OP2I2C: tap-to-wake: display still asleep after 3 s, no second press\n");
				unlockState = 0;
			}
		}

		if (fCapOn) {
			uint8_t cw[2] = { 0, 0 };
			int crc = capRead(fCapF01Data, cw, 2);   /* status, irq (read clears irq) */
			if (crc == 0) {
				capLastStatus = cw[0];
				capLastIrq = cw[1];
				if (cw[0] != 0 && capStatusLogs < 10) {
					capStatusLogs++;
					IOLog("OP2I2C: capkeys: S1302 status=%02x irq=%02x (logged, no action; Linux ignores it too)\n",
					    cw[0], cw[1]);
				}
				bool keyIrq = (cw[1] & 0x10) != 0;
				if (keyIrq || capRaw != 0 || capStable != 0 || (polls % 25) == 0) {
					uint8_t k = 0;
					crc = capReadKeys(&k);
					if (crc == 0) {
						capLastKeys = k;
						k &= 0x07;
						if (!keyIrq && k != 0 && capRaw == 0 && !capNoIrqLogged) {
							capNoIrqLogged = true;
							IOLog("OP2I2C: capkeys: keys %02x seen without the 0x10 irq bit (irq=%02x)\n", k, cw[1]);
						}
						bool stable = (k == capRaw);
						capRaw = k;
						if (stable && k != capStable) {
							uint8_t changed = (uint8_t)(k ^ capStable);
							for (uint32_t b = 0; b < 3; b++) {
								uint8_t bit = (uint8_t)(1U << b);
								if ((changed & bit) == 0) {
									continue;
								}
								if (k & bit) {
									if (capMode == 1 && prevDown) {
										capIgnored |= bit;
										IOLog("OP2I2C: cap key %s DOWN ignored: finger on the touchscreen\n", kCapName[b]);
									} else {
										IOLog("OP2I2C: cap key %s DOWN\n", kCapName[b]);
									}
								} else {
									IOLog("OP2I2C: cap key %s UP\n", kCapName[b]);
									capIgnored &= (uint8_t)~bit;
									capHeld[b] = 0;
								}
								if (capEdgeKeeps < 20) {
									capEdgeKeeps++;
									op2_keep("OP2I2C: cap key %s %s%s", kCapName[b], (k & bit) ? "DOWN" : "UP",
									    (capIgnored & bit) ? " (ignored)" : "");
								}
							}
							capStable = k;
						}
						for (uint32_t b = 0; b < 3; b++) {
							uint8_t bit = (uint8_t)(1U << b);
							if ((capStable & bit) && !(capIgnored & bit) && ++capHeld[b] >= 500) {   /* 10 s */
								capIgnored |= bit;
								IOLog("OP2I2C: cap key %s held 10 s: treated as stuck, ignored until it reads UP\n",
								    kCapName[b]);
							}
						}
						bool homeNow = (capStable & (uint8_t)~capIgnored & (uint8_t)capHomeMask) != 0;
						if (homeNow != capHome) {
							if (homeNow) {
								capWake = (op2_fb_is_power_off() || op2_fb_ios_asleep()) && unlockState == 0;
								capPresses++;
								op2_screen_user_input();
							}
							op2_home_button_post(homeNow ? 1 : 0);
							IOLog("OP2I2C: cap Home %s (keys %02x, press #%u%s)\n", homeNow ? "DOWN" : "UP",
							    capStable, capPresses, (homeNow && capWake) ? ", wakes the display" : "");
							if (!homeNow && capWake && wakeUnlock) {
								unlockState = 1;   /* second press once iOS reports the display on, as tap-to-wake */
								unlockPolls = 0;
							}
							if (!homeNow) {
								capWake = false;
							}
							capHome = homeNow;
						}
					}
				}
			}
			if (crc != 0) {
				capErrTotal++;
				if (++capErrs >= 5) {
					fCapOn = false;
					if (capHome) {
						op2_home_button_post(0);
						capHome = false;
					}
					IOLog("OP2I2C: capkeys: %u I2C errors in a row (rc %d), cap keys off for this boot\n", capErrs, crc);
					op2_keep("OP2I2C: capkeys: off after %u I2C errors (rc %d)", capErrs, crc);
				}
			} else {
				capErrs = 0;
			}
		}
		if ((polls % 1500) == 0 && fQup6 != NULL) {
			IOLog("OP2I2C: capkeys heartbeat on=%d status=%02x irq=%02x keys=%02x stable=%02x ignored=%02x presses=%u "
			    "errs=%u ATTN67=%u\n", fCapOn, capLastStatus, capLastIrq, capLastKeys, capStable, capIgnored, capPresses,
			    capErrTotal, rd(fTlmm, OP2_TLMM_INOUT(OP2_S1302_ATTN_GPIO)) & 1);
		}

		uint8_t w[2];
		if (synaRead(kSynaF01Data, w, 2) != 0) {
			if (++errCount < 6) {
				IOLog("OP2I2C: poll: F01 word read failed\n");
			}
			continue;
		}
		uint8_t status = w[0], irq = w[1];
		if (status != 0) {
			/* Soft reset (F01 cmd0=0x01), 170ms, re-init */
			if (errCount++ < 6) {
				IOLog("OP2I2C: poll: status=%02x, soft reset\n", status);
			}
			synaWrite(kSynaF01Cmd, 0x01);
			IOSleep(170);
			synaInit();
			continue;
		}
		if ((polls % 1500) == 0) {
			uint32_t attn = rd(fTlmm, OP2_TLMM_INOUT(96)) & 1;
			/* iOS 15 (2026-12-05): the boot-time init lines fall out of the log ring; repeat the device mode, interrupt
			 * enable and finger 0's raw bytes here (reads only) */
			uint8_t c2[2] = { 0xEE, 0xEE }, f0[8] = { 0 };
			int rc = synaRead(kSynaF01Ctrl, c2, 2);
			int rf = synaRead(kSynaF12Data, f0, sizeof(f0));
			IOLog("OP2I2C: poll heartbeat polls=%u posts=%u ATTN=%u status=%02x irq=%02x ctrl0=%02x irqen=%02x (rc %d) "
			    "f0=%02x %02x %02x %02x %02x %02x %02x %02x (rc %d) errs=%u\n",
			    polls, posts, attn, status, irq, c2[0], c2[1], rc, f0[0], f0[1], f0[2], f0[3], f0[4], f0[5], f0[6], f0[7],
			    rf, errCount);
		}
		if (irq != 0) {
			static uint32_t sIrqLogs;
			if (sIrqLogs++ < 20) {
				IOLog("OP2I2C: irq=%02x at poll %u\n", irq, polls);
			}
		}
		/* Read fingers on F12 interrupt, or while down (catches UP). */
		if ((irq & kSynaF12Irq) == 0 && !prevDown) {
			continue;
		}
		uint8_t f[8];
		if (synaRead(kSynaF12Data, f, sizeof(f)) != 0) {
			if (++errCount < 6) {
				IOLog("OP2I2C: poll: F12 read failed\n");
			}
			continue;
		}
		uint32_t fs = f[0] & 0x03;
		bool down = (fs == 1 || fs == 2);
		uint32_t x = (uint32_t)(((f[2] & 0x0F) << 8) | f[1]);
		uint32_t y = (uint32_t)(((f[4] & 0x0F) << 8) | f[3]);
		if (x > 1079) {
			x = 1079;
		}
		if (y > 1919) {
			y = 1919;
		}

		uint32_t dx = (x > lastX) ? (x - lastX) : (lastX - x);
		uint32_t dy = (y > lastY) ? (y - lastY) : (lastY - y);
		bool moved = (dx + dy) > 8;
		if (down != prevDown || (down && moved)) {
			/* Device zeroes coords on lift; report UP at last point */
			uint32_t px = down ? x : lastX;
			uint32_t py = down ? y : lastY;
			uint32_t xfp = (px * 65536U) / 1080U;
			uint32_t yfp = (py * 65536U) / 1920U;
			/*
			 * Virtual Home key: a touch that STARTS on the bottom edge
			 * strip, centre third (where the glass meets the home key).
			 * The whole touch is consumed as Home and never reaches iOS
			 * as a tap, so it cannot hit the dock or start a Control
			 * Center swipe, and dock taps (above the strip) never press
			 * Home. Old code: any y>1820 was BOTH a tap and a Home press.
			 */
			if (down && !prevDown) {
				op2_screen_user_input();
				bool is_idle = op2_fb_is_power_off() || op2_fb_ios_asleep();
				wokeByTap = false;
				if (is_idle && unlockState == 0) {
					homeTouch = true;
					wokeByTap = true;
					IOLog("OP2I2C: tap-to-wake: screen is asleep, waking with Home key\n");
				} else {
					/* Virtual Home: bottom bezel edge AND the centre, x 330..750 of 1080 (was 420..660: presses near the
					 * ends of the strip were missed) */
					homeTouch = homeStrip && (py >= kHomeStripY) && (px >= 330 && px <= 750);
				}
			}
			if (!down && homeTouch && wokeByTap && wakeUnlock) {
				unlockState = 1;   /* the second press, once iOS reports the display on */
				unlockPolls = 0;
			}
			if (homeTouch) {
				if (down != prevDown) {
					op2_home_button_post(down ? 1 : 0);
					IOLog("OP2I2C: Home key %s (px=%u py=%u)\n",
					    down ? "DOWN" : "UP  ", px, py);
				}
			} else {
				op2_digitizer_post(down ? 1 : 0, xfp, yfp, f[5]);
			}
			if (!down) {
				homeTouch = false;
			}
			posts++;
			if (down != prevDown || (moveLogs++ % 50) == 0) {
				IOLog("OP2I2C: finger %s x=%u y=%u z=%u (polls=%u posts=%u)\n",
				    down ? "DOWN" : "UP  ", px, py, (unsigned)f[5],
				    polls, posts);
			}
			prevDown = down;
			if (down) {
				lastX = x;
				lastY = y;
			}
		}
	}
}

void
OP2I2C::synaProbe(void)
{
	/*
	 * S3320 register map (from synaptics_driver_s3320.c
	 * synaptics_read_register_map + live /dev/rmi1 reads in TWRP):
	 * the PDT is shifted by one from the RMI4 "standard": entries at
	 * 0xDD (F12), 0xE3 (F01), 0xE9 (F34). A 0xEE walk finds fn=00.
	 * F12: q=0x48 c=0x00 ctrl=0x14 data=0x06
	 * F01: q=0x2B c=0x26 ctrl=0x0E data=0x04
	 */
	uint8_t f01Query = 0x2B, f01Data = 0x04, f01Ctrl = 0x0E;
	uint8_t f12Query = 0x48, f12Data = 0x06, f12Ctrl = 0x14;

	/* Force page 0 (prior OS may leave the page register elsewhere) */
	uint8_t pagesel[2] = { 0xFF, 0x00 };
	int psrc = qupWrRd(OP2_SYNA_ADDR, pagesel, 2, NULL, 0);
	IOLog("OP2I2C: page-select rc=%d\n", psrc);

	/* Verify map: F12 descriptor at 0xDD must end with fn=0x12 */
	uint8_t desc[6];
	if (synaRead(0xDD, desc, sizeof(desc)) != 0) {
		IOLog("OP2I2C: F12 descriptor read failed\n");
		return;
	}
	IOLog("OP2I2C: F12 desc=%02x %02x %02x %02x %02x fn=%02x\n",
	    desc[0], desc[1], desc[2], desc[3], desc[4], desc[5]);
	if (desc[5] != 0x12 || desc[0] != f12Query) {
		IOLog("OP2I2C: F12 descriptor mismatch, aborting\n");
		return;
	}
	(void)f01Ctrl; (void)f12Query;

	/* F01 queries: [0]=mfr(0x01 Synaptics), [2..3]=fw, [11..20]=product id */
	uint8_t q[21];
	if (synaRead(f01Query, q, sizeof(q)) != 0) {
		IOLog("OP2I2C: F01 query read failed\n");
		return;
	}
	IOLog("OP2I2C: F01 mfr=%02x prod=%.10s fw=%02x%02x serial=%02x%02x%02x\n",
	    q[0], (const char *)&q[11], q[2], q[3], q[4], q[5], q[6]);

	/* F01 data0: device status */
	uint8_t st;
	if (synaRead(f01Data, &st, 1) == 0) {
		IOLog("OP2I2C: F01 status=0x%02x (0x00=awake, flashprog bit6=%d)\n",
		    st, (st >> 6) & 1);
	}

	/* F12 (S3320 2D): ctrl+0..3 = max_x/max_y (LE), data = 8B/finger */
	{
		uint8_t c8[14];
		if (synaRead(f12Ctrl, c8, sizeof(c8)) == 0) {
			uint32_t mx = (uint32_t)c8[0] | ((uint32_t)c8[1] << 8);
			uint32_t my = (uint32_t)c8[2] | ((uint32_t)c8[3] << 8);
			IOLog("OP2I2C: F12 max_x=%u max_y=%u\n", mx, my);
		}
		uint8_t d0[8];
		if (synaRead(f12Data, d0, sizeof(d0)) == 0) {
			IOLog("OP2I2C: F12 finger0=%02x x=%u y=%u z=%u\n",
			    d0[0],
			    (unsigned)(((d0[2] & 0x0F) << 8) | d0[1]),
			    (unsigned)(((d0[4] & 0x0F) << 8) | d0[3]),
			    (unsigned)d0[5]);
		}
	}
}

bool
OP2I2C::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}

	fQup = (volatile uint32_t *)ml_io_map(OP2_QUP2_PHYS, OP2_QUP2_SIZE);
	fGcc = (volatile uint32_t *)ml_io_map(OP2_GCC_PHYS, OP2_GCC_SIZE);
	fTlmm = (volatile uint32_t *)ml_io_map(OP2_TLMM_PHYS, OP2_TLMM_SIZE);
	if (fQup == NULL || fGcc == NULL || fTlmm == NULL) {
		IOLog("OP2I2C: mapping failed\n");
		return false;
	}

	/* ATTN gpio96 level before touching anything (1 = idle/powered?) */
	uint32_t attn = rd(fTlmm, OP2_TLMM_INOUT(96));
	IOLog("OP2I2C: TLMM gpio96 ATTN level=%u (INOUT=0x%x)\n",
	    attn & 1, attn);

	/* 1v8 enable gpio74 -> output HIGH (OP2 driver: tpd_hw_pwron).
	 * Powers the ATTN pull-up (and touch IO rail switch). */
	uint32_t c74 = rd(fTlmm, OP2_TLMM_CFG(74));
	uint32_t io74 = rd(fTlmm, OP2_TLMM_INOUT(74));
	wr(fTlmm, OP2_TLMM_CFG(74), c74 | (1U << 9)); /* DIR=output */
	wr(fTlmm, OP2_TLMM_INOUT(74), io74 | (1U << 1)); /* OUT=1 */
	IOSleep(10);
	uint32_t attn2 = rd(fTlmm, OP2_TLMM_INOUT(96)) & 1;
	IOLog("OP2I2C: gpio74 1v8 CFG %08x->%08x IO %08x->%08x; reset31 CFG=%08x IO=%08x; ATTN now=%u\n",
	    c74, rd(fTlmm, OP2_TLMM_CFG(74)), io74, rd(fTlmm, OP2_TLMM_INOUT(74)),
	    rd(fTlmm, OP2_TLMM_CFG(31)), rd(fTlmm, OP2_TLMM_INOUT(31)), attn2);

	/* I2C pins 6/7: keep aboot's proven-good CFG (0x2cc: func3, 8mA).
	 * Do NOT rewrite drive strength: TWRP touch works with this value. */
	uint32_t c6 = rd(fTlmm, OP2_TLMM_CFG(6));
	uint32_t c7 = rd(fTlmm, OP2_TLMM_CFG(7));
	IOLog("OP2I2C: gpio6/7 CFG %08x/%08x (left as-is)\n", c6, c7);

	/* RCG state (expect 0 = XO/19.2MHz); clocks on */
	IOLog("OP2I2C: QUP2 RCG CFG=0x%x CMD=0x%x\n",
	    rd(fGcc, OP2_GCC_BLSP1_QUP2_I2C_CFG_RCGR),
	    rd(fGcc, OP2_GCC_BLSP1_QUP2_I2C_CMD_RCGR));
	if (!gccBranchOn(OP2_GCC_BLSP1_AHB_CBCR)) {
		return false;
	}
	if (!gccBranchOn(OP2_GCC_BLSP1_QUP2_I2C_CBCR)) {
		return false;
	}

	/* QUP sanity: IO_MODE fifo sizes, reset, state */
	uint32_t iom = rd(fQup, kQupIoMode);
	IOLog("OP2I2C: QUP IO_MODE=0x%x STATE=0x%x\n", iom, rd(fQup, kQupState));
	qupReset(fQup);
	IOLog("OP2I2C: QUP post-reset STATE=0x%x\n", rd(fQup, kQupState));

	synaProbe();
	synaInit();
	capInit();   /* S1302 cap keys on QUP6; a failure only turns them off */

	ampProbe();  /* reads the loudspeaker amplifier's revision, nothing else */

	thread_t th = THREAD_NULL;
	kern_return_t kr = kernel_thread_start(OP2I2C::pollThread, this, &th);
	IOLog("OP2I2C: poll thread spawn kr=%d\n", kr);
	if (th != THREAD_NULL) {
		thread_deallocate(th);
	}

	registerService();
	IOLog("OP2I2C: started\n");
	return true;
}

#endif /* ARM64_BOARD_CONFIG_MSM8994 */
