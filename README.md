# Linux kernel for Xiaomi Pad 5 Pro (elish)

适用于小米平板 5 Pro 11 英寸 Wi-Fi 版（`elish`，SM8250）的 Linux 4.19 内核，面向 HyperOS 4（Android 17 / API 37）。默认分支 `android17`，当前版本串为 `4.19.325-cip136-st20-elish`。

## 适配范围

| 底包 | 说明 |
| --- | --- |
| `OS4.0.6.10.XLZCNXM` | 当前主要使用与测试的底包 |
| `OS4.0.4.7.XLZCNXM` | 厂商分区的基线版本 |

启动镜像须匹配具体底包的 ramdisk 和启动链。其他机型、原厂 ROM 和其他底包未验证。本仓库只提供内核源码和配置，不含刷机包。

## 相对基线的主要改动

- **调度与 QoS**：内置 `xr_fbt`（`/dev/xr_fbt`，对齐官方 QoS ioctl），`metis` 开机时把 surfaceflinger 注册为常驻 VIP；`walt_low_latency_task_threshold` 默认 325，`qos_rt` 默认 1，桌面提频通道 `nr12` 默认关闭（与官方行为一致）。
- **旁路充电**：`power: smb5` 增加旁路充电节点（自定义增强，非官方功能）。
- **游戏手柄**：`hid-nintendo`、`hid-microsoft`、`xpad` 同步到上游 6.1.150，并为 SPI 校准区为空的第三方手柄加了摇杆中心回退。
- **容器**：droidspaces 所需的内核配置与补丁。
- **其他**：`/proc/mv`（物理内存档位）、SoundTrigger LSM 32/64 位参数兼容、xHCI 挂起回退修复、GPU 调速与 f2fs 预读调整。

## 构建

使用 Clang/LLD 与仓库内的配置：基线配置为 [`arch/arm64/configs/elish_baseline_defconfig`](arch/arm64/configs/elish_baseline_defconfig)，带 droidspaces 的配置为 `elish_droidspaces_defconfig`。构建命令、版本串的处理和回滚见[构建说明](BUILD.md)。

发布版本串固定为 `4.19.325-cip136-st20-elish`，编译者显示为 `build@kernel`。

## 上游与许可证

内核以 LineageOS SM8250 的 `lineage-24.0` 为基线，并合入 Android 17 的小米设备兼容代码。本仓库是 fork，早期适配来自 GitHub 页面顶部 "forked from" 所指的仓库。

内核整体采用 GPLv2，含 Linux 系统调用例外。各文件的许可证以其 SPDX 标记为准。[内核许可说明](COPYING)
