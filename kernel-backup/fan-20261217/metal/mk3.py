import subprocess,os
D='/private/tmp/claude-501/s/897412136173/scratchpad/fan-metal/'
OM=open(D+'OP2Metal.m.orig').read(); OC=open(D+'op2mtl.c.orig').read(); OH=open(D+'op2mtl.h.orig').read()
def rep(s,a,b,n=1):
    assert s.count(a)==n,(s.count(a),a[:90]); return s.replace(a,b)
def out(name,pairs):
    txt=''
    for path,old,new in pairs:
        open(D+'w/a','w').write(old); open(D+'w/b','w').write(new)
        txt+=subprocess.run(['diff','-u','--label','a/'+path,'--label','b/'+path,D+'w/a',D+'w/b'],capture_output=True,text=True).stdout
        open(D+'w/'+name[:2]+'-'+os.path.basename(path),'w').write(new)
    open(D+'patches/'+name,'w').write(txt); print(name,txt.count('\n+')-txt.count('\n+++'),'lines added')

# --- 03: array setters, base vertex/instance, indirect, blend colour
NEW='''/*
 * 2026-12-17: the encoder calls SystemCheck's census found missing. A missing call was dropped with one `unimpl` line:
 * Maps binds its buffers with setVertexBuffers:offsets:withRange: and drew with none, and an engine's
 * drawIndexedPrimitives:...baseVertex:baseInstance: drew nothing. Indirect arguments are read back on the CPU (the GPU
 * work that writes them is waited for), then drawn as usual.
 */
static struct {
	bool (*draw_base)(op2mtl_device *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
	bool (*draw_indexed_base)(op2mtl_device *, uint32_t, uint32_t, uint32_t, op2mtl_buffer *, size_t, uint32_t, int32_t,
	                          uint32_t);
	void (*set_blend_color)(op2mtl_device *, const float[4]);
	bool (*buffer_read)(op2mtl_device *, op2mtl_buffer *, size_t, size_t, void *);
} EX;

static void
extraLookup(void)
{
	static int looked;
	if (looked || !gMtlHandle)
		return;
	looked = 1;
	EX.draw_base = dlsym(gMtlHandle, "op2mtl_draw_base");
	EX.draw_indexed_base = dlsym(gMtlHandle, "op2mtl_draw_indexed_base");
	EX.set_blend_color = dlsym(gMtlHandle, "op2mtl_set_blend_color");
	EX.buffer_read = dlsym(gMtlHandle, "op2mtl_buffer_read");
}

static BOOL
indirectArgs(id buffer, NSUInteger offset, uint32_t *out, size_t n)
{
	struct op2_buffer *b = buffer ? bufferOf(buffer) : NULL;
	extraLookup();
	if (!b || offset + n > b->length)
		return NO;
	if (b->gpu && EX.buffer_read)
		return EX.buffer_read(gMtl, b->gpu, offset, n, out);
	if (!b->bytes)
		return NO;
	memcpy(out, (const uint8_t *)b->bytes + offset, n);
	return YES;
}

static void
encSetVertexBuffers(id self, __unused SEL _cmd, const id __unsafe_unretained *buffers, const NSUInteger *offsets,
                    NSRange range)
{
	struct op2_encoder *e = encOf(self);
	for (NSUInteger i = 0; e && buffers && i < range.length; i++)
		encBind(e, 0, buffers[i], offsets ? offsets[i] : 0, range.location + i);
}

static void
encSetFragmentBuffers(id self, __unused SEL _cmd, const id __unsafe_unretained *buffers, const NSUInteger *offsets,
                      NSRange range)
{
	struct op2_encoder *e = encOf(self);
	for (NSUInteger i = 0; e && buffers && i < range.length; i++)
		encBind(e, 1, buffers[i], offsets ? offsets[i] : 0, range.location + i);
}

static void
encSetVertexTextures(id self, __unused SEL _cmd, const id __unsafe_unretained *textures, NSRange range)
{
	for (NSUInteger i = 0; textures && i < range.length; i++)
		encSetTexture(self, 0, textures[i], range.location + i);
}

static void
encSetFragmentTextures(id self, __unused SEL _cmd, const id __unsafe_unretained *textures, NSRange range)
{
	for (NSUInteger i = 0; textures && i < range.length; i++)
		encSetTexture(self, 1, textures[i], range.location + i);
}

static void
encSetVertexSamplers(id self, SEL _cmd, const id __unsafe_unretained *samplers, NSRange range)
{
	for (NSUInteger i = 0; samplers && i < range.length; i++)
		encSetVertexSampler(self, _cmd, samplers[i], range.location + i);
}

static void
encSetFragmentSamplers(id self, SEL _cmd, const id __unsafe_unretained *samplers, NSRange range)
{
	for (NSUInteger i = 0; samplers && i < range.length; i++)
		encSetFragmentSampler(self, _cmd, samplers[i], range.location + i);
}

/* the binding's own level-of-detail range is not applied: the sampler's is used */
static void
encSetVertexSamplerLod(id self, SEL _cmd, id sampler, __unused float lo, __unused float hi, NSUInteger index)
{
	encSetVertexSampler(self, _cmd, sampler, index);
}

static void
encSetFragmentSamplerLod(id self, SEL _cmd, id sampler, __unused float lo, __unused float hi, NSUInteger index)
{
	encSetFragmentSampler(self, _cmd, sampler, index);
}

/* one viewport and one scissor rectangle: the first, which is what a vertex function without viewport index uses */
static void
encSetViewports(id self, SEL _cmd, const MTLViewport *v, NSUInteger count)
{
	if (v && count)
		encSetViewport(self, _cmd, v[0]);
}

static void
encSetScissors(id self, SEL _cmd, const MTLScissorRect *r, NSUInteger count)
{
	if (r && count)
		encSetScissor(self, _cmd, r[0]);
}

static void
encSetBlendColor(id self, __unused SEL _cmd, float r, float g, float b, float a)
{
	extraLookup();
	if (encOf(self) && EX.set_blend_color)
		EX.set_blend_color(gMtl, (const float[4]){ r, g, b, a });
}

static void
encDrawBase(id self, SEL _cmd, NSUInteger prim, NSUInteger start, NSUInteger count, NSUInteger instances,
            NSUInteger baseInstance)
{
	struct op2_encoder *e = encOf(self);
	extraLookup();
	if (!count || !instances)
		return;
	if (!e || !e->drawable || !baseInstance || !EX.draw_base) {
		encDraw(self, _cmd, prim, start, count, instances);
		return;
	}
	drawDone(EX.draw_base(gMtl, (uint32_t)prim, (uint32_t)start, (uint32_t)count, (uint32_t)instances,
	                      (uint32_t)baseInstance));
}

static void
encDrawIndexedBase(id self, SEL _cmd, NSUInteger prim, NSUInteger count, NSUInteger itype, id ibuf, NSUInteger ioff,
                   NSUInteger instances, NSInteger baseVertex, NSUInteger baseInstance)
{
	struct op2_encoder *e = encOf(self);
	struct op2_buffer *ib = ibuf ? bufferOf(ibuf) : NULL;
	extraLookup();
	if (!count || !instances)
		return;
	if (!e || !e->drawable || !ib || !ib->gpu || (!baseVertex && !baseInstance) || !EX.draw_indexed_base) {
		encDrawIndexed(self, _cmd, prim, count, itype, ibuf, ioff, instances);
		return;
	}
	drawDone(EX.draw_indexed_base(gMtl, (uint32_t)prim, (uint32_t)count, (uint32_t)itype, ib->gpu, ioff,
	                              (uint32_t)instances, (int32_t)baseVertex, (uint32_t)baseInstance));
}

static void
encDrawIndirect(id self, SEL _cmd, NSUInteger prim, id buffer, NSUInteger offset)
{
	uint32_t a[4];   /* MTLDrawPrimitivesIndirectArguments: vertex count, instances, first vertex, first instance */
	if (encOf(self) && indirectArgs(buffer, offset, a, sizeof a))
		encDrawBase(self, _cmd, prim, a[2], a[0], a[1], a[3]);
}

static void
encDrawIndexedIndirect(id self, SEL _cmd, NSUInteger prim, NSUInteger itype, id ibuf, NSUInteger ioff, id buffer,
                       NSUInteger offset)
{
	uint32_t a[5];   /* ...Indexed...: index count, instances, first index, base vertex (signed), first instance */
	if (encOf(self) && indirectArgs(buffer, offset, a, sizeof a))
		encDrawIndexedBase(self, _cmd, prim, a[0], itype, ibuf, ioff + (NSUInteger)a[2] * (itype ? 4 : 2), a[1],
		                   (int32_t)a[3], a[4]);
}

static void encNothingV(__unused id self, __unused SEL _cmd) { }
static void encNothing1(__unused id self, __unused SEL _cmd, __unused NSUInteger a) { }
static void encNothing2(__unused id self, __unused SEL _cmd, __unused NSUInteger a, __unused NSUInteger b) { }
static void encNothing3(__unused id self, __unused SEL _cmd, __unused NSUInteger a, __unused NSUInteger b,
                        __unused NSUInteger c) { }
static void encNothing4(__unused id self, __unused SEL _cmd, __unused NSUInteger a, __unused NSUInteger b,
                        __unused NSUInteger c, __unused NSUInteger d) { }

static void
addEncoderExtras(Class E)
{
	static const struct { const char *sel; IMP imp; const char *types; } x[] = {
		{ "setVertexBuffers:offsets:withRange:", (IMP)encSetVertexBuffers, "v@:r^@r^Q{_NSRange=QQ}" },
		{ "setFragmentBuffers:offsets:withRange:", (IMP)encSetFragmentBuffers, "v@:r^@r^Q{_NSRange=QQ}" },
		{ "setVertexTextures:withRange:", (IMP)encSetVertexTextures, "v@:r^@{_NSRange=QQ}" },
		{ "setFragmentTextures:withRange:", (IMP)encSetFragmentTextures, "v@:r^@{_NSRange=QQ}" },
		{ "setVertexSamplerStates:withRange:", (IMP)encSetVertexSamplers, "v@:r^@{_NSRange=QQ}" },
		{ "setFragmentSamplerStates:withRange:", (IMP)encSetFragmentSamplers, "v@:r^@{_NSRange=QQ}" },
		{ "setVertexSamplerState:lodMinClamp:lodMaxClamp:atIndex:", (IMP)encSetVertexSamplerLod, "v@:@ffQ" },
		{ "setFragmentSamplerState:lodMinClamp:lodMaxClamp:atIndex:", (IMP)encSetFragmentSamplerLod, "v@:@ffQ" },
		{ "setViewports:count:", (IMP)encSetViewports, "v@:r^{?=dddddd}Q" },
		{ "setScissorRects:count:", (IMP)encSetScissors, "v@:r^{?=QQQQ}Q" },
		{ "setBlendColorRed:green:blue:alpha:", (IMP)encSetBlendColor, "v@:ffff" },
		{ "drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:", (IMP)encDrawBase, "v@:QQQQQ" },
		{ "drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:baseVertex:baseInstance:",
		  (IMP)encDrawIndexedBase, "v@:QQQ@QQqQ" },
		{ "drawPrimitives:indirectBuffer:indirectBufferOffset:", (IMP)encDrawIndirect, "v@:Q@Q" },
		{ "drawIndexedPrimitives:indexType:indexBuffer:indexBufferOffset:indirectBuffer:indirectBufferOffset:",
		  (IMP)encDrawIndexedIndirect, "v@:QQ@Q@Q" },
		/* resources are always resident and every job runs in order: nothing to do */
		{ "useResource:usage:", (IMP)encNothing2, "v@:@Q" },
		{ "useResource:usage:stages:", (IMP)encNothing3, "v@:@QQ" },
		{ "useResources:count:usage:", (IMP)encNothing3, "v@:r^@QQ" },
		{ "useResources:count:usage:stages:", (IMP)encNothing4, "v@:r^@QQQ" },
		{ "useHeap:", (IMP)encNothing1, "v@:@" },
		{ "useHeap:stages:", (IMP)encNothing2, "v@:@Q" },
		{ "updateFence:afterStages:", (IMP)encNothing2, "v@:@Q" },
		{ "waitForFence:beforeStages:", (IMP)encNothing2, "v@:@Q" },
		{ "setColorStoreAction:atIndex:", (IMP)encNothing2, "v@:QQ" },
		{ "setDepthStoreAction:", (IMP)encNothing1, "v@:Q" },
		{ "setStencilStoreAction:", (IMP)encNothing1, "v@:Q" },
		{ "textureBarrier", (IMP)encNothingV, "v@:" },
	};
	for (unsigned i = 0; i < sizeof x / sizeof x[0]; i++)
		class_addMethod(E, sel_registerName(x[i].sel), x[i].imp, x[i].types);
}

'''
m=rep(OM,"/* after a commit, under gPassLock: see the frame capture comment */\n",NEW+"/* after a commit, under gPassLock: see the frame capture comment */\n")
m=rep(m,"		                (IMP)encDrawIndexed, \"v@:QQQ@QQ\");\n		objc_registerClassPair(gRenderEncoderClass);","		                (IMP)encDrawIndexed, \"v@:QQQ@QQ\");\n		addEncoderExtras(E);\n		objc_registerClassPair(gRenderEncoderClass);")
# compute indirect
m=rep(m,"static void\ncencNothing(__unused id self, __unused SEL _cmd)\n","""static void
cencDispatchIndirect(id self, SEL _cmd, id buffer, NSUInteger offset, MTLSize threads)
{
	uint32_t a[3];   /* MTLDispatchThreadgroupsIndirectArguments */
	if (cencOf(self) && indirectArgs(buffer, offset, a, sizeof a) && a[0] && a[1] && a[2])
		cencDispatchGroups(self, _cmd, MTLSizeMake(a[0], a[1], a[2]), threads);
}

static void
cencNothing(__unused id self, __unused SEL _cmd)
""")
m=rep(m,"		class_addMethod(E, sel_registerName(\"dispatchType\"), (IMP)cencDispatchType, \"Q@:\");\n","""		class_addMethod(E, sel_registerName("dispatchThreadgroupsWithIndirectBuffer:indirectBufferOffset:threadsPerThreadgroup:"),
		                (IMP)cencDispatchIndirect, "v@:@Q{?=QQQ}");
		class_addMethod(E, sel_registerName("dispatchType"), (IMP)cencDispatchType, "Q@:");
""")
c=rep(OC,"""OP2MTL_API bool
op2mtl_draw(op2mtl_device *dev, uint32_t prim, uint32_t start, uint32_t count, uint32_t instances)
{""","""OP2MTL_API bool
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
{""")
c=rep(c,"struct pipe_draw_info info = { .mode = mode, .instance_count = MAX2(instances, 1) };","struct pipe_draw_info info = { .mode = mode, .instance_count = MAX2(instances, 1),\n                                     .start_instance = base_instance };")
c=rep(c,"""                    op2mtl_buffer *ib, size_t offset, uint32_t instances)
{""","""                    op2mtl_buffer *ib, size_t offset, uint32_t instances)
{
   return op2mtl_draw_indexed_base(dev, prim, count, index_type, ib, offset, instances, 0, 0);
}

OP2MTL_API bool
op2mtl_draw_indexed_base(op2mtl_device *dev, uint32_t prim, uint32_t count, uint32_t index_type, op2mtl_buffer *ib,
                         size_t offset, uint32_t instances, int32_t base_vertex, uint32_t base_instance)
{""")
c=rep(c,"                                     .instance_count = MAX2(instances, 1) };","                                     .instance_count = MAX2(instances, 1), .start_instance = base_instance };")
c=rep(c,"struct pipe_draw_start_count_bias sc = { .start = (unsigned)(offset / isize), .count = count };","struct pipe_draw_start_count_bias sc = { .start = (unsigned)(offset / isize), .count = count,\n                                               .index_bias = base_vertex };")
c=rep(c,"   bool no_fbfetch;                   /* OP2MTL_NOFBFETCH","   bool blend_color_set;              /* op2mtl_set_blend_color in this pass */\n   bool no_fbfetch;                   /* OP2MTL_NOFBFETCH")
c=rep(c,"   dev->pipe->set_framebuffer_state(dev->pipe, &fb);\n   for (unsigned i = 0; i < OP2MTL_MAX_COLOR; i++) {","""   dev->pipe->set_framebuffer_state(dev->pipe, &fb);
   if (dev->blend_color_set) {
      dev->pipe->set_blend_color(dev->pipe, &(struct pipe_blend_color){ 0 });
      dev->blend_color_set = false;
   }
   for (unsigned i = 0; i < OP2MTL_MAX_COLOR; i++) {""")
i=OH.index('OP2MTL_API bool op2mtl_draw_indexed(')
h=OH[:i]+'''/* 2026-12-17: optional symbols (OP2Metal looks them up) */
OP2MTL_API bool op2mtl_draw_base(op2mtl_device *dev, uint32_t primitive, uint32_t vertex_start, uint32_t vertex_count,
                                 uint32_t instance_count, uint32_t base_instance);
OP2MTL_API bool op2mtl_draw_indexed_base(op2mtl_device *dev, uint32_t primitive, uint32_t index_count,
                                         uint32_t index_type, op2mtl_buffer *index_buffer, size_t offset,
                                         uint32_t instance_count, int32_t base_vertex, uint32_t base_instance);
OP2MTL_API void op2mtl_set_blend_color(op2mtl_device *dev, const float rgba[4]);
'''+OH[i:]
out('03-encoder-calls.patch',[('userland/OP2Metal/OP2Metal.m',OM,m),('userland/op2mtl/op2mtl.c',OC,c),('userland/op2mtl/op2mtl.h',OH,h)])

# --- 04: ETC2/EAC
e=rep(OC,"   case 204: return PIPE_FORMAT_ASTC_4x4;","""   /* ETC2 and EAC (2026-12-17): fd4 samples them too (fd4_format.c); GLES-era games ship these */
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
   case 204: return PIPE_FORMAT_ASTC_4x4;""")
m=rep(OM,"	} else {\n		*bw = *bh = 1;\n		*bytes = (unsigned)bytesPerPixel(fmt);","	} else if (fmt >= 170 && fmt <= 183) {   /* ETC2 and EAC */\n		*bw = *bh = 4;\n		*bytes = fmt < 174 || fmt >= 180 ? 8 : 16;\n	} else {\n		*bw = *bh = 1;\n		*bytes = (unsigned)bytesPerPixel(fmt);") # etc2 block
out('04-etc2.patch',[('userland/op2mtl/op2mtl.c',OC,e),('userland/OP2Metal/OP2Metal.m',OM,m)])

# --- 05: MSAA at one sample
s=rep(OC,"""   if (d->sample_count > 1)
      return fail("pipeline: %u samples: MSAA is not done yet", d->sample_count);
""","""   if (d->sample_count > 1) {
      static unsigned said;
      if (said++ < 3)
         say("pipeline: %u samples: drawn with one (no antialiasing)", d->sample_count);
   }
""")
m=rep(OM,"	if (dev && t->textureType == 2 /* MTLTextureType2D */) {\n		t->gpu = M.texture_new(dev,","	if (dev && (t->textureType == 2 /* MTLTextureType2D */ || t->textureType == 4 /* 2DMultisample: one sample */)) {\n		t->gpu = M.texture_new(dev,")
m=rep(m,"textureSampleCount(__unused id self, __unused SEL _cmd)\n{\n	return 1;","textureSampleCount(id self, __unused SEL _cmd)\n{\n	struct op2_texture *t = textureOf(self);\n	if (t && t->textureType == 4 && [t->descriptor respondsToSelector:@selector(sampleCount)])\n		return [(MTLTextureDescriptor *)t->descriptor sampleCount];\n	return 1;")
m=rep(m,"	struct op2mtl_raster raster;   /* culling, winding, clip mode, bias as last set */\n","	struct op2mtl_raster raster;   /* culling, winding, clip mode, bias as last set */\n	id resolveFrom[OP2MTL_MAX_COLOR], resolveTo[OP2MTL_MAX_COLOR];   /* copied when the pass ends */\n	NSUInteger resolveLevel[OP2MTL_MAX_COLOR], resolveSlice[OP2MTL_MAX_COLOR];\n")
m=rep(m,"		MTLClearColor cc = a.clearColor;\n		/* 2026-12-09: a pass into a mip level","""		MTLClearColor cc = a.clearColor;
		NSUInteger lv = a.level, sl = a.slice;
		/* 2026-12-17: multisampling is drawn with one sample (edges stay jagged; before, such a pass drew nothing).
		 * A resolve-only pass draws straight into the resolve texture, the others copy into it at the end. */
		struct op2_texture *rs = a.resolveTexture ? textureOf(a.resolveTexture) : NULL;
		if (rs && rs->gpu && (a.storeAction == MTLStoreActionMultisampleResolve ||
		                      a.storeAction == MTLStoreActionStoreAndMultisampleResolve)) {
			if (a.storeAction == MTLStoreActionMultisampleResolve && a.loadAction != MTLLoadActionLoad) {
				tex = a.resolveTexture;
				t = rs;
				lv = a.resolveLevel;
				sl = a.resolveSlice;
			} else {
				e->resolveFrom[i] = tex;
				e->resolveTo[i] = a.resolveTexture;
				e->resolveLevel[i] = a.resolveLevel;
				e->resolveSlice[i] = a.resolveSlice;
			}
		}
		/* 2026-12-09: a pass into a mip level""")
m=rep(m,"		op2mtl_texture *target = t->gpu;\n		NSUInteger lv = a.level, sl = a.slice;\n","		op2mtl_texture *target = t->gpu;\n")
m=rep(m,"	unsigned rbd = ee ? gStat.draws - ee->drawsAtBegin : 0;\n	encoderClose(ee);\n","""	unsigned rbd = ee ? gStat.draws - ee->drawsAtBegin : 0;
	BOOL drew = ee && ee->gpu;
	encoderClose(ee);
	for (unsigned i = 0; ee && i < OP2MTL_MAX_COLOR; i++) {
		struct op2_texture *f = ee->resolveFrom[i] ? textureOf(ee->resolveFrom[i]) : NULL;
		if (drew && f)
			blitCopyTexture(nil, NULL, ee->resolveFrom[i], 0, 0, MTLOriginMake(0, 0, 0), MTLSizeMake(f->width, f->height, 1),
			                ee->resolveTo[i], ee->resolveSlice[i], ee->resolveLevel[i], MTLOriginMake(0, 0, 0));
		ee->resolveFrom[i] = ee->resolveTo[i] = nil;
	}
""")
m=rep(m,"	encoderClose((struct op2_encoder *)state);   /* an encoder dropped without endEncoding must not hold the lock */\n","""	struct op2_encoder *e = state;
	encoderClose(e);   /* an encoder dropped without endEncoding must not hold the lock */
	for (unsigned i = 0; i < OP2MTL_MAX_COLOR; i++)
		e->resolveFrom[i] = e->resolveTo[i] = nil;
""")
out('05-msaa-one-sample.patch',[('userland/OP2Metal/OP2Metal.m',OM,m),('userland/op2mtl/op2mtl.c',OC,s)])

# --- 06: argument encoder: nil instead of abort()
m=rep(OM,'	class_addMethod(device, sel_registerName("newCommandQueue"), (IMP)deviceNewQueue, "@@:");\n','''	/* argument buffers are tier 0 here; Metal's own method ends in abort() in newIndirectArgumentEncoderWithLayout: */
	class_addMethod(device, sel_registerName("newArgumentEncoderWithArguments:"), (IMP)deviceNoArgumentEncoder, "@@:@");
	class_addMethod(device, sel_registerName("newCommandQueue"), (IMP)deviceNewQueue, "@@:");
''')
m=rep(m,"/* Descriptor Stubs */\nstatic const struct stubSpec {","""static id
deviceNoArgumentEncoder(__unused id self, __unused SEL _cmd, __unused id arguments)
{
	return nil;
}

/* Descriptor Stubs */
static const struct stubSpec {""")
out('06-argument-encoder-nil.patch',[('userland/OP2Metal/OP2Metal.m',OM,m)])
