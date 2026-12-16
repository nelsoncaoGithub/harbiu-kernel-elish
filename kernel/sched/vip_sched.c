// SPDX-License-Identifier: GPL-2.0
/* vip_sched: runtime switches only, see include/linux/vip_sched.h and fair.c */
#include <linux/kernel.h>
#include <linux/vip_sched.h>

DEFINE_STATIC_KEY_FALSE(vip_sched_key);
/* sheng has no such parameter: defaults are our own choice [inferred] */
int metis_vip_sched_enable = 1;
int metis_vip_sched_budget_pct = 60;
/* sheng metis mi_check_preempt_tick: 2ms (0x1e8480 ns) */
int metis_vip_sched_tick_wait_us = 2000;
int metis_vip_sched_max_nr = VIP_SCHED_NR_MAX;

void vip_sched_key_update(void)
{
	if (READ_ONCE(metis_vip_sched_enable)) {
		if (!static_key_enabled(&vip_sched_key.key))
			static_branch_enable(&vip_sched_key);
	} else if (static_key_enabled(&vip_sched_key.key)) {
		static_branch_disable(&vip_sched_key);
	}
}
