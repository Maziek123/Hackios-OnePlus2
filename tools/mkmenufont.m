/*
 * mkmenufont.m: the boot menu's letters as a C table (2026-12-16). Mac only:
 *   clang -fobjc-arc tools/mkmenufont.m -framework Foundation -framework CoreText -framework CoreGraphics -o /tmp/mkmenufont
 *   /tmp/mkmenufont > shim/menu_font.h
 * Mukta Mahee (Ek Type, SIL Open Font License 1.1), as macOS ships it: printable ASCII, 3 sizes, 4-bit coverage, each
 * letter cropped to its own box. Two pixels a byte, the left one in the low half; every row starts on a byte.
 */
#import <Foundation/Foundation.h>
#import <CoreText/CoreText.h>
int main(void) { @autoreleasepool {
	struct { const char *id, *ps; double size; } f[] = {
		{ "big", "MuktaMahee-SemiBold", 64 }, { "row", "MuktaMahee-Medium", 48 }, { "sub", "MuktaMahee-Regular", 35 } };
	printf("/* made by tools/mkmenufont.m from Mukta Mahee (c) 2017 Ek Type, SIL Open Font License 1.1 */\n#pragma once\n#include <stdint.h>\n"
	       "struct menu_glyph { uint32_t at; int8_t x, y; uint8_t w, h, adv; };   /* y: from the baseline up to the box's top */\n"
	       "struct menu_font { const struct menu_glyph *glyph; const uint8_t *bits; };\n");
	for (int n = 0; n < 3; n++) {
		CTFontRef ct = CTFontCreateWithName((__bridge CFStringRef)@(f[n].ps), f[n].size, NULL);
		NSString *got = CFBridgingRelease(CTFontCopyPostScriptName(ct));
		if (![got isEqual:@(f[n].ps)]) { fprintf(stderr, "font %s missing (got %s)\n", f[n].ps, got.UTF8String); return 1; }
		NSMutableData *bits = [NSMutableData data]; NSMutableString *gl = [NSMutableString string];
		for (UniChar c = 32; c < 127; c++) {
			CGGlyph g; CGSize adv; CTFontGetGlyphsForCharacters(ct, &c, &g, 1);
			CTFontGetAdvancesForGlyphs(ct, kCTFontOrientationHorizontal, &g, &adv, 1);
			enum { W = 160, H = 160, OX = 40, OY = 60 };
			static uint8_t px[W * H]; memset(px, 0, sizeof px);
			CGColorSpaceRef cs = CGColorSpaceCreateDeviceGray();
			CGContextRef cg = CGBitmapContextCreate(px, W, H, 8, W, cs, kCGImageAlphaNone);
			CGContextSetGrayFillColor(cg, 1, 1); CGContextSetShouldSmoothFonts(cg, false);
			CGPoint p = { OX, OY }; CTFontDrawGlyphs(ct, &g, &p, 1, cg);
			CGContextRelease(cg); CGColorSpaceRelease(cs);
			int x0 = W, x1 = -1, y0 = H, y1 = -1;
			for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) if (px[y * W + x] >= 9) {
				if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y; }
			int w = x1 < 0 ? 0 : x1 - x0 + 1, h = y1 < 0 ? 0 : y1 - y0 + 1; unsigned long at = bits.length;
			for (int y = 0; y < h; y++) for (int x = 0; x < w; x += 2) {
				int a = (px[(y0 + y) * W + x0 + x] * 15 + 127) / 255, b = x + 1 < w ? (px[(y0 + y) * W + x0 + x + 1] * 15 + 127) / 255 : 0;
				uint8_t v = (uint8_t)(a | b << 4); [bits appendBytes:&v length:1]; }
			[gl appendFormat:@"{%lu,%d,%d,%d,%d,%d},", at, w ? x0 - OX : 0, h ? (H - OY) - y0 : 0, w, h, (int)lround(adv.width)];
			if (c % 8 == 7) [gl appendString:@"\n"];
		}
		printf("static const struct menu_glyph menu_%s_glyph[95] = {\n%s};\nstatic const uint8_t menu_%s_bits[%lu] = {\n", f[n].id, gl.UTF8String, f[n].id, (unsigned long)bits.length);
		const uint8_t *b = bits.bytes; for (NSUInteger i = 0; i < bits.length; i++) printf("%u,%s", b[i], i % 40 == 39 ? "\n" : "");
		printf("};\nstatic const struct menu_font menu_%s = { menu_%s_glyph, menu_%s_bits };\n", f[n].id, f[n].id, f[n].id);
		CFRelease(ct);
	}
} return 0; }
