/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef J706F_VOTE_POLICY_H
#define J706F_VOTE_POLICY_H

/* BOB, L7C and L11C each need voltage, enable and mode. A zero word
 * may be a valid request. Only the corresponding presence bit says so.
 */
#define VOTE_FIELDS	0x1ffU
#define VOTE_RAILS	7U

enum vote_denial {
	NO_READBACK = 1,
	NO_BASELINE = 2,
	NO_SUPPLY = 4,
	NO_OWNERSHIP = 8,
	NO_RECOVERY = 16,
};

struct vote_evidence {
	/* Per-APPS voter observations, never Linux defaults or slot residue. */
	u32 readable, known, repeated;
	u32 original[9], confirm[9];
	u32 owners, restore;
	bool same_boot, parent_known, parent_ready, verified_rollback;
};

/* A zero mask only means these prerequisites passed. No sending API
 * exists here. The RAM transport independently excludes all three rails.
 */
static inline u32 j706f_vote_denials(const struct vote_evidence *v)
{
	u32 denied = 0;
	unsigned int i;

	if (v->readable != VOTE_FIELDS)
		denied |= NO_READBACK;
	if (!v->same_boot || v->known != VOTE_FIELDS || v->repeated != VOTE_FIELDS)
		denied |= NO_BASELINE;
	for (i = 0; i < 9; i++) {
		u32 word = v->original[i];

		if (word != v->confirm[i] ||
		    (i % 3 == 0 && word > 65535) ||
		    (i % 3 == 1 && word > 1) ||
		    (i % 3 == 2 && word > 7))
			denied |= NO_BASELINE;
	}
	if (!v->parent_known || !v->parent_ready)
		denied |= NO_SUPPLY;
	if (v->owners != VOTE_RAILS)
		denied |= NO_OWNERSHIP;
	if (v->restore != VOTE_FIELDS || !v->verified_rollback)
		denied |= NO_RECOVERY;
	return denied;
}

#endif /* J706F_VOTE_POLICY_H */
