import sys
W=sys.argv[1]
def sub(p,pairs):
    s=open(p).read()
    for a,b in pairs:
        assert s.count(a)==1,(p,s.count(a),a[:70])
        s=s.replace(a,b)
    open(p,'w').write(s)
F=W+'/a/iokit/Kernel/arm/OP2Framebuffer.cpp'; G=W+'/a/iokit/Kernel/arm/OP2GPU.cpp'
sub(F,[
("volatile uint64_t op2_fb_scan_phys, op2_fb_scan_kick;\n}\n",
"""volatile uint64_t op2_fb_scan_phys, op2_fb_scan_kick;
bool op2_fb_transfer(uint64_t *phys, uint64_t *start, uint64_t *end, bool *counted);
}
/*
 * The last transfer to the panel (2026-12-17, TEARPROOF, log only): its page, and when its rows leave (mach time). Start:
 * the next TE, from the line counter read at the kick. End: 12.2 ms later (measured by the XFER probe), without the
 * margin op2_fb_scan_end has. counted false: the counter was unusable, kick to kick + 31 ms. Odd seq: being changed.
 */
static volatile uint32_t op2_fb_xf_seq;
static volatile uint64_t op2_fb_xf_phys, op2_fb_xf_start, op2_fb_xf_end;
static volatile bool op2_fb_xf_counted;
#define OP2_FB_XFER_TICKS 234240ULL   /* 12.2 ms at 19.2 MHz */
bool
op2_fb_transfer(uint64_t *phys, uint64_t *start, uint64_t *end, bool *counted)
{
	for (int i = 0; i < 100; i++) {
		uint32_t s = __atomic_load_n(&op2_fb_xf_seq, __ATOMIC_ACQUIRE);
		*phys = op2_fb_xf_phys;
		*start = op2_fb_xf_start;
		*end = op2_fb_xf_end;
		*counted = op2_fb_xf_counted;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if ((s & 1) == 0 && s == __atomic_load_n(&op2_fb_xf_seq, __ATOMIC_RELAXED)) {
			return *phys != 0;
		}
	}
	return false;
}
"""),
("		uint64_t end = op2_fb_last_kick + 31ULL * 19200ULL;\n",
"""		uint64_t end = op2_fb_last_kick + 31ULL * 19200ULL;
		uint64_t xf_start = op2_fb_last_kick, xf_end = end;
		bool xf_counted = false;
"""),
("				op2_fb_rel_counter_ok++;\n",
"""				op2_fb_rel_counter_ok++;
				xf_start = op2_fb_last_kick + (uint64_t)to_te * 165ULL;
				xf_end = xf_start + OP2_FB_XFER_TICKS;
				xf_counted = true;
"""),
("		op2_fb_scan_end = end;\n	}\n",
"""		op2_fb_scan_end = end;
		__atomic_add_fetch(&op2_fb_xf_seq, 1, __ATOMIC_ACQ_REL);
		op2_fb_xf_phys = op2_fb_scan_phys;
		op2_fb_xf_start = xf_start;
		op2_fb_xf_end = xf_end;
		op2_fb_xf_counted = xf_counted;
		__atomic_add_fetch(&op2_fb_xf_seq, 1, __ATOMIC_ACQ_REL);
	}
"""),
])
sub(G,[
("extern \"C\" volatile uint64_t op2_fb_scan_phys, op2_fb_scan_kick;   /* OP2Framebuffer.cpp: tearing diagnostic */\n",
"""extern "C" volatile uint64_t op2_fb_scan_phys, op2_fb_scan_kick;   /* OP2Framebuffer.cpp: tearing diagnostic */
extern "C" bool op2_fb_transfer(uint64_t *phys, uint64_t *start, uint64_t *end, bool *counted);
/*
 * TEARPROOF (2026-12-17, log only): does the GPU draw into the page while the panel is being sent it? TEARDIAG below
 * counts submissions that NAME the page, at any time after its kick. Here: only jobs whose commands set it as colour
 * target, and the time is the GPU's own (start and end of the job, always-on counter) against the transfer's.
 */
struct op2_gpu_tp_job {
	uint32_t fence, cnt0;            /* cnt0: the always-on counter at mach0 */
	uint64_t mach0, start, end;      /* start/end of the page's transfer */
	uint32_t page;
	bool counted;
};
static struct op2_gpu_tp_job gTpJob[256];   /* by fence, as the timestamp slots */
static struct {
	uint32_t draw, name, none, before, during, after, lost, guess, rows, rows_max;
} gTp;                                      /* since the last line */
static uint32_t gTpAllDuring, gTpAllDraw;   /* since boot */

/* 1: the commands set a colour target inside [lo, hi); 0: other targets only; -1: none found */
static int
op2_gpu_ib_target(const volatile uint32_t *ib, uint32_t words, uint64_t lo, uint64_t hi)
{
	int r = -1;
	if (words > 4096) {
		words = 4096;
	}
	for (uint32_t i = 0; i < words;) {
		uint32_t h = ib[i];
		if (h == 0x80000000u) {   /* type 2: filler */
			i++;
			continue;
		}
		uint32_t n = ((h >> 16) & 0x3fff) + 1;
		if ((h >> 30) == 3) {
			i += 1 + n;
			continue;
		}
		if ((h >> 30) != 0) {
			break;
		}
		uint32_t reg = h & 0x7fff;
		for (uint32_t k = 0; k < n && i + 1 + k < words; k++) {
			uint32_t a = reg + k;
			/* RB_MRT[0..7].BASE (0x20a4 + 5 * n + 2), RB_COPY_DEST_BASE */
			if ((a >= 0x20a4 && a < 0x20a4 + 40 && (a - 0x20a4) % 5 == 2) || a == 0x20fd) {
				uint32_t v = ib[i + 1 + k];
				if (v == 0) {
					continue;
				}
				if (v >= lo && v < hi) {
					return 1;
				}
				r = 0;
			}
		}
		i += 1 + n;
	}
	return r;
}

/* the GPU's lock held, from loadCollect: a retired job's start and end (always-on counter) */
static void
op2_gpu_tp_eval(uint32_t fence, uint32_t st, uint32_t en, bool valid)
{
	struct op2_gpu_tp_job *j = &gTpJob[fence & 255];
	if (j->fence != fence || fence == 0) {
		return;
	}
	j->fence = 0;
	if (!valid) {
		gTp.lost++;
		return;
	}
	if (!j->counted) {
		gTp.guess++;   /* the transfer's times are not known */
		return;
	}
	const int64_t slack = 9600;   /* 0.5 ms: closer than that to either end is not called "during" */
	int64_t s = (int64_t)j->mach0 + (int32_t)(st - j->cnt0), e = s + (int64_t)(en - st);
	int64_t a = (int64_t)j->start, b = (int64_t)j->end;
	if (e <= a + slack) {
		gTp.before++;
	} else if (s >= b - slack) {
		gTp.after++;
	} else {
		uint32_t y1 = s > a ? (uint32_t)((s - a) * 1920 / (b - a)) : 0;
		uint32_t y2 = e < b ? (uint32_t)((e - a) * 1920 / (b - a)) : 1920;
		gTp.during++;
		gTpAllDuring++;
		gTp.rows += y2 - y1;
		if (y2 - y1 > gTp.rows_max) {
			gTp.rows_max = y2 - y1;
		}
		if (gTpAllDuring <= 12 || (gTpAllDuring & 255) == 0) {
			op2_gpu_log("OP2 GPU TEARPROOF: #%u: job %u drew into page 0x%x for %lld us while rows %u to %u of it went to "
			    "the panel\\n", gTpAllDuring, fence, j->page, (e - s) * 10 / 192, y1, y2);
		}
	}
}
"""),
("""			fTsSkipped++;
			continue;
		}
		uint8_t t = fTsTag[f & 255] ? 1 : 0;
""","""			fTsSkipped++;
			op2_gpu_tp_eval(f, st, en, false);
			continue;
		}
		op2_gpu_tp_eval(f, st, en, true);
		uint8_t t = fTsTag[f & 255] ? 1 : 0;
"""),
("	static uint32_t sTdSurf, sTdHit[9];\n	{\n",
"""	static uint32_t sTdSurf, sTdHit[9];
	struct op2_gpu_tp_job tp;   /* the last transfer, when this submission names its page (page 0: it does not) */
	uint64_t tpPhys = 0, tpHi = 0;
	bzero(&tp, sizeof(tp));
	if (op2_fb_transfer(&tpPhys, &tp.start, &tp.end, &tp.counted)) {
		for (uint32_t i = 0; i < req->nr_bos; i++) {
			struct op2_gpu_client_buffer *b = getBuffer(bos[i].handle);
			if (b && !b->owned && b->phys_addr != 0 && tpPhys >= b->phys_addr && tpPhys < b->phys_addr + b->size) {
				tp.page = (uint32_t)b->phys_addr;
				tpHi = b->phys_addr + b->size;
				break;
			}
		}
	}
	{
"""),
("""			sTdHit[i] = 0;
		}
	}
""","""			sTdHit[i] = 0;
		}
		op2_gpu_log("OP2 GPU TEARPROOF: drew into the page on the panel DURING its transfer: %u jobs (%u since boot, of %u); "
		    "rows sent meanwhile avg %u max %u\\n", gTp.during, gTpAllDuring, gTpAllDraw,
		    gTp.during ? gTp.rows / gTp.during : 0, gTp.rows_max);
		op2_gpu_log("OP2 GPU TEARPROOF: all 512: %u jobs draw into the page last sent, %u only name it, %u show no target; "
		    "%u ended before its rows left, %u began after them, %u unknown\\n", gTp.draw, gTp.name, gTp.none,
		    gTp.before, gTp.after, gTp.lost + gTp.guess);
		bzero(&gTp, sizeof(gTp));
	}
"""),
("""		uint32_t fence = 0;

		if (!fOwner->submitIndirectBuffer(ib_phys, ib_words, &fence, true)) {
			ret = kIOReturnTimeout;
			break;
		}
""","""		uint32_t fence = 0;
		int tpDraws = 0;
		if (tp.page != 0 && b->kernel_addr) {
			tpDraws = op2_gpu_ib_target((const volatile uint32_t *)((uintptr_t)b->kernel_addr + cmds[i].submit_offset),
			    ib_words, tp.page, tpHi);
			if (tpDraws == 1) {
				gTp.draw++;
				gTpAllDraw++;
				tp.cnt0 = fOwner->readGPU(A4XX_RBBM_ALWAYSON_COUNTER_LO);
				tp.mach0 = mach_absolute_time();
			} else if (tpDraws == 0) {
				gTp.name++;
			} else {
				gTp.none++;
			}
		}

		if (!fOwner->submitIndirectBuffer(ib_phys, ib_words, &fence, true)) {
			ret = kIOReturnTimeout;
			break;
		}
		if (tpDraws == 1) {
			struct op2_gpu_tp_job *j = &gTpJob[fence & 255];
			IOLockLock(fOwner->fLock);
			if (j->fence != 0) {
				gTp.lost++;   /* never collected */
			}
			*j = tp;
			j->fence = fence;
			IOLockUnlock(fOwner->fLock);
		}
"""),
])
