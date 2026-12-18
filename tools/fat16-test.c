/* Runs the kernel's FAT16 reader (bsd/dev/op2_fat16.h) on a copy of the modem partition: IMAGE OUTDIR */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../xnu/xnu-8020.140.41/bsd/dev/op2_fat16.h"
static uint8_t *img; static uint32_t secs;
static int rd(void *c, uint32_t s, uint32_t n, uint8_t *b) { (void)c; if (s >= secs || n > secs - s) return 1; memcpy(b, img + (size_t)s * 512, (size_t)n * 512); return 0; }
static int load_all(const char *out, int quiet) {
	static struct op2_fat f; uint32_t dir, sz; int rc = op2_fat_open(&f, rd, NULL, secs), got = 0;
	if (rc) return -rc;
	if (op2_fat_find(&f, 0, "IMAGE      ", 1, &dir, &sz)) return -10;
	for (int i = -1; i < 17; i++) {
		char n[12] = "ADSP    MDT"; uint32_t cl;
		if (i >= 0) snprintf(n, sizeof n, "ADSP    B%02d", i);
		rc = op2_fat_find(&f, dir, n, 0, &cl, &sz);
		if (rc || sz > 16u << 20) { if (!quiet) printf("%s: not found (%d)\n", n, rc); continue; }
		uint8_t *b = malloc((sz + 511) & ~511u); rc = op2_fat_load(&f, cl, sz, b);
		if (!rc) got++;
		if (!rc && out) { char p[512]; snprintf(p, sizeof p, i < 0 ? "%s/adsp.mdt" : "%s/adsp.b%02d", out, i); FILE *o = fopen(p, "wb"); fwrite(b, 1, sz, o); fclose(o); }
		free(b);
	}
	return got;
}
int main(int c, char **v) {
	FILE *i = fopen(v[1], "rb"); fseek(i, 0, SEEK_END); long n = ftell(i); rewind(i); img = malloc(n); fread(img, 1, n, i); secs = n / 512; (void)c;
	printf("files read: %d\n", load_all(v[2], 0));
	/* damage the boot sector, the FATs and the directories: it must never read outside or hang */
	srand(1); long area = 600 * 512; uint8_t *keep = malloc(area); memcpy(keep, img, area);
	for (int t = 0; t < 3000; t++) { for (int k = 0; k < 1 + t % 40; k++) { long a = t % 3 ? rand() % area : rand() % 64; img[a] = rand(); } load_all(NULL, 1); memcpy(img, keep, area); }
	puts("damage runs: ok"); return 0;
}
