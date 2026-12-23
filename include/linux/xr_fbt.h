/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_XR_FBT_H
#define _LINUX_XR_FBT_H

#include <linux/types.h>

struct task_struct;

#ifdef CONFIG_XR_FBT
/*
 * If @p is SCHED_RR only because xr_fbt lent it RT (nr7), store the policy it
 * had before in @policy and return true.  Its nice value is still in
 * static_prio.  May sleep.
 */
bool xr_fbt_borrowed_rt(struct task_struct *p, int *policy);
#else
static inline bool xr_fbt_borrowed_rt(struct task_struct *p, int *policy)
{
	return false;
}
#endif

#endif /* _LINUX_XR_FBT_H */
