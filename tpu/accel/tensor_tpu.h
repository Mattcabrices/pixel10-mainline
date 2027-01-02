/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TENSOR_TPU_H
#define TENSOR_TPU_H

#include <linux/bitmap.h>
#include <linux/completion.h>
#include <linux/iommu.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include <drm/drm_device.h>
#include <drm/drm_file.h>

#define TPU_MBOX_BASE			0xc000
#define TPU_MBOX_STRIDE			0x2000
#define TPU_MBOX_KCI_INDEX		0
#define TPU_MBOX_VII_INDEX		1
#define TPU_MBOX_KCI_OFFSET		(TPU_MBOX_BASE + TPU_MBOX_KCI_INDEX * TPU_MBOX_STRIDE)
#define TPU_MBOX_VII_OFFSET		(TPU_MBOX_BASE + TPU_MBOX_VII_INDEX * TPU_MBOX_STRIDE)

#define TPU_CIRC_QUEUE_WRAP_BIT		BIT(10)
#define TPU_CIRC_QUEUE_MAX_SIZE		(TPU_CIRC_QUEUE_WRAP_BIT - 1)
#define TPU_KCI_QUEUE_SIZE		TPU_CIRC_QUEUE_MAX_SIZE
#define TPU_VII_CREDITS_PER_CLIENT	16
#define TPU_MAX_CLIENTS			16
#define TPU_MAX_VCIDS			TPU_MAX_CLIENTS
#define TPU_PASID_MIN			1U
#define TPU_PASID_MAX			15U
#define TPU_VII_QUEUE_SIZE		(TPU_MAX_CLIENTS * TPU_VII_CREDITS_PER_CLIENT)
#define TPU_POOL_GRANULE		64

#define TPU_KCI_CODE_MAP_LOG_BUFFER	2
#define TPU_KCI_CODE_MAP_TRACE_BUFFER	5
#define TPU_KCI_CODE_EXCHANGE_INFO	11
#define TPU_KCI_CODE_ALLOCATE_VMBOX	15
#define TPU_KCI_CODE_RELEASE_VMBOX	16
#define TPU_KCI_REVERSE_FLAG		BIT_ULL(63)
#define TPU_KCI_DRIVER_IFACE_VER	1

/* Wire formats matching Google GCIP KCI, telemetry, and Litebuf VII. */
struct tensor_kci_cmd {
	__le64 seq;
	__le16 code;
	__le16 reserved[3];
	__le64 dma_addr;
	__le32 dma_size;
	__le32 dma_flags;
} __packed;
static_assert(sizeof(struct tensor_kci_cmd) == 32);

struct tensor_kci_resp {
	__le64 seq;
	__le16 code;
	__le16 rkci_value1;
	__le32 retval;
} __packed;
static_assert(sizeof(struct tensor_kci_resp) == 16);

struct tensor_fw_info {
	__le64 fw_build_time;
	__le32 fw_flavor;
	__le32 fw_changelist;
	__le32 spare[10];
} __packed;
static_assert(sizeof(struct tensor_fw_info) == 56);

struct tensor_kci_alloc_vmbox {
	__le32 client_id;
	u8 reserved_num_cores;
	u8 slice_index;
	u8 first_open;
	u8 first_party;
	u8 reserved[56];
} __packed;
static_assert(sizeof(struct tensor_kci_alloc_vmbox) == 64);

struct tensor_kci_release_vmbox {
	__le32 client_id;
	u8 reserved[60];
} __packed;
static_assert(sizeof(struct tensor_kci_release_vmbox) == 64);

struct tensor_vii_cmd {
	u8 payload[96];
	u8 reserved_0[16];
	__le32 seq;
	__le32 client_id;
	__le32 additional_info_addr;
	__le16 additional_info_size;
	u8 type;
	u8 reserved_1;
} __packed;
static_assert(sizeof(struct tensor_vii_cmd) == 128);

struct tensor_vii_resp {
	u8 payload[48];
	u8 reserved_0[4];
	__le32 seq;
	__le32 client_id;
	__le16 code;
	u8 type;
	u8 reserved_1;
} __packed;
static_assert(sizeof(struct tensor_vii_resp) == 64);

struct tensor_telemetry_hdr {
	__le32 head;
	__le32 size;
	__le32 reserved0[14];
	__le32 tail;
	__le32 entries_dropped;
	__le32 reserved1[14];
} __packed;
static_assert(sizeof(struct tensor_telemetry_hdr) == 128);

struct tensor_job {
	struct completion done;
	struct tensor_vii_resp response;
	u32 seq;
	int error; /* protected by the VII mailbox lock */
};

struct tensor_tpu_mbox {
	/* One pending VII command per PASID, protected by lock. */
	struct tensor_job *pending[TPU_PASID_MAX + 1];
	struct device *dev;
	void __iomem *base;
	int irq;
	bool irq_requested;
	bool enabled;
	u32 queue_size;
	u32 cmd_elem_size;
	u32 resp_elem_size;
	void *cmd_vaddr;
	dma_addr_t cmd_daddr;
	void *resp_vaddr;
	dma_addr_t resp_daddr;
	u32 cmd_tail;
	u32 resp_head;
	/* Protects mailbox CSRs, ring indices, and in-flight KCI state. */
	spinlock_t lock;

	/* Synchronous KCI request state (unused on VII). */
	struct mutex kci_lock;
	u64 next_seq;
	bool inflight;
	bool inflight_done;
	bool protocol_error;
	u64 inflight_seq;
	struct tensor_kci_resp inflight_resp;
	struct completion resp_done;
};

struct tensor_tpu_hw;
struct tensor_tpu;

struct tensor_ctx {
	struct tensor_tpu *tpu;
	struct kref refcount;
	/* Serializes context teardown and lazy hardware attachment. */
	struct mutex lock;
	struct list_head node;
	struct list_head mappings;
	u64 fence_context;
	u64 fence_seqno;
	int vcid;
	u32 pasid;
	struct iommu_domain *domain;
	struct iommu_attach_handle attach_handle;
	u32 num_shared_mapped;
	bool domain_attached;
	bool vmbox_active;	/* holds a tensor_tpu_pm_get() reference */
	struct completion idle;
	int reset_error; /* READ/WRITE_ONCE; permanent until close */
	void *retained_cmd_vaddr;
	size_t retained_cmd_size;
	bool job_inflight;
	bool submitted;
	bool vmbox_opened_once;
	bool closing;
#if IS_ENABLED(CONFIG_KUNIT)
	bool close_locked;
#endif
	bool in_list;
	bool quarantined;
};

struct tensor_tpu {
	struct drm_device drm;
	struct device *dev;
	struct tensor_tpu_hw *hw;

	/* Leaf lock protecting ctx_list, vcid/pasid bitmaps, and unplugging. */
	struct mutex ctx_lock;
	struct list_head ctx_list;
	DECLARE_BITMAP(vcid_bitmap, TPU_MAX_VCIDS);
	DECLARE_BITMAP(pasid_bitmap, TPU_PASID_MAX + 1);
	bool unplugging;
	struct work_struct recovery_work;
	struct tensor_ctx *reset_ctxs[TPU_MAX_VCIDS];
	unsigned int num_reset_ctxs;
};

void tensor_tpu_ctx_init(struct tensor_tpu *tpu);
struct tensor_ctx *tensor_ctx_create(struct tensor_tpu *tpu);
void tensor_ctx_get(struct tensor_ctx *ctx);
void tensor_ctx_put(struct tensor_ctx *ctx);
void tensor_ctx_close(struct tensor_ctx *ctx);
void tensor_ctx_fini_all(struct tensor_tpu *tpu);
int tensor_ctx_ensure_domain(struct tensor_ctx *ctx);
int tensor_ctx_activate(struct tensor_ctx *ctx);

int tensor_tpu_hw_init(struct tensor_tpu *tpu);
void tensor_tpu_hw_fini(struct tensor_tpu *tpu);
int tensor_tpu_pm_get(struct tensor_tpu *tpu);
void tensor_tpu_pm_put(struct tensor_tpu *tpu);
extern const struct dev_pm_ops tensor_tpu_pm_ops;

int tensor_ioctl_submit_v2(struct drm_device *drm, void *data, struct drm_file *file);
int tensor_ioctl_mmap_offset(struct drm_device *drm, void *data,
			     struct drm_file *file);

void tensor_mbox_init(struct tensor_tpu_mbox *mb, struct device *dev,
		      void __iomem *base, int irq, u32 queue_size,
		      u32 cmd_elem_size, u32 resp_elem_size);
int tensor_mbox_program(struct tensor_tpu_mbox *mb, void *cmd_vaddr,
			dma_addr_t cmd_daddr, void *resp_vaddr,
			dma_addr_t resp_daddr, bool set_kci_iface_ver);
void tensor_mbox_teardown(struct tensor_tpu_mbox *mb, bool write_csr);
u32 tensor_mbox_resp_doorbell_status(const struct tensor_tpu_mbox *mb);
u32 tensor_mbox_boot_stage(const struct tensor_tpu_mbox *mb);
int tensor_kci_enable_irq(struct tensor_tpu_mbox *mb);
void tensor_kci_disable_irq(struct tensor_tpu_mbox *mb);
int tensor_vii_enable_irq(struct tensor_tpu_mbox *mb);
void tensor_vii_disable_irq(struct tensor_tpu_mbox *mb);
int tensor_kci_send(struct tensor_tpu_mbox *mb, u16 code, dma_addr_t dma_addr,
		    u32 dma_size, u32 dma_flags, struct tensor_kci_resp *out);
int tensor_kci_exchange_info(struct tensor_tpu_mbox *mb, void *buf_vaddr,
			     dma_addr_t buf_daddr, struct tensor_fw_info *info);
int tensor_kci_map_telemetry(struct tensor_tpu_mbox *mb, u16 code,
			     dma_addr_t buf_daddr, u32 buf_size);
int tensor_kci_alloc_vmbox(struct tensor_tpu_mbox *mb, void *buf_vaddr,
			   dma_addr_t buf_daddr, u32 pasid, u8 vcid,
			   bool first_open, bool first_party);
int tensor_kci_release_vmbox(struct tensor_tpu_mbox *mb, void *buf_vaddr,
			     dma_addr_t buf_daddr, u32 pasid);

#if IS_ENABLED(CONFIG_KUNIT)
int circ_count(u32 head, u32 tail, u32 size);
void tensor_mbox_init(struct tensor_tpu_mbox *mb, struct device *dev,
		      void __iomem *base, int irq, u32 queue_size,
		      u32 cmd_elem_size, u32 resp_elem_size);
#endif

#endif
