// SPDX-License-Identifier: GPL-2.0-only
/*
 * Synchronous VII submission.
 * The submitter owns the job until the IRQ, shutdown, or timeout retires it.
 */
#include <kunit/visibility.h>

#include <drm/drm_drv.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_syncobj.h>
#include <drm/tensor_tpu_drm.h>

#include <linux/dma-fence.h>
#include <linux/dma-resv.h>
#include <linux/slab.h>

#include "tensor_tpu_internal.h"

struct tensor_fence {
	struct dma_fence base;
	spinlock_t lock; /* fence lock, see dma_fence_init() */
};

static const char *tensor_fence_name(struct dma_fence *fence)
{
	return "tensor-tpu";
}

static const struct dma_fence_ops tensor_fence_ops = {
	.get_driver_name = tensor_fence_name,
	.get_timeline_name = tensor_fence_name,
};

struct dma_fence *tensor_fence_create(struct tensor_ctx *ctx)
{
	struct tensor_fence *fence = kzalloc_obj(*fence);

	if (!fence)
		return NULL;
	lockdep_assert_held(&ctx->lock);
	spin_lock_init(&fence->lock);
	dma_fence_init(&fence->base, &tensor_fence_ops, &fence->lock,
		       ctx->fence_context, ++ctx->fence_seqno);
	return &fence->base;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_fence_create);

/*
 * Wait for a published job and return with ctx->lock held. Only the firmware's
 * reply proves that it no longer uses the client's buffers, and a published
 * command cannot be taken back. So a signal must not end the wait: that would
 * turn one interrupted process into a lost TPU. The timeout bounds the wait.
 */
int tensor_vii_wait(struct tensor_ctx *ctx, struct tensor_job *job, long timeout)
	__acquires(&ctx->lock)
{
	struct tensor_tpu_hw *hw = ctx->tpu->hw;
	struct tensor_tpu_mbox *mb = &hw->vii;
	u32 pasid = ctx->pasid;
	unsigned long flags;
	int ret = 0;

	wait_for_completion_timeout(&job->done, timeout);
	spin_lock_irqsave(&mb->lock, flags);
	if (mb->pending[pasid] == job) {
		mb->pending[pasid] = NULL;
		if (mb->protocol_error)
			ret = -EPROTO;
		else if (!mb->enabled)
			ret = -ESHUTDOWN;
		else
			ret = -ETIMEDOUT;
	} else if (job->error) {
		ret = job->error;
	} else if (job->response.type || mb->protocol_error) {
		ret = -EPROTO;
	}
	spin_unlock_irqrestore(&mb->lock, flags);

	mutex_lock(&ctx->lock);
	ctx->job_inflight = false;
	mutex_lock(&hw->lock);
	if (ret == -ETIMEDOUT && !READ_ONCE(ctx->reset_error))
		tensor_recover_locked(ctx);
	else if (ret && !READ_ONCE(ctx->reset_error))
		tensor_tpu_mark_dead_locked(ctx->tpu, "Uncertain VII completion");
	if (READ_ONCE(ctx->reset_error))
		ret = READ_ONCE(ctx->reset_error);
	else if (hw->dead || ctx->quarantined)
		ret = ret ? ret : -EIO;
	if (ret && !hw->recovering && hw->dead)
		tensor_ctx_quarantine_locked(ctx);
	mutex_unlock(&hw->lock);
	complete_all(&ctx->idle);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_vii_wait);

int tensor_ioctl_mmap_offset(struct drm_device *drm, void *data,
			     struct drm_file *file)
{
	struct drm_tensor_tpu_mmap_offset *args = data;
	struct drm_gem_object *obj;
	int ret;

	if (args->pad)
		return -EINVAL;
	obj = drm_gem_object_lookup(file, args->handle);
	if (!obj)
		return -ENOENT;
	ret = drm_gem_create_mmap_offset(obj);
	if (!ret)
		args->offset = drm_vma_node_offset_addr(&obj->vma_node);
	drm_gem_object_put(obj);
	return ret;
}

static_assert(sizeof(struct drm_tensor_tpu_submit_v2) == 40);
static_assert(offsetof(struct drm_tensor_tpu_submit_v2, cmd_offset) == 24);
static_assert(offsetof(struct drm_tensor_tpu_submit_v2, resp_offset) == 32);
static_assert(sizeof(struct drm_tensor_tpu_response) == 64);
static_assert(offsetof(struct drm_tensor_tpu_response, code) == 48);
static_assert(offsetof(struct drm_tensor_tpu_response, status) == 52);

#define TENSOR_VII_MAX_CMD_SIZE		4096U
#define TENSOR_VII_TIMEOUT_MS		2000U
#define TENSOR_VII_CMD_INLINE		0
#define TENSOR_VII_CMD_LARGE		1
#define TENSOR_VII_CMD_NULL		3

static int tensor_shmem_vmap(struct drm_gem_shmem_object *bo,
			     struct iosys_map *map)
{
	int ret;

	ret = dma_resv_lock_interruptible(bo->base.resv, NULL);
	if (ret)
		return ret;
	ret = drm_gem_shmem_vmap_locked(bo, map);
	dma_resv_unlock(bo->base.resv);
	return ret;
}

static void tensor_shmem_vunmap(struct drm_gem_shmem_object *bo,
				struct iosys_map *map)
{
	dma_resv_lock(bo->base.resv, NULL);
	drm_gem_shmem_vunmap_locked(bo, map);
	dma_resv_unlock(bo->base.resv);
}

static int tensor_get_bo(struct drm_file *file, u32 handle, u64 offset,
			 size_t length, struct drm_gem_shmem_object **bo)
{
	struct drm_gem_object *obj = drm_gem_object_lookup(file, handle);
	int ret = 0;

	if (!obj)
		return -ENOENT;
	if (drm_gem_is_imported(obj))
		ret = -EOPNOTSUPP;
	else if (offset > obj->size || length > obj->size - offset)
		ret = -EINVAL;
	if (ret)
		drm_gem_object_put(obj);
	else
		*bo = to_drm_gem_shmem_obj(obj);
	return ret;
}

VISIBLE_IF_KUNIT int tensor_submit_vii(struct tensor_ctx *ctx,
				       struct drm_gem_shmem_object *cmd_bo,
				       struct drm_gem_shmem_object *resp_bo,
				       const void *bytes, u32 size,
				       struct drm_syncobj *sync,
				       struct iosys_map *output, u64 offset,
				       long timeout)
{
	struct drm_tensor_tpu_response response = {};
	struct tensor_vii_cmd cmd = {};
	struct tensor_job job = {};
	struct tensor_tpu_hw *hw;
	struct tensor_tpu_mbox *mb;
	struct dma_fence *fence;
	void *bounce = NULL;
	dma_addr_t addr;
	int ret;

	mutex_lock(&ctx->lock);
	if (READ_ONCE(ctx->reset_error)) {
		ret = READ_ONCE(ctx->reset_error);
		goto unlock_ctx;
	}
	if (ctx->closing || !ctx->vmbox_active) {
		ret = -ENODEV;
		goto unlock_ctx;
	}
	if (ctx->quarantined) {
		ret = -EIO;
		goto unlock_ctx;
	}
	if (ctx->job_inflight || tensor_bo_mapped(ctx, resp_bo) ||
	    (cmd_bo && tensor_bo_mapped(ctx, cmd_bo))) {
		ret = -EBUSY;
		goto unlock_ctx;
	}

	fence = tensor_fence_create(ctx);
	if (!fence) {
		ret = -ENOMEM;
		goto unlock_ctx;
	}

	hw = ctx->tpu->hw;
	if (!hw) {
		ret = -ENODEV;
		goto put_fence;
	}
	mb = &hw->vii;

	mutex_lock(&hw->lock);
	if (hw->dead || hw->shutdown_uncertain || hw->recovering || hw->removing ||
	    !hw->power_held ||
	    tensor_tpu_smmu_translating(ctx->tpu)) {
		ret = -EIO;
		goto unlock_hw;
	}
	if (!hw->fw_running || !test_bit(ctx->pasid, &hw->enabled_pasids)) {
		ret = -ENODEV;
		goto unlock_hw;
	}

	if (!size) {
		cmd.type = TENSOR_VII_CMD_NULL;
	} else if (size <= sizeof(cmd.payload)) {
		cmd.type = TENSOR_VII_CMD_INLINE;
		memcpy(cmd.payload, bytes, size);
	} else {
		__le32 fields[2];

		ret = tensor_iremap_alloc(hw, size, &bounce, &addr);
		if (ret)
			goto unlock_hw;
		if (!IS_ALIGNED(addr, 16) || addr > U32_MAX - (size - 1)) {
			ret = -EOVERFLOW;
			goto free_bounce;
		}
		memcpy(bounce, bytes, size);
		fields[0] = cpu_to_le32(addr);
		fields[1] = cpu_to_le32(size);
		memcpy(cmd.payload, fields, sizeof(fields));
		cmd.type = TENSOR_VII_CMD_LARGE;
	}

	/* An opaque VII payload can address any BO in this context. */
	ret = tensor_buffers_to_device(ctx);
	if (ret)
		goto free_bounce;
	ret = tensor_vii_publish(mb, ctx->pasid, &cmd, &job);
	if (ret) {
		tensor_buffers_to_cpu(ctx);
		goto free_bounce;
	}

	reinit_completion(&ctx->idle);
	ctx->job_inflight = true;
	ctx->submitted = true;
	tensor_ctx_get(ctx);
	mutex_unlock(&hw->lock);

	drm_syncobj_replace_fence(sync, fence);
	mutex_unlock(&ctx->lock);

	ret = tensor_vii_wait(ctx, &job, timeout);
	if (!ret) {
		/* A matched response returns ownership before the fence signals. */
		tensor_buffers_to_cpu(ctx);
		if (bounce)
			tensor_iremap_free(hw, bounce, size);
	} else if (bounce) {
		/* Recovery reclaims this only after GSA proof and taking ctx->lock. */
		ctx->retained_cmd_vaddr = bounce;
		ctx->retained_cmd_size = size;
	}
	mutex_unlock(&ctx->lock);
	tensor_ctx_put(ctx);

	if (!ret) {
		memcpy(response.payload, job.response.payload, sizeof(response.payload));
		response.code = le16_to_cpu(job.response.code);
		response.type = job.response.type;
		if (response.code)
			ret = -EIO;
	}
	response.status = ret;
	iosys_map_memcpy_to(output, offset, &response, sizeof(response));
	if (ret)
		dma_fence_set_error(fence, ret);
	dma_fence_signal(fence);
	dma_fence_put(fence);
	return ret;

free_bounce:
	if (bounce)
		tensor_iremap_free(hw, bounce, size);
unlock_hw:
	mutex_unlock(&hw->lock);
put_fence:
	dma_fence_put(fence);
unlock_ctx:
	mutex_unlock(&ctx->lock);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_submit_vii);

int tensor_ioctl_submit_v2(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_tensor_tpu_submit_v2 *args = data;
	struct tensor_ctx *ctx = file->driver_priv;
	struct drm_gem_shmem_object *cmd = NULL, *resp;
	struct iosys_map input, output;
	struct drm_syncobj *sync;
	void *bytes = NULL;
	int idx, ret;

	if (args->size != sizeof(*args) || args->flags || !args->resp_handle ||
	    !args->out_syncobj || !IS_ALIGNED(args->resp_offset, 16) ||
	    !args->cmd_size != !args->cmd_handle ||
	    (!args->cmd_size && args->cmd_offset))
		return -EINVAL;
	if (args->cmd_size > TENSOR_VII_MAX_CMD_SIZE)
		return -E2BIG;
	if (!drm_dev_enter(drm, &idx))
		return -ENODEV;

	sync = drm_syncobj_find(file, args->out_syncobj);
	if (!sync) {
		ret = -ENOENT;
		goto exit;
	}
	ret = tensor_get_bo(file, args->resp_handle, args->resp_offset,
			    sizeof(struct drm_tensor_tpu_response), &resp);
	if (ret)
		goto put_sync;

	if (args->cmd_size) {
		ret = tensor_get_bo(file, args->cmd_handle, args->cmd_offset,
				    args->cmd_size, &cmd);
		if (ret)
			goto put_resp;
		if (cmd == resp) {
			ret = -EINVAL;
			goto put_cmd;
		}
		bytes = kmalloc(args->cmd_size, GFP_KERNEL);
		if (!bytes) {
			ret = -ENOMEM;
			goto put_cmd;
		}
		ret = tensor_shmem_vmap(cmd, &input);
		if (ret)
			goto put_cmd;
		iosys_map_memcpy_from(bytes, &input, args->cmd_offset, args->cmd_size);
		tensor_shmem_vunmap(cmd, &input);
	}

	ret = tensor_shmem_vmap(resp, &output);
	if (!ret) {
		ret = tensor_submit_vii(ctx, cmd, resp, bytes, args->cmd_size,
					sync, &output, args->resp_offset,
					msecs_to_jiffies(TENSOR_VII_TIMEOUT_MS));
		tensor_shmem_vunmap(resp, &output);
	}
put_cmd:
	kfree(bytes);
	if (cmd)
		drm_gem_object_put(&cmd->base);
put_resp:
	drm_gem_object_put(&resp->base);
put_sync:
	drm_syncobj_put(sync);
exit:
	drm_dev_exit(idx);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_ioctl_submit_v2);
