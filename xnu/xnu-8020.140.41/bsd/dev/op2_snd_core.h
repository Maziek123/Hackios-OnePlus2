/*
 * Talking to the running sound processor (ADSP) of the OnePlus 2: SMD channel, APR messages, one 48 kHz stereo stream to
 * the loudspeaker's port. Formats: LineageOS 15.1 apr_audio-v2.h, q6afe.c, q6adm.c, q6asm.c, apr_tal.c, smd.c.
 *
 * No kernel calls here: tools/snd-test.c runs the same code on the Mac against a pretend ADSP.
 * One thread uses it. All shared memory is device memory: aligned 32-bit words, single bytes for the flags.
 */
#ifndef _BSD_DEV_OP2_SND_CORE_H_
#define _BSD_DEV_OP2_SND_CORE_H_

#define SND_FRAMES   480U                    /* one buffer: 10 ms at 48 kHz */
#define SND_BYTES    (SND_FRAMES * 4U)       /* stereo, 16 bit */
#define SND_BUFS     5U
#define SND_STRIDE   4096U
#define SND_MAP      0x10000U                /* what is mapped for the ADSP */
#define SND_PORT     0x1006U                 /* quaternary MI2S out */
#define SND_SESSION  0x0101U                 /* session 1, stream 1 */

#define SVC_CORE 3U
#define SVC_AFE  4U
#define SVC_ASM  7U
#define SVC_ADM  8U

/* half channel: state, 8 flag bytes, tail, head */
#define H_STATE 0U
#define H_DSR   4U
#define H_CTS   5U
#define H_CD    6U
#define H_FHEAD 8U
#define H_FTAIL 9U
#define H_FSTATE 10U
#define H_TAIL  12U
#define H_HEAD  16U
#define H_SIZE  20U

struct op2_snd {
	/* set by the caller */
	volatile uint8_t *ch;                /* our half at 0, the ADSP's at 20 */
	volatile uint8_t *fifo;              /* ours, then the ADSP's */
	uint32_t fifo_size;                  /* one direction, a power of two */
	volatile uint8_t *buf;               /* SND_BUFS buffers, SND_STRIDE apart */
	uint32_t buf_pa;
	void (*kick)(void);
	void (*sleep_ms)(uint32_t ms);
	void (*log)(const char *what, uint32_t a, uint32_t b);
	void (*fill)(int16_t *out);          /* SND_FRAMES stereo frames */
	/* state */
	uint32_t map, copp, busy;            /* ADSP's handle, its mixer, buffers it holds (bits) */
	bool dead, running, afe_on, asm_on, adm_on, clk_on;
	uint32_t wait_op, wait_status;       /* the command waited for; status, ~0 = no answer yet */
	uint32_t wait_rsp, rsp[2];           /* a special answer waited for, its first two words */
	uint32_t done, errors, odd;          /* buffers played, failed ones, messages not understood */
	int16_t  pcm[SND_FRAMES * 2];
};

static inline uint32_t snd_r32(volatile uint8_t *p) { return *(volatile uint32_t *)(volatile void *)p; }
static inline void snd_w32(volatile uint8_t *p, uint32_t v) { *(volatile uint32_t *)(volatile void *)p = v; }
#if defined(__arm64__) || defined(__aarch64__)
#define SND_MB() __asm__ volatile("dsb sy" ::: "memory")
#else
#define SND_MB() __sync_synchronize()
#endif

static inline void
snd_state(struct op2_snd *s, uint32_t st)
{
	uint8_t up = st == 2;
	s->ch[H_DSR] = up;
	s->ch[H_CTS] = up;
	s->ch[H_CD] = up;
	snd_w32(s->ch + H_STATE, st);
	SND_MB();
	s->ch[H_FSTATE] = 1;
	SND_MB();
	s->kick();
}

static inline int
snd_open(struct op2_snd *s)
{
	volatile uint8_t *it = s->ch + H_SIZE;
	if (s->fifo_size < 1024 || (s->fifo_size & (s->fifo_size - 1))) return 1;
	if (snd_r32(s->ch) != 0) return 2;           /* our side must still be closed */
	snd_w32(s->ch + H_HEAD, 0);
	snd_w32(it + H_TAIL, 0);
	snd_state(s, 1);                             /* opening */
	for (int i = 0; i < 400; i++) {
		if (snd_r32(it) == 2) {                  /* it is open once it saw us opening; then we are (smd.c) */
			snd_state(s, 2);
			return 0;
		}
		s->sleep_ms(5);
	}
	return 3;
}

/* n payload bytes, a multiple of 4. 0 = sent. */
static inline int
snd_send(struct op2_snd *s, uint32_t svc, uint32_t sport, uint32_t dport, uint32_t token, uint32_t op, const void *pl,
    uint32_t n)
{
	uint32_t w[5 + 5 + 16], len = 20 + n, words = (20 + len) / 4, mask = s->fifo_size - 1;
	if (s->dead || (n & 3) || n > 64) return 1;
	w[0] = len;                                  /* SMD header: length, four unused words */
	w[1] = w[2] = w[3] = w[4] = 0;
	w[5] = 0x0250U | len << 16;                  /* APR: command that wants an answer, header of 5 words */
	w[6] = svc | 5U << 8 | sport << 16;          /* from: applications processor */
	w[7] = svc | 4U << 8 | dport << 16;          /* to: ADSP */
	w[8] = token;
	w[9] = op;
	if (n) memcpy(&w[10], pl, n);
	uint32_t head = snd_r32(s->ch + H_HEAD), i;
	if (head & ~mask & ~3U) return 2;
	for (i = 0; mask - ((head - snd_r32(s->ch + H_TAIL)) & mask) < words * 4; i++) {
		if (i == 50) return 3;                   /* the ADSP does not read */
		s->sleep_ms(1);
	}
	for (i = 0; i < words; i++) snd_w32(s->fifo + ((head + i * 4) & mask), w[i]);
	SND_MB();
	snd_w32(s->ch + H_HEAD, (head + words * 4) & mask);
	SND_MB();
	s->ch[H_FHEAD] = 1;
	SND_MB();
	s->kick();
	return 0;
}

/* Handles one message from the ADSP; false = none there */
static inline bool
snd_poll(struct op2_snd *s)
{
	volatile uint8_t *it = s->ch + H_SIZE, *q = s->fifo + s->fifo_size;
	uint32_t mask = s->fifo_size - 1, m[16];
	if (s->dead) return false;
	if (snd_r32(it) != 2) {                      /* it closed the channel: crashed or stopped */
		s->dead = true;
		s->log("channel closed by the ADSP, state", snd_r32(it), 0);
		return false;
	}
	uint32_t head = snd_r32(it + H_HEAD), tail = snd_r32(it + H_TAIL), have = (head - tail) & mask;
	SND_MB();
	if (have < 20) return false;
	uint32_t len = snd_r32(q + (tail & mask));
	if ((tail & 3) || (head & 3) || (len & 3) || len < 20 || len + 20 > mask) {
		s->dead = true;                          /* never guess where the next message starts */
		s->log("message stream damaged, length", len, tail);
		return false;
	}
	if (have < 20 + len) return false;
	uint32_t n = len / 4 < 16 ? len / 4 : 16;
	for (uint32_t i = 0; i < 16; i++) m[i] = i < n ? snd_r32(q + ((tail + 20 + i * 4) & mask)) : 0;
	SND_MB();
	snd_w32(it + H_TAIL, (tail + 20 + len) & mask);
	SND_MB();
	s->ch[H_FTAIL] = 1;
	SND_MB();
	s->kick();

	/* the header says how long it is: the ADSP's answers have 6 words (seen 2026-12-16), ours 5 */
	uint32_t hw = (m[0] >> 4) & 15, op = m[4], token = m[3], *p = &m[hw];
	if (hw < 5 || hw > 10 || hw > len / 4) {
		s->odd++;
		return true;
	}
	if (op == 0x10d99U) {                        /* a buffer was played */
		if (token < SND_BUFS && (s->busy & (1U << token)) && p[0] == s->buf_pa + token * SND_STRIDE) {
			s->busy &= ~(1U << token);
			s->done++;
			if (p[3]) s->errors++;
		} else {
			s->odd++;
		}
	} else if (op == 0x110e8U) {                 /* the plain answer: command, status */
		if (s->wait_op && p[0] == s->wait_op) {
			s->wait_status = p[1];
		} else if (p[1]) {
			s->errors++;
			s->log("a command failed later", p[0], p[1]);
		}
	} else if (s->wait_rsp && op == s->wait_rsp) {
		s->rsp[0] = p[0];
		s->rsp[1] = p[1];
		s->wait_status = 0;
	} else {
		s->odd++;
		if (s->odd <= 8) s->log("other message", op, p[0]);
	}
	return true;
}

/* Sends a command and waits for its answer. rsp = 0: the plain answer; else that opcode. 0 = ok. */
static inline int
snd_cmd(struct op2_snd *s, const char *what, uint32_t svc, uint32_t sport, uint32_t dport, uint32_t token, uint32_t op,
    const void *pl, uint32_t n, uint32_t rsp)
{
	s->wait_op = op;
	s->wait_rsp = rsp;
	s->wait_status = ~0U;
	int rc = snd_send(s, svc, sport, dport, token, op, pl, n);
	for (int i = 0; rc == 0 && i < 500 && s->wait_status == ~0U && !s->dead; i++) {
		if (!snd_poll(s)) s->sleep_ms(2);
	}
	uint32_t st = s->wait_status;
	/* a command whose special answer was awaited and that only got "ok" has not delivered it */
	if (rsp && st == 0 && s->rsp[0] == ~0U) st = 0xfffU;
	s->wait_op = s->wait_rsp = 0;
	if (rc || st) s->log(what, (uint32_t)rc, st);
	return rc || st;
}

static inline int
snd_cmd_rsp(struct op2_snd *s, const char *what, uint32_t svc, uint32_t port, uint32_t token, uint32_t op, const void *pl,
    uint32_t n, uint32_t rsp)
{
	s->rsp[0] = s->rsp[1] = ~0U;
	return snd_cmd(s, what, svc, port, port, token, op, pl, n, rsp);
}

static inline int
snd_afe_param(struct op2_snd *s, const char *what, uint32_t param, const uint32_t v[5])
{
	uint32_t p[12] = { SND_PORT | 32U << 16, 0, 0, 0, 0x1020cU, param, 20, v[0], v[1], v[2], v[3], v[4] };
	return snd_cmd(s, what, SVC_AFE, 0, 0, 0, 0x100efU, p, sizeof(p), 0);
}

static inline int
snd_clock(struct op2_snd *s, bool on)
{
	/* version, bit clock (Hz), master clock, internal source | root, "the bit clock is valid" */
	uint32_t v[5] = { 1, on ? 1536000U : 0, 0, 1, 1 };
	return snd_afe_param(s, on ? "clock on" : "clock off", 0x10238U, v);
}

/* Once: is the ADSP there, and may it read our buffers */
static inline int
snd_setup(struct op2_snd *s)
{
	int i;
	for (i = 0; i < 100; i++) {                  /* its services need a moment after the start: up to 10 s */
		if (snd_cmd_rsp(s, "state", SVC_CORE, 0, 0, 0x1290cU, NULL, 0, 0x1290dU)) return 1;
		if (s->rsp[0] == 1) break;
		s->sleep_ms(100);
	}
	s->log("the ADSP answers; ready word, tries", s->rsp[0], (uint32_t)i + 1);
	uint32_t m[5] = { 3U | 1U << 16, 0, s->buf_pa, 0, SND_MAP };   /* pool 3, one region, physical address, size */
	if (snd_cmd_rsp(s, "memory map", SVC_ASM, 0, 1U << 8, 0x10d92U, m, sizeof(m), 0x10d93U)) return 2;
	s->map = s->rsp[0];
	return s->map == 0 ? 3 : 0;
}

static inline int
snd_queue(struct op2_snd *s, uint32_t i)
{
	volatile uint8_t *b = s->buf + i * SND_STRIDE;
	uint32_t w;
	s->fill(s->pcm);
	for (uint32_t k = 0; k < SND_BYTES; k += 4) {
		memcpy(&w, (const uint8_t *)s->pcm + k, 4);
		snd_w32(b + k, w);
	}
	SND_MB();
	uint32_t p[8] = { s->buf_pa + i * SND_STRIDE, 0, s->map, SND_BYTES, i, 0, 0, 0 };
	s->busy |= 1U << i;
	if (snd_send(s, SVC_ASM, SND_SESSION, SND_SESSION, i, 0x10dabU, p, sizeof(p))) {
		s->busy &= ~(1U << i);
		return 1;
	}
	return 0;
}

static inline void
snd_stop(struct op2_snd *s)
{
	uint32_t port = SND_PORT;
	s->running = false;
	if (s->asm_on) (void)snd_cmd(s, "stream close", SVC_ASM, SND_SESSION, SND_SESSION, 1, 0x10bcdU, NULL, 0, 0);
	if (s->adm_on) (void)snd_cmd(s, "mixer close", SVC_ADM, SND_PORT, s->copp, 0, 0x10327U, NULL, 0, 0);
	if (s->afe_on) (void)snd_cmd(s, "port stop", SVC_AFE, 0, 0, 0, 0x100e6U, &port, 4, 0);
	if (s->clk_on) (void)snd_clock(s, false);
	s->asm_on = s->adm_on = s->afe_on = s->clk_on = false;
	s->busy = 0;
}

static inline int
snd_start(struct op2_snd *s)
{
	uint32_t port = SND_PORT, step = 1;
	/* version | 16 bit, data line 0 | stereo, we give the word clock | 48 kHz | linear */
	uint32_t i2s[5] = { 1, 16U | 1U << 16, 1U | 1U << 16, 48000, 0 };
	uint32_t open[4] = { 0, 0U | 16U << 16, 0x10c68U, 0x10da5U };  /* to the mixer, 16 bit, no effects, PCM */
	/* playback | port, no second port | no effects | 2 channels, 16 bit | 48 kHz | left, right */
	uint32_t mix[7] = { 1U << 16, SND_PORT | 0xffffU << 16, 0x10312U, 2U | 16U << 16, 48000, 0x0201U, 0 };
	uint32_t fmt[6] = { 20, 2U | 16U << 16, 48000, 1, 0x0201U, 0 };
	uint32_t run[3] = { 0, 0, 0 };

	s->busy = 0;
	if (snd_clock(s, true)) goto bad;
	s->clk_on = true; step++;
	if (snd_afe_param(s, "port setup", 0x1020dU, i2s)) goto bad;
	step++;
	if (snd_cmd(s, "port start", SVC_AFE, 0, 0, 0, 0x100e5U, &port, 4, 0)) goto bad;
	s->afe_on = true; step++;
	if (snd_cmd(s, "stream open", SVC_ASM, SND_SESSION, SND_SESSION, 1, 0x10db3U, open, sizeof(open), 0)) goto bad;
	s->asm_on = true; step++;
	if (snd_cmd_rsp(s, "mixer open", SVC_ADM, SND_PORT, 0, 0x10326U, mix, sizeof(mix), 0x10329U)) goto bad;
	s->copp = s->rsp[1] & 0xffff;
	if (s->rsp[0] != 0 || s->copp == 0xff) {
		s->log("mixer open refused", s->rsp[0], s->copp);
		goto bad;
	}
	s->adm_on = true; step++;
	uint32_t route[4] = { 0, 1, 1U | 1U << 16, s->copp };          /* playback; one session: number 1 to one mixer */
	if (snd_cmd(s, "route", SVC_ADM, 0, 0, 0, 0x10325U, route, sizeof(route), 0)) goto bad;
	step++;
	if (snd_cmd(s, "format", SVC_ASM, SND_SESSION, SND_SESSION, 1, 0x10d98U, fmt, sizeof(fmt), 0)) goto bad;
	step++;
	for (uint32_t i = 0; i < SND_BUFS; i++) {
		if (snd_queue(s, i)) goto bad;
	}
	step++;
	if (snd_cmd(s, "run", SVC_ASM, SND_SESSION, SND_SESSION, 1, 0x10daaU, run, sizeof(run), 0)) goto bad;
	s->running = true;
	return 0;
bad:
	snd_stop(s);
	return (int)step;
}

/* Regularly while running: takes the answers, refills what was played. 0 = ok. */
static inline int
snd_pump(struct op2_snd *s)
{
	for (int i = 0; i < 32 && snd_poll(s); i++) { }
	for (uint32_t i = 0; i < SND_BUFS && !s->dead; i++) {
		if (!(s->busy & (1U << i)) && snd_queue(s, i)) return 1;
	}
	return s->dead;
}

/* ---- between iOS and the stream: ring, loudspeaker protection, test tone ---- */

#define RING 16384U                              /* frames, a power of two: 341 ms */

struct op2_ring {
	uint32_t f[RING];                            /* left | right << 16 */
	uint32_t wr, rd;                             /* count up for ever; wr: the writer, rd: the reader */
	uint32_t block;                              /* largest piece iOS wrote lately */
	bool flowing;
	uint32_t under, skipped;
	int32_t x1, y1, x2, y2;                      /* filter */
	int64_t t1, t2;                              /* tone: last two values */
	uint32_t tone_left, tone_len;
};

static inline uint32_t
ring_write(struct op2_ring *r, const uint8_t *p, uint32_t n)
{
	uint32_t rd = __atomic_load_n(&r->rd, __ATOMIC_ACQUIRE), room = RING - (r->wr - rd);
	if (n > room) n = room;
	for (uint32_t i = 0; i < n; i++) memcpy(&r->f[(r->wr + i) % RING], p + i * 4, 4);
	__atomic_store_n(&r->wr, r->wr + n, __ATOMIC_RELEASE);
	return n;
}

#define TONE_C  2145230253LL                     /* 2 cos(2 pi 350 / 48000) << 30 */
#define TONE_S  3751843LL                        /* 2500 sin(...) << 15: 7.6 % of full scale */
#define TONE_FADE 24000U                         /* half a second in, half out */

static inline void
ring_tone(struct op2_ring *r, uint32_t ms)
{
	r->t2 = 0;
	r->t1 = TONE_S;
	r->tone_len = r->tone_left = ms * 48;
}

/*
 * One buffer for the loudspeaker. It is one small speaker without the amplifier's own protection (docs/SOUND-PLAN.md):
 * both channels are mixed, everything below about 250 Hz is cut twice (that moves the cone most), and the level is a
 * quarter (-12 dB) with a hard limit.
 */
static inline void
ring_fill(struct op2_ring *r, int16_t *out)
{
	uint32_t wr = __atomic_load_n(&r->wr, __ATOMIC_ACQUIRE), have = wr - r->rd, block = r->block, rd = r->rd;
	uint32_t want = block + 2 * SND_FRAMES;      /* one piece from iOS and 20 ms of reserve */
	if (!r->flowing && have >= want && have != 0) r->flowing = true;
	if (r->flowing && have > 2 * block + 8 * SND_FRAMES) {       /* too late: drop the oldest */
		r->skipped += have - want;
		rd = wr - want;
		have = want;
	}
	if (r->flowing && have < SND_FRAMES) {
		r->flowing = false;                                      /* ran dry: what is left, then silence until refilled */
		r->under++;
	} else if (!r->flowing) {
		have = 0;
	}
	for (uint32_t i = 0; i < SND_FRAMES; i++) {
		int32_t x = 0;
		if (i < have) {
			uint32_t v = r->f[rd % RING];
			x = ((int16_t)(v & 0xffff) + (int16_t)(v >> 16)) * 8;     /* mean of both, 4 more bits */
			rd++;
		}
		int32_t y = (int32_t)(((int64_t)31713 * (r->y1 + x - r->x1)) / 32768);
		r->x1 = x;
		r->y1 = y;
		int32_t z = (int32_t)(((int64_t)31713 * (r->y2 + y - r->x2)) / 32768);
		r->x2 = y;
		r->y2 = z;
		z /= 16 * 4;
		if (r->tone_left) {
			uint32_t at = r->tone_len - r->tone_left, g = at < r->tone_left ? at : r->tone_left;
			if (g > TONE_FADE) g = TONE_FADE;
			z += (int32_t)((r->t1 >> 15) * (int64_t)g / TONE_FADE);
			int64_t t = ((TONE_C * r->t1) >> 30) - r->t2;
			r->t2 = r->t1;
			r->t1 = t;
			r->tone_left--;
		}
		if (z > 8191) z = 8191;
		if (z < -8191) z = -8191;
		out[2 * i] = out[2 * i + 1] = (int16_t)z;
	}
	__atomic_store_n(&r->rd, rd, __ATOMIC_RELEASE);
}

#endif
