/* keywait up|down SECONDS: 0 if that volume button is held or pressed in time, 1 if not, 2 if there is no such button */
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#define HAS(b, n) (b[(n) / 8] >> ((n) % 8) & 1)
int main(int n, char **v)
{
	int want = n == 3 && !strcmp(v[1], "up") ? KEY_VOLUMEUP : KEY_VOLUMEDOWN, fd = -1; struct timespec a, t; long left;
	if (n != 3) return 2;
	for (int i = 0; i < 32; i++) {
		unsigned char k[KEY_MAX / 8 + 1] = { 0 }; char p[40];
		snprintf(p, sizeof p, "/dev/input/event%d", i);
		if ((fd = open(p, O_RDONLY | O_NONBLOCK)) < 0) continue;
		if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof k), k) >= 0 && HAS(k, KEY_VOLUMEUP) && HAS(k, KEY_VOLUMEDOWN)) {
			memset(k, 0, sizeof k);
			if (ioctl(fd, EVIOCGKEY(sizeof k), k) >= 0 && HAS(k, want)) return 0;
			break;
		}
		close(fd); fd = -1;
	}
	if (fd < 0) { sleep(atoi(v[2])); return 2; }
	clock_gettime(CLOCK_MONOTONIC, &a);
	for (;;) {
		struct pollfd p = { fd, POLLIN, 0 }; struct input_event e;
		clock_gettime(CLOCK_MONOTONIC, &t);
		left = atoi(v[2]) * 1000L - ((t.tv_sec - a.tv_sec) * 1000L + (t.tv_nsec - a.tv_nsec) / 1000000);
		if (left <= 0) return 1;
		if (poll(&p, 1, (int)left) > 0 && p.revents & ~POLLIN) return 2;
		while (read(fd, &e, sizeof e) == sizeof e) if (e.type == EV_KEY && e.code == want && e.value == 1) return 0;
	}
}
