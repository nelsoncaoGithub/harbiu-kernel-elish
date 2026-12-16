/* SPDX-License-Identifier: GPL-2.0 */
/*
 * vip_sched: CFS-level priority for VIP tasks (sheng metis/sched-walt VIP
 * tree equivalent, implemented as a small bounded per-rq list).
 *
 * Algorithm lives in kernel/sched/fair.c; this header only carries the
 * runtime switches.  Cost when metis.vip_sched_enable == 0: one patched-out
 * static branch per hook (plus a flag test in dequeue_task_fair()).
 */
#ifndef _LINUX_VIP_SCHED_H
#define _LINUX_VIP_SCHED_H

#include <linux/jump_label.h>

#ifdef CONFIG_MI_VIP_SCHED

#define VIP_SCHED_NR_MAX	8		/* hard per-rq list size */
#define VIP_SCHED_WIN_NS	(20ULL * 1000 * 1000)	/* anti-starvation window */

DECLARE_STATIC_KEY_FALSE(vip_sched_key);
extern int metis_vip_sched_enable;
extern int metis_vip_sched_budget_pct;	/* VIP share of a window, 1..100 */
extern int metis_vip_sched_tick_wait_us; /* tick preempt only after VIP waited this long */
extern int metis_vip_sched_max_nr;	/* listed VIPs per rq, 1..VIP_SCHED_NR_MAX */

/* called by the metis parameter setter after the value was stored */
void vip_sched_key_update(void);

#endif /* CONFIG_MI_VIP_SCHED */
#endif /* _LINUX_VIP_SCHED_H */
