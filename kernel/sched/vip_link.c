// SPDX-License-Identifier: GPL-2.0
/*
 * vip_link: see include/linux/vip_link.h
 *
 * Context rules: every entry point here may run under mutex/rt_mutex/rwsem
 * wait_lock (rwsem and rt_mutex: IRQs off) or binder proc->inner_lock. They
 * only read a few fields and update one atomic word; they never sleep, take
 * no rq lock and do not call into the scheduler.
 */
#include <linux/sched.h>
#include <linux/sched/rt.h>
#include <linux/sched/task.h>
#include <linux/jiffies.h>
#include <linux/vip_link.h>
#include <linux/pkg_stat.h>

DEFINE_STATIC_KEY_FALSE(vip_link_key);
int metis_vip_link_preempt;	/* optional wake-up preempt tier, default off */

void vip_link_key_update(void)
{
	if (READ_ONCE(metis_vip_link_enable) || READ_ONCE(metis_mi_link_enable)) {
		if (!static_key_enabled(&vip_link_key.key))
			static_branch_enable(&vip_link_key);
	} else if (static_key_enabled(&vip_link_key.key)) {
		static_branch_disable(&vip_link_key);
	}
}

/*
 * A: vip_link_enable  - base VIP (xr_fbt / metis / mi_viptask) outside the game
 *    scene, plus xr_fbt VIP anywhere.
 * B: mi_link_enable   - game_link: game Render/Super/VIP threads, game scene
 *    only (migt_enable() == boost_policy != 0).
 */
bool __vip_link_waiter_ok(struct task_struct *w)
{
	if (READ_ONCE(metis_vip_link_enable) &&
	    (atomic_read(&w->pkg.migt.xr_vip) ||
	     (!migt_enable() && vip_task_base(w))))
		return true;
	if (READ_ONCE(metis_mi_link_enable) && migt_enable() &&
	    (w->pkg.migt.flag & MASK_VTASK))
		return true;
	return false;
}

static inline void vip_link_mark(struct task_struct *p, unsigned int ms)
{
	/* nothing to gain for RT tasks / exiting tasks */
	if (rt_task(p) || (p->flags & PF_EXITING))
		return;
	vip_link_set(p, jiffies + msecs_to_jiffies(ms));
}

void __vip_link_lock_wait(struct task_struct *owner)
{
	struct task_struct *w = current;

	if (!owner || owner == w || !__vip_link_waiter_ok(w))
		return;

	/*
	 * Caller holds rcu_read_lock() across the owner read (4.19 has separate
	 * RCU flavours, wait_lock/preempt-off is not enough), so task_struct
	 * memory is still valid; take a reference only if usage != 0 so a
	 * dying task is never resurrected.
	 */
	if (refcount_inc_not_zero(&owner->usage)) {
		vip_link_mark(owner, VIP_LINK_TTL_LOCK_MS);
		put_task_struct(owner);
	}

	if (READ_ONCE(metis_mi_lock_blocked_pid) != w->pid)
		WRITE_ONCE(metis_mi_lock_blocked_pid, w->pid);
}

void __vip_link_release(void)
{
	/* plain read first: avoid a store on every contended unlock */
	if (atomic_long_read(&current->pkg.migt.vip_link_expire))
		vip_link_clear(current);
}

/* binder: @task is the server thread (owned by caller, alive) */
void __vip_link_binder_set(struct task_struct *task)
{
	vip_link_mark(task, VIP_LINK_TTL_BINDER_MS);
}

bool __vip_link_preempt(struct task_struct *curr, struct task_struct *p)
{
	if (!READ_ONCE(metis_vip_link_preempt) || !vip_link_task(p))
		return false;
	return !game_vip_task(curr) && !rt_task(curr);
}
