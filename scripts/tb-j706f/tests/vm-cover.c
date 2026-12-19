// SPDX-License-Identifier: GPL-2.0-only
/* Paired software HID controllers. This test module only runs on ARM virt. */
#include <linux/delay.h>
#include <linux/device/driver.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include "cover-data.h"

#define POWER_OP	8
#define RESET_OP	1
#define MAX_PACKET	64
#define SET_REPORT	3
#define GET_REPORT	2

struct virtual_hid {
	u16 address, vendor, product;
	const u8 *descriptor;
	size_t length;
	int irq;
	int wake_attempts, reset_attempts;
	int wake_nacks, reset_nacks;
	int fault;
	u8 input[MAX_PACKET];
};

static struct virtual_hid controllers[] = {
	{ .address = 0x60, .vendor = 0x04f3, .product = 0x3164,
	  .descriptor = touchpad_desc, .length = sizeof(touchpad_desc) },
	{ .address = 0x61, .vendor = 0x17ef, .product = 0x610b,
	  .descriptor = keyboard_desc, .length = sizeof(keyboard_desc) },
};

static const struct property_entry pad_props[] = {
	PROPERTY_ENTRY_STRING("compatible", "lenovo,tb-j706f-touchpad"),
	PROPERTY_ENTRY_U32("hid-descr-addr", 1),
	PROPERTY_ENTRY_U32("post-power-on-delay-ms", 100),
	{}
};

static const struct property_entry kbd_props[] = {
	PROPERTY_ENTRY_STRING("compatible", "lenovo,tb-j706f-keyboard"),
	PROPERTY_ENTRY_U32("hid-descr-addr", 1),
	PROPERTY_ENTRY_U32("post-power-on-delay-ms", 100),
	{}
};

static const struct software_node nodes[] = {
	{ .name = "mock-touchpad", .properties = pad_props },
	{ .name = "mock-keyboard", .properties = kbd_props },
};

static void irq_noop(struct irq_data *d)
{
}

static int irq_type(struct irq_data *d, unsigned int type)
{
	return type == IRQ_TYPE_EDGE_FALLING ? 0 : -EINVAL;
}

static struct irq_chip fixture_irq = {
	.name = "mock-i2c-irq",
	.irq_mask = irq_noop,
	.irq_unmask = irq_noop,
	.irq_set_type = irq_type,
	.flags = IRQCHIP_SKIP_SET_WAKE,
};

static int supply_report(struct virtual_hid *h, struct i2c_msg *msgs)
{
	u8 *data = msgs[1].buf;
	size_t n = msgs[1].len;
	__le16 desc[] = {
		30, 0x100, h->length, 2, 3, MAX_PACKET, 4, MAX_PACKET, 5, 6,
		h->vendor, h->product, 1, 0, 0,
	};
	u16 reg;

	if (msgs[0].len < 2 || !(msgs[1].flags & I2C_M_RD))
		return -EPROTO;
	reg = get_unaligned_le16(msgs[0].buf);
	memset(data, 0, n);
	if (reg == 1 && n == sizeof(desc)) {
		memcpy(data, desc, n);
	} else if (reg == 2 && n == h->length) {
		memcpy(data, h->descriptor, n);
	} else if (reg == 5 && msgs[0].len >= 4 && msgs[0].buf[3] == GET_REPORT && n >= 3) {
		/* A feature request from hid-multitouch on the pointing interface. */
		u8 id = msgs[0].buf[2] & 15;

		put_unaligned_le16(n, data);
		data[2] = id;
		if (id == 7 && n > 3)
			data[3] = 5;
	} else {
		return -EOPNOTSUPP;
	}
	return 2;
}

static int hid_transfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int count)
{
	struct virtual_hid *h;
	u8 *data = msgs[0].buf;
	size_t n = msgs[0].len;
	u16 reg;

	if (msgs[0].addr < 0x60 || msgs[0].addr > 0x61)
		return -ENXIO;
	h = &controllers[msgs[0].addr - 0x60];
	if (count == 2)
		return supply_report(h, msgs);
	if (count != 1)
		return -EINVAL;
	if (msgs[0].flags & I2C_M_RD) {
		if (n > sizeof(h->input))
			return -EMSGSIZE;
		memcpy(data, h->input, n);
		return 1;
	}
	if (n < 4)
		return -EIO;
	reg = get_unaligned_le16(data);
	if (reg == 4)
		return 1;
	if (reg != 5)
		return -EINVAL;
	switch (data[3]) {
	case POWER_OP:
		if (n != 4 || data[2] > 1)
			return -EIO;
		if (data[2])
			return 1;
		h->wake_attempts++;
		if (h->fault)
			return h->fault;
		return h->wake_attempts <= h->wake_nacks ? -ENXIO : 1;
	case RESET_OP:
		if (n != 4 || data[2])
			return -EIO;
		h->reset_attempts++;
		if (h->reset_attempts <= h->reset_nacks)
			return -ENXIO;
		memset(h->input, 0, sizeof(h->input));
		if (generic_handle_irq_safe(h->irq))
			return -EIO;
		return 1;
	case SET_REPORT:
		return 1;
	default:
		return -EOPNOTSUPP;
	}
}

static u32 hid_functionality(struct i2c_adapter *adapter)
{
	return I2C_FUNC_I2C | I2C_FUNC_SMBUS_EMUL;
}

static const struct i2c_algorithm hid_algorithm = {
	.xfer = hid_transfer,
	.functionality = hid_functionality,
};

static struct i2c_adapter adapter = {
	.owner = THIS_MODULE,
	.algo = &hid_algorithm,
	.name = "Virtual cover transport",
};

static int exercise_pm(struct i2c_client *client, struct virtual_hid *h)
{
	const struct dev_pm_ops *pm = client->dev.driver->pm;
	static const struct {
		int power, reset, fault, result, power_calls, reset_calls;
	} trials[] = {
		{ 0, 0, 0, 0, 1, 1 },
		{ 1, 1, 0, 0, 2, 2 },
		{ 2, 2, 0, 0, 3, 3 },
		{ 3, 0, 0, -ENXIO, 3, 0 },
		{ 0, 3, 0, -ENXIO, 1, 3 },
		{ 0, 0, -ETIMEDOUT, -ETIMEDOUT, 1, 0 },
		{ 0, 0, -EIO, -EIO, 1, 0 },
		{ 0, 0, 0, 0, 1, 1 },
	};
	int ret;

	if (!pm || !pm->suspend || !pm->resume || !device_may_wakeup(&client->dev))
		return -ENODEV;
	for (size_t i = 0; i < ARRAY_SIZE(trials); i++) {
		ret = pm->suspend(&client->dev);
		if (ret)
			return ret;
		h->wake_attempts = 0;
		h->reset_attempts = 0;
		h->wake_nacks = trials[i].power;
		h->reset_nacks = trials[i].reset;
		h->fault = trials[i].fault;
		ret = pm->resume(&client->dev);
		synchronize_irq(h->irq);
		if (ret != trials[i].result || h->wake_attempts != trials[i].power_calls ||
		    h->reset_attempts != trials[i].reset_calls) {
			pr_err("J706F HID trial %zu returned %d, power %d reset %d\n", i,
			       ret, h->wake_attempts, h->reset_attempts);
			return -EPROTO;
		}
	}
	return 0;
}

static atomic_t listeners = ATOMIC_INIT(0);
static atomic_t presses = ATOMIC_INIT(0);
static atomic_t releases = ATOMIC_INIT(0);

static void observe(struct input_handle *handle, unsigned int type, unsigned int code, int value)
{
	if (type == EV_KEY && code == KEY_A) {
		if (value == 1)
			atomic_inc(&presses);
		else if (!value)
			atomic_inc(&releases);
	}
}

static int attach_listener(struct input_handler *handler, struct input_dev *dev,
			   const struct input_device_id *id)
{
	struct input_handle *handle;
	int ret;

	if (!test_bit(KEY_A, dev->keybit))
		return -ENODEV;
	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;
	handle->dev = dev;
	handle->handler = handler;
	handle->name = "synthetic-key";
	ret = input_register_handle(handle);
	if (ret)
		goto free;
	ret = input_open_device(handle);
	if (ret)
		goto unregister;
	atomic_inc(&listeners);
	return 0;

unregister:
	input_unregister_handle(handle);
free:
	kfree(handle);
	return ret;
}

static void detach_listener(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	atomic_dec(&listeners);
	kfree(handle);
}

static const struct input_device_id keyboard_ids[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_BUS | INPUT_DEVICE_ID_MATCH_VENDOR |
			 INPUT_DEVICE_ID_MATCH_PRODUCT,
		.bustype = BUS_I2C,
		.vendor = 0x17ef,
		.product = 0x610b,
	},
	{}
};

static struct input_handler keyboard_listener = {
	.event = observe,
	.connect = attach_listener,
	.disconnect = detach_listener,
	.name = "virtual-keyboard-listener",
	.id_table = keyboard_ids,
};

static int send_report(struct virtual_hid *h, unsigned int size, u8 id, u8 status, u8 code)
{
	int ret;

	synchronize_irq(h->irq);
	memset(h->input, 0, sizeof(h->input));
	put_unaligned_le16(size, h->input);
	h->input[2] = id;
	h->input[3] = status;
	h->input[5] = code;
	ret = generic_handle_irq_safe(h->irq);
	synchronize_irq(h->irq);
	return ret;
}

static int wait_keys(int wanted)
{
	for (int n = 0; n < 250; n++) {
		usleep_range(2000, 4000);
		if (atomic_read(&listeners) == wanted)
			return 0;
	}
	return -ETIMEDOUT;
}

static int exercise_keys(struct virtual_hid *h)
{
	/* A cut-off status and an ordinary key cannot manufacture an attachment. */
	if (atomic_read(&listeners) || send_report(h, 8, 6, 1, 0) ||
	    send_report(h, 11, 3, 0, 4))
		return -EIO;
	msleep(20);
	if (atomic_read(&listeners) || atomic_read(&presses))
		return -EPROTO;

	for (int n = 0; n < 64; n++) {
		if (send_report(h, 9, 6, 1, 0) || (n % 2 && wait_keys(1))) {
			pr_err("J706F fixture missing keyboard on cycle %d\n", n);
			return -ENODEV;
		}

		/* Repeat the status without resetting any key information. */
		if (send_report(h, 9, 6, 0xc1, 0) || send_report(h, 11, 3, 0, 4) ||
		    atomic_read(&presses) != n + 1 ||
		    (n % 3 && send_report(h, 11, 3, 0, 0))) {
			pr_err("J706F fixture cycle %d produced %d presses and %d releases\n",
			       n, atomic_read(&presses), atomic_read(&releases));
			return -EIO;
		}
		/* Detach with a held key every third cycle. Do not retain its state. */
		if (send_report(h, 9, 6, 0x80, 0) || wait_keys(0) ||
		    atomic_read(&releases) != n + 1)
			return -EBUSY;
	}
	/* Race the final deferred attach with controller teardown. */
	return send_report(h, 9, 6, 1, 0);
}

static int check_controller(int index)
{
	struct virtual_hid *h = &controllers[index];
	struct i2c_board_info info = {
		I2C_BOARD_INFO("hid-over-i2c", h->address),
		.swnode = &nodes[index],
		.flags = I2C_CLIENT_WAKE,
	};
	struct i2c_client *client;
	int ret;

	h->irq = irq_alloc_descs(-1, 1, 1, NUMA_NO_NODE);
	if (h->irq < 0)
		return h->irq;
	irq_set_chip_and_handler(h->irq, &fixture_irq, handle_simple_irq);
	irq_clear_status_flags(h->irq, IRQ_NOREQUEST);
	ret = irq_set_irq_type(h->irq, IRQ_TYPE_EDGE_FALLING);
	if (ret)
		goto free_desc;
	info.irq = h->irq;
	client = i2c_new_client_device(&adapter, &info);
	if (IS_ERR(client)) {
		ret = PTR_ERR(client);
		goto free_desc;
	}
	ret = -ENODEV;
	/* Both the I2C and the HID drivers may defer probing. */
	wait_for_device_probe();
	if (client->dev.driver && i2c_get_clientdata(client)) {
		synchronize_irq(h->irq);
		if (h->reset_attempts && h->wake_attempts)
			ret = exercise_pm(client, h);
		if (!ret && index == 1)
			ret = exercise_keys(h);
	}
	i2c_unregister_device(client);
	if (atomic_read(&listeners))
		ret = -EBUSY;
free_desc:
	irq_set_chip_and_handler(h->irq, NULL, NULL);
	irq_free_descs(h->irq, 1);
	return ret;
}

static int __init vm_cover_init(void)
{
	int ret;

	if (!of_machine_is_compatible("linux,dummy-virt"))
		return -ENODEV;
	ret = input_register_handler(&keyboard_listener);
	if (ret)
		return ret;
	ret = i2c_add_adapter(&adapter);
	if (ret) {
		input_unregister_handler(&keyboard_listener);
		return ret;
	}
	for (int i = 0; i < ARRAY_SIZE(controllers); i++) {
		ret = check_controller(i);
		if (ret) {
			pr_err("J706F HID mock endpoint %d failed (%d)\n", i, ret);
			break;
		}
	}
	i2c_del_adapter(&adapter);
	input_unregister_handler(&keyboard_listener);
	if (ret)
		return ret;
	pr_info("J706F KEYS PASS 64 virtual attachments and input event pairs\n");
	pr_info("J706F COVER PASS two interfaces, 16 suspend/resume cases, original layouts=%d\n",
		INSTALLED_DESCRIPTORS);
	return 0;
}

static void __exit vm_cover_exit(void)
{
}
module_init(vm_cover_init);
module_exit(vm_cover_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Virtual I2C HID cover transport for QEMU");
