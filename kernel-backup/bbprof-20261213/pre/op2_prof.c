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

void op2_prof_sample(uint64_t pc, int kernel);
void op2_prof_start(void);

void
op2_prof_sample(uint64_t pc, int kernel)
{
	if (op2_prof_on <= 0) {
		return;
	}
	if (!kernel) {
		OSIncrementAtomic((volatile SInt32 *)&op2_prof_user);
		return;
	}
	OSIncrementAtomic((volatile SInt32 *)&op2_prof_kernel);
	/* whose kernel time: a small table of task pointers, names taken now (the task may be gone at report time) */
	task_t t = current_task();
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
}

static void __attribute__((noreturn))
op2_prof_thread(__unused void *param, __unused wait_result_t wr)
{
	for (;;) {
		IOSleep(60000);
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
	thread_t th;
	if (kernel_thread_start(op2_prof_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
		op2_prof_on = 1;
		printf("OP2 PROF: kernel profiler on (one report a minute; op2prof=0 off)\n");
	}
}
#endif /* ARM64_BOARD_CONFIG_MSM8994 */
