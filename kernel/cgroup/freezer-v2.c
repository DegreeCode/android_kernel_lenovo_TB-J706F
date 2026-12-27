// SPDX-License-Identifier: GPL-2.0
#include <linux/cgroup.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/sched/signal.h>

#include "cgroup-internal.h"

/*
 * A domain can have both tasks and descendants. Both must be frozen
 * before the transition can be reported to userspace. Propagate the
 * number of changed cgroups, not just the immediate child's state.
 */
void cgroup_update_frozen(struct cgroup *cgrp)
{
	int delta = 0;

	lockdep_assert_held(&css_set_lock);
	do {
		struct cgroup_freezer_state *fr = &cgrp->freezer;
		bool frozen;

		fr->nr_frozen_descendants += delta;
		frozen = test_bit(CGRP_FREEZE, &cgrp->flags) &&
			 fr->nr_frozen_descendants == cgrp->nr_descendants &&
			 fr->nr_frozen_tasks == fr->nr_tasks;
		if (frozen == !!test_bit(CGRP_FROZEN, &cgrp->flags))
			continue;

		if (frozen)
			set_bit(CGRP_FROZEN, &cgrp->flags);
		else
			clear_bit(CGRP_FROZEN, &cgrp->flags);
		cgroup_file_notify(&cgrp->events_file);
		delta += frozen ? 1 : -1;
	} while (delta && (cgrp = cgroup_parent(cgrp)));
}

/*
 * Increment cgroup's nr_frozen_tasks.
 */
static void cgroup_inc_frozen_cnt(struct cgroup *cgrp)
{
	cgrp->freezer.nr_frozen_tasks++;
}

/*
 * Decrement cgroup's nr_frozen_tasks.
 */
static void cgroup_dec_frozen_cnt(struct cgroup *cgrp)
{
	cgrp->freezer.nr_frozen_tasks--;
	WARN_ON_ONCE(cgrp->freezer.nr_frozen_tasks < 0);
}

/*
 * Enter frozen/stopped state, if not yet there. Update cgroup's counters,
 * and revisit the state of the cgroup, if necessary.
 */
void cgroup_enter_frozen(void)
{
	struct cgroup *cgrp;

	if ((current->flags & PF_KTHREAD) || current->frozen)
		return;

	spin_lock_irq(&css_set_lock);
	current->frozen = true;
	cgrp = task_dfl_cgroup(current);
	cgroup_inc_frozen_cnt(cgrp);
	cgroup_update_frozen(cgrp);
	spin_unlock_irq(&css_set_lock);
}

/*
 * Conditionally leave frozen/stopped state. Update cgroup's counters,
 * and revisit the state of the cgroup, if necessary.
 *
 * If always_leave is not set, and the cgroup is freezing,
 * we're racing with the cgroup freezing. In this case, we don't
 * drop the frozen counter to avoid a transient switch to
 * the unfrozen state.
 */
void cgroup_leave_frozen(bool always_leave)
{
	struct cgroup *cgrp;

	if (current->flags & PF_KTHREAD)
		return;

	spin_lock_irq(&css_set_lock);
	cgrp = task_dfl_cgroup(current);
	if (always_leave || !test_bit(CGRP_FREEZE, &cgrp->flags)) {
		cgroup_dec_frozen_cnt(cgrp);
		cgroup_update_frozen(cgrp);
		WARN_ON_ONCE(!current->frozen);
		current->frozen = false;
	} else {
		/*
		 * Test the trap bit under siglock: cgroup_freeze_task() sets it
		 * before signal_wake_up() sets TIF_SIGPENDING, and a vfork
		 * parent returns to user space right after this.
		 */
		spin_lock(&current->sighand->siglock);
		if (!(current->jobctl & JOBCTL_TRAP_FREEZE)) {
			current->jobctl |= JOBCTL_TRAP_FREEZE;
			set_thread_flag(TIF_SIGPENDING);
		}
		spin_unlock(&current->sighand->siglock);
	}
	spin_unlock_irq(&css_set_lock);
}

/*
 * Freeze or unfreeze the task by setting or clearing the JOBCTL_TRAP_FREEZE
 * jobctl bit.
 */
static void cgroup_freeze_task(struct task_struct *task, bool freeze)
{
	unsigned long flags;

	/* If the task is about to die, don't bother with freezing it. */
	if (!lock_task_sighand(task, &flags))
		return;

	if (freeze) {
		task->jobctl |= JOBCTL_TRAP_FREEZE;
		signal_wake_up(task, false);
	} else {
		task->jobctl &= ~JOBCTL_TRAP_FREEZE;
		wake_up_process(task);
	}

	unlock_task_sighand(task, &flags);
}

/*
 * Freeze or unfreeze all tasks in the given cgroup.
 */
static void cgroup_do_freeze(struct cgroup *cgrp, bool freeze)
{
	struct css_task_iter it;
	struct task_struct *task;

	lockdep_assert_held(&cgroup_mutex);

	spin_lock_irq(&css_set_lock);
	if (freeze)
		set_bit(CGRP_FREEZE, &cgrp->flags);
	else
		clear_bit(CGRP_FREEZE, &cgrp->flags);
	spin_unlock_irq(&css_set_lock);

	css_task_iter_start(&cgrp->self, 0, &it);
	while ((task = css_task_iter_next(&it))) {
		/*
		 * Ignore kernel threads here. Freezing cgroups containing
		 * kthreads isn't supported.
		 */
		if (task->flags & PF_KTHREAD)
			continue;
		cgroup_freeze_task(task, freeze);
	}
	css_task_iter_end(&it);

	/*
	 * Cgroup state should be revisited here to cover empty leaf cgroups
	 * and cgroups which descendants are already in the desired state.
	 */
	spin_lock_irq(&css_set_lock);
	cgroup_update_frozen(cgrp);
	spin_unlock_irq(&css_set_lock);
}

/*
 * Adjust the task state (freeze or unfreeze) and revisit the state of
 * source and destination cgroups.
 */
void cgroup_freezer_migrate_task(struct task_struct *task,
				 struct cgroup *src, struct cgroup *dst)
{
	lockdep_assert_held(&css_set_lock);

	if (src == dst)
		return;
	if (!test_bit(CGRP_FREEZE, &src->flags) &&
	    !test_bit(CGRP_FREEZE, &dst->flags) &&
	    !task->frozen)
		return;

	if (task->frozen) {
		cgroup_inc_frozen_cnt(dst);
		cgroup_dec_frozen_cnt(src);
	}
	cgroup_update_frozen(dst);
	cgroup_update_frozen(src);

	/* Kernel threads count towards membership but cannot freeze. */
	if (!(task->flags & PF_KTHREAD))
		cgroup_freeze_task(task, test_bit(CGRP_FREEZE, &dst->flags));
}

void cgroup_freeze(struct cgroup *cgrp, bool freeze)
{
	struct cgroup_subsys_state *css;
	bool applied = false;

	lockdep_assert_held(&cgroup_mutex);

	if (cgrp->freezer.freeze == freeze)
		return;
	WRITE_ONCE(cgrp->freezer.freeze, freeze);

	/* Visit parents first. Inherited requests remain in effect. */
	css_for_each_descendant_pre(css, &cgrp->self) {
		struct cgroup *dsct = css->cgroup;
		bool effective;

		if (cgroup_is_dead(dsct))
			continue;

		/* cgroup.freeze is present only on non-root cgroups. */
		effective = dsct->freezer.freeze ||
			    cgroup_parent(dsct)->freezer.e_freeze;
		if (dsct->freezer.e_freeze == effective) {
			css = css_rightmost_descendant(css);
			continue;
		}

		dsct->freezer.e_freeze = effective;
		cgroup_do_freeze(dsct, effective);
		applied = true;
	}

	/* Also acknowledge a request masked by an ancestor's freeze. */
	if (!applied)
		cgroup_file_notify(&cgrp->events_file);
}
