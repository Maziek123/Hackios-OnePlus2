/*
 * op2box: the few file and process commands the SSH shell needs (iOS ships none). One program, named by its links:
 * ls cat cp mv rm mkdir ln chmod head tail grep ps killall sha256 sync sleep. Plain versions: see usage() for the options.
 * cp and mv replace a file by renaming a complete new copy over it, so a library in use keeps its old contents until
 * its program restarts. rm takes single files and empty folders only: no recursive delete, on purpose.
 */
#include <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

static int
bad(const char *what)
{
	fprintf(stderr, "%s: %s\n", what, strerror(errno));
	return 1;
}

static int
usage(void)
{
	fprintf(stderr, "ls [-l] [PATH..] | cat/sha256 [FILE..] | cp/mv FROM TO | rm FILE-OR-EMPTY-FOLDER.. | mkdir [-p] DIR.. |\n"
	    "ln -s TO LINK | chmod OCTAL PATH.. | head/tail [-n N] [FILE] | grep [-v] TEXT [FILE] | ps | killall [-SIG] NAME |\n"
	    "sleep S | sync\n");
	return 2;
}

static int
ls_one(const char *path, const char *name, int l)
{
	struct stat st;
	char to[1024] = "", when[32];
	if (lstat(path, &st) != 0)
		return bad(path);
	if (!l) {
		puts(name);
		return 0;
	}
	if (S_ISLNK(st.st_mode)) {
		ssize_t n = readlink(path, to, sizeof(to) - 1);
		to[n > 0 ? n : 0] = '\0';
	}
	strftime(when, sizeof(when), "%Y-%m-%d %H:%M", localtime(&st.st_mtime));
	printf("%06o %5u %5u %10lld %s %s%s%s\n", st.st_mode, st.st_uid, st.st_gid, (long long)st.st_size, when, name,
	    to[0] ? " -> " : "", to);
	return 0;
}

static int
cmp_name(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

static int
ls(const char *path, int l)
{
	struct stat st;
	if (lstat(path, &st) != 0)
		return bad(path);
	if (S_ISLNK(st.st_mode) && !l)
		stat(path, &st);
	if (!S_ISDIR(st.st_mode))
		return ls_one(path, path, l);
	DIR *d = opendir(path);
	if (d == NULL)
		return bad(path);
	char **v = NULL, p[2048];
	size_t n = 0;
	int rc = 0;
	for (struct dirent *e; (e = readdir(d)) != NULL;) {
		if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
			continue;
		v = realloc(v, (n + 1) * sizeof(*v));
		v[n++] = strdup(e->d_name);
	}
	closedir(d);
	if (n > 0)
		qsort(v, n, sizeof(*v), cmp_name);
	for (size_t i = 0; i < n; i++) {
		snprintf(p, sizeof(p), "%s/%s", path, v[i]);
		rc |= ls_one(p, v[i], l);
	}
	return rc;
}

static int
copy_fd(int in, int out)
{
	static char b[1 << 17];
	for (ssize_t n; (n = read(in, b, sizeof(b))) != 0;) {
		if (n < 0)
			return -1;
		for (ssize_t o = 0, w; o < n; o += w)
			if ((w = write(out, b + o, (size_t)(n - o))) <= 0)
				return -1;
	}
	return 0;
}

static int
cp(const char *from, const char *to, int move)
{
	struct stat st, dt;
	char dst[1024], tmp[1100];
	const char *base = strrchr(from, '/');
	if (stat(to, &dt) == 0 && S_ISDIR(dt.st_mode))
		snprintf(dst, sizeof(dst), "%s/%s", to, base ? base + 1 : from);
	else
		snprintf(dst, sizeof(dst), "%s", to);
	if (move && rename(from, dst) == 0)
		return 0;
	if (move && errno != EXDEV)
		return bad(dst);
	int in = open(from, O_RDONLY);
	if (in < 0 || fstat(in, &st) != 0 || !S_ISREG(st.st_mode)) {
		if (in >= 0)
			errno = EISDIR;
		return bad(from);
	}
	snprintf(tmp, sizeof(tmp), "%s.op2new", dst);
	int had = stat(dst, &dt) == 0;   /* an existing file keeps its owner and mode */
	int out = open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0600);
	if (out < 0)
		return bad(tmp);
	if (copy_fd(in, out) != 0 || fchown(out, had ? dt.st_uid : st.st_uid, had ? dt.st_gid : st.st_gid) != 0 ||
	    fchmod(out, (had ? dt.st_mode : st.st_mode) & 07777) != 0 || fsync(out) != 0 || close(out) != 0 ||
	    rename(tmp, dst) != 0) {
		int e = errno;
		unlink(tmp);
		errno = e;
		return bad(dst);
	}
	close(in);
	return move && unlink(from) != 0 ? bad(from) : 0;
}

static int
procs(const char *name, int sig)   /* name NULL: list; else signal every process called so */
{
	int mib[3] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL }, hit = 0, rc = 0;
	size_t len = 0;
	sysctl(mib, 3, NULL, &len, NULL, 0);
	len += 16 * sizeof(struct kinfo_proc);
	struct kinfo_proc *k = malloc(len);
	if (k == NULL || sysctl(mib, 3, k, &len, NULL, 0) != 0)
		return bad("sysctl");
	for (size_t i = len / sizeof(*k); i-- > 0;) {
		pid_t pid = k[i].kp_proc.p_pid;
		if (name == NULL) {
			printf("%5d %5d %5u %s\n", pid, k[i].kp_eproc.e_ppid, k[i].kp_eproc.e_ucred.cr_uid, k[i].kp_proc.p_comm);
		} else if (pid > 1 && strncmp(k[i].kp_proc.p_comm, name, MAXCOMLEN) == 0) {
			hit++;
			rc |= kill(pid, sig) != 0 ? bad(name) : 0;
		}
	}
	if (name != NULL && hit == 0) {
		fprintf(stderr, "killall: no process called %s\n", name);
		return 1;
	}
	return rc;
}

static int
sha(const char *name, int fd)
{
	static unsigned char b[1 << 17];
	unsigned char h[CC_SHA256_DIGEST_LENGTH];
	CC_SHA256_CTX c;
	ssize_t n;
	CC_SHA256_Init(&c);
	while ((n = read(fd, b, sizeof(b))) > 0)
		CC_SHA256_Update(&c, b, (CC_LONG)n);
	if (n < 0)
		return bad(name);
	CC_SHA256_Final(h, &c);
	for (unsigned i = 0; i < sizeof(h); i++)
		printf("%02x", h[i]);
	printf("  %s\n", name);
	return 0;
}

static int
lines(FILE *f, const char *mode, long n, const char *text, int invert)
{
	char *l = NULL, **ring = NULL;
	size_t cap = 0, at = 0;
	int hit = 0;
	if (mode[0] == 't' && (n <= 0 || n > 100000 || (ring = calloc((size_t)n, sizeof(*ring))) == NULL))
		return usage();
	while (getline(&l, &cap, f) > 0) {
		if (mode[0] == 'h') {
			if (n-- <= 0)
				break;
			fputs(l, stdout);
		} else if (mode[0] == 'g') {
			if ((strstr(l, text) != NULL) != invert) {
				hit = 1;
				fputs(l, stdout);
				fflush(stdout);
			}
		} else {
			free(ring[at % (size_t)n]);
			ring[at++ % (size_t)n] = strdup(l);
		}
	}
	for (size_t i = 0; ring != NULL && i < (size_t)n; i++)
		if (ring[(at + i) % (size_t)n] != NULL)
			fputs(ring[(at + i) % (size_t)n], stdout);
	return mode[0] == 'g' && !hit;
}

int
main(int argc, char **argv)
{
	const char *me = strrchr(argv[0], '/');
	me = me ? me + 1 : argv[0];
	if (strcmp(me, "op2box") == 0) {
		if (argc < 2)
			return usage();
		me = *++argv;
		argc--;
	}
	int rc = 0, i = 1;
#define IS(s) (strcmp(me, s) == 0)
#define OPT(s) (i < argc && strcmp(argv[i], s) == 0 && ++i)
	if (IS("ls")) {
		int l = OPT("-l") || OPT("-la");
		if (i == argc)
			return ls(".", l);
		for (int many = argc - i > 1; i < argc; i++) {
			if (many)
				printf("%s:\n", argv[i]);
			rc |= ls(argv[i], l);
		}
	} else if (IS("cat") || IS("sha256")) {
		int c = IS("cat");
		if (i == argc)
			return c ? (copy_fd(0, 1) != 0 ? bad("cat") : 0) : sha("-", 0);
		for (; i < argc; i++) {
			int fd = open(argv[i], O_RDONLY);
			rc |= fd < 0 ? bad(argv[i]) : c ? (copy_fd(fd, 1) != 0 ? bad(argv[i]) : 0) : sha(argv[i], fd);
			if (fd >= 0)
				close(fd);
		}
	} else if ((IS("cp") || IS("mv")) && argc == 3) {
		return cp(argv[1], argv[2], IS("mv"));
	} else if (IS("rm") && argc > 1) {
		for (struct stat st; i < argc; i++) {
			if (lstat(argv[i], &st) != 0)
				rc |= bad(argv[i]);
			else if ((S_ISDIR(st.st_mode) ? rmdir(argv[i]) : unlink(argv[i])) != 0)
				rc |= bad(argv[i]);
		}
	} else if (IS("mkdir") && argc > 1) {
		for (int p = OPT("-p"); i < argc; i++) {
			for (char *c = argv[i] + 1; p && (c = strchr(c, '/')) != NULL; *c++ = '/') {
				*c = '\0';
				mkdir(argv[i], 0755);
			}
			if (mkdir(argv[i], 0755) != 0 && !(p && errno == EEXIST))
				rc |= bad(argv[i]);
		}
	} else if (IS("ln") && argc == 4 && strcmp(argv[1], "-s") == 0) {
		return symlink(argv[2], argv[3]) != 0 ? bad(argv[3]) : 0;
	} else if (IS("chmod") && argc > 2) {
		char *e;
		long m = strtol(argv[1], &e, 8);
		if (*e != '\0' || e == argv[1] || m < 0 || m > 07777)
			return usage();
		for (i = 2; i < argc; i++)
			rc |= chmod(argv[i], (mode_t)m) != 0 ? bad(argv[i]) : 0;
	} else if (IS("head") || IS("tail") || (IS("grep") && argc > 1)) {
		long n = 10;
		int inv = IS("grep") && OPT("-v");
		if (!IS("grep") && i + 1 < argc && OPT("-n"))
			n = atol(argv[i++]);
		const char *text = IS("grep") ? argv[i++] : NULL;
		if (IS("grep") && text == NULL)
			return usage();
		FILE *f = i < argc ? fopen(argv[i], "r") : stdin;
		return f == NULL ? bad(argv[i]) : lines(f, me, n, text, inv);
	} else if (IS("ps")) {
		return procs(NULL, 0);
	} else if (IS("killall") && argc > 1) {
		int sig = SIGTERM;
		if (argv[i][0] == '-')
			sig = atoi(argv[i++] + 1);
		return i < argc && sig > 0 ? procs(argv[i], sig) : usage();
	} else if (IS("sleep") && argc == 2) {
		usleep((useconds_t)(atof(argv[1]) * 1e6));
	} else if (IS("sync")) {
		sync();
	} else {
		return usage();
	}
	return rc;
}
