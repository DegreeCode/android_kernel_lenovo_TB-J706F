// SPDX-License-Identifier: GPL-2.0-only
/*
 * Lenovo TB-J706F AC108 microphone array power sequencing.
 * Register sequence from Lenovo's GPL-2.0 AC108 board implementation
 * (sound/soc/codecs/ac108.c, version 3.0, panjunwen).
 *
 * The companion DSP has a separate transport. Expose only an ASoC
 * capture supply, with no userspace register or force-on controls.
 */
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>
#include <sound/soc.h>

#define AC108_ID_RESET		0x00
#define AC108_ID		0x4a
#define AC108_RESET		0x12
#define AC108_I2S_CTRL		0x30
#define AC108_TX_EN		BIT(2)
#define AC108_ADC_DIG_EN	0x61
#define AC108_GLOBAL_EN		BIT(4)

struct j706f_adc {
	struct i2c_client *bus;
	struct regulator *dvcc;
	struct regulator *avcc;
	struct mutex lock;
	bool digital;
	bool analog;
	bool running;
	bool unconfirmed;
};

static const u8 j706f_capture[][2] = {
	{ 0x06, 0x01 }, { 0x07, 0x9b }, { 0x09, 0x81 },
	{ 0x10, 0x4f }, { 0x12, 0x00 }, { 0x13, 0xa0 },
	{ 0x14, 0x09 }, { 0x16, 0x0f }, { 0x17, 0xd0 },
	{ 0x18, 0x01 }, { 0x20, 0x99 }, { 0x21, 0x93 },
	{ 0x22, 0x93 }, { 0x30, 0x15 }, { 0x31, 0x00 },
	{ 0x32, 0x00 }, { 0x33, 0x0f }, { 0x34, 0x1d },
	{ 0x35, 0x33 }, { 0x36, 0x60 }, { 0x38, 0x01 },
	{ 0x39, 0x03 }, { 0x3c, 0x08 }, { 0x60, 0x08 },
	{ 0x61, 0x1f }, { 0x66, 0x0f }, { 0x90, 0x00 },
	{ 0x91, 0x00 }, { 0x92, 0x00 }, { 0x93, 0x00 },
	{ 0xa0, 0x07 }, { 0xa7, 0x07 }, { 0xae, 0x07 },
	{ 0xb4, 0x07 }, { 0xb5, 0x07 }, { 0xbb, 0x0f },
};

/* The board firmware uses a STOP between register selection and read. */
static int j706f_adc_read(struct j706f_adc *adc, u8 reg, unsigned int *out)
{
	u8 value;
	int ret;

	ret = i2c_master_send(adc->bus, &reg, 1);
	if (ret != 1)
		return ret < 0 ? ret : -EIO;
	ret = i2c_master_recv(adc->bus, &value, 1);
	if (ret != 1)
		return ret < 0 ? ret : -EIO;
	*out = value;
	return 0;
}

static int j706f_adc_write(struct j706f_adc *adc, u8 reg, u8 value)
{
	const u8 data[] = { reg, value };
	int ret = i2c_master_send(adc->bus, data, sizeof(data));

	if (ret != sizeof(data))
		return ret < 0 ? ret : -EIO;
	return 0;
}

static int j706f_adc_id(struct j706f_adc *adc)
{
	unsigned int id;
	int ret;

	ret = j706f_adc_read(adc, AC108_ID_RESET, &id);
	if (ret)
		return ret;
	return id == AC108_ID ? 0 : -ENODEV;
}

static int j706f_adc_reset(struct j706f_adc *adc)
{
	unsigned int state;
	int ret;

	ret = j706f_adc_write(adc, AC108_ID_RESET, AC108_RESET);
	/* A reset may drop its final ACK. Always verify the resulting state. */
	if (ret && ret != -ENXIO)
		return ret;
	msleep(20);
	ret = j706f_adc_id(adc);
	if (ret)
		return ret;
	ret = j706f_adc_read(adc, AC108_ADC_DIG_EN, &state);
	if (ret || (state & AC108_GLOBAL_EN))
		return ret ?: -EIO;
	ret = j706f_adc_read(adc, AC108_I2S_CTRL, &state);
	if (ret)
		return ret;
	return (state & AC108_TX_EN) ? -EIO : 0;
}

static int j706f_adc_disable_rails(struct j706f_adc *adc)
{
	int ret;

	if (adc->analog) {
		ret = regulator_disable(adc->avcc);
		if (ret)
			return ret;
		adc->analog = false;
	}
	if (adc->digital) {
		ret = regulator_disable(adc->dvcc);
		if (ret)
			return ret;
		adc->digital = false;
	}
	return 0;
}

static int j706f_adc_stop(struct j706f_adc *adc)
{
	int ret = 0, err;

	if (adc->running) {
		/* Gate TX and ADC first. Other consumers may keep both rails up. */
		ret = j706f_adc_write(adc, AC108_I2S_CTRL, 0);
		err = j706f_adc_write(adc, AC108_ADC_DIG_EN, 0);
		ret = ret ?: err;
		err = j706f_adc_reset(adc);
		adc->running = false;
		adc->unconfirmed = err != 0;
		ret = ret ?: err;
	}
	err = j706f_adc_disable_rails(adc);
	if (adc->unconfirmed && !ret)
		return -EIO;
	return ret ?: err;
}

static int j706f_adc_start(struct j706f_adc *adc)
{
	unsigned int i;
	int ret;

	if (adc->running)
		return 0;
	if (adc->analog || adc->digital) {
		ret = j706f_adc_disable_rails(adc);
		if (ret)
			return ret;
	}

	/* Shared rails are configured by the board. Never retune them here. */
	ret = regulator_get_voltage(adc->dvcc);
	if (ret != 1800000)
		return ret < 0 ? ret : -ERANGE;
	ret = regulator_get_voltage(adc->avcc);
	if (ret < 3296000 || ret > 3304000)
		return ret < 0 ? ret : -ERANGE;

	ret = regulator_enable(adc->dvcc);
	if (ret)
		return ret;
	adc->digital = true;
	ret = regulator_enable(adc->avcc);
	if (ret)
		goto release;
	adc->analog = true;
	usleep_range(2000, 3000);

	ret = j706f_adc_id(adc);
	if (ret)
		goto release;
	/* A reset or initialization failure must also gate TX and the ADC. */
	adc->running = true;
	adc->unconfirmed = false;
	ret = j706f_adc_reset(adc);
	if (ret == -ENODEV) {
		adc->running = false;
		adc->unconfirmed = true;
	}
	if (ret)
		goto release;

	for (i = 0; i < ARRAY_SIZE(j706f_capture); i++) {
		ret = j706f_adc_write(adc, j706f_capture[i][0], j706f_capture[i][1]);
		if (ret)
			goto release;
	}
	return 0;

release:
	if (j706f_adc_stop(adc))
		return -EIO;
	return ret;
}

static int j706f_adc_event(struct snd_soc_dapm_widget *w, struct snd_kcontrol *kctl, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct j706f_adc *adc = snd_soc_component_get_drvdata(component);

	guard(mutex)(&adc->lock);
	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		return j706f_adc_start(adc);
	case SND_SOC_DAPM_POST_PMD:
		return j706f_adc_stop(adc);
	default:
		return -EINVAL;
	}
}

static const struct snd_soc_dapm_widget j706f_adc_widgets[] = {
	SND_SOC_DAPM_SUPPLY("AC108 Capture", SND_SOC_NOPM, 0, 0, j706f_adc_event,
			    SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
};

static const struct snd_soc_component_driver j706f_adc_component = {
	.dapm_widgets = j706f_adc_widgets,
	.num_dapm_widgets = ARRAY_SIZE(j706f_adc_widgets),
};

static int j706f_adc_suspend(struct device *dev)
{
	struct j706f_adc *adc = dev_get_drvdata(dev);

	guard(mutex)(&adc->lock);
	return j706f_adc_stop(adc);
}

static DEFINE_SIMPLE_DEV_PM_OPS(j706f_adc_pm, j706f_adc_suspend, NULL);

static void j706f_adc_release(void *data)
{
	struct device *dev = data;
	int ret;

	ret = j706f_adc_suspend(dev);
	if (ret)
		dev_err(dev, "Could not confirm microphone shutdown: %d\n", ret);
}

static int j706f_adc_probe(struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	struct j706f_adc *adc;
	int ret;

	if (i2c->addr != 0x35)
		return -ENODEV;
	adc = devm_kzalloc(dev, sizeof(*adc), GFP_KERNEL);
	if (!adc)
		return -ENOMEM;
	mutex_init(&adc->lock);
	i2c_set_clientdata(i2c, adc);
	adc->bus = i2c;
	adc->dvcc = devm_regulator_get_optional(dev, "dvcc");
	if (IS_ERR(adc->dvcc))
		return dev_err_probe(dev, PTR_ERR(adc->dvcc), "Missing digital supply\n");
	adc->avcc = devm_regulator_get_optional(dev, "avcc");
	if (IS_ERR(adc->avcc))
		return dev_err_probe(dev, PTR_ERR(adc->avcc), "Missing analog supply\n");
	ret = devm_add_action_or_reset(dev, j706f_adc_release, dev);
	if (ret)
		return ret;

	return devm_snd_soc_register_component(dev, &j706f_adc_component, NULL, 0);
}

static void j706f_adc_shutdown(struct i2c_client *i2c)
{
	j706f_adc_release(&i2c->dev);
}

static const struct of_device_id j706f_adc_match[] = {
	{ .compatible = "lenovo,tb-j706f-ac108" },
	{}
};
MODULE_DEVICE_TABLE(of, j706f_adc_match);

static struct i2c_driver j706f_adc_driver = {
	.driver = {
		.name = "tb-j706f-ac108",
		.of_match_table = j706f_adc_match,
		.pm = pm_sleep_ptr(&j706f_adc_pm),
	},
	.probe = j706f_adc_probe,
	.shutdown = j706f_adc_shutdown,
};
module_i2c_driver(j706f_adc_driver);

MODULE_DESCRIPTION("Lenovo TB-J706F AC108 capture power sequencing");
MODULE_LICENSE("GPL");
