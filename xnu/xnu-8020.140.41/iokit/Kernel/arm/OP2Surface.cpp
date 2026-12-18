/*
 * Built-in IOSurface for OnePlus 2 (MSM8994).
 *
 * Apple's IOSurface kext is closed. IOSurface.framework finds
 * IOServiceNameMatching("IOCoreSurfaceRoot"), opens it with type 0 and
 * talks to the user client below:
 *
 *   sel 13  limits: struct out 0x18, u16 at +0x16 must be 1 (ABI version),
 *           +0 offset alignment mask, +4 bytes-per-row alignment mask,
 *           +8 / +0xc / +0x10 maximum bytes per row / width / height
 *   sel 0   create: scalar [parent id], struct in = serialized property
 *           dictionary (binary or XML), struct out = lock result (0xa68)
 *   sel 4   lookup by id: scalar [id], struct out = lock result
 *   sel 34  lookup by mach port: scalar [port name], struct out = lock result
 *   sel 35  create mach port: scalars [id, options], scalar out [port name]
 *   traps   0/1 use count +/- (id, category), 2 lock / 3 unlock
 *           (id, options, &seed), 4/5 release (id)
 *
 * The lock result tells the library where the surface lives in the
 * caller's address space: +0 pixels, +8 shared state page (registry id,
 * seed at +0xc), +0x10 timestamps, then id, sizes and geometry.
 * Every surface is wired kernel memory mapped into each task that creates
 * or looks it up; mappings are counted per client and dropped on release.
 */
#include "OP2Surface.h"
extern "C" void op2_psnap_ustack(const char *tag);
extern "C" int op2_psnap_called_by(uint64_t via_lo, uint64_t via_hi, uint64_t lo, uint64_t hi);
uint64_t op2_surf_creates, op2_surf_create_fails;   /* read by OP2Framebuffer.cpp */
/*
 * Direct scanout of client surfaces (boot-arg op2fb_direct=1, 2026-12-04): CoreAnimation's 1080x1920 pages in the
 * carveout, read by the panel directly. Default 0, as on iOS 12: client surfaces in normal memory, each frame copied
 * into the framebuffer's own back buffer and flipped with the tear check, so the panel never reads a page
 * CoreAnimation may be drawing into (direct scanout tore).
 * 2026-12-09: ON BY DEFAULT WHEN THE GPU DRAWS (metal>=2); op2fb_direct=0 turns it off, op2fb_direct=1 forces it on.
 * With the GPU drawing and the tear check on, a present costs 0.05-0.5 ms instead of the 28-35 ms CPU copy, the
 * screen held 28-29 fps (the 30 fps kick cap), backboardd drew 544 frames by 250 s against 422, 51 C peak, and the
 * user saw no tearing (logs/usb-20261209-165028.log). The old ~8 fps (CoreAnimation waiting for pages) did not
 * return: 1 SwapWait wait, 0 timeouts. Software rendering keeps the copy (CPU drawing into write-combined memory).
 * (Ported 2026-12-13 from branch rescue-20261212, where the 9 Dec work was saved after another agent's reset.)
 */
static bool op2_gpu_renders(void);
extern "C" bool op2_fb_direct_scanout(void);
extern "C" bool
op2_fb_direct_scanout(void)
{
	static int v = -1;
	if (v < 0) {
		int a = op2_gpu_renders() ? 1 : 0;   /* 2026-12-09: default on with the GPU (above) */
		PE_parse_boot_argn("op2fb_direct", &a, sizeof(a));
		v = (a == 1);
	}
	return v == 1;
}

#if defined(ARM64_BOARD_CONFIG_MSM8994)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/system.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>

/*
 * G5b: with CoreAnimation on the GPU (metal=2 or more), a surface's pages are written by the GPU, which does not see
 * the CPU's caches, and written by CPU writers (SpringBoard drawing a layer) through cached mappings and then read by the GPU. On a writer's unlock its lines are cleaned to RAM (as hakios does
 * before GPU use), so the GPU samples what the CPU drew.
 */
static inline void
op2_civac(vm_offset_t va, vm_size_t size)
{
	vm_offset_t addr = va & ~63ULL;
	vm_offset_t end = (va + size + 63ULL) & ~63ULL;
	__asm__ volatile("dsb sy" ::: "memory");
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
#include <libkern/c++/OSUnserialize.h>
#include <sys/proc.h>

#ifndef IOMallocData
#define IOMallocData(sz) IOMalloc(sz)
#endif
#ifndef IOFreeData
#define IOFreeData(p, sz) IOFree((p), (sz))
#endif
#ifndef IOMallocZeroData   /* 8020 has it (IOLib.h); 4903 did not */
static inline void *
IOMallocZeroData(vm_size_t sz)
{
	void *p = IOMalloc(sz);
	if (p != NULL) {
		bzero(p, sz);
	}
	return p;
}
#endif

enum {
	kOP2SurfaceCreate             = 0,
	kOP2SurfaceRelease            = 1,
	kOP2SurfaceLock               = 2,
	kOP2SurfaceUnlock             = 3,
	kOP2SurfaceLookup             = 4,
	kOP2SurfaceSetValues          = 9,
	kOP2SurfaceCopyValues         = 10,
	kOP2SurfaceLimits             = 13,
	/*
	 * iOS 15 numbers (IOSurfaceClientLookupFromMachPort / CreateMachPortWithOptions); iOS 12's were 33/34. With those
	 * no surface could go to another process by port: HEIC decoding stopped at -12780 (canvas to mediaserverd),
	 * MapKit's snapshot service crashed on the missing port. Second attempt, 2026-12-14; the first (2026-12-09) also
	 * let backboardd open the panel's own surface: see kOP2SurfaceLookupFromPort below.
	 * Still refused, on purpose, as that day showed: 27 SetBulkAttachments (backboardd drew into the surface on
	 * screen), 43 detach mode (an app's surface filled the panel).
	 */
	kOP2SurfaceLookupFromPort     = 34,
	kOP2SurfaceCreatePort         = 35,
	/* iOS 12 IOSurface.framework selectors (IOSurfaceClient* in the shared cache), 2026-11-17 */
	kOP2SurfaceSetYCbCrMatrix     = 5,
	kOP2SurfaceRemoveValue        = 11,
	kOP2SurfaceIncrementUseCount  = 14,
	kOP2SurfaceDecrementUseCount  = 15,
	kOP2SurfaceSetPurgeable       = 20,
	kOP2SurfaceIsTiled            = 22,
	kOP2SurfaceSetBulkAttachments = 26,
};

enum {
	kOP2SurfaceTrapIncrementUse   = 0,
	kOP2SurfaceTrapDecrementUse   = 1,
	kOP2SurfaceTrapLock           = 2,
	kOP2SurfaceTrapUnlock         = 3,
	kOP2SurfaceTrapRelease        = 4,
	kOP2SurfaceTrapReleaseFailed  = 5,
};

#define OP2_SURFACE_RESULT_SIZE       0xa68
#define OP2_SURFACE_PLANE_BASE        0x60    /* iOS 15.6; iOS 12: 0x50 */
#define OP2_SURFACE_PLANE_STRIDE      0x78    /* iOS 15.6; iOS 12: 0x6c */
#ifndef OP2_SURFACE_MAX_ID
#define OP2_SURFACE_MAX_ID            4096
#endif
#define OP2_SURFACE_MAX_DIM           16384
#define OP2_SURFACE_REPORT_DIM        8192    /* maximum told to apps: OP2Metal's texture limit */
#define OP2_SURFACE_MAX_ALLOC         (256u << 20)
#define OP2_SURFACE_MAX_PROPS         (64u << 10)
#define OP2_SURFACE_ROW_ALIGN         64
#define OP2_SURFACE_TIMESTAMPS        0x800   /* offset in the state page */
#define OP2_SURFACE_STATE_SEED        0xc     /* u32 in the state page */
/*
 * The values (IOSurfaceSetValue/CopyAllValues). IOSurface.framework (12.5.7, IOSurfaceClient copyAllValues) reads
 * the state page first: +0x18 is a generation it compares with the one it cached, +0x20 the serialized size it
 * sizes its buffer by, and while +0x20 is 0 it answers NULL WITHOUT asking the kernel. CoreVideo hands that NULL to
 * CFDictionaryApplyFunction: SpringBoard's Settings > Wallpaper crash (rounds fable-30..32, CoreVideo+0x18fe0).
 */
#define OP2_SURFACE_STATE_VALUES_GEN  0x18
/*
 * How many processes use the surface: IOSurfaceIsInUse (iOS 15.6, 0x1ad8c3168) is only "state page +0x14 != 0". It
 * was never written, so every pool got the same surface back at once. CMPhoto decoded the next tiles of a picture
 * over the one it was still converting: the iOS 15 wallpaper came out in strips of tiles N, N+1, N+2 (2026-12-14).
 */
#define OP2_SURFACE_STATE_USE_COUNT   0x14
#define OP2_SURFACE_STATE_VALUES_SIZE 0x20
#define kIOSurfaceLockReadOnly        0x1

static IOLock      *op2_surface_lock;
static OP2Surface  *op2_surface_table[OP2_SURFACE_MAX_ID];
static uint32_t     op2_surface_users[OP2_SURFACE_MAX_ID];
static uint32_t     op2_surface_next_id = 1;
static uint32_t     op2_surface_creates_logged;
static OP2Surface  *op2_surface_panel;     /* the framebuffer's own (op2_surface_create_physical); only compared */
static uint64_t     op2_surface_wired;       /* bytes of buffer surfaces */
#define OP2_SURFACE_WIRED_MAX         (1536ull << 20)

OSDefineMetaClassAndStructors(OP2Surface, OSObject);

/*
 * Phase 8 MDP5 Direct Scanout Carveout Allocator:
 * Slot 0 is reserved for AppleCLCD default surface (fPhys = 0x03400000).
 * Slots 1..3 (0x03c00000, 0x04400000, 0x04c00000; 8 MiB each since 2026-12-04) are dynamically assigned
 * to full-screen client display surfaces (1080x1920 or 1242x2208) so the MDP5 hardware
 * can scan out directly via DMA without CPU memory copy.
 */
static bool op2_carveout_used[OP2_CARVEOUT_MAX_SLOTS] = { true, false, false, false };
static IOLock *op2_carveout_lock = NULL;

uint64_t
op2_carveout_alloc_slot(uint32_t size)
{
	if (size > OP2_CARVEOUT_SLOT_SIZE) {
		return 0;
	}
	if (op2_carveout_lock == NULL) {
		IOLock *lock = IOLockAlloc();
		if (!OSCompareAndSwapPtr(NULL, lock, &op2_carveout_lock)) {
			IOLockFree(lock);
		}
	}
	IOLockLock(op2_carveout_lock);
	uint64_t phys = 0;
	for (uint32_t i = 1; i < OP2_CARVEOUT_MAX_SLOTS; i++) {
		if (!op2_carveout_used[i]) {
			op2_carveout_used[i] = true;
			phys = OP2_CARVEOUT_BASE + OP2_CARVEOUT_SLOT0_SIZE + (uint64_t)(i - 1) * OP2_CARVEOUT_SLOT_SIZE;
			break;
		}
	}
	IOLockUnlock(op2_carveout_lock);
	return phys;
}

void
op2_carveout_free_slot(uint64_t phys)
{
	if (phys < OP2_CARVEOUT_BASE + OP2_CARVEOUT_SLOT0_SIZE ||
	    phys >= OP2_CARVEOUT_BASE + OP2_CARVEOUT_SIZE ||
	    op2_carveout_lock == NULL) {
		return;
	}
	uint32_t slot = 1 + (uint32_t)((phys - (OP2_CARVEOUT_BASE + OP2_CARVEOUT_SLOT0_SIZE)) / OP2_CARVEOUT_SLOT_SIZE);
	if (slot >= 1 && slot < OP2_CARVEOUT_MAX_SLOTS) {
		IOLockLock(op2_carveout_lock);
		op2_carveout_used[slot] = false;
		IOLockUnlock(op2_carveout_lock);
	}
}

/*
 * 2026-12-08 wallpaper probe: is the default HEIC wallpaper decoded at all? SpringBoard decodes it in 512x512 '420f'
 * tiles and assembles a 2592x2592 BGRA image, but the saved wallpaper came out all zero. On a write unlock and on
 * free of a 420f/420v surface or a large BGRA one, sample a 16x16 grid: luma/chroma (or BGRA) min, max, non-zero
 * count, centre value. 40 lines each; IOLog + kept log; op2surfprobe=0 off.
 */
extern "C" void op2_keep(const char *fmt, ...) __printflike(1, 2);
static volatile SInt32 op2_surf_probe_lines[2];   /* unlock: 40, free: 40 */

static void
op2_surface_content_probe(OP2Surface *s, const char *where)
{
	static int enabled = -1;
	if (enabled < 0) {
		uint32_t v = 1;
		PE_parse_boot_argn("op2surfprobe", &v, sizeof(v));
		enabled = v != 0;
	}
	if (!enabled || s == NULL) {
		return;
	}
	bool yuv = s->pixelFormat == 0x34323066 || s->pixelFormat == 0x34323076;   /* '420f' '420v' */
	bool big = s->pixelFormat == 0x42475241 && s->width >= 1024 && s->height >= 256;
	if (!yuv && !big) {
		return;
	}
	if (OSIncrementAtomic(&op2_surf_probe_lines[where[0] == 'f']) >= 40) {
		return;
	}
	char who[20];
	proc_selfname(who, sizeof(who));
	uint8_t *p = (uint8_t *)s->kernelBuffer;
	if (p == NULL || s->width == 0 || s->height == 0) {
		IOLog("OP2 SURF PROBE: %s %s id %u %ux%u: no kernel mapping\n", where, who, s->id, s->width, s->height);
		op2_keep("OP2 SURF PROBE: %s %s id %u %ux%u: no kernel mapping", where, who, s->id, s->width, s->height);
		return;
	}
	op2_civac((vm_offset_t)p, (vm_size_t)s->allocSize);
	if (yuv) {
		uint32_t o0 = s->planeCount >= 1 ? s->planes[0].offset : 0;
		uint32_t b0 = s->planeCount >= 1 && s->planes[0].bytesPerRow ? s->planes[0].bytesPerRow : s->bytesPerRow;
		uint32_t o1 = s->planeCount >= 2 ? s->planes[1].offset : 0;
		uint32_t b1 = s->planeCount >= 2 ? s->planes[1].bytesPerRow : 0;
		unsigned ymin = 255, ymax = 0, ynz = 0, cmin = 255, cmax = 0, cnz = 0;
		for (uint32_t gy = 0; gy < 16; gy++) {
			for (uint32_t gx = 0; gx < 16; gx++) {
				uint32_t x = (gx * 2 + 1) * s->width / 32, y = (gy * 2 + 1) * s->height / 32;
				uint64_t oy = (uint64_t)o0 + (uint64_t)y * b0 + x;
				if (oy < s->allocSize) {
					unsigned v = p[oy];
					ymin = v < ymin ? v : ymin; ymax = v > ymax ? v : ymax; ynz += v != 0;
				}
				if (b1) {
					uint64_t oc = (uint64_t)o1 + (uint64_t)(y / 2) * b1 + (x & ~1U);
					if (oc + 1 < s->allocSize) {
						unsigned v = p[oc], w = p[oc + 1];
						unsigned m = v < w ? v : w, M = v > w ? v : w;
						cmin = m < cmin ? m : cmin; cmax = M > cmax ? M : cmax; cnz += (v | w) != 0;
					}
				}
			}
		}
		uint64_t oc = (uint64_t)o0 + (uint64_t)(s->height / 2) * b0 + s->width / 2;
		IOLog("OP2 SURF PROBE: %s %s id %u %ux%u Y min %u max %u nz %u/256 centre %u, CbCr min %u max %u nz %u "
		    "(planes %u off %u/%u bpr %u/%u)\n", where, who, s->id, s->width, s->height, ymin, ymax, ynz,
		    oc < s->allocSize ? p[oc] : 0, cmin, cmax, cnz, s->planeCount, o0, o1, b0, b1);
		op2_keep("OP2 SURF PROBE: %s %s id %u %ux%u Y %u-%u nz %u c %u CbCr %u-%u nz %u", where, who, s->id,
		    s->width, s->height, ymin, ymax, ynz, oc < s->allocSize ? p[oc] : 0, cmin, cmax, cnz);
	} else {
		unsigned nz = 0, opaque = 0;
		uint32_t lo = 0xffffffff, hi = 0;
		for (uint32_t gy = 0; gy < 16; gy++) {
			for (uint32_t gx = 0; gx < 16; gx++) {
				uint32_t x = (gx * 2 + 1) * s->width / 32, y = (gy * 2 + 1) * s->height / 32;
				uint64_t o = (uint64_t)s->offset + (uint64_t)y * s->bytesPerRow + (uint64_t)x * 4;
				if (o + 4 <= s->allocSize) {
					uint32_t v = *(uint32_t *)(p + o);
					nz += v != 0; opaque += (v >> 24) == 0xff;
					lo = v < lo ? v : lo; hi = v > hi ? v : hi;
				}
			}
		}
		uint64_t oc = (uint64_t)s->offset + (uint64_t)(s->height / 2) * s->bytesPerRow + (uint64_t)(s->width / 2) * 4;
		uint32_t c = oc + 4 <= s->allocSize ? *(uint32_t *)(p + oc) : 0;
		IOLog("OP2 SURF PROBE: %s %s id %u %ux%u BGRA nz %u/256 opaque %u lo %08x hi %08x centre %08x\n",
		    where, who, s->id, s->width, s->height, nz, opaque, lo, hi, c);
		op2_keep("OP2 SURF PROBE: %s %s id %u %ux%u BGRA nz %u opaque %u lo %08x hi %08x c %08x",
		    where, who, s->id, s->width, s->height, nz, opaque, lo, hi, c);
	}
}

void
OP2Surface::free()
{
	op2_surface_content_probe(this, "free");
	if (memory != NULL) {
		IOPhysicalLength segLen = 0;
		uint64_t phys = (uint64_t)memory->getPhysicalSegment(0, &segLen);
		if (phys >= OP2_CARVEOUT_BASE + OP2_CARVEOUT_SLOT0_SIZE &&
		    phys < OP2_CARVEOUT_BASE + OP2_CARVEOUT_SIZE) {
			op2_carveout_free_slot(phys);
		} else if (OSDynamicCast(IOBufferMemoryDescriptor, memory) != NULL) {
			OSAddAtomic64(-(SInt64)allocSize, (volatile SInt64 *)&op2_surface_wired);
		}
	}
	OSSafeReleaseNULL(kernelMap);
	OSSafeReleaseNULL(memory);
	if (poolLen) {
		op2_gpu_pool_give(poolOff, poolLen);   /* after the descriptor (and any mapping of it) is gone */
		poolLen = 0;
	}
	OSSafeReleaseNULL(values);
	OSSafeReleaseNULL(state);
	OSObject::free();
}

uintptr_t
OP2Surface::kernelAddress()
{
	if (kernelBuffer != NULL) {
		return (uintptr_t)kernelBuffer;
	}
	IOBufferMemoryDescriptor *buffer = OSDynamicCast(IOBufferMemoryDescriptor, (OSObject *)memory);
	if (buffer != NULL) {
		kernelBuffer = buffer->getBytesNoCopy();
		return (uintptr_t)kernelBuffer;
	}
	IOLockLock(op2_surface_lock);
	if (kernelMap == NULL && memory != NULL) {
		kernelMap = memory->map(kIOMapWriteCombineCache);
	}
	if (kernelMap != NULL) {
		kernelBuffer = (void *)kernelMap->getVirtualAddress();
	}
	IOLockUnlock(op2_surface_lock);
	return (uintptr_t)kernelBuffer;
}

static uint32_t *
op2_surface_seed(OP2Surface *s)
{
	return (uint32_t *)(void *)((uint8_t *)s->state->getBytesNoCopy() + OP2_SURFACE_STATE_SEED);
}

uint32_t
op2_surface_get_seed(OP2Surface *s)
{
	if (s == NULL || s->state == NULL) return 0;
	void *b = s->state->getBytesNoCopy();
	if (b == NULL) return 0;
	volatile uint32_t *sp = (volatile uint32_t *)(void *)((uint8_t *)b + OP2_SURFACE_STATE_SEED);
	return *sp;
}

/*
 * Give the surface an id and a table slot; the table holds one retain and a
 * user count (creators, client mappings, kernel holders). Lock held.
 */
static bool
op2_surface_insert_locked(OP2Surface *s)
{
	for (uint32_t n = 0; n < OP2_SURFACE_MAX_ID - 1; n++) {
		uint32_t id = op2_surface_next_id;
		op2_surface_next_id = id + 1 < OP2_SURFACE_MAX_ID ? id + 1 : 1;
		if (op2_surface_table[id] == NULL) {
			s->id = id;
			s->retain();
			op2_surface_table[id] = s;
			op2_surface_users[id] = 1;
			*(uint64_t *)s->state->getBytesNoCopy() = id;   /* registry id */
			return true;
		}
	}
	return false;
}

/* Add a user to a surface that may have left the table (port lookups). */
static bool
op2_surface_get(OP2Surface *s)
{
	bool ok = true;
	IOLockLock(op2_surface_lock);
	if (op2_surface_table[s->id] == s) {
		op2_surface_users[s->id]++;
	} else if (op2_surface_table[s->id] == NULL) {
		s->retain();
		op2_surface_table[s->id] = s;
		op2_surface_users[s->id] = 1;
	} else {
		ok = false;
	}
	IOLockUnlock(op2_surface_lock);
	return ok;
}

/* Drop a user; the last one removes the surface from the table. */
static void
op2_surface_put(OP2Surface *s)
{
	bool drop = false;
	IOLockLock(op2_surface_lock);
	if (op2_surface_table[s->id] == s && --op2_surface_users[s->id] == 0) {
		op2_surface_table[s->id] = NULL;
		drop = true;
	}
	IOLockUnlock(op2_surface_lock);
	if (drop) {
		s->release();
	}
}

OP2Surface *
op2_surface_copy(uint32_t id)
{
	OP2Surface *s = NULL;
	if (id == 0 || id >= OP2_SURFACE_MAX_ID || op2_surface_lock == NULL) {
		return NULL;
	}
	IOLockLock(op2_surface_lock);
	s = op2_surface_table[id];
	if (s != NULL) {
		s->retain();
	}
	IOLockUnlock(op2_surface_lock);
	return s;
}

/* The table lock; the framebuffer may publish a surface before the root starts. */
static void
op2_surface_init_lock(void)
{
	if (op2_surface_lock == NULL) {
		IOLock *lock = IOLockAlloc();
		if (!OSCompareAndSwapPtr(NULL, lock, &op2_surface_lock)) {
			IOLockFree(lock);
		}
	}
}


/* The values serialized as IOCFUnserializeBinary reads them (an empty dictionary when none were set). */
static OSSerialize *
op2_surface_values_serialize(OP2Surface *s)
{
	OSSerialize *ser = OSSerialize::binaryWithCapacity(256);
	if (ser == NULL) {
		return NULL;
	}
	OSDictionary *empty = s->values == NULL ? OSDictionary::withCapacity(1) : NULL;
	OSDictionary *d = s->values != NULL ? s->values : empty;
	bool ok = d != NULL && d->serialize(ser);
	OSSafeReleaseNULL(empty);
	if (!ok) {
		ser->release();
		return NULL;
	}
	return ser;
}

/* Bump the generation and publish the size (call with op2_surface_lock held, or before the surface is shared). */
static void
op2_surface_values_changed(OP2Surface *s)
{
	uint8_t *page = (uint8_t *)s->state->getBytesNoCopy();
	OSSerialize *ser = op2_surface_values_serialize(s);
	uint32_t size = ser != NULL ? ser->getLength() + 8 : 64;
	OSSafeReleaseNULL(ser);
	*(volatile uint32_t *)(void *)(page + OP2_SURFACE_STATE_VALUES_SIZE) = size;
	OSIncrementAtomic((volatile SInt32 *)(void *)(page + OP2_SURFACE_STATE_VALUES_GEN));
}

static OP2Surface *op2_surface_alloc(void);

static OP2Surface *
op2_surface_alloc(void)
{
	op2_surface_init_lock();
	OP2Surface *s = OSTypeAlloc(OP2Surface);
	if (s == NULL || !s->init()) {
		OSSafeReleaseNULL(s);
		return NULL;
	}
	s->state = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
	    kIODirectionInOut | kIOMemoryKernelUserShared, page_size, page_size);
	if (s->state == NULL) {
		s->release();
		return NULL;
	}
	bzero(s->state->getBytesNoCopy(), page_size);
	*op2_surface_seed(s) = 1;
	op2_surface_values_changed(s);   /* an empty dictionary, generation 1: what a real surface answers */
	return s;
}

static bool
op2_surface_publish(OP2Surface *s)
{
	bool ok;
	IOLockLock(op2_surface_lock);
	ok = op2_surface_insert_locked(s);
	IOLockUnlock(op2_surface_lock);
	return ok;
}

OP2Surface *
op2_surface_create_physical(uint64_t phys, uint32_t width, uint32_t height,
    uint32_t bytesPerRow, uint32_t pixelFormat)
{
	OP2Surface *s = op2_surface_alloc();
	if (s == NULL) {
		return NULL;
	}
	s->width = width;
	s->height = height;
	s->bytesPerRow = bytesPerRow;
	s->bytesPerElement = 4;
	s->elementWidth = s->elementHeight = 1;
	s->pixelFormat = pixelFormat;
	s->allocSize = (uint32_t)round_page(bytesPerRow * height);
	s->memory = IOMemoryDescriptor::withPhysicalAddress(phys, s->allocSize, kIODirectionInOut);
	s->mapCache = kIOMapWriteCombineCache;
	if (s->memory != NULL) {
		s->kernelMap = s->memory->map(kIOMapWriteCombineCache);
		if (s->kernelMap != NULL) {
			s->kernelBuffer = (void *)s->kernelMap->getVirtualAddress();
		}
	}
	if (s->memory == NULL || !op2_surface_publish(s)) {
		s->release();
		return NULL;
	}
	op2_surface_panel = s;
	return s;
}

mach_port_name_t
op2_surface_port_in_task(OP2Surface *s, task_t task)
{
	mach_port_name_t name = 0;
	IOUserClient::copyPortNameForObjectInTask(task, s, &name);
	return name;
}

static uint32_t
op2_dict_u32(OSDictionary *dict, const char *key, uint32_t def)
{
	OSNumber *n = OSDynamicCast(OSNumber, dict->getObject(key));
	return n != NULL ? n->unsigned32BitValue() : def;
}

static uint32_t
op2_div_up(uint32_t a, uint32_t b)
{
	return b > 1 ? (a + b - 1) / b : a;
}

static uint32_t
op2_row_bytes(uint32_t width, uint32_t ew, uint32_t bpe)
{
	uint64_t row = (uint64_t)op2_div_up(width, ew) * bpe;
	return (uint32_t)((row + OP2_SURFACE_ROW_ALIGN - 1) & ~(uint64_t)(OP2_SURFACE_ROW_ALIGN - 1));
}

/* Geometry from the creation properties (IOSurface.h keys). */
static IOReturn
op2_surface_layout(OP2Surface *s, OSDictionary *props)
{
	uint64_t end;

	s->width = op2_dict_u32(props, "IOSurfaceWidth", 0);
	s->height = op2_dict_u32(props, "IOSurfaceHeight", 0);
	s->bytesPerElement = (uint16_t)op2_dict_u32(props, "IOSurfaceBytesPerElement", 4);
	s->elementWidth = (uint8_t)op2_dict_u32(props, "IOSurfaceElementWidth", 1);
	s->elementHeight = (uint8_t)op2_dict_u32(props, "IOSurfaceElementHeight", 1);
	s->pixelFormat = op2_dict_u32(props, "IOSurfacePixelFormat", 0);
	s->cacheMode = op2_dict_u32(props, "IOSurfaceCacheMode", 0);
	s->offset = op2_dict_u32(props, "IOSurfaceOffset", 0);
	if (s->width > OP2_SURFACE_MAX_DIM || s->height > OP2_SURFACE_MAX_DIM ||
	    s->bytesPerElement > 64 || s->elementWidth == 0 || s->elementHeight == 0) {
		return kIOReturnBadArgument;
	}
	s->bytesPerRow = op2_dict_u32(props, "IOSurfaceBytesPerRow",
	    op2_row_bytes(s->width, s->elementWidth, s->bytesPerElement));
	if (s->bytesPerRow < (uint64_t)op2_div_up(s->width, s->elementWidth) * s->bytesPerElement) {
		return kIOReturnBadArgument;
	}
	end = (uint64_t)s->offset + (uint64_t)s->bytesPerRow * op2_div_up(s->height, s->elementHeight);

	OSArray *planes = OSDynamicCast(OSArray, props->getObject("IOSurfacePlaneInfo"));
	s->planeCount = 0;
	if (planes != NULL) {
		uint64_t next = s->offset;
		if (planes->getCount() > OP2_SURFACE_MAX_PLANES) {
			return kIOReturnBadArgument;
		}
		for (unsigned int i = 0; i < planes->getCount(); i++) {
			OSDictionary *pd = OSDynamicCast(OSDictionary, planes->getObject(i));
			struct op2_surface_plane *p = &s->planes[i];
			if (pd == NULL) {
				return kIOReturnBadArgument;
			}
			p->width = op2_dict_u32(pd, "IOSurfacePlaneWidth", s->width);
			p->height = op2_dict_u32(pd, "IOSurfacePlaneHeight", s->height);
			p->bytesPerElement = (uint16_t)op2_dict_u32(pd, "IOSurfacePlaneBytesPerElement", 1);
			p->elementWidth = (uint8_t)op2_dict_u32(pd, "IOSurfacePlaneElementWidth", 1);
			p->elementHeight = (uint8_t)op2_dict_u32(pd, "IOSurfacePlaneElementHeight", 1);
			if (p->width > OP2_SURFACE_MAX_DIM || p->height > OP2_SURFACE_MAX_DIM ||
			    p->bytesPerElement > 64 || p->elementWidth == 0 || p->elementHeight == 0) {
				return kIOReturnBadArgument;
			}
			p->bytesPerRow = op2_dict_u32(pd, "IOSurfacePlaneBytesPerRow",
			    op2_row_bytes(p->width, p->elementWidth, p->bytesPerElement));
			p->offset = op2_dict_u32(pd, "IOSurfacePlaneOffset", (uint32_t)next);
			p->size = op2_dict_u32(pd, "IOSurfacePlaneSize",
			    p->bytesPerRow * op2_div_up(p->height, p->elementHeight));
			next = round_page((uint64_t)p->offset + p->size);
			if ((uint64_t)p->offset + p->size > end) {
				end = (uint64_t)p->offset + p->size;
			}
		}
		s->planeCount = planes->getCount();
	}

	uint64_t alloc = op2_dict_u32(props, "IOSurfaceAllocSize", 0);
	if (alloc < end) {
		alloc = end;
	}
	alloc = round_page(alloc);
	if (alloc == 0 || alloc > OP2_SURFACE_MAX_ALLOC) {
		return kIOReturnNoMemory;
	}
	s->allocSize = (uint32_t)alloc;
	return kIOReturnSuccess;
}

/* Per-client mapping of one surface. */
class OP2SurfaceRef : public OSObject {
	OSDeclareDefaultStructors(OP2SurfaceRef);

public:
	OP2Surface  *surface;
	IOMemoryMap *data;
	IOMemoryMap *state;
	uint32_t     count;
	bool         inUse;     /* this process's share of the use count (IOSurface.framework sends 0->1 and 1->0) */

	bool init() APPLE_KEXT_OVERRIDE { return OSObject::init(); }
	void free() APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(OP2SurfaceRef, OSObject);

/* One process more (or less) uses s: the kernel's count and the one every process reads. op2usecount=0: as before. */
static void
op2_surface_use(OP2Surface *s, SInt32 delta)
{
	static int sPublish = -1;
	if (sPublish < 0) {
		int v = 1;
		PE_parse_boot_argn("op2usecount", &v, sizeof(v));
		sPublish = v != 0;
		IOLog("OP2 SURF: use counts are %s\n", sPublish ? "published" : "not published (op2usecount=0)");
	}
	OSAddAtomic(delta, &s->useCount);
	if (sPublish && s->state != NULL) {
		OSAddAtomic(delta, (volatile SInt32 *)(void *)((uint8_t *)s->state->getBytesNoCopy() +
		    OP2_SURFACE_STATE_USE_COUNT));
	}
}

void
OP2SurfaceRef::free()
{
	OSSafeReleaseNULL(data);
	OSSafeReleaseNULL(state);
	if (surface != NULL) {
		if (inUse) {            /* released, or its process went away, while marked in use */
			inUse = false;
			op2_surface_use(surface, -1);
		}
		op2_surface_put(surface);
		surface->release();
		surface = NULL;
	}
	OSObject::free();
}

class IOCoreSurfaceRoot : public IOService {
	OSDeclareDefaultStructors(IOCoreSurfaceRoot);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOCoreSurfaceRoot, IOService);

bool
IOCoreSurfaceRoot::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	op2_surface_init_lock();
	setProperty(kIOUserClientClassKey, "IOSurfaceRootUserClient");
	registerService();
	IOLog("OP2 SURF: IOCoreSurfaceRoot registered\n");
	return true;
}

class IOSurfaceRootUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOSurfaceRootUserClient);

	task_t   fTask;
	IOLock  *fLock;
	OSArray *fRefs;

	OP2SurfaceRef *findRef(uint32_t id, unsigned int *index);
	IOReturn addRef(OP2Surface *s, OP2SurfaceRef **refOut, bool *existing);
	IOReturn returnSurface(OP2Surface *s, IOExternalMethodArguments *args);
	IOReturn create(IOExternalMethodArguments *args);
	IOReturn setValues(IOExternalMethodArguments *args);
	IOReturn copyValues(IOExternalMethodArguments *args);

public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	void free() APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;
	IOExternalTrap *getTargetAndTrapForIndex(IOService **targetP, UInt32 index) APPLE_KEXT_OVERRIDE;
	IOReturn op2ExternalMethod(uint32_t selector, IOExternalMethodArguments *args);   /* ios15: main's body */

	IOReturn trapUseCount(void *id, void *category, void *, void *, void *, void *);
	IOReturn trapLock(void *id, void *options, void *seedOut, void *, void *, void *);
	IOReturn trapUnlock(void *id, void *options, void *seedOut, void *, void *, void *);
	IOReturn trapRelease(void *id, void *, void *, void *, void *, void *);
};

OSDefineMetaClassAndStructors(IOSurfaceRootUserClient, IOUserClient);

static uint64_t op2_surf_logged;      /* selectors / traps already logged (< 64) */

static void
op2_surf_log_once(const char *what, uint32_t n)
{
	uint32_t bit = (what[0] == 't' ? 48 : 0) + n;
	if (bit >= 64 || (op2_surf_logged & (1ULL << bit))) {
		return;
	}
	op2_surf_logged |= 1ULL << bit;
	char name[32];
	proc_selfname(name, sizeof(name));
	IOLog("OP2 SURF: %s %s %u\n", name, what, n);
}

bool
IOSurfaceRootUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	fLock = IOLockAlloc();
	fRefs = OSArray::withCapacity(16);
	return fLock != NULL && fRefs != NULL;
}

void
IOSurfaceRootUserClient::free()
{
	OSSafeReleaseNULL(fRefs);
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOSurfaceRootUserClient::clientClose(void)
{
	IOLockLock(fLock);
	fRefs->flushCollection();
	IOLockUnlock(fLock);
	terminate();
	return kIOReturnSuccess;
}

/* Lock held. */
OP2SurfaceRef *
IOSurfaceRootUserClient::findRef(uint32_t id, unsigned int *index)
{
	for (unsigned int i = 0; i < fRefs->getCount(); i++) {
		OP2SurfaceRef *ref = (OP2SurfaceRef *)fRefs->getObject(i);
		if (ref->surface->id == id) {
			if (index != NULL) {
				*index = i;
			}
			return ref;
		}
	}
	return NULL;
}

/*
 * Count one more create/lookup of s by this client, mapping it into the
 * task the first time. Takes over the caller's user count on s.
 *
 * A lookup of a surface this client already has maps nothing and counts
 * nothing (*existing): IOSurface.framework then gets base address -1 in the
 * lock result and reuses its cached IOSurfaceClient.
 */
IOReturn
IOSurfaceRootUserClient::addRef(OP2Surface *s, OP2SurfaceRef **refOut, bool *existing)
{
	*existing = false;
	IOLockLock(fLock);
	OP2SurfaceRef *ref = findRef(s->id, NULL);
	if (ref != NULL && ref->surface == s) {
		IOLockUnlock(fLock);
		op2_surface_put(s);
		*refOut = ref;
		*existing = true;
		return kIOReturnSuccess;
	}
	IOLockUnlock(fLock);

	ref = OSTypeAlloc(OP2SurfaceRef);
	if (ref == NULL || !ref->init()) {
		OSSafeReleaseNULL(ref);
		op2_surface_put(s);
		return kIOReturnNoMemory;
	}
	s->retain();
	ref->surface = s;
	ref->count = 1;
	ref->inUse = false;
	ref->data = s->memory->createMappingInTask(fTask, 0, kIOMapAnywhere | s->mapCache);
	ref->state = s->state->createMappingInTask(fTask, 0, kIOMapAnywhere | kIOMapReadOnly);
	if (ref->data == NULL || ref->state == NULL) {
		ref->release();
		return kIOReturnVMError;
	}
	IOLockLock(fLock);
	OP2SurfaceRef *raced = findRef(s->id, NULL);
	if (raced != NULL && raced->surface == s) {
		/* Another thread mapped it meanwhile: count there, drop ours. */
		raced->count++;
		IOLockUnlock(fLock);
		ref->release();
		*refOut = raced;
		return kIOReturnSuccess;
	}
	fRefs->setObject(ref);
	IOLockUnlock(fLock);
	ref->release();         /* fRefs holds it */
	*refOut = ref;
	return kIOReturnSuccess;
}

static inline uint32_t
get32(const uint8_t *p, uint32_t off)
{
	uint32_t v;
	memcpy(&v, p + off, 4);
	return v;
}

static void
put32(uint8_t *p, uint32_t off, uint32_t v)
{
	memcpy(p + off, &v, 4);
}

static void
put64(uint8_t *p, uint32_t off, uint64_t v)
{
	memcpy(p + off, &v, 8);
}

/* IOSurface.framework's lock result (copied to IOSurfaceClient + 0x58). */
static void
op2_surface_fill_result(OP2Surface *s, OP2SurfaceRef *ref, uint8_t *out)
{
	bzero(out, OP2_SURFACE_RESULT_SIZE);
	uint64_t data_addr = (ref && ref->data) ? ref->data->getAddress() : 0;
	uint64_t state_addr = (ref && ref->state) ? ref->state->getAddress() : 0;
	put64(out, 0x00, data_addr);
	put64(out, 0x08, state_addr);
	put64(out, 0x10, state_addr ? state_addr + OP2_SURFACE_TIMESTAMPS : 0);
	put32(out, 0x18, s->id);
	put32(out, 0x1c, s->allocSize);
	put32(out, 0x20, s->width);
	put32(out, 0x24, s->height);
	put32(out, 0x28, s->bytesPerRow);
	put32(out, 0x2c, s->offset);
	put32(out, 0x30, s->pixelFormat);
	put32(out, 0x34, s->allocSize);
	put32(out, 0x38, s->planeCount);
	memcpy(out + 0x40, &s->bytesPerElement, 2);
	out[0x42] = s->elementWidth;
	out[0x43] = s->elementHeight;
	put32(out, 0x44, s->cacheMode);
	put32(out, 0x48, op2_surface_get_seed(s));
	put32(out, 0x50, s->parentID);
	put32(out, 0x54, 1);
	for (uint32_t i = 0; i < s->planeCount; i++) {
		uint8_t *p = out + OP2_SURFACE_PLANE_BASE + i * OP2_SURFACE_PLANE_STRIDE;
		const struct op2_surface_plane *pl = &s->planes[i];
		/* iOS 12 IOSurface.framework (IOSurfaceClientGetBytesPerRowOfPlane / GetOffsetOfPlane, plane record at
		 * client +0xa8 + i*0x6c, = reply +0x50): width 0x00, height 0x04, offset 0x0c, bytesPerRow 0x10,
		 * size 0x14. Until 2026-11-17 bytesPerRow sat at 0x08 and size at 0x10, so every multi-plane (YUV)
		 * surface reported its plane size as its row stride (mediaserverd's HDR processor overflowed).
		 * iOS 15.6 (2026-12-14): the reply lands at client +0x60, the first record at client +0xc0 (reply +0x60),
		 * 0x78 bytes apart; the fields keep their places. With iOS 12's places every two-plane surface read back
		 * wrong (its row length as its width), and record 0 overwrote the parent ID at reply +0x50, so
		 * CVPixelBufferCreateWithIOSurface refused them (-6662): no HEIC picture was ever decoded. */
		put32(p, 0x00, pl->width);
		put32(p, 0x04, pl->height);
		put32(p, 0x0c, pl->offset);
		put32(p, 0x10, pl->bytesPerRow);
		put32(p, 0x14, pl->size);
		memcpy(p + 0x18, &pl->bytesPerElement, 2);
		p[0x1a] = pl->elementWidth;
		p[0x1b] = pl->elementHeight;
	}
}

/*
 * A structure over 4 KB comes as a memory descriptor that IOKit has NOT wired: readBytes/writeBytes on it without
 * prepare() panics in IOGeneralMemoryDescriptor::dmaCommandOperation ("IOGMD: not wired for the IODMACommand",
 * round fable-39: a 1242x2208 surface's values copied out by SpringBoard).
 */
static IOReturn
op2_desc_io(IOMemoryDescriptor *md, bool write, void *buf, uint64_t len)
{
	IOReturn ret = md->prepare();
	if (ret != kIOReturnSuccess) {
		return ret;
	}
	uint64_t done = write ? md->writeBytes(0, buf, len) : md->readBytes(0, buf, len);
	md->complete();
	return done == len ? kIOReturnSuccess : kIOReturnIOError;
}

static IOReturn
op2_struct_out(IOExternalMethodArguments *args, const void *buf, uint32_t len)
{
	if (args->structureOutputDescriptor != NULL) {
		uint32_t copy_len = len;
		if (copy_len > args->structureOutputDescriptor->getLength()) {
			copy_len = (uint32_t)args->structureOutputDescriptor->getLength();
		}
		IOReturn wr = op2_desc_io(args->structureOutputDescriptor, true, (void *)(uintptr_t)buf, copy_len);
		if (wr != kIOReturnSuccess) {
			return wr;
		}
		args->structureOutputDescriptorSize = copy_len;
		return kIOReturnSuccess;
	}
	if (args->structureOutput == NULL) {
		return kIOReturnBadArgument;
	}
	uint32_t copy_len = len;
	if (copy_len > args->structureOutputSize) {
		copy_len = args->structureOutputSize;
	}
	memcpy(args->structureOutput, buf, copy_len);
	args->structureOutputSize = copy_len;
	return kIOReturnSuccess;
}

/* Map s for this client and answer with its lock result. Takes s's user count. */
IOReturn
IOSurfaceRootUserClient::returnSurface(OP2Surface *s, IOExternalMethodArguments *args)
{
	OP2SurfaceRef *ref = NULL;
	bool existing = false;
	IOReturn ret = addRef(s, &ref, &existing);
	if (ret != kIOReturnSuccess) {
		return ret;
	}
	uint8_t *out = (uint8_t *)IOMallocZeroData(OP2_SURFACE_RESULT_SIZE);
	if (out == NULL) {
		ret = kIOReturnNoMemory;
	} else {
		op2_surface_fill_result(s, ref, out);
		if (existing) {
			put64(out, 0x00, ~0ULL);        /* "already yours": use the cached client */
		}
		ret = op2_struct_out(args, out, OP2_SURFACE_RESULT_SIZE);
		IOFreeData(out, OP2_SURFACE_RESULT_SIZE);
	}
	if (ret != kIOReturnSuccess && !existing) {
		/* The caller never learns the id: undo this create/lookup. */
		trapRelease((void *)(uintptr_t)s->id, NULL, NULL, NULL, NULL, NULL);
	}
	return ret;
}

/*
 * sel 9, IOSurfaceSetValue/SetValues: struct in = u32 surface id, u32 pad, then a binary-serialized array --
 * [value, key] for one value, [dictionary] for many (IOSurfaceClient setValue:forKey:, 12.5.7). Scalar out: one u32.
 */
IOReturn
IOSurfaceRootUserClient::setValues(IOExternalMethodArguments *args)
{
	uint32_t len = args->structureInputSize;
	const char *buf = (const char *)args->structureInput;
	char *copy = NULL;
	if (args->structureInputDescriptor != NULL) {
		len = (uint32_t)args->structureInputDescriptor->getLength();
		if (len < 8 || len > OP2_SURFACE_MAX_PROPS || (copy = (char *)IOMallocData(len)) == NULL) {
			return kIOReturnBadArgument;
		}
		if (op2_desc_io(args->structureInputDescriptor, false, copy, len) != kIOReturnSuccess) {
			IOFreeData(copy, len);
			return kIOReturnVMError;
		}
		buf = copy;
	}
	IOReturn ret = kIOReturnBadArgument;
	OSObject *obj = NULL;
	OP2Surface *s = NULL;
	if (buf != NULL && len > 8) {
		s = op2_surface_copy(get32((const uint8_t *)buf, 0));
		obj = OSUnserializeXML(buf + 8, len - 8);
	}
	OSArray *arr = OSDynamicCast(OSArray, obj);
	if (s != NULL && arr != NULL) {
		OSDictionary *many = arr->getCount() == 1 ? OSDynamicCast(OSDictionary, arr->getObject(0)) : NULL;
		OSString *key = arr->getCount() == 2 ? OSDynamicCast(OSString, arr->getObject(1)) : NULL;
		OSObject *value = arr->getCount() == 2 ? arr->getObject(0) : NULL;
		if (many != NULL || (key != NULL && value != NULL)) {
			IOLockLock(op2_surface_lock);
			if (s->values == NULL) {
				s->values = OSDictionary::withCapacity(4);
			}
			if (s->values != NULL) {
				if (many != NULL) {
					s->values->merge(many);
				} else {
					s->values->setObject(key, value);
				}
				op2_surface_values_changed(s);
				ret = kIOReturnSuccess;
			}
			IOLockUnlock(op2_surface_lock);
		}
	}
	if (ret != kIOReturnSuccess) {
		IOLog("OP2 SURF: set values: surface %u, %u bytes, %s (%u objects): not stored\n",
		    buf != NULL && len >= 4 ? get32((const uint8_t *)buf, 0) : 0, len,
		    obj != NULL ? obj->getMetaClass()->getClassName() : "nothing", arr != NULL ? arr->getCount() : 0);
	}
	OSSafeReleaseNULL(obj);
	OSSafeReleaseNULL(s);
	if (copy != NULL) {
		IOFreeData(copy, len);
	}
	for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
		args->scalarOutput[i] = 0;
	}
	op2_surf_log_once("sel", kOP2SurfaceSetValues);
	return ret;
}

/*
 * sel 10, IOSurfaceCopyAllValues (and CopyValue, which looks its key up in the copy): struct in = u32 surface id,
 * pad, u8 at +8; struct out = 8 header bytes, then the binary-serialized dictionary. A buffer too small gets
 * kIOReturnNoSpace, and the library grows it and asks again.
 */
IOReturn
IOSurfaceRootUserClient::copyValues(IOExternalMethodArguments *args)
{
	if (args->structureInput == NULL || args->structureInputSize < 4) {
		return kIOReturnBadArgument;
	}
	OP2Surface *s = op2_surface_copy(get32((const uint8_t *)args->structureInput, 0));
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	IOLockLock(op2_surface_lock);
	OSSerialize *ser = op2_surface_values_serialize(s);
	IOLockUnlock(op2_surface_lock);
	s->release();
	if (ser == NULL) {
		return kIOReturnNoMemory;
	}
	uint32_t n = ser->getLength(), total = n + 8;
	uint32_t room = args->structureOutputDescriptor != NULL ? (uint32_t)args->structureOutputDescriptor->getLength() :
	    args->structureOutputSize;
	IOReturn ret;
	if (room < total) {
		ret = kIOReturnNoSpace;
	} else {
		uint8_t *out = (uint8_t *)IOMallocData(total);
		if (out == NULL) {
			ret = kIOReturnNoMemory;
		} else {
			bzero(out, 8);
			bcopy(ser->text(), out + 8, n);
			ret = op2_struct_out(args, out, total);
			IOFreeData(out, total);
		}
	}
	ser->release();
	op2_surf_log_once("sel", kOP2SurfaceCopyValues);
	return ret;
}

IOReturn
IOSurfaceRootUserClient::create(IOExternalMethodArguments *args)
{
	const char *buf = (const char *)args->structureInput;
	uint32_t len = args->structureInputSize;
	char *copy = NULL;
	IOReturn ret;

	if (args->structureInputDescriptor != NULL) {
		len = (uint32_t)args->structureInputDescriptor->getLength();
		if (len == 0 || len > OP2_SURFACE_MAX_PROPS) {
			return kIOReturnBadArgument;
		}
		copy = (char *)IOMallocData(len);
		if (copy == NULL) {
			return kIOReturnNoMemory;
		}
		if (op2_desc_io(args->structureInputDescriptor, false, copy, len) != kIOReturnSuccess) {
			IOFreeData(copy, len);
			return kIOReturnVMError;
		}
		buf = copy;
	}
	OSObject *obj = (buf != NULL && len > 0) ? OSUnserializeXML(buf, len) : NULL;
	if (copy != NULL) {
		IOFreeData(copy, len);
	}
	OSDictionary *props = OSDynamicCast(OSDictionary, obj);
	if (props == NULL) {
		OSSafeReleaseNULL(obj);
		IOLog("OP2 SURF: create: bad property dictionary (%u bytes)\n", len);
		return kIOReturnBadArgument;
	}

	OP2Surface *s = op2_surface_alloc();
	if (s == NULL) {
		props->release();
		return kIOReturnNoMemory;
	}
	s->parentID = args->scalarInputCount > 0 ? (uint32_t)args->scalarInput[0] : 0;
	ret = op2_surface_layout(s, props);
	if (ret == kIOReturnSuccess) {
		IOMemoryDescriptor *mem = NULL;
		uint64_t carveout_phys = 0;

		/*
		 * MDP5 Direct Scanout & Hardware Scaler Optimization:
		 * Allocate from carveout if the surface matches the panel scanout
		 * dimensions (1080x1920) or SpringBoard's Retina dimensions (1242x2208)
		 * so MDP5 VIG0 hardware pipe can scan it out directly with hardware scaling.
		 */
		/* 2026-11-16: panel-sized surfaces only. 1242x2208 in the (uncached) carveout made the CPU downsample read
		 * uncached memory: ~183 ms a frame, the stutter, while op2fb_hwscale=0 keeps the hardware scaler unused.
		 * Put 1242x2208 back here only together with a working MDP scaler path. */
		if (op2_fb_direct_scanout() && s->width == 1080 && s->height == 1920 && s->allocSize <= OP2_CARVEOUT_SLOT_SIZE) {
			carveout_phys = op2_carveout_alloc_slot(s->allocSize);
		}

		if (carveout_phys != 0) {
			mem = IOMemoryDescriptor::withPhysicalAddress(carveout_phys, s->allocSize, kIODirectionInOut);
			s->mapCache = kIOMapWriteCombineCache;
			if (mem != NULL) {
				s->kernelMap = mem->map(kIOMapWriteCombineCache);
				if (s->kernelMap != NULL) {
					s->kernelBuffer = (void *)s->kernelMap->getVirtualAddress();
					/*
					 * 2026-12-04: zero-fill, as IOSurface memory always is. CoreAnimation skips drawing what
					 * it assumes is already clear; stale carveout contents showed as grey/white blocks.
					 */
					if (s->kernelBuffer != NULL) {
						bzero(s->kernelBuffer, s->allocSize);
						__asm__ volatile ("dsb sy" ::: "memory");
					}
				}
			}
		} else if (op2_gpu_renders() &&
		           op2_gpu_pool_take(s->allocSize, &mem, &s->kernelBuffer, &s->poolOff, &s->poolLen)) {
			/* G5c: from the GPU pool (contiguous, below 4 GB): see op2_gpu_pool_take */
			s->mapCache = kIOMapDefaultCache;
		} else {
			if (op2_gpu_renders())
				{
					static uint32_t sSaid;
					if (sSaid++ < 20)
						IOLog("OP2 SURF: %ux%u (%u bytes) not from the GPU pool (full?): %s\n",
						    s->width, s->height, s->allocSize, op2_gpu_window_ready() ?
						    "scattered, through the GPU window" : "contiguous or scattered");
				}
			if ((uint64_t)OSAddAtomic64(s->allocSize, (volatile SInt64 *)&op2_surface_wired) +
			    s->allocSize <= OP2_SURFACE_WIRED_MAX) {
				/*
				 * G5b: with CoreAnimation on the GPU (metal=2 or more) a surface is a render target, and the GPU
				 * addresses it by physical address (OP2GPU's identity map): it must be physically contiguous and
				 * below 4 GB (32-bit GPU addresses). Round g5b-4: backboardd's 1242x2208 surface came in 2760
				 * pieces and the GPU was handed the first one's address. Contiguous when it can be; the old
				 * allocation (and OP2GPU's "NOT physically contiguous" warning) when not.
				 */
				uint32_t metal_level = 0;
				/* 2026-12-16: not when the GPU window is there: scattered pages will do, and the search goes through all
				 * of memory twice */
				if (PE_parse_boot_argn("metal", &metal_level, sizeof(metal_level)) && metal_level >= 2 &&
				    !op2_gpu_window_ready()) {
					mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
					    kIODirectionInOut | kIOMemoryKernelUserShared | kIOMemoryPhysicallyContiguous,
					    s->allocSize, 0x00000000FFFFF000ULL);
					if (mem == NULL)
						IOLog("OP2 SURF: no contiguous memory below 4 GB for %u bytes (%ux%u): scattered\n",
						    s->allocSize, s->width, s->height);
				}
				if (mem == NULL)
					mem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
					    kIODirectionInOut | kIOMemoryKernelUserShared, s->allocSize, page_size);
			}
			if (mem == NULL) {
				OSAddAtomic64(-(SInt64)s->allocSize, (volatile SInt64 *)&op2_surface_wired);
				ret = kIOReturnNoMemory;
			} else {
				s->kernelBuffer = ((IOBufferMemoryDescriptor *)mem)->getBytesNoCopy();
				s->mapCache = kIOMapDefaultCache;
			}
		}

		if (mem != NULL) {
			if (s->kernelBuffer != NULL && carveout_phys == 0) {
				bzero(s->kernelBuffer, s->allocSize);
				if (s->poolLen || op2_gpu_renders())   /* the zeros through a cached alias: to RAM before the GPU reads it */
					op2_civac((vm_offset_t)s->kernelBuffer, (vm_size_t)s->allocSize);
			}
			s->memory = mem;
			if (!op2_surface_publish(s)) {
				ret = kIOReturnNoResources;
			} else if (carveout_phys != 0) {
				IOLog("OP2 SURF: allocated carveout slot 0x%llx for surface %u (%ux%u)\n",
				    carveout_phys, s->id, s->width, s->height);
			}
		}
	}
	if (ret != kIOReturnSuccess || op2_surface_creates_logged < 64) {
		char name[32];
		proc_selfname(name, sizeof(name));
		op2_surface_creates_logged++;
		IOLog("OP2 SURF: %s create id %u %ux%u fmt 0x%x bpe %u bpr %u planes %u size %u keys %u -> 0x%x\n",
		    name, s->id, s->width, s->height, s->pixelFormat, s->bytesPerElement,
		    s->bytesPerRow, s->planeCount, s->allocSize, props->getCount(), ret);
	}
	props->release();
	if (ret != kIOReturnSuccess) {
		s->release();
		return ret;
	}
	ret = returnSurface(s, args);   /* takes the creator's user count */
	s->release();
	return ret;
}

/* success with every output zeroed (scalars and structure) */
static void
op2_zero_outputs(IOExternalMethodArguments *args)
{
	for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
		args->scalarOutput[i] = 0;
	}
	if (args->structureOutput != NULL && args->structureOutputSize > 0) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
}

/*
 * ios15 (I9 step D1): log every call (process, selector, scalar/struct sizes in and out, result), 150 lines at most,
 * to see which IOSurface selectors iOS 15's clients use and where main's iOS 12 layout no longer fits.
 * Boot-arg op2surflog=0: off.
 */
IOReturn
IOSurfaceRootUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	static int logged;
	static int enabled = -1;
	if (enabled < 0) {
		uint32_t v = 1;
		PE_parse_boot_argn("op2surflog", &v, sizeof(v));
		enabled = (v != 0);
	}
	uint32_t in_s = args->scalarInputCount;
	uint32_t in_b = args->structureInputDescriptor != NULL ?
	    (uint32_t)args->structureInputDescriptor->getLength() : args->structureInputSize;
	uint32_t out_s = args->scalarOutputCount;
	uint32_t out_b = args->structureOutputDescriptor != NULL ?
	    (uint32_t)args->structureOutputDescriptor->getLength() : args->structureOutputSize;
	uint64_t a0 = in_s > 0 ? args->scalarInput[0] : 0;
	IOReturn ret = op2ExternalMethod(selector, args);
	if (enabled && logged < 150) {
		logged++;
		char name[32] = { 0 };
		proc_selfname(name, sizeof(name));
		IOLog("OP2 SURF-UC: %s sel %u a0 0x%llx in %u/%u out %u/%u -> 0x%x (out %u/%u)\n", name, selector,
		    a0, in_s, in_b, out_s, out_b, ret, args->scalarOutputCount,
		    args->structureOutputDescriptor != NULL ? (uint32_t)args->structureOutputDescriptorSize :
		    args->structureOutputSize);
	}
	return ret;
}

IOReturn
IOSurfaceRootUserClient::op2ExternalMethod(uint32_t selector, IOExternalMethodArguments *args)
{
	uint64_t arg0 = args->scalarInputCount > 0 ? args->scalarInput[0] : 0;

	switch (selector) {
	case kOP2SurfaceLimits: {
		uint8_t limits[0x18] = { 0 };
		put32(limits, 0x0, OP2_SURFACE_ROW_ALIGN - 1);
		put32(limits, 0x4, OP2_SURFACE_ROW_ALIGN - 1);
		/*
		 * IOSurfaceGetPropertyMaximum (2026-12-16). With 0 here WebKit takes 1024x1024 as the largest surface, but
		 * its page tiles are 512 points (1536 pixels) high: it dropped every full tile without asking us, and Safari
		 * showed white pages with only the last, shorter row of tiles drawn.
		 */
		put32(limits, 0x8, OP2_SURFACE_REPORT_DIM * 16);
		put32(limits, 0xc, OP2_SURFACE_REPORT_DIM);
		put32(limits, 0x10, OP2_SURFACE_REPORT_DIM);
		limits[0x16] = 1;
		op2_surf_log_once("sel", selector);
		return op2_struct_out(args, limits, sizeof(limits));
	}
	case kOP2SurfaceCreate:
	{
		/* D3 (2026-12-04): creates and failures, printed on OP2Framebuffer's per-minute TL line */
		IOReturn cr = create(args);
		op2_surf_creates++;
		if (cr != kIOReturnSuccess) {
			op2_surf_create_fails++;
		}
		return cr;
	}
	case kOP2SurfaceLock: {
		uint32_t id = 0, options = 0;
		if (args->structureInput != NULL && args->structureInputSize >= 8) {
			id = get32((const uint8_t *)args->structureInput, 0);
			options = get32((const uint8_t *)args->structureInput, 4);
		} else if (args->scalarInputCount >= 1) {
			id = (uint32_t)args->scalarInput[0];
			options = args->scalarInputCount >= 2 ? (uint32_t)args->scalarInput[1] : 0;
		}
		{
			/* D3 (2026-12-04): who locks surfaces during backboardd's SwapBegin/SwapCancel loop */
			static uint32_t sLocks;
			sLocks++;
			if (sLocks >= 300 && sLocks < 304) {
				char tag[48];
				snprintf(tag, sizeof(tag), "SurfLock id %u opt 0x%x", id, options);
				op2_psnap_ustack(tag);
			}
		}
		IOLockLock(fLock);
		OP2SurfaceRef *ref = findRef(id, NULL);
		if (ref != NULL) {
			ref->retain();
		}
		IOLockUnlock(fLock);
		if (ref == NULL) {
			OP2Surface *s = op2_surface_copy(id);
			if (s == NULL) {
				return kIOReturnNotFound;
			}
			bool existing = false;
			IOReturn ret = addRef(s, &ref, &existing);
			s->release();
			if (ret != kIOReturnSuccess || ref == NULL) {
				return kIOReturnNotFound;
			}
			ref->retain();
		}
		uint8_t *out = (uint8_t *)IOMallocZeroData(OP2_SURFACE_RESULT_SIZE);
		if (out == NULL) {
			ref->release();
			return kIOReturnNoMemory;
		}
		op2_surface_fill_result(ref->surface, ref, out);
		static uint32_t op2_surf_locks_logged = 0;
		if (op2_surf_locks_logged < 16) {
			op2_surf_locks_logged++;
			IOLog("OP2 SURF: lock id %u options 0x%x -> seed %u base 0x%llx\n",
			    id, options, op2_surface_get_seed(ref->surface), (unsigned long long)ref->data->getAddress());
		}
		IOReturn ret = op2_struct_out(args, out, OP2_SURFACE_RESULT_SIZE);
		IOFreeData(out, OP2_SURFACE_RESULT_SIZE);
		ref->release();
		op2_surf_log_once("sel", selector);
		return ret;
	}
	case kOP2SurfaceUnlock: {
		uint32_t id = 0, options = 0;
		if (args->structureInput != NULL && args->structureInputSize >= 8) {
			id = get32((const uint8_t *)args->structureInput, 0);
			options = get32((const uint8_t *)args->structureInput, 4);
		} else if (args->scalarInputCount >= 1) {
			id = (uint32_t)args->scalarInput[0];
			options = args->scalarInputCount >= 2 ? (uint32_t)args->scalarInput[1] : 0;
		}
		OP2Surface *s = op2_surface_copy(id);
		if (s == NULL) {
			return kIOReturnNotFound;
		}
		uint32_t new_seed;
		if (options & kIOSurfaceLockReadOnly) {
			new_seed = op2_surface_get_seed(s);
		} else {
			new_seed = OSIncrementAtomic((volatile SInt32 *)op2_surface_seed(s)) + 1;
			if (op2_gpu_renders() && s->kernelBuffer != NULL) {
				/* timed: a full-screen surface is 11 MB of dc civac, in the unlocking thread (backboardd) */
				static uint64_t sN, sSumUs, sMaxUs, sBytes;
				uint64_t t0 = mach_absolute_time();
				op2_civac((vm_offset_t)s->kernelBuffer, (vm_size_t)s->allocSize);
				uint64_t us = ((mach_absolute_time() - t0) * 10) / 192;
				sN++;
				sSumUs += us;
				sBytes += s->allocSize;
				if (us > sMaxUs) {
					sMaxUs = us;
				}
				if ((sN % 128) == 0) {
					char who[20];
					proc_selfname(who, sizeof(who));
					IOLog("OP2 SURF PERF: 128 write unlocks cleaned %llu MB in %llu ms (avg %llu us, max %llu us; "
					    "last by %s, surface %u %ux%u)\n", sBytes >> 20, sSumUs / 1000, sSumUs / 128, sMaxUs, who,
					    s->id, s->width, s->height);
					sSumUs = sMaxUs = sBytes = 0;
				}
			}
		}
		if (!(options & kIOSurfaceLockReadOnly)) {
			op2_surface_content_probe(s, "unlock");
		}
		__asm__ volatile("dmb sy" ::: "memory");
		static uint32_t op2_surf_unlocks_logged = 0;
		if (op2_surf_unlocks_logged < 16) {
			op2_surf_unlocks_logged++;
			IOLog("OP2 SURF: unlock id %u options 0x%x -> new_seed %u\n", id, options, new_seed);
		}
		if (args->structureOutput != NULL && args->structureOutputSize >= 4) {
			memcpy(args->structureOutput, &new_seed, sizeof(new_seed));
			args->structureOutputSize = 4;
		}
		if (args->scalarOutputCount >= 1) {
			args->scalarOutput[0] = new_seed;
			args->scalarOutputCount = 1;
		}
		s->release();
		op2_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kOP2SurfaceRelease: {
		if (args->scalarInputCount < 1) {
			return kIOReturnBadArgument;
		}
		uint32_t id = (uint32_t)args->scalarInput[0];
		unsigned int index;
		IOLockLock(fLock);
		OP2SurfaceRef *ref = findRef(id, &index);
		if (ref != NULL && --ref->count == 0) {
			fRefs->removeObject(index);     /* unmaps and drops the user count */
		}
		IOLockUnlock(fLock);
		op2_surf_log_once("sel", selector);
		return ref != NULL ? kIOReturnSuccess : kIOReturnNotFound;
	}
	case kOP2SurfaceLookup: {
		OP2Surface *s = op2_surface_copy((uint32_t)arg0);
		IOReturn ret = kIOReturnNotFound;
		if (s != NULL) {
			ret = op2_surface_get(s) ? returnSurface(s, args) : kIOReturnNotFound;
			s->release();
		}
		op2_surf_log_once("sel", selector);
		return ret;
	}
	case kOP2SurfaceLookupFromPort: {
		OSObject *obj = NULL;
		IOReturn ret = IOUserClient::copyObjectForPortNameInTask(fTask, (mach_port_name_t)arg0, &obj);
		OP2Surface *s = OSDynamicCast(OP2Surface, obj);
		if (ret == kIOReturnSuccess && s != NULL && s == op2_surface_panel) {
			/*
			 * The layer default surface (framebuffer selector 3). backboardd never got it on iOS 15 and swaps its
			 * own surfaces 2 and 3; when it did (2026-12-09 20:53) it swapped 2 and 1, OP2Framebuffer ignores 1, and
			 * the screen flickered. Same answer as before the port fix.
			 */
			ret = kIOReturnNotFound;
		} else if (ret == kIOReturnSuccess) {
			ret = (s != NULL && op2_surface_get(s)) ? returnSurface(s, args) : kIOReturnBadArgument;
		}
		OSSafeReleaseNULL(obj);
		op2_surf_log_once("sel", selector);
		return ret;
	}
	case kOP2SurfaceCreatePort: {
		/*
		 * Not for CoreAnimation (2026-12-14). Given a port for an app's layer, backboardd sent the layer to the panel
		 * as a plane of its own (swap mask 0x7, no GPU work); OP2Framebuffer shows one plane, and copies such a
		 * surface with the CPU: Flappy Bird at 28 fps instead of 55 (01:03 and 17:16 boots). Refused, as before the
		 * port fix, QuartzCore passes the surface's number and the GPU composites. Text of IOSurface and QuartzCore
		 * in the iOS 15.6 (19G71) shared cache; op2caport=1 gives CoreAnimation ports too.
		 */
		static int sCAPort = -1;
		if (sCAPort < 0) {
			int v = 0;
			PE_parse_boot_argn("op2caport", &v, sizeof(v));
			sCAPort = v != 0;
		}
		if (!sCAPort && op2_psnap_called_by(0x1ad8c0174ULL, 0x1ad8cd6a0ULL, 0x183e5b1acULL, 0x1840d830cULL)) {
			op2_surf_log_once("sel-ca", selector);
			return kIOReturnUnsupported;
		}
		OP2Surface *s = op2_surface_copy((uint32_t)arg0);
		if (s == NULL || args->scalarOutputCount < 1) {
			OSSafeReleaseNULL(s);
			return kIOReturnNotFound;
		}
		args->scalarOutput[0] = op2_surface_port_in_task(s, fTask);
		args->scalarOutputCount = 1;
		s->release();
		op2_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kOP2SurfaceSetValues:
		return setValues(args);
	case kOP2SurfaceCopyValues:
		return copyValues(args);
	case kOP2SurfaceIncrementUseCount:
	case kOP2SurfaceDecrementUseCount: {
		/* Remote VideoToolbox marks each decoded frame's surface in use before handing it to the client
		 * (mediaserverd -> app); unsupported here, the frames never arrived (2026-11-17). */
		bool use = selector == kOP2SurfaceIncrementUseCount;
		IOLockLock(fLock);
		OP2SurfaceRef *ref = findRef((uint32_t)arg0, NULL);
		if (ref == NULL) {
			IOLockUnlock(fLock);
			return kIOReturnNotFound;
		}
		if (ref->inUse != use) {
			ref->inUse = use;
			op2_surface_use(ref->surface, use ? 1 : -1);
		}
		IOLockUnlock(fLock);
		op2_zero_outputs(args);
		return kIOReturnSuccess;
	}
	case kOP2SurfaceSetYCbCrMatrix:     /* accepted, not used: no scaler/converter reads it */
	case kOP2SurfaceRemoveValue:        /* values are kept until the surface goes away */
	case kOP2SurfaceSetPurgeable:       /* never purged: old state out = non-volatile (0) */
	case kOP2SurfaceIsTiled:            /* linear surfaces only: out = 0 */
	case kOP2SurfaceSetBulkAttachments:
		op2_zero_outputs(args);
		op2_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	default:
		/*
		 * If userland expects a structure output (e.g. an unhandled lookup
		 * or create), do NOT pretend success with a zeroed buffer. Userland
		 * would treat NULL pointers as valid and crash.
		 */
		if (args->structureOutput != NULL || args->structureOutputDescriptor != NULL) {
			op2_surf_log_once("sel-unsupp", selector);
			return kIOReturnUnsupported;
		}
		for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
			args->scalarOutput[i] = 0;
		}
		op2_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
}

IOReturn
IOSurfaceRootUserClient::trapUseCount(__unused void *id, __unused void *category,
    void *, void *, void *, void *)
{
	return kIOReturnSuccess;
}

static IOReturn
op2_surface_seed_out(OP2Surface *s, void *seedOut, bool bump)
{
	uint32_t seed = bump ? OSIncrementAtomic((volatile SInt32 *)op2_surface_seed(s)) + 1 :
	    *op2_surface_seed(s);
	if (seedOut != NULL && copyout(&seed, (user_addr_t)seedOut, sizeof(seed)) != 0) {
		return kIOReturnBadArgument;
	}
	return kIOReturnSuccess;
}

/* Retained surface this client created or looked up, or NULL. */
static OP2Surface *
op2_surface_held(IOLock *lock, OSArray *refs, uint32_t id)
{
	OP2Surface *s = NULL;
	IOLockLock(lock);
	for (unsigned int i = 0; i < refs->getCount(); i++) {
		OP2SurfaceRef *ref = (OP2SurfaceRef *)refs->getObject(i);
		if (ref->surface->id == id) {
			s = ref->surface;
			s->retain();
			break;
		}
	}
	IOLockUnlock(lock);
	return s;
}

IOReturn
IOSurfaceRootUserClient::trapLock(void *id, __unused void *options, void *seedOut,
    void *, void *, void *)
{
	OP2Surface *s = op2_surface_held(fLock, fRefs, (uint32_t)(uintptr_t)id);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	IOReturn ret = op2_surface_seed_out(s, seedOut, false);
	s->release();
	return ret;
}

IOReturn
IOSurfaceRootUserClient::trapUnlock(void *id, void *options, void *seedOut,
    void *, void *, void *)
{
	OP2Surface *s = op2_surface_held(fLock, fRefs, (uint32_t)(uintptr_t)id);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	IOReturn ret = op2_surface_seed_out(s, seedOut,
	    !((uintptr_t)options & kIOSurfaceLockReadOnly));
	s->release();
	return ret;
}

IOReturn
IOSurfaceRootUserClient::trapRelease(void *id, void *, void *, void *, void *, void *)
{
	unsigned int index;
	IOLockLock(fLock);
	OP2SurfaceRef *ref = findRef((uint32_t)(uintptr_t)id, &index);
	if (ref != NULL && --ref->count == 0) {
		fRefs->removeObject(index);     /* unmaps and drops the user count */
	}
	IOLockUnlock(fLock);
	return ref != NULL ? kIOReturnSuccess : kIOReturnNotFound;
}

static IOExternalTrap op2_surface_traps[] = {
	[kOP2SurfaceTrapIncrementUse]  = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUseCount },
	[kOP2SurfaceTrapDecrementUse]  = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUseCount },
	[kOP2SurfaceTrapLock]          = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapLock },
	[kOP2SurfaceTrapUnlock]        = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUnlock },
	[kOP2SurfaceTrapRelease]       = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapRelease },
	[kOP2SurfaceTrapReleaseFailed] = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapRelease },
};

IOExternalTrap *
IOSurfaceRootUserClient::getTargetAndTrapForIndex(IOService **targetP, UInt32 index)
{
	if (index >= sizeof(op2_surface_traps) / sizeof(op2_surface_traps[0])) {
		op2_surf_log_once("trap", index);
		return NULL;
	}
	op2_surf_log_once("trap", index);
	*targetP = this;
	return &op2_surface_traps[index];
}
/* the GPU memory pool (op2_gpu_pool_take/give) is in OP2GPU.cpp, ported 2026-12-05 */
#endif /* ARM64_BOARD_CONFIG_MSM8994 */
