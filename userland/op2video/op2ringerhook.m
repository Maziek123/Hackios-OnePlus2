#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <dispatch/dispatch.h>
#import <notify.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>

static void
rhud_log(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n <= 0) return;
	if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
	int fd = open("/tmp/rhud_hook.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
	if (fd < 0) return;
	write(fd, buf, n);
	write(fd, "\n", 1);
	close(fd);
}

static void
apply_ringer(BOOL want)
{
	@autoreleasepool {
		@try {
			Class wsCls = objc_getClass("SBWorkspace");
			id ws = wsCls ? ((id (*)(id, SEL))objc_msgSend)(wsCls, sel_registerName("mainWorkspace")) : nil;
			id rc = ws ? ((id (*)(id, SEL))objc_msgSend)(ws, sel_registerName("ringerControl")) : nil;
			if (!rc) {
				rhud_log("OP2 RHUD: no ringerControl ws=%p", ws);
				return;
			}
			BOOL cur = ((BOOL (*)(id, SEL))objc_msgSend)(rc, sel_registerName("isRingerMuted"));
			if (cur != want) {
				((void (*)(id, SEL, BOOL))objc_msgSend)(rc, sel_registerName("setRingerMuted:"), want);
			}
			((void (*)(id, SEL, BOOL))objc_msgSend)(rc, sel_registerName("activateRingerHUDFromMuteSwitch:"), !want);
			rhud_log("OP2 RHUD: applied want=%d was=%d", want, cur);
		} @catch (NSException *e) {
			rhud_log("OP2 RHUD: exception %s", [[e name] UTF8String]);
		}
	}
}

__attribute__((constructor))
static void
op2_ringer_hook_init(void)
{
	if (strcmp(getprogname(), "SpringBoard") != 0) return;
	static int tok = 0;
	uint32_t r = notify_register_dispatch("com.op2.ringerhud", &tok, dispatch_get_main_queue(), ^(int t) {
		uint64_t st = 0;
		notify_get_state(t, &st);
		apply_ringer(st != 0);
	});
	rhud_log("OP2 RHUD: hook loaded in SpringBoard reg=%u tok=%d", r, tok);
}
