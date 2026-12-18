/*
 * op2log.h (2026-12-16): lines from our audio plug-ins in mediaserverd into the phone's kernel log (USB log), through
 * OP2GPU's log-only connection ('OP2L', method 0x7c, the same way as libop2video), and into /private/var/tmp/op2va.log.
 */
#ifndef OP2LOG_H
#define OP2LOG_H
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <CoreFoundation/CoreFoundation.h>

#ifdef OP2LOG_TEST                                /* tools/oslog-test.c, on the Mac */
static char op2_last[2048];
__attribute__((unused)) static void
op2_say(unsigned usbMax, const char *msg)
{
	(void)usbMax;
	snprintf(op2_last, sizeof op2_last, "%s", msg);
}
#else
typedef mach_port_t io_object_t_;
extern CFMutableDictionaryRef IOServiceMatching(const char *);
extern io_object_t_ IOServiceGetMatchingService(mach_port_t, CFDictionaryRef);
extern kern_return_t IOServiceOpen(io_object_t_, task_port_t, uint32_t, mach_port_t *);
extern kern_return_t IOObjectRelease(io_object_t_);
extern kern_return_t IOConnectCallStructMethod(mach_port_t, uint32_t, const void *, size_t, void *, size_t *);

/* The first usbMax lines of this plug-in go to the USB log (183 characters a piece), the first 6000 to the file. */
__attribute__((unused)) static void
op2_say(unsigned usbMax, const char *msg)
{
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	static mach_port_t conn;
	static unsigned lines;
	static int tried, fd = -1;
	pthread_mutex_lock(&lock);
	if (!tried) {
		tried = 1;
		io_object_t_ s = IOServiceGetMatchingService(0, IOServiceMatching("OP2GPU"));
		if (s) {
			IOServiceOpen(s, mach_task_self(), 0x4f50324c, &conn);
			IOObjectRelease(s);
		}
		fd = open("/private/var/tmp/op2va.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
	}
	lines++;
	if (conn && lines <= usbMax) {
		size_t n = strlen(msg), o = 0;
		do {
			char line[200];
			int k = snprintf(line, sizeof line, "VA%s %.183s", o ? "+" : "", msg + o);
			IOConnectCallStructMethod(conn, 0x7c, line, (size_t)k, NULL, NULL);
			o += 183;
		} while (o < n && o < 549);
	}
	if (fd >= 0 && lines <= 6000) {
		dprintf(fd, "[%d] %s\n", getpid(), msg);
	}
	pthread_mutex_unlock(&lock);
}
#endif

__attribute__((unused, format(printf, 1, 2))) static void
op2_log(const char *fmt, ...)
{
	char b[700];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof b, fmt, ap);
	va_end(ap);
	op2_say(1500, b);
}
#endif
