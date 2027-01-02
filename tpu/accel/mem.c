// SPDX-License-Identifier: GPL-2.0-only
#include <linux/dma-mapping.h>
#include <linux/of.h>
#include <linux/slab.h>

#include <drm/drm_gem_shmem_helper.h>
#include <kunit/static_stub.h>
#include <kunit/visibility.h>

#include "tensor_tpu_internal.h"

struct tensor_mapping {
	struct list_head node;
	struct drm_gem_shmem_object *bo;
	u64 iova;
	size_t mapped;
	struct sg_table dma;
};

/*
 * The PASID mapping supplies the firmware address. A temporary streaming
 * mapping on the TPU device supplies DMA cache ownership for the same pages.
 * Never pass a PASID IOVA to the default-domain DMA API.
 */
VISIBLE_IF_KUNIT int tensor_dma_map(struct device *dev, struct sg_table *sgt)
{
	int ret;

	KUNIT_STATIC_STUB_REDIRECT(tensor_dma_map, dev, sgt);
	ret = dma_map_sgtable(dev, sgt, DMA_BIDIRECTIONAL, 0);
	if (ret)
		return ret;
	/* A bounce buffer cannot back the existing PASID mapping. */
	if (sg_dma_is_swiotlb(sgt->sgl)) {
		dma_unmap_sgtable(dev, sgt, DMA_BIDIRECTIONAL, DMA_ATTR_SKIP_CPU_SYNC);
		return -EOPNOTSUPP;
	}
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_dma_map);

VISIBLE_IF_KUNIT void tensor_dma_unmap(struct device *dev, struct sg_table *sgt)
{
	KUNIT_STATIC_STUB_REDIRECT(tensor_dma_unmap, dev, sgt);
	dma_unmap_sgtable(dev, sgt, DMA_BIDIRECTIONAL, 0);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_dma_unmap);

void tensor_buffers_to_cpu(struct tensor_ctx *ctx)
{
	struct tensor_mapping *map;

	lockdep_assert_held(&ctx->lock);
	list_for_each_entry(map, &ctx->mappings, node) {
		if (!map->dma.sgl)
			continue;
		tensor_dma_unmap(ctx->tpu->dev, &map->dma);
		sg_free_table(&map->dma);
	}
}

int tensor_buffers_to_device(struct tensor_ctx *ctx)
{
	struct tensor_mapping *map;
	int ret;

	lockdep_assert_held(&ctx->lock);
	list_for_each_entry(map, &ctx->mappings, node) {
		struct drm_gem_shmem_object *bo = map->bo;
		struct sg_table table = {};

		ret = sg_alloc_table_from_pages(&table, bo->pages,
						bo->base.size >> PAGE_SHIFT,
						0, bo->base.size, GFP_KERNEL);
		if (ret)
			goto unwind;
		ret = tensor_dma_map(ctx->tpu->dev, &table);
		if (ret) {
			sg_free_table(&table);
			goto unwind;
		}
		map->dma = table;
	}
	return 0;

unwind:
	tensor_buffers_to_cpu(ctx);
	return ret;
}

bool tensor_bo_mapped(struct tensor_ctx *ctx, struct drm_gem_shmem_object *bo)
{
	struct tensor_mapping *map;

	lockdep_assert_held(&ctx->lock);
	list_for_each_entry(map, &ctx->mappings, node)
		if (map->bo == bo)
			return true;
	return false;
}

VISIBLE_IF_KUNIT int tensor_window(struct device *dev, u64 *start, u64 *end)
{
	u32 cells[3];
	u64 size;
	int ret;

	KUNIT_STATIC_STUB_REDIRECT(tensor_window, dev, start, end);
	ret = of_property_read_u32_array(dev->of_node, "gcip-dma-window",
					 cells, ARRAY_SIZE(cells));
	if (ret)
		return ret;
	*start = cells[0];
	size = ((u64)cells[1] << 32) | cells[2];
	if (*start < SZ_256M + SZ_128M || !PAGE_ALIGNED(*start) ||
	    check_add_overflow(*start, size, end))
		return -EINVAL;
	*end = ALIGN_DOWN(min_t(u64, *end, BIT_ULL(32)), PAGE_SIZE);
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_window);

static int tensor_remove_map(struct tensor_ctx *ctx, struct tensor_mapping *map)
{
	if (WARN_ON(map->dma.sgl))
		return -EBUSY;
	while (map->mapped) {
		u64 addr = map->iova + map->mapped - PAGE_SIZE;

		if (tensor_iommu_unmap(ctx->domain, addr, PAGE_SIZE) != PAGE_SIZE) {
			tensor_tpu_mark_dead_locked(ctx->tpu, "Short client unmap");
			tensor_ctx_quarantine_locked(ctx);
			return -EIO;
		}
		map->mapped -= PAGE_SIZE;
	}
	list_del(&map->node);
	drm_gem_shmem_unpin(map->bo);
	drm_gem_object_put(&map->bo->base);
	kfree(map);
	return 0;
}

int tensor_unmap_all(struct tensor_ctx *ctx)
{
	struct tensor_mapping *map, *next;

	list_for_each_entry_safe(map, next, &ctx->mappings, node)
		if (tensor_remove_map(ctx, map))
			return -EIO;
	return 0;
}

int tensor_unmap_bo(struct tensor_ctx *ctx, u64 iova)
{
	struct tensor_mapping *map;
	struct tensor_tpu_hw *hw;
	int ret = -ENOENT;

	lockdep_assert_held(&ctx->lock);
	if (READ_ONCE(ctx->reset_error))
		return READ_ONCE(ctx->reset_error);
	if (ctx->closing)
		return -ENODEV;
	if (ctx->quarantined)
		return -EIO;
	hw = ctx->tpu->hw;
	if (!hw)
		return -ENODEV;
	mutex_lock(&hw->lock);
	if (hw->dead || hw->shutdown_uncertain || hw->recovering || hw->removing)
		ret = -EIO;
	else if (ctx->job_inflight || ctx->submitted)
		ret = -EBUSY;
	else
		list_for_each_entry(map, &ctx->mappings, node)
			if (map->iova == iova) {
				ret = tensor_remove_map(ctx, map);
				break;
			}
	mutex_unlock(&hw->lock);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_unmap_bo);

static int tensor_find_iova(struct tensor_ctx *ctx, struct tensor_tpu_hw *hw,
			    u64 start, u64 end, size_t size, u64 *out_iova,
			    struct list_head **insert_before)
{
	struct tensor_mapping *pos;
	bool bumped;
	u32 i;

	do {
		u64 cand_end;

		if (start >= end || size > end - start)
			return -ENOSPC;
		cand_end = start + size;
		bumped = false;

		for (i = 0; i < hw->num_shared_maps; i++) {
			const struct tensor_shared_map *s = &hw->shared_maps[i];
			u64 s_start = ALIGN_DOWN((u64)s->daddr, PAGE_SIZE);
			u64 s_end;

			if (!s->size)
				continue;
			if (check_add_overflow((u64)s->daddr, (u64)s->size, &s_end))
				return -EINVAL;
			s_end = PAGE_ALIGN(s_end);
			if (s_end < s->daddr)
				return -EINVAL;
			if (start < s_end && cand_end > s_start) {
				start = s_end;
				bumped = true;
				break;
			}
		}
		if (bumped)
			continue;

		*insert_before = &ctx->mappings;
		list_for_each_entry(pos, &ctx->mappings, node) {
			u64 m_end = pos->iova + pos->mapped;

			if (cand_end <= pos->iova) {
				*insert_before = &pos->node;
				break;
			}
			if (start < m_end) {
				start = m_end;
				bumped = true;
				break;
			}
		}
	} while (bumped);

	*out_iova = start;
	return 0;
}

int tensor_map_bo(struct tensor_ctx *ctx, struct drm_gem_shmem_object *bo, u64 *iova)
{
	struct tensor_mapping *map;
	struct list_head *insert_before;
	struct tensor_tpu_hw *hw;
	size_t size = bo->base.size;
	u64 start, end, addr;
	int ret;

	lockdep_assert_held(&ctx->lock);
	if (READ_ONCE(ctx->reset_error))
		return READ_ONCE(ctx->reset_error);
	if (ctx->closing || !ctx->vmbox_active)
		return -ENODEV;
	if (ctx->quarantined)
		return -EIO;
	if (drm_gem_is_imported(&bo->base))
		return -EOPNOTSUPP;
	if (!size || !PAGE_ALIGNED(size))
		return -EINVAL;
	if (ctx->job_inflight || tensor_bo_mapped(ctx, bo))
		return -EBUSY;

	hw = ctx->tpu->hw;
	if (!hw)
		return -ENODEV;
	mutex_lock(&hw->lock);
	if (hw->dead || hw->shutdown_uncertain || hw->recovering || hw->removing ||
	    !hw->power_held ||
	    tensor_tpu_smmu_translating(ctx->tpu)) {
		ret = -EIO;
		goto out;
	}
	if (!hw->fw_running) {
		ret = -ENODEV;
		goto out;
	}
	ret = tensor_window(ctx->tpu->dev, &start, &end);
	if (ret)
		goto out;
	ret = tensor_find_iova(ctx, hw, start, end, size, &addr, &insert_before);
	if (ret)
		goto out;
	map = kzalloc_obj(*map);
	if (!map) {
		ret = -ENOMEM;
		goto out;
	}
	ret = drm_gem_shmem_pin(bo);
	if (ret) {
		kfree(map);
		goto out;
	}
	drm_gem_object_get(&bo->base);
	map->bo = bo;
	map->iova = addr;
	list_add_tail(&map->node, insert_before);
	while (map->mapped < size) {
		struct page *page = bo->pages[map->mapped / PAGE_SIZE];

		ret = tensor_iommu_map(ctx->domain, addr + map->mapped,
				       page_to_phys(page), PAGE_SIZE,
				       IOMMU_READ | IOMMU_WRITE, GFP_KERNEL);
		if (ret) {
			if (tensor_remove_map(ctx, map))
				ret = -EIO;
			goto out;
		}
		map->mapped += PAGE_SIZE;
	}
	*iova = addr;
out:
	mutex_unlock(&hw->lock);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_map_bo);
