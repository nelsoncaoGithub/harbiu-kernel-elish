/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Cold-start wakeup window (sheng metis: set_cold_start_app_tgid/in_coldstart).
 *
 * An app cold start (xr_fbt nr7 with qos & 0xC0) opens a window of at most
 * 4 s for one process.  Inside it RT wakeup placement favours the app main
 * thread (prime CPU) and keeps other RT threads off the main thread's CPU.
 */
#ifndef _LINUX_COLDSTART_H
#define _LINUX_COLDSTART_H

#include <linux/types.h>

struct task_struct;

/* /sys/module/metis/parameters/{metis_wakeup_enable,metis_rtg_wakeup_enable} */
extern int metis_wakeup_enable;
extern int metis_rtg_wakeup_enable;

/*
 * tid > 0: open the window for tid's process (0), or 1 if one is already
 * open (not refreshed, as sheng); tid == 0: close it; tid < 0: -EINVAL;
 * -ESRCH if tid is gone/kernel thread.
 */
int set_cold_start_app_tgid(int tid);
/* tgid of the app in cold start, 0 when no window / expired / feature off */
int cold_start_ui_tgid(void);
bool in_coldstart(void);
/* sched_exit(): window dies with the main thread */
void coldstart_task_exit(struct task_struct *p);

#endif
