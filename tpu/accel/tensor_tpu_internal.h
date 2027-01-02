/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Internal firmware layout structures of the Tensor G5 TPU driver, shared
 * with the KUnit tests.
 */
#ifndef TENSOR_TPU_INTERNAL_H
#define TENSOR_TPU_INTERNAL_H

#include <linux/gsa/gsa_tpu.h>
#include <linux/types.h>

#include <linux/bits.h>
#include <linux/sizes.h>

#include <linux/interrupt.h>
#include "tensor_tpu.h"

#define TPU_FW_NAME			"google/edgetpu-buenos.fw"
#define TPU_FW_MAGIC			0x46555054
#define TPU_FW_HDR_SIZE_4K		SZ_4K
#define TPU_FW_HDR_SIZE_PQ		(5 * SZ_4K)
#define TPU_FW_MIN_SIZE			TPU_FW_HDR_SIZE_PQ
#define TPU_IREMAP_BASE			0x10000000U
#define TPU_DEFAULT_FW_SIZE		SZ_1M
#define TPU_DEFAULT_SHARED_SIZE		SZ_1M
#define TPU_DEFAULT_TELEMETRY_CORES	2
#define TPU_MAX_TELEMETRY_BUFFERS	4
#define TPU_DEFAULT_LOG_SIZE		(16 * SZ_4K)
#define TPU_DEFAULT_TRACE_SIZE		(64 * SZ_4K)
#define TPU_KCI_BOUNCE_SIZE		SZ_4K

#define TPU_IMG_CFG_MAX_IOMMU_MAPS	18
#define TPU_IMG_CFG_MAX_NS_MAPS		5
#define TPU_IMG_CFG_ADDR_MASK		(~0xfffU)
#define TPU_IMG_CFG_SIZE_4K_BIT		BIT(11)
#define TPU_IMG_CFG_SIZE_MASK		0x7ffU
#define TPU_IMG_CFG_MAP_MMIO		BIT(0)
#define TPU_IMG_CFG_MAP_SHARED		BIT(1)
#define TPU_IMG_CFG_MAP_36BIT		BIT(3)

/* Full 256-byte struct gcip_image_config from gcip-image-config.h:56-86. */
struct tensor_image_config {
	__le32 carveout_base;
	__le32 firmware_base;
	__le32 firmware_size;
	__le32 versions[4];
	__le32 config_version;
	__le32 privilege;
	__le32 secure_data_start;
	__le32 secure_data_size;
	__le32 num_iommu_mappings;
	__le32 iommu_mappings[TPU_IMG_CFG_MAX_IOMMU_MAPS][2];
	u8 mapping_offsets;
	u8 reserved[3];
	__le32 shared_data_iova;
	__le32 telemetry_buffer_config;
	__le32 sanitizer_config;
	__le32 protected_regions[3];
	__le32 secure_telemetry_start;
	__le32 shared_data_start;
	__le32 shared_data_size;
	__le32 num_ns_iommu_mappings;
	__le32 ns_iommu_mappings[TPU_IMG_CFG_MAX_NS_MAPS];
} __packed;
static_assert(sizeof(struct tensor_image_config) == 256);

struct tensor_common_sub_header {
	__le32 magic;
	__le32 rollback_info;
	__le32 delegate_rollback_info;
	__le32 length;
	u8 flags[40];
	u8 body_hash[64];
	u8 chip_id[20];
	u8 auth_config[256];
	struct tensor_image_config config;
} __packed;
static_assert(sizeof(struct tensor_common_sub_header) == 652);

struct tensor_rdo_header {
	__le32 version;
	u8 signatures[4 * 512 + 96];
	struct tensor_common_sub_header sub_header;
} __packed;
static_assert(offsetof(struct tensor_rdo_header, sub_header) == 0x864);

struct tensor_pq_header {
	__le32 version;
	u8 signatures[4 * 512 + 2 * 7856 + 2 * 60 + 96];
	struct tensor_common_sub_header sub_header;
} __packed;
static_assert(offsetof(struct tensor_pq_header, sub_header) == 0x463c);

struct tensor_legacy_header {
	u8 signatures[2 * 512];
	__le32 magic;
	__le32 generation;
	__le32 rollback_info;
	__le32 length;
	u8 flags[16];
	union {
		struct {
			u8 body_hash[32];
			u8 chip_id[32];
			u8 auth_config[256];
			struct tensor_image_config config;
		} __packed gen1;
		struct {
			u8 body_hash[64];
			u8 chip_id[32];
			u8 auth_config[256];
			struct tensor_image_config config;
		} __packed gen2;
	};
} __packed;
static_assert(offsetof(struct tensor_legacy_header, magic) == 0x400);

struct tensor_ns_map {
	dma_addr_t daddr;
	size_t size;
	size_t nr_pages;
	struct page **pages;
};

struct tensor_shared_map {
	dma_addr_t daddr;
	phys_addr_t paddr;
	size_t size;
	bool mmio;
};

struct tensor_fw_layout {
	const struct tensor_image_config *cfg;
	size_t hdr_size;
	phys_addr_t fw_paddr;
	size_t fw_region_size;
	phys_addr_t shared_paddr;
	dma_addr_t shared_daddr;
	size_t shared_size;
	u32 num_telemetry;
	size_t log_size;
	size_t trace_size;
	size_t pool_offset;
};

struct tensor_tpu_hw {
	/* Serializes power, firmware lifecycle, mappings, and IRQ state. */
	struct mutex lock;
	struct device *smmu;
	struct device *gsa;
	void __iomem *regs;
	struct tensor_tpu_mbox kci;
	struct tensor_tpu_mbox vii;

	/* Shared data region & telemetry (valid while running). */
	void *shared_vaddr;
	phys_addr_t shared_paddr;
	dma_addr_t shared_daddr;
	size_t shared_size;
	struct gen_pool *iremap_pool;
	void *iremap_base_vaddr;
	dma_addr_t iremap_base_daddr;
	size_t iremap_size;
	void *kci_cmd_vaddr;
	void *kci_resp_vaddr;
	void *vii_cmd_vaddr;
	void *vii_resp_vaddr;
	dma_addr_t log0_daddr;
	u32 log0_size;
	dma_addr_t trace0_daddr;
	u32 trace0_size;
	void *kci_bounce_vaddr;
	dma_addr_t kci_bounce_daddr;

	/* Parsed firmware IOMMU mappings. */
	struct tensor_ns_map ns_maps[TPU_IMG_CFG_MAX_NS_MAPS];
	u32 num_ns_maps;
	struct tensor_shared_map shared_maps[TPU_IMG_CFG_MAX_IOMMU_MAPS];
	u32 num_shared_maps;

	/* A timed-out authentication can still be consuming this allocation. */
	void *retained_header;
	dma_addr_t retained_header_dma;

	/* Lifecycle state. */
	unsigned int active_pasid_ctxs;
	unsigned long enabled_pasids;
	bool power_held;
	bool fw_loaded;
	bool fw_running;
	bool shutdown_uncertain;
	void __iomem *smmu_base;
	bool dead;
	bool recovering;
	bool removing;
	unsigned int reset_count; /* lifetime limit: never replenished */
	struct tensor_fw_info fw_info;
};

int tensor_iommu_map(struct iommu_domain *domain, unsigned long iova,
		     phys_addr_t paddr, size_t size, int prot, gfp_t gfp);
size_t tensor_iommu_unmap(struct iommu_domain *domain, unsigned long iova,
			  size_t size);
struct drm_gem_shmem_object;
int tensor_map_bo(struct tensor_ctx *ctx, struct drm_gem_shmem_object *bo, u64 *iova);
int tensor_unmap_bo(struct tensor_ctx *ctx, u64 iova);
int tensor_unmap_all(struct tensor_ctx *ctx);
int tensor_buffers_to_device(struct tensor_ctx *ctx);
void tensor_buffers_to_cpu(struct tensor_ctx *ctx);
#if IS_ENABLED(CONFIG_KUNIT)
struct sg_table;
int tensor_dma_map(struct device *dev, struct sg_table *sgt);
void tensor_dma_unmap(struct device *dev, struct sg_table *sgt);
#endif
bool tensor_bo_mapped(struct tensor_ctx *ctx, struct drm_gem_shmem_object *bo);
void tensor_ctx_quarantine_locked(struct tensor_ctx *ctx);
int tensor_vii_publish(struct tensor_tpu_mbox *mb, u32 pasid,
		       struct tensor_vii_cmd *cmd, struct tensor_job *job);
int tensor_vii_wait(struct tensor_ctx *ctx, struct tensor_job *job, long timeout);
struct dma_fence *tensor_fence_create(struct tensor_ctx *ctx);
int tensor_tpu_smmu_translating(struct tensor_tpu *tpu);
void tensor_tpu_mark_dead_locked(struct tensor_tpu *tpu, const char *why);
void tensor_mbox_quiesce(struct tensor_tpu_mbox *mb, bool write_csr);
#define TENSOR_RESET_LIMIT 3
void tensor_recovery_init(struct tensor_tpu *tpu);
void tensor_recovery_stop(struct tensor_tpu *tpu);
void tensor_recover_locked(struct tensor_ctx *guilty);
void tensor_recovery_run(struct tensor_tpu *tpu);
void tensor_recovery_queue(struct tensor_tpu *tpu);
void tensor_recovery_wait(struct tensor_tpu *tpu);
void tensor_ctx_reset_locked(struct tensor_ctx *ctx);
int tensor_gsa_cmd(struct device *gsa, enum gsa_tpu_cmd cmd);
int tensor_gsa_unload(struct device *gsa);
int tensor_shutdown_and_unload_locked(struct tensor_tpu *tpu);
int tensor_iremap_alloc(struct tensor_tpu_hw *hw, size_t size,
			void **vaddr, dma_addr_t *daddr);
void tensor_iremap_free(struct tensor_tpu_hw *hw, void *vaddr, size_t size);

#if IS_ENABLED(CONFIG_KUNIT)

struct firmware;
struct drm_syncobj;
struct iosys_map;
int tensor_submit_vii(struct tensor_ctx *ctx, struct drm_gem_shmem_object *cmd_bo,
		      struct drm_gem_shmem_object *resp_bo, const void *bytes,
		      u32 size, struct drm_syncobj *sync, struct iosys_map *output,
		      u64 offset, long timeout);
int tensor_ctx_attach_domain_hw_locked(struct tensor_ctx *ctx);
int tensor_window(struct device *dev, u64 *start, u64 *end);
int tensor_ioctl_map(struct drm_device *drm, void *data, struct drm_file *file);
int tensor_ioctl_unmap(struct drm_device *drm, void *data, struct drm_file *file);
irqreturn_t tensor_vii_irq_handler(int irq, void *data);
void *tensor_header_alloc(struct device *gsa, size_t size, dma_addr_t *addr);
void tensor_header_free(struct device *gsa, size_t size, void *header, dma_addr_t addr);
void tensor_pin_module(void);
int tensor_gsa_load(struct device *gsa, dma_addr_t meta, phys_addr_t body);
int tensor_gsa_load_pq(struct device *gsa, dma_addr_t meta, phys_addr_t body,
		       size_t len);
void *tensor_memremap(phys_addr_t paddr, size_t size, unsigned long flags);
void tensor_memunmap(void *vaddr);
const struct tensor_image_config *
tensor_parse_header(const u8 *data, size_t size, size_t *hdr_size);
int tensor_check_fw_iovas(const struct tensor_fw_layout *lay,
			  const struct list_head *regions);
int tensor_gsa_load_image(struct tensor_tpu *tpu, const struct firmware *fw,
			  const struct tensor_fw_layout *lay);
void tensor_teardown_shared(struct tensor_tpu_hw *hw, bool write_csr);
int circ_count(u32 head, u32 tail, u32 size);
int tensor_gsa_start_locked(struct tensor_tpu *tpu);
int tensor_get_firmware(struct tensor_tpu *tpu, const struct firmware **fw,
			struct tensor_fw_layout *lay);
int tensor_check_domain(struct device *dev, struct device *smmu);
int tensor_install_image_mappings(struct tensor_tpu *tpu,
				  const struct tensor_image_config *cfg);
int tensor_fw_handshake(struct tensor_tpu_hw *hw);
int tensor_setup_shared_and_queues(struct tensor_tpu *tpu,
				   const struct tensor_fw_layout *lay);
int tensor_mbox_program(struct tensor_tpu_mbox *mb, void *cmd_vaddr,
			dma_addr_t cmd_daddr, void *resp_vaddr,
			dma_addr_t resp_daddr, bool set_kci_iface_ver);
struct iommu_domain *tensor_iommu_domain_alloc(struct device *dev);
void tensor_iommu_domain_free(struct iommu_domain *domain);
int tensor_iommu_attach_pasid(struct iommu_domain *domain, struct device *dev,
			      ioasid_t pasid,
			      struct iommu_attach_handle *handle);
void tensor_iommu_detach_pasid(struct iommu_domain *domain, struct device *dev,
			       ioasid_t pasid);
int tensor_vmbox_alloc_kci(struct tensor_tpu_mbox *mb, void *buf_vaddr,
			   dma_addr_t buf_daddr, u32 pasid, u8 vcid,
			   bool first_open, bool first_party);
int tensor_vmbox_release_kci(struct tensor_tpu_mbox *mb, void *buf_vaddr,
			     dma_addr_t buf_daddr, u32 pasid);
#endif

#endif
