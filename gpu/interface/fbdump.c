// SPDX-License-Identifier: MIT
/* Saves the picture the display is showing now, read only. usage: fbdump OUT.ppm   (root) */
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#define DIE(s) do { fprintf(stderr, "fbdump: %s: %s\n", s, strerror(errno)); return 1; } while (0)
int main(int argc, char **argv)
{
	uint32_t crtcs[8];
	struct drm_mode_card_res r = { .crtc_id_ptr = (uintptr_t)crtcs, .count_crtcs = 8 };
	struct drm_mode_crtc c = { 0 };
	int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);

	if (argc != 2 || fd < 0 || ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &r))
		DIE("card0");
	for (unsigned i = 0; i < r.count_crtcs && i < 8 && !c.fb_id; i++) {
		c.crtc_id = crtcs[i];
		if (ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &c))
			DIE("crtc");
	}
	struct drm_mode_fb_cmd2 f = { .fb_id = c.fb_id };
	if (!c.fb_id || ioctl(fd, DRM_IOCTL_MODE_GETFB2, &f) || !f.handles[0])
		DIE("no picture");
	struct drm_mode_map_dumb m = { .handle = f.handles[0] };
	if (ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &m))
		DIE("map");
	size_t n = (size_t)f.pitches[0] * f.height;
	uint8_t *p = mmap(0, n + f.offsets[0], PROT_READ, MAP_SHARED, fd, m.offset), *row = malloc(f.pitches[0]), *o = malloc(f.width * 3);
	FILE *out = fopen(argv[1], "wb");
	if (p == MAP_FAILED || !row || !o || !out)
		DIE("memory");
	fprintf(out, "P6\n%u %u\n255\n", f.width, f.height);
	for (uint32_t y = 0; y < f.height; y++) {
		memcpy(row, p + f.offsets[0] + (size_t)y * f.pitches[0], f.width * 4);
		for (uint32_t x = 0; x < f.width; x++) {
			o[3 * x] = row[4 * x + 2];
			o[3 * x + 1] = row[4 * x + 1];
			o[3 * x + 2] = row[4 * x];
		}
		fwrite(o, 3, f.width, out);
	}
	if (fclose(out))
		DIE("write");
	printf("fbdump: %ux%u format %.4s\n", f.width, f.height, (char *)&f.pixel_format);
	return 0;
}
