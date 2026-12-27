/*
 * HID over I2C protocol implementation
 *
 * Copyright (c) 2012 Benjamin Tissoires <benjamin.tissoires@gmail.com>
 * Copyright (c) 2012 Ecole Nationale de l'Aviation Civile, France
 * Copyright (c) 2012 Red Hat, Inc
 *
 * This code is partly based on "USB HID support for Linux":
 *
 *  Copyright (c) 1999 Andreas Gal
 *  Copyright (c) 2000-2005 Vojtech Pavlik <vojtech@suse.cz>
 *  Copyright (c) 2005 Michael Haboustak <mike-@cinci.rr.com> for Concept2, Inc
 *  Copyright (c) 2007-2008 Oliver Neukum
 *  Copyright (c) 2006-2010 Jiri Kosina
 *
 * This file is subject to the terms and conditions of the GNU General Public
 * License.  See the file COPYING in the main directory of this archive for
 * more details.
 */

#include <linux/module.h>
#include <linux/atomic.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/input.h>
#include <linux/irq.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/pm.h>
#include <linux/pm_runtime.h>
#include <linux/device.h>
#include <linux/wait.h>
#include <linux/err.h>
#include <linux/string.h>
#include <linux/list.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/hid.h>
#include <linux/mutex.h>
#include <linux/acpi.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>
#include <linux/platform_data/i2c-hid.h>
#include <soc/qcom/pearl.h>

#include "../hid-ids.h"
#include "../hid-pearl.h"
#include "i2c-hid.h"
#ifdef CONFIG_FB
//#include <linux/notifier.h>
#include <linux/fb.h>
#endif
#ifdef CONFIG_DRM
#include <linux/msm_drm_notify.h>
#endif
extern int register_hardware_info(const char *name, const char *model);
extern  int unregister_hardware_info(const char *name);
extern void report_powerkey(void);
//extern void report_mousekey(char lr );
/* quirks to control the device */
#define I2C_HID_QUIRK_SET_PWR_WAKEUP_DEV	BIT(0)
#define I2C_HID_QUIRK_RETRY_RESUME		BIT(1)

/* flags */
#define I2C_HID_STARTED		0
#define I2C_HID_RESET_PENDING	1

#define I2C_HID_PWR_ON		0x00
#define I2C_HID_PWR_SLEEP	0x01

/* debug option */
static bool debug;
//extern bool hidinputreg;
int tpd_ver =0;
int kb_ver =0;
int kb_connect=0;
#if IS_MODULE(CONFIG_HID)
EXPORT_SYMBOL_GPL(kb_connect);
#endif
int host_mcuver=0;
int adc_value=0;
int tpd_status =0;
int kb_status =0;
char hall_status= 0;
int cradle_status;
int power_status;
int power_flag;
#if IS_MODULE(CONFIG_HID) || IS_MODULE(CONFIG_HID_MULTITOUCH)
EXPORT_SYMBOL_GPL(power_flag);
#endif
struct input_dev *kb_input_dev;
#if IS_MODULE(CONFIG_HID)
EXPORT_SYMBOL_GPL(kb_input_dev);
#endif
char KBhwinfo[64];
char tpdhwinfo[64];
char cradleconnect;
/* Both Pearl endpoints report the state of the same detachable cover. */
static DEFINE_MUTEX(pearl_lock);
static LIST_HEAD(pearl_devices);
static bool pearl_pad_info;
static bool pearl_kb_info;
static unsigned int pearl_generation;
static unsigned long pearl_events;
static int pearl_cradle_target;
static bool pearl_screen_off;
static unsigned int pearl_screen_generation;
static bool pearl_attach_pending;
static unsigned long pearl_wake_deadline;
static char *cradle_enter_env[] = { "cradle_mode=on", NULL };
static char *cradle_exit_env[] = { "cradle_mode=off", NULL };

static int register_input_pwkey(void);

module_param(debug, bool, 0444);
MODULE_PARM_DESC(debug, "print a lot of debug information");

#define i2c_hid_dbg(ihid, fmt, arg...)					  \
do {									  \
	if (debug)							  \
		dev_printk(KERN_DEBUG, &(ihid)->client->dev, fmt, ##arg); \
} while (0)

struct i2c_hid_desc {
	__le16 wHIDDescLength;
	__le16 bcdVersion;
	__le16 wReportDescLength;
	__le16 wReportDescRegister;
	__le16 wInputRegister;
	__le16 wMaxInputLength;
	__le16 wOutputRegister;
	__le16 wMaxOutputLength;
	__le16 wCommandRegister;
	__le16 wDataRegister;
	__le16 wVendorID;
	__le16 wProductID;
	__le16 wVersionID;
	__le32 reserved;
} __packed;

struct i2c_hid_cmd {
	unsigned int registerIndex;
	__u8 opcode;
	unsigned int length;
	bool wait;
};

union command {
	u8 data[0];
	struct cmd {
		__le16 reg;
		__u8 reportTypeID;
		__u8 opcode;
	} __packed c;
};

#define I2C_HID_CMD(opcode_) \
	.opcode = opcode_, .length = 4, \
	.registerIndex = offsetof(struct i2c_hid_desc, wCommandRegister)

/* fetch HID descriptor */
static const struct i2c_hid_cmd hid_descr_cmd = { .length = 2 };
/* fetch report descriptors */
static const struct i2c_hid_cmd hid_report_descr_cmd = {
		.registerIndex = offsetof(struct i2c_hid_desc,
			wReportDescRegister),
		.opcode = 0x00,
		.length = 2 };
/* commands */
static const struct i2c_hid_cmd hid_reset_cmd =		{ I2C_HID_CMD(0x01),
							  .wait = true };
static const struct i2c_hid_cmd hid_reset_nowait_cmd =		{ I2C_HID_CMD(0x01) };
static const struct i2c_hid_cmd hid_get_report_cmd =	{ I2C_HID_CMD(0x02) };
static const struct i2c_hid_cmd hid_set_report_cmd =	{ I2C_HID_CMD(0x03) };
static const struct i2c_hid_cmd hid_set_power_cmd =	{ I2C_HID_CMD(0x08) };
static const struct i2c_hid_cmd hid_no_cmd =		{ .length = 0 };

/*
 * These definitions are not used here, but are defined by the spec.
 * Keeping them here for documentation purposes.
 *
 * static const struct i2c_hid_cmd hid_get_idle_cmd = { I2C_HID_CMD(0x04) };
 * static const struct i2c_hid_cmd hid_set_idle_cmd = { I2C_HID_CMD(0x05) };
 * static const struct i2c_hid_cmd hid_get_protocol_cmd = { I2C_HID_CMD(0x06) };
 * static const struct i2c_hid_cmd hid_set_protocol_cmd = { I2C_HID_CMD(0x07) };
 */

/* The main device structure */
struct i2c_hid {
	struct i2c_client	*client;	/* i2c client */
	struct hid_device	*hid;	/* pointer to corresponding HID dev */
	union {
		__u8 hdesc_buffer[sizeof(struct i2c_hid_desc)];
		struct i2c_hid_desc hdesc;	/* the HID Descriptor */
	};
	__le16			wHIDDescRegister; /* location of the i2c
						   * register of the HID
						   * descriptor. */
	unsigned int		bufsize;	/* i2c buffer size */
	u8			*inbuf;		/* Input buffer */
	u8			*rawbuf;	/* Raw Input buffer */
	u8			*cmdbuf;	/* Command buffer */
	u8			*argsbuf;	/* Command arguments buffer */

	unsigned long		flags;		/* device flags */
	unsigned long		quirks;		/* Various quirks */

	wait_queue_head_t	wait;		/* For waiting the interrupt */

	struct i2c_hid_platform_data pdata;

	bool			irq_wake_enabled;
	bool			supply_off;
	struct mutex		reset_lock;
	bool			pearl;
	struct list_head	pearl_node;
	unsigned long		notified;
	struct delayed_work	pearl_retry;
	unsigned int		pearl_retries;
	struct delayed_work	wake_retry;
	unsigned int		wake_retries;
	bool			detach_pending;
	u8			early_status[9];
	unsigned int		early_generation;
	unsigned int		early_screen_generation;
#ifdef CONFIG_DRM
	struct notifier_block	fb_notifier;
#endif
};

static const struct i2c_hid_quirks {
	__u16 idVendor;
	__u16 idProduct;
	__u32 quirks;
} i2c_hid_quirks[] = {
	{ USB_VENDOR_ID_ELAN, 0x3164, I2C_HID_QUIRK_RETRY_RESUME },
	{ USB_VENDOR_ID_LENOVO, 0x610b, I2C_HID_QUIRK_RETRY_RESUME },
	{ USB_VENDOR_ID_WEIDA, USB_DEVICE_ID_WEIDA_8752,
		I2C_HID_QUIRK_SET_PWR_WAKEUP_DEV },
	{ USB_VENDOR_ID_WEIDA, USB_DEVICE_ID_WEIDA_8755,
		I2C_HID_QUIRK_SET_PWR_WAKEUP_DEV },
	{ 0, 0 }
};
extern bool irq_wake_enabled;
/*
 * i2c_hid_lookup_quirk: return any quirks associated with a I2C HID device
 * @idVendor: the 16-bit vendor ID
 * @idProduct: the 16-bit product ID
 *
 * Returns: a u32 quirks value.
 */
static u32 i2c_hid_lookup_quirk(const u16 idVendor, const u16 idProduct)
{
	u32 quirks = 0;
	int n;

	for (n = 0; i2c_hid_quirks[n].idVendor; n++)
		if (i2c_hid_quirks[n].idVendor == idVendor &&
		    (i2c_hid_quirks[n].idProduct == (__u16)HID_ANY_ID ||
		     i2c_hid_quirks[n].idProduct == idProduct))
			quirks = i2c_hid_quirks[n].quirks;

	return quirks;
}

static int __i2c_hid_command(struct i2c_client *client,
		const struct i2c_hid_cmd *command, u8 reportID,
		u8 reportType, u8 *args, int args_len,
		unsigned char *buf_recv, int data_len)
{
	struct i2c_hid *ihid = i2c_get_clientdata(client);
	union command *cmd = (union command *)ihid->cmdbuf;
	int ret;
	struct i2c_msg msg[2];
	int msg_num = 1;

	int length = command->length;
	bool wait = command->wait;
	unsigned int registerIndex = command->registerIndex;

	/* special case for hid_descr_cmd */
	if (command == &hid_descr_cmd) {
		cmd->c.reg = ihid->wHIDDescRegister;
	} else {
		cmd->data[0] = ihid->hdesc_buffer[registerIndex];
		cmd->data[1] = ihid->hdesc_buffer[registerIndex + 1];
	}

	if (length > 2) {
		cmd->c.opcode = command->opcode;
		cmd->c.reportTypeID = reportID | reportType << 4;
	}

	memcpy(cmd->data + length, args, args_len);
	length += args_len;

	i2c_hid_dbg(ihid, "%s: cmd=%*ph\n", __func__, length, cmd->data);

	msg[0].addr = client->addr;
	msg[0].flags = client->flags & I2C_M_TEN;
	msg[0].len = length;
	msg[0].buf = cmd->data;
	if (data_len > 0) {
		msg[1].addr = client->addr;
		msg[1].flags = client->flags & I2C_M_TEN;
		msg[1].flags |= I2C_M_RD;
		msg[1].len = data_len;
		msg[1].buf = buf_recv;
		msg_num = 2;
	}

	if (wait)
		set_bit(I2C_HID_RESET_PENDING, &ihid->flags);

	ret = i2c_transfer(client->adapter, msg, msg_num);

	if (ret != msg_num)
		return ret < 0 ? ret : -EIO;

	ret = 0;

	if (wait) {
		i2c_hid_dbg(ihid, "%s: waiting...\n", __func__);
		if (!wait_event_timeout(ihid->wait,
				!test_bit(I2C_HID_RESET_PENDING, &ihid->flags),
				msecs_to_jiffies(5000)))
			ret = -ENODATA;
		i2c_hid_dbg(ihid, "%s: finished.\n", __func__);
	}

	return ret;
}

static int i2c_hid_command(struct i2c_client *client,
		const struct i2c_hid_cmd *command,
		unsigned char *buf_recv, int data_len)
{
	return __i2c_hid_command(client, command, 0, 0, NULL, 0,
				buf_recv, data_len);
}

static int i2c_hid_get_report(struct i2c_client *client, u8 reportType,
		u8 reportID, unsigned char *buf_recv, int data_len)
{
	struct i2c_hid *ihid = i2c_get_clientdata(client);
	u8 args[3];
	int ret;
	int args_len = 0;
	u16 readRegister = le16_to_cpu(ihid->hdesc.wDataRegister);

	i2c_hid_dbg(ihid, "%s\n", __func__);

	if (reportID >= 0x0F) {
		args[args_len++] = reportID;
		reportID = 0x0F;
	}

	args[args_len++] = readRegister & 0xFF;
	args[args_len++] = readRegister >> 8;

	ret = __i2c_hid_command(client, &hid_get_report_cmd, reportID,
		reportType, args, args_len, buf_recv, data_len);
	if (ret) {
		dev_err(&client->dev,
			"failed to retrieve report from device.\n");
		return ret;
	}

	return 0;
}

/**
 * i2c_hid_set_or_send_report: forward an incoming report to the device
 * @client: the i2c_client of the device
 * @reportType: 0x03 for HID_FEATURE_REPORT ; 0x02 for HID_OUTPUT_REPORT
 * @reportID: the report ID
 * @buf: the actual data to transfer, without the report ID
 * @len: size of buf
 * @use_data: true: use SET_REPORT HID command, false: send plain OUTPUT report
 */
static int i2c_hid_set_or_send_report(struct i2c_client *client, u8 reportType,
		u8 reportID, unsigned char *buf, size_t data_len, bool use_data)
{
	struct i2c_hid *ihid = i2c_get_clientdata(client);
	u8 *args = ihid->argsbuf;
	const struct i2c_hid_cmd *hidcmd;
	int ret;
	u16 dataRegister = le16_to_cpu(ihid->hdesc.wDataRegister);
	u16 outputRegister = le16_to_cpu(ihid->hdesc.wOutputRegister);
	u16 maxOutputLength = le16_to_cpu(ihid->hdesc.wMaxOutputLength);
	u16 size;
	int args_len;
	int index = 0;

//	i2c_hid_dbg(ihid, "%s\n", __func__);
	if (data_len > ihid->bufsize)
		return -EINVAL;

	size =		2			/* size */ +
			(reportID ? 1 : 0)	/* reportID */ +
			data_len		/* buf */;
	args_len =	(reportID >= 0x0F ? 1 : 0) /* optional third byte */ +
			2			/* dataRegister */ +
			size			/* args */;

	if (!use_data && maxOutputLength == 0)
		return -ENOSYS;

	if (reportID >= 0x0F) {
		args[index++] = reportID;
		reportID = 0x0F;
	}

	/*
	 * use the data register for feature reports or if the device does not
	 * support the output register
	 */
	if (use_data) {
		args[index++] = dataRegister & 0xFF;
		args[index++] = dataRegister >> 8;
		hidcmd = &hid_set_report_cmd;
	} else {
		args[index++] = outputRegister & 0xFF;
		args[index++] = outputRegister >> 8;
		hidcmd = &hid_no_cmd;
	}

	args[index++] = size & 0xFF;
	args[index++] = size >> 8;

	if (reportID)
		args[index++] = reportID;

	memcpy(&args[index], buf, data_len);

	ret = __i2c_hid_command(client, hidcmd, reportID,
		reportType, args, args_len, NULL, 0);
	if (ret) {
		dev_err(&client->dev, "failed to set a report to device.\n");
		return ret;
	}

	return data_len;
}

static int i2c_hid_set_power(struct i2c_client *client, int power_state)
{
	struct i2c_hid *ihid = i2c_get_clientdata(client);
	int ret;

	i2c_hid_dbg(ihid, "%s\n", __func__);

	/*
	 * Some devices require to send a command to wakeup before power on.
	 * The call will get a return value (EREMOTEIO) but device will be
	 * triggered and activated. After that, it goes like a normal device.
	 */
	if (power_state == I2C_HID_PWR_ON &&
	    ihid->quirks & I2C_HID_QUIRK_SET_PWR_WAKEUP_DEV) {
		ret = i2c_hid_command(client, &hid_set_power_cmd, NULL, 0);

		/* Device was already activated */
		if (!ret)
			goto set_pwr_exit;
	}

	ret = __i2c_hid_command(client, &hid_set_power_cmd, power_state,
		0, NULL, 0, NULL, 0);

	if (ret)
		dev_err(&client->dev, "failed to change power setting.\n");

set_pwr_exit:

	/*
	 * The HID over I2C specification states that if a DEVICE needs time
	 * after the PWR_ON request, it should utilise CLOCK stretching.
	 * However, it has been observered that the Windows driver provides a
	 * 1ms sleep between the PWR_ON and RESET requests.
	 * According to Goodix Windows even waits 60 ms after (other?)
	 * PWR_ON requests. Testing has confirmed that several devices
	 * will not work properly without a delay after a PWR_ON request.
	 */
	if (!ret && power_state == I2C_HID_PWR_ON)
		msleep(60);

	return ret;
}

static int i2c_hid_hwreset(struct i2c_client *client)
{
	struct i2c_hid *ihid = i2c_get_clientdata(client);
	int ret;

	i2c_hid_dbg(ihid, "%s\n", __func__);

	/*
	 * This prevents sending feature reports while the device is
	 * being reset. Otherwise we may lose the reset complete
	 * interrupt.
	 */
	mutex_lock(&ihid->reset_lock);

	ret = i2c_hid_set_power(client, I2C_HID_PWR_ON);
	if (ret)
		goto out_unlock;

	i2c_hid_dbg(ihid, "resetting...\n");

	ret = i2c_hid_command(client, &hid_reset_cmd, NULL, 0);
	if (ret) {
		dev_err(&client->dev, "failed to reset device.\n");
		i2c_hid_set_power(client, I2C_HID_PWR_SLEEP);
	}
out_unlock:
	mutex_unlock(&ihid->reset_lock);
	return ret;
}

/* Shared deadline for registration retries and delayed evdev opens. */
static unsigned int pearl_wake_budget(unsigned long now, unsigned int ms)
{
	if (!pearl_attach_pending || !READ_ONCE(irq_wake_enabled) ||
	    time_after_eq(now, pearl_wake_deadline))
		return 0;

	return min(ms, jiffies_to_msecs(pearl_wake_deadline - now));
}

static void pearl_hold_wake(struct i2c_hid *ihid, unsigned int ms)
{
	unsigned int budget = pearl_wake_budget(jiffies, ms);

	if (budget)
		pm_wakeup_event(&ihid->client->dev, budget);
}

/* Count executions under pearl_lock. An older timer can serve a new report. */
static void i2c_hid_pearl_queue_retry(struct i2c_hid *ihid)
{
	unsigned int retries = ihid->pearl_retries;
	unsigned int delay;
	bool queued;

	if (retries >= 3)
		return;
	delay = 100 << retries;
	queued = queue_delayed_work(system_freezable_wq, &ihid->pearl_retry,
				    msecs_to_jiffies(delay));
	if (pearl_attach_pending && READ_ONCE(irq_wake_enabled) &&
	    ihid->hid->vendor == USB_VENDOR_ID_LENOVO &&
	    (!power_status || !READ_ONCE(ihid->hid->inputregister))) {
		/* An inherited timer can still have its full 400 ms left. */
		if (queued || !retries)
			pearl_hold_wake(ihid, (queued ? delay : 400) + 200);
	}
}

static void i2c_hid_pearl_pwkey(struct i2c_hid *ihid)
{
	struct i2c_hid *peer;

	if (power_status)
		return;
	if (register_input_pwkey()) {
		i2c_hid_pearl_queue_retry(ihid);
		return;
	}
	power_status = 1;
	/* ELAN can succeed after Lenovo has exhausted its own attempts. */
	if (!pearl_attach_pending)
		return;
	list_for_each_entry(peer, &pearl_devices, pearl_node) {
		if (peer != ihid && peer->hid->vendor == USB_VENDOR_ID_LENOVO)
			schedule_work(&peer->hid->connection_work);
	}
}

/* Serialize virtual input closure with the report. */
static bool i2c_hid_pearl_emit_wake(void)
{
	bool sent;

	mutex_lock(&kb_input_dev->mutex);
	sent = pearl_can_wake(kb_input_dev);
	if (sent)
		report_powerkey();
	mutex_unlock(&kb_input_dev->mutex);
	return sent;
}

/* Keep the physical key path armed if no reader arrives in time. */
static void i2c_hid_pearl_wake(struct i2c_hid *ihid)
{
	unsigned int delay;

	if (!pearl_wake_budget(jiffies, 1)) {
		pearl_attach_pending = false;
	} else if (!power_status) {
		i2c_hid_pearl_queue_retry(ihid);
	} else if (i2c_hid_pearl_emit_wake() || ihid->wake_retries >= 3) {
		pearl_attach_pending = false;
	} else {
		/* The initial wake can expire before evdev opens. */
		delay = 25 << ihid->wake_retries;
		if (queue_delayed_work(system_freezable_wq, &ihid->wake_retry,
				       msecs_to_jiffies(delay)))
			pearl_hold_wake(ihid, delay + 200);
	}
}

static void i2c_hid_pearl_wake_retry(struct work_struct *work)
{
	struct i2c_hid *ihid = container_of(to_delayed_work(work),
					    struct i2c_hid, wake_retry);

	mutex_lock(&pearl_lock);
	if (!list_empty(&ihid->pearl_node) && kb_connect && power_flag &&
	    pearl_attach_pending && !ihid->detach_pending &&
	    READ_ONCE(ihid->hid->inputregister)) {
		ihid->wake_retries++;
		i2c_hid_pearl_wake(ihid);
	}
	mutex_unlock(&pearl_lock);
}

/*
 * Each endpoint can miss a different subset of the three actions. Record
 * each success immediately so a reversal also undoes a partial update.
 * Caller holds pearl_lock and driver_input_lock.
 */
static void i2c_hid_pearl_notify(struct i2c_hid *ihid,
				 enum kobject_action on,
				 enum kobject_action off)
{
	enum kobject_action action = pearl_events & BIT(on) ? on : off;

	if (ihid->notified & BIT(action))
		return;
	if (kobject_uevent(&ihid->hid->dev.kobj, action))
		return;
	ihid->notified &= ~(BIT(on) | BIT(off));
	ihid->notified |= BIT(action);
}

/* Caller holds pearl_lock and the HID driver semaphore. */
static void i2c_hid_pearl_sync(struct i2c_hid *ihid)
{
	struct hid_device *hid = ihid->hid;

	if (!hid->driver || !(hid->claimed & HID_CLAIMED_INPUT)) {
		if (kb_connect)
			i2c_hid_pearl_queue_retry(ihid);
		return;
	}

	/* A busy semaphore can coalesce a detach and a new attachment. */
	if (ihid->detach_pending && kb_connect && hid->inputregister)
		hidinput_disconnect(hid);
	ihid->detach_pending = false;
	if (!hid->inputregister)
		ihid->notified = 0;
	hidinput_connection_worker(&hid->connection_work);
	if (!kb_connect)
		return;
	if (!hid->inputregister) {
		i2c_hid_pearl_queue_retry(ihid);
		return;
	}

	i2c_hid_pearl_notify(ihid, KOBJ_ADD, KOBJ_REMOVE);
	i2c_hid_pearl_notify(ihid, KOBJ_ONLINE, KOBJ_OFFLINE);
	i2c_hid_pearl_notify(ihid, KOBJ_BIND, KOBJ_UNBIND);
	if (ihid->notified != pearl_events)
		i2c_hid_pearl_queue_retry(ihid);
	if (hid->vendor != USB_VENDOR_ID_LENOVO)
		return;
	if (pearl_attach_pending) {
		if (!power_flag) {
			ihid->wake_retries = 0;
			pearl_hold_wake(ihid, 200);
		}
		i2c_hid_pearl_wake(ihid);
	}
	/* Real key presses can still wake the tablet without kb_input. */
	WRITE_ONCE(power_flag, 1);
}

static void i2c_hid_pearl_worker(struct work_struct *work)
{
	struct hid_device *hid = container_of(work, struct hid_device,
					     connection_work);
	struct i2c_hid *ihid = i2c_get_clientdata(hid->driver_data);

	/* Probe can wait for the IRQ thread, which also takes pearl_lock. */
	down(&hid->driver_input_lock);
	mutex_lock(&pearl_lock);
	if (!list_empty(&ihid->pearl_node))
		i2c_hid_pearl_sync(ihid);
	mutex_unlock(&pearl_lock);
	up(&hid->driver_input_lock);
}

/* Reconcile immediately when possible; never block an IRQ on HID probe. */
static void i2c_hid_pearl_update(struct i2c_hid *ihid)
{
	struct hid_device *hid = ihid->hid;

	if (down_trylock(&hid->driver_input_lock)) {
		schedule_work(&hid->connection_work);
		return;
	}
	i2c_hid_pearl_sync(ihid);
	up(&hid->driver_input_lock);
}

static bool i2c_hid_pearl_pending(struct i2c_hid *ihid)
{
	struct hid_device *hid = ihid->hid;

	return ihid->detach_pending ||
	       READ_ONCE(hid->inputregister) != kb_connect ||
	       ihid->notified != pearl_events ||
	       (kb_connect && (!power_flag || pearl_attach_pending) &&
		hid->vendor == USB_VENDOR_ID_LENOVO);
}

/* Cradle changes are shared and independent of input registration. */
static void i2c_hid_pearl_cradle(struct i2c_hid *ihid)
{
	struct kobject *kobj = &ihid->hid->dev.kobj;

	if (cradle_status == pearl_cradle_target)
		return;
	if (kobject_uevent_env(kobj, KOBJ_CHANGE, cradleconnect ?
			       cradle_enter_env : cradle_exit_env))
		i2c_hid_pearl_queue_retry(ihid);
	else
		cradle_status = pearl_cradle_target;
}

static void i2c_hid_pearl_retry(struct work_struct *work)
{
	struct i2c_hid *ihid = container_of(to_delayed_work(work),
					    struct i2c_hid, pearl_retry);

	/* Recheck membership and the newest snapshot, including detach. */
	mutex_lock(&pearl_lock);
	if (!list_empty(&ihid->pearl_node) && ihid->pearl_retries < 3) {
		ihid->pearl_retries++;
		i2c_hid_pearl_pwkey(ihid);
		i2c_hid_pearl_cradle(ihid);
		if (i2c_hid_pearl_pending(ihid))
			i2c_hid_pearl_update(ihid);
	}
	mutex_unlock(&pearl_lock);
}

/* Only complete reports can update the shared cover state. */
static void i2c_hid_pearl_status(struct i2c_hid *ihid, const u8 *report,
				 unsigned int screen_generation)
{
	struct i2c_hid *peer;
	u8 status = report[3];

	pearl_generation++;
	if (kb_connect != (status & BIT(0))) {
		pearl_attach_pending = (status & BIT(0)) && pearl_screen_off &&
			screen_generation == pearl_screen_generation &&
			READ_ONCE(irq_wake_enabled);
		if (pearl_attach_pending)
			pearl_wake_deadline = jiffies + msecs_to_jiffies(1200);
	}
	WRITE_ONCE(kb_connect, status & BIT(0));
	tpd_status = (status >> 6) & 1;
	kb_status = (status >> 4) & 3;
	hall_status = status >> 7;
	cradleconnect = (status >> 3) & 1;
	host_mcuver = report[4];
	kb_ver = report[5];
	tpd_ver = report[6];
	adc_value = report[8] << 8 | report[7];

	if (!pearl_pad_info) {
		snprintf(KBhwinfo, sizeof(KBhwinfo), "mcu:%d", host_mcuver);
		pearl_pad_info = !register_hardware_info("padmcu", KBhwinfo);
	}

	pearl_events = 0;
	if (kb_connect)
		pearl_events = BIT(tpd_status ? KOBJ_REMOVE : KOBJ_ADD) |
			       BIT(hall_status ? KOBJ_OFFLINE : KOBJ_ONLINE) |
			       BIT(kb_status == 2 ? KOBJ_UNBIND : KOBJ_BIND);
	pearl_cradle_target = cradleconnect ? 1 : 2;
	ihid->pearl_retries = 0;
	i2c_hid_pearl_pwkey(ihid);
	i2c_hid_pearl_cradle(ihid);

	/* Also reconcile a silent peer. Its status IRQ may never arrive. */
	list_for_each_entry(peer, &pearl_devices, pearl_node) {
		if (peer != ihid)
			peer->pearl_retries = 0;
		if (!kb_connect) {
			peer->detach_pending =
				READ_ONCE(peer->hid->inputregister);
			peer->notified = 0;
		}
		if (i2c_hid_pearl_pending(peer))
			i2c_hid_pearl_update(peer);
	}

	if (!kb_connect) {
		WRITE_ONCE(power_flag, 0);
		if (pearl_kb_info) {
			unregister_hardware_info("keyboardmcu");
			pearl_kb_info = false;
		}
		return;
	}

	if (!pearl_kb_info) {
		snprintf(tpdhwinfo, sizeof(tpdhwinfo),
			 "mcu:%d,tp:%d,kb:%d,online:%d",
			 host_mcuver, tpd_ver, kb_ver, kb_connect);
		pearl_kb_info = !register_hardware_info("keyboardmcu",
						       tpdhwinfo);
	}
}

static void i2c_hid_get_input(struct i2c_hid *ihid)
{
	int ret;
	u32 ret_size;
	unsigned int screen = READ_ONCE(pearl_screen_generation);
	int size = le16_to_cpu(ihid->hdesc.wMaxInputLength);
//	u8 lr;
 // i2c_hid_dbg(ihid,"hid i2c_hid_get_input \n");
	if (size > ihid->bufsize)
		size = ihid->bufsize;

	/* Serialize sample and publication with both peers' resume reads. */
	if (ihid->pearl)
		mutex_lock(&pearl_lock);
	ret = i2c_master_recv(ihid->client, ihid->inbuf, size);
	if (ret != size) {
		if (ret < 0)
			goto out;

		dev_err(&ihid->client->dev, "%s: got %d data instead of %d\n",
			__func__, ret, size);
		goto out;
	}

	ret_size = ihid->inbuf[0] | ihid->inbuf[1] << 8;
	if (!ret_size) {
		/* host or device initiated RESET completed */
		if (test_and_clear_bit(I2C_HID_RESET_PENDING, &ihid->flags))
			wake_up(&ihid->wait);
		goto out;
	}

	if ((ret_size > size) || (ret_size < 2)) {
		dev_err(&ihid->client->dev, "%s: incomplete report (%d/%d)\n",
			__func__, size, ret_size);
		goto out;
	}

	if (ihid->pearl) {
		if (ret_size > 2 && ihid->inbuf[2] == 0x06) {
			struct hid_report_enum *in;

			if (ret_size < 9)
				goto out;
			if (list_empty(&ihid->pearl_node)) {
				ihid->early_generation = ++pearl_generation;
				ihid->early_screen_generation = screen;
				memcpy(ihid->early_status, ihid->inbuf,
				       sizeof(ihid->early_status));
				goto out;
			}

			i2c_hid_pearl_status(ihid, ihid->inbuf, screen);
			/* The HID core validates numbered report IDs. */
			in = &ihid->hid->report_enum[HID_INPUT_REPORT];
			if (!READ_ONCE(in->numbered))
				goto out;
		} else {
			if (list_empty(&ihid->pearl_node))
				goto out;
			if (ihid->detach_pending ||
			    READ_ONCE(ihid->hid->inputregister) != kb_connect)
				i2c_hid_pearl_update(ihid);
		}
		if (!kb_connect || ihid->detach_pending ||
		    !READ_ONCE(ihid->hid->inputregister))
			goto out;
	}

	if (test_bit(I2C_HID_STARTED, &ihid->flags))
		hid_input_report(ihid->hid, HID_INPUT_REPORT, ihid->inbuf + 2,
				 ret_size - 2, 1);
out:
	if (ihid->pearl)
		mutex_unlock(&pearl_lock);
}

static irqreturn_t i2c_hid_irq(int irq, void *dev_id)
{
	struct i2c_hid *ihid = dev_id;

	i2c_hid_get_input(ihid);

	return IRQ_HANDLED;
}

static int i2c_hid_get_report_length(struct hid_report *report)
{
	return ((report->size - 1) >> 3) + 1 +
		report->device->report_enum[report->type].numbered + 2;
}

/*
 * Traverse the supplied list of reports and find the longest
 */
static void i2c_hid_find_max_report(struct hid_device *hid, unsigned int type,
		unsigned int *max)
{
	struct hid_report *report;
	unsigned int size;

	/* We should not rely on wMaxInputLength, as some devices may set it to
	 * a wrong length. */
	list_for_each_entry(report, &hid->report_enum[type].report_list, list) {
		size = i2c_hid_get_report_length(report);
		if (*max < size)
			*max = size;
	}
}

static void i2c_hid_free_buffers(struct i2c_hid *ihid)
{
	kfree(ihid->inbuf);
	kfree(ihid->rawbuf);
	kfree(ihid->argsbuf);
	kfree(ihid->cmdbuf);
	ihid->inbuf = NULL;
	ihid->rawbuf = NULL;
	ihid->cmdbuf = NULL;
	ihid->argsbuf = NULL;
	ihid->bufsize = 0;
}

static int i2c_hid_alloc_buffers(struct i2c_hid *ihid, size_t report_size)
{
	u8 *inbuf, *rawbuf, *argsbuf, *cmdbuf;

	/* the worst case is computed from the set_report command with a
	 * reportID > 15 and the maximum report length */
	int args_len = sizeof(__u8) + /* ReportID */
		       sizeof(__u8) + /* optional ReportID byte */
		       sizeof(__u16) + /* data register */
		       sizeof(__u16) + /* size of the report */
		       report_size; /* report */

	/* A failed HID bind can leave the I2C IRQ and PM callbacks active. */
	inbuf = kzalloc(report_size, GFP_KERNEL);
	rawbuf = kzalloc(report_size, GFP_KERNEL);
	argsbuf = kzalloc(args_len, GFP_KERNEL);
	cmdbuf = kzalloc(sizeof(union command) + args_len, GFP_KERNEL);
	if (!inbuf || !rawbuf || !argsbuf || !cmdbuf) {
		kfree(inbuf);
		kfree(rawbuf);
		kfree(argsbuf);
		kfree(cmdbuf);
		return -ENOMEM;
	}

	i2c_hid_free_buffers(ihid);
	ihid->inbuf = inbuf;
	ihid->rawbuf = rawbuf;
	ihid->argsbuf = argsbuf;
	ihid->cmdbuf = cmdbuf;
	ihid->bufsize = report_size;

	return 0;
}

static int i2c_hid_get_raw_report(struct hid_device *hid,
		unsigned char report_number, __u8 *buf, size_t count,
		unsigned char report_type)
{
	struct i2c_client *client = hid->driver_data;
	struct i2c_hid *ihid = i2c_get_clientdata(client);
	size_t ret_count, ask_count;
	int ret;

	if (report_type == HID_OUTPUT_REPORT)
		return -EINVAL;

	/*
	 * In case of unnumbered reports the response from the device will
	 * not have the report ID that the upper layers expect, so we need
	 * to stash it the buffer ourselves and adjust the data size.
	 */
	if (!report_number) {
		buf[0] = 0;
		buf++;
		count--;
	}

	/* +2 bytes to include the size of the reply in the query buffer */
	ask_count = min(count + 2, (size_t)ihid->bufsize);

	ret = i2c_hid_get_report(client,
			report_type == HID_FEATURE_REPORT ? 0x03 : 0x01,
			report_number, ihid->rawbuf, ask_count);

	if (ret < 0)
		return ret;

	ret_count = ihid->rawbuf[0] | (ihid->rawbuf[1] << 8);

	if (ret_count <= 2)
		return 0;

	ret_count = min(ret_count, ask_count);

	/* The query buffer contains the size, dropping it in the reply */
	count = min(count, ret_count - 2);
	memcpy(buf, ihid->rawbuf + 2, count);
	i2c_hid_dbg(ihid, "------hid get raw request: %*ph\n", ret_count,
		    ihid->rawbuf);

	if (!report_number)
		count++;

	return count;
}

static int i2c_hid_output_raw_report(struct hid_device *hid, __u8 *buf,
		size_t count, unsigned char report_type, bool use_data)
{
	struct i2c_client *client = hid->driver_data;
	struct i2c_hid *ihid = i2c_get_clientdata(client);
	int report_id = buf[0];
	int ret;

	if (report_type == HID_INPUT_REPORT)
		return -EINVAL;

	mutex_lock(&ihid->reset_lock);

	/*
	 * Note that both numbered and unnumbered reports passed here
	 * are supposed to have report ID stored in the 1st byte of the
	 * buffer, so we strip it off unconditionally before passing payload
	 * to i2c_hid_set_or_send_report which takes care of encoding
	 * everything properly.
	 */
	ret = i2c_hid_set_or_send_report(client,
				report_type == HID_FEATURE_REPORT ? 0x03 : 0x02,
				report_id, buf + 1, count - 1, use_data);

	if (ret >= 0)
		ret++; /* add report_id to the number of transferred bytes */

	mutex_unlock(&ihid->reset_lock);

	return ret;
}

static int i2c_hid_output_report(struct hid_device *hid, __u8 *buf,
		size_t count)
{
	return i2c_hid_output_raw_report(hid, buf, count, HID_OUTPUT_REPORT,
			false);
}

static int i2c_hid_raw_request(struct hid_device *hid, unsigned char reportnum,
			       __u8 *buf, size_t len, unsigned char rtype,
			       int reqtype)
{
	switch (reqtype) {
	case HID_REQ_GET_REPORT:
		return i2c_hid_get_raw_report(hid, reportnum, buf, len, rtype);
	case HID_REQ_SET_REPORT:
		if (buf[0] != reportnum)
			return -EINVAL;
		return i2c_hid_output_raw_report(hid, buf, len, rtype, true);
	default:
		return -EIO;
	}
}

static int i2c_hid_parse(struct hid_device *hid)
{
	struct i2c_client *client = hid->driver_data;
	struct i2c_hid *ihid = i2c_get_clientdata(client);
	struct i2c_hid_desc *hdesc = &ihid->hdesc;
	unsigned int rsize;
	char *rdesc;
	int ret;
	int tries = 3;
	char *use_override;

	i2c_hid_dbg(ihid, "entering %s\n", __func__);

	rsize = le16_to_cpu(hdesc->wReportDescLength);
	if (!rsize || rsize > HID_MAX_DESCRIPTOR_SIZE) {
		dbg_hid("weird size of report descriptor (%u)\n", rsize);
		return -EINVAL;
	}
  //   i2c_hid_dbg(ihid, "entering %s,rsize 0x%x \n", __func__,rsize);

	do {
		ret = i2c_hid_hwreset(client);
		if (ret)
			msleep(1000);
	} while (tries-- > 0 && ret);

	if (ret)
		return ret;

	use_override = i2c_hid_get_dmi_hid_report_desc_override(client->name,
								&rsize);

	if (use_override) {
		rdesc = use_override;
		i2c_hid_dbg(ihid, "Using a HID report descriptor override\n");
	} else {
		rdesc = kzalloc(rsize, GFP_KERNEL);

		if (!rdesc) {
			dbg_hid("couldn't allocate rdesc memory\n");
			return -ENOMEM;
		}

	//	i2c_hid_dbg(ihid, "asking HID report descriptor rsize 0x%x\n",rsize);

		ret = i2c_hid_command(client, &hid_report_descr_cmd,
				      rdesc, rsize);
		if (ret) {
			hid_err(hid, "reading report descriptor failed\n");
			kfree(rdesc);
			return -EIO;
		}
	}

	i2c_hid_dbg(ihid, "Report Descriptor: %*ph\n", rsize, rdesc);

	ret = hid_parse_report(hid, rdesc, rsize);
	if (!use_override)
		kfree(rdesc);

	if (ret) {
		dbg_hid("parsing report descriptor failed\n");
		return ret;
	}

	return 0;
}

static int i2c_hid_start(struct hid_device *hid)
{
	struct i2c_client *client = hid->driver_data;
	struct i2c_hid *ihid = i2c_get_clientdata(client);
	int ret;
	unsigned int bufsize = HID_MIN_BUFFER_SIZE;

	i2c_hid_find_max_report(hid, HID_INPUT_REPORT, &bufsize);
	i2c_hid_find_max_report(hid, HID_OUTPUT_REPORT, &bufsize);
	i2c_hid_find_max_report(hid, HID_FEATURE_REPORT, &bufsize);

	if (bufsize > ihid->bufsize) {
		disable_irq(client->irq);
		ret = i2c_hid_alloc_buffers(ihid, bufsize);
		enable_irq(client->irq);

		if (ret)
			return ret;
	}

	return 0;
}

static void i2c_hid_stop(struct hid_device *hid)
{
	hid->claimed = 0;
}

static int i2c_hid_open(struct hid_device *hid)
{
	struct i2c_client *client = hid->driver_data;
	struct i2c_hid *ihid = i2c_get_clientdata(client);
	int ret = 0;

	ret = pm_runtime_get_sync(&client->dev);
	if (ret < 0)
		return ret;

	set_bit(I2C_HID_STARTED, &ihid->flags);
	return 0;
}

static void i2c_hid_close(struct hid_device *hid)
{
	struct i2c_client *client = hid->driver_data;
	struct i2c_hid *ihid = i2c_get_clientdata(client);

	clear_bit(I2C_HID_STARTED, &ihid->flags);

	/* Save some power */
	pm_runtime_put(&client->dev);
}

static int i2c_hid_power(struct hid_device *hid, int lvl)
{
	struct i2c_client *client = hid->driver_data;
	struct i2c_hid *ihid = i2c_get_clientdata(client);

	i2c_hid_dbg(ihid, "%s lvl:%d\n", __func__, lvl);

	switch (lvl) {
	case PM_HINT_FULLON:
		pm_runtime_get_sync(&client->dev);
		break;
	case PM_HINT_NORMAL:
		pm_runtime_put(&client->dev);
		break;
	}
	return 0;
}

struct hid_ll_driver i2c_hid_ll_driver = {
	.parse = i2c_hid_parse,
	.start = i2c_hid_start,
	.stop = i2c_hid_stop,
	.open = i2c_hid_open,
	.close = i2c_hid_close,
	.power = i2c_hid_power,
	.output_report = i2c_hid_output_report,
	.raw_request = i2c_hid_raw_request,
};
EXPORT_SYMBOL_GPL(i2c_hid_ll_driver);

static int i2c_hid_init_irq(struct i2c_client *client)
{
	struct i2c_hid *ihid = i2c_get_clientdata(client);
	unsigned long irqflags = 0;
	int ret;

	dev_dbg(&client->dev, "Requesting IRQ: %d\n", client->irq);

	if (!irq_get_trigger_type(client->irq))
		irqflags = IRQF_TRIGGER_LOW;

	ret = request_threaded_irq(client->irq, NULL, i2c_hid_irq,
				   irqflags | IRQF_ONESHOT, client->name, ihid);
	if (ret < 0) {
		dev_warn(&client->dev,
			"Could not register for %s interrupt, irq = %d,"
			" ret = %d\n",
			client->name, client->irq, ret);

		return ret;
	}

	i2c_hid_dbg(ihid,"hid dev init wakeup .\n");
	ret=device_init_wakeup(&client->dev,true);
	if(ret!=0)                                     
	{
		i2c_hid_dbg(ihid,"hid device_init_wakeup failed: %d\n", client->irq);    
	}

	return 0;
}

static int i2c_hid_fetch_hid_descriptor(struct i2c_hid *ihid)
{
	struct i2c_client *client = ihid->client;
	struct i2c_hid_desc *hdesc = &ihid->hdesc;
	unsigned int dsize;
	int ret;

	/* i2c hid fetch using a fixed descriptor size (30 bytes) */
	if (i2c_hid_get_dmi_i2c_hid_desc_override(client->name)) {
		i2c_hid_dbg(ihid, "Using a HID descriptor override\n");
		ihid->hdesc =
			*i2c_hid_get_dmi_i2c_hid_desc_override(client->name);
	} else {
		i2c_hid_dbg(ihid, "Fetching the HID descriptor\n");
		ret = i2c_hid_command(client, &hid_descr_cmd,
				      ihid->hdesc_buffer,
				      sizeof(struct i2c_hid_desc));
		if (ret) {
			dev_err(&client->dev, "hid_descr_cmd failed\n");
			return -ENODEV;
		}
	}

	/* Validate the length of HID descriptor, the 4 first bytes:
	 * bytes 0-1 -> length
	 * bytes 2-3 -> bcdVersion (has to be 1.00) */
	/* check bcdVersion == 1.0 */
	if (le16_to_cpu(hdesc->bcdVersion) != 0x0100) {
		dev_err(&client->dev,
			"unexpected HID descriptor bcdVersion (0x%04hx)\n",
			le16_to_cpu(hdesc->bcdVersion));
		return -ENODEV;
	}

	/* Descriptor length should be 30 bytes as per the specification */
	dsize = le16_to_cpu(hdesc->wHIDDescLength);
	if (dsize != sizeof(struct i2c_hid_desc)) {
		dev_err(&client->dev, "weird size of HID descriptor (%u)\n",
			dsize);
		return -ENODEV;
	}
	i2c_hid_dbg(ihid, "HID Descriptor: %*ph\n", dsize, ihid->hdesc_buffer);
	return 0;
}

#ifdef CONFIG_ACPI
static int i2c_hid_acpi_pdata(struct i2c_client *client,
		struct i2c_hid_platform_data *pdata)
{
	static guid_t i2c_hid_guid =
		GUID_INIT(0x3CDFF6F7, 0x4267, 0x4555,
			  0xAD, 0x05, 0xB3, 0x0A, 0x3D, 0x89, 0x38, 0xDE);
	union acpi_object *obj;
	struct acpi_device *adev;
	acpi_handle handle;

	handle = ACPI_HANDLE(&client->dev);
	if (!handle || acpi_bus_get_device(handle, &adev))
		return -ENODEV;

	obj = acpi_evaluate_dsm_typed(handle, &i2c_hid_guid, 1, 1, NULL,
				      ACPI_TYPE_INTEGER);
	if (!obj) {
		dev_err(&client->dev, "device _DSM execution failed\n");
		return -ENODEV;
	}

	pdata->hid_descriptor_address = obj->integer.value;
	ACPI_FREE(obj);

	return 0;
}

static void i2c_hid_acpi_fix_up_power(struct device *dev)
{
	acpi_handle handle = ACPI_HANDLE(dev);
	struct acpi_device *adev;

	if (handle && acpi_bus_get_device(handle, &adev) == 0)
		acpi_device_fix_up_power(adev);
}

static const struct acpi_device_id i2c_hid_acpi_match[] = {
	{"ACPI0C50", 0 },
	{"PNP0C50", 0 },
	{ },
};
MODULE_DEVICE_TABLE(acpi, i2c_hid_acpi_match);
#else
static inline int i2c_hid_acpi_pdata(struct i2c_client *client,
		struct i2c_hid_platform_data *pdata)
{
	return -ENODEV;
}

static inline void i2c_hid_acpi_fix_up_power(struct device *dev) {}
#endif
#ifdef CONFIG_DRM
static int hid_drm_notifier_callback(struct notifier_block *self,
				     unsigned long event, void *data)
{
	const struct msm_drm_notifier *ev = data;
	const int *blank;
	bool off;

	if (!ev || ev->id != MSM_DRM_PRIMARY_DISPLAY || !ev->data)
		return 0;
	blank = ev->data;
	if (event == MSM_DRM_EARLY_EVENT_BLANK &&
	    *blank == MSM_DRM_BLANK_POWERDOWN)
		off = true;
	else if (event == MSM_DRM_EVENT_BLANK &&
		 *blank == MSM_DRM_BLANK_UNBLANK)
		off = false;
	else
		return 0;

	/* Both endpoints receive the same blocking DRM notification. */
	mutex_lock(&pearl_lock);
	if (pearl_screen_off != off) {
		pearl_screen_off = off;
		WRITE_ONCE(pearl_screen_generation,
			   pearl_screen_generation + 1);
		pearl_attach_pending = false;
		WRITE_ONCE(irq_wake_enabled, off);
	}
	mutex_unlock(&pearl_lock);
	return 0;
}
#endif

#ifdef CONFIG_OF
static int i2c_hid_of_probe(struct i2c_client *client,
		struct i2c_hid_platform_data *pdata)
{
	struct device *dev = &client->dev;
	u32 val;
	int ret;

	ret = of_property_read_u32(dev->of_node, "hid-descr-addr", &val);
	if (ret) {
		dev_err(&client->dev, "HID register address not provided\n");
		return -ENODEV;
	}
	if (val >> 16) {
		dev_err(&client->dev, "Bad HID register address: 0x%08x\n",
			val);
		return -EINVAL;
	}
	pdata->hid_descriptor_address = val;

	ret = of_property_read_u32(dev->of_node, "post-power-on-delay-ms",
				   &val);
	if (!ret)
		pdata->post_power_delay_ms = val;

	return 0;
}

static const struct of_device_id i2c_hid_of_match[] = {
	{ .compatible = "hid-over-i2c" },
	{},
};
MODULE_DEVICE_TABLE(of, i2c_hid_of_match);
#else
static inline int i2c_hid_of_probe(struct i2c_client *client,
		struct i2c_hid_platform_data *pdata)
{
	return -ENODEV;
}
#endif
static ssize_t hid_show_version(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	ssize_t len;

	mutex_lock(&pearl_lock);
	len = snprintf(buf, PAGE_SIZE, "%d:%d:%d:%d:%d %c",
		       host_mcuver, tpd_ver, kb_ver, kb_connect,
		       tpd_status, '\n');
	mutex_unlock(&pearl_lock);
	return len;
}

static DEVICE_ATTR(version, 0444, hid_show_version, NULL);

static int register_input_pwkey(void)
{
	int ret;

	kb_input_dev = input_allocate_device();
	if (!kb_input_dev) {
		printk(KERN_ERR "failed to allocate input device\n");
		return -ENOMEM;
	}

	set_bit(EV_KEY, kb_input_dev->evbit);
	set_bit(EV_SYN, kb_input_dev->evbit);
	set_bit(KEY_POWER, kb_input_dev->keybit);
	kb_input_dev->name = "kb_input";

	ret = input_register_device(kb_input_dev);
	if (ret) {
		printk(KERN_ERR "failed to register input device: %s\n",
		       __func__);
		input_free_device(kb_input_dev);
		kb_input_dev = NULL;
	} else if (IS_BUILTIN(CONFIG_INPUT_EVDEV) &&
		   !pearl_has_evdev(kb_input_dev, false)) {
		/* Input registration can succeed without evdev. */
		input_unregister_device(kb_input_dev);
		kb_input_dev = NULL;
		ret = -ENODEV;
	}

	return ret;
}

static void unregister_input_pwkey(void)
{
	if (kb_input_dev) {
		input_unregister_device(kb_input_dev);
		kb_input_dev = NULL;
	}
	power_status = 0;
}

#ifdef CONFIG_PM_SLEEP
#define PEARL_STATUS_SIZE 15

static int hid_i2c_read(struct i2c_client *client, u8 *reply)
{
	u8 cmd[2] = { 0, 0 };
	u8 buf[PEARL_STATUS_SIZE];
	struct i2c_msg msgs[2] = {
		{
			.addr = client->addr,
			.flags = client->flags & I2C_M_TEN,
			.len = sizeof(cmd),
			.buf = cmd,
		},
		{
			.addr = client->addr,
			.flags = (client->flags & I2C_M_TEN) | I2C_M_RD,
			.len = sizeof(buf),
			.buf = buf,
		},
	};
	int ret = -EIO;
	int attempt;

	for (attempt = 0; attempt < 3; attempt++) {
		if (attempt)
			usleep_range(10000, 12000);
		ret = i2c_transfer(client->adapter, msgs, 2);
		if (ret == 2) {
			if (reply)
				memcpy(reply, buf, sizeof(buf));
			if (attempt)
				dev_info_ratelimited(&client->dev,
					"%s: status read recovered on attempt %d\n",
					__func__, attempt + 1);
			return 0;
		}
		if (ret != -ENOTCONN && ret != -ENXIO && ret != -EREMOTEIO)
			break;
	}

	dev_err(&client->dev, "%s: I2C READ FAILED=[%d]\n", __func__, ret);
	return ret < 0 ? ret : -EIO;
}
#endif

/*
 * hid_add_device() can succeed even when the first HID probe failed.
 * Rebind only during initial setup, before publishing the endpoint.
 * Probing may wait for IRQs and must run outside both Pearl and HID locks.
 */
static void i2c_hid_pearl_bind(struct hid_device *hid)
{
	int attempt, ret;

	if (READ_ONCE(hid->driver))
		return;
	for (attempt = 0; attempt < 3; attempt++) {
		msleep(20 << attempt);
		ret = device_attach(&hid->dev);
		if (ret > 0)
			return;
		if (ret < 0)
			break;
	}
	hid_warn(hid, "cover HID driver still unbound: %d\n", ret);
}

static int i2c_hid_probe(struct i2c_client *client,
			 const struct i2c_device_id *dev_id)
{
	int ret;
	struct i2c_hid *ihid;
	struct hid_device *hid;
	__u16 hidRegister;
	struct i2c_hid_platform_data *platform_data = client->dev.platform_data;

	dbg_hid("HID probe called for i2c 0x%02x\n", client->addr);

	if (!client->irq) {
		dev_err(&client->dev,
			"HID over i2c has not been provided an Int IRQ\n");
		return -EINVAL;
	}

	if (client->irq < 0) {
		if (client->irq != -EPROBE_DEFER)
			dev_err(&client->dev,
				"HID over i2c doesn't have a valid IRQ\n");
		return client->irq;
	}

	ihid = kzalloc(sizeof(struct i2c_hid), GFP_KERNEL);
	if (!ihid)
		return -ENOMEM;

	if (client->dev.of_node) {
		ret = i2c_hid_of_probe(client, &ihid->pdata);
		if (ret)
			goto err;
	} else if (!platform_data) {
		ret = i2c_hid_acpi_pdata(client, &ihid->pdata);
		if (ret) {
			dev_err(&client->dev,
				"HID register address not provided\n");
			goto err;
		}
	} else {
		ihid->pdata = *platform_data;
	}

	ihid->pdata.supply = devm_regulator_get(&client->dev, "vdd");
	if (IS_ERR(ihid->pdata.supply)) {
		ret = PTR_ERR(ihid->pdata.supply);
		if (ret != -EPROBE_DEFER)
			dev_err(&client->dev, "Failed to get regulator: %d\n",
				ret);
		goto err;
	}

	ret = regulator_enable(ihid->pdata.supply);
	if (ret < 0) {
		dev_err(&client->dev, "Failed to enable regulator: %d\n",
			ret);
		goto err;
	}
	if (ihid->pdata.post_power_delay_ms)
		msleep(ihid->pdata.post_power_delay_ms);

	i2c_set_clientdata(client, ihid);

	ihid->client = client;

	hidRegister = ihid->pdata.hid_descriptor_address;
	ihid->wHIDDescRegister = cpu_to_le16(hidRegister);

	init_waitqueue_head(&ihid->wait);
	mutex_init(&ihid->reset_lock);

	/* we need to allocate the command buffer without knowing the maximum
	 * size of the reports. Let's use HID_MIN_BUFFER_SIZE, then we do the
	 * real computation later. */
	ret = i2c_hid_alloc_buffers(ihid, HID_MIN_BUFFER_SIZE);
	if (ret < 0)
		goto err_regulator;

	i2c_hid_acpi_fix_up_power(&client->dev);

	pm_runtime_get_noresume(&client->dev);
	pm_runtime_set_active(&client->dev);
	pm_runtime_enable(&client->dev);
	device_enable_async_suspend(&client->dev);

	/* Make sure there is something at this address */
	ret = i2c_smbus_read_byte(client);
	if (ret < 0) {
		dev_dbg(&client->dev, "nothing at this address: %d\n", ret);
		ret = -ENXIO;
		goto err_pm;
	}

	ret = i2c_hid_fetch_hid_descriptor(ihid);
	if (ret < 0)
		goto err_pm;

	ihid->quirks = i2c_hid_lookup_quirk(
			le16_to_cpu(ihid->hdesc.wVendorID),
			le16_to_cpu(ihid->hdesc.wProductID));
	ihid->pearl = (ihid->quirks & I2C_HID_QUIRK_RETRY_RESUME) &&
		      of_machine_is_pearl();
	INIT_LIST_HEAD(&ihid->pearl_node);
	ret = i2c_hid_init_irq(client);
	if (ret < 0)
		goto err_pm;

	hid = hid_allocate_device();
	if (IS_ERR(hid)) {
		ret = PTR_ERR(hid);
		goto err_irq;
	}

	ihid->hid = hid;

	hid->driver_data = client;
	hid->ll_driver = &i2c_hid_ll_driver;
	hid->dev.parent = &client->dev;
	hid->bus = BUS_I2C;
	hid->version = le16_to_cpu(ihid->hdesc.bcdVersion);
	hid->vendor = le16_to_cpu(ihid->hdesc.wVendorID);
	hid->product = le16_to_cpu(ihid->hdesc.wProductID);

	snprintf(hid->name, sizeof(hid->name), "%s %04X:%04X",
		 client->name, (u16)hid->vendor, (u16)hid->product);
	strlcpy(hid->phys, dev_name(&client->dev), sizeof(hid->phys));

	/* Only Pearl initializes the reserved HID connection work. */
	if (ihid->pearl) {
		INIT_WORK(&hid->connection_work, i2c_hid_pearl_worker);
		INIT_DELAYED_WORK(&ihid->pearl_retry, i2c_hid_pearl_retry);
		INIT_DELAYED_WORK(&ihid->wake_retry, i2c_hid_pearl_wake_retry);
	}
	ret = hid_add_device(hid);
	if (ret) {
		if (ret != -ENODEV)
			hid_err(client, "can't add hid device: %d\n", ret);
		goto err_irq;
	}
	if (ihid->pearl) {
		i2c_hid_pearl_bind(hid);
		ret = device_create_file(&hid->dev, &dev_attr_version);
		if (ret)
			hid_warn(hid, "version attribute failed: %d\n", ret);
		mutex_lock(&pearl_lock);
		list_add_tail(&ihid->pearl_node, &pearl_devices);
		if (ihid->early_status[2] == 0x06 &&
		    ihid->early_generation == pearl_generation)
			i2c_hid_pearl_status(ihid, ihid->early_status,
					     ihid->early_screen_generation);
		else {
			i2c_hid_pearl_pwkey(ihid);
			i2c_hid_pearl_update(ihid);
		}
		mutex_unlock(&pearl_lock);
#ifdef CONFIG_DRM
		ihid->fb_notifier.notifier_call = hid_drm_notifier_callback;
		if (msm_drm_register_client(&ihid->fb_notifier))
			hid_warn(hid, "DRM notifier registration failed\n");
#endif
	}

	pm_runtime_put(&client->dev);
	return 0;

err_irq:
	free_irq(client->irq, ihid);
	if (ihid->hid)
		hid_destroy_device(ihid->hid);

err_pm:
	pm_runtime_put_noidle(&client->dev);
	pm_runtime_disable(&client->dev);

err_regulator:
	regulator_disable(ihid->pdata.supply);

err:
	i2c_hid_free_buffers(ihid);
	kfree(ihid);
	return ret;
}

static int i2c_hid_remove(struct i2c_client *client)
{
	struct i2c_hid *ihid = i2c_get_clientdata(client);
	struct hid_device *hid = ihid->hid;

	pm_runtime_get_sync(&client->dev);
	pm_runtime_disable(&client->dev);
	pm_runtime_set_suspended(&client->dev);
	pm_runtime_put_noidle(&client->dev);

	free_irq(client->irq, ihid);
	if (ihid->pearl) {
#ifdef CONFIG_DRM
		msm_drm_unregister_client(&ihid->fb_notifier);
#endif
		mutex_lock(&pearl_lock);
		list_del_init(&ihid->pearl_node);
		if (hid->vendor == USB_VENDOR_ID_LENOVO)
			WRITE_ONCE(power_flag, 0);
		if (list_empty(&pearl_devices)) {
			WRITE_ONCE(kb_connect, 0);
			WRITE_ONCE(irq_wake_enabled, false);
			pearl_attach_pending = false;
			pearl_screen_off = false;
			pearl_events = 0;
			pearl_cradle_target = 0;
			cradle_status = 0;
			if (pearl_kb_info)
				unregister_hardware_info("keyboardmcu");
			if (pearl_pad_info)
				unregister_hardware_info("padmcu");
			pearl_pad_info = false;
			pearl_kb_info = false;
			unregister_input_pwkey();
		} else if (cradle_status != pearl_cradle_target) {
			struct i2c_hid *peer;

			peer = list_first_entry(&pearl_devices, struct i2c_hid,
						pearl_node);
			peer->pearl_retries = 0;
			i2c_hid_pearl_queue_retry(peer);
		}
		mutex_unlock(&pearl_lock);
		cancel_delayed_work_sync(&ihid->pearl_retry);
		cancel_delayed_work_sync(&ihid->wake_retry);
		cancel_work_sync(&hid->connection_work);
		device_remove_file(&hid->dev, &dev_attr_version);
	}

	hid_destroy_device(hid);

	if (ihid->bufsize)
		i2c_hid_free_buffers(ihid);

	if (!ihid->supply_off)
		regulator_disable(ihid->pdata.supply);

	kfree(ihid);

	return 0;
}

static void i2c_hid_shutdown(struct i2c_client *client)
{
	struct i2c_hid *ihid = i2c_get_clientdata(client);

	i2c_hid_set_power(client, I2C_HID_PWR_SLEEP);
	free_irq(client->irq, ihid);
	if (ihid->pearl) {
		mutex_lock(&pearl_lock);
		list_del_init(&ihid->pearl_node);
		mutex_unlock(&pearl_lock);
		cancel_delayed_work_sync(&ihid->pearl_retry);
		cancel_delayed_work_sync(&ihid->wake_retry);
		cancel_work_sync(&ihid->hid->connection_work);
	}
}

#ifdef CONFIG_PM_SLEEP
static int i2c_hid_suspend(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct i2c_hid *ihid = i2c_get_clientdata(client);
	struct hid_device *hid = ihid->hid;
	int ret;
	int wake_status;
	dbg_hid("i2c_hid_suspend .\n");

	/* A failed resume left both the regulator and IRQ off. */
	if (ihid->supply_off)
		return 0;

	if (hid->driver && hid->driver->suspend) {
		/*
		 * Wake up the device so that IO issues in
		 * HID driver's suspend code can succeed.
		 */
		ret = pm_runtime_resume(dev);
		if (ret < 0)
			return ret;

		ret = hid->driver->suspend(hid, PMSG_SUSPEND);
		if (ret < 0)
			return ret;
	}

//	if (!pm_runtime_suspended(dev)) {
		/* Save some power */
		i2c_hid_set_power(client, I2C_HID_PWR_SLEEP);
dbg_hid("i2c_hid disable irq .\n");
		disable_irq(client->irq);
//	}

	if (device_may_wakeup(&client->dev)) {
		dbg_hid("i2c_hid_suspend may wakeup. \n");

		wake_status = enable_irq_wake(client->irq);
		if (!wake_status)
			ihid->irq_wake_enabled = true;
		else
			hid_warn(hid, "Failed to enable irq wake: %d\n",
				wake_status);
	} else {
		ret = regulator_disable(ihid->pdata.supply);
		if (ret < 0)
			hid_warn(hid, "Failed to disable supply: %d\n", ret);
		else
			ihid->supply_off = true;
	}

	return 0;
}

/*
 * Both Pearl HID endpoints can NACK or fail transient transfers right after
 * sleep. Retry up to 5 times (10 ms apart, matching S630601 resume behavior)
 * on any I2C error and never reset a controller that failed to power up.
 */
static int i2c_hid_pearl_wake_cmd(struct i2c_client *client,
				  const struct i2c_hid_cmd *cmd)
{
	int ret, attempt;

	for (attempt = 0; attempt < 5; attempt++) {
		if (attempt)
			usleep_range(10000, 12000);

		/* SET_POWER(ON) and RESET both have a zero report ID. */
		ret = i2c_hid_command(client, cmd, NULL, 0);
		if (!ret)
			break;
	}

	if (ret)
		dev_err(&client->dev, "resume command %#x failed: %d\n",
			cmd->opcode, ret);
	else if (attempt)
		dev_info_ratelimited(&client->dev,
			"resume command %#x recovered on attempt %d\n",
			cmd->opcode, attempt + 1);

	return ret;
}

static int i2c_hid_pearl_resume(struct i2c_hid *ihid)
{
	unsigned int screen;
	u8 report[PEARL_STATUS_SIZE];
	int ret, reset, status;

	mutex_lock(&ihid->reset_lock);
	usleep_range(4000, 5000);
	ret = i2c_hid_pearl_wake_cmd(ihid->client, &hid_set_power_cmd);
	if (ret) {
		mutex_unlock(&ihid->reset_lock);
		return ret;
	}

	usleep_range(1000, 5000);
	reset = i2c_hid_pearl_wake_cmd(ihid->client, &hid_reset_nowait_cmd);
	screen = READ_ONCE(pearl_screen_generation);
	mutex_unlock(&ihid->reset_lock);

	/*
	 * This transfer uses private buffers and can consume a status IRQ.
	 * Keep it ordered with IRQ reads until its state has been applied.
	 * Drop reset_lock first: teardown may drain LED work using that lock.
	 */
	mutex_lock(&pearl_lock);
	status = hid_i2c_read(ihid->client, report);
	if (!status && report[2] == 0x06) {
		unsigned int len = report[0] | report[1] << 8;

		if (len >= 9 && len <= sizeof(report))
			i2c_hid_pearl_status(ihid, report, screen);
	}
	/* A detached keyboard MCU may not respond to the status request. */
	if (kb_connect)
		ret = reset ?: status;

	/* A status NACK must not leave pre-suspend contacts active. */
	if ((!reset || !kb_connect) && ihid->hid->driver &&
	    ihid->hid->driver->reset_resume) {
		int rc = ihid->hid->driver->reset_resume(ihid->hid);

		if (!ret)
			ret = rc;
	}
	mutex_unlock(&pearl_lock);
	return ret;
}

static int i2c_hid_power_on_reset(struct i2c_hid *ihid)
{
	struct i2c_client *client = ihid->client;
	int ret;
	int i;

	mutex_lock(&ihid->reset_lock);
	mdelay(4);

	for (i = 1; i <= 5; i++) {
		ret = i2c_hid_set_power(client, I2C_HID_PWR_ON);
		if (!ret)
			break;
		mdelay(10);
		i2c_hid_dbg(ihid,
			    "%s: i2c_hid_set power faile,retry i==%d\n",
			    __func__, i);
	}
	if (ret) {
		dev_err(&client->dev, "failed to power on device.\n");
		goto out_unlock;
	}

	i2c_hid_dbg(ihid, "%s: i2c_hid_set power success\n", __func__);

	ret = i2c_hid_command(client, &hid_reset_nowait_cmd, NULL, 0);
	if (ret)
		dev_err(&client->dev, "failed to reset device (%d).\n", ret);

	ret = hid_i2c_read(client, NULL);
	if (ret) {
		dev_warn(&client->dev,
			 "failed to read status after reset (%d).\n", ret);
		ret = 0;
	}

out_unlock:
	mutex_unlock(&ihid->reset_lock);
	return ret;
}

static int i2c_hid_resume(struct device *dev)
{
	int ret;
	struct i2c_client *client = to_i2c_client(dev);
	struct i2c_hid *ihid = i2c_get_clientdata(client);
	struct hid_device *hid = ihid->hid;
	int wake_status;
dbg_hid("i2c_hid_resume .\n");

	if (ihid->supply_off) {
		ret = regulator_enable(ihid->pdata.supply);
		if (ret < 0) {
			hid_warn(hid, "Failed to enable supply: %d\n", ret);
			return ret;
		}
		ihid->supply_off = false;
		if (ihid->pdata.post_power_delay_ms)
			msleep(ihid->pdata.post_power_delay_ms);
	} else if (ihid->irq_wake_enabled) {
		wake_status = disable_irq_wake(client->irq);
		if (!wake_status)
			ihid->irq_wake_enabled = false;
		else
			hid_warn(hid, "Failed to disable irq wake: %d\n",
				wake_status);
	}

	/* We'll resume to full power */
	pm_runtime_disable(dev);
	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);

	enable_irq(client->irq);
	if (ihid->pearl)
		return i2c_hid_pearl_resume(ihid);

	ret = i2c_hid_power_on_reset(ihid);
	if (!ret && hid->driver && hid->driver->reset_resume)
		ret = hid->driver->reset_resume(hid);
	return ret;
}
#endif

#ifdef CONFIG_PM
static int i2c_hid_runtime_suspend(struct device *dev)
{
//	struct i2c_client *client = to_i2c_client(dev);
	dbg_hid("i2c_hid_runtime_suspend");

//	i2c_hid_set_power(client, I2C_HID_PWR_SLEEP);
//	disable_irq(client->irq);
	return 0;
}

static int i2c_hid_runtime_resume(struct device *dev)
{
//	struct i2c_client *client = to_i2c_client(dev);
	dbg_hid("i2c_hid_runtime_resume");

//	enable_irq(client->irq);
//	i2c_hid_set_power(client, I2C_HID_PWR_ON);
	return 0;
}
#endif

static const struct dev_pm_ops i2c_hid_pm = {
	SET_SYSTEM_SLEEP_PM_OPS(i2c_hid_suspend, i2c_hid_resume)
	SET_RUNTIME_PM_OPS(i2c_hid_runtime_suspend, i2c_hid_runtime_resume,
			   NULL)
};

static const struct i2c_device_id i2c_hid_id_table[] = {
	{ "hid", 0 },
	{ "hid-over-i2c", 0 },
	{ },
};
MODULE_DEVICE_TABLE(i2c, i2c_hid_id_table);


static struct i2c_driver i2c_hid_driver = {
	.driver = {
		.name	= "i2c_hid",
		.pm	= &i2c_hid_pm,
		.acpi_match_table = ACPI_PTR(i2c_hid_acpi_match),
		.of_match_table = of_match_ptr(i2c_hid_of_match),
	},

	.probe		= i2c_hid_probe,
	.remove		= i2c_hid_remove,
	.shutdown	= i2c_hid_shutdown,
	.id_table	= i2c_hid_id_table,
};

module_i2c_driver(i2c_hid_driver);

MODULE_DESCRIPTION("HID over I2C core driver");
MODULE_AUTHOR("Benjamin Tissoires <benjamin.tissoires@gmail.com>");
MODULE_LICENSE("GPL");
