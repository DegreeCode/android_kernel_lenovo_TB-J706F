/* Copyright (c) 2016-2018, The Linux Foundation. All rights reserved.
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

#define pr_fmt(fmt)	"[drm:%s:%d] " fmt, __func__, __LINE__
#include <linux/sync_file.h>
#include <linux/file.h>
#include <drm/drm_atomic.h>
#include <linux/dma-fence.h>
#include "msm_drv.h"
#include "sde_kms.h"
#include "sde_fence.h"

#define TIMELINE_VAL_LENGTH		128

void *sde_sync_get(uint64_t fd)
{
	/* force signed compare, fdget accepts an int argument */
	return (signed int)fd >= 0 ? sync_file_get_fence(fd) : NULL;
}

void sde_sync_put(void *fence)
{
	if (fence)
		dma_fence_put(fence);
}

signed long sde_sync_wait(void *fnc, long timeout_ms)
{
	struct dma_fence *fence = fnc;
	int rc;
	char timeline_str[TIMELINE_VAL_LENGTH];

	if (!fence)
		return -EINVAL;
	else if (dma_fence_is_signaled(fence))
		return timeout_ms ? msecs_to_jiffies(timeout_ms) : 1;

	rc = dma_fence_wait_timeout(fence, true,
				msecs_to_jiffies(timeout_ms));
	if (!rc || (rc == -EINVAL)) {
		if (fence->ops->timeline_value_str)
			fence->ops->timeline_value_str(fence,
					timeline_str, TIMELINE_VAL_LENGTH);

		SDE_ERROR(
			"fence driver name:%s timeline name:%s seqno:0x%x timeline:%s signaled:0x%x\n",
			fence->ops->get_driver_name(fence),
			fence->ops->get_timeline_name(fence),
			fence->seqno, timeline_str,
			fence->ops->signaled ?
				fence->ops->signaled(fence) : 0xffffffff);
	}

	return rc;
}

uint32_t sde_sync_get_name_prefix(void *fence)
{
	const char *name;
	uint32_t i, prefix;
	struct dma_fence *f = fence;

	if (!fence)
		return 0;

	name = f->ops->get_driver_name(f);
	if (!name)
		return 0;

	prefix = 0x0;
	for (i = 0; i < sizeof(uint32_t) && name[i]; ++i)
		prefix = (prefix << CHAR_BIT) | name[i];

	return prefix;
}

/**
 * struct sde_fence - release/retire fence structure
 * @fence: base fence structure
 * @name: name of each fence- it is fence timeline + commit_count
 * @fence_list: list to associated this fence on timeline/context
 * @fd: fd attached to this fence - debugging purpose.
 * @submission: commit owning this fence, independent of display latency
 * @trigger: completion count required, excluding intervening aborted frames
 * @delay: extra frame intervals before the hardware releases the buffer
 * @failed: error reported by the submission owning this fence
 */
struct sde_fence {
	struct dma_fence base;
	struct sde_fence_context *ctx;
	char name[SDE_FENCE_NAME_SIZE];
	struct list_head	fence_list;
	int fd;
	u32 submission;
	u32 trigger;
	u32 delay;
	bool failed;
};

static void sde_fence_destroy(struct kref *kref)
{
	struct sde_fence_context *ctx;

	if (!kref) {
		SDE_ERROR("received invalid kref\n");
		return;
	}

	ctx = container_of(kref, struct sde_fence_context, kref);
	kfree(ctx);
}

static inline struct sde_fence *to_sde_fence(struct dma_fence *fence)
{
	return container_of(fence, struct sde_fence, base);
}

static const char *sde_fence_get_driver_name(struct dma_fence *fence)
{
	struct sde_fence *f = to_sde_fence(fence);

	return f->name;
}

static const char *sde_fence_get_timeline_name(struct dma_fence *fence)
{
	struct sde_fence *f = to_sde_fence(fence);

	return f->ctx->name;
}

static bool sde_fence_enable_signaling(struct dma_fence *fence)
{
	return true;
}

/* Only publish completion once the error status has been assigned. */
static bool sde_fence_signaled(struct dma_fence *fence)
{
	return test_bit(DMA_FENCE_FLAG_SIGNALED_BIT, &fence->flags);
}

static void sde_fence_release(struct dma_fence *fence)
{
	struct sde_fence *f;

	if (fence) {
		f = to_sde_fence(fence);
		kref_put(&f->ctx->kref, sde_fence_destroy);
		kfree(f);
	}
}

static void sde_fence_value_str(struct dma_fence *fence, char *str, int size)
{
	if (!fence || !str)
		return;

	snprintf(str, size, "%d", fence->seqno);
}

static void sde_fence_timeline_value_str(struct dma_fence *fence, char *str,
		int size)
{
	struct sde_fence *f = to_sde_fence(fence);

	if (!fence || !f->ctx || !str)
		return;

	snprintf(str, size, "%d", f->ctx->done_count);
}

static struct dma_fence_ops sde_fence_ops = {
	.get_driver_name = sde_fence_get_driver_name,
	.get_timeline_name = sde_fence_get_timeline_name,
	.enable_signaling = sde_fence_enable_signaling,
	.signaled = sde_fence_signaled,
	.wait = dma_fence_default_wait,
	.release = sde_fence_release,
	.fence_value_str = sde_fence_value_str,
	.timeline_value_str = sde_fence_timeline_value_str,
};

/*
 * A property can be set before validation or during a TEST_ONLY ioctl.
 * Keep only a request until the complete routing and mode are known.
 */
struct sde_fence_request {
	struct list_head node;
	struct sde_fence_context *ctx;
	struct drm_crtc *crtc;
	struct drm_connector_state *conn;
	u64 __user *ptr;
	struct sde_fence *fence;
	struct sync_file *file;
};

int sde_fence_queue_request(struct drm_atomic_state *state,
			    struct sde_fence_context *ctx,
			    struct drm_crtc *crtc,
			    struct drm_connector_state *conn, u64 addr)
{
	struct sde_fence_request *req;
	u64 __user *ptr = (u64 __user *)(uintptr_t)addr;
	struct list_head *head;

	if (!state || !ctx)
		return -EINVAL;
	if (put_user((u64)-1, ptr))
		return -EFAULT;

	head = &to_kms_state(state)->pending_fences;
	list_for_each_entry(req, head, node) {
		if (req->ptr == ptr)
			return req->ctx == ctx ? 0 : -EINVAL;
	}

	req = kzalloc(sizeof(*req), GFP_KERNEL);
	if (!req)
		return -ENOMEM;
	req->ctx = ctx;
	req->crtc = crtc;
	req->conn = conn;
	req->ptr = ptr;
	list_add_tail(&req->node, head);

	return 0;
}

/* Clearing an uncommitted state never needs to touch userspace. */
void sde_fence_drop_requests(struct drm_atomic_state *state)
{
	struct list_head *head = &to_kms_state(state)->pending_fences;
	struct sde_fence_request *req, *next;

	list_for_each_entry_safe(req, next, head, node) {
		list_del(&req->node);
		kfree(req);
	}
}

static int sde_fence_reserve_fd(struct sde_fence_request *req)
{
	struct sde_fence_context *ctx = req->ctx;
	struct sde_fence *fc;
	int fd;

	fc = kzalloc(sizeof(*fc), GFP_KERNEL);
	if (!fc)
		return -ENOMEM;

	fd = get_unused_fd_flags(0);
	if (fd < 0) {
		kfree(fc);
		return fd;
	}

	fc->fd = fd;
	fc->ctx = ctx;
	fc->submission = READ_ONCE(ctx->commit_count) + 1;
	fc->trigger = fc->submission;
	snprintf(fc->name, sizeof(fc->name), "sde_fence:%s:%u",
		 ctx->name, fc->submission);
	/* Aborts and delayed releases may complete out of order. */
	dma_fence_init(&fc->base, &sde_fence_ops, &ctx->lock,
		       dma_fence_context_alloc(1), fc->submission);
	kref_get(&ctx->kref);
	req->file = sync_file_create(&fc->base);
	if (!req->file) {
		put_unused_fd(fd);
		dma_fence_put(&fc->base);
		return -ENOMEM;
	}

	req->fence = fc;
	return put_user((u64)fd, req->ptr);
}

int sde_fence_reserve_requests(struct drm_atomic_state *state)
{
	struct list_head *head = &to_kms_state(state)->pending_fences;
	struct sde_fence_request *req;
	struct drm_crtc_state *cs;
	struct drm_crtc *crtc;
	int ret;

	list_for_each_entry(req, head, node) {
		crtc = req->conn ? req->conn->crtc : req->crtc;
		if (!crtc)
			continue;
		cs = drm_atomic_get_new_crtc_state(state, crtc);
		if (!cs || !cs->active)
			continue;
		ret = sde_fence_reserve_fd(req);
		if (ret)
			return ret;
	}
	return 0;
}

/* Called in the submitting task before dispatch to a commit worker. */
void sde_fence_finish_requests(struct drm_atomic_state *state, bool install)
{
	struct list_head *head = &to_kms_state(state)->pending_fences;
	struct sde_fence_request *req;

	list_for_each_entry(req, head, node) {
		struct sde_fence_context *ctx = req->ctx;
		struct sde_fence *fc = req->fence;

		if (!fc)
			continue;
		if (!install) {
			if (put_user((u64)-1, req->ptr))
				SDE_DEBUG("could not reset fence pointer\n");
			put_unused_fd(fc->fd);
			fput(req->file->file);
			dma_fence_put(&fc->base);
			continue;
		}

		spin_lock(&ctx->list_lock);
		list_add_tail(&fc->fence_list, &ctx->fence_list_head);
		spin_unlock(&ctx->list_lock);
		fd_install(fc->fd, req->file->file);
	}

	sde_fence_drop_requests(state);
}

struct sde_fence_context *sde_fence_init(const char *name, uint32_t drm_id)
{
	struct sde_fence_context *ctx;

	if (!name) {
		SDE_ERROR("invalid argument(s)\n");
		return ERR_PTR(-EINVAL);
	}

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);

	if (!ctx) {
		SDE_ERROR("failed to alloc fence ctx\n");
		return ERR_PTR(-ENOMEM);
	}

	strlcpy(ctx->name, name, ARRAY_SIZE(ctx->name));
	ctx->drm_id = drm_id;
	kref_init(&ctx->kref);
	ctx->context = dma_fence_context_alloc(1);

	spin_lock_init(&ctx->lock);
	spin_lock_init(&ctx->list_lock);
	INIT_LIST_HEAD(&ctx->fence_list_head);

	return ctx;
}

void sde_fence_deinit(struct sde_fence_context *ctx)
{
	if (!ctx) {
		SDE_ERROR("invalid fence\n");
		return;
	}

	kref_put(&ctx->kref, sde_fence_destroy);
}

void sde_fence_prepare(struct sde_fence_context *ctx)
{
	unsigned long flags;

	if (!ctx) {
		SDE_ERROR("invalid argument(s), fence %pK\n", ctx);
	} else {
		spin_lock_irqsave(&ctx->lock, flags);
		++ctx->commit_count;
		spin_unlock_irqrestore(&ctx->lock, flags);
	}
}

/* Adjust only the new submission after atomic routing is known. */
void sde_fence_prepare_output(struct sde_fence_context *ctx, u32 delay)
{
	struct sde_fence *fc;
	unsigned long flags;

	if (!delay) {
		sde_fence_prepare(ctx);
		return;
	}

	spin_lock_irqsave(&ctx->lock, flags);
	++ctx->commit_count;
	spin_lock(&ctx->list_lock);
	list_for_each_entry(fc, &ctx->fence_list_head, fence_list) {
		if (fc->submission == ctx->commit_count) {
			fc->delay = delay;
			fc->trigger = fc->submission + delay;
		}
	}
	spin_unlock(&ctx->list_lock);
	spin_unlock_irqrestore(&ctx->lock, flags);
}

/*
 * Called with ctx->lock held. A subsequent ioctl can already have created
 * fences for the next submission while this commit runs on the worker.
 * Detach only completed fences so a concurrent signal cannot miss them.
 */
static void sde_fence_collect(struct sde_fence_context *ctx,
			      enum sde_fence_event event,
			      struct list_head *ready)
{
	struct sde_fence *fc, *next;

	spin_lock(&ctx->list_lock);
	list_for_each_entry_safe(fc, next, &ctx->fence_list_head, fence_list) {
		if ((s32)(fc->submission - ctx->commit_count) > 0)
			continue;

		if (event == SDE_FENCE_ABORT) {
			/*
			 * No scanout occurred. Keep older buffers until a real
			 * completion or the final hardware shutdown.
			 */
			if (fc->submission != ctx->commit_count) {
				fc->trigger++;
				continue;
			}
			fc->failed = true;
		} else if (event != SDE_FENCE_RESET_TIMELINE) {
			/*
			 * A timeout belongs to the frame being completed, not
			 * the older buffer released by this frame. Remember it
			 * until scanout or shutdown permits a safe release.
			 */
			if (event == SDE_FENCE_SIGNAL_ERROR) {
				s32 age = ctx->done_count -
					(fc->trigger - fc->delay);

				if (!age)
					fc->failed = true;
				/* Do not retire unconfirmed scanout. */
				if (age > 0 && fc->delay) {
					fc->trigger++;
					continue;
				}
			}
			if ((s32)(fc->trigger - ctx->done_count) > 0)
				continue;
		}

		list_move_tail(&fc->fence_list, ready);
	}
	spin_unlock(&ctx->list_lock);
}

static void sde_fence_complete(struct list_head *ready, ktime_t ts)
{
	struct sde_fence *fc, *next;
	unsigned long flags;

	list_for_each_entry_safe(fc, next, ready, fence_list) {
		list_del_init(&fc->fence_list);
		spin_lock_irqsave(fc->base.lock, flags);
		if (fc->failed)
			dma_fence_set_error(&fc->base, -EBUSY);
		fc->base.timestamp = ts;
		dma_fence_signal_locked(&fc->base);
		spin_unlock_irqrestore(fc->base.lock, flags);
		dma_fence_put(&fc->base);
	}
}

void sde_fence_signal(struct sde_fence_context *ctx, ktime_t ts,
		enum sde_fence_event fence_event)
{
	unsigned long flags;
	LIST_HEAD(ready);

	if (!ctx) {
		SDE_ERROR("invalid ctx, %pK\n", ctx);
		return;
	}

	spin_lock_irqsave(&ctx->lock, flags);
	if (fence_event == SDE_FENCE_RESET_TIMELINE) {
		if ((int)(ctx->done_count - ctx->commit_count) < 0) {
			SDE_ERROR(
				"timeline reset attempt! done count:%d commit:%d\n",
				ctx->done_count, ctx->commit_count);
			ctx->done_count = ctx->commit_count;
			SDE_EVT32(ctx->drm_id, ctx->done_count,
				ctx->commit_count, ktime_to_us(ts),
				fence_event, SDE_EVTLOG_FATAL);
		}
	} else if ((int)(ctx->done_count - ctx->commit_count) < 0) {
		++ctx->done_count;
		SDE_DEBUG("fence_signal:done count:%d commit count:%d\n",
					ctx->done_count, ctx->commit_count);
	} else {
		SDE_ERROR("extra signal attempt! done count:%d commit:%d\n",
					ctx->done_count, ctx->commit_count);
		SDE_EVT32(ctx->drm_id, ctx->done_count, ctx->commit_count,
			ktime_to_us(ts), fence_event, SDE_EVTLOG_FATAL);
		spin_unlock_irqrestore(&ctx->lock, flags);
		return;
	}
	sde_fence_collect(ctx, fence_event, &ready);
	spin_unlock_irqrestore(&ctx->lock, flags);

	SDE_EVT32(ctx->drm_id, ctx->done_count, ctx->commit_count,
			ktime_to_us(ts));

	sde_fence_complete(&ready, ts);
}

void sde_fence_timeline_status(struct sde_fence_context *ctx,
					struct drm_mode_object *drm_obj)
{
	char *obj_name;

	if (!ctx || !drm_obj) {
		SDE_ERROR("invalid input params\n");
		return;
	}

	switch (drm_obj->type) {
	case DRM_MODE_OBJECT_CRTC:
		obj_name = "crtc";
		break;
	case DRM_MODE_OBJECT_CONNECTOR:
		obj_name = "connector";
		break;
	default:
		obj_name = "unknown";
		break;
	}

	SDE_ERROR("drm obj:%s id:%d type:0x%x done_count:%d commit_count:%d\n",
		obj_name, drm_obj->id, drm_obj->type, ctx->done_count,
		ctx->commit_count);
}

void sde_fence_list_dump(struct dma_fence *fence, struct seq_file **s)
{
	char timeline_str[TIMELINE_VAL_LENGTH];

	if (fence->ops->timeline_value_str)
		fence->ops->timeline_value_str(fence,
		timeline_str, TIMELINE_VAL_LENGTH);

	seq_printf(*s, "fence name:%s timeline name:%s seqno:0x%x timeline:%s signaled:0x%x\n",
		fence->ops->get_driver_name(fence),
		fence->ops->get_timeline_name(fence),
		fence->seqno, timeline_str,
		fence->ops->signaled ?
		fence->ops->signaled(fence) : 0xffffffff);
}

void sde_debugfs_timeline_dump(struct sde_fence_context *ctx,
		struct drm_mode_object *drm_obj, struct seq_file **s)
{
	char *obj_name;
	struct sde_fence *fc, *next;
	struct dma_fence *fence;

	if (!ctx || !drm_obj) {
		SDE_ERROR("invalid input params\n");
		return;
	}

	switch (drm_obj->type) {
	case DRM_MODE_OBJECT_CRTC:
		obj_name = "crtc";
		break;
	case DRM_MODE_OBJECT_CONNECTOR:
		obj_name = "connector";
		break;
	default:
		obj_name = "unknown";
		break;
	}

	seq_printf(*s, "drm obj:%s id:%d type:0x%x done_count:%d commit_count:%d\n",
		obj_name, drm_obj->id, drm_obj->type, ctx->done_count,
		ctx->commit_count);

	spin_lock(&ctx->list_lock);
	list_for_each_entry_safe(fc, next, &ctx->fence_list_head, fence_list) {
		fence = &fc->base;
		sde_fence_list_dump(fence, s);
	}
	spin_unlock(&ctx->list_lock);
}
