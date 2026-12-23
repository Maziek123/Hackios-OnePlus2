#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void
olog(const char *fmt, ...)
{
	static int cfd = -1;
	char line[512];
	if (cfd < 0)
		cfd = open("/dev/console", O_WRONLY | O_NONBLOCK);
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n > 0) {
		if (n > (int)sizeof(line)) n = sizeof(line);
		ssize_t wr = write(cfd >= 0 ? cfd : 2, line, (size_t)n);
		(void)wr;
	}
}

#include "pipe/p_context.h"
#include "pipe/p_defines.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "frontend/api.h"
#include "freedreno/drm/freedreno_drm_public.h"
#include "util/driconf.h"
#include "util/macros.h"
#include "util/xmlconfig.h"
#include "xf86drm.h"

#include "main/context.h"
#include "main/menums.h"
#include "state_tracker/st_context.h"

#include "util/u_math.h"
#include "util/format/u_format.h"
#include "freedreno/drm/freedreno_ringbuffer.h"
#include "freedreno/freedreno_context.h"
#include "freedreno/freedreno_batch.h"
#include "freedreno/freedreno_resource.h"
#include "freedreno/freedreno_screen.h"
#include "freedreno/a4xx/fd4_format.h"
#include "adreno/a4xx.xml.h"

#include "op2gles.h"

extern void glsl_type_singleton_init_or_ref(void);

#define OP2GL_CACHE_DIR "/private/var/mobile/Library/Caches/op2gles"

struct op2_drawable {
	struct pipe_frontend_drawable base;
	struct st_visual visual;
	unsigned width, height;
	struct pipe_resource *textures[ST_ATTACHMENT_COUNT];
};

struct op2_gl {
	struct st_context *st;
	struct op2_drawable draw;
	int api;
};

/* fd4's sysmem prep emits colour only (no GMEM on MSM8994); borrow op2mtl's proven depth/stencil
 * register setup per pipe context and chain fd4's own prep/fini. */
#define OP2_MAX_DEPTH_HOOKS 32
struct op2_depth_hook {
	struct fd_context *ctx;
	void (*prev_prep)(struct fd_batch *);
	void (*prev_fini)(struct fd_batch *);
};
static struct op2_depth_hook g_dhooks[OP2_MAX_DEPTH_HOOKS];
static pthread_mutex_t g_dhooks_lock = PTHREAD_MUTEX_INITIALIZER;

static bool
zs_plane_ok(struct fd_resource *rsc, unsigned level, unsigned layer)
{
	uint32_t off = fd_resource_offset(rsc, level, layer);
	return !(off & 4095) && off + (uint64_t)fd_resource_pitch(rsc, level) *
	    ALIGN(u_minify(rsc->b.b.height0, level), 32) <= fd_bo_size(rsc->bo);
}

static bool
zs_surface_ok(struct pipe_surface *s)
{
	struct fd_resource *rsc = fd_resource(s->texture);
	return zs_plane_ok(rsc, s->u.tex.level, s->u.tex.first_layer) &&
	    (!rsc->stencil || zs_plane_ok(rsc->stencil, s->u.tex.level, s->u.tex.first_layer));
}

static void
depth_registers(struct fd_ringbuffer *ring, struct pipe_surface *zs)
{
	struct fd_resource *rsc = zs ? fd_resource(zs->texture) : NULL;
	enum a4xx_depth_format f = zs ? fd4_pipe2depth(zs->format) : DEPTH4_NONE;
	OUT_PKT0(ring, REG_A4XX_RB_DEPTH_INFO, 3);
	if (rsc) {
		uint32_t pitch = fd_resource_pitch(rsc, zs->u.tex.level);
		OUT_RELOC(ring, rsc->bo, fd_resource_offset(rsc, zs->u.tex.level, zs->u.tex.first_layer),
		    A4XX_RB_DEPTH_INFO_DEPTH_FORMAT(f), 0);
		OUT_RING(ring, A4XX_RB_DEPTH_PITCH(pitch));
		OUT_RING(ring, A4XX_RB_DEPTH_PITCH2(pitch));
	} else {
		OUT_RING(ring, 0);
		OUT_RING(ring, 0);
		OUT_RING(ring, 0);
	}
	OUT_PKT0(ring, REG_A4XX_RB_STENCIL_INFO, 2);
	if (rsc && rsc->stencil) {
		OUT_RELOC(ring, rsc->stencil->bo,
		    fd_resource_offset(rsc->stencil, zs->u.tex.level, zs->u.tex.first_layer),
		    A4XX_RB_STENCIL_INFO_SEPARATE_STENCIL, 0);
		OUT_RING(ring, A4XX_RB_STENCIL_PITCH(fd_resource_pitch(rsc->stencil, zs->u.tex.level)));
	} else {
		OUT_RING(ring, 0);
		OUT_RING(ring, 0);
	}
	OUT_PKT0(ring, REG_A4XX_GRAS_DEPTH_CONTROL, 1);
	OUT_RING(ring, A4XX_GRAS_DEPTH_CONTROL_FORMAT(f));
}

static struct op2_depth_hook *
dhook_find(struct fd_context *ctx)
{
	for (unsigned i = 0; i < OP2_MAX_DEPTH_HOOKS; i++) {
		if (g_dhooks[i].ctx == ctx)
			return &g_dhooks[i];
	}
	return NULL;
}

static void
op2_depth_sysmem_prep(struct fd_batch *batch)
{
	pthread_mutex_lock(&g_dhooks_lock);
	struct op2_depth_hook *h = dhook_find(batch->ctx);
	void (*prev)(struct fd_batch *) = h ? h->prev_prep : NULL;
	pthread_mutex_unlock(&g_dhooks_lock);
	if (prev)
		prev(batch);
	struct pipe_surface *zs = batch->nondraw ? NULL : batch->framebuffer.zsbuf;
	if (!zs)
		return;
	bool ok = zs_surface_ok(zs);
	if (!ok)
		olog("op2gles: depth surface fmt %#x failed zs_plane_ok (not bound)\n", zs->format);
	depth_registers(batch->gmem, ok ? zs : NULL);
}

static void
op2_depth_sysmem_fini(struct fd_batch *batch)
{
	pthread_mutex_lock(&g_dhooks_lock);
	struct op2_depth_hook *h = dhook_find(batch->ctx);
	void (*prev)(struct fd_batch *) = h ? h->prev_fini : NULL;
	pthread_mutex_unlock(&g_dhooks_lock);
	if (prev)
		prev(batch);
	if (batch->nondraw || !batch->framebuffer.zsbuf)
		return;
	if (!prev) {
		fd_event_write(batch, batch->gmem, HLSQ_FLUSH);
		fd_event_write(batch, batch->gmem, CACHE_FLUSH);
		fd_wfi(batch, batch->gmem);
	}
	depth_registers(batch->gmem, NULL);
}

static void
install_depth_hook(struct pipe_context *pipe)
{
	struct fd_context *ctx = fd_context(pipe);
	if (!ctx || !is_a4xx(ctx->screen) || ctx->emit_sysmem_prep == op2_depth_sysmem_prep)
		return;
	pthread_mutex_lock(&g_dhooks_lock);
	unsigned slot = OP2_MAX_DEPTH_HOOKS;
	for (unsigned i = 0; i < OP2_MAX_DEPTH_HOOKS; i++) {
		if (g_dhooks[i].ctx == ctx) { slot = i; break; }
		if (!g_dhooks[i].ctx && slot == OP2_MAX_DEPTH_HOOKS) slot = i;
	}
	if (slot < OP2_MAX_DEPTH_HOOKS) {
		g_dhooks[slot].ctx = ctx;
		g_dhooks[slot].prev_prep = ctx->emit_sysmem_prep;
		g_dhooks[slot].prev_fini = ctx->emit_sysmem_fini;
		ctx->emit_sysmem_prep = op2_depth_sysmem_prep;
		ctx->emit_sysmem_fini = op2_depth_sysmem_fini;
	}
	pthread_mutex_unlock(&g_dhooks_lock);
}

static void
remove_depth_hook(struct pipe_context *pipe)
{
	struct fd_context *ctx = fd_context(pipe);
	pthread_mutex_lock(&g_dhooks_lock);
	struct op2_depth_hook *h = dhook_find(ctx);
	if (h) {
		if (ctx->emit_sysmem_prep == op2_depth_sysmem_prep)
			ctx->emit_sysmem_prep = h->prev_prep;
		if (ctx->emit_sysmem_fini == op2_depth_sysmem_fini)
			ctx->emit_sysmem_fini = h->prev_fini;
		memset(h, 0, sizeof(*h));
	}
	pthread_mutex_unlock(&g_dhooks_lock);
}

static struct pipe_screen *g_screen;
static struct pipe_frontend_screen g_fscreen;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static atomic_uint g_fb_id = 1;

static int
op2_st_get_param(struct pipe_frontend_screen *fscreen, enum st_manager_param param)
{
	(void)fscreen;
	(void)param;
	return 0;
}

static bool
op2_st_flush_front(struct st_context *st, struct pipe_frontend_drawable *drawable,
    enum st_attachment_type statt)
{
	(void)st;
	(void)drawable;
	(void)statt;
	return false;
}

static bool
op2_st_validate(struct st_context *st, struct pipe_frontend_drawable *drawable,
    const enum st_attachment_type *statts, unsigned count, struct pipe_resource **out,
    struct pipe_resource **resolve)
{
	struct op2_drawable *d = (struct op2_drawable *)drawable;
	struct pipe_screen *screen = drawable->fscreen->screen;

	(void)st;
	(void)resolve;
	for (unsigned i = 0; i < count; i++) {
		enum pipe_format format = PIPE_FORMAT_R8G8B8A8_UNORM;
		unsigned bind = PIPE_BIND_RENDER_TARGET;
		struct pipe_resource templ;

		if (statts[i] == ST_ATTACHMENT_DEPTH_STENCIL) {
			format = PIPE_FORMAT_Z24_UNORM_S8_UINT;
			bind = PIPE_BIND_DEPTH_STENCIL;
		} else if (statts[i] != ST_ATTACHMENT_FRONT_LEFT) {
			pipe_resource_reference(&out[i], NULL);
			continue;
		}
		memset(&templ, 0, sizeof(templ));
		templ.target = PIPE_TEXTURE_2D;
		templ.format = format;
		templ.last_level = 0;
		templ.width0 = d->width;
		templ.height0 = d->height;
		templ.depth0 = 1;
		templ.array_size = 1;
		templ.usage = PIPE_USAGE_DEFAULT;
		templ.bind = bind;

		pipe_resource_reference(&out[i], NULL);
		out[i] = screen->resource_create(screen, &templ);
		d->textures[statts[i]] = out[i];
		if (!out[i]) {
			olog("op2gles: validate resource create failed (statt %d)\n", (int)statts[i]);
			return false;
		}
	}
	return true;
}

static void
op2_init_screen(void)
{
	setenv("FD_MESA_DEBUG", "sysmem", 0);
	mkdir(OP2GL_CACHE_DIR, 0777);
	chmod(OP2GL_CACHE_DIR, 0777);
	if (!getenv("MESA_SHADER_CACHE_DIR")) {
		setenv("MESA_SHADER_CACHE_DIR", OP2GL_CACHE_DIR, 1);
	}

	glsl_type_singleton_init_or_ref();

	int fd = drmOpenWithType("msm", NULL, DRM_NODE_RENDER);
	if (fd < 0) {
		olog("op2gles: drmOpenWithType(msm) failed: %d\n", fd);
		return;
	}
	static const driOptionDescription freedreno_options[] = {
#include "freedreno/driinfo_freedreno.h"
	};
	static driOptionCache info, cache;
	static struct pipe_screen_config config;
	driParseOptionInfo(&info, freedreno_options, ARRAY_SIZE(freedreno_options));
	driParseConfigFiles(&cache, &info, 0, "msm", NULL, NULL, NULL, 0, NULL, 0);
	config.options = &cache;
	config.options_info = &info;

	g_screen = fd_drm_screen_create_renderonly(fd, NULL, &config);
	if (!g_screen) {
		olog("op2gles: fd_drm_screen_create_renderonly failed\n");
		return;
	}
	g_fscreen.screen = g_screen;
	g_fscreen.get_param = op2_st_get_param;
	olog("op2gles: screen %s ready (fd %d)\n", g_screen->get_name(g_screen), fd);
}

void *
op2gl_create(int api, void *shared_st)
{
	pthread_once(&g_once, op2_init_screen);
	if (!g_screen) {
		olog("op2gles: create(%d) with no screen\n", api);
		return NULL;
	}

	struct st_context_attribs attribs;
	enum st_context_error st_error = ST_CONTEXT_SUCCESS;
	memset(&attribs, 0, sizeof(attribs));
	attribs.profile = api == 1 ? API_OPENGLES : API_OPENGLES2;
	attribs.major = api == 3 ? 3 : (api == 2 ? 2 : 1);
	attribs.minor = api == 1 ? 1 : 0;
	attribs.visual.buffer_mask = ST_ATTACHMENT_FRONT_LEFT_MASK | ST_ATTACHMENT_DEPTH_STENCIL_MASK;
	attribs.visual.color_format = PIPE_FORMAT_R8G8B8A8_UNORM;
	attribs.visual.depth_stencil_format = PIPE_FORMAT_Z24_UNORM_S8_UINT;
	attribs.visual.samples = 1;

	struct st_context *st = st_api_create_context(&g_fscreen, &attribs, &st_error,
	    (struct st_context *)shared_st);
	if (!st) {
		olog("op2gles: st_api_create_context api=%d failed (err %d)\n", api, (int)st_error);
		return NULL;
	}

	struct op2_gl *g = calloc(1, sizeof(*g));
	if (!g) {
		st_destroy_context(st);
		return NULL;
	}
	g->st = st;
	g->api = api;
	if (st->pipe)
		install_depth_hook(st->pipe);
	struct op2_drawable *d = &g->draw;
	d->width = 64;
	d->height = 64;
	d->visual = attribs.visual;
	d->base.stamp = 1;
	d->base.ID = atomic_fetch_add(&g_fb_id, 1);
	d->base.fscreen = &g_fscreen;
	d->base.visual = &d->visual;
	d->base.flush_front = op2_st_flush_front;
	d->base.validate = op2_st_validate;

	olog("op2gles: created ES context api=%d (shared=%d)\n", api, shared_st != NULL);
	return g;
}

int
op2gl_make_current(void *handle)
{
	if (!handle) {
		st_api_make_current(NULL, NULL, NULL);
		return 1;
	}
	struct op2_gl *g = handle;
	return st_api_make_current(g->st, &g->draw.base, &g->draw.base) ? 1 : 0;
}

void
op2gl_destroy(void *handle)
{
	if (!handle)
		return;
	struct op2_gl *g = handle;
	if (st_api_get_current() == g->st)
		st_api_make_current(NULL, NULL, NULL);
	if (g->st->pipe)
		remove_depth_hook(g->st->pipe);
	st_api_destroy_drawable(&g->draw.base);
	st_destroy_context(g->st);
	free(g);
}

void *
op2gl_st_context(void *handle)
{
	struct op2_gl *g = handle;
	return g ? (void *)g->st : NULL;
}
