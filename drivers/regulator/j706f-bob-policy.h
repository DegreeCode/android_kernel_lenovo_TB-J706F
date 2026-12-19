/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_BOB_POLICY_H
#define J706F_BOB_POLICY_H

/*
 * Capture the first qcom,send-defaults request for ROW bobc1. The 4.14
 * PMIC5 binding numbers differ from the 6.18 binding and from the raw VRM
 * modes. AUTO is a valid initial mode even though the supported load modes
 * are PASS, LPM and HPM. Neither node specifies qcom,init-enable.
 *
 * Use the original millivolt request. The 6.18 selector grid cannot encode
 * 3296 mV. This helper has no regulator handle or transport.
 */
static int j706f_bob_capture_defaults(u32 base,
				      int (*capture)(void *ctx, int state,
						     const struct tcs_cmd *cmd,
						     unsigned int n, bool sync),
				      void *ctx)
{
	enum { ROW_ACTIVE = 1, ROW_SLEEP = 2, ROW_PASS = 0, ROW_AUTO = 3 };
	static const u32 mode[] = { [ROW_PASS] = 2, [ROW_AUTO] = 6 };
	static const struct {
		u32 sets, uv, initial;
	} requests[] = {
		{ ROW_ACTIVE | ROW_SLEEP, 3296000, ROW_PASS },
		{ ROW_ACTIVE, 3296000, ROW_AUTO },
	};
	struct tcs_cmd votes[2][2] = {};
	unsigned int i, j;
	int ret;

	if (!capture || (base & 15) || (base >> 16) != CMD_DB_HW_VRM)
		return -EINVAL;
	/* The stock voter takes each register's maximum independently. */
	for (i = 0; i < ARRAY_SIZE(votes); i++) {
		struct tcs_cmd *set = votes[i];

		set[0].addr = base;
		set[1].addr = base + 8;
		for (j = 0; j < ARRAY_SIZE(requests); j++) {
			if (!(requests[j].sets & (i ? ROW_SLEEP : ROW_ACTIVE)))
				continue;
			set[0].data = max(set[0].data, requests[j].uv / 1000U);
			set[1].data = max(set[1].data, mode[requests[j].initial]);
		}
	}

	/* Different sleep defaults require a full wake set as well. */
	if (votes[1][0].data != votes[0][0].data || votes[1][1].data != votes[0][1].data) {
		ret = capture(ctx, RPMH_SLEEP_STATE, votes[1], 2, false);
		if (ret)
			return ret;
		ret = capture(ctx, RPMH_WAKE_ONLY_STATE, votes[0], 2, false);
		if (ret)
			return ret;
	}
	return capture(ctx, RPMH_ACTIVE_ONLY_STATE, votes[0], 2, true);
}

#endif /* J706F_BOB_POLICY_H */
