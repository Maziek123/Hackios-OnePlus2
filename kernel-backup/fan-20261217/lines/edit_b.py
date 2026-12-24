import sys
W=sys.argv[1]
def sub(p,pairs):
    s=open(p).read()
    for a,b in pairs:
        assert s.count(a)==1,(p,s.count(a),a[:70])
        s=s.replace(a,b)
    open(p,'w').write(s)
F=W+'/b/iokit/Kernel/arm/OP2Framebuffer.cpp'; G=W+'/b/iokit/Kernel/arm/OP2GPU.cpp'; U=W+'/b/bsd/dev/op2_usb.c'
sub(G,[
("static uint32_t gSurfFenceNext;\n",
"""static uint32_t gSurfFenceNext;

/*
 * 2026-12-17 (whole screenshots, op2_fb_shot_begin): the number of the last submission that named each screen page
 * (OP2Surface.h's carve-out slots), written before the GPU gets it; gPageSeq counts those submissions. op2_fb_shot_hold:
 * a page being copied; submissions that name it wait, 150 ms at most. The copy checks the number afterwards, so a
 * submission that slipped past the hold spoils that try, never the picture.
 */
#define OP2_PAGE_SLOTS 5
#define OP2_PAGE_BASE  0x03400000ULL   /* OP2_CARVEOUT_BASE, 8 MiB slots */
static volatile uint32_t gPageSeq, gPageLast[OP2_PAGE_SLOTS];
extern "C" {
volatile uint64_t op2_fb_shot_hold;
uint32_t op2_gpu_page_seq(void);
uint32_t op2_gpu_page_last(uint64_t phys);
}
static int
op2_gpu_page_slot(uint64_t phys)
{
	return phys >= OP2_PAGE_BASE && phys < OP2_PAGE_BASE + ((uint64_t)OP2_PAGE_SLOTS << 23) ?
	    (int)((phys - OP2_PAGE_BASE) >> 23) : -1;
}
uint32_t
op2_gpu_page_seq(void)
{
	return __atomic_load_n(&gPageSeq, __ATOMIC_SEQ_CST);
}
uint32_t
op2_gpu_page_last(uint64_t phys)
{
	int i = op2_gpu_page_slot(phys);
	return i < 0 ? 0 : __atomic_load_n(&gPageLast[i], __ATOMIC_SEQ_CST);
}
"""),
("	uint64_t step1At = mach_absolute_time(), wcBytes = 0;\n",
"""	/* a screenshot copies a page this submission names: wait (the lock is let go meanwhile; nothing was looked up yet) */
	for (int tries = 0; tries < 150 && op2_fb_shot_hold != 0; tries++) {
		uint64_t held = op2_fb_shot_hold;
		bool named = false;
		for (uint32_t i = 0; i < req->nr_bos && !named; i++) {
			struct op2_gpu_client_buffer *b = getBuffer(bos[i].handle);
			named = b && !b->owned && b->phys_addr != 0 && held >= b->phys_addr && held < b->phys_addr + b->size;
		}
		if (!named) {
			break;
		}
		IOLockUnlock(fLock);
		IOSleep(1);
		IOLockLock(fLock);
	}
	for (uint32_t i = 0; i < req->nr_bos; i++) {
		struct op2_gpu_client_buffer *b = getBuffer(bos[i].handle);
		int slot = b && !b->owned ? op2_gpu_page_slot(b->phys_addr) : -1;
		if (slot >= 0) {
			__atomic_store_n(&gPageLast[slot], __atomic_add_fetch(&gPageSeq, 1, __ATOMIC_SEQ_CST), __ATOMIC_SEQ_CST);
		}
	}
	__asm__ volatile("dsb sy" ::: "memory");
	uint64_t step1At = mach_absolute_time(), wcBytes = 0;
"""),
])
sub(F,[
("static uint32_t op2_fb_td_presents, op2_fb_td_same, op2_fb_td_same_young;\n",
"""static uint32_t op2_fb_td_presents, op2_fb_td_same, op2_fb_td_same_young;
/*
 * Whole screenshots (2026-12-17): the page on the panel and the GPU submission count when iOS handed that frame over
 * (SwapEnd). As long as no later submission named the page (OP2GPU.cpp, op2_gpu_page_last), it holds that frame.
 */
extern "C" {
extern volatile uint64_t op2_fb_shot_hold;
uint32_t op2_gpu_page_seq(void);
uint32_t op2_gpu_page_last(uint64_t phys);
bool op2_gpu_wait_surface(uint64_t phys, uint32_t timeout_ms);
}
static uint32_t op2_fb_swap_seq, op2_fb_taken_seq;                  /* fLock: of fPending, of the frame in present() */
static volatile uint32_t op2_fb_page_gen, op2_fb_page_id, op2_fb_page_seq;   /* gen odd: being changed */
static volatile uint64_t op2_fb_page_phys;                          /* 0: the panel shows a copy, not iOS's page */
static void
op2_fb_page_set(uint64_t phys, uint32_t id)
{
	__atomic_add_fetch(&op2_fb_page_gen, 1, __ATOMIC_SEQ_CST);
	op2_fb_page_phys = phys;
	op2_fb_page_id = id;
	op2_fb_page_seq = op2_fb_taken_seq;
	__atomic_add_fetch(&op2_fb_page_gen, 1, __ATOMIC_SEQ_CST);
}
"""),
("			memcpy(rec, fPending, OP2_FB_SWAP_REC_SIZE);\n			fDirty = false;\n",
"""			memcpy(rec, fPending, OP2_FB_SWAP_REC_SIZE);
			op2_fb_taken_seq = op2_fb_swap_seq;
			fDirty = false;
"""),
("			memcpy(fPending, rec, OP2_FB_SWAP_REC_SIZE);\n			fDirty = true;\n",
"""			memcpy(fPending, rec, OP2_FB_SWAP_REC_SIZE);
			op2_fb_swap_seq = op2_fb_taken_seq;
			fDirty = true;
"""),
("	memcpy(fPending, rec, OP2_FB_SWAP_REC_SIZE);\n	fDirty = true;\n	fLastSwapEndID",
"""	memcpy(fPending, rec, OP2_FB_SWAP_REC_SIZE);
	op2_fb_swap_seq = op2_gpu_page_seq();   /* its GPU work was submitted before the swap */
	fDirty = true;
	fLastSwapEndID"""),
("		op2_fb_scan_phys = direct_phys;\n","		op2_fb_scan_phys = direct_phys;\n		op2_fb_page_set(direct_phys, shown_id);\n"),
("			op2_fb_direct_cur = 0;\n","			op2_fb_direct_cur = 0;\n			op2_fb_page_set(0, 0);\n"),
])
sub(F,[("	op2_fb_direct_cur = 0;\n	fFrontBuf = fFlipIdx;\n","	op2_fb_direct_cur = 0;\n	op2_fb_page_set(0, 0);\n	fFrontBuf = fFlipIdx;\n")])
s=open(F).read()
import re
assert s.count("op2_fb_direct_cur = direct_phys + s->offset;\n")==2
s=re.sub(r"(\t+)op2_fb_direct_cur = direct_phys \+ s->offset;\n",lambda m:m[0]+m[1]+"op2_fb_page_set(0, 0);   /* scaled: not a page a screenshot can copy */\n",s)
i=s.index(" * 2026-12-14: the surface on screen, for a screenshot over the cable"); i=s.rindex("/*\n",0,i)
e="	OSSafeReleaseNULL(op2_fb_shot_s);\n}\n"; j=s.index(e)+len(e)
s=s[:i]+'''/*
 * 2026-12-14: the surface on screen, for a screenshot over the cable (bsd/dev/op2_usb.c, boot-arg op2remote=1). One
 * caller at a time (its one thread). RGB565, every div-th pixel.
 * 2026-12-17: sending takes about a second, so rows read from the page as they were sent could come from many frames.
 * Now begin() copies the whole picture first. It keeps the copy only if no GPU submission named the page between the
 * frame's SwapEnd and the end of the copy; submissions that name it wait meanwhile (op2_fb_shot_hold). No such moment in
 * 20 tries: no picture. Returns 0, -1 nothing on screen, -2 no whole frame, -3 not shown straight from iOS's page
 * (copy mode: the page cannot be checked), -4 no memory.
 */
#define OP2_FB_SHOT_W   540
#define OP2_FB_SHOT_H   960
static uint16_t *op2_fb_shot_buf;
extern "C" int op2_fb_shot_begin(uint32_t div, uint32_t *id, uint32_t *w, uint32_t *h);
extern "C" void op2_fb_shot_row(uint32_t y, uint16_t *out, uint32_t n);

/* one try: 0 a whole frame is in the buffer, 1 try again, < 0 as above */
static int
op2_fb_shot_try(uint32_t div, uint32_t *id, uint32_t *w, uint32_t *h, uint32_t *ms)
{
	static uint32_t line[1080 + 1];
	uint32_t gen = __atomic_load_n(&op2_fb_page_gen, __ATOMIC_SEQ_CST);
	uint64_t phys = op2_fb_page_phys;
	uint32_t sid = op2_fb_page_id, seq = op2_fb_page_seq;
	if ((gen & 1) != 0 || gen != __atomic_load_n(&op2_fb_page_gen, __ATOMIC_SEQ_CST)) {
		return 1;
	}
	if (phys == 0) {
		return op2_fb_last_shown == 0 ? -1 : -3;
	}
	OP2Surface *s = op2_surface_copy(sid);
	if (s == NULL) {
		return 1;   /* just freed: backboardd restarted */
	}
	IOPhysicalLength seg = 0;
	if (s->memory == NULL || s->kernelAddress() == 0 || s->width > 1080 || s->bytesPerRow < s->width * 4 ||
	    s->offset + (uint64_t)s->height * s->bytesPerRow > s->memory->getLength() ||
	    (uint64_t)s->memory->getPhysicalSegment(0, &seg) != phys) {
		s->release();
		return -1;
	}
	uint32_t ow = s->width / div, oh = s->height / div;
	if (ow > OP2_FB_SHOT_W) {
		ow = OP2_FB_SHOT_W;
	}
	if (oh > OP2_FB_SHOT_H) {
		oh = OP2_FB_SHOT_H;
	}
	uint64_t t0 = mach_absolute_time();
	op2_fb_shot_hold = phys;
	__asm__ volatile("dsb sy" ::: "memory");
	/* untouched since its SwapEnd? (the hold is up: a later submission waits, or changes the number) */
	bool ok = (int32_t)(op2_gpu_page_last(phys) - seq) <= 0 && op2_gpu_wait_surface(phys, 40);
	for (uint32_t y = 0; y < oh && ok; y++) {
		/* write-combined memory: whole rows in one go, pixel by pixel is several times slower */
		memcpy(line, (const void *)(s->kernelAddress() + s->offset + (uint64_t)(y * div) * s->bytesPerRow),
		    (size_t)s->width * 4);
		uint16_t *o = op2_fb_shot_buf + (size_t)y * OP2_FB_SHOT_W;
		for (uint32_t x = 0; x < ow; x++) {
			uint32_t p = line[x * div];   /* BGRA */
			o[x] = (uint16_t)(((p >> 8) & 0xf800) | ((p >> 5) & 0x07e0) | ((p >> 3) & 0x001f));
		}
		if ((y & 63) == 63) {
			ok = (int32_t)(op2_gpu_page_last(phys) - seq) <= 0;   /* spoiled: no need to go on */
		}
	}
	__asm__ volatile("dsb sy" ::: "memory");
	ok = ok && (int32_t)(op2_gpu_page_last(phys) - seq) <= 0;
	op2_fb_shot_hold = 0;
	__asm__ volatile("dsb sy" ::: "memory");
	*ms = (uint32_t)((mach_absolute_time() - t0) / 19200);
	*id = sid;
	*w = ow;
	*h = oh;
	s->release();
	return ok ? 0 : 1;
}

extern "C" int
op2_fb_shot_begin(uint32_t div, uint32_t *id, uint32_t *w, uint32_t *h)
{
	if (op2_fb_shot_buf == NULL) {
		op2_fb_shot_buf = (uint16_t *)IOMallocData(OP2_FB_SHOT_W * OP2_FB_SHOT_H * sizeof(uint16_t));   /* kept */
		if (op2_fb_shot_buf == NULL) {
			return -4;
		}
	}
	for (int i = 0; i < 20; i++) {
		uint32_t ms = 0;
		int r = op2_fb_shot_try(div, id, w, h, &ms);
		if (r == 0) {
			IOLog("OP2 FB: shot: one whole frame of surface %u, copied in %u ms, try %d\\n", *id, ms, i + 1);
		}
		if (r <= 0) {
			return r;
		}
		IOSleep(7);   /* no divisor of a frame: the next try lands elsewhere in it */
	}
	return -2;
}

extern "C" void
op2_fb_shot_row(uint32_t y, uint16_t *out, uint32_t n)
{
	if (op2_fb_shot_buf == NULL || y >= OP2_FB_SHOT_H || n > OP2_FB_SHOT_W) {
		bzero(out, n * sizeof(*out));
		return;
	}
	memcpy(out, op2_fb_shot_buf + (size_t)y * OP2_FB_SHOT_W, n * sizeof(*out));
}
'''+s[j:]
open(F,'w').write(s)
sub(U,[
("extern int op2_fb_shot_begin(uint32_t *id, uint32_t *w, uint32_t *h);    /* OP2Framebuffer.cpp: the surface on screen */\nextern void op2_fb_shot_row(uint32_t y, uint32_t div, uint16_t *out, uint32_t n);\nextern void op2_fb_shot_end(void);\n",
"/* OP2Framebuffer.cpp: copies one whole frame of the surface on screen; w, h: after the division */\nextern int op2_fb_shot_begin(uint32_t div, uint32_t *id, uint32_t *w, uint32_t *h);\nextern void op2_fb_shot_row(uint32_t y, uint16_t *out, uint32_t n);\n"),
("""	if (op2_fb_shot_begin(&id, &w, &ht) != 0) {
		printf("OP2 REMOTE: shot: nothing on screen\\n");
		return;
	}
	if (div < 2 || div > 8)
		div = 2;
	w = w / div > 540 ? 540 : w / div;
	ht /= div;
""","""	if (div < 2 || div > 8)
		div = 2;
	int err = op2_fb_shot_begin(div, &id, &w, &ht);
	if (err != 0) {
		printf("OP2 REMOTE: shot: %s\\n", err == -1 ? "nothing on screen" : err == -2 ? "no whole frame in 20 tries" :
		    err == -3 ? "the panel shows a copy, not iOS's page (op2fb_direct=0?)" : "no memory");
		return;
	}
"""),
("		op2_fb_shot_row(y, div, r, w);\n","		op2_fb_shot_row(y, r, w);\n"),
("	remote_dump = 0;\n	op2_fb_shot_end();\n","	remote_dump = 0;\n"),
])
