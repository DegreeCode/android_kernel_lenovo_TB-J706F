// SPDX-License-Identifier: GPL-2.0-only
/* Parse firmware in disposable QEMU RAM. No hardware setup, SCM calls or execution. */
#include <crypto/sha2.h>
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/sizes.h>
#include <linux/soc/qcom/mdt_loader.h>
#include <linux/vmalloc.h>

struct fixture {
	const char *name;
	size_t len;
	u8 digest[SHA256_DIGEST_SIZE];
	size_t span;
	phys_addr_t link_base;
	u8 loaded[SHA256_DIGEST_SIZE];
};

static const struct fixture cases[] = {
#include "firmware-tests.h"
};

static int verify_split(struct device *dev, const struct fixture *data,
			const struct firmware *fw)
{
	u8 hash[SHA256_DIGEST_SIZE];
	size_t length = 0;
	phys_addr_t base;
	ssize_t span;
	void *mapped, *metadata;
	int ret;

	span = qcom_mdt_get_size(fw);
	if (span <= 0 || span > SZ_128M || span != data->span)
		return -EFBIG;
	metadata = qcom_mdt_read_metadata(fw, &length, data->name, dev);
	if (IS_ERR(metadata))
		return PTR_ERR(metadata);
	ret = length == fw->size && !memcmp(fw->data, metadata, length) ? 0 : -EINVAL;
	kfree(metadata);
	if (ret)
		return ret;

	mapped = vzalloc(span);
	if (!mapped)
		return -ENOMEM;
	/* Physical addresses are unused for these relocatable test fixtures. */
	ret = qcom_mdt_load_no_init(dev, fw, data->name, mapped, SZ_4K, span, &base);
	if (!ret) {
		sha256(mapped, span, hash);
		if (base != data->link_base || memcmp(hash, data->loaded, sizeof(hash)))
			ret = -EBADMSG;
	}
	vfree(mapped);
	return ret;
}

static int __init vm_firmware_init(void)
{
	const struct firmware *fw;
	u8 hash[SHA256_DIGEST_SIZE];
	struct device *dev;
	unsigned int i, split = 0;
	int ret = 0;

	if (!of_device_is_compatible(of_root, "linux,dummy-virt") || !is_module_sig_enforced())
		return -ENODEV;
	dev = root_device_register("j706f-firmware-fixture");
	if (IS_ERR(dev))
		return PTR_ERR(dev);
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		const struct fixture *data = &cases[i];

		ret = request_firmware_direct(&fw, data->name, dev);
		if (ret)
			break;
		sha256(fw->data, fw->size, hash);
		if (fw->size != data->len || memcmp(hash, data->digest, sizeof(hash)))
			ret = -EBADMSG;
		if (!ret && data->span) {
			ret = verify_split(dev, data, fw);
			split++;
		}
		release_firmware(fw);
		if (ret)
			break;
	}
	if (!ret && (i != 84 || split != 5))
		ret = -ENODATA;
	root_device_unregister(dev);
	if (ret)
		pr_err("J706F firmware fixture %u failed (%d)\n", i, ret);
	else
		pr_info("J706F FIRMWARE PASS %u files, %u split images in virtual RAM\n", i, split);
	return ret;
}

static void __exit vm_firmware_exit(void)
{
}

module_init(vm_firmware_init);
module_exit(vm_firmware_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("TB-J706F virtual firmware loader selftest");
