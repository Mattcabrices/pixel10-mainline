// Runs on the phone as root: locks a program into a small file tree as a powerless user, then starts it.
// usage: jail ROOT WORK_DIR MODEL_DIR program args...   Inside: /work (writable), /models (read-only), /tmp (RAM, 64 MB)
#define _GNU_SOURCE
#include <errno.h>
#include <grp.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#define ID 1500
static void die(const char *w) { fprintf(stderr, "jail: %s: %s\n", w, strerror(errno)); exit(1); }
static void bindm(const char *src, const char *root, const char *dst, unsigned long fl) {
	char p[512]; snprintf(p, sizeof p, "%s%s", root, dst);
	if (mount(src, p, 0, MS_BIND, 0)) die(p);
	if (mount(0, p, 0, MS_REMOUNT | MS_BIND | fl, 0)) die(p);
}
static void ro(const char *d) { if (!access(d, F_OK)) bindm(d, "", d, MS_NOSUID | MS_RDONLY); }
// "open" mode: all files of the phone, but no raw partitions, no hardware controls, and no power beyond file access.
static void open_mode(char **v) {
	const char *t = "/run/qwen-dev";
	mkdir(t, 0755); if (mount("tmpfs", t, "tmpfs", MS_NOSUID, "size=64k,mode=755")) die("dev");
	const char *n[] = {"null", "urandom", "random", "zero"}; char a[64], b[64];
	for (int i = 0; i < 4; i++) { snprintf(a, 64, "/dev/%s", n[i]); snprintf(b, 64, "%s/%s", t, n[i]); FILE *f = fopen(b, "w"); if (!f) die(b); fclose(f); bindm(a, "", b, MS_NOSUID | MS_NOEXEC); }
	if (mount(t, "/dev", 0, MS_BIND | MS_REC, 0) || umount2(t, MNT_DETACH)) die("dev over");
	ro("/proc"); ro("/sys"); ro("/data/models"); ro("/data/kernel-backup"); ro("/data/ai"); ro("/data/devroom");
	if (!access("/run/wifi", F_OK) && mount("tmpfs", "/run/wifi", "tmpfs", MS_RDONLY, "size=4k")) die("wifi");
	mkdir("/data/private", 0700); // saved Wi-Fi password and startup switches: always hidden, also when made later
	if (mount("tmpfs", "/data/private", "tmpfs", MS_RDONLY, "size=4k,mode=700")) die("private");
	ro("/data/gpu"); ro("/data/wifi");
	struct rlimit fs = {200ul << 20, 200ul << 20}, core = {0, 0};
	if (setrlimit(RLIMIT_FSIZE, &fs) || setrlimit(RLIMIT_CORE, &core) || chdir("/data/qwen-work")) die("limits");
	for (int i = 4; i < 64; i++) prctl(PR_CAPBSET_DROP, i, 0, 0, 0); // keeps 0-3: file ownership and permissions only
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) die("nnp");
	for (int i = 3; i < 256; i++) close(i);
	char *env[] = {"PATH=/bin:/usr/bin", "HOME=/data/qwen-work", "TMPDIR=/tmp", "LANG=C.UTF-8", 0};
	execve(v[0], v, env); die(v[0]);
}
int main(int c, char **v) {
	if (c < 5) { fprintf(stderr, "usage: jail ROOT WORK MODELS program args...\n"); return 2; }
	const char *root = v[1]; char p[512];
	if (unshare(CLONE_NEWNS | CLONE_NEWIPC | CLONE_NEWUTS)) die("unshare");
	if (mount(0, "/", 0, MS_REC | MS_PRIVATE, 0)) die("private");
	if (!strcmp(root, "open")) open_mode(v + 4);
	bindm(v[2], root, "/work", MS_NOSUID | MS_NODEV | MS_NOATIME);
	bindm(v[3], root, "/models", MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_RDONLY | MS_NOATIME);
	snprintf(p, sizeof p, "%s/tmp", root);
	if (mount("tmpfs", p, "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, "size=64m,mode=1777")) die("tmp");
	bindm("/dev/null", root, "/dev/null", MS_NOSUID | MS_NOEXEC);
	bindm("/dev/urandom", root, "/dev/urandom", MS_NOSUID | MS_NOEXEC);
	struct rlimit fs = {200ul << 20, 200ul << 20}, core = {0, 0}, np = {256, 256};
	if (setrlimit(RLIMIT_FSIZE, &fs) || setrlimit(RLIMIT_CORE, &core) || setrlimit(RLIMIT_NPROC, &np)) die("rlimit");
	if (chroot(root) || chdir("/work")) die("chroot");
	for (int i = 0; i < 64; i++) prctl(PR_CAPBSET_DROP, i, 0, 0, 0);
	if (setgroups(0, 0) || setresgid(ID, ID, ID) || setresuid(ID, ID, ID)) die("drop user");
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) die("nnp");
	if (!setuid(0)) { fprintf(stderr, "jail: still root, stopping\n"); return 1; }
	for (int i = 3; i < 256; i++) close(i);
	char *env[] = {"PATH=/bin", "HOME=/work", "TMPDIR=/tmp", "LANG=C.UTF-8", 0};
	execve(v[4], v + 4, env); die(v[4]);
}
