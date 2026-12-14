// SPDX-License-Identifier: GPL-2.0
/*
 * xr_fbt - out-of-tree /dev/xr_fbt for 4.19 (harbiu) kernels.
 *
 * Protocol: see README.md (ioctl 0x4018780C, struct xr_fbt_req, 24 bytes).
 *
 *   v0 (default, act_sched=0 act_freq=0): empty shell. Validates, counts, logs.
 *   v1 act_sched=1: SET_MIN(7) sets per-task boost TASK_BOOST_ON_MID (with a
 *                   boost_period fallback expiry), SET_MIN(0) clears it.
 *   v1 act_freq=1 : refcounted (0->1 / 1->0 edges only), asynchronous
 *                   (workqueue) temporary minimum frequency on the policy of
 *                   cluster_cpu via a CPUFREQ_ADJUST notifier +
 *                   cpufreq_update_policy().
 *
 * NOT compiled/tested by the author. Everything marked "unverified" in
 * README.md must be validated on the device.
 */
#define pr_fmt(fmt) "xr_fbt: " fmt

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/compat.h>
#include <linux/sched.h>
#include <linux/sched/clock.h>
#include <linux/pid.h>
#include <linux/rcupdate.h>
#include <linux/spinlock.h>
#include <linux/atomic.h>
#include <linux/workqueue.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/cpu.h>
#include <linux/jiffies.h>
#include <linux/math64.h>
#include <linux/ioctl.h>
#include <linux/types.h>

#ifndef CONFIG_SMP
#error "xr_fbt needs CONFIG_SMP (task_struct boost fields / per_task_boost live in SMP paths)"
#endif

/* ------------------------------------------------------------------ ABI */

struct xr_fbt_req {
	__u32 op;	/* 0 = GET_SUPPORT, 1 = SET_MIN */
	__u32 tid;	/* target thread (NOT the caller) */
	__u32 val;	/* SET_MIN: 7 = begin, 0 = end */
	__u32 pad;	/* ignored: userspace leaves stack garbage here */
	__u64 out;	/* GET_SUPPORT: user ptr to u32; SET_MIN: NULL, never touched */
};

#define XR_FBT_IOC_MAGIC	'x'
#define XR_FBT_IOCTL		_IOW(XR_FBT_IOC_MAGIC, 12, struct xr_fbt_req)

#define XR_FBT_OP_GET_SUPPORT	0
#define XR_FBT_OP_SET_MIN	1
#define XR_FBT_VAL_BEGIN	7
#define XR_FBT_VAL_END		0

/* ----------------------------------------------------------- parameters */

static int act_sched;			/* 0 = off (default) */
static int act_freq;			/* 0 = off (default) */
static int allow_cross;			/* 1 = allow target tgid != caller tgid (debug) */
static int boost_ms = 100;		/* per-task boost_period fallback, 1..1000 */
static int boost_keep_ms;		/* SET_MIN(0): 0 = clear now, >0 = keep this long */
static int freq_khz = 1574400;
static int cluster_cpu = 4;
static int hold_ms = 15;		/* release hysteresis, 0..200 */
static int max_ms = 200;		/* hard cap for a held request, 10..5000 */
static int debug;			/* 1 = per-SET_MIN ratelimited log (default 0) */

module_param(act_sched, int, 0644);
MODULE_PARM_DESC(act_sched, "1: SET_MIN sets per-task boost TASK_BOOST_ON_MID (default 0)");
module_param(act_freq, int, 0644);
MODULE_PARM_DESC(act_freq, "1: SET_MIN raises policy min freq asynchronously (default 0)");
module_param(allow_cross, int, 0644);
MODULE_PARM_DESC(allow_cross, "1: allow cross-process target (debug only, default 0)");
module_param(boost_ms, int, 0644);
MODULE_PARM_DESC(boost_ms, "per-task boost_period fallback expiry in ms (default 100)");
module_param(boost_keep_ms, int, 0644);
MODULE_PARM_DESC(boost_keep_ms, "on SET_MIN(0) keep boost this many ms instead of clearing (default 0)");
module_param(freq_khz, int, 0644);
MODULE_PARM_DESC(freq_khz, "temporary policy min freq in kHz; must be a table entry (default 1574400)");
module_param(cluster_cpu, int, 0644);
MODULE_PARM_DESC(cluster_cpu, "any CPU of the target policy (default 4 = policy4)");
module_param(hold_ms, int, 0644);
MODULE_PARM_DESC(hold_ms, "hysteresis before dropping the freq floor (default 15)");
module_param(max_ms, int, 0644);
MODULE_PARM_DESC(max_ms, "fallback: force-release any request held longer than this (default 200)");
module_param(debug, int, 0644);
MODULE_PARM_DESC(debug, "1: ratelimited log line per SET_MIN (default 0)");

/* ------------------------------------------------------------- counters */

static atomic_t c_get = ATOMIC_INIT(0);
static atomic_t c_set7 = ATOMIC_INIT(0);
static atomic_t c_set0 = ATOMIC_INIT(0);
static atomic_t c_reject = ATOMIC_INIT(0);
static atomic_t c_boost_set = ATOMIC_INIT(0);
static atomic_t c_boost_clr = ATOMIC_INIT(0);
static atomic_t c_boost_foreign = ATOMIC_INIT(0);	/* boost owned by someone else: skipped */
static atomic_t c_freq_raise = ATOMIC_INIT(0);
static atomic_t c_freq_release = ATOMIC_INIT(0);
static atomic_t c_slot_full = ATOMIC_INIT(0);
static atomic_t c_timeout = ATOMIC_INIT(0);		/* max_ms force releases */
static atomic_t held_cnt = ATOMIC_INIT(0);		/* number of held slots (refcount) */

static int xr_cnt_get(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read((atomic_t *)kp->arg));
}

static const struct kernel_param_ops xr_cnt_ops = {
	.get = xr_cnt_get,
};

module_param_cb(cnt_get, &xr_cnt_ops, &c_get, 0444);
module_param_cb(cnt_set7, &xr_cnt_ops, &c_set7, 0444);
module_param_cb(cnt_set0, &xr_cnt_ops, &c_set0, 0444);
module_param_cb(cnt_reject, &xr_cnt_ops, &c_reject, 0444);
module_param_cb(cnt_boost_set, &xr_cnt_ops, &c_boost_set, 0444);
module_param_cb(cnt_boost_clr, &xr_cnt_ops, &c_boost_clr, 0444);
module_param_cb(cnt_boost_foreign, &xr_cnt_ops, &c_boost_foreign, 0444);
module_param_cb(cnt_freq_raise, &xr_cnt_ops, &c_freq_raise, 0444);
module_param_cb(cnt_freq_release, &xr_cnt_ops, &c_freq_release, 0444);
module_param_cb(cnt_slot_full, &xr_cnt_ops, &c_slot_full, 0444);
module_param_cb(cnt_timeout, &xr_cnt_ops, &c_timeout, 0444);
module_param_cb(cnt_held, &xr_cnt_ops, &held_cnt, 0444);

/* ------------------------------------------------------- per-tid slots
 *
 * One slot per distinct target thread that currently has a request. We keep
 * a struct pid reference (NOT a task_struct reference): a struct pid never
 * pins the task, and pid_task() under rcu_read_lock() tells us whether the
 * thread is gone. The table is tiny and bounded (XR_SLOTS), so userspace
 * cannot make us accumulate state; duplicate SET_MIN(7) for the same tid
 * reuse the slot (de-dup), so the freq refcount cannot be inflated.
 */
#define XR_SLOTS 16
#define XR_SLOTS_PER_TGID 4	/* one process cannot starve the others */

struct xr_slot {
	struct pid *pid;	/* NULL = free */
	pid_t tgid;		/* owner process (target's tgid) */
	u64 held_ns;		/* sched_clock() when the request became held */
	u64 boost_exp_ns;	/* expiry we wrote to task->boost_expires */
	bool held;		/* counted in held_cnt */
	bool own_boost;		/* we wrote task->boost */
};

static struct xr_slot slots[XR_SLOTS];
static DEFINE_SPINLOCK(slot_lock);	/* never held across anything that sleeps */

static struct workqueue_struct *xr_wq;
static struct delayed_work xr_dw;
static bool xr_stopping;

/* --------------------------------------------------- per-task boost I/O
 * Called with rcu_read_lock() held (task cannot be freed) and slot_lock held.
 * Write order per doc 19 sec.1.4: expires, then period, then boost; clear in
 * reverse. per_task_boost() (kernel/sched/fair.c:3249) is lockless and lazy.
 */
static u64 boost_write(struct task_struct *t, u32 ms)
{
	u64 period = (u64)ms * NSEC_PER_MSEC;
	u64 exp = sched_clock() + period;

	WRITE_ONCE(t->boost_expires, exp);
	smp_wmb();
	WRITE_ONCE(t->boost_period, period);
	smp_wmb();
	WRITE_ONCE(t->boost, TASK_BOOST_ON_MID);
	return exp;
}

static void boost_clear(struct task_struct *t)
{
	if (READ_ONCE(t->boost) != TASK_BOOST_ON_MID)
		return;		/* somebody else changed it: do not touch */
	WRITE_ONCE(t->boost, 0);
	smp_wmb();
	WRITE_ONCE(t->boost_period, 0);
	smp_wmb();
	WRITE_ONCE(t->boost_expires, 0);
	atomic_inc(&c_boost_clr);
}

static struct xr_slot *slot_find(struct pid *pid)
{
	int i;

	for (i = 0; i < XR_SLOTS; i++)
		if (slots[i].pid == pid)
			return &slots[i];
	return NULL;
}

static struct xr_slot *slot_alloc(void)
{
	int i;

	for (i = 0; i < XR_SLOTS; i++)
		if (!slots[i].pid)
			return &slots[i];
	return NULL;
}

/* slot_lock held. */
static int slots_of_tgid(pid_t tgid)
{
	int i, n = 0;

	for (i = 0; i < XR_SLOTS; i++)
		if (slots[i].pid && slots[i].tgid == tgid)
			n++;
	return n;
}

/* slot_lock + rcu_read_lock held. pid to be put_pid()'d by caller after unlock. */
static void slot_drop(struct xr_slot *s, struct pid **put, int *np)
{
	if (s->held)
		atomic_dec(&held_cnt);
	put[(*np)++] = s->pid;
	s->pid = NULL;
	s->tgid = 0;
	s->held = false;
	s->own_boost = false;
	s->held_ns = 0;
	s->boost_exp_ns = 0;
}

static inline unsigned int clamp_u(int v, int lo, int hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

/* slot_lock + rcu_read_lock held. Drops dead threads, force-releases stuck
 * requests (max_ms), reaps expired boost-only slots.
 * @now MUST be sampled inside slot_lock (so it is never older than any
 * held_ns / boost_exp_ns written under the lock); comparisons are signed
 * anyway so a stale value can only delay, never fake, an expiry. */
static void reap_locked(u64 now, struct pid **put, int *np)
{
	u64 max_ns = (u64)clamp_u(max_ms, 10, 5000) * NSEC_PER_MSEC;
	int i;

	for (i = 0; i < XR_SLOTS; i++) {
		struct xr_slot *s = &slots[i];
		struct task_struct *t;

		if (!s->pid)
			continue;
		t = pid_task(s->pid, PIDTYPE_PID);
		if (!t) {		/* thread exited: nothing to undo */
			slot_drop(s, put, np);
			continue;
		}
		if (s->held && (s64)(now - s->held_ns) >= (s64)max_ns) {
			s->held = false;
			atomic_dec(&held_cnt);
			atomic_inc(&c_timeout);
		}
		if (!s->held) {
			if (!s->own_boost) {
				slot_drop(s, put, np);
			} else if ((s64)(now - s->boost_exp_ns) > 0) {
				boost_clear(t);	/* no-op if kernel already expired it */
				slot_drop(s, put, np);
			}
		}
	}
}

static inline void put_pids(struct pid **put, int np)
{
	while (np-- > 0)
		put_pid(put[np]);
}

/* ------------------------------------------------- frequency floor path */

static unsigned int xr_min_khz;		/* read by the notifier */
static int xr_min_cpu = -1;		/* read by the notifier */

/* worker-only state (f_applied is also read locklessly by the ioctl path
 * to decide whether a kick is useful: benign race, worst case one extra
 * or one missing kick that the next edge / re-arm covers) */
static bool f_applied;
static int f_cpu;
static int f_khz;
static struct cpumask f_mask;	/* related_cpus of the policy we raised */

/*
 * cpufreq_update_policy(cpu) silently does nothing when @cpu is offline
 * (cpufreq_cpu_get -> cpufreq_cpu_get_raw needs cpu in policy->cpus,
 * cpufreq.c:195-200 / :2359-2363), so call it on any online CPU of the
 * policy. Same lock order as cpu_cooling.c:446-447 (hotplug read lock ->
 * policy->rwsem). If the whole policy is offline, cpufreq_online() re-runs
 * the notifiers when it comes back (cpufreq_init_policy), which picks up
 * whatever xr_min_khz says at that moment.
 */
static void xr_update_policy_mask(const struct cpumask *mask)
{
	unsigned int c;

	get_online_cpus();
	c = cpumask_any_and(mask, cpu_online_mask);
	if (c < nr_cpu_ids)
		cpufreq_update_policy(c);
	put_online_cpus();
}

/*
 * Runs inside cpufreq_set_policy() with policy->rwsem held for write. Must
 * not call any cpufreq API (would deadlock) and must not sleep long.
 * We only ever RAISE policy->min, and never above policy->max, so unlike a
 * naive cpufreq_verify_within_limits(policy, min, UINT_MAX) we cannot lift a
 * user/thermal max cap (that helper also bumps max up to min).
 */
static int xr_policy_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	struct cpufreq_policy *policy = data;
	unsigned int khz = READ_ONCE(xr_min_khz);
	int cpu;

	smp_rmb();	/* pairs with smp_wmb() in freq_apply(): cpu before khz */
	cpu = READ_ONCE(xr_min_cpu);

	if (event != CPUFREQ_ADJUST || !khz || cpu < 0)
		return NOTIFY_DONE;
	if (!cpumask_test_cpu(cpu, policy->related_cpus))
		return NOTIFY_DONE;
	if (khz > policy->max)
		khz = policy->max;
	if (policy->min < khz)
		policy->min = khz;
	return NOTIFY_OK;
}

static struct notifier_block xr_nb = {
	.notifier_call = xr_policy_notify,
};
static bool xr_nb_registered;

/* Worker (process) context only. */
static void freq_apply(bool on)
{
	int cpu = READ_ONCE(cluster_cpu);
	int khz = READ_ONCE(freq_khz);

	if (f_applied && (!on || cpu != f_cpu || khz != f_khz)) {
		WRITE_ONCE(xr_min_khz, 0);
		xr_update_policy_mask(&f_mask);
		WRITE_ONCE(f_applied, false);
		atomic_inc(&c_freq_release);
	}
	if (on && !f_applied) {
		struct cpufreq_policy *p;

		if (cpu < 0 || cpu >= NR_CPUS || !cpu_possible(cpu) ||
		    khz <= 0 || khz > 10000000)
			return;		/* bad parameters: stay released */
		p = cpufreq_cpu_get(cpu);	/* NULL if cpu offline / no policy */
		if (!p)
			return;		/* stay released; retried on next kick */
		cpumask_copy(&f_mask, p->related_cpus);
		cpufreq_cpu_put(p);
		WRITE_ONCE(xr_min_cpu, cpu);
		smp_wmb();
		WRITE_ONCE(xr_min_khz, khz);
		xr_update_policy_mask(&f_mask);
		f_cpu = cpu;
		f_khz = khz;
		WRITE_ONCE(f_applied, true);
		atomic_inc(&c_freq_raise);
	}
}

static void xr_freq_workfn(struct work_struct *w)
{
	struct pid *put[XR_SLOTS + 1];
	u64 max_ns = (u64)clamp_u(max_ms, 10, 5000) * NSEC_PER_MSEC;
	u64 now, next = U64_MAX;
	int np = 0, cnt, i;
	bool want;

	if (READ_ONCE(xr_stopping))
		return;

	rcu_read_lock();
	spin_lock(&slot_lock);
	now = sched_clock();	/* inside the lock: never older than any held_ns */
	reap_locked(now, put, &np);
	cnt = atomic_read(&held_cnt);
	for (i = 0; i < XR_SLOTS; i++) {
		u64 dl;

		if (!slots[i].pid)
			continue;
		if (slots[i].held)
			dl = slots[i].held_ns + max_ns;
		else if (slots[i].own_boost)
			dl = slots[i].boost_exp_ns;
		else
			continue;
		next = min(next, (s64)(dl - now) > 0 ? dl - now : 0ULL);
	}
	spin_unlock(&slot_lock);
	rcu_read_unlock();
	put_pids(put, np);

	want = READ_ONCE(act_freq) && cnt > 0;
	freq_apply(want);

	/* Re-arm whenever any slot still needs reaping (held timeout or own
	 * boost expiry), independent of act_freq. queue (not mod) so we never
	 * clobber a timer an ioctl edge has just armed. */
	if (next != U64_MAX && !READ_ONCE(xr_stopping))
		queue_delayed_work(xr_wq, &xr_dw,
				   msecs_to_jiffies(div_u64(next, NSEC_PER_MSEC) + 1));
}

static inline void xr_kick(unsigned int delay_ms)
{
	if (!READ_ONCE(xr_stopping))
		mod_delayed_work(xr_wq, &xr_dw, msecs_to_jiffies(delay_ms));
}

/* Arm the reaper only if nothing is pending: never postpones an earlier
 * timer (edge kick or the worker's own earliest-deadline re-arm). */
static inline void xr_arm_reaper(unsigned int delay_ms)
{
	if (!READ_ONCE(xr_stopping))
		queue_delayed_work(xr_wq, &xr_dw, msecs_to_jiffies(delay_ms));
}

/* ------------------------------------------------------------- SET_MIN */

static long xr_set_min(u32 tid, u32 val)
{
	struct pid *put[XR_SLOTS + 1];
	struct pid *pid;
	struct task_struct *t;
	struct xr_slot *s;
	bool consumed = false, rose = false, fell = false;
	int np = 0, old;
	long ret = 0;
	u64 now;

	if ((int)tid <= 0)
		return -ESRCH;

	/* find_get_pid(): EXPORT_SYMBOL_GPL; find_task_by_vpid() is NOT exported */
	pid = find_get_pid(tid);

	rcu_read_lock();
	t = pid ? pid_task(pid, PIDTYPE_PID) : NULL;
	if (!t) {
		if (val == XR_FBT_VAL_END) {
			/* thread already gone: release whatever it left behind */
			spin_lock(&slot_lock);
			now = sched_clock();
			old = atomic_read(&held_cnt);
			reap_locked(now, put, &np);
			fell = old > 0 && atomic_read(&held_cnt) == 0;
			spin_unlock(&slot_lock);
		}
		ret = -ESRCH;
		goto out;
	}
	/* caller is the watchdog thread, not the target: compare tgids */
	if (!allow_cross && t->tgid != current->tgid) {
		ret = -EPERM;
		goto out;
	}

	spin_lock(&slot_lock);
	now = sched_clock();	/* inside the lock, see reap_locked() */
	s = slot_find(pid);

	if (val == XR_FBT_VAL_BEGIN) {
		if (!READ_ONCE(act_sched) && !READ_ONCE(act_freq) && !s)
			goto unlock;	/* v0 shell: no state at all */
		if (!s) {
			/* per-process quota: one tgid cannot fill the table */
			if (slots_of_tgid(t->tgid) >= XR_SLOTS_PER_TGID) {
				reap_locked(now, put, &np);
				if (slots_of_tgid(t->tgid) >= XR_SLOTS_PER_TGID) {
					atomic_inc(&c_slot_full);
					ret = -EBUSY;
					goto unlock;
				}
			}
			s = slot_alloc();
			if (!s) {
				reap_locked(now, put, &np);
				s = slot_alloc();
			}
			if (!s) {
				atomic_inc(&c_slot_full);
				ret = -EBUSY;
				goto unlock;
			}
			s->pid = pid;		/* slot takes over our reference */
			s->tgid = t->tgid;
			consumed = true;
			s->held = false;
			s->own_boost = false;
		}
		if (!s->held) {
			s->held = true;
			s->held_ns = now;
			rose = atomic_inc_return(&held_cnt) == 1;
		}
		if (READ_ONCE(act_sched)) {
			int b = READ_ONCE(t->boost);

			if (b == 0 || (s->own_boost && b == TASK_BOOST_ON_MID)) {
				s->boost_exp_ns = boost_write(t, clamp_u(boost_ms, 1, 1000));
				s->own_boost = true;
				atomic_inc(&c_boost_set);
			} else {
				atomic_inc(&c_boost_foreign);
			}
		}
	} else { /* XR_FBT_VAL_END */
		if (!s)
			goto unlock;	/* nothing recorded: idempotent success */
		if (s->held) {
			s->held = false;
			fell = atomic_dec_return(&held_cnt) == 0;
		}
		if (s->own_boost) {
			int keep = clamp_u(boost_keep_ms, 0, 200);

			if (keep && READ_ONCE(t->boost) == TASK_BOOST_ON_MID) {
				s->boost_exp_ns = boost_write(t, keep);
			} else {
				boost_clear(t);
				slot_drop(s, put, &np);
			}
		} else {
			slot_drop(s, put, &np);
		}
	}
unlock:
	spin_unlock(&slot_lock);
out:
	rcu_read_unlock();
	if (pid && !consumed)
		put_pid(pid);
	put_pids(put, np);

	/*
	 * Frequency work: on 0->1 / 1->0 edges (coalesced by mod_delayed_work),
	 * plus on any BEGIN while act_freq is on but no floor is applied yet
	 * (covers a held_cnt that was already >0 when act_freq got switched on,
	 * and a raise skipped because cluster_cpu was offline).
	 * Release only when act_freq is on or a floor is actually applied.
	 * Otherwise (sched-only mode) a newly created slot arms the reaper;
	 * the worker then re-arms itself by the earliest slot deadline.
	 */
	if (READ_ONCE(act_freq) &&
	    (rose || (val == XR_FBT_VAL_BEGIN && !READ_ONCE(f_applied))))
		xr_kick(0);
	else if (fell && (READ_ONCE(act_freq) || READ_ONCE(f_applied)))
		xr_kick(clamp_u(hold_ms, 0, 200));
	else if (consumed && !READ_ONCE(act_freq))
		xr_arm_reaper(clamp_u(max_ms, 10, 5000));
	return ret;
}

/* --------------------------------------------------------------- ioctl */

static long xr_fbt_do_ioctl(struct file *f, unsigned int cmd, void __user *argp)
{
	struct xr_fbt_req r;
	long ret;

	if (cmd != XR_FBT_IOCTL) {
		atomic_inc(&c_reject);
		return -ENOTTY;
	}
	if (copy_from_user(&r, argp, sizeof(r))) {
		atomic_inc(&c_reject);
		return -EFAULT;
	}
	/* r.pad is ignored on purpose */

	switch (r.op) {
	case XR_FBT_OP_GET_SUPPORT:
		atomic_inc(&c_get);
		if (!r.out || put_user(1u, (u32 __user *)u64_to_user_ptr(r.out))) {
			atomic_inc(&c_reject);
			return -EFAULT;
		}
		return 0;

	case XR_FBT_OP_SET_MIN:
		/* r.out is NOT accessed here (userspace passes NULL) */
		if (r.val != XR_FBT_VAL_BEGIN && r.val != XR_FBT_VAL_END) {
			atomic_inc(&c_reject);
			return -EINVAL;
		}
		if (r.val == XR_FBT_VAL_BEGIN)
			atomic_inc(&c_set7);
		else
			atomic_inc(&c_set0);
		if (READ_ONCE(debug))
			pr_info_ratelimited("SET_MIN tid=%u val=%u caller=%d/%d sched=%d freq=%d\n",
					    r.tid, r.val, current->tgid, current->pid,
					    READ_ONCE(act_sched), READ_ONCE(act_freq));
		ret = xr_set_min(r.tid, r.val);
		if (ret < 0)
			atomic_inc(&c_reject);
		return ret < 0 ? ret : 0;

	default:
		atomic_inc(&c_reject);
		return -EINVAL;
	}
}

static long xr_fbt_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	return xr_fbt_do_ioctl(f, cmd, (void __user *)arg);
}

#ifdef CONFIG_COMPAT
static long xr_fbt_compat_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	return xr_fbt_do_ioctl(f, cmd, compat_ptr(arg));
}
#endif

static int xr_fbt_open(struct inode *inode, struct file *file)
{
	return nonseekable_open(inode, file);
}

static int xr_fbt_release(struct inode *inode, struct file *file)
{
	/* Deliberately nothing: the engine never closes its fd and the fd is
	 * shared per-process, so per-fd cleanup is meaningless. State is
	 * bounded by slots[] + max_ms + boost_period instead. */
	return 0;
}

static const struct file_operations xr_fbt_fops = {
	.owner		= THIS_MODULE,
	.open		= xr_fbt_open,
	.release	= xr_fbt_release,
	.llseek		= no_llseek,
	.unlocked_ioctl	= xr_fbt_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= xr_fbt_compat_ioctl,
#endif
};

static struct miscdevice xr_fbt_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "xr_fbt",
	.fops	= &xr_fbt_fops,
	.mode	= 0666,		/* ueventd may still chmod it, see README */
};

/* ---------------------------------------------------------- init / exit */

static int __init xr_fbt_init(void)
{
	int ret;

	BUILD_BUG_ON(sizeof(struct xr_fbt_req) != 24);
	BUILD_BUG_ON(XR_FBT_IOCTL != 0x4018780C);

	/* HIGHPRI|UNBOUND: not pinned to the (possibly little) ioctl CPU. */
	xr_wq = alloc_workqueue("xr_fbt_wq", WQ_HIGHPRI | WQ_UNBOUND, 1);
	if (!xr_wq)
		return -ENOMEM;
	INIT_DELAYED_WORK(&xr_dw, xr_freq_workfn);

	ret = cpufreq_register_notifier(&xr_nb, CPUFREQ_POLICY_NOTIFIER);
	if (ret) {
		pr_err("cpufreq_register_notifier failed: %d\n", ret);
		destroy_workqueue(xr_wq);
		return ret;
	}
	xr_nb_registered = true;

	ret = misc_register(&xr_fbt_misc);
	if (ret) {
		cpufreq_unregister_notifier(&xr_nb, CPUFREQ_POLICY_NOTIFIER);
		destroy_workqueue(xr_wq);
		return ret;
	}
	pr_info("loaded (v0 shell unless act_sched/act_freq set), /dev/xr_fbt minor %d\n",
		xr_fbt_misc.minor);
	return 0;
}

static void __exit xr_fbt_exit(void)
{
	struct pid *put[XR_SLOTS + 1];
	int np = 0, i;

	/* No ioctl can be running: every open fd holds a module reference. */
	misc_deregister(&xr_fbt_misc);
	WRITE_ONCE(xr_stopping, true);
	cancel_delayed_work_sync(&xr_dw);

	/* Undo every per-task boost we still own and free all slots. */
	rcu_read_lock();
	spin_lock(&slot_lock);
	for (i = 0; i < XR_SLOTS; i++) {
		struct xr_slot *s = &slots[i];
		struct task_struct *t;

		if (!s->pid)
			continue;
		t = pid_task(s->pid, PIDTYPE_PID);
		if (t && s->own_boost)
			boost_clear(t);
		slot_drop(s, put, &np);
	}
	spin_unlock(&slot_lock);
	rcu_read_unlock();
	put_pids(put, np);

	/* Drop the frequency floor, then the notifier (waits for in-flight
	 * callbacks), then the queue (cancel_*_sync above guarantees no work
	 * is pending or running). */
	cancel_delayed_work_sync(&xr_dw);
	freq_apply(false);
	WRITE_ONCE(xr_min_khz, 0);
	if (xr_nb_registered)
		cpufreq_unregister_notifier(&xr_nb, CPUFREQ_POLICY_NOTIFIER);
	destroy_workqueue(xr_wq);
	pr_info("unloaded\n");
}

module_init(xr_fbt_init);
module_exit(xr_fbt_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("xr_fbt: /dev/xr_fbt SET_MIN responder (shell + per-task boost + freq floor)");
