/*
 * Read-only FAT16 file reader for the phone's "modem" partition, where the Qualcomm firmware is (/image/ADSP.MDT, ...).
 * Plain C without kernel calls: tools/fat16-test.c runs the same code on the Mac against a copy of the partition.
 * 8.3 names only. Every number from the disk is checked before use.
 */
#ifndef _BSD_DEV_OP2_FAT16_H_
#define _BSD_DEV_OP2_FAT16_H_

/* Reads n sectors of 512 bytes, counted from the start of the partition. 0 = ok. */
typedef int (*op2_fat_read_t)(void *ctx, uint32_t sector, uint32_t n, uint8_t *buf);

struct op2_fat {
	op2_fat_read_t read;
	void          *ctx;
	uint32_t       total;          /* sectors in the volume */
	uint32_t       spc;            /* sectors per cluster */
	uint32_t       fat, fat_secs;
	uint32_t       root, root_secs;
	uint32_t       data;           /* first sector of cluster 2 */
	uint32_t       clusters;
	uint32_t       cached;         /* FAT sector in sec[], 0 = none */
	uint8_t        sec[512] __attribute__((aligned(64)));
	uint8_t        dir[512] __attribute__((aligned(64)));
};

static inline uint32_t op2_le16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static inline uint32_t op2_le32(const uint8_t *p) { return op2_le16(p) | op2_le16(p + 2) << 16; }

static inline int
op2_fat_open(struct op2_fat *f, op2_fat_read_t rd, void *ctx, uint32_t part_sectors)
{
	uint8_t *b = f->sec;
	f->read = rd;
	f->ctx = ctx;
	f->cached = 0;
	if (rd(ctx, 0, 1, b) != 0) return 1;
	if (b[510] != 0x55 || b[511] != 0xaa || op2_le16(b + 11) != 512) return 2;
	uint32_t res = op2_le16(b + 14), nfat = b[16], rootent = op2_le16(b + 17);
	f->spc = b[13];
	f->total = op2_le16(b + 19) ? op2_le16(b + 19) : op2_le32(b + 32);
	f->fat_secs = op2_le16(b + 22);
	if (f->spc == 0 || (f->spc & (f->spc - 1)) || res == 0 || nfat == 0 || nfat > 2 || f->fat_secs == 0 ||
	    rootent == 0 || (rootent & 15) || f->total == 0 || f->total > part_sectors) return 3;
	f->fat = res;
	f->root = res + nfat * f->fat_secs;
	f->root_secs = rootent / 16;
	f->data = f->root + f->root_secs;
	if (f->data >= f->total) return 4;
	f->clusters = (f->total - f->data) / f->spc;
	if (f->clusters < 4085 || f->clusters >= 65525 || (f->clusters + 2) > f->fat_secs * 256) return 5;   /* FAT16 only */
	return 0;
}

/* The next cluster of a chain, 0 = end of the chain, 1 = damaged */
static inline uint32_t
op2_fat_next(struct op2_fat *f, uint32_t cl)
{
	uint32_t s = f->fat + cl / 256;
	if (f->cached != s) {
		f->cached = 0;
		if (f->read(f->ctx, s, 1, f->sec) != 0) return 1;
		f->cached = s;
	}
	uint32_t v = op2_le16(f->sec + (cl % 256) * 2);
	if (v >= 0xfff8) return 0;
	return (v < 2 || v >= f->clusters + 2) ? 1 : v;
}

/* Looks for an 11-character name ("ADSP    MDT") in the root (dir = 0) or in a directory's chain. 0 = found. */
static inline int
op2_fat_find(struct op2_fat *f, uint32_t dir, const char *name11, int want_dir, uint32_t *cl_out, uint32_t *size_out)
{
	uint32_t cl = dir, guard = 0;
	for (;;) {
		uint32_t first = dir ? f->data + (cl - 2) * f->spc : f->root;
		uint32_t n = dir ? f->spc : f->root_secs;
		for (uint32_t s = 0; s < n; s++) {
			if (f->read(f->ctx, first + s, 1, f->dir) != 0) return 1;
			for (uint32_t o = 0; o < 512; o += 32) {
				const uint8_t *e = f->dir + o;
				int same = 1;
				if (e[0] == 0) return 2;
				if (e[0] == 0xe5 || (e[11] & 0x08)) continue;      /* deleted, volume label, long name */
				for (int i = 0; i < 11; i++) same &= e[i] == (uint8_t)name11[i];
				if (!same || !!(e[11] & 0x10) != !!want_dir) continue;
				*cl_out = op2_le16(e + 26);
				*size_out = op2_le32(e + 28);
				if (want_dir || *size_out) {
					if (*cl_out < 2 || *cl_out >= f->clusters + 2) return 3;
				}
				return 0;
			}
		}
		if (!dir) return 2;
		cl = op2_fat_next(f, cl);
		if (cl == 0) return 2;
		if (cl == 1 || ++guard > f->clusters) return 4;
	}
}

/* Reads a whole file. buf must hold size rounded up to 512. Neighbouring clusters are read together. 0 = ok. */
static inline int
op2_fat_load(struct op2_fat *f, uint32_t cl, uint32_t size, uint8_t *buf)
{
	uint32_t left = (size + 511) / 512;
	while (left) {
		uint32_t run = 1, next, last = cl;
		if (cl < 2) return 1;                                /* the chain ended before the file, or is damaged */
		while ((next = op2_fat_next(f, last)) == last + 1 && run * f->spc < left) { last = next; run++; }
		uint32_t n = run * f->spc;
		if (n > left) n = left;
		if (f->read(f->ctx, f->data + (cl - 2) * f->spc, n, buf) != 0) return 2;
		buf += n * 512;
		left -= n;
		cl = next;
	}
	return 0;
}

#endif
