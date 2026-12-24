/*
 * op2ssh: starts an SSH server on the USB network (iOS 15; from userland/op2shell of the iOS 12 port, 2026-12-17).
 *
 * The kernel runs it once per boot in place of /usr/libexec/misd (bsd/kern/kern_exec.c op2_ssh_redirect, boot-arg op2ssh=1).
 * It forks and at once execs the real misd, so launchd's job is the real one. The child writes the programs it carries
 * (dash, op2box, dropbear, scp, the allowed public key) to /usr/local/bin and /usr/local/etc/op2ssh when missing or different,
 * links op2box's commands, and starts dropbear, whose login shell is dash (tools/op2ssh-dropbear.patch).
 *
 * Access: the USB address only (192.168.7.2, never the Wi-Fi one), one public key, no passwords.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define BLOB(sym, sect, file) \
	extern const unsigned char sym##_start[], sym##_end[]; \
	__asm__(".section __DATA," sect "\n.globl _" #sym "_start\n_" #sym "_start:\n.incbin \"" file "\"\n" \
	        ".globl _" #sym "_end\n_" #sym "_end:\n.text\n")
BLOB(b_dash, "__dash", DASH_BIN);
BLOB(b_box, "__op2box", BOX_BIN);
BLOB(b_dropbear, "__dropbear", DROPBEAR_BIN);
BLOB(b_scp, "__scpbin", SCP_BIN);
BLOB(b_keys, "__authkeys", AUTHKEYS_BIN);

#define REAL "/usr/libexec/misd"
#define BIN "/usr/local/bin/"
#define ETC "/usr/local/etc/op2ssh"
#define ADDR "192.168.7.2:22"

static void
say(const char *fmt, const char *a, int n)
{
	char b[256];
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	int l = snprintf(b, sizeof(b), fmt, a, n);
	if (fd >= 0) {
		write(fd, b, (size_t)(l < (int)sizeof(b) ? l : (int)sizeof(b) - 1));
		close(fd);
	}
}

static int
put(const char *path, const unsigned char *start, const unsigned char *end, mode_t mode)
{
	size_t n = (size_t)(end - start);
	struct stat st;
	char tmp[256];
	if (lstat(path, &st) == 0 && S_ISREG(st.st_mode) && (size_t)st.st_size == n) {
		int fd = open(path, O_RDONLY);
		unsigned char *b = fd >= 0 ? malloc(n) : NULL;
		int same = b != NULL && read(fd, b, n) == (ssize_t)n && memcmp(b, start, n) == 0;
		free(b);
		if (fd >= 0)
			close(fd);
		if (same)
			return chmod(path, mode);
	}
	snprintf(tmp, sizeof(tmp), "%s.new", path);
	unlink(tmp);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, mode);
	int ok = fd >= 0 && write(fd, start, n) == (ssize_t)n && fchmod(fd, mode) == 0 && fsync(fd) == 0;
	if (fd >= 0)
		close(fd);
	if (ok && rename(tmp, path) == 0)
		return 0;
	int e = errno;
	unlink(tmp);
	say("OP2 SSH: cannot write %s (errno %d)\n", path, e);
	return -1;
}

static int
server(void)
{
	static const char *const applets[] = { "ls", "cat", "cp", "mv", "rm", "mkdir", "ln", "chmod", "head", "tail", "ps",
		"killall", "sha256", "sync", "sleep", "grep", NULL };
	struct stat st;
	char p[128];
	mkdir("/usr/local", 0755);
	mkdir("/usr/local/bin", 0755);
	mkdir("/usr/local/etc", 0755);
	mkdir(ETC, 0700);
	if (put(BIN "dash", b_dash_start, b_dash_end, 0755) || put(BIN "op2box", b_box_start, b_box_end, 0755) ||
	    put(BIN "dropbear", b_dropbear_start, b_dropbear_end, 0755) || put(BIN "scp", b_scp_start, b_scp_end, 0755) ||
	    put(ETC "/authorized_keys", b_keys_start, b_keys_end, 0600))
		return 1;
	for (int i = 0; applets[i] != NULL; i++) {
		snprintf(p, sizeof(p), BIN "%s", applets[i]);
		if (lstat(p, &st) != 0)
			symlink("op2box", p);
	}
	say("OP2 SSH: starting on %s (pid %d)\n", ADDR, getpid());
	/* -F: stays this process, restarted below; -R: makes its host key once (ETC/host_ed25519). Passwords and forwarding are
	 * not compiled in (tools/build-op2ssh.sh) */
	for (int tries = 0; tries < 20; tries++) {
		pid_t pid = fork();
		if (pid == 0) {
			int fd = open("/private/var/tmp/op2ssh.log", O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0600);
			if (fd >= 0) {
				dup2(fd, 1);
				dup2(fd, 2);
			}
			execl(BIN "dropbear", "dropbear", "-F", "-E", "-R", "-D", ETC, "-p", ADDR, "-P",
			    "/private/var/tmp/op2ssh.pid", (char *)NULL);
			_exit(127);
		}
		int status = 0;
		while (pid > 0 && waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		say("OP2 SSH: %s ended (status 0x%x)\n", "dropbear", status);
		sleep(5);
	}
	return 1;
}

int
main(__attribute__((unused)) int argc, char **argv)
{
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		signal(SIGHUP, SIG_IGN);
		chdir("/");
		int fd = open("/dev/null", O_RDWR);
		for (int i = 0; fd >= 0 && i < 3; i++)
			dup2(fd, i);
		_exit(server());
	}
	pid_t spid = fork();
	if (spid == 0) {
		setsid();
		signal(SIGHUP, SIG_IGN);
		chdir("/");
		if (access("/usr/local/bin/op2sliderd", X_OK) != 0)
			_exit(0);
		for (;;) {
			pid_t c = fork();
			if (c == 0) {
				int fd = open("/private/var/tmp/op2sliderd-stdout.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
				if (fd >= 0) {
					dup2(fd, 1);
					dup2(fd, 2);
				}
				execl("/usr/local/bin/op2sliderd", "op2sliderd", (char *)NULL);
				_exit(127);
			}
			int st = 0;
			while (c > 0 && waitpid(c, &st, 0) < 0 && errno == EINTR)
				;
			say("OP2 SLIDER: op2sliderd ended (status 0x%x)\n", "", st);
			sleep(5);
		}
	}
	argv[0] = (char *)REAL;
	execv(REAL, argv);
	return 1;
}
