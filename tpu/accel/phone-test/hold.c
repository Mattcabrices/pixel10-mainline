// SPDX-License-Identifier: GPL-2.0-only
/* hold SECONDS: first use, one empty job, stay open idle, one more job, close. Prints the cost of first use. */
#define _GNU_SOURCE
#include "tensor_tpu_drm.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
struct c { int fd; uint32_t resp, sync; volatile struct drm_tensor_tpu_response *r; };
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec/1e9;}
static int up(struct c *x){
	struct drm_tensor_tpu_create r={.size=4096},d={.size=4096}; struct drm_syncobj_create s={0};
	x->fd=open("/dev/accel/accel0",O_RDWR|O_CLOEXEC); if(x->fd<0) return -errno;
	if(ioctl(x->fd,DRM_IOCTL_TENSOR_TPU_CREATE,&r)||ioctl(x->fd,DRM_IOCTL_TENSOR_TPU_CREATE,&d)) goto e;
	struct drm_tensor_tpu_mmap_offset o={.handle=r.handle}; if(ioctl(x->fd,DRM_IOCTL_TENSOR_TPU_MMAP_OFFSET,&o)) goto e;
	void *p=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_SHARED,x->fd,(off_t)o.offset); if(p==MAP_FAILED) goto e;
	struct drm_tensor_tpu_map_bo m={.size=sizeof m,.handle=d.handle};
	if(ioctl(x->fd,DRM_IOCTL_TENSOR_TPU_MAP_BO,&m)||ioctl(x->fd,DRM_IOCTL_SYNCOBJ_CREATE,&s)) goto e;
	x->resp=r.handle;x->sync=s.handle;x->r=p; return 0;
e:	{int q=-errno;close(x->fd);return q;}
}
static int job(struct c *x){
	struct drm_tensor_tpu_submit_v2 s={.size=sizeof s,.resp_handle=x->resp,.out_syncobj=x->sync};
	return ioctl(x->fd,DRM_IOCTL_TENSOR_TPU_SUBMIT_V2,&s)?-errno:x->r->status;
}
int main(int n,char **v){
	struct c a; double t=now(); int r=up(&a),s=n>1?atoi(v[1]):0; double u=now()-t;
	if(r){printf("HOLD_FAIL open/map %d\n",r);return 1;}
	r=job(&a); printf("first use %.1f ms, first job %d\n",u*1e3,r); fflush(stdout);
	if(!r&&s){sleep(s);r=job(&a);printf("job after %d s idle: %d\n",s,r);}
	t=now(); close(a.fd); printf("%s close %.1f ms\n",r?"HOLD_FAIL":"HOLD_PASS",(now()-t)*1e3); return !!r;
}
