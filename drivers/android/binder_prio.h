/* SPDX-License-Identifier: GPL-2.0 */
/*
 * binder_prio: whitelist based SCHED_FIFO boost for binder transactions.
 * Port of the Xiaomi sheng (5.15 GKI) binder_prio.ko for the 4.19 binder.
 *
 * Included from binder.c only (needs struct binder_transaction/binder_proc).
 *
 * Decision is taken once, in the *sender* context (binder_transaction()), and
 * stored in the transaction (t->prio_force/prio_force_rt). It is applied in
 * binder_transaction_priority() right after the regular priority inheritance,
 * possibly under proc->inner_lock (spinlock): only sched_setscheduler_nocheck()
 * is used there, exactly like the pre-existing binder_do_set_priority().
 * Reverting is done by the stock binder_restore_priority() paths
 * (reply / binder_thread_read), no extra undo list.
 */
#ifndef _BINDER_PRIO_H
#define _BINDER_PRIO_H

#ifdef CONFIG_BINDER_PRIO

#include <linux/string.h>
#include <linux/sysctl.h>

/* /proc/sys/kernel/binder_prio_enable, default 1 (sheng loads the module always) */
static int sysctl_binder_prio_enable = 1;
static int binder_prio_zero;
static int binder_prio_one = 1;

#define BPRIO_NONE	0
#define BPRIO_SYNC	1	/* FIFO, user rt prio 1 (kernel prio 98) */
#define BPRIO_ONEWAY	2	/* FIFO, rt prio = sender rt prio */

#define BPRIO_SYNC_RTPRIO	1

struct binder_prio_rule {
	const char *leader;	/* sender group leader comm prefix */
	const char *thread;	/* substring of sender thread comm */
	const char *target;	/* target process comm prefix */
};

/* 9 triples from the binary binder_prio.ko (report 44 sec 2.5) */
static const struct binder_prio_rule binder_prio_rules[] = {
	{ "ndroid.systemui", "wmshell.main",  "com.miui.home" },
	{ "system_server",   "binder:",       "ndroid.systemui" },
	{ "system_server",   "android.anim",  "ndroid.systemui" },
	{ "surfaceflinger",  "BckgrndExec HP", "system_server" },
	{ "com.miui.home",   "binder:",       "system_server" },
	{ "com.miui.home",   "binder:",       "ndroid.systemui" },
	{ "com.miui.home",   "window-rt",     "system_server" },
	{ "system_server",   "binder:",       "com.miui.home" },
	{ "com.miui.home",   "1.ui",          "system_server" },
};

static inline bool bprio_comm_is(const char *comm, const char *name)
{
	return strncmp(comm, name, strlen(name)) == 0;
}

static bool binder_prio_rule_match(struct task_struct *from,
				   struct binder_proc *target)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(binder_prio_rules); i++) {
		const struct binder_prio_rule *r = &binder_prio_rules[i];

		if (bprio_comm_is(from->group_leader->comm, r->leader) &&
		    strstr(from->comm, r->thread) &&
		    bprio_comm_is(target->tsk->comm, r->target))
			return true;
	}
	return false;
}

static bool binder_prio_sync_match(struct task_struct *from,
				   struct binder_proc *target)
{
	struct task_struct *leader = from->group_leader;

	/* cameraserver */
	if (bprio_comm_is(leader->comm, "cameraserver"))
		return true;
	/* home RenderThread -> surfaceflinger */
	if (bprio_comm_is(leader->comm, "com.miui.home") &&
	    bprio_comm_is(from->comm, "RenderThread") &&
	    bprio_comm_is(target->tsk->comm, "surfaceflinger"))
		return true;
	/* surfaceflinger passBlur */
	if (bprio_comm_is(leader->comm, "surfaceflinger") &&
	    bprio_comm_is(from->comm, "passBlur"))
		return true;
	/* main thread of home / systemui / surfaceflinger */
	if (from->pid == from->tgid &&
	    (bprio_comm_is(from->comm, "com.miui.home") ||
	     bprio_comm_is(from->comm, "ndroid.systemui") ||
	     bprio_comm_is(from->comm, "surfaceflinger")))
		return true;
	return binder_prio_rule_match(from, target);
}

/*
 * Called from binder_transaction() in the sender context, t->flags already set.
 * @thread is the sending binder thread, @reply true for BC_REPLY.
 */
static void binder_prio_classify(struct binder_transaction *t,
				 struct binder_thread *thread,
				 struct binder_proc *target, bool reply)
{
	struct task_struct *from = current;

	t->prio_force = BPRIO_NONE;
	if (!READ_ONCE(sysctl_binder_prio_enable) || reply ||
	    !target || !target->tsk || !(from->policy == SCHED_FIFO || from->policy == SCHED_RR))
		return;

	if (t->flags & TF_ONE_WAY) {
		if (binder_prio_rule_match(from, target)) {
			t->prio_force = BPRIO_ONEWAY;
			t->prio_force_rt = from->rt_priority;
		}
	} else if (binder_prio_sync_match(from, target)) {
		t->prio_force = BPRIO_SYNC;
		t->prio_force_rt = BPRIO_SYNC_RTPRIO;
	}
}

/* sheng "trans" hook: keep SF binder threads RT while serving sync callers */
static void binder_prio_trans(struct binder_proc *target,
			      struct binder_thread *thread, bool reply)
{
	struct binder_transaction *top;

	if (!READ_ONCE(sysctl_binder_prio_enable) || reply || !target ||
	    !target->tsk || !thread)
		return;
	if (!bprio_comm_is(target->tsk->comm, "surfaceflinger"))
		return;
	top = thread->transaction_stack;
	if (top && !(top->flags & TF_ONE_WAY))
		WRITE_ONCE(target->prio_sf_rt, true);
}

/* Apply after stock inheritance; no-op unless classify() flagged @t. */
static void binder_prio_apply(struct task_struct *task,
			      struct binder_transaction *t)
{
	struct sched_param params;

	if (!t->prio_force || !t->prio_force_rt)
		return;
	/* like the sheng handler: leave tasks that are already FIFO alone */
	if (task->policy == SCHED_FIFO)
		return;
	params.sched_priority = t->prio_force_rt;
	sched_setscheduler_nocheck(task, SCHED_FIFO | SCHED_RESET_ON_FORK,
				   &params);
}

/* Priority a pooled thread of @proc returns to (replaces proc->default_priority). */
static struct binder_priority binder_prio_default(struct binder_proc *proc)
{
	struct binder_priority p = proc->default_priority;

	if (READ_ONCE(sysctl_binder_prio_enable) &&
	    READ_ONCE(proc->prio_sf_rt)) {
		p.sched_policy = SCHED_FIFO;
		p.prio = MAX_USER_RT_PRIO - 1 - BPRIO_SYNC_RTPRIO;
	}
	return p;
}

static struct ctl_table binder_prio_sysctl_table[] = {
	{
		.procname	= "binder_prio_enable",
		.data		= &sysctl_binder_prio_enable,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &binder_prio_zero,
		.extra2		= &binder_prio_one,
	},
	{ }
};

static struct ctl_table binder_prio_sysctl_dir[] = {
	{
		.procname	= "kernel",
		.mode		= 0555,
		.child		= binder_prio_sysctl_table,
	},
	{ }
};

static void __init binder_prio_init(void)
{
	register_sysctl_table(binder_prio_sysctl_dir);
}

#else /* !CONFIG_BINDER_PRIO */

static inline void binder_prio_classify(struct binder_transaction *t,
		struct binder_thread *thread, struct binder_proc *target,
		bool reply) {}
static inline void binder_prio_trans(struct binder_proc *target,
		struct binder_thread *thread, bool reply) {}
static inline void binder_prio_apply(struct task_struct *task,
		struct binder_transaction *t) {}
static inline struct binder_priority binder_prio_default(struct binder_proc *p)
{
	return p->default_priority;
}
static inline void binder_prio_init(void) {}

#endif
#endif /* _BINDER_PRIO_H */
