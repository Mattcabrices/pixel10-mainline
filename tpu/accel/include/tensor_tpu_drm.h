/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_TENSOR_TPU_DRM_H_
#define _UAPI_TENSOR_TPU_DRM_H_

#include "drm.h"

struct drm_tensor_tpu_create {
	__u64 size;
	__u32 handle;
	__u32 pad;
};

struct drm_tensor_tpu_mmap_offset {
	__u32 handle;
	__u32 pad;		/* must be 0 */
	__u64 offset;		/* returned mmap offset */
};

#define DRM_TENSOR_TPU_CREATE 0x00
#define DRM_TENSOR_TPU_MMAP_OFFSET 0x02

#define DRM_IOCTL_TENSOR_TPU_CREATE \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_TENSOR_TPU_CREATE, struct drm_tensor_tpu_create)
#define DRM_IOCTL_TENSOR_TPU_MMAP_OFFSET \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_TENSOR_TPU_MMAP_OFFSET, struct drm_tensor_tpu_mmap_offset)

/*
 * Whole native shmem object. Set size to sizeof, clear flags and reserved.
 * A client's first call starts the TPU if it is not running, and waits for it.
 * ENODEV: it could not be started. EIO: it failed, possibly until reboot.
 */
struct drm_tensor_tpu_map_bo {
	__u32 size;
	__u32 flags;
	__u32 handle;
	__u32 reserved;
	__u64 iova;
};

struct drm_tensor_tpu_unmap_bo {
	__u32 size;
	__u32 flags;
	__u64 iova;
};

#define DRM_TENSOR_TPU_MAP_BO 0x04
#define DRM_TENSOR_TPU_UNMAP_BO 0x05
#define DRM_IOCTL_TENSOR_TPU_MAP_BO \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_TENSOR_TPU_MAP_BO, struct drm_tensor_tpu_map_bo)
#define DRM_IOCTL_TENSOR_TPU_UNMAP_BO \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_TENSOR_TPU_UNMAP_BO, struct drm_tensor_tpu_unmap_bo)

/* CPU-only response storage, aligned to 16 bytes. */
struct drm_tensor_tpu_response {
	__u8 payload[48];
	__u16 code;
	__u8 type;
	__u8 pad;
	__s32 status;
	__u64 reserved;
};

/*
 * Synchronous single-job submit. Zero size and handle select a NULL command.
 * All client mappings belong to the device during submission. Userspace must
 * serialize CPU access to those buffers, including through shared mappings.
 * On an uncertain completion, the buffers remain quarantined until reboot.
 */
struct drm_tensor_tpu_submit_v2 {
	__u32 size;
	__u32 flags;
	__u32 cmd_handle;
	__u32 cmd_size;
	__u32 resp_handle;
	__u32 out_syncobj;
	__u64 cmd_offset;
	__u64 resp_offset;
};

#define DRM_TENSOR_TPU_SUBMIT_V2 0x07
#define DRM_IOCTL_TENSOR_TPU_SUBMIT_V2 \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_TENSOR_TPU_SUBMIT_V2, struct drm_tensor_tpu_submit_v2)

#endif
