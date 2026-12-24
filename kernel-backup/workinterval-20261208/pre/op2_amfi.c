/*
 * OnePlus 2 Built-in MAC Policy Shim (AMFI, Sandbox, Quarantine)
 *
 * Implements minimal MAC policy modules to allow real Apple iOS 12.5.7
 * userland (dyld, launchd, and system services) to evaluate policies,
 * validate signatures as platform binaries, and run daemons cleanly.
 *
 * ios15: carried over from main (xnu-4903) for xnu-8020 / iOS 15.6. Only change: 8020's
 * mpo_vnode_check_signature_t takes an extra `unsigned int platform` argument; the other hooks are unchanged.
 * iOS 15's launchd refuses boot tasks that are not platform binaries ("boot task is not a platform binary
 * (fsck, /sbin/fsck)"); this policy marks signed code CS_PLATFORM_BINARY, as AMFI and the trust cache do.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/proc_internal.h>
#include <sys/kauth.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/socketvar.h>
#include <sys/codesign.h>
#include <kern/cs_blobs.h>
#include <security/mac_policy.h>
#include <sys/ubc_internal.h>   /* ios15: struct cs_blob (csb_entitlements_blob) */
#include <libkern/libkern.h>     /* osobject_release */

/* ios15: the entitlements provider (iokit/Kernel/arm/OP2Entitlements.cpp) */
void *op2_entitlements_create(const void *raw_entitlements_blob);
void op2_entitlements_register_amfi(void);

#define AMFI_CALL_DYLD_POLICY_SELF    0x5a
#define AMFI_CALL_DYLD_POLICY_PROC    0x5b

/* All dyld permission flags */
#define AMFI_DYLD_ALL_ALLOWED         0xffffffffffffffffULL

struct amfi_dyld_policy_self_args {
	uint64_t in_flags;
	user_addr_t out_flags_ptr;
};

struct amfi_dyld_policy_proc_args {
	pid_t pid;
	uint32_t pad;
	uint64_t in_flags;
	user_addr_t out_flags_ptr;
};

static uint64_t op2_sandbox_seen;

/*
 * Sandbox call 4 (container path), 2026-12-05. libsystem_sandbox's sandbox_container_path_for_pid() and its
 * audit-token twin pass { int64 pid; uint64 pidversion-or-0; user_addr_t buf; uint64 size; uint64 by_token }.
 * PlugInKit's extension start (PKSubsystem) aborts unless it succeeds with a path longer than one character
 * ("plugin has invalid sandbox or container: error 2 path ?"): every widget extension crash-looped on our ENOENT.
 * No real sandbox assigns containers here, so an app extension (executable inside an .appex) asking about ITSELF
 * gets its own home from its environment: CFFIXED_USER_HOME, else HOME, else /private/var/mobile. Everyone else
 * still gets ENOENT (cfprefsd asks about its clients; a wrong answer there would move preferences).
 */
struct op2_sbx_container_args {
	int64_t     pid;
	uint64_t    pidversion;
	user_addr_t buf;
	uint64_t    size;
	uint64_t    by_token;
};

/* the value of NAME= in the calling process's own environment, or NULL; *is_appex: its executable is in an .appex */
static int
op2_self_env(struct proc *p, char *out, size_t outsz, bool *is_appex)
{
	*is_appex = false;
	out[0] = '\0';
	uint32_t len = p->p_argslen;
	if (len == 0 || len > 65536 || p->user_stack == 0) {
		return ENOENT;
	}
	char *a = kalloc_data(len + 1, Z_WAITOK);
	if (a == NULL) {
		return ENOMEM;
	}
	int err = copyin(p->user_stack - len, a, len);
	if (err != 0) {
		kfree_data(a, len + 1);
		return err;
	}
	a[len] = '\0';
	/* exec path first (NUL padded), then argc strings, then the environment */
	const char *cff = NULL, *home = NULL;
	uint32_t i = 0;
	for (const char *q = a; *q != '\0'; q++) {
		if (strncmp(q, ".appex/", 7) == 0) {
			*is_appex = true;
			break;
		}
	}
	while (i < len && a[i] != '\0') {
		i++;
	}
	while (i < len && a[i] == '\0') {
		i++;
	}
	int strings = 0;
	while (i < len) {
		const char *str = &a[i];
		size_t sl = strnlen(str, len - i);
		if (strings >= p->p_argc) {   /* past argv: environment */
			if (strncmp(str, "CFFIXED_USER_HOME=", 18) == 0) {
				cff = str + 18;
			} else if (strncmp(str, "HOME=", 5) == 0) {
				home = str + 5;
			}
		}
		strings++;
		i += (uint32_t)sl + 1;
	}
	const char *v = (cff != NULL && cff[0] != '\0') ? cff : (home != NULL && home[0] != '\0') ? home : "/private/var/mobile";
	strlcpy(out, v, outsz);
	kfree_data(a, len + 1);
	return 0;
}

static int
op2_sandbox_container_path(struct proc *p, user_addr_t arg)
{
	struct op2_sbx_container_args ka;
	if (p == NULL || copyin(arg, &ka, sizeof(ka)) != 0) {
		return ENOENT;
	}
	if (ka.pid != 0 && ka.pid != p->p_pid) {
		return ENOENT;   /* about another process: unchanged */
	}
	char path[MAXPATHLEN];
	bool appex = false;
	if (op2_self_env(p, path, sizeof(path), &appex) != 0 || !appex) {
		return ENOENT;
	}
	size_t n = strlen(path) + 1;
	if (ka.buf == 0 || ka.size < n) {
		return ERANGE;
	}
	int err = copyout(path, ka.buf, n);
	static int logged;
	if (logged < 20) {
		logged++;
		char name[32] = {0};
		proc_name(p->p_pid, name, sizeof(name));
		printf("OP2 Sandbox: container path for %s[%d]: %s (%d)\n", name, p->p_pid, path, err);
	}
	return err;
}

static int
op2_mac_policy_syscall(struct proc *p, int call, user_addr_t arg)
{
	int pid = p ? p->p_pid : -1;

	if (call == AMFI_CALL_DYLD_POLICY_SELF) {
		struct amfi_dyld_policy_self_args kargs;
		int err = copyin(arg, &kargs, sizeof(kargs));
		if (err) {
			return err;
		}

		uint64_t out_flags = AMFI_DYLD_ALL_ALLOWED;
		if (kargs.out_flags_ptr != 0) {
			err = copyout(&out_flags, kargs.out_flags_ptr, sizeof(out_flags));
			if (err) {
				return err;
			}
		}
		return 0;
	}

	if (call == AMFI_CALL_DYLD_POLICY_PROC) {
		struct amfi_dyld_policy_proc_args kargs;
		int err = copyin(arg, &kargs, sizeof(kargs));
		if (err) {
			struct amfi_dyld_policy_self_args fallback;
			if (copyin(arg, &fallback, sizeof(fallback)) == 0 && fallback.out_flags_ptr != 0) {
				uint64_t out_flags = AMFI_DYLD_ALL_ALLOWED;
				copyout(&out_flags, fallback.out_flags_ptr, sizeof(out_flags));
			}
			return 0;
		}

		uint64_t out_flags = AMFI_DYLD_ALL_ALLOWED;
		if (kargs.out_flags_ptr != 0) {
			copyout(&out_flags, kargs.out_flags_ptr, sizeof(out_flags));
		}
		return 0;
	}

	if (call >= 0 && call < 64 && !(op2_sandbox_seen & (1ULL << call))) {
		op2_sandbox_seen |= 1ULL << call;
		char name[32] = {0};
		proc_name(pid, name, sizeof(name));
		printf("OP2 Sandbox: %s op %d\n", name, call);
	}

	switch (call) {
	case 2: {
		/*
		 * sandbox_check() / _sandbox_check_by_audit_token():
		 * arg[0] is user_addr_t out_ptr pointing to result on user stack.
		 * Userland expects *out_ptr == 0 for allowed (non-zero = denied).
		 */
		user_addr_t out_ptr = 0;
		if (copyin(arg, &out_ptr, sizeof(out_ptr)) == 0 && out_ptr != 0) {
			uint64_t zero = 0;
			copyout(&zero, out_ptr, sizeof(zero));
		}
		return 0;
	}
	case 28: /* 0x1c */ {
		/*
		 * sandbox_check_by_audit_token() variant:
		 * arg[16] is user_addr_t out_ptr pointing to result on user stack.
		 * Userland initializes result to -1 and returns it if syscall returns 0.
		 */
		user_addr_t out_ptr = 0;
		if (copyin(arg + 16, &out_ptr, sizeof(out_ptr)) == 0 && out_ptr != 0) {
			uint64_t zero = 0;
			copyout(&zero, out_ptr, sizeof(zero));
		}
		if (copyin(arg, &out_ptr, sizeof(out_ptr)) == 0 && out_ptr != 0) {
			uint64_t zero = 0;
			copyout(&zero, out_ptr, sizeof(zero));
		}
		return 0;
	}
	case 259: /* 0x103 */ {
		/*
		 * sandbox_check_by_reference():
		 * arg[8] is user_addr_t out_ptr.
		 */
		user_addr_t out_ptr = 0;
		if (copyin(arg + 8, &out_ptr, sizeof(out_ptr)) == 0 && out_ptr != 0) {
			uint64_t zero = 0;
			copyout(&zero, out_ptr, sizeof(zero));
		}
		return 0;
	}
	case 4:         /* container path (audit token / pid): app extensions asking about themselves get their home */
		return op2_sandbox_container_path(p, arg);
	case 5:         /* extension issue */
	case 6:         /* extension consume */
	case 0x43:      /* container expected */
		return ENOENT;
	default:
		return 0;
	}
}

/* "Audio" anywhere in a file name (the kernel has no strstr) */
static bool
op2_name_has_audio(const char *n)
{
	for (; *n != '\0'; n++) {
		if (strncmp(n, "Audio", 5) == 0) {
			return true;
		}
	}
	return false;
}

static int
op2_mac_vnode_check_signature(struct vnode *vp, __unused struct label *label,
    __unused cpu_type_t cpu_type, struct cs_blob *cs_blob,
    unsigned int *cs_flags, __unused unsigned int *signer_type,
    __unused int flags, __unused unsigned int platform,  /* ios15: new in xnu-8020's mpo_vnode_check_signature_t */
    __unused char **fatal_failure_desc, __unused size_t *fatal_failure_desc_len)
{
	if (cs_flags != NULL) {
		*cs_flags |= CS_VALID | CS_SIGNED | CS_PLATFORM_BINARY | CS_DEBUGGED;
	}
	/*
	 * ios15: attach the signature's entitlements, as AMFI does. xnu-8020 reads entitlements only through this object
	 * (IOTaskHasEntitlement, IOUserClient, csops); ubc_cs_blob_add drops csb_entitlements_blob right after this hook.
	 */
	if (cs_blob != NULL && cs_blob->csb_entitlements_blob != NULL && cs_blob->csb_entitlements == NULL) {
		void *ent = op2_entitlements_create(cs_blob->csb_entitlements_blob);
		if (ent != NULL) {
			csblob_os_entitlements_set(cs_blob, ent);   /* retains */
			osobject_release(ent);
		}
	}
	/* audio plug-ins (HAL drivers, mediaserverd's plug-ins): which ones load, 30 lines at most */
	static int op2_audio_logged;
	if (vp != NULL && vp->v_name != NULL && op2_name_has_audio(vp->v_name) && op2_audio_logged < 30) {
		op2_audio_logged++;
		printf("OP2 MAC: signature for '%s' (audio plug-in)\n", vp->v_name);
	}
	extern int cs_debug;
	if (cs_debug > 0 && vp != NULL && vp->v_name != NULL) {
		printf("OP2 MAC: vnode_check_signature for '%s' -> platform binary\n", vp->v_name);
	}
	return 0;
}

static int
op2_mac_proc_check_run_cs_invalid(__unused struct proc *p)
{
	return 0;
}

static int
op2_mac_proc_check_get_cs_info(__unused kauth_cred_t cred, __unused struct proc *target, __unused unsigned int op)
{
	return 0;
}

static int
op2_mac_proc_check_set_cs_info(__unused kauth_cred_t cred, __unused struct proc *target, __unused unsigned int op)
{
	return 0;
}

static int
op2_mac_proc_check_fork(__unused kauth_cred_t cred, __unused struct proc *proc)
{
	return 0;
}

static const struct mac_policy_ops op2_mac_ops = {
	.mpo_policy_syscall = op2_mac_policy_syscall,
	.mpo_vnode_check_signature = op2_mac_vnode_check_signature,
	.mpo_proc_check_run_cs_invalid = op2_mac_proc_check_run_cs_invalid,
	.mpo_proc_check_get_cs_info = op2_mac_proc_check_get_cs_info,
	.mpo_proc_check_set_cs_info = op2_mac_proc_check_set_cs_info,
	.mpo_proc_check_fork = op2_mac_proc_check_fork,
};

static struct mac_policy_conf op2_amfi_mac_conf = {
	.mpc_name = "AMFI",
	.mpc_fullname = "OnePlus 2 Built-in AMFI Shim",
	.mpc_field_off = NULL,
	.mpc_labelnames = NULL,
	.mpc_labelname_count = 0,
	.mpc_ops = &op2_mac_ops,
	.mpc_loadtime_flags = 0,
	.mpc_runtime_flags = 0,
};

static struct mac_policy_conf op2_sandbox_mac_conf = {
	.mpc_name = "Sandbox",
	.mpc_fullname = "OnePlus 2 Built-in Sandbox Shim",
	.mpc_field_off = NULL,
	.mpc_labelnames = NULL,
	.mpc_labelname_count = 0,
	.mpc_ops = &op2_mac_ops,
	.mpc_loadtime_flags = 0,
	.mpc_runtime_flags = 0,
};

static struct mac_policy_conf op2_quarantine_mac_conf = {
	.mpc_name = "Quarantine",
	.mpc_fullname = "OnePlus 2 Built-in Quarantine Shim",
	.mpc_field_off = NULL,
	.mpc_labelnames = NULL,
	.mpc_labelname_count = 0,
	.mpc_ops = &op2_mac_ops,
	.mpc_loadtime_flags = 0,
	.mpc_runtime_flags = 0,
};

static mac_policy_handle_t op2_amfi_mac_handle;
static mac_policy_handle_t op2_sandbox_mac_handle;
static mac_policy_handle_t op2_quarantine_mac_handle;

void op2_amfi_policy_register(void);
void
op2_amfi_policy_register(void)
{
	int err;

	/* ios15: the kernel's AMFI interface for entitlements; before machine_lockdown like the policies (amfi is
	 * SECURITY_READ_ONLY_LATE) */
	op2_entitlements_register_amfi();

	err = mac_policy_register(&op2_amfi_mac_conf, &op2_amfi_mac_handle, NULL);
	printf("OP2 MAC: policy register '%s' -> %s (err=%d, handle=%u)\n",
	       op2_amfi_mac_conf.mpc_name, err ? "FAILED" : "OK", err, (unsigned int)op2_amfi_mac_handle);

	err = mac_policy_register(&op2_sandbox_mac_conf, &op2_sandbox_mac_handle, NULL);
	printf("OP2 MAC: policy register '%s' -> %s (err=%d, handle=%u)\n",
	       op2_sandbox_mac_conf.mpc_name, err ? "FAILED" : "OK", err, (unsigned int)op2_sandbox_mac_handle);

	err = mac_policy_register(&op2_quarantine_mac_conf, &op2_quarantine_mac_handle, NULL);
	printf("OP2 MAC: policy register '%s' -> %s (err=%d, handle=%u)\n",
	       op2_quarantine_mac_conf.mpc_name, err ? "FAILED" : "OK", err, (unsigned int)op2_quarantine_mac_handle);
}
