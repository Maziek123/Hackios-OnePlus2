/*
 * OP2Metal: Apple Metal Driver Bundle implementation for OnePlus 2 (Snapdragon 810 / Adreno 430).
 *
 * Provides userspace Metal driver interface compliant with Apple's Metal.framework
 * and IOAccelerator.framework architecture on iOS 12.5.7 (16H81).
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <sys/sysctl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <errno.h>
#include <IOSurface/IOSurfaceRef.h>
#include <execinfo.h>
#include <signal.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include "op2_keyboard.h"
#include "op2_metallib.h"
#include "op2_msl.h"

#if TARGET_OS_OSX
#define OP2_MSL_OS "macos"
#else
#define OP2_MSL_OS "ios"
#endif
#include "op2mtl.h"   /* userland/op2mtl: the GPU driver core this shim maps Metal onto (G5b) */

#ifndef MTLHazardTrackingModeDefault
#define MTLHazardTrackingModeDefault 0
#endif

#define OP2_RETURNS_RETAINED __attribute__((ns_returns_retained))
#define OP2_INIT_METHOD __attribute__((ns_returns_retained))

/* IOKit Declarations */
typedef mach_port_t io_object_t;
typedef io_object_t io_service_t;
typedef io_object_t io_connect_t;
extern const mach_port_t kIOMasterPortDefault;
CFMutableDictionaryRef IOServiceMatching(const char *name);
io_service_t IOServiceGetMatchingService(mach_port_t masterPort, CFDictionaryRef matching);
kern_return_t IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type, io_connect_t *connect);
kern_return_t IOServiceClose(io_connect_t connect);
kern_return_t IOObjectRelease(io_object_t object);
kern_return_t IOConnectCallScalarMethod(io_connect_t connect, uint32_t selector,
    const uint64_t *input, uint32_t inputCnt,
    uint64_t *output, uint32_t *outputCnt);

static Class gBaseDevice;
static unsigned int gAcceleratorPort;
static id gDeviceInstance;
static BOOL gDeviceAdded = NO;

static void kernelLog(const char *line);

/*
 * G5a trace: every line goes to the kernel log (OP2GPU kOP2Log -> ramoops; NSLog never reaches it), as
 * "M <process>: <message>". Deduplicated per process on the message with its digits dropped (pointers,
 * counters), so each distinct call shape shows once; at most 480 distinct lines per process.
 */
static void
op2_log(NSString *format, ...)
{
	va_list args;
	va_start(args, format);
	NSString *msg = [[NSString alloc] initWithFormat:format arguments:args];
	va_end(args);
	const char *m = [msg UTF8String];
	uint32_t h = 2166136261u;
	for (const char *c = m; *c; c++) {
		if ((*c >= '0' && *c <= '9') || *c == 'x') continue;
		h = (h ^ (uint8_t)*c) * 16777619u;
	}
	static uint32_t seen[480];
	static unsigned n;
	for (unsigned i = 0; i < n; i++)
		if (seen[i] == h) return;
	if (n >= 480) return;
	seen[n++] = h;
	char line[128];
	snprintf(line, sizeof line, "M %s: %s", getprogname(), m);
	kernelLog(line);
}

/*
 * G5b trace lines whose numbers matter (pipeline descriptors, bindings, constant buffer bytes): only an exact
 * repeat is dropped, at most 700 lines per process (backboardd's 119 pipelines used up 360 in round g5b-6).
 */
static void
op2_trace(const char *fmt, ...)
{
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	static uint32_t seen[700];
	static unsigned n;
	char line[128];
	int k = snprintf(line, sizeof line, "M %s: ", getprogname());
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line + k, sizeof line - (size_t)k, fmt, ap);
	va_end(ap);
	uint32_t h = 2166136261u;
	for (const char *c = line; *c; c++)
		h = (h ^ (uint8_t)*c) * 16777619u;
	pthread_mutex_lock(&lock);
	BOOL fresh = n < 700;
	for (unsigned i = 0; fresh && i < n; i++)
		if (seen[i] == h)
			fresh = NO;
	if (fresh)
		seen[n++] = h;
	pthread_mutex_unlock(&lock);
	if (fresh)
		kernelLog(line);
}

/*
 * ---- G5b: the GPU behind the shim ----
 * /usr/local/lib/op2mtl.dylib (Mesa fd4 + the AIR front end behind a C API, userland/op2mtl) is dlopened the
 * first time a process makes a Metal object. If it is absent (its rootfs slot is all zeros), of another API
 * version, or the GPU does not open, gMtl stays NULL and every object below is today's CPU stub.
 */
#define OP2MTL_CALLS(X) \
	X(unsigned, version, (void)) \
	X(const char *, last_error, (void)) \
	X(void, set_log, (void (*)(const char *))) \
	X(op2mtl_device *, device_open, (void)) \
	X(const char *, device_name, (op2mtl_device *)) \
	X(op2mtl_library *, library_new, (op2mtl_device *, const void *, size_t)) \
	X(void, library_free, (op2mtl_library *)) \
	X(op2mtl_pipeline *, pipeline_new, (op2mtl_device *, const struct op2mtl_pipeline_desc *)) \
	X(void, pipeline_free, (op2mtl_pipeline *)) \
	X(op2mtl_buffer *, buffer_new, (op2mtl_device *, size_t)) \
	X(void *, buffer_contents, (op2mtl_buffer *)) \
	X(void, buffer_free, (op2mtl_buffer *)) \
	X(op2mtl_texture *, texture_new, (op2mtl_device *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)) \
	X(op2mtl_texture *, texture_from_iosurface, (op2mtl_device *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)) \
	X(bool, texture_replace, (op2mtl_texture *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const void *, size_t)) \
	X(bool, texture_read, (op2mtl_texture *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, void *, size_t)) \
	X(void, texture_free, (op2mtl_texture *)) \
	X(op2mtl_sampler *, sampler_new, (op2mtl_device *, const struct op2mtl_sampler_desc *)) \
	X(void, sampler_free, (op2mtl_sampler *)) \
	X(bool, pass_begin, (op2mtl_device *, const struct op2mtl_pass_attachment *)) \
	X(void, set_pipeline, (op2mtl_device *, op2mtl_pipeline *)) \
	X(void, set_viewport, (op2mtl_device *, double, double, double, double, double, double)) \
	X(void, set_scissor, (op2mtl_device *, uint32_t, uint32_t, uint32_t, uint32_t)) \
	X(void, set_buffer, (op2mtl_device *, unsigned, unsigned, op2mtl_buffer *, size_t)) \
	X(void, set_buffer_offset, (op2mtl_device *, unsigned, unsigned, size_t)) \
	X(void, set_bytes, (op2mtl_device *, unsigned, unsigned, const void *, size_t)) \
	X(void, set_texture, (op2mtl_device *, unsigned, unsigned, op2mtl_texture *)) \
	X(void, set_sampler, (op2mtl_device *, unsigned, unsigned, op2mtl_sampler *)) \
	X(bool, draw, (op2mtl_device *, uint32_t, uint32_t, uint32_t, uint32_t)) \
	X(bool, draw_indexed, (op2mtl_device *, uint32_t, uint32_t, uint32_t, op2mtl_buffer *, size_t, uint32_t)) \
	X(void, pass_end, (op2mtl_device *)) \
	X(uint64_t, commit, (op2mtl_device *)) \
	X(bool, wait, (op2mtl_device *, uint64_t, uint64_t))

#define X(ret, name, args) ret (*name) args;
static struct { OP2MTL_CALLS(X) } M;
#undef X
static op2mtl_device *gMtl;   /* NULL: no GPU, the CPU stubs */
static void *gMtlHandle;      /* op2mtl.dylib, opened RTLD_LOCAL: look its extra symbols up here */
/*
 * op2mtl encodes straight into one Gallium context: a render pass must not interleave with another thread's
 * pass, nor a commit land in the middle of one. Held from renderCommandEncoder to endEncoding, and around
 * commit + wait. The draw and commit counters below are kept under it too.
 */
static pthread_mutex_t gPassLock;
static void __attribute__((constructor)) initPassLock(void)
{
	pthread_mutexattr_t attr;
	pthread_mutexattr_init(&attr);
	pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
	pthread_mutex_init(&gPassLock, &attr);
	pthread_mutexattr_destroy(&attr);
}
static void gpuCommit(BOOL wait, uint64_t *fenceOut);
static void gpuDrain(void);
static void surfaceWritten(id texture);
static BOOL mayRunAhead(id drawable);
static double msSince(uint64_t t0);
static int gNoWait;          /* frames the app may be ahead of the GPU; 0: every commit waits (see gpuDrain's comment) */
static void *watchdogThread(void *arg);

static void
mtlLogSink(const char *line)
{
	/* the 5 s job counts (op2mtl jobs_report) must not depend on what is left of op2_trace's 700 lines: on 2026-12-13
	 * backboardd had used them up before the first animation */
	if (strncmp(line, "jobs ", 5) == 0) {
		char l[128];
		snprintf(l, sizeof l, "M %s: L %.108s", getprogname(), line);
		kernelLog(l);
		return;
	}
	op2_trace("L %.100s", line);
}

static void
keyboardLog(const char *line)
{
	op2_trace("%s", line);
}

static void
mtlOpen(void)
{
	void *h = dlopen("/usr/local/lib/op2mtl.dylib", RTLD_NOW | RTLD_LOCAL);
	gMtlHandle = h;
	if (!h) {
		const char *e = dlerror();
		op2_trace("G op2mtl not loaded (CPU stubs): %.80s", e ? e : "?");
		return;
	}
#define X(ret, name, args) \
	M.name = (ret (*) args)dlsym(h, "op2mtl_" #name); \
	if (!M.name) { op2_trace("G op2mtl lacks op2mtl_%s (CPU stubs)", #name); return; }
	OP2MTL_CALLS(X)
#undef X
	if (M.version() != OP2MTL_VERSION) {
		op2_trace("G op2mtl API %u, this shim wants %u (CPU stubs)", M.version(), OP2MTL_VERSION);
		return;
	}
	M.set_log(mtlLogSink);
	op2mtl_device *d = M.device_open();
	if (!d) {
		op2_trace("G op2mtl device: %.90s (CPU stubs)", M.last_error());
		return;
	}
	gMtl = d;
	op2_trace("G GPU rendering through op2mtl (%.60s); %s", M.device_name(d),
	          gNoWait == 2 ? "frames run 2 ahead" : gNoWait ? "frames run ahead" : "every commit waits");
	/* the last boot's frame captures are not this boot's: remove captures older than this boot (a backboardd
	 * restarted in the same boot keeps them: round fable-25 lost its captures that way) */
	if (!strcmp(getprogname(), "backboardd")) {
		struct timeval boot = { 0 };
		size_t bl = sizeof boot;
		if (sysctlbyname("kern.boottime", &boot, &bl, NULL, 0) == 0)
			for (unsigned n = 0; n < 8; n++) {
				char path[64];
				struct stat st;
				snprintf(path, sizeof path, "/private/var/tmp/op2cap-%u.bgra", n);
				if (stat(path, &st) == 0 && st.st_mtime < boot.tv_sec)
					unlink(path);
			}
	}
	/* where the code is in this process, so a crash's pc can be found in the unstripped builds (atos -l) */
	Dl_info a, b;
	if (dladdr((const void *)M.version, &a) && dladdr((const void *)&mtlOpen, &b))
		op2_trace("G images: op2mtl.dylib at %p, OP2Metal at %p", a.dli_fbase, b.dli_fbase);
	pthread_t w;
	if (pthread_create(&w, NULL, watchdogThread, NULL) == 0)
		pthread_detach(w);
}

/* the GPU device, opened on first use; NULL when this process renders with the CPU stubs */
/* op2mtl_texture_resolve (2026-12-19, supersampled multisampling): NULL where this op2mtl has none, and then
 * multisample textures keep one sample */
static bool (*gResolve)(op2mtl_texture *, op2mtl_texture *, uint32_t, uint32_t);

static BOOL
resolveLookup(void)
{
	static volatile BOOL looked;   /* (looked up once op2mtl is open: asked before, the answer is NO) */
	if (!looked && gMtlHandle) {
		if (!getenv("OP2METAL_NOSSAA"))
			gResolve = dlsym(gMtlHandle, "op2mtl_texture_resolve");
		looked = YES;
	}
	return gResolve != NULL;
}

static op2mtl_device *
mtl(void)
{
	static dispatch_once_t once;
	dispatch_once(&once, ^{ mtlOpen(); });
	return gMtl;
}

/* 1, 2 and 4 samples (2026-12-19: 2 and 4 supersampled, see deviceNewTexture); 8 is NO, as on an A8 */
static BOOL
deviceSupportsSampleCount(__unused id self, __unused SEL _cmd, NSUInteger n)
{
	(void)mtl();
	return n == 1 || ((n == 2 || n == 4) && resolveLookup());
}


static double
msSince(uint64_t t0)
{
	static mach_timebase_info_data_t tb;
	if (!tb.denom)
		mach_timebase_info(&tb);
	return (double)(mach_absolute_time() - t0) * tb.numer / tb.denom / 1e6;
}

/* the first n bytes as hex, for the binding trace */
static const char *
hexOf(const void *p, size_t n, char *out, size_t cap)
{
	static const char hx[] = "0123456789abcdef";
	size_t k = 0;
	for (size_t i = 0; p && i < n && k + 2 < cap; i++) {
		uint8_t b = ((const uint8_t *)p)[i];
		out[k++] = hx[b >> 4];
		out[k++] = hx[b & 15];
	}
	out[k] = 0;
	return out;
}

/*
 * G5b stuck-watchdog. Round g5b-4: backboardd spun at 200% CPU after making its render target, before its first
 * GPU commit, for the rest of the boot, and nothing said where. A GPU operation (pass, commit, pipeline, texture)
 * marks itself busy; if one is still busy after 20 s, or no GPU commit has happened 30 s after the last pipeline
 * was made, the threads using CPU are sampled: pc, lr and the frame-pointer chain, as image+offset for atos.
 * Stacks are copied while each thread is suspended and only resolved (dladdr, logging) after it is resumed, so a
 * thread suspended inside dyld or malloc cannot deadlock the sampler.
 */
static volatile uint64_t gBusySince, gLastPipelineAt;
static const char *volatile gBusyWhat;
static volatile unsigned gCommitsSeen;

static void
busyBegin(const char *what)
{
	gBusyWhat = what;
	gBusySince = mach_absolute_time();
}

static void
busyEnd(void)
{
	gBusySince = 0;
}

/*
 * The pass lock for a new encoder. 2026-11-17: never wait forever. One global op2mtl context means one pass at a time;
 * WebKit's WebContent started a pass on one thread and, mid-pass, dispatch_sync'ed to a queue that wanted its own pass:
 * deadlock, white page. After 100 ms the pass is dropped (its draws are skipped).
 * 2026-12-17: backboardd dropped passes as well: seen while an app closed, when the film of the panel's pages shows the
 * icons drawn over the app's old picture, without the wallpaper. It draws the whole screen: there it waits up to 3 s.
 * Every wait over 20 ms is logged with what the other thread was doing (the first 40).
 */
static BOOL
passLock(const char *kind)
{
	static int limit;
	if (!limit)
		limit = strcmp(getprogname(), "backboardd") ? 100 : 3000;
	if (pthread_mutex_trylock(&gPassLock) == 0)
		return YES;
	uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), ms = 0;
	const char *what = gBusyWhat;
	BOOL got = NO;
	while (!got && ms < (uint64_t)limit) {
		usleep(500);
		got = pthread_mutex_trylock(&gPassLock) == 0;
		ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1000000;
	}
	static _Atomic unsigned said;
	if ((!got || ms >= 20) && atomic_fetch_add(&said, 1) < 40)
		op2_trace("G %s %s %llu ms for another thread's %s", kind, got ? "waited" : "SKIPPED after", ms,
		          what ? what : "work");
	return got;
}

static void
addrText(uint64_t a, char *out, size_t cap)
{
	Dl_info i;
	if (a && dladdr((const void *)a, &i) && i.dli_fbase) {
		const char *n = i.dli_fname ? strrchr(i.dli_fname, '/') : NULL;
		n = n ? n + 1 : (i.dli_fname ? i.dli_fname : "?");
		snprintf(out, cap, "%.12s+%llx", n, (unsigned long long)(a - (uint64_t)i.dli_fbase));
	} else {
		snprintf(out, cap, "%llx", (unsigned long long)a);
	}
}

#define W_THREADS 8
#define W_FRAMES 14

static void
sampleThreads(const char *why)
{
	char line[128];
	snprintf(line, sizeof line, "M %s: W %s", getprogname(), why);
	kernelLog(line);
	thread_act_array_t th;
	mach_msg_type_number_t n;
	if (task_threads(mach_task_self(), &th, &n) != KERN_SUCCESS)
		return;
	thread_t me = mach_thread_self();
	uint64_t pcs[W_THREADS][W_FRAMES];
	unsigned np[W_THREADS], idx[W_THREADS], cpu[W_THREADS], nt = 0;
	for (unsigned i = 0; i < n; i++) {
		struct thread_basic_info bi;
		mach_msg_type_number_t bc = THREAD_BASIC_INFO_COUNT;
		if (th[i] != me && nt < W_THREADS &&
		    thread_info(th[i], THREAD_BASIC_INFO, (thread_info_t)&bi, &bc) == KERN_SUCCESS &&
		    bi.cpu_usage > TH_USAGE_SCALE / 4 && thread_suspend(th[i]) == KERN_SUCCESS) {
			arm_thread_state64_t st;
			mach_msg_type_number_t sc = ARM_THREAD_STATE64_COUNT;
			unsigned k = 0;
			if (thread_get_state(th[i], ARM_THREAD_STATE64, (thread_state_t)&st, &sc) == KERN_SUCCESS) {
				pcs[nt][k++] = st.__pc;
				pcs[nt][k++] = st.__lr;
				uint64_t fp = st.__fp;
				while (k < W_FRAMES && fp && !(fp & 7)) {
					uint64_t fr[2];
					vm_size_t got = 0;
					if (vm_read_overwrite(mach_task_self(), (vm_address_t)fp, sizeof fr, (vm_address_t)fr, &got) !=
					        KERN_SUCCESS || got != sizeof fr)
						break;
					if (fr[1])
						pcs[nt][k++] = fr[1];
					if (fr[0] <= fp)
						break;
					fp = fr[0];
				}
			}
			thread_resume(th[i]);
			np[nt] = k;
			idx[nt] = i;
			cpu[nt] = (unsigned)bi.cpu_usage / 10;
			nt++;
		}
		mach_port_deallocate(mach_task_self(), th[i]);
	}
	mach_port_deallocate(mach_task_self(), me);
	vm_deallocate(mach_task_self(), (vm_address_t)th, n * sizeof th[0]);

	for (unsigned t = 0; t < nt; t++) {
		size_t k = 0;
		for (unsigned j = 0; j < np[t]; j++) {
			char a[48];
			addrText(pcs[t][j], a, sizeof a);
			if (k == 0)
				k = (size_t)snprintf(line, sizeof line, "M %s: W t%u %u%%%s", getprogname(), idx[t], cpu[t],
				                     j ? " .." : "");
			k += (size_t)snprintf(line + k, sizeof line - k, " %s", a);
			if (k > 88 || j + 1 == np[t]) {
				kernelLog(line);
				k = 0;
			}
		}
	}
	if (!nt) {
		snprintf(line, sizeof line, "M %s: W no thread is using CPU", getprogname());
		kernelLog(line);
	}
}

static void *
watchdogThread(__unused void *arg)
{
	unsigned samples = 0, periodic = 0, elapsed = 0;
	BOOL idleSampled = NO;
	while (samples < 3 || periodic < 5) {
		sleep(5);
		elapsed += 5;
		uint64_t t = gBusySince, lp = gLastPipelineAt;
		char why[100];
		/* iOS 15: also every 40 s from 90 s on (5 times), whatever the state: a thread spinning at full CPU
		 * after the first frames (2026-12-05, presents 3-12 a minute) showed nowhere else */
		if (periodic < 5 && elapsed >= 90 && (elapsed - 90) % 40 == 0) {
			snprintf(why, sizeof why, "periodic %u s, %u commits", elapsed, gCommitsSeen);
			sampleThreads(why);
			periodic++;
			continue;
		}
		if (samples >= 3)
			continue;
		if (t && msSince(t) > 20000) {
			snprintf(why, sizeof why, "stuck %.0f s in %s", msSince(t) / 1000, gBusyWhat ? gBusyWhat : "?");
			sampleThreads(why);
			samples++;
			sleep(30);
		} else if (!idleSampled && lp && !gCommitsSeen && msSince(lp) > 30000) {
			snprintf(why, sizeof why, "no GPU commit %.0f s after the last pipeline", msSince(lp) / 1000);
			sampleThreads(why);
			idleSampled = YES;
			samples++;
		}
	}
	return NULL;
}

/* Structs and architectures */
struct MTLTargetDeviceArch {
	uint64_t target;
	uint32_t version;
	const char *name;
};

static struct MTLTargetDeviceArch gTargetArch = {
	.target = 0,
	.version = 0,
	.name = "Adreno430"
};

static const struct MTLTargetDeviceArch *
deviceTargetDeviceInfo(__unused id self, __unused SEL _cmd)
{
	return &gTargetArch;
}

/* Protocol registration and dynamic selector forwarding */
static Protocol *gProtocols[128];
static unsigned gProtocolCount = 0;

/*
 * Inherited-method trace (iOS 15 bring-up). Our classes subclass Apple's _MTL* classes, so a Metal method we do
 * not override runs Apple's code silently (newPipelineLibraryWithFilePath:error: crashed that way). Each inherited
 * method of a Metal.framework base class is pointed at _objc_msgForward; forwardInvocation: logs it once
 * ("inherited -[cls sel]") and runs Apple's implementation unchanged. OP2MTL_NOTRACE=1 in the environment: off.
 */
@interface NSInvocation (OP2Private)
- (void)invokeUsingIMP:(IMP)imp;
@end

#define OP2_TRACE_MAX 512
static struct op2Traced {
	Class cls;
	SEL sel;
	IMP imp;
	const char *types;
	int logged;
} gTraced[OP2_TRACE_MAX];
static unsigned gTracedCount;

static struct op2Traced *
tracedFor(Class cls, SEL sel)
{
	for (Class c = cls; c != Nil; c = class_getSuperclass(c))
		for (unsigned i = 0; i < gTracedCount; i++)
			if (gTraced[i].cls == c && gTraced[i].sel == sel)
				return &gTraced[i];
	return NULL;
}

static int
traceSkip(const char *n)
{
	static const char *const skip[] = { "init", "dealloc", ".cxx", "retain", "release", "autorelease", "_try",
		"_is", "allowsWeak", "class", "respondsToSelector:", "conformsToProtocol:", "isKindOfClass:",
		"isMemberOfClass:", "methodSignatureForSelector:", "forwardInvocation:", "description", "debugDescription",
		"hash", "isEqual:", "zone", "self", "copy", "mutableCopy", "finalize", "supportsFamily:", NULL };
	for (unsigned i = 0; skip[i]; i++)
		if (strncmp(n, skip[i], strlen(skip[i])) == 0)
			return 1;
	return 0;
}

static void
traceInherited(Class cls)
{
	if (cls == Nil || getenv("OP2MTL_NOTRACE"))
		return;
	unsigned added = 0;
	for (Class c = class_getSuperclass(cls); c != Nil; c = class_getSuperclass(c)) {
		const char *img = class_getImageName(c);
		if (img == NULL || strstr(img, "Metal.framework") == NULL)
			break;
		unsigned n = 0;
		Method *ms = class_copyMethodList(c, &n);
		for (unsigned i = 0; i < n && gTracedCount < OP2_TRACE_MAX; i++) {
			SEL sel = method_getName(ms[i]);
			const char *name = sel_getName(sel);
			const char *types = method_getTypeEncoding(ms[i]);
			if (types == NULL || traceSkip(name))
				continue;
			/* only selectors the class still inherits (not ours, not already traced) */
			if (class_getMethodImplementation(cls, sel) != method_getImplementation(ms[i]))
				continue;
			@try {
				if ([NSMethodSignature signatureWithObjCTypes:types] == nil)
					continue;
			} @catch (id e) {
				continue;
			}
			gTraced[gTracedCount++] = (struct op2Traced){ cls, sel, method_getImplementation(ms[i]), types, 0 };
			class_addMethod(cls, sel, _objc_msgForward, types);
			added++;
		}
		free(ms);
	}
	op2_log(@"trace: %s: %u inherited Metal methods traced", class_getName(cls), added);
}

static NSMethodSignature *deviceMethodSignature(id self, SEL _cmd, SEL selector);

static id
deviceMethodSignature(id self, SEL _cmd, SEL selector)
{
	(void)_cmd;
	struct op2Traced *t = tracedFor(object_getClass(self), selector);
	if (t != NULL)
		return [NSMethodSignature signatureWithObjCTypes:t->types];
	for (unsigned i = 0; i < gProtocolCount; i++) {
		struct objc_method_description desc = protocol_getMethodDescription(gProtocols[i], selector, NO, YES);
		if (desc.name == NULL) {
			desc = protocol_getMethodDescription(gProtocols[i], selector, YES, YES);
		}
		if (desc.name != NULL && desc.types != NULL) {
			return [NSMethodSignature signatureWithObjCTypes:desc.types];
		}
	}
	return [NSMethodSignature signatureWithObjCTypes:"v@:"];
}

static void
deviceForwardInvocation(id self, SEL _cmd, NSInvocation *invocation)
{
	SEL sel = [invocation selector];
	NSMethodSignature *sig = [invocation methodSignature];
	NSUInteger retLen = [sig methodReturnLength];

	struct op2Traced *t = tracedFor(object_getClass(self), sel);
	if (t != NULL) {
		if (!t->logged) {
			t->logged = 1;
			op2_log(@"inherited -[%s %s] %s", object_getClassName(self), sel_getName(sel), t->types);
		}
		/* 2026-12-13: logged once, so from now on Apple's method is called directly: every further call went through
		 * _objc_msgForward, two scans of gTraced and an NSInvocation (the top function of backboardd's profile) */
		class_replaceMethod(t->cls, sel, t->imp, t->types);
		[invocation invokeUsingIMP:t->imp];
		return;
	}

	op2_log(@"unimpl -[%s %s] ret %lu", object_getClassName(self), sel_getName(sel), (unsigned long)retLen);

	if (retLen > 0) {
		void *zeroBuffer = calloc(1, retLen);
		[invocation setReturnValue:zeroBuffer];
		free(zeroBuffer);
	}
}

/* Forward declarations */
static Class gQueueClass;
static Class gBufferClass;
static Class gLibraryClass;
static Class gFunctionClass;
static Class gCommandBufferClass;
static Class gBlitEncoderClass;
static Class gRenderEncoderClass;
static Class gTextureClass;
static Class gPipelineClass;

/* Internal ivar access */
static void **
stateOf(__unsafe_unretained id self)
{
	/* 2026-12-13: the ivar's offset per class, kept: looking it up by name on every call compared strings all the time.
	 * An entry is claimed once (busy marker, offset, then the class) and never changes; a full table looks up again. */
	static struct { _Atomic(uintptr_t) cls; ptrdiff_t off; } known[16];
	Class cls = object_getClass(self);
	uintptr_t key = (uintptr_t)(__bridge void *)cls;
	unsigned i;
	for (i = 0; i < 16; i++) {
		uintptr_t c = atomic_load_explicit(&known[i].cls, memory_order_acquire);
		if (c == key)
			return (void **)((uint8_t *)(__bridge void *)self + known[i].off);
		if (c == 0)
			break;
	}
	Ivar ivar = class_getInstanceVariable(cls, "_op2State");
	if (ivar == NULL) {
		return NULL;
	}
	ptrdiff_t off = ivar_getOffset(ivar);
	uintptr_t none = 0;
	if (i < 16 && atomic_compare_exchange_strong(&known[i].cls, &none, (uintptr_t)1)) {
		known[i].off = off;
		atomic_store_explicit(&known[i].cls, key, memory_order_release);
	}
	return (void **)((uint8_t *)(__bridge void *)self + off);
}

static void
deallocWith(__unsafe_unretained id self, SEL _cmd, __unused Class cls, void (*freeCb)(void *))
{
	void **slot = stateOf(self);
	if (slot != NULL && *slot != NULL) {
		if (freeCb) {
			freeCb(*slot);
		}
		*slot = NULL;
	}
	struct objc_super sup = { self, objc_getClass("NSObject") };
	void (*send)(struct objc_super *, SEL) = (void (*)(struct objc_super *, SEL))objc_msgSendSuper;
	send(&sup, _cmd);
}

static id
objectDevice(__unused id self, __unused SEL _cmd)
{
	return gDeviceInstance;
}

/* ---- Buffers ---- */
struct op2_buffer {
	void *bytes;
	NSUInteger length;
	NSUInteger options;
	void (^deallocator)(void *, NSUInteger);
	NSString *label;
	uint64_t gpuAddress;
	uint32_t purgeableState;
	op2mtl_buffer *gpu;   /* G5b: the GPU buffer whose CPU mapping `bytes` is; NULL = plain memory */
};

static void
bufferFree(void *state)
{
	struct op2_buffer *b = (struct op2_buffer *)state;
	if (b->gpu) {
		M.buffer_free(b->gpu);
	} else if (b->deallocator) {
		b->deallocator(b->bytes, b->length);
	} else if (b->bytes) {
		free(b->bytes);
	}
	b->label = nil;
	free(b);
}

static void
bufferDealloc(__unsafe_unretained id self, SEL _cmd)
{
	deallocWith(self, _cmd, gBufferClass, bufferFree);
}

static struct op2_buffer *
bufferOf(id self)
{
	void **slot = stateOf(self);
	return slot != NULL ? (struct op2_buffer *)*slot : NULL;
}

static void *
bufferContents(id self, __unused SEL _cmd)
{
	struct op2_buffer *b = bufferOf(self);
	return b != NULL ? b->bytes : NULL;
}

static NSUInteger
bufferLength(id self, __unused SEL _cmd)
{
	struct op2_buffer *b = bufferOf(self);
	return b != NULL ? b->length : 0;
}

static NSUInteger
bufferOptions(id self, __unused SEL _cmd)
{
	struct op2_buffer *b = bufferOf(self);
	return b != NULL ? b->options : 0;
}

static NSUInteger
bufferStorageMode(id self, __unused SEL _cmd)
{
	struct op2_buffer *b = bufferOf(self);
	return b != NULL ? ((b->options >> MTLResourceStorageModeShift) & 0xf) : MTLStorageModeShared;
}

static NSUInteger
bufferCacheMode(id self, __unused SEL _cmd)
{
	struct op2_buffer *b = bufferOf(self);
	return b != NULL ? ((b->options >> MTLResourceCPUCacheModeShift) & 0xf) : MTLCPUCacheModeDefaultCache;
}

static NSUInteger
bufferHazardMode(id self, __unused SEL _cmd)
{
	struct op2_buffer *b = bufferOf(self);
	return b != NULL ? ((b->options >> MTLResourceHazardTrackingModeShift) & 0x3) : MTLHazardTrackingModeDefault;
}

static NSUInteger
bufferAllocatedSize(id self, __unused SEL _cmd)
{
	struct op2_buffer *b = bufferOf(self);
	return b != NULL ? b->length : 0;
}

static void
bufferDidModify(__unused id self, __unused SEL _cmd, __unused NSRange range)
{
}

static uint64_t
bufferGPUAddress(id self, __unused SEL _cmd)
{
	struct op2_buffer *b = bufferOf(self);
	return b != NULL ? b->gpuAddress : 0;
}

static NSUInteger
bufferPurgeable(id self, __unused SEL _cmd, NSUInteger state)
{
	struct op2_buffer *b = bufferOf(self);
	if (b == NULL) {
		return MTLPurgeableStateNonVolatile;
	}
	NSUInteger prev = b->purgeableState;
	if (state != MTLPurgeableStateKeepCurrent) {
		b->purgeableState = (uint32_t)state;
	}
	return prev;
}

OP2_RETURNS_RETAINED static id
deviceNewBufferBytes(id self, SEL _cmd, const void *bytes, NSUInteger length, NSUInteger options)
{
	id buf = ((id (*)(id, SEL, NSUInteger, NSUInteger))objc_msgSend)(self, sel_registerName("newBufferWithLength:options:"), length, options);
	void *dest = bufferContents(buf, NULL);
	if (dest && bytes && length) {
		memcpy(dest, bytes, length);
	}
	return buf;
}

OP2_RETURNS_RETAINED static id
deviceNewBufferNoCopy(__unused id self, __unused SEL _cmd, void *pointer, NSUInteger length, NSUInteger options, void (^deallocator)(void *, NSUInteger))
{
	if (gBufferClass == Nil || pointer == NULL) {
		return nil;
	}
	id bufObj = [[gBufferClass alloc] init];
	struct op2_buffer *buf = calloc(1, sizeof(*buf));
	void **slot = stateOf(bufObj);
	if (buf && slot) {
		buf->bytes = pointer;
		buf->length = length;
		buf->options = options;
		buf->deallocator = [deallocator copy];
		buf->purgeableState = MTLPurgeableStateNonVolatile;
		*slot = buf;
		return bufObj;
	}
	free(buf);
	return nil;
}

OP2_RETURNS_RETAINED static id
deviceNewBuffer(id self, SEL _cmd, NSUInteger length, NSUInteger options)
{
	/* G5b: a GPU buffer; `contents` is its own CPU mapping, so what CA writes there is what the GPU reads */
	op2mtl_device *dev = mtl();
	if (dev) {
		op2mtl_buffer *g = M.buffer_new(dev, length);
		void *map = g ? M.buffer_contents(g) : NULL;
		if (map) {
			memset(map, 0, length);
			id buf = deviceNewBufferNoCopy(self, _cmd, map, length, options, NULL);
			struct op2_buffer *b = buf ? bufferOf(buf) : NULL;
			if (b) {
				b->gpu = g;
				return buf;
			}
		}
		if (g)
			M.buffer_free(g);
		op2_log(@"G buffer of %lu bytes not on the GPU: %s", (unsigned long)length, M.last_error());
	}
	void *mem = calloc(1, length ? length : 1);
	if (mem == NULL) {
		return nil;
	}
	id buf = deviceNewBufferNoCopy(self, _cmd, mem, length, options, NULL);
	if (buf == nil) {
		free(mem);
	}
	return buf;
}

/* ---- Command Queue ---- */
static id
queueDevice(__unused id self, __unused SEL _cmd)
{
	return gDeviceInstance;
}

static id
queueLabel(__unused id self, __unused SEL _cmd)
{
	return @"OP2MetalQueue";
}

static void
queueSetLabel(__unused id self, __unused SEL _cmd, __unused NSString *label)
{
}

static void
queueSetGPUPriority(__unused id self, __unused SEL _cmd, __unused unsigned long priority)
{
}

static void
queueSetGPUPriorityOffset(__unused id self, __unused SEL _cmd, __unused unsigned long priority, __unused unsigned long offset)
{
}

static unsigned long
queueGetGPUPriority(__unused id self, __unused SEL _cmd)
{
	return 1;
}

static void
queueSetBackgroundGPUPriority(__unused id self, __unused SEL _cmd, __unused unsigned long priority)
{
}

static void
queueSetBackgroundGPUPriorityOffset(__unused id self, __unused SEL _cmd, __unused unsigned long priority, __unused unsigned long offset)
{
}

static unsigned long
queueGetBackgroundGPUPriority(__unused id self, __unused SEL _cmd)
{
	return 1;
}

static void
queueSetDispatchQueue(__unused id self, __unused SEL _cmd, __unused dispatch_queue_t queue)
{
}

static void
queueFinish(__unused id self, __unused SEL _cmd)
{
	gpuDrain();
}

/* ---- Command Buffer ---- */
struct op2_cmd_buf {
	id queue;
	id presentedDrawable;
	atomic_ulong status;        /* also written by the completion queue and by waitUntilCompleted */
	NSMutableArray *handlers;   /* completed / scheduled handlers, run once the GPU is done (G5b) */
	BOOL work;                  /* a render pass of this buffer went to the GPU */
	BOOL ahead;                 /* committed without waiting: the GPU may still be at it (fence) */
	BOOL finished;              /* presented, its handlers taken: a handler added now runs at once */
	BOOL committed, handled;    /* under gCbLock: commit was called; its handlers have returned (waitUntilCompleted) */
	uint64_t fence;
	/* 2026-12-18 (SystemCheck metal.status, metal.event, metal.enqueue): */
	double tKernel0, tKernel1, tGpu0, tGpu1;   /* kernelStart/EndTime, GPUStart/EndTime: host seconds (CACurrentMediaTime's) */
	NSMutableArray *signals;    /* encodeSignalEvent:value: -- event, value, ...: set when the buffer is done */
	BOOL enqueued;              /* -enqueue was called before commit: later commits on its queue wait for it */
	BOOL held;                  /* under gCbLock: committed, waiting for a buffer enqueued before it (enqueueHold) */
};
static pthread_mutex_t gCbLock = PTHREAD_MUTEX_INITIALIZER;   /* handlers and finished, of every command buffer */
static pthread_cond_t gCbHandled = PTHREAD_COND_INITIALIZER;  /* a buffer's `handled` was set */
static _Thread_local unsigned tFinishing;                     /* this thread is inside a buffer's handlers */
static atomic_uint gQueued;                                   /* command buffers waiting on a completion queue */

/* host seconds, as CACurrentMediaTime: what Metal's kernel/GPU start and end times are in */
static double
hostSeconds(void)
{
	static mach_timebase_info_data_t tb;
	if (!tb.denom)
		mach_timebase_info(&tb);
	return (double)mach_absolute_time() * tb.numer / tb.denom / 1e9;
}

/* the buffer is done: its GPU end time (once), then Completed */
static void
markCompleted(struct op2_cmd_buf *cb)
{
	if (cb->tGpu1 == 0) {
		double now = hostSeconds();
		if (cb->tKernel0 == 0)
			cb->tKernel0 = cb->tKernel1 = cb->tGpu0 = now;
		cb->tGpu1 = now;
	}
	cb->status = MTLCommandBufferStatusCompleted;
}

static void
cmdBufFree(void *state)
{
	struct op2_cmd_buf *cb = (struct op2_cmd_buf *)state;
	cb->queue = nil;
	cb->presentedDrawable = nil;
	cb->handlers = nil;
	free(cb);
}

static void
queueDealloc(__unsafe_unretained id self, SEL _cmd)
{
	struct objc_super sup = { self, objc_getClass("NSObject") };
	void (*send)(struct objc_super *, SEL) = (void (*)(struct objc_super *, SEL))objc_msgSendSuper;
	send(&sup, _cmd);
}

static void
commandBufferDealloc(__unsafe_unretained id self, SEL _cmd)
{
	deallocWith(self, _cmd, gCommandBufferClass, cmdBufFree);
}

static id
queueCommandBuffer(id self, __unused SEL _cmd)
{
	id cb = [[gCommandBufferClass alloc] init];
	struct op2_cmd_buf *state = calloc(1, sizeof(*state));
	void **slot = stateOf(cb);
	if (state && slot) {
		state->queue = self;
		state->status = MTLCommandBufferStatusNotEnqueued;
		*slot = state;
	}
	return cb;
}

OP2_RETURNS_RETAINED static id
deviceNewQueue(id self, __unused SEL _cmd)
{
	gDeviceInstance = self;
	if (gQueueClass == Nil) {
		return nil;
	}
	id queue = [[gQueueClass alloc] init];
	op2_log(@"newCommandQueue: queue instance %p created", (__bridge void *)queue);
	return queue;
}

OP2_RETURNS_RETAINED static id
deviceNewQueueMax(id self, SEL _cmd, __unused unsigned long maxBuffers)
{
	return deviceNewQueue(self, _cmd);
}

static unsigned long
commandBufferStatus(id self, __unused SEL _cmd)
{
	void **slot = stateOf(self);
	struct op2_cmd_buf *cb = slot ? (struct op2_cmd_buf *)*slot : NULL;
	return cb ? cb->status : MTLCommandBufferStatusCompleted;
}

static id
commandBufferError(__unused id self, __unused SEL _cmd)
{
	return nil;
}

/* a command buffer the GPU is done with: its drawable goes to the screen, then its handlers run */
static void
commandBufferFinish(id self, struct op2_cmd_buf *cb)
{
	if (cb->presentedDrawable != nil) {
		static atomic_uint sLogCommitCount;
		unsigned n = atomic_fetch_add(&sLogCommitCount, 1) + 1;
		if (n <= 3)
			op2_trace("Presenting drawable %p at commit (#%u)", (__bridge void *)cb->presentedDrawable, n);
		if ([cb->presentedDrawable respondsToSelector:@selector(present)]) {
			[cb->presentedDrawable present];
		}
	}
	markCompleted(cb);
	pthread_mutex_lock(&gCbLock);
	NSArray *signals = cb->signals;
	cb->signals = nil;
	pthread_mutex_unlock(&gCbLock);
	for (NSUInteger i = 0; i + 1 < signals.count; i += 2) {   /* the GPU is done: what the buffer signals, before its handlers */
		id ev = signals[i];
		if ([ev respondsToSelector:@selector(setSignaledValue:)])
			[ev setSignaledValue:[signals[i + 1] unsignedLongLongValue]];
	}
	pthread_mutex_lock(&gCbLock);
	cb->finished = YES;
	NSArray *handlers = cb->handlers;
	cb->handlers = nil;
	pthread_mutex_unlock(&gCbLock);
	__attribute__((objc_precise_lifetime)) id keep = self;   /* a handler may let go of the last reference */
	tFinishing++;
	for (void (^h)(id) in handlers)
		h(keep);
	tFinishing--;
	pthread_mutex_lock(&gCbLock);
	cb->handled = YES;
	pthread_cond_broadcast(&gCbHandled);
	pthread_mutex_unlock(&gCbLock);
}

/* a Metal command queue's completion queue: serial, so frames are presented and handlers run in commit order. One per
 * command queue, as Apple's: a handler of one may wait for another's work. */
static dispatch_queue_t
completionQueueOf(id queue)
{
	static char key;
	static dispatch_queue_t orphans;
	static dispatch_once_t once;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	dispatch_once(&once, ^{
		orphans = dispatch_queue_create("op2metal.completion.orphans", DISPATCH_QUEUE_SERIAL);
	});
	if (!queue)
		return orphans;
	pthread_mutex_lock(&lock);
	dispatch_queue_t q = objc_getAssociatedObject(queue, &key);
	if (!q) {
		q = dispatch_queue_create("op2metal.completion",
		                          dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
		                                                                  QOS_CLASS_USER_INTERACTIVE, 0));
		objc_setAssociatedObject(queue, &key, q, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	pthread_mutex_unlock(&lock);
	return q;
}

static void gpuFinished(uint64_t fence, uint64_t since);

/*
 * Enqueue order (2026-12-18, SystemCheck metal.enqueue; Flutter's Impeller relies on it): a queue's buffers are scheduled
 * in the order they were ENQUEUED. A buffer committed while one enqueued before it on its queue is not yet committed is
 * held -- status Committed, nothing finished, no handler run -- until that one is committed. The GPU work itself was
 * already done at encode time (passes run as they are encoded), so only what the app can see waits. Safety: a buffer is
 * held 2 s at most; if that ever runs out, holding is off for this process (an app that enqueues and never commits would
 * otherwise wait 2 s a frame). gEnqueuePending counts enqueued, uncommitted buffers: 0, and commit does none of this.
 */
static atomic_int gEnqueuePending;
static atomic_bool gHoldOff;
static atomic_int gHeldCount;   /* held buffers in this process: 0, and a commit lets nothing go */
static char gPendingKey, gHeldKey;
static void commandBufferCommit(id self, SEL _cmd);

static void
enqueueNote(id self, struct op2_cmd_buf *cb)
{
	id queue = cb->queue;
	if (!queue || atomic_load(&gHoldOff))
		return;
	pthread_mutex_lock(&gCbLock);
	NSHashTable *pending = objc_getAssociatedObject(queue, &gPendingKey);
	if (!pending) {
		pending = [NSHashTable weakObjectsHashTable];
		objc_setAssociatedObject(queue, &gPendingKey, pending, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	[pending addObject:self];
	cb->enqueued = YES;
	pthread_mutex_unlock(&gCbLock);
	atomic_fetch_add(&gEnqueuePending, 1);
}

/* the held buffers of `queue`, committed now if nothing enqueued before them is left (or `force`) */
static void
enqueueRelease(id queue, BOOL force)
{
	pthread_mutex_lock(&gCbLock);
	NSHashTable *pending = objc_getAssociatedObject(queue, &gPendingKey);
	NSMutableArray *held = objc_getAssociatedObject(queue, &gHeldKey);
	NSArray *go = nil;
	if (held.count && (force || pending.allObjects.count == 0)) {
		go = [held copy];
		[held removeAllObjects];
		atomic_fetch_sub(&gHeldCount, (int)go.count);
		for (id b in go) {
			void **slot = stateOf(b);
			if (slot && *slot)
				((struct op2_cmd_buf *)*slot)->held = NO;
		}
		pthread_cond_broadcast(&gCbHandled);
	}
	pthread_mutex_unlock(&gCbLock);
	for (id b in go)
		commandBufferCommit(b, NULL);
}

/* YES: `self` is held now (enqueueRelease commits it later) */
static BOOL
enqueueHold(id self, struct op2_cmd_buf *cb)
{
	id queue = cb->queue;
	if (cb->enqueued) {   /* off its queue's list first: a buffer held for this one is let go after this commit */
		cb->enqueued = NO;
		atomic_fetch_sub(&gEnqueuePending, 1);
		if (queue) {
			pthread_mutex_lock(&gCbLock);
			[(NSHashTable *)objc_getAssociatedObject(queue, &gPendingKey) removeObject:self];
			pthread_mutex_unlock(&gCbLock);
		}
	}
	if (!queue || atomic_load(&gEnqueuePending) <= 0 || atomic_load(&gHoldOff))
		return NO;
	pthread_mutex_lock(&gCbLock);
	NSHashTable *pending = objc_getAssociatedObject(queue, &gPendingKey);
	BOOL hold = pending.allObjects.count > 0;
	if (hold) {
		NSMutableArray *held = objc_getAssociatedObject(queue, &gHeldKey);
		if (!held) {
			held = [NSMutableArray array];
			objc_setAssociatedObject(queue, &gHeldKey, held, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		}
		[held addObject:self];
		cb->held = YES;
		atomic_fetch_add(&gHeldCount, 1);
		cb->status = MTLCommandBufferStatusCommitted;
	}
	pthread_mutex_unlock(&gCbLock);
	if (hold) {
		static atomic_uint said;
		if (atomic_fetch_add(&said, 1) < 3)
			op2_log(@"G enqueue order: a buffer committed while one enqueued before it is not: held until it is");
		__weak id weakQueue = queue;
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
			pthread_mutex_lock(&gCbLock);
			BOOL still = cb->held;
			pthread_mutex_unlock(&gCbLock);
			if (still) {
				atomic_store(&gHoldOff, true);
				op2_log(@"G enqueue order: a buffer waited 2 s for one enqueued before it; holding is off in this process");
				id q = weakQueue;
				if (q)
					enqueueRelease(q, YES);
			}
		});
		(void)self;
	}
	return hold;
}

/* a held buffer's waiters wait until it is let go (3 s at most) */
static void
enqueueWaitHeld(struct op2_cmd_buf *cb)
{
	if (!cb->held)
		return;
	struct timespec tick = { 0, 100000000 };
	uint64_t t0 = mach_absolute_time();
	pthread_mutex_lock(&gCbLock);
	while (cb->held && msSince(t0) < 3000)
		pthread_cond_timedwait_relative_np(&gCbHandled, &gCbLock, &tick);
	pthread_mutex_unlock(&gCbLock);
}

static void commitNow(id self, struct op2_cmd_buf *cb);

static void
commandBufferCommit(id self, __unused SEL _cmd)
{
	void **slot = stateOf(self);
	struct op2_cmd_buf *cb = slot ? (struct op2_cmd_buf *)*slot : NULL;
	if (cb && cb->held)
		return;   /* committed twice while held */
	if (cb && enqueueHold(self, cb))
		return;
	id queue = cb ? cb->queue : nil;
	commitNow(self, cb);
	if (queue && atomic_load(&gHeldCount) > 0)
		enqueueRelease(queue, NO);   /* buffers committed after this one but held for it */
}

static void
commitNow(id self, struct op2_cmd_buf *cb)
{
	if (cb) {
		cb->tKernel0 = hostSeconds();
		cb->status = MTLCommandBufferStatusCommitted;
		pthread_mutex_lock(&gCbLock);
		cb->committed = YES;
		pthread_mutex_unlock(&gCbLock);
		BOOL ahead = gMtl && cb->work && gNoWait && mayRunAhead(cb->presentedDrawable);
		uint64_t t0 = ahead ? mach_absolute_time() : 0;
		cb->tKernel1 = cb->tGpu0 = hostSeconds();
		if (gMtl && cb->work) {
			if (ahead)
				atomic_fetch_add(&gQueued, 1);   /* before the GPU has it: whatever is committed from here on queues up behind */
			gpuCommit(!ahead, &cb->fence);
			cb->ahead = ahead;
		}
		if (!ahead) {
			if (atomic_load(&gQueued) == 0) {   /* nothing before it is unfinished: finish it here, as always */
				commandBufferFinish(self, cb);
				return;
			}
			markCompleted(cb);   /* the GPU is; its handlers wait for the frames before it */
			atomic_fetch_add(&gQueued, 1);
		}
		dispatch_async(completionQueueOf(cb->queue), ^{
			@autoreleasepool {
				if (ahead)
					gpuFinished(cb->fence, t0);
				commandBufferFinish(self, cb);   /* self: the block keeps the command buffer */
			}
			atomic_fetch_sub(&gQueued, 1);
		});
	}
}

static void
commandBufferEnqueue(id self, __unused SEL _cmd)
{
	void **slot = stateOf(self);
	struct op2_cmd_buf *cb = slot ? (struct op2_cmd_buf *)*slot : NULL;
	if (cb && cb->status == MTLCommandBufferStatusNotEnqueued) {
		cb->status = MTLCommandBufferStatusEnqueued;
		enqueueNote(self, cb);
	}
}

/*
 * protectionOptions and its setter, on command buffers and textures (2026-12-13): not implemented, every call scanned
 * the trace table and built an NSInvocation to answer 0 (OP2Metal's hottest code in backboardd). No protected content
 * here: 0 (MTLProtectionOptionNone), and the setter does nothing, as the forwarder answered.
 */
static NSUInteger
objectProtectionOptions(__unused id self, __unused SEL _cmd)
{
	return 0;
}

static void
objectSetProtectionOptions(__unused id self, __unused SEL _cmd, __unused NSUInteger options)
{
}

/* a buffer that was not waited for at commit is now, on this thread (never on the completion queue: a handler may call this) */
static void
commandBufferWaitGPU(struct op2_cmd_buf *cb)
{
	enqueueWaitHeld(cb);
	if (cb->ahead && cb->status != MTLCommandBufferStatusCompleted)
		M.wait(gMtl, cb->fence, 2000000000ull);
	if (cb->held)
		return;   /* still waiting for the buffer enqueued before it (2 s at most, enqueueHold) */
	markCompleted(cb);
}

/* waitUntilCompleted: the GPU is done, and the buffer's handlers have returned (commit did both when it waited for every
 * frame). Not from inside a handler: the completion queue is serial, it would wait for itself. At most a second, so that a
 * handler which waits for this thread costs a hitch and not a hang. */
static void
commandBufferWait(id self, __unused SEL _cmd)
{
	void **slot = stateOf(self);
	struct op2_cmd_buf *cb = slot ? (struct op2_cmd_buf *)*slot : NULL;
	if (!cb)
		return;
	commandBufferWaitGPU(cb);
	if (!gNoWait || tFinishing)
		return;
	struct timespec second = { 1, 0 };
	pthread_mutex_lock(&gCbLock);
	if (cb->committed && !cb->handled) {
		uint64_t t0 = mach_absolute_time();
		while (!cb->handled && msSince(t0) < 1000)
			pthread_cond_timedwait_relative_np(&gCbHandled, &gCbLock, &second);
		if (!cb->handled)
			op2_trace("G waitUntilCompleted: the buffer's handlers did not return in 1 s");
	}
	pthread_mutex_unlock(&gCbLock);
}

/* waitUntilScheduled: callers present their drawable themselves after it, so it means "the GPU is done" here. A buffer
 * that runs ahead presents its own drawable: nothing to wait for. */
static void
commandBufferWaitScheduled(id self, __unused SEL _cmd)
{
	void **slot = stateOf(self);
	struct op2_cmd_buf *cb = slot ? (struct op2_cmd_buf *)*slot : NULL;
	if (cb && !cb->ahead)
		commandBufferWaitGPU(cb);
}

/* G5b: a handler runs when the buffer is done, or at once if it already is */
static void
commandBufferAddHandler(id self, __unused SEL _cmd, void (^handler)(id))
{
	if (!handler)
		return;
	void **slot = stateOf(self);
	struct op2_cmd_buf *cb = slot ? (struct op2_cmd_buf *)*slot : NULL;
	BOOL now = !cb;
	if (cb) {
		pthread_mutex_lock(&gCbLock);
		now = cb->finished || (cb->status == MTLCommandBufferStatusCompleted && !cb->ahead && atomic_load(&gQueued) == 0);
		if (!now) {
			if (!cb->handlers)
				cb->handlers = [NSMutableArray array];
			[cb->handlers addObject:[handler copy]];
		}
		pthread_mutex_unlock(&gCbLock);
	}
	if (now)
		handler(self);
}

static void
commandBufferPresentDrawable(id self, __unused SEL _cmd, id drawable)
{
	static uint32_t sLogPresentCount = 0;
	if (++sLogPresentCount <= 3) {
		op2_log(@"presentDrawable: %p (#%u)", drawable, sLogPresentCount);
	}
	void **slot = stateOf(self);
	struct op2_cmd_buf *cb = slot ? (struct op2_cmd_buf *)*slot : NULL;
	if (cb) {
		cb->presentedDrawable = drawable;
	}
}

static void
commandBufferPresentDrawableAtTime(id self, SEL _cmd, id drawable, __unused double presentationTime)
{
	commandBufferPresentDrawable(self, _cmd, drawable);
}

static void
commandBufferPresentDrawableAfterDuration(id self, SEL _cmd, id drawable, __unused double duration)
{
	commandBufferPresentDrawable(self, _cmd, drawable);
}

static id
commandBufferBlitEncoder(__unused id self, __unused SEL _cmd)
{
	return [[gBlitEncoderClass alloc] init];
}

/* the render encoder (G5b) is with the pipelines, after the texture and function code it uses */

/* ---- Blit Command Encoder ---- */
/*
 * 2026-12-09: op2mtl's blit calls (optional symbols, looked up once). Buffer copies and fills on GPU buffers go
 * through op2mtl, which first waits for earlier GPU work on them, so a blit after a dispatch or a pass sees its
 * results (the old memcpy at encode time did not wait). Plain-memory buffers keep the memcpy.
 */
static struct {
	bool (*buffer_copy)(op2mtl_device *, op2mtl_buffer *, size_t, op2mtl_buffer *, size_t, size_t);
	bool (*buffer_fill)(op2mtl_device *, op2mtl_buffer *, size_t, size_t, uint8_t);
	bool (*buffer_to_texture)(op2mtl_device *, op2mtl_buffer *, size_t, size_t, op2mtl_texture *, uint32_t, uint32_t,
	                          uint32_t, uint32_t, uint32_t);
	bool (*texture_to_buffer)(op2mtl_device *, op2mtl_texture *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
	                          op2mtl_buffer *, size_t, size_t);
	bool (*generate_mipmaps)(op2mtl_device *, op2mtl_texture *);
	op2mtl_texture *(*texture_view)(op2mtl_texture *, uint32_t, uint32_t, uint32_t);
	op2mtl_texture *(*texture_new_layers)(op2mtl_device *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
	                                      uint32_t);
	op2mtl_texture *(*view_layers)(op2mtl_texture *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
} BL;

static void
blitLookup(void)
{
	static int looked;
	if (looked || !gMtlHandle)
		return;
	looked = 1;
	BL.buffer_copy = dlsym(gMtlHandle, "op2mtl_buffer_copy");
	BL.buffer_fill = dlsym(gMtlHandle, "op2mtl_buffer_fill");
	BL.buffer_to_texture = dlsym(gMtlHandle, "op2mtl_buffer_to_texture");
	BL.texture_to_buffer = dlsym(gMtlHandle, "op2mtl_texture_to_buffer");
	BL.generate_mipmaps = dlsym(gMtlHandle, "op2mtl_texture_generate_mipmaps");
	BL.texture_view = dlsym(gMtlHandle, "op2mtl_texture_view");
	BL.texture_new_layers = dlsym(gMtlHandle, "op2mtl_texture_new_layers");
	BL.view_layers = dlsym(gMtlHandle, "op2mtl_texture_view_layers");
	op2_log(@"G blits: copy %s, fill %s, buffer<->texture %s, mipmaps %s, views %s, cube/array %s",
	        BL.buffer_copy ? "GPU" : "CPU", BL.buffer_fill ? "GPU" : "CPU",
	        BL.buffer_to_texture && BL.texture_to_buffer ? "yes" : "no", BL.generate_mipmaps ? "yes" : "no",
	        BL.texture_view ? "yes" : "no", BL.texture_new_layers && BL.view_layers ? "yes" : "no");
}

static void
blitCopyBuffer(__unused id self, __unused SEL _cmd, id src, unsigned long srcOff, id dst, unsigned long dstOff, unsigned long size)
{
	struct op2_buffer *bs = bufferOf(src), *bd = bufferOf(dst);
	op2mtl_device *dev = mtl();
	blitLookup();
	gpuDrain();
	if (bs && bd && bs->gpu && bd->gpu && dev && BL.buffer_copy) {
		if (!BL.buffer_copy(dev, bs->gpu, srcOff, bd->gpu, dstOff, size))
			op2_log(@"G blit buffer copy: %s", M.last_error());
		return;
	}
	void *s = bufferContents(src, NULL);
	void *d = bufferContents(dst, NULL);
	if (s && d && size && bs && bd && srcOff + size <= bs->length && dstOff + size <= bd->length) {
		memmove((char *)d + dstOff, (const char *)s + srcOff, size);
	}
}

static void
blitFillBuffer(__unused id self, __unused SEL _cmd, id buf, NSRange range, uint8_t val)
{
	struct op2_buffer *b = bufferOf(buf);
	op2mtl_device *dev = mtl();
	blitLookup();
	gpuDrain();
	if (b && b->gpu && dev && BL.buffer_fill) {
		if (!BL.buffer_fill(dev, b->gpu, range.location, range.length, val))
			op2_log(@"G blit fill: %s", M.last_error());
		return;
	}
	void *d = bufferContents(buf, NULL);
	if (d && range.length && b && range.location + range.length <= b->length) {
		memset((char *)d + range.location, val, range.length);
	}
}

static void
blitEndEncoding(id self, SEL _cmd)
{
	struct objc_super sup = { self, class_getSuperclass(gBlitEncoderClass) };
	if (class_respondsToSelector(class_getSuperclass(gBlitEncoderClass), _cmd)) {
		((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, _cmd);
	}
}

/* ---- Textures ---- */
struct op2_texture {
	id device;
	id descriptor;
	NSUInteger textureType;
	NSUInteger pixelFormat;
	NSUInteger width;
	NSUInteger height;
	NSUInteger usage;
	void *iosurface;
	NSUInteger plane;
	uint64_t uniqueID;
	BOOL isDrawable;
	NSUInteger allocatedSize;
	void *bytes;
	op2mtl_texture *gpu;     /* G5b: the GPU texture; NULL = the CPU copy in `bytes` (or nothing) */
	NSUInteger levels, storageMode;
	uint8_t swz[4];          /* MTLTextureSwizzleChannels it was made with (view or descriptor); all 0: the identity */
	/* newTextureWithBytesNoCopy (CA's layer images): CA's own memory, copied to `gpu` when made and again the
	 * first time the texture is bound after each commit (CA may change the bytes; "no copy" means it can) */
	const void *src;
	NSUInteger srcLen, srcBpr;
	void (^srcDealloc)(void *, NSUInteger);
	uint64_t srcUploaded;    /* gFrameGen of the last copy */
	uint64_t srcSample;      /* compressed source: sourceSample() at the last copy (0: never copied) */
	/* 2026-11-17: Apple's two-plane YCbCr texture formats (500.., what CA asks for video, sampled as RGB by AGX's
	 * own hardware) have no Adreno equivalent: the texture is BGRA on the GPU, filled from the surface's Y and
	 * CbCr planes on the CPU whenever the surface changed (IOSurface seed) and the texture is bound */
	BOOL yuv;
	uint32_t yuvSeed;
	uint8_t *yuvBuf;
	/* 2026-12-09: layers (cube 6, 2D array arrayLength) and, for a view, its parent */
	NSUInteger arrayLength, layerCount;
	id parent;
	NSUInteger parentLevel, parentSlice;
	BOOL fbOnly;             /* the descriptor's framebufferOnly, see textureIsFramebufferOnly */
	uint8_t ssx, ssy;        /* 2026-12-19: a 2x / 4x multisample texture stored at 2x1 / 2x2 its size (0: not) */
};
static volatile uint64_t gFrameGen = 1;   /* bumped by every GPU commit */

/*
 * Frame capture (docs/FABLE-REVIEW.md C2, the userland half): what the GPU drew, without a camera. The last
 * IOSurface-backed colour target a render pass used is the screen; after a commit, at most once every 40 s and only
 * if something was drawn since, it is read back and written at half size to /private/var/tmp/op2cap-<n>.bgra
 * (n = 0..7, round robin; a 16-byte header "OP2C", width, height, commit number, then BGRA rows).
 * tools/op2cap-pull.sh reads them from TWRP and makes PNGs.
 */
static pthread_mutex_t gCapLock = PTHREAD_MUTEX_INITIALIZER;
static op2mtl_texture *gCapTex;
static unsigned gCapW, gCapH, gCapN, gCapCommit;
static uint64_t gCapLast;

static void
captureForget(op2mtl_texture *t)
{
	pthread_mutex_lock(&gCapLock);
	if (gCapTex == t)
		gCapTex = NULL;
	pthread_mutex_unlock(&gCapLock);
}

static void
captureNote(op2mtl_texture *t, unsigned w, unsigned h)
{
	pthread_mutex_lock(&gCapLock);
	gCapTex = t;
	gCapW = w;
	gCapH = h;
	pthread_mutex_unlock(&gCapLock);
}

static void
textureFree(void *state)
{
	struct op2_texture *t = (struct op2_texture *)state;
	if (t) {
		if (t->gpu) {
			captureForget(t->gpu);
			M.texture_free(t->gpu);
		}
		if (t->iosurface) {
			CFRelease(t->iosurface);
		}
		if (t->srcDealloc) {
			t->srcDealloc((void *)t->src, t->srcLen);
		}
		t->srcDealloc = nil;
		if (t->bytes) {
			free(t->bytes);
		}
		free(t->yuvBuf);
		t->device = nil;
		t->descriptor = nil;
		t->parent = nil;
		free(t);
	}
}

static void
textureDealloc(__unsafe_unretained id self, SEL _cmd)
{
	deallocWith(self, _cmd, gTextureClass, textureFree);
}

static struct op2_texture *
textureOf(id self)
{
	void **slot = stateOf(self);
	return slot ? (struct op2_texture *)*slot : NULL;
}

/*
 * iOS 15: CoreAnimation renders into its own offscreen texture and blits the result into the display surface with
 * copyFromTexture:...; this was unimplemented, so the display surfaces stayed black (2026-12-05: 3226 GPU frames,
 * Apple logo kept on screen). GPU copy through op2mtl_texture_copy (resource_copy_region), else read + replace on
 * the CPU.
 */
static bool (*gTexCopy)(op2mtl_texture *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, op2mtl_texture *, uint32_t,
                        uint32_t, uint32_t);

/* the GPU texture of one slice (cube face, array layer): the texture itself for slice 0, else a one-layer view that
 * the caller frees with M.texture_free (*temp set). NULL if there is no such slice. */
static op2mtl_texture *
sliceOf(struct op2_texture *t, NSUInteger slice, bool *temp)
{
	*temp = false;
	if (!t || !t->gpu)
		return NULL;
	if (slice == 0)
		return t->gpu;
	blitLookup();
	if (!BL.view_layers || slice >= MAX(t->layerCount, (NSUInteger)1))
		return NULL;
	op2mtl_texture *v = BL.view_layers(t->gpu, 0, 0, (uint32_t)MAX(t->levels, (NSUInteger)1), (uint32_t)slice, 1, 0);
	if (!v) {
		static unsigned said;
		if (said++ < 6)
			op2_log(@"G slice %lu of a %lu-layer texture: %s", (unsigned long)slice, (unsigned long)t->layerCount,
			        M.last_error());
		return NULL;
	}
	*temp = true;
	return v;
}

static void
blitCopyTexture(__unused id self, __unused SEL _cmd, id src, unsigned long srcSlice, unsigned long srcLevel,
                MTLOrigin srcOrigin, MTLSize size, id dst, unsigned long dstSlice, unsigned long dstLevel,
                MTLOrigin dstOrigin)
{
	struct op2_texture *s0 = textureOf(src), *d0 = textureOf(dst);
	static unsigned sLogged, sFailed;
	bool sTemp = false, dTemp = false;
	op2mtl_texture *sg = sliceOf(s0, srcSlice, &sTemp), *dg = sliceOf(d0, dstSlice, &dTemp);
	struct op2_texture *s = s0, *d = d0;
	if (!s || !d || !sg || !dg || !size.width || !size.height) {
		if (sTemp) M.texture_free(sg);
		if (dTemp) M.texture_free(dg);
		if (sFailed++ < 8)
			op2_log(@"G blit copy skipped: texture not on the GPU (%p %p)", s ? sg : NULL, d ? dg : NULL);
		return;
	}
	static int looked;
	if (!looked) {
		gTexCopy = gMtlHandle ? dlsym(gMtlHandle, "op2mtl_texture_copy") : NULL;
		looked = 1;
	}
	bool ok = false;
	gpuDrain();
	if (gTexCopy)
		ok = gTexCopy(sg, (uint32_t)srcLevel, (uint32_t)srcOrigin.x, (uint32_t)srcOrigin.y, (uint32_t)size.width,
		              (uint32_t)size.height, dg, (uint32_t)dstLevel, (uint32_t)dstOrigin.x, (uint32_t)dstOrigin.y);
	if (!ok) {
		size_t bpr = (size_t)size.width * 8;   /* room for 8-byte pixels */
		void *tmp = malloc(bpr * size.height);
		if (tmp) {
			ok = M.texture_read(sg, (uint32_t)srcLevel, (uint32_t)srcOrigin.x, (uint32_t)srcOrigin.y,
			                    (uint32_t)size.width, (uint32_t)size.height, tmp, bpr) &&
			     M.texture_replace(dg, (uint32_t)dstLevel, (uint32_t)dstOrigin.x, (uint32_t)dstOrigin.y,
			                       (uint32_t)size.width, (uint32_t)size.height, tmp, bpr);
			free(tmp);
		}
	}
	surfaceWritten(dst);
	if (sLogged++ < 6 || !ok)
		op2_log(@"G blit copy %lux%lu fmt %lu -> %lu (%s): %s", (unsigned long)size.width, (unsigned long)size.height,
		        (unsigned long)s->pixelFormat, (unsigned long)d->pixelFormat, gTexCopy ? "GPU" : "CPU",
		        ok ? "ok" : M.last_error());
	if (sTemp) M.texture_free(sg);
	if (dTemp) M.texture_free(dg);
}

static void
blitCopyTextureWhole(id self, SEL _cmd, id src, id dst)
{
	struct op2_texture *s = textureOf(src);
	if (!s)
		return;
	blitCopyTexture(self, _cmd, src, 0, 0, (MTLOrigin){ 0, 0, 0 }, (MTLSize){ s->width, s->height, 1 }, dst, 0, 0,
	                (MTLOrigin){ 0, 0, 0 });
}

/* copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:toTexture:... (2026-12-09; was
 * unimplemented: SystemCheck metal.blit / metal.blit.copy read back zeros). 2D, one slice. */
static void
blitCopyBufferToTexture(__unused id self, __unused SEL _cmd, id buf, unsigned long off, unsigned long bpr,
                        __unused unsigned long bpi, MTLSize size, id tex, unsigned long slice,
                        unsigned long level, MTLOrigin o)
{
	struct op2_buffer *b = bufferOf(buf);
	struct op2_texture *t = textureOf(tex);
	op2mtl_device *dev = mtl();
	static unsigned sLogged;
	blitLookup();
	bool ok = false, temp = false;
	op2mtl_texture *g = sliceOf(t, slice, &temp);
	gpuDrain();
	if (b && g && dev) {
		if (b->gpu && BL.buffer_to_texture)
			ok = BL.buffer_to_texture(dev, b->gpu, off, bpr, g, (uint32_t)level, (uint32_t)o.x, (uint32_t)o.y,
			                          (uint32_t)size.width, (uint32_t)size.height);
		else if (b->bytes && off + bpr * (size.height ? size.height - 1 : 0) < b->length)
			ok = M.texture_replace(g, (uint32_t)level, (uint32_t)o.x, (uint32_t)o.y, (uint32_t)size.width,
			                       (uint32_t)size.height, (const uint8_t *)b->bytes + off, bpr);
	}
	if (temp)
		M.texture_free(g);
	surfaceWritten(tex);
	if (sLogged++ < 6 || !ok)
		op2_log(@"G blit buffer -> texture %lux%lu level %lu fmt %lu: %s", (unsigned long)size.width,
		        (unsigned long)size.height, level, t ? (unsigned long)t->pixelFormat : 0UL,
		        ok ? "ok" : (t && t->gpu ? M.last_error() : "texture not on the GPU"));
}

static void
blitCopyBufferToTextureOptions(id self, SEL _cmd, id buf, unsigned long off, unsigned long bpr, unsigned long bpi,
                               MTLSize size, id tex, unsigned long slice, unsigned long level, MTLOrigin o,
                               __unused unsigned long options)
{
	blitCopyBufferToTexture(self, _cmd, buf, off, bpr, bpi, size, tex, slice, level, o);
}

static void
blitCopyTextureToBuffer(__unused id self, __unused SEL _cmd, id tex, unsigned long slice, unsigned long level,
                        MTLOrigin o, MTLSize size, id buf, unsigned long off, unsigned long bpr,
                        __unused unsigned long bpi)
{
	struct op2_buffer *b = bufferOf(buf);
	struct op2_texture *t = textureOf(tex);
	op2mtl_device *dev = mtl();
	static unsigned sLogged;
	blitLookup();
	bool ok = false, temp = false;
	op2mtl_texture *g = sliceOf(t, slice, &temp);
	gpuDrain();
	if (b && g && dev) {
		if (b->gpu && BL.texture_to_buffer)
			ok = BL.texture_to_buffer(dev, g, (uint32_t)level, (uint32_t)o.x, (uint32_t)o.y, (uint32_t)size.width,
			                          (uint32_t)size.height, b->gpu, off, bpr);
		else if (b->bytes && off + bpr * size.height <= b->length)
			ok = M.texture_read(g, (uint32_t)level, (uint32_t)o.x, (uint32_t)o.y, (uint32_t)size.width,
			                    (uint32_t)size.height, (uint8_t *)b->bytes + off, bpr);
	}
	if (temp)
		M.texture_free(g);
	if (sLogged++ < 6 || !ok)
		op2_log(@"G blit texture -> buffer %lux%lu level %lu fmt %lu: %s", (unsigned long)size.width,
		        (unsigned long)size.height, level, t ? (unsigned long)t->pixelFormat : 0UL,
		        ok ? "ok" : (t && t->gpu ? M.last_error() : "texture not on the GPU"));
}

static void
blitCopyTextureToBufferOptions(id self, SEL _cmd, id tex, unsigned long slice, unsigned long level, MTLOrigin o,
                               MTLSize size, id buf, unsigned long off, unsigned long bpr, unsigned long bpi,
                               __unused unsigned long options)
{
	blitCopyTextureToBuffer(self, _cmd, tex, slice, level, o, size, buf, off, bpr, bpi);
}

/* generateMipmapsForTexture: on the GPU (op2mtl: one linear blit per level) */
static void
blitGenerateMipmaps(__unused id self, __unused SEL _cmd, id tex)
{
	struct op2_texture *t = textureOf(tex);
	op2mtl_device *dev = mtl();
	static unsigned sLogged;
	blitLookup();
	gpuDrain();
	bool ok = t && t->gpu && dev && BL.generate_mipmaps && BL.generate_mipmaps(dev, t->gpu);
	surfaceWritten(tex);
	if (sLogged++ < 6 || !ok)
		op2_log(@"G mipmaps %lux%lu, %lu levels, fmt %lu, type %lu: %s", t ? (unsigned long)t->width : 0UL,
		        t ? (unsigned long)t->height : 0UL, t ? (unsigned long)t->levels : 0UL,
		        t ? (unsigned long)t->pixelFormat : 0UL, t ? (unsigned long)t->textureType : 0UL,
		        ok ? "ok" : (t && t->gpu ? M.last_error() : "texture not on the GPU"));
}

/* the blit encoder's ordering and residency calls: nothing to do here (each blit already waits for its resources) */
static void
blitNoop1(__unused id self, __unused SEL _cmd, __unused id a)
{
}

static void
blitNoop3(__unused id self, __unused SEL _cmd, __unused id a, __unused unsigned long b, __unused unsigned long c)
{
}

static id
textureDevice(id self, __unused SEL _cmd)
{
	struct op2_texture *t = textureOf(self);
	return t ? t->device : nil;
}

static NSUInteger
textureType(id self, __unused SEL _cmd)
{
	struct op2_texture *t = textureOf(self);
	return t ? t->textureType : 2 /* MTLTextureType2D */;
}

static NSUInteger
texturePixelFormat(id self, __unused SEL _cmd)
{
	struct op2_texture *t = textureOf(self);
	return t ? t->pixelFormat : 80 /* MTLPixelFormatBGRA8Unorm */;
}

static NSUInteger
textureWidth(id self, __unused SEL _cmd)
{
	struct op2_texture *t = textureOf(self);
	return t ? t->width : 1080;
}

static NSUInteger
textureHeight(id self, __unused SEL _cmd)
{
	struct op2_texture *t = textureOf(self);
	return t ? t->height : 1920;
}

static NSUInteger
textureDepth(__unused id self, __unused SEL _cmd)
{
	return 1;
}

static NSUInteger
textureMipmapLevelCount(id self, __unused SEL _cmd)
{
	struct op2_texture *t = textureOf(self);
	return t && t->levels ? t->levels : 1;
}

static NSUInteger
textureStorageMode(id self, __unused SEL _cmd)
{
	struct op2_texture *t = textureOf(self);
	return t ? t->storageMode : MTLStorageModeShared;
}

static size_t
bytesPerPixel(NSUInteger fmt)
{
	switch (fmt) {   /* MTLPixelFormat (FABLE-REVIEW A7: A8 and the wide formats used to be counted as 4) */
	case 1: case 10: case 11: case 12: case 13: case 14: return 1;   /* A8, R8 */
	case 20: case 22: case 23: case 24: case 25:                     /* R16 */
	case 30: case 31: case 32: case 33: case 34:                     /* RG8 */
	case 40: case 41: case 42: case 43: return 2;                    /* packed 16-bit */
	case 250: return 2;                                              /* Depth16Unorm */
	case 253: return 1;                                              /* Stencil8 */
	case 103: case 104: case 105: case 110: case 112: case 113: case 114: case 115: return 8;   /* RG32, RGBA16 */
	case 123: case 124: case 125: return 16;                         /* RGBA32 */
	default: return 4;
	}
}

/* a format's block: 1x1 and bytesPerPixel for plain formats; ASTC (MTLPixelFormat 186..200 sRGB, 204..218 LDR,
 * the iOS 12.4 SDK's values) is 16 bytes a block (round g5b-8: CA's wallpaper is ASTC 4x4 LDR) */
static void
formatBlock(NSUInteger fmt, unsigned *bw, unsigned *bh, unsigned *bytes)
{
	static const uint8_t astc[15][2] = { { 4, 4 }, { 5, 4 }, { 5, 5 }, { 6, 5 }, { 6, 6 }, { 0, 0 }, { 8, 5 }, { 8, 6 },
	                                     { 8, 8 }, { 10, 5 }, { 10, 6 }, { 10, 8 }, { 10, 10 }, { 12, 10 }, { 12, 12 } };
	NSUInteger k = fmt >= 204 && fmt <= 218 ? fmt - 204 : fmt >= 186 && fmt <= 200 ? fmt - 186 : 99;
	if (k < 15 && astc[k][0]) {
		*bw = astc[k][0];
		*bh = astc[k][1];
		*bytes = 16;
	} else if (fmt >= 170 && fmt <= 183) {   /* ETC2 and EAC */
		*bw = *bh = 4;
		*bytes = fmt < 174 || fmt >= 180 ? 8 : 16;
	} else {
		*bw = *bh = 1;
		*bytes = (unsigned)bytesPerPixel(fmt);
	}
}

/* replaceRegion:mipmapLevel:withBytes:bytesPerRow: */
static void
textureReplace(id self, __unused SEL _cmd, MTLRegion r, NSUInteger level, const void *bytes, NSUInteger bpr)
{
	struct op2_texture *t = textureOf(self);
	if (!t || !bytes || !r.size.width || !r.size.height)
		return;
	if (t->gpu) {
		/* round fable-20: status-bar layers drew as opaque black boxes: what alpha does CA hand us? The corner and
		 * centre pixel of the first uploads of 4-byte textures */
		static unsigned sTraced;
		if (sTraced < 24 && bytesPerPixel(t->pixelFormat) == 4 && level == 0 && r.size.width >= 8 &&
		    r.size.height >= 8) {
			sTraced++;
			const uint8_t *c0 = (const uint8_t *)bytes;
			const uint8_t *cm = (const uint8_t *)bytes + (r.size.height / 2) * bpr + (r.size.width / 2) * 4;
			op2_trace("R %lux%lu fmt %lu bpr %lu tex %lux%lu: corner %02x%02x%02x%02x centre %02x%02x%02x%02x",
			          (unsigned long)r.size.width, (unsigned long)r.size.height, (unsigned long)t->pixelFormat,
			          (unsigned long)bpr, (unsigned long)t->width, (unsigned long)t->height, c0[0], c0[1], c0[2],
			          c0[3], cm[0], cm[1], cm[2], cm[3]);
		}
		/* 2026-12-08 (greyprobe): Setup's Hello background is a gradient drawn through a 256x1 RGBA16Float lookup
		 * texture and comes out flat grey (0x929292). Which colors does CA upload? 5 texels across the first uploads of
		 * RGBA16Float textures, x1000. */
		static unsigned sTraced8;
		if (sTraced8 < 12 && t->pixelFormat == 115 && level == 0 && r.size.width >= 2) {
			sTraced8++;
			char tx[256];
			size_t o = 0;
			for (unsigned k = 0; k < 5; k++) {
				NSUInteger x = k * (r.size.width - 1) / 4;
				const __fp16 *h = (const __fp16 *)((const uint8_t *)bytes + x * 8);
				o += (size_t)snprintf(tx + o, sizeof(tx) - o, " [%lu] %d,%d,%d,%d", (unsigned long)x,
				                      (int)((float)h[0] * 1000), (int)((float)h[1] * 1000), (int)((float)h[2] * 1000),
				                      (int)((float)h[3] * 1000));
			}
			op2_trace("R16F %lux%lu at %lu,%lu bpr %lu tex %lux%lu:%s", (unsigned long)r.size.width,
			          (unsigned long)r.size.height, (unsigned long)r.origin.x, (unsigned long)r.origin.y,
			          (unsigned long)bpr, (unsigned long)t->width, (unsigned long)t->height, tx);
		}
		gpuDrain();
		if (!M.texture_replace(t->gpu, (uint32_t)level, (uint32_t)r.origin.x, (uint32_t)r.origin.y,
		                       (uint32_t)r.size.width, (uint32_t)r.size.height, bytes, bpr))
			op2_log(@"G replaceRegion: %s", M.last_error());
		return;
	}
	if (!t->bytes || level || r.origin.x >= t->width)
		return;
	size_t px = bytesPerPixel(t->pixelFormat), row = t->width * px;
	size_t n = MIN(r.size.width, t->width - r.origin.x) * px;
	for (NSUInteger y = 0; y < r.size.height && r.origin.y + y < t->height; y++)
		memcpy((uint8_t *)t->bytes + (r.origin.y + y) * row + r.origin.x * px,
		       (const uint8_t *)bytes + y * bpr, n);
}

/* replaceRegion:mipmapLevel:slice:withBytes:bytesPerRow:bytesPerImage: (2D only: slice 0) */
static void
textureReplaceSlice(id self, SEL _cmd, MTLRegion r, NSUInteger level, NSUInteger slice, const void *bytes,
                    NSUInteger bpr, __unused NSUInteger bpi)
{
	if (slice == 0) {
		textureReplace(self, _cmd, r, level, bytes, bpr);
		return;
	}
	bool temp = false;
	op2mtl_texture *g = sliceOf(textureOf(self), slice, &temp);
	gpuDrain();
	if (g && bytes && !M.texture_replace(g, (uint32_t)level, (uint32_t)r.origin.x, (uint32_t)r.origin.y,
	                                     (uint32_t)r.size.width, (uint32_t)r.size.height, bytes, bpr))
		op2_log(@"G replaceRegion slice %lu: %s", (unsigned long)slice, M.last_error());
	if (temp)
		M.texture_free(g);
}

/* getBytes:bytesPerRow:fromRegion:mipmapLevel: */
static void
textureGetBytes(id self, __unused SEL _cmd, void *bytes, NSUInteger bpr, MTLRegion r, NSUInteger level)
{
	struct op2_texture *t = textureOf(self);
	if (!t || !bytes)
		return;
	if (t->gpu) {
		gpuDrain();
		if (!M.texture_read(t->gpu, (uint32_t)level, (uint32_t)r.origin.x, (uint32_t)r.origin.y,
		                    (uint32_t)r.size.width, (uint32_t)r.size.height, bytes, bpr))
			op2_log(@"G getBytes: %s", M.last_error());
		return;
	}
	if (!t->bytes || level || r.origin.x >= t->width)
		return;
	size_t px = bytesPerPixel(t->pixelFormat), row = t->width * px;
	size_t n = MIN(r.size.width, t->width - r.origin.x) * px;
	for (NSUInteger y = 0; y < r.size.height && r.origin.y + y < t->height; y++)
		memcpy((uint8_t *)bytes + y * bpr,
		       (const uint8_t *)t->bytes + (r.origin.y + y) * row + r.origin.x * px, n);
}

/* getBytes:...slice: (one slice: 2D textures) */
static void
textureGetBytesSlice(id self, SEL _cmd, void *bytes, NSUInteger bpr, __unused NSUInteger bpi, MTLRegion r,
                     NSUInteger level, NSUInteger slice)
{
	if (slice) {
		bool temp = false;
		op2mtl_texture *g = sliceOf(textureOf(self), slice, &temp);
		gpuDrain();
		if (g && bytes && !M.texture_read(g, (uint32_t)level, (uint32_t)r.origin.x, (uint32_t)r.origin.y,
		                                  (uint32_t)r.size.width, (uint32_t)r.size.height, bytes, bpr))
			op2_log(@"G getBytes slice %lu: %s", (unsigned long)slice, M.last_error());
		if (temp)
			M.texture_free(g);
		return;
	}
	textureGetBytes(self, _cmd, bytes, bpr, r, level);
}

/*
 * newTextureViewWithPixelFormat:(textureType:levels:slices:) (2026-12-09; returned nil before: SystemCheck
 * metal.view.range). A view of a GPU texture shares its memory from levels.location (op2mtl_texture_view); its
 * width and height are that level's. One slice; a CPU texture has no views.
 */
OP2_RETURNS_RETAINED static id
textureNewViewSwizzled(id self, SEL _cmd, NSUInteger format, NSUInteger type, NSRange levels, NSRange slices,
                       const uint8_t *swizzle);

OP2_RETURNS_RETAINED static id
textureNewView(id self, SEL _cmd, NSUInteger format, NSUInteger type, NSRange levels, NSRange slices)
{
	return textureNewViewSwizzled(self, _cmd, format, type, levels, slices, NULL);
}

/* ...:swizzle: (2026-12-18, SystemCheck metal.swizzle gave nil): MTLTextureSwizzleChannels is four bytes, red green
 * blue alpha, passed by value; op2mtl_texture_view_swizzle composes it into the view's sampler view */
OP2_RETURNS_RETAINED static id
textureNewViewSwizzle(id self, SEL _cmd, NSUInteger format, NSUInteger type, NSRange levels, NSRange slices,
                      MTLTextureSwizzleChannels swizzle)
{
	const uint8_t swz[4] = { (uint8_t)swizzle.red, (uint8_t)swizzle.green, (uint8_t)swizzle.blue,
	                         (uint8_t)swizzle.alpha };
	return textureNewViewSwizzled(self, _cmd, format, type, levels, slices, swz);
}

OP2_RETURNS_RETAINED static id
textureNewViewSwizzled(id self, __unused SEL _cmd, NSUInteger format, NSUInteger type, NSRange levels, NSRange slices,
                       const uint8_t *swizzle)
{
	static op2mtl_texture *(*viewSwizzle)(op2mtl_texture *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
	                                      uint32_t, const uint8_t *);
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		if (gMtlHandle)
			viewSwizzle = dlsym(gMtlHandle, "op2mtl_texture_view_swizzle");
	});
	if (swizzle && swizzle[0] == 2 && swizzle[1] == 3 && swizzle[2] == 4 && swizzle[3] == 5)
		swizzle = NULL;   /* the identity */
	if (swizzle && !viewSwizzle) {
		op2_log(@"G texture view with a swizzle: this op2mtl has no op2mtl_texture_view_swizzle");
		return nil;
	}
	struct op2_texture *s = textureOf(self);
	blitLookup();
	/* 2026-12-09: views of a cube's face (2D), of its six faces (2D array or cube) and of an array's slices */
	uint32_t kind = type == 2 ? 0 : type == 3 ? 1 : type == 5 ? 2 : 9;
	if (!s || !s->gpu || !BL.view_layers || gTextureClass == Nil || kind > 2 || !levels.length || !slices.length ||
	    levels.location + levels.length > MAX(s->levels, (NSUInteger)1) ||
	    slices.location + slices.length > MAX(s->layerCount, (NSUInteger)1)) {
		op2_log(@"G texture view fmt %lu type %lu levels %lu+%lu slices %lu+%lu of %lu: %s", (unsigned long)format,
		        (unsigned long)type, (unsigned long)levels.location, (unsigned long)levels.length,
		        (unsigned long)slices.location, (unsigned long)slices.length, s ? (unsigned long)s->layerCount : 0UL,
		        !s || !s->gpu ? "texture not on the GPU" : "not supported (2D, 2D array or cube views of what is there)");
		return nil;
	}
	op2mtl_texture *g = swizzle
	        ? viewSwizzle(s->gpu, format == s->pixelFormat ? 0 : (uint32_t)format, (uint32_t)levels.location,
	                      (uint32_t)levels.length, (uint32_t)slices.location, (uint32_t)slices.length, kind, swizzle)
	        : BL.view_layers(s->gpu, format == s->pixelFormat ? 0 : (uint32_t)format,
	                         (uint32_t)levels.location, (uint32_t)levels.length, (uint32_t)slices.location,
	                         (uint32_t)slices.length, kind);
	if (!g) {
		op2_log(@"G texture view fmt %lu -> %lu type %lu levels %lu+%lu slices %lu+%lu: %s",
		        (unsigned long)s->pixelFormat, (unsigned long)format, (unsigned long)type, (unsigned long)levels.location,
		        (unsigned long)levels.length, (unsigned long)slices.location, (unsigned long)slices.length,
		        M.last_error());
		return nil;
	}
	id tex = [[gTextureClass alloc] init];
	struct op2_texture *t = calloc(1, sizeof(*t));
	void **slot = stateOf(tex);
	if (!t || !slot) {
		free(t);
		M.texture_free(g);
		return nil;
	}
	static uint64_t gNextViewID = 900000;
	t->device = s->device;
	t->descriptor = s->descriptor;
	t->textureType = type;
	t->pixelFormat = format;
	t->width = MAX((NSUInteger)1, s->width >> levels.location);
	t->height = MAX((NSUInteger)1, s->height >> levels.location);
	t->usage = s->usage;
	t->fbOnly = s->fbOnly;
	t->uniqueID = ++gNextViewID;
	t->levels = levels.length;
	t->storageMode = s->storageMode;
	t->layerCount = slices.length;
	t->arrayLength = type == 3 ? slices.length : 1;
	t->parent = self;
	t->parentLevel = levels.location;
	t->parentSlice = slices.location;
	t->gpu = g;
	if (swizzle)
		memcpy(t->swz, swizzle, 4);
	*slot = t;
	return tex;
}

/* -swizzle (2026-12-18, SystemCheck metal.swizzle: every texture said 0 0 0 0) */
static MTLTextureSwizzleChannels
textureSwizzle(id self, __unused SEL _cmd)
{
	struct op2_texture *t = textureOf(self);
	if (!t || !(t->swz[0] | t->swz[1] | t->swz[2] | t->swz[3]))
		return MTLTextureSwizzleChannelsDefault;
	return MTLTextureSwizzleChannelsMake(t->swz[0], t->swz[1], t->swz[2], t->swz[3]);
}

OP2_RETURNS_RETAINED static id
textureNewViewFormat(id self, SEL _cmd, NSUInteger format)
{
	struct op2_texture *s = textureOf(self);
	return textureNewView(self, _cmd, format, s ? s->textureType : 2, NSMakeRange(0, s ? MAX(s->levels, 1UL) : 1),
	                      NSMakeRange(0, s ? MAX(s->layerCount, 1UL) : 1));
}

static NSUInteger
textureSampleCount(id self, __unused SEL _cmd)
{
	struct op2_texture *t = textureOf(self);
	if (t && t->textureType == 4 && [t->descriptor respondsToSelector:@selector(sampleCount)])
		return [(MTLTextureDescriptor *)t->descriptor sampleCount];
	return 1;
}

static NSUInteger
textureArrayLength(id self, __unused SEL _cmd)
{
	struct op2_texture *t = textureOf(self);
	return t && t->textureType == 3 && t->arrayLength ? t->arrayLength : 1;
}

static id
textureParent(id self, __unused SEL _cmd)
{
	struct op2_texture *t = textureOf(self);
	return t ? t->parent : nil;
}

static NSUInteger
textureParentLevel(id self, __unused SEL _cmd)
{
	struct op2_texture *t = textureOf(self);
	return t ? t->parentLevel : 0;
}

static NSUInteger
textureParentSlice(id self, __unused SEL _cmd)
{
	struct op2_texture *t = textureOf(self);
	return t ? t->parentSlice : 0;
}

/*
 * isFramebufferOnly (2026-12-14). Not answered before, so 0 from the forwarder. Jet (SpriteKit's renderer) asks it to
 * tell the screen from an offscreen texture and turns its viewport upside down for the latter: Flappy Bird was drawn
 * upside down, with the touches the right way up. CAMetalLayer sets it on the descriptor of its drawables (private
 * property of MTLTextureDescriptorInternal) when the layer's framebufferOnly is on, which is the default.
 */
static BOOL
descriptorFramebufferOnly(id d)
{
	static const char *const names[] = { "framebufferOnly", "isFramebufferOnly" };
	for (unsigned i = 0; d && i < 2; i++) {
		SEL sel = sel_registerName(names[i]);
		if ([d respondsToSelector:sel])
			return ((BOOL (*)(id, SEL))objc_msgSend)(d, sel);
	}
	return NO;
}

static BOOL
textureIsFramebufferOnly(id self, __unused SEL _cmd)
{
	struct op2_texture *t = textureOf(self);
	return t ? t->fbOnly : NO;
}

static NSUInteger
textureUsage(id self, __unused SEL _cmd)
{
	struct op2_texture *t = textureOf(self);
	return t ? t->usage : (0x01 | 0x04);
}

static void *
textureIOSurface(id self, __unused SEL _cmd)
{
	struct op2_texture *t = textureOf(self);
	return t ? t->iosurface : NULL;
}

static NSUInteger
textureIOSurfacePlane(id self, __unused SEL _cmd)
{
	struct op2_texture *t = textureOf(self);
	return t ? t->plane : 0;
}

static BOOL
textureIsDrawable(id self, __unused SEL _cmd)
{
	struct op2_texture *t = textureOf(self);
	return t ? t->isDrawable : NO;
}

static BOOL
textureIsCompressed(__unused id self, __unused SEL _cmd)
{
	return NO;
}

static NSInteger
textureCompressionFeedback(__unused id self, __unused SEL _cmd)
{
	return 0;
}

static uint64_t
textureUniqueID(id self, __unused SEL _cmd)
{
	struct op2_texture *t = textureOf(self);
	return t ? t->uniqueID : 1001ULL;
}

static NSUInteger
textureAllocatedSize(id self, __unused SEL _cmd)
{
	struct op2_texture *t = textureOf(self);
	return t ? t->allocatedSize : (1080 * 1920 * 4);
}

static uint64_t
textureGPUAddress(__unused id self, __unused SEL _cmd)
{
	return 0;
}

static unsigned int
textureSwizzleKey(__unused id self, __unused SEL _cmd)
{
	return 0;
}

static NSUInteger
textureNumFaces(__unused id self, __unused SEL _cmd)
{
	return 1;
}

static NSUInteger
textureRotation(__unused id self, __unused SEL _cmd)
{
	return 0;
}

OP2_RETURNS_RETAINED static id deviceNewTexture(id self, SEL _cmd, id descriptor);

OP2_RETURNS_RETAINED static id
deviceNewTextureIOSurface(id self, SEL _cmd, id descriptor, void *surface, NSUInteger plane)
{
	op2_log(@"newTextureWithDescriptor:iosurface:%p plane:%lu called", surface, (unsigned long)plane);
	if (!surface) {
		/* SpringBoard asks for 162x162 and 2592x2592 render targets this way (round g5b-2): with no surface
		 * it is an ordinary texture, so make one (on the GPU) instead of a stub that cannot be drawn into */
		op2_trace("G newTextureWithDescriptor:iosurface: NULL surface, %lux%lu fmt %lu usage %lx: a plain texture",
		          (unsigned long)[descriptor width], (unsigned long)[descriptor height],
		          (unsigned long)[descriptor pixelFormat], (unsigned long)[descriptor usage]);
		return deviceNewTexture(self, _cmd, descriptor);
	}
	if (gTextureClass == Nil) {
		return nil;
	}
	id tex = [[gTextureClass alloc] init];
	struct op2_texture *t = calloc(1, sizeof(*t));
	void **slot = stateOf(tex);
	if (!t || !slot) {
		free(t);
		return nil;
	}
	static uint64_t gNextTexID = 1000;
	t->device = self;
	t->descriptor = descriptor;
	t->textureType = [descriptor respondsToSelector:@selector(textureType)] ? [descriptor textureType] : 2;
	t->pixelFormat = [descriptor respondsToSelector:@selector(pixelFormat)] ? [descriptor pixelFormat] : 80;
	t->width = [descriptor respondsToSelector:@selector(width)] ? [descriptor width] : 1080;
	t->height = [descriptor respondsToSelector:@selector(height)] ? [descriptor height] : 1920;
	t->usage = [descriptor respondsToSelector:@selector(usage)] ? [descriptor usage] : (0x01 | 0x04);
	t->iosurface = surface ? (void *)CFRetain(surface) : NULL;   /* the texture keeps its surface alive */
	t->plane = plane;
	t->fbOnly = descriptorFramebufferOnly(descriptor);
	t->uniqueID = ++gNextTexID;
	t->isDrawable = YES;
	t->allocatedSize = t->width * t->height * 4;
	t->levels = 1;
	*slot = t;
	/* G5b: the kernel imports the surface's own pages (kOP2Surface), so GPU draws land in it directly */
	op2mtl_device *dev = mtl();
	if (dev && surface) {
		IOSurfaceRef s = (IOSurfaceRef)surface;
		size_t planes = IOSurfaceGetPlaneCount(s);
		busyBegin("texture_from_iosurface");
		if (planes == 2 && t->pixelFormat >= 500 && t->pixelFormat < 600) {
			t->gpu = M.texture_new(dev, 80 /* BGRA8Unorm */, (uint32_t)t->width, (uint32_t)t->height, 1, 1);
			t->yuv = t->gpu != NULL;
			t->yuvSeed = 0xffffffffu;
			op2_log(@"G iosurface %u: YCbCr texture fmt %lu %lux%lu emulated as BGRA (%s)", IOSurfaceGetID(s),
			        (unsigned long)t->pixelFormat, (unsigned long)t->width, (unsigned long)t->height,
			        t->gpu ? "ok" : M.last_error());
		} else if (planes == 0 && plane == 0) {
			t->gpu = M.texture_from_iosurface(dev, IOSurfaceGetID(s), (uint32_t)t->pixelFormat, (uint32_t)t->width,
			                                  (uint32_t)t->height, (uint32_t)IOSurfaceGetBytesPerRow(s));
		} else if (plane < planes) {
			/* 2026-11-17: multi-plane surfaces (video, 420v/420f: R8 luma + RG8 chroma). Each plane is its own
			 * texture at the plane's offset and stride; before, only plane 0 existed (with the whole surface's
			 * stride), so CA's YCbCr shader had no chroma: video showed black. */
			static op2mtl_texture *(*fromPlane)(op2mtl_device *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
			                                     uint32_t);
			static int looked;
			if (!looked) {
				/* op2mtl is opened RTLD_LOCAL: RTLD_DEFAULT never found it (2026-12-18, SystemCheck metal.cvtexture: every
				 * chroma plane was left off the GPU) */
				fromPlane = gMtlHandle ? dlsym(gMtlHandle, "op2mtl_texture_from_iosurface_plane") : NULL;
				looked = 1;
			}
			uint32_t off = (uint32_t)((uintptr_t)IOSurfaceGetBaseAddressOfPlane(s, plane) -
			                          (uintptr_t)IOSurfaceGetBaseAddress(s));
			uint32_t stride = (uint32_t)IOSurfaceGetBytesPerRowOfPlane(s, plane);
			if (fromPlane)
				t->gpu = fromPlane(dev, IOSurfaceGetID(s), (uint32_t)t->pixelFormat, (uint32_t)t->width,
				                   (uint32_t)t->height, stride, off);
			else if (plane == 0)
				t->gpu = M.texture_from_iosurface(dev, IOSurfaceGetID(s), (uint32_t)t->pixelFormat,
				                                  (uint32_t)t->width, (uint32_t)t->height, stride);
			static unsigned sLogged;
			if (sLogged++ < 12)
				op2_log(@"G iosurface %u plane %lu/%zu fmt %lu %lux%lu offset %u stride %u -> %s", IOSurfaceGetID(s),
				        (unsigned long)plane, planes, (unsigned long)t->pixelFormat, (unsigned long)t->width,
				        (unsigned long)t->height, off, stride, t->gpu ? "GPU" : M.last_error());
		}
		busyEnd();
		if (!t->gpu)
			op2_log(@"G iosurface texture not on the GPU: %s", M.last_error());
	}
	op2_log(@"Created IOSurface texture %p (%lux%lu, fmt %lu, id %llu%s)",
	        tex, (unsigned long)t->width, (unsigned long)t->height, (unsigned long)t->pixelFormat, (unsigned long long)t->uniqueID,
	        t->fbOnly ? ", framebuffer only" : "");
	return tex;
}

OP2_RETURNS_RETAINED static id
deviceNewTexture(id self, __unused SEL _cmd, id descriptor)
{
	if (gTextureClass == Nil) {
		return nil;
	}
	id tex = [[gTextureClass alloc] init];
	struct op2_texture *t = calloc(1, sizeof(*t));
	void **slot = stateOf(tex);
	if (!t || !slot) {
		free(t);
		return nil;
	}
	static uint64_t gNextTexID = 2000;
	t->device = self;
	t->descriptor = descriptor;
	t->textureType = [descriptor respondsToSelector:@selector(textureType)] ? [descriptor textureType] : 2;
	t->pixelFormat = [descriptor respondsToSelector:@selector(pixelFormat)] ? [descriptor pixelFormat] : 80;
	t->width = [descriptor respondsToSelector:@selector(width)] ? [descriptor width] : 1080;
	t->height = [descriptor respondsToSelector:@selector(height)] ? [descriptor height] : 1920;
	t->usage = [descriptor respondsToSelector:@selector(usage)] ? [descriptor usage] : (0x01 | 0x04);
	t->iosurface = NULL;
	t->plane = 0;
	t->fbOnly = descriptorFramebufferOnly(descriptor);
	t->uniqueID = ++gNextTexID;
	t->isDrawable = NO;
	t->allocatedSize = t->width * t->height * 4;
	t->levels = [descriptor respondsToSelector:@selector(mipmapLevelCount)] ? [descriptor mipmapLevelCount] : 1;
	t->storageMode = [descriptor respondsToSelector:@selector(storageMode)] ? [descriptor storageMode] : 0;
	*slot = t;
	t->arrayLength = [descriptor respondsToSelector:@selector(arrayLength)] ? [descriptor arrayLength] : 1;
	if (!t->arrayLength)
		t->arrayLength = 1;
	t->layerCount = t->textureType == 5 ? 6 : t->textureType == 3 ? t->arrayLength : 1;
	/* G5b: 2D textures on the GPU; 2026-12-09 also 2D arrays (3) and cubes (5); anything else keeps the CPU copy */
	op2mtl_device *dev = mtl();
	blitLookup();
	if (dev && (t->textureType == 2 /* MTLTextureType2D */ || t->textureType == 4 /* 2DMultisample */)) {
		/* 2026-12-19: multisampling as supersampling (op2mtl's ssaa_scale): the samples are pixels of a texture 2x1 / 2x2
		 * the size, averaged at the resolve (before, one sample: edges stayed jagged; SystemCheck metal.msaa) */
		NSUInteger n = t->textureType == 4 && [descriptor respondsToSelector:@selector(sampleCount)] ? [(MTLTextureDescriptor *)descriptor sampleCount] : 1;
		if ((n == 2 || n == 4) && resolveLookup()) {
			t->ssx = 2;
			t->ssy = n == 4 ? 2 : 1;
		}
		NSUInteger gw = t->width * MAX(t->ssx, 1), gh = t->height * MAX(t->ssy, 1);
		t->gpu = M.texture_new(dev, (uint32_t)t->pixelFormat, (uint32_t)gw, (uint32_t)gh,
		                       (uint32_t)t->levels, (uint32_t)t->usage);
		if (t->ssx) {
			static unsigned said;
			if (said++ < 6 || !t->gpu)
				op2_log(@"G texture %lux multisample %lux%lu fmt %lu sm %lu: stored at %lux%lu%s", (unsigned long)n,
				        (unsigned long)t->width, (unsigned long)t->height, (unsigned long)t->pixelFormat,
				        (unsigned long)t->storageMode, (unsigned long)gw, (unsigned long)gh, t->gpu ? "" : " -- failed");
			if (!t->gpu) {   /* too big: one sample, as before */
				t->ssx = t->ssy = 0;
				t->gpu = M.texture_new(dev, (uint32_t)t->pixelFormat, (uint32_t)t->width, (uint32_t)t->height,
				                       (uint32_t)t->levels, (uint32_t)t->usage);
			}
		}
		if (!t->gpu)
			op2_log(@"G texture not on the GPU: %s", M.last_error());
	} else if (dev && (t->textureType == 3 || t->textureType == 5) && BL.texture_new_layers) {
		t->gpu = BL.texture_new_layers(dev, (uint32_t)t->pixelFormat, (uint32_t)t->width, (uint32_t)t->height,
		                               (uint32_t)t->levels, (uint32_t)t->usage, t->textureType == 5 ? 2 : 1,
		                               (uint32_t)t->layerCount);
		static unsigned said;
		if (said++ < 6 || !t->gpu)
			op2_log(@"G texture %s %lux%lu, %lu layers, %lu levels, fmt %lu: %s",
			        t->textureType == 5 ? "cube" : "2D array", (unsigned long)t->width, (unsigned long)t->height,
			        (unsigned long)t->layerCount, (unsigned long)t->levels, (unsigned long)t->pixelFormat,
			        t->gpu ? "on the GPU" : M.last_error());
	} else if (dev) {
		op2_log(@"G texture type %lu not on the GPU", (unsigned long)t->textureType);
	}
	/* MTLTextureDescriptor.swizzle (2026-12-18, SystemCheck metal.swizzle: an R8 texture made red-red-red-one sampled as
	 * plain red): a 2D texture's GPU texture becomes a swizzled view of itself, which keeps the memory alive on its own.
	 * Sampling only, as Metal's: a pass or a kernel writes the channels as they are. */
	if (t->gpu && t->textureType == 2 && [descriptor respondsToSelector:@selector(swizzle)]) {
		MTLTextureSwizzleChannels sw = [descriptor swizzle];
		const uint8_t swz[4] = { (uint8_t)sw.red, (uint8_t)sw.green, (uint8_t)sw.blue, (uint8_t)sw.alpha };
		static op2mtl_texture *(*viewSwizzle)(op2mtl_texture *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
		                                      uint32_t, const uint8_t *);
		static dispatch_once_t once;
		dispatch_once(&once, ^{
			if (gMtlHandle)
				viewSwizzle = dlsym(gMtlHandle, "op2mtl_texture_view_swizzle");
		});
		if (!(swz[0] == 2 && swz[1] == 3 && swz[2] == 4 && swz[3] == 5) && viewSwizzle) {
			op2mtl_texture *v = viewSwizzle(t->gpu, 0, 0, (uint32_t)MAX(t->levels, (NSUInteger)1), 0, 1, 0, swz);
			if (v) {
				M.texture_free(t->gpu);
				t->gpu = v;
				memcpy(t->swz, swz, 4);
			} else {
				op2_log(@"G texture with a swizzle: %s (left unswizzled)", M.last_error());
			}
		}
	}
	if (!t->gpu)
		t->bytes = calloc(1, t->allocatedSize);
	return tex;
}

/* 256 words spread over a source's memory, hashed (never 0) */
static uint64_t
sourceSample(const void *src, NSUInteger len)
{
	uint64_t h = 14695981039346656037ull;
	NSUInteger step = (len / 256) & ~(NSUInteger)7;
	if (step < 8)
		step = 8;
	for (NSUInteger at = 0; at + 8 <= len; at += step) {
		uint64_t w;
		memcpy(&w, (const uint8_t *)src + at, 8);
		h = (h ^ w) * 1099511628211ull;
	}
	return h ? h : 1;
}

/*
 * Copy a bytes-no-copy texture's memory to its GPU texture. A compressed source (2026-12-13) is an image file, CA
 * draws nothing into it: the wallpaper (2304x2304 ASTC, 5.3 MB) was copied again after every commit, 18 % of the
 * render thread's time on the home screen. It is copied again only when a sample of its words changed.
 */
static void
textureUploadSource(struct op2_texture *t)
{
	if (!t->gpu || !t->src)
		return;
	unsigned bw, bh, bb;
	formatBlock(t->pixelFormat, &bw, &bh, &bb);
	uint64_t sample = bw > 1 ? sourceSample(t->src, t->srcLen) : 0;
	if (sample && sample == t->srcSample) {
		t->srcUploaded = gFrameGen;
		return;
	}
	gpuDrain();
	if (!M.texture_replace(t->gpu, 0, 0, 0, (uint32_t)t->width, (uint32_t)t->height, t->src, t->srcBpr))
		op2_log(@"G bytes texture upload: %s", M.last_error());
	else
		t->srcSample = sample;
	t->srcUploaded = gFrameGen;
}

/*
 * newTextureWithBytesNoCopy:length:descriptor:deallocator: (round g5b-7: backboardd's layer images come this
 * way; returning nil left everything textured black). The GPU cannot sample CA's memory in place, so this is a GPU
 * texture plus that memory, copied as textureUploadSource says. Rows: length / height (the selector has no
 * bytesPerRow), at least width * bytes per pixel.
 */
OP2_RETURNS_RETAINED static id
deviceNewTextureBytesNoCopy(id self, SEL _cmd, void *bytes, NSUInteger length, id descriptor,
                            void (^deallocator)(void *, NSUInteger))
{
	id tex = deviceNewTexture(self, _cmd, descriptor);
	struct op2_texture *t = tex ? textureOf(tex) : NULL;
	if (!t) {
		if (deallocator)
			deallocator(bytes, length);
		return tex;
	}
	unsigned bw, bh, bb;
	formatBlock(t->pixelFormat, &bw, &bh, &bb);
	NSUInteger rows = (t->height + bh - 1) / bh, minBpr = (t->width + bw - 1) / bw * bb;
	/* packed rows when the length is that plus less than a row of padding (round g5b-9: CA's ASTC wallpaper is
	 * 648 rows of 10368 bytes in 6721536, and length / rows = 10372 sheared every row); otherwise the length's
	 * own row size */
	NSUInteger bpr = rows ? length / rows : 0;
	if (bpr < minBpr || (minBpr * rows <= length && length - minBpr * rows < minBpr))
		bpr = minBpr;
	t->src = bytes;
	t->srcLen = length;
	t->srcBpr = bpr;
	t->srcDealloc = [deallocator copy];
	if (t->gpu && bytes && (uint64_t)bpr * rows <= length) {
		textureUploadSource(t);
	} else if (t->bytes && bytes) {
		memcpy(t->bytes, bytes, MIN(length, t->allocatedSize));   /* CPU stub: a snapshot */
		t->src = NULL;
	} else {
		t->src = NULL;
	}
	op2_trace("T bytes texture %lux%lu fmt %lu len %lu bpr %lu %s", (unsigned long)t->width,
	          (unsigned long)t->height, (unsigned long)t->pixelFormat, (unsigned long)length, (unsigned long)bpr,
	          t->gpu ? "gpu" : "cpu");
	return tex;
}

/* ---- Render Pipeline State (made with the encoder, G5b) ---- */
static NSUInteger
pipelineMaxTotalThreads(__unused id self, __unused SEL _cmd)
{
	return 1024;
}

static BOOL
pipelineThreadgroupMatchesTile(__unused id self, __unused SEL _cmd)
{
	return YES;
}

static NSUInteger
pipelineImageblockSampleLength(__unused id self, __unused SEL _cmd)
{
	return 0;
}

/* ---- Libraries & Functions ---- */
struct op2_library {
	NSData *data;
	struct op2_metallib info;
	struct op2_metallib_function *functions;
	NSArray *names;
	NSString *label;
	op2mtl_library *gpu;   /* G5b: made on first pipeline; gpuTried so a failure is not retried */
	BOOL gpuTried;
};

struct op2_function {
	id library;
	struct op2_metallib_function f;
	NSString *name;
	NSString *label;
	struct op2mtl_constant fc[OP2MTL_MAX_FC];   /* its MTLFunctionConstantValues, by index */
	unsigned nfc;
};

static void
libraryFree(void *state)
{
	struct op2_library *lib = (struct op2_library *)state;
	if (lib->gpu)
		M.library_free(lib->gpu);
	free(lib->functions);
	lib->data = nil;
	lib->names = nil;
	lib->label = nil;
	free(lib);
}

static void
libraryDealloc(__unsafe_unretained id self, SEL _cmd)
{
	deallocWith(self, _cmd, gLibraryClass, libraryFree);
}

static struct op2_library *
libraryOf(id self)
{
	void **slot = stateOf(self);
	return slot != NULL ? (struct op2_library *)*slot : NULL;
}

static id
libraryFunctionNames(id self, __unused SEL _cmd)
{
	struct op2_library *lib = libraryOf(self);
	return lib != NULL ? lib->names : [NSArray array];
}

OP2_RETURNS_RETAINED static id
libraryNewFunction(id self, __unused SEL _cmd, NSString *name)
{
	struct op2_library *lib = libraryOf(self);
	if (lib == NULL || gFunctionClass == Nil) {
		return nil;
	}
	const char *needle = [name UTF8String];
	size_t nlen = strlen(needle);

	for (uint32_t i = 0; i < lib->info.count; i++) {
		if (lib->functions[i].name_length == nlen &&
		    strncmp(lib->functions[i].name, needle, nlen) == 0) {
			id fn = [[gFunctionClass alloc] init];
			struct op2_function *f = calloc(1, sizeof(*f));
			void **slot = stateOf(fn);
			if (f && slot) {
				f->library = self;
				f->f = lib->functions[i];
				f->name = [name copy];
				*slot = f;
				return fn;
			}
			free(f);
			return nil;
		}
	}
	op2_log(@"G newFunction %@: not in library %@", name, lib->label);
	return nil;
}

/* one line (<= 127 chars) to the kernel log, as 16 scalars of 8 bytes */
static void
kernelLog(const char *line)
{
	static io_connect_t conn;
	if (!conn) {
		io_service_t s = IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching("OP2GPU"));
		if (!s) return;
		IOServiceOpen(s, mach_task_self(), 0, &conn);
		IOObjectRelease(s);
		if (!conn) return;
	}
	uint64_t w[16] = {0};
	size_t n = strlen(line);
	if (n > 127) n = 127;
	memcpy(w, line, n);
	IOConnectCallScalarMethod(conn, 0x7c, w, 16, NULL, NULL);
}

/*
 * Function constants (G5b): the setters of MTLFunctionConstantValues are hooked to keep each value on the
 * object (an associated NSMutableData of op2mtl_constant), and a function made with them copies them.
 * Values set by name cannot be matched to an index here: they are logged.
 */
static char kFCKey;
static IMP gFCSetIndex, gFCSetRange, gFCSetName, gFCCopy, gFCReset;
static struct op2_function *functionOf(id self);

static unsigned
fcSize(NSUInteger t)
{
	if (t >= 3 && t <= 6) return 4 * (unsigned)(t - 2);           /* float..float4 */
	if (t >= 16 && t <= 19) return 2 * (unsigned)(t - 15);        /* half..half4 */
	if (t >= 29 && t <= 36) return 4 * (unsigned)((t - 29) % 4 + 1);   /* int/uint vectors */
	if (t >= 37 && t <= 44) return 2 * (unsigned)((t - 37) % 4 + 1);   /* short/ushort */
	if (t >= 45 && t <= 56) return (unsigned)((t - 45) % 4 + 1);       /* char/uchar/bool */
	return 4;
}

static void
fcStore(id obj, const void *v, NSUInteger type, NSUInteger index, const char *name)
{
	if (!obj || !v)
		return;
	NSMutableData *d = objc_getAssociatedObject(obj, &kFCKey);
	if (!d) {
		d = [NSMutableData data];
		objc_setAssociatedObject(obj, &kFCKey, d, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	struct op2mtl_constant c;
	memset(&c, 0, sizeof c);
	c.index = (uint32_t)index;
	if (name)
		strlcpy(c.name, name, sizeof c.name);
	unsigned sz = fcSize(type);
	if (sz > sizeof c.bits) {
		op2_log(@"G function constant %lu: type %lu is %u bytes, only 8 kept", (unsigned long)index,
		        (unsigned long)type, sz);
		sz = sizeof c.bits;
	}
	memcpy(&c.bits, v, sz);
	struct op2mtl_constant *a = d.mutableBytes;
	NSUInteger n = d.length / sizeof c;
	for (NSUInteger i = 0; i < n; i++)
		if (name ? (a[i].index == OP2MTL_FC_BY_NAME && !strcmp(a[i].name, c.name)) : a[i].index == c.index) {
			a[i] = c;
			return;
		}
	[d appendBytes:&c length:sizeof c];
}

static void
fcSetIndex(id self, SEL cmd, const void *v, NSUInteger type, NSUInteger index)
{
	fcStore(self, v, type, index, NULL);
	((void (*)(id, SEL, const void *, NSUInteger, NSUInteger))gFCSetIndex)(self, cmd, v, type, index);
}

static void
fcSetRange(id self, SEL cmd, const void *v, NSUInteger type, NSRange r)
{
	unsigned sz = fcSize(type);
	for (NSUInteger i = 0; v && i < r.length; i++)
		fcStore(self, (const uint8_t *)v + i * sz, type, r.location + i, NULL);
	((void (*)(id, SEL, const void *, NSUInteger, NSRange))gFCSetRange)(self, cmd, v, type, r);
}

static void
fcSetName(id self, SEL cmd, const void *v, NSUInteger type, NSString *name)
{
	/* passed by name; op2mtl looks the index up in each function's air.function_constants */
	fcStore(self, v, type, OP2MTL_FC_BY_NAME, [name UTF8String]);
	op2_log(@"G function constant set by name %@ (passed by name)", name);
	((void (*)(id, SEL, const void *, NSUInteger, NSString *))gFCSetName)(self, cmd, v, type, name);
}

/*
 * 2026-12-17: a copy keeps the values. Every MPS function arrived with "constants yes (0 kept)": MPS keeps its
 * MTLFunctionConstantValues as dictionary keys (-hash, -isEqual:, setObject:forKey:), a dictionary copies its keys,
 * and the copy had none of what fcStore recorded on the original. mps.histogram's kernel was then translated with
 * MPSImageLinkingEnabled unknown, kept its absent `buffers` argument and was refused; MPS asserted and SystemCheck
 * went down.
 */
static id
fcCopy(id self, SEL cmd, NSZone *zone)
{
	id copy = ((id (*)(id, SEL, NSZone *))gFCCopy)(self, cmd, zone);
	NSData *d = objc_getAssociatedObject(self, &kFCKey);
	if (copy && copy != self && d)
		objc_setAssociatedObject(copy, &kFCKey, [d mutableCopy], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	return copy;
}

static void
fcReset(id self, SEL cmd)
{
	objc_setAssociatedObject(self, &kFCKey, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	((void (*)(id, SEL))gFCReset)(self, cmd);
}

static void
installFCHooks(void)
{
	Class c = objc_getClass("MTLFunctionConstantValues");
	if (!c)
		return;
	/* +alloc may hand out a private subclass that overrides the setters: hook the class of a real one */
	id probe = [[c alloc] init];
	Class k = probe ? [probe class] : c;
	gFCSetIndex = class_replaceMethod(k, sel_registerName("setConstantValue:type:atIndex:"), (IMP)fcSetIndex, "v@:^vQQ");
	gFCSetRange = class_replaceMethod(k, sel_registerName("setConstantValues:type:withRange:"), (IMP)fcSetRange,
	                                  "v@:^vQ{_NSRange=QQ}");
	gFCSetName = class_replaceMethod(k, sel_registerName("setConstantValue:type:withName:"), (IMP)fcSetName, "v@:^vQ@");
	/* (the inherited implementation when the class has none of its own: class_replaceMethod then returns NULL) */
	SEL sc = sel_registerName("copyWithZone:"), sr = sel_registerName("reset");
	IMP ic = class_getInstanceMethod(k, sc) ? class_getMethodImplementation(k, sc) : NULL;
	IMP ir = class_getInstanceMethod(k, sr) ? class_getMethodImplementation(k, sr) : NULL;
	if (ic)
		gFCCopy = class_replaceMethod(k, sc, (IMP)fcCopy, "@@:^v") ?: ic;
	if (ir)
		gFCReset = class_replaceMethod(k, sr, (IMP)fcReset, "v@:") ?: ir;
	if (!gFCCopy || !gFCReset)
		op2_log(@"G function constant hooks: copy %d reset %d", gFCCopy != NULL, gFCReset != NULL);
	if (!gFCSetIndex || !gFCSetRange || !gFCSetName)
		op2_log(@"G function constant hooks: index %d range %d name %d", gFCSetIndex != NULL,
		        gFCSetRange != NULL, gFCSetName != NULL);
}

OP2_RETURNS_RETAINED static id
libraryNewFunctionConstants(id self, SEL _cmd, NSString *name, id constants, __unused NSError **error)
{
	id fn = libraryNewFunction(self, _cmd, name);
	struct op2_function *f = fn ? functionOf(fn) : NULL;
	NSData *d = constants ? objc_getAssociatedObject(constants, &kFCKey) : nil;
	if (f && d) {
		NSUInteger n = MIN(d.length / sizeof(struct op2mtl_constant), (NSUInteger)OP2MTL_MAX_FC);
		memcpy(f->fc, d.bytes, n * sizeof(struct op2mtl_constant));
		f->nfc = (unsigned)n;
	}
	/* (the values themselves, short: index=value, or n:value for one set by name) */
	char vals[96] = "";
	for (unsigned i = 0; f && i < f->nfc && strlen(vals) < sizeof vals - 24; i++) {
		size_t l = strlen(vals);
		if (f->fc[i].index == OP2MTL_FC_BY_NAME)
			snprintf(vals + l, sizeof vals - l, " n:%llx", (unsigned long long)f->fc[i].bits);
		else
			snprintf(vals + l, sizeof vals - l, " %u=%llx", f->fc[i].index, (unsigned long long)f->fc[i].bits);
	}
	op2_log(@"newFunction %@ constants %s (%u kept)%s", name, constants ? "yes" : "no", f ? f->nfc : 0, vals);
	return fn;
}

/* -[MTLFunction newSpecializedFunctionWithDescriptor:destinationArchive:functionCache:error:] and
 * -[MTLLibrary newFunctionWithDescriptor:error:] (2026-12-09: CoreImage / MPS; our function had neither, returned
 * nil with no error and Metal aborted, SystemCheck SIGABRT): the descriptor's name (else this function's) with its
 * constant values, as newFunctionWithName:constantValues:error: */
static struct op2_function *functionOf(id self);

static NSError *
noFunctionError(NSString *name)
{
	return [NSError errorWithDomain:@"MTLLibraryErrorDomain" code:5 /* MTLLibraryErrorFunctionNotFound */ userInfo:@{
		NSLocalizedDescriptionKey: [NSString stringWithFormat:@"OP2Metal: no function %@ in this library", name] }];
}

OP2_RETURNS_RETAINED static id
libraryNewFunctionDescriptor(id self, SEL _cmd, id desc, NSError **error)
{
	NSString *name = [desc respondsToSelector:@selector(name)] ? [desc name] : nil;
	id constants = [desc respondsToSelector:@selector(constantValues)] ? [desc constantValues] : nil;
	id fn = name ? libraryNewFunctionConstants(self, _cmd, name, constants, error) : nil;
	if (!fn && error)
		*error = noFunctionError(name ?: @"(no name)");
	return fn;
}

OP2_RETURNS_RETAINED static id
functionNewSpecialized(id self, SEL _cmd, id desc, __unused id archive, __unused id cache, NSError **error)
{
	struct op2_function *f = functionOf(self);
	NSString *name = [desc respondsToSelector:@selector(name)] && [desc name] ? [desc name] : (f ? f->name : nil);
	id constants = [desc respondsToSelector:@selector(constantValues)] ? [desc constantValues] : nil;
	id fn = f && f->library && name ? libraryNewFunctionConstants(f->library, _cmd, name, constants, error) : nil;
	static unsigned said;
	if (said++ < 10 || !fn)
		op2_log(@"G specialised function %@ from %s: %s", name, getprogname(), fn ? "ok" : "not found");
	if (!fn && error)
		*error = noFunctionError(name ?: @"(no name)");
	return fn;
}

#ifndef MTLLibraryTypeExecutable
#define MTLLibraryTypeExecutable 0
#endif

static unsigned long
libraryType(__unused id self, __unused SEL _cmd)
{
	return MTLLibraryTypeExecutable;
}

static void
functionFree(void *state)
{
	struct op2_function *f = (struct op2_function *)state;
	f->library = nil;
	f->name = nil;
	f->label = nil;
	free(f);
}

static void
functionDealloc(__unsafe_unretained id self, SEL _cmd)
{
	deallocWith(self, _cmd, gFunctionClass, functionFree);
}

static struct op2_function *
functionOf(id self)
{
	void **slot = stateOf(self);
	return slot != NULL ? (struct op2_function *)*slot : NULL;
}

static id
functionName(id self, __unused SEL _cmd)
{
	struct op2_function *f = functionOf(self);
	return f != NULL ? f->name : nil;
}

static unsigned long
functionType(id self, __unused SEL _cmd)
{
	struct op2_function *f = functionOf(self);
	/* the file's numbers are not MTLFunctionType's (2026-12-17: they were handed out as they are) */
	switch (f != NULL ? f->f.type : OP2_METALLIB_NO_TYPE) {
	case OP2_METALLIB_VERTEX:       return 1;       /* MTLFunctionTypeVertex */
	case OP2_METALLIB_FRAGMENT:     return 2;       /* MTLFunctionTypeFragment */
	case OP2_METALLIB_KERNEL:       return 3;       /* MTLFunctionTypeKernel */
	case OP2_METALLIB_VISIBLE:      return 5;       /* MTLFunctionTypeVisible */
	case OP2_METALLIB_INTERSECTION: return 6;       /* MTLFunctionTypeIntersection */
	default:                        return 0;
	}
}

OP2_RETURNS_RETAINED static id
libraryMake(NSData *data, NSString *label, NSError **error)
{
	const char *why = NULL;
	const uint8_t *thin = NULL;
	size_t thin_size = 0;
	struct op2_metallib info;
	struct op2_metallib_function *funcs = NULL;

	if (op2_metallib_thin([data bytes], [data length], &thin, &thin_size, &why) != 0) {
		if (error) {
			*error = [NSError errorWithDomain:@"OP2MetalLibraryDomain" code:1 userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithUTF8String:why ? why : "thin failed"]}];
		}
		return nil;
	}

	if (op2_metallib_parse(thin, thin_size, &info, NULL, 0, &why) != 0) {
		if (error) {
			*error = [NSError errorWithDomain:@"OP2MetalLibraryDomain" code:2 userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithUTF8String:why ? why : "parse failed"]}];
		}
		return nil;
	}

	funcs = calloc(info.count ? info.count : 1, sizeof(*funcs));
	if (funcs == NULL || op2_metallib_parse(thin, thin_size, &info, funcs, info.count, &why) != 0) {
		free(funcs);
		return nil;
	}

	NSMutableArray *names = [NSMutableArray arrayWithCapacity:info.count];
	for (uint32_t i = 0; i < info.count; i++) {
		NSString *n = [[NSString alloc] initWithBytes:funcs[i].name length:funcs[i].name_length encoding:NSUTF8StringEncoding];
		if (n) {
			[names addObject:n];
		}
	}

	id libObj = [[gLibraryClass alloc] init];
	struct op2_library *lib = calloc(1, sizeof(*lib));
	void **slot = stateOf(libObj);
	if (lib && slot) {
		lib->data = data;
		lib->info = info;
		lib->functions = funcs;
		lib->names = [names copy];
		lib->label = [label copy];
		*slot = lib;
		return libObj;
	}
	free(funcs);
	free(lib);
	return nil;
}

OP2_RETURNS_RETAINED static id
deviceNewLibraryURL(id self, __unused SEL _cmd, NSURL *url, NSError **error)
{
	if (gDeviceInstance == nil)
		gDeviceInstance = self;
	NSData *data = [NSData dataWithContentsOfURL:url options:0 error:error];
	if (data == nil) {
		return nil;
	}
	return libraryMake(data, [url path], error);
}

OP2_RETURNS_RETAINED static id
deviceNewLibraryFile(id self, SEL _cmd, NSString *path, NSError **error)
{
	return deviceNewLibraryURL(self, _cmd, [NSURL fileURLWithPath:path], error);
}

OP2_RETURNS_RETAINED static id
deviceNewLibraryData(id self, __unused SEL _cmd, NSData *data, NSError **error)
{
	if (gDeviceInstance == nil)
		gDeviceInstance = self;
	return libraryMake(data, @"data", error);
}

OP2_RETURNS_RETAINED static id
deviceNewDefaultLibraryBundle(id self, SEL _cmd, NSBundle *bundle, NSError **error)
{
	NSURL *url = [bundle URLForResource:@"default" withExtension:@"metallib"];
	if (url == nil) {
		if (error) {
			*error = [NSError errorWithDomain:@"OP2MetalLibraryDomain" code:404 userInfo:@{NSLocalizedDescriptionKey: @"default.metallib not found"}];
		}
		return nil;
	}
	return deviceNewLibraryURL(self, _cmd, url, error);
}

OP2_RETURNS_RETAINED static id
deviceNewDefaultLibrary(id self, SEL _cmd)
{
	return deviceNewDefaultLibraryBundle(self, _cmd, [NSBundle mainBundle], NULL);
}

/* ================================ G5b: samplers, pipelines, render passes ================================ */

static Class gSamplerClass;

/* ---- Sampler states ---- */
static void
samplerFree(void *state)
{
	if (state)
		M.sampler_free((op2mtl_sampler *)state);
}

static void
samplerDealloc(__unsafe_unretained id self, SEL _cmd)
{
	deallocWith(self, _cmd, gSamplerClass, samplerFree);
}

static op2mtl_sampler *
samplerOf(id s)
{
	void **slot = s ? stateOf(s) : NULL;
	return slot ? (op2mtl_sampler *)*slot : NULL;
}

OP2_RETURNS_RETAINED static id
deviceNewSampler(__unused id self, __unused SEL _cmd, MTLSamplerDescriptor *d)
{
	if (gSamplerClass == Nil)
		return nil;
	id s = [[gSamplerClass alloc] init];
	void **slot = stateOf(s);
	op2mtl_device *dev = mtl();
	if (dev && d && slot) {
		struct op2mtl_sampler_desc sd = {
			.min_filter = (uint32_t)d.minFilter, .mag_filter = (uint32_t)d.magFilter,
			.mip_filter = (uint32_t)d.mipFilter, .s = (uint32_t)d.sAddressMode,
			.t = (uint32_t)d.tAddressMode, .r = (uint32_t)d.rAddressMode,
			.normalized = d.normalizedCoordinates, .lod_min = d.lodMinClamp, .lod_max = d.lodMaxClamp,
		};
		*slot = M.sampler_new(dev, &sd);
		op2_trace("Smp min %u mag %u mip %u wrap %u/%u/%u norm %d", sd.min_filter, sd.mag_filter, sd.mip_filter,
		          sd.s, sd.t, sd.r, sd.normalized);
	}
	return s;
}

/*
 * ---- Depth and stencil (2026-12-14) ----
 * op2mtl's depth calls (optional symbols, looked up once): without them passes draw without a depth buffer, as before.
 * SpriteKit and SceneKit make a Depth32Float_Stencil8 texture (260) and set depth and stencil state on every pass;
 * CoreAnimation does neither, and its passes go through M.pass_begin as always.
 */
static struct {
	bool (*pass_begin)(op2mtl_device *, const struct op2mtl_pass_attachment *, const struct op2mtl_pass_depth *);
	op2mtl_depth_state *(*state_new)(op2mtl_device *, const struct op2mtl_depth_desc *);
	void (*state_free)(op2mtl_depth_state *);
	void (*set_state)(op2mtl_device *, op2mtl_depth_state *);
	void (*set_stencil_ref)(op2mtl_device *, uint32_t, uint32_t);
	void (*set_raster)(op2mtl_device *, const struct op2mtl_raster *);
} DS;

/* YES when op2mtl has depth; only after mtl() */
static BOOL
depthLookup(void)
{
	static dispatch_once_t once;
	static BOOL have;
	if (!gMtlHandle)
		return NO;
	dispatch_once(&once, ^{
		DS.pass_begin = dlsym(gMtlHandle, "op2mtl_pass_begin_depth");
		DS.state_new = dlsym(gMtlHandle, "op2mtl_depth_state_new");
		DS.state_free = dlsym(gMtlHandle, "op2mtl_depth_state_free");
		DS.set_state = dlsym(gMtlHandle, "op2mtl_set_depth_state");
		DS.set_stencil_ref = dlsym(gMtlHandle, "op2mtl_set_stencil_ref");
		DS.set_raster = dlsym(gMtlHandle, "op2mtl_set_raster");
		have = DS.pass_begin && DS.state_new && DS.state_free && DS.set_state && DS.set_stencil_ref && DS.set_raster;
		if (!have)
			op2_log(@"G op2mtl has no depth calls: passes draw without a depth buffer");
	});
	return have;
}

static Class gDepthStateClass;

static void
depthStateFree(void *state)
{
	DS.state_free((op2mtl_depth_state *)state);
}

static void
depthStateDealloc(__unsafe_unretained id self, SEL _cmd)
{
	deallocWith(self, _cmd, gDepthStateClass, depthStateFree);
}

static op2mtl_depth_state *
depthStateOf(id s)
{
	void **slot = s ? stateOf(s) : NULL;
	return slot ? (op2mtl_depth_state *)*slot : NULL;
}

static struct op2mtl_stencil_face
stencilFace(MTLStencilDescriptor *f)
{
	if (!f)
		return (struct op2mtl_stencil_face){ .compare = MTLCompareFunctionAlways, .read_mask = 0xff, .write_mask = 0xff };
	return (struct op2mtl_stencil_face){
		.compare = (uint32_t)f.stencilCompareFunction, .fail = (uint32_t)f.stencilFailureOperation,
		.depth_fail = (uint32_t)f.depthFailureOperation, .pass = (uint32_t)f.depthStencilPassOperation,
		.read_mask = f.readMask, .write_mask = f.writeMask,
	};
}

OP2_RETURNS_RETAINED static id
deviceNewDepthStencilState(__unused id self, __unused SEL _cmd, MTLDepthStencilDescriptor *d)
{
	if (gDepthStateClass == Nil)
		return nil;
	id s = [[gDepthStateClass alloc] init];
	void **slot = stateOf(s);
	op2mtl_device *dev = mtl();
	if (slot && dev && d && depthLookup()) {
		struct op2mtl_depth_desc dd = {
			.compare = (uint32_t)d.depthCompareFunction, .write = d.depthWriteEnabled,
			.front = stencilFace(d.frontFaceStencil), .back = stencilFace(d.backFaceStencil),
		};
		*slot = DS.state_new(dev, &dd);
		op2_trace("Z state cmp %u write %d front %u:%u,%u,%u back %u:%u,%u,%u", dd.compare, dd.write, dd.front.compare,
		          dd.front.fail, dd.front.depth_fail, dd.front.pass, dd.back.compare, dd.back.fail, dd.back.depth_fail,
		          dd.back.pass);
	}
	return s;
}

/* ---- Render pipeline states ---- */
struct op2_pipeline {
	op2mtl_pipeline *gpu;   /* NULL: did not compile (logged); draws with it are skipped */
	char v[64], f[64];      /* function names, for the log */
	unsigned serial;
};

static void
pipelineFree(void *state)
{
	struct op2_pipeline *p = (struct op2_pipeline *)state;
	if (p->gpu)
		M.pipeline_free(p->gpu);
	free(p);
}

static void
pipelineDealloc(__unsafe_unretained id self, SEL _cmd)
{
	deallocWith(self, _cmd, gPipelineClass, pipelineFree);
}

static struct op2_pipeline *
pipelineOf(id p)
{
	void **slot = p ? stateOf(p) : NULL;
	return slot ? (struct op2_pipeline *)*slot : NULL;
}

/* the library on the GPU side, made once (a failure is logged once and not retried) */
static op2mtl_library *
libraryGPU(struct op2_library *lib)
{
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	pthread_mutex_lock(&lock);
	if (!lib->gpuTried) {
		lib->gpuTried = YES;
		lib->gpu = M.library_new(gMtl, lib->data.bytes, lib->data.length);
		if (!lib->gpu)
			op2_log(@"G library %@ not on the GPU: %s", lib->label, M.last_error());
	}
	pthread_mutex_unlock(&lock);
	return lib->gpu;
}

static BOOL
fillFunction(struct op2mtl_function *out, id fn, char *name, size_t cap)
{
	struct op2_function *f = fn ? functionOf(fn) : NULL;
	struct op2_library *lib = f ? libraryOf(f->library) : NULL;
	op2mtl_library *gl = lib ? libraryGPU(lib) : NULL;
	if (!gl)
		return NO;
	strlcpy(name, [f->name UTF8String], cap);
	out->library = gl;
	out->name = name;
	out->num_constants = f->nfc;
	memcpy(out->constants, f->fc, f->nfc * sizeof f->fc[0]);
	return YES;
}

/* the constants as "i=value" pairs, the ones CA's uber shaders are specialised by */
static void
constantsText(const struct op2mtl_function *fn, char *out, size_t cap)
{
	size_t k = 0;
	out[0] = 0;
	for (unsigned i = 0; i < fn->num_constants && k + 1 < cap; i++)
		k += (size_t)snprintf(out + k, cap - k, "%s%u=%llx", i ? "," : "", fn->constants[i].index,
		                      (unsigned long long)fn->constants[i].bits);
}

/* a pipeline that only writes depth (a shadow map): a depth or stencil format, no colour one and no fragment function */
static BOOL
depthOnlyPipeline(MTLRenderPipelineDescriptor *pd)
{
	if (pd.fragmentFunction || !pd.vertexFunction ||
	    (pd.depthAttachmentPixelFormat == MTLPixelFormatInvalid && pd.stencilAttachmentPixelFormat == MTLPixelFormatInvalid))
		return NO;
	for (unsigned i = 0; i < OP2MTL_MAX_COLOR; i++)
		if (pd.colorAttachments[i].pixelFormat != MTLPixelFormatInvalid)
			return NO;
	return depthLookup();
}

OP2_RETURNS_RETAINED static id
deviceNewRenderPipelineState(__unused id self, __unused SEL _cmd, MTLRenderPipelineDescriptor *pd,
                             __unused NSError **error)
{
	if (gPipelineClass == Nil)
		return nil;
	id pipeline = [[gPipelineClass alloc] init];
	struct op2_pipeline *p = calloc(1, sizeof *p);
	void **slot = stateOf(pipeline);
	if (!p || !slot) {
		free(p);
		return pipeline;
	}
	*slot = p;
	static unsigned serial;
	p->serial = ++serial;
	op2mtl_device *dev = mtl();
	if (!dev || !pd)
		return pipeline;

	struct op2mtl_pipeline_desc *d = calloc(1, sizeof *d);
	if (!d)
		return pipeline;
	BOOL depthOnly = depthOnlyPipeline(pd);
	if (depthOnly) {
		strlcpy(p->f, "depth-only", sizeof p->f);
		d->fragment.name = p->f;   /* and no library: op2mtl makes an empty fragment function */
	}
	BOOL noVertex = !pd.vertexFunction && pd.fragmentFunction != nil && !depthOnly;
	if (noVertex) {
		strlcpy(p->v, "default-vertex", sizeof p->v);
		d->vertex.name = p->v;   /* and no library: op2mtl makes Metal's default full-screen triangle */
	}
	if ((!noVertex && !fillFunction(&d->vertex, pd.vertexFunction, p->v, sizeof p->v)) ||
	    (!depthOnly && !fillFunction(&d->fragment, pd.fragmentFunction, p->f, sizeof p->f))) {
		op2_log(@"G pipeline #%u: vertex %@ / fragment %@ not on the GPU", p->serial, pd.vertexFunction.name,
		        pd.fragmentFunction.name);
		/* blur pipelines arrive like this (FABLE-REVIEW H/I): what IS in the descriptor, and who asked */
		id vf = pd.vertexFunction, ff = pd.fragmentFunction;
		char caller[64];
		addrText((uint64_t)__builtin_return_address(0), caller, sizeof caller);
		op2_trace("G pipeline #%u desc %s: vf %p %s ff %p %s label %s samples %lu topo %lu from %s", p->serial,
		          object_getClassName(pd), (__bridge void *)vf, vf ? object_getClassName(vf) : "-",
		          (__bridge void *)ff, ff ? object_getClassName(ff) : "-",
		          pd.label ? [pd.label UTF8String] : "-", (unsigned long)pd.sampleCount,
		          (unsigned long)pd.inputPrimitiveTopology, caller);
		free(d);
		return pipeline;
	}
	MTLVertexDescriptor *vd = pd.vertexDescriptor;
	char attrs[100] = "";
	size_t ak = 0;
	for (unsigned i = 0; vd && i < OP2MTL_MAX_ATTRIBS; i++) {
		MTLVertexAttributeDescriptor *a = vd.attributes[i];
		d->attributes[i] = (struct op2mtl_vertex_attribute){ (uint32_t)a.format, (uint32_t)a.offset,
		                                                     (uint32_t)a.bufferIndex };
		if (a.format && ak + 1 < sizeof attrs)
			ak += (size_t)snprintf(attrs + ak, sizeof attrs - ak, " %u:%lu@%lu/%lu", i, (unsigned long)a.format,
			                       (unsigned long)a.offset, (unsigned long)a.bufferIndex);
	}
	for (unsigned i = 0; vd && i < OP2MTL_MAX_BUFFERS; i++) {
		MTLVertexBufferLayoutDescriptor *l = vd.layouts[i];
		d->layouts[i] = (struct op2mtl_vertex_layout){ (uint32_t)l.stride, (uint32_t)l.stepFunction,
		                                               (uint32_t)l.stepRate };
	}
	if (vd && ak + 1 < sizeof attrs)   /* the stride of buffer 0, where CA's vertices are */
		ak += (size_t)snprintf(attrs + ak, sizeof attrs - ak, " stride %u", d->layouts[0].stride);
	for (unsigned i = 0; i < OP2MTL_MAX_COLOR; i++) {
		MTLRenderPipelineColorAttachmentDescriptor *c = pd.colorAttachments[i];
		d->color[i] = (struct op2mtl_color_attachment){
			.pixel_format = (uint32_t)c.pixelFormat, .blending = c.blendingEnabled,
			.rgb_op = (uint32_t)c.rgbBlendOperation, .alpha_op = (uint32_t)c.alphaBlendOperation,
			.src_rgb = (uint32_t)c.sourceRGBBlendFactor, .dst_rgb = (uint32_t)c.destinationRGBBlendFactor,
			.src_alpha = (uint32_t)c.sourceAlphaBlendFactor, .dst_alpha = (uint32_t)c.destinationAlphaBlendFactor,
			.write_mask = (uint32_t)c.writeMask,
		};
	}
	d->sample_count = pd.sampleCount ? (uint32_t)pd.sampleCount : 1;

	uint64_t t0 = mach_absolute_time();
	busyBegin("pipeline_new");
	p->gpu = M.pipeline_new(dev, d);
	busyEnd();
	gLastPipelineAt = mach_absolute_time();
	double ms = msSince(t0);

	/* what CA asked for, so a wrong colour can be traced to its pipeline */
	char fc[100];
	constantsText(&d->fragment, fc, sizeof fc);
	const struct op2mtl_color_attachment *c0 = &d->color[0];
	/* one line a pipeline (the functions only when they are not CA's uber pair), the attributes when they change */
	BOOL uber = !strcmp(p->v, "ca_uber_vertex_lp0") && !strcmp(p->f, "ca_uber_fragment_lp0_cp0_fo0");
	if (!uber)
		op2_trace("P%u %s + %s", p->serial, p->v, p->f);
	op2_trace("P%u %s %.0fms fmt %u bl %u %u/%u %u,%u,%u,%u wm %x fc %s", p->serial, p->gpu ? "ok" : "FAILED", ms,
	          c0->pixel_format, c0->blending, c0->rgb_op, c0->alpha_op, c0->src_rgb, c0->dst_rgb, c0->src_alpha,
	          c0->dst_alpha, c0->write_mask, fc);
	if (pd.depthAttachmentPixelFormat != MTLPixelFormatInvalid || pd.stencilAttachmentPixelFormat != MTLPixelFormatInvalid)
		op2_trace("P%u depth fmt %lu stencil fmt %lu", p->serial, (unsigned long)pd.depthAttachmentPixelFormat,
		          (unsigned long)pd.stencilAttachmentPixelFormat);
	static char lastAttrs[100];
	if (ak && strcmp(attrs, lastAttrs)) {
		strlcpy(lastAttrs, attrs, sizeof lastAttrs);
		op2_trace("P%u attrs%s", p->serial, attrs);
	}
	if (!p->gpu)
		op2_trace("P%u error: %.100s", p->serial, M.last_error());
	free(d);
	return pipeline;
}

/*
 * Pipeline reflection (2026-12-13). SpriteKit (Jet's create_render_mode) makes its pipelines with
 * newRenderPipelineStateWithDescriptor:options:reflection:error:, asserts on nil, which Apple's inherited version
 * returned (Flappy Bird: SIGABRT at its first frame), and then binds every buffer, texture and sampler by the NAME
 * the reflection gives: without it nothing would be bound. The names are in the functions' AIR (op2mtl).
 */
@interface OP2MetalArgument : NSObject
@property (nonatomic, copy) NSString *name;
@property (nonatomic) NSUInteger type, access, index, bufferAlignment, bufferDataSize, bufferDataType, textureType,
	textureDataType, arrayLength, threadgroupMemoryAlignment, threadgroupMemoryDataSize;
@property (nonatomic, getter=isActive) BOOL active;
@property (nonatomic) BOOL isDepthTexture;
@property (nonatomic, strong) id bufferStructType, bufferPointerType;
@end
@implementation OP2MetalArgument
- (NSString *)description
{
	return [NSString stringWithFormat:@"<OP2MetalArgument %@ type %lu index %lu>", self.name,
	                                  (unsigned long)self.type, (unsigned long)self.index];
}
@end

@interface OP2MetalRenderReflection : NSObject
@property (nonatomic, copy) NSArray *vertexArguments, *fragmentArguments, *tileArguments;
@end
@implementation OP2MetalRenderReflection
@end

static NSArray *
functionArguments(id function)
{
	static unsigned (*get)(op2mtl_library *, const char *, struct op2mtl_argument *, unsigned);
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		get = gMtlHandle ? dlsym(gMtlHandle, "op2mtl_function_arguments") : NULL;
	});
	struct op2_function *f = function ? functionOf(function) : NULL;
	struct op2_library *lib = f ? libraryOf(f->library) : NULL;
	op2mtl_library *gl = lib ? libraryGPU(lib) : NULL;
	NSMutableArray *list = [NSMutableArray array];
	if (!get || !gl)
		return list;
	struct op2mtl_argument a[64];
	unsigned n = get(gl, [f->name UTF8String], a, 64);
	for (unsigned i = 0; i < n && i < 64; i++) {
		OP2MetalArgument *o = [OP2MetalArgument new];
		o.name = [NSString stringWithUTF8String:a[i].name] ?: @"";
		o.type = a[i].type;
		o.access = a[i].access;
		o.index = a[i].index;
		o.active = a[i].active;
		o.arrayLength = a[i].array_length;
		if (a[i].type == 0) {
			o.bufferDataSize = a[i].size;
			o.bufferAlignment = a[i].align;
			o.bufferDataType = a[i].data_type;
		} else if (a[i].type == 1) {
			o.threadgroupMemoryDataSize = a[i].size;
			o.threadgroupMemoryAlignment = a[i].align;
		} else if (a[i].type == 2) {
			o.textureType = a[i].texture_type;
			o.textureDataType = a[i].data_type;
			o.isDepthTexture = a[i].depth;
		}
		[list addObject:o];
	}
	return list;
}

static id
renderReflection(MTLRenderPipelineDescriptor *pd)
{
	OP2MetalRenderReflection *r = [OP2MetalRenderReflection new];
	NSMutableArray *v = [functionArguments(pd.vertexFunction) mutableCopy];
	/* Metal lists the vertex descriptor's buffers too, as vertexBuffer.N */
	MTLVertexDescriptor *vd = pd.vertexDescriptor;
	for (NSUInteger i = 0; vd && i < OP2MTL_MAX_BUFFERS; i++) {
		if (!vd.layouts[i].stride)
			continue;
		OP2MetalArgument *o = [OP2MetalArgument new];
		o.name = [NSString stringWithFormat:@"vertexBuffer.%lu", (unsigned long)i];
		o.index = i;
		o.active = YES;
		o.arrayLength = 1;
		o.bufferDataSize = vd.layouts[i].stride;
		o.bufferAlignment = 4;
		o.bufferDataType = 1;
		[v addObject:o];
	}
	r.vertexArguments = v;
	r.fragmentArguments = functionArguments(pd.fragmentFunction);
	r.tileArguments = @[];
	static unsigned said;
	if (said++ < 12) {
		NSMutableString *s = [NSMutableString string];
		for (OP2MetalArgument *o in r.vertexArguments)
			[s appendFormat:@" %@=%c%lu", o.name, "bgts"[o.type & 3], (unsigned long)o.index];
		[s appendString:@" |"];
		for (OP2MetalArgument *o in r.fragmentArguments)
			[s appendFormat:@" %@=%c%lu", o.name, "bgts"[o.type & 3], (unsigned long)o.index];
		op2_trace("G reflection %s:%s", [pd.vertexFunction.name UTF8String] ?: "-", [s UTF8String]);
	}
	return r;
}

OP2_RETURNS_RETAINED static id
deviceNewRenderPipelineStateReflection(id self, SEL _cmd, MTLRenderPipelineDescriptor *pd, NSUInteger options,
                                       id *reflection, NSError **error)
{
	if (error)
		*error = nil;
	id p = deviceNewRenderPipelineState(self, _cmd, pd, error);
	if (reflection)
		*reflection = (options & 3) && pd ? renderReflection(pd) : nil;
	return p;
}

static void
deviceNewRenderPipelineStateAsync(id self, SEL _cmd, MTLRenderPipelineDescriptor *pd, void (^handler)(id, NSError *))
{
	id p = deviceNewRenderPipelineState(self, _cmd, pd, NULL);
	if (handler)
		handler(p, nil);
}

static void
deviceNewRenderPipelineStateReflectionAsync(id self, SEL _cmd, MTLRenderPipelineDescriptor *pd, NSUInteger options,
                                            void (^handler)(id, id, NSError *))
{
	id p = deviceNewRenderPipelineState(self, _cmd, pd, NULL);
	if (handler)
		handler(p, (options & 3) && pd ? renderReflection(pd) : nil, nil);
}

/* ---- Render command encoders ---- */
struct op2_encoder {
	BOOL gpu;                 /* a pass is open on the GPU; every call below is a no-op otherwise */
	BOOL drawable;            /* the bound pipeline compiled */
	__unsafe_unretained id pipeline;
	__unsafe_unretained id buf[2][OP2MTL_MAX_BUFFERS];   /* stage 0 vertex, 1 fragment: for offsets + trace */
	NSUInteger off[2][OP2MTL_MAX_BUFFERS];
	op2mtl_texture *att0;     /* 2026-12-05 diagnostic: colour 0, read back at endEncoding for the first passes */
	unsigned att0w, att0h, passNo, drawsAtBegin;
	op2mtl_texture *levelView[OP2MTL_MAX_COLOR];   /* an attachment's level/slice, freed after the pass */
	op2mtl_texture *zsView;   /* the depth/stencil attachment's, likewise */
	id depthState;            /* kept until the pass ends (Metal's encoder keeps it: the app may let go of it) */
	struct op2mtl_raster raster;   /* culling, winding, clip mode, bias as last set */
	id resolveFrom[OP2MTL_MAX_COLOR], resolveTo[OP2MTL_MAX_COLOR];   /* copied when the pass ends */
	NSUInteger resolveLevel[OP2MTL_MAX_COLOR], resolveSlice[OP2MTL_MAX_COLOR];
	uint8_t ssx, ssy;        /* a supersampled pass (op2_texture.ssx): viewports and scissors scaled; 0: not */
	/* visibility results (2026-12-18): the pass's buffer, the query open now, and the ended ones, written at the end */
	id visBuf;
	void *visQ;
	NSUInteger visOff, visMode;
	unsigned visN;
	struct { void *q; NSUInteger off, mode; } vis[64];
};

/* one whole frame logged, draw by draw (round fable-22: icons and dock missing under metal=2): the first commit
 * that starts 60 s after the first GPU commit; at most 160 draws */
/* off (2) by default: the trace kept texture pointers across frames and touched freed ones under metal=3
 * (rounds fable-25/26: backboardd and SpringBoard crashed in stateOf's ivar lookup). 1 = trace. */
static volatile int gFrameTrace = 2;
static int gFrameTraceOn;   /* set by metal=8x before any Metal object exists */
static unsigned gFrameTraceN;
static __unsafe_unretained id gTraceTex[2][4];

/* per process, under gPassLock */
static struct {
	unsigned commits, draws, failed, skipped, reports, traced;
	double waitMs, maxMs;
} gStat;

static struct op2_encoder *encOf(id self);

/* occlusion queries in op2mtl (op2mtl_occlusion_*): NULL where this op2mtl has none */
static struct {
	void *(*begin)(op2mtl_device *);
	void (*end)(op2mtl_device *, void *);
	bool (*result)(op2mtl_device *, void *, uint64_t *);
} OC;

static BOOL
occlusionLookup(void)
{
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		if (gMtlHandle) {
			OC.begin = dlsym(gMtlHandle, "op2mtl_occlusion_begin");
			OC.end = dlsym(gMtlHandle, "op2mtl_occlusion_end");
			OC.result = dlsym(gMtlHandle, "op2mtl_occlusion_result");
		}
	});
	return OC.begin && OC.end && OC.result;
}

/* the open query, ended and put with the others (inside the pass) */
static void
visEnd(struct op2_encoder *e)
{
	if (!e->visQ)
		return;
	OC.end(gMtl, e->visQ);
	if (e->visN < sizeof e->vis / sizeof e->vis[0]) {
		e->vis[e->visN].q = e->visQ;
		e->vis[e->visN].off = e->visOff;
		e->vis[e->visN].mode = e->visMode;
		e->visN++;
	} else {
		uint64_t ignore;
		OC.result(gMtl, e->visQ, &ignore);   /* (freed: more than 64 in one pass are not counted) */
	}
	e->visQ = NULL;
}

/* after the pass: every offset a query used gets its total (Counting: samples; Boolean: 1 if any) */
static void
visWrite(struct op2_encoder *e)
{
	if (!e->visN)
		return;
	id<MTLBuffer> vb = e->visBuf;
	uint8_t *base = [vb respondsToSelector:@selector(contents)] ? (uint8_t *)vb.contents : NULL;
	NSUInteger len = [vb respondsToSelector:@selector(length)] ? vb.length : 0;
	uint64_t total[64];
	for (unsigned i = 0; i < e->visN; i++) {
		uint64_t n = 0;
		OC.result(gMtl, e->vis[i].q, &n);
		total[i] = n;
	}
	for (unsigned i = 0; i < e->visN; i++) {   /* the first query of each offset sums the offset's, in order */
		BOOL first = YES;
		for (unsigned j = 0; j < i; j++)
			first = first && e->vis[j].off != e->vis[i].off;
		if (!first)
			continue;
		uint64_t sum = 0;
		BOOL boolean = NO;
		for (unsigned j = i; j < e->visN; j++)
			if (e->vis[j].off == e->vis[i].off) {
				sum += total[j];
				boolean = boolean || e->vis[j].mode == MTLVisibilityResultModeBoolean;
			}
		if (boolean)
			sum = sum != 0;
		if (base && e->vis[i].off + 8 <= len)
			memcpy(base + e->vis[i].off, &sum, 8);
	}
	static unsigned said;
	if (said++ < 4)
		op2_log(@"G visibility: %u queries in a pass, written to %u-byte buffer", e->visN, (unsigned)len);
	e->visN = 0;
}

static void
encSetVisibility(id self, __unused SEL _cmd, NSUInteger mode, NSUInteger offset)
{
	struct op2_encoder *e = encOf(self);
	if (!e || !e->gpu || !occlusionLookup())
		return;
	visEnd(e);
	if (mode == MTLVisibilityResultModeDisabled || !e->visBuf)
		return;
	e->visQ = OC.begin(gMtl);
	e->visOff = offset;
	e->visMode = mode;
}

static void
encoderClose(struct op2_encoder *e)
{
	if (e && e->gpu) {
		if (e->visQ)
			visEnd(e);
		M.pass_end(gMtl);
		if (e->visN)
			visWrite(e);   /* waits for the GPU: only passes that asked for visibility results */
		busyEnd();
		e->gpu = NO;
		pthread_mutex_unlock(&gPassLock);
	}
	for (unsigned i = 0; e && i < OP2MTL_MAX_COLOR; i++) {
		if (e->levelView[i]) {
			M.texture_free(e->levelView[i]);
			e->levelView[i] = NULL;
		}
	}
	if (e && e->zsView) {
		M.texture_free(e->zsView);
		e->zsView = NULL;
	}
	if (e)
		e->depthState = nil;
}

static void
encoderFree(void *state)
{
	struct op2_encoder *e = state;
	encoderClose(e);   /* an encoder dropped without endEncoding must not hold the lock */
	for (unsigned i = 0; i < OP2MTL_MAX_COLOR; i++)
		e->resolveFrom[i] = e->resolveTo[i] = nil;
	e->visBuf = nil;
	free(state);
}

static void
encoderDealloc(__unsafe_unretained id self, SEL _cmd)
{
	deallocWith(self, _cmd, gRenderEncoderClass, encoderFree);
}

static struct op2_encoder *
encOf(id self)
{
	void **slot = stateOf(self);
	struct op2_encoder *e = slot ? (struct op2_encoder *)*slot : NULL;
	return e && e->gpu ? e : NULL;
}

/* the pass's depth and stencil attachments for op2mtl; NO when there are none it can use (the pass draws without) */
static BOOL
passDepth(struct op2_encoder *e, MTLRenderPassDescriptor *rpd, struct op2mtl_pass_depth *zs)
{
	MTLRenderPassDepthAttachmentDescriptor *da = rpd.depthAttachment;
	MTLRenderPassStencilAttachmentDescriptor *sa = rpd.stencilAttachment;
	id dt = da.texture, st = sa.texture;
	if ((!dt && !st) || !depthLookup())
		return NO;
	struct op2_texture *d = dt ? textureOf(dt) : NULL, *s = st ? textureOf(st) : NULL;
	if ((dt && (!d || !d->gpu)) || (st && (!s || !s->gpu))) {
		op2_log(@"G pass without depth: its depth fmt %lu / stencil fmt %lu is not a GPU texture",
		        d ? (unsigned long)d->pixelFormat : 0UL, s ? (unsigned long)s->pixelFormat : 0UL);
		return NO;
	}
	op2mtl_texture *dg = d ? d->gpu : NULL, *sg = s ? s->gpu : NULL;
	NSUInteger lv = d ? da.level : sa.level, sl = d ? da.slice : sa.slice;
	struct op2_texture *zt = d ? d : s;
	if (zt->ssx && !e->ssx) {   /* (a depth-only pass of a multisample depth texture) */
		e->ssx = zt->ssx;
		e->ssy = zt->ssy;
	}
	BOOL one = !d || !s || (dt == st && sa.level == lv && sa.slice == sl);
	if (lv || sl) {   /* a one-level, one-layer view, as for colour */
		blitLookup();
		e->zsView = BL.view_layers ? BL.view_layers(d ? dg : sg, 0, (uint32_t)lv, 1, (uint32_t)sl, 1, 0) : NULL;
		if (!e->zsView) {
			op2_log(@"G pass without depth: level %lu slice %lu: %s", (unsigned long)lv, (unsigned long)sl, M.last_error());
			return NO;
		}
		if (d)
			dg = e->zsView;
		if (s && one)
			sg = e->zsView;
	} else if (d && s && dt == st && !one) {
		sg = NULL;   /* the stencil of another level or slice of the depth texture: left out */
		op2_log(@"G pass without stencil: another level or slice than the depth");
	}
	*zs = (struct op2mtl_pass_depth){
		.depth = dg, .stencil = sg, .depth_load = (uint32_t)da.loadAction, .stencil_load = (uint32_t)sa.loadAction,
		.clear_depth = da.clearDepth, .clear_stencil = sa.clearStencil,
	};
	return YES;
}

static id
commandBufferRenderEncoder(id self, __unused SEL _cmd, MTLRenderPassDescriptor *rpd)
{
	if (gRenderEncoderClass == Nil)
		return nil;
	id enc = [[gRenderEncoderClass alloc] init];
	struct op2_encoder *e = calloc(1, sizeof *e);
	void **slot = stateOf(enc);
	if (!e || !slot) {
		free(e);
		return enc;
	}
	*slot = e;
	if (!gMtl || !rpd)
		return enc;
	e->visBuf = rpd.visibilityResultBuffer;

	struct op2mtl_pass_attachment att[OP2MTL_MAX_COLOR];
	memset(att, 0, sizeof att);
	BOOL any = NO;
	for (unsigned i = 0; i < OP2MTL_MAX_COLOR; i++) {
		MTLRenderPassColorAttachmentDescriptor *a = rpd.colorAttachments[i];
		id tex = a.texture;
		if (!tex)
			continue;
		struct op2_texture *t = textureOf(tex);
		if (!t || !t->gpu) {
			op2_log(@"G pass skipped: colour %u (fmt %lu) is not a GPU texture", i, t ? (unsigned long)t->pixelFormat : 0UL);
			return enc;
		}
		MTLClearColor cc = a.clearColor;
		NSUInteger lv = a.level, sl = a.slice;
		/* 2026-12-17: multisampling is drawn with one sample (edges stay jagged; before, such a pass drew nothing).
		 * A resolve-only pass draws straight into the resolve texture, the others copy into it at the end. */
		struct op2_texture *rs = a.resolveTexture ? textureOf(a.resolveTexture) : NULL;
		if (t->ssx) {
			e->ssx = t->ssx;
			e->ssy = t->ssy;
		}
		if (rs && rs->gpu && (a.storeAction == MTLStoreActionMultisampleResolve ||
		                      a.storeAction == MTLStoreActionStoreAndMultisampleResolve)) {
			if (a.storeAction == MTLStoreActionMultisampleResolve && a.loadAction != MTLLoadActionLoad && !t->ssx) {
				tex = a.resolveTexture;
				t = rs;
				lv = a.resolveLevel;
				sl = a.resolveSlice;
			} else {
				e->resolveFrom[i] = tex;
				e->resolveTo[i] = a.resolveTexture;
				e->resolveLevel[i] = a.resolveLevel;
				e->resolveSlice[i] = a.resolveSlice;
			}
		}
		/* 2026-12-09: a pass into a mip level or a cube face / array slice draws into a one-level, one-layer view
		 * (it drew into level 0, slice 0 whatever the attachment said: SystemCheck metal.view.range) */
		op2mtl_texture *target = t->gpu;
		if (lv || sl) {
			blitLookup();
			e->levelView[i] = BL.view_layers ? BL.view_layers(t->gpu, 0, (uint32_t)lv, 1, (uint32_t)sl, 1, 0) : NULL;
			static unsigned said;
			if (said++ < 8 || !e->levelView[i])
				op2_log(@"G pass colour %u into level %lu slice %lu of %lux%lu fmt %lu: %s", i, (unsigned long)lv,
				        (unsigned long)sl, (unsigned long)t->width, (unsigned long)t->height,
				        (unsigned long)t->pixelFormat, e->levelView[i] ? "a view" : M.last_error());
			if (!e->levelView[i])
				return enc;
			target = e->levelView[i];
		}
		att[i] = (struct op2mtl_pass_attachment){ .texture = target, .load_action = (uint32_t)a.loadAction,
		                                          .clear = { cc.red, cc.green, cc.blue, cc.alpha } };
		if (i == 0 && t->iosurface && t->width >= 640)
			captureNote(t->gpu, (unsigned)t->width, (unsigned)t->height);
		/* 2026-12-05: the display surfaces stay all zero although CA draws; where does each pass render? */
		{
			static unsigned sPassN;
			unsigned pn = ++sPassN;
			if (pn <= 60 || pn % 200 == 0) {
				id rt = a.resolveTexture;
				struct op2_texture *rtt = rt ? textureOf(rt) : NULL;
				op2_log(@"G pass %u c%u: col%u %lux%lu fmt %lu%s%s load %lu store %lu clear %.2f,%.2f,%.2f,%.2f "
				        "samples %lu resolve %s%lux%lu",
				        pn, gStat.commits + 1, i, (unsigned long)t->width, (unsigned long)t->height,
				        (unsigned long)t->pixelFormat, t->iosurface ? " IOSurface" : "",
				        t->iosurface ? [[NSString stringWithFormat:@" #%u", IOSurfaceGetID((IOSurfaceRef)t->iosurface)] UTF8String] : "",
				        (unsigned long)a.loadAction, (unsigned long)a.storeAction, cc.red, cc.green, cc.blue, cc.alpha,
				        (unsigned long)[(id<MTLTexture>)tex sampleCount], rt ? "" : "-", rtt ? (unsigned long)rtt->width : 0UL,
				        rtt ? (unsigned long)rtt->height : 0UL);
			}
		}
		/* 2026-12-07: every colour attachment of the first 40 passes, storage mode included (op2_log above drops
		 * col1.. as repeats of col0: digits do not count there) */
		{
			static unsigned sAttN;
			if (sAttN < 160) {
				sAttN++;
				op2_trace("A c%u col%u %lux%lu fmt %lu sm %lu%s load %lu", gStat.commits + 1, i,
				          (unsigned long)t->width, (unsigned long)t->height, (unsigned long)t->pixelFormat,
				          (unsigned long)t->storageMode, t->iosurface ? " ios" : "", (unsigned long)a.loadAction);
			}
		}
		any = YES;
	}
	struct op2mtl_pass_depth zs;
	BOOL depth = passDepth(e, rpd, &zs);
	if (!any && !depth)
		return enc;
	if (!passLock("pass")) {
		gStat.skipped++;
		return enc;
	}
	{
		static unsigned sEncN;
		e->passNo = ++sEncN;
		e->drawsAtBegin = gStat.draws;
		struct op2_texture *t0 = rpd.colorAttachments[0].texture ? textureOf(rpd.colorAttachments[0].texture) : NULL;
		if (t0 && t0->gpu && e->passNo <= 24) {
			e->att0 = t0->gpu;
			e->att0w = (unsigned)t0->width;
			e->att0h = (unsigned)t0->height;
		}
	}
	busyBegin("a render pass");   /* until endEncoding */
	if (!(depth ? DS.pass_begin(gMtl, att, &zs) : M.pass_begin(gMtl, att))) {
		busyEnd();
		op2_log(@"G pass: %s", M.last_error());
		pthread_mutex_unlock(&gPassLock);
		return enc;
	}
	for (unsigned i = 0; i < OP2MTL_MAX_COLOR; i++)   /* under the pass lock: no commit can come between this and the draws */
	{
		surfaceWritten(rpd.colorAttachments[i].texture);
		surfaceWritten(rpd.colorAttachments[i].resolveTexture);
	}
	M.set_pipeline(gMtl, NULL);   /* nothing carries over from another pass */
	memset(gTraceTex, 0, sizeof gTraceTex);   /* never a texture from another pass (it may be freed by now) */
	if (gFrameTrace == 1 && gFrameTraceN < 300) {
		struct op2_texture *t0 = rpd.colorAttachments[0].texture ? textureOf(rpd.colorAttachments[0].texture) : NULL;
		op2_trace("F c%u pass -> %lux%lu fmt %lu load %lu%s", gStat.commits + 1, t0 ? (unsigned long)t0->width : 0UL,
		          t0 ? (unsigned long)t0->height : 0UL, t0 ? (unsigned long)t0->pixelFormat : 0UL,
		          (unsigned long)rpd.colorAttachments[0].loadAction, t0 && t0->iosurface ? " iosurface" : "");
	}
	e->gpu = YES;
	void **cslot = stateOf(self);
	struct op2_cmd_buf *cb = cslot ? (struct op2_cmd_buf *)*cslot : NULL;
	if (cb)
		cb->work = YES;
	return enc;
}

static void
renderEndEncoding(id self, SEL _cmd)
{
	void **slot = stateOf(self);
	struct op2_encoder *ee = slot ? (struct op2_encoder *)*slot : NULL;
	op2mtl_texture *rb = ee && ee->gpu ? ee->att0 : NULL;
	unsigned rbw = ee ? ee->att0w : 0, rbh = ee ? ee->att0h : 0, rbn = ee ? ee->passNo : 0;
	unsigned rbd = ee ? gStat.draws - ee->drawsAtBegin : 0;
	BOOL drew = ee && ee->gpu;
	encoderClose(ee);
	for (unsigned i = 0; ee && i < OP2MTL_MAX_COLOR; i++) {
		struct op2_texture *f = ee->resolveFrom[i] ? textureOf(ee->resolveFrom[i]) : NULL;
		struct op2_texture *rt = f && f->ssx ? textureOf(ee->resolveTo[i]) : NULL;
		if (drew && f && f->ssx && rt && rt->gpu)
			gResolve(f->gpu, rt->gpu, (uint32_t)ee->resolveLevel[i], (uint32_t)ee->resolveSlice[i]);
		else if (drew && f && !f->ssx)
			blitCopyTexture(nil, NULL, ee->resolveFrom[i], 0, 0, MTLOriginMake(0, 0, 0), MTLSizeMake(f->width, f->height, 1),
			                ee->resolveTo[i], ee->resolveSlice[i], ee->resolveLevel[i], MTLOriginMake(0, 0, 0));
		ee->resolveFrom[i] = ee->resolveTo[i] = nil;
	}
	if (rb && rbw && rbh) {
		uint32_t px[4] = { 0, 0, 0, 0 };
		unsigned xs[4] = { 0, rbw / 2, rbw / 4, rbw - 1 }, ys[4] = { 0, rbh / 2, rbh / 4, rbh - 1 };
		bool ok = true;
		gpuDrain();
		for (unsigned k = 0; k < 4; k++)
			ok = M.texture_read(rb, 0, xs[k], ys[k], 1, 1, &px[k], 4) && ok;
		op2_trace("R pass %u (%ux%u, %u draws): %s %08x %08x %08x %08x", rbn, rbw, rbh, rbd, ok ? "read" : "FAILED",
		          px[0], px[1], px[2], px[3]);
	}
	struct objc_super sup = { self, class_getSuperclass(gRenderEncoderClass) };
	if (class_respondsToSelector(class_getSuperclass(gRenderEncoderClass), _cmd))
		((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, _cmd);
}

static void
encSetPipeline(id self, __unused SEL _cmd, id pipeline)
{
	struct op2_encoder *e = encOf(self);
	if (!e)
		return;
	struct op2_pipeline *p = pipelineOf(pipeline);
	e->pipeline = pipeline;
	e->drawable = p && p->gpu;
	M.set_pipeline(gMtl, p ? p->gpu : NULL);
}

static void
encSetViewport(id self, __unused SEL _cmd, MTLViewport v)
{
	struct op2_encoder *e = encOf(self);
	if (!e)
		return;
	double sx = e->ssx ? e->ssx : 1, sy = e->ssy ? e->ssy : 1;   /* (a supersampled pass: the target is bigger) */
	M.set_viewport(gMtl, v.originX * sx, v.originY * sy, v.width * sx, v.height * sy, v.znear, v.zfar);
}

static void
encSetScissor(id self, __unused SEL _cmd, MTLScissorRect r)
{
	struct op2_encoder *e = encOf(self);
	if (!e)
		return;
	NSUInteger sx = e->ssx ? e->ssx : 1, sy = e->ssy ? e->ssy : 1;
	M.set_scissor(gMtl, (uint32_t)(r.x * sx), (uint32_t)(r.y * sy), (uint32_t)(r.width * sx), (uint32_t)(r.height * sy));
}

/* depth, stencil and rasterizer state (2026-12-14; were unimplemented). op2mtl forgets all of it at the next pass. */
static void
encSetDepthStencilState(id self, __unused SEL _cmd, id state)
{
	struct op2_encoder *e = encOf(self);
	if (!e || !depthLookup())
		return;
	DS.set_state(gMtl, depthStateOf(state));
	e->depthState = state;
}

static void
encSetStencilRefs(id self, __unused SEL _cmd, uint32_t front, uint32_t back)
{
	if (encOf(self) && depthLookup())
		DS.set_stencil_ref(gMtl, front, back);
}

static void
encSetStencilRef(id self, SEL _cmd, uint32_t ref)
{
	encSetStencilRefs(self, _cmd, ref, ref);
}

static void
encSetRaster(struct op2_encoder *e, struct op2mtl_raster r)
{
	if (memcmp(&e->raster, &r, sizeof r) == 0 || !depthLookup())
		return;
	e->raster = r;
	DS.set_raster(gMtl, &e->raster);
}

static void
encSetCullMode(id self, __unused SEL _cmd, NSUInteger mode)
{
	struct op2_encoder *e = encOf(self);
	if (!e)
		return;
	struct op2mtl_raster r = e->raster;
	r.cull = (uint32_t)mode;
	encSetRaster(e, r);
}

static void
encSetWinding(id self, __unused SEL _cmd, NSUInteger winding)
{
	struct op2_encoder *e = encOf(self);
	if (!e)
		return;
	struct op2mtl_raster r = e->raster;
	r.winding = (uint32_t)winding;
	encSetRaster(e, r);
}

static void
encSetDepthClipMode(id self, __unused SEL _cmd, NSUInteger mode)
{
	struct op2_encoder *e = encOf(self);
	if (!e)
		return;
	struct op2mtl_raster r = e->raster;
	r.clip = (uint32_t)mode;
	encSetRaster(e, r);
}

static void
encSetDepthBias(id self, __unused SEL _cmd, float bias, float slope, float clamp)
{
	struct op2_encoder *e = encOf(self);
	if (!e)
		return;
	struct op2mtl_raster r = e->raster;
	r.bias = bias;
	r.slope = slope;
	r.clamp = clamp;
	encSetRaster(e, r);
}

/* a buffer that is not a GPU buffer (newBufferWithBytesNoCopy) goes in as a copy of its bytes from offset */
static void
encBind(struct op2_encoder *e, unsigned st, id buffer, NSUInteger offset, NSUInteger index)
{
	if (index >= OP2MTL_MAX_BUFFERS)
		return;
	e->buf[st][index] = buffer;
	e->off[st][index] = offset;
	struct op2_buffer *b = buffer ? bufferOf(buffer) : NULL;
	if (!b) {
		void *cp = NULL;
		NSUInteger cl = 0;
		if (buffer != nil && [buffer respondsToSelector:@selector(contents)])
			cp = ((void *(*)(id, SEL))objc_msgSend)(buffer, @selector(contents));
		if (buffer != nil && [buffer respondsToSelector:@selector(length)])
			cl = ((NSUInteger (*)(id, SEL))objc_msgSend)(buffer, @selector(length));
		if (cp && offset < cl)
			M.set_bytes(gMtl, st, (unsigned)index, (const uint8_t *)cp + offset, cl - offset);
		else
			M.set_buffer(gMtl, st, (unsigned)index, NULL, 0);
	} else if (b->gpu) {
		M.set_buffer(gMtl, st, (unsigned)index, b->gpu, offset);
	} else if (offset < b->length) {
		op2_log(@"G %s buffer %lu is CPU memory: copied at bind", st ? "fragment" : "vertex", (unsigned long)index);
		M.set_bytes(gMtl, st, (unsigned)index, (const uint8_t *)b->bytes + offset, b->length - offset);
	}
}

static void
encSetVertexBuffer(id self, __unused SEL _cmd, id buffer, NSUInteger offset, NSUInteger index)
{
	struct op2_encoder *e = encOf(self);
	if (e)
		encBind(e, 0, buffer, offset, index);
}

static void
encSetFragmentBuffer(id self, __unused SEL _cmd, id buffer, NSUInteger offset, NSUInteger index)
{
	struct op2_encoder *e = encOf(self);
	if (e)
		encBind(e, 1, buffer, offset, index);
}

static void
encSetOffset(struct op2_encoder *e, unsigned st, NSUInteger offset, NSUInteger index)
{
	if (index >= OP2MTL_MAX_BUFFERS)
		return;
	struct op2_buffer *b = e->buf[st][index] ? bufferOf(e->buf[st][index]) : NULL;
	if (b && b->gpu) {
		e->off[st][index] = offset;
		M.set_buffer_offset(gMtl, st, (unsigned)index, offset);
	} else if (b) {
		encBind(e, st, e->buf[st][index], offset, index);
	}
}

static void
encSetVertexBufferOffset(id self, __unused SEL _cmd, NSUInteger offset, NSUInteger index)
{
	struct op2_encoder *e = encOf(self);
	if (e)
		encSetOffset(e, 0, offset, index);
}

static void
encSetFragmentBufferOffset(id self, __unused SEL _cmd, NSUInteger offset, NSUInteger index)
{
	struct op2_encoder *e = encOf(self);
	if (e)
		encSetOffset(e, 1, offset, index);
}

static void
encSetBytes(id self, unsigned st, const void *bytes, NSUInteger length, NSUInteger index)
{
	struct op2_encoder *e = encOf(self);
	if (!e || index >= OP2MTL_MAX_BUFFERS)
		return;
	e->buf[st][index] = nil;
	M.set_bytes(gMtl, st, (unsigned)index, bytes, length);
	if (gStat.traced < 4) {
		char hx[72];
		op2_trace("B %c%lu bytes %lu: %s", st ? 'f' : 'v', (unsigned long)index, (unsigned long)length,
		          hexOf(bytes, MIN(length, (NSUInteger)32), hx, sizeof hx));
	}
}

static void
encSetVertexBytes(id self, __unused SEL _cmd, const void *bytes, NSUInteger length, NSUInteger index)
{
	encSetBytes(self, 0, bytes, length, index);
}

static void
encSetFragmentBytes(id self, __unused SEL _cmd, const void *bytes, NSUInteger length, NSUInteger index)
{
	encSetBytes(self, 1, bytes, length, index);
}

/* the surface's current 4:2:0 frame (Y plane + interleaved CbCr) -> BGRA, into the texture's GPU copy */
static void
textureUploadYUV(struct op2_texture *t)
{
	IOSurfaceRef s = (IOSurfaceRef)t->iosurface;
	uint32_t seed = IOSurfaceGetSeed(s);
	if (seed == t->yuvSeed)
		return;
	uint32_t w = (uint32_t)t->width, h = (uint32_t)t->height;
	if (!t->yuvBuf)
		t->yuvBuf = malloc((size_t)w * h * 4);
	if (!t->yuvBuf || IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL) != 0)
		return;
	const uint8_t *yp = IOSurfaceGetBaseAddressOfPlane(s, 0), *cp = IOSurfaceGetBaseAddressOfPlane(s, 1);
	size_t ys = IOSurfaceGetBytesPerRowOfPlane(s, 0), cs = IOSurfaceGetBytesPerRowOfPlane(s, 1);
	uint32_t pw = (uint32_t)IOSurfaceGetWidthOfPlane(s, 0), ph = (uint32_t)IOSurfaceGetHeightOfPlane(s, 0);
	if (pw < w) w = pw;
	if (ph < h) h = ph;
	OSType fmt = IOSurfaceGetPixelFormat(s);
	BOOL full = (fmt == '420f');
	/* BT.709 for HD, BT.601 below 720 lines; 16.16 fixed point */
	BOOL hd = h >= 720;
	int crv = hd ? 103206 : 91881, cbu = hd ? 121609 : 116130, cgu = hd ? 12276 : 22554, cgv = hd ? 30679 : 46802;
	int ym = full ? 65536 : 76309, yo = full ? 0 : 16;
	if (!full) { crv = crv * 255 / 224; cbu = cbu * 255 / 224; cgu = cgu * 255 / 224; cgv = cgv * 255 / 224; }
	for (uint32_t y = 0; y < h; y++) {
		const uint8_t *yr = yp + y * ys, *cr = cp + (y / 2) * cs;
		uint8_t *o = t->yuvBuf + (size_t)y * w * 4;
		for (uint32_t x = 0; x < w; x++) {
			int Y = (yr[x] - yo) * ym, U = cr[(x & ~1u)] - 128, V = cr[(x & ~1u) + 1] - 128;
			int r = (Y + crv * V) >> 16, g = (Y - cgu * U - cgv * V) >> 16, b = (Y + cbu * U) >> 16;
			o[4 * x + 0] = (uint8_t)(b < 0 ? 0 : b > 255 ? 255 : b);
			o[4 * x + 1] = (uint8_t)(g < 0 ? 0 : g > 255 ? 255 : g);
			o[4 * x + 2] = (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : r);
			o[4 * x + 3] = 255;
		}
	}
	IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
	/* the decoder reuses its buffers: if a new frame landed while we read this one, the copy is half old, half
	 * new (a tear); keep the previous picture and convert again at the next bind */
	if (IOSurfaceGetSeed(s) != seed)
		return;
	gpuDrain();
	M.texture_replace(t->gpu, 0, 0, 0, w, h, t->yuvBuf, (size_t)w * 4);
	t->yuvSeed = seed;
}

static void
encSetTexture(id self, unsigned st, id texture, NSUInteger index)
{
	if (!encOf(self))
		return;
	struct op2_texture *t = texture ? textureOf(texture) : NULL;
	if (st < 2 && index < 4)
		gTraceTex[st][index] = texture;
	if (t && t->src && t->srcUploaded != gFrameGen)
		textureUploadSource(t);
	if (t && t->yuv && t->iosurface)
		textureUploadYUV(t);
	/* which textures draws sample (each distinct binding once): round g5b-11 has the ASTC wallpaper on the GPU
	 * but not on the screen */
	/* 2026-12-13: op2_trace formats and hashes its line before it drops a repeat; this ran at every bind. The same
	 * numbers are hashed here first, and a binding seen before is not formatted again (one slot per hash: a collision
	 * only formats a line op2_trace then drops). */
	struct op2_encoder *ee = t ? encOf(self) : NULL;
	struct op2_pipeline *pp = ee ? pipelineOf(ee->pipeline) : NULL;
	BOOL fresh = NO;
	if (t) {
		static _Atomic(uint64_t) seen[1024];
		const uint64_t part[] = { st, index, t->width, t->height, t->pixelFormat,
			(t->gpu ? 1u : 0u) | (t->src ? 2u : 0u) | (t->iosurface ? 4u : 0u), pp ? pp->serial : 0 };
		uint64_t h = 14695981039346656037ull;
		for (unsigned i = 0; i < sizeof part / sizeof part[0]; i++)
			h = (h ^ part[i]) * 0x9e3779b97f4a7c15ull, h ^= h >> 32;
		h |= 1;
		fresh = atomic_load_explicit(&seen[(h >> 1) & 1023], memory_order_relaxed) != h;
		if (fresh)
			atomic_store_explicit(&seen[(h >> 1) & 1023], h, memory_order_relaxed);
	}
	if (fresh) {
		op2_trace("X %c%lu %lux%lu fmt %lu %s%s P%u", st ? 'f' : 'v', (unsigned long)index, (unsigned long)t->width,
		          (unsigned long)t->height, (unsigned long)t->pixelFormat, t->gpu ? "gpu" : "cpu",
		          t->src ? " bytes" : t->iosurface ? " iosurface" : "", pp ? pp->serial : 0);
	}
	if (t && !t->gpu)
		op2_log(@"G %s texture %lu (fmt %lu) is not on the GPU: unbound", st ? "fragment" : "vertex",
		        (unsigned long)index, (unsigned long)t->pixelFormat);
	M.set_texture(gMtl, st, (unsigned)index, t ? t->gpu : NULL);
}

static void
encSetVertexTexture(id self, __unused SEL _cmd, id texture, NSUInteger index)
{
	encSetTexture(self, 0, texture, index);
}

static void
encSetFragmentTexture(id self, __unused SEL _cmd, id texture, NSUInteger index)
{
	encSetTexture(self, 1, texture, index);
}

static void
encSetVertexSampler(id self, __unused SEL _cmd, id sampler, NSUInteger index)
{
	if (encOf(self))
		M.set_sampler(gMtl, 0, (unsigned)index, samplerOf(sampler));
}

static void
encSetFragmentSampler(id self, __unused SEL _cmd, id sampler, NSUInteger index)
{
	if (encOf(self))
		M.set_sampler(gMtl, 1, (unsigned)index, samplerOf(sampler));
}

/* private MTLRenderCommandEncoder SPI CA uses for video (YCbCr) layers: texture + sampler in one call.
 * Unimplemented before 2026-11-17: the video texture was never bound and video layers drew black. */
static void
encSetFragmentTextureSampler(id self, SEL _cmd, id texture, NSUInteger tindex, id sampler, NSUInteger sindex)
{
	encSetFragmentTexture(self, _cmd, texture, tindex);
	encSetFragmentSampler(self, _cmd, sampler, sindex);
}

/* the first draws of a process: which pipeline, which buffers, and the first bytes of each (CA's constants) */
static void
traceDraw(struct op2_encoder *e, const char *what)
{
	if (gStat.traced >= 4)
		return;
	unsigned n = ++gStat.traced;
	struct op2_pipeline *p = pipelineOf(e->pipeline);
	op2_trace("D%u %s P%u %s + %s", n, what, p ? p->serial : 0, p ? p->v : "?", p ? p->f : "?");
	for (unsigned st = 0; st < 2; st++)
		for (unsigned i = 0; i < 8; i++) {
			struct op2_buffer *b = e->buf[st][i] ? bufferOf(e->buf[st][i]) : NULL;
			if (!b)
				continue;
			NSUInteger off = e->off[st][i];
			char hx[72];
			op2_trace("D%u %c%u len %lu off %lu %s: %s", n, st ? 'f' : 'v', i, (unsigned long)b->length,
			          (unsigned long)off, b->gpu ? "gpu" : "cpu",
			          off < b->length ? hexOf((const uint8_t *)b->bytes + off, MIN(b->length - off, (NSUInteger)32),
			                                 hx, sizeof hx) : "-");
			/* the stage-in vertex: CA's colours (half4 at 40 and 48) are past the first 32 bytes */
			if (st == 0 && i == 0 && off + 56 <= b->length)
				op2_trace("D%u v0 +32: %s", n, hexOf((const uint8_t *)b->bytes + off + 32, 24, hx, sizeof hx));
		}
}

static void
frameTraceDraw(struct op2_encoder *e, const char *kind, NSUInteger count)
{
	if (gFrameTrace != 1 || gFrameTraceN >= 300)
		return;
	gFrameTraceN++;
	struct op2_pipeline *p = pipelineOf(e->pipeline);
	char tx[80] = "";
	size_t k = 0;
	for (unsigned i = 0; i < 4; i++) {
		struct op2_texture *t = gTraceTex[1][i] ? textureOf(gTraceTex[1][i]) : NULL;
		if (t && k + 1 < sizeof tx)
			k += (size_t)snprintf(tx + k, sizeof tx - k, " t%u=%lux%lu/%lu%s", i, (unsigned long)t->width,
			                      (unsigned long)t->height, (unsigned long)t->pixelFormat,
			                      t->gpu ? "" : "!cpu");
	}
	op2_trace("F%u c%u %s P%u%s n%lu%s", gFrameTraceN, gStat.commits + 1, kind, p ? p->serial : 0,
	          e->drawable ? "" : " SKIP", (unsigned long)count, tx);
}

static void
drawDone(BOOL ok)
{
	gStat.draws++;
	if (!ok) {
		gStat.failed++;
		op2_log(@"G draw failed: %s", M.last_error());
	}
}

static void
encDrawIndexed(id self, __unused SEL _cmd, NSUInteger prim, NSUInteger count, NSUInteger itype, id ibuf,
               NSUInteger ioff, NSUInteger instances)
{
	struct op2_encoder *e = encOf(self);
	if (!e)
		return;
	frameTraceDraw(e, "idx", count);
	if (!e->drawable) {
		gStat.skipped++;
		return;
	}
	struct op2_buffer *ib = ibuf ? bufferOf(ibuf) : NULL;
	if (!ib || !ib->gpu) {
		gStat.skipped++;
		op2_log(@"G indexed draw skipped: the index buffer is not a GPU buffer");
		return;
	}
	traceDraw(e, "indexed");
	drawDone(M.draw_indexed(gMtl, (uint32_t)prim, (uint32_t)count, (uint32_t)itype, ib->gpu, ioff,
	                        (uint32_t)(instances ? instances : 1)));
}

static void
encDrawIndexed1(id self, SEL _cmd, NSUInteger prim, NSUInteger count, NSUInteger itype, id ibuf, NSUInteger ioff)
{
	encDrawIndexed(self, _cmd, prim, count, itype, ibuf, ioff, 1);
}

static void
encDraw(id self, __unused SEL _cmd, NSUInteger prim, NSUInteger start, NSUInteger count, NSUInteger instances)
{
	struct op2_encoder *e = encOf(self);
	if (!e)
		return;
	frameTraceDraw(e, "arr", count);
	if (!e->drawable) {
		gStat.skipped++;
		return;
	}
	traceDraw(e, "arrays");
	drawDone(M.draw(gMtl, (uint32_t)prim, (uint32_t)start, (uint32_t)count, (uint32_t)(instances ? instances : 1)));
}

static void
encDraw1(id self, SEL _cmd, NSUInteger prim, NSUInteger start, NSUInteger count)
{
	encDraw(self, _cmd, prim, start, count, 1);
}

/*
 * 2026-12-17: the encoder calls SystemCheck's census found missing. A missing call was dropped with one `unimpl` line:
 * Maps binds its buffers with setVertexBuffers:offsets:withRange: and drew with none, and an engine's
 * drawIndexedPrimitives:...baseVertex:baseInstance: drew nothing. Indirect arguments are read back on the CPU (the GPU
 * work that writes them is waited for), then drawn as usual.
 */
static struct {
	bool (*draw_base)(op2mtl_device *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
	bool (*draw_indexed_base)(op2mtl_device *, uint32_t, uint32_t, uint32_t, op2mtl_buffer *, size_t, uint32_t, int32_t,
	                          uint32_t);
	void (*set_blend_color)(op2mtl_device *, const float[4]);
	bool (*buffer_read)(op2mtl_device *, op2mtl_buffer *, size_t, size_t, void *);
} EX;

static void
extraLookup(void)
{
	static int looked;
	if (looked || !gMtlHandle)
		return;
	looked = 1;
	EX.draw_base = dlsym(gMtlHandle, "op2mtl_draw_base");
	EX.draw_indexed_base = dlsym(gMtlHandle, "op2mtl_draw_indexed_base");
	EX.set_blend_color = dlsym(gMtlHandle, "op2mtl_set_blend_color");
	EX.buffer_read = dlsym(gMtlHandle, "op2mtl_buffer_read");
}

static BOOL
indirectArgs(id buffer, NSUInteger offset, uint32_t *out, size_t n)
{
	struct op2_buffer *b = buffer ? bufferOf(buffer) : NULL;
	extraLookup();
	if (!b || offset + n > b->length)
		return NO;
	if (b->gpu && EX.buffer_read)
		return EX.buffer_read(gMtl, b->gpu, offset, n, out);
	if (!b->bytes)
		return NO;
	memcpy(out, (const uint8_t *)b->bytes + offset, n);
	return YES;
}

static void
encSetVertexBuffers(id self, __unused SEL _cmd, const id __unsafe_unretained *buffers, const NSUInteger *offsets,
                    NSRange range)
{
	struct op2_encoder *e = encOf(self);
	for (NSUInteger i = 0; e && buffers && i < range.length; i++)
		encBind(e, 0, buffers[i], offsets ? offsets[i] : 0, range.location + i);
}

static void
encSetFragmentBuffers(id self, __unused SEL _cmd, const id __unsafe_unretained *buffers, const NSUInteger *offsets,
                      NSRange range)
{
	struct op2_encoder *e = encOf(self);
	for (NSUInteger i = 0; e && buffers && i < range.length; i++)
		encBind(e, 1, buffers[i], offsets ? offsets[i] : 0, range.location + i);
}

static void
encSetVertexTextures(id self, __unused SEL _cmd, const id __unsafe_unretained *textures, NSRange range)
{
	for (NSUInteger i = 0; textures && i < range.length; i++)
		encSetTexture(self, 0, textures[i], range.location + i);
}

static void
encSetFragmentTextures(id self, __unused SEL _cmd, const id __unsafe_unretained *textures, NSRange range)
{
	for (NSUInteger i = 0; textures && i < range.length; i++)
		encSetTexture(self, 1, textures[i], range.location + i);
}

static void
encSetVertexSamplers(id self, SEL _cmd, const id __unsafe_unretained *samplers, NSRange range)
{
	for (NSUInteger i = 0; samplers && i < range.length; i++)
		encSetVertexSampler(self, _cmd, samplers[i], range.location + i);
}

static void
encSetFragmentSamplers(id self, SEL _cmd, const id __unsafe_unretained *samplers, NSRange range)
{
	for (NSUInteger i = 0; samplers && i < range.length; i++)
		encSetFragmentSampler(self, _cmd, samplers[i], range.location + i);
}

/* the binding's own level-of-detail range (2026-12-18, SystemCheck metal.lod.clamp): op2mtl_sampler_lod gives the
 * sampler with [lo, hi] in place of its descriptor's; an op2mtl without it binds the sampler's own range, as before */
static op2mtl_sampler *
samplerWithLod(id sampler, float lo, float hi)
{
	static op2mtl_sampler *(*lod)(op2mtl_sampler *, float, float);
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		if (gMtlHandle)
			lod = dlsym(gMtlHandle, "op2mtl_sampler_lod");
	});
	op2mtl_sampler *s = samplerOf(sampler);
	return s && lod ? lod(s, lo, hi) : s;
}

static void
encSetVertexSamplerLod(id self, __unused SEL _cmd, id sampler, float lo, float hi, NSUInteger index)
{
	if (encOf(self))
		M.set_sampler(gMtl, 0, (unsigned)index, samplerWithLod(sampler, lo, hi));
}

static void
encSetFragmentSamplerLod(id self, __unused SEL _cmd, id sampler, float lo, float hi, NSUInteger index)
{
	if (encOf(self))
		M.set_sampler(gMtl, 1, (unsigned)index, samplerWithLod(sampler, lo, hi));
}

/* one viewport and one scissor rectangle: the first, which is what a vertex function without viewport index uses */
static void
encSetViewports(id self, SEL _cmd, const MTLViewport *v, NSUInteger count)
{
	if (v && count)
		encSetViewport(self, _cmd, v[0]);
}

static void
encSetScissors(id self, SEL _cmd, const MTLScissorRect *r, NSUInteger count)
{
	if (r && count)
		encSetScissor(self, _cmd, r[0]);
}

static void
encSetBlendColor(id self, __unused SEL _cmd, float r, float g, float b, float a)
{
	extraLookup();
	if (encOf(self) && EX.set_blend_color)
		EX.set_blend_color(gMtl, (const float[4]){ r, g, b, a });
}

static void
encDrawBase(id self, SEL _cmd, NSUInteger prim, NSUInteger start, NSUInteger count, NSUInteger instances,
            NSUInteger baseInstance)
{
	struct op2_encoder *e = encOf(self);
	extraLookup();
	if (!count || !instances)
		return;
	if (!e || !e->drawable || !baseInstance || !EX.draw_base) {
		encDraw(self, _cmd, prim, start, count, instances);
		return;
	}
	drawDone(EX.draw_base(gMtl, (uint32_t)prim, (uint32_t)start, (uint32_t)count, (uint32_t)instances,
	                      (uint32_t)baseInstance));
}

static void
encDrawIndexedBase(id self, SEL _cmd, NSUInteger prim, NSUInteger count, NSUInteger itype, id ibuf, NSUInteger ioff,
                   NSUInteger instances, NSInteger baseVertex, NSUInteger baseInstance)
{
	struct op2_encoder *e = encOf(self);
	struct op2_buffer *ib = ibuf ? bufferOf(ibuf) : NULL;
	extraLookup();
	if (!count || !instances)
		return;
	if (!e || !e->drawable || !ib || !ib->gpu || (!baseVertex && !baseInstance) || !EX.draw_indexed_base) {
		encDrawIndexed(self, _cmd, prim, count, itype, ibuf, ioff, instances);
		return;
	}
	drawDone(EX.draw_indexed_base(gMtl, (uint32_t)prim, (uint32_t)count, (uint32_t)itype, ib->gpu, ioff,
	                              (uint32_t)instances, (int32_t)baseVertex, (uint32_t)baseInstance));
}

static void
encDrawIndirect(id self, SEL _cmd, NSUInteger prim, id buffer, NSUInteger offset)
{
	uint32_t a[4];   /* MTLDrawPrimitivesIndirectArguments: vertex count, instances, first vertex, first instance */
	if (encOf(self) && indirectArgs(buffer, offset, a, sizeof a))
		encDrawBase(self, _cmd, prim, a[2], a[0], a[1], a[3]);
}

static void
encDrawIndexedIndirect(id self, SEL _cmd, NSUInteger prim, NSUInteger itype, id ibuf, NSUInteger ioff, id buffer,
                       NSUInteger offset)
{
	uint32_t a[5];   /* ...Indexed...: index count, instances, first index, base vertex (signed), first instance */
	if (encOf(self) && indirectArgs(buffer, offset, a, sizeof a))
		encDrawIndexedBase(self, _cmd, prim, a[0], itype, ibuf, ioff + (NSUInteger)a[2] * (itype ? 4 : 2), a[1],
		                   (int32_t)a[3], a[4]);
}

static void encNothingV(__unused id self, __unused SEL _cmd) { }
static void encNothing1(__unused id self, __unused SEL _cmd, __unused NSUInteger a) { }
static void encNothing2(__unused id self, __unused SEL _cmd, __unused NSUInteger a, __unused NSUInteger b) { }
static void encNothing3(__unused id self, __unused SEL _cmd, __unused NSUInteger a, __unused NSUInteger b,
                        __unused NSUInteger c) { }
static void encNothing4(__unused id self, __unused SEL _cmd, __unused NSUInteger a, __unused NSUInteger b,
                        __unused NSUInteger c, __unused NSUInteger d) { }

static void
addEncoderExtras(Class E)
{
	static const struct { const char *sel; IMP imp; const char *types; } x[] = {
		{ "setVertexBuffers:offsets:withRange:", (IMP)encSetVertexBuffers, "v@:r^@r^Q{_NSRange=QQ}" },
		{ "setFragmentBuffers:offsets:withRange:", (IMP)encSetFragmentBuffers, "v@:r^@r^Q{_NSRange=QQ}" },
		{ "setVertexTextures:withRange:", (IMP)encSetVertexTextures, "v@:r^@{_NSRange=QQ}" },
		{ "setFragmentTextures:withRange:", (IMP)encSetFragmentTextures, "v@:r^@{_NSRange=QQ}" },
		{ "setVertexSamplerStates:withRange:", (IMP)encSetVertexSamplers, "v@:r^@{_NSRange=QQ}" },
		{ "setFragmentSamplerStates:withRange:", (IMP)encSetFragmentSamplers, "v@:r^@{_NSRange=QQ}" },
		{ "setVertexSamplerState:lodMinClamp:lodMaxClamp:atIndex:", (IMP)encSetVertexSamplerLod, "v@:@ffQ" },
		{ "setFragmentSamplerState:lodMinClamp:lodMaxClamp:atIndex:", (IMP)encSetFragmentSamplerLod, "v@:@ffQ" },
		{ "setViewports:count:", (IMP)encSetViewports, "v@:r^{?=dddddd}Q" },
		{ "setScissorRects:count:", (IMP)encSetScissors, "v@:r^{?=QQQQ}Q" },
		{ "setBlendColorRed:green:blue:alpha:", (IMP)encSetBlendColor, "v@:ffff" },
		{ "drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:", (IMP)encDrawBase, "v@:QQQQQ" },
		{ "drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:baseVertex:baseInstance:",
		  (IMP)encDrawIndexedBase, "v@:QQQ@QQqQ" },
		{ "drawPrimitives:indirectBuffer:indirectBufferOffset:", (IMP)encDrawIndirect, "v@:Q@Q" },
		{ "drawIndexedPrimitives:indexType:indexBuffer:indexBufferOffset:indirectBuffer:indirectBufferOffset:",
		  (IMP)encDrawIndexedIndirect, "v@:QQ@Q@Q" },
		/* resources are always resident and every job runs in order: nothing to do */
		{ "useResource:usage:", (IMP)encNothing2, "v@:@Q" },
		{ "useResource:usage:stages:", (IMP)encNothing3, "v@:@QQ" },
		{ "useResources:count:usage:", (IMP)encNothing3, "v@:r^@QQ" },
		{ "useResources:count:usage:stages:", (IMP)encNothing4, "v@:r^@QQQ" },
		{ "useHeap:", (IMP)encNothing1, "v@:@" },
		{ "useHeap:stages:", (IMP)encNothing2, "v@:@Q" },
		{ "updateFence:afterStages:", (IMP)encNothing2, "v@:@Q" },
		{ "waitForFence:beforeStages:", (IMP)encNothing2, "v@:@Q" },
		{ "setColorStoreAction:atIndex:", (IMP)encNothing2, "v@:QQ" },
		{ "setDepthStoreAction:", (IMP)encNothing1, "v@:Q" },
		{ "setStencilStoreAction:", (IMP)encNothing1, "v@:Q" },
		{ "textureBarrier", (IMP)encNothingV, "v@:" },
	};
	for (unsigned i = 0; i < sizeof x / sizeof x[0]; i++)
		class_addMethod(E, sel_registerName(x[i].sel), x[i].imp, x[i].types);
}

/* after a commit, under gPassLock: see the frame capture comment */
static BOOL
captureOn(void)
{
	/*
	 * Off unless /private/var/tmp/op2capture exists when the process first draws (2026-12-14): the read-back and the
	 * file write happen in the commit, under its locks. Flappy Bird stood still for about 2 s at each of them, twice
	 * in 90 s. Screenshots come from the kernel now (tools/op2remote.py shot).
	 */
	static int on = -1;
	if (on < 0)
		on = access("/private/var/tmp/op2capture", F_OK) == 0;
	return on;
}

static void
captureMaybe(unsigned commit)
{
	if (!captureOn())
		return;
	if (gCapLast && msSince(gCapLast) < 40000)
		return;
	pthread_mutex_lock(&gCapLock);
	op2mtl_texture *t = gCapTex;
	unsigned w = gCapW, h = gCapH;
	if (t && commit != gCapCommit) {
		uint32_t *full = malloc((size_t)w * h * 4);
		unsigned hw = w / 2, hh = h / 2;
		uint32_t *half = malloc((size_t)hw * hh * 4);
		if (full && half && M.texture_read(t, 0, 0, 0, w, h, full, (size_t)w * 4)) {
			/* 2026-12-05: the kernel reads the display surfaces as all zero; what does the GPU's own view hold? */
			unsigned rgb = 0, alpha = 0;
			uint32_t maxv = 0;
			for (unsigned i = 0; i < w * h; i += 16) {
				uint32_t v = full[i];
				if (v & 0x00ffffff)
					rgb++;
				else if (v)
					alpha++;
				if ((v & 0x00ffffff) > maxv)
					maxv = v & 0x00ffffff;
			}
			op2_trace("C capture view: commit %u %ux%u: rgb %u alpha-only %u of %u, max 0x%06x", commit, w, h, rgb,
			          alpha, w * h / 16, maxv);
			for (unsigned y = 0; y < hh; y++)
				for (unsigned x = 0; x < hw; x++)
					half[y * hw + x] = full[(y * 2) * w + x * 2];
			char path[64];
			unsigned n = gCapN++ % 8;
			snprintf(path, sizeof path, "/private/var/tmp/op2cap-%u.bgra", n);
			FILE *f = fopen(path, "wb");
			if (f) {
				uint32_t hdr[4] = { 0x4332504f /* "OP2C" */, hw, hh, commit };
				fwrite(hdr, 1, sizeof hdr, f);
				fwrite(half, 4, (size_t)hw * hh, f);
				fflush(f);
				fsync(fileno(f));
				fclose(f);
				op2_trace("C capture %u: commit %u, %ux%u -> %s", n, commit, hw, hh, path);
			} else {
				op2_trace("C capture: cannot write %s (errno %d)", path, errno);
			}
		} else {
			op2_trace("C capture: read-back failed (%s)", full && half ? M.last_error() : "no memory");
		}
		free(full);
		free(half);
		gCapCommit = commit;
		gCapLast = mach_absolute_time();
	}
	pthread_mutex_unlock(&gCapLock);
}

/*
 * RUNNING AHEAD (2026-12-17). Every commit used to wait for the GPU, so a game's frame cost its CPU time plus its GPU time
 * (6 to 10 ms of 16.7). Now a command buffer that presents a drawable is not waited for: the app goes on with its next
 * frame, and the completion queue waits, presents the drawable and runs the handlers, in commit order.
 * What keeps that safe:
 *  - nothing tells backboardd when the GPU is done with a surface, so a drawable is presented only after its fence;
 *  - a commit waits as before when it presents nothing, or when anything encoded since the last commit wrote another
 *    surface than the one presented (mayRunAhead): nobody is told when that one is ready;
 *  - one frame ahead (op2nowait=2: two): a commit first waits for the frame before it, so two frames' work is
 *    never queued at once, and backboardd's jobs wait for at most one;
 *  - whatever the CPU does to a texture or buffer through op2mtl (uploads, read-back, blits) first waits for all the
 *    work committed (gpuDrain), as it found things before. What an app writes into `contents` itself is its own to pace
 *    with completion handlers, as Metal says;
 *  - a freed texture or buffer the GPU still uses: freedreno reuses its memory only once the fence passed, and the
 *    kernel waits for the fence before it unmaps one (OP2GPUUserClient::releaseBuffer).
 * Off (every commit waits): boot-arg op2nowait=0, OP2METAL_WAIT=1 in the environment, or a file /usr/local/lib/op2metal.wait
 * when the process starts. Never on in backboardd and SpringBoard.
 */
static pthread_mutex_t gAheadLock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t gAheadFence[2];              /* the last two frames not waited for, the newest first; 0: none */
static _Atomic uint64_t gAheadLast, gAheadDone;   /* the newest fence of that kind, and the newest known to have passed */
static void *gWritten[4];                    /* surfaces (IOSurfaceRef, compared only) written since the last commit */
static unsigned gWrittenN;                   /* 5: more than fit */
static unsigned gAheadN;                     /* under gAheadLock: frames that ran ahead, and their time from commit to done */
static double gAheadMs;

static void
aheadPassed(uint64_t fence)
{
	uint64_t was = atomic_load(&gAheadDone);
	while (was < fence && !atomic_compare_exchange_weak(&gAheadDone, &was, fence))
		;
}

/* until the GPU has done everything that was committed without waiting; costs nothing when there is nothing */
static void
gpuDrain(void)
{
	uint64_t f = atomic_load(&gAheadLast);
	if (!f || f <= atomic_load(&gAheadDone))
		return;
	M.wait(gMtl, f, 2000000000ull);
	aheadPassed(f);   /* after 2 s too: the kernel restarted the GPU and dropped its work, or is about to */
}

/* the surface a texture (or a view of one) is made of; NULL for ordinary textures */
static void *
surfaceOf(id texture)
{
	for (int depth = 0; texture && depth < 8; depth++) {
		struct op2_texture *t = textureOf(texture);
		if (!t)
			return NULL;
		if (t->iosurface)
			return t->iosurface;
		texture = t->parent;
	}
	return NULL;
}

/* for every texture the GPU writes: under the pass lock, or after a blit (if a commit comes in between, the surface is
 * counted once too often, which only makes a commit wait) */
static void
surfaceWritten(id texture)
{
	void *s = gNoWait ? surfaceOf(texture) : NULL;
	if (!s)
		return;
	pthread_mutex_lock(&gAheadLock);
	unsigned i = 0;
	while (i < gWrittenN && i < 4 && gWritten[i] != s)
		i++;
	if (i == gWrittenN) {
		if (i < 4)
			gWritten[i] = s;
		gWrittenN = i + 1;
	}
	pthread_mutex_unlock(&gAheadLock);
}

/* may this commit leave the GPU to it? The only surface written since the last commit is the one `drawable` presents. */
static BOOL
mayRunAhead(id drawable)
{
	if (!drawable || captureOn() || ![drawable respondsToSelector:@selector(texture)] ||
	    ![drawable respondsToSelector:@selector(present)])
		return NO;
	pthread_mutex_lock(&gAheadLock);
	void *s = gWrittenN == 1 ? gWritten[0] : NULL;
	pthread_mutex_unlock(&gAheadLock);
	if (!s || surfaceOf([(id<CAMetalDrawable>)drawable texture]) != s)
		return NO;
	/* presented with the caller's CoreAnimation transaction: on its thread, before commit returns, as before */
	if ([drawable respondsToSelector:@selector(layer)]) {
		id layer = [(id<CAMetalDrawable>)drawable layer];
		if ([layer respondsToSelector:@selector(presentsWithTransaction)] && [(CAMetalLayer *)layer presentsWithTransaction])
			return NO;
	}
	return YES;
}

/* on the completion queue: wait for a frame that ran ahead */
static void
gpuFinished(uint64_t fence, uint64_t since)
{
	BOOL done = M.wait(gMtl, fence, 2000000000ull);
	aheadPassed(fence);
	pthread_mutex_lock(&gAheadLock);
	gAheadN++;
	gAheadMs += msSince(since);
	pthread_mutex_unlock(&gAheadLock);
	if (!done)
		op2_trace("G command buffer: the GPU did not finish in 2 s (fence %llu, not waited for at commit)", fence);
}

/*
 * A command buffer with GPU work: flush it to the GPU, and with `wait` stay until the GPU is done (its handlers run after
 * this, and the caller may read or reuse everything). Without: see above. The stats line reports the time spent in here.
 */
static void
gpuCommit(BOOL wait, uint64_t *fenceOut)
{
	uint64_t t0 = mach_absolute_time();
	if (!wait) {
		/* one frame ahead, not more. Before the pass lock: another thread may encode meanwhile. */
		pthread_mutex_lock(&gAheadLock);
		uint64_t before = gAheadFence[gNoWait >= 2 ? 1 : 0];
		pthread_mutex_unlock(&gAheadLock);
		if (before > atomic_load(&gAheadDone)) {
			M.wait(gMtl, before, 2000000000ull);
			aheadPassed(before);
		}
	}
	pthread_mutex_lock(&gPassLock);
	busyBegin(wait ? "commit + wait" : "commit");
	uint64_t fence = M.commit(gMtl);
	pthread_mutex_lock(&gAheadLock);
	gWrittenN = 0;
	if (!wait && fence) {
		gAheadFence[1] = gAheadFence[0];
		gAheadFence[0] = fence;
		atomic_store(&gAheadLast, fence);
	}
	pthread_mutex_unlock(&gAheadLock);
	if (fenceOut)
		*fenceOut = fence;
	BOOL done = wait ? M.wait(gMtl, fence, 2000000000ull) : NO;
	if (wait)
		aheadPassed(fence);   /* one ring: everything before it is done as well */
	busyEnd();
	double ms = msSince(t0);
	gStat.commits++;
	gCommitsSeen = gStat.commits;
	gFrameGen++;
	gStat.waitMs += ms;
	if (ms > gStat.maxMs)
		gStat.maxMs = ms;
	if (wait && !done)
		op2_log(@"G command buffer: the GPU did not finish in 2 s (fence %llu)", fence);
	if (gStat.commits == 1 || (gStat.commits % 300 == 0 && gStat.reports < 40)) {
		gStat.reports++;
		char line[128];
		int k = snprintf(line, sizeof line, "M %s: S %u commits, %u draws (%u failed, %u skipped), GPU %.1f ms avg %.1f max",
		                 getprogname(), gStat.commits, gStat.draws, gStat.failed, gStat.skipped,
		                 gStat.waitMs / gStat.commits, gStat.maxMs);
		pthread_mutex_lock(&gAheadLock);
		if (gAheadN && k > 0 && (size_t)k < sizeof line)   /* "GPU" above is then the time commit took; this is the GPU's */
			snprintf(line + k, sizeof line - (size_t)k, "; %u ahead %.1f", gAheadN, gAheadMs / gAheadN);
		pthread_mutex_unlock(&gAheadLock);
		kernelLog(line);
		gStat.maxMs = 0;
	}
	/* from 45 s after the first GPU commit: earlier frames are the white boot screen (rounds fable-16..18), and an
	 * idle lock screen commits about once a minute, so a commit count never got there (round fable-19) */
	static uint64_t sFirstCommitAt;
	if (!sFirstCommitAt)
		sFirstCommitAt = mach_absolute_time();
	/* from commit 1000: the home screen with its dock (round fable-27 was there by commit 1282) */
	if (gFrameTraceOn == 1 && gFrameTrace == 2 && gFrameTraceN == 0 && gStat.commits >= 5) {   /* 2026-12-05: was 1000; early iOS 15 frames are already empty */
		gFrameTraceOn = 2;
		gFrameTrace = 1;   /* from the next command buffer on */
	}
	/* round fable-24: every draw from the first commit on, until 300 are logged */
	if (gFrameTrace == 1 && gFrameTraceN >= 300) {
		gFrameTrace = 2;
		op2_trace("F end: 300 draws by commit %u, %u skipped", gStat.commits, gStat.skipped);
	}
	if (done && msSince(sFirstCommitAt) > 45000)
		captureMaybe(gStat.commits);
	pthread_mutex_unlock(&gPassLock);
}

/*
 * newTextureLayoutWithDescriptor:isHeapOrBufferBacked: (rounds fable-30/31: SpringBoard calls it, our forwarder answered
 * nil, and SpringBoard crashed on a NULL right after preparing a full-screen wallpaper surface). A layout object that
 * answers what Apple's would: the bytes the texture takes, its alignment and row pitch. Anything else it is asked goes
 * to the forwarder (zero, and an `unimpl -[OP2MetalTextureLayout ...]` line), so a missing answer shows by name.
 */
static Class gLayoutClass;
struct op2_layout { NSUInteger size, align, bpr; };

static void layoutFree(void *s) { free(s); }
static void layoutDealloc(__unsafe_unretained id self, SEL _cmd) { deallocWith(self, _cmd, gLayoutClass, layoutFree); }
static struct op2_layout *layoutOf(id self) { void **slot = stateOf(self); return slot ? (struct op2_layout *)*slot : NULL; }
static NSUInteger layoutSize(id self, __unused SEL _cmd) { struct op2_layout *l = layoutOf(self); return l ? l->size : 0; }
static NSUInteger layoutAlign(id self, __unused SEL _cmd) { struct op2_layout *l = layoutOf(self); return l ? l->align : 16384; }
static NSUInteger layoutBpr(id self, __unused SEL _cmd) { struct op2_layout *l = layoutOf(self); return l ? l->bpr : 0; }

OP2_RETURNS_RETAINED static id
deviceNewTextureLayout(__unused id self, __unused SEL _cmd, MTLTextureDescriptor *d, __unused BOOL heapOrBuffer)
{
	if (!gLayoutClass || !d)
		return nil;
	id o = [[gLayoutClass alloc] init];
	struct op2_layout *l = calloc(1, sizeof *l);
	void **slot = stateOf(o);
	if (!l || !slot) {
		free(l);
		return o;
	}
	unsigned bw, bh, bb;
	formatBlock(d.pixelFormat, &bw, &bh, &bb);
	NSUInteger w = d.width ? d.width : 1, h = d.height ? d.height : 1, levels = d.mipmapLevelCount ? d.mipmapLevelCount : 1;
	NSUInteger layers = (d.arrayLength ? d.arrayLength : 1) * (d.textureType == MTLTextureTypeCube ? 6 : 1) *
	                    (d.depth ? d.depth : 1);
	l->bpr = (((w + bw - 1) / bw) * bb + 63) & ~(NSUInteger)63;
	NSUInteger total = 0;
	for (NSUInteger m = 0; m < levels; m++) {
		NSUInteger mw = MAX(w >> m, 1), mh = MAX(h >> m, 1);
		NSUInteger rb = (((mw + bw - 1) / bw) * bb + 63) & ~(NSUInteger)63;
		total += rb * ((mh + bh - 1) / bh);
	}
	l->align = 16384;
	l->size = ((total * layers) + 16383) & ~(NSUInteger)16383;
	*slot = l;
	op2_log(@"G texture layout %lux%lu fmt %lu: %lu bytes, row %lu", (unsigned long)w, (unsigned long)h,
	        (unsigned long)d.pixelFormat, (unsigned long)l->size, (unsigned long)l->bpr);
	return o;
}

/* ---- Device Property Providers ---- */
static id
deviceName(__unused id self, __unused SEL _cmd)
{
	return @"OnePlus 2 Adreno 430 (OP2Metal)";
}

static unsigned long long
deviceRegistryID(__unused id self, __unused SEL _cmd)
{
	return 0x00018994ULL;
}

static unsigned long long
deviceMaxBufferLength(__unused id self, __unused SEL _cmd)
{
	return 256ULL * 1024 * 1024; /* 256 MB */
}

static MTLSize
deviceMaxThreadsPerThreadgroup(__unused id self, __unused SEL _cmd)
{
	return MTLSizeMake(1024, 1024, 1024);
}

static NSUInteger
deviceFeatureProfile(__unused id self, __unused SEL _cmd)
{
	/*
	 * Return 1: Claims Apple1, Apple2, and Common1.
	 * Required for MPSDevice::GetMPSDevice and MPSKernel during SpringBoard init!
	 */
	return 1;
}

static BOOL
deviceSupportsFamily(__unused id self, __unused SEL _cmd, NSUInteger family)
{
	/* Claim Apple1 (1001), Apple2 (1002), Common1 (3001), Common2 (3002) */
	if (family == 1001 || family == 1002 || family == 3001 || family == 3002) {
		return YES;
	}
	return NO;
}

static unsigned long long
deviceIOSurfaceAlignment(__unused id self, __unused SEL _cmd)
{
	/* 64 until 2026-12-17. QuartzCore (WindowServer::IOSurface::check_alignment) drops a surface whose rows are not a
	 * multiple of this. SpringBoard's App Library background is UIKit's createIOSurfaceWithContextIds: 1080 x 4 = 4320
	 * bytes a row, a multiple of 32 only, so nothing was drawn into it (black). op2mtl takes 32 (odd_row). */
	return 32ULL;
}

static NSUInteger
deviceMaxTextureDimension2D(__unused id self, __unused SEL _cmd)
{
	return 8192;
}

static NSUInteger
deviceMaxTextureDimension3D(__unused id self, __unused SEL _cmd)
{
	return 2048;
}

static NSUInteger
deviceMaxColorAttachments(__unused id self, __unused SEL _cmd)
{
	return 8;
}

static BOOL
deviceYes(__unused id self, __unused SEL _cmd)
{
	return YES;
}

static BOOL
deviceNo(__unused id self, __unused SEL _cmd)
{
	return NO;
}

static unsigned long long
deviceNoDedicatedMemory(__unused id self, __unused SEL _cmd)
{
	return 0;
}

static unsigned long long
deviceSharedMemory(__unused id self, __unused SEL _cmd)
{
	return 4096ULL * 1024 * 1024; /* 4GB LPDDR4 unified memory */
}

static BOOL
deviceSupportsFeatureSet(__unused id self, __unused SEL _cmd, unsigned long featureSet)
{
	/* Claim support for iOS GPUFamily1_v1 (0) through GPUFamily3_v2 (5), and Common1_v1 (8) */
	return (featureSet <= 5 || featureSet == 8);
}

/* ---- Compute (2026-12-08) ----
 * SystemCheck's Metal tab: every kernel test failed with "no compute encoder" (the command buffer had no
 * computeCommandEncoder, and newComputePipelineStateWithFunction: made an empty stub). op2mtl runs kernels on the
 * Adreno (op2mtl_kernel_new / op2mtl_dispatch, looked up one by one: an older op2mtl.dylib simply has no compute). */
static struct {
	op2mtl_kernel *(*kernel_new)(op2mtl_device *, const struct op2mtl_function *);
	void (*kernel_free)(op2mtl_kernel *);
	unsigned (*kernel_max_threads)(op2mtl_kernel *);
	unsigned (*kernel_static_threadgroup_bytes)(op2mtl_kernel *);
	bool (*dispatch)(op2mtl_device *, op2mtl_kernel *, const uint32_t[3], const uint32_t[3]);
	/* (optional: an older op2mtl.dylib has none, and its kernels then get no threadgroup lengths) */
	bool (*dispatch_threads)(op2mtl_device *, op2mtl_kernel *, const uint32_t[3], const uint32_t[3], const uint32_t *,
	                         unsigned);
	bool (*dispatch_tg)(op2mtl_device *, op2mtl_kernel *, const uint32_t[3], const uint32_t[3], const uint32_t *,
	                    unsigned);
} K;
static BOOL gHaveCompute;
static Class gComputePipelineClass;
static Class gComputeEncoderClass;

static void
computeLookup(void)
{
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		if (!mtl() || !gMtlHandle)
			return;
		K.kernel_new = dlsym(gMtlHandle, "op2mtl_kernel_new");
		K.kernel_free = dlsym(gMtlHandle, "op2mtl_kernel_free");
		K.kernel_max_threads = dlsym(gMtlHandle, "op2mtl_kernel_max_threads");
		K.kernel_static_threadgroup_bytes = dlsym(gMtlHandle, "op2mtl_kernel_static_threadgroup_bytes");
		K.dispatch = dlsym(gMtlHandle, "op2mtl_dispatch");
		K.dispatch_tg = dlsym(gMtlHandle, "op2mtl_dispatch_tg");
		K.dispatch_threads = dlsym(gMtlHandle, "op2mtl_dispatch_threads");
		gHaveCompute = K.kernel_new && K.kernel_free && K.kernel_max_threads && K.kernel_static_threadgroup_bytes &&
		               K.dispatch;
		if (!gHaveCompute)
			op2_trace("G op2mtl has no compute (older op2mtl.dylib): no compute encoders");
	});
}

struct op2_kernel {
	op2mtl_kernel *gpu;     /* NULL: did not compile (logged) */
	char name[64];
	unsigned serial;
	NSString *label;
};

static void
kernelPipelineFree(void *state)
{
	struct op2_kernel *k = state;
	if (k->gpu)
		K.kernel_free(k->gpu);
	k->label = nil;
	free(k);
}

static void
computePipelineDealloc(__unsafe_unretained id self, SEL _cmd)
{
	deallocWith(self, _cmd, gComputePipelineClass, kernelPipelineFree);
}

static struct op2_kernel *
kernelOf(id p)
{
	void **slot = p ? stateOf(p) : NULL;
	return slot ? (struct op2_kernel *)*slot : NULL;
}

/* nil (and the error) when the function will not run here: Metal's contract, which apps check */
static id
computePipelineMake(id function, NSError **error)
{
	computeLookup();
	struct op2mtl_function fn;
	memset(&fn, 0, sizeof fn);
	char name[64] = "?";
	const char *why = NULL;
	struct op2_kernel *k = NULL;
	if (!gHaveCompute || gComputePipelineClass == Nil)
		why = "this GPU driver has no compute";
	else if (!fillFunction(&fn, function, name, sizeof name))
		why = "the function is not on the GPU";
	else {
		k = calloc(1, sizeof *k);
		static unsigned serial;
		k->serial = ++serial;
		strlcpy(k->name, name, sizeof k->name);
		busyBegin("kernel_new");
		k->gpu = K.kernel_new(gMtl, &fn);
		busyEnd();
		op2_trace("K%u %s %s%s%.90s", k->serial, name, k->gpu ? "ok" : "FAILED", k->gpu ? "" : ": ",
		          k->gpu ? "" : M.last_error());
		if (!k->gpu) {
			why = M.last_error();
			free(k);
			k = NULL;
		}
	}
	if (!k) {
		if (error)
			*error = [NSError errorWithDomain:@"MTLComputePipelineErrorDomain" code:1 userInfo:@{
				NSLocalizedDescriptionKey: [NSString stringWithFormat:@"OP2Metal: compute pipeline for %s: %s", name,
				                            why ? why : "?"] }];
		return nil;
	}
	id p = [[gComputePipelineClass alloc] init];
	void **slot = stateOf(p);
	if (!slot) {
		kernelPipelineFree(k);
		return nil;
	}
	*slot = k;
	return p;
}

OP2_RETURNS_RETAINED static id
deviceNewComputePipeline(__unused id self, __unused SEL _cmd, id function, NSError **error)
{
	return computePipelineMake(function, error);
}

OP2_RETURNS_RETAINED static id
deviceNewComputePipelineReflection(__unused id self, __unused SEL _cmd, id function, __unused NSUInteger options,
                                   id *reflection, NSError **error)
{
	if (reflection)
		*reflection = nil;
	return computePipelineMake(function, error);
}

OP2_RETURNS_RETAINED static id
deviceNewComputePipelineDescriptor(__unused id self, __unused SEL _cmd, id descriptor, __unused NSUInteger options,
                                   id *reflection, NSError **error)
{
	if (reflection)
		*reflection = nil;
	id fn = [descriptor respondsToSelector:@selector(computeFunction)] ? [descriptor computeFunction] : nil;
	return computePipelineMake(fn, error);
}

static void
deviceNewComputePipelineAsync(__unused id self, __unused SEL _cmd, id function, void (^handler)(id, NSError *))
{
	NSError *error = nil;
	id p = computePipelineMake(function, &error);
	if (handler)
		handler(p, error);
}

static void
deviceNewComputePipelineReflectionAsync(__unused id self, __unused SEL _cmd, id function,
                                        __unused NSUInteger options, void (^handler)(id, id, NSError *))
{
	NSError *error = nil;
	id p = computePipelineMake(function, &error);
	if (handler)
		handler(p, nil, error);
}

static NSUInteger
computePipelineMaxThreads(id self, __unused SEL _cmd)
{
	struct op2_kernel *k = kernelOf(self);
	return k && k->gpu ? K.kernel_max_threads(k->gpu) : 0;
}

static NSUInteger
computePipelineExecutionWidth(__unused id self, __unused SEL _cmd)
{
	return 32;   /* an Adreno 430 wave: 32 fibers at full precision on A4xx */
}

static NSUInteger
computePipelineStaticMemory(id self, __unused SEL _cmd)
{
	struct op2_kernel *k = kernelOf(self);
	return k && k->gpu ? K.kernel_static_threadgroup_bytes(k->gpu) : 0;
}

static id
computePipelineLabel(id self, __unused SEL _cmd)
{
	struct op2_kernel *k = kernelOf(self);
	return k ? k->label : nil;
}

static BOOL
computePipelineNo(__unused id self, __unused SEL _cmd)
{
	return NO;
}

/* the encoder: one at a time on the device's one Gallium context, like a render pass (gPassLock until endEncoding) */
struct op2_cenc {
	BOOL gpu;                 /* holds gPassLock; every call below is a no-op otherwise */
	__unsafe_unretained id pipeline;
	__unsafe_unretained id buf[OP2MTL_MAX_BUFFERS];
	unsigned dispatches;
	/* setThreadgroupMemoryLength:atIndex:, encoder state like the buffers: kept across pipelines, and each dispatch
	 * lays the kernel's [[threadgroup(n)]] arguments out from it (op2mtl_dispatch_tg) */
	uint32_t tg_len[OP2MTL_MAX_THREADGROUP_ARGS];
	unsigned num_tg;          /* highest index set + 1 */
};

static void
cencClose(struct op2_cenc *e)
{
	if (e && e->gpu) {
		busyEnd();
		e->gpu = NO;
		pthread_mutex_unlock(&gPassLock);
	}
}

static void
cencFree(void *state)
{
	cencClose(state);
	free(state);
}

static void
computeEncoderDealloc(__unsafe_unretained id self, SEL _cmd)
{
	deallocWith(self, _cmd, gComputeEncoderClass, cencFree);
}

static struct op2_cenc *
cencOf(id self)
{
	void **slot = stateOf(self);
	struct op2_cenc *e = slot ? (struct op2_cenc *)*slot : NULL;
	return e && e->gpu ? e : NULL;
}

static id
commandBufferComputeEncoder(id self, __unused SEL _cmd)
{
	computeLookup();
	if (gComputeEncoderClass == Nil || !gHaveCompute)
		return nil;
	id enc = [[gComputeEncoderClass alloc] init];
	struct op2_cenc *e = calloc(1, sizeof *e);
	void **slot = stateOf(enc);
	if (!e || !slot) {
		free(e);
		return enc;
	}
	*slot = e;
	if (!passLock("compute")) {
		gStat.skipped++;
		return enc;
	}
	busyBegin("a compute pass");
	e->gpu = YES;
	void **cslot = stateOf(self);
	struct op2_cmd_buf *cb = cslot ? (struct op2_cmd_buf *)*cslot : NULL;
	if (cb)
		cb->work = YES;
	return enc;
}

static id
commandBufferComputeEncoderType(id self, SEL _cmd, __unused NSUInteger dispatchType)
{
	return commandBufferComputeEncoder(self, _cmd);   /* concurrent or serial: one context, serial */
}

static id
commandBufferComputeEncoderDescriptor(id self, SEL _cmd, __unused id descriptor)
{
	return commandBufferComputeEncoder(self, _cmd);
}

static void
computeEndEncoding(id self, SEL _cmd)
{
	void **slot = stateOf(self);
	cencClose(slot ? (struct op2_cenc *)*slot : NULL);
	struct objc_super sup = { self, class_getSuperclass(gComputeEncoderClass) };
	if (class_respondsToSelector(class_getSuperclass(gComputeEncoderClass), _cmd))
		((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, _cmd);
}

static void
cencSetPipeline(id self, __unused SEL _cmd, id pipeline)
{
	struct op2_cenc *e = cencOf(self);
	if (e)
		e->pipeline = pipeline;
}

static void
cencBind(struct op2_cenc *e, id buffer, NSUInteger offset, NSUInteger index)
{
	if (index >= OP2MTL_MAX_BUFFERS)
		return;
	e->buf[index] = buffer;
	struct op2_buffer *b = buffer ? bufferOf(buffer) : NULL;
	if (!b) {
		M.set_buffer(gMtl, OP2MTL_STAGE_COMPUTE, (unsigned)index, NULL, 0);
	} else if (b->gpu) {
		M.set_buffer(gMtl, OP2MTL_STAGE_COMPUTE, (unsigned)index, b->gpu, offset);
	} else if (offset < b->length) {
		/* CPU memory: the kernel reads a copy, and what it writes there is lost */
		static unsigned said;
		if (said++ < 5)
			op2_log(@"G compute buffer %lu is CPU memory: copied at bind", (unsigned long)index);
		M.set_bytes(gMtl, OP2MTL_STAGE_COMPUTE, (unsigned)index, (const uint8_t *)b->bytes + offset, b->length - offset);
	}
}

static void
cencSetBuffer(id self, __unused SEL _cmd, id buffer, NSUInteger offset, NSUInteger index)
{
	struct op2_cenc *e = cencOf(self);
	if (e)
		cencBind(e, buffer, offset, index);
}

static void
cencSetBuffers(id self, __unused SEL _cmd, const id __unsafe_unretained *buffers, const NSUInteger *offsets,
               NSRange range)
{
	struct op2_cenc *e = cencOf(self);
	for (NSUInteger i = 0; e && buffers && i < range.length; i++)
		cencBind(e, buffers[i], offsets ? offsets[i] : 0, range.location + i);
}

static void
cencSetBufferOffset(id self, __unused SEL _cmd, NSUInteger offset, NSUInteger index)
{
	struct op2_cenc *e = cencOf(self);
	if (!e || index >= OP2MTL_MAX_BUFFERS)
		return;
	struct op2_buffer *b = e->buf[index] ? bufferOf(e->buf[index]) : NULL;
	if (b && b->gpu)
		M.set_buffer_offset(gMtl, OP2MTL_STAGE_COMPUTE, (unsigned)index, offset);
	else if (b)
		cencBind(e, e->buf[index], offset, index);
}

static void
cencSetBytes(id self, __unused SEL _cmd, const void *bytes, NSUInteger length, NSUInteger index)
{
	struct op2_cenc *e = cencOf(self);
	if (!e || index >= OP2MTL_MAX_BUFFERS)
		return;
	e->buf[index] = nil;
	M.set_bytes(gMtl, OP2MTL_STAGE_COMPUTE, (unsigned)index, bytes, length);
}

static void
cencSetTexture(id self, __unused SEL _cmd, id texture, NSUInteger index)
{
	if (!cencOf(self))
		return;
	struct op2_texture *t = texture ? textureOf(texture) : NULL;
	if (t && t->src && t->srcUploaded != gFrameGen)
		textureUploadSource(t);
	if (t && t->yuv && t->iosurface)
		textureUploadYUV(t);
	if (t && !t->gpu)
		op2_log(@"G compute texture %lu (fmt %lu) is not on the GPU: unbound", (unsigned long)index,
		        (unsigned long)t->pixelFormat);
	surfaceWritten(texture);   /* it may be */
	M.set_texture(gMtl, OP2MTL_STAGE_COMPUTE, (unsigned)index, t ? t->gpu : NULL);
}

static void
cencSetTextures(id self, SEL _cmd, const id __unsafe_unretained *textures, NSRange range)
{
	for (NSUInteger i = 0; textures && i < range.length; i++)
		cencSetTexture(self, _cmd, textures[i], range.location + i);
}

static void
cencSetSampler(id self, __unused SEL _cmd, id sampler, NSUInteger index)
{
	if (cencOf(self))
		M.set_sampler(gMtl, OP2MTL_STAGE_COMPUTE, (unsigned)index, samplerOf(sampler));
}

static void
cencSetSamplers(id self, SEL _cmd, const id __unsafe_unretained *samplers, NSRange range)
{
	for (NSUInteger i = 0; samplers && i < range.length; i++)
		cencSetSampler(self, _cmd, samplers[i], range.location + i);
}

/* setSamplerState:lodMinClamp:lodMaxClamp:atIndex: was not answered ("unimpl", SystemCheck metal.lod.clamp) */
static void
cencSetSamplerLod(id self, __unused SEL _cmd, id sampler, float lo, float hi, NSUInteger index)
{
	if (cencOf(self))
		M.set_sampler(gMtl, OP2MTL_STAGE_COMPUTE, (unsigned)index, samplerWithLod(sampler, lo, hi));
}

static void
cencSetSamplersLod(id self, SEL _cmd, const id __unsafe_unretained *samplers, const float *lo, const float *hi,
                   NSRange range)
{
	for (NSUInteger i = 0; samplers && lo && hi && i < range.length; i++)
		cencSetSamplerLod(self, _cmd, samplers[i], lo[i], hi[i], range.location + i);
}

static void
cencDispatchGroups(id self, __unused SEL _cmd, MTLSize groups, MTLSize threads)
{
	struct op2_cenc *e = cencOf(self);
	struct op2_kernel *k = e ? kernelOf(e->pipeline) : NULL;
	if (!e)
		return;
	if (!k || !k->gpu) {
		gStat.failed++;
		return;
	}
	uint32_t g[3] = { (uint32_t)groups.width, (uint32_t)groups.height, (uint32_t)groups.depth };
	uint32_t t[3] = { (uint32_t)threads.width, (uint32_t)threads.height, (uint32_t)threads.depth };
	if (!(K.dispatch_tg ? K.dispatch_tg(gMtl, k->gpu, g, t, e->tg_len, e->num_tg) : K.dispatch(gMtl, k->gpu, g, t))) {
		gStat.failed++;
		static unsigned said;
		if (said++ < 20)
			op2_trace("K%u %s dispatch FAILED: %.90s", k->serial, k->name, M.last_error());
		return;
	}
	e->dispatches++;
}

/* dispatchThreads: a grid that is not a multiple of the group. 2026-12-19: op2mtl_dispatch_threads runs the edge
 * groups smaller, as Metal's non-uniform threadgroups (SystemCheck metal.dispatch.nonuniform{,.grid}); an older op2mtl
 * rounds the grid up to whole groups, as before (Metal kernels written for non-uniform groups do not check bounds) */
static void
cencDispatchThreads(id self, SEL _cmd, MTLSize grid, MTLSize threads)
{
	struct op2_cenc *e = cencOf(self);
	if (!e || !threads.width || !threads.height || !threads.depth)
		return;
	struct op2_kernel *kk = kernelOf(e->pipeline);
	if (K.dispatch_threads && kk && kk->gpu) {
		if (!grid.width || !grid.height || !grid.depth)
			return;
		uint32_t g[3] = { (uint32_t)grid.width, (uint32_t)grid.height, (uint32_t)grid.depth };
		uint32_t t[3] = { (uint32_t)threads.width, (uint32_t)threads.height, (uint32_t)threads.depth };
		if (!K.dispatch_threads(gMtl, kk->gpu, g, t, e->tg_len, e->num_tg)) {
			gStat.failed++;
			static unsigned said;
			if (said++ < 20)
				op2_trace("K%u %s dispatch FAILED: %.90s", kk->serial, kk->name, M.last_error());
			return;
		}
		e->dispatches++;
		return;
	}
	MTLSize groups = MTLSizeMake((grid.width + threads.width - 1) / threads.width,
	                             (grid.height + threads.height - 1) / threads.height,
	                             (grid.depth + threads.depth - 1) / threads.depth);
	if (grid.width % threads.width || grid.height % threads.height || grid.depth % threads.depth) {
		struct op2_kernel *k = kernelOf(e->pipeline);
		static unsigned said;
		if (k && said++ < 10)
			op2_trace("K%u %s: grid %lux%lux%lu not whole groups of %lux%lux%lu: rounded up", k->serial, k->name,
			          (unsigned long)grid.width, (unsigned long)grid.height, (unsigned long)grid.depth,
			          (unsigned long)threads.width, (unsigned long)threads.height, (unsigned long)threads.depth);
	}
	cencDispatchGroups(self, _cmd, groups, threads);
}

static void
cencDispatchIndirect(id self, SEL _cmd, id buffer, NSUInteger offset, MTLSize threads)
{
	uint32_t a[3];   /* MTLDispatchThreadgroupsIndirectArguments */
	if (cencOf(self) && indirectArgs(buffer, offset, a, sizeof a) && a[0] && a[1] && a[2])
		cencDispatchGroups(self, _cmd, MTLSizeMake(a[0], a[1], a[2]), threads);
}

static void
cencNothing(__unused id self, __unused SEL _cmd)
{
}

static void
cencNothingQ(__unused id self, __unused SEL _cmd, __unused NSUInteger a)
{
}

static void
cencNothingIdQ(__unused id self, __unused SEL _cmd, __unused id a, __unused NSUInteger b)
{
}

/* the length of [[threadgroup(index)]] for the dispatches after it; Metal wants a multiple of 16, and op2mtl rounds
 * up what is not */
static void
cencSetThreadgroupMemoryLength(id self, __unused SEL _cmd, NSUInteger length, NSUInteger index)
{
	struct op2_cenc *e = cencOf(self);
	if (!e)
		return;
	if (index >= OP2MTL_MAX_THREADGROUP_ARGS || length > UINT32_MAX) {
		static unsigned said;
		if (said++ < 10)
			op2_trace("K setThreadgroupMemoryLength:%lu atIndex:%lu: past what is served (%u indices)",
			          (unsigned long)length, (unsigned long)index, OP2MTL_MAX_THREADGROUP_ARGS);
		return;
	}
	e->tg_len[index] = (uint32_t)length;
	if (index + 1 > e->num_tg)
		e->num_tg = (unsigned)index + 1;
}

static void
cencNothingPtrQQ(__unused id self, __unused SEL _cmd, __unused const void *a, __unused NSUInteger b,
                 __unused NSUInteger c)
{
}

static NSUInteger
cencDispatchType(__unused id self, __unused SEL _cmd)
{
	return 0;   /* MTLDispatchTypeSerial */
}

/* Stitched functions still have no compiler: an error, as on a device whose compiler service is gone */
static NSError *
noCompilerError(void)
{
	return [NSError errorWithDomain:@"MTLLibraryErrorDomain" code:3 /* MTLLibraryErrorCompileFailure */ userInfo:@{
		NSLocalizedDescriptionKey: @"OP2Metal: functions cannot be stitched on this device yet" }];
}

/* Shaders that come as source (2026-12-17): compiled by iOS's own front end (op2_msl.c), the options as Metal.framework
 * gives them (MTLLibraryBuilder::newLibraryWithSource, 0x1997a206c in 15.6). Macros go in front of the source, where no
 * value can be taken for an option; "#line 1" keeps the line numbers in what the compiler says. */
static NSError *
sourceError(NSString *why, NSInteger code)
{
	return [NSError errorWithDomain:@"MTLLibraryErrorDomain" code:code
	                       userInfo:@{ NSLocalizedDescriptionKey: why }];
}

static NSString *
sourceWithMacros(NSString *source, NSDictionary *macros)
{
	if (macros.count == 0)
		return source;
	NSMutableString *all = [NSMutableString string];
	for (id name in macros) {
		NSString *value = [macros[name] description];
		[all appendFormat:@"#define %@ %@\n", name, [value stringByReplacingOccurrencesOfString:@"\n" withString:@" "]];
	}
	[all appendString:@"#line 1\n"];
	[all appendString:source];
	return all;
}

static NSString *
sourceArguments(MTLCompileOptions *o)
{
	NSUInteger version = o ? (NSUInteger)o.languageVersion : 0;
	if (version < (1u << 16) || version > ((2u << 16) | 4))
		version = (2u << 16) | 4;       /* what iOS 15 has */
	NSMutableString *args = [NSMutableString string];
	SEL language = sel_registerName("sourceLanguage");
	if (o && [o respondsToSelector:language] && ((unsigned long (*)(id, SEL))objc_msgSend)(o, language) == 1)
		[args appendString:@"--driver-mode=openclc -x cl "];
	else
		[args appendFormat:@"--driver-mode=metal -x metal -std=" OP2_MSL_OS "-metal%lu.%lu ",
		                   (unsigned long)(version >> 16), (unsigned long)(version & 0xffff)];
	[args appendString:!o || o.fastMathEnabled ? @"-ffast-math " : @"-fno-fast-math "];
	if (o && [o respondsToSelector:@selector(preserveInvariance)] && o.preserveInvariance)
		[args appendString:@"-fpreserve-invariance "];
	NSString *modules = [NSTemporaryDirectory() stringByAppendingPathComponent:@"op2metal-modules"];
	if ([modules rangeOfString:@"\""].location == NSNotFound)
		[args appendFormat:@"-fmodules-cache-path=\"%@\" ", modules];
	return args;
}

OP2_RETURNS_RETAINED static id
deviceNewLibrarySource(id self, __unused SEL _cmd, NSString *source, id options, NSError **error)
{
	MTLCompileOptions *o = options;
	if (gDeviceInstance == nil)         /* (set once: libraries are made on several threads) */
		gDeviceInstance = self;
	if (error)
		*error = nil;
	if (source == nil) {
		if (error)
			*error = sourceError(@"source must not be nil", 3 /* MTLLibraryErrorCompileFailure */);
		return nil;
	}
	if (o && [o respondsToSelector:@selector(libraryType)] && o.libraryType != MTLLibraryTypeExecutable) {
		if (error)
			*error = sourceError(@"OP2Metal: dynamic libraries are not supported", 1 /* MTLLibraryErrorUnsupported */);
		return nil;
	}

	NSString *args = sourceArguments(o);
	void *lib = NULL;
	size_t size = 0;
	char *said = NULL;
	CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
	int r = op2_msl_compile(sourceWithMacros(source, o.preprocessorMacros).UTF8String, args.UTF8String, &lib, &size, &said);
	NSString *log = said ? ([NSString stringWithUTF8String:said] ?: @"(not text)") : nil;
	free(said);

	static unsigned told;
	if (told++ < 40 || r != 0)
		op2_trace("G newLibraryWithSource: (%lu chars) from %s: %s, %zu bytes, %d ms%s%.400s", (unsigned long)source.length,
		          getprogname(), r == 0 ? "ok" : "FAILED", size, (int)((CFAbsoluteTimeGetCurrent() - t0) * 1000),
		          log ? ": " : "", log ? log.UTF8String : "");
	if (r != 0) {
		if (error)
			*error = sourceError([@"Compilation failed: \n\n" stringByAppendingString:log ?: @"no reason given"],
			                     3 /* MTLLibraryErrorCompileFailure */);
		return nil;
	}
	NSError *bad = nil;
	id made = libraryMake([NSData dataWithBytesNoCopy:lib length:size freeWhenDone:YES], @"source", &bad);
	if (error) {
		if (made == nil)
			*error = bad ?: sourceError(@"OP2Metal: the compiled library cannot be read", 2 /* MTLLibraryErrorInternal */);
		else if (log)
			*error = sourceError([@"Compilation succeeded with: \n\n" stringByAppendingString:log],
			                     4 /* MTLLibraryErrorCompileWarning */);
	}
	return made;
}

static void
deviceNewLibrarySourceAsync(id self, SEL _cmd, NSString *source, id options, void (^handler)(id, NSError *))
{
	NSString *text = [source copy];
	id how = [options copy];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSError *error = nil;
		id lib = deviceNewLibrarySource(self, _cmd, text, how, &error);
		if (handler)
			handler(lib, error);
	});
}

/* Function stitching (MTLStitchedLibraryDescriptor: CoreImage and MPS glue precompiled functions into one) needs the
 * compiler too; Apple's base -[_MTLDevice newLibraryWithStitchedDescriptor:destinationBinaryArchive:error:] crashed on
 * our device in MTLLibraryBuilder::newLibraryWithDAG (SystemCheck, 2026-12-09, SIGSEGV twice): an error instead */
OP2_RETURNS_RETAINED static id
deviceNewLibraryStitched(__unused id self, __unused SEL _cmd, __unused id descriptor, NSError **error)
{
	static unsigned said;
	if (said++ < 10)
		op2_trace("G newLibraryWithStitchedDescriptor: from %s: no compiler", getprogname());
	if (error)
		*error = noCompilerError();
	return nil;
}

OP2_RETURNS_RETAINED static id
deviceNewLibraryStitchedArchive(id self, SEL _cmd, id descriptor, __unused id archive, NSError **error)
{
	return deviceNewLibraryStitched(self, _cmd, descriptor, error);
}

static void
deviceNewLibraryStitchedAsync(id self, SEL _cmd, id descriptor, void (^handler)(id, NSError *))
{
	NSError *error = nil;
	id lib = deviceNewLibraryStitched(self, _cmd, descriptor, &error);
	if (handler)
		handler(lib, error);
}

/* CoreImage asks a library for its external functions when it loads its precompiled kernels (2026-12-08: a NULL+0x48
 * crash inside Apple's -[_MTLLibrary externFunctionNames], which reads state our libraries do not have) */
static id
libraryExternFunctionNames(__unused id self, __unused SEL _cmd)
{
	return @[];
}

static Class makeCustomClass(const char *name, const char *baseName, const char *protocolFamily, IMP deallocImp);

static void
installCompute(Class device)
{
	gComputePipelineClass = makeCustomClass("OP2MetalComputePipelineState", "_MTLComputePipelineState",
	                                        "MTLComputePipelineState", (IMP)computePipelineDealloc);
	if (gComputePipelineClass) {
		Class C = gComputePipelineClass;
		class_addMethod(C, sel_registerName("device"), (IMP)objectDevice, "@@:");
		class_addMethod(C, sel_registerName("label"), (IMP)computePipelineLabel, "@@:");
		class_addMethod(C, sel_registerName("maxTotalThreadsPerThreadgroup"), (IMP)computePipelineMaxThreads, "Q@:");
		class_addMethod(C, sel_registerName("threadExecutionWidth"), (IMP)computePipelineExecutionWidth, "Q@:");
		class_addMethod(C, sel_registerName("staticThreadgroupMemoryLength"), (IMP)computePipelineStaticMemory, "Q@:");
		class_addMethod(C, sel_registerName("supportIndirectCommandBuffers"), (IMP)computePipelineNo, "B@:");
		objc_registerClassPair(C);
	}
	gComputeEncoderClass = makeCustomClass("OP2MetalComputeEncoder", "_MTLCommandEncoder", "MTLComputeCommandEncoder",
	                                       (IMP)computeEncoderDealloc);
	if (gComputeEncoderClass) {
		Class E = gComputeEncoderClass;
		class_addMethod(E, sel_registerName("endEncoding"), (IMP)computeEndEncoding, "v@:");
		class_addMethod(E, sel_registerName("setComputePipelineState:"), (IMP)cencSetPipeline, "v@:@");
		class_addMethod(E, sel_registerName("setBuffer:offset:atIndex:"), (IMP)cencSetBuffer, "v@:@QQ");
		class_addMethod(E, sel_registerName("setBuffers:offsets:withRange:"), (IMP)cencSetBuffers, "v@:r^@r^Q{_NSRange=QQ}");
		class_addMethod(E, sel_registerName("setBufferOffset:atIndex:"), (IMP)cencSetBufferOffset, "v@:QQ");
		class_addMethod(E, sel_registerName("setBytes:length:atIndex:"), (IMP)cencSetBytes, "v@:r^vQQ");
		class_addMethod(E, sel_registerName("setTexture:atIndex:"), (IMP)cencSetTexture, "v@:@Q");
		class_addMethod(E, sel_registerName("setTextures:withRange:"), (IMP)cencSetTextures, "v@:r^@{_NSRange=QQ}");
		class_addMethod(E, sel_registerName("setSamplerState:atIndex:"), (IMP)cencSetSampler, "v@:@Q");
		class_addMethod(E, sel_registerName("setSamplerStates:withRange:"), (IMP)cencSetSamplers, "v@:r^@{_NSRange=QQ}");
		class_addMethod(E, sel_registerName("setSamplerState:lodMinClamp:lodMaxClamp:atIndex:"), (IMP)cencSetSamplerLod,
		                "v@:@ffQ");
		class_addMethod(E, sel_registerName("setSamplerStates:lodMinClamps:lodMaxClamps:withRange:"),
		                (IMP)cencSetSamplersLod, "v@:r^@r^fr^f{_NSRange=QQ}");
		class_addMethod(E, sel_registerName("setThreadgroupMemoryLength:atIndex:"), (IMP)cencSetThreadgroupMemoryLength,
		                "v@:QQ");
		class_addMethod(E, sel_registerName("dispatchThreadgroups:threadsPerThreadgroup:"), (IMP)cencDispatchGroups,
		                "v@:{?=QQQ}{?=QQQ}");
		class_addMethod(E, sel_registerName("dispatchThreads:threadsPerThreadgroup:"), (IMP)cencDispatchThreads,
		                "v@:{?=QQQ}{?=QQQ}");
		class_addMethod(E, sel_registerName("dispatchThreadgroupsWithIndirectBuffer:indirectBufferOffset:threadsPerThreadgroup:"),
		                (IMP)cencDispatchIndirect, "v@:@Q{?=QQQ}");
		class_addMethod(E, sel_registerName("dispatchType"), (IMP)cencDispatchType, "Q@:");
		/* every launch is followed by a full barrier (op2mtl_dispatch), and resources are always resident */
		class_addMethod(E, sel_registerName("memoryBarrierWithScope:"), (IMP)cencNothingQ, "v@:Q");
		class_addMethod(E, sel_registerName("memoryBarrierWithResources:count:"), (IMP)cencNothingPtrQQ, "v@:r^@Q");
		class_addMethod(E, sel_registerName("useResource:usage:"), (IMP)cencNothingIdQ, "v@:@Q");
		class_addMethod(E, sel_registerName("useResources:count:usage:"), (IMP)cencNothingPtrQQ, "v@:r^@QQ");
		class_addMethod(E, sel_registerName("useHeap:"), (IMP)cencNothingQ, "v@:@");
		class_addMethod(E, sel_registerName("updateFence:"), (IMP)cencNothingQ, "v@:@");
		class_addMethod(E, sel_registerName("waitForFence:"), (IMP)cencNothingQ, "v@:@");
		class_addMethod(E, sel_registerName("pushDebugGroup:"), (IMP)cencNothingQ, "v@:@");
		class_addMethod(E, sel_registerName("popDebugGroup"), (IMP)cencNothing, "v@:");
		class_addMethod(E, sel_registerName("insertDebugSignpost:"), (IMP)cencNothingQ, "v@:@");
		objc_registerClassPair(E);
	}
	if (gComputePipelineClass && gComputeEncoderClass) {
		class_addMethod(device, sel_registerName("newComputePipelineStateWithFunction:error:"),
		                (IMP)deviceNewComputePipeline, "@@:@^@");
		class_addMethod(device, sel_registerName("newComputePipelineStateWithFunction:options:reflection:error:"),
		                (IMP)deviceNewComputePipelineReflection, "@@:@Q^@^@");
		class_addMethod(device, sel_registerName("newComputePipelineStateWithDescriptor:options:reflection:error:"),
		                (IMP)deviceNewComputePipelineDescriptor, "@@:@Q^@^@");
		class_addMethod(device, sel_registerName("newComputePipelineStateWithFunction:completionHandler:"),
		                (IMP)deviceNewComputePipelineAsync, "v@:@@?");
		class_addMethod(device, sel_registerName("newComputePipelineStateWithFunction:options:completionHandler:"),
		                (IMP)deviceNewComputePipelineReflectionAsync, "v@:@Q@?");
		if (gCommandBufferClass) {
			class_addMethod(gCommandBufferClass, sel_registerName("computeCommandEncoder"),
			                (IMP)commandBufferComputeEncoder, "@@:");
			class_addMethod(gCommandBufferClass, sel_registerName("computeCommandEncoderWithDispatchType:"),
			                (IMP)commandBufferComputeEncoderType, "@@:Q");
			class_addMethod(gCommandBufferClass, sel_registerName("computeCommandEncoderWithDescriptor:"),
			                (IMP)commandBufferComputeEncoderDescriptor, "@@:@");
		}
	}
	class_addMethod(device, sel_registerName("newLibraryWithSource:options:error:"), (IMP)deviceNewLibrarySource,
	                "@@:@@^@");
	class_addMethod(device, sel_registerName("newLibraryWithSource:options:completionHandler:"),
	                (IMP)deviceNewLibrarySourceAsync, "v@:@@@?");
	class_addMethod(device, sel_registerName("newLibraryWithStitchedDescriptor:error:"), (IMP)deviceNewLibraryStitched,
	                "@@:@^@");
	class_addMethod(device, sel_registerName("newLibraryWithStitchedDescriptor:destinationBinaryArchive:error:"),
	                (IMP)deviceNewLibraryStitchedArchive, "@@:@@^@");
	class_addMethod(device, sel_registerName("newLibraryWithStitchedDescriptor:completionHandler:"),
	                (IMP)deviceNewLibraryStitchedAsync, "v@:@@?");
	if (gLibraryClass)
		class_addMethod(gLibraryClass, sel_registerName("externFunctionNames"), (IMP)libraryExternFunctionNames, "@@:");
}

static id
deviceNoArgumentEncoder(__unused id self, __unused SEL _cmd, __unused id arguments)
{
	return nil;
}

/* -- events, heaps, parallel render encoders, command buffer times (2026-12-18) ---------------------------------------- *
 * SystemCheck's metal.event, metal.heap, metal.parallel and metal.status; Metal answered nil (or 0) for all of them. */

/* MTLSharedEvent (also what -newEvent gives): a value that only grows by the app's or a command buffer's say-so, and
 * listeners told on their own dispatch queue once it reaches theirs. A command buffer's -encodeSignalEvent:value: sets
 * it when the buffer is done (commandBufferFinish); -encodeWaitForEvent:value: waits for nothing: the GPU work of a
 * buffer runs while it is encoded here, before any commit, so there is nothing left to hold back. */
@interface OP2MetalSharedEvent : NSObject <MTLSharedEvent>
@end

@implementation OP2MetalSharedEvent {
	uint64_t _value;
	NSMutableArray *_waiting;   /* value, listener, block, ... */
}
@synthesize label = _label;

- (id<MTLDevice>)device { return gDeviceInstance; }

- (uint64_t)signaledValue
{
	@synchronized (self) {
		return _value;
	}
}

static void
eventTell(id event, MTLSharedEventListener *listener, MTLSharedEventNotificationBlock block, uint64_t value)
{
	if ([(id)listener isKindOfClass:[NSNull class]])
		listener = nil;
	dispatch_queue_t q = listener.dispatchQueue ?: dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
	dispatch_async(q, ^{
		block(event, value);
	});
}

- (void)setSignaledValue:(uint64_t)value
{
	NSMutableArray *tell = [NSMutableArray array];
	@synchronized (self) {
		_value = value;
		for (NSUInteger i = 0; i + 2 < _waiting.count; ) {
			if ([_waiting[i] unsignedLongLongValue] <= value) {
				[tell addObjectsFromArray:@[ _waiting[i + 1], _waiting[i + 2] ]];
				[_waiting removeObjectsInRange:NSMakeRange(i, 3)];
			} else {
				i += 3;
			}
		}
	}
	for (NSUInteger i = 0; i + 1 < tell.count; i += 2)
		eventTell(self, tell[i], tell[i + 1], value);
}

- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block
{
	if (!block)
		return;
	uint64_t now;
	@synchronized (self) {
		now = _value;
		if (now < value) {
			if (!_waiting)
				_waiting = [NSMutableArray array];
			[_waiting addObjectsFromArray:@[ @(value), listener ?: (id)[NSNull null], [block copy] ]];
			return;
		}
	}
	eventTell(self, listener, block, now);
}

- (MTLSharedEventHandle *)newSharedEventHandle
{
	return nil;   /* no other process can be given it here */
}
@end

/* MTLSharedEventListener: Metal's -initWithDispatchQueue: registers with the GPU's kernel service, which this port
 * has not, and answers nil (SystemCheck metal.event). Only when it does, a listener of NSObject's own init is made, its
 * queue kept beside it. Metal's own initialiser runs first, always. */
static char gListenerQueueKey;

@interface MTLSharedEventListener (OP2Metal)
- (instancetype)op2_initWithDispatchQueue:(dispatch_queue_t)q __attribute__((objc_method_family(init)));
- (instancetype)op2_plainInitWithDispatchQueue:(dispatch_queue_t)q __attribute__((objc_method_family(init)));
- (dispatch_queue_t)op2_dispatchQueue;
@end

@implementation MTLSharedEventListener (OP2Metal)
- (instancetype)op2_initWithDispatchQueue:(dispatch_queue_t)q
{
	id made = [self op2_initWithDispatchQueue:q];   /* (exchanged: Metal's own) */
	if (made)
		return made;
	return [[MTLSharedEventListener alloc] op2_plainInitWithDispatchQueue:q];
}

- (instancetype)op2_plainInitWithDispatchQueue:(dispatch_queue_t)q
{
	struct objc_super sup = { self, [NSObject class] };
	id (*send)(struct objc_super *, SEL) = (id (*)(struct objc_super *, SEL))objc_msgSendSuper;
	if (send(&sup, @selector(init)) == nil)
		return nil;
	objc_setAssociatedObject(self, &gListenerQueueKey,
	                         q ?: dispatch_queue_create("op2metal.event.listener", DISPATCH_QUEUE_SERIAL),
	                         OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	return self;
}

- (dispatch_queue_t)op2_dispatchQueue
{
	dispatch_queue_t q = objc_getAssociatedObject(self, &gListenerQueueKey);
	return q ?: [self op2_dispatchQueue];   /* (exchanged: Metal's own) */
}
@end

static void
listenerFallbackInstall(void)
{
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		/* +[MTLSharedEventListener allocWithZone:] makes an MTLSharedEventListenerInternal (iOS 15, read in the
		 * shared cache): its -initWithDispatchQueue: is the one that answers nil. The category's methods are put on
		 * that class itself before they are exchanged, so MTLSharedEventListener's own stay as they are. */
		Class base = objc_getClass("MTLSharedEventListener");
		Class L = objc_getClass("MTLSharedEventListenerInternal") ?: base;
		if (!L || !base)
			return;
		const SEL pairs[2][2] = {
			{ @selector(initWithDispatchQueue:), @selector(op2_initWithDispatchQueue:) },
			{ @selector(dispatchQueue), @selector(op2_dispatchQueue) },
		};
		for (unsigned i = 0; i < 2; i++) {
			Method orig = class_getInstanceMethod(L, pairs[i][0]);
			Method ours = class_getInstanceMethod(base, pairs[i][1]);
			if (!orig || !ours)
				continue;
			class_addMethod(L, pairs[i][1], method_getImplementation(ours), method_getTypeEncoding(ours));
			Method mine = class_getInstanceMethod(L, pairs[i][1]);
			if (class_addMethod(L, pairs[i][0], method_getImplementation(orig), method_getTypeEncoding(orig)))
				orig = class_getInstanceMethod(L, pairs[i][0]);   /* (inherited: now L's own) */
			method_exchangeImplementations(orig, mine);
		}
		op2_log(@"G shared events: listener fallback on %s", class_getName(L));
	});
}

OP2_RETURNS_RETAINED static id
deviceNewSharedEvent(__unused id self, __unused SEL _cmd)
{
	listenerFallbackInstall();
	return [OP2MetalSharedEvent new];
}

OP2_RETURNS_RETAINED static id
deviceNewSharedEventWithHandle(__unused id self, __unused SEL _cmd, __unused id handle)
{
	return nil;
}

static void
commandBufferSignalEvent(id self, __unused SEL _cmd, id event, uint64_t value)
{
	void **slot = stateOf(self);
	struct op2_cmd_buf *cb = slot ? (struct op2_cmd_buf *)*slot : NULL;
	if (!cb || !event)
		return;
	pthread_mutex_lock(&gCbLock);
	BOOL done = cb->finished;
	if (!done) {
		if (!cb->signals)
			cb->signals = [NSMutableArray array];
		[cb->signals addObjectsFromArray:@[ event, @(value) ]];
	}
	pthread_mutex_unlock(&gCbLock);
	if (done && [event respondsToSelector:@selector(setSignaledValue:)])
		[event setSignaledValue:value];
}

static void
commandBufferWaitEvent(__unused id self, __unused SEL _cmd, __unused id event, __unused uint64_t value)
{
	static atomic_bool said;
	if (!atomic_exchange(&said, true))
		op2_log(@"G encodeWaitForEvent: nothing to wait for (work runs while it is encoded)");
}

static double
cbTime(id self, int which)
{
	void **slot = stateOf(self);
	struct op2_cmd_buf *cb = slot ? (struct op2_cmd_buf *)*slot : NULL;
	if (!cb)
		return 0;
	return which == 0 ? cb->tKernel0 : which == 1 ? cb->tKernel1 : which == 2 ? cb->tGpu0 : cb->tGpu1;
}
static double commandBufferKernelStart(id self, __unused SEL _cmd) { return cbTime(self, 0); }
static double commandBufferKernelEnd(id self, __unused SEL _cmd) { return cbTime(self, 1); }
static double commandBufferGPUStart(id self, __unused SEL _cmd) { return cbTime(self, 2); }
static double commandBufferGPUEnd(id self, __unused SEL _cmd) { return cbTime(self, 3); }

/* MTLHeap: a budget, not memory of its own -- its buffers and textures are the device's, counted against its size.
 * Placement (an offset in the heap) is not offered: nil, as Metal gives for a heap that cannot. */
@interface OP2MetalHeap : NSObject <MTLHeap>
- (instancetype)initWithDescriptor:(MTLHeapDescriptor *)d;
@end

@implementation OP2MetalHeap {
	NSUInteger _size, _used;
	MTLStorageMode _storage;
	MTLCPUCacheMode _cache;
	MTLHazardTrackingMode _hazard;
	MTLHeapType _type;
}
@synthesize label = _label;

- (instancetype)initWithDescriptor:(MTLHeapDescriptor *)d
{
	if ((self = [super init])) {
		_size = d.size;
		_storage = d.storageMode;
		_cache = d.cpuCacheMode;
		_hazard = d.hazardTrackingMode;
		_type = d.type;
	}
	return self;
}

- (id<MTLDevice>)device { return gDeviceInstance; }
- (MTLStorageMode)storageMode { return _storage; }
- (MTLCPUCacheMode)cpuCacheMode { return _cache; }
- (MTLHazardTrackingMode)hazardTrackingMode { return _hazard; }
- (MTLResourceOptions)resourceOptions
{
	return ((MTLResourceOptions)_cache << MTLResourceCPUCacheModeShift) |
	       ((MTLResourceOptions)_storage << MTLResourceStorageModeShift) |
	       ((MTLResourceOptions)_hazard << MTLResourceHazardTrackingModeShift);
}
- (NSUInteger)size { return _size; }
- (MTLHeapType)type { return _type; }
- (NSUInteger)usedSize { @synchronized (self) { return _used; } }
- (NSUInteger)currentAllocatedSize { return _size; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment
{
	(void)alignment;
	@synchronized (self) {
		return _size > _used ? _size - _used : 0;
	}
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state
{
	(void)state;
	return MTLPurgeableStateNonVolatile;
}

static BOOL
heapTake(OP2MetalHeap *heap, NSUInteger *used, NSUInteger size, NSUInteger length)
{
	length = (length + 255) & ~(NSUInteger)255;
	@synchronized (heap) {
		if (*used + length > size)
			return NO;
		*used += length;
	}
	return YES;
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
	if (!heapTake(self, &_used, _size, length))
		return nil;
	return [gDeviceInstance newBufferWithLength:length options:options];
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d
{
	NSUInteger bytes = d.width * MAX(d.height, 1) * MAX(d.depth, 1) * MAX(d.arrayLength, 1) * 4 *
	                   (d.mipmapLevelCount > 1 ? 2 : 1) * MAX(d.sampleCount, 1);
	if (!heapTake(self, &_used, _size, bytes))
		return nil;
	return [gDeviceInstance newTextureWithDescriptor:d];
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset
{
	(void)length; (void)options; (void)offset;
	return nil;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset
{
	(void)d; (void)offset;
	return nil;
}
@end

OP2_RETURNS_RETAINED static id
deviceNewHeap(__unused id self, __unused SEL _cmd, MTLHeapDescriptor *d)
{
	if (!d || !d.size)
		return nil;
	return [[OP2MetalHeap alloc] initWithDescriptor:d];
}

static MTLSizeAndAlign
deviceHeapBufferSizeAlign(__unused id self, __unused SEL _cmd, NSUInteger length, __unused MTLResourceOptions options)
{
	return (MTLSizeAndAlign){ (length + 255) & ~(NSUInteger)255, 256 };
}

static MTLSizeAndAlign
deviceHeapTextureSizeAlign(__unused id self, __unused SEL _cmd, MTLTextureDescriptor *d)
{
	NSUInteger bytes = d.width * MAX(d.height, 1) * MAX(d.depth, 1) * MAX(d.arrayLength, 1) * 4 *
	                   (d.mipmapLevelCount > 1 ? 2 : 1) * MAX(d.sampleCount, 1);
	return (MTLSizeAndAlign){ (bytes + 4095) & ~(NSUInteger)4095, 4096 };
}

/*
 * MTLParallelRenderCommandEncoder: one render pass, encoded by several sub-encoders, maybe on several threads, and run
 * in the order the sub-encoders were MADE. Here a pass runs while it is encoded and holds gPassLock from its start to its
 * end on one thread, so a sub-encoder records its calls instead (OP2MetalRecordingEncoder), and -endEncoding of the
 * parallel encoder makes one ordinary render encoder for the whole pass, replays every sub-encoder into it in the order
 * they were made, and ends it. Memory the caller passes by pointer (bytes, arrays of buffers, offsets, viewports) is
 * copied when the call is recorded.
 */
@interface OP2MetalRecordingEncoder : NSProxy
@property (copy) NSString *label;
- (void)replayInto:(id)encoder;
@end

@implementation OP2MetalRecordingEncoder {
	NSMutableArray<NSInvocation *> *_calls;
	NSMutableArray *_keep;   /* copies of what the calls point to, and the objects in them */
}

- (instancetype)init
{
	_calls = [NSMutableArray array];
	_keep = [NSMutableArray array];
	return self;
}

- (BOOL)respondsToSelector:(SEL)sel
{
	return [gRenderEncoderClass instancesRespondToSelector:sel] || sel == @selector(label) || sel == @selector(setLabel:);
}

- (BOOL)conformsToProtocol:(Protocol *)p
{
	return p == @protocol(MTLRenderCommandEncoder) || p == @protocol(MTLCommandEncoder) || p == @protocol(NSObject);
}

- (id<MTLDevice>)device { return gDeviceInstance; }

- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel
{
	NSMethodSignature *sig = [gRenderEncoderClass instanceMethodSignatureForSelector:sel];
	if (!sig) {
		struct objc_method_description d = protocol_getMethodDescription(@protocol(MTLRenderCommandEncoder), sel, YES, YES);
		if (!d.types)
			d = protocol_getMethodDescription(@protocol(MTLRenderCommandEncoder), sel, NO, YES);
		if (!d.types)
			d = protocol_getMethodDescription(@protocol(MTLCommandEncoder), sel, YES, YES);
		sig = d.types ? [NSMethodSignature signatureWithObjCTypes:d.types] : [NSMethodSignature signatureWithObjCTypes:"v@:"];
	}
	return sig;
}

/* how many elements a pointer argument of `inv` covers: the NSRange's length, else the count after it, else 0 */
static NSUInteger
recordedCount(NSInvocation *inv, const char *name)
{
	NSMethodSignature *sig = inv.methodSignature;
	NSUInteger n = sig.numberOfArguments;
	for (NSUInteger a = 2; a < n; a++) {
		const char *t = [sig getArgumentTypeAtIndex:a];
		if (!strncmp(t, "{_NSRange=", 10)) {
			NSRange r;
			[inv getArgument:&r atIndex:a];
			return r.length;
		}
	}
	if (strstr(name, "count:") || strstr(name, "Count:")) {
		const char *t = [sig getArgumentTypeAtIndex:n - 1];
		if (t[0] == 'Q' || t[0] == 'L' || t[0] == 'I') {
			NSUInteger c = 0;
			[inv getArgument:&c atIndex:n - 1];
			return c;
		}
		/* setViewports:count: and the like: the count is the last argument; some have it before others */
		for (NSUInteger a = 2; a < n; a++) {
			t = [sig getArgumentTypeAtIndex:a];
			if (t[0] == 'Q') {
				NSUInteger c = 0;
				[inv getArgument:&c atIndex:a];
				return c;
			}
		}
	}
	return 0;
}

- (void)forwardInvocation:(NSInvocation *)inv
{
	SEL sel = inv.selector;
	const char *name = sel_getName(sel);
	if (sel == @selector(endEncoding))
		return;   /* the parallel encoder ends the pass */
	NSMethodSignature *sig = inv.methodSignature;
	if (sig.methodReturnLength && *sig.methodReturnType != 'v') {
		/* a question (nothing of the pass's state is asked this way in practice): answered as if from no encoder */
		char zero[64] = { 0 };
		if (sig.methodReturnLength <= sizeof zero)
			[inv setReturnValue:zero];
		return;
	}
	NSUInteger n = sig.numberOfArguments;
	for (NSUInteger a = 2; a < n; a++) {
		const char *t = [sig getArgumentTypeAtIndex:a];
		while (*t == 'r' || *t == 'n' || *t == 'N' || *t == 'o' || *t == 'O' || *t == 'R' || *t == 'V')
			t++;
		if (*t != '^')
			continue;
		const void *p = NULL;
		[inv getArgument:&p atIndex:a];
		if (!p)
			continue;
		NSUInteger bytes = 0, size = 0, align = 0;
		if (!strcmp(t, "^v")) {   /* set...Bytes:length:atIndex: */
			if (a + 1 < n)
				[inv getArgument:&bytes atIndex:a + 1];
		} else {
			NSGetSizeAndAlignment(t + 1, &size, &align);
			bytes = size * recordedCount(inv, name);
		}
		if (!bytes) {
			static atomic_uint said;
			if (atomic_fetch_add(&said, 1) < 4)
				op2_log(@"G parallel encoder: %s: argument %lu points to memory of unknown size, recorded as it is",
				        name, (unsigned long)a);
			continue;
		}
		NSMutableData *copy = [NSMutableData dataWithBytes:p length:bytes];
		[_keep addObject:copy];
		if (t[1] == '@') {   /* an array of objects: kept alive with the copy */
			__unsafe_unretained id const *objs = (__unsafe_unretained id const *)p;
			for (NSUInteger i = 0; i < bytes / sizeof(id); i++)
				if (objs[i])
					[_keep addObject:objs[i]];
		}
		void *q = copy.mutableBytes;
		[inv setArgument:&q atIndex:a];
	}
	[inv retainArguments];
	@synchronized (self) {
		[_calls addObject:inv];
	}
}

- (void)replayInto:(id)encoder
{
	NSArray *calls;
	@synchronized (self) {
		calls = [_calls copy];
	}
	for (NSInvocation *inv in calls)
		[inv invokeWithTarget:encoder];
}
@end

@interface OP2MetalParallelEncoder : NSObject <MTLParallelRenderCommandEncoder>
- (instancetype)initWithBuffer:(id)buffer descriptor:(MTLRenderPassDescriptor *)d;
@end

@implementation OP2MetalParallelEncoder {
	id _buffer;
	MTLRenderPassDescriptor *_pass;
	NSMutableArray<OP2MetalRecordingEncoder *> *_subs;
	BOOL _ended;
}
@synthesize label = _label;

- (instancetype)initWithBuffer:(id)buffer descriptor:(MTLRenderPassDescriptor *)d
{
	if ((self = [super init])) {
		_buffer = buffer;
		_pass = [d copy];
		_subs = [NSMutableArray array];
	}
	return self;
}

- (id<MTLDevice>)device { return gDeviceInstance; }

- (id<MTLRenderCommandEncoder>)renderCommandEncoder
{
	OP2MetalRecordingEncoder *r = [[OP2MetalRecordingEncoder alloc] init];
	@synchronized (self) {
		[_subs addObject:r];
	}
	return (id<MTLRenderCommandEncoder>)r;
}

- (void)setColorStoreAction:(MTLStoreAction)a atIndex:(NSUInteger)i { _pass.colorAttachments[i].storeAction = a; }
- (void)setDepthStoreAction:(MTLStoreAction)a { _pass.depthAttachment.storeAction = a; }
- (void)setStencilStoreAction:(MTLStoreAction)a { _pass.stencilAttachment.storeAction = a; }
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)o atIndex:(NSUInteger)i { (void)o; (void)i; }
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)o { (void)o; }
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)o { (void)o; }
- (void)insertDebugSignpost:(NSString *)s { (void)s; }
- (void)pushDebugGroup:(NSString *)s { (void)s; }
- (void)popDebugGroup {}

- (void)endEncoding
{
	NSArray *subs;
	@synchronized (self) {
		if (_ended)
			return;
		_ended = YES;
		subs = [_subs copy];
		_subs = nil;
	}
	id e = commandBufferRenderEncoder(_buffer, @selector(renderCommandEncoderWithDescriptor:), _pass);
	for (OP2MetalRecordingEncoder *r in subs)
		[r replayInto:e];
	[e endEncoding];
}
@end

static id
commandBufferParallelEncoder(id self, __unused SEL _cmd, MTLRenderPassDescriptor *d)
{
	if (!d)
		return nil;
	return [[OP2MetalParallelEncoder alloc] initWithBuffer:self descriptor:d];
}

/* Descriptor Stubs */
static const struct stubSpec {
	const char *selector;
	const char *cls;
	const char *base;
	const char *protocol;
} gStubSpecs[] = {
	{ "newEventWithOptions:", "OP2MetalEvent", "_MTLEvent", "MTLEvent" },
	{ "newFence", "OP2MetalFence", "_MTLFence", "MTLFence" },
};
#define STUB_COUNT (sizeof(gStubSpecs) / sizeof(gStubSpecs[0]))
static Class gStubClass[STUB_COUNT];

OP2_RETURNS_RETAINED static id
stubFactory(__unused id self, SEL _cmd)
{
	const char *called = sel_getName(_cmd);
	for (unsigned i = 0; i < STUB_COUNT; i++) {
		if (strcmp(gStubSpecs[i].selector, called) == 0) {
			if (gStubClass[i] == Nil) {
				return nil;
			}
			return [[gStubClass[i] alloc] init];
		}
	}
	return nil;
}

/* Helper to declare protocol families */
static void
declareProtocolFamily(Class cls, const char *prefix)
{
	unsigned int count = 0;
	Protocol * __unsafe_unretained * all = objc_copyProtocolList(&count);
	size_t len = strlen(prefix);

	for (unsigned int i = 0; i < count; i++) {
		const char *pName = protocol_getName(all[i]);
		if (strncmp(pName, prefix, len) == 0) {
			class_addProtocol(cls, all[i]);
			if (gProtocolCount < (sizeof(gProtocols) / sizeof(gProtocols[0]))) {
				gProtocols[gProtocolCount++] = all[i];
			}
		}
	}
	free(all);
}

static Class
makeCustomClass(const char *name, const char *baseName, const char *protocolFamily, IMP deallocImp)
{
	Class super = baseName ? objc_getClass(baseName) : Nil;
	if (super == Nil) {
		super = objc_getClass("NSObject");
	}
	Class cls = objc_allocateClassPair(super, name, 0);
	if (cls == Nil) {
		return Nil;
	}
	class_addIvar(cls, "_op2State", sizeof(void *), sizeof(void *) == 8 ? 3 : 2, "^v");
	if (protocolFamily) {
		declareProtocolFamily(cls, protocolFamily);
	}
	if (deallocImp) {
		class_addMethod(cls, sel_registerName("dealloc"), deallocImp, "v@:");
	}
	class_addMethod(cls, sel_registerName("device"), (IMP)objectDevice, "@@:");
	class_addMethod(cls, sel_registerName("methodSignatureForSelector:"), (IMP)deviceMethodSignature, "@@::");
	class_addMethod(cls, sel_registerName("forwardInvocation:"), (IMP)deviceForwardInvocation, "v@:@");
	return cls;
}

/* ---- OP2MetalDevice Initialization ---- */
/* On _MTLDevice itself only for Metal's private-SPI check (SystemCheck metal.private): never called there. */
static id
accelPortInitStub(__unsafe_unretained id self, __unused SEL _cmd, __unused unsigned int port)
{
	return self;
}

OP2_INIT_METHOD static id
deviceInit(__attribute__((ns_consumed)) id self, SEL _cmd, unsigned int port)
{
	Class baseDev = objc_getClass("_MTLDevice");
	if (baseDev && !class_getInstanceMethod(baseDev, @selector(initWithAcceleratorPort:))) {
		BOOL added = class_addMethod(baseDev, @selector(initWithAcceleratorPort:), (IMP)accelPortInitStub, "@@:I");
		op2_log(@"_MTLDevice initWithAcceleratorPort: added %d (base %s)", added, class_getName(baseDev));
	}
	gAcceleratorPort = port;
	gDeviceInstance = self;
	(void)_cmd;
	op2_log(@"Initialized OP2MetalDevice (%p) for IOAcceleratorES port %u", self, port);
	return self;
}

static void
devicePurge(__unused id self, __unused SEL _cmd)
{
}

static void
deviceInitLimits(__unused id self, __unused SEL _cmd)
{
	op2_log(@"[OP2MetalDevice initLimits] called");
}

static void
deviceRegisterDevices(id self, __unused SEL _cmd)
{
	op2_log(@"+[OP2MetalDevice registerDevices] invoked by Metal.framework");
	if (gDeviceInstance == nil) {
		io_service_t service = IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching("IOAcceleratorES"));
		if (!service) {
			service = IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching("IOAccelerator"));
		}
		id raw = [((Class)self) alloc];
		gDeviceInstance = ((id (*)(id, SEL, unsigned int))objc_msgSend)(raw, sel_registerName("initWithAcceleratorPort:"), service);
		if (service) {
			IOObjectRelease(service);
		}
	}
	if (!gDeviceAdded && gDeviceInstance != nil) {
		void (*pMTLAddDevice)(id) = (void (*)(id))dlsym(RTLD_DEFAULT, "MTLAddDevice");
		if (pMTLAddDevice) {
			op2_log(@"Adding OP2MetalDevice %p to Metal device array via MTLAddDevice", gDeviceInstance);
			pMTLAddDevice(gDeviceInstance);
			gDeviceAdded = YES;
		}
	}
}

/* Process Gate: metal=1/2/3 */
static BOOL
shownToThisProcess(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	const char *prog = getprogname();
	int level = 1;

	gNoWait = 0;   /* off: waittest failed on the phone with frames ahead (17 December 2026); op2nowait=1 or 2 turns it on */
	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0) {
		/* op2barrier=N (2026-12-13): draws a GPU job may have and still go on after a framebuffer-fetch barrier;
		 * 0 ends the job at every barrier, as before */
		const char *b = strstr(args, "op2barrier=");
		if (b != NULL) {
			char n[12];
			snprintf(n, sizeof n, "%d", MAX(0, atoi(b + 11)));
			setenv("OP2MTL_BARRIER", n, 1);
		}
		/* op2depth=N (2026-12-14): 0 passes draw without their depth buffer, as before; 2 Depth32Float_Stencil8 is
		 * stored as Z24S8 (op2mtl depth_init); 1 or absent: depth as asked for */
		const char *z = strstr(args, "op2depth=");
		if (z != NULL) {
			char n[12];
			snprintf(n, sizeof n, "%d", MAX(0, atoi(z + 9)));
			setenv("OP2MTL_DEPTH", n, 1);
		}
		const char *nw = strstr(args, "op2nowait=");   /* 2026-12-17: RUNNING AHEAD, above gpuCommit */
		if (nw != NULL)
			gNoWait = MIN(2, MAX(0, atoi(nw + 10)));
		const char *at = strstr(args, "metal=");
		if (at != NULL) {
			/*
			 * The cmdline has no room for more arguments, so metal= carries the A/B switches too: the level is the
			 * last digit, the digits before it are flags for op2mtl (the kernel only tests metal >= 2):
			 *   metal=2   compositor on the GPU          metal=12  the same without framebuffer fetch
			 *   metal=22  16-bit varyings left 16-bit    metal=32  both
			 *   metal=42  framebuffer fetch through a shadow copy (the fable-16/17 way) instead of in place
			 *   metal=83  every process on the GPU + the whole-frame draw trace
			 */
			int v = atoi(at + 6);
			level = v % 10;
			if ((v / 10) & 1)
				setenv("OP2MTL_NOFBFETCH", "1", 1);
			if ((v / 10) & 2)
				setenv("OP2MTL_F16VARY", "1", 1);
			if ((v / 10) & 4)   /* metal=42: framebuffer fetch through a shadow copy instead of in place */
				setenv("OP2MTL_FBCOPY", "1", 1);
			if ((v / 10) & 8)   /* metal=83: metal=3 + the whole-frame draw trace (first 300 draws) */
				gFrameTraceOn = 1;
			if ((v / 10) & 16)  /* metal=163: every fragment's colour 0 forced to magenta (op2mtl solid_fragment) */
				setenv("OP2MTL_SOLID", "1", 1);
			if ((v / 10) & 32)  /* metal=483: + clip position from attribute 0 in pixels, CA's matrix skipped */
				setenv("OP2MTL_SOLIDPOS", "1", 1);
			if ((v / 10) & 64)  /* metal=803: + clip position from the vertex number (index fetch only) */
				setenv("OP2MTL_SOLIDVID", "1", 1);
			if ((v / 10) & 128) /* metal=2083: + colour attachment 0 only, no blending, RGBA written */
				setenv("OP2MTL_SOLIDRT", "1", 1);
		}
	}

	if (prog == NULL) {
		return NO;
	}
	if (getenv("OP2METAL_WAIT") || access("/usr/local/lib/op2metal.wait", F_OK) == 0 || strcmp(prog, "backboardd") == 0 ||
	    strcmp(prog, "SpringBoard") == 0)
		gNoWait = 0;

	/*
	 * Level policy:
	 *   metal=0: disabled
	 *   metal=1: metal_test only
	 *   metal=2: the compositor (backboardd) on the GPU, plus the test tools; SpringBoard and apps see no Metal device
	 *            and draw with the CPU as on a CPU boot (G5b round 12: with Metal in SpringBoard too, pages did not
	 *            snap and no app launched, while CPU boots launch Settings; this is the A/B, and the shape the other
	 *            ports run in)
	 *   metal=3: every process (SpringBoard and apps too)
	 */
	if (level <= 0) {
		return NO;
	}
	if (level == 1 && strcmp(prog, "metal_test") != 0 && strcmp(prog, "tzinit") != 0) {
		return NO;
	}
	if (level == 2 && strcmp(prog, "backboardd") != 0 && strcmp(prog, "metal_test") != 0 &&
	    strcmp(prog, "tzinit") != 0) {
		return NO;
	}
	/* WebKit's web content process renders with the CPU: its CoreAnimation nests passes across threads,
	 * which our single op2mtl context cannot do (deadlocked: Safari showed white pages). */
	if (level >= 3 && strcmp(prog, "com.apple.WebKit.WebContent") == 0) {
		op2_log(@"Process %s kept on the CPU (nested passes across threads)", prog);
		return NO;
	}
	/* mediaserverd's video processors (HDR.videoprocessor and friends) use Metal paths and GPU user-client
	 * selectors the shim does not have: bus error / abort at startup (2026-11-17). Video there stays on the CPU. */
	if (level >= 3 && strcmp(prog, "mediaserverd") == 0) {
		op2_log(@"Process %s kept on the CPU (video processors need more than the shim)", prog);
		return NO;
	}
	if (level >= 2) {
		return YES;
	}

	/* Check OP2Metal.clients file */
	Dl_info info;
	if (dladdr((const void *)&shownToThisProcess, &info) != 0 && info.dli_fname != NULL) {
		char path[1024];
		strlcpy(path, info.dli_fname, sizeof(path));
		char *slash = strrchr(path, '/');
		if (slash != NULL) {
			*slash = '\0';
			slash = strrchr(path, '/');
			if (slash != NULL) {
				strlcpy(slash + 1, "OP2Metal.clients", sizeof(path) - (size_t)(slash + 1 - path));
				FILE *f = fopen(path, "r");
				if (f != NULL) {
					char line[256];
					while (fgets(line, sizeof(line), f) != NULL) {
						line[strcspn(line, " \t\r\n#")] = '\0';
						if (strcmp(line, "*") == 0 || (line[0] != '\0' && strcmp(line, prog) == 0)) {
							fclose(f);
							op2_log(@"Process %s permitted by OP2Metal.clients", prog);
							return YES;
						}
					}
					fclose(f);
				}
			}
		}
	}

	if (level == 2) {
		return YES;
	}

	op2_log(@"Process %s not shown OP2MetalDevice (metal=%d)", prog, level);
	return NO;
}

/*
 * CRASH REPORTS (round fable-33: SpringBoard abort()ed twice with HomeButtonType 2 and nothing on the phone says why:
 * ReportCrash writes no .ips here). In every process OP2Metal is shown to: an uncaught exception's name, reason and
 * stack, and on SIGABRT/SIGSEGV/SIGBUS/SIGILL the stack plus every image's crash annotation (__DATA,__crash_info:
 * CRSetCrashLogMessage, where _os_crash, BSAssert and libdispatch put their message), each as "C ..." lines in the
 * kernel log. Frames are image+offset (dladdr's nearest export alongside); the shared cache is symbolized offline.
 */
static void
crashLine(const char *fmt, ...)
{
	char line[128];
	int k = snprintf(line, sizeof line, "C %s: ", getprogname());
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line + k, sizeof line - (size_t)k, fmt, ap);
	va_end(ap);
	kernelLog(line);
}

static void
crashText(const char *tag, const char *text)
{
	if (!text)
		return;
	size_t n = strlen(text);
	for (size_t off = 0; off < n && off < 1600; off += 90)
		crashLine("%s %.90s", tag, text + off);
}

static void
crashFrames(void *const *pcs, int n)
{
	for (int i = 0; i < n; i++) {
		Dl_info d = {0};
		if (dladdr(pcs[i], &d) && d.dli_fname) {
			const char *img = strrchr(d.dli_fname, '/');
			crashLine("#%d %s+0x%lx %s", i, img ? img + 1 : d.dli_fname,
			          (unsigned long)((uintptr_t)pcs[i] - (uintptr_t)d.dli_fbase), d.dli_sname ? d.dli_sname : "");
		} else {
			crashLine("#%d %p", i, pcs[i]);
		}
	}
}

struct op2_crash_info { uint64_t version, message, signature, backtrace, message2; };

static void
crashAnnotations(void)
{
	for (uint32_t i = 0; i < _dyld_image_count(); i++) {
		unsigned long size = 0;
		const struct mach_header_64 *mh = (const struct mach_header_64 *)_dyld_get_image_header(i);
		struct op2_crash_info *ci = mh ? (struct op2_crash_info *)getsectiondata(mh, "__DATA", "__crash_info", &size) : NULL;
		if (!ci || size < sizeof *ci)
			continue;
		if (!ci->message && !ci->message2 && !ci->signature)
			continue;
		const char *img = strrchr(_dyld_get_image_name(i), '/');
		crashLine("annotation in %s", img ? img + 1 : _dyld_get_image_name(i));
		crashText("msg", (const char *)(uintptr_t)ci->message);
		crashText("msg2", (const char *)(uintptr_t)ci->message2);
		crashText("sig", (const char *)(uintptr_t)ci->signature);
	}
}

static NSUncaughtExceptionHandler *gPrevExceptionHandler;
static volatile int gCrashing;

static void
crashException(NSException *e)
{
	gCrashing = 1;
	crashLine("uncaught %s", [[e name] UTF8String]);
	crashText("reason", [[e reason] UTF8String]);
	NSArray *rets = [e callStackReturnAddresses];
	void *pcs[48];
	int n = 0;
	for (NSNumber *a in rets) {
		if (n >= 48)
			break;
		pcs[n++] = (void *)(uintptr_t)[a unsignedLongLongValue];
	}
	crashFrames(pcs, n);
	if (gPrevExceptionHandler)
		gPrevExceptionHandler(e);
}

static void
crashSignal(int sig, __unused siginfo_t *info, __unused void *uc)
{
	if (!gCrashing++) {
		crashLine("signal %d (%s)", sig, strsignal(sig));
		crashAnnotations();
		void *pcs[48];
		crashFrames(pcs, backtrace(pcs, 48));
	}
	signal(sig, SIG_DFL);   /* and die the way we were going to */
	raise(sig);
}

static void
installCrashReports(void)
{
	gPrevExceptionHandler = NSGetUncaughtExceptionHandler();
	NSSetUncaughtExceptionHandler(crashException);
	struct sigaction sa = { .sa_sigaction = crashSignal, .sa_flags = SA_SIGINFO | SA_ONSTACK };
	sigemptyset(&sa.sa_mask);
	int sigs[] = { SIGABRT, SIGSEGV, SIGBUS, SIGILL, SIGTRAP };
	for (unsigned i = 0; i < sizeof sigs / sizeof sigs[0]; i++)
		sigaction(sigs[i], &sa, NULL);
}

/*
 * HomeButtonType 2 on an iPhone 6 Plus (round fable-34): Control Center's status bar asks UIKit's status-bar visual
 * provider for the regions of a part only the iPhone X layout has (-regionIdentifiersForPartWithIdentifier:, nil on
 * the 6 Plus provider), and UIKitCore hands that nil to -[NSSet setByAddingObjectsFromSet:], which raises:
 * SpringBoard died on every Control Center swipe. In SpringBoard, a nil or non-set argument now adds nothing (an
 * array or ordered set adds its objects).
 */
static IMP gSetByAddingSet;

static id
safeSetByAddingObjectsFromSet(id self, SEL _cmd, id other)
{
	if (other && ![other isKindOfClass:[NSSet class]]) {
		static int said;
		if (!said++)
			op2_log(@"NSSet setByAddingObjectsFromSet: given a %s, not a set: taken as its objects",
			        object_getClassName(other));
		if ([other isKindOfClass:[NSArray class]])
			other = [NSSet setWithArray:other];
		else if ([other isKindOfClass:[NSOrderedSet class]])
			other = [other set];
		else
			other = nil;
	}
	if (!other)
		return [self copy];   /* ARC: returned autoreleased, as the method would */
	return ((id (*)(id, SEL, id))gSetByAddingSet)(self, _cmd, other);
}

static void
installHomeGestureFixes(void)
{
	if (strcmp(getprogname(), "SpringBoard"))
		return;
	SEL sel = @selector(setByAddingObjectsFromSet:);
	const char *classes[] = { "NSSet", "__NSSetI", "__NSSetM", "__NSSingleObjectSetI", "__NSFrozenSetM",
	                          "__NSCFSet", "NSMutableSet" };
	for (unsigned i = 0; i < sizeof classes / sizeof classes[0]; i++) {
		Class c = objc_getClass(classes[i]);
		if (!c)
			continue;
		/* only where the class implements it itself (not inherited): one original IMP is enough for NSSet's tree */
		unsigned n = 0;
		Method *ms = class_copyMethodList(c, &n);
		for (unsigned j = 0; j < n; j++) {
			if (method_getName(ms[j]) != sel)
				continue;
			IMP old = method_getImplementation(ms[j]);
			if (old == (IMP)safeSetByAddingObjectsFromSet)
				break;
			if (!gSetByAddingSet)
				gSetByAddingSet = old;
			if (old == gSetByAddingSet) {
				method_setImplementation(ms[j], (IMP)safeSetByAddingObjectsFromSet);
				op2_log(@"home gesture fix: -[%s setByAddingObjectsFromSet:] guarded", classes[i]);
			} else {
				op2_log(@"home gesture fix: -[%s setByAddingObjectsFromSet:] has its own IMP, left alone", classes[i]);
			}
			break;
		}
		free(ms);
	}
}

/*
 * iOS 15: QuartzCore (CA::OGL::new_metal_context) asks the device for a pipeline library
 * (newPipelineLibraryWithFilePath:error:). The inherited _MTLDevice method builds
 * MTLPipelineDescriptions from internal device state that OP2MetalDevice does not have and
 * crashes (Metal+0x2f72c). Answer "no library": CA then compiles its pipelines itself, as it
 * does when the library is disabled for frame capture.
 */
static id
deviceNewPipelineLibrary(id self, SEL _cmd, id path, NSError **error)
{
	(void)self; (void)_cmd;
	op2_log(@"newPipelineLibraryWithFilePath:%@ -> nil (no pipeline library)", path);
	if (error != NULL)
		*error = [NSError errorWithDomain:@"OP2Metal" code:1 userInfo:nil];
	return nil;
}

__attribute__((constructor)) static void
registerOP2Metal(void)
{
	if (!shownToThisProcess()) {
		/* still report crashes there (stacks + abort messages in the kernel log); no Metal device */
		if (getprogname() && strcmp(getprogname(), "mediaserverd") == 0)
			installCrashReports();
		return;
	}
	installCrashReports();
	installHomeGestureFixes();

	gBaseDevice = objc_getClass("MTLIOAccelDevice");
	if (gBaseDevice == Nil) {
		gBaseDevice = objc_getClass("_MTLDevice");
	}
	if (gBaseDevice == Nil) {
		op2_log(@"System lacks MTLIOAccelDevice / _MTLDevice base class; aborting registration");
		return;
	}

	if (objc_getClass("OP2MetalDevice") != Nil) {
		return;
	}

	Class device = objc_allocateClassPair(gBaseDevice, "OP2MetalDevice", 0);
	if (device == Nil) {
		op2_log(@"Failed to allocate class OP2MetalDevice");
		return;
	}

	/* Declare public and private protocols */
	class_addProtocol(device, @protocol(MTLDevice));
	gProtocols[gProtocolCount++] = @protocol(MTLDevice);

	declareProtocolFamily(device, "MTLDevice");

	Protocol *spiProto = objc_getProtocol("MTLDeviceSPI");
	if (spiProto) {
		class_addProtocol(device, spiProto);
		if (gProtocolCount < (sizeof(gProtocols) / sizeof(gProtocols[0]))) {
			gProtocols[gProtocolCount++] = spiProto;
		}
	}

	op2_keyboard_fix(keyboardLog);   /* here: the bundle is loaded at an app's start, before any keyboard */

	/* Bind essential MTLDevice methods */
	class_addMethod(device, @selector(initWithAcceleratorPort:), (IMP)deviceInit, "@@:I");
	Class baseDev = objc_getClass("_MTLDevice");
	if (baseDev)
		class_addMethod(baseDev, @selector(initWithAcceleratorPort:), (IMP)accelPortInitStub, "@@:I");
	class_addMethod(device, sel_registerName("initLimits"), (IMP)deviceInitLimits, "v@:");
	/* WebKit's GPU process asks for this when a page is done; without it the process crashed (2026-12-15). Nothing is
	 * cached for the device that could be dropped here. */
	class_addMethod(device, sel_registerName("_purgeDevice"), (IMP)devicePurge, "v@:");
	class_addMethod(device, @selector(name), (IMP)deviceName, "@@:");
	class_addMethod(device, @selector(registryID), (IMP)deviceRegistryID, "Q@:");
	class_addMethod(device, sel_registerName("maxBufferLength"), (IMP)deviceMaxBufferLength, "Q@:");
	class_addMethod(device, sel_registerName("maxThreadsPerThreadgroup"), (IMP)deviceMaxThreadsPerThreadgroup, "{?=QQQ}@:");
	class_addMethod(device, sel_registerName("featureProfile"), (IMP)deviceFeatureProfile, "Q@:");
	class_addMethod(device, sel_registerName("supportsFamily:"), (IMP)deviceSupportsFamily, "B@:Q");
	class_addMethod(device, sel_registerName("iosurfaceTextureAlignmentBytes"), (IMP)deviceIOSurfaceAlignment, "Q@:");
	class_addMethod(device, sel_registerName("iosurfaceReadOnlyTextureAlignmentBytes"), (IMP)deviceIOSurfaceAlignment, "Q@:");
	class_addMethod(device, sel_registerName("supportsVertexAmplificationCount:"), (IMP)deviceNo, "B@:Q");
	class_addMethod(device, sel_registerName("hasUnifiedMemory"), (IMP)deviceYes, "B@:");
	class_addMethod(device, sel_registerName("dedicatedMemorySize"), (IMP)deviceNoDedicatedMemory, "Q@:");
	class_addMethod(device, sel_registerName("sharedMemorySize"), (IMP)deviceSharedMemory, "Q@:");
	class_addMethod(device, sel_registerName("isLowPower"), (IMP)deviceNo, "B@:");
	class_addMethod(device, sel_registerName("isRemovable"), (IMP)deviceNo, "B@:");
	class_addMethod(device, sel_registerName("isHeadless"), (IMP)deviceNo, "B@:");
	class_addMethod(device, sel_registerName("supportsRenderTargetTextureRotation"), (IMP)deviceNo, "B@:");
	/* The Adreno 430 filters 32-bit float textures (freedreno: texture_float_linear on a4xx). Unanswered, the inherited
	 * NO made MPS filter them in software: four reads at whole-pixel spots through a linear sampler, which Apple's
	 * GPUs of that class read as nearest and ours filters, so every blur tap was blurred again (mps.blur, 2026-12-18). */
	class_addMethod(device, sel_registerName("supports32BitFloatFiltering"), (IMP)deviceYes, "B@:");
	/* 2026-12-18: shared events and heaps (SystemCheck metal.event, metal.heap); -newEvent is a shared event too */
	class_addMethod(device, sel_registerName("supportsTextureSampleCount:"), (IMP)deviceSupportsSampleCount, "B@:Q");
	class_addMethod(device, sel_registerName("newSharedEvent"), (IMP)deviceNewSharedEvent, "@@:");
	class_addMethod(device, sel_registerName("newEvent"), (IMP)deviceNewSharedEvent, "@@:");
	class_addMethod(device, sel_registerName("newSharedEventWithHandle:"), (IMP)deviceNewSharedEventWithHandle, "@@:@");
	class_addMethod(device, sel_registerName("newHeapWithDescriptor:"), (IMP)deviceNewHeap, "@@:@");
	class_addMethod(device, sel_registerName("heapBufferSizeAndAlignWithLength:options:"), (IMP)deviceHeapBufferSizeAlign,
	                "{?=QQ}@:QQ");
	class_addMethod(device, sel_registerName("heapTextureSizeAndAlignWithDescriptor:"), (IMP)deviceHeapTextureSizeAlign,
	                "{?=QQ}@:@");
	class_addMethod(device, sel_registerName("supportsFeatureSet:"), (IMP)deviceSupportsFeatureSet, "B@:Q");
	class_addMethod(device, sel_registerName("targetDeviceInfo"), (IMP)deviceTargetDeviceInfo, "^v@:");

	class_addMethod(device, sel_registerName("maxTextureWidth2D"), (IMP)deviceMaxTextureDimension2D, "Q@:");
	class_addMethod(device, sel_registerName("maxTextureHeight2D"), (IMP)deviceMaxTextureDimension2D, "Q@:");
	class_addMethod(device, sel_registerName("maxTextureWidth3D"), (IMP)deviceMaxTextureDimension3D, "Q@:");
	class_addMethod(device, sel_registerName("maxTextureHeight3D"), (IMP)deviceMaxTextureDimension3D, "Q@:");
	class_addMethod(device, sel_registerName("maxTextureDepth3D"), (IMP)deviceMaxTextureDimension3D, "Q@:");
	class_addMethod(device, sel_registerName("maxTextureDimensionCube"), (IMP)deviceMaxTextureDimension2D, "Q@:");
	class_addMethod(device, sel_registerName("maxTextureArrayLayers"), (IMP)deviceMaxTextureDimension3D, "Q@:");
	class_addMethod(device, sel_registerName("maxColorAttachments"), (IMP)deviceMaxColorAttachments, "Q@:");
	class_addMethod(device, sel_registerName("maxFramebufferWidth"), (IMP)deviceMaxTextureDimension2D, "Q@:");
	class_addMethod(device, sel_registerName("maxFramebufferHeight"), (IMP)deviceMaxTextureDimension2D, "Q@:");

	class_addMethod(device, sel_registerName("newPipelineLibraryWithFilePath:error:"), (IMP)deviceNewPipelineLibrary, "@@:@^@");
	/* argument buffers are tier 0 here; Metal's own method ends in abort() in newIndirectArgumentEncoderWithLayout: */
	class_addMethod(device, sel_registerName("newArgumentEncoderWithArguments:"), (IMP)deviceNoArgumentEncoder, "@@:@");
	class_addMethod(device, sel_registerName("newCommandQueue"), (IMP)deviceNewQueue, "@@:");
	class_addMethod(device, sel_registerName("newCommandQueueWithMaxCommandBufferCount:"), (IMP)deviceNewQueueMax, "@@:Q");

	class_addMethod(device, sel_registerName("newBufferWithLength:options:"), (IMP)deviceNewBuffer, "@@:QQ");
	class_addMethod(device, sel_registerName("newBufferWithBytes:length:options:"), (IMP)deviceNewBufferBytes, "@@:r^vQQ");
	class_addMethod(device, sel_registerName("newBufferWithBytesNoCopy:length:options:deallocator:"), (IMP)deviceNewBufferNoCopy, "@@:^vQQ@?");

	class_addMethod(device, sel_registerName("newTextureWithDescriptor:"), (IMP)deviceNewTexture, "@@:@");
	class_addMethod(device, sel_registerName("newTextureWithDescriptor:iosurface:plane:"), (IMP)deviceNewTextureIOSurface, "@@:@^vQ");
	class_addMethod(device, sel_registerName("newTextureWithBytesNoCopy:length:descriptor:deallocator:"),
	                (IMP)deviceNewTextureBytesNoCopy, "@@:^vQ@@?");
	class_addMethod(device, sel_registerName("newRenderPipelineStateWithDescriptor:error:"), (IMP)deviceNewRenderPipelineState, "@@:@^@");
	class_addMethod(device, sel_registerName("newRenderPipelineStateWithDescriptor:options:reflection:error:"),
	                (IMP)deviceNewRenderPipelineStateReflection, "@@:@Q^@^@");
	class_addMethod(device, sel_registerName("newRenderPipelineStateWithDescriptor:completionHandler:"),
	                (IMP)deviceNewRenderPipelineStateAsync, "v@:@@?");
	class_addMethod(device, sel_registerName("newRenderPipelineStateWithDescriptor:options:completionHandler:"),
	                (IMP)deviceNewRenderPipelineStateReflectionAsync, "v@:@Q@?");

	class_addMethod(device, sel_registerName("newLibraryWithURL:error:"), (IMP)deviceNewLibraryURL, "@@:@^@");
	class_addMethod(device, sel_registerName("newLibraryWithFile:error:"), (IMP)deviceNewLibraryFile, "@@:@^@");
	class_addMethod(device, sel_registerName("newLibraryWithData:error:"), (IMP)deviceNewLibraryData, "@@:@^@");
	class_addMethod(device, sel_registerName("newDefaultLibrary"), (IMP)deviceNewDefaultLibrary, "@@:");
	class_addMethod(device, sel_registerName("newDefaultLibraryWithBundle:error:"), (IMP)deviceNewDefaultLibraryBundle, "@@:@^@");

	/* Forwarding fallbacks */
	class_addMethod(device, sel_registerName("methodSignatureForSelector:"), (IMP)deviceMethodSignature, "@@::");
	class_addMethod(device, sel_registerName("forwardInvocation:"), (IMP)deviceForwardInvocation, "v@:@");

	objc_registerClassPair(device);
	op2_log(@"Class OP2MetalDevice registered successfully");

	/* Bind class method +registerDevices on metaclass */
	Class metaClass = object_getClass((id)device);
	if (metaClass) {
		class_addMethod(metaClass, sel_registerName("registerDevices"), (IMP)deviceRegisterDevices, "v@:");
	}

	/* Command Queue Class */
	gQueueClass = makeCustomClass("OP2MetalQueue", "_MTLCommandQueue", "MTLCommandQueue", (IMP)queueDealloc);
	if (gQueueClass) {
		class_addMethod(gQueueClass, sel_registerName("device"), (IMP)queueDevice, "@@:");
		class_addMethod(gQueueClass, sel_registerName("label"), (IMP)queueLabel, "@@:");
		class_addMethod(gQueueClass, sel_registerName("setLabel:"), (IMP)queueSetLabel, "v@:@");
		class_addMethod(gQueueClass, sel_registerName("setGPUPriority:"), (IMP)queueSetGPUPriority, "v@:Q");
		class_addMethod(gQueueClass, sel_registerName("setGPUPriority:offset:"), (IMP)queueSetGPUPriorityOffset, "v@:QQ");
		class_addMethod(gQueueClass, sel_registerName("getGPUPriority"), (IMP)queueGetGPUPriority, "Q@:");
		class_addMethod(gQueueClass, sel_registerName("setBackgroundGPUPriority:"), (IMP)queueSetBackgroundGPUPriority, "v@:Q");
		class_addMethod(gQueueClass, sel_registerName("setBackgroundGPUPriority:offset:"), (IMP)queueSetBackgroundGPUPriorityOffset, "v@:QQ");
		class_addMethod(gQueueClass, sel_registerName("getBackgroundGPUPriority"), (IMP)queueGetBackgroundGPUPriority, "Q@:");
		class_addMethod(gQueueClass, sel_registerName("setSubmissionQueue:"), (IMP)queueSetDispatchQueue, "v@:@");
		class_addMethod(gQueueClass, sel_registerName("setCompletionQueue:"), (IMP)queueSetDispatchQueue, "v@:@");
		class_addMethod(gQueueClass, sel_registerName("finish"), (IMP)queueFinish, "v@:");
		class_addMethod(gQueueClass, sel_registerName("insertDebugCaptureBoundary"), (IMP)queueFinish, "v@:");
		class_addMethod(gQueueClass, sel_registerName("commandBuffer"), (IMP)queueCommandBuffer, "@@:");
		class_addMethod(gQueueClass, sel_registerName("commandBufferWithUnretainedReferences"), (IMP)queueCommandBuffer, "@@:");
		objc_registerClassPair(gQueueClass);
	}

	/* Command Buffer Class */
	gCommandBufferClass = makeCustomClass("OP2MetalCommandBuffer", "_MTLCommandBuffer", "MTLCommandBuffer", (IMP)commandBufferDealloc);
	if (gCommandBufferClass) {
		class_addMethod(gCommandBufferClass, sel_registerName("status"), (IMP)commandBufferStatus, "Q@:");
		class_addMethod(gCommandBufferClass, sel_registerName("error"), (IMP)commandBufferError, "@@:");
		class_addMethod(gCommandBufferClass, sel_registerName("commit"), (IMP)commandBufferCommit, "v@:");
		class_addMethod(gCommandBufferClass, sel_registerName("commitWithDeadline:"), (IMP)commandBufferCommit, "v@:d");
		class_addMethod(gCommandBufferClass, sel_registerName("enqueue"), (IMP)commandBufferEnqueue, "v@:");
		class_addMethod(gCommandBufferClass, sel_registerName("waitUntilCompleted"), (IMP)commandBufferWait, "v@:");
		class_addMethod(gCommandBufferClass, sel_registerName("waitUntilScheduled"), (IMP)commandBufferWaitScheduled, "v@:");
		class_addMethod(gCommandBufferClass, sel_registerName("addCompletedHandler:"), (IMP)commandBufferAddHandler, "v@:@?");
		class_addMethod(gCommandBufferClass, sel_registerName("addScheduledHandler:"), (IMP)commandBufferAddHandler, "v@:@?");
		class_addMethod(gCommandBufferClass, sel_registerName("blitCommandEncoder"), (IMP)commandBufferBlitEncoder, "@@:");
		class_addMethod(gCommandBufferClass, sel_registerName("renderCommandEncoderWithDescriptor:"), (IMP)commandBufferRenderEncoder, "@@:@");
		class_addMethod(gCommandBufferClass, sel_registerName("presentDrawable:"), (IMP)commandBufferPresentDrawable, "v@:@");
		class_addMethod(gCommandBufferClass, sel_registerName("presentDrawable:atTime:"), (IMP)commandBufferPresentDrawableAtTime, "v@:@d");
		class_addMethod(gCommandBufferClass, sel_registerName("presentDrawable:afterMinimumDuration:"), (IMP)commandBufferPresentDrawableAfterDuration, "v@:@d");
		class_addMethod(gCommandBufferClass, sel_registerName("protectionOptions"), (IMP)objectProtectionOptions, "Q@:");
		class_addMethod(gCommandBufferClass, sel_registerName("setProtectionOptions:"), (IMP)objectSetProtectionOptions, "v@:Q");
		/* 2026-12-18: events, parallel passes, times (SystemCheck metal.event, metal.parallel, metal.status) */
		class_addMethod(gCommandBufferClass, sel_registerName("encodeSignalEvent:value:"), (IMP)commandBufferSignalEvent, "v@:@Q");
		class_addMethod(gCommandBufferClass, sel_registerName("encodeWaitForEvent:value:"), (IMP)commandBufferWaitEvent, "v@:@Q");
		class_addMethod(gCommandBufferClass, sel_registerName("parallelRenderCommandEncoderWithDescriptor:"),
		                (IMP)commandBufferParallelEncoder, "@@:@");
		class_addMethod(gCommandBufferClass, sel_registerName("kernelStartTime"), (IMP)commandBufferKernelStart, "d@:");
		class_addMethod(gCommandBufferClass, sel_registerName("kernelEndTime"), (IMP)commandBufferKernelEnd, "d@:");
		class_addMethod(gCommandBufferClass, sel_registerName("GPUStartTime"), (IMP)commandBufferGPUStart, "d@:");
		class_addMethod(gCommandBufferClass, sel_registerName("GPUEndTime"), (IMP)commandBufferGPUEnd, "d@:");
		objc_registerClassPair(gCommandBufferClass);
	}

	/* Blit Command Encoder */
	gBlitEncoderClass = makeCustomClass("OP2MetalBlitEncoder", "_MTLCommandEncoder", "MTLBlitCommandEncoder", (IMP)queueDealloc);
	if (gBlitEncoderClass) {
		class_addMethod(gBlitEncoderClass, sel_registerName("copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:"), (IMP)blitCopyBuffer, "v@:@Q@QQ");
		class_addMethod(gBlitEncoderClass, sel_registerName("fillBuffer:range:value:"), (IMP)blitFillBuffer, "v@:@{_NSRange=QQ}C");
		class_addMethod(gBlitEncoderClass,
		    sel_registerName("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:"),
		    (IMP)blitCopyTexture, "v@:@QQ{MTLOrigin=QQQ}{MTLSize=QQQ}@QQ{MTLOrigin=QQQ}");
		class_addMethod(gBlitEncoderClass, sel_registerName("copyFromTexture:toTexture:"), (IMP)blitCopyTextureWhole,
		    "v@:@@");
		class_addMethod(gBlitEncoderClass,
		                sel_registerName("copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:"
		                                 "toTexture:destinationSlice:destinationLevel:destinationOrigin:"),
		                (IMP)blitCopyBufferToTexture, "v@:@QQQ{MTLSize=QQQ}@QQ{MTLOrigin=QQQ}");
		class_addMethod(gBlitEncoderClass,
		                sel_registerName("copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:"
		                                 "toTexture:destinationSlice:destinationLevel:destinationOrigin:options:"),
		                (IMP)blitCopyBufferToTextureOptions, "v@:@QQQ{MTLSize=QQQ}@QQ{MTLOrigin=QQQ}Q");
		class_addMethod(gBlitEncoderClass,
		                sel_registerName("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:"
		                                 "destinationOffset:destinationBytesPerRow:destinationBytesPerImage:"),
		                (IMP)blitCopyTextureToBuffer, "v@:@QQ{MTLOrigin=QQQ}{MTLSize=QQQ}@QQQ");
		class_addMethod(gBlitEncoderClass,
		                sel_registerName("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:"
		                                 "destinationOffset:destinationBytesPerRow:destinationBytesPerImage:options:"),
		                (IMP)blitCopyTextureToBufferOptions, "v@:@QQ{MTLOrigin=QQQ}{MTLSize=QQQ}@QQQQ");
		class_addMethod(gBlitEncoderClass, sel_registerName("generateMipmapsForTexture:"), (IMP)blitGenerateMipmaps,
		                "v@:@");
		class_addMethod(gBlitEncoderClass, sel_registerName("synchronizeResource:"), (IMP)blitNoop1, "v@:@");
		class_addMethod(gBlitEncoderClass, sel_registerName("optimizeContentsForGPUAccess:"), (IMP)blitNoop1, "v@:@");
		class_addMethod(gBlitEncoderClass, sel_registerName("optimizeContentsForCPUAccess:"), (IMP)blitNoop1, "v@:@");
		class_addMethod(gBlitEncoderClass, sel_registerName("updateFence:"), (IMP)blitNoop1, "v@:@");
		class_addMethod(gBlitEncoderClass, sel_registerName("waitForFence:"), (IMP)blitNoop1, "v@:@");
		class_addMethod(gBlitEncoderClass, sel_registerName("synchronizeTexture:slice:level:"), (IMP)blitNoop3, "v@:@QQ");
		class_addMethod(gBlitEncoderClass, sel_registerName("endEncoding"), (IMP)blitEndEncoding, "v@:");
		objc_registerClassPair(gBlitEncoderClass);
	}

	/* Render Command Encoder */
	gRenderEncoderClass = makeCustomClass("OP2MetalRenderEncoder", "_MTLCommandEncoder", "MTLRenderCommandEncoder", (IMP)encoderDealloc);
	if (gRenderEncoderClass) {
		Class E = gRenderEncoderClass;
		class_addMethod(E, sel_registerName("endEncoding"), (IMP)renderEndEncoding, "v@:");
		class_addMethod(E, sel_registerName("setVisibilityResultMode:offset:"), (IMP)encSetVisibility, "v@:QQ");
		class_addMethod(E, sel_registerName("setRenderPipelineState:"), (IMP)encSetPipeline, "v@:@");
		class_addMethod(E, sel_registerName("setViewport:"), (IMP)encSetViewport, "v@:{?=dddddd}");
		class_addMethod(E, sel_registerName("setScissorRect:"), (IMP)encSetScissor, "v@:{?=QQQQ}");
		class_addMethod(E, sel_registerName("setDepthStencilState:"), (IMP)encSetDepthStencilState, "v@:@");
		class_addMethod(E, sel_registerName("setStencilReferenceValue:"), (IMP)encSetStencilRef, "v@:I");
		class_addMethod(E, sel_registerName("setStencilFrontReferenceValue:backReferenceValue:"), (IMP)encSetStencilRefs,
		                "v@:II");
		class_addMethod(E, sel_registerName("setCullMode:"), (IMP)encSetCullMode, "v@:Q");
		class_addMethod(E, sel_registerName("setFrontFacingWinding:"), (IMP)encSetWinding, "v@:Q");
		class_addMethod(E, sel_registerName("setDepthClipMode:"), (IMP)encSetDepthClipMode, "v@:Q");
		class_addMethod(E, sel_registerName("setDepthBias:slopeScale:clamp:"), (IMP)encSetDepthBias, "v@:fff");
		class_addMethod(E, sel_registerName("setVertexBuffer:offset:atIndex:"), (IMP)encSetVertexBuffer, "v@:@QQ");
		class_addMethod(E, sel_registerName("setFragmentBuffer:offset:atIndex:"), (IMP)encSetFragmentBuffer, "v@:@QQ");
		class_addMethod(E, sel_registerName("setVertexBufferOffset:atIndex:"), (IMP)encSetVertexBufferOffset, "v@:QQ");
		class_addMethod(E, sel_registerName("setFragmentBufferOffset:atIndex:"), (IMP)encSetFragmentBufferOffset, "v@:QQ");
		class_addMethod(E, sel_registerName("setVertexBytes:length:atIndex:"), (IMP)encSetVertexBytes, "v@:r^vQQ");
		class_addMethod(E, sel_registerName("setFragmentBytes:length:atIndex:"), (IMP)encSetFragmentBytes, "v@:r^vQQ");
		class_addMethod(E, sel_registerName("setVertexTexture:atIndex:"), (IMP)encSetVertexTexture, "v@:@Q");
		class_addMethod(E, sel_registerName("setFragmentTexture:atIndex:"), (IMP)encSetFragmentTexture, "v@:@Q");
		class_addMethod(E, sel_registerName("setVertexSamplerState:atIndex:"), (IMP)encSetVertexSampler, "v@:@Q");
		class_addMethod(E, sel_registerName("setFragmentSamplerState:atIndex:"), (IMP)encSetFragmentSampler, "v@:@Q");
		class_addMethod(E, sel_registerName("setFragmentTexture:atTextureIndex:samplerState:atSamplerIndex:"),
		                (IMP)encSetFragmentTextureSampler, "v@:@Q@Q");
		class_addMethod(E, sel_registerName("drawPrimitives:vertexStart:vertexCount:"), (IMP)encDraw1, "v@:QQQ");
		class_addMethod(E, sel_registerName("drawPrimitives:vertexStart:vertexCount:instanceCount:"), (IMP)encDraw, "v@:QQQQ");
		class_addMethod(E, sel_registerName("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:"),
		                (IMP)encDrawIndexed1, "v@:QQQ@Q");
		class_addMethod(E, sel_registerName("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:"),
		                (IMP)encDrawIndexed, "v@:QQQ@QQ");
		addEncoderExtras(E);
		objc_registerClassPair(gRenderEncoderClass);
	}

	/* Texture Class */
	gTextureClass = makeCustomClass("OP2MetalTexture", "_MTLResource", "MTLTexture", (IMP)textureDealloc);
	if (gTextureClass) {
		declareProtocolFamily(gTextureClass, "MTLTexture");
		declareProtocolFamily(gTextureClass, "MTLResource");
		Protocol *tiProto = objc_getProtocol("MTLTextureImplementation");
		if (tiProto) {
			class_addProtocol(gTextureClass, tiProto);
		}
		class_addMethod(gTextureClass, sel_registerName("device"), (IMP)textureDevice, "@@:");
		class_addMethod(gTextureClass, sel_registerName("textureType"), (IMP)textureType, "Q@:");
		class_addMethod(gTextureClass, sel_registerName("pixelFormat"), (IMP)texturePixelFormat, "Q@:");
		class_addMethod(gTextureClass, sel_registerName("width"), (IMP)textureWidth, "Q@:");
		class_addMethod(gTextureClass, sel_registerName("height"), (IMP)textureHeight, "Q@:");
		class_addMethod(gTextureClass, sel_registerName("depth"), (IMP)textureDepth, "Q@:");
		class_addMethod(gTextureClass, sel_registerName("mipmapLevelCount"), (IMP)textureMipmapLevelCount, "Q@:");
		class_addMethod(gTextureClass, sel_registerName("sampleCount"), (IMP)textureSampleCount, "Q@:");
		class_addMethod(gTextureClass, sel_registerName("arrayLength"), (IMP)textureArrayLength, "Q@:");
		class_addMethod(gTextureClass, sel_registerName("usage"), (IMP)textureUsage, "Q@:");
		class_addMethod(gTextureClass, sel_registerName("isFramebufferOnly"), (IMP)textureIsFramebufferOnly, "B@:");
		class_addMethod(gTextureClass, sel_registerName("iosurface"), (IMP)textureIOSurface, "^v@:");
		class_addMethod(gTextureClass, sel_registerName("iosurfacePlane"), (IMP)textureIOSurfacePlane, "Q@:");
		class_addMethod(gTextureClass, sel_registerName("isDrawable"), (IMP)textureIsDrawable, "B@:");
		class_addMethod(gTextureClass, sel_registerName("isCompressed"), (IMP)textureIsCompressed, "B@:");
		class_addMethod(gTextureClass, sel_registerName("compressionFeedback"), (IMP)textureCompressionFeedback, "q@:");
		class_addMethod(gTextureClass, sel_registerName("uniqueIdentifier"), (IMP)textureUniqueID, "Q@:");
		class_addMethod(gTextureClass, sel_registerName("allocatedSize"), (IMP)textureAllocatedSize, "Q@:");
		class_addMethod(gTextureClass, sel_registerName("gpuAddress"), (IMP)textureGPUAddress, "Q@:");
		class_addMethod(gTextureClass, sel_registerName("swizzleKey"), (IMP)textureSwizzleKey, "I@:");
		class_addMethod(gTextureClass, sel_registerName("swizzle"), (IMP)textureSwizzle, "{?=CCCC}@:");
		class_addMethod(gTextureClass, sel_registerName("numFaces"), (IMP)textureNumFaces, "Q@:");
		class_addMethod(gTextureClass, sel_registerName("rotation"), (IMP)textureRotation, "Q@:");
		class_addMethod(gTextureClass, sel_registerName("storageMode"), (IMP)textureStorageMode, "Q@:");
		class_addMethod(gTextureClass, sel_registerName("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"),
		                (IMP)textureReplace, "v@:{?={?=QQQ}{?=QQQ}}Qr^vQ");
		class_addMethod(gTextureClass, sel_registerName("replaceRegion:mipmapLevel:slice:withBytes:bytesPerRow:bytesPerImage:"),
		                (IMP)textureReplaceSlice, "v@:{?={?=QQQ}{?=QQQ}}QQr^vQQ");
		class_addMethod(gTextureClass, sel_registerName("getBytes:bytesPerRow:fromRegion:mipmapLevel:"),
		                (IMP)textureGetBytes, "v@:^vQ{?={?=QQQ}{?=QQQ}}Q");
		class_addMethod(gTextureClass,
		                sel_registerName("getBytes:bytesPerRow:bytesPerImage:fromRegion:mipmapLevel:slice:"),
		                (IMP)textureGetBytesSlice, "v@:^vQQ{?={?=QQQ}{?=QQQ}}QQ");
		class_addMethod(gTextureClass, sel_registerName("newTextureViewWithPixelFormat:"), (IMP)textureNewViewFormat,
		                "@@:Q");
		class_addMethod(gTextureClass, sel_registerName("parentTexture"), (IMP)textureParent, "@@:");
		class_addMethod(gTextureClass, sel_registerName("parentRelativeLevel"), (IMP)textureParentLevel, "Q@:");
		class_addMethod(gTextureClass, sel_registerName("parentRelativeSlice"), (IMP)textureParentSlice, "Q@:");
		class_addMethod(gTextureClass, sel_registerName("newTextureViewWithPixelFormat:textureType:levels:slices:"),
		                (IMP)textureNewView, "@@:QQ{_NSRange=QQ}{_NSRange=QQ}");
		class_addMethod(gTextureClass,
		                sel_registerName("newTextureViewWithPixelFormat:textureType:levels:slices:swizzle:"),
		                (IMP)textureNewViewSwizzle, "@@:QQ{_NSRange=QQ}{_NSRange=QQ}{?=CCCC}");
		class_addMethod(gTextureClass, sel_registerName("protectionOptions"), (IMP)objectProtectionOptions, "Q@:");
		objc_registerClassPair(gTextureClass);
	}

	/* Render Pipeline State Class */
	gPipelineClass = makeCustomClass("OP2MetalRenderPipelineState", "_MTLRenderPipelineState", "MTLRenderPipelineState", (IMP)pipelineDealloc);
	if (gPipelineClass) {
		declareProtocolFamily(gPipelineClass, "MTLRenderPipelineState");
		class_addMethod(gPipelineClass, sel_registerName("device"), (IMP)objectDevice, "@@:");
		class_addMethod(gPipelineClass, sel_registerName("maxTotalThreadsPerThreadgroup"), (IMP)pipelineMaxTotalThreads, "Q@:");
		class_addMethod(gPipelineClass, sel_registerName("threadgroupSizeMatchesTileSize"), (IMP)pipelineThreadgroupMatchesTile, "B@:");
		class_addMethod(gPipelineClass, sel_registerName("imageblockSampleLength"), (IMP)pipelineImageblockSampleLength, "Q@:");
		objc_registerClassPair(gPipelineClass);
	}

	/* Buffer Class */
	gBufferClass = makeCustomClass("OP2MetalBuffer", "_MTLResource", "MTLBuffer", (IMP)bufferDealloc);
	if (gBufferClass) {
		class_addMethod(gBufferClass, sel_registerName("contents"), (IMP)bufferContents, "^v@:");
		class_addMethod(gBufferClass, sel_registerName("length"), (IMP)bufferLength, "Q@:");
		class_addMethod(gBufferClass, sel_registerName("resourceOptions"), (IMP)bufferOptions, "Q@:");
		class_addMethod(gBufferClass, sel_registerName("storageMode"), (IMP)bufferStorageMode, "Q@:");
		class_addMethod(gBufferClass, sel_registerName("cpuCacheMode"), (IMP)bufferCacheMode, "Q@:");
		class_addMethod(gBufferClass, sel_registerName("hazardTrackingMode"), (IMP)bufferHazardMode, "Q@:");
		class_addMethod(gBufferClass, sel_registerName("allocatedSize"), (IMP)bufferAllocatedSize, "Q@:");
		class_addMethod(gBufferClass, sel_registerName("didModifyRange:"), (IMP)bufferDidModify, "v@:{_NSRange=QQ}");
		class_addMethod(gBufferClass, sel_registerName("gpuAddress"), (IMP)bufferGPUAddress, "Q@:");
		class_addMethod(gBufferClass, sel_registerName("setPurgeableState:"), (IMP)bufferPurgeable, "Q@:Q");
		objc_registerClassPair(gBufferClass);
	}

	/* Library Class */
	gLibraryClass = makeCustomClass("OP2MetalLibrary", "_MTLLibrary", "MTLLibrary", (IMP)libraryDealloc);
	if (gLibraryClass) {
		class_addMethod(gLibraryClass, sel_registerName("functionNames"), (IMP)libraryFunctionNames, "@@:");
		class_addMethod(gLibraryClass, sel_registerName("newFunctionWithName:"), (IMP)libraryNewFunction, "@@:@");
		class_addMethod(gLibraryClass, sel_registerName("newFunctionWithName:constantValues:error:"), (IMP)libraryNewFunctionConstants, "@@:@@^@");
		class_addMethod(gLibraryClass, sel_registerName("newFunctionWithDescriptor:error:"),
		                (IMP)libraryNewFunctionDescriptor, "@@:@^@");
		class_addMethod(gLibraryClass, sel_registerName("type"), (IMP)libraryType, "Q@:");
		objc_registerClassPair(gLibraryClass);
	}

	/* Function Class */
	gFunctionClass = makeCustomClass("OP2MetalFunction", "_MTLFunction", "MTLFunction", (IMP)functionDealloc);
	if (gFunctionClass) {
		class_addMethod(gFunctionClass, sel_registerName("name"), (IMP)functionName, "@@:");
		class_addMethod(gFunctionClass,
		                sel_registerName("newSpecializedFunctionWithDescriptor:destinationArchive:functionCache:error:"),
		                (IMP)functionNewSpecialized, "@@:@@@^@");
		class_addMethod(gFunctionClass, sel_registerName("functionType"), (IMP)functionType, "Q@:");
		objc_registerClassPair(gFunctionClass);
	}

	/* G5b: sampler states on the GPU (a stub with no sampler when the GPU is not there) */
	gSamplerClass = makeCustomClass("OP2MetalSamplerState", "_MTLSamplerState", "MTLSamplerState", (IMP)samplerDealloc);
	if (gSamplerClass) {
		objc_registerClassPair(gSamplerClass);
		class_addMethod(device, sel_registerName("newSamplerStateWithDescriptor:"), (IMP)deviceNewSampler, "@@:@");
	}
	gDepthStateClass = makeCustomClass("OP2MetalDepthStencilState", "_MTLDepthStencilState", "MTLDepthStencilState",
	                                   (IMP)depthStateDealloc);
	if (gDepthStateClass) {
		objc_registerClassPair(gDepthStateClass);
		class_addMethod(device, sel_registerName("newDepthStencilStateWithDescriptor:"), (IMP)deviceNewDepthStencilState,
		                "@@:@");
	}
	installFCHooks();
	gLayoutClass = makeCustomClass("OP2MetalTextureLayout", "NSObject", NULL, (IMP)layoutDealloc);
	if (gLayoutClass) {
		const char *sizes[] = { "size", "allocatedSize", "sizeInBytes", "totalSize", "byteSize" };
		for (unsigned i = 0; i < sizeof sizes / sizeof sizes[0]; i++)
			class_addMethod(gLayoutClass, sel_registerName(sizes[i]), (IMP)layoutSize, "Q@:");
		class_addMethod(gLayoutClass, sel_registerName("alignment"), (IMP)layoutAlign, "Q@:");
		class_addMethod(gLayoutClass, sel_registerName("bytesPerRow"), (IMP)layoutBpr, "Q@:");
		class_addMethod(gLayoutClass, sel_registerName("rowBytes"), (IMP)layoutBpr, "Q@:");
		objc_registerClassPair(gLayoutClass);
		/*
		 * OFF (round fable-32): answering made SpringBoard build its 648x648 ASTC dock material through the layout
		 * (watermark, copyFromLinearBytes:...toTextureMemory:..., finalizeTextureMemory:, none of them here) and the
		 * dock came out black; nil sends it down the plain-texture path that worked. The Wallpaper crash it was meant
		 * to fix was IOSurfaceCopyAllValues answering NULL (kernel OP2Surface sel 9/10). Boot-arg-free switch: the
		 * environment, OP2METAL_TEXLAYOUT=1.
		 */
		if (getenv("OP2METAL_TEXLAYOUT"))
			class_addMethod(device, sel_registerName("newTextureLayoutWithDescriptor:isHeapOrBufferBacked:"),
			                (IMP)deviceNewTextureLayout, "@@:@B");
	}

	/* compute (2026-12-08): before the stubs, which no longer include the compute pipeline */
	installCompute(device);

	/* Descriptor Stubs */
	for (unsigned i = 0; i < STUB_COUNT; i++) {
		gStubClass[i] = makeCustomClass(gStubSpecs[i].cls, gStubSpecs[i].base, gStubSpecs[i].protocol, NULL);
		if (gStubClass[i]) {
			objc_registerClassPair(gStubClass[i]);
			class_addMethod(device, sel_registerName(gStubSpecs[i].selector), (IMP)stubFactory, "@@:@");
		}
	}

	Class traced[] = { device, gQueueClass, gCommandBufferClass, gBlitEncoderClass, gRenderEncoderClass,
		gTextureClass, gPipelineClass, gBufferClass, gLibraryClass, gFunctionClass };
	for (unsigned i = 0; i < sizeof(traced) / sizeof(traced[0]); i++)
		traceInherited(traced[i]);
}
