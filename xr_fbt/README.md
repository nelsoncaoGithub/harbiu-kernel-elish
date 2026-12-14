# xr_fbt：4.19 内核 out-of-tree 可加载模块（/dev/xr_fbt）

状态：**源码草稿，未上机、未在 CI 环境验证**。已按审查报告 `分析报告\20-xr_fbt模块审查.md` §9 补丁 A–G 修订（见第 11 节）。修订后未重新编译。早先作者曾在 WSL 用 aarch64-linux-gnu-gcc 11 编出 `.ko`，那只是语法检查：没有 Module.symvers，MODVERSIONS 的 CRC 没有校验；而且运行内核是 clang 构建（`CONFIG_CC_IS_CLANG=y`），**gcc 产物一律不得上机**（见第 6 节）。

模块**不含任何 GPU 相关动作**。实验已证明给 GPU 抬最低频率没有额外收益，以后也不要加。

## 1. 用途

桌面进程（libhyper_os_flutter.so）每帧对 1.ui / 1.raster 线程发 `ioctl(/dev/xr_fbt, 0x4018780C)`。本模块响应它：

- v0（默认）：空壳。GET_SUPPORT 回 1（引擎因此启用 `UclampCpuBoost*`），SET_MIN 只校验+计数+限频日志。
- v1 动作（运行时可写，默认全关）：
  - `act_sched=1`：SET_MIN(7) 给目标线程写 per-task boost `TASK_BOOST_ON_MID`，SET_MIN(0) 清除。
  - `act_freq=1`：SET_MIN(7) 的 0→1 边沿异步抬 policy4 的最低频率到 `freq_khz`；1→0 经 `hold_ms` 滞回后撤销。

动作目标来自设备实验（cpuset 绑 cpu4-7 + policy4 min=1574400：120Hz 卡顿占比 8.52%→5.11%；只抬频无效、只放核小幅改善）。**重要假设（待实机验证）**：用户态实验是 cpuset 硬绑 cpu4-7（含 cpu7），内核里的 `TASK_BOOST_ON_MID` 只是"选核起点抬到中核簇 + 小核上判 misfit，下个 tick 迁移"（doc 19 §1.5），不是硬绑，且最终落 cpu4-6 还是 cpu7 取决于空闲/负载。两者不等价，实验收益不保证复现。

## 2. 协议

```
#define XR_FBT_IOCTL _IOW('x', 12, struct xr_fbt_req)     /* 0x4018780C, 24 B */
struct xr_fbt_req { u32 op; u32 tid; u32 val; u32 pad; u64 out; };
```
| 项 | 行为 |
|---|---|
| cmd != 0x4018780C | -ENOTTY |
| copy_from_user 失败 | -EFAULT |
| op=0 GET_SUPPORT | `put_user(1, out)`，返回 0；out 为 NULL/非法 -EFAULT |
| op=1 SET_MIN | 不访问 out；val 只接受 7/0，否则 -EINVAL；pad 忽略 |
| 其他 op | -EINVAL |
| SET_MIN tid 找不到 | -ESRCH（val=0 时顺带清理已死线程遗留的槽） |
| SET_MIN 目标 tgid != 调用者 tgid | -EPERM（`allow_cross=1` 可放宽，仅调试）。注意：调用者是看门狗线程，故比较 `t->tgid == current->tgid`，不是 `t == current` |
| 槽位表满（16 个不同线程同时持有），或该目标所属进程（tgid）已占 4 个槽 | -EBUSY（引擎视为失败，不会再发配对的 SET_MIN(0)）。只在 act_sched/act_freq 至少一个开着时才建槽，v0 不会返回它 |

引擎只在首次 GET_SUPPORT 并缓存，故模块和节点必须在桌面进程首帧前就绪，否则要重启桌面进程。

## 3. 参数（/sys/module/xr_fbt/parameters/，0644 可写；insmod 时也可带）

| 参数 | 默认 | 含义 |
|---|---|---|
| act_sched | 0 | 1 = 写 per-task boost（TASK_BOOST_ON_MID） |
| act_freq | 0 | 1 = 异步抬 policy 最低频率 |
| allow_cross | 0 | 1 = 允许跨进程目标（调试） |
| boost_ms | 100 | per-task `boost_period` 兜底过期，夹到 1..1000（0 会变成"永不过期"，所以不允许） |
| boost_keep_ms | 0 | SET_MIN(0) 时不立刻清除，改为保留这么久（0..200）。doc 19 §1.6 推测立即清除会让下一帧起点失去 boost，需实测 |
| freq_khz | 1574400 | 临时 min 频率；必须是 `scaling_available_frequencies` 中的档位（未验证 1574400 在 policy4 表里） |
| cluster_cpu | 4 | 目标 policy 内任一 CPU（policy4 = cpu4-6） |
| hold_ms | 15 | 1→0 后撤销前的滞回（0..200） |
| max_ms | 200 | 任一"被持有"的请求最长保持时间，超过强制释放（10..5000）。引擎自身没有 max 时长保护 |
| debug | 0 | 1 = 每次 SET_MIN 打一行限频日志（`pr_info_ratelimited`）。默认关，避免长期刷 dmesg |

只读计数器（同目录，0444）：`cnt_get`、`cnt_set7`、`cnt_set0`、`cnt_reject`（所有错误返回）、`cnt_boost_set`、`cnt_boost_clr`、`cnt_boost_foreign`（目标已有他人设置的 boost，跳过未覆盖）、`cnt_freq_raise`、`cnt_freq_release`、`cnt_slot_full`（全局槽满或每进程 4 槽配额满）、`cnt_timeout`（max_ms 强制释放次数）、`cnt_held`（当前被持有槽数=频率引用计数）。运行内核 `CONFIG_DEBUG_FS` 未开（running_config.txt 无该项），故不用 debugfs。

## 4. 设计与安全要点

- ioctl 路径：只有原子操作、`slot_lock` 自旋锁（临界区内无睡眠调用）、RCU 读侧、`WRITE_ONCE` 写 3 个字段。不调用 cpufreq，不 kmalloc。
- 时间戳：`sched_clock()` 一律在 `slot_lock` 内取，超时与过期判断用有符号差值（`(s64)(now - t) >= ...`），不会因 u64 相减下溢而误判超时（补丁 A）。
- 频率：`cpufreq_update_policy()` 要 `down_write(policy->rwsem)` + blocking notifier（doc 19 §4.1），只在 workqueue（`WQ_HIGHPRI|WQ_UNBOUND`，max_active=1）里调。kick 时机：持有数 0→1 立即；`act_freq` 开着但尚未施加下限时，每个 SET_MIN(7) 也立即 kick（覆盖"先开 act_sched、后开 act_freq 时 held_cnt 已 >0、不再出现 0→1 边沿"的情况）；1→0 只在 `act_freq` 开着或下限已施加时经 `hold_ms`（`mod_delayed_work`）kick。同一 `delayed_work` 自带合并去重，用户态不可能堆积 work。
- 回收与兜底不依赖 `act_freq`（补丁 C）：worker 每次运行先回收（死线程、超过 max_ms 的持有、已过期的自有 boost），然后只要还有槽就按最早截止时间重新武装（持有槽用 `held_ns+max_ms`，keep/自有 boost 槽用 `boost_exp_ns`），用 `queue_delayed_work`（不 mod），不覆盖 ioctl 刚设的定时器。只开 `act_sched` 时，新建槽会用 `queue_delayed_work` 武装一次回收器（max_ms 后），之后由 worker 自己续期。因此死线程的持有计数一定会归零，"永久 ON_MID"（§风险）也会在 `boost_exp_ns` 后被清掉。
- 释放/施加下限用 policy 内任一在线 CPU（补丁 B）：施加前 `cpufreq_cpu_get(cluster_cpu)` 取 `related_cpus` 记下；施加和释放都在 `get_online_cpus()` 下对该掩码内任一在线 CPU 调 `cpufreq_update_policy`（与 cpu_cooling.c:446-447 锁顺序相同）。`cluster_cpu` 离线时本次不施加、`f_applied` 保持 false，下次 SET_MIN(7) 重试。
- 通知器（CPUFREQ_ADJUST）：只抬 `policy->min`，且**夹到 `policy->max`**。故意不用 `cpufreq_verify_within_limits(policy, min, UINT_MAX)`：它在 max<min 时会把 max 抬到 min（include/linux/cpufreq.h:392-404），可能越过用户/温控上限。回调内不调任何 cpufreq API（持写锁，会死锁）。先读 khz，`smp_rmb()`，再读 cpu，与写侧 `smp_wmb()` 配对（补丁 E）。释放时把 `xr_min_khz=0` 再更新 policy；`policy->user_policy.min` 从未被改，故恢复的是用户原值。
- 目标线程：槽表保存 `struct pid *`（引用计数），**不持有 task_struct 引用**；每次在 `rcu_read_lock()` 内 `pid_task()` 取 task 并就地写字段，线程退出后 `pid_task()` 返回 NULL，槽被回收。槽表固定 16 项，**每个目标进程（tgid）最多 4 个槽**（补丁 D，配额满先回收一次再判断），防止某个进程占满全表让桌面拿到 -EBUSY；同 tid 重复 SET_MIN(7) 复用槽（引用计数不会被刷高）。
- per-task boost 写入顺序：先 `boost_expires`，再 `boost_period`，最后 `boost`（清除反序，并带 `smp_wmb`），遵循 doc 19 §1.4。只清除自己写过的（`boost==ON_MID` 且槽标记 own）；目标线程已有他人 boost（如 `/proc/<tid>/sched_boost`）则不覆盖。`per_task_boost()`（fair.c:3249-3259）自己的惰性清零仍可能与我们的写入交错而丢掉一次 boost（内核无锁设计，无法完全消除）。
- rmmod 清理顺序：`misc_deregister` → 置 stopping → `cancel_delayed_work_sync` → 清掉所有自己写的 boost 并释放槽 → 再 cancel → 撤销频率下限并 `cpufreq_update_policy` → `cpufreq_unregister_notifier`（等待在途回调）→ `destroy_workqueue`。
- **rmmod 前提**：引擎的 fd 永不 close，只要桌面进程还开着 /dev/xr_fbt，模块引用计数非 0，`rmmod` 会失败，返回 **-EWOULDBLOCK（即 EAGAIN，"Resource temporarily unavailable"）**，不是 -EBUSY（kernel/module.c:965-968 `try_stop_module`；-EBUSY 只在模块状态不是 LIVE 等情况下出现，:1027-1031）；运行内核 `CONFIG_MODULE_FORCE_UNLOAD` 未开（running_config.txt:732 `# CONFIG_MODULE_FORCE_UNLOAD is not set`），`rmmod -f` 也不行。卸载前必须先杀/重启桌面进程（和任何打开该节点的进程）。这也是安全保证：在途 ioctl 与 exit 不会并发。
- 已知小窗口：参数写入不触发 kick（刻意，避免 rmmod 与 sysfs 写竞争）。`act_freq` 写 0 后，已抬的频率在下一次 1→0 边沿（经 hold_ms）或 worker 下一次运行（最迟约 `max_ms`，只要还有槽）时撤销；`act_sched` 写 0 后，已写的 boost 最迟在 `boost_ms` 内由内核惰性过期，或由 worker 按 `boost_exp_ns` 清除，或在该线程下次 SET_MIN(0) 时清除。

## 5. 静态审查：用到的内核符号（4.19.325 源码，路径相对 `D:\kernel\harbiu-kernel-elish-android17\harbiu-kernel-elish-android17`）

下表前一部分是代码直接调用的，后一部分来自 `nm -u xr_fbt.o`（gcc 11 交叉编出的目标文件，含编译器/内联展开引入的符号）。**以 CI 用 clang 编出后的 `nm -u` / modpost 输出为准重新核对**。

| 符号 | 导出 | 位置 |
|---|---|---|
| misc_register / misc_deregister | EXPORT_SYMBOL | drivers/char/misc.c:255 / :256 |
| nonseekable_open | EXPORT_SYMBOL | fs/open.c:1320 |
| no_llseek | EXPORT_SYMBOL | fs/read_write.c:234 |
| find_get_pid | EXPORT_SYMBOL_GPL | kernel/pid.c:446 |
| pid_task | EXPORT_SYMBOL | kernel/pid.c:384 |
| put_pid | EXPORT_SYMBOL_GPL | kernel/pid.c:117 |
| get_pid_task（备选，未用） | EXPORT_SYMBOL_GPL | kernel/pid.c:434 |
| find_vpid（备选，未用） | EXPORT_SYMBOL_GPL | kernel/pid.c:314 |
| **find_task_by_vpid / find_get_task_by_vpid** | **未导出** | 定义 kernel/pid.c:395 / :401，声明 include/linux/sched.h:1963；所以改用 find_get_pid + pid_task |
| **set_task_boost** | **未导出，且只改 current** | kernel/sched/core.c:8813-8828；对"看门狗线程发、目标是别的线程"的场景无用，改为直接写 task_struct 字段 |
| sched_clock | EXPORT_SYMBOL_GPL | kernel/sched/clock.c:68（GENERIC_SCHED_CLOCK=y，强符号在 kernel/time/sched_clock.c，导出的是同名符号） |
| __rcu_read_lock / __rcu_read_unlock | EXPORT_SYMBOL_GPL | kernel/rcu/tree_plugin.h:411 / :443 |
| _raw_spin_lock / _raw_spin_unlock | EXPORT_SYMBOL | kernel/locking/spinlock.c:146 / :178 |
| __alloc_workqueue_key（alloc_workqueue） | EXPORT_SYMBOL_GPL | kernel/workqueue.c:4207 |
| destroy_workqueue | EXPORT_SYMBOL_GPL | kernel/workqueue.c:4301 |
| queue_delayed_work_on | EXPORT_SYMBOL | kernel/workqueue.c:1611 |
| mod_delayed_work_on | EXPORT_SYMBOL_GPL | kernel/workqueue.c:1649 |
| delayed_work_timer_fn / init_timer_key | EXPORT_SYMBOL | kernel/workqueue.c:1546 / kernel/time/timer.c:832 |
| cancel_delayed_work_sync | EXPORT_SYMBOL | kernel/workqueue.c:3191 |
| cpufreq_register_notifier / unregister | EXPORT_SYMBOL | drivers/cpufreq/cpufreq.c:1836 / :1876 |
| cpufreq_update_policy | EXPORT_SYMBOL | drivers/cpufreq/cpufreq.c:2395 |
| cpufreq_cpu_get / cpufreq_cpu_put（补丁 B 新增） | EXPORT_SYMBOL_GPL | drivers/cpufreq/cpufreq.c:252 / :266 |
| cpus_read_lock / cpus_read_unlock（补丁 B 新增，`get_online_cpus`/`put_online_cpus` 是 include/linux/cpu.h:143-144 的 inline 包装） | EXPORT_SYMBOL_GPL | kernel/cpu.c:295 / :307 |
| cpumask_next_and（补丁 B 新增，`cpumask_any_and` 宏展开，include/linux/cpumask.h:596/:605） | EXPORT_SYMBOL | lib/cpumask.c:42 |
| __cpu_online_mask（补丁 B 新增，`cpu_online_mask`） | EXPORT_SYMBOL | kernel/cpu.c:2429 |
| module_layout | modpost 自动加入的 CRC 检查 | - |
| cpufreq_verify_within_limits | static inline（不涉及符号，且被刻意不用） | include/linux/cpufreq.h:392-404 |
| __msecs_to_jiffies | EXPORT_SYMBOL | kernel/time/time.c:598 |
| printk / ___ratelimit / scnprintf | EXPORT_SYMBOL | kernel/printk/printk.c:2055 / lib/ratelimit.c:76 / lib/vsprintf.c:2547 |
| param_ops_int | EXPORT_SYMBOL（宏） | kernel/params.c:236 |
| __cpu_possible_mask | EXPORT_SYMBOL | kernel/cpu.c:2426 |
| __arch_copy_from_user | EXPORT_SYMBOL | arch/arm64/kernel/arm64ksyms.c:39 |
| memset | EXPORT_SYMBOL | arch/arm64/kernel/arm64ksyms.c:59 |
| __stack_chk_fail / __stack_chk_guard | EXPORT_SYMBOL | kernel/panic.c:742 / arch/arm64/kernel/process.c:68（运行配置 STACKPROTECTOR_STRONG=y） |
| cpu_hwcaps / cpu_hwcap_keys / arm64_const_caps_ready | EXPORT_SYMBOL | arch/arm64/kernel/cpufeature.c:56 / :95 / :1849（put_user/copy 的 PAN/UAO alternative 引入） |
| __this_module | 模块自带 | - |

结论：**全部必需符号均已导出，没有 CRC 缺失风险点**；但 GPL-only 符号很多，所以 `MODULE_LICENSE("GPL")` 必须保持。

task_struct 字段：`int boost; u64 boost_period; u64 boost_expires;` 在 include/linux/sched.h:883-885，**不在 `#ifdef CONFIG_SCHED_WALT` 内**（WALT 的 ravg 从 :886 才开始）；`enum task_boost_type`（含 `TASK_BOOST_ON_MID=1`）在 :119-126。读点 `per_task_boost()` 在 kernel/sched/fair.c:3249，SMP 下起作用（运行配置 SMP=y）。字段偏移取决于配置，必须用与运行内核完全相同的 `.config` 编译；`pid_task()` 等原型含 task_struct，其 CRC 理论上会因布局差异而不同（genksyms 展开结构体），可借此在 insmod 时拦截（**未验证**）。

## 6. 构建（给 CI）

前提：
1. 内核源码与运行内核**同一提交、同一 .config**（`/proc/config.gz` 导出，即 `D:\sched-adapt\running_config.txt`）。
2. 使用同一次构建产出的 `Module.symvers` 与 generated 头（`modules_prepare` 之后）。没有它，MODVERSIONS 下 insmod 会报 "disagrees about version of symbol"/"Unknown symbol"。
3. vermagic 必须**逐字**是 `4.19.325-cip136-st20-harbiu.1.1.0-rc.1-20261130 SMP preempt mod_unload modversions aarch64`。scripts/setlocalversion 在非 git 树或脏树、且 `LOCALVERSION` 未设置时会在末尾追加 `+`（早先 WSL 非 git 环境的产物就是 `...20261130+ SMP ...`）。**CI 构建必须使用干净的 git 检出，或固定 `LOCALVERSION=`（命令行显式置空）**，并在产物上运行 `modinfo -F vermagic xr_fbt.ko` 与上面的字符串比对，不一致不得上机。
4. 工具链：运行内核由 **ZyC clang 16.0.6** 构建（`CONFIG_CC_IS_CLANG=y`、`CONFIG_CLANG_VERSION=160006`），模块必须用同一版本 clang 构建。**不要用 gcc 构建上机产物**：用 gcc 处理 `CC_IS_CLANG` 的 .config 时 syncconfig 会改写配置，生成的头文件与运行内核不一致。本机的 aarch64-linux-gnu-gcc 最多用于语法检查，其产物不得上机。运行配置无 LTO/CFI/ShadowCallStack（`CONFIG_LTO_NONE=y`，`# CONFIG_LTO_CLANG is not set`、`# CONFIG_SHADOW_CALL_STACK is not set`）。
5. 必须带 `CROSS_COMPILE`/`CLANG_TRIPLE`：该 4.19 树的顶层 Makefile 只在 `CROSS_COMPILE` 非空时才给 clang 加 `--target=...`（Makefile:761-764）；`LLVM=1` 只替换 CC/LD/AR 等（Makefile:384-393），不推导目标三元组。缺了它 clang 会按宿主 x86_64 编译，构建失败。

```
# ZyC clang 16.0.6 在 PATH 最前；内核已在 <kdir> 里按同提交、同配置构建过：
make -C <kernel build dir> M=<path>/xr_fbt ARCH=arm64 LLVM=1 \
     CROSS_COMPILE=aarch64-linux-gnu- CLANG_TRIPLE=aarch64-linux-gnu- \
     LOCALVERSION= modules
# 或在本目录：
make KDIR=<kernel build dir> ARCH=arm64 LLVM=1 \
     CROSS_COMPILE=aarch64-linux-gnu- CLANG_TRIPLE=aarch64-linux-gnu- LOCALVERSION=
# 比对：
modinfo -F vermagic xr_fbt.ko
# 期望：4.19.325-cip136-st20-harbiu.1.1.0-rc.1-20261130 SMP preempt mod_unload modversions aarch64
```
产物 `xr_fbt.ko`。构建后 `llvm-nm -u xr_fbt.ko`（或 `aarch64-linux-gnu-nm -u`）与第 5 节核对，确认没有表外的未定义符号。

## 7. 加载、验证（草案，未执行）

### 7.1 首次 insmod 的最低风险顺序（v0，不带任何参数）

v0 下只执行：init 里 `alloc_workqueue`、注册 cpufreq 通知器（`xr_min_khz==0` 时立即返回 `NOTIFY_DONE`）、`misc_register`；ioctl 里 GET_SUPPORT 只 `put_user`，SET_MIN 只做 `find_get_pid`、tgid 校验、锁内查槽后返回 0，不建槽、不写 task 字段、不调 cpufreq。

1. 先确认 `modinfo -F vermagic xr_fbt.ko` 与第 6 节字符串完全一致（clang 16.0.6 产物，不是 gcc 产物）。
2. **桌面进程开着的时候 insmod，先不要重启桌面。** 引擎只在首次 GET_SUPPORT 时 open 并缓存结果；当时节点不存在，所以它已缓存"不支持"，不持有 fd。这一步只验证加载、节点、参数目录和 dmesg，模块不会收到 ioctl。
3. **立刻 `rmmod xr_fbt`，验证卸载路径。** 此时没有任何 fd，应当成功；dmesg 见 "unloaded"。
4. 再次 insmod，然后**重启桌面进程**，让引擎重新 GET_SUPPORT；看计数器：`cnt_get≥1`、`cnt_set7≈cnt_set0`、`cnt_reject==0`。
5. 从这一步起桌面持有 fd：要卸载必须先停掉桌面进程，否则 rmmod 返回 EWOULDBLOCK（见第 8 节）。
6. 开 `act_*` 之前：先只开 `act_sched=1` 观察；再开 `act_freq=1`，开之前确认 `cat /sys/devices/system/cpu/cpu4/online` 稳定为 1，且 1574400 在 policy4 的 `scaling_available_frequencies` 中。

```
adb push xr_fbt.ko /data/local/tmp/
adb shell su -c 'insmod /data/local/tmp/xr_fbt.ko'            # v0 空壳
adb shell su -c 'ls -lZ /dev/xr_fbt'
adb shell su -c 'rmmod xr_fbt'                                 # 桌面尚未持有 fd，应成功
adb shell su -c 'insmod /data/local/tmp/xr_fbt.ko'            # 然后重启桌面进程
```

### 7.2 节点权限、SELinux 与观测
- 节点权限：模块里 `.mode=0666`，但 Android 的 ueventd 对未在 ueventd.rc 列出的节点通常会按自己的默认（0600 root）重建/修正，所以仍需要 `chmod 666 /dev/xr_fbt`（手工，或 init/ueventd 规则 `/dev/xr_fbt 0666 root root`）。这是一个**未验证**项。
- SELinux（**桌面进程域未验证**，先 `ps -AZ | grep -i home` 确认）：
  ```
  chcon u:object_r:xr_fbt_device:s0 /dev/xr_fbt        # 需先有该 type；或临时用已有的 device 类型
  magiskpolicy --live 'type xr_fbt_device dev_type'
  magiskpolicy --live 'allow <桌面域> xr_fbt_device chr_file { open read write ioctl getattr }'
  magiskpolicy --live 'allowxperm <桌面域> xr_fbt_device chr_file ioctl 0x780c'
  ```
  引擎只 open + ioctl（18 号 §6.5）；`getattr` 是否需要未验证。`allowxperm` 语法以所用 magiskpolicy 版本为准（未验证）。
- 验证（加载后**重启桌面进程**让引擎重新 GET_SUPPORT）：
  1. `cat /sys/module/xr_fbt/parameters/cnt_get` 应 ≥1；`dmesg | grep xr_fbt`（每次 SET_MIN 的日志需 `debug=1` 才打印）。
  2. Perfetto/atrace 出现 `UclampCpuBoost.ui/.raster`、`UclampCpuBoostPending.*`、`UclampMinWatchd` 线程（18 号 §7）。
  3. v0 下 `cnt_set7 ≈ cnt_set0`，`cnt_reject` 应为 0（若 ≠0 看 dmesg；-EPERM/-ESRCH 说明 tgid/tid 假设有误）。
  4. 先开 `act_sched=1`，看 sched trace（`sched_migrate_task`/`sched_switch`）里 1.ui/1.raster 是否被搬到 cpu4-6 及用时；再开 `act_freq=1`，看 `cpu_frequency`/`cpu_frequency_limits` 里 policy4 的 min 是否在 SET_MIN(7) 后升到 `freq_khz`、结束后 ~hold_ms 回落。
  5. 对比 120Hz 卡顿占比（基线 8.52%、实验 5.11%）。

## 8. 卸载与回退

1. `echo 0 > act_sched; echo 0 > act_freq`（立即停止新动作）。
2. 先停掉桌面进程（以及任何打开 /dev/xr_fbt 的进程）释放 fd，再 rmmod。否则 rmmod 返回 EWOULDBLOCK（"Resource temporarily unavailable"），不是 EBUSY；无 FORCE_UNLOAD，`rmmod -f` 也无效。
   注意：桌面进程被系统自动拉起后会重新 GET_SUPPORT 并再次 open 节点。停进程与 rmmod 最好放在同一条 `su -c` 里紧接着执行；若仍返回 EWOULDBLOCK，用 `ls -l /proc/*/fd 2>/dev/null | grep xr_fbt` 找出持有者后重试。
3. `rmmod xr_fbt`；确认 `scaling_min_freq`/`cpuinfo` 回到原值，`/proc/<tid>/sched_boost` 为 0，`dmesg | tail` 见 "unloaded"。
4. 引擎因 GET_SUPPORT 结果已缓存为"支持"，卸载后同一进程里 SET_MIN 会 ioctl 失败（打日志、不 crash）；重启桌面进程后恢复"不支持"。

## 9. 风险

- 节点 0666 + 同进程校验后，任意 app 可对自己线程拉 policy4 下限：靠 SELinux 只放行桌面域；`max_ms` 和 `freq_khz` 上限兜底（通知器夹到 policy->max）。模块内的纵深防御只有每进程 4 槽配额（防止占满全表让桌面拿到 -EBUSY），挡不住"别的进程反复对自己的线程发 7 把 policy4 下限一直抬着"，这一点仍需 SELinux。
- 与 `per_task_boost()` 惰性清零的写写竞争（审查报告 §1.4）在无锁设计下无法根除，可能留下 `boost=ON_MID, period=0` 的永不过期状态；现由 worker 在 `boost_exp_ns` 之后调用 `boost_clear`（不依赖 period）兜底清除，前提是该槽还在（rmmod 时也会清）。
- 与厂商 HAL/用户态冲突：若别处也写 `scaling_min_freq`、`/proc/*/sched_boost`、`sched_boost`，会互相覆盖（未验证）。我们对已有他人 boost 的线程不覆盖。
- `cpufreq_update_policy` 会调所有 ADJUST 通知器（migt、cpu-boost、thermal），并 `cpufreq_update_current_freq`（读硬件频率，`WARN_ON(!cur)`）；开销为估计值（几十~几百 µs），未实测。SET_MIN(0) 可能由帧线程在 EndFrame 发出，本模块在该路径只做原子操作与一次 `mod_delayed_work`。
- `freq_khz` 不在频率表内：`cpufreq_frequency_table_verify`（drivers/cpufreq/freq_table.c:69-98）在 [min,max] 内无表项时会把 `policy->max` 抬到下一档，可能越过上限；务必用表内档位。
- policy4 只覆盖 cpu4-6，cpu7 在独立 policy，不受影响；实验里用户态绑了 cpu7，而 ON_MID 也许把线程放到 cpu7，这时频率下限抬了 policy4 对它无效（未验证）。
- 引擎一旦在 `GET_SUPPORT` 得到"支持"，每帧至少 2 线程 × 2 次 ioctl（≥5 ms 段）；ioctl 自身开销未实测。

## 10. 必须实机验证清单

1. 构建：clang 16.0.6 + `CROSS_COMPILE`/`CLANG_TRIPLE` 命令确实能编过（源码推断，未实测）；`modinfo -F vermagic` 逐字一致；`K/` 源码与运行内核是同一提交（决定 CRC 与 task_struct 布局）；insmod 不报 "disagrees about version"/"Unknown symbol"。修订后的代码**未编译过**，首次 CI 构建要看有无 warning。
2. 第 7.1 节顺序：v0 insmod → 立即 rmmod 成功 → 再 insmod + 重启桌面 → 计数器符合预期。
3. `/dev/xr_fbt` 实际权限（ueventd）与 SELinux 标签；桌面进程域、`allowxperm` 规则写法；GET_SUPPORT 在首帧前就绪。
4. SET_MIN 的调用者/目标 tgid 假设（`cnt_reject` 为 0）；每进程 4 槽配额对桌面够用（ui + raster，`cnt_slot_full` 应为 0）。
5. ON_MID 实际落点（cpu4-6 还是 cpu7）、迁移延迟（≤1 tick + stopper）、`boost_keep_ms`（建议测 0/20/40）是否有益。
6. 只开 `act_sched=1` 时：线程退出或停发 SET_MIN(0) 后 `cnt_held` 能回到 0、`cnt_timeout` 增长合理；之后再开 `act_freq=1`，下一次 SET_MIN(7) 后 `cnt_freq_raise` 增长、policy4 min 抬起（补丁 C）。
7. `cpu4` 是否会被 hotplug（不只是 core_ctl isolate）；cpu4 离线、cpu5/6 在线时释放能否让 policy4 min 回落（补丁 B）。
8. `cpufreq_update_policy` 实际耗时/抖动、policy4 是否 fast_switch、释放后回落时间；1574400 是否在频率表内。
9. 厂商用户态是否同时写 boost/min_freq；core_ctl isolation 路径不涉及 `policy->rwsem`（未逐行核对）。
10. rmmod 流程（先停桌面进程，否则 EWOULDBLOCK）与 `dmesg` 无 WARN；cpufreq/boost 状态完全恢复。
11. 120Hz 卡顿占比是否复现 8.52%→5.11% 级别的改善（不保证）。

## 11. 修订记录（按审查报告 20 号 §9）

| 补丁 | 内容 |
|---|---|
| A | `sched_clock()` 移到 `slot_lock` 内（worker、ioctl 两处）；超时/过期改为有符号差值比较 |
| B | 施加前记录 policy 的 `related_cpus`；施加/释放都在 `get_online_cpus()` 下对其中任一在线 CPU 调 `cpufreq_update_policy`；`cluster_cpu` 离线时不施加，下次重试 |
| C | worker 对持有槽（max_ms）与自有 boost 槽（`boost_exp_ns`）统一按最早截止时间续期，不再依赖 `act_freq`；`act_freq` 开着但未施加时 SET_MIN(7) 也 kick；1→0 只在需要时 kick；只开 act_sched 时新建槽武装回收器（用 `queue_delayed_work`，不推迟已有更早的定时器） |
| D | 每个目标 tgid 最多 4 个槽，配额满时先回收一次再判断，仍满返回 -EBUSY 并计入 `cnt_slot_full` |
| E | 通知器在读 khz 与 cpu 之间加 `smp_rmb()` |
| F | Makefile / 第 6 节构建命令加 `CROSS_COMPILE`、`CLANG_TRIPLE`、`LOCALVERSION=`；明确 clang 16.0.6、gcc 产物不得上机、CI 用干净 git 检出或固定 LOCALVERSION 并用 `modinfo -F vermagic` 比对 |
| G | 每帧日志改由 `debug` 参数控制（默认 0） |
| 文档 | rmmod 返回值改为 EWOULDBLOCK；新增 7.1 首次 insmod 顺序；扩充实机验证清单；声明不含 GPU 动作 |

v0 默认行为不变（`act_sched=0 act_freq=0` 时不建槽、不写 task、不调 cpufreq）；ioctl 协议不变。
