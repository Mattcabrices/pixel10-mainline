// SPDX-License-Identifier: MIT
/*
 * PC rehearsal only. Logs every PowerVR request, and refuses memory unmaps
 * with EIO, as the first-load kernel driver does after START.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include "pvr_drm.h"

int ioctl(int fd, unsigned long req, ...)
{
	static int (*next)(int, unsigned long, ...);
	static const char *const names[] = { "DEV_QUERY", "CREATE_BO", "GET_BO_MMAP_OFFSET",
		"CREATE_VM_CONTEXT", "DESTROY_VM_CONTEXT", "VM_MAP", "VM_UNMAP", "CREATE_CONTEXT",
		"DESTROY_CONTEXT", "CREATE_FREE_LIST", "DESTROY_FREE_LIST", "CREATE_HWRT_DATASET",
		"DESTROY_HWRT_DATASET", "SUBMIT_JOBS" };
	unsigned int nr = _IOC_NR(req) - 0x40;
	va_list ap;
	void *arg;
	int ret;

	va_start(ap, req);
	arg = va_arg(ap, void *);
	va_end(ap);
	if (!next)
		next = dlsym(RTLD_NEXT, "ioctl");
	if (_IOC_TYPE(req) != 'd' || nr >= sizeof(names) / sizeof(*names))
		return next(fd, req, arg);
	if (nr == 6 && getenv("REFUSE_UNMAP")) {
		fprintf(stderr, "ioctl VM_UNMAP refused\n");
		errno = EIO;
		return -1;
	}
	ret = next(fd, req, arg);
	fprintf(stderr, "ioctl %s = %d\n", names[nr], ret);
	return ret;
}
