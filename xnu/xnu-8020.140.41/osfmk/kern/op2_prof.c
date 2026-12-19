/*
 * OnePlus 2 kernel profiler for iOS 15 (2026-12-05; idea and table from main's osfmk/arm64/op2_snapshot.c).
 *
 * Why: in a 60 fps hunt the kernel (kernel_task) used ~45 s of CPU a minute on 2 cores, with kprintf off too
 * (logs/daily-20261205-160300.log). sleh_irq (osfmk/arm64/sleh.c) calls op2_prof_sample() on every timer interrupt
 * with the interrupted PC; this replaces the weak stub there. Every kernel-mode sample goes into one open-addressing
 * table of unslid PCs (resolve: atos -o BUILD/obj/.../mach.development.msm8994 -arch arm64 <pc>), whatever thread
 * was running; the samples are also tallied per process, so the log says whose kernel time it is. Once a minute:
 * "OP2 PROF:" lines (totals, the 8 processes with most kernel samples, the 16 hottest kernel PCs), then it starts
 * again. Boot-arg op2prof=0: off.
 *
 * backboardd (2026-12-09): the GPU was busy only 2-12% while the screen drew 17-22 fps (OP2 GPU LOAD), so the limit is
 * backboardd's CPU work. Its samples also go into their own tables: user PCs (raw addresses; image bases come from
 * the "G images" line and the cache slide from PSNAP/crash lines), its kernel PCs, and its threads. Reports every
 * 30 s now; the backboardd part only when it had at least 100 samples. Boot-arg op2prof_bb=0: off.
 * Round 2: 36-40% of backboardd's user samples sat in one memmove loop (libsystem_platform +0x1894, stalling on its
 * loads), callers unknown. Its user samples now also go into a (pc, lr) pair table: for a leaf like memmove the lr is
 * the caller. Reported as "pair".
 */
#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_MSM8994)
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/processor.h>
#include <kern/timer.h>
#include <kern/debug.h>
#include <libkern/OSAtomic.h>
#include <pexpert/pexpert.h>
#include <mach/vm_param.h>
#include <string.h>

extern void *get_bsdtask_info(task_t);
extern char *proc_best_name(struct proc *p);
extern void IOSleep(unsigned int);

#define OP2_PROF_N 2048
#define OP2_PROF_P 16
static volatile uint64_t op2_prof_pc[OP2_PROF_N];
static volatile uint32_t op2_prof_cnt[OP2_PROF_N];
static volatile uint32_t op2_prof_kernel, op2_prof_user, op2_prof_lost;
static volatile uintptr_t op2_prof_task[OP2_PROF_P];
static volatile uint32_t op2_prof_tcnt[OP2_PROF_P];
static char op2_prof_tname[OP2_PROF_P][20];
static int op2_prof_on = -1;

#define OP2_PROF_BN 8192
#define OP2_PROF_BK 4096
#define OP2_PROF_BT 8
static volatile uint64_t op2_prof_bu_pc[OP2_PROF_BN];   /* backboardd user PCs */
static volatile uint32_t op2_prof_bu_cnt[OP2_PROF_BN];
static volatile uint64_t op2_prof_bk_pc[OP2_PROF_BK];   /* backboardd kernel PCs (unslid) */
static volatile uint32_t op2_prof_bk_cnt[OP2_PROF_BK];
static volatile uint64_t op2_prof_bt_id[OP2_PROF_BT];   /* backboardd threads */
static volatile uint32_t op2_prof_bt_cnt[OP2_PROF_BT];
/* 2026-12-13 (ported from rescue-20261212): samples come with timer interrupts, so their number is not CPU time. Per
 * thread, its real user and kernel CPU time (19.2 MHz ticks) at the window's first and last sample; and user samples by
 * 16 KB of code ("region"), which covers far more of them than the top PCs. */
static volatile uint64_t op2_prof_bt_u0[OP2_PROF_BT], op2_prof_bt_u1[OP2_PROF_BT];
static volatile uint64_t op2_prof_bt_s0[OP2_PROF_BT], op2_prof_bt_s1[OP2_PROF_BT];
static volatile uint64_t op2_prof_bt_t0[OP2_PROF_BT], op2_prof_bt_t1[OP2_PROF_BT];
#define OP2_PROF_BR 1024
static volatile uint64_t op2_prof_br_key[OP2_PROF_BR];
static volatile uint32_t op2_prof_br_cnt[OP2_PROF_BR];
/* 2026-12-13: kernel samples by the user PC that entered the kernel (a syscall stub, or the faulting instruction) */
#define OP2_PROF_BS 4096
static volatile uint64_t op2_prof_bs_key[OP2_PROF_BS];
static volatile uint32_t op2_prof_bs_cnt[OP2_PROF_BS];
extern struct arm_saved_state *get_user_regs(thread_t);
static volatile uint32_t op2_prof_b_user, op2_prof_b_kernel, op2_prof_b_lost;
#define OP2_PROF_BP 8192
static volatile uint64_t op2_prof_bp_key[OP2_PROF_BP];   /* backboardd user (pc, lr) pairs: key = hash, then pc, lr */
static volatile uint64_t op2_prof_bp_pc[OP2_PROF_BP], op2_prof_bp_lr[OP2_PROF_BP];
static volatile uint32_t op2_prof_bp_cnt[OP2_PROF_BP];
/*
 * 2026-12-19: kernel call chains of backboardd's kernel samples. Half of them landed on ml_set_interrupts_enabled (the timer
 * cannot fire while interrupts are off, so the sample lands where they come back on: the place hides who turned them off).
 * Each kernel sample's lr and two return addresses up the frame chain (only within the thread's own kernel stack), unslid.
 * Reported as "kchain pc lr r1 r2" (the pc of the first sample with that chain).
 */
#define OP2_PROF_KC 4096
static volatile uint64_t op2_prof_kc_key[OP2_PROF_KC];
static volatile uint64_t op2_prof_kc_pc[OP2_PROF_KC], op2_prof_kc_r0[OP2_PROF_KC], op2_prof_kc_r1[OP2_PROF_KC], op2_prof_kc_r2[OP2_PROF_KC];
static volatile uint32_t op2_prof_kc_cnt[OP2_PROF_KC];
static void
op2_prof_kc_add(uint64_t pc, uint64_t lr, uint64_t fp)
{
	thread_t self = current_thread();
	vm_offset_t lo = self->kernel_stack, hi = lo + kernel_stack_size;
	uint64_t r1 = 0, r2 = 0;
	if (lo != 0 && fp >= lo && fp + 16 <= hi && (fp & 7) == 0) {
		uint64_t fp1 = ((const uint64_t *)fp)[0];
		r1 = ((const uint64_t *)fp)[1];
		if (fp1 >= lo && fp1 + 16 <= hi && (fp1 & 7) == 0 && fp1 > fp) {
			r2 = ((const uint64_t *)fp1)[1];
		}
	}
	uint64_t r0 = VM_KERNEL_UNSLIDE(lr);
	r1 = r1 ? VM_KERNEL_UNSLIDE(r1) : 0;
	r2 = r2 ? VM_KERNEL_UNSLIDE(r2) : 0;
	uint64_t key = (r0 ^ (r1 * 0x9e3779b97f4a7c15ULL) ^ (r2 * 0xc2b2ae3d27d4eb4fULL)) | 1;
	uint32_t h = (uint32_t)((key >> 3) % OP2_PROF_KC);
	for (int i = 0; i < 8; i++, h = (h + 1) % OP2_PROF_KC) {
		uint64_t cur = op2_prof_kc_key[h];
		if (cur == key) {
			OSIncrementAtomic((volatile SInt32 *)&op2_prof_kc_cnt[h]);
			return;
		}
		if (cur == 0 && OSCompareAndSwap64(0, key, (volatile UInt64 *)&op2_prof_kc_key[h])) {
			op2_prof_kc_pc[h] = VM_KERNEL_UNSLIDE(pc);
			op2_prof_kc_r0[h] = r0;
			op2_prof_kc_r1[h] = r1;
			op2_prof_kc_r2[h] = r2;
			OSIncrementAtomic((volatile SInt32 *)&op2_prof_kc_cnt[h]);
			return;
		}
	}
}
static volatile uintptr_t op2_prof_b_task, op2_prof_other_task;
static int op2_prof_bb_on;

/* Add one sample for key to an open-addressing table; false when 8 probes found no slot. */
static bool
op2_prof_tab_add(volatile uint64_t *keys, volatile uint32_t *cnts, uint32_t n, uint64_t key)
{
	if (key == 0) {
		key = 1;   /* 0 marks a free slot */
	}
	/* high product bits: with the low ones every 16 KB region landed on the same 8 slots (2026-12-13) */
	uint32_t h = (uint32_t)((key * 0x9e3779b97f4a7c15ULL) >> 40) % n;
	for (int i = 0; i < 8; i++, h = (h + 1) % n) {
		uint64_t cur = keys[h];
		if (cur == key || (cur == 0 && OSCompareAndSwap64(0, key, (volatile UInt64 *)&keys[h])) || keys[h] == key) {
			OSIncrementAtomic((volatile SInt32 *)&cnts[h]);
			return true;
		}
	}
	return false;
}

/* Is the interrupted task backboardd? Task pointers cached; a name is read only for a task not seen last time. */
static bool
op2_prof_is_bb(task_t t)
{
	uintptr_t tk = (uintptr_t)t;
	if (tk == op2_prof_b_task) {
		return true;
	}
	if (tk == op2_prof_other_task || t == kernel_task || t == TASK_NULL) {
		return false;
	}
	struct proc *p = get_bsdtask_info(t);
	if (p != NULL && strcmp(proc_best_name(p), "backboardd") == 0) {
		op2_prof_b_task = tk;   /* a restarted backboardd is a new task: found again here */
		return true;
	}
	op2_prof_other_task = tk;
	return false;
}

static void
op2_prof_bp_add(uint64_t pc, uint64_t lr)
{
	uint64_t key = (pc ^ (lr * 0x9e3779b97f4a7c15ULL)) | 1;
	uint32_t h = (uint32_t)((key >> 3) % OP2_PROF_BP);
	for (int i = 0; i < 8; i++, h = (h + 1) % OP2_PROF_BP) {
		uint64_t cur = op2_prof_bp_key[h];
		if (cur == key) {
			OSIncrementAtomic((volatile SInt32 *)&op2_prof_bp_cnt[h]);
			return;
		}
		if (cur == 0 && OSCompareAndSwap64(0, key, (volatile UInt64 *)&op2_prof_bp_key[h])) {
			op2_prof_bp_pc[h] = pc;
			op2_prof_bp_lr[h] = lr;
			OSIncrementAtomic((volatile SInt32 *)&op2_prof_bp_cnt[h]);
			return;
		}
		if (op2_prof_bp_key[h] == key) {
			OSIncrementAtomic((volatile SInt32 *)&op2_prof_bp_cnt[h]);
			return;
		}
	}
}

static void
op2_prof_bb_sample(uint64_t pc, uint64_t lr, int kernel, uint64_t fp)
{
	if (kernel) {
		OSIncrementAtomic((volatile SInt32 *)&op2_prof_b_kernel);
		op2_prof_kc_add(pc, lr, fp);
		if (!op2_prof_tab_add(op2_prof_bk_pc, op2_prof_bk_cnt, OP2_PROF_BK, VM_KERNEL_UNSLIDE(pc))) {
			OSIncrementAtomic((volatile SInt32 *)&op2_prof_b_lost);
		}
		struct arm_saved_state *us = get_user_regs(current_thread());
		if (us != NULL) {
			op2_prof_tab_add(op2_prof_bs_key, op2_prof_bs_cnt, OP2_PROF_BS, get_saved_state_pc(us));
		}
	} else {
		OSIncrementAtomic((volatile SInt32 *)&op2_prof_b_user);
		if (!op2_prof_tab_add(op2_prof_bu_pc, op2_prof_bu_cnt, OP2_PROF_BN, pc)) {
			OSIncrementAtomic((volatile SInt32 *)&op2_prof_b_lost);
		}
		op2_prof_bp_add(pc, lr);
		op2_prof_tab_add(op2_prof_br_key, op2_prof_br_cnt, OP2_PROF_BR, pc & ~0x3fffULL);
	}
	thread_t self = current_thread();
	uint64_t tid = thread_tid(self);
	uint64_t ut = timer_grab(&self->user_timer), st = timer_grab(&self->system_timer), now = mach_absolute_time();
	for (int i = 0; i < OP2_PROF_BT; i++) {
		uint64_t cur = op2_prof_bt_id[i];
		if (cur == tid || (cur == 0 && OSCompareAndSwap64(0, tid, (volatile UInt64 *)&op2_prof_bt_id[i])) ||
		    op2_prof_bt_id[i] == tid) {
			if (op2_prof_bt_t0[i] == 0) {
				op2_prof_bt_u0[i] = ut;
				op2_prof_bt_s0[i] = st;
				op2_prof_bt_t0[i] = now;
			}
			op2_prof_bt_u1[i] = ut;
			op2_prof_bt_s1[i] = st;
			op2_prof_bt_t1[i] = now;
			OSIncrementAtomic((volatile SInt32 *)&op2_prof_bt_cnt[i]);
			break;
		}
	}
}

/* Print the top n entries of a table (destroys the counts), then clear it. */
static void
op2_prof_tab_top(const char *what, volatile uint64_t *keys, volatile uint32_t *cnts, uint32_t size, int n, uint32_t total)
{
	for (int k = 0; k < n; k++) {
		int best = -1;
		for (uint32_t i = 0; i < size; i++) {
			if (cnts[i] != 0 && (best < 0 || cnts[i] > cnts[best])) {
				best = (int)i;
			}
		}
		if (best < 0) {
			break;
		}
		printf("OP2 PROF BB: %s %2d. 0x%llx %u (%u%%)\n", what, k + 1, (unsigned long long)keys[best], cnts[best],
		    total ? cnts[best] * 100 / total : 0);
		cnts[best] = 0;
	}
	for (uint32_t i = 0; i < size; i++) {
		cnts[i] = 0;
		keys[i] = 0;
	}
}

void op2_prof_sample(uint64_t pc, uint64_t lr, int kernel, uint64_t fp);
void op2_prof_start(void);

void
op2_prof_sample(uint64_t pc, uint64_t lr, int kernel, uint64_t fp)
{
	if (op2_prof_on <= 0) {
		return;
	}
	task_t t = current_task();
	if (op2_prof_bb_on && op2_prof_is_bb(t)) {
		op2_prof_bb_sample(pc, lr, kernel, fp);
	}
	if (!kernel) {
		OSIncrementAtomic((volatile SInt32 *)&op2_prof_user);
		return;
	}
	OSIncrementAtomic((volatile SInt32 *)&op2_prof_kernel);
	/* whose kernel time: a small table of task pointers, names taken now (the task may be gone at report time) */
	uintptr_t tk = (uintptr_t)t;
	for (int i = 0; i < OP2_PROF_P; i++) {
		uintptr_t cur = op2_prof_task[i];
		if (cur == tk) {
			OSIncrementAtomic((volatile SInt32 *)&op2_prof_tcnt[i]);
			break;
		}
		if (cur == 0 && OSCompareAndSwapPtr((void *)0, (void *)tk, (void * volatile *)&op2_prof_task[i])) {
			struct proc *p = (t != kernel_task && t != TASK_NULL) ? get_bsdtask_info(t) : NULL;
			strlcpy(op2_prof_tname[i], t == kernel_task ? "kernel_task" : (p ? proc_best_name(p) : "?"),
			    sizeof(op2_prof_tname[i]));
			OSIncrementAtomic((volatile SInt32 *)&op2_prof_tcnt[i]);
			break;
		}
	}
	uint64_t u = VM_KERNEL_UNSLIDE(pc);
	if (u == 0) {
		u = 1;   /* 0 marks a free slot */
	}
	uint32_t h = (uint32_t)((u >> 2) * 2654435761u) % OP2_PROF_N;
	for (int i = 0; i < 8; i++, h = (h + 1) % OP2_PROF_N) {
		uint64_t cur = op2_prof_pc[h];
		if (cur == u) {
			OSIncrementAtomic((volatile SInt32 *)&op2_prof_cnt[h]);
			return;
		}
		if (cur == 0 && OSCompareAndSwap64(0, u, (volatile UInt64 *)&op2_prof_pc[h])) {
			OSIncrementAtomic((volatile SInt32 *)&op2_prof_cnt[h]);
			return;
		}
		if (op2_prof_pc[h] == u) {
			OSIncrementAtomic((volatile SInt32 *)&op2_prof_cnt[h]);
			return;
		}
	}
	OSIncrementAtomic((volatile SInt32 *)&op2_prof_lost);
}

/*
 * Wake-ups (2026-12-16, heat): 1,400 timer interrupts a second idle, 8,800 in Flappy Bird. op2_tmr_why counts why each
 * fired (sleh.c); op2_slp_* count IOSleep's callers (IOLib.cpp), the kernel's own polling loops.
 */
volatile uint32_t op2_tmr_why[4];
#define OP2_SLP_N 64
static volatile uint64_t op2_slp_pc[OP2_SLP_N];
static volatile uint32_t op2_slp_cnt[OP2_SLP_N];
void
op2_slp_note(uint64_t pc)
{
	uint32_t h = (uint32_t)(pc >> 2) * 2654435761u >> 26;
	for (uint32_t i = 0; i < 8; i++, h = (h + 1) % OP2_SLP_N) {
		if (op2_slp_pc[h] == 0)
			OSCompareAndSwap64(0, pc, (volatile UInt64 *)&op2_slp_pc[h]);
		if (op2_slp_pc[h] == pc) {
			OSIncrementAtomic((volatile SInt32 *)&op2_slp_cnt[h]);
			return;
		}
	}
}

/*
 * Real CPU time (2026-12-17, heat). The samples below come with timer interrupts and say nothing about load. The idle
 * threads' own CPU time does: "OP2 LOAD: cpu0 12% cpu1 9% ..." is the busy share of each core since the last report.
 */
static void
op2_prof_load(void)
{
	static uint64_t sIdle[MAX_CPUS], sAt;
	uint64_t now = mach_absolute_time();
	char line[96];
	int len = 0;
	line[0] = '\0';
	for (int i = 0; i < MAX_CPUS && i < 8; i++) {
		processor_t p = processor_array[i];
		if (p == PROCESSOR_NULL || p->idle_thread == THREAD_NULL) {
			continue;
		}
		uint64_t idle = timer_grab(&p->idle_thread->system_timer) + timer_grab(&p->idle_thread->user_timer);
		uint64_t win = now - sAt, di = idle - sIdle[i];
		if (sAt != 0 && win != 0 && len < (int)sizeof(line) - 14) {
			len += snprintf(line + len, sizeof(line) - (size_t)len, " cpu%d %llu%%", i,
			    (unsigned long long)(di >= win ? 0 : (win - di) * 100 / win));
		}
		sIdle[i] = idle;
	}
	sAt = now;
	if (len > 0) {
		printf("OP2 LOAD:%s busy\n", line);
	}
}

static void
op2_prof_report(void)
{
	op2_prof_load();
	printf("OP2 WAKE: in 30 s: timer due %u, idle pop %u, nothing due %u, fallback %u\n", op2_tmr_why[0], op2_tmr_why[1],
	    op2_tmr_why[2], op2_tmr_why[3]);
	for (int i = 0; i < 4; i++)
		op2_tmr_why[i] = 0;
	for (int n = 0; n < 8; n++) {
		int b = -1;
		for (int i = 0; i < OP2_SLP_N; i++)
			if (op2_slp_cnt[i] != 0 && (b < 0 || op2_slp_cnt[i] > op2_slp_cnt[b]))
				b = i;
		if (b < 0)
			break;
		printf("OP2 WAKE: IOSleep from 0x%llx %u\n", (unsigned long long)VM_KERNEL_UNSLIDE(op2_slp_pc[b]), op2_slp_cnt[b]);
		op2_slp_cnt[b] = 0;
	}
	for (int i = 0; i < OP2_SLP_N; i++)
		op2_slp_cnt[i] = 0;
	uint32_t k = op2_prof_kernel, u = op2_prof_user;
	printf("OP2 PROF: samples kernel %u user %u (kernel %u%%), lost %u\n", k, u, (k + u) ? k * 100 / (k + u) : 0,
	    op2_prof_lost);
	for (int n = 0; n < 8; n++) {
		int best = -1;
		for (int i = 0; i < OP2_PROF_P; i++) {
			if (op2_prof_tcnt[i] != 0 && (best < 0 || op2_prof_tcnt[i] > op2_prof_tcnt[best])) {
				best = i;
			}
		}
		if (best < 0) {
			break;
		}
		printf("OP2 PROF: task %s %u (%u%% of kernel)\n", op2_prof_tname[best], op2_prof_tcnt[best],
		    k ? op2_prof_tcnt[best] * 100 / k : 0);
		op2_prof_tcnt[best] = 0;
	}
	for (int n = 0; n < 16; n++) {
		int best = -1;
		for (int i = 0; i < OP2_PROF_N; i++) {
			if (op2_prof_cnt[i] != 0 && (best < 0 || op2_prof_cnt[i] > op2_prof_cnt[best])) {
				best = i;
			}
		}
		if (best < 0) {
			break;
		}
		printf("OP2 PROF: %2d. 0x%llx %u (%u%%)\n", n + 1, (unsigned long long)op2_prof_pc[best],
		    op2_prof_cnt[best], k ? op2_prof_cnt[best] * 100 / k : 0);
		op2_prof_cnt[best] = 0;
	}
	for (int i = 0; i < OP2_PROF_N; i++) {   /* start again (a few samples racing this are lost: fine) */
		op2_prof_cnt[i] = 0;
		op2_prof_pc[i] = 0;
	}
	for (int i = 0; i < OP2_PROF_P; i++) {
		op2_prof_tcnt[i] = 0;
		op2_prof_task[i] = 0;
	}
	op2_prof_kernel = op2_prof_user = op2_prof_lost = 0;

	uint32_t bu = op2_prof_b_user, bk = op2_prof_b_kernel, bt = bu + bk;
	if (op2_prof_bb_on && bt >= 100) {
		printf("OP2 PROF BB: backboardd samples user %u kernel %u (of all samples %u%%), lost %u\n", bu, bk,
		    (k + u) ? bt * 100 / (k + u) : 0, op2_prof_b_lost);
		for (int n = 0; n < OP2_PROF_BT; n++) {
			int best = -1;
			for (int i = 0; i < OP2_PROF_BT; i++) {
				if (op2_prof_bt_cnt[i] != 0 && (best < 0 || op2_prof_bt_cnt[i] > op2_prof_bt_cnt[best])) {
					best = i;
				}
			}
			if (best < 0) {
				break;
			}
			printf("OP2 PROF BB: thread 0x%llx %u (%u%%), cpu user %llu ms + kernel %llu ms in %llu ms\n",
			    (unsigned long long)op2_prof_bt_id[best], op2_prof_bt_cnt[best], op2_prof_bt_cnt[best] * 100 / bt,
			    (unsigned long long)((op2_prof_bt_u1[best] - op2_prof_bt_u0[best]) / 19200),
			    (unsigned long long)((op2_prof_bt_s1[best] - op2_prof_bt_s0[best]) / 19200),
			    (unsigned long long)((op2_prof_bt_t1[best] - op2_prof_bt_t0[best]) / 19200));
			op2_prof_bt_cnt[best] = 0;
		}
		op2_prof_tab_top("region", op2_prof_br_key, op2_prof_br_cnt, OP2_PROF_BR, 60, bt);
		op2_prof_tab_top("user", op2_prof_bu_pc, op2_prof_bu_cnt, OP2_PROF_BN, 24, bt);
		op2_prof_tab_top("kern", op2_prof_bk_pc, op2_prof_bk_cnt, OP2_PROF_BK, 40, bt);
		op2_prof_tab_top("sysc", op2_prof_bs_key, op2_prof_bs_cnt, OP2_PROF_BS, 20, bt);
		for (int n = 0; n < 40; n++) {
			int best = -1;
			for (int i = 0; i < OP2_PROF_KC; i++) {
				if (op2_prof_kc_cnt[i] != 0 && (best < 0 || op2_prof_kc_cnt[i] > op2_prof_kc_cnt[best])) {
					best = i;
				}
			}
			if (best < 0) {
				break;
			}
			printf("OP2 PROF BB: kchain %2d. pc 0x%llx lr 0x%llx r1 0x%llx r2 0x%llx %u (%u%%)\n", n + 1,
			    (unsigned long long)op2_prof_kc_pc[best], (unsigned long long)op2_prof_kc_r0[best],
			    (unsigned long long)op2_prof_kc_r1[best], (unsigned long long)op2_prof_kc_r2[best],
			    op2_prof_kc_cnt[best], op2_prof_kc_cnt[best] * 100 / bt);
			op2_prof_kc_cnt[best] = 0;
		}
		for (int n = 0; n < 30; n++) {
			int best = -1;
			for (int i = 0; i < OP2_PROF_BP; i++) {
				if (op2_prof_bp_cnt[i] != 0 && (best < 0 || op2_prof_bp_cnt[i] > op2_prof_bp_cnt[best])) {
					best = i;
				}
			}
			if (best < 0) {
				break;
			}
			printf("OP2 PROF BB: pair %2d. pc 0x%llx lr 0x%llx %u (%u%%)\n", n + 1,
			    (unsigned long long)op2_prof_bp_pc[best], (unsigned long long)op2_prof_bp_lr[best],
			    op2_prof_bp_cnt[best], op2_prof_bp_cnt[best] * 100 / bt);
			op2_prof_bp_cnt[best] = 0;
		}
	} else {
		for (uint32_t i = 0; i < OP2_PROF_BN; i++) {
			op2_prof_bu_cnt[i] = 0;
			op2_prof_bu_pc[i] = 0;
		}
		for (uint32_t i = 0; i < OP2_PROF_BS; i++) {
			op2_prof_bs_cnt[i] = 0;
			op2_prof_bs_key[i] = 0;
		}
		for (uint32_t i = 0; i < OP2_PROF_BR; i++) {
			op2_prof_br_cnt[i] = 0;
			op2_prof_br_key[i] = 0;
		}
		for (uint32_t i = 0; i < OP2_PROF_BK; i++) {
			op2_prof_bk_cnt[i] = 0;
			op2_prof_bk_pc[i] = 0;
		}
	}
	for (int i = 0; i < OP2_PROF_BT; i++) {
		op2_prof_bt_cnt[i] = 0;
		op2_prof_bt_t0[i] = 0;
		op2_prof_bt_id[i] = 0;
	}
	for (int i = 0; i < OP2_PROF_BP; i++) {
		op2_prof_bp_cnt[i] = 0;
		op2_prof_bp_key[i] = 0;
	}
	for (int i = 0; i < OP2_PROF_KC; i++) {
		op2_prof_kc_cnt[i] = 0;
		op2_prof_kc_key[i] = 0;
	}
	op2_prof_b_user = op2_prof_b_kernel = op2_prof_b_lost = 0;
}

static void __attribute__((noreturn))
op2_prof_thread(__unused void *param, __unused wait_result_t wr)
{
	for (;;) {
		IOSleep(30000);   /* 2026-12-09: 30 s (was a minute) for the backboardd section */
		op2_prof_report();
	}
}

void
op2_prof_start(void)
{
	int on = 1;
	PE_parse_boot_argn("op2prof", &on, sizeof(on));
	if (!on) {
		op2_prof_on = 0;
		return;
	}
	int bb = 1;
	PE_parse_boot_argn("op2prof_bb", &bb, sizeof(bb));
	op2_prof_bb_on = bb != 0;
	thread_t th;
	if (kernel_thread_start(op2_prof_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
		op2_prof_on = 1;
		printf("OP2 PROF: kernel profiler on (a report every 30 s, backboardd's user PCs too; op2prof=0 / op2prof_bb=0 off)\n");
	}
}
#endif /* ARM64_BOARD_CONFIG_MSM8994 */
