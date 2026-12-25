/*
 * Native flashlight UI bridge for the OnePlus 2 (iOS 15), 2026-12-25.
 *
 * Kernel driver bsd/dev/op2_torch.c exposes /dev/op2torch:
 *   write 4-byte uint32 thousandths (0 = off, 1..1000 = level; ASCII "on"/"off" also accepted),
 *   read  4-byte uint32 current desired thousandths.
 *
 * Apple path on iOS 15.6:
 *   Control Center (CCUIFlashlightModule) / lock screen (CSQuickActionsViewController) -> AVFlashlight (+hasFlashlight
 *   gated by MobileGestalt camera-flash) -> XPC to mediaserverd -> CoreMedia FigFlashlight -> CMCapture
 *   BWFigCaptureDeviceVendor (copyStreamForFlashlightWithPosition:deviceType:forDevice:) -> stream setProperty:value:
 *   with key "TorchLevel" (float 0..1).
 *
 * libop2video.dylib is already DYLD-inserted into SpringBoard and mediaserverd by the kernel (kern_exec.c):
 *   - In SpringBoard and mediaserverd: +[AVFlashlight hasFlashlight] returns YES when /dev/op2torch exists.
 *   - In mediaserverd: +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendor] returns our tiny vendor/device/stream
 *     objects to callers from CoreMedia/CMCapture (FigFlashlight), driving /dev/op2torch; all other callers get the
 *     original vendor.
 *
 * Boot-arg op2torch=0 removes /dev/op2torch, so every hook falls back to stock behavior.
 */
#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <mach-o/dyld.h>
#import <dlfcn.h>
#import <fcntl.h>
#import <unistd.h>
#import <pthread.h>
#import <stdio.h>
#import <string.h>
#import <stdarg.h>
#define TORCH_DEV "/dev/op2torch"

static pthread_mutex_t torch_lock = PTHREAD_MUTEX_INITIALIZER;
static int torch_fd = -1;

static void
tl_log(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n <= 0) return;
	if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
	int fd = open("/tmp/op2torch.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
	if (fd >= 0) {
		write(fd, buf, n);
		write(fd, "\n", 1);
		close(fd);
	}
	int cfd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (cfd >= 0) {
		write(cfd, "[tl] ", 5);
		write(cfd, buf, n);
		write(cfd, "\n", 1);
		close(cfd);
	}
}

static BOOL
tl_driver_present(void)
{
	return access(TORCH_DEV, F_OK) == 0;
}

static void
tl_write_permille(uint32_t permille)
{
	if (permille > 1000) permille = 1000;
	pthread_mutex_lock(&torch_lock);
	if (torch_fd < 0) torch_fd = open(TORCH_DEV, O_WRONLY);
	ssize_t w = torch_fd >= 0 ? write(torch_fd, &permille, sizeof(permille)) : -1;
	if (w != (ssize_t)sizeof(permille) && torch_fd >= 0) {
		close(torch_fd);
		torch_fd = -1;
	}
	pthread_mutex_unlock(&torch_lock);
	if (permille == 0 || permille == 1000) tl_log("OP2 TORCH HOOK: write %u (%s)", permille, w == 4 ? "ok" : "FAILED");
}

/* ---- +[AVFlashlight hasFlashlight] ---- */
static IMP orig_has_flashlight = NULL;
static BOOL
hook_has_flashlight(id self, SEL _cmd)
{
	if (tl_driver_present()) return YES;
	return orig_has_flashlight ? ((BOOL (*)(id, SEL))orig_has_flashlight)(self, _cmd) : NO;
}

/* ---- OP2Torch vendor / device / stream classes ---- */
static Class vendor_class, device_class, stream_class;
static IMP orig_shared_vendor = NULL;

static IMP orig_is_available = NULL;
static BOOL
hook_av_is_available(id self, SEL _cmd)
{
	if (tl_driver_present()) return YES;
	return orig_is_available ? ((BOOL (*)(id, SEL))orig_is_available)(self, _cmd) : NO;
}

static id
sh_vendor(id self, SEL _cmd)
{
	/* Only FigFlashlight's own code in CMCapture gets our vendor; camera/video callers get Apple's real vendor. */
	if (tl_driver_present()) {
		void *ret = __builtin_extract_return_addr(__builtin_return_address(0));
		Dl_info info;
		memset(&info, 0, sizeof(info));
		if (dladdr(ret, &info) && info.dli_fbase && info.dli_fname &&
		    strstr(info.dli_fname, "CMCapture") != NULL) {
			unsigned long off = (unsigned long)((char *)ret - (char *)info.dli_fbase);
			/* FigFlashlight.o (FigFlashlightCreate .. _flashlight_setLevelInternal): CMCapture + 0x145a00..0x146788 */
			if (off >= 0x145a00UL && off < 0x146788UL) {
				static id ours = nil;
				@try {
					if (ours == nil) ours = [[vendor_class alloc] init];
				} @catch (...) { return nil; }
				tl_log("OP2 TORCH HOOK: vendor for FigFlashlight off=0x%lx", off);
				return ours;
			}
		}
	}
	return orig_shared_vendor ? ((id (*)(id, SEL))orig_shared_vendor)(self, _cmd) : nil;
}

static int
v_register(id self, SEL sel, int pid, id desc, int prio, BOOL steal, BOOL share, id handler)
{
	tl_log("OP2 TORCH HOOK: register client pid=%d", pid);
	return 1;
}

static id
v_copy_device(id self, SEL sel, int client, BOOL inform, int *err)
{
	if (err) *err = 0;
	return [[device_class alloc] init];
}

static id
v_copy_stream(id self, SEL sel, int position, int type, id device)
{
	if (device && object_getClass(device) == device_class) {
		return [[stream_class alloc] init];
	}
	return nil;
}

static void
v_take_back(id self, SEL sel, id device, int client, BOOL inform)
{
	tl_write_permille(0);
}

static BOOL
v_active_equals(id self, SEL sel, id device)
{
	return device == nil || object_getClass(device) == device_class;
}

static id
s_supported_props(id self, SEL sel)
{
	return (id)CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

static float
s_max_torch_level(id self, SEL sel)
{
	(void)self; (void)sel;
	return 1.0f;   /* iOS 15.6 _flashlight_SetLevel clamps the requested level to maxTorchLevel */
}

static int
s_set_prop(id self, SEL sel, id key, id value)
{
	if (key && CFEqual((CFTypeRef)key, CFSTR("TorchLevel"))) {
		float level = 0;
		if (value && CFGetTypeID((CFTypeRef)value) == CFNumberGetTypeID()) {
			CFNumberGetValue((CFNumberRef)value, kCFNumberFloatType, &level);
		}
		if (level < 0) level = 0;
		if (level > 1) level = 1;
		uint32_t permille = (uint32_t)(level * 1000.0f + 0.5f);
		tl_write_permille(permille);
		static int lv_logs = 0;
		if (lv_logs < 60) { lv_logs++; tl_log("OP2 TORCH HOOK: TorchLevel %.3f -> %u", level, permille); }
		printf("OP2 TORCH HOOK: TorchLevel %.3f -> %u\n", level, permille);
		fflush(stdout);
	}
	return 0;
}

static void
v_unregister(id self, SEL sel, id client)
{
	tl_log("OP2 TORCH HOOK: unregisterCallbacksForClient");
}

/* Safety net: no unknown selector may ever abort mediaserverd. Return 8 zero bytes. */
static id
tl_methodSignatureForSelector(id self, SEL sel)
{
	(void)self; (void)sel;
	return [NSMethodSignature signatureWithObjCTypes:"q@:"];
}
static void
tl_forwardInvocation(id self, SEL sel, NSInvocation *inv)
{
	char name[256] = {0};
	const char *sn = sel_getName(sel);
	if (sn) { strncpy(name, sn, sizeof(name) - 1); }
	static int fwd_logs = 0;
	if (fwd_logs < 40) { fwd_logs++; tl_log("OP2 TORCH HOOK: forwardInvocation unhandled %s", name); }
	if (inv) {
		uint64_t zero = 0;
		[inv setReturnValue:&zero];
	}
}

struct tl_mdef { const char *s; const char *t; IMP imp; };

static Class
make_cls(const char *name, const struct tl_mdef *defs, size_t n)
{
	Class c = objc_getClass(name);
	if (c) return c;
	c = objc_allocateClassPair(objc_getClass("NSObject"), name, 0);
	for (size_t i = 0; i < n; i++) {
		class_addMethod(c, sel_registerName(defs[i].s), defs[i].imp, defs[i].t);
	}
	objc_registerClassPair(c);
	return c;
}

static void
setup_torch_classes(void)
{
	static const struct tl_mdef vm[] = {
		{ "registerClientWithPID:clientDescription:clientPriority:canStealFromClientsWithSamePriority:deviceSharingWithOtherClientsAllowed:deviceAvailabilityChangedHandler:",
		  "i@:i@iBB@", (IMP)v_register },
		{ "copyDeviceForClient:informClientWhenDeviceAvailableAgain:error:", "@@:iB^i", (IMP)v_copy_device },
		{ "copyStreamForFlashlightWithPosition:deviceType:forDevice:", "@@:ii@", (IMP)v_copy_stream },
		{ "takeBackDevice:forClient:informClientWhenDeviceAvailableAgain:", "v@:@iB", (IMP)v_take_back },
		{ "activeDeviceEquals:", "B@:@", (IMP)v_active_equals },
		{ "unregisterCallbacksForClient:", "v@:@", (IMP)v_unregister },
		{ "methodSignatureForSelector:", "@@:@", (IMP)tl_methodSignatureForSelector },
		{ "forwardInvocation:", "v@:@", (IMP)tl_forwardInvocation },
	};
	static const struct tl_mdef sm[] = {
		{ "supportedProperties", "@@:", (IMP)s_supported_props },
		{ "maxTorchLevel", "f@:", (IMP)s_max_torch_level },
		{ "setProperty:value:", "i@:@@", (IMP)s_set_prop },
		{ "methodSignatureForSelector:", "@@:@", (IMP)tl_methodSignatureForSelector },
		{ "forwardInvocation:", "v@:@", (IMP)tl_forwardInvocation },
	};
	static const struct tl_mdef dm[] = {
		{ "methodSignatureForSelector:", "@@:@", (IMP)tl_methodSignatureForSelector },
		{ "forwardInvocation:", "v@:@", (IMP)tl_forwardInvocation },
	};
	if (!vendor_class) vendor_class = make_cls("OP2TorchVendor", vm, sizeof(vm) / sizeof(vm[0]));
	if (!device_class) device_class = make_cls("OP2TorchDevice", dm, sizeof(dm) / sizeof(dm[0]));
	if (!stream_class) stream_class = make_cls("OP2TorchStream", sm, sizeof(sm) / sizeof(sm[0]));
}

__attribute__((constructor))
static void
op2_torch_hook_init(void)
{
	const char *prog = getprogname();
	if (!prog) return;
	BOOL is_sb = strcmp(prog, "SpringBoard") == 0;
	BOOL is_msd = strcmp(prog, "mediaserverd") == 0;
	if (!is_sb && !is_msd) return;

	(void)dlopen("/System/Library/Frameworks/AVFoundation.framework/AVFoundation", RTLD_LAZY);
	Class av = NSClassFromString(@"AVFlashlight");
	if (av) {
		Method m = class_getClassMethod(av, sel_registerName("hasFlashlight"));
		if (m && !orig_has_flashlight) {
			orig_has_flashlight = method_getImplementation(m);
			method_setImplementation(m, (IMP)hook_has_flashlight);
		}
		Method ia = class_getInstanceMethod(av, sel_registerName("isAvailable"));
		if (ia && !orig_is_available) {
			orig_is_available = method_getImplementation(ia);
			method_setImplementation(ia, (IMP)hook_av_is_available);
		}
	}

	if (is_msd && tl_driver_present()) {
		(void)dlopen("/System/Library/PrivateFrameworks/CMCapture.framework/CMCapture", RTLD_LAZY);
		setup_torch_classes();
		Class vc = NSClassFromString(@"BWFigCaptureDeviceVendor");
		Method sm = vc ? class_getClassMethod(vc, sel_registerName("sharedCaptureDeviceVendor")) : NULL;
		if (sm && !orig_shared_vendor) {
			orig_shared_vendor = method_getImplementation(sm);
			method_setImplementation(sm, (IMP)sh_vendor);
		}
		tl_log("OP2 TORCH HOOK: mediaserverd init hasFlashlight=%d sharedVendorHook=%d", av != nil, sm != NULL);
	} else if (is_sb) {
		tl_log("OP2 TORCH HOOK: SpringBoard init hasFlashlightHook=%d driver=%d",
		       orig_has_flashlight != NULL, tl_driver_present());
	}
}
