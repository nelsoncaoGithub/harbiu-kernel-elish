// SPDX-License-Identifier: GPL-2.0
/*
 * xr_fbt v2 - /dev/xr_fbt QoS 接口（官方 xr_qi qi_set_qos 一族）的 4.19 适配实现
 *
 * 目标内核：Linux 4.19.325（elish），arm64，SMP，PREEMPT，WALT，
 *           UCLAMP_TASK=y（sheng-k 系列已移植），无 vendor hooks。built-in 驱动（不是模块）。
 *
 * 规格来源（冲突时以报告为准）：
 *   分析报告/31-libxqos协议规格.md   §3 ioctl 表、§3.2 返回值、§5 效果、§6 驱动规格、§6.4 安全检查
 *   分析报告/30-官方桌面流畅通道清单.md §1 官方 perf_actuator.ko 的 xr_fbt 分发器
 *   分析报告/32-xr_fbt_v2代码审查.md   M1、S1、S3–S6 的修复
 *
 * 注释里的标记：
 *   [官方]   与官方 perf_actuator / xr_qi / xr_qs 行为一致（报告里标【确认】的部分）
 *   [适配]   4.19 上为实现同一行为而做的改写
 *   [保守]   官方细节不明，或官方机制在 4.19 不存在，采取的保守处理
 *   [加固]   官方没有、为防止非特权应用滥用而增加的限制（报告 32）
 *
 * 与 v1（D:\xr_fbt\xr_fbt.c）的关系：v1 的 nr=12 SET_MIN 语义已整体删除。
 * 官方分发器对 nr>=12 一律返回 -ERANGE（报告 30 §1.2）。K9 起 [增强]：新增
 * 模块参数 nr12_enable（默认 1），在 0x4018780C 上重新实现桌面引擎的
 * UclampCpuBoost 私有通道（报告 73 §5），语义与 v1 不同：抬升 uclamp.min，
 * 带归属、到期和 ADPF 共存规则，详见 "nr12" 一节。nr12_enable=0 即官方行为。
 */

#define pr_fmt(fmt) "xr_fbt: " fmt

#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/types.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/ioctl.h>
#include <linux/uaccess.h>
#include <linux/compat.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <linux/atomic.h>
#include <linux/rcupdate.h>
#include <linux/pid.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/cred.h>
#include <linux/uidgid.h>
#include <linux/coldstart.h>
#include <linux/printk.h>
#include <linux/pkg_stat.h>	/* migt_set/clear_xr_vip */
#include <linux/xr_fbt.h>
#include <linux/string.h>	/* memset；kstrtoint、clamp 在 4.19 的 linux/kernel.h */

/* ------------------------------------------------------------------------ */
/* 协议常量（报告 31 §3、§6.1）                                              */
/* ------------------------------------------------------------------------ */

/* 8 字节请求体；arm64 与 arm32 布局相同，compat 直接复用（报告 31 §3） */
struct xr_qos_req {
	__u32 qos;	/* nr7: qos_mask；nr8/9: 出参；nr11: enable（库固定写 1） */
	__s32 tid;	/* nr7/9/11: tid；nr8: pid（须为线程组组长） */
};

#define XR_FBT_MAGIC		'x'	/* 0x78 */
#define XR_FBT_NR_LIMIT		12	/* [官方] nr >= 12 -> -ERANGE */

#define XR_SET_TID_QOS_EXT	_IOW(XR_FBT_MAGIC, 7, struct xr_qos_req)	/* 0x40087807 */
#define XR_GET_PID_QOS_EXT	_IOWR(XR_FBT_MAGIC, 8, struct xr_qos_req)	/* 0xC0087808 */
#define XR_GET_TID_QOS_EXT	_IOWR(XR_FBT_MAGIC, 9, struct xr_qos_req)	/* 0xC0087809 */
#define XR_SET_ASYNC_BINDER	_IOW(XR_FBT_MAGIC, 11, struct xr_qos_req)	/* 0x4008780B */

/* qos_mask 位域（报告 31 §3.1） */
#define QOS_LVL(m)		((m) & 0xFu)		/* 0=复位，库只发 0、3..10 */
#define QOS_SCHED(m)		(((m) >> 4) & 0x3u)	/* 0 NORMAL，1 RT，2 VIP */
#define QOS_FLAGS(m)		((m) & 0xC0u)		/* 冷启动标记（报告 61 §1），见 xr_coldstart_note */
#define QOS_LVL_LIMIT		11			/* [官方] 内核只拒绝 level >= 11 */
#define QOS_SCHED_RT		1
#define QOS_SCHED_VIP		2
#define QOS_SCHED_INVALID	3	/* [官方] sheng nr7 对 schedType==3 返回 -EINVAL */
#define QOS_LVL_ACT_MIN		6	/* [官方] sheng：level 6..10 才触发 RT/VIP */
#define QOS_LVL_ACT_MAX		10

/*
 * [官方] xr_qs：level 9 + RT 时 rt_priority = 99 - g_ui_prio/g_render_prio，
 * 官方默认 98，即 rt_priority 1。
 * [保守] level 7/8/10 的官方 prio 来源（qi +0x98/+0xa0 字段）不明，统一用 1。
 */
#define XR_RT_PRIO		1

#define XR_TBL_SIZE		1024			/* 跟踪表固定上限 */
#define XR_ENT_PER_UID		64			/* [加固] 非特权 uid 最多占用的条目数（S1） */
#define XR_RT_PER_UID_MIN	1
#define XR_RT_PER_UID_MAX	64
#define XR_GC_PERIOD		(5 * HZ)		/* 死线程条目回收周期 */

#define AID_ROOT		0
#define AID_SYSTEM		1000

/* ------------------------------------------------------------------------ */
/* 模块参数与计数器                                                          */
/* ------------------------------------------------------------------------ */

/*
 * qos_rt：总开关，默认 1（官方 QoS 开启；写 0 回到只存储）。
 *   0：nr7 只校验并存储 qos_mask，返回 0，不改任何调度属性。
 *      对应官方 xr_qs 的 sched_enable==0（xr_qi 照常存储，xr_qs 不做事）。
 *   1：按 §5 的规则对 level 6..10 + RT 的线程设置 SCHED_RR rt_priority 1
 *      （v3 起与 sheng 对齐：区间由 7..10 放宽为 6..10）。
 * 1 -> 0 时，立即把本驱动设置过 RT 的线程全部恢复（回滚开关，非官方行为，
 * 官方没有运行时回滚的需求；这里为了上线实测能一键撤销）。
 *
 * rt_per_uid_max：[加固] 非特权调用者（uid 不是 0/1000）以同一 uid 名义
 * 持有的本驱动 RT 线程数上限，默认 4，范围 1..64，越界写入时夹到范围内。
 * 超限的请求只存储、不改调度、返回 0（与 qos_rt=0 一样静默，避免 libxqos
 * 刷日志）。调小上限不会撤销已有的 RT，只影响之后的请求。
 */
static int qos_rt = 1;	/* official QoS feature on; 0 = store only */
/*
 * qos_vip：VIP 开关，默认 1（报告 44 §2.12.1）。
 *   1：nr7 level 6..10 + schedType=2（VIP）时给线程置 migt 的 xr_vip 字段(XR_VIP_SRC_FBT)，
 *      让 game_vip_task() 认它（fair.c 选核：中核起选、空闲核优先）。
 *   0：VIP 分支退回 v2 的"只存储"行为。1 -> 0 时立即清掉本驱动置过的全部 VIP 位。
 * 与 qos_rt 相互独立。
 */
static int qos_vip = 1;
static int rt_per_uid_max = 4;
static int vip_per_uid_max = 16;	/* [加固] 非特权 uid 的 VIP 线程数上限，默认 16 */
static int debug;
static bool xr_inited;	/* init 完成后才允许 qos_rt 回调去碰跟踪表 */

static atomic_t c_set = ATOMIC_INIT(0);		/* nr7 调用次数 */
static atomic_t c_rt_set = ATOMIC_INIT(0);	/* 实际设置 RT 的次数 */
static atomic_t c_rt_clr = ATOMIC_INIT(0);	/* 撤销本驱动 RT 记录的次数 */
static atomic_t c_rt_foreign = ATOMIC_INIT(0);	/* 目标已是别人的 RT/DL，或已被别人改过 */
static atomic_t c_rt_err = ATOMIC_INIT(0);	/* sched_setscheduler_nocheck 失败 */
static atomic_t c_vip = ATOMIC_INIT(0);		/* 实际置 VIP 位的次数（新增置位或换线程） */
static atomic_t c_vip_capped = ATOMIC_INIT(0);	/* 超过 vip_per_uid_max，只存储 */
static atomic_t c_vip_clr = ATOMIC_INIT(0);	/* 撤销本驱动 VIP 记录的次数 */
static atomic_t c_rt_capped = ATOMIC_INIT(0);	/* 超过 rt_per_uid_max，只存储 */
static atomic_t c_store_only = ATOMIC_INIT(0);	/* nr7 只存储、未改调度 */
static atomic_t c_reject = ATOMIC_INIT(0);	/* 参数/权限/拷贝校验失败 */
static atomic_t c_srch = ATOMIC_INIT(0);	/* 目标线程不存在 */
static atomic_t c_full = ATOMIC_INIT(0);	/* 全表满 */
static atomic_t c_full_uid = ATOMIC_INIT(0);	/* 单 uid 条目配额满 */
static atomic_t c_get = ATOMIC_INIT(0);		/* nr8 + nr9 */
static atomic_t c_async = ATOMIC_INIT(0);	/* nr11 */
static atomic_t c_other = ATOMIC_INIT(0);	/* 'x' 且 nr<12 但不是 7/8/9/11 的完整 cmd */
static atomic_t c_erange = ATOMIC_INIT(0);	/* nr >= 12 */
static atomic_t c_cold = ATOMIC_INIT(0);	/* 带 0xC0 的 nr7（冷启动标记）个数 */
static atomic_t c_cold_open = ATOMIC_INIT(0);	/* 其中真正开了窗口的次数 */
static atomic_t c_tracked = ATOMIC_INIT(0);	/* 当前表内条目数（仅在 xr_lock 下修改） */

static int xr_cnt_get(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read((atomic_t *)kp->arg));
}

/* 计数器只读；内核命令行也不允许写（parse_args 会直接调 ->set） */
static int xr_cnt_set(const char *val, const struct kernel_param *kp)
{
	return -EPERM;
}

static const struct kernel_param_ops xr_cnt_ops = {
	.set = xr_cnt_set,
	.get = xr_cnt_get,
};

module_param_cb(cnt_set, &xr_cnt_ops, &c_set, 0444);
module_param_cb(cnt_rt_set, &xr_cnt_ops, &c_rt_set, 0444);
module_param_cb(cnt_rt_clr, &xr_cnt_ops, &c_rt_clr, 0444);
module_param_cb(cnt_rt_foreign, &xr_cnt_ops, &c_rt_foreign, 0444);
module_param_cb(cnt_rt_err, &xr_cnt_ops, &c_rt_err, 0444);
module_param_cb(cnt_vip, &xr_cnt_ops, &c_vip, 0444);
module_param_cb(cnt_vip_capped, &xr_cnt_ops, &c_vip_capped, 0444);
module_param_cb(cnt_vip_clr, &xr_cnt_ops, &c_vip_clr, 0444);
module_param_cb(cnt_rt_capped, &xr_cnt_ops, &c_rt_capped, 0444);
module_param_cb(cnt_store_only, &xr_cnt_ops, &c_store_only, 0444);
module_param_cb(cnt_reject, &xr_cnt_ops, &c_reject, 0444);
module_param_cb(cnt_srch, &xr_cnt_ops, &c_srch, 0444);
module_param_cb(cnt_full, &xr_cnt_ops, &c_full, 0444);
module_param_cb(cnt_full_uid, &xr_cnt_ops, &c_full_uid, 0444);
module_param_cb(cnt_cold, &xr_cnt_ops, &c_cold, 0444);
module_param_cb(cnt_cold_open, &xr_cnt_ops, &c_cold_open, 0444);
module_param_cb(cnt_get, &xr_cnt_ops, &c_get, 0444);
module_param_cb(cnt_async, &xr_cnt_ops, &c_async, 0444);
module_param_cb(cnt_other_ioctl, &xr_cnt_ops, &c_other, 0444);
module_param_cb(cnt_erange, &xr_cnt_ops, &c_erange, 0444);
module_param_cb(cnt_tracked, &xr_cnt_ops, &c_tracked, 0444);

module_param(debug, int, 0644);
MODULE_PARM_DESC(debug, "1: ratelimited log line per nr7 call (default 0)");

static int xr_rt_per_uid_set(const char *val, const struct kernel_param *kp)
{
	int v;
	int ret;

	ret = kstrtoint(val, 0, &v);
	if (ret)
		return ret;
	v = clamp(v, XR_RT_PER_UID_MIN, XR_RT_PER_UID_MAX);
	WRITE_ONCE(rt_per_uid_max, v);
	return 0;
}

static const struct kernel_param_ops xr_rt_per_uid_ops = {
	.set = xr_rt_per_uid_set,
	.get = param_get_int,
};
static int xr_vip_per_uid_set(const char *val, const struct kernel_param *kp)
{
	int v;
	int ret;

	ret = kstrtoint(val, 0, &v);
	if (ret)
		return ret;
	WRITE_ONCE(vip_per_uid_max, clamp(v, 1, XR_RT_PER_UID_MAX));
	return 0;
}

static const struct kernel_param_ops xr_vip_per_uid_ops = {
	.set = xr_vip_per_uid_set,
	.get = param_get_int,
};
module_param_cb(vip_per_uid_max, &xr_vip_per_uid_ops, &vip_per_uid_max, 0644);
MODULE_PARM_DESC(vip_per_uid_max, "max driver-set VIP threads per unprivileged uid, 1..64 (default 16)");
module_param_cb(rt_per_uid_max, &xr_rt_per_uid_ops, &rt_per_uid_max, 0644);
MODULE_PARM_DESC(rt_per_uid_max, "max driver-set RT threads per unprivileged uid, 1..64 (default 4)");

/* ------------------------------------------------------------------------ */
/* 跟踪表                                                                    */
/* ------------------------------------------------------------------------ */

/*
 * 每条对应一个线程。用 struct pid（get_pid 持有引用）而不是 tid 数字做键：
 * tid 数字会被复用，struct pid 不会——新线程拿到同一个数字时是另一个
 * struct pid，因此旧条目不会误伤新线程。
 *
 * own_rt 期间另外持有被设置 RT 的那个 task_struct 的引用（task）。恢复、
 * 存活判断都针对这个 task，而不是 pid 当前映射到的 task。原因（S5，已对照
 * 4.19 fs/exec.c:1165-1170 de_thread 核实）：非组长线程 T exec 时，T 改用
 * 组长的 struct pid，T 原来的 struct pid 不再关联任何 task，而组长的 pid
 * 改为指向 T。只按 pid 判断会出现两种错误：T 原条目被 GC 当作死线程丢弃，
 * RT 遗留在 T 上；组长原条目会被当成 T 的条目。
 *
 * 配额（[加固]，报告 32 M1/S1）不维护单独的计数器，而是每次从表的当前状态
 * 现算（线性扫描 1024 项，持锁）。这样计数与 own_rt/app_ent 状态天然一致，
 * 在设置、复位、qos_rt 回写 0、线程退出回收、level 变化撤销、exec 遗留等
 * 任何路径上都不会漂移。
 *
 * [适配] 官方把 qos 存在 task_struct 扩展字段（static_qos）里，随线程消亡；
 * 4.19 没有 vendor 扩展字段，所以用外部表 + 周期回收来模拟同一生命周期。
 */
struct xr_ent {
	struct pid *pid;		/* PIDTYPE_PID；NULL 表示空槽 */
	struct pid *tgid;		/* PIDTYPE_TGID，用于 nr8 按进程汇总 */
	struct task_struct *task;	/* own_rt 时持有引用：被设 RT 的线程；否则 NULL */
	struct task_struct *vtask;	/* 非 NULL = 本驱动给它置了 xr_vip 字段(XR_VIP_SRC_FBT)，持有引用 */
	kuid_t uid;			/* 新建条目时目标线程的 uid，用于配额 */
	u32 qos;			/* 最近一次 nr7 写入的完整 qos_mask */
	int saved_policy;		/* own_rt 时：设 RT 前的 policy（NORMAL/BATCH/IDLE） */
	u8 saved_rof;			/* own_rt 时：设 RT 前的 sched_reset_on_fork */
	u8 own_rt;			/* 1 = RT 是本驱动设置的 */
	u8 vip_app;			/* vtask 由非特权调用者触发：计入 vip_per_uid_max */
	u8 rt_app;			/* own_rt 且由非特权调用者触发：计入 rt_per_uid_max */
	u8 app_ent;			/* 条目由非特权调用者新建：计入 XR_ENT_PER_UID */
	u8 async;			/* nr11 标志，只存储 */
};

static struct xr_ent xr_tbl[XR_TBL_SIZE];	/* 静态数组，不占内核栈 */
static DEFINE_MUTEX(xr_lock);			/* 保护 xr_tbl；只在进程上下文使用 */

static void xr_gc_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(xr_gc_work, xr_gc_fn);

static bool xr_uid_privileged(kuid_t u)
{
	return uid_eq(u, KUIDT_INIT(AID_ROOT)) || uid_eq(u, KUIDT_INIT(AID_SYSTEM));
}

/* 调用方持有 xr_lock */
static struct xr_ent *xr_ent_find(struct pid *pid)
{
	int i;

	for (i = 0; i < XR_TBL_SIZE; i++)
		if (xr_tbl[i].pid == pid)
			return &xr_tbl[i];
	return NULL;
}

/* 调用方持有 xr_lock：该 uid 名下由非特权调用者新建的条目数 */
static int xr_app_ent_count(kuid_t u)
{
	int i;
	int n = 0;

	for (i = 0; i < XR_TBL_SIZE; i++)
		if (xr_tbl[i].pid && xr_tbl[i].app_ent && uid_eq(xr_tbl[i].uid, u))
			n++;
	return n;
}

/* 调用方持有 xr_lock：该 uid 名下由非特权调用者触发的 VIP 线程数 */
static int xr_app_vip_count(kuid_t u)
{
	int i;
	int n = 0;

	for (i = 0; i < XR_TBL_SIZE; i++)
		if (xr_tbl[i].pid && xr_tbl[i].vtask && xr_tbl[i].vip_app &&
		    uid_eq(xr_tbl[i].uid, u))
			n++;
	return n;
}

/* 调用方持有 xr_lock：该 uid 名下由非特权调用者触发的本驱动 RT 线程数 */
static int xr_app_rt_count(kuid_t u)
{
	int i;
	int n = 0;

	for (i = 0; i < XR_TBL_SIZE; i++)
		if (xr_tbl[i].pid && xr_tbl[i].own_rt && xr_tbl[i].rt_app &&
		    uid_eq(xr_tbl[i].uid, u))
			n++;
	return n;
}

/*
 * 调用方持有 xr_lock。成功时接管 *pid、*tgid 两个引用（置 NULL 表示已接管），
 * 返回 0；失败返回 -ENOSPC，引用仍归调用方。
 * app=true 表示调用者非特权，此时受 XR_ENT_PER_UID 配额约束（S1）。
 */
static int xr_ent_alloc(struct pid **pid, struct pid **tgid, kuid_t uid,
			bool app, struct xr_ent **out)
{
	int i;
	struct xr_ent *e;

	if (app && xr_app_ent_count(uid) >= XR_ENT_PER_UID) {
		atomic_inc(&c_full_uid);
		return -ENOSPC;
	}

	for (i = 0; i < XR_TBL_SIZE; i++) {
		e = &xr_tbl[i];
		if (e->pid)
			continue;
		memset(e, 0, sizeof(*e));
		e->pid = *pid;
		e->tgid = *tgid;
		e->uid = uid;
		e->app_ent = app;
		*pid = NULL;
		*tgid = NULL;
		atomic_inc(&c_tracked);
		/* 已在排队则不变；表非空期间 GC 会自行续期 */
		schedule_delayed_work(&xr_gc_work, XR_GC_PERIOD);
		*out = e;
		return 0;
	}
	atomic_inc(&c_full);
	return -ENOSPC;
}

/* ------------------------------------------------------------------------ */
/* 调度动作（只在持 xr_lock、不持任何自旋锁的进程上下文调用）                */
/* ------------------------------------------------------------------------ */

static bool xr_policy_is_rt_or_dl(int policy)
{
	return policy == SCHED_FIFO || policy == SCHED_RR ||
	       policy == SCHED_DEADLINE;
}

/* 线程仍是本驱动设置时的状态：RR + rt_priority 1 + reset_on_fork（S4） */
static bool xr_task_still_ours(struct task_struct *p)
{
	return READ_ONCE(p->policy) == SCHED_RR &&
	       READ_ONCE(p->rt_priority) == XR_RT_PRIO &&
	       p->sched_reset_on_fork;
}

static bool xr_task_gone(struct task_struct *p)
{
	return READ_ONCE(p->exit_state) || (READ_ONCE(p->flags) & PF_EXITING);
}

/*
 * 撤销 own_rt 记录；若线程还活着且仍是本驱动设的状态，就恢复原 policy。
 * [官方] xr_qs restore_qos_sched：恢复保存的 policy/prio。
 * [保守] 只恢复本驱动设置过的线程（e->task）；若当前已不是
 *   "SCHED_RR + rt_priority 1 + reset_on_fork"，说明之后有别人改过它，不动。
 * 这是清除 own_rt 的唯一入口（xr_ent_free 也经由这里），保证 task 引用与
 * own_rt 同进同出。
 */
static void xr_restore(struct xr_ent *e)
{
	struct sched_param sp = { .sched_priority = 0 };
	struct task_struct *p = e->task;
	int policy;

	if (!e->own_rt)
		return;
	atomic_inc(&c_rt_clr);

	if (p && !xr_task_gone(p)) {
		if (xr_task_still_ours(p)) {
			policy = e->saved_policy;
			if (e->saved_rof)
				policy |= SCHED_RESET_ON_FORK;
			if (sched_setscheduler_nocheck(p, policy, &sp))
				atomic_inc(&c_rt_err);
		} else {
			atomic_inc(&c_rt_foreign);
		}
	}

	e->own_rt = 0;
	e->rt_app = 0;
	e->task = NULL;
	if (p)
		put_task_struct(p);
}

/*
 * 撤销 VIP 记录：清掉 vtask 上的 xr_vip 字段(XR_VIP_SRC_FBT)并放引用。
 * 按 task_struct（而不是 pid 当前映射的 task）清，理由同 xr_restore（S5）：
 * 线程 exec 后 pid 映射变了，位仍在原 task_struct 上。线程已退出时清位无害
 * （task_struct 被我们持有的引用钉住），所以不需要先判断存活。
 * 这是清除 vtask 的唯一入口（xr_ent_free 也经由这里）。
 */
static void xr_vip_clear(struct xr_ent *e)
{
	struct task_struct *p = e->vtask;

	if (!p)
		return;
	migt_clear_xr_vip(p, XR_VIP_SRC_FBT);
	e->vtask = NULL;
	e->vip_app = 0;
	atomic_inc(&c_vip_clr);
	put_task_struct(p);
}

/*
 * [官方] sheng nr7 第 10 步：level 6..10 + schedType=2 -> set_vip_task_common
 * （metis bit17，"调度优先 VIP"），不改 policy/prio。
 * [适配] 4.19 没有 metis：置 migt 的 xr_vip 字段(XR_VIP_SRC_FBT)（pkg_stat.h），
 *   game_vip_task() 开头认这一位，不受 migt_enable() 影响。不调用
 *   mi_vip_task_req()：它最长 60 s、游戏模式下被忽略、还会污染 mi_dynamic_vip_num。
 * 幂等：同一线程重复下发时重新置位一次（位被别的 migt 路径误清时能自愈）。
 */
static void xr_apply_vip(struct xr_ent *e, struct task_struct *p, bool app)
{
	if (e->vtask && e->vtask != p)
		xr_vip_clear(e);	/* S5：pid 已因 exec 换了 task */

	if (!e->vtask) {
		if (app && xr_app_vip_count(e->uid) >= READ_ONCE(vip_per_uid_max)) {
			atomic_inc(&c_vip_capped);	/* 只存储 */
			return;
		}
		get_task_struct(p);
		e->vip_app = app;
		e->vtask = p;
		atomic_inc(&c_vip);
	}
	migt_set_xr_vip(p, XR_VIP_SRC_FBT);
}

/*
 * [官方] xr_qs qos_set_callback：level 9/7/8/10 + RT。
 *   第一次时保存原 policy/prio，设 SCHED_RR|SCHED_RESET_ON_FORK，
 *   rt_priority = 1；只在"比当前更高"时才设（目标原本就是 RT 时不降不改）。
 * [保守] 目标当前已是 FIFO/RR/DEADLINE 且不是本驱动设的：完全不动。
 * [适配] nice 保留：4.19 的 _sched_setscheduler() 用 PRIO_TO_NICE(static_prio)
 *   填 sched_nice，__setscheduler_params() 只在 fair_policy 时写 static_prio
 *   （kernel/sched/core.c:5329-5346、5005-5027 已核对）。nocheck 版本 user=false，
 *   不受 RLIMIT_RTPRIO / RT_GROUP_SCHED 约束。
 * [加固] app=true（调用者非特权）时受 rt_per_uid_max 约束，超限只存储（M1）。
 */
static int xr_apply_rt(struct xr_ent *e, struct task_struct *p, bool app)
{
	struct sched_param sp = { .sched_priority = XR_RT_PRIO };
	int policy;
	int ret;

	if (e->own_rt) {
		/* 幂等：仍是本驱动设在这个线程上的 RT */
		if (e->task == p && xr_task_still_ours(p))
			return 0;
		/*
		 * S3：被别人改过（例如框架把它改回 NORMAL），或 S5：pid 已因 exec
		 * 换成另一个 task。先撤销旧记录（必要时恢复旧 task），再按当前状态
		 * 重新判定。
		 */
		xr_restore(e);
	}

	policy = READ_ONCE(p->policy);
	if (xr_policy_is_rt_or_dl(policy)) {
		atomic_inc(&c_rt_foreign);
		return 0;
	}

	if (app && xr_app_rt_count(e->uid) >= READ_ONCE(rt_per_uid_max)) {
		atomic_inc(&c_rt_capped);
		return 0;
	}

	e->saved_policy = policy;
	e->saved_rof = p->sched_reset_on_fork;

	ret = sched_setscheduler_nocheck(p, SCHED_RR | SCHED_RESET_ON_FORK, &sp);
	if (ret) {
		atomic_inc(&c_rt_err);
		return ret;
	}
	get_task_struct(p);
	e->task = p;
	e->own_rt = 1;
	e->rt_app = app;
	atomic_inc(&c_rt_set);
	return 0;
}

/*
 * p 当前的 RR 是否是本驱动借给它的；是则由 *policy 带回借之前的 policy。
 * 供 binder_open() 用：进程默认优先级是长期值，不能记成临时借来的 RT，否则
 * 该进程所有空闲 binder 线程都会常驻 RR。设置 RT 与记录 own_rt 在同一次持锁
 * 内完成，所以这里不会看到"已是 RR 但还没登记"的中间状态。
 */
bool xr_fbt_borrowed_rt(struct task_struct *p, int *policy)
{
	bool ret = false;
	int i;

	if (!xr_task_still_ours(p))
		return false;

	mutex_lock(&xr_lock);
	for (i = 0; i < XR_TBL_SIZE; i++) {
		struct xr_ent *e = &xr_tbl[i];

		if (e->own_rt && e->task == p) {
			ret = xr_task_still_ours(p);
			if (ret)
				*policy = e->saved_policy;
			break;
		}
	}
	mutex_unlock(&xr_lock);
	return ret;
}

/* 调用方持有 xr_lock；不恢复调度（需要恢复的调用方先调 xr_restore） */
static void xr_ent_free(struct xr_ent *e)
{
	xr_vip_clear(e);	/* 先清位再放 pid；无 vtask 时是空操作 */
	if (e->own_rt) {
		/* 防御：正常路径不会走到这里；只放引用，不改调度 */
		put_task_struct(e->task);
		atomic_inc(&c_rt_clr);
	}
	put_pid(e->pid);
	put_pid(e->tgid);
	memset(e, 0, sizeof(*e));
	atomic_dec(&c_tracked);
}

/*
 * rt=true：恢复所有 own_rt 线程；vip=true：清所有 VIP 位；
 * drop=true 时顺带清空整张表（exit 用，此时 rt、vip 都应为 true）。
 */
static void xr_release_all(bool rt, bool vip, bool drop)
{
	struct xr_ent *e;
	int i;

	mutex_lock(&xr_lock);
	for (i = 0; i < XR_TBL_SIZE; i++) {
		e = &xr_tbl[i];
		if (!e->pid)
			continue;
		if (rt)
			xr_restore(e);
		if (vip)
			xr_vip_clear(e);
		if (drop)
			xr_ent_free(e);
	}
	mutex_unlock(&xr_lock);
}

/* ------------------------------------------------------------------------ */
/* 周期回收                                                                  */
/* ------------------------------------------------------------------------ */

/*
 * [适配] 官方 qos 存在 task_struct 里，线程退出即消失；这里每 5 秒扫一次：
 *   - own_rt 且 pid 当前映射的 task 不再是我们设 RT 的那个 task（线程已死，
 *     或因 exec 换了 pid，S5）：xr_restore。死线程只放引用；exec 后仍存活
 *     的线程若仍是本驱动设的状态，则恢复原 policy，不让 RT 遗留。
 *   - vtask 同理：线程已死或 exec 换了 pid，清 xr_vip 字段(XR_VIP_SRC_FBT)并放引用。
 *   - pid 已无 task：释放条目。
 * 表空时不再重排，下一次新增条目时由 xr_ent_alloc 重新排队。
 */
static void xr_gc_fn(struct work_struct *work)
{
	struct xr_ent *e;
	struct task_struct *cur;
	bool more;
	int i;

	mutex_lock(&xr_lock);
	for (i = 0; i < XR_TBL_SIZE; i++) {
		e = &xr_tbl[i];
		if (!e->pid)
			continue;
		rcu_read_lock();
		cur = pid_task(e->pid, PIDTYPE_PID);	/* 只做指针比较，不解引用 */
		rcu_read_unlock();
		if (e->own_rt && (cur != e->task || xr_task_gone(e->task)))
			xr_restore(e);
		if (e->vtask && (cur != e->vtask || xr_task_gone(e->vtask)))
			xr_vip_clear(e);
		if (!cur)
			xr_ent_free(e);
	}
	more = atomic_read(&c_tracked) > 0;
	mutex_unlock(&xr_lock);

	if (more)
		schedule_delayed_work(&xr_gc_work, XR_GC_PERIOD);
}

/* ------------------------------------------------------------------------ */
/* qos_rt 开关                                                                */
/* ------------------------------------------------------------------------ */

static int xr_qos_rt_set(const char *val, const struct kernel_param *kp)
{
	int v;
	int ret;

	ret = kstrtoint(val, 0, &v);
	if (ret)
		return ret;
	if (v != 0 && v != 1)
		return -EINVAL;

	WRITE_ONCE(qos_rt, v);
	/*
	 * 关闭时立即回滚。ioctl 在 xr_lock 内读取 qos_rt，这里先写值再取锁，
	 * 所以 restore_all 之后不会再有新的 RT 被设上。
	 * 命令行参数在 init 之前解析，那时表必为空，跳过。
	 */
	if (!v && READ_ONCE(xr_inited))
		xr_release_all(true, false, false);
	return 0;
}

static const struct kernel_param_ops xr_qos_rt_ops = {
	.set = xr_qos_rt_set,
	.get = param_get_int,
};
module_param_cb(qos_rt, &xr_qos_rt_ops, &qos_rt, 0644);
MODULE_PARM_DESC(qos_rt, "1: apply SCHED_RR prio 1 for nr7 level 6..10 + RT; 0: store only (default 1)");

static int xr_qos_vip_set(const char *val, const struct kernel_param *kp)
{
	int v;
	int ret;

	ret = kstrtoint(val, 0, &v);
	if (ret)
		return ret;
	if (v != 0 && v != 1)
		return -EINVAL;

	WRITE_ONCE(qos_vip, v);
	/* 同 qos_rt：先写值再取锁，restore 之后 ioctl 读到的已是 0，不会再置位 */
	if (!v && READ_ONCE(xr_inited))
		xr_release_all(false, true, false);
	return 0;
}

static const struct kernel_param_ops xr_qos_vip_ops = {
	.set = xr_qos_vip_set,
	.get = param_get_int,
};
module_param_cb(qos_vip, &xr_qos_vip_ops, &qos_vip, 0644);
MODULE_PARM_DESC(qos_vip, "1: set migt xr_vip for nr7 level 6..10 + VIP; 0: store only, clears existing (default 1)");

/* ------------------------------------------------------------------------ */
/* 目标解析与权限                                                            */
/* ------------------------------------------------------------------------ */

/*
 * [官方] tid 按调用者的 pid 命名空间解析（find_task_by_vpid）。
 * rcu_read_lock 只包住查找与 get_task_struct。
 */
static struct task_struct *xr_find_get_task(pid_t nr)
{
	struct task_struct *p;

	rcu_read_lock();
	p = find_task_by_vpid(nr);
	if (p)
		get_task_struct(p);
	rcu_read_unlock();
	return p;
}

/*
 * [官方] __qi_set_task_qos 0x654–0x694：调用者 uid 为 0 或 1000，或与目标
 * 线程同 uid，否则 -EINVAL。比较的是 cred->uid（报告 31 §6.4、§7-4），
 * 所以这里用真实 uid（current_uid / task_uid）。
 * [适配] 用 kuid_t + uid_eq 比较，不直接比整数。
 */
static bool xr_caller_may(struct task_struct *p)
{
	kuid_t me = current_uid();

	if (xr_uid_privileged(me))
		return true;
	return uid_eq(me, task_uid(p));
}

/*
 * 解析 tid 并做官方顺序的检查：tid<1 -> 找不到 -> cred -> 已退出。
 * [加固] 另外拒绝内核线程（PF_KTHREAD，S6）：用户态没有合法调用方以
 * 内核线程为目标。
 * [官方] 这几种情况官方都返回 -EINVAL（报告 31 §3.2），本驱动一致；
 * 计数器分开记，便于诊断。成功时 *out 持有 task 引用。
 */
static int xr_resolve(pid_t tid, struct task_struct **out)
{
	struct task_struct *p;

	if (tid < 1) {
		atomic_inc(&c_reject);
		return -EINVAL;
	}
	p = xr_find_get_task(tid);
	if (!p) {
		atomic_inc(&c_srch);
		return -EINVAL;
	}
	if ((p->flags & PF_KTHREAD) || !xr_caller_may(p) ||
	    (p->flags & PF_EXITING)) {
		put_task_struct(p);
		atomic_inc(&c_reject);
		return -EINVAL;
	}
	*out = p;
	return 0;
}

/* ------------------------------------------------------------------------ */
/* 冷启动窗口登记（qos & 0xC0），实现在 kernel/sched/coldstart.c              */
/* ------------------------------------------------------------------------ */

/* 开窗口的那个 tid；之后同一 tid 的无标记 nr7 关窗口（官方 rtg_cold_start_pid） */
static int xr_cold_tid;

/*
 * [官方] 对任意 level 先做这一步，再做参数校验（level>=11 也算）。
 * [加固] 官方连 uid 都不校验；这里保留 xr_caller_may（非特权调用者只能标自己
 * uid 的线程），其余顺序与官方一致。窗口内已有登记则不刷新（官方 already in
 * coldstart, skip），此时也不记 tid，避免别的线程的复位提前关掉别人的窗口。
 */
static void xr_coldstart_note(pid_t tid)
{
	struct task_struct *p;

	atomic_inc(&c_cold);
	if (tid < 1)
		return;
	p = xr_find_get_task(tid);
	if (!p)
		return;
	if (!(p->flags & PF_KTHREAD) && xr_caller_may(p) &&
	    !set_cold_start_app_tgid(tid)) {
		WRITE_ONCE(xr_cold_tid, tid);
		atomic_inc(&c_cold_open);
	}
	put_task_struct(p);
}

/* ------------------------------------------------------------------------ */
/* nr7 SET_TID_QOS_EXT                                                       */
/* ------------------------------------------------------------------------ */

/*
 * [官方] qi_set_qos -> __qi_set_task_qos -> qievent -> xr_qs：
 *   1. 存储完整 qos_mask（值没变时官方直接返回 0；本驱动的调度动作是幂等的，
 *      所以不单独短路——这样 qos_rt 由 0 改 1 后再次下发同值也能生效。
 *      后果：一个线程第一次因已是别人的 RT 而跳过，之后它降回 NORMAL，
 *      再收到同值时本驱动会给它设 RT，而官方不会）。
 *   2. level 0 -> RESET：restore_qos_sched。
 *   3. level 6..10 + RT -> RR rt_priority 1（v3：区间与 sheng 对齐，原为 7..10）。
 *   4. level 6..10 + VIP(schedType=2) -> 置 migt xr_vip（qos_vip=1 时）。
 *   5. UPDATE 到不需要 RT 的值（level<6，或 schedType!=1）-> 恢复原 policy；
 *      不再需要 VIP 的值 -> 清 VIP 位。
 *      [修正] 官方 RT->VIP 时只清了"已设 RT"标记却不恢复 policy，线程会一直停在
 *      SCHED_RR；这里先 xr_restore 把 policy 还原，再置 VIP，不照抄该缺陷。
 *   6. level 1..5、schedType 0：只存储。
 * [官方] sheng 内核侧：level>10 或 schedType==3 -> -EINVAL（v2 沿用 piano 只拒
 *   level>=11，并接受 schedType 3；v3 与 sheng 对齐）。
 * 不对齐的差异（保留 v2）：同类重复设置按新 level 更新而非静默忽略。
 */
static long xr_set_tid_qos(void __user *uarg)
{
	struct xr_qos_req req = { 0, 0 };	/* out_log 在拷贝失败时也会读 */
	struct task_struct *p = NULL;
	struct pid *pid = NULL;
	struct pid *tgid = NULL;
	struct xr_ent *e;
	kuid_t tuid;
	u32 lvl;
	bool want_rt;
	bool want_vip;
	bool did;
	bool app;
	long ret;

	atomic_inc(&c_set);

	if (copy_from_user(&req, uarg, sizeof(req))) {
		atomic_inc(&c_reject);
		ret = -EFAULT;
		goto out_log;
	}

	if (QOS_FLAGS(req.qos)) {
		xr_coldstart_note(req.tid);
	} else if (req.tid > 0 && req.tid == READ_ONCE(xr_cold_tid)) {
		WRITE_ONCE(xr_cold_tid, 0);
		set_cold_start_app_tgid(0);
	}

	lvl = QOS_LVL(req.qos);
	if (lvl >= QOS_LVL_LIMIT) {
		atomic_inc(&c_reject);
		ret = -EINVAL;
		goto out_log;
	}

	if (QOS_SCHED(req.qos) == QOS_SCHED_INVALID) {
		atomic_inc(&c_reject);
		ret = -EINVAL;
		goto out_log;
	}

	ret = xr_resolve(req.tid, &p);
	if (ret)
		goto out_log;

	pid = get_task_pid(p, PIDTYPE_PID);
	tgid = get_task_pid(p, PIDTYPE_TGID);
	if (!pid || !tgid) {		/* 已 detach：等同"task 已死" */
		atomic_inc(&c_reject);
		ret = -EINVAL;
		goto out_put;
	}

	want_rt = QOS_SCHED(req.qos) == QOS_SCHED_RT &&
		  lvl >= QOS_LVL_ACT_MIN && lvl <= QOS_LVL_ACT_MAX;
	want_vip = QOS_SCHED(req.qos) == QOS_SCHED_VIP &&
		   lvl >= QOS_LVL_ACT_MIN && lvl <= QOS_LVL_ACT_MAX;
	app = !xr_uid_privileged(current_uid());
	tuid = task_uid(p);

	mutex_lock(&xr_lock);
	e = xr_ent_find(pid);

	if (lvl == 0) {
		/* RESET：从不分配条目，表满、配额满都不影响复位 */
		ret = 0;
		if (!e) {
			atomic_inc(&c_store_only);
			goto out_unlock;
		}
		did = e->own_rt || e->vtask;
		xr_restore(e);		/* 无 own_rt 时是空操作 */
		xr_vip_clear(e);
		if (!did)
			atomic_inc(&c_store_only);
		e->qos = req.qos;	/* 低 4 位为 0；flags 位原样保留 */
		if (!e->qos && !e->async)
			xr_ent_free(e);
		goto out_unlock;
	}

	if (!e) {
		ret = xr_ent_alloc(&pid, &tgid, tuid, app, &e);
		if (ret)
			goto out_unlock;
	}
	e->qos = req.qos;

	/*
	 * RT 与 VIP 互斥。先撤销不再需要的一方（RT->VIP 时 xr_restore 还原 policy，
	 * 修正官方缺陷），再设需要的一方。qos_rt / qos_vip 在锁内读取，配合
	 * 参数回调"先写值、后取锁清理"的顺序，关闭后不会有新的设置漏进来。
	 */
	ret = 0;
	did = false;
	if (e->vtask && !(want_vip && READ_ONCE(qos_vip))) {
		xr_vip_clear(e);
		did = true;
	}
	if (want_rt && READ_ONCE(qos_rt)) {
		ret = xr_apply_rt(e, p, app);
		did = true;
	} else if (e->own_rt && !want_rt) {
		xr_restore(e);
		did = true;
	}
	if (want_vip && READ_ONCE(qos_vip)) {
		xr_apply_vip(e, p, app);
		did = true;
	}
	if (!did)
		atomic_inc(&c_store_only);

out_unlock:
	mutex_unlock(&xr_lock);
out_put:
	put_pid(pid);		/* 已被表接管时为 NULL，put_pid(NULL) 安全 */
	put_pid(tgid);
	put_task_struct(p);
out_log:
	if (READ_ONCE(debug))
		pr_info_ratelimited("nr7 caller=%d tid=%d qos=0x%x ret=%ld rt=%d vip=%d\n",
				    task_pid_nr(current), req.tid, req.qos, ret,
				    READ_ONCE(qos_rt), READ_ONCE(qos_vip));
	return ret;
}

/* ------------------------------------------------------------------------ */
/* nr8 GET_PID_QOS / nr9 GET_TID_QOS                                         */
/* ------------------------------------------------------------------------ */

/*
 * [官方] qi_get_qos_by_tid：读回线程的 qos_mask，没有则 0。
 * [官方] qi_get_qos_by_pid：pid 须为组长，否则 -EINVAL；返回进程级最大值。
 * [保守] 官方"进程级最大 level"的具体比较方式未逆向：这里按 level（低 4 位）
 *   取最大，level 相同再按整个 mask 数值取大，返回该线程的完整 mask。
 * [保守] 官方 get 是否做 uid 校验未逆向；这里与 nr7 相同。
 * 出参写回整个 8 字节结构，tid 字段保持调用方传入值。
 */
static long xr_get_qos(void __user *uarg, bool by_pid)
{
	struct xr_qos_req req;
	struct task_struct *p = NULL;
	struct pid *key;
	struct xr_ent *e;
	struct xr_ent *best = NULL;
	u32 out = 0;
	bool alive;
	int i;
	long ret;

	atomic_inc(&c_get);

	if (copy_from_user(&req, uarg, sizeof(req))) {
		atomic_inc(&c_reject);
		return -EFAULT;
	}

	ret = xr_resolve(req.tid, &p);
	if (ret)
		return ret;

	if (by_pid && !thread_group_leader(p)) {
		put_task_struct(p);
		atomic_inc(&c_reject);
		return -EINVAL;
	}

	/* 组长的 PIDTYPE_PID 就是其线程组各线程的 PIDTYPE_TGID */
	key = get_task_pid(p, PIDTYPE_PID);
	put_task_struct(p);
	if (!key) {
		atomic_inc(&c_reject);
		return -EINVAL;
	}

	mutex_lock(&xr_lock);
	if (!by_pid) {
		e = xr_ent_find(key);
		if (e)
			out = e->qos;
	} else {
		for (i = 0; i < XR_TBL_SIZE; i++) {
			e = &xr_tbl[i];
			if (!e->pid || e->tgid != key)
				continue;
			rcu_read_lock();
			alive = pid_task(e->pid, PIDTYPE_PID) != NULL;
			rcu_read_unlock();
			if (!alive)
				continue;
			if (!best ||
			    QOS_LVL(e->qos) > QOS_LVL(best->qos) ||
			    (QOS_LVL(e->qos) == QOS_LVL(best->qos) &&
			     e->qos > best->qos))
				best = e;
		}
		if (best)
			out = best->qos;
	}
	mutex_unlock(&xr_lock);
	put_pid(key);

	req.qos = out;
	if (copy_to_user(uarg, &req, sizeof(req)))
		return -EFAULT;
	return 0;
}

/* ------------------------------------------------------------------------ */
/* nr11 SET_ASYNC_BINDER                                                     */
/* ------------------------------------------------------------------------ */

/*
 * [官方] qi_set_async_binder 依赖 binder vendor hook 实现异步 binder 的 QoS
 * 继承。[保守] 4.19 无 vendor hook，无法同机制适配：只做与 nr7 相同的
 * tid/uid 校验并存储标志，返回 0，避免 SurfaceFlinger 每次刷错误日志。
 * 新建条目同样受 XR_ENT_PER_UID 配额约束（S1）。
 */
static long xr_set_async_binder(void __user *uarg)
{
	struct xr_qos_req req;
	struct task_struct *p = NULL;
	struct pid *pid = NULL;
	struct pid *tgid = NULL;
	struct xr_ent *e;
	kuid_t tuid;
	bool app;
	long ret;

	atomic_inc(&c_async);

	if (copy_from_user(&req, uarg, sizeof(req))) {
		atomic_inc(&c_reject);
		return -EFAULT;
	}

	ret = xr_resolve(req.tid, &p);
	if (ret)
		return ret;

	pid = get_task_pid(p, PIDTYPE_PID);
	tgid = get_task_pid(p, PIDTYPE_TGID);
	if (!pid || !tgid) {
		atomic_inc(&c_reject);
		ret = -EINVAL;
		goto out_put;
	}

	app = !xr_uid_privileged(current_uid());
	tuid = task_uid(p);

	ret = 0;
	mutex_lock(&xr_lock);
	e = xr_ent_find(pid);
	if (req.qos) {
		if (!e)
			ret = xr_ent_alloc(&pid, &tgid, tuid, app, &e);
		if (!ret)
			e->async = 1;
	} else if (e) {
		e->async = 0;
		if (!e->qos && !e->own_rt && !e->vtask)
			xr_ent_free(e);
	}
	mutex_unlock(&xr_lock);

out_put:
	put_pid(pid);
	put_pid(tgid);
	put_task_struct(p);
	return ret;
}

/* ------------------------------------------------------------------------ */
/* nr12：桌面 UclampCpuBoost 私有通道（自定义增强，非官方）                  */
/* ------------------------------------------------------------------------ */

/*
 * [增强，偏离官方] 官方 sheng/piano 的 perf_actuator 对 nr>=12 一律 -ERANGE，
 * 桌面（libhyper_os_flutter.so，uclamp_prctl.cc）的 UclampCpuBoost 因此关闭。
 * 这里按引擎实际使用的协议实现它（报告 18 §1、报告 73 §2/§5）：
 *   cmd = 0x4018780C = _IOW('x', 12, 24B)；结构体见 struct xr_nr12_req。
 *   op=0 GET_SUPPORT：put_user(1, out)，返回 0；引擎只认 "ret>=0 && *out!=0"。
 *   op=1 SET_MIN：tid 为调用线程自己的 gettid（引擎的 1.ui/1.raster），
 *                 val=7 开始、val=0 结束，out 恒为 NULL，驱动不得触碰；
 *                 pad 是用户态栈垃圾，必须忽略。
 * 引擎在帧跨度 >5 ms 时才发 SET_MIN(7)，帧结束发 SET_MIN(0)。引擎里没有
 * "最长持续时间"，所以驱动自己加到期回收（nr12_hold_ms），避免引擎卡住时
 * 一直抬着。
 *
 * 语义：val=7 -> 目标线程 uclamp.min 抬到 nr12_min_util（硬上限 512，默认 256）；
 *       val=0 -> 复位。uclamp.max 不动。
 *
 * 安全：
 *  - 目标线程必须与调用者同 tgid（给自己进程的线程设），否则 -EPERM。
 *  - 抬升值有硬上限 XR_NR12_UTIL_CAP，且不超过目标当前 uclamp.max。
 *  - 清除时机：SET_MIN(0)；到期（nr12_hold_ms）；fd 关闭（release）；
 *    线程已退出（只丢条目，uclamp 随线程消失）；nr12_enable 写 0；驱动退出。
 *    进程退出时其线程全部退出、fd 被关闭，两条路径都会触发。
 *
 * 与 ADPF/libperfmgr（power HAL 经 sched_setattr 写 uclamp.min）共存，规则：
 *  1. "取 max"：SET_MIN(7) 时若目标当前 uclamp.min 已 >= 我们要的值，什么都
 *     不做、不记录所有权（返回成功）。HAL 先设得更高，我们不会压低它。
 *  2. "只还原自己那一份"：只有真正抬过才建条目，记录 {抬到的值, 之前的值}。
 *     清除时在 task_rq_lock 内比较：当前值仍等于我们抬到的值才还原为之前的值；
 *     若期间 HAL 改写过（无论更高或更低），视为 HAL 接管，不动它。
 *  3. 上面的 比较-写入 与 HAL 的 sched_setattr 在同一把 rq 锁下，不会交错。
 *  残余限制：HAL 恰好把值写成与我们相同的数时，清除会把它还原；HAL 在我们
 *  持有期间写入更低的值会让我们的抬升被覆盖（引擎的下一帧会重新发 SET_MIN）。
 *
 * 开关 nr12_enable 默认 0（官方行为）；1 时启用私有 nr12，0 时 nr12 回到官方行为（-ERANGE，计入 cnt_erange），
 * 并立即清除已有的抬升，方便 A/B 对照。
 */
struct xr_nr12_req {
	__u32 op;	/* 0 = GET_SUPPORT, 1 = SET_MIN */
	__u32 tid;
	__u32 val;	/* SET_MIN: 7 = begin, 0 = end */
	__u32 pad;	/* 用户态未初始化，忽略 */
	__u64 out;	/* GET_SUPPORT: user ptr to u32; SET_MIN: NULL */
};

#define XR_NR12_IOCTL		_IOW(XR_FBT_MAGIC, 12, struct xr_nr12_req)	/* 0x4018780C */
#define XR_NR12_OP_GET_SUPPORT	0
#define XR_NR12_OP_SET_MIN	1
#define XR_NR12_VAL_BEGIN	7
#define XR_NR12_VAL_END		0
#define XR_NR12_UTIL_CAP	512	/* 硬上限，不随参数放宽 */
#define XR_NR12_TBL_SIZE	32	/* 全局条目上限（引擎同时只有 ui/raster 两个） */
#define XR_NR12_PER_FILE	8	/* 单个 fd 的条目上限 */
#define XR_NR12_GC_PERIOD	(HZ / 4)

static int nr12_enable;	/* 0: official -ERANGE behaviour; write 1 to enable the desktop-private nr12 */
static int nr12_min_util = 256;	/* val=7 时抬到的 uclamp.min，读取时夹到 [0, 512] */
static int nr12_hold_ms = 1000;	/* 单次抬升的最长持续时间，0 = 不限 */

static atomic_t c_nr12_get = ATOMIC_INIT(0);	/* GET_SUPPORT 成功次数 */
static atomic_t c_nr12_set = ATOMIC_INIT(0);	/* SET_MIN 成功次数（begin + end） */
static atomic_t c_nr12_reject = ATOMIC_INIT(0);	/* 参数/权限/配额拒绝 */
static atomic_t c_nr12_raise = ATOMIC_INIT(0);	/* 实际抬升了 uclamp.min 的次数 */
static atomic_t c_nr12_yield = ATOMIC_INIT(0);	/* 目标已 >= 目标值，未动 */
static atomic_t c_nr12_clr = ATOMIC_INIT(0);	/* 实际还原次数 */
static atomic_t c_nr12_foreign = ATOMIC_INIT(0);	/* 清除时发现别人改过，未还原 */
static atomic_t c_nr12_expire = ATOMIC_INIT(0);	/* 到期回收次数 */

module_param_cb(cnt_nr12_get, &xr_cnt_ops, &c_nr12_get, 0444);
module_param_cb(cnt_nr12_set, &xr_cnt_ops, &c_nr12_set, 0444);
module_param_cb(cnt_nr12_reject, &xr_cnt_ops, &c_nr12_reject, 0444);
module_param_cb(cnt_nr12_raise, &xr_cnt_ops, &c_nr12_raise, 0444);
module_param_cb(cnt_nr12_yield, &xr_cnt_ops, &c_nr12_yield, 0444);
module_param_cb(cnt_nr12_clr, &xr_cnt_ops, &c_nr12_clr, 0444);
module_param_cb(cnt_nr12_foreign, &xr_cnt_ops, &c_nr12_foreign, 0444);
module_param_cb(cnt_nr12_expire, &xr_cnt_ops, &c_nr12_expire, 0444);

struct xr_nr12_ent {
	struct task_struct *task;	/* 持引用；NULL = 空槽 */
	const struct file *owner;	/* 最近一次 SET_MIN 的 fd，只做指针比较 */
	unsigned long deadline;		/* jiffies，0 = 不限 */
	unsigned int applied;		/* 我们抬到的 uclamp.min */
	unsigned int old_val;		/* 抬之前的 uclamp.min 请求 */
	bool old_ud;			/* 抬之前是否 user_defined */
};

static struct xr_nr12_ent xr_nr12_tbl[XR_NR12_TBL_SIZE];
static DEFINE_MUTEX(xr_nr12_lock);	/* 先取本锁，再取 rq 锁；反向不允许 */
static void xr_nr12_gc_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(xr_nr12_gc_work, xr_nr12_gc_fn);

/* 调用方持有 xr_nr12_lock。restore=false 用于线程已死：只丢条目 */
static void xr_nr12_drop(struct xr_nr12_ent *e, bool restore)
{
	struct task_struct *p = e->task;

	if (restore && !xr_task_gone(p)) {
		if (sched_uclamp_min_restore(p, e->applied, e->old_val, e->old_ud))
			atomic_inc(&c_nr12_clr);
		else
			atomic_inc(&c_nr12_foreign);
	}
	memset(e, 0, sizeof(*e));
	put_task_struct(p);
}

static void xr_nr12_release(bool all, const struct file *owner)
{
	int i;

	mutex_lock(&xr_nr12_lock);
	for (i = 0; i < XR_NR12_TBL_SIZE; i++) {
		struct xr_nr12_ent *e = &xr_nr12_tbl[i];

		if (e->task && (all || e->owner == owner))
			xr_nr12_drop(e, true);
	}
	mutex_unlock(&xr_nr12_lock);
}

static void xr_nr12_gc_fn(struct work_struct *work)
{
	unsigned long now = jiffies;
	bool more = false;
	int i;

	mutex_lock(&xr_nr12_lock);
	for (i = 0; i < XR_NR12_TBL_SIZE; i++) {
		struct xr_nr12_ent *e = &xr_nr12_tbl[i];

		if (!e->task)
			continue;
		if (xr_task_gone(e->task)) {
			xr_nr12_drop(e, false);
		} else if (e->deadline && time_after(now, e->deadline)) {
			atomic_inc(&c_nr12_expire);
			xr_nr12_drop(e, true);
		} else {
			more = true;
		}
	}
	mutex_unlock(&xr_nr12_lock);

	if (more)
		schedule_delayed_work(&xr_nr12_gc_work, XR_NR12_GC_PERIOD);
}

static struct xr_nr12_ent *xr_nr12_find(struct task_struct *p, int *nfile,
					const struct file *owner, int *nfree)
{
	struct xr_nr12_ent *hit = NULL;
	int i;

	*nfile = 0;
	*nfree = -1;
	for (i = 0; i < XR_NR12_TBL_SIZE; i++) {
		struct xr_nr12_ent *e = &xr_nr12_tbl[i];

		if (!e->task) {
			if (*nfree < 0)
				*nfree = i;
			continue;
		}
		if (e->task == p)
			hit = e;
		if (e->owner == owner)
			(*nfile)++;
	}
	return hit;
}

static long xr_nr12_set_min(const struct file *f, const struct xr_nr12_req *r)
{
	struct task_struct *p;
	struct xr_nr12_ent *e;
	unsigned int util, applied, old_val;
	bool old_ud;
	long ret = 0;
	int nfile, nfree;

	if (r->val != XR_NR12_VAL_BEGIN && r->val != XR_NR12_VAL_END) {
		atomic_inc(&c_nr12_reject);
		return -EINVAL;
	}
	if ((int)r->tid <= 0) {
		atomic_inc(&c_nr12_reject);
		return -EINVAL;
	}

	rcu_read_lock();
	p = find_task_by_vpid(r->tid);
	if (p)
		get_task_struct(p);
	rcu_read_unlock();
	if (!p) {
		atomic_inc(&c_nr12_reject);
		return -ESRCH;
	}
	/* 只允许给自己进程的线程设置 */
	if (!same_thread_group(p, current)) {
		put_task_struct(p);
		atomic_inc(&c_nr12_reject);
		return -EPERM;
	}

	mutex_lock(&xr_nr12_lock);
	e = xr_nr12_find(p, &nfile, f, &nfree);

	if (r->val == XR_NR12_VAL_END) {
		if (e)
			xr_nr12_drop(e, true);
		goto out;
	}

	if (e) {
		/* 重复 begin：只续期，不重复抬 */
		e->owner = f;
		if (READ_ONCE(nr12_hold_ms) > 0)
			e->deadline = jiffies + msecs_to_jiffies(READ_ONCE(nr12_hold_ms)) + 1;
		goto out;
	}
	if (xr_task_gone(p))
		goto out;

	util = clamp(READ_ONCE(nr12_min_util), 0, XR_NR12_UTIL_CAP);
	if (!util) {
		atomic_inc(&c_nr12_yield);
		goto out;
	}
	if (nfree < 0 || nfile >= XR_NR12_PER_FILE) {
		atomic_inc(&c_nr12_reject);
		ret = -EBUSY;
		goto out;
	}
	if (!sched_uclamp_min_raise(p, util, &applied, &old_val, &old_ud)) {
		atomic_inc(&c_nr12_yield);	/* 已有 >= util 的请求：取 max，不记所有权 */
		goto out;
	}
	e = &xr_nr12_tbl[nfree];
	e->task = p;
	p = NULL;			/* 引用转给条目 */
	e->owner = f;
	e->applied = applied;
	e->old_val = old_val;
	e->old_ud = old_ud;
	e->deadline = READ_ONCE(nr12_hold_ms) > 0 ?
		jiffies + msecs_to_jiffies(READ_ONCE(nr12_hold_ms)) + 1 : 0;
	atomic_inc(&c_nr12_raise);
	schedule_delayed_work(&xr_nr12_gc_work, XR_NR12_GC_PERIOD);
out:
	mutex_unlock(&xr_nr12_lock);
	if (p)
		put_task_struct(p);
	if (!ret)
		atomic_inc(&c_nr12_set);
	return ret;
}

static long xr_nr12(const struct file *f, void __user *uarg)
{
	struct xr_nr12_req r;
	__u32 one = 1;

	if (copy_from_user(&r, uarg, sizeof(r))) {
		atomic_inc(&c_nr12_reject);
		return -EFAULT;
	}
	switch (r.op) {
	case XR_NR12_OP_GET_SUPPORT:
		if (!r.out) {
			atomic_inc(&c_nr12_reject);
			return -EINVAL;
		}
		if (!IS_ENABLED(CONFIG_UCLAMP_TASK))
			one = 0;
		if (put_user(one, (__u32 __user *)(uintptr_t)r.out)) {
			atomic_inc(&c_nr12_reject);
			return -EFAULT;
		}
		atomic_inc(&c_nr12_get);
		return 0;
	case XR_NR12_OP_SET_MIN:
		return xr_nr12_set_min(f, &r);
	default:
		atomic_inc(&c_nr12_reject);
		return -EINVAL;
	}
}

static int xr_nr12_enable_set(const char *val, const struct kernel_param *kp)
{
	int v, ret = kstrtoint(val, 0, &v);

	if (ret)
		return ret;
	v = v ? 1 : 0;
	WRITE_ONCE(nr12_enable, v);
	/* 关闭时立即还原已有抬升（先写值再取锁，之后的 ioctl 读到 0） */
	if (!v && READ_ONCE(xr_inited))
		xr_nr12_release(true, NULL);
	return 0;
}

static const struct kernel_param_ops xr_nr12_enable_ops = {
	.set = xr_nr12_enable_set,
	.get = param_get_int,
};
module_param_cb(nr12_enable, &xr_nr12_enable_ops, &nr12_enable, 0644);
MODULE_PARM_DESC(nr12_enable, "1: private nr12 (desktop UclampCpuBoost) enabled; 0: -ERANGE like official (default 0)");
module_param(nr12_min_util, int, 0644);
MODULE_PARM_DESC(nr12_min_util, "uclamp.min applied on SET_MIN(7), clamped to 0..512 (default 256)");
module_param(nr12_hold_ms, int, 0644);
MODULE_PARM_DESC(nr12_hold_ms, "max hold time of one boost in ms, 0 = unlimited (default 1000)");

/* ------------------------------------------------------------------------ */
/* 分发                                                                      */
/* ------------------------------------------------------------------------ */

/*
 * [官方] perf_actuator xr_fbt_ioctl（报告 30 §1.2），检查顺序与返回值一致：
 *   1. arg==0            -> -EINVAL
 *   2. type != 'x'       -> -EINVAL
 *   3. nr >= 12          -> -ERANGE（官方行为）。例外：[增强] nr12_enable=1 时
 *                           完整 cmd 0x4018780C 交给 xr_nr12()，见上文 nr12 一节
 *   4. cmd 不是已实现 nr 的完整 cmd（整字比较，含方向与大小）-> -ENOENT
 *   5. handler 返回值原样返回
 * 与官方的差异：官方 nr10（0x400C780A，xr_qi qos_event_handler）有处理者，
 * 本驱动未实现，返回 -ENOENT；libxqos 不发 nr10，不受影响。
 */
static long xr_fbt_do_ioctl(const struct file *f, unsigned int cmd, void __user *uarg)
{
	if (!uarg || _IOC_TYPE(cmd) != XR_FBT_MAGIC) {
		atomic_inc(&c_reject);
		return -EINVAL;
	}
	if (_IOC_NR(cmd) >= XR_FBT_NR_LIMIT) {
		/* [增强] 只放行桌面的私有 nr12（完整 cmd），其余 nr>=12 仍 -ERANGE */
		if (cmd == XR_NR12_IOCTL && READ_ONCE(nr12_enable))
			return xr_nr12(f, uarg);
		atomic_inc(&c_erange);
		return -ERANGE;
	}

	switch (cmd) {
	case XR_SET_TID_QOS_EXT:
		return xr_set_tid_qos(uarg);
	case XR_GET_PID_QOS_EXT:
		return xr_get_qos(uarg, true);
	case XR_GET_TID_QOS_EXT:
		return xr_get_qos(uarg, false);
	case XR_SET_ASYNC_BINDER:
		return xr_set_async_binder(uarg);
	default:
		atomic_inc(&c_other);
		return -ENOENT;
	}
}

static long xr_fbt_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	return xr_fbt_do_ioctl(f, cmd, (void __user *)arg);
}

#ifdef CONFIG_COMPAT
/* 结构体只有两个 32 位字段，两种 ABI 布局相同，cmd 值也相同 */
static long xr_fbt_compat_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	return xr_fbt_do_ioctl(f, cmd, compat_ptr(arg));
}
#endif

/* [官方] xr_fbt_open 直接返回 0，无校验 */
static int xr_fbt_open(struct inode *inode, struct file *f)
{
	return 0;
}

/* [增强] fd 关闭（含进程退出）时还原该 fd 名下的 nr12 抬升 */
static int xr_fbt_release(struct inode *inode, struct file *f)
{
	xr_nr12_release(false, f);
	return 0;
}

static const struct file_operations xr_fbt_fops = {
	.owner		= THIS_MODULE,
	.open		= xr_fbt_open,
	.release	= xr_fbt_release,
	.unlocked_ioctl	= xr_fbt_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= xr_fbt_compat_ioctl,
#endif
	.llseek		= noop_llseek,
};

/*
 * .mode 只影响 devtmpfs 里的节点。Android 的 /dev 是 tmpfs，节点由 ueventd
 * 创建，没有匹配规则时是 0600 root:root，这里的 0666 不起作用（S2）。
 * 实际权限必须靠 ueventd 规则或 post-fs-data 的 chmod 0666，SELinux 需要
 * 给 surfaceflinger/system_server 和 app 域放行（见 README §部署前提）。
 * 官方是 mode=0 + init.target.rc chmod 666。
 */
static struct miscdevice xr_fbt_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "xr_fbt",
	.fops	= &xr_fbt_fops,
	.mode	= 0666,
};

static int __init xr_fbt_init(void)
{
	int ret;

	BUILD_BUG_ON(sizeof(struct xr_qos_req) != 8);
	BUILD_BUG_ON(XR_SET_TID_QOS_EXT != 0x40087807);
	BUILD_BUG_ON(XR_GET_PID_QOS_EXT != 0xC0087808);
	BUILD_BUG_ON(XR_GET_TID_QOS_EXT != 0xC0087809);
	BUILD_BUG_ON(XR_SET_ASYNC_BINDER != 0x4008780B);
	BUILD_BUG_ON(sizeof(struct xr_nr12_req) != 24);
	BUILD_BUG_ON(XR_NR12_IOCTL != 0x4018780C);

	/*
	 * 跟踪表是静态数组、回收用 system_wq 上的静态 delayed_work，均无运行时
	 * 分配，不会初始化失败；唯一可失败的步骤是 misc_register。
	 */
	ret = misc_register(&xr_fbt_misc);
	if (ret) {
		pr_err("misc_register failed: %d\n", ret);
		return ret;
	}
	WRITE_ONCE(xr_inited, true);

	pr_info("loaded: /dev/xr_fbt QoS nr7/8/9/11 + nr12(enable=%d), qos_rt=%d qos_vip=%d rt_per_uid_max=%d table=%d\n",
		READ_ONCE(nr12_enable), READ_ONCE(qos_rt), READ_ONCE(qos_vip),
		READ_ONCE(rt_per_uid_max), XR_TBL_SIZE);
	return 0;
}

/*
 * built-in 时不会被调用（module_exit 在非模块构建中被丢弃）。
 * 改成模块时：fops.owner 保证没有打开的 fd 时才能卸载，所以这里不会与
 * ioctl 并发；先注销设备，再停回收任务，最后恢复全部 RT 并清表。
 */
static void __exit xr_fbt_exit(void)
{
	WRITE_ONCE(xr_inited, false);
	misc_deregister(&xr_fbt_misc);
	cancel_delayed_work_sync(&xr_gc_work);
	cancel_delayed_work_sync(&xr_nr12_gc_work);
	xr_nr12_release(true, NULL);
	xr_release_all(true, true, true);
	pr_info("unloaded\n");
}

module_init(xr_fbt_init);
module_exit(xr_fbt_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("xr_fbt v2+: official /dev/xr_fbt QoS ioctls (nr7/8/9/11) for 4.19, sheng-aligned nr7");
