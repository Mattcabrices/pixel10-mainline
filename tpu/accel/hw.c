// SPDX-License-Identifier: GPL-2.0-only
/*
 * Firmware parsing, shared mappings, telemetry buffers, GSA lifecycle, and
 * SMMU/power verification for Google Tensor G5 (Laguna) TPU.
 *
 * Firmware layout derived from Google's GCIP common image header.
 * Never touches TPU RESET_CONTROL (+0x190018); all starts/shutdowns go via GSA.
 */

#include <linux/bits.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/genalloc.h>
#include <linux/gfp.h>
#include <linux/gsa/gsa_tpu.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/iommu.h>
#include <linux/log2.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#include <kunit/static_stub.h>
#include <kunit/visibility.h>

#include "tensor_tpu.h"
#include "tensor_tpu_internal.h"

/*
 * Wrappers around GSA and memremap. In a KUnit build a test can redirect
 * them to a fake GSA and fake carveout memory; otherwise they are the real
 * calls. Nothing else changes.
 */
int tensor_gsa_cmd(struct device *gsa, enum gsa_tpu_cmd cmd)
{
	KUNIT_STATIC_STUB_REDIRECT(tensor_gsa_cmd, gsa, cmd);
	return gsa_send_tpu_cmd(gsa, cmd);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_gsa_cmd);

VISIBLE_IF_KUNIT int tensor_gsa_load(struct device *gsa, dma_addr_t meta, phys_addr_t body)
{
	KUNIT_STATIC_STUB_REDIRECT(tensor_gsa_load, gsa, meta, body);
	return gsa_load_tpu_fw_image(gsa, meta, body);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_gsa_load);

VISIBLE_IF_KUNIT int tensor_gsa_load_pq(struct device *gsa, dma_addr_t meta,
					phys_addr_t body, size_t len)
{
	KUNIT_STATIC_STUB_REDIRECT(tensor_gsa_load_pq, gsa, meta, body, len);
	return gsa_load_tpu_fw_image_pq(gsa, meta, body, len);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_gsa_load_pq);

int tensor_gsa_unload(struct device *gsa)
{
	KUNIT_STATIC_STUB_REDIRECT(tensor_gsa_unload, gsa);
	return gsa_unload_tpu_fw_image(gsa);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_gsa_unload);

VISIBLE_IF_KUNIT void *tensor_memremap(phys_addr_t paddr, size_t size, unsigned long flags)
{
	KUNIT_STATIC_STUB_REDIRECT(tensor_memremap, paddr, size, flags);
	return memremap(paddr, size, flags);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_memremap);

VISIBLE_IF_KUNIT void tensor_memunmap(void *vaddr)
{
	KUNIT_STATIC_STUB_REDIRECT(tensor_memunmap, vaddr);
	memunmap(vaddr);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_memunmap);

VISIBLE_IF_KUNIT void *tensor_header_alloc(struct device *gsa, size_t size,
					   dma_addr_t *addr)
{
	KUNIT_STATIC_STUB_REDIRECT(tensor_header_alloc, gsa, size, addr);
	return dma_alloc_coherent(gsa, size, addr, GFP_KERNEL);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_header_alloc);

VISIBLE_IF_KUNIT void tensor_header_free(struct device *gsa, size_t size,
					 void *header, dma_addr_t addr)
{
	KUNIT_STATIC_STUB_REDIRECT(tensor_header_free, gsa, size, header, addr);
	dma_free_coherent(gsa, size, header, addr);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_header_free);

VISIBLE_IF_KUNIT void tensor_pin_module(void)
{
	KUNIT_STATIC_STUB_REDIRECT(tensor_pin_module);
	__module_get(THIS_MODULE);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_pin_module);

/*
 * Every start reloads and re-authenticates the firmware, so stay up long
 * enough for one short-lived client to follow another. Userspace can change
 * it in power/autosuspend_delay_ms.
 */
#define TPU_AUTOSUSPEND_MS	2000

MODULE_FIRMWARE(TPU_FW_NAME);

static phys_addr_t cfg_fixed_addr(u8 mapping_offsets, u32 low, bool mmio)
{
	u64 high = mmio ? (mapping_offsets >> 4) : (mapping_offsets & 0xf);

	return (high << 32) | low;
}

VISIBLE_IF_KUNIT const struct tensor_image_config *
tensor_parse_header(const u8 *data, size_t size, size_t *hdr_size)
{
	const struct tensor_rdo_header *rdo = (const void *)data;
	const struct tensor_pq_header *pq = (const void *)data;
	const struct tensor_legacy_header *legacy = (const void *)data;
	u32 version;

	if (size < TPU_FW_MIN_SIZE)
		return NULL;

	version = le32_to_cpu(rdo->version);
	if (version == 1 && le32_to_cpu(rdo->sub_header.magic) == TPU_FW_MAGIC) {
		*hdr_size = TPU_FW_HDR_SIZE_4K;
		return &rdo->sub_header.config;
	}
	if (version == 2 && le32_to_cpu(pq->sub_header.magic) == TPU_FW_MAGIC) {
		*hdr_size = TPU_FW_HDR_SIZE_PQ;
		return &pq->sub_header.config;
	}
	if (le32_to_cpu(legacy->magic) != TPU_FW_MAGIC)
		return NULL;

	*hdr_size = TPU_FW_HDR_SIZE_4K;
	switch (le32_to_cpu(legacy->generation)) {
	case 1:
		return &legacy->gen1.config;
	case 2:
		return &legacy->gen2.config;
	default:
		return NULL;
	}
}
EXPORT_SYMBOL_IF_KUNIT(tensor_parse_header);

static int tensor_parse_fw_layout(struct device *dev, const struct firmware *fw,
				  struct tensor_fw_layout *lay)
{
	const struct tensor_image_config *cfg;
	struct device_node *node;
	struct resource region;
	u32 fw_base, fw_size, carveout_base, shared_start, shared_size_cfg;
	u32 shared_iova, secure_start, telem_cfg;
	size_t hdr_size, region_size, shared_size, telem_pair, telem_total;
	phys_addr_t fw_paddr, shared_paddr, end_paddr, region_len;
	dma_addr_t end_daddr;
	int ret;

	memset(lay, 0, sizeof(*lay));

	cfg = tensor_parse_header(fw->data, fw->size, &hdr_size);
	if (!cfg || hdr_size >= fw->size)
		return -EINVAL;

	/* Reject non-secure firmware (privilege == 2) and unknown values. */
	if (le32_to_cpu(cfg->privilege) > 1)
		return -EINVAL;

	/* Sanitizer images require bctcm-region clearing not present in DT. */
	if (le32_to_cpu(cfg->sanitizer_config) & 0x3)
		return -EOPNOTSUPP;

	node = of_parse_phandle(dev->of_node, "memory-region", 0);
	if (!node)
		return -EINVAL;
	ret = of_address_to_resource(node, 0, &region);
	if (!of_property_read_bool(node, "no-map"))
		ret = -EINVAL;
	of_node_put(node);
	if (ret)
		return ret;

	fw_base = le32_to_cpu(cfg->firmware_base);
	fw_size = le32_to_cpu(cfg->firmware_size);
	carveout_base = le32_to_cpu(cfg->carveout_base);
	shared_start = le32_to_cpu(cfg->shared_data_start);
	shared_size_cfg = le32_to_cpu(cfg->shared_data_size);
	shared_iova = le32_to_cpu(cfg->shared_data_iova);
	secure_start = le32_to_cpu(cfg->secure_data_start);

	fw_paddr = cfg_fixed_addr(cfg->mapping_offsets, fw_base, false);
	if (shared_start) {
		if (shared_start <= fw_base)
			return -ERANGE;
		region_size = shared_start - fw_base;
		shared_paddr = cfg_fixed_addr(cfg->mapping_offsets,
					      shared_start, false);
		shared_size = shared_size_cfg ? shared_size_cfg :
						TPU_DEFAULT_SHARED_SIZE;
	} else {
		region_size = TPU_DEFAULT_FW_SIZE;
		if (check_add_overflow(fw_paddr, (phys_addr_t)region_size,
				       &shared_paddr))
			return -ERANGE;
		shared_size = TPU_DEFAULT_SHARED_SIZE;
	}

	region_len = resource_size(&region);
	if (fw_paddr < region.start || fw_paddr > region.end)
		return -ERANGE;
	if (check_add_overflow(shared_paddr, (phys_addr_t)shared_size, &end_paddr))
		return -ERANGE;
	if (end_paddr - region.start > region_len)
		return -ERANGE;
	if (carveout_base < fw_base || !fw_size || fw_size > region_size ||
	    fw_size - 1 > U32_MAX - fw_base ||
	    fw->size - hdr_size > region_size)
		return -ERANGE;

	if (!shared_iova) {
		if (check_add_overflow((u32)TPU_IREMAP_BASE, (u32)region_size,
				       &shared_iova))
			return -ERANGE;
	}
	if ((u64)shared_iova < (u64)TPU_IREMAP_BASE + fw_size ||
	    !IS_ALIGNED(shared_iova, TPU_POOL_GRANULE))
		return -EINVAL;
	if (check_add_overflow((dma_addr_t)shared_iova, (dma_addr_t)shared_size,
			       &end_daddr) ||
	    (upper_32_bits(end_daddr - 1) & ~0xfU))
		return -ERANGE;

	if (!shared_start && secure_start) {
		phys_addr_t secure_paddr = cfg_fixed_addr(cfg->mapping_offsets,
							  secure_start, false);
		if (end_paddr > secure_paddr)
			return -ERANGE;
	}

	/* Telemetry configuration (edgetpu-firmware.c:512-527,567-579). */
	telem_cfg = le32_to_cpu(cfg->telemetry_buffer_config);
	if (telem_cfg) {
		lay->num_telemetry = telem_cfg & 0xff;
		lay->log_size = (size_t)((telem_cfg >> 8) & 0xff) * SZ_4K;
		lay->trace_size = (size_t)((telem_cfg >> 16) & 0xff) * SZ_4K;
	} else {
		lay->num_telemetry = TPU_DEFAULT_TELEMETRY_CORES;
		lay->log_size = TPU_DEFAULT_LOG_SIZE;
		lay->trace_size = TPU_DEFAULT_TRACE_SIZE;
	}

	if (!lay->num_telemetry || lay->num_telemetry > TPU_MAX_TELEMETRY_BUFFERS)
		return -EINVAL;
	if (!is_power_of_2(lay->log_size) ||
	    lay->log_size <= sizeof(struct tensor_telemetry_hdr) ||
	    !is_power_of_2(lay->trace_size) ||
	    lay->trace_size <= sizeof(struct tensor_telemetry_hdr))
		return -EINVAL;
	if (check_add_overflow(lay->log_size, lay->trace_size, &telem_pair) ||
	    check_mul_overflow(telem_pair, (size_t)lay->num_telemetry,
			       &telem_total) ||
	    telem_total >= shared_size)
		return -ERANGE;

	lay->cfg = cfg;
	lay->hdr_size = hdr_size;
	lay->fw_paddr = fw_paddr;
	lay->fw_region_size = region_size;
	lay->shared_paddr = shared_paddr;
	lay->shared_daddr = shared_iova;
	lay->shared_size = shared_size;
	lay->pool_offset = ALIGN(telem_total, TPU_POOL_GRANULE);
	if (lay->pool_offset >= shared_size)
		return -ERANGE;

	return 0;
}

static int tensor_unmap_ns_mappings(struct tensor_tpu *tpu)
{
	struct tensor_tpu_hw *hw = tpu->hw;
	struct iommu_domain *domain = iommu_get_domain_for_dev(tpu->dev);
	u32 i;

	for (i = 0; i < hw->num_ns_maps; i++) {
		struct tensor_ns_map *m = &hw->ns_maps[i];
		size_t p;

		if (m->size && (!domain ||
		    iommu_unmap(domain, m->daddr, m->size) != m->size)) {
			tensor_tpu_mark_dead_locked(tpu, "Incomplete firmware unmap");
			return -EIO;
		}
		if (m->pages) {
			for (p = 0; p < m->nr_pages; p++)
				if (m->pages[p])
					__free_page(m->pages[p]);
			kvfree(m->pages);
		}
		memset(m, 0, sizeof(*m));
	}
	hw->num_ns_maps = 0;
	hw->num_shared_maps = 0;
	return 0;
}

/* Fixed PASID-zero addresses must be excluded from streaming DMA allocation. */
static bool tensor_reserved_iova(const struct list_head *regions,
				 dma_addr_t start, size_t size)
{
	const struct iommu_resv_region *r;
	dma_addr_t end, limit;

	if (!size || check_add_overflow(start, (dma_addr_t)size, &end))
		return false;
	list_for_each_entry(r, regions, list) {
		if (r->type != IOMMU_RESV_RESERVED ||
		    check_add_overflow(r->start, (phys_addr_t)r->length, &limit))
			continue;
		if (start >= r->start && end <= limit)
			return true;
	}
	return false;
}

static size_t tensor_ns_size(u32 entry)
{
	return (size_t)(entry & TPU_IMG_CFG_SIZE_MASK) <<
		((entry & TPU_IMG_CFG_SIZE_4K_BIT) ? 12 : 20);
}

VISIBLE_IF_KUNIT int tensor_check_fw_iovas(const struct tensor_fw_layout *lay,
					   const struct list_head *regions)
{
	const struct tensor_image_config *cfg = lay->cfg;
	u32 count = le32_to_cpu(cfg->num_ns_iommu_mappings);
	u32 i;

	if (count > TPU_IMG_CFG_MAX_NS_MAPS)
		return -EINVAL;
	if (!tensor_reserved_iova(regions, TPU_IREMAP_BASE, lay->fw_region_size) ||
	    !tensor_reserved_iova(regions, lay->shared_daddr, lay->shared_size))
		return -ERANGE;
	for (i = 0; i < count; i++) {
		u32 entry = le32_to_cpu(cfg->ns_iommu_mappings[i]);
		dma_addr_t addr = entry & TPU_IMG_CFG_ADDR_MASK;

		if (!addr || !tensor_reserved_iova(regions, addr, tensor_ns_size(entry)))
			return -ERANGE;
	}
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_check_fw_iovas);

VISIBLE_IF_KUNIT int tensor_install_image_mappings(struct tensor_tpu *tpu,
						   const struct tensor_image_config *cfg)
{
	struct tensor_tpu_hw *hw = tpu->hw;
	struct iommu_domain *domain;
	u32 num_ns, num_iommu, i;
	int ret;

	KUNIT_STATIC_STUB_REDIRECT(tensor_install_image_mappings, tpu, cfg);
	domain = iommu_get_domain_for_dev(tpu->dev);
	num_ns = le32_to_cpu(cfg->num_ns_iommu_mappings);
	num_iommu = le32_to_cpu(cfg->num_iommu_mappings);
	if (!domain)
		return -ENODEV;
	if (num_ns > TPU_IMG_CFG_MAX_NS_MAPS ||
	    num_iommu > TPU_IMG_CFG_MAX_IOMMU_MAPS)
		return -EINVAL;

	/* 1. Map ns_iommu_mappings[] into default domain (PASID 0). */
	for (i = 0; i < num_ns; i++) {
		u32 entry = le32_to_cpu(cfg->ns_iommu_mappings[i]);
		dma_addr_t daddr = entry & TPU_IMG_CFG_ADDR_MASK;
		size_t size = tensor_ns_size(entry);
		dma_addr_t end_daddr;
		size_t nr_pages, p;
		struct tensor_ns_map *m = &hw->ns_maps[hw->num_ns_maps];

		if (!daddr || !size || !PAGE_ALIGNED(daddr) || !PAGE_ALIGNED(size)) {
			ret = -EIO;
			goto err_unmap;
		}
		if (check_add_overflow(daddr, (dma_addr_t)size, &end_daddr)) {
			ret = -EOVERFLOW;
			goto err_unmap;
		}

		nr_pages = size >> PAGE_SHIFT;
		m->pages = kvcalloc(nr_pages, sizeof(*m->pages), GFP_KERNEL);
		if (!m->pages) {
			ret = -ENOMEM;
			goto err_unmap;
		}
		m->daddr = daddr;
		m->nr_pages = nr_pages;
		m->size = 0;
		hw->num_ns_maps++;

		for (p = 0; p < nr_pages; p++) {
			m->pages[p] = alloc_page(GFP_KERNEL | __GFP_ZERO);
			if (!m->pages[p]) {
				ret = -ENOMEM;
				goto err_unmap;
			}
			ret = iommu_map(domain, daddr + (p << PAGE_SHIFT),
					page_to_phys(m->pages[p]), PAGE_SIZE,
					IOMMU_READ | IOMMU_WRITE, GFP_KERNEL);
			if (ret)
				goto err_unmap;
			m->size += PAGE_SIZE;
		}
	}

	/*
	 * 2. Parse iommu_mappings[]: for secure firmware, non-SHARED entries
	 * are handled by GSA/TZ and skipped; SHARED entries are validated and
	 * recorded for future per-client VII domains (not mapped in PASID 0).
	 */
	for (i = 0; i < num_iommu; i++) {
		u32 virt = le32_to_cpu(cfg->iommu_mappings[i][0]);
		u32 val = le32_to_cpu(cfg->iommu_mappings[i][1]);
		u32 flags = virt & ~TPU_IMG_CFG_ADDR_MASK;
		bool mmio = !!(flags & TPU_IMG_CFG_MAP_MMIO);
		dma_addr_t daddr, end_daddr;
		phys_addr_t paddr, end_paddr;
		size_t size;

		if (!(flags & TPU_IMG_CFG_MAP_SHARED))
			continue;

		daddr = virt & TPU_IMG_CFG_ADDR_MASK;
		if (flags & TPU_IMG_CFG_MAP_36BIT)
			daddr <<= 4;
		if (!daddr) {
			ret = -EIO;
			goto err_unmap;
		}

		if (val & TPU_IMG_CFG_SIZE_4K_BIT) {
			size = (size_t)(val & TPU_IMG_CFG_SIZE_MASK) << 12;
		} else {
			u32 shift = val & TPU_IMG_CFG_SIZE_MASK;

			if (shift > 32) {
				ret = -ERANGE;
				goto err_unmap;
			}
			size = (size_t)BIT_ULL(shift) << 12;
		}
		if (!size) {
			ret = -EINVAL;
			goto err_unmap;
		}

		paddr = cfg_fixed_addr(cfg->mapping_offsets,
				       val & TPU_IMG_CFG_ADDR_MASK, mmio);
		if (check_add_overflow(daddr, (dma_addr_t)size, &end_daddr) ||
		    check_add_overflow(paddr, (phys_addr_t)size, &end_paddr)) {
			ret = -EOVERFLOW;
			goto err_unmap;
		}

		hw->shared_maps[hw->num_shared_maps++] = (struct tensor_shared_map){
			.daddr = daddr,
			.paddr = paddr,
			.size = size,
			.mmio = mmio,
		};
	}

	return 0;

err_unmap:
	tensor_unmap_ns_mappings(tpu);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_install_image_mappings);

int tensor_iremap_alloc(struct tensor_tpu_hw *hw, size_t size,
			void **vaddr, dma_addr_t *daddr)
{
	size_t aligned;
	unsigned long addr;

	if (!hw || !size || !vaddr || !daddr || !hw->iremap_pool ||
	    !hw->iremap_base_vaddr)
		return -EINVAL;
	if (size > SIZE_MAX - (TPU_POOL_GRANULE - 1))
		return -EINVAL;

	aligned = ALIGN(size, TPU_POOL_GRANULE);
	if (aligned > hw->iremap_size)
		return -ENOMEM;

	addr = gen_pool_alloc(hw->iremap_pool, aligned);
	if (!addr)
		return -ENOMEM;

	*vaddr = (void *)addr;
	*daddr = hw->iremap_base_daddr +
		 ((u8 *)addr - (u8 *)hw->iremap_base_vaddr);
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_iremap_alloc);

void tensor_iremap_free(struct tensor_tpu_hw *hw, void *vaddr, size_t size)
{
	size_t aligned, off;

	if (!hw || !hw->iremap_pool || !hw->iremap_base_vaddr || !vaddr || !size)
		return;
	if (size > SIZE_MAX - (TPU_POOL_GRANULE - 1))
		return;
	aligned = ALIGN(size, TPU_POOL_GRANULE);
	if ((u8 *)vaddr < (u8 *)hw->iremap_base_vaddr)
		return;
	off = (u8 *)vaddr - (u8 *)hw->iremap_base_vaddr;
	if (!IS_ALIGNED(off, TPU_POOL_GRANULE) ||
	    off > hw->iremap_size || aligned > hw->iremap_size - off)
		return;

	gen_pool_free(hw->iremap_pool, (unsigned long)vaddr, aligned);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_iremap_free);

static void tensor_iremap_destroy(struct tensor_tpu_hw *hw)
{
	tensor_iremap_free(hw, hw->kci_bounce_vaddr, TPU_KCI_BOUNCE_SIZE);
	hw->kci_bounce_vaddr = NULL;
	hw->kci_bounce_daddr = 0;

	tensor_iremap_free(hw, hw->vii_resp_vaddr,
			   TPU_VII_QUEUE_SIZE * sizeof(struct tensor_vii_resp));
	hw->vii_resp_vaddr = NULL;

	tensor_iremap_free(hw, hw->vii_cmd_vaddr,
			   TPU_VII_QUEUE_SIZE * sizeof(struct tensor_vii_cmd));
	hw->vii_cmd_vaddr = NULL;

	tensor_iremap_free(hw, hw->kci_resp_vaddr,
			   TPU_KCI_QUEUE_SIZE * sizeof(struct tensor_kci_resp));
	hw->kci_resp_vaddr = NULL;

	tensor_iremap_free(hw, hw->kci_cmd_vaddr,
			   TPU_KCI_QUEUE_SIZE * sizeof(struct tensor_kci_cmd));
	hw->kci_cmd_vaddr = NULL;

	if (hw->iremap_pool) {
		/* Avoid gen_pool_destroy() BUG_ON if quarantined entries remain. */
		if (gen_pool_avail(hw->iremap_pool) ==
		    gen_pool_size(hw->iremap_pool))
			gen_pool_destroy(hw->iremap_pool);
		hw->iremap_pool = NULL;
	}
	hw->iremap_base_vaddr = NULL;
	hw->iremap_base_daddr = 0;
	hw->iremap_size = 0;
}

VISIBLE_IF_KUNIT int tensor_setup_shared_and_queues(struct tensor_tpu *tpu,
						    const struct tensor_fw_layout *lay)
{
	struct tensor_tpu_hw *hw = tpu->hw;
	dma_addr_t kci_cmd_d, kci_resp_d, vii_cmd_d, vii_resp_d;
	size_t off = 0;
	u32 i;
	int ret;

	hw->shared_vaddr = tensor_memremap(lay->shared_paddr, lay->shared_size,
					   MEMREMAP_WC);
	if (!hw->shared_vaddr)
		return -ENOMEM;

	hw->shared_paddr = lay->shared_paddr;
	hw->shared_daddr = lay->shared_daddr;
	hw->shared_size = lay->shared_size;

	memset(hw->shared_vaddr, 0, lay->shared_size);

	/* Initialize interleaved per-core telemetry headers at offset 0. */
	for (i = 0; i < lay->num_telemetry; i++) {
		struct tensor_telemetry_hdr *hdr;

		hdr = (struct tensor_telemetry_hdr *)((u8 *)hw->shared_vaddr + off);
		hdr->size = cpu_to_le32(lay->log_size);
		if (i == 0) {
			hw->log0_daddr = lay->shared_daddr + off;
			hw->log0_size = lay->log_size;
		}
		off += lay->log_size;

		hdr = (struct tensor_telemetry_hdr *)((u8 *)hw->shared_vaddr + off);
		hdr->size = cpu_to_le32(lay->trace_size);
		if (i == 0) {
			hw->trace0_daddr = lay->shared_daddr + off;
			hw->trace0_size = lay->trace_size;
		}
		off += lay->trace_size;
	}

	hw->iremap_base_vaddr = (u8 *)hw->shared_vaddr + lay->pool_offset;
	hw->iremap_base_daddr = lay->shared_daddr + lay->pool_offset;
	hw->iremap_size = lay->shared_size - lay->pool_offset;
	hw->iremap_pool = gen_pool_create(ilog2(TPU_POOL_GRANULE), -1);
	if (!hw->iremap_pool) {
		ret = -ENOMEM;
		goto err_unmap;
	}
	ret = gen_pool_add(hw->iremap_pool, (unsigned long)hw->iremap_base_vaddr,
			   hw->iremap_size, -1);
	if (ret) {
		gen_pool_destroy(hw->iremap_pool);
		hw->iremap_pool = NULL;
		goto err_unmap;
	}

	/* Allocate KCI rings, VII rings, and KCI bounce buffer from iremap pool. */
	ret = tensor_iremap_alloc(hw, TPU_KCI_QUEUE_SIZE * sizeof(struct tensor_kci_cmd),
				  &hw->kci_cmd_vaddr, &kci_cmd_d);
	if (!ret)
		ret = tensor_iremap_alloc(hw,
					  TPU_KCI_QUEUE_SIZE * sizeof(struct tensor_kci_resp),
					  &hw->kci_resp_vaddr, &kci_resp_d);
	if (!ret)
		ret = tensor_iremap_alloc(hw,
					  TPU_VII_QUEUE_SIZE * sizeof(struct tensor_vii_cmd),
					  &hw->vii_cmd_vaddr, &vii_cmd_d);
	if (!ret)
		ret = tensor_iremap_alloc(hw,
					  TPU_VII_QUEUE_SIZE * sizeof(struct tensor_vii_resp),
					  &hw->vii_resp_vaddr, &vii_resp_d);
	if (!ret)
		ret = tensor_iremap_alloc(hw, TPU_KCI_BOUNCE_SIZE,
					  &hw->kci_bounce_vaddr,
					  &hw->kci_bounce_daddr);
	if (ret)
		goto err_pool;

	/* Ensure telemetry headers and zeroed rings are visible before boot. */
	wmb();

	ret = tensor_mbox_program(&hw->kci, hw->kci_cmd_vaddr, kci_cmd_d,
				  hw->kci_resp_vaddr, kci_resp_d, true);
	if (ret)
		goto err_pool;

	ret = tensor_mbox_program(&hw->vii, hw->vii_cmd_vaddr, vii_cmd_d,
				  hw->vii_resp_vaddr, vii_resp_d, false);
	if (ret)
		goto err_mbox;

	return 0;

err_mbox:
	tensor_mbox_teardown(&hw->kci, true);
err_pool:
	tensor_iremap_destroy(hw);
err_unmap:
	tensor_memunmap(hw->shared_vaddr);
	hw->shared_vaddr = NULL;
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_setup_shared_and_queues);

VISIBLE_IF_KUNIT void tensor_teardown_shared(struct tensor_tpu_hw *hw, bool write_csr)
{
	tensor_mbox_teardown(&hw->vii, write_csr);
	tensor_mbox_teardown(&hw->kci, write_csr);
	tensor_iremap_destroy(hw);
	if (hw->shared_vaddr) {
		tensor_memunmap(hw->shared_vaddr);
		hw->shared_vaddr = NULL;
	}
}
EXPORT_SYMBOL_IF_KUNIT(tensor_teardown_shared);

static void tensor_enter_uncertain_shutdown_locked(struct tensor_tpu *tpu);

VISIBLE_IF_KUNIT int tensor_gsa_load_image(struct tensor_tpu *tpu,
					   const struct firmware *fw,
					   const struct tensor_fw_layout *lay)
{
	struct device *gsa = tpu->hw->gsa;
	size_t body_size = fw->size - lay->hdr_size;
	dma_addr_t header_dma;
	void *header, *body;
	int ret;

	if (tpu->hw->dead || tpu->hw->shutdown_uncertain)
		return -EIO;

	ret = tensor_gsa_cmd(gsa, GSA_TPU_GET_STATE);
	if (ret == -ETIMEDOUT) {
		tensor_tpu_mark_dead_locked(tpu, "GSA_TPU_GET_STATE timed out");
		return ret;
	}
	if (ret < 0)
		return ret;
	/*
	 * Google unloads an image left LOADED and continues
	 * (edgetpu-firmware.c:441-449).
	 */
	if (ret > GSA_TPU_STATE_LOADED) {
		tensor_tpu_mark_dead_locked(tpu, "Unexpected active TPU");
		return -EBUSY;
	}
	if (ret == GSA_TPU_STATE_LOADED) {
		ret = tensor_gsa_unload(gsa);
		if (ret) {
			dev_err(tpu->dev, "GSA unload of a LOADED image failed (%d)\n", ret);
			tensor_tpu_mark_dead_locked(tpu, "GSA unload failed");
			return -EIO;
		}
	}

	header = tensor_header_alloc(gsa, lay->hdr_size, &header_dma);
	if (!header)
		return -ENOMEM;

	body = tensor_memremap(lay->fw_paddr, body_size, MEMREMAP_WC);
	if (!body) {
		ret = -ENOMEM;
		goto free_header;
	}

	memcpy(header, fw->data, lay->hdr_size);
	memcpy(body, fw->data + lay->hdr_size, body_size);
	/* Make the write-combined body visible before GSA authenticates it. */
	wmb();
	tensor_memunmap(body);

	if (lay->hdr_size == TPU_FW_HDR_SIZE_PQ)
		ret = tensor_gsa_load_pq(gsa, header_dma, lay->fw_paddr,
					 body_size);
	else
		ret = tensor_gsa_load(gsa, header_dma, lay->fw_paddr);
	if (ret == -ETIMEDOUT) {
		/* The image may be known to GSA: keep power and mappings. */
		tpu->hw->fw_loaded = true;
		tensor_tpu_mark_dead_locked(tpu, "GSA firmware load timed out");
		/* GSA may still be reading the DMA header. Keep it until reboot. */
		tpu->hw->retained_header = header;
		tpu->hw->retained_header_dma = header_dma;
		return ret;
	}

	if (!ret) {
		tpu->hw->fw_loaded = true;
		ret = tensor_gsa_cmd(gsa, GSA_TPU_GET_STATE);
		if (ret == -ETIMEDOUT) {
			tensor_tpu_mark_dead_locked(tpu, "GSA_TPU_GET_STATE timed out");
		} else if (ret == GSA_TPU_STATE_LOADED) {
			ret = 0;
		} else {
			tensor_tpu_mark_dead_locked(tpu, "Unknown state after GSA load");
			if (ret >= 0)
				ret = -EIO;
		}
	}

free_header:
	tensor_header_free(gsa, lay->hdr_size, header, header_dma);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_gsa_load_image);

/*
 * After a GSA timeout or a refused shutdown the device is dead until restart.
 * Power and the SMMU stay on, and no new work or GSA command is sent.
 */
void tensor_tpu_mark_dead_locked(struct tensor_tpu *tpu, const char *why)
{
	struct tensor_tpu_hw *hw = tpu->hw;

	if (hw->dead)
		return;
	dev_err(tpu->dev, "%s; TPU marked dead, restart the phone\n", why);
	hw->dead = true;
	if (hw->power_held && tpu->dev->pm_domain) {
		/*
		 * Do not release the domain or permit a module reload after
		 * failure. These references are never dropped. The one on the
		 * SMMU keeps it up even if the supplier link goes away.
		 */
		tensor_pin_module();
		pm_runtime_get_noresume(tpu->dev);
		pm_runtime_get_noresume(hw->smmu);
		tensor_vii_disable_irq(&hw->vii);
		tensor_kci_disable_irq(&hw->kci);
	} else {
		tensor_vii_disable_irq(&hw->vii);
	}
	tensor_enter_uncertain_shutdown_locked(tpu);
}

/*
 * Check the SMMU hardware, not only the kernel runtime PM state.
 * ARM_SMMU_CR0 is at 0x20 and CR0_SMMUEN is bit 0 (arm-smmu-v3.h:92, 97);
 * CR0ACK at 0x24 (arm-smmu-v3.h:99) shows the change took effect.
 * arm_smmu_device_disable() clears CR0 (arm-smmu-v3.c:4971-4979) without
 * changing the runtime PM state, so pm_runtime_active() can be true while
 * the SMMU is off or bypassing.
 */
#define TENSOR_SMMU_CR0		0x20
#define TENSOR_SMMU_CR0ACK	0x24
#define TENSOR_SMMU_CR0_SMMUEN	BIT(0)
#define TENSOR_SMMU_GBPA	0x44
#define TENSOR_GBPA_ABORT	BIT(20)
#define TENSOR_GBPA_UPDATE	BIT(31)

int tensor_tpu_smmu_translating(struct tensor_tpu *tpu)
{
	struct tensor_tpu_hw *hw = tpu->hw;
	u32 cr0, ack, gbpa;

	if (!hw->smmu_base)
		return -ENODEV;
	cr0 = readl(hw->smmu_base + TENSOR_SMMU_CR0);
	ack = readl(hw->smmu_base + TENSOR_SMMU_CR0ACK);
	/*
	 * A service failure can clear CR0 despite the PM hold. Require
	 * abort rather than bypass if translation is subsequently disabled.
	 */
	gbpa = readl(hw->smmu_base + TENSOR_SMMU_GBPA);
	if (cr0 == U32_MAX || cr0 != ack || !(cr0 & TENSOR_SMMU_CR0_SMMUEN) ||
	    (gbpa & (TENSOR_GBPA_ABORT | TENSOR_GBPA_UPDATE)) != TENSOR_GBPA_ABORT) {
		dev_err(tpu->dev, "TPU SMMU unsafe: CR0 %#x CR0ACK %#x GBPA %#x\n",
			cr0, ack, gbpa);
		return -EIO;
	}
	return 0;
}

static void tensor_put_device(void *data)
{
	put_device(data);
}

static struct device *tensor_supplier(struct device *dev, const char *property,
				      u32 link_flags)
{
	struct platform_device *pdev;
	struct device_node *node;
	struct device *supplier;
	int ret;

	node = of_parse_phandle(dev->of_node, property, 0);
	if (!node)
		return ERR_PTR(-EINVAL);
	pdev = of_find_device_by_node(node);
	of_node_put(node);
	if (!pdev)
		return ERR_PTR(-EPROBE_DEFER);

	supplier = &pdev->dev;
	ret = devm_add_action_or_reset(dev, tensor_put_device, supplier);
	if (ret)
		return ERR_PTR(ret);
	if (!device_link_add(dev, supplier,
			     DL_FLAG_AUTOREMOVE_CONSUMER | link_flags) ||
	    !dev_get_drvdata(supplier))
		return ERR_PTR(-EPROBE_DEFER);

	return supplier;
}

VISIBLE_IF_KUNIT int tensor_check_domain(struct device *dev, struct device *smmu)
{
	struct iommu_domain *domain;
	struct iommu_fwspec *spec;
	unsigned int i;

	KUNIT_STATIC_STUB_REDIRECT(tensor_check_domain, dev, smmu);
	domain = iommu_get_domain_for_dev(dev);
	spec = dev_iommu_fwspec_get(dev);
	/* The IOMMU core attaches the default domain before probe. */
	if (!domain || !iommu_is_dma_domain(domain) || !spec ||
	    spec->iommu_fwnode != dev_fwnode(smmu) || spec->num_ids != 10)
		return -ENODEV;
	for (i = 0; i < spec->num_ids; i++)
		if (spec->ids[i] != i * 0x10)
			return -EINVAL;
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_check_domain);

/*
 * The caller's runtime PM reference on the TPU holds the power domain and,
 * through the supplier link, the SMMU. Check that it did, and record it.
 */
static int tensor_power_check_locked(struct tensor_tpu *tpu)
{
	struct tensor_tpu_hw *hw = tpu->hw;
	struct device *dev = tpu->dev;

	if (!pm_runtime_enabled(hw->smmu) || !hw->smmu->pm_domain ||
	    dev->pm_domain != hw->smmu->pm_domain)
		return -EOPNOTSUPP;

	if (!pm_runtime_active(hw->smmu) || !pm_runtime_active(dev))
		return -EIO;

	hw->power_held = true;
	return 0;
}

static void tensor_enter_uncertain_shutdown_locked(struct tensor_tpu *tpu)
{
	struct tensor_tpu_hw *hw = tpu->hw;

	if (hw->shutdown_uncertain)
		return;

	hw->shutdown_uncertain = true;
	/*
	 * tensor_tpu_mark_dead_locked() took PM references for good.
	 * Do not drop them or the IOMMU mappings while DMA is possible.
	 * Retain the rings and pool too. Firmware may still access them.
	 */
}

/*
 * Stop the TPU: the counterpart of tensor_start_locked(), and a no-op if it is
 * not running. The caller holds hw->lock, the device is not runtime suspended,
 * and no client context is attached.
 *
 * On success GSA has confirmed that the TPU is off and the firmware unloaded.
 * The caller may then drop power or start again. On failure the TPU is marked
 * dead and power must stay on. Takes and drops no runtime PM reference.
 */
int tensor_shutdown_and_unload_locked(struct tensor_tpu *tpu)
{
	struct tensor_tpu_hw *hw = tpu->hw;
	int ret = 0;

	if (hw->dead || hw->shutdown_uncertain)
		return -EIO;
	if (hw->active_pasid_ctxs) {
		tensor_tpu_mark_dead_locked(tpu, "Active PASID contexts remain at shutdown");
		return -EBUSY;
	}

	tensor_vii_disable_irq(&hw->vii);
	tensor_kci_disable_irq(&hw->kci);

	if (hw->fw_running) {
		ret = tensor_gsa_cmd(hw->gsa, GSA_TPU_SHUTDOWN);
		if (ret != GSA_TPU_STATE_LOADED && ret != GSA_TPU_STATE_INACTIVE) {
			dev_err(tpu->dev,
				"GSA shutdown failed (%d); keeping SMMU power and IOMMU mappings held\n",
				ret);
			tensor_tpu_mark_dead_locked(tpu, "GSA shutdown failed");
			return ret < 0 ? ret : -EIO;
		}
		hw->fw_running = false;
		hw->fw_loaded = ret == GSA_TPU_STATE_LOADED;
		ret = 0;
	}

	if (hw->fw_loaded) {
		if (tensor_gsa_unload(hw->gsa)) {
			dev_err(tpu->dev,
				"GSA unload failed; keeping SMMU power and IOMMU mappings held\n");
			tensor_tpu_mark_dead_locked(tpu, "GSA unload failed");
			return -EIO;
		}
		hw->fw_loaded = false;
	}

	ret = tensor_unmap_ns_mappings(tpu);
	if (ret)
		return ret;
	tensor_teardown_shared(hw, hw->power_held);
	hw->power_held = false;
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_shutdown_and_unload_locked);

/*
 * Send GSA_TPU_START, but only if the TPU SMMU is translating in hardware
 * (review 9 rule 1). Caller holds hw->lock. On failure the caller cleans up.
 */
VISIBLE_IF_KUNIT int tensor_gsa_start_locked(struct tensor_tpu *tpu)
{
	struct tensor_tpu_hw *hw = tpu->hw;
	int ret;

	/* Dead until restart: no new GSA command (review 9 rule 4). */
	if (hw->dead || hw->shutdown_uncertain)
		return -EIO;
	if (hw->active_pasid_ctxs)
		return -EBUSY;

	if (!hw->power_held || !hw->fw_loaded)
		return -EIO;
	ret = tensor_tpu_smmu_translating(tpu);
	if (ret)
		return ret;

	ret = tensor_gsa_cmd(hw->gsa, GSA_TPU_START);
	if (ret != GSA_TPU_STATE_RUNNING) {
		int state;

		dev_err(tpu->dev, "GSA_TPU_START returned %d\n", ret);
		if (ret == -ETIMEDOUT) {
			/* No further GSA command: state unknown, keep everything on. */
			hw->fw_running = true;
			tensor_tpu_mark_dead_locked(tpu, "GSA_TPU_START timed out");
			return ret;
		}
		state = tensor_gsa_cmd(hw->gsa, GSA_TPU_GET_STATE);
		if (state < 0 || state > GSA_TPU_STATE_SUSPENDED) {
			hw->fw_running = true;
			tensor_tpu_mark_dead_locked(tpu, "GSA state unknown after START");
			return state < 0 ? state : -EIO;
		}
		hw->fw_running = state > GSA_TPU_STATE_LOADED;
		hw->fw_loaded = state != GSA_TPU_STATE_INACTIVE;
		ret = ret < 0 ? ret : -EIO;
		return ret;
	}
	hw->fw_running = true;
	return tensor_tpu_smmu_translating(tpu);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_gsa_start_locked);

VISIBLE_IF_KUNIT int tensor_get_firmware(struct tensor_tpu *tpu,
					 const struct firmware **fw,
					 struct tensor_fw_layout *lay)
{
	LIST_HEAD(regions);
	int ret;

	KUNIT_STATIC_STUB_REDIRECT(tensor_get_firmware, tpu, fw, lay);
	ret = request_firmware(fw, TPU_FW_NAME, tpu->dev);
	if (ret)
		return ret;

	ret = tensor_parse_fw_layout(tpu->dev, *fw, lay);
	if (ret)
		goto release;

	iommu_get_resv_regions(tpu->dev, &regions);
	ret = tensor_check_fw_iovas(lay, &regions);
	iommu_put_resv_regions(tpu->dev, &regions);
	if (ret) {
		dev_err(tpu->dev, "Firmware IOVAs outside DMA reservation\n");
		goto release;
	}
	return 0;

release:
	release_firmware(*fw);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_get_firmware);

/* Exact KCI handshake order: EXCHANGE_INFO -> MAP_LOG -> MAP_TRACE. */
VISIBLE_IF_KUNIT int tensor_fw_handshake(struct tensor_tpu_hw *hw)
{
	int ret;

	KUNIT_STATIC_STUB_REDIRECT(tensor_fw_handshake, hw);
	ret = tensor_kci_exchange_info(&hw->kci, hw->kci_bounce_vaddr,
				       hw->kci_bounce_daddr, &hw->fw_info);
	if (ret)
		return ret;

	ret = tensor_kci_map_telemetry(&hw->kci, TPU_KCI_CODE_MAP_LOG_BUFFER,
				       hw->log0_daddr, hw->log0_size);
	if (ret)
		return ret;

	return tensor_kci_map_telemetry(&hw->kci, TPU_KCI_CODE_MAP_TRACE_BUFFER,
					hw->trace0_daddr, hw->trace0_size);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_fw_handshake);

/*
 * Load and start the firmware. The caller holds hw->lock and a runtime PM
 * reference on the TPU, and the TPU is stopped: never started, or
 * tensor_shutdown_and_unload_locked() succeeded. Nothing is assumed to have
 * survived since then; the SMMU is checked again each time.
 *
 * On failure the TPU is either stopped again, and may be retried, or marked
 * dead. Takes and drops no runtime PM reference.
 */
static int tensor_start_locked(struct tensor_tpu *tpu)
{
	struct tensor_tpu_hw *hw = tpu->hw;
	const struct firmware *fw;
	struct tensor_fw_layout lay;
	int ret;

	if (hw->dead || hw->shutdown_uncertain)
		return -EIO;
	if (hw->active_pasid_ctxs)
		return -EBUSY;

	ret = tensor_get_firmware(tpu, &fw, &lay);
	if (ret)
		return ret;

	ret = tensor_power_check_locked(tpu);
	if (ret)
		goto release;

	/* Strictly require translating SMMU and active power before GSA load/start. */
	ret = tensor_check_domain(tpu->dev, hw->smmu);
	if (ret)
		goto err_power;
	if (!pm_runtime_active(hw->smmu) || !pm_runtime_active(tpu->dev)) {
		ret = -EIO;
		goto err_power;
	}
	if (tensor_mbox_resp_doorbell_status(&hw->kci)) {
		ret = -EBUSY;
		goto err_power;
	}
	ret = tensor_tpu_smmu_translating(tpu);
	if (ret)
		goto err_power;

	ret = tensor_gsa_load_image(tpu, fw, &lay);
	if (ret)
		goto err_cleanup;

	ret = tensor_install_image_mappings(tpu, lay.cfg);
	if (ret)
		goto err_cleanup;

	ret = tensor_setup_shared_and_queues(tpu, &lay);
	if (ret)
		goto err_cleanup;

	/* Re-verify SMMU attachment and power hold immediately before GSA_TPU_START. */
	ret = tensor_check_domain(tpu->dev, hw->smmu);
	if (ret || !pm_runtime_active(hw->smmu) || !pm_runtime_active(tpu->dev)) {
		ret = ret ? ret : -EIO;
		goto err_cleanup;
	}
	ret = tensor_tpu_smmu_translating(tpu);
	if (ret)
		goto err_cleanup;

	/*
	 * Request the mailbox IRQs before START, as Google does when it
	 * allocates the mailbox (edgetpu-mailbox-origin.c:108, 132).
	 */
	ret = tensor_kci_enable_irq(&hw->kci);
	if (ret)
		goto err_cleanup;
	ret = tensor_vii_enable_irq(&hw->vii);
	if (ret)
		goto err_cleanup;

	ret = tensor_gsa_start_locked(tpu);
	if (ret)
		goto err_cleanup;

	ret = tensor_fw_handshake(hw);
	if (ret)
		goto err_cleanup;

	ret = tensor_tpu_smmu_translating(tpu);
	if (ret)
		goto err_cleanup;

	dev_info(tpu->dev,
		 "TPU started: flavor=%u cl=%u build=%llu boot_stage=%#x shared_maps=%u\n",
		 le32_to_cpu(hw->fw_info.fw_flavor),
		 le32_to_cpu(hw->fw_info.fw_changelist),
		 le64_to_cpu(hw->fw_info.fw_build_time),
		 tensor_mbox_boot_stage(&hw->kci),
		 hw->num_shared_maps);

	release_firmware(fw);
	return 0;

err_cleanup:
	tensor_shutdown_and_unload_locked(tpu);
	release_firmware(fw);
	return ret;

err_power:
	hw->power_held = false;
release:
	release_firmware(fw);
	return ret;
}

/*
 * Get the TPU powered and its firmware running, starting it if needed. The
 * first user pays for the start. Sleeps, and not interruptibly: once GSA has
 * been asked to load or start the firmware, the outcome must be known.
 *
 * May wait for a running runtime suspend, which takes hw->lock, so the caller
 * must not hold that lock. Holding a ctx->lock is fine.
 *
 * Returns -EAGAIN during timeout recovery. Call tensor_recovery_wait() without
 * any lock held, as recovery takes the lock of each context, and try again.
 */
int tensor_tpu_pm_get(struct tensor_tpu *tpu)
{
	struct tensor_tpu_hw *hw = tpu->hw;
	int ret;

	ret = pm_runtime_resume_and_get(tpu->dev);
	if (ret < 0) {
		dev_err_ratelimited(tpu->dev, "TPU power-up failed (%d)\n", ret);
		return -ENODEV;
	}

	mutex_lock(&hw->lock);
	if (hw->dead) {
		ret = -EIO;
	} else if (hw->removing) {
		ret = -ENODEV;
	} else if (hw->recovering) {
		ret = -EAGAIN;
	} else if (!hw->fw_running) {
		ret = tensor_start_locked(tpu);
		if (ret) {
			dev_err_ratelimited(tpu->dev, "TPU start failed (%d)\n", ret);
			/* -ENOENT, for one, would read as a bad handle. */
			if (hw->dead)
				ret = -EIO;
			else if (ret != -ENOMEM)
				ret = -ENODEV;
		}
	}
	mutex_unlock(&hw->lock);

	if (ret)
		tensor_tpu_pm_put(tpu);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_tpu_pm_get);

void tensor_tpu_pm_put(struct tensor_tpu *tpu)
{
	pm_runtime_put_autosuspend(tpu->dev);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_tpu_pm_put);

/*
 * An error keeps the power on. Runtime PM gets here only without users. System
 * sleep also gets here with clients attached: their state lives in the
 * firmware and cannot be saved, so refuse to sleep rather than lose it.
 */
static int tensor_tpu_runtime_suspend(struct device *dev)
{
	struct tensor_tpu *tpu = dev_get_drvdata(dev);
	struct tensor_tpu_hw *hw = tpu->hw;
	int ret = -EBUSY;

	mutex_lock(&hw->lock);
	if (!hw->dead && !hw->recovering && !hw->active_pasid_ctxs) {
		bool running = hw->fw_running;

		ret = tensor_shutdown_and_unload_locked(tpu);
		if (ret)
			ret = -EBUSY; /* Not a runtime PM error: TPU is dead. */
		else if (running)
			dev_info(dev, "TPU stopped\n");
	}
	mutex_unlock(&hw->lock);
	return ret;
}

/* There is no resume callback: tensor_tpu_pm_get() starts the firmware. */
DEFINE_RUNTIME_DEV_PM_OPS(tensor_tpu_pm_ops, tensor_tpu_runtime_suspend, NULL, NULL);
EXPORT_SYMBOL_IF_KUNIT(tensor_tpu_pm_ops);

int tensor_tpu_hw_init(struct tensor_tpu *tpu)
{
	struct device *dev = tpu->dev;
	struct platform_device *pdev = to_platform_device(dev);
	struct tensor_tpu_hw *hw;
	struct resource *top;
	int kci_irq, vii_irq, ret;

	hw = devm_kzalloc(dev, sizeof(*hw), GFP_KERNEL);
	if (!hw)
		return -ENOMEM;
	mutex_init(&hw->lock);
	tpu->hw = hw;

	hw->smmu = tensor_supplier(dev, "iommus", DL_FLAG_PM_RUNTIME);
	if (IS_ERR(hw->smmu))
		return PTR_ERR(hw->smmu);
	ret = tensor_check_domain(dev, hw->smmu);
	if (ret)
		return ret;

	{
		struct resource smmu_res;

		ret = of_address_to_resource(hw->smmu->of_node, 0, &smmu_res);
		if (ret)
			return ret;
		if (resource_size(&smmu_res) < TENSOR_SMMU_GBPA + sizeof(u32))
			return -EINVAL;
		/*
		 * Platform domain attachment can already have powered the TPU.
		 * Mapping the registers does not start firmware or read them.
		 */
		hw->smmu_base = devm_ioremap(dev, smmu_res.start,
					     resource_size(&smmu_res));
		if (!hw->smmu_base)
			return -ENOMEM;
	}

	hw->gsa = tensor_supplier(dev, "gsa-device", 0);
	if (IS_ERR(hw->gsa))
		return PTR_ERR(hw->gsa);

	top = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!top || resource_size(top) < TPU_MBOX_VII_OFFSET + TPU_MBOX_STRIDE)
		return -EINVAL;
	hw->regs = devm_ioremap_resource(dev, top);
	if (IS_ERR(hw->regs))
		return PTR_ERR(hw->regs);

	kci_irq = platform_get_irq(pdev, TPU_MBOX_KCI_INDEX);
	if (kci_irq < 0)
		return kci_irq;
	vii_irq = platform_get_irq(pdev, TPU_MBOX_VII_INDEX);
	if (vii_irq < 0)
		return vii_irq;

	tensor_mbox_init(&hw->kci, dev, hw->regs + TPU_MBOX_KCI_OFFSET,
			 kci_irq, TPU_KCI_QUEUE_SIZE,
			 sizeof(struct tensor_kci_cmd),
			 sizeof(struct tensor_kci_resp));
	tensor_mbox_init(&hw->vii, dev, hw->regs + TPU_MBOX_VII_OFFSET,
			 vii_irq, TPU_VII_QUEUE_SIZE,
			 sizeof(struct tensor_vii_cmd),
			 sizeof(struct tensor_vii_resp));

	pm_runtime_set_autosuspend_delay(dev, TPU_AUTOSUSPEND_MS);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_enable(dev);
	return 0;
}

void tensor_tpu_hw_fini(struct tensor_tpu *tpu)
{
	struct tensor_tpu_hw *hw = tpu->hw;

	/* Stops the TPU if the autosuspend timer has not done so yet. */
	pm_runtime_dont_use_autosuspend(tpu->dev);
	if (!pm_runtime_force_suspend(tpu->dev))
		return;

	tensor_recovery_stop(tpu);
	mutex_lock(&hw->lock);
	tensor_tpu_mark_dead_locked(tpu, "TPU still in use at unbind");
	mutex_unlock(&hw->lock);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_tpu_hw_fini);
