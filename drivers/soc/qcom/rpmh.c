// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2016-2018, The Linux Foundation. All rights reserved.
 */

#include <linux/atomic.h>
#include <linux/bug.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/lockdep.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/wait.h>

#include <soc/qcom/rpmh.h>
#ifdef CONFIG_TB_J706F_TOUCH_RPMH_RAM
#include <linux/of_platform.h>
#include <soc/qcom/cmd-db.h>
#include <soc/qcom/j706f-rpmh.h>
#endif

#include "rpmh-internal.h"

#define RPMH_TIMEOUT_MS			msecs_to_jiffies(10000)

#define DEFINE_RPMH_MSG_ONSTACK(device, s, q, name)	\
	struct rpmh_request name = {			\
		.msg = {				\
			.state = s,			\
			.cmds = name.cmd,		\
			.num_cmds = 0,			\
			.wait_for_compl = true,		\
		},					\
		.cmd = { { 0 } },			\
		.completion = q,			\
		.dev = device,				\
		.needs_free = false,				\
	}

#define ctrlr_to_drv(ctrlr) container_of(ctrlr, struct rsc_drv, client)

/**
 * struct cache_req: the request object for caching
 *
 * @addr: the address of the resource
 * @sleep_val: the sleep vote
 * @wake_val: the wake vote
 * @list: linked list obj
 */
struct cache_req {
	u32 addr;
	u32 sleep_val;
	u32 wake_val;
	struct list_head list;
};

/**
 * struct batch_cache_req - An entry in our batch catch
 *
 * @list: linked list obj
 * @count: number of messages
 * @rpm_msgs: the messages
 */

struct batch_cache_req {
	struct list_head list;
	int count;
	struct rpmh_request rpm_msgs[];
};

#ifdef CONFIG_TB_J706F_TOUCH_RPMH_RAM
/*
 * Only the existing CPUSS clock may vote. Its active-only TCXO parent
 * first caches WAKE, then sends one synchronous ACTIVE command. There is
 * no request to generate in the observer and no SLEEP value to infer.
 */
enum xo_phase {
	XO_IDLE, XO_CACHING, XO_CACHED, XO_PREPARING, XO_SUBMITTED, XO_DONE,
};

static struct {
	atomic_t phase;
	bool blocked;
	const struct device *clock;
	const struct rsc_drv *drv;
	const struct task_struct *issuer;
	u32 addr;
	/* A late IRQ must never refer to an expired stack request. */
	struct rpmh_request active;
} xo;

static int xo_block(void)
{
	WRITE_ONCE(xo.blocked, true);
	return -EPERM;
}

static struct platform_device *xo_clock(void)
{
	struct platform_device *pdev;
	struct device_node *np;

	if (!of_machine_is_compatible("lenovo,tb-j706f-touch-rpmh"))
		return NULL;
	np = of_find_node_by_path("/soc@0/rsc@18200000/clock-controller");
	if (!np)
		return NULL;
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	return pdev;
}

static bool xo_source(const struct device *dev)
{
	const struct device_driver *driver = READ_ONCE(dev->driver);
	struct device_node *np = dev->of_node;

	return dev->bus == &platform_bus_type && driver &&
		driver == driver_find("clk-rpmh", &platform_bus_type) &&
		of_device_is_available(np) && of_device_is_compatible(np, "qcom,sm7150-rpmh-clk") &&
		of_device_is_compatible(np, "qcom,sc7180-rpmh-clk") &&
		dev->parent && np->parent == dev->parent->of_node &&
		j706f_rsc_verified(dev->parent);
}

static bool xo_cache(struct rpmh_ctrlr *ctrlr, u32 addr, bool populated,
		     struct j706f_rpmh_status *status)
{
	struct cache_req *req;
	unsigned long flags;
	bool clean, match = false;

	spin_lock_irqsave(&ctrlr->cache_lock, flags);
	clean = !ctrlr->dirty && list_empty(&ctrlr->batch_cache);
	if (!populated) {
		match = list_empty(&ctrlr->cache);
	} else if (list_is_singular(&ctrlr->cache)) {
		req = list_first_entry(&ctrlr->cache, struct cache_req, list);
		match = req->addr == addr && req->wake_val == 3 && req->sleep_val == UINT_MAX;
	}
	spin_unlock_irqrestore(&ctrlr->cache_lock, flags);
	if (status) {
		status->clean = clean;
		status->cached = match;
	}
	return clean && match;
}

static bool xo_allow(const struct device *dev, enum rpmh_state state,
		     struct rpmh_request *req)
{
	bool active = state == RPMH_ACTIVE_ONLY_STATE;
	struct platform_device *pdev;
	struct rsc_drv *drv;
	bool valid;
	u32 addr;

	if (!dev || in_interrupt() || irqs_disabled() || READ_ONCE(xo.blocked) ||
	    (!active && state != RPMH_WAKE_ONLY_STATE) || req->msg.num_cmds != 1 ||
	    req->cmd[0].data != 3 || req->cmd[0].wait || req->needs_free == active ||
	    req->msg.wait_for_compl != active || !!req->completion != active)
		return false;
	pdev = xo_clock();
	if (!pdev)
		return false;
	valid = dev == &pdev->dev && xo_source(dev);
	put_device(&pdev->dev);
	if (!valid)
		return false;
	drv = dev_get_drvdata(dev->parent);
	addr = cmd_db_read_addr("xo.lvl");
	if (!drv || drv->dev != dev->parent || drv->id != 2 ||
	    !addr || addr != req->cmd[0].addr || cmd_db_read_slave_id("xo.lvl") != CMD_DB_HW_ARC)
		return false;

	if (!active) {
		if (atomic_cmpxchg(&xo.phase, XO_IDLE, XO_CACHING) != XO_IDLE ||
		    !xo_cache(&drv->client, addr, false, NULL))
			return false;
		xo.clock = dev;
		xo.drv = drv;
		xo.issuer = current;
		xo.addr = addr;
	} else {
		if (atomic_cmpxchg(&xo.phase, XO_CACHED, XO_PREPARING) != XO_CACHED ||
		    xo.clock != dev || xo.drv != drv || xo.addr != addr ||
		    xo.issuer != current || !xo_cache(&drv->client, addr, true, NULL))
			return false;
		xo.issuer = NULL;
		xo.active = *req;
		xo.active.msg.cmds = xo.active.cmd;
		xo.active.dev = NULL;
		atomic_set_release(&xo.phase, XO_SUBMITTED);
	}
	return !READ_ONCE(xo.blocked);
}

/* The RSC also checks this identity in its IRQ handler. No device lookup,
 * blocking lock or task identity check belongs in the interrupt path.
 */
bool j706f_rpmh_expected(const struct rsc_drv *drv, const struct tcs_request *msg)
{
	return atomic_read_acquire(&xo.phase) == XO_SUBMITTED && !READ_ONCE(xo.blocked) &&
		drv == xo.drv && msg == &xo.active.msg && msg->cmds == xo.active.cmd &&
		msg->state == RPMH_ACTIVE_ONLY_STATE && msg->num_cmds == 1 &&
		msg->wait_for_compl && msg->cmds[0].addr == xo.addr &&
		msg->cmds[0].data == 3 && !msg->cmds[0].wait;
}

int j706f_rpmh_observe(struct j706f_rpmh_status *s)
{
	struct platform_device *pdev;
	struct rsc_drv *drv;
	int ret = -ESTALE;

	if (!s)
		return -EINVAL;
	*s = (struct j706f_rpmh_status){};
	pdev = xo_clock();
	if (!pdev)
		return -ENODEV;
	device_lock(&pdev->dev);
	if (atomic_read_acquire(&xo.phase) != XO_DONE || xo.clock != &pdev->dev ||
	    !device_is_bound(&pdev->dev) || !xo_source(&pdev->dev))
		goto out;
	drv = dev_get_drvdata(pdev->dev.parent);
	if (drv != xo.drv || xo.addr != cmd_db_read_addr("xo.lvl") ||
	    cmd_db_read_slave_id("xo.lvl") != CMD_DB_HW_ARC)
		goto out;
	s->wake = 1;
	s->active = 1;
	s->done = 1;
	if (xo_cache(&drv->client, xo.addr, true, s))
		ret = 0;
out:
	s->blocked = READ_ONCE(xo.blocked);
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
	return s->blocked ? -EPERM : ret;
}
#endif

static struct rpmh_ctrlr *get_rpmh_ctrlr(const struct device *dev)
{
	struct rsc_drv *drv = dev_get_drvdata(dev->parent);

	return &drv->client;
}

void rpmh_tx_done(const struct tcs_request *msg)
{
	struct rpmh_request *rpm_msg = container_of(msg, struct rpmh_request,
						    msg);
	struct completion *compl = rpm_msg->completion;
	bool free = rpm_msg->needs_free;

	if (!compl)
		goto exit;

	/* Signal the blocking thread we are done */
	complete(compl);

exit:
	if (free)
		kfree(rpm_msg);
}

static struct cache_req *__find_req(struct rpmh_ctrlr *ctrlr, u32 addr)
{
	struct cache_req *p, *req = NULL;

	list_for_each_entry(p, &ctrlr->cache, list) {
		if (p->addr == addr) {
			req = p;
			break;
		}
	}

	return req;
}

static struct cache_req *cache_rpm_request(struct rpmh_ctrlr *ctrlr,
					   enum rpmh_state state,
					   struct tcs_cmd *cmd)
{
	struct cache_req *req;
	unsigned long flags;
	u32 old_sleep_val, old_wake_val;

	spin_lock_irqsave(&ctrlr->cache_lock, flags);
	req = __find_req(ctrlr, cmd->addr);
	if (req)
		goto existing;

	req = kzalloc(sizeof(*req), GFP_ATOMIC);
	if (!req) {
		req = ERR_PTR(-ENOMEM);
		goto unlock;
	}

	req->addr = cmd->addr;
	req->sleep_val = req->wake_val = UINT_MAX;
	list_add_tail(&req->list, &ctrlr->cache);

existing:
	old_sleep_val = req->sleep_val;
	old_wake_val = req->wake_val;

	switch (state) {
	case RPMH_ACTIVE_ONLY_STATE:
	case RPMH_WAKE_ONLY_STATE:
		req->wake_val = cmd->data;
		break;
	case RPMH_SLEEP_STATE:
		req->sleep_val = cmd->data;
		break;
	}

	ctrlr->dirty |= (req->sleep_val != old_sleep_val ||
			 req->wake_val != old_wake_val) &&
			 req->sleep_val != UINT_MAX &&
			 req->wake_val != UINT_MAX;

unlock:
	spin_unlock_irqrestore(&ctrlr->cache_lock, flags);

	return req;
}

/**
 * __rpmh_write: Cache and send the RPMH request
 *
 * @dev: The device making the request
 * @state: Active/Sleep request type
 * @rpm_msg: The data that needs to be sent (cmds).
 *
 * Cache the RPMH request and send if the state is ACTIVE_ONLY.
 * SLEEP/WAKE_ONLY requests are not sent to the controller at
 * this time. Use rpmh_flush() to send them to the controller.
 */
static int __rpmh_write(const struct device *dev, enum rpmh_state state,
			struct rpmh_request *rpm_msg)
{
	struct rpmh_ctrlr *ctrlr = get_rpmh_ctrlr(dev);
	int ret = -EINVAL;
	struct cache_req *req;
	int i;

	/* Cache the request in our store and link the payload */
	for (i = 0; i < rpm_msg->msg.num_cmds; i++) {
		req = cache_rpm_request(ctrlr, state, &rpm_msg->msg.cmds[i]);
		if (IS_ERR(req))
			return PTR_ERR(req);
	}

	if (state == RPMH_ACTIVE_ONLY_STATE) {
		ret = rpmh_rsc_send_data(ctrlr_to_drv(ctrlr), &rpm_msg->msg);
	} else {
		/* Clean up our call by spoofing tx_done */
		ret = 0;
		rpmh_tx_done(&rpm_msg->msg);
	}

	return ret;
}

static int __fill_rpmh_msg(struct rpmh_request *req, enum rpmh_state state,
		const struct tcs_cmd *cmd, u32 n)
{
	if (!cmd || !n || n > MAX_RPMH_PAYLOAD)
		return -EINVAL;

	memcpy(req->cmd, cmd, n * sizeof(*cmd));

	req->msg.state = state;
	req->msg.cmds = req->cmd;
	req->msg.num_cmds = n;

	return 0;
}

/**
 * rpmh_write_async: Write a set of RPMH commands
 *
 * @dev: The device making the request
 * @state: Active/sleep set
 * @cmd: The payload data
 * @n: The number of elements in payload
 *
 * Write a set of RPMH commands, the order of commands is maintained
 * and will be sent as a single shot.
 */
int rpmh_write_async(const struct device *dev, enum rpmh_state state,
		     const struct tcs_cmd *cmd, u32 n)
{
	struct rpmh_request *rpm_msg;
	int ret;

#ifdef CONFIG_TB_J706F_TOUCH_RPMH_RAM
	if (!cmd || n != 1 || state != RPMH_WAKE_ONLY_STATE)
		return xo_block();
#endif
	rpm_msg = kzalloc(sizeof(*rpm_msg), GFP_ATOMIC);
	if (!rpm_msg)
		return -ENOMEM;
	rpm_msg->needs_free = true;

	ret = __fill_rpmh_msg(rpm_msg, state, cmd, n);
	if (ret) {
		kfree(rpm_msg);
		return ret;
	}

#ifdef CONFIG_TB_J706F_TOUCH_RPMH_RAM
	if (!xo_allow(dev, state, rpm_msg)) {
		kfree(rpm_msg);
		return xo_block();
	}
	ret = __rpmh_write(dev, state, rpm_msg);
	if (ret) {
		kfree(rpm_msg);
		xo_block();
		return ret;
	}
	atomic_set_release(&xo.phase, XO_CACHED);
	return 0;
#else
	return __rpmh_write(dev, state, rpm_msg);
#endif
}
EXPORT_SYMBOL_GPL(rpmh_write_async);

/**
 * rpmh_write: Write a set of RPMH commands and block until response
 *
 * @dev: The device making the request
 * @state: Active/sleep set
 * @cmd: The payload data
 * @n: The number of elements in @cmd
 *
 * May sleep. Do not call from atomic contexts.
 */
int rpmh_write(const struct device *dev, enum rpmh_state state,
	       const struct tcs_cmd *cmd, u32 n)
{
#ifdef CONFIG_TB_J706F_TOUCH_RPMH_RAM
	static DECLARE_COMPLETION(compl);
#else
	DECLARE_COMPLETION_ONSTACK(compl);
#endif
	DEFINE_RPMH_MSG_ONSTACK(dev, state, &compl, rpm_msg);
	int ret;

#ifdef CONFIG_TB_J706F_TOUCH_RPMH_RAM
	if (!cmd || n != 1 || state != RPMH_ACTIVE_ONLY_STATE)
		return xo_block();
#endif
	ret = __fill_rpmh_msg(&rpm_msg, state, cmd, n);
	if (ret)
		return ret;

#ifdef CONFIG_TB_J706F_TOUCH_RPMH_RAM
	if (!xo_allow(dev, state, &rpm_msg))
		return xo_block();
	ret = __rpmh_write(dev, state, &xo.active);
	if (ret)
		xo_block();
#else
	ret = __rpmh_write(dev, state, &rpm_msg);
#endif
	if (ret)
		return ret;

	ret = wait_for_completion_timeout(&compl, RPMH_TIMEOUT_MS);
#ifdef CONFIG_TB_J706F_TOUCH_RPMH_RAM
	if (ret > 0)
		atomic_set_release(&xo.phase, XO_DONE);
	else
		xo_block();
#endif
	WARN_ON(!ret);
	return (ret > 0) ? 0 : -ETIMEDOUT;
}
EXPORT_SYMBOL_GPL(rpmh_write);

static void cache_batch(struct rpmh_ctrlr *ctrlr, struct batch_cache_req *req)
{
	unsigned long flags;

	spin_lock_irqsave(&ctrlr->cache_lock, flags);
	list_add_tail(&req->list, &ctrlr->batch_cache);
	ctrlr->dirty = true;
	spin_unlock_irqrestore(&ctrlr->cache_lock, flags);
}

static int flush_batch(struct rpmh_ctrlr *ctrlr)
{
	struct batch_cache_req *req;
	const struct rpmh_request *rpm_msg;
	int ret = 0;
	int i;

	/* Send Sleep/Wake requests to the controller, expect no response */
	list_for_each_entry(req, &ctrlr->batch_cache, list) {
		for (i = 0; i < req->count; i++) {
			rpm_msg = req->rpm_msgs + i;
			ret = rpmh_rsc_write_ctrl_data(ctrlr_to_drv(ctrlr),
						       &rpm_msg->msg);
			if (ret)
				break;
		}
	}

	return ret;
}

/**
 * rpmh_write_batch: Write multiple sets of RPMH commands and wait for the
 * batch to finish.
 *
 * @dev: the device making the request
 * @state: Active/sleep set
 * @cmd: The payload data
 * @n: The array of count of elements in each batch, 0 terminated.
 *
 * Write a request to the RSC controller without caching. If the request
 * state is ACTIVE, then the requests are treated as completion request
 * and sent to the controller immediately. The function waits until all the
 * commands are complete. If the request was to SLEEP or WAKE_ONLY, then the
 * request is sent as fire-n-forget and no ack is expected.
 *
 * May sleep. Do not call from atomic contexts for ACTIVE_ONLY requests.
 */
int rpmh_write_batch(const struct device *dev, enum rpmh_state state,
		     const struct tcs_cmd *cmd, u32 *n)
{
	struct batch_cache_req *req;
	struct rpmh_request *rpm_msgs;
	struct completion *compls;
	struct rpmh_ctrlr *ctrlr;
	unsigned long time_left;
	int count = 0;
	int ret, i;
	void *ptr;

#ifdef CONFIG_TB_J706F_TOUCH_RPMH_RAM
	return xo_block();
#endif
	ctrlr = get_rpmh_ctrlr(dev);
	if (!cmd || !n)
		return -EINVAL;

	while (n[count] > 0)
		count++;
	if (!count)
		return -EINVAL;

	ptr = kzalloc(sizeof(*req) +
		      count * (sizeof(req->rpm_msgs[0]) + sizeof(*compls)),
		      GFP_ATOMIC);
	if (!ptr)
		return -ENOMEM;

	req = ptr;
	compls = ptr + sizeof(*req) + count * sizeof(*rpm_msgs);

	req->count = count;
	rpm_msgs = req->rpm_msgs;

	for (i = 0; i < count; i++) {
		__fill_rpmh_msg(rpm_msgs + i, state, cmd, n[i]);
		cmd += n[i];
	}

	if (state != RPMH_ACTIVE_ONLY_STATE) {
		cache_batch(ctrlr, req);
		return 0;
	}

	for (i = 0; i < count; i++) {
		struct completion *compl = &compls[i];

		init_completion(compl);
		rpm_msgs[i].completion = compl;
		ret = rpmh_rsc_send_data(ctrlr_to_drv(ctrlr), &rpm_msgs[i].msg);
		if (ret) {
			pr_err("Error(%d) sending RPMH message addr=%#x\n",
			       ret, rpm_msgs[i].msg.cmds[0].addr);
			break;
		}
	}

	time_left = RPMH_TIMEOUT_MS;
	while (i--) {
		time_left = wait_for_completion_timeout(&compls[i], time_left);
		if (!time_left) {
			/*
			 * Better hope they never finish because they'll signal
			 * the completion that we're going to free once
			 * we've returned from this function.
			 */
			WARN_ON(1);
			ret = -ETIMEDOUT;
			goto exit;
		}
	}

exit:
	kfree(ptr);

	return ret;
}
EXPORT_SYMBOL_GPL(rpmh_write_batch);

static int is_req_valid(struct cache_req *req)
{
	return (req->sleep_val != UINT_MAX &&
		req->wake_val != UINT_MAX &&
		req->sleep_val != req->wake_val);
}

static int send_single(struct rpmh_ctrlr *ctrlr, enum rpmh_state state,
		       u32 addr, u32 data)
{
	DEFINE_RPMH_MSG_ONSTACK(NULL, state, NULL, rpm_msg);

	/* Wake sets are always complete and sleep sets are not */
	rpm_msg.msg.wait_for_compl = (state == RPMH_WAKE_ONLY_STATE);
	rpm_msg.cmd[0].addr = addr;
	rpm_msg.cmd[0].data = data;
	rpm_msg.msg.num_cmds = 1;

	return rpmh_rsc_write_ctrl_data(ctrlr_to_drv(ctrlr), &rpm_msg.msg);
}

/**
 * rpmh_flush() - Flushes the buffered sleep and wake sets to TCSes
 *
 * @ctrlr: Controller making request to flush cached data
 *
 * Return:
 * * 0          - Success
 * * Error code - Otherwise
 */
int rpmh_flush(struct rpmh_ctrlr *ctrlr)
{
	struct cache_req *p;
	int ret = 0;

#ifdef CONFIG_TB_J706F_TOUCH_RPMH_RAM
	return xo_block();
#endif
	lockdep_assert_irqs_disabled();

	/*
	 * Currently rpmh_flush() is only called when we think we're running
	 * on the last processor.  If the lock is busy it means another
	 * processor is up and it's better to abort than spin.
	 */
	if (!spin_trylock(&ctrlr->cache_lock))
		return -EBUSY;

	if (!ctrlr->dirty) {
		pr_debug("Skipping flush, TCS has latest data.\n");
		goto write_next_wakeup;
	}

	/* Invalidate the TCSes first to avoid stale data */
	rpmh_rsc_invalidate(ctrlr_to_drv(ctrlr));

	/* First flush the cached batch requests */
	ret = flush_batch(ctrlr);
	if (ret)
		goto exit;

	list_for_each_entry(p, &ctrlr->cache, list) {
		if (!is_req_valid(p)) {
			pr_debug("%s: skipping RPMH req: a:%#x s:%#x w:%#x",
				 __func__, p->addr, p->sleep_val, p->wake_val);
			continue;
		}
		ret = send_single(ctrlr, RPMH_SLEEP_STATE, p->addr,
				  p->sleep_val);
		if (ret)
			goto exit;
		ret = send_single(ctrlr, RPMH_WAKE_ONLY_STATE, p->addr,
				  p->wake_val);
		if (ret)
			goto exit;
	}

	ctrlr->dirty = false;

write_next_wakeup:
	rpmh_rsc_write_next_wakeup(ctrlr_to_drv(ctrlr));
exit:
	spin_unlock(&ctrlr->cache_lock);
	return ret;
}

/**
 * rpmh_invalidate: Invalidate sleep and wake sets in batch_cache
 *
 * @dev: The device making the request
 *
 * Invalidate the sleep and wake values in batch_cache.
 */
void rpmh_invalidate(const struct device *dev)
{
	struct rpmh_ctrlr *ctrlr;
	struct batch_cache_req *req, *tmp;
	unsigned long flags;

#ifdef CONFIG_TB_J706F_TOUCH_RPMH_RAM
	xo_block();
	return;
#endif
	ctrlr = get_rpmh_ctrlr(dev);
	spin_lock_irqsave(&ctrlr->cache_lock, flags);
	list_for_each_entry_safe(req, tmp, &ctrlr->batch_cache, list)
		kfree(req);
	INIT_LIST_HEAD(&ctrlr->batch_cache);
	ctrlr->dirty = true;
	spin_unlock_irqrestore(&ctrlr->cache_lock, flags);
}
EXPORT_SYMBOL_GPL(rpmh_invalidate);

#ifdef CONFIG_TB_J706F_TOUCH_VOTES_RAM
#include <soc/qcom/j706f-vote-cache.h>

static const char * const vote_resources[] = { "bobc1", "ldoc7", "ldoc11" };

/* The private cache has keys for individual register offsets. A batch,
 * headroom word, duplicate or unknown client invalidates this observation.
 */
static int j706f_vote_scan(struct rpmh_ctrlr *ctrlr, const u32 *base,
			   struct j706f_vote_cache *s)
{
	const struct cache_req *req;
	bool clock = false;
	u32 seen = 0;

	lockdep_assert_held(&ctrlr->cache_lock);
	if (ctrlr->dirty || !list_empty(&ctrlr->batch_cache))
		return -EBUSY;
	list_for_each_entry(req, &ctrlr->cache, list) {
		unsigned int i;
		u32 bit, offset = req->addr & 15;

		if (req->addr == xo.addr) {
			if (clock || req->sleep_val != UINT_MAX || req->wake_val != 3)
				return -ESTALE;
			clock = true;
			continue;
		}
		for (i = 0; i < ARRAY_SIZE(vote_resources); i++)
			if (req->addr - offset == base[i])
				break;
		if (i == ARRAY_SIZE(vote_resources) || offset > 8 || (offset & 3))
			return -ESTALE;
		bit = BIT(3 * i + offset / 4);
		if ((seen & bit) || (req->sleep_val == UINT_MAX && req->wake_val == UINT_MAX))
			return -ESTALE;
		seen |= bit;
		if (req->sleep_val != UINT_MAX)
			s->sleep |= bit;
		if (req->wake_val != UINT_MAX)
			s->wake |= bit;
	}
	return clock ? 0 : -ESTALE;
}

int j706f_vote_cache_observe(struct j706f_vote_cache *s)
{
	struct j706f_vote_cache sample = {};
	u32 base[ARRAY_SIZE(vote_resources)];
	struct platform_device *pdev;
	struct rsc_drv *drv;
	unsigned long flags;
	unsigned int i, j;
	int ret = -ESTALE;

	if (!s)
		return -EINVAL;
	*s = (struct j706f_vote_cache){};
	if (!of_machine_is_compatible("lenovo,tb-j706f-touch-votes"))
		return -ENODEV;
	pdev = xo_clock();
	if (!pdev)
		return -ENODEV;
	device_lock(&pdev->dev);
	if (atomic_read_acquire(&xo.phase) != XO_DONE || xo.clock != &pdev->dev ||
	    !device_is_bound(&pdev->dev) || !xo_source(&pdev->dev))
		goto out;
	drv = dev_get_drvdata(pdev->dev.parent);
	if (!drv || drv != xo.drv || drv->dev != pdev->dev.parent || drv->id != 2 ||
	    drv->ver.major != 1 || drv->ver.minor != 1 ||
	    xo.addr >> 16 != CMD_DB_HW_ARC || xo.addr != cmd_db_read_addr("xo.lvl") ||
	    cmd_db_read_slave_id("xo.lvl") != CMD_DB_HW_ARC ||
	    xo.active.msg.state != RPMH_ACTIVE_ONLY_STATE || !xo.active.msg.wait_for_compl ||
	    xo.active.msg.num_cmds != 1 || xo.active.msg.cmds != xo.active.cmd ||
	    xo.active.cmd[0].addr != xo.addr || xo.active.cmd[0].data != 3 || xo.active.cmd[0].wait)
		goto out;
	for (i = 0; i < ARRAY_SIZE(base); i++) {
		const char *name = vote_resources[i];

		base[i] = cmd_db_read_addr(name);
		if (base[i] >> 16 != CMD_DB_HW_VRM || (base[i] & 15) ||
		    cmd_db_read_slave_id(name) != CMD_DB_HW_VRM)
			goto out;
		for (j = 0; j < i; j++)
			if (base[i] == base[j])
				goto out;
		sample.resources |= BIT(i);
	}
	spin_lock_irqsave(&drv->client.cache_lock, flags);
	ret = j706f_vote_scan(&drv->client, base, &sample);
	spin_unlock_irqrestore(&drv->client.cache_lock, flags);
	/*
	 * The only ACTIVE submission was XO. The cache holds no ACTIVE
	 * history and DRV2 has no supported passive VRM readback here.
	 * Both evidence masks stay empty regardless of any WAKE values.
	 */
	if (READ_ONCE(xo.blocked) || !j706f_rsc_verified(drv->dev))
		ret = -EPERM;
	if (!ret)
		*s = sample;
out:
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
	return ret;
}
#endif /* CONFIG_TB_J706F_TOUCH_VOTES_RAM */
