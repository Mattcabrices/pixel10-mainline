// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the Tensor G5 TPU driver with a fake GSA and fake
 * carveout memory. The tests call driver functions exported only for
 * KUnit and redirect the GSA wrappers to the fake GSA.
 *
 * AI tools were used to write this file.
 */
#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/delay.h>
#include <linux/dma-fence.h>
#include <linux/dma-mapping.h>
#include <linux/genalloc.h>
#include <linux/iosys-map.h>
#include <linux/irq.h>
#include <linux/kthread.h>
#include <linux/random.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/vmalloc.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_syncobj.h>
#include <drm/tensor_tpu_drm.h>

#include <linux/gsa/gsa_tpu.h>
#include <linux/firmware.h>
#include <linux/io.h>

#include "tensor_tpu_internal.h"

#define FAKE_MEM_SIZE	(4 * SZ_1M)
#define FAKE_LOG_MAX	32

struct fake_gsa {
	int state;
	int load_ret;
	int state_after_load;	/* state reported after a successful load, or -1 */
	bool loaded_once;
	int start_ret;
	int start_state_after;
	int shutdown_ret;
	int state_after_shutdown;
	bool shutdown_seen;
	int unload_ret;
	struct completion *shutdown_entered;
	struct completion *shutdown_continue;
	int timeout_cmd;	/* command that times out, or -1 */
	bool timeout_get_state;
	enum gsa_tpu_cmd log[FAKE_LOG_MAX];
	unsigned int log_len;
	unsigned int loads;
	unsigned int unloads;
	unsigned int header_allocs;
	unsigned int header_frees;
	unsigned int pins;
	unsigned int starts;
	unsigned int cmds;
	int fw_ret;
	int handshake_ret;
	void *header;
};

static struct fake_gsa fake;

/* Power domain shared by the TPU and its SMMU, used by the power tests. */
static struct {
	struct generic_pm_domain genpd;
	struct kunit *test;
	struct device *smmu;
	void __iomem *smmu_regs;
	bool in_use;
	bool powered;
	bool smmu_broken;	/* SMMU does not translate after power-up */
	unsigned int offs;
	unsigned int bad;	/* broken safety rules */
} fake_pm;

static void fake_pm_need_power(void)
{
	if (fake_pm.in_use && !fake_pm.powered)
		fake_pm.bad++;
}
static void *fake_mem;
static phys_addr_t fake_base;

#define FAKE_IOMMU_MAX_DOMAINS	32
#define FAKE_IOMMU_MAX_MAPS	64

struct fake_iommu_map_rec {
	struct iommu_domain *domain;
	unsigned long iova;
	phys_addr_t paddr;
	size_t size;
	int prot;
	bool active;
};

struct fake_iommu_state {
	struct iommu_domain domains[FAKE_IOMMU_MAX_DOMAINS];
	unsigned int next_domain;
	unsigned int active_domains;
	unsigned int alloc_calls;
	unsigned int free_calls;
	unsigned int attach_calls;
	unsigned int detach_calls;
	unsigned int map_calls;
	unsigned int unmap_calls;
	unsigned int detach_at_first_unmap;
	bool saw_pasid_zero;
	unsigned long attached_pasids;
	struct iommu_domain *pasid_domain[TPU_PASID_MAX + 1];
	struct fake_iommu_map_rec maps[FAKE_IOMMU_MAX_MAPS];
	unsigned int num_maps;
	unsigned int fail_alloc_at;
	unsigned int fail_map_at;
	unsigned int fail_unmap_at;
	unsigned int fail_attach_at;
	void *smmu_to_break;
};

static struct fake_iommu_state fake_iommu;
static struct {
	unsigned int maps;
	unsigned int unmaps;
	unsigned int fail_at;
	size_t bytes;
	struct tensor_tpu_mbox *mb;
	u32 tail_at_map;
} fake_dma;

static int fake_dma_map(struct device *dev, struct sg_table *sgt)
{
	struct scatterlist *sg;
	unsigned int i;

	fake_dma.maps++;
	if (fake_dma.mb)
		fake_dma.tail_at_map = READ_ONCE(fake_dma.mb->cmd_tail);
	if (fake_dma.maps == fake_dma.fail_at)
		return -ENOMEM;
	for_each_sgtable_sg(sgt, sg, i)
		fake_dma.bytes += sg->length;
	return 0;
}

static void fake_dma_unmap(struct device *dev, struct sg_table *sgt)
{
	fake_dma.unmaps++;
}

struct fake_vmbox_state {
	int alloc_ret;
	int release_ret;
	unsigned int alloc_calls;
	unsigned int release_calls;
	u32 last_alloc_pasid;
	u8 last_alloc_vcid;
	bool last_alloc_first_open;
	u32 last_release_pasid;
	unsigned int detach_at_last_release;
};

static struct fake_vmbox_state fake_vmbox;

static int fake_vmbox_alloc_kci(struct tensor_tpu_mbox *mb, void *buf_vaddr,
				dma_addr_t buf_daddr, u32 pasid, u8 vcid,
				bool first_open, bool first_party)
{
	fake_vmbox.alloc_calls++;
	fake_vmbox.last_alloc_pasid = pasid;
	fake_vmbox.last_alloc_vcid = vcid;
	fake_vmbox.last_alloc_first_open = first_open;
	return fake_vmbox.alloc_ret;
}

static int fake_vmbox_release_kci(struct tensor_tpu_mbox *mb, void *buf_vaddr,
				  dma_addr_t buf_daddr, u32 pasid)
{
	fake_vmbox.release_calls++;
	fake_vmbox.last_release_pasid = pasid;
	fake_vmbox.detach_at_last_release = fake_iommu.detach_calls;
	return fake_vmbox.release_ret;
}

static struct iommu_domain *fake_iommu_domain_alloc(struct device *dev)
{
	fake_iommu.alloc_calls++;
	if (fake_iommu.fail_alloc_at &&
	    fake_iommu.alloc_calls == fake_iommu.fail_alloc_at)
		return ERR_PTR(-ENOMEM);
	if (fake_iommu.next_domain >= FAKE_IOMMU_MAX_DOMAINS)
		return ERR_PTR(-ENOMEM);
	fake_iommu.active_domains++;
	return &fake_iommu.domains[fake_iommu.next_domain++];
}

static void fake_iommu_domain_free(struct iommu_domain *domain)
{
	fake_iommu.free_calls++;
	if (fake_iommu.active_domains)
		fake_iommu.active_domains--;
}

static int fake_iommu_attach_pasid(struct iommu_domain *domain,
				   struct device *dev, ioasid_t pasid,
				   struct iommu_attach_handle *handle)
{
	fake_iommu.attach_calls++;
	if (pasid == 0)
		fake_iommu.saw_pasid_zero = true;
	if (fake_iommu.fail_attach_at &&
	    fake_iommu.attach_calls == fake_iommu.fail_attach_at)
		return -ENODEV;
	if (pasid <= TPU_PASID_MAX) {
		if (test_and_set_bit(pasid, &fake_iommu.attached_pasids))
			return -EBUSY;
		fake_iommu.pasid_domain[pasid] = domain;
	}
	if (fake_iommu.smmu_to_break)
		writel(0, (u8 __iomem *)fake_iommu.smmu_to_break + 0x24);
	return 0;
}

static void fake_iommu_detach_pasid(struct iommu_domain *domain,
				    struct device *dev, ioasid_t pasid)
{
	fake_iommu.detach_calls++;
	if (pasid <= TPU_PASID_MAX) {
		clear_bit(pasid, &fake_iommu.attached_pasids);
		fake_iommu.pasid_domain[pasid] = NULL;
	}
}

static int fake_iommu_map(struct iommu_domain *domain, unsigned long iova,
			  phys_addr_t paddr, size_t size, int prot, gfp_t gfp)
{
	fake_iommu.map_calls++;
	if (fake_iommu.fail_map_at &&
	    fake_iommu.map_calls == fake_iommu.fail_map_at)
		return -ENOMEM;
	if (fake_iommu.num_maps < FAKE_IOMMU_MAX_MAPS) {
		fake_iommu.maps[fake_iommu.num_maps++] = (struct fake_iommu_map_rec){
			.domain = domain,
			.iova = iova,
			.paddr = paddr,
			.size = size,
			.prot = prot,
			.active = true,
		};
	}
	return 0;
}

static size_t fake_iommu_unmap(struct iommu_domain *domain, unsigned long iova,
			       size_t size)
{
	unsigned int i;

	fake_iommu.unmap_calls++;
	if (fake_iommu.unmap_calls == 1)
		fake_iommu.detach_at_first_unmap = fake_iommu.detach_calls;
	if (fake_iommu.fail_unmap_at &&
	    fake_iommu.unmap_calls == fake_iommu.fail_unmap_at)
		return 0;
	for (i = fake_iommu.num_maps; i > 0; i--) {
		struct fake_iommu_map_rec *r = &fake_iommu.maps[i - 1];

		if (r->active && r->domain == domain && r->iova == iova &&
		    r->size == size) {
			r->active = false;
			return size;
		}
	}
	return 0;
}

static unsigned int fake_iommu_active_maps(void)
{
	unsigned int i, n = 0;

	for (i = 0; i < fake_iommu.num_maps; i++)
		if (fake_iommu.maps[i].active)
			n++;
	return n;
}

static void *fake_header_alloc(struct device *gsa, size_t size, dma_addr_t *addr)
{
	fake.header_allocs++;
	*addr = 0x8000;
	fake.header = kunit_kzalloc(kunit_get_current_test(), size, GFP_KERNEL);
	return fake.header;
}

static void fake_header_free(struct device *gsa, size_t size, void *header, dma_addr_t addr)
{
	fake.header_frees++;
}

static void fake_pin_module(void)
{
	fake.pins++;
}

static void fake_log(enum gsa_tpu_cmd cmd)
{
	if (fake.log_len < FAKE_LOG_MAX)
		fake.log[fake.log_len++] = cmd;
}

static int fake_gsa_cmd(struct device *gsa, enum gsa_tpu_cmd cmd)
{
	fake_log(cmd);
	fake.cmds++;
	fake_pm_need_power();
	if (cmd == GSA_TPU_START) {
		fake.starts++;
		if (fake_pm.in_use && readl(fake_pm.smmu_regs + 0x20) != 1)
			fake_pm.bad++;
	}
	if (fake.timeout_cmd == cmd)
		return -ETIMEDOUT;
	switch (cmd) {
	case GSA_TPU_GET_STATE:
		if (fake.shutdown_seen && fake.state_after_shutdown >= 0)
			return fake.state_after_shutdown;
		if (fake.timeout_get_state)
			return -ETIMEDOUT;
		if (fake.loaded_once && fake.state_after_load >= 0)
			return fake.state_after_load;
		return fake.state;
	case GSA_TPU_START:
		if (fake.start_ret == GSA_TPU_STATE_RUNNING)
			fake.state = GSA_TPU_STATE_RUNNING;
		else if (fake.start_state_after >= 0)
			fake.state = fake.start_state_after;
		return fake.start_ret;
	case GSA_TPU_SHUTDOWN:
		fake.shutdown_seen = true;
		if (fake.shutdown_entered) {
			complete(fake.shutdown_entered);
			if (!wait_for_completion_timeout(fake.shutdown_continue,
							 msecs_to_jiffies(3000)))
				return -ETIMEDOUT;
		}
		if (fake.shutdown_ret)
			return fake.shutdown_ret;
		fake.state = GSA_TPU_STATE_LOADED;
		return fake.state;
	default:
		return -EINVAL;
	}
}

static int fake_gsa_load(struct device *gsa, dma_addr_t meta, phys_addr_t body)
{
	fake.loads++;
	fake_pm_need_power();
	if (fake.load_ret == -ETIMEDOUT)
		return -ETIMEDOUT;
	if (fake.load_ret)
		return fake.load_ret;
	fake.state = GSA_TPU_STATE_LOADED;
	fake.loaded_once = true;
	return 0;
}

static int fake_gsa_load_pq(struct device *gsa, dma_addr_t meta,
			    phys_addr_t body, size_t len)
{
	return fake_gsa_load(gsa, meta, body);
}

static int fake_gsa_unload(struct device *gsa)
{
	fake.unloads++;
	if (fake.unload_ret)
		return fake.unload_ret;
	fake_pm_need_power();
	fake.state = GSA_TPU_STATE_INACTIVE;
	return 0;
}

static void *fake_memremap(phys_addr_t paddr, size_t size, unsigned long flags)
{
	if (!fake_mem || paddr < fake_base || size > FAKE_MEM_SIZE ||
	    paddr - fake_base > FAKE_MEM_SIZE - size)
		return NULL;
	return (u8 *)fake_mem + (paddr - fake_base);
}

static void fake_pm_need_ref(void);

static void fake_memunmap(void *vaddr)
{
	fake_pm_need_ref();
}

static unsigned int fake_count_cmd(enum gsa_tpu_cmd cmd)
{
	unsigned int i, n = 0;

	for (i = 0; i < fake.log_len; i++)
		if (fake.log[i] == cmd)
			n++;
	return n;
}

struct tensor_test_ctx {
	struct tensor_tpu tpu;
	struct tensor_tpu_hw hw;
	struct firmware fw;
	struct tensor_fw_layout lay;
	void *regs;
	void *smmu;
};

/* Recovery must hold power itself once every client's reference is gone. */
static void fake_pm_need_ref(void)
{
	struct tensor_test_ctx *c = fake_pm.in_use ? fake_pm.test->priv : NULL;

	if (c && c->hw.recovering && !atomic_read(&c->tpu.dev->power.usage_count))
		fake_pm.bad++;
}

static int fake_get_firmware(struct tensor_tpu *tpu, const struct firmware **fw,
			     struct tensor_fw_layout *lay)
{
	struct tensor_test_ctx *c = container_of(tpu, struct tensor_test_ctx, tpu);
	struct firmware *copy;

	if (fake.fw_ret)
		return fake.fw_ret;
	copy = kzalloc_obj(*copy);
	if (!copy)
		return -ENOMEM;
	copy->size = c->fw.size;
	copy->data = vzalloc(copy->size);
	if (!copy->data) {
		kfree(copy);
		return -ENOMEM;
	}
	*fw = copy;
	*lay = c->lay;
	return 0;
}

static int fake_check_domain(struct device *dev, struct device *smmu)
{
	return 0;
}

static int fake_install_image_mappings(struct tensor_tpu *tpu,
				       const struct tensor_image_config *cfg)
{
	return 0;
}

static int fake_fw_handshake(struct tensor_tpu_hw *hw)
{
	return fake.handshake_ret;
}

static int tensor_test_init(struct kunit *test)
{
	struct tensor_test_ctx *c;
	struct device *dev;

	c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, c);
	dev = kunit_device_register(test, "tensor-tpu-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dev->coherent_dma_mask = DMA_BIT_MASK(64);

	memset(&fake, 0, sizeof(fake));
	memset(&fake_iommu, 0, sizeof(fake_iommu));
	memset(&fake_vmbox, 0, sizeof(fake_vmbox));
	memset(&fake_pm, 0, sizeof(fake_pm));
	fake.timeout_cmd = -1;
	fake.fw_ret = -ENOENT;
	fake.start_ret = GSA_TPU_STATE_RUNNING;
	fake.start_state_after = -1;
	fake.state_after_load = -1;
	fake.state_after_shutdown = -1;

	if (!fake_mem) {
		fake_mem = kzalloc(FAKE_MEM_SIZE, GFP_KERNEL);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fake_mem);
		fake_base = virt_to_phys(fake_mem);
	}

	c->regs = kunit_kzalloc(test, TPU_MBOX_VII_OFFSET + TPU_MBOX_STRIDE, GFP_KERNEL);
	c->smmu = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, c->regs);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, c->smmu);

	mutex_init(&c->hw.lock);
	c->hw.gsa = dev;
	c->hw.smmu = dev;
	c->hw.regs = (void __iomem *)c->regs;
	c->hw.smmu_base = (void __iomem *)c->smmu;
	c->tpu.dev = dev;
	c->tpu.hw = &c->hw;
	pm_runtime_enable(dev);
	tensor_tpu_ctx_init(&c->tpu);
	tensor_mbox_init(&c->hw.kci, dev, c->hw.regs + TPU_MBOX_KCI_OFFSET, -1,
			 TPU_KCI_QUEUE_SIZE, sizeof(struct tensor_kci_cmd),
			 sizeof(struct tensor_kci_resp));
	tensor_mbox_init(&c->hw.vii, dev, c->hw.regs + TPU_MBOX_VII_OFFSET, -1,
			 TPU_VII_QUEUE_SIZE, sizeof(struct tensor_vii_cmd),
			 sizeof(struct tensor_vii_resp));

	kunit_activate_static_stub(test, tensor_header_alloc, fake_header_alloc);
	kunit_activate_static_stub(test, tensor_header_free, fake_header_free);
	kunit_activate_static_stub(test, tensor_pin_module, fake_pin_module);
	kunit_activate_static_stub(test, tensor_gsa_cmd, fake_gsa_cmd);
	kunit_activate_static_stub(test, tensor_gsa_load, fake_gsa_load);
	kunit_activate_static_stub(test, tensor_gsa_load_pq, fake_gsa_load_pq);
	kunit_activate_static_stub(test, tensor_gsa_unload, fake_gsa_unload);
	kunit_activate_static_stub(test, tensor_memremap, fake_memremap);
	kunit_activate_static_stub(test, tensor_memunmap, fake_memunmap);
	kunit_activate_static_stub(test, tensor_get_firmware, fake_get_firmware);
	kunit_activate_static_stub(test, tensor_check_domain, fake_check_domain);
	kunit_activate_static_stub(test, tensor_install_image_mappings,
				   fake_install_image_mappings);
	kunit_activate_static_stub(test, tensor_fw_handshake, fake_fw_handshake);
	kunit_activate_static_stub(test, tensor_iommu_domain_alloc,
				   fake_iommu_domain_alloc);
	kunit_activate_static_stub(test, tensor_iommu_domain_free,
				   fake_iommu_domain_free);
	kunit_activate_static_stub(test, tensor_iommu_attach_pasid,
				   fake_iommu_attach_pasid);
	kunit_activate_static_stub(test, tensor_iommu_detach_pasid,
				   fake_iommu_detach_pasid);
	memset(&fake_dma, 0, sizeof(fake_dma));
	kunit_activate_static_stub(test, tensor_dma_map, fake_dma_map);
	kunit_activate_static_stub(test, tensor_dma_unmap, fake_dma_unmap);
	kunit_activate_static_stub(test, tensor_iommu_map, fake_iommu_map);
	kunit_activate_static_stub(test, tensor_iommu_unmap, fake_iommu_unmap);
	kunit_activate_static_stub(test, tensor_vmbox_alloc_kci,
				   fake_vmbox_alloc_kci);
	kunit_activate_static_stub(test, tensor_vmbox_release_kci,
				   fake_vmbox_release_kci);

	/* Fake PQ firmware: header plus 4 KiB body. */
	c->fw.size = TPU_FW_HDR_SIZE_PQ + SZ_4K;
	c->fw.data = kunit_kzalloc(test, c->fw.size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, c->fw.data);

	c->lay.hdr_size = TPU_FW_HDR_SIZE_PQ;
	c->lay.fw_paddr = fake_base;
	c->lay.fw_region_size = SZ_1M;
	c->lay.shared_paddr = fake_base + SZ_1M;
	c->lay.shared_daddr = 0x10100000;
	c->lay.shared_size = SZ_1M;
	c->lay.num_telemetry = 2;
	c->lay.log_size = TPU_DEFAULT_LOG_SIZE;
	c->lay.trace_size = TPU_DEFAULT_TRACE_SIZE;
	c->lay.pool_offset = ALIGN(2 * (TPU_DEFAULT_LOG_SIZE + TPU_DEFAULT_TRACE_SIZE),
				   TPU_POOL_GRANULE);
	test->priv = c;
	return 0;
}

static void tensor_test_exit(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;

	if (c && c->hw.shared_vaddr) {
		c->hw.power_held = false;
		tensor_teardown_shared(&c->hw, false);
	}
}

static void tensor_test_fw_iova_reservation(struct kunit *test)
{
	struct tensor_image_config cfg = {};
	struct tensor_fw_layout lay = {
		.cfg = &cfg,
		.fw_region_size = SZ_16M,
		.shared_daddr = 0x11000000,
		.shared_size = SZ_1M,
	};
	struct iommu_resv_region region = {
		.type = IOMMU_RESV_RESERVED,
		.length = 0x18000000,
	};
	LIST_HEAD(regions);

	KUNIT_EXPECT_EQ(test, tensor_check_fw_iovas(&lay, &regions), -ERANGE);
	list_add(&region.list, &regions);
	KUNIT_EXPECT_EQ(test, tensor_check_fw_iovas(&lay, &regions), 0);
	region.type = IOMMU_RESV_DIRECT;
	KUNIT_EXPECT_EQ(test, tensor_check_fw_iovas(&lay, &regions), -ERANGE);
	region.type = IOMMU_RESV_RESERVED;
	cfg.num_ns_iommu_mappings = cpu_to_le32(1);
	cfg.ns_iommu_mappings[0] = cpu_to_le32(0x17fff000 | BIT(11) | 1);
	KUNIT_EXPECT_EQ(test, tensor_check_fw_iovas(&lay, &regions), 0);
	cfg.ns_iommu_mappings[0] = cpu_to_le32(0x17fff000 | BIT(11) | 2);
	KUNIT_EXPECT_EQ(test, tensor_check_fw_iovas(&lay, &regions), -ERANGE);
	cfg.ns_iommu_mappings[0] = cpu_to_le32(0x17f00000 | 1);
	KUNIT_EXPECT_EQ(test, tensor_check_fw_iovas(&lay, &regions), 0);
	cfg.ns_iommu_mappings[0] = cpu_to_le32(0x18000000 | 1);
	KUNIT_EXPECT_EQ(test, tensor_check_fw_iovas(&lay, &regions), -ERANGE);
	cfg.num_ns_iommu_mappings = 0;
	lay.shared_daddr = U64_MAX - PAGE_SIZE;
	KUNIT_EXPECT_EQ(test, tensor_check_fw_iovas(&lay, &regions), -ERANGE);
	lay.shared_daddr = 0x11000000;
	lay.fw_region_size = SZ_256M;
	KUNIT_EXPECT_EQ(test, tensor_check_fw_iovas(&lay, &regions), -ERANGE);
}

/* Firmware header parsing: fake firmware images, no hardware. */
static void tensor_test_header(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	u8 *data = (u8 *)c->fw.data;
	struct tensor_pq_header *pq = (void *)data;
	size_t hdr = 0;

	KUNIT_EXPECT_NULL(test, tensor_parse_header(data, c->fw.size, &hdr));

	*(__le32 *)data = cpu_to_le32(2);
	pq->sub_header.magic = cpu_to_le32(TPU_FW_MAGIC);
	KUNIT_EXPECT_PTR_EQ(test, tensor_parse_header(data, c->fw.size, &hdr),
			    (const struct tensor_image_config *)&pq->sub_header.config);
	KUNIT_EXPECT_EQ(test, hdr, (size_t)TPU_FW_HDR_SIZE_PQ);

	/* Reply too long / too short: a truncated image is rejected. */
	KUNIT_EXPECT_NULL(test, tensor_parse_header(data, TPU_FW_MIN_SIZE - 1, &hdr));

	pq->sub_header.magic = cpu_to_le32(0x12345678);
	KUNIT_EXPECT_NULL(test, tensor_parse_header(data, c->fw.size, &hdr));
}

static void tensor_test_load_normal(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	int ret;

	ret = tensor_gsa_load_image(&c->tpu, &c->fw, &c->lay);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, c->hw.fw_loaded);
	KUNIT_EXPECT_FALSE(test, c->hw.dead);
	KUNIT_EXPECT_EQ(test, fake.loads, 1u);
}

static void tensor_test_load_refused(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	int ret;

	fake.load_ret = -EACCES;
	ret = tensor_gsa_load_image(&c->tpu, &c->fw, &c->lay);
	KUNIT_EXPECT_EQ(test, ret, -EACCES);
	KUNIT_EXPECT_FALSE(test, c->hw.fw_loaded);
	KUNIT_EXPECT_FALSE(test, c->hw.dead);
}

static void tensor_test_load_timeout(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	unsigned int before;
	int ret;

	fake.load_ret = -ETIMEDOUT;
	ret = tensor_gsa_load_image(&c->tpu, &c->fw, &c->lay);
	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, c->hw.dead);
	KUNIT_EXPECT_TRUE(test, c->hw.shutdown_uncertain);

	KUNIT_EXPECT_EQ(test, fake.header_allocs, 1u);
	KUNIT_EXPECT_EQ(test, fake.header_frees, 0u);
	KUNIT_EXPECT_PTR_EQ(test, c->hw.retained_header, fake.header);
	KUNIT_EXPECT_EQ(test, c->hw.retained_header_dma, (dma_addr_t)0x8000);

	/* Dead: shutdown and unload send no GSA command and no retry. */
	before = fake.log_len;
	mutex_lock(&c->hw.lock);
	ret = tensor_shutdown_and_unload_locked(&c->tpu);
	mutex_unlock(&c->hw.lock);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_EQ(test, fake.log_len, before);
	KUNIT_EXPECT_EQ(test, fake.unloads, 0u);
	KUNIT_EXPECT_EQ(test, tensor_gsa_load_image(&c->tpu, &c->fw, &c->lay), -EIO);
	KUNIT_EXPECT_EQ(test, fake.log_len, before);
	KUNIT_EXPECT_EQ(test, fake.loads, 1u);
	KUNIT_EXPECT_EQ(test, fake.header_frees, 0u);
}

static void tensor_test_header_freed_on_success(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;

	KUNIT_ASSERT_EQ(test, tensor_gsa_load_image(&c->tpu, &c->fw, &c->lay), 0);
	KUNIT_EXPECT_EQ(test, fake.header_allocs, 1u);
	KUNIT_EXPECT_EQ(test, fake.header_frees, 1u);
	KUNIT_EXPECT_PTR_EQ(test, c->hw.retained_header, NULL);
}

static void tensor_test_load_bad_reply(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	int ret;

	/* Load says ok, but the state afterwards is not LOADED. */
	fake.state_after_load = GSA_TPU_STATE_INACTIVE;
	ret = tensor_gsa_load_image(&c->tpu, &c->fw, &c->lay);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_EQ(test, fake.loads, 1u);
}

static void tensor_test_get_state_timeout(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	int ret;

	fake.timeout_get_state = true;
	ret = tensor_gsa_load_image(&c->tpu, &c->fw, &c->lay);
	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, c->hw.dead);
	KUNIT_EXPECT_EQ(test, fake.loads, 0u);
	KUNIT_EXPECT_EQ(test, fake.log_len, 1u);
}

static void tensor_test_shutdown_refused(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	int ret;

	ret = tensor_gsa_load_image(&c->tpu, &c->fw, &c->lay);
	KUNIT_ASSERT_EQ(test, ret, 0);
	c->hw.fw_running = true;
	fake.shutdown_ret = -EIO;
	mutex_lock(&c->hw.lock);
	ret = tensor_shutdown_and_unload_locked(&c->tpu);
	mutex_unlock(&c->hw.lock);
	KUNIT_EXPECT_LT(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, c->hw.dead);
	KUNIT_EXPECT_EQ(test, fake.unloads, 0u);
	KUNIT_EXPECT_EQ(test, fake_count_cmd(GSA_TPU_SHUTDOWN), 1u);
}

static void tensor_test_shutdown_holds_power(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct device *dev = c->tpu.dev;
	struct device *smmu = kunit_device_register(test, "fake-smmu");
	struct dev_pm_domain *domain;
	int dev_count, smmu_count;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, smmu);
	domain = kunit_kzalloc(test, sizeof(*domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain);
	c->hw.smmu = smmu;
	dev->pm_domain = domain;
	smmu->pm_domain = domain;
	dev_count = atomic_read(&dev->power.usage_count);
	smmu_count = atomic_read(&smmu->power.usage_count);
	c->hw.power_held = true;
	c->hw.fw_running = true;
	c->hw.fw_loaded = true;
	fake.shutdown_ret = -EIO;
	mutex_lock(&c->hw.lock);
	KUNIT_EXPECT_EQ(test, tensor_shutdown_and_unload_locked(&c->tpu), -EIO);
	KUNIT_EXPECT_EQ(test, tensor_shutdown_and_unload_locked(&c->tpu), -EIO);
	mutex_unlock(&c->hw.lock);
	KUNIT_EXPECT_TRUE(test, c->hw.dead);
	KUNIT_EXPECT_TRUE(test, c->hw.power_held);
	KUNIT_EXPECT_EQ(test, fake.pins, 1u);
	/* One extra reference each, for good, however often this is tried. */
	KUNIT_EXPECT_EQ(test, atomic_read(&dev->power.usage_count), dev_count + 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&smmu->power.usage_count), smmu_count + 1);
	KUNIT_EXPECT_EQ(test, fake_count_cmd(GSA_TPU_SHUTDOWN), 1u);
	KUNIT_EXPECT_EQ(test, fake.unloads, 0u);
	dev->pm_domain = NULL;
	smmu->pm_domain = NULL;
}

static void tensor_test_shutdown_suspended(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;

	c->hw.fw_running = true;
	c->hw.fw_loaded = true;
	fake.shutdown_ret = GSA_TPU_STATE_SUSPENDED;
	mutex_lock(&c->hw.lock);
	KUNIT_EXPECT_EQ(test, tensor_shutdown_and_unload_locked(&c->tpu), -EIO);
	KUNIT_EXPECT_EQ(test, tensor_shutdown_and_unload_locked(&c->tpu), -EIO);
	mutex_unlock(&c->hw.lock);
	KUNIT_EXPECT_TRUE(test, c->hw.dead);
	KUNIT_EXPECT_EQ(test, fake_count_cmd(GSA_TPU_SHUTDOWN), 1u);
	KUNIT_EXPECT_EQ(test, fake.unloads, 0u);
}

static void tensor_test_circ_count(struct kunit *test)
{
	/* Firmware replies: count is bounded by the queue size. */
	KUNIT_EXPECT_EQ(test, circ_count(0, 3, 16), 3u);
	KUNIT_EXPECT_EQ(test, circ_count(3, 3, 16), 0u);
	KUNIT_EXPECT_EQ(test, circ_count(16, 0, 16), -EINVAL);
	KUNIT_EXPECT_EQ(test, circ_count(0, 16, 16), -EINVAL);
}

static void tensor_set_smmu(struct tensor_test_ctx *c, u32 cr0, u32 ack)
{
	writel(cr0, (u8 __iomem *)c->smmu + 0x20);
	writel(ack, (u8 __iomem *)c->smmu + 0x24);
	writel(BIT(20), (u8 __iomem *)c->smmu + 0x44);
	c->hw.power_held = true;
	c->hw.fw_loaded = true;
}

static int tensor_start_locked_for_test(struct tensor_test_ctx *c)
{
	int ret;

	mutex_lock(&c->hw.lock);
	ret = tensor_gsa_start_locked(&c->tpu);
	mutex_unlock(&c->hw.lock);
	return ret;
}

/* Normal start: SMMU translating, GSA reports RUNNING. */
static void tensor_test_start_normal(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	int ret;

	tensor_set_smmu(c, BIT(0), BIT(0));
	ret = tensor_start_locked_for_test(c);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, c->hw.fw_running);
	KUNIT_EXPECT_FALSE(test, c->hw.dead);
	KUNIT_EXPECT_EQ(test, fake_count_cmd(GSA_TPU_START), 1u);
}

/* Rule 1: SMMU not translating in hardware, so GSA_TPU_START is never sent. */
static void tensor_test_start_smmu_off(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	int ret;

	/* CR0 says enabled, but CR0ACK says the enable did not take effect. */
	tensor_set_smmu(c, BIT(0), 0);
	ret = tensor_start_locked_for_test(c);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	tensor_set_smmu(c, BIT(0), BIT(0));
	writel(0, (u8 __iomem *)c->smmu + 0x44);
	KUNIT_EXPECT_EQ(test, tensor_start_locked_for_test(c), -EIO);
	writel(BIT(20) | BIT(31), (u8 __iomem *)c->smmu + 0x44);
	KUNIT_EXPECT_EQ(test, tensor_start_locked_for_test(c), -EIO);
	tensor_set_smmu(c, U32_MAX, U32_MAX);
	KUNIT_EXPECT_EQ(test, tensor_start_locked_for_test(c), -EIO);
	tensor_set_smmu(c, 0, 0);
	ret = tensor_start_locked_for_test(c);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_FALSE(test, c->hw.fw_running);
	KUNIT_EXPECT_EQ(test, fake.log_len, 0u);
}

/* Refused start: GSA returns an error and the TPU is still LOADED. */
static void tensor_test_start_refused(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	int ret;

	tensor_set_smmu(c, BIT(0), BIT(0));
	fake.start_ret = -EIO;
	fake.start_state_after = GSA_TPU_STATE_LOADED;
	ret = tensor_start_locked_for_test(c);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_FALSE(test, c->hw.fw_running);
	KUNIT_EXPECT_FALSE(test, c->hw.dead);
	KUNIT_EXPECT_EQ(test, fake_count_cmd(GSA_TPU_START), 1u);
	KUNIT_EXPECT_EQ(test, fake_count_cmd(GSA_TPU_GET_STATE), 1u);
}

/* Start timeout: dead, and no further GSA command, not even on retry. */
static void tensor_test_start_timeout(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	int ret;

	tensor_set_smmu(c, BIT(0), BIT(0));
	fake.timeout_cmd = GSA_TPU_START;
	ret = tensor_start_locked_for_test(c);
	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, c->hw.dead);
	KUNIT_EXPECT_EQ(test, fake.log_len, 1u);

	ret = tensor_start_locked_for_test(c);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	mutex_lock(&c->hw.lock);
	ret = tensor_shutdown_and_unload_locked(&c->tpu);
	mutex_unlock(&c->hw.lock);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_EQ(test, fake.log_len, 1u);
	KUNIT_EXPECT_EQ(test, fake.unloads, 0u);
}

/* Bad reply: START reports success-looking LOADED instead of RUNNING. */
static void tensor_test_start_bad_reply(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	int ret;

	tensor_set_smmu(c, BIT(0), BIT(0));
	fake.start_ret = GSA_TPU_STATE_LOADED;
	fake.start_state_after = GSA_TPU_STATE_LOADED;
	ret = tensor_start_locked_for_test(c);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_FALSE(test, c->hw.fw_running);
}

/*
 * Reply too long: firmware writes a response tail outside the queue, or
 * claims more replies than the queue holds. The count never exceeds the
 * queue size, and an out-of-range index is rejected.
 */
static void tensor_test_reply_too_long(struct kunit *test)
{
	u32 size = 16;

	KUNIT_EXPECT_EQ(test, circ_count(0, size, size), -EINVAL);
	KUNIT_EXPECT_EQ(test, circ_count(size, 0, size), -EINVAL);
	KUNIT_EXPECT_EQ(test, circ_count(0, 0x3ff, size), -EINVAL);
	KUNIT_EXPECT_EQ(test, circ_count(0x3ff, 0, size), -EINVAL);
	KUNIT_EXPECT_EQ(test, circ_count(0, BIT(10) | 1, size), -EINVAL);
	KUNIT_EXPECT_EQ(test, circ_count(1, 0, size), -EINVAL);
	KUNIT_EXPECT_EQ(test, circ_count(0, BIT(31), size), -EINVAL);
	KUNIT_EXPECT_LE(test, circ_count(1, BIT(10) | 0, size), (int)size);
	KUNIT_EXPECT_LE(test, circ_count(size - 1, BIT(10), size), (int)size);
	KUNIT_EXPECT_EQ(test, circ_count(1, BIT(10) | 0, size), (int)size - 1);
}

static void tensor_test_ring_positions(struct kunit *test)
{
	const u32 size = 8;
	u32 head, tail;

	for (head = 0; head < 2 * size; head++) {
		for (tail = 0; tail < 2 * size; tail++) {
			u32 h = (head % size) | (head >= size ? BIT(10) : 0);
			u32 t = (tail % size) | (tail >= size ? BIT(10) : 0);
			u32 distance = (tail + 2 * size - head) % (2 * size);
			int expected = distance > size ? -EINVAL : distance;

			KUNIT_EXPECT_EQ(test, circ_count(h, t, size), expected);
		}
	}
	KUNIT_EXPECT_EQ(test, circ_count(0, U32_MAX, size), -EINVAL);
	KUNIT_EXPECT_EQ(test, circ_count(BIT(11), 0, size), -EINVAL);
}

/* Full queue: a KCI command is refused with -EBUSY when the ring is full. */
static void tensor_test_kci_full_queue(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_tpu_mbox *mb = &c->hw.kci;
	void *cmd, *resp;
	u32 tail_before;
	int ret;

	cmd = kunit_kzalloc(test, SZ_64K, GFP_KERNEL);
	resp = kunit_kzalloc(test, SZ_64K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, cmd);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, resp);

	ret = tensor_mbox_program(mb, cmd, 0x1000, resp, 0x2000, true);
	KUNIT_ASSERT_EQ(test, ret, 0);
	mb->enabled = true;

	writel(BIT(31), (u8 __iomem *)mb->base + 0x1008);
	ret = tensor_kci_send(mb, TPU_KCI_CODE_EXCHANGE_INFO, 0x3000, 64, 0, NULL);
	KUNIT_EXPECT_EQ(test, ret, -EPROTO);
	KUNIT_EXPECT_EQ(test, mb->cmd_tail, 0u);

	/* Head one lap behind tail means full (mbox.c full check). */
	writel(BIT(10), (u8 __iomem *)mb->base + 0x1008);
	tail_before = readl((u8 __iomem *)mb->base + 0x100c);
	ret = tensor_kci_send(mb, TPU_KCI_CODE_EXCHANGE_INFO, 0x3000, 64, 0, NULL);
	KUNIT_EXPECT_EQ(test, ret, -EBUSY);
	KUNIT_EXPECT_EQ(test, readl((u8 __iomem *)mb->base + 0x100c), tail_before);
	mb->enabled = false;
}

/* Fake firmware shared area: telemetry headers get the full buffer size. */
static void tensor_test_shared_setup(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_telemetry_hdr *log, *trace;
	int ret;

	ret = tensor_setup_shared_and_queues(&c->tpu, &c->lay);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, c->hw.shared_vaddr);
	log = c->hw.shared_vaddr;
	trace = (struct tensor_telemetry_hdr *)((u8 *)c->hw.shared_vaddr +
						c->lay.log_size);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(log->size), (u32)c->lay.log_size);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(trace->size), (u32)c->lay.trace_size);
}

/* Open/close works without starting the TPU and reuses VCID after close. */
static void tensor_test_ctx_open_close(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;
	int first_vcid;

	KUNIT_ASSERT_FALSE(test, c->hw.fw_running);
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_EXPECT_EQ(test, ctx->vcid, 0);
	KUNIT_EXPECT_EQ(test, kref_read(&ctx->refcount), 1u);
	KUNIT_EXPECT_FALSE(test, ctx->closing);
	KUNIT_EXPECT_EQ(test, fake.log_len, 0u);
	KUNIT_EXPECT_EQ(test, fake.loads, 0u);
	first_vcid = ctx->vcid;

	tensor_ctx_close(ctx);

	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_EXPECT_EQ(test, ctx->vcid, first_vcid);
	tensor_ctx_close(ctx);
}

/* Two concurrent clients get distinct VCIDs and independent lifetimes. */
static void tensor_test_ctx_two_clients(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *a, *b, *d;

	a = tensor_ctx_create(&c->tpu);
	b = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, a);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, b);
	KUNIT_EXPECT_NE(test, a->vcid, b->vcid);

	tensor_ctx_close(a);
	d = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, d);
	KUNIT_EXPECT_EQ(test, d->vcid, 0);
	KUNIT_EXPECT_NE(test, d->vcid, b->vcid);

	tensor_ctx_close(b);
	tensor_ctx_close(d);
}

/* VCID pool holds TPU_MAX_VCIDS clients; 17th fails with -EBUSY. */
static void tensor_test_ctx_vcid_exhaustion(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctxs[TPU_MAX_VCIDS];
	struct tensor_ctx *extra;
	unsigned long seen = 0;
	int i, freed_vcid;

	for (i = 0; i < TPU_MAX_VCIDS; i++) {
		ctxs[i] = tensor_ctx_create(&c->tpu);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctxs[i]);
		KUNIT_ASSERT_GE(test, ctxs[i]->vcid, 0);
		KUNIT_ASSERT_LT(test, ctxs[i]->vcid, TPU_MAX_VCIDS);
		KUNIT_EXPECT_FALSE(test, test_and_set_bit(ctxs[i]->vcid, &seen));
	}

	extra = tensor_ctx_create(&c->tpu);
	KUNIT_EXPECT_TRUE(test, IS_ERR(extra));
	KUNIT_EXPECT_EQ(test, PTR_ERR(extra), -EBUSY);

	freed_vcid = ctxs[5]->vcid;
	tensor_ctx_close(ctxs[5]);
	ctxs[5] = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctxs[5]);
	KUNIT_EXPECT_EQ(test, ctxs[5]->vcid, freed_vcid);

	for (i = 0; i < TPU_MAX_VCIDS; i++)
		tensor_ctx_close(ctxs[i]);
}

/* Closing a file while another ref is held keeps ctx and its VCID alive. */
static void tensor_test_ctx_ref_outlives_close(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *held, *others[TPU_MAX_VCIDS - 1], *extra;
	int held_vcid, i;

	held = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, held);
	held_vcid = held->vcid;
	tensor_ctx_get(held);
	KUNIT_EXPECT_EQ(test, kref_read(&held->refcount), 2u);

	tensor_ctx_close(held);
	KUNIT_EXPECT_TRUE(test, held->closing);
	KUNIT_EXPECT_EQ(test, kref_read(&held->refcount), 1u);

	for (i = 0; i < TPU_MAX_VCIDS - 1; i++) {
		others[i] = tensor_ctx_create(&c->tpu);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, others[i]);
		KUNIT_EXPECT_NE(test, others[i]->vcid, held_vcid);
	}
	extra = tensor_ctx_create(&c->tpu);
	KUNIT_EXPECT_EQ(test, PTR_ERR(extra), -EBUSY);

	tensor_ctx_put(held);
	extra = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, extra);
	KUNIT_EXPECT_EQ(test, extra->vcid, held_vcid);

	tensor_ctx_close(extra);
	for (i = 0; i < TPU_MAX_VCIDS - 1; i++)
		tensor_ctx_close(others[i]);
}

/* Unbind with an open file marks contexts closing and blocks new opens. */
static void tensor_test_ctx_unbind_with_open_file(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx, *late;

	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);

	tensor_ctx_fini_all(&c->tpu);
	KUNIT_EXPECT_TRUE(test, ctx->closing);
	KUNIT_EXPECT_FALSE(test, ctx->in_list);

	late = tensor_ctx_create(&c->tpu);
	KUNIT_EXPECT_TRUE(test, IS_ERR(late));
	KUNIT_EXPECT_EQ(test, PTR_ERR(late), -ENODEV);

	tensor_ctx_close(ctx);
}

/* Opening and closing after the device is dead touches no GSA commands. */
static void tensor_test_ctx_close_when_dead(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;

	c->hw.dead = true;
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	tensor_ctx_close(ctx);
	KUNIT_EXPECT_EQ(test, fake.log_len, 0u);
}

static void tensor_setup_running_with_shared(struct tensor_test_ctx *c)
{
	tensor_set_smmu(c, BIT(0), BIT(0));
	c->hw.fw_running = true;
	c->hw.num_shared_maps = 2;
	c->hw.shared_maps[0] = (struct tensor_shared_map){
		.daddr = 0x10200000,
		.paddr = 0x80200000,
		.size = SZ_64K,
		.mmio = false,
	};
	c->hw.shared_maps[1] = (struct tensor_shared_map){
		.daddr = 0x10300000,
		.paddr = 0x36000000,
		.size = SZ_4K,
		.mmio = true,
	};
}

static int tensor_test_attach(struct tensor_ctx *ctx)
{
	struct tensor_tpu_hw *hw = ctx->tpu->hw;
	int ret;

	mutex_lock(&ctx->lock);
	mutex_lock(&hw->lock);
	ret = tensor_ctx_attach_domain_hw_locked(ctx);
	mutex_unlock(&hw->lock);
	mutex_unlock(&ctx->lock);
	return ret;
}

/* Lazy PASID setup refuses when TPU is not running and does no HW setup. */
static void tensor_test_pasid_lazy_not_running(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;

	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);

	KUNIT_EXPECT_EQ(test, tensor_test_attach(ctx), -ENODEV);
	KUNIT_EXPECT_FALSE(test, ctx->domain_attached);
	KUNIT_EXPECT_EQ(test, fake_iommu.alloc_calls, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu.attach_calls, 0u);
	KUNIT_EXPECT_EQ(test, fake.log_len, 0u);

	tensor_ctx_close(ctx);
}

/* SMMU must be translating before a client PASID domain is attached. */
static void tensor_test_pasid_smmu_off(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;

	tensor_setup_running_with_shared(c);
	writel(0, (u8 __iomem *)c->smmu + 0x24);

	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_EXPECT_EQ(test, tensor_test_attach(ctx), -EIO);
	KUNIT_EXPECT_FALSE(test, ctx->domain_attached);
	KUNIT_EXPECT_EQ(test, fake_iommu.attach_calls, 0u);
	tensor_ctx_close(ctx);
}

/* Two clients get distinct nonzero PASIDs, domains, and SHARED mappings. */
static void tensor_test_pasid_two_clients_isolated(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *a, *b;

	tensor_setup_running_with_shared(c);
	a = tensor_ctx_create(&c->tpu);
	b = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, a);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, b);

	KUNIT_ASSERT_EQ(test, tensor_test_attach(a), 0);
	KUNIT_ASSERT_EQ(test, tensor_test_attach(b), 0);
	/* Idempotent second call does not allocate again. */
	KUNIT_EXPECT_EQ(test, tensor_test_attach(a), 0);

	KUNIT_EXPECT_GE(test, a->pasid, TPU_PASID_MIN);
	KUNIT_EXPECT_GE(test, b->pasid, TPU_PASID_MIN);
	KUNIT_EXPECT_NE(test, a->pasid, b->pasid);
	KUNIT_EXPECT_PTR_NE(test, a->domain, b->domain);
	KUNIT_EXPECT_FALSE(test, fake_iommu.saw_pasid_zero);
	KUNIT_EXPECT_EQ(test, fake_iommu.active_domains, 2u);
	KUNIT_EXPECT_EQ(test, fake_iommu_active_maps(), 4u);
	KUNIT_EXPECT_EQ(test, fake_iommu.maps[0].prot, IOMMU_READ | IOMMU_WRITE);
	KUNIT_EXPECT_EQ(test, fake_iommu.maps[1].prot,
			IOMMU_READ | IOMMU_WRITE | IOMMU_MMIO);
	KUNIT_EXPECT_EQ(test, c->hw.active_pasid_ctxs, 2u);

	tensor_ctx_close(a);
	KUNIT_EXPECT_EQ(test, fake_iommu.active_domains, 1u);
	KUNIT_EXPECT_EQ(test, fake_iommu_active_maps(), 2u);
	KUNIT_EXPECT_EQ(test, c->hw.active_pasid_ctxs, 1u);

	tensor_ctx_close(b);
	KUNIT_EXPECT_EQ(test, fake_iommu.active_domains, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu_active_maps(), 0u);
	KUNIT_EXPECT_EQ(test, c->hw.active_pasid_ctxs, 0u);
}

/* PASIDs 1..15 can all be allocated (never 0); 16th fails with -ENOSPC. */
static void tensor_test_pasid_exhaustion(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctxs[TPU_PASID_MAX];
	struct tensor_ctx *extra;
	unsigned long seen = 0;
	u32 freed_pasid;
	int i;

	tensor_setup_running_with_shared(c);
	for (i = 0; i < TPU_PASID_MAX; i++) {
		ctxs[i] = tensor_ctx_create(&c->tpu);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctxs[i]);
		KUNIT_ASSERT_EQ(test, tensor_test_attach(ctxs[i]), 0);
		KUNIT_ASSERT_GE(test, ctxs[i]->pasid, TPU_PASID_MIN);
		KUNIT_ASSERT_LE(test, ctxs[i]->pasid, TPU_PASID_MAX);
		KUNIT_EXPECT_FALSE(test, test_and_set_bit(ctxs[i]->pasid, &seen));
	}
	KUNIT_EXPECT_FALSE(test, fake_iommu.saw_pasid_zero);

	extra = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, extra);
	KUNIT_EXPECT_EQ(test, tensor_test_attach(extra), -ENOSPC);

	freed_pasid = ctxs[3]->pasid;
	tensor_ctx_close(ctxs[3]);
	ctxs[3] = NULL;

	KUNIT_ASSERT_EQ(test, tensor_test_attach(extra), 0);
	KUNIT_EXPECT_EQ(test, extra->pasid, freed_pasid);

	tensor_ctx_close(extra);
	for (i = 0; i < TPU_PASID_MAX; i++)
		tensor_ctx_close(ctxs[i]);
	KUNIT_EXPECT_EQ(test, fake_iommu.active_domains, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu_active_maps(), 0u);
}

/* Failure at every step unwinds cleanly and leaves PASID 1 reusable. */
static void tensor_test_pasid_unwind_every_step(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;

	tensor_setup_running_with_shared(c);
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);

	/* 1. domain_alloc fails */
	fake_iommu.fail_alloc_at = 1;
	KUNIT_EXPECT_EQ(test, tensor_test_attach(ctx), -ENOMEM);
	KUNIT_EXPECT_EQ(test, fake_iommu.active_domains, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu_active_maps(), 0u);
	fake_iommu.fail_alloc_at = 0;

	/* 2. second SHARED map fails: first map and domain unwound */
	fake_iommu.fail_map_at = 2;
	KUNIT_EXPECT_EQ(test, tensor_test_attach(ctx), -ENOMEM);
	KUNIT_EXPECT_EQ(test, fake_iommu.active_domains, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu_active_maps(), 0u);
	fake_iommu.fail_map_at = 0;

	/* 3. attach_pasid fails: both SHARED maps and domain unwound */
	fake_iommu.fail_attach_at = 1;
	KUNIT_EXPECT_EQ(test, tensor_test_attach(ctx), -ENODEV);
	KUNIT_EXPECT_EQ(test, fake_iommu.active_domains, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu_active_maps(), 0u);
	fake_iommu.fail_attach_at = 0;

	/* 4. SMMU check fails after attach: detach, unmap, free unwound */
	fake_iommu.smmu_to_break = c->smmu;
	KUNIT_EXPECT_EQ(test, tensor_test_attach(ctx), -EIO);
	KUNIT_EXPECT_EQ(test, fake_iommu.active_domains, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu_active_maps(), 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu.attached_pasids, 0UL);
	fake_iommu.smmu_to_break = NULL;

	/* 5. After restoring SMMU, PASID 1 is still free and succeeds */
	tensor_set_smmu(c, BIT(0), BIT(0));
	KUNIT_ASSERT_EQ(test, tensor_test_attach(ctx), 0);
	KUNIT_EXPECT_EQ(test, ctx->pasid, 1u);

	tensor_ctx_close(ctx);
	KUNIT_EXPECT_EQ(test, fake_iommu.active_domains, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu_active_maps(), 0u);
}

/* Process exit during setup prevents hardware attach. */
static void tensor_test_pasid_exit_during_setup(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;

	tensor_setup_running_with_shared(c);
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	tensor_ctx_get(ctx);

	tensor_ctx_close(ctx);
	KUNIT_EXPECT_EQ(test, tensor_ctx_activate(ctx), -ENODEV);
	KUNIT_EXPECT_EQ(test, fake_iommu.alloc_calls, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu.attach_calls, 0u);
	tensor_ctx_put(ctx);
}

/* Closing after device is dead quarantines PASID, domain, and SHARED maps. */
static void tensor_test_pasid_quarantine_when_dead(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;
	u32 quarantined_pasid;

	tensor_setup_running_with_shared(c);
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_test_attach(ctx), 0);
	quarantined_pasid = ctx->pasid;

	c->hw.dead = true;
	tensor_ctx_close(ctx);

	KUNIT_EXPECT_TRUE(test, ctx->quarantined);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu.unmap_calls, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu.free_calls, 0u);
	KUNIT_EXPECT_TRUE(test, test_bit(quarantined_pasid, c->tpu.pasid_bitmap));
	KUNIT_EXPECT_EQ(test, c->hw.active_pasid_ctxs, 1u);
}

/* Unbind with an open file detaches PASID before HW shutdown; close is safe. */
static void tensor_test_pasid_unbind_with_open_file(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;

	tensor_setup_running_with_shared(c);
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_test_attach(ctx), 0);
	KUNIT_EXPECT_EQ(test, c->hw.active_pasid_ctxs, 1u);

	tensor_ctx_fini_all(&c->tpu);
	KUNIT_EXPECT_FALSE(test, ctx->domain_attached);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 1u);
	KUNIT_EXPECT_EQ(test, fake_iommu.active_domains, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu_active_maps(), 0u);
	KUNIT_EXPECT_EQ(test, c->hw.active_pasid_ctxs, 0u);

	tensor_ctx_close(ctx);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 1u);
}

/* Shutdown refuses to drop power while an active PASID context remains. */
static void tensor_test_pasid_shutdown_blocked_while_active(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;

	tensor_setup_running_with_shared(c);
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_test_attach(ctx), 0);

	KUNIT_EXPECT_EQ(test, tensor_shutdown_and_unload_locked(&c->tpu), -EBUSY);
	KUNIT_EXPECT_TRUE(test, c->hw.dead);
	KUNIT_EXPECT_TRUE(test, c->hw.power_held);
	KUNIT_EXPECT_EQ(test, fake.log_len, 0u);

	tensor_ctx_close(ctx);
	KUNIT_EXPECT_TRUE(test, ctx->quarantined);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 0u);
}

/* Postclose after a quarantined unbind must not touch freed hw state. */
static void tensor_test_pasid_unbind_quarantined_then_close(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;

	tensor_setup_running_with_shared(c);
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_test_attach(ctx), 0);

	c->hw.dead = true;
	tensor_ctx_fini_all(&c->tpu);
	KUNIT_EXPECT_TRUE(test, ctx->quarantined);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 0u);

	/* Simulate devm freeing hw when platform remove() returns. */
	c->tpu.hw = NULL;
	tensor_ctx_close(ctx);
	KUNIT_EXPECT_TRUE(test, ctx->quarantined);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 0u);
}

/* Dynamic iremap pool allocates, aligns, frees, and reuses space. */
static void tensor_test_iremap_alloc_free_reuse(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	void *v1, *v2, *v3;
	dma_addr_t d1, d2, d3;
	int i;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);

	/* Invalid arguments and overflow rejected. */
	KUNIT_EXPECT_EQ(test, tensor_iremap_alloc(&c->hw, 0, &v1, &d1), -EINVAL);
	KUNIT_EXPECT_EQ(test, tensor_iremap_alloc(&c->hw, SIZE_MAX, &v1, &d1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, tensor_iremap_alloc(&c->hw, SZ_2M, &v1, &d1), -ENOMEM);

	/* Repeated alloc+free of 128 KiB blocks succeeds (proves reuse). */
	for (i = 0; i < 16; i++) {
		KUNIT_ASSERT_EQ(test,
				tensor_iremap_alloc(&c->hw, SZ_128K, &v1, &d1), 0);
		KUNIT_EXPECT_TRUE(test, IS_ALIGNED(d1, TPU_POOL_GRANULE));
		KUNIT_EXPECT_EQ(test, d1 - c->hw.iremap_base_daddr,
				(dma_addr_t)((u8 *)v1 - (u8 *)c->hw.iremap_base_vaddr));
		/* Unaligned free is safely ignored without corrupting the pool. */
		tensor_iremap_free(&c->hw, (u8 *)v1 + 1, SZ_128K);
		tensor_iremap_free(&c->hw, v1, SZ_128K);
	}

	/* Exhaustion and recovery after free (~284 KiB free in 1 MiB shared). */
	KUNIT_ASSERT_EQ(test, tensor_iremap_alloc(&c->hw, SZ_128K, &v1, &d1), 0);
	KUNIT_ASSERT_EQ(test, tensor_iremap_alloc(&c->hw, SZ_128K, &v2, &d2), 0);
	KUNIT_EXPECT_EQ(test, tensor_iremap_alloc(&c->hw, SZ_128K, &v3, &d3), -ENOMEM);

	tensor_iremap_free(&c->hw, v1, SZ_128K);
	KUNIT_ASSERT_EQ(test, tensor_iremap_alloc(&c->hw, SZ_128K, &v3, &d3), 0);
	KUNIT_EXPECT_PTR_EQ(test, v3, v1);

	tensor_iremap_free(&c->hw, v2, SZ_128K);
	tensor_iremap_free(&c->hw, v3, SZ_128K);
}

/* Two clients activate VMBOXes, flush VII responses, and release before detach. */
struct tensor_race {
	struct kunit *test;
	struct tensor_ctx *ctx;
	struct completion start;
	struct completion done[3];
	int activated;
};

static int tensor_race_close(void *data)
{
	struct tensor_race *race = data;

	current->kunit_test = race->test;
	wait_for_completion(&race->start);
	tensor_ctx_close(race->ctx);
	current->kunit_test = NULL;
	complete(&race->done[0]);
	return 0;
}

static int tensor_race_unbind(void *data)
{
	struct tensor_race *race = data;

	current->kunit_test = race->test;
	wait_for_completion(&race->start);
	tensor_ctx_fini_all(race->ctx->tpu);
	current->kunit_test = NULL;
	complete(&race->done[1]);
	return 0;
}

static int tensor_race_activate(void *data)
{
	struct tensor_race *race = data;

	current->kunit_test = race->test;
	wait_for_completion(&race->start);
	race->activated = tensor_ctx_activate(race->ctx);
	current->kunit_test = NULL;
	complete(&race->done[2]);
	return 0;
}

static void tensor_test_close_race(struct kunit *test)
{
	int (*workers[])(void *) = {
		tensor_race_close, tensor_race_unbind, tensor_race_activate,
	};
	struct tensor_test_ctx *c = test->priv;
	struct tensor_race race = { .test = test };
	struct task_struct *task;
	unsigned int i, started;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);
	race.ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, race.ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(race.ctx), 0);
	tensor_ctx_get(race.ctx);
	init_completion(&race.start);
	for (i = 0; i < ARRAY_SIZE(workers); i++) {
		init_completion(&race.done[i]);
		task = kthread_run(workers[i], &race, "tensor-race-%u", i);
		if (IS_ERR(task))
			break;
	}
	started = i;
	complete_all(&race.start);
	for (i = 0; i < started; i++)
		wait_for_completion(&race.done[i]);
	if (!started)
		tensor_ctx_close(race.ctx);
	KUNIT_EXPECT_EQ(test, started, ARRAY_SIZE(workers));
	KUNIT_EXPECT_TRUE(test, race.ctx->close_locked);
	KUNIT_EXPECT_TRUE(test, race.ctx->closing);
	KUNIT_EXPECT_TRUE(test, list_empty(&c->tpu.ctx_list));
	KUNIT_EXPECT_TRUE(test, !race.activated || race.activated == -ENODEV);
	KUNIT_EXPECT_EQ(test, fake_vmbox.alloc_calls, 1u);
	KUNIT_EXPECT_EQ(test, fake_vmbox.release_calls, 1u);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 1u);
	KUNIT_EXPECT_EQ(test, fake_iommu.active_domains, 0u);
	tensor_ctx_put(race.ctx);
}

static int fake_window(struct device *dev, u64 *start, u64 *end)
{
	*start = SZ_1G;
	*end = *start + SZ_1M;
	return 0;
}

static void tensor_test_client_map(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct drm_gem_shmem_object bo = {};
	struct page *pages[2];
	struct tensor_ctx *ctx;
	u64 iova = 0;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);
	kunit_activate_static_stub(test, tensor_window, fake_window);
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);
	pages[0] = virt_to_page(fake_mem);
	pages[1] = virt_to_page(fake_mem + PAGE_SIZE);
	bo.pages = pages;
	bo.base.dev = &c->tpu.drm;
	bo.base.size = 2 * PAGE_SIZE;
	kref_init(&bo.base.refcount);
	refcount_set(&bo.pages_pin_count, 1);
	fake_iommu.fail_map_at = fake_iommu.map_calls + 2;
	mutex_lock(&ctx->lock);
	KUNIT_EXPECT_EQ(test, tensor_map_bo(ctx, &bo, &iova), -ENOMEM);
	KUNIT_EXPECT_EQ(test, fake_iommu_active_maps(), 2u);
	KUNIT_EXPECT_EQ(test, refcount_read(&bo.pages_pin_count), 1);
	KUNIT_EXPECT_EQ(test, tensor_map_bo(ctx, &bo, &iova), 0);
	KUNIT_EXPECT_EQ(test, iova, (u64)SZ_1G);
	KUNIT_EXPECT_EQ(test, tensor_map_bo(ctx, &bo, &iova), -EBUSY);
	KUNIT_EXPECT_EQ(test, tensor_unmap_bo(ctx, iova + PAGE_SIZE), -ENOENT);
	KUNIT_EXPECT_EQ(test, tensor_unmap_bo(ctx, iova), 0);
	KUNIT_EXPECT_EQ(test, tensor_map_bo(ctx, &bo, &iova), 0);
	ctx->submitted = true;
	KUNIT_EXPECT_EQ(test, tensor_unmap_bo(ctx, iova), -EBUSY);
	mutex_unlock(&ctx->lock);
	tensor_ctx_close(ctx);
	KUNIT_EXPECT_EQ(test, fake_iommu_active_maps(), 0u);
	KUNIT_EXPECT_EQ(test, refcount_read(&bo.pages_pin_count), 1);
	KUNIT_EXPECT_EQ(test, kref_read(&bo.base.refcount), 1u);
}

static void tensor_test_client_map_ranges(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct drm_gem_shmem_object bo1 = {}, bo2 = {};
	struct page *pages1[2], *pages2[1];
	struct tensor_ctx *ctx;
	u64 iova1 = 0, iova2 = 0;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);
	kunit_activate_static_stub(test, tensor_window, fake_window);

	/* Add a 36-bit shared map and a mid-window shared map. */
	c->hw.shared_maps[c->hw.num_shared_maps++] = (struct tensor_shared_map){
		.daddr = BIT_ULL(32) + SZ_1M,
		.paddr = fake_base,
		.size = PAGE_SIZE,
	};
	c->hw.shared_maps[c->hw.num_shared_maps++] = (struct tensor_shared_map){
		.daddr = SZ_1G,
		.paddr = fake_base + PAGE_SIZE,
		.size = PAGE_SIZE,
	};

	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);

	pages1[0] = virt_to_page(fake_mem);
	pages1[1] = virt_to_page(fake_mem + PAGE_SIZE);
	bo1.pages = pages1;
	bo1.base.dev = &c->tpu.drm;
	bo1.base.size = 2 * PAGE_SIZE;
	kref_init(&bo1.base.refcount);
	refcount_set(&bo1.pages_pin_count, 1);

	pages2[0] = virt_to_page(fake_mem + 2 * PAGE_SIZE);
	bo2.pages = pages2;
	bo2.base.dev = &c->tpu.drm;
	bo2.base.size = PAGE_SIZE;
	kref_init(&bo2.base.refcount);
	refcount_set(&bo2.pages_pin_count, 1);

	mutex_lock(&ctx->lock);
	KUNIT_ASSERT_EQ(test, tensor_map_bo(ctx, &bo1, &iova1), 0);
	KUNIT_EXPECT_EQ(test, iova1, (u64)SZ_1G + PAGE_SIZE);
	/* Mapping a new BO after first submit must still succeed; unmap stays busy. */
	ctx->submitted = true;
	KUNIT_ASSERT_EQ(test, tensor_map_bo(ctx, &bo2, &iova2), 0);
	KUNIT_EXPECT_EQ(test, iova2, (u64)SZ_1G + 3 * PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, tensor_unmap_bo(ctx, iova1), -EBUSY);
	mutex_unlock(&ctx->lock);

	tensor_ctx_close(ctx);
	KUNIT_EXPECT_EQ(test, fake_iommu_active_maps(), 0u);
	KUNIT_EXPECT_EQ(test, refcount_read(&bo1.pages_pin_count), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&bo2.pages_pin_count), 1);
	KUNIT_EXPECT_EQ(test, kref_read(&bo1.base.refcount), 1u);
	KUNIT_EXPECT_EQ(test, kref_read(&bo2.base.refcount), 1u);
}

static void tensor_test_detach_before_client_unmap(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct drm_gem_shmem_object bo = {};
	struct page *pages[1];
	struct tensor_ctx *ctx;
	u64 iova = 0;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);
	kunit_activate_static_stub(test, tensor_window, fake_window);

	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);

	pages[0] = virt_to_page(fake_mem);
	bo.pages = pages;
	bo.base.dev = &c->tpu.drm;
	bo.base.size = PAGE_SIZE;
	kref_init(&bo.base.refcount);
	refcount_set(&bo.pages_pin_count, 1);

	mutex_lock(&ctx->lock);
	KUNIT_ASSERT_EQ(test, tensor_map_bo(ctx, &bo, &iova), 0);
	mutex_unlock(&ctx->lock);

	tensor_ctx_close(ctx);
	KUNIT_EXPECT_GT(test, fake_iommu.unmap_calls, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_at_first_unmap, 1u);
	KUNIT_EXPECT_EQ(test, fake_iommu_active_maps(), 0u);
}

static void tensor_test_map_unmap_ioctl(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct drm_tensor_tpu_map_bo map_args = {};
	struct drm_tensor_tpu_unmap_bo unmap_args = {};
	struct drm_gem_shmem_object bo = {};
	struct drm_file file = {};
	struct tensor_ctx *ctx;
	u64 iova = 0;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);
	file.driver_priv = ctx;

	/* MAP_BO validation errors. */
	KUNIT_EXPECT_EQ(test, tensor_ioctl_map(&c->tpu.drm, &map_args, &file), -EINVAL);
	map_args.size = sizeof(map_args);
	map_args.handle = 1;
	map_args.flags = 1;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_map(&c->tpu.drm, &map_args, &file), -EINVAL);
	map_args.flags = 0;
	map_args.reserved = 1;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_map(&c->tpu.drm, &map_args, &file), -EINVAL);
	map_args.reserved = 0;
	map_args.iova = PAGE_SIZE;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_map(&c->tpu.drm, &map_args, &file), -EINVAL);

	/* UNMAP_BO validation and job_inflight busy check. */
	KUNIT_EXPECT_EQ(test, tensor_ioctl_unmap(&c->tpu.drm, &unmap_args, &file), -EINVAL);
	unmap_args.size = sizeof(unmap_args);
	unmap_args.flags = 1;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_unmap(&c->tpu.drm, &unmap_args, &file), -EINVAL);
	unmap_args.flags = 0;
	unmap_args.iova = SZ_1G;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_unmap(&c->tpu.drm, &unmap_args, &file), -ENOENT);

	ctx->job_inflight = true;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_unmap(&c->tpu.drm, &unmap_args, &file), -EBUSY);

	/* Stopped TPU returns -ENODEV from tensor_map_bo(), not -EIO. */
	ctx->job_inflight = false;
	c->hw.fw_running = false;
	bo.base.size = PAGE_SIZE;
	mutex_lock(&ctx->lock);
	KUNIT_EXPECT_EQ(test, tensor_map_bo(ctx, &bo, &iova), -ENODEV);
	mutex_unlock(&ctx->lock);

	/* Closing a context with an in-flight job quarantines without releasing VMBOX. */
	c->hw.fw_running = true;
	ctx->job_inflight = true;
	tensor_ctx_close(ctx);
	KUNIT_EXPECT_TRUE(test, ctx->quarantined);
	KUNIT_EXPECT_TRUE(test, c->hw.dead);
	KUNIT_EXPECT_EQ(test, fake_vmbox.release_calls, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 0u);
	tensor_ctx_put(ctx);
}

static void tensor_test_review_b_hardening(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_tpu_mbox *mb = &c->hw.vii;
	struct drm_tensor_tpu_map_bo map_args = {};
	struct drm_tensor_tpu_unmap_bo unmap_args = {};
	struct drm_gem_shmem_object bo1 = {}, bo2 = {};
	struct page *pages1[2], *pages2[2];
	struct tensor_vii_cmd cmd = {};
	struct tensor_job job_a = {}, job_b = {};
	struct drm_file file = {};
	struct tensor_ctx *a, *b;
	u64 iova2 = 0;
	int handle;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);
	kunit_activate_static_stub(test, tensor_window, fake_window);
	mb->enabled = true;

	/* 1. Corrupted MBOX_CMD_HEAD in publish must latch protocol_error and wake waiters. */
	a = tensor_ctx_create(&c->tpu);
	b = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, a);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, b);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(a), 0);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(b), 0);

	KUNIT_ASSERT_EQ(test, tensor_vii_publish(mb, a->pasid, &cmd, &job_a), 0);
	writel(mb->queue_size, mb->base + 0x1008);
	KUNIT_EXPECT_EQ(test, tensor_vii_publish(mb, b->pasid, &cmd, &job_b), -EPROTO);
	KUNIT_EXPECT_TRUE(test, mb->protocol_error);
	KUNIT_EXPECT_TRUE(test, completion_done(&job_a.done));
	KUNIT_EXPECT_EQ(test, tensor_vii_wait(a, &job_a, 0), -EPROTO);
	mutex_unlock(&a->lock);
	tensor_ctx_close(a);
	tensor_ctx_close(b);
	tensor_ctx_put(a);
	tensor_ctx_put(b);

	/* Reset for range gap, ioctl round-trip, and short client unmap checks. */
	c->hw.dead = false;
	c->hw.shutdown_uncertain = false;
	mb->protocol_error = false;
	mb->enabled = true;
	writel(0, mb->base + 0x1008);
	memset(&fake_iommu, 0, sizeof(fake_iommu));
	memset(&fake_vmbox, 0, sizeof(fake_vmbox));

	/* 2. Mid-window shared map leaves lower gap usable and skips over itself. */
	c->hw.shared_maps[c->hw.num_shared_maps++] = (struct tensor_shared_map){
		.daddr = SZ_1G + 2 * PAGE_SIZE,
		.paddr = fake_base,
		.size = PAGE_SIZE,
	};
	pages1[0] = virt_to_page(fake_mem);
	pages1[1] = virt_to_page(fake_mem + PAGE_SIZE);
	bo1.pages = pages1;
	bo1.base.dev = &c->tpu.drm;
	bo1.base.size = PAGE_SIZE;
	kref_init(&bo1.base.refcount);
	refcount_set(&bo1.pages_pin_count, 1);

	pages2[0] = virt_to_page(fake_mem + 2 * PAGE_SIZE);
	pages2[1] = virt_to_page(fake_mem + 3 * PAGE_SIZE);
	bo2.pages = pages2;
	bo2.base.dev = &c->tpu.drm;
	bo2.base.size = 2 * PAGE_SIZE;
	kref_init(&bo2.base.refcount);
	refcount_set(&bo2.pages_pin_count, 1);

	/* 3. End-to-end MAP_BO / UNMAP_BO ioctls with initialized GEM handle table. */
	spin_lock_init(&file.table_lock);
	idr_init(&file.object_idr);
	handle = idr_alloc(&file.object_idr, &bo1.base, 1, 0, GFP_KERNEL);
	KUNIT_ASSERT_GT(test, handle, 0);

	a = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, a);
	file.driver_priv = a;

	map_args.size = sizeof(map_args);
	map_args.handle = handle + 99;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_map(&c->tpu.drm, &map_args, &file), -ENOENT);

	/* Stopped TPU refuses MAP_BO with -ENODEV without activating VMBOX. */
	c->hw.fw_running = false;
	map_args.handle = handle;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_map(&c->tpu.drm, &map_args, &file), -ENODEV);
	KUNIT_EXPECT_EQ(test, fake_vmbox.alloc_calls, 0u);

	/* Running TPU activates lazily, maps bo1 into lower gap, and unmaps cleanly. */
	c->hw.fw_running = true;
	KUNIT_ASSERT_EQ(test, tensor_ioctl_map(&c->tpu.drm, &map_args, &file), 0);
	KUNIT_EXPECT_EQ(test, map_args.iova, (u64)SZ_1G);
	KUNIT_EXPECT_EQ(test, fake_vmbox.alloc_calls, 1u);

	mutex_lock(&a->lock);
	KUNIT_ASSERT_EQ(test, tensor_map_bo(a, &bo2, &iova2), 0);
	KUNIT_EXPECT_EQ(test, iova2, (u64)SZ_1G + 3 * PAGE_SIZE);
	mutex_unlock(&a->lock);

	unmap_args.size = sizeof(unmap_args);
	unmap_args.iova = map_args.iova;
	KUNIT_ASSERT_EQ(test, tensor_ioctl_unmap(&c->tpu.drm, &unmap_args, &file), 0);
	KUNIT_EXPECT_EQ(test, refcount_read(&bo1.pages_pin_count), 1);

	/* 4. Short client unmap during close quarantines without freeing domain. */
	fake_iommu.fail_unmap_at = fake_iommu.unmap_calls + 1;
	tensor_ctx_get(a);
	tensor_ctx_close(a);
	KUNIT_EXPECT_TRUE(test, a->quarantined);
	KUNIT_EXPECT_TRUE(test, c->hw.dead);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 1u);
	KUNIT_EXPECT_EQ(test, fake_iommu.active_domains, 1u);
	KUNIT_EXPECT_EQ(test, refcount_read(&bo2.pages_pin_count), 2);

	idr_destroy(&file.object_idr);
	if (a->quarantined)
		tensor_ctx_put(a);
	tensor_ctx_put(a);
}

struct tensor_submit_worker {
	struct kunit *test;
	struct tensor_ctx *ctx;
	struct drm_gem_shmem_object *cmd_bo;
	struct drm_gem_shmem_object *resp_bo;
	const void *bytes;
	u32 size;
	struct drm_syncobj *sync;
	struct iosys_map output;
	long timeout;
	int ret;
	struct completion done;
};

static int tensor_submit_worker_fn(void *data)
{
	struct tensor_submit_worker *w = data;

	current->kunit_test = w->test;
	w->ret = tensor_submit_vii(w->ctx, w->cmd_bo, w->resp_bo, w->bytes,
				   w->size, w->sync, &w->output, 0, w->timeout);
	current->kunit_test = NULL;
	complete(&w->done);
	return 0;
}

struct tensor_fence_probe {
	struct dma_fence_cb cb;
	const struct drm_tensor_tpu_response *resp;
	struct drm_tensor_tpu_response seen;
	bool fired;
	unsigned int unmaps;
};

static void tensor_fence_probe_cb(struct dma_fence *fence,
				  struct dma_fence_cb *cb)
{
	struct tensor_fence_probe *p =
		container_of(cb, struct tensor_fence_probe, cb);

	p->unmaps = fake_dma.unmaps;
	p->seen = *p->resp;
	p->fired = true;
}

static bool tensor_wait_for_pending(struct tensor_tpu_mbox *mb, u32 pasid,
				    struct drm_syncobj *sync,
				    struct dma_fence **out_fence)
{
	unsigned int i;

	for (i = 0; i < 200; i++) {
		struct dma_fence *f = drm_syncobj_fence_get(sync);

		if (f && READ_ONCE(mb->pending[pasid])) {
			*out_fence = f;
			return true;
		}
		dma_fence_put(f);
		usleep_range(1000, 2000);
	}
	return false;
}

static void tensor_deliver_vii_resp(struct tensor_tpu_mbox *mb, u32 client_id,
				    u32 seq, u16 code, u8 payload0)
{
	struct tensor_vii_resp *ring = mb->resp_vaddr;
	u32 tail = readl(mb->base + 0x1810);
	u32 pos = tail & (TPU_CIRC_QUEUE_WRAP_BIT - 1);
	u32 wrap = tail & TPU_CIRC_QUEUE_WRAP_BIT;

	memset(&ring[pos], 0, sizeof(ring[pos]));
	ring[pos].client_id = cpu_to_le32(client_id);
	ring[pos].seq = cpu_to_le32(seq);
	ring[pos].code = cpu_to_le16(code);
	ring[pos].payload[0] = payload0;
	pos++;
	if (pos >= mb->queue_size) {
		pos = 0;
		wrap ^= TPU_CIRC_QUEUE_WRAP_BIT;
	}
	writel(wrap | pos, mb->base + 0x1810);
	writel(1, mb->base + 0x1808);
	tensor_vii_irq_handler(0, mb);
}

static void tensor_test_submit_v2_validation(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct drm_tensor_tpu_submit_v2 args = {};
	struct drm_gem_shmem_object *mapped_bo, *resp_bo, *cmd_bo, *imported_bo;
	struct drm_tensor_tpu_response resp_buf = {};
	struct page *pages[1];
	struct drm_file *file;
	struct drm_syncobj *sync;
	struct iosys_map output;
	struct tensor_ctx *ctx;
	int h_resp, h_cmd, h_imp;
	u32 h_sync = 0;
	u64 iova = 0;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);
	kunit_activate_static_stub(test, tensor_window, fake_window);
	KUNIT_ASSERT_EQ(test, drm_syncobj_create(&sync, 0, NULL), 0);

	file = kunit_kzalloc(test, sizeof(*file), GFP_KERNEL);
	mapped_bo = kunit_kzalloc(test, sizeof(*mapped_bo), GFP_KERNEL);
	resp_bo = kunit_kzalloc(test, sizeof(*resp_bo), GFP_KERNEL);
	cmd_bo = kunit_kzalloc(test, sizeof(*cmd_bo), GFP_KERNEL);
	imported_bo = kunit_kzalloc(test, sizeof(*imported_bo), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, file);
	KUNIT_ASSERT_NOT_NULL(test, mapped_bo);
	KUNIT_ASSERT_NOT_NULL(test, resp_bo);
	KUNIT_ASSERT_NOT_NULL(test, cmd_bo);
	KUNIT_ASSERT_NOT_NULL(test, imported_bo);

	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	file->driver_priv = ctx;
	spin_lock_init(&file->table_lock);
	idr_init(&file->object_idr);
	xa_init_flags(&file->syncobj_xa, XA_FLAGS_ALLOC1);

	resp_bo->base.dev = &c->tpu.drm;
	resp_bo->base.size = PAGE_SIZE;
	kref_init(&resp_bo->base.refcount);
	cmd_bo->base.dev = &c->tpu.drm;
	cmd_bo->base.size = PAGE_SIZE;
	kref_init(&cmd_bo->base.refcount);
	imported_bo->base.dev = &c->tpu.drm;
	imported_bo->base.size = PAGE_SIZE;
	imported_bo->base.import_attach = (void *)1;
	kref_init(&imported_bo->base.refcount);

	h_resp = idr_alloc(&file->object_idr, &resp_bo->base, 1, 0, GFP_KERNEL);
	h_cmd = idr_alloc(&file->object_idr, &cmd_bo->base, 1, 0, GFP_KERNEL);
	h_imp = idr_alloc(&file->object_idr, &imported_bo->base, 1, 0, GFP_KERNEL);
	KUNIT_ASSERT_EQ(test, xa_alloc(&file->syncobj_xa, &h_sync, sync,
				       xa_limit_32b, GFP_KERNEL), 0);
	KUNIT_ASSERT_GT(test, h_resp, 0);
	KUNIT_ASSERT_GT(test, h_cmd, 0);
	KUNIT_ASSERT_GT(test, h_imp, 0);
	KUNIT_ASSERT_GT(test, h_sync, 0u);

	/* Bad size, flags, handles, alignment, cmd_size/handle mismatch, oversize. */
	KUNIT_EXPECT_EQ(test, tensor_ioctl_submit_v2(&c->tpu.drm, &args, file), -EINVAL);
	args.size = sizeof(args);
	args.resp_handle = h_resp;
	args.out_syncobj = h_sync;
	args.flags = 1;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_submit_v2(&c->tpu.drm, &args, file), -EINVAL);
	args.flags = 0;
	args.resp_offset = 8;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_submit_v2(&c->tpu.drm, &args, file), -EINVAL);
	args.resp_offset = 0;
	args.cmd_offset = 16;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_submit_v2(&c->tpu.drm, &args, file), -EINVAL);
	args.cmd_offset = 0;
	args.cmd_size = 16;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_submit_v2(&c->tpu.drm, &args, file), -EINVAL);
	args.cmd_handle = h_cmd;
	args.cmd_size = 4097;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_submit_v2(&c->tpu.drm, &args, file), -E2BIG);

	/* Handle lookup, import rejection, bounds overflow, and cmd == resp. */
	args.cmd_size = 0;
	args.cmd_handle = 0;
	args.out_syncobj = h_sync + 99;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_submit_v2(&c->tpu.drm, &args, file), -ENOENT);
	args.out_syncobj = h_sync;
	args.resp_handle = h_imp + 99;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_submit_v2(&c->tpu.drm, &args, file), -ENOENT);
	args.resp_handle = h_imp;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_submit_v2(&c->tpu.drm, &args, file), -EOPNOTSUPP);
	args.resp_handle = h_resp;
	args.resp_offset = PAGE_SIZE - 32;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_submit_v2(&c->tpu.drm, &args, file), -EINVAL);
	args.resp_offset = U64_MAX - 15;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_submit_v2(&c->tpu.drm, &args, file), -EINVAL);
	args.resp_offset = 0;
	args.cmd_size = 16;
	args.cmd_handle = h_imp + 99;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_submit_v2(&c->tpu.drm, &args, file), -ENOENT);
	args.cmd_handle = h_imp;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_submit_v2(&c->tpu.drm, &args, file), -EOPNOTSUPP);
	args.cmd_handle = h_cmd;
	args.cmd_offset = PAGE_SIZE - 8;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_submit_v2(&c->tpu.drm, &args, file), -EINVAL);
	args.cmd_offset = U64_MAX;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_submit_v2(&c->tpu.drm, &args, file), -EINVAL);
	args.cmd_offset = 0;
	args.cmd_handle = h_resp;
	KUNIT_EXPECT_EQ(test, tensor_ioctl_submit_v2(&c->tpu.drm, &args, file), -EINVAL);

	/* Refused when client VMBOX is not active (never activates or starts TPU). */
	iosys_map_set_vaddr(&output, &resp_buf);
	KUNIT_EXPECT_EQ(test,
			tensor_submit_vii(ctx, NULL, resp_bo, NULL, 0, sync,
					  &output, 0, 0),
			-ENODEV);
	KUNIT_EXPECT_EQ(test, fake_vmbox.alloc_calls, 0u);

	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);

	/* Each client gate must reject before fence allocation or publication. */
	KUNIT_ASSERT_TRUE(test, test_bit(ctx->pasid, &c->hw.enabled_pasids));
	ctx->vmbox_active = false;
	KUNIT_EXPECT_EQ(test,
			tensor_submit_vii(ctx, NULL, resp_bo, NULL, 0, sync,
					  &output, 0, 0),
			-ENODEV);
	KUNIT_EXPECT_EQ(test, ctx->fence_seqno, 0ull);
	KUNIT_EXPECT_FALSE(test, ctx->submitted);
	KUNIT_EXPECT_NULL(test, c->hw.vii.pending[ctx->pasid]);
	ctx->vmbox_active = true;

	ctx->job_inflight = true;
	KUNIT_EXPECT_EQ(test,
			tensor_submit_vii(ctx, NULL, resp_bo, NULL, 0, sync,
					  &output, 0, 0),
			-EBUSY);
	KUNIT_EXPECT_EQ(test, ctx->fence_seqno, 0ull);
	KUNIT_EXPECT_FALSE(test, ctx->submitted);
	KUNIT_EXPECT_NULL(test, c->hw.vii.pending[ctx->pasid]);
	ctx->job_inflight = false;

	/* Refused when TPU is not running. */
	c->hw.fw_running = false;
	KUNIT_EXPECT_EQ(test,
			tensor_submit_vii(ctx, NULL, resp_bo, NULL, 0, sync,
					  &output, 0, 0),
			-ENODEV);
	c->hw.fw_running = true;

	/* TPU-mapped BO cannot be used as resp_bo or cmd_bo. */
	pages[0] = virt_to_page(fake_mem);
	mapped_bo->pages = pages;
	mapped_bo->base.dev = &c->tpu.drm;
	mapped_bo->base.size = PAGE_SIZE;
	kref_init(&mapped_bo->base.refcount);
	refcount_set(&mapped_bo->pages_pin_count, 1);
	mutex_lock(&ctx->lock);
	KUNIT_ASSERT_EQ(test, tensor_map_bo(ctx, mapped_bo, &iova), 0);
	mutex_unlock(&ctx->lock);

	KUNIT_EXPECT_EQ(test,
			tensor_submit_vii(ctx, NULL, mapped_bo, NULL, 0, sync,
					  &output, 0, 0),
			-EBUSY);
	KUNIT_EXPECT_EQ(test,
			tensor_submit_vii(ctx, mapped_bo, resp_bo, "hi", 2,
					  sync, &output, 0, 0),
			-EBUSY);

	xa_destroy(&file->syncobj_xa);
	idr_destroy(&file->object_idr);
	drm_syncobj_put(sync);
	tensor_ctx_close(ctx);
}

static void tensor_test_submit_v2_delivery(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_tpu_mbox *mb = &c->hw.vii;
	struct drm_gem_shmem_object resp_bo = {};
	struct drm_tensor_tpu_response resp_buf = {};
	struct tensor_fence_probe probe = { .resp = &resp_buf };
	struct drm_gem_shmem_object data = {};
	struct page *pages[2];
	u64 iova;
	struct tensor_submit_worker w = {};
	struct drm_syncobj *sync;
	struct dma_fence *fence = NULL;
	struct tensor_ctx *a, *b;
	struct tensor_vii_cmd *cmd_ring;
	struct task_struct *task;
	size_t avail_before;
	u8 large_cmd[128];
	u32 seq, bounce_addr;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);
	mb->enabled = true;
	cmd_ring = mb->cmd_vaddr;
	fake_dma.mb = mb;
	KUNIT_ASSERT_EQ(test, drm_syncobj_create(&sync, 0, NULL), 0);

	a = tensor_ctx_create(&c->tpu);
	b = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, a);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, b);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(a), 0);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(b), 0);

	kunit_activate_static_stub(test, tensor_window, fake_window);
	pages[0] = virt_to_page(fake_mem);
	pages[1] = virt_to_page(fake_mem + 2 * PAGE_SIZE);
	data.pages = pages;
	data.base.size = 2 * PAGE_SIZE;
	data.base.dev = &c->tpu.drm;
	kref_init(&data.base.refcount);
	refcount_set(&data.pages_pin_count, 1);
	mutex_lock(&a->lock);
	KUNIT_ASSERT_EQ(test, tensor_map_bo(a, &data, &iova), 0);
	mutex_unlock(&a->lock);

	/* 1. Inline command: wrong-client response ignored; result written before fence signals. */
	w.test = test;
	w.ctx = a;
	w.resp_bo = &resp_bo;
	w.bytes = "inline-cmd";
	w.size = 10;
	w.sync = sync;
	iosys_map_set_vaddr(&w.output, &resp_buf);
	w.timeout = msecs_to_jiffies(2000);
	init_completion(&w.done);

	task = kthread_run(tensor_submit_worker_fn, &w, "tensor-sub-1");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	KUNIT_ASSERT_TRUE(test, tensor_wait_for_pending(mb, a->pasid, sync, &fence));
	seq = mb->pending[a->pasid]->seq;
	KUNIT_EXPECT_EQ(test, cmd_ring[0].type, 0u);
	KUNIT_EXPECT_EQ(test, fake_dma.maps, 1u);
	KUNIT_EXPECT_EQ(test, fake_dma.bytes, 2 * PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, fake_dma.tail_at_map, 0u);
	KUNIT_EXPECT_EQ(test, fake_dma.unmaps, 0u);
	KUNIT_ASSERT_EQ(test, dma_fence_add_callback(fence, &probe.cb,
						     tensor_fence_probe_cb), 0);

	/* Wrong client_id with matching seq must be ignored. */
	tensor_deliver_vii_resp(mb, b->pasid, seq, 0, 0x99);
	KUNIT_EXPECT_FALSE(test, dma_fence_is_signaled(fence));
	KUNIT_EXPECT_FALSE(test, probe.fired);

	/* Matching client_id completes and writes response BEFORE fence signals. */
	tensor_deliver_vii_resp(mb, a->pasid, seq, 0, 0x5a);
	wait_for_completion(&w.done);
	KUNIT_EXPECT_EQ(test, w.ret, 0);
	KUNIT_EXPECT_TRUE(test, probe.fired);
	KUNIT_EXPECT_EQ(test, probe.unmaps, 1u);
	KUNIT_EXPECT_EQ(test, probe.seen.payload[0], 0x5a);
	KUNIT_EXPECT_EQ(test, fake_dma.unmaps, 1u);
	KUNIT_EXPECT_EQ(test, probe.seen.code, 0);
	KUNIT_EXPECT_EQ(test, probe.seen.status, 0);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence), 1);
	dma_fence_put(fence);

	/* 2. Large command (> 96 bytes): bounce contents, alignment, pool free, and -EIO on fw err. */
	avail_before = gen_pool_avail(c->hw.iremap_pool);
	memset(large_cmd, 0x3c, sizeof(large_cmd));
	memset(&resp_buf, 0, sizeof(resp_buf));
	w.bytes = large_cmd;
	w.size = sizeof(large_cmd);
	reinit_completion(&w.done);
	fence = NULL;

	task = kthread_run(tensor_submit_worker_fn, &w, "tensor-sub-2");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	KUNIT_ASSERT_TRUE(test, tensor_wait_for_pending(mb, a->pasid, sync, &fence));
	seq = mb->pending[a->pasid]->seq;
	KUNIT_EXPECT_EQ(test, cmd_ring[1].type, 1u);
	bounce_addr = le32_to_cpup((__le32 *)cmd_ring[1].payload);
	KUNIT_EXPECT_TRUE(test, IS_ALIGNED(bounce_addr, 16));
	KUNIT_EXPECT_GE(test, (u64)bounce_addr, (u64)c->hw.iremap_base_daddr);
	KUNIT_EXPECT_EQ(test, le32_to_cpup((__le32 *)(cmd_ring[1].payload + 4)),
			(u32)sizeof(large_cmd));
	KUNIT_EXPECT_EQ(test,
			memcmp((u8 *)c->hw.iremap_base_vaddr +
			       (bounce_addr - c->hw.iremap_base_daddr),
			       large_cmd, sizeof(large_cmd)),
			0);

	tensor_deliver_vii_resp(mb, a->pasid, seq, 7, 0x11);
	wait_for_completion(&w.done);
	KUNIT_EXPECT_EQ(test, w.ret, -EIO);
	KUNIT_EXPECT_EQ(test, fake_dma.maps, 2u);
	KUNIT_EXPECT_EQ(test, fake_dma.unmaps, 2u);
	KUNIT_EXPECT_EQ(test, fake_dma.tail_at_map, 1u);
	KUNIT_EXPECT_EQ(test, resp_buf.code, 7);
	KUNIT_EXPECT_EQ(test, resp_buf.status, -EIO);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence), -EIO);
	KUNIT_EXPECT_FALSE(test, c->hw.dead);
	KUNIT_EXPECT_EQ(test, gen_pool_avail(c->hw.iremap_pool), avail_before);
	dma_fence_put(fence);

	drm_syncobj_put(sync);
	tensor_ctx_close(a);
	tensor_ctx_close(b);
}

static void tensor_test_submit_v2_concurrency(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_tpu_mbox *mb = &c->hw.vii;
	struct drm_gem_shmem_object resp_bo = {}, mapped_bo = {}, bo2 = {};
	struct page *pages1[1], *pages2[1];
	struct drm_tensor_tpu_response resp_buf = {};
	struct drm_tensor_tpu_unmap_bo unmap_args = {
		.size = sizeof(unmap_args),
	};
	struct tensor_submit_worker w = {};
	struct drm_file file = {};
	struct drm_syncobj *sync, *sync2;
	struct dma_fence *fence = NULL;
	struct tensor_ctx *ctx;
	struct task_struct *task;
	u64 iova = 0, iova2 = 0;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);
	kunit_activate_static_stub(test, tensor_window, fake_window);
	mb->enabled = true;
	KUNIT_ASSERT_EQ(test, drm_syncobj_create(&sync, 0, NULL), 0);
	KUNIT_ASSERT_EQ(test, drm_syncobj_create(&sync2, 0, NULL), 0);

	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);
	file.driver_priv = ctx;

	pages1[0] = virt_to_page(fake_mem);
	mapped_bo.pages = pages1;
	mapped_bo.base.dev = &c->tpu.drm;
	mapped_bo.base.size = PAGE_SIZE;
	kref_init(&mapped_bo.base.refcount);
	refcount_set(&mapped_bo.pages_pin_count, 1);

	pages2[0] = virt_to_page(fake_mem + PAGE_SIZE);
	bo2.pages = pages2;
	bo2.base.dev = &c->tpu.drm;
	bo2.base.size = PAGE_SIZE;
	kref_init(&bo2.base.refcount);
	refcount_set(&bo2.pages_pin_count, 1);

	mutex_lock(&ctx->lock);
	KUNIT_ASSERT_EQ(test, tensor_map_bo(ctx, &mapped_bo, &iova), 0);
	mutex_unlock(&ctx->lock);
	unmap_args.iova = iova;

	/* Start a NULL command (cmd_size == 0) that blocks waiting for reply. */
	w.test = test;
	w.ctx = ctx;
	w.resp_bo = &resp_bo;
	w.size = 0;
	w.sync = sync;
	iosys_map_set_vaddr(&w.output, &resp_buf);
	w.timeout = msecs_to_jiffies(2000);
	init_completion(&w.done);

	task = kthread_run(tensor_submit_worker_fn, &w, "tensor-sub-conc");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	KUNIT_ASSERT_TRUE(test, tensor_wait_for_pending(mb, ctx->pasid, sync, &fence));
	KUNIT_EXPECT_EQ(test, ((struct tensor_vii_cmd *)mb->cmd_vaddr)[0].type, 3u);

	/* Second submit on same client returns -EBUSY without touching sync2. */
	KUNIT_EXPECT_EQ(test,
			tensor_submit_vii(ctx, NULL, &resp_bo, NULL, 0, sync2,
					  &w.output, 0, 0),
			-EBUSY);
	KUNIT_EXPECT_NULL(test, drm_syncobj_fence_get(sync2));

	KUNIT_EXPECT_EQ(test, fake_dma.maps, 1u);
	KUNIT_EXPECT_EQ(test, fake_dma.unmaps, 0u);
	/* Unmap of a mapped BO and map of a new BO both return -EBUSY during a job. */
	KUNIT_EXPECT_EQ(test, tensor_ioctl_unmap(&c->tpu.drm, &unmap_args, &file), -EBUSY);
	mutex_lock(&ctx->lock);
	KUNIT_EXPECT_EQ(test, tensor_map_bo(ctx, &bo2, &iova2), -EBUSY);
	mutex_unlock(&ctx->lock);

	/* Close during a job quarantines and wakes the submitter with -ESHUTDOWN. */
	tensor_ctx_get(ctx);
	tensor_ctx_close(ctx);
	wait_for_completion(&w.done);
	KUNIT_EXPECT_EQ(test, w.ret, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, resp_buf.status, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence), -ESHUTDOWN);
	KUNIT_EXPECT_TRUE(test, ctx->quarantined);
	KUNIT_EXPECT_TRUE(test, c->hw.dead);
	KUNIT_EXPECT_EQ(test, fake_vmbox.release_calls, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 0u);
	KUNIT_EXPECT_EQ(test, refcount_read(&mapped_bo.pages_pin_count), 2);
	KUNIT_EXPECT_EQ(test, fake_dma.maps, 1u);
	KUNIT_EXPECT_EQ(test, fake_dma.unmaps, 0u);

	dma_fence_put(fence);
	drm_syncobj_put(sync);
	drm_syncobj_put(sync2);
	if (ctx->quarantined)
		tensor_ctx_put(ctx);
	tensor_ctx_put(ctx);
}

static void tensor_test_submit_v2_unbind(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_tpu_mbox *mb = &c->hw.vii;
	struct drm_gem_shmem_object resp_bo = {};
	struct drm_tensor_tpu_response resp_buf = {};
	struct tensor_submit_worker w = {};
	struct drm_syncobj *sync;
	struct dma_fence *fence = NULL;
	struct tensor_ctx *ctx;
	struct task_struct *task;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);
	mb->enabled = true;
	KUNIT_ASSERT_EQ(test, drm_syncobj_create(&sync, 0, NULL), 0);

	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);

	w.test = test;
	w.ctx = ctx;
	w.resp_bo = &resp_bo;
	w.size = 0;
	w.sync = sync;
	iosys_map_set_vaddr(&w.output, &resp_buf);
	w.timeout = msecs_to_jiffies(2000);
	init_completion(&w.done);

	task = kthread_run(tensor_submit_worker_fn, &w, "tensor-sub-unbind");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	KUNIT_ASSERT_TRUE(test, tensor_wait_for_pending(mb, ctx->pasid, sync, &fence));

	/* Unbind (fini_all) during a job quarantines and wakes the submitter. */
	tensor_ctx_fini_all(&c->tpu);
	wait_for_completion(&w.done);
	KUNIT_EXPECT_EQ(test, w.ret, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, resp_buf.status, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence), -ESHUTDOWN);
	KUNIT_EXPECT_TRUE(test, ctx->quarantined);
	KUNIT_EXPECT_TRUE(test, c->hw.dead);
	KUNIT_EXPECT_EQ(test, fake_vmbox.release_calls, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 0u);

	dma_fence_put(fence);
	drm_syncobj_put(sync);
	tensor_ctx_close(ctx);
	tensor_ctx_put(ctx);
}

static void tensor_test_dma_rollback(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct drm_gem_shmem_object data[2] = {}, resp = {};
	struct drm_tensor_tpu_response response = {};
	struct page *pages[2];
	struct tensor_ctx *ctx;
	struct drm_syncobj *sync;
	struct iosys_map output;
	u64 iova;
	int i;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);
	kunit_activate_static_stub(test, tensor_window, fake_window);
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);
	KUNIT_ASSERT_EQ(test, drm_syncobj_create(&sync, 0, NULL), 0);
	iosys_map_set_vaddr(&output, &response);
	mutex_lock(&ctx->lock);
	for (i = 0; i < ARRAY_SIZE(data); i++) {
		pages[i] = virt_to_page(fake_mem + i * PAGE_SIZE);
		data[i].pages = &pages[i];
		data[i].base.size = PAGE_SIZE;
		data[i].base.dev = &c->tpu.drm;
		kref_init(&data[i].base.refcount);
		refcount_set(&data[i].pages_pin_count, 1);
		KUNIT_EXPECT_EQ(test, tensor_map_bo(ctx, &data[i], &iova), 0);
	}
	mutex_unlock(&ctx->lock);

	c->hw.vii.enabled = true;
	fake_dma.fail_at = 2;
	KUNIT_EXPECT_EQ(test, tensor_submit_vii(ctx, NULL, &resp, NULL, 0,
						sync, &output, 0, 0), -ENOMEM);
	KUNIT_EXPECT_EQ(test, fake_dma.maps, 2u);
	KUNIT_EXPECT_EQ(test, fake_dma.unmaps, 1u);
	KUNIT_EXPECT_EQ(test, c->hw.vii.cmd_tail, 0u);
	KUNIT_EXPECT_NULL(test, drm_syncobj_fence_get(sync));
	KUNIT_EXPECT_FALSE(test, ctx->job_inflight);

	/* A disabled ring rejects publication after both transfers. */
	c->hw.vii.enabled = false;
	KUNIT_EXPECT_EQ(test, tensor_submit_vii(ctx, NULL, &resp, NULL, 0,
						sync, &output, 0, 0), -ENODEV);
	KUNIT_EXPECT_EQ(test, fake_dma.maps, 4u);
	KUNIT_EXPECT_EQ(test, fake_dma.unmaps, 3u);
	KUNIT_EXPECT_EQ(test, c->hw.vii.cmd_tail, 0u);
	KUNIT_EXPECT_NULL(test, drm_syncobj_fence_get(sync));
	KUNIT_EXPECT_FALSE(test, ctx->submitted);
	drm_syncobj_put(sync);
	tensor_ctx_close(ctx);
}

/* Interrupt the submitter like Ctrl-C does, while its job is still running. */
static int tensor_signalled_worker_fn(void *data)
{
	allow_signal(SIGINT);
	return tensor_submit_worker_fn(data);
}

static void tensor_test_submit_v2_signal(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_tpu_mbox *mb = &c->hw.vii;
	struct drm_gem_shmem_object resp_bo = {};
	struct drm_tensor_tpu_response resp_buf = {};
	struct tensor_submit_worker w = {};
	struct dma_fence *fence = NULL;
	struct drm_syncobj *sync;
	struct task_struct *task;
	struct tensor_ctx *ctx;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);
	mb->enabled = true;
	KUNIT_ASSERT_EQ(test, drm_syncobj_create(&sync, 0, NULL), 0);
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);

	w.test = test;
	w.ctx = ctx;
	w.resp_bo = &resp_bo;
	w.sync = sync;
	iosys_map_set_vaddr(&w.output, &resp_buf);
	w.timeout = msecs_to_jiffies(2000);
	init_completion(&w.done);
	task = kthread_run(tensor_signalled_worker_fn, &w, "tensor-sub-sig");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	KUNIT_ASSERT_TRUE(test, tensor_wait_for_pending(mb, ctx->pasid, sync, &fence));

	/* The job must keep its buffers and the TPU must stay usable. */
	send_sig(SIGINT, task, 1);
	msleep(50);
	KUNIT_EXPECT_FALSE(test, completion_done(&w.done));
	KUNIT_EXPECT_FALSE(test, c->hw.dead);

	tensor_deliver_vii_resp(mb, ctx->pasid, mb->next_seq, 0, 7);
	wait_for_completion(&w.done);
	KUNIT_EXPECT_EQ(test, w.ret, 0);
	KUNIT_EXPECT_EQ(test, resp_buf.status, 0);
	KUNIT_EXPECT_EQ(test, resp_buf.payload[0], 7);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence), 1);
	KUNIT_EXPECT_FALSE(test, c->hw.dead);
	KUNIT_EXPECT_FALSE(test, ctx->quarantined);

	dma_fence_put(fence);
	drm_syncobj_put(sync);
	if (ctx->quarantined)
		tensor_ctx_put(ctx);
	tensor_ctx_close(ctx);
}

static void tensor_test_submit_v2_timeout_and_dead(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_tpu_mbox *mb = &c->hw.vii;
	struct drm_gem_shmem_object resp_bo = {};
	struct drm_tensor_tpu_response resp_buf = {}, resp_dead = {};
	struct drm_syncobj *sync, *sync2;
	struct dma_fence *fence;
	struct iosys_map output, output2;
	struct tensor_ctx *ctx;
	size_t avail_before;
	u8 large_cmd[128] = { 1 };
	struct drm_gem_shmem_object data = {};
	struct page *page = virt_to_page(fake_mem);
	u64 iova;

	c->hw.reset_count = TENSOR_RESET_LIMIT;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);
	mb->enabled = true;
	KUNIT_ASSERT_EQ(test, drm_syncobj_create(&sync, 0, NULL), 0);
	KUNIT_ASSERT_EQ(test, drm_syncobj_create(&sync2, 0, NULL), 0);

	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);

	kunit_activate_static_stub(test, tensor_window, fake_window);
	data.pages = &page;
	data.base.size = PAGE_SIZE;
	data.base.dev = &c->tpu.drm;
	kref_init(&data.base.refcount);
	refcount_set(&data.pages_pin_count, 1);
	mutex_lock(&ctx->lock);
	KUNIT_EXPECT_EQ(test, tensor_map_bo(ctx, &data, &iova), 0);
	mutex_unlock(&ctx->lock);

	/* Timeout marks dead, quarantines ctx, retains large-cmd bounce, signals -ETIMEDOUT. */
	avail_before = gen_pool_avail(c->hw.iremap_pool);
	iosys_map_set_vaddr(&output, &resp_buf);
	KUNIT_EXPECT_EQ(test,
			tensor_submit_vii(ctx, NULL, &resp_bo, large_cmd,
					  sizeof(large_cmd), sync, &output, 0, 0),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, resp_buf.status, -ETIMEDOUT);
	fence = drm_syncobj_fence_get(sync);
	KUNIT_ASSERT_NOT_NULL(test, fence);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence), -ETIMEDOUT);
	dma_fence_put(fence);
	KUNIT_EXPECT_TRUE(test, ctx->quarantined);
	KUNIT_EXPECT_TRUE(test, c->hw.dead);
	KUNIT_EXPECT_EQ(test, gen_pool_avail(c->hw.iremap_pool),
			avail_before - ALIGN(sizeof(large_cmd), TPU_POOL_GRANULE));

	KUNIT_EXPECT_EQ(test, fake_dma.maps, 1u);
	KUNIT_EXPECT_EQ(test, fake_dma.unmaps, 0u);
	/* Dead device refuses subsequent submit without touching sync2 or resp_dead. */
	iosys_map_set_vaddr(&output2, &resp_dead);
	resp_dead.status = 123;
	KUNIT_EXPECT_EQ(test,
			tensor_submit_vii(ctx, NULL, &resp_bo, NULL, 0, sync2,
					  &output2, 0, 0),
			-EIO);
	KUNIT_EXPECT_NULL(test, drm_syncobj_fence_get(sync2));
	KUNIT_EXPECT_EQ(test, resp_dead.status, 123);

	drm_syncobj_put(sync);
	drm_syncobj_put(sync2);
	tensor_ctx_close(ctx);
	tensor_ctx_put(ctx);
}

static void tensor_test_vii_jobs(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_tpu_mbox *mb = &c->hw.vii;
	struct tensor_vii_cmd cmd = {};
	struct tensor_job a = {}, b = {};
	struct tensor_vii_resp *ring;
	struct tensor_ctx *ctx;
	struct dma_fence *fence;

	c->hw.reset_count = TENSOR_RESET_LIMIT;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);
	mb->enabled = true;
	ring = mb->resp_vaddr;
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);
	KUNIT_ASSERT_EQ(test, tensor_vii_publish(mb, ctx->pasid, &cmd, &a), 0);
	KUNIT_ASSERT_EQ(test, tensor_vii_publish(mb, 2, &cmd, &b), 0);
	KUNIT_EXPECT_EQ(test, tensor_vii_publish(mb, 2, &cmd, &b), -EBUSY);
	mb->resp_head = mb->queue_size - 1;
	ring[mb->resp_head].seq = cpu_to_le32(a.seq);
	ring[mb->resp_head].client_id = cpu_to_le32(2);
	ring[0].seq = cpu_to_le32(b.seq);
	ring[0].client_id = cpu_to_le32(2);
	ring[0].payload[0] = 42;
	ring[1] = ring[0];
	ring[1].payload[0] = 17;
	writel(TPU_CIRC_QUEUE_WRAP_BIT | 2, mb->base + 0x1810);
	writel(1, mb->base + 0x1808);
	tensor_vii_irq_handler(0, mb);
	KUNIT_EXPECT_FALSE(test, completion_done(&a.done));
	KUNIT_EXPECT_TRUE(test, completion_done(&b.done));
	KUNIT_EXPECT_EQ(test, b.response.payload[0], 42);
	mutex_lock(&ctx->lock);
	fence = tensor_fence_create(ctx);
	mutex_unlock(&ctx->lock);
	KUNIT_ASSERT_NOT_NULL(test, fence);
	KUNIT_EXPECT_EQ(test, tensor_vii_wait(ctx, &a, 0), -ETIMEDOUT);
	mutex_unlock(&ctx->lock);
	dma_fence_set_error(fence, -ETIMEDOUT);
	dma_fence_signal(fence);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence), -ETIMEDOUT);
	dma_fence_put(fence);
	KUNIT_EXPECT_TRUE(test, ctx->quarantined);
	KUNIT_EXPECT_TRUE(test, c->hw.dead);
	KUNIT_EXPECT_NULL(test, mb->pending[ctx->pasid]);
	tensor_ctx_close(ctx);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 0u);
	tensor_ctx_put(ctx);
}

static void tensor_test_vii_wakeup_errors(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_tpu_mbox *mb = &c->hw.vii;
	struct tensor_vii_cmd cmd = {};
	struct tensor_job job = {};
	struct tensor_ctx *ctx;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);
	mb->enabled = true;

	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);

	/* Protocol error in VII IRQ must wake pending jobs and report -EPROTO. */
	KUNIT_ASSERT_EQ(test, tensor_vii_publish(mb, ctx->pasid, &cmd, &job), 0);
	writel(TPU_CIRC_QUEUE_MAX_SIZE + 5, mb->base + 0x1810);
	writel(1, mb->base + 0x1808);
	tensor_vii_irq_handler(0, mb);
	KUNIT_EXPECT_TRUE(test, mb->protocol_error);
	KUNIT_EXPECT_TRUE(test, completion_done(&job.done));
	KUNIT_EXPECT_EQ(test, tensor_vii_wait(ctx, &job, 0), -EPROTO);
	mutex_unlock(&ctx->lock);
	KUNIT_EXPECT_TRUE(test, ctx->quarantined);
	KUNIT_EXPECT_TRUE(test, c->hw.dead);
	tensor_ctx_close(ctx);
	tensor_ctx_put(ctx);

	/* Reset mailbox state to test IRQ disable waking pending VII jobs. */
	c->hw.dead = false;
	c->hw.shutdown_uncertain = false;
	mb->protocol_error = false;
	mb->enabled = true;
	writel(0, mb->base + 0x1810);

	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);
	memset(&job, 0, sizeof(job));
	KUNIT_ASSERT_EQ(test, tensor_vii_publish(mb, ctx->pasid, &cmd, &job), 0);
	tensor_vii_disable_irq(mb);
	KUNIT_EXPECT_FALSE(test, mb->enabled);
	KUNIT_EXPECT_TRUE(test, completion_done(&job.done));
	KUNIT_EXPECT_EQ(test, tensor_vii_wait(ctx, &job, 0), -ESHUTDOWN);
	mutex_unlock(&ctx->lock);
	KUNIT_EXPECT_TRUE(test, ctx->quarantined);
	KUNIT_EXPECT_TRUE(test, c->hw.dead);
	tensor_ctx_close(ctx);
	tensor_ctx_put(ctx);
}

static void tensor_test_fence_timeline(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *a, *b;
	struct dma_fence *f1, *f2, *fb;

	a = tensor_ctx_create(&c->tpu);
	b = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, a);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, b);

	mutex_lock(&a->lock);
	f1 = tensor_fence_create(a);
	f2 = tensor_fence_create(a);
	mutex_unlock(&a->lock);

	mutex_lock(&b->lock);
	fb = tensor_fence_create(b);
	mutex_unlock(&b->lock);

	KUNIT_ASSERT_NOT_NULL(test, f1);
	KUNIT_ASSERT_NOT_NULL(test, f2);
	KUNIT_ASSERT_NOT_NULL(test, fb);
	KUNIT_EXPECT_EQ(test, f1->context, f2->context);
	KUNIT_EXPECT_TRUE(test, dma_fence_is_later(f2, f1));
	KUNIT_EXPECT_NE(test, f1->context, fb->context);

	dma_fence_signal(f1);
	dma_fence_signal(f2);
	dma_fence_signal(fb);
	dma_fence_put(f1);
	dma_fence_put(f2);
	dma_fence_put(fb);
	tensor_ctx_close(a);
	tensor_ctx_close(b);
}

static void tensor_test_vmbox_lifecycle_two_clients(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *a, *b;
	u8 __iomem *vii_base;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);
	c->hw.vii.enabled = true;
	vii_base = c->hw.regs + TPU_MBOX_VII_OFFSET;

	a = tensor_ctx_create(&c->tpu);
	b = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, a);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, b);

	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(a), 0);
	KUNIT_EXPECT_EQ(test, fake_vmbox.alloc_calls, 1u);
	KUNIT_EXPECT_EQ(test, fake_vmbox.last_alloc_pasid, a->pasid);
	KUNIT_EXPECT_EQ(test, fake_vmbox.last_alloc_vcid, (u8)a->vcid);
	KUNIT_EXPECT_TRUE(test, fake_vmbox.last_alloc_first_open);
	KUNIT_EXPECT_TRUE(test, test_bit(a->pasid, &c->hw.enabled_pasids));

	/* Idempotent activation sends no duplicate ALLOCATE_VMBOX. */
	KUNIT_EXPECT_EQ(test, tensor_ctx_activate(a), 0);
	KUNIT_EXPECT_EQ(test, fake_vmbox.alloc_calls, 1u);

	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(b), 0);
	KUNIT_EXPECT_EQ(test, fake_vmbox.alloc_calls, 2u);
	KUNIT_EXPECT_NE(test, a->pasid, b->pasid);
	KUNIT_EXPECT_TRUE(test, test_bit(b->pasid, &c->hw.enabled_pasids));

	/* Closing a must leave b's response available to the IRQ. */
	((struct tensor_vii_resp *)c->hw.vii.resp_vaddr)->client_id = cpu_to_le32(b->pasid);
	writel(1, vii_base + 0x1810);
	tensor_ctx_close(a);
	KUNIT_EXPECT_EQ(test, fake_vmbox.release_calls, 1u);
	/* RELEASE_VMBOX must happen before iommu_detach_device_pasid(). */
	KUNIT_EXPECT_EQ(test, fake_vmbox.detach_at_last_release, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 1u);
	KUNIT_EXPECT_EQ(test, readl(vii_base + 0x180c), 0u);

	tensor_ctx_close(b);
	KUNIT_EXPECT_EQ(test, fake_vmbox.release_calls, 2u);
	KUNIT_EXPECT_EQ(test, fake_vmbox.detach_at_last_release, 1u);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 2u);
	KUNIT_EXPECT_EQ(test, c->hw.enabled_pasids, 0UL);
	KUNIT_EXPECT_EQ(test, c->hw.active_pasid_ctxs, 0u);
}

/* Verify KCI ALLOCATE_VMBOX and RELEASE_VMBOX 64-byte wire payload layout. */
static void tensor_test_vmbox_wire_format(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	u8 buf[64];
	int i;

	memset(buf, 0xaa, sizeof(buf));
	/* Mailbox is disabled so KCI writes the bounce struct and returns -ENODEV. */
	KUNIT_EXPECT_EQ(test,
			tensor_kci_alloc_vmbox(&c->hw.kci, buf, 0x10000000,
					       5, 3, true, false),
			-ENODEV);
	KUNIT_EXPECT_EQ(test, le32_to_cpup((__le32 *)buf), 5u);
	KUNIT_EXPECT_EQ(test, buf[4], 0u);
	KUNIT_EXPECT_EQ(test, buf[5], 3u);
	KUNIT_EXPECT_EQ(test, buf[6], 1u);
	KUNIT_EXPECT_EQ(test, buf[7], 0u);
	for (i = 8; i < 64; i++)
		KUNIT_EXPECT_EQ(test, buf[i], 0u);

	memset(buf, 0xaa, sizeof(buf));
	KUNIT_EXPECT_EQ(test,
			tensor_kci_release_vmbox(&c->hw.kci, buf, 0x10000000, 5),
			-ENODEV);
	KUNIT_EXPECT_EQ(test, le32_to_cpup((__le32 *)buf), 5u);
	for (i = 4; i < 64; i++)
		KUNIT_EXPECT_EQ(test, buf[i], 0u);
}

/* Clean KCI refusal on ALLOCATE_VMBOX unwinds PASID/domain cleanly. */
static void tensor_test_vmbox_alloc_refused_unwinds(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);

	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);

	fake_vmbox.alloc_ret = -EIO;
	KUNIT_EXPECT_EQ(test, tensor_ctx_activate(ctx), -EIO);
	KUNIT_EXPECT_FALSE(test, c->hw.dead);
	KUNIT_EXPECT_FALSE(test, ctx->domain_attached);
	KUNIT_EXPECT_FALSE(test, ctx->vmbox_active);
	KUNIT_EXPECT_EQ(test, fake_iommu.active_domains, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu_active_maps(), 0u);
	KUNIT_EXPECT_EQ(test, c->hw.active_pasid_ctxs, 0u);

	/* PASID 1 is still free and succeeds once firmware accepts. */
	fake_vmbox.alloc_ret = 0;
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);
	KUNIT_EXPECT_EQ(test, ctx->pasid, 1u);
	tensor_ctx_close(ctx);
}

/* Timeout on ALLOCATE_VMBOX marks device dead and quarantines PASID/maps. */
static void tensor_test_vmbox_alloc_timeout_quarantines(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;
	u32 pasid;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);

	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);

	fake_vmbox.alloc_ret = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, tensor_ctx_activate(ctx), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, c->hw.dead);
	KUNIT_EXPECT_TRUE(test, c->hw.shutdown_uncertain);
	KUNIT_EXPECT_TRUE(test, c->hw.power_held);
	KUNIT_EXPECT_TRUE(test, ctx->quarantined);
	pasid = ctx->pasid;
	KUNIT_EXPECT_GE(test, pasid, TPU_PASID_MIN);
	KUNIT_EXPECT_TRUE(test, test_bit(pasid, c->tpu.pasid_bitmap));
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu.unmap_calls, 0u);

	tensor_ctx_close(ctx);
	KUNIT_EXPECT_EQ(test, fake_vmbox.release_calls, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 0u);
}

/* Post-send shutdown (-ESHUTDOWN) on ALLOCATE_VMBOX quarantines PASID. */
static void tensor_test_vmbox_post_send_shutdown_quarantines(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;
	u32 pasid;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);

	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);

	fake_vmbox.alloc_ret = -ESHUTDOWN;
	KUNIT_EXPECT_EQ(test, tensor_ctx_activate(ctx), -ESHUTDOWN);
	KUNIT_EXPECT_TRUE(test, c->hw.dead);
	KUNIT_EXPECT_NOT_NULL(test, c->hw.iremap_pool);
	KUNIT_EXPECT_NOT_NULL(test, c->hw.vii.resp_vaddr);
	KUNIT_EXPECT_TRUE(test, ctx->quarantined);
	pasid = ctx->pasid;
	KUNIT_EXPECT_TRUE(test, test_bit(pasid, c->tpu.pasid_bitmap));
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 0u);

	tensor_ctx_close(ctx);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 0u);
}

/* Failed RELEASE_VMBOX marks device dead and quarantines PASID/maps/power. */
static void tensor_test_vmbox_release_failure_quarantines(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;
	u32 pasid;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);

	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);
	pasid = ctx->pasid;

	fake_vmbox.release_ret = -ETIMEDOUT;
	tensor_ctx_close(ctx);

	KUNIT_EXPECT_EQ(test, fake_vmbox.release_calls, 1u);
	KUNIT_EXPECT_TRUE(test, c->hw.dead);
	KUNIT_EXPECT_TRUE(test, c->hw.shutdown_uncertain);
	KUNIT_EXPECT_TRUE(test, c->hw.power_held);
	KUNIT_EXPECT_TRUE(test, ctx->quarantined);
	KUNIT_EXPECT_TRUE(test, test_bit(pasid, c->tpu.pasid_bitmap));
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu.unmap_calls, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu.free_calls, 0u);
}

/* Closing an active VMBOX after device is marked dead skips KCI & quarantines. */
static void tensor_test_vmbox_close_after_dead(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);

	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);

	c->hw.dead = true;
	tensor_ctx_close(ctx);
	KUNIT_EXPECT_EQ(test, fake_vmbox.release_calls, 0u);
	KUNIT_EXPECT_TRUE(test, ctx->quarantined);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 0u);
}

/* Unbind with an open active VMBOX releases VMBOX and detaches before fini. */
static void tensor_test_vmbox_unbind_with_open_file(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;

	KUNIT_ASSERT_EQ(test, tensor_setup_shared_and_queues(&c->tpu, &c->lay), 0);
	tensor_setup_running_with_shared(c);

	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);

	tensor_ctx_fini_all(&c->tpu);
	KUNIT_EXPECT_EQ(test, fake_vmbox.release_calls, 1u);
	KUNIT_EXPECT_EQ(test, fake_vmbox.detach_at_last_release, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 1u);
	KUNIT_EXPECT_FALSE(test, ctx->vmbox_active);
	KUNIT_EXPECT_FALSE(test, ctx->domain_attached);

	tensor_ctx_close(ctx);
	KUNIT_EXPECT_EQ(test, fake_vmbox.release_calls, 1u);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 1u);
}

/* Power-up loses the SMMU registers. Only the SMMU's own resume restores them. */
static int fake_power_on(struct generic_pm_domain *genpd)
{
	writel(0, fake_pm.smmu_regs + 0x20);
	writel(0, fake_pm.smmu_regs + 0x24);
	fake_pm.powered = true;
	return 0;
}

static int fake_power_off(struct generic_pm_domain *genpd)
{
	if (fake.state != GSA_TPU_STATE_INACTIVE)
		fake_pm.bad++;
	fake_pm.powered = false;
	fake_pm.offs++;
	return 0;
}

static int fake_smmu_suspend(struct device *dev)
{
	if (fake.state != GSA_TPU_STATE_INACTIVE)
		fake_pm.bad++;
	writel(0, fake_pm.smmu_regs + 0x20);
	writel(0, fake_pm.smmu_regs + 0x24);
	return 0;
}

static int fake_smmu_resume(struct device *dev)
{
	fake_pm_need_power();
	if (fake_pm.smmu_broken)
		return 0;
	writel(1, fake_pm.smmu_regs + 0x20);
	writel(1, fake_pm.smmu_regs + 0x24);
	writel(BIT(20), fake_pm.smmu_regs + 0x44);
	return 0;
}

static const struct dev_pm_ops fake_smmu_pm = {
	RUNTIME_PM_OPS(fake_smmu_suspend, fake_smmu_resume, NULL)
};

/* The autosuspend worker needs the test's stubs too. */
static int fake_tpu_suspend(struct device *dev)
{
	struct kunit *prev = current->kunit_test;
	int ret;

	current->kunit_test = fake_pm.test;
	ret = tensor_tpu_pm_ops.runtime_suspend(dev);
	current->kunit_test = prev;
	return ret;
}

static const struct dev_pm_ops fake_tpu_pm = {
	RUNTIME_PM_OPS(fake_tpu_suspend, NULL, NULL)
};

static const struct device_type fake_smmu_type = { .name = "smmu", .pm = &fake_smmu_pm };
static const struct device_type fake_tpu_type = { .name = "tpu", .pm = &fake_tpu_pm };

static void fake_pm_cleanup(void *data)
{
	struct tensor_test_ctx *c = data;

	if (pm_runtime_enabled(c->tpu.dev))
		pm_runtime_disable(c->tpu.dev);
	pm_runtime_disable(fake_pm.smmu);
	device_link_remove(c->tpu.dev, fake_pm.smmu);
	pm_genpd_remove_device(c->tpu.dev);
	pm_genpd_remove_device(fake_pm.smmu);
	pm_genpd_remove(&fake_pm.genpd);
	irq_free_descs(c->hw.kci.irq, 2);
}

/* A stopped, unpowered TPU behind a real power domain and supplier link. */
static void tensor_setup_power(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct device *dev = c->tpu.dev;
	struct device *smmu = kunit_device_register(test, "fake-smmu");
	int irq, i;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, smmu);
	irq = irq_alloc_descs(-1, 1, 2, NUMA_NO_NODE);
	KUNIT_ASSERT_GT(test, irq, 0);
	for (i = 0; i < 2; i++)
		irq_set_chip_and_handler(irq + i, &dummy_irq_chip, handle_simple_irq);
	c->hw.kci.irq = irq;
	c->hw.vii.irq = irq + 1;

	c->hw.smmu = smmu;
	fake.fw_ret = 0;
	fake_pm.test = test;
	fake_pm.smmu = smmu;
	fake_pm.smmu_regs = (void __iomem *)c->smmu;
	fake_pm.genpd.name = "fake-tpu-pd";
	fake_pm.genpd.power_on = fake_power_on;
	fake_pm.genpd.power_off = fake_power_off;
	fake_pm.in_use = true;

	/* A PM domain can only be set while no driver is bound. */
	device_release_driver(dev);
	device_release_driver(smmu);
	dev_set_drvdata(dev, &c->tpu);
	dev->type = &fake_tpu_type;
	smmu->type = &fake_smmu_type;
	KUNIT_ASSERT_EQ(test, pm_genpd_init(&fake_pm.genpd, NULL, true), 0);
	KUNIT_ASSERT_EQ(test, pm_genpd_add_device(&fake_pm.genpd, smmu), 0);
	KUNIT_ASSERT_EQ(test, pm_genpd_add_device(&fake_pm.genpd, dev), 0);
	pm_runtime_enable(smmu);
	KUNIT_ASSERT_NOT_NULL(test, device_link_add(dev, smmu, DL_FLAG_STATELESS |
						    DL_FLAG_PM_RUNTIME));
	/* Long enough that only an explicit suspend happens, as a default. */
	pm_runtime_set_autosuspend_delay(dev, 3600 * MSEC_PER_SEC);
	pm_runtime_use_autosuspend(dev);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, fake_pm_cleanup, c), 0);
}

static void tensor_expect_off(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;

	/* The supplier is put asynchronously. */
	pm_runtime_suspend(fake_pm.smmu);
	KUNIT_EXPECT_TRUE(test, pm_runtime_status_suspended(c->tpu.dev));
	KUNIT_EXPECT_FALSE(test, fake_pm.powered);
	KUNIT_EXPECT_EQ(test, fake.state, GSA_TPU_STATE_INACTIVE);
	KUNIT_EXPECT_FALSE(test, c->hw.fw_running);
	KUNIT_EXPECT_FALSE(test, c->hw.power_held);
	KUNIT_EXPECT_NULL(test, c->hw.shared_vaddr);
	KUNIT_EXPECT_FALSE(test, c->hw.dead);
	KUNIT_EXPECT_EQ(test, atomic_read(&c->tpu.dev->power.usage_count), 0);
	KUNIT_EXPECT_EQ(test, fake.header_allocs, fake.header_frees);
	KUNIT_EXPECT_EQ(test, fake_pm.bad, 0u);
}

/*
 * After pm_runtime_force_suspend(). A domain stays on while a member has
 * runtime PM disabled. At unbind the driver core detaches the device next, and
 * system sleep has its own power-off. Here, enable it and idle the SMMU again.
 */
static void tensor_enable_and_expect_off(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;

	pm_runtime_get_sync(fake_pm.smmu);
	pm_runtime_enable(c->tpu.dev);
	pm_runtime_put_sync(fake_pm.smmu);
	tensor_expect_off(test);
}

/* Dead: power and SMMU stay on whatever is tried, and GSA is left alone. */
static void tensor_expect_quarantined(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	unsigned int cmds = fake.cmds, loads = fake.loads, unloads = fake.unloads;
	struct tensor_ctx *ctx;

	KUNIT_EXPECT_TRUE(test, c->hw.dead);
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_EXPECT_EQ(test, tensor_ctx_activate(ctx), -EIO);
	tensor_ctx_close(ctx);
	KUNIT_EXPECT_LT(test, pm_runtime_suspend(c->tpu.dev), 0);
	KUNIT_EXPECT_EQ(test, pm_runtime_force_suspend(c->tpu.dev), -EBUSY);
	KUNIT_EXPECT_LT(test, pm_runtime_suspend(fake_pm.smmu), 0);
	KUNIT_EXPECT_EQ(test, c->tpu.dev->power.runtime_error, 0);
	KUNIT_EXPECT_TRUE(test, fake_pm.powered);
	KUNIT_EXPECT_EQ(test, readl(fake_pm.smmu_regs + 0x20), 1u);
	KUNIT_EXPECT_EQ(test, fake_pm.offs, 0u);
	KUNIT_EXPECT_EQ(test, fake.pins, 1u);
	KUNIT_EXPECT_EQ(test, fake.cmds, cmds);
	KUNIT_EXPECT_EQ(test, fake.loads, loads);
	KUNIT_EXPECT_EQ(test, fake.unloads, unloads);
	KUNIT_EXPECT_EQ(test, fake_pm.bad, 0u);
}

/* Opening starts nothing, first use does, and the last user gone stops it. */
static void tensor_test_pm_first_use_to_idle(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct device *dev = c->tpu.dev;
	struct tensor_ctx *a, *b;
	unsigned int i;

	tensor_setup_power(test);
	for (i = 1; i <= 3; i++) {
		a = tensor_ctx_create(&c->tpu);
		b = tensor_ctx_create(&c->tpu);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, a);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, b);
		KUNIT_EXPECT_EQ(test, fake.starts, i - 1);
		KUNIT_EXPECT_FALSE(test, fake_pm.powered);

		KUNIT_ASSERT_EQ(test, tensor_ctx_activate(a), 0);
		KUNIT_EXPECT_EQ(test, fake.starts, i);
		KUNIT_EXPECT_EQ(test, fake.loads, i);
		KUNIT_EXPECT_TRUE(test, c->hw.kci.enabled);
		KUNIT_EXPECT_TRUE(test, c->hw.vii.enabled);
		/* What the last session left behind must be gone. */
		KUNIT_EXPECT_FALSE(test, c->hw.vii.protocol_error);
		KUNIT_EXPECT_GE(test, c->hw.kci.next_seq, i == 1 ? 0ull : 77ull);

		/* The second client joins, and activating twice counts once. */
		KUNIT_ASSERT_EQ(test, tensor_ctx_activate(b), 0);
		KUNIT_ASSERT_EQ(test, tensor_ctx_activate(b), 0);
		KUNIT_EXPECT_EQ(test, fake.starts, i);

		/* An idle client has state in the firmware: no power-off. */
		tensor_ctx_close(a);
		KUNIT_EXPECT_LT(test, pm_runtime_suspend(dev), 0);
		KUNIT_EXPECT_TRUE(test, b->vmbox_active);
		KUNIT_EXPECT_TRUE(test, c->hw.fw_running);
		KUNIT_EXPECT_EQ(test, fake.unloads, i - 1);

		/* The last close arms the timer and does not stop at once. */
		tensor_ctx_close(b);
		KUNIT_EXPECT_TRUE(test, c->hw.fw_running);
		KUNIT_EXPECT_NE(test, pm_runtime_autosuspend_expiration(dev), 0ull);
		c->hw.vii.protocol_error = true;
		c->hw.kci.next_seq = 77;
		writel(0, c->hw.kci.base + 0x1804);
		KUNIT_EXPECT_EQ(test, pm_runtime_suspend(dev), 0);
		KUNIT_EXPECT_EQ(test, fake.unloads, i);
		/* Late doorbells are cleared, or the next start would fail. */
		KUNIT_EXPECT_EQ(test, readl(c->hw.kci.base + 0x1804), 1u);
		tensor_expect_off(test);
		KUNIT_EXPECT_EQ(test, fake_pm.offs, i);
	}
}

/* The timer itself, on the PM workqueue. A new client restarts the TPU. */
static void tensor_test_pm_autosuspend(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;
	unsigned int i, ms;

	tensor_setup_power(test);
	pm_runtime_set_autosuspend_delay(c->tpu.dev, 20);
	for (i = 1; i <= 2; i++) {
		ctx = tensor_ctx_create(&c->tpu);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
		KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);
		msleep(60);
		KUNIT_EXPECT_TRUE(test, c->hw.fw_running);
		tensor_ctx_close(ctx);
		for (ms = 0; ms < 2000 && !pm_runtime_status_suspended(c->tpu.dev); ms += 10)
			msleep(10);
		tensor_expect_off(test);
		KUNIT_EXPECT_EQ(test, fake_pm.offs, i);
		KUNIT_EXPECT_EQ(test, fake.starts, i);
	}
}

/* A start that fails cleanly reports an error, leaks nothing, and can be retried. */
static void tensor_test_pm_start_fails(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;
	unsigned int step;

	tensor_setup_power(test);
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	for (step = 0; step < 6; step++) {
		unsigned int starts = fake.starts;

		fake.fw_ret = step == 0 ? -ENOENT : 0;
		fake_pm.smmu_broken = step == 1;
		fake.load_ret = step == 2 ? -EIO : 0;
		fake.start_ret = step == 3 ? -EIO : GSA_TPU_STATE_RUNNING;
		fake.handshake_ret = step == 4 ? -ETIMEDOUT : 0;
		if (step == 5)
			fake.fw_ret = -ENOMEM;

		KUNIT_EXPECT_EQ(test, tensor_ctx_activate(ctx),
				step == 5 ? -ENOMEM : -ENODEV);
		KUNIT_EXPECT_EQ(test, fake.starts - starts, step == 3 || step == 4);
		KUNIT_EXPECT_FALSE(test, ctx->domain_attached);
		KUNIT_EXPECT_EQ(test, fake_vmbox.alloc_calls, 0u);
		KUNIT_EXPECT_FALSE(test, c->hw.kci.irq_requested);
		KUNIT_EXPECT_EQ(test, pm_runtime_suspend(c->tpu.dev), 0);
		tensor_expect_off(test);
		KUNIT_EXPECT_EQ(test, fake_pm.offs, step + 1);
	}

	fake.fw_ret = 0;
	KUNIT_EXPECT_EQ(test, tensor_ctx_activate(ctx), 0);

	/* A refused VMBOX gives its reference back too. */
	tensor_ctx_close(ctx);
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	fake_vmbox.alloc_ret = -EIO;
	KUNIT_EXPECT_EQ(test, tensor_ctx_activate(ctx), -EIO);
	tensor_ctx_close(ctx);
	KUNIT_EXPECT_EQ(test, pm_runtime_suspend(c->tpu.dev), 0);
	tensor_expect_off(test);
	KUNIT_EXPECT_EQ(test, fake_pm.offs, step + 1);
}

/* Unknown state after START: the first user gets -EIO and power stays on. */
static void tensor_test_pm_start_timeout(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;

	tensor_setup_power(test);
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	fake.timeout_cmd = GSA_TPU_START;
	KUNIT_EXPECT_EQ(test, tensor_ctx_activate(ctx), -EIO);
	KUNIT_EXPECT_EQ(test, fake.starts, 1u);
	tensor_ctx_close(ctx);
	tensor_expect_quarantined(test);
}

/* GSA refuses the idle shutdown: power must survive the runtime suspend. */
static void tensor_test_pm_stop_refused(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;

	tensor_setup_power(test);
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);
	tensor_ctx_close(ctx);
	fake.shutdown_ret = GSA_TPU_STATE_RUNNING;
	KUNIT_EXPECT_EQ(test, pm_runtime_suspend(c->tpu.dev), -EBUSY);
	KUNIT_EXPECT_EQ(test, fake.unloads, 0u);
	KUNIT_EXPECT_NOT_NULL(test, c->hw.shared_vaddr);
	tensor_expect_quarantined(test);
}

/* A client lost to a timeout never lets the TPU power off. */
static void tensor_test_pm_client_quarantined(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;

	tensor_setup_power(test);
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);
	fake_vmbox.release_ret = -ETIMEDOUT;
	tensor_ctx_close(ctx);
	tensor_expect_quarantined(test);
	tensor_ctx_put(ctx);
}

/* System sleep: refused with a client, otherwise the TPU is stopped first. */
static void tensor_test_pm_system_sleep(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct device *dev = c->tpu.dev;
	struct tensor_ctx *ctx;

	tensor_setup_power(test);
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);

	/* The PM core holds a reference across system sleep. */
	pm_runtime_get_noresume(dev);
	KUNIT_EXPECT_EQ(test, pm_runtime_force_suspend(dev), -EBUSY);
	pm_runtime_put_noidle(dev);
	KUNIT_EXPECT_TRUE(test, pm_runtime_enabled(dev));
	KUNIT_EXPECT_TRUE(test, c->hw.fw_running);
	KUNIT_EXPECT_FALSE(test, c->hw.dead);
	KUNIT_EXPECT_EQ(test, fake.unloads, 0u);
	tensor_ctx_close(ctx);

	/* Idle, but the timer has not fired yet. */
	pm_runtime_get_noresume(dev);
	KUNIT_EXPECT_EQ(test, pm_runtime_force_suspend(dev), 0);
	KUNIT_EXPECT_EQ(test, fake.unloads, 1u);
	pm_runtime_put_noidle(dev);
	tensor_enable_and_expect_off(test);

	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_EXPECT_EQ(test, tensor_ctx_activate(ctx), 0);
	KUNIT_EXPECT_EQ(test, fake.starts, 2u);
	tensor_ctx_close(ctx);
	KUNIT_EXPECT_EQ(test, pm_runtime_suspend(dev), 0);
	tensor_expect_off(test);
}

/* Unbind with a file open, then again with the TPU already off. */
static void tensor_test_pm_unbind(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct device *dev = c->tpu.dev;
	struct tensor_ctx *ctx;
	unsigned int cmds;

	tensor_setup_power(test);
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);
	tensor_ctx_fini_all(&c->tpu);
	tensor_tpu_hw_fini(&c->tpu);
	KUNIT_EXPECT_EQ(test, fake.unloads, 1u);
	KUNIT_EXPECT_TRUE(test, pm_runtime_status_suspended(dev));
	/* Exactly one disable, or the next probe could not enable it. */
	KUNIT_EXPECT_TRUE(test, dev->power.disable_depth == 1);

	tensor_enable_and_expect_off(test);

	/* The old file outlives the driver and must not touch power. */
	cmds = fake.cmds;
	c->tpu.hw = NULL;
	tensor_ctx_close(ctx);
	c->tpu.hw = &c->hw;

	pm_runtime_use_autosuspend(dev);
	tensor_tpu_hw_fini(&c->tpu);
	KUNIT_EXPECT_EQ(test, fake.cmds, cmds);
	tensor_expect_off(test);
}

/* The stop at unbind is refused: same quarantine as anywhere else. */
static void tensor_test_pm_unbind_refused(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *ctx;

	tensor_setup_power(test);
	ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(ctx), 0);
	fake.timeout_cmd = GSA_TPU_SHUTDOWN;
	tensor_ctx_fini_all(&c->tpu);
	tensor_tpu_hw_fini(&c->tpu);
	tensor_ctx_close(ctx);
	c->tpu.unplugging = false;
	tensor_expect_quarantined(test);
}

#define PM_RACE_THREADS	4
#define PM_RACE_ROUNDS	4
#define PM_RACE_LOOPS	2	/* the fake IOMMU has 32 domains */

struct tensor_pm_race {
	struct kunit *test;
	struct completion done;
	int ret;
};

static int tensor_pm_race_fn(void *data)
{
	struct tensor_pm_race *r = data;
	struct tensor_test_ctx *c = r->test->priv;
	struct tensor_ctx *ctx;
	unsigned int i;

	current->kunit_test = r->test;
	for (i = 0; i < PM_RACE_LOOPS && !r->ret; i++) {
		ctx = tensor_ctx_create(&c->tpu);
		if (IS_ERR(ctx)) {
			r->ret = PTR_ERR(ctx);
			break;
		}
		r->ret = tensor_ctx_activate(ctx);
		if (!r->ret && !READ_ONCE(c->hw.fw_running))
			r->ret = -EINVAL;
		usleep_range(0, 500);
		tensor_ctx_close(ctx);
		usleep_range(0, get_random_u32_inclusive(1, 20000));
	}
	current->kunit_test = NULL;
	complete(&r->done);
	return 0;
}

/* Clients come and go while the TPU keeps trying to power off. */
static void tensor_test_pm_race(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_pm_race r[PM_RACE_THREADS] = {};
	struct task_struct *task;
	unsigned int round, i;

	tensor_setup_power(test);
	pm_runtime_set_autosuspend_delay(c->tpu.dev, 0);
	for (round = 1; round <= PM_RACE_ROUNDS; round++) {
		for (i = 0; i < PM_RACE_THREADS; i++) {
			r[i].test = test;
			init_completion(&r[i].done);
			task = kthread_run(tensor_pm_race_fn, &r[i], "tpu-pm-race");
			if (IS_ERR(task)) {
				r[i].ret = PTR_ERR(task);
				complete(&r[i].done);
			}
		}
		for (i = 0; i < PM_RACE_THREADS; i++) {
			wait_for_completion(&r[i].done);
			KUNIT_EXPECT_EQ(test, r[i].ret, 0);
		}
		/* Idle between rounds, so each needs at least one start. */
		pm_runtime_suspend(c->tpu.dev);
		KUNIT_EXPECT_GE(test, fake.starts, round);
		KUNIT_EXPECT_EQ(test, fake.starts, fake.unloads);
		tensor_expect_off(test);
	}
	kunit_info(test, "%u starts, %u power-offs\n", fake.starts, fake_pm.offs);
}

/* KUnit static stubs are task-local: drive the actual worker body explicitly. */
static void tensor_fake_recovery_queue(struct tensor_tpu *tpu)
{
}

struct tensor_recovery_fixture {
	struct tensor_ctx *ctx;
	struct drm_gem_shmem_object resp_bo;
	struct drm_tensor_tpu_response response;
	struct drm_syncobj *sync;
	struct iosys_map output;
};

static void tensor_recovery_prepare(struct kunit *test,
				    struct tensor_recovery_fixture *f)
{
	struct tensor_test_ctx *c = test->priv;

	kunit_activate_static_stub(test, tensor_recovery_queue, tensor_fake_recovery_queue);
	tensor_setup_power(test);
	f->ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, f->ctx);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(f->ctx), 0);
	KUNIT_ASSERT_EQ(test, drm_syncobj_create(&f->sync, 0, NULL), 0);
	iosys_map_set_vaddr(&f->output, &f->response);
}

static void tensor_recovery_timeout(struct kunit *test,
				    struct tensor_recovery_fixture *f)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_ctx *idle;
	struct dma_fence *fence;
	u8 bytes[128] = { 1 };
	size_t avail = gen_pool_avail(c->hw.iremap_pool);

	KUNIT_EXPECT_EQ(test, tensor_submit_vii(f->ctx, NULL, &f->resp_bo,
						bytes, sizeof(bytes), f->sync, &f->output, 0, 0), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, c->hw.recovering);
	KUNIT_EXPECT_FALSE(test, c->hw.dead);
	KUNIT_EXPECT_EQ(test, f->response.status, -ETIMEDOUT);
	fence = drm_syncobj_fence_get(f->sync);
	KUNIT_ASSERT_NOT_NULL(test, fence);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence), -ETIMEDOUT);
	dma_fence_put(fence);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu.unmap_calls, 0u);
	KUNIT_EXPECT_EQ(test, fake_count_cmd(GSA_TPU_SHUTDOWN), 0u);
	KUNIT_EXPECT_EQ(test, gen_pool_avail(c->hw.iremap_pool),
			avail - ALIGN(sizeof(bytes), TPU_POOL_GRANULE));
	KUNIT_EXPECT_FALSE(test, c->hw.vii.enabled);
	KUNIT_EXPECT_NOT_NULL(test, f->ctx->retained_cmd_vaddr);
	/* Opening a file needs no TPU. */
	idle = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, idle);
	tensor_ctx_close(idle);
}

static void tensor_recovery_finish(struct tensor_recovery_fixture *f)
{
	bool quarantined = f->ctx->quarantined;

	tensor_ctx_close(f->ctx);
	/* Release the deliberate reboot-only pin in this fake-device test. */
	if (quarantined)
		tensor_ctx_put(f->ctx);
	drm_syncobj_put(f->sync);
}

static void tensor_test_recovery_lost_reply(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_recovery_fixture *f;
	struct tensor_submit_worker *w;
	struct drm_gem_shmem_object *data;
	struct page **pages;
	struct drm_tensor_tpu_response *peer_response;
	struct drm_syncobj *sync;
	struct dma_fence *fence;
	struct tensor_ctx *innocent, *fresh;
	struct task_struct *task;
	u64 iova;
	u32 seq;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	w = kunit_kzalloc(test, sizeof(*w), GFP_KERNEL);
	peer_response = kunit_kzalloc(test, sizeof(*peer_response), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, peer_response);
	KUNIT_ASSERT_NOT_NULL(test, f);
	KUNIT_ASSERT_NOT_NULL(test, w);
	tensor_recovery_prepare(test, f);
	data = kunit_kzalloc(test, sizeof(*data), GFP_KERNEL);
	pages = kunit_kzalloc(test, sizeof(*pages), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, data);
	KUNIT_ASSERT_NOT_NULL(test, pages);
	pages[0] = virt_to_page(fake_mem);
	data->pages = pages;
	data->base.size = PAGE_SIZE;
	data->base.dev = &c->tpu.drm;
	kref_init(&data->base.refcount);
	refcount_set(&data->pages_pin_count, 1);
	kunit_activate_static_stub(test, tensor_window, fake_window);
	mutex_lock(&f->ctx->lock);
	KUNIT_EXPECT_EQ(test, tensor_map_bo(f->ctx, data, &iova), 0);
	mutex_unlock(&f->ctx->lock);
	innocent = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, innocent);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(innocent), 0);
	KUNIT_ASSERT_EQ(test, drm_syncobj_create(&sync, 0, NULL), 0);
	w->test = test;
	w->ctx = innocent;
	w->sync = sync;
	w->resp_bo = &f->resp_bo;
	iosys_map_set_vaddr(&w->output, peer_response);
	w->timeout = msecs_to_jiffies(2000);
	init_completion(&w->done);
	task = kthread_run(tensor_submit_worker_fn, w, "tensor-reset-peer");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	KUNIT_ASSERT_TRUE(test, tensor_wait_for_pending(&c->hw.vii,
							innocent->pasid, sync, &fence));
	tensor_recovery_timeout(test, f);
	KUNIT_EXPECT_EQ(test, fake_dma.maps, 1u);
	KUNIT_EXPECT_EQ(test, fake_dma.unmaps, 0u);
	KUNIT_EXPECT_EQ(test, refcount_read(&data->pages_pin_count), 2);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&w->done,
							  msecs_to_jiffies(3000)), 0ul);
	KUNIT_EXPECT_EQ(test, w->ret, -EIO);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence), -EIO);
	dma_fence_put(fence);
	KUNIT_EXPECT_EQ(test, READ_ONCE(innocent->reset_error), -EIO);
	tensor_recovery_run(&c->tpu);
	KUNIT_EXPECT_FALSE(test, c->hw.dead);
	KUNIT_EXPECT_FALSE(test, c->hw.recovering);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 2u);
	KUNIT_EXPECT_EQ(test, fake_dma.unmaps, 1u);
	KUNIT_EXPECT_EQ(test, refcount_read(&data->pages_pin_count), 1);
	KUNIT_EXPECT_NULL(test, f->ctx->retained_cmd_vaddr);
	KUNIT_EXPECT_EQ(test, fake.starts, 1u);
	KUNIT_EXPECT_FALSE(test, c->hw.fw_running);
	KUNIT_EXPECT_FALSE(test, c->hw.power_held);
	KUNIT_EXPECT_EQ(test, atomic_read(&c->tpu.dev->power.usage_count), 0);
	KUNIT_EXPECT_EQ(test, tensor_ctx_activate(f->ctx), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, tensor_ctx_activate(innocent), -EIO);
	fresh = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fresh);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(fresh), 0);
	w->ctx = fresh;
	reinit_completion(&w->done);
	task = kthread_run(tensor_submit_worker_fn, w, "tensor-reset-next");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	KUNIT_ASSERT_TRUE(test, tensor_wait_for_pending(&c->hw.vii,
							fresh->pasid, sync, &fence));
	seq = c->hw.vii.pending[fresh->pasid]->seq;
	tensor_deliver_vii_resp(&c->hw.vii, fresh->pasid, seq, 0, 42);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&w->done,
							  msecs_to_jiffies(3000)), 0ul);
	KUNIT_EXPECT_EQ(test, w->ret, 0);
	KUNIT_EXPECT_EQ(test, peer_response->payload[0], 42);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence), 1);
	dma_fence_put(fence);
	drm_syncobj_put(sync);
	KUNIT_EXPECT_EQ(test, fake.starts, 2u);
	tensor_ctx_close(fresh);
	tensor_ctx_close(innocent);
	tensor_recovery_finish(f);
	/* Every reference came back, or the TPU would stay on for good. */
	KUNIT_EXPECT_EQ(test, pm_runtime_suspend(c->tpu.dev), 0);
	tensor_expect_off(test);
}

static void tensor_recovery_failure(struct kunit *test, int shutdown_ret,
				    int timeout_cmd, int state_after, int unload_ret)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_recovery_fixture *f;
	void *pool;
	unsigned int log_len;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);
	tensor_recovery_prepare(test, f);
	tensor_recovery_timeout(test, f);
	pool = c->hw.iremap_pool;
	fake.shutdown_ret = shutdown_ret;
	fake.state_after_shutdown = state_after;
	fake.timeout_cmd = timeout_cmd;
	fake.unload_ret = unload_ret;
	tensor_recovery_run(&c->tpu);
	KUNIT_EXPECT_TRUE(test, c->hw.dead);
	KUNIT_EXPECT_TRUE(test, c->hw.shutdown_uncertain);
	KUNIT_EXPECT_TRUE(test, f->ctx->quarantined);
	KUNIT_EXPECT_TRUE(test, c->hw.power_held);
	KUNIT_EXPECT_PTR_EQ(test, c->hw.iremap_pool, pool);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 0u);
	KUNIT_EXPECT_EQ(test, fake_iommu.unmap_calls, 0u);
	KUNIT_EXPECT_EQ(test, fake.starts, 1u);
	KUNIT_EXPECT_EQ(test, fake.unloads, unload_ret ? 1u : 0u);
	log_len = fake.log_len;
	mutex_lock(&c->hw.lock);
	KUNIT_EXPECT_EQ(test, tensor_shutdown_and_unload_locked(&c->tpu), -EIO);
	KUNIT_EXPECT_EQ(test, tensor_gsa_start_locked(&c->tpu), -EIO);
	mutex_unlock(&c->hw.lock);
	KUNIT_EXPECT_EQ(test, fake.log_len, log_len);
	tensor_expect_quarantined(test);
	tensor_recovery_finish(f);
}

static void tensor_test_recovery_refused(struct kunit *test)
{
	tensor_recovery_failure(test, -EIO, -1, -1, 0);
}

static void tensor_test_recovery_gsa_timeout(struct kunit *test)
{
	tensor_recovery_failure(test, 0, GSA_TPU_SHUTDOWN, -1, 0);
}

static void tensor_test_recovery_unknown_state(struct kunit *test)
{
	/* Numeric zero is INACTIVE, not sufficient without GET_STATE proof. */
	tensor_recovery_failure(test, GSA_TPU_STATE_LOADED, -1, 99, 0);
}

static void tensor_test_recovery_state_timeout(struct kunit *test)
{
	tensor_recovery_failure(test, 0, GSA_TPU_GET_STATE, -1, 0);
}

static void tensor_test_recovery_unload_timeout(struct kunit *test)
{
	tensor_recovery_failure(test, 0, -1, -1, -ETIMEDOUT);
}

/* Recovery works, but the next client's start ends in an unknown state. */
static void tensor_test_recovery_restart_timeout(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_recovery_fixture *f;
	struct tensor_ctx *fresh;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);
	tensor_recovery_prepare(test, f);
	tensor_recovery_timeout(test, f);
	tensor_recovery_run(&c->tpu);
	KUNIT_ASSERT_FALSE(test, c->hw.dead);
	fresh = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fresh);
	fake.timeout_cmd = GSA_TPU_START;
	KUNIT_EXPECT_EQ(test, tensor_ctx_activate(fresh), -EIO);
	KUNIT_EXPECT_FALSE(test, f->ctx->domain_attached);
	tensor_ctx_close(fresh);
	tensor_expect_quarantined(test);
	tensor_recovery_finish(f);
}

static void tensor_test_recovery_limit(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_recovery_fixture *f;
	unsigned int i;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);
	tensor_recovery_prepare(test, f);
	for (i = 0; i < TENSOR_RESET_LIMIT; i++) {
		struct tensor_ctx *next;
		struct tensor_ctx *old = f->ctx;

		/* The preparation-only retention assertions apply to the first reset. */
		KUNIT_EXPECT_EQ(test, tensor_submit_vii(old, NULL, &f->resp_bo,
							NULL, 0, f->sync, &f->output, 0, 0), -ETIMEDOUT);
		tensor_recovery_run(&c->tpu);
		KUNIT_ASSERT_FALSE(test, c->hw.dead);
		next = tensor_ctx_create(&c->tpu);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, next);
		KUNIT_ASSERT_EQ(test, tensor_ctx_activate(next), 0);
		tensor_ctx_close(old);
		f->ctx = next;
	}
	KUNIT_EXPECT_EQ(test, tensor_submit_vii(f->ctx, NULL, &f->resp_bo,
						NULL, 0, f->sync, &f->output, 0, 0), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, c->hw.dead);
	KUNIT_EXPECT_EQ(test, c->hw.reset_count, (unsigned int)TENSOR_RESET_LIMIT);
	KUNIT_EXPECT_EQ(test, fake_count_cmd(GSA_TPU_SHUTDOWN), (unsigned int)TENSOR_RESET_LIMIT);
	tensor_recovery_finish(f);
}

static void tensor_test_recovery_close(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_recovery_fixture *f;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);
	tensor_recovery_prepare(test, f);
	tensor_recovery_timeout(test, f);
	tensor_ctx_get(f->ctx); /* inspection reference after file close */
	tensor_ctx_close(f->ctx);
	KUNIT_EXPECT_FALSE(test, f->ctx->in_list);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 0u);
	KUNIT_EXPECT_FALSE(test, f->ctx->quarantined);
	tensor_recovery_run(&c->tpu);
	KUNIT_EXPECT_FALSE(test, f->ctx->domain_attached);
	KUNIT_EXPECT_EQ(test, kref_read(&f->ctx->refcount), 1u);
	tensor_ctx_put(f->ctx);
	drm_syncobj_put(f->sync);
	KUNIT_EXPECT_EQ(test, pm_runtime_suspend(c->tpu.dev), 0);
	tensor_expect_off(test);
}

static struct kunit *tensor_recovery_worker_test;

static void tensor_recovery_test_work(struct work_struct *work)
{
	struct tensor_tpu *tpu = container_of(work, struct tensor_tpu, recovery_work);

	current->kunit_test = tensor_recovery_worker_test;
	tensor_recovery_run(tpu);
	current->kunit_test = NULL;
}

static void tensor_recovery_real_queue(struct tensor_tpu *tpu)
{
	schedule_work(&tpu->recovery_work);
}

struct tensor_recovery_remove_worker {
	struct tensor_tpu *tpu;
	struct completion done;
};

static int tensor_recovery_remove_thread(void *data)
{
	struct tensor_recovery_remove_worker *w = data;

	tensor_recovery_stop(w->tpu);
	complete(&w->done);
	return 0;
}

static void tensor_test_recovery_remove(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_recovery_fixture *f;
	struct tensor_recovery_remove_worker *w;
	struct completion entered, proceed;
	struct task_struct *task;
	struct tensor_ctx *idle;
	unsigned int i;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	w = kunit_kzalloc(test, sizeof(*w), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);
	KUNIT_ASSERT_NOT_NULL(test, w);
	tensor_recovery_prepare(test, f);
	idle = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, idle);
	init_completion(&entered);
	init_completion(&proceed);
	fake.shutdown_entered = &entered;
	fake.shutdown_continue = &proceed;
	tensor_recovery_worker_test = test;
	INIT_WORK(&c->tpu.recovery_work, tensor_recovery_test_work);
	kunit_activate_static_stub(test, tensor_recovery_queue, tensor_recovery_real_queue);
	KUNIT_EXPECT_EQ(test, tensor_submit_vii(f->ctx, NULL, &f->resp_bo,
						NULL, 0, f->sync, &f->output, 0, 0), -ETIMEDOUT);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&entered,
							  msecs_to_jiffies(3000)), 0ul);
	/* Hold only ctx->lock so the worker cannot finish its detach phase. */
	mutex_lock(&f->ctx->lock);
	w->tpu = &c->tpu;
	init_completion(&w->done);
	task = kthread_run(tensor_recovery_remove_thread, w, "tensor-reset-remove");
	if (IS_ERR(task)) {
		mutex_unlock(&f->ctx->lock);
		complete(&proceed);
		flush_work(&c->tpu.recovery_work);
		KUNIT_FAIL(test, "cannot start remove thread");
		return;
	}
	complete(&proceed);
	for (i = 0; i < 200 && !READ_ONCE(c->hw.removing); i++)
		usleep_range(1000, 2000);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(c->hw.removing));
	KUNIT_EXPECT_FALSE(test, completion_done(&w->done));
	mutex_unlock(&f->ctx->lock);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&w->done,
							  msecs_to_jiffies(3000)), 0ul);
	flush_work(&c->tpu.recovery_work);
	fake.shutdown_entered = NULL;
	fake.shutdown_continue = NULL;
	KUNIT_EXPECT_TRUE(test, c->tpu.unplugging);
	KUNIT_EXPECT_FALSE(test, c->hw.fw_running);
	KUNIT_EXPECT_FALSE(test, c->hw.power_held);
	KUNIT_EXPECT_EQ(test, fake.starts, 1u);
	KUNIT_EXPECT_EQ(test, fake_iommu.detach_calls, 1u);
	KUNIT_EXPECT_EQ(test, PTR_ERR(tensor_ctx_create(&c->tpu)), -ENODEV);
	/* A file opened before, first used after: it must not start the TPU. */
	KUNIT_EXPECT_EQ(test, tensor_ctx_activate(idle), -ENODEV);
	KUNIT_EXPECT_EQ(test, fake.starts, 1u);
	tensor_ctx_close(idle);
	tensor_ctx_fini_all(&c->tpu);
	tensor_recovery_finish(f);
}

struct tensor_recovery_arrival {
	struct kunit *test;
	struct tensor_ctx *ctx;
	struct completion done;
	int ret;
};

static int tensor_recovery_arrival_fn(void *data)
{
	struct tensor_recovery_arrival *w = data;

	current->kunit_test = w->test;
	w->ret = tensor_ctx_activate(w->ctx);
	current->kunit_test = NULL;
	complete(&w->done);
	return 0;
}

/* One client opened before the timeout, one during it: both wait, then work. */
static void tensor_test_recovery_arrivals_wait(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_recovery_arrival w[2] = {};
	struct tensor_recovery_fixture *f;
	struct completion entered, proceed;
	struct task_struct *task;
	unsigned int i;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);
	tensor_recovery_prepare(test, f);
	w[0].ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, w[0].ctx);
	init_completion(&entered);
	init_completion(&proceed);
	fake.shutdown_entered = &entered;
	fake.shutdown_continue = &proceed;
	tensor_recovery_worker_test = test;
	INIT_WORK(&c->tpu.recovery_work, tensor_recovery_test_work);
	kunit_activate_static_stub(test, tensor_recovery_queue, tensor_recovery_real_queue);
	KUNIT_EXPECT_EQ(test, tensor_submit_vii(f->ctx, NULL, &f->resp_bo, NULL, 0,
						f->sync, &f->output, 0, 0), -ETIMEDOUT);
	w[1].ctx = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, w[1].ctx);
	for (i = 0; i < 2; i++) {
		w[i].test = test;
		init_completion(&w[i].done);
		task = kthread_run(tensor_recovery_arrival_fn, &w[i], "tensor-arrival");
		if (IS_ERR(task)) {
			w[i].ret = PTR_ERR(task);
			complete(&w[i].done);
		}
	}
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&entered,
							  msecs_to_jiffies(3000)), 0ul);
	msleep(50);
	KUNIT_EXPECT_FALSE(test, completion_done(&w[0].done));
	KUNIT_EXPECT_FALSE(test, completion_done(&w[1].done));
	/* Firmware is off now, but old clients are still attached: no start yet. */
	mutex_lock(&f->ctx->lock);
	fake.shutdown_entered = NULL;
	complete(&proceed);
	msleep(50);
	KUNIT_EXPECT_FALSE(test, completion_done(&w[0].done));
	KUNIT_EXPECT_FALSE(test, completion_done(&w[1].done));
	KUNIT_EXPECT_EQ(test, fake.starts, 1u);
	mutex_unlock(&f->ctx->lock);
	for (i = 0; i < 2; i++) {
		wait_for_completion(&w[i].done);
		KUNIT_EXPECT_EQ(test, w[i].ret, 0);
		KUNIT_EXPECT_EQ(test, READ_ONCE(w[i].ctx->reset_error), 0);
	}
	KUNIT_EXPECT_EQ(test, fake.starts, 2u);
	tensor_ctx_close(w[0].ctx);
	tensor_ctx_close(w[1].ctx);
	tensor_recovery_finish(f);
	KUNIT_EXPECT_EQ(test, pm_runtime_suspend(c->tpu.dev), 0);
	tensor_expect_off(test);
}

static void tensor_test_recovery_late_reply(struct kunit *test)
{
	struct tensor_test_ctx *c = test->priv;
	struct tensor_recovery_fixture *f;
	struct tensor_ctx *fresh;
	struct tensor_vii_cmd cmd = {};
	struct tensor_job job = {};
	u32 old_seq, pasid;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);
	tensor_recovery_prepare(test, f);
	pasid = f->ctx->pasid;
	tensor_recovery_timeout(test, f);
	old_seq = c->hw.vii.next_seq;
	tensor_deliver_vii_resp(&c->hw.vii, pasid, old_seq, 0, 7);
	KUNIT_EXPECT_NULL(test, c->hw.vii.pending[pasid]);
	KUNIT_EXPECT_EQ(test, f->response.status, -ETIMEDOUT);
	tensor_recovery_run(&c->tpu);
	fresh = tensor_ctx_create(&c->tpu);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fresh);
	KUNIT_ASSERT_EQ(test, tensor_ctx_activate(fresh), 0);
	KUNIT_ASSERT_EQ(test, tensor_vii_publish(&c->hw.vii, fresh->pasid, &cmd, &job), 0);
	KUNIT_EXPECT_GT(test, job.seq, old_seq);
	tensor_deliver_vii_resp(&c->hw.vii, fresh->pasid, old_seq, 0, 8);
	KUNIT_EXPECT_FALSE(test, completion_done(&job.done));
	tensor_deliver_vii_resp(&c->hw.vii, fresh->pasid, job.seq, 0, 9);
	KUNIT_EXPECT_EQ(test, tensor_vii_wait(fresh, &job, 0), 0);
	mutex_unlock(&fresh->lock);
	KUNIT_EXPECT_EQ(test, job.response.payload[0], 9);
	tensor_ctx_close(fresh);
	tensor_recovery_finish(f);
	KUNIT_EXPECT_EQ(test, pm_runtime_suspend(c->tpu.dev), 0);
	tensor_expect_off(test);
}

static struct kunit_case tensor_test_cases[] = {
	KUNIT_CASE(tensor_test_recovery_lost_reply),
	KUNIT_CASE(tensor_test_recovery_refused),
	KUNIT_CASE(tensor_test_recovery_gsa_timeout),
	KUNIT_CASE(tensor_test_recovery_unknown_state),
	KUNIT_CASE(tensor_test_recovery_state_timeout),
	KUNIT_CASE(tensor_test_recovery_unload_timeout),
	KUNIT_CASE(tensor_test_recovery_restart_timeout),
	KUNIT_CASE(tensor_test_recovery_limit),
	KUNIT_CASE(tensor_test_recovery_close),
	KUNIT_CASE(tensor_test_recovery_remove),
	KUNIT_CASE(tensor_test_recovery_arrivals_wait),
	KUNIT_CASE(tensor_test_recovery_late_reply),

	KUNIT_CASE(tensor_test_header),
	KUNIT_CASE(tensor_test_fw_iova_reservation),
	KUNIT_CASE(tensor_test_load_normal),
	KUNIT_CASE(tensor_test_load_refused),
	KUNIT_CASE(tensor_test_load_timeout),
	KUNIT_CASE(tensor_test_header_freed_on_success),
	KUNIT_CASE(tensor_test_load_bad_reply),
	KUNIT_CASE(tensor_test_get_state_timeout),
	KUNIT_CASE(tensor_test_start_normal),
	KUNIT_CASE(tensor_test_start_smmu_off),
	KUNIT_CASE(tensor_test_start_refused),
	KUNIT_CASE(tensor_test_start_timeout),
	KUNIT_CASE(tensor_test_start_bad_reply),
	KUNIT_CASE(tensor_test_shutdown_refused),
	KUNIT_CASE(tensor_test_shutdown_suspended),
	KUNIT_CASE(tensor_test_shutdown_holds_power),
	KUNIT_CASE(tensor_test_circ_count),
	KUNIT_CASE(tensor_test_reply_too_long),
	KUNIT_CASE(tensor_test_ring_positions),
	KUNIT_CASE(tensor_test_kci_full_queue),
	KUNIT_CASE(tensor_test_shared_setup),
	KUNIT_CASE(tensor_test_ctx_open_close),
	KUNIT_CASE(tensor_test_ctx_two_clients),
	KUNIT_CASE(tensor_test_ctx_vcid_exhaustion),
	KUNIT_CASE(tensor_test_ctx_ref_outlives_close),
	KUNIT_CASE(tensor_test_ctx_unbind_with_open_file),
	KUNIT_CASE(tensor_test_ctx_close_when_dead),
	KUNIT_CASE(tensor_test_pasid_lazy_not_running),
	KUNIT_CASE(tensor_test_pasid_smmu_off),
	KUNIT_CASE(tensor_test_pasid_two_clients_isolated),
	KUNIT_CASE(tensor_test_pasid_exhaustion),
	KUNIT_CASE(tensor_test_pasid_unwind_every_step),
	KUNIT_CASE(tensor_test_pasid_exit_during_setup),
	KUNIT_CASE(tensor_test_pasid_quarantine_when_dead),
	KUNIT_CASE(tensor_test_pasid_unbind_with_open_file),
	KUNIT_CASE(tensor_test_pasid_shutdown_blocked_while_active),
	KUNIT_CASE(tensor_test_pasid_unbind_quarantined_then_close),
	KUNIT_CASE(tensor_test_iremap_alloc_free_reuse),
	KUNIT_CASE(tensor_test_client_map),
	KUNIT_CASE(tensor_test_client_map_ranges),
	KUNIT_CASE(tensor_test_detach_before_client_unmap),
	KUNIT_CASE(tensor_test_map_unmap_ioctl),
	KUNIT_CASE(tensor_test_review_b_hardening),
	KUNIT_CASE(tensor_test_submit_v2_validation),
	KUNIT_CASE(tensor_test_submit_v2_delivery),
	KUNIT_CASE(tensor_test_submit_v2_concurrency),
	KUNIT_CASE(tensor_test_submit_v2_unbind),
	KUNIT_CASE(tensor_test_dma_rollback),
	KUNIT_CASE(tensor_test_submit_v2_signal),
	KUNIT_CASE(tensor_test_submit_v2_timeout_and_dead),
	KUNIT_CASE(tensor_test_vii_jobs),
	KUNIT_CASE(tensor_test_vii_wakeup_errors),
	KUNIT_CASE(tensor_test_fence_timeline),
	KUNIT_CASE(tensor_test_close_race),
	KUNIT_CASE(tensor_test_vmbox_lifecycle_two_clients),
	KUNIT_CASE(tensor_test_vmbox_wire_format),
	KUNIT_CASE(tensor_test_vmbox_alloc_refused_unwinds),
	KUNIT_CASE(tensor_test_vmbox_alloc_timeout_quarantines),
	KUNIT_CASE(tensor_test_vmbox_post_send_shutdown_quarantines),
	KUNIT_CASE(tensor_test_vmbox_release_failure_quarantines),
	KUNIT_CASE(tensor_test_vmbox_close_after_dead),
	KUNIT_CASE(tensor_test_vmbox_unbind_with_open_file),
	KUNIT_CASE(tensor_test_pm_first_use_to_idle),
	KUNIT_CASE(tensor_test_pm_autosuspend),
	KUNIT_CASE(tensor_test_pm_start_fails),
	KUNIT_CASE(tensor_test_pm_start_timeout),
	KUNIT_CASE(tensor_test_pm_stop_refused),
	KUNIT_CASE(tensor_test_pm_client_quarantined),
	KUNIT_CASE(tensor_test_pm_system_sleep),
	KUNIT_CASE(tensor_test_pm_unbind),
	KUNIT_CASE(tensor_test_pm_unbind_refused),
	KUNIT_CASE(tensor_test_pm_race),
	{}
};

static struct kunit_suite tensor_test_suite = {
	.name = "tensor-tpu",
	.init = tensor_test_init,
	.exit = tensor_test_exit,
	.test_cases = tensor_test_cases,
};

kunit_test_suite(tensor_test_suite);

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
MODULE_DESCRIPTION("KUnit tests for the Tensor G5 TPU driver");
MODULE_LICENSE("GPL");
