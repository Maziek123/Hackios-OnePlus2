/*
 * op2selftest (2026-12-08): why does the default HEIC wallpaper decode to nothing? In SpringBoard only.
 *
 * The probe in OP2Surface.cpp showed CMPhoto's HEIC tiles (512x512 '420f') and canvases created and freed with
 * every byte zero and no write unlock: the decode fails before anything is written. CMPhoto takes its tile path
 * (VTTileDecompressionSession), where only Apple's VCPHEVC can decode; ours (no tile support) is never asked.
 *
 *  1. stderr into a pipe; lines that look decoder-related go to the kernel log ("V SpringBoard: E ..."). The kernel
 *     starts SpringBoard with OS_ACTIVITY_DT_MODE=YES (kern_exec.c), so its os_log lines land on stderr too.
 *  2. 120 s after start: the registered decoders for hvc1/hev1 (VTCopyVideoDecoderList, by dlsym).
 *  3. ImageIO on the default wallpaper's HEIC (the same call SpringBoard makes): status, type, count, image size;
 *     drawn into a 64x64 bitmap: non-zero / opaque pixels, centre, time.
 * In mediaserverd (2026-12-08: it restarted ~17 times during those decodes, no crash line): stderr from the
 * start (the kernel gives it OS_ACTIVITY_DT_MODE and a log-only OP2GPU connection), first 4 instances of a boot.
 * Kernel log budget is shared with the decoder (150 lines per process); E lines max 60, only from the
 * self-test's start (start-up noise before it is dropped).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>

void op2_video_log(const char *fmt, ...);   /* OP2H264Decoder.c */
extern const char *getprogname(void);

#define WALLDIR "/Library/Wallpaper/Stills/iPhone/1880.WWDC_2021-414w-736h@3x~iphone.wallpaper/"

static int sOrigErr = -1;
static volatile int sForward;   /* from the self-test's start: earlier lines are start-up noise */

static int
interesting(const char *l)
{
	static const char *const keys[] = { "HEVC", "hevc", "HEIF", "heif", "HEIC", "heic", "VCP", "Tile", "tile",
		"CMPhoto", "ImageIO", "decod", "Decod", "VTD", "VideoToolbox", "codec", "Codec", "Wallpaper", "wallpaper",
		"IOSurface", "rror", "fail", "Fail", "hvc1", "abort", "xit", "ermina", "ssert", "xception", "rash",
		"xpc", "XPC", "imeout", "atchdog", NULL };
	if (strncmp(l, "OP2H264:", 8) == 0)
		return 0;
	for (int i = 0; keys[i]; i++)
		if (strstr(l, keys[i]))
			return 1;
	return 0;
}

static void *
stderr_reader(void *arg)
{
	int fd = (int)(long)arg;
	char buf[4096], line[512];
	size_t n = 0;
	unsigned sent = 0;
	for (;;) {
		ssize_t r = read(fd, buf, sizeof buf);
		if (r <= 0)
			break;
		if (sOrigErr >= 0)
			(void)write(sOrigErr, buf, (size_t)r);
		for (ssize_t i = 0; i < r; i++) {
			char c = buf[i];
			if (c == '\n' || n == sizeof line - 1) {
				line[n] = 0;
				if (n && sForward && sent < 60 && interesting(line)) {
					/* the useful part of a DT-mode line is after the process/thread prefix: keep the tail */
					const char *p = line;
					size_t len = strlen(p);
					if (len > 100) {
						const char *q = strstr(p, "] ");
						if (q && (size_t)(q - p) < len - 20)
							p = q + 2;
					}
					op2_video_log("E %.100s", p);
					sent++;
					if (strlen(p) > 100) {
						op2_video_log("E+ %.100s", p + 100);
						sent++;
					}
				}
				n = 0;
				if (c == '\n')
					continue;
			}
			line[n++] = c;
		}
	}
	return NULL;
}

static void
capture_stderr(void)
{
	int p[2];
	if (pipe(p) != 0)
		return;
	sOrigErr = dup(2);
	dup2(p[1], 2);
	close(p[1]);
	setvbuf(stderr, NULL, _IOLBF, 0);
	pthread_t t;
	pthread_create(&t, NULL, stderr_reader, (void *)(long)p[0]);
	pthread_detach(t);
}

static void
cfs(CFTypeRef v, char *b, size_t n)
{
	b[0] = 0;
	if (!v)
		return;
	if (CFGetTypeID(v) == CFStringGetTypeID()) {
		CFStringGetCString(v, b, (CFIndex)n, kCFStringEncodingUTF8);
	} else if (CFGetTypeID(v) == CFNumberGetTypeID()) {
		long long x = 0;
		CFNumberGetValue(v, kCFNumberLongLongType, &x);
		snprintf(b, n, "%lld", x);
	} else if (CFGetTypeID(v) == CFBooleanGetTypeID()) {
		snprintf(b, n, "%s", CFBooleanGetValue(v) ? "yes" : "no");
	} else {
		snprintf(b, n, "?");
	}
}

static void
decoder_list(void)
{
	OSStatus (*copyList)(CFDictionaryRef, CFArrayRef *) =
	    dlsym(RTLD_DEFAULT, "VTCopyVideoDecoderList");
	if (!copyList) {
		op2_video_log("T decoder list: VTCopyVideoDecoderList missing");
		return;
	}
	CFArrayRef a = NULL;
	OSStatus st = copyList(NULL, &a);
	CFIndex n = a ? CFArrayGetCount(a) : 0;
	op2_video_log("T decoder list -> %d, %ld decoders", (int)st, (long)n);
	for (CFIndex i = 0; i < n; i++) {
		CFDictionaryRef d = CFArrayGetValueAtIndex(a, i);
		if (CFGetTypeID(d) != CFDictionaryGetTypeID())
			continue;
		CFNumberRef ct = CFDictionaryGetValue(d, CFSTR("CodecType"));
		int code = 0;
		if (ct)
			CFNumberGetValue(ct, kCFNumberSInt32Type, &code);
		if (code != 'hvc1' && code != 'hev1' && code != 'avc1')
			continue;
		char id[80], name[40], hw[8], rating[16];
		cfs(CFDictionaryGetValue(d, CFSTR("DecoderID")), id, sizeof id);
		cfs(CFDictionaryGetValue(d, CFSTR("CodecName")), name, sizeof name);
		cfs(CFDictionaryGetValue(d, CFSTR("IsHardwareAccelerated")), hw, sizeof hw);
		cfs(CFDictionaryGetValue(d, CFSTR("VTRating")), rating, sizeof rating);
		op2_video_log("T  %c%c%c%c %s '%s' hw %s rating %s (%ld keys)", (char)(code >> 24), (char)(code >> 16),
		    (char)(code >> 8), (char)code, id, name, hw[0] ? hw : "-", rating[0] ? rating : "-",
		    (long)CFDictionaryGetCount(d));
	}
	if (a)
		CFRelease(a);
}

static double
ms_since(uint64_t t0)
{
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	return (double)(mach_absolute_time() - t0) * tb.numer / tb.denom / 1e6;
}

static void
decode_one(const char *path, int thumb)
{
	uint64_t t0 = mach_absolute_time();
	CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, (CFIndex)strlen(path), false);
	CGImageSourceRef src = url ? CGImageSourceCreateWithURL(url, NULL) : NULL;
	const char *base = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
	if (!src) {
		op2_video_log("T %.60s: no image source (exists %d)", base, access(path, R_OK) == 0);
		if (url) CFRelease(url);
		return;
	}
	char type[48];
	cfs(CGImageSourceGetType(src), type, sizeof type);
	op2_video_log("T %.60s: status %d type %s count %ld", base, (int)CGImageSourceGetStatus(src), type,
	    (long)CGImageSourceGetCount(src));
	CGImageRef img;
	if (thumb) {
		int px = 256;
		CFNumberRef num = CFNumberCreate(NULL, kCFNumberIntType, &px);
		const void *k[] = { kCGImageSourceCreateThumbnailFromImageAlways, kCGImageSourceThumbnailMaxPixelSize };
		const void *v[] = { kCFBooleanTrue, num };
		CFDictionaryRef o = CFDictionaryCreate(NULL, k, v, 2, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);
		img = CGImageSourceCreateThumbnailAtIndex(src, 0, o);
		CFRelease(o);
		CFRelease(num);
	} else {
		img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
	}
	if (!img) {
		op2_video_log("T  %s -> NULL after %.0f ms (status %d)", thumb ? "thumbnail" : "image", ms_since(t0),
		    (int)CGImageSourceGetStatusAtIndex(src, 0));
		CFRelease(src);
		CFRelease(url);
		return;
	}
	op2_video_log("T  %s %zux%zu bpc %zu bpp %zu alpha %d after %.0f ms", thumb ? "thumbnail" : "image",
	    CGImageGetWidth(img), CGImageGetHeight(img), CGImageGetBitsPerComponent(img), CGImageGetBitsPerPixel(img),
	    (int)CGImageGetAlphaInfo(img), ms_since(t0));
	static uint32_t px[64 * 64];
	memset(px, 0, sizeof px);
	CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
	CGContextRef ctx = CGBitmapContextCreate(px, 64, 64, 8, 64 * 4, cs,
	    kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
	if (ctx) {
		CGContextDrawImage(ctx, CGRectMake(0, 0, 64, 64), img);
		CGContextRelease(ctx);
		unsigned nz = 0, opaque = 0;
		uint32_t lo = 0xffffffff, hi = 0;
		for (int i = 0; i < 64 * 64; i++) {
			nz += px[i] != 0;
			opaque += (px[i] >> 24) == 0xff;
			lo = px[i] < lo ? px[i] : lo;
			hi = px[i] > hi ? px[i] : hi;
		}
		op2_video_log("T  drawn 64x64: nz %u opaque %u lo %08x hi %08x centre %08x, %.0f ms total", nz, opaque, lo,
		    hi, px[32 * 64 + 32], ms_since(t0));
	} else {
		op2_video_log("T  no bitmap context");
	}
	CGColorSpaceRelease(cs);
	CGImageRelease(img);
	CFRelease(src);
	CFRelease(url);
}

static void *
selftest(void *arg)
{
	(void)arg;
	sleep(120);   /* 2026-12-08: after Setup is up (the 10 s start competed with it; Setup hit its launch watchdog) */
	sForward = 1;
	op2_video_log("T self-test start");
	decoder_list();
	/* the thumbnail only: the 2592x2592 decode held SpringBoard for 110 s (2026-12-08 17:00 boot) */
	decode_one(WALLDIR "1880.WWDC_2021.thumbnail-414w-736h@3x~iphone.heic", 0);
	op2_video_log("T self-test done");
	return NULL;
}

__attribute__((constructor)) static void
op2_selftest_init(void)
{
	if (access("/private/var/tmp/op2noselftest", F_OK) == 0)
		return;
	if (strcmp(getprogname(), "mediaserverd") == 0) {
		/* forward from the start, the first 4 instances of a boot only (it restarted ~17 times) */
		int n = 0;
		long bt = 0, fbt = -1;
		struct timeval tv;
		size_t len = sizeof tv;
		if (sysctlbyname("kern.boottime", &tv, &len, NULL, 0) == 0)
			bt = (long)tv.tv_sec;
		FILE *f = fopen("/private/var/tmp/op2msd.count", "r");
		if (f) {
			if (fscanf(f, "%ld %d", &fbt, &n) != 2 || fbt != bt)
				n = 0;   /* another boot's count */
			fclose(f);
		}
		f = fopen("/private/var/tmp/op2msd.count", "w");
		if (f) {
			fprintf(f, "%ld %d\n", bt, n + 1);
			fclose(f);
		}
		op2_video_log("T mediaserverd instance %d (pid %d)", n + 1, getpid());
		if (n >= 4)
			return;
		sForward = 1;
		capture_stderr();
		return;
	}
	/*
	 * SpringBoard: opt-in since 2026-12-08 18:00 (create /private/var/tmp/op2selftest). In the two boots with the
	 * self-test at ~150 s (17:29, 17:49) backboardd never read a Home press and the screen stopped drawing after the
	 * display slept; every boot before (self-test at 10 s, or none) read Home normally. stderr capture goes with it.
	 */
	if (strcmp(getprogname(), "SpringBoard") != 0 || access("/private/var/tmp/op2selftest", F_OK) != 0)
		return;
	capture_stderr();
	pthread_t t;
	pthread_create(&t, NULL, selftest, NULL);
	pthread_detach(t);
}
