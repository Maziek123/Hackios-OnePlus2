/*
 * cleartest DYLIB METALLIB: what a colour clear leaves behind, on the phone, offscreen (2026-12-17, clears inside the pass's job).
 * Run it twice, with OP2MTL_CLEARJOB=1 (clears as GPU jobs of their own) and without: the "pixels" lines must be the same.
 * Each line: a hash of every pixel read back. Each case also checks itself where the right answer is known. Then the time of a
 * full-screen clear with one full-screen draw on top, as a game's frame has. Nothing is shown and no file is written.
 */
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "op2mtl.h"

#define FN(n) static __typeof__(op2mtl_##n) *n
FN(device_open); FN(device_name); FN(last_error); FN(library_new); FN(pipeline_new); FN(texture_new); FN(texture_read);
FN(texture_free); FN(pass_begin); FN(pass_begin_depth); FN(set_pipeline); FN(set_bytes); FN(draw); FN(pass_end); FN(commit); static __typeof__(op2mtl_wait) *wait_gpu;

static op2mtl_device *dev;
static op2mtl_library *lib;
static int bad;

static double
ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

static op2mtl_pipeline *
pipe_for(uint32_t fmt)
{
	struct op2mtl_pipeline_desc d;
	memset(&d, 0, sizeof(d));
	d.vertex = (struct op2mtl_function){ .library = lib, .name = "rect_v" };
	d.fragment = (struct op2mtl_function){ .library = lib, .name = "rect_f" };
	d.color[0] = (struct op2mtl_color_attachment){ .pixel_format = fmt, .write_mask = 15 };
	d.sample_count = 1;
	op2mtl_pipeline *p = pipeline_new(dev, &d);
	if (p == NULL)
		printf("FAIL pipeline for format %u: %s\n", fmt, last_error()), bad++;
	return p;
}

static void
rect(op2mtl_pipeline *p, float x0, float y0, float x1, float y1, const float c[4])
{
	const float r[8] = { x0, y0, x1, y1, 0.5f };
	set_pipeline(dev, p);
	set_bytes(dev, 0, 0, r, sizeof(r));
	set_bytes(dev, 1, 0, c, 4 * sizeof(float));
	if (!draw(dev, 4 /* triangle strip */, 0, 4, 1))
		printf("FAIL draw: %s\n", last_error()), bad++;
}

static bool
go(void)
{
	uint64_t f = commit(dev);
	if (wait_gpu(dev, f, 2000000000ull))
		return true;
	printf("FAIL: the GPU did not finish in 2 s\n");
	exit(1);
}

int
main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	void *h = argc == 3 ? dlopen(argv[1], RTLD_NOW | RTLD_LOCAL) : NULL;
	if (h == NULL) {
		printf("usage: cleartest DYLIB METALLIB (%s)\n", argc == 3 ? dlerror() : "");
		return 2;
	}
#define GET(n) if ((n = (__typeof__(n))dlsym(h, "op2mtl_" #n)) == NULL) return printf("no op2mtl_" #n "\n"), 2
	GET(device_open); GET(device_name); GET(last_error); GET(library_new); GET(pipeline_new); GET(texture_new); GET(texture_read);
	GET(texture_free); GET(pass_begin); GET(pass_begin_depth); GET(set_pipeline); GET(set_bytes); GET(draw); GET(pass_end);
	GET(commit);
	if ((wait_gpu = (__typeof__(wait_gpu))dlsym(h, "op2mtl_wait")) == NULL) return 2;
	FILE *f = fopen(argv[2], "rb");
	static char ml[1 << 18];
	size_t n = f ? fread(ml, 1, sizeof(ml), f) : 0;
	if ((dev = device_open()) == NULL || n == 0 || (lib = library_new(dev, ml, n)) == NULL)
		return printf("FAIL start: %s\n", last_error()), 1;
	printf("%s, clears %s\n", device_name(dev), getenv("OP2MTL_CLEARJOB") ? "as jobs of their own" : "as the library does them");

	static const struct { uint32_t fmt, bpp; const char *name; } fm[] = { { 80, 4, "BGRA8" }, { 81, 4, "BGRA8 sRGB" },
		{ 70, 4, "RGBA8" }, { 90, 4, "RGB10A2" }, { 115, 8, "RGBA16F" }, { 10, 1, "R8" }, { 30, 2, "RG8" } };
	static const uint32_t size[][2] = { { 1080, 1920 }, { 208, 26 }, { 37, 53 }, { 1, 1 } };
	static const float clr[4] = { 0.73f, 0.25f, 0.5f, 0.8f }, red[4] = { 1, 0, 0, 1 }, blue[4] = { 0, 0, 1, 1 };
	uint8_t *px = malloc(1080 * 1920 * 8);
	for (unsigned i = 0; i < sizeof(fm) / sizeof(fm[0]); i++) {
		op2mtl_pipeline *p = pipe_for(fm[i].fmt);
		for (unsigned s = 0; p != NULL && s < 4; s++)
			for (unsigned k = 0; k < 4; k++) {
				/* 0 clear only; 1 clear, then a red middle; 2 the same, then a second pass that loads; 3 with depth */
				static const char *const what[] = { "clear", "clear+draw", "clear+draw, load+draw", "clear+draw, depth" };
				uint32_t W = size[s][0], H = size[s][1];
				op2mtl_texture *t = texture_new(dev, fm[i].fmt, W, H, 1, 1 | 4);
				op2mtl_texture *z = k == 3 ? texture_new(dev, 252, W, H, 1, 4) : NULL;
				if (t == NULL || (k == 3 && z == NULL)) {
					printf("%s %ux%u: no texture (%s)\n", fm[i].name, W, H, last_error());
					continue;
				}
				struct op2mtl_pass_attachment a[OP2MTL_MAX_COLOR];
				memset(a, 0, sizeof(a));
				a[0] = (struct op2mtl_pass_attachment){ t, 2, { clr[0], clr[1], clr[2], clr[3] } };
				struct op2mtl_pass_depth d = { .depth = z, .depth_load = 2, .clear_depth = 1.0 };
				if (!(k == 3 ? pass_begin_depth(dev, a, &d) : pass_begin(dev, a)))
					printf("FAIL pass: %s\n", last_error()), bad++;
				if (k > 0)
					rect(p, -0.5f, -0.5f, 0.5f, 0.5f, red);
				pass_end(dev);
				if (k == 2) {
					a[0].load_action = 1;
					pass_begin(dev, a);
					rect(p, 0.5f, 0.5f, 1.0f, 1.0f, blue);
					pass_end(dev);
				}
				go();
				size_t row = (size_t)W * fm[i].bpp;
				memset(px, 0xa5, row * H);
				if (!texture_read(t, 0, 0, 0, W, H, px, row))
					printf("FAIL read: %s\n", last_error()), bad++;
				uint64_t x = 1469598103934665603ull;
				for (size_t b = 0; b < row * H; b++)
					x = (x ^ px[b]) * 1099511628211ull;
				printf("pixels %s %ux%u %s: %016llx\n", fm[i].name, W, H, what[k], (unsigned long long)x);
				if (fm[i].fmt == 80 && W > 1) {   /* BGRA8: the corner is the clear colour, the middle red (with a draw) */
					const uint8_t *c = px, *m = px + (H / 2) * row + (W / 2) * 4;
					static const uint8_t want[4] = { 128, 64, 186, 204 };
					bool ok = true;
					for (int q = 0; q < 4; q++)
						ok &= abs(c[q] - want[q]) <= 1 && (k > 0 ? m[q] == (q >= 2 ? 255 : 0) : abs(m[q] - want[q]) <= 1);
					if (k == 2)   /* y up in clip space: the second pass's corner is at the top right */
						ok &= px[row - 4] == 255 && px[row - 3] == 0 && px[row - 2] == 0;
					if (!ok)
						printf("FAIL %s %ux%u %s: corner %u %u %u %u, middle %u %u %u %u\n", fm[i].name, W, H, what[k],
						    c[0], c[1], c[2], c[3], m[0], m[1], m[2], m[3]), bad++;
				}
				texture_free(t);
				if (z != NULL)
					texture_free(z);
			}
	}
	/* two colour attachments, as every backboardd pass has: each keeps its own clear colour. m 0 both cleared, 1 only the first,
	 * 2 only the second (the other is loaded: it holds blue from a pass before); then a red middle into the first. */
	for (unsigned i = 0; i < 2; i++)
		for (unsigned s = 0; s < 3; s++)
			for (unsigned m = 0; m < 3; m++) {
				uint32_t W = size[s][0], H = size[s][1], f1 = i ? 115 : 80, bpp[2] = { 4, i ? 8 : 4 };
				op2mtl_texture *t[2] = { texture_new(dev, 80, W, H, 1, 1 | 4), texture_new(dev, f1, W, H, 1, 1 | 4) };
				struct op2mtl_pipeline_desc d;
				memset(&d, 0, sizeof(d));
				d.vertex = (struct op2mtl_function){ .library = lib, .name = "rect_v" };
				d.fragment = (struct op2mtl_function){ .library = lib, .name = "rect_f" };
				d.color[0] = (struct op2mtl_color_attachment){ .pixel_format = 80, .write_mask = 15 };
				d.color[1] = (struct op2mtl_color_attachment){ .pixel_format = f1, .write_mask = 0 };
				d.sample_count = 1;
				op2mtl_pipeline *two = t[0] && t[1] ? pipeline_new(dev, &d) : NULL;
				if (two == NULL) {
					printf("FAIL two attachments: %s\n", last_error()), bad++;
					continue;
				}
				struct op2mtl_pass_attachment a[OP2MTL_MAX_COLOR];
				for (int q = 0; q < 2; q++) {   /* each alone first: blue */
					memset(a, 0, sizeof(a));
					a[0] = (struct op2mtl_pass_attachment){ t[q], 2, { 0, 0, 1, 1 } };
					pass_begin(dev, a);
					pass_end(dev);
				}
				memset(a, 0, sizeof(a));
				a[0] = (struct op2mtl_pass_attachment){ t[0], m == 2 ? 1 : 2, { 0, 1, 0, 1 } };
				a[1] = (struct op2mtl_pass_attachment){ t[1], m == 1 ? 1 : 2, { 1, 1, 0, 1 } };
				if (!pass_begin(dev, a))
					printf("FAIL pass: %s\n", last_error()), bad++;
				rect(two, -0.5f, -0.5f, 0.5f, 0.5f, red);
				pass_end(dev);
				go();
				for (int q = 0; q < 2; q++) {
					size_t row = (size_t)W * bpp[q];
					memset(px, 0xa5, row * H);
					if (!texture_read(t[q], 0, 0, 0, W, H, px, row))
						printf("FAIL read: %s\n", last_error()), bad++;
					uint64_t x = 1469598103934665603ull;
					for (size_t b = 0; b < row * H; b++)
						x = (x ^ px[b]) * 1099511628211ull;
					printf("pixels two %s %ux%u load %u, attachment %d: %016llx\n", i ? "BGRA8+RGBA16F" : "BGRA8+BGRA8", W, H, m, q,
					    (unsigned long long)x);
					if (bpp[q] != 4)
						continue;
					/* the corner, as BGRA: blue when loaded, else green (first) or yellow (second); the middle red in the first */
					uint32_t c = *(uint32_t *)px, mid = *(uint32_t *)(px + (H / 2) * row + (W / 2) * 4);
					uint32_t want = (q ? m == 1 : m == 2) ? 0xff0000ff : q ? 0xffffff00 : 0xff00ff00;
					if (c != want || mid != (q ? want : 0xffff0000))
						printf("FAIL two %ux%u load %u, attachment %d: corner %08x middle %08x, not %08x\n", W, H, m, q, c, mid, want), bad++;
				}
				texture_free(t[0]);
				texture_free(t[1]);
			}
	op2mtl_pipeline *p = pipe_for(80);
	op2mtl_texture *t = texture_new(dev, 80, 1080, 1920, 1, 1 | 4);
	for (int round = 0; p != NULL && t != NULL && round < 3; round++) {
		double t0 = ms();
		for (int i = 0; i < 100; i++) {
			struct op2mtl_pass_attachment a[OP2MTL_MAX_COLOR] = { { t, 2, { 0.73, 0.73, 0.73, 1 } } };
			pass_begin(dev, a);
			rect(p, -1, -1, 1, 1, clr);
			pass_end(dev);
			go();
		}
		printf("time: 1080x1920 clear + full-screen draw: %.2f ms a frame\n", (ms() - t0) / 100);
	}
	printf("%s\n", bad ? "FAILED" : "checks passed");
	return bad != 0;
}
