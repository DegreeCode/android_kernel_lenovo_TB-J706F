/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_INHERIT_PROBE_H
#define J706F_INHERIT_PROBE_H

#include <soc/qcom/j706f-probe.h>

/*
 * The isolated PM6150L driver registers BOB before its two children.
 * Record what registration actually cached, before the simulated clients
 * start. Never seed the cache or change a regulator constraint here.
 */
static struct j706f_probe_status boot_rails;
static bool boot_conflict;

static void j706f_early_request(void)
{
	if (READ_ONCE(boot_rails.registered) != 7)
		WRITE_ONCE(boot_rails.early, 1);
}

static void j706f_registered(const struct rpmh_vreg *v, const char *name)
{
	static const struct {
		const char *resource;
		int selector;
	} expected[] = {
		{ "bobc1", 0 }, { "ldoc7", 187 }, { "ldoc11", 0 },
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(expected); i++) {
		if (strcmp(name, expected[i].resource))
			continue;
		if (boot_rails.registered != BIT(i) - 1 || !v->addr ||
		    v->addr != cmd_db_read_addr(name) || v->enabled != -EINVAL ||
		    v->mode != REGULATOR_MODE_INVALID || v->bypassed) {
			boot_conflict = true;
			return;
		}
		if (v->voltage_selector == expected[i].selector)
			boot_rails.cached |= BIT(i);
		WRITE_ONCE(boot_rails.registered, boot_rails.registered | BIT(i));
		return;
	}
}

/* Called only after the provider and all of its children have bound. */
int j706f_inherit_probe(struct j706f_probe_status *s)
{
	if (!s)
		return -EINVAL;
	*s = boot_rails;
	if (boot_conflict || s->early || s->registered != 7 || s->cached != 7)
		return -ESTALE;
	return 0;
}

#endif /* J706F_INHERIT_PROBE_H */
