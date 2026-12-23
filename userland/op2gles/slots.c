#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef unsigned int GLenum, GLbitfield, GLuint;
typedef int GLint, GLsizei, GLfixed, GLclampx;
typedef unsigned char GLboolean, GLubyte;
typedef signed char GLbyte;
typedef short GLshort;
typedef unsigned short GLushort, GLhalf;
typedef float GLfloat, GLclampf;
typedef double GLdouble, GLclampd;
typedef char GLchar;
typedef void GLvoid;
typedef long GLintptr, GLsizeiptr;
typedef int64_t GLint64;
typedef uint64_t GLuint64;
typedef struct __GLsync *GLsync;
typedef void *GLeglImageOES;
typedef void (*GLDEBUGPROC)(GLenum, GLenum, GLuint, GLenum, GLsizei, const GLchar *, const void *);
typedef GLDEBUGPROC GLDEBUGPROCKHR;

#define SLOTS 0x440

#define EAGL_ENTER(c, o) ((void)0)
#define EAGL_LEAVE(c, o) ((void)0)

static int eagl_tracing;
static void eagl_trace(const char *fmt, ...) { (void)fmt; }
static void eagl_trace_floats(const float *v, int n) { (void)v; (void)n; }
static long eagl_missing(void *context, unsigned offset);

static unsigned long
info_off(void *ret, void *base)
{
	return (unsigned long)ret - (unsigned long)base;
}

static long
eagl_missing(void *context, unsigned offset)
{
	static uint8_t seen[SLOTS];
	(void)context;
	if (offset / 8 < SLOTS && !seen[offset / 8]) {
		seen[offset / 8] = 1;
		void *bt[16];
		int nb = backtrace(bt, 16);
		Dl_info selfdi;
		void *selfbase = dladdr((void *)eagl_missing, &selfdi) ? selfdi.dli_fbase : NULL;
		void *ret = NULL;
		for (int i = 1; i < nb; i++) {
			Dl_info di;
			if (dladdr(bt[i], &di) && di.dli_fbase != selfbase) {
				ret = bt[i];
				break;
			}
		}
		Dl_info di;
		char caller[96] = "?";
		if (ret && dladdr(ret, &di)) {
			const char *img = di.dli_fname ? strrchr(di.dli_fname, '/') : NULL;
			img = img ? img + 1 : di.dli_fname;
			if (di.dli_sname)
				snprintf(caller, sizeof(caller), "%s+%#lx (%s)", di.dli_sname,
				    (unsigned long)ret - (unsigned long)di.dli_saddr, img ? img : "?");
			else
				snprintf(caller, sizeof(caller), "%s+%#lx", img ? img : "?",
				    info_off(ret, di.dli_fbase));
		}
		char line[256];
		int n = snprintf(line, sizeof(line), "op2gles: unimplemented slot %#x called from %s\n", offset, caller);
		int fd = open("/dev/console", O_WRONLY | O_NONBLOCK);
		if (fd >= 0) {
			ssize_t wr = write(fd, line, (size_t)n);
			(void)wr;
		}
	}
	return 0;
}

#define EAGL_GEN_DECLARATIONS
#include "eagl_gen.h"
#undef EAGL_GEN_DECLARATIONS

static void
my_glPushGroupMarkerEXT(void *context, GLenum source, GLuint id, GLsizei length, const GLchar *message)
{
	(void)context; (void)source; (void)id; (void)length; (void)message;
}

static void
my_glPopGroupMarkerEXT(void *context)
{
	(void)context;
}

static void
my_glDeleteProgram(void *context, GLuint name)
{
	(void)context;
	if (glIsProgram(name)) {
		glDeleteProgram(name);
	} else {
		glDeleteShader(name);
	}
}

#define EAGL_GEN_TABLE
#include "eagl_gen.h"
#undef EAGL_GEN_TABLE

_Static_assert(EAGL_TABLE_SIZE <= SLOTS * 8, "EAGL slot table too large");

void
op2gles_fill_table(void **table)
{
	eagl_fill_table(table);
}
