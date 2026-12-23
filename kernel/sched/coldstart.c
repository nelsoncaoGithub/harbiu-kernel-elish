// SPDX-License-Identifier: GPL-2.0
/*
 * Cold-start wakeup window, see include/linux/coldstart.h.
 *
 * State: cold_tgid (global pid of the app main thread == tgid) and the
 * jiffies it was opened at.  Readers are lockless (hot path of RT wakeups,
 * only a single atomic_read when no window is open); writers serialise on
 * cold_lock.  Expiry is lazy: the first reader after the window clears it.
 */
#include <linux/atomic.h>
#include <linux/coldstart.h>
#include <linux/jiffies.h>
#include <linux/pid_namespace.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/spinlock.h>

/* sheng: 1000 jiffies at HZ=250 */
#define COLDSTART_WINDOW_MS	4000

int metis_wakeup_enable;		/* sheng default 0 */
int metis_rtg_wakeup_enable = 1;	/* sheng default 1 */
int coldstart_ui_avoid_min = 1;		/* 4.19 addition, see coldstart.h */

static atomic_t cold_tgid = ATOMIC_INIT(0);
static unsigned long cold_begin;	/* valid while cold_tgid != 0 */
static DEFINE_SPINLOCK(cold_lock);

int cold_start_ui_tgid(void)
{
	int tgid = atomic_read_acquire(&cold_tgid);

	if (likely(!tgid))
		return 0;

	if (!(READ_ONCE(metis_wakeup_enable) | READ_ONCE(metis_rtg_wakeup_enable)))
		return 0;

	if (time_after_eq(jiffies,
			  READ_ONCE(cold_begin) + msecs_to_jiffies(COLDSTART_WINDOW_MS))) {
		atomic_cmpxchg(&cold_tgid, tgid, 0);
		return 0;
	}

	return tgid;
}

bool in_coldstart(void)
{
	return cold_start_ui_tgid() != 0;
}

int set_cold_start_app_tgid(int tid)
{
	struct task_struct *p;
	int tgid = 0;
	int ret = 0;

	if (tid < 0)
		return -EINVAL;

	if (!tid) {
		atomic_set(&cold_tgid, 0);
		return 0;
	}

	/* already in a window: neither refreshed nor replaced (sheng) */
	if (in_coldstart())
		return 1;

	rcu_read_lock();
	p = find_task_by_vpid(tid);
	if (!p || (p->flags & (PF_KTHREAD | PF_EXITING)))
		ret = -ESRCH;
	else
		tgid = task_tgid_nr(p);
	rcu_read_unlock();
	if (ret)
		return ret;

	spin_lock(&cold_lock);
	if (in_coldstart()) {
		ret = 1;
	} else {
		atomic_set(&cold_tgid, 0);
		WRITE_ONCE(cold_begin, jiffies);
		atomic_set_release(&cold_tgid, tgid);
	}
	spin_unlock(&cold_lock);

	return ret;
}

void coldstart_task_exit(struct task_struct *p)
{
	int tgid = atomic_read(&cold_tgid);

	/* only the main thread (pid == tgid) is the window's object */
	if (unlikely(tgid) && p->pid == tgid)
		atomic_cmpxchg(&cold_tgid, tgid, 0);
}
