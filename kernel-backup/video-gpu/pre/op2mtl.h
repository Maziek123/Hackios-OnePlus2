/*
 * op2mtl: the OnePlus 2's Metal driver core (G5), a C API over Mesa's freedreno (fd4) Gallium driver and the
 * AIR -> NIR front end. OP2Metal.bundle (the Metal plug-in CoreAnimation loads) is a thin shim over this:
 * it dlopens /usr/local/lib/op2mtl.dylib and maps each Metal call onto one of these.
 *
 * Numbers are METAL's own enums (MTLPixelFormat, MTLVertexFormat, MTLBlendFactor, ...), so the shim passes
 * them through unchanged; the conversion to Gallium is in one place, op2mtl.c.
 *
 * Execution model (first milestone): encoding goes straight into one Gallium context under the device's lock;
 * op2mtl_commit flushes and returns a fence, op2mtl_wait waits for it. Every call is safe from any thread.
 * Every failure is reported by a NULL / false return and a sentence in op2mtl_last_error().
 */
#ifndef OP2MTL_H
#define OP2MTL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OP2MTL_API __attribute__((visibility("default")))
#define OP2MTL_MAX_ATTRIBS 16
#define OP2MTL_MAX_BUFFERS 31
#define OP2MTL_MAX_COLOR 4
#define OP2MTL_MAX_FC 64   /* fixed_frag_lph_cph declares 58; backboardd sets 42+ by name (32 dropped the image constants) */

typedef struct op2mtl_device op2mtl_device;
typedef struct op2mtl_library op2mtl_library;
typedef struct op2mtl_pipeline op2mtl_pipeline;
typedef struct op2mtl_buffer op2mtl_buffer;
typedef struct op2mtl_texture op2mtl_texture;
typedef struct op2mtl_sampler op2mtl_sampler;

/* the version of this API: OP2Metal refuses a library with another one */
#define OP2MTL_VERSION 1
OP2MTL_API unsigned op2mtl_version(void);
OP2MTL_API const char *op2mtl_last_error(void);
/* a log sink (OP2Metal routes it to the kernel log); NULL = stderr */
OP2MTL_API void op2mtl_set_log(void (*fn)(const char *line));

/* -- device ------------------------------------------------------------------------------------------- */
OP2MTL_API op2mtl_device *op2mtl_device_open(void);
OP2MTL_API const char *op2mtl_device_name(op2mtl_device *dev);

/* -- libraries and pipelines ---------------------------------------------------------------------------- */
/* a .metallib in memory (copied) */
OP2MTL_API op2mtl_library *op2mtl_library_new(op2mtl_device *dev, const void *data, size_t size);
OP2MTL_API bool op2mtl_library_has(op2mtl_library *lib, const char *function);
OP2MTL_API void op2mtl_library_free(op2mtl_library *lib);

/* what a function takes, as MTLArgument says it (pipeline reflection, 2026-12-13: SpriteKit binds everything by name) */
struct op2mtl_argument {
   char name[64];
   uint32_t type;                 /* MTLArgumentType: 0 buffer, 1 threadgroup memory, 2 texture, 3 sampler */
   uint32_t index;                /* [[buffer(n)]], [[texture(n)]], [[sampler(n)]] */
   uint32_t access;               /* MTLArgumentAccess: 0 read only, 1 read write, 2 write only */
   uint32_t size, align;          /* buffers: the pointed-to type's */
   uint32_t texture_type;         /* MTLTextureType */
   uint32_t array_length;
   uint32_t data_type;            /* MTLDataType of a buffer's element (1 struct: not worked out) or a texture's texel */
   bool active, depth;
};
/* fills up to `max`, returns how many there are; 0 also when the function is not there */
OP2MTL_API unsigned op2mtl_function_arguments(op2mtl_library *lib, const char *function, struct op2mtl_argument *out,
                                              unsigned max);

struct op2mtl_constant {          /* one MTLFunctionConstantValues entry, by index (or by name) */
   uint32_t index;                /* OP2MTL_FC_BY_NAME: look `name` up in the function's air.function_constants */
   uint64_t bits;                 /* the value's bits, as Metal stores them (bool/int/uint/float/half) */
   char name[48];                 /* setConstantValue:type:withName: (iOS 15's QuartzCore sets them this way) */
};
#define OP2MTL_FC_BY_NAME 0xffffffffu

struct op2mtl_function {
   op2mtl_library *library;
   const char *name;
   unsigned num_constants;
   struct op2mtl_constant constants[OP2MTL_MAX_FC];
};

struct op2mtl_vertex_attribute {  /* MTLVertexAttributeDescriptor, by attribute index */
   uint32_t format;               /* MTLVertexFormat; 0 = invalid (unused) */
   uint32_t offset;
   uint32_t buffer_index;         /* Metal [[buffer(n)]] */
};

struct op2mtl_vertex_layout {     /* MTLVertexBufferLayoutDescriptor, by buffer index */
   uint32_t stride;               /* 0 = no layout at this index */
   uint32_t step_function;        /* MTLVertexStepFunction: 0 constant, 1 per vertex, 2 per instance */
   uint32_t step_rate;
};

struct op2mtl_color_attachment {  /* MTLRenderPipelineColorAttachmentDescriptor */
   uint32_t pixel_format;         /* MTLPixelFormat; 0 = no attachment */
   bool blending;
   uint32_t rgb_op, alpha_op;                 /* MTLBlendOperation */
   uint32_t src_rgb, dst_rgb, src_alpha, dst_alpha;   /* MTLBlendFactor */
   uint32_t write_mask;           /* MTLColorWriteMask: R=8 G=4 B=2 A=1 */
};

struct op2mtl_pipeline_desc {
   struct op2mtl_function vertex, fragment;
   struct op2mtl_vertex_attribute attributes[OP2MTL_MAX_ATTRIBS];
   struct op2mtl_vertex_layout layouts[OP2MTL_MAX_BUFFERS];
   struct op2mtl_color_attachment color[OP2MTL_MAX_COLOR];
   uint32_t sample_count;         /* 1 (MSAA is refused for now) */
};

OP2MTL_API op2mtl_pipeline *op2mtl_pipeline_new(op2mtl_device *dev, const struct op2mtl_pipeline_desc *desc);
OP2MTL_API void op2mtl_pipeline_free(op2mtl_pipeline *p);

/* -- memory ------------------------------------------------------------------------------------------- */
OP2MTL_API op2mtl_buffer *op2mtl_buffer_new(op2mtl_device *dev, size_t size);
OP2MTL_API void *op2mtl_buffer_contents(op2mtl_buffer *buf);   /* CPU pointer, valid for the buffer's life */
OP2MTL_API size_t op2mtl_buffer_length(op2mtl_buffer *buf);
OP2MTL_API void op2mtl_buffer_free(op2mtl_buffer *buf);

/* usage: MTLTextureUsage bits (1 read, 2 write, 4 render target) */
OP2MTL_API op2mtl_texture *op2mtl_texture_new(op2mtl_device *dev, uint32_t pixel_format, uint32_t width,
                                              uint32_t height, uint32_t mip_levels, uint32_t usage);
/* an IOSurface by IOSurfaceGetID(): the kernel imports its pages (kOP2Surface); stride = bytes per row */
OP2MTL_API op2mtl_texture *op2mtl_texture_from_iosurface(op2mtl_device *dev, uint32_t surface_id,
                                                         uint32_t pixel_format, uint32_t width,
                                                         uint32_t height, uint32_t stride);
/* one plane of a multi-plane IOSurface (e.g. 420v: plane 0 R8 luma, plane 1 RG8 chroma): offset = the plane's
 * byte offset in the surface, stride = the plane's bytes per row */
OP2MTL_API op2mtl_texture *op2mtl_texture_from_iosurface_plane(op2mtl_device *dev, uint32_t surface_id,
                                                               uint32_t pixel_format, uint32_t width,
                                                               uint32_t height, uint32_t stride, uint32_t offset);
OP2MTL_API bool op2mtl_texture_replace(op2mtl_texture *tex, uint32_t level, uint32_t x, uint32_t y,
                                       uint32_t w, uint32_t h, const void *bytes, size_t bytes_per_row);
OP2MTL_API bool op2mtl_texture_read(op2mtl_texture *tex, uint32_t level, uint32_t x, uint32_t y,
                                    uint32_t w, uint32_t h, void *bytes, size_t bytes_per_row);
/* GPU copy of a region between textures of the same block size (MTLBlitCommandEncoder copyFromTexture:...) */
OP2MTL_API bool op2mtl_texture_copy(op2mtl_texture *src, uint32_t src_level, uint32_t src_x, uint32_t src_y,
                                    uint32_t w, uint32_t h, op2mtl_texture *dst, uint32_t dst_level, uint32_t dst_x,
                                    uint32_t dst_y);
/* Blits and views (2026-12-09; extra symbols, OP2MTL_VERSION unchanged: OP2Metal looks them up with dlsym).
 * Copies, fills and buffer <-> texture copies wait for earlier GPU work on the resources, then run on the CPU, so
 * they land in encode order. Mipmaps are drawn on the GPU from the texture's (or view's) first level. A view shares
 * the texture's memory from level `base` (`count` levels, mtl_format 0 = same format, same block size only). */
OP2MTL_API bool op2mtl_buffer_copy(op2mtl_device *dev, op2mtl_buffer *src, size_t src_off, op2mtl_buffer *dst,
                                   size_t dst_off, size_t size);
OP2MTL_API bool op2mtl_buffer_fill(op2mtl_device *dev, op2mtl_buffer *buf, size_t off, size_t size, uint8_t value);
OP2MTL_API bool op2mtl_buffer_read(op2mtl_device *dev, op2mtl_buffer *buf, size_t off, size_t size, void *out);
OP2MTL_API bool op2mtl_buffer_to_texture(op2mtl_device *dev, op2mtl_buffer *buf, size_t off, size_t bytes_per_row,
                                         op2mtl_texture *tex, uint32_t level, uint32_t x, uint32_t y, uint32_t w,
                                         uint32_t h);
OP2MTL_API bool op2mtl_texture_to_buffer(op2mtl_device *dev, op2mtl_texture *tex, uint32_t level, uint32_t x,
                                         uint32_t y, uint32_t w, uint32_t h, op2mtl_buffer *buf, size_t off,
                                         size_t bytes_per_row);
OP2MTL_API bool op2mtl_texture_generate_mipmaps(op2mtl_device *dev, op2mtl_texture *tex);
/* Hardware colour conversion on the GPU: Y (R8) + interleaved CbCr (RG8) to a BGRA8 render target.
 * full_range is 420f-style full range (0: 420v video range); hd selects BT.709 (0: BT.601).
 * The destination region starts at (x, y) of `level` and receives `w` x `h` pixels. */
OP2MTL_API bool op2mtl_yuv_to_bgra(op2mtl_device *dev, op2mtl_texture *luma, op2mtl_texture *chroma,
                                    uint32_t w, uint32_t h, uint32_t full_range, uint32_t hd,
                                    op2mtl_texture *dst, uint32_t level, uint32_t x, uint32_t y);
OP2MTL_API op2mtl_texture *op2mtl_texture_view(op2mtl_texture *tex, uint32_t mtl_format, uint32_t base,
                                               uint32_t count);
/* Layers (2026-12-09): kind 0 2D (1 layer), 1 a 2D array, 2 a cube (6 layers: faces +X -X +Y -Y +Z -Z). Every per-level
 * call above works on a texture's (view's) first layer; a view of one layer is how OP2Metal reaches the others, and a
 * render pass into a view draws into its first level and layer. */
OP2MTL_API op2mtl_texture *op2mtl_texture_new_layers(op2mtl_device *dev, uint32_t mtl_format, uint32_t width,
                                                     uint32_t height, uint32_t mip_levels, uint32_t usage,
                                                     uint32_t kind, uint32_t layers);
OP2MTL_API op2mtl_texture *op2mtl_texture_view_layers(op2mtl_texture *tex, uint32_t mtl_format, uint32_t base,
                                                      uint32_t count, uint32_t layer, uint32_t nlayers,
                                                      uint32_t kind);
/* the same through MTLTextureSwizzleChannels: swz = red, green, blue, alpha, each MTLTextureSwizzle (0..5) */
OP2MTL_API op2mtl_texture *op2mtl_texture_view_swizzle(op2mtl_texture *tex, uint32_t mtl_format, uint32_t base,
                                                       uint32_t count, uint32_t layer, uint32_t nlayers,
                                                       uint32_t kind, const uint8_t swz[4]);
/* a supersampled texture (2x1 / 2x2 dst's size: OP2Metal's 2x / 4x multisampling) averaged into dst's level and slice */
OP2MTL_API bool op2mtl_texture_resolve(op2mtl_texture *src, op2mtl_texture *dst, uint32_t dst_level, uint32_t dst_slice);
OP2MTL_API void op2mtl_texture_free(op2mtl_texture *tex);

struct op2mtl_sampler_desc {      /* MTLSamplerDescriptor */
   uint32_t min_filter, mag_filter;   /* MTLSamplerMinMagFilter: 0 nearest, 1 linear */
   uint32_t mip_filter;               /* MTLSamplerMipFilter: 0 not mipmapped, 1 nearest, 2 linear */
   uint32_t s, t, r;                  /* MTLSamplerAddressMode */
   bool normalized;                   /* normalizedCoordinates */
   float lod_min, lod_max;
};
OP2MTL_API op2mtl_sampler *op2mtl_sampler_new(op2mtl_device *dev, const struct op2mtl_sampler_desc *desc);
OP2MTL_API void op2mtl_sampler_free(op2mtl_sampler *s);
/* the sampler with a binding's lod range [lo, hi] (owned by s, freed with it; s itself when it cannot) */
OP2MTL_API op2mtl_sampler *op2mtl_sampler_lod(op2mtl_sampler *s, float lo, float hi);

/* -- a render pass ------------------------------------------------------------------------------------ */
struct op2mtl_pass_attachment {
   op2mtl_texture *texture;       /* NULL = no attachment */
   uint32_t load_action;          /* MTLLoadAction: 0 don't care, 1 load, 2 clear */
   double clear[4];
};

OP2MTL_API bool op2mtl_pass_begin(op2mtl_device *dev, const struct op2mtl_pass_attachment color[OP2MTL_MAX_COLOR]);
OP2MTL_API void op2mtl_set_pipeline(op2mtl_device *dev, op2mtl_pipeline *p);
/* MTLViewport (origin x/y, width, height, znear, zfar) and MTLScissorRect */
OP2MTL_API void op2mtl_set_viewport(op2mtl_device *dev, double x, double y, double w, double h, double zn, double zf);
OP2MTL_API void op2mtl_set_scissor(op2mtl_device *dev, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
/* stage: 0 vertex, 1 fragment; a buffer may serve as stage-in vertex data AND a constant buffer at once */
OP2MTL_API void op2mtl_set_buffer(op2mtl_device *dev, unsigned stage, unsigned index, op2mtl_buffer *buf, size_t offset);
OP2MTL_API void op2mtl_set_buffer_offset(op2mtl_device *dev, unsigned stage, unsigned index, size_t offset);
/* setVertexBytes / setFragmentBytes: copied */
OP2MTL_API void op2mtl_set_bytes(op2mtl_device *dev, unsigned stage, unsigned index, const void *bytes, size_t length);
OP2MTL_API void op2mtl_set_texture(op2mtl_device *dev, unsigned stage, unsigned index, op2mtl_texture *tex);
OP2MTL_API void op2mtl_set_sampler(op2mtl_device *dev, unsigned stage, unsigned index, op2mtl_sampler *s);
/* MTLPrimitiveType; MTLIndexType 0 = uint16, 1 = uint32 */
OP2MTL_API bool op2mtl_draw(op2mtl_device *dev, uint32_t primitive, uint32_t vertex_start, uint32_t vertex_count,
                            uint32_t instance_count);
/* 2026-12-17: optional symbols (OP2Metal looks them up) */
OP2MTL_API bool op2mtl_draw_base(op2mtl_device *dev, uint32_t primitive, uint32_t vertex_start, uint32_t vertex_count,
                                 uint32_t instance_count, uint32_t base_instance);
OP2MTL_API bool op2mtl_draw_indexed_base(op2mtl_device *dev, uint32_t primitive, uint32_t index_count,
                                         uint32_t index_type, op2mtl_buffer *index_buffer, size_t offset,
                                         uint32_t instance_count, int32_t base_vertex, uint32_t base_instance);
OP2MTL_API void op2mtl_set_blend_color(op2mtl_device *dev, const float rgba[4]);
OP2MTL_API bool op2mtl_draw_indexed(op2mtl_device *dev, uint32_t primitive, uint32_t index_count,
                                    uint32_t index_type, op2mtl_buffer *index_buffer, size_t index_offset,
                                    uint32_t instance_count);
OP2MTL_API void op2mtl_pass_end(op2mtl_device *dev);

/* -- depth and stencil (2026-12-14) --------------------------------------------------------------------- *
 * Extra symbols, not counted in OP2MTL_VERSION: OP2Metal looks them up with dlsym and draws without depth when they
 * are missing. Depth formats are ordinary MTLPixelFormats of op2mtl_texture_new. A pass begins with no depth state
 * (always pass, no writes), stencil references 0, no culling, clockwise front faces, no bias and clipping. */
typedef struct op2mtl_depth_state op2mtl_depth_state;

struct op2mtl_stencil_face {      /* MTLStencilDescriptor */
   uint32_t compare;              /* MTLCompareFunction */
   uint32_t fail, depth_fail, pass;   /* MTLStencilOperation */
   uint32_t read_mask, write_mask;
};

struct op2mtl_depth_desc {        /* MTLDepthStencilDescriptor */
   uint32_t compare;              /* MTLCompareFunction */
   bool write;                    /* depthWriteEnabled */
   struct op2mtl_stencil_face front, back;
};
OP2MTL_API op2mtl_depth_state *op2mtl_depth_state_new(op2mtl_device *dev, const struct op2mtl_depth_desc *desc);
OP2MTL_API void op2mtl_depth_state_free(op2mtl_depth_state *s);

struct op2mtl_pass_depth {        /* MTLRenderPassDepthAttachmentDescriptor and ...Stencil... */
   op2mtl_texture *depth, *stencil;   /* NULL = no attachment; both set: the same texture (one depth/stencil buffer) */
   uint32_t depth_load, stencil_load; /* MTLLoadAction */
   double clear_depth;
   uint32_t clear_stencil;
};
/* op2mtl_pass_begin with a depth/stencil attachment; colour attachments may all be absent (a depth-only pass). A depth
 * attachment that cannot be used is said in the log and left out: the pass draws without it. */
OP2MTL_API bool op2mtl_pass_begin_depth(op2mtl_device *dev, const struct op2mtl_pass_attachment color[OP2MTL_MAX_COLOR],
                                        const struct op2mtl_pass_depth *zs);
OP2MTL_API void op2mtl_set_depth_state(op2mtl_device *dev, op2mtl_depth_state *s);   /* NULL = none */
OP2MTL_API void op2mtl_set_stencil_ref(op2mtl_device *dev, uint32_t front, uint32_t back);

struct op2mtl_raster {            /* the encoder's rasterizer calls, all at once; all zero = Metal's defaults */
   uint32_t cull;                 /* MTLCullMode: 0 none, 1 front, 2 back */
   uint32_t winding;              /* MTLWinding of front faces: 0 clockwise, 1 counter-clockwise */
   uint32_t clip;                 /* MTLDepthClipMode: 0 clip, 1 clamp */
   float bias, slope, clamp;      /* setDepthBias:slopeScale:clamp: */
};
OP2MTL_API void op2mtl_set_raster(op2mtl_device *dev, const struct op2mtl_raster *r);
/* Occlusion (2026-12-18, MTLVisibilityResultMode): a sample count over the draws between begin and end, inside a pass.
 * begin returns NULL when the driver has none; result waits for the GPU, gives the count and frees the query. */
OP2MTL_API void *op2mtl_occlusion_begin(op2mtl_device *dev);
OP2MTL_API void op2mtl_occlusion_end(op2mtl_device *dev, void *q);
OP2MTL_API bool op2mtl_occlusion_result(op2mtl_device *dev, void *q, uint64_t *count);
/* A depth-only pipeline (no fragment function): op2mtl_pipeline_new with fragment.library NULL and a fragment.name for
 * the log. Only for a dylib that has op2mtl_pass_begin_depth. */

/* -- compute (2026-12-08) ------------------------------------------------------------------------------- *
 * Extra symbols, not counted in OP2MTL_VERSION: OP2Metal looks them up one by one and offers no compute encoder
 * when they are missing. Bindings go through op2mtl_set_buffer / set_bytes / set_texture / set_sampler with stage
 * OP2MTL_STAGE_COMPUTE; a texture bound there is a sampled texture or a storage image, as the kernel declares it
 * (a written one must have been made with MTLTextureUsageShaderWrite). */
#define OP2MTL_STAGE_COMPUTE 2
typedef struct op2mtl_kernel op2mtl_kernel;
OP2MTL_API op2mtl_kernel *op2mtl_kernel_new(op2mtl_device *dev, const struct op2mtl_function *fn);
OP2MTL_API void op2mtl_kernel_free(op2mtl_kernel *k);
/* maxTotalThreadsPerThreadgroup; static threadgroup memory in bytes */
OP2MTL_API unsigned op2mtl_kernel_max_threads(op2mtl_kernel *k);
OP2MTL_API unsigned op2mtl_kernel_static_threadgroup_bytes(op2mtl_kernel *k);
/* dispatchThreadgroups:threadsPerThreadgroup: (outside any render pass); groups and threads are x, y, z */
OP2MTL_API bool op2mtl_dispatch(op2mtl_device *dev, op2mtl_kernel *k, const uint32_t groups[3],
                                const uint32_t threads[3]);
/* the same, with the encoder's setThreadgroupMemoryLength:atIndex: lengths: tg_lengths[i] bytes for
 * [[threadgroup(i)]], i < num_tg (num_tg at most OP2MTL_MAX_THREADGROUP_ARGS; NULL/0: none set). Each is rounded
 * up to 16 and laid out in index order past the kernel's static threadgroup memory; the whole must fit the GPU's
 * (32 KiB on the A4xx), or the dispatch fails. op2mtl_dispatch is this with no lengths. */
#define OP2MTL_MAX_THREADGROUP_ARGS 16
OP2MTL_API bool op2mtl_dispatch_tg(op2mtl_device *dev, op2mtl_kernel *k, const uint32_t groups[3],
                                   const uint32_t threads[3], const uint32_t *tg_lengths, unsigned num_tg);

/* dispatchThreads:threadsPerThreadgroup: (2026-12-19): `grid` threads in groups of `threads`, the edge groups smaller
 * where the grid does not divide (as launches of whole and edge groups; the kernel sees the whole grid) */
OP2MTL_API bool op2mtl_dispatch_threads(op2mtl_device *dev, op2mtl_kernel *k, const uint32_t grid[3],
                                        const uint32_t threads[3], const uint32_t *tg_lengths, unsigned num_tg);

/* -- submission --------------------------------------------------------------------------------------- */
/* everything encoded so far goes to the GPU; returns a fence (0 = nothing to wait for) */
OP2MTL_API uint64_t op2mtl_commit(op2mtl_device *dev);
/* true when it completed; timeout_ns 0 = poll */
OP2MTL_API bool op2mtl_wait(op2mtl_device *dev, uint64_t fence, uint64_t timeout_ns);

#ifdef __cplusplus
}
#endif
#endif
