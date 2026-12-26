/* Copyright (c) 2018-2021, The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

/* -------------------------------------------------------------------------
 * Includes
 * -------------------------------------------------------------------------
 */
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>

#include "npu_hw_access.h"
#include "npu_mgr.h"
#include "npu_firmware.h"
#include "npu_hw.h"
#include "npu_host_ipc.h"
#include "npu_common.h"

/* -------------------------------------------------------------------------
 * Defines
 * -------------------------------------------------------------------------
 */
#define LOG_MSG_HEADER_SIZE      20
#define LOG_MSG_START_MSG_INDEX  5
#define LOG_MSG_TOTAL_SIZE_INDEX 0
#define LOG_MSG_MSG_ID_INDEX     1

#define NPU_FW_TIMEOUT_MS                1000
#define NPU_FW_POLL_US                   100

/* -------------------------------------------------------------------------
 * File Scope Function Prototypes
 * -------------------------------------------------------------------------
 */
static void host_irq_wq(struct work_struct *work);
static void npu_expire_execution(struct work_struct *work);
static void npu_check_deadlines(struct npu_host_ctx *ctx, bool expire);
static void fw_deinit_wq(struct work_struct *work);
static void fw_deinit_locked(struct npu_device *npu_dev, bool ssr,
			     bool fw_alive);
static void turn_off_fw_logging(struct npu_device *npu_dev);
static int wait_for_status_ready(struct npu_device *npu_dev,
	uint32_t status_reg, uint32_t status_bits);
static struct npu_network *alloc_network(struct npu_host_ctx *ctx,
	struct npu_client *client);
static struct npu_network *get_network_by_hdl(struct npu_host_ctx *ctx,
	struct npu_client *client, uint32_t hdl);
static struct npu_network *get_network_by_id(struct npu_host_ctx *ctx,
	struct npu_client *client, int64_t id);
static void free_network(struct npu_host_ctx *ctx, struct npu_client *client,
	int64_t id);
static int network_get(struct npu_network *network);
static int network_put(struct npu_network *network);
static void app_msg_proc(struct npu_host_ctx *host_ctx, uint32_t *msg);
static void log_msg_proc(struct npu_device *npu_dev, uint32_t *msg);
static void host_session_msg_hdlr_locked(struct npu_host_ctx *host_ctx);
static void host_session_log_hdlr(struct npu_device *npu_dev);
static int host_error_hdlr(struct npu_device *npu_dev, bool force);
static int npu_send_network_cmd(struct npu_device *npu_dev,
	struct npu_network *network, void *cmd_ptr, bool async);
static int npu_send_misc_cmd(struct npu_device *npu_dev, uint32_t q_idx,
	void *cmd_ptr);
static void npu_queue_event(struct npu_client *client, struct npu_kevent *evt);
static int npu_notify_dsp(struct npu_device *npu_dev, bool pwr_up);
static int npu_notify_aop(struct npu_device *npu_dev, bool on);
static int update_dcvs_activity(struct npu_device *npu_dev, uint32_t activity);
static void npu_destroy_wq(struct npu_host_ctx *host_ctx);
static struct workqueue_struct *npu_create_wq(struct npu_host_ctx *host_ctx,
	const char *name);

/* The host lock protects membership and every access by the receiver. */
struct npu_property_request {
	struct list_head node;
	struct completion *done;
	struct msm_npu_property *property;
	uint32_t trans_id;
	uint32_t response;
	int status;
};

/*
 * The host lock serializes all map list changes with execution and unmap.
 * One bit per live model lets unrelated buffers be released independently.
 */
static void npu_pin_patch(struct npu_network *network, u64 addr)
{
	struct npu_ion_buf *buf;

	BUILD_BUG_ON(MAX_LOADED_NETWORK > BITS_PER_LONG);
	list_for_each_entry(buf, &network->client->mapped_buffer_list, list) {
		if (buf->published && buf->iova == addr)
			buf->exec_users |= BIT(network->id - 1);
	}
}

/* CDSP counts overlapping executions and checks for peer loss on each. */
static void npu_end_execution(struct npu_host_ctx *ctx,
			      struct npu_network *network)
{
	struct npu_ion_buf *buf;

	lockdep_assert_held(&ctx->lock);
	if (!network->executing)
		return;

	list_for_each_entry(buf, &network->client->mapped_buffer_list, list)
		buf->exec_users &= ~BIT(network->id - 1);
	network->executing = false;
	if (network->cmd_async)
		npu_check_deadlines(ctx, false);
	if (npu_notify_cdsprm_cxlimit_activity(ctx->npu_dev, false))
		pr_warn("failed to notify CDSP of idle NPU\n");
}

static int npu_begin_execution(struct npu_host_ctx *ctx,
			       struct npu_network *network)
{
	int ret;

	lockdep_assert_held(&ctx->lock);
	network->executing = true;
	ret = npu_notify_cdsprm_cxlimit_activity(ctx->npu_dev, true);
	/* A watchdog IRQ can arrive during the CDSP acknowledgment. */
	if (!ret && READ_ONCE(ctx->fw_error))
		ret = -EIO;
	if (ret)
		npu_end_execution(ctx, network);

	return ret;
}

static unsigned long npu_cmd_timeout(struct npu_host_ctx *ctx)
{
	return ctx->fw_dbg_mode & FW_DBG_MODE_INC_TIMEOUT ?
		NW_DEBUG_TIMEOUT : NW_CMD_TIMEOUT;
}

static void npu_abort_properties(struct npu_host_ctx *host_ctx)
{
	struct npu_property_request *req, *next;

	lockdep_assert_held(&host_ctx->lock);
	list_for_each_entry_safe(req, next, &host_ctx->properties, node) {
		list_del_init(&req->node);
		req->status = -EIO;
		complete(req->done);
	}
}

/* -------------------------------------------------------------------------
 * Function Definitions - Init / Deinit
 * -------------------------------------------------------------------------
 */
int fw_init(struct npu_device *npu_dev)
{
	uint32_t reg_val;
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;
	int ret = 0, retry_cnt = 3;
	bool need_retry;

	mutex_lock(&host_ctx->lock);
	if (host_ctx->stopping) {
		mutex_unlock(&host_ctx->lock);
		return -ENODEV;
	}
	if (host_ctx->fw_state == FW_ENABLED) {
		if (READ_ONCE(host_ctx->fw_error)) {
			mutex_unlock(&host_ctx->lock);
			return -EIO;
		}
		host_ctx->fw_ref_cnt++;
		pr_debug("fw_ref_cnt %d\n", host_ctx->fw_ref_cnt);
		mutex_unlock(&host_ctx->lock);
		return 0;
	}

retry:
	need_retry = false;
	npu_notify_aop(npu_dev, true);

	ret = npu_enable_core_power(npu_dev);
	if (ret)
		goto enable_pw_fail;

	if (npu_enable_sys_cache(npu_dev)) {
		ret = -EPERM;
		goto enable_sys_cache_fail;
	}

	/* Boot the NPU subsystem */
	host_ctx->subsystem_handle = subsystem_get_local("npu");
	if (IS_ERR(host_ctx->subsystem_handle)) {
		pr_err("pil load npu fw failed\n");
		ret = -ENODEV;
		goto subsystem_get_fail;
	}

	/* Clear control/status registers */
	REGW(npu_dev, REG_NPU_FW_CTRL_STATUS, 0x0);
	REGW(npu_dev, REG_NPU_HOST_CTRL_VALUE, 0x0);
	REGW(npu_dev, REG_FW_TO_HOST_EVENT, 0x0);

	pr_debug("fw_dbg_mode %x\n", host_ctx->fw_dbg_mode);
	reg_val = 0;
	if (host_ctx->fw_dbg_mode & FW_DBG_MODE_PAUSE)
		reg_val |= HOST_CTRL_STATUS_FW_PAUSE_VAL;

	if (host_ctx->fw_dbg_mode & FW_DBG_DISABLE_WDOG)
		reg_val |= HOST_CTRL_STATUS_DISABLE_WDOG_VAL;

	REGW(npu_dev, REG_NPU_HOST_CTRL_STATUS, reg_val);
	/* Read back to flush all registers for fw to read */
	REGR(npu_dev, REG_NPU_HOST_CTRL_STATUS);

	/* Post PIL clocks */
	ret = npu_enable_post_pil_clocks(npu_dev);
	if (ret)
		goto enable_post_clk_fail;

	/*
	 * Set logging state and clock gating state
	 * during FW bootup initialization
	 */
	reg_val = REGR(npu_dev, REG_NPU_HOST_CTRL_STATUS);

	/* Enable clock gating only if the HW access platform allows it */
	if (npu_hw_clk_gating_enabled())
		reg_val |= HOST_CTRL_STATUS_BOOT_ENABLE_CLK_GATE_VAL;

	REGW(npu_dev, REG_NPU_HOST_CTRL_STATUS, reg_val);

	/* Initialize the host side IPC */
	ret = npu_host_ipc_pre_init(npu_dev);
	if (ret) {
		pr_err("npu_host_ipc_pre_init failed %d\n", ret);
		goto wait_fw_ready_fail;
	}

	/* Keep reading ctrl status until NPU is ready */
	pr_debug("waiting for status ready from fw\n");

	if (wait_for_status_ready(npu_dev, REG_NPU_FW_CTRL_STATUS,
		FW_CTRL_STATUS_MAIN_THREAD_READY_VAL)) {
		ret = -EPERM;
		need_retry = true;
		goto wait_fw_ready_fail;
	}

	npu_host_ipc_post_init(npu_dev);

	/* Clear the old generation before an IRQ can signal a new fault. */
	host_ctx->wdg_irq_sts = 0;
	host_ctx->err_irq_sts = 0;
	WRITE_ONCE(host_ctx->fw_error, false);
	if (npu_enable_irq(npu_dev)) {
		ret = -EPERM;
		goto wait_fw_ready_fail;
	}

	if (!READ_ONCE(host_ctx->fw_error))
		npu_notify_dsp(npu_dev, true);

	/* An IRQ may have reported a fault while DSP startup was pending. */
	host_ctx->fw_state = FW_ENABLED;
	if (READ_ONCE(host_ctx->fw_error)) {
		fw_deinit_locked(npu_dev, true, false);
		mutex_unlock(&host_ctx->lock);
		return -EIO;
	}
	host_ctx->fw_ref_cnt++;
	WRITE_ONCE(host_ctx->generation, host_ctx->generation + 1);

	mutex_unlock(&host_ctx->lock);
	pr_debug("firmware init complete\n");
	pr_debug("fw_ref_cnt %d\n", host_ctx->fw_ref_cnt);

	/* Set logging state */
	if (!npu_hw_log_enabled(npu_dev)) {
		pr_debug("fw logging disabled\n");
		turn_off_fw_logging(npu_dev);
	}

	return ret;

wait_fw_ready_fail:
	npu_disable_post_pil_clocks(npu_dev);
enable_post_clk_fail:
	subsystem_put_local(host_ctx->subsystem_handle);
subsystem_get_fail:
	npu_disable_sys_cache(npu_dev);
enable_sys_cache_fail:
	npu_disable_core_power(npu_dev);
enable_pw_fail:
	npu_notify_aop(npu_dev, false);
	host_ctx->fw_state = FW_DISABLED;
	if (need_retry && (retry_cnt > 0)) {
		retry_cnt--;
		pr_warn("retry fw init %d\n", retry_cnt);
		goto retry;
	}
	mutex_unlock(&host_ctx->lock);
	return ret;
}

static void fw_deinit_locked(struct npu_device *npu_dev, bool ssr,
			     bool fw_alive)
{
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;
	struct ipc_cmd_shutdown_pkt cmd_shutdown_pkt;
	struct npu_network *network = NULL;
	int ret = 0, i;

	lockdep_assert_held(&host_ctx->lock);
	if (!ssr && (host_ctx->fw_ref_cnt > 0))
		host_ctx->fw_ref_cnt--;

	pr_debug("fw_ref_cnt %d\n", host_ctx->fw_ref_cnt);

	if (host_ctx->fw_state != FW_ENABLED) {
		pr_err("fw is not enabled\n");
		return;
	}

	if ((host_ctx->fw_ref_cnt > 0) && !ssr)
		return;

	npu_abort_properties(host_ctx);
	cancel_delayed_work(&host_ctx->exec_timeout);
	/* A manual power vote can keep the rails up across firmware boots. */
	WRITE_ONCE(npu_dev->pwrctrl.dcvs_mode, 0);
	npu_dev->pwrctrl.cur_dcvs_activity = npu_dev->pwrctrl.num_pwrlevels;
	npu_disable_irq(npu_dev);

	if (fw_alive) {
		/* Command header */
		cmd_shutdown_pkt.header.cmd_type = NPU_IPC_CMD_SHUTDOWN;
		cmd_shutdown_pkt.header.size =
			sizeof(struct ipc_cmd_shutdown_pkt);
		cmd_shutdown_pkt.header.trans_id =
			atomic_add_return(1, &host_ctx->ipc_trans_id);
		cmd_shutdown_pkt.header.flags = 0xF;
		cmd_shutdown_pkt.shutdown_flags = NPU_SHUTDOWN_IMMEDIATE;
		ret = npu_host_ipc_send_cmd(npu_dev,
			IPC_QUEUE_CMD_HIGH_PRIORITY, &cmd_shutdown_pkt);

		pr_debug("NPU_IPC_CMD_SHUTDOWN sent status: %d\n", ret);

		if (ret) {
			pr_err("npu_host_ipc_send_cmd failed\n");
		} else {
			/* Keep reading ctrl status until NPU shuts down */
			pr_debug("waiting for shutdown status from fw\n");
			if (wait_for_status_ready(npu_dev,
				REG_NPU_FW_CTRL_STATUS,
				FW_CTRL_STATUS_SHUTDOWN_DONE_VAL)) {
				pr_err("wait for fw shutdown timedout\n");
				ret = -ETIMEDOUT;
			}
		}
	}

	npu_disable_post_pil_clocks(npu_dev);
	npu_disable_sys_cache(npu_dev);
	subsystem_put_local(host_ctx->subsystem_handle);
	host_ctx->fw_state = FW_DISABLED;

	/*
	 * if fw is still alive, notify dsp before power off
	 * otherwise delay 500 ms to make sure dsp has finished
	 * its own ssr handling.
	 */
	if (fw_alive)
		npu_notify_dsp(npu_dev, false);
	else
		msleep(500);

	npu_disable_core_power(npu_dev);

	if (ssr) {
		/* mark all existing network to error state */
		for (i = 0; i < MAX_LOADED_NETWORK; i++) {
			network = &host_ctx->networks[i];
			if (network->is_valid) {
				npu_end_execution(host_ctx, network);
				network->fw_error = true;
			}
		}
	}

	pr_debug("firmware deinit complete\n");
	npu_notify_aop(npu_dev, false);
}

void fw_deinit(struct npu_device *npu_dev, bool ssr, bool fw_alive)
{
	mutex_lock(&npu_dev->host_ctx.lock);
	fw_deinit_locked(npu_dev, ssr, fw_alive);
	mutex_unlock(&npu_dev->host_ctx.lock);
}

int npu_host_init(struct npu_device *npu_dev)
{
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;

	memset(host_ctx, 0, sizeof(*host_ctx));
	init_completion(&host_ctx->loopback_done);
	INIT_LIST_HEAD(&host_ctx->properties);
	mutex_init(&host_ctx->lock);
	mutex_init(&host_ctx->dcvs_lock);
	atomic_set(&host_ctx->ipc_trans_id, 1);
	host_ctx->npu_dev = npu_dev;

	host_ctx->ipc_msg_buf = kzalloc(NPU_IPC_APPS_RSP_BYTES, GFP_KERNEL);
	if (!host_ctx->ipc_msg_buf) {
		mutex_destroy(&host_ctx->dcvs_lock);
		mutex_destroy(&host_ctx->lock);
		return -ENOMEM;
	}

	host_ctx->wq = npu_create_wq(host_ctx, "npu_wq");
	if (!host_ctx->wq) {
		kfree(host_ctx->ipc_msg_buf);
		host_ctx->ipc_msg_buf = NULL;
		mutex_destroy(&host_ctx->dcvs_lock);
		mutex_destroy(&host_ctx->lock);
		return -ENOMEM;
	}

	return 0;
}

void npu_host_deinit(struct npu_device *npu_dev)
{
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;

	npu_destroy_wq(host_ctx);
	kfree(host_ctx->ipc_msg_buf);
	host_ctx->ipc_msg_buf = NULL;
	mutex_destroy(&host_ctx->dcvs_lock);
	mutex_destroy(&host_ctx->lock);
}

/* -------------------------------------------------------------------------
 * Function Definitions - Interrupt Handler
 * -------------------------------------------------------------------------
 */
irqreturn_t npu_intr_hdler(int irq, void *ptr)
{
	/* Check the interrupt we received */
	/* Currently this is the IPC interrupt */
	struct npu_device *npu_dev = (struct npu_device *)ptr;
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;

	INTERRUPT_ACK(npu_dev, irq);

	/* Check that the event thread currently is running */
	if (host_ctx->wq)
		queue_work(host_ctx->wq, &host_ctx->irq_work);

	return IRQ_HANDLED;
}

/* -------------------------------------------------------------------------
 * Function Definitions - Control
 * -------------------------------------------------------------------------
 */
static int host_error_hdlr_locked(struct npu_device *npu_dev, bool force)
{
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;
	struct npu_network *network = NULL;
	struct npu_kevent *kevt;
	int i;

	lockdep_assert_held(&host_ctx->lock);
	if (!force && !READ_ONCE(host_ctx->fw_error))
		return 0;
	/* An unmap or another worker may already have handled the fault. */
	if (host_ctx->fw_state == FW_DISABLED)
		return 1;

	if (READ_ONCE(host_ctx->wdg_irq_sts))
		pr_info("watchdog irq triggered\n");

	fw_deinit_locked(npu_dev, true, force);
	host_ctx->wdg_irq_sts = 0;
	host_ctx->err_irq_sts = 0;

	/* flush all pending npu cmds */
	for (i = 0; i < MAX_LOADED_NETWORK; i++) {
		network = &host_ctx->networks[i];
		if (!network->is_valid || !network->fw_error ||
		    network->generation != host_ctx->generation)
			continue;
		if (network->cmd_pending) {
			network->cmd_pending = false;
			complete(&network->cmd_done);
			if (!network->cmd_async)
				continue;
		} else if (!network->is_active) {
			continue;
		}

		/* Other clients also lose their idle models on this reset. */
		kevt = network->ssr_event;
		network->ssr_event = NULL;
		kevt->evt.type = MSM_NPU_EVENT_TYPE_SSR;
		kevt->evt.u.ssr.network_hdl = network->network_hdl;
		npu_queue_event(network->client, kevt);
	}
	complete_all(&host_ctx->loopback_done);

	return 1;
}

void npu_host_shutdown(struct npu_device *npu_dev)
{
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;

	/* Stop new boots and wake ioctl/sysfs waiters before draining them. */
	mutex_lock(&host_ctx->lock);
	host_ctx->stopping = true;
	if (host_ctx->fw_state == FW_ENABLED)
		host_error_hdlr_locked(npu_dev, !READ_ONCE(host_ctx->fw_error));
	host_ctx->fw_ref_cnt = 0;
	mutex_unlock(&host_ctx->lock);
}

static int host_error_hdlr(struct npu_device *npu_dev, bool force)
{
	int ret;

	mutex_lock(&npu_dev->host_ctx.lock);
	ret = host_error_hdlr_locked(npu_dev, force);
	mutex_unlock(&npu_dev->host_ctx.lock);
	return ret;
}

static void host_irq_wq(struct work_struct *work)
{
	struct npu_host_ctx *host_ctx;
	struct npu_device *npu_dev;

	host_ctx = container_of(work, struct npu_host_ctx, irq_work);
	npu_dev = container_of(host_ctx, struct npu_device, host_ctx);

	if (host_error_hdlr(npu_dev, false))
		return;

	host_session_log_hdlr(npu_dev);
	mutex_lock(&host_ctx->lock);
	host_session_msg_hdlr_locked(host_ctx);
	mutex_unlock(&host_ctx->lock);
}

static void fw_deinit_wq(struct work_struct *work)
{
	struct npu_host_ctx *host_ctx;
	struct npu_device *npu_dev;

	pr_debug("%s: deinit fw\n", __func__);
	host_ctx = container_of(work, struct npu_host_ctx, fw_deinit_work.work);
	npu_dev = container_of(host_ctx, struct npu_device, host_ctx);

	if (atomic_read(&host_ctx->fw_deinit_work_cnt) == 0)
		return;

	do {
		fw_deinit(npu_dev, false, true);
	} while (!atomic_dec_and_test(&host_ctx->fw_deinit_work_cnt));
}

static void npu_destroy_wq(struct npu_host_ctx *host_ctx)
{
	cancel_delayed_work_sync(&host_ctx->exec_timeout);
	flush_delayed_work(&host_ctx->fw_deinit_work);
	destroy_workqueue(host_ctx->wq);
}

static struct workqueue_struct *npu_create_wq(struct npu_host_ctx *host_ctx,
	const char *name)
{
	struct workqueue_struct *wq =
		alloc_workqueue(name, WQ_HIGHPRI | WQ_UNBOUND, 0);

	INIT_WORK(&host_ctx->irq_work, host_irq_wq);
	INIT_DELAYED_WORK(&host_ctx->exec_timeout, npu_expire_execution);
	INIT_DELAYED_WORK(&host_ctx->fw_deinit_work, fw_deinit_wq);

	return wq;
}

static void turn_off_fw_logging(struct npu_device *npu_dev)
{
	struct ipc_cmd_log_state_pkt log_packet;
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;
	int ret = 0;

	log_packet.header.cmd_type = NPU_IPC_CMD_CONFIG_LOG;
	log_packet.header.size = sizeof(struct ipc_cmd_log_state_pkt);
	log_packet.header.trans_id =
		atomic_add_return(1, &host_ctx->ipc_trans_id);
	log_packet.header.flags = 0xF;
	log_packet.log_state.module_msk = 0;
	log_packet.log_state.level_msk = 0;
	ret = npu_send_misc_cmd(npu_dev, IPC_QUEUE_CMD_HIGH_PRIORITY,
		&log_packet);

	pr_debug("NPU_IPC_CMD_CONFIG_LOG sent status: %d\n", ret);

	if (ret)
		pr_err("npu_host_ipc_send_cmd failed\n");
}

static int wait_for_status_ready(struct npu_device *npu_dev,
	uint32_t status_reg, uint32_t status_bits)
{
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;
	u32 max_wait_ms = (host_ctx->fw_dbg_mode & FW_DBG_MODE_INC_TIMEOUT) ?
		NW_DEBUG_TIMEOUT_MS : NPU_FW_TIMEOUT_MS;
	ktime_t deadline = ktime_add_ms(ktime_get(), max_wait_ms);
	bool first = true;
	uint32_t ctrl_sts;

	/* FW init/deinit run in sleepable context under host_ctx->lock. */
	for (;;) {
		ctrl_sts = REGR(npu_dev, status_reg);
		if ((ctrl_sts & status_bits) == status_bits) {
			pr_debug("status %x[reg %x] ready received\n",
				status_bits, status_reg);
			return 0;
		}

		if (!ktime_before(ktime_get(), deadline))
			break;

		/* Keep the first retry fast, then yield the CPU. */
		if (first) {
			udelay(NPU_FW_POLL_US);
			first = false;
		} else {
			usleep_range(NPU_FW_POLL_US, 2 * NPU_FW_POLL_US);
		}
	}
	pr_err("timeout wait for status %x[%x] in reg %x\n",
		status_bits, ctrl_sts, status_reg);
	return -ETIMEDOUT;
}

static int npu_notify_dsp(struct npu_device *npu_dev, bool pwr_up)
{
	uint32_t ack_val, notify_val;
	int ret = 0;

	if (pwr_up) {
		notify_val = HOST_DSP_CTRL_STATUS_PWR_UP_VAL;
		ack_val = HOST_DSP_CTRL_STATUS_PWR_UP_ACK_VAL;
	} else {
		notify_val = HOST_DSP_CTRL_STATUS_PWR_DWN_VAL;
		ack_val = HOST_DSP_CTRL_STATUS_PWR_DWN_ACK_VAL;
	}

	REGW(npu_dev, REG_HOST_DSP_CTRL_STATUS,
		notify_val);
	/* Read back to flush register for dsp to read */
	REGR(npu_dev, REG_HOST_DSP_CTRL_STATUS);

	INTERRUPT_RAISE_DSP(npu_dev);

	ret = wait_for_status_ready(npu_dev, REG_HOST_DSP_CTRL_STATUS, ack_val);
	if (ret)
		pr_warn("No response from dsp\n");

	return ret;
}

#define MAX_LEN 128

static int npu_notify_aop(struct npu_device *npu_dev, bool on)
{
	char buf[MAX_LEN];
	struct qmp_pkt pkt;
	int buf_size, rc = 0;

	if (!npu_dev->mbox_aop.chan) {
		pr_warn("aop mailbox channel is not available\n");
		return 0;
	}

	buf_size = scnprintf(buf, MAX_LEN, "{class: bcm, res: npu_on, val: %d}",
		on ? 1 : 0);
	if (buf_size < 0) {
		pr_err("prepare qmp notify buf failed\n");
		return -EINVAL;
	}

	pr_debug("send msg %s to aop\n", buf);
	memset(&pkt, 0, sizeof(pkt));
	pkt.size = (buf_size + 3) & ~0x3;
	pkt.data = buf;

	rc = mbox_send_message(npu_dev->mbox_aop.chan, &pkt);
	if (rc < 0)
		pr_err("qmp message send failed, ret=%d\n", rc);

	return rc;
}

/* -------------------------------------------------------------------------
 * Function Definitions - Network Management
 * -------------------------------------------------------------------------
 */
static int network_put(struct npu_network *network)
{
	if (!network)
		return 0;

	return atomic_dec_return(&network->ref_cnt);
}

static int network_get(struct npu_network *network)
{
	if (!network)
		return 0;

	return atomic_inc_return(&network->ref_cnt);
}

static struct npu_network *alloc_network(struct npu_host_ctx *ctx,
	struct npu_client *client)
{
	int32_t i;
	struct npu_network *network = ctx->networks;

	WARN_ON(!mutex_is_locked(&ctx->lock));

	for (i = 0; i < MAX_LOADED_NETWORK; i++) {
		if (network->id == 0)
			break;

		network++;
	}

	if (i == MAX_LOADED_NETWORK) {
		pr_err("No free network\n");
		return NULL;
	}

	memset(network, 0, sizeof(struct npu_network));
	network->id = i + 1;
	init_completion(&network->cmd_done);
	network->is_valid = true;
	network->client = client;
	network->stats_buf = kzalloc(NPU_MAX_STATS_BUF_SIZE,
		GFP_KERNEL);
	/* Even an idle model needs a notification if firmware resets. */
	network->ssr_event = kzalloc(sizeof(*network->ssr_event), GFP_KERNEL);
	if (!network->stats_buf || !network->ssr_event) {
		kfree(network->ssr_event);
		kfree(network->stats_buf);
		memset(network, 0, sizeof(struct npu_network));
		return NULL;
	}

	ctx->network_num++;
	pr_debug("%s:Active network num %d\n", __func__, ctx->network_num);

	return network;
}

static struct npu_network *get_network_by_hdl(struct npu_host_ctx *ctx,
	struct npu_client *client, uint32_t hdl)
{
	int32_t i;
	struct npu_network *network = ctx->networks;

	WARN_ON(!mutex_is_locked(&ctx->lock));

	for (i = 0; i < MAX_LOADED_NETWORK; i++) {
		if (network->network_hdl == hdl)
			break;

		network++;
	}

	if ((i == MAX_LOADED_NETWORK) || !network->is_valid) {
		pr_err("network hdl invalid %d\n", hdl);
		return NULL;
	}

	if (client && (client != network->client)) {
		pr_err("network %lld doesn't belong to this client\n",
			network->id);
		return NULL;
	}

	network_get(network);
	return network;
}

static struct npu_network *get_network_by_id(struct npu_host_ctx *ctx,
	struct npu_client *client, int64_t id)
{
	struct npu_network *network = NULL;

	WARN_ON(!mutex_is_locked(&ctx->lock));

	if (id < 1 || id > MAX_LOADED_NETWORK ||
		!ctx->networks[id - 1].is_valid) {
		pr_err("Invalid network id %d\n", (int32_t)id);
		return NULL;
	}

	network = &ctx->networks[id - 1];
	if (client && (client != network->client)) {
		pr_err("network %lld doesn't belong to this client\n", id);
		return NULL;
	}

	network_get(network);
	return network;
}

static void free_network(struct npu_host_ctx *ctx, struct npu_client *client,
	int64_t id)
{
	struct npu_network *network = NULL;

	WARN_ON(!mutex_is_locked(&ctx->lock));

	network = get_network_by_id(ctx, client, id);
	if (network) {
		network_put(network);
		if (atomic_read(&network->ref_cnt) == 0) {
			kfree(network->exec_event);
			kfree(network->ssr_event);
			kfree(network->stats_buf);
			memset(network, 0, sizeof(struct npu_network));
			ctx->network_num--;
			pr_debug("%s:Active network num %d\n", __func__,
				ctx->network_num);
		} else {
			pr_warn("network %lld:%d is in use\n", network->id,
				atomic_read(&network->ref_cnt));
		}
	}
}

/* -------------------------------------------------------------------------
 * Function Definitions - IPC
 * -------------------------------------------------------------------------
 */
/* The client owns the reserved event once it is queued. */
static void npu_queue_event(struct npu_client *client, struct npu_kevent *evt)
{
	mutex_lock(&client->list_lock);
	list_add_tail(&evt->list, &client->evt_list);
	mutex_unlock(&client->list_lock);
	wake_up_interruptible(&client->wait);
}

static void npu_property_reply(struct npu_host_ctx *host_ctx,
			       const struct ipc_msg_prop_pkt *reply)
{
	struct npu_property_request *req;
	struct msm_npu_property *prop;
	uint32_t count;

	lockdep_assert_held(&host_ctx->lock);
	if (reply->header.size < sizeof(reply->header) ||
	    READ_ONCE(host_ctx->fw_error))
		return;

	list_for_each_entry(req, &host_ctx->properties, node) {
		if (req->trans_id != reply->header.trans_id ||
		    req->response != reply->header.msg_type)
			continue;

		prop = req->property;
		req->status = reply->header.status;
		if (req->status)
			goto done;

		/* Some acknowledgements carry only the transaction header. */
		if (reply->header.size != sizeof(reply->header) &&
		    (reply->header.size < sizeof(*reply) ||
		     reply->prop_id != prop->prop_id ||
		     reply->network_hdl != prop->network_hdl)) {
			req->status = -EPROTO;
			goto done;
		}

		if (req->response == NPU_IPC_MSG_GET_PROPERTY_DONE) {
			if (reply->header.size == sizeof(reply->header)) {
				prop->num_of_params = 0;
				goto done;
			}
			count = reply->num_params;
			if (count > PROP_PARAM_MAX_SIZE ||
			    count * sizeof(uint32_t) >
			    reply->header.size - sizeof(*reply)) {
				req->status = -EPROTO;
				goto done;
			}
			count = min(prop->num_of_params, count);
			memcpy(prop->prop_param, reply->prop_param,
			       count * sizeof(uint32_t));
			prop->num_of_params = count;
		} else if (prop->num_of_params && !prop->network_hdl &&
			   prop->prop_id == MSM_NPU_PROP_ID_DCVS_MODE) {
			WRITE_ONCE(host_ctx->npu_dev->pwrctrl.dcvs_mode,
				   prop->prop_param[0]);
		}
done:
		list_del_init(&req->node);
		complete(req->done);
		return;
	}
}

/* A single receive buffer is reused across the entire response batch. */
static bool npu_valid_response(const struct ipc_msg_header_pkt *hdr)
{
	const struct ipc_msg_general_notify_pkt *notify = (const void *)hdr;

	if (hdr->size < sizeof(*hdr) || hdr->size > NPU_IPC_APPS_RSP_BYTES)
		return false;

	switch (hdr->msg_type) {
	case NPU_IPC_MSG_EXECUTE_DONE:
		return hdr->size >= sizeof(struct ipc_msg_execute_pkt);
	case NPU_IPC_MSG_EXECUTE_V2_DONE:
		return hdr->size >= sizeof(struct ipc_msg_execute_pkt_v2);
	case NPU_IPC_MSG_LOAD_DONE:
		return hdr->size >= sizeof(struct ipc_msg_load_pkt);
	case NPU_IPC_MSG_UNLOAD_DONE:
		return hdr->size >= sizeof(struct ipc_msg_unload_pkt);
	case NPU_IPC_MSG_LOOPBACK_DONE:
		return hdr->size >= sizeof(struct ipc_msg_loopback_pkt);
	case NPU_IPC_MSG_GENERAL_NOTIFY:
		if (hdr->size < sizeof(*notify))
			return false;
		if (notify->num_params >
		    (hdr->size - sizeof(*notify)) / sizeof(uint32_t))
			return false;
		return notify->notify_id != NPU_NOTIFY_DCVS_MODE ||
		       notify->num_params > 0;
	default:
		/* Property errors are delivered to the matching caller. */
		return true;
	}
}

static bool npu_claim_response(struct npu_network *network,
			       const struct ipc_msg_header_pkt *hdr)
{
	if (!network->cmd_pending || network->fw_error ||
	    network->response != hdr->msg_type ||
	    network->trans_id != hdr->trans_id)
		return false;

	/* A synchronous waiter still owns its completion and result. */
	network->response = 0;
	npu_end_execution(&network->client->npu_dev->host_ctx, network);
	if (network->cmd_async) {
		network->cmd_pending = false;
		complete(&network->cmd_done);
	}
	return true;
}

static void app_msg_proc(struct npu_host_ctx *host_ctx, uint32_t *msg)
{
	uint32_t msg_id;
	struct npu_network *network = NULL;
	struct npu_kevent *kevt;
	struct npu_device *npu_dev = host_ctx->npu_dev;

	msg_id = msg[1];
	switch (msg_id) {
	case NPU_IPC_MSG_EXECUTE_DONE:
	{
		struct ipc_msg_execute_pkt *exe_rsp_pkt =
			(struct ipc_msg_execute_pkt *)msg;

		pr_debug("NPU_IPC_MSG_EXECUTE_DONE status: %d\n",
			exe_rsp_pkt->header.status);
		pr_debug("trans_id : %d\n", exe_rsp_pkt->header.trans_id);
		pr_debug("e2e_IPC_time: %d (in tick count)\n",
			exe_rsp_pkt->stats.e2e_ipc_tick_count);
		pr_debug("aco_load_time: %d (in tick count)\n",
			exe_rsp_pkt->stats.aco_load_tick_count);
		pr_debug("aco_execute_time: %d (in tick count)\n",
			exe_rsp_pkt->stats.aco_execution_tick_count);
		pr_debug("total_num_layers: %d\n",
			exe_rsp_pkt->stats.exe_stats.total_num_layers);

		network = get_network_by_hdl(host_ctx, NULL,
			exe_rsp_pkt->network_hdl);
		if (!network) {
			pr_err("can't find network %x\n",
				exe_rsp_pkt->network_hdl);
			break;
		}

		if (!npu_claim_response(network, &exe_rsp_pkt->header)) {
			network_put(network);
			break;
		}

		network->cmd_ret_status = exe_rsp_pkt->header.status;

		if (!network->cmd_async) {
			complete(&network->cmd_done);
		} else {
			pr_debug("async cmd, queue event\n");
			kevt = network->exec_event;
			network->exec_event = NULL;
			kevt->evt.type = MSM_NPU_EVENT_TYPE_EXEC_DONE;
			kevt->evt.u.exec_done.network_hdl =
				exe_rsp_pkt->network_hdl;
			kevt->evt.u.exec_done.exec_result =
				exe_rsp_pkt->header.status;
			npu_queue_event(network->client, kevt);
		}
		network_put(network);

		break;
	}
	case NPU_IPC_MSG_EXECUTE_V2_DONE:
	{
		struct ipc_msg_execute_pkt_v2 *exe_rsp_pkt =
			(struct ipc_msg_execute_pkt_v2 *)msg;
		uint32_t stats_size = 0;

		pr_debug("NPU_IPC_MSG_EXECUTE_V2_DONE status: %d\n",
			exe_rsp_pkt->header.status);
		pr_debug("trans_id : %d\n", exe_rsp_pkt->header.trans_id);

		network = get_network_by_hdl(host_ctx, NULL,
			exe_rsp_pkt->network_hdl);
		if (!network) {
			pr_err("can't find network %x\n",
				exe_rsp_pkt->network_hdl);
			break;
		}

		if (!npu_claim_response(network, &exe_rsp_pkt->header)) {
			network_put(network);
			break;
		}

		pr_debug("network id : %llu\n", network->id);
		stats_size = exe_rsp_pkt->header.size - sizeof(*exe_rsp_pkt);
		pr_debug("stats_size %d:%d\n", exe_rsp_pkt->header.size,
			stats_size);
		stats_size = stats_size < network->stats_buf_size ?
			stats_size : network->stats_buf_size;
		if (stats_size)
			memcpy(network->stats_buf, exe_rsp_pkt->stats_data,
				stats_size);

		network->stats_buf_size = stats_size;
		network->cmd_ret_status = exe_rsp_pkt->header.status;
		if (network->cmd_async) {
			void *stats_copy = NULL;

			pr_debug("async cmd, queue event\n");
			kevt = network->exec_event;
			network->exec_event = NULL;
			kevt->evt.type = MSM_NPU_EVENT_TYPE_EXEC_V2_DONE;
			kevt->evt.u.exec_v2_done.network_hdl =
				exe_rsp_pkt->network_hdl;
			kevt->evt.u.exec_v2_done.exec_result =
				exe_rsp_pkt->header.status;
			/* Optional stats must never suppress completion. */
			if (stats_size)
				stats_copy = kmemdup(network->stats_buf,
						     stats_size, GFP_KERNEL);
			kevt->evt.u.exec_v2_done.stats_buf_size =
				stats_copy ? stats_size : 0;
			kevt->reserved[0] = (uintptr_t)stats_copy;
			kevt->reserved[1] = (uintptr_t)network->stats_buf_u;
			npu_queue_event(network->client, kevt);
		} else {
			complete(&network->cmd_done);
		}
		network_put(network);
		break;
	}
	case NPU_IPC_MSG_LOAD_DONE:
	{
		uint32_t network_id = 0;
		struct ipc_msg_load_pkt *load_rsp_pkt =
			(struct ipc_msg_load_pkt *)msg;

		pr_debug("NPU_IPC_MSG_LOAD_DONE status: %d, trans_id: %d\n",
			load_rsp_pkt->header.status,
			load_rsp_pkt->header.trans_id);

		/*
		 * The upper 8 bits in flags is the current active
		 * network count in fw
		 */
		pr_debug("Current active network count in FW is %d\n",
			load_rsp_pkt->header.flags >> 24);

		/*
		 * the upper 16 bits in returned network_hdl is
		 * the network ID
		 */
		pr_debug("network_hdl: %x\n", load_rsp_pkt->network_hdl);
		network_id = load_rsp_pkt->network_hdl >> 16;
		network = get_network_by_id(host_ctx, NULL, network_id);
		if (!network) {
			pr_err("can't find network %d\n", network_id);
			break;
		}

		if (!npu_claim_response(network, &load_rsp_pkt->header)) {
			network_put(network);
			break;
		}

		network->network_hdl = load_rsp_pkt->network_hdl;
		network->cmd_ret_status = load_rsp_pkt->header.status;

		complete(&network->cmd_done);
		network_put(network);
		break;
	}
	case NPU_IPC_MSG_UNLOAD_DONE:
	{
		struct ipc_msg_unload_pkt *unload_rsp_pkt =
			(struct ipc_msg_unload_pkt *)msg;

		pr_debug("NPU_IPC_MSG_UNLOAD_DONE status: %d, trans_id: %d\n",
			unload_rsp_pkt->header.status,
			unload_rsp_pkt->header.trans_id);

		/*
		 * The upper 8 bits in flags is the current active
		 * network count in fw
		 */
		pr_debug("Current active network count in FW is %d\n",
			unload_rsp_pkt->header.flags >> 24);

		network = get_network_by_hdl(host_ctx, NULL,
			unload_rsp_pkt->network_hdl);
		if (!network) {
			pr_err("can't find network %x\n",
				unload_rsp_pkt->network_hdl);
			break;
		}

		if (!npu_claim_response(network, &unload_rsp_pkt->header)) {
			network_put(network);
			break;
		}

		network->cmd_ret_status = unload_rsp_pkt->header.status;

		complete(&network->cmd_done);
		network_put(network);
		break;
	}
	case NPU_IPC_MSG_LOOPBACK_DONE:
	{
		struct ipc_msg_loopback_pkt *lb_rsp_pkt =
			(struct ipc_msg_loopback_pkt *)msg;

		pr_debug("NPU_IPC_MSG_LOOPBACK_DONE loopbackParams: 0x%x\n",
			lb_rsp_pkt->loopbackParams);
		complete_all(&host_ctx->loopback_done);
		break;
	}
	case NPU_IPC_MSG_SET_PROPERTY_DONE:
	case NPU_IPC_MSG_GET_PROPERTY_DONE:
		npu_property_reply(host_ctx, (struct ipc_msg_prop_pkt *)msg);
		break;
	case NPU_IPC_MSG_GENERAL_NOTIFY:
	{
		struct ipc_msg_general_notify_pkt *notify_msg_pkt =
			(struct ipc_msg_general_notify_pkt *)msg;

		pr_debug("NPU_IPC_MSG_GENERAL_NOTIFY %d:0x%x\n",
			 notify_msg_pkt->network_hdl,
			 notify_msg_pkt->notify_id);

		switch (notify_msg_pkt->notify_id) {
		case NPU_NOTIFY_DCVS_MODE:
			pr_debug("NPU_IPC_MSG_GENERAL_NOTIFY DCVS_MODE %d\n",
				notify_msg_pkt->notify_param[0]);
			update_dcvs_activity(npu_dev,
				notify_msg_pkt->notify_param[0]);
			break;
		default:
			pr_err("Nothing to do\n");
			break;
		}
		break;
	}
	default:
		pr_err("Not supported apps response received %d\n",
			msg_id);
		break;
	}
}

static void host_session_msg_hdlr_locked(struct npu_host_ctx *host_ctx)
{
	struct npu_device *npu_dev = host_ctx->npu_dev;
	u32 *msg = host_ctx->ipc_msg_buf;
	int ret;

	lockdep_assert_held(&host_ctx->lock);
	if (host_ctx->fw_state == FW_DISABLED)
		return;

	for (;;) {
		ret = npu_host_ipc_read_msg(npu_dev, IPC_QUEUE_APPS_RSP, msg,
					    NPU_IPC_APPS_RSP_BYTES);
		if (ret)
			break;
		if (READ_ONCE(host_ctx->fw_error) ||
		    !npu_valid_response((struct ipc_msg_header_pkt *)msg)) {
			ret = -EPROTO;
			break;
		}
		pr_debug("received from msg queue\n");
		app_msg_proc(host_ctx, msg);
	}

	if (ret == -EPROTO) {
		pr_err_ratelimited("invalid firmware response queue\n");
		host_error_hdlr_locked(npu_dev, !READ_ONCE(host_ctx->fw_error));
	}
}

static void log_msg_proc(struct npu_device *npu_dev, uint32_t *msg)
{
	uint32_t msg_id;
	uint32_t *log_msg;
	uint32_t size;

	if (!npu_hw_log_enabled(npu_dev) ||
	    msg[LOG_MSG_TOTAL_SIZE_INDEX] < LOG_MSG_HEADER_SIZE)
		return;
	msg_id = msg[LOG_MSG_MSG_ID_INDEX];
	size = msg[LOG_MSG_TOTAL_SIZE_INDEX] - LOG_MSG_HEADER_SIZE;

	switch (msg_id) {
	case NPU_IPC_MSG_EVENT_NOTIFY:
		/* Process the message */
		log_msg = &(msg[LOG_MSG_START_MSG_INDEX]);
		npu_process_log_message(npu_dev, log_msg, size);
		break;
	default:
		pr_err("unsupported log response received %d\n", msg_id);
		break;
	}
}

static void host_session_log_hdlr(struct npu_device *npu_dev)
{
	uint32_t *msg;
	int ret;
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;

	msg = host_ctx->ipc_msg_buf;

	mutex_lock(&host_ctx->lock);
	if (host_ctx->fw_state == FW_DISABLED) {
		pr_warn("handle npu session msg when FW is disabled\n");
		goto skip_read_msg;
	}

	for (;;) {
		ret = npu_host_ipc_read_msg(npu_dev, IPC_QUEUE_LOG, msg,
					    sizeof(*msg) * NPU_IPC_BUF_LENGTH);
		if (ret)
			break;
		pr_debug("received from log queue\n");
		log_msg_proc(npu_dev, msg);
	}

	if (ret == -EPROTO)
		pr_err_ratelimited("invalid firmware log queue\n");

skip_read_msg:
	mutex_unlock(&host_ctx->lock);
}

/* -------------------------------------------------------------------------
 * Function Definitions - Functionality
 * -------------------------------------------------------------------------
 */
int32_t npu_host_get_info(struct npu_device *npu_dev,
			struct msm_npu_get_info_ioctl *get_info_ioctl)
{
	get_info_ioctl->firmware_version = FIRMWARE_VERSION;
	get_info_ioctl->flags = npu_dev->pwrctrl.num_pwrlevels;
	return 0;
}

int32_t npu_host_map_buf(struct npu_client *client,
			 struct msm_npu_map_buf_ioctl *req, void __user *argp)
{
	struct npu_host_ctx *ctx = &client->npu_dev->host_ctx;
	struct npu_ion_buf *mapped;
	int ret;

	mutex_lock(&ctx->lock);
	ret = npu_mem_map(client, req->buf_ion_hdl, req->size, &mapped);
	mutex_unlock(&ctx->lock);
	if (ret)
		return ret;

	/* Leave the new mapping private while user memory can fault. */
	req->npu_phys_addr = mapped->iova;
	ret = copy_to_user(argp, req, sizeof(*req)) ? -EFAULT : 0;
	mutex_lock(&ctx->lock);
	if (ret)
		npu_mem_abort_map(client, req->buf_ion_hdl);
	else
		mapped->published = true;
	mutex_unlock(&ctx->lock);

	return ret;
}

int32_t npu_host_unmap_buf(struct npu_client *client,
			   struct msm_npu_unmap_buf_ioctl *req)
{
	struct npu_device *npu_dev = client->npu_dev;
	struct npu_host_ctx *ctx = &npu_dev->host_ctx;
	int i, ret = -EBUSY;

	mutex_lock(&ctx->lock);
	if (ctx->fw_state == FW_ENABLED && READ_ONCE(ctx->fw_error))
		host_error_hdlr_locked(npu_dev, false);

	/* Firmware may still access the model during LOAD or execution. */
	for (i = 0; i < MAX_LOADED_NETWORK; i++) {
		struct npu_network *net = &ctx->networks[i];

		if (net->is_valid && !net->fw_error && net->client == client &&
		    net->phy_add == req->npu_phys_addr &&
		    (net->cmd_pending || net->draining))
			goto out;
	}
	ret = npu_mem_unmap(client, req->buf_ion_hdl, req->npu_phys_addr);
out:
	mutex_unlock(&ctx->lock);
	return ret;
}

/*
 * The timer belongs to the host, never to a slot that can be recycled.
 * Evaluate only live transactions in the current generation under the
 * receiver lock. A late timer cannot expire a replacement transaction.
 */
static void npu_check_deadlines(struct npu_host_ctx *ctx, bool expire)
{
	unsigned long now = jiffies, next = 0;
	bool pending = false;
	int i;

	lockdep_assert_held(&ctx->lock);
	if (ctx->stopping || ctx->fw_state != FW_ENABLED)
		return;
	for (i = 0; i < MAX_LOADED_NETWORK; i++) {
		struct npu_network *net = &ctx->networks[i];

		if (!net->is_valid || !net->executing || !net->cmd_async ||
		    !net->cmd_pending || net->fw_error || !net->response ||
		    net->generation != ctx->generation)
			continue;
		if (!pending || time_before(net->deadline, next)) {
			next = net->deadline;
			pending = true;
		}
	}
	if (!pending) {
		cancel_delayed_work(&ctx->exec_timeout);
		return;
	}

	if (expire && time_after_eq(now, next)) {
		pr_err_ratelimited("asynchronous NPU execution timed out\n");
		host_error_hdlr_locked(ctx->npu_dev, !READ_ONCE(ctx->fw_error));
		return;
	}
	mod_delayed_work(ctx->wq, &ctx->exec_timeout,
			 time_after(next, now) ? next - now : 0);
}

static void npu_expire_execution(struct work_struct *work)
{
	struct npu_host_ctx *ctx = container_of(to_delayed_work(work),
						struct npu_host_ctx,
						exec_timeout);

	/* Collect any replies already queued before processing a timeout. */
	mutex_lock(&ctx->lock);
	host_session_msg_hdlr_locked(ctx);
	npu_check_deadlines(ctx, true);
	mutex_unlock(&ctx->lock);
}

static int npu_send_network_cmd(struct npu_device *npu_dev,
	struct npu_network *network, void *cmd_ptr, bool async)
{
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;
	int ret = 0;

	if (network->fw_error || READ_ONCE(host_ctx->fw_error) ||
		(host_ctx->fw_state == FW_DISABLED)) {
		pr_err("fw is in error state or disabled, can't send network cmd\n");
		ret = -EIO;
	} else if (network->cmd_pending || network->draining) {
		pr_err("Another cmd is pending\n");
		ret = -EBUSY;
	} else {
		pr_debug("Send cmd %d network id %lld\n",
			((struct ipc_cmd_header_pkt *)cmd_ptr)->cmd_type,
			network->id);
		switch (((struct ipc_cmd_header_pkt *)cmd_ptr)->cmd_type) {
		case NPU_IPC_CMD_LOAD:
		case NPU_IPC_CMD_LOAD_V2:
			network->response = NPU_IPC_MSG_LOAD_DONE;
			break;
		case NPU_IPC_CMD_UNLOAD:
			network->response = NPU_IPC_MSG_UNLOAD_DONE;
			break;
		case NPU_IPC_CMD_EXECUTE:
			network->response = NPU_IPC_MSG_EXECUTE_DONE;
			break;
		case NPU_IPC_CMD_EXECUTE_V2:
			network->response = NPU_IPC_MSG_EXECUTE_V2_DONE;
			break;
		default:
			return -EINVAL;
		}
		/* Reserve the completion before firmware can accept the job. */
		if (async && !network->exec_event) {
			network->exec_event =
				kzalloc(sizeof(*network->exec_event),
					GFP_KERNEL);
			if (!network->exec_event) {
				network->response = 0;
				return -ENOMEM;
			}
		}
		if (network->response == NPU_IPC_MSG_EXECUTE_DONE ||
		    network->response == NPU_IPC_MSG_EXECUTE_V2_DONE) {
			ret = npu_begin_execution(host_ctx, network);
			if (ret) {
				network->response = 0;
				return ret;
			}
		}
		reinit_completion(&network->cmd_done);
		network->cmd_async = async;
		network->cmd_ret_status = 0;
		network->cmd_pending = true;
		network->trans_id =
			((struct ipc_cmd_header_pkt *)cmd_ptr)->trans_id;
		ret = npu_host_ipc_send_cmd(npu_dev,
			IPC_QUEUE_APPS_EXEC, cmd_ptr);
		if (ret) {
			network->cmd_pending = false;
			network->response = 0;
			npu_end_execution(host_ctx, network);
		} else {
			network->deadline = jiffies + npu_cmd_timeout(host_ctx);
			network->generation = host_ctx->generation;
			if (async)
				npu_check_deadlines(host_ctx, false);
		}
	}

	return ret;
}

static int npu_send_misc_cmd(struct npu_device *npu_dev, uint32_t q_idx,
	void *cmd_ptr)
{
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;
	int ret = 0;

	mutex_lock(&host_ctx->lock);
	if (READ_ONCE(host_ctx->fw_error) ||
	    host_ctx->fw_state == FW_DISABLED) {
		pr_err("fw is in error state or disabled, can't send misc cmd\n");
		ret = -EIO;
	} else {
		pr_debug("Send cmd %d\n",
			((struct ipc_cmd_header_pkt *)cmd_ptr)->cmd_type);
		ret = npu_host_ipc_send_cmd(npu_dev, q_idx, cmd_ptr);
	}
	mutex_unlock(&host_ctx->lock);

	return ret;
}

static void host_copy_patch_data(struct npu_patch_tuple *param, uint32_t value,
		struct msm_npu_layer *layer_info)
{
	param->value = value;
	param->chunk_id = layer_info->patch_info.chunk_id;
	param->loc_offset = layer_info->patch_info.loc_offset;
	param->instruction_size_in_bytes =
		layer_info->patch_info.instruction_size_in_bytes;
	param->shift_value_in_bits =
		layer_info->patch_info.shift_value_in_bits;
	param->variable_size_in_bits =
		layer_info->patch_info.variable_size_in_bits;

	pr_debug("copy_patch_data: %x %d %x %x %x %x\n",
		param->value,
		param->chunk_id,
		param->loc_offset,
		param->instruction_size_in_bytes,
		param->shift_value_in_bits,
		param->variable_size_in_bits);
}

static void host_copy_patch_data_v2(struct npu_patch_tuple_v2 *param,
	struct msm_npu_patch_info_v2 *patch_info)
{
	param->value = patch_info->value;
	param->chunk_id = patch_info->chunk_id;
	param->loc_offset = patch_info->loc_offset;
	param->instruction_size_in_bytes =
		patch_info->instruction_size_in_bytes;
	param->shift_value_in_bits = patch_info->shift_value_in_bits;
	param->variable_size_in_bits = patch_info->variable_size_in_bits;
	pr_debug("copy_patch_data_v2: %x %d %x %x %x %x\n",
		param->value,
		param->chunk_id,
		param->loc_offset,
		param->instruction_size_in_bytes,
		param->shift_value_in_bits,
		param->variable_size_in_bits);
}

static uint32_t find_networks_perf_mode(struct npu_host_ctx *host_ctx)
{
	/* Failed handles may outlive a firmware restart. */
	struct npu_network *network;
	u32 max_perf_mode = 1;
	int i;

	for (i = 0; i < MAX_LOADED_NETWORK; i++) {
		network = &host_ctx->networks[i];
		if (network->id && !network->fw_error)
			max_perf_mode = max(max_perf_mode,
					    network->cur_perf_mode);
	}
	pr_debug("max perf mode for networks: %d\n", max_perf_mode);

	return max_perf_mode;
}

static int set_perf_mode(struct npu_device *npu_dev)
{
	int ret = 0;
	uint32_t networks_perf_mode;
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;

	networks_perf_mode = find_networks_perf_mode(host_ctx);

	if (npu_dev->pwrctrl.perf_mode_override)
		networks_perf_mode = npu_dev->pwrctrl.perf_mode_override;

	if (npu_dev->pwrctrl.cur_dcvs_activity != NPU_DCVS_ACTIVITY_MAX_PERF)
		networks_perf_mode = min_t(uint32_t, networks_perf_mode,
			npu_dev->pwrctrl.cur_dcvs_activity);

	/* The power level table takes a one-based index. */
	ret = npu_set_uc_power_level(npu_dev, max(networks_perf_mode, 1U));
	if (ret)
		pr_err("network load failed due to power level set\n");

	return ret;
}

static int update_dcvs_activity(struct npu_device *npu_dev, uint32_t activity)
{
	npu_dev->pwrctrl.cur_dcvs_activity = activity;
	pr_debug("update dcvs activity to %d\n", activity);

	return set_perf_mode(npu_dev);
}

static int npu_request_property(struct npu_device *npu_dev,
				struct msm_npu_property *property, bool get,
				u32 generation)
{
	DECLARE_COMPLETION_ONSTACK(done);
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;
	struct npu_property_request req;
	struct ipc_cmd_prop_pkt *pkt;
	uint32_t count, size;
	int ret;

	count = min_t(uint32_t, property->num_of_params, PROP_PARAM_MAX_SIZE);
	size = sizeof(*pkt) + count * sizeof(uint32_t);
	pkt = kzalloc(size, GFP_KERNEL);
	if (!pkt)
		return -ENOMEM;

	pkt->header.cmd_type = get ? NPU_IPC_CMD_GET_PROPERTY :
				     NPU_IPC_CMD_SET_PROPERTY;
	pkt->header.size = size;
	pkt->prop_id = property->prop_id;
	pkt->num_params = count;
	pkt->network_hdl = property->network_hdl;
	memcpy(pkt->prop_param, property->prop_param, count * sizeof(uint32_t));

	req.done = &done;
	req.property = property;
	req.response = get ? NPU_IPC_MSG_GET_PROPERTY_DONE :
			     NPU_IPC_MSG_SET_PROPERTY_DONE;
	req.status = -EIO;

	/* Publish the request in the same firmware generation as the send. */
	mutex_lock(&host_ctx->lock);
	if (host_ctx->fw_state != FW_ENABLED || READ_ONCE(host_ctx->fw_error) ||
	    host_ctx->generation != generation) {
		ret = -EIO;
		goto unlock;
	}
	req.trans_id = atomic_add_return(1, &host_ctx->ipc_trans_id);
	pkt->header.trans_id = req.trans_id;
	ret = npu_host_ipc_send_cmd(npu_dev, IPC_QUEUE_APPS_EXEC, pkt);
	if (ret)
		goto unlock;
	list_add_tail(&req.node, &host_ctx->properties);
	mutex_unlock(&host_ctx->lock);

	ret = wait_for_completion_interruptible_timeout(&done,
		(host_ctx->fw_dbg_mode & FW_DBG_MODE_INC_TIMEOUT) ?
		NW_DEBUG_TIMEOUT : NW_CMD_TIMEOUT);

	/* Synchronize even a timeout or signal with the last stack access. */
	mutex_lock(&host_ctx->lock);
	if (list_empty(&req.node))
		ret = req.status;
	else {
		list_del(&req.node);
		if (!ret)
			ret = -ETIMEDOUT;
	}
unlock:
	mutex_unlock(&host_ctx->lock);
	kfree(pkt);
	return ret;
}

int32_t npu_host_set_fw_property(struct npu_device *npu_dev,
	struct msm_npu_property *property)
{
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;
	u32 generation = READ_ONCE(host_ctx->generation);
	int ret;

	if (property->prop_id != MSM_NPU_PROP_ID_DCVS_MODE ||
	    !property->num_of_params)
		return -EINVAL;

	property->prop_param[0] = min_t(uint32_t, property->prop_param[0],
					 npu_dev->pwrctrl.num_pwrlevels - 1);
	if (property->network_hdl)
		return npu_request_property(npu_dev, property, false,
						    generation);

	/*
	 * Only global writes share the sysfs cache. Never hold the host lock
	 * across a wait for the previous writer's ACK.
	 */
	if (mutex_lock_interruptible(&host_ctx->dcvs_lock))
		return -ERESTARTSYS;
	ret = npu_request_property(npu_dev, property, false, generation);
	mutex_unlock(&host_ctx->dcvs_lock);
	return ret;
}

int32_t npu_host_get_fw_property(struct npu_device *npu_dev,
	struct msm_npu_property *property)
{
	return npu_request_property(npu_dev, property, true,
				    READ_ONCE(npu_dev->host_ctx.generation));
}

/*
 * LOAD and UNLOAD change firmware ownership. Once submitted, settle the
 * command even if a signal arrives. A reply can win the race between the
 * deadline and reacquiring the lock. Only reset an unresolved generation.
 */
static int npu_wait_model_locked(struct npu_device *npu_dev,
				 struct npu_network *network)
{
	struct npu_host_ctx *ctx = &npu_dev->host_ctx;
	unsigned long timeout = npu_cmd_timeout(ctx);

	lockdep_assert_held(&ctx->lock);
	mutex_unlock(&ctx->lock);
	wait_for_completion_timeout(&network->cmd_done, timeout);
	mutex_lock(&ctx->lock);

	if (network->fw_error)
		return -EIO;
	if (network->response) {
		pr_err_ratelimited("model transaction timed out\n");
		host_error_hdlr_locked(npu_dev, !READ_ONCE(ctx->fw_error));
		return -ETIMEDOUT;
	}

	network->cmd_pending = false;
	return network->cmd_ret_status;
}

static void npu_drop_failed_load(struct npu_client *client,
				 struct npu_network *network, bool voted)
{
	struct npu_device *npu_dev = client->npu_dev;
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;
	bool restore;

	lockdep_assert_held(&host_ctx->lock);
	restore = voted && !network->fw_error &&
		  host_ctx->fw_state == FW_ENABLED &&
		  !READ_ONCE(host_ctx->fw_error);
	network_put(network);
	free_network(host_ctx, client, network->id);

	/* Restore surviving demand without masking the original load error. */
	if (restore && set_perf_mode(npu_dev))
		pr_err("cannot restore power after failed load\n");
}

int32_t npu_host_load_network(struct npu_client *client,
			struct msm_npu_load_network_ioctl *load_ioctl)
{
	int ret = 0;
	struct npu_device *npu_dev = client->npu_dev;
	struct npu_pwrctrl *pwr = &npu_dev->pwrctrl;
	struct npu_network *network;
	bool voted = false;
	struct ipc_cmd_load_pkt load_packet;
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;

	if (load_ioctl->perf_mode > pwr->num_pwrlevels)
		return -EINVAL;

	ret = fw_init(npu_dev);
	if (ret)
		return ret;

	mutex_lock(&host_ctx->lock);
	network = alloc_network(host_ctx, client);
	if (!network) {
		ret = -ENOMEM;
		goto err_deinit_fw;
	}

	network_get(network);
	network->buf_hdl = load_ioctl->buf_ion_hdl;
	network->size = load_ioctl->buf_size;
	network->phy_add = load_ioctl->buf_phys_addr;
	network->first_block_size = load_ioctl->first_block_size;
	network->priority = load_ioctl->priority;
	network->cur_perf_mode = network->init_perf_mode =
		(load_ioctl->perf_mode == PERF_MODE_DEFAULT) ?
			pwr->num_pwrlevels : load_ioctl->perf_mode;

	/* verify mapped physical address */
	if (!npu_mem_verify_addr(client, network->phy_add)) {
		ret = -EINVAL;
		goto error_free_network;
	}

	load_packet.header.cmd_type = NPU_IPC_CMD_LOAD;
	load_packet.header.size = sizeof(struct ipc_cmd_load_pkt);
	load_packet.header.trans_id =
		atomic_add_return(1, &host_ctx->ipc_trans_id);
	load_packet.header.flags = 0;

	/* ACO Buffer. Use the npu mapped aco address */
	load_packet.buf_pkt.address = (uint64_t)network->phy_add;
	load_packet.buf_pkt.buf_size = network->first_block_size;
	load_packet.buf_pkt.network_id = network->id;

	voted = true;
	ret = set_perf_mode(npu_dev);
	if (ret)
		goto error_free_network;

	/* NPU_IPC_CMD_LOAD will go onto IPC_QUEUE_APPS_EXEC */
	ret = npu_send_network_cmd(npu_dev, network, &load_packet, false);
	if (ret) {
		pr_err("NPU_IPC_CMD_LOAD sent failed: %d\n", ret);
		goto error_free_network;
	}

	ret = npu_wait_model_locked(npu_dev, network);
	if (ret)
		goto error_free_network;

	load_ioctl->network_hdl = network->network_hdl;
	network->is_active = true;
	network_put(network);

	mutex_unlock(&host_ctx->lock);

	return ret;

error_free_network:
	npu_drop_failed_load(client, network, voted);
err_deinit_fw:
	mutex_unlock(&host_ctx->lock);
	fw_deinit(npu_dev, false, true);
	return ret;
}

int32_t npu_host_load_network_v2(struct npu_client *client,
			struct msm_npu_load_network_ioctl_v2 *load_ioctl,
			struct msm_npu_patch_info_v2 *patch_info)
{
	int ret = 0, i;
	struct npu_device *npu_dev = client->npu_dev;
	struct npu_pwrctrl *pwr = &npu_dev->pwrctrl;
	struct npu_network *network;
	bool voted = false;
	struct ipc_cmd_load_pkt_v2 *load_packet = NULL;
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;
	uint32_t num_patch_params, pkt_size;

	if (load_ioctl->perf_mode > pwr->num_pwrlevels)
		return -EINVAL;

	ret = fw_init(npu_dev);
	if (ret)
		return ret;

	mutex_lock(&host_ctx->lock);
	network = alloc_network(host_ctx, client);
	if (!network) {
		ret = -ENOMEM;
		goto err_deinit_fw;
	}

	network_get(network);
	num_patch_params = load_ioctl->patch_info_num;
	pkt_size = sizeof(*load_packet) +
		num_patch_params * sizeof(struct npu_patch_tuple_v2);
	load_packet = kzalloc(pkt_size, GFP_KERNEL);

	if (!load_packet) {
		ret = -ENOMEM;
		goto error_free_network;
	}

	for (i = 0; i < num_patch_params; i++)
		host_copy_patch_data_v2(&load_packet->patch_params[i],
			&patch_info[i]);

	network->buf_hdl = load_ioctl->buf_ion_hdl;
	network->size = load_ioctl->buf_size;
	network->phy_add = load_ioctl->buf_phys_addr;
	network->first_block_size = load_ioctl->first_block_size;
	network->priority = load_ioctl->priority;
	network->cur_perf_mode = network->init_perf_mode =
		(load_ioctl->perf_mode == PERF_MODE_DEFAULT) ?
		pwr->num_pwrlevels : load_ioctl->perf_mode;
	network->num_layers = load_ioctl->num_layers;

	/* verify mapped physical address */
	if (!npu_mem_verify_addr(client, network->phy_add)) {
		pr_err("Invalid network address %llx\n", network->phy_add);
		ret = -EINVAL;
		goto error_free_network;
	}

	load_packet->header.cmd_type = NPU_IPC_CMD_LOAD_V2;
	load_packet->header.size = pkt_size;
	load_packet->header.trans_id =
		atomic_add_return(1, &host_ctx->ipc_trans_id);
	load_packet->header.flags = 0;

	/* ACO Buffer. Use the npu mapped aco address */
	load_packet->buf_pkt.address = (uint32_t)network->phy_add;
	load_packet->buf_pkt.buf_size = network->first_block_size;
	load_packet->buf_pkt.network_id = network->id;
	load_packet->buf_pkt.num_layers = network->num_layers;
	load_packet->num_patch_params = num_patch_params;

	voted = true;
	ret = set_perf_mode(npu_dev);
	if (ret)
		goto error_free_network;

	/* NPU_IPC_CMD_LOAD_V2 will go onto IPC_QUEUE_APPS_EXEC */
	ret = npu_send_network_cmd(npu_dev, network, load_packet, false);
	if (ret) {
		pr_debug("NPU_IPC_CMD_LOAD_V2 sent failed: %d\n", ret);
		goto error_free_network;
	}

	ret = npu_wait_model_locked(npu_dev, network);
	if (ret)
		goto error_free_network;

	load_ioctl->network_hdl = network->network_hdl;
	network->is_active = true;
	kfree(load_packet);
	network_put(network);

	mutex_unlock(&host_ctx->lock);

	return ret;

error_free_network:
	kfree(load_packet);
	npu_drop_failed_load(client, network, voted);
err_deinit_fw:
	mutex_unlock(&host_ctx->lock);
	fw_deinit(npu_dev, false, true);
	return ret;
}

/* An explicit unload can be retried. Last close must quiesce the DMA. */
static int npu_drain_execution(struct npu_host_ctx *ctx,
			       struct npu_network *network, bool closing)
{
	unsigned long now = jiffies;
	unsigned long timeout = msecs_to_jiffies(500);
	bool expired;

	lockdep_assert_held(&ctx->lock);
	if (!network->cmd_pending)
		return 0;
	if (!network->cmd_async)
		return -EBUSY;

	/* Block replacement executions while this unload owns the pin. */
	if (closing || time_before(network->deadline, now + timeout))
		timeout = time_after(network->deadline, now) ?
			network->deadline - now : 0;
	network->draining = true;
	mutex_unlock(&ctx->lock);
	wait_for_completion_timeout(&network->cmd_done, timeout);
	mutex_lock(&ctx->lock);
	expired = closing || time_after_eq(jiffies, network->deadline);
	if (expired && network->cmd_pending) {
		/* A timely reply can still be queued behind the IRQ worker. */
		host_session_msg_hdlr_locked(ctx);
	}
	network->draining = false;

	if (!network->cmd_pending)
		return 0;
	return expired ? -ETIMEDOUT : -EBUSY;
}

static int npu_unload_model(struct npu_client *client, uint32_t handle,
			    bool closing)
{
	int ret = 0;
	struct npu_device *npu_dev = client->npu_dev;
	struct ipc_cmd_unload_pkt unload_packet;
	unsigned int attempts = 0;
	struct npu_network *network;
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;

	/* get the corresponding network for ipc trans id purpose */
	mutex_lock(&host_ctx->lock);
	network = get_network_by_hdl(host_ctx, client, handle);
	if (!network) {
		mutex_unlock(&host_ctx->lock);
		return -EINVAL;
	}

	if (!network->is_active) {
		pr_err("network is not active\n");
		network_put(network);
		mutex_unlock(&host_ctx->lock);
		return -EINVAL;
	}

	/* An existing waiter owns the result until it drops its pin. */
	if (atomic_read(&network->ref_cnt) != 1) {
		network_put(network);
		mutex_unlock(&host_ctx->lock);
		return -EBUSY;
	}

	ret = npu_drain_execution(host_ctx, network, closing);
	if (ret)
		goto failed;
	if (network->fw_error)
		goto free_network;

retry_unload:
	pr_debug("Unload network %lld\n", network->id);
	/* prepare IPC packet for UNLOAD */
	unload_packet.header.cmd_type = NPU_IPC_CMD_UNLOAD;
	unload_packet.header.size = sizeof(struct ipc_cmd_unload_pkt);
	unload_packet.header.trans_id =
		atomic_add_return(1, &host_ctx->ipc_trans_id);
	unload_packet.header.flags = 0;
	unload_packet.network_hdl = (uint32_t)network->network_hdl;

	ret = npu_send_network_cmd(npu_dev, network, &unload_packet, false);
	if (!ret)
		ret = npu_wait_model_locked(npu_dev, network);
	if (!ret || network->fw_error)
		goto free_network;

	/* Avoid resetting unrelated models on a transient close failure. */
	if (closing && !READ_ONCE(host_ctx->fw_error) && ++attempts < 3) {
		network->draining = true;
		mutex_unlock(&host_ctx->lock);
		msleep(20);
		mutex_lock(&host_ctx->lock);
		network->draining = false;
		if (network->fw_error)
			goto free_network;
		goto retry_unload;
	}

failed:
	/* Preserve the handle and power vote after refusal or failed send. */
	if (!closing && !(ret == -ETIMEDOUT && network->executing)) {
		network_put(network);
		mutex_unlock(&host_ctx->lock);
		return ret;
	}
	if (!network->fw_error)
		host_error_hdlr_locked(npu_dev, !READ_ONCE(host_ctx->fw_error));

free_network:
	/* Either firmware acknowledged the unload or the session ended. */
	network_put(network);
	free_network(host_ctx, client, network->id);

	/* recalculate uc_power_level after unload network */
	if (npu_dev->pwrctrl.cur_dcvs_activity)
		set_perf_mode(npu_dev);

	mutex_unlock(&host_ctx->lock);
	if (host_ctx->fw_unload_delay_ms) {
		flush_delayed_work(&host_ctx->fw_deinit_work);
		atomic_inc(&host_ctx->fw_deinit_work_cnt);
		queue_delayed_work(host_ctx->wq, &host_ctx->fw_deinit_work,
			msecs_to_jiffies(host_ctx->fw_unload_delay_ms));
	} else {
		fw_deinit(npu_dev, false, true);
	}
	return ret;
}

int32_t npu_host_unload_network(struct npu_client *client,
				struct msm_npu_unload_network_ioctl *unload)
{
	return npu_unload_model(client, unload->network_hdl, false);
}

void npu_host_discard_network(struct npu_client *client, uint32_t handle)
{
	/* No caller can retry an unload for a handle never copied out. */
	npu_unload_model(client, handle, true);
}

/*
 * A signal or deadline can race an accepted reply. The pinned synchronous
 * request still owns the result until this waiter releases the host lock.
 */
static int npu_wait_exec_locked(struct npu_host_ctx *ctx,
				struct npu_network *network)
{
	unsigned long timeout = npu_cmd_timeout(ctx);
	long left;

	lockdep_assert_held(&ctx->lock);
	mutex_unlock(&ctx->lock);
	left = wait_for_completion_interruptible_timeout(&network->cmd_done,
							 timeout);
	mutex_lock(&ctx->lock);
	network->cmd_pending = false;

	if (network->fw_error)
		return -EIO;
	if (!network->response)
		return network->cmd_ret_status;
	return left < 0 ? -EINTR : -ETIMEDOUT;
}

static void npu_exec_done_locked(struct npu_device *npu_dev,
				 struct npu_network *network, int ret)
{
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;

	lockdep_assert_held(&host_ctx->lock);
	/*
	 * Close the failed execution before an unmap can take the lock.
	 * A previous SSR marks the pinned network, so its late timeout
	 * must never access registers or shut down a replacement firmware.
	 */
	if ((ret == -ETIMEDOUT || ret == -EINTR) &&
	    network->executing && !network->fw_error &&
	    host_ctx->fw_state == FW_ENABLED) {
		if (ret == -ETIMEDOUT)
			npu_dump_debug_timeout_stats(npu_dev);
		host_error_hdlr_locked(npu_dev, !READ_ONCE(host_ctx->fw_error));
	}
	network_put(network);
}

int32_t npu_host_exec_network(struct npu_client *client,
			struct msm_npu_exec_network_ioctl *exec_ioctl)
{
	struct npu_device *npu_dev = client->npu_dev;
	struct ipc_cmd_execute_pkt exec_packet;
	/* npu mapped addr */
	u64 input_off = 0, output_off = 0;
	int32_t ret;
	struct npu_network *network;
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;
	bool async_ioctl = !!exec_ioctl->async;

	mutex_lock(&host_ctx->lock);
	network = get_network_by_hdl(host_ctx, client,
		exec_ioctl->network_hdl);

	if (!network) {
		mutex_unlock(&host_ctx->lock);
		return -EINVAL;
	}

	if (!network->is_active) {
		pr_err("network is not active\n");
		ret = -EINVAL;
		goto exec_done;
	}

	if (network->fw_error) {
		pr_err("fw is in error state\n");
		ret = -EIO;
		goto exec_done;
	}

	pr_debug("execute network %lld\n", network->id);
	memset(&exec_packet, 0, sizeof(exec_packet));
	if (exec_ioctl->patching_required) {
		if ((exec_ioctl->input_layer_num != 1) ||
			(exec_ioctl->output_layer_num != 1)) {
			pr_err("Invalid input/output layer num\n");
			ret = -EINVAL;
			goto exec_done;
		}

		input_off = exec_ioctl->input_layers[0].buf_phys_addr;
		output_off = exec_ioctl->output_layers[0].buf_phys_addr;
		/* verify mapped physical address */
		if (!npu_mem_verify_addr(client, input_off) ||
			!npu_mem_verify_addr(client, output_off)) {
			pr_err("Invalid patch buf address\n");
			ret = -EINVAL;
			goto exec_done;
		}

		exec_packet.patch_params.num_params = 2;
		host_copy_patch_data(&exec_packet.patch_params.param[0],
			(uint32_t)input_off, &exec_ioctl->input_layers[0]);
		host_copy_patch_data(&exec_packet.patch_params.param[1],
			(uint32_t)output_off, &exec_ioctl->output_layers[0]);
	} else {
		exec_packet.patch_params.num_params = 0;
	}

	exec_packet.header.cmd_type = NPU_IPC_CMD_EXECUTE;
	exec_packet.header.size = sizeof(struct ipc_cmd_execute_pkt);
	exec_packet.header.trans_id =
		atomic_add_return(1, &host_ctx->ipc_trans_id);
	exec_packet.header.flags = 0xF;
	exec_packet.network_hdl = network->network_hdl;

	/* Send it on the high priority queue */
	ret = npu_send_network_cmd(npu_dev, network, &exec_packet, async_ioctl);

	if (ret) {
		pr_err("NPU_IPC_CMD_EXECUTE sent failed: %d\n", ret);
		goto exec_done;
	}

	if (exec_ioctl->patching_required) {
		npu_pin_patch(network, input_off);
		npu_pin_patch(network, output_off);
	}
	if (!async_ioctl)
		ret = npu_wait_exec_locked(host_ctx, network);

exec_done:
	npu_exec_done_locked(npu_dev, network, ret);
	mutex_unlock(&host_ctx->lock);

	return ret;
}

int32_t npu_host_exec_network_v2(struct npu_client *client,
	struct msm_npu_exec_network_ioctl_v2 *exec_ioctl,
	struct msm_npu_patch_buf_info *patch_buf_info)
{
	struct npu_device *npu_dev = client->npu_dev;
	struct ipc_cmd_execute_pkt_v2 *exec_packet;
	int32_t ret;
	struct npu_network *network;
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;
	uint32_t num_patch_params, pkt_size;
	bool async_ioctl = !!exec_ioctl->async;
	int i;

	mutex_lock(&host_ctx->lock);
	network = get_network_by_hdl(host_ctx, client,
		exec_ioctl->network_hdl);

	if (!network) {
		mutex_unlock(&host_ctx->lock);
		return -EINVAL;
	}

	if (!network->is_active) {
		pr_err("network is not active\n");
		ret = -EINVAL;
		goto exec_v2_done;
	}

	if (network->fw_error) {
		pr_err("fw is in error state\n");
		ret = -EIO;
		goto exec_v2_done;
	}

	pr_debug("execute_v2 network %lld\n", network->id);
	num_patch_params = exec_ioctl->patch_buf_info_num;
	pkt_size = num_patch_params * sizeof(struct npu_patch_params_v2) +
		sizeof(*exec_packet);
	exec_packet = kzalloc(pkt_size, GFP_KERNEL);

	if (!exec_packet) {
		ret = -ENOMEM;
		goto exec_v2_done;
	}

	for (i = 0; i < num_patch_params; i++) {
		exec_packet->patch_params[i].id = patch_buf_info[i].buf_id;
		pr_debug("%d: patch_id: %x\n", i,
			exec_packet->patch_params[i].id);
		exec_packet->patch_params[i].value =
			patch_buf_info[i].buf_phys_addr;
		pr_debug("%d: patch value: %x\n", i,
			exec_packet->patch_params[i].value);

		/* verify mapped physical address */
		if (!npu_mem_verify_addr(client,
			patch_buf_info[i].buf_phys_addr)) {
			pr_err("Invalid patch value\n");
			ret = -EINVAL;
			goto free_exec_packet;
		}
	}

	exec_packet->header.cmd_type = NPU_IPC_CMD_EXECUTE_V2;
	exec_packet->header.size = pkt_size;
	exec_packet->header.trans_id =
		atomic_add_return(1, &host_ctx->ipc_trans_id);
	exec_packet->header.flags = host_ctx->exec_flags_override > 0 ?
		host_ctx->exec_flags_override : exec_ioctl->flags;
	exec_packet->network_hdl = network->network_hdl;
	exec_packet->num_patch_params = num_patch_params;

	pr_debug("Execute_v2 flags %x stats_buf_size %d\n",
		exec_packet->header.flags, exec_ioctl->stats_buf_size);

	/* Send it on the high priority queue */
	ret = npu_send_network_cmd(npu_dev, network, exec_packet, async_ioctl);

	if (ret) {
		pr_err("NPU_IPC_CMD_EXECUTE_V2 sent failed: %d\n", ret);
		goto free_exec_packet;
	}

	/* IPC replies take the same lock. Publish only an accepted request. */
	network->stats_buf_u = (void __user *)exec_ioctl->stats_buf_addr;
	network->stats_buf_size = exec_ioctl->stats_buf_size;

	for (i = 0; i < num_patch_params; i++)
		npu_pin_patch(network, patch_buf_info[i].buf_phys_addr);
	if (async_ioctl)
		goto free_exec_packet;

	ret = npu_wait_exec_locked(host_ctx, network);
	if (!ret) {
		exec_ioctl->stats_buf_size = network->stats_buf_size;
		if (copy_to_user(
			(void __user *)exec_ioctl->stats_buf_addr,
			network->stats_buf,
			exec_ioctl->stats_buf_size)) {
			pr_err("copy stats to user failed\n");
			exec_ioctl->stats_buf_size = 0;
			ret = -EFAULT;
		}
	} else {
		pr_err("execution failed %d\n", ret);
	}

free_exec_packet:
	kfree(exec_packet);
exec_v2_done:
	npu_exec_done_locked(npu_dev, network, ret);
	mutex_unlock(&host_ctx->lock);

	return ret;
}

int32_t npu_host_loopback_test(struct npu_device *npu_dev)
{
	struct ipc_cmd_loopback_pkt loopback_packet;
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;
	int32_t ret;

	ret = fw_init(npu_dev);
	if (ret)
		return ret;

	loopback_packet.header.cmd_type = NPU_IPC_CMD_LOOPBACK;
	loopback_packet.header.size = sizeof(struct ipc_cmd_loopback_pkt);
	loopback_packet.header.trans_id =
		atomic_add_return(1, &host_ctx->ipc_trans_id);
	loopback_packet.header.flags = 0;
	loopback_packet.loopbackParams = 15;

	reinit_completion(&host_ctx->loopback_done);
	ret = npu_send_misc_cmd(npu_dev, IPC_QUEUE_APPS_EXEC, &loopback_packet);

	if (ret) {
		pr_err("NPU_IPC_CMD_LOOPBACK sent failed: %d\n", ret);
		goto loopback_exit;
	}

	ret = wait_for_completion_interruptible_timeout(
		&host_ctx->loopback_done,
		(host_ctx->fw_dbg_mode & FW_DBG_MODE_INC_TIMEOUT) ?
		NW_DEBUG_TIMEOUT : NW_CMD_TIMEOUT);

	if (!ret) {
		pr_err_ratelimited("npu: NPU_IPC_CMD_LOOPBACK time out\n");
		ret = -ETIMEDOUT;
	} else if (ret < 0) {
		pr_err("Wait for loopback done interrupted by signal\n");
	}

loopback_exit:
	fw_deinit(npu_dev, false, true);

	return ret;
}

void npu_host_cleanup_networks(struct npu_client *client)
{
	int i;
	struct npu_device *npu_dev = client->npu_dev;
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;
	struct msm_npu_unmap_buf_ioctl unmap_req;
	struct npu_network *network;
	struct npu_ion_buf *ion_buf;

	for (i = 0; i < MAX_LOADED_NETWORK; i++) {
		uint32_t network_hdl = 0;
		bool need_unload = false;

		mutex_lock(&host_ctx->lock);
		network = &host_ctx->networks[i];
		if (network->is_valid && network->client == client) {
			network_hdl = network->network_hdl;
			need_unload = true;
		}
		mutex_unlock(&host_ctx->lock);

		if (need_unload) {
			pr_warn("network %d is not unloaded before close\n",
				network_hdl);
			npu_unload_model(client, network_hdl, true);
		}
	}

	/* unmap all remaining buffers */
	while (!list_empty(&client->mapped_buffer_list)) {
		ion_buf = list_first_entry(&client->mapped_buffer_list,
			struct npu_ion_buf, list);
		pr_warn("unmap buffer %x:%llx\n", ion_buf->fd, ion_buf->iova);
		unmap_req.buf_ion_hdl = ion_buf->fd;
		unmap_req.npu_phys_addr = ion_buf->iova;
		npu_host_unmap_buf(client, &unmap_req);
	}
}

/*
 * set network or global perf_mode
 * if network_hdl is 0, set global perf_mode_override
 * otherwise set network perf_mode: if perf_mode is 0,
 * change network perf_mode to initial perf_mode from
 * load_network
 */
int32_t npu_host_set_perf_mode(struct npu_client *client, uint32_t network_hdl,
	uint32_t perf_mode)
{
	int ret = 0;
	struct npu_device *npu_dev = client->npu_dev;
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;
	struct npu_network *network = NULL;
	u32 *target, old;

	if (perf_mode > npu_dev->pwrctrl.num_pwrlevels)
		return -EINVAL;
	mutex_lock(&host_ctx->lock);

	if (network_hdl == 0) {
		target = &npu_dev->pwrctrl.perf_mode_override;
	} else {
		network = get_network_by_hdl(host_ctx, client, network_hdl);
		if (!network) {
			ret = -EINVAL;
			goto out;
		}
		if (network->fw_error) {
			ret = -EIO;
			goto out;
		}
		target = &network->cur_perf_mode;
		if (!perf_mode)
			perf_mode = network->init_perf_mode;
	}

	old = *target;
	*target = perf_mode;
	ret = set_perf_mode(npu_dev);
	if (ret) {
		*target = old;
		if (set_perf_mode(npu_dev))
			pr_err("failed to restore prior performance mode\n");
	}
out:
	if (network)
		network_put(network);
	mutex_unlock(&host_ctx->lock);

	return ret;
}

/*
 * get the currently set network or global perf_mode
 * if network_hdl is 0, get global perf_mode_override
 * otherwise get network perf_mode
 */
int npu_host_get_perf_mode(struct npu_client *client, u32 network_hdl,
			   u32 *mode)
{
	struct npu_device *npu_dev = client->npu_dev;
	struct npu_host_ctx *host_ctx = &npu_dev->host_ctx;
	struct npu_network *network;
	int ret = 0;

	mutex_lock(&host_ctx->lock);
	if (!network_hdl) {
		*mode = npu_dev->pwrctrl.perf_mode_override;
	} else {
		network = get_network_by_hdl(host_ctx, client, network_hdl);
		if (!network) {
			ret = -EINVAL;
		} else {
			if (network->fw_error)
				ret = -EIO;
			else
				*mode = network->cur_perf_mode;
			network_put(network);
		}
	}
	mutex_unlock(&host_ctx->lock);

	return ret;
}
