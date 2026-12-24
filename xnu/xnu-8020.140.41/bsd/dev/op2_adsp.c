/*
 * Starts the Qualcomm sound processor (ADSP, Hexagon) on the OnePlus 2. 2026-12-16, step 3 of docs/SOUND-PLAN.md.
 *
 * Android's way (drivers/soc/qcom/peripheral-loader.c + subsys-pil-tz.c, LineageOS 15.1), seen working in TWRP:
 *   vote VDD_CX and the crypto clock -> TrustZone: here is the signed header -> TrustZone: this is its memory ->
 *   copy the segments -> TrustZone: check and start -> the ADSP reports "ready" and opens its channels in shared memory.
 * The firmware is read from the phone's own "modem" partition, read only. Nothing is written to the eMMC.
 *
 * Then the thread goes on as the sound driver, op2_audio.c.
 * Runs once, 25 s after iOS first draws its screen. Boot-arg op2adsp=0 turns it off.
 */
#if defined(ARM64_BOARD_CONFIG_MSM8994)

#include <sys/param.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
#include "op2_rpm.h"
#include "op2_fat16.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);
extern void *IOMallocContiguous(vm_size_t size, vm_size_t alignment, void *physicalAddress);
extern void IOSleep(unsigned int milliseconds);
extern void *IOMalloc(vm_size_t size);
extern void IOFree(void *address, vm_size_t size);
extern kern_return_t kernel_thread_start(thread_continue_t continuation, void *parameter, thread_t *new_thread);
extern void thread_deallocate(thread_t thread);
extern uint64_t op2_kernel_secs(void);
extern void op2_fs_sync(void);
extern int op2_emmc_lookup(const char *want, uint64_t *first, uint64_t *count);
extern int op2_emmc_read_raw(uint32_t lba, uint32_t n, uint8_t *buf);
extern void op2_audio_main(vm_offset_t ch, vm_offset_t fifo, uint32_t fifo_size, uint32_t buf_pa);
void op2_adsp_start(volatile uint64_t *ios_up_at);

#define ADSP_MEM       0x0ca00000UL           /* peripheral_mem in the device tree, below iOS's RAM */
#define ADSP_MEM_SIZE  0x01f00000UL
#define ADSP_PAS_ID    1U
#define ADSP_MAX_SEG   20U
#define SMEM_PHYS      0x06a00000UL
#define SMEM_SIZE      0x00200000UL
#define SMD_EDGE_ADSP  1U

#define SCM_PIL(cmd)   (0x02000200U | (cmd))  /* SIP call, service 2 (PIL) */
#define PAS_INIT       1U
#define PAS_MEM        2U
#define PAS_START      5U
#define SHARE_HEAP     0xbU
/*
 * Sound buffers: TrustZone keeps the ADSP out of other memory. Android opens this area for it at every start
 * (drivers/soc/qcom/shared_memory.c, device tree audio_heap, proc-id 1; address and size from TWRP's log). It is above
 * the RAM iOS uses (tools/mkadt.py: up to 0xac000000).
 */
#define AUDIO_HEAP     0xdf400000UL
#define AUDIO_HEAP_SZ  0x00800000UL

#define RPM_TYPE_CE    0x6563U                /* "ce": crypto engine clock, which TrustZone uses to check the image */
#define CE_KHZ         85710U
#define CX_CORNER      6U                     /* Android's 7 (super turbo): the RPM's number is one lower */

struct seg { uint32_t type, off, va, pa, filesz, memsz, flags, align; };

static uint32_t t0_ms;

static uint32_t
now_ms(void)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return (uint32_t)(ns / 1000000);
}

/*
 * TrustZone call. When an interrupt stops it, it answers 1 and wants the same registers back, x0 = 1 included
 * (Linux scm.c __scm_call_armv8_32): starting the ADSP takes about 80 ms, so that does happen.
 */
static int32_t
adsp_scm(uint32_t cmd, uint32_t arginfo, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t *ret, uint32_t *resumed)
{
	int32_t rc = -1;
	uint32_t loops = 0;
	for (int tries = 0; tries < 50; tries++) {
		register uint64_t r0 __asm__("x0") = SCM_PIL(cmd);
		register uint64_t r1 __asm__("x1") = arginfo;
		register uint64_t r2 __asm__("x2") = a0;
		register uint64_t r3 __asm__("x3") = a1;
		register uint64_t r4 __asm__("x4") = a2;
		register uint64_t r5 __asm__("x5") = a3;
		register uint64_t r6 __asm__("x6") = 0;
		loops = 0;
		do {
			__asm__ volatile("smc #0\n"
			    : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3), "+r"(r4), "+r"(r5), "+r"(r6)
			    :
			    : "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
		} while ((uint32_t)r0 == 1 && ++loops < 1000000);
		rc = (int32_t)(uint32_t)r0;
		*ret = (uint32_t)r1;
		if (rc != -12) {        /* SCM_V2_EBUSY: another core is in TrustZone */
			break;
		}
		IOSleep(10);
	}
	*resumed = loops;
	return rc;
}

/* The ADSP's memory is mapped as device memory: whole, aligned words only. n is rounded up to 8. */
static void
dev_copy(vm_offset_t dst, const uint8_t *src, uint32_t n)
{
	volatile uint32_t *d = (volatile uint32_t *)dst;
	uint32_t i, w;
	for (i = 0; i + 4 <= n; i += 4) {
		memcpy(&w, src + i, 4);
		d[i / 4] = w;
	}
	if (i < n) {
		w = 0;
		memcpy(&w, src + i, n - i);
		d[i / 4] = w;
	}
}

static void
dev_zero(vm_offset_t dst, uint32_t n)
{
	volatile uint32_t *d = (volatile uint32_t *)dst;
	for (uint32_t i = 0; i < n / 4; i++) {
		d[i] = 0;
	}
}

/* ---- shared memory, read only ---- */

static vm_offset_t smem;

static uint32_t
smem_rd(uint32_t off)
{
	return *(volatile uint32_t *)(smem + off);
}

/* Offset of an item in the common heap, 0 = not there. Table entries: allocated, offset, size, other base. */
static uint32_t
smem_item(uint32_t id, uint32_t *size)
{
	uint32_t e = 0xd0U + id * 16U;                 /* 4 proc_comm (64) + 32 versions (128) + heap info (16) */
	uint32_t off = smem_rd(e + 4), sz = smem_rd(e + 8);
	if (!smem_rd(e) || (smem_rd(e + 12) & ~3U) != 0 || (off & 3) || off >= SMEM_SIZE || sz > SMEM_SIZE - off) {
		return 0;
	}
	*size = sz;
	return off;
}

static void
smem_str(uint32_t off, uint32_t max, char *out)
{
	uint32_t i;
	for (i = 0; i < max; i++) {
		uint32_t w = smem_rd((off + i) & ~3U);
		char c = (char)(w >> (8 * ((off + i) & 3)));
		if (c == 0) break;
		out[i] = (c >= 0x20 && c < 0x7f) ? c : '.';
	}
	out[i] = 0;
}

/* Channels between the ADSP (edge 1) and us; a bit per table slot goes into *seen. Logs the new ones. */
static uint32_t
adsp_channels(uint64_t *seen, bool *apr)
{
	uint32_t sz = 0, n = 0, tbl = smem_item(13, &sz);
	if (!tbl) return 0;
	for (uint32_t i = 0; i < MIN(sz / 32, 64U); i++) {
		uint32_t e = tbl + i * 32, cid = smem_rd(e + 20), type = smem_rd(e + 24), csz = 0;
		char name[21];
		if (smem_rd(e + 28) == 0 || (type & 0xff) != SMD_EDGE_ADSP) continue;
		n++;
		if (*seen & (1ULL << i)) continue;
		*seen |= 1ULL << i;
		smem_str(e, 20, name);
		uint32_t ch = cid < 64 ? smem_item(14 + cid, &csz) : 0;
		printf("OP2 ADSP: +%u ms channel %u '%s' type 0x%x: our side %u, its side %u\n", now_ms() - t0_ms, cid, name, type,
		    ch ? smem_rd(ch) : 99, (ch && csz >= 40) ? smem_rd(ch + 20) : 99);
		if (strncmp(name, "apr_audio_svc", 20) == 0) *apr = true;
	}
	return n;
}

/* The ADSP's "ready" word: item 443, entry "slave-kernel": 1 = fatal error, 2 = ready, 4 = power votes no longer needed */
static uint32_t
adsp_smp2p(bool say)
{
	uint32_t sz = 0, o = smem_item(443, &sz), v = 0;
	if (!o || sz < 340 || smem_rd(o) != 0x504d5324U) return 0;
	for (uint32_t i = 0; i < 16; i++) {
		char name[17];
		smem_str(o + 20 + i * 20, 16, name);
		if (!name[0]) continue;
		if (strncmp(name, "slave-kernel", 16) == 0) v = smem_rd(o + 20 + i * 20 + 16) | 0x80000000U;
		if (say) printf("OP2 ADSP: flag '%s' = 0x%x\n", name, smem_rd(o + 20 + i * 20 + 16));
	}
	return v;
}

static bool cx_lowered;
static int cx_low_corner = -1;
static uint32_t cx_last_poll;

/* After ADSP flag 4 ("votes-done": its power votes are no longer needed), drop the VDD_CX corner vote from
 * CX_CORNER to op2cxlow (default OP2_RPM_CORNER_SVS_HIGH = 4; 0 keeps CX_CORNER). */
void
op2_adsp_cx_poll(void)
{
	if (cx_lowered) return;
	if (cx_low_corner < 0) {
		int v = OP2_RPM_CORNER_SVS_HIGH;
		PE_parse_boot_argn("op2cxlow", &v, sizeof(v));
		if (v < 0 || v > 7) v = OP2_RPM_CORNER_SVS_HIGH;
		cx_low_corner = v;
	}
	if (cx_low_corner == 0) { cx_lowered = true; return; }
	uint32_t ms = now_ms();
	if (cx_last_poll != 0 && ms - cx_last_poll < 500) return;
	cx_last_poll = ms;
	uint32_t flags = adsp_smp2p(false);
	if (!(flags & 4) || (flags & 1)) return;             /* not votes-done yet, or ADSP fatal error */
	if (op2_rpm_set_corner(OP2_RPM_RSC_SMPA, 1, (uint32_t)cx_low_corner)) {
		cx_lowered = true;
		printf("OP2 ADSP: +%u ms VDD_CX corner vote lowered %u -> %d after votes-done (flags 0x%x)\n",
		    now_ms() - t0_ms, CX_CORNER, cx_low_corner, flags & 0x7fffffff);
	} else {
		printf("OP2 ADSP: VDD_CX corner vote %d failed, will retry\n", cx_low_corner);
	}
}

/* ---- firmware ---- */

static uint64_t fw_first, fw_count;

static int
fw_read(__unused void *ctx, uint32_t s, uint32_t n, uint8_t *buf)
{
	if (s >= fw_count || n > fw_count - s) return 1;
	return op2_emmc_read_raw((uint32_t)(fw_first + s), n, buf);
}

static int
fw_load(struct op2_fat *f, uint32_t dir, const char *name, uint32_t want, uint8_t *buf, uint32_t max, uint32_t *size)
{
	uint32_t cl = 0, sz = 0;
	int rc = op2_fat_find(f, dir, name, 0, &cl, &sz);
	if (rc) return rc;
	if (sz == 0 || sz > max || (want && sz != want)) return 20;
	*size = sz;
	rc = op2_fat_load(f, cl, sz, buf);
	return rc ? 30 + rc : 0;
}

static bool
adsp_boot(void)
{
	static struct op2_fat fat;
	uint32_t dir = 0, sz = 0, ret = 0, res = 0, lo = ~0U, hi = 0, big = 0;
	struct seg seg[ADSP_MAX_SEG];
	int32_t rc;
	uint8_t *mdt = NULL, *buf = NULL;
	vm_offset_t mem;
	bool ok = false;

	if (op2_emmc_lookup("modem", &fw_first, &fw_count) != 0 ||
	    (rc = op2_fat_open(&fat, fw_read, NULL, (uint32_t)fw_count)) != 0 ||
	    (rc = op2_fat_find(&fat, 0, "IMAGE      ", 1, &dir, &sz)) != 0) {
		printf("OP2 ADSP: no readable firmware partition\n");
		return false;
	}
	/* The header goes to TrustZone by physical address: contiguous, below 4 GB, written back from the cache */
	mdt = (uint8_t *)IOMallocContiguous(0x4000, 0x4000, NULL);
	uint64_t pa = mdt ? kvtophys((vm_offset_t)mdt) : 0;
	if (!pa || pa >= (1ULL << 32) - 0x4000) {
		printf("OP2 ADSP: no memory for the header\n");
		return false;
	}
	bzero(mdt, 0x4000);
	rc = fw_load(&fat, dir, "ADSP    MDT", 0, mdt, 0x4000, &sz);
	uint32_t ph = op2_le32(mdt + 28), nph = op2_le16(mdt + 44);
	if (rc || sz < 52 || op2_le32(mdt) != 0x464c457fU || mdt[4] != 1 || op2_le16(mdt + 42) != 32 || nph == 0 ||
	    nph > ADSP_MAX_SEG || ph > sz || nph * 32 > sz - ph) {
		printf("OP2 ADSP: bad header (%d, %u bytes)\n", rc, sz);
		return false;
	}
	memcpy(seg, mdt + ph, nph * 32);
	for (uint32_t i = 0; i < nph; i++) {
		struct seg *s = &seg[i];
		if (s->type != 1 || (s->flags & 0x07000000) == 0x02000000 || s->memsz == 0) {
			s->memsz = 0;                           /* not for loading */
			continue;
		}
		if (!(s->flags & (1U << 27)) || (s->pa & 3) || s->filesz > s->memsz || s->memsz > ADSP_MEM_SIZE ||
		    s->pa > 0xffffffffU - s->memsz) {
			printf("OP2 ADSP: segment %u not usable\n", i);
			return false;
		}
		lo = MIN(lo, s->pa);
		hi = MAX(hi, s->pa + s->memsz);
		big = MAX(big, s->filesz);
	}
	hi = (hi + 0xfffU) & ~0xfffU;
	if (hi <= lo || (lo & 0xfffU) || hi - lo > ADSP_MEM_SIZE || big == 0) {
		printf("OP2 ADSP: the image does not fit (0x%x-0x%x)\n", lo, hi);
		return false;
	}
	big = (big + 511) & ~511U;
	buf = (uint8_t *)IOMalloc(big);
	mem = ml_io_map(ADSP_MEM, ADSP_MEM_SIZE);
	if (!buf || !mem) {
		printf("OP2 ADSP: no memory for the copy\n");
		goto out;
	}
	for (vm_offset_t a = (vm_offset_t)mdt; a < (vm_offset_t)mdt + 0x4000; a += 64) {
		__asm__ volatile("dc civac, %0" : : "r"(a) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");

	uint32_t k = OP2_RPM_KEY_KHZ, v = CE_KHZ;
	bool cx = op2_rpm_set_corner(OP2_RPM_RSC_SMPA, 1, CX_CORNER);
	bool ce = op2_rpm_request(OP2_RPM_SET_ACTIVE, RPM_TYPE_CE, 0, &k, &v, 1);
	printf("OP2 ADSP: +%u ms header %u bytes, %u segments, 0x%x-0x%x; votes: power %s, crypto clock %s\n", now_ms() - t0_ms,
	    sz, nph, lo, hi, cx ? "ok" : "FAILED", ce ? "ok" : "FAILED");
	if (!cx || !ce) goto unvote;

	rc = adsp_scm(PAS_INIT, 0x82, ADSP_PAS_ID, (uint32_t)pa, 0, 0, &ret, &res);    /* 2 arguments, the second a buffer */
	printf("OP2 ADSP: +%u ms TrustZone header check: %d, %u (resumed %u)\n", now_ms() - t0_ms, rc, ret, res);
	if (rc || ret) goto unvote;
	rc = adsp_scm(PAS_MEM, 3, ADSP_PAS_ID, (uint32_t)ADSP_MEM, hi - lo, 0, &ret, &res);
	printf("OP2 ADSP: +%u ms TrustZone memory 0x%lx + 0x%x: %d, %u\n", now_ms() - t0_ms, ADSP_MEM, hi - lo, rc, ret);
	if (rc || ret) goto unvote;

	for (uint32_t i = 0; i < nph; i++) {
		struct seg *s = &seg[i];
		char name[12] = "ADSP    B00";
		if (s->memsz == 0) continue;
		name[9] = (char)('0' + i / 10);
		name[10] = (char)('0' + i % 10);
		vm_offset_t d = mem + (s->pa - lo);
		uint32_t done = 0;
		if (s->filesz) {
			rc = fw_load(&fat, dir, name, s->filesz, buf, big, &sz);
			if (rc) {
				printf("OP2 ADSP: %s: read failed (%d)\n", name, rc);
				goto unvote;
			}
			dev_copy(d, buf, s->filesz);
			done = (s->filesz + 3) & ~3U;
		}
		if (done < s->memsz) dev_zero(d + done, (s->memsz - done + 3) & ~3U);
	}
	__asm__ volatile("dsb sy" ::: "memory");
	printf("OP2 ADSP: +%u ms firmware copied; starting\n", now_ms() - t0_ms);

	rc = adsp_scm(PAS_START, 1, ADSP_PAS_ID, 0, 0, 0, &ret, &res);
	printf("OP2 ADSP: +%u ms TrustZone start: %d, %u (resumed %u)\n", now_ms() - t0_ms, rc, ret, res);
	ok = rc == 0 && ret == 0;
unvote:
	/* The crypto clock was only for the check. VDD_CX stays at CX_CORNER only until votes-done (flag 4), which
	 * op2_adsp_cx_poll() then lowers; if the ADSP never comes up cleanly the vote stays. */
	v = 0;
	if (ce && !op2_rpm_request(OP2_RPM_SET_ACTIVE, RPM_TYPE_CE, 0, &k, &v, 1)) {
		printf("OP2 ADSP: crypto clock vote not removed\n");
	}
out:
	if (buf) IOFree(buf, big);
	return ok;      /* mdt stays allocated: 16 kB that TrustZone has seen */
}

static void
op2_adsp_thread(void *param, __unused wait_result_t wr)
{
	volatile uint64_t *up = (volatile uint64_t *)param;
	uint64_t seen = 0;
	uint32_t n = 0, flags = 0, last = 0, sz = 0, o;
	bool apr = false;

	while (*up == 0 || op2_kernel_secs() < *up + 25) {
		IOSleep(1000);
	}
	smem = ml_io_map(SMEM_PHYS, SMEM_SIZE);
	if (!smem || (smem_rd(64 + 7 * 4) >> 16) != 11 || smem_rd(0xc0) != 1) {
		printf("OP2 ADSP: shared memory not as expected, not started\n");
		return;
	}
	t0_ms = now_ms();
	printf("OP2 ADSP: starting the sound processor; before: %u channels, flags 0x%x\n", adsp_channels(&seen, &apr),
	    adsp_smp2p(true));
	uint32_t ret = 0, res = 0;
	int32_t rc = adsp_scm(SHARE_HEAP, 4, (uint32_t)AUDIO_HEAP, (uint32_t)AUDIO_HEAP_SZ, 1, 3, &ret, &res);
	printf("OP2 ADSP: TrustZone opens the sound buffers for it: %d, %u\n", rc, ret);
	op2_fs_sync();          /* should this hang the phone, the disk is in order */
	if (!adsp_boot()) {
		printf("OP2 ADSP: NOT started\n");
		return;
	}
	for (int i = 0; i < 1000 && !apr; i++) {        /* 10 s at most */
		n = adsp_channels(&seen, &apr);
		flags = adsp_smp2p(false);
		op2_adsp_cx_poll();
		if (flags != last) {
			printf("OP2 ADSP: +%u ms flags 0x%x%s%s%s\n", now_ms() - t0_ms, flags & 0x7fffffff, flags & 2 ? " ready" : "",
			    flags & 4 ? " votes-done" : "", flags & 1 ? " FATAL" : "");
			last = flags;
		}
		IOSleep(10);
	}
	adsp_smp2p(true);
	if ((o = smem_item(423, &sz)) != 0) {           /* why it crashed, if it did */
		char why[81];
		smem_str(o, MIN(sz, 80U), why);
		if (why[0]) printf("OP2 ADSP: crash text: %s\n", why);
	}
	printf("OP2 ADSP: result: %u channels, flags 0x%x, apr_audio_svc %s\n", n, flags & 0x7fffffff, apr ? "present" : "MISSING");
	if (rc != 0 || !apr) {
		return;
	}
	IOSleep(200);           /* the channels after it */
	(void)adsp_channels(&seen, &apr);
	uint32_t tsz = 0, csz = 0, fsz = 0, tbl = smem_item(13, &tsz);
	for (uint32_t i = 0; tbl && i < MIN(tsz / 32, 64U); i++) {
		uint32_t e = tbl + i * 32, cid = smem_rd(e + 20);
		char name[21];
		smem_str(e, 20, name);
		if (smem_rd(e + 28) == 0 || (smem_rd(e + 24) & 0xff) != SMD_EDGE_ADSP || cid >= 64 ||
		    strncmp(name, "apr_audio_svc", 20) != 0) {
			continue;
		}
		uint32_t ch = smem_item(14 + cid, &csz), ff = smem_item(338 + cid, &fsz);
		if (ch && ff && csz == 40 && fsz >= 2048 && fsz <= 0x40000) {
			op2_audio_main(smem + ch, smem + ff, fsz / 2, (uint32_t)AUDIO_HEAP);
		} else {
			printf("OP2 ADSP: sound channel not as expected (%u, %u)\n", csz, fsz);
		}
		return;
	}
}

void
op2_adsp_start(volatile uint64_t *ios_up_at)
{
	uint32_t on = 1;
	thread_t th;
	PE_parse_boot_argn("op2adsp", &on, sizeof(on));
	if (on && kernel_thread_start(op2_adsp_thread, (void *)(uintptr_t)ios_up_at, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}

#endif /* ARM64_BOARD_CONFIG_MSM8994 */
