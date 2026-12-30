/* Small Bluetooth test for the phone: bt-test info|up|down|scan. Counts nearby devices; never prints or stores their addresses. */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <poll.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#define UP _IOW('H', 201, int)
#define DOWN _IOW('H', 202, int)
#define INFO _IOR('H', 211, int)
#define INQUIRY _IOR('H', 240, int)
struct sa { unsigned short family, dev, channel; };
struct info { uint16_t id; char name[8]; uint8_t addr[6]; uint32_t flags; uint8_t type, features[8]; uint32_t pkt, policy, mode; uint16_t acl_mtu, acl_pkts, sco_mtu, sco_pkts; uint32_t stat[10]; };
struct inq { uint16_t id, flags; uint8_t lap[3], length, num; };
struct filt { uint32_t type, event[2]; uint16_t opcode; };
static uint8_t seen[512][6]; static int n;
static void add(const uint8_t *a) { for (int i = 0; i < n; i++) if (!memcmp(seen[i], a, 6)) return; if (n < 512) memcpy(seen[n++], a, 6); }
static int info(int s) { struct info d = { 0 }; if (ioctl(s, INFO, &d)) { perror("info"); return 1; } int has = 0; for (int i = 0; i < 6; i++) has |= d.addr[i];
	printf("hci0: %s, address %s, received %u bytes, sent %u bytes, receive errors %u, send errors %u\n", d.flags & 1 ? "UP" : "down", has ? "set" : "not set", d.stat[8], d.stat[9], d.stat[0], d.stat[1]); return 0; }
/* Sends one HCI command and waits for its answer. Returns the status byte, or -1. */
static int cmd(int s, uint16_t op, const void *p, uint8_t len) { uint8_t b[64] = { 1, op & 255, op >> 8, len }, r[260]; memcpy(b + 4, p, len); if (write(s, b, 4 + len) < 0) { perror("send"); return -1; }
	struct pollfd f = { s, POLLIN, 0 }; time_t t = time(0); while (time(0) - t < 4) { if (poll(&f, 1, 500) < 1) continue; int k = read(s, r, sizeof r); if (k >= 7 && r[0] == 4 && r[1] == 0x0e && (r[4] | r[5] << 8) == op) return r[6]; } return -1; }
int main(int c, char **v) {
	if (c < 2) return 2;
	int s = socket(31, SOCK_RAW | SOCK_CLOEXEC, 1); if (s < 0) { perror("socket"); return 1; }
	if (!strcmp(v[1], "info")) return info(s);
	if (!strcmp(v[1], "up")) { if (ioctl(s, UP, 0) && errno != EALREADY) { perror("up"); return 1; } return info(s); }
	if (!strcmp(v[1], "down")) { if (ioctl(s, DOWN, 0)) { perror("down"); return 1; } return info(s); }
	if (strcmp(v[1], "scan")) return 2;
	struct { struct inq q; uint8_t r[255 * 14]; } *q = calloc(1, sizeof *q); q->q.flags = 1; q->q.lap[0] = 0x33; q->q.lap[1] = 0x8b; q->q.lap[2] = 0x9e; q->q.length = 5; q->q.num = 255;
	if (ioctl(s, INQUIRY, q)) perror("classic scan"); else { uint8_t *r = (uint8_t *)q + sizeof q->q; for (int i = 0; i < q->q.num; i++) add(r + i * 14); printf("classic scan, 6 s: %d devices\n", n); }
	struct sa a = { 31, 0, 0 }; if (bind(s, (void *)&a, sizeof a)) { perror("bind"); return 1; }
	struct filt f = { 1 << 4, { ~0u, ~0u }, 0 }; if (setsockopt(s, 0, 2, &f, sizeof f)) perror("filter");
	uint8_t par[7] = { 0, 0x60, 0, 0x30, 0, 0, 0 }, on[2] = { 1, 1 }, off[2] = { 0, 0 }; int e1 = cmd(s, 0x200b, par, 7), e2 = cmd(s, 0x200c, on, 2); printf("low energy scan: settings %d, start %d (0 is good)\n", e1, e2);
	if (e2 == 0) { n = 0; int best = -127, ev = 0; uint8_t r[260]; struct pollfd p = { s, POLLIN, 0 }; time_t t = time(0);
		while (time(0) - t < 8) { if (poll(&p, 1, 500) < 1) continue; int k = read(s, r, sizeof r); if (k > 13 && r[0] == 4 && r[1] == 0x3e && r[3] == 2) { ev++; add(r + 7); int8_t rssi = r[k - 1]; if (rssi > best && rssi < 20) best = rssi; } }
		cmd(s, 0x200c, off, 2); printf("low energy scan, 8 s: %d devices, %d messages, strongest %d dBm\n", n, ev, best); }
	if (e2 == 12) { /* Linux already used the extended commands, so the chip refuses the old ones */
		uint8_t xp[8] = { 0, 0, 1, 0, 0x60, 0, 0x30, 0 }, xon[6] = { 1, 1 }, xoff[6] = { 0 }; e1 = cmd(s, 0x2041, xp, 8); e2 = cmd(s, 0x2042, xon, 6); printf("extended low energy scan: settings %d, start %d\n", e1, e2);
		if (e2 == 0) { n = 0; int best = -127, ev = 0; uint8_t r[260]; struct pollfd p = { s, POLLIN, 0 }; time_t t = time(0);
			while (time(0) - t < 8) { if (poll(&p, 1, 500) < 1) continue; int k = read(s, r, sizeof r); if (k > 18 && r[0] == 4 && r[1] == 0x3e && r[3] == 0x0d) { ev++; add(r + 8); int8_t rssi = r[18]; if (rssi > best && rssi < 20) best = rssi; } }
			cmd(s, 0x2042, xoff, 6); printf("low energy scan, 8 s: %d devices, %d messages, strongest %d dBm\n", n, ev, best); } }
	return info(s); }
