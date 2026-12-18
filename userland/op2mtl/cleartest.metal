/* for cleartest.c: a rectangle out of the vertex number (buffer 0: x0 y0 x1 y1 in clip space, z), one colour (buffer 0) */
#include <metal_stdlib>
using namespace metal;
struct V { float4 p [[position]]; };
vertex V rect_v(uint i [[vertex_id]], constant float4 *r [[buffer(0)]]) {
	V o;
	o.p = float4((i & 1) ? r[0].z : r[0].x, (i & 2) ? r[0].w : r[0].y, r[1].x, 1.0);
	return o;
}
fragment float4 rect_f(constant float4 *c [[buffer(0)]]) { return c[0]; }
