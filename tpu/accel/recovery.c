// SPDX-License-Identifier: GPL-2.0-only
/*
 * Recovery from a job timeout: prove that the TPU is off, then reclaim what it
 * could reach. The next client starts it again through tensor_tpu_pm_get().
 * Never takes a context lock while holding hw->lock.
 */
#include <linux/gsa/gsa_tpu.h>
#include <linux/jiffies.h>
#include <linux/pm_runtime.h>
#include <kunit/static_stub.h>
#include <kunit/visibility.h>

#include "tensor_tpu_internal.h"

void tensor_recovery_queue(struct tensor_tpu *tpu)
{
	KUNIT_STATIC_STUB_REDIRECT(tensor_recovery_queue, tpu);
	schedule_work(&tpu->recovery_work);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_recovery_queue);

void tensor_recover_locked(struct tensor_ctx *guilty)
{
	struct tensor_tpu *tpu = guilty->tpu;
	struct tensor_tpu_hw *hw = tpu->hw;
	struct tensor_ctx *ctx;

	lockdep_assert_held(&guilty->lock);
	lockdep_assert_held(&hw->lock);
	if (hw->dead || hw->shutdown_uncertain || hw->recovering)
		return;
	if (hw->removing || hw->reset_count >= TENSOR_RESET_LIMIT) {
		tensor_tpu_mark_dead_locked(tpu, "VII recovery unavailable or reset limit reached");
		return;
	}

	hw->recovering = true;
	hw->reset_count++;
	/* Power must outlast the clients. The worker drops this. */
	pm_runtime_get_noresume(tpu->dev);
	/* Pin the complete reset cohort before close can unlink any member. */
	mutex_lock(&tpu->ctx_lock);
	list_for_each_entry(ctx, &tpu->ctx_list, node) {
		/* A client that has not used the TPU loses nothing. */
		if (!ctx->domain_attached)
			continue;
		tensor_ctx_get(ctx);
		tpu->reset_ctxs[tpu->num_reset_ctxs++] = ctx;
		WRITE_ONCE(ctx->reset_error, ctx == guilty ? -ETIMEDOUT : -EIO);
	}
	mutex_unlock(&tpu->ctx_lock);

	/* No allocation, unmap, PASID release, or pool teardown here. */
	tensor_mbox_quiesce(&hw->vii, hw->power_held);
	tensor_mbox_quiesce(&hw->kci, hw->power_held);
	tensor_vii_disable_irq(&hw->vii);
	tensor_kci_disable_irq(&hw->kci);
	dev_warn(tpu->dev, "VII recovery %u: submissions stopped\n", hw->reset_count);
	tensor_recovery_queue(tpu);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_recover_locked);

/*
 * GSA returns a state, not an errno-style success value. Confirm independently,
 * then unload and require INACTIVE before releasing *any* DMA-visible object.
 * A failed exchange is terminal: no retries or subsequent GSA commands.
 */
static int tensor_recovery_off_locked(struct tensor_tpu *tpu)
{
	struct tensor_tpu_hw *hw = tpu->hw;
	int state;

	lockdep_assert_held(&hw->lock);
	if (!hw->power_held)
		return -EIO;
	state = tensor_gsa_cmd(hw->gsa, GSA_TPU_SHUTDOWN);
	if (state != GSA_TPU_STATE_LOADED && state != GSA_TPU_STATE_INACTIVE)
		return state < 0 ? state : -EIO;
	state = tensor_gsa_cmd(hw->gsa, GSA_TPU_GET_STATE);
	if (state != GSA_TPU_STATE_LOADED && state != GSA_TPU_STATE_INACTIVE)
		return state < 0 ? state : -EIO;
	if (state == GSA_TPU_STATE_LOADED) {
		state = tensor_gsa_unload(hw->gsa);
		if (state)
			return state < 0 ? state : -EIO;
		state = tensor_gsa_cmd(hw->gsa, GSA_TPU_GET_STATE);
		if (state != GSA_TPU_STATE_INACTIVE)
			return state < 0 ? state : -EIO;
	}
	hw->fw_running = false;
	hw->fw_loaded = false;
	hw->enabled_pasids = 0;
	dev_info(tpu->dev, "VII recovery: GSA confirmed INACTIVE\n");
	return 0;
}

void tensor_recovery_run(struct tensor_tpu *tpu)
{
	struct tensor_tpu_hw *hw = tpu->hw;
	unsigned long deadline;
	unsigned int i;
	int ret;

	mutex_lock(&hw->lock);
	ret = hw->dead || hw->shutdown_uncertain ? -EIO :
		tensor_recovery_off_locked(tpu);
	if (ret)
		tensor_tpu_mark_dead_locked(tpu, "VII recovery: shutdown unproven");
	mutex_unlock(&hw->lock);
	deadline = jiffies + msecs_to_jiffies(2000);

	for (i = 0; i < tpu->num_reset_ctxs; i++) {
		struct tensor_ctx *ctx = tpu->reset_ctxs[i];
		long left = time_before(jiffies, deadline) ? deadline - jiffies : 0;

		/* No driver locks: submitters must finish their stack-owned jobs. */
		if (!ret && !wait_for_completion_timeout(&ctx->idle, left))
			ret = -ETIMEDOUT;
		mutex_lock(&ctx->lock);
		mutex_lock(&hw->lock);
		if (!ret && !hw->dead)
			tensor_ctx_reset_locked(ctx);
		else
			tensor_ctx_quarantine_locked(ctx);
		if (hw->dead)
			ret = -EIO;
		mutex_unlock(&hw->lock);
		mutex_unlock(&ctx->lock);
		tpu->reset_ctxs[i] = NULL;
		tensor_ctx_put(ctx);
	}

	mutex_lock(&hw->lock);
	tpu->num_reset_ctxs = 0;
	/* GSA has nothing left to do: this frees the rings and the mappings. */
	if (!ret)
		ret = tensor_shutdown_and_unload_locked(tpu);
	if (ret)
		tensor_tpu_mark_dead_locked(tpu, "VII recovery failed");
	else
		dev_info(tpu->dev, "VII recovery complete: reopen contexts\n");
	hw->recovering = false;
	mutex_unlock(&hw->lock);
	tensor_tpu_pm_put(tpu);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_recovery_run);

static void tensor_recovery_work(struct work_struct *work)
{
	struct tensor_tpu *tpu = container_of(work, struct tensor_tpu, recovery_work);

	tensor_recovery_run(tpu);
}

void tensor_recovery_init(struct tensor_tpu *tpu)
{
	INIT_WORK(&tpu->recovery_work, tensor_recovery_work);
}

/* The work is queued before hw->lock is dropped, so there is none to miss. */
void tensor_recovery_wait(struct tensor_tpu *tpu)
{
	flush_work(&tpu->recovery_work);
}

void tensor_recovery_stop(struct tensor_tpu *tpu)
{
	struct tensor_tpu_hw *hw = tpu->hw;

	if (!hw)
		return;
	mutex_lock(&hw->lock);
	hw->removing = true;
	mutex_lock(&tpu->ctx_lock);
	tpu->unplugging = true;
	mutex_unlock(&tpu->ctx_lock);
	mutex_unlock(&hw->lock);
	/* Do not cancel: the queued worker owns the reset cohort references. */
	flush_work(&tpu->recovery_work);
}
EXPORT_SYMBOL_IF_KUNIT(tensor_recovery_stop);
