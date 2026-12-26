/*
 * CDSP Request Manager
 *
 * Copyright (c) 2018-2019, The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

/* This module uses rpmsg to communicate with CDSP and receive requests
 * for CPU L3 frequency and QoS along with Cx Limit management and
 * thermal cooling handling.
 */

#define pr_fmt(fmt) "cdsprm: " fmt

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/completion.h>
#include <linux/string.h>
#include <linux/err.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/kthread.h>
#include <linux/workqueue.h>
#include <linux/pm_qos.h>
#include <linux/delay.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/rpmsg.h>
#include <linux/thermal.h>
#include <linux/debugfs.h>
#include <asm/arch_timer.h>
#include <linux/soc/qcom/cdsprm.h>
#include <linux/soc/qcom/cdsprm_cxlimit.h>

#define SYSMON_CDSP_FEATURE_L3_RX		1
#define SYSMON_CDSP_FEATURE_RM_RX		2
#define SYSMON_CDSP_FEATURE_COMPUTE_PRIO_TX	3
#define SYSMON_CDSP_FEATURE_NPU_LIMIT_TX	4
#define SYSMON_CDSP_FEATURE_NPU_LIMIT_RX	5
#define SYSMON_CDSP_FEATURE_NPU_ACTIVITY_TX	6
#define SYSMON_CDSP_FEATURE_NPU_ACTIVITY_RX	7
#define SYSMON_CDSP_FEATURE_NPU_CORNER_TX	8
#define SYSMON_CDSP_FEATURE_NPU_CORNER_RX	9
#define SYSMON_CDSP_FEATURE_THERMAL_LIMIT_TX	10
#define SYSMON_CDSP_FEATURE_CAMERA_ACTIVITY_TX	11
#define SYSMON_CDSP_FEATURE_VERSION_RX		12

#define SYSMON_CDSP_QOS_FLAG_IGNORE	0
#define SYSMON_CDSP_QOS_FLAG_ENABLE	1
#define SYSMON_CDSP_QOS_FLAG_DISABLE	2
#define QOS_LATENCY_DISABLE_VALUE	-1
#define SYS_CLK_TICKS_PER_MS		19200
#define CDSPRM_NPU_REPLY_MS 1000
#define CDSPRM_MSG_QUEUE_DEPTH		50
#define CDSP_THERMAL_MAX_STATE		10
#define HVX_THERMAL_MAX_STATE		10

struct sysmon_l3_msg {
	unsigned int l3_clock_khz;
};

struct sysmon_rm_msg {
	unsigned int b_qos_flag;
	unsigned int timetick_low;
	unsigned int timetick_high;
};

struct sysmon_npu_limit_msg {
	unsigned int corner;
};

struct sysmon_npu_limit_ack {
	unsigned int corner;
};

struct sysmon_compute_prio_msg {
	unsigned int priority_idx;
};

struct sysmon_npu_activity_msg {
	unsigned int b_enabled;
};

struct sysmon_npu_corner_msg {
	unsigned int corner;
};

struct sysmon_thermal_msg {
	unsigned short hvx_level;
	unsigned short cdsp_level;
};

struct sysmon_camera_msg {
	unsigned int b_enabled;
};

struct sysmon_version_msg {
	unsigned int id;
};

struct sysmon_msg {
	unsigned int feature_id;
	union {
		struct sysmon_l3_msg l3_struct;
		struct sysmon_rm_msg rm_struct;
		struct sysmon_npu_limit_msg npu_limit;
		struct sysmon_npu_activity_msg npu_activity;
		struct sysmon_npu_corner_msg npu_corner;
		struct sysmon_version_msg version;
	} fs;
	unsigned int size;
};

struct sysmon_msg_tx {
	unsigned int feature_id;
	union {
		struct sysmon_npu_limit_ack npu_limit_ack;
		struct sysmon_compute_prio_msg compute_prio;
		struct sysmon_npu_activity_msg npu_activity;
		struct sysmon_thermal_msg thermal;
		struct sysmon_npu_corner_msg npu_corner;
		struct sysmon_camera_msg camera;
	} fs;
	unsigned int size;
};

enum delay_state {
	CDSP_DELAY_THREAD_NOT_STARTED = 0,
	CDSP_DELAY_THREAD_STARTED = 1,
	CDSP_DELAY_THREAD_BEFORE_SLEEP = 2,
	CDSP_DELAY_THREAD_AFTER_SLEEP = 3,
	CDSP_DELAY_THREAD_EXITING = 4,
};

struct cdsprm_request {
	u32 rpmsg_generation;
	struct list_head node;
	struct sysmon_msg msg;
	bool busy;
};

struct cdsprm_reply {
	struct completion done;
	bool pending;
	unsigned int value;
};

struct cdsprm {
	unsigned int			cdsp_version;
	unsigned int			event;
	struct completion		msg_avail;
	struct cdsprm_request		msg_queue[CDSPRM_MSG_QUEUE_DEPTH];
	unsigned int			msg_queue_idx;
	struct task_struct		*cdsprm_wq_task;
	struct workqueue_struct		*delay_work_queue;
	struct work_struct		cdsprm_delay_work;
	struct mutex			rm_lock;
	spinlock_t			l3_lock;
	spinlock_t			list_lock;
	struct mutex			rpmsg_lock;
	u32				rpmsg_generation;
	struct rpmsg_device		*rpmsgdev;
	enum delay_state		dt_state;
	unsigned long long		timestamp;
	struct pm_qos_request		pm_qos_req;
	unsigned int			qos_latency_us;
	unsigned int			qos_max_ms;
	unsigned int			compute_prio_idx;
	struct mutex			npu_activity_lock;
	bool				b_cx_limit_en;
	unsigned int			b_npu_enabled;
	unsigned int			b_camera_enabled;
	/* Protect pending acknowledgements across transport callbacks. */
	spinlock_t			reply_lock;
	struct cdsprm_reply		activity_reply;
	struct cdsprm_reply		corner_reply;
	int				activity_error;
	bool				cx_negotiated;
	bool				activity_sent;
	bool				corner_sent;
	unsigned int			npu_enable_cnt;
	enum cdsprm_npu_corner		npu_corner;
	enum cdsprm_npu_corner		npu_corner_limit;
	u32				limit_generation;
	bool				replay_callback;
	enum cdsprm_npu_corner		requested_corner;
	bool				applying_grant;
	struct mutex			thermal_lock;
	struct sysmon_thermal_msg	thermal_request;
	bool				thermal_valid;
	unsigned int			thermal_cdsp_level;
	unsigned int			thermal_hvx_level;
	struct thermal_cooling_device	*cdsp_tcdev;
	struct thermal_cooling_device	*hvx_tcdev;
	bool				qos_request;
	bool				b_rpmsg_register;
	bool				b_qosinitdone;
	int				latency_request;
	struct dentry			*debugfs_dir;
	struct dentry			*debugfs_file;
	int (*set_l3_freq)(unsigned int freq_khz);
	int (*set_l3_freq_cached)(unsigned int freq_khz);
	int (*set_corner_limit)(enum cdsprm_npu_corner);
};

static struct cdsprm gcdsprm;
static DEFINE_MUTEX(npu_limit_lock);
static LIST_HEAD(cdsprm_list);
DECLARE_WAIT_QUEUE_HEAD(cdsprm_wq);

/**
 * cdsprm_register_cdspl3gov() - Register a method to set L3 clock
 *                               frequency
 * @arg: cdsprm_l3 structure with set L3 clock frequency method
 *
 * Note: To be called from cdspl3 governor only. Called when the governor is
 *       started.
 */
void cdsprm_register_cdspl3gov(struct cdsprm_l3 *arg)
{
	unsigned long flags;

	if (!arg)
		return;

	spin_lock_irqsave(&gcdsprm.l3_lock, flags);
	gcdsprm.set_l3_freq = arg->set_l3_freq;
	spin_unlock_irqrestore(&gcdsprm.l3_lock, flags);
}
EXPORT_SYMBOL(cdsprm_register_cdspl3gov);

int cdsprm_cxlimit_npu_limit_register(
	const struct cdsprm_npu_limit_cbs *npu_limit_cb)
{
	if (!npu_limit_cb || !npu_limit_cb->set_corner_limit)
		return -EINVAL;

	mutex_lock(&npu_limit_lock);
	gcdsprm.set_corner_limit = npu_limit_cb->set_corner_limit;
	mutex_unlock(&npu_limit_lock);

	return 0;
}
EXPORT_SYMBOL(cdsprm_cxlimit_npu_limit_register);

int cdsprm_cxlimit_npu_limit_deregister(void)
{
	int ret;

	mutex_lock(&npu_limit_lock);
	ret = gcdsprm.set_corner_limit ? 0 : -EINVAL;
	gcdsprm.set_corner_limit = NULL;
	mutex_unlock(&npu_limit_lock);
	return ret;
}
EXPORT_SYMBOL(cdsprm_cxlimit_npu_limit_deregister);

static int cdsprm_send_locked(struct sysmon_msg_tx *msg)
{
	lockdep_assert_held(&gcdsprm.rpmsg_lock);
	if (!gcdsprm.rpmsgdev || !READ_ONCE(gcdsprm.cdsp_version))
		return -ENOTCONN;

	msg->size = sizeof(*msg);
	return rpmsg_send(gcdsprm.rpmsgdev->ept, msg, sizeof(*msg));
}

static int cdsprm_priority_locked(void)
{
	struct sysmon_msg_tx msg = { };

	msg.feature_id = SYSMON_CDSP_FEATURE_COMPUTE_PRIO_TX;
	msg.fs.compute_prio.priority_idx = gcdsprm.compute_prio_idx;
	return cdsprm_send_locked(&msg);
}

int cdsprm_compute_core_set_priority(unsigned int priority_idx)
{
	int ret;

	mutex_lock(&gcdsprm.rpmsg_lock);
	gcdsprm.compute_prio_idx = priority_idx;
	ret = cdsprm_priority_locked();
	mutex_unlock(&gcdsprm.rpmsg_lock);

	return ret == -ENOTCONN ? 0 : ret;
}
EXPORT_SYMBOL(cdsprm_compute_core_set_priority);

static void cdsprm_complete_reply(struct rpmsg_device *dev,
				  struct cdsprm_reply *reply, u32 value)
{
	unsigned long flags;

	spin_lock_irqsave(&gcdsprm.reply_lock, flags);
	if (dev == gcdsprm.rpmsgdev && reply->pending) {
		reply->pending = false;
		reply->value = value;
		complete(&reply->done);
	}
	spin_unlock_irqrestore(&gcdsprm.reply_lock, flags);
}

/* npu_activity_lock serializes exchanges, including the wait for a reply. */
static int cdsprm_exchange_locked(struct sysmon_msg_tx *msg,
				  struct cdsprm_reply *reply)
{
	u32 generation = gcdsprm.rpmsg_generation;
	unsigned long flags, left;
	int ret;

	lockdep_assert_held(&gcdsprm.npu_activity_lock);
	lockdep_assert_held(&gcdsprm.rpmsg_lock);
	spin_lock_irqsave(&gcdsprm.reply_lock, flags);
	/* Untagged replies must drain before reusing this reply slot. */
	if (reply->pending) {
		spin_unlock_irqrestore(&gcdsprm.reply_lock, flags);
		return -EAGAIN;
	}
	reinit_completion(&reply->done);
	reply->pending = true;
	spin_unlock_irqrestore(&gcdsprm.reply_lock, flags);

	ret = cdsprm_send_locked(msg);
	if (ret) {
		spin_lock_irqsave(&gcdsprm.reply_lock, flags);
		reply->pending = false;
		spin_unlock_irqrestore(&gcdsprm.reply_lock, flags);
		return ret;
	}

	mutex_unlock(&gcdsprm.rpmsg_lock);
	left = wait_for_completion_timeout(&reply->done,
				msecs_to_jiffies(CDSPRM_NPU_REPLY_MS));
	mutex_lock(&gcdsprm.rpmsg_lock);
	if (generation != gcdsprm.rpmsg_generation)
		return -ENOTCONN;

	/* On timeout leave pending until the late reply or endpoint removal. */
	return left ? 0 : -ETIMEDOUT;
}

static int cdsprm_activity_locked(bool enable)
{
	struct sysmon_msg_tx msg = { };

	msg.feature_id = SYSMON_CDSP_FEATURE_NPU_ACTIVITY_TX;
	msg.fs.npu_activity.b_enabled = enable;
	if (enable)
		return cdsprm_exchange_locked(&msg, &gcdsprm.activity_reply);
	return cdsprm_send_locked(&msg);
}

int cdsprm_cxlimit_npu_activity_notify(unsigned int b_enabled)
{
	int ret = 0;

	mutex_lock(&gcdsprm.npu_activity_lock);
	mutex_lock(&gcdsprm.rpmsg_lock);
	/*
	 * The caller pairs every start (even a failed one) with a put.
	 * Keep local users paired across the first CDSP registration too.
	 */
	if (b_enabled)
		gcdsprm.npu_enable_cnt++;
	else if (!gcdsprm.npu_enable_cnt || --gcdsprm.npu_enable_cnt)
		goto out;

	gcdsprm.b_npu_enabled = !!b_enabled;
	if (!gcdsprm.b_cx_limit_en || !READ_ONCE(gcdsprm.cx_negotiated))
		goto out;

	if (b_enabled) {
		/* Power replay must finish before a new job can start. */
		if (!gcdsprm.corner_sent || !gcdsprm.npu_corner ||
		    gcdsprm.applying_grant) {
			ret = -EAGAIN;
			goto out;
		}
		if (gcdsprm.activity_sent)
			goto out;
	} else if (!gcdsprm.activity_sent && !gcdsprm.activity_error) {
		goto out;
	}

	ret = cdsprm_activity_locked(!!b_enabled);
	gcdsprm.activity_sent = b_enabled && !ret;
	gcdsprm.activity_error = ret;
out:
	mutex_unlock(&gcdsprm.rpmsg_lock);
	mutex_unlock(&gcdsprm.npu_activity_lock);
	return ret;
}
EXPORT_SYMBOL(cdsprm_cxlimit_npu_activity_notify);

static int cdsprm_corner_locked(enum cdsprm_npu_corner corner, bool wait,
				enum cdsprm_npu_corner *granted)
{
	struct sysmon_msg_tx msg = { };
	int ret;

	msg.feature_id = SYSMON_CDSP_FEATURE_NPU_CORNER_TX;
	msg.fs.npu_corner.corner = corner;
	if (!wait)
		return cdsprm_send_locked(&msg);

	ret = cdsprm_exchange_locked(&msg, &gcdsprm.corner_reply);
	if (ret || !corner)
		return ret;
	if (!gcdsprm.corner_reply.value ||
	    gcdsprm.corner_reply.value > CDSPRM_NPU_TURBO_L1)
		return -ERANGE;
	if (gcdsprm.corner_reply.value < corner)
		*granted = gcdsprm.corner_reply.value;
	return 0;
}

/* Snapshot only the grant for this power vote, not the LIMIT ceiling. */
enum cdsprm_npu_corner cdsprm_cxlimit_npu_get_grant(void)
{
	enum cdsprm_npu_corner grant;

	mutex_lock(&gcdsprm.rpmsg_lock);
	grant = gcdsprm.npu_corner;
	if (gcdsprm.b_cx_limit_en && READ_ONCE(gcdsprm.cx_negotiated) &&
	    !gcdsprm.corner_sent)
		grant = CDSPRM_NPU_CLK_OFF;
	mutex_unlock(&gcdsprm.rpmsg_lock);
	return grant;
}

int cdsprm_cxlimit_npu_corner_request(enum cdsprm_npu_corner corner,
				      enum cdsprm_npu_corner *granted)
{
	enum cdsprm_npu_corner previous;
	bool wait;
	int ret = 0;

	*granted = corner;
	mutex_lock(&gcdsprm.npu_activity_lock);
	mutex_lock(&gcdsprm.rpmsg_lock);
	previous = gcdsprm.npu_corner;
	if (gcdsprm.b_cx_limit_en && READ_ONCE(gcdsprm.cx_negotiated)) {
		wait = !gcdsprm.corner_sent || corner > previous || !corner;
		ret = cdsprm_corner_locked(corner, wait, granted);
		gcdsprm.corner_sent = !ret;
	}

	/* Preserve the grant on failure. Always record clock-off. */
	if (ret && corner)
		*granted = previous;
	else
		gcdsprm.requested_corner = corner;
	gcdsprm.npu_corner = *granted;
	mutex_unlock(&gcdsprm.rpmsg_lock);
	mutex_unlock(&gcdsprm.npu_activity_lock);
	return ret;
}

enum cdsprm_npu_corner cdsprm_cxlimit_npu_corner_notify(
				enum cdsprm_npu_corner corner)
{
	enum cdsprm_npu_corner granted;
	int ret;

	ret = cdsprm_cxlimit_npu_corner_request(corner, &granted);
	if (ret && corner && !granted)
		return CDSPRM_NPU_MIN_SVS;
	return granted;
}
EXPORT_SYMBOL(cdsprm_cxlimit_npu_corner_notify);

static int cdsprm_camera_locked(void)
{
	struct sysmon_msg_tx msg = { };

	msg.feature_id = SYSMON_CDSP_FEATURE_CAMERA_ACTIVITY_TX;
	msg.fs.camera.b_enabled = gcdsprm.b_camera_enabled;
	return cdsprm_send_locked(&msg);
}

int cdsprm_cxlimit_camera_activity_notify(unsigned int b_enabled)
{
	int ret;

	if (!READ_ONCE(gcdsprm.b_cx_limit_en))
		return -EINVAL;

	mutex_lock(&gcdsprm.rpmsg_lock);
	gcdsprm.b_camera_enabled = b_enabled;
	ret = cdsprm_camera_locked();
	mutex_unlock(&gcdsprm.rpmsg_lock);
	return ret == -ENOTCONN ? 0 : ret;
}
EXPORT_SYMBOL(cdsprm_cxlimit_camera_activity_notify);

static int cdsprm_set_thermal_level(bool hvx, unsigned long level)
{
	struct sysmon_msg_tx msg = { };
	struct sysmon_thermal_msg *req = &gcdsprm.thermal_request;
	int ret = 0;

	if (level > (hvx ? HVX_THERMAL_MAX_STATE : CDSP_THERMAL_MAX_STATE))
		return -EINVAL;

	/* Both limits share a packet. Keep both latest votes on failure. */
	mutex_lock(&gcdsprm.thermal_lock);
	if (hvx)
		req->hvx_level = level;
	else
		req->cdsp_level = level;

	if (gcdsprm.thermal_valid &&
	    req->hvx_level == gcdsprm.thermal_hvx_level &&
	    req->cdsp_level == gcdsprm.thermal_cdsp_level)
		goto out;

	gcdsprm.thermal_valid = false;
	if (!gcdsprm.rpmsgdev || !READ_ONCE(gcdsprm.cdsp_version)) {
		ret = -ENOTCONN;
		goto out;
	}

	msg.feature_id = SYSMON_CDSP_FEATURE_THERMAL_LIMIT_TX;
	msg.fs.thermal = *req;
	msg.size = sizeof(msg);
	ret = rpmsg_send(gcdsprm.rpmsgdev->ept, &msg, sizeof(msg));
	if (!ret) {
		WRITE_ONCE(gcdsprm.thermal_cdsp_level, req->cdsp_level);
		WRITE_ONCE(gcdsprm.thermal_hvx_level, req->hvx_level);
		gcdsprm.thermal_valid = true;
	}
out:
	mutex_unlock(&gcdsprm.thermal_lock);
	return ret;
}

static void cdsprm_replay_cooling(struct thermal_cooling_device *cdev)
{
	if (!cdev)
		return;

	/* Recompute votes so failed sends also get the core's delayed retry. */
	mutex_lock(&cdev->lock);
	cdev->updated = false;
	mutex_unlock(&cdev->lock);
	thermal_cdev_update(cdev);
}

/**
 * cdsprm_unregister_cdspl3gov() - Unregister the method to set L3 clock
 *                                 frequency
 *
 * Note: To be called from cdspl3 governor only. Called when the governor is
 *       stopped
 */
void cdsprm_unregister_cdspl3gov(void)
{
	unsigned long flags;

	spin_lock_irqsave(&gcdsprm.l3_lock, flags);
	gcdsprm.set_l3_freq = NULL;
	spin_unlock_irqrestore(&gcdsprm.l3_lock, flags);
}
EXPORT_SYMBOL(cdsprm_unregister_cdspl3gov);

static void set_qos_latency(int latency)
{
	if (!gcdsprm.qos_request) {
		pm_qos_add_request(&gcdsprm.pm_qos_req,
			PM_QOS_CPU_DMA_LATENCY, latency);
		gcdsprm.qos_request = true;
	} else {
		pm_qos_update_request(&gcdsprm.pm_qos_req,
			latency);
	}
}

static void process_rm_request(struct sysmon_msg *msg)
{
	struct sysmon_rm_msg *rm_msg;

	if (!msg)
		return;

	if (msg->feature_id == SYSMON_CDSP_FEATURE_RM_RX) {
		mutex_lock(&gcdsprm.rm_lock);
		rm_msg = &msg->fs.rm_struct;
		if (rm_msg->b_qos_flag ==
			SYSMON_CDSP_QOS_FLAG_ENABLE) {
			if (gcdsprm.latency_request !=
					gcdsprm.qos_latency_us) {
				set_qos_latency(gcdsprm.qos_latency_us);
				gcdsprm.latency_request =
					gcdsprm.qos_latency_us;
				pr_debug("Set qos latency to %d\n",
						gcdsprm.latency_request);
			}
			gcdsprm.timestamp = ((rm_msg->timetick_low) |
			 ((unsigned long long)rm_msg->timetick_high << 32));
			if (gcdsprm.dt_state >= CDSP_DELAY_THREAD_AFTER_SLEEP) {
				flush_workqueue(gcdsprm.delay_work_queue);
				if (gcdsprm.dt_state ==
						CDSP_DELAY_THREAD_EXITING) {
					gcdsprm.dt_state =
						CDSP_DELAY_THREAD_STARTED;
					queue_work(gcdsprm.delay_work_queue,
					  &gcdsprm.cdsprm_delay_work);
				}
			} else if (gcdsprm.dt_state ==
						CDSP_DELAY_THREAD_NOT_STARTED) {
				gcdsprm.dt_state = CDSP_DELAY_THREAD_STARTED;
				queue_work(gcdsprm.delay_work_queue,
					&gcdsprm.cdsprm_delay_work);
			}
		} else if ((rm_msg->b_qos_flag ==
					SYSMON_CDSP_QOS_FLAG_DISABLE) &&
				(gcdsprm.latency_request !=
					QOS_LATENCY_DISABLE_VALUE)) {
			set_qos_latency(QOS_LATENCY_DISABLE_VALUE);
			gcdsprm.latency_request = QOS_LATENCY_DISABLE_VALUE;
			pr_debug("Set qos latency to %d\n",
					gcdsprm.latency_request);
		}
		mutex_unlock(&gcdsprm.rm_lock);
	} else {
		pr_err("Received incorrect msg on rm queue: %d\n",
				msg->feature_id);
	}
}

static void process_delayed_rm_request(struct work_struct *work)
{
	unsigned long long timestamp, curr_timestamp;
	unsigned int time_ms = 0;

	mutex_lock(&gcdsprm.rm_lock);

	timestamp = gcdsprm.timestamp;
	curr_timestamp = arch_counter_get_cntvct();

	while ((gcdsprm.latency_request ==
					gcdsprm.qos_latency_us) &&
			(curr_timestamp < timestamp)) {
		if ((timestamp - curr_timestamp) <
		(gcdsprm.qos_max_ms * SYS_CLK_TICKS_PER_MS))
			time_ms = div_u64((timestamp - curr_timestamp),
						SYS_CLK_TICKS_PER_MS);
		else
			break;
		gcdsprm.dt_state = CDSP_DELAY_THREAD_BEFORE_SLEEP;

		mutex_unlock(&gcdsprm.rm_lock);
		usleep_range(time_ms * 1000, (time_ms + 2) * 1000);
		mutex_lock(&gcdsprm.rm_lock);

		gcdsprm.dt_state = CDSP_DELAY_THREAD_AFTER_SLEEP;
		timestamp = gcdsprm.timestamp;
		curr_timestamp = arch_counter_get_cntvct();
	}

	set_qos_latency(QOS_LATENCY_DISABLE_VALUE);
	gcdsprm.latency_request = QOS_LATENCY_DISABLE_VALUE;
	pr_debug("Set qos latency to %d\n", gcdsprm.latency_request);
	gcdsprm.dt_state = CDSP_DELAY_THREAD_EXITING;

	mutex_unlock(&gcdsprm.rm_lock);
}

/* Only valid inside the serialized limit callback. */
bool cdsprm_cxlimit_npu_replaying(void)
{
	lockdep_assert_held(&npu_limit_lock);
	return gcdsprm.replay_callback;
}

static int cdsprm_apply_replay_limit(u32 generation,
				     enum cdsprm_npu_corner granted)
{
	enum cdsprm_npu_corner limit;
	int ret = 0;

	mutex_lock(&npu_limit_lock);
	mutex_lock(&gcdsprm.rpmsg_lock);
	if (!gcdsprm.rpmsgdev || generation != gcdsprm.rpmsg_generation ||
	    granted != gcdsprm.npu_corner || !gcdsprm.corner_sent) {
		mutex_unlock(&gcdsprm.rpmsg_lock);
		goto out;
	}

	/* Only a live cooling vote can carry a LIMIT across endpoints. */
	limit = gcdsprm.npu_corner_limit;
	mutex_lock(&gcdsprm.thermal_lock);
	if (gcdsprm.limit_generation != generation &&
	    !gcdsprm.thermal_request.cdsp_level &&
	    !gcdsprm.thermal_request.hvx_level)
		limit = CDSPRM_NPU_TURBO_L1;
	mutex_unlock(&gcdsprm.thermal_lock);
	mutex_unlock(&gcdsprm.rpmsg_lock);

	if (!granted && limit == gcdsprm.npu_corner_limit)
		goto out;

	/* The built-in NPU clamps the ceiling to the grant under dev_lock. */
	if (IS_BUILTIN(CONFIG_MSM_NPU) || !granted)
		granted = limit;
	else
		granted = min(limit, granted);
	gcdsprm.replay_callback = true;
	ret = gcdsprm.set_corner_limit ?
		gcdsprm.set_corner_limit(granted) : -ENODEV;
	gcdsprm.replay_callback = false;
	if (ret)
		pr_err("Failed to restore NPU limit: %d\n", ret);
	else
		gcdsprm.npu_corner_limit = limit;
out:
	mutex_unlock(&npu_limit_lock);
	return ret;
}

static void cdsprm_rpmsg_send_details(u32 generation)
{
	enum cdsprm_npu_corner granted;
	int ret;

	mutex_lock(&gcdsprm.npu_activity_lock);
	mutex_lock(&gcdsprm.rpmsg_lock);
	if (!gcdsprm.rpmsgdev || !READ_ONCE(gcdsprm.cdsp_version) ||
	    generation != gcdsprm.rpmsg_generation)
		goto out;

	mutex_lock(&gcdsprm.thermal_lock);
	gcdsprm.thermal_valid = false;
	mutex_unlock(&gcdsprm.thermal_lock);
	cdsprm_replay_cooling(gcdsprm.cdsp_tcdev);
	cdsprm_replay_cooling(gcdsprm.hvx_tcdev);

	if (gcdsprm.b_cx_limit_en) {
		if (!gcdsprm.corner_sent) {
			granted = gcdsprm.requested_corner;
			if (granted) {
				ret = cdsprm_corner_locked(granted, true,
							   &granted);
				if (generation != gcdsprm.rpmsg_generation)
					goto out;
				if (ret) {
					pr_err("NPU replay failed: %d\n", ret);
					goto settings;
				}
			}
			gcdsprm.npu_corner = granted;
			gcdsprm.corner_sent = true;
		}

		/* A host request may have restored the grant before VERSION. */
		granted = gcdsprm.npu_corner;
		gcdsprm.applying_grant = true;
		mutex_unlock(&gcdsprm.rpmsg_lock);
		mutex_unlock(&gcdsprm.npu_activity_lock);
		ret = cdsprm_apply_replay_limit(generation, granted);
		mutex_lock(&gcdsprm.npu_activity_lock);
		mutex_lock(&gcdsprm.rpmsg_lock);
		if (generation != gcdsprm.rpmsg_generation)
			goto out;
		gcdsprm.applying_grant = false;
		if (ret && gcdsprm.npu_corner == granted) {
			gcdsprm.corner_sent = false;
			goto settings;
		}
		if (gcdsprm.b_npu_enabled && gcdsprm.npu_corner &&
		    gcdsprm.corner_sent && !gcdsprm.activity_sent) {
			gcdsprm.activity_error = cdsprm_activity_locked(true);
			if (generation != gcdsprm.rpmsg_generation)
				goto out;
			gcdsprm.activity_sent = !gcdsprm.activity_error;
		}
settings:
		cdsprm_priority_locked();
		if (gcdsprm.b_camera_enabled)
			cdsprm_camera_locked();
	}

out:
	mutex_unlock(&gcdsprm.rpmsg_lock);
	mutex_unlock(&gcdsprm.npu_activity_lock);
}

static struct cdsprm_request *get_next_request(void)
{
	struct cdsprm_request *req = NULL;
	unsigned long flags;

	spin_lock_irqsave(&gcdsprm.list_lock, flags);
	req = list_first_entry_or_null(&cdsprm_list,
				struct cdsprm_request, node);
	spin_unlock_irqrestore(&gcdsprm.list_lock,
					flags);

	return req;
}

static void cdsprm_process_npu_limit(struct cdsprm_request *req)
{
	enum cdsprm_npu_corner corner = req->msg.fs.npu_limit.corner;
	struct sysmon_msg_tx ack = { };
	int ret = -ENOMSG;

	/*
	 * The NPU takes dev_lock to apply clocks. Its other users can be
	 * waiting for a corner reply, so hold neither transport nor activity
	 * locks across this callback. Deregistration waits on npu_limit_lock.
	 */
	mutex_lock(&npu_limit_lock);
	if (!READ_ONCE(gcdsprm.rpmsgdev) ||
	    req->rpmsg_generation != READ_ONCE(gcdsprm.rpmsg_generation))
		goto out;
	if (gcdsprm.set_corner_limit && corner &&
	    corner <= CDSPRM_NPU_TURBO_L1) {
		ret = gcdsprm.set_corner_limit(corner);
		/* A failed reduction still constrains the next clock retry. */
		if (!ret || corner < gcdsprm.npu_corner_limit) {
			gcdsprm.npu_corner_limit = corner;
			gcdsprm.limit_generation = req->rpmsg_generation;
		}
	}

	ack.feature_id = SYSMON_CDSP_FEATURE_NPU_LIMIT_TX;
	ack.fs.npu_limit_ack.corner = ret ? CDSPRM_NPU_CLK_OFF : corner;
	ack.size = sizeof(ack);

	/* A delayed result belongs only to the original endpoint. */
	mutex_lock(&gcdsprm.rpmsg_lock);
	if (gcdsprm.rpmsgdev &&
	    req->rpmsg_generation == gcdsprm.rpmsg_generation) {
		ret = rpmsg_send(gcdsprm.rpmsgdev->ept, &ack, sizeof(ack));
		if (ret)
			pr_err("NPU limit reply failed: %d\n", ret);
	}
	mutex_unlock(&gcdsprm.rpmsg_lock);
out:
	mutex_unlock(&npu_limit_lock);
}

static int process_cdsp_request_thread(void *data)
{
	struct cdsprm_request *req = NULL;
	struct sysmon_msg *msg = NULL;
	unsigned int l3_clock_khz;
	unsigned long flags;
	int result = 0;

	while (!kthread_should_stop()) {
		result = wait_event_interruptible(cdsprm_wq,
					kthread_should_stop() ||
					(req = get_next_request()));

		if (kthread_should_stop())
			break;
		if (result)
			continue;

		msg = &req->msg;

		if ((msg->feature_id == SYSMON_CDSP_FEATURE_RM_RX) &&
			gcdsprm.b_qosinitdone) {
			process_rm_request(msg);
		} else if (msg->feature_id ==
			SYSMON_CDSP_FEATURE_L3_RX) {
			l3_clock_khz = msg->fs.l3_struct.l3_clock_khz;

			spin_lock_irqsave(&gcdsprm.l3_lock, flags);
			gcdsprm.set_l3_freq_cached = gcdsprm.set_l3_freq;
			spin_unlock_irqrestore(&gcdsprm.l3_lock, flags);

			if (gcdsprm.set_l3_freq_cached) {
				gcdsprm.set_l3_freq_cached(l3_clock_khz);
				pr_debug("Set L3 clock %d done\n",
					l3_clock_khz);
			}
		} else if (msg->feature_id ==
				SYSMON_CDSP_FEATURE_NPU_LIMIT_RX) {
			cdsprm_process_npu_limit(req);
		} else if (msg->feature_id ==
				SYSMON_CDSP_FEATURE_VERSION_RX) {
			cdsprm_rpmsg_send_details(req->rpmsg_generation);
			pr_debug("Sent preserved data to DSP\n");
		}

		spin_lock_irqsave(&gcdsprm.list_lock, flags);
		list_del(&req->node);
		req->busy = false;
		spin_unlock_irqrestore(&gcdsprm.list_lock, flags);
	}

	return 0;
}

static int cdsprm_rpmsg_probe(struct rpmsg_device *dev)
{
	unsigned long flags;

	mutex_lock(&gcdsprm.rpmsg_lock);
	mutex_lock(&gcdsprm.thermal_lock);
	spin_lock_irqsave(&gcdsprm.reply_lock, flags);
	WRITE_ONCE(gcdsprm.rpmsg_generation, gcdsprm.rpmsg_generation + 1);
	WRITE_ONCE(gcdsprm.rpmsgdev, dev);
	spin_unlock_irqrestore(&gcdsprm.reply_lock, flags);
	mutex_unlock(&gcdsprm.thermal_lock);
	mutex_unlock(&gcdsprm.rpmsg_lock);

	/* Child probes may apply a cooling vote immediately. */
	of_platform_populate(dev->dev.of_node, NULL, NULL, &dev->dev);
	dev_dbg(&dev->dev, "rpmsg probe called for cdsp\n");

	return 0;
}

static void cdsprm_rpmsg_remove(struct rpmsg_device *dev)
{
	unsigned long flags;

	mutex_lock(&gcdsprm.rpmsg_lock);
	mutex_lock(&gcdsprm.thermal_lock);
	spin_lock_irqsave(&gcdsprm.reply_lock, flags);
	WRITE_ONCE(gcdsprm.rpmsg_generation, gcdsprm.rpmsg_generation + 1);
	WRITE_ONCE(gcdsprm.rpmsgdev, NULL);
	WRITE_ONCE(gcdsprm.cdsp_version, 0);
	gcdsprm.activity_error = 0;
	gcdsprm.applying_grant = false;
	gcdsprm.activity_sent = false;
	gcdsprm.corner_sent = false;
	gcdsprm.activity_reply.pending = false;
	gcdsprm.corner_reply.pending = false;
	complete_all(&gcdsprm.activity_reply.done);
	complete_all(&gcdsprm.corner_reply.done);
	spin_unlock_irqrestore(&gcdsprm.reply_lock, flags);
	gcdsprm.thermal_valid = false;
	mutex_unlock(&gcdsprm.thermal_lock);
	mutex_unlock(&gcdsprm.rpmsg_lock);
}

static int cdsprm_rpmsg_callback(struct rpmsg_device *dev, void *data,
		int len, void *priv, u32 addr)
{
	struct sysmon_msg *msg = (struct sysmon_msg *)data;
	bool b_valid = false;
	u32 generation = READ_ONCE(gcdsprm.rpmsg_generation);
	struct cdsprm_request *req;
	unsigned long flags;

	if (!data || (len < sizeof(*msg))) {
		dev_err(&dev->dev,
		"Invalid message in rpmsg callback, length: %d, expected: %lu\n",
				len, sizeof(*msg));
		return -EINVAL;
	}

	if ((msg->feature_id == SYSMON_CDSP_FEATURE_RM_RX) &&
			gcdsprm.b_qosinitdone) {
		dev_dbg(&dev->dev, "Processing RM request\n");
		b_valid = true;
	} else if (msg->feature_id == SYSMON_CDSP_FEATURE_L3_RX) {
		dev_dbg(&dev->dev, "Processing L3 request\n");
		spin_lock_irqsave(&gcdsprm.l3_lock, flags);
		gcdsprm.set_l3_freq_cached = gcdsprm.set_l3_freq;
		spin_unlock_irqrestore(&gcdsprm.l3_lock, flags);
		if (gcdsprm.set_l3_freq_cached)
			b_valid = true;
	} else if ((msg->feature_id == SYSMON_CDSP_FEATURE_NPU_CORNER_RX) &&
			(gcdsprm.b_cx_limit_en)) {
		cdsprm_complete_reply(dev, &gcdsprm.corner_reply,
				      msg->fs.npu_corner.corner);
	} else if ((msg->feature_id == SYSMON_CDSP_FEATURE_NPU_LIMIT_RX) &&
			(gcdsprm.b_cx_limit_en)) {
		if (dev != READ_ONCE(gcdsprm.rpmsgdev))
			return -ENOTCONN;
		dev_dbg(&dev->dev, "Processing NPU limit request for %d\n",
			msg->fs.npu_limit.corner);
		b_valid = true;
	} else if ((msg->feature_id == SYSMON_CDSP_FEATURE_NPU_ACTIVITY_RX) &&
			(gcdsprm.b_cx_limit_en)) {
		dev_dbg(&dev->dev, "Processing NPU activity request ack\n");
		cdsprm_complete_reply(dev, &gcdsprm.activity_reply,
				      msg->fs.npu_activity.b_enabled);
	} else if (msg->feature_id == SYSMON_CDSP_FEATURE_VERSION_RX) {
		spin_lock_irqsave(&gcdsprm.reply_lock, flags);
		if (dev != gcdsprm.rpmsgdev) {
			spin_unlock_irqrestore(&gcdsprm.reply_lock, flags);
			return -ENOTCONN;
		}
		WRITE_ONCE(gcdsprm.cdsp_version, msg->fs.version.id);
		if (msg->fs.version.id)
			WRITE_ONCE(gcdsprm.cx_negotiated, true);
		spin_unlock_irqrestore(&gcdsprm.reply_lock, flags);
		b_valid = true;
		dev_dbg(&dev->dev, "Received CDSP version 0x%x\n",
			gcdsprm.cdsp_version);
	} else {
		dev_err(&dev->dev, "Received incorrect msg feature %d\n",
		msg->feature_id);
	}

	if (b_valid) {
		spin_lock_irqsave(&gcdsprm.list_lock, flags);

		if (!gcdsprm.msg_queue[gcdsprm.msg_queue_idx].busy) {
			req = &gcdsprm.msg_queue[gcdsprm.msg_queue_idx];
			req->rpmsg_generation = generation;
			req->busy = true;
			req->msg = *msg;
			if (gcdsprm.msg_queue_idx <
					(CDSPRM_MSG_QUEUE_DEPTH - 1))
				gcdsprm.msg_queue_idx++;
			else
				gcdsprm.msg_queue_idx = 0;
		} else {
			spin_unlock_irqrestore(&gcdsprm.list_lock, flags);
			dev_dbg(&dev->dev,
				"Unable to queue cdsp request, no memory\n");
			return -ENOMEM;
		}

		list_add_tail(&req->node, &cdsprm_list);
		spin_unlock_irqrestore(&gcdsprm.list_lock, flags);
		wake_up_interruptible(&cdsprm_wq);
	}

	return 0;
}

static int cdsp_get_max_state(struct thermal_cooling_device *cdev,
				unsigned long *state)
{
	*state = CDSP_THERMAL_MAX_STATE;

	return 0;
}

static int cdsprm_read_thermal_level(bool hvx, unsigned long *state)
{
	int ret = 0;

	mutex_lock(&gcdsprm.thermal_lock);
	if (!gcdsprm.thermal_valid || !gcdsprm.rpmsgdev ||
	    !READ_ONCE(gcdsprm.cdsp_version))
		ret = -ENOTCONN;
	else
		*state = hvx ? gcdsprm.thermal_hvx_level :
			gcdsprm.thermal_cdsp_level;
	mutex_unlock(&gcdsprm.thermal_lock);
	return ret;
}

static int cdsp_get_cur_state(struct thermal_cooling_device *cdev,
				unsigned long *state)
{
	return cdsprm_read_thermal_level(false, state);
}

static int cdsp_set_cur_state(struct thermal_cooling_device *cdev,
				unsigned long state)
{
	return cdsprm_set_thermal_level(false, state);
}

static const struct thermal_cooling_device_ops cdsp_cooling_ops = {
	.get_max_state = cdsp_get_max_state,
	.get_cur_state = cdsp_get_cur_state,
	.set_cur_state = cdsp_set_cur_state,
};

static int hvx_get_max_state(struct thermal_cooling_device *cdev,
				unsigned long *state)
{
	*state = HVX_THERMAL_MAX_STATE;

	return 0;
}

static int hvx_get_cur_state(struct thermal_cooling_device *cdev,
				unsigned long *state)
{
	return cdsprm_read_thermal_level(true, state);
}

static int hvx_set_cur_state(struct thermal_cooling_device *cdev,
				unsigned long state)
{
	return cdsprm_set_thermal_level(true, state);
}

static int cdsprm_compute_prio_read(void *data, u64 *val)
{
	*val = gcdsprm.compute_prio_idx;

	return 0;
}

static int cdsprm_compute_prio_write(void *data, u64 val)
{
	cdsprm_compute_core_set_priority((unsigned int)val);

	return 0;
}

DEFINE_SIMPLE_ATTRIBUTE(cdsprm_debugfs_fops,
			cdsprm_compute_prio_read,
			cdsprm_compute_prio_write,
			"%llu\n");

static const struct thermal_cooling_device_ops hvx_cooling_ops = {
	.get_max_state = hvx_get_max_state,
	.get_cur_state = hvx_get_cur_state,
	.set_cur_state = hvx_set_cur_state,
};

static int cdsp_rm_driver_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct thermal_cooling_device *tcdev = 0;
	unsigned int cooling_cells = 0;

	if (of_property_read_u32(dev->of_node,
			"qcom,qos-latency-us", &gcdsprm.qos_latency_us)) {
		return -EINVAL;
	}

	if (of_property_read_u32(dev->of_node,
			"qcom,qos-maxhold-ms", &gcdsprm.qos_max_ms)) {
		return -EINVAL;
	}

	gcdsprm.compute_prio_idx = CDSPRM_COMPUTE_AIX_OVER_HVX;
	of_property_read_u32(dev->of_node,
				"qcom,compute-priority-mode",
				&gcdsprm.compute_prio_idx);

	mutex_lock(&gcdsprm.rpmsg_lock);
	WRITE_ONCE(gcdsprm.b_cx_limit_en,
		   of_property_read_bool(dev->of_node,
					 "qcom,compute-cx-limit-en"));
	mutex_unlock(&gcdsprm.rpmsg_lock);

	if (gcdsprm.b_cx_limit_en) {
		gcdsprm.debugfs_dir = debugfs_create_dir("compute", NULL);

		if (!gcdsprm.debugfs_dir) {
			dev_err(dev,
			"Failed to create debugfs directory for cdsprm\n");
		} else {
			gcdsprm.debugfs_file = debugfs_create_file("priority",
						0644, gcdsprm.debugfs_dir,
						NULL, &cdsprm_debugfs_fops);
			if (!gcdsprm.debugfs_file) {
				debugfs_remove_recursive(gcdsprm.debugfs_dir);
				gcdsprm.debugfs_dir = NULL;
				dev_err(dev,
					"Failed to create debugfs file\n");
			}
		}
	}

	of_property_read_u32(dev->of_node,
				"#cooling-cells",
				&cooling_cells);

	if (cooling_cells && IS_ENABLED(CONFIG_THERMAL)) {
		tcdev = thermal_of_cooling_device_register(dev->of_node,
							"cdsp", NULL,
							&cdsp_cooling_ops);
		if (IS_ERR(tcdev)) {
			dev_err(dev, "cdsp cooling registration failed: %ld\n",
				PTR_ERR(tcdev));
			debugfs_remove_recursive(gcdsprm.debugfs_dir);
			gcdsprm.debugfs_dir = NULL;
			return PTR_ERR(tcdev);
		}
		mutex_lock(&gcdsprm.rpmsg_lock);
		gcdsprm.cdsp_tcdev = tcdev;
		mutex_unlock(&gcdsprm.rpmsg_lock);
		thermal_cdev_update(tcdev);
	}

	dev_info(dev, "CDSP request manager driver probe called\n");
	gcdsprm.b_qosinitdone = true;

	return 0;
}

static int hvx_rm_driver_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct thermal_cooling_device *tcdev = 0;
	unsigned int cooling_cells = 0;

	of_property_read_u32(dev->of_node,
				"#cooling-cells",
				&cooling_cells);

	if (cooling_cells && IS_ENABLED(CONFIG_THERMAL)) {
		tcdev = thermal_of_cooling_device_register(dev->of_node,
							"hvx", NULL,
							&hvx_cooling_ops);
		if (IS_ERR(tcdev)) {
			dev_err(dev, "hvx cooling registration failed: %ld\n",
				PTR_ERR(tcdev));
			return PTR_ERR(tcdev);
		}
		mutex_lock(&gcdsprm.rpmsg_lock);
		gcdsprm.hvx_tcdev = tcdev;
		mutex_unlock(&gcdsprm.rpmsg_lock);
		thermal_cdev_update(tcdev);
	}

	dev_dbg(dev, "HVX request manager driver probe called\n");

	return 0;
}

static const struct rpmsg_device_id cdsprm_rpmsg_match[] = {
	{ "cdsprmglink-apps-dsp" },
	{ },
};

static const struct of_device_id cdsprm_rpmsg_of_match[] = {
	{ .compatible = "qcom,msm-cdsprm-rpmsg" },
	{ },
};
MODULE_DEVICE_TABLE(of, cdsprm_rpmsg_of_match);

static struct rpmsg_driver cdsprm_rpmsg_client = {
	.id_table = cdsprm_rpmsg_match,
	.probe = cdsprm_rpmsg_probe,
	.remove = cdsprm_rpmsg_remove,
	.callback = cdsprm_rpmsg_callback,
	.drv = {
		.name = "qcom,msm_cdsprm_rpmsg",
		.of_match_table = cdsprm_rpmsg_of_match,
	},
};

static const struct of_device_id cdsp_rm_match_table[] = {
	{ .compatible = "qcom,msm-cdsp-rm" },
	{ },
};

static int cdsp_rm_driver_remove(struct platform_device *pdev)
{
	struct thermal_cooling_device *cdev;

	mutex_lock(&gcdsprm.rpmsg_lock);
	cdev = gcdsprm.cdsp_tcdev;
	gcdsprm.cdsp_tcdev = NULL;
	mutex_unlock(&gcdsprm.rpmsg_lock);
	thermal_cooling_device_unregister(cdev);
	gcdsprm.b_qosinitdone = false;
	debugfs_remove_recursive(gcdsprm.debugfs_dir);
	gcdsprm.debugfs_dir = NULL;
	return 0;
}

static struct platform_driver cdsp_rm = {
	.probe = cdsp_rm_driver_probe,
	.remove = cdsp_rm_driver_remove,
	.driver = {
		.name = "msm_cdsp_rm",
		.of_match_table = cdsp_rm_match_table,
	},
};

static const struct of_device_id hvx_rm_match_table[] = {
	{ .compatible = "qcom,msm-hvx-rm" },
	{ },
};

static int hvx_rm_driver_remove(struct platform_device *pdev)
{
	struct thermal_cooling_device *cdev;

	mutex_lock(&gcdsprm.rpmsg_lock);
	cdev = gcdsprm.hvx_tcdev;
	gcdsprm.hvx_tcdev = NULL;
	mutex_unlock(&gcdsprm.rpmsg_lock);
	thermal_cooling_device_unregister(cdev);
	return 0;
}

static struct platform_driver hvx_rm = {
	.probe = hvx_rm_driver_probe,
	.remove = hvx_rm_driver_remove,
	.driver = {
		.name = "msm_hvx_rm",
		.of_match_table = hvx_rm_match_table,
	},
};

static int __init cdsprm_init(void)
{
	int err;

	mutex_init(&gcdsprm.rm_lock);
	mutex_init(&gcdsprm.rpmsg_lock);
	mutex_init(&gcdsprm.npu_activity_lock);
	mutex_init(&gcdsprm.thermal_lock);
	spin_lock_init(&gcdsprm.l3_lock);
	spin_lock_init(&gcdsprm.list_lock);
	init_completion(&gcdsprm.msg_avail);
	spin_lock_init(&gcdsprm.reply_lock);
	init_completion(&gcdsprm.activity_reply.done);
	init_completion(&gcdsprm.corner_reply.done);
	gcdsprm.npu_corner_limit = CDSPRM_NPU_TURBO_L1;

	gcdsprm.cdsprm_wq_task = kthread_run(process_cdsp_request_thread,
					NULL, "cdsprm-wq");

	if (IS_ERR(gcdsprm.cdsprm_wq_task)) {
		pr_err("Failed to create kernel thread\n");
		return PTR_ERR(gcdsprm.cdsprm_wq_task);
	}

	gcdsprm.delay_work_queue =
			create_singlethread_workqueue("cdsprm-wq-delay");

	if (!gcdsprm.delay_work_queue) {
		err = -ENOMEM;
		pr_err("Failed to create rm delay work queue\n");
		goto err_wq;
	}

	INIT_WORK(&gcdsprm.cdsprm_delay_work, process_delayed_rm_request);
	err = platform_driver_register(&cdsp_rm);

	if (err) {
		pr_err("Failed to register cdsprm platform driver: %d\n",
				err);
		goto bail;
	}

	err = platform_driver_register(&hvx_rm);

	if (err) {
		pr_err("Failed to register hvxrm platform driver: %d\n",
				err);
		goto unregister_cdsp;
	}

	err = register_rpmsg_driver(&cdsprm_rpmsg_client);

	if (err) {
		pr_err("Failed registering rpmsg driver with return %d\n",
				err);
		goto unregister_hvx;
	}

	gcdsprm.b_rpmsg_register = true;

	pr_debug("Init successful\n");

	return 0;
unregister_hvx:
	platform_driver_unregister(&hvx_rm);
unregister_cdsp:
	platform_driver_unregister(&cdsp_rm);
bail:
	destroy_workqueue(gcdsprm.delay_work_queue);
err_wq:
	kthread_stop(gcdsprm.cdsprm_wq_task);

	return err;
}

static void __exit cdsprm_exit(void)
{
	if (gcdsprm.b_rpmsg_register)
		unregister_rpmsg_driver(&cdsprm_rpmsg_client);

	gcdsprm.b_rpmsg_register = false;
	platform_driver_unregister(&cdsp_rm);
	platform_driver_unregister(&hvx_rm);
	complete(&gcdsprm.msg_avail);

	if (gcdsprm.cdsprm_wq_task)
		kthread_stop(gcdsprm.cdsprm_wq_task);

	destroy_workqueue(gcdsprm.delay_work_queue);
	debugfs_remove_recursive(gcdsprm.debugfs_dir);
}

module_init(cdsprm_init);
module_exit(cdsprm_exit);

MODULE_LICENSE("GPL v2");
