// SPDX-License-Identifier: GPL-2.0-only
/*
 * The TB-J706F ROW SoundWire driver enables its dedicated TX wake IRQ on
 * runtime suspend and disables it on resume. Its initial request omits
 * IRQ_NOAUTOEN, so the first suspend tries to enable a live interrupt.
 */
#include <linux/init.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/of.h>
#include <linux/of_irq.h>

static int __init pearl_swr_init(void)
{
	struct device_node *np;
	struct irq_data *data;
	u32 id, wake;
	int irq;

	if (!of_machine_is_compatible("qcom,sdmmagpiep-idp") &&
	    !of_machine_is_compatible("qcom,sdmmagpie-idp"))
		return 0;

	np = of_find_compatible_node(NULL, NULL, "lenovo,hardware_info");
	if (!np)
		return 0;
	of_node_put(np);

	/* Leave the normal SoundWire interrupt and other masters alone. */
	for_each_compatible_node(np, NULL, "qcom,swr-mstr") {
		if (!of_device_is_available(np) ||
		    of_property_read_u32(np, "qcom,swr_master_id", &id) ||
		    id != 3)
			continue;
		if (of_property_read_u32(np, "qcom,swr-wakeup-required",
					 &wake) || !wake)
			continue;

		irq = of_irq_get_byname(np, "swr_wake_irq");
		of_node_put(np);
		if (irq <= 0)
			return irq ?: -ENXIO;

		data = irq_get_irq_data(irq);
		if (!data || irq_has_action(irq) || !irqd_irq_disabled(data))
			return -EBUSY;

		irq_set_status_flags(irq, IRQ_NOAUTOEN);
		pr_info("pearl: runtime PM controls SWR wake IRQ %d\n", irq);
		break;
	}

	return 0;
}
/* The stock SoundWire module is loaded by Android after the initcalls. */
late_initcall_sync(pearl_swr_init);
