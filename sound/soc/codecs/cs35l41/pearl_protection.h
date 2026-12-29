// SPDX-License-Identifier: GPL-2.0-only
/* S630601 ROW protection and per-amp observations. No writable test knobs. */
#ifndef PEARL_CS35L41_PROTECTION_H
#define PEARL_CS35L41_PROTECTION_H

#define CS35L41_AMP_MUTE_MASK BIT(4)
#define CS35L41_VPBR_EN BIT(12)
#define PEARL_VPBR_MASK (GENMASK(23, 16) | GENMASK(14, 8) | GENMASK(4, 0))
/* 3.162 V, maximum attenuation 3, 0.5 dB step, 2.5 us / 10 ms / 5 ms. */
#define PEARL_VPBR_VALUE (16 | (3 << 8) | (3 << 12))
#define PEARL_FAULTS (CS35L41_AMP_SHORT_ERR | CS35L41_BST_SHORT_ERR | \
	CS35L41_TEMP_WARN | CS35L41_TEMP_ERR | CS35L41_BST_OVP_ERR | \
	CS35L41_BST_DCM_UVP_ERR)

/* Optional RAM-boot isolation. No sysfs parameter or runtime override.
 * An invalid selector disables all four outputs.
 */
#ifdef CONFIG_TB_J706F_AUDIO_DIAG
static unsigned int cs35l41_solo;

static int cs35l41_set_solo(const char *val, const struct kernel_param *kp)
{
	int ret = param_set_uint_minmax(val, kp, 0, 4);

	/* Built-in drivers can still probe after a command line error. */
	if (ret)
		cs35l41_solo = UINT_MAX;
	return ret;
}

static const struct kernel_param_ops cs35l41_solo_ops = {
	.set = cs35l41_set_solo,
	.get = param_get_uint,
};

module_param_cb(solo, &cs35l41_solo_ops, &cs35l41_solo, 0);
__MODULE_PARM_TYPE(solo, "uint");
MODULE_PARM_DESC(solo, "ROW isolation: 0 normal, 1..4 allow only this SPK");
#else
#define cs35l41_solo 0
#endif

static bool cs35l41_excluded(struct cs35l41_private *amp)
{
	return cs35l41_solo && amp->speaker != cs35l41_solo;
}

enum pearl_amp_stat {
	PEARL_BOUND, PEARL_FIRMWARE, PEARL_CAL, PEARL_VPBR, PEARL_READY,
	PEARL_RUNNING, PEARL_FAULT, PEARL_LEFT, PEARL_RIGHT,
	PEARL_POWER_LEFT, PEARL_POWER_RIGHT, PEARL_WIDTH_24,
	PEARL_IRQ, PEARL_DSP, PEARL_SUPPLY, PEARL_SLOT, PEARL_CLOCK,
	PEARL_GLOBAL, PEARL_MBOX, PEARL_ACK, PEARL_ALGO, PEARL_CSPL_ERROR,
	PEARL_CAL_WRITE, PEARL_CAL_SELECT, PEARL_PROTOCOL, PEARL_FEEDBACK,
	PEARL_DELTA, PEARL_MUTE, PEARL_SHUTDOWN, PEARL_IO,
	PEARL_CAL_APPLY, PEARL_HALO,
	PEARL_EXCLUDED, PEARL_SOLO, PEARL_BAL_A, PEARL_BAL_B,
};

static int cs35l41_mute(struct cs35l41_private *amp, bool mute)
{
	unsigned int value = mute ? CS35L41_AMP_MUTE_MASK : 0;
	unsigned int readback;
	int ret;

	ret = regmap_update_bits(amp->regmap, CS35L41_AMP_OUT_MUTE,
				 CS35L41_AMP_MUTE_MASK, value);
	if (ret)
		return ret;
	ret = regmap_read(amp->regmap, CS35L41_AMP_OUT_MUTE, &readback);
	if (ret)
		return ret;
	return (readback & CS35L41_AMP_MUTE_MASK) == value ? 0 : -EIO;
}

/* amp_lock serializes DSP state, the fault latch and all unmute attempts. */
static int cs35l41_quiesce(struct cs35l41_private *amp)
{
	unsigned int ctl;
	int i;

	for (i = 0; i < 3; ++i) {
		int ret = cs35l41_mute(amp, true);

		if (!regmap_update_bits(amp->regmap, CS35L41_PWR_CTRL1,
					CS35L41_GLOBAL_EN_MASK, 0) &&
		    !regmap_read(amp->regmap, CS35L41_PWR_CTRL1, &ctl) &&
		    !(ctl & CS35L41_GLOBAL_EN_MASK) && !ret) {
			amp->enabled = false;
			amp->quiesce_pending = false;
			return 0;
		}
		usleep_range(1000, 1200);
	}
	if (!amp->quiesce_pending)
		dev_crit(amp->dev, "Unable to confirm amplifier shutdown\n");
	amp->quiesce_pending = true;
	return -EIO;
}

static void cs35l41_fail_closed(struct cs35l41_private *amp)
{
	if (!amp->fault)
		amp->fault_stage = amp->stage ?: PEARL_IO;
	amp->fault = true;
	cs35l41_quiesce(amp);
	if (!amp->stopping && (amp->codec || amp->quiesce_pending))
		mod_delayed_work(system_wq, &amp->monitor, 0);
}

#include "pearl_delta.h"

static int cs35l41_vpbr_check(struct cs35l41_private *amp)
{
	unsigned int cfg, ctrl, peak, faults, gain;

	if (regmap_read(amp->regmap, CS35L41_AMP_GAIN_CTRL, &gain) ||
	    regmap_read(amp->regmap, CS35L41_PWR_CTRL3, &ctrl) ||
	    regmap_read(amp->regmap, CS35L41_VPBR_CFG, &cfg) ||
	    regmap_read(amp->regmap, CS35L41_BSTCVRT_PEAK_CUR, &peak) ||
	    regmap_read(amp->regmap, CS35L41_IRQ1_STATUS1, &faults))
		return -EIO;

	if (((gain >> 5) & 0x1f) > 17 || !(ctrl & CS35L41_VPBR_EN) ||
	    (cfg & PEARL_VPBR_MASK) != PEARL_VPBR_VALUE ||
	    (peak & CS35L41_BST_IPK_MASK) != (3000 - 1600) / 50 + 0x10 ||
	    (faults & PEARL_FAULTS))
		return -EIO;
	return 0;
}

static int cs35l41_slot(struct cs35l41_private *amp)
{
	unsigned int slots;

	if (regmap_read(amp->regmap, CS35L41_SP_FRAME_RX_SLOT, &slots))
		return -EIO;
	switch (slots & (CS35L41_ASP_RX1_SLOT_MASK | CS35L41_ASP_RX2_SLOT_MASK)) {
	case 0x100:
		return 0;
	case 0x001:
		return 1;
	default:
		return -EINVAL;
	}
}

/* Each ROW mixer update writes two complementary controls separately.
 * Commit both slots in one transaction, including during live rotation.
 */
static int cs35l41_slot_put(struct snd_kcontrol *ctl,
			    struct snd_ctl_elem_value *value)
{
	struct cs35l41_private *amp =
		snd_soc_codec_get_drvdata(snd_soc_kcontrol_codec(ctl));
	struct soc_mixer_control *mc = (void *)ctl->private_value;
	long val = value->value.integer.value[0];
	int ret, slot;

	if (val != 0 && val != 1)
		return -EINVAL;
	slot = mc->shift ? !val : val;
	mutex_lock(&amp->amp_lock);
	if (amp->fault || amp->stopping) {
		ret = -EIO;
		goto out;
	}
	amp->stage = PEARL_SLOT;
	ret = cs35l41_slot(amp);
	if (ret == slot) {
		ret = 0;
		goto out;
	}
	ret = regmap_update_bits(amp->regmap, CS35L41_SP_FRAME_RX_SLOT,
				 CS35L41_ASP_RX1_SLOT_MASK | CS35L41_ASP_RX2_SLOT_MASK,
				 slot ? 0x001 : 0x100);
	if (ret || cs35l41_slot(amp) != slot) {
		cs35l41_fail_closed(amp);
		ret = -EIO;
		goto out;
	}
	if (amp->enabled) {
		amp->poll_budget = 100;
		mod_delayed_work(system_wq, &amp->monitor, 0);
	}
	ret = 1;
out:
	mutex_unlock(&amp->amp_lock);
	return ret;
}

static int cs35l41_base_ready(struct cs35l41_private *amp)
{
	if (amp->fault || amp->stopping || !amp->codec)
		return -EIO;
	if (!wm_adsp_protection_ready(&amp->dsp))
		return -EAGAIN;
	return cs35l41_vpbr_check(amp);
}

int cs35l41_playback_ready(struct snd_soc_codec *codec)
{
	struct cs35l41_private *amp = snd_soc_codec_get_drvdata(codec);
	int ret;

	mutex_lock(&amp->amp_lock);
	ret = cs35l41_base_ready(amp);
	mutex_unlock(&amp->amp_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(cs35l41_playback_ready);

static const unsigned int cs35l41_feedback[] = {
	CS35L41_INPUT_SRC_VMON, CS35L41_INPUT_SRC_IMON,
	CS35L41_INPUT_SRC_VPMON, CS35L41_INPUT_SRC_CLASSH,
	CS35L41_INPUT_SRC_TEMPMON, CS35L41_INPUT_SRC_RSVD,
};

static int cs35l41_feedback_check(struct cs35l41_private *amp)
{
	/* The protection algorithm consumes both speaker and supply monitors. */
	const unsigned int mask = BIT(0) | GENMASK(13, 12) | GENMASK(10, 8);
	unsigned int val, i;

	if (regmap_read(amp->regmap, CS35L41_PWR_CTRL2, &val) ||
	    (val & mask) != mask)
		return -EIO;
	for (i = 0; i < ARRAY_SIZE(cs35l41_feedback); ++i)
		if (regmap_read(amp->regmap, CS35L41_DSP1_RX3_SRC +
				i * CS35L41_REGSTRIDE, &val) ||
		    (val & CS35L41_ASP_SOURCE_MASK) != cs35l41_feedback[i])
			return -EIO;
	return 0;
}

static int cs35l41_check_running(struct cs35l41_private *amp)
{
	unsigned int val;
	u32 state;
	int ret;

	amp->stage = PEARL_SUPPLY;
	if (cs35l41_base_ready(amp))
		return -EIO;
	ret = wm_adsp_protection_check(&amp->dsp);
	if (ret) {
		switch (ret) {
		case -ENODATA:
			amp->stage = PEARL_ALGO;
			break;
		case -EREMOTEIO:
			amp->stage = PEARL_CSPL_ERROR;
			break;
		case -EBADMSG:
			amp->stage = PEARL_CAL_WRITE;
			break;
		case -ENOMSG:
			amp->stage = PEARL_CAL_APPLY;
			break;
		case -EHOSTDOWN:
			amp->stage = PEARL_HALO;
			break;
		case -ERANGE:
			amp->stage = PEARL_CAL_SELECT;
			break;
		default:
			amp->stage = PEARL_IO;
			break;
		}
		return ret;
	}
	amp->stage = PEARL_PROTOCOL;
	if (wm_adsp_cspl_state(&amp->dsp, &state) || state != 0 ||
	    regmap_read(amp->regmap, CS35L41_CSPL_MBOX_STS, &val) ||
	    val != CSPL_MBOX_STS_RUNNING ||
	    regmap_read(amp->regmap, CS35L41_DAC_PCM1_SRC, &val) ||
	    (val & CS35L41_ASP_SOURCE_MASK) != CS35L41_INPUT_DSP_TX1 ||
	    regmap_read(amp->regmap, CS35L41_PWR_CTRL1, &val) ||
	    !(val & CS35L41_GLOBAL_EN_MASK))
		return -EIO;
	amp->stage = PEARL_FEEDBACK;
	if (cs35l41_feedback_check(amp))
		return -EIO;
	amp->stage = PEARL_MUTE;
	return 0;
}

/*
 * Expose only non-sensitive capabilities and validated observations. A
 * channel counter exists only for the channel seen during this playback.
 * Never export firmware data, samples, calibration words or an I2C API.
 */
static ssize_t cs35l41_count_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct cs35l41_private *amp = dev_get_drvdata(dev);
	unsigned int count = 1;

	if (!strncmp(attr->attr.name, "power_", 6))
		count = READ_ONCE(amp->signals);
	else if (!strcmp(attr->attr.name, "running"))
		count = READ_ONCE(amp->starts);
	return scnprintf(buf, PAGE_SIZE, "%u\n", count);
}

#define PEARL_STAT(n) &((struct device_attribute) \
	__ATTR(n, 0444, cs35l41_count_show, NULL)).attr
static struct attribute *cs35l41_stats[] = {
	[PEARL_BOUND] = PEARL_STAT(bound),
	[PEARL_FIRMWARE] = PEARL_STAT(firmware),
	[PEARL_CAL] = PEARL_STAT(calibrated),
	[PEARL_VPBR] = PEARL_STAT(vpbr_ok),
	[PEARL_READY] = PEARL_STAT(ready),
	[PEARL_RUNNING] = PEARL_STAT(running),
	[PEARL_FAULT] = PEARL_STAT(fault),
	[PEARL_LEFT] = PEARL_STAT(left),
	[PEARL_RIGHT] = PEARL_STAT(right),
	[PEARL_POWER_LEFT] = PEARL_STAT(power_left),
	[PEARL_POWER_RIGHT] = PEARL_STAT(power_right),
	[PEARL_WIDTH_24] = PEARL_STAT(word_24),
	[PEARL_IRQ] = PEARL_STAT(stop_irq),
	[PEARL_DSP] = PEARL_STAT(stop_dsp),
	[PEARL_SUPPLY] = PEARL_STAT(stop_supply),
	[PEARL_SLOT] = PEARL_STAT(stop_slot),
	[PEARL_CLOCK] = PEARL_STAT(stop_clock),
	[PEARL_GLOBAL] = PEARL_STAT(stop_global),
	[PEARL_MBOX] = PEARL_STAT(stop_mbox),
	[PEARL_ACK] = PEARL_STAT(stop_ack),
	[PEARL_ALGO] = PEARL_STAT(stop_algo),
	[PEARL_CSPL_ERROR] = PEARL_STAT(stop_cspl_error),
	[PEARL_CAL_WRITE] = PEARL_STAT(stop_cal_write),
	[PEARL_CAL_SELECT] = PEARL_STAT(stop_cal_select),
	[PEARL_PROTOCOL] = PEARL_STAT(stop_protocol),
	[PEARL_FEEDBACK] = PEARL_STAT(stop_feedback),
	[PEARL_DELTA] = PEARL_STAT(stop_delta),
	[PEARL_MUTE] = PEARL_STAT(stop_mute),
	[PEARL_SHUTDOWN] = PEARL_STAT(stop_shutdown),
	[PEARL_IO] = PEARL_STAT(stop_io),
	[PEARL_CAL_APPLY] = PEARL_STAT(stop_cal_apply),
	[PEARL_HALO] = PEARL_STAT(stop_halo),
	[PEARL_EXCLUDED] = PEARL_STAT(isolated_off),
	[PEARL_SOLO] = PEARL_STAT(solo),
	[PEARL_BAL_A] = PEARL_STAT(balance_a),
	[PEARL_BAL_B] = PEARL_STAT(balance_b),
	NULL,
};
#undef PEARL_STAT

static umode_t cs35l41_stat_visible(struct kobject *kobj,
				    struct attribute *attr, int index)
{
	struct cs35l41_private *amp = dev_get_drvdata(kobj_to_dev(kobj));

	return READ_ONCE(amp->status) & BIT(index) ? attr->mode : 0;
}

static const struct attribute_group cs35l41_stat_group = {
	.name = "cspl",
	.attrs = cs35l41_stats,
	.is_visible = cs35l41_stat_visible,
};

/* In this 4.14 tree sysfs_update_group() recreates named directories.
 * Keep the directory and update only the attributes whose state changed.
 */
static void cs35l41_publish(struct cs35l41_private *amp, unsigned long flags)
{
	struct kobject *kobj = &amp->dev->kobj;
	const char *name = cs35l41_stat_group.name;
	unsigned long stale = amp->status & ~flags;
	unsigned long missing = flags & ~amp->status;
	unsigned int i;

	for_each_set_bit(i, &stale, ARRAY_SIZE(cs35l41_stats) - 1) {
		sysfs_remove_file_from_group(kobj, cs35l41_stats[i], name);
		amp->status &= ~BIT(i);
	}
	for_each_set_bit(i, &missing, ARRAY_SIZE(cs35l41_stats) - 1) {
		if (sysfs_add_file_to_group(kobj, cs35l41_stats[i], name))
			dev_warn_ratelimited(amp->dev, "CSPL status unavailable\n");
		else
			amp->status |= BIT(i);
	}
}

/* Called under dsp->pwr_lock. Never take amp_lock in this callback. */
static void cs35l41_cal_received(struct wm_adsp *dsp)
{
	struct cs35l41_private *amp =
		container_of(dsp, struct cs35l41_private, dsp);

	if (!READ_ONCE(amp->stopping))
		mod_delayed_work(system_wq, &amp->monitor, 0);
}

static void cs35l41_monitor(struct work_struct *work)
{
	struct cs35l41_private *amp =
		container_of(to_delayed_work(work), struct cs35l41_private, monitor);
	unsigned long flags = BIT(PEARL_BOUND);
	unsigned int delay = 0;
	u32 power, mute, global;
	int slot, balance;

	mutex_lock(&amp->amp_lock);
	if (amp->stopping)
		goto out;
	/* Shutdown only needs the regmap, even if codec probe failed. */
	if (amp->quiesce_pending)
		cs35l41_quiesce(amp);
	if (!amp->codec)
		goto requeue;
	if (amp->fault)
		goto publish;
	if (READ_ONCE(amp->dsp.booted))
		flags |= BIT(PEARL_FIRMWARE);
	if (wm_adsp_protection_ready(&amp->dsp))
		flags |= BIT(PEARL_CAL);
	if (!cs35l41_vpbr_check(amp))
		flags |= BIT(PEARL_VPBR);
	if ((flags & BIT(PEARL_CAL)) && (flags & BIT(PEARL_VPBR)))
		flags |= BIT(PEARL_READY);

	if (cs35l41_excluded(amp)) {
		amp->stage = PEARL_MUTE;
		if (amp->enabled ||
		    regmap_read(amp->regmap, CS35L41_AMP_OUT_MUTE, &mute) ||
		    !(mute & CS35L41_AMP_MUTE_MASK) ||
		    regmap_read(amp->regmap, CS35L41_PWR_CTRL1, &global) ||
		    (global & CS35L41_GLOBAL_EN_MASK)) {
			cs35l41_fail_closed(amp);
			goto publish;
		}
		flags |= BIT(PEARL_EXCLUDED);
		if (amp->stream_ready)
			delay = 100;
	} else if (cs35l41_solo) {
		flags |= BIT(PEARL_SOLO);
	}

	if (amp->enabled) {
		amp->stage = PEARL_SLOT;
		slot = cs35l41_slot(amp);
		if (slot < 0 || cs35l41_check_running(amp) ||
		    regmap_read(amp->regmap, CS35L41_AMP_OUT_MUTE, &mute) ||
		    (mute & CS35L41_AMP_MUTE_MASK)) {
			cs35l41_fail_closed(amp);
			goto publish;
		}
		flags |= BIT(PEARL_RUNNING);
		balance = wm_adsp_channel_balance(&amp->dsp);
		if (balance >= 0)
			flags |= BIT(balance ? PEARL_BAL_B : PEARL_BAL_A);
		if (slot != amp->last_slot) {
			amp->last_slot = slot;
			amp->signals = 0;
		}
		if (!wm_adsp_speaker_power(&amp->dsp, &power) && power)
			amp->signals++;
		delay = amp->poll_budget ? 50 : 500;
	}
	if (amp->starts) {
		flags |= BIT(amp->last_slot ? PEARL_RIGHT : PEARL_LEFT);
		if (amp->signals)
			flags |= BIT(amp->last_slot ? PEARL_POWER_RIGHT : PEARL_POWER_LEFT);
		if (amp->last_width == 24)
			flags |= BIT(PEARL_WIDTH_24);
	}
	if (amp->poll_budget) {
		amp->poll_budget--;
		if (!amp->enabled && !(flags & BIT(PEARL_READY)))
			delay = 250;
	}
publish:
	if (amp->fault) {
		flags = BIT(PEARL_BOUND) | BIT(PEARL_FAULT) |
			BIT(amp->fault_stage);
		delay = 0;
	}
	cs35l41_publish(amp, flags);
requeue:
	if (amp->quiesce_pending)
		delay = 500;
	if (delay)
		mod_delayed_work(system_wq, &amp->monitor, msecs_to_jiffies(delay));
out:
	mutex_unlock(&amp->amp_lock);
}

void cs35l41_stop(struct cs35l41_private *amp)
{
	mutex_lock(&amp->amp_lock);
	WRITE_ONCE(amp->stopping, true);
	mutex_lock(&amp->dsp.pwr_lock);
	amp->dsp.cal_received = NULL;
	mutex_unlock(&amp->dsp.pwr_lock);
	cs35l41_quiesce(amp);
	mutex_unlock(&amp->amp_lock);
	cancel_delayed_work_sync(&amp->monitor);
}

#endif
