 /*
  * Goodix Touchscreen Driver
  * Core layer of touchdriver architecture.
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
  *
  */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/interrupt.h>
#include <linux/of_platform.h>
#include <linux/completion.h>
#include <linux/debugfs.h>
#include <linux/of_irq.h>
#ifdef CONFIG_FB
#include <linux/notifier.h>
#include <linux/fb.h>
#endif
#ifdef CONFIG_DRM
#include <linux/msm_drm_notify.h>
#endif
#include "goodix_ts_core.h"

#if LINUX_VERSION_CODE > KERNEL_VERSION(2, 6, 38)
#include <linux/input/mt.h>
#define INPUT_TYPE_B_PROTOCOL
#endif

#define GOOIDX_INPUT_PHYS	"goodix_ts/input0"
#define PINCTRL_STATE_ACTIVE    "pmx_ts_active"
#define PINCTRL_STATE_SUSPEND   "pmx_ts_suspend"

static int goodix_ts_remove(struct platform_device *pdev);
int goodix_start_later_init(struct goodix_ts_core *ts_core);
void goodix_ts_dev_release(void);

struct goodix_module goodix_modules;

#define CORE_MODULE_UNPROBED     0
#define CORE_MODULE_PROB_SUCCESS 1
#define CORE_MODULE_PROB_FAILED -1
#define CORE_MODULE_REMOVED     -2
#define gipoenavdd 1
int core_module_prob_sate = CORE_MODULE_UNPROBED;


extern int register_hardware_info(const char *name, const char *model);
char hardinfo[64];

//@reset_delay_time reset_delay_time flag;  -0730
int reset_delay_time =0;
int esd_flag;
DEFINE_MUTEX(goodix_tp_reset_lock);
struct goodix_ts_core *tp_core;

#define GOODIX_RESUME_RETRIES 3
/* GT7386 raises a late interrupt ~340 ms after the first readback. */
#define GOODIX_RESUME_ESD_DELAY msecs_to_jiffies(500)

/* Keep private PM state out of the exported extension module ABI. */
struct goodix_ts_pm {
	struct goodix_ts_core core;
	struct delayed_work resume_work;
	unsigned int resume_retries;
	bool screen_on;
	bool resume_confirmed;
	bool resume_pending;
	bool suspend_pending;
	bool removing;
	bool fw_updating;
	bool irq_blocked;
	bool tool_irq_blocked;
	bool tool_esd_disabled;
	bool esd_disabled;
	bool resume_esd_pending;
	bool restore_irq;
	bool ready;
	bool sysfs_ready;
	bool gesture_active;
	unsigned int io_users;
	struct completion io_idle;
};

static DEFINE_MUTEX(goodix_pm_lock);
static DEFINE_MUTEX(goodix_init_lock);
static DEFINE_MUTEX(goodix_esd_io_lock);

/* Covered by goodix_pm_lock, even across an I2C unbind and rebind. */
static struct goodix_ts_pm *goodix_ready_pm;
static bool goodix_display_on = true;

static void goodix_replay_sleep(struct goodix_ts_pm *pm, bool enable);

static struct goodix_ts_pm *goodix_pm_state(struct goodix_ts_core *core)
{
	return container_of(core, struct goodix_ts_pm, core);
}

/* Pin hardware from submission through the final firmware notification. */
bool goodix_ts_io_get(struct goodix_ts_core *core, bool during_init)
{
	struct goodix_ts_pm *pm = goodix_pm_state(core);
	bool allowed;

	mutex_lock(&goodix_pm_lock);
	allowed = !pm->removing && (during_init || pm->ready);
	if (allowed)
		pm->io_users++;
	mutex_unlock(&goodix_pm_lock);
	return allowed;
}

bool goodix_ts_io_put(struct goodix_ts_core *core)
{
	struct goodix_ts_pm *pm = goodix_pm_state(core);
	bool removing;

	mutex_lock(&goodix_pm_lock);
	removing = pm->removing;
	pm->io_users--;
	if (!pm->io_users && removing)
		complete(&pm->io_idle);
	mutex_unlock(&goodix_pm_lock);
	return !removing;
}

static int goodix_ts_set_irq(struct goodix_ts_core *core, bool enable);
static void goodix_ts_restore_esd(struct goodix_ts_pm *pm, bool resumed);

/**
 * __do_register_ext_module - register external module
 * to register into touch core modules structure
 */
static void  __do_register_ext_module(struct work_struct *work)
{
	struct goodix_ext_module *module =
			container_of(work, struct goodix_ext_module, work);
	struct goodix_ext_module *ext_module, *next;
	struct list_head *insert_point = &goodix_modules.head;

	ts_info("__do_register_ext_module IN");

	if (core_module_prob_sate == CORE_MODULE_PROB_FAILED
		|| core_module_prob_sate == CORE_MODULE_REMOVED) {
		ts_err("core layer state error %d", core_module_prob_sate);
		return;
	}

	if (core_module_prob_sate == CORE_MODULE_UNPROBED) {
		/* waitting for core layer */
		if (!wait_for_completion_timeout(&goodix_modules.core_comp,
						 25 * HZ)) {
			ts_err("Module [%s] timeout", module->name);
			return;
		}
	}

	/* driver probe failed */
	if (core_module_prob_sate != CORE_MODULE_PROB_SUCCESS) {
		ts_err("Can't register ext_module core error");
		return;
	}

	ts_info("start register ext_module");

	/* prority level *must* be set */
	if (module->priority == EXTMOD_PRIO_RESERVED) {
		ts_err("Priority of module [%s] needs to be set",
		       module->name);
		return;
	}

	mutex_lock(&goodix_modules.mutex);
	if (core_module_prob_sate != CORE_MODULE_PROB_SUCCESS) {
		mutex_unlock(&goodix_modules.mutex);
		return;
	}
	if (!list_empty(&goodix_modules.head)) {
		list_for_each_entry_safe(ext_module, next,
					 &goodix_modules.head, list) {
			if (ext_module == module) {
				ts_info("Module [%s] already exists",
					module->name);
				mutex_unlock(&goodix_modules.mutex);
				return;
			}
		}

		list_for_each_entry_safe(ext_module, next,
					 &goodix_modules.head, list) {
			/* small value of priority have
			 * higher priority level
			 */
			if (ext_module->priority >= module->priority) {
				insert_point = &ext_module->list;
				break;
			}
		}
	}

	if (module->funcs && module->funcs->init) {
		if (module->funcs->init(goodix_modules.core_data,
					module) < 0) {
			ts_err("Module [%s] init error",
			       module->name ? module->name : " ");
			mutex_unlock(&goodix_modules.mutex);
			return;
		}
	}

	list_add(&module->list, insert_point->prev);
	goodix_modules.count++;
	mutex_unlock(&goodix_modules.mutex);

	/* A new gesture listener may arrive after the IC has gone to sleep. */
	if (module->priority == EXTMOD_PRIO_GESTURE) {
		mutex_lock(&goodix_pm_lock);
		if (goodix_ready_pm && !goodix_ready_pm->gesture_active)
			goodix_replay_sleep(goodix_ready_pm, true);
		mutex_unlock(&goodix_pm_lock);
	}

	ts_info("Module [%s] registered,priority:%u",
		module->name,
		module->priority);
}

/**
 * goodix_register_ext_module - interface for external module
 * to register into touch core modules structure
 *
 * @module: pointer to external module to be register
 * return: 0 ok, <0 failed
 */
int goodix_register_ext_module(struct goodix_ext_module *module)
{
	if (!module)
		return -EINVAL;

	if (!goodix_modules.initilized) {
		goodix_modules.initilized = true;
		INIT_LIST_HEAD(&goodix_modules.head);
		mutex_init(&goodix_modules.mutex);
		init_completion(&goodix_modules.core_comp);
	}

	ts_info("goodix_register_ext_module IN");

	INIT_WORK(&module->work, __do_register_ext_module);
	schedule_work(&module->work);

	ts_info("goodix_register_ext_module OUT");

	return 0;
}
EXPORT_SYMBOL_GPL(goodix_register_ext_module);

static int goodix_remove_ext_module(struct goodix_ext_module *module)
{
	struct goodix_ext_module *ext_module, *next;
	bool found = false;
	int ret;

	if (!module)
		return -EINVAL;

	if (!goodix_modules.initilized)
		return -EINVAL;

	if (!goodix_modules.core_data)
		return -ENODEV;

	mutex_lock(&goodix_modules.mutex);
	if (!list_empty(&goodix_modules.head)) {
		list_for_each_entry_safe(ext_module, next,
					 &goodix_modules.head, list) {
			if (ext_module == module) {
				found = true;
				break;
			}
		}
	} else {
		mutex_unlock(&goodix_modules.mutex);
		return -EFAULT;
	}

	if (!found) {
		ts_err("Module [%s] never registed",
				module->name);
		mutex_unlock(&goodix_modules.mutex);
		return -EFAULT;
	}

	/*
	 * As on device removal, serialize exit with the gesture hooks.
	 * Keep a failed wake release reachable for the next resume.
	 */
	if (module->funcs && module->funcs->exit) {
		ret = module->funcs->exit(goodix_modules.core_data, module);
		if (ret) {
			mutex_unlock(&goodix_modules.mutex);
			return ret;
		}
	}
	if (module->priority == EXTMOD_PRIO_GESTURE) {
		struct goodix_ts_pm *pm;

		pm = goodix_pm_state(goodix_modules.core_data);
		WRITE_ONCE(pm->gesture_active, false);
	}
	list_del(&module->list);
	goodix_modules.count--;
	mutex_unlock(&goodix_modules.mutex);

	ts_info("Moudle [%s] unregistered",
		module->name ? module->name : " ");
	return 0;
}

int goodix_unregister_ext_module(struct goodix_ext_module *module)
{
	struct goodix_ts_pm *pm;
	bool gesture, enabled;
	int ret;

	if (!module || module->priority != EXTMOD_PRIO_GESTURE)
		return goodix_remove_ext_module(module);

	/* Drain the IRQ before removing its gesture acknowledgment hook. */
	mutex_lock(&goodix_pm_lock);
	pm = goodix_ready_pm;
	gesture = pm && pm->gesture_active;
	enabled = gesture && atomic_read(&pm->core.irq_enabled);
	if (enabled)
		goodix_ts_set_irq(&pm->core, false);

	ret = goodix_remove_ext_module(module);
	if (ret && enabled)
		goodix_ts_set_irq(&pm->core, true);
	else if (!ret && gesture)
		goodix_replay_sleep(pm, false);
	mutex_unlock(&goodix_pm_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(goodix_unregister_ext_module);

static void goodix_remove_all_ext_modules(void)
{
	struct goodix_ext_module *ext_module, *next;

	if (!goodix_modules.initilized || !goodix_modules.core_data)
		return;

	mutex_lock(&goodix_modules.mutex);
	if (!list_empty(&goodix_modules.head)) {
		list_for_each_entry_safe(ext_module, next,
					 &goodix_modules.head, list) {
			list_del(&ext_module->list);
			goodix_modules.count--;
			if (ext_module->funcs && ext_module->funcs->exit)
				ext_module->funcs->exit(goodix_modules.core_data,
							ext_module);
		}
	}

	mutex_unlock(&goodix_modules.mutex);
}

static void goodix_ext_sysfs_release(struct kobject *kobj)
{
	ts_info("Kobject released!");
}

#define to_ext_module(kobj)	container_of(kobj,\
				struct goodix_ext_module, kobj)
#define to_ext_attr(attr)	container_of(attr,\
				struct goodix_ext_attribute, attr)

static ssize_t goodix_ext_sysfs_show(struct kobject *kobj,
		struct attribute *attr, char *buf)
{
	struct goodix_ext_module *module = to_ext_module(kobj);
	struct goodix_ext_attribute *ext_attr = to_ext_attr(attr);

	if (ext_attr->show)
		return ext_attr->show(module, buf);

	return -EIO;
}

static ssize_t goodix_ext_sysfs_store(struct kobject *kobj,
		struct attribute *attr, const char *buf, size_t count)
{
	struct goodix_ext_module *module = to_ext_module(kobj);
	struct goodix_ext_attribute *ext_attr = to_ext_attr(attr);

	if (ext_attr->store)
		return ext_attr->store(module, buf, count);

	return -EIO;
}

static const struct sysfs_ops goodix_ext_ops = {
	.show = goodix_ext_sysfs_show,
	.store = goodix_ext_sysfs_store
};

static struct kobj_type goodix_ext_ktype = {
	.release = goodix_ext_sysfs_release,
	.sysfs_ops = &goodix_ext_ops,
};

struct kobj_type *goodix_get_default_ktype(void)
{
	return &goodix_ext_ktype;
}
EXPORT_SYMBOL_GPL(goodix_get_default_ktype);

struct kobject *goodix_get_default_kobj(void)
{
	struct kobject *kobj = NULL;

	if (goodix_modules.core_data &&
			goodix_modules.core_data->pdev)
		kobj = &goodix_modules.core_data->pdev->dev.kobj;
	return kobj;
}
EXPORT_SYMBOL_GPL(goodix_get_default_kobj);

/* debug fs */
struct debugfs_buf {
	struct debugfs_blob_wrapper buf;
	int pos;
	struct dentry *dentry;
} goodix_dbg;

void goodix_msg_printf(const char *fmt, ...)
{
	va_list args;
	int r;

	if (!goodix_dbg.dentry)
		return;
	if (goodix_dbg.pos < goodix_dbg.buf.size) {
		va_start(args, fmt);
		r = vscnprintf(goodix_dbg.buf.data + goodix_dbg.pos,
			       goodix_dbg.buf.size - goodix_dbg.pos, fmt, args);
		goodix_dbg.pos += r;
		va_end(args);
	}
}
EXPORT_SYMBOL_GPL(goodix_msg_printf);

static int goodix_debugfs_init(void)
{
	struct dentry *r_b;

	goodix_dbg.buf.size = PAGE_SIZE;
	goodix_dbg.pos = 0;
	goodix_dbg.buf.data = kzalloc(goodix_dbg.buf.size, GFP_KERNEL);
	if (goodix_dbg.buf.data == NULL) {
		pr_err("Debugfs init failed\n");
		goto exit;
	}
	r_b = debugfs_create_blob("goodix_ts", 0644, NULL, &goodix_dbg.buf);
	if (!r_b) {
		pr_err("Debugfs create failed\n");
		return -ENOENT;
	}
	goodix_dbg.dentry = r_b;

exit:
	return 0;
}

static void goodix_debugfs_exit(void)
{
	debugfs_remove(goodix_dbg.dentry);
	goodix_dbg.dentry = NULL;
	pr_info("Debugfs module exit\n");
}

/* show external module infomation */
static ssize_t goodix_ts_extmod_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct goodix_ext_module *module, *next;
	size_t offset = 0;

	mutex_lock(&goodix_modules.mutex);
	list_for_each_entry_safe(module, next, &goodix_modules.head, list) {
		offset += scnprintf(buf + offset, PAGE_SIZE - offset,
				    "priority:%u module:%s\n",
				    module->priority, module->name);
		if (offset == PAGE_SIZE - 1)
			break;
	}
	mutex_unlock(&goodix_modules.mutex);
	return offset;
}

/* show driver infomation */
static ssize_t goodix_ts_driver_info_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	return snprintf(buf, PAGE_SIZE, "DriverVersion:%s\n",
			GOODIX_DRIVER_VERSION);
}

/* Both version attributes must respect controller sleep and reset. */
int goodix_ts_read_version(struct goodix_ts_core *core,
			   struct goodix_ts_version *version)
{
	struct goodix_ts_device *dev = core->ts_dev;
	int ret;

	ret = goodix_ts_command_begin(core);
	if (ret)
		return ret;
	ret = dev->hw_ops->read_version(dev, version);
	goodix_ts_command_end(core);
	return ret ?: (version->valid ? 0 : -EIO);
}

static ssize_t goodix_ts_chip_info_show(struct device *dev,
					struct device_attribute *attr,
					char *buf)
{
	struct goodix_ts_core *core = dev_get_drvdata(dev);
	struct goodix_ts_version version = { 0 };
	int ret;

	ret = goodix_ts_read_version(core, &version);
	if (ret)
		return ret;

	return scnprintf(buf, PAGE_SIZE,
			 "TouchDeviceName:%s\nPID:%.*s\nVID:%02x%02x%02x%02x\nSensID:%02x\n",
			 core->ts_dev->name, GOODIX_PID_MAX_LEN, version.pid,
			 version.vid[0], version.vid[1], version.vid[2],
			 version.vid[3], version.sensor_id);
}

#ifdef CONFIG_TOUCHSCREEN_GOODIX_GT738X_TOOLS
bool goodix_ts_sync_readable(struct goodix_ts_core *core)
{
	struct goodix_ts_pm *pm = goodix_pm_state(core);

	return READ_ONCE(pm->ready) && !READ_ONCE(pm->removing) &&
	       READ_ONCE(pm->screen_on) && !READ_ONCE(pm->fw_updating) &&
	       !READ_ONCE(pm->resume_pending) &&
	       !atomic_read(&core->suspended) &&
	       atomic_read(&core->irq_enabled);
}
#endif

/* Exclude firmware, lid resets and display transitions from manual I/O. */
int goodix_ts_command_begin(struct goodix_ts_core *core)
{
	struct goodix_ts_pm *pm = goodix_pm_state(core);

	mutex_lock(&goodix_pm_lock);
	if (!pm->ready || pm->removing || pm->fw_updating || !pm->screen_on ||
	    pm->resume_pending || atomic_read(&core->suspended)) {
		mutex_unlock(&goodix_pm_lock);
		return -EBUSY;
	}
	mutex_lock(&goodix_tp_reset_lock);
	/* Serialize with the watchdog without postponing its deadline. */
	mutex_lock(&goodix_esd_io_lock);
	goodix_ts_set_irq(core, false);
	return 0;
}

#if IS_MODULE(CONFIG_TOUCHSCREEN_GOODIX_GT738X_TOOLS)
EXPORT_SYMBOL_GPL(goodix_ts_command_begin);
#endif

void goodix_ts_command_end(struct goodix_ts_core *core)
{
	struct goodix_ts_pm *pm = goodix_pm_state(core);

	if (!pm->irq_blocked && !pm->tool_irq_blocked) {
		goodix_ts_set_irq(core, true);
		goodix_ts_restore_esd(pm, false);
	}
	mutex_unlock(&goodix_esd_io_lock);
	mutex_unlock(&goodix_tp_reset_lock);
	mutex_unlock(&goodix_pm_lock);
}

#if IS_MODULE(CONFIG_TOUCHSCREEN_GOODIX_GT738X_TOOLS)
EXPORT_SYMBOL_GPL(goodix_ts_command_end);
#endif

int goodix_ts_manual_reset(struct goodix_ts_core *core)
{
	int ret = goodix_ts_command_begin(core);

	if (ret)
		return ret;
	if (core->ts_dev->hw_ops->reset)
		ret = core->ts_dev->hw_ops->reset(core->ts_dev);
	else
		ret = -EOPNOTSUPP;
	goodix_ts_command_end(core);
	return ret;
}

#if IS_MODULE(CONFIG_TOUCHSCREEN_GOODIX_GT738X_TOOLS)
EXPORT_SYMBOL_GPL(goodix_ts_manual_reset);
#endif

static ssize_t goodix_ts_reset_store(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t count)
{
	int en, ret;

	if (kstrtoint(buf, 10, &en) || en != 1)
		return -EINVAL;
	ret = goodix_ts_manual_reset(dev_get_drvdata(dev));
	if (ret)
		return ret;
	return count;
}

static ssize_t goodix_ts_read_cfg_show(struct device *dev,
				       struct device_attribute *attr,
				       char *buf)
{
	struct goodix_ts_core *core_data = dev_get_drvdata(dev);
	struct goodix_ts_device *ts_dev = core_data->ts_dev;
	int ret, i, offset = 0;
	u8 *cfg_buf;

	cfg_buf = kzalloc(PAGE_SIZE, GFP_KERNEL);
	if (!cfg_buf)
		return -ENOMEM;

	ret = goodix_ts_command_begin(core_data);
	if (!ret) {
		if (ts_dev->hw_ops->read_config)
			ret = ts_dev->hw_ops->read_config(ts_dev, cfg_buf);
		else
			ret = -EINVAL;
		goodix_ts_command_end(core_data);
	}

	for (i = 0; i < ret && offset < PAGE_SIZE - 1; i++)
		offset += scnprintf(buf + offset, PAGE_SIZE - offset,
				    "%s%02x,", i && i % 20 == 0 ? "\n" : "",
				    cfg_buf[i]);
	kfree(cfg_buf);
	return ret < 0 ? ret : offset;
}

static u8 ascii2hex(u8 a)
{
	s8 value = 0;

	if (a >= '0' && a <= '9')
		value = a - '0';
	else if (a >= 'A' && a <= 'F')
		value = a - 'A' + 0x0A;
	else if (a >= 'a' && a <= 'f')
		value = a - 'a' + 0x0A;
	else
		value = 0xff;

	return value;
}

static int goodix_ts_convert_0x_data(const u8 *buf, int buf_size,
				     unsigned char *out_buf, u32 *out_buf_len)
{
	int i, m_size = 0;
	int temp_index = 0;
	u8 high, low;

	for (i = 0; i < buf_size; i++) {
		if (buf[i] == 'x' || buf[i] == 'X')
			m_size++;
	}

	if (m_size <= 1 || m_size > GOODIX_CFG_MAX_SIZE) {
		ts_err("cfg file ERROR, valid data count:%d\n", m_size);
		return -EINVAL;
	}
	*out_buf_len = m_size;

	for (i = 0; i < buf_size; i++) {
		if (buf[i] != 'x' && buf[i] != 'X')
			continue;

		if (temp_index >= m_size || buf_size - i < 3) {
			ts_err("exchange cfg data error, overflow,"
			       "temp_index:%d,m_size:%d\n",
			       temp_index, m_size);
			return -EINVAL;
		}
		high = ascii2hex(buf[i + 1]);
		low = ascii2hex(buf[i + 2]);
		if (high == 0xff || low == 0xff) {
			ts_err("failed convert: 0x%x, 0x%x",
				buf[i + 1], buf[i + 2]);
			return -EINVAL;
		}
		out_buf[temp_index++] = (high << 4) + low;
	}
	return 0;
}

static int goodix_ts_write_config(struct goodix_ts_core *core,
				  struct goodix_ts_config *config)
{
	struct goodix_ts_device *dev = core->ts_dev;
	int ret;

	if (!dev->hw_ops->send_config)
		return -EOPNOTSUPP;
	config->reg_base = dev->reg.cfg_addr;
	mutex_init(&config->lock);
	config->initialized = TS_CFG_STABLE;
	ret = goodix_ts_command_begin(core);
	if (ret)
		return ret;
	ret = dev->hw_ops->send_config(dev, config);
	goodix_ts_command_end(core);
	return ret;
}

static ssize_t goodix_ts_send_cfg_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	const struct firmware *cfg;
	struct goodix_ts_config *config;
	int en, ret;

	if (kstrtoint(buf, 10, &en) || en != 1)
		return -EINVAL;

	ret = request_firmware(&cfg, GOODIX_DEFAULT_CFG_NAME, dev);
	if (ret)
		return ret;

	config = kzalloc(sizeof(*config), GFP_KERNEL);
	if (!config) {
		ret = -ENOMEM;
		goto release;
	}
	ret = goodix_ts_convert_0x_data(cfg->data, cfg->size, config->data,
					&config->length);
	if (!ret)
		ret = goodix_ts_write_config(dev_get_drvdata(dev), config);
	kfree(config);
release:
	release_firmware(cfg);
	if (ret)
		return ret;
	return count;
}

/* show irq infomation */
static ssize_t goodix_ts_irq_info_show(struct device *dev,
				       struct device_attribute *attr,
				       char *buf)
{
	struct goodix_ts_core *core_data = dev_get_drvdata(dev);
	struct irq_desc *desc;
	size_t offset = 0;
	int r;

	r = snprintf(&buf[offset], PAGE_SIZE, "irq:%u\n", core_data->irq);
	if (r < 0)
		return -EINVAL;

	offset += r;
	r = snprintf(&buf[offset], PAGE_SIZE - offset, "state:%s\n",
		     atomic_read(&core_data->irq_enabled) ?
		     "enabled" : "disabled");
	if (r < 0)
		return -EINVAL;

	desc = irq_to_desc(core_data->irq);
	offset += r;
	r = snprintf(&buf[offset], PAGE_SIZE - offset, "disable-depth:%d\n",
		     desc->depth);
	if (r < 0)
		return -EINVAL;

	offset += r;
	r = snprintf(&buf[offset], PAGE_SIZE - offset, "trigger-count:%zu\n",
		core_data->irq_trig_cnt);
	if (r < 0)
		return -EINVAL;

	offset += r;
	r = snprintf(&buf[offset], PAGE_SIZE - offset,
		     "echo 0/1 > irq_info to disable/enable irq");
	if (r < 0)
		return -EINVAL;

	offset += r;
	return offset;
}

/* enable/disable irq */
static ssize_t goodix_ts_irq_info_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	struct goodix_ts_core *core_data = dev_get_drvdata(dev);
	int en, ret;

	if (sscanf(buf, "%d", &en) != 1)
		return -EINVAL;

	ret = goodix_ts_irq_enable(core_data, en);
	if (ret)
		return ret;
	return count;
}

/* Register read/write */
static DEFINE_MUTEX(reg_rw_mutex);
static u16 rw_addr;
static u32 rw_len;
static u8 rw_flag;
static u8 show_buf[PAGE_SIZE];

static ssize_t goodix_ts_reg_rw_show(struct device *dev,
			struct device_attribute *attr, char *buf)
{
	struct goodix_ts_core *core_data = dev_get_drvdata(dev);
	struct goodix_ts_device *ts_dev = core_data->ts_dev;
	int ret = -EINVAL;

	mutex_lock(&reg_rw_mutex);
	if (rw_flag != 1 || !rw_addr || !rw_len || rw_len > sizeof(show_buf))
		goto out;

	ret = goodix_ts_command_begin(core_data);
	if (ret)
		goto out;
	ret = ts_dev->hw_ops->read(ts_dev, rw_addr, show_buf, rw_len);
	goodix_ts_command_end(core_data);
	if (ret)
		ret = scnprintf(buf, PAGE_SIZE,
				"failed read addr(%x), len(%u)\n",
				rw_addr, rw_len);
	else
		ret = scnprintf(buf, PAGE_SIZE, "0x%x,%u {%*ph}\n",
				rw_addr, rw_len, (int)rw_len, show_buf);
out:
	mutex_unlock(&reg_rw_mutex);
	return ret;
}

static ssize_t goodix_ts_reg_rw_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct goodix_ts_core *core_data = dev_get_drvdata(dev);
	struct goodix_ts_device *ts_dev = core_data->ts_dev;
	char *input, *pos, *token;
	u8 store_buf[32];
	u16 addr;
	u32 len, i;
	int ret = -EINVAL;

	if (!buf || count < 2 || buf[1] != ':' ||
	    (buf[0] != 'r' && buf[0] != 'w'))
		return -EINVAL;

	input = kstrndup(buf + 2, count - 2, GFP_KERNEL);
	if (!input)
		return -ENOMEM;
	pos = input;
	token = strsep(&pos, ":");
	if (!token || kstrtou16(token, 16, &addr))
		goto out;
	token = strsep(&pos, ":");
	if (!token || kstrtou32(token, 0, &len) || !len ||
	    len > sizeof(store_buf))
		goto out;

	if (buf[0] == 'w') {
		for (i = 0; i < len; i++) {
			token = strsep(&pos, ":");
			if (!token || kstrtou8(token, 16, &store_buf[i]))
				goto out;
		}
	}

	mutex_lock(&reg_rw_mutex);
	rw_flag = buf[0] == 'r' ? 1 : 2;
	rw_addr = addr;
	rw_len = len;
	if (rw_flag == 2) {
		ret = goodix_ts_command_begin(core_data);
		if (ret)
			goto unlock;
		ret = ts_dev->hw_ops->write(ts_dev, rw_addr, store_buf, rw_len);
		goodix_ts_command_end(core_data);
		if (ret)
			goto unlock;
	}
	ret = count;
unlock:
	mutex_unlock(&reg_rw_mutex);
out:
	kfree(input);
	return ret;
}

static int write_mode;

static ssize_t goodix_ts_writemode_show(struct device *dev,
					struct device_attribute *attr,
					char *buf)
{
	struct goodix_ts_core *core_data = dev_get_drvdata(dev);
	struct goodix_ts_device *ts_dev = core_data ? core_data->ts_dev : NULL;
	u8 reg_val[3] = { 0 };
	int ret;

	if (!ts_dev || !ts_dev->hw_ops || !ts_dev->hw_ops->read)
		return -ENODEV;

	ret = goodix_ts_command_begin(core_data);
	if (ret)
		return ret;
	ret = ts_dev->hw_ops->read(ts_dev, 0x8040, reg_val, sizeof(reg_val));
	goodix_ts_command_end(core_data);
	if (ret) {
		pr_err("read fail\n");
		return -EINVAL;
	}

	pr_info("mela read0 0x8040:0x%x\n", reg_val[0]);
	pr_info("mela read1 0x8040:0x%x\n", reg_val[1]);
	pr_info("mela read2 0x8040:0x%x\n", reg_val[2]);

	return snprintf(buf, PAGE_SIZE, "writing mode:%d\n",
			READ_ONCE(write_mode));
}

static ssize_t goodix_ts_writemode_store(struct device *dev,
					 struct device_attribute *attr,
					 const char *buf, size_t count)
{
	struct goodix_ts_core *core_data = dev_get_drvdata(dev);
	struct goodix_ts_device *ts_dev = core_data ? core_data->ts_dev : NULL;
	u8 cmd_on[3] = { 0x16, 0x00, 0xea };
	u8 cmd_off[3] = { 0x17, 0x00, 0xe9 };
	int val, ret;

	if (!ts_dev || !ts_dev->hw_ops || !ts_dev->hw_ops->write)
		return -ENODEV;

	if (kstrtoint(buf, 10, &val) || (val != 0 && val != 1))
		return -EINVAL;

	ret = goodix_ts_command_begin(core_data);
	if (ret)
		return ret;
	if (val == 1)
		ret = ts_dev->hw_ops->write(ts_dev, 0x8040, cmd_on,
					    sizeof(cmd_on));
	else
		ret = ts_dev->hw_ops->write(ts_dev, 0x8040, cmd_off,
					    sizeof(cmd_off));
	if (!ret)
		WRITE_ONCE(write_mode, val);
	goodix_ts_command_end(core_data);
	if (ret) {
		ts_err("write_mode %d command failed: %d", val, ret);
		return ret;
	}
	return count;
}

static DEVICE_ATTR(extmod_info, S_IRUGO, goodix_ts_extmod_show, NULL);
static DEVICE_ATTR(driver_info, S_IRUGO, goodix_ts_driver_info_show, NULL);
static DEVICE_ATTR(chip_info, S_IRUGO, goodix_ts_chip_info_show, NULL);
static DEVICE_ATTR(reset, S_IWUSR | S_IWGRP, NULL, goodix_ts_reset_store);
static DEVICE_ATTR(send_cfg, S_IWUSR | S_IWGRP, NULL, goodix_ts_send_cfg_store);
static DEVICE_ATTR(read_cfg, S_IRUGO, goodix_ts_read_cfg_show, NULL);
static DEVICE_ATTR(irq_info, S_IRUGO | S_IWUSR | S_IWGRP,
		   goodix_ts_irq_info_show, goodix_ts_irq_info_store);
static DEVICE_ATTR(reg_rw, S_IRUGO | S_IWUSR | S_IWGRP,
		   goodix_ts_reg_rw_show, goodix_ts_reg_rw_store);
static DEVICE_ATTR(writemode, S_IRUGO | S_IWUSR | S_IWGRP,
		   goodix_ts_writemode_show, goodix_ts_writemode_store);

static struct attribute *sysfs_attrs[] = {
	&dev_attr_extmod_info.attr,
	&dev_attr_driver_info.attr,
	&dev_attr_chip_info.attr,
	&dev_attr_reset.attr,
	&dev_attr_send_cfg.attr,
	&dev_attr_read_cfg.attr,
	&dev_attr_irq_info.attr,
	&dev_attr_reg_rw.attr,
	&dev_attr_writemode.attr,
	NULL,
};

static const struct attribute_group sysfs_group = {
	.attrs = sysfs_attrs,
};

static ssize_t goodix_sysfs_config_write(struct file *file,
		struct kobject *kobj, struct bin_attribute *attr,
		char *buf, loff_t pos, size_t count)
{
	struct platform_device *pdev = container_of(kobj_to_dev(kobj),
				struct platform_device, dev);
	struct goodix_ts_core *ts_core = platform_get_drvdata(pdev);
	struct goodix_ts_config *config = NULL;
	int ret;

	if (pos != 0 || count > GOODIX_CFG_MAX_SIZE) {
		ts_info("pos(%d) != 0, cfg size %zu", (int)pos, count);
		return -EINVAL;
	}

	config = kzalloc(sizeof(struct goodix_ts_config), GFP_KERNEL);
	if (config == NULL)
		return -ENOMEM;

	memcpy(config->data, buf, count);
	config->length = count;
	ret = goodix_ts_write_config(ts_core, config);
	kfree(config);
	if (ret)
		return ret;
	return count;
}

static ssize_t goodix_sysfs_config_read(struct file *file,
		struct kobject *kobj, struct bin_attribute *attr,
		char *buf, loff_t pos, size_t size)
{
	struct platform_device *pdev = container_of(kobj_to_dev(kobj),
				struct platform_device, dev);
	struct goodix_ts_core *ts_core = platform_get_drvdata(pdev);
	struct goodix_ts_device *ts_dev = ts_core->ts_dev;
	int ret;

	ts_debug("pos = %d, size = %zu", (int)pos, size);

	if (pos != 0)
		return 0;

	if (size < GOODIX_CFG_LEN)
		return -EINVAL;
	ret = goodix_ts_command_begin(ts_core);
	if (ret)
		return ret;
	if (ts_dev->hw_ops->read_config)
		ret = ts_dev->hw_ops->read_config(ts_dev, buf);
	else
		ret = -EINVAL;
	goodix_ts_command_end(ts_core);

	ts_debug("read config ret %d", ret);
	return ret;
}

static struct bin_attribute goodix_config_bin_attr = {
	.attr = {
		.name = "config_bin",
		.mode = S_IRUGO | S_IWUSR | S_IWGRP,
	},
	.size = GOODIX_CFG_MAX_SIZE,
	.read = goodix_sysfs_config_read,
	.write = goodix_sysfs_config_write,
};

static int goodix_ts_sysfs_init(struct goodix_ts_core *core_data)
{
	int ret;

	ret = sysfs_create_bin_file(&core_data->pdev->dev.kobj,
				    &goodix_config_bin_attr);
	if (ret) {
		ts_err("failed create config bin attr");
		return ret;
	}

	ret = sysfs_create_group(&core_data->pdev->dev.kobj, &sysfs_group);
	if (ret) {
		ts_err("failed create core sysfs group");
		sysfs_remove_bin_file(&core_data->pdev->dev.kobj,
				      &goodix_config_bin_attr);
		return ret;
	}

	return ret;
}

static void goodix_ts_sysfs_exit(struct goodix_ts_core *core_data)
{
	sysfs_remove_bin_file(&core_data->pdev->dev.kobj,
			      &goodix_config_bin_attr);
	sysfs_remove_group(&core_data->pdev->dev.kobj, &sysfs_group);
}

/* event notifier */
static BLOCKING_NOTIFIER_HEAD(ts_notifier_list);
/**
 * goodix_ts_register_client - register a client notifier
 * @nb: notifier block to callback on events
 *  see enum ts_notify_event in goodix_ts_core.h
 */
int goodix_ts_register_notifier(struct notifier_block *nb)
{
	return blocking_notifier_chain_register(&ts_notifier_list, nb);
}
EXPORT_SYMBOL(goodix_ts_register_notifier);

/**
 * goodix_ts_unregister_client - unregister a client notifier
 * @nb: notifier block to callback on events
 *	see enum ts_notify_event in goodix_ts_core.h
 */
int goodix_ts_unregister_notifier(struct notifier_block *nb)
{
	return blocking_notifier_chain_unregister(&ts_notifier_list, nb);
}
EXPORT_SYMBOL(goodix_ts_unregister_notifier);

/**
 * fb_notifier_call_chain - notify clients of fb_events
 *	see enum ts_notify_event in goodix_ts_core.h
 */
int goodix_ts_blocking_notify(enum ts_notify_event evt, void *v)
{
	bool serialize = evt == NOTIFY_FWUPDATE_START ||
		evt == NOTIFY_FWUPDATE_SUCCESS ||
		evt == NOTIFY_FWUPDATE_FAILED ||
		evt == NOTIFY_ESD_ON || evt == NOTIFY_ESD_OFF;
	int ret;

	/* Take PM before the chain's read lock, as suspend/resume do. */
	if (serialize)
		mutex_lock(&goodix_pm_lock);
	ret = blocking_notifier_call_chain(&ts_notifier_list,
			(unsigned long)evt, v);
	if (serialize)
		mutex_unlock(&goodix_pm_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(goodix_ts_blocking_notify);

static void goodix_ts_report_pen(struct input_dev *dev,
		struct goodix_pen_data *pen_data)
{
	int i;
//ts_err("pen report coords.status %d.\n",pen_data->coords.status);
	if (pen_data->coords.status == TS_TOUCH) {
		input_report_key(dev, BTN_TOUCH, 1);
		input_report_key(dev, pen_data->coords.tool_type, 1);
	} else if (pen_data->coords.status == TS_RELEASE) {	
		input_report_key(dev, BTN_TOUCH, 0);
		input_report_key(dev, pen_data->coords.tool_type, 0);
	}
	if (pen_data->coords.status) {
		input_report_abs(dev, ABS_X, pen_data->coords.x);
		input_report_abs(dev, ABS_Y, pen_data->coords.y);
		input_report_abs(dev, ABS_PRESSURE, pen_data->coords.p);
		input_report_abs(dev, ABS_TILT_X, pen_data->coords.tilt_x);
		input_report_abs(dev, ABS_TILT_Y, pen_data->coords.tilt_y);
	}
	/* report pen button */
	for (i = 0; i < GOODIX_MAX_PEN_KEY; i++) {
		if (!pen_data->keys[i].status)
			continue;
		if (pen_data->keys[i].status == TS_TOUCH)
			input_report_key(dev, pen_data->keys[i].code, 1);
		else if (pen_data->keys[i].status == TS_RELEASE)
			input_report_key(dev, pen_data->keys[i].code, 0);
	}
	input_sync(dev);
}

static void goodix_ts_report_finger(struct input_dev *dev,
		struct goodix_touch_data *touch_data)
{
	unsigned int touch_num = touch_data->touch_num;
	int i;

	/* The input core suppresses unchanged key states. */
	input_report_key(dev, BTN_TOUCH, !!touch_num);

	for (i = 0; i < GOODIX_MAX_TOUCH; i++) {
		if (!touch_data->coords[i].status)
			continue;
		input_mt_slot(dev, i);
		if (touch_data->coords[i].status != TS_TOUCH)
			input_mt_report_slot_state(dev, MT_TOOL_FINGER, false);
		if (touch_data->coords[i].status == TS_RELEASE)
			continue;
		input_mt_report_slot_state(dev, MT_TOOL_FINGER, true);
		input_report_abs(dev, ABS_MT_POSITION_X,
				 touch_data->coords[i].x);
		input_report_abs(dev, ABS_MT_POSITION_Y,
				 touch_data->coords[i].y);
		input_report_abs(dev, ABS_MT_TOUCH_MAJOR,
				 touch_data->coords[i].w);
	}

	/* report panel key */
	for (i = 0; i < GOODIX_MAX_TP_KEY; i++) {
		if (!touch_data->keys[i].status)
			continue;
		if (touch_data->keys[i].status == TS_TOUCH)
			input_report_key(dev, touch_data->keys[i].code, 1);
		else if (touch_data->keys[i].status == TS_RELEASE)
			input_report_key(dev, touch_data->keys[i].code, 0);
	}
	input_sync(dev);
}

/**
 * goodix_ts_threadirq_func - Bottom half of interrupt
 * This functions is excuted in thread context,
 * sleep in this function is permit.
 *
 * @core_data: pointer to touch core data
 * return: 0 ok, <0 failed
 */
static irqreturn_t goodix_ts_threadirq_func(int irq, void *data)
{
	struct goodix_ts_core *core_data = data;
	struct goodix_ts_device *ts_dev =  core_data->ts_dev;
	struct goodix_ext_module *ext_module, *next;
	struct goodix_ts_event *ts_event = &core_data->ts_event;
	u8 irq_flag[2];
	int r;

	core_data->irq_trig_cnt++;
	/* Wait for a gesture command in flight before deciding to skip it. */
	mutex_lock(&goodix_modules.mutex);
	if (READ_ONCE(goodix_pm_state(core_data)->suspend_pending) &&
	    !READ_ONCE(goodix_pm_state(core_data)->gesture_active)) {
		mutex_unlock(&goodix_modules.mutex);
		return IRQ_HANDLED;
	}
	list_for_each_entry_safe(ext_module, next,
				 &goodix_modules.head, list) {
		if (!ext_module->funcs->irq_event)
			continue;
		r = ext_module->funcs->irq_event(core_data, ext_module);
		if (r == EVT_CANCEL_IRQEVT) {
			mutex_unlock(&goodix_modules.mutex);
			return IRQ_HANDLED;
		}
	}
	mutex_unlock(&goodix_modules.mutex);

	if (atomic_read(&core_data->suspended))
		return IRQ_HANDLED;

	/* read touch data from touch device */
	r = ts_dev->hw_ops->event_handler(ts_dev, ts_event);
	if (likely(r >= 0)) {
		if ((ts_event->event_type & EVENT_TOUCH) == EVENT_TOUCH) {
			/* report touch */
			goodix_ts_report_finger(core_data->input_dev,
					&ts_event->touch_data);
		}
		if (ts_dev->board_data.pen_enable &&
			((ts_event->event_type & EVENT_PEN) == EVENT_PEN)) {
			goodix_ts_report_pen(core_data->pen_dev,
					&ts_event->pen_data);
		}
	}

	/* clean irq flag */
	irq_flag[0] = 0;
	irq_flag[1] = 0;
	ts_dev->hw_ops->write_nodelay(ts_dev, ts_dev->reg.coor, irq_flag, 2);

	return IRQ_HANDLED;
}

/**
 * goodix_ts_init_irq - Requset interrput line from system
 * @core_data: pointer to touch core data
 * return: 0 ok, <0 failed
 */
int goodix_ts_irq_setup(struct goodix_ts_core *core_data)
{
	const struct goodix_ts_board_data *ts_bdata = board_data(core_data);
	int r;

	/* if ts_bdata-> irq is invalid */
	if (ts_bdata->irq <= 0)
		core_data->irq = gpio_to_irq(ts_bdata->irq_gpio);
	else
		core_data->irq = ts_bdata->irq;

	ts_info("IRQ:%u,flags:%d", core_data->irq, (int)ts_bdata->irq_flags);
	r = devm_request_threaded_irq(&core_data->pdev->dev,
				      core_data->irq, NULL,
				      goodix_ts_threadirq_func,
				      ts_bdata->irq_flags | IRQF_ONESHOT,
				      GOODIX_CORE_DRIVER_NAME,
				      core_data);
	if (r < 0)
		ts_err("Failed to requeset threaded irq:%d", r);
	else
		atomic_set(&core_data->irq_enabled, 1);

	return r;
}

/**
 * goodix_ts_set_irq - change the hardware state without changing user policy
 * @core_data: pointer to touch core data
 * enable: enable or disable irq
 * return: 0 ok, <0 failed
 */
static int goodix_ts_set_irq(struct goodix_ts_core *core_data,
			bool enable)
{
	if (enable) {
		if (!atomic_cmpxchg(&core_data->irq_enabled, 0, 1)) {
			enable_irq(core_data->irq);
			ts_debug("Irq enabled");
		}
	} else {
		if (atomic_cmpxchg(&core_data->irq_enabled, 1, 0)) {
			disable_irq(core_data->irq);
			ts_debug("Irq disabled");
		}
	}

	return 0;
}

/**
 * goodix_ts_power_init - Get regulator for touch device
 * @core_data: pointer to touch core data
 * return: 0 ok, <0 failed
 */
static int goodix_ts_power_init(struct goodix_ts_core *core_data)
{
	struct goodix_ts_board_data *ts_bdata;
	struct device *dev = NULL;
	int r = 0;

	ts_info("Power init");
	/* dev:i2c client device or spi slave device*/
	dev =  core_data->ts_dev->dev;
	ts_bdata = board_data(core_data);

	if (strlen(ts_bdata->avdd_name)) {
		core_data->avdd = devm_regulator_get(dev,
				 ts_bdata->avdd_name);
		if (IS_ERR_OR_NULL(core_data->avdd)) {
			r = PTR_ERR(core_data->avdd);
			ts_err("Failed to get regulator avdd:%d", r);
			core_data->avdd = NULL;
			return r;
		}
	} else {
		ts_info("Avdd name is NULL[skip]");
	}

	return r;
}

/**
 * goodix_ts_power_on - Turn on power to the touch device
 * @core_data: pointer to touch core data
 * return: 0 ok, <0 failed
 */
int goodix_ts_power_on(struct goodix_ts_core *core_data)
{
	struct goodix_ts_board_data *ts_bdata = board_data(core_data);
	int r;

	ts_info("Device power on");
	if (core_data->power_on)
		return 0;

	if (!core_data->avdd) {
		core_data->power_on = 1;
		return 0;
	}

	r = regulator_enable(core_data->avdd);
	if (!r) {
		ts_info("regulator enable SUCCESS");
		if (ts_bdata->power_on_delay_us)
			usleep_range(ts_bdata->power_on_delay_us,
				     ts_bdata->power_on_delay_us);
	} else {
		ts_err("Failed to enable analog power:%d", r);
		return r;
	}

	core_data->power_on = 1;
	return 0;
}

/**
 * goodix_ts_power_off - Turn off power to the touch device
 * @core_data: pointer to touch core data
 * return: 0 ok, <0 failed
 */
int goodix_ts_power_off(struct goodix_ts_core *core_data)
{
	struct goodix_ts_board_data *ts_bdata = board_data(core_data);
	int r;

	ts_info("Device power off");
	if (!core_data->power_on)
		return 0;
	
	if (core_data->avdd) {
		r = regulator_disable(core_data->avdd);
		if (!r) {
			ts_info("regulator disable SUCCESS");
			if (ts_bdata->power_off_delay_us)
				usleep_range(ts_bdata->power_off_delay_us,
					     ts_bdata->power_off_delay_us);
		} else {
			ts_err("Failed to disable analog power:%d", r);
			return r;
		}
	}

	core_data->power_on = 0;
	return 0;
}

#ifdef CONFIG_PINCTRL
/**
 * goodix_ts_pinctrl_init - Get pinctrl handler and pinctrl_state
 * @core_data: pointer to touch core data
 * return: 0 ok, <0 failed
 */
static int goodix_ts_pinctrl_init(struct goodix_ts_core *core_data)
{
	int r = 0;

	/* get pinctrl handler from of node */
	core_data->pinctrl = devm_pinctrl_get(core_data->ts_dev->dev);
	if (IS_ERR_OR_NULL(core_data->pinctrl)) {
		ts_info("Failed to get pinctrl handler[need confirm]");
		core_data->pinctrl = NULL;
		return -EINVAL;
	}
	ts_debug("success get pinctrl");
	/* active state */
	core_data->pin_sta_active = pinctrl_lookup_state(core_data->pinctrl,
				PINCTRL_STATE_ACTIVE);
	if (IS_ERR_OR_NULL(core_data->pin_sta_active)) {
		r = PTR_ERR(core_data->pin_sta_active);
		ts_err("Failed to get pinctrl state:%s, r:%d",
				PINCTRL_STATE_ACTIVE, r);
		core_data->pin_sta_active = NULL;
		goto exit_pinctrl_put;
	}
	ts_debug("success get avtive pinctrl state");

	/* suspend state */
	core_data->pin_sta_suspend = pinctrl_lookup_state(core_data->pinctrl,
				PINCTRL_STATE_SUSPEND);
	if (IS_ERR_OR_NULL(core_data->pin_sta_suspend)) {
		r = PTR_ERR(core_data->pin_sta_suspend);
		ts_err("Failed to get pinctrl state:%s, r:%d",
				PINCTRL_STATE_SUSPEND, r);
		core_data->pin_sta_suspend = NULL;
		goto exit_pinctrl_put;
	}
	ts_debug("success get suspend pinctrl state");

	return 0;
exit_pinctrl_put:
	devm_pinctrl_put(core_data->pinctrl);
	core_data->pinctrl = NULL;
	return r;
}
#endif

/**
 * goodix_ts_gpio_setup - Request gpio resources from GPIO subsysten
 *	reset_gpio and irq_gpio number are obtained from goodix_ts_device
 *  which created in hardware layer driver. e.g.goodix_xx_i2c.c
 *	A goodix_ts_device should set those two fileds to right value
 *	before registed to touch core driver.
 * @core_data: pointer to touch core data
 * return: 0 ok, <0 failed
 */
static int goodix_ts_gpio_setup(struct goodix_ts_core *core_data)
{
	struct goodix_ts_board_data *ts_bdata = board_data(core_data);
	int r = 0;

	ts_info("GPIO setup,reset-gpio:%d, irq-gpio:%d",
		ts_bdata->reset_gpio, ts_bdata->irq_gpio);
	/*
	 * after kenerl3.13, gpio_ api is deprecated, new
	 * driver should use gpiod_ api.
	 */
	r = devm_gpio_request_one(&core_data->pdev->dev, ts_bdata->reset_gpio,
				  GPIOF_OUT_INIT_HIGH, "ts_reset_gpio");
	if (r < 0) {
		ts_err("Failed to request reset gpio, r:%d", r);
		return r;
	}

	r = devm_gpio_request_one(&core_data->pdev->dev, ts_bdata->irq_gpio,
				  GPIOF_IN, "ts_irq_gpio");
	if (r < 0) {
		ts_err("Failed to request irq gpio, r:%d", r);
		return r;
	}
	if (gpio_is_valid(ts_bdata->avdden_gpio)) {
		r = devm_gpio_request_one(&core_data->pdev->dev,
					  ts_bdata->avdden_gpio,
					  GPIOF_OUT_INIT_HIGH, "tpavdden_gpio");
		if (r)
			return r;
	}
	return 0;
}

/**
 * goodix_input_set_params - set input parameters
 */
static void goodix_ts_set_input_params(struct input_dev *input_dev,
		struct goodix_ts_board_data *ts_bdata)
{
	int i;

	if (ts_bdata->swap_axis)
		swap(ts_bdata->panel_max_x, ts_bdata->panel_max_y);

	input_set_abs_params(input_dev, ABS_MT_POSITION_X,
			     0, ts_bdata->panel_max_x, 0, 0);
	input_set_abs_params(input_dev, ABS_MT_POSITION_Y,
			     0, ts_bdata->panel_max_y, 0, 0);
	input_set_abs_params(input_dev, ABS_MT_TOUCH_MAJOR,
			     0, ts_bdata->panel_max_w, 0, 0);

	if (ts_bdata->panel_max_key) {
		for (i = 0; i < ts_bdata->panel_max_key; i++)
			input_set_capability(input_dev, EV_KEY,
					     ts_bdata->panel_key_map[i]);
	}
}

/**
 * goodix_ts_input_dev_config - Requset and config a input device
 *  then register it to input sybsystem.
 *  NOTE that some hardware layer may provide a input device
 *  (ts_dev->input_dev not NULL).
 * @core_data: pointer to touch core data
 * return: 0 ok, <0 failed
 */
static int goodix_ts_input_dev_config(struct goodix_ts_core *core_data)
{
	struct goodix_ts_board_data *ts_bdata = board_data(core_data);
	struct input_dev *input_dev = NULL;
	int r;

	input_dev = input_allocate_device();
	if (!input_dev) {
		ts_err("Failed to allocated input device");
		return -ENOMEM;
	}

	core_data->input_dev = input_dev;
	input_set_drvdata(input_dev, core_data);

	input_dev->name = GOODIX_CORE_DRIVER_NAME;
	input_dev->phys = GOOIDX_INPUT_PHYS;
	input_dev->id.product = 0xDEAD;
	input_dev->id.vendor = 0xBEEF;
	input_dev->id.version = 10427;

	__set_bit(EV_SYN, input_dev->evbit);
	__set_bit(EV_KEY, input_dev->evbit);
	__set_bit(EV_ABS, input_dev->evbit);
	__set_bit(BTN_TOUCH, input_dev->keybit);
	__set_bit(BTN_TOOL_FINGER, input_dev->keybit);

#ifdef INPUT_PROP_DIRECT
	__set_bit(INPUT_PROP_DIRECT, input_dev->propbit);
#endif

	/* set input parameters */
	goodix_ts_set_input_params(input_dev, ts_bdata);

#ifdef INPUT_TYPE_B_PROTOCOL
#if LINUX_VERSION_CODE > KERNEL_VERSION(3, 7, 0)
	r = input_mt_init_slots(input_dev, GOODIX_MAX_TOUCH, INPUT_MT_DIRECT);
	if (r) {
		input_free_device(input_dev);
		core_data->input_dev = NULL;
		return r;
	}
#else
	input_mt_init_slots(input_dev, GOODIX_MAX_TOUCH);
#endif
#endif

	input_set_capability(input_dev, EV_KEY, KEY_POWER);

	r = input_register_device(input_dev);
	if (r < 0) {
		ts_err("Unable to register input device");
		input_free_device(input_dev);
		core_data->input_dev = NULL;
		return r;
	}

	return 0;
}

static int goodix_ts_pen_dev_config(struct goodix_ts_core *core_data)
{
	struct goodix_ts_board_data *ts_bdata = board_data(core_data);
	struct input_dev *pen_dev = NULL;
	int r;

	pen_dev = input_allocate_device();
	if (!pen_dev) {
		ts_err("Failed to allocated pen device");
		return -ENOMEM;
	}
	core_data->pen_dev = pen_dev;
	input_set_drvdata(pen_dev, core_data);

	pen_dev->name = GOODIX_PEN_DRIVER_NAME;
	pen_dev->id.product = 0xDEAD;
	pen_dev->id.vendor = 0xBEEF;
	pen_dev->id.version = 10427;

	pen_dev->evbit[0] |= BIT_MASK(EV_KEY) | BIT_MASK(EV_ABS);
	__set_bit(ABS_X, pen_dev->absbit);
	__set_bit(ABS_Y, pen_dev->absbit);
	__set_bit(ABS_TILT_X, pen_dev->absbit);
	__set_bit(ABS_TILT_Y, pen_dev->absbit);
	__set_bit(BTN_STYLUS, pen_dev->keybit);
//	__set_bit(BTN_LEFT, pen_dev->keybit);
	__set_bit(BTN_STYLUS2, pen_dev->keybit);
	__set_bit(BTN_TOUCH, pen_dev->keybit);
	__set_bit(BTN_TOOL_PEN, pen_dev->keybit);
	__set_bit(INPUT_PROP_POINTER, pen_dev->propbit);
	input_set_abs_params(pen_dev, ABS_X, 0, ts_bdata->panel_max_x, 0, 0);
	input_set_abs_params(pen_dev, ABS_Y, 0, ts_bdata->panel_max_y, 0, 0);
	input_set_abs_params(pen_dev, ABS_PRESSURE, 0,
			     GOODIX_PEN_MAX_PRESSURE, 0, 0);
	input_set_abs_params(pen_dev, ABS_TILT_X, -1*GOODIX_PEN_MAX_TILT, GOODIX_PEN_MAX_TILT, 0, 0);
	input_set_abs_params(pen_dev, ABS_TILT_Y, -1*GOODIX_PEN_MAX_TILT, GOODIX_PEN_MAX_TILT, 0, 0);

	r = input_register_device(pen_dev);
	if (r < 0) {
		ts_err("Unable to register pen device");
		input_free_device(pen_dev);
		core_data->pen_dev = NULL;
		return r;
	}

	return 0;
}

void goodix_ts_input_dev_remove(struct goodix_ts_core *core_data)
{
	if (core_data->input_dev)
		input_unregister_device(core_data->input_dev);
	core_data->input_dev = NULL;
}

void goodix_ts_pen_dev_remove(struct goodix_ts_core *core_data)
{
	if (core_data->pen_dev)
		input_unregister_device(core_data->pen_dev);
	core_data->pen_dev = NULL;
}

/**
 * goodix_ts_esd_work - check hardware status and recovery
 *  the hardware if needed.
 */
static void goodix_ts_esd_work(struct work_struct *work)
{
	struct delayed_work *dwork = to_delayed_work(work);
	struct goodix_ts_esd *ts_esd = container_of(dwork,
			struct goodix_ts_esd, esd_work);
	struct goodix_ts_core *core = container_of(ts_esd,
			struct goodix_ts_core, ts_esd);
	struct goodix_ts_pm *pm = goodix_pm_state(core);
	struct goodix_ts_board_data *ts_bdata = board_data(core);
	const struct goodix_ts_hw_ops *hw_ops = ts_hw_ops(core);
	unsigned long delay = 2 * HZ;
	int r = 0;

	mutex_lock(&goodix_esd_io_lock);
	if (!atomic_read(&ts_esd->esd_on))
		goto out;

	if (pm->resume_esd_pending) {
		/* Never give a second marker loss another grace period. */
		pm->resume_esd_pending = false;
		r = goodix_check_resume_esd(core->ts_dev);
		if (!r) {
			/* Keep the original two-second watchdog deadline. */
			delay -= GOODIX_RESUME_ESD_DELAY;
			goto requeue;
		}
		ts_err("post-resume ESD verification failed: %d", r);
	} else if (hw_ops->check_hw) {
		r = hw_ops->check_hw(core->ts_dev);
	}
	if (r < 0) {
#ifdef gipoenavdd
		r = gpio_direction_output(ts_bdata->avdden_gpio, 0);
		if (!r)
			r = gpio_direction_output(ts_bdata->avdden_gpio, 1);
		if (r) {
			ts_err("ESD power cycle failed: %d", r);
			goto requeue;
		}
#else
		goodix_ts_power_off(core);
		goodix_ts_power_on(core);
#endif
		if (hw_ops->reset) {
			if (goodix_ts_set_irq(core, false))
				ts_err("disable irq before reset failed");
			hw_ops->reset(core->ts_dev);
			if (goodix_ts_set_irq(core, true))
				ts_err("enable irq after reset failed");
		}

		/*init esd*/
		r = hw_ops->init_esd(core->ts_dev);
		if (r < 0)
			ts_err("failed init esd");
	} else {
		/*init esd*/
		r = hw_ops->init_esd(core->ts_dev);
		if (r < 0)
			ts_err("failed init watch dog");
	}

requeue:
	if (atomic_read(&ts_esd->esd_on))
		schedule_delayed_work(&ts_esd->esd_work, delay);
out:
	mutex_unlock(&goodix_esd_io_lock);
}

/**
 * goodix_ts_esd_on - turn on esd protection
 */
void goodix_ts_esd_on(struct goodix_ts_core *core)
{
	struct goodix_ts_esd *ts_esd = &core->ts_esd;
	unsigned long delay = goodix_pm_state(core)->resume_esd_pending ?
			      GOODIX_RESUME_ESD_DELAY : 2 * HZ;

	atomic_set(&ts_esd->esd_on, 1);
	if (!schedule_delayed_work(&ts_esd->esd_work, delay))
		ts_info("esd work already in workqueue");
	ts_info("esd on");
}

/**
 * goodix_ts_esd_off - turn off esd protection
 */
void goodix_ts_esd_off(struct goodix_ts_core *core)
{
	struct goodix_ts_esd *ts_esd = &core->ts_esd;
	int ret;

	atomic_set(&ts_esd->esd_on, 0);
	ret = cancel_delayed_work_sync(&ts_esd->esd_work);
	goodix_pm_state(core)->resume_esd_pending = false;
	ts_info("Esd off, esd work state %d", ret);
}

/* Caller holds the PM and lid reset locks. */
static void goodix_ts_restore_esd(struct goodix_ts_pm *pm, bool resumed)
{
	struct goodix_ts_core *core = &pm->core;

	if (!core->ts_esd.ts_core || pm->esd_disabled || pm->irq_blocked ||
	    pm->tool_irq_blocked || pm->tool_esd_disabled ||
	    !pm->screen_on || pm->resume_pending || pm->removing ||
	    pm->fw_updating || atomic_read(&core->suspended) ||
	    !atomic_read(&core->irq_enabled))
		return;

	if (pm->resume_confirmed)
		WRITE_ONCE(esd_flag, NOTIFY_RESUME);
	if (!atomic_read(&core->ts_esd.esd_on)) {
		pm->resume_esd_pending = resumed && !core->ts_dev->reg.esd &&
			core->ts_dev->chip_version.valid &&
			!memcmp(core->ts_dev->chip_version.pid, "7386", 4);
		goodix_ts_esd_on(core);
	}
}

/* Tools and irq_info set policy. PM and the watchdog only mask temporarily. */
static int goodix_ts_irq_policy(struct goodix_ts_core *core, bool enable,
				bool tool)
{
	struct goodix_ts_pm *pm = goodix_pm_state(core);
	bool blocked, replay = false;
	int ret = 0;

	mutex_lock(&goodix_pm_lock);
	if (!pm->ready || pm->removing) {
		ret = -ENODEV;
		goto out;
	}
	mutex_lock(&goodix_tp_reset_lock);
	blocked = pm->irq_blocked || pm->tool_irq_blocked;
	if (tool)
		pm->tool_irq_blocked = !enable;
	else
		pm->irq_blocked = !enable;
	if (pm->irq_blocked || pm->tool_irq_blocked) {
		if (core->ts_esd.ts_core)
			goodix_ts_esd_off(core);
		goodix_ts_set_irq(core, false);
		goodix_tools_cancel_reads(core);
	} else if (!pm->screen_on && !pm->fw_updating &&
		   !pm->suspend_pending && atomic_read(&core->suspended)) {
		/* Keep the IRQ only for a confirmed gesture entry. */
		if (READ_ONCE(pm->gesture_active))
			goodix_ts_set_irq(core, true);
		else if (blocked)
			replay = true;
	} else if (pm->screen_on && !pm->resume_pending && !pm->fw_updating &&
		   !atomic_read(&core->suspended)) {
		goodix_ts_set_irq(core, true);
		goodix_ts_restore_esd(pm, false);
	}
	mutex_unlock(&goodix_tp_reset_lock);
	/* The suspend notifier takes goodix_tp_reset_lock again. */
	if (replay)
		goodix_replay_sleep(pm, true);
out:
	mutex_unlock(&goodix_pm_lock);
	return ret;
}

int goodix_ts_irq_enable(struct goodix_ts_core *core_data, bool enable)
{
	return goodix_ts_irq_policy(core_data, enable, false);
}
EXPORT_SYMBOL(goodix_ts_irq_enable);

int goodix_ts_tool_irq(struct goodix_ts_core *core, bool enable)
{
	return goodix_ts_irq_policy(core, enable, true);
}
#if IS_MODULE(CONFIG_TOUCHSCREEN_GOODIX_GT738X_TOOLS)
EXPORT_SYMBOL_GPL(goodix_ts_tool_irq);
#endif

/**
 * goodix_esd_notifier_callback - notification callback
 *  under certain condition, we need to turn off/on the esd
 *  protector, we use kernel notify call chain to achieve this.
 *
 *  for example: before firmware update we need to turn off the
 *  esd protector and after firmware update finished, we should
 *  turn on the esd protector.
 */
static int goodix_esd_notifier_callback(struct notifier_block *nb,
		unsigned long action, void *data)
{
	struct goodix_ts_esd *ts_esd = container_of(nb,
			struct goodix_ts_esd, esd_notifier);
	struct goodix_ts_pm *pm = goodix_pm_state(ts_esd->ts_core);

	/* A lid-open reset must finish before suspend or a firmware update. */
	mutex_lock(&goodix_tp_reset_lock);
	WRITE_ONCE(esd_flag, (int)action);

	switch (action) {
	case NOTIFY_FWUPDATE_START:
	case NOTIFY_SUSPEND:
	case NOTIFY_ESD_OFF:
		if (action == NOTIFY_ESD_OFF) {
			if (data == &pm->core)
				pm->tool_esd_disabled = true;
			else
				pm->esd_disabled = true;
		}
		goodix_ts_esd_off(ts_esd->ts_core);
		if (action == NOTIFY_FWUPDATE_START) {
			pm->restore_irq |= !!atomic_read(&pm->core.irq_enabled);
			goodix_ts_set_irq(&pm->core, false);
		}
		break;
	case NOTIFY_FWUPDATE_FAILED:
	case NOTIFY_FWUPDATE_SUCCESS:
	case NOTIFY_RESUME:
	case NOTIFY_ESD_ON:
		if (action == NOTIFY_ESD_ON) {
			if (data == &pm->core)
				pm->tool_esd_disabled = false;
			else
				pm->esd_disabled = false;
		}
		goodix_ts_restore_esd(pm, action == NOTIFY_RESUME);
		break;
	default:
		break;
	}
	mutex_unlock(&goodix_tp_reset_lock);

	return 0;
}

/**
 * goodix_ts_esd_init - initialize esd protection
 */
int goodix_ts_esd_init(struct goodix_ts_core *core)
{
	struct goodix_ts_esd *ts_esd = &core->ts_esd;
	struct goodix_ts_device *dev = core->ts_dev;
	int r;

	if (!dev->hw_ops->check_hw || !dev->hw_ops->init_esd) {
		ts_info("missing key info for esd check");
		return 0;
	}

	INIT_DELAYED_WORK(&ts_esd->esd_work, goodix_ts_esd_work);
	ts_esd->ts_core = core;
	atomic_set(&ts_esd->esd_on, 0);
	ts_esd->esd_notifier.notifier_call = goodix_esd_notifier_callback;
	goodix_ts_register_notifier(&ts_esd->esd_notifier);

	/*init esd*/
	r = dev->hw_ops->init_esd(core->ts_dev);
	if (r < 0)
		ts_err("failed init esd[ignore]");

	goodix_ts_esd_on(core);

	return 0;
}

static void goodix_ts_release_connects(struct goodix_ts_core *core_data)
{
	struct input_dev *input_dev = core_data->input_dev;
	struct input_mt *mt = input_dev->mt;
	int i;

	/* A DRM blank need not reach system suspend. Release both tools. */
	if (core_data->pen_dev) {
		input_report_abs(core_data->pen_dev, ABS_PRESSURE, 0);
		input_report_key(core_data->pen_dev, BTN_TOUCH, 0);
		input_report_key(core_data->pen_dev, BTN_TOOL_PEN, 0);
		input_report_key(core_data->pen_dev, BTN_STYLUS, 0);
		input_report_key(core_data->pen_dev, BTN_STYLUS2, 0);
		input_sync(core_data->pen_dev);
	}
	if (mt) {
		for (i = 0; i < mt->num_slots; i++) {
			input_mt_slot(input_dev, i);
			input_mt_report_slot_state(input_dev,
					MT_TOOL_FINGER,
					false);
		}
		input_mt_sync_frame(input_dev);
	}
	input_report_key(input_dev, BTN_TOUCH, 0);
	input_sync(input_dev);
}

/**
 * goodix_ts_do_suspend - Touchscreen suspend function
 * Called by PM/FB/EARLYSUSPEN module to put the device to  sleep
 */
static int goodix_ts_do_suspend(struct goodix_ts_core *core_data)
{
	struct goodix_ext_module *ext_module, *next;
	struct goodix_ts_device *ts_dev = core_data->ts_dev;
	struct goodix_ts_pm *pm = goodix_pm_state(core_data);
	int r, ret = 0;

	ts_info("goodix Suspend start");
	/*
	 * notify suspend event, inform the esd protector
	 * and charger detector to turn off the work
	 */
	goodix_ts_blocking_notify(NOTIFY_SUSPEND, NULL);

	/* Only gesture mode needs the IRQ while the screen is off. */
	if (pm->restore_irq) {
		pm->restore_irq = false;
		if (!pm->irq_blocked && !pm->tool_irq_blocked)
			goodix_ts_set_irq(core_data, true);
	}

	/* inform external module */
	mutex_lock(&goodix_modules.mutex);
	if (!list_empty(&goodix_modules.head)) {
		list_for_each_entry_safe(ext_module, next,
					 &goodix_modules.head, list) {
			if (!ext_module->funcs->before_suspend)
				continue;

			r = ext_module->funcs->before_suspend(core_data,
							      ext_module);
			if (r == EVT_CANCEL_SUSPEND) {
				if (ext_module->priority == EXTMOD_PRIO_GESTURE)
					WRITE_ONCE(pm->gesture_active, true);
				mutex_unlock(&goodix_modules.mutex);
				ts_info("Canceled by module:%s",
					ext_module->name);
				goto out;
			}
		}
	}
	mutex_unlock(&goodix_modules.mutex);

	WRITE_ONCE(pm->gesture_active, false);
	/* disable irq */
	goodix_ts_set_irq(core_data, false);

	/* let touch ic work in sleep mode */
	if (ts_dev && ts_dev->hw_ops->suspend)
		ret = ts_dev->hw_ops->suspend(ts_dev);
	if (ret) {
		/* Leave IRQ and ESD off until a successful screen-on reset. */
		ts_err("Touch sleep failed: %d", ret);
		atomic_set(&core_data->suspended, 0);
		goto out;
	}
	atomic_set(&core_data->suspended, 1);

#ifdef CONFIG_PINCTRL
	if (core_data->pinctrl) {
		r = pinctrl_select_state(core_data->pinctrl,
				core_data->pin_sta_suspend);
		if (r < 0)
			ts_err("Failed to select active pinstate, r:%d", r);
	}
#endif

	/* inform exteranl modules */
	mutex_lock(&goodix_modules.mutex);
	if (!list_empty(&goodix_modules.head)) {
		list_for_each_entry_safe(ext_module, next,
					 &goodix_modules.head, list) {
			if (!ext_module->funcs->after_suspend)
				continue;

			r = ext_module->funcs->after_suspend(core_data,
							     ext_module);
			if (r == EVT_CANCEL_SUSPEND) {
				mutex_unlock(&goodix_modules.mutex);
				ts_info("Canceled by module:%s",
					ext_module->name);
				goto out;
			}
		}
	}
	mutex_unlock(&goodix_modules.mutex);

out:
	/* Finish any pre-gesture frame before releasing touch state. */
	if (atomic_read(&core_data->irq_enabled))
		synchronize_irq(core_data->irq);
	goodix_ts_release_connects(core_data);
	reset_delay_time = 1;
	return ret;
}

/*
 * GT7386 uses a falling edge. A contact that asserted INT during the
 * masked reset interval need not generate another edge. Let any pending
 * hardware IRQ finish first. Only replay a still asserted line through
 * the normal threaded handler, including its checksum and gesture checks.
 */
static void goodix_recheck_resume_irq(struct goodix_ts_core *core)
{
	const struct goodix_ts_board_data *bd = board_data(core);
	struct goodix_ts_device *dev = core->ts_dev;

	if (!dev->chip_version.valid || memcmp(dev->chip_version.pid, "7386", 4) ||
	    bd->irq_flags != IRQF_TRIGGER_FALLING || !gpio_is_valid(bd->irq_gpio) ||
	    !atomic_read(&core->irq_enabled) || atomic_read(&core->suspended) ||
	    gpio_get_value_cansleep(bd->irq_gpio) != 0)
		return;

	synchronize_irq(core->irq);
	if (gpio_get_value_cansleep(bd->irq_gpio) == 0) {
		ts_debug("INT still asserted after resume");
		irq_wake_thread(core->irq, core);
	}
}

/**
 * goodix_ts_do_resume - Touchscreen resume function
 * Called by PM/FB/EARLYSUSPEN module to wakeup device
 */
static int goodix_ts_do_resume(struct goodix_ts_core *core_data)
{
	struct goodix_ext_module *ext_module, *next;
	struct goodix_ts_device *ts_dev = core_data->ts_dev;
	struct goodix_ts_pm *pm = goodix_pm_state(core_data);
	int r, ret = 0;

	if (!ts_dev || !ts_dev->hw_ops || !ts_dev->hw_ops->resume ||
	    !ts_dev->hw_ops->reset)
		return -ENODEV;

	mutex_lock(&goodix_modules.mutex);
	if (!list_empty(&goodix_modules.head)) {
		list_for_each_entry_safe(ext_module, next,
					 &goodix_modules.head, list) {
			if (!ext_module->funcs->before_resume)
				continue;

			r = ext_module->funcs->before_resume(core_data,
							     ext_module);
			if (r == EVT_CANCEL_RESUME) {
				mutex_unlock(&goodix_modules.mutex);
				ts_info("Canceled by module:%s",
					ext_module->name);
				goto out;
			}
		}
	}
	mutex_unlock(&goodix_modules.mutex);

	WRITE_ONCE(pm->gesture_active, false);
	/* Drain the gesture IRQ outside the mutex taken by its thread. */
	goodix_ts_set_irq(core_data, false);
	goodix_ts_release_connects(core_data);
	goodix_reset_contact_history();

#ifdef CONFIG_PINCTRL
	if (core_data->pinctrl) {
		r = pinctrl_select_state(core_data->pinctrl,
					 core_data->pin_sta_active);
		if (r < 0)
			ts_err("Failed to select active pinstate, r:%d", r);
	}
#endif

	ret = ts_dev->hw_ops->resume(ts_dev);
	/* Retry transfer errors or a lost ESD marker before enabling IRQs. */
	if (ret == -EBUS || ret == -EIO)
		ret = ts_dev->hw_ops->reset(ts_dev);
	if (ret) {
		ts_err("Touch resume failed: %d", ret);
		goto out;
	}
	atomic_set(&core_data->suspended, 0);

	mutex_lock(&goodix_modules.mutex);
	if (!list_empty(&goodix_modules.head)) {
		list_for_each_entry_safe(ext_module, next,
					 &goodix_modules.head, list) {
			if (!ext_module->funcs->after_resume)
				continue;

			r = ext_module->funcs->after_resume(core_data,
							    ext_module);
			if (r == EVT_CANCEL_RESUME) {
				mutex_unlock(&goodix_modules.mutex);
				ts_info("Canceled by module:%s",
					ext_module->name);
				goto out;
			}
		}
	}
	mutex_unlock(&goodix_modules.mutex);

	pm->resume_pending = false;
	pm->resume_confirmed = true;
	pm->restore_irq = false;
	if (!pm->irq_blocked && !pm->tool_irq_blocked) {
		goodix_ts_set_irq(core_data, true);
		goodix_recheck_resume_irq(core_data);
	}

	/*
	 * notify resume event, inform the esd protector
	 * and charger detector to turn on the work
	 */
	goodix_ts_blocking_notify(NOTIFY_RESUME, NULL);
out:
	reset_delay_time = 0;
	return ret;
}

/*
 * Switch between normal sleep and gesture mode without a display wake.
 * The IRQ thread also needs the module mutex, so never drain it there.
 */
static void goodix_replay_sleep(struct goodix_ts_pm *pm, bool enable)
{
	struct goodix_ts_core *core = &pm->core;
	struct goodix_ts_device *dev = core->ts_dev;
	int ret;

	lockdep_assert_held(&goodix_pm_lock);
	if (pm->screen_on || !pm->ready || pm->removing)
		return;

	WRITE_ONCE(pm->suspend_pending, true);
	pm->restore_irq = enable;
	if (pm->fw_updating)
		return;

	goodix_ts_set_irq(core, false);
	if (atomic_read(&core->suspended)) {
#ifdef CONFIG_PINCTRL
		if (core->pinctrl)
			pinctrl_select_state(core->pinctrl,
					     core->pin_sta_active);
#endif
		/* Screen-off gesture changes also require a verified reset. */
		ret = dev->hw_ops->reset(dev);
		if (ret == -EBUS || ret == -EIO)
			ret = dev->hw_ops->reset(dev);
		if (ret) {
			ts_err("Gesture mode reset failed: %d", ret);
			pm->restore_irq = false;
			goto out;
		}
		atomic_set(&core->suspended, 0);
	}
	goodix_ts_do_suspend(core);
out:
	WRITE_ONCE(pm->suspend_pending, false);
}

/*
 * All transitions run under goodix_pm_lock. A dispatched worker may
 * already be waiting on that lock, so cancel without waiting and check
 * the current display request again in the worker.
 */
static int goodix_ts_suspend_locked(struct goodix_ts_core *core)
{
	struct goodix_ts_pm *pm = goodix_pm_state(core);
	int ret = 0;

	lockdep_assert_held(&goodix_pm_lock);
	pm->screen_on = false;
	goodix_tools_cancel_reads(core);
	pm->resume_pending = false;
	cancel_delayed_work(&pm->resume_work);
	if (!pm->removing && !pm->fw_updating) {
		ret = goodix_ts_do_suspend(core);
		WRITE_ONCE(pm->suspend_pending, false);
	}
	return ret;
}

static int goodix_ts_suspend(struct goodix_ts_core *core)
{
	int ret;

	mutex_lock(&goodix_pm_lock);
	ret = goodix_ts_suspend_locked(core);
	mutex_unlock(&goodix_pm_lock);
	return ret;
}

static int goodix_ts_try_resume(struct goodix_ts_pm *pm)
{
	int ret;

	/*
	 * The first UNBLANK can arrive without a preceding POWERDOWN.
	 * Quiesce the initial watchdog before confirming the active state.
	 */
	if (atomic_read(&pm->core.ts_esd.esd_on))
		goodix_ts_blocking_notify(NOTIFY_SUSPEND, NULL);
	ret = goodix_ts_do_resume(&pm->core);
	if (ret && pm->resume_retries)
		schedule_delayed_work(&pm->resume_work, HZ);
	else if (ret)
		ts_err("Touch resume retries exhausted: %d", ret);
	return ret;
}

static void goodix_ts_resume_work(struct work_struct *work)
{
	struct goodix_ts_pm *pm = container_of(to_delayed_work(work),
				struct goodix_ts_pm, resume_work);

	mutex_lock(&goodix_pm_lock);
	if (pm->removing || pm->fw_updating)
		goto out;
	if (!pm->screen_on && pm->suspend_pending) {
		goodix_replay_sleep(pm, pm->restore_irq);
	} else if (pm->screen_on && pm->resume_pending && pm->resume_retries) {
		pm->resume_retries--;
		goodix_ts_try_resume(pm);
	}
out:
	mutex_unlock(&goodix_pm_lock);
}

static int goodix_ts_resume_locked(struct goodix_ts_core *core)
{
	struct goodix_ts_pm *pm = goodix_pm_state(core);
	int ret = 0;

	lockdep_assert_held(&goodix_pm_lock);
	if (!pm->removing && (!pm->screen_on || pm->resume_pending ||
			      !pm->resume_confirmed)) {
		pm->screen_on = true;
		WRITE_ONCE(pm->suspend_pending, false);
		pm->resume_pending = true;
		pm->resume_retries = GOODIX_RESUME_RETRIES;
		cancel_delayed_work(&pm->resume_work);
		if (!pm->fw_updating)
			ret = goodix_ts_try_resume(pm);
	}
	return ret;
}

static int goodix_ts_resume(struct goodix_ts_core *core)
{
	int ret;

	mutex_lock(&goodix_pm_lock);
	ret = goodix_ts_resume_locked(core);
	mutex_unlock(&goodix_pm_lock);
	return ret;
}

static void goodix_ts_fw_event(struct goodix_ts_core *core,
			       unsigned long action, bool reset)
{
	struct goodix_ts_pm *pm = goodix_pm_state(core);

	if (pm->removing)
		return;
	if (action == NOTIFY_FWUPDATE_START) {
		pm->fw_updating = true;
		goodix_tools_cancel_reads(core);
		cancel_delayed_work(&pm->resume_work);
		return;
	}

	if (!pm->fw_updating)
		return;
	pm->fw_updating = false;
	if (!pm->ready)
		return;

	/*
	 * A reset invalidates sleep and gesture mode, even after a failed
	 * update. A skipped update leaves the existing sleep state intact.
	 */
	if (reset) {
		WRITE_ONCE(pm->gesture_active, false);
		atomic_set(&core->suspended, 0);
		if (!pm->screen_on)
			pm->restore_irq = true;
		else if (action == NOTIFY_FWUPDATE_FAILED)
			pm->resume_pending = true;
	}
	if (!pm->screen_on && (pm->suspend_pending ||
			       !atomic_read(&core->suspended))) {
		WRITE_ONCE(pm->suspend_pending, true);
		schedule_delayed_work(&pm->resume_work, 0);
	} else if (pm->screen_on && pm->resume_pending) {
		if (reset)
			pm->resume_retries = GOODIX_RESUME_RETRIES;
		if (pm->resume_retries)
			schedule_delayed_work(&pm->resume_work, HZ);
	} else {
		if (!pm->irq_blocked && !pm->tool_irq_blocked &&
		    (pm->screen_on || READ_ONCE(pm->gesture_active)))
			goodix_ts_set_irq(core, true);
		pm->restore_irq = false;
	}
}

#ifdef CONFIG_FB
/**
 * goodix_ts_fb_notifier_callback - Framebuffer notifier callback
 * Called by kernel during framebuffer blanck/unblank phrase
 */
int goodix_ts_fb_notifier_callback(struct notifier_block *self,
	unsigned long event, void *data)
{
	struct goodix_ts_core *core_data =
		container_of(self, struct goodix_ts_core, fb_notifier);
	struct fb_event *fb_event = data;

	if (fb_event && fb_event->data && core_data) {
		if (event == FB_EARLY_EVENT_BLANK) {
			/* before fb blank */
		} else if (event == FB_EVENT_BLANK) {
			int *blank = fb_event->data;
			if (*blank == FB_BLANK_UNBLANK)
				goodix_ts_resume(core_data);
			else if (*blank == FB_BLANK_POWERDOWN)
				goodix_ts_suspend(core_data);
		}
	}

	return 0;
}
#endif
#ifdef CONFIG_DRM
static int goodix_drm_notifier_callback(struct notifier_block *self,
					unsigned long event, void *data)
{
	const struct msm_drm_notifier *ev = data;
	const int *blank;
	bool on;

	if (!ev || ev->id != MSM_DRM_PRIMARY_DISPLAY || !ev->data)
		return 0;

	blank = ev->data;
	if (event == MSM_DRM_EARLY_EVENT_BLANK &&
	    *blank == MSM_DRM_BLANK_POWERDOWN)
		on = false;
	else if (event == MSM_DRM_EVENT_BLANK &&
		 *blank == MSM_DRM_BLANK_UNBLANK)
		on = true;
	else
		return 0;

	mutex_lock(&goodix_pm_lock);
	goodix_display_on = on;
	if (goodix_ready_pm) {
		if (on)
			goodix_ts_resume_locked(&goodix_ready_pm->core);
		else
			goodix_ts_suspend_locked(&goodix_ready_pm->core);
	}
	mutex_unlock(&goodix_pm_lock);
	return 0;
}

/* Remember the last blank even during configuration or a late rebind. */
static struct notifier_block goodix_display_notifier = {
	.notifier_call = goodix_drm_notifier_callback,
};

void goodix_display_attach(void)
{
	if (msm_drm_register_client(&goodix_display_notifier))
		ts_err("Failed to register display notifier");
}

void goodix_display_detach(void)
{
	msm_drm_unregister_client(&goodix_display_notifier);
}
#endif

#ifdef CONFIG_HAS_EARLYSUSPEND
/**
 * goodix_ts_earlysuspend - Early suspend function
 * Called by kernel during system suspend phrase
 */
static void goodix_ts_earlysuspend(struct early_suspend *h)
{
	struct goodix_ts_core *core_data =
		container_of(h, struct goodix_ts_core,
			 early_suspend);

	goodix_ts_suspend(core_data);
}
/**
 * goodix_ts_lateresume - Late resume function
 * Called by kernel during system wakeup
 */
static void goodix_ts_lateresume(struct early_suspend *h)
{
	struct goodix_ts_core *core_data =
		container_of(h, struct goodix_ts_core,
			 early_suspend);

	goodix_ts_resume(core_data);
}
#endif

#ifdef CONFIG_PM
#if !defined(CONFIG_FB) && !defined(CONFIG_HAS_EARLYSUSPEND)&& !defined(CONFIG_DRM)
/**
 * goodix_ts_pm_suspend - PM suspend function
 * Called by kernel during system suspend phrase
 */
static int goodix_ts_pm_suspend(struct device *dev)
{
	struct goodix_ts_core *core_data =
		dev_get_drvdata(dev);

	return goodix_ts_suspend(core_data);
}
/**
 * goodix_ts_pm_resume - PM resume function
 * Called by kernel during system wakeup
 */
static int goodix_ts_pm_resume(struct device *dev)
{
	struct goodix_ts_core *core_data =
		dev_get_drvdata(dev);

	return goodix_ts_resume(core_data);
}
#endif
#endif

/**
 * goodix_generic_noti_callback - generic notifier callback
 *  for goodix touch notification event.
 */
static int goodix_generic_noti_callback(struct notifier_block *self,
		unsigned long action, void *data)
{
	struct goodix_ts_core *ts_core = container_of(self,
			struct goodix_ts_core, ts_notifier);
	struct goodix_ts_device *ts_dev = ts_device(ts_core);
	const struct goodix_ts_hw_ops *hw_ops = ts_hw_ops(ts_core);
	int r;

	switch (action) {
	case NOTIFY_FWUPDATE_START:
		goodix_ts_fw_event(ts_core, action, false);
		break;
	case NOTIFY_FWUPDATE_SUCCESS:
	case NOTIFY_FWUPDATE_FAILED:
		if (goodix_pm_state(ts_core)->removing)
			break;
		if (!goodix_pm_state(ts_core)->fw_updating &&
		    goodix_pm_state(ts_core)->ready)
			break;
		r = hw_ops->read_version(ts_dev, &ts_dev->chip_version);
		goodix_ts_fw_event(ts_core, action, data == ts_core);
		if (r < 0) {
			ts_info("failed read fw version info");
			break;
		}
		scnprintf(hardinfo, sizeof(hardinfo), "%4phN:hehui",
			  ts_dev->chip_version.vid);
		register_hardware_info("TP_gt738x", hardinfo);
		break;
	default:
		break;
	}

	return 0;
}

static int goodix_ts_configure(struct goodix_ts_core *core_data)
{
	int r;
	struct goodix_ts_device *ts_dev = ts_device(core_data);

	/* send normal-cfg to firmware */
	r = ts_dev->hw_ops->send_config(ts_dev, &(ts_dev->normal_cfg));
	if (r < 0)
		ts_info("failed send normal config[ignore]");
	
	r = ts_dev->hw_ops->read_version(ts_dev, &ts_dev->chip_version);
	if (r < 0)
		ts_info("failed read fw version info");

	/* alloc/config/register input device */
	r = goodix_ts_input_dev_config(core_data);
	if (r < 0) {
		ts_err("failed set input device");
		return r;
	}

	if (ts_dev->board_data.pen_enable) {
		r = goodix_ts_pen_dev_config(core_data);
		if (r < 0) {
			ts_err("failed set pen device");
			goto err_finger;
		}
	}
	/* request irq line */
	goodix_reset_contact_history();
	r = goodix_ts_irq_setup(core_data);
	if (r < 0) {
		ts_info("failed set irq");
		goto exit;
	}
	ts_info("success register irq");

	/* ESD must receive even the first display powerdown. */
	goodix_ts_esd_init(core_data);

#if !defined(CONFIG_DRM) && defined(CONFIG_HAS_EARLYSUSPEND)
	core_data->early_suspend.level = EARLY_SUSPEND_LEVEL_BLANK_SCREEN + 1;
	core_data->early_suspend.resume = goodix_ts_lateresume;
	core_data->early_suspend.suspend = goodix_ts_earlysuspend;
	register_early_suspend(&core_data->early_suspend);
#endif
	goodix_pm_state(core_data)->sysfs_ready =
		!goodix_ts_sysfs_init(core_data);

	return 0;
exit:
	if (ts_dev->board_data.pen_enable) {
		goodix_ts_pen_dev_remove(core_data);
	}
err_finger:
	goodix_ts_input_dev_remove(core_data);
	return r;
}

/*
 * Don't allow late registration of the display or ESD callbacks after
 * remove has already drained them. Registration can invoke callbacks, so
 * this lock is separate from the one used by the display transitions.
 */
int goodix_ts_stage2_init(struct goodix_ts_core *core_data)
{
	int ret = 0;

	mutex_lock(&goodix_init_lock);
	if (!goodix_pm_state(core_data)->removing) {
		ret = goodix_ts_configure(core_data);
		mutex_lock(&goodix_pm_lock);
		if (!ret) {
			goodix_ready_pm = goodix_pm_state(core_data);
			goodix_ready_pm->ready = true;
			if (!goodix_display_on)
				goodix_ts_suspend_locked(core_data);
		}
		mutex_unlock(&goodix_pm_lock);
	}
	mutex_unlock(&goodix_init_lock);
	return ret;
}

/**
 * goodix_ts_probe - called by kernel when a Goodix touch
 *  platform driver is added.
 */
static int goodix_ts_probe(struct platform_device *pdev)
{
	struct goodix_ts_core *core_data = NULL;
	struct goodix_ts_pm *pm;
	struct goodix_ts_device *ts_device;
	int r;

	ts_info("goodix_ts_probe IN");

	ts_device = pdev->dev.platform_data;
	if (!ts_device || !ts_device->hw_ops) {
		ts_err("Invalid touch device");
		r = -ENODEV;
		goto out;
	}

	pm = kzalloc(sizeof(*pm), GFP_KERNEL);
	if (!pm) {
		ts_err("Failed to allocate memory for core data");
		r = -ENOMEM;
		goto out;
	}

	pm->screen_on = true;
	init_completion(&pm->io_idle);
	INIT_DELAYED_WORK(&pm->resume_work, goodix_ts_resume_work);
	core_data = &pm->core;

	/* touch core layer is a platform driver */
	goodix_modules.core_data = core_data;
	core_data->pdev = pdev;
	core_data->ts_dev = ts_device;
	platform_set_drvdata(pdev, core_data);
	mutex_lock(&goodix_tp_reset_lock);
	tp_core = core_data;
	WRITE_ONCE(esd_flag, 0);
	mutex_unlock(&goodix_tp_reset_lock);

	r = goodix_ts_power_init(core_data);
	if (r < 0)
		goto out;

	r = goodix_ts_power_on(core_data);
	if (r < 0)
		goto out;

#ifdef CONFIG_PINCTRL
	/* Pinctrl handle is optional. */
	r = goodix_ts_pinctrl_init(core_data);
	if (!r && core_data->pinctrl) {
		r = pinctrl_select_state(core_data->pinctrl,
					 core_data->pin_sta_active);
		if (r < 0)
			ts_err("Failed to select active pinstate, r:%d", r);
	}
#endif

	/* get GPIO resource */
	r = goodix_ts_gpio_setup(core_data);
	if (r < 0)
		goto out;

	/* confirm it's goodix touch dev or not */
	r = ts_device->hw_ops->dev_confirm(ts_device);
	if (r) {
		ts_err("goodix device confirm failed");
	//	goto out;
	}
	msleep(100);

	/* The configuration thread can send firmware events immediately. */
	core_data->ts_notifier.notifier_call = goodix_generic_noti_callback;
	r = goodix_ts_register_notifier(&core_data->ts_notifier);
	if (r)
		goto out;

#ifdef CONFIG_TOUCHSCREEN_GOODIX_GT738X_UPDATE
	r = goodix_fw_startup(core_data, &goodix_modules);
	if (r) {
		goodix_ts_unregister_notifier(&core_data->ts_notifier);
		goto out;
	}
#endif
	goodix_ts_io_get(core_data, true);
	r = goodix_start_later_init(core_data);
	if (r) {
		goodix_ts_io_put(core_data);
#ifdef CONFIG_TOUCHSCREEN_GOODIX_GT738X_UPDATE
		goodix_remove_all_ext_modules();
		goodix_fw_shutdown(core_data);
#endif
		goodix_ts_unregister_notifier(&core_data->ts_notifier);
		ts_info("Failed start cfg_bin_proc");
		goto out;
	}

	core_data->initialized = 1;
	goodix_modules.core_data = core_data;
	core_module_prob_sate = CORE_MODULE_PROB_SUCCESS;
#ifdef CONFIG_TOUCHSCREEN_GOODIX_GT738X_GESTURE
	goodix_gesture_attach();
#endif
out:
	if (r) {
		if (core_data) {
			mutex_lock(&goodix_tp_reset_lock);
			if (tp_core == core_data)
				tp_core = NULL;
			mutex_unlock(&goodix_tp_reset_lock);
			if (goodix_ts_power_off(core_data))
				ts_err("Cannot release touch supply");
			goodix_modules.core_data = NULL;
			platform_set_drvdata(pdev, NULL);
			kfree(pm);
		}
		core_data = NULL;
		core_module_prob_sate = CORE_MODULE_PROB_FAILED;
	}
	ts_info("goodix_ts_probe OUT, r:%d", r);
	/* wakeup ext module register work */
	complete_all(&goodix_modules.core_comp);
	return r;
}

static int goodix_ts_remove(struct platform_device *pdev)
{
	struct goodix_ts_core *core_data = platform_get_drvdata(pdev);
	struct goodix_ts_pm *pm = goodix_pm_state(core_data);

	mutex_lock(&goodix_init_lock);
	mutex_lock(&goodix_pm_lock);
	pm->removing = true;
	if (goodix_ready_pm == pm)
		goodix_ready_pm = NULL;
	goodix_tools_cancel_reads(core_data);
	pm->resume_pending = false;
	WRITE_ONCE(pm->suspend_pending, false);
	if (!pm->io_users)
		complete(&pm->io_idle);
	mutex_lock(&goodix_tp_reset_lock);
	tp_core = NULL;
	WRITE_ONCE(esd_flag, 0);
	mutex_unlock(&goodix_tp_reset_lock);
	mutex_unlock(&goodix_pm_lock);
	mutex_unlock(&goodix_init_lock);
	/* Completion callbacks can take both locks and use the notifier. */
	wait_for_completion(&pm->io_idle);
#if !defined(CONFIG_DRM) && defined(CONFIG_HAS_EARLYSUSPEND)
	if (core_data->early_suspend.suspend)
		unregister_early_suspend(&core_data->early_suspend);
#endif
	cancel_delayed_work_sync(&pm->resume_work);
	goodix_ts_unregister_notifier(&core_data->ts_notifier);
	if (core_data->ts_esd.ts_core)
		goodix_ts_unregister_notifier(&core_data->ts_esd.esd_notifier);

	core_data->initialized = 0;
	core_module_prob_sate = CORE_MODULE_REMOVED;
	if (core_data->ts_esd.ts_core)
		goodix_ts_esd_off(core_data);
	goodix_ts_set_irq(core_data, false);
	goodix_remove_all_ext_modules();
#ifdef CONFIG_TOUCHSCREEN_GOODIX_GT738X_GESTURE
	goodix_gesture_detach();
#endif
#ifdef CONFIG_TOUCHSCREEN_GOODIX_GT738X_UPDATE
	goodix_fw_shutdown(core_data);
#endif
	if (pm->sysfs_ready)
		goodix_ts_sysfs_exit(core_data);
	goodix_ts_pen_dev_remove(core_data);
	goodix_ts_input_dev_remove(core_data);
	goodix_modules.core_data = NULL;
	goodix_ts_power_off(core_data);
	goodix_debugfs_exit();
	// can't free the memory for tools or gesture module
	//kfree(core_data);
	return 0;
}

#ifdef CONFIG_PM
static const struct dev_pm_ops dev_pm_ops = {
#if !defined(CONFIG_FB) && !defined(CONFIG_HAS_EARLYSUSPEND)
	.suspend = goodix_ts_pm_suspend,
	.resume = goodix_ts_pm_resume,
#endif
};
#endif

static const struct platform_device_id ts_core_ids[] = {
	{.name = GOODIX_CORE_DRIVER_NAME},
	{}
};
MODULE_DEVICE_TABLE(platform, ts_core_ids);

static struct platform_driver goodix_ts_driver = {
	.driver = {
		.name = GOODIX_CORE_DRIVER_NAME,
		.owner = THIS_MODULE,
#ifdef CONFIG_PM
		.pm = &dev_pm_ops,
#endif
	},
	.probe = goodix_ts_probe,
	.remove = goodix_ts_remove,
	.id_table = ts_core_ids,
};

static bool goodix_core_registered;

void goodix_ts_core_init(struct work_struct *work)
{
	/* A replacement I2C device binds to the registered driver directly. */
	if (goodix_core_registered)
		return;
	ts_info("Core layer init");
	if (!goodix_modules.initilized) {
		/* this may init by outer modules register event */
		ts_info("init modules struct");
		goodix_modules.initilized = true;
		INIT_LIST_HEAD(&goodix_modules.head);
		mutex_init(&goodix_modules.mutex);
		init_completion(&goodix_modules.core_comp);
	}

	goodix_debugfs_init();
	if (!platform_driver_register(&goodix_ts_driver))
		goodix_core_registered = true;
}

/* uninit module manually */
int goodix_ts_core_release(struct goodix_ts_core *core_data)
{
	ts_info("goodix core module removed");

	platform_driver_unregister(&goodix_ts_driver);
	goodix_core_registered = false;
	goodix_ts_dev_release();
	return 0;
}
