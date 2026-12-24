/*
 * OP2VirtualAudio (iOS 15, 2026-12-16): puts Apple's VirtualAudio back to work on the OnePlus 2.
 *
 * VirtualAudio is the part of mediaserverd that routes sound (speaker, headphones, volume, categories). Without it no app
 * reaches our sound device: OP2NullAudio was never started (image sound2, Flappy Bird silent). On 2 December it crashed
 * in a loop (no default device, NULL + 0x388) and was moved to /Library/Audio/Plug-Ins/HAL.op2-off. It names devices by
 * their UID ("Speaker", "Codec", ...) and takes its rules from the phone model; ours had another UID, and the device tree
 * has no product-id, so the model is unknown (MobileGestalt: -1).
 *
 * This small bundle stands at /Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin with the same factory. It
 *   1. loads Apple's unchanged file from HAL.op2-off,
 *   2. before any of its code runs, points three of its imports here: the model (iPhone 6s Plus, the phone this iOS 15
 *      image was made for) and its log calls (text into the kernel log and /private/var/tmp/op2va.log),
 *   3. hands over to Apple's factory.
 * Guard: after two starts in one boot that did not last 60 s it returns nothing, and mediaserverd runs as before, silent.
 * Off by hand: a file /private/var/tmp/op2va.off.
 */
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>
#include <stdbool.h>
#include <stdlib.h>
#include <sys/sysctl.h>
#include "../op2log.h"
#include "../oslogfmt.h"

#ifndef OP2VA_TEST                                /* tools/va-shim-test.sh, on the Mac, sets its own */
#define REAL   "/Library/Audio/Plug-Ins/HAL.op2-off/VirtualAudio.plugin/VirtualAudio"
#define STATE  "/private/var/tmp/op2va.state"
#define OFF    "/private/var/tmp/op2va.off"
#define MODELAT 0x65f1ac                          /* where VirtualAudio keeps its own number for the model, +4: known */
#endif
#define MODEL  0x0f16befdull                      /* MGGetProductType() of the iPhone 6s Plus, N66AP */

static const uint8_t kUUID[16] = { 0x56, 0x95, 0xe8, 0x1b, 0xf5, 0x05, 0x3b, 0x36,
	0x81, 0x3c, 0x49, 0x42, 0x48, 0x70, 0x3e, 0x5a };     /* VirtualAudio of 19G71 */
static int gPatched = -1;                         /* imports pointed here, -1: file not seen */
static const char *gBase;

static struct { const char *name; void *mine, *real; } gWant[6];

/* ---------------------------------------------------------------- what VirtualAudio calls instead */

static uint64_t
my_MGGetProductType(void)
{
	return MODEL;
}

/* iPhone 6s Plus answers DeviceSupportsSiriBargeIn, which turns on VirtualAudio's "expanse" mode; expanse demands a
 * tap (reference) input stream on the speaker and throws "TapStream is enabled by policy but not found", dropping our
 * OP2NullAudio from DeviceManager. Ours is output-only, so keep expanse off (2026-12-23). */
static bool (*real_MGGetBoolAnswer)(CFStringRef);
static bool (*real_os_feature_enabled)(const char *, const char *);

static bool
my_MGGetBoolAnswer(CFStringRef key)
{
	if (key && (CFEqual(key, CFSTR("DeviceSupportsSiriBargeIn")) ||
	    CFEqual(key, CFSTR("DeviceSupportsStereoAudioRecording"))))
		return false;
	return real_MGGetBoolAnswer ? real_MGGetBoolAnswer(key) : false;
}

static bool
my_os_feature_enabled(const char *sub, const char *feat)
{
	if (sub && feat && strcmp(sub, "VirtualAudio") == 0 && strcmp(feat, "expanseEnabled") == 0)
		return false;
	return real_os_feature_enabled ? real_os_feature_enabled(sub, feat) : false;
}

/* one kind of message at most 12 times: some come with every buffer */
static bool
often(const char *fmt)
{
	static struct { const char *f; unsigned n; } t[1024];
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	bool r = false;
	pthread_mutex_lock(&lock);
	unsigned h = (unsigned)(((uintptr_t)fmt * 2654435761u) >> 12) % 1024;
	for (unsigned i = 0; i < 1024; i++, h = (h + 1) % 1024) {
		if (t[h].f == fmt || t[h].f == NULL) {
			t[h].f = fmt;
			r = t[h].n++ >= 12;
			break;
		}
	}
	pthread_mutex_unlock(&lock);
	return r;
}

static void
my_os_log_impl(void *dso, void *log, uint8_t type, const char *fmt, uint8_t *buf, uint32_t size)
{
	(void)dso; (void)log;
	if (fmt == NULL || buf == NULL || often(fmt))
		return;
	char b[640];
	int k = snprintf(b, sizeof b, "%s", type >= 0x10 ? "!! " : "");
	osl_text(b + k, sizeof b - (size_t)k, fmt, buf, size);
	const char *t = b + k;
	while (*t == ' ')                          /* "%25s:" pads the file name */
		t++;
	memmove(b + k, t, strlen(t) + 1);
	op2_say(1500, b);
}

static bool
my_os_log_type_enabled(void *log, uint8_t type)
{
	(void)log;
	return type != 2;                          /* all but debug */
}

/* ---------------------------------------------------------------- pointing the imports here */

static bool
isReal(const struct mach_header_64 *mh)
{
	if (mh->magic != MH_MAGIC_64)
		return false;
#ifdef OP2VA_TEST
	unsigned long size;
	return getsectiondata(mh, "__TEXT", "__op2test", &size) != NULL;
#endif
	const struct load_command *lc = (const void *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const void *)((const char *)lc + lc->cmdsize)) {
		if (lc->cmd == LC_UUID)
			return memcmp(((const struct uuid_command *)lc)->uuid, kUUID, 16) == 0;
	}
	return false;
}

static void
imageAdded(const struct mach_header *mh32, intptr_t slide)
{
	const struct mach_header_64 *mh = (const void *)mh32;
	(void)slide;
	if (!isReal(mh))
		return;
	unsigned long size = 0;
	void **got = (void **)getsectiondata(mh, "__DATA_CONST", "__got", &size);
	gBase = (const char *)mh;
	gPatched = 0;
	if (got == NULL)
		return;
	const vm_address_t m = vm_page_size - 1;
	vm_address_t a = (vm_address_t)got & ~m, e = ((vm_address_t)got + size + m) & ~m;
	kern_return_t kr = vm_protect(mach_task_self(), a, e - a, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		op2_log("shim: imports cannot be changed: %d", kr);
		return;
	}
	for (unsigned k = 0; k < 6; k++) {
		for (unsigned long i = 0; gWant[k].real && i < size / sizeof(void *); i++) {
			if (got[i] == gWant[k].real) {
				got[i] = gWant[k].mine;
				gPatched |= 1 << k;
			}
		}
	}
	vm_protect(mach_task_self(), a, e - a, FALSE, VM_PROT_READ);
}

/* looked up before the file is loaded, not inside dyld's callback */
static void
wanted(void)
{
	static const char *const names[6] = { "MGGetProductType", "_os_log_impl", "_os_log_error_impl", "os_log_type_enabled",
		"MGGetBoolAnswer", "_os_feature_enabled_impl" };
	void *const mine[6] = { (void *)my_MGGetProductType, (void *)my_os_log_impl, (void *)my_os_log_impl,
		(void *)my_os_log_type_enabled, (void *)my_MGGetBoolAnswer, (void *)my_os_feature_enabled };
	dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_NOW);
	for (unsigned k = 0; k < 6; k++) {
		gWant[k].name = names[k];
		gWant[k].mine = mine[k];
		gWant[k].real = dlsym(RTLD_DEFAULT, names[k]);
	}
	real_MGGetBoolAnswer = (void *)gWant[4].real;
	real_os_feature_enabled = (void *)gWant[5].real;
}

/* ---------------------------------------------------------------- guard */

static bool
setState(const char *boot, int n)
{
	int fd = open(STATE, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return false;
	char b[80];
	int k = snprintf(b, sizeof b, "%s %d\n", boot, n);
	bool ok = write(fd, b, (size_t)k) == k;
	close(fd);
	return ok;
}

static bool
mayStart(void)
{
	static char boot[40];
	size_t n = sizeof boot;
	if (access(OFF, F_OK) == 0) {
		op2_log("shim: switched off by " OFF);
		return false;
	}
	if (sysctlbyname("kern.bootsessionuuid", boot, &n, NULL, 0) != 0)
		strcpy(boot, "?");
	char b[80] = "", was[40] = "";
	int tries = 0, fd = open(STATE, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		ssize_t k = read(fd, b, sizeof b - 1);
		close(fd);
		if (k > 0 && (sscanf(b, "%39s %d", was, &tries) != 2 || strcmp(was, boot) != 0))
			tries = 0;
	}
	if (tries >= 2) {
		op2_log("shim: VirtualAudio failed twice in this boot: left out, no sound");
		return false;
	}
	if (!setState(boot, tries + 1) && getpid() > 60) {
		op2_log("shim: no state file and not the first start (pid %d): left out", getpid());
		return false;
	}
	op2_log("shim: start %d of VirtualAudio in this boot", tries + 1);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60ll * NSEC_PER_SEC), dispatch_get_global_queue(0, 0), ^{
		setState(boot, 0);
		op2_log("shim: VirtualAudio has run for 60 s");
	});
	return true;
}

__attribute__((visibility("default"))) void *
New_VirtualAudio_PlugIn(CFAllocatorRef alloc, CFUUIDRef type)
{
	static void *(*real)(CFAllocatorRef, CFUUIDRef);
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		if (!mayStart())
			return;
		wanted();
		_dyld_register_func_for_add_image(imageAdded);
		void *h = dlopen(REAL, RTLD_NOW | RTLD_LOCAL);
		if (h == NULL) {
			op2_log("shim: %s", dlerror());
			return;
		}
		real = (void *(*)(CFAllocatorRef, CFUUIDRef))dlsym(h, "New_VirtualAudio_PlugIn");
		op2_log("shim: loaded, imports changed 0x%x (0x3f wanted), factory %s", gPatched, real ? "found" : "missing");
#ifndef OP2VA_TEST
		/* Model 94 sets policy word 0x674924 to 2, which makes VirtualAudio build Speaker as an SPP aggregate
		 * of mode 1 (0x29d0ac -> 1): AggregateDevice_Simple then requires >= 1 input stream on Speaker and
		 * throws at AggregateDevice_Simple.cpp:95. Value 1 selects aggregate mode 0 (no input streams) and
		 * the plain speaker effect 'sprt' instead of speakerphone 'clsp'. */
		if (gBase) {
			((void (*)(void))(gBase + 0x4c548))();
			volatile uint32_t *mode = (volatile uint32_t *)(gBase + 0x674924);
			uint32_t was = *mode;
			*mode = 1;
			op2_log("shim: speaker policy mode %u -> %u (flags 0x%x)", was, *mode,
			    *(volatile uint32_t *)(gBase + 0x674938));
		}
#endif
	});
	if (real == NULL)
		return NULL;
	void *r = real(alloc, type);
	op2_log("shim: factory returned %s; model number %u, known %u (94, 1 wanted)", r ? "an object" : "nothing",
	    gBase ? *(const uint32_t *)(gBase + MODELAT) : 0, gBase ? *(const uint8_t *)(gBase + MODELAT + 4) : 0);
	return r;
}
