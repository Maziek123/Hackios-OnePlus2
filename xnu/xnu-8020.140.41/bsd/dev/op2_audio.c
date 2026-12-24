/*
 * Sound for iOS on the OnePlus 2, 2026-12-16 (docs/SOUND-PLAN.md): the plug-in OP2NullAudio.driver in mediaserverd writes
 * 48 kHz stereo to /dev/op2audio; this file passes it to the sound processor (op2_snd_core.h), which sends it to the
 * loudspeaker amplifier (OP2I2C.cpp op2_amp_on). op2_adsp.c starts the processor and then hands its thread over here.
 *
 * The stream and the amplifier run only while something is written, and 4 s longer. Remote command "tone [ms]": a soft
 * 350 Hz test tone. Boot-arg op2adsp=0 turns all of it off; op2snd=0 only the sound.
 */
#if defined(ARM64_BOARD_CONFIG_MSM8994)

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <miscfs/devfs/devfs.h>
#include <libkern/libkern.h>
#include <libkern/OSAtomic.h>
#include "op2_snd_core.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void IOSleep(unsigned int milliseconds);
extern int op2_amp_on(void);       /* OP2I2C.cpp; 0 = ok */
extern void op2_amp_off(void);
extern void op2_adsp_cx_poll(void);
extern void op2_keep(const char *fmt, ...) __printflike(1, 2);
/* Into the kept log and, for the USB log, the console */
#define SAY(f, ...) do { op2_keep(f, ##__VA_ARGS__); printf(f "\n", ##__VA_ARGS__); } while (0)
void op2_audio_main(vm_offset_t ch, vm_offset_t fifo, uint32_t fifo_size, uint32_t buf_pa);
bool op2_audio_tone(uint32_t ms);

#define TLMM_CFG(p)   (0x1000U + (p) * 0x10U)
#define PIN_ON        ((1U << 2) | (3U << 6))       /* function 1 (the sound link), 8 mA, no pull: Android's "active" */
#define PIN_OFF       ((1U << 2) | 1U)              /* function 1, 2 mA, pulled down: Android's "sleep" */

static struct op2_snd snd;
static struct op2_ring ring;
static volatile vm_offset_t ipc, tlmm, muxsel;
static volatile uint32_t ready;                     /* 1 = sound can be written */
static volatile uint32_t last_write;                /* ms */
static volatile uint32_t tone_want;
static volatile uint32_t is_open, in_write;
static uint8_t wbuf[4096 * 4] __attribute__((aligned(16)));

/* Kernel master volume and alert-slider state (2026-12-24). VirtualAudio's HardwareOnly volume never reaches the
 * plug-in, so Volume Up/Down change vol_permille here directly. slider_mode: 0 = normal, 1 = silence (mute), 2 = focus
 * (Focus itself is set in userland by op2sliderd watching kern.op2slidermode; sound stays unmuted for media in focus). */
static volatile uint32_t vol_permille = 700;
static volatile uint32_t slider_mode;

void
op2_audio_set_volume_permille(uint32_t p)
{
	if (p > 1000)
		p = 1000;
	if (vol_permille != p) {
		vol_permille = p;
		SAY("OP2 SOUND: master volume %u.%u%%", p / 10, p % 10);
	}
}

void
op2_audio_volume_step(int delta)
{
	int v = (int)vol_permille + delta;
	if (v < 0)
		v = 0;
	op2_audio_set_volume_permille((uint32_t)v);
}

void
op2_audio_set_slider_mode(uint32_t m)
{
	if (m > 2)
		return;
	if (slider_mode != m) {
		slider_mode = m;
		SAY("OP2 SOUND: slider mode %u (%s), volume %u.%u%%", m,
		    m == 1 ? "silence" : m == 2 ? "focus" : "normal", vol_permille / 10, vol_permille % 10);
	}
}

static int
vol_sysctl(struct sysctl_oid *oidp, __unused void *arg1, int arg2, struct sysctl_req *req)
{
	int v = (int)vol_permille;
	int err = sysctl_handle_int(oidp, &v, arg2, req);
	if (err)
		return err;
	if (req->newptr != USER_ADDR_NULL)
		op2_audio_set_volume_permille(v < 0 ? 0 : (uint32_t)v);
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, op2volume, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, vol_sysctl, "I",
    "kernel master volume in permille (0..1000)");

static int
slidermode_sysctl(struct sysctl_oid *oidp, __unused void *arg1, int arg2, struct sysctl_req *req)
{
	int v = (int)slider_mode;
	int err = sysctl_handle_int(oidp, &v, arg2, req);
	if (err)
		return err;
	if (req->newptr != USER_ADDR_NULL)
		op2_audio_set_slider_mode(v < 0 ? 0 : (uint32_t)v);
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, op2slidermode, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, slidermode_sysctl, "I",
    "alert slider mode: 0 normal, 1 silence, 2 focus");

static uint32_t
now_ms(void)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return (uint32_t)(ns / 1000000);
}

static void a_kick(void) { *(volatile uint32_t *)(ipc + 8) = 1U << 8; }
static void a_sleep(uint32_t ms) { IOSleep(ms); }
static void a_log(const char *what, uint32_t a, uint32_t b) { SAY("OP2 SOUND: %s: 0x%x 0x%x", what, a, b); }
static void a_fill(int16_t *out)
{
	ring_fill(&ring, out);
	uint32_t g = slider_mode == 1 ? 0 : vol_permille;
	if (g < 1000) {
		for (uint32_t i = 0; i < 2 * SND_FRAMES; i++)
			out[i] = (int16_t)((int32_t)out[i] * (int32_t)g / 1000);
	}
}

static void
pins(uint32_t cfg)
{
	for (uint32_t p = 58; p <= 60; p++) {           /* bit clock, word clock, data */
		*(volatile uint32_t *)(tlmm + TLMM_CFG(p)) = cfg;
	}
	SND_MB();
}

/* ---- /dev/op2audio ---- */

static int
audio_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	if (!ready) return ENXIO;
	if (!OSCompareAndSwap(0, 1, &is_open)) return EBUSY;
	return 0;
}

static int
audio_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	is_open = 0;
	return 0;
}

/* Never waits: what does not fit is thrown away, as late sound would be */
static int
audio_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int rc = 0;
	if (!ready) return ENXIO;
	if (!OSCompareAndSwap(0, 1, &in_write)) return EBUSY;
	while (rc == 0 && uio_resid(uio) >= 4) {
		uint32_t n = (uint32_t)MIN(uio_resid(uio), (user_ssize_t)sizeof(wbuf)) & ~3U;
		rc = uiomove((const char *)wbuf, (int)n, uio);
		if (rc == 0) {
			uint32_t f = n / 4, b = ring.block;
			ring.block = f > b ? f : b - (b - f) / 64;
			(void)ring_write(&ring, wbuf, f);
		}
	}
	last_write = now_ms() | 1;
	in_write = 0;
	return rc;
}

static const struct cdevsw audio_cdevsw = {
	.d_open = audio_open, .d_close = audio_close, .d_read = eno_rdwrt, .d_write = audio_write, .d_ioctl = eno_ioctl,
	.d_stop = eno_stop, .d_reset = eno_reset, .d_ttys = NULL, .d_select = eno_select, .d_mmap = eno_mmap,
	.d_strategy = eno_strat, .d_reserved_1 = eno_getc, .d_reserved_2 = eno_putc, .d_type = 0,
};

bool
op2_audio_tone(uint32_t ms)
{
	if (!ready || tone_want || ring.tone_left) return false;
	tone_want = ms < 1000 ? 1000 : ms > 5000 ? 5000 : ms;
	return true;
}

/* ---- the thread ---- */

static void
stream_off(void)
{
	op2_amp_off();                                  /* before the clock stops */
	snd_stop(&snd);
	pins(PIN_OFF);
}

void
op2_audio_main(vm_offset_t ch, vm_offset_t fifo, uint32_t fifo_size, uint32_t buf_pa)
{
	uint32_t on = 1, idle_since = 0, report = 0, fails = 0, retry = 0;
	bool amp = false;
	int rc;

	PE_parse_boot_argn("op2snd", &on, sizeof(on));
	if (!on) return;
	ipc = ml_io_map(0xf900d000UL, 0x1000);
	tlmm = ml_io_map(0xfd510000UL, 0x4000);
	muxsel = ml_io_map(0xfe037000UL, 0x1000);
	snd.buf = (volatile uint8_t *)ml_io_map(buf_pa, SND_MAP);
	snd.buf_pa = buf_pa;
	snd.ch = (volatile uint8_t *)ch;
	snd.fifo = (volatile uint8_t *)fifo;
	snd.fifo_size = fifo_size;
	snd.kick = a_kick;
	snd.sleep_ms = a_sleep;
	snd.log = a_log;
	snd.fill = a_fill;
	if (!ipc || !tlmm || !muxsel || !snd.buf) {
		SAY("OP2 SOUND: mapping failed");
		return;
	}
	for (uint32_t i = 0; i < SND_MAP; i += 4) {
		snd_w32(snd.buf + i, 0);
	}
	if ((rc = snd_open(&snd)) != 0 || (rc = 10 + snd_setup(&snd)) != 10) {
		SAY("OP2 SOUND: the sound processor does not answer (%d)", rc);
		return;
	}
	int major = cdevsw_add(-1, &audio_cdevsw);
	if (major < 0 || !devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "op2audio")) {
		SAY("OP2 SOUND: no device file");
		return;
	}
	ready = 1;
	SAY("OP2 SOUND: ready, /dev/op2audio");

	for (;;) {
		op2_adsp_cx_poll();
		uint32_t t = now_ms();
		bool want = tone_want != 0 || ring.tone_left != 0 || (last_write != 0 && t - last_write < 1000);
		if (want) idle_since = t;
		if (!snd.running && want && fails < 5 && (fails == 0 || t - retry > 3000)) {
			ring.rd = __atomic_load_n(&ring.wr, __ATOMIC_ACQUIRE);       /* nothing old */
			ring.flowing = false;
			*(volatile uint32_t *)muxsel = 0;                            /* I2S, as Android at every start */
			pins(PIN_ON);
			rc = snd_start(&snd);
			if (rc == 0) {
				IOSleep(20);
				(void)snd_pump(&snd);
				int a = op2_amp_on();
				amp = a == 0;
				SAY("OP2 SOUND: playing (%u ms to start), amplifier %s (%d)", now_ms() - t, amp ? "on" : "FAILED", a);
				report = t;
				if (amp) {
					fails = 0;
				} else {
					stream_off();
					fails++;
					retry = t;
				}
			} else {
				pins(PIN_OFF);
				fails++;
				retry = t;
				SAY("OP2 SOUND: start failed at step %d (try %u)", rc, fails);
			}
			if (fails >= 5) SAY("OP2 SOUND: giving up until the next boot");
		}
		if (snd.running) {
			if (tone_want) {
				ring_tone(&ring, tone_want);
				SAY("OP2 SOUND: test tone, %u ms", tone_want);
				tone_want = 0;
			}
			if (snd_pump(&snd)) {
				stream_off();
				SAY("OP2 SOUND: the stream broke off");
			} else if (t - idle_since > 4000) {
				stream_off();
				SAY("OP2 SOUND: idle, off; played %u buffers, %u failed, ran dry %u, skipped %u frames", snd.done,
				    snd.errors, ring.under, ring.skipped);
			} else if (t - report > 30000) {
				report = t;
				printf("OP2 SOUND: played %u buffers, %u failed, ran dry %u, skipped %u frames, odd %u\n", snd.done, snd.errors,
				    ring.under, ring.skipped, snd.odd);
			}
		} else {
			while (snd_poll(&snd)) { }
			if (fails >= 5) tone_want = 0;
		}
		if (snd.dead) {
			ready = 0;
			SAY("OP2 SOUND: the sound processor stopped; no sound until the next boot");
			return;
		}
		IOSleep(snd.running ? 4 : 50);
	}
}

#endif /* ARM64_BOARD_CONFIG_MSM8994 */
