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
};

static struct snd_dbmdx_runtime_data g_runtime_data;
static DEFINE_SPINLOCK(dbmdx_pcm_lock);

static int start_usecase_streaming(struct dbmdx_private *p)
{
#ifdef DBMDX_I2S_BUFFERING_SUPPORTED
	int ret = 0;
	struct usecase_config *cur_usecase;

	if (!p || !p->device_ready) {
		dev_err(p->dev, "%s: device not ready\n", __func__);
		return -EAGAIN;
	}

	p->va_flags.buffering = 0;
	flush_work(&p->sv_work);

	cur_usecase = p->va_ve_flags.cur_usecase;

	/* Keep an idle DSP asleep when capture starts with the screen off. */
	if (!cur_usecase && !READ_ONCE(p->screen_status))
		return 0;

	if (cur_usecase && cur_usecase->usecase_supports_i2s_buffering) {
		p->lock(p);
		dbmdx_set_power_mode(p, DBMDX_PM_ACTIVE);
		if (p->pdata->alsa_streaming_options &
			DBMDX_ALSA_STREAMING_BUFFERING_WITH_HISTORY)
			ret = dbmdx_set_usecase_mode(p,
					(DBMDX_BUFFERING_WITH_BACKLOG_MASK |
					DBMDX_BUFFERING));
		else
			ret = dbmdx_set_usecase_mode(p, DBMDX_BUFFERING);
		p->unlock(p);
		if (ret) {
			dev_err(p->dev,
				"%s: Failed to set Usecase in Buffering mode\n",
				__func__);
			return -EIO;
		}

	} else if (p->pdata->default_streaming_usecase &&
			(p->pdata->alsa_streaming_options &
			DBMDX_ALSA_STREAMING_SET_DEFAULT_USECASE)) {
		ret = dbmdx_set_va_usecase_name(p,
				p->pdata->default_streaming_usecase);
		if (ret) {
			dev_err(p->dev,
				"%s: Failed to configure streaming usecase\n",
					__func__);
			return -EIO;
		}
		p->lock(p);
		dbmdx_set_power_mode(p, DBMDX_PM_ACTIVE);
		if (p->pdata->alsa_streaming_options &
			DBMDX_ALSA_STREAMING_BUFFERING_WITH_HISTORY)
			ret = dbmdx_set_usecase_mode(p,
					(DBMDX_BUFFERING_WITH_BACKLOG_MASK |
					DBMDX_BUFFERING));
		else
			ret = dbmdx_set_usecase_mode(p, DBMDX_BUFFERING);

		p->unlock(p);
		if (ret) {
			dev_err(p->dev,
				"%s: Failed to set Buffering usecase mode\n",
				__func__);
			return -EIO;
		}

	} else {
		dev_err(p->dev,
		"%s: Usecase that supports streaming wasn't configured\n",
			__func__);
		return -EAGAIN;

	}
#endif
	return 0;
}

static int stop_usecase_streaming(struct dbmdx_private *p)
{
	int ret = 0;
#ifdef DBMDX_I2S_BUFFERING_SUPPORTED
	struct usecase_config *cur_usecase;

	if (!p || !p->device_ready) {
		dev_err(p->dev, "%s: device not ready\n", __func__);
		return -EAGAIN;
	}

	cur_usecase = p->va_ve_flags.cur_usecase;

	if (cur_usecase && p->va_ve_flags.usecase_mode == DBMDX_BUFFERING) {
		p->va_flags.buffering = 0;
		flush_work(&p->sv_work);
		if (p->pdata->alsa_streaming_options &
			DBMDX_ALSA_STREAMING_IDLE_AFTER_BUFFERING) {
			ret = dbmdx_set_va_usecase_name(p, "idle");
			if (ret) {
				dev_err(p->dev,
					"%s: Failed to set IDLE usecase\n",
					__func__);
				return -EIO;
			}
		} else {
			p->lock(p);
			dbmdx_set_power_mode(p, DBMDX_PM_ACTIVE);
			ret = dbmdx_set_usecase_mode(p, DBMDX_DETECTION);
			if (ret)
				dev_err(p->dev,
				"%s: Failed to set Usecase in Detection Mode\n",
					__func__);
			p->unlock(p);
		}
	}
#endif
	return ret;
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
	bool start, stop;
	int ret = 0;

	spin_lock_irqsave(&dbmdx_pcm_lock, flags);
	if (!prtd->dbmdx_pcm_workq) {
		spin_unlock_irqrestore(&dbmdx_pcm_lock, flags);
		return;
	}
	prtd->running = true;
	start = prtd->capture_requested;
	stop = prtd->stop_pending && prtd->capture_in_progress;
	prtd->stop_pending = false;
	spin_unlock_irqrestore(&dbmdx_pcm_lock, flags);

	if (stop) {
		ret = stop_usecase_streaming(prtd->p);
		if (!ret)
			prtd->capture_in_progress = false;
	} else if (start && !prtd->capture_in_progress) {
		ret = start_usecase_streaming(prtd->p);
		if (!ret)
			prtd->capture_in_progress = true;
	}
	if (ret)
		dev_err(prtd->p->dev, "capture %s failed: %d\n",
			stop ? "stop" : "start", ret);

	spin_lock_irqsave(&dbmdx_pcm_lock, flags);
	prtd->running = false;
	if (prtd->dbmdx_pcm_workq && stop) {
		if (ret)
			prtd->stop_pending = true;
		/* Retry a failed stop once before resuming a restart. */
		if (prtd->capture_requested && (!ret || !prtd->stop_retried)) {
			prtd->stop_retried = !!ret;
			queue_delayed_work(prtd->dbmdx_pcm_workq,
					   &prtd->capture_work,
					   msecs_to_jiffies(100));
		}
	}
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
	if (!prtd->dbmdx_pcm_workq || !p || !p->device_ready) {
		ret = -EAGAIN;
		goto out;
	}
	if (p->pdata->alsa_streaming_options & DBMDX_ALSA_STREAMING_DISABLED) {
		ret = -EINVAL;
		goto out;
	}

	prtd->capture_requested = cmd == SNDRV_PCM_TRIGGER_START;
	prtd->stop_retried = false;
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
	prtd->p = p;
	prtd->capture_in_progress = false;
	prtd->capture_requested = false;
	prtd->stop_pending = false;
	prtd->stop_retried = false;
	prtd->running = false;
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
	if (ret)
		destroy_workqueue(wq);
	return ret;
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

	/* Both codecs share dev. ASoC unregisters the newest codec first. */
	snd_soc_unregister_codec(p->dev);
	cancel_delayed_work_sync(&prtd->capture_work);
	if (prtd->capture_in_progress) {
		stop_usecase_streaming(p);
		prtd->capture_in_progress = false;
	}
	destroy_workqueue(wq);
	spin_lock_irqsave(&dbmdx_pcm_lock, flags);
	prtd->p = NULL;
	spin_unlock_irqrestore(&dbmdx_pcm_lock, flags);
}
