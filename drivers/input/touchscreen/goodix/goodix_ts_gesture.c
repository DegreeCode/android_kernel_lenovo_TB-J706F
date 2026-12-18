/*
 * Goodix Gesture Module
 *
 * Copyright (C) 2019 - 2020 Goodix, Inc.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be a reference
 * to you, when you are integrating the GOODiX's CTP IC into your system,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 */
#include <linux/spinlock.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/interrupt.h>
#include <linux/input.h>
#include <linux/platform_device.h>
#include <linux/version.h>
#include <linux/delay.h>
#include <linux/atomic.h>
#include "goodix_ts_core.h"
#include <linux/irqnr.h>
#ifdef CONFIG_TB_J706F_ZUI12
#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#endif
#define GSX_GESTURE_CMD				0x08
#define GSX_GESTURE_EXIT_CMD			0x0A

#define ENTER_GESTURE_MODE			1
#define EXIT_GESTURE_MODE			0

#define QUERYBIT(longlong, bit) (!!(longlong[bit/8] & (1 << bit%8)))

#define GSX_MAX_KEY_DATA_LEN			64
#define GSX_KEY_DATA_LEN			37
#define GSX_GESTURE_TYPE_LEN			32

/*
 * struct gesture_module - gesture module data
 * @registered: module register state
 * @sysfs_node_created: sysfs node state
 * @gesture_type: store valid gesture type,each bit stand for a gesture
 * @gesture_data: gesture data
 * @gesture_ts_cmd: gesture command data
 */
struct gesture_module {
	atomic_t registered;
	unsigned int kobj_initialized;
	rwlock_t rwlock;
	unsigned char gesture_type[GSX_GESTURE_TYPE_LEN];
	unsigned char gesture_data[GSX_MAX_KEY_DATA_LEN];
	struct goodix_ext_module module;
	struct goodix_ts_cmd cmd;
	struct goodix_ts_cmd exit_cmd;
};

static int gsx_switch_gesture_mode(struct goodix_ts_device *ts_dev, int flag);
static struct gesture_module *gsx_gesture; /*allocated in gesture init module*/

#ifdef CONFIG_TB_J706F_ZUI12
/*
 * Keep the extension on the core list. Only change the requested mode
 * here, so a write while asleep cannot remove the paired resume callback.
 * The core holds goodix_modules.mutex across suspend, resume and IRQ hooks.
 */
static bool gesture_requested;
static bool gesture_armed;
static struct proc_dir_entry *gesture_control;
static struct class *touch_class;
static struct device *touch_device;

void gsx_gesture_enable_ext(int enable)
{
	if (enable == 0 || enable == 1)
		WRITE_ONCE(gesture_requested, enable != 0);
}
EXPORT_SYMBOL_GPL(gsx_gesture_enable_ext);

static ssize_t zui_gesture_store(const char *buf, size_t count)
{
	unsigned int enable;

	if (!count || count > 2 || (count == 2 && buf[1] != '\n') ||
	    kstrtouint(buf, 10, &enable) || enable > 1)
		return -EINVAL;

	gsx_gesture_enable_ext(enable);
	return count;
}

static ssize_t gesture_on_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%u\n", READ_ONCE(gesture_requested));
}

static ssize_t gesture_on_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	return zui_gesture_store(buf, count);
}
static DEVICE_ATTR_RW(gesture_on);

static struct attribute *zui_touch_attrs[] = {
	&dev_attr_gesture_on.attr,
	NULL,
};
ATTRIBUTE_GROUPS(zui_touch);

static ssize_t zui_gesture_read(struct file *file, char __user *buf,
				size_t count, loff_t *pos)
{
	const char *value = READ_ONCE(gesture_requested) ? "1\n" : "0\n";

	return simple_read_from_buffer(buf, count, pos, value, 2);
}

static ssize_t zui_gesture_write(struct file *file, const char __user *buf,
				 size_t count, loff_t *pos)
{
	char value[3];

	if (!count || count >= sizeof(value))
		return -EINVAL;
	if (copy_from_user(value, buf, count))
		return -EFAULT;
	value[count] = '\0';
	return zui_gesture_store(value, count);
}

static const struct file_operations zui_gesture_fops = {
	.owner = THIS_MODULE,
	.read = zui_gesture_read,
	.write = zui_gesture_write,
	.llseek = default_llseek,
};

static void zui_controls_init(void)
{
	gesture_control = proc_create("gesture_control", 0660, NULL,
				      &zui_gesture_fops);
	if (gesture_control)
		proc_set_user(gesture_control, KUIDT_INIT(1000),
			      KGIDT_INIT(1000));
	else
		ts_err("Cannot create gesture_control");

	touch_class = class_create(THIS_MODULE, "touch");
	if (IS_ERR(touch_class)) {
		ts_err("Cannot create ZUI touch class");
		return;
	}

	touch_device = device_create_with_groups(touch_class, NULL, 0, NULL,
						 zui_touch_groups, "tp_dev");
	if (IS_ERR(touch_device))
		ts_err("Cannot create ZUI touch controls");
}

static void zui_controls_exit(void)
{
	if (!IS_ERR_OR_NULL(touch_device))
		device_unregister(touch_device);
	if (!IS_ERR_OR_NULL(touch_class))
		class_destroy(touch_class);
	if (gesture_control)
		proc_remove(gesture_control);
}
#endif

/**
 * gsx_gesture_type_show - show valid gesture type
 *
 * @module: pointer to goodix_ext_module struct
 * @buf: pointer to output buffer
 * Returns >=0 - succeed,< 0 - failed
 */
static ssize_t gsx_gesture_type_show(struct goodix_ext_module *module,
				char *buf)
{
	unsigned int count = 0, i;

	if (atomic_read(&gsx_gesture->registered) != 1) {
		ts_info("Gesture module not register!");
		return -EPERM;
	}
	/* The type list contains raw bytes, including gesture ID zero. */
	read_lock(&gsx_gesture->rwlock);
	for (i = 0; i < GSX_GESTURE_TYPE_LEN * 8; i++)
		if (QUERYBIT(gsx_gesture->gesture_type, i))
			buf[count++] = i;
	read_unlock(&gsx_gesture->rwlock);

	return count;
}

/**
 * gsx_gesture_type_store - set vailed gesture
 *
 * @module: pointer to goodix_ext_module struct
 * @buf: pointer to valid gesture type
 * @count: length of buf
 * Returns >0 - valid gestures, < 0 - failed
 */
static ssize_t gsx_gesture_type_store(struct goodix_ext_module *module,
		const char *buf, size_t count)
{
	size_t i;
	u8 type;

	if (!count || count > GSX_GESTURE_TYPE_LEN * 8 || !buf) {
		ts_err("Parameter error");
		return -EINVAL;
	}

	write_lock(&gsx_gesture->rwlock);
	memset(gsx_gesture->gesture_type, 0, GSX_GESTURE_TYPE_LEN);
	for (i = 0; i < count; i++) {
		type = buf[i];
		gsx_gesture->gesture_type[type / 8] |= BIT(type % 8);
	}
	write_unlock(&gsx_gesture->rwlock);

	return count;
}

static ssize_t gsx_gesture_enable_show(struct goodix_ext_module *module,
		char *buf)
{
#ifdef CONFIG_TB_J706F_ZUI12
	return scnprintf(buf, PAGE_SIZE, "%u\n", READ_ONCE(gesture_requested));
#else
	return scnprintf(buf, PAGE_SIZE, "%d\n",
			 atomic_read(&gsx_gesture->registered));
#endif
}

static ssize_t gsx_gesture_enable_store(struct goodix_ext_module *module,
		const char *buf, size_t count)
{
#ifdef CONFIG_TB_J706F_ZUI12
	ssize_t ret = zui_gesture_store(buf, count);

	if (ret > 0 && buf[0] == '1' &&
	    uid_eq(current_fsuid(), KUIDT_INIT(1000)))
		pr_info_once("Goodix: system enabled gesture wake\n");
	return ret;
#else
	unsigned int tmp;
	int ret;

	if (sscanf(buf, "%u", &tmp) != 1) {
		ts_info("Parameter illegal");
		return -EINVAL;
	}
	ts_debug("Tmp value =%d", tmp);

	if (tmp == 1) {
		if (atomic_read(&gsx_gesture->registered)) {
			ts_debug("Gesture module has aready registered");
			return count;
		}
		ret = goodix_register_ext_module(&gsx_gesture->module);
		if (!ret) {
			ts_info("Gesture module registered!");
			atomic_set(&gsx_gesture->registered, 1);
		} else {
			atomic_set(&gsx_gesture->registered, 0);
			ts_err("Gesture module register failed");
		}
	} else if (tmp == 0) {
		if (!atomic_read(&gsx_gesture->registered)) {
			ts_debug("Gesture module has aready unregistered");
			return count;
		}
		ts_debug("Start unregistered gesture module");
		ret = goodix_unregister_ext_module(&gsx_gesture->module);
		if (!ret) {
			atomic_set(&gsx_gesture->registered, 0);
			ts_info("Gesture module unregistered success");
		} else {
			atomic_set(&gsx_gesture->registered, 1);
			ts_info("Gesture module unregistered failed");
		}
	} else {
		ts_err("Parameter error!");
		return -EINVAL;
	}
	return count;
#endif
}

static ssize_t gsx_gesture_data_show(struct goodix_ext_module *module,
				char *buf)
{
	ssize_t count;

	if (atomic_read(&gsx_gesture->registered) != 1) {
		ts_info("Gesture module not register!");
		return -EPERM;
	}
	if (!buf || !gsx_gesture->gesture_data[2]) {
		ts_info("Parameter error!");
		return -EPERM;
	}
	read_lock(&gsx_gesture->rwlock);

	count = scnprintf(buf, PAGE_SIZE, "Previous gesture type:0x%x\n",
			  gsx_gesture->gesture_data[2]);
	read_unlock(&gsx_gesture->rwlock);

	return count;
}

const struct goodix_ext_attribute gesture_attrs[] = {
	__EXTMOD_ATTR(type, 0600, gsx_gesture_type_show,
		gsx_gesture_type_store),
	__EXTMOD_ATTR(enable, 0644, gsx_gesture_enable_show,
		gsx_gesture_enable_store),
	__EXTMOD_ATTR(data, 0400, gsx_gesture_data_show, NULL)
};

static int gsx_switch_gesture_mode(struct goodix_ts_device *ts_dev, int flag)
{
	int r = 0;
	switch (flag) {
	case ENTER_GESTURE_MODE:
		if (!gsx_gesture->cmd.initialized) {
			if (!ts_dev->reg.command) {
				ts_err("command reg can not be null");
				return -EINVAL;
			}
			gsx_gesture->cmd.cmd_reg = ts_dev->reg.command;
			gsx_gesture->cmd.length = 3;
			gsx_gesture->cmd.cmds[0] = GSX_GESTURE_CMD;
			gsx_gesture->cmd.cmds[1] = 0x0;
			gsx_gesture->cmd.cmds[2] = 0 - GSX_GESTURE_CMD;
			gsx_gesture->cmd.initialized = 1;
		}
		r = ts_dev->hw_ops->send_cmd(ts_dev, &gsx_gesture->cmd);
		break;
	case EXIT_GESTURE_MODE:
		if (!gsx_gesture->exit_cmd.initialized) {
			if (!ts_dev->reg.command) {
				ts_err("command reg can not be null");
				return -EINVAL;
			}
			gsx_gesture->exit_cmd.cmd_reg = ts_dev->reg.command;
			gsx_gesture->exit_cmd.length = 3;
			gsx_gesture->exit_cmd.cmds[0] = GSX_GESTURE_EXIT_CMD;
			gsx_gesture->exit_cmd.cmds[1] = 0x0;
			gsx_gesture->exit_cmd.cmds[2] = 0 - GSX_GESTURE_EXIT_CMD;
			gsx_gesture->exit_cmd.initialized = 1;
		}
		r = ts_dev->hw_ops->send_cmd(ts_dev, &gsx_gesture->exit_cmd);
		break;
	default:
		break;
	}
	return r;
}

#if defined(CONFIG_TB_J706F_ZUI12) && !defined(MODULE)
/*
 * The ROW Android service uses gesture/enable, not the ZUI proc node.
 * Keep ownership with root and let the system group switch wake only.
 * This tree's kernfs_setattr() is available to built-in drivers only.
 */
static int gsx_allow_system_wake(struct kobject *kobj)
{
	struct kernfs_node *kn;
	struct iattr attrs = {
		.ia_valid = ATTR_GID | ATTR_MODE,
		.ia_gid = KGIDT_INIT(1000),
	};
	int ret;

	kn = sysfs_get_dirent(kobj->sd, "enable");
	if (!kn)
		return -ENOENT;
	attrs.ia_mode = (kn->mode & S_IFMT) | 0664;
	ret = kernfs_setattr(kn, &attrs);
	sysfs_put(kn);
	return ret;
}
#endif

static int gsx_gesture_init(struct goodix_ts_core *core_data,
		struct goodix_ext_module *module)
{
	int i, ret = -EINVAL;
	struct goodix_ts_device *ts_dev = core_data->ts_dev;

	if (!core_data || !ts_dev->hw_ops->write || !ts_dev->hw_ops->read) {
		ts_err("Register gesture module failed, ts_core unsupported");
		goto exit_gesture_init;
	}

	memset(gsx_gesture->gesture_type, 0, GSX_GESTURE_TYPE_LEN);
	memset(gsx_gesture->gesture_data, 0xff,
	       sizeof(gsx_gesture->gesture_data));

	ts_debug("Set gesture type manually");
	/* set all bit to 1 to enable all gesture wakeup */
	memset(gsx_gesture->gesture_type, 0xff, GSX_GESTURE_TYPE_LEN);

	if (gsx_gesture->kobj_initialized) {
		ret = 0;
		goto exit_gesture_init;
	}

	ret = kobject_init_and_add(&module->kobj, goodix_get_default_ktype(),
			&core_data->pdev->dev.kobj, "gesture");

	if (ret) {
		ts_err("Create gesture sysfs node error!");
		goto exit_gesture_init;
	}

	ret = 0;
	for (i = 0; i < ARRAY_SIZE(gesture_attrs) && !ret; i++)
		ret = sysfs_create_file(&module->kobj, &gesture_attrs[i].attr);
	if (ret) {
		ts_err("failed create gst sysfs files");
		while (--i >= 0)
			sysfs_remove_file(&module->kobj, &gesture_attrs[i].attr);

		kobject_put(&module->kobj);
		goto exit_gesture_init;
	}

#if defined(CONFIG_TB_J706F_ZUI12) && !defined(MODULE)
	if (gsx_allow_system_wake(&module->kobj))
		ts_err("Cannot grant system access to gesture wake");
#endif
	gsx_gesture->kobj_initialized = 1;

exit_gesture_init:
	return ret;
}

static int gsx_gesture_exit(struct goodix_ts_core *core_data,
		struct goodix_ext_module *module)
{
#ifdef CONFIG_TB_J706F_ZUI12
	if (gesture_armed) {
		disable_irq_wake(core_data->irq);
		gesture_armed = false;
	}
#endif
	atomic_set(&gsx_gesture->registered, 0);
	return 0;
}

/**
 * gsx_gesture_ist - Gesture Irq handle
 * This functions is excuted when interrupt happended and
 * ic in doze mode.
 *
 * @core_data: pointer to touch core data
 * @module: pointer to goodix_ext_module struct
 * return: 0 goon execute, EVT_CANCEL_IRQEVT  stop execute
 */
static int gsx_gesture_ist(struct goodix_ts_core *core_data,
	struct goodix_ext_module *module)
{
	int ret;
	const int key_data_len = GSX_KEY_DATA_LEN;
	u8 clear_reg = 0;
	u8 checksum = 0;
	bool matched;
	u8 temp_data[GSX_KEY_DATA_LEN] = { 0 };
	struct goodix_ts_device *ts_dev = core_data->ts_dev;

#ifdef CONFIG_TB_J706F_ZUI12
	if (!gesture_armed)
		return EVT_CONTINUE;
#endif
	if (atomic_read(&core_data->suspended) == 0)
		return EVT_CONTINUE;

	if (!ts_dev->reg.gesture) {
		ts_err("gesture reg can't be null");
		return EVT_CONTINUE;
	}
	/* get ic gesture state*/
	ret = ts_dev->hw_ops->read(ts_dev, ts_dev->reg.gesture,
					 temp_data, key_data_len);
	if (ret < 0 || ((temp_data[0] & GOODIX_GESTURE_EVENT)  == 0)) {
		ts_debug("invalid gesture event, ret=%d, temp_data[0]=0x%x",
			 ret, temp_data[0]);
		goto re_send_ges_cmd;
	}
	checksum = checksum_u8(temp_data, key_data_len);
	if (checksum) {
		ts_err("Gesture data checksum error:0x%x", checksum);
		ts_info("Gesture data %*ph", key_data_len, temp_data);
		goto re_send_ges_cmd;
	}
	ts_debug("Gesture data:");
	ts_debug("data[0-4]0x%x, 0x%x, 0x%x, 0x%x", temp_data[0], temp_data[1],
		 temp_data[2], temp_data[3]);

	write_lock(&gsx_gesture->rwlock);
	memcpy(gsx_gesture->gesture_data, temp_data, key_data_len);
	matched = QUERYBIT(gsx_gesture->gesture_type, temp_data[2]);
	write_unlock(&gsx_gesture->rwlock);

#ifdef CONFIG_TB_J706F_ZUI12
	if (!READ_ONCE(gesture_requested))
		goto gesture_ist_exit;
#endif
	if (matched) {
		/* do resume routine */
		ts_info("Gesture match success, resume IC");
		input_report_key(core_data->input_dev, KEY_POWER, 1);
		input_sync(core_data->input_dev);
		input_report_key(core_data->input_dev, KEY_POWER, 0);
		input_sync(core_data->input_dev);
		goto gesture_ist_exit;
	} else {
		ts_info("Unsupported gesture:%x", temp_data[2]);
	}

re_send_ges_cmd:
	if (gsx_switch_gesture_mode(core_data->ts_dev,ENTER_GESTURE_MODE))
		ts_info("warning: failed re_send gesture cmd\n");
gesture_ist_exit:
	ts_dev->hw_ops->write(ts_dev, ts_dev->reg.gesture,
				    &clear_reg, 1);
	return EVT_CANCEL_IRQEVT;
}

/**
 * gsx_gesture_before_suspend - execute gesture suspend routine
 * This functions is excuted to set ic into gesture mode
 *
 * @core_data: pointer to touch core data
 * @module: pointer to goodix_ext_module struct
 * return: 0 goon execute, EVT_IRQCANCLED  stop execute
 */
static int gsx_gesture_before_suspend(struct goodix_ts_core *core_data,
	struct goodix_ext_module *module)
{
	int ret;
	const struct goodix_ts_hw_ops *hw_ops = core_data->ts_dev->hw_ops;

	if (hw_ops == NULL) {
		ts_err("Uninitialized  hw_ops");
		return 0;
	}
#ifdef CONFIG_TB_J706F_ZUI12
	if (gesture_armed)
		return EVT_CANCEL_SUSPEND;
	if (!READ_ONCE(gesture_requested))
		return EVT_CONTINUE;

	ret = enable_irq_wake(core_data->irq);
	if (ret) {
		ts_err("enable irq wake fail: %d", ret);
		return EVT_CONTINUE;
	}
	ret = gsx_switch_gesture_mode(core_data->ts_dev, ENTER_GESTURE_MODE);
	if (ret) {
		ts_err("failed enter gesture mode: %d", ret);
		disable_irq_wake(core_data->irq);
		return EVT_CONTINUE;
	}

	gesture_armed = true;
	atomic_set(&core_data->suspended, 1);
#else
	ts_info("Try set IC in gesture mode");
	atomic_set(&core_data->suspended, 1);

	ret = enable_irq_wake(core_data->irq);
	if (ret)
		ts_err("enable irq wake fail");

	ret = gsx_switch_gesture_mode(core_data->ts_dev, ENTER_GESTURE_MODE);
	if (ret != 0)
		ts_err("failed enter gesture mode");
#endif
	return EVT_CANCEL_SUSPEND;
}

static int gsx_gesture_before_resume(struct goodix_ts_core *core_data,
	struct goodix_ext_module *module)
{
	int ret;
	const struct goodix_ts_hw_ops *hw_ops = core_data->ts_dev->hw_ops;
#ifdef CONFIG_TB_J706F_ZUI12
	if (!gesture_armed)
		return EVT_CONTINUE;
	gesture_armed = false;
	ret = disable_irq_wake(core_data->irq);
	if (ret)
		ts_err("disable irq wake failed: %d", ret);
	if (!hw_ops || !hw_ops->resume)
		return EVT_CONTINUE;
#else
	struct irq_desc *desc = irq_to_desc(core_data->irq);
	if (hw_ops == NULL) {
		ts_err("Uninitialized hw_ops");
		return 0;
	}
	if (desc->wake_depth == 0) {
			ts_err("goodix Unbalanced IRQ %d wake disable\n", core_data->irq);
			}
	else{
	ret = disable_irq_wake(core_data->irq);
	if (ret)
		ts_err("disable irq wake fail");
	}

#endif
	core_data->ts_dev->hw_ops->resume(core_data->ts_dev);
	ts_info("Exit from gesture mode");
	atomic_set(&core_data->suspended, 0);
	return EVT_CANCEL_RESUME;
}

static struct goodix_ext_module_funcs gsx_gesture_funcs = {
	.irq_event = gsx_gesture_ist,
	.init = gsx_gesture_init,
	.exit = gsx_gesture_exit,
	.before_suspend = gsx_gesture_before_suspend,
	.before_resume = gsx_gesture_before_resume
};

static int __init goodix_gsx_gesture_init(void)
{
	/* initialize core_data->ts_dev->gesture_cmd */
	int result;
	ts_info("gesture module init");
	gsx_gesture = kzalloc(sizeof(struct gesture_module), GFP_KERNEL);
	if (!gsx_gesture)
		return -ENOMEM;
	gsx_gesture->module.funcs = &gsx_gesture_funcs;
	gsx_gesture->module.priority = EXTMOD_PRIO_GESTURE;
	gsx_gesture->module.name = "Goodix_gsx_gesture";
	gsx_gesture->module.priv_data = gsx_gesture;
	gsx_gesture->kobj_initialized = 0;
	atomic_set(&gsx_gesture->registered, 0);
	rwlock_init(&gsx_gesture->rwlock);
	result = goodix_register_ext_module(&(gsx_gesture->module));
	if (result) {
		kfree(gsx_gesture);
		gsx_gesture = NULL;
		return result;
	}
	atomic_set(&gsx_gesture->registered, 1);
#ifdef CONFIG_TB_J706F_ZUI12
	zui_controls_init();
#endif

	return result;
}

static void __exit goodix_gsx_gesture_exit(void)
{
	int i, ret;
	ts_info("gesture module exit");
#ifdef CONFIG_TB_J706F_ZUI12
	zui_controls_exit();
	cancel_work_sync(&gsx_gesture->module.work);
#endif
	if (atomic_read(&gsx_gesture->registered)) {
		ret = goodix_unregister_ext_module(&gsx_gesture->module);
		atomic_set(&gsx_gesture->registered, 0);
	}
	if (gsx_gesture->kobj_initialized) {
		for (i = 0; i < ARRAY_SIZE(gesture_attrs); i++)
			sysfs_remove_file(&gsx_gesture->module.kobj,
					  &gesture_attrs[i].attr);

		kobject_put(&gsx_gesture->module.kobj);
	}

	kfree(gsx_gesture);
}

module_init(goodix_gsx_gesture_init);
module_exit(goodix_gsx_gesture_exit);

MODULE_DESCRIPTION("Goodix gsx Touchscreen Gesture Module");
MODULE_AUTHOR("Goodix, Inc.");
MODULE_LICENSE("GPL v2");
