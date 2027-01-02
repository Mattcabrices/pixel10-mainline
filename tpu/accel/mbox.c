// SPDX-License-Identifier: GPL-2.0-only
/*
 * Direct-CSR mailbox, KCI handshake, and Litebuf VII queue support for
 * Google Tensor G5 (Laguna) TPU.
 */

#include <linux/bits.h>
#include <linux/dev_printk.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/string.h>

#include <kunit/visibility.h>

#include "tensor_tpu_internal.h"

/* Context CSRs relative to mailbox base (edgetpu-mailbox.h:162-181). */
#define MBOX_CTX_ENABLE			0x0000
#define MBOX_CTX_CMD_DB_EN		0x0008
#define MBOX_CTX_CMD_DB_CLR		0x0010
#define MBOX_CTX_CMD_ADDR_LO		0x0014
#define MBOX_CTX_CMD_ADDR_HI		0x0018
#define MBOX_CTX_CMD_SIZE		0x001c
#define MBOX_CTX_RESP_DB_EN		0x0020
#define MBOX_CTX_RESP_ADDR_LO		0x0028
#define MBOX_CTX_RESP_ADDR_HI		0x002c
#define MBOX_CTX_RESP_SIZE		0x0030
#define MBOX_CTX_SPARE_0		0x0034
#define MBOX_CTX_SPARE_1		0x0038
#define MBOX_CTX_SPARE_2		0x003c
#define MBOX_CTX_SPARE_3		0x0040

/* Command queue CSRs (edgetpu-mailbox.h:183-191). */
#define MBOX_CMD_DB_SET			0x1000
#define MBOX_CMD_HEAD			0x1008
#define MBOX_CMD_TAIL			0x100c

/* Response queue CSRs (edgetpu-mailbox.h:193-202). */
#define MBOX_RESP_DB_CLR		0x1804
#define MBOX_RESP_DB_STATUS		0x1808
#define MBOX_RESP_HEAD			0x180c
#define MBOX_RESP_TAIL			0x1810

#define TPU_KCI_TIMEOUT_MS		2000
#define TPU_CIRC_IDX_MASK		(TPU_CIRC_QUEUE_WRAP_BIT - 1)
#define TPU_CIRC_FULL_MASK		(TPU_CIRC_QUEUE_WRAP_BIT | TPU_CIRC_IDX_MASK)

#if IS_ENABLED(CONFIG_FAULT_INJECTION)
static unsigned int drop_next_vii_reply;
module_param(drop_next_vii_reply, uint, 0600);
MODULE_PARM_DESC(drop_next_vii_reply,
		 "Test only: consume one matched VII reply without completing it");
#endif

static u32 circ_inc(u32 idx, u32 size)
{
	u32 wrap = idx & TPU_CIRC_QUEUE_WRAP_BIT;
	u32 pos = idx & TPU_CIRC_IDX_MASK;

	pos++;
	if (pos >= size) {
		pos = 0;
		wrap ^= TPU_CIRC_QUEUE_WRAP_BIT;
	}
	return wrap | pos;
}

VISIBLE_IF_KUNIT int circ_count(u32 head, u32 tail, u32 size)
{
	u32 h = head & TPU_CIRC_IDX_MASK;
	u32 t = tail & TPU_CIRC_IDX_MASK;

	if ((head | tail) & ~TPU_CIRC_FULL_MASK || h >= size || t >= size)
		return -EINVAL;
	if ((head & TPU_CIRC_QUEUE_WRAP_BIT) == (tail & TPU_CIRC_QUEUE_WRAP_BIT))
		return t >= h ? (int)(t - h) : -EINVAL;
	if (t > h)
		return -EINVAL;
	return size - h + t;
}
EXPORT_SYMBOL_IF_KUNIT(circ_count);

void tensor_mbox_init(struct tensor_tpu_mbox *mb, struct device *dev,
		      void __iomem *base, int irq, u32 queue_size,
		      u32 cmd_elem_size, u32 resp_elem_size)
{
	mb->dev = dev;
	mb->base = base;
	mb->irq = irq;
	mb->irq_requested = false;
	mb->enabled = false;
	mb->queue_size = queue_size;
	mb->cmd_elem_size = cmd_elem_size;
	mb->resp_elem_size = resp_elem_size;
	mb->cmd_vaddr = NULL;
	mb->cmd_daddr = 0;
	mb->resp_vaddr = NULL;
	mb->resp_daddr = 0;
	mb->cmd_tail = 0;
	mb->resp_head = 0;
	spin_lock_init(&mb->lock);
	mutex_init(&mb->kci_lock);
	mb->next_seq = 0;
	mb->inflight = false;
	mb->inflight_done = false;
	mb->protocol_error = false;
	mb->inflight_seq = 0;
	init_completion(&mb->resp_done);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_mbox_init);

u32 tensor_mbox_resp_doorbell_status(const struct tensor_tpu_mbox *mb)
{
	return readl(mb->base + MBOX_RESP_DB_STATUS);
}

u32 tensor_mbox_boot_stage(const struct tensor_tpu_mbox *mb)
{
	return readl(mb->base + MBOX_CTX_SPARE_1);
}

void tensor_mbox_teardown(struct tensor_tpu_mbox *mb, bool write_csr)
{
	unsigned long flags;

	spin_lock_irqsave(&mb->lock, flags);
	if (write_csr && mb->base) {
		writel(0, mb->base + MBOX_CTX_ENABLE);
		/* A late doorbell would look like a live TPU at the next start. */
		writel(1, mb->base + MBOX_RESP_DB_CLR);
	}
	mb->cmd_vaddr = NULL;
	mb->cmd_daddr = 0;
	mb->resp_vaddr = NULL;
	mb->resp_daddr = 0;
	mb->cmd_tail = 0;
	mb->resp_head = 0;
	spin_unlock_irqrestore(&mb->lock, flags);
}

int tensor_mbox_program(struct tensor_tpu_mbox *mb, void *cmd_vaddr,
			dma_addr_t cmd_daddr, void *resp_vaddr,
			dma_addr_t resp_daddr, bool set_kci_iface_ver)
{
	unsigned long flags;

	if (!cmd_vaddr || !resp_vaddr || !mb->queue_size ||
	    mb->queue_size > TPU_CIRC_QUEUE_MAX_SIZE)
		return -EINVAL;
	if ((upper_32_bits(cmd_daddr) & ~0xfU) ||
	    (upper_32_bits(resp_daddr) & ~0xfU))
		return -EINVAL;

	spin_lock_irqsave(&mb->lock, flags);
	mb->cmd_vaddr = cmd_vaddr;
	mb->cmd_daddr = cmd_daddr;
	mb->resp_vaddr = resp_vaddr;
	mb->resp_daddr = resp_daddr;
	mb->cmd_tail = 0;
	mb->resp_head = 0;
	/*
	 * The rings are new and the firmware is not running yet. Sequence
	 * numbers carry on: a reply to an old command never matches a new one.
	 */
	mb->protocol_error = false;

	writel(0, mb->base + MBOX_CTX_ENABLE);
	writel(lower_32_bits(cmd_daddr), mb->base + MBOX_CTX_CMD_ADDR_LO);
	writel(upper_32_bits(cmd_daddr), mb->base + MBOX_CTX_CMD_ADDR_HI);
	writel(mb->queue_size, mb->base + MBOX_CTX_CMD_SIZE);
	writel(0, mb->base + MBOX_CMD_HEAD);
	writel(0, mb->base + MBOX_CMD_TAIL);

	writel(lower_32_bits(resp_daddr), mb->base + MBOX_CTX_RESP_ADDR_LO);
	writel(upper_32_bits(resp_daddr), mb->base + MBOX_CTX_RESP_ADDR_HI);
	writel(mb->queue_size, mb->base + MBOX_CTX_RESP_SIZE);
	writel(0, mb->base + MBOX_RESP_HEAD);
	writel(0, mb->base + MBOX_RESP_TAIL);

	writel(1, mb->base + MBOX_CTX_CMD_DB_CLR);
	writel(1, mb->base + MBOX_RESP_DB_CLR);
	writel(1, mb->base + MBOX_CTX_CMD_DB_EN);
	writel(1, mb->base + MBOX_CTX_RESP_DB_EN);

	writel(set_kci_iface_ver ? TPU_KCI_DRIVER_IFACE_VER : 0,
	       mb->base + MBOX_CTX_SPARE_0);
	writel(0, mb->base + MBOX_CTX_SPARE_1);
	writel(0, mb->base + MBOX_CTX_SPARE_2);
	writel(0, mb->base + MBOX_CTX_SPARE_3);
	writel(1, mb->base + MBOX_CTX_ENABLE);
	spin_unlock_irqrestore(&mb->lock, flags);

	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_mbox_program);

static irqreturn_t tensor_kci_irq_handler(int irq, void *data)
{
	struct tensor_tpu_mbox *mb = data;
	unsigned long flags;
	u32 tail, consumed = 0;
	int count;

	if (!readl(mb->base + MBOX_RESP_DB_STATUS))
		return IRQ_NONE;

	writel(1, mb->base + MBOX_RESP_DB_CLR);

	spin_lock_irqsave(&mb->lock, flags);
	if (!mb->enabled || !mb->resp_vaddr) {
		spin_unlock_irqrestore(&mb->lock, flags);
		return IRQ_HANDLED;
	}

	tail = readl(mb->base + MBOX_RESP_TAIL);
	count = circ_count(mb->resp_head, tail, mb->queue_size);
	if (count < 0) {
		mb->protocol_error = true;
		if (mb->inflight)
			complete(&mb->resp_done);
		spin_unlock_irqrestore(&mb->lock, flags);
		return IRQ_HANDLED;
	}

	/* Order reading response ring entries after observing resp_tail CSR. */
	dma_rmb();

	while (consumed < count) {
		u32 slot = mb->resp_head & TPU_CIRC_IDX_MASK;
		struct tensor_kci_resp resp;
		u64 seq;

		memcpy(&resp, (u8 *)mb->resp_vaddr + slot * sizeof(resp),
		       sizeof(resp));
		mb->resp_head = circ_inc(mb->resp_head, mb->queue_size);
		consumed++;

		seq = le64_to_cpu(resp.seq);
		if (seq & TPU_KCI_REVERSE_FLAG)
			continue;

		if (mb->inflight && seq == mb->inflight_seq) {
			mb->inflight_resp = resp;
			mb->inflight = false;
			mb->inflight_done = true;
			complete(&mb->resp_done);
		}
	}

	if (consumed) {
		writel(mb->resp_head, mb->base + MBOX_RESP_HEAD);
		if (consumed >= mb->queue_size / 2)
			writel(1, mb->base + MBOX_CMD_DB_SET);
	}
	spin_unlock_irqrestore(&mb->lock, flags);

	return IRQ_HANDLED;
}

static void tensor_vii_wake_all_locked(struct tensor_tpu_mbox *mb)
{
	unsigned int pasid;

	lockdep_assert_held(&mb->lock);
	for (pasid = TPU_PASID_MIN; pasid <= TPU_PASID_MAX; pasid++) {
		if (mb->pending[pasid])
			complete(&mb->pending[pasid]->done);
	}
}

VISIBLE_IF_KUNIT irqreturn_t tensor_vii_irq_handler(int irq, void *data)
{
	struct tensor_tpu_mbox *mb = data;
	unsigned long flags;
	u32 tail, consumed = 0;
	int count;

	if (!readl(mb->base + MBOX_RESP_DB_STATUS))
		return IRQ_NONE;

	writel(1, mb->base + MBOX_RESP_DB_CLR);

	spin_lock_irqsave(&mb->lock, flags);
	if (!mb->enabled || !mb->resp_vaddr) {
		spin_unlock_irqrestore(&mb->lock, flags);
		return IRQ_HANDLED;
	}

	tail = readl(mb->base + MBOX_RESP_TAIL);
	count = circ_count(mb->resp_head, tail, mb->queue_size);
	if (count < 0) {
		mb->protocol_error = true;
		tensor_vii_wake_all_locked(mb);
		spin_unlock_irqrestore(&mb->lock, flags);
		return IRQ_HANDLED;
	}

	/* Order advancing resp_head after observing firmware resp_tail CSR. */
	dma_rmb();

	while (consumed < count) {
		struct tensor_vii_resp *ring = mb->resp_vaddr;
		struct tensor_vii_resp resp;
		struct tensor_job *job = NULL;
		u32 pasid;

		/* Firmware can still write the slot: check and use one copy. */
		memcpy(&resp, &ring[mb->resp_head & TPU_CIRC_IDX_MASK], sizeof(resp));
		pasid = le32_to_cpu(resp.client_id) & U16_MAX;
		if (pasid && pasid <= TPU_PASID_MAX)
			job = mb->pending[pasid];
		if (job && job->seq == le32_to_cpu(resp.seq)) {
#if IS_ENABLED(CONFIG_FAULT_INJECTION)
			if (xchg(&drop_next_vii_reply, 0)) {
				dev_info(mb->dev, "Test: dropped one VII reply\n");
				goto consumed_reply;
			}
#endif
			job->response = resp;
			mb->pending[pasid] = NULL;
			complete(&job->done);
		}
#if IS_ENABLED(CONFIG_FAULT_INJECTION)
consumed_reply:
#endif
		mb->resp_head = circ_inc(mb->resp_head, mb->queue_size);
		consumed++;
	}

	if (consumed) {
		writel(mb->resp_head, mb->base + MBOX_RESP_HEAD);
		if (consumed >= mb->queue_size / 2)
			writel(1, mb->base + MBOX_CMD_DB_SET);
	}
	spin_unlock_irqrestore(&mb->lock, flags);

	return IRQ_HANDLED;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_vii_irq_handler);

int tensor_vii_publish(struct tensor_tpu_mbox *mb, u32 pasid,
		       struct tensor_vii_cmd *cmd, struct tensor_job *job)
{
	struct tensor_vii_cmd *ring;
	unsigned long flags;
	int count, ret = 0;

	if (!pasid || pasid > TPU_PASID_MAX)
		return -EINVAL;

	spin_lock_irqsave(&mb->lock, flags);
	ring = mb->cmd_vaddr;
	if (!mb->enabled || !ring || !mb->resp_vaddr) {
		ret = -ENODEV;
		goto out;
	}
	count = circ_count(readl(mb->base + MBOX_CMD_HEAD), mb->cmd_tail,
			   mb->queue_size);
	if (count < 0) {
		mb->protocol_error = true;
		tensor_vii_wake_all_locked(mb);
	}
	if (mb->protocol_error) {
		ret = -EPROTO;
		goto out;
	}
	if (mb->pending[pasid] || count == mb->queue_size) {
		ret = -EBUSY;
		goto out;
	}
	/* Never reuse a sequence, even across PASID recycling. */
	if (mb->next_seq == U32_MAX) {
		ret = -EOVERFLOW;
		goto out;
	}

	init_completion(&job->done);
	job->error = 0;
	job->seq = ++mb->next_seq;
	cmd->seq = cpu_to_le32(job->seq);
	cmd->client_id = cpu_to_le32(pasid);
	mb->pending[pasid] = job;
	ring[mb->cmd_tail & TPU_CIRC_IDX_MASK] = *cmd;
	dma_wmb();
	mb->cmd_tail = circ_inc(mb->cmd_tail, mb->queue_size);
	writel(mb->cmd_tail, mb->base + MBOX_CMD_TAIL);
	writel(1, mb->base + MBOX_CMD_DB_SET);
out:
	spin_unlock_irqrestore(&mb->lock, flags);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_vii_publish);

/* Stop host activity, retaining every DMA-visible address until GSA proof. */
void tensor_mbox_quiesce(struct tensor_tpu_mbox *mb, bool write_csr)
{
	unsigned long flags;
	unsigned int pasid;

	spin_lock_irqsave(&mb->lock, flags);
	mb->enabled = false;
	if (write_csr) {
		writel(0, mb->base + MBOX_CTX_RESP_DB_EN);
		writel(0, mb->base + MBOX_CTX_CMD_DB_EN);
		writel(0, mb->base + MBOX_CTX_ENABLE);
		readl(mb->base + MBOX_CTX_ENABLE);
	}
	for (pasid = TPU_PASID_MIN; pasid <= TPU_PASID_MAX; pasid++) {
		struct tensor_job *job = mb->pending[pasid];

		if (!job)
			continue;
		mb->pending[pasid] = NULL;
		job->error = -EIO;
		complete(&job->done);
	}
	if (mb->inflight) {
		mb->inflight = false;
		complete(&mb->resp_done);
	}
	spin_unlock_irqrestore(&mb->lock, flags);
}

/* Callers must serialize enable/disable IRQ under hw->lock. */
int tensor_kci_enable_irq(struct tensor_tpu_mbox *mb)
{
	unsigned long flags;
	int ret;

	if (mb->irq_requested)
		return 0;

	spin_lock_irqsave(&mb->lock, flags);
	mb->enabled = true;
	spin_unlock_irqrestore(&mb->lock, flags);

	ret = request_irq(mb->irq, tensor_kci_irq_handler, 0,
			  "tensor-tpu-kci", mb);
	if (ret) {
		spin_lock_irqsave(&mb->lock, flags);
		mb->enabled = false;
		spin_unlock_irqrestore(&mb->lock, flags);
		return ret;
	}

	mb->irq_requested = true;
	return 0;
}

void tensor_kci_disable_irq(struct tensor_tpu_mbox *mb)
{
	unsigned long flags;

	if (!mb->irq_requested)
		return;

	spin_lock_irqsave(&mb->lock, flags);
	mb->enabled = false;
	if (mb->inflight) {
		mb->inflight = false;
		complete(&mb->resp_done);
	}
	spin_unlock_irqrestore(&mb->lock, flags);

	free_irq(mb->irq, mb);
	mb->irq_requested = false;
}

int tensor_vii_enable_irq(struct tensor_tpu_mbox *mb)
{
	unsigned long flags;
	int ret;

	if (mb->irq_requested)
		return 0;

	spin_lock_irqsave(&mb->lock, flags);
	mb->enabled = true;
	spin_unlock_irqrestore(&mb->lock, flags);

	ret = request_irq(mb->irq, tensor_vii_irq_handler, 0,
			  "tensor-tpu-vii", mb);
	if (ret) {
		spin_lock_irqsave(&mb->lock, flags);
		mb->enabled = false;
		spin_unlock_irqrestore(&mb->lock, flags);
		return ret;
	}

	mb->irq_requested = true;
	return 0;
}

void tensor_vii_disable_irq(struct tensor_tpu_mbox *mb)
{
	unsigned long flags;

	if (mb->base || mb->enabled || mb->irq_requested) {
		spin_lock_irqsave(&mb->lock, flags);
		mb->enabled = false;
		tensor_vii_wake_all_locked(mb);
		spin_unlock_irqrestore(&mb->lock, flags);
	}

	if (!mb->irq_requested)
		return;

	free_irq(mb->irq, mb);
	mb->irq_requested = false;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_vii_disable_irq);

static int tensor_kci_send_locked(struct tensor_tpu_mbox *mb, u16 code,
				  dma_addr_t dma_addr, u32 dma_size,
				  u32 dma_flags, struct tensor_kci_resp *out)
{
	struct tensor_kci_cmd cmd = {};
	struct tensor_kci_resp resp = {};
	unsigned long flags, left;
	u32 head, slot;
	int count;
	u64 seq;
	bool done, enabled, protocol_error;

	lockdep_assert_held(&mb->kci_lock);

	spin_lock_irqsave(&mb->lock, flags);
	if (!mb->enabled || !mb->cmd_vaddr) {
		spin_unlock_irqrestore(&mb->lock, flags);
		return -ENODEV;
	}

	head = readl(mb->base + MBOX_CMD_HEAD);
	count = circ_count(head, mb->cmd_tail, mb->queue_size);
	if (mb->protocol_error || count < 0) {
		spin_unlock_irqrestore(&mb->lock, flags);
		return -EPROTO;
	}
	if (count == mb->queue_size) {
		spin_unlock_irqrestore(&mb->lock, flags);
		return -EBUSY;
	}

	seq = ++mb->next_seq;
	if (!seq || (seq & TPU_KCI_REVERSE_FLAG)) {
		seq = 1;
		mb->next_seq = 1;
	}

	cmd.seq = cpu_to_le64(seq);
	cmd.code = cpu_to_le16(code);
	cmd.dma_addr = cpu_to_le64(dma_addr);
	cmd.dma_size = cpu_to_le32(dma_size);
	cmd.dma_flags = cpu_to_le32(dma_flags);

	slot = mb->cmd_tail & TPU_CIRC_IDX_MASK;
	memcpy((u8 *)mb->cmd_vaddr + slot * sizeof(cmd), &cmd, sizeof(cmd));

	/* Make KCI command visible in shared memory before updating tail CSR. */
	dma_wmb();

	reinit_completion(&mb->resp_done);
	mb->inflight = true;
	mb->inflight_done = false;
	mb->inflight_seq = seq;

	mb->cmd_tail = circ_inc(mb->cmd_tail, mb->queue_size);
	writel(mb->cmd_tail, mb->base + MBOX_CMD_TAIL);
	writel(1, mb->base + MBOX_CMD_DB_SET);
	spin_unlock_irqrestore(&mb->lock, flags);

	left = wait_for_completion_timeout(&mb->resp_done,
					   msecs_to_jiffies(TPU_KCI_TIMEOUT_MS));

	spin_lock_irqsave(&mb->lock, flags);
	done = mb->inflight_done;
	enabled = mb->enabled;
	protocol_error = mb->protocol_error;
	mb->inflight = false;
	if (done)
		resp = mb->inflight_resp;
	spin_unlock_irqrestore(&mb->lock, flags);

	if (protocol_error)
		return -EPROTO;
	if (!done) {
		if (!enabled)
			return -ESHUTDOWN;
		dev_err(mb->dev,
			"KCI cmd %u seq %llu timed out (left=%lu boot_stage=%#x)\n",
			code, seq, left, tensor_mbox_boot_stage(mb));
		return -ETIMEDOUT;
	}

	if (out)
		*out = resp;

	if (le16_to_cpu(resp.code) != 0) {
		dev_err(mb->dev, "KCI cmd %u failed: status=%u retval=%#x\n",
			code, le16_to_cpu(resp.code), le32_to_cpu(resp.retval));
		return -EIO;
	}

	return 0;
}

int tensor_kci_send(struct tensor_tpu_mbox *mb, u16 code, dma_addr_t dma_addr,
		    u32 dma_size, u32 dma_flags, struct tensor_kci_resp *out)
{
	int ret;

	mutex_lock(&mb->kci_lock);
	ret = tensor_kci_send_locked(mb, code, dma_addr, dma_size, dma_flags,
				     out);
	mutex_unlock(&mb->kci_lock);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_kci_send);

int tensor_kci_exchange_info(struct tensor_tpu_mbox *mb, void *buf_vaddr,
			     dma_addr_t buf_daddr, struct tensor_fw_info *info)
{
	int ret;

	mutex_lock(&mb->kci_lock);
	memset(buf_vaddr, 0, sizeof(*info));
	/* Ensure zeroed info buffer is visible before firmware writes it. */
	dma_wmb();

	ret = tensor_kci_send_locked(mb, TPU_KCI_CODE_EXCHANGE_INFO, buf_daddr,
				     sizeof(*info), 0, NULL);
	if (!ret) {
		/* Order reading firmware info after KCI response completion. */
		dma_rmb();
		memcpy(info, buf_vaddr, sizeof(*info));
	}
	mutex_unlock(&mb->kci_lock);
	return ret;
}

int tensor_kci_map_telemetry(struct tensor_tpu_mbox *mb, u16 code,
			     dma_addr_t buf_daddr, u32 buf_size)
{
	return tensor_kci_send(mb, code, buf_daddr, buf_size, 0, NULL);
}

int tensor_kci_alloc_vmbox(struct tensor_tpu_mbox *mb, void *buf_vaddr,
			   dma_addr_t buf_daddr, u32 pasid, u8 vcid,
			   bool first_open, bool first_party)
{
	struct tensor_kci_alloc_vmbox detail = {};
	int ret;

	detail.client_id = cpu_to_le32(pasid);
	detail.slice_index = vcid;
	detail.first_open = first_open ? 1 : 0;
	detail.first_party = first_party ? 1 : 0;

	mutex_lock(&mb->kci_lock);
	memcpy(buf_vaddr, &detail, sizeof(detail));
	/* Ensure allocate-vmbox descriptor is visible before KCI send. */
	dma_wmb();

	ret = tensor_kci_send_locked(mb, TPU_KCI_CODE_ALLOCATE_VMBOX, buf_daddr,
				     sizeof(detail), 0, NULL);
	mutex_unlock(&mb->kci_lock);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_kci_alloc_vmbox);

int tensor_kci_release_vmbox(struct tensor_tpu_mbox *mb, void *buf_vaddr,
			     dma_addr_t buf_daddr, u32 pasid)
{
	struct tensor_kci_release_vmbox detail = {};
	int ret;

	detail.client_id = cpu_to_le32(pasid);

	mutex_lock(&mb->kci_lock);
	memcpy(buf_vaddr, &detail, sizeof(detail));
	/* Ensure release-vmbox descriptor is visible before KCI send. */
	dma_wmb();

	ret = tensor_kci_send_locked(mb, TPU_KCI_CODE_RELEASE_VMBOX, buf_daddr,
				     sizeof(detail), 0, NULL);
	mutex_unlock(&mb->kci_lock);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(tensor_kci_release_vmbox);

