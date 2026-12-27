/*
 * dbmdx-snd-codec.c -- DBMDX ASoC platform driver
 *
 * Copyright (C) 2014 DSP Group
 *
 * This software is licensed under the terms of the GNU General Public
 * License version 2, as published by the Free Software Foundation, and
 * may be copied, distributed, and modified under those terms.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#define DEBUG
#include <linux/workqueue.h>
#include <linux/msm_drm_notify.h>
#include <sound/core.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/initval.h>
#include <sound/tlv.h>
#include "dbmdx-interface.h"
#ifdef DBMDX_VA_VE_SUPPORT
#include "dbmdx-usecase-config-def.h"
#endif

#define MAX_SUPPORTED_CHANNELS			2

struct snd_dbmdx_runtime_data {
	struct dbmdx_private *p;
	struct delayed_work capture_work;
	struct workqueue_struct *dbmdx_pcm_workq;
	bool capture_in_progress;
	bool capture_requested;
	bool stop_pending;
	bool stop_retried;
	bool running;
	bool resetting;
	bool replayed;
	bool display_registered;
	bool hal_went_off;
	bool panel_blanked;
	bool panel_resumed;
	bool start_after_resume;
	unsigned int generation;
	unsigned int last_usecase;
	unsigned int starts;
	unsigned int stops;
	unsigned int start_failures;
	unsigned int stop_failures;
	unsigned int skipped;
	int last_err;
};

static struct snd_dbmdx_runtime_data g_runtime_data;
static DEFINE_SPINLOCK(dbmdx_pcm_lock);

/*
 * ROW sometimes idles the DSP at display timeout and omits Screen Status
 * on wake. Only a completed primary panel power cycle can corroborate a
 * stale HAL off state. Never start work or change the mixer from DRM.
 */
#if IS_ENABLED(CONFIG_TB_J706F_AUDIO) && IS_REACHABLE(CONFIG_DRM_MSM)
static int dbmdx_display_event(struct notifier_block *nb, unsigned long event,
			       void *data)
{
	const struct msm_drm_notifier *ev = data;
	struct snd_dbmdx_runtime_data *r = &g_runtime_data;
	unsigned long flags;
	const int *blank;

	if (!ev || ev->id != MSM_DRM_PRIMARY_DISPLAY || !ev->data)
		return NOTIFY_DONE;

	blank = ev->data;
	spin_lock_irqsave(&dbmdx_pcm_lock, flags);
	if (event == MSM_DRM_EARLY_EVENT_BLANK &&
	    *blank == MSM_DRM_BLANK_POWERDOWN) {
		r->panel_blanked = true;
		r->panel_resumed = false;
		r->start_after_resume = false;
	} else if (event == MSM_DRM_EVENT_BLANK &&
		   *blank == MSM_DRM_BLANK_UNBLANK && r->panel_blanked) {
		r->panel_blanked = false;
		r->panel_resumed = r->hal_went_off;
	}
	spin_unlock_irqrestore(&dbmdx_pcm_lock, flags);
	return NOTIFY_DONE;
}

static struct notifier_block dbmdx_display_notifier = {
	.notifier_call = dbmdx_display_event,
};
#endif

void dbmdx_pcm_set_screen(struct dbmdx_private *p, unsigned int value)
{
	struct snd_dbmdx_runtime_data *r = &g_runtime_data;
	unsigned long flags;

	spin_lock_irqsave(&dbmdx_pcm_lock, flags);
	if (r->p == p) {
		if (value)
			r->hal_went_off = false;
		else if (READ_ONCE(p->screen_status))
			r->hal_went_off = true;
		/* A new HAL report supersedes any earlier unblank. */
		r->panel_resumed = false;
		r->start_after_resume = false;
	}
	WRITE_ONCE(p->screen_status, value);
	spin_unlock_irqrestore(&dbmdx_pcm_lock, flags);
}

static bool dbmdx_capture_disabled(struct dbmdx_private *p)
{
	return READ_ONCE(p->pdata->alsa_streaming_options) &
		DBMDX_ALSA_STREAMING_DISABLED;
}

/*
 * Called with p_lock held. A reset has stopped the old stream, including
 * any transition in flight. Never wait for the worker here: its own
 * attempt to load a default usecase may be what triggered recovery.
 */
void dbmdx_pcm_firmware_change(struct dbmdx_private *p, bool ready)
{
	struct snd_dbmdx_runtime_data *r = &g_runtime_data;
	unsigned long flags;

	spin_lock_irqsave(&dbmdx_pcm_lock, flags);
	if (!r->dbmdx_pcm_workq || r->p != p)
		goto out;

	if (!ready) {
		r->generation++;
		/* An independent reset gets its own replay. */
		if (current_work() != &r->capture_work.work)
			r->replayed = false;
		r->resetting = true;
		r->capture_in_progress = false;
		r->stop_pending = false;
		r->stop_retried = false;
	} else if (r->resetting) {
		r->resetting = false;
		if (!r->capture_requested)
			goto out;
		if (r->replayed) {
			/* Don't loop if loading the usecase keeps resetting. */
			if (!delayed_work_pending(&r->capture_work))
				r->capture_requested = false;
			goto out;
		}
		r->replayed = true;
		queue_delayed_work(r->dbmdx_pcm_workq, &r->capture_work,
				   msecs_to_jiffies(100));
	}
out:
	spin_unlock_irqrestore(&dbmdx_pcm_lock, flags);
}

#ifdef DBMDX_I2S_BUFFERING_SUPPORTED
/* Called under p_lock, in the same lock order as firmware change. */
static bool dbmdx_screen_allows_start(struct dbmdx_private *p)
{
	struct snd_dbmdx_runtime_data *r = &g_runtime_data;
	unsigned long flags;
	bool on;

	spin_lock_irqsave(&dbmdx_pcm_lock, flags);
	on = READ_ONCE(p->screen_status) ||
	     (r->p == p && r->dbmdx_pcm_workq && !r->resetting &&
	      r->capture_requested && r->start_after_resume);
	spin_unlock_irqrestore(&dbmdx_pcm_lock, flags);
	return on;
}
#endif

static int start_usecase_streaming(struct dbmdx_private *p, unsigned int *id,
				   unsigned int generation)
{
#ifdef DBMDX_I2S_BUFFERING_SUPPORTED
	struct usecase_config *uc;
	int mode = DBMDX_BUFFERING;
	int ret;

	if (!p || !READ_ONCE(p->device_ready))
		return -EAGAIN;

	WRITE_ONCE(p->va_flags.buffering, 0);
	flush_work(&p->sv_work);

	p->lock(p);
	if (!p->device_ready || generation != g_runtime_data.generation ||
	    dbmdx_capture_disabled(p)) {
		ret = -EAGAIN;
		goto out;
	}
	uc = p->va_ve_flags.cur_usecase;
	/* Leave the idle DSP asleep if the display is already off. */
	if (!uc && !dbmdx_screen_allows_start(p)) {
		ret = DBMDX_CAPTURE_SKIPPED;
		goto out;
	}
	if (!uc || !uc->usecase_supports_i2s_buffering) {
		if (!p->pdata->default_streaming_usecase ||
		    !(p->pdata->alsa_streaming_options &
		      DBMDX_ALSA_STREAMING_SET_DEFAULT_USECASE)) {
			ret = -EAGAIN;
			goto out;
		}

		p->unlock(p);
		ret = dbmdx_set_va_usecase_name(p,
				p->pdata->default_streaming_usecase);
		if (ret)
			return ret;
		p->lock(p);
		uc = p->va_ve_flags.cur_usecase;
	}

	ret = dbmdx_set_power_mode(p, DBMDX_PM_ACTIVE);
	if (ret)
		goto out;
	if (!p->device_ready || generation != g_runtime_data.generation ||
	    dbmdx_capture_disabled(p) || !uc ||
	    uc != p->va_ve_flags.cur_usecase ||
	    !uc->usecase_supports_i2s_buffering) {
		ret = -EAGAIN;
		goto out;
	}
	*id = uc->id;
	if (p->pdata->alsa_streaming_options &
	    DBMDX_ALSA_STREAMING_BUFFERING_WITH_HISTORY)
		mode |= DBMDX_BUFFERING_WITH_BACKLOG_MASK;
	ret = dbmdx_set_usecase_mode(p, mode);
out:
	p->unlock(p);
	return ret;
#else
	return DBMDX_CAPTURE_SKIPPED;
#endif
}

static int stop_usecase_streaming(struct dbmdx_private *p, unsigned int id,
				  unsigned int generation)
{
#ifdef DBMDX_I2S_BUFFERING_SUPPORTED
	int ret;

	if (!p || !READ_ONCE(p->device_ready))
		return -EAGAIN;

	p->lock(p);
	if (!p->va_ve_flags.cur_usecase)
		goto finish;
	if (generation != g_runtime_data.generation ||
	    p->va_ve_flags.cur_usecase->id != id ||
	    p->va_ve_flags.usecase_mode != DBMDX_BUFFERING) {
		p->unlock(p);
		return DBMDX_CAPTURE_SKIPPED;
	}
	p->va_flags.buffering = 0;
	p->unlock(p);
	flush_work(&p->sv_work);

	p->lock(p);
finish:
	if (generation == g_runtime_data.generation)
		ret = dbmdx_finish_i2s_capture(p, id);
	else
		ret = DBMDX_CAPTURE_SKIPPED;
	p->unlock(p);
	return ret;
#else
	return DBMDX_CAPTURE_SKIPPED;
#endif
}

/*
 * A single work item serializes DSP transitions. Keep an explicit stop
 * across a rapid restart of an active stream. If the first start has not
 * run yet, only the final requested state needs to reach the DSP.
 */
static void dbmdx_pcm_capture_work(struct work_struct *work)
{
	struct snd_dbmdx_runtime_data *prtd =
		container_of(work, struct snd_dbmdx_runtime_data,
			     capture_work.work);
	unsigned long flags;
	unsigned int id, generation;
	bool start, stop;
	int ret;

	spin_lock_irqsave(&dbmdx_pcm_lock, flags);
	if (!prtd->dbmdx_pcm_workq || prtd->resetting)
		goto out;
	generation = prtd->generation;
	start = prtd->capture_requested && !prtd->capture_in_progress;
	stop = prtd->stop_pending && prtd->capture_in_progress;
	prtd->stop_pending = false;
	if (!start && !stop)
		goto out;
	prtd->running = true;
	id = start ? 0 : prtd->last_usecase;
	spin_unlock_irqrestore(&dbmdx_pcm_lock, flags);

	if (stop)
		ret = stop_usecase_streaming(prtd->p, id, generation);
	else
		ret = start_usecase_streaming(prtd->p, &id, generation);
	if (ret < 0)
		dev_err(prtd->p->dev, "capture %s failed: %d\n",
			stop ? "stop" : "start", ret);

	spin_lock_irqsave(&dbmdx_pcm_lock, flags);
	prtd->running = false;
	if (generation != prtd->generation)
		goto out;
	prtd->last_err = ret < 0 ? ret : 0;
	if (ret < 0) {
		if (stop)
			prtd->stop_failures++;
		else
			prtd->start_failures++;
	} else if (ret == DBMDX_CAPTURE_SKIPPED) {
		prtd->skipped++;
		prtd->capture_in_progress = false;
	} else if (start) {
		prtd->last_usecase = id;
		prtd->replayed = false;
		prtd->capture_in_progress = true;
		prtd->starts++;
	} else {
		prtd->capture_in_progress = false;
		prtd->stops++;
	}

	if (prtd->dbmdx_pcm_workq && stop) {
		if (ret < 0)
			prtd->stop_pending = true;
		/* Retry a failed stop once, even if no restart is queued. */
		if ((ret < 0 && !prtd->stop_retried) ||
		    (ret >= 0 && prtd->capture_requested)) {
			prtd->stop_retried = ret < 0;
			queue_delayed_work(prtd->dbmdx_pcm_workq,
					   &prtd->capture_work,
					   msecs_to_jiffies(100));
		}
	}
out:
	spin_unlock_irqrestore(&dbmdx_pcm_lock, flags);
}

static int dbmdx_pcm_trigger(struct snd_pcm_substream *substream, int cmd,
			     struct snd_soc_dai *dai)
{
	struct snd_dbmdx_runtime_data *prtd = &g_runtime_data;
	struct dbmdx_private *p;
	unsigned long flags;
	int ret = 0;

	if (substream->stream != SNDRV_PCM_STREAM_CAPTURE)
		return 0;
	if (cmd != SNDRV_PCM_TRIGGER_START && cmd != SNDRV_PCM_TRIGGER_STOP)
		return -EINVAL;

	spin_lock_irqsave(&dbmdx_pcm_lock, flags);
	p = prtd->p;
	if (!prtd->dbmdx_pcm_workq || !p) {
		ret = -EAGAIN;
		goto out;
	}
	if (cmd == SNDRV_PCM_TRIGGER_START &&
	    (prtd->resetting || !READ_ONCE(p->device_ready))) {
		ret = -EAGAIN;
		goto out;
	}
	if (cmd == SNDRV_PCM_TRIGGER_START && dbmdx_capture_disabled(p)) {
		ret = -EINVAL;
		goto out;
	}

	prtd->capture_requested = cmd == SNDRV_PCM_TRIGGER_START;
	/* A START made before unblank cannot inherit it later. */
	prtd->start_after_resume = prtd->capture_requested &&
				   prtd->panel_resumed;
	prtd->stop_retried = false;
	prtd->replayed = false;
	/* STOP also cancels a replay while the firmware is unavailable. */
	if (prtd->resetting)
		goto out;
	if (!prtd->capture_requested)
		prtd->stop_pending = true;
	/* An already pending worker will observe the new request. */
	queue_delayed_work(prtd->dbmdx_pcm_workq, &prtd->capture_work,
			   prtd->running ? msecs_to_jiffies(100) : 0);
out:
	spin_unlock_irqrestore(&dbmdx_pcm_lock, flags);
	return ret;
}

static struct snd_soc_codec_driver soc_codec_dev_dbmdx = {
	.probe   = dbmdx_dev_probe,
	.remove  = dbmdx_dev_remove,
};

static struct snd_soc_dai_ops dbmdx_dai_ops = {
	.trigger		= dbmdx_pcm_trigger,
};


/* DBMDX codec DAI: */
static struct snd_soc_dai_driver dbmdx_codec_dai = {
		.name = "DBMDX_i2s_codec",
		.playback = {
			.channels_min	= 2,
			.channels_max	= MAX_SUPPORTED_CHANNELS,
			.rates		=
					SNDRV_PCM_RATE_16000 |
					SNDRV_PCM_RATE_32000 |
					SNDRV_PCM_RATE_48000,
			.formats	= SNDRV_PCM_FMTBIT_S32_LE |
					SNDRV_PCM_FMTBIT_S16_LE,
		},
		.capture = {
			.channels_min	= 2,
			.channels_max	= MAX_SUPPORTED_CHANNELS,
			.rates		=
					SNDRV_PCM_RATE_16000 |
					SNDRV_PCM_RATE_32000 |
					SNDRV_PCM_RATE_48000,
			.formats	= SNDRV_PCM_FMTBIT_S32_LE |
					SNDRV_PCM_FMTBIT_S16_LE,
		},
		.ops = &dbmdx_dai_ops,
};

int dbmdx_snd_init(struct dbmdx_private *p)
{
	struct snd_dbmdx_runtime_data *prtd = &g_runtime_data;
	struct workqueue_struct *wq;
	unsigned long flags;
	int ret;

	wq = create_workqueue("dbmdx-pcm-wq");
	if (!wq)
		return -ENOMEM;

	spin_lock_irqsave(&dbmdx_pcm_lock, flags);
	if (prtd->p) {
		spin_unlock_irqrestore(&dbmdx_pcm_lock, flags);
		destroy_workqueue(wq);
		return -EBUSY;
	}
	memset(prtd, 0, sizeof(*prtd));
	prtd->p = p;
	INIT_DELAYED_WORK(&prtd->capture_work, dbmdx_pcm_capture_work);
	spin_unlock_irqrestore(&dbmdx_pcm_lock, flags);

	ret = snd_soc_register_codec(p->dev, &soc_codec_dev_dbmdx,
				     &dbmdx_codec_dai, 1);
	spin_lock_irqsave(&dbmdx_pcm_lock, flags);
	if (ret)
		prtd->p = NULL;
	else
		prtd->dbmdx_pcm_workq = wq;
	spin_unlock_irqrestore(&dbmdx_pcm_lock, flags);
	if (ret) {
		destroy_workqueue(wq);
		return ret;
	}

#if IS_ENABLED(CONFIG_TB_J706F_AUDIO) && IS_REACHABLE(CONFIG_DRM_MSM)
	if (!msm_drm_register_client(&dbmdx_display_notifier))
		prtd->display_registered = true;
	else
		dev_warn(p->dev, "Using only HAL screen notifications\n");
#endif
	return 0;
}

void dbmdx_snd_deinit(struct dbmdx_private *p)
{
	struct snd_dbmdx_runtime_data *prtd = &g_runtime_data;
	struct workqueue_struct *wq;
	unsigned long flags;

	/* Close the trigger path before draining any delayed commands. */
	spin_lock_irqsave(&dbmdx_pcm_lock, flags);
	wq = prtd->dbmdx_pcm_workq;
	if (!wq || prtd->p != p) {
		spin_unlock_irqrestore(&dbmdx_pcm_lock, flags);
		return;
	}
	prtd->dbmdx_pcm_workq = NULL;
	prtd->capture_requested = false;
	prtd->stop_pending = false;
	prtd->stop_retried = false;
	spin_unlock_irqrestore(&dbmdx_pcm_lock, flags);

#if IS_ENABLED(CONFIG_TB_J706F_AUDIO) && IS_REACHABLE(CONFIG_DRM_MSM)
	if (prtd->display_registered)
		msm_drm_unregister_client(&dbmdx_display_notifier);
#endif

	/* Both codecs share dev. ASoC unregisters the newest codec first. */
	snd_soc_unregister_codec(p->dev);
	cancel_delayed_work_sync(&prtd->capture_work);
	if (prtd->capture_in_progress)
		stop_usecase_streaming(p, prtd->last_usecase, prtd->generation);
	destroy_workqueue(wq);
	spin_lock_irqsave(&dbmdx_pcm_lock, flags);
	prtd->capture_in_progress = false;
	prtd->p = NULL;
	spin_unlock_irqrestore(&dbmdx_pcm_lock, flags);
}
