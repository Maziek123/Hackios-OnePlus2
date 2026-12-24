/*
 * op2mtl: Metal's work for CoreAnimation, on the Adreno 430, through Mesa's fd4 Gallium driver (see op2mtl.h).
 *
 * Grown out of air_run.c (the hakios AIR front end's draw harness, MIT, with this project's patches): the
 * screen is opened the same way, shaders go AIR -> NIR -> ir3 the same way (finalize_for_gallium is that
 * file's, minus its softpipe branches), and the draw state is what air_run proved on the phone pixel for pixel
 * (G3/G4: sysmem, Metal's negative viewport y, premultiplied blending, framebuffer fetch, BGRA8 targets).
 * What is new here: CA's own VERTEX function fed from vertex buffers through the pipeline's vertex descriptor,
 * index buffers, IOSurface render targets, and state that lives across calls instead of in one main().
 */
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nir.h"
#include "nir_builder.h"
#include "nir_air.h"
#include "air_module.h"
#include "pipe/p_context.h"
#include "pipe/p_defines.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "frontend/winsys_handle.h"
#include "freedreno/drm/freedreno_drm_public.h"
#include "util/driconf.h"
#include "util/xmlconfig.h"
#include "util/format/u_format.h"
#include "util/half_float.h"
#include "util/u_inlines.h"
#include "util/u_upload_mgr.h"
#include "freedreno/freedreno_resource.h"  /* op2mtl_texture_from_iosurface_plane: the real row length */
#include "freedreno/freedreno_context.h"   /* op2_fd_stat, op2_fd_barrier_draws (fd4-texture-barrier.patch) */
#include "freedreno/freedreno_batch.h"     /* depth_sysmem_prep: the depth buffer's registers */
#include "freedreno/freedreno_fence.h"     /* op2mtl_commit: the merged jobs go to the kernel (fd-submit-merge.patch) */
extern int op2_fd_no_merge;
extern unsigned op2_fd_merge_draws;
#include "freedreno/freedreno_resource.h"
#include "freedreno/a4xx/fd4_format.h"
#include "freedreno/ir3/ir3_gallium.h"   /* ir3_get_shader: what ir3 made of a fragment function (fb_read) */
#include "util/u_sampler.h"
#include "util/u_gen_mipmap.h"
#include "util/u_memory.h"
#include "util/ralloc.h"
#include <xf86drm.h>
#include <dlfcn.h>
#include <mach-o/loader.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>

#define OP2MTL_CACHE_ROOT "/private/var/mobile/Library/Caches/op2mtl"   /* /var/tmp kept none (round fable-36) */
#include <time.h>
#include <unistd.h>
#include "compiler/nir/nir_serialize.h"
#include "util/blob.h"
#include "util/mesa-sha1.h"

#include "op2mtl.h"
#if __has_include("freedreno/ir3/op2_cache_id.h")
#include "freedreno/ir3/op2_cache_id.h"   /* tools/mesa-cache-id.sh */
#endif

/* -- errors and logging ------------------------------------------------------------------------------- */

static __thread char g_error[256];
static void (*g_log)(const char *line);

OP2MTL_API unsigned op2mtl_version(void) { return OP2MTL_VERSION; }
OP2MTL_API const char *op2mtl_last_error(void) { return g_error; }
OP2MTL_API void op2mtl_set_log(void (*fn)(const char *line)) { g_log = fn; }

static void
say(const char *fmt, ...)
{
   char line[256];
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(line, sizeof line, fmt, ap);
   va_end(ap);
   if (g_log)
      g_log(line);
   else
      fprintf(stderr, "op2mtl: %s\n", line);
}

/* set the error, say it once, return NULL/false */
static void *
fail(const char *fmt, ...)
{
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(g_error, sizeof g_error, fmt, ap);
   va_end(ap);
   say("%s", g_error);
   return NULL;
}

/* -- Metal's numbers -> Gallium's --------------------------------------------------------------------- */

static bool zs_packed;   /* OP2MTL_DEPTH=2: Depth32Float_Stencil8 is stored as Z24S8 (the A/B, depth_init) */

static enum pipe_format
pixel_format(uint32_t f)
{
   switch (f) {
   /* 2026-12-14: depth and stencil (SpriteKit and SceneKit ask for 260). fd4 renders to Z16, Z24S8, Z32F and Z32F_S8
    * (fd4_pipe2depth; the last one keeps its stencil in a resource of its own). It has no stencil-only buffer:
    * Stencil8 is a Z24S8 whose depth nobody reads. 261 and 262 are views that read the stencil. */
   case 250: return PIPE_FORMAT_Z16_UNORM;
   case 252: return PIPE_FORMAT_Z32_FLOAT;
   case 253: return PIPE_FORMAT_Z24_UNORM_S8_UINT;
   case 255: return PIPE_FORMAT_Z24_UNORM_S8_UINT;
   case 260: return zs_packed ? PIPE_FORMAT_Z24_UNORM_S8_UINT : PIPE_FORMAT_Z32_FLOAT_S8X24_UINT;
   case 261: return zs_packed ? PIPE_FORMAT_X24S8_UINT : PIPE_FORMAT_X32_S8X24_UINT;
   case 262: return PIPE_FORMAT_X24S8_UINT;
   case 1:   return PIPE_FORMAT_A8_UNORM;
   case 10:  return PIPE_FORMAT_R8_UNORM;
   /* 2026-12-09: the integer, signed and packed formats (SystemCheck metal.store.uint, metal.packed32); the
    * values are MTLPixelFormat's (Metal headers, iOS 15.5 SDK). fd4 refuses what it cannot sample at creation. */
   case 11:  return PIPE_FORMAT_R8_SRGB;
   case 12:  return PIPE_FORMAT_R8_SNORM;
   case 13:  return PIPE_FORMAT_R8_UINT;
   case 14:  return PIPE_FORMAT_R8_SINT;
   case 20:  return PIPE_FORMAT_R16_UNORM;
   case 22:  return PIPE_FORMAT_R16_SNORM;
   case 23:  return PIPE_FORMAT_R16_UINT;
   case 24:  return PIPE_FORMAT_R16_SINT;
   case 32:  return PIPE_FORMAT_R8G8_SNORM;
   case 33:  return PIPE_FORMAT_R8G8_UINT;
   case 34:  return PIPE_FORMAT_R8G8_SINT;
   case 53:  return PIPE_FORMAT_R32_UINT;
   case 54:  return PIPE_FORMAT_R32_SINT;
   case 60:  return PIPE_FORMAT_R16G16_UNORM;
   case 62:  return PIPE_FORMAT_R16G16_SNORM;
   case 63:  return PIPE_FORMAT_R16G16_UINT;
   case 64:  return PIPE_FORMAT_R16G16_SINT;
   case 72:  return PIPE_FORMAT_R8G8B8A8_SNORM;
   case 73:  return PIPE_FORMAT_R8G8B8A8_UINT;
   case 74:  return PIPE_FORMAT_R8G8B8A8_SINT;
   case 91:  return PIPE_FORMAT_R10G10B10A2_UINT;
   case 92:  return PIPE_FORMAT_R11G11B10_FLOAT;
   case 93:  return PIPE_FORMAT_R9G9B9E5_FLOAT;
   case 94:  return PIPE_FORMAT_B10G10R10A2_UNORM;
   case 103: return PIPE_FORMAT_R32G32_UINT;
   case 104: return PIPE_FORMAT_R32G32_SINT;
   case 105: return PIPE_FORMAT_R32G32_FLOAT;
   case 110: return PIPE_FORMAT_R16G16B16A16_UNORM;
   case 112: return PIPE_FORMAT_R16G16B16A16_SNORM;
   case 113: return PIPE_FORMAT_R16G16B16A16_UINT;
   case 114: return PIPE_FORMAT_R16G16B16A16_SINT;
   case 123: return PIPE_FORMAT_R32G32B32A32_UINT;
   case 124: return PIPE_FORMAT_R32G32B32A32_SINT;
   case 25:  return PIPE_FORMAT_R16_FLOAT;
   case 30:  return PIPE_FORMAT_R8G8_UNORM;
   case 55:  return PIPE_FORMAT_R32_FLOAT;
   case 65:  return PIPE_FORMAT_R16G16_FLOAT;
   case 70:  return PIPE_FORMAT_R8G8B8A8_UNORM;
   case 71:  return PIPE_FORMAT_R8G8B8A8_SRGB;
   case 80:  return PIPE_FORMAT_B8G8R8A8_UNORM;
   case 81:  return PIPE_FORMAT_B8G8R8A8_SRGB;
   case 40:  return PIPE_FORMAT_B5G6R5_UNORM;     /* B5G6R5Unorm: fd4 supports it (fd4_format.c) */
   case 43:  return PIPE_FORMAT_B5G5R5A1_UNORM;   /* BGR5A1Unorm */
   /* iOS 15 asks for the extended-range (XR) formats: 552/553 BGRA10_XR(_sRGB), 554/555 BGR10_XR(_sRGB), 550/551
    * private XR variants. The A430 has no XR; 8-bit BGRA storage keeps the standard range (first step). */
   case 550: case 552: case 554: return PIPE_FORMAT_B8G8R8A8_UNORM;
   case 551: case 553: case 555: return PIPE_FORMAT_B8G8R8A8_SRGB;
   case 90:  return PIPE_FORMAT_R10G10B10A2_UNORM;
   case 115: return PIPE_FORMAT_R16G16B16A16_FLOAT;
   case 125: return PIPE_FORMAT_R32G32B32A32_FLOAT;
   /* ASTC (the iOS 12.4 SDK's MTLPixelFormat values; fd4 samples all of them): CA's wallpaper is 4x4 LDR */
   /* ETC2 and EAC (2026-12-17): fd4 samples them too (fd4_format.c); GLES-era games ship these */
   case 170: return PIPE_FORMAT_ETC2_R11_UNORM;
   case 172: return PIPE_FORMAT_ETC2_R11_SNORM;
   case 174: return PIPE_FORMAT_ETC2_RG11_UNORM;
   case 176: return PIPE_FORMAT_ETC2_RG11_SNORM;
   case 178: return PIPE_FORMAT_ETC2_RGBA8;
   case 179: return PIPE_FORMAT_ETC2_SRGBA8;
   case 180: return PIPE_FORMAT_ETC2_RGB8;
   case 181: return PIPE_FORMAT_ETC2_SRGB8;
   case 182: return PIPE_FORMAT_ETC2_RGB8A1;
   case 183: return PIPE_FORMAT_ETC2_SRGB8A1;
   case 204: return PIPE_FORMAT_ASTC_4x4;
   case 205: return PIPE_FORMAT_ASTC_5x4;
   case 206: return PIPE_FORMAT_ASTC_5x5;
   case 207: return PIPE_FORMAT_ASTC_6x5;
   case 208: return PIPE_FORMAT_ASTC_6x6;
   case 210: return PIPE_FORMAT_ASTC_8x5;
   case 211: return PIPE_FORMAT_ASTC_8x6;
   case 212: return PIPE_FORMAT_ASTC_8x8;
   case 213: return PIPE_FORMAT_ASTC_10x5;
   case 214: return PIPE_FORMAT_ASTC_10x6;
   case 215: return PIPE_FORMAT_ASTC_10x8;
   case 216: return PIPE_FORMAT_ASTC_10x10;
   case 217: return PIPE_FORMAT_ASTC_12x10;
   case 218: return PIPE_FORMAT_ASTC_12x12;
   case 186: return PIPE_FORMAT_ASTC_4x4_SRGB;
   case 187: return PIPE_FORMAT_ASTC_5x4_SRGB;
   case 188: return PIPE_FORMAT_ASTC_5x5_SRGB;
   case 189: return PIPE_FORMAT_ASTC_6x5_SRGB;
   case 190: return PIPE_FORMAT_ASTC_6x6_SRGB;
   case 192: return PIPE_FORMAT_ASTC_8x5_SRGB;
   case 193: return PIPE_FORMAT_ASTC_8x6_SRGB;
   case 194: return PIPE_FORMAT_ASTC_8x8_SRGB;
   case 195: return PIPE_FORMAT_ASTC_10x5_SRGB;
   case 196: return PIPE_FORMAT_ASTC_10x6_SRGB;
   case 197: return PIPE_FORMAT_ASTC_10x8_SRGB;
   case 198: return PIPE_FORMAT_ASTC_10x10_SRGB;
   case 199: return PIPE_FORMAT_ASTC_12x10_SRGB;
   case 200: return PIPE_FORMAT_ASTC_12x12_SRGB;
   default:  return PIPE_FORMAT_NONE;
   }
}

static enum pipe_format
vertex_format(uint32_t f)
{
   switch (f) {
   case 1:  return PIPE_FORMAT_R8G8_UINT;
   case 2:  return PIPE_FORMAT_R8G8B8_UINT;
   case 3:  return PIPE_FORMAT_R8G8B8A8_UINT;
   case 7:  return PIPE_FORMAT_R8G8_UNORM;
   case 8:  return PIPE_FORMAT_R8G8B8_UNORM;
   case 9:  return PIPE_FORMAT_R8G8B8A8_UNORM;
   case 13: return PIPE_FORMAT_R16G16_UINT;
   case 14: return PIPE_FORMAT_R16G16B16_UINT;
   case 15: return PIPE_FORMAT_R16G16B16A16_UINT;
   case 19: return PIPE_FORMAT_R16G16_UNORM;
   case 20: return PIPE_FORMAT_R16G16B16_UNORM;
   case 21: return PIPE_FORMAT_R16G16B16A16_UNORM;
   case 25: return PIPE_FORMAT_R16G16_FLOAT;
   case 26: return PIPE_FORMAT_R16G16B16_FLOAT;
   case 27: return PIPE_FORMAT_R16G16B16A16_FLOAT;
   case 28: return PIPE_FORMAT_R32_FLOAT;
   case 29: return PIPE_FORMAT_R32G32_FLOAT;
   case 30: return PIPE_FORMAT_R32G32B32_FLOAT;
   case 31: return PIPE_FORMAT_R32G32B32A32_FLOAT;
   case 36: return PIPE_FORMAT_R32_UINT;
   case 37: return PIPE_FORMAT_R32G32_UINT;
   case 38: return PIPE_FORMAT_R32G32B32_UINT;
   case 39: return PIPE_FORMAT_R32G32B32A32_UINT;
   case 42: return PIPE_FORMAT_B8G8R8A8_UNORM;   /* UChar4Normalized_BGRA */
   case 45: return PIPE_FORMAT_R8_UINT;
   case 47: return PIPE_FORMAT_R8_UNORM;
   /* 51 is UShortNormalized and Half is 53 (iOS 12.4 SDK; 51 used to be mapped to a half: FABLE-REVIEW A7) */
   case 4:  return PIPE_FORMAT_R8G8_SINT;
   case 5:  return PIPE_FORMAT_R8G8B8_SINT;
   case 6:  return PIPE_FORMAT_R8G8B8A8_SINT;
   case 10: return PIPE_FORMAT_R8G8_SNORM;
   case 11: return PIPE_FORMAT_R8G8B8_SNORM;
   case 12: return PIPE_FORMAT_R8G8B8A8_SNORM;
   case 16: return PIPE_FORMAT_R16G16_SINT;
   case 17: return PIPE_FORMAT_R16G16B16_SINT;
   case 18: return PIPE_FORMAT_R16G16B16A16_SINT;
   case 22: return PIPE_FORMAT_R16G16_SNORM;
   case 23: return PIPE_FORMAT_R16G16B16_SNORM;
   case 24: return PIPE_FORMAT_R16G16B16A16_SNORM;
   case 32: return PIPE_FORMAT_R32_SINT;
   case 33: return PIPE_FORMAT_R32G32_SINT;
   case 34: return PIPE_FORMAT_R32G32B32_SINT;
   case 35: return PIPE_FORMAT_R32G32B32A32_SINT;
   case 46: return PIPE_FORMAT_R8_SINT;
   case 48: return PIPE_FORMAT_R8_SNORM;
   case 49: return PIPE_FORMAT_R16_UINT;
   case 50: return PIPE_FORMAT_R16_SINT;
   case 51: return PIPE_FORMAT_R16_UNORM;
   case 52: return PIPE_FORMAT_R16_SNORM;
   case 53: return PIPE_FORMAT_R16_FLOAT;
   default: return PIPE_FORMAT_NONE;
   }
}

static bool
blend_factor(uint32_t f, unsigned *out)
{
   static const unsigned map[] = {
      [0] = PIPE_BLENDFACTOR_ZERO, [1] = PIPE_BLENDFACTOR_ONE,
      [2] = PIPE_BLENDFACTOR_SRC_COLOR, [3] = PIPE_BLENDFACTOR_INV_SRC_COLOR,
      [4] = PIPE_BLENDFACTOR_SRC_ALPHA, [5] = PIPE_BLENDFACTOR_INV_SRC_ALPHA,
      [6] = PIPE_BLENDFACTOR_DST_COLOR, [7] = PIPE_BLENDFACTOR_INV_DST_COLOR,
      [8] = PIPE_BLENDFACTOR_DST_ALPHA, [9] = PIPE_BLENDFACTOR_INV_DST_ALPHA,
      [10] = PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE,
      [11] = PIPE_BLENDFACTOR_CONST_COLOR, [12] = PIPE_BLENDFACTOR_INV_CONST_COLOR,
      [13] = PIPE_BLENDFACTOR_CONST_ALPHA, [14] = PIPE_BLENDFACTOR_INV_CONST_ALPHA,
   };
   if (f >= ARRAY_SIZE(map))
      return false;
   *out = map[f];
   return true;
}

static bool
blend_op(uint32_t o, unsigned *out)
{
   static const unsigned map[] = { PIPE_BLEND_ADD, PIPE_BLEND_SUBTRACT, PIPE_BLEND_REVERSE_SUBTRACT,
                                   PIPE_BLEND_MIN, PIPE_BLEND_MAX };
   if (o >= ARRAY_SIZE(map))
      return false;
   *out = map[o];
   return true;
}

static unsigned
write_mask(uint32_t m)   /* Metal: R=8 G=4 B=2 A=1; Gallium: R=1 G=2 B=4 A=8 */
{
   return ((m & 8) ? PIPE_MASK_R : 0) | ((m & 4) ? PIPE_MASK_G : 0) |
          ((m & 2) ? PIPE_MASK_B : 0) | ((m & 1) ? PIPE_MASK_A : 0);
}

static unsigned
wrap_mode(uint32_t a)
{
   static const unsigned map[] = {
      [0] = PIPE_TEX_WRAP_CLAMP_TO_EDGE, [1] = PIPE_TEX_WRAP_MIRROR_CLAMP_TO_EDGE,
      [2] = PIPE_TEX_WRAP_REPEAT, [3] = PIPE_TEX_WRAP_MIRROR_REPEAT,
      [4] = PIPE_TEX_WRAP_CLAMP_TO_BORDER, [5] = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
   };
   return a < ARRAY_SIZE(map) ? map[a] : PIPE_TEX_WRAP_CLAMP_TO_EDGE;
}

static bool
primitive(uint32_t p, enum mesa_prim *out)
{
   static const enum mesa_prim map[] = { MESA_PRIM_POINTS, MESA_PRIM_LINES, MESA_PRIM_LINE_STRIP,
                                         MESA_PRIM_TRIANGLES, MESA_PRIM_TRIANGLE_STRIP };
   if (p >= ARRAY_SIZE(map))
      return false;
   *out = map[p];
   return true;
}

/* -- objects ------------------------------------------------------------------------------------------ */

#define STAGES 3   /* 0 vertex, 1 fragment, 2 compute (OP2MTL_STAGE_COMPUTE: bindings only, no pipeline stage) */
#define RSTAGES 2  /* the render stages */
#define MAX_TEX 16
#define MAX_FENCES 64

struct fc_list { bool known; unsigned n; struct air_constant_value *v; };

struct op2mtl_library {
   op2mtl_device *dev;
   void *mem;
   void *data;
   size_t size;
   struct air_metallib lib;
   struct fc_list *fc;                /* per function of lib: the constants it declares (fc_declared) */
};

struct op2mtl_buffer {
   op2mtl_device *dev;
   struct pipe_resource *res;
   struct pipe_transfer *xfer;
   void *map;
   size_t size;
};

struct op2mtl_texture {
   op2mtl_device *dev;
   struct pipe_resource *res;
   struct pipe_sampler_view *view;
   struct pipe_surface *surf;
   uint32_t w, h;
   uint32_t base;                     /* a view's first level of res (op2mtl_texture_view); 0 for a texture */
   uint32_t layer, layers;            /* first layer of res (cube face / array slice) and how many it shows */
   bool zs_layout;                    /* Stencil8, Depth32Float_Stencil8: its bytes are not laid out as Metal's */
   struct pipe_sampler_view *array_view; /* a cube's six faces as a 2D array, for a kernel's read() (made at need) */
};

struct op2mtl_sampler {
   op2mtl_device *dev;
   void *cso;
   struct pipe_sampler_state st;      /* what cso was made from (op2mtl_sampler_lod derives from it) */
   struct op2mtl_sampler *lod[4];     /* the same with a binding's lod range (set...SamplerState:lodMinClamp:...) */
};

struct op2mtl_depth_state {
   op2mtl_device *dev;
   struct pipe_depth_stencil_alpha_state st;
   void *cso[4];                      /* by what the pass has (ZS_DEPTH | ZS_STENCIL), made at the first draw */
};
#define ZS_DEPTH 1
#define ZS_STENCIL 2

#define VB_ZERO (-2)                  /* vb_metal[]: the device's zero buffer, not a Metal buffer */

struct op2mtl_pipeline {
   op2mtl_device *dev;
   void *mem;                         /* the translated shaders' info lives here */
   void *vs, *fs, *blend, *velems;
   unsigned num_vb;                   /* gallium vertex buffer slots */
   int vb_metal[OP2MTL_MAX_BUFFERS];  /* slot -> Metal buffer index */
   uint32_t ubo[STAGES], ssbo[STAGES];        /* Metal buffer indices read as constant / device buffers */
   uint32_t vs_pulled;                /* vertex `device` buffers read as constant buffers (vs_ssbo_to_ubo): whole size */
   uint32_t textures[STAGES];
   uint32_t samplers[STAGES];
   void *inline_sampler[STAGES][PIPE_MAX_SAMPLERS];
   unsigned num_color;
   uint8_t clip_mask;                 /* the vertex function's [[clip_distance]] planes (2026-12-18): rasterizer clip_plane_enable */
   /* framebuffer fetch (fb_shadow_update): known at the first draw, when ir3 has compiled the fragment function */
   bool fb_known, fb_read;
   unsigned fb_first, fb_count;       /* the fetch's sampler slots: [fb_first, fb_count), after the function's own */
   int fb_slot[OP2MTL_MAX_COLOR];     /* attachment k's fetch slot, -1 none (fb_count = highest + 1) */
};

struct binding {
   op2mtl_buffer *buf;
   size_t offset;
   struct pipe_resource *bytes;       /* set_bytes' own copy */
   size_t bytes_len;
};

/* One translated function, serialized: the NIR air_to_nir made plus its air_shader_info (see tcache_store). */
struct tcache_entry {
   unsigned char key[20];
   void *data;
   size_t size;
};

struct tcache {
   bool off;                          /* OP2MTL_NOCACHE */
   bool checked;                      /* the round-trip self-test ran (first store of the process) */
   unsigned char salt[20];            /* this dylib's identity: a rebuilt front end never reads old entries */
   struct tcache_entry *e;
   unsigned n, cap;
   unsigned hit_mem, hit_disk, miss, bad, stored, write_said;
   double ms_translate, ms_load;      /* time spent translating on a miss, loading on a hit */
};

static void tcache_init(struct tcache *c);

/* Internal compute kernels for Metal work that must not touch the CPU: YUV conversion, buffer fills and
 * copies, and buffer <-> texture transfers.  They are built directly in NIR on the same device/context as
 * translated kernels, cached for the process lifetime, and dispatched without disturbing app bindings. */
enum {
   OP2_INT_YUV, OP2_INT_FILL, OP2_INT_COPY, OP2_INT_BUF2TEX, OP2_INT_TEX2BUF, OP2_INT_COUNT
};
#define OP2_INT_STAGE_SLOTS 8

struct op2mtl_device {
   pthread_mutex_t lock;
   struct pipe_screen *screen;
   struct pipe_context *pipe;
   const nir_shader_compiler_options *nir_opts[STAGES];   /* [2]: compute */
   void *dsa, *rast[3];               /* rasterizer without / with scissor; [2] OP2MTL_SOLID: no scissor, no z clip */
   bool solid;                        /* OP2MTL_SOLID (metal=163): magenta, full viewport, rast[2] */
   bool solid_rt;                     /* OP2MTL_SOLIDRT (metal=2083): colour 0 only, blend_plain */
   void *blend_plain;                 /* no blending, RGBA written (OP2MTL_SOLIDRT) */
   unsigned big_draws;                /* draws logged into targets >= 1000 wide (draw_log) */
   unsigned passes, draws;            /* counted for jobs_report */
   unsigned big_passes;               /* passes logged by pass_begin (attachment sizes) */
   void *default_sampler;
   struct pipe_resource *zero_vb;     /* 16 zero bytes: attributes the vertex descriptor leaves out read 0 */
   struct pipe_resource *zero_ubo;    /* 4 KB of zeros: a constant buffer the shader reads and CA did not bind */
   uint32_t zero_ubo_said[STAGES];    /* which indices have been reported */
   struct pipe_sampler_view *zero_view;   /* 1x1 transparent black: a texture slot the shader samples, unbound */
   uint32_t zero_view_said[STAGES];
   /* framebuffer fetch: a copy of colour attachment 0 the fragment function reads as a texture */
   struct pipe_resource *fb_shadow;
   struct pipe_sampler_view *fb_shadow_view;
   bool blend_color_set;              /* op2mtl_set_blend_color in this pass */
   bool no_fbfetch;                   /* OP2MTL_NOFBFETCH: the A/B (the fetch slot stays unbound, as before) */
   bool fb_copy;                      /* OP2MTL_FBCOPY: the shadow copy (round fable-16/17: GPU hangs) */
   op2mtl_texture *att0;              /* this pass's colour attachment 0 (the fetch reads it in place) */
   op2mtl_texture *att[OP2MTL_MAX_COLOR]; /* every colour attachment of this pass (fetches of 1.. read them in place) */
   uint64_t fb_draws, fb_pixels;
   unsigned probes;                   /* draw_probe: full-screen draws probed so far */
   uint32_t fb_said;
   struct tcache tcache;              /* translated functions (translate()): memory, then disk */

   bool in_pass;
   bool clear_job;                    /* OP2MTL_CLEARJOB: colour clears as jobs of their own, as before 2026-12-17 */
   unsigned clears_in, clears_own;    /* colour clears inside the pass's job / as jobs of their own */
   struct pipe_framebuffer_state fb;
   op2mtl_pipeline *pipeline;
   struct binding bind[STAGES][OP2MTL_MAX_BUFFERS];
   op2mtl_texture *tex[STAGES][MAX_TEX];
   op2mtl_sampler *smp[STAGES][MAX_TEX];
   struct pipe_viewport_state vp;
   struct pipe_scissor_state scissor;
   bool scissor_on;

   /* depth and stencil (2026-12-14); every field is 0 in a pass without a depth attachment that never sets one */
   bool no_depth;                     /* OP2MTL_DEPTH=0: depth attachments are left out, as before */
   unsigned zs_has;                   /* this pass: ZS_DEPTH | ZS_STENCIL */
   op2mtl_depth_state *depth;
   struct pipe_stencil_ref stencil_ref;
   struct op2mtl_raster raster;
   bool raster_set;                   /* raster is not Metal's default: a state out of rast_cache, not rast[] */
   struct { struct op2mtl_raster key; bool scissor; uint8_t clip; void *cso; } rast_cache[32];
   unsigned rast_next;                /* the entry to replace when all are in use */
   unsigned zs_passes, zs_draws, zs_probes;   /* passes with depth; this pass's draws that test it; depth_probe runs */
   double zs_clear;                   /* this pass's clear depth, -1 when it loads */

   uint64_t fence_seq;
   struct pipe_fence_handle *fences[MAX_FENCES];
   uint64_t fence_ids[MAX_FENCES];

   /* internal GPU-only work (op2mtl_yuv_to_bgra and the blit/buffer kernels) */
   op2mtl_kernel *int_kernel[OP2_INT_COUNT];
   uint8_t int_tried[OP2_INT_COUNT];
   struct { struct pipe_resource *res; struct pipe_transfer *xfer; void *map; size_t size; } stage[OP2_INT_STAGE_SLOTS];
   unsigned stage_next;
   bool stage_used;
};

/* -- device ------------------------------------------------------------------------------------------- */

static int
type_size_vec4(const struct glsl_type *type, bool bindless)
{
   return glsl_count_attribute_slots(type, false);
}

/* air_run's finalize_for_gallium for a screen that is freedreno (its softpipe branches dropped) */
static void
finalize_for_gallium(nir_shader *nir)
{
   NIR_PASS(_, nir, nir_lower_system_values);
   static const nir_lower_compute_system_values_options cs_options = { 0 };
   NIR_PASS(_, nir, nir_lower_compute_system_values, &cs_options);
   /* interpolated-input intrinsics, or every varying is FLAT on ir3 (air_run.c says how that was found) */
   NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out, type_size_vec4,
            nir_lower_io_use_interpolated_input_intrinsics);
}

/*
 * 16-bit varyings cross the vertex -> fragment boundary as 32 bits. CoreAnimation's uber shaders pass their colours
 * as half4 (`generated(6color0Dv4_Dh)`), and ir3 mishandles half-precision VS outputs in the VS->FS link: both
 * Chlorophyll (afb033a: "now matches CoreAnimation's CPU render") and ios-sweet-gpu (0006: diagonal garbage and
 * saturated blocks gone) widen them. After nir_lower_io: a 16-bit store_output to a VARn slot stores f2f32/i2i32 of
 * its value; a 16-bit fragment input load becomes a 32-bit load followed by f2f16/i2i16, so the rest of the shader
 * is untouched. OP2MTL_F16VARY=1 in the environment keeps them 16-bit (the A/B).
 */
static bool
widen_16bit_varyings(nir_shader *s)
{
   bool progress = false;
   nir_foreach_function_impl(impl, s) {
      nir_builder b = nir_builder_create(impl);
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (s->info.stage == MESA_SHADER_VERTEX && in->intrinsic == nir_intrinsic_store_output) {
               if (nir_intrinsic_io_semantics(in).location < VARYING_SLOT_VAR0 || in->src[0].ssa->bit_size != 16)
                  continue;
               nir_alu_type base = nir_alu_type_get_base_type(nir_intrinsic_src_type(in));
               b.cursor = nir_before_instr(instr);
               nir_def *w = base == nir_type_float ? nir_f2f32(&b, in->src[0].ssa) :
                            base == nir_type_int ? nir_i2i32(&b, in->src[0].ssa) : nir_u2u32(&b, in->src[0].ssa);
               nir_src_rewrite(&in->src[0], w);
               nir_intrinsic_set_src_type(in, (nir_alu_type)(base | 32));
               progress = true;
            } else if (s->info.stage == MESA_SHADER_FRAGMENT &&
                       (in->intrinsic == nir_intrinsic_load_interpolated_input ||
                        in->intrinsic == nir_intrinsic_load_input)) {
               if (nir_intrinsic_io_semantics(in).location < VARYING_SLOT_VAR0 || in->def.bit_size != 16)
                  continue;
               nir_alu_type base = nir_alu_type_get_base_type(nir_intrinsic_dest_type(in));
               in->def.bit_size = 32;
               nir_intrinsic_set_dest_type(in, (nir_alu_type)(base | 32));
               b.cursor = nir_after_instr(instr);
               nir_def *n = base == nir_type_float ? nir_f2f16(&b, &in->def) :
                            base == nir_type_int ? nir_i2i16(&b, &in->def) : nir_u2u16(&b, &in->def);
               nir_def_rewrite_uses_after(&in->def, n, n->parent_instr);
               progress = true;
            }
         }
      }
      nir_metadata_preserve(impl, nir_metadata_control_flow);
   }
   return progress;
}

/*
 * [[point_coord]] as a fragment input at VARYING_SLOT_PNTC. The front end emits nir_load_point_coord, which ir3 has no
 * instruction for ("Unhandled intrinsic type: load_point_coord": CoreAnimation's blur downsample shaders, round
 * g5b-7); ir3 makes a PNTC input the hardware's point-sprite coordinate by itself (ir3_point_sprite). Before
 * nir_lower_io.
 */
static bool
lower_point_coord(nir_shader *s)
{
   if (s->info.stage != MESA_SHADER_FRAGMENT)
      return false;
   nir_variable *pntc = NULL;
   bool progress = false;
   nir_foreach_function_impl(impl, s) {
      nir_builder b = nir_builder_create(impl);
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_intrinsic ||
                nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_load_point_coord)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (!pntc) {
               pntc = nir_variable_create(s, nir_var_shader_in, glsl_vec_type(2), "point_coord");
               pntc->data.location = VARYING_SLOT_PNTC;
               pntc->data.driver_location = s->num_inputs++;
               pntc->data.interpolation = INTERP_MODE_SMOOTH;
            }
            b.cursor = nir_before_instr(instr);
            nir_def *v = nir_load_var(&b, pntc);
            /* ir3_point_sprite always gives a PNTC input the "1 - T" replacement (coord_mode = true, GL's lower-left
             * origin, fd4_program.c mask 0b1101); Metal's point coordinate starts at the point's TOP left. Measured
             * (SystemCheck metal.point.coord): top left (0.05, 0.95), bottom left (0.05, 0.05). Flip it back. */
            v = nir_vec2(&b, nir_channel(&b, v, 0), nir_fsub_imm(&b, 1.0f, nir_channel(&b, v, 1)));
            if (in->def.bit_size == 16)
               v = nir_f2f16(&b, v);
            nir_def_replace(&in->def, v);
            progress = true;
         }
      }
      nir_metadata_preserve(impl, nir_metadata_control_flow);
   }
   if (progress)
      s->info.inputs_read |= BITFIELD64_BIT(VARYING_SLOT_PNTC);
   return progress;
}

/*
 * Framebuffer fetch as an ordinary texel fetch (round fable-21). ir3 lowers a fetch to txf_ms_fb and emits OPC_ISAMM,
 * the multisample texel fetch, with descriptors only the A6xx driver provides; on the A430 it read zeros, and CA's
 * programmable-blend variants (hardware blend off, the shader reads the destination) composited every layer onto
 * black: the black boxes round the status bar in the frame captures. Here, after nir_lower_io and before ir3 sees the
 * shader, each read of colour attachment 0 (load_output with io_semantics.fb_fetch_output) becomes
 * txf(texture `slot`, f2i32(frag_coord.xy), lod 0), which ir3 emits as a plain ISAML; bind_for_draw puts the target
 * itself at `slot` after a texture barrier. Reads of other attachments (CA's masks) become zero. Returns whether the
 * shader read the framebuffer at all.
 */
static unsigned
lower_fb_fetch(nir_shader *s, const int slot_of[OP2MTL_MAX_COLOR], bool *any)
{
   bool progress = false;
   unsigned mask = 0;   /* attachments read (2026-12-07: CA iOS 15 composites its memoryless attachment 1 into 0 by
                         * fetching it; reading it as zero left every such layer empty). Attachment k reads
                         * slot_of[k]: fixed_frag_lph_cph declares the attachments as its textures 0-2 (attachment_k,
                         * its no-fetch path), so the fetch reuses those slots and needs none past its 15 textures */
   nir_foreach_function_impl(impl, s) {
      nir_builder b = nir_builder_create(impl);
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic != nir_intrinsic_load_output || !nir_intrinsic_io_semantics(in).fb_fetch_output)
               continue;
            b.cursor = nir_before_instr(instr);
            nir_def *v;
            unsigned loc = nir_intrinsic_io_semantics(in).location;
            unsigned k = loc >= FRAG_RESULT_DATA0 ? loc - FRAG_RESULT_DATA0 : ~0u;
            if (k < OP2MTL_MAX_COLOR && slot_of[k] >= 0 && in->def.num_components <= 4) {
               unsigned slot = (unsigned)slot_of[k];
               mask |= 1u << k;
               nir_def *xy = nir_f2i32(&b, nir_trim_vector(&b, nir_load_frag_coord(&b), 2));
               nir_tex_instr *tex = nir_tex_instr_create(b.shader, 2);
               tex->op = nir_texop_txf;
               tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
               tex->dest_type = nir_type_float32;
               tex->coord_components = 2;
               tex->texture_index = slot;
               tex->sampler_index = slot;
               tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, xy);
               tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(&b, 0));
               nir_def_init(&tex->instr, &tex->def, 4, 32);
               nir_builder_instr_insert(&b, &tex->instr);
               v = nir_trim_vector(&b, &tex->def, in->def.num_components);
               if (in->def.bit_size == 16)
                  v = nir_f2f16(&b, v);
            } else {
               v = nir_imm_zero(&b, in->def.num_components, in->def.bit_size);
            }
            nir_def_replace(&in->def, v);
            progress = true;
         }
      }
      nir_metadata_preserve(impl, nir_metadata_control_flow);
   }
   if (progress) {
      s->info.fs.uses_fbfetch_output = false;
      u_foreach_bit(k, mask) {
         BITSET_SET(s->info.textures_used, slot_of[k]);
         BITSET_SET(s->info.textures_used_by_txf, slot_of[k]);
         s->info.num_textures = MAX2(s->info.num_textures, (unsigned)slot_of[k] + 1);
      }
   }
   *any = progress;
   return mask;
}

/*
 * OP2MTL_SOLID (metal=163, 2026-12-07): every colour-0 output becomes opaque magenta. A bisection switch for
 * backboardd's empty 1080x1920 passes: magenta in the readbacks = the geometry rasterizes and the shader's colour
 * comes out zero; still zero = vertices, viewport, scissor or the write path. After the cache (finalize stage), so
 * cached translations need no new key.
 */
static bool
solid_fragment(nir_shader *s)
{
   static const double magenta[4] = { 1.0, 0.0, 1.0, 1.0 };
   bool progress = false;
   nir_foreach_function_impl(impl, s) {
      nir_builder b = nir_builder_create(impl);
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic != nir_intrinsic_store_output)
               continue;
            unsigned loc = nir_intrinsic_io_semantics(in).location;
            if (loc != FRAG_RESULT_DATA0 && loc != FRAG_RESULT_COLOR)
               continue;
            nir_def *old = in->src[0].ssa;
            unsigned first = nir_intrinsic_component(in);
            b.cursor = nir_before_instr(instr);
            nir_def *c[4];
            for (unsigned i = 0; i < old->num_components; i++)
               c[i] = nir_imm_floatN_t(&b, magenta[MIN2(first + i, 3)], old->bit_size);
            nir_src_rewrite(&in->src[0], nir_vec(&b, c, old->num_components));
            progress = true;
         }
      }
      nir_metadata_preserve(impl, nir_metadata_control_flow);
   }
   return progress;
}

/*
 * OP2MTL_SOLIDPOS (metal=483, 2026-12-07): the vertex function's clip position becomes attribute 0 (CA's pixel
 * position, float4 in buffer 1) mapped straight to NDC for a 1080x1920 target, skipping CA's matrix (vertex
 * constant buffer 2, bound at offset 176 while freedreno asks for 64-byte aligned offsets). With OP2MTL_SOLID:
 * magenta = the matrix read was what threw the triangles away. Returns whether it rewrote the position.
 */
static bool
solid_position(nir_shader *s, unsigned dl, unsigned comps)
{
   bool progress = false;
   nir_foreach_function_impl(impl, s) {
      nir_builder b = nir_builder_create(impl);
      struct nir_io_semantics sem = { 0 };
      bool have_sem = false;
      nir_foreach_block(block, impl)
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic == nir_intrinsic_load_input && nir_intrinsic_base(in) == (int)dl && !have_sem) {
               sem = nir_intrinsic_io_semantics(in);
               have_sem = true;
            }
         }
      if (!have_sem)
         return false;
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic != nir_intrinsic_store_output ||
                nir_intrinsic_io_semantics(in).location != VARYING_SLOT_POS)
               continue;
            nir_def *old = in->src[0].ssa;
            if (old->bit_size != 32 || old->num_components != 4 || nir_intrinsic_component(in) != 0)
               continue;
            b.cursor = nir_before_instr(instr);
            nir_def *x, *y;
            if (getenv("OP2MTL_SOLIDVID")) {
               /* metal=803: corners from the vertex number alone (bit 0 = right, bit 1 = bottom): a quad's
                * 4 indices cover the whole target whatever the vertex buffer holds; only the index fetch counts */
               nir_def *vid = nir_load_vertex_id(&b);
               x = nir_fadd_imm(&b, nir_fmul_imm(&b, nir_u2f32(&b, nir_iand_imm(&b, vid, 1)), 2.0), -1.0);
               y = nir_fadd_imm(&b, nir_fmul_imm(&b, nir_u2f32(&b, nir_ushr_imm(&b, nir_iand_imm(&b, vid, 2), 1)),
                                                 -2.0), 1.0);
            } else {
               nir_def *a = nir_load_input(&b, MIN2(MAX2(comps, 2), 4), 32, nir_imm_int(&b, 0), .base = (int)dl,
                                           .component = 0, .dest_type = nir_type_float32, .io_semantics = sem);
               x = nir_fadd_imm(&b, nir_fmul_imm(&b, nir_channel(&b, a, 0), 2.0 / 1080.0), -1.0);
               y = nir_fadd_imm(&b, nir_fmul_imm(&b, nir_channel(&b, a, 1), -2.0 / 1920.0), 1.0);
            }
            nir_src_rewrite(&in->src[0], nir_vec4(&b, x, y, nir_imm_float(&b, 0.0f), nir_imm_float(&b, 1.0f)));
            progress = true;
         }
      }
      nir_metadata_preserve(impl, nir_metadata_control_flow);
   }
   return progress;
}

/*
 * Scratch memory back into registers (2026-12-07). The AIR front end keeps allocas and private globals in scratch
 * (load/store_scratch); CA iOS 15's fixed_frag_lph_cph keeps its FragmentShaderConfig there (115 bytes, 34 loads,
 * 97 stores under backboardd's constants) and fixed_vert_lph_spc 86 bytes. ir3 turns scratch into private memory,
 * and fd4_draw.c (our G4d patch) refuses every draw whose shader has any: it said so once, on stderr, so every
 * backboardd draw vanished without a trace (clears landed, magenta did not). nir_lower_scratch_to_var turns
 * scratch into a word array; indirect indices become bcsel ladders; vars_to_ssa and folding leave registers.
 * Host check (scratchpad scratchtest): both shaders end with scratch_size 0 and no scratch intrinsics.
 */
/* CACHE-ID-BEGIN */
/* nir_lower_scratch_to_var without its clean-up loop (lower_scratch runs a cheaper one, see there) */
static nir_mem_access_size_align
scratch_word_cb(UNUSED nir_intrinsic_op intrin, UNUSED uint8_t bytes, UNUSED uint8_t bit_size, UNUSED uint32_t align,
                UNUSED uint32_t align_offset, UNUSED bool offset_is_const, UNUSED enum gl_access_qualifier access,
                UNUSED const void *cb_data)
{
   return (nir_mem_access_size_align){ .num_components = 1, .bit_size = 32, .align = 4,
                                       .shift = nir_mem_access_shift_method_scalar };
}

static bool
scratch_word(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   nir_variable *var = data;
   b->cursor = nir_before_instr(&intr->instr);
   if (intr->intrinsic == nir_intrinsic_store_scratch)
      nir_store_array_var(b, var, nir_ushr_imm(b, intr->src[1].ssa, 2), intr->src[0].ssa, 1);
   else if (intr->intrinsic == nir_intrinsic_load_scratch)
      nir_def_rewrite_uses(&intr->def, nir_load_array_var(b, var, nir_ushr_imm(b, intr->src[0].ssa, 2)));
   else
      return false;
   nir_instr_remove(&intr->instr);
   return true;
}

static void
scratch_to_var(nir_shader *s)
{
   unsigned words = DIV_ROUND_UP(s->scratch_size, 4);
   if (!words)
      return;
   nir_lower_mem_access_bit_sizes_options o = { .modes = nir_var_shader_temp | nir_var_function_temp,
                                                .callback = scratch_word_cb };
   NIR_PASS(_, s, nir_lower_mem_access_bit_sizes, &o);
   nir_variable *var = nir_local_variable_create(nir_shader_get_entrypoint(s),
                                                 glsl_array_type(glsl_uint_type(), words, 1), "scratch");
   nir_shader_intrinsics_pass(s, scratch_word, nir_metadata_control_flow, var);
   s->scratch_size = 0;
}

static unsigned
lower_scratch(nir_shader *s)
{
   unsigned before = s->scratch_size;
   if (!before)
      return 0;
   /* zero first (2026-12-08): byte stores become read-modify-writes of 32-bit words, and a word nobody stored is
    * undef; NIR cannot prove extract_u16(iand(undef, 0xffff0000), 0) is 0, so CA's config never folded (9200
    * instructions, 6-8 s per ir3 compile). Uninitialised private memory is undefined in Metal: zero is a legal value.
    * The globals' own initial values are stored after this, by the front end (op2-air-global-init.patch). */
   {
      nir_function_impl *e = nir_shader_get_entrypoint(s);
      nir_builder b = nir_builder_at(nir_before_impl(e));
      for (unsigned off = 0; off + 4 <= ALIGN_POT(before, 4); off += 4)
         nir_store_scratch(&b, nir_imm_int(&b, 0), nir_imm_int(&b, (int)off), .align_mul = 4);
      s->scratch_size = ALIGN_POT(before, 4);
   }
   /* scratch_to_var, then a cheap loop that ends in dead_cf before anything costly (2026-12-08): the stock
    * nir_lower_scratch_to_var cleans up with algebraic/cse rounds but no dead_cf, so each round walks the whole
    * ~9000-instruction uber shader (Mac: 718 ms of the 843; phone: ~5.7 s per pipeline, Setup's watchdog).
    * Once the config is SSA constants, dead_cf drops the switched-off branches. Mac: 202 ms, same NIR. */
   scratch_to_var(s);
   NIR_PASS(_, s, nir_copy_prop);
   NIR_PASS(_, s, nir_opt_constant_folding);
   bool progress;
   do {
      progress = false;
      NIR_PASS(progress, s, nir_lower_vars_to_ssa);
      NIR_PASS(progress, s, nir_opt_constant_folding);
      NIR_PASS(progress, s, nir_copy_prop);
      NIR_PASS(progress, s, nir_opt_dead_cf);
      NIR_PASS(progress, s, nir_opt_dce);
   } while (progress);
   NIR_PASS(_, s, nir_lower_indirect_derefs, nir_var_function_temp, UINT32_MAX);
   do {
      progress = false;
      NIR_PASS(progress, s, nir_lower_vars_to_ssa);
      NIR_PASS(progress, s, nir_opt_constant_folding);
      NIR_PASS(progress, s, nir_opt_algebraic);
      NIR_PASS(progress, s, nir_copy_prop);
      NIR_PASS(progress, s, nir_opt_dead_cf);
      NIR_PASS(progress, s, nir_opt_if, 0);
      NIR_PASS(progress, s, nir_opt_cse);
      NIR_PASS(progress, s, nir_opt_dce);
   } while (progress);
   NIR_PASS(_, s, nir_remove_dead_variables, nir_var_function_temp, NULL);
   return before;
}

/* CACHE-ID-END */

/* whether a shader still touches scratch (fd4 would skip every draw with it) */
static bool
uses_scratch(nir_shader *s)
{
   if (s->scratch_size)
      return true;
   nir_foreach_function_impl(impl, s)
      nir_foreach_block(block, impl)
         nir_foreach_instr(instr, block)
            if (instr->type == nir_instr_type_intrinsic &&
                (nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_load_scratch ||
                 nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_store_scratch))
               return true;
   return false;
}

/* ir3's compile errors (tools/mesa-op2/ir3-context-error-returns.patch), in this library's log */
extern void (*ir3_op2_error_hook)(const char *msg);
static void
ir3_error(const char *msg)
{
   say("ir3: %s", msg);
}

/*
 * The depth buffer in sysmem (2026-12-14). Mesa's fd4 sets RB_DEPTH_INFO and RB_STENCIL_INFO only for tiles, as offsets
 * into GMEM (fd4_emit_tile_prep): upstream never renders depth without GMEM, so fd4_emit_sysmem_prep emits the colour
 * targets and says nothing about depth. We have no GMEM, so a depth test would have used whatever the registers held.
 * These two run round fd4's: before a batch that has a depth buffer, its address and pitch, in the same registers (the
 * colour targets' base registers take either too, and a5xx's depth ones; the A4xx is not documented to: NOT SEEN ON
 * THE PHONE YET, depth_probe tells); after it, a cache flush and the registers back to none. A batch without a depth
 * buffer gets no extra command. Set from here and not as a Mesa patch: only passes with depth depend on it.
 */
static void (*fd4_sysmem_prep)(struct fd_batch *batch);
/* fd4-sysmem-end-flush.patch (2026-12-17): fd4's own end of a sysmem job, its cache flush; depth_sysmem_fini runs it first */
static void (*fd4_sysmem_fini)(struct fd_batch *batch);

/* what the registers can take: a base on a 4 KB page, and whole 32-row blocks inside the buffer (texture_new_layers) */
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
      OUT_RING(ring, 0x00000000);
      OUT_RING(ring, 0x00000000);
      OUT_RING(ring, 0x00000000);
   }
   OUT_PKT0(ring, REG_A4XX_RB_STENCIL_INFO, 2);
   if (rsc && rsc->stencil) {
      OUT_RELOC(ring, rsc->stencil->bo, fd_resource_offset(rsc->stencil, zs->u.tex.level, zs->u.tex.first_layer),
                A4XX_RB_STENCIL_INFO_SEPARATE_STENCIL, 0);
      OUT_RING(ring, A4XX_RB_STENCIL_PITCH(fd_resource_pitch(rsc->stencil, zs->u.tex.level)));
   } else {
      OUT_RING(ring, 0x00000000);
      OUT_RING(ring, 0x00000000);
   }
   OUT_PKT0(ring, REG_A4XX_GRAS_DEPTH_CONTROL, 1);
   OUT_RING(ring, A4XX_GRAS_DEPTH_CONTROL_FORMAT(f));
}

static void
depth_sysmem_prep(struct fd_batch *batch) assert_dt
{
   fd4_sysmem_prep(batch);
   struct pipe_surface *zs = batch->nondraw ? NULL : batch->framebuffer.zsbuf;
   if (!zs)
      return;
   /* pass_begin has checked its own; this is for a depth surface Mesa's blitter made */
   bool ok = zs_surface_ok(zs);
   if (!ok)
      say("depth: a %s surface the GPU cannot address: not bound", util_format_short_name(zs->format));
   depth_registers(batch->gmem, ok ? zs : NULL);
}

static void
depth_sysmem_fini(struct fd_batch *batch) assert_dt
{
   if (fd4_sysmem_fini)
      fd4_sysmem_fini(batch);
   if (batch->nondraw || !batch->framebuffer.zsbuf)
      return;
   /* as fd4_texture_barrier (fd4-texture-barrier.patch); fd4_sysmem_fini has done it (unless OP2MTL_NOENDFLUSH) */
   if (!fd4_sysmem_fini) {
      fd_event_write(batch, batch->gmem, HLSQ_FLUSH);
      fd_event_write(batch, batch->gmem, CACHE_FLUSH);
      fd_wfi(batch, batch->gmem);
   }
   depth_registers(batch->gmem, NULL);
}

/* OP2MTL_DEPTH (boot-arg op2depth=N, OP2Metal.m): 0 no depth, as before; 1 the default; 2 Z24S8 for Z32F_S8 */
static void
depth_init(op2mtl_device *dev) in_dt
{
   const char *v = getenv("OP2MTL_DEPTH");
   int mode = v ? atoi(v) : 1;
   dev->no_depth = mode == 0;
   zs_packed = mode == 2;
   struct fd_context *ctx = fd_context(dev->pipe);
   /* 2026-12-18: fd4 has an emit_sysmem_fini of its own since 17 December (its end flush); depth was switched off for
    * it ("depth: off", metal.depth failing from 17 December 18:46). Ours now runs it first, as depth_sysmem_prep does
    * fd4's prep. A context already hooked (a second depth_init) is not hooked twice. */
   if (!is_a4xx(ctx->screen)) {
      dev->no_depth = true;
   } else if (!dev->no_depth && ctx->emit_sysmem_fini != depth_sysmem_fini) {
      fd4_sysmem_fini = ctx->emit_sysmem_fini;
      fd4_sysmem_prep = ctx->emit_sysmem_prep;
      ctx->emit_sysmem_prep = depth_sysmem_prep;
      ctx->emit_sysmem_fini = depth_sysmem_fini;
   }
   if (dev->no_depth || zs_packed)
      say("depth: %s", dev->no_depth ? "off" : "Depth32Float_Stencil8 stored as Z24S8");
}

OP2MTL_API op2mtl_device *
op2mtl_device_open(void)
{
   ir3_op2_error_hook = ir3_error;
   bool no_fbfetch = getenv("OP2MTL_NOFBFETCH") != NULL;
   /* GMEM is OCMEM on this SoC and the kernel allocates none: sysmem rendering only (G3) */
   setenv("FD_MESA_DEBUG", "sysmem", 0);
   glsl_type_singleton_init_or_ref();

   int fd = drmOpenWithType("msm", NULL, DRM_NODE_RENDER);
   if (fd < 0)
      return fail("device: the msm device (OP2GPU) did not open");
   static const driOptionDescription freedreno_options[] = {
#include "freedreno/driinfo_freedreno.h"
   };
   static driOptionCache info, cache;
   static struct pipe_screen_config config;
   driParseOptionInfo(&info, freedreno_options, ARRAY_SIZE(freedreno_options));
   driParseConfigFiles(&cache, &info, 0, "msm", NULL, NULL, NULL, 0, NULL, 0);
   config.options = &cache;
   config.options_info = &info;

   /*
    * ir3's disk cache (2026-12-08, tools/mesa-op2/ir3-disk-cache-macho.patch, -Dshader-cache=enabled): the finished
    * GPU programs, so a pipeline seen in an earlier boot costs no ir3 compile (cached ones still took ~0.3 s, new
    * ones ~1 s, and backboardd waits for each). One directory per uid: Mesa makes its directories 0700, and the GPU
    * processes run as mobile and as root. Mesa writes entries on its own thread. OP2MTL_NOCACHE: off, with ours.
    */
   if (getenv("OP2MTL_NOCACHE")) {
      setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
   } else if (!getenv("MESA_SHADER_CACHE_DIR")) {
      char dir[128];
      mkdir(OP2MTL_CACHE_ROOT, 0777);
      chmod(OP2MTL_CACHE_ROOT, 0777);
      snprintf(dir, sizeof dir, "%s/mesa-%d", OP2MTL_CACHE_ROOT, (int)getuid());
      setenv("MESA_SHADER_CACHE_DIR", dir, 0);
   }

   op2mtl_device *dev = CALLOC_STRUCT(op2mtl_device);
   pthread_mutex_init(&dev->lock, NULL);
   dev->no_fbfetch = no_fbfetch;
   dev->fb_copy = getenv("OP2MTL_FBCOPY") != NULL;
   /* framebuffer fetch: below this many draws the job goes on after a cache flush, 0 ends it every time as before
    * (boot-arg op2barrier=N, OP2Metal.m). Not "never": a commit waits for the GPU, so the GPU should start early. */
   op2_fd_barrier_draws = getenv("OP2MTL_BARRIER") ? (unsigned)atoi(getenv("OP2MTL_BARRIER")) : 32;
   op2_fd_no_merge = getenv("OP2MTL_NOMERGE") != NULL;
   if (getenv("OP2MTL_MERGE_DRAWS"))
      op2_fd_merge_draws = (unsigned)atoi(getenv("OP2MTL_MERGE_DRAWS"));
   if (op2_fd_no_merge)
      say("jobs: one kernel call each (OP2MTL_NOMERGE)");
   else
      say("jobs: small ones merged; a job of %u draws or more goes at once (0: never)", op2_fd_merge_draws);
   say("framebuffer fetch barrier: inside the job below %u draws", op2_fd_barrier_draws);
   dev->screen = fd_drm_screen_create_renderonly(fd, NULL, &config);
   if (!dev->screen)
      return fail("device: the msm device opened but gave no screen");
   {
      struct disk_cache *dc = dev->screen->get_disk_shader_cache ? dev->screen->get_disk_shader_cache(dev->screen) : NULL;
      say("ir3 cache: %s (%s)", dc ? "on" : "off", getenv("MESA_SHADER_CACHE_DIR") ? getenv("MESA_SHADER_CACHE_DIR") : "-");
   }
   dev->pipe = dev->screen->context_create(dev->screen, NULL, 0);
   if (!dev->pipe)
      return fail("device: %s gave no context", dev->screen->get_name(dev->screen));
   dev->nir_opts[0] = dev->screen->get_compiler_options(dev->screen, PIPE_SHADER_IR_NIR, PIPE_SHADER_VERTEX);
   dev->nir_opts[1] = dev->screen->get_compiler_options(dev->screen, PIPE_SHADER_IR_NIR, PIPE_SHADER_FRAGMENT);
   dev->nir_opts[2] = dev->screen->get_compiler_options(dev->screen, PIPE_SHADER_IR_NIR, PIPE_SHADER_COMPUTE);
   tcache_init(&dev->tcache);

   depth_init(dev);
   dev->dsa = dev->pipe->create_depth_stencil_alpha_state(dev->pipe,
      &(struct pipe_depth_stencil_alpha_state){ 0 });
   dev->clear_job = getenv("OP2MTL_CLEARJOB") != NULL;
   dev->solid = getenv("OP2MTL_SOLID") != NULL;
   dev->solid_rt = getenv("OP2MTL_SOLIDRT") != NULL;
   {
      struct pipe_blend_state plain = { 0 };
      plain.rt[0].colormask = PIPE_MASK_RGBA;
      dev->blend_plain = dev->pipe->create_blend_state(dev->pipe, &plain);
   }
   for (unsigned s = 0; s < 3; s++)
      dev->rast[s] = dev->pipe->create_rasterizer_state(dev->pipe, &(struct pipe_rasterizer_state){
         .cull_face = PIPE_FACE_NONE, .half_pixel_center = 1, .bottom_edge_rule = 1,
         .depth_clip_near = s < 2, .depth_clip_far = s < 2, .clip_halfz = 1, .scissor = s == 1,
         /* Metal's provoking vertex is a triangle's FIRST (Chlorophyll 130eca2: flat colours swapped between a
          * quad's two triangles), and its lines and points are one pixel: Gallium's 0 drew none, and CA draws
          * its mask coverage as lines (Chlorophyll 175571a: every mask empty) */
         .flatshade_first = 1, .line_width = 1.0f, .point_size = 1.0f,
         /* a point's size is what the vertex function writes ([[point_size]]: CA's blur passes draw points) */
         .point_size_per_vertex = 1,
      });
   dev->default_sampler = dev->pipe->create_sampler_state(dev->pipe, &(struct pipe_sampler_state){
      .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE, .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE, .min_img_filter = PIPE_TEX_FILTER_NEAREST,
      .mag_img_filter = PIPE_TEX_FILTER_NEAREST, .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
      .max_lod = 1000.0f,
   });
   static const float zeros[4];
   dev->zero_vb = pipe_buffer_create(dev->screen, PIPE_BIND_VERTEX_BUFFER, PIPE_USAGE_IMMUTABLE, sizeof zeros);
   if (dev->zero_vb)
      pipe_buffer_write(dev->pipe, dev->zero_vb, 0, sizeof zeros, zeros);
   static const uint8_t zero4k[4096];
   dev->zero_ubo = pipe_buffer_create(dev->screen, PIPE_BIND_CONSTANT_BUFFER, PIPE_USAGE_IMMUTABLE, sizeof zero4k);
   if (dev->zero_ubo)
      pipe_buffer_write(dev->pipe, dev->zero_ubo, 0, sizeof zero4k, zero4k);
   struct pipe_resource *zt = dev->screen->resource_create(dev->screen, &(struct pipe_resource){
      .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_B8G8R8A8_UNORM, .width0 = 1, .height0 = 1, .depth0 = 1,
      .array_size = 1, .bind = PIPE_BIND_SAMPLER_VIEW });
   if (zt) {
      static const uint32_t black;
      dev->pipe->texture_subdata(dev->pipe, zt, 0, PIPE_MAP_WRITE,
                                 &(struct pipe_box){ .width = 1, .height = 1, .depth = 1 }, &black, 4, 4);
      struct pipe_sampler_view vt;
      u_sampler_view_default_template(&vt, zt, zt->format);
      dev->zero_view = dev->pipe->create_sampler_view(dev->pipe, zt, &vt);
      pipe_resource_reference(&zt, NULL);   /* the view keeps it */
   }
   say("device: %s, %s", dev->screen->get_name(dev->screen), dev->screen->get_vendor(dev->screen));
   return dev;
}

OP2MTL_API const char *
op2mtl_device_name(op2mtl_device *dev)
{
   return dev->screen->get_name(dev->screen);
}

/* -- libraries ---------------------------------------------------------------------------------------- */

OP2MTL_API op2mtl_library *
op2mtl_library_new(op2mtl_device *dev, const void *data, size_t size)
{
   op2mtl_library *lib = CALLOC_STRUCT(op2mtl_library);
   lib->dev = dev;
   lib->mem = ralloc_context(NULL);
   lib->data = ralloc_size(lib->mem, size);
   memcpy(lib->data, data, size);
   lib->size = size;
   const char *err = NULL;
   if (size < 4 || memcmp(data, "MTLB", 4) || !air_metallib_parse(lib->mem, lib->data, size, &lib->lib, &err)) {
      ralloc_free(lib->mem);
      FREE(lib);
      return fail("library: not a metallib (%s)", err ? err : "no MTLB header");
   }
   return lib;
}

static const struct air_metallib_function *
library_find(op2mtl_library *lib, const char *name)
{
   for (unsigned i = 0; i < lib->lib.num_functions; i++)
      if (!strcmp(lib->lib.functions[i].name, name))
         return &lib->lib.functions[i];
   return NULL;
}

OP2MTL_API bool
op2mtl_library_has(op2mtl_library *lib, const char *function)
{
   return library_find(lib, function) != NULL;
}

static void fc_names_forget(const void *data, size_t size);

OP2MTL_API void
op2mtl_library_free(op2mtl_library *lib)
{
   if (!lib)
      return;
   fc_names_forget(lib->data, lib->size);
   ralloc_free(lib->mem);
   FREE(lib);
}

/* -- pipelines ---------------------------------------------------------------------------------------- */

/*
 * THE TRANSLATION CACHE. Translating a function out of AIR is most of what a pipeline costs: on the host CA's uber
 * fragment function takes 19.1 ms in air_to_nir of 21.7 ms in all, and the phone pays ~0.7 s a pipeline, which is
 * what made Home dead for the first 2-3 minutes after boot while backboardd compiled (round fable-31). The NIR the
 * front end makes depends only on the function's bitcode, its name, its stage and the function-constant values, so
 * it is kept -- serialized with nir_serialize, beside the air_shader_info the rest of pipeline_new reads -- first in
 * memory (a vertex function is shared by many pipelines) and then on disk, where the next process and the next
 * boot find it. Only translate()'s output is kept: link_varyings, lower_fb_fetch and the rest still run per
 * pipeline. The key carries the id of the sources that make an entry (OP2_CACHE_ID; without it this dylib's LC_UUID),
 * so a changed front end never reads an old entry. Code that changes what translate() returns belongs between
 * CACHE-ID-BEGIN and CACHE-ID-END.
 * OP2MTL_NOCACHE turns it off. The first store of every process deserializes what it wrote and serializes it
 * again, and turns the cache off if the bytes differ.
 */
#define TCACHE_DIR    OP2MTL_CACHE_ROOT   /* /var/tmp kept none (round fable-36) */
#define TCACHE_MAGIC  0x4332504fu   /* "OP2C" */
#define TCACHE_FORMAT 3   /* 3 (2026-12-08): entries are scratch-lowered */

static double
now_ms(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static void
tcache_init(struct tcache *c)
{
   c->off = getenv("OP2MTL_NOCACHE") != NULL;
   struct mesa_sha1 h;
   _mesa_sha1_init(&h);
   unsigned v[2] = { OP2MTL_VERSION, TCACHE_FORMAT };
   _mesa_sha1_update(&h, v, sizeof v);
#ifdef OP2_CACHE_ID
   /* 2026-12-13: an id made from the sources the cached NIR depends on (tools/mesa-cache-id.sh: the compiler and this
    * file's CACHE-ID sections), so a dylib rebuilt with other changes keeps the shaders of the one before */
   static const uint8_t id[16] = OP2_CACHE_ID;
   _mesa_sha1_update(&h, id, sizeof id);
#else
   /* the image's LC_UUID, which ld64 derives from the contents: tools/op2hfsw.py write puts a new dylib IN PLACE, so its
    * size, mtime and inode can all stay what they were while the code changes */
   Dl_info dl;
   const struct uuid_command *uc = NULL;
   if (dladdr((void *)op2mtl_version, &dl) && dl.dli_fbase) {
      const struct mach_header_64 *mh = dl.dli_fbase;
      const struct load_command *lc = (const void *)(mh + 1);
      for (uint32_t i = 0; i < mh->ncmds && !uc; i++, lc = (const void *)((const char *)lc + lc->cmdsize))
         if (lc->cmd == LC_UUID)
            uc = (const void *)lc;
   }
   if (uc) {
      _mesa_sha1_update(&h, uc->uuid, sizeof uc->uuid);
   } else {
      c->off = true;   /* no identity for the front end: an entry could outlive the code that made it */
      say("cache: off, no identity for this dylib");
   }
#endif
   _mesa_sha1_final(&h, c->salt);
   if (!c->off) {
      int made = mkdir(TCACHE_DIR, 0777);
      int e = made ? errno : 0;
      chmod(TCACHE_DIR, 0777);   /* every process on the GPU shares it (metal=3); umask took the bits */
      say("cache: %s (%s, uid %d)", TCACHE_DIR, !made ? "created" : e == EEXIST ? "exists" : strerror(e), (int)getuid());
   }
}

static void
tcache_key(const struct tcache *c, const struct air_metallib_function *fn, gl_shader_stage stage,
           const struct air_constant_value *fc, unsigned num_fc, unsigned char key[20])
{
   struct mesa_sha1 h;
   _mesa_sha1_init(&h);
   _mesa_sha1_update(&h, c->salt, 20);
   _mesa_sha1_update(&h, fn->name, strlen(fn->name) + 1);
   uint32_t st = stage;
   _mesa_sha1_update(&h, &st, sizeof st);
   uint64_t size = fn->bitcode_size;
   _mesa_sha1_update(&h, &size, sizeof size);
   _mesa_sha1_update(&h, fn->bitcode, fn->bitcode_size);
   for (unsigned i = 0; i < num_fc; i++) {
      uint64_t w[3] = { fc[i].index, fc[i].bits, fc[i].supplied };
      _mesa_sha1_update(&h, w, sizeof w);
   }
   _mesa_sha1_final(&h, key);
}

static void
put_str(struct blob *b, const char *s)
{
   blob_write_uint8(b, s != NULL);
   if (s)
      blob_write_string(b, s);
}

static const char *
get_str(void *mem, struct blob_reader *r)
{
   return blob_read_uint8(r) ? ralloc_strdup(mem, blob_read_string(r)) : NULL;
}

/* CACHE-ID-BEGIN */
/* a copy of an array with its pointers cleared: the bytes then depend only on the shader (the self-test compares them) */
#define TCACHE_PUT_ARRAY(b, arr, count, clear)                                          \
   do {                                                                                 \
      for (unsigned i_ = 0; i_ < (count); i_++) {                                       \
         __typeof__(*(arr)) e_;                                                         \
         memcpy(&e_, &(arr)[i_], sizeof e_);   /* padding too: the bytes must repeat */  \
         clear;                                                                         \
         blob_write_bytes(b, &e_, sizeof e_);                                           \
      }                                                                                 \
   } while (0)

static void
tcache_write(struct blob *b, const nir_shader *nir, const struct air_shader_info *info)
{
   blob_write_uint32(b, TCACHE_MAGIC);
   blob_write_uint32(b, TCACHE_FORMAT);
   struct air_shader_info flat;
   memcpy(&flat, info, sizeof flat);   /* the scalars (padding included); every pointer is written after it and fixed on load */
   flat.entry_point = NULL;
   flat.resources = NULL;
   flat.varyings = NULL;
   flat.vertex_attributes = NULL;
   flat.notes = NULL;
   blob_write_bytes(b, &flat, sizeof flat);
   put_str(b, info->entry_point);
   TCACHE_PUT_ARRAY(b, info->resources, info->num_resources, (e_.name = NULL, e_.type_name = NULL));
   for (unsigned i = 0; i < info->num_resources; i++) {
      put_str(b, info->resources[i].name);
      put_str(b, info->resources[i].type_name);
   }
   TCACHE_PUT_ARRAY(b, info->varyings, info->num_varyings, e_.name = NULL);
   for (unsigned i = 0; i < info->num_varyings; i++)
      put_str(b, info->varyings[i].name);
   TCACHE_PUT_ARRAY(b, info->vertex_attributes, info->num_vertex_attributes,
                    (e_.name = NULL, e_.type_name = NULL, e_.function_constant = NULL));
   for (unsigned i = 0; i < info->num_vertex_attributes; i++) {
      put_str(b, info->vertex_attributes[i].name);
      put_str(b, info->vertex_attributes[i].type_name);
      put_str(b, info->vertex_attributes[i].function_constant);
   }
   for (unsigned i = 0; i < info->num_notes; i++)
      put_str(b, info->notes[i]);
   nir_serialize(b, nir, false);
}

#define TCACHE_ARRAY(mem, r, field, count)                                              \
   do {                                                                                 \
      size_t bytes_ = (count) * sizeof *(field);                                        \
      void *a_ = bytes_ ? ralloc_size(mem, bytes_) : NULL;                              \
      if (bytes_)                                                                       \
         blob_copy_bytes(r, a_, bytes_);                                                \
      (field) = a_;                                                                     \
   } while (0)

static nir_shader *
tcache_read(void *mem, const void *data, size_t size, const nir_shader_compiler_options *opts,
            struct air_shader_info *info)
{
   struct blob_reader r;
   blob_reader_init(&r, data, size);
   if (blob_read_uint32(&r) != TCACHE_MAGIC || blob_read_uint32(&r) != TCACHE_FORMAT)
      return NULL;
   blob_copy_bytes(&r, info, sizeof *info);
   info->entry_point = get_str(mem, &r);
   TCACHE_ARRAY(mem, &r, info->resources, info->num_resources);
   for (unsigned i = 0; i < info->num_resources && !r.overrun; i++) {
      info->resources[i].name = get_str(mem, &r);
      info->resources[i].type_name = get_str(mem, &r);
   }
   TCACHE_ARRAY(mem, &r, info->varyings, info->num_varyings);
   for (unsigned i = 0; i < info->num_varyings && !r.overrun; i++)
      info->varyings[i].name = get_str(mem, &r);
   TCACHE_ARRAY(mem, &r, info->vertex_attributes, info->num_vertex_attributes);
   for (unsigned i = 0; i < info->num_vertex_attributes && !r.overrun; i++) {
      info->vertex_attributes[i].name = get_str(mem, &r);
      info->vertex_attributes[i].type_name = get_str(mem, &r);
      info->vertex_attributes[i].function_constant = get_str(mem, &r);
   }
   info->notes = info->num_notes ? ralloc_array(mem, const char *, info->num_notes) : NULL;
   for (unsigned i = 0; i < info->num_notes && !r.overrun; i++)
      info->notes[i] = get_str(mem, &r);
   if (r.overrun)
      return NULL;
   nir_shader *nir = nir_deserialize(mem, opts, &r);
   return r.overrun ? NULL : nir;
}

/* CACHE-ID-END */

static void
tcache_path(const unsigned char key[20], char *path, size_t n)
{
   char hex[41];
   _mesa_sha1_format(hex, key);
   snprintf(path, n, TCACHE_DIR "/%s", hex);
}

static struct tcache_entry *
tcache_find(struct tcache *c, const unsigned char key[20])
{
   for (unsigned i = 0; i < c->n; i++)
      if (!memcmp(c->e[i].key, key, 20))
         return &c->e[i];
   return NULL;
}

static struct tcache_entry *
tcache_add(struct tcache *c, const unsigned char key[20], void *data, size_t size)
{
   if (c->n == c->cap) {
      c->cap = c->cap ? c->cap * 2 : 64;
      c->e = realloc(c->e, c->cap * sizeof c->e[0]);
   }
   struct tcache_entry *e = &c->e[c->n++];
   memcpy(e->key, key, 20);
   e->data = data;
   e->size = size;
   return e;
}

/* the entry from memory, else from disk (and then kept in memory); NULL if neither has it */
static struct tcache_entry *
tcache_lookup(struct tcache *c, const unsigned char key[20], bool *from_disk)
{
   struct tcache_entry *e = tcache_find(c, key);
   *from_disk = false;
   if (e)
      return e;
   char path[128];
   tcache_path(key, path, sizeof path);
   int fd = open(path, O_RDONLY);
   if (fd < 0)
      return NULL;
   struct stat st;
   void *data = NULL;
   if (!fstat(fd, &st) && st.st_size > 0 && st.st_size < (64 << 20) && (data = malloc(st.st_size)) &&
       read(fd, data, st.st_size) == st.st_size) {
      close(fd);
      *from_disk = true;
      return tcache_add(c, key, data, st.st_size);
   }
   close(fd);
   free(data);
   return NULL;
}

struct tcache_job {
   char path[128];
   void *data;
   size_t size;
};
static int tcache_write_said;

static void *
tcache_write_job(void *arg)
{
   struct tcache_job *j = arg;
   char tmp[192];
   snprintf(tmp, sizeof tmp, "%s.%d.%p.tmp", j->path, (int)getpid(), (void *)j);
   int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0666);
   if (fd < 0) {
      /* a sandboxed process cannot write here: it keeps the entry in memory only */
      if (!__atomic_fetch_add(&tcache_write_said, 1, __ATOMIC_RELAXED))
         say("cache: cannot create %s: %s", tmp, strerror(errno));
   } else {
      bool ok = write(fd, j->data, j->size) == (ssize_t)j->size;
      fchmod(fd, 0666);
      if (ok)
         fsync(fd);   /* the phone resets at its deadline: an entry should outlive the boot that made it */
      close(fd);
      if (!ok || rename(tmp, j->path)) {
         if (!__atomic_fetch_add(&tcache_write_said, 1, __ATOMIC_RELAXED))
            say("cache: cannot store %s: %s", j->path, strerror(errno));
         unlink(tmp);
      }
   }
   free(j->data);
   free(j);
   return NULL;
}

static void
tcache_store(struct tcache *c, const unsigned char key[20], const nir_shader *nir,
             const struct air_shader_info *info, const nir_shader_compiler_options *opts)
{
   struct blob b;
   blob_init(&b);
   tcache_write(&b, nir, info);
   if (b.out_of_memory) {
      blob_finish(&b);
      return;
   }
   if (!c->checked) {
      /* the round trip, once a process: what comes back must serialize to the same bytes */
      c->checked = true;
      void *tmp = ralloc_context(NULL);
      struct air_shader_info back;
      nir_shader *again = tcache_read(tmp, b.data, b.size, opts, &back);
      struct blob b2;
      blob_init(&b2);
      if (again)
         tcache_write(&b2, again, &back);
      /* tcache_write clears every pointer, so the whole blob must come back byte for byte */
      bool same = again && b2.size == b.size && !memcmp(b2.data, b.data, b.size);
      if (again && !same) {
         size_t at = 0;
         while (at < b.size && at < b2.size && b.data[at] == b2.data[at])
            at++;
         say("cache: self-test: %zu vs %zu bytes, first difference at %zu", b.size, b2.size, at);
      }
      say("cache: self-test %s (%zu bytes)", same ? "passed" : "FAILED, cache off", b.size);
      blob_finish(&b2);
      ralloc_free(tmp);
      if (!same) {
         c->off = true;
         blob_finish(&b);
         return;
      }
   }
   void *data;
   size_t size;
   blob_finish_get_buffer(&b, &data, &size);
   tcache_add(c, key, data, size);
   /* the file is written and fsynced on its own thread (2026-12-08): in line, the fsync of each uber-shader
    * entry held backboardd's render thread for most of the ~750 ms a new pipeline spent past air_to_nir */
   struct tcache_job *j = malloc(sizeof *j);
   void *copy = j ? malloc(size) : NULL;
   if (!copy) {
      free(j);
      return;
   }
   memcpy(copy, data, size);
   j->data = copy;
   j->size = size;
   tcache_path(key, j->path, sizeof j->path);
   pthread_t t;
   pthread_attr_t at;
   pthread_attr_init(&at);
   pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
   if (pthread_create(&t, &at, tcache_write_job, j)) {
      tcache_write_job(j);   /* no thread: write it here, as before */
   }
   pthread_attr_destroy(&at);
   c->stored++;
}

static void
tcache_report(struct tcache *c)
{
   unsigned n = c->hit_mem + c->hit_disk + c->miss;
   if (n % 32 == 0)
      say("cache: %u lookups: %u memory, %u disk, %u translated (%.0f ms translating, %.0f ms loading), %u bad, %u stored",
          n, c->hit_mem, c->hit_disk, c->miss, c->ms_translate, c->ms_load, c->bad, c->stored);
}

/*
 * A function constant's index from its name (2026-12-05): iOS 15's QuartzCore sets its constants by name, and
 * without them every specialized CA shader ran with its switches at zero and drew nothing (clears worked, every
 * draw left the target empty). air.function_constants: !{ptr @g, !"type", !"name", i32 index, i1 required}.
 */
/*
 * One parse per function (2026-12-08): reading the module once per name made 58 parses of fixed_frag_lph_cph's
 * bitcode for every pipeline, ~4.4 s of the ~5 s each one took on the phone (after the scratch fix the rest is
 * ~150 ms). The names and indices of each function's constants are read once and kept, keyed by its bitcode.
 */
struct fc_name { char name[48]; int index; };
struct fc_names { const void *bitcode; unsigned n; struct fc_name *v; };
static struct fc_names fc_names_cache[64];
static unsigned fc_names_next;
static pthread_mutex_t fc_names_lock = PTHREAD_MUTEX_INITIALIZER;

static void
fc_names_read(const void *bitcode, size_t size, struct fc_names *out)
{
   const char *err = NULL;
   void *ctx = ralloc_context(NULL);
   struct air_module *m = air_module_read(ctx, bitcode, size, &err);
   unsigned cap = 0;
   out->bitcode = bitcode;
   out->n = 0;
   out->v = NULL;
   for (unsigned i = 0; m && i < m->num_named_md; i++) {
      const struct air_named_md *n = &m->named_md[i];
      if (!n->name || strcmp(n->name, "air.function_constants"))
         continue;
      for (unsigned j = 0; j < n->num_ops; j++) {
         const struct air_md *node = n->ops[j];
         if (!node || node->kind != AIR_MD_NODE)
            continue;
         /* !{ptr @g, !"type", !"name", i32 index, i1 required}: the last string before the first integer */
         const char *name = NULL;
         for (unsigned k = 0; k < node->num_ops; k++) {
            const struct air_md *op = node->ops[k];
            if (!op)
               continue;
            const char *str = air_md_string(op);
            if (str) {
               name = str;
               continue;
            }
            uint64_t v;
            if (name && op->kind == AIR_MD_VALUE && air_const_uint(op->value, &v)) {
               if (out->n == cap) {
                  cap = cap ? cap * 2 : 32;
                  out->v = realloc(out->v, cap * sizeof *out->v);
               }
               strlcpy(out->v[out->n].name, name, sizeof out->v[out->n].name);
               out->v[out->n].index = (int)v;
               out->n++;
               break;
            }
         }
      }
   }
   ralloc_free(ctx);
}

/* -- reflection --------------------------------------------------------------------------------------- */

/* the value after a key in an argument's node: !{i32 n, !"air.buffer", !"air.location_index", i32 0, i32 1, ...} */
static int
arg_key(const struct air_md *node, const char *key)
{
   for (unsigned k = 0; k < node->num_ops; k++) {
      const char *s = node->ops[k] ? air_md_string(node->ops[k]) : NULL;
      if (s && !strcmp(s, key))
         return (int)k;
   }
   return -1;
}

static bool
arg_int(const struct air_md *node, const char *key, uint32_t *out)
{
   int k = arg_key(node, key);
   uint64_t v;
   if (k < 0 || (unsigned)k + 1 >= node->num_ops)
      return false;
   const struct air_md *op = node->ops[k + 1];
   if (!op || op->kind != AIR_MD_VALUE || !air_const_uint(op->value, &v))
      return false;
   *out = (uint32_t)v;
   return true;
}

static const char *
arg_str(const struct air_md *node, const char *key)
{
   int k = arg_key(node, key);
   const struct air_md *op = k >= 0 && (unsigned)k + 1 < node->num_ops ? node->ops[k + 1] : NULL;
   const char *s = op ? air_md_string(op) : NULL;
   return s ? s : "";
}

static uint32_t
arg_data_type(const char *t)
{
   static const struct { const char *name; uint32_t type; } map[] = {
      { "float", 3 }, { "float2", 4 }, { "float3", 5 }, { "float4", 6 }, { "float2x2", 7 }, { "float3x3", 11 },
      { "float4x4", 15 }, { "half", 16 }, { "half2", 17 }, { "half3", 18 }, { "half4", 19 }, { "int", 29 },
      { "int2", 30 }, { "int3", 31 }, { "int4", 32 }, { "uint", 33 }, { "uint2", 34 }, { "uint3", 35 },
      { "uint4", 36 }, { "short", 37 }, { "ushort", 41 }, { "char", 45 }, { "uchar", 49 }, { "uchar2", 50 },
      { "uchar3", 51 }, { "uchar4", 52 }, { "bool", 53 },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(map); i++)
      if (!strcmp(map[i].name, t))
         return map[i].type;
   return 1;
}

OP2MTL_API unsigned
op2mtl_function_arguments(op2mtl_library *lib, const char *function, struct op2mtl_argument *out, unsigned max)
{
   const struct air_metallib_function *fn = lib && function ? library_find(lib, function) : NULL;
   if (!fn)
      return 0;
   const char *err = NULL;
   void *ctx = ralloc_context(NULL);
   struct air_module *m = air_module_read(ctx, fn->bitcode, fn->bitcode_size, &err);
   const struct air_md *entry = NULL;
   for (unsigned i = 0; m && i < m->num_named_md && !entry; i++) {
      const struct air_named_md *n = &m->named_md[i];
      if (n->name && n->num_ops >= 1 &&
          (!strcmp(n->name, "air.vertex") || !strcmp(n->name, "air.fragment") || !strcmp(n->name, "air.kernel")))
         entry = n->ops[0];
   }
   /* !{ptr @function, !outputs, !inputs} */
   const struct air_md *in = entry && entry->kind == AIR_MD_NODE && entry->num_ops >= 3 ? entry->ops[2] : NULL;
   unsigned count = 0;
   for (unsigned i = 0; in && in->kind == AIR_MD_NODE && i < in->num_ops; i++) {
      const struct air_md *node = in->ops[i];
      if (!node || node->kind != AIR_MD_NODE)
         continue;
      struct op2mtl_argument a = { .array_length = 1, .active = arg_key(node, "air.arg_unused") < 0 };
      const char *tn = arg_str(node, "air.arg_type_name");
      bool rd = arg_key(node, "air.read") >= 0 || arg_key(node, "air.sample") >= 0;
      bool wr = arg_key(node, "air.write") >= 0;
      a.access = arg_key(node, "air.read_write") >= 0 || (rd && wr) ? 1 : wr ? 2 : 0;
      if (arg_key(node, "air.buffer") >= 0 || arg_key(node, "air.indirect_buffer") >= 0) {
         uint32_t as = 0;
         a.type = arg_int(node, "air.address_space", &as) && as == 3 ? 1 : 0;
         arg_int(node, "air.arg_type_size", &a.size);
         arg_int(node, "air.arg_type_align_size", &a.align);
         a.data_type = arg_data_type(tn);
      } else if (arg_key(node, "air.texture") >= 0) {
         a.type = 2;
         a.depth = !strncmp(tn, "depth", 5);
         bool array = strstr(tn, "_array") != NULL;
         a.texture_type = strstr(tn, "cube") ? (array ? 6 : 5) : strstr(tn, "3d") ? 7 : strstr(tn, "1d") ? (array ? 1 : 0)
                        : strstr(tn, "_ms") ? (array ? 8 : 4) : array ? 3 : 2;
         a.data_type = strstr(tn, "<half") ? 16 : strstr(tn, "<int") ? 29 : strstr(tn, "<uint") ? 33 : 3;
      } else if (arg_key(node, "air.sampler") >= 0) {
         a.type = 3;
      } else {
         continue;   /* stage inputs, vertex_id and the like are not arguments */
      }
      int li = arg_key(node, "air.location_index");
      if (!arg_int(node, "air.location_index", &a.index))
         continue;
      uint64_t len;   /* air.location_index, i32 index, i32 how many */
      if ((unsigned)li + 2 < node->num_ops && node->ops[li + 2] && node->ops[li + 2]->kind == AIR_MD_VALUE &&
          air_const_uint(node->ops[li + 2]->value, &len) && len)
         a.array_length = (uint32_t)len;
      strlcpy(a.name, arg_str(node, "air.arg_name"), sizeof a.name);
      if (count < max)
         out[count] = a;
      count++;
   }
   ralloc_free(ctx);
   return count;
}

/* a library goes: its functions' names must not answer for another library's bitcode at the same address */
static void
fc_names_forget(const void *data, size_t size)
{
   pthread_mutex_lock(&fc_names_lock);
   for (unsigned i = 0; i < ARRAY_SIZE(fc_names_cache); i++) {
      const char *b = fc_names_cache[i].bitcode;
      if (b && b >= (const char *)data && b < (const char *)data + size) {
         free(fc_names_cache[i].v);
         memset(&fc_names_cache[i], 0, sizeof fc_names_cache[i]);
      }
   }
   pthread_mutex_unlock(&fc_names_lock);
}

static int
fc_index_by_name(UNUSED void *mem, const void *bitcode, size_t size, const char *name)
{
   pthread_mutex_lock(&fc_names_lock);
   struct fc_names *e = NULL;
   for (unsigned i = 0; i < ARRAY_SIZE(fc_names_cache) && !e; i++)
      if (fc_names_cache[i].bitcode == bitcode)
         e = &fc_names_cache[i];
   if (!e) {
      e = &fc_names_cache[fc_names_next++ % ARRAY_SIZE(fc_names_cache)];
      free(e->v);
      fc_names_read(bitcode, size, e);
   }
   int found = -1;
   for (unsigned i = 0; i < e->n && found < 0; i++)
      if (!strcmp(e->v[i].name, name))
         found = e->v[i].index;
   pthread_mutex_unlock(&fc_names_lock);
   return found;
}

/*
 * air_module_function_constants, kept per function in its library (2026-12-13): it reads the whole AIR module, and
 * translate() needs the list before it can look in the cache. With every shader cached that was 125 of the ~135 ms a
 * QuartzCore pipeline still took on backboardd's render thread. The caller gets its own copy: it fills in the values.
 */
static unsigned
fc_declared(op2mtl_library *lib, const struct air_metallib_function *fn, void *mem, struct air_constant_value **out)
{
   pthread_mutex_lock(&fc_names_lock);
   if (!lib->fc)
      lib->fc = rzalloc_array(lib->mem, struct fc_list, lib->lib.num_functions);
   struct fc_list *e = &lib->fc[fn - lib->lib.functions];
   if (!e->known) {
      e->n = air_module_function_constants(lib->mem, fn->bitcode, fn->bitcode_size, &e->v);
      e->known = true;
   }
   unsigned n = e->n;
   *out = n ? ralloc_array(mem, struct air_constant_value, n) : NULL;
   if (n)
      memcpy(*out, e->v, n * sizeof **out);
   pthread_mutex_unlock(&fc_names_lock);
   return n;
}

/*
 * CACHE MISS DIAGNOSIS (2026-12-18): since the 23:47 boot of 17 December the same three fixed_frag_lph_cph variants
 * (P41-P43) are translated on every boot, 1.33-1.65 s each on backboardd's render thread with dev->lock held, although
 * each was stored the boot before ("3 translated, 3 stored"; the 47 other entries hit). The key is a hash of salt,
 * name, stage, bitcode and the constants: one of them differs from boot to boot. Logged per miss (64 at most a
 * process): the key and a digest of each input, then the supplied constants; and a sidecar <key>.fc with all of them,
 * so two boots' files can be compared. Log and file only: nothing that is translated or drawn changes.
 */
static void
tcache_miss_said(struct tcache *c, const char *name, const struct air_metallib_function *fn,
                 const struct air_constant_value *fc, unsigned num_fc, const unsigned char key[20])
{
   static unsigned said;
   if (said++ >= 64)
      return;
   unsigned char hb[20], hc[20];
   struct mesa_sha1 h;
   _mesa_sha1_init(&h);
   _mesa_sha1_update(&h, fn->bitcode, fn->bitcode_size);
   _mesa_sha1_final(&h, hb);
   _mesa_sha1_init(&h);
   unsigned supplied = 0;
   for (unsigned i = 0; i < num_fc; i++) {
      uint64_t w[3] = { fc[i].index, fc[i].bits, fc[i].supplied };
      _mesa_sha1_update(&h, w, sizeof w);
      supplied += fc[i].supplied;
   }
   _mesa_sha1_final(&h, hc);
   char k[41];
   _mesa_sha1_format(k, key);
   say("cache miss: %.20s key %.12s salt %02x%02x%02x%02x bc %02x%02x%02x%02x/%zu fc %02x%02x%02x%02x %u/%u", name, k,
       c->salt[0], c->salt[1], c->salt[2], c->salt[3], hb[0], hb[1], hb[2], hb[3], (size_t)fn->bitcode_size,
       hc[0], hc[1], hc[2], hc[3], supplied, num_fc);
   char line[112];
   size_t n = 0;
   for (unsigned i = 0; i < num_fc; i++) {
      if (!fc[i].supplied)
         continue;
      n += (size_t)snprintf(line + n, sizeof line - n, " %u=%llx", fc[i].index, (unsigned long long)fc[i].bits);
      if (n > 80 || i + 1 == num_fc) {
         say("cache miss %.12s:%s", k, line);
         n = 0;
      }
   }
   if (n)
      say("cache miss %.12s:%s", k, line);
   char path[160];
   tcache_path(key, path, sizeof path - 4);
   strcat(path, ".fc");
   FILE *f = fopen(path, "w");
   if (f) {
      fprintf(f, "%s stage-bitcode %zu bytes\n", name, (size_t)fn->bitcode_size);
      for (unsigned i = 0; i < num_fc; i++)
         fprintf(f, "%u %llx %d\n", fc[i].index, (unsigned long long)fc[i].bits, (int)fc[i].supplied);
      fclose(f);
   }
}

/* CACHE-ID-BEGIN */
static nir_shader *
translate(op2mtl_device *dev, void *mem, const struct op2mtl_function *f, gl_shader_stage want,
          struct air_shader_info *info)
{
   if (!f->library || !f->name)
      return fail("pipeline: no %s function", gl_shader_stage_name(want));
   const struct air_metallib_function *fn = library_find(f->library, f->name);
   if (!fn)
      return fail("pipeline: the library has no function %s", f->name);
   struct air_constant_value *fc = NULL;
   unsigned num_fc = fc_declared(f->library, fn, mem, &fc);
   /* a value for a constant this function does not declare is fine: CA hands both stages one set */
   for (unsigned i = 0; i < f->num_constants && i < OP2MTL_MAX_FC; i++) {
      uint32_t want_index = f->constants[i].index;
      if (want_index == OP2MTL_FC_BY_NAME) {
         int ix = f->constants[i].name[0] ? fc_index_by_name(mem, fn->bitcode, fn->bitcode_size,
                                                             f->constants[i].name) : -1;
         if (ix < 0)
            continue;   /* this function does not declare it: fine, CA hands both stages one set */
         want_index = (uint32_t)ix;
      }
      for (unsigned j = 0; j < num_fc; j++)
         if (fc[j].index == want_index) {
            fc[j].bits = f->constants[i].bits;
            fc[j].supplied = true;
         }
   }
   struct air_to_nir_options opts = { .constants = fc, .num_constants = num_fc };
   const char *err = NULL;
   unsigned s = want == MESA_SHADER_VERTEX ? 0 : want == MESA_SHADER_FRAGMENT ? 1 : 2;
   struct tcache *c = &dev->tcache;
   unsigned char key[20];
   nir_shader *nir = NULL;
   if (!c->off) {
      tcache_key(c, fn, want, fc, num_fc, key);
      bool from_disk;
      double t0 = now_ms();
      struct tcache_entry *e = tcache_lookup(c, key, &from_disk);
      if (e && (nir = tcache_read(mem, e->data, e->size, dev->nir_opts[s], info))) {
         c->ms_load += now_ms() - t0;
         from_disk ? c->hit_disk++ : c->hit_mem++;
         tcache_report(c);
      } else if (e) {
         c->bad++;   /* an entry that will not read: translate, and the store below replaces it */
         say("cache: %s: an entry that does not read, translating", f->name);
      }
   }
   if (!nir && !c->off && num_fc)
      tcache_miss_said(c, f->name, fn, fc, num_fc, key);
   if (!nir) {
      double t0 = now_ms();
      nir = air_to_nir(mem, fn->bitcode, fn->bitcode_size, NULL, &opts, dev->nir_opts[s], info, &err);
      if (!nir)
         return fail("pipeline: %s: %s", f->name, err ? err : "translation failed");
      /* 2026-12-08: scratch lowering before the store, so the cache keeps the folded shader (fixed_frag_lph_cph:
       * ~9 instructions, not the ~9000-instruction uber shader). A hit then cost ~140 ms of reading the uber shader
       * back plus ~135 ms of lowering on the phone, every pipeline; ir3's own compile was under 10 ms. */
      lower_scratch(nir);
      if (!c->off) {
         double ms = now_ms() - t0;
         c->ms_translate += ms;
         c->miss++;
         if (info->stage == want) {
            struct tcache_entry *old = tcache_find(c, key);
            if (old)
               memset(old->key, 0, 20);   /* the bad one: never found again */
            tcache_store(c, key, nir, info, dev->nir_opts[s]);
         }
         tcache_report(c);
      }
   }
   if (info->stage != want)
      return fail("pipeline: %s is a %s function, wanted %s", f->name, gl_shader_stage_name(info->stage),
                  gl_shader_stage_name(want));
   return nir;   /* lowered by finalize_for_gallium once the stages are linked (link_varyings) */
}

/* CACHE-ID-END */

/*
 * Fragment inputs take the slot of the vertex output with the same AIR link string (`user(locnN)'). The front end
 * numbers varyings by order on each side, and QuartzCore's shared vertex functions write more varyings than each
 * fragment function reads, so by order the fragment side reads the wrong ones: Chlorophyll fb5d79f found its
 * colours coming from the wrong slot, our round g5b-7 photo shows an orange second hand drawn yellow-green. The
 * fragment side's names are those strings (tools/mesa-op2/air-varying-link-name.patch).
 */
static void
link_varyings(nir_shader *fs, const struct air_shader_info *vinfo, const struct air_shader_info *finfo,
              const char *vname, const char *fname)
{
   nir_foreach_variable_with_modes(var, fs, nir_var_shader_in) {
      if (var->data.location < VARYING_SLOT_VAR0)
         continue;
      const char *link = NULL;
      for (unsigned i = 0; i < finfo->num_varyings; i++)
         if (finfo->varyings[i].slot == (unsigned)var->data.location)
            link = finfo->varyings[i].name;
      if (!link)
         continue;
      int to = -1;
      for (unsigned i = 0; i < vinfo->num_varyings; i++)
         if (vinfo->varyings[i].name && !strcmp(vinfo->varyings[i].name, link))
            to = (int)vinfo->varyings[i].slot;
      if (to < 0) {
         say("pipeline: %s reads varying %s, which %s does not write", fname, link, vname);
         continue;
      }
      var->data.location = to;
   }
}

/*
 * A vertex function that reads its vertices out of a `device` buffer by [[vertex_id]] (vertex pulling: SystemCheck's
 * v_colored, SpriteKit, SceneKit) compiles to load_ssbo. The A4xx has no shader buffers in the vertex stage
 * (freedreno_screen.c offers them to FS and CS only: one state block, shared with the images), so those reads gave
 * zeros and the triangles collapsed to black (metal.vbuffer, 2026-12-08). A buffer the function never writes is
 * read as a constant buffer instead: ir3 reads a constant buffer at a run-time offset with ldg from its address, at
 * any size. Only loads at a constant index: anything else keeps the old path. Returns the converted indices.
 *
 * Loads of 8 and 16 bits (2026-12-14): SpriteKit keeps each vertex colour as four bytes. Those loads stayed ssbo
 * loads and gave 0, so every sprite of Flappy Bird was transparent. They are read as whole 32-bit words and taken
 * apart (ubo_load_small): there is no constant buffer load of less than 32 bits.
 */
static nir_def *
ubo_load_small(nir_builder *b, nir_intrinsic_instr *in)
{
   const unsigned bits = in->def.bit_size, n = in->def.num_components, bytes = bits / 8;
   nir_def *index = in->src[0].ssa, *off = in->src[1].ssa, *c[NIR_MAX_VEC_COMPONENTS];
   const unsigned mul = nir_intrinsic_align_mul(in), lead = nir_intrinsic_align_offset(in);
   const enum gl_access_qualifier access = nir_intrinsic_access(in);
   if (mul >= 4 && lead % 4 == 0) {   /* starts on a word: one load, constant shifts */
      nir_def *w = nir_load_ubo(b, DIV_ROUND_UP(n * bytes, 4), 32, index, off, .access = access, .align_mul = mul,
                                .align_offset = lead, .range_base = 0, .range = ~0u);
      for (unsigned i = 0; i < n; i++) {
         nir_def *word = nir_channel(b, w, i * bytes / 4);
         c[i] = nir_u2uN(b, nir_ushr_imm(b, word, (i * bytes % 4) * 8), bits);
      }
   } else {                           /* anywhere: the word of each component (a 16-bit value never crosses one) */
      for (unsigned i = 0; i < n; i++) {
         nir_def *at = nir_iadd_imm(b, off, i * bytes);
         nir_def *word = nir_load_ubo(b, 1, 32, index, nir_iand_imm(b, at, ~3u), .access = access, .align_mul = 4,
                                      .align_offset = 0, .range_base = 0, .range = ~0u);
         c[i] = nir_u2uN(b, nir_ushr(b, word, nir_ishl_imm(b, nir_iand_imm(b, at, 3), 3)), bits);
      }
   }
   return nir_vec(b, c, n);
}

/*
 * No 8-bit values in a vertex function (2026-12-14, second round). ir3 widens an 8-bit value with and.b from a half
 * register into a full one; Mesa only ever used 8-bit values on the A6xx and later, and on this A430 the result was
 * huge instead of 0-255: Flappy Bird's colours all came out at full strength (night sky 008793 as 00ffff). So: do the
 * selects and moves of 8-bit values in 32 bits, then widen straight from the 32-bit word (mask or sign-extend).
 * Returns how many 8-bit values are left (0: none reach ir3).
 */
static unsigned
small_to_32(const nir_instr *instr, UNUSED void *data)
{
   if (instr->type != nir_instr_type_alu)
      return 0;
   const nir_alu_instr *a = nir_instr_as_alu(instr);
   return a->def.bit_size == 8 && !nir_op_infos[a->op].is_conversion && a->op != nir_op_vec2 && a->op != nir_op_vec3 &&
          a->op != nir_op_vec4 ? 32 : 0;
}

static bool
widen_small(nir_builder *b, nir_alu_instr *a, UNUSED void *data)
{
   const bool u = a->op == nir_op_u2u32 || a->op == nir_op_u2f32, i = a->op == nir_op_i2i32 || a->op == nir_op_i2f32;
   if ((!u && !i) || a->def.num_components != 1 || a->src[0].src.ssa->bit_size != 8)
      return false;
   nir_scalar v = nir_scalar_chase_movs(nir_get_scalar(a->src[0].src.ssa, a->src[0].swizzle[0]));
   if (!nir_scalar_is_alu(v) || (nir_scalar_alu_op(v) != nir_op_u2u8 && nir_scalar_alu_op(v) != nir_op_i2i8))
      return false;
   nir_scalar w = nir_scalar_chase_alu_src(v, 0);
   if (w.def->bit_size != 32)
      return false;
   b->cursor = nir_before_instr(&a->instr);
   nir_def *x = nir_channel(b, w.def, w.comp);
   x = u ? nir_iand_imm(b, x, 0xff) : nir_ishr_imm(b, nir_ishl_imm(b, x, 24), 24);
   if (a->op == nir_op_u2f32 || a->op == nir_op_i2f32)
      x = nir_i2f32(b, x);
   nir_def_rewrite_uses(&a->def, x);
   return true;
}

static unsigned
no_small_values(nir_shader *s)
{
   bool more = true;
   NIR_PASS(_, s, nir_lower_alu_to_scalar, NULL, NULL);
   NIR_PASS(_, s, nir_lower_bit_size, small_to_32, NULL);
   for (unsigned i = 0; more && i < 8; i++) {
      more = false;
      NIR_PASS(more, s, nir_shader_alu_pass, widen_small, nir_metadata_control_flow, NULL);
      NIR_PASS(more, s, nir_copy_prop);
      NIR_PASS(more, s, nir_opt_constant_folding);
      NIR_PASS(more, s, nir_opt_dce);
   }
   unsigned left = 0;
   nir_foreach_function_impl(impl, s)
      nir_foreach_block(block, impl)
         nir_foreach_instr(instr, block) {
            nir_def *d = nir_instr_def(instr);
            left += d && d->bit_size == 8;
         }
   return left;
}

static uint32_t
vs_ssbo_to_ubo(nir_shader *s)
{
   uint32_t keep = 0, read = 0;
   nir_foreach_function_impl(impl, s) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            int src = -1;
            switch (in->intrinsic) {
            case nir_intrinsic_load_ssbo:
               if (!nir_src_is_const(in->src[0]) || nir_src_as_uint(in->src[0]) >= 32)
                  return 0;   /* an index computed at run time: leave this function alone */
               if (in->def.bit_size != 32 && in->def.bit_size != 16 && in->def.bit_size != 8)
                  keep |= 1u << nir_src_as_uint(in->src[0]);
               else
                  read |= 1u << nir_src_as_uint(in->src[0]);
               continue;
            case nir_intrinsic_store_ssbo: src = 1; break;
            case nir_intrinsic_ssbo_atomic:
            case nir_intrinsic_ssbo_atomic_swap:
            case nir_intrinsic_get_ssbo_size: src = 0; break;
            default:
               if (strstr(nir_intrinsic_infos[in->intrinsic].name, "ssbo"))
                  return 0;   /* some other buffer access this does not know: leave it all */
               continue;
            }
            if (!nir_src_is_const(in->src[src]))
               return 0;
            if (nir_src_as_uint(in->src[src]) < 32)
               keep |= 1u << nir_src_as_uint(in->src[src]);
         }
      }
   }
   uint32_t convert = read & ~keep;
   bool small = false;
   if (!convert)
      return 0;
   nir_foreach_function_impl(impl, s) {
      nir_builder b = nir_builder_create(impl);
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic != nir_intrinsic_load_ssbo || !(convert & (1u << nir_src_as_uint(in->src[0]))))
               continue;
            b.cursor = nir_before_instr(instr);
            small |= in->def.bit_size == 8;
            nir_def *v = in->def.bit_size != 32 ? ubo_load_small(&b, in) :
                         nir_load_ubo(&b, in->def.num_components, 32, in->src[0].ssa, in->src[1].ssa,
                                      .access = nir_intrinsic_access(in), .align_mul = nir_intrinsic_align_mul(in),
                                      .align_offset = nir_intrinsic_align_offset(in), .range_base = 0, .range = ~0u);
            nir_def_rewrite_uses(&in->def, v);
            nir_instr_remove(instr);
         }
      }
      nir_metadata_preserve(impl, nir_metadata_control_flow);
   }
   if (small) {
      unsigned left = no_small_values(s);
      if (left)
         say("pipeline: %s: %u 8-bit values left (this GPU gets them wrong)", s->info.name ? s->info.name : "?", left);
   }
   return convert;
}

static void
note_resources(op2mtl_pipeline *p, unsigned s, const struct air_shader_info *info)
{
   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];
      if (r->index >= 32)
         continue;
      switch (r->kind) {
      case AIR_RESOURCE_CONSTANT_BUFFER: p->ubo[s] |= 1u << r->index; break;
      case AIR_RESOURCE_DEVICE_BUFFER:   p->ssbo[s] |= 1u << r->index; break;
      case AIR_RESOURCE_TEXTURE:         if (!r->null_texture) p->textures[s] |= 1u << r->index; break;
      case AIR_RESOURCE_SAMPLER:
         p->samplers[s] |= 1u << r->index;
         if (r->inline_sampler && r->index < PIPE_MAX_SAMPLERS && !p->inline_sampler[s][r->index]) {
            const struct air_sampler_state *a = &r->sampler;
            static const unsigned wrap[] = {
               [AIR_SAMPLER_CLAMP_TO_ZERO] = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
               [AIR_SAMPLER_CLAMP_TO_EDGE] = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
               [AIR_SAMPLER_REPEAT] = PIPE_TEX_WRAP_REPEAT,
               [AIR_SAMPLER_MIRRORED_REPEAT] = PIPE_TEX_WRAP_MIRROR_REPEAT,
               [AIR_SAMPLER_CLAMP_TO_BORDER] = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
            };
            struct pipe_sampler_state st = {
               .wrap_s = wrap[a->address[0] % ARRAY_SIZE(wrap)],
               .wrap_t = wrap[a->address[1] % ARRAY_SIZE(wrap)],
               .wrap_r = wrap[a->address[2] % ARRAY_SIZE(wrap)],
               .mag_img_filter = a->mag_filter == AIR_SAMPLER_NEAREST ? PIPE_TEX_FILTER_NEAREST : PIPE_TEX_FILTER_LINEAR,
               .min_img_filter = a->min_filter == AIR_SAMPLER_NEAREST ? PIPE_TEX_FILTER_NEAREST : PIPE_TEX_FILTER_LINEAR,
               .min_mip_filter = a->mip_filter == AIR_SAMPLER_MIP_LINEAR ? PIPE_TEX_MIPFILTER_LINEAR :
                                 a->mip_filter == AIR_SAMPLER_MIP_NEAREST ? PIPE_TEX_MIPFILTER_NEAREST :
                                 PIPE_TEX_MIPFILTER_NONE,
               .unnormalized_coords = a->pixel_coord,
               .min_lod = _mesa_half_to_float(a->lod_min),
               .max_lod = _mesa_half_to_float(a->lod_max),
            };
            p->inline_sampler[s][r->index] = p->dev->pipe->create_sampler_state(p->dev->pipe, &st);
         }
         break;
      default:
         break;
      }
   }
}

/*
 * Delete a sampler state, after taking it out of the context's slots (dev->lock held). Gallium keeps the bare pointer,
 * with no reference, until the next bind, and the clear in pass_begin draws before any bind: fd4's emit_textures read
 * the freed sampler, took garbage for needs_border and fd_setup_border_colors faulted on its border_color_format
 * (chronod, 2026-12-13: SIGSEGV at op2mtl+0x1cb1a4).
 */
static void
sampler_state_delete(op2mtl_device *dev, void *cso)
{
   static const enum pipe_shader_type sh[STAGES] = { PIPE_SHADER_VERTEX, PIPE_SHADER_FRAGMENT, PIPE_SHADER_COMPUTE };
   struct fd_context *ctx = fd_context(dev->pipe);
   fd_context_access_begin(ctx);
   for (unsigned st = 0; st < STAGES; st++)
      for (unsigned i = 0; i < ctx->tex[sh[st]].num_samplers; i++)
         if (ctx->tex[sh[st]].samplers[i] == cso) {
            static unsigned told;
            if (told++ < 4)
               say("sampler: freed while bound, stage %u slot %u: default sampler bound", st, i);
            dev->pipe->bind_sampler_states(dev->pipe, sh[st], i, 1, &dev->default_sampler);
         }
   fd_context_access_end(ctx);
   dev->pipe->delete_sampler_state(dev->pipe, cso);
}

OP2MTL_API void
op2mtl_pipeline_free(op2mtl_pipeline *p)
{
   if (!p)
      return;
   struct pipe_context *pipe = p->dev->pipe;
   pthread_mutex_lock(&p->dev->lock);
   if (p->dev->pipeline == p)
      p->dev->pipeline = NULL;
   if (p->vs) pipe->delete_vs_state(pipe, p->vs);
   if (p->fs) pipe->delete_fs_state(pipe, p->fs);
   if (p->blend) pipe->delete_blend_state(pipe, p->blend);
   if (p->velems) pipe->delete_vertex_elements_state(pipe, p->velems);
   for (unsigned s = 0; s < STAGES; s++)
      for (unsigned i = 0; i < PIPE_MAX_SAMPLERS; i++)
         if (p->inline_sampler[s][i])
            sampler_state_delete(p->dev, p->inline_sampler[s][i]);
   pthread_mutex_unlock(&p->dev->lock);
   ralloc_free(p->mem);
   FREE(p);
}

/* a depth-only pipeline has no fragment function (shadow maps, depth prepasses): an empty one */
static nir_shader *
no_fragment(op2mtl_device *dev, struct air_shader_info *info)
{
   memset(info, 0, sizeof *info);
   info->stage = MESA_SHADER_FRAGMENT;
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, dev->nir_opts[1], "no fragment function");
   return b.shader;
}

/*
 * Multisampling as supersampling (2026-12-19). The A4xx multisamples only in its tile memory (GMEM, OCMEM on this SoC,
 * which the kernel does not set up; Mesa's fd4 has no MSAA either): OP2Metal stores a 2x / 4x texture at 2x1 / 2x2 its
 * size and resolves by averaging (op2mtl_texture_resolve). A pipeline made for such a pass draws into the big target,
 * so its fragment shader's [[position]] is the pixel's again (each sample sees its pixel's centre, as Metal's without
 * sample-rate shading), [[sample_id]] is the sample's place in the pixel, and a point's size is scaled up.
 */
static void
ssaa_scale(unsigned samples, unsigned *sx, unsigned *sy)
{
   *sx = samples == 2 || samples == 4 ? 2 : 1;
   *sy = samples == 4 ? 2 : 1;
}

static bool
ssaa_fragment(nir_shader *s, unsigned sx, unsigned sy)
{
   bool progress = false;
   nir_function_impl *impl = nir_shader_get_entrypoint(s);
   nir_builder b = nir_builder_create(impl);
   nir_foreach_block(block, impl) {
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         if (in->intrinsic == nir_intrinsic_load_frag_coord) {
            b.cursor = nir_after_instr(instr);
            nir_def *p = &in->def;
            nir_def *x = nir_fadd_imm(&b, nir_ffloor(&b, nir_fmul_imm(&b, nir_channel(&b, p, 0), 1.0 / sx)), 0.5);
            nir_def *y = nir_fadd_imm(&b, nir_ffloor(&b, nir_fmul_imm(&b, nir_channel(&b, p, 1), 1.0 / sy)), 0.5);
            nir_def *n = nir_vec4(&b, x, y, nir_channel(&b, p, 2), nir_channel(&b, p, 3));
            nir_def_rewrite_uses_after(p, n, n->parent_instr);
            progress = true;
         } else if (in->intrinsic == nir_intrinsic_load_sample_id) {
            b.cursor = nir_before_instr(instr);
            nir_def *xy = nir_f2u32(&b, nir_trim_vector(&b, nir_load_frag_coord(&b), 2));
            nir_def *id = nir_iadd(&b, nir_iand_imm(&b, nir_channel(&b, xy, 0), sx - 1),
                                   nir_imul_imm(&b, nir_iand_imm(&b, nir_channel(&b, xy, 1), sy - 1), sx));
            nir_def_replace(&in->def, id);
            progress = true;
         }
      }
   }
   nir_metadata_preserve(impl, progress ? nir_metadata_control_flow : nir_metadata_all);
   return progress;
}

static bool
ssaa_point_size(nir_shader *s, float scale)
{
   bool progress = false;
   nir_function_impl *impl = nir_shader_get_entrypoint(s);
   nir_builder b = nir_builder_create(impl);
   nir_foreach_block(block, impl) {
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         if (in->intrinsic != nir_intrinsic_store_output ||
             nir_intrinsic_io_semantics(in).location != VARYING_SLOT_PSIZ || in->src[0].ssa->bit_size != 32)
            continue;
         b.cursor = nir_before_instr(instr);
         nir_src_rewrite(&in->src[0], nir_fmul_imm(&b, in->src[0].ssa, scale));
         progress = true;
      }
   }
   nir_metadata_preserve(impl, progress ? nir_metadata_control_flow : nir_metadata_all);
   return progress;
}

OP2MTL_API op2mtl_pipeline *
op2mtl_pipeline_new(op2mtl_device *dev, const struct op2mtl_pipeline_desc *d)
{
   unsigned ssx, ssy;
   ssaa_scale(d->sample_count, &ssx, &ssy);
   if (d->sample_count > 1) {
      static unsigned said;
      if (said++ < 3)
         say("pipeline: %u samples: %s", d->sample_count,
             ssx > 1 ? "supersampled (the target is drawn at 2x and averaged)" : "drawn with one (no antialiasing)");
   }
   op2mtl_pipeline *p = CALLOC_STRUCT(op2mtl_pipeline);
   p->dev = dev;
   p->mem = ralloc_context(NULL);
   for (unsigned i = 0; i < OP2MTL_MAX_BUFFERS; i++)
      p->vb_metal[i] = -1;

   pthread_mutex_lock(&dev->lock);
   struct air_shader_info vinfo, finfo;
   double t_tr = now_ms();
   nir_shader *vs = translate(dev, p->mem, &d->vertex, MESA_SHADER_VERTEX, &vinfo);
   nir_shader *fs = !vs ? NULL : !d->fragment.library && d->fragment.name ? no_fragment(dev, &finfo) :
                    translate(dev, p->mem, &d->fragment, MESA_SHADER_FRAGMENT, &finfo);
   if (!vs || !fs)
      goto bad;
   {
      double t_lo = now_ms();
      unsigned sv = lower_scratch(vs), sf = lower_scratch(fs);
      double t_end = now_ms();
      bool left_v = uses_scratch(vs), left_f = uses_scratch(fs);
      static unsigned said_scratch;
      if (said_scratch < 200) {   /* every pipeline: scratch is 0/0 now that translate() lowers before caching */
         said_scratch++;
         /* times first: op2_trace keeps ~127 bytes of a line */
         say("pipeline: tr %.0f lo %.0f ms, scratch %u/%u%s: %.24s + %.24s", t_lo - t_tr, t_end - t_lo, sv, sf,
             left_v || left_f ? " SOME LEFT (fd4 skips)" : "", d->vertex.name, d->fragment.name);
      }
   }
   p->vs_pulled = vs_ssbo_to_ubo(vs);
   link_varyings(fs, &vinfo, &finfo, d->vertex.name, d->fragment.name);
   if (lower_point_coord(fs))
      say("pipeline: %s reads [[point_coord]]: a PNTC input", d->fragment.name);
   finalize_for_gallium(vs);
   if (ssx > 1)
      ssaa_point_size(vs, (float)MAX2(ssx, ssy));
   finalize_for_gallium(fs);
   if (ssx > 1)
      ssaa_fragment(fs, ssx, ssy);   /* before lower_fb_fetch: its frag_coord reads the big target itself */
   /* the fetch's slots: after every texture and image the function uses (what ir3 itself would have picked). The
    * info is gathered again first: with the scratch gone CA's config folds, and most of fixed_frag's 14 texture reads
    * are dead code that the translation-time info still counted (the A4xx has 16 slots for them and the fetches) */
   nir_shader_gather_info(fs, nir_shader_get_entrypoint(fs));
   unsigned fb_slot = BITSET_LAST_BIT(fs->info.textures_used) + fs->info.num_images;
   int slot_of[OP2MTL_MAX_COLOR];
   for (unsigned k = 0; k < OP2MTL_MAX_COLOR; k++) {
      char want[16];
      snprintf(want, sizeof want, "attachment_%u", k);
      slot_of[k] = -1;
      for (unsigned r = 0; r < finfo.num_resources; r++)
         if (finfo.resources[r].kind == AIR_RESOURCE_TEXTURE && finfo.resources[r].name &&
             !strcmp(finfo.resources[r].name, want) && finfo.resources[r].index < MAX_TEX)
            slot_of[k] = (int)finfo.resources[r].index;
      if (slot_of[k] < 0 && fb_slot < MAX_TEX)
         slot_of[k] = (int)fb_slot++;   /* no attachment_k texture: the next slot after the function's own */
   }
   for (unsigned k = 0; k < OP2MTL_MAX_COLOR; k++)
      p->fb_slot[k] = -1;
   bool fb_any = false;
   unsigned fb_mask = lower_fb_fetch(fs, slot_of, &fb_any);
   if (fb_any) {
      p->fb_read = true;
      p->fb_first = MAX_TEX;
      p->fb_count = 0;
      u_foreach_bit(k, fb_mask) {
         p->fb_slot[k] = slot_of[k];
         p->fb_first = MIN2(p->fb_first, (unsigned)slot_of[k]);
         p->fb_count = MAX2(p->fb_count, (unsigned)slot_of[k] + 1);
      }
      if (!fb_mask)
         p->fb_read = false;   /* every read was of an attachment with no slot: all zero, nothing to bind */
      static unsigned said_mrt;
      if (fb_mask & ~1u && said_mrt < 6) {
         said_mrt++;
         say("pipeline: %.40s fetches attachments 0x%x at slots %d,%d,%d", d->fragment.name, fb_mask,
             p->fb_slot[0], p->fb_slot[1], p->fb_slot[2]);
      }
   }
   p->fb_known = true;
   if (getenv("OP2MTL_SOLIDPOS") || getenv("OP2MTL_SOLIDVID")) {
      /* the position attribute (named `position`, else index 0): what the phone's front end reports, then the
       * rewrite; fixed_vert_lph_spc matched nothing in round metal483-solidpos */
      static const char *said_fn[8];
      bool say_this = false;
      for (unsigned k = 0; k < 8 && !say_this; k++) {
         if (said_fn[k] && !strcmp(said_fn[k], d->vertex.name))
            break;
         if (!said_fn[k]) {
            said_fn[k] = d->vertex.name;   /* the descriptor's name lives as long as the library */
            say_this = true;
         }
      }
      if (say_this) {
         char list[96] = "";
         size_t k = 0;
         for (unsigned i = 0; i < vinfo.num_vertex_attributes && k + 1 < sizeof list; i++) {
            const struct air_vertex_attribute *a = &vinfo.vertex_attributes[i];
            k += (size_t)snprintf(list + k, sizeof list - k, " %u:%d:%u%s", a->index, (int)a->driver_location,
                                  a->components, a->name && !strcmp(a->name, "position") ? "P" : "");
         }
         say("SOLIDPOS %.40s attrs%s", d->vertex.name, list);
      }
      const struct air_vertex_attribute *pos = NULL;
      for (unsigned i = 0; i < vinfo.num_vertex_attributes; i++) {
         const struct air_vertex_attribute *a = &vinfo.vertex_attributes[i];
         if (a->driver_location == ~0u || a->components < 2)
            continue;
         if (a->name && !strcmp(a->name, "position")) {
            pos = a;
            break;
         }
         if (a->index == 0 && !pos)
            pos = a;
      }
      bool done = pos && solid_position(vs, pos->driver_location, pos->components);
      if (say_this)
         say("SOLIDPOS %.40s: %s", d->vertex.name, !pos ? "no position attribute" : done ? "rewritten" :
             "NOT rewritten (no load or no 4x32 position store)");
   }
   if (getenv("OP2MTL_SOLID") && solid_fragment(fs)) {
      static bool said_solid;
      if (!said_solid) {
         said_solid = true;
         say("pipeline: OP2MTL_SOLID: colour 0 forced to magenta (%s first)", d->fragment.name);
      }
   }
   if (!getenv("OP2MTL_F16VARY")) {
      bool wv = widen_16bit_varyings(vs), wf = widen_16bit_varyings(fs);
      static bool said;
      if ((wv || wf) && !said) {
         said = true;
         say("pipeline: %s + %s: 16-bit varyings widened to 32 bits (vs %d fs %d)", d->vertex.name,
             d->fragment.name, wv, wf);
      }
   }

   /* the vertex descriptor -> vertex elements, one per stage-in attribute, in driver_location order */
   struct pipe_vertex_element ve[PIPE_MAX_ATTRIBS];
   unsigned num_ve = 0;
   memset(ve, 0, sizeof ve);
   for (unsigned i = 0; i < vinfo.num_vertex_attributes; i++) {
      const struct air_vertex_attribute *a = &vinfo.vertex_attributes[i];
      /* an attribute the shader declares but never reads has no input (driver_location ~0u, nir_air.h):
       * iOS 15's QuartzCore shaders have them (downsample_blur_vert_lph, std_vert0_lph); it needs no element */
      if (a->driver_location == ~0u)
         continue;
      if (a->driver_location >= PIPE_MAX_ATTRIBS || a->index >= OP2MTL_MAX_ATTRIBS) {
         fail("pipeline: %s: attribute %u out of range", d->vertex.name, a->index);
         goto bad;
      }
      const struct op2mtl_vertex_attribute *m = &d->attributes[a->index];
      enum pipe_format f = vertex_format(m->format);
      if (f == PIPE_FORMAT_NONE && m->format) {
         fail("pipeline: %s: attribute %u (%s) has MTLVertexFormat %u, which is not mapped",
              d->vertex.name, a->index, a->name ? a->name : "?", m->format);
         goto bad;
      }
      if (f == PIPE_FORMAT_NONE) {
         /* the shader declares it, the vertex descriptor leaves it out (CA: `size` of ca_uber_vertex_lp0):
          * every vertex reads 0, from the device's zero buffer with stride 0 */
         int zslot = -1;
         for (unsigned k = 0; k < p->num_vb; k++)
            if (p->vb_metal[k] == VB_ZERO)
               zslot = (int)k;
         if (zslot < 0) {
            zslot = (int)p->num_vb++;
            p->vb_metal[zslot] = VB_ZERO;
         }
         ve[a->driver_location] = (struct pipe_vertex_element){
            .src_format = (uint8_t)PIPE_FORMAT_R32G32B32A32_FLOAT, .vertex_buffer_index = (uint8_t)zslot };
         num_ve = MAX2(num_ve, a->driver_location + 1);
         continue;
      }
      if (m->buffer_index >= OP2MTL_MAX_BUFFERS) {
         fail("pipeline: attribute %u reads buffer %u", a->index, m->buffer_index);
         goto bad;
      }
      int slot = -1;
      for (unsigned k = 0; k < p->num_vb; k++)
         if (p->vb_metal[k] == (int)m->buffer_index)
            slot = (int)k;
      if (slot < 0) {
         slot = (int)p->num_vb++;
         p->vb_metal[slot] = (int)m->buffer_index;
      }
      const struct op2mtl_vertex_layout *l = &d->layouts[m->buffer_index];
      struct pipe_vertex_element *e = &ve[a->driver_location];
      e->src_offset = (uint16_t)m->offset;
      e->vertex_buffer_index = (uint8_t)slot;
      e->src_format = (uint8_t)f;
      e->src_stride = l->step_function == 0 ? 0 : l->stride;
      e->instance_divisor = l->step_function == 2 ? MAX2(l->step_rate, 1) : 0;
      num_ve = MAX2(num_ve, a->driver_location + 1);
   }
   p->velems = dev->pipe->create_vertex_elements_state(dev->pipe, num_ve, ve);

   note_resources(p, 0, &vinfo);
   note_resources(p, 1, &finfo);
   if (p->vs_pulled) {
      p->ssbo[0] &= ~p->vs_pulled;
      p->ubo[0] |= p->vs_pulled;
      static unsigned said_pull;
      if (said_pull++ < 20)
         say("pipeline: %s reads device buffers 0x%x: as constant buffers (no vertex SSBOs on A4xx)", d->vertex.name,
             p->vs_pulled);
   }

   struct pipe_blend_state bs = { .independent_blend_enable = 1 };
   for (unsigned i = 0; i < OP2MTL_MAX_COLOR; i++) {
      const struct op2mtl_color_attachment *c = &d->color[i];
      if (!c->pixel_format)
         continue;
      if (pixel_format(c->pixel_format) == PIPE_FORMAT_NONE) {
         fail("pipeline: colour attachment %u has MTLPixelFormat %u, which is not mapped", i, c->pixel_format);
         goto bad;
      }
      p->num_color = i + 1;
      bs.rt[i].colormask = write_mask(c->write_mask);
      if (c->blending) {
         unsigned rop, aop, rsrc, rdst, asrc, adst;
         if (!blend_op(c->rgb_op, &rop) || !blend_op(c->alpha_op, &aop) ||
             !blend_factor(c->src_rgb, &rsrc) || !blend_factor(c->dst_rgb, &rdst) ||
             !blend_factor(c->src_alpha, &asrc) || !blend_factor(c->dst_alpha, &adst)) {
            fail("pipeline: colour attachment %u has unsupported blend op/factor (ops %u/%u, factors %u/%u/%u/%u)",
                 i, c->rgb_op, c->alpha_op, c->src_rgb, c->dst_rgb, c->src_alpha, c->dst_alpha);
            goto bad;
         }
         bs.rt[i].blend_enable = 1;
         bs.rt[i].rgb_func = rop;
         bs.rt[i].alpha_func = aop;
         bs.rt[i].rgb_src_factor = rsrc;
         bs.rt[i].rgb_dst_factor = rdst;
         bs.rt[i].alpha_src_factor = asrc;
         bs.rt[i].alpha_dst_factor = adst;
      }
   }
   p->blend = dev->pipe->create_blend_state(dev->pipe, &bs);

   /* ir3 has no clip distances in hardware on a4xx: with the planes enabled in the rasterizer, it discards in the
    * fragment shader (nir_lower_clip_fs), as Mesa's GL does there. Read before the shader is handed over. */
   p->clip_mask = BITFIELD_MASK(MIN2(vs->info.clip_distance_array_size, 8));
   p->vs = dev->pipe->create_vs_state(dev->pipe, &(struct pipe_shader_state){
      .type = PIPE_SHADER_IR_NIR, .ir.nir = vs });
   p->fs = dev->pipe->create_fs_state(dev->pipe, &(struct pipe_shader_state){
      .type = PIPE_SHADER_IR_NIR, .ir.nir = fs });
   pthread_mutex_unlock(&dev->lock);
   if (!p->vs || !p->fs) {
      op2mtl_pipeline_free(p);
      return fail("pipeline: %s / %s: the driver refused the shaders", d->vertex.name, d->fragment.name);
   }
   say("pipeline: %s + %s: %u attributes in %u vertex buffers, vs ubo 0x%x, fs ubo 0x%x tex 0x%x smp 0x%x, "
       "%u colour", d->vertex.name, d->fragment.name, num_ve, p->num_vb, p->ubo[0], p->ubo[1],
       p->textures[1], p->samplers[1], p->num_color);
   return p;

bad:
   pthread_mutex_unlock(&dev->lock);
   op2mtl_pipeline_free(p);
   return NULL;
}

/* -- buffers ------------------------------------------------------------------------------------------ */

OP2MTL_API op2mtl_buffer *
op2mtl_buffer_new(op2mtl_device *dev, size_t size)
{
   if (!size)
      size = 4;
   op2mtl_buffer *b = CALLOC_STRUCT(op2mtl_buffer);
   b->dev = dev;
   b->size = size;
   /* Internal dword-at-a-time compute kernels may load the aligned dword containing the last byte.
    * Allocate the BO with a trailing dword; b->size keeps the API-visible length. */
   size_t alloc = (size_t)ALIGN((uint64_t)size, 4) + 4;
   if (alloc > UINT32_MAX)
      alloc = UINT32_MAX;
   pthread_mutex_lock(&dev->lock);
   b->res = pipe_buffer_create(dev->screen,
                               PIPE_BIND_VERTEX_BUFFER | PIPE_BIND_INDEX_BUFFER | PIPE_BIND_CONSTANT_BUFFER |
                               PIPE_BIND_SHADER_BUFFER, PIPE_USAGE_DEFAULT, (unsigned)alloc);
   /* freedreno has no persistent maps, but an UNSYNCHRONIZED map of a linear buffer IS the BO's own CPU
    * mapping, which lives as long as the BO: Metal's `contents` pointer, kept until the buffer is freed */
   if (b->res)
      b->map = dev->pipe->buffer_map(dev->pipe, b->res, 0,
                                     PIPE_MAP_READ | PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED,
                                     &(struct pipe_box){ .width = (int)alloc, .height = 1, .depth = 1 },
                                     &b->xfer);
   pthread_mutex_unlock(&dev->lock);
   if (!b->res || !b->map) {
      op2mtl_buffer_free(b);
      return fail("buffer: %zu bytes could not be made or mapped", size);
   }
   return b;
}

OP2MTL_API void *op2mtl_buffer_contents(op2mtl_buffer *b) { return b->map; }
OP2MTL_API size_t op2mtl_buffer_length(op2mtl_buffer *b) { return b->size; }

OP2MTL_API void
op2mtl_buffer_free(op2mtl_buffer *b)
{
   if (!b)
      return;
   pthread_mutex_lock(&b->dev->lock);
   for (unsigned s = 0; s < STAGES; s++)
      for (unsigned i = 0; i < OP2MTL_MAX_BUFFERS; i++)
         if (b->dev->bind[s][i].buf == b)
            b->dev->bind[s][i].buf = NULL;
   if (b->xfer)
      b->dev->pipe->buffer_unmap(b->dev->pipe, b->xfer);
   pipe_resource_reference(&b->res, NULL);
   pthread_mutex_unlock(&b->dev->lock);
   FREE(b);
}

/* -- textures ----------------------------------------------------------------------------------------- */

static op2mtl_texture *
texture_wrap(op2mtl_device *dev, struct pipe_resource *res, uint32_t w, uint32_t h)
{
   op2mtl_texture *t = CALLOC_STRUCT(op2mtl_texture);
   t->dev = dev;
   t->res = res;
   t->w = w;
   t->h = h;
   t->layers = res->target == PIPE_TEXTURE_3D ? 1 : res->array_size;
   struct pipe_sampler_view vt;
   u_sampler_view_default_template(&vt, res, res->format);
   t->view = dev->pipe->create_sampler_view(dev->pipe, res, &vt);
   if (res->bind & (PIPE_BIND_RENDER_TARGET | PIPE_BIND_DEPTH_STENCIL))
      t->surf = dev->pipe->create_surface(dev->pipe, res, &(struct pipe_surface){ .format = res->format });
   return t;
}

/* newTextureViewWithPixelFormat:textureType:levels:slices: on a 2D texture: the same memory from level `base`, `count`
 * levels, read as `mtl_format` (same block size; 0 keeps the format). Its sampler view starts at `base` and its render
 * surface is level `base`, so a pass drawing "into level 1" of a chain draws into a view of it (2026-12-09). */
static const enum pipe_texture_target kind_target[3] = { PIPE_TEXTURE_2D, PIPE_TEXTURE_2D_ARRAY, PIPE_TEXTURE_CUBE };

OP2MTL_API op2mtl_texture *
op2mtl_texture_view(op2mtl_texture *t, uint32_t mtl_format, uint32_t base, uint32_t count)
{
   return t ? op2mtl_texture_view_layers(t, mtl_format, base, count, 0, t->layers,
                                         t->res->target == PIPE_TEXTURE_CUBE && !t->layer && t->layers == 6 ? 2 :
                                         t->layers > 1 ? 1 : 0)
            : fail("texture view: no texture");
}

/* the same with layers: `layer`.. `nlayers` of them (cube faces 0-5 +X -X +Y -Y +Z -Z), seen as kind 0 2D (one layer),
 * 1 a 2D array or 2 a cube (six). Its passes draw into level `base`, layer `layer`. */
OP2MTL_API op2mtl_texture *
op2mtl_texture_view_layers(op2mtl_texture *t, uint32_t mtl_format, uint32_t base, uint32_t count, uint32_t layer,
                           uint32_t nlayers, uint32_t kind)
{
   if (!t)
      return fail("texture view: no texture");
   if (!nlayers || layer + nlayers > t->layers || kind > 2 || (kind == 0 && nlayers != 1) ||
       (kind == 2 && nlayers != 6))
      return fail("texture view: layers %u+%u of %u as kind %u", layer, nlayers, t->layers, kind);
   layer += t->layer;
   op2mtl_device *dev = t->dev;
   enum pipe_format f = mtl_format ? pixel_format(mtl_format) : t->res->format;
   base += t->base;
   if (f == PIPE_FORMAT_NONE)
      return fail("texture view: MTLPixelFormat %u is not mapped", mtl_format);
   if (util_format_get_blocksize(f) != util_format_get_blocksize(t->res->format))
      return fail("texture view: %s as %s: block sizes differ", util_format_short_name(t->res->format),
                  util_format_short_name(f));
   if (!count || base + count - 1 > t->res->last_level)
      return fail("texture view: levels %u..%u of %u", base, base + count - 1, t->res->last_level + 1);
   pthread_mutex_lock(&dev->lock);
   op2mtl_texture *v = CALLOC_STRUCT(op2mtl_texture);
   v->dev = dev;
   pipe_resource_reference(&v->res, t->res);
   v->base = base;
   v->layer = layer;
   v->layers = nlayers;
   v->zs_layout = t->zs_layout;
   v->w = u_minify(t->res->width0, base);
   v->h = u_minify(t->res->height0, base);
   struct pipe_sampler_view vt;
   u_sampler_view_default_template(&vt, t->res, f);
   vt.target = kind_target[kind];
   vt.u.tex.first_level = base;
   vt.u.tex.last_level = base + count - 1;
   vt.u.tex.first_layer = layer;
   vt.u.tex.last_layer = layer + nlayers - 1;
   v->view = dev->pipe->create_sampler_view(dev->pipe, t->res, &vt);
   if ((t->res->bind & PIPE_BIND_RENDER_TARGET) &&
       dev->screen->is_format_supported(dev->screen, f, PIPE_TEXTURE_2D, 0, 0, PIPE_BIND_RENDER_TARGET)) {
      struct pipe_surface st = { .format = f };
      st.u.tex.level = base;
      st.u.tex.first_layer = st.u.tex.last_layer = layer;
      v->surf = dev->pipe->create_surface(dev->pipe, t->res, &st);
   } else if (t->res->bind & PIPE_BIND_DEPTH_STENCIL) {
      /* the depth buffer's own format, also for a view that reads its stencil */
      struct pipe_surface st = { .format = t->res->format };
      st.u.tex.level = base;
      st.u.tex.first_layer = st.u.tex.last_layer = layer;
      v->surf = dev->pipe->create_surface(dev->pipe, t->res, &st);
   }
   pthread_mutex_unlock(&dev->lock);
   return v;
}

/* the same read through MTLTextureSwizzleChannels (newTextureViewWithPixelFormat:...:swizzle:, SystemCheck
 * metal.swizzle): swz[] is red, green, blue, alpha, each MTLTextureSwizzle (0 zero, 1 one, 2-5 red..alpha), composed
 * with the format's own swizzle (an A8 or BGRA view keeps its channel order underneath). Sampling only: a pass or a
 * kernel's write into the view writes the channels unswizzled, as Metal's does. */
OP2MTL_API op2mtl_texture *
op2mtl_texture_view_swizzle(op2mtl_texture *t, uint32_t mtl_format, uint32_t base, uint32_t count, uint32_t layer,
                            uint32_t nlayers, uint32_t kind, const uint8_t swz[4])
{
   if (!swz)
      return fail("texture view: no swizzle");
   for (unsigned c = 0; c < 4; c++)
      if (swz[c] > 5)
         return fail("texture view: swizzle component %u is %u (MTLTextureSwizzle runs 0..5)", c, swz[c]);
   op2mtl_texture *v = op2mtl_texture_view_layers(t, mtl_format, base, count, layer, nlayers, kind);
   if (!v || !v->view)
      return v;
   op2mtl_device *dev = v->dev;
   pthread_mutex_lock(&dev->lock);
   struct pipe_sampler_view vt = *v->view;
   vt.reference.count = 0;
   vt.context = NULL;
   const unsigned char own[4] = { v->view->swizzle_r, v->view->swizzle_g, v->view->swizzle_b, v->view->swizzle_a };
   unsigned char out[4];
   for (unsigned c = 0; c < 4; c++)
      out[c] = swz[c] == 0 ? PIPE_SWIZZLE_0 : swz[c] == 1 ? PIPE_SWIZZLE_1 : own[swz[c] - 2];
   vt.swizzle_r = out[0];
   vt.swizzle_g = out[1];
   vt.swizzle_b = out[2];
   vt.swizzle_a = out[3];
   struct pipe_sampler_view *sv = dev->pipe->create_sampler_view(dev->pipe, v->res, &vt);
   if (sv) {
      pipe_sampler_view_reference(&v->view, NULL);
      v->view = sv;
   }
   pthread_mutex_unlock(&dev->lock);
   return v;
}

OP2MTL_API op2mtl_texture *
op2mtl_texture_new(op2mtl_device *dev, uint32_t mtl_format, uint32_t w, uint32_t h, uint32_t levels,
                   uint32_t usage)
{
   return op2mtl_texture_new_layers(dev, mtl_format, w, h, levels, usage, 0, 1);
}

/* kind 0 2D, 1 a 2D array of `layers`, 2 a cube (layers 6) (2026-12-09: SystemCheck metal.mipmaps and
 * metal.view.range draw into, read and mipmap cube faces; MTLTextureType 3 and 5) */
OP2MTL_API op2mtl_texture *
op2mtl_texture_new_layers(op2mtl_device *dev, uint32_t mtl_format, uint32_t w, uint32_t h, uint32_t levels,
                          uint32_t usage, uint32_t kind, uint32_t layers)
{
   if (kind > 2 || !layers || (kind == 2 && layers != 6) || (kind == 0 && layers != 1) || layers > 2048)
      return fail("texture: kind %u with %u layers", kind, layers);
   enum pipe_format f = pixel_format(mtl_format);
   if (f == PIPE_FORMAT_NONE)
      return fail("texture: MTLPixelFormat %u is not mapped", mtl_format);
   unsigned bind = PIPE_BIND_SAMPLER_VIEW;
   /* a mip chain is a render target too: generateMipmapsForTexture draws each level (u_gen_mipmap) */
   if ((usage & 4 || levels > 1) && dev->screen->is_format_supported(dev->screen, f, PIPE_TEXTURE_2D, 0, 0,
                                                                     PIPE_BIND_RENDER_TARGET))
      bind |= PIPE_BIND_RENDER_TARGET;
   /* Every colour format fd4 can render to is also a storage image here: the internal GPU-only YUV conversion
    * and texture upload kernels write render targets the application made without MTLTextureUsageShaderWrite
    * (CoreAnimation's IOSurface drawables, CVPixelBuffer emulation targets). fd4's is_format_supported never
    * answers yes for PIPE_BIND_SHADER_IMAGE (fd4_screen.c has no case for it), while fd4_image.c takes any
    * format with a colour and a texture format: the same test as a render target, which is what is asked here. */
   if (!util_format_is_depth_or_stencil(f) &&
       dev->screen->is_format_supported(dev->screen, f, PIPE_TEXTURE_2D, 0, 0,
                                        PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW))
      bind |= PIPE_BIND_SHADER_IMAGE;
   /* 2026-12-14: a depth texture is a depth buffer and a sampled texture, never a colour target or an image. The GPU
    * may write a depth buffer in blocks of 32 rows (as it bins), and fd4 allocates exactly `h`: made for whole blocks,
    * then given its real height back (the layout is worked out by then) */
   bool zs = util_format_is_depth_or_stencil(f);
   if (zs)
      bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_DEPTH_STENCIL;
   /* A stencil of its own (Z32F_S8): the GPU steps through it with a shorter pitch than RB_STENCIL_PITCH says. Seen with
    * 1080 pixels (pitch 1088 = 34 x 32): pixels 1056.. of one 16-row block were pixels 0.. of the next, so 33 x 32.
    * SpriteKit fills shapes by inverting the stencil, and those pixels were inverted twice: Flappy Bird's flash and fade
    * had gaps and a comb at both edges (2026-12-14). One block less, or down to a multiple of 3 blocks: both fit 34 -> 33,
    * and a multiple of 3 with a block to spare holds for both. The width is given back below, as the height is. */
   unsigned alloc_w = f == PIPE_FORMAT_Z32_FLOAT_S8X24_UINT ? DIV_ROUND_UP(w + 32, 96) * 96 : w;
   pthread_mutex_lock(&dev->lock);
   struct pipe_resource *res = dev->screen->resource_create(dev->screen, &(struct pipe_resource){
      .target = kind_target[kind], .format = f, .width0 = alloc_w, .height0 = zs ? ALIGN(h, 32) : h, .depth0 = 1,
      .array_size = (uint16_t)layers, .last_level = levels ? levels - 1 : 0, .bind = bind,
   });
   if (res && zs) {
      res->width0 = w;
      res->height0 = h;
      struct fd_resource *sr = fd_resource(res)->stencil;
      if (sr) {
         static unsigned said;
         sr->b.b.width0 = w;
         sr->b.b.height0 = h;
         if (said < 8) {
            said++;
            say("depth: %ux%u with a stencil of its own: pitch %u, stencil pitch %u", w, h, fd_resource_pitch(fd_resource(res), 0),
                fd_resource_pitch(sr, 0));
         }
      }
   }
   op2mtl_texture *t = res ? texture_wrap(dev, res, w, h) : NULL;
   if (t && zs)
      t->zs_layout = mtl_format == 253 || mtl_format == 260;
   if (t && mtl_format == 253) {   /* read as a texture it is the stencil, not the depth beside it */
      struct pipe_sampler_view vt;
      u_sampler_view_default_template(&vt, res, PIPE_FORMAT_X24S8_UINT);
      pipe_sampler_view_reference(&t->view, NULL);
      t->view = dev->pipe->create_sampler_view(dev->pipe, res, &vt);
   }
   pthread_mutex_unlock(&dev->lock);
   if (!t)
      return fail("texture: %ux%u %s%s could not be made", w, h, util_format_short_name(f),
                  kind == 2 ? " cube" : kind == 1 ? " array" : "");
   return t;
}

OP2MTL_API op2mtl_texture *
op2mtl_texture_from_iosurface(op2mtl_device *dev, uint32_t surface_id, uint32_t mtl_format, uint32_t w,
                              uint32_t h, uint32_t stride)
{
   return op2mtl_texture_from_iosurface_plane(dev, surface_id, mtl_format, w, h, stride, 0);
}

OP2MTL_API op2mtl_texture *
op2mtl_texture_from_iosurface_plane(op2mtl_device *dev, uint32_t surface_id, uint32_t mtl_format, uint32_t w,
                                    uint32_t h, uint32_t stride, uint32_t offset)
{
   enum pipe_format f = pixel_format(mtl_format);
   if (f == PIPE_FORMAT_NONE)
      return fail("iosurface %u: MTLPixelFormat %u is not mapped", surface_id, mtl_format);
   /* freedreno's dmabuf import is the IOSurface import on this port (fd_bo_from_dmabuf -> hakios-drm ->
    * OP2GPU kOP2Surface): the "fd" is the IOSurface's ID */
   /* freedreno takes the plane's offset into the BO (slice->offset = handle->offset) */
   /* Mesa refuses a row length that is not a multiple of 32 pixels, a rule of GMEM resolves, which this port never does
    * (sysmem only). IOSurface rows are 64-byte multiples: VideoToolbox's GPU colour conversion (VTMTSComputeFunction:
    * the wallpapers' full pictures and previews) writes a 1080 wide plane as 270 RGBA8 pixels, 1088 bytes a row, and
    * got "could not be imported" (2026-12-14). So: import it with the rounded length, then set the real one, with the
    * alignment it does have (the texture and image descriptors take 32 bytes and up). */
   const uint32_t row = 32 * MAX2(util_format_get_blocksize(f), 1u);
   const bool odd_row = stride % row != 0 && stride % 32 == 0 && stride >= w * util_format_get_blocksize(f);
   struct winsys_handle wh = { .type = WINSYS_HANDLE_TYPE_FD, .handle = surface_id,
                               .stride = odd_row ? ALIGN_POT(stride, row) : stride, .offset = offset, .format = f };
   pthread_mutex_lock(&dev->lock);
   struct pipe_resource *res = dev->screen->resource_from_handle(dev->screen, &(struct pipe_resource){
      .target = PIPE_TEXTURE_2D, .format = f, .width0 = w, .height0 = h, .depth0 = 1, .array_size = 1,
      .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET,
   }, &wh, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
   if (res && odd_row) {
      struct fd_resource *rsc = fd_resource(res);
      rsc->layout.pitch0 = stride;
      rsc->layout.pitchalign = (uint32_t)ffs((int)stride) - 1;
      fd_resource_slice(rsc, 0)->size0 = stride * h;
   }
   /* A kernel may write it (op2mtl_dispatch checks this flag, and nothing else here does). After the import, so that the
    * flag changes nothing about the layout; before 2026-12-14 only op2mtl_texture_new set it. */
   if (res && dev->screen->is_format_supported(dev->screen, f, PIPE_TEXTURE_2D, 0, 0,
                                               PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW))
      res->bind |= PIPE_BIND_SHADER_IMAGE;
   op2mtl_texture *t = res ? texture_wrap(dev, res, w, h) : NULL;
   pthread_mutex_unlock(&dev->lock);
   if (!t)
      return fail("iosurface %u: %ux%u %s stride %u offset %u could not be imported", surface_id, w, h,
                  util_format_short_name(f), stride, offset);
   return t;
}

/* Stencil8 is stored as Z24S8 and Depth32Float_Stencil8 reads back as 8 bytes a pixel: a caller that reckons with
 * Metal's sizes would be read or written past its end */
static bool
zs_refuse(const op2mtl_texture *t, const char *what)
{
   return t->zs_layout && (fail("%s: not done for %s", what, util_format_short_name(t->res->format)), true);
}

/* GPU-only paths (internal NIR compute kernels, defined after the app-dispatch machinery below). */
static bool op2mtl_texture_replace_gpu(op2mtl_texture *t, uint32_t level, uint32_t x, uint32_t y, uint32_t w,
                                       uint32_t h, const void *bytes, size_t bpr);
static bool op2mtl_buffer_copy_gpu(op2mtl_device *dev, op2mtl_buffer *src, size_t src_off, op2mtl_buffer *dst,
                                   size_t dst_off, size_t size);
static bool op2mtl_buffer_fill_gpu(op2mtl_device *dev, op2mtl_buffer *b, size_t off, size_t size, uint8_t value);
static bool op2mtl_buffer_to_texture_gpu(op2mtl_device *dev, op2mtl_buffer *b, size_t off, size_t bpr,
                                         op2mtl_texture *t, uint32_t level, uint32_t x, uint32_t y, uint32_t w,
                                         uint32_t h);
static bool op2mtl_texture_to_buffer_gpu(op2mtl_device *dev, op2mtl_texture *t, uint32_t level, uint32_t x,
                                         uint32_t y, uint32_t w, uint32_t h, op2mtl_buffer *b, size_t off,
                                         size_t bpr);

OP2MTL_API bool
op2mtl_texture_replace(op2mtl_texture *t, uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                       const void *bytes, size_t bpr)
{
   if (zs_refuse(t, "texture upload"))
      return false;
   if (op2mtl_texture_replace_gpu(t, level, x, y, w, h, bytes, bpr))
      return true;
   pthread_mutex_lock(&t->dev->lock);
   t->dev->pipe->texture_subdata(t->dev->pipe, t->res, level + t->base, PIPE_MAP_WRITE,
                                 &(struct pipe_box){ .x = (int)x, .y = (int)y, .z = (int)t->layer, .width = (int)w,
                                                     .height = (int)h, .depth = 1 },
                                 bytes, (unsigned)bpr, (unsigned)(bpr * h));
   pthread_mutex_unlock(&t->dev->lock);
   return true;
}

OP2MTL_API bool
op2mtl_texture_read(op2mtl_texture *t, uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                    void *bytes, size_t bpr)
{
   if (zs_refuse(t, "texture read"))
      return false;
   pthread_mutex_lock(&t->dev->lock);
   struct pipe_transfer *xfer = NULL;
   const uint8_t *src = t->dev->pipe->texture_map(t->dev->pipe, t->res, level + t->base, PIPE_MAP_READ,
      &(struct pipe_box){ .x = (int)x, .y = (int)y, .z = (int)t->layer, .width = (int)w, .height = (int)h, .depth = 1 },
      &xfer);
   if (src) {
      size_t row = (size_t)w * util_format_get_blocksize(t->res->format);
      for (uint32_t r = 0; r < h; r++)
         memcpy((uint8_t *)bytes + r * bpr, src + r * xfer->stride, MIN2(row, bpr));
      t->dev->pipe->texture_unmap(t->dev->pipe, xfer);
   }
   pthread_mutex_unlock(&t->dev->lock);
   return src ? true : (fail("texture: could not be read back"), false);
}

OP2MTL_API bool
op2mtl_texture_copy(op2mtl_texture *src, uint32_t src_level, uint32_t src_x, uint32_t src_y, uint32_t w, uint32_t h,
                    op2mtl_texture *dst, uint32_t dst_level, uint32_t dst_x, uint32_t dst_y)
{
   if (!src || !dst || !w || !h)
      return fail("texture copy: missing texture or empty region"), false;
   if (util_format_get_blocksize(src->res->format) != util_format_get_blocksize(dst->res->format))
      return fail("texture copy: block sizes differ (%s -> %s)", util_format_name(src->res->format),
                  util_format_name(dst->res->format)), false;
   op2mtl_device *dev = src->dev;
   pthread_mutex_lock(&dev->lock);
   struct pipe_box box = { .x = (int)src_x, .y = (int)src_y, .z = (int)src->layer, .width = (int)w, .height = (int)h,
                           .depth = 1 };
   dev->pipe->resource_copy_region(dev->pipe, dst->res, dst_level + dst->base, dst_x, dst_y, dst->layer, src->res,
                                   src_level + src->base, &box);
   pthread_mutex_unlock(&dev->lock);
   return true;
}

/* the resolve of a supersampled texture (see ssaa_scale): src, at 2x1 / 2x2 dst's size, averaged into dst's level and
 * layer by Gallium's blit (u_blitter: one draw with linear filtering, whose sample point falls between each 2x2 block,
 * as the mipmaps' 2:1 does); depth and stencil take one sample (nearest), as Metal's default depth resolve */
OP2MTL_API bool
op2mtl_texture_resolve(op2mtl_texture *src, op2mtl_texture *dst, uint32_t dst_level, uint32_t dst_slice)
{
   if (!src || !dst)
      return fail("resolve: missing texture"), false;
   op2mtl_device *dev = src->dev;
   unsigned dl = dst_level + dst->base;
   const struct util_format_description *fd = util_format_description(dst->res->format);
   bool zs = util_format_has_depth(fd) || util_format_has_stencil(fd);
   struct pipe_blit_info bi;
   memset(&bi, 0, sizeof bi);
   bi.src.resource = src->res;
   bi.src.level = src->base;
   bi.src.format = src->res->format;
   bi.src.box = (struct pipe_box){ .x = 0, .y = 0, .z = (int)src->layer,
                                   .width = (int)u_minify(src->res->width0, src->base),
                                   .height = (int)u_minify(src->res->height0, src->base), .depth = 1 };
   bi.dst.resource = dst->res;
   bi.dst.level = dl;
   bi.dst.format = dst->res->format;
   bi.dst.box = (struct pipe_box){ .x = 0, .y = 0, .z = (int)(dst->layer + dst_slice),
                                   .width = (int)u_minify(dst->res->width0, dl),
                                   .height = (int)u_minify(dst->res->height0, dl), .depth = 1 };
   bi.mask = util_format_get_mask(dst->res->format);
   bi.filter = zs ? PIPE_TEX_FILTER_NEAREST : PIPE_TEX_FILTER_LINEAR;
   pthread_mutex_lock(&dev->lock);
   dev->pipe->blit(dev->pipe, &bi);
   pthread_mutex_unlock(&dev->lock);
   static unsigned said;
   if (said++ < 4)
      say("resolve: %ux%u -> %ux%u %s (%s)", bi.src.box.width, bi.src.box.height, bi.dst.box.width, bi.dst.box.height,
          util_format_name(dst->res->format), zs ? "one sample" : "averaged");
   return true;
}

/* -- blits (2026-12-09) ------------------------------------------------------------------------------------ *
 * MTLBlitCommandEncoder's buffer work. OP2Metal used to memcpy buffers at encode time and had no buffer <-> texture
 * copies or mipmaps at all (SystemCheck: metal.blit, metal.blit.copy, metal.mipmaps). Each of these maps WITHOUT
 * PIPE_MAP_UNSYNCHRONIZED: freedreno first flushes and waits for any GPU work that writes (or, for a write, reads)
 * the resource, so the copy lands in Metal's order after everything encoded before it, on the CPU. Fine for the
 * sizes blits are used for here; a GPU copy path can come later. */

static void *
map_range(op2mtl_device *dev, op2mtl_buffer *b, size_t off, size_t len, unsigned access, struct pipe_transfer **x)
{
   if (!b || off > b->size || len > b->size - off)
      return NULL;
   return pipe_buffer_map_range(dev->pipe, b->res, (unsigned)off, (unsigned)len, access, x);
}

OP2MTL_API bool
op2mtl_buffer_copy(op2mtl_device *dev, op2mtl_buffer *src, size_t src_off, op2mtl_buffer *dst, size_t dst_off,
                   size_t size)
{
   if (!size)
      return true;
   if (op2mtl_buffer_copy_gpu(dev, src, src_off, dst, dst_off, size))
      return true;
   pthread_mutex_lock(&dev->lock);
   bool ok = false;
   struct pipe_transfer *xs = NULL, *xd = NULL;
   if (src == dst) {
      size_t lo = MIN2(src_off, dst_off), hi = MAX2(src_off, dst_off) + size;
      uint8_t *p = map_range(dev, src, lo, hi - lo, PIPE_MAP_READ | PIPE_MAP_WRITE, &xs);
      if (p) {
         memmove(p + (dst_off - lo), p + (src_off - lo), size);
         pipe_buffer_unmap(dev->pipe, xs);
         ok = true;
      }
   } else {
      const uint8_t *s = map_range(dev, src, src_off, size, PIPE_MAP_READ, &xs);
      uint8_t *d = s ? map_range(dev, dst, dst_off, size, PIPE_MAP_WRITE, &xd) : NULL;
      if (d) {
         memcpy(d, s, size);
         ok = true;
      }
      if (xd)
         pipe_buffer_unmap(dev->pipe, xd);
      if (xs)
         pipe_buffer_unmap(dev->pipe, xs);
   }
   pthread_mutex_unlock(&dev->lock);
   return ok ? true : (fail("buffer copy: %zu bytes at %zu -> %zu out of range", size, src_off, dst_off), false);
}

OP2MTL_API bool
op2mtl_buffer_fill(op2mtl_device *dev, op2mtl_buffer *b, size_t off, size_t size, uint8_t value)
{
   if (!size)
      return true;
   if (op2mtl_buffer_fill_gpu(dev, b, off, size, value))
      return true;
   pthread_mutex_lock(&dev->lock);
   struct pipe_transfer *x = NULL;
   uint8_t *p = map_range(dev, b, off, size, PIPE_MAP_WRITE, &x);
   if (p) {
      memset(p, value, size);
      pipe_buffer_unmap(dev->pipe, x);
   }
   pthread_mutex_unlock(&dev->lock);
   return p ? true : (fail("buffer fill: %zu bytes at %zu out of range", size, off), false);
}

/* read bytes of a buffer once the GPU has finished writing them (indirect arguments) */
OP2MTL_API bool
op2mtl_buffer_read(op2mtl_device *dev, op2mtl_buffer *b, size_t off, size_t size, void *out)
{
   pthread_mutex_lock(&dev->lock);
   struct pipe_transfer *x = NULL;
   const uint8_t *p = map_range(dev, b, off, size, PIPE_MAP_READ, &x);
   if (p) {
      memcpy(out, p, size);
      pipe_buffer_unmap(dev->pipe, x);
   }
   pthread_mutex_unlock(&dev->lock);
   return p ? true : (fail("buffer read: %zu bytes at %zu out of range", size, off), false);
}

OP2MTL_API bool
op2mtl_buffer_to_texture(op2mtl_device *dev, op2mtl_buffer *b, size_t off, size_t bpr, op2mtl_texture *t,
                         uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
   if (!w || !h)
      return true;
   if (zs_refuse(t, "buffer to texture"))
      return false;
   if (op2mtl_buffer_to_texture_gpu(dev, b, off, bpr, t, level, x, y, w, h))
      return true;
   size_t len = bpr * (h - 1) + (size_t)util_format_get_stride(t->res->format, w);
   pthread_mutex_lock(&dev->lock);
   struct pipe_transfer *xs = NULL;
   const uint8_t *s = map_range(dev, b, off, len, PIPE_MAP_READ, &xs);
   if (s) {
      dev->pipe->texture_subdata(dev->pipe, t->res, level + t->base, PIPE_MAP_WRITE,
                                 &(struct pipe_box){ .x = (int)x, .y = (int)y, .z = (int)t->layer, .width = (int)w,
                                                     .height = (int)h, .depth = 1 },
                                 s, (unsigned)bpr, (unsigned)(bpr * h));
      pipe_buffer_unmap(dev->pipe, xs);
   }
   pthread_mutex_unlock(&dev->lock);
   return s ? true : (fail("buffer to texture: %zu bytes at %zu out of range", len, off), false);
}

OP2MTL_API bool
op2mtl_texture_to_buffer(op2mtl_device *dev, op2mtl_texture *t, uint32_t level, uint32_t x, uint32_t y, uint32_t w,
                         uint32_t h, op2mtl_buffer *b, size_t off, size_t bpr)
{
   if (!w || !h)
      return true;
   if (zs_refuse(t, "texture to buffer"))
      return false;
   if (op2mtl_texture_to_buffer_gpu(dev, t, level, x, y, w, h, b, off, bpr))
      return true;
   size_t row = (size_t)util_format_get_stride(t->res->format, w);
   size_t len = bpr * (h - 1) + row;
   pthread_mutex_lock(&dev->lock);
   struct pipe_transfer *xt = NULL, *xb = NULL;
   const uint8_t *s = dev->pipe->texture_map(dev->pipe, t->res, level + t->base, PIPE_MAP_READ,
      &(struct pipe_box){ .x = (int)x, .y = (int)y, .z = (int)t->layer, .width = (int)w, .height = (int)h, .depth = 1 },
      &xt);
   uint8_t *d = s ? map_range(dev, b, off, len, PIPE_MAP_WRITE, &xb) : NULL;
   if (d) {
      unsigned rows = util_format_get_nblocksy(t->res->format, h);
      for (unsigned r = 0; r < rows; r++)
         memcpy(d + r * bpr, s + r * xt->stride, MIN2(row, bpr));
   }
   if (xb)
      pipe_buffer_unmap(dev->pipe, xb);
   if (xt)
      dev->pipe->texture_unmap(dev->pipe, xt);
   pthread_mutex_unlock(&dev->lock);
   return d ? true : (fail("texture to buffer: %s", s ? "the buffer range is out of range" : "texture not readable"),
                      false);
}

/* generateMipmapsForTexture: levels 1.. from level 0, linear, on the GPU (u_gen_mipmap: one blit per level) */
OP2MTL_API bool
op2mtl_texture_generate_mipmaps(op2mtl_device *dev, op2mtl_texture *t)
{
   if (!t || t->base >= t->res->last_level)
      return true;
   pthread_mutex_lock(&dev->lock);
   bool ok = !dev->in_pass &&
             util_gen_mipmap(dev->pipe, t->res, t->res->format, t->base, t->res->last_level, t->layer,
                             t->layer + t->layers - 1, PIPE_TEX_FILTER_LINEAR);
   pthread_mutex_unlock(&dev->lock);
   return ok ? true : (fail("mipmaps: %s %ux%u, %u levels: not generated%s", util_format_short_name(t->res->format),
                            t->w, t->h, t->res->last_level + 1, dev->in_pass ? " (inside a render pass)" : ""), false);
}

OP2MTL_API void
op2mtl_texture_free(op2mtl_texture *t)
{
   if (!t)
      return;
   op2mtl_device *dev = t->dev;
   pthread_mutex_lock(&dev->lock);
   for (unsigned s = 0; s < STAGES; s++)
      for (unsigned i = 0; i < MAX_TEX; i++)
         if (dev->tex[s][i] == t)
            dev->tex[s][i] = NULL;
   if (dev->att0 == t)
      dev->att0 = NULL;
   for (unsigned i = 0; i < OP2MTL_MAX_COLOR; i++)
      if (dev->att[i] == t)
         dev->att[i] = NULL;
   pipe_sampler_view_reference(&t->view, NULL);
   pipe_sampler_view_reference(&t->array_view, NULL);
   pipe_surface_reference(&t->surf, NULL);
   pipe_resource_reference(&t->res, NULL);
   pthread_mutex_unlock(&dev->lock);
   FREE(t);
}

/* -- samplers ----------------------------------------------------------------------------------------- */

OP2MTL_API op2mtl_sampler *
op2mtl_sampler_new(op2mtl_device *dev, const struct op2mtl_sampler_desc *d)
{
   op2mtl_sampler *s = CALLOC_STRUCT(op2mtl_sampler);
   s->dev = dev;
   pthread_mutex_lock(&dev->lock);
   s->st = (struct pipe_sampler_state){
      .wrap_s = wrap_mode(d->s), .wrap_t = wrap_mode(d->t), .wrap_r = wrap_mode(d->r),
      .min_img_filter = d->min_filter ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
      .mag_img_filter = d->mag_filter ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
      .min_mip_filter = d->mip_filter == 2 ? PIPE_TEX_MIPFILTER_LINEAR :
                        d->mip_filter == 1 ? PIPE_TEX_MIPFILTER_NEAREST : PIPE_TEX_MIPFILTER_NONE,
      .unnormalized_coords = !d->normalized,
      .min_lod = d->lod_min, .max_lod = d->lod_max > 0 ? d->lod_max : 1000.0f,
   };
   s->cso = dev->pipe->create_sampler_state(dev->pipe, &s->st);
   pthread_mutex_unlock(&dev->lock);
   return s;
}

/* The sampler with a binding's own level-of-detail range in place of its descriptor's (Metal's
 * set{Vertex,Fragment,}SamplerState:lodMinClamp:lodMaxClamp:atIndex:). fd4 writes MIN_LOD / MAX_LOD into
 * TEX_SAMP_1 when the sampler is mipmapped (fd4_texture.c). Made once per range, at most four ranges a sampler, and
 * freed with it; the sampler itself when the range is its own or there is no room. */
OP2MTL_API op2mtl_sampler *
op2mtl_sampler_lod(op2mtl_sampler *s, float lo, float hi)
{
   if (!s)
      return NULL;
   if (!(hi > 0) || hi > 1000.0f)
      hi = 1000.0f;
   if (!(lo > 0))
      lo = 0;
   if (lo == s->st.min_lod && hi == s->st.max_lod)
      return s;
   op2mtl_device *dev = s->dev;
   pthread_mutex_lock(&dev->lock);
   op2mtl_sampler *r = s;
   for (unsigned i = 0; i < ARRAY_SIZE(s->lod); i++) {
      if (s->lod[i] && s->lod[i]->st.min_lod == lo && s->lod[i]->st.max_lod == hi) {
         r = s->lod[i];
         break;
      }
      if (!s->lod[i]) {
         op2mtl_sampler *c = CALLOC_STRUCT(op2mtl_sampler);
         if (!c)
            break;
         c->dev = dev;
         c->st = s->st;
         c->st.min_lod = lo;
         c->st.max_lod = hi;
         c->cso = dev->pipe->create_sampler_state(dev->pipe, &c->st);
         if (!c->cso) {
            FREE(c);
            break;
         }
         r = s->lod[i] = c;
         break;
      }
   }
   pthread_mutex_unlock(&dev->lock);
   return r;
}

OP2MTL_API void
op2mtl_sampler_free(op2mtl_sampler *s)
{
   if (!s)
      return;
   for (unsigned i = 0; i < ARRAY_SIZE(s->lod); i++)
      op2mtl_sampler_free(s->lod[i]);
   op2mtl_device *dev = s->dev;
   pthread_mutex_lock(&dev->lock);
   for (unsigned st = 0; st < STAGES; st++)
      for (unsigned i = 0; i < MAX_TEX; i++)
         if (dev->smp[st][i] == s)
            dev->smp[st][i] = NULL;
   sampler_state_delete(dev, s->cso);
   pthread_mutex_unlock(&dev->lock);
   FREE(s);
}

/* -- a render pass ------------------------------------------------------------------------------------ */

static void
set_full_viewport(op2mtl_device *dev)
{
   double w = dev->fb.width, h = dev->fb.height;
   /* Metal: origin top left, NDC y up, z in [0, 1] (clip_halfz): air_run's negative y scale */
   dev->vp = (struct pipe_viewport_state){
      .scale = { (float)(w / 2), (float)(-h / 2), 1.0f },
      .translate = { (float)(w / 2), (float)(h / 2), 0.0f },
   };
   dev->scissor_on = false;
}

/* the pass's depth/stencil buffer and which halves of it are attached; NULL (and why, in the log) without one */
static struct pipe_surface *
pass_depth(op2mtl_device *dev, const struct op2mtl_pass_depth *zs, unsigned *has, op2mtl_texture **tex)
{
   static unsigned said;
   op2mtl_texture *d = zs->depth, *s = zs->stencil, *t = d ? d : s;
   if (!t || dev->no_depth)
      return NULL;
   if (!t->surf || !(t->res->bind & PIPE_BIND_DEPTH_STENCIL) || !zs_surface_ok(t->surf)) {
      if (said++ < 10)
         say("depth: %ux%u %s level %u layer %u cannot be a depth buffer: the pass draws without", t->w, t->h,
             util_format_short_name(t->res->format), t->base, t->layer);
      return NULL;
   }
   *has = d && util_format_has_depth(util_format_description(t->res->format)) ? ZS_DEPTH : 0;
   if (s && s->res == t->res && s->base == t->base && s->layer == t->layer &&
       util_format_has_stencil(util_format_description(t->res->format)))
      *has |= ZS_STENCIL;
   else if (s && said++ < 10)
      say("depth: stencil in another texture than depth (%s, %s): the pass draws without stencil",
          util_format_short_name(t->res->format), util_format_short_name(s->res->format));
   *tex = t;
   return t->surf;
}

static bool
pass_begin(op2mtl_device *dev, const struct op2mtl_pass_attachment color[OP2MTL_MAX_COLOR],
           const struct op2mtl_pass_depth *zs)
{
   pthread_mutex_lock(&dev->lock);
   struct pipe_framebuffer_state fb = { 0 };
   unsigned w = ~0u, h = ~0u;
   memset(dev->att, 0, sizeof dev->att);
   for (unsigned i = 0; i < (dev->solid_rt ? 1u : OP2MTL_MAX_COLOR); i++) {
      op2mtl_texture *t = color[i].texture;
      if (!t)
         continue;
      if (!t->surf) {
         pthread_mutex_unlock(&dev->lock);
         return fail("pass: colour attachment %u is not a render target texture", i), false;
      }
      fb.cbufs[i] = t->surf;
      dev->att[i] = t;
      if (i == 0)
         dev->att0 = t;
      fb.nr_cbufs = i + 1;
      w = MIN2(w, t->w);
      h = MIN2(h, t->h);
   }
   unsigned zs_has = 0;
   if (zs) {
      op2mtl_texture *t = NULL;
      fb.zsbuf = pass_depth(dev, zs, &zs_has, &t);
      if (t) {
         w = MIN2(w, t->w);
         h = MIN2(h, t->h);
      }
   }
   if (!fb.nr_cbufs && !fb.zsbuf) {
      pthread_mutex_unlock(&dev->lock);
      return fail("pass: no colour attachment"), false;
   }
   fb.width = (uint16_t)w;
   fb.height = (uint16_t)h;
   /* 2026-12-07: draws into backboardd's 1080x1920 targets never saw a framebuffer >= 1000 wide: which attachment
    * makes the pass smaller than colour 0? The first 30 passes whose attachments differ or whose colour 0 is large. */
   {
      bool differ = false, big = color[0].texture && color[0].texture->w >= 1000;
      for (unsigned i = 0; i < OP2MTL_MAX_COLOR; i++)
         if (color[i].texture && (color[i].texture->w != w || color[i].texture->h != h))
            differ = true;
      if ((differ || big) && dev->big_passes < 30) {
         char a[4][24] = { "-", "-", "-", "-" };
         for (unsigned i = 0; i < OP2MTL_MAX_COLOR; i++)
            if (color[i].texture)
               snprintf(a[i], sizeof a[i], "%ux%u%s", color[i].texture->w, color[i].texture->h,
                        color[i].load_action == 2 ? "c" : "");
         say("pass %u: fb %ux%u att %s %s %s %s", ++dev->big_passes, w, h, a[0], a[1], a[2], a[3]);
      }
   }
   dev->fb = fb;
   dev->pipe->set_framebuffer_state(dev->pipe, &fb);
   if (dev->blend_color_set) {
      dev->pipe->set_blend_color(dev->pipe, &(struct pipe_blend_color){ 0 });
      dev->blend_color_set = false;
   }
   for (unsigned i = 0; i < OP2MTL_MAX_COLOR; i++) {
      if (!color[i].texture || color[i].load_action != 2)
         continue;
      union pipe_color_union c = { .f = { (float)color[i].clear[0], (float)color[i].clear[1],
                                          (float)color[i].clear[2], (float)color[i].clear[3] } };
      if (dev->solid && i == 0)   /* metal=163+: colour 0 cleared to opaque green, a marker the draws' magenta can cover */
         c = (union pipe_color_union){ .f = { 0.0f, 1.0f, 0.0f, 1.0f } };
      /* 2026-12-17: clear_render_target sets a framebuffer of its own, so each clear was a GPU job of its own, with the
       * pass flushed around it (Flappy Bird: 602 jobs for 301 frames). pipe->clear draws the same rectangle, same colour,
       * same surface, as the first draw of the pass's job, as the depth clear below does. With several attachments
       * (every backboardd pass has a memoryless colour 1) the clear's blend state writes only attachment i: its
       * colour mask is 0 for the others. Not an integer format (the colour is floats). OP2MTL_CLEARJOB: the old way. */
      if (!dev->clear_job && !util_format_is_pure_integer(color[i].texture->surf->format)) {
         dev->pipe->clear(dev->pipe, PIPE_CLEAR_COLOR0 << i, NULL, &c, 0.0, 0);
         dev->clears_in++;
      } else {
         dev->pipe->clear_render_target(dev->pipe, color[i].texture->surf, &c, 0, 0, w, h, false);
         dev->clears_own++;
      }
   }
   set_full_viewport(dev);
   /* nothing of the depth and rasterizer state carries over from another pass */
   dev->zs_has = zs_has;
   dev->depth = NULL;
   dev->stencil_ref = (struct pipe_stencil_ref){ 0 };
   dev->raster_set = false;
   memset(&dev->raster, 0, sizeof dev->raster);
   if (fb.zsbuf) {
      /* the depth clear is a draw of the pass's own GPU job (so is a single colour clear, above); in sysmem a load or
       * a store is nothing to do: the buffer is the texture */
      unsigned clear = ((zs_has & ZS_DEPTH) && zs->depth_load == 2 ? PIPE_CLEAR_DEPTH : 0) |
                       ((zs_has & ZS_STENCIL) && zs->stencil_load == 2 ? PIPE_CLEAR_STENCIL : 0);
      double depth = CLAMP(zs->clear_depth, 0.0, 1.0);
      static const union pipe_color_union none;
      if (clear)
         dev->pipe->clear(dev->pipe, clear, NULL, &none, depth, zs->clear_stencil & 0xff);
      dev->zs_draws = 0;
      dev->zs_clear = clear & PIPE_CLEAR_DEPTH ? depth : -1.0;
      if (++dev->zs_passes <= 8)
         say("depth: pass %u %ux%u %s%s%s clear%s%s %.3f/%u", dev->zs_passes, w, h,
             util_format_short_name(fb.zsbuf->format), zs_has & ZS_DEPTH ? " d" : "", zs_has & ZS_STENCIL ? " s" : "",
             clear & PIPE_CLEAR_DEPTH ? " d" : "", clear & PIPE_CLEAR_STENCIL ? " s" : "", depth, zs->clear_stencil);
   }
   dev->in_pass = true;
   dev->passes++;
   pthread_mutex_unlock(&dev->lock);
   return true;
}

OP2MTL_API bool
op2mtl_pass_begin(op2mtl_device *dev, const struct op2mtl_pass_attachment color[OP2MTL_MAX_COLOR])
{
   return pass_begin(dev, color, NULL);
}

OP2MTL_API bool
op2mtl_pass_begin_depth(op2mtl_device *dev, const struct op2mtl_pass_attachment color[OP2MTL_MAX_COLOR],
                        const struct op2mtl_pass_depth *zs)
{
   return pass_begin(dev, color, zs);
}

/* -- depth, stencil and rasterizer state (2026-12-14) ----------------------------------------------------------- *
 * bind_for_draw binds every state for every draw, so there is nothing to compare here; what it binds comes from
 * dev->dsa and dev->rast[], as always, unless the pass has a depth buffer or the encoder set something else. */

static struct pipe_stencil_state
stencil_face(const struct op2mtl_stencil_face *f)
{
   static const uint8_t op[8] = { PIPE_STENCIL_OP_KEEP, PIPE_STENCIL_OP_ZERO, PIPE_STENCIL_OP_REPLACE,
                                  PIPE_STENCIL_OP_INCR, PIPE_STENCIL_OP_DECR, PIPE_STENCIL_OP_INVERT,
                                  PIPE_STENCIL_OP_INCR_WRAP, PIPE_STENCIL_OP_DECR_WRAP };   /* MTLStencilOperation */
   return (struct pipe_stencil_state){
      .enabled = 1, .func = f->compare & 7,   /* MTLCompareFunction and PIPE_FUNC_x are the same numbers */
      .fail_op = op[f->fail & 7], .zfail_op = op[f->depth_fail & 7], .zpass_op = op[f->pass & 7],
      .valuemask = f->read_mask & 0xff, .writemask = f->write_mask & 0xff,
   };
}

static bool
stencil_idle(const struct op2mtl_stencil_face *f)   /* always passes, keeps everything: Metal's default */
{
   return (f->compare & 7) == PIPE_FUNC_ALWAYS && !f->fail && !f->depth_fail && !f->pass;
}

OP2MTL_API op2mtl_depth_state *
op2mtl_depth_state_new(op2mtl_device *dev, const struct op2mtl_depth_desc *d)
{
   op2mtl_depth_state *s = CALLOC_STRUCT(op2mtl_depth_state);
   s->dev = dev;
   if ((d->compare & 7) != PIPE_FUNC_ALWAYS || d->write) {
      s->st.depth_enabled = 1;
      s->st.depth_func = d->compare & 7;
      s->st.depth_writemask = d->write;
   }
   if (!stencil_idle(&d->front) || !stencil_idle(&d->back)) {
      s->st.stencil[0] = stencil_face(&d->front);
      s->st.stencil[1] = stencil_face(&d->back);
   }
   return s;
}

OP2MTL_API void
op2mtl_depth_state_free(op2mtl_depth_state *s)
{
   if (!s)
      return;
   op2mtl_device *dev = s->dev;
   pthread_mutex_lock(&dev->lock);
   if (dev->depth == s)
      dev->depth = NULL;
   for (unsigned i = 0; i < 4; i++)
      if (s->cso[i]) {
         /* it may be the one bound: the next draw binds its own again */
         dev->pipe->bind_depth_stencil_alpha_state(dev->pipe, dev->dsa);
         dev->pipe->delete_depth_stencil_alpha_state(dev->pipe, s->cso[i]);
      }
   pthread_mutex_unlock(&dev->lock);
   FREE(s);
}

OP2MTL_API void
op2mtl_set_depth_state(op2mtl_device *dev, op2mtl_depth_state *s)
{
   pthread_mutex_lock(&dev->lock);
   dev->depth = s;
   pthread_mutex_unlock(&dev->lock);
}

OP2MTL_API void
op2mtl_set_stencil_ref(op2mtl_device *dev, uint32_t front, uint32_t back)
{
   pthread_mutex_lock(&dev->lock);
   dev->stencil_ref = (struct pipe_stencil_ref){ .ref_value = { (uint8_t)front, (uint8_t)back } };
   pthread_mutex_unlock(&dev->lock);
}

/*
 * Occlusion queries (2026-12-18, SystemCheck metal.occlusion): Gallium's PIPE_QUERY_OCCLUSION_COUNTER, which fd4 counts
 * with the RB's sample counter (fd4_query.c: RB_SAMPLE_COUNT_CONTROL, a ZPASS_DONE event, a point draw of no vertices;
 * fd_hw_query, also in sysmem: query_prepare_tile(batch, 0)). OP2Metal turns setVisibilityResultMode:offset: into
 * these and writes the counts into the pass's visibility buffer when the pass ends. OP2MTL_NOOCCLUSION: none (NULL).
 */
OP2MTL_API void *
op2mtl_occlusion_begin(op2mtl_device *dev) in_dt
{
   static int off = -1;
   if (off < 0)
      off = getenv("OP2MTL_NOOCCLUSION") != NULL;
   if (off || !dev->in_pass)
      return NULL;
   pthread_mutex_lock(&dev->lock);
   struct pipe_query *q = dev->pipe->create_query(dev->pipe, PIPE_QUERY_OCCLUSION_COUNTER, 0);
   if (q && !dev->pipe->begin_query(dev->pipe, q)) {
      dev->pipe->destroy_query(dev->pipe, q);
      q = NULL;
   }
   /* fd_hw keeps one counter sample per batch until a draw with FD_DIRTY_QUERY clears it (fd_hw_query_update_batch),
    * and begin/end_query do not set it: every query after the first took the same stale sample and counted 0
    * (2026-12-18 22:44: 2016, 0, 0, 0 for 4096, 0, nonzero) */
   if (q)
      fd_context_dirty(fd_context(dev->pipe), FD_DIRTY_QUERY);
   pthread_mutex_unlock(&dev->lock);
   static unsigned said;
   if (said++ < 3)
      say("occlusion: query %s", q ? "begun" : "refused by the driver");
   return q;
}

OP2MTL_API void
op2mtl_occlusion_end(op2mtl_device *dev, void *q) in_dt
{
   if (!q)
      return;
   pthread_mutex_lock(&dev->lock);
   dev->pipe->end_query(dev->pipe, (struct pipe_query *)q);
   fd_context_dirty(fd_context(dev->pipe), FD_DIRTY_QUERY);   /* (see op2mtl_occlusion_begin) */
   pthread_mutex_unlock(&dev->lock);
}

OP2MTL_API bool
op2mtl_occlusion_result(op2mtl_device *dev, void *q, uint64_t *count)
{
   if (!q)
      return false;
   union pipe_query_result r = { 0 };
   pthread_mutex_lock(&dev->lock);
   bool ok = dev->pipe->get_query_result(dev->pipe, (struct pipe_query *)q, true, &r);
   dev->pipe->destroy_query(dev->pipe, (struct pipe_query *)q);
   pthread_mutex_unlock(&dev->lock);
   *count = ok ? r.u64 : 0;
   return ok;
}

OP2MTL_API void
op2mtl_set_raster(op2mtl_device *dev, const struct op2mtl_raster *r)
{
   static const struct op2mtl_raster none;
   pthread_mutex_lock(&dev->lock);
   dev->raster = *r;
   dev->raster_set = memcmp(r, &none, sizeof none) != 0;
   pthread_mutex_unlock(&dev->lock);
}

/* the depth/stencil state of a draw in a pass with a depth buffer. A half the pass did not attach tests nothing: fd4
 * would test against a buffer that is not there. */
static void *
depth_cso(op2mtl_device *dev)
{
   op2mtl_depth_state *s = dev->depth;
   unsigned has = dev->zs_has;
   if (!s || !has)
      return dev->dsa;
   if (!s->cso[has]) {
      struct pipe_depth_stencil_alpha_state st = s->st;
      if (!(has & ZS_DEPTH))
         st.depth_enabled = st.depth_writemask = st.depth_func = 0;
      if (!(has & ZS_STENCIL))
         memset(st.stencil, 0, sizeof st.stencil);
      s->cso[has] = dev->pipe->create_depth_stencil_alpha_state(dev->pipe, &st);
      if (!s->cso[has])
         return dev->dsa;
   }
   if ((has & ZS_STENCIL) && s->st.stencil[0].enabled)
      dev->pipe->set_stencil_ref(dev->pipe, dev->stencil_ref);
   dev->zs_draws += (has & ZS_DEPTH) && s->st.depth_enabled;
   return s->cso[has];
}

/* dev->rast[scissor_on] with the encoder's culling, winding, clip mode and bias, and the pipeline's clip planes: the 32
 * last combinations are kept */
static void *
raster_cso(op2mtl_device *dev, uint8_t clip)
{
   const struct op2mtl_raster *r = &dev->raster;
   struct pipe_context *pipe = dev->pipe;
   unsigned i;
   for (i = 0; i < ARRAY_SIZE(dev->rast_cache) && dev->rast_cache[i].cso; i++)
      if (dev->rast_cache[i].scissor == dev->scissor_on && dev->rast_cache[i].clip == clip &&
          !memcmp(&dev->rast_cache[i].key, r, sizeof *r))
         return dev->rast_cache[i].cso;
   if (i == ARRAY_SIZE(dev->rast_cache)) {
      i = dev->rast_next++ % ARRAY_SIZE(dev->rast_cache);
      pipe->bind_rasterizer_state(pipe, dev->rast[0]);   /* the one that goes may be bound */
      pipe->delete_rasterizer_state(pipe, dev->rast_cache[i].cso);
      dev->rast_cache[i].cso = NULL;
   }
   bool bias = r->bias != 0.0f || r->slope != 0.0f;
   dev->rast_cache[i].cso = pipe->create_rasterizer_state(pipe, &(struct pipe_rasterizer_state){
      /* Gallium's faces are as seen on a target whose row 0 is the top one, with our negative viewport y: Metal's */
      .cull_face = r->cull == 1 ? PIPE_FACE_FRONT : r->cull == 2 ? PIPE_FACE_BACK : PIPE_FACE_NONE,
      .front_ccw = r->winding == 1,
      .depth_clip_near = r->clip != 1, .depth_clip_far = r->clip != 1,
      .offset_tri = bias, .offset_units = r->bias, .offset_scale = r->slope, .offset_clamp = r->clamp,
      /* the rest as dev->rast[] (op2mtl_device_open) */
      .half_pixel_center = 1, .bottom_edge_rule = 1, .clip_halfz = 1, .scissor = dev->scissor_on,
      .flatshade_first = 1, .line_width = 1.0f, .point_size = 1.0f, .point_size_per_vertex = 1,
      .clip_plane_enable = clip,
   });
   if (!dev->rast_cache[i].cso)
      return dev->rast[dev->scissor_on];
   dev->rast_cache[i].key = *r;
   dev->rast_cache[i].scissor = dev->scissor_on;
   dev->rast_cache[i].clip = clip;
   return dev->rast_cache[i].cso;
}

/*
 * Did the GPU write the depth buffer in memory? (2026-12-14, see depth_sysmem_prep: nobody has rendered depth on an A4xx
 * without GMEM in Mesa.) After the first 3 passes whose draws tested depth, 25 pixels are read back; this ends the GPU
 * job and waits for it. All of them at the clear value after draws that wrote depth: it did not.
 */
static void
depth_probe(op2mtl_device *dev)
{
   if (!dev->zs_draws || dev->zs_probes >= 3)
      return;
   dev->zs_probes++;
   struct pipe_surface *zs = dev->fb.zsbuf;
   float lo = 2.0f, hi = -1.0f;
   unsigned other = 0, read = 0;
   for (unsigned i = 0; i < 25; i++) {
      struct pipe_box box = { .x = (int)(dev->fb.width * (2 * (i % 5) + 1) / 10),
                              .y = (int)(dev->fb.height * (2 * (i / 5) + 1) / 10),
                              .z = (int)zs->u.tex.first_layer, .width = 1, .height = 1, .depth = 1 };
      struct pipe_transfer *xfer = NULL;
      const void *p = dev->pipe->texture_map(dev->pipe, zs->texture, zs->u.tex.level, PIPE_MAP_READ, &box, &xfer);
      if (!p)
         continue;
      float z = 0.0f;
      util_format_unpack_z_float(zs->format, &z, p, 1);
      dev->pipe->texture_unmap(dev->pipe, xfer);
      lo = MIN2(lo, z);
      hi = MAX2(hi, z);
      other += z - (float)dev->zs_clear > 1e-5f || (float)dev->zs_clear - z > 1e-5f;
      read++;
   }
   say("depth: pass %u read back after %u draws: %.5f..%.5f, %u of %u not the clear value (%.3f)", dev->zs_passes,
       dev->zs_draws, lo, hi, other, read, dev->zs_clear);
}

OP2MTL_API void
op2mtl_set_pipeline(op2mtl_device *dev, op2mtl_pipeline *p)
{
   pthread_mutex_lock(&dev->lock);
   dev->pipeline = p;
   pthread_mutex_unlock(&dev->lock);
}

OP2MTL_API void
op2mtl_set_viewport(op2mtl_device *dev, double x, double y, double w, double h, double zn, double zf)
{
   pthread_mutex_lock(&dev->lock);
   dev->vp = (struct pipe_viewport_state){
      .scale = { (float)(w / 2), (float)(-h / 2), (float)(zf - zn) },
      .translate = { (float)(x + w / 2), (float)(y + h / 2), (float)zn },
   };
   pthread_mutex_unlock(&dev->lock);
}

OP2MTL_API void
op2mtl_set_scissor(op2mtl_device *dev, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
   pthread_mutex_lock(&dev->lock);
   dev->scissor = (struct pipe_scissor_state){
      .minx = (uint16_t)MIN2(x, dev->fb.width), .miny = (uint16_t)MIN2(y, dev->fb.height),
      .maxx = (uint16_t)MIN2(x + w, dev->fb.width), .maxy = (uint16_t)MIN2(y + h, dev->fb.height),
   };
   dev->scissor_on = true;
   pthread_mutex_unlock(&dev->lock);
}

static void
binding_clear_bytes(struct binding *b)
{
   pipe_resource_reference(&b->bytes, NULL);
   b->bytes_len = 0;
}

OP2MTL_API void
op2mtl_set_buffer(op2mtl_device *dev, unsigned stage, unsigned index, op2mtl_buffer *buf, size_t offset)
{
   if (stage >= STAGES || index >= OP2MTL_MAX_BUFFERS)
      return;
   pthread_mutex_lock(&dev->lock);
   struct binding *b = &dev->bind[stage][index];
   binding_clear_bytes(b);
   b->buf = buf;
   b->offset = offset;
   pthread_mutex_unlock(&dev->lock);
}

OP2MTL_API void
op2mtl_set_buffer_offset(op2mtl_device *dev, unsigned stage, unsigned index, size_t offset)
{
   if (stage >= STAGES || index >= OP2MTL_MAX_BUFFERS)
      return;
   pthread_mutex_lock(&dev->lock);
   dev->bind[stage][index].offset = offset;
   pthread_mutex_unlock(&dev->lock);
}

OP2MTL_API void
op2mtl_set_bytes(op2mtl_device *dev, unsigned stage, unsigned index, const void *bytes, size_t len)
{
   if (stage >= STAGES || index >= OP2MTL_MAX_BUFFERS || !len)
      return;
   pthread_mutex_lock(&dev->lock);
   struct binding *b = &dev->bind[stage][index];
   binding_clear_bytes(b);
   b->buf = NULL;
   b->offset = 0;
   /*
    * 2026-12-17: into the context's upload buffers (1 MiB each, a part of one per call), not a buffer of its own per
    * call. SystemCheck's metal.setbytes.many makes 2048 draws with two calls each in one pass; each call was a
    * 16 KiB GEM buffer that the batch kept until it was done, the kernel gives a process 2048 of them, and then
    * fd_bo_new_ring got none and SystemCheck crashed in fd_ringbuffer_sp_grow. The offset is 64-aligned, which
    * constant buffers need (caps->constant_buffer_offset_alignment); vertex and storage buffers take less.
    */
   unsigned off = 0;
   void *to = NULL;
   u_upload_alloc(dev->pipe->stream_uploader, 0, (unsigned)ALIGN(len, 16), 64, &off, &b->bytes, &to);
   if (b->bytes && to) {
      memcpy(to, bytes, len);
      memset((char *)to + len, 0, ALIGN(len, 16) - len);
      /* (freedreno has no persistent coherent maps: the write counts once the uploader lets go of its map) */
      u_upload_unmap(dev->pipe->stream_uploader);
      b->offset = off;
      b->bytes_len = len;
   } else {
      pipe_resource_reference(&b->bytes, NULL);
   }
   pthread_mutex_unlock(&dev->lock);
}

OP2MTL_API void
op2mtl_set_texture(op2mtl_device *dev, unsigned stage, unsigned index, op2mtl_texture *t)
{
   if (stage >= STAGES || index >= MAX_TEX)
      return;
   pthread_mutex_lock(&dev->lock);
   dev->tex[stage][index] = t;
   pthread_mutex_unlock(&dev->lock);
}

OP2MTL_API void
op2mtl_set_sampler(op2mtl_device *dev, unsigned stage, unsigned index, op2mtl_sampler *s)
{
   if (stage >= STAGES || index >= MAX_TEX)
      return;
   pthread_mutex_lock(&dev->lock);
   dev->smp[stage][index] = s;
   pthread_mutex_unlock(&dev->lock);
}

/* the resource behind a binding, and its usable size from the offset */
static struct pipe_resource *
binding_res(struct binding *b, size_t *size)
{
   if (b->bytes) {
      *size = b->bytes_len;
      return b->bytes;
   }
   if (b->buf) {
      *size = b->buf->size > b->offset ? b->buf->size - b->offset : 0;
      return b->buf->res;
   }
   *size = 0;
   return NULL;
}

/*
 * Framebuffer fetch (FABLE-REVIEW B1). CoreAnimation's uber fragment function reads the destination colour for its
 * programmable blends: 86 of the 162 constant sets backboardd asked for compile to `isamm ... s2en` (ir3's
 * txf_ms_fb), a texel fetch from a sampler slot ir3 appends after the function's own (ir3_compiler_nir.c: the slot is
 * so->num_samp at that point). On A6xx the driver binds the framebuffer there; the A4xx driver has no such code, so
 * the slot was unbound and those layers were blended against nothing (black boxes round text, layers missing).
 * Here: the slot gets a COPY of colour attachment 0, made before each draw of such a pipeline (the scissor rectangle
 * when one is set). A copy and not the attachment itself, because sampling a target being rendered has no defined
 * flush on A4xx; freedreno's resource tracking orders the copy after the draws before it.
 */
static void
pipeline_fb_info(op2mtl_device *dev, op2mtl_pipeline *p)
{
   p->fb_known = true;
   struct ir3_shader *sh = ir3_get_shader((struct ir3_shader_state *)p->fs);   /* waits for the compile */
   for (struct ir3_shader_variant *v = sh ? sh->variants : NULL; v; v = v->next) {
      if (v->binning_pass)
         continue;
      p->fb_read = v->fb_read;
      p->fb_count = (unsigned)MAX2(v->num_samp, 0);
      /* ir3 starts its count at the last texture the function uses, plus images (ir3_compiler_nir.c, "Find # of
       * samplers"), and gives each fetch the next slot */
      p->fb_first = BITSET_LAST_BIT(sh->nir->info.textures_used) + sh->nir->info.num_images;
      break;
   }
   if (p->fb_read && (p->fb_first >= p->fb_count || p->fb_count > MAX_TEX)) {
      say("pipeline: framebuffer fetch at samplers [%u, %u): not served", p->fb_first, p->fb_count);
      p->fb_read = false;
   }
   if (p->fb_read && !(dev->fb_said & (1u << p->fb_first))) {
      dev->fb_said |= 1u << p->fb_first;
      say("pipeline: a fragment function reads the framebuffer at sampler %u (of %u)%s", p->fb_first, p->fb_count,
          dev->no_fbfetch ? " (OP2MTL_NOFBFETCH: left unbound)" : "");
   }
}

/* the shadow holds what colour attachment 0 holds now, within the scissor; false = no fetch for this draw */
static bool
fb_shadow_update(op2mtl_device *dev)
{
   struct pipe_context *pipe = dev->pipe;
   struct pipe_surface *cb = dev->fb.cbufs[0];
   if (!cb || !cb->texture)
      return false;
   struct pipe_resource *rt = cb->texture;
   if (!dev->fb_shadow || dev->fb_shadow->width0 != rt->width0 || dev->fb_shadow->height0 != rt->height0 ||
       dev->fb_shadow->format != rt->format) {
      pipe_sampler_view_reference(&dev->fb_shadow_view, NULL);
      pipe_resource_reference(&dev->fb_shadow, NULL);
      dev->fb_shadow = dev->screen->resource_create(dev->screen, &(struct pipe_resource){
         .target = PIPE_TEXTURE_2D, .format = rt->format, .width0 = rt->width0, .height0 = rt->height0,
         .depth0 = 1, .array_size = 1, .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET });
      if (dev->fb_shadow) {
         struct pipe_sampler_view vt;
         u_sampler_view_default_template(&vt, dev->fb_shadow, dev->fb_shadow->format);
         dev->fb_shadow_view = pipe->create_sampler_view(pipe, dev->fb_shadow, &vt);
      }
      if (!dev->fb_shadow_view) {
         say("framebuffer fetch: no %ux%u %s shadow: the fetch reads nothing", rt->width0, rt->height0,
             util_format_short_name(rt->format));
         pipe_resource_reference(&dev->fb_shadow, NULL);
         return false;
      }
      say("framebuffer fetch: shadow %ux%u %s", rt->width0, rt->height0, util_format_short_name(rt->format));
   }
   struct pipe_box box = { .width = (int)dev->fb.width, .height = (int)dev->fb.height, .depth = 1 };
   if (dev->scissor_on) {
      box.x = dev->scissor.minx;
      box.y = dev->scissor.miny;
      box.width = (int)dev->scissor.maxx - (int)dev->scissor.minx;
      box.height = (int)dev->scissor.maxy - (int)dev->scissor.miny;
   }
   if (box.width <= 0 || box.height <= 0)
      return true;   /* nothing can be drawn, so nothing is read */
   pipe->resource_copy_region(pipe, dev->fb_shadow, 0, (unsigned)box.x, (unsigned)box.y, 0, rt, 0, &box);
   dev->fb_draws++;
   dev->fb_pixels += (uint64_t)box.width * (uint64_t)box.height;
   if (dev->fb_draws == 1 || dev->fb_draws % 2000 == 0)
      say("framebuffer fetch: %llu draws so far, %llu Mpixel copied", (unsigned long long)dev->fb_draws,
          (unsigned long long)(dev->fb_pixels >> 20));
   return true;
}

/* which attachment the pipeline's fetch reads at texture slot i, or -1 */
static int
fb_attachment_at(const op2mtl_pipeline *p, unsigned i)
{
   for (unsigned k = 0; k < OP2MTL_MAX_COLOR; k++)
      if (p->fb_slot[k] == (int)i)
         return (int)k;
   return -1;
}

/* everything the current pipeline reads, bound; fails (by name) on a binding it needs and does not have */
static bool
bind_for_draw(op2mtl_device *dev)
{
   struct pipe_context *pipe = dev->pipe;
   op2mtl_pipeline *p = dev->pipeline;
   if (!dev->in_pass)
      return fail("draw: outside a render pass"), false;
   if (!p)
      return fail("draw: no render pipeline state"), false;
   /* first, before any state of this draw is bound: the copy is a draw of its own that saves and restores state */
   if (!p->fb_known)
      pipeline_fb_info(dev, p);
   if (p->fb_read && !(dev->fb_said & (1u << p->fb_first))) {
      dev->fb_said |= 1u << p->fb_first;
      say("pipeline: a fragment function reads the framebuffer: a texel fetch from slot %u%s", p->fb_first,
          dev->no_fbfetch ? " (OP2MTL_NOFBFETCH: left unbound)" : "");
   }
   /*
    * The fetch reads the target in place by default: on fd4 rendering is sysmem, so after a texture barrier (a flush
    * on freedreno) the target's memory holds everything drawn before this draw, and each fragment reads its own
    * pixel before writing it, which is what Metal's fetch promises. The shadow copy (OP2MTL_FBCOPY) goes through
    * Mesa's 3D blitter in the middle of the pass, and rounds fable-16/17 hung the GPU on nearly every commit with it.
    */
   bool fetch = false;
   struct pipe_sampler_view *fetch_view = NULL;
   if (p->fb_read && !dev->no_fbfetch) {
      if (dev->fb_copy) {
         fetch = fb_shadow_update(dev);
         fetch_view = dev->fb_shadow_view;
      } else if (dev->att0 && dev->att0->view && dev->fb.cbufs[0] == dev->att0->surf) {
         dev->pipe->texture_barrier(dev->pipe, PIPE_TEXTURE_BARRIER_FRAMEBUFFER);
         fetch = true;
         fetch_view = dev->att0->view;
         if (++dev->fb_draws == 1 || dev->fb_draws % 2000 == 0)
            say("framebuffer fetch: %llu draws so far (in place)", (unsigned long long)dev->fb_draws);
      }
   }

   pipe->bind_vs_state(pipe, p->vs);
   pipe->bind_fs_state(pipe, p->fs);
   pipe->bind_blend_state(pipe, dev->solid_rt && dev->blend_plain ? dev->blend_plain : p->blend);
   pipe->bind_depth_stencil_alpha_state(pipe, dev->zs_has ? depth_cso(dev) : dev->dsa);
   if (dev->solid) {
      /* the bisection (metal=163): whatever CA set, the whole target, no scissor, no near/far clip */
      double w = dev->fb.width, h = dev->fb.height;
      struct pipe_viewport_state full = {
         .scale = { (float)(w / 2), (float)(-h / 2), 1.0f },
         .translate = { (float)(w / 2), (float)(h / 2), 0.0f },
      };
      pipe->bind_rasterizer_state(pipe, dev->rast[2]);
      pipe->set_viewport_states(pipe, 0, 1, &full);
   } else {
      pipe->bind_rasterizer_state(pipe, dev->raster_set || p->clip_mask ? raster_cso(dev, p->clip_mask)
                                                                        : dev->rast[dev->scissor_on]);
      pipe->set_viewport_states(pipe, 0, 1, &dev->vp);
      if (dev->scissor_on)
         pipe->set_scissor_states(pipe, 0, 1, &dev->scissor);
   }
   pipe->bind_vertex_elements_state(pipe, p->velems);

   struct pipe_vertex_buffer vb[OP2MTL_MAX_BUFFERS];
   memset(vb, 0, sizeof vb);
   for (unsigned s = 0; s < p->num_vb; s++) {
      if (p->vb_metal[s] == VB_ZERO) {
         pipe_resource_reference(&vb[s].buffer.resource, dev->zero_vb);
         continue;
      }
      struct binding *b = &dev->bind[0][p->vb_metal[s]];
      size_t size;
      struct pipe_resource *res = binding_res(b, &size);
      if (!res)
         return fail("draw: vertex buffer %d (stage-in) is not bound", p->vb_metal[s]), false;
      pipe_resource_reference(&vb[s].buffer.resource, res);   /* set_vertex_buffers takes the reference */
      vb[s].buffer_offset = (unsigned)b->offset;
   }
   pipe->set_vertex_buffers(pipe, p->num_vb, vb);

   for (unsigned st = 0; st < RSTAGES; st++) {
      enum pipe_shader_type ps = st == 0 ? PIPE_SHADER_VERTEX : PIPE_SHADER_FRAGMENT;
      u_foreach_bit(i, p->ubo[st]) {
         struct binding *b = &dev->bind[st][i];
         size_t size;
         struct pipe_resource *res = binding_res(b, &size);
         if (!res && dev->zero_ubo) {
            /* Metal leaves an unbound buffer undefined and CA relies on it for reads its specialisation never
             * uses (SpringBoard: vertex buffer 3): zeros, said once per stage and index */
            if (!(dev->zero_ubo_said[st] & (1u << i))) {
               dev->zero_ubo_said[st] |= 1u << i;
               say("draw: %s constant buffer %u is not bound: it reads zeros", st ? "fragment" : "vertex", i);
            }
            res = dev->zero_ubo;
            size = 4096;
         }
         if (!res)
            return fail("draw: %s constant buffer %u is not bound", st ? "fragment" : "vertex", i), false;
         pipe->set_constant_buffer(pipe, ps, i, false, &(struct pipe_constant_buffer){
            .buffer = res, .buffer_offset = (unsigned)(res == dev->zero_ubo ? 0 : b->offset),
            .buffer_size = (unsigned)(st == 0 && (p->vs_pulled & (1u << i)) ? size : MIN2(size, 65536)) });
      }
      if (p->ssbo[st]) {
         struct pipe_shader_buffer sb[32];
         memset(sb, 0, sizeof sb);
         unsigned n = util_last_bit(p->ssbo[st]);
         u_foreach_bit(i, p->ssbo[st]) {
            struct binding *b = &dev->bind[st][i];
            size_t size;
            sb[i].buffer = binding_res(b, &size);
            sb[i].buffer_offset = (unsigned)b->offset;
            sb[i].buffer_size = (unsigned)size;
         }
         pipe->set_shader_buffers(pipe, ps, 0, n, sb, 0);
      }
      unsigned ntex = util_last_bit(p->textures[st]);
      bool fetch_here = fetch && st == 1;
      if (fetch_here)
         ntex = MAX2(ntex, p->fb_count);
      if (ntex) {
         struct pipe_sampler_view *views[MAX_TEX] = { 0 };
         for (unsigned i = 0; i < ntex && i < MAX_TEX; i++) {
            int k = fetch_here ? fb_attachment_at(p, i) : -1;
            if (k >= 0) {
               /* the fetch's slots, whatever CA bound at those indices: attachment 0 as before, the others in place */
               op2mtl_texture *a = dev->att[k];
               views[i] = k == 0 ? fetch_view :
                          a && a->view && dev->fb.cbufs[k] == a->surf ? a->view : dev->zero_view;
            } else if (dev->tex[st][i]) {
               views[i] = dev->tex[st][i]->view;
            } else if (p->textures[st] & (1u << i)) {
               /* sampled but unbound: an A4xx texture slot with no state hangs the GPU (round g5b-3,
                * SpringBoard's first draws); Metal reads zeros, so does this */
               views[i] = dev->zero_view;
               if (!(dev->zero_view_said[st] & (1u << i))) {
                  dev->zero_view_said[st] |= 1u << i;
                  say("draw: %s texture %u is not bound: it reads zeros", st ? "fragment" : "vertex", i);
               }
            }
         }
         /* no slot below the count may be empty: an A4xx texture slot with no state hangs the GPU (round g5b-3),
          * and the fetch slot can sit above slots the function does not use (round fable-16: a hang every commit) */
         for (unsigned i = 0; i < ntex && i < MAX_TEX; i++)
            if (!views[i])
               views[i] = dev->zero_view;
         pipe->set_sampler_views(pipe, ps, 0, MIN2(ntex, MAX_TEX), 0, false, views);
      }
      unsigned nsmp = MAX2(util_last_bit(p->samplers[st]), ntex);
      if (nsmp) {
         void *smp[MAX_TEX] = { 0 };
         for (unsigned i = 0; i < nsmp && i < MAX_TEX; i++)
            smp[i] = fetch_here && fb_attachment_at(p, i) >= 0 ? dev->default_sampler :
                     p->inline_sampler[st][i] ? p->inline_sampler[st][i] :
                     dev->smp[st][i] ? dev->smp[st][i]->cso : dev->default_sampler;
         pipe->bind_sampler_states(pipe, ps, 0, MIN2(nsmp, MAX_TEX), smp);
      }
   }
   return true;
}

/*
 * The first 24 draws into a full-screen target (>= 1000 wide), with the state CA set for them (2026-12-07): backboardd's
 * 1080x1920 passes stayed empty even with every fragment forced to magenta (metal=163), so the triangles are lost
 * before the fragment stage. Viewport as Gallium scale/translate (Metal x, y, w, h = t - |s|, 2|s|).
 */
static void
draw_log(op2mtl_device *dev, const char *kind, unsigned mode, unsigned start, unsigned count, unsigned instances,
         unsigned isize)
{
   if (!dev->att0 || dev->att0->w < 1000 || dev->big_draws >= 24)
      return;
   dev->big_draws++;
   const struct pipe_viewport_state *v = &dev->vp;
   /* two lines: OP2Metal keeps 100 characters of each */
   say("draw %u %s prim %u n %u i %u is %u fb %ux%u sc %s %u,%u-%u,%u%s", dev->big_draws, kind, mode, count,
       instances, isize, dev->fb.width, dev->fb.height, dev->scissor_on ? "on" : "off", dev->scissor.minx,
       dev->scissor.miny, dev->scissor.maxx, dev->scissor.maxy, dev->solid ? " SOLID" : "");
   say("draw %u vp s %.1f,%.1f,%.2f t %.1f,%.1f,%.2f start %u", dev->big_draws, v->scale[0], v->scale[1],
       v->scale[2], v->translate[0], v->translate[1], v->translate[2], start);
}

/*
 * 2026-12-08 (greyprobe): Setup's Hello frame comes out flat grey (0x929292) though the gradient tables CA uploads are
 * right. After each of the first 80 draws into a full-screen target from the first framebuffer-fetch draw on (Hello's
 * passes): the target's pixel at the centre and at 1/4 height, the fragment textures, fetch, and the first 8 words of
 * the lowest fragment constant buffer. Reading the target flushes the batch (sysmem: nothing to restore).
 * Off since 2026-12-13 (OP2MTL_PROBE turns it on): each probe ended the GPU job and waited for it.
 */
static void
draw_probe(op2mtl_device *dev)
{
   static int off = -1;
   if (off < 0)
      off = getenv("OP2MTL_PROBE") == NULL;
   op2mtl_pipeline *p = dev->pipeline;
   if (off || !p || !dev->att0 || !dev->att0->res || dev->att0->w < 1000 || dev->fb_draws == 0 || dev->probes >= 80)
      return;
   dev->probes++;
   struct pipe_context *pipe = dev->pipe;
   uint32_t px[2] = { 0, 0 };
   for (unsigned k = 0; k < 2; k++) {
      struct pipe_transfer *xfer = NULL;
      struct pipe_box box = { .x = (int)dev->att0->w / 2, .y = k ? (int)dev->att0->h / 4 : (int)dev->att0->h / 2,
                              .width = 1, .height = 1, .depth = 1 };
      const uint32_t *v = pipe->texture_map(pipe, dev->att0->res, 0, PIPE_MAP_READ, &box, &xfer);
      if (v) {
         px[k] = *v;
         pipe->texture_unmap(pipe, xfer);
      }
   }
   uint32_t w[8] = { 0 };
   int ui = p->ubo[1] ? (int)(ffs((int)p->ubo[1]) - 1) : -1;
   if (ui >= 0) {
      struct binding *b = &dev->bind[1][ui];
      size_t size;
      struct pipe_resource *res = binding_res(b, &size);
      if (res && size >= 32) {
         struct pipe_transfer *xfer = NULL;
         unsigned off0 = (unsigned)b->offset;
         const uint32_t *v = pipe_buffer_map_range(pipe, res, off0, 32, PIPE_MAP_READ, &xfer);
         if (v) {
            memcpy(w, v, 32);
            pipe_buffer_unmap(pipe, xfer);
         }
      }
   }
   /* two lines: OP2Metal keeps 100 characters of each */
   say("probe %u: c %08x q %08x tex %x fetch %d ubo %x", dev->probes, px[0], px[1], p->textures[1], p->fb_read,
       p->ubo[1]);
   say("probe %u: u%d %08x %08x %08x %08x %08x %08x %08x %08x", dev->probes, ui, w[0], w[1], w[2], w[3], w[4], w[5],
       w[6], w[7]);
}

OP2MTL_API bool
op2mtl_draw(op2mtl_device *dev, uint32_t prim, uint32_t start, uint32_t count, uint32_t instances)
{
   return op2mtl_draw_base(dev, prim, start, count, instances, 0);
}

/* Metal's blend colour; transparent black again at the next pass (pass_begin) */
OP2MTL_API void
op2mtl_set_blend_color(op2mtl_device *dev, const float rgba[4])
{
   pthread_mutex_lock(&dev->lock);
   struct pipe_blend_color c;
   memcpy(c.color, rgba, sizeof c.color);
   dev->pipe->set_blend_color(dev->pipe, &c);
   dev->blend_color_set = true;
   pthread_mutex_unlock(&dev->lock);
}

OP2MTL_API bool
op2mtl_draw_base(op2mtl_device *dev, uint32_t prim, uint32_t start, uint32_t count, uint32_t instances,
                 uint32_t base_instance)
{
   enum mesa_prim mode;
   if (!primitive(prim, &mode))
      return fail("draw: MTLPrimitiveType %u", prim), false;
   pthread_mutex_lock(&dev->lock);
   bool ok = bind_for_draw(dev);
   if (ok) {
      dev->draws++;
      draw_log(dev, "draw", mode, start, count, instances, 0);
      struct pipe_draw_info info = { .mode = mode, .instance_count = MAX2(instances, 1),
                                     .start_instance = base_instance };
      struct pipe_draw_start_count_bias sc = { .start = start, .count = count };
      dev->pipe->draw_vbo(dev->pipe, &info, 0, NULL, &sc, 1);
      draw_probe(dev);
   }
   pthread_mutex_unlock(&dev->lock);
   return ok;
}

OP2MTL_API bool
op2mtl_draw_indexed(op2mtl_device *dev, uint32_t prim, uint32_t count, uint32_t index_type,
                    op2mtl_buffer *ib, size_t offset, uint32_t instances)
{
   return op2mtl_draw_indexed_base(dev, prim, count, index_type, ib, offset, instances, 0, 0);
}

OP2MTL_API bool
op2mtl_draw_indexed_base(op2mtl_device *dev, uint32_t prim, uint32_t count, uint32_t index_type, op2mtl_buffer *ib,
                         size_t offset, uint32_t instances, int32_t base_vertex, uint32_t base_instance)
{
   enum mesa_prim mode;
   if (!primitive(prim, &mode))
      return fail("draw: MTLPrimitiveType %u", prim), false;
   if (!ib)
      return fail("draw: no index buffer"), false;
   unsigned isize = index_type ? 4 : 2;
   pthread_mutex_lock(&dev->lock);
   bool ok = bind_for_draw(dev);
   if (ok) {
      dev->draws++;
      /* Metal's primitive restart is always on: 0xffff / 0xffffffff end a strip. Without it the restart index was
       * fetched as a vertex: a shader that reads its positions from a buffer by vertex_id read 16 bytes before it
       * (32-bit, wraps) or 1 MB past it (16-bit), an SMMU fault, a 2 s hang (SystemCheck's metal.restart, 18 Dec) */
      struct pipe_draw_info info = { .mode = mode, .index_size = (uint8_t)isize,
                                     .instance_count = MAX2(instances, 1), .start_instance = base_instance,
                                     .primitive_restart = true,
                                     .restart_index = isize == 2 ? 0xffffu : 0xffffffffu };
      info.index.resource = ib->res;
      struct pipe_draw_start_count_bias sc = { .start = (unsigned)(offset / isize), .count = count,
                                               .index_bias = base_vertex };
      draw_log(dev, "indexed", mode, sc.start, count, instances, isize);
      dev->pipe->draw_vbo(dev->pipe, &info, 0, NULL, &sc, 1);
      draw_probe(dev);
   }
   pthread_mutex_unlock(&dev->lock);
   return ok;
}

OP2MTL_API void
op2mtl_pass_end(op2mtl_device *dev)
{
   pthread_mutex_lock(&dev->lock);
   if (dev->in_pass && dev->fb.zsbuf) {
      depth_probe(dev);
      /* no depth test stays bound for a framebuffer without a depth buffer */
      dev->pipe->bind_depth_stencil_alpha_state(dev->pipe, dev->dsa);
      dev->fb.zsbuf = NULL;   /* the texture may go now */
      dev->zs_has = 0;
      dev->depth = NULL;
   }
   dev->in_pass = false;
   dev->att0 = NULL;
   memset(dev->att, 0, sizeof dev->att);
   pthread_mutex_unlock(&dev->lock);
}

/* -- compute (2026-12-08) ------------------------------------------------------------------------------- *
 * SystemCheck's Metal tab: every kernel test said "no compute encoder", and CoreImage, MPS and the blits Metal does
 * with kernels need one. fd4 has compute (fd4_compute.c) and ir3 compiles a variable workgroup size (Metal's
 * threadsPerThreadgroup is a dispatch argument, so the size comes with each launch_grid). One compute state per
 * kernel; bindings are dev->bind/tex/smp[OP2MTL_STAGE_COMPUTE]. */

struct op2mtl_kernel {
   op2mtl_device *dev;
   void *mem;
   void *cso;
   char name[64];
   uint32_t ubo, ssbo, ssbo_written, textures, images, samplers;
   uint32_t cube_reads;               /* textures read() as a cube: fetched as a 2D array of the faces */
   void *inline_sampler[PIPE_MAX_SAMPLERS];
   unsigned shared_bytes;             /* static threadgroup memory, plus room for the [[threadgroup(n)]] arguments */
   unsigned static_bytes;             /* the function's own threadgroup arrays */
   unsigned max_threads;
   /* the [[threadgroup(n)]] arguments (nir_air.h): where the first starts, which indices the kernel has, the
    * constant buffer (+1; 0 none) that tells it where index 1 and up start, and the GPU's threadgroup memory */
   unsigned tg_base;
   uint32_t tg_mask;
   unsigned tg_bases_ubo;
   unsigned grid_ubo;        /* 1 + the constant buffer of the grid's shape (lower_grid); 0: the kernel reads none */
   unsigned max_shared;
};

/* A cube's read(coord, face) is a txf on a cube (air_intrinsics.c: x, y, face), which ir3 emits as isaml.3d against
 * the view's TYPE CUBE descriptor: on the A430 that does not address the faces as layers (SystemCheck metal.cube.read:
 * 383 of 384 texels wrong). As a 2D array's fetch, against a 2D array view of the same six faces (dispatch binds
 * one), the face is a plain layer. Textures that are also sampled stay cubes. Returns the texture indices changed. */
static uint32_t
cube_reads_as_arrays(nir_shader *s)
{
   uint32_t fetched = 0, sampled = 0;
   nir_foreach_function_impl(impl, s)
      nir_foreach_block(block, impl)
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *t = nir_instr_as_tex(instr);
            if (t->sampler_dim != GLSL_SAMPLER_DIM_CUBE || t->texture_index >= 32)
               continue;
            if (t->op == nir_texop_txf && !t->is_array)
               fetched |= 1u << t->texture_index;
            else if (t->op != nir_texop_txs && t->op != nir_texop_query_levels)
               sampled |= 1u << t->texture_index;
         }
   uint32_t change = fetched & ~sampled;
   if (!change)
      return 0;
   nir_foreach_function_impl(impl, s) {
      nir_foreach_block(block, impl)
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *t = nir_instr_as_tex(instr);
            if (t->sampler_dim == GLSL_SAMPLER_DIM_CUBE && t->texture_index < 32 &&
                (change & (1u << t->texture_index)) && t->op == nir_texop_txf) {
               t->sampler_dim = GLSL_SAMPLER_DIM_2D;
               t->is_array = true;   /* the coordinate is already (x, y, face) */
            }
         }
      nir_metadata_preserve(impl, nir_metadata_all);
   }
   return change;
}


/* a 16-bit value stored to an image goes in as 32 bits: the A4xx stib takes no half sources (ir3_validate.c:452 on
 * SystemCheck's k_gradient16, 2026-12-08); the image's own format does the packing either way */
static bool
widen_16bit_image_stores(nir_shader *s)
{
   bool progress = false;
   nir_foreach_function_impl(impl, s) {
      nir_builder b = nir_builder_create(impl);
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic != nir_intrinsic_image_deref_store && in->intrinsic != nir_intrinsic_image_store &&
                in->intrinsic != nir_intrinsic_bindless_image_store)
               continue;
            nir_def *v = in->src[3].ssa;
            if (v->bit_size != 16)
               continue;
            nir_alu_type t = nir_intrinsic_src_type(in);
            b.cursor = nir_before_instr(instr);
            nir_def *w = nir_alu_type_get_base_type(t) == nir_type_float ? nir_f2f32(&b, v) :
                         nir_alu_type_get_base_type(t) == nir_type_int ? nir_i2i32(&b, v) : nir_u2u32(&b, v);
            nir_src_rewrite(&in->src[3], w);
            nir_intrinsic_set_src_type(in, nir_alu_type_get_base_type(t) | 32);
            progress = true;
         }
      }
      nir_metadata_preserve(impl, nir_metadata_control_flow);
   }
   return progress;
}

/* SIMD-group reductions and scans (2026-12-18): ir3 keeps them as its scan macro, a loop that ends by getone with
 * the running value in a shared register; both are a5xx/a6xx things (has_shared_regfile is gen >= 5). On the A430
 * the loop never ends: SystemCheck's metal.simd hung the GPU for 2 s each run (RBBM_STATUS 0xedc200b3, no SMMU
 * fault, nothing written). Refused at creation instead. A clustered one (quad) is lowered by NIR first. */
static const char *
hanging_subgroup_op(nir_shader *s)
{
   nir_foreach_function_impl(impl, s) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            switch (in->intrinsic) {
            case nir_intrinsic_reduce:
               if (nir_intrinsic_cluster_size(in) == 0)
                  return "a SIMD-group reduction";
               break;
            case nir_intrinsic_inclusive_scan:
            case nir_intrinsic_exclusive_scan:
               return "a SIMD-group scan";
            default:
               break;
            }
         }
      }
   }
   return NULL;
}

/*
 * Non-uniform threadgroups (2026-12-19, SystemCheck metal.dispatch.nonuniform{,.grid}). The A4xx has no partial groups,
 * so a dispatchThreads: grid that does not divide into its groups runs as up to 8 launches (op2mtl_dispatch_threads):
 * the whole groups, then the edge rows and columns with smaller groups. Each launch reads the WHOLE grid from a
 * constant buffer of 16 words, `grid_ubo`: the launch's first group (0-2), the grid's groups (4-6), its threads
 * (8-10) and the full group size (12-14). Here, before finalize_for_gallium, the kernel's
 *   threadgroup_position_in_grid  workgroup_id            -> + first group
 *   thread_position_in_grid       global_invocation_id    -> (workgroup_id + first group) * full size + local id
 *   threadgroups_per_grid         num_workgroups          -> the grid's groups
 *   threads_per_grid              num_workgroups * size   -> the grid's threads
 * and threads_per_threadgroup stays the launch's group size, the edge groups' smaller one, as Metal's.
 */
static bool
is_intr(nir_src *src, nir_intrinsic_op op)
{
   nir_instr *i = src->ssa->parent_instr;
   return i->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(i)->intrinsic == op;
}

static nir_def *
grid_word3(nir_builder *b, unsigned ubo, unsigned word)
{
   nir_def *c[3];
   for (unsigned i = 0; i < 3; i++) {
      unsigned off = 4 * (word + i);
      c[i] = nir_load_ubo(b, 1, 32, nir_imm_int(b, (int)ubo), nir_imm_int(b, (int)off), .align_mul = 4,
                          .align_offset = 0, .range_base = off, .range = 4);
   }
   return nir_vec(b, c, 3);
}

static unsigned
lower_grid(nir_shader *s, unsigned ubo)
{
   unsigned n = 0;
   nir_function_impl *impl = nir_shader_get_entrypoint(s);
   nir_builder b = nir_builder_create(impl);
   /* threads_per_grid first: it is built from num_workgroups, which is rewritten below */
   nir_foreach_block(block, impl) {
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_alu)
            continue;
         nir_alu_instr *alu = nir_instr_as_alu(instr);
         if (alu->op != nir_op_imul || alu->def.bit_size != 32)
            continue;
         int w = is_intr(&alu->src[0].src, nir_intrinsic_load_num_workgroups) &&
                 is_intr(&alu->src[1].src, nir_intrinsic_load_workgroup_size) ? 0 :
                 is_intr(&alu->src[1].src, nir_intrinsic_load_num_workgroups) &&
                 is_intr(&alu->src[0].src, nir_intrinsic_load_workgroup_size) ? 1 : -1;
         if (w < 0)
            continue;
         b.cursor = nir_before_instr(instr);
         nir_def *g = grid_word3(&b, ubo, 8);
         { unsigned sw[NIR_MAX_VEC_COMPONENTS]; for (unsigned c = 0; c < alu->def.num_components; c++) sw[c] = alu->src[w].swizzle[c]; nir_def_replace(&alu->def, nir_swizzle(&b, g, sw, alu->def.num_components)); }
         n++;
      }
   }
   nir_foreach_block(block, impl) {
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         if (in->def.bit_size != 32 || in->def.num_components != 3)
            continue;
         if (in->intrinsic == nir_intrinsic_load_workgroup_id) {
            b.cursor = nir_after_instr(instr);
            nir_def *v = nir_iadd(&b, &in->def, grid_word3(&b, ubo, 0));
            nir_def_rewrite_uses_after(&in->def, v, v->parent_instr);
            n++;
         } else if (in->intrinsic == nir_intrinsic_load_global_invocation_id) {
            b.cursor = nir_before_instr(instr);
            nir_def *wg = nir_iadd(&b, nir_load_workgroup_id(&b), grid_word3(&b, ubo, 0));
            nir_def *v = nir_iadd(&b, nir_imul(&b, wg, grid_word3(&b, ubo, 12)), nir_load_local_invocation_id(&b));
            nir_def_replace(&in->def, v);
            n++;
         } else if (in->intrinsic == nir_intrinsic_load_num_workgroups) {
            b.cursor = nir_before_instr(instr);
            nir_def_replace(&in->def, grid_word3(&b, ubo, 4));
            n++;
         }
      }
   }
   nir_metadata_preserve(impl, n ? nir_metadata_control_flow : nir_metadata_all);
   if (n)
      s->info.num_ubos = MAX2(s->info.num_ubos, ubo + 1);
   return n;
}

OP2MTL_API op2mtl_kernel *
op2mtl_kernel_new(op2mtl_device *dev, const struct op2mtl_function *fn)
{
   op2mtl_kernel *k = CALLOC_STRUCT(op2mtl_kernel);
   k->dev = dev;
   k->mem = ralloc_context(NULL);
   snprintf(k->name, sizeof k->name, "%s", fn->name ? fn->name : "?");
   pthread_mutex_lock(&dev->lock);
   struct air_shader_info info;
   nir_shader *cs = translate(dev, k->mem, fn, MESA_SHADER_COMPUTE, &info);
   if (!cs)
      goto bad;
   const char *hang = hanging_subgroup_op(cs);
   if (hang) {
      fail("kernel %s: %s, which hangs the A430 (ir3 needs getone and shared registers)", k->name, hang);
      goto bad;
   }
   lower_scratch(cs);
   if (widen_16bit_image_stores(cs))
      say("kernel: %s stores 16-bit values to an image: widened to 32 bits", k->name);
   if ((k->cube_reads = cube_reads_as_arrays(cs)))
      say("kernel: %s reads cube textures 0x%x by face: as 2D arrays", k->name, k->cube_reads);
   cs->info.workgroup_size[0] = cs->info.workgroup_size[1] = cs->info.workgroup_size[2] = 0;
   cs->info.workgroup_size_variable = true;
   {
      /* the grid's shape (lower_grid): a constant buffer at an index none of the kernel's buffers has */
      uint32_t used = info.threadgroup_bases_ubo ? 1u << (info.threadgroup_bases_ubo - 1) : 0;
      for (unsigned i = 0; i < info.num_resources; i++) {
         const struct air_resource *r = &info.resources[i];
         if ((r->kind == AIR_RESOURCE_CONSTANT_BUFFER || r->kind == AIR_RESOURCE_DEVICE_BUFFER) && r->index < 32)
            used |= 1u << r->index;
      }
      unsigned ubo = (unsigned)ffs((int)~used) - 1;
      if (ubo < 16 && !getenv("OP2MTL_NOGRID") && lower_grid(cs, ubo))
         k->grid_ubo = ubo + 1;
   }
   finalize_for_gallium(cs);

   for (unsigned i = 0; i < info.num_resources; i++) {
      const struct air_resource *r = &info.resources[i];
      if (r->index >= 32)
         continue;
      switch (r->kind) {
      case AIR_RESOURCE_CONSTANT_BUFFER: k->ubo |= 1u << r->index; break;
      case AIR_RESOURCE_DEVICE_BUFFER:
         k->ssbo |= 1u << r->index;
         if (r->write || r->ir_write)
            k->ssbo_written |= 1u << r->index;
         break;
      case AIR_RESOURCE_TEXTURE: if (!r->null_texture) k->textures |= 1u << r->index; break;
      case AIR_RESOURCE_IMAGE: k->images |= 1u << r->index; break;
      case AIR_RESOURCE_SAMPLER: k->samplers |= 1u << r->index; break;
      default: break;
      }
   }
   /* the inline (constexpr) samplers: the same code as a render pipeline's, through a scratch pipeline */
   {
      op2mtl_pipeline tmp = { .dev = dev };
      note_resources(&tmp, 0, &info);
      memcpy(k->inline_sampler, tmp.inline_sampler[0], sizeof k->inline_sampler);
   }

   uint64_t local_max = 0, threads_max = 0;
   dev->screen->get_compute_param(dev->screen, PIPE_SHADER_IR_NIR, PIPE_COMPUTE_CAP_MAX_LOCAL_SIZE, &local_max);
   dev->screen->get_compute_param(dev->screen, PIPE_SHADER_IR_NIR, PIPE_COMPUTE_CAP_MAX_THREADS_PER_BLOCK,
                                  &threads_max);
   k->static_bytes = MAX2(cs->info.shared_size, info.threadgroup_bytes);
   k->shared_bytes = k->static_bytes;
   k->max_shared = local_max ? (unsigned)local_max : 16384;
   if (info.has_threadgroup_arg) {
      /* sized by setThreadgroupMemoryLength:atIndex: at encode time, after the state exists: whatever is left. The
       * A4xx has no per-dispatch shared size to program (fd4_compute.c emits none), so the state says the most and
       * each dispatch checks its own lengths against it (op2mtl_dispatch_tg). */
      k->shared_bytes = MAX2(k->shared_bytes, k->max_shared);
      k->tg_base = info.threadgroup_arg_base;
      k->tg_mask = info.threadgroup_arg_mask;
      k->tg_bases_ubo = info.threadgroup_bases_ubo;
      if (k->tg_mask & ~((1u << OP2MTL_MAX_THREADGROUP_ARGS) - 1)) {
         fail("kernel %s: threadgroup arguments 0x%x, %u indices are served", k->name, k->tg_mask,
              OP2MTL_MAX_THREADGROUP_ARGS);
         goto bad;
      }
   }
   if (local_max && k->shared_bytes > local_max) {
      fail("kernel %s: %u bytes of threadgroup memory, the GPU has %llu", k->name, k->shared_bytes,
           (unsigned long long)local_max);
      goto bad;
   }
   cs->info.shared_size = k->shared_bytes;
   k->max_threads = threads_max ? (unsigned)threads_max : 256;
   k->cso = dev->pipe->create_compute_state(dev->pipe, &(struct pipe_compute_state){
      .ir_type = PIPE_SHADER_IR_NIR, .prog = cs, .static_shared_mem = k->shared_bytes });
   /* more than 24 registers: the small thread size only (fd4_compute.c), 16 waves of 32 threads a group */
   if (k->cso) {
      struct ir3_shader *sh = ir3_get_shader(k->cso);
      for (struct ir3_shader_variant *v = sh ? sh->variants : NULL; v; v = v->next)
         if (v->info.max_reg >= 24 && k->max_threads > 512)
            k->max_threads = 512;
   }
   pthread_mutex_unlock(&dev->lock);
   if (!k->cso) {
      op2mtl_kernel_free(k);
      return fail("kernel %s: the driver refused it", fn->name ? fn->name : "?");
   }
   say("kernel: %s: ubo 0x%x ssbo 0x%x (written 0x%x) tex 0x%x img 0x%x smp 0x%x, %u bytes shared", k->name, k->ubo,
       k->ssbo, k->ssbo_written, k->textures, k->images, k->samplers, k->shared_bytes);
   if (k->tg_mask)
      say("kernel: %s: threadgroup arguments 0x%x from byte %u%s%u", k->name, k->tg_mask, k->tg_base,
          k->tg_bases_ubo ? ", their bases in constant buffer " : "", k->tg_bases_ubo ? k->tg_bases_ubo - 1 : 0);
   return k;

bad:
   pthread_mutex_unlock(&dev->lock);
   op2mtl_kernel_free(k);
   return NULL;
}

OP2MTL_API void
op2mtl_kernel_free(op2mtl_kernel *k)
{
   if (!k)
      return;
   struct pipe_context *pipe = k->dev->pipe;
   pthread_mutex_lock(&k->dev->lock);
   if (k->cso)
      pipe->delete_compute_state(pipe, k->cso);
   for (unsigned i = 0; i < PIPE_MAX_SAMPLERS; i++)
      if (k->inline_sampler[i])
         sampler_state_delete(k->dev, k->inline_sampler[i]);
   pthread_mutex_unlock(&k->dev->lock);
   ralloc_free(k->mem);
   FREE(k);
}

OP2MTL_API unsigned op2mtl_kernel_max_threads(op2mtl_kernel *k) { return k ? k->max_threads : 0; }
OP2MTL_API unsigned op2mtl_kernel_static_threadgroup_bytes(op2mtl_kernel *k) { return k ? k->static_bytes : 0; }

/* Where each [[threadgroup(n)]] argument starts: Metal's layout, the static arrays first (k->tg_base, already
 * 16-aligned), then the kernel's indices in order, each length rounded up to 16. Returns the bytes in all, or 0
 * when they do not fit. An index the encoder gave no length gets none (Metal's validation would refuse it). */
static unsigned
threadgroup_layout(op2mtl_kernel *k, const uint32_t *len, unsigned num, uint32_t bases[OP2MTL_MAX_THREADGROUP_ARGS])
{
   uint64_t at = k->tg_base;
   memset(bases, 0, OP2MTL_MAX_THREADGROUP_ARGS * sizeof bases[0]);
   u_foreach_bit(i, k->tg_mask) {
      uint32_t n = len && i < num ? len[i] : 0;
      if (!n && len) {
         static unsigned said;
         if (said++ < 10)
            say("dispatch: %s: no setThreadgroupMemoryLength: for [[threadgroup(%u)]]", k->name, i);
      }
      bases[i] = (uint32_t)MIN2(at, UINT32_MAX);
      at += ALIGN((uint64_t)n, 16);
   }
   if (at > k->max_shared) {
      fail("dispatch: %s: %llu bytes of threadgroup memory (%u static), the GPU has %u", k->name,
           (unsigned long long)at, k->tg_base, k->max_shared);
      return 0;
   }
   return (unsigned)MAX2(at, 1);
}

OP2MTL_API bool
op2mtl_dispatch(op2mtl_device *dev, op2mtl_kernel *k, const uint32_t groups[3], const uint32_t threads[3])
{
   return op2mtl_dispatch_tg(dev, k, groups, threads, NULL, 0);
}

static bool
dispatch_common(op2mtl_device *dev, op2mtl_kernel *k, const uint32_t groups[3], const uint32_t threads[3],
                const uint32_t *tg_lengths, unsigned num_tg, const uint32_t *grid_threads);

OP2MTL_API bool
op2mtl_dispatch_tg(op2mtl_device *dev, op2mtl_kernel *k, const uint32_t groups[3], const uint32_t threads[3],
                   const uint32_t *tg_lengths, unsigned num_tg)
{
   return dispatch_common(dev, k, groups, threads, tg_lengths, num_tg, NULL);
}

static bool
dispatch_common(op2mtl_device *dev, op2mtl_kernel *k, const uint32_t groups[3], const uint32_t threads[3],
                const uint32_t *tg_lengths, unsigned num_tg, const uint32_t *grid_threads)
{
   if (!k || !k->cso)
      return fail("dispatch: no kernel"), false;
   if (!groups[0] || !groups[1] || !groups[2] || !threads[0] || !threads[1] || !threads[2])
      return true;   /* nothing to run */
   if ((uint64_t)threads[0] * threads[1] * threads[2] > k->max_threads)
      return fail("dispatch: %s: %ux%ux%u threads in a group, the most is %u", k->name, threads[0], threads[1],
                  threads[2], k->max_threads), false;
   uint32_t tg_bases[OP2MTL_MAX_THREADGROUP_ARGS];
   if (k->tg_mask && !threadgroup_layout(k, tg_lengths, num_tg, tg_bases))
      return false;
   const unsigned st = OP2MTL_STAGE_COMPUTE;
   struct pipe_context *pipe = dev->pipe;
   pthread_mutex_lock(&dev->lock);
   if (dev->in_pass) {
      pthread_mutex_unlock(&dev->lock);
      return fail("dispatch: %s inside a render pass", k->name), false;
   }
   pipe->bind_compute_state(pipe, k->cso);

   u_foreach_bit(i, k->ubo) {
      struct binding *b = &dev->bind[st][i];
      size_t size;
      struct pipe_resource *res = binding_res(b, &size);
      if (!res) {
         res = dev->zero_ubo;
         size = 4096;
      }
      pipe->set_constant_buffer(pipe, PIPE_SHADER_COMPUTE, i, false, &(struct pipe_constant_buffer){
         .buffer = res, .buffer_offset = (unsigned)(res == dev->zero_ubo ? 0 : b->offset),
         .buffer_size = (unsigned)size });
   }
   if (k->tg_bases_ubo) {
      /* the bases of [[threadgroup(1)]] and up, word n for index n (nir_air.h): a constant buffer at an index none
       * of the kernel's buffers has, through the upload buffers like setBytes: (64-aligned, unmapped before use).
       * All 16 words, as ir3 pushes the range to the constant file in whole vec4s. */
      unsigned off = 0;
      struct pipe_resource *res = NULL;
      void *to = NULL;
      u_upload_alloc(pipe->stream_uploader, 0, sizeof tg_bases, 64, &off, &res, &to);
      if (!res || !to) {
         pipe_resource_reference(&res, NULL);
         pthread_mutex_unlock(&dev->lock);
         return fail("dispatch: %s: no upload space for the threadgroup bases", k->name), false;
      }
      memcpy(to, tg_bases, sizeof tg_bases);
      u_upload_unmap(pipe->stream_uploader);
      pipe->set_constant_buffer(pipe, PIPE_SHADER_COMPUTE, k->tg_bases_ubo - 1, false, &(struct pipe_constant_buffer){
         .buffer = res, .buffer_offset = off, .buffer_size = sizeof tg_bases });
      pipe_resource_reference(&res, NULL);
   }
   if (k->ssbo) {
      struct pipe_shader_buffer sb[32];
      memset(sb, 0, sizeof sb);
      u_foreach_bit(i, k->ssbo) {
         struct binding *b = &dev->bind[st][i];
         size_t size;
         sb[i].buffer = binding_res(b, &size);
         sb[i].buffer_offset = (unsigned)b->offset;
         sb[i].buffer_size = (unsigned)size;
         if (!sb[i].buffer) {
            static unsigned said;
            if (said++ < 10)
               say("dispatch: %s: device buffer %u is not bound", k->name, i);
         }
      }
      pipe->set_shader_buffers(pipe, PIPE_SHADER_COMPUTE, 0, util_last_bit(k->ssbo), sb, k->ssbo_written);
   }
   if (k->images) {
      struct pipe_image_view iv[32];
      memset(iv, 0, sizeof iv);
      u_foreach_bit(i, k->images) {
         op2mtl_texture *t = i < MAX_TEX ? dev->tex[st][i] : NULL;
         if (!t || !(t->res->bind & PIPE_BIND_SHADER_IMAGE)) {
            static unsigned said;
            if (said++ < 10)
               say("dispatch: %s: image %u is %s", k->name, i, t ? "not made with ShaderWrite" : "not bound");
            continue;
         }
         /* every layer the texture (or view) shows, at its first level: a zeroed u.tex is level 0, layer 0 only,
          * which fd4_image.c turns into DEPTH 1, so a cube's faces 1-5 and an array's layers 1.. were clamped onto
          * layer 0 (SystemCheck metal.cube.write: 320 = 5 x 64 texels wrong, face 0 right) */
         iv[i] = (struct pipe_image_view){ .resource = t->res,
                                           .format = t->view ? t->view->format : t->res->format,
                                           .access = PIPE_IMAGE_ACCESS_READ_WRITE,
                                           .shader_access = PIPE_IMAGE_ACCESS_READ_WRITE };
         iv[i].u.tex.level = t->base;
         iv[i].u.tex.first_layer = t->layer;
         iv[i].u.tex.last_layer = t->res->target == PIPE_TEXTURE_3D ? u_minify(t->res->depth0, t->base) - 1
                                                                    : t->layer + MAX2(t->layers, 1) - 1;
      }
      pipe->set_shader_images(pipe, PIPE_SHADER_COMPUTE, 0, util_last_bit(k->images), 0, iv);
   }
   unsigned ntex = util_last_bit(k->textures);
   if (ntex) {
      struct pipe_sampler_view *views[MAX_TEX] = { 0 };
      for (unsigned i = 0; i < ntex && i < MAX_TEX; i++) {
         op2mtl_texture *t = dev->tex[st][i];
         views[i] = t && (k->textures & (1u << i)) ? t->view : dev->zero_view;
         if (t && views[i] == t->view && (k->cube_reads & (1u << i)) && t->view &&
             t->view->target == PIPE_TEXTURE_CUBE) {
            if (!t->array_view) {
               struct pipe_sampler_view vt = *t->view;   /* its format, levels, layers and swizzle */
               vt.target = PIPE_TEXTURE_2D_ARRAY;
               vt.reference.count = 0;
               vt.context = NULL;
               t->array_view = pipe->create_sampler_view(pipe, t->res, &vt);
            }
            if (t->array_view)
               views[i] = t->array_view;
         }
      }
      pipe->set_sampler_views(pipe, PIPE_SHADER_COMPUTE, 0, MIN2(ntex, MAX_TEX), 0, false, views);
   }
   unsigned nsmp = MAX2(util_last_bit(k->samplers), ntex);
   if (nsmp) {
      void *smp[MAX_TEX] = { 0 };
      for (unsigned i = 0; i < nsmp && i < MAX_TEX; i++)
         smp[i] = k->inline_sampler[i] ? k->inline_sampler[i] :
                  dev->smp[st][i] ? dev->smp[st][i]->cso : dev->default_sampler;
      pipe->bind_sampler_states(pipe, PIPE_SHADER_COMPUTE, 0, MIN2(nsmp, MAX_TEX), smp);
   }

   /* the launches (lower_grid): one, or with `grid_threads` set (dispatchThreads:) whole groups and smaller edge
    * groups, each dimension cut into [0, whole) of full size and [whole, whole + 1) of the remainder */
   uint32_t total[3], gt[3], start[2][3], count[2][3], size[2][3];
   unsigned cuts[3];
   for (unsigned d = 0; d < 3; d++) {
      gt[d] = grid_threads ? grid_threads[d] : groups[d] * threads[d];
      total[d] = groups[d];
      uint32_t whole = gt[d] / threads[d], rem = gt[d] % threads[d];
      cuts[d] = 0;
      if (whole) {
         start[cuts[d]][d] = 0, count[cuts[d]][d] = whole, size[cuts[d]][d] = threads[d];
         cuts[d]++;
      }
      if (rem && k->grid_ubo) {
         start[cuts[d]][d] = whole, count[cuts[d]][d] = 1, size[cuts[d]][d] = rem;
         cuts[d]++;
      } else if (rem) {   /* (a kernel that reads no grid position: the old rounding up) */
         count[0][d] = whole + 1;
         if (!whole)
            start[0][d] = 0, size[0][d] = threads[d], cuts[d] = 1;
      }
   }
   unsigned launches = 0;
   for (unsigned cz = 0; cz < cuts[2]; cz++)
      for (unsigned cy = 0; cy < cuts[1]; cy++)
         for (unsigned cx = 0; cx < cuts[0]; cx++) {
            const unsigned c[3] = { cx, cy, cz };
            struct pipe_grid_info grid = { .work_dim = 3 };
            uint32_t words[16] = { 0 };
            for (unsigned d = 0; d < 3; d++) {
               grid.block[d] = size[c[d]][d];
               grid.grid[d] = count[c[d]][d];
               words[d] = start[c[d]][d];
               words[4 + d] = total[d];
               words[8 + d] = gt[d];
               words[12 + d] = threads[d];
            }
            if (k->grid_ubo) {
               unsigned off = 0;
               struct pipe_resource *res = NULL;
               void *to = NULL;
               u_upload_alloc(pipe->stream_uploader, 0, sizeof words, 64, &off, &res, &to);
               if (!res || !to) {
                  pipe_resource_reference(&res, NULL);
                  pthread_mutex_unlock(&dev->lock);
                  return fail("dispatch: %s: no upload space for the grid", k->name), false;
               }
               memcpy(to, words, sizeof words);
               u_upload_unmap(pipe->stream_uploader);
               pipe->set_constant_buffer(pipe, PIPE_SHADER_COMPUTE, k->grid_ubo - 1, false,
                                         &(struct pipe_constant_buffer){ .buffer = res, .buffer_offset = off,
                                                                         .buffer_size = sizeof words });
               pipe_resource_reference(&res, NULL);
            }
            pipe->launch_grid(pipe, &grid);
            launches++;
         }
   pipe->memory_barrier(pipe, PIPE_BARRIER_ALL);
   static unsigned said_dispatch;
   if (said_dispatch++ < 40 || (launches > 1 && said_dispatch < 80))
      say("dispatch: %s %ux%ux%u groups of %ux%ux%u, grid %ux%ux%u threads in %u launch(es)", k->name, groups[0],
          groups[1], groups[2], threads[0], threads[1], threads[2], gt[0], gt[1], gt[2], launches);
   pthread_mutex_unlock(&dev->lock);
   return true;
}

/* -- internal GPU-only compute kernels ----------------------------------------------------------------- *
 * The renderer must not fall back to CPU loops for colour conversion or blits.  These kernels live in the
 * device's Gallium context like any translated Metal kernel, but their NIR comes straight from nir_builder
 * (one fixed workgroup shape, SSBO/UBO/image/texture accesses the A4xx can emit) and op2mtl dispatches them
 * itself, binding only its own state.  They are created on first use and cached for the process lifetime. */

static nir_def *
int_ubo(nir_builder *b, unsigned word)
{
   unsigned off = 4 * word;
   return nir_load_ubo(b, 1, 32, nir_imm_int(b, 0), nir_imm_int(b, (int)off),
                       .align_mul = 4, .align_offset = 0, .range_base = off, .range = 4);
}

static nir_def *
int_txf(nir_builder *b, unsigned texture, nir_def *x, nir_def *y, nir_def *lod)
{
   nir_tex_instr *t = nir_tex_instr_create(b->shader, 2);
   t->op = nir_texop_txf;
   t->sampler_dim = GLSL_SAMPLER_DIM_2D;
   t->dest_type = nir_type_float32;
   t->coord_components = 2;
   t->texture_index = (unsigned)texture;
   t->sampler_index = (unsigned)texture;
   t->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_vec2(b, x, y));
   t->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, lod);
   nir_def_init(&t->instr, &t->def, 4, 32);
   nir_builder_instr_insert(b, &t->instr);
   return &t->def;
}

static void
int_image_store(nir_builder *b, nir_def *x, nir_def *y, nir_def *v)
{
   nir_image_store(b, nir_imm_int(b, 0),
                   nir_vec4(b, x, y, nir_imm_int(b, 0), nir_imm_int(b, 0)),
                   nir_imm_int(b, 0), v, nir_imm_int(b, 0),
                   .image_dim = GLSL_SAMPLER_DIM_2D, .image_array = false, .format = PIPE_FORMAT_NONE,
                   .access = ACCESS_NON_READABLE, .src_type = nir_type_float32);
}

static nir_def *
int_ld32(nir_builder *b, unsigned buffer, nir_def *off)
{
   return nir_load_ssbo(b, 1, 32, nir_imm_int(b, (int)buffer), off, .align_mul = 4, .align_offset = 0);
}

static void
int_st32(nir_builder *b, unsigned buffer, nir_def *off, nir_def *v)
{
   nir_store_ssbo(b, v, nir_imm_int(b, (int)buffer), off, .write_mask = 1, .align_mul = 4, .align_offset = 0);
}

static nir_def *
int_ld_byte(nir_builder *b, unsigned buffer, nir_def *pos)
{
   nir_def *aligned = nir_iand_imm(b, pos, ~3u);
   nir_def *w = int_ld32(b, buffer, aligned);
   nir_def *shift = nir_ishl_imm(b, nir_iand_imm(b, pos, 3u), 3);
   return nir_iand_imm(b, nir_ushr(b, w, shift), 0xffu);
}

static nir_def *
int_norm_byte(nir_builder *b, nir_def *f)
{
   nir_def *v = nir_f2i32(b, nir_fadd_imm(b, nir_fmul_imm(b, f, 255.0), 0.5));
   return nir_imax_imm(b, nir_imin_imm(b, v, 255), 0);
}

static nir_def *
int_byte_to_float(nir_builder *b, nir_def *v)
{
   return nir_fmul_imm(b, nir_i2f32(b, v), 1.0 / 255.0);
}

static nir_shader *
int_build_yuv(op2mtl_device *dev)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, dev->nir_opts[2], "op2_yuv_to_bgra");
   nir_def *gid = nir_load_global_invocation_id(&b, 32);
   nir_def *x = nir_channel(&b, gid, 0), *y = nir_channel(&b, gid, 1);
   nir_def *w = int_ubo(&b, 2), *h = int_ubo(&b, 3);
   nir_push_if(&b, nir_iand(&b, nir_ult(&b, x, w), nir_ult(&b, y, h)));
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *luma = int_txf(&b, 0, x, y, zero);
   nir_def *cx = nir_ushr_imm(&b, x, 1), *cy = nir_ushr_imm(&b, y, 1);
   nir_def *chroma = int_txf(&b, 1, cx, cy, zero);
   nir_def *yb = int_norm_byte(&b, nir_channel(&b, luma, 0));
   nir_def *u = nir_isub(&b, int_norm_byte(&b, nir_channel(&b, chroma, 0)), nir_imm_int(&b, 128));
   nir_def *v = nir_isub(&b, int_norm_byte(&b, nir_channel(&b, chroma, 1)), nir_imm_int(&b, 128));
   nir_def *crv = int_ubo(&b, 4), *cbu = int_ubo(&b, 5), *cgu = int_ubo(&b, 6), *cgv = int_ubo(&b, 7);
   nir_def *ym = int_ubo(&b, 8), *yo = int_ubo(&b, 9);
   nir_def *yy = nir_imul(&b, nir_isub(&b, yb, yo), ym);
   nir_def *r = nir_ishr_imm(&b, nir_iadd(&b, yy, nir_imul(&b, crv, v)), 16);
   nir_def *g = nir_ishr_imm(&b, nir_isub(&b, nir_isub(&b, yy, nir_imul(&b, cgu, u)),
                                          nir_imul(&b, cgv, v)), 16);
   nir_def *bl = nir_ishr_imm(&b, nir_iadd(&b, yy, nir_imul(&b, cbu, u)), 16);
   nir_def *ri = nir_imax_imm(&b, nir_imin_imm(&b, r, 255), 0);
   nir_def *gi = nir_imax_imm(&b, nir_imin_imm(&b, g, 255), 0);
   nir_def *bi = nir_imax_imm(&b, nir_imin_imm(&b, bl, 255), 0);
   nir_def *out = nir_vec4(&b, int_byte_to_float(&b, ri), int_byte_to_float(&b, gi),
                           int_byte_to_float(&b, bi), nir_imm_float(&b, 1.0f));
   int_image_store(&b, nir_iadd(&b, x, int_ubo(&b, 0)), nir_iadd(&b, y, int_ubo(&b, 1)), out);
   nir_pop_if(&b, NULL);
   nir_shader *s = b.shader;
   s->info.num_ubos = 1;
   s->info.num_textures = 2;
   s->info.num_images = 1;
   s->info.num_ssbos = 0;
   BITSET_SET(s->info.textures_used, 0);
   BITSET_SET(s->info.textures_used, 1);
   BITSET_SET(s->info.textures_used_by_txf, 0);
   BITSET_SET(s->info.textures_used_by_txf, 1);
   BITSET_SET(s->info.images_used, 0);
   s->info.workgroup_size[0] = 16;
   s->info.workgroup_size[1] = 16;
   s->info.workgroup_size[2] = 1;
   s->info.workgroup_size_variable = false;
   return s;
}

static nir_shader *
int_build_fill(op2mtl_device *dev)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, dev->nir_opts[2], "op2_gpu_fill");
   nir_def *gid = nir_load_global_invocation_id(&b, 32);
   nir_def *i = nir_channel(&b, gid, 0);
   nir_def *total = int_ubo(&b, 1);
   nir_push_if(&b, nir_ult(&b, i, total));
   nir_def *word = nir_iadd(&b, int_ubo(&b, 0), i);
   nir_def *base = nir_ishl_imm(&b, word, 2);
   nir_def *old = int_ld32(&b, 0, base);
   nir_def *off = int_ubo(&b, 2), *end = int_ubo(&b, 5), *val = nir_iand_imm(&b, int_ubo(&b, 4), 0xffu);
   nir_def *acc = nir_imm_int(&b, 0);
   for (unsigned j = 0; j < 4; j++) {
      nir_def *pos = nir_iadd_imm(&b, base, j);
      nir_def *active = nir_iand(&b, nir_ige(&b, pos, off), nir_ult(&b, pos, end));
      nir_def *oldb = nir_iand_imm(&b, nir_ushr_imm(&b, old, 8 * j), 0xffu);
      nir_def *nb = nir_bcsel(&b, active, val, oldb);
      acc = nir_ior(&b, acc, nir_ishl_imm(&b, nb, 8 * j));
   }
   int_st32(&b, 0, base, acc);
   nir_pop_if(&b, NULL);
   nir_shader *s = b.shader;
   s->info.num_ubos = 1;
   s->info.num_ssbos = 1;
   s->info.workgroup_size[0] = 64;
   s->info.workgroup_size[1] = s->info.workgroup_size[2] = 1;
   s->info.workgroup_size_variable = false;
   return s;
}

static nir_shader *
int_build_copy(op2mtl_device *dev)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, dev->nir_opts[2], "op2_gpu_copy");
   nir_def *gid = nir_load_global_invocation_id(&b, 32);
   nir_def *i = nir_channel(&b, gid, 0);
   nir_def *total = int_ubo(&b, 1);
   nir_push_if(&b, nir_ult(&b, i, total));
   nir_def *word = nir_iadd(&b, int_ubo(&b, 0), i);
   nir_def *base = nir_ishl_imm(&b, word, 2);
   nir_def *old = int_ld32(&b, 1, base);
   nir_def *doff = int_ubo(&b, 2), *dend = int_ubo(&b, 5), *delta = int_ubo(&b, 4), *soff = int_ubo(&b, 6);
   nir_def *acc = nir_imm_int(&b, 0);
   for (unsigned j = 0; j < 4; j++) {
      nir_def *dpos = nir_iadd_imm(&b, base, j);
      nir_def *active = nir_iand(&b, nir_ige(&b, dpos, doff), nir_ult(&b, dpos, dend));
      nir_def *safe = nir_bcsel(&b, active, nir_iadd(&b, dpos, delta), soff);
      nir_def *w = int_ld32(&b, 0, nir_iand_imm(&b, safe, ~3u));
      nir_def *sh = nir_ishl_imm(&b, nir_iand_imm(&b, safe, 3u), 3);
      nir_def *sb = nir_iand_imm(&b, nir_ushr(&b, w, sh), 0xffu);
      nir_def *oldb = nir_iand_imm(&b, nir_ushr_imm(&b, old, 8 * j), 0xffu);
      nir_def *nb = nir_bcsel(&b, active, sb, oldb);
      acc = nir_ior(&b, acc, nir_ishl_imm(&b, nb, 8 * j));
   }
   int_st32(&b, 1, base, acc);
   nir_pop_if(&b, NULL);
   nir_shader *s = b.shader;
   s->info.num_ubos = 1;
   s->info.num_ssbos = 2;
   s->info.workgroup_size[0] = 64;
   s->info.workgroup_size[1] = s->info.workgroup_size[2] = 1;
   s->info.workgroup_size_variable = false;
   return s;
}

static void
int_store_normalized(nir_builder *b, nir_def *tx, nir_def *ty, nir_def *r, nir_def *g, nir_def *bl, nir_def *a)
{
   nir_def *v = nir_vec4(b, int_byte_to_float(b, r), int_byte_to_float(b, g),
                         int_byte_to_float(b, bl), int_byte_to_float(b, a));
   int_image_store(b, tx, ty, v);
}

static nir_shader *
int_build_buf2tex(op2mtl_device *dev)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, dev->nir_opts[2], "op2_buf_to_tex");
   nir_def *gid = nir_load_global_invocation_id(&b, 32);
   nir_def *x = nir_channel(&b, gid, 0), *y = nir_channel(&b, gid, 1);
   nir_def *w = int_ubo(&b, 4), *h = int_ubo(&b, 5);
   nir_push_if(&b, nir_iand(&b, nir_ult(&b, x, w), nir_ult(&b, y, h)));
   nir_def *off = int_ubo(&b, 0), *bpr = int_ubo(&b, 1), *bpp = int_ubo(&b, 7);
   nir_def *base = nir_iadd(&b, off, nir_iadd(&b, nir_imul(&b, y, bpr), nir_imul(&b, x, bpp)));
   nir_def *tx = nir_iadd(&b, x, int_ubo(&b, 2)), *ty = nir_iadd(&b, y, int_ubo(&b, 3));
   nir_def *fmt = int_ubo(&b, 6);
   nir_if *ifwide = nir_push_if(&b, nir_ilt_imm(&b, fmt, 2));
   nir_def *b0 = int_ld_byte(&b, 0, base);
   nir_def *b1 = int_ld_byte(&b, 0, nir_iadd_imm_nuw(&b, base, 1));
   nir_def *b2 = int_ld_byte(&b, 0, nir_iadd_imm_nuw(&b, base, 2));
   nir_def *b3 = int_ld_byte(&b, 0, nir_iadd_imm_nuw(&b, base, 3));
   nir_def *isrgba = nir_ieq_imm(&b, fmt, 1);
   int_store_normalized(&b, tx, ty, nir_bcsel(&b, isrgba, b0, b2), b1,
                        nir_bcsel(&b, isrgba, b2, b0), b3);
   nir_push_else(&b, ifwide);
   nir_if *ifr8 = nir_push_if(&b, nir_ieq_imm(&b, fmt, 2));
   nir_def *r8 = int_ld_byte(&b, 0, base);
   int_store_normalized(&b, tx, ty, r8, nir_imm_int(&b, 0), nir_imm_int(&b, 0), nir_imm_int(&b, 255));
   nir_pop_if(&b, ifr8);
   nir_if *ifrg8 = nir_push_if(&b, nir_ige_imm(&b, fmt, 3));
   nir_def *g0 = int_ld_byte(&b, 0, base);
   nir_def *g1 = int_ld_byte(&b, 0, nir_iadd_imm_nuw(&b, base, 1));
   int_store_normalized(&b, tx, ty, g0, g1, nir_imm_int(&b, 0), nir_imm_int(&b, 255));
   nir_pop_if(&b, ifrg8);
   nir_pop_if(&b, ifwide);
   nir_pop_if(&b, NULL);
   nir_shader *s = b.shader;
   s->info.num_ubos = 1;
   s->info.num_ssbos = 1;
   s->info.num_images = 1;
   BITSET_SET(s->info.images_used, 0);
   s->info.workgroup_size[0] = 16;
   s->info.workgroup_size[1] = 16;
   s->info.workgroup_size[2] = 1;
   s->info.workgroup_size_variable = false;
   return s;
}

static nir_shader *
int_build_tex2buf(op2mtl_device *dev)
{
   static const uint8_t chmap[4][4] = {
      { 2, 1, 0, 3 },   /* B8G8R8A8: bytes B G R A of sampler RGBA */
      { 0, 1, 2, 3 },   /* R8G8B8A8 */
      { 0, 0, 0, 0 },   /* R8: only red */
      { 0, 1, 0, 1 },   /* R8G8: red, green */
   };
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, dev->nir_opts[2], "op2_tex_to_buf");
   nir_def *gid = nir_load_global_invocation_id(&b, 32);
   nir_def *x = nir_channel(&b, gid, 0), *y = nir_channel(&b, gid, 1);
   nir_def *rdw = int_ubo(&b, 10), *h = int_ubo(&b, 5);
   nir_push_if(&b, nir_iand(&b, nir_ult(&b, x, rdw), nir_ult(&b, y, h)));
   nir_def *off = int_ubo(&b, 0), *bpr = int_ubo(&b, 1), *fmt = int_ubo(&b, 6);
   nir_def *base = nir_iadd(&b, off, nir_iadd(&b, nir_imul(&b, y, bpr), nir_ishl_imm(&b, x, 2)));
   nir_def *old = int_ld32(&b, 0, base);
   nir_def *rowbytes = int_ubo(&b, 9), *shift = int_ubo(&b, 11), *lod = int_ubo(&b, 8);
   nir_def *sx = int_ubo(&b, 2), *sy = int_ubo(&b, 3);
   nir_def *acc = nir_imm_int(&b, 0);
   for (unsigned j = 0; j < 4; j++) {
      nir_def *pos = nir_iadd_imm(&b, nir_ishl_imm(&b, x, 2), j);
      nir_def *active = nir_ult(&b, pos, rowbytes);
      nir_def *pix = nir_ushr(&b, pos, shift);
      pix = nir_bcsel(&b, active, pix, nir_imm_int(&b, 0));
      nir_def *tex = int_txf(&b, 0, nir_iadd(&b, sx, pix), nir_iadd(&b, sy, y), lod);
      nir_def *s = nir_channel(&b, tex, 0);
      for (unsigned code = 0; code < 4; code++)
         s = nir_bcsel(&b, nir_ieq_imm(&b, fmt, code), nir_channel(&b, tex, chmap[code][j]), s);
      nir_def *byte = int_norm_byte(&b, s);
      nir_def *oldb = nir_iand_imm(&b, nir_ushr_imm(&b, old, 8 * j), 0xffu);
      nir_def *nb = nir_bcsel(&b, active, byte, oldb);
      acc = nir_ior(&b, acc, nir_ishl_imm(&b, nb, 8 * j));
   }
   int_st32(&b, 0, base, acc);
   nir_pop_if(&b, NULL);
   nir_shader *s = b.shader;
   s->info.num_ubos = 1;
   s->info.num_ssbos = 1;
   s->info.num_textures = 1;
   BITSET_SET(s->info.textures_used, 0);
   BITSET_SET(s->info.textures_used_by_txf, 0);
   s->info.workgroup_size[0] = 16;
   s->info.workgroup_size[1] = 16;
   s->info.workgroup_size[2] = 1;
   s->info.workgroup_size_variable = false;
   return s;
}

static nir_shader *
int_build_shader(op2mtl_device *dev, unsigned id)
{
   switch (id) {
   case OP2_INT_YUV: return int_build_yuv(dev);
   case OP2_INT_FILL: return int_build_fill(dev);
   case OP2_INT_COPY: return int_build_copy(dev);
   case OP2_INT_BUF2TEX: return int_build_buf2tex(dev);
   case OP2_INT_TEX2BUF: return int_build_tex2buf(dev);
   default: return NULL;
   }
}

static bool
int_dispatch_locked(op2mtl_device *dev, unsigned id, const uint32_t ubo[16], unsigned grid_x, unsigned grid_y,
                    unsigned block_x, unsigned block_y, unsigned nssbo, struct pipe_resource **ssbo,
                    unsigned ntex, op2mtl_texture **tex, op2mtl_texture *img, uint32_t img_level)
{
   static const char *const names[OP2_INT_COUNT] = { "yuv", "fill", "copy", "buf2tex", "tex2buf" };
   if (!grid_x || !grid_y)
      return true;
   op2mtl_kernel *k = dev->int_kernel[id];
   if (!k && !dev->int_tried[id]) {
      dev->int_tried[id] = 1;
      nir_shader *s = int_build_shader(dev, id);
      if (s) {
         finalize_for_gallium(s);
         k = CALLOC_STRUCT(op2mtl_kernel);
         if (k) {
            k->dev = dev;
            snprintf(k->name, sizeof k->name, "internal-%s", names[id]);
            k->ubo = 1;
            k->ssbo = nssbo > 0 ? 1u : 0u;
            k->ssbo_written = nssbo > 0 ? 1u : 0u;
            k->textures = ntex;
            k->images = img ? 1u : 0u;
            uint64_t threads_max = 0;
            dev->screen->get_compute_param(dev->screen, PIPE_SHADER_IR_NIR,
                                           PIPE_COMPUTE_CAP_MAX_THREADS_PER_BLOCK, &threads_max);
            k->max_threads = threads_max ? (unsigned)threads_max : 256;
            k->cso = dev->pipe->create_compute_state(dev->pipe, &(struct pipe_compute_state){
               .ir_type = PIPE_SHADER_IR_NIR, .prog = s, .static_shared_mem = 0 });
            if (!k->cso) {
               FREE(k);
               k = NULL;
            } else {
               dev->int_kernel[id] = k;
            }
         }
      }
      if (!k) {
         fail("internal %s kernel: the driver refused it", names[id]);
         return false;
      }
   }
   if (!k)
      return false;
   if (block_x * block_y > k->max_threads) {
      fail("internal %s kernel: %ux%u threads, the GPU takes %u", names[id], block_x, block_y, k->max_threads);
      return false;
   }
   struct pipe_context *pipe = dev->pipe;
   pipe->bind_compute_state(pipe, k->cso);

   struct pipe_resource *ures = NULL;
   void *uto = NULL;
   unsigned uoff = 0;
   u_upload_alloc(pipe->stream_uploader, 0, 64, 64, &uoff, &ures, &uto);
   if (!ures || !uto) {
      pipe_resource_reference(&ures, NULL);
      fail("internal %s kernel: no upload space for constants", names[id]);
      return false;
   }
   memcpy(uto, ubo, 64);
   u_upload_unmap(pipe->stream_uploader);
   pipe->set_constant_buffer(pipe, PIPE_SHADER_COMPUTE, 0, false, &(struct pipe_constant_buffer){
      .buffer = ures, .buffer_offset = uoff, .buffer_size = 64 });
   pipe_resource_reference(&ures, NULL);

   if (nssbo) {
      struct pipe_shader_buffer sb[2];
      memset(sb, 0, sizeof sb);
      for (unsigned i = 0; i < nssbo && i < 2; i++) {
         sb[i].buffer = ssbo[i];
         sb[i].buffer_offset = 0;
         sb[i].buffer_size = ssbo[i] ? ssbo[i]->width0 : 0;
      }
      pipe->set_shader_buffers(pipe, PIPE_SHADER_COMPUTE, 0, nssbo, sb, (1u << nssbo) - 1);
   }
   if (img) {
      struct pipe_image_view iv;
      memset(&iv, 0, sizeof iv);
      iv.resource = img->res;
      iv.format = img->view ? img->view->format : img->res->format;
      iv.access = PIPE_IMAGE_ACCESS_READ_WRITE;
      iv.shader_access = PIPE_IMAGE_ACCESS_READ_WRITE;
      iv.u.tex.level = img->base + img_level;
      iv.u.tex.first_layer = img->layer;
      iv.u.tex.last_layer = img->layer + MAX2(img->layers, 1) - 1;
      pipe->set_shader_images(pipe, PIPE_SHADER_COMPUTE, 0, 1, 0, &iv);
   }
   if (ntex) {
      struct pipe_sampler_view *views[2] = { 0 };
      for (unsigned i = 0; i < ntex && i < 2; i++)
         views[i] = tex && tex[i] ? (tex[i]->view ? tex[i]->view : dev->zero_view) : dev->zero_view;
      pipe->set_sampler_views(pipe, PIPE_SHADER_COMPUTE, 0, ntex, 0, false, views);
      void *smp[2];
      for (unsigned i = 0; i < ntex && i < 2; i++)
         smp[i] = dev->default_sampler;
      pipe->bind_sampler_states(pipe, PIPE_SHADER_COMPUTE, 0, ntex, smp);
   }
   struct pipe_grid_info grid = { .work_dim = 3 };
   grid.block[0] = block_x;
   grid.block[1] = block_y;
   grid.block[2] = 1;
   grid.grid[0] = DIV_ROUND_UP(grid_x, block_x);
   grid.grid[1] = DIV_ROUND_UP(grid_y, block_y);
   grid.grid[2] = 1;
   pipe->launch_grid(pipe, &grid);
   pipe->memory_barrier(pipe, PIPE_BARRIER_ALL);
   return true;
}

static bool
int_dispatch(op2mtl_device *dev, unsigned id, const uint32_t ubo[16], unsigned grid_x, unsigned grid_y,
             unsigned block_x, unsigned block_y, unsigned nssbo, struct pipe_resource **ssbo,
             unsigned ntex, op2mtl_texture **tex, op2mtl_texture *img, uint32_t img_level)
{
   pthread_mutex_lock(&dev->lock);
   bool ok = int_dispatch_locked(dev, id, ubo, grid_x, grid_y, block_x, block_y, nssbo, ssbo, ntex, tex, img,
                                 img_level);
   pthread_mutex_unlock(&dev->lock);
   return ok;
}

/* a pixel format the buffer <-> texture kernels can encode/decode without a CPU loop */
static int
int_pixel_code(enum pipe_format f, unsigned *bpp_out, unsigned *shift_out)
{
   switch (f) {
   case PIPE_FORMAT_B8G8R8A8_UNORM: *bpp_out = 4; *shift_out = 2; return 0;
   case PIPE_FORMAT_R8G8B8A8_UNORM: *bpp_out = 4; *shift_out = 2; return 1;
   case PIPE_FORMAT_R8_UNORM:       *bpp_out = 1; *shift_out = 0; return 2;
   case PIPE_FORMAT_R8G8_UNORM:     *bpp_out = 2; *shift_out = 1; return 3;
   default: return -1;
   }
}

static bool
int_texture_2d_base(op2mtl_texture *t, uint32_t level, uint32_t *lw, uint32_t *lh)
{
   if (!t || !t->res || t->res->target != PIPE_TEXTURE_2D || t->layer || t->layers != 1)
      return false;
   unsigned dl = t->base + level;
   if (dl > t->res->last_level)
      return false;
   *lw = u_minify(t->res->width0, dl);
   *lh = u_minify(t->res->height0, dl);
   return true;
}

static bool
int_buffer_copy_dispatch(op2mtl_device *dev, struct pipe_resource *sres, size_t src_off,
                         struct pipe_resource *dres, size_t dst_off, size_t size)
{
   if (src_off > INT32_MAX || dst_off > INT32_MAX || size > INT32_MAX)
      return false;
   uint32_t off = (uint32_t)dst_off, first = off >> 2;
   uint32_t total = (uint32_t)((off + (uint32_t)size + 3u) >> 2) - first;
   uint32_t ubo[16] = { 0 };
   ubo[0] = first;
   ubo[1] = total;
   ubo[2] = (uint32_t)dst_off;
   ubo[3] = (uint32_t)size;
   ubo[4] = (uint32_t)((int64_t)src_off - (int64_t)dst_off);
   ubo[5] = (uint32_t)(dst_off + size);
   ubo[6] = (uint32_t)src_off;
   struct pipe_resource *sb[2] = { sres, dres };
   return int_dispatch(dev, OP2_INT_COPY, ubo, total, 1, 64, 1, 2, sb, 0, NULL, NULL, 0);
}

static bool
op2mtl_buffer_copy_gpu(op2mtl_device *dev, op2mtl_buffer *src, size_t src_off, op2mtl_buffer *dst, size_t dst_off,
                       size_t size)
{
   if (!dev || !src || !dst || !size || !src->res || !dst->res)
      return false;
   if (src_off > src->size || size > src->size - src_off || dst_off > dst->size || size > dst->size - dst_off)
      return false;
   bool same = src == dst;
   if (same && src_off < dst_off + size && dst_off < src_off + size) {
      /* overlapping move in one buffer: through a GPU scratch resource, two ordered kernels (never a CPU memmove) */
      if (size > INT32_MAX)
         return false;
      size_t alloc = (size_t)ALIGN((uint64_t)size, 4) + 4;
      struct pipe_resource *tmp = pipe_buffer_create(dev->screen, PIPE_BIND_SHADER_BUFFER, PIPE_USAGE_DEFAULT,
                                                     (unsigned)alloc);
      if (!tmp)
         return false;
      bool ok = int_buffer_copy_dispatch(dev, src->res, src_off, tmp, 0, size) &&
                int_buffer_copy_dispatch(dev, tmp, 0, dst->res, dst_off, size);
      pipe_resource_reference(&tmp, NULL);
      return ok;
   }
   return int_buffer_copy_dispatch(dev, src->res, src_off, dst->res, dst_off, size);
}

static bool
op2mtl_buffer_fill_gpu(op2mtl_device *dev, op2mtl_buffer *b, size_t off, size_t size, uint8_t value)
{
   if (!dev || !b || !b->res || !size)
      return false;
   if (off > b->size || size > b->size - off || off > INT32_MAX || size > INT32_MAX)
      return false;
   if (b->res->width0 > UINT32_MAX)
      return false;
   uint32_t start = (uint32_t)off >> 2;
   uint32_t total = (uint32_t)((off + size + 3) >> 2) - start;
   uint32_t ubo[16] = { 0 };
   ubo[0] = start;
   ubo[1] = total;
   ubo[2] = (uint32_t)off;
   ubo[3] = (uint32_t)size;
   ubo[4] = value;
   ubo[5] = (uint32_t)(off + size);
   struct pipe_resource *sb[1] = { b->res };
   return int_dispatch(dev, OP2_INT_FILL, ubo, total, 1, 64, 1, 1, sb, 0, NULL, NULL, 0);
}

static bool
op2mtl_buffer_to_texture_gpu(op2mtl_device *dev, op2mtl_buffer *b, size_t off, size_t bpr, op2mtl_texture *t,
                             uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
   if (!dev || !b || !b->res || !t || !w || !h)
      return false;
   unsigned bpp = 0, shift = 0;
   int code = int_pixel_code(t->res ? t->res->format : PIPE_FORMAT_NONE, &bpp, &shift);
   if (code < 0 || bpp != (unsigned)(1u << shift))
      return false;
   uint32_t lw = 0, lh = 0;
   if (!int_texture_2d_base(t, level, &lw, &lh) || x > lw || w > lw - x || y > lh || h > lh - y)
      return false;
   if (w > SIZE_MAX / bpp)
      return false;
   size_t rowbytes = (size_t)w * bpp;
   if (bpr < rowbytes || bpr > INT32_MAX)
      return false;
   if (h > 1 && bpr > (SIZE_MAX - rowbytes) / (h - 1))
      return false;
   size_t need = bpr * (size_t)(h - 1) + rowbytes;
   if (off > b->size || need > b->size - off || off > INT32_MAX || need > INT32_MAX)
      return false;
   if (b->res->width0 > UINT32_MAX || t->res->width0 > UINT32_MAX)
      return false;
   if (!(t->res->bind & PIPE_BIND_SHADER_IMAGE))
      return false;
   uint32_t ubo[16] = { 0 };
   ubo[0] = (uint32_t)off;
   ubo[1] = (uint32_t)bpr;
   ubo[2] = x;
   ubo[3] = y;
   ubo[4] = w;
   ubo[5] = h;
   ubo[6] = (uint32_t)code;
   ubo[7] = bpp;
   struct pipe_resource *sb[1] = { b->res };
   return int_dispatch(dev, OP2_INT_BUF2TEX, ubo, w, h, 16, 16, 1, sb, 0, NULL, t, level);
}

static bool
op2mtl_texture_to_buffer_gpu(op2mtl_device *dev, op2mtl_texture *t, uint32_t level, uint32_t x, uint32_t y,
                             uint32_t w, uint32_t h, op2mtl_buffer *b, size_t off, size_t bpr)
{
   if (!dev || !b || !b->res || !t || !w || !h)
      return false;
   unsigned bpp = 0, shift = 0;
   int code = int_pixel_code(t->res ? t->res->format : PIPE_FORMAT_NONE, &bpp, &shift);
   if (code < 0 || bpp != (unsigned)(1u << shift))
      return false;
   uint32_t lw = 0, lh = 0;
   if (!int_texture_2d_base(t, level, &lw, &lh) || x > lw || w > lw - x || y > lh || h > lh - y)
      return false;
   if (w > SIZE_MAX / bpp)
      return false;
   size_t rowbytes = (size_t)w * bpp;
   if ((off & 3) || (bpr & 3) || bpr < rowbytes || bpr > INT32_MAX)
      return false;   /* the kernel writes whole aligned dwords, one row per grid y */
   if (h > 1 && bpr > (SIZE_MAX - rowbytes) / (h - 1))
      return false;
   size_t need = bpr * (size_t)(h - 1) + rowbytes;
   if (off > b->size || need > b->size - off || off > INT32_MAX || need > INT32_MAX)
      return false;
   if (b->res->width0 > UINT32_MAX)
      return false;
   uint32_t rdw = (uint32_t)((rowbytes + 3) / 4);
   uint32_t ubo[16] = { 0 };
   ubo[0] = (uint32_t)off;
   ubo[1] = (uint32_t)bpr;
   ubo[2] = x;
   ubo[3] = y;
   ubo[4] = w;
   ubo[5] = h;
   ubo[6] = (uint32_t)code;
   ubo[7] = bpp;
   ubo[8] = level;
   ubo[9] = (uint32_t)rowbytes;
   ubo[10] = rdw;
   ubo[11] = shift;
   struct pipe_resource *sb[1] = { b->res };
   op2mtl_texture *tex[1] = { t };
   return int_dispatch(dev, OP2_INT_TEX2BUF, ubo, rdw, h, 16, 16, 1, sb, 1, tex, NULL, 0);
}

static void
int_drain_locked(op2mtl_device *dev)
{
   struct pipe_context *pipe = dev->pipe;
   struct pipe_fence_handle *f = NULL;
   pipe->flush(pipe, &f, 0);
   if (f) {
      if (f->fence)
         fd_fence_flush(f->fence);
      dev->screen->fence_finish(dev->screen, NULL, f, ~0ull);
      dev->screen->fence_reference(dev->screen, &f, NULL);
   }
}

static bool
op2mtl_texture_replace_gpu(op2mtl_texture *t, uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                           const void *bytes, size_t bpr)
{
   if (!t || !bytes || !w || !h)
      return false;
   op2mtl_device *dev = t->dev;
   unsigned bpp = 0, shift = 0;
   int code = int_pixel_code(t->res ? t->res->format : PIPE_FORMAT_NONE, &bpp, &shift);
   if (code < 0 || bpp != (unsigned)(1u << shift))
      return false;
   uint32_t lw = 0, lh = 0;
   if (!int_texture_2d_base(t, level, &lw, &lh) || x > lw || w > lw - x || y > lh || h > lh - y)
      return false;
   if (w > SIZE_MAX / bpp)
      return false;
   size_t rowbytes = (size_t)w * bpp;
   if (bpr < rowbytes || bpr > INT32_MAX || !(t->res->bind & PIPE_BIND_SHADER_IMAGE))
      return false;
   if (h > 1 && bpr > (SIZE_MAX - rowbytes) / (h - 1))
      return false;
   size_t need = bpr * (size_t)(h - 1) + rowbytes;
   if (!need || need > INT32_MAX)
      return false;
   pthread_mutex_lock(&dev->lock);
   if (!dev->stage_used)
      dev->stage_next = 0;
   if (dev->stage_next >= OP2_INT_STAGE_SLOTS) {
      int_drain_locked(dev);
      dev->stage_next = 0;
   }
   unsigned slot = dev->stage_next;
   if (dev->stage[slot].size < need) {
      if (dev->stage[slot].res) {
         int_drain_locked(dev);
         if (dev->stage[slot].xfer)
            dev->pipe->buffer_unmap(dev->pipe, dev->stage[slot].xfer);
         pipe_resource_reference(&dev->stage[slot].res, NULL);
         dev->stage[slot].xfer = NULL;
         dev->stage[slot].map = NULL;
      }
      size_t alloc = (size_t)ALIGN((uint64_t)need, 4) + 4;
      struct pipe_transfer *xfer = NULL;
      struct pipe_resource *res = pipe_buffer_create(dev->screen, PIPE_BIND_SHADER_BUFFER, PIPE_USAGE_DEFAULT,
                                                     (unsigned)alloc);
      void *map = res ? dev->pipe->buffer_map(dev->pipe, res, 0,
                                               PIPE_MAP_READ | PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED,
                                               &(struct pipe_box){ .width = (int)alloc, .height = 1, .depth = 1 },
                                               &xfer) : NULL;
      if (!res || !map) {
         if (res)
            pipe_resource_reference(&res, NULL);
         pthread_mutex_unlock(&dev->lock);
         return false;
      }
      dev->stage[slot].res = res;
      dev->stage[slot].xfer = xfer;
      dev->stage[slot].map = map;
      dev->stage[slot].size = alloc;
   }
   uint8_t *dst = dev->stage[slot].map;
   for (uint32_t row = 0; row < h; row++)
      memcpy(dst + row * bpr, (const uint8_t *)bytes + row * bpr, rowbytes);
   uint32_t ubo[16] = { 0 };
   ubo[0] = 0;
   ubo[1] = (uint32_t)bpr;
   ubo[2] = x;
   ubo[3] = y;
   ubo[4] = w;
   ubo[5] = h;
   ubo[6] = (uint32_t)code;
   ubo[7] = bpp;
   struct pipe_resource *sb[1] = { dev->stage[slot].res };
   bool ok = int_dispatch_locked(dev, OP2_INT_BUF2TEX, ubo, w, h, 16, 16, 1, sb, 0, NULL, t, level);
   if (ok) {
      dev->stage_next = slot + 1;
      dev->stage_used = true;
   }
   pthread_mutex_unlock(&dev->lock);
   return ok;
}

static bool
op2mtl_yuv_to_bgra_gpu(op2mtl_device *dev, op2mtl_texture *luma, op2mtl_texture *chroma, uint32_t w, uint32_t h,
                       uint32_t full_range, uint32_t hd, op2mtl_texture *dst, uint32_t level, uint32_t x, uint32_t y)
{
   if (!dev || !luma || !chroma || !dst || !w || !h || !luma->res || !chroma->res || !dst->res)
      return false;
   if (luma->res->target != PIPE_TEXTURE_2D || chroma->res->target != PIPE_TEXTURE_2D ||
       luma->layer || chroma->layer || luma->layers != 1 || chroma->layers != 1)
      return false;
   if (luma->res->format != PIPE_FORMAT_R8_UNORM || chroma->res->format != PIPE_FORMAT_R8G8_UNORM)
      return false;
   if (w > luma->w || h > luma->h || (w + 1) / 2 > chroma->w || (h + 1) / 2 > chroma->h)
      return false;
   uint32_t lw = 0, lh = 0;
   if (!int_texture_2d_base(dst, level, &lw, &lh) || x > lw || w > lw - x || y > lh || h > lh - y)
      return false;
   if (dst->res->format != PIPE_FORMAT_B8G8R8A8_UNORM || !(dst->res->bind & PIPE_BIND_SHADER_IMAGE))
      return false;
   int crv = hd ? 103206 : 91881, cbu = hd ? 121609 : 116130;
   int cgu = hd ? 12276 : 22554, cgv = hd ? 30679 : 46802;
   int ym = full_range ? 65536 : 76309, yo = full_range ? 0 : 16;
   if (!full_range) {
      crv = crv * 255 / 224;
      cbu = cbu * 255 / 224;
      cgu = cgu * 255 / 224;
      cgv = cgv * 255 / 224;
   }
   uint32_t ubo[16] = { 0 };
   ubo[0] = x;
   ubo[1] = y;
   ubo[2] = w;
   ubo[3] = h;
   ubo[4] = (uint32_t)crv;
   ubo[5] = (uint32_t)cbu;
   ubo[6] = (uint32_t)cgu;
   ubo[7] = (uint32_t)cgv;
   ubo[8] = (uint32_t)ym;
   ubo[9] = (uint32_t)yo;
   op2mtl_texture *tex[2] = { luma, chroma };
   return int_dispatch(dev, OP2_INT_YUV, ubo, w, h, 16, 16, 0, NULL, 2, tex, dst, level);
}

OP2MTL_API bool
op2mtl_yuv_to_bgra(op2mtl_device *dev, op2mtl_texture *luma, op2mtl_texture *chroma, uint32_t w, uint32_t h,
                   uint32_t full_range, uint32_t hd, op2mtl_texture *dst, uint32_t level, uint32_t x, uint32_t y)
{
   return op2mtl_yuv_to_bgra_gpu(dev, luma, chroma, w, h, full_range, hd, dst, level, x, y);
}

/* dispatchThreads:threadsPerThreadgroup: -- a grid of threads that need not divide into the groups (lower_grid) */
OP2MTL_API bool
op2mtl_dispatch_threads(op2mtl_device *dev, op2mtl_kernel *k, const uint32_t grid[3], const uint32_t threads[3],
                        const uint32_t *tg_lengths, unsigned num_tg)
{
   if (!threads[0] || !threads[1] || !threads[2])
      return true;
   const uint32_t groups[3] = { DIV_ROUND_UP(grid[0], threads[0]), DIV_ROUND_UP(grid[1], threads[1]),
                                DIV_ROUND_UP(grid[2], threads[2]) };
   return dispatch_common(dev, k, groups, threads, tg_lengths, num_tg, grid);
}

/* -- submission --------------------------------------------------------------------------------------- */

/* dev->lock held, after a commit: every 5 s, how many GPU jobs (batches) the commits took and what ended them */
static void
jobs_report(op2mtl_device *dev)
{
   static double last;
   static unsigned commits;
   static struct op2_fd_stat was;
   double now = now_ms();
   commits++;
   if (!last)
      last = now;
   if (now - last < 5000)
      return;
   struct op2_fd_stat s = op2_fd_stat;
   static unsigned passes, draws, clears_in, clears_own;
   /* a pass is at least one job. OP2Metal sends lines that start with "jobs " past its line limit (mtlLogSink). */
   if (s.total - was.total >= 50)
      say("jobs %u: commits %u passes %u draws %u, fetch %u+%u, read %u write %u dep %u cpu %u, clears %u+%u", s.total - was.total,
          commits, dev->passes - passes, dev->draws - draws, s.barrier_kept - was.barrier_kept,
          s.barrier_split - was.barrier_split, s.read_split - was.read_split, s.write_split - was.write_split,
          s.dep_split - was.dep_split, s.cpu_split - was.cpu_split, dev->clears_in - clears_in,
          dev->clears_own - clears_own);
   clears_in = dev->clears_in;
   clears_own = dev->clears_own;
   passes = dev->passes;
   draws = dev->draws;
   was = s;
   last = now;
   commits = 0;
}

OP2MTL_API uint64_t
op2mtl_commit(op2mtl_device *dev)
{
   pthread_mutex_lock(&dev->lock);
   struct pipe_fence_handle *f = NULL;
   dev->pipe->flush(dev->pipe, &f, 0);
   if (f && f->fence)
      fd_fence_flush(f->fence);   /* the commit's merged jobs: one kernel call, now */
   uint64_t id = 0;
   if (f) {
      id = ++dev->fence_seq;
      unsigned slot = (unsigned)(id % MAX_FENCES);
      dev->screen->fence_reference(dev->screen, &dev->fences[slot], NULL);
      dev->fences[slot] = f;
      dev->fence_ids[slot] = id;
   }
   jobs_report(dev);
   pthread_mutex_unlock(&dev->lock);
   return id;
}

OP2MTL_API bool
op2mtl_wait(op2mtl_device *dev, uint64_t id, uint64_t timeout_ns)
{
   if (!id)
      return true;
   pthread_mutex_lock(&dev->lock);
   unsigned slot = (unsigned)(id % MAX_FENCES);
   struct pipe_fence_handle *f = NULL;
   if (dev->fence_ids[slot] == id)
      dev->screen->fence_reference(dev->screen, &f, dev->fences[slot]);
   pthread_mutex_unlock(&dev->lock);
   if (!f)
      return true;   /* older than the ring: long done */
   bool done = dev->screen->fence_finish(dev->screen, NULL, f, timeout_ns);
   dev->screen->fence_reference(dev->screen, &f, NULL);
   return done;
}
