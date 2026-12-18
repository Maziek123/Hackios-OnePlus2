/*
 * waittest BINARY METALLIB: does OP2Metal keep its promises when a frame's commit no longer waits for the GPU (RUNNING AHEAD in
 * OP2Metal.m)? BINARY is an OP2Metal binary (it need not be the installed one), METALLIB cleartest.metallib (rect_v, rect_f).
 * Run it with OP2METAL_WAIT=1 (every commit waits, the old way) and without: every "result" line must be the same, every check
 * must pass; only the "time" lines differ. Nothing is shown: the drawables are objects of this program that note when they are
 * presented and look at their surface's own memory at that moment.
 */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>

#define W 1080
#define H 1920
#define BPR (1088 * 4)

static id<MTLDevice> dev;
static id<MTLRenderPipelineState> pso;
static int bad;
static atomic_int presents, completions, committed, mostAhead;
static uint64_t hash = 1469598103934665603ull;
static pthread_mutex_t hashLock = PTHREAD_MUTEX_INITIALIZER;

static void
check(bool ok, NSString *what)
{
	if (!ok) {
		__sync_fetch_and_add(&bad, 1);
		printf("FAIL %s\n", what.UTF8String);
	}
}

static double
ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

static void
note(uint32_t v)
{
	pthread_mutex_lock(&hashLock);
	hash = (hash ^ v) * 1099511628211ull;
	pthread_mutex_unlock(&hashLock);
}

/* what the memory itself holds, asking neither Metal nor the driver (both would wait for the GPU): four points */
static bool
memoryIs(IOSurfaceRef s, uint32_t want, uint32_t *got)
{
	static const unsigned at[4][2] = { { 2, 2 }, { W / 2, H / 2 }, { W - 3, 5 }, { W - 3, H - 3 } };
	const uint8_t *p = IOSurfaceGetBaseAddress(s);
	for (int i = 0; i < 4; i++) {
		const uint32_t *px = (const uint32_t *)(p + at[i][1] * BPR + at[i][0] * 4);
		sys_dcache_flush((void *)px, 4);   /* this CPU's copy of the line, if it has an old one */
		*got = *(const volatile uint32_t *)px;
		if (*got != want)
			return false;
	}
	return true;
}

/* a frame's colour: 0 and 255 only, so that no rounding is involved; 7 that differ from their neighbours */
static void
colour(int frame, float c[4], uint32_t *bgra)
{
	int k = 1 + frame % 7;
	c[0] = k & 1 ? 1 : 0, c[1] = k & 2 ? 1 : 0, c[2] = k & 4 ? 1 : 0, c[3] = 1;
	*bgra = 0xff000000u | (k & 1 ? 0xff0000u : 0) | (k & 2 ? 0xff00u : 0) | (k & 4 ? 0xffu : 0);
}

@interface Drawable : NSObject
@property(nonatomic) IOSurfaceRef surface;
@property(nonatomic, strong) id<MTLTexture> texture;
@property(nonatomic) int frame;      /* the frame it carries now */
@property(nonatomic) bool look;      /* check the memory when presented */
@property(nonatomic, strong) dispatch_semaphore_t free;
- (void)present;
@end
@implementation Drawable
- (void)present
{
	int n = atomic_fetch_add(&presents, 1);
	check(n == _frame, [NSString stringWithFormat:@"frame %d was presented as number %d", _frame, n]);
	if (_look) {
		float c[4];
		uint32_t want, got = 0;
		colour(_frame, c, &want);
		/* every 32nd pixel of every 16th row, the last rows first (drawn last): the rest of a job may still sit in the GPU's
		 * colour cache when the job counts as done (2026-12-17) */
		const uint8_t *p = IOSurfaceGetBaseAddress(_surface);
		unsigned stale = 0, x0 = W, y0 = H, x1 = 0, y1 = 0;
		for (int y = H - 3; y >= 0; y -= 16) {
			for (int x = W - 3; x >= 0; x -= 32) {
				const uint32_t *px = (const uint32_t *)(p + y * BPR + x * 4);
				sys_dcache_flush((void *)px, 4);
				uint32_t v = *(const volatile uint32_t *)px;
				if (v == want)
					continue;
				if (!stale++)
					got = v;
				x0 = MIN(x0, (unsigned)x), x1 = MAX(x1, (unsigned)x), y0 = MIN(y0, (unsigned)y), y1 = MAX(y1, (unsigned)y);
			}
		}
		bool done = stale == 0;
		if (done)
			got = want;
		else
			printf("stale frame %d: %u of 4080 points, x %u-%u y %u-%u, first %08x not %08x\n", _frame, stale, x0, x1, y0, y1, got, want);
		check(done, [NSString stringWithFormat:@"frame %d presented before the GPU was done: %08x, not %08x", _frame, got, want]);
		note(got);
	}
	if (_free)
		dispatch_semaphore_signal(_free);
}
@end

static Drawable *
makeDrawable(void)
{
	Drawable *d = [Drawable new];
	d.surface = IOSurfaceCreate((__bridge CFDictionaryRef) @{
		(id)kIOSurfaceWidth: @W, (id)kIOSurfaceHeight: @H, (id)kIOSurfaceBytesPerElement: @4,
		(id)kIOSurfaceBytesPerRow: @BPR, (id)kIOSurfaceAllocSize: @(BPR * H), (id)kIOSurfacePixelFormat: @0x42475241 });
	if (d.surface == NULL)
		return nil;
	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H
	                                                                          mipmapped:NO];
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	d.texture = [dev newTextureWithDescriptor:td iosurface:d.surface plane:0];
	return d.texture ? d : nil;
}

/* a pass: clear to black, `layers` full-screen rectangles in white (the GPU's work), then one in the frame's colour */
static void
pass(id<MTLCommandBuffer> cb, id<MTLTexture> t, int layers, const float c[4], id<MTLBuffer> buf, size_t off)
{
	static const float r[8] = { -1, -1, 1, 1, 0.5f }, white[4] = { 1, 1, 1, 1 };
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
	rp.colorAttachments[0].texture = t;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
	[e setRenderPipelineState:pso];
	[e setVertexBytes:r length:sizeof(r) atIndex:0];
	[e setFragmentBytes:white length:sizeof(white) atIndex:0];
	for (int i = 0; i < layers; i++)
		[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
	if (buf)
		[e setFragmentBuffer:buf offset:off atIndex:0];
	else
		[e setFragmentBytes:c length:16 atIndex:0];
	[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
	[e endEncoding];
}

/* until `n` drawables were presented: then they may carry another frame */
static void
settle(int n)
{
	for (int i = 0; i < 5000 && atomic_load(&presents) < n; i++)
		usleep(1000);
	check(atomic_load(&presents) == n, [NSString stringWithFormat:@"%d presented, not %d", atomic_load(&presents), n]);
}

/* 1. frames as a game makes them: three drawables in turn, colours out of a buffer that is written anew for each frame as soon as
 * the handler of the frame that used it last has run */
static void
frames(id<MTLCommandQueue> q, int count, int layers, int cpuMs)
{
	atomic_store(&presents, 0), atomic_store(&completions, 0), atomic_store(&committed, 0), atomic_store(&mostAhead, 0);
	Drawable *d[3];
	for (int i = 0; i < 3; i++) {
		d[i] = makeDrawable();
		if (!d[i]) {
			check(false, @"no surface or texture for a drawable");
			return;
		}
		d[i].free = dispatch_semaphore_create(1);
		d[i].look = true;
	}
	id<MTLBuffer> ring = [dev newBufferWithLength:3 * 256 options:0];
	dispatch_semaphore_t ringFree = dispatch_semaphore_create(3), all = dispatch_semaphore_create(0);
	double start = ms(), inCommit = 0;
	for (int f = 0; f < count; f++) {
		@autoreleasepool {
			Drawable *x = d[f % 3];
			dispatch_semaphore_wait(x.free, DISPATCH_TIME_FOREVER);
			dispatch_semaphore_wait(ringFree, DISPATCH_TIME_FOREVER);
			x.frame = f;
			float c[4];
			uint32_t want;
			colour(f, c, &want);
			memcpy((uint8_t *)ring.contents + (f % 3) * 256, c, 16);
			id<MTLCommandBuffer> cb = [q commandBuffer];
			pass(cb, x.texture, layers, NULL, ring, (size_t)(f % 3) * 256);
			[cb presentDrawable:(id<MTLDrawable>)x];
			[cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
				int n = atomic_fetch_add(&completions, 1);
				check(n == f, [NSString stringWithFormat:@"handler of frame %d ran as number %d", f, n]);
				check(b.status == MTLCommandBufferStatusCompleted, @"a handler ran before its buffer said completed");
				check(atomic_load(&presents) == f + 1, @"a handler ran before its frame was presented");
				dispatch_semaphore_signal(ringFree);
				if (f == count - 1)
					dispatch_semaphore_signal(all);
			}];
			double t0 = ms();
			[cb commit];
			inCommit += ms() - t0;
			int ahead = atomic_fetch_add(&committed, 1) + 1 - atomic_load(&presents);
			if (ahead > atomic_load(&mostAhead))
				atomic_store(&mostAhead, ahead);
			for (double until = ms() + cpuMs; ms() < until;)
				;   /* the game's own work */
		}
	}
	check(dispatch_semaphore_wait(all, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0, @"the last handler never ran");
	double took = ms() - start;
	check(atomic_load(&mostAhead) <= 3, @"more than three frames were not presented yet");
	printf("result frames %d x %d layers: %d presented, %d completed\n", count, layers, atomic_load(&presents),
	    atomic_load(&completions));
	printf("time frames %d x %d layers, %d ms of CPU each: %.2f ms a frame, %.2f ms of it in commit, at most %d not presented\n", count,
	    layers, cpuMs, took / count, inCommit / count, atomic_load(&mostAhead));
	for (int i = 0; i < 3; i++)
		CFRelease(d[i].surface);
}

int
main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc != 3 || !dlopen(argv[1], RTLD_NOW | RTLD_LOCAL)) {
		printf("usage: waittest OP2METAL-BINARY METALLIB (%s)\n", argc == 3 ? dlerror() : "");
		return 2;
	}
	@autoreleasepool {
		id raw = [NSClassFromString(@"OP2MetalDevice") alloc];
		SEL init = NSSelectorFromString(@"initWithAcceleratorPort:");
		if (!raw || ![raw respondsToSelector:init]) {
			printf("no OP2MetalDevice in %s (metal=3 missing?)\n", argv[1]);
			return 2;
		}
		dev = ((id(*)(id, SEL, unsigned))[raw methodForSelector:init])(raw, init, 0);
		NSError *err = nil;
		NSData *ml = [NSData dataWithContentsOfFile:@(argv[2])];
		dispatch_data_t dd = dispatch_data_create(ml.bytes, ml.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
		id<MTLLibrary> lib = ml ? [dev newLibraryWithData:dd error:&err] : nil;
		MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
		pd.vertexFunction = [lib newFunctionWithName:@"rect_v"];
		pd.fragmentFunction = [lib newFunctionWithName:@"rect_f"];
		pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
		pso = pd.vertexFunction ? [dev newRenderPipelineStateWithDescriptor:pd error:&err] : nil;
		id<MTLCommandQueue> q = [dev newCommandQueue];
		if (!pso || !q) {
			printf("FAIL start: no pipeline (%s)\n", err ? err.description.UTF8String : "no library?");
			return 1;
		}
		bool old = getenv("OP2METAL_WAIT") != NULL;
		printf("%s, %s\n", dev.name.UTF8String, old ? "every commit waits" : "frames may run ahead");

		frames(q, 60, 0, 0);
		frames(q, 60, 6, 0);
		frames(q, 60, 3, 8);

		float c[4], c2[4];
		uint32_t want, want2, got = 0;
		colour(1, c, &want), colour(3, c2, &want2);
		Drawable *a = makeDrawable(), *b = makeDrawable();
		uint32_t *px = malloc(W * H * 4);

		/* 2. nothing presented: the surface is ready when commit returns */
		id<MTLCommandBuffer> cb = [q commandBuffer];
		pass(cb, a.texture, 6, c, nil, 0);
		[cb commit];
		check(memoryIs(a.surface, want, &got), @"a buffer that presents nothing was not waited for");
		printf("result nothing presented: %08x\n", got);

		/* 3. another surface is written than the one presented: ready when commit returns */
		atomic_store(&presents, 0);
		a.frame = 0, b.frame = 1;
		cb = [q commandBuffer];
		pass(cb, b.texture, 6, c2, nil, 0);
		pass(cb, a.texture, 0, c, nil, 0);
		[cb presentDrawable:(id<MTLDrawable>)a];
		[cb commit];
		check(memoryIs(b.surface, want2, &got), @"a second surface was not waited for");
		printf("result second surface: %08x\n", got);
		settle(1);

		/* 4. waitUntilCompleted, and reading back, see the finished frame */
		colour(5, c, &want);
		cb = [q commandBuffer];
		pass(cb, b.texture, 6, c, nil, 0);
		[cb presentDrawable:(id<MTLDrawable>)b];
		[cb commit];
		[cb waitUntilScheduled];
		[cb waitUntilCompleted];
		check(memoryIs(b.surface, want, &got) && cb.status == MTLCommandBufferStatusCompleted, @"waitUntilCompleted came back early");
		printf("result waitUntilCompleted: %08x\n", got);
		settle(2);
		a.frame = 2;
		colour(6, c, &want);
		cb = [q commandBuffer];
		pass(cb, a.texture, 6, c, nil, 0);
		[cb presentDrawable:(id<MTLDrawable>)a];
		[cb commit];
		memset(px, 0, W * H * 4);
		[a.texture getBytes:px bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
		uint32_t wrong = 0;
		for (int i = 0; i < W * H; i++)
			wrong += px[i] != want;
		check(wrong == 0, @"getBytes after commit read an unfinished frame");
		printf("result read back after commit: %u wrong of %d\n", wrong, W * H);
		settle(3);

		/* 5. what the CPU writes to the texture after commit comes after the frame, not under it */
		b.frame = 3;
		cb = [q commandBuffer];
		pass(cb, b.texture, 6, c, nil, 0);
		[cb presentDrawable:(id<MTLDrawable>)b];
		[cb commit];
		for (int i = 0; i < W * 100; i++)
			px[i] = 0xff123456;
		[b.texture replaceRegion:MTLRegionMake2D(0, 0, W, 100) mipmapLevel:0 withBytes:px bytesPerRow:W * 4];
		[b.texture getBytes:px bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
		wrong = 0;
		for (int i = 0; i < W * H; i++)
			wrong += px[i] != (i < W * 100 ? 0xff123456u : want);
		check(wrong == 0, @"an upload after commit and the frame before it got mixed up");
		printf("result upload after commit: %u wrong of %d\n", wrong, W * H);
		settle(4);

		/* 6. an empty buffer and one that presents nothing, committed behind a frame: their handlers run after its own */
		atomic_store(&completions, 0);
		a.frame = 4;
		static int order[3] = { -1, -1, -1 };
		dispatch_semaphore_t all = dispatch_semaphore_create(0);
		for (int i = 0; i < 3; i++) {
			cb = [q commandBuffer];
			if (i == 0) {
				pass(cb, a.texture, 6, c, nil, 0);
				[cb presentDrawable:(id<MTLDrawable>)a];
			} else if (i == 2) {
				pass(cb, b.texture, 0, c, nil, 0);
			}
			[cb addCompletedHandler:^(__unused id<MTLCommandBuffer> x) {
				order[atomic_fetch_add(&completions, 1)] = i;
				if (i == 2)
					dispatch_semaphore_signal(all);
			}];
			[cb commit];
		}
		check(dispatch_semaphore_wait(all, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0, @"three buffers: a handler is missing");
		check(order[0] == 0 && order[1] == 1 && order[2] == 2, @"three buffers: handlers out of order");
		printf("result handler order: %d %d %d\n", order[0], order[1], order[2]);

		/* 6b. waitUntilCompleted comes back only after the buffer's handlers have run, for a frame and for a buffer behind one */
		for (int i = 0; i < 2; i++) {
			__block atomic_int ran = 0;
			if (i)
				a.frame = 6;
			else
				b.frame = 5;
			cb = [q commandBuffer];
			pass(cb, i ? a.texture : b.texture, 2, c, nil, 0);
			[cb presentDrawable:(id<MTLDrawable>)(i ? a : b)];
			id<MTLCommandBuffer> last = cb;
			if (i) {
				[cb commit];
				last = [q commandBuffer];
			}
			[last addCompletedHandler:^(__unused id<MTLCommandBuffer> x) {
				usleep(30000);
				atomic_store(&ran, 1);
			}];
			[last commit];
			[last waitUntilCompleted];
			check(atomic_load(&ran) == 1, i ? @"waitUntilCompleted (behind a frame) came back before the handler ran" :
			                                  @"waitUntilCompleted came back before the handler ran");
			printf("result handler before waitUntilCompleted returns: %d\n", atomic_load(&ran));
			usleep(60000);
		}

		/* 7. a handler that commits and waits itself, and buffers and textures let go while the GPU uses them */
		atomic_store(&presents, 0);
		for (int f = 0; f < 30; f++) {
			@autoreleasepool {
				Drawable *x = f & 1 ? b : a;
				dispatch_semaphore_t one = dispatch_semaphore_create(0);
				x.frame = f, x.look = true;
				colour(f, c, &want);
				id<MTLBuffer> tmp = [dev newBufferWithBytes:c length:16 options:0];
				MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:512
				                                                                             height:512 mipmapped:NO];
				td.usage = MTLTextureUsageRenderTarget;
				id<MTLTexture> off = [dev newTextureWithDescriptor:td];
				cb = [q commandBufferWithUnretainedReferences];
				pass(cb, off, 4, c, nil, 0);
				pass(cb, x.texture, 3, NULL, tmp, 0);
				[cb presentDrawable:(id<MTLDrawable>)x];
				[cb addCompletedHandler:^(__unused id<MTLCommandBuffer> y) {
					id<MTLCommandBuffer> inner = [q commandBuffer];
					[inner commit];
					[inner waitUntilCompleted];
					dispatch_semaphore_signal(one);
				}];
				[cb commit];
				off = nil;
				tmp = nil;
				for (int k = 0; k < 8; k++) {   /* new ones of the same size, which must not land in the memory still in use */
					id<MTLBuffer> fill = [dev newBufferWithLength:16 options:0];
					memset(fill.contents, 0x3f, 16);
				}
				check(dispatch_semaphore_wait(one, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0, @"a handler that commits never came back");
			}
		}
		printf("result freed while in use: %d presented\n", atomic_load(&presents));
		printf("result hash of every presented frame: %016llx\n", (unsigned long long)hash);
	}
	printf("%s\n", bad ? "FAILED" : "checks passed");
	return bad != 0;
}
