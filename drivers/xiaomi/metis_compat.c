// SPDX-License-Identifier: GPL-2.0
/*
 * metis_compat - 4.19 上的 sheng metis.ko "最小子集"兼容层
 *
 * 目标内核：4.19（elish），built-in。对象名为 metis.o，所以模块参数出现在
 * /sys/module/metis/parameters/，与 sheng 一致。
 *
 * 规格来源：分析报告/44 §2.1、§5 C 行、§6 第 3 步；报告 47 §1、§3、§1.2。
 * 标记：【确认】= 报告里已读汇编；【推断】/【未知】= 报告也没有把握，取保守值。
 *
 * /dev/metis（misc，只按 cmd & 0xff 分派，不校验 type/方向）：
 *   入口门：metis_compat_enable==0 -> -ENOTTY（等同设备不存在，内核侧总开关）；
 *           mi_fboost_enable==0 -> -EPERM（sheng 返回 -1）【确认】。
 *   nr0 / nr6  帧 boost 开始 / 帧内加急 -> 抬高"当前 CPU 所在簇"的 cpufreq 下限
 *   nr3        帧结束 -> 空操作（回落由超时 work 负责，见 case 3）
 *   nr1 / nr2  登记当前线程（UI/Render）-> VIP，1 秒（nr2 到期 +1s 【确认】；
 *              nr1 在 sheng 是 0x200 弱标记，这里按 nr2 同样处理 【推断】）
 *   nr7  {tid,秒}  动态 VIP，秒数夹到 [1,119]【确认，报告 47 §1.2】
 *   nr8  {tid,ms}  动态 VIP，毫秒夹到 [200,500]【确认】
 *   nr12 {tid,ms}  请求型 VIP，毫秒夹到 [4,100]（sheng：mi_vip_task_req(min(ms/4,25)
 *              jiffies)，HZ=250）；ms<=0 时 sheng 取默认值，这里取下限 【未知】
 *   nr9 / nr13 {tid}  清除 VIP
 *   nr4/5/10/11、nr>13：返回 0，不做任何操作【确认】
 *
 * VIP 实现：置 migt 的 pkg.migt.xr_vip 的 XR_VIP_SRC_METIS 位，game_vip_task()
 * 认它（fair.c 选核）。不用 mi_vip_task_req()（60 s 上限、游戏模式下被忽略、
 * 污染 mi_dynamic_vip_num）。带超时：一张 64 项的表 + 一个 delayed_work。
 *
 * 帧 boost 实现：自带 cpufreq policy notifier（CPUFREQ_ADJUST 里抬 policy->min，
 * 与 migt 的 boost_adjust_notify 同一机制，不碰 migt 的状态），由 workqueue 调
 * cpufreq_update_policy 生效；每次 boost 都同时武装 mi_boost_duration 毫秒的
 * 回落 delayed_work，所以不依赖 nr3 一定到达。
 */

#define pr_fmt(fmt) "metis: " fmt

#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/compat.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <linux/jiffies.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/cpufreq.h>
#include <linux/cpu.h>
#include <linux/topology.h>
#include <linux/cred.h>
#include <linux/uidgid.h>
#include <linux/atomic.h>
#include <linux/pkg_stat.h>
#include <linux/coldstart.h>
#include <linux/vip_link.h>
#include <linux/vip_sched.h>
#include <linux/binfmts.h>
#include <linux/string.h>
#include <trace/events/sched.h>

/* ------------------------------------------------------------------------ */
/* 模块参数（名字与 sheng metis.ko 一致，报告 44 §2.1）                       */
/* ------------------------------------------------------------------------ */

/* 本兼容层自己的总开关（非 sheng 参数）：0 = /dev/metis 表现为不存在，且撤销所有状态 */
static int metis_compat_enable = 1;
/* 非特权 uid 同时持有的 VIP 条目数上限（非 sheng 参数） */
static int metis_vip_per_uid_max = 16;
/* 帧 boost 的默认抬升比例：min_cluster_freqs 对应簇为 0 时，取 cpuinfo.max_freq 的此百分比
 * （sheng 的 min_cluster_freqs 默认值未知【未知】，取保守的 50%） */
static int metis_boost_pct = 50;

/* 真正生效的参数 */
static int mi_fboost_enable;			/* sheng 默认 0，由框架写 1 【确认】 */
static int mi_boost_duration = 255;		/* ms，sheng 默认 255 【确认】 */
static unsigned int min_cluster_freqs[3];	/* kHz，[小,中,大]；0 = 用 metis_boost_pct */
static unsigned int min_cluster_nr = 3;

/* 只存不用：int 类型 */
#define METIS_INT(name, def)						\
	static int name = (def);					\
	module_param(name, int, 0644)

METIS_INT(mpc_fboost_enable, 0);
METIS_INT(fperiod, 8);
METIS_INT(user_min_freq, 0);
METIS_INT(mi_freq_enable, 0);
METIS_INT(thermal_break_enable, 0);
METIS_INT(is_break_enable, 0);
METIS_INT(suspend_vip_enable, 0);
/* common_persist_vip_task / clear_persist_vip_task：见下方"常驻 VIP"一节（module_param_cb） */
/*
 * 导出给 vip_link（binder/锁 VIP 继承）使用，绑定到同名参数。
 * mi_link_enable、mi_lock_blocked_pid：sheng metis.ko 里是 .bss 的 uint，默认 0【确认】。
 * vip_link_enable：sheng 用自定义 param_ops_vip_link 且 __param 的 arg 为空，
 *   没有可读的存储变量，默认值查不到；按"全链路通"取 1【推断】。
 */
int metis_vip_link_enable = 1;
int metis_mi_link_enable;
#ifdef CONFIG_MI_VIP_LINK
/* setters keep the vip_link static key in sync (zero-cost hooks when both are 0) */
static int metis_link_set(const char *val, const struct kernel_param *kp)
{
	int ret = param_set_int(val, kp);

	if (!ret)
		vip_link_key_update();
	return ret;
}
static const struct kernel_param_ops metis_link_ops = {
	.set = metis_link_set,
	.get = param_get_int,
};
module_param_cb(vip_link_enable, &metis_link_ops, &metis_vip_link_enable, 0644);
module_param_cb(mi_link_enable, &metis_link_ops, &metis_mi_link_enable, 0644);
module_param_named(vip_link_preempt, metis_vip_link_preempt, int, 0644);
#ifdef CONFIG_MI_VIP_SCHED
static int metis_sched_set(const char *val, const struct kernel_param *kp)
{
	int ret = param_set_int(val, kp);

	if (!ret)
		vip_sched_key_update();
	return ret;
}
static const struct kernel_param_ops metis_sched_ops = {
	.set = metis_sched_set,
	.get = param_get_int,
};
module_param_cb(vip_sched_enable, &metis_sched_ops, &metis_vip_sched_enable, 0644);
module_param_named(vip_sched_budget_pct, metis_vip_sched_budget_pct, int, 0644);
module_param_named(vip_sched_tick_wait_us, metis_vip_sched_tick_wait_us, int, 0644);
module_param_named(vip_sched_max_nr, metis_vip_sched_max_nr, int, 0644);

static int __init metis_sched_key_init(void)
{
	vip_sched_key_update();
	return 0;
}
late_initcall(metis_sched_key_init);
#endif

static int __init metis_link_key_init(void)
{
	vip_link_key_update();
	return 0;
}
late_initcall(metis_link_key_init);
#else
module_param_named(vip_link_enable, metis_vip_link_enable, int, 0644);
module_param_named(mi_link_enable, metis_mi_link_enable, int, 0644);
#endif
int metis_mi_lock_blocked_pid;
module_param_named(mi_lock_blocked_pid, metis_mi_lock_blocked_pid, int, 0644);
/* cluaff_control 在 migt.c（默认 1，与 sheng 一致），这里是同一个变量 */
module_param(cluaff_control, int, 0644);
/* 冷启动唤醒窗口开关，实现在 kernel/sched/coldstart.c、rt.c（默认与 sheng 一致：0 / 1） */
module_param(metis_wakeup_enable, int, 0644);
module_param(metis_rtg_wakeup_enable, int, 0644);
module_param(coldstart_ui_avoid_min, int, 0644);
METIS_INT(metis_wakeup_task, 0);
METIS_INT(preempt_sysprocess, 1);
METIS_INT(limit_bgtask_sched, 0);
METIS_INT(sched_doctor_enable, 0);
METIS_INT(normal_running_too_long_thresh, 0);
METIS_INT(rt_running_too_long_thresh, 0);
METIS_INT(trace_motion_event, 0);
METIS_INT(viptask_maxcpu_nr, 0);

/* 只存不用：字符串类型（"写入即生效"的列表型参数，这里只保存最后一次写入） */
#define METIS_STR(name)							\
	static char name[64];						\
	module_param_string(name, name, sizeof(name), 0644)

METIS_STR(mi_viptask);
METIS_STR(add_mi_viptask_enqueue_boost);
METIS_STR(del_mi_viptask_enqueue_boost);
METIS_STR(add_mi_viptask_sched_priority);
METIS_STR(del_mi_viptask_sched_priority);
METIS_STR(add_mi_viptask_sched_lit_core);
METIS_STR(del_mi_viptask_sched_lit_core);
METIS_STR(add_lclus_affinity_uidlist);
METIS_STR(add_mclus_affinity_uidlist);
METIS_STR(add_bclus_affinity_uidlist);
METIS_STR(del_lclus_affinity_uidlist);
METIS_STR(del_mclus_affinity_uidlist);
METIS_STR(del_bclus_affinity_uidlist);
METIS_STR(show_lclus_affinity_uidlist);
METIS_STR(show_mclus_affinity_uidlist);
METIS_STR(show_bclus_affinity_uidlist);
METIS_STR(reset_clus_affinity_uidlist);
/* rebind_task：与 migt 是同一份实现（drivers/xiaomi/migt.c，param_ops_rebind_task），
 * 这里只是让 /sys/module/metis/parameters/ 下也有同名节点（sheng 的 PowerKeeper 写这里） */
REBIND_TASK_PARAMS();

module_param_array(min_cluster_freqs, uint, &min_cluster_nr, 0644);
MODULE_PARM_DESC(min_cluster_freqs, "per-cluster frame-boost floor in kHz [lit,mid,big]; 0 = metis_boost_pct of max");
module_param(mi_boost_duration, int, 0644);
MODULE_PARM_DESC(mi_boost_duration, "frame boost auto-expiry in ms, clamped 1..1000 (default 255)");
module_param(metis_boost_pct, int, 0644);
MODULE_PARM_DESC(metis_boost_pct, "boost floor as % of cpuinfo.max_freq when min_cluster_freqs is 0 (default 50)");
module_param(metis_vip_per_uid_max, int, 0644);
MODULE_PARM_DESC(metis_vip_per_uid_max, "max VIP entries held by one unprivileged uid (default 16)");

/* migt.c 里的同名全局变量；libboost 会往 metis/parameters/minor_window_app 写，4.19 上这个值在 migt 里 */
extern unsigned int minor_window_app;
module_param_named(minor_window_app, minor_window_app, uint, 0644);

/* 计数器（只读） */
static atomic_t c_ioctl = ATOMIC_INIT(0);
static atomic_t c_gated = ATOMIC_INIT(0);	/* 被 enable 门挡掉 */
static atomic_t c_reject = ATOMIC_INIT(0);	/* 参数/权限校验失败 */
static atomic_t c_vip_set = ATOMIC_INIT(0);	/* 置位/刷新 VIP */
static atomic_t c_vip_clr = ATOMIC_INIT(0);	/* 清位（到期、显式、回收、总开关） */
static atomic_t c_vip_capped = ATOMIC_INIT(0);	/* 表满或超每 uid 上限 */
static atomic_t c_boost = ATOMIC_INIT(0);	/* 帧 boost 开始（nr0/6） */
static atomic_t c_boost_off = ATOMIC_INIT(0);	/* 帧 boost 撤销（nr3/超时/总开关） */

static int metis_cnt_get(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read((atomic_t *)kp->arg));
}

static int metis_cnt_set(const char *val, const struct kernel_param *kp)
{
	return -EPERM;
}

static const struct kernel_param_ops metis_cnt_ops = {
	.set = metis_cnt_set,
	.get = metis_cnt_get,
};

module_param_cb(cnt_ioctl, &metis_cnt_ops, &c_ioctl, 0444);
module_param_cb(cnt_gated, &metis_cnt_ops, &c_gated, 0444);
module_param_cb(cnt_reject, &metis_cnt_ops, &c_reject, 0444);
module_param_cb(cnt_vip_set, &metis_cnt_ops, &c_vip_set, 0444);
module_param_cb(cnt_vip_clr, &metis_cnt_ops, &c_vip_clr, 0444);
module_param_cb(cnt_vip_capped, &metis_cnt_ops, &c_vip_capped, 0444);
module_param_cb(cnt_boost, &metis_cnt_ops, &c_boost, 0444);
module_param_cb(cnt_boost_off, &metis_cnt_ops, &c_boost_off, 0444);

static bool metis_inited;

/* ------------------------------------------------------------------------ */
/* 限时 VIP 表                                                                */
/* ------------------------------------------------------------------------ */

#define MVIP_MAX	64		/* 全表上限 */
#define MVIP_SCAN_MAX	(5 * HZ)	/* 死线程回收的最长间隔 */
#define AID_ROOT	0
#define AID_SYSTEM	1000

/*
 * 每项持有一个 task_struct 引用；置位、清位、放引用的配对都在 mvip_lock 下完成
 * （put_task_struct 在锁外），所以"表里有项 <=> 线程上 XR_VIP_SRC_METIS 位已置"。
 */
struct mvip {
	struct task_struct *task;	/* NULL = 空槽 */
	unsigned long expire;		/* jiffies */
	kuid_t uid;			/* 调用者非特权时的目标 uid，用于配额 */
	bool app;
};

/*
 * 常驻 VIP（sheng：surfaceflinger.rc 的 writepid -> common_persist_vip_task，最多 8 个槽）。
 * 与限时表分开，用独立来源位 XR_VIP_SRC_PERSIST，所以 xr_fbt 的复位和 mvip 的到期/清除
 * 都不会清掉它。每槽持有一个 task_struct 引用，线程退出后由 mvip_reap 回收（<= 5 s）。
 * 同样受 mvip_lock 保护："槽里有项 <=> 该线程上 XR_VIP_SRC_PERSIST 位已置"。
 */
#define MPERSIST_MAX	8
static struct task_struct *mpersist_tbl[MPERSIST_MAX];
static int mpersist_cnt;

static struct mvip mvip_tbl[MVIP_MAX];
static DEFINE_SPINLOCK(mvip_lock);
static unsigned long mvip_armed;	/* 已武装的 work 触发时刻；0 = 未武装 */
static int mvip_cnt;

static void mvip_work_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(mvip_work, mvip_work_fn);

static bool metis_task_gone(struct task_struct *p)
{
	return READ_ONCE(p->exit_state) || (READ_ONCE(p->flags) & PF_EXITING);
}

/* 调用方持有 mvip_lock；需要时（新的触发时刻更早）重新武装回收 work */
static void mvip_arm_locked(unsigned long when)
{
	unsigned long now = jiffies;
	unsigned long delay;

	if (mvip_armed && time_before_eq(mvip_armed, when))
		return;
	mvip_armed = when;
	delay = time_after(when, now) ? when - now : 0;
	mod_delayed_work(system_wq, &mvip_work, delay);
}

static struct mvip *mvip_find_locked(struct task_struct *p)
{
	int i;

	for (i = 0; i < MVIP_MAX; i++)
		if (mvip_tbl[i].task == p)
			return &mvip_tbl[i];
	return NULL;
}

/* 返回 0 或 -ENOSPC（只存不生效） */
static int mvip_set(struct task_struct *p, unsigned int ms, bool app)
{
	unsigned long exp = jiffies + msecs_to_jiffies(ms);
	struct mvip *e;
	kuid_t u = task_uid(p);
	int i, n = 0;
	int ret = 0;

	spin_lock(&mvip_lock);
	/* 总开关在锁内复查：与 metis_enable_set 的"先写值、后清表"配合，关闭后不会再有新项 */
	if (!READ_ONCE(metis_compat_enable)) {
		ret = -EPERM;
		goto out;
	}
	e = mvip_find_locked(p);
	if (!e) {
		if (app) {
			for (i = 0; i < MVIP_MAX; i++)
				if (mvip_tbl[i].task && mvip_tbl[i].app &&
				    uid_eq(mvip_tbl[i].uid, u))
					n++;
		}
		if (app && n >= READ_ONCE(metis_vip_per_uid_max)) {
			ret = -ENOSPC;
			goto out;
		}
		for (i = 0; i < MVIP_MAX; i++)
			if (!mvip_tbl[i].task) {
				e = &mvip_tbl[i];
				break;
			}
		if (!e) {
			ret = -ENOSPC;
			goto out;
		}
		get_task_struct(p);
		e->task = p;
		e->uid = u;
		e->app = app;
		mvip_cnt++;
	}
	e->expire = exp;
	migt_set_xr_vip(p, XR_VIP_SRC_METIS);
	atomic_inc(&c_vip_set);
	mvip_arm_locked(exp);
out:
	spin_unlock(&mvip_lock);
	if (ret == -ENOSPC)
		atomic_inc(&c_vip_capped);
	return ret;
}

static void mvip_clear(struct task_struct *p)
{
	struct task_struct *drop = NULL;
	struct mvip *e;

	spin_lock(&mvip_lock);
	e = mvip_find_locked(p);
	if (e) {
		migt_clear_xr_vip(p, XR_VIP_SRC_METIS);
		drop = e->task;
		e->task = NULL;
		mvip_cnt--;
		atomic_inc(&c_vip_clr);
	}
	spin_unlock(&mvip_lock);
	if (drop)
		put_task_struct(drop);
}

/* all=true：清空整张表（总开关关闭用）；否则只回收到期/已退出的项 */
static void mvip_reap(bool all)
{
	struct task_struct *drop[MVIP_MAX + MPERSIST_MAX];
	unsigned long now = jiffies;
	unsigned long next = 0;
	int n = 0, i;
	bool more;

	spin_lock(&mvip_lock);
	mvip_armed = 0;
	for (i = 0; i < MVIP_MAX; i++) {
		struct mvip *e = &mvip_tbl[i];

		if (!e->task)
			continue;
		if (all || time_after_eq(now, e->expire) || metis_task_gone(e->task)) {
			migt_clear_xr_vip(e->task, XR_VIP_SRC_METIS);
			drop[n++] = e->task;
			e->task = NULL;
			mvip_cnt--;
			atomic_inc(&c_vip_clr);
		} else if (!next || time_before(e->expire, next)) {
			next = e->expire;
		}
	}
	for (i = 0; i < MPERSIST_MAX; i++) {
		struct task_struct *t = mpersist_tbl[i];

		if (t && (all || metis_task_gone(t))) {
			migt_clear_xr_vip(t, XR_VIP_SRC_PERSIST);
			drop[n++] = t;
			mpersist_tbl[i] = NULL;
			mpersist_cnt--;
			atomic_inc(&c_vip_clr);
		}
	}
	more = mvip_cnt > 0 || mpersist_cnt > 0;
	if (more && !all) {
		/* 最迟 MVIP_SCAN_MAX 后再扫一次，回收已退出线程的引用 */
		if (!next || time_after(next, now + MVIP_SCAN_MAX))
			next = now + MVIP_SCAN_MAX;
		mvip_arm_locked(next);
	}
	spin_unlock(&mvip_lock);

	for (i = 0; i < n; i++)
		put_task_struct(drop[i]);
}

static void mvip_work_fn(struct work_struct *work)
{
	mvip_reap(false);
}

/* ------------------------------------------------------------------------ */
/* 帧 boost：抬高所在簇的 cpufreq 下限，超时自动回落                           */
/* ------------------------------------------------------------------------ */

static DEFINE_SPINLOCK(boost_lock);
static unsigned long boost_cpus;	/* 当前要求抬升的 CPU 位图（整簇），boost_lock 保护写 */
static unsigned long boost_applied;	/* 已经下发过 cpufreq_update_policy 的位图，sync_lock 保护 */
static DEFINE_MUTEX(boost_sync_lock);
static struct workqueue_struct *boost_wq;

static void boost_off_fn(struct work_struct *work);
static void boost_sync_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(boost_off_work, boost_off_fn);
static DECLARE_WORK(boost_sync_work, boost_sync_fn);

/* policy 的簇序号（按各簇第一个 CPU 的升序）：用来索引 min_cluster_freqs[] */
static int boost_cluster_idx(unsigned int cpu)
{
	unsigned int first = cpumask_first(cpu_coregroup_mask(cpu));
	unsigned int c;
	int idx = 0;

	for (c = 0; c < first; c++)
		if (c == cpumask_first(cpu_coregroup_mask(c)))
			idx++;
	return idx;
}

/*
 * CPUFREQ_ADJUST：与 migt 的 boost_adjust_notify 同一机制。
 * 下限不超过 policy->max：cpufreq_verify_within_limits(min>max) 会把 max 抬到 min，
 * 会顶穿热限/用户上限，所以先夹到 max。
 */
static int metis_adjust_notify(struct notifier_block *nb, unsigned long val, void *data)
{
	struct cpufreq_policy *policy = data;
	unsigned long mask;
	unsigned int khz;
	int idx;

	if (val != CPUFREQ_ADJUST)
		return NOTIFY_OK;
	mask = READ_ONCE(boost_cpus);
	if (!mask || !test_bit(policy->cpu, &mask))
		return NOTIFY_OK;

	idx = boost_cluster_idx(policy->cpu);
	khz = idx < ARRAY_SIZE(min_cluster_freqs) ? READ_ONCE(min_cluster_freqs[idx]) : 0;
	if (!khz)
		khz = (u64)policy->cpuinfo.max_freq * clamp(READ_ONCE(metis_boost_pct), 1, 100) / 100;
	khz = min(khz, policy->max);
	if (khz > policy->min)
		cpufreq_verify_within_limits(policy, khz, UINT_MAX);
	return NOTIFY_OK;
}

static struct notifier_block metis_adjust_nb = {
	.notifier_call = metis_adjust_notify,
};

static void boost_update_policy(unsigned int cpu)
{
	struct cpufreq_policy *policy = cpufreq_cpu_get(cpu);

	if (!policy)
		return;
	cpufreq_update_policy(cpu);
	cpufreq_cpu_put(policy);
}

/* 把 boost_cpus 与 boost_applied 的差异（簇）下发给 cpufreq */
static void boost_sync_fn(struct work_struct *work)
{
	unsigned long want, diff, done = 0;
	unsigned int cpu;

	mutex_lock(&boost_sync_lock);
	spin_lock(&boost_lock);
	want = boost_cpus;
	spin_unlock(&boost_lock);

	diff = want ^ boost_applied;
	get_online_cpus();
	for_each_set_bit(cpu, &diff, BITS_PER_LONG) {
		const struct cpumask *grp;

		if (cpu >= nr_cpu_ids)
			break;
		grp = cpu_coregroup_mask(cpu);
		if (test_bit(cpu, &done))
			continue;
		if (cpu_online(cpu))
			boost_update_policy(cpu);
		done |= cpumask_bits(grp)[0];
	}
	put_online_cpus();
	boost_applied = want;
	mutex_unlock(&boost_sync_lock);
}

static void boost_off_fn(struct work_struct *work)
{
	spin_lock(&boost_lock);
	boost_cpus = 0;
	spin_unlock(&boost_lock);
	atomic_inc(&c_boost_off);
	boost_sync_fn(NULL);
}

/* 抬高当前 CPU 所在簇；总是同时（重新）武装回落 work */
static void boost_start(void)
{
	unsigned long mask;
	unsigned int ms = clamp(READ_ONCE(mi_boost_duration), 1, 1000);
	bool changed;
	int cpu = get_cpu();

	mask = cpumask_bits(cpu_coregroup_mask(cpu))[0];
	put_cpu();

	spin_lock(&boost_lock);
	if (!READ_ONCE(metis_compat_enable)) {	/* 与 boost_stop 的清理配合，关闭后不再置位 */
		spin_unlock(&boost_lock);
		return;
	}
	changed = (boost_cpus | mask) != boost_cpus;
	boost_cpus |= mask;
	/* 在同一临界区里武装回落，保证"置位 => 必有回落 work 在排队" */
	mod_delayed_work(boost_wq, &boost_off_work, msecs_to_jiffies(ms));
	spin_unlock(&boost_lock);

	atomic_inc(&c_boost);
	if (changed)
		queue_work(boost_wq, &boost_sync_work);
}

static void boost_stop(void)
{
	bool was;

	spin_lock(&boost_lock);
	was = boost_cpus != 0;
	boost_cpus = 0;
	/* 必须与清零在同一临界区：否则会取消掉并发 boost_start 刚武装的回落 work */
	cancel_delayed_work(&boost_off_work);
	spin_unlock(&boost_lock);

	if (was) {
		atomic_inc(&c_boost_off);
		queue_work(boost_wq, &boost_sync_work);
	}
}

/* ------------------------------------------------------------------------ */
/* 总开关                                                                     */
/* ------------------------------------------------------------------------ */

static int metis_enable_set(const char *val, const struct kernel_param *kp)
{
	int v, ret;

	ret = kstrtoint(val, 0, &v);
	if (ret)
		return ret;
	if (v != 0 && v != 1)
		return -EINVAL;

	/* 先写值再清理：关闭之后进来的 ioctl 在入口就被挡掉 */
	WRITE_ONCE(metis_compat_enable, v);
	if (!v && READ_ONCE(metis_inited)) {
		mvip_reap(true);	/* 回收 work 若还在排队，之后只会扫到空表 */
		boost_stop();
	}
	return 0;
}

static const struct kernel_param_ops metis_enable_ops = {
	.set = metis_enable_set,
	.get = param_get_int,
};
module_param_cb(metis_compat_enable, &metis_enable_ops, &metis_compat_enable, 0644);
MODULE_PARM_DESC(metis_compat_enable, "1: /dev/metis active; 0: behaves as absent and clears all VIP/boost state (default 1)");

/* ------------------------------------------------------------------------ */
/* ioctl                                                                      */
/* ------------------------------------------------------------------------ */

struct metis_req {
	__s32 tid;
	__s32 val;
};

static struct task_struct *metis_find_get(pid_t tid)
{
	struct task_struct *p;

	rcu_read_lock();
	p = find_task_by_vpid(tid);
	if (p)
		get_task_struct(p);
	rcu_read_unlock();
	return p;
}

/* ------------------------------------------------------------------------ */
/* 常驻 VIP（common_persist_vip_task / clear_persist_vip_task）               */
/* ------------------------------------------------------------------------ */

/*
 * 语义取自 sheng metis.ko 的反汇编（报告 147 §3）：写 pid（%d，0 -> -EINVAL），
 * find_task_by_vpid 只标记**这一个线程**（init 的 writepid 写的是 SF 主线程 tid==tgid，
 * 不遍历线程组），槽里已有 -> -EEXIST，满 -> -ENOSPC，无此线程 -> -ESRCH；
 * 读出 = 空格分隔的 pid 列表，空则 "empty"。
 * 与 sheng 不同的是：槽按 task_struct 而不是 pid 数值去重（pid 重用安全），
 * 线程退出后槽自动回收（sheng 无此证据）。
 */
static int mpersist_set(pid_t pid)
{
	struct task_struct *p = metis_find_get(pid);
	char comm[TASK_COMM_LEN];
	int i, slot = -1, ret = 0;

	if (!p)
		return -ESRCH;
	if ((p->flags & PF_KTHREAD) || metis_task_gone(p)) {
		ret = -ESRCH;
		goto out_put;
	}

	spin_lock(&mvip_lock);
	/* 总开关在锁内复查，与 mvip_set 同理 */
	if (!READ_ONCE(metis_compat_enable)) {
		ret = -EPERM;
		goto out_unlock;
	}
	for (i = 0; i < MPERSIST_MAX; i++) {
		if (mpersist_tbl[i] == p) {
			ret = -EEXIST;
			goto out_unlock;
		}
		if (!mpersist_tbl[i] && slot < 0)
			slot = i;
	}
	if (slot < 0) {
		ret = -ENOSPC;
		goto out_unlock;
	}
	mpersist_tbl[slot] = p;		/* 引用转交给槽 */
	mpersist_cnt++;
	get_task_comm(comm, p);		/* 解锁后槽的引用可能被回收，日志用副本 */
	migt_set_xr_vip(p, XR_VIP_SRC_PERSIST);
	atomic_inc(&c_vip_set);
	mvip_arm_locked(jiffies + MVIP_SCAN_MAX);	/* 武装退出回收 */
out_unlock:
	spin_unlock(&mvip_lock);
	if (!ret) {
		pr_info("persist VIP set: pid=%d comm=%s\n", pid, comm);
		return 0;
	}
out_put:
	put_task_struct(p);
	return ret;
}

static int mpersist_clear(pid_t pid)
{
	struct task_struct *drop = NULL;
	int i;

	spin_lock(&mvip_lock);
	for (i = 0; i < MPERSIST_MAX; i++) {
		struct task_struct *t = mpersist_tbl[i];

		if (t && task_pid_nr(t) == pid) {
			migt_clear_xr_vip(t, XR_VIP_SRC_PERSIST);
			drop = t;
			mpersist_tbl[i] = NULL;
			mpersist_cnt--;
			atomic_inc(&c_vip_clr);
			break;
		}
	}
	spin_unlock(&mvip_lock);
	if (!drop)
		return -ENOENT;
	pr_info("persist VIP cleared: pid=%d\n", pid);
	put_task_struct(drop);
	return 0;
}

static int persist_vip_set(const char *val, const struct kernel_param *kp)
{
	int pid, ret;

	ret = kstrtoint(val, 10, &pid);
	if (ret)
		return ret;
	if (pid < 1)
		return -EINVAL;
	return mpersist_set(pid);
}

static int persist_vip_get(char *buf, const struct kernel_param *kp)
{
	int i, n = 0;

	spin_lock(&mvip_lock);
	for (i = 0; i < MPERSIST_MAX; i++)
		if (mpersist_tbl[i] && !metis_task_gone(mpersist_tbl[i]))
			n += scnprintf(buf + n, PAGE_SIZE - n, "%d ",
				       task_pid_nr(mpersist_tbl[i]));
	spin_unlock(&mvip_lock);
	if (!n)
		return scnprintf(buf, PAGE_SIZE, "empty\n");
	buf[n - 1] = '\n';
	return n;
}

static const struct kernel_param_ops persist_vip_ops = {
	.set = persist_vip_set,
	.get = persist_vip_get,
};
module_param_cb(common_persist_vip_task, &persist_vip_ops, NULL, 0644);
MODULE_PARM_DESC(common_persist_vip_task, "write a pid: mark that thread as resident VIP (max 8, auto-released on exit); read: pid list or 'empty'");

static int persist_vip_clear_set(const char *val, const struct kernel_param *kp)
{
	int pid, ret;

	ret = kstrtoint(val, 10, &pid);
	if (ret)
		return ret;
	if (pid < 1)
		return -EINVAL;
	return mpersist_clear(pid);
}

static const struct kernel_param_ops persist_vip_clear_ops = {
	.set = persist_vip_clear_set,
};
module_param_cb(clear_persist_vip_task, &persist_vip_clear_ops, NULL, 0200);

/*
 * surfaceflinger 自动登记常驻 VIP（取代用户态守护进程写 common_persist_vip_task）。
 *
 * 挂在 sched_process_exec tracepoint：exec 成功后 current 已是新映像，
 * 判据 = bprm->filename 为 /system/bin/surfaceflinger 且 euid==system(1000)，
 * 避免误伤同名的其他进程。之后走与写 pid 完全相同的 mpersist_set()：
 *   - 槽管理/回收不变；SF 重启 = 新 exec = 新 task，旧线程由 mvip_reap 在 <=5 s 内回收；
 *   - init 的 writepid 若已登记同一 task，这里得到 -EEXIST，属良性，静默忽略；
 *   - 探针在 exec 路径、禁抢占上下文，mpersist_set 只用自旋锁、不睡眠，满足要求。
 * 禁用：echo 0 > /sys/module/metis/parameters/auto_sf_vip（只影响之后的 exec）。
 */
static int auto_sf_vip = 1;
module_param(auto_sf_vip, int, 0644);
MODULE_PARM_DESC(auto_sf_vip, "1: register /system/bin/surfaceflinger (euid system) as resident VIP at exec (default 1)");

static void metis_sf_exec_probe(void *data, struct task_struct *p,
				pid_t old_pid, struct linux_binprm *bprm)
{
	int ret;

	if (!READ_ONCE(auto_sf_vip) || !bprm || !bprm->filename ||
	    strcmp(bprm->filename, "/system/bin/surfaceflinger") ||
	    !uid_eq(current_euid(), KUIDT_INIT(1000)))
		return;
	ret = mpersist_set(task_pid_vnr(current));
	if (ret && ret != -EEXIST)
		pr_warn("auto sf VIP: mpersist_set failed: %d\n", ret);
}

/* 与 xr_fbt 一致：uid 0/1000，或与目标线程同 uid */
static bool metis_caller_may(struct task_struct *p)
{
	kuid_t me = current_uid();

	if (uid_eq(me, KUIDT_INIT(AID_ROOT)) || uid_eq(me, KUIDT_INIT(AID_SYSTEM)))
		return true;
	return uid_eq(me, task_uid(p));
}

static bool metis_caller_privileged(void)
{
	kuid_t me = current_uid();

	return uid_eq(me, KUIDT_INIT(AID_ROOT)) || uid_eq(me, KUIDT_INIT(AID_SYSTEM));
}

/*
 * 目标是别的线程（nr7/8/12）。val 的单位是 unit_ms（nr7 秒=1000，nr8/12 毫秒=1），
 * 换算成毫秒后夹到 [lo_ms, hi_ms]；val<1 按 1 处理（nr7 的 val=0 取 1 秒【确认】）。
 */
static long metis_vip_req(void __user *uarg, unsigned int lo_ms, unsigned int hi_ms,
			  unsigned int unit_ms)
{
	struct metis_req req;
	struct task_struct *p;
	unsigned int val, ms;
	int ret;

	if (copy_from_user(&req, uarg, sizeof(req))) {
		atomic_inc(&c_reject);
		return -EFAULT;
	}
	if (req.tid < 1) {
		atomic_inc(&c_reject);
		return -EINVAL;
	}
	p = metis_find_get(req.tid);
	if (!p || (p->flags & PF_KTHREAD) || !metis_caller_may(p) || metis_task_gone(p)) {
		if (p)
			put_task_struct(p);
		atomic_inc(&c_reject);
		return -EINVAL;
	}
	val = req.val < 1 ? 1 : min_t(unsigned int, req.val, hi_ms / unit_ms);	/* 先封顶，免得乘法溢出 */
	ms = clamp(val * unit_ms, lo_ms, hi_ms);
	ret = mvip_set(p, ms, !metis_caller_privileged());
	put_task_struct(p);
	/* 超配额、总开关刚关闭：只存不生效，对用户态仍返回 0（与 xr_fbt 一致，避免刷日志） */
	return (ret == -ENOSPC || ret == -EPERM) ? 0 : ret;
}

static long metis_vip_clear_req(void __user *uarg)
{
	__s32 tid;
	struct task_struct *p;

	if (copy_from_user(&tid, uarg, sizeof(tid))) {
		atomic_inc(&c_reject);
		return -EFAULT;
	}
	if (tid < 1) {
		atomic_inc(&c_reject);
		return -EINVAL;
	}
	p = metis_find_get(tid);
	if (!p || !metis_caller_may(p)) {
		if (p)
			put_task_struct(p);
		atomic_inc(&c_reject);
		return -EINVAL;
	}
	mvip_clear(p);
	put_task_struct(p);
	return 0;
}

static long metis_do_ioctl(unsigned int cmd, unsigned long arg)
{
	void __user *uarg = (void __user *)arg;

	atomic_inc(&c_ioctl);
	if (!READ_ONCE(metis_compat_enable)) {
		atomic_inc(&c_gated);
		return -ENOTTY;
	}
	if (!READ_ONCE(mi_fboost_enable)) {
		atomic_inc(&c_gated);
		return -EPERM;		/* sheng 返回 -1 【确认】 */
	}

	switch (cmd & 0xff) {
	case 0:
	case 6:
		boost_start();
		return 0;
	case 3:
		/*
		 * 帧结束：sheng 只在"已超过 mi_boost_duration"时才撤销，而那正是回落
		 * work 在做的事【确认】；这里不立即撤销，避免每帧 start/stop 造成
		 * cpufreq_update_policy 抖动。boost 在最后一次 nr0/6 之后
		 * mi_boost_duration ms 自动回落。
		 */
		return 0;
	case 1:
	case 2:
		/* 当前线程，1 秒；每帧调用即每帧刷新到期时间 */
		mvip_set(current, 1000, !metis_caller_privileged());
		return 0;
	case 7:		/* {tid,秒}，夹到 1..119 秒 */
		return metis_vip_req(uarg, 1000, 119000, 1000);
	case 8:		/* {tid,ms}，夹到 200..500 ms */
		return metis_vip_req(uarg, 200, 500, 1);
	case 12:	/* {tid,ms}，夹到 4..100 ms */
		return metis_vip_req(uarg, 4, 100, 1);
	case 9:
	case 13:
		return metis_vip_clear_req(uarg);
	default:	/* 4/5/10/11 与 nr>13 */
		return 0;
	}
}

static long metis_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	return metis_do_ioctl(cmd, arg);
}

#ifdef CONFIG_COMPAT
static long metis_compat_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	return metis_do_ioctl(cmd, (unsigned long)compat_ptr(arg));
}
#endif

static int metis_open(struct inode *inode, struct file *f)
{
	return 0;	/* 无状态：每帧 open/ioctl/close 不分配任何东西 */
}

static const struct file_operations metis_fops = {
	.owner		= THIS_MODULE,
	.open		= metis_open,
	.unlocked_ioctl	= metis_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= metis_compat_ioctl,
#endif
	.llseek		= noop_llseek,
};

static struct miscdevice metis_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "metis",
	.fops	= &metis_fops,
	.mode	= 0666,
};

static int __init metis_compat_init(void)
{
	int ret;

	boost_wq = alloc_workqueue("metis_boost", WQ_HIGHPRI | WQ_UNBOUND, 1);
	if (!boost_wq)
		return -ENOMEM;
	ret = cpufreq_register_notifier(&metis_adjust_nb, CPUFREQ_POLICY_NOTIFIER);
	if (ret)
		goto err_wq;
	ret = misc_register(&metis_misc);
	if (ret)
		goto err_nb;
	ret = register_trace_sched_process_exec(metis_sf_exec_probe, NULL);
	if (ret)
		pr_warn("sched_process_exec probe not registered: %d (auto_sf_vip inactive)\n", ret);
	WRITE_ONCE(metis_inited, true);
	pr_info("loaded: /dev/metis subset (nr0-3,6-9,12,13), compat_enable=%d fboost_enable=%d persist_vip_slots=%d\n",
		READ_ONCE(metis_compat_enable), READ_ONCE(mi_fboost_enable), MPERSIST_MAX);
	return 0;
err_nb:
	cpufreq_unregister_notifier(&metis_adjust_nb, CPUFREQ_POLICY_NOTIFIER);
err_wq:
	destroy_workqueue(boost_wq);
	return ret;
}

static void __exit metis_compat_exit(void)
{
	WRITE_ONCE(metis_inited, false);
	unregister_trace_sched_process_exec(metis_sf_exec_probe, NULL);
	tracepoint_synchronize_unregister();
	misc_deregister(&metis_misc);
	cancel_delayed_work_sync(&boost_off_work);
	boost_stop();
	flush_workqueue(boost_wq);
	cpufreq_unregister_notifier(&metis_adjust_nb, CPUFREQ_POLICY_NOTIFIER);
	destroy_workqueue(boost_wq);
	mvip_reap(true);
	cancel_delayed_work_sync(&mvip_work);
}

module_init(metis_compat_init);
module_exit(metis_compat_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("metis.ko minimal-subset compatibility (/dev/metis) for 4.19");
