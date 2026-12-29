/* SPDX-License-Identifier: GPL-2.0-only */
/* ROW S630601 speaker tuning deltas. No factory calibration data here. */
#ifndef PEARL_CS35L41_DELTA_H
#define PEARL_CS35L41_DELTA_H

#include <linux/firmware.h>

struct cs35l41_delta {
	size_t words;
	__be32 params[49];
};

/* The fourth entry is in the ROW DT but absent from the firmware image. */
static const char * const cs35l41_delta_sha256[4][3] = {
	{
		"2b74f34556e3848ade126c2404f7209dcc784dcb4a4ef9a030d0299598221597",
		"5510ba8185224bdc29f6fceb3435f3f4fa9a17be77e26044d58a0ef164c78abf",
		"11c37f0152c8aafc183c8825a9a40d339fe08edd45e51bb53165ddf9172ab143",
	}, {
		"af8809393aecd9248918af1aa54bac5d746ae9967ce046cdc13ce7d0203399c8",
		"289f2100b34f10bb24fa87feaea038c71d0796771c0f4319e782cbf1c0cb92e5",
		"7a7403ad580960a2682569178647d3c66a412c3e4e1a63790bf3544e0f2c9949",
	}, {
		"af8809393aecd9248918af1aa54bac5d746ae9967ce046cdc13ce7d0203399c8",
		"55dee68e869e2d5f6c7b7d96eb569a44058df5d917074988221ed50c50d65094",
		"7a7403ad580960a2682569178647d3c66a412c3e4e1a63790bf3544e0f2c9949",
	}, {
		"af8809393aecd9248918af1aa54bac5d746ae9967ce046cdc13ce7d0203399c8",
		"55dee68e869e2d5f6c7b7d96eb569a44058df5d917074988221ed50c50d65094",
		"7a7403ad580960a2682569178647d3c66a412c3e4e1a63790bf3544e0f2c9949",
	},
};

static int cs35l41_load_delta(struct cs35l41_private *amp, unsigned int index,
			     struct cs35l41_delta *delta)
{
	const struct firmware *fw;
	const char *digest;
	char *data, *cursor, *word;
	unsigned int i;
	s32 value;
	int ret;

	if (amp->speaker < 1 ||
	    amp->speaker > ARRAY_SIZE(cs35l41_delta_sha256))
		return -EINVAL;
	if (index >= ARRAY_SIZE(amp->fast_files))
		return -EINVAL;
	if (index >= ARRAY_SIZE(cs35l41_delta_sha256[0]))
		return -ENOENT;

	ret = request_firmware(&fw, amp->fast_files[index], amp->dev);
	if (ret)
		return ret;
	digest = cs35l41_delta_sha256[amp->speaker - 1][index];
	ret = fw->size > PAGE_SIZE ? -EFBIG : wm_adsp_verify_digest(fw, digest);
	if (ret)
		goto release;
	data = kmemdup_nul((const char *)fw->data, fw->size, GFP_KERNEL);
	if (!data) {
		ret = -ENOMEM;
		goto release;
	}

	/* Word zero counts itself. Only send complete, signed decimal words. */
	delta->words = amp->speaker == 1 ? 49 : 43;
	cursor = data;
	for (i = 0; i < delta->words; i++) {
		word = strsep(&cursor, ",");
		if (!word || kstrtos32(strim(word), 10, &value)) {
			ret = -EINVAL;
			break;
		}
		delta->params[i] = cpu_to_be32(value);
	}
	if (cursor || be32_to_cpu(delta->params[0]) != delta->words)
		ret = -EINVAL;
	kfree(data);
release:
	release_firmware(fw);
	return ret;
}

/* Caller holds amp_lock. The DSP also checks protection before and after
 * applying the update under pwr_lock.
 */
static int cs35l41_send_delta(struct cs35l41_private *amp,
			     const struct cs35l41_delta *delta)
{
	int ret;

	if (amp->fault || amp->stopping)
		return -EIO;
	amp->stage = PEARL_DELTA;
	ret = wm_adsp_cspl_update(&amp->dsp, delta->params, delta->words);
	if (ret)
		cs35l41_fail_closed(amp);
	return ret;
}

static int cs35l41_apply_delta(struct cs35l41_private *amp)
{
	if (!amp->fast_enabled)
		return 0;
	return cs35l41_send_delta(amp, amp->fast_data);
}

static int cs35l41_delta_get(struct snd_kcontrol *kctl,
			     struct snd_ctl_elem_value *val)
{
	struct cs35l41_private *amp =
		snd_soc_codec_get_drvdata(snd_soc_kcontrol_codec(kctl));

	mutex_lock(&amp->amp_lock);
	val->value.enumerated.item[0] = amp->fast_index;
	mutex_unlock(&amp->amp_lock);
	return 0;
}

static int cs35l41_delta_put(struct snd_kcontrol *kctl,
			     struct snd_ctl_elem_value *val)
{
	struct cs35l41_private *amp =
		snd_soc_codec_get_drvdata(snd_soc_kcontrol_codec(kctl));
	unsigned int index = val->value.enumerated.item[0];
	struct cs35l41_delta delta = {};
	int ret;

	/* Firmware requests may involve userspace. Never hold up the fault
	 * handler or power sequencing while fetching a delta.
	 */
	ret = cs35l41_load_delta(amp, index, &delta);
	if (ret)
		return ret;

	mutex_lock(&amp->amp_lock);
	if (amp->fast_data->words && index == amp->fast_index)
		goto out;
	if (amp->enabled && amp->fast_enabled) {
		ret = cs35l41_send_delta(amp, &delta);
		if (ret)
			goto out;
	}
	*amp->fast_data = delta;
	amp->fast_index = index;
	ret = 1;
out:
	mutex_unlock(&amp->amp_lock);
	return ret;
}

static int cs35l41_delta_enable_get(struct snd_kcontrol *kctl,
				    struct snd_ctl_elem_value *val)
{
	struct cs35l41_private *amp =
		snd_soc_codec_get_drvdata(snd_soc_kcontrol_codec(kctl));

	mutex_lock(&amp->amp_lock);
	val->value.integer.value[0] = amp->fast_enabled;
	mutex_unlock(&amp->amp_lock);
	return 0;
}

static int cs35l41_delta_enable_put(struct snd_kcontrol *kctl,
				    struct snd_ctl_elem_value *val)
{
	struct cs35l41_private *amp =
		snd_soc_codec_get_drvdata(snd_soc_kcontrol_codec(kctl));
	long enable = val->value.integer.value[0];
	int ret = 0;

	if (enable != 0 && enable != 1)
		return -EINVAL;
	mutex_lock(&amp->amp_lock);
	if (amp->fast_enabled == enable)
		goto out;
	if (enable && !amp->fast_data->words) {
		ret = -ENODATA;
		goto out;
	}
	if (enable && amp->enabled) {
		ret = cs35l41_send_delta(amp, amp->fast_data);
		if (ret)
			goto out;
	}
	amp->fast_enabled = enable;
	ret = 1;
out:
	mutex_unlock(&amp->amp_lock);
	return ret;
}

static int cs35l41_delta_init(struct cs35l41_private *amp)
{
	const struct snd_kcontrol_new controls[] = {
		SOC_SINGLE_BOOL_EXT("Fast Use Case Switch Enable", 0,
				    cs35l41_delta_enable_get,
				    cs35l41_delta_enable_put),
		SOC_ENUM_EXT("Fast Use Case Delta File", amp->fast_enum,
			     cs35l41_delta_get, cs35l41_delta_put),
	};
	struct device_node *np = amp->dev->of_node;
	const char *prop = "cirrus,fast-switch";
	unsigned int i;
	char expected[32];

	if (amp->speaker < 1 || amp->speaker > ARRAY_SIZE(cs35l41_delta_sha256))
		return -EINVAL;
	if (of_property_count_strings(np, prop) != ARRAY_SIZE(amp->fast_files))
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(amp->fast_files); i++) {
		snprintf(expected, sizeof(expected), "spk%u_fast_switch%u.txt",
			 amp->speaker, i + 1);
		if (of_property_read_string_index(np, prop, i, &amp->fast_files[i]) ||
		    strcmp(amp->fast_files[i], expected))
			return -EINVAL;
	}
	if (!amp->fast_data) {
		amp->fast_data = devm_kzalloc(amp->dev, sizeof(*amp->fast_data),
					      GFP_KERNEL);
		if (!amp->fast_data)
			return -ENOMEM;
	}
	amp->fast_data->words = 0;
	amp->fast_enum.items = ARRAY_SIZE(amp->fast_files);
	amp->fast_enum.texts = amp->fast_files;
	amp->fast_enum.reg = SND_SOC_NOPM;
	amp->fast_enum.mask = amp->fast_enum.items - 1;
	amp->fast_enabled = false;
	amp->fast_index = 0;
	return snd_soc_add_codec_controls(amp->codec, controls,
					  ARRAY_SIZE(controls));
}

#endif
