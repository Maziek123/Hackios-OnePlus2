/* Mac test of userland/op2audio/oslogfmt.h: clang packs the arguments exactly as os_log does, our text must equal printf's.
 * clang -g -fsanitize=address,undefined -Wno-format-security tools/oslog-test.c -framework CoreFoundation -o OUT && OUT */
#include <stdlib.h>
#include "../userland/op2audio/oslogfmt.h"
static int bad, n;
#define T(fmt, ...) do { \
	uint8_t b[__builtin_os_log_format_buffer_size(fmt, ##__VA_ARGS__)]; char x[600], y[600]; \
	__builtin_os_log_format(b, fmt, ##__VA_ARGS__); \
	osl_text(x, sizeof x, fmt, b, sizeof b); snprintf(y, sizeof y, fmt, ##__VA_ARGS__); n++; \
	if (strcmp(x, y)) { bad++; printf("DIFFERENT\n  ours   %s\n  printf %s\n", x, y); } \
	for (uint32_t k = 0; k <= sizeof b; k++) { uint8_t *c = malloc(k ? k : 1); memcpy(c, b, k); osl_text(x, sizeof x, fmt, c, k); free(c); } \
	for (size_t k = 0; k < 60; k++) { char *c = malloc(k ? k : 1); osl_text(c, k, fmt, b, sizeof b); free(c); } } while (0)
int
main(void)
{
	T("%25s:%-5d Could not create PhysicalDevice from UID: \"%s\", AudioObjectID: %u", "DeviceFactory_Aspen.cpp", 260, "Speaker", 41);
	T("%25s:%-5d EXCEPTION (result) [%s]: %d", "a.cpp", 7, "x", -50);
	T("rate %f %.2f %5.1f %g, 100%%", 48000.0, 0.333, 2.25, 1e-9);
	T("%u %d %x %X 0x%08x %llu %lld %ld %zu %hhu %hd", 4000000000u, -1, 0xabc, 0xdef, 0x42, 1ull << 60, -5ll, -6l, (size_t)9, (unsigned char)200, (short)-3);
	T("%p %c %s", (void *)0x1234, 'q', "");
	T("%.3s|%.*s|%*d", "abcdef", 2, "xyz", 6, 42);
	T("plain");
	printf("%d formats, %d different\n", n, bad);
	return bad != 0;
}
