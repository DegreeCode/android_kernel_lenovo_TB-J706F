// SPDX-License-Identifier: GPL-2.0-only
/* Log only fixed provider labels, never arbitrary properties from the board. */
#include <linux/bitops.h>
#include <linux/device/driver.h>
#include <linux/gpio/driver.h>
#include <linux/init.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/printk.h>

#include "j706f-diag.h"

static const struct {
	const char *compatible;
	const char *label;
} providers[] = {
	{ "qcom,cmd-db", "CMDDB" },
	{ "qcom,sm7150-pdc", "PDC" },
	{ "qcom,rpmh-rsc", "RSC" },
	{ "qcom,sm7150-rpmh-clk", "RPMHCLK" },
	{ "qcom,sm7150-rpmhpd", "RPMHPD" },
	{ "qcom,sm7150-gcc", "GCC" },
	{ "qcom,pm6150-rpmh-regulators", "REG-A" },
	{ "qcom,pm6150l-rpmh-regulators", "REG-C" },
	{ "qcom,spmi-pmic-arb", "SPMI" },
#ifdef CONFIG_TB_J706F_PINS_RAM
	{ "qcom,pm6150l-gpio", "PMIC-GPIO" },
	{ "qcom,sm7150-tlmm", "TLMM" },
#endif
#ifdef CONFIG_TB_J706F_ICC_RAM
	{ "qcom,bcm-voter", "BCM" },
	{ "qcom,sm7150-mc-virt", "MC" },
	{ "qcom,sm7150-config-noc", "CONFIG" },
	{ "qcom,sm7150-system-noc", "SYSTEM" },
	{ "qcom,sm7150-camnoc-virt", "CAMNOC" },
	{ "qcom,sm7150-aggre1-noc", "AGGRE-A" },
	{ "qcom,sm7150-aggre2-noc", "AGGRE-B" },
	{ "qcom,sm7150-mmss-noc", "MMSS" },
	{ "qcom,sm7150-compute-noc", "COMPUTE" },
	{ "qcom,sm7150-dc-noc", "DC" },
	{ "qcom,sm7150-gem-noc", "GEM" },
#endif
#ifdef CONFIG_TB_J706F_MDP_RAM
	{ "lenovo,tb-j706f-mdss-handoff", "MDSS" },
#endif
#ifdef CONFIG_TB_J706F_HANDOFF_RAM
	{ "lenovo,tb-j706f-smmu-handoff", "SMMU" },
#elif defined(CONFIG_TB_J706F_SMMU_RAM)
	{ "lenovo,tb-j706f-smmu-monitor", "SMMU" },
#endif
};

#ifdef CONFIG_TB_J706F_PINS_RAM
int j706f_check_reserved(const struct gpio_chip *chip, const char *name,
			 unsigned int expected)
{
	unsigned int i;

	if (chip->ngpio != expected)
		return -EINVAL;
	for (i = 0; i < expected; i++)
		if (gpiochip_line_is_valid(chip, i))
			return -EINVAL;
	pr_info(DIAG_TAG "%s RESERVED lines=%u\n", name, expected);
	return 0;
}
#endif

static unsigned long ready;
static bool watching;

static int power_event(struct notifier_block *nb, unsigned long action, void *data)
{
	struct device *dev = data;
	const char *state;
	unsigned int i;

	switch (action) {
	case BUS_NOTIFY_BIND_DRIVER:
		state = "BEGIN";
		break;
	case BUS_NOTIFY_BOUND_DRIVER:
		state = "BOUND";
		break;
	case BUS_NOTIFY_DRIVER_NOT_BOUND:
		state = "RETRY-OR-ERROR";
		break;
	case BUS_NOTIFY_UNBOUND_DRIVER:
		state = "UNBOUND";
		break;
	default:
		return NOTIFY_DONE;
	}

	for (i = 0; i < ARRAY_SIZE(providers); i++) {
		if (!of_device_is_compatible(dev->of_node, providers[i].compatible))
			continue;
		if (action == BUS_NOTIFY_BOUND_DRIVER)
			set_bit(i, &ready);
		else
			clear_bit(i, &ready);
		pr_info(DIAG_TAG "PROBE %s %s\n", providers[i].label, state);
		break;
	}
	return NOTIFY_DONE;
}

static struct notifier_block power_notifier = {
	.notifier_call = power_event,
};

/* The platform bus already exists here, before the command DB core initcall. */
static int __init power_watch_begin(void)
{
	int ret;

	ret = bus_register_notifier(&platform_bus_type, &power_notifier);
	if (ret) {
		pr_err(DIAG_TAG "WATCH-ERROR %d\n", ret);
		return ret;
	}
	watching = true;
	pr_info(DIAG_TAG "WATCH-BEGIN\n");
	return 0;
}
pure_initcall(power_watch_begin);

static int __init power_watch_report(void)
{
	unsigned int i, count = 0;

	if (!watching)
		return 0;
	wait_for_device_probe();
	if (of_machine_is_compatible("linux,dummy-virt")) {
		pr_info(DIAG_TAG "VIRTUAL providers=%lu\n", hweight_long(ready));
#ifdef CONFIG_TB_J706F_TOUCH_INHERIT_RAM
		j706f_inherit_test(true, !ready);
#elif defined(CONFIG_TB_J706F_TOUCH_VOTES_RAM)
		j706f_votes_test(true, !ready);
#elif defined(CONFIG_TB_J706F_TOUCH_RPMH_RAM)
		j706f_rpmh_test(true, !ready);
#elif defined(CONFIG_TB_J706F_TOUCH_BOB_RAM)
		j706f_touch_bob_observe(true, !ready);
#elif defined(CONFIG_TB_J706F_TOUCH_AO_RAM)
		j706f_touch_ao_observe(true, !ready);
#elif defined(CONFIG_TB_J706F_TOUCH_SYNC_RAM)
		j706f_touch_sync_observe(true, !ready);
#elif defined(CONFIG_TB_J706F_TOUCH_OWNER_RAM)
		j706f_touch_owner_observe(true, !ready);
#elif defined(CONFIG_TB_J706F_TOUCH_BIAS_RAM)
		j706f_touch_bias_observe(true, !ready);
#elif defined(CONFIG_TB_J706F_TOUCH_POWER_RAM)
		j706f_touch_power_observe(true, !ready);
#elif defined(CONFIG_TB_J706F_TOUCH_RAM)
		j706f_touch_observe(true, !ready);
#endif
		return 0;
	}

	for (i = 0; i < ARRAY_SIZE(providers); i++) {
		if (test_bit(i, &ready))
			count++;
		else
			pr_err(DIAG_TAG "MISSING %s\n", providers[i].label);
	}
	pr_info(DIAG_TAG "PROVIDERS bound=%u expected=%zu\n", count, ARRAY_SIZE(providers));
#ifdef CONFIG_TB_J706F_TOUCH_INHERIT_RAM
	j706f_inherit_test(false, count == ARRAY_SIZE(providers));
#elif defined(CONFIG_TB_J706F_TOUCH_VOTES_RAM)
	j706f_votes_test(false, count == ARRAY_SIZE(providers));
#elif defined(CONFIG_TB_J706F_TOUCH_RPMH_RAM)
	j706f_rpmh_test(false, count == ARRAY_SIZE(providers));
#elif defined(CONFIG_TB_J706F_TOUCH_BOB_RAM)
	j706f_touch_bob_observe(false, count == ARRAY_SIZE(providers));
#elif defined(CONFIG_TB_J706F_TOUCH_AO_RAM)
	j706f_touch_ao_observe(false, count == ARRAY_SIZE(providers));
#elif defined(CONFIG_TB_J706F_TOUCH_SYNC_RAM)
	j706f_touch_sync_observe(false, count == ARRAY_SIZE(providers));
#elif defined(CONFIG_TB_J706F_TOUCH_OWNER_RAM)
	j706f_touch_owner_observe(false, count == ARRAY_SIZE(providers));
#elif defined(CONFIG_TB_J706F_TOUCH_BIAS_RAM)
	j706f_touch_bias_observe(false, count == ARRAY_SIZE(providers));
#elif defined(CONFIG_TB_J706F_TOUCH_POWER_RAM)
	j706f_touch_power_observe(false, count == ARRAY_SIZE(providers));
#elif defined(CONFIG_TB_J706F_TOUCH_RAM)
	j706f_touch_observe(false, count == ARRAY_SIZE(providers));
#endif
	return 0;
}
late_initcall_sync(power_watch_report);
