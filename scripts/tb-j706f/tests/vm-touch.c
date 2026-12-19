// SPDX-License-Identifier: GPL-2.0-only
/* GT7386 I2C packets and a software DRM panel in a disposable virt machine. */
#include <linux/device/driver.h>
#include <linux/i2c.h>
#include <linux/input/mt.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/module.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/unaligned.h>
#include <drm/drm_panel.h>
#include <drm/drm_connector.h>

static u8 packet[88];
static int transfers, attempts, failures, header_acks, gesture_acks, arms, boots;
static int wake_down, wake_up, rejected;
static u16 fail_at;
static struct input_dev *touch, *pen;
static struct i2c_client *client;
static struct drm_panel *panel;

struct virt_panel {
	struct drm_panel panel;
};

static const struct drm_panel_funcs ops = {};

static void checksum(u8 *data, int size)
{
	u8 sum = 0;
	int i;

	for (i = 0; i < size - 1; i++)
		sum += data[i];
	data[size - 1] = -sum;
}

static int transfer(struct i2c_adapter *bus, struct i2c_msg *m, int count)
{
	u16 reg;

	transfers++;
	if (m->addr != 0x5d || m->flags || m->len < 2)
		goto bad;
	reg = get_unaligned_be16(m->buf);
	if (reg == fail_at && count == 2) {
		attempts++;
		if (failures > 0) {
			failures--;
			return -EIO;
		}
	}
	if (count == 2 && m->len == 2 && m[1].addr == m->addr && m[1].flags == I2C_M_RD) {
		u8 *buf = m[1].buf;

		if (reg == 0x8240 && m[1].len == 12) {
			memset(buf, 0, 12);
			memcpy(buf, "7386", 4);
			checksum(buf, 12);
			boots++;
			return 2;
		}
		if ((reg == 0x824d || reg == 0x824f) &&
		    reg - 0x824d + m[1].len <= sizeof(packet)) {
			memcpy(buf, packet + (reg - 0x824d), m[1].len);
			return 2;
		}
	}
	if (count == 1) {
		if (reg == 0x8040 && m->len == 5 && !memcmp(m->buf + 2, "\x08\0\xf8", 3)) {
			arms++;
			return 1;
		}
		if (reg == 0x824d && (m->len == 3 || m->len == 4) && !m->buf[2]) {
			if (m->len == 4) {
				if (m->buf[3])
					goto bad;
				header_acks++;
			} else {
				gesture_acks++;
			}
			memset(packet, 0, sizeof(packet));
			return 1;
		}
	}
bad:
	rejected++;
	return -EPERM;
}

static u32 support(struct i2c_adapter *bus)
{
	return I2C_FUNC_I2C;
}

static const struct i2c_algorithm algo = {
	.xfer = transfer,
	.functionality = support,
};

static struct i2c_adapter adapter = {
	.name = "Virtual GT7386",
	.algo = &algo,
	.owner = THIS_MODULE,
};

static void noop(struct irq_data *irq)
{
}

static int falling(struct irq_data *irq, unsigned int type)
{
	return type == IRQ_TYPE_EDGE_FALLING ? 0 : -EINVAL;
}

static struct irq_chip chip = {
	.name = "virtual-touch",
	.irq_mask = noop,
	.irq_unmask = noop,
	.irq_set_type = falling,
	.flags = IRQCHIP_SKIP_SET_WAKE,
};

static int map(struct irq_domain *d, unsigned int irq, irq_hw_number_t hw)
{
	irq_set_chip_and_handler(irq, &chip, handle_simple_irq);
	return 0;
}

static const struct irq_domain_ops irq_ops = {
	.map = map,
	.xlate = irq_domain_xlate_twocell,
};

static void listen(struct input_handle *h, unsigned int type, unsigned int code, int value)
{
	if (type == EV_KEY && code == KEY_WAKEUP) {
		if (value == 1)
			wake_down++;
		else if (!value)
			wake_up++;
	}
}

static int attach(struct input_handler *handler, struct input_dev *dev,
		  const struct input_device_id *id)
{
	struct input_handle *handle;
	struct input_dev **endpoint;
	int ret;

	if (!dev->dev.parent || dev->dev.parent->parent != &adapter.dev || !dev->name)
		return -ENODEV;
	if (!strcmp(dev->name, "Goodix GT7386"))
		endpoint = &touch;
	else if (!strcmp(dev->name, "Goodix GT7386 Pen"))
		endpoint = &pen;
	else
		return -ENODEV;
	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;
	handle->dev = dev;
	handle->handler = handler;
	handle->name = "virtual-contact";
	ret = input_register_handle(handle);
	if (ret)
		goto free;
	ret = input_open_device(handle);
	if (ret) {
		input_unregister_handle(handle);
		goto free;
	}
	*endpoint = dev;
	return 0;
free:
	kfree(handle);
	return ret;
}

static void detach(struct input_handle *h)
{
	if (h->dev == touch)
		touch = NULL;
	if (h->dev == pen)
		pen = NULL;
	input_close_device(h);
	input_unregister_handle(h);
	kfree(h);
}

static const struct input_device_id devices[] = {
	{ .flags = INPUT_DEVICE_ID_MATCH_BUS, .bustype = BUS_I2C },
	{}
};

static struct input_handler listener = {
	.name = "virtual-touch",
	.connect = attach,
	.disconnect = detach,
	.id_table = devices,
	.event = listen,
};

static int send(void)
{
	int ret = generic_handle_irq_safe(client->irq);

	synchronize_irq(client->irq);
	return ret;
}

static void report(int n, int shift, bool stylus)
{
	unsigned int i, len = 4 + n * 8;

	memset(packet, 0, sizeof(packet));
	packet[0] = 0x80;
	packet[1] = n;
	for (i = 0; i < n; i++) {
		u8 *p = packet + 2 + i * 8;
		int index = (i + shift) % n;

		p[0] = 2 + 11 * index;
		put_unaligned_le16(index == 9 ? 2560 : 230 * index, p + 1);
		put_unaligned_le16(index == 9 ? 1600 : 122 * index, p + 3);
		put_unaligned_le16(5 + index, p + 5);
	}
	if (stylus) {
		u8 *p = packet + 2 + n * 8;

		len += 12;
		packet[1] = 0x20 | (n + 1);
		p[0] = 0x80;
		put_unaligned_le16(1540, p + 1);
		put_unaligned_le16(970, p + 3);
		put_unaligned_le16(4096, p + 5);
		put_unaligned_le16(-3200, p + 7);
		put_unaligned_le16(4500, p + 9);
		packet[len - 2] = 0x30;
	}
	checksum(packet + 1, len - 1);
}

static int active(void)
{
	unsigned int count = 0;
	int i;

	for (i = 0; i < touch->mt->num_slots; i++)
		count += input_mt_is_active(&touch->mt->slots[i]);
	return count;
}

static int contacts(void)
{
	int i, n, ids[10];

	if (!touch->mt || touch->mt->num_slots != 10 ||
	    input_abs_get_max(touch, ABS_MT_POSITION_X) != 2560 ||
	    input_abs_get_max(touch, ABS_MT_POSITION_Y) != 1600)
		return -ERANGE;
	for (n = 0; n < 64; n++) {
		report(10, n, false);
		if (send() || active() != 10 || header_acks != n + 1)
			return -EIO;
		for (i = 0; i < 10; i++) {
			struct input_mt_slot *slot = &touch->mt->slots[i];
			int tracking = input_mt_get_value(slot, ABS_MT_TRACKING_ID);

			if (input_mt_get_value(slot, ABS_MT_POSITION_X) != (i == 9 ? 2560 : i * 230) ||
			    input_mt_get_value(slot, ABS_MT_POSITION_Y) != (i == 9 ? 1600 : i * 122))
				return -ERANGE;
			if (n && ids[i] != tracking)
				return -ESTALE;
			ids[i] = tracking;
		}
	}
	report(9, 0, true);
	if (send() || active() != 9 || !test_bit(BTN_STYLUS, pen->key) ||
	    !test_bit(BTN_STYLUS2, pen->key) || !test_bit(BTN_TOOL_PEN, pen->key) ||
	    !test_bit(BTN_TOUCH, pen->key) || input_abs_get_val(pen, ABS_X) != 1540 ||
	    input_abs_get_val(pen, ABS_Y) != 970 || input_abs_get_val(pen, ABS_PRESSURE) != 4096 ||
	    input_abs_get_val(pen, ABS_TILT_X) != -32 || input_abs_get_val(pen, ABS_TILT_Y) != 45)
		return -EBADMSG;
	report(1, 0, false);
	packet[11]++;
	if (send() || active() != 9 || !test_bit(BTN_TOUCH, pen->key))
		return -EPROTO;
	drm_panel_unprepare(panel);
	if (active() || test_bit(BTN_TOUCH, pen->key) || test_bit(BTN_TOOL_PEN, pen->key))
		return -EBUSY;
	drm_panel_prepare(panel);
	if (boots != 2)
		return -EHOSTDOWN;
	pr_info("J706F CONTACTS PASS 64 rotations, 10 slots, pen pressure, tilt and buttons\n");
	return 0;
}

static void gesture(u8 code)
{
	memset(packet, 0, sizeof(packet));
	packet[0] = 0x20;
	packet[2] = code;
	checksum(packet, 37);
}

static int bus_recovery(void)
{
	unsigned int i;
	int missed = 0;

	for (i = 0; i < 2; i++) {
		int acks = header_acks;

		attempts = 0;
		fail_at = i ? 0x824f : 0x824d;
		failures = 2;
		report(4 + i, 0, false);
		if (send() || attempts != 3 || failures || active() != 4 + i ||
		    header_acks != acks + 1)
			missed++;
		fail_at = 0;
		report(9, 0, true);
		if (send() || active() != 9 || !test_bit(BTN_TOUCH, pen->key))
			return -EPROTO;
		attempts = 0;
		acks = header_acks;
		fail_at = i ? 0x824f : 0x824d;
		failures = 3;
		report(0, 0, false);
		if (send() || attempts != 3 || failures || active() ||
		    test_bit(BTN_TOUCH, pen->key) || test_bit(BTN_TOOL_PEN, pen->key) ||
		    header_acks != acks + 1)
			missed++;
		fail_at = 0;
		report(0, 0, false);
		if (send() || active())
			return -EIO;
	}
	if (missed) {
		pr_err("J706F touch missed %d transient or failed report cases\n", missed);
		return -EIO;
	}
	pr_info("J706F RECOVERY PASS four report faults without stuck fingers or pen\n");
	return 0;
}

static int doze(void)
{
	struct device *dev = &client->dev;
	const struct dev_pm_ops *pm = dev->driver->pm;
	int count, ret;

	if (!pm || !pm->suspend || !pm->resume || !device_can_wakeup(dev) ||
	    device_may_wakeup(dev) || !test_bit(KEY_WAKEUP, touch->keybit))
		return -ENODEV;
	ret = device_set_wakeup_enable(dev, true);
	if (ret)
		return ret;
	drm_panel_unprepare(panel);
	if (arms != 1)
		return -ENOENT;
	gesture(0x63);
	if (send() || wake_down || wake_up || arms != 2)
		return -EBADMSG;
	attempts = 0;
	fail_at = 0x824d;
	failures = 2;
	gesture(0xcc);
	if (send() || attempts != 3 || wake_down != 1 || wake_up != 1 || arms != 3)
		return -EPROTO;
	fail_at = 0;
	ret = pm->suspend(dev);
	if (ret)
		return ret;
	count = transfers;
	gesture(0xcc);
	if (send() || transfers != count || wake_down != 1)
		return -EBUSY;
	ret = pm->resume(dev);
	if (ret || wake_down != 2 || wake_up != 2 || arms != 4 || gesture_acks != 3)
		return ret ?: -ENODATA;
	drm_panel_prepare(panel);
	if (boots != 3)
		return -EHOSTDOWN;
	pr_info("J706F DOZE PASS filtered gestures and deferred wake after resume\n");
	return device_set_wakeup_enable(dev, false);
}

static struct platform_device *lookup(const char *name)
{
	struct device_node *node = of_find_node_by_path(name);
	struct platform_device *pdev;

	if (!node)
		return NULL;
	pdev = of_find_device_by_node(node);
	of_node_put(node);
	return pdev;
}

static int run(void)
{
	struct device_node *node;
	int ret;

	node = of_find_node_by_path("/virtual-touch/touchscreen@5d");
	if (!node)
		return -ENOENT;
	client = i2c_find_device_by_fwnode(of_fwnode_handle(node));
	of_node_put(node);
	if (!client)
		return -ENODEV;
	device_lock(&client->dev);
	ret = device_is_bound(&client->dev) && touch && pen ? 0 : -ENODEV;
	device_unlock(&client->dev);
	if (!ret)
		ret = contacts();
	if (!ret)
		ret = bus_recovery();
	if (!ret)
		ret = doze();
	put_device(&client->dev);
	return ret;
}

static int panel_probe(struct platform_device *pdev)
{
	struct virt_panel *ctx;

	ctx = devm_drm_panel_alloc(&pdev->dev, struct virt_panel, panel, &ops,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);
	panel = &ctx->panel;
	drm_panel_add(panel);
	drm_panel_prepare(panel);
	return 0;
}

static void panel_remove(struct platform_device *pdev)
{
	if (panel->prepared)
		drm_panel_unprepare(panel);
	drm_panel_remove(panel);
	panel = NULL;
}

static const struct of_device_id panel_match[] = {
	{ .compatible = "linux,j706f-test-panel" },
	{}
};

static struct platform_driver panel_driver = {
	.driver = {
		.name = "j706f-virt-panel",
		.of_match_table = panel_match,
	},
	.probe = panel_probe,
	.remove = panel_remove,
};

static int __init start(void)
{
	struct platform_device *parent;
	struct device_node *node;
	struct irq_domain *domain;

	int irq, ret = -ENODEV;

	if (!of_machine_is_compatible("linux,dummy-virt") || !is_module_sig_enforced())
		return -ENODEV;
	node = of_find_node_by_path("/virtual-touch-irq");
	if (!node)
		return -ENODEV;
	domain = irq_domain_create_linear(of_fwnode_handle(node), 10, &irq_ops, NULL);
	of_node_put(node);
	if (!domain)
		return -ENODEV;
	parent = lookup("/virtual-touch");
	if (!parent)
		goto out;
	ret = platform_driver_register(&panel_driver);
	if (ret)
		goto out;
	if (!panel) {
		ret = -ENODEV;
		goto out_panel;
	}
	ret = input_register_handler(&listener);
	if (ret)
		goto out_panel;
	adapter.dev.parent = &parent->dev;
	device_set_node(&adapter.dev, dev_fwnode(&parent->dev));
	ret = i2c_add_adapter(&adapter);
	if (ret)
		goto out_listener;
	ret = run();
	i2c_del_adapter(&adapter);
out_listener:
	input_unregister_handler(&listener);
out_panel:
	platform_driver_unregister(&panel_driver);
out:
	if (parent)
		put_device(&parent->dev);
	irq = irq_find_mapping(domain, 9);
	if (irq)
		irq_dispose_mapping(irq);
	irq_domain_remove(domain);
	if (rejected || ret) {
		pr_err("J706F FAIL touch %d rejected=%d transfers=%d boots=%d arms=%d\n",
		       ret, rejected, transfers, boots, arms);
		return ret ?: -EPERM;
	}
	pr_info("J706F TOUCH PASS simulated panel and GT7386\n");
	return 0;
}

static void __exit done(void)
{
}

module_init(start);
module_exit(done);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("GT7386 virtual touch and panel transition test");
