/*
 * op2heictest (2026-12-14): which step of a HEIC decode fails? In Settings (Preferences) only.
 *
 * The wallpaper previews (474x840, one HEVC picture each) stay empty: CMPhoto makes the output surface, frees it
 * untouched, and our decoder is never asked for a real session (only for CMPhoto's 512x512 availability probe, which
 * passes). No log line says why. So make the same calls ImageIO makes, and log every result ("V Preferences: H ..."):
 *   1. CMPhoto: session, container, image, with its default path (tile session) and with UseVTDecompression
 *   2. VideoToolbox with the picture's own format description: tile session with and without CMPhoto's decoder
 *      specification, the three properties CMPhoto reads from it, and a plain decompression session
 * Call forms read off the iOS 15.6 cache (ImageIO copyIOSurface 0x181d7791c; CMPhoto 0x1e02c1a70, 0x1e02c0f40,
 * 0x1e02c18f8, 0x1e0316000; VideoToolbox 0x1951834fc).
 *
 * Round 2 (2026-12-14): surfaces fixed (-6662 gone), now -12780 and no hint where from. Every error of iOS's media code
 * goes through CoreMedia's FigSignalErrorAt: it adds one to a counter, then takes a lock to keep the last error.
 * The catcher holds that lock, so the thread with the error waits there; it reads that thread's call chain, logs it
 * ("C ..." lines, addresses of the unslid iOS 15.6 cache), and lets it go. Only data is read; no code is changed.
 *
 * A marker file is there while the test runs: if it is found at the next start the test crashed, and it never runs
 * again. /private/var/tmp/op2noheictest also turns it off.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <pthread.h>
#include <string.h>
#include <unistd.h>

void op2_video_log(const char *fmt, ...);   /* OP2H264Decoder.c */
extern const char *getprogname(void);

#define HEIC "/Library/Wallpaper/Stills/iPhone/1880.WWDC_2021-414w-736h@3x~iphone.wallpaper/" \
	"1880.WWDC_2021.thumbnail-414w-736h@3x~iphone.heic"
#define MARK "/private/var/tmp/op2heictest.running"
#define OFF  "/private/var/tmp/op2noheictest"
#define H(...) op2_video_log("H " __VA_ARGS__)

static CFDataRef
read_file(const char *path)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return NULL;
	CFMutableDataRef d = CFDataCreateMutable(NULL, 0);
	UInt8 buf[16384];
	ssize_t r;
	while ((r = read(fd, buf, sizeof buf)) > 0)
		CFDataAppendBytes(d, buf, (CFIndex)r);
	close(fd);
	return d;
}

/* CoreMedia 15.6 (19G71), read off FigSignalErrorAt and the function at 0x18a57d3ac it calls */
#define CM_SIGNAL   0x18a5365ecull   /* FigSignalErrorAt */
#define CM_KEEP     0x18a57d3acull   /* keeps the last error, under the lock */
#define CM_KEEP_END 0x18a57d534ull
#define CM_LAST     0x1f508fe90ull   /* the last error's code */
#define CM_COUNT    0x1f508fff0ull   /* errors so far */
#define CM_LOCK     0x1f5090010ull   /* FigSimpleMutex * */

static void (*sLock)(void *), (*sUnlock)(void *);
static intptr_t sSlide;
static void *sMutex;
static volatile int sDone, sHeld;

static int
catcher_init(void)
{
	int32_t (*sig)(int32_t, const char *, const char *, const char *, const char *, const char *, void *) =
	    dlsym(RTLD_DEFAULT, "FigSignalErrorAt");
	sLock = dlsym(RTLD_DEFAULT, "FigSimpleMutexLock");
	sUnlock = dlsym(RTLD_DEFAULT, "FigSimpleMutexUnlock");
	if (!sig || !sLock || !sUnlock)
		return 0;
	sSlide = (intptr_t)sig - (intptr_t)CM_SIGNAL;
	if (sSlide & 0x3fff)
		return 0;   /* another CoreMedia: the addresses above are not its */
	unsigned before = *(volatile unsigned *)(CM_COUNT + sSlide);
	sig(-31999, NULL, NULL, NULL, NULL, NULL, NULL);   /* sets the lock up, and proves the addresses */
	unsigned after = *(volatile unsigned *)(CM_COUNT + sSlide);
	if (after - before < 1 || after - before > 50 || *(volatile int32_t *)(CM_LAST + sSlide) != -31999)
		return 0;
	sMutex = *(void *volatile *)(CM_LOCK + sSlide);
	return sMutex != NULL;
}

/* log the call chain of every thread that waits inside CM_KEEP */
static int
catch_waiting(void)
{
	thread_act_array_t th = NULL;
	mach_msg_type_number_t n = 0;
	int found = 0;
	if (task_threads(mach_task_self(), &th, &n) != KERN_SUCCESS)
		return 0;
	for (mach_msg_type_number_t i = 0; i < n; i++) {
		arm_thread_state64_t st;
		mach_msg_type_number_t c = ARM_THREAD_STATE64_COUNT;
		if (th[i] != mach_thread_self() &&
		    thread_get_state(th[i], ARM_THREAD_STATE64, (thread_state_t)&st, &c) == KERN_SUCCESS) {
			uint64_t pc[24], fp = st.__fp, frame[2];
			int k = 0, in = -1;
			while (k < 24 && fp && !(fp & 7)) {
				vm_size_t got = 0;   /* a copy that fails instead of a crash when fp is not a frame */
				if (vm_read_overwrite(mach_task_self(), (vm_address_t)fp, 16, (vm_address_t)frame, &got) !=
				    KERN_SUCCESS || got != 16)
					break;
				pc[k] = (frame[1] & 0x7fffffffffull) - (uint64_t)sSlide;
				if (pc[k] >= CM_KEEP && pc[k] < CM_KEEP_END)
					in = k;
				k++;
				if (frame[0] <= fp)
					break;
				fp = frame[0];
			}
			if (in >= 0) {
				char b[120];
				size_t o = 0;
				found++;
				for (int f = in + 2, l = 0; f < k && l < 16; f++, l++) {
					o += (size_t)snprintf(b + o, sizeof b - o, " %llx", pc[f]);
					if (l % 8 == 7 || f == k - 1) {
						op2_video_log("C%s%s", l < 8 ? "" : "+", b);
						o = 0;
					}
				}
			}
		}
		mach_port_deallocate(mach_task_self(), th[i]);
	}
	vm_deallocate(mach_task_self(), (vm_address_t)th, n * sizeof *th);
	return found;
}

static void *
catcher_start(void *arg)
{
	(void)arg;
	volatile unsigned *count = (volatile unsigned *)(CM_COUNT + sSlide);
	unsigned seen = *count, logged = 0;
	sLock(sMutex);
	seen = *count;
	sHeld = 1;
	for (int ms = 0; !sDone && ms < 20000 && logged < 24; ms++) {
		if (*count != seen) {
			usleep(3000);   /* counted, not at the lock yet */
			seen = *count;
			logged += (unsigned)catch_waiting();
			sUnlock(sMutex);
			usleep(1000);   /* it takes the lock, keeps its error and goes on */
			sLock(sMutex);
		}
		usleep(1000);
	}
	sUnlock(sMutex);
	H("catcher: %u errors caught, %u counted", logged, seen);
	return NULL;
}

static void
show_buffer(const char *what, CVPixelBufferRef pb)
{
	OSType f = CVPixelBufferGetPixelFormatType(pb);
	unsigned nz = 0, n = 0;
	if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) == 0) {
		int planar = CVPixelBufferIsPlanar(pb);
		const UInt8 *p = planar ? CVPixelBufferGetBaseAddressOfPlane(pb, 0) : CVPixelBufferGetBaseAddress(pb);
		size_t bpr = planar ? CVPixelBufferGetBytesPerRowOfPlane(pb, 0) : CVPixelBufferGetBytesPerRow(pb);
		size_t h = CVPixelBufferGetHeight(pb), w = CVPixelBufferGetWidth(pb);
		for (size_t y = 0; p && y < h; y += 40)
			for (size_t x = 0; x < w; x += 40, n++)
				nz += p[y * bpr + x] != 0;
		CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
	}
	H("%s: %zux%zu '%c%c%c%c', %u of %u samples not zero", what, CVPixelBufferGetWidth(pb), CVPixelBufferGetHeight(pb),
	    (char)(f >> 24), (char)(f >> 16), (char)(f >> 8), (char)f, nz, n);
}

static void
tile_done(void *a, void *b, OSStatus st, uint32_t info, void *img)
{
	(void)a; (void)b; (void)info; (void)img;
	H("tile callback %d", (int)st);
}

static void
frame_done(void *a, void *b, OSStatus st, VTDecodeInfoFlags info, CVImageBufferRef img, CMTime t, CMTime d)
{
	(void)a; (void)b; (void)t; (void)d;
	H("frame callback %d info %u image %s", (int)st, (unsigned)info, img ? "yes" : "no");
	if (img)
		show_buffer("frame", img);
}

static void
vt_steps(CMFormatDescriptionRef fd)
{
	OSStatus (*tileCreate)(CFAllocatorRef, CMFormatDescriptionRef, CFDictionaryRef, void *, void *, CFTypeRef *) =
	    dlsym(RTLD_DEFAULT, "VTTileDecompressionSessionCreate");
	void (*tileInvalidate)(CFTypeRef) = dlsym(RTLD_DEFAULT, "VTTileDecompressionSessionInvalidate");
	CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fd);
	H("format '%c%c%c%c' %dx%d", (char)(CMFormatDescriptionGetMediaSubType(fd) >> 24),
	    (char)(CMFormatDescriptionGetMediaSubType(fd) >> 16), (char)(CMFormatDescriptionGetMediaSubType(fd) >> 8),
	    (char)CMFormatDescriptionGetMediaSubType(fd), dim.width, dim.height);
	const void *k[] = { CFSTR("EnableHardwareAcceleratedVideoDecoder") }, *v[] = { kCFBooleanTrue };
	CFDictionaryRef hw = CFDictionaryCreate(NULL, k, v, 1, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	for (int i = 0; tileCreate && i < 2; i++) {
		CFTypeRef s = NULL;
		OSStatus st = tileCreate(NULL, fd, i ? hw : NULL, (void *)tile_done, NULL, &s);
		H("tile session (%s) -> %d", i ? "CMPhoto's specification" : "no specification", (int)st);
		if (st == 0 && s) {
			static const CFStringRef props[] = { CFSTR("CanvasPixelBufferAttributes"),
				CFSTR("TileDecoderRequirements"), CFSTR("PixelBufferPool") };
			for (int p = 0; p < 3; p++) {
				CFTypeRef val = NULL;
				st = VTSessionCopyProperty((VTSessionRef)s, props[p], NULL, &val);
				H(" property %d -> %d, %s", p, (int)st, val ? "value" : "none");
				if (val) CFRelease(val);
			}
			if (tileInvalidate)
				tileInvalidate(s);
		}
		if (s) CFRelease(s);
	}
	VTDecompressionOutputCallbackRecord cb = { frame_done, NULL };
	VTDecompressionSessionRef ds = NULL;
	OSStatus st = VTDecompressionSessionCreate(NULL, fd, hw, NULL, &cb, &ds);
	H("plain session -> %d", (int)st);
	if (ds) {
		VTDecompressionSessionInvalidate(ds);
		CFRelease(ds);
	}
	CFRelease(hw);
}

static void *
run(void *arg)
{
	(void)arg;
	sleep(4);   /* Settings' own start first */
	int m = open(MARK, O_CREAT | O_WRONLY, 0644);
	if (m < 0) {
		H("no marker file, test not run");
		return NULL;
	}
	close(m);
	H("start");
	void *cm = dlopen("/System/Library/PrivateFrameworks/CMPhoto.framework/CMPhoto", RTLD_NOW);
	OSStatus (*create)(CFAllocatorRef, CFDictionaryRef, CFTypeRef *) = cm ? dlsym(cm, "CMPhotoDecompressionSessionCreate") : NULL;
	OSStatus (*container)(CFTypeRef, CFDictionaryRef, CFTypeRef, int32_t *, CFTypeRef *) =
	    cm ? dlsym(cm, "CMPhotoDecompressionSessionCreateContainer") : NULL;
	OSStatus (*image)(CFTypeRef, CFIndex, CFDictionaryRef, int32_t, CFTypeRef *) =
	    cm ? dlsym(cm, "CMPhotoDecompressionContainerCreateImageForIndex") : NULL;
	OSStatus (*format)(CFTypeRef, CFIndex, CMFormatDescriptionRef *) =
	    cm ? dlsym(cm, "CMPhotoDecompressionContainerCopyFormatDescriptionForIndex") : NULL;
	unsigned char (*avail)(uint32_t) = cm ? dlsym(cm, "CMPhotoIsTileDecoderAvailable") : NULL;
	CFDataRef data = read_file(HEIC);
	if (!create || !container || !image || !data) {
		H("missing: create %d container %d image %d file %d", !!create, !!container, !!image, !!data);
	} else {
		CFTypeRef s = NULL, c = NULL;
		int32_t fmt = 0;
		OSStatus st = create(NULL, NULL, &s);
		H("CMPhoto session -> %d, tile decoder available %d", (int)st, avail ? avail('hvc1') : -1);
		st = s ? container(s, NULL, data, &fmt, &c) : -1;
		H("CMPhoto container (%ld bytes) -> %d, format 0x%x", (long)CFDataGetLength(data), (int)st, (unsigned)fmt);
		int catching = c && catcher_init();
		H("catcher %s", catching ? "ready" : "off");
		for (int i = 0; c && i < 2; i++) {
			const void *k[] = { CFSTR("UseVTDecompression") }, *v[] = { kCFBooleanTrue };
			CFDictionaryRef o = CFDictionaryCreate(NULL, k, v, i, &kCFTypeDictionaryKeyCallBacks,
			    &kCFTypeDictionaryValueCallBacks);
			CFTypeRef out = NULL;
			pthread_t t;
			int on = 0;
			if (catching) {   /* one catcher per picture; the lock is taken here, so no error slips by */
				sDone = 0;
				on = pthread_create(&t, NULL, catcher_start, NULL) == 0;
				while (on && !sHeld)
					usleep(200);
			}
			st = image(c, 0, o, 1, &out);
			if (on) {
				sDone = 1;
				pthread_join(t, NULL);
				sHeld = 0;
			}
			H("CMPhoto image (%s) -> %d", i ? "UseVTDecompression" : "default path", (int)st);
			if (out && CFGetTypeID(out) == CVPixelBufferGetTypeID())
				show_buffer("image", (CVPixelBufferRef)out);
			else
				H("image: %s", out ? "not a pixel buffer" : "none");
			if (out) CFRelease(out);
			CFRelease(o);
		}
		CMFormatDescriptionRef fd = NULL;
		if (c && format) {
			st = format(c, 0, &fd);
			H("format description -> %d", (int)st);
		}
		if (fd) {
			vt_steps(fd);
			CFRelease(fd);
		}
		if (c) CFRelease(c);
		if (s) CFRelease(s);
	}
	if (data) CFRelease(data);
	H("done");
	unlink(MARK);
	return NULL;
}

__attribute__((constructor)) static void
op2_heictest_init(void)
{
	if (strcmp(getprogname(), "Preferences") != 0 || access(OFF, F_OK) == 0)
		return;
	if (access(MARK, F_OK) == 0) {   /* it was running when Settings died */
		op2_video_log("H the last run did not finish (crash, or Settings was closed): turned off");
		int f = open(OFF, O_CREAT | O_WRONLY, 0644);
		if (f >= 0) close(f);
		unlink(MARK);
		return;
	}
	pthread_t t;
	if (pthread_create(&t, NULL, run, NULL) == 0)
		pthread_detach(t);
}
