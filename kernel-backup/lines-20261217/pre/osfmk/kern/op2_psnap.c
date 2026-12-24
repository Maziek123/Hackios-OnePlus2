/*
 * OnePlus 2, iOS 15 / xnu-8020: one snapshot of every process, printed shortly before the boot deadline.
 *
 * Data migration stops at ~99% of its bar and never finishes (logs/daily-20261203-213739.log: 90 minutes on the
 * Apple logo, no disk activity worth the time). Nothing in the console says what it waits for. This prints, at
 * op2_deadline - op2psnap seconds (default 120; op2psnap=0 turns it off):
 *   "OP2 PSNAP P pid ppid name thr N run R cpu MS"                       one line per process
 *   "OP2 PSNAP   tid T wait|run hint H own O ts F:C cpu MS fr a b c ..."  threads that are not idle
 * hint: what the thread is blocked in (block_hint.h); own: owner the stackshot helpers find (a pid, a thread id
 * resolved to name[pid], or a port name for a receive); ts: the turnstile chain's final inheritor (who the waiter
 * is really waiting on: a thread, or a pid when it is "blocked on task"). fr: user frames (pc, lr, then the fp
 * chain) minus the shared-cache slide, ready for the dsc tools.
 *
 * The owner helpers are the kernel debugger's (stackshot's): they read wait queues, ports and turnstiles without
 * locks and must run while nothing else does. This kernel runs one CPU (boot-arg cpus=1): with interrupts off and
 * not_in_kdp cleared for the walk, nothing else runs, as in a stackshot. With more than one CPU only the per-thread
 * state is recorded (no owners, no frames). Records are collected first, printed afterwards with interrupts on.
 */
#if defined(ARM64_BOARD_CONFIG_MSM8994)

#include <kern/task.h>
#include <kern/thread.h>
#include <kern/processor.h>
#include <kern/block_hint.h>
#include <kern/kcdata.h>
#include <kern/turnstile.h>
#include <kern/debug.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/timer.h>
#include <kern/machine.h>
#include <kern/misc_protos.h>
#include <arm/thread.h>
#include <arm/pmap.h>
#include <arm/machine_routines.h>
#include <vm/vm_map.h>
#include <pexpert/pexpert.h>

extern void IOSleep(unsigned int milliseconds);
extern void *get_bsdtask_info(task_t);
extern char *proc_best_name(struct proc *p);
extern int proc_ppid(struct proc *p);
extern uint32_t op2_shared_region_slide(task_t task);
extern struct proc *proc_find(int pid);
extern int proc_rele(struct proc *p);
extern task_t proc_task(struct proc *p);
extern unsigned int not_in_kdp;
extern pmap_paddr_t pmap_vtophys(pmap_t pmap, addr64_t va);   /* lockless table walk, any pmap */
extern lck_mtx_t tasks_threads_lock;

#define PSNAP_PROCS   512
#define PSNAP_THREADS 4096
#define PSNAP_FRAMES  10

struct psnap_proc {
	int      pid;
	int      ppid;
	char     name[33];
	uint32_t nthreads;
	uint32_t nrun;
	uint64_t cpu;          /* absolute time units */
};

struct psnap_thread {
	int      pid;
	uint16_t pidx;         /* index in the proc table */
	uint8_t  main;         /* first thread of its task */
	uint8_t  state;
	uint8_t  hint;
	uint8_t  nfr;
	uint32_t wflags;
	uint64_t tid;
	uint64_t owner;
	uint64_t tsflags;
	uint64_t tsctx;
	uint64_t ctx;          /* the object waited on (lock, port), to group waiters */
	uint64_t cpu;
	uint64_t fr[PSNAP_FRAMES];
};

static struct psnap_proc *ps_p;
static struct psnap_thread *ps_t;
static uint32_t ps_np, ps_nt, ps_lost;
/* the previous snapshot's CPU times, so the next one prints what each process and thread used in between */
struct psnap_prev {
	uint64_t id;           /* pid for processes, thread id for threads */
	uint64_t cpu;
};
static struct psnap_prev *ps_prev_p, *ps_prev_t;
static uint32_t ps_prev_np, ps_prev_nt;
static uint32_t ps_slide;      /* shared-cache slide: one per boot, read from launchd */

static const char *
psnap_hint(uint8_t h)
{
	static const char *names[] = {
		"none", "kmutex", "port_recv", "portset_recv", "port_send", "port_send_transit", "semaphore",
		"krw_read", "krw_write", "krw_upgrade", "ulock", "pth_mutex", "pth_rw_read", "pth_rw_write",
		"pth_condvar", "parked_wq", "workloop_sync", "wait4", "sleep_inheritor", "eventlink", "compressor",
	};
	return h < sizeof(names) / sizeof(names[0]) ? names[h] : "?";
}

/* one aligned 8-byte word of a user address space, without faulting (0 when not resident) */
static bool
psnap_read_user(pmap_t pmap, uint64_t va, uint64_t *out)
{
	if ((va & 7) != 0 || va == 0) {
		return false;
	}
	/* pmap_find_pa_nofault only translates the current thread's map: walk the other task's tables instead */
	pmap_paddr_t pa = pmap_vtophys(pmap, va);
	if (pa == 0 || !pmap_valid_address(pa)) {
		return false;
	}
	*out = *(volatile uint64_t *)phystokv(pa);
	return true;
}

/* same switch as stackshot_thread_wait_owner_info (kern_stackshot.c, static there) */
static void
psnap_owner(thread_t thread, thread_waitinfo_v2_t *wi)
{
	thread_waitinfo_t *v1 = (thread_waitinfo_t *)wi;
	struct ipc_service_port_label *ispl = NULL;

	wi->waiter = thread_tid(thread);
	wi->wait_type = thread->block_hint;
	wi->wait_flags = 0;
	wi->owner = 0;
	wi->context = 0;
	switch (wi->wait_type) {
	case kThreadWaitKernelMutex:
		kdp_lck_mtx_find_owner(thread->waitq.wq_q, thread->wait_event, v1);
		break;
	case kThreadWaitPortReceive:
		kdp_mqueue_recv_find_owner(thread->waitq.wq_q, thread->wait_event, wi, &ispl);
		break;
	case kThreadWaitPortSend:
		kdp_mqueue_send_find_owner(thread->waitq.wq_q, thread->wait_event, wi, &ispl);
		break;
	case kThreadWaitSemaphore:
		kdp_sema_find_owner(thread->waitq.wq_q, thread->wait_event, v1);
		break;
	case kThreadWaitUserLock:
		kdp_ulock_find_owner(thread->waitq.wq_q, thread->wait_event, v1);
		break;
	case kThreadWaitKernelRWLockRead:
	case kThreadWaitKernelRWLockWrite:
	case kThreadWaitKernelRWLockUpgrade:
		kdp_rwlck_find_owner(thread->waitq.wq_q, thread->wait_event, v1);
		break;
	case kThreadWaitPThreadMutex:
	case kThreadWaitPThreadRWLockRead:
	case kThreadWaitPThreadRWLockWrite:
	case kThreadWaitPThreadCondVar:
		kdp_pthread_find_owner(thread, v1);
		break;
	case kThreadWaitWorkloopSyncWait:
		kdp_workloop_sync_wait_find_owner(thread, thread->wait_event, v1);
		break;
	case kThreadWaitOnProcess:
		kdp_wait4_find_process(thread, thread->wait_event, v1);
		break;
	case kThreadWaitSleepWithInheritor:
		kdp_sleep_with_inheritor_find_owner(thread->waitq.wq_q, thread->wait_event, v1);
		break;
	case kThreadWaitEventlink:
		kdp_eventlink_find_owner(thread->waitq.wq_q, thread->wait_event, v1);
		break;
	default:
		break;
	}
}

/* threads not worth a line: parked workqueue threads, run loops idle in a port set, threads blocked in nothing */
static bool
psnap_idle(const struct psnap_thread *t)
{
	if (t->main) {
		return false;
	}
	if (t->state & TH_RUN) {
		return false;
	}
	return t->hint == kThreadWaitParkedWorkQueue || t->hint == kThreadWaitPortSetReceive ||
	       t->hint == kThreadWaitNone;
}

static void
psnap_collect(bool deep)
{
	task_t task;
	thread_t thread;

	ps_np = ps_nt = ps_lost = 0;
	queue_iterate(&tasks, task, task_t, tasks) {
		if (ps_np >= PSNAP_PROCS) {
			ps_lost++;
			continue;
		}
		struct proc *p = get_bsdtask_info(task);
		struct psnap_proc *pp = &ps_p[ps_np];
		pp->pid = pid_from_task(task);
		pp->ppid = p ? proc_ppid(p) : -1;
		strlcpy(pp->name, p ? proc_best_name(p) : "?", sizeof(pp->name));
		pp->nthreads = 0;
		pp->nrun = 0;
		pp->cpu = task->total_user_time + task->total_system_time;
		bool user = (task != kernel_task) && task->map != VM_MAP_NULL;
		bool first = true;
		queue_iterate(&task->threads, thread, thread_t, task_threads) {
			pp->nthreads++;
			uint64_t cpu = timer_grab(&thread->user_timer) + timer_grab(&thread->system_timer);
			pp->cpu += cpu;
			if (thread->state & TH_RUN) {
				pp->nrun++;
			}
			if (ps_nt >= PSNAP_THREADS) {
				ps_lost += user;
				continue;
			}
			if (!user) {   /* kernel threads: CPU time and name only (2026-12-17, heat) */
				struct psnap_thread *kt = &ps_t[ps_nt++];
				bzero(kt, sizeof(*kt));
				kt->pid = pp->pid;
				kt->pidx = (uint16_t)ps_np;
				kt->state = (uint8_t)thread->state;
				kt->tid = thread_tid(thread);
				kt->cpu = cpu;
				kt->ctx = (thread->state & TH_IDLE) != 0;
				thread_get_thread_name(thread, (char *)kt->fr);   /* 64 bytes at most; fr holds 80 */
				continue;
			}
			struct psnap_thread *t = &ps_t[ps_nt];
			bzero(t, sizeof(*t));
			t->pid = pp->pid;
			t->pidx = (uint16_t)ps_np;
			t->main = first;
			first = false;
			t->state = (uint8_t)thread->state;
			t->hint = (uint8_t)thread->block_hint;
			t->tid = thread_tid(thread);
			t->cpu = cpu;
			if (psnap_idle(t)) {
				ps_nt++;        /* kept for tid -> name lookups, not printed */
				continue;
			}
			if (deep && (thread->state & TH_WAIT)) {
				thread_waitinfo_v2_t wi;
				bzero(&wi, sizeof(wi));
				psnap_owner(thread, &wi);
				t->owner = wi.owner;
				t->ctx = wi.context;
				t->wflags = wi.wait_flags;
				struct turnstile *ts = thread_get_waiting_turnstile(thread);
				if (ts != TURNSTILE_NULL) {
					thread_turnstileinfo_v2_t ti;
					struct ipc_service_port_label *ispl = NULL;
					bzero(&ti, sizeof(ti));
					kdp_turnstile_fill_tsinfo(ts, &ti, &ispl);
					t->tsflags = ti.turnstile_flags | 0x8000;     /* 0x8000: a turnstile was found */
					t->tsctx = ti.turnstile_context;
				}
			}
			if (deep) {
				arm_saved_state_t *ss = get_user_regs(thread);
				pmap_t pmap = vm_map_pmap(task->map);
				if (ss != NULL && is_saved_state64(ss)) {
					t->fr[t->nfr++] = get_saved_state_pc(ss);
					t->fr[t->nfr++] = get_saved_state_lr(ss);
					uint64_t fp = get_saved_state_fp(ss);
					while (t->nfr < PSNAP_FRAMES && fp != 0) {
						uint64_t next = 0, lr = 0;
						if (!psnap_read_user(pmap, fp, &next) || !psnap_read_user(pmap, fp + 8, &lr)) {
							break;
						}
						lr &= 0x0000000fffffffffULL;       /* no PAC on this CPU, but keep it clean */
						if (lr == 0) {
							break;
						}
						t->fr[t->nfr++] = lr;
						if (next <= fp) {
							break;
						}
						fp = next;
					}
				}
			}
			ps_nt++;
		}
		ps_np++;
	}
}

static const char *
psnap_tid_name(uint64_t tid, int *pid)
{
	for (uint32_t i = 0; i < ps_nt; i++) {
		if (ps_t[i].tid == tid) {
			*pid = ps_t[i].pid;
			return ps_p[ps_t[i].pidx].name;
		}
	}
	*pid = -1;
	return NULL;
}

static const char *
psnap_pid_name(int pid)
{
	for (uint32_t i = 0; i < ps_np; i++) {
		if (ps_p[i].pid == pid) {
			return ps_p[i].name;
		}
	}
	return "?";
}

/* "who" for an owner value: kdp helpers give a thread id for locks, a pid for wait4/tasks, a port name for receive */
static void
psnap_who(char *buf, size_t len, uint64_t v, bool is_pid)
{
	if (v == 0) {
		strlcpy(buf, "-", len);
	} else if (v >= STACKSHOT_WAITOWNER_SUSPENDED) {
		snprintf(buf, len, "special-%llu", (unsigned long long)(UINT64_MAX - v));
	} else if (is_pid) {
		snprintf(buf, len, "%s[%llu]", psnap_pid_name((int)v), (unsigned long long)v);
	} else {
		int pid;
		const char *n = psnap_tid_name(v, &pid);
		if (n != NULL) {
			snprintf(buf, len, "%s[%d]t%llu", n, pid, (unsigned long long)v);
		} else {
			snprintf(buf, len, "0x%llx", (unsigned long long)v);
		}
	}
}

/* CPU used since the previous snapshot, in ms; -1 when there is none or the id is new */
static int64_t
psnap_delta(const struct psnap_prev *prev, uint32_t n, uint64_t id, uint64_t cpu)
{
	if (prev == NULL) {
		return -1;
	}
	for (uint32_t i = 0; i < n; i++) {
		if (prev[i].id == id) {
			return cpu >= prev[i].cpu ? (int64_t)((cpu - prev[i].cpu) / 19200) : 0;
		}
	}
	return -1;
}

static void
psnap_save(void)
{
	for (uint32_t i = 0; i < ps_np; i++) {
		ps_prev_p[i].id = (uint64_t)ps_p[i].pid;
		ps_prev_p[i].cpu = ps_p[i].cpu;
	}
	ps_prev_np = ps_np;
	for (uint32_t i = 0; i < ps_nt; i++) {
		ps_prev_t[i].id = ps_t[i].tid;
		ps_prev_t[i].cpu = ps_t[i].cpu;
	}
	ps_prev_nt = ps_nt;
}

static void
psnap_print(uint64_t secs, bool deep)
{
	bool have_prev = ps_prev_np != 0;
	printf("OP2 PSNAP begin at %llu s: %u processes, %u threads recorded, %u lost, deep %d, cache slide 0x%x "
	    "(frames in the cache are unslid; cpu in ms)\n", (unsigned long long)secs, ps_np, ps_nt, ps_lost, deep, ps_slide);
	uint32_t ti = 0;
	for (uint32_t i = 0; i < ps_np; i++) {
		struct psnap_proc *pp = &ps_p[i];
		printf("OP2 PSNAP P %d %d %s thr %u run %u cpu %llu d %lld\n", pp->pid, pp->ppid, pp->name,
		    pp->nthreads, pp->nrun, (unsigned long long)(pp->cpu / 19200),
		    (long long)psnap_delta(have_prev ? ps_prev_p : NULL, ps_prev_np, (uint64_t)pp->pid, pp->cpu));
		for (; ti < ps_nt && ps_t[ti].pidx == i; ti++) {
			struct psnap_thread *t = &ps_t[ti];
			if (pp->pid == 0) {   /* a kernel thread that used over 0.1 s since the last snapshot */
				int64_t d = psnap_delta(have_prev ? ps_prev_t : NULL, ps_prev_nt, t->tid, t->cpu);
				if (d >= 100) {
					printf("OP2 PSNAP K %llu %s cpu %llu d %lld\n", (unsigned long long)t->tid,
					    t->ctx != 0 ? "idle" : ((char *)t->fr)[0] != '\0' ? (char *)t->fr : "-", (unsigned long long)(t->cpu / 19200), (long long)d);
				}
				continue;
			}
			if (psnap_idle(t)) {
				continue;
			}
			char own[64], tsw[64], fr[PSNAP_FRAMES * 12 + 8];
			bool owner_is_pid = (t->hint == kThreadWaitOnProcess);
			if (t->hint == kThreadWaitPortReceive || t->hint == kThreadWaitPortSend) {
				/* receive: a port name in the receiver's space; send: the receiver's pid */
				if (t->hint == kThreadWaitPortSend) {
					owner_is_pid = true;
				} else if (t->owner != 0 && t->owner < STACKSHOT_WAITOWNER_SUSPENDED) {
					snprintf(own, sizeof(own), "name0x%llx%s", (unsigned long long)t->owner,
					    (t->wflags & STACKSHOT_WAITINFO_FLAGS_SPECIALREPLY) ? "-reply" : "");
					goto own_done;
				}
			}
			psnap_who(own, sizeof(own), t->owner, owner_is_pid);
own_done:
			if (t->tsflags == 0) {
				strlcpy(tsw, "-", sizeof(tsw));
			} else {
				bool tpid = (t->tsflags & (STACKSHOT_TURNSTILE_STATUS_BLOCKED_ON_TASK |
				    STACKSHOT_TURNSTILE_STATUS_WORKQUEUE)) != 0;
				char w[56];
				psnap_who(w, sizeof(w), t->tsctx, tpid);
				snprintf(tsw, sizeof(tsw), "%llx:%s", (unsigned long long)(t->tsflags & 0xff), w);
			}
			size_t off = 0;
			fr[0] = '\0';
			for (int f = 0; f < t->nfr && off + 13 < sizeof(fr); f++) {
				uint64_t a = t->fr[f];
				if (a >= 0x180000000ULL + ps_slide && a < 0x280000000ULL + ps_slide) {
					a -= ps_slide;
				}
				off += snprintf(fr + off, sizeof(fr) - off, " %llx", (unsigned long long)a);
			}
			printf("OP2 PSNAP   %s%llu %s hint %s own %s ctx %llx ts %s cpu %llu d %lld fr%s\n", t->main ? "main " : "",
			    (unsigned long long)t->tid, (t->state & TH_RUN) ? "run" : ((t->state & TH_WAIT) ? "wait" : "other"),
			    psnap_hint(t->hint), own, (unsigned long long)(t->ctx & 0xffffffffffULL), tsw,
			    (unsigned long long)(t->cpu / 19200),
			    (long long)psnap_delta(have_prev ? ps_prev_t : NULL, ps_prev_nt, t->tid, t->cpu), fr);
		}
	}
	printf("OP2 PSNAP end\n");
}

static void
op2_psnap_take(uint64_t secs)
{
	bool deep = (processor_avail_count == 1);
	struct proc *lp = proc_find(1);
	if (lp != NULL) {
		ps_slide = op2_shared_region_slide(proc_task(lp));
		proc_rele(lp);
	}

	lck_mtx_lock(&tasks_threads_lock);
	boolean_t istate = ml_set_interrupts_enabled(FALSE);
	unsigned int saved = not_in_kdp;
	if (deep) {
		not_in_kdp = 0;
	}
	psnap_collect(deep);
	not_in_kdp = saved;
	ml_set_interrupts_enabled(istate);
	lck_mtx_unlock(&tasks_threads_lock);

	psnap_print(secs, deep);
	psnap_save();
}

static void
op2_psnap_thread(__unused void *param, __unused wait_result_t wr)
{
	/* op2psnap1 / op2psnap: seconds before the deadline of the first and second snapshot (0 = skip that one) */
	uint32_t deadline = 0, before1 = 240, before = 120;
	PE_parse_boot_argn("op2_deadline", &deadline, sizeof(deadline));
	PE_parse_boot_argn("op2psnap1", &before1, sizeof(before1));
	PE_parse_boot_argn("op2psnap", &before, sizeof(before));
	if (before == 0 || deadline <= before + 30) {
		return;
	}
	uint32_t at1 = (before1 > before && deadline > before1 + 30) ? deadline - before1 : 0;
	uint32_t at = deadline - before;
	ps_p = kalloc_data(sizeof(*ps_p) * PSNAP_PROCS, Z_WAITOK | Z_ZERO);
	ps_t = kalloc_data(sizeof(*ps_t) * PSNAP_THREADS, Z_WAITOK | Z_ZERO);
	ps_prev_p = kalloc_data(sizeof(*ps_prev_p) * PSNAP_PROCS, Z_WAITOK | Z_ZERO);
	ps_prev_t = kalloc_data(sizeof(*ps_prev_t) * PSNAP_THREADS, Z_WAITOK | Z_ZERO);
	if (ps_p == NULL || ps_t == NULL || ps_prev_p == NULL || ps_prev_t == NULL) {
		printf("OP2 PSNAP: no memory\n");
		return;
	}
	printf("OP2 PSNAP: armed, snapshots at %u s and %u s (deadline %u s)\n", at1, at, deadline);
	bool first_done = (at1 == 0);
	for (;;) {
		IOSleep(5000);
		uint64_t secs = mach_absolute_time() / 19200000ULL;   /* 19.2 MHz counter */
		if (!first_done && secs >= at1) {
			op2_psnap_take(secs);
			first_done = true;
		}
		if (secs >= at) {
			op2_psnap_take(secs);
			break;
		}
	}
	/* the tables stay allocated: one snapshot per boot */
}

void op2_psnap_start(void);
void
op2_psnap_start(void)
{
	thread_t th;
	if (kernel_thread_start(op2_psnap_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}

#endif /* ARM64_BOARD_CONFIG_MSM8994 */

#if defined(ARM64_BOARD_CONFIG_MSM8994)
/*
 * 2026-12-04, I9 D3: the calling thread's own user stack (pc, lr, then the frame-pointer chain, 12 frames at most),
 * shared-cache frames unslid like the snapshot's. Called from a user client method (the thread is the caller), so
 * copyin reads its stack. Prints "OP2 USTACK <tag>: ...".
 */
void op2_psnap_ustack(const char *tag);

void
op2_psnap_ustack(const char *tag)
{
	thread_t thread = current_thread();
	arm_saved_state_t *ss = get_user_regs(thread);
	if (ss == NULL || !is_saved_state64(ss)) {
		return;
	}
	uint32_t slide = op2_shared_region_slide(current_task());
	uint64_t fr[14];
	int n = 0;
	fr[n++] = get_saved_state_pc(ss);
	fr[n++] = get_saved_state_lr(ss);
	uint64_t fp = get_saved_state_fp(ss);
	while (n < 14 && fp != 0 && (fp & 7) == 0) {
		uint64_t pair[2];
		if (copyin((user_addr_t)fp, pair, sizeof(pair)) != 0 || pair[1] == 0) {
			break;
		}
		fr[n++] = pair[1];
		if (pair[0] <= fp) {
			break;
		}
		fp = pair[0];
	}
	char line[300];
	int len = snprintf(line, sizeof(line), "OP2 USTACK %s: slide 0x%x", tag, slide);
	for (int i = 0; i < n && len < (int)sizeof(line) - 20; i++) {
		uint64_t a = fr[i];
		if (a >= 0x180000000ULL + slide && a < 0x280000000ULL + slide) {
			a -= slide;
		}
		len += snprintf(line + len, sizeof(line) - len, " %llx", (unsigned long long)a);
	}
	printf("%s\n", line);
}

/*
 * 2026-12-14: was this user client method called by one library through another? Walks the calling thread's user stack
 * as op2_psnap_ustack does: past the frames before [via_lo, via_hi), through the ones in it, and answers whether the
 * next one lies in [lo, hi). Addresses are unslid ones of the shared cache.
 */
int op2_psnap_called_by(uint64_t via_lo, uint64_t via_hi, uint64_t lo, uint64_t hi);

int
op2_psnap_called_by(uint64_t via_lo, uint64_t via_hi, uint64_t lo, uint64_t hi)
{
	arm_saved_state_t *ss = get_user_regs(current_thread());
	if (ss == NULL || !is_saved_state64(ss)) {
		return 0;
	}
	uint64_t slide = op2_shared_region_slide(current_task());
	uint64_t fp = get_saved_state_fp(ss);
	int via = 0;
	for (int n = 0; n < 16 && fp != 0 && (fp & 7) == 0; n++) {
		uint64_t pair[2];
		if (copyin((user_addr_t)fp, pair, sizeof(pair)) != 0 || pair[1] == 0) {
			break;
		}
		uint64_t a = pair[1] - slide;
		if (a >= via_lo && a < via_hi) {
			via = 1;
		} else if (via) {
			return a >= lo && a < hi;
		}
		if (pair[0] <= fp) {
			break;
		}
		fp = pair[0];
	}
	return 0;
}

/*
 * 2026-12-15: the user stacks of one process's waiting threads, by name ("OP2 TSTACK" lines), also with several CPUs:
 * only threads that are not running, read through the page tables (no faults). Frames in the shared cache are unslid;
 * those in the program itself are printed relative to its first mapping ("+offset").
 */
void op2_psnap_task(const char *name);

#define TSTACK_THREADS 16

void
op2_psnap_task(const char *name)
{
	static struct { uint64_t tid; int hint; int n; uint64_t fr[16]; } st[TSTACK_THREADS];
	task_t task, found = TASK_NULL;
	thread_t thread;
	int nt = 0;

	lck_mtx_lock(&tasks_threads_lock);
	queue_iterate(&tasks, task, task_t, tasks) {
		struct proc *p = get_bsdtask_info(task);
		if (p != NULL && task != kernel_task && task->map != VM_MAP_NULL && strcmp(proc_best_name(p), name) == 0) {
			found = task;
			task_reference(found);
			break;
		}
	}
	if (found != TASK_NULL) {
		pmap_t pmap = vm_map_pmap(found->map);
		queue_iterate(&found->threads, thread, thread_t, task_threads) {
			if (nt >= TSTACK_THREADS || (thread->state & TH_RUN) || !(thread->state & TH_WAIT)) {
				continue;
			}
			arm_saved_state_t *ss = get_user_regs(thread);
			if (ss == NULL || !is_saved_state64(ss)) {
				continue;
			}
			st[nt].tid = thread_tid(thread);
			st[nt].hint = thread->block_hint;
			int n = 0;
			st[nt].fr[n++] = get_saved_state_pc(ss);
			st[nt].fr[n++] = get_saved_state_lr(ss);
			uint64_t fp = get_saved_state_fp(ss), next = 0, lr = 0;
			while (n < 16 && fp != 0 && psnap_read_user(pmap, fp, &next) && psnap_read_user(pmap, fp + 8, &lr) &&
			    (lr &= 0x0000000fffffffffULL) != 0) {
				st[nt].fr[n++] = lr;
				if (next <= fp) {
					break;
				}
				fp = next;
			}
			st[nt++].n = n;
		}
	}
	lck_mtx_unlock(&tasks_threads_lock);
	if (found == TASK_NULL) {
		printf("OP2 TSTACK: no process %s\n", name);
		return;
	}
	uint64_t slide = op2_shared_region_slide(found), base = 0;
	vm_map_lock_read(found->map);
	if (vm_map_first_entry(found->map) != vm_map_to_entry(found->map)) {
		base = vm_map_first_entry(found->map)->vme_start;
	}
	vm_map_unlock_read(found->map);
	task_deallocate(found);
	for (int i = 0; i < nt; i++) {
		char line[400];
		int len = snprintf(line, sizeof(line), "OP2 TSTACK %s: %llu wait %s:", name, (unsigned long long)st[i].tid,
		    psnap_hint((uint8_t)st[i].hint));
		for (int k = 0; k < st[i].n && len < (int)sizeof(line) - 20; k++) {
			uint64_t a = st[i].fr[k];
			if (a >= 0x180000000ULL + slide && a < 0x280000000ULL + slide) {
				len += snprintf(line + len, sizeof(line) - len, " %llx", (unsigned long long)(a - slide));
			} else if (a >= base && a < base + 0x4000000ULL) {
				len += snprintf(line + len, sizeof(line) - len, " +%llx", (unsigned long long)(a - base));
			} else {
				len += snprintf(line + len, sizeof(line) - len, " ?%llx", (unsigned long long)a);
			}
		}
		printf("%s\n", line);
	}
}
#endif
