/*
 * op2sliderd (OnePlus 2, iOS 15, 2026-12-24): alert-slider Focus controller.
 *
 * Kernel slider thread (OP2Buttons.cpp) sets kern.op2slidermode: 0 = top (normal), 1 = middle (silence; kernel also
 * mutes the speaker itself), 2 = bottom (Focus mode). This daemon polls kern.op2slidermode (100 ms) and turns iOS 15
 * Focus on/off through DoNotDisturb.framework's client classes.
 *
 * Run with no arguments: daemon loop (supervised by /usr/local/bin/op2ssh as root; do NOT also install
 * userland/op2slider/com.op2.sliderd.plist into LaunchDaemons, or two daemons would run).
 *   op2sliderd --probe          list methods of the DND classes used, to stdout and /var/tmp/op2sliderd.log
 *   op2sliderd --focus on|off   turn Focus on/off once (for testing from ssh or serial shell)
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <dlfcn.h>
#import <stdarg.h>
#import <string.h>
#import <stdio.h>
#import <sys/sysctl.h>
#import <unistd.h>
#import <spawn.h>
#import <signal.h>
#import <mach-o/dyld.h>
#import <UIKit/UIKit.h>
#import <fcntl.h>

#define LOG_PATH  "/var/tmp/op2sliderd.log"
#define UUID_PATH "/var/tmp/op2sliderd.uuid"
#define CLIENT_ID @"com.op2.sliderd"

static NSString *gModeId = @"com.apple.donotdisturb.mode.default";

static id msg0(id o, SEL s) { return ((id (*)(id, SEL))objc_msgSend)(o, s); }
static id msg1(id o, SEL s, id a) { return ((id (*)(id, SEL, id))objc_msgSend)(o, s, a); }
static id msg3(id o, SEL s, id a, id b, id c) { return ((id (*)(id, SEL, id, id, id))objc_msgSend)(o, s, a, b, c); }

static void
say(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	char line[240];
	vsnprintf(line, sizeof line, fmt, ap);
	va_end(ap);

	@autoreleasepool {
		NSString *s = [NSString stringWithFormat:@"%@ %s\n",
		    [NSDateFormatter localizedStringFromDate:[NSDate date] dateStyle:NSDateFormatterNoStyle
		    timeStyle:NSDateFormatterMediumStyle], line];
		int fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644);
		if (fd >= 0) {
			write(fd, s.UTF8String, strlen(s.UTF8String));
			close(fd);
		}
		if (strncmp(line, "OP2 FOCUS:", 10) == 0) {
			char kb[220];
			snprintf(kb, sizeof kb, "%s", line);
			sysctlbyname("kern.op2keep", NULL, 0, kb, strlen(kb));
		}
	}
	fprintf(stdout, "%s\n", line);
	fflush(stdout);
}

static BOOL
responds(id o, const char *sel)
{
	return o != nil && [o respondsToSelector:NSSelectorFromString(@(sel))];
}

static Class
cls(const char *name)
{
	Class c = NSClassFromString(@(name));
	if (!c) {
		say("OP2 FOCUS: class %s missing", name);
	}
	return c;
}

static void
dumpMethods(Class c, BOOL classMethods, NSMutableString *out)
{
	Class target = classMethods ? object_getClass((id)c) : c;
	unsigned int n = 0;
	Method *ms = class_copyMethodList(target, &n);
	for (unsigned int i = 0; i < n; i++) {
		SEL s = method_getName(ms[i]);
		const char *t = method_getTypeEncoding(ms[i]);
		[out appendFormat:@"%c %s %s\n", classMethods ? '+' : '-', sel_getName(s), t ? t : ""];
	}
	if (ms) free(ms);
}

static void
probeAll(void)
{
	const char *names[] = {
		"DNDModeAssertionService", "DNDModeSelectionService", "DNDModeAssertionDetails",
		"DNDMutableModeAssertionDetails", "DNDModeAssertionLifetime", "DNDModeAssertionUserRequestedLifetime",
		"DNDRequestDetails", "DNDModeAssertion", NULL
	};
	for (int i = 0; names[i]; i++) {
		Class c = NSClassFromString(@(names[i]));
		NSMutableString *m = [NSMutableString stringWithFormat:@"== %s (%p)\n", names[i], (void *)c];
		if (c) {
			dumpMethods(c, YES, m);
			dumpMethods(c, NO, m);
		}
		const char *s = m.UTF8String;
		say("%s", s);
	}
}

static id
makeService(const char *className)
{
	Class c = cls(className);
	if (!c) return nil;
	id svc = nil;
	if ([c respondsToSelector:NSSelectorFromString(@"sharedInstance")]) {
		svc = msg0(c, NSSelectorFromString(@"sharedInstance"));
	}
	if (!svc) {
		id a = [c alloc];
		if (responds(a, "initWithClientIdentifier:")) {
			svc = msg1(a, NSSelectorFromString(@"initWithClientIdentifier:"), CLIENT_ID);
		} else if (responds(a, "_initWithClientIdentifier:")) {
			svc = msg1(a, NSSelectorFromString(@"_initWithClientIdentifier:"), CLIENT_ID);
		} else {
			svc = msg0(a, @selector(init));
		}
	}
	say("OP2 FOCUS: service %s -> %s", className, svc ? [[svc description] UTF8String] : "nil");
	return svc;
}

static id
makeLifetime(void)
{
	const char *cnames[] = { "DNDModeAssertionLifetime", "DNDModeAssertionUserRequestedLifetime", NULL };
	SEL sel = NSSelectorFromString(@"lifetimeWithDuration:");
	for (int i = 0; cnames[i]; i++) {
		Class c = NSClassFromString(@(cnames[i]));
		if (!c) continue;
		if ([c respondsToSelector:sel]) {
			id l = ((id (*)(id, SEL, double))objc_msgSend)(c, sel, 30.0 * 24 * 3600);
			if (l) return l;
		}
		id a = [c alloc];
		if (responds(a, "lifetimeWithDuration:")) {
			id l = ((id (*)(id, SEL, double))objc_msgSend)(a, sel, 30.0 * 24 * 3600);
			if (l) return l;
		}
	}
	return nil;
}

static id
makeDetails(NSString *uuid, NSString *modeId)
{
	const char *cnames[] = { "DNDModeAssertionDetails", "DNDMutableModeAssertionDetails", NULL };
	for (int i = 0; cnames[i]; i++) {
		Class c = NSClassFromString(@(cnames[i]));
		if (!c) continue;
		SEL u = NSSelectorFromString(@"userRequestedAssertionDetailsWithIdentifier:modeIdentifier:lifetime:");
		id lt = makeLifetime();
		if (lt && [c respondsToSelector:u]) {
			id d = msg3(c, u, uuid, modeId, lt);
			if (d) { say("OP2 FOCUS: details via userRequested... (%s)", cnames[i]); return d; }
		}
		SEL wd = NSSelectorFromString(@"detailsWithIdentifier:modeIdentifier:lifetime:");
		if (lt && [c respondsToSelector:wd]) {
			id d = msg3(c, wd, uuid, modeId, lt);
			if (d) { say("OP2 FOCUS: details via detailsWith... (%s)", cnames[i]); return d; }
		}
		/* last resort: initWithClientIdentifier:modeIdentifier:lifetimeType:activeDateInterval:userVisibleEndDate: */
		id a = [c alloc];
		SEL ini = NSSelectorFromString(@"initWithClientIdentifier:modeIdentifier:lifetimeType:activeDateInterval:userVisibleEndDate:");
		if (responds(a, "initWithClientIdentifier:modeIdentifier:lifetimeType:activeDateInterval:userVisibleEndDate:")) {
			NSDateInterval *di = [[NSDateInterval alloc] initWithStartDate:[NSDate date]
			    duration:30.0 * 24 * 3600];
			id d = ((id (*)(id, SEL, id, id, long long, id, id))objc_msgSend)(a, ini, CLIENT_ID, modeId, 1, di, nil);
			if (d) { say("OP2 FOCUS: details via initWith... (%s)", cnames[i]); return d; }
		}
	}
	say("OP2 FOCUS: could not build mode assertion details");
	return nil;
}

static id
makeRequestDetails(void)
{
	Class c = NSClassFromString(@"DNDRequestDetails");
	if (!c) return nil;
	id a = [c alloc];
	id r = nil;
	if (responds(a, "_initWithClientIdentifier:"))
		r = msg1(a, NSSelectorFromString(@"_initWithClientIdentifier:"), CLIENT_ID);
	else if (responds(a, "initWithClientIdentifier:"))
		r = msg1(a, NSSelectorFromString(@"initWithClientIdentifier:"), CLIENT_ID);
	else
		r = msg0(a, @selector(init));
	if (r && responds(r, "setClientIdentifier:"))
		msg1(r, NSSelectorFromString(@"setClientIdentifier:"), CLIENT_ID);
	return r;
}

static BOOL
focusOn(void)
{
	NSString *uuid = [[NSUUID UUID] UUIDString];
	id details = makeDetails(uuid, gModeId);
	if (!details) return NO;

	/* 1: DNDModeAssertionService takeModeAssertionWithDetails:error: */
	id svcA = makeService("DNDModeAssertionService");
	if (responds(svcA, "takeModeAssertionWithDetails:error:")) {
		NSError *err = nil;
		id assertion = ((id (*)(id, SEL, id, NSError **))objc_msgSend)(svcA,
		    NSSelectorFromString(@"takeModeAssertionWithDetails:error:"), details, &err);
		say("OP2 FOCUS: takeModeAssertion -> %s err %s", assertion ? "OK" : "nil",
		    err ? [[err description] UTF8String] : "none");
		if (assertion != nil) {
			[uuid writeToFile:@"/var/tmp/op2sliderd.uuid" atomically:YES encoding:NSUTF8StringEncoding error:nil];
			return YES;
		}
	}

	/* 2: DNDModeSelectionService activateModeWithDetails:withRequestDetails:completionHandler: */
	id svcB = makeService("DNDModeSelectionService");
	SEL act = NSSelectorFromString(@"activateModeWithDetails:withRequestDetails:completionHandler:");
	if (responds(svcB, "activateModeWithDetails:withRequestDetails:completionHandler:")) {
		id req = makeRequestDetails();
		__block BOOL done = NO;
		dispatch_semaphore_t sem = dispatch_semaphore_create(0);
		void (^cb)(id, id) = ^(id a, id e) {
			done = (a != nil) || (e == nil);
			say("OP2 FOCUS: activateMode callback assertion %s err %s", a ? "yes" : "nil",
			    e ? [[e description] UTF8String] : "none");
			dispatch_semaphore_signal(sem);
		};
		((void (*)(id, SEL, id, id, id))objc_msgSend)(svcB, act, details, req, cb);
		dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 4LL * NSEC_PER_SEC));
		say("OP2 FOCUS: activateMode returned done=%d", done);
		if (done) {
			[uuid writeToFile:@"/var/tmp/op2sliderd.uuid" atomically:YES encoding:NSUTF8StringEncoding error:nil];
			return YES;
		}
	}

	/* 3: async takeModeAssertionWithDetails:requestDetails:completionHandler: on service A */
	if (responds(svcA, "takeModeAssertionWithDetails:requestDetails:completionHandler:")) {
		id req = makeRequestDetails();
		__block BOOL done = NO;
		dispatch_semaphore_t sem = dispatch_semaphore_create(0);
		void (^cb)(id, id) = ^(id a, id e) {
			done = (a != nil);
			say("OP2 FOCUS: async take callback assertion %s err %s", a ? "yes" : "nil",
			    e ? [[e description] UTF8String] : "none");
			dispatch_semaphore_signal(sem);
		};
		((void (*)(id, SEL, id, id, id))objc_msgSend)(svcA,
		    NSSelectorFromString(@"takeModeAssertionWithDetails:requestDetails:completionHandler:"), details, req, cb);
		dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 4LL * NSEC_PER_SEC));
		if (done) {
			[uuid writeToFile:@"/var/tmp/op2sliderd.uuid" atomically:YES encoding:NSUTF8StringEncoding error:nil];
			return YES;
		}
	}
	say("OP2 FOCUS: all Focus ON attempts failed");
	return NO;
}

static BOOL
tryOffOn(id svc, NSString *uuid)
{
	if (!svc) return NO;
	BOOL anyOK = NO;
	if (uuid.length > 0 && responds(svc, "invalidateModeAssertionWithUUID:error:")) {
		NSError *err = nil;
		BOOL ok = ((BOOL (*)(id, SEL, id, NSError **))objc_msgSend)(svc,
		    NSSelectorFromString(@"invalidateModeAssertionWithUUID:error:"), uuid, &err);
		say("OP2 FOCUS: invalidateModeAssertionWithUUID(%s) -> %d err %s", [[svc class] ? NSStringFromClass([svc class]) : @"?" UTF8String] ?: "?", uuid.UTF8String, ok,
		    err ? [[err description] UTF8String] : "none");
		anyOK = anyOK || ok;
	}
	if (responds(svc, "invalidateActiveModeAssertionWithError:")) {
		NSError *err = nil;
		BOOL ok = ((BOOL (*)(id, SEL, NSError **))objc_msgSend)(svc,
		    NSSelectorFromString(@"invalidateActiveModeAssertionWithError:"), &err);
		say("OP2 FOCUS: invalidateActiveModeAssertion on %s -> %d err %s", object_getClassName(svc), ok,
		    err ? [[err description] UTF8String] : "none");
		anyOK = anyOK || ok;
	}
	if (responds(svc, "invalidateAllActiveModeAssertionsWithError:")) {
		NSError *err = nil;
		BOOL ok = ((BOOL (*)(id, SEL, NSError **))objc_msgSend)(svc,
		    NSSelectorFromString(@"invalidateAllActiveModeAssertionsWithError:"), &err);
		say("OP2 FOCUS: invalidateAllActiveModeAssertions on %s -> %d err %s", object_getClassName(svc), ok,
		    err ? [[err description] UTF8String] : "none");
		anyOK = anyOK || ok;
	}
	return anyOK;
}

static BOOL
asyncInvalidate(id svc, SEL sel, id uuidOrNil)
{
	if (!responds(svc, sel_getName(sel))) return NO;
	id req = makeRequestDetails();
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	__block BOOL okFlag = NO;
	void (^cb)(id, id) = ^(id a, id e) {
		okFlag = (e == nil);
		say("OP2 FOCUS: async invalidate callback a=%s e=%s", a ? [a description].UTF8String : "nil",
		    e ? [e description].UTF8String : "none");
		dispatch_semaphore_signal(sem);
	};
	if (uuidOrNil) {
		((void (*)(id, SEL, id, id, id))objc_msgSend)(svc, sel, uuidOrNil, req, cb);
	} else {
		((void (*)(id, SEL, id, id))objc_msgSend)(svc, sel, req, cb);
	}
	dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 3LL * NSEC_PER_SEC));
	return okFlag;
}

static BOOL
focusOff(void)
{
	NSString *uuid = [NSString stringWithContentsOfFile:@"/var/tmp/op2sliderd.uuid" encoding:NSUTF8StringEncoding error:nil];
	uuid = [uuid stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];

	id svcA = makeService("DNDModeAssertionService");
	BOOL ok = tryOffOn(svcA, uuid.length ? uuid : nil);

	id svcB = makeService("DNDModeSelectionService");
	if (uuid.length > 0) {
		ok = asyncInvalidate(svcB, NSSelectorFromString(@"invalidateModeAssertionWithUUID:withRequestDetails:completionHandler:"), uuid) || ok;
	}
	ok = asyncInvalidate(svcB, NSSelectorFromString(@"invalidateAllActiveModeAssertionsWithRequestDetails:completionHandler:"), nil) || ok;
	if (ok) {
		[[NSFileManager defaultManager] removeItemAtPath:@"/var/tmp/op2sliderd.uuid" error:nil];
	}
	say("OP2 FOCUS: Focus OFF handled (success %d, uuid kept %d)", ok, [[NSFileManager defaultManager] fileExistsAtPath:@"/var/tmp/op2sliderd.uuid"]);
	return ok;
}

extern int notify_register_check(const char *name, int *out_token);
extern int notify_get_state(int token, uint64_t *state64);
extern int notify_set_state(int token, uint64_t state64);
extern int notify_post(const char *name);
extern int notify_cancel(int token);

static id
avSystemController(void)
{
	Class c = NSClassFromString(@"AVSystemController");
	if (!c) return nil;
	SEL s = NSSelectorFromString(@"sharedAVSystemController");
	if ([c respondsToSelector:s]) return msg0(c, s);
	return msg0(c, NSSelectorFromString(@"sharedInstance"));
}

static float
readIosVolume(void)
{
	id svc = avSystemController();
	float v = -1.0f;
	NSString *name = nil;
	if (responds(svc, "getActiveCategoryVolume:andName:")) {
		BOOL ok = ((BOOL (*)(id, SEL, float *, NSString **))objc_msgSend)(svc,
		    NSSelectorFromString(@"getActiveCategoryVolume:andName:"), &v, &name);
		if (!ok || v < 0.0f || v > 1.0f) return -1.0f;
	}
	return v;
}

static void
notifySpringBoardHUD(BOOL mute)
{
	int tok = -1;
	if (notify_register_check("com.op2.ringerhud", &tok) == 0) {
		notify_set_state(tok, mute ? 1 : 0);
		notify_post("com.op2.ringerhud");
		notify_cancel(tok);
	}
}

static void
setSilentMode(BOOL mute)
{
	extern void *dlopen(const char *, int);
	static BOOL checkedMg = NO;
	if (!checkedMg) {
		checkedMg = YES;
		dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_NOW);
		BOOL (*mgBool)(CFStringRef) = (BOOL (*)(CFStringRef))dlsym(dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_NOW), "MGGetBoolAnswer");
		if (mgBool) say("OP2 FOCUS: MGGetBoolAnswer(ringer-switch)=%d", mgBool(CFSTR("ringer-switch")));
	}
	if (!mute && responds(avSystemController(), "setAttribute:forKey:error:")) {
		/* clear any leftover FullMute from earlier builds, never set FullMute on silent */
		((BOOL (*)(id, SEL, id, NSString *, NSError **))objc_msgSend)(avSystemController(),
		    NSSelectorFromString(@"setAttribute:forKey:error:"), @(NO),
		    @"AVSystemController_FullMuteAttribute", NULL);
	}
	int tok = -1;
	uint64_t before = 999, after = 999;
	int reg = notify_register_check("com.apple.springboard.ringerstate", &tok);
	if (reg == 0) {
		notify_get_state(tok, &before);
		notify_set_state(tok, mute ? 0 : 1);
		notify_post("com.apple.springboard.ringerstate");
		notify_get_state(tok, &after);
		notify_cancel(tok);
	}
	CFPreferencesSetAppValue(CFSTR("ringerMuted"), mute ? kCFBooleanTrue : kCFBooleanFalse,
	    CFSTR("com.apple.preferences.sounds"));
	CFPreferencesAppSynchronize(CFSTR("com.apple.preferences.sounds"));
	float v = readIosVolume();
	say("OP2 FOCUS: ringer silent %s ringerNotify reg=%d %llu->%llu iosVol=%.4f",
	    mute ? "ON" : "OFF", reg, (unsigned long long)before, (unsigned long long)after, v);
	notifySpringBoardHUD(mute);

}

static void
volBridgeStep(int lastKernVol, int kernVol)
{
	float delta = (float)(kernVol - lastKernVol) / 1000.0f;
	id svc = avSystemController();
	BOOL ok = NO;
	if (responds(svc, "changeActiveCategoryVolumeBy:")) {
		ok = ((BOOL (*)(id, SEL, float))objc_msgSend)(svc,
		    NSSelectorFromString(@"changeActiveCategoryVolumeBy:"), delta);
	}
	say("OP2 FOCUS: vol bridge kern %d->%d (delta %.3f) ok=%d", lastKernVol, kernVol, delta, ok);
}

static void
daemonLoop(void)
{
	signal(SIGCHLD, SIG_IGN);
	dlopen("/System/Library/PrivateFrameworks/Celestial.framework/Celestial", RTLD_NOW);
	if (access(LOG_PATH, F_OK) != 0) close(open(LOG_PATH, O_WRONLY | O_CREAT, 0644));
	say("OP2 FOCUS: op2sliderd started (pid %d)", getpid());
	int lastMode = -1, lastApplied = -1, lastKernVol = -1;
	float lastIosVol = -1.0f;
	for (;;) {
		int mode = 0;
		size_t sz = sizeof mode;
		int err = sysctlbyname("kern.op2slidermode", &mode, &sz, NULL, 0);
		int kv = -1;
		size_t ksz = sizeof kv;
		if (sysctlbyname("kern.op2volume", &kv, &ksz, NULL, 0) == 0) {
			if (lastKernVol >= 0 && kv != lastKernVol) {
				volBridgeStep(lastKernVol, kv);
				lastKernVol = kv;
				usleep(20000);
			}
			lastKernVol = kv;
		}
		float iv = readIosVolume();
		if (iv >= 0.0f) {
			if (lastIosVol >= 0.0f && (iv > lastIosVol + 0.002f || iv < lastIosVol - 0.002f)) {
				int nv = (int)(iv * 1000.0f + 0.5f);
				if (nv < 0) nv = 0;
				if (nv > 1000) nv = 1000;
				if (nv != kv) {
					int serr = sysctlbyname("kern.op2volume", NULL, 0, &nv, sizeof nv);
					lastKernVol = nv;
					say("OP2 FOCUS: ios->kern vol %.4f -> kern %d serr=%d", iv, nv, serr);
				}
			}
			lastIosVol = iv;
		}
		if (err == 0 && mode >= 0 && mode <= 2 && mode != lastMode) {
			int prev = lastMode;
			lastMode = mode;
			if (mode == 1) {
				say("OP2 FOCUS: slider middle: silent mode ON");
				setSilentMode(YES);
			} else if (prev == 1) {
				say("OP2 FOCUS: slider left middle: silent mode OFF");
				setSilentMode(NO);
			}
			if (mode == 2) {
				if (lastApplied != 2) {
					say("OP2 FOCUS: slider bottom: turning Focus ON");
					focusOn();
					lastApplied = 2;
				}
			} else {
				say("OP2 FOCUS: slider mode %d: turning Focus OFF if ours", mode);
				BOOL ownedBefore = [[NSFileManager defaultManager] fileExistsAtPath:@"/var/tmp/op2sliderd.uuid"];
				if (ownedBefore || lastApplied == 2)
					focusOff();
				else if (lastApplied == -1) {
					/* startup in non-bottom position: never touch user's own Focus state */
					lastApplied = 0;
					continue;
				}
				lastApplied = 0;
			}
		}
		usleep(100 * 1000);
	}
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		dlopen("/System/Library/PrivateFrameworks/DoNotDisturb.framework/DoNotDisturb", RTLD_NOW);
		if (argc >= 2 && strcmp(argv[1], "--status") == 0) {
			int m = -1; size_t ms = sizeof m;
			sysctlbyname("kern.op2slidermode", &m, &ms, NULL, 0);
			int v = -1; size_t vs = sizeof v;
			sysctlbyname("kern.op2volume", &v, &vs, NULL, 0);
			printf("slidermode=%d volume_permille=%d uuid_file=%d\n", m, v,
			    access("/var/tmp/op2sliderd.uuid", F_OK) == 0);
			return 0;
		}
		if (argc >= 3 && strcmp(argv[1], "--silent") == 0) {
			dlopen("/System/Library/PrivateFrameworks/Celestial.framework/Celestial", RTLD_NOW);
			setSilentMode(strcmp(argv[2], "on") == 0);
			return 0;
		}
		if (argc >= 3 && strcmp(argv[1], "--volstep") == 0) {
			dlopen("/System/Library/PrivateFrameworks/Celestial.framework/Celestial", RTLD_NOW);
			volBridgeStep(1000, 1000 + (int)(atof(argv[2]) * 1000.0));
			return 0;
		}
		if (argc >= 3 && strcmp(argv[1], "--focus") == 0) {
			if (strcmp(argv[2], "on") == 0) return focusOn() ? 0 : 1;
			return focusOff() ? 0 : 1;
		}
		if (argc >= 2 && strcmp(argv[1], "--probe") == 0) {
			probeAll();
			return 0;
		}
		daemonLoop();
	}
	return 0;
}
