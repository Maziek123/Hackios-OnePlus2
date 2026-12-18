/*
 * op2_clock.c: the right time from the start of a boot (17 December 2026).
 *
 * The PM8994's clock chip keeps counting while the battery is in, but it counts from when the power chip came up, not
 * from 1970, and the phone's device tree forbids writing it (qcom,qpnp-rtc-write = <0>). So, as Android does, we keep
 * the difference: real time = counter + offset. The chip is only ever read (OP2Battery.cpp, op2_rtc_read()).
 *  - op2_clock_restore(), before launchd: offset from OP2_CLOCK_FILE -> the kernel's clock. Without a usable file the
 *    clock starts at the fixed date in OP2PlatformExpert.cpp, as before.
 *  - op2_clock_changed(), each time something sets the clock (timed, about 2.5 minutes after the kernel starts): a
 *    thread of its own compares counter + offset with the new time and rewrites the file when they differ by
 *    OP2_CLOCK_SLACK or more. timed's times scatter by several seconds from boot to boot; the counter does not.
 * A counter below the saved one was reset (battery out): the offset is wrong, so the clock starts at the saved time.
 * Design: HakiOS commit 6d5139e9 (credit in README on main). Boot-arg op2clock=0 turns both off.
 */
#if defined(ARM64_BOARD_CONFIG_MSM8994)

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/proc_internal.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/thread_act.h>
#include <libkern/OSAtomic.h>
#include <pexpert/pexpert.h>

void op2_clock_restore(void);
void op2_clock_changed(void);
int op2_rtc_read(uint32_t *secs);                         /* iokit/Kernel/arm/OP2Battery.cpp; 1 = read, running */
void op2_keep(const char *fmt, ...) __printflike(1, 2);   /* op2_keeplog.c */
#define CLOG(...) do { printf(__VA_ARGS__); op2_keep(__VA_ARGS__); } while (0)

#define OP2_CLOCK_FILE   "/private/var/db/op2clock"
#define OP2_CLOCK_LEN    64                               /* always this long: one sector, rewritten in place */
#define OP2_CLOCK_FLOOR  1794571200LL                     /* 13 November 2026, the fixed start date */
#define OP2_CLOCK_CEIL   (OP2_CLOCK_FLOOR + 10LL * 365 * 86400)
#define OP2_CLOCK_SLACK  15                               /* seconds */

static volatile UInt32 armed;        /* the restore step is over: later changes may be saved */
static volatile UInt32 saving;       /* the save thread runs */
static int64_t known_off;            /* the offset in the file, 0 = none */

static int
in_range(int64_t t)
{
	return t >= OP2_CLOCK_FLOOR && t <= OP2_CLOCK_CEIL;
}

/* "op2clock1 <offset> <counter> <time>": what to set the clock to, 0 = the file is not usable; *off: its offset if good */
static int64_t
clock_from_file(const char *text, uint32_t rtc, int64_t *off)
{
	long long o = 0, r = 0, t = 0;
	*off = 0;
	if (sscanf(text, "op2clock1 %lld %lld %lld", &o, &r, &t) != 3 || r < 0 || r > UINT32_MAX || !in_range(t) ||
	    o + r != t) {
		return 0;
	}
	if ((int64_t)rtc < r) {
		return t;                    /* counter was reset */
	}
	if (!in_range(o + (int64_t)rtc)) {
		return 0;
	}
	*off = o;
	return o + (int64_t)rtc;
}

static int
clock_file(enum uio_rw rw, char *buf)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	int resid = 0;
	int mode = (rw == UIO_WRITE) ? (FWRITE | O_CREAT) : FREAD;
	int err = vnode_open(OP2_CLOCK_FILE, mode | O_NOFOLLOW, 0644, 0, &vp, ctx);
	if (err != 0) {
		return err;
	}
	err = vn_rdwr(rw, vp, buf, OP2_CLOCK_LEN, 0, UIO_SYSSPACE, rw == UIO_WRITE ? (IO_SYNC | IO_UNIT) : 0,
	    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	if (err == 0 && resid != 0) {
		err = EIO;
	}
	if (err == 0 && rw == UIO_WRITE) {
		err = VNOP_FSYNC(vp, MNT_WAIT, ctx);
	}
	(void)vnode_close(vp, rw == UIO_WRITE ? FWRITE : FREAD, ctx);
	return err;
}

/* bsdinit_task: the root is mounted, launchd has not started. */
void
op2_clock_restore(void)
{
	char buf[OP2_CLOCK_LEN + 1] = "";
	uint32_t on = 1, rtc = 0;
	(void)PE_parse_boot_argn("op2clock", &on, sizeof(on));
	if (!on) {
		printf("OP2 CLOCK: off (op2clock=0)\n");
		return;
	}
	if (!op2_rtc_read(&rtc)) {
		CLOG("OP2 CLOCK: the clock chip cannot be read: fixed start date\n");
		return;                      /* nothing to save either */
	}
	int err = clock_file(UIO_READ, buf);
	buf[OP2_CLOCK_LEN] = '\0';
	int64_t off = 0, now = (err == 0) ? clock_from_file(buf, rtc, &off) : 0;
	if (now != 0) {
		known_off = off;
		clock_set_calendar_microtime((clock_sec_t)now, 0);
		CLOG("OP2 CLOCK: set to %lld (counter %u, offset %lld%s)\n", (long long)now, rtc, (long long)off,
		    off == 0 ? ": counter was reset, last saved time used" : "");
	} else {
		CLOG("OP2 CLOCK: counter %u, " OP2_CLOCK_FILE " %s (errno %d): fixed start date until the time is set\n", rtc,
		    err != 0 ? "cannot be read" : "is not usable", err);
	}
	OSMemoryBarrier();
	armed = 1;
}

static void
save_thread(__unused void *arg, __unused wait_result_t wr)
{
	char buf[OP2_CLOCK_LEN + 1];
	uint32_t rtc = 0;
	clock_sec_t s = 0;
	clock_usec_t us = 0;
	if (!op2_rtc_read(&rtc)) {
		goto out;
	}
	clock_get_calendar_microtime(&s, &us);
	int64_t off = (int64_t)s - (int64_t)rtc, d = off - known_off;
	if (!in_range((int64_t)s) || (known_off != 0 && d > -OP2_CLOCK_SLACK && d < OP2_CLOCK_SLACK)) {
		printf("OP2 CLOCK: set to %lld, %lld s from the counter's time: offset kept\n", (long long)s,
		    known_off != 0 ? (long long)d : 0LL);
		goto out;
	}
	memset(buf, ' ', sizeof(buf));
	int n = snprintf(buf, sizeof(buf), "op2clock1 %lld %u %lld", (long long)off, rtc, (long long)s);
	buf[n] = ' ';
	buf[OP2_CLOCK_LEN - 1] = '\n';
	int err = clock_file(UIO_WRITE, buf);
	if (err == 0) {
		known_off = off;
	}
	CLOG("OP2 CLOCK: offset %lld (counter %u) %s (errno %d)\n", (long long)off, rtc,
	    err == 0 ? "saved" : "NOT saved", err);
out:
	OSMemoryBarrier();
	saving = 0;
	thread_terminate(current_thread());
}

/* OP2PlatformExpert::setGMTTimeOfDay, with the kernel's settime lock held: no file work here. */
void
op2_clock_changed(void)
{
	thread_t th = THREAD_NULL;
	if (!armed || !OSCompareAndSwap(0, 1, &saving)) {
		return;
	}
	if (kernel_thread_start(save_thread, NULL, &th) != KERN_SUCCESS) {
		saving = 0;
		return;
	}
	thread_deallocate(th);
}
#endif /* ARM64_BOARD_CONFIG_MSM8994 */
