/*
 * OP2Battery: OnePlus 2 (MSM8994 / PMI8994) Battery & Fuel-Gauge Power Source.
 *
 * Implements Apple IOPMPowerSource for iOS powerd and system status bar:
 * - Talks to PMI8994 (SID 2) over Qualcomm SPMI PMIC Arbiter v1 (APPS channel 0).
 * - SPMI core is at physical 0xFC4CF000; channel 0 is at offset 0x800 (0xFC4CF800).
 * - Reads Monotonic SOC from FG_SOC (0x4009 / 0x400A shadow register).
 * - Reads Charger Status from SMBCHG (0x1310/0x130D USB path, 0x1010/0x100E charger).
 * - Reads real Voltage and Current from FG MEM_IF SRAM (0x5CC) when available.
 * - Publishes battery state to iOS power management (IOPMPowerSource) and polls every 30s.
 */

#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_MSM8994)
#include <device/device_types.h>
#include <libkern/c++/OSObject.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <pexpert/pexpert.h>

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" int op2_temp_max;

/*
 * One lock for SPMI channel 0 (2026-12-14): the fuel gauge/charger here and the WLED backlight in OP2Framebuffer.cpp
 * (op2_bl_*) both drive the arbiter's channel 0 (each through its own mapping). A command is "write CMD, poll STATUS,
 * read RDATA"; two of them interleaved would mix up the status and the data. Statically allocated, so it is usable
 * before OP2Battery starts (the display sets the backlight first). Thread context only (a mutex).
 */
LCK_GRP_DECLARE(op2_spmi_lck_grp, "op2_spmi");
LCK_MTX_DECLARE(op2_spmi_mtx, &op2_spmi_lck_grp);

extern "C" void op2_light_start(void);   /* OP2Light.cpp: the notification light */
extern "C" void op2_light_battery(uint32_t percent, bool external, bool charging, bool full);
extern "C" void op2_spmi_lock(void);
extern "C" void op2_spmi_unlock(void);

extern "C" void
op2_spmi_lock(void)
{
	lck_mtx_lock(&op2_spmi_mtx);
}

extern "C" void
op2_spmi_unlock(void)
{
	lck_mtx_unlock(&op2_spmi_mtx);
}

#define OP2_BATTERY_NOMINAL_MAH     3300u   /* OnePlus 2 battery nominal capacity */

/* Qualcomm SPMI Arbiter v1 Hardware (MSM8994) */
#define OP2_SPMI_CORE_PHYS          0xFC4CF000ULL
#define OP2_SPMI_MAP_SIZE           0x1000

#define OP2_SPMI_CH0_OFFSET         0x0800
#define OP2_SPMI_CH_CMD             0x00
#define OP2_SPMI_CH_CONFIG          0x04
#define OP2_SPMI_CH_STATUS          0x08
#define OP2_SPMI_CH_WDATA0          0x10
#define OP2_SPMI_CH_WDATA1          0x14
#define OP2_SPMI_CH_RDATA0          0x18
#define OP2_SPMI_CH_RDATA1          0x1C

#define OP2_SPMI_ST_DONE            (1u << 0)
#define OP2_SPMI_ST_FAILURE         (1u << 1)
#define OP2_SPMI_ST_DENIED          (1u << 2)
#define OP2_SPMI_ST_DROPPED         (1u << 3)

#define OP2_SPMI_OP_EXT_WRITEL      0u
#define OP2_SPMI_OP_EXT_READL       1u

/* PMI8994 Slave ID and Peripherals */
#define OP2_PMI8994_SID             2u

#define OP2_FG_SOC_BASE             0x4000u
#define OP2_FG_SOC_MONOTONIC        0x4009u
#define OP2_FG_BATT_BASE            0x4100u
#define OP2_FG_MEMIF_BASE           0x4400u
#define OP2_FG_MEMIF_INT_RT_STS     0x4410u
#define OP2_FG_MEMIF_CFG            0x4440u
#define OP2_FG_MEMIF_CTL            0x4441u
#define OP2_FG_MEMIF_ADDR           0x4442u
#define OP2_FG_MEMIF_RD_DATA        0x444Cu

#define OP2_CHGR_BASE               0x1000u
#define OP2_CHGR_STS                0x100Eu
#define OP2_CHGR_RT_STS             0x1010u

/*
 * PM8994 (SID 0) RTC, read only (step 1 of RTC support). Phone's device tree: qcom,qpnp-rtc,
 * rtc_rw@6000, alarm@6100, qcom,qpnp-rtc-write = <0> (writing locked, so Android keeps an offset).
 * Linux qpnp-rtc.c: CTRL +0x46 (bit 7 = running), READ +0x48 = 4 bytes, seconds little-endian; if
 * byte 0 went down on a second read the 4 bytes are read again (a carry between the bytes).
 * Boot-arg op2rtc=0: not read.
 */
#define OP2_PM8994_SID              0u
#define OP2_RTC_RW_BASE             0x6000u
#define OP2_RTC_ALARM_BASE          0x6100u
#define OP2_RTC_TYPE                0x04u
#define OP2_RTC_SUBTYPE             0x05u
#define OP2_RTC_CTRL                0x46u
#define OP2_RTC_READ                0x48u
#define OP2_RTC_CTRL_EN             0x80u
#define OP2_RTC_LOG(fmt, ...) do { IOLog("OP2 RTC: " fmt "\n", __VA_ARGS__); op2_keep("OP2 RTC: " fmt, __VA_ARGS__); } while (0)
extern "C" void op2_keep(const char *fmt, ...) __printflike(1, 2);   /* bsd/dev/op2_keeplog.c */

#define OP2_USB_CHGPTH_BASE         0x1300u
#define OP2_USB_INPUT_STS           0x130Du
#define OP2_USB_RT_STS              0x1310u

class OP2Battery : public IOPMPowerSource {
	OSDeclareDefaultStructors(OP2Battery);

public:
	virtual bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	/* Other drivers (OP2Wifi: PM8994 GPIO 9 and LDO status) use the PMICs through these, so every SPMI command
	 * goes through the one arbiter channel under the one lock (op2_spmi_mtx, shared with the backlight). */
	static bool sharedRtc(uint32_t *secs);
	static bool sharedRead(uint8_t sid, uint16_t addr, uint8_t *buf, uint32_t len);
	static bool sharedWrite(uint8_t sid, uint16_t addr, const uint8_t *buf, uint32_t len);

private:
	volatile uint32_t  *fCore;
	IOWorkLoop         *fLoop;
	IOTimerEventSource *fTimer;
	bool                fTimerAdded;
	bool                fRunning;
	bool                fReal;
	int                 fLastMode;
	uint8_t             fLastRegs[8];
	unsigned            fTicks;           /* 2 s charger checks since the last full poll */
	bool                fRtcOn;           /* op2rtc boot-arg (default 1) */
	bool                fRtcHave;         /* first RTC read worked */
	uint32_t            fRtcFirst;        /* RTC seconds at the last read ... */
	uint64_t            fRtcFirstUp;      /* ... and uptime (s) then */
	unsigned            fRtcChecks;       /* later checks logged (2 max) */

	void putNumber(const char *key, UInt32 value);
	void putBool(const char *key, bool value);
	void publish(unsigned percent, unsigned mv, int ma, int temp_hundredths,
	             bool external, bool capable, bool charging, bool full,
	             bool measured, bool currentValid, bool sramTempOk);
	void poll(void);

	static void timerFired(OSObject *owner, IOTimerEventSource *sender);
	static IOReturn stopPolling(OSObject *owner, void *, void *, void *, void *);

	bool spmiRead(uint8_t sid, uint16_t addr, uint8_t *buf, uint32_t len);
	bool spmiWrite(uint8_t sid, uint16_t addr, const uint8_t *buf, uint32_t len);
	bool readSoc(uint8_t *outSoc);
	bool readCharger(bool *outExternal, bool *outCharging, bool *outFull);
	bool acquireSram(void);
	void releaseSram(void);
	bool readSramData(uint16_t sramAddr, uint8_t *buf, uint32_t len);
	bool readRtc(uint32_t *secs, uint8_t *ctrl);
	void rtcStart(void);
	void rtcCheck(void);
};

OSDefineMetaClassAndStructors(OP2Battery, IOPMPowerSource);

static OP2Battery *volatile gOP2SpmiOwner = NULL;

bool
OP2Battery::sharedRead(uint8_t sid, uint16_t addr, uint8_t *buf, uint32_t len)
{
	OP2Battery *b = gOP2SpmiOwner;
	return b != NULL && b->spmiRead(sid, addr, buf, len);
}

bool
OP2Battery::sharedWrite(uint8_t sid, uint16_t addr, const uint8_t *buf, uint32_t len)
{
	OP2Battery *b = gOP2SpmiOwner;
	return b != NULL && b->spmiWrite(sid, addr, buf, len);
}

/* bsd/dev/op2_clock.c: the PM8994's seconds counter, read only; 1 = read and running */
extern "C" int op2_rtc_read(uint32_t *secs);

bool
OP2Battery::sharedRtc(uint32_t *secs)
{
	OP2Battery *b = gOP2SpmiOwner;
	uint8_t ctrl = 0;
	return b != NULL && b->fRtcOn && b->readRtc(secs, &ctrl) && (ctrl & OP2_RTC_CTRL_EN) != 0;
}

extern "C" int
op2_rtc_read(uint32_t *secs)
{
	return OP2Battery::sharedRtc(secs) ? 1 : 0;
}

extern "C" bool op2_spmi_read(uint8_t sid, uint16_t addr, uint8_t *buf, uint32_t len);
extern "C" bool op2_spmi_write(uint8_t sid, uint16_t addr, const uint8_t *buf, uint32_t len);

extern "C" bool
op2_spmi_read(uint8_t sid, uint16_t addr, uint8_t *buf, uint32_t len)
{
	return OP2Battery::sharedRead(sid, addr, buf, len);
}

extern "C" bool
op2_spmi_write(uint8_t sid, uint16_t addr, const uint8_t *buf, uint32_t len)
{
	return OP2Battery::sharedWrite(sid, addr, buf, len);
}

bool
OP2Battery::init(OSDictionary *dictionary)
{
	if (!IOPMPowerSource::init()) {
		return false;
	}

	fCore = NULL;
	fLoop = NULL;
	fTimer = NULL;
	fTimerAdded = false;
	fRunning = false;
	fTicks = 0;
	fReal = false;
	fLastMode = -1;
	memset(fLastRegs, 0xFF, sizeof(fLastRegs));
	fRtcOn = true;
	fRtcHave = false;
	fRtcFirst = 0;
	fRtcFirstUp = 0;
	fRtcChecks = 0;

	if (dictionary) {
		OSCollectionIterator *it = OSCollectionIterator::withCollection(dictionary);
		if (it) {
			OSObject *object;
			while ((object = it->getNextObject())) {
				const OSSymbol *key = OSDynamicCast(OSSymbol, object);
				if (key) {
					setProperty(key, dictionary->getObject(key));
				}
			}
			it->release();
		}
	}

	return true;
}

void
OP2Battery::free(void)
{
	OSSafeReleaseNULL(fTimer);
	OSSafeReleaseNULL(fLoop);
	IOPMPowerSource::free();
}

bool
OP2Battery::spmiRead(uint8_t sid, uint16_t addr, uint8_t *buf, uint32_t len)
{
	if (len == 0 || len > 8 || fCore == NULL || buf == NULL)
		return false;

	op2_spmi_lock();

	volatile uint32_t *ch = (volatile uint32_t *)((uintptr_t)fCore + OP2_SPMI_CH0_OFFSET);
	uint32_t bc = (len - 1) & 0x7;
	uint32_t cmd = (OP2_SPMI_OP_EXT_READL << 27) |
	               (((uint32_t)sid & 0xF) << 20) |
	               (((uint32_t)addr & 0xFFFF) << 4) |
	               bc;

	ch[OP2_SPMI_CH_CMD / 4] = cmd;

	bool ok = false;
	for (uint32_t t = 0; t < 10000; t++) {
		uint32_t st = ch[OP2_SPMI_CH_STATUS / 4];
		if (st & OP2_SPMI_ST_DONE) {
			if ((st & (OP2_SPMI_ST_FAILURE | OP2_SPMI_ST_DENIED | OP2_SPMI_ST_DROPPED)) == 0) {
				uint32_t r0 = ch[OP2_SPMI_CH_RDATA0 / 4];
				uint32_t r1 = (len > 4) ? ch[OP2_SPMI_CH_RDATA1 / 4] : 0;
				for (uint32_t i = 0; i < len; i++) {
					buf[i] = (uint8_t)((i < 4 ? r0 : r1) >> (8 * (i % 4)));
				}
				ok = true;
			}
			break;
		}
		IODelay(1);
	}

	op2_spmi_unlock();
	return ok;
}

bool
OP2Battery::spmiWrite(uint8_t sid, uint16_t addr, const uint8_t *buf, uint32_t len)
{
	if (len == 0 || len > 8 || fCore == NULL || buf == NULL)
		return false;

	op2_spmi_lock();

	volatile uint32_t *ch = (volatile uint32_t *)((uintptr_t)fCore + OP2_SPMI_CH0_OFFSET);
	uint32_t bc = (len - 1) & 0x7;
	uint32_t cmd = (OP2_SPMI_OP_EXT_WRITEL << 27) |
	               (((uint32_t)sid & 0xF) << 20) |
	               (((uint32_t)addr & 0xFFFF) << 4) |
	               bc;

	uint32_t w0 = 0, w1 = 0;
	for (uint32_t i = 0; i < len; i++) {
		if (i < 4)
			w0 |= ((uint32_t)buf[i]) << (8 * i);
		else
			w1 |= ((uint32_t)buf[i]) << (8 * (i - 4));
	}
	ch[OP2_SPMI_CH_WDATA0 / 4] = w0;
	if (len > 4)
		ch[OP2_SPMI_CH_WDATA1 / 4] = w1;

	ch[OP2_SPMI_CH_CMD / 4] = cmd;

	bool ok = false;
	for (uint32_t t = 0; t < 10000; t++) {
		uint32_t st = ch[OP2_SPMI_CH_STATUS / 4];
		if (st & OP2_SPMI_ST_DONE) {
			if ((st & (OP2_SPMI_ST_FAILURE | OP2_SPMI_ST_DENIED | OP2_SPMI_ST_DROPPED)) == 0) {
				ok = true;
			}
			break;
		}
		IODelay(1);
	}

	op2_spmi_unlock();
	return ok;
}

bool
OP2Battery::readSoc(uint8_t *outSoc)
{
	uint8_t cap[2] = {0, 0};
	for (int i = 0; i < 5; i++) {
		if (spmiRead(OP2_PMI8994_SID, OP2_FG_SOC_MONOTONIC, cap, 2)) {
			if (cap[0] == cap[1]) {
				*outSoc = cap[0];
				return true;
			}
		}
		IODelay(50);
	}
	return false;
}

bool
OP2Battery::readCharger(bool *outExternal, bool *outCharging, bool *outFull)
{
	uint8_t usb = 0, input = 0, chgr_rt = 0, chgr = 0;
	if (!spmiRead(OP2_PMI8994_SID, OP2_USB_RT_STS, &usb, 1) ||
	    !spmiRead(OP2_PMI8994_SID, OP2_USB_INPUT_STS, &input, 1) ||
	    !spmiRead(OP2_PMI8994_SID, OP2_CHGR_RT_STS, &chgr_rt, 1) ||
	    !spmiRead(OP2_PMI8994_SID, OP2_CHGR_STS, &chgr, 1)) {
		return false;
	}

	/*
	 * usb & 0x04: USBIN_SRC_DET (VBUS detected)
	 * !(usb & 0x02): not USBIN_OV (no over-voltage)
	 * input & 0x38: valid input path range
	 */
	bool external = (usb & 0x04u) && !(usb & 0x02u) && (input & 0x38u);
	/* chgr_rt & 0x82: TCC (term current condition) or inhibit => full */
	bool full = external && (chgr_rt & 0x82u);
	/* chgr & 0x06: charge type != none; !(chgr & 0x08): no hold-off */
	bool charging = external && !full && !(chgr & 0x08u) && ((chgr >> 1) & 0x03u);

	*outExternal = external;
	*outCharging = charging;
	*outFull = full;
	return true;
}

bool
OP2Battery::acquireSram(void)
{
	uint8_t cfg = 0;
	if (!spmiRead(OP2_PMI8994_SID, OP2_FG_MEMIF_CFG, &cfg, 1))
		return false;

	cfg |= 0x80; /* RIF_MEM_ACCESS_REQ */
	if (!spmiWrite(OP2_PMI8994_SID, OP2_FG_MEMIF_CFG, &cfg, 1))
		return false;

	uint8_t sts = 0;
	for (uint32_t t = 0; t < 500; t++) {
		if (spmiRead(OP2_PMI8994_SID, OP2_FG_MEMIF_INT_RT_STS, &sts, 1) && (sts & 0x01)) {
			return true;
		}
		IODelay(50);
	}

	/* Timed out; release request */
	cfg &= (uint8_t)~0x80;
	spmiWrite(OP2_PMI8994_SID, OP2_FG_MEMIF_CFG, &cfg, 1);
	return false;
}

void
OP2Battery::releaseSram(void)
{
	uint8_t cfg = 0;
	if (spmiRead(OP2_PMI8994_SID, OP2_FG_MEMIF_CFG, &cfg, 1)) {
		cfg &= (uint8_t)~0x80;
		spmiWrite(OP2_PMI8994_SID, OP2_FG_MEMIF_CFG, &cfg, 1);
	}
}

bool
OP2Battery::readSramData(uint16_t sramAddr, uint8_t *buf, uint32_t len)
{
	if (len == 0 || len > 8 || buf == NULL)
		return false;

	uint8_t ctl0 = 0;
	spmiWrite(OP2_PMI8994_SID, OP2_FG_MEMIF_CTL, &ctl0, 1);

	uint8_t adr[2] = { (uint8_t)(sramAddr & 0xFF), (uint8_t)((sramAddr >> 8) & 0xFF) };
	if (spmiWrite(OP2_PMI8994_SID, OP2_FG_MEMIF_ADDR, adr, 2)) {
		if (spmiRead(OP2_PMI8994_SID, OP2_FG_MEMIF_RD_DATA, buf, len)) {
			return true;
		}
	}
	return false;
}

void
OP2Battery::putNumber(const char *key, UInt32 value)
{
	const OSSymbol *symbol = OSSymbol::withCString(key);
	OSNumber *number = OSNumber::withNumber(value, 32);
	if (symbol && number) {
		setPSProperty(symbol, number);
	}
	OSSafeReleaseNULL(number);
	OSSafeReleaseNULL(symbol);
}

void
OP2Battery::putBool(const char *key, bool value)
{
	const OSSymbol *symbol = OSSymbol::withCString(key);
	if (symbol) {
		setPSProperty(symbol, value ? kOSBooleanTrue : kOSBooleanFalse);
		symbol->release();
	}
}

void
OP2Battery::publish(unsigned percent, unsigned mv, int ma, int temp_hundredths,
                    bool external, bool capable, bool charging, bool full,
                    bool measured, bool currentValid, bool sramTempOk)
{
	const unsigned capacity = (OP2_BATTERY_NOMINAL_MAH * percent + 50u) / 100u;
	setBatteryInstalled(true);
	setCurrentCapacity(capacity);
	setMaxCapacity(OP2_BATTERY_NOMINAL_MAH);
	setExternalConnected(external);
	op2_light_battery(percent, external, charging, full);
	setExternalChargeCapable(capable);
	setIsCharging(charging);
	setAtWarnLevel(!external && percent <= 20);
	setAtCriticalLevel(!external && percent <= 5);
	setVoltage(mv);
	setAmperage(ma);
	setTimeRemaining(-1);
	setCycleCount(0);

	putBool("FullyCharged", full);
	putBool("AppleRawExternalConnected", external);
	putNumber("AppleRawCurrentCapacity", capacity);
	putNumber("AppleRawMaxCapacity", OP2_BATTERY_NOMINAL_MAH);
	putNumber("DesignCapacity", OP2_BATTERY_NOMINAL_MAH);
	putNumber("InstantAmperage", (UInt32)ma);
	putNumber("Temperature", (UInt32)temp_hundredths);

	putBool("OP2BatteryHardwareSampleValid", measured);
	putBool("OP2BatteryCurrentValid", currentValid);
	putBool("OP2BatterySOCEstimated", measured);
	putBool("OP2BatteryTemperatureEstimated", !sramTempOk);
	putBool("OP2BatteryFallback", !measured);
	putNumber("OP2BatteryPercent", percent);

	OSDictionary *legacy = OSDictionary::withCapacity(7);
	if (legacy) {
		const char *keys[] = {
			kIOBatteryCurrentChargeKey, kIOBatteryCapacityKey,
			kIOBatteryVoltageKey, kIOBatteryAmperageKey, kIOBatteryCycleCountKey,
			kIOBatteryFlagsKey
		};
		UInt32 values[] = {
			capacity, OP2_BATTERY_NOMINAL_MAH, mv, (UInt32)ma, 0,
			(UInt32)(kIOBatteryInstalled | (external ? kIOBatteryChargerConnect : 0) |
			         (charging ? kIOBatteryCharge : 0))
		};
		for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
			const OSSymbol *sym = OSSymbol::withCString(keys[i]);
			OSNumber *num = OSNumber::withNumber(values[i], 32);
			if (sym && num) {
				legacy->setObject(sym, num);
			}
			OSSafeReleaseNULL(num);
			OSSafeReleaseNULL(sym);
		}
		setLegacyIOBatteryInfo(legacy);
		legacy->release();
	}

	updateStatus();

	int mode = measured ? 1 : 0;
	if (mode != fLastMode) {
		int t_abs = (temp_hundredths < 0) ? -temp_hundredths : temp_hundredths;
		IOLog("OP2Battery: mode=%s %u%% %umV %dma temp=%s%d.%02dC (external=%d charging=%d full=%d)\n",
		      measured ? "PMI8994 fuel gauge" : "static fallback",
		      percent, mv, ma, (temp_hundredths < 0) ? "-" : "",
		      t_abs / 100, t_abs % 100, external, charging, full);
		fLastMode = mode;
	}
}

static uint64_t
op2_uptime_s(void)
{
	return mach_absolute_time() / 19200000ULL;   /* MSM8994 19.2 MHz generic timer */
}

bool
OP2Battery::readRtc(uint32_t *secs, uint8_t *ctrl)
{
	uint8_t v[4] = { 0, 0, 0, 0 }, b0 = 0, c = 0;
	if (!spmiRead(OP2_PM8994_SID, OP2_RTC_RW_BASE + OP2_RTC_CTRL, &c, 1) ||
	    !spmiRead(OP2_PM8994_SID, OP2_RTC_RW_BASE + OP2_RTC_READ, v, 4) ||
	    !spmiRead(OP2_PM8994_SID, OP2_RTC_RW_BASE + OP2_RTC_READ, &b0, 1)) {
		return false;
	}
	if (b0 < v[0] && !spmiRead(OP2_PM8994_SID, OP2_RTC_RW_BASE + OP2_RTC_READ, v, 4)) {
		return false;
	}
	*secs = (uint32_t)v[0] | ((uint32_t)v[1] << 8) | ((uint32_t)v[2] << 16) | ((uint32_t)v[3] << 24);
	*ctrl = c;
	return true;
}

void
OP2Battery::rtcStart(void)
{
	int on = 1;
	(void)PE_parse_boot_argn("op2rtc", &on, sizeof(on));
	fRtcOn = (on != 0);
	if (!fRtcOn) {
		IOLog("OP2 RTC: off (op2rtc=0)\n");
		return;
	}
	uint8_t type = 0, sub = 0, actl = 0, ctrl = 0;
	uint32_t s = 0;
	bool idOk = spmiRead(OP2_PM8994_SID, OP2_RTC_RW_BASE + OP2_RTC_TYPE, &type, 1) &&
	            spmiRead(OP2_PM8994_SID, OP2_RTC_RW_BASE + OP2_RTC_SUBTYPE, &sub, 1);
	bool aOk = spmiRead(OP2_PM8994_SID, OP2_RTC_ALARM_BASE + OP2_RTC_CTRL, &actl, 1);
	if (!readRtc(&s, &ctrl)) {
		OP2_RTC_LOG("PM8994 RTC at SID 0 0x%04x: SPMI read failed (id %s)", OP2_RTC_RW_BASE, idOk ? "ok" : "failed");
		return;
	}
	uint64_t up = op2_uptime_s();
	fRtcHave = true;
	fRtcFirst = s;
	fRtcFirstUp = up;
	uint64_t before = (s >= up) ? (uint64_t)s - up : 0;
	OP2_RTC_LOG("PM8994 RTC type 0x%02x subtype 0x%02x ctrl 0x%02x (%s) alarm ctrl %s0x%02x; raw %u s = %ud %02u:%02u:%02u "
	    "at uptime %llu s, so the counter started ~%llu s (%llud %02lluh) before this boot",
	    type, sub, ctrl, (ctrl & OP2_RTC_CTRL_EN) ? "running" : "NOT enabled", aOk ? "" : "?", actl,
	    s, s / 86400u, (s / 3600u) % 24u, (s / 60u) % 60u, s % 60u, (unsigned long long)up, (unsigned long long)before,
	    (unsigned long long)(before / 86400u), (unsigned long long)((before / 3600u) % 24u));
}

/* From the battery timer (every 30 s): two checks that the counter moves at 1 s per second. */
void
OP2Battery::rtcCheck(void)
{
	if (!fRtcOn || !fRtcHave || fRtcChecks >= 2 || op2_uptime_s() - fRtcFirstUp < 20) {
		return;   /* (start()'s first poll comes right after rtcStart) */
	}
	uint32_t s = 0;
	uint8_t ctrl = 0;
	if (!readRtc(&s, &ctrl)) {
		OP2_RTC_LOG("check %u: SPMI read failed", fRtcChecks + 1);
		fRtcChecks++;
		return;
	}
	uint64_t up = op2_uptime_s() - fRtcFirstUp;
	int64_t d = (int64_t)s - (int64_t)fRtcFirst;
	int64_t err = d - (int64_t)up;
	const char *verdict = (d == 0) ? "STOPPED" : (d < 0) ? "WENT BACK (reset?)" :
	    (err >= -2 && err <= 2) ? "counting 1 s/s" : "odd rate";
	fRtcChecks++;
	fRtcFirst = s;                 /* the next check compares with this one */
	fRtcFirstUp += up;
	OP2_RTC_LOG("check %u: raw %u s, %+lld s over %llu s of uptime, ctrl 0x%02x: %s",
	    fRtcChecks, s, (long long)d, (unsigned long long)up, ctrl, verdict);
}

void
OP2Battery::poll(void)
{
	rtcCheck();

	uint8_t rawSoc = 0;
	bool external = true, charging = false, full = false;
	bool socOk = false, chgrOk = false, sramOk = false, sramTempOk = false;
	unsigned percent = 100;
	unsigned mv = 3800;
	int ma = 0;
	int temp_hundredths = 2500;

	if (fReal) {
		socOk = readSoc(&rawSoc);
		chgrOk = readCharger(&external, &charging, &full);

		if (socOk) {
			percent = (rawSoc == 0xFF) ? 100 :
			          (rawSoc == 0) ? 0 :
			          (((unsigned)(rawSoc - 1) * 98 + 126) / 253 + 1);
		}

		/* Attempt real SRAM reads (Voltage/Current at 0x5CC and Battery Temp at 0x550) */
		if (acquireSram()) {
			uint8_t vc[8];
			if (readSramData(0x05CC, vc, 8)) {
				uint32_t raw_v = (uint32_t)vc[1] | (((uint32_t)vc[2]) << 8);
				int16_t raw_i = (int16_t)(vc[3] | (((uint32_t)vc[4]) << 8));

				/* uV = raw_v * 152587 / 1000 */
				unsigned measured_mv = (unsigned)(((uint64_t)raw_v * 152587ULL) / 1000000ULL);
				if (measured_mv >= 2800 && measured_mv <= 4600) {
					mv = measured_mv;
					sramOk = true;
				}

				/* uA = raw_i * 152587 / 1000; Linux negative = charging, Apple positive = charging */
				int measured_ma_qcom = (int)(((int64_t)raw_i * 152587LL) / 1000000LL);
				ma = -measured_ma_qcom;
			}

			uint8_t tb[4];
			if (readSramData(0x0550, tb, 4)) {
				uint16_t raw_t = (uint16_t)tb[2] | (((uint16_t)tb[3]) << 8);
				/* deci-Celsius = (raw_t * 625 / 1000) - 2730 */
				int temp_deci_c = (((int)raw_t * 625) / 1000) - 2730;
				if (temp_deci_c >= -200 && temp_deci_c <= 850) {
					temp_hundredths = temp_deci_c * 10;
					sramTempOk = true;
				}
			}

			releaseSram();
		}

		if (!sramOk) {
			/* Fallback plausible voltage curve if SRAM is busy */
			mv = 3600 + (percent * 600) / 100;
			ma = charging ? 500 : (external ? 0 : -350);
		}

		if (!sramTempOk) {
			/* Fallback to TSENS SoC hottest sensor if valid */
			if (op2_temp_max > -40 && op2_temp_max < 150) {
				temp_hundredths = op2_temp_max * 100;
			} else {
				temp_hundredths = 2500;
			}
		}

		uint8_t regs[8] = {
			rawSoc, (uint8_t)external, (uint8_t)charging,
			(uint8_t)full, (uint8_t)(mv >> 8), (uint8_t)(mv & 0xFF),
			(uint8_t)(temp_hundredths >> 8), (uint8_t)(temp_hundredths & 0xFF)
		};
		if (memcmp(regs, fLastRegs, sizeof(regs)) != 0) {
			int t_abs = (temp_hundredths < 0) ? -temp_hundredths : temp_hundredths;
			IOLog("OP2Battery: soc 0x%02x (%u%%) %umV %dma temp=%s%d.%02dC external=%d charging=%d full=%d sram_v=%d sram_t=%d\n",
			      rawSoc, percent, mv, ma, (temp_hundredths < 0) ? "-" : "",
			      t_abs / 100, t_abs % 100, external, charging, full, sramOk, sramTempOk);
			memcpy(fLastRegs, regs, sizeof(regs));
		}
	} else {
		percent = 100;
		mv = 4200;
		ma = 0;
		temp_hundredths = 2500;
		sramTempOk = false;
		external = true;
		charging = false;
		full = true;
	}

	publish(percent, mv, ma, temp_hundredths, external, external, charging, full, socOk, sramOk, sramTempOk);
}

void
OP2Battery::timerFired(OSObject *owner, IOTimerEventSource *sender)
{
	OP2Battery *self = OSDynamicCast(OP2Battery, owner);
	if (self && self->fRunning) {
		/*
		 * iOS 15 port: the charger (4 one-byte SPMI reads) is checked every 2 s, so plugging or pulling the cable shows
		 * within 2 s; the full poll (fuel gauge, its SRAM, RTC check) stays at 30 s. fLastRegs[1..3] hold external,
		 * charging and full as the last full poll saw them.
		 */
		bool external = false, charging = false, full = false;
		bool changed = self->readCharger(&external, &charging, &full) &&
		    (external != (bool)self->fLastRegs[1] || charging != (bool)self->fLastRegs[2] || full != (bool)self->fLastRegs[3]);
		if (changed) {
			IOLog("OP2Battery: charger now external=%d charging=%d full=%d\n", external, charging, full);
		}
		if (changed || ++self->fTicks >= 15) {
			self->fTicks = 0;
			self->poll();
		}
		sender->setTimeoutMS(2000);
	}
}

bool
OP2Battery::start(IOService *provider)
{
	IOLog("OP2Battery: starting PMI8994 battery service\n");
	if (!IOPMPowerSource::start(provider)) {
		IOLog("OP2Battery: IOPMPowerSource::start failed\n");
		return false;
	}

	fCore = (volatile uint32_t *)ml_io_map(OP2_SPMI_CORE_PHYS, OP2_SPMI_MAP_SIZE);
	if (fCore == NULL) {
		IOLog("OP2Battery: SPMI core map failed (0x%llx)\n", OP2_SPMI_CORE_PHYS);
		return false;
	}

	uint32_t ver = fCore[0];
	IOLog("OP2Battery: SPMI arbiter VERSION=0x%08x\n", ver);
	gOP2SpmiOwner = this;

	int enable = 1;
	(void)PE_parse_boot_argn("op2battery", &enable, sizeof(enable));
	fReal = (enable != 0);

	rtcStart();

	/* Probe peripheral subtypes to verify SPMI communication */
	if (fReal) {
		uint8_t sub = 0;
		if (spmiRead(OP2_PMI8994_SID, OP2_FG_SOC_BASE + 0x05, &sub, 1))
			IOLog("OP2Battery: FG SOC subtype=0x%02x\n", sub);
		if (spmiRead(OP2_PMI8994_SID, OP2_FG_BATT_BASE + 0x05, &sub, 1))
			IOLog("OP2Battery: FG BATT subtype=0x%02x\n", sub);
		if (spmiRead(OP2_PMI8994_SID, OP2_FG_MEMIF_BASE + 0x05, &sub, 1))
			IOLog("OP2Battery: FG MEMIF subtype=0x%02x\n", sub);
	}

	/* Initial poll before registering wakes powerd */
	poll();

	if (fReal) {
		fLoop = IOWorkLoop::workLoop();
		fTimer = IOTimerEventSource::timerEventSource(this, &OP2Battery::timerFired);
		if (fLoop && fTimer && fLoop->addEventSource(fTimer) == kIOReturnSuccess) {
			fTimerAdded = true;
			fRunning = true;
			fTimer->setTimeoutMS(2000);
		} else {
			IOLog("OP2Battery: workloop/timer setup failed; single-shot only\n");
		}
	}

	registerService();
	IOLog("OP2Battery: registered battery power source successfully\n");
	op2_light_start();
	return true;
}

void
OP2Battery::stop(IOService *provider)
{
	if (gOP2SpmiOwner == this) {
		gOP2SpmiOwner = NULL;
	}
	if (fLoop && fTimerAdded) {
		(void)fLoop->runAction(&OP2Battery::stopPolling, this);
		fLoop->removeEventSource(fTimer);
		fTimerAdded = false;
	}
	IOPMPowerSource::stop(provider);
}

IOReturn
OP2Battery::stopPolling(OSObject *owner, void *, void *, void *, void *)
{
	OP2Battery *self = OSDynamicCast(OP2Battery, owner);
	if (!self) {
		return kIOReturnBadArgument;
	}
	self->fRunning = false;
	if (self->fTimer) {
		self->fTimer->cancelTimeout();
		self->fTimer->disable();
	}
	return kIOReturnSuccess;
}

#endif /* ARM64_BOARD_CONFIG_MSM8994 */
