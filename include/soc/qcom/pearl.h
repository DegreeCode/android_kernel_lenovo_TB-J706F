/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_QCOM_PEARL_H
#define __SOC_QCOM_PEARL_H

#include <linux/of.h>

/* The bootloader may retain the base compatible when applying the IDP DTBO. */
static inline bool of_machine_is_pearl(void)
{
	struct device_node *np;
	bool found;

	if (!of_machine_is_compatible("qcom,sdmmagpie") &&
	    !of_machine_is_compatible("qcom,sdmmagpiep"))
		return false;

	np = of_find_compatible_node(NULL, NULL, "lenovo,hardware_info");
	found = np && of_device_is_available(np);
	of_node_put(np);
	return found;
}

#endif
