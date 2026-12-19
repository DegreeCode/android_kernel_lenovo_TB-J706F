// SPDX-License-Identifier: GPL-2.0-only
/* Only the QEMU virt board contains these synthetic devices. */
#include <linux/iommu.h>
#include <linux/module.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/of_iommu.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>

static int verify_fields(struct device *dev)
{
	static const struct {
		const char *name;
		u32 value;
	} fields[] = {
		{ "video-sku", 1 }, { "sku-zero", 0 },
		{ "bin-zero", 0 }, { "bin-128", 128 }, { "speed_bin", 146 },
		{ "bin-167", 167 }, { "bin-172", 172 }, { "unknown", 255 },
	};
	u32 value;
	int ret, i;

	for (i = 0; i < ARRAY_SIZE(fields); i++) {
		ret = nvmem_cell_read_variable_le_u32(dev, fields[i].name, &value);
		if (ret || value != fields[i].value) {
			pr_err("Virtual field %d could not be decoded (%d)\n", i, ret);
			return ret ?: -EBADMSG;
		}
	}
	ret = nvmem_cell_read_variable_le_u32(dev, "absent", &value);
	return ret < 0 ? 0 : -EINVAL;
}

static int verify_aperture(struct device *dev)
{
	struct iommu_resv_region *r;
	LIST_HEAD(regions);
	unsigned int low = 0, high = 0, other = 0;

	of_iommu_get_resv_regions(dev, &regions);
	list_for_each_entry(r, &regions, list) {
		if (r->type != IOMMU_RESV_RESERVED)
			other++;
		else if (r->start == 0 && r->length == 0x25800000)
			low++;
		else if (r->start == 0xe0000000 && r->length == 0x20000000)
			high++;
		else
			other++;
	}
	iommu_put_resv_regions(dev, &regions);
	if (low != 1 || high != 1 || other)
		return -EINVAL;
	return 0;
}

static int __init run(void)
{
	struct platform_device *pdev;
	struct device_node *node;
	int ret;

	if (!of_machine_is_compatible("linux,dummy-virt") || !is_module_sig_enforced())
		return -ENODEV;
	node = of_find_node_by_path("/virtual-chip");
	if (!node)
		return -ENODEV;
	pdev = of_find_device_by_node(node);
	of_node_put(node);
	if (!pdev)
		return -ENODEV;
	ret = verify_fields(&pdev->dev);
	if (!ret) {
		pr_info("J706F FIELDS PASS two video variants and six GPU fields\n");
		ret = verify_aperture(&pdev->dev);
	}
	put_device(&pdev->dev);
	if (!ret)
		pr_info("J706F NVMEM PASS read-only synthetic configuration and 2 IOVA exclusions\n");
	return ret;
}

static void __exit done(void)
{
}

module_init(run);
module_exit(done);
MODULE_DESCRIPTION("QEMU-only read-only configuration field tests");
MODULE_LICENSE("GPL");
