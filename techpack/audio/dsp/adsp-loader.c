/*
 * Copyright (c) 2012-2014, 2017-2018, The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/err.h>
#include <linux/delay.h>
#include <linux/platform_device.h>
#include <ipc/apr.h>
#include <linux/of_device.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include <linux/mutex.h>

#include <soc/qcom/subsystem_restart.h>

#define BOOT_CMD 1
#define SSR_RESET_CMD 1
#define IMAGE_UNLOAD_CMD 0

static ssize_t adsp_boot_store(struct kobject *kobj,
	struct kobj_attribute *attr,
	const char *buf, size_t count);

static ssize_t adsp_ssr_store(struct kobject *kobj,
	struct kobj_attribute *attr,
	const char *buf, size_t count);

struct adsp_loader_private {
	void *pil_h;
	struct kobject *boot_adsp_obj;
	struct attribute_group *attr_group;
};

static struct kobj_attribute adsp_boot_attribute =
	__ATTR(boot, 0220, NULL, adsp_boot_store);

static struct kobj_attribute adsp_ssr_attribute =
	__ATTR(ssr, 0220, NULL, adsp_ssr_store);

static struct attribute *attrs[] = {
	&adsp_boot_attribute.attr,
	&adsp_ssr_attribute.attr,
	NULL,
};

static DEFINE_MUTEX(adsp_ldr_lock);
static struct work_struct adsp_ldr_work;
static struct platform_device *adsp_private;
static void adsp_loader_unload(struct platform_device *pdev);

static void adsp_load_fw(struct work_struct *work)
{
	struct platform_device *pdev = adsp_private;
	struct adsp_loader_private *priv = platform_get_drvdata(pdev);
	const char *img_name;
	u32 adsp_state;
	bool modem;
	void *pil;
	int rc;

	rc = of_property_read_u32(pdev->dev.of_node, "qcom,adsp-state",
				  &adsp_state);
	if (rc) {
		dev_err(&pdev->dev, "Missing ADSP state: %d\n", rc);
		return;
	}

	rc = of_property_read_string(pdev->dev.of_node,
				     "qcom,proc-img-to-load", &img_name);
	modem = !rc && !strcmp(img_name, "modem");

	mutex_lock(&adsp_ldr_lock);
	/* A second boot write may precede the APR service-up notification. */
	adsp_state = modem ? apr_get_modem_state() : apr_get_q6_state();
	if (priv->pil_h || adsp_state != APR_SUBSYS_DOWN)
		goto out;

	pil = subsystem_get(modem ? "modem" : "adsp");
	if (IS_ERR_OR_NULL(pil)) {
		dev_err(&pdev->dev, "PIL get failed: %ld\n",
			pil ? PTR_ERR(pil) : -ENODEV);
		goto out;
	}

	priv->pil_h = pil;
	if (modem)
		apr_set_modem_state(APR_SUBSYS_LOADED);
out:
	mutex_unlock(&adsp_ldr_lock);
}

static ssize_t adsp_ssr_store(struct kobject *kobj,
	struct kobj_attribute *attr,
	const char *buf,
	size_t count)
{
	int ssr_command = 0;
	struct subsys_device *adsp_dev = NULL;
	struct platform_device *pdev = adsp_private;
	struct adsp_loader_private *priv = NULL;
	int rc;

	dev_dbg(&pdev->dev, "%s: going to call adsp ssr\n ", __func__);

	if (kstrtoint(buf, 10, &ssr_command) < 0)
		return -EINVAL;

	if (ssr_command != SSR_RESET_CMD)
		return -EINVAL;

	priv = platform_get_drvdata(pdev);
	if (!priv)
		return -EINVAL;

	mutex_lock(&adsp_ldr_lock);
	adsp_dev = priv->pil_h;
	if (!adsp_dev) {
		mutex_unlock(&adsp_ldr_lock);
		return -EINVAL;
	}

	dev_err(&pdev->dev, "requesting for ADSP restart\n");

	/* subsystem_restart_dev has worker queue to handle */
	rc = subsystem_restart_dev(adsp_dev);
	mutex_unlock(&adsp_ldr_lock);
	if (rc) {
		dev_err(&pdev->dev, "subsystem_restart_dev failed\n");
		return rc;
	}

	dev_dbg(&pdev->dev, "ADSP restarted\n");
	return count;
}

static ssize_t adsp_boot_store(struct kobject *kobj,
	struct kobj_attribute *attr,
	const char *buf,
	size_t count)
{
	int boot = 0;

	if (kstrtoint(buf, 10, &boot))
		return -EINVAL;

	if (boot == BOOT_CMD)
		schedule_work(&adsp_ldr_work);
	else if (boot == IMAGE_UNLOAD_CMD)
		adsp_loader_unload(adsp_private);
	else
		return -EINVAL;
	return count;
}

static void adsp_loader_unload(struct platform_device *pdev)
{
	struct adsp_loader_private *priv = NULL;

	priv = platform_get_drvdata(pdev);

	if (!priv)
		return;

	cancel_work_sync(&adsp_ldr_work);
	mutex_lock(&adsp_ldr_lock);
	if (priv->pil_h) {
		dev_dbg(&pdev->dev, "%s: calling subsystem put\n", __func__);
		subsystem_put(priv->pil_h);
		priv->pil_h = NULL;
	}
	mutex_unlock(&adsp_ldr_lock);
}

static int adsp_loader_init_sysfs(struct platform_device *pdev)
{
	int ret = -EINVAL;
	struct adsp_loader_private *priv = NULL;

	priv = devm_kzalloc(&pdev->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv) {
		ret = -ENOMEM;
		return ret;
	}

	platform_set_drvdata(pdev, priv);

	priv->pil_h = NULL;
	priv->boot_adsp_obj = NULL;
	priv->attr_group = devm_kzalloc(&pdev->dev,
				sizeof(*(priv->attr_group)),
				GFP_KERNEL);
	if (!priv->attr_group) {
		ret = -ENOMEM;
		goto error_return;
	}

	priv->attr_group->attrs = attrs;

	priv->boot_adsp_obj = kobject_create_and_add("boot_adsp", kernel_kobj);
	if (!priv->boot_adsp_obj) {
		dev_err(&pdev->dev, "%s: sysfs create and add failed\n",
						__func__);
		ret = -ENOMEM;
		goto error_return;
	}

	/* The stock early-boot write can arrive as soon as boot is visible. */
	adsp_private = pdev;
	INIT_WORK(&adsp_ldr_work, adsp_load_fw);
	ret = sysfs_create_group(priv->boot_adsp_obj, priv->attr_group);
	if (ret) {
		dev_err(&pdev->dev, "%s: sysfs create group failed %d\n",
							__func__, ret);
		adsp_loader_unload(pdev);
		adsp_private = NULL;
		goto error_return;
	}

	return 0;

error_return:

	if (priv->boot_adsp_obj) {
		kobject_put(priv->boot_adsp_obj);
		priv->boot_adsp_obj = NULL;
	}

	return ret;
}

static int adsp_loader_remove(struct platform_device *pdev)
{
	struct adsp_loader_private *priv = NULL;

	priv = platform_get_drvdata(pdev);

	if (!priv)
		return 0;

	sysfs_remove_group(priv->boot_adsp_obj, priv->attr_group);
	adsp_loader_unload(pdev);
	adsp_private = NULL;
	kobject_put(priv->boot_adsp_obj);

	return 0;
}

static int adsp_loader_probe(struct platform_device *pdev)
{
	int ret = adsp_loader_init_sysfs(pdev);

	if (ret != 0) {
		dev_err(&pdev->dev, "%s: Error in initing sysfs\n", __func__);
		return ret;
	}

	return 0;
}

static const struct of_device_id adsp_loader_dt_match[] = {
	{ .compatible = "qcom,adsp-loader" },
	{ }
};
MODULE_DEVICE_TABLE(of, adsp_loader_dt_match);

static struct platform_driver adsp_loader_driver = {
	.driver = {
		.name = "adsp-loader",
		.owner = THIS_MODULE,
		.of_match_table = adsp_loader_dt_match,
	},
	.probe = adsp_loader_probe,
	.remove = adsp_loader_remove,
};

static int __init adsp_loader_init(void)
{
	return platform_driver_register(&adsp_loader_driver);
}
module_init(adsp_loader_init);

static void __exit adsp_loader_exit(void)
{
	platform_driver_unregister(&adsp_loader_driver);
}
module_exit(adsp_loader_exit);

MODULE_DESCRIPTION("ADSP Loader module");
MODULE_LICENSE("GPL v2");
