/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_INHERIT_POLICY_H
#define J706F_INHERIT_POLICY_H

#include "j706f-vote-policy.h"

/*
 * Retain the exact APPS words as one unit. No live register or regulator
 * cache is updated. In particular, never seed L11C from the board default
 * when a wireless client could already require 3312 mV.
 */
struct j706f_inherited {
	u32 known, adopted, deferred, changed;
	u32 words[9];
};

static inline struct j706f_inherited j706f_inherit_plan(const struct vote_evidence *v)
{
	struct j706f_inherited s = { .deferred = VOTE_RAILS };
	const u32 *p = v->original;
	unsigned int i;

	if (j706f_vote_denials(v))
		return s;
	/*
	 * Restrict the model to the ROW driver voltage and mode choices.
	 * A direct child vote without a direct parent vote can be valid
	 * in firmware. The isolated model cannot account for that case.
	 */
	if (p[0] != 3296 || (p[2] != 2 && p[2] != 6) || p[3] != 3000 ||
	    (p[5] != 4 && p[5] != 7) || (p[6] != 2950 && p[6] != 3312) ||
	    (p[8] != 4 && p[8] != 7) || ((p[4] || p[7]) && !p[1]))
		return s;

	for (i = 0; i < 9; i++)
		s.words[i] = p[i];
	s.known = VOTE_FIELDS;
	s.adopted = VOTE_RAILS;
	s.deferred = 0;
	return s;
}

/* A change of authority, even with identical values, cancels adoption. */
static inline int j706f_inherit_finish(struct j706f_inherited *s,
				      const struct vote_evidence *again)
{
	struct j706f_inherited next = j706f_inherit_plan(again);

	if (memcmp(s, &next, sizeof(next))) {
		*s = (struct j706f_inherited){ .deferred = VOTE_RAILS };
		return -ESTALE;
	}
	return 0;
}

#endif /* J706F_INHERIT_POLICY_H */
