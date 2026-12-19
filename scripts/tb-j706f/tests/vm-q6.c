// SPDX-License-Identifier: GPL-2.0-only
/* Guest-only Q6 control events. No DSP, firmware, SCM or reserved memory. */
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/remoteproc.h>
#include <linux/soc/qcom/smem_state.h>

#include "qcom_q6v5.h"

static struct qcom_q6v5 q6;
static struct rproc remote;
static unsigned int handovers, stop_requests, stop_clears;
static bool watchdog_ack;
static int fault;

static void noop(struct irq_data *data)
{
}

static int edge(struct irq_data *data, unsigned int type)
{
	return type == IRQ_TYPE_EDGE_RISING ? 0 : -EINVAL;
}

static struct irq_chip vm_chip = {
	.name = "virtual-q6",
	.irq_mask = noop,
	.irq_unmask = noop,
	.irq_set_type = edge,
};

static int vm_map(struct irq_domain *domain, unsigned int irq, irq_hw_number_t hwirq)
{
	irq_set_chip_and_handler(irq, &vm_chip, handle_simple_irq);
	return 0;
}

static const struct irq_domain_ops vm_ops = {
	.map = vm_map,
	.xlate = irq_domain_xlate_twocell,
};

static int send(int irq)
{
	int ret;

	if (irq_get_trigger_type(irq) != IRQ_TYPE_EDGE_RISING)
		return -EINVAL;
	ret = generic_handle_irq_safe(irq);
	if (!ret)
		synchronize_irq(irq);
	return ret;
}

static int stop_update(void *data, u32 mask, u32 val)
{
	if (data != &q6 || mask != BIT(0) || val & ~mask || q6.running)
		return -EINVAL;
	if (val) {
		stop_requests++;
		if (fault == 1)
			return -EIO;
		return send(watchdog_ack ? q6.wdog_irq : q6.stop_irq);
	}
	stop_clears++;
	return fault == 2 ? -EIO : 0;
}

static const struct qcom_smem_state_ops smem_ops = {
	.update_bits = stop_update,
};

static void handover(struct qcom_q6v5 *data)
{
	handovers++;
}

static int events(void)
{
	unsigned int start, n, stale = 0, missed = 0;
	int ret, votes;

	if (q6.stop_bit || q6.qmp || q6.path)
		return -ENODEV;
	remote.state = RPROC_RUNNING;
	for (n = 0; n < 64; n++) {
		bool early = n & 1, late = n & 2, timeout = n & 4;

		watchdog_ack = n & 8;
		start = handovers;
		ret = qcom_q6v5_prepare(&q6);
		if (ret)
			return ret;
		if (!q6.running || q6.handover_issued)
			return -EINVAL;
		if (early && send(q6.handover_irq))
			return -EIO;
		if (!timeout && send(q6.ready_irq))
			return -EIO;
		ret = qcom_q6v5_wait_for_start(&q6, 1);
		if (ret != (timeout ? -ETIMEDOUT : 0))
			return -EPROTO;
		if (late && !early && send(q6.handover_irq))
			return -EIO;
		if (!timeout && qcom_q6v5_request_stop(&q6, NULL))
			return -EREMOTEIO;
		votes = qcom_q6v5_unprepare(&q6);
		if (votes != !(early || late) || handovers != start + !!(early || late))
			return -EIO;
		stale += q6.running;
	}
	if (stop_requests != 32 || stop_clears != 32)
		return -ERANGE;
	for (fault = 1; fault <= 2; fault++) {
		ret = qcom_q6v5_prepare(&q6);
		if (ret)
			return ret;
		ret = qcom_q6v5_request_stop(&q6, NULL);
		missed += ret != -EIO;
		qcom_q6v5_unprepare(&q6);
	}
	pr_info("vm-q6: handovers=%u stale=%u missed=%u\n", handovers, stale, missed);
	return stale || missed ? -EBADMSG : 0;
}

static int __init vm_q6_init(void)
{
	struct device_node *node;
	struct platform_device *pdev;
	struct irq_domain *domain;
	struct qcom_smem_state *state;
	void *group;
	int i, ret = -ENODEV;

	if (!of_machine_is_compatible("linux,dummy-virt") || !is_module_sig_enforced())
		return -ENODEV;
	node = of_find_node_by_path("/virtual-q6");
	if (!node)
		return -ENODEV;
	pdev = of_find_device_by_node(node);
	of_node_put(node);
	if (!pdev)
		return -ENODEV;
	node = of_find_node_by_path("/virtual-q6-irq");
	if (!node)
		goto out;
	domain = irq_domain_create_linear(of_fwnode_handle(node), 6, &vm_ops, NULL);
	of_node_put(node);
	if (!domain)
		goto out;
	node = of_find_node_by_path("/virtual-q6-stop");
	if (!node)
		goto out_irq;
	state = qcom_smem_state_register(node, &smem_ops, &q6);
	of_node_put(node);
	if (IS_ERR(state))
		goto out_irq;
	group = devres_open_group(&pdev->dev, NULL, GFP_KERNEL);
	if (!group)
		goto out_state;
	ret = qcom_q6v5_init(&q6, pdev, &remote, 0, "vm-q6", handover);
	if (!ret) {
		ret = events();
		qcom_q6v5_deinit(&q6);
	}
	devres_release_group(&pdev->dev, group);
out_state:
	qcom_smem_state_unregister(state);
out_irq:
	for (i = 1; i <= 5; i++) {
		unsigned int irq = irq_find_mapping(domain, i);

		if (irq)
			irq_dispose_mapping(irq);
	}
	irq_domain_remove(domain);
out:
	put_device(&pdev->dev);
	if (!ret)
		pr_info("J706F Q6 PASS 64 start and stop sequences, two SMEM failures\n");
	return ret;
}

static void __exit vm_q6_exit(void)
{
}

module_init(vm_q6_init);
module_exit(vm_q6_exit);
MODULE_DESCRIPTION("QEMU-only Q6 control events");
MODULE_LICENSE("GPL");
