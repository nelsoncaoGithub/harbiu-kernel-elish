/* SPDX-License-Identifier: GPL-2.0 */
/*
 * vip_link: binder / lock VIP inheritance (sheng metis "link" + game_link).
 *
 * One level, no recursion, time limited: a base-VIP waiter marks the lock
 * owner / binder server thread with an inherited (link) VIP that expires after
 * a short TTL. Link VIP is consumed by game_vip_task() (CPU selection; with CONFIG_MI_VIP_SCHED and metis.vip_link_preempt=1 also
 * pick/preempt priority via vip_sched).
 * All hooks are guarded by vip_link_key: when both metis.vip_link_enable and
 * metis.mi_link_enable are 0 the cost is one patched-out branch.
 */
#ifndef _LINUX_VIP_LINK_H
#define _LINUX_VIP_LINK_H

#include <linux/sched.h>
#include <linux/jump_label.h>

#ifdef CONFIG_MI_VIP_LINK

#define VIP_LINK_TTL_BINDER_MS	100
#define VIP_LINK_TTL_LOCK_MS	20

DECLARE_STATIC_KEY_FALSE(vip_link_key);
extern int metis_vip_link_preempt;

/* called by the metis parameter setters after the value was stored */
void vip_link_key_update(void);

/* caller must hold rcu_read_lock() if @owner was read without a reference */
void __vip_link_lock_wait(struct task_struct *owner);
void __vip_link_release(void);
bool __vip_link_waiter_ok(struct task_struct *w);
void __vip_link_binder_set(struct task_struct *task);

/* waiter (current) starts to sleep on a lock owned by @owner (may be NULL) */
static inline void vip_link_lock_wait(struct task_struct *owner)
{
	if (static_branch_unlikely(&vip_link_key))
		__vip_link_lock_wait(owner);
}

/* lock owner (current) releases a contended lock */
static inline void vip_link_release(void)
{
	if (static_branch_unlikely(&vip_link_key))
		__vip_link_release();
}

/* sender context (current), t->flags known: should the server be linked? */
static inline bool vip_link_binder_classify(bool oneway, bool reply)
{
	if (!static_branch_unlikely(&vip_link_key) || oneway || reply)
		return false;
	return __vip_link_waiter_ok(current);
}

static inline void vip_link_binder_set(struct task_struct *task, bool want)
{
	if (want && static_branch_unlikely(&vip_link_key))
		__vip_link_binder_set(task);
}

#else /* !CONFIG_MI_VIP_LINK */

static inline void vip_link_lock_wait(struct task_struct *owner) {}
static inline void vip_link_release(void) {}
static inline bool vip_link_binder_classify(bool oneway, bool reply)
{
	return false;
}
static inline void vip_link_binder_set(struct task_struct *task, bool want) {}

#endif
#endif /* _LINUX_VIP_LINK_H */
