// Runs on the phone as root: runs one command in a throwaway box. No network, no root, only the work folder is writable.
// usage: runbox ROOT WORK_DIR SECONDS program args...
#define _GNU_SOURCE
#include <errno.h>
#include <grp.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#define ID 1500
static pid_t kid;
static void die(const char *w) { fprintf(stderr, "runbox: %s: %s\n", w, strerror(errno)); exit(125); }
static void late(int s) { (void)s; kill(kid, SIGKILL); static const char m[] = "\n[stopped: time limit]\n"; if (write(2, m, sizeof m - 1)) {} }
static void bindm(const char *src, const char *root, const char *dst, unsigned long fl) {
	char p[512]; snprintf(p, sizeof p, "%s%s", root, dst);
	if (mount(src, p, 0, MS_BIND, 0) || mount(0, p, 0, MS_REMOUNT | MS_BIND | fl, 0)) die(p);
}
static void lim(int r, unsigned long v) { struct rlimit l = {v, v}; if (setrlimit(r, &l)) die("limit"); }
int main(int c, char **v) {
	if (c < 5) return 2;
	const char *root = v[1], *work = v[2]; int secs = atoi(v[3]); char p[512];
	if (secs < 1 || secs > 300) return 2;
	if (unshare(CLONE_NEWNS | CLONE_NEWIPC | CLONE_NEWUTS | CLONE_NEWNET | CLONE_NEWPID)) die("unshare");
	if (mount(0, "/", 0, MS_REC | MS_PRIVATE, 0)) die("private");
	kid = fork(); if (kid < 0) die("fork");
	if (kid) { int st; signal(SIGALRM, late); alarm(secs); while (waitpid(kid, &st, 0) < 0 && errno == EINTR) {} return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st); }
	prctl(PR_SET_PDEATHSIG, SIGKILL);
	if (mount(root, root, 0, MS_BIND, 0) || mount(0, root, 0, MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID | MS_NODEV, 0)) die("root");
	bindm(work, root, work, MS_NOSUID | MS_NODEV | MS_NOATIME);
	snprintf(p, sizeof p, "%s/tmp", root); if (mount("tmpfs", p, "tmpfs", MS_NOSUID | MS_NODEV, "size=128m,mode=1777")) die("tmp");
	const char *d[] = {"/dev/null", "/dev/zero", "/dev/urandom"}; for (int i = 0; i < 3; i++) bindm(d[i], root, d[i], MS_NOSUID | MS_NOEXEC);
	lim(RLIMIT_AS, 800ul << 20); lim(RLIMIT_CPU, secs); lim(RLIMIT_FSIZE, 100ul << 20); lim(RLIMIT_CORE, 0); lim(RLIMIT_NPROC, 64); lim(RLIMIT_NOFILE, 128);
	cpu_set_t s; CPU_ZERO(&s); for (int i = 2; i < 7; i++) CPU_SET(i, &s); if (sched_setaffinity(0, sizeof s, &s)) die("cpus");
	if (chroot(root) || chdir(work)) die("chroot");
	for (int i = 0; i < 64; i++) prctl(PR_CAPBSET_DROP, i, 0, 0, 0);
	if (setgroups(0, 0) || setresgid(ID, ID, ID) || setresuid(ID, ID, ID)) die("drop user");
	prctl(PR_SET_PDEATHSIG, SIGKILL); // changing user clears it
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) die("nnp");
	if (!setuid(0)) return 125;
	for (int i = 3; i < 256; i++) close(i);
	char *env[] = {"PATH=/usr/bin:/bin", "HOME=/tmp", "TMPDIR=/tmp", "LANG=C.UTF-8", "PYTHONDONTWRITEBYTECODE=1", 0};
	execve(v[4], v + 4, env); die(v[4]);
}
