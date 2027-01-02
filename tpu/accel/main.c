// SPDX-License-Identifier: GPL-2.0-only
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#include <kunit/visibility.h>

#include <drm/drm_accel.h>
#include <drm/drm_drv.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_syncobj.h>
#include <drm/tensor_tpu_drm.h>

#include "tensor_tpu_internal.h"

static_assert(sizeof(struct drm_tensor_tpu_map_bo) == 24);
static_assert(sizeof(struct drm_tensor_tpu_unmap_bo) == 16);

VISIBLE_IF_KUNIT int tensor_ioctl_map(struct drm_device *drm, void *data,
				      struct drm_file *file)
{
	struct drm_tensor_tpu_map_bo *args = data;
	struct tensor_ctx *ctx = file->driver_priv;
	struct drm_gem_object *obj;
	int idx, ret;

	if (args->size != sizeof(*args) || args->flags || args->reserved ||
	    !args->handle || args->iova)
		return -EINVAL;
	if (!drm_dev_enter(drm, &idx))
		return -ENODEV;

	obj = drm_gem_object_lookup(file, args->handle);
	if (!obj) {
		ret = -ENOENT;
		goto exit;
	}
	if (drm_gem_is_imported(obj)) {
		ret = -EOPNOTSUPP;
		goto put;
	}
	ret = tensor_ctx_activate(ctx);
	if (!ret) {
		mutex_lock(&ctx->lock);
		ret = tensor_map_bo(ctx, to_drm_gem_shmem_obj(obj), &args->iova);
		mutex_unlock(&ctx->lock);
	}
put:
	drm_gem_object_put(obj);
exit:
	drm_dev_exit(idx);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_ioctl_map);

VISIBLE_IF_KUNIT int tensor_ioctl_unmap(struct drm_device *drm, void *data,
					struct drm_file *file)
{
	struct drm_tensor_tpu_unmap_bo *args = data;
	struct tensor_ctx *ctx = file->driver_priv;
	int idx, ret;

	if (args->size != sizeof(*args) || args->flags)
		return -EINVAL;
	if (!drm_dev_enter(drm, &idx))
		return -ENODEV;
	mutex_lock(&ctx->lock);
	ret = tensor_unmap_bo(ctx, args->iova);
	mutex_unlock(&ctx->lock);
	drm_dev_exit(idx);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_ioctl_unmap);

static int tensor_create(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_tensor_tpu_create *args = data;

	if (!args->size || args->size > SIZE_MAX - (PAGE_SIZE - 1) ||
	    args->pad || args->handle)
		return -EINVAL;

	return drm_gem_shmem_create_with_handle(file, drm, PAGE_ALIGN(args->size),
						&args->handle);
}

static const struct drm_ioctl_desc tensor_ioctls[] = {
	DRM_IOCTL_DEF_DRV(TENSOR_TPU_MAP_BO, tensor_ioctl_map, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(TENSOR_TPU_UNMAP_BO, tensor_ioctl_unmap, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(TENSOR_TPU_CREATE, tensor_create, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(TENSOR_TPU_SUBMIT_V2, tensor_ioctl_submit_v2, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(TENSOR_TPU_MMAP_OFFSET, tensor_ioctl_mmap_offset, DRM_RENDER_ALLOW),
};

DEFINE_DRM_ACCEL_FOPS(tensor_fops);

static int tensor_open(struct drm_device *drm, struct drm_file *file)
{
	struct tensor_tpu *tpu = container_of(drm, struct tensor_tpu, drm);
	struct tensor_ctx *ctx;

	ctx = tensor_ctx_create(tpu);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	file->driver_priv = ctx;
	return 0;
}

static void tensor_postclose(struct drm_device *drm, struct drm_file *file)
{
	struct tensor_ctx *ctx = file->driver_priv;

	file->driver_priv = NULL;
	tensor_ctx_close(ctx);
}

static const struct drm_driver tensor_driver = {
	.driver_features = DRIVER_COMPUTE_ACCEL | DRIVER_GEM | DRIVER_SYNCOBJ,
	DRM_GEM_SHMEM_DRIVER_OPS,
	.open = tensor_open,
	.postclose = tensor_postclose,
	.ioctls = tensor_ioctls,
	.num_ioctls = ARRAY_SIZE(tensor_ioctls),
	.fops = &tensor_fops,
	.name = "tensor-tpu",
	.desc = "Google Tensor TPU",
	.major = 1,
};

static int tensor_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct tensor_tpu *tpu;
	int ret;

	tpu = devm_drm_dev_alloc(dev, &tensor_driver, struct tensor_tpu, drm);
	if (IS_ERR(tpu))
		return PTR_ERR(tpu);

	tpu->dev = dev;
	tensor_tpu_ctx_init(tpu);
	platform_set_drvdata(pdev, tpu);
	ret = tensor_tpu_hw_init(tpu);
	if (tensor_tpu_quarantined(tpu))
		return 0; /* Keep the domain attached without exposing a DRM node. */
	if (ret)
		return dev_err_probe(dev, ret, "TPU initialization failed\n");

	ret = drm_dev_register(&tpu->drm, 0);
	if (ret) {
		tensor_tpu_hw_fini(tpu);
		return tensor_tpu_quarantined(tpu) ? 0 : ret;
	}

	return 0;
}

static void tensor_remove(struct platform_device *pdev)
{
	struct tensor_tpu *tpu = platform_get_drvdata(pdev);

	drm_dev_unplug(&tpu->drm);
	tensor_ctx_fini_all(tpu);
	tensor_tpu_hw_fini(tpu);
}

static const struct of_device_id tensor_of_match[] = {
	{ .compatible = "google,edgetpu-laguna" },
	{}
};
MODULE_DEVICE_TABLE(of, tensor_of_match);

static struct platform_driver tensor_platform_driver = {
	.probe = tensor_probe,
	.remove = tensor_remove,
	.driver = {
		.name = "tensor-tpu",
		.suppress_bind_attrs = true,
		.of_match_table = tensor_of_match,
	},
};
module_platform_driver(tensor_platform_driver);

MODULE_DESCRIPTION("Google Tensor G5 TPU accelerator");
MODULE_LICENSE("GPL");
