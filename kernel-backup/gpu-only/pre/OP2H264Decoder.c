/*
 * OP2H264Decoder: a software H.264 decoder for iOS 12's VideoToolbox (OnePlus 2 port, 2026-11-17).
 *
 * The iPhone decodes H.264 in hardware (H264H6.videodecoder, A8 video block); this phone has none of that, so
 * H264H6 does not register and no decoder serves 'avc1'. This library registers one: FFmpeg's H.264 decoder
 * (libavcodec, LGPL, built by userland/op2video/build-ffmpeg.sh) behind VideoToolbox's private decoder plug-in
 * interface, which was read off H264H6 in the iOS 12.5.7 shared cache:
 *   VTRegisterVideoDecoder('avc1', create)  ->  create: CMDerivedObjectCreate(alloc, &vtable, VTVideoDecoderGetClassID())
 *   vtable = { NULL, &CMBaseClass (version 1, storage size, finalize, ...), &VTVideoDecoderClass (version 3) }
 *   VTVideoDecoderClass: +0x08 startSession(decoder, session, formatDesc)
 *                        +0x10 decodeFrame(decoder, frame, sampleBuffer, flags, infoFlagsOut)
 *                        +0x18 copySupportedPropertyDictionary(decoder, dictOut)
 *   frames go back through VTDecoderSessionEmitDecodedFrame(session, frame, status, infoFlags, imageBuffer).
 * The private functions are looked up with dlsym (the iOS SDK does not list them).
 *
 * Output: NV12 video range ('420v'), IOSurface-backed, from the session's pixel buffer pool.
 * Load it into the decoding process and call op2_h264_register() (or let the constructor do it).
 *
 * iOS 15 (2026-12-08): also HEVC ('hvc1', 'hev1'; FFmpeg's hevc decoder, hvcC extradata). iOS 15's HEIC images, the
 * default wallpaper among them, did not decode on this phone (SpringBoard stored a 1x1 black wallpaper, so Setup's
 * Hello blurred black into flat grey). Same private interface as iOS 12 (checked: every function above is still
 * exported by the iOS 15.6 cache). Full-range sources ('420f') when the format description says FullRangeVideo.
 * Built as /usr/local/lib/libop2video.dylib; the kernel inserts it into the processes that decode (op2_dyld_insert).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <libavcodec/avcodec.h>

typedef void *CMBaseObjectRef;
typedef void *VTDecoderSessionRef;
typedef void *VTDecoderFrameRef;

/* ---------------------------------------------------------------- private API, by dlsym */

static OSStatus (*pCMDerivedObjectCreate)(CFAllocatorRef, const void *vtable, CFTypeID classID, CMBaseObjectRef *out);
static void *(*pCMBaseObjectGetDerivedStorage)(CMBaseObjectRef);
static CFTypeID (*pVTVideoDecoderGetClassID)(void);
static OSStatus (*pVTRegisterVideoDecoder)(FourCharCode, OSStatus (*)(FourCharCode, CFAllocatorRef, CMBaseObjectRef *));
static OSStatus (*pVTDecoderSessionSetPixelBufferAttributes)(VTDecoderSessionRef, CFDictionaryRef);
static CVPixelBufferPoolRef (*pVTDecoderSessionGetPixelBufferPool)(VTDecoderSessionRef);
static OSStatus (*pVTDecoderSessionEmitDecodedFrame)(VTDecoderSessionRef, VTDecoderFrameRef, OSStatus, uint32_t,
    CVImageBufferRef);
/* iOS 15 tile sessions (HEIC): (session, frameID, status, infoFlags, imageBuffer; NULL = the destination given) */
static OSStatus (*pVTDecoderSessionEmitDecodedTile)(VTDecoderSessionRef, uint64_t, OSStatus, uint32_t, CVImageBufferRef);

/*
 * The kernel log (2026-12-08): the same sink as OP2Metal (OP2GPU user-client method 0x7c, 16 words of text), so
 * lines show in the boot log as "OP2 GPU user: V <process>: ...". 150 lines per process. IOKit by hand (the iOS
 * SDK has no IOKit headers).
 */
typedef mach_port_t io_object_t;
extern const mach_port_t kIOMasterPortDefault;
extern CFMutableDictionaryRef IOServiceMatching(const char *);
extern io_object_t IOServiceGetMatchingService(mach_port_t, CFDictionaryRef);
extern kern_return_t IOServiceOpen(io_object_t, task_port_t, uint32_t, mach_port_t *);
extern kern_return_t IOObjectRelease(io_object_t);
extern kern_return_t IOConnectCallScalarMethod(mach_port_t, uint32_t, const uint64_t *, uint32_t, uint64_t *, uint32_t *);
extern const char *getprogname(void);

static void
kernel_log(const char *msg)
{
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	static mach_port_t conn;
	static unsigned lines;
	pthread_mutex_lock(&lock);
	if (lines >= 150) {
		pthread_mutex_unlock(&lock);
		return;
	}
	lines++;
	if (!conn) {
		io_object_t s = IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching("OP2GPU"));
		if (s) {
			IOServiceOpen(s, mach_task_self(), 0x4f50324c /* OP2L: log only; mediaserverd may open only this */, &conn);
			IOObjectRelease(s);
		}
	}
	if (conn) {
		uint64_t w[16] = { 0 };
		char line[128];
		snprintf(line, sizeof line, "V %s: %s", getprogname(), msg);
		memcpy(w, line, strlen(line));
		IOConnectCallScalarMethod(conn, 0x7c, w, 16, NULL, NULL);
	}
	pthread_mutex_unlock(&lock);
}

static void
log_line(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	char b[256];
	vsnprintf(b, sizeof b, fmt, ap);
	va_end(ap);
	kernel_log(b);
	fprintf(stderr, "OP2H264: %s\n", b);
	FILE *f = fopen("/private/var/tmp/op2h264.log", "a");
	if (f) {
		fprintf(f, "[%d] %s\n", getpid(), b);
		fclose(f);
	}
}

/* for op2imgtrace.c */
void
op2_video_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	char b[256];
	vsnprintf(b, sizeof b, fmt, ap);
	va_end(ap);
	kernel_log(b);
}

static int
resolve(void)
{
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW);
	void *cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_NOW);
	if (!vt || !cm)
		return -1;
	pCMDerivedObjectCreate = dlsym(cm, "CMDerivedObjectCreate");
	pCMBaseObjectGetDerivedStorage = dlsym(cm, "CMBaseObjectGetDerivedStorage");
	pVTVideoDecoderGetClassID = dlsym(vt, "VTVideoDecoderGetClassID");
	pVTRegisterVideoDecoder = dlsym(vt, "VTRegisterVideoDecoder");
	pVTDecoderSessionSetPixelBufferAttributes = dlsym(vt, "VTDecoderSessionSetPixelBufferAttributes");
	pVTDecoderSessionGetPixelBufferPool = dlsym(vt, "VTDecoderSessionGetPixelBufferPool");
	pVTDecoderSessionEmitDecodedFrame = dlsym(vt, "VTDecoderSessionEmitDecodedFrame");
	pVTDecoderSessionEmitDecodedTile = dlsym(vt, "VTDecoderSessionEmitDecodedTile");   /* tiles: optional */
	if (!pCMDerivedObjectCreate || !pCMBaseObjectGetDerivedStorage || !pVTVideoDecoderGetClassID ||
	    !pVTRegisterVideoDecoder || !pVTDecoderSessionSetPixelBufferAttributes ||
	    !pVTDecoderSessionGetPixelBufferPool || !pVTDecoderSessionEmitDecodedFrame)
		return -2;
	return 0;
}

/* ---------------------------------------------------------------- decoder state */

struct dec {
	VTDecoderSessionRef session;
	FourCharCode codec;         /* 'avc1', 'hvc1' or 'hev1' */
	int fullRange;
	AVCodecContext *ctx;
	AVPacket *pkt;
	AVFrame *frame;
	pthread_mutex_t lock;
	int width, height;
	uint64_t decoded, emitted;
};

static struct dec *
D(CMBaseObjectRef o)
{
	return (struct dec *)pCMBaseObjectGetDerivedStorage(o);
}

/* yuv420p (FFmpeg) -> NV12 (CVPixelBuffer) */
static OSStatus
emit(struct dec *d, AVFrame *f)
{
	VTDecoderFrameRef handle = (VTDecoderFrameRef)f->opaque;
	if (f->format != AV_PIX_FMT_YUV420P && f->format != AV_PIX_FMT_YUVJ420P) {   /* 8-bit 4:2:0 only (no 10-bit, 4:4:4) */
		static unsigned sFmtLogs;
		if (sFmtLogs++ < 10)
			log_line("unsupported pixel format %d (%dx%d): frame dropped", f->format, f->width, f->height);
		return pVTDecoderSessionEmitDecodedFrame(d->session, handle, kVTVideoDecoderBadDataErr, 0, NULL);
	}
	CVPixelBufferPoolRef pool = pVTDecoderSessionGetPixelBufferPool(d->session);
	CVPixelBufferRef pb = NULL;
	OSStatus st = pool ? CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pb) : -1;
	if (st != 0 || !pb) {
		log_line("no pixel buffer (%d)", (int)st);
		return pVTDecoderSessionEmitDecodedFrame(d->session, handle, kVTVideoDecoderMalfunctionErr, 0, NULL);
	}
	CVPixelBufferLockBaseAddress(pb, 0);
	int w = f->width < (int)CVPixelBufferGetWidth(pb) ? f->width : (int)CVPixelBufferGetWidth(pb);
	int h = f->height < (int)CVPixelBufferGetHeight(pb) ? f->height : (int)CVPixelBufferGetHeight(pb);
	uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
	uint8_t *uv = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
	size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
	for (int r = 0; r < h; r++)
		memcpy(y + r * ys, f->data[0] + r * f->linesize[0], w);
	for (int r = 0; r < h / 2; r++) {
		const uint8_t *u = f->data[1] + r * f->linesize[1], *v = f->data[2] + r * f->linesize[2];
		uint8_t *o = uv + r * uvs;
		for (int c = 0; c < w / 2; c++) {
			o[2 * c] = u[c];
			o[2 * c + 1] = v[c];
		}
	}
	CVPixelBufferUnlockBaseAddress(pb, 0);
	st = pVTDecoderSessionEmitDecodedFrame(d->session, handle, 0, 0, pb);
	if (d->emitted < 3)
		log_line("emit %p %dx%d -> %d", handle, w, h, (int)st);
	CVPixelBufferRelease(pb);
	d->emitted++;
	return st;
}

static void
drain(struct dec *d)
{
	while (avcodec_receive_frame(d->ctx, d->frame) == 0) {
		d->decoded++;
		emit(d, d->frame);
		av_frame_unref(d->frame);
	}
}

/*
 * 2026-12-08: every call VideoToolbox makes on a decoder object, with the property key, so a session that is created
 * but never started (mediaserverd, HEIC for SpringBoard) shows what VT asked before giving up. 60 lines per process.
 */
static void
call_log(CMBaseObjectRef o, const char *what, CFStringRef key, long rv)
{
	static unsigned n;
	if (n >= 60)
		return;
	n++;
	char k[80] = "";
	if (key && CFGetTypeID(key) == CFStringGetTypeID())
		CFStringGetCString(key, k, sizeof k, kCFStringEncodingUTF8);
	log_line("call %p %s%s%s -> %ld", (void *)o, what, k[0] ? " " : "", k, rv);
}

/* ---------------------------------------------------------------- VTVideoDecoderClass */

/* FFmpeg context for the format description: shared by frame and tile sessions. Returns the hvcC/avcC length. */
static OSStatus
open_codec(struct dec *d, CMVideoFormatDescriptionRef fd, long *extraLen)
{
	CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fd);
	d->width = dim.width;
	d->height = dim.height;

	int hevc = d->codec == 'hvc1' || d->codec == 'hev1';
	const AVCodec *codec = avcodec_find_decoder(hevc ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264);
	if (!codec)
		return kVTVideoDecoderMalfunctionErr;
	CFBooleanRef fr = CMFormatDescriptionGetExtension(fd, kCMFormatDescriptionExtension_FullRangeVideo);
	d->fullRange = fr && CFGetTypeID(fr) == CFBooleanGetTypeID() && CFBooleanGetValue(fr);
	d->ctx = avcodec_alloc_context3(codec);
	if (!d->ctx)
		return kVTVideoDecoderMalfunctionErr;
	/* avcC from the format description's sample description extension atoms */
	CFDictionaryRef atoms = CMFormatDescriptionGetExtension(fd, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
	CFDataRef avcC = atoms ? CFDictionaryGetValue(atoms, hevc ? CFSTR("hvcC") : CFSTR("avcC")) : NULL;
	if (avcC && CFGetTypeID(avcC) == CFDataGetTypeID()) {
		CFIndex n = CFDataGetLength(avcC);
		d->ctx->extradata = av_mallocz(n + AV_INPUT_BUFFER_PADDING_SIZE);
		memcpy(d->ctx->extradata, CFDataGetBytePtr(avcC), n);
		d->ctx->extradata_size = (int)n;
	}
	/* Every frame leaves decodeFrame() before it returns: VideoToolbox's default is decode-order output, and the
	 * decoder class's delayed-frame slots are left empty (as H264H6 does), so nothing would ever flush frames held
	 * back by frame threading or B-frame reordering (the session waited forever). One thread, low delay. */
	d->ctx->thread_count = 1;
	d->ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
	d->ctx->flags |= AV_CODEC_FLAG_COPY_OPAQUE;   /* packet->opaque comes back as frame->opaque */
	int r = avcodec_open2(d->ctx, codec, NULL);
	if (r < 0) {
		log_line("avcodec_open2 failed %d", r);
		return kVTVideoDecoderMalfunctionErr;
	}
	d->pkt = av_packet_alloc();
	d->frame = av_frame_alloc();
	pthread_mutex_init(&d->lock, NULL);
	*extraLen = avcC ? (long)CFDataGetLength(avcC) : 0L;
	return 0;
}

static OSStatus
startSession(CMBaseObjectRef o, VTDecoderSessionRef session, CMVideoFormatDescriptionRef fd)
{
	struct dec *d = D(o);
	call_log(o, "startSession", NULL, 0);
	d->session = session;
	int hevc = d->codec == 'hvc1' || d->codec == 'hev1';
	long extra = 0;
	OSStatus ost = open_codec(d, fd, &extra);
	if (ost)
		return ost;

	int32_t fmt = d->fullRange ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
	CFNumberRef nf = CFNumberCreate(NULL, kCFNumberSInt32Type, &fmt);
	CFNumberRef nw = CFNumberCreate(NULL, kCFNumberSInt32Type, &d->width);
	CFNumberRef nh = CFNumberCreate(NULL, kCFNumberSInt32Type, &d->height);
	CFDictionaryRef ios = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	const void *k[] = { kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferWidthKey, kCVPixelBufferHeightKey,
		kCVPixelBufferIOSurfacePropertiesKey };
	const void *v[] = { nf, nw, nh, ios };
	CFDictionaryRef attrs = CFDictionaryCreate(NULL, k, v, 4, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	OSStatus st = pVTDecoderSessionSetPixelBufferAttributes(session, attrs);
	CFRelease(attrs); CFRelease(ios); CFRelease(nf); CFRelease(nw); CFRelease(nh);
	log_line("session '%c%c%c%c' %dx%d %s %ld bytes, %s range, pixel buffer attributes -> %d",
	    (char)(d->codec >> 24), (char)(d->codec >> 16), (char)(d->codec >> 8), (char)d->codec, d->width, d->height,
	    hevc ? "hvcC" : "avcC", extra, d->fullRange ? "full" : "video", (int)st);
	return 0;
}

/*
 * Tile sessions (iOS 15, 2026-12-08): HEIC images are grids of independently coded HEVC tiles (512x512 here), and
 * CMPhoto decodes them through VTTileDecompressionSession (run in mediaserverd), which only takes a decoder whose
 * VTVideoDecoderClass (version >= 3) has the two slots below; ours had none, so VT created and dropped it at once.
 * Read off the iOS 15.6 VideoToolbox (VTTileDecompressionSessionCreate / DecodeTile / VTDecoderSessionEmitDecodedTile)
 * and CMPhoto's VTTileDecompressionPluginClass_decode:
 *   +0x40 startTileSession(decoder, tileSession, formatDesc)
 *   +0x48 decodeTile(decoder, frameID, sampleBuffer, decodeFlags, size, destination, origin, flag, infoFlagsOut)
 *         size = width | height << 32 (both -1: the whole tile), origin = x | y << 32: where the tile goes in the
 *         destination (a 512x512 tile buffer at 0,0, or the canvas); flag: CMPhoto passes 0 or 1 (meaning unknown).
 *   done:  VTDecoderSessionEmitDecodedTile(tileSession, frameID, status, infoFlags, NULL)
 * Synchronous here: each tile is decoded and written before decodeTile returns. Destinations: '420f'/'420v' (Y and
 * CbCr copied) or 'BGRA' (converted). 8-bit 4:2:0 sources only.
 */
static OSStatus
startTileSession(CMBaseObjectRef o, VTDecoderSessionRef session, CMVideoFormatDescriptionRef fd)
{
	struct dec *d = D(o);
	call_log(o, "startTileSession", NULL, 0);
	d->session = session;
	long extra = 0;
	OSStatus st = open_codec(d, fd, &extra);
	log_line("tile session '%c%c%c%c' %dx%d, %ld bytes of parameter sets, %s range -> %d", (char)(d->codec >> 24),
	    (char)(d->codec >> 16), (char)(d->codec >> 8), (char)d->codec, d->width, d->height, extra,
	    d->fullRange ? "full" : "video", (int)st);
	return st;
}

static inline uint8_t
clip8(int v)
{
	return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

/* the decoded frame into dest at (x, y), w x h of it; returns a VT status */
static OSStatus
put_tile(struct dec *d, AVFrame *f, CVPixelBufferRef dest, int x, int y, int w, int h)
{
	OSType pf = CVPixelBufferGetPixelFormatType(dest);
	int dw = (int)CVPixelBufferGetWidth(dest), dh = (int)CVPixelBufferGetHeight(dest);
	if (w < 0 || w > f->width) w = f->width;
	if (h < 0 || h > f->height) h = f->height;
	if (x < 0 || y < 0 || x >= dw || y >= dh)
		return kVTVideoDecoderBadDataErr;
	if (x + w > dw) w = dw - x;
	if (y + h > dh) h = dh - y;
	if (CVPixelBufferLockBaseAddress(dest, 0) != 0)
		return kVTVideoDecoderMalfunctionErr;
	OSStatus st = 0;
	if ((pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange || pf == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) &&
	    CVPixelBufferGetPlaneCount(dest) == 2) {
		uint8_t *yp = CVPixelBufferGetBaseAddressOfPlane(dest, 0), *uvp = CVPixelBufferGetBaseAddressOfPlane(dest, 1);
		size_t ys = CVPixelBufferGetBytesPerRowOfPlane(dest, 0), uvs = CVPixelBufferGetBytesPerRowOfPlane(dest, 1);
		for (int r = 0; r < h; r++)
			memcpy(yp + (size_t)(y + r) * ys + x, f->data[0] + (size_t)r * f->linesize[0], (size_t)w);
		for (int r = 0; r < (h + 1) / 2; r++) {
			const uint8_t *u = f->data[1] + (size_t)r * f->linesize[1], *v = f->data[2] + (size_t)r * f->linesize[2];
			uint8_t *o = uvp + (size_t)(y / 2 + r) * uvs + (size_t)(x / 2) * 2;
			for (int c = 0; c < (w + 1) / 2; c++) {
				o[2 * c] = u[c];
				o[2 * c + 1] = v[c];
			}
		}
	} else if (pf == kCVPixelFormatType_32BGRA) {
		uint8_t *base = CVPixelBufferGetBaseAddress(dest);
		size_t bpr = CVPixelBufferGetBytesPerRow(dest);
		int full = f->color_range == AVCOL_RANGE_JPEG || d->fullRange;
		int bt709 = f->colorspace == AVCOL_SPC_BT709;
		/* 16.16 fixed point; limited range scales Y by 255/219 and C by 255/224 */
		int ky = full ? 65536 : 76309, yo = full ? 0 : 16;
		int crv = bt709 ? (full ? 103206 : 117489) : (full ? 91881 : 104597);
		int cgu = bt709 ? (full ? 12276 : 13975) : (full ? 22554 : 25675);
		int cgv = bt709 ? (full ? 30679 : 34925) : (full ? 46802 : 53279);
		int cbu = bt709 ? (full ? 121609 : 138438) : (full ? 116130 : 132201);
		for (int r = 0; r < h; r++) {
			const uint8_t *yr = f->data[0] + (size_t)r * f->linesize[0];
			const uint8_t *ur = f->data[1] + (size_t)(r / 2) * f->linesize[1], *vr = f->data[2] + (size_t)(r / 2) * f->linesize[2];
			uint8_t *o = base + (size_t)(y + r) * bpr + (size_t)x * 4;
			for (int c = 0; c < w; c++) {
				int Y = (yr[c] - yo) * ky, U = ur[c / 2] - 128, V = vr[c / 2] - 128;
				o[4 * c + 0] = clip8((Y + cbu * U + 32768) >> 16);
				o[4 * c + 1] = clip8((Y - cgu * U - cgv * V + 32768) >> 16);
				o[4 * c + 2] = clip8((Y + crv * V + 32768) >> 16);
				o[4 * c + 3] = 255;
			}
		}
	} else {
		st = kVTVideoDecoderBadDataErr;
	}
	CVPixelBufferUnlockBaseAddress(dest, 0);
	static unsigned sLogs;
	if (sLogs++ < 8)
		log_line("tile -> '%c%c%c%c' %dx%d at %d,%d (%dx%d of %dx%d) -> %d", (char)(pf >> 24), (char)(pf >> 16),
		    (char)(pf >> 8), (char)pf, dw, dh, x, y, w, h, f->width, f->height, (int)st);
	return st;
}

static OSStatus
decodeTile(CMBaseObjectRef o, uint64_t frameID, CMSampleBufferRef sb, uint32_t flags, uint64_t size,
    CVPixelBufferRef dest, uint64_t origin, uint64_t flag, uint32_t *infoOut)
{
	struct dec *d = D(o);
	(void)flags; (void)flag;
	if (infoOut)
		*infoOut = 0;
	OSStatus st = kVTVideoDecoderBadDataErr;
	CMBlockBufferRef bb = sb ? CMSampleBufferGetDataBuffer(sb) : NULL;
	size_t len = bb ? CMBlockBufferGetDataLength(bb) : 0;
	pthread_mutex_lock(&d->lock);
	if (d->ctx && dest && len > 0 && av_new_packet(d->pkt, (int)len) >= 0) {
		CMBlockBufferCopyDataBytes(bb, 0, len, d->pkt->data);
		int r = avcodec_send_packet(d->ctx, d->pkt);
		av_packet_unref(d->pkt);
		int got = r >= 0 ? avcodec_receive_frame(d->ctx, d->frame) : r;
		if (got == AVERROR(EAGAIN)) {   /* held back: an intra tile has no successor, so drain and reset */
			avcodec_send_packet(d->ctx, NULL);
			got = avcodec_receive_frame(d->ctx, d->frame);
			avcodec_flush_buffers(d->ctx);
		}
		if (got == 0) {
			d->decoded++;
			if (d->frame->format != AV_PIX_FMT_YUV420P && d->frame->format != AV_PIX_FMT_YUVJ420P) {
				static unsigned sFmt;
				if (sFmt++ < 5)
					log_line("tile: unsupported pixel format %d", d->frame->format);
			} else {
				st = put_tile(d, d->frame, dest, (int)(int32_t)(origin & 0xffffffff), (int)(int32_t)(origin >> 32),
				    (int)(int32_t)(size & 0xffffffff), (int)(int32_t)(size >> 32));
			}
			av_frame_unref(d->frame);
		} else {
			static unsigned sErr;
			if (sErr++ < 10)
				log_line("tile: %zu bytes, send %d, receive %d", len, r, got);
		}
	}
	pthread_mutex_unlock(&d->lock);
	static unsigned sCalls;
	if (sCalls++ < 6)
		log_line("decodeTile id %llu, %zu bytes, size %dx%d origin %d,%d flag %llu -> %d", (unsigned long long)frameID,
		    len, (int)(int32_t)(size & 0xffffffff), (int)(int32_t)(size >> 32), (int)(int32_t)(origin & 0xffffffff),
		    (int)(int32_t)(origin >> 32), (unsigned long long)flag, (int)st);
	if (st == 0)
		d->emitted++;
	if (pVTDecoderSessionEmitDecodedTile)
		pVTDecoderSessionEmitDecodedTile(d->session, frameID, st, 0, NULL);
	return 0;
}

static unsigned sCallsPts;

static OSStatus
decodeFrame(CMBaseObjectRef o, VTDecoderFrameRef frame, CMSampleBufferRef sb, uint32_t flags, uint32_t *infoOut)
{
	struct dec *d = D(o);
	if (infoOut)
		*infoOut = 0;
	CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
	size_t len = bb ? CMBlockBufferGetDataLength(bb) : 0;
	pthread_mutex_lock(&d->lock);
	if (len == 0 || av_new_packet(d->pkt, (int)len) < 0) {
		pthread_mutex_unlock(&d->lock);
		return pVTDecoderSessionEmitDecodedFrame(d->session, frame, 0, kVTDecodeInfo_FrameDropped, NULL);
	}
	CMBlockBufferCopyDataBytes(bb, 0, len, d->pkt->data);
	CMTime pts = CMSampleBufferGetPresentationTimeStamp(sb);
	d->pkt->pts = CMTIME_IS_VALID(pts) ? pts.value : AV_NOPTS_VALUE;
	if (CMSampleBufferGetNumSamples(sb) > 0 && sCallsPts++ < 600)
		log_line("  pts %lld flags 0x%x frame %p", (long long)d->pkt->pts, flags, frame);
	d->pkt->opaque = frame;
	int r = avcodec_send_packet(d->ctx, d->pkt);
	av_packet_unref(d->pkt);
	static unsigned sCalls;
	uint64_t before = d->emitted;
	if (r < 0) {
		pthread_mutex_unlock(&d->lock);
		if (sCalls++ < 600)
			log_line("decodeFrame #%u: %zu bytes, send_packet %d -> bad data", sCalls, len, r);
		return pVTDecoderSessionEmitDecodedFrame(d->session, frame, kVTVideoDecoderBadDataErr, 0, NULL);
	}
	drain(d);
	if (sCalls++ < 600)
		log_line("decodeFrame #%u: %zu bytes, send_packet %d, %llu frame(s) out", sCalls, len, r,
		    (unsigned long long)(d->emitted - before));
	pthread_mutex_unlock(&d->lock);
	return 0;
}

/* +0x38: VTDecompressionSessionFinishDelayedFrames. Nothing is ever held (FFmpeg is patched for decode-order output,
 * patches/h264-decode-order.patch, AV_CODEC_FLAG_LOW_DELAY), so there is nothing to release. It must NOT drain and
 * flush FFmpeg: avcodec_flush_buffers() drops the reference frames, and every following P/B frame then decoded to
 * nothing (video stuck on its first frame after preroll and after every seek, 2026-11-17). */
static OSStatus
finishDelayedFrames(CMBaseObjectRef o)
{
	(void)o;
	return 0;
}

static OSStatus
copySupportedPropertyDictionary(CMBaseObjectRef o, CFDictionaryRef *out)
{
	call_log(o, "copySupportedPropertyDictionary", NULL, 0);
	*out = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	return 0;
}

/* ---------------------------------------------------------------- CMBaseClass */

static void
finalize(CMBaseObjectRef o)
{
	struct dec *d = D(o);
	call_log(o, d->ctx ? "finalize (session started)" : "finalize (no session)", NULL, 0);
	if (d->ctx) {
		pthread_mutex_lock(&d->lock);
		avcodec_send_packet(d->ctx, NULL);   /* flush: frames still in the reorder delay */
		drain(d);
		pthread_mutex_unlock(&d->lock);
		log_line("finalize: %llu frames decoded, %llu emitted", d->decoded, d->emitted);
		avcodec_free_context(&d->ctx);
		av_packet_free(&d->pkt);
		av_frame_free(&d->frame);
		pthread_mutex_destroy(&d->lock);
	}
}

static CFStringRef
copyDebugDescription(CMBaseObjectRef o)
{
	(void)o;
	return CFStringCreateCopy(NULL, CFSTR("<OP2H264Decoder (FFmpeg software H.264/HEVC)>"));
}

static OSStatus
copyProperty(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef a, void *out)
{
	(void)a;
	if (CFEqual(key, CFSTR("UsingHardwareAcceleratedVideoDecoder"))) {
		*(CFBooleanRef *)out = kCFBooleanFalse;
		call_log(o, "copyProperty", key, 0);
		return 0;
	}
	call_log(o, "copyProperty", key, -12782);
	return -12782;   /* kCMBaseObjectError_ValueNotAvailable */
}

static OSStatus
setProperty(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	(void)value;
	call_log(o, "setProperty", key, -12784);
	return -12784;   /* kCMBaseObjectError_PropertyNotSupported */
}

struct base_class {
	uint64_t version;
	uint64_t derivedStorageSize;
	void *equal, *invalidate;
	void (*finalize)(CMBaseObjectRef);
	CFStringRef (*copyDebugDescription)(CMBaseObjectRef);
	OSStatus (*copyProperty)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
	OSStatus (*setProperty)(CMBaseObjectRef, CFStringRef, CFTypeRef);
	void *notificationBarrier, *protocolVTables;
};

struct decoder_class {
	uint64_t version;
	OSStatus (*startSession)(CMBaseObjectRef, VTDecoderSessionRef, CMVideoFormatDescriptionRef);
	OSStatus (*decodeFrame)(CMBaseObjectRef, VTDecoderFrameRef, CMSampleBufferRef, uint32_t, uint32_t *);
	OSStatus (*copySupportedPropertyDictionary)(CMBaseObjectRef, CFDictionaryRef *);
	void *setProperties, *copySerializableProperties, *canAcceptFormatDescription;   /* +0x20..+0x30: not provided */
	OSStatus (*finishDelayedFrames)(CMBaseObjectRef);   /* +0x38 (VTDecompressionSessionFinishDelayedFrames) */
	OSStatus (*startTileSession)(CMBaseObjectRef, VTDecoderSessionRef, CMVideoFormatDescriptionRef);   /* +0x40 */
	OSStatus (*decodeTile)(CMBaseObjectRef, uint64_t, CMSampleBufferRef, uint32_t, uint64_t, CVPixelBufferRef, uint64_t,
	    uint64_t, uint32_t *);                                                                       /* +0x48 */
	void *reserved[6];
};

static OSStatus
invalidate(CMBaseObjectRef o)
{
	call_log(o, "invalidate", NULL, 0);
	return 0;
}

static const struct base_class gBase = { 1, sizeof(struct dec), NULL, (void *)invalidate, finalize, copyDebugDescription,
	copyProperty, setProperty, NULL, NULL };
static const struct decoder_class gDecoder = { 3, startSession, decodeFrame, copySupportedPropertyDictionary, NULL, NULL,
	NULL, finishDelayedFrames, startTileSession, decodeTile, { 0 } };
static const struct { void *reserved; const struct base_class *base; const struct decoder_class *derived; }
	gVTable = { NULL, &gBase, &gDecoder };

static OSStatus
create(FourCharCode codec, CFAllocatorRef alloc, CMBaseObjectRef *out)
{
	OSStatus st = pCMDerivedObjectCreate(alloc, &gVTable, pVTVideoDecoderGetClassID(), out);
	if (st == 0) {
		memset(D(*out), 0, sizeof(struct dec));
		D(*out)->codec = codec;
	}
	log_line("create '%c%c%c%c' -> %d", (char)(codec >> 24), (char)(codec >> 16), (char)(codec >> 8), (char)codec, (int)st);
	return st;
}

__attribute__((visibility("default"))) int
op2_h264_register(void)
{
	static int done;
	if (done)
		return 0;
	int r = resolve();
	if (r) {
		log_line("private VideoToolbox/CoreMedia functions missing (%d)", r);
		return r;
	}
	OSStatus st = pVTRegisterVideoDecoder('avc1', create);
	OSStatus s2 = pVTRegisterVideoDecoder('hvc1', create);
	OSStatus s3 = pVTRegisterVideoDecoder('hev1', create);
	done = 1;
	log_line("registered for avc1 -> %d, hvc1 -> %d, hev1 -> %d", (int)st, (int)s2, (int)s3);
	return (int)(st ? st : s2 ? s2 : s3);
}

/*
 * VideoToolbox converts a decoded picture's colours with a Metal kernel, VTMTSComputeFunction, for every full-size
 * wallpaper (Settings) and wallpaper preview (SpringBoard). Mesa's ir3 does not get it compiled (over 24 s in its
 * register allocator, 2026-12-14): Settings stayed on "Loading...". VideoToolbox reads a preference first
 * (CFPreferencesCopyValue, com.apple.coremedia, current user; 0x194ee2f98 in 15.6): the STRING "false" here makes it
 * convert on the CPU. Set from Settings and SpringBoard, off the constructor (cfprefsd is asked); it is kept in
 * mobile's preferences, so it counts for every app. File /private/var/tmp/op2vtgpu: take it out again.
 */
static void *
vt_on_cpu(void *arg)
{
	(void)arg;
	CFStringRef app = CFSTR("com.apple.coremedia"), key = CFSTR("allowMetalTransferSession");
	CFStringRef hosts[] = { kCFPreferencesAnyHost, kCFPreferencesCurrentHost };
	CFTypeRef want = access("/private/var/tmp/op2vtgpu", F_OK) == 0 ? NULL : CFSTR("false");
	int now[2];
	for (int i = 0; i < 2; i++) {
		CFPropertyListRef v = CFPreferencesCopyValue(key, app, kCFPreferencesCurrentUser, hosts[i]);
		if (want ? !(v && CFEqual(v, want)) : v != NULL)
			CFPreferencesSetValue(key, want, app, kCFPreferencesCurrentUser, hosts[i]);
		if (v)
			CFRelease(v);
		v = CFPreferencesCopyValue(key, app, kCFPreferencesCurrentUser, hosts[i]);
		now[i] = v && CFEqual(v, CFSTR("false"));
		if (v)
			CFRelease(v);
	}
	log_line("colour conversion on the %s (preference: any host %d, this host %d)", now[0] || now[1] ? "CPU" : "GPU",
	    now[0], now[1]);
	return NULL;
}

__attribute__((constructor)) static void
op2_h264_init(void)
{
	op2_h264_register();
	const char *me = getprogname();
	pthread_t t;
	if (me && (strcmp(me, "Preferences") == 0 || strcmp(me, "SpringBoard") == 0) &&
	    pthread_create(&t, NULL, vt_on_cpu, NULL) == 0)
		pthread_detach(t);
}
