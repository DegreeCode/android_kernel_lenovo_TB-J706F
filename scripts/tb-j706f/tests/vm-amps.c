// SPDX-License-Identifier: GPL-2.0-only
/* I2C register model in a virt guest. No PCM route or DSP program. */
#include <linux/device/driver.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/driver.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/unaligned.h>
#include <sound/cs35l41.h>

struct amp {
	struct i2c_client *client;
	int irq;
	u32 reads;
	u32 writes;
	bool global;
	bool power;
	bool peak;
	bool protection;
};

static struct amp amps[4];
static struct gpio_desc *line;
static unsigned int transfers, failed_at, failed_reg;
static bool failed;

static void irq_noop(struct irq_data *d)
{
}

static int irq_type(struct irq_data *d, unsigned int type)
{
	return type == IRQ_TYPE_LEVEL_LOW ? 0 : -EINVAL;
}

static struct irq_chip amp_irq = {
	.name = "vm-amp-irq",
	.irq_mask = irq_noop,
	.irq_unmask = irq_noop,
	.irq_set_type = irq_type,
};

static u32 amp_read(u32 reg)
{
	switch (reg) {
	case CS35L41_DEVID:
		return CS35L41_CHIP_ID;
	case CS35L41_REVID:
		return CS35L41_REVID_B2;
	case CS35L41_OTPID:
		return 1;
	case CS35L41_IRQ1_STATUS4:
		return CS35L41_OTP_BOOT_DONE;
	default:
		return 0;
	}
}

static int amp_write(struct amp *a, u32 reg, u32 v)
{
	a->writes++;
	switch (reg) {
	case CS35L41_PWR_CTRL1:
		a->global |= !!(v & CS35L41_GLOBAL_EN_MASK);
		break;
	case CS35L41_PWR_CTRL2:
		a->power |= !!(v & CS35L41_AMP_EN_MASK);
		break;
	case CS35L41_BSTCVRT_PEAK_CUR:
		a->peak = (v & CS35L41_BST_IPK_MASK) == 44;
		break;
	case CS35L41_IRQ1_MASK1:
		a->protection = v == CS35L41_INT1_MASK_DEFAULT;
		break;
	}
	return 0;
}

static int amp_xfer(struct i2c_adapter *adap, struct i2c_msg *m, int count)
{
	unsigned int slot = m->addr - 0x40;
	unsigned int n;
	u32 reg;
	int ret;

	if (slot >= ARRAY_SIZE(amps) || m->len < 4 || m->flags & I2C_M_RD)
		return -EINVAL;
	if (gpiod_get_raw_value_cansleep(line) != 1)
		return -ENXIO;
	reg = get_unaligned_be32(m->buf);
	if (++transfers == failed_at) {
		failed = true;
		failed_reg = reg;
		return -EIO;
	}
	if (count == 2 && m->len == 4 && (m[1].flags & I2C_M_RD) &&
	    m[1].addr == m->addr && !(m[1].len % 4)) {
		for (n = 0; n < m[1].len; n += 4)
			put_unaligned_be32(amp_read(reg + n), m[1].buf + n);
		amps[slot].reads++;
		return count;
	}
	if (count != 1 || m->len < 8 || m->len % 4)
		return -EIO;
	for (n = 4; n < m->len; n += 4) {
		ret = amp_write(&amps[slot], reg + n - 4, get_unaligned_be32(m->buf + n));
		if (ret)
			return ret;
	}
	return 1;
}

static u32 amp_func(struct i2c_adapter *adap)
{
	return I2C_FUNC_I2C;
}

static const struct i2c_algorithm algo = {
	.xfer = amp_xfer,
	.functionality = amp_func,
};

static struct i2c_adapter adapter = {
	.owner = THIS_MODULE,
	.name = "Virtual CS35L41 bank",
	.algo = &algo,
};

static void amp_remove(struct amp *a)
{
	if (a->client) {
		i2c_unregister_device(a->client);
		a->client = NULL;
	}
	if (a->irq > 0) {
		irq_set_chip_and_handler(a->irq, NULL, NULL);
		irq_free_descs(a->irq, 1);
		a->irq = 0;
	}
}

static int amp_probe(int n)
{
	struct amp *a = &amps[n];
	struct i2c_board_info info = {
		I2C_BOARD_INFO("cs35l41", 0x40 + n),
	};
	struct device_node *node;
	struct i2c_client *client;
	char path[48];
	bool bound;
	int ret;

	memset(a, 0, sizeof(*a));
	transfers = 0;
	failed = false;
	a->irq = irq_alloc_descs(-1, 1, 1, NUMA_NO_NODE);
	if (a->irq < 0)
		return a->irq;
	irq_set_chip_and_handler(a->irq, &amp_irq, handle_simple_irq);
	irq_clear_status_flags(a->irq, IRQ_NOREQUEST);
	ret = irq_set_irq_type(a->irq, IRQ_TYPE_LEVEL_LOW);
	if (ret)
		return ret;
	snprintf(path, sizeof(path), "/amp-bank/amplifier@4%d", n);
	node = of_find_node_by_path(path);
	if (!node)
		return -ENODEV;
	info.fwnode = of_fwnode_handle(node);
	info.irq = a->irq;
	client = i2c_new_client_device(&adapter, &info);
	of_node_put(node);
	if (IS_ERR(client))
		return PTR_ERR(client);
	a->client = client;
	device_lock(&client->dev);
	bound = device_is_bound(&client->dev) && i2c_get_clientdata(client);
	device_unlock(&client->dev);
	if (a->power || a->global)
		return -EPERM;
	if (failed_at) {
		if (!failed)
			return -ENODATA;
		if (bound) {
			pr_err("amp ignored transfer %u at %#x\n", failed_at, failed_reg);
			return -EBADMSG;
		}
	} else if (!bound || !a->reads || !a->writes || !a->peak || !a->protection) {
		return -EINVAL;
	}
	return 0;
}

static int amp_order(unsigned int first, unsigned int second, unsigned int third)
{
	unsigned int order[] = { first, second, third, 6 - first - second - third };
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(amps); i++) {
		ret = amp_probe(i);
		if (ret)
			return ret;
	}
	for (i = 0; i < ARRAY_SIZE(amps); i++) {
		amp_remove(&amps[order[i]]);
		if (gpiod_get_raw_value_cansleep(line) != (i != ARRAY_SIZE(amps) - 1)) {
			pr_err("reset level changed with %u peers left\n", 3 - i);
			return -EBUSY;
		}
	}
	return 0;
}

static int amp_bank(void)
{
	unsigned int i, j, k, n, ignored = 0;
	int ret;

	for (i = 0; i < 4; i++)
		for (j = 0; j < 4; j++)
			for (k = 0; k < 4; k++) {
				if (i == j || i == k || j == k)
					continue;
				ret = amp_order(i, j, k);
				if (ret)
					return ret;
			}
	pr_info("J706F AMPS PASS 24 removal orders without early reset\n");

	for (i = 0; i < 3; i++) {
		ret = amp_probe(i);
		if (ret)
			return ret;
	}
	n = transfers;
	if (n < 60 || n > 256)
		return -EINVAL;
	for (failed_at = 1; failed_at <= n; failed_at++) {
		ret = amp_probe(3);
		if (ret == -EBADMSG)
			ignored++;
		else if (ret)
			return ret;
		amp_remove(&amps[3]);
		if (gpiod_get_raw_value_cansleep(line) != 1)
			return -EBUSY;
	}
	if (ignored) {
		pr_err("accepted %u of %u I2C failures\n", ignored, n);
		return -EBADMSG;
	}
	failed_at = 0;
	ret = amp_probe(3);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(amps); i++)
		amp_remove(&amps[i]);
	if (gpiod_get_raw_value_cansleep(line) != 0)
		return -EIO;
	pr_info("J706F AMPS PASS %u transfer failures with 3 peers and rebind\n", n);
	return 0;
}

static int __init amp_test(void)
{
	struct platform_device *parent;
	struct gpio_device *gpio;
	struct device_node *node;
	int ret, i;

	if (!of_machine_is_compatible("linux,dummy-virt"))
		return -ENODEV;
	node = of_find_node_by_path("/virtual-audio");
	if (!node)
		return -ENODEV;
	parent = of_find_device_by_node(node);
	of_node_put(node);
	if (!parent)
		return -ENODEV;
	ret = -ENODEV;
	node = of_find_node_by_path("/pl061@9030000");
	if (!node)
		goto out_parent;
	gpio = gpio_device_find_by_fwnode(of_fwnode_handle(node));
	of_node_put(node);
	if (!gpio)
		goto out_parent;
	line = gpio_device_get_desc(gpio, 0);
	if (IS_ERR(line))
		goto out_gpio;
	adapter.dev.parent = &parent->dev;
	ret = i2c_add_adapter(&adapter);
	if (ret)
		goto out_gpio;
	ret = amp_bank();
	for (i = 0; i < ARRAY_SIZE(amps); i++)
		amp_remove(&amps[i]);
	i2c_del_adapter(&adapter);
out_gpio:
	gpio_device_put(gpio);
out_parent:
	put_device(&parent->dev);
	if (ret)
		pr_err("J706F FAIL virtual CS35L41 bank %d\n", ret);
	else
		pr_info("J706F AMPS PASS 4 CS35L41s and no amplifier enabled\n");
	return ret;
}

static void __exit amp_done(void)
{
}

module_init(amp_test);
module_exit(amp_done);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("QEMU-only shared reset and CS35L41 test");
