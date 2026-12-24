#define GLES_SILENCE_DEPRECATION 1
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <CoreGraphics/CoreGraphics.h>
#import <OpenGLES/ES2/gl.h>
#import <OpenGLES/ES3/gl.h>

#include <fcntl.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "op2gles.h"

extern void op2gles_fill_table(void **table);

static const size_t TABLE_BYTES = 0x2200; /* SLOTS 0x440 * 8 */
static char kRecAssoc;
static __thread id t_current;

static void
logf_console(const char *fmt, ...)
{
	static int fd = -1;
	char line[512];
	if (fd < 0)
		fd = open("/dev/console", O_WRONLY | O_NONBLOCK);
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n > 0) {
		if (n > (int)sizeof(line)) n = sizeof(line);
		ssize_t wr = write(fd >= 0 ? fd : 2, line, (size_t)n);
		(void)wr;
	}
}

@interface Op2Sharegroup : NSObject {
@public
	void *sharedSt;
}
@end
@implementation Op2Sharegroup
- (NSUInteger)APIs {
	return 0x0f;
}
@end

@interface Op2Rec : NSObject {
@public
	void *gl;
	void *table;
	unsigned long api;
	Op2Sharegroup *sg;
	GLuint layerRb;
	GLint layerW, layerH;
	id layer;
	CFTimeInterval lastPresent;
}
@end
@implementation Op2Rec
- (void)dealloc {
	[sg release];
	[layer release];
	[super dealloc];
}
@end

static Op2Rec *
rec_of(id self)
{
	return (Op2Rec *)objc_getAssociatedObject(self, &kRecAssoc);
}

static id
create_context_with_api(id self, unsigned long api, void *shared_st)
{
	if (api < 1 || api > 3) {
		logf_console("op2gles: initWithAPI:%lu rejected (api range)\n", api);
		return nil;
	}
	void *gl = op2gl_create((int)api, shared_st);
	if (!gl) {
		logf_console("op2gles: initWithAPI:%lu returned nil (backend failed)\n", api);
		[self release];
		return nil;
	}
	Op2Rec *rec = [[Op2Rec alloc] init];
	rec->gl = gl;
	rec->api = api;
	rec->table = calloc(1, TABLE_BYTES);
	if (!rec->table) {
		op2gl_destroy(gl);
		[rec release];
		[self release];
		return nil;
	}
	op2gles_fill_table(rec->table);
	/* Apple trampolines load context arg from [MC + 0x20] = table[4]; table[0] metadata word. */
	((void **)rec->table)[0] = rec;
	((void **)rec->table)[4] = rec;

	objc_setAssociatedObject(self, &kRecAssoc, rec, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	[rec release];
	logf_console("op2gles: EAGLContext %p created for API %lu\n", self, api);
	return self;
}

static id
my_initWithAPI(id self, SEL _cmd, unsigned long api)
{
	(void)_cmd;
	return create_context_with_api(self, api, NULL);
}

static id
my_initWithAPIprops(id self, SEL _cmd, unsigned long api, id properties)
{
	(void)_cmd;
	(void)properties;
	return create_context_with_api(self, api, NULL);
}

static id
my_initWithAPISG(id self, SEL _cmd, unsigned long api, id sharegroup)
{
	(void)_cmd;
	void *shared = NULL;
	if ([sharegroup isKindOfClass:[Op2Sharegroup class]]) {
		shared = ((Op2Sharegroup *)sharegroup)->sharedSt;
	}
	return create_context_with_api(self, api, shared);
}

static unsigned long
my_API(id self, SEL _cmd)
{
	(void)_cmd;
	Op2Rec *rec = rec_of(self);
	return rec ? rec->api : 0;
}

static id
my_sharegroup(id self, SEL _cmd)
{
	(void)_cmd;
	Op2Rec *rec = rec_of(self);
	if (!rec)
		return nil;
	if (!rec->sg) {
		Op2Sharegroup *sg = [[Op2Sharegroup alloc] init];
		sg->sharedSt = op2gl_st_context(rec->gl);
		rec->sg = sg;
	}
	return rec->sg;
}

static long
my_setParameter(id self, SEL _cmd, unsigned parameter, const int32_t *values)
{
	(void)self; (void)_cmd; (void)parameter; (void)values;
	return 0;
}

static void *
my_getMacroContextPrivate(id self, SEL _cmd)
{
	(void)_cmd;
	Op2Rec *rec = rec_of(self);
	return rec ? rec->table : NULL;
}

static BOOL
my_setCurrentContext(id cls, SEL _cmd, id ctx)
{
	(void)cls; (void)_cmd;
	if (ctx == nil) {
		op2gl_make_current(NULL);
		pthread_setspecific(30, NULL);
		t_current = nil;
		return YES;
	}
	Op2Rec *rec = rec_of(ctx);
	if (!rec || !rec->gl)
		return NO;
	if (!op2gl_make_current(rec->gl)) {
		logf_console("op2gles: setCurrentContext: make_current failed\n");
		return NO;
	}
	pthread_setspecific(30, rec->table);
	t_current = ctx;
	return YES;
}

static id
my_currentContext(id cls, SEL _cmd)
{
	(void)cls; (void)_cmd;
	return t_current;
}

static BOOL
my_renderbufferStorage(id self, SEL _cmd, GLenum target, id drawable)
{
	(void)_cmd;
	Op2Rec *rec = rec_of(self);
	if (!rec || !drawable || target != GL_RENDERBUFFER)
		return NO;
	CGRect b = [(CALayer *)drawable bounds];
	CGFloat scale = [(CALayer *)drawable contentsScale];
	if (scale <= 0) scale = 1.0;
	int w = (int)lround(b.size.width * scale);
	int h = (int)lround(b.size.height * scale);
	if (w <= 0 || h <= 0 || w > 8192 || h > 8192)
		return NO;

	GLint prevRb = 0;
	glGetIntegerv(GL_RENDERBUFFER_BINDING, &prevRb);
	while (glGetError() != GL_NO_ERROR) {}
	glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, w, h);
	GLenum err = glGetError();
	if (err != GL_NO_ERROR) {
		logf_console("op2gles: renderbufferStorage:fromDrawable: glRenderbufferStorage err %#x\n", err);
		return NO;
	}
	rec->layerRb = (GLuint)prevRb;
	rec->layerW = w;
	rec->layerH = h;
	[rec->layer release];
	rec->layer = [drawable retain];
	return YES;
}

static void
free_pixels(void *info, const void *data, size_t size)
{
	(void)info; (void)size;
	free((void *)data);
}

static BOOL
present_to_layer(Op2Rec *rec)
{
	if (!rec || !rec->layer || rec->layerW <= 0 || rec->layerH <= 0)
		return NO;
	glFlush();
	CFTimeInterval now = CACurrentMediaTime();
	if (now - rec->lastPresent < 0.5)
		return YES;
	rec->lastPresent = now;
	static CGColorSpaceRef cached_cs;
	if (!cached_cs)
		cached_cs = CGColorSpaceCreateDeviceRGB();
	int w = rec->layerW, h = rec->layerH;
	size_t row = (size_t)w * 4;
	uint8_t *raw = malloc(row * h);
	uint8_t *flip = malloc(row * h);
	if (!raw || !flip) {
		free(raw); free(flip);
		return NO;
	}
	while (glGetError() != GL_NO_ERROR) {}
	glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, raw);
	if (glGetError() != GL_NO_ERROR) {
		free(raw); free(flip);
		return NO;
	}
	for (int y = 0; y < h; y++) {
		memcpy(flip + y * row, raw + (h - 1 - y) * row, row);
	}
	free(raw);

	CGDataProviderRef prov = CGDataProviderCreateWithData(NULL, flip, row * h, free_pixels);
	CGImageRef img = CGImageCreate(w, h, 8, 32, row, cached_cs, kCGImageAlphaLast, prov, NULL, false, kCGRenderingIntentDefault);
	[(CALayer *)rec->layer setContents:(id)img];
	CGImageRelease(img);
	CGDataProviderRelease(prov);
	return YES;
}

static BOOL
my_presentRenderbuffer(id self, SEL _cmd, GLenum target)
{
	(void)_cmd; (void)target;
	return present_to_layer(rec_of(self));
}

static BOOL
my_presentRenderbufferAtTime(id self, SEL _cmd, GLenum target, double t)
{
	(void)_cmd; (void)target; (void)t;
	return present_to_layer(rec_of(self));
}

static BOOL
my_presentRenderbufferAfter(id self, SEL _cmd, GLenum target, double d)
{
	(void)_cmd; (void)target; (void)d;
	return present_to_layer(rec_of(self));
}

static void
my_dealloc(id self, SEL _cmd)
{
	Op2Rec *rec = rec_of(self);
	if (t_current == self) {
		op2gl_make_current(NULL);
		pthread_setspecific(30, NULL);
		t_current = nil;
	}
	if (rec) {
		op2gl_destroy(rec->gl);
		rec->gl = NULL;
		free(rec->table);
		rec->table = NULL;
	}
	objc_setAssociatedObject(self, &kRecAssoc, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);

	struct objc_super sup = { self, class_getSuperclass(objc_getClass("EAGLContext")) };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, _cmd);
}

__attribute__((constructor)) static void
install_bridge(void)
{
	const char *prog = getprogname();
	if (!prog || strcmp(prog, "SystemCheck") != 0) {
		return;
	}
	Class cls = objc_getClass("EAGLContext");
	if (!cls) {
		logf_console("op2gles: EAGLContext class not found at load\n");
		return;
	}
	struct { const char *sel; IMP imp; } inst[] = {
		{ "initWithAPI:", (IMP)my_initWithAPI },
		{ "initWithAPI:properties:", (IMP)my_initWithAPIprops },
		{ "initWithAPI:sharegroup:", (IMP)my_initWithAPISG },
		{ "API", (IMP)my_API },
		{ "sharegroup", (IMP)my_sharegroup },
		{ "setParameter:to:", (IMP)my_setParameter },
		{ "getMacroContextPrivate", (IMP)my_getMacroContextPrivate },
		{ "renderbufferStorage:fromDrawable:", (IMP)my_renderbufferStorage },
		{ "presentRenderbuffer:", (IMP)my_presentRenderbuffer },
		{ "presentRenderbuffer:atTime:", (IMP)my_presentRenderbufferAtTime },
		{ "presentRenderbuffer:afterMinimumDuration:", (IMP)my_presentRenderbufferAfter },
		{ "dealloc", (IMP)my_dealloc },
	};
	int n = 0;
	for (size_t i = 0; i < sizeof(inst) / sizeof(inst[0]); i++) {
		Method m = class_getInstanceMethod(cls, sel_registerName(inst[i].sel));
		if (m) {
			method_setImplementation(m, inst[i].imp);
			n++;
		} else {
			logf_console("op2gles: missing instance method %s\n", inst[i].sel);
		}
	}
	Class meta = object_getClass(cls);
	Method m1 = class_getInstanceMethod(meta, sel_registerName("setCurrentContext:"));
	Method m2 = class_getInstanceMethod(meta, sel_registerName("currentContext"));
	if (m1) method_setImplementation(m1, (IMP)my_setCurrentContext);
	if (m2) method_setImplementation(m2, (IMP)my_currentContext);
	logf_console("op2gles: bridge installed (%d/%zu instance hooks, class hooks %d%d)\n",
	    n, sizeof(inst) / sizeof(inst[0]), m1 != NULL, m2 != NULL);
}
