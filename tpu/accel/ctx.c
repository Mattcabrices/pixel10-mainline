// SPDX-License-Identifier: GPL-2.0-only
/*
 * Per-file client context lifecycle, VCID allocation, and per-client
 * PASID IOMMU domain management for the Google Tensor G5 (Laguna) TPU driver.
 *
 * Lock order: ctx->lock -> runtime PM -> hw->lock -> tpu->ctx_lock.
 * The runtime suspend callback takes hw->lock, so tensor_tpu_pm_get() must
 * not be called with it held.
 * tpu->ctx_lock is a leaf lock protecting only ctx_list, vcid/pasid bitmaps,
 * and unplugging.
 */

#include <linux/bitmap.h>
#include <linux/dma-fence.h>
#include <linux/err.h>
#include <linux/iommu.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/slab.h>

#include <kunit/static_stub.h>
#include <kunit/visibility.h>

#include "tensor_tpu.h"
#include "tensor_tpu_internal.h"

/*
 * Wrappers around the mainline IOMMU PASID API. In KUnit builds tests can
 * redirect them to a mock IOMMU; otherwise they invoke the real IOMMU core.
 */
VISIBLE_IF_KUNIT struct iommu_domain *
tensor_iommu_domain_alloc(struct device *dev)
{
	KUNIT_STATIC_STUB_REDIRECT(tensor_iommu_domain_alloc, dev);
	return iommu_paging_domain_alloc(dev);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_iommu_domain_alloc);

VISIBLE_IF_KUNIT void tensor_iommu_domain_free(struct iommu_domain *domain)
{
	KUNIT_STATIC_STUB_REDIRECT(tensor_iommu_domain_free, domain);
	iommu_domain_free(domain);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_iommu_domain_free);

VISIBLE_IF_KUNIT int tensor_iommu_attach_pasid(struct iommu_domain *domain,
					       struct device *dev,
					       ioasid_t pasid,
					       struct iommu_attach_handle *handle)
{
	KUNIT_STATIC_STUB_REDIRECT(tensor_iommu_attach_pasid, domain, dev,
				   pasid, handle);
	return iommu_attach_device_pasid(domain, dev, pasid, handle);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_iommu_attach_pasid);

VISIBLE_IF_KUNIT void tensor_iommu_detach_pasid(struct iommu_domain *domain,
						struct device *dev,
						ioasid_t pasid)
{
	KUNIT_STATIC_STUB_REDIRECT(tensor_iommu_detach_pasid, domain, dev,
				   pasid);
	iommu_detach_device_pasid(domain, dev, pasid);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_iommu_detach_pasid);

int tensor_iommu_map(struct iommu_domain *domain, unsigned long iova,
		     phys_addr_t paddr, size_t size, int prot, gfp_t gfp)
{
	KUNIT_STATIC_STUB_REDIRECT(tensor_iommu_map, domain, iova, paddr, size,
				   prot, gfp);
	return iommu_map(domain, iova, paddr, size, prot, gfp);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_iommu_map);

size_t tensor_iommu_unmap(struct iommu_domain *domain, unsigned long iova,
			  size_t size)
{
	KUNIT_STATIC_STUB_REDIRECT(tensor_iommu_unmap, domain, iova, size);
	return iommu_unmap(domain, iova, size);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_iommu_unmap);

VISIBLE_IF_KUNIT int tensor_vmbox_alloc_kci(struct tensor_tpu_mbox *mb,
					    void *buf_vaddr,
					    dma_addr_t buf_daddr, u32 pasid,
					    u8 vcid, bool first_open,
					    bool first_party)
{
	KUNIT_STATIC_STUB_REDIRECT(tensor_vmbox_alloc_kci, mb, buf_vaddr,
				   buf_daddr, pasid, vcid, first_open,
				   first_party);
	return tensor_kci_alloc_vmbox(mb, buf_vaddr, buf_daddr, pasid, vcid,
				      first_open, first_party);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_vmbox_alloc_kci);

VISIBLE_IF_KUNIT int tensor_vmbox_release_kci(struct tensor_tpu_mbox *mb,
					      void *buf_vaddr,
					      dma_addr_t buf_daddr, u32 pasid)
{
	KUNIT_STATIC_STUB_REDIRECT(tensor_vmbox_release_kci, mb, buf_vaddr,
				   buf_daddr, pasid);
	return tensor_kci_release_vmbox(mb, buf_vaddr, buf_daddr, pasid);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_vmbox_release_kci);

void tensor_tpu_ctx_init(struct tensor_tpu *tpu)
{
	mutex_init(&tpu->ctx_lock);
	INIT_LIST_HEAD(&tpu->ctx_list);
	bitmap_zero(tpu->vcid_bitmap, TPU_MAX_VCIDS);
	bitmap_zero(tpu->pasid_bitmap, TPU_PASID_MAX + 1);
	/* PASID 0 is permanently reserved for the default firmware domain. */
	__set_bit(0, tpu->pasid_bitmap);
	tpu->unplugging = false;
	tensor_recovery_init(tpu);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_tpu_ctx_init);

static int tensor_pasid_alloc(struct tensor_tpu *tpu, u32 *out_pasid)
{
	unsigned long pasid;

	mutex_lock(&tpu->ctx_lock);
	pasid = find_next_zero_bit(tpu->pasid_bitmap, TPU_PASID_MAX + 1,
				   TPU_PASID_MIN);
	if (pasid < TPU_PASID_MIN || pasid > TPU_PASID_MAX) {
		mutex_unlock(&tpu->ctx_lock);
		return -ENOSPC;
	}
	__set_bit(pasid, tpu->pasid_bitmap);
	mutex_unlock(&tpu->ctx_lock);

	*out_pasid = (u32)pasid;
	return 0;
}

static void tensor_pasid_free(struct tensor_tpu *tpu, u32 pasid)
{
	if (pasid < TPU_PASID_MIN || pasid > TPU_PASID_MAX)
		return;
	mutex_lock(&tpu->ctx_lock);
	__clear_bit(pasid, tpu->pasid_bitmap);
	mutex_unlock(&tpu->ctx_lock);
}

static int tensor_unmap_shared_range(struct iommu_domain *domain,
				     const struct tensor_shared_map *maps,
				     u32 count)
{
	while (count--)
		if (tensor_iommu_unmap(domain, maps[count].daddr,
				       maps[count].size) != maps[count].size)
			return -EIO;
	return 0;
}

void tensor_ctx_quarantine_locked(struct tensor_ctx *ctx)
{
	lockdep_assert_held(&ctx->lock);

	if (ctx->quarantined)
		return;
	ctx->quarantined = true;
	/*
	 * Pin the context until reboot so neither attach_handle nor its
	 * PASID, IOMMU domain, or VCID is freed while firmware may still
	 * perform DMA against them.
	 */
	tensor_ctx_get(ctx);
}

static void tensor_ctx_detach_domain_hw_locked(struct tensor_ctx *ctx)
{
	struct tensor_tpu *tpu = ctx->tpu;
	struct tensor_tpu_hw *hw = tpu->hw;

	lockdep_assert_held(&ctx->lock);
	lockdep_assert_held(&hw->lock);

	if (!ctx->domain_attached)
		return;

	tensor_iommu_detach_pasid(ctx->domain, tpu->dev, ctx->pasid);
	if (tensor_unmap_all(ctx)) {
		tensor_tpu_mark_dead_locked(tpu, "Incomplete client unmap");
		tensor_ctx_quarantine_locked(ctx);
		return;
	}
	if (tensor_unmap_shared_range(ctx->domain, hw->shared_maps,
				      ctx->num_shared_mapped)) {
		tensor_tpu_mark_dead_locked(tpu, "Incomplete shared unmap");
		tensor_ctx_quarantine_locked(ctx);
		return;
	}
	tensor_iommu_domain_free(ctx->domain);
	tensor_pasid_free(tpu, ctx->pasid);

	ctx->domain = NULL;
	ctx->pasid = 0;
	ctx->num_shared_mapped = 0;
	ctx->domain_attached = false;
	if (hw->active_pasid_ctxs)
		hw->active_pasid_ctxs--;
}

static void tensor_ctx_teardown_domain_locked(struct tensor_ctx *ctx)
{
	struct tensor_tpu *tpu = ctx->tpu;
	struct tensor_tpu_hw *hw = tpu->hw;
	bool put_power = false;
	int ret;

	lockdep_assert_held(&ctx->lock);

	/*
	 * Check quarantine before dereferencing hw: after a quarantined
	 * unbind, devres may already have freed hw before postclose() runs.
	 */
	if (ctx->quarantined || (!ctx->domain_attached && !ctx->vmbox_active))
		return;
	if (!hw) {
		tensor_ctx_quarantine_locked(ctx);
		return;
	}

	mutex_lock(&hw->lock);
	if (hw->recovering) {
		/* Recovery owns a reference and will detach or quarantine us. */
		mutex_unlock(&hw->lock);
		return;
	}
	if (hw->dead || hw->shutdown_uncertain) {
		tensor_ctx_quarantine_locked(ctx);
		mutex_unlock(&hw->lock);
		return;
	}
	if (ctx->job_inflight) {
		tensor_tpu_mark_dead_locked(tpu, "Context closed during active VII job");
		tensor_ctx_quarantine_locked(ctx);
		mutex_unlock(&hw->lock);
		return;
	}

	if (ctx->vmbox_active) {
		if (!hw->power_held || tensor_tpu_smmu_translating(tpu)) {
			tensor_tpu_mark_dead_locked(tpu, "Unsafe SMMU at VMBOX release");
			tensor_ctx_quarantine_locked(ctx);
			mutex_unlock(&hw->lock);
			return;
		}
		if (!hw->kci_bounce_vaddr) {
			tensor_tpu_mark_dead_locked(tpu,
						    "KCI bounce missing during RELEASE_VMBOX");
			tensor_ctx_quarantine_locked(ctx);
			mutex_unlock(&hw->lock);
			return;
		}
		ret = tensor_vmbox_release_kci(&hw->kci, hw->kci_bounce_vaddr,
					       hw->kci_bounce_daddr, ctx->pasid);
		if (ret) {
			/*
			 * Firmware did not confirm VMBOX release; keep PASID,
			 * mappings, and power quarantined until reboot.
			 */
			tensor_tpu_mark_dead_locked(tpu,
						    "KCI RELEASE_VMBOX failed");
			tensor_ctx_quarantine_locked(ctx);
			mutex_unlock(&hw->lock);
			return;
		}
		__clear_bit(ctx->pasid, &hw->enabled_pasids);
		ctx->vmbox_active = false;
		put_power = true;
		/* The shared response ring belongs to the IRQ consumer. */
	}

	tensor_ctx_detach_domain_hw_locked(ctx);
	mutex_unlock(&hw->lock);
	if (put_power)
		tensor_tpu_pm_put(tpu);
}

/*
 * Called only after GSA confirmed INACTIVE, before shared mappings change.
 * The firmware state this context held is gone, so give its PM reference back.
 */
void tensor_ctx_reset_locked(struct tensor_ctx *ctx)
{
	lockdep_assert_held(&ctx->lock);
	lockdep_assert_held(&ctx->tpu->hw->lock);

	if (ctx->vmbox_active) {
		ctx->vmbox_active = false;
		tensor_tpu_pm_put(ctx->tpu);
	}
	if (ctx->retained_cmd_vaddr) {
		tensor_iremap_free(ctx->tpu->hw, ctx->retained_cmd_vaddr,
				   ctx->retained_cmd_size);
		ctx->retained_cmd_vaddr = NULL;
		ctx->retained_cmd_size = 0;
	}
	tensor_buffers_to_cpu(ctx);
	tensor_ctx_detach_domain_hw_locked(ctx);
}

static int tensor_ctx_attach_domain_hw_locked(struct tensor_ctx *ctx)
{
	struct tensor_tpu *tpu = ctx->tpu;
	struct tensor_tpu_hw *hw = tpu->hw;
	struct iommu_domain *domain;
	u32 pasid = 0, mapped = 0;
	int ret;

	lockdep_assert_held(&ctx->lock);
	lockdep_assert_held(&hw->lock);

	if (ctx->domain_attached)
		return 0;
	if (hw->dead || hw->shutdown_uncertain || hw->recovering || hw->removing)
		return -EIO;
	if (!hw->fw_running)
		return -ENODEV;
	if (!hw->power_held)
		return -EIO;
	if (hw->num_shared_maps > TPU_IMG_CFG_MAX_IOMMU_MAPS)
		return -EINVAL;
	ret = tensor_tpu_smmu_translating(tpu);
	if (ret)
		return ret;

	ret = tensor_pasid_alloc(tpu, &pasid);
	if (ret)
		return ret;

	domain = tensor_iommu_domain_alloc(tpu->dev);
	if (IS_ERR_OR_NULL(domain)) {
		ret = IS_ERR(domain) ? PTR_ERR(domain) : -ENOMEM;
		goto err_free_pasid;
	}

	for (mapped = 0; mapped < hw->num_shared_maps; mapped++) {
		const struct tensor_shared_map *m = &hw->shared_maps[mapped];
		int prot = IOMMU_READ | IOMMU_WRITE | (m->mmio ? IOMMU_MMIO : 0);

		ret = tensor_iommu_map(domain, m->daddr, m->paddr, m->size,
				       prot, GFP_KERNEL);
		if (ret)
			goto err_unmap_shared;
	}

	memset(&ctx->attach_handle, 0, sizeof(ctx->attach_handle));
	ret = tensor_iommu_attach_pasid(domain, tpu->dev, pasid,
					&ctx->attach_handle);
	if (ret)
		goto err_unmap_shared;

	ret = tensor_tpu_smmu_translating(tpu);
	if (ret)
		goto err_detach;

	ctx->pasid = pasid;
	ctx->domain = domain;
	ctx->num_shared_mapped = mapped;
	ctx->domain_attached = true;
	hw->active_pasid_ctxs++;
	return 0;

err_detach:
	tensor_iommu_detach_pasid(domain, tpu->dev, pasid);
err_unmap_shared:
	tensor_unmap_shared_range(domain, hw->shared_maps, mapped);
	tensor_iommu_domain_free(domain);
err_free_pasid:
	tensor_pasid_free(tpu, pasid);
	return ret;
}

int tensor_ctx_ensure_domain(struct tensor_ctx *ctx)
{
	struct tensor_tpu *tpu;
	struct tensor_tpu_hw *hw;
	int ret;

	if (!ctx)
		return -EINVAL;
	tpu = ctx->tpu;
	hw = tpu->hw;

	mutex_lock(&ctx->lock);
	if (READ_ONCE(ctx->reset_error)) {
		ret = READ_ONCE(ctx->reset_error);
		goto out_ctx;
	}
	if (ctx->closing) {
		ret = -ENODEV;
		goto out_ctx;
	}
	if (ctx->quarantined) {
		ret = -EIO;
		goto out_ctx;
	}
	if (ctx->domain_attached) {
		ret = 0;
		goto out_ctx;
	}
	if (!hw) {
		ret = -ENODEV;
		goto out_ctx;
	}

	mutex_lock(&hw->lock);
	ret = tensor_ctx_attach_domain_hw_locked(ctx);
	mutex_unlock(&hw->lock);
out_ctx:
	mutex_unlock(&ctx->lock);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_ctx_ensure_domain);

/*
 * Give the client a VMBOX, starting the TPU if it is not running. Firmware
 * keeps client state from here until the VMBOX is released, and loses it at
 * shutdown, so an active context holds the TPU up even while it is idle.
 */
int tensor_ctx_activate(struct tensor_ctx *ctx)
{
	struct tensor_tpu *tpu;
	struct tensor_tpu_hw *hw;
	bool attached_here = false;
	int ret;

	if (!ctx)
		return -EINVAL;
	tpu = ctx->tpu;
	hw = tpu->hw;

again:
	mutex_lock(&ctx->lock);
	if (READ_ONCE(ctx->reset_error)) {
		ret = READ_ONCE(ctx->reset_error);
		goto out_ctx;
	}
	if (ctx->closing) {
		ret = -ENODEV;
		goto out_ctx;
	}
	if (ctx->quarantined) {
		ret = -EIO;
		goto out_ctx;
	}
	if (ctx->vmbox_active) {
		ret = 0;
		goto out_ctx;
	}
	if (ctx->vcid < 0 || ctx->vcid > U8_MAX) {
		ret = -EINVAL;
		goto out_ctx;
	}
	if (!hw) {
		ret = -ENODEV;
		goto out_ctx;
	}

	ret = tensor_tpu_pm_get(tpu);
	if (ret)
		goto out_ctx;

	mutex_lock(&hw->lock);
	if (hw->recovering) {
		ret = -EAGAIN;
		goto out_hw;
	}
	if (!ctx->domain_attached) {
		ret = tensor_ctx_attach_domain_hw_locked(ctx);
		if (ret)
			goto out_hw;
		attached_here = true;
	} else {
		if (hw->dead || hw->shutdown_uncertain || hw->recovering || hw->removing) {
			ret = -EIO;
			goto out_hw;
		}
		if (!hw->fw_running) {
			ret = -ENODEV;
			goto out_hw;
		}
		if (!hw->power_held) {
			ret = -EIO;
			goto out_hw;
		}
		ret = tensor_tpu_smmu_translating(tpu);
		if (ret)
			goto out_hw;
	}

	if (!hw->kci_bounce_vaddr) {
		ret = -ENODEV;
		goto err_unwind_domain;
	}

	ret = tensor_vmbox_alloc_kci(&hw->kci, hw->kci_bounce_vaddr,
				     hw->kci_bounce_daddr, ctx->pasid,
				     (u8)ctx->vcid, !ctx->vmbox_opened_once,
				     false);
	if (ret) {
		/*
		 * Only a clean pre-send failure (-ENODEV/-EBUSY) or explicit
		 * firmware refusal (-EIO) on a healthy device allows unwinding
		 * the PASID domain. Any timeout, protocol error, post-send
		 * shutdown (-ESHUTDOWN), or dead state means firmware may
		 * still use the PASID: quarantine until reboot.
		 */
		if ((ret == -EIO || ret == -EBUSY || ret == -ENODEV) &&
		    !hw->dead && !hw->shutdown_uncertain)
			goto err_unwind_domain;

		tensor_tpu_mark_dead_locked(tpu, "KCI ALLOCATE_VMBOX uncertain");
		tensor_ctx_quarantine_locked(ctx);
		goto out_hw;
	}

	ctx->vmbox_active = true;
	ctx->vmbox_opened_once = true;
	__set_bit(ctx->pasid, &hw->enabled_pasids);
	mutex_unlock(&hw->lock);
	mutex_unlock(&ctx->lock);
	return 0;

err_unwind_domain:
	if (attached_here)
		tensor_ctx_detach_domain_hw_locked(ctx);
out_hw:
	mutex_unlock(&hw->lock);
	tensor_tpu_pm_put(tpu);
out_ctx:
	mutex_unlock(&ctx->lock);
	if (ret == -EAGAIN) {
		/* At most TENSOR_RESET_LIMIT times in the life of the device. */
		tensor_recovery_wait(tpu);
		goto again;
	}
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_ctx_activate);

static void tensor_ctx_release(struct kref *kref)
{
	struct tensor_ctx *ctx = container_of(kref, struct tensor_ctx, refcount);
	struct tensor_tpu *tpu = ctx->tpu;

	if (!ctx->quarantined && ctx->vcid >= 0) {
		mutex_lock(&tpu->ctx_lock);
		__clear_bit(ctx->vcid, tpu->vcid_bitmap);
		mutex_unlock(&tpu->ctx_lock);
	}
	mutex_destroy(&ctx->lock);
	kfree(ctx);
}

void tensor_ctx_get(struct tensor_ctx *ctx)
{
	kref_get(&ctx->refcount);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_ctx_get);

/*
 * Drop a context reference. May sleep because tensor_ctx_release() acquires
 * tpu->ctx_lock; callers must not invoke this from atomic or IRQ context.
 */
void tensor_ctx_put(struct tensor_ctx *ctx)
{
	if (ctx)
		kref_put(&ctx->refcount, tensor_ctx_release);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_ctx_put);

struct tensor_ctx *tensor_ctx_create(struct tensor_tpu *tpu)
{
	struct tensor_ctx *ctx;
	unsigned long vcid;

	ctx = kzalloc_obj(*ctx);
	if (!ctx)
		return ERR_PTR(-ENOMEM);

	ctx->tpu = tpu;
	kref_init(&ctx->refcount);
	mutex_init(&ctx->lock);
	INIT_LIST_HEAD(&ctx->node);
	INIT_LIST_HEAD(&ctx->mappings);
	init_completion(&ctx->idle);
	complete_all(&ctx->idle);
	ctx->fence_context = dma_fence_context_alloc(1);
	ctx->vcid = -1;

	mutex_lock(&tpu->ctx_lock);
	if (tpu->unplugging) {
		mutex_unlock(&tpu->ctx_lock);
		mutex_destroy(&ctx->lock);
		kfree(ctx);
		return ERR_PTR(-ENODEV);
	}

	vcid = find_first_zero_bit(tpu->vcid_bitmap, TPU_MAX_VCIDS);
	if (vcid >= TPU_MAX_VCIDS) {
		mutex_unlock(&tpu->ctx_lock);
		mutex_destroy(&ctx->lock);
		kfree(ctx);
		return ERR_PTR(-EBUSY);
	}

	__set_bit(vcid, tpu->vcid_bitmap);
	ctx->vcid = (int)vcid;
	list_add_tail(&ctx->node, &tpu->ctx_list);
	ctx->in_list = true;
	mutex_unlock(&tpu->ctx_lock);

	return ctx;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_ctx_create);

void tensor_ctx_close(struct tensor_ctx *ctx)
{
	struct tensor_tpu *tpu;

	if (!ctx)
		return;
	tpu = ctx->tpu;

	mutex_lock(&ctx->lock);
#if IS_ENABLED(CONFIG_KUNIT)
	ctx->close_locked = mutex_is_locked(&ctx->lock);
#endif
	ctx->closing = true;
	tensor_ctx_teardown_domain_locked(ctx);
	mutex_unlock(&ctx->lock);

	mutex_lock(&tpu->ctx_lock);
	if (ctx->in_list) {
		list_del_init(&ctx->node);
		ctx->in_list = false;
	}
	mutex_unlock(&tpu->ctx_lock);

	tensor_ctx_put(ctx);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_ctx_close);

void tensor_ctx_fini_all(struct tensor_tpu *tpu)
{
	for (;;) {
		struct tensor_ctx *ctx = NULL;

		mutex_lock(&tpu->ctx_lock);
		tpu->unplugging = true;
		while (!list_empty(&tpu->ctx_list)) {
			struct tensor_ctx *cand;

			cand = list_first_entry(&tpu->ctx_list,
						struct tensor_ctx, node);
			list_del_init(&cand->node);
			cand->in_list = false;
			if (kref_get_unless_zero(&cand->refcount)) {
				ctx = cand;
				break;
			}
		}
		mutex_unlock(&tpu->ctx_lock);

		if (!ctx)
			break;

		mutex_lock(&ctx->lock);
		ctx->closing = true;
		tensor_ctx_teardown_domain_locked(ctx);
		mutex_unlock(&ctx->lock);

		tensor_ctx_put(ctx);
	}
}
EXPORT_SYMBOL_IF_KUNIT(tensor_ctx_fini_all);
