/*
 * Built-in IOMobileFramebuffer for OnePlus 2 (MSM8994):
 * The continuous-splash framebuffer (1080x1920 BGRA at 0x03401000 in RAM,
 * scanned out by MDP5 hardware) as the main display, driven by CoreAnimation's
 * CPU renderer.
 *
 * IOMobileFramebuffer.framework counts /arm-io children with
 * device_type "display-subsystem", waits for services matching
 * IOServiceMatching("IOMobileFramebuffer"), opens each with type 0 and
 * reads canvas-width/canvas-height from the service's provider.
 * AppleCLCD matches the /arm-io/disp0 nub.
 *
 * User client selectors used by CoreAnimation:
 *   3  GetLayerDefaultSurface [layer, ?] -> [IOSurface port name]
 *   4  SwapBegin -> [swap id]
 *   5  SwapEnd, struct 0x46c: +0x50 swap id, +0x54 IOSurface id per layer
 *      (4 layers), +0x64 rect a / +0xc4 rect b per layer (int x,y,w,h),
 *      +0x104 enabled layer mask
 *   6  SwapWait, 7 GetID, 8 GetDisplaySize -> [w, h],
 *   12 RequestPowerChange [state]: 0 = display off, else on
 *   18 IsMainDisplay, 28 GetDotPitch,
 *   72 Enable/DisableNotifications [func, refcon, type, 0]
 *
 * SwapEnd records the swap; vsync timer presents frames into panel memory
 * at a throttled rate (boot-arg op2fb_hz, default 15 Hz) to prevent single-core
 * CPU starvation.
 */
#include "OP2Surface.h"
#include "OP2GPU.h"
#include "op2_rpm.h"

#if defined(ARM64_BOARD_CONFIG_MSM8994)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/system.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <sys/proc.h>
#include "apple_logo.h"

/*
 * G5b: with CoreAnimation on the GPU (metal=2 or more), a surface's pages are written by the GPU, which does not see
 * the CPU's caches, and read by the CPU here through a cached mapping. Clean+invalidate the range first, so the CPU
 * reads what the GPU wrote (round g5b-11: after the first frame the panel kept showing stale cached pixels, and the
 * phone looked frozen while backboardd drew new frames), and no dirty line from the CPU lands on top of it later.
 */
static inline void
op2_civac(vm_offset_t va, vm_size_t size)
{
	vm_offset_t addr = va & ~63ULL;
	vm_offset_t end = (va + size + 63ULL) & ~63ULL;
	__asm__ volatile("dsb sy" ::: "memory");
	while (addr + 256 <= end) {
		__asm__ volatile(
			"dc civac, %0\n"
			"dc civac, %1\n"
			"dc civac, %2\n"
			"dc civac, %3\n"
			: : "r"(addr), "r"(addr + 64), "r"(addr + 128), "r"(addr + 192) : "memory");
		addr += 256;
	}
	while (addr < end) {
		__asm__ volatile("dc civac, %0" : : "r"(addr) : "memory");
		addr += 64;
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

static bool
op2_gpu_renders(void)
{
	static int cached = -1;
	if (cached < 0) {
		uint32_t metal_level = 0;
		cached = PE_parse_boot_argn("metal", &metal_level, sizeof(metal_level)) && metal_level >= 2;
	}
	return cached != 0;
}

/*
 * Software rendering (no metal>=2; 2026-12-08, round swrender-20261208): damage-tracked copy into the panel buffers.
 * The full 1080x1920 copy (8.3 MB into the write-combined carveout) cost ~25 ms a present on the workloop thread
 * (FB PERF avg=24.7-28 ms, logs/daily-20261206-210919.log, daily-20261207-195925.log): half a core at ~20 fps next
 * to CoreAnimation's render thread on the other. Each panel buffer keeps a 64-bit hash per row segment of what it
 * holds; a present hashes the source segment (cached reads) and writes only the segments whose hash differs from the
 * destination buffer's. A one-word change always changes a segment's hash (each step of the hash is a bijection);
 * anything else that writes a panel buffer (boot progress bar, downsample, partial frames) invalidates its hashes.
 * Never used on the GPU path (metal>=2: copy unchanged). Boot-arg op2fb_damage=0: the plain full copy.
 */
#define OP2_FB_DMG_SEGS 4                    /* segments per row (1080 px: 270 px = 1080 bytes each) */
static uint64_t *op2_fb_dmg_hash[2];         /* [panel buffer][row * SEGS + seg] */
static uint32_t op2_fb_dmg_rows;             /* rows the arrays hold */
static bool op2_fb_dmg_valid[2];             /* buffer's hashes describe its content */
static uint64_t op2_fb_dmg_frames, op2_fb_dmg_full, op2_fb_dmg_none, op2_fb_dmg_segs, op2_fb_dmg_copied, op2_fb_dmg_us;

static bool
op2_fb_damage_on(void)
{
	static int v = -1;
	if (v < 0) {
		int a = 1;
		PE_parse_boot_argn("op2fb_damage", &a, sizeof(a));
		v = (a != 0 && !op2_gpu_renders()) ? 1 : 0;
	}
	return v == 1;
}

static inline void
op2_fb_dmg_invalidate(int idx)   /* -1: both buffers */
{
	if (idx < 0 || idx > 1) {
		op2_fb_dmg_valid[0] = op2_fb_dmg_valid[1] = false;
	} else {
		op2_fb_dmg_valid[idx] = false;
	}
}

static inline uint64_t
op2_fb_seg_hash(const uint64_t *p, uint32_t nwords)
{
	const uint64_t k1 = 0x9E3779B97F4A7C15ULL, k2 = 0xC2B2AE3D27D4EB4FULL;
	uint64_t a = 0x243F6A8885A308D3ULL, b = 0x13198A2E03707344ULL;
	uint32_t i = 0;
	/* two independent chains (the multiplier latency overlaps); rotate before the multiply: clang turns a rotate of
	 * a product into two multiplies, one per 64-bit word too many for the A53 */
	for (; i + 2 <= nwords; i += 2) {
		a ^= p[i];
		a = ((a << 31) | (a >> 33)) * k1;
		b ^= p[i + 1];
		b = ((b << 27) | (b >> 37)) * k2;
	}
	if (i < nwords) {
		a ^= p[i];
		a = ((a << 31) | (a >> 33)) * k1;
	}
	return a ^ ((b << 32) | (b >> 32));
}

/*
 * Copy a full frame (w x h, 32 bpp) into panel buffer idx, writing only changed segments. Returns false when it
 * cannot (no memory, misaligned rows): the caller then does the plain copy and invalidates idx.
 */
static bool
op2_fb_dmg_copy(uintptr_t src, uint32_t srcBpr, uintptr_t dst, uint32_t dstBpr, uint32_t w, uint32_t h, uint32_t idx)
{
	if (idx > 1 || w < OP2_FB_DMG_SEGS * 2 || h == 0 || ((src | srcBpr | dst | dstBpr) & 7) != 0) {
		return false;
	}
	if (op2_fb_dmg_hash[0] == NULL || op2_fb_dmg_rows < h) {
		uint64_t *n0 = (uint64_t *)IOMallocData((size_t)h * OP2_FB_DMG_SEGS * sizeof(uint64_t));
		uint64_t *n1 = (uint64_t *)IOMallocData((size_t)h * OP2_FB_DMG_SEGS * sizeof(uint64_t));
		if (n0 == NULL || n1 == NULL) {
			if (n0 != NULL) {
				IOFreeData(n0, (size_t)h * OP2_FB_DMG_SEGS * sizeof(uint64_t));
			}
			if (n1 != NULL) {
				IOFreeData(n1, (size_t)h * OP2_FB_DMG_SEGS * sizeof(uint64_t));
			}
			return false;
		}
		for (int b = 0; b < 2; b++) {
			if (op2_fb_dmg_hash[b] != NULL) {
				IOFreeData(op2_fb_dmg_hash[b], (size_t)op2_fb_dmg_rows * OP2_FB_DMG_SEGS * sizeof(uint64_t));
			}
		}
		op2_fb_dmg_hash[0] = n0;
		op2_fb_dmg_hash[1] = n1;
		op2_fb_dmg_rows = h;
		op2_fb_dmg_invalidate(-1);
	}
	uint64_t t0 = mach_absolute_time();
	bool valid = op2_fb_dmg_valid[idx];
	uint64_t *hash = op2_fb_dmg_hash[idx];
	uint32_t segw = (w / OP2_FB_DMG_SEGS) & ~1u;   /* even: segments start 8-byte aligned */
	uint32_t copied = 0;
	for (uint32_t y = 0; y < h; y++) {
		const uint8_t *srow = (const uint8_t *)(src + (uint64_t)y * srcBpr);
		uint8_t *drow = (uint8_t *)(dst + (uint64_t)y * dstBpr);
		uint64_t *hrow = hash + (uint64_t)y * OP2_FB_DMG_SEGS;
		uint32_t run = 0, runlen = 0;   /* byte offset and length of the pending run of changed segments */
		for (uint32_t sg = 0; sg < OP2_FB_DMG_SEGS; sg++) {
			uint32_t x0 = sg * segw;
			uint32_t pw = (sg == OP2_FB_DMG_SEGS - 1) ? (w - x0) : segw;
			uint64_t hv = op2_fb_seg_hash((const uint64_t *)(const void *)(srow + x0 * 4), (pw * 4) / 8);
			if ((pw & 1) != 0) {   /* odd last segment: its final pixel */
				hv ^= (uint64_t)*(const uint32_t *)(const void *)(srow + (x0 + pw - 1) * 4) * 0x100000001B3ULL;
			}
			if (valid && hrow[sg] == hv) {
				if (runlen != 0) {
					memcpy(drow + run, srow + run, runlen);
					runlen = 0;
				}
				continue;
			}
			hrow[sg] = hv;
			copied++;
			if (runlen == 0) {
				run = x0 * 4;
			}
			runlen += pw * 4;
		}
		if (runlen != 0) {
			memcpy(drow + run, srow + run, runlen);
		}
	}
	op2_fb_dmg_valid[idx] = true;
	op2_fb_dmg_frames++;
	op2_fb_dmg_segs += (uint64_t)h * OP2_FB_DMG_SEGS;
	op2_fb_dmg_copied += copied;
	if (copied == 0) {
		op2_fb_dmg_none++;
	} else if (copied == h * OP2_FB_DMG_SEGS) {
		op2_fb_dmg_full++;
	}
	op2_fb_dmg_us += ((mach_absolute_time() - t0) * 10) / 192;
	return true;
}

#ifndef IOMallocData
#define IOMallocData(sz) IOMalloc(sz)
#endif
#ifndef IOFreeData
#define IOFreeData(p, sz) IOFree((p), (sz))
#endif

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

static uint64_t op2_fb_last_kick = 0;
/*
 * Tearing diagnostic (2026-12-13, log only; docs/ARCTURUS-PORT.md): with direct scan-out the panel reads the page it
 * was pointed at from the kick until its transfer ends (next TE + ~12-14 ms, up to ~31 ms). op2_fb_scan_phys is that
 * page (0 in copy mode), op2_fb_scan_kick when it was kicked; OP2GPU.cpp's gemSubmit counts submissions that name the
 * page, by time since the kick.
 */
extern "C" {
volatile uint64_t op2_fb_scan_phys, op2_fb_scan_kick;
bool op2_fb_transfer(uint64_t *phys, uint64_t *start, uint64_t *end, bool *counted);
}
/*
 * The last transfer to the panel (2026-12-17, TEARPROOF, log only): its page, and when its rows leave (mach time). Start:
 * the next TE, from the line counter read at the kick. End: 12.2 ms later (measured by the XFER probe), without the
 * margin op2_fb_scan_end has. counted false: the counter was unusable, kick to kick + 31 ms. Odd seq: being changed.
 */
static volatile uint32_t op2_fb_xf_seq;
static volatile uint64_t op2_fb_xf_phys, op2_fb_xf_start, op2_fb_xf_end;
static volatile bool op2_fb_xf_counted;
#define OP2_FB_XFER_TICKS 234240ULL   /* 12.2 ms at 19.2 MHz */
bool
op2_fb_transfer(uint64_t *phys, uint64_t *start, uint64_t *end, bool *counted)
{
	for (int i = 0; i < 100; i++) {
		uint32_t s = __atomic_load_n(&op2_fb_xf_seq, __ATOMIC_ACQUIRE);
		*phys = op2_fb_xf_phys;
		*start = op2_fb_xf_start;
		*end = op2_fb_xf_end;
		*counted = op2_fb_xf_counted;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if ((s & 1) == 0 && s == __atomic_load_n(&op2_fb_xf_seq, __ATOMIC_RELAXED)) {
			return *phys != 0;
		}
	}
	return false;
}
static uint32_t op2_fb_td_presents, op2_fb_td_same, op2_fb_td_same_young;
/*
 * Timed release (2026-12-13, docs/ARCTURUS-PORT.md; boot-arg op2fb_release=0: released at the kick, as before): with
 * direct scan-out a swap is not completed (its page not free for CoreAnimation) until the panel has read the page:
 * op2_fb_scan_end, worked out at the kick from the ping-pong's line counter (next TE + 14 ms of transfer + 0.7 ms), or
 * 31 ms when the counter is unusable. Bounded: the 2026-12-04 release at the NEXT present froze the welcome screen.
 */
static volatile uint64_t op2_fb_scan_end;
static uint32_t op2_fb_rel_id;
static bool op2_fb_rel_pending;
static uint64_t op2_fb_rel_at;
static uint32_t op2_fb_rel_n, op2_fb_rel_counter_ok;
static uint64_t op2_fb_rel_us_sum;
static bool
op2_fb_release_on(void)
{
	static int on = -1;
	if (on < 0) {
		int v = 1;
		PE_parse_boot_argn("op2fb_release", &v, sizeof(v));
		on = v != 0;
	}
	return on != 0;
}
/* under the framebuffer's lock: a pending release whose time has come */
static bool
op2_fb_rel_due(uint32_t *completed)
{
	if (op2_fb_rel_pending && mach_absolute_time() >= op2_fb_rel_at) {
		if ((int32_t)(op2_fb_rel_id - *completed) > 0) {
			*completed = op2_fb_rel_id;
		}
		op2_fb_rel_pending = false;
		return true;
	}
	return false;
}
static uint32_t op2_fb_td_poll[5], op2_fb_td_block[5], op2_fb_td_busy;   /* by fLastSwapEndID - want: 0,1,2,3+,<0 */
static volatile bool op2_fb_ios_off = false;   /* iOS asked for display sleep and has not woken it (OP2I2C tap-to-wake) */
static volatile uint64_t op2_fb_last_present_abs = 0;   /* mach_absolute_time of the last present (op2_respring) */
static volatile uint32_t op2_fb_ui_frames = 0;
static volatile int op2_fb_swap_pid = 0;          /* the render server submitting frames (backboardd) */
static volatile uint32_t op2_fb_pid_frames = 0;    /* frames it submitted: a restarted backboardd starts at 0 */
extern "C" int proc_selfpid(void);   /* presents since boot: "the UI is up" once it reaches OP2_UI_UP */
/* 2026-12-13: the still lock screen draws only 6-20 frames by 120 s, so OP2_UI_UP is never reached before the first Home
 * press; frames 1-4 come while SpringBoard starts. OP2Buttons takes the 6th frame plus 5 s as "the lock screen is up". */
#define OP2_LOCK_UP 6
static volatile uint64_t op2_fb_lock_abs = 0;   /* mach_absolute_time of frame OP2_LOCK_UP */
#define OP2_UI_UP 150   /* boot: a few frames, then often 30-60 s without any while the lock screen loads (round 01:39) */
static uint64_t op2_fb_kick_count = 0;
static uint64_t op2_fb_present_count; /* moved up: vsyncFired timeline reads it */
/*
 * Display size reported to iOS (GetDisplaySize, selector 8; frame info). iOS 12 needed the iPhone 6 Plus Retina size
 * 1242x2208 (CoreAnimation dropped its 1242x2208 surfaces otherwise) and the kernel scaled each frame down to the
 * 1080x1920 panel. iOS 15's CoreAnimation already renders at 1080x1920 and the scaler then enlarged it to the
 * 1242x2208 page (D3, 2026-12-04). Boot-arg op2dispsize=1: report the panel size, no scaling either way.
 */
static bool
op2_fb_disp_native(void)
{
	static int v = -1;
	if (v < 0) {
		int a = 0;
		PE_parse_boot_argn("op2dispsize", &a, sizeof(a));
		v = (a == 1);
	}
	return v == 1;
}
static uint64_t op2_fb_swap_count;
extern "C" void op2_psnap_ustack(const char *tag);
extern uint64_t op2_surf_creates, op2_surf_create_fails;
extern "C" bool op2_fb_direct_scanout(void);
extern "C" bool op2_gpu_wait_surface(uint64_t phys, uint32_t timeout_ms);   /* OP2GPU.cpp */
extern uint32_t op2_hk_level, op2_hk_changes;   /* OP2Buttons.cpp: the chin Home key */
extern uint32_t op2_digi_posts, op2_digi_backboardd;   /* OP2Digitizer.cpp: touch events queued, backboardd connected */
extern uint64_t op2_scaler_transforms, op2_scaler_fails;
/*
 * FRAMES (2026-12-19, log only; op2frames=0: off). Where the render thread (the thread that ends swaps: backboardd's)
 * spends each frame: running on a CPU, held in gemSubmit for the page on the panel (OP2GPU.cpp, HOLD), waiting for GPU
 * fences (cpu_prep, wait_fence), blocked in SwapWait, waiting for a free core, and asleep otherwise (the next tick,
 * locks). A frame ends at SwapEnd; one 20 ms or more after the one before missed a refresh; 50 ms or more is an idle
 * gap, not counted. One line every 120 counted frames. The parts can overlap a little (a wait also runs some code).
 */
extern "C" {
volatile void *op2_fa_thread;                                    /* the render thread, once it ended a swap */
volatile uint64_t op2_fa_hold, op2_fa_fence, op2_fa_swapwait;    /* mach ticks it spent in each, since boot */
}
extern "C" uint64_t thread_get_runtime_self(void);
struct op2_fa_sum {
	uint32_t n;
	uint64_t len, cpu, sys, hold, fence, sw, core, rest;   /* mach ticks; sys: the kernel part of cpu */
};
static void
op2_fa_add(struct op2_fa_sum *s, uint64_t len, uint64_t cpu, uint64_t sys, uint64_t hold, uint64_t fence, uint64_t sw,
    uint64_t core)
{
	core = core > cpu ? core - cpu : 0;   /* the runnable timer counts the running time too (frames1): the real wait for a core */
	uint64_t used = cpu + hold + fence + sw + core;
	s->n++;
	s->len += len;
	s->cpu += cpu;
	s->sys += sys;
	s->hold += hold;
	s->fence += fence;
	s->sw += sw;
	s->core += core;
	s->rest += used < len ? len - used : 0;
}
/* an average of a sum in mach ticks, as "12.3" ms */
static const char *
op2_fa_ms(char *b, uint64_t sum, uint32_t n)
{
	uint64_t t = n ? sum / n / 1920 : 0;   /* 1920 ticks of 19.2 MHz = 0.1 ms */
	snprintf(b, 12, "%llu.%llu", t / 10, t % 10);
	return b;
}
static void
op2_fa_log(const char *what, const struct op2_fa_sum *s)
{
	char a[12], c[12], y[12], h[12], f[12], w[12], k[12], r[12];
	IOLog("OP2 FB FRAMES: %s %u: %s ms = cpu %s (kernel %s) + held %s + gpu wait %s + swapwait %s + no core %s + asleep %s\n",
	    what, s->n, op2_fa_ms(a, s->len, s->n), op2_fa_ms(c, s->cpu, s->n), op2_fa_ms(y, s->sys, s->n), op2_fa_ms(h, s->hold, s->n),
	    op2_fa_ms(f, s->fence, s->n), op2_fa_ms(w, s->sw, s->n), op2_fa_ms(k, s->core, s->n), op2_fa_ms(r, s->rest, s->n));
}
/* the calling thread's runnable time (running or waiting for a core) and its kernel (system) time, in mach ticks */
static uint64_t
op2_fa_runnable(uint64_t *sys)
{
	time_value_t u, s, r;
	thread_read_times(current_thread(), &u, &s, &r);
	*sys = ((uint64_t)s.seconds * 1000000ULL + (uint64_t)s.microseconds) * 192ULL / 10ULL;
	return ((uint64_t)r.seconds * 1000000ULL + (uint64_t)r.microseconds) * 192ULL / 10ULL;
}
/*
 * PIN (2026-12-19; op2pin=0: off): the render thread (the one that ends swaps) runs on the A57 that OP2CPU.cpp brought up,
 * once there is one. FRAMES (frames1, 10:47) showed its CPU work per frame decides the late frames; an A57 does more per
 * clock than an A53. Bound once per thread, at its first SwapEnd; a restarted backboardd's new thread is bound again.
 */
extern "C" volatile int op2_big_cpu;   /* OP2CPU.cpp */
extern "C" processor_t cpu_to_processor(int cpu);
extern "C" processor_t thread_bind(processor_t processor);
static void
op2_pin_render(void)
{
	static int on = -1;
	static void *pinned;
	if (on < 0) {
		int v = 1;
		PE_parse_boot_argn("op2pin", &v, sizeof(v));
		on = v != 0;
	}
	int big = op2_big_cpu;
	void *self = (void *)current_thread();
	if (!on || big < 0 || pinned == self) {
		return;
	}
	processor_t p = cpu_to_processor(big);
	if (p == PROCESSOR_NULL) {
		return;
	}
	pinned = self;
	thread_bind(p);
	thread_block(THREAD_CONTINUE_NULL);   /* the binding takes effect at the next dispatch */
	IOLog("OP2 FB: render thread (pid %d) pinned to cpu %d, an A57 (op2pin=0: off)\n", proc_selfpid(), big);
}
/* SwapEnd, in the caller's thread */
static void
op2_fa_frame(void)
{
	static int on = -1;
	if (on < 0) {
		int v = 1;
		PE_parse_boot_argn("op2frames", &v, sizeof(v));
		on = v != 0;
	}
	if (!on) {
		return;
	}
	static uint64_t pT, pCpu, pSys, pHold, pFence, pSw, pCore;
	static struct op2_fa_sum hit, miss;
	static uint32_t gaps;
	uint64_t sys = 0;
	uint64_t now = mach_absolute_time(), cpu = thread_get_runtime_self(), core = op2_fa_runnable(&sys);
	uint64_t hold = op2_fa_hold, fence = op2_fa_fence, sw = op2_fa_swapwait;
	void *self = (void *)current_thread();
	if (op2_fa_thread == self && pT != 0) {
		uint64_t len = now - pT;
		if (len >= 960000ULL) {   /* 50 ms */
			gaps++;
		} else {
			op2_fa_add(len >= 384000ULL ? &miss : &hit, len, cpu - pCpu, sys >= pSys ? sys - pSys : 0, hold - pHold,
			    fence - pFence, sw - pSw, core - pCore);
		}
	}
	op2_fa_thread = self;
	pT = now;
	pCpu = cpu;
	pSys = sys;
	pHold = hold;
	pFence = fence;
	pSw = sw;
	pCore = core;
	if (hit.n + miss.n >= 120) {
		op2_fa_log("on time", &hit);
		op2_fa_log("late", &miss);
		IOLog("OP2 FB FRAMES: %u idle gaps of 50 ms or more\n", gaps);
		bzero(&hit, sizeof(hit));
		bzero(&miss, sizeof(miss));
		gaps = 0;
	}
}
static uint64_t op2_fb_begin_count;    /* SwapBegin calls (selector 4) */
static uint64_t op2_fb_swapwait_busy;  /* SwapWait polls answered busy (page not released yet) */
static uint64_t op2_fb_cancel_count;   /* SwapCancel calls (selector 52, iOS 15) */
class AppleCLCD; /* fwd: full type below, before use */
static AppleCLCD *op2_fb_instance = NULL; /* set in start(), for deadline dump */
static uint32_t op2_fb_last_shown = 0;    /* mirror of present()'s sLastShown */
static uint64_t op2_fb_last_direct_phys = 0; /* physical address of presented surface */
static uint8_t op2_fb_last_rec[0x278];    /* last swap record, for deadline dump */
static uint32_t op2_fb_last_nz = 0;       /* its sampled content */
static uint64_t op2_fb_last_pc = 0;

/* Minimum spacing between DSI kicks, in 19.2 MHz ticks (presentPending defers frames to it). Without the panel's TE:
 * 15.6 ms, the time a command-mode transfer takes. With TE (op2_fb_te_setup) each transfer waits for the panel's next
 * refresh (up to 16.7 ms) and then takes ~14 ms, so two refreshes, 33.4 ms: the next frame's copy into the buffer
 * just shown never overtakes the panel still reading it. */
static uint64_t op2_fb_kick_ticks = 300000ULL;
static bool op2_fb_te_on = false;

/*
 * 2026-12-08, measurement for direct scanout (read-only): what marks the end of a command-mode transfer on this MDSS?
 * For the first 8 kicks, sample every 0.5 ms for 40 ms: MDP INTR_STATUS (0xfd900114; INTR_EN at 0x110), DSI0
 * INT_CTRL (+0x110), CTL0 FLUSH (+0x18, its bits clear when latched), ping-pong INT_COUNT_VAL (+0x14) and LINE_COUNT
 * (+0x2c). Each register's changes (time in 0.5 ms steps, new value) go to the kept log (op2_keep): the first kicks
 * happen at boot, before the console wraps. Boot-arg op2xfer=0: off.
 */
extern "C" void op2_keep(const char *fmt, ...) __printflike(1, 2);
extern "C" bool op2_buttons_published(void);   /* OP2Buttons.cpp */
static volatile uint32_t *op2_fb_mdptop, *op2_fb_dsi0, *op2_fb_pp0;
/*
 * Black lines (2026-12-17): the MDP's own registers are at mdss + 0x1000 (device tree qcom,mdss-mdp-reg-offset), so
 * INTR_STATUS is 0xfd901014 (the XFER probe above reads 0xfd900114, which is not it). Offsets from the phone's Android
 * kernel (mdss_mdp_hwio.h, mdss_dsi_host.c). op2_fb_link_check() runs before every kick: was the last transfer really
 * over, and did the DSI link report an error? Counted only; printed with the TEARDIAG line.
 */
static volatile uint32_t *op2_fb_mdpreg, *op2_fb_vbif, *op2_fb_lm0, *op2_fb_mmcc, *op2_fb_pipe;
#define OP2_MDP_INTR_STATUS  (0x014 / 4)
#define OP2_MDP_INTR_CLEAR   (0x018 / 4)
#define OP2_MDP_PP0_DONE     (1u << 8)
#define OP2_DSI_FIFO_ERR     0xcccc4489u
static uint32_t op2_fb_lk_n, op2_fb_lk_early, op2_fb_lk_fifo, op2_fb_lk_fifo_bits, op2_fb_lk_ack, op2_fb_lk_ack_bits,
    op2_fb_lk_phy, op2_fb_lk_tmo, op2_fb_lk_line;
static uint32_t
op2_fb_dsi_errors(void)
{
	uint32_t f = op2_fb_dsi0[0x0c / 4], a = op2_fb_dsi0[0x68 / 4], y = op2_fb_dsi0[0xb4 / 4], t = op2_fb_dsi0[0xc0 / 4];
	if (f & OP2_DSI_FIFO_ERR) {
		op2_fb_lk_fifo++;
		op2_fb_lk_fifo_bits |= f & OP2_DSI_FIFO_ERR;
		op2_fb_dsi0[0x0c / 4] = f;      /* write 1 to clear, as Linux's mdss_dsi_fifo_status */
	}
	if (a) {
		op2_fb_lk_ack++;
		op2_fb_lk_ack_bits |= a;
		op2_fb_dsi0[0x68 / 4] = a;
	}
	op2_fb_lk_phy += (y & 0x11111) != 0;
	op2_fb_lk_tmo += (t & 0x0111) != 0;
	return f & OP2_DSI_FIFO_ERR;
}
static void
op2_fb_link_check(void)
{
	if (op2_fb_mdpreg == NULL || op2_fb_dsi0 == NULL || op2_fb_pp0 == NULL) {
		return;
	}
	op2_fb_lk_n++;
	if ((op2_fb_mdpreg[OP2_MDP_INTR_STATUS] & OP2_MDP_PP0_DONE) == 0) {
		op2_fb_lk_early++;
		op2_fb_lk_line = op2_fb_pp0[0x2c / 4] & 0xffff;
	}
	op2_fb_mdpreg[OP2_MDP_INTR_CLEAR] = OP2_MDP_PP0_DONE;
	op2_fb_dsi_errors();
}
static void
op2_fb_xfer_probe(volatile uint32_t *ctl)
{
	static int on = -1;
	static uint32_t n;
	if (on < 0) {
		on = 1;
		PE_parse_boot_argn("op2xfer", &on, sizeof(on));
	}
	if (!on || n >= 8 || op2_fb_mdptop == NULL || op2_fb_dsi0 == NULL || op2_fb_pp0 == NULL) {
		return;
	}
	n++;
	volatile uint32_t *src[4] = { &op2_fb_mdptop[0x114 / 4], &op2_fb_dsi0[0x110 / 4], &ctl[0x18 / 4], &op2_fb_pp0[0x2c / 4] };
	static const char nm[4] = { 'T', 'D', 'F', 'P' };
	uint32_t last[4], at[4][4], val[4][4], cnt[4] = { 0, 0, 0, 0 };
	for (int r = 0; r < 4; r++) {
		last[r] = *src[r];
	}
	uint32_t l0 = op2_fb_pp0[0x14 / 4] & 0xffff, lmin = l0, lmax = l0;
	for (uint32_t t = 1; t <= 80; t++) {
		IODelay(500);
		for (int r = 0; r < 4; r++) {
			uint32_t v = *src[r];
			if (v != last[r]) {
				if (cnt[r] < 4) {
					at[r][cnt[r]] = t;
					val[r][cnt[r]] = v;
				}
				cnt[r]++;
				last[r] = v;
			}
		}
		uint32_t l = op2_fb_pp0[0x14 / 4] & 0xffff;
		lmin = l < lmin ? l : lmin;
		lmax = l > lmax ? l : lmax;
	}
	char buf[320];
	int k = snprintf(buf, sizeof buf, "OP2 XFER kick %u: EN %x", n, op2_fb_mdptop[0x110 / 4]);
	for (int r = 0; r < 4 && k < (int)sizeof buf - 40; r++) {
		k += snprintf(buf + k, sizeof buf - k, "; %c %x", nm[r], *src[r]);
		for (uint32_t i = 0; i < cnt[r] && i < 4 && k < (int)sizeof buf - 24; i++) {
			k += snprintf(buf + k, sizeof buf - k, " @%u=%x", at[r][i], val[r][i]);
		}
		if (cnt[r] > 4 && k < (int)sizeof buf - 12) {
			k += snprintf(buf + k, sizeof buf - k, " (+%u)", cnt[r] - 4);
		}
	}
	if (k < (int)sizeof buf - 30) {
		snprintf(buf + k, sizeof buf - k, "; line %u..%u from %u", lmin, lmax, l0);
	}
	op2_keep("%s", buf);
	IOLog("%s\n", buf);
}

/*
 * Kicks timed to the panel's TE (op2kick60; boot-arg op2kick60=0: the fixed 33.4 ms spacing as before). Ported
 * 2026-12-13 from branch rescue-20261212 (2026-12-09 work), using op2_fb_scan_end below as the transfer's end. With
 * the tear check on, a transfer starts at the panel's next TE and takes ~12.2 ms (measured by the XFER probe); the fixed
 * spacing assumed the worst case (a whole refresh of waiting) every time, so the screen never passed 30 fps. Now the
 * next kick may go once the transfer that the last kick started is over (op2_fb_scan_end: worked out at the kick from
 * the ping-pong's line counter, next TE + 1710 lines ~14.1 ms; 31 ms when the counter is unusable). Up to one transfer
 * per refresh, never a flip or START during a transfer. On 9 Dec it was only tried while CoreAnimation delivered 9-25
 * fps (kicks 40-107 ms apart), so the 30 fps cap was never the limit there.
 */
static uint64_t op2_fb_k60_gap_sum, op2_fb_k60_gap_n;
static bool
op2_fb_k60_on_arg(void)
{
	static int on = -1;
	if (on < 0) {
		int v = 1;
		PE_parse_boot_argn("op2kick60", &v, sizeof(v));
		on = v != 0;
	}
	return on != 0;
}
static bool
op2_fb_k60_on(void)
{
	return op2_fb_k60_on_arg() && op2_fb_te_on && op2_fb_pp0 != NULL;
}
/* Earliest mach time for the next kick; slack: the fixed spacing's allowance (presentPending 0, the kick 20000). */
static uint64_t
op2_fb_kick_earliest(uint64_t slack)
{
	if (op2_fb_last_kick == 0) {
		return 0;
	}
	if (op2_fb_k60_on() && op2_fb_scan_end > op2_fb_last_kick) {
		return op2_fb_scan_end;
	}
	return op2_fb_last_kick + op2_fb_kick_ticks - slack;
}

static void
op2_fb_kick_panel(volatile uint32_t *ctl)
{
	if (ctl == NULL) {
		return;
	}
	uint64_t now = mach_absolute_time();
	/* Wait for the previous transfer: fixed spacing (14.6 ms; 32.3 ms with TE), or op2kick60's transfer end */
	uint64_t earliest = op2_fb_kick_earliest(20000ULL);
	if (earliest > now) {
		uint32_t us = (uint32_t)(((earliest - now) * 10) / 192);
		if (us > 50000) {
			us = 50000;
		}
		if (us > 0) {
			IODelay(us);
		}
	}
	uint64_t kick_at = mach_absolute_time();
	if (op2_fb_last_kick != 0 && kick_at - op2_fb_last_kick < 2 * 19200000ULL) {
		op2_fb_k60_gap_sum += kick_at - op2_fb_last_kick;   /* KICK60 line: average spacing while frames flow */
		op2_fb_k60_gap_n++;
	}
	op2_fb_last_kick = kick_at;
	op2_fb_scan_kick = op2_fb_last_kick;
	{
		/* when the panel will have read this frame: INT_COUNT_VAL (+0x14) is reset to 1920 by each TE, 1932 lines a
		 * refresh, 165 ticks of 19.2 MHz a line; the transfer starts at the next TE and takes ~12.2 ms (14 counted) */
		uint64_t end = op2_fb_last_kick + 31ULL * 19200ULL;
		uint64_t xf_start = op2_fb_last_kick, xf_end = end;
		bool xf_counted = false;
		if (op2_fb_te_on && op2_fb_pp0 != NULL) {
			uint32_t line = op2_fb_pp0[0x14 / 4] & 0xffff;
			if (line + 8 >= 1920 && line <= 1920 + 1932 + 64) {
				uint32_t since = line > 1920 ? line - 1920 : 0;
				uint32_t to_te = since < 1932 ? 1932 - since : 0;
				if (to_te < 24) {
					to_te += 1932;   /* too close to this TE to catch it: the next one */
				}
				end = op2_fb_last_kick + (uint64_t)(to_te + 1630 + 80) * 165ULL;
				op2_fb_rel_counter_ok++;
				xf_start = op2_fb_last_kick + (uint64_t)to_te * 165ULL;
				xf_end = xf_start + OP2_FB_XFER_TICKS;
				xf_counted = true;
			}
		}
		op2_fb_scan_end = end;
		__atomic_add_fetch(&op2_fb_xf_seq, 1, __ATOMIC_ACQ_REL);
		op2_fb_xf_phys = op2_fb_scan_phys;
		op2_fb_xf_start = xf_start;
		op2_fb_xf_end = xf_end;
		op2_fb_xf_counted = xf_counted;
		__atomic_add_fetch(&op2_fb_xf_seq, 1, __ATOMIC_ACQ_REL);
	}
	op2_fb_kick_count++;
	op2_fb_link_check();

	__asm__ volatile("dsb sy" ::: "memory");
	ctl[0x18 / 4] = 0x00020041;              /* CTL0_FLUSH: VIG0 (bit 0) | LM0 (bit 6) | CTL (bit 17) */
	__asm__ volatile("dsb sy" ::: "memory");
	ctl[0x1c / 4] = 1;                       /* CTL0_START: kick DSI command-mode transfer */
	__asm__ volatile("dsb sy" ::: "memory");
	op2_fb_xfer_probe(ctl);
}

enum {
	kOP2FBGetLayerDefaultSurface  = 3,
	kOP2FBSwapBegin               = 4,
	kOP2FBSwapEnd                 = 5,
	kOP2FBSwapWait                = 6,
	kOP2FBGetID                   = 7,
	kOP2FBGetDisplaySize          = 8,
	kOP2FBRequestPowerChange      = 12,
	kOP2FBIsMainDisplay           = 18,
	kOP2FBGetDotPitch             = 28,
	kOP2FBSurfaceIsReplaceable    = 49,
	kOP2FBNotifications           = 72,
	kOP2FBChangeFrameInfo         = 73,
	kOP2FBSupportedFrameInfo      = 74,
	kOP2FBDebugCopyPanel          = 96,   /* OP2 debug: the panel's front buffer (what is on screen) -> caller */
};

#define OP2_FB_SWAP_REC_SIZE          0x46c
/*
 * iOS 15 (2026-12-04, IOMobileFramebuffer.framework disassembly): the SwapEnd struct is 792 bytes; SwapBegin stores
 * the swap id at +0x50 (iOS 12 code read +0x40, always 0 here, so SwapWait and the completed id never matched a real
 * swap). Layer surface ids +0x54 + 4n and the enable mask +0x104 are the fallbacks present() already uses.
 */
#define OP2_FB_SWAP_ID_OFF            0x50
#define OP2_FB_LAYERS                 4
#define OP2_FB_NOTIFY_TYPES           8
#define OP2_FB_NOTIFY_VSYNC           5
#define OP2_FB_VSYNC_US               16667   /* 60 Hz */
/*
 * ios15: vsync tick period, boot-arg op2vsync_us (default 16667 = 60 Hz). backboardd redraws in software on every
 * tick while it has vsync notifications on, which is almost always: at 60 Hz that took half of the one CPU
 * (logs/daily-20261203-220952.log, OP2 PSNAP: backboardd 243 s of 483 s) and starved installd and lsd, so data
 * migration crawled. op2vsync_us=100000 (10 Hz) gives that time back. Read in start().
 */
static uint32_t op2_fb_vsync_us = OP2_FB_VSYNC_US;
static uint64_t op2_fb_ticks_min = 3600;      /* vsync ticks in a minute, for the TL timeline */
#define OP2_FB_DOT_PITCH              401     /* ppi, 5.5" 1080x1920 */
#define OP2_FB_FORMAT_BGRA            0x42475241
#define OP2_FB_DEFAULT_PHYS           0x03401000ULL
#define OP2_FB_DEFAULT_WIDTH          1080
#define OP2_FB_DEFAULT_HEIGHT         1920
#define OP2_FB_DEFAULT_ROWBYTES       4352    /* 1088 * 4 */

class IOAcceleratorES : public IOService {
	OSDeclareDefaultStructors(IOAcceleratorES);
};
OSDefineMetaClassAndStructors(IOAcceleratorES, IOService);

class AGXAccelerator : public IOAcceleratorES {
	OSDeclareDefaultStructors(AGXAccelerator);
public:
	virtual IOReturn newUserClient(task_t owningTask, void *securityID,
	    UInt32 type, OSDictionary *properties,
	    IOUserClient **handler) APPLE_KEXT_OVERRIDE;
	virtual IOReturn newUserClient(task_t owningTask, void *securityID,
	    UInt32 type, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AGXAccelerator, IOAcceleratorES);

IOReturn
AGXAccelerator::newUserClient(task_t owningTask, void *securityID,
    UInt32 type, OSDictionary *properties,
    IOUserClient **handler)
{
	OP2GPU *gpu = OP2GPU::getInstance();
	if (gpu) {
		return gpu->newUserClient(owningTask, securityID, type, properties, handler);
	}
	return kIOReturnNotReady;
}

IOReturn
AGXAccelerator::newUserClient(task_t owningTask, void *securityID,
    UInt32 type, IOUserClient **handler)
{
	return newUserClient(owningTask, securityID, type, NULL, handler);
}

class IOMobileFramebuffer : public IOService {
	OSDeclareDefaultStructors(IOMobileFramebuffer);
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

class IOMobileFramebufferUserClient;

class AppleCLCD : public IOMobileFramebuffer {
	OSDeclareDefaultStructors(AppleCLCD);

	IOWorkLoop         *fWorkLoop;
	IOWorkLoop         *fVsyncLoop;
	IOTimerEventSource *fVsync;
	uint64_t            fVsyncCount;

	static void vsyncFired(OSObject *owner, IOTimerEventSource *sender);

public:
	uint64_t      fPhys;
	uint32_t      fWidth, fHeight, fRowBytes;
	uintptr_t     fPixels;          /* kernel mapping of the panel memory */
	IOMemoryMap  *fMap;
	OP2Surface   *fSurface;         /* the panel memory as an IOSurface */
	IOLock       *fLock;            /* swaps and client list */
	OSArray      *fClients;
	uint32_t      fSwapID;
	bool          fConsolePaused;
	uint8_t       fPending[OP2_FB_SWAP_REC_SIZE];     /* latest swap, not yet shown */
	bool          fDirty;
	uint32_t      fFlushTicks;      /* vsync ticks between panel copies */
	bool          fPowerOff;        /* RequestPowerChange(0) */
	uint32_t      fFadeStep;        /* fade-out steps done while off */
	volatile uint32_t *fMdpCtl;
	volatile uint32_t *fMdpPP;
	volatile uint32_t *fDsi0;
	volatile uint32_t *fActivePipe;
	uint32_t           fPipeFlushBit;
	bool               fPipeHasScaler;   /* VIG pipes can downscale in hardware (MDP5 QSEED phase-step) */

	uint64_t      fBootStartMachTime;
	uint32_t      fLastProgressPct;
	bool          fUserlandTookOver;
	bool          fClientUI;             /* op2fb_client_ui: show client surfaces when server is blank */

	/*
	 * Double-buffered panel scanout. Buffer 0 is the LK splash memory
	 * (fPhys), buffer 1 a carveout slot. present() always writes the
	 * buffer the panel is NOT reading, then flips VIG0 SRC0 and kicks,
	 * so a DSI transfer never reads a half-written frame (the old
	 * "half the screen is stale/blank" tearing).
	 */
	uint64_t            fBufPhys[2];
	uintptr_t           fBufPixels[2];
	IOMemoryDescriptor *fBufMem;
	IOMemoryMap        *fBufMap;
	uint32_t            fFrontBuf;
	bool                fDoubleBuffer;

	/* Swap completion: SwapEnd arms an immediate present; SwapWait
	 * blocks the render server until its frame has left its buffer. */
	IOTimerEventSource *fPresentNow;
	uint32_t            fLastSwapEndID;
	uint32_t            fCompletedSwapID;
	uint32_t            fShownSwapID;       /* swap on the panel now; released when the next one is shown */
	bool                fSwapWaitEnabled;

	/* 2026-11-17 flash fix: copy at swap time, flip+kick when the DSI
	 * spacing allows. fEarlyCopy is set by presentPending for one present()
	 * call; that call either copies into the back buffer and leaves the
	 * flip pending (fFlipPending) or refuses (fEarlyRejected). */
	bool                fEarlyCopy;
	bool                fEarlyRejected;
	bool                fFlipPending;
	uint32_t            fFlipIdx;
	uintptr_t           fFlipPixels;
	uint64_t            fFlipPhys;
	void flipAndKick(void);
	IOWorkLoop *gateLoop(void) { return fWorkLoop; }   /* remote commands for the black lines */

	static void presentNowFired(OSObject *owner, IOTimerEventSource *sender);
	void presentPending(void);

	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void addClient(IOMobileFramebufferUserClient *client);
	void removeClient(IOMobileFramebufferUserClient *client);
	void swap(const uint8_t *rec);
	void present(const uint8_t *rec);
	void drawProgressBar(uint32_t percent);
};

OSDefineMetaClassAndStructors(AppleCLCD, IOMobileFramebuffer);

class IOMobileFramebufferUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

public:
	AppleCLCD          *fFB;
	task_t              fTask;
	mach_port_t         fPort;
	io_user_reference_t fFunc[OP2_FB_NOTIFY_TYPES];
	io_user_reference_t fRefcon[OP2_FB_NOTIFY_TYPES];

	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn registerNotificationPort(mach_port_t port, UInt32 type,
	    io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;
	IOReturn op2ExternalMethod(uint32_t selector, IOExternalMethodArguments *args);   /* ios15: main's body */
	void notify(uint32_t type, const uint64_t *values, uint32_t count);
};

OSDefineMetaClassAndStructors(IOMobileFramebufferUserClient, IOUserClient);

void
AppleCLCD::drawProgressBar(uint32_t percent)
{
	if (fPixels == 0) return;
	/*
	 * Into the back buffer, then flip and kick (flipAndKick), as iOS frames are: drawn into the buffer the panel was
	 * reading, each step of the bar showed as a flash of stripes while the progress bar filled (user, 2026-11-29).
	 * Both buffers hold the boot picture (the back one is a copy made when double buffering started); the bar is
	 * redrawn whole every step, so the buffer one step behind is right again the next time it is drawn into.
	 */
	uint32_t backIdx = fFrontBuf ^ 1;
	bool dbl = fDoubleBuffer && fActivePipe != NULL && fBufPixels[backIdx] != 0 && fBufPhys[backIdx] != 0;
	uint8_t *fb = (uint8_t *)(dbl ? fBufPixels[backIdx] : fPixels);
	op2_fb_dmg_invalidate(-1);   /* the bar is drawn behind the damage hashes (software path) */

	int32_t bar_w = 440;
	int32_t bar_h = 12;
	int32_t bx0 = (int32_t)(fWidth / 2) - (bar_w / 2); /* 540 - 220 = 320 */
	int32_t by0 = 1145;   /* 60 px below the logo (logo 835..1085); was 1030 under the 237 px Apple logo */
	int32_t bx1 = bx0 + bar_w;                          /* 760 */
	int32_t by1 = by0 + bar_h;                          /* 1157 */
	if (percent > 100) percent = 100;
	int32_t fill_x = bx0 + (bar_w * (int32_t)percent) / 100;

	int32_t cr = bar_h / 2; /* 6 px radius */
	int32_t cy = by0 + cr;
	int32_t lcx = bx0 + cr;
	int32_t rcx = bx1 - cr;

	for (int32_t y = by0; y < by1; y++) {
		if (y < 0 || y >= (int32_t)fHeight) continue;
		uint32_t *row = (uint32_t *)(void *)(fb + (uint32_t)y * fRowBytes);
		for (int32_t x = bx0; x < bx1; x++) {
			if (x < 0 || x >= (int32_t)fWidth) continue;
			bool inside = true;
			if (x < lcx) {
				int32_t dx = x - lcx;
				int32_t dy = y - cy;
				if (dx * dx + dy * dy > cr * cr) inside = false;
			} else if (x > rcx) {
				int32_t dx = x - rcx;
				int32_t dy = y - cy;
				if (dx * dx + dy * dy > cr * cr) inside = false;
			}
			if (inside) {
				if (x <= fill_x) {
					row[x] = 0xFFFFFFFFu;
				} else {
					row[x] = 0xFF3A3A3Cu;
				}
			}
		}
	}
	__asm__ volatile("dsb sy" ::: "memory");
	if (dbl) {
		fFlipIdx = backIdx;
		fFlipPixels = fBufPixels[backIdx];
		fFlipPhys = fBufPhys[backIdx];
		fFlipPending = true;
		flipAndKick();
	} else {
		op2_fb_kick_panel(fMdpCtl);
	}
}

extern "C" void
op2_fb_kick_panel_external(void)
{
	if (op2_fb_instance != NULL && op2_fb_instance->fMdpCtl != NULL) {
		__asm__ volatile("dsb sy" ::: "memory");
		op2_fb_kick_panel(op2_fb_instance->fMdpCtl);
	}
}

static void op2_cpu_boost(void);
static void
op2_cpu_boost_thread(__unused void *param, __unused wait_result_t wr)
{
	IOSleep(20000);
	op2_cpu_boost();
	/* returning from a kernel thread's entry terminates it */
}

extern "C" void op2_threaddump_start(void);

/*
 * Effective CPU clock: count core cycles (PMCCNTR_EL0) across 10 ms of the
 * 19.2 MHz generic timer. Nothing in this port programs the A53 PLL, so the
 * cores run at whatever LK left them at; this tells us what that is.
 * Disable with boot-arg op2_cpumhz=0.
 */
extern "C" uint32_t op2_measure_cpu_mhz(void);
extern "C" uint32_t op2_cpu_mhz_now;
uint32_t op2_cpu_mhz_now = 0;   /* last measurement, shown on every OP2 TOP line */
extern "C" uint32_t
op2_measure_cpu_mhz(void)
{
	uint32_t enable = 1;
	PE_parse_boot_argn("op2_cpumhz", &enable, sizeof(enable));
	if (enable == 0) {
		return 0;
	}
	boolean_t istate = ml_set_interrupts_enabled(FALSE);
	uint64_t pmcr = 0;
	__asm__ volatile("mrs %0, PMCR_EL0" : "=r"(pmcr));
	__asm__ volatile("msr PMCR_EL0, %0" : : "r"(pmcr | 1ULL | (1ULL << 2)));
	__asm__ volatile("msr PMCNTENSET_EL0, %0" : : "r"(1ULL << 31));
	__asm__ volatile("isb" ::: "memory");
	uint64_t c0 = 0, c1 = 0;
	uint64_t t0 = mach_absolute_time();
	__asm__ volatile("mrs %0, PMCCNTR_EL0" : "=r"(c0));
	while (mach_absolute_time() - t0 < 192000ULL) {
		/* spin 10 ms */
	}
	uint64_t t1 = mach_absolute_time();
	__asm__ volatile("mrs %0, PMCCNTR_EL0" : "=r"(c1));
	ml_set_interrupts_enabled(istate);
	if (t1 <= t0) {
		return 0;
	}
	op2_cpu_mhz_now = (uint32_t)(((c1 - c0) * 192ULL) / ((t1 - t0) * 10ULL));
	return op2_cpu_mhz_now;
}

/*
 * A53 cluster 768 -> 1536 MHz, the way stock Linux does it:
 *   LK leaves PLL0 at 1536 MHz (L=0x50) feeding the CPUs through the /2
 *   post-divider (LF mux sel 2), with APC0 (PM8994 S8, FTS2 range0) at the
 *   NOMINAL-corner 1.0 V. 1536 MHz is fuse corner 4 (TURBO):
 *   1. vote VDD_MX (smpa2) to SUPER_TURBO via RPM (cpr vdd-mx-corner-map),
 *   2. APC0 -> 1.145 V (stock open-loop TURBO PVS voltage) via the
 *      system-cci SAW2 VCTL; must be confirmed by PMIC_STS,
 *   3. HF mux sel 3 = PLL0 undivided.
 * Every precondition is checked; any surprise aborts before step 3.
 * boot-arg op2_cpuboost=0 disables.
 */
/*
 * Thermal throttle (op2_snapshot.c op2_thermal_thread): back to the LK clock path (PLL0 /2, 768 MHz) and up again.
 * Lowering the clock at the TURBO voltage is always safe; the voltage stays where the boost put it.
 */
static volatile uint32_t *op2_boost_glb, *op2_boost_saw;
static uint32_t op2_boost_mux_fast, op2_boost_mux_slow, op2_vlevel_fast, op2_vlevel_slow;

static bool
op2_apc0_set_vlevel(uint32_t v)
{
	op2_boost_saw[0x1c / 4] = v;
	__asm__ volatile("dsb sy" ::: "memory");
	for (int i = 0; i < 500; i++) {
		if ((op2_boost_saw[0x14 / 4] & 0xff) == v) {
			return true;
		}
		IODelay(1);
	}
	return false;
}

/*
 * Thermal throttle (op2_snapshot.c op2_thermal_thread). On: clock down to the LK path (PLL0 /2, 768 MHz) FIRST, then
 * APC0 back to LK's voltage -- round fable-45 showed the A53 cores (TSENS 7..10) still climbing at idle at 768 MHz
 * with the TURBO 1.145 V left on: leakage, not load. Off: voltage up and confirmed FIRST, then the clock; if the
 * PMIC does not confirm, the clock stays down.
 */
/*
 * The two clock levels, switched without measuring (op2_measure_cpu_mhz spins 10 ms with interrupts off). Slow: the LK
 * path (PLL0 /2, 768 MHz) FIRST, then APC0 back to LK's voltage. Fast: voltage up and confirmed FIRST, then the clock;
 * if the PMIC does not confirm, the clock stays down. Called with op2_cpu_lock held. 1: at the level asked for.
 */
static IOLock *op2_cpu_lock;
static int op2_cpu_fast_now;          /* 1 once the boost ran: TURBO voltage applied */
static int op2_mux_fast_now = 1;      /* current A53 mux: 1 = 1536 MHz HF PLL0, 0 = 768 MHz LF PLL0/2 */
static int op2_cpu_thermal;           /* hard 70 C slow state (768 MHz at LK voltage) */
static int op2_cpu_gov_on;            /* the idle governor runs (boot-arg op2gov=0: off, the old always-fast) */
static volatile int op2_curve_on = 1;     /* Android-style curve above 55 C (boot-arg op2tcurve=0 for old binary cliff) */
static volatile int op2_curve_duty = 16;  /* sixteenths of each 64 ms window at 1536 MHz (16 = full fast, 0 = hard slow) */
static volatile int op2_curve_hot = 0;    /* 1 while in the sustained >=hot 768 MHz + LK voltage state */

static bool
op2_cpu_apply(int fast)
{
	if (op2_boost_glb == NULL || (fast == op2_cpu_fast_now && (!fast || op2_mux_fast_now))) {
		return op2_boost_glb != NULL || !fast;
	}
	if (!fast) {
		op2_boost_glb[0x54 / 4] = op2_boost_mux_slow;
		__asm__ volatile("dsb sy; isb" ::: "memory");
		IODelay(10);
		op2_mux_fast_now = 0;
		if (op2_vlevel_slow && !op2_apc0_set_vlevel(op2_vlevel_slow)) {
			IOLog("OP2 THERM: APC0 did not confirm vlevel 0x%x\n", op2_vlevel_slow);
		}
		op2_cpu_fast_now = 0;
		return true;
	}
	if (!op2_cpu_fast_now) {
		if (!op2_apc0_set_vlevel(op2_vlevel_fast)) {
			IOLog("OP2 THERM: APC0 did not confirm TURBO vlevel 0x%x: staying at 768 MHz\n", op2_vlevel_fast);
			return false;
		}
		IODelay(300);   /* slew up, as the boost does */
	}
	op2_boost_glb[0x54 / 4] = op2_boost_mux_fast;
	__asm__ volatile("dsb sy; isb" ::: "memory");
	IODelay(10);
	op2_mux_fast_now = 1;
	op2_cpu_fast_now = 1;
	return true;
}

/* Curve intermediate levels: switch ONLY the clock mux at the fixed TURBO voltage (no PMIC churn, so no TSENS
 * voltage-offset feedback and no 10 ms interrupt-off op2_measure_cpu_mhz). Lower clock at TURBO V is always safe.
 * Called with op2_cpu_lock held. */
static void
op2_curve_mux_set(int fast)
{
	if (op2_boost_glb == NULL || fast == op2_mux_fast_now) {
		return;
	}
	op2_boost_glb[0x54 / 4] = fast ? op2_boost_mux_fast : op2_boost_mux_slow;
	__asm__ volatile("dsb sy; isb" ::: "memory");
	op2_mux_fast_now = fast;
}

/*
 * Thermal throttle (op2_snapshot.c op2_thermal_thread): on = 768 MHz at LK's voltage, whatever the governor wants (round
 * fable-45: the A53s still climbed at idle at 768 MHz with 1.145 V left on: leakage, not load). Off = back to what the
 * governor wants (fast if it does not run).
 */
static int op2_gov_want_fast(uint64_t now);

extern "C" int op2_cpu_set_throttle(int on);
extern "C" int
op2_cpu_set_throttle(int on)
{
	if (op2_boost_glb == NULL || op2_cpu_lock == NULL) {
		op2_cpu_thermal = on;
		return 0;   /* never boosted: already at 768 MHz and LK's voltage */
	}
	IOLockLock(op2_cpu_lock);
	op2_cpu_thermal = on;
	(void)op2_cpu_apply(on ? 0 : (op2_cpu_gov_on ? op2_gov_want_fast(mach_absolute_time()) : 1));
	IOLockUnlock(op2_cpu_lock);
	return (int)op2_measure_cpu_mhz();
}

/*
 * Idle governor (boot-arg op2gov=0: off). The A53s ran at 1536 MHz and the TURBO 1.145 V all the time, idle included,
 * so they sat at the 70 C throttle point and the UI got 768 MHz most of the time. Now: 768 MHz at LK's voltage once
 * the UI has been idle (no touch, no Home press, no frame) for 2 s; 1536 MHz within one 50 ms tick of a touch or a
 * frame. The thermal throttle always wins. One line a minute: "OP2 GOV:" (time at 1536 MHz, switches).
 *
 * Frozen-UI watchdog (boot-arg op2freeze=0: off), in the same tick, armed once the CURRENT render server has drawn
 * OP2_UI_UP frames (op2_fb_pid_frames: a backboardd that crashed or was restarted starts again at 0, and its startup
 * has long gaps; round 14:55 killed one in its startup after a crash): iOS believes the display is on, no frame has come
 * for 20 s, and there were 6 or more touches since the last frame: backboardd is stuck, so it is restarted
 * (bsd/kern/op2_shell_sync.c op2_respring; launchd brings it and SpringBoard back). Once a minute at most.
 */
static volatile uint64_t op2_ui_activity_abs;      /* last touch or Home press */
static volatile uint32_t op2_ui_touches;           /* touch-downs and Home presses since boot */
extern "C" void op2_keep(const char *fmt, ...) __printflike(1, 2);

extern "C" void op2_ui_activity(int press);
extern "C" void
op2_ui_activity(int press)   /* OP2Digitizer.cpp: every touch event (press = a finger or Home going down) */
{
	op2_ui_activity_abs = mach_absolute_time();
	if (press) {
		OSIncrementAtomic((volatile SInt32 *)&op2_ui_touches);
	}
}

static int
op2_gov_want_fast(uint64_t now)
{
	uint64_t idle;
	nanoseconds_to_absolutetime(2 * NSEC_PER_SEC, &idle);
	uint64_t last = op2_ui_activity_abs > op2_fb_last_present_abs ? op2_ui_activity_abs : op2_fb_last_present_abs;
	/* fast until the UI is up (OP2_UI_UP frames: the boot's 3-5 minutes of daemons and the lock screen loading),
	 * then only while the UI is in use */
	return !op2_cpu_thermal && (op2_fb_ui_frames < OP2_UI_UP || now - last < idle);
}

static void __attribute__((noreturn))
op2_gov_thread(__unused void *param, __unused wait_result_t wr)
{
	/* iOS 15: op2_respring (bsd/kern/op2_shell_sync.c) is not ported; the watchdog only logs what it would do */
	int freeze = 1;
	PE_parse_boot_argn("op2freeze", &freeze, sizeof(freeze));
	uint64_t tick, minute, s20, s60;
	nanoseconds_to_absolutetime(50 * NSEC_PER_MSEC, &tick);
	nanoseconds_to_absolutetime(60 * NSEC_PER_SEC, &minute);
	nanoseconds_to_absolutetime(20 * NSEC_PER_SEC, &s20);
	s60 = minute;
	uint64_t winStart = mach_absolute_time(), epoch = winStart, lastNow = winStart, fastAbs = 0, lastFire = 0, seenPresent = 0;
	nanoseconds_to_absolutetime(64 * NSEC_PER_MSEC, &tick);   /* reuse tick: 64 ms curve window */
	uint64_t cycle = tick;
	uint32_t switches = 0, touchesAtPresent = op2_ui_touches;
	int prevMuxFast = 1;
	IOLog("OP2 GOV: on: curve %s (55 C full 1536 down to 69 C, 70 C 768 MHz LK V), idle 768 MHz after 2 s; freeze watchdog %s\n",
	    op2_curve_on ? "on" : "off", freeze ? "on" : "off");
	int sleep_ms = 50;
	for (;;) {
		IOSleep(sleep_ms);
		uint64_t now = mach_absolute_time();
		fastAbs += prevMuxFast ? (now - lastNow) : 0;
		lastNow = now;
		uint64_t lp0 = op2_fb_last_present_abs, act0 = op2_ui_activity_abs, idleAbs;
		nanoseconds_to_absolutetime(2 * NSEC_PER_SEC, &idleAbs);
		uint64_t lastAct = act0 > lp0 ? act0 : lp0;
		bool uiActive = !op2_cpu_thermal && (op2_fb_ui_frames < OP2_UI_UP || now - lastAct < idleAbs);
		int duty = op2_curve_duty;
		bool modulating = op2_curve_on && !op2_curve_hot && duty > 0 && duty < 16 && uiActive;
		IOLockLock(op2_cpu_lock);
		int wasMux = op2_mux_fast_now;
		if (!op2_curve_on || op2_curve_hot || duty == 0) {
			(void)op2_cpu_apply(0);
			sleep_ms = 50;
		} else if (!uiActive) {
			(void)op2_cpu_apply(0);   /* idle >2 s: full slow 768 MHz at LK voltage to keep leakage cool */
			sleep_ms = 25;
		} else if (duty == 16) {
			(void)op2_cpu_apply(1);
			sleep_ms = 50;
		} else {
			if (!op2_cpu_fast_now) {
				(void)op2_cpu_apply(1);   /* voltage back to TURBO first (curve left the 70 C low-voltage state) */
			}
			if (op2_cpu_fast_now) {
				uint64_t pos = (now - epoch) % cycle;
				uint32_t slot = (uint32_t)(pos * 16 / cycle);
				op2_curve_mux_set(slot < (uint32_t)duty ? 1 : 0);
			}
			sleep_ms = 4;
		}
		switches += (op2_mux_fast_now != wasMux);
		prevMuxFast = op2_mux_fast_now;
		IOLockUnlock(op2_cpu_lock);
		if (now - winStart >= minute) {
			IOLog("OP2 GOV: last minute at fast clock %llu%% (%u mux switches), curve duty now %d/16%s\n",
			    fastAbs * 100 / (now - winStart), switches, op2_curve_duty,
			    op2_curve_hot ? " (70 C 768 MHz state)" : "");
			winStart = now;
			fastAbs = 0;
			switches = 0;
		}
		if (!freeze) {
			continue;
		}
		uint64_t lp = op2_fb_last_present_abs;
		if (lp != seenPresent) {   /* a frame: count touches from here */
			seenPresent = lp;
			touchesAtPresent = op2_ui_touches;
		}
		uint32_t since = op2_ui_touches - touchesAtPresent;
		if (op2_fb_pid_frames >= OP2_UI_UP && !op2_fb_ios_off && now - lp > s20 && since >= 6 &&
		    (lastFire == 0 || now - lastFire > s60)) {
			char why[120];
			lastFire = now;
			strlcpy(why, "no restart on iOS 15 (op2_respring not ported)", sizeof(why));
			IOLog("OP2 FREEZE: no frame for 20 s with the display on and %u touches since: %s\n", since, why);
			op2_keep("OP2 FREEZE: no frame for 20 s with the display on and %u touches since: %s", since, why);
			touchesAtPresent = op2_ui_touches;
		}
	}
}

static void
op2_gov_start(void)
{
	int on = 1;
	PE_parse_boot_argn("op2gov", &on, sizeof(on));
	uint32_t tcurve = 1;
	PE_parse_boot_argn("op2tcurve", &tcurve, sizeof(tcurve));
	op2_curve_on = tcurve != 0;
	if ((!on && !op2_curve_on) || op2_cpu_lock == NULL) {
		IOLog("OP2 GOV: off (op2gov=0): 1536 MHz unless too hot, as before\n");
		return;
	}
	op2_cpu_gov_on = 1;
	thread_t th;
	if (kernel_thread_start(op2_gov_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	} else {
		op2_cpu_gov_on = 0;
	}
}

static void op2_gov_start(void);

extern "C" uint32_t op2_measure_cpu_mhz(void);
extern "C" bool op2_spmi_read(uint8_t sid, uint16_t addr, uint8_t *buf, uint32_t len);   /* OP2Battery.cpp */

/*
 * The small cores' supply at 768 MHz (2026-12-16, heat). LK leaves it at 1.000 V (read: PM8994 S8, 0xB8). Android's limits
 * for 768 MHz are 0.825 to 1.000 V (msm8994-regulator.dtsi, corner 7), and this chip's own factory start value for the
 * speeds up to 768 MHz is 0.895 V (TWRP's dmesg, cpr_pvs_init), from where Android goes lower by measuring. We cannot
 * measure, so nothing under 0.890 V is taken. op2apc=<mV>, 890 to 1000; 0 (default) = leave LK's. Only with the boost off
 * and the clock where LK left it. Steps of 10 mV, each confirmed by the PMIC arbiter; the result is read back over SPMI.
 */
static void
op2_apc0_lower(void)
{
	uint32_t want = 0;
	PE_parse_boot_argn("op2apc", &want, sizeof(want));
	if (want == 0) {
		return;
	}
	if (want < 890 || want > 1000) {
		IOLog("OP2 VOLT: op2apc=%u ignored (890 to 1000 mV)\n", want);
		return;
	}
	volatile uint32_t *pll = (volatile uint32_t *)ml_io_map(0xf9015000, 0x1000);
	volatile uint32_t *glb = (volatile uint32_t *)ml_io_map(0xf900d000, 0x1000);
	volatile uint32_t *saw = (volatile uint32_t *)ml_io_map(0xf9065000, 0x1000);
	uint8_t v[2] = { 0 };
	if (pll == NULL || glb == NULL || saw == NULL || !op2_spmi_read(1, 0x2940, v, 2)) {
		IOLog("OP2 VOLT: not lowered: no mapping, or S8 not readable\n");
		return;
	}
	uint32_t mux = glb[0x54 / 4];
	if (pll[0x04 / 4] != 0x50 || !(pll[0x10 / 4] & 0x8u) || ((mux >> 3) & 3) != 0 || ((mux >> 1) & 3) != 2 ||
	    (glb[0x84 / 4] | glb[0x88 / 4] | glb[0x8c / 4] | glb[0x90 / 4]) != 0 || !((saw[0x04 / 4] >> 2) & 1) ||
	    (saw[0xfd0 / 4] >> 28) != 3 || v[0] != 0 || v[1] != 0xb8) {
		IOLog("OP2 VOLT: not lowered: clocks or voltage not as LK leaves them (L %x mux %x S8 %02x %02x)\n",
		    pll[0x04 / 4], mux, v[0], v[1]);
		return;
	}
	const uint32_t to = (want - 80 + 4) / 5;   /* 80 mV + 5 mV a step, rounded up */
	if (saw[0x08 / 4] == 0) {
		saw[0x08 / 4] = 0x01;                 /* as op2_cpu_boost: SAW2_CFG per the device tree */
	}
	saw[0x18 / 4] = 1;                        /* RST: state machine to idle */
	__asm__ volatile("dsb sy" ::: "memory");
	uint32_t now = v[1];
	bool ok = true;
	while (ok && now > to) {
		uint32_t next = now - 2 < to ? to : now - 2;
		saw[0x1c / 4] = next;
		__asm__ volatile("dsb sy" ::: "memory");
		ok = false;
		for (int i = 0; i < 50 && !ok; i++) {
			IODelay(20);
			ok = (saw[0x14 / 4] & 0xff) == next;
		}
		if (ok) {
			now = next;
		}
		IOSleep(5);
	}
	uint8_t r[2] = { 0 };
	bool rd = op2_spmi_read(1, 0x2940, r, 2);
	if (!ok || !rd || r[1] != to) {               /* back to LK's, whatever happened */
		saw[0x1c / 4] = v[1];
		__asm__ volatile("dsb sy" ::: "memory");
	}
	IOLog("OP2 VOLT: small cores %u -> %u mV: %s (confirmed to %02x, S8 reads %02x)\n", 80 + 5 * (uint32_t)v[1],
	    80 + 5 * to, ok && rd && r[1] == to ? "done" : "FAILED, back to LK's", now, r[1]);
}

static void
op2_cpu_boost(void)
{
	/*
	 * iOS 15 (2026-12-05, user: "the clocks as in the android when cpu was doing work"): main's boost and idle governor,
	 * on now that the thermal thread (op2_threaddump_start, end of this file) is ported: 1536 MHz at the stock TURBO
	 * voltage while the UI is busy, LK's 768 MHz and voltage after 2 s idle and whenever the hottest TSENS sensor is at
	 * 70 C or more. Boot-arg op2_cpuboost=0: LK's clock throughout, as before.
	 */
	extern int op2_therm_running;
	if (!op2_therm_running) {
		IOLog("OP2 BOOST: off: the thermal thread is not running (op2_therm=0 or TSENS not mapped)\n");
		return;
	}
	uint32_t en = 1;
	PE_parse_boot_argn("op2_cpuboost", &en, sizeof(en));
	if (en == 0) {
		IOLog("OP2 BOOST: disabled by boot-arg\n");
		op2_apc0_lower();
		return;
	}
	volatile uint32_t *pll = (volatile uint32_t *)ml_io_map(0xf9015000, 0x1000);
	volatile uint32_t *glb = (volatile uint32_t *)ml_io_map(0xf900d000, 0x1000);
	volatile uint32_t *saw = (volatile uint32_t *)ml_io_map(0xf9065000, 0x1000);
	if (pll == NULL || glb == NULL || saw == NULL) {
		IOLog("OP2 BOOST: abort: map failed\n");
		return;
	}
	uint32_t mode = pll[0x00 / 4], l = pll[0x04 / 4], user = pll[0x10 / 4];
	uint32_t mux = glb[0x54 / 4];
	uint32_t acc0 = glb[0x84 / 4], acc1 = glb[0x88 / 4], acc2 = glb[0x8c / 4], acc3 = glb[0x90 / 4];
	uint32_t sawid = saw[0x04 / 4], sawver = saw[0xfd0 / 4];
	IOLog("OP2 BOOST: pre: PLL0 MODE=%08x L=%08x USER=%08x MUX=%08x ACC=%x/%x/%x/%x SAW ID=%08x VER=%08x\n",
	    mode, l, user, mux, acc0, acc1, acc2, acc3, sawid, sawver);
	if (!(mode & 0x80000000u) || l != 0x50 || !(user & 0x8u) ||
	    ((mux >> 3) & 3) != 0 || ((mux >> 1) & 3) != 2) {
		IOLog("OP2 BOOST: abort: clock tree not in the expected LK state\n");
		return;
	}
	if ((acc0 | acc1 | acc2 | acc3) != 0) {
		IOLog("OP2 BOOST: abort: mem-acc not at nominal/turbo setting\n");
		return;
	}
	if (!((sawid >> 2) & 1) || (sawver >> 28) != 3) {
		IOLog("OP2 BOOST: abort: SAW2 has no PMIC arbiter / unknown version\n");
		return;
	}

	/* 1. VDD_MX up first (RPM wire value = corner - 1; SUPER_TURBO = 7). */
	if (!op2_rpm_set_corner(OP2_RPM_RSC_SMPA, 2, 6)) {
		IOLog("OP2 BOOST: abort: RPM did not ack VDD_MX super-turbo vote\n");
		return;
	}

	/*
	 * 2. APC0 voltage: 80 mV + 5 mV a step. CORRECTED 2026-12-16: this took the steps to start at 0 V, so 0xE5, meant as
	 * 1.145 V, was really 1.225 V, over the stock 1.18 V ceiling (boots with the boost on, until 2026-12-09). Read in
	 * TWRP next to Linux's own values: S8 (APC0) 0xCA = 1.090 V, S11 0xB4 = 0.980 V.
	 */
	const uint32_t vlevel = (1145000 - 80000) / 5000;   /* 0xD5 = 1.145 V */
	uint32_t vlevel_lk = saw[0x14 / 4] & 0xff;   /* what LK left (NOMINAL, ~1.0 V): the throttle returns to it */
	if (saw[0x08 / 4] == 0) {
		saw[0x08 / 4] = 0x01;                 /* SAW2_CFG per DT (qcom,saw2-cfg) */
	}
	saw[0x18 / 4] = 1;                        /* RST: state machine to idle */
	__asm__ volatile("dsb sy" ::: "memory");
	saw[0x1c / 4] = vlevel;                   /* VCTL, port 0 */
	__asm__ volatile("dsb sy" ::: "memory");
	uint32_t sts = 0, waited = 0;
	for (waited = 0; waited < 500; waited++) {
		sts = saw[0x14 / 4];
		if ((sts & 0xff) == vlevel) {
			break;
		}
		IODelay(1);
	}
	if ((sts & 0xff) != vlevel) {
		IOLog("OP2 BOOST: abort: PMIC_STS=%08x never confirmed vlevel 0x%x; clock unchanged\n",
		    sts, vlevel);
		return;
	}
	IODelay(300);                             /* slew 1.0 -> 1.145 V at ~2.4 mV/us, with margin */

	/* 3. HF mux -> PLL0 full rate. */
	uint32_t newmux = (mux & ~(3u << 3)) | (3u << 3);
	glb[0x54 / 4] = newmux;
	op2_boost_glb = glb;
	op2_boost_saw = saw;
	op2_boost_mux_fast = newmux;
	op2_boost_mux_slow = mux;
	op2_vlevel_fast = vlevel;
	/* PMIC_STS reads 0 before the first VCTL write (round fable-46): then LK's documented NOMINAL 1.0 V (0xB8),
	 * the stock voltage LK itself runs 768 MHz at */
	op2_vlevel_slow = (vlevel_lk >= 0xa4 && vlevel_lk < vlevel) ? vlevel_lk : (1000000 - 80000) / 5000;
	IOLog("OP2 BOOST: throttle returns to vlevel 0x%x (LK's)\n", op2_vlevel_slow);
	op2_cpu_lock = IOLockAlloc();
	op2_cpu_fast_now = 1;
	extern int op2_temp_throttled;   /* op2_snapshot.c: already too hot when the boost ran -> back down at once */
	if (op2_temp_throttled) {
		IOLog("OP2 BOOST: thermal throttle active: back to 768 MHz\n");
		op2_cpu_set_throttle(1);
	}
	__asm__ volatile("dsb sy; isb" ::: "memory");
	IODelay(10);
	uint32_t mhz = op2_measure_cpu_mhz();
	IOLog("OP2 BOOST: done: APC0 vlevel 0x%x (PMIC_STS %08x after %uus), MUX %08x -> %08x, cpu now ~%u MHz\n",
	    vlevel, sts, waited, mux, glb[0x54 / 4], mhz);
	op2_gov_start();
}

/*
 * Tear check (boot-arg op2te=0: off). The JDI JD35695 is a command-mode panel: it refreshes the glass from its own
 * memory at 60 Hz on its own clock, and a DSI transfer started at a random moment crosses its read position, so
 * every new frame showed a tear: the old and new frame split by a band at a different height each time (user,
 * 2026-11-29). LK left the ping-pong's tear check off (PP0 TEAR=0). The phone's device tree has it on:
 * qcom,mdss-dsi-te-check-enable + te-using-te-pin, TE on GPIO 10 function 1 (pmx_mdss_te), and the panel's on
 * commands send set_tear_on (DCS 0x35 00). Programmed as Linux mdss_mdp_cmd_tearcheck_cfg does: the vsync counter
 * runs from the 19.2 MHz vsync clock at 165 clocks a line (1932 total lines x 60 Hz), is reset to 1920 by each TE
 * pulse, and a transfer starts at line 1920 (the panel's blanking). Checked before it is kept: over 70 ms the line
 * counter must restart 3 to 6 times (TE at ~60 Hz); otherwise the tear check is switched off again (a dead TE would
 * stall every transfer) and everything stays as before.
 */
static void
op2_fb_te_setup(volatile uint32_t *pp, volatile uint32_t *mmcc)
{
	int on = 1;
	PE_parse_boot_argn("op2te", &on, sizeof(on));
	if (!on || pp == NULL) {
		IOLog("OP2 FB TE: off (%s)\n", pp == NULL ? "ping-pong not mapped" : "op2te=0");
		return;
	}
	volatile uint32_t *tlmm = (volatile uint32_t *)ml_io_map(0xfd510000, 0x4000);
	if (tlmm == NULL) {
		IOLog("OP2 FB TE: off (TLMM not mapped)\n");
		return;
	}
	uint32_t cfg10 = tlmm[(0x1000 + 10 * 0x10) / 4];
	uint32_t want10 = (cfg10 & ~0x3ffu) | (1u << 2) | 0x1u;   /* function 1 (mdp_vsync), 2 mA, pull-down, input */
	tlmm[(0x1000 + 10 * 0x10) / 4] = want10;
	uint32_t vclk = 0;
	if (mmcc != NULL) {
		vclk = mmcc[0x2328 / 4];   /* MMSS_MDSS_VSYNC_CBCR */
		if (vclk & 0x80000000u) {
			mmcc[0x2328 / 4] = vclk | 1u;
			IODelay(50);
		}
	}
	const uint32_t yres = 1920, vtotal = 1920 + 7 + 3 + 2, vclks_line = 19200000u / (vtotal * 60u);
	__asm__ volatile("dsb sy" ::: "memory");
	pp[0x04 / 4] = (1u << 19) | (1u << 20) | vclks_line;   /* SYNC_CONFIG_VSYNC: counter on, vsync in from the TE pin */
	pp[0x08 / 4] = 0xfff0;                                 /* SYNC_CONFIG_HEIGHT */
	pp[0x10 / 4] = yres;                                   /* VSYNC_INIT_VAL */
	pp[0x20 / 4] = yres + 1;                               /* RD_PTR_IRQ */
	pp[0x1c / 4] = yres;                                   /* START_POS */
	pp[0x18 / 4] = (4u << 16) | 4u;                        /* SYNC_THRESH: continue 4, start 4 */
	pp[0x0c / 4] = yres + 4 + 1;                           /* SYNC_WRCOUNT */
	__asm__ volatile("dsb sy" ::: "memory");
	pp[0x00 / 4] = 1;                                      /* TEAR_CHECK_EN */
	__asm__ volatile("dsb sy" ::: "memory");
	/* The TE pin itself: edges seen in 50 ms of 20 us samples (a pulse each ~16.7 ms) */
	uint32_t edges = 0, highs = 0, pin = tlmm[(0x1004 + 10 * 0x10) / 4] & 1;
	for (int i = 0; i < 2500; i++) {
		IODelay(20);
		uint32_t v = tlmm[(0x1004 + 10 * 0x10) / 4] & 1;
		highs += v;
		edges += (v != pin);
		pin = v;
	}
	/* The line counter: Linux reads the panel's line from INT_COUNT_VAL (+0x14); +0x2c read 0 throughout (round 12:58) */
	uint32_t prev14 = pp[0x14 / 4] & 0xffff, prev2c = pp[0x2c / 4] & 0xffff, r14 = 0, r2c = 0, lo = 0xffff, hi = 0;
	uint32_t moved14 = 0;
	for (int i = 0; i < 70; i++) {
		IODelay(1000);
		uint32_t v = pp[0x14 / 4] & 0xffff, w = pp[0x2c / 4] & 0xffff;
		r14 += (v < prev14);
		r2c += (w < prev2c);
		moved14 += (v != prev14);
		lo = v < lo ? v : lo;
		hi = v > hi ? v : hi;
		prev14 = v;
		prev2c = w;
	}
	IOLog("OP2 FB TE: read back EN %x VSYNC %08x HEIGHT %x WRCOUNT %x INIT %x THRESH %08x START %x RDPTR %x; TE pin: "
	    "%u edges, high %u of 2500 samples in 50 ms; INT_COUNT restarted %u (moved %u) lines %u..%u, LINE_COUNT restarted %u\n",
	    pp[0x00 / 4], pp[0x04 / 4], pp[0x08 / 4], pp[0x0c / 4], pp[0x10 / 4], pp[0x18 / 4], pp[0x1c / 4], pp[0x20 / 4],
	    edges, highs, r14, moved14, lo, hi, r2c);
	uint32_t restarts = r14 > r2c ? r14 : r2c;
	bool ok = restarts >= 3 && restarts <= 6;
	IOLog("OP2 FB TE: GPIO10 cfg 0x%x -> 0x%x, vsync clk 0x%08x -> 0x%08x, %u clocks a line: %s\n", cfg10,
	    tlmm[(0x1000 + 10 * 0x10) / 4], vclk, mmcc ? mmcc[0x2328 / 4] : 0, vclks_line,
	    ok ? (op2_fb_k60_on_arg() ? "TE at ~60 Hz, tear check ON, kicks timed to TE (op2kick60, see KICK60 lines)" :
	    "TE at ~60 Hz, tear check ON, kicks 33.4 ms apart") : "no usable TE, tear check OFF again (as before)");
	if (!ok) {
		pp[0x00 / 4] = 0;
		__asm__ volatile("dsb sy" ::: "memory");
		return;
	}
	op2_fb_te_on = true;
	op2_fb_kick_ticks = 641280ULL;   /* 33.4 ms */
}

/*
 * Backlight (2026-12-04, user's go-ahead): the panel stayed at the bootloader's level (very bright; a TWRP setting does
 * not survive the bootloader). PMI8994 WLED on SPMI slave 3 (device tree qcom,leds@d800: ctrl 0xd800, sink 0xd900,
 * strings 0 and 1). Per Linux qpnp-wled: string n's 12-bit brightness at sink + 0x40 + 0x10 n (LSB) / + 0x41 (MSB,
 * 4 bits); takes effect after the sync register (sink + 0x47) is written 0x0F then 0x00. Only the brightness level is
 * written; boot-arg op2bl=N (0..4095); without it the level is only read and logged. SPMI channel 0 as main's
 * OP2Battery (arbiter core 0xFC4CF000 + 0x800). Every command sequence runs under op2_spmi_lock() (OP2Battery.cpp),
 * the fuel gauge's lock, so the two drivers never interleave commands on the channel (2026-12-14).
 *
 * WRONG REGISTERS (found 2026-12-14, not yet checked on the phone): PMI8994's WLED is a WLED4 (Linux qcom-wled.c:
 * qcom,pmi8994-wled -> version 4). Its sink registers per string n: MOD_EN 0x50 + 0x10 n, SYNC_DLY 0x51 + 0x10 n,
 * FULL_SCALE_CURR 0x52 + 0x10 n, BRIGHT LSB/MSB 0x57/0x58 + 0x10 n; SYNC 0x47. The 0x40 + n offsets are WLED3's
 * (PM8941). The "string1 1152" read at every boot is 0x480: sink+0x50 = 0x80 (MOD_EN, enabled) and sink+0x51 = 4
 * (SYNC_DLY: the device tree's qcom,sync-dly-us = 800 / 200). So op2bl=N writes string 0's modulator-enable and sync
 * delay, not a brightness: a level whose low byte has bit 7 clear would switch string 0's modulator off. Kept as it
 * was (op2_bl_write_legacy_locked) for comparison only; do not use op2bl. The iOS path below never writes those, and
 * writes the WLED4 brightness registers only with op2blios=2 (new register writes: the user's OK first).
 */
extern "C" void op2_spmi_lock(void);     /* OP2Battery.cpp: one mutex for SPMI channel 0 */
extern "C" void op2_spmi_unlock(void);

static volatile uint32_t *op2_bl_spmi;
static const uint8_t op2_bl_sid = 3;
static const uint16_t op2_bl_sink = 0xd900;
static uint32_t op2_bl_boot_level;      /* WLED4 BRIGHT level read at start (op2_bl_wled4_check) */
static bool op2_bl_boot_known;

/* One single-byte command; the caller holds op2_spmi_lock(). */
static bool
op2_bl_spmi_cmd(uint32_t op, uint8_t sid, uint16_t addr, uint8_t *val)
{
	volatile uint32_t *ch = (volatile uint32_t *)((uintptr_t)op2_bl_spmi + 0x800);
	if (op == 0) {
		ch[0x10 / 4] = *val;   /* WDATA0 */
	}
	ch[0x00 / 4] = (op << 27) | (((uint32_t)sid & 0xF) << 20) | (((uint32_t)addr & 0xFFFF) << 4);   /* 1 byte */
	for (uint32_t t = 0; t < 10000; t++) {
		uint32_t st = ch[0x08 / 4];
		if (st & 1) {
			if (st & 0xe) {
				return false;
			}
			if (op == 1) {
				*val = (uint8_t)ch[0x18 / 4];
			}
			return true;
		}
		IODelay(1);
	}
	return false;
}

/* op2bl's writes of 2026-12-04, unchanged (see WRONG REGISTERS above). Caller holds op2_spmi_lock(). */
static bool
op2_bl_write_legacy_locked(uint32_t level)
{
	if (level > 4095) {
		level = 4095;
	}
	const uint16_t sink = op2_bl_sink;
	uint8_t lo = (uint8_t)(level & 0xff), hi = (uint8_t)((level >> 8) & 0x0f), syn = 0x0f, zero = 0;
	return op2_bl_spmi_cmd(0, op2_bl_sid, sink + 0x40, &lo) && op2_bl_spmi_cmd(0, op2_bl_sid, sink + 0x41, &hi) &&
	       op2_bl_spmi_cmd(0, op2_bl_sid, sink + 0x50, &lo) && op2_bl_spmi_cmd(0, op2_bl_sid, sink + 0x51, &hi) &&
	       op2_bl_spmi_cmd(0, op2_bl_sid, sink + 0x47, &syn) && op2_bl_spmi_cmd(0, op2_bl_sid, sink + 0x47, &zero);
}

/* WLED4 brightness (0..4095) of strings 0 and 1 (qcom,led-strings-list = [00 01]): sink + 0x57/0x58 and + 0x67/0x68,
 * then the sync toggle at sink + 0x47 (0x0F, 0x00, as op2bl and qpnp-wled do). Only with op2blios=2. Caller holds
 * op2_spmi_lock(). */
static bool
op2_bl_write_wled4_locked(uint32_t level)
{
	if (level > 4095) {
		level = 4095;
	}
	const uint16_t sink = op2_bl_sink;
	uint8_t lo = (uint8_t)(level & 0xff), hi = (uint8_t)((level >> 8) & 0x0f), syn = 0x0f, zero = 0;
	return op2_bl_spmi_cmd(0, op2_bl_sid, sink + 0x57, &lo) && op2_bl_spmi_cmd(0, op2_bl_sid, sink + 0x58, &hi) &&
	       op2_bl_spmi_cmd(0, op2_bl_sid, sink + 0x67, &lo) && op2_bl_spmi_cmd(0, op2_bl_sid, sink + 0x68, &hi) &&
	       op2_bl_spmi_cmd(0, op2_bl_sid, sink + 0x47, &syn) && op2_bl_spmi_cmd(0, op2_bl_sid, sink + 0x47, &zero);
}

/* Reads (no writes) of the WLED4 sink registers, so a boot log shows whether the layout above is right: expected
 * MOD_EN 0x80, SYNC_DLY 4 (800 us), FS_CURR 8 (20 mA in 2.5 mA steps, qcom,fs-curr-ua = 20000) for both strings, and
 * the bootloader's level in BRIGHT. Returns the larger BRIGHT level (0..4095), or -1 when a read failed. */
static int
op2_bl_wled4_check(void)
{
	static const uint8_t kRegs[] = { 0x46, 0x47, 0x50, 0x51, 0x52, 0x57, 0x58, 0x60, 0x61, 0x62, 0x67, 0x68 };
	uint8_t v[sizeof(kRegs)] = { 0 };
	bool ok = true;
	op2_spmi_lock();
	for (unsigned i = 0; i < sizeof(kRegs); i++) {
		ok = op2_bl_spmi_cmd(1, op2_bl_sid, (uint16_t)(op2_bl_sink + kRegs[i]), &v[i]) && ok;
	}
	op2_spmi_unlock();
	uint32_t b0 = ((v[6] & 0xf) << 8) | v[5], b1 = ((v[11] & 0xf) << 8) | v[10];
	IOLog("OP2 BL: WLED4 check%s: CURR_SINK 0x%02x SYNC 0x%02x | str0 MOD_EN 0x%02x SYNC_DLY %u FS_CURR %u BRIGHT %u | "
	    "str1 MOD_EN 0x%02x SYNC_DLY %u FS_CURR %u BRIGHT %u\n", ok ? "" : " (SPMI read failed)", v[0], v[1], v[2],
	    v[3], v[4], b0, v[7], v[8], v[9], b1);
	if (!ok) {
		return -1;
	}
	return (int)(b0 > b1 ? b0 : b1);
}

static void
op2_backlight_setup(void)
{
	op2_bl_spmi = (volatile uint32_t *)ml_io_map(0xFC4CF000, 0x1000);
	if (op2_bl_spmi == NULL) {
		IOLog("OP2 BL: SPMI not mapped\n");
		return;
	}
	const uint8_t sid = op2_bl_sid;
	const uint16_t sink = op2_bl_sink;
	uint8_t lo0 = 0, hi0 = 0, lo1 = 0, hi1 = 0;
	op2_spmi_lock();
	bool r = op2_bl_spmi_cmd(1, sid, sink + 0x40, &lo0) && op2_bl_spmi_cmd(1, sid, sink + 0x41, &hi0) &&
	    op2_bl_spmi_cmd(1, sid, sink + 0x50, &lo1) && op2_bl_spmi_cmd(1, sid, sink + 0x51, &hi1);
	op2_spmi_unlock();
	uint32_t s0 = ((hi0 & 0xf) << 8) | lo0, s1 = ((hi1 & 0xf) << 8) | lo1;
	IOLog("OP2 BL: WLED brightness now string0 %u string1 %u (of 4095)%s\n", s0, s1, r ? "" : " (SPMI read failed)");
	int b = op2_bl_wled4_check();
	if (b > 0) {
		op2_bl_boot_level = (uint32_t)b;
		op2_bl_boot_known = true;
	}
	uint32_t want = 0;
	if (!r || !PE_parse_boot_argn("op2bl", &want, sizeof(want))) {
		return;
	}
	if (want > 4095) {
		want = 4095;
	}
	uint8_t c0 = 0, c1 = 0;
	IOLog("OP2 BL: op2bl writes the WLED3 offsets (string 0's MOD_EN/SYNC_DLY on this WLED4), see the source\n");
	op2_spmi_lock();
	bool w = op2_bl_write_legacy_locked(want);
	op2_bl_spmi_cmd(1, sid, sink + 0x40, &c0);
	op2_bl_spmi_cmd(1, sid, sink + 0x41, &c1);
	op2_spmi_unlock();
	IOLog("OP2 BL: set %u (op2bl): %s, string0 reads %u\n", want, w ? "ok" : "SPMI write failed", ((c1 & 0xf) << 8) | c0);
}

/*
 * iOS's brightness slider -> WLED (2026-12-14). How iOS 15.6 sets the panel's brightness (CoreBrightness in backboardd,
 * read from the 19G71 shared cache):
 *  - -[CBDisplayContaineriOS findBacklight] (0x1c7ab0e00) and -[BLControl findBacklight] (0x1c7a98d50) look for a
 *    service matching {IOPropertyMatch: {backlight-control: true}} (the IOK trace of iOS 12 showed backboardd asking
 *    for exactly this and finding nothing). -[CBDisplayContaineriOS setupInternalModules] (0x1c7ab3d78) builds the
 *    built-in display module only when IOObjectConformsTo(service, "AppleARMBacklight").
 *  - _DisplayCreateWithID (0x1c7aba914) reads the service's "IODisplayParameters" -> "brightness" -> {min, max,
 *    value} (SInt32) and "new-backlight-architecture". Without the latter (kCFBooleanTrue) the display uses the
 *    legacy path; "value" == 0 starts it with a brightness factor of 0, so value is never published as 0.
 *  - Legacy path, __DisplaySetPhysicalBrightnessLegacyOnThread (0x1c7acd8d0): brightness b (0..1, times the display
 *    factor, which is 0 while iOS has the display off) -> value = ceil(b * (max - min)) + min, then
 *    IORegistryEntrySetCFProperties(service, {"brightness": value, "FadePeriod": seconds * 65536,
 *    "backlight-level": ...}) (call at 0x1c7acdcfc), unless value equals the last one.
 *  - The new architecture (not offered here) sets nits on the backlight driver (_SetBLDriverNitsValue) and
 *    "IOMFBBrightnessLevel" on the IOMobileFramebuffer (_SetIOMFBBrightness 0x1c7a3ff50).
 * So: an AppleARMBacklight service under AppleCLCD with backlight-control and IODisplayParameters brightness
 * {min 0, max 4095, value}, and setProperties mapping value linearly to the WLED level between a floor and a ceiling
 * (boot-args op2blmin, default 200, never below 32: iOS alone must not make the screen black, only the Power key does;
 * op2blmax, default 4095). FadePeriod is ignored (the level changes at once).
 * Boot-arg op2blios: 0 = no service (as before); 1 = service published, iOS's values logged and mapped, the WLED NOT
 * written; 2 (default) = also write the WLED4 brightness registers (op2_bl_write_wled4_locked; the panel visibly
 * follows the slider, user-confirmed 2026-12-15). The first 16 changes are logged ("OP2 BL: iOS ..."), then every 100th.
 */
#define OP2_BL_IOS_MAX 4095u

/* The Power key turned the screen off: WLED at 0, the level to come back to stays in fLevel (see op2_screen_off) */
static volatile bool op2_bl_dark;

class AppleARMBacklight : public IOService {
	OSDeclareDefaultStructors(AppleARMBacklight);

public:
	uint32_t fFloor, fCeil;   /* WLED levels for iOS value 0 and OP2_BL_IOS_MAX */
	uint32_t fValue;          /* last iOS value */
	uint32_t fLevel;          /* last WLED level written (or found at start) */
	uint32_t fSets;           /* setProperties calls with a brightness */
	uint32_t fOther;          /* calls without one (logged, 8 max) */
	bool     fWrite;          /* op2blios=2: write the WLED4 brightness registers */

	bool op2Setup(void);
	void publishValue(uint32_t value);
	uint32_t levelFor(uint32_t value) const;
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleARMBacklight, IOService);

uint32_t
AppleARMBacklight::levelFor(uint32_t value) const
{
	if (value > OP2_BL_IOS_MAX) {
		value = OP2_BL_IOS_MAX;
	}
	return fFloor + (uint32_t)(((uint64_t)value * (fCeil - fFloor) + OP2_BL_IOS_MAX / 2) / OP2_BL_IOS_MAX);
}

void
AppleARMBacklight::publishValue(uint32_t value)
{
	static const struct { const char *key; uint32_t v; } kKeys[3] = { { "min", 0 }, { "max", OP2_BL_IOS_MAX }, { "value", 0 } };
	OSDictionary *params = OSDictionary::withCapacity(1);
	OSDictionary *bright = OSDictionary::withCapacity(3);
	for (unsigned i = 0; bright != NULL && i < 3; i++) {
		OSNumber *n = OSNumber::withNumber(i == 2 ? value : kKeys[i].v, 32);
		if (n != NULL) {
			bright->setObject(kKeys[i].key, n);
		}
		OSSafeReleaseNULL(n);
	}
	if (params != NULL && bright != NULL) {
		params->setObject("brightness", bright);
		setProperty("IODisplayParameters", params);
	}
	OSSafeReleaseNULL(bright);
	OSSafeReleaseNULL(params);
}

bool
AppleARMBacklight::op2Setup(void)
{
	uint32_t lo = 200, hi = 4095;
	PE_parse_boot_argn("op2blmin", &lo, sizeof(lo));
	PE_parse_boot_argn("op2blmax", &hi, sizeof(hi));
	if (lo < 32) {
		lo = 32;   /* never dark */
	}
	if (lo > 4095 - 64) {
		lo = 4095 - 64;
	}
	if (hi > 4095) {
		hi = 4095;
	}
	if (hi < lo + 64) {
		hi = lo + 64;
	}
	fFloor = lo;
	fCeil = hi;
	fSets = 0;
	fOther = 0;
	/* The WLED4 level read at start, as an iOS value; never 0 (see above) */
	fLevel = op2_bl_boot_known ? op2_bl_boot_level : (fFloor + fCeil) / 2;
	uint32_t v = fLevel <= fFloor ? 1 :
	    (uint32_t)(((uint64_t)(fLevel - fFloor) * OP2_BL_IOS_MAX + (fCeil - fFloor) / 2) / (fCeil - fFloor));
	if (v < 1) {
		v = 1;
	}
	if (v > OP2_BL_IOS_MAX) {
		v = OP2_BL_IOS_MAX;
	}
	fValue = v;
	setName("backlight");
	setProperty("backlight-control", true);
	publishValue(v);
	IOLog("OP2 BL: iOS brightness service AppleARMBacklight up: value %u of %u, WLED %u..%u (now %u%s), %s\n", v,
	    OP2_BL_IOS_MAX, fFloor, fCeil, fLevel, op2_bl_boot_known ? "" : ", not read", fWrite ?
	    "writes WLED4 brightness (op2blios=2)" : "log only (op2blios=2 writes)");
	return true;
}

IOReturn
AppleARMBacklight::setProperties(OSObject *properties)
{
	OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
	if (dict == NULL) {
		return kIOReturnBadArgument;
	}
	char who[24] = { 0 };
	proc_selfname(who, sizeof(who));
	OSNumber *b = OSDynamicCast(OSNumber, dict->getObject("brightness"));
	if (b == NULL) {
		/* Not the legacy brightness call: name the keys, so a later round can see what else iOS sends */
		if (fOther < 8) {
			fOther++;
			char keys[160] = { 0 };
			OSCollectionIterator *it = OSCollectionIterator::withCollection(dict);
			if (it != NULL) {
				OSSymbol *k;
				while ((k = OSDynamicCast(OSSymbol, it->getNextObject())) != NULL) {
					strlcat(keys, k->getCStringNoCopy(), sizeof(keys));
					strlcat(keys, " ", sizeof(keys));
				}
				it->release();
			}
			IOLog("OP2 BL: iOS %s set keys without brightness: %s(ignored)\n", who, keys);
		}
		return kIOReturnSuccess;
	}
	int64_t raw = (int64_t)(int32_t)b->unsigned32BitValue();
	uint32_t value = raw < 0 ? 0 : (raw > (int64_t)OP2_BL_IOS_MAX ? OP2_BL_IOS_MAX : (uint32_t)raw);
	uint32_t level = levelFor(value);
	OSNumber *fade = OSDynamicCast(OSNumber, dict->getObject("FadePeriod"));
	OSNumber *bll = OSDynamicCast(OSNumber, dict->getObject("backlight-level"));

	bool ok = true, wrote = false;
	op2_spmi_lock();
	uint32_t prev = fLevel;
	if (op2_bl_dark) {
		fLevel = level;   /* kept for the wake */
	} else if (fWrite && level != fLevel && op2_bl_spmi != NULL) {
		ok = op2_bl_write_wled4_locked(level);
		wrote = true;
		if (ok) {
			fLevel = level;
		}
	}
	fValue = value;
	uint32_t n = ++fSets;
	op2_spmi_unlock();
	publishValue(value < 1 ? 1 : value);

	if (n <= 16 || (n % 100) == 0) {
		IOLog("OP2 BL: iOS %s #%u brightness %lld of %u (fade %u/65536 s, level %d) -> WLED %u%s (was %u)%s\n",
		    who, n, raw, OP2_BL_IOS_MAX, fade != NULL ? fade->unsigned32BitValue() : 0,
		    bll != NULL ? (int)(int32_t)bll->unsigned32BitValue() : -1, level,
		    !fWrite ? " (not written, op2blios=1)" : (!wrote ? " unchanged" : (ok ? "" : " SPMI WRITE FAILED")), prev,
		    n == 16 ? "; from now on every 100th change" : "");
	}
	return ok ? kIOReturnSuccess : kIOReturnIOError;
}

/*
 * The screen really off (2026-12-15). Until now a display-sleep request was always answered with a wake, because nothing
 * was known to bring a dark screen back; the Power key works (OP2Buttons.cpp op2_keys). So when iOS asks for display sleep
 * within 5 s of a Power press that began with the display on, the WLED goes to 0 and no wake is sent. iOS asking for the
 * display again (Power, Home, a touch: tap-to-wake) brings the light back 50 ms after its first new frame, at the latest
 * after 400 ms. A Power press on a dark screen that iOS does not answer within 2 s brings it back as well. The WLED
 * registers are those of the brightness slider. Only with op2blios=2; boot-arg op2screenoff=0: off.
 * Second step, same day: once someone has touched the phone or pressed a key, iOS's idle timer (the lock screen) turns the
 * screen off as well; before that a request is answered with a wake, so a phone nobody has touched shows its lock screen.
 * Touches and presses sent over USB (op2remote) do not count.
 */
static AppleARMBacklight *op2_bl_ios;                       /* published, never freed */
static volatile uint64_t op2_screen_key_abs;                /* the last Power press with the display on */
static volatile bool op2_screen_light_wait;                 /* iOS wants the display: light after its next frame */
static thread_call_t op2_screen_light_call, op2_screen_force_call;
static volatile bool op2_screen_user;                       /* a finger or a key since boot */

extern "C" void op2_light_seen(void);     /* OP2Light.cpp: the notification light */
extern "C" void op2_light_woken(void);

/* OP2I2C, OP2Buttons: real input */
extern "C" void op2_screen_user_input(void);
void
op2_screen_user_input(void)
{
	op2_screen_user = true;
	op2_light_seen();
}

/*
 * The touch keys' lights ("button-backlight" in Linux, leds-qpnp on the PMI8994, SPMI slave 2). Its two pins that can sink
 * a LED current are MPP2 (0xa100) and MPP4 (0xa300); in TWRP, with the lights off, all registers of both read 0, so the one
 * the bootloader left enabled as an output is the lights'. Only its enable register (0x46) is written: 0 with the screen
 * off, the value found with the screen on. Caller holds op2_spmi_lock().
 */
static void
op2_keylight_locked(bool on)
{
	static const uint16_t kPin[2] = { 0xa100, 0xa300 };
	static uint8_t sSaved[2];
	static uint32_t sLogs;
	for (int i = 0; i < 2; i++) {
		uint8_t mode = 0, en = 0, zero = 0;
		if (on) {
			if (sSaved[i] != 0 && op2_bl_spmi_cmd(0, 2, kPin[i] + 0x46, &sSaved[i])) {
				sSaved[i] = 0;
			}
			continue;
		}
		if (sSaved[i] != 0 || !op2_bl_spmi_cmd(1, 2, kPin[i] + 0x40, &mode) ||
		    !op2_bl_spmi_cmd(1, 2, kPin[i] + 0x46, &en)) {
			continue;
		}
		uint8_t kind = (mode >> 4) & 7;   /* 0 and 4: inputs */
		bool light = (en & 0x80) != 0 && kind != 0 && kind != 4;
		bool ok = light && op2_bl_spmi_cmd(0, 2, kPin[i] + 0x46, &zero);
		if (ok) {
			sSaved[i] = en;
		}
		if (sLogs < 6) {
			sLogs++;
			IOLog("OP2 SCREEN: key lights: PMI8994 MPP%d mode 0x%02x en 0x%02x -> %s\n", i == 0 ? 2 : 4, mode, en,
			    !light ? "not a light, left alone" : (ok ? "off" : "WRITE FAILED"));
		}
	}
}

static bool
op2_screen_set_dark(bool dark)
{
	bool ok = true;
	uint32_t level = 0;
	op2_spmi_lock();
	bool change = dark != op2_bl_dark;
	if (change) {
		level = dark ? 0 : op2_bl_ios->fLevel;
		ok = false;
		for (int i = 0; i < 3 && !ok; i++) {
			ok = op2_bl_write_wled4_locked(level);
		}
		if (ok) {
			op2_bl_dark = dark;
			op2_keylight_locked(!dark);
		} else if (dark) {
			op2_bl_write_wled4_locked(op2_bl_ios->fLevel);   /* half written: back to the light */
		}
	}
	op2_spmi_unlock();
	if (change) {
		IOLog("OP2 SCREEN: %s (WLED %u)%s\n", dark ? "off" : "on", level, ok ? "" : " SPMI WRITE FAILED");
	}
	return ok;
}

static void
op2_screen_light_run(__unused thread_call_param_t a, __unused thread_call_param_t b)
{
	op2_screen_light_wait = false;
	if (!op2_fb_ios_off) {
		op2_screen_set_dark(false);
	}
}

static void
op2_screen_force_run(__unused thread_call_param_t a, __unused thread_call_param_t b)
{
	if (op2_bl_dark) {
		IOLog("OP2 SCREEN: Power pressed 2 s ago and still dark: light on anyway\n");
		op2_screen_set_dark(false);
	}
}

static void
op2_screen_delay(thread_call_t call, uint32_t ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
	thread_call_enter_delayed(call, deadline);
}

/* OP2Buttons: the physical Power key went down (before iOS hears of it) */
extern "C" void op2_screen_power_key(void);
void
op2_screen_power_key(void)
{
	if (op2_screen_force_call == NULL) {
		return;
	}
	if (op2_bl_dark) {
		op2_screen_key_abs = 0;
		op2_screen_delay(op2_screen_force_call, 2000);
	} else {
		op2_screen_key_abs = op2_fb_ios_off ? 0 : mach_absolute_time();
	}
}

extern "C" bool op2_buttons_published(void);   /* OP2Buttons.cpp */

/* iOS asks for display sleep. True: the screen is dark now; false: the caller answers with a wake */
static bool
op2_screen_off(void)
{
	uint64_t at = op2_screen_key_abs, now = mach_absolute_time();
	if (op2_bl_dark) {   /* asked again: a second press before the light was back */
		thread_call_cancel(op2_screen_force_call);
		return true;
	}
	if (op2_screen_force_call == NULL || !op2_buttons_published() ||   /* no key could wake it yet */
	    (!op2_screen_user && (at == 0 || now - at > 5ULL * 19200000ULL))) {
		return false;
	}
	op2_screen_key_abs = 0;
	return op2_screen_set_dark(true);
}

/* iOS wants the display again */
static void
op2_screen_on(void)
{
	if (op2_bl_dark) {
		thread_call_cancel(op2_screen_force_call);   /* iOS answered the press */
		if (mach_absolute_time() - op2_ui_activity_abs > 3ULL * 19200000ULL) {   /* no key, no touch: iOS by itself */
			op2_light_woken();
		}
		op2_screen_light_wait = true;
		op2_screen_delay(op2_screen_light_call, 400);
	}
}

/* a new frame from iOS */
static inline void
op2_screen_frame(void)
{
	if (op2_screen_light_wait) {
		op2_screen_light_wait = false;
		op2_screen_delay(op2_screen_light_call, 50);
	}
}

static void
op2_screen_start(AppleARMBacklight *bl)
{
	int on = 1;
	PE_parse_boot_argn("op2screenoff", &on, sizeof(on));
	if (!on || !bl->fWrite) {
		IOLog("OP2 SCREEN: the Power key does not turn the screen off (op2screenoff=%d, op2blios=%d)\n", on,
		    bl->fWrite ? 2 : 1);
		return;
	}
	op2_bl_ios = bl;
	op2_screen_light_call = thread_call_allocate(op2_screen_light_run, NULL);
	thread_call_t force = thread_call_allocate(op2_screen_force_run, NULL);
	if (op2_screen_light_call != NULL) {
		op2_screen_force_call = force;   /* set last: the others check it */
	}
}

/* Publishes AppleARMBacklight under the display (AppleCLCD::start). op2blios=0: not published. */
static void
op2_backlight_publish(IOService *parent)
{
	uint32_t on = 2;
	PE_parse_boot_argn("op2blios", &on, sizeof(on));
	if (on == 0) {
		IOLog("OP2 BL: iOS brightness path off (op2blios=0)\n");
		return;
	}
	if (op2_bl_spmi == NULL) {
		IOLog("OP2 BL: no SPMI mapping, iOS brightness service not published\n");
		return;
	}
	AppleARMBacklight *bl = OSTypeAlloc(AppleARMBacklight);
	if (bl == NULL) {
		return;
	}
	if (bl->init()) {
		bl->fWrite = (on >= 2);
		if (bl->op2Setup() && bl->attach(parent)) {
			if (bl->start(parent)) {
				bl->registerService();
				bl->retain();
				op2_screen_start(bl);
			} else {
				bl->detach(parent);
			}
		}
	}
	bl->release();
}

bool
AppleCLCD::start(IOService *provider)
{
	PE_Video video;

	if (!IOService::start(provider)) {
		return false;
	}
	op2_threaddump_start(); /* no-op unless op2_deadline is armed */
	{
		uint32_t mhz = op2_measure_cpu_mhz();
		IOLog("OP2 CPU: effective clock ~%u MHz (A53 Fmax 1555; 0 = not measured)\n", mhz);
	}
	{
		/* READ-ONLY dump of the A53 clock tree and APC0 voltage controller,
		 * to plan the 767 -> 1555 MHz bring-up from real register values. */
		volatile uint32_t *pll = (volatile uint32_t *)ml_io_map(0xf9015000, 0x1000); /* c0_pll */
		volatile uint32_t *mux = (volatile uint32_t *)ml_io_map(0xf900d000, 0x1000); /* c0_mux (ALIAS0_GLB) */
		volatile uint32_t *saw = (volatile uint32_t *)ml_io_map(0xf9065000, 0x1000); /* APC0 SAW2 */
		if (pll != NULL) {
			IOLog("OP2 CLK: PLL0 MODE=%08x L=%08x ALPHA=%08x USER=%08x CFG=%08x STAT=%08x TLO=%08x THI=%08x\n",
			    pll[0x00 / 4], pll[0x04 / 4], pll[0x08 / 4], pll[0x10 / 4],
			    pll[0x14 / 4], pll[0x1c / 4], pll[0x20 / 4], pll[0x24 / 4]);
			IOLog("OP2 CLK: PLL1 MODE=%08x L=%08x ALPHA=%08x USER=%08x CFG=%08x STAT=%08x TLO=%08x THI=%08x\n",
			    pll[0x40 / 4], pll[0x44 / 4], pll[0x48 / 4], pll[0x50 / 4],
			    pll[0x54 / 4], pll[0x5c / 4], pll[0x60 / 4], pll[0x64 / 4]);
		}
		if (mux != NULL) {
			IOLog("OP2 CLK: MUX 0x50=%08x 0x54=%08x 0x58=%08x DIAG=%08x\n",
			    mux[0x50 / 4], mux[0x54 / 4], mux[0x58 / 4], mux[0x1c / 4]);
		}
		if (saw != NULL) {
			IOLog("OP2 CLK: SAW2 ID=%08x CFG=%08x SPM_STS=%08x AVS_STS=%08x PMIC_STS=%08x VCTL=%08x AVS_CTL=%08x AVS_LIM=%08x\n",
			    saw[0x04 / 4], saw[0x08 / 4], saw[0x0c / 4], saw[0x10 / 4],
			    saw[0x14 / 4], saw[0x1c / 4], saw[0x20 / 4], saw[0x24 / 4]);
			IOLog("OP2 CLK: SAW2 DATA0..7=%08x %08x %08x %08x %08x %08x %08x %08x VER=%08x\n",
			    saw[0x40 / 4], saw[0x44 / 4], saw[0x48 / 4], saw[0x4c / 4],
			    saw[0x50 / 4], saw[0x54 / 4], saw[0x58 / 4], saw[0x5c / 4], saw[0xfd0 / 4]);
		}
	}
	{
		/* Defer the boost: RPM SMD is still being brought up by OP2GPU at
		 * this point (round 3 got "RPM did not ack" from that race), and
		 * op2_rpm_request is not re-entrant. 20 s later it is idle. */
		thread_t bth;
		if (kernel_thread_start(op2_cpu_boost_thread, NULL, &bth) == KERN_SUCCESS) {
			thread_deallocate(bth);
		}
	}
	PE_current_console(&video);
	fPhys = video.v_baseAddr;
	fWidth = (uint32_t)video.v_width;
	fHeight = (uint32_t)video.v_height;
	fRowBytes = (uint32_t)video.v_rowBytes;
	if (fPhys == 0 || fWidth == 0 || fHeight == 0 || fRowBytes < fWidth * 4) {
		fPhys = OP2_FB_DEFAULT_PHYS;
		fWidth = OP2_FB_DEFAULT_WIDTH;
		fHeight = OP2_FB_DEFAULT_HEIGHT;
		fRowBytes = OP2_FB_DEFAULT_ROWBYTES;
	}

	volatile uint32_t *mmcc = (volatile uint32_t *)ml_io_map(0xfd8c0000, 0x6000);
	fMdpCtl                 = (volatile uint32_t *)ml_io_map(0xfd902000, 0x1000);
	volatile uint32_t *vig0 = (volatile uint32_t *)ml_io_map(0xfd905000, 0x1000);
	volatile uint32_t *rgb0 = (volatile uint32_t *)ml_io_map(0xfd915000, 0x1000);
	volatile uint32_t *dma0 = (volatile uint32_t *)ml_io_map(0xfd925000, 0x1000);
	volatile uint32_t *lm0  = (volatile uint32_t *)ml_io_map(0xfd945000, 0x1000);
	fMdpPP                  = (volatile uint32_t *)ml_io_map(0xfd971000, 0x1000);
	fDsi0                   = (volatile uint32_t *)ml_io_map(0xfd998000, 0x1000);
	op2_fb_mdptop           = (volatile uint32_t *)ml_io_map(0xfd900000, 0x1000);   /* 2026-12-08: XFER probe */
	op2_fb_dsi0             = fDsi0;
	op2_fb_mdpreg           = (volatile uint32_t *)ml_io_map(0xfd901000, 0x1000);   /* 2026-12-17: black lines */
	op2_fb_vbif             = (volatile uint32_t *)ml_io_map(0xfd9c8000, 0x1000);   /* not 0xfd9cc000, the SMMU */
	op2_fb_lm0              = lm0;
	op2_fb_mmcc             = mmcc;
	op2_fb_pp0              = fMdpPP;

	if (mmcc != NULL) {
		IOLog("OP2 FB: MMCC MDSS AHB=0x%08x AXI=0x%08x MDP=0x%08x PCLK0=0x%08x BYTE0=0x%08x GDSC=0x%08x\n",
		    mmcc[0x2308 / 4], mmcc[0x2314 / 4], mmcc[0x231c / 4],
		    mmcc[0x2334 / 4], mmcc[0x233c / 4], mmcc[0x2304 / 4]);
	}
	if (fMdpCtl != NULL) {
		IOLog("OP2 FB: CTL0 LAYER0=0x%08x LAYER1=0x%08x TOP=0x%08x FLUSH=0x%08x START=0x%08x\n",
		    fMdpCtl[0x00 / 4], fMdpCtl[0x04 / 4], fMdpCtl[0x14 / 4], fMdpCtl[0x18 / 4], fMdpCtl[0x1c / 4]);
	}
	if (lm0 != NULL) {
		IOLog("OP2 FB: LM0 OP=0x%08x OUT=0x%08x BORDER=0x%08x\n",
		    lm0[0x00 / 4], lm0[0x04 / 4], lm0[0x08 / 4]);
	}
	if (vig0 != NULL) {
		IOLog("OP2 FB: VIG0 SRC0=0x%08x SIZE=0x%08x STRIDE=%u FMT=0x%08x UNPACK=0x%08x\n",
		    vig0[0x14 / 4], vig0[0x00 / 4], vig0[0x24 / 4], vig0[0x30 / 4], vig0[0x34 / 4]);
	}
	if (rgb0 != NULL) {
		IOLog("OP2 FB: RGB0 SRC0=0x%08x SIZE=0x%08x STRIDE=%u FMT=0x%08x UNPACK=0x%08x\n",
		    rgb0[0x14 / 4], rgb0[0x00 / 4], rgb0[0x24 / 4], rgb0[0x30 / 4], rgb0[0x34 / 4]);
	}
	if (dma0 != NULL) {
		IOLog("OP2 FB: DMA0 SRC0=0x%08x SIZE=0x%08x STRIDE=%u FMT=0x%08x UNPACK=0x%08x\n",
		    dma0[0x14 / 4], dma0[0x00 / 4], dma0[0x24 / 4], dma0[0x30 / 4], dma0[0x34 / 4]);
	}
	if (fMdpPP != NULL) {
		IOLog("OP2 FB: PP0 TEAR=0x%08x SYNC_H=0x%08x AUTO=0x%08x LINES=%u\n",
		    fMdpPP[0x00 / 4], fMdpPP[0x08 / 4], fMdpPP[0x38 / 4], fMdpPP[0x28 / 4]);
	}
	if (fDsi0 != NULL) {
		IOLog("OP2 FB: DSI0 CTRL=0x%08x STAT=0x%08x MDP_CTRL=0x%08x TRIG=0x%08x MUX=0x%08x\n",
		    fDsi0[0x00 / 4], fDsi0[0x04 / 4], fDsi0[0x3c / 4], fDsi0[0x80 / 4], fDsi0[0x84 / 4]);
	}
	op2_fb_te_setup(fMdpPP, mmcc);
	op2_backlight_setup();

	fActivePipe = NULL;
	fPipeFlushBit = 0;
	fPipeHasScaler = false;
	const char *pipeName = "NONE";

	if (rgb0 != NULL && rgb0[0x14 / 4] != 0) {
		fActivePipe = rgb0;
		fPipeFlushBit = 1u << 3; /* RGB0 bit 3 */
		pipeName = "RGB0";
	} else if (vig0 != NULL && vig0[0x14 / 4] != 0) {
		fActivePipe = vig0;
		fPipeFlushBit = 1u << 0; /* VIG0 bit 0 */
		fPipeHasScaler = true; /* VIG pipes carry the MDP5 phase-step downscaler */
		pipeName = "VIG0";
	} else if (dma0 != NULL && dma0[0x14 / 4] != 0) {
		fActivePipe = dma0;
		fPipeFlushBit = 1u << 6; /* DMA0 bit 6 */
		pipeName = "DMA0";
	}

	if (fActivePipe != NULL) {
		uint64_t lkPhys = fActivePipe[0x14 / 4];
		uint32_t lkStride = fActivePipe[0x24 / 4];
		uint32_t lkSize = fActivePipe[0x00 / 4];
		IOLog("OP2 FB: active bootloader pipe %s at 0x%llx (size=0x%08x stride=%u)\n",
		    pipeName, lkPhys, lkSize, lkStride);
		if (lkPhys != 0) {
			fPhys = lkPhys;
		}
		if (lkStride >= 1080 * 4) {
			fRowBytes = lkStride;
		}
		if ((lkSize & 0xffff) >= 1080) {
			fWidth = lkSize & 0xffff;
			fHeight = (lkSize >> 16) & 0xffff;
		}

		/*
		 * Phase 8 MDP5 Direct Scanout: Reconfigure active pipe to 32bpp
		 * XRGB/BGRA at fPhys with 4352-byte row stride.
		 */
		fActivePipe[0x00 / 4] = (fHeight << 16) | fWidth;
		fActivePipe[0x04 / 4] = (fHeight << 16) | fWidth;
		fActivePipe[0x08 / 4] = 0;
		fActivePipe[0x0c / 4] = (fHeight << 16) | fWidth;
		fActivePipe[0x10 / 4] = 0;
		fActivePipe[0x14 / 4] = (uint32_t)fPhys;
		fActivePipe[0x24 / 4] = fRowBytes;
		fActivePipe[0x30 / 4] = 0x000236ffu;
		fActivePipe[0x34 / 4] = 0x03020001u;
		if (fPipeHasScaler) {
			fActivePipe[0x204 / 4] = 0;
		}
		__asm__ volatile("dsb sy" ::: "memory");
		IOLog("OP2 FB: reconfigured active pipe %s to 32bpp at 0x%llx (%ux%u stride=%u)\n",
		    pipeName, fPhys, fWidth, fHeight, fRowBytes);
	} else {
		IOLog("OP2 FB: no active pipe found, configuring RGB0 on LM0\n");
		fActivePipe = rgb0;
		fPipeFlushBit = 1u << 3;
		if (rgb0 != NULL) {
			rgb0[0x00 / 4] = (fHeight << 16) | fWidth;
			rgb0[0x04 / 4] = (fHeight << 16) | fWidth;
			rgb0[0x08 / 4] = 0;
			rgb0[0x0c / 4] = (fHeight << 16) | fWidth;
			rgb0[0x10 / 4] = 0;
			rgb0[0x14 / 4] = (uint32_t)fPhys;
			rgb0[0x24 / 4] = fRowBytes;
			rgb0[0x30 / 4] = 0x000236ffu;
			rgb0[0x34 / 4] = 0x03020001u;
		}
		if (fMdpCtl != NULL) {
			fMdpCtl[0x00 / 4] = 1 << 9; /* RGB0 stage BASE on LM0 */
		}
	}

	fLock = IOLockAlloc();
	fClients = OSArray::withCapacity(4);
	fSurface = op2_surface_create_physical(fPhys, fWidth, fHeight, fRowBytes, OP2_FB_FORMAT_BGRA);
	fPixels = fSurface != NULL ? fSurface->kernelAddress() : 0;
	fWorkLoop = IOWorkLoop::workLoop();
	if (fLock == NULL || fClients == NULL || fPixels == 0 || fWorkLoop == NULL) {
		IOLog("OP2 FB: setup failed\n");
		OSSafeReleaseNULL(fSurface);    /* stays published: also held by the table */
		OSSafeReleaseNULL(fWorkLoop);
		return false;
	}
	fVsyncLoop = NULL;
	uint32_t vsyncloop = 1;
	PE_parse_boot_argn("op2vsyncloop", &vsyncloop, sizeof(vsyncloop));
	if (vsyncloop != 0) {
		fVsyncLoop = IOWorkLoop::workLoop();
	}
	IOWorkLoop *vsLoop = fVsyncLoop != NULL ? fVsyncLoop : fWorkLoop;
	IOLog("OP2 FB: vsync timer workloop %s\n", fVsyncLoop != NULL ? "dedicated (op2vsyncloop=1)" : "shared fWorkLoop");
	fVsync = IOTimerEventSource::timerEventSource(this, &AppleCLCD::vsyncFired);
	if (fVsync == NULL || vsLoop->addEventSource(fVsync) != kIOReturnSuccess) {
		IOLog("OP2 FB: no vsync timer\n");
		return false;
	}
	uint32_t vus = OP2_FB_VSYNC_US;
	if (PE_parse_boot_argn("op2vsync_us", &vus, sizeof(vus)) && vus >= 4000 && vus <= 1000000) {
		op2_fb_vsync_us = vus;
	}
	op2_fb_ticks_min = 60000000ULL / op2_fb_vsync_us;
	IOLog("OP2 FB: vsync every %u us (%u Hz)\n", op2_fb_vsync_us, 1000000 / op2_fb_vsync_us);
	uint32_t hz = 60;
	PE_parse_boot_argn("op2fb_hz", &hz, sizeof(hz));
	fFlushTicks = (hz == 0 || hz >= 60) ? 1 : 60 / hz;
	/*
	 * iOS 15 (2026-12-04): off by default. The iOS 12 GPU-less fallback sampled the frame, its bottom half and, when
	 * those looked black, every other surface on each present (uncached carveout reads): with 1080x1920 pages at
	 * ~33 frames/s that was most of kernel_task's ~55 % CPU. iOS 15's render server composites everything itself.
	 * op2fb_client_ui=1 restores it.
	 */
	int cui = 0;
	PE_parse_boot_argn("op2fb_client_ui", &cui, sizeof(cui));
	fClientUI = (cui != 0);
	fVsync->setTimeoutUS(op2_fb_vsync_us);

	IOLog("OP2 FB: fPixels=0x%lx fPhys=0x%llx %ux%u stride=%u\n",
	    (unsigned long)fPixels, fPhys, fWidth, fHeight, fRowBytes);

	/* Render authentic Apple boot splash: pitch-black background with white Apple logo & progress bar */
	if (fPixels != 0) {
		uint8_t *fb = (uint8_t *)fPixels;

		/* 1. Deep pitch-black background */
		bzero(fb, (size_t)fHeight * fRowBytes);

		/* 2. Boot logo (tools/mklogo.py, from tools/logo/; the same picture iOS shows next, in ProgressUI) */
		int32_t lx0 = (int32_t)(fWidth / 2) - (APPLE_LOGO_WIDTH / 2);   /* 540 - 97 = 443 */
		/* Centred on the screen (y=960). iOS's boot UI centres its picture at y=905, so tools/mklogo.py pads the iOS
		 * picture with 110 clear rows on top: both stages show the logo at the same place (user, 14 December). */
		int32_t ly0 = 960 - (APPLE_LOGO_HEIGHT / 2);                    /* 960 - 125 = 835 */

		for (int32_t ly = 0; ly < APPLE_LOGO_HEIGHT; ly++) {
			int32_t y = ly0 + ly;
			if (y < 0 || y >= (int32_t)fHeight) continue;
			uint32_t *row = (uint32_t *)(void *)(fb + (uint32_t)y * fRowBytes);
			/* apple_logo.h (tools/mklogo.py): RGB already blended over black; the panel's BGRA word is 0xAARRGGBB */
			const uint8_t *rgb_row = &apple_logo_rgb[ly * APPLE_LOGO_WIDTH * 3];
			for (int32_t lx = 0; lx < APPLE_LOGO_WIDTH; lx++) {
				const uint8_t *c = &rgb_row[lx * 3];
				if ((c[0] | c[1] | c[2]) != 0) {
					int32_t x = lx0 + lx;
					if (x >= 0 && x < (int32_t)fWidth) {
						row[x] = (0xFFu << 24) | ((uint32_t)c[0] << 16) | ((uint32_t)c[1] << 8) | (uint32_t)c[2];
					}
				}
			}
		}

		/* 3. Authentic iOS Progress Bar: initialize animator at 0% */
		fBootStartMachTime = mach_absolute_time();
		fLastProgressPct = 0;
		fUserlandTookOver = false;
		drawProgressBar(0);
		__asm__ volatile("dsb sy" ::: "memory");
		IOLog("OP2 FB: authentic Apple boot splash rendered to framebuffer (0x%llx)\n", fPhys);
	}

	/* Kick command-mode panel to replace the LK splash logo with iOS boot screen */
	op2_fb_kick_panel(fMdpCtl);
	delay(20000); /* 20 ms to allow initial frame transfer to finish cleanly */
	IOLog("OP2 FB: initial panel kickoff complete (kicks=%llu)\n", op2_fb_kick_count);

	/* Immediate-present timer + swap completion (see presentPending). */
	fPresentNow = IOTimerEventSource::timerEventSource(this, &AppleCLCD::presentNowFired);
	if (fPresentNow != NULL && fWorkLoop->addEventSource(fPresentNow) != kIOReturnSuccess) {
		fPresentNow->release();
		fPresentNow = NULL;
	}
	{
		uint32_t sw = 1;
		PE_parse_boot_argn("op2fb_swapwait", &sw, sizeof(sw));
		fSwapWaitEnabled = (sw != 0);
	}

	/* Second panel buffer from the LK-reserved carveout (slot 1). */
	fBufPhys[0] = fPhys;
	fBufPixels[0] = fPixels;
	fFrontBuf = 0;
	fDoubleBuffer = false;
	fEarlyCopy = false;
	fEarlyRejected = false;
	fFlipPending = false;
	{
		uint32_t db = 1;   /* 2026-11-17: back on. Only panel-sized surfaces use the carveout now (OP2Surface), so slot 1 is free; single-buffered copies write the buffer the DSI is reading (flashes). op2fb_double=0 turns it off. */
		PE_parse_boot_argn("op2fb_double", &db, sizeof(db));
		uint64_t bytes = ((uint64_t)fHeight * fRowBytes + 0xfffULL) & ~0xfffULL;
		uint64_t back = (db != 0) ? op2_carveout_alloc_slot((uint32_t)bytes) : 0;
		if (back != 0) {
			fBufMem = IOMemoryDescriptor::withPhysicalAddress(back, bytes, kIODirectionInOut);
			if (fBufMem != NULL) {
				fBufMap = fBufMem->map(kIOMapWriteCombineCache);
			}
			if (fBufMap != NULL && fBufMap->getVirtualAddress() != 0) {
				fBufPhys[1] = back;
				fBufPixels[1] = (uintptr_t)fBufMap->getVirtualAddress();
				memcpy((void *)fBufPixels[1], (const void *)fPixels, (size_t)fHeight * fRowBytes);
				__asm__ volatile("dsb sy" ::: "memory");
				fDoubleBuffer = true;
			}
		}
		IOLog("OP2 FB: double buffering %s (buf0 0x%llx, buf1 0x%llx), swapwait %s\n",
		    fDoubleBuffer ? "ON" : "off", fBufPhys[0], fBufPhys[1],
		    fSwapWaitEnabled ? "on" : "off");
	}

	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	setProperty("external", false);
	/* iOS 12 reads this as a dictionary (VideoToolbox FigGetAlignmentForIOSurfaceOutputToDisplayService:
	 * DisplayPipePlaneBaseAlignment -> PlaneBaseAlignmentLinear). As a bare number, mediaserverd threw
	 * "-[__NSCFNumber objectForKey:]" and died whenever a video started (2026-11-17). */
	{
		OSDictionary *align = OSDictionary::withCapacity(1);
		OSNumber *linear = OSNumber::withNumber(64ULL, 32);
		if (align != NULL && linear != NULL) {
			align->setObject("PlaneBaseAlignmentLinear", linear);
			setProperty("DisplayPipePlaneBaseAlignment", align);
		}
		OSSafeReleaseNULL(linear);
		OSSafeReleaseNULL(align);
	}
	/*
	 * iOS 15 CoreAnimation: never hand an app's surface to the display as its own layer. This driver has one
	 * plane and copies such a layer with the CPU. AppleDisplay::detachable_layer_impl (QuartzCore 0x183f44d8c)
	 * refuses a layer (reason 16, DestRectTooLarge) when its width * height is above MaxSrcRectTotal; without
	 * the property there is no limit. The GPU then composites it. Off switch: op2fb_nodetach=0.
	 */
	{
		uint32_t nodetach = 1;
		PE_parse_boot_argn("op2fb_nodetach", &nodetach, sizeof(nodetach));
		if (nodetach != 0) {
			static const struct { const char *key; uint32_t value; } kLimits[] = {
				{ "MaxSrcBufferWidth", 4095 },
				{ "MaxSrcBufferHeight", 4095 },
				{ "MaxSrcRectWidth", 1920 },    /* CoreAnimation's own default */
				{ "MaxSrcRectTotal", 1 },       /* 0 would count as missing */
			};
			OSDictionary *limits = OSDictionary::withCapacity(4);
			for (unsigned i = 0; limits != NULL && i < sizeof(kLimits) / sizeof(kLimits[0]); i++) {
				OSNumber *num = OSNumber::withNumber(kLimits[i].value, 32);
				if (num != NULL) {
					limits->setObject(kLimits[i].key, num);
				}
				OSSafeReleaseNULL(num);
			}
			if (limits != NULL) {
				setProperty("IOMFBMaxSrcPixels", limits);
			}
			OSSafeReleaseNULL(limits);
		}
		IOLog("OP2 FB: CoreAnimation display layers %s\n", nodetach ? "refused (GPU composites)" : "allowed");
	}
	registerService();
	IOLog("OP2 FB: AppleCLCD %ux%u stride %u at 0x%llx, default surface %u, flush every %u vsyncs, client-ui %s\n",
	    fWidth, fHeight, fRowBytes, fPhys, fSurface->id, fFlushTicks, fClientUI ? "on" : "off");
	op2_fb_pipe = fActivePipe;
	op2_fb_instance = this;
	op2_backlight_publish(this);   /* iOS's brightness slider -> WLED; op2blios=0 off */

	/*
	 * Phase 1 Metal Bring-Up: Publish IOAcceleratorES service.
	 * CoreAnimation and Metal.framework discover graphics accelerators via
	 * IOServiceMatching("IOAcceleratorES") and IOServiceMatching("AGXAccelerator").
	 * When boot-arg metal=N is present (e.g. metal=1, metal=2), we set
	 * MetalPluginName and MetalPluginClassName so userland loads OP2Metal.bundle.
	 * By default (metal=0), no accelerator is published so CoreAnimation uses
	 * its native, fully-functional CPU software rasterizer.
	 */
	uint32_t metal = 0;
	PE_parse_boot_argn("metal", &metal, sizeof(metal));
	if (metal > 0) {
		AGXAccelerator *accelerator = OSTypeAlloc(AGXAccelerator);
		if (accelerator != NULL) {
			if (accelerator->init() && accelerator->attach(this)) {
				accelerator->setName("sgx");
				accelerator->setProperty("MetalPluginName", "OP2Metal");
				accelerator->setProperty("MetalPluginClassName", "OP2MetalDevice");
				accelerator->setProperty("IOGLBundleName", "OP2Metal");
				accelerator->setProperty("IOGLPluginName", "OP2Metal");
				accelerator->setProperty("IOGLESBundleName", "AGXGLDriver");
				accelerator->setProperty("IOGLESMetalBundleName", "AGXGLDriver");
				IOLog("OP2 FB: metal=%u: published IOAcceleratorES/AGXAccelerator naming OP2Metal\n", metal);
				accelerator->setProperty(kIOUserClientClassKey, "OP2GPUUserClient");
				accelerator->registerService();
			}
			accelerator->release();
		}
	} else {
		IOLog("OP2 FB: metal disabled; using native CPU software rasterization\n");
	}

	return true;
}

/*
 * The vsync ticks from a fixed clock (2026-12-13; boot-arg op2tick60=1; off by default, see the end). CoreAnimation starts a frame at a tick,
 * and each tick was set 16.667 ms after the last one had been handled: they came ~17.4 ms apart, so no boot ever drew
 * more than 57.2 frames a second, however simple the screen. Now each tick is one period after the tick before it was
 * due; ticks already missed are skipped. CA gets the time the tick was due (it adds the interval to find the next one).
 * 20:45 boot: ticks 16.67 ms apart as meant, but Effects took 18.6 ms a frame instead of 17.7: frames that need a little
 * more than a period miss their tick and wait for the next. Off until frames are shorter.
 */
static uint64_t op2_tick_due;       /* mach time of the next tick; 0: not started, or op2tick60 off */
static int
op2_tick60_on(void)
{
	static int on = -1;
	if (on < 0) {
		int v = 0;
		PE_parse_boot_argn("op2tick60", &v, sizeof(v));
		on = v != 0;
	}
	return on;
}

void
AppleCLCD::vsyncFired(OSObject *owner, IOTimerEventSource *sender)
{
	AppleCLCD *fb = (AppleCLCD *)owner;
	uint64_t fired = mach_absolute_time();
	uint64_t now = (op2_tick_due != 0 && op2_tick_due <= fired) ? op2_tick_due : fired;
	uint64_t count = ++fb->fVsyncCount;
	static int telock_arg = -1;
	if (telock_arg < 0) {
		int v = 1;
		PE_parse_boot_argn("op2tevsync", &v, sizeof(v));
		telock_arg = v != 0;
	}
	const uint64_t te_period = 1932ULL * 165ULL;   /* 318780 ticks = 16.604 ms, the panel's real TE period */
	bool telock = telock_arg && op2_fb_te_on && op2_fb_pp0 != NULL;
	uint64_t te_last = 0;
	if (telock) {
		uint32_t line = op2_fb_pp0[0x14 / 4] & 0xffff;
		if (line >= 1920 && line < 1920 + 1932) {
			te_last = fired - (uint64_t)(line - 1920) * 165ULL;   /* true last hardware TE from line counter */
		} else {
			telock = false;
		}
	}
	uint64_t caNow = telock ? te_last : now;
	static uint64_t sTeExpected;
	{
		/* log only: the ticks' real spacing, once a minute */
		static uint64_t sFirst, sLateSum, sLateMax;
		uint64_t sExpected = sTeExpected;
		static uint32_t sN;
		if (sN == 0) {
			sFirst = fired;
			sLateSum = sLateMax = 0;
			sExpected = 0;
		}
		uint64_t refDue = (telock && sExpected != 0) ? sExpected : (op2_tick_due != 0 ? op2_tick_due : fired);
		uint64_t late = fired > refDue ? fired - refDue : 0;
		sLateSum += late;
		if (late > sLateMax) {
			sLateMax = late;
		}
		if (++sN > op2_fb_ticks_min) {
			uint32_t n = sN - 1;
			IOLog("OP2 FB TICK: %u ticks, %llu us apart on average, late %llu us on average, %llu us at most (%s)\n", n,
			    (fired - sFirst) * 10 / 192 / n, sLateSum * 10 / 192 / sN, sLateMax * 10 / 192,
			    telock ? "te-locked" : (op2_tick60_on() ? "fixed clock" : "op2tick60=0"));
			sN = 0;
		}
	}
	/*
	 * iOS 15 CoreAnimation (CA::WindowServer::IOMFBServer::vsync_callback, 2026-12-04 disassembly) takes three
	 * 64-bit values (count, timestamp, interval) and computes the next vsync as timestamp + interval. With interval 0
	 * it began and cancelled a swap on every tick (~3000 SwapBegin+SwapCancel a minute, backboardd ~60 % CPU).
	 * Interval = the vsync period in mach ticks (19.2 MHz).
	 */
	uint64_t interval = telock ? te_period : ((uint64_t)op2_fb_vsync_us * 192) / 10;
	uint64_t values[6] = {
		(uint32_t)count, (uint32_t)(count >> 32),
		(uint32_t)caNow, (uint32_t)(caNow >> 32),
		(uint32_t)interval, (uint32_t)(interval >> 32),
	};

	/* 60s display timeline: WHEN does the panel go black (timer vs event).
	 * ~20 lines/run; survives the ring. */
	if ((count % op2_fb_ticks_min) == 0 && op2_fb_instance != NULL &&
	    op2_fb_instance->fPixels != 0) {
		uint32_t tl_nz = 0, tl_n = 0;
		const uint32_t *px = (const uint32_t *)op2_fb_instance->fPixels;
		uint64_t total = (uint64_t)op2_fb_instance->fWidth *
		    (uint64_t)op2_fb_instance->fHeight;
		for (uint64_t i = 0; i < total && tl_n < 2000; i += 997) {
			if ((px[i] & 0x00FFFFFFu) != 0) {
				tl_nz++;
			}
			tl_n++;
		}
		IOLog("OP2 FB TL min%llu: presents=%llu kicks=%llu shown=%u panel_nz=%u begins=%llu ends=%llu cancels=%llu surf_creates=%llu fails=%llu xforms=%llu xfails=%llu busy=%llu te=%d homekey=%u/%u touch=%u/%u\n",
		    count / op2_fb_ticks_min, op2_fb_present_count, op2_fb_kick_count,
		    op2_fb_last_shown, tl_nz, op2_fb_begin_count, op2_fb_swap_count, op2_fb_cancel_count,
		    op2_surf_creates, op2_surf_create_fails, op2_scaler_transforms, op2_scaler_fails, op2_fb_swapwait_busy, (int)op2_fb_te_on, op2_hk_level, op2_hk_changes, op2_digi_backboardd, op2_digi_posts);
	}

	/* Animate authentic Apple boot progress bar smoothly until real userland UI takes over */
	if (!fb->fUserlandTookOver && fb->fPixels != 0) {
		/* MSM8994 counter runs at 19.2 MHz (19200 ticks per ms) */
		uint64_t elapsed_ticks = now - fb->fBootStartMachTime;
		uint32_t elapsed_ms = (uint32_t)(elapsed_ticks / 19200);
		uint32_t target_pct = 0;
		if (elapsed_ms < 3000) {
			target_pct = (elapsed_ms * 35) / 3000;
		} else if (elapsed_ms < 8000) {
			target_pct = 35 + ((elapsed_ms - 3000) * 35) / 5000;
		} else if (elapsed_ms < 15000) {
			target_pct = 70 + ((elapsed_ms - 8000) * 25) / 7000;
		} else if (elapsed_ms < 20000) {
			target_pct = 95 + ((elapsed_ms - 15000) * 5) / 5000;
		} else {
			target_pct = 100;
		}

		if (target_pct > fb->fLastProgressPct) {
			fb->fLastProgressPct = target_pct;
			fb->drawProgressBar(target_pct);
		}
	}

	IOLockLock(fb->fLock);
	for (unsigned int i = 0; i < fb->fClients->getCount(); i++) {
		IOMobileFramebufferUserClient *client =
		    (IOMobileFramebufferUserClient *)fb->fClients->getObject(i);
		client->notify(OP2_FB_NOTIFY_VSYNC, values, 6);
	}
	bool flush = fb->fDirty && (count % fb->fFlushTicks) == 0;
	IOLockUnlock(fb->fLock);
	if (telock) {
		uint64_t nextTe = te_last + te_period;
		uint64_t wake = nextTe + 19200ULL;   /* ~1 ms after the next hardware TE: next_vsync stays ~15 ms ahead of CA */
		uint64_t at = mach_absolute_time();
		if (wake <= at + 1920ULL) {
			nextTe += te_period;
			wake += te_period;
		}
		op2_tick_due = nextTe;   /* for FB TICK log reference only */
		sTeExpected = nextTe;
		AbsoluteTime due;
		due = wake;
		sender->wakeAtTime(due);
	} else if (op2_tick60_on()) {
		uint64_t at = mach_absolute_time();
		op2_tick_due = now + interval;
		if (op2_tick_due <= at) {   /* held up for a whole period or more: the next one still to come, same phase */
			op2_tick_due += ((at - op2_tick_due) / interval + 1) * interval;
		}
		AbsoluteTime due;
		due = op2_tick_due;
		sender->wakeAtTime(due);
	} else {
		sender->setTimeoutUS(op2_fb_vsync_us);
	}
	if (flush) {
		if (fb->fVsyncLoop != NULL) {
			if (fb->fPresentNow != NULL) {
				fb->fPresentNow->setTimeoutUS(1);
			}
		} else {
			fb->presentPending();   /* safety net; SwapEnd normally presents at once */
		}
	}
}

/*
 * No display sleep (boot-arg op2nosleep=0: off). iOS's lock screen has its own timer that puts the display to sleep
 * a few seconds after the last input, whatever Auto-Lock says ("Never" only counts once unlocked). With op2fb_keepon
 * the panel stays lit but iOS stops drawing: a frozen lock screen until something wakes it (user, 2026-11-29: "the
 * screen doesn't respond when it loads to lock screen"). So a sleep request is answered with a wake: 0.3 s later,
 * if iOS still has the display asleep, one Home press -- on a dark screen that only wakes it, back to the lock
 * screen, nothing else. At most once every 3 s. After unlocking, Auto-Lock "Never" means no requests at all.
 */
extern "C" void op2_home_button_post(uint32_t down);   /* OP2Digitizer.cpp */
extern "C" void op2_menu_start_ok(void);   /* bsd/dev/op2_emmc.c: iOS draws its screen, for the boot menu */
extern "C" void op2_power_button_post(uint32_t down);  /* OP2Buttons.cpp: the display-sleep answer */
static thread_call_t op2_fb_nosleep_call;
static uint64_t op2_fb_nosleep_last;
static uint32_t op2_fb_nosleep_count;

static void
op2_fb_nosleep_run(__unused thread_call_param_t a, __unused thread_call_param_t b)
{
	if (!op2_fb_ios_off || op2_bl_dark) {
		return;   /* iOS woke by itself (a touch, a Home press), or the user's Power key turned the screen off */
	}
	/*
	 * Home again (2026-12-05). Power was tried: two Power presses brought up iOS's "slide to power off / Medical ID /
	 * Emergency SOS" screen (taken as a held button) and then "Enter passcode" (snapshot 20261205-154400-power-wake-BAD).
	 * A Home press greys Setup's Hello screen but is otherwise harmless.
	 *
	 * 2026-12-08: not before the Home service is published. Such a press was held and delivered at 150 s, onto
	 * Setup's Hello (grey screen; Hello skipped straight to the language list). Boot-arg op2wakeearly=1: held as before.
	 */
	static int sEarly = -1;
	if (sEarly < 0) {
		/* 2026-12-13: held by default (as op2homeearly does the user's presses): on a slow boot (empty shader cache)
		 * iOS slept the display at 127 s, before the lock screen showed, and nothing woke it. OP2Buttons sends the
		 * press once the lock screen is up, at 150 s at the latest, and drops it into the user's own if there is one. */
		int home = 1;
		PE_parse_boot_argn("op2homeearly", &home, sizeof(home));
		sEarly = home != 0;
		PE_parse_boot_argn("op2wakeearly", &sEarly, sizeof(sEarly));
	}
	if (!sEarly && !op2_buttons_published()) {
		IOLog("OP2 FB: display sleep before the Home service is up: no wake press (op2wakeearly=1 holds one)\n");
		op2_keep("OP2 FB: display sleep before the Home service is up: no wake press");
		return;
	}
	op2_home_button_post(1);
	IOSleep(80);
	op2_home_button_post(0);
	if (++op2_fb_nosleep_count <= 20 || (op2_fb_nosleep_count % 50) == 0) {
		IOLog("OP2 FB: display sleep answered with a wake (Home press #%u)\n", op2_fb_nosleep_count);
	}
}

static void
op2_fb_nosleep_arm(void)
{
	static int sOn = -1;
	if (sOn < 0) {
		sOn = 1;
		PE_parse_boot_argn("op2nosleep", &sOn, sizeof(sOn));
		if (sOn) {
			op2_fb_nosleep_call = thread_call_allocate(op2_fb_nosleep_run, NULL);
		}
	}
	if (!sOn || op2_fb_nosleep_call == NULL) {
		return;
	}
	uint64_t now = mach_absolute_time(), s3, deadline;
	nanoseconds_to_absolutetime(3 * NSEC_PER_SEC, &s3);
	if (op2_fb_nosleep_last != 0 && now - op2_fb_nosleep_last < s3) {
		return;
	}
	op2_fb_nosleep_last = now;
	clock_interval_to_deadline(300, kMillisecondScale, &deadline);
	thread_call_enter_delayed(op2_fb_nosleep_call, deadline);
}

/* Minimum spacing between DSI kicks: a command-mode transfer must finish
 * before the next START, or the START is lost and the panel keeps a stale
 * frame. 15.6 ms at 19.2 MHz, 33.4 ms with TE (op2_fb_kick_ticks). Frames are
 * deferred, never dropped. */
#define OP2_FB_MIN_KICK_TICKS op2_fb_kick_ticks

static uint64_t op2_fb_perf_n, op2_fb_perf_sum_us, op2_fb_perf_max_us;
static uint64_t op2_fb_civac_us_sum;
uint64_t op2_perf_gw_ticks, op2_perf_kick_ticks;   /* the cache clean of the source surface, summed like op2_fb_perf_sum_us */
uint64_t op2_perf_head_ticks, op2_perf_mid_ticks;
uint64_t op2_perf_copy_ticks, op2_perf_direct_n;
static uint64_t op2_fb_perf_deferred, op2_fb_perf_early, op2_fb_swapwait_timeouts, op2_fb_swapwait_waits;
static bool op2_fb_hwscale_active = false;  /* VIG scaler currently programmed (must be cleared for copy path) */
static uint64_t op2_fb_hwscale_count = 0;
static void op2_fb_thumb(OP2Surface *s, uint64_t pc);

void
AppleCLCD::presentNowFired(OSObject *owner, __unused IOTimerEventSource *sender)
{
	((AppleCLCD *)owner)->presentPending();
}

/* Workloop context only (vsync timer or present-now timer). */
void
AppleCLCD::presentPending(void)
{
	uint64_t now = mach_absolute_time();
	bool early = false;
	uint64_t earliest = op2_fb_kick_earliest(0);   /* fixed spacing or op2kick60's transfer end */
	if (earliest > now) {
		uint64_t wait_ticks = earliest - now;
		op2_fb_perf_deferred++;
		if (fPresentNow != NULL) {
			fPresentNow->setTimeoutUS((uint32_t)(wait_ticks * 10 / 192) + 50);
		}
		/* Too soon to kick, but copy the frame now (into the back buffer,
		 * which the panel is not reading) so the client can reuse its
		 * buffer; a deferred copy read it mid-render: the flashes. */
		if (!fDoubleBuffer) {
			return;
		}
		early = true;
	} else if (fFlipPending) {
		IOLockLock(fLock);
		bool dirty = fDirty;
		IOLockUnlock(fLock);
		if (!dirty) {
			flipAndKick();
			return;
		}
		/* A newer frame is waiting: it overwrites the back buffer and is
		 * kicked straight away below. */
		fFlipPending = false;
	}

	uint8_t *rec = NULL;
	IOLockLock(fLock);
	if (fDirty) {
		rec = (uint8_t *)IOMallocData(OP2_FB_SWAP_REC_SIZE);
		if (rec != NULL) {
			memcpy(rec, fPending, OP2_FB_SWAP_REC_SIZE);
			fDirty = false;
		}
	}
	IOLockUnlock(fLock);
	if (rec == NULL) {
		return;
	}

	uint32_t swapID = 0;
	memcpy(&swapID, rec + OP2_FB_SWAP_ID_OFF, 4);
	uint64_t t0 = mach_absolute_time();
	fEarlyCopy = early;
	fEarlyRejected = false;
	present(rec);
	fEarlyCopy = false;
	uint64_t us = ((mach_absolute_time() - t0) * 10) / 192;
	if (early && fEarlyRejected) {
		/* Not a back-buffer frame: put it back for the timer to present. */
		IOLockLock(fLock);
		if (!fDirty) {
			memcpy(fPending, rec, OP2_FB_SWAP_REC_SIZE);
			fDirty = true;
		}
		IOLockUnlock(fLock);
		IOFreeData(rec, OP2_FB_SWAP_REC_SIZE);
		return;
	}
	if (early) {
		op2_fb_perf_early++;
	}
	IOFreeData(rec, OP2_FB_SWAP_REC_SIZE);

	IOLockLock(fLock);
	op2_fb_rel_due(&fCompletedSwapID);
	bool scanned = op2_fb_release_on() && op2_fb_direct_scanout() && op2_fb_scan_kick >= t0 && op2_fb_scan_phys != 0;
	if (scanned) {
		/* direct scan-out: free only once the panel has read it (a pending older one is free now: this kick waited
		 * for its transfer) */
		if (op2_fb_rel_pending && (int32_t)(op2_fb_rel_id - fCompletedSwapID) > 0) {
			fCompletedSwapID = op2_fb_rel_id;
		}
		op2_fb_rel_id = swapID;
		op2_fb_rel_at = op2_fb_scan_end;
		op2_fb_rel_pending = true;
		op2_fb_rel_n++;
		uint64_t nowr = mach_absolute_time();
		op2_fb_rel_us_sum += op2_fb_rel_at > nowr ? (op2_fb_rel_at - nowr) * 10 / 192 : 0;
	} else if ((int32_t)(swapID - fCompletedSwapID) > 0) {
		fCompletedSwapID = swapID;
	}
	IOLockWakeup(fLock, &fCompletedSwapID, false);
	IOLockUnlock(fLock);

	op2_fb_last_present_abs = mach_absolute_time();
	op2_fb_ui_frames++;
	if (op2_fb_ui_frames == OP2_LOCK_UP) {
		op2_fb_lock_abs = op2_fb_last_present_abs;
		printf("OP2 FB: frame %u at %llu s: the lock screen is drawing\n", (unsigned)OP2_LOCK_UP,
		    (unsigned long long)(op2_fb_last_present_abs / 19200000ULL));
		op2_menu_start_ok();
	}
	op2_fb_perf_n++;
	op2_fb_perf_sum_us += us;
	if (us > op2_fb_perf_max_us) {
		op2_fb_perf_max_us = us;
	}
	/* every 120 presents: the copy cost per frame, and the frame rate over those 120 (only while drawing: a gap
	 * of more than 2 s, an idle screen, starts the window again so it does not count) */
	static uint64_t sWinStart, sWinPrev;
	static uint32_t sWinN;
	uint64_t nowp = op2_fb_last_present_abs, gap2;
	nanoseconds_to_absolutetime(2 * NSEC_PER_SEC, &gap2);
	if (sWinStart == 0 || nowp - sWinPrev > gap2) {
		sWinStart = nowp;
		sWinN = 0;
	}
	sWinPrev = nowp;
	sWinN++;
	if ((op2_fb_perf_n % 120) == 0) {
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(nowp - sWinStart, &ns);
		uint64_t fps10 = (sWinN > 1 && ns > 0) ? (uint64_t)(sWinN - 1) * 10000000000ULL / ns : 0;
		IOLog("OP2 FB PERF: presents=%llu avg=%lluus (clean %lluus) max=%lluus fps=%llu.%llu (%u frames in %llu ms of drawing) "
		    "deferred=%llu early=%llu swapwait waits=%llu timeouts=%llu dbl=%d gw=%lluus kick=%lluus head=%lluus mid=%lluus dn=%llu copy=%lluus\n",
		    op2_fb_perf_n, op2_fb_perf_sum_us / 120, op2_fb_civac_us_sum / 120, op2_fb_perf_max_us, fps10 / 10, fps10 % 10,
		    sWinN, ns / 1000000ULL,
		    		    op2_fb_perf_deferred, op2_fb_perf_early, op2_fb_swapwait_waits, op2_fb_swapwait_timeouts,
		    (int)fDoubleBuffer, op2_perf_gw_ticks * 10 / 192 / 120, op2_perf_kick_ticks * 10 / 192 / 120,
		    op2_perf_head_ticks * 10 / 192 / 120, op2_perf_mid_ticks * 10 / 192 / 120, (unsigned long long)op2_perf_direct_n, op2_perf_copy_ticks * 10 / 192 / 120);
		op2_perf_gw_ticks = op2_perf_kick_ticks = op2_perf_head_ticks = op2_perf_mid_ticks = op2_perf_copy_ticks = op2_perf_direct_n = 0;
		if (op2_fb_damage_on() && op2_fb_dmg_frames != 0) {
			/* software path: how much of each frame was really written (segments of 1/4 row) */
			IOLog("OP2 FB DMG: %llu frames: wrote %llu of %llu segments (%llu%%), %llu frames unchanged, %llu whole, "
			    "%lluus avg hash+copy\n",
			    op2_fb_dmg_frames, op2_fb_dmg_copied, op2_fb_dmg_segs,
			    op2_fb_dmg_segs ? (op2_fb_dmg_copied * 100) / op2_fb_dmg_segs : 0,
			    op2_fb_dmg_none, op2_fb_dmg_full, op2_fb_dmg_us / op2_fb_dmg_frames);
			op2_fb_dmg_frames = op2_fb_dmg_copied = op2_fb_dmg_segs = op2_fb_dmg_none = op2_fb_dmg_full = 0;
			op2_fb_dmg_us = 0;
		}
		if (op2_fb_k60_on()) {
			uint64_t gap_us = op2_fb_k60_gap_n ? (op2_fb_k60_gap_sum / op2_fb_k60_gap_n) * 10 / 192 : 0;
			IOLog("OP2 FB KICK60: spacing avg %llu.%llu ms over %llu kicks\n", gap_us / 1000, (gap_us % 1000) / 100,
			    op2_fb_k60_gap_n);
		}
		op2_fb_k60_gap_sum = 0;
		op2_fb_k60_gap_n = 0;
		op2_fb_perf_sum_us = 0;
		op2_fb_civac_us_sum = 0;
		op2_fb_perf_max_us = 0;
		sWinStart = nowp;
		sWinN = 1;
	}
}

void
AppleCLCD::addClient(IOMobileFramebufferUserClient *client)
{
	IOLockLock(fLock);
	fClients->setObject(client);
	IOLockUnlock(fLock);
}

void
AppleCLCD::removeClient(IOMobileFramebufferUserClient *client)
{
	IOLockLock(fLock);
	unsigned int i = fClients->getNextIndexOfObject(client, 0);
	if (i != (unsigned int)-1) {
		fClients->removeObject(i);
	}
	IOLockUnlock(fLock);
}

static uint32_t
get32(const uint8_t *p, uint32_t off)
{
	uint32_t v;
	memcpy(&v, p + off, 4);
	return v;
}

/*
 * Strided non-zero sample of a surface's pixels (every 8th pixel, capped).
 * Tells "userland renders blanks" apart from "kernel copies the wrong
 * memory". Fully bounds-checked; safe for any userland-created surface.
 */
static uint32_t op2_fb_sample_nz(OP2Surface *s, uint32_t cap);

/*
 * Cheap version for the per-present "is anything drawn" check (2026-12-04): every 32nd pixel of every 32nd row,
 * stops after cap hits. At most ~2040 reads of a 1080x1920 frame (op2_fb_sample_nz: up to 32400, uncached).
 */
static uint32_t
op2_fb_sample_nz_fast(OP2Surface *s, uint32_t cap)
{
	uint32_t nz = 0;
	if (s == NULL) {
		return 0;
	}
	uintptr_t psrc = s->kernelAddress();
	uint32_t pbpe = s->bytesPerElement ? s->bytesPerElement : 4;
	if (psrc == 0 || pbpe != 4 || s->memory == NULL ||
	    s->width == 0 || s->height == 0 ||
	    (uint64_t)s->bytesPerRow < (uint64_t)s->width * 4 ||
	    (uint64_t)s->offset + (uint64_t)s->height * s->bytesPerRow > s->memory->getLength()) {
		return 0;
	}
	/*
	 * GPU path (metal>=2): the GPU writes the surface's pages behind the CPU's caches, and this check runs before the
	 * copy's op2_civac, so it read stale lines (zeros): every GPU frame looked empty and the boot splash was kept
	 * (2026-12-05, 2256 GPU frames, Apple logo on screen). Clean+invalidate each sampled line first.
	 */
	bool gpu = op2_gpu_renders();
	for (uint32_t y = 0; y < s->height; y += 32) {
		const uint32_t *row = (const uint32_t *)(psrc + s->offset + (uint64_t)y * s->bytesPerRow);
		if (gpu) {
			for (uint32_t x = 0; x < s->width; x += 32)
				__asm__ volatile("dc civac, %0" : : "r"(&row[x]) : "memory");
			__asm__ volatile("dsb sy" ::: "memory");
		}
		for (uint32_t x = 0; x < s->width; x += 32) {
			if ((row[x] & 0x00ffffff) != 0 && ++nz >= cap) {
				return nz;
			}
		}
	}
	return nz;
}

/*
 * 2026-12-14: the surface on screen, for a screenshot over the cable (bsd/dev/op2_usb.c, boot-arg op2remote=1). One
 * caller at a time (its one thread). RGB565, every div-th pixel; rows past the surface come out black.
 */
static OP2Surface *op2_fb_shot_s;
/*
 * Remote commands for the black lines (2026-12-17; op2_usb.c, only with op2remote=1). All run with the work loop's gate
 * closed, so no page is presented meanwhile:
 *   mdp            print the display chip's data supply settings
 *   mdp smp 1|0    give the pipe more line buffer / back to the start's
 *   mdp qos 1|0    memory priority and panic signals as the phone's Android sets them / back
 *   lines N [load] send the page on screen N times; each time the layer mixer's checksum (MISR) must be the same.
 *                  load 1: two threads copy memory meanwhile
 */
extern "C" void op2_fb_lines_cmd(uint32_t n, uint32_t load);
extern "C" void op2_fb_mdp_cmd(uint32_t what, uint32_t on);

static uint32_t op2_fb_smp_orig[2][15], op2_fb_wm_orig[3], op2_fb_qos_orig[16];
static bool op2_fb_mdp_saved;
#define OP2_SMP_W0(i)  op2_fb_mdpreg[(0x080 + 4 * (i)) / 4]
#define OP2_SMP_R0(i)  op2_fb_mdpreg[(0x130 + 4 * (i)) / 4]

static bool
op2_fb_mdp_ready(void)
{
	return op2_fb_mdpreg != NULL && op2_fb_vbif != NULL && op2_fb_lm0 != NULL && op2_fb_pipe != NULL &&
	       op2_fb_dsi0 != NULL && op2_fb_pp0 != NULL && op2_fb_mmcc != NULL;
}

static void
op2_fb_mdp_wait_idle(void)
{
	for (int i = 0; i < 50 && mach_absolute_time() < op2_fb_scan_end; i++) {
		IOSleep(1);
	}
}

static void
op2_fb_mdp_dump(void)
{
	char b[220];
	int k = 0;
	for (int i = 0; i < 15; i++) {
		k += snprintf(b + k, sizeof(b) - k, " %06x%s", OP2_SMP_W0(i), OP2_SMP_W0(i) == OP2_SMP_R0(i) ? "" : "!");
	}
	IOLog("OP2 FB MDP: SMP clients, blocks 0-44, last of three first:%s\n", b);
	IOLog("OP2 FB MDP: pipe WM %x %x %x QOS %x FETCH %x OPMODE %x FMT %x; PANIC ctl %x LUT %x %x robust %x; traffic %x %x; "
	    "VBIF remap %x %x %x %x sort %x %x lim %x %x %x %x\n",
	    op2_fb_pipe[0x50 / 4], op2_fb_pipe[0x54 / 4], op2_fb_pipe[0x58 / 4], op2_fb_pipe[0x6c / 4], op2_fb_pipe[0x48 / 4],
	    op2_fb_pipe[0x38 / 4], op2_fb_pipe[0x30 / 4], op2_fb_mdpreg[0x178 / 4], op2_fb_mdpreg[0x17c / 4],
	    op2_fb_mdpreg[0x180 / 4], op2_fb_mdpreg[0x184 / 4], op2_fb_mdpreg[0x1e0 / 4], op2_fb_mdpreg[0x1e4 / 4],
	    op2_fb_vbif[0x20 / 4], op2_fb_vbif[0x24 / 4], op2_fb_vbif[0x28 / 4], op2_fb_vbif[0x2c / 4], op2_fb_vbif[0x30 / 4],
	    op2_fb_vbif[0x34 / 4], op2_fb_vbif[0xb0 / 4], op2_fb_vbif[0xb4 / 4], op2_fb_vbif[0xc0 / 4], op2_fb_vbif[0xc4 / 4]);
	IOLog("OP2 FB MDP: clocks MDP rcg %x %x BYTE0 %x %x AXI %x %x; INTR en %x status %x; DSI ctrl %x status %x fifo %x ack %x "
	    "phy %x timeout %x cmdcfg %x %x trig %x clkout %x; PP line %u done-count %u\n",
	    op2_fb_mmcc[0x2040 / 4], op2_fb_mmcc[0x2044 / 4], op2_fb_mmcc[0x2120 / 4], op2_fb_mmcc[0x2124 / 4],
	    op2_fb_mmcc[0x5040 / 4], op2_fb_mmcc[0x5044 / 4], op2_fb_mdpreg[0x10 / 4], op2_fb_mdpreg[0x14 / 4],
	    op2_fb_dsi0[0x04 / 4], op2_fb_dsi0[0x08 / 4], op2_fb_dsi0[0x0c / 4], op2_fb_dsi0[0x68 / 4], op2_fb_dsi0[0xb4 / 4],
	    op2_fb_dsi0[0xc0 / 4], op2_fb_dsi0[0x3c / 4], op2_fb_dsi0[0x40 / 4], op2_fb_dsi0[0x80 / 4], op2_fb_dsi0[0xc4 / 4],
	    op2_fb_pp0[0x2c / 4] & 0xffff, op2_fb_pp0[0x28 / 4]);
}

static void
op2_fb_mdp_save(void)
{
	if (op2_fb_mdp_saved) {
		return;
	}
	for (int i = 0; i < 15; i++) {
		op2_fb_smp_orig[0][i] = OP2_SMP_W0(i);
		op2_fb_smp_orig[1][i] = OP2_SMP_R0(i);
	}
	for (int i = 0; i < 3; i++) {
		op2_fb_wm_orig[i] = op2_fb_pipe[0x50 / 4 + i];
	}
	op2_fb_qos_orig[0] = op2_fb_mdpreg[0x178 / 4];
	op2_fb_qos_orig[1] = op2_fb_mdpreg[0x17c / 4];
	op2_fb_qos_orig[2] = op2_fb_mdpreg[0x180 / 4];
	op2_fb_qos_orig[3] = op2_fb_mdpreg[0x184 / 4];
	for (int i = 0; i < 4; i++) {
		op2_fb_qos_orig[4 + i] = op2_fb_vbif[0x20 / 4 + i];
	}
	op2_fb_mdp_saved = true;
}

static void
op2_fb_smp_set(uint32_t mmb, uint32_t client)
{
	uint32_t i = mmb / 3, sh = (mmb % 3) * 8, v = (OP2_SMP_W0(i) & ~(0xffu << sh)) | (client << sh);
	OP2_SMP_W0(i) = v;
	OP2_SMP_R0(i) = v;
}

/* Line buffer: Android gives VIG0 (client 1) its two fixed blocks, 20 and 24, of 8 KB; a 32-bit line of 1080 pixels needs
 * 8640 bytes for the two lines it keeps. LK set the pipe up for 24 bits a pixel. on: those two plus two free ones, with
 * the request watermarks at a quarter, half and three quarters of it (entries of 16 bytes). */
static void
op2_fb_mdp_smp(bool on)
{
	op2_fb_mdp_save();
	op2_fb_mdp_wait_idle();
	if (!on) {
		for (int i = 0; i < 15; i++) {
			OP2_SMP_W0(i) = op2_fb_smp_orig[0][i];
			OP2_SMP_R0(i) = op2_fb_smp_orig[1][i];
		}
		for (int i = 0; i < 3; i++) {
			op2_fb_pipe[0x50 / 4 + i] = op2_fb_wm_orig[i];
		}
	} else {
		uint32_t have = 0;
		for (uint32_t m = 0; m < 44; m++) {
			have += ((OP2_SMP_W0(m / 3) >> ((m % 3) * 8)) & 0xff) == 1;
		}
		static const uint8_t pick[] = { 20, 24, 28, 29, 30, 31, 32, 33 };
		for (uint32_t i = 0; i < sizeof(pick) && have < 4; i++) {
			if (((OP2_SMP_W0(pick[i] / 3) >> ((pick[i] % 3) * 8)) & 0xff) == 0) {
				op2_fb_smp_set(pick[i], 1);
				have++;
			}
		}
		uint32_t q = have * 8192 / 16 / 4;
		op2_fb_pipe[0x50 / 4] = q;
		op2_fb_pipe[0x54 / 4] = 2 * q;
		op2_fb_pipe[0x58 / 4] = 3 * q;
		IOLog("OP2 FB MDP: smp on: the pipe has %u blocks of 8 KB, watermarks %u/%u/%u\n", have, q, 2 * q, 3 * q);
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

/* The phone's Android (device tree qcom,mdp-settings 0x117c/0x1184, qcom,mdss-vbif-qos-rt-setting <1 2 2 2>, panic
 * control bit 0 = VIG0): how urgent the display's reads are when its buffer runs low. */
static void
op2_fb_mdp_qos(bool on)
{
	static const uint32_t rt[4] = { 1, 2, 2, 2 };
	op2_fb_mdp_save();
	op2_fb_mdp_wait_idle();
	op2_fb_mdpreg[0x17c / 4] = on ? 0xffffu : op2_fb_qos_orig[1];
	op2_fb_mdpreg[0x184 / 4] = on ? 0xc000ff00u : op2_fb_qos_orig[3];
	for (int i = 0; i < 4; i++) {
		op2_fb_vbif[0x20 / 4 + i] = on ? ((op2_fb_qos_orig[4 + i] & ~3u) | rt[i]) : op2_fb_qos_orig[4 + i];
	}
	op2_fb_mdpreg[0x178 / 4] = on ? (op2_fb_qos_orig[0] | 1u) : op2_fb_qos_orig[0];
	__asm__ volatile("dsb sy" ::: "memory");
}

static volatile int op2_fb_load_run, op2_fb_load_n;
static void
op2_fb_load_thread(__unused void *param, __unused wait_result_t wr)
{
	const vm_size_t len = 4 << 20;
	uint8_t *a = (uint8_t *)IOMallocData(2 * len);
	if (a != NULL) {
		while (op2_fb_load_run) {
			memcpy(a, a + len, len);
			op2_civac((vm_offset_t)a, len);
		}
		IOFreeData(a, 2 * len);
	}
	OSDecrementAtomic(&op2_fb_load_n);
}

static void
op2_fb_lines_run(volatile uint32_t *ctl, uint32_t n, uint32_t load)
{
	uint32_t sig[8] = { 0 }, cnt[8] = { 0 }, first[8] = { 0 }, ns = 0, other = 0, nosig = 0, notdone = 0, fifo = 0, bits = 0;
	uint32_t tmin = ~0u, tmax = 0, smax = 0, sline = 0;
	uint64_t tsum = 0;
	for (uint32_t i = 0; i < n; i++) {
		op2_fb_mdp_wait_idle();
		for (int w = 0; w < 400 && (op2_fb_mdpreg[OP2_MDP_INTR_STATUS] & OP2_MDP_PP0_DONE) == 0 && i > 0; w++) {
			IODelay(50);
		}
		op2_fb_lm0[0x380 / 4] = 1u << 10;                 /* MISR: clear the status */
		__asm__ volatile("dsb sy" ::: "memory");
		op2_fb_lm0[0x380 / 4] = (1u << 8) | 1u;           /* on, one frame */
		op2_fb_kick_panel(ctl);                           /* clears PP0_DONE just before the start */
		uint64_t t0 = mach_absolute_time(), t1 = 0, tl = t0;
		uint32_t last = op2_fb_pp0[0x2c / 4] & 0xffff;
		bool done = false;
		while (mach_absolute_time() - t0 < 45ULL * 19200ULL) {
			uint64_t now = mach_absolute_time();
			uint32_t l = op2_fb_pp0[0x2c / 4] & 0xffff;
			if (l != last) {
				if (t1 == 0) {
					t1 = now;
				} else if (l > last) {
					uint32_t gap = (uint32_t)((now - tl) * 10 / 192);
					if (gap > smax) {
						smax = gap;
						sline = l;
					}
				}
				last = l;
				tl = now;
			}
			if (op2_fb_mdpreg[OP2_MDP_INTR_STATUS] & OP2_MDP_PP0_DONE) {
				done = true;
				break;
			}
			IODelay(5);
		}
		uint32_t us = (uint32_t)((mach_absolute_time() - (t1 ? t1 : t0)) * 10 / 192);
		notdone += !done;
		tmin = us < tmin ? us : tmin;
		tmax = us > tmax ? us : tmax;
		tsum += us;
		for (int w = 0; w < 100 && (op2_fb_lm0[0x380 / 4] & (1u << 9)) == 0; w++) {
			IODelay(20);
		}
		nosig += (op2_fb_lm0[0x380 / 4] & (1u << 9)) == 0;
		uint32_t v = op2_fb_lm0[0x384 / 4], e = op2_fb_dsi_errors(), k;
		fifo += e != 0;
		bits |= e;
		for (k = 0; k < ns && sig[k] != v; k++) {
		}
		if (k < ns) {
			cnt[k]++;
		} else if (ns < 8) {
			sig[ns] = v;
			first[ns] = i;
			cnt[ns++] = 1;
		} else {
			other++;
		}
	}
	op2_fb_lm0[0x380 / 4] = 0;
	char b[240];
	int len = 0;
	b[0] = '\0';
	for (uint32_t k = 0; k < ns; k++) {
		len += snprintf(b + len, sizeof(b) - len, " %08x x%u (from %u)", sig[k], cnt[k], first[k]);
	}
	IOLog("OP2 FB LINES: %u sends, load %u: %u checksums%s:%s, %u more; without a checksum %u, not done %u; DSI FIFO errors %u "
	    "(%08x); rows took %u..%u us, avg %u, longest pause %u us before line %u\n", n, load, ns, ns == 1 ? " (all the same)" : "",
	    b, other, nosig, notdone, fifo, bits, tmin, tmax, n ? (uint32_t)(tsum / n) : 0, smax, sline);
}

static IOReturn
op2_fb_lines_action(__unused OSObject *o, void *a, void *b, void *c, __unused void *d)
{
	uint32_t what = (uint32_t)(uintptr_t)a, x = (uint32_t)(uintptr_t)b, y = (uint32_t)(uintptr_t)c;
	if (what == 0) {
		op2_fb_lines_run(op2_fb_instance->fMdpCtl, x, y);
	} else if (what == 2) {
		op2_fb_mdp_smp(x != 0);
	} else if (what == 3) {
		op2_fb_mdp_qos(x != 0);
	}
	if (what != 0) {
		op2_fb_mdp_dump();
	}
	return kIOReturnSuccess;
}

static void
op2_fb_gated(uint32_t what, uint32_t x, uint32_t y)
{
	AppleCLCD *fb = op2_fb_instance;
	if (fb == NULL || !op2_fb_mdp_ready() || fb->gateLoop() == NULL) {
		IOLog("OP2 FB MDP: not ready\n");
		return;
	}
	fb->gateLoop()->runAction(op2_fb_lines_action, fb, (void *)(uintptr_t)what, (void *)(uintptr_t)x, (void *)(uintptr_t)y);
}

extern "C" void
op2_fb_lines_cmd(uint32_t n, uint32_t load)
{
	if (load) {
		op2_fb_load_run = 1;
		for (int i = 0; i < 2; i++) {
			thread_t th;
			if (kernel_thread_start(op2_fb_load_thread, NULL, &th) == KERN_SUCCESS) {
				OSIncrementAtomic(&op2_fb_load_n);
				thread_deallocate(th);
			}
		}
		IOSleep(50);
	}
	op2_fb_gated(0, n == 0 ? 60 : n > 120 ? 120 : n, load);
	op2_fb_load_run = 0;
	for (int i = 0; i < 100 && op2_fb_load_n > 0; i++) {
		IOSleep(10);
	}
}

extern "C" void
op2_fb_mdp_cmd(uint32_t what, uint32_t on)
{
	op2_fb_gated(what, on, 0);
}

extern "C" int op2_fb_shot_begin(uint32_t *id, uint32_t *w, uint32_t *h);
extern "C" void op2_fb_shot_row(uint32_t y, uint32_t div, uint16_t *out, uint32_t n);
extern "C" void op2_fb_shot_end(void);

/*
 * watch SECS (remote command, 2026-12-17, black lines): is the picture in memory right when the panel gets it? The cores
 * are slow (a whole page took up to 226 ms here), so an eighth of a page at a time, the eighths in turn: copied right
 * after the kick, copied again once its last row has left; a difference is something the panel may have shown. A page
 * whose copies came too late is thrown away. The first copy is searched for thin black bars: 48 pixels or more, at most
 * 24 rows high, between rows that are not black there. Vertical ones too (48 rows
 * or more). Rows read again only after the transfer's end do not count: the page is free then. The first part with a bar is
 * kept for "shot" (the rest grey).
 */
extern "C" void op2_fb_watch_cmd(uint32_t secs);
#define OP2_WATCH_ROWS 240u
static uint8_t *op2_fb_bad;
static bool op2_fb_bad_full;
static uint32_t op2_fb_bad_y0, op2_fb_bad_off;

/* The pages' own kernel mapping is not cached: 2 MB took 21 ms to read. A cached one of the carveout, only read here and
 * cleaned and invalidated before each read, so it holds no dirty line. */
extern "C" vm_offset_t io_map(vm_map_offset_t phys_addr, vm_size_t size, unsigned int flags);
static uintptr_t
op2_fb_watch_map(uint64_t phys)
{
	static uintptr_t va;
	if (phys < OP2_CARVEOUT_BASE || phys + 1920 * 4352 > OP2_CARVEOUT_BASE + OP2_CARVEOUT_SIZE) {
		return 0;
	}
	if (va == 0) {
		va = io_map(OP2_CARVEOUT_BASE, OP2_CARVEOUT_SIZE, 0x2 /* VM_WIMG_COPYBACK: coherent, cached */);
	}
	return va != 0 ? va + (uintptr_t)(phys - OP2_CARVEOUT_BASE) : 0;
}

/* returns the rows copied before `until` (0: no limit, all) */
static uint32_t
op2_fb_watch_copy(uint32_t *dst, uintptr_t src, uint32_t bpr, uint64_t until)
{
	uint32_t in_time = 0;
	op2_civac((vm_offset_t)src, (vm_size_t)bpr * OP2_WATCH_ROWS);
	for (uint32_t y = 0; y < OP2_WATCH_ROWS; y++) {
		memcpy(dst + y * 1080, (const void *)(src + (uint64_t)y * bpr), 1080 * 4);
		in_time += until == 0 || mach_absolute_time() < until;
	}
	return in_time;
}

/* longest run in row b that is black there and not black in row a: start in *x0 */
static uint32_t
op2_fb_black_run(const uint32_t *a, const uint32_t *b, uint32_t w, uint32_t *x0)
{
	uint32_t best = 0, run = 0;
	for (uint32_t x = 0; x < w; x++) {
		if ((b[x] & 0x00ffffff) == 0 && (a[x] & 0x00f0f0f0) != 0) {
			if (++run > best) {
				best = run;
				*x0 = x + 1 - run;
			}
		} else {
			run = 0;
		}
	}
	return best;
}

/*
 * film SECS / filmsend (remote commands, 2026-12-17): every page sent to the panel, as drawn, small: each 8th row and 4th
 * pixel (270 x 240, RGB565), copied right after its kick, 180 pages at most. About 2 ms a page, so 60 fps goes on. For
 * rows of a list that are black for a moment (camera, 17 December 19:57). Then op2_usb.c sends them as small shots.
 * film SECS 1: each row is copied when the panel reads it (30 rows at a time), not right after the kick: shows what is
 * drawn into the page during its transfer. The plain film of 20:28 was clean while the camera saw black rows.
 */
#define OP2_FILM_MAX 180u
#define OP2_FILM_W   270u
#define OP2_FILM_H   240u
extern "C" void op2_fb_film_cmd(uint32_t secs, uint32_t beam);
extern "C" const uint16_t *op2_fb_film_get(uint32_t n, uint32_t *ms);
static uint16_t *op2_fb_film[OP2_FILM_MAX];
static uint32_t op2_fb_film_ms[OP2_FILM_MAX];
static volatile uint32_t op2_fb_film_n;

extern "C" const uint16_t *
op2_fb_film_get(uint32_t n, uint32_t *ms)
{
	if (n >= op2_fb_film_n) {
		return NULL;
	}
	*ms = op2_fb_film_ms[n];
	return op2_fb_film[n];
}

extern "C" void
op2_fb_film_cmd(uint32_t secs, uint32_t beam)
{
	uint32_t n = 0, missed = 0, late = 0, behind = 0;
	op2_fb_film_n = 0;
	for (uint32_t i = 0; i < OP2_FILM_MAX; i++) {
		if (op2_fb_film[i] == NULL) {
			op2_fb_film[i] = (uint16_t *)IOMallocData(OP2_FILM_W * OP2_FILM_H * 2);
		}
		if (op2_fb_film[i] == NULL) {
			IOLog("OP2 FB FILM: no memory\n");
			return;
		}
	}
	uint32_t seq = op2_fb_xf_seq;
	uint64_t start = mach_absolute_time(), t_end = start + (uint64_t)secs * 19200000ULL, worst = 0;
	while (mach_absolute_time() < t_end && n < OP2_FILM_MAX) {
		uint32_t q = op2_fb_xf_seq;
		if (q == seq || (q & 1)) {
			IOSleep(1);
			continue;
		}
		missed += (q - seq) / 2 - 1;
		seq = q;
		uint64_t phys, xs, xe, t0 = mach_absolute_time();
		bool counted;
		if (!op2_fb_transfer(&phys, &xs, &xe, &counted)) {
			continue;
		}
		uintptr_t src = op2_fb_watch_map(phys);
		uint32_t bpr = op2_fb_pipe != NULL ? op2_fb_pipe[0x24 / 4] & 0xffff : 0;
		if (src == 0 || bpr < 1080 * 4 || bpr > 4352) {
			continue;
		}
		uint16_t *d = op2_fb_film[n];
		bool follow = beam && counted && xe > xs;
		for (uint32_t y = 0; y < OP2_FILM_H; y++) {
			if (follow && y % 30 == 0) {
				uint64_t at = xs + (xe - xs) * y / OP2_FILM_H, nowy = mach_absolute_time();
				if (nowy > at + 28800) {          /* 1.5 ms: this part was copied after the panel read it */
					behind++;
				}
				while (nowy < at) {
					if (at - nowy > 28800) {
						IOSleep(1);
					} else {
						delay(50);
					}
					nowy = mach_absolute_time();
				}
			}
			const uint32_t *px = (const uint32_t *)(src + (uint64_t)(y * 8 + 4) * bpr);
			op2_civac((vm_offset_t)px, 1080 * 4);
			for (uint32_t x = 0; x < OP2_FILM_W; x++) {
				uint32_t v = px[x * 4 + 2];
				*d++ = (uint16_t)(((v >> 8) & 0xf800) | ((v >> 5) & 0x07e0) | ((v >> 3) & 0x001f));
			}
		}
		uint64_t t1 = mach_absolute_time();
		worst = t1 - t0 > worst ? t1 - t0 : worst;
		if (counted && t1 > xe + (follow ? 19200 : 0)) {
			late++;         /* may already be the next picture: not kept */
			continue;
		}
		op2_fb_film_ms[n++] = (uint32_t)((t0 - start) / 19200);
		op2_fb_film_n = n;
	}
	IOLog("OP2 FB FILM: %u pages kept in %llu ms%s, %u missed, %u too late, %u parts behind, a copy at most %llu us\n", n,
	    (mach_absolute_time() - start) / 19200, beam ? " as the panel read them" : "", missed, late, behind,
	    worst * 10 / 192);
}

extern "C" void
op2_fb_watch_cmd(uint32_t secs)
{
	const vm_size_t len = OP2_WATCH_ROWS * 1080 * 4;
	static uint32_t *one, *two;
	if (one == NULL) {
		one = (uint32_t *)IOMallocData(len);
		two = (uint32_t *)IOMallocData(len);
		op2_fb_bad = (uint8_t *)IOMallocData(len);
	}
	if (one == NULL || two == NULL || op2_fb_bad == NULL) {
		return;
	}
	op2_fb_bad_full = false;
	uint32_t seq = op2_fb_xf_seq, pages = 0, changed = 0, bars = 0, logged = 0, late = 0, band = 0, rows = 0, vbars = 0, seams = 0, seen[8] = { 0 };
	uint64_t t_end = mach_absolute_time() + (uint64_t)secs * 19200000ULL, sum = 0, worst = 0;
	while (mach_absolute_time() < t_end) {
		if (op2_fb_xf_seq == seq || (op2_fb_xf_seq & 1)) {
			IODelay(50);
			if (mach_absolute_time() - op2_fb_last_kick > 384000ULL) {
				IOSleep(1);             /* nothing for 20 ms: idle screen */
			}
			continue;
		}
		seq = op2_fb_xf_seq;
		uint64_t phys, xs, xe;
		bool counted;
		if (!op2_fb_transfer(&phys, &xs, &xe, &counted) || !counted) {
			continue;
		}
		OP2Surface *s = NULL;
		for (int i = 0; i < 4 && s == NULL; i++) {      /* the kick comes a little before last_shown */
			s = op2_surface_copy(op2_fb_last_shown);
			IOPhysicalLength seg = 0;
			if (s != NULL && (s->memory == NULL || s->kernelAddress() == 0 || s->width != 1080 || s->height != 1920 ||
			    s->bytesPerRow > 4352 || s->memory->getPhysicalSegment(0, &seg) != phys)) {
				s->release();
				s = NULL;
				IODelay(200);
			}
		}
		if (s == NULL) {
			continue;
		}
		uint32_t y0 = (band++ & 7) * OP2_WATCH_ROWS, bpr = (uint32_t)s->bytesPerRow;
		uintptr_t src = op2_fb_watch_map(phys);
		if (src == 0) {
			s->release();
			continue;
		}
		src += s->offset + (uint64_t)y0 * bpr;
		uint64_t first = xs + OP2_FB_XFER_TICKS * y0 / 1920, past = xs + OP2_FB_XFER_TICKS * (y0 + OP2_WATCH_ROWS) / 1920 + 3840;
		uint64_t t0 = mach_absolute_time();
		op2_fb_watch_copy(one, src, bpr, 0);
		uint64_t t1 = mach_absolute_time();
		sum += t1 - t0;
		worst = t1 - t0 > worst ? t1 - t0 : worst;
		if (t1 > xe) {
			late++;
			s->release();
			continue;
		}
		/* 2026-12-17, second version: a copy made after the first row left cannot show a change, but the search for
		 * bars needs only an unchanged page (until xe). At 60 fps the top quarter was never in time before. */
		uint32_t valid = 0;
		seen[y0 / OP2_WATCH_ROWS]++;
		if (t1 <= first) {
			while (mach_absolute_time() < past) {
				IODelay(50);
			}
			valid = op2_fb_watch_copy(two, src, bpr, xe + 4800);   /* the hold lets go 0.3 ms after the end */
		}
		rows += valid;
		bool reused = op2_fb_xf_seq != seq && mach_absolute_time() > op2_fb_scan_end;
		uint32_t id = s->id;
		s->release();
		pages++;
		uint32_t diff = 0, d0 = 0, d1 = 0;
		for (uint32_t y = 0; y < valid; y++) {
			if (memcmp(one + y * 1080, two + y * 1080, 1080 * 4) != 0) {
				if (diff++ == 0) {
					d0 = y;
				}
				d1 = y;
			}
		}
		changed += diff != 0;
		if (diff != 0 && logged < 60) {
			logged++;
			IOLog("OP2 FB WATCH: surface %u changed while it was sent: %u rows, %u..%u%s\n", id, diff, y0 + d0, y0 + d1,
			    reused ? " (next page already going)" : "");
		}
		for (uint32_t y = 1; y < OP2_WATCH_ROWS; y++) {
			uint32_t x0 = 0, l = op2_fb_black_run(one + (y - 1) * 1080, one + y * 1080, 1080, &x0);
			if (l < 48) {
				continue;
			}
			for (uint32_t h = 1; h <= 24 && y + h < OP2_WATCH_ROWS; h++) {   /* bright again under the bar? */
				uint32_t lit = 0;
				for (uint32_t x = x0; x < x0 + l; x++) {
					lit += (one[(y + h) * 1080 + x] & 0x00f0f0f0) != 0;
				}
				if (lit * 10 < l * 9) {
					continue;
				}
				bars++;
				if (logged < 60) {
					logged++;
					IOLog("OP2 FB WATCH: black bar on surface %u: rows %u..%u, x %u..%u (above %08x, below %08x)%s\n", id,
					    y0 + y, y0 + y + h - 1, x0, x0 + l - 1, one[(y - 1) * 1080 + x0 + l / 2],
					    one[(y + h) * 1080 + x0 + l / 2],
					    valid <= y || (two[y * 1080 + x0 + l / 2] & 0xffffff) == 0 ? "" : " gone once it was sent");
				}
				if (!op2_fb_bad_full) {
					memcpy(op2_fb_bad, one, len);
					op2_fb_bad_y0 = y0;
					op2_fb_bad_off = y & 1;
					op2_fb_bad_full = true;
				}
				y += h;
				break;
			}
		}
		/* dark seams: 1 to 4 rows (or columns), 40 pixels or longer, less than half as bright as both sides, which are
		 * about equally bright */
#define OP2_LUM(p) (((p) & 0xff) + (((p) >> 8) & 0xff) + (((p) >> 16) & 0xff))
		static uint16_t lum[OP2_WATCH_ROWS][1080];
		for (uint32_t i = 0; i < OP2_WATCH_ROWS * 1080; i++) {
			lum[i / 1080][i % 1080] = (uint16_t)OP2_LUM(one[i]);
		}
		for (uint32_t vert = 0; vert < 2; vert++) {
			uint32_t n1 = vert ? 1080 : OP2_WATCH_ROWS, n2 = vert ? OP2_WATCH_ROWS : 1080;
			for (uint32_t h = 1; h <= 4; h++) {
				for (uint32_t i = 1; i + h < n1; i++) {
					uint32_t len2 = 0;
					for (uint32_t j = 0; j < n2; j++) {
						uint32_t a = vert ? lum[j][i - 1] : lum[i - 1][j], b = vert ? lum[j][i] : lum[i][j],
						    e = vert ? lum[j][i + h - 1] : lum[i + h - 1][j], c = vert ? lum[j][i + h] : lum[i + h][j];
						uint32_t d = a > c ? a - c : c - a;
						len2 = (a >= 48 && b * 2 < a && e * 2 < c && d * 4 < a) ? len2 + 1 : 0;
						if (len2 != 40) {
							continue;
						}
						seams++;
						if (logged < 60) {
							logged++;
							IOLog("OP2 FB WATCH: dark %s on surface %u: %u wide at %s %u, from %s %u (beside %u, inside %u, beside %u)\n",
							    vert ? "column" : "row", id, h, vert ? "x" : "y", vert ? i : y0 + i, vert ? "y" : "x",
							    vert ? y0 + j - 39 : j - 39, a, b, c);
						}
						if (!op2_fb_bad_full) {
							memcpy(op2_fb_bad, one, len);
							op2_fb_bad_y0 = y0;
							op2_fb_bad_off = vert ? 0 : (y0 + i) & 1;
							op2_fb_bad_full = true;
						}
					}
				}
			}
		}
		static uint16_t run[1080];
		bzero(run, sizeof(run));
		for (uint32_t y = 0; y < OP2_WATCH_ROWS; y++) {
			const uint32_t *b = one + y * 1080;
			for (uint32_t x = 1; x < 1080; x++) {
				if ((b[x] & 0xffffff) != 0 || (b[x - 1] & 0xf0f0f0) == 0) {
					run[x] = 0;
					continue;
				}
				if (++run[x] != 48) {
					continue;
				}
				uint32_t h = 1;
				while (h <= 24 && x + h < 1080 && (b[x + h] & 0xf0f0f0) == 0) {
					h++;
				}
				if (h > 24 || x + h >= 1080) {
					continue;
				}
				vbars++;
				if (logged < 60) {
					logged++;
					IOLog("OP2 FB WATCH: vertical black bar on surface %u: x %u..%u, rows %u and up (left %08x, right %08x)\n", id, x,
					    x + h - 1, y0 + y - 47, b[x - 1], b[x + h]);
				}
				if (!op2_fb_bad_full) {
					memcpy(op2_fb_bad, one, len);
					op2_fb_bad_y0 = y0;
					op2_fb_bad_off = 0;
					op2_fb_bad_full = true;
				}
			}
		}
	}
	IOLog("OP2 FB WATCH: dark seams %u; parts seen, top to bottom: %u %u %u %u %u %u %u %u\n", seams, seen[0], seen[1], seen[2],
	    seen[3], seen[4], seen[5], seen[6], seen[7]);
	IOLog("OP2 FB WATCH: %u parts of pages (%u rows compared) in %u s: %u changed while being sent, %u black bars, %u vertical; %u more too late; a copy "
	    "takes %llu us, at most %llu%s\n", pages, rows, secs, changed, bars, vbars, late, pages + late ? sum * 10 / 192 / (pages + late) : 0,
	    worst * 10 / 192, op2_fb_bad_full ? "; one kept for shot" : "");
}

extern "C" int
op2_fb_shot_begin(uint32_t *id, uint32_t *w, uint32_t *h)
{
	if (op2_fb_bad_full) {          /* watch kept a page: that one, once */
		*id = 9999;
		*w = 1080;
		*h = 1920;
		return 0;
	}
	OP2Surface *s = op2_surface_copy(op2_fb_last_shown);
	if (s == NULL) {
		return -1;
	}
	if (s->memory == NULL || s->kernelAddress() == 0 || s->bytesPerRow < s->width * 4 ||
	    s->offset + (uint64_t)s->height * s->bytesPerRow > s->memory->getLength()) {
		s->release();
		return -1;
	}
	op2_fb_shot_s = s;
	*id = s->id;
	*w = s->width;
	*h = s->height;
	return 0;
}

extern "C" void
op2_fb_shot_row(uint32_t y, uint32_t div, uint16_t *out, uint32_t n)
{
	OP2Surface *s = op2_fb_shot_s;
	if (op2_fb_bad_full && s == NULL) {
		uint32_t yy = y * div + op2_fb_bad_off;
		bool in = yy >= op2_fb_bad_y0 && yy < op2_fb_bad_y0 + OP2_WATCH_ROWS;
		const uint32_t *px = (const uint32_t *)op2_fb_bad + (in ? yy - op2_fb_bad_y0 : 0) * 1080;
		for (uint32_t i = 0; i < n; i++) {
			uint32_t p = !in ? 0x808080 : i * div < 1080 ? px[i * div] : 0;
			out[i] = (uint16_t)(((p >> 8) & 0xf800) | ((p >> 5) & 0x07e0) | ((p >> 3) & 0x001f));
		}
		return;
	}
	if (s == NULL || y * div >= s->height) {
		bzero(out, n * sizeof(*out));
		return;
	}
	const uint32_t *px = (const uint32_t *)(s->kernelAddress() + s->offset + (uint64_t)(y * div) * s->bytesPerRow);
	for (uint32_t i = 0; i < n; i++) {
		uint32_t p = i * div < s->width ? px[i * div] : 0;   /* BGRA */
		out[i] = (uint16_t)(((p >> 8) & 0xf800) | ((p >> 5) & 0x07e0) | ((p >> 3) & 0x001f));
	}
}

extern "C" void
op2_fb_shot_end(void)
{
	if (op2_fb_shot_s == NULL) {
		op2_fb_bad_full = false;
	}
	OSSafeReleaseNULL(op2_fb_shot_s);
}

/*
 * 2026-12-08 (greyprobe): what color is the grey Hello? The 3 most common colors on a 16x16 grid of the shown frame
 * plus its centre pixel (BGRA as 0xAARRGGBB). First 10 drawn frames, every 600th, 3 after each "display on" from iOS.
 * Console + kept log (40 lines). op2colorprobe=0 off.
 */
static volatile uint32_t op2_fb_color_burst = 0;

static void
op2_fb_color_probe(OP2Surface *s, uint64_t pc, uint32_t nz)
{
	static int sOn = -1;
	static uint32_t sDrawn = 0, sKept = 0;
	if (sOn < 0) {
		sOn = 1;
		PE_parse_boot_argn("op2colorprobe", &sOn, sizeof(sOn));
	}
	if (!sOn || s == NULL || nz == 0) {
		return;
	}
	sDrawn++;
	bool burst = op2_fb_color_burst > 0;
	if (!(sDrawn <= 10 || (sDrawn % 600) == 0 || burst)) {
		return;
	}
	if (burst) {
		op2_fb_color_burst--;
	}
	uintptr_t ps = s->kernelAddress();
	if (ps == 0 || s->bytesPerElement != 4 || s->memory == NULL || s->width < 16 || s->height < 16 ||
	    (uint64_t)s->offset + (uint64_t)s->height * s->bytesPerRow > s->memory->getLength()) {
		return;
	}
	uint32_t col[8] = { 0 }, cnt[8] = { 0 }, ncol = 0, other = 0;
	for (uint32_t gy = 0; gy < 16; gy++) {
		const uint32_t *row = (const uint32_t *)(ps + s->offset + (uint64_t)(gy * s->height / 16 + s->height / 32) * s->bytesPerRow);
		for (uint32_t gx = 0; gx < 16; gx++) {
			const uint32_t *px = &row[gx * s->width / 16 + s->width / 32];
			__asm__ volatile("dc civac, %0\n dsb sy" : : "r"(px) : "memory");
			uint32_t v = *px;
			uint32_t i;
			for (i = 0; i < ncol && col[i] != v; i++) {
			}
			if (i < ncol) {
				cnt[i]++;
			} else if (ncol < 8) {
				col[ncol] = v;
				cnt[ncol++] = 1;
			} else {
				other++;
			}
		}
	}
	for (uint32_t a = 0; a < ncol; a++) {        /* top 3 first */
		for (uint32_t b = a + 1; b < ncol; b++) {
			if (cnt[b] > cnt[a]) {
				uint32_t t = cnt[a]; cnt[a] = cnt[b]; cnt[b] = t;
				t = col[a]; col[a] = col[b]; col[b] = t;
			}
		}
	}
	const uint32_t *cp = (const uint32_t *)(ps + s->offset + (uint64_t)(s->height / 2) * s->bytesPerRow) + s->width / 2;
	__asm__ volatile("dc civac, %0\n dsb sy" : : "r"(cp) : "memory");
	uint64_t t_ms = mach_absolute_time() / 19200ULL;
	char line[200];
	snprintf(line, sizeof(line), "OP2 FB COLOR: %llu.%03llu s frame %u (present %llu%s) %ux%u: %08x x%u %08x x%u %08x x%u, %u more colors, centre %08x",
	    t_ms / 1000, t_ms % 1000, sDrawn, pc, burst ? ", after display on" : "", s->width, s->height,
	    col[0], cnt[0], ncol > 1 ? col[1] : 0, ncol > 1 ? cnt[1] : 0, ncol > 2 ? col[2] : 0, ncol > 2 ? cnt[2] : 0,
	    (ncol > 3 ? ncol - 3 : 0) + other, *cp);
	IOLog("%s\n", line);
	if (++sKept <= 40) {
		op2_keep("%s", line);
	}
}

static uint32_t
op2_fb_sample_nz(OP2Surface *s, uint32_t cap)
{
	uint32_t nz = 0;
	if (s == NULL) {
		return 0;
	}
	uintptr_t psrc = s->kernelAddress();
	uint32_t pbpe = s->bytesPerElement ? s->bytesPerElement : 4;
	if (psrc == 0 || pbpe != 4 || s->memory == NULL ||
	    s->width == 0 || s->height == 0 ||
	    (uint64_t)s->bytesPerRow < (uint64_t)s->width * 4 ||
	    (uint64_t)s->offset + (uint64_t)s->height * s->bytesPerRow > s->memory->getLength()) {
		return 0;
	}
	for (uint32_t y = 0; y < s->height && nz <= cap; y += 8) {
		const uint32_t *row = (const uint32_t *)(psrc + s->offset +
		    (uint64_t)y * s->bytesPerRow);
		for (uint32_t x = 0; x < s->width; x += 8) {
			if ((row[x] & 0x00ffffff) != 0 && ++nz > cap) {
				break;
			}
		}
	}
	return nz;
}

/*
 * Bottom-half non-zero sample (rows height/2..height, every 8th pixel).
 * Catches the "bottom half flashes black" frame: top half rendered, bottom
 * half still zeros because the GPU had not finished when we scanned out.
 * Same bounds discipline as op2_fb_sample_nz.
 */
static uint32_t
op2_fb_sample_nz_bottom(OP2Surface *s, uint32_t cap)
{
	uint32_t nz = 0;
	if (s == NULL) {
		return 0;
	}
	uintptr_t psrc = s->kernelAddress();
	uint32_t pbpe = s->bytesPerElement ? s->bytesPerElement : 4;
	if (psrc == 0 || pbpe != 4 || s->memory == NULL ||
	    s->width == 0 || s->height == 0 ||
	    (uint64_t)s->bytesPerRow < (uint64_t)s->width * 4 ||
	    (uint64_t)s->offset + (uint64_t)s->height * s->bytesPerRow > s->memory->getLength()) {
		return 0;
	}
	for (uint32_t y = s->height / 2; y < s->height && nz <= cap; y += 8) {
		const uint32_t *row = (const uint32_t *)(psrc + s->offset +
		    (uint64_t)y * s->bytesPerRow);
		for (uint32_t x = 0; x < s->width; x += 8) {
			if ((row[x] & 0x00ffffff) != 0 && ++nz > cap) {
				break;
			}
		}
	}
	return nz;
}

static uint64_t op2_fb_present_no_target;
static uint64_t op2_fb_direct_cur;   /* pipe SRC0 set by direct scanout, 0 = copy mode */

/*
 * Swap records the latest frame submitted by userland (IOMobileFramebufferSwapEnd).
 */
void
AppleCLCD::swap(const uint8_t *rec)
{
	op2_fb_swap_count++;
	if (op2_fb_swap_count <= 8 || (op2_fb_swap_count % 100) == 0) {
		IOLog("OP2 FB: swap %llu (id50=%u, s54=%u, mask104=0x%x)\n",
		    op2_fb_swap_count, get32(rec, OP2_FB_SWAP_ID_OFF),
		    get32(rec, 0x54), get32(rec, 0x104));
	}
	if (op2_fb_swap_count <= 10 || (op2_fb_swap_count % 30) == 0) {
		setProperty("OP2SwapCount", op2_fb_swap_count, 64);
	}

	IOLockLock(fLock);
	memcpy(fPending, rec, OP2_FB_SWAP_REC_SIZE);
	fDirty = true;
	fLastSwapEndID = get32(rec, OP2_FB_SWAP_ID_OFF);
	IOLockUnlock(fLock);
	if (fPresentNow != NULL && fFlushTicks <= 1) {
		fPresentNow->setTimeoutUS(1);
	}
}

/*
 * Present active swap layers to the physical panel memory.
 *
 * In iOS 12 (iPhone 6 Plus, n56ap, 16H81), the swap record structure passed to
 * IOMobileFramebufferSwapEnd (selector 5, size 0x278) layout is:
 *   rec + 0x40: swap ID
 *   rec + 0x44: layer 0 surface ID (fallback 0x54)
 *   rec + 0x48: layer 1 surface ID (fallback 0x58)
 *   rec + 0x4c: layer 2 surface ID (fallback 0x5c)
 *   rec + 0x50: layer 0 source rect (int sx, sy, w, h)
 *   rec + 0xc8: layer enable bitmask (fallback 0x104)
 */
/*
 * VIG0 hardware downscale (MDP5 phase-step scaler): fetch a full 1242x2208
 * Retina surface and scale it to the 1080x1920 panel in the display pipe.
 * Zero CPU copy. Returns true when the pipe was programmed (caller skips the
 * CPU copy/flip); false selects the legacy CPU path (and switches the scaler
 * back off if a previous frame had turned it on).
 * Preconditions are verified at runtime every frame: boot-arg on, VIG pipe,
 * physically contiguous surface covering the whole frame, pipe OUT_SIZE
 * already the panel size. Register map: MDP5 VIG pipe +0x00 SRC_SIZE,
 * +0x04 SRC_IMG_SIZE, +0x0C OUT_SIZE, +0x14 SRC0, +0x24 STRIDE, +0x204
 * SCALE_CONFIG (X_EN|Y_EN + bilinear all components), +0x210/0x214
 * PHASE_STEP = 2^21 * src/dst per axis (Linux mdp5 calc_phase_step).
 */
/*
 * High-Quality Bilinear Subpixel Downsampler (1242x2208 -> 1080x1920):
 * 1080 = 54 blocks of 20 pixels; 1242 = 54 blocks of 23 pixels.
 * Uses exact fixed-point subpixel weights (w0 + w1 = 256) across color channels.
 * Bilinear area filtering eliminates aliasing, shimmering, and jagged edges.
 */
static inline __unused uint32_t   /* kept for reference; the per-frame CPU path must not blend */
op2_blend_pixel(uint32_t p0, uint32_t p1, uint32_t w0, uint32_t w1)
{
	uint32_t rb0 = p0 & 0x00FF00FFu;
	uint32_t ag0 = (p0 >> 8) & 0x00FF00FFu;
	uint32_t rb1 = p1 & 0x00FF00FFu;
	uint32_t ag1 = (p1 >> 8) & 0x00FF00FFu;
	uint32_t rb = ((rb0 * w0 + rb1 * w1) >> 8) & 0x00FF00FFu;
	uint32_t ag = (((ag0 * w0 + ag1 * w1) >> 8) & 0x00FF00FFu) << 8;
	return rb | ag;
}

static bool
op2_fb_try_hwscale(AppleCLCD *fb, OP2Surface *s, uint64_t direct_phys, uint64_t segLen)
{
	static int32_t sHwScale = -1;   /* -1 = boot-arg not yet parsed */
	if (sHwScale < 0) {
		uint32_t hw = 0;   /* Default 0: hardware scaler requires source inside LK carveout */
		PE_parse_boot_argn("op2fb_hwscale", &hw, sizeof(hw));
		sHwScale = (hw != 0) ? 1 : 0;
	}
	if (sHwScale <= 0) {
		return false;
	}
	bool want = (sHwScale != 0 && fb->fPipeHasScaler && s != NULL &&
	    s->width == 1242 && s->height == 2208 && fb->fActivePipe != NULL);
	uint32_t outSize = 0;
	if (want) {
		outSize = fb->fActivePipe[0x0C / 4];
		if (outSize != (uint32_t)(((uint64_t)fb->fHeight << 16) | fb->fWidth))
			want = false;
	}
	uint64_t frameLen = 0;
	if (want) {
		if (s->bytesPerRow < (uint64_t)s->width * 4)
			want = false;
		else {
			frameLen = (uint64_t)s->bytesPerRow * s->height;
			if (direct_phys == 0 || s->offset + frameLen > segLen)
				want = false;
			/*
			 * Qualcomm MSM8994 MDP5 hardware pipe DMA can ONLY access memory within
			 * the Little Kernel continuous splash carveout window (0x03400000 to 0x05600000).
			 * Fetching from general DRAM causes MDP5 AXI bus faults / underflows,
			 * wedging DSI command transfers and leaving the physical panel frozen.
			 */
			if (direct_phys < OP2_CARVEOUT_BASE || (direct_phys + s->offset + frameLen) > (OP2_CARVEOUT_BASE + OP2_CARVEOUT_SIZE))
				want = false;
		}
	}
	if (!want) {
		if (op2_fb_hwscale_active) {
			fb->fActivePipe[0x204 / 4] = 0;
			op2_fb_hwscale_active = false;
		}
		return false;
	}
	/* Cache-clean the GPU-written source so the pipe fetches fresh pixels. */
	if (s->memory != NULL && s->offset < s->memory->getLength()) {
		uint64_t len = frameLen;
		if (s->offset + len > s->memory->getLength())
			len = s->memory->getLength() - s->offset;
		uintptr_t src = s->kernelAddress();
		if (src != 0 && op2_gpu_renders())
			op2_civac((vm_offset_t)(src + s->offset), (vm_size_t)len);
	}
	/*
	 * Isolation mode (op2fb_hwscale=2): 1:1 direct fetch of the surface's
	 * top-left 1080x1920 with the scaler OFF. If the panel refreshes with a
	 * cropped image, the pipe reads GPU memory fine and the scaler block is
	 * at fault; if it stays stale, the pipe cannot read this memory at all.
	 */
	{
		static int32_t sHwScaleMode = 0;    /* 1 = downscale, 2 = 1:1 fetch test */
		if (sHwScaleMode == 0) {
			uint32_t m = 1;
			PE_parse_boot_argn("op2fb_hwscale", &m, sizeof(m));
			sHwScaleMode = (m == 2) ? 2 : 1;
		}
		if (sHwScaleMode == 2) {
			fb->fActivePipe[0x204 / 4] = 0;   /* scaler off */
			fb->fActivePipe[0x00 / 4] = (uint32_t)(((uint64_t)fb->fHeight << 16) | fb->fWidth);
			fb->fActivePipe[0x04 / 4] = (uint32_t)(((uint64_t)fb->fHeight << 16) | fb->fWidth);
			fb->fActivePipe[0x14 / 4] = (uint32_t)(direct_phys + s->offset);
			fb->fActivePipe[0x24 / 4] = (uint32_t)s->bytesPerRow;
			op2_fb_hwscale_active = false;
			op2_fb_direct_cur = direct_phys + s->offset;
			static uint32_t sFetchLogged = 0;
			if (++sFetchLogged <= 5 || (sFetchLogged % 60) == 0) {
				IOLog("OP2 FB: VIG0 1:1 direct fetch surf %u at 0x%llx (%ux%u stride %u, switch #%u)\n",
				    s->id, direct_phys + s->offset, s->width, s->height, s->bytesPerRow, sFetchLogged);
			}
			return true;
		}
	}
	fb->fActivePipe[0x00 / 4] = (uint32_t)(((uint64_t)s->height << 16) | s->width);
	fb->fActivePipe[0x04 / 4] = (uint32_t)(((uint64_t)s->height << 16) | s->width);
	fb->fActivePipe[0x14 / 4] = (uint32_t)(direct_phys + s->offset);
	fb->fActivePipe[0x24 / 4] = (uint32_t)s->bytesPerRow;
	{
		uint32_t step = (uint32_t)(((uint64_t)(1u << 21) * 1242) / 1080);
		fb->fActivePipe[0x210 / 4] = step;
		fb->fActivePipe[0x214 / 4] = step;
		/*
		 * NOTE (evening): programming the C12 steps (0x218/0x21C) and the
		 * init phases (0x220-0x22C) wedged the pipe on MSM8994 (no frames,
		 * userland parked). The C03 steps alone drive the panel correctly,
		 * verified live. Leave the rest at reset/LK values.
		 */
	}
	fb->fActivePipe[0x204 / 4] = 0x00055153u;   /* X_EN|Y_EN, bilinear all components */
	op2_fb_hwscale_active = true;
	op2_fb_hwscale_count++;
	op2_fb_direct_cur = direct_phys + s->offset;
	static uint32_t sHwScaleLogged = 0;
	if (++sHwScaleLogged <= 5 || (sHwScaleLogged % 60) == 0) {
		IOLog("OP2 FB: VIG0 hardware downscale surf %u at 0x%llx (%ux%u stride %u, switch #%u)\n",
		    s->id, direct_phys + s->offset, s->width, s->height, s->bytesPerRow, sHwScaleLogged);
	}
	return true;
}

void
AppleCLCD::present(const uint8_t *rec)
{
	uint64_t pEntryT = mach_absolute_time();
	uint64_t pc = ++op2_fb_present_count;
	memcpy(op2_fb_last_rec, rec, sizeof(op2_fb_last_rec));
	op2_fb_last_pc = pc;
	if (!fConsolePaused) {
		int quiet = 0;
		fConsolePaused = true;
		if (PE_parse_boot_argn("op2fb_noconsole", &quiet, sizeof(quiet)) && quiet != 0) {
			PE_Video video;
			PE_current_console(&video);
			PE_initialize_console(&video, kPEDisableScreen);
		}
	}

	uint32_t mask = get32(rec, 0xc8);
	if (mask == 0) {
		mask = get32(rec, 0x104);
	}

	uint32_t target_id = 0;
	/* Check layers 0..2 for active surface */
	for (uint32_t l = 0; l < 3; l++) {
		if (mask & (1u << l)) {
			uint32_t id = get32(rec, 0x44 + 4 * l);
			if (id == 0) {
				id = get32(rec, 0x54 + 4 * l);
			}
			if (id >= 2 && id < OP2_SURFACE_MAX_ID) {
				target_id = id;
				break;
			}
		}
	}

	static uint32_t sLastPresentedID = 0;

	/* Fallback: if swap record had no surface ID specified, maintain previous active surface */
	if (target_id == 0 && sLastPresentedID != 0) {
		target_id = sLastPresentedID;
	}

	if (target_id == 0 && fClientUI) {
		/*
		 * GPU-less or early swap policy: if swap record had no target
		 * surface, scan for an active client surface with non-zero pixels.
		 */
		OP2Surface *best = NULL;
		uint32_t best_nz = 100;
		uint32_t highest_fullscreen_id = 0;
		for (uint32_t sid = 2; sid < 256; sid++) {
			OP2Surface *cand = op2_surface_copy(sid);
			if (cand == NULL) {
				continue;
			}
			if (cand->width >= 1000 && cand->height >= 1000) {
				highest_fullscreen_id = cand->id;
				uint32_t nz = op2_fb_sample_nz(cand, 5000);
				if (nz > best_nz) {
					best_nz = nz;
					if (best != NULL) {
						best->release();
					}
					best = cand;
					cand = NULL;
				}
			}
			if (cand != NULL) {
				cand->release();
			}
		}
		if (best != NULL) {
			target_id = best->id;
			best->release();
		} else if (highest_fullscreen_id != 0) {
			target_id = highest_fullscreen_id;
		}
	}

	if (target_id == 0) {
		/* No layer resolved: mask parsing may be wrong for this userland. */
		if (++op2_fb_present_no_target <= 4 || (op2_fb_present_no_target % 60) == 0) {
			IOLog("OP2 FB: present #%llu no target (mask 0x%x id44=%u id48=%u id4c=%u)\n",
			    pc, mask, get32(rec, 0x44), get32(rec, 0x48), get32(rec, 0x4c));
		}
		return;
	}

	OP2Surface *s = (target_id == (fSurface ? fSurface->id : 1)) ? fSurface : op2_surface_copy(target_id);
	if (s == NULL) {
		return;
	}

	if (target_id != sLastPresentedID) {
		/* The render server double-buffers, so this flips every frame:
		 * log only the first few (IOLog per frame cost real CPU). */
		static uint32_t sSwitchLogged = 0;
		sLastPresentedID = target_id;
		if (++sSwitchLogged <= 6) {
			IOLog("OP2 FB: *** DISPLAY SWITCHED TO SURFACE %u (%ux%u) ***\n",
			    target_id, s->width, s->height);
		}
	}

	if (!fUserlandTookOver && target_id >= 2) {
		fUserlandTookOver = true;
		IOLog("OP2 FB: *** DISPLAY HAND-OFF TO USERLAND (surface %u, %ux%u) ***\n",
		    target_id, s->width, s->height);
	}

	uint32_t shown_id = target_id;
	if (fClientUI && s != fSurface && (op2_fb_sample_nz(s, 5000) == 0 || (s->height >= fHeight && op2_fb_sample_nz_bottom(s, 64) == 0))) {
		/*
		 * GPU-less policy (boot-arg op2fb_client_ui=1): the render
		 * server cannot composite without a GPU, so its target stays
		 * blank or half-black (status bar only). Clients still rasterize
		 * into their own full-screen surfaces on CPU; show the fullest
		 * one instead of a black or half-black frame.
		 */
		OP2Surface *best = NULL;
		uint32_t best_nz = 100; /* minimum content threshold */
		for (uint32_t sid = 2; sid < 256; sid++) {
			if (sid == target_id) {
				continue;
			}
			OP2Surface *cand = op2_surface_copy(sid);
			if (cand == NULL) {
				continue;
			}
			if (cand->width >= 1000 && cand->height >= 1000) {
				uint32_t nz = op2_fb_sample_nz(cand, 5000);
				if (nz > best_nz) {
					best_nz = nz;
					if (best != NULL) {
						best->release();
					}
					best = cand;
					cand = NULL;
				}
			}
			if (cand != NULL) {
				cand->release();
			}
		}
		if (best != NULL) {
			s->release(); /* s is a copy here, never fSurface */
			s = best;
			shown_id = best->id;
		}
	}
	static uint32_t sLastShown = 0;
	if (shown_id != sLastShown) {
		static uint32_t sShownLogged = 0;
		sLastShown = shown_id;
		op2_fb_last_shown = shown_id;
		setProperty("OP2LastShown", (uint64_t)shown_id, 32);
		if (++sShownLogged <= 6 || shown_id != target_id) {
			IOLog("OP2 FB: now showing surface %u (swap target %u)\n",
			    shown_id, target_id);
		}
	}

	uint32_t shown_nz = op2_fb_sample_nz_fast(s, 64);
	op2_fb_last_nz = shown_nz;
	op2_fb_color_probe(s, pc, shown_nz);

	if (pc <= 10 || (pc % 30) == 0) {
		setProperty("OP2PresentCount", pc, 64);
		setProperty("OP2LastShown", (uint64_t)shown_id, 32);
		setProperty("OP2LastNZ", (uint64_t)shown_nz, 32);
		setProperty("OP2UserlandTookOver", fUserlandTookOver);
		setProperty("OP2HwScaleActive", op2_fb_hwscale_active);
		setProperty("OP2HwScaleCount", op2_fb_hwscale_count, 64);
	}

	/*
	 * Half-black flash diagnostic: a full-screen frame with visible content
	 * up top but a completely black bottom half means we scanned out a surface
	 * the GPU had not finished rendering (top rows done, bottom rows zeros).
	 * Legit frames are almost never empty across the entire bottom half, so
	 * log every occurrence (rate-limited) for correlation with on-screen flashes.
	 */
	if (shown_nz > 0 && s->width >= fWidth && s->height >= fHeight && (pc % 30) == 0) {   /* every 30th: uncached scan */
		uint32_t bottom_nz = op2_fb_sample_nz_bottom(s, 64);
		if (bottom_nz == 0) {
			static uint32_t sHalfBlackLog = 0;
			if (++sHalfBlackLog <= 8 || (sHalfBlackLog % 30) == 0) {
				IOLog("OP2 FB: HALF-BLACK? present #%llu surf %u (%ux%u) top_nz~%u bottom_nz=0\n",
				    pc, target_id, s->width, s->height, shown_nz);
			}
		}
	}

	if (pc <= 4 || (pc % 60) == 0) {
		/* Rate-limited to protect the 256 KB ramoops window. */
		IOLog("OP2 FB: present #%llu surf %u (%ux%u bpr %u) mask 0x%x shown %u nz~%u\n",
		    pc, target_id, s->width, s->height, s->bytesPerRow, mask, shown_id, shown_nz);
	}

	static bool sHasNonZeroUI = false;
	/*
	 * Software rendering (2026-12-08): once CoreAnimation has drawn something, its black frames are shown too. The
	 * check below samples 1 pixel in 1024, so a dark screen with small content (status-bar text, a spinner) also
	 * counted as "empty", and the panel kept an older frame (1-5 "preserving display" per software boot, e.g.
	 * logs/daily-20261207-195925.log). CoreAnimation hands over finished frames here; nothing half-drawn to hide.
	 * The boot splash still stays until the first non-black frame; metal>=2 keeps the old rule (GPU frames that
	 * were not written yet look empty). Boot-arg op2fb_keepblack=1: the old rule in software mode too.
	 */
	static int sKeepBlack = -1;
	if (sKeepBlack < 0) {
		int kb = 0;
		PE_parse_boot_argn("op2fb_keepblack", &kb, sizeof(kb));
		sKeepBlack = (kb != 0 || op2_gpu_renders()) ? 1 : 0;
	}
	if (shown_nz == 0 && sHasNonZeroUI && sKeepBlack == 0) {
		static uint32_t sBlackLog = 0;
		if (++sBlackLog <= 5 || (sBlackLog % 120) == 0) {
			IOLog("OP2 FB: showing a frame with no sampled RGB pixels (surface %u, #%u)\n", shown_id, sBlackLog);
		}
	} else if (shown_nz > 0) {
		sHasNonZeroUI = true;
	} else {
		/*
		 * Incoming frame has no visible RGB pixels.
		 * If we haven't seen a non-zero frame yet, preserve the Apple boot splash!
		 * If we've already seen a non-zero frame, preserve the active UI!
		 * Under NO circumstances should an all-zero buffer be scanned out or copied to the panel.
		 */
		static uint32_t sPreserveLog = 0;
		if (++sPreserveLog <= 5 || (sPreserveLog % 60) == 0) {
			IOLog("OP2 FB: preserving display (surface %u has no RGB pixels, non_zero=%d)\n",
			    shown_id, (int)sHasNonZeroUI);
			/*
			 * GPU path diagnostic (2026-12-05): GPU frames always looked empty. Clean+invalidate the whole surface
			 * and count densely (every 4th pixel of every 4th row): RGB set, alpha-only, and the largest value.
			 */
			uintptr_t ps = s->kernelAddress();
			if (op2_gpu_renders() && ps != 0 && s->memory != NULL && s->bytesPerElement == 4 &&
			    (uint64_t)s->offset + (uint64_t)s->height * s->bytesPerRow <= s->memory->getLength()) {
				op2_civac((vm_offset_t)(ps + s->offset), (vm_size_t)s->height * s->bytesPerRow);
				uint32_t rgb = 0, alpha = 0, maxv = 0, firsty = 0xffffffff;
				for (uint32_t y = 0; y < s->height; y += 4) {
					const uint32_t *row = (const uint32_t *)(ps + s->offset + (uint64_t)y * s->bytesPerRow);
					for (uint32_t x = 0; x < s->width; x += 4) {
						uint32_t v = row[x];
						if (v & 0x00ffffff) {
							rgb++;
							if (firsty == 0xffffffff)
								firsty = y;
						} else if (v) {
							alpha++;
						}
						if ((v & 0x00ffffff) > maxv)
							maxv = v & 0x00ffffff;
					}
				}
				IOLog("OP2 FB: GPU surface %u dense check: rgb %u alpha-only %u of %u, max 0x%06x, first rgb row %d\n",
				    shown_id, rgb, alpha, (s->height / 4) * (s->width / 4), maxv, (int)firsty);
			}
		}
		if (s != fSurface) {
			s->release();
		}
		return;
	}

	uint64_t direct_phys = 0;
	IOPhysicalLength segLen = 0;
	if (s->memory != NULL) {
		direct_phys = (uint64_t)s->memory->getPhysicalSegment(0, &segLen);
	}
	op2_fb_last_direct_phys = direct_phys;

	bool directOK = direct_phys >= OP2_CARVEOUT_BASE &&
	    (direct_phys + s->offset + (uint64_t)s->bytesPerRow * s->height) <= (OP2_CARVEOUT_BASE + OP2_CARVEOUT_SIZE) &&
	    segLen >= (uint64_t)s->bytesPerRow * s->height &&
	    s->width == fWidth && s->height == fHeight && fActivePipe != NULL && op2_fb_direct_scanout();
	if (fEarlyCopy) {
		/* Early copy is only safe into the back buffer: full frames with
		 * double buffering, never direct scanout (the panel would read the
		 * client's buffer) or partial updates (they write the front buffer).
		 * The hardware scaler is skipped here; such frames take the CPU copy. */
		bool ff = (s->width == 1242 && s->height == 2208) ||
		    (s->width >= fWidth && s->height >= fHeight);
		if (directOK || !fDoubleBuffer || !ff) {
			fEarlyRejected = true;
			if (s != fSurface) {
				s->release();
			}
			return;
		}
	}

	uint64_t cpT0 = mach_absolute_time();
	if (directOK) {
		/*
		 * Phase 8 ZERO-COPY HARDWARE DIRECT SCANOUT:
		 * Surface is physically contiguous in hardware DMA memory.
		 * Point MDP5 hardware pipe directly to the surface's physical address.
		 * 2026-12-13: not before the GPU has finished drawing it (op2_gpu_wait_surface, OP2GPU.cpp; boot-arg
		 * op2fb_gpuwait=0 off): without the CPU copy the panel read half-drawn frames, a black band moving down.
		 */
		uint64_t gwT0 = mach_absolute_time();
		{ extern uint64_t op2_perf_direct_n; op2_perf_direct_n++; }
		{ extern uint64_t op2_perf_head_ticks; op2_perf_head_ticks += gwT0 - pEntryT; }
		op2_gpu_wait_surface(direct_phys + s->offset, 40);
		{ extern uint64_t op2_perf_gw_ticks; op2_perf_gw_ticks += mach_absolute_time() - gwT0; }
		pEntryT = mach_absolute_time();
		/* tearing diagnostic: the same page presented again (redrawn in place), and how soon after its kick */
		op2_fb_td_presents++;
		if (direct_phys == op2_fb_direct_cur) {
			op2_fb_td_same++;
			if (op2_fb_last_kick != 0 && (mach_absolute_time() - op2_fb_last_kick) * 10 / 192 < 31000) {
				op2_fb_td_same_young++;
			}
		}
		op2_fb_scan_phys = direct_phys;
		if ((op2_fb_td_presents & 255) == 0) {
			IOLog("OP2 FB TEARDIAG: 256 scan-outs: %u presented the page already on screen (%u within 31 ms of its kick); "
			    "SwapWait polls by (last swap - asked) 0/1/2/3+/<0: %u/%u/%u/%u/%u, blocking %u/%u/%u/%u/%u, %u answered busy; "
			    "%u released at transfer end, avg %llu us after the present (%u from the line counter)\n",
			    op2_fb_td_same, op2_fb_td_same_young, op2_fb_td_poll[0], op2_fb_td_poll[1], op2_fb_td_poll[2],
			    op2_fb_td_poll[3], op2_fb_td_poll[4], op2_fb_td_block[0], op2_fb_td_block[1], op2_fb_td_block[2],
			    op2_fb_td_block[3], op2_fb_td_block[4], op2_fb_td_busy, op2_fb_rel_n,
			    op2_fb_rel_n ? op2_fb_rel_us_sum / op2_fb_rel_n : 0, op2_fb_rel_counter_ok);
			IOLog("OP2 FB LINK: %u transfers: %u started before the last one was done (line %u), DSI FIFO errors %u (bits %08x), "
			    "panel error reports %u (bits %x), PHY errors %u, timeouts %u\n", op2_fb_lk_n, op2_fb_lk_early, op2_fb_lk_line,
			    op2_fb_lk_fifo, op2_fb_lk_fifo_bits, op2_fb_lk_ack, op2_fb_lk_ack_bits, op2_fb_lk_phy, op2_fb_lk_tmo);
			op2_fb_lk_n = op2_fb_lk_early = op2_fb_lk_fifo = op2_fb_lk_ack = op2_fb_lk_phy = op2_fb_lk_tmo = 0;
			op2_fb_td_same = op2_fb_td_same_young = op2_fb_td_busy = 0;
			op2_fb_rel_n = op2_fb_rel_counter_ok = 0;
			op2_fb_rel_us_sum = 0;
			for (int i = 0; i < 5; i++) {
				op2_fb_td_poll[i] = op2_fb_td_block[i] = 0;
			}
		}
		if (direct_phys != op2_fb_direct_cur) {
			op2_fb_direct_cur = direct_phys;
			fActivePipe[0x14 / 4] = (uint32_t)direct_phys;
			fActivePipe[0x24 / 4] = s->bytesPerRow;
			fActivePipe[0x00 / 4] = (s->height << 16) | s->width;
			fActivePipe[0x04 / 4] = (s->height << 16) | s->width;
			fActivePipe[0x30 / 4] = 0x000236ffu;
			fActivePipe[0x34 / 4] = 0x03020001u;
			static uint32_t sDirectScanoutLogged = 0;
			if (++sDirectScanoutLogged <= 5 || (sDirectScanoutLogged % 60) == 0) {
				IOLog("OP2 FB: direct hardware scanout surf %u at 0x%llx (%ux%u stride %u, switch #%u)\n",
				    shown_id, direct_phys, s->width, s->height, s->bytesPerRow, sDirectScanoutLogged);
			}
		}
	} else if (!fEarlyCopy && op2_fb_try_hwscale(this, s, direct_phys, segLen)) {
		/* VIG0 scales the surface straight to the panel: no CPU copy,
		 * no back-buffer flip. Shared tail below releases, barriers, kicks. */
	} else {
		if (!fEarlyCopy) { static uint32_t sNdLog = 0; if (++sNdLog <= 12 || (sNdLog % 120) == 0) IOLog("OP2 FB NODIRECT: surf %u %ux%u bpr %u off %llu phys 0x%llx segLen %llu need %llu (carve 0x%llx..0x%llx)\n", s->id, s->width, s->height, s->bytesPerRow, (unsigned long long)s->offset, (unsigned long long)direct_phys, (unsigned long long)segLen, (unsigned long long)((uint64_t)s->bytesPerRow * s->height), (unsigned long long)OP2_CARVEOUT_BASE, (unsigned long long)(OP2_CARVEOUT_BASE + OP2_CARVEOUT_SIZE)); }
		/*
		 * Copy / downsample path. Full-screen frames go to the back
		 * buffer (the one the panel is not reading) and are flipped in
		 * after the copy; partial frames update the front buffer as before.
		 */
		bool fullFrame = (s->width == 1242 && s->height == 2208) ||
		    (s->width >= fWidth && s->height >= fHeight);
		uint32_t dstIdx = (fDoubleBuffer && fullFrame) ? (fFrontBuf ^ 1) : fFrontBuf;
		uintptr_t dstPixels = fBufPixels[dstIdx] != 0 ? fBufPixels[dstIdx] : fPixels;
		uint64_t dstPhys = fBufPhys[dstIdx] != 0 ? fBufPhys[dstIdx] : fPhys;

		uintptr_t src = s->kernelAddress();
		uint32_t bpe = s->bytesPerElement ? s->bytesPerElement : 4;
		uint64_t tc0 = mach_absolute_time();
		if (src != 0 && op2_gpu_renders() && s->memory != NULL && s->offset < s->memory->getLength()) {
			uint64_t len = (uint64_t)s->bytesPerRow * s->height;
			if (s->offset + len > s->memory->getLength())
				len = s->memory->getLength() - s->offset;
			op2_civac((vm_offset_t)(src + s->offset), (vm_size_t)len);
		}
		op2_fb_civac_us_sum += ((mach_absolute_time() - tc0) * 10) / 192;   /* FB PERF "clean=" */
		if (src != 0 && bpe == 4 && dstPixels != 0) {
			if (s->width == 1242 && s->height == 2208) {
				op2_fb_dmg_invalidate(-1);   /* writes a panel buffer behind the damage hashes */
				static uint32_t sy_map[1920];
				static bool maps_ready = false;
				if (!maps_ready) {
					for (int32_t y = 0; y < 1920; y++) {
						sy_map[y] = (uint32_t)(((uint64_t)y * 2208 + 1104) / 1920);
					}
					maps_ready = true;
				}
				uint64_t last_retina = (uint64_t)s->offset + (uint64_t)2207 * s->bytesPerRow + (uint64_t)1242 * 4;
				if (s->memory != NULL && last_retina <= s->memory->getLength()) {
					uint64_t t0 = mach_absolute_time();
					for (int32_t y = 0; y < (int32_t)fHeight; y++) {
						uint32_t sy_coord = sy_map[y];
						const uint32_t *src_row = (const uint32_t *)(src + s->offset + (uint64_t)sy_coord * s->bytesPerRow);
						uint32_t *dst_row = (uint32_t *)(dstPixels + (uint64_t)y * fRowBytes);

						/*
						 * High-Speed 20-pixel Block Downsampler (1242 -> 1080):
						 * 1080 = 54 blocks of 20 pixels; 1242 = 54 blocks of 23 pixels.
						 * Block pattern: 7 contiguous pixels, skip 1, 7 contiguous pixels, skip 1, 6 contiguous pixels, skip 2.
						 * Aligned 64-bit pair loads/stores with zero lookup table overhead.
						 * (2026-11-16: restored. A per-pixel bilinear blend replaced it on 2026-11-15 and took ~335 ms a
						 * frame instead of ~6 ms -- the "everything is slow" of that week. Better quality belongs in
						 * the MDP scaler (op2fb_hwscale), not in a CPU loop.)
						 */
						for (int32_t b = 0; b < 54; b++) {
							const uint32_t *sp = src_row + b * 23;
							uint32_t *dp = dst_row + b * 20;

							const uint64_t *sp64 = (const uint64_t *)(uintptr_t)sp;
							uint64_t *dp64 = (uint64_t *)(uintptr_t)dp;

							/* Pixels 0..5 (3x 64-bit) + pixel 6 */
							dp64[0] = sp64[0];
							dp64[1] = sp64[1];
							dp64[2] = sp64[2];
							dp[6]   = sp[6];

							/* Pixel 7 (skip sp[7]) */
							dp[7]   = sp[8];

							/* Pixels 8..13 (3x 64-bit) from sp[9..14] */
							const uint64_t *sp_mid64 = (const uint64_t *)(uintptr_t)(sp + 9);
							uint64_t *dp_mid64 = (uint64_t *)(uintptr_t)(dp + 8);
							dp_mid64[0] = sp_mid64[0];
							dp_mid64[1] = sp_mid64[1];
							dp_mid64[2] = sp_mid64[2];

							/* Pixels 14..19 (3x 64-bit) from sp[16..21] (skip sp[15]) */
							const uint64_t *sp_end64 = (const uint64_t *)(uintptr_t)(sp + 16);
							uint64_t *dp_end64 = (uint64_t *)(uintptr_t)(dp + 14);
							dp_end64[0] = sp_end64[0];
							dp_end64[1] = sp_end64[1];
							dp_end64[2] = sp_end64[2];
							/* sp[22] is skipped */
						}
					}
					uint64_t dt = mach_absolute_time() - t0;
					uint32_t us = (uint32_t)((dt * 10) / 192);
					static uint32_t sDownsampleLogged = 0;
					if (++sDownsampleLogged <= 5 || (sDownsampleLogged % 60) == 0) {
						IOLog("OP2 FB: downsample 1242x2208->1080x1920 took %u us (frame #%u)\n", us, sDownsampleLogged);
					}
				}
			} else {
				int32_t w = (int32_t)s->width;
				int32_t h = (int32_t)s->height;
				if (w > (int32_t)fWidth) w = (int32_t)fWidth;
				if (h > (int32_t)fHeight) h = (int32_t)fHeight;
				uint64_t last = (uint64_t)s->offset + (uint64_t)(h - 1) * s->bytesPerRow + (uint64_t)w * 4;
				if (w > 0 && h > 0 && s->memory != NULL && last <= s->memory->getLength()) {
					/* software rendering: changed segments only (op2_fb_dmg_copy); metal>=2 never takes it */
					if (!(op2_fb_damage_on() && w == (int32_t)fWidth && h == (int32_t)fHeight &&
					    dstPixels == fBufPixels[dstIdx] &&
					    op2_fb_dmg_copy(src + s->offset, s->bytesPerRow, dstPixels, fRowBytes,
					    (uint32_t)w, (uint32_t)h, dstIdx))) {
						op2_fb_dmg_invalidate(dstPixels == fBufPixels[dstIdx] ? (int)dstIdx : -1);
						uint32_t line_bytes = (uint32_t)w * 4;
						for (int32_t y = 0; y < h; y++) {
							const void *src_line = (const void *)(src + s->offset + (uint64_t)y * s->bytesPerRow);
							void *dst_line = (void *)(dstPixels + (uint64_t)y * fRowBytes);
							memcpy(dst_line, src_line, line_bytes);
						}
					}
				}
			}
		}

		/* Flip: make the freshly written buffer the scanout source. The
		 * FLUSH in op2_fb_kick_panel latches SRC0 before START. In early-copy
		 * mode the flip and kick wait for flipAndKick(). */
		__asm__ volatile("dsb sy" ::: "memory");
		if (fEarlyCopy) {
			fFlipPending = true;
			fFlipIdx = dstIdx;
			fFlipPixels = dstPixels;
			fFlipPhys = dstPhys;
		} else if (fActivePipe != NULL) {
			fActivePipe[0x00 / 4] = (fHeight << 16) | fWidth;
			fActivePipe[0x04 / 4] = (fHeight << 16) | fWidth;
			fActivePipe[0x08 / 4] = 0;
			fActivePipe[0x0c / 4] = (fHeight << 16) | fWidth;
			fActivePipe[0x10 / 4] = 0;
			fActivePipe[0x14 / 4] = (uint32_t)dstPhys;
			fActivePipe[0x24 / 4] = fRowBytes;
			fActivePipe[0x30 / 4] = 0x000236ffu;
			fActivePipe[0x34 / 4] = 0x03020001u;
			if (fPipeHasScaler) {
				fActivePipe[0x204 / 4] = 0;
			}
		}
		if (!fEarlyCopy) {
			op2_fb_direct_cur = 0;
			fFrontBuf = dstIdx;
			fPixels = dstPixels;
		}
	}

	{ extern uint64_t op2_perf_mid_ticks; op2_perf_mid_ticks += mach_absolute_time() - pEntryT; if (!directOK) { extern uint64_t op2_perf_copy_ticks; op2_perf_copy_ticks += mach_absolute_time() - cpT0; } }
	if ((pc % 240) == 0)
		op2_fb_thumb(s, pc);

	if (s != fSurface) {
		s->release();
	}

	/* Memory barrier to ensure all write-combined stores drain to DRAM */
	__asm__ volatile("dsb sy" ::: "memory");

	/* Kick command-mode panel to send newly swapped frame to display GRAM */
	if (!fEarlyCopy) {
		uint64_t kT0 = mach_absolute_time();
		op2_fb_kick_panel(fMdpCtl);
		{ extern uint64_t op2_perf_kick_ticks; op2_perf_kick_ticks += mach_absolute_time() - kT0; }
	}
}

/* Workloop context. Finish an early-copied frame: point the pipe at the
 * back buffer, flip, kick. Caller guarantees the kick spacing has elapsed. */
void
AppleCLCD::flipAndKick(void)
{
	if (!fFlipPending) {
		return;
	}
	fFlipPending = false;
	__asm__ volatile("dsb sy" ::: "memory");
	if (fActivePipe != NULL) {
		fActivePipe[0x00 / 4] = (fHeight << 16) | fWidth;
		fActivePipe[0x04 / 4] = (fHeight << 16) | fWidth;
		fActivePipe[0x08 / 4] = 0;
		fActivePipe[0x0c / 4] = (fHeight << 16) | fWidth;
		fActivePipe[0x10 / 4] = 0;
		fActivePipe[0x14 / 4] = (uint32_t)fFlipPhys;
		fActivePipe[0x24 / 4] = fRowBytes;
		fActivePipe[0x30 / 4] = 0x000236ffu;
		fActivePipe[0x34 / 4] = 0x03020001u;
		if (fPipeHasScaler) {
			fActivePipe[0x204 / 4] = 0;
		}
	}
	op2_fb_direct_cur = 0;
	fFrontBuf = fFlipIdx;
	fPixels = fFlipPixels;
	__asm__ volatile("dsb sy" ::: "memory");
	op2_fb_kick_panel(fMdpCtl);
}

/*
 * Log a tiny grayscale thumbnail of the presented frame (48x27, one hex
 * digit per pixel) so the screen content is verifiable from the log alone:
 * UI vs black vs garbage, without eyes on the panel. Every 240th present.
 */
static void
op2_fb_thumb(OP2Surface *s, uint64_t pc)
{
	if (s == NULL || s->width < 48 || s->height < 27 || s->memory == NULL)
		return;
	uintptr_t psrc = s->kernelAddress();
	if (psrc == 0)
		return;
	uint64_t need = s->offset + (uint64_t)s->height * s->bytesPerRow;
	if (need > s->memory->getLength())
		return;
	uint32_t xs = s->width / 48, ys = s->height / 27;
	if (xs < 1)
		xs = 1;
	if (ys < 1)
		ys = 1;
	char line[128];
	for (uint32_t r = 0; r < 27; r++) {
		const uint32_t *row = (const uint32_t *)(psrc + s->offset +
		    (uint64_t)(r * ys) * s->bytesPerRow);
		for (uint32_t c = 0; c < 48; c++) {
			uint32_t px = row[c * xs];
			uint32_t lum = ((px & 0xff) + ((px >> 8) & 0xff) + ((px >> 16) & 0xff)) / 3;
			line[c] = "0123456789abcdef"[lum >> 4];
		}
		line[48] = '\0';
		IOLog("OP2 FB THUMB #%llu r%u: %s\n", pc, r, line);
	}
}

/*
 * Display getters for input/digitizer synchronization:
 */
extern "C" uint32_t op2_fb_get_last_shown(void);
extern "C" uint32_t op2_fb_get_last_nz(void);

uint32_t
op2_fb_get_last_shown(void)
{
	return op2_fb_last_shown;
}

uint32_t
op2_fb_get_last_nz(void)
{
	return op2_fb_last_nz;
}

extern "C" bool op2_fb_is_power_off(void);
extern "C" uint64_t op2_fb_get_last_kick(void);

bool
op2_fb_is_power_off(void)
{
	return (op2_fb_instance != NULL && op2_fb_instance->fPowerOff);
}

uint64_t
op2_fb_get_last_kick(void)
{
	return op2_fb_last_kick;
}

/* when the render server last presented a frame (0: never); OP2Digitizer's Home-press recovery */
extern "C" uint64_t op2_fb_get_last_present(void);

uint64_t
op2_fb_get_last_present(void)
{
	return op2_fb_last_present_abs;
}

/* iOS has the display asleep (its own view: with op2fb_keepon the panel still shows the last frame) */
extern "C" uint32_t op2_fb_get_present_count(void);

uint32_t
op2_fb_get_present_count(void)   /* frames of the current render server (a restarted one starts at 0) */
{
	return op2_fb_pid_frames;
}

/* 2026-12-08: the UI is drawing (OP2_UI_UP frames since boot): OP2Buttons publishes the Home service then */
extern "C" bool op2_fb_ui_up(void);

bool
op2_fb_ui_up(void)
{
	return op2_fb_ui_frames >= OP2_UI_UP;
}

/* 2026-12-13: the lock screen is up: frame OP2_LOCK_UP came at least 5 s ago (OP2Buttons' Home service) */
extern "C" bool op2_fb_lock_up(void);

bool
op2_fb_lock_up(void)
{
	uint64_t at = op2_fb_lock_abs;
	return at != 0 && mach_absolute_time() - at >= 5ULL * 19200000ULL;
}

extern "C" bool op2_fb_ios_asleep(void);

bool
op2_fb_ios_asleep(void)
{
	return op2_fb_ios_off;
}

/*
 * Deadline-dump display verdict: proves lit-UI vs black pixels from the log
 * alone (no eyes needed). Samples panel memory directly; lock-free MMIO read.
 */
extern "C" void op2_fb_dump_stats(void);
extern "C" void
op2_fb_dump_stats(void)
{
	/* kprintf-only in here: the deadline dump runs with interrupts
	 * disabled and IOLog asserts there (run177). */
	uint32_t panel_nz = 0, samples = 0;
	uint64_t presents = op2_fb_present_count, kicks = op2_fb_kick_count;
	uint32_t shown = op2_fb_last_shown, w = 0, h = 0;
	uint32_t active_phys = (op2_fb_instance != NULL && op2_fb_instance->fActivePipe != NULL) ?
	    op2_fb_instance->fActivePipe[0x14 / 4] : 0;

	if (op2_fb_instance != NULL && op2_fb_instance->fPixels != 0) {
		w = op2_fb_instance->fWidth;
		h = op2_fb_instance->fHeight;
		const uint32_t *px = (const uint32_t *)op2_fb_instance->fPixels;
		uint64_t total = (uint64_t)w * h;
		for (uint64_t i = 0; i < total && samples < 2000; i += 997) {
			if ((px[i] & 0x00FFFFFFu) != 0) {
				panel_nz++;
			}
			samples++;
		}
	}
	kprintf("OP2 FB STATS: presents=%llu kicks=%llu shown=%u active_phys=0x%08x direct_phys=0x%08llx panel=%ux%u panel_nz=%u/%u lastnz=%u hwscale=%d hwscale_count=%llu\n",
	    presents, kicks, shown, active_phys, op2_fb_last_direct_phys, w, h, panel_nz, samples, op2_fb_last_nz, (int)op2_fb_hwscale_active, op2_fb_hwscale_count);
	/* ios15: kprintf (8020 panics on console printf with interrupts off; kprintf reaches the log with serial=3) */
	kprintf("OP2 FB LAST begin rec=%llu size=%u\n",
	    op2_fb_last_pc, (uint32_t)sizeof(op2_fb_last_rec));
	for (uint32_t off = 0; off + 16 <= (uint32_t)sizeof(op2_fb_last_rec); off += 16) {
		kprintf("OP2 FB LAST %u: %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u\n",
		    off,
		    op2_fb_last_rec[off+0], op2_fb_last_rec[off+1],
		    op2_fb_last_rec[off+2], op2_fb_last_rec[off+3],
		    op2_fb_last_rec[off+4], op2_fb_last_rec[off+5],
		    op2_fb_last_rec[off+6], op2_fb_last_rec[off+7],
		    op2_fb_last_rec[off+8], op2_fb_last_rec[off+9],
		    op2_fb_last_rec[off+10], op2_fb_last_rec[off+11],
		    op2_fb_last_rec[off+12], op2_fb_last_rec[off+13],
		    op2_fb_last_rec[off+14], op2_fb_last_rec[off+15]);
	}
	kprintf("OP2 FB LAST end\n");
}

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	return true;
}

bool
IOMobileFramebufferUserClient::start(IOService *provider)
{
	fFB = OSDynamicCast(AppleCLCD, provider);
	if (fFB == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fFB->addClient(this);
	return true;
}

IOReturn
IOMobileFramebufferUserClient::clientClose(void)
{
	if (fFB != NULL) {
		fFB->removeClient(this);
		IOLockLock(fFB->fLock);
		mach_port_t old = fPort;
		fPort = MACH_PORT_NULL;
		IOLockUnlock(fFB->fLock);
		if (old != MACH_PORT_NULL) {
			releaseNotificationPort(old);
		}
	}
	terminate();
	return kIOReturnSuccess;
}

IOReturn
IOMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, __unused UInt32 type,
    __unused io_user_reference_t refCon)
{
	mach_port_t old;
	IOLockLock(fFB->fLock);
	old = fPort;
	fPort = port;
	IOLockUnlock(fFB->fLock);
	if (old != MACH_PORT_NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

/* Called with the framebuffer lock held. */
void
IOMobileFramebufferUserClient::notify(uint32_t type, const uint64_t *values, uint32_t count)
{
	OSAsyncReference64 ref;

	if (type >= OP2_FB_NOTIFY_TYPES || fFunc[type] == 0 || fPort == MACH_PORT_NULL) {
		return;
	}
	bzero(ref, sizeof(ref));
	setAsyncReference64(ref, fPort, (mach_vm_address_t)fFunc[type], fRefcon[type], fTask);
	sendAsyncResult64WithOptions(ref, kIOReturnSuccess, (io_user_reference_t *)values, count,
	    kIOUserNotifyOptionCanDrop);
}

static uint64_t op2_fb_logged;        /* selectors already logged (< 64) */

/*
 * ios15 (I9 step D2): log every call (process, selector, scalar/struct sizes in and out, result), 200 lines at most,
 * to see which IOMobileFramebuffer selectors iOS 15 uses and where main's iOS 12 layout no longer fits.
 * Boot-arg op2fblog=0: off.
 */
IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	static int logged;
	static int enabled = -1;
	if (enabled < 0) {
		uint32_t v = 1;
		PE_parse_boot_argn("op2fblog", &v, sizeof(v));
		enabled = (v != 0);
	}
	uint32_t in_s = args->scalarInputCount;
	uint32_t in_b = args->structureInputDescriptor != NULL ?
	    (uint32_t)args->structureInputDescriptor->getLength() : args->structureInputSize;
	uint32_t out_s = args->scalarOutputCount;
	uint32_t out_b = args->structureOutputDescriptor != NULL ?
	    (uint32_t)args->structureOutputDescriptor->getLength() : args->structureOutputSize;
	uint64_t a0 = in_s > 0 ? args->scalarInput[0] : 0;
	IOReturn r = op2ExternalMethod(selector, args);
	if (enabled && logged < 200) {
		logged++;
		char name[32] = { 0 };
		proc_selfname(name, sizeof(name));
		IOLog("OP2 FB-UC: %s sel %u a0 0x%llx in %u/%u out %u/%u -> 0x%x\n", name, selector, a0, in_s, in_b,
		    out_s, out_b, r);
	}
	return r;
}

IOReturn
IOMobileFramebufferUserClient::op2ExternalMethod(uint32_t selector, IOExternalMethodArguments *args)
{
	IOReturn ret = kIOReturnSuccess;
	uint64_t out[2] = { 0, 0 };
	uint32_t outCount = 0;

	if (args->structureOutputDescriptor == NULL && args->structureOutput != NULL) {
		bzero(args->structureOutput, args->structureOutputSize);
	}

	switch (selector) {
	case kOP2FBDebugCopyPanel: {
		/* screenshots without the render server: copy the scanout buffer (BGRA, fWidth x fHeight, fRowBytes) */
		uint64_t len = (uint64_t)fFB->fHeight * fFB->fRowBytes;
		if (fFB->fPixels == 0) {
			ret = kIOReturnNotReady;
		} else if (args->structureOutputDescriptor != NULL) {
			IOMemoryDescriptor *md = args->structureOutputDescriptor;
			if (md->getLength() < len) {
				ret = kIOReturnNoSpace;
			} else if ((ret = md->prepare()) == kIOReturnSuccess) {
				md->writeBytes(0, (const void *)fFB->fPixels, len);
				md->complete();
				args->structureOutputDescriptorSize = (uint32_t)len;
			}
		} else {
			ret = kIOReturnNoSpace;
		}
		out[0] = fFB->fWidth;
		out[1] = fFB->fRowBytes;
		outCount = 2;
		break;
	}
	case kOP2FBGetLayerDefaultSurface:
		out[0] = op2_surface_port_in_task(fFB->fSurface, fTask);
		outCount = 1;
		break;
	case kOP2FBSwapBegin:
		op2_fb_begin_count++;
		if (op2_fb_begin_count <= 2 || (op2_fb_begin_count % 1500) == 1) {
			op2_psnap_ustack("SwapBegin");
		}
		IOLockLock(fFB->fLock);
		out[0] = ++fFB->fSwapID;
		IOLockUnlock(fFB->fLock);
		outCount = 1;
		break;
	case kOP2FBSwapEnd: {
		uint8_t rec[OP2_FB_SWAP_REC_SIZE];
		bzero(rec, sizeof(rec));
		if (args->structureInputDescriptor != NULL ||
		    args->structureInputSize < 0x278) {
			ret = kIOReturnBadArgument;
			break;
		}
		uint32_t cplen = args->structureInputSize < sizeof(rec) ? (uint32_t)args->structureInputSize : (uint32_t)sizeof(rec);
		memcpy(rec, args->structureInput, cplen);
		{
			int pid = proc_selfpid();
			if (pid != op2_fb_swap_pid) {   /* a new render server (after a crash or a restart) */
				op2_fb_swap_pid = pid;
				op2_fb_pid_frames = 0;
			}
			op2_fb_pid_frames++;
		}
		/* software path (2026-12-08): every 1500th, not every 20th: one identical stack a second filled ~15 % of
		 * the 260 KB log (123 lines in logs/daily-20261207-195925.log); metal>=2 unchanged */
		if (op2_fb_swap_count < 3 || (op2_fb_swap_count % (op2_gpu_renders() ? 20 : 1500)) == 19) {
			op2_psnap_ustack("SwapEnd");   /* D3: the path that does reach SwapEnd */
		}
		op2_pin_render();
		op2_fa_frame();
		fFB->swap(rec);
		op2_screen_frame();
		break;
	}
	case kOP2FBGetID:
		out[0] = 1;
		outCount = 1;
		break;
	case kOP2FBGetDisplaySize:
		/*
		 * On iPhone 6 Plus (n56ap), UIKit renders at 3x Retina (1242x2208).
		 * Reporting 1242x2208 matches native n56ap display geometry and
		 * prevents CoreAnimation from dropping [1242x2208] render surfaces.
		 */
		out[0] = op2_fb_disp_native() ? fFB->fWidth : 1242;
		out[1] = op2_fb_disp_native() ? fFB->fHeight : 2208;
		outCount = 2;
		break;
	case kOP2FBRequestPowerChange:
		if (args->scalarInputCount >= 1) {
			bool off = args->scalarInput[0] == 0;
			static int sKeepOn = -1;
			if (sKeepOn == -1) {
				sKeepOn = 1;
				PE_parse_boot_argn("op2fb_keepon", &sKeepOn, sizeof(sKeepOn));
			}
			op2_fb_ios_off = off;   /* what iOS believes, even while op2fb_keepon keeps the panel lit */
			if (!off) {
				op2_screen_on();
			}
			if (sKeepOn != 0 && off) {
				if (op2_screen_off()) {
					break;   /* the user's Power key or the idle timer: stay dark, no wake */
				}
				IOLog("OP2 FB: userland display sleep requested (op2fb_keepon active, panel stays on)\n");
				op2_fb_nosleep_arm();
				break;
			}
			IOLockLock(fFB->fLock);
			if (off != fFB->fPowerOff) {
				fFB->fPowerOff = off;
				fFB->fFadeStep = 0;
				fFB->fDirty = true;     /* on: redraw the latest frame */
			}
			IOLockUnlock(fFB->fLock);
			if (!off) {
				op2_fb_color_burst = 3;   /* greyprobe: the next 3 drawn frames */
			}
			IOLog("OP2 FB: display %s\n", off ? "off" : "on");
		}
		break;
	case kOP2FBIsMainDisplay:
		out[0] = 1;
		outCount = 1;
		break;
	case kOP2FBGetDotPitch:
		out[0] = OP2_FB_DOT_PITCH;
		outCount = 1;
		break;
	case kOP2FBSurfaceIsReplaceable:
		out[0] = 1;
		outCount = 1;
		break;
	case kOP2FBSupportedFrameInfo:
		if (args->scalarInputCount >= 1 && args->scalarInput[0] > 0) {
			ret = kIOReturnBadArgument;
			break;
		}
		out[0] = 1; /* 1 mode supported */
		outCount = 1;
		if (args->structureOutput != NULL && args->structureOutputSize >= 64) {
			uint32_t *fi = (uint32_t *)args->structureOutput;
			fi[0] = op2_fb_disp_native() ? fFB->fWidth : 1242;    /* display width (Retina 1242 unless op2dispsize=1) */
			fi[1] = op2_fb_disp_native() ? fFB->fHeight : 2208;   /* display height */
			fi[2] = 60;                   /* refresh rate 60 Hz */
			fi[3] = 0;                    /* flags */
			fi[4] = OP2_FB_FORMAT_BGRA;   /* format */
			fi[5] = fi[0] * 4;            /* 4968 (Retina) or 4320 (panel) */
		}
		break;
	case kOP2FBChangeFrameInfo:
		ret = kIOReturnSuccess;
		break;
	case kOP2FBNotifications:
		if (args->scalarInputCount >= 3 && args->scalarInput[2] < OP2_FB_NOTIFY_TYPES) {
			uint32_t type = (uint32_t)args->scalarInput[2];
			bool changed = (fFunc[type] != args->scalarInput[0]);
			IOLockLock(fFB->fLock);
			fFunc[type] = args->scalarInput[0];
			fRefcon[type] = args->scalarInput[1];
			IOLockUnlock(fFB->fLock);
			if (changed) {
				/* backboardd flaps these thousands of times per
				 * run (type 5 on/off per commit); log the first
				 * 8 so the 260KB ring keeps the TL history. */
				static int op2_fb_note_logged = 0;
				if (op2_fb_note_logged < 8) {
					char name[32];
					op2_fb_note_logged++;
					proc_selfname(name, sizeof(name));
					IOLog("OP2 FB: %s notifications type %u %s\n",
					    name, type,
					    args->scalarInput[0] ? "on" : "off");
				}
			}
		}
		break;
	case kOP2FBSwapWait: {
		/* (swap token, timeout, flags): block until the frame for this
		 * token has been copied out of the render server's buffer, so it
		 * cannot start drawing into memory we are still reading. */
		uint64_t want = args->scalarInputCount >= 1 ? args->scalarInput[0] : 0;
		static uint32_t sWaitLogged = 0;
		if (sWaitLogged < 6) {
			sWaitLogged++;
			IOLog("OP2 FB: SwapWait(%llu, %llu, %llu) ended=%u done=%u\n", want,
			    args->scalarInputCount >= 2 ? args->scalarInput[1] : 0,
			    args->scalarInputCount >= 3 ? args->scalarInput[2] : 0,
			    fFB->fLastSwapEndID, fFB->fCompletedSwapID);
		}
		if (!fFB->fSwapWaitEnabled || want == 0) {
			break;
		}
		/*
		 * iOS 15 CoreAnimation polls each page with SwapWait(id, 0x8000000x) and treats any non-zero result as
		 * "still in use" (IOMFBDisplay::finish_update / can_update_, 2026-12-04). Answer busy while the swap is
		 * not released; a blocking wait (bit 31 clear) waits up to 50 ms and reports a timeout instead of success.
		 */
		uint32_t w = (uint32_t)want;
		bool poll = args->scalarInputCount >= 2 && (args->scalarInput[1] & 0x80000000ULL) != 0;
		IOLockLock(fFB->fLock);
		if (op2_fb_rel_due(&fFB->fCompletedSwapID)) {
			IOLockWakeup(fFB->fLock, &fFB->fCompletedSwapID, false);
		}
		int32_t ahead = (int32_t)(fFB->fLastSwapEndID - w);
		{
			int b = ahead < 0 ? 4 : (ahead > 3 ? 3 : ahead);   /* tearing diagnostic: which swap CA asks about */
			if (poll) {
				op2_fb_td_poll[b]++;
			} else {
				op2_fb_td_block[b]++;
			}
			if (ahead >= 0 && ahead < 16 && (int32_t)(w - fFB->fCompletedSwapID) > 0) {
				op2_fb_td_busy++;
			}
		}
		if (ahead >= 0 && ahead < 16 && (int32_t)(w - fFB->fCompletedSwapID) > 0) {
			/* Timed release (scan_end, Dec 13) bounds the busy window without needing another present, unlike Dec 4. */
			static int swapbusy_arg = -1;
			if (swapbusy_arg < 0) {
				int v = 1;
				PE_parse_boot_argn("op2swapbusy", &v, sizeof(v));
				swapbusy_arg = v != 0;
			}
			if (poll) {
				op2_fb_swapwait_busy++;
				if (swapbusy_arg) {
					ret = kIOReturnBusy;
				}
			} else {
				uint64_t deadline = 0;
				clock_interval_to_deadline(50, kMillisecondScale, &deadline);
				op2_fb_swapwait_waits++;
				uint64_t faT0 = mach_absolute_time();   /* FRAMES: the render thread's time here */
				while ((int32_t)(w - fFB->fCompletedSwapID) > 0) {
					/* a timed release (op2_fb_rel_at) is nobody's wakeup: sleep no longer than to it */
					uint64_t dl = (op2_fb_rel_pending && op2_fb_rel_at < deadline) ? op2_fb_rel_at : deadline;
					if (IOLockSleepDeadline(fFB->fLock, &fFB->fCompletedSwapID,
					    dl, THREAD_UNINT) == THREAD_TIMED_OUT) {
						if (op2_fb_rel_due(&fFB->fCompletedSwapID)) {
							continue;
						}
						if (mach_absolute_time() >= deadline) {
							op2_fb_swapwait_timeouts++;
							if (swapbusy_arg) {
								ret = kIOReturnTimeout;
							}
							break;
						}
					}
				}
				if (op2_fa_thread == (void *)current_thread()) {
					op2_fa_swapwait += mach_absolute_time() - faT0;
				}
			}
		}
		IOLockUnlock(fFB->fLock);
		break;
	}
	case 52:   /* iOS 15 IOMobileFramebufferSwapCancel(token): nothing queued to drop, counted only */
		op2_fb_cancel_count++;
		/* who cancels: backboardd's stack for the first 4 and every 1500th (D3, 2026-12-04) */
		if (op2_fb_cancel_count <= 4 || (op2_fb_cancel_count % 1500) == 0) {
			op2_psnap_ustack("SwapCancel");
		}
		break;
	default:
		break;
	}

	for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
		args->scalarOutput[i] = i < outCount ? out[i] : 0;
	}
	static uint64_t op2_fb_logged_high = 0;
	bool should_log = false;
	if (selector < 64) {
		if (!(op2_fb_logged & (1ULL << selector))) {
			op2_fb_logged |= 1ULL << selector;
			should_log = true;
		}
	} else if (selector < 128) {
		uint32_t bit = selector - 64;
		if (!(op2_fb_logged_high & (1ULL << bit))) {
			op2_fb_logged_high |= 1ULL << bit;
			should_log = true;
		}
	}
	if (should_log) {
		char name[32];
		proc_selfname(name, sizeof(name));
		IOLog("OP2 FB: %s sel %u in %u/%u out %u/%u -> 0x%x\n", name, selector,
		    args->scalarInputCount, args->structureInputSize,
		    args->scalarOutputCount, args->structureOutputSize, ret);
	}
	return ret;
}
/*
 * ios15 (I9 D2): stand-ins for main's functions this file calls whose files are not on the iOS 15 kernel yet.
 *   op2_home_button_post  now in OP2Buttons.cpp (Home button, 2026-12-04).
 *   op2_threaddump_start  main's deadline thread dump; the iOS 15 kernel has its own (op2_dump_all_threads).
 *   OP2GPU::getInstance   now the real one in OP2GPU.cpp (ported 2026-12-05).
 */
/*
 * THERMAL (ported from main's osfmk/arm64/op2_snapshot.c, 2026-12-05). TSENS (msm8994: TYPE2 controller at 0xfc4a8000,
 * 16 sensors, status 0x1044 + 4n: 10-bit code, VALID 0x4000; fuses at 0xfc4bc000 + 0xd0, reference
 * drivers/thermal/msm8974-tsens.c tsens_calib_8994_sensors). Every 2 s: the hottest sensor. At op2_thot (default 70 C)
 * or above the A53s drop to 768 MHz and LK's voltage (op2_cpu_set_throttle), back up at op2_thot - 10. At op2_tcrit
 * (default 90 C) twice in a row: sync, panic -> reset to TWRP, whose kernel does thermal management. Reads only;
 * the clock change is op2_cpu_set_throttle's. One line a minute: "OP2 THERM: max <t> C".
 * Boot-args: op2_therm=0 off (and with it the boost), op2_thot, op2_tcrit.
 */
extern "C" void op2_fs_sync(void);
extern "C" bool op2_spmi_read(uint8_t sid, uint16_t addr, uint8_t *buf, uint32_t len);   /* OP2Battery.cpp */
extern "C" void op2_prof_start(void);
static volatile uint32_t *op2_tsens, *op2_tsens_fuse;
static int32_t op2_t_slope[16], op2_t_offset[16];   /* x1000, as the Linux driver */
static int op2_t_calibrated;
int op2_temp_max = -1000;                             /* last hottest reading, C */
int op2_temp_throttled;
int op2_therm_running;                                /* the boost waits for this */

static const int32_t op2_t_dt_slope[16] = { 2901, 2846, 3200, 3200, 3200, 3200, 3200, 3200, 3200, 3200, 3200, 3200,
	3200, 3200, 3200, 3200 };

static void
op2_tsens_calibrate(void)
{
	uint32_t d0 = op2_tsens_fuse[0xd0 / 4], d1 = op2_tsens_fuse[0xd4 / 4], d2 = op2_tsens_fuse[0xd8 / 4];
	uint32_t redun = (op2_tsens_fuse[0x464 / 4] & 0xe0000000u) >> 29;
	uint32_t mode = (d2 & 0x700000u) >> 20;
	int32_t point[16], base0 = 0, base1 = 0;
	if (redun != 3 && mode == 3) {
		base0 = (int32_t)(d0 & 0x3ff);
		base1 = (int32_t)((d0 & 0xffc00) >> 10);
		point[0] = (d0 >> 20) & 0xf; point[1] = (d0 >> 24) & 0xf; point[2] = (d0 >> 28) & 0xf;
		for (int i = 0; i < 8; i++) {
			point[3 + i] = (d1 >> (4 * i)) & 0xf;
		}
		for (int i = 0; i < 5; i++) {
			point[11 + i] = (d2 >> (4 * i)) & 0xf;
		}
		op2_t_calibrated = 1;
	} else {
		for (int i = 0; i < 16; i++) {
			point[i] = 532;
		}
	}
	for (int i = 0; i < 16; i++) {
		op2_t_slope[i] = op2_t_calibrated ? (base1 - base0) * 1000 / 90 : op2_t_dt_slope[i];
		if (op2_t_slope[i] <= 0) {
			op2_t_slope[i] = op2_t_dt_slope[i];
		}
		op2_t_offset[i] = (base0 + point[i]) * 1000 - 30 * op2_t_slope[i];
	}
	IOLog("OP2 THERM: TSENS fuses %08x %08x %08x redun %u mode %u: %s (base %d/%d)\n", d0, d1, d2, redun, mode,
	    op2_t_calibrated ? "two-point calibrated" : "uncalibrated defaults", base0, base1);
}

/* one sensor in C, or -1000 when it never reads valid */
static int
op2_tsens_read(int n)
{
	for (int tries = 0; tries < 3; tries++) {
		uint32_t v = op2_tsens[(0x1044 + 4 * n) / 4];
		if (v & 0x4000) {
			int32_t code = (int32_t)(v & 0x3ff);
			int32_t num = code * 1000 - op2_t_offset[n];
			return (num >= 0 ? num + op2_t_slope[n] / 2 : num - op2_t_slope[n] / 2) / op2_t_slope[n];
		}
	}
	return -1000;
}

extern "C" bool op2_usb_probe(void);   /* bsd/dev/op2_usb.c */
extern "C" void op2_usb_start(void);

static void __attribute__((noreturn))
op2_thermal_thread(__unused void *param, __unused wait_result_t wr)
{
	uint32_t hot = 70, crit = 90;   /* user's cap: below 800 MHz at 70 C and above */
	PE_parse_boot_argn("op2_thot", &hot, sizeof(hot));
	PE_parse_boot_argn("op2_tcrit", &crit, sizeof(crit));
	if (hot > 70) {
		hot = 70;   /* never above the user's 70 C */
	}
	/* bsd/dev/op2_usb.c: the CDC-ACM console (LK left the core powered and clocked), as on iOS 12; op2usb=0 off */
	if (op2_usb_probe()) {
		op2_usb_start();
	}
	int crit_count = 0, peak = -1000;
	uint32_t tcurve = 1;
	PE_parse_boot_argn("op2tcurve", &tcurve, sizeof(tcurve));
	op2_curve_on = tcurve != 0;
	int hist[5] = { 0 }, nh = 0, hi = 0, hot_hits = 0, cool_hits = 0;
	uint64_t hot_since = 0, last_duty_at = 0, oneSec, threeSec;
	nanoseconds_to_absolutetime(1 * NSEC_PER_SEC, &oneSec);
	nanoseconds_to_absolutetime(3 * NSEC_PER_SEC, &threeSec);
	for (uint32_t tick = 0;; tick++) {
		int t[16], mx = -1000, valid = 0;
		for (int i = 0; i < 16; i++) {
			t[i] = op2_tsens_read(i);
			if (t[i] > -1000) {
				valid++;
				if (t[i] > mx) {
					mx = t[i];
				}
			}
		}
		op2_temp_max = mx;
		if (mx > peak) {
			peak = mx;
		}
		if (tick == 0 || (tick % 1500) == 0) {   /* all sixteen at start and every 5 min (200 ms ticks) */
			IOLog("OP2 THERM: %d valid; C: %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d\n", valid, t[0], t[1],
			    t[2], t[3], t[4], t[5], t[6], t[7], t[8], t[9], t[10], t[11], t[12], t[13], t[14], t[15]);
		}
		if ((tick % 1500) == 150) {   /* 30 s after the start, then every 5 min */
			/* every switching supply, reads only (2026-12-16, heat: the whole chip is warm, not just the cores): PM8994 S1 to
			 * S12 (slave 1) and PMI8994 S1 to S3 (slave 3), as volt/mode/enable. Compare with TWRP's in HANDOVER. */
			char ln[220];
			int at = 0;
			for (int i = 0; i < 15 && at < (int)sizeof(ln) - 16; i++) {
				uint8_t r[7] = { 0 };
				uint16_t base = (uint16_t)(0x1440 + 0x300 * (i < 12 ? i : i - 12));
				bool ok = op2_spmi_read(i < 12 ? 1 : 3, base, r, 7);
				at += snprintf(ln + at, sizeof(ln) - (size_t)at, ok ? " %s%d %02x/%02x/%02x" : " %s%d -", i < 12 ? "S" : "P",
				    i < 12 ? i + 1 : i - 11, r[1], r[5], r[6]);
			}
			IOLog("OP2 RAILS:%s\n", ln);
		}
		if ((tick % 300) == 0) {   /* once a minute (200 ms ticks) */
			IOLog("OP2 THERM: max %d C (peak %d), curve duty %d/16%s\n", mx, peak,
			    op2_curve_duty, op2_curve_hot ? ", 70 C cap 768 MHz LK V" : "");
			/* the small cores' supply, PM8994 S8 (slave 1, 0x2900), reads only: 80 mV + 5 mV a step; 0x45/0x46 are
			 * the mode and the enable (2026-12-16, heat) */
			uint8_t vs[7] = { 0 };
			if (op2_spmi_read(1, 0x2940, vs, 7)) {
				IOLog("OP2 VOLT: small cores %u mV (S8 range %02x set %02x/%02x mode %02x on %02x)\n",
				    80 + 5 * (uint32_t)vs[1], vs[0], vs[1], vs[2], vs[5], vs[6]);
			} else {
				IOLog("OP2 VOLT: S8 not readable\n");
			}
		}
		if (valid > 0 && mx > -40 && mx < 150) {   /* plausible readings only drive decisions */
			if (op2_curve_on) {
				hist[hi] = mx;
				hi = (hi + 1) % 5;
				if (nh < 5) {
					nh++;
				}
				int sum = 0;
				for (int j = 0; j < nh; j++) {
					sum += hist[j];
				}
				int tavg10 = sum * 10 / nh;   /* 5-sample (1 s) moving average, tenths of C */
				uint64_t nowAbs = mach_absolute_time();
				if (!op2_curve_hot) {
					if ((tavg10 >= (int)hot * 10 && mx >= (int)hot - 1) || mx >= (int)hot + 3) {
						hot_hits++;
					} else {
						hot_hits = 0;
					}
					if (hot_hits >= 3) {
						op2_curve_hot = 1;
						op2_curve_duty = 0;
						op2_temp_throttled = 1;
						hot_since = nowAbs;
						hot_hits = 0;
						cool_hits = 0;
						last_duty_at = nowAbs;
						if (op2_cpu_lock != NULL) {
							IOLockLock(op2_cpu_lock);
							op2_cpu_thermal = 1;
							(void)op2_cpu_apply(0);
							IOLockUnlock(op2_cpu_lock);
						}
						IOLog("OP2 THERM CURVE: avg %d.%d C (max %d) reached %u C cap: 768 MHz + LK V\n",
						    tavg10 / 10, tavg10 % 10, mx, hot);
					} else if (nh == 5 && nowAbs - last_duty_at >= oneSec) {
						/* every 1 s at most, <=2/16 per step; 1 C above 55 C = -1/16 (~48 MHz avg) */
						int want = tavg10 <= 550 ? 16 : (tavg10 >= 695 ? 1 : 16 - (tavg10 - 550) / 10);
						int cur = op2_curve_duty;
						if (want != cur) {
							int step = want - cur;
							if (step > 2) step = 2;
							if (step < -2) step = -2;
							int nd = cur + step;
							op2_curve_duty = nd;
							last_duty_at = nowAbs;
							op2_temp_throttled = nd < 16;
							IOLog("OP2 THERM CURVE: avg %d.%d C -> %d/16 fast (~%u MHz avg, TURBO V)\n",
							    tavg10 / 10, tavg10 % 10, nd, 768u + 768u * (uint32_t)nd / 16u);
						} else {
							last_duty_at = nowAbs;
						}
					}
				} else {
					if (tavg10 <= ((int)hot - 9) * 10) {
						cool_hits++;
					} else {
						cool_hits = 0;
					}
					if (cool_hits >= 5 && nowAbs - hot_since >= threeSec) {
						op2_curve_hot = 0;
						op2_curve_duty = 8;   /* resume at half curve, not full 1536, after TURBO V restores */
						op2_temp_throttled = 1;
						cool_hits = 0;
						last_duty_at = nowAbs;
						if (op2_cpu_lock != NULL) {
							IOLockLock(op2_cpu_lock);
							op2_cpu_thermal = 0;
							IOLockUnlock(op2_cpu_lock);
						}
						IOLog("OP2 THERM CURVE: avg %d.%d C cooled clear of voltage offset: exit 768 MHz cap -> 8/16\n",
						    tavg10 / 10, tavg10 % 10);
					}
				}
			} else if (!op2_temp_throttled && mx >= (int)hot) {
				op2_temp_throttled = 1;
				int mhz = op2_cpu_set_throttle(1);
				IOLog("OP2 THERM: %d C >= %u: CPU throttled to ~%d MHz\n", mx, hot, mhz);
			} else if (!op2_curve_on && op2_temp_throttled && mx <= (int)hot - 2) {
				op2_temp_throttled = 0;
				int mhz = op2_cpu_set_throttle(0);
				IOLog("OP2 THERM: %d C: CPU back to ~%d MHz\n", mx, mhz);
			}
			crit_count = mx >= (int)crit ? crit_count + 1 : 0;
			if (crit_count >= 20) {   /* 20 x 200 ms = 4 s, same cutoff delay as 2 x 2 s before */
				IOLog("OP2 THERM: %d C >= %u twenty times: syncing and resetting to recovery\n", mx, crit);
				op2_fs_sync();
				IOSleep(2000);
				panic("OP2: thermal cutoff at %d C\n", mx);
			}
		}
		IOSleep(200);
	}
}

/* Was a stand-in on iOS 15 (main's deadline thread dump; this kernel has its own): now starts the thermal thread */
extern "C" void
op2_threaddump_start(void)
{
	static bool started;
	if (started) {
		return;
	}
	started = true;
	op2_prof_start();   /* osfmk/kern/op2_prof.c: kernel profiler, one report a minute */
	uint32_t therm = 1;
	PE_parse_boot_argn("op2_therm", &therm, sizeof(therm));
	if (!therm) {
		IOLog("OP2 THERM: off (op2_therm=0): no boost either\n");
		return;
	}
	op2_tsens = (volatile uint32_t *)ml_io_map(0xfc4a8000, 0x2000);
	op2_tsens_fuse = (volatile uint32_t *)ml_io_map(0xfc4bc000, 0x1000);
	if (!op2_tsens || !op2_tsens_fuse) {
		IOLog("OP2 THERM: cannot map TSENS: no boost\n");
		return;
	}
	op2_tsens_calibrate();
	thread_t th;
	if (kernel_thread_start(op2_thermal_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
		op2_therm_running = 1;
	}
}

#endif /* ARM64_BOARD_CONFIG_MSM8994 */
