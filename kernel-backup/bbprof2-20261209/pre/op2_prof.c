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
 */
#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_MSM8994)
#include <kern/task.h>
#include <kern/thread.h>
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

#define OP2_PROF_BN 2048
#define OP2_PROF_BK 512
#define OP2_PROF_BT 8
static volatile uint64_t op2_prof_bu_pc[OP2_PROF_BN];   /* backboardd user PCs */
static volatile uint32_t op2_prof_bu_cnt[OP2_PROF_BN];
static volatile uint64_t op2_prof_bk_pc[OP2_PROF_BK];   /* backboardd kernel PCs (unslid) */
static volatile uint32_t op2_prof_bk_cnt[OP2_PROF_BK];
static volatile uint64_t op2_prof_bt_id[OP2_PROF_BT];   /* backboardd threads */
static volatile uint32_t op2_prof_bt_cnt[OP2_PROF_BT];
static volatile uint32_t op2_prof_b_user, op2_prof_b_kernel, op2_prof_b_lost;
static volatile uintptr_t op2_prof_b_task, op2_prof_other_task;
static int op2_prof_bb_on;

/* Add one sample for key to an open-addressing table; false when 8 probes found no slot. */
static bool
op2_prof_tab_add(volatile uint64_t *keys, volatile uint32_t *cnts, uint32_t n, uint64_t key)
{
	if (key == 0) {
		key = 1;   /* 0 marks a free slot */
	}
	uint32_t h = (uint32_t)((key >> 2) * 2654435761u) % n;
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
op2_prof_bb_sample(uint64_t pc, int kernel)
{
	if (kernel) {
		OSIncrementAtomic((volatile SInt32 *)&op2_prof_b_kernel);
		if (!op2_prof_tab_add(op2_prof_bk_pc, op2_prof_bk_cnt, OP2_PROF_BK, VM_KERNEL_UNSLIDE(pc))) {
			OSIncrementAtomic((volatile SInt32 *)&op2_prof_b_lost);
		}
	} else {
		OSIncrementAtomic((volatile SInt32 *)&op2_prof_b_user);
		if (!op2_prof_tab_add(op2_prof_bu_pc, op2_prof_bu_cnt, OP2_PROF_BN, pc)) {
			OSIncrementAtomic((volatile SInt32 *)&op2_prof_b_lost);
		}
	}
	uint64_t tid = thread_tid(current_thread());
	for (int i = 0; i < OP2_PROF_BT; i++) {
		uint64_t cur = op2_prof_bt_id[i];
		if (cur == tid || (cur == 0 && OSCompareAndSwap64(0, tid, (volatile UInt64 *)&op2_prof_bt_id[i])) ||
		    op2_prof_bt_id[i] == tid) {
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

void op2_prof_sample(uint64_t pc, int kernel);
void op2_prof_start(void);

void
op2_prof_sample(uint64_t pc, int kernel)
{
	if (op2_prof_on <= 0) {
		return;
	}
	task_t t = current_task();
	if (op2_prof_bb_on && op2_prof_is_bb(t)) {
		op2_prof_bb_sample(pc, kernel);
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

static void
op2_prof_report(void)
{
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
			printf("OP2 PROF BB: thread 0x%llx %u (%u%%)\n", (unsigned long long)op2_prof_bt_id[best],
			    op2_prof_bt_cnt[best], op2_prof_bt_cnt[best] * 100 / bt);
			op2_prof_bt_cnt[best] = 0;
		}
		op2_prof_tab_top("user", op2_prof_bu_pc, op2_prof_bu_cnt, OP2_PROF_BN, 40, bt);
		op2_prof_tab_top("kern", op2_prof_bk_pc, op2_prof_bk_cnt, OP2_PROF_BK, 12, bt);
	} else {
		for (uint32_t i = 0; i < OP2_PROF_BN; i++) {
			op2_prof_bu_cnt[i] = 0;
			op2_prof_bu_pc[i] = 0;
		}
		for (uint32_t i = 0; i < OP2_PROF_BK; i++) {
			op2_prof_bk_cnt[i] = 0;
			op2_prof_bk_pc[i] = 0;
		}
	}
	for (int i = 0; i < OP2_PROF_BT; i++) {
		op2_prof_bt_cnt[i] = 0;
		op2_prof_bt_id[i] = 0;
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
