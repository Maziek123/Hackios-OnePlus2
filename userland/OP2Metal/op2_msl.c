/*
 * OP2Metal: Metal shader source to a metallib, with iOS's own compiler (2026-12-17).
 *
 * iOS ships the Metal front end: GPUCompiler.framework (clang's "metalfe" and the metal_stdlib headers). On an iPhone
 * MTLCompilerService runs it for Metal.framework (MTLCompiler.framework, request 13, at 0x1cc5a6af4 in 15.6): a compiler,
 * an LLVM context, the source and one string of options in, an LLVM memory buffer with a metallib out. Nothing of it
 * depends on the GPU. Metal's way to that service needs a compiler plug-in for the GPU, which we do not have (our back end
 * is Mesa, from the metallib's AIR), so it is called here, in the process itself.
 *
 * Nothing is loaded before the first shader that comes as source.
 */
#include <TargetConditionals.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "op2_msl.h"

#define GPU_COMPILER "/System/Library/PrivateFrameworks/GPUCompiler.framework/Libraries/libGPUCompiler.dylib"
#if TARGET_OS_OSX
#define LLVM "/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/Current/Libraries/libLLVM.dylib"
#else
#define LLVM "/usr/lib/libLLVM.dylib"
#endif
#define STACK (8u * 1024 * 1024)        /* clang is recursive, and a thread of an app's has 512 KB */

static struct {
	void *compiler;
	/* compiler, context, source, (3 for headers, none), options, what was said, the metallib */
	int (*build)(void *, void *, const char *, size_t, void *, void *, const char *, char **, void **);
	void *(*context)(void);
	void (*context_dispose)(void *);
	const void *(*start)(void *);
	size_t (*size)(void *);
	void (*dispose)(void *);
	char why[256];
} C;

struct job {
	const char *source, *args;
	void *out;
	size_t size;
	char *log;
	int result;
};

static void
load(void)
{
	void *g = dlopen(GPU_COMPILER, RTLD_LAZY | RTLD_LOCAL);
	void *l = g ? dlopen(LLVM, RTLD_LAZY | RTLD_LOCAL) : NULL;

	if (l == NULL) {
		const char *e = dlerror();
		snprintf(C.why, sizeof(C.why), "the Metal compiler does not load: %s", e ? e : "?");
		return;
	}
	void *(*create)(int) = (void *(*)(int))dlsym(g, "MTLGPUCompilerCreate");
	*(void **)&C.build = dlsym(g, "MTLGPUCompilerBuildFromSourceToBuffer");
	*(void **)&C.context = dlsym(l, "LLVMContextCreate");
	*(void **)&C.context_dispose = dlsym(l, "LLVMContextDispose");
	*(void **)&C.start = dlsym(l, "LLVMGetBufferStart");
	*(void **)&C.size = dlsym(l, "LLVMGetBufferSize");
	*(void **)&C.dispose = dlsym(l, "LLVMDisposeMemoryBuffer");
	if (!create || !C.build || !C.context || !C.context_dispose || !C.start || !C.size || !C.dispose) {
		snprintf(C.why, sizeof(C.why), "the Metal compiler has not the functions expected");
		return;
	}
	C.compiler = create(0);
	if (C.compiler == NULL)
		snprintf(C.why, sizeof(C.why), "the Metal compiler does not start");
}

static void *
run(void *arg)
{
	static pthread_once_t once = PTHREAD_ONCE_INIT;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	struct job *j = arg;
	char *said = NULL;
	void *buffer = NULL;

	pthread_setname_np("op2.msl");
	pthread_once(&once, load);
	if (C.compiler == NULL) {
		j->log = strdup(C.why);
		return NULL;
	}
	pthread_mutex_lock(&lock);      /* one compiler, one at a time */
	void *context = C.context();
	int ok = C.build(C.compiler, context, j->source, 0, NULL, NULL, j->args, &said, &buffer);
	if (buffer) {
		size_t n = C.size(buffer);
		if (ok && n && (j->out = malloc(n)) != NULL) {
			memcpy(j->out, C.start(buffer), n);
			j->size = n;
			j->result = 0;
		}
		C.dispose(buffer);
	}
	C.context_dispose(context);
	pthread_mutex_unlock(&lock);
	if (said && *said)
		j->log = strdup(said);  /* (SAID itself stays: whose allocator it is from is not known) */
	return NULL;
}

int
op2_msl_compile(const char *source, const char *args, void **out, size_t *out_size, char **log)
{
	struct job j = { .source = source, .args = args, .result = -1 };
	pthread_attr_t attr;
	pthread_t t;

	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, STACK);
	pthread_attr_set_qos_class_np(&attr, qos_class_self() == QOS_CLASS_UNSPECIFIED ? QOS_CLASS_DEFAULT : qos_class_self(), 0);
	int e = pthread_create(&t, &attr, run, &j);
	pthread_attr_destroy(&attr);
	if (e == 0)
		pthread_join(t, NULL);
	else
		j.log = strdup("no thread for the Metal compiler");
	*out = j.out;
	*out_size = j.size;
	if (log)
		*log = j.log;
	else
		free(j.log);
	return j.result;
}
