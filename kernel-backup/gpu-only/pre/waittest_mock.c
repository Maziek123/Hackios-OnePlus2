/*
 * Stands in for op2mtl.dylib on the Mac (tools/waittest.sh host): a "GPU" that is a thread. A commit queues the passes encoded
 * so far; the thread takes MOCK_MS per full-screen draw and writes the last draw's colour only at the end, so whoever looks too
 * early sees the old picture. Only what waittest.m uses. MOCK_EARLY=1: op2mtl_wait lies (says done at once): waittest must fail.
 */
#include <IOSurface/IOSurfaceRef.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "op2mtl.h"

struct op2mtl_buffer { void *mem; size_t size; int refs; };
struct op2mtl_texture { uint32_t *mem; size_t row; uint32_t w, h; IOSurfaceRef s; int refs; };
struct job { struct job *next; op2mtl_texture *t; int draws; float c[4]; op2mtl_buffer *b; size_t off; uint64_t fence; };
static pthread_mutex_t L = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t C = PTHREAD_COND_INITIALIZER;
static struct job *open_, *list, *queued;
static uint64_t seq, done;
static int dummy;

/* freed memory is overwritten: a job that still reads it draws a wrong colour */
static void buf_unref(op2mtl_buffer *b) { if (b && !--b->refs) { memset(b->mem, 0, b->size); free(b->mem); free(b); } }
static void tex_unref(op2mtl_texture *t) { if (t && !--t->refs) { if (t->s) CFRelease(t->s); else free(t->mem); free(t); } }

static void *
gpu(void *arg)
{
	(void)arg;
	double per = getenv("MOCK_MS") ? atof(getenv("MOCK_MS")) : 1.5;
	for (;;) {
		pthread_mutex_lock(&L);
		while (!queued)
			pthread_cond_wait(&C, &L);
		struct job *j = queued;
		pthread_mutex_unlock(&L);
		if (j->t) {
			usleep((useconds_t)(per * 1000 * j->draws * (j->t->w >= 1000 ? 1 : 0.2)));
			float c[4];
			memcpy(c, j->b ? (float *)((char *)j->b->mem + j->off) : j->c, 16);
			uint32_t v = (uint32_t)(c[3] * 255) << 24 | (uint32_t)(c[0] * 255) << 16 | (uint32_t)(c[1] * 255) << 8 | (uint32_t)(c[2] * 255);
			for (uint32_t y = 0; y < j->t->h; y++)
				for (uint32_t x = 0; x < j->t->w; x++)
					((uint32_t *)((char *)j->t->mem + y * j->t->row))[x] = v;
		}
		pthread_mutex_lock(&L);
		queued = j->next;
		if (j->fence)
			done = j->fence;
		tex_unref(j->t), buf_unref(j->b);
		pthread_cond_broadcast(&C);
		pthread_mutex_unlock(&L);
		free(j);
	}
	return NULL;
}

static void
push(struct job **l, struct job *j)
{
	while (*l)
		l = &(*l)->next;
	*l = j;
}

#define E OP2MTL_API
E unsigned op2mtl_version(void) { return OP2MTL_VERSION; }
E const char *op2mtl_last_error(void) { return "mock"; }
E void op2mtl_set_log(void (*f)(const char *)) { (void)f; }
E op2mtl_device *op2mtl_device_open(void) { pthread_t t; pthread_create(&t, NULL, gpu, NULL); return (op2mtl_device *)&dummy; }
E const char *op2mtl_device_name(op2mtl_device *d) { (void)d; return "mock"; }
E op2mtl_library *op2mtl_library_new(op2mtl_device *d, const void *p, size_t n) { (void)d, (void)p, (void)n; return (op2mtl_library *)&dummy; }
E void op2mtl_library_free(op2mtl_library *l) { (void)l; }
E bool op2mtl_library_has(op2mtl_library *l, const char *f) { (void)l, (void)f; return true; }
E op2mtl_pipeline *op2mtl_pipeline_new(op2mtl_device *d, const struct op2mtl_pipeline_desc *p) { (void)d, (void)p; return (op2mtl_pipeline *)&dummy; }
E void op2mtl_pipeline_free(op2mtl_pipeline *p) { (void)p; }
E op2mtl_buffer *op2mtl_buffer_new(op2mtl_device *d, size_t n) { (void)d; op2mtl_buffer *b = calloc(1, sizeof(*b)); b->mem = calloc(1, n), b->size = n, b->refs = 1; return b; }
E void *op2mtl_buffer_contents(op2mtl_buffer *b) { return b->mem; }
E void op2mtl_buffer_free(op2mtl_buffer *b) { pthread_mutex_lock(&L); buf_unref(b); pthread_mutex_unlock(&L); }
E op2mtl_texture *op2mtl_texture_new(op2mtl_device *d, uint32_t f, uint32_t w, uint32_t h, uint32_t l, uint32_t u)
{
	(void)d, (void)f, (void)l, (void)u;
	op2mtl_texture *t = calloc(1, sizeof(*t));
	t->w = w, t->h = h, t->row = w * 4, t->refs = 1, t->mem = calloc(h, t->row);
	return t;
}
E op2mtl_texture *op2mtl_texture_from_iosurface(op2mtl_device *d, uint32_t id, uint32_t f, uint32_t w, uint32_t h, uint32_t row)
{
	(void)d, (void)f;
	op2mtl_texture *t = calloc(1, sizeof(*t));
	t->s = IOSurfaceLookup(id), t->w = w, t->h = h, t->row = row, t->refs = 1, t->mem = IOSurfaceGetBaseAddress(t->s);
	return t;
}
static void idle(void) { while (queued) pthread_cond_wait(&C, &L); }   /* as freedreno: a CPU access waits for the GPU */
E bool op2mtl_texture_replace(op2mtl_texture *t, uint32_t l, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void *p, size_t bpr)
{
	(void)l;
	pthread_mutex_lock(&L);
	if (!getenv("MOCK_NOSYNC"))
		idle();
	for (uint32_t r = 0; r < h; r++)
		memcpy((char *)t->mem + (y + r) * t->row + x * 4, (const char *)p + r * bpr, w * 4);
	pthread_mutex_unlock(&L);
	return true;
}
E bool op2mtl_texture_read(op2mtl_texture *t, uint32_t l, uint32_t x, uint32_t y, uint32_t w, uint32_t h, void *p, size_t bpr)
{
	(void)l;
	pthread_mutex_lock(&L);
	if (!getenv("MOCK_NOSYNC"))
		idle();
	for (uint32_t r = 0; r < h; r++)
		memcpy((char *)p + r * bpr, (char *)t->mem + (y + r) * t->row + x * 4, w * 4);
	pthread_mutex_unlock(&L);
	return true;
}
E void op2mtl_texture_free(op2mtl_texture *t) { pthread_mutex_lock(&L); tex_unref(t); pthread_mutex_unlock(&L); }
E op2mtl_sampler *op2mtl_sampler_new(op2mtl_device *d, const struct op2mtl_sampler_desc *s) { (void)d, (void)s; return (op2mtl_sampler *)&dummy; }
E void op2mtl_sampler_free(op2mtl_sampler *s) { (void)s; }
E bool op2mtl_pass_begin(op2mtl_device *d, const struct op2mtl_pass_attachment a[OP2MTL_MAX_COLOR])
{
	(void)d;
	pthread_mutex_lock(&L);
	open_ = calloc(1, sizeof(*open_));
	open_->t = a[0].texture, open_->t->refs++, open_->draws = 1;
	pthread_mutex_unlock(&L);
	return true;
}
E void op2mtl_set_pipeline(op2mtl_device *d, op2mtl_pipeline *p) { (void)d, (void)p; }
E void op2mtl_set_viewport(op2mtl_device *d, double a, double b, double c, double e, double f, double g) { (void)d, (void)a, (void)b, (void)c, (void)e, (void)f, (void)g; }
E void op2mtl_set_scissor(op2mtl_device *d, uint32_t a, uint32_t b, uint32_t c, uint32_t e) { (void)d, (void)a, (void)b, (void)c, (void)e; }
E void op2mtl_set_buffer(op2mtl_device *d, unsigned st, unsigned i, op2mtl_buffer *b, size_t off)
{
	(void)d, (void)i;
	if (st != 1 || !open_)
		return;
	pthread_mutex_lock(&L);
	buf_unref(open_->b);
	if ((open_->b = b))
		b->refs++;
	open_->off = off;
	pthread_mutex_unlock(&L);
}
E void op2mtl_set_buffer_offset(op2mtl_device *d, unsigned st, unsigned i, size_t off) { (void)d, (void)i; if (st == 1 && open_) open_->off = off; }
E void op2mtl_set_bytes(op2mtl_device *d, unsigned st, unsigned i, const void *p, size_t n)
{
	(void)d, (void)i;
	if (st == 1 && open_)
		memcpy(open_->c, p, n < 16 ? n : 16);
}
E void op2mtl_set_texture(op2mtl_device *d, unsigned s, unsigned i, op2mtl_texture *t) { (void)d, (void)s, (void)i, (void)t; }
E void op2mtl_set_sampler(op2mtl_device *d, unsigned s, unsigned i, op2mtl_sampler *t) { (void)d, (void)s, (void)i, (void)t; }
E bool op2mtl_draw(op2mtl_device *d, uint32_t p, uint32_t a, uint32_t b, uint32_t c) { (void)d, (void)p, (void)a, (void)b, (void)c; open_->draws++; return true; }
E bool op2mtl_draw_indexed(op2mtl_device *d, uint32_t p, uint32_t n, uint32_t t, op2mtl_buffer *b, size_t o, uint32_t i) { (void)d, (void)p, (void)n, (void)t, (void)b, (void)o, (void)i; return true; }
E void op2mtl_pass_end(op2mtl_device *d) { (void)d; pthread_mutex_lock(&L); push(&list, open_); open_ = NULL; pthread_mutex_unlock(&L); }
E uint64_t op2mtl_commit(op2mtl_device *d)
{
	(void)d;
	pthread_mutex_lock(&L);
	struct job *j = calloc(1, sizeof(*j));
	uint64_t f = j->fence = ++seq;
	push(&list, j);
	push(&queued, list);
	list = NULL;
	pthread_cond_broadcast(&C);
	pthread_mutex_unlock(&L);
	return f;
}
E bool op2mtl_wait(op2mtl_device *d, uint64_t f, uint64_t ns)
{
	(void)d, (void)ns;
	if (getenv("MOCK_EARLY"))
		return true;
	pthread_mutex_lock(&L);
	while (done < f)
		pthread_cond_wait(&C, &L);
	pthread_mutex_unlock(&L);
	return true;
}
