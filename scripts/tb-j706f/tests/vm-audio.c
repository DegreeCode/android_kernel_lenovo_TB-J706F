// SPDX-License-Identifier: GPL-2.0-only
/* Only the virt test fixture can bind this memory-backed I2C adapter. */
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <sound/soc.h>

static u8 regfile[256] = { [0] = 0x4a };
static u8 ptr;
static unsigned int calls, resets, writes, fault;

static int adc_xfer(struct i2c_adapter *adap, struct i2c_msg *m, int count)
{
	if (count != 1 || m->addr != 0x35 || !m->len || m->len > 2)
		return -EINVAL;
	if (++calls == fault)
		return -EIO;
	if (m->flags & I2C_M_RD) {
		if (m->len != 1)
			return -EINVAL;
		m->buf[0] = regfile[ptr];
		return 1;
	}
	ptr = m->buf[0];
	if (m->len == 1)
		return 1;
	writes++;
	if (ptr == 0 && m->buf[1] == 0x12) {
		resets++;
		memset(regfile + 1, 0, sizeof(regfile) - 1);
	} else {
		regfile[ptr] = m->buf[1];
	}
	return 1;
}

static u32 adc_func(struct i2c_adapter *adap)
{
	return I2C_FUNC_I2C;
}

static const struct i2c_algorithm test_algo = {
	.xfer = adc_xfer,
	.functionality = adc_func,
};

static struct i2c_adapter adapter = {
	.owner = THIS_MODULE,
	.name = "J706F virtual audio",
	.algo = &test_algo,
};

static struct snd_soc_aux_dev aux;
static struct snd_soc_card card = {
	.name = "J706F mock card",
	.owner = THIS_MODULE,
	.aux_dev = &aux,
	.num_aux_devs = 1,
};

static int capture(struct snd_soc_dapm_context *dapm, bool on)
{
	int ret;

	if (on)
		ret = snd_soc_dapm_force_enable_pin(dapm, "AC108 Capture");
	else
		ret = snd_soc_dapm_disable_pin(dapm, "AC108 Capture");
	return ret ?: snd_soc_dapm_sync(dapm);
}

static bool active(void)
{
	return regfile[0x30] == 0x15 && regfile[0x61] == 0x1f &&
	       regfile[0x66] == 0x0f && regfile[0xbb] == 0x0f;
}

static bool idle(void)
{
	return !regfile[0x30] && !regfile[0x61];
}

static int exercise(struct i2c_client *client)
{
	struct snd_soc_dapm_context *dapm = snd_soc_card_to_dapm(&card);
	const struct dev_pm_ops *pm = client->dev.driver->pm;
	unsigned int i;

	if (calls || !pm || !pm->suspend || !card.instantiated)
		return -ENODEV;
	for (i = 1; i <= 32; i++) {
		if (capture(dapm, true) || !active() || calls != 54 * i - 9)
			return -EINVAL;
		if (snd_soc_dapm_sync(dapm) || !active() || calls != 54 * i - 9)
			return -EALREADY;
		if (!(i % 4) && (pm->suspend(&client->dev) || !idle()))
			return -EBUSY;
		if (capture(dapm, false) || !idle() || calls != 54 * i ||
		    resets != 2 * i || writes != 40 * i)
			return -EIO;
	}
	/* DAPM logs failed events. Independently check the simulated gates. */
	regfile[0] = 0x49;
	if (capture(dapm, true) || !idle() || writes != 1280 || capture(dapm, false))
		return -EPERM;
	regfile[0] = 0x4a;
	fault = calls + 38;
	if (capture(dapm, true) || !idle() || resets != 66 || capture(dapm, false))
		return -EBADMSG;
	fault = 0;
	if (capture(dapm, true) || !active())
		return -EINVAL;
	/* Unregister the card while powered and verify the final shutdown. */
	return 0;
}

static int __init audio_test_init(void)
{
	struct device_node *node, *child;
	struct platform_device *parent;
	struct i2c_client *client;
	int ret;

	if (!of_machine_is_compatible("linux,dummy-virt"))
		return -ENODEV;
	node = of_find_node_by_path("/virtual-audio");
	if (!node)
		return -ENODEV;
	ret = -ENODEV;
	child = of_get_child_by_name(node, "audio-codec");
	if (!child)
		goto out_node;
	parent = of_find_device_by_node(node);
	if (!parent)
		goto out_child;
	adapter.dev.parent = &parent->dev;
	device_set_node(&adapter.dev, of_fwnode_handle(node));
	ret = i2c_add_adapter(&adapter);
	if (ret)
		goto out_parent;
	client = i2c_find_device_by_fwnode(of_fwnode_handle(child));
	ret = -ENODEV;
	if (!client)
		goto out_adapter;
	device_lock(&client->dev);
	if (device_is_bound(&client->dev) && i2c_get_clientdata(client))
		ret = 0;
	device_unlock(&client->dev);
	if (ret)
		goto out_client;
	card.dev = &parent->dev;
	aux.dlc.of_node = child;
	ret = snd_soc_register_card(&card);
	if (!ret) {
		ret = exercise(client);
		snd_soc_unregister_card(&card);
		if (!idle() || resets != 68)
			ret = ret ?: -EIO;
	}
	dev_set_drvdata(card.dev, NULL);
out_client:
	put_device(&client->dev);
out_adapter:
	i2c_del_adapter(&adapter);
out_parent:
	put_device(&parent->dev);
out_child:
	of_node_put(child);
out_node:
	of_node_put(node);
	if (ret)
		pr_err("J706F FAIL audio %d calls=%u writes=%u resets=%u\n",
		       ret, calls, writes, resets);
	else
		pr_info("J706F AUDIO PASS 32 DAPM cycles, 8 suspends, two faults, active removal\n");
	return ret;
}

static void __exit audio_test_exit(void)
{
}

module_init(audio_test_init);
module_exit(audio_test_exit);
MODULE_DESCRIPTION("QEMU-only AC108 ASoC sequencing test");
MODULE_LICENSE("GPL");
