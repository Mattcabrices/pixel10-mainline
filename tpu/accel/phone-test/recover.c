// SPDX-License-Identifier: GPL-2.0-only
/* One dropped reply: A must time out, idle bystander B must fail, a new C must work. */
#define _GNU_SOURCE
#include "tensor_tpu_drm.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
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
#define T(name,got,want) do{int g=(got);printf("%s: %d (want %d) %s\n",name,g,want,g==(want)?"ok":"BAD");if(g!=(want))bad=1;}while(0)
int main(void){
	struct c a,b,c; int bad=0,r; double t;
	T("open A",up(&a),0);T("open B",up(&b),0); if(bad) return 1;
	T("job A",job(&a),0);T("job B",job(&b),0); if(bad) return 1;
	int f=open("/sys/module/tensor_tpu/parameters/drop_next_vii_reply",O_WRONLY); if(f<0||write(f,"1\n",2)!=2){perror("switch");return 1;} close(f);
	t=now(); T("A, reply dropped",job(&a),-ETIMEDOUT); printf("timed out after %.2f s\n",now()-t);
	t=now(); int again=0; while((r=up(&c))==-EAGAIN&&now()-t<30){again++;usleep(5000);}
	T("open C",r,0); printf("usable again after %.3f s, %d refusals meanwhile\n",now()-t,again);
	T("B, bystander",job(&b),-EIO);T("A again",job(&a),-ETIMEDOUT); if(r) return 1;
	for(int i=0;i<200;i++){r=job(&c);if(r)break;} T("200 jobs on C",r,0);
	close(a.fd);close(b.fd); T("C after A and B closed",job(&c),0); close(c.fd);
	puts(bad?"RECOVERY_FAIL":"RECOVERY_PASS"); return bad;
}
