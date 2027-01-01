# 2027-01-01 DRM 两对象提交实验死机

## 结论

本次死机对应 `LS_KTool_plane` 的稳态两对象提交实验。进程 PID 1017 先在 `drm_atomic_helper_swap_state` 连续触发 CRTC、plane 旧状态失效报警；约 0.68 秒后，PID 1173 的 `crtc_commit:205` 在线程内准备 writeback kickoff 时读取空指针，最终 kernel panic。

本轮实验省略了稳态提交中的 connector，撤掉了 [2026-12-29 已记录的 connector 优先锁顺序修复](drm_atomic_panic_20261229.md)。这项修改错误地把并发安全约束当作冗余操作。已恢复 `connector CRTC_ID -> plane -> CRTC OUT_FENCE_PTR`，收紧不上屏回归，并重建用户态基线；内核继续只按注册 mm 放行权限。

本次重新出现了旧案相同的 CRTC 旧状态失效条件，但最终异常不同：旧案是事件释放中的 SLUB BUG，本次是 writeback 中的 NULL 指针。目标固件的锁回退缺陷能够解释前置状态失效；尚无本次 backoff 分支的动态记录和 writeback 指针变更历史，不能宣称从锁冲突到 NULL 的全部过程已经直接观测。

## 现场与归档

按照 [Oplus 日志指南](oplus_crash_log_guide.md) 先枚举事件，再选取本次包。设备为 `2912b4a6` / RMX3888 / SM8650，系统 `RMX3888_14.0.0.222(CN01)`，内核 `6.1.25-android14-11-o-gb65c8cff8958`。

`/proc/last_boot_reason` 明确记录：

```text
kernel crash Minidump [2027-01-01 07:34:58]
```

当前启动 pstore 为空，启动属性只写 `reboot`；二者不能排除 panic。`critical.log` 为累计日志，本次未用其旧尾部代替事故现场。

原包位于 `/mnt/vendor/oplusreserve/media/log/minidump/`：

```text
SYSTEM_LAST_KMSG@da854f5dfd14a497316a51a17ea71e90@RMX3888_11.A.13_0130_202311261502@2027_01_01_07_34_59.dat.gz
```

`/mnt/oplus/op2/` 下同名包属于重复视图，未计为另一场事故。原件先复制至 `/data/local/tmp/ls_drm_recovery_20270101/`，只修改副本权限后拉取；设备原件、中转副本、主机副本的大小和 SHA-256 一致：

```text
bytes: 90841088
sha256: bead455711790a1bad05c22f6e47548d480afb95ffe60933e3ea63d0dfb03f8b
```

主机材料保存在 `%TEMP%/ls_drm_recovery_20270101/`：原包 `minidump-073459.dat.gz`、恢复前缀 `minidump-prefix.tar`、解码输出 `decoded/kernel.log` 和 `decoded/manifest.json`，以及两份反汇编、构建日志和故障二进制副本 `LS_KTool_plane-crashed`。

包内 `olc_get_log.txt` 记录 `2027-01-01 07:34:58:413187707` 采集 minidump，`device.info` 序列号为 `0x2912b4a6`。这些是收集时间；下文按同一次启动的 uptime 排序，不直接换算为精确日历故障时间。

## 解码完整性

gzip 尾部截断，恢复 tar 前缀为 158066255 bytes。`minidump.bin` 位于 tar offset 2560，tar 声明成员长度 268435456；其中 `Raw_Dmp!` 头声明实际 dump 长度 165548904，可用前缀 158063695，故整个原始 dump 不完整。

[decode_qcom_minidump.py](../scripts/decode_qcom_minidump.py) 验证 Raw_Dmp 头和 202 项段表，并按 Linux 6.1 ARM64 printk 布局校验 descriptor 状态、slot ID、数据块 owner、长度和环形缓冲边界。三个 printk 段完整：

| 段 | Raw_Dmp 内 offset | bytes | 状态 |
| --- | ---: | ---: | --- |
| md_KLOGBUF.BIN | 32248712 | 2097152 | 完整 |
| md_LOG_DESC.BIN | 34345864 | 1572864 | 完整 |
| md_LOG_INFO.BIN | 35918728 | 5767168 | 完整 |

恢复 11405 条有效记录，seq 为 1474992 至 1486399，uptime 为 260588.441939860 至 262251.379633998 秒。缺失的是 seq 1486389 至 1486391，处于 panic 收尾阶段；本次进程注册、两处 DRM 报警和主致命栈之间没有序号缺口。完整日志段不代表整份 dump 或全部启动历史完整。

## 本次故障链

以下行号对应主机解码输出 `decoded/kernel.log`，seq 可用于重新解码后定位。

| uptime | seq / 行号 | 事实 |
| ---: | --- | --- |
| 262245.281065 | 1485861 / 10870 | `connect_candidate new_tgid=1017`，`code_image=/data/local/tmp/ls_drm_phase_20270101/LS_KTool_plane` |
| 262249.632213 | 1485971 / 10980 | PID 1017，`drm_atomic_helper_swap_state+0x298/0x394`，固件源码行 2971 |
| 262249.635865 | 1486013 / 11022 | 同一 PID，`drm_atomic_helper_swap_state+0x320/0x394`，固件源码行 2990 |
| 262250.313245 | 1486056 / 11065 | PID 1173，NULL pointer dereference，地址 `0x5d8` |
| 262250.314585 | 1486084 / 11093 | PC 为 `sde_encoder_phys_wb_prepare_for_kickoff+0xfc/0x1b8c` |
| 262250.320507 | 1486109 / 11118 | `Kernel panic - not syncing: Oops: Fatal exception` |

报警栈为原生 ioctl 路径：

```text
drm_atomic_helper_swap_state+0x298/0x394  (随后另一次 +0x320)
msm_atomic_commit+0x4a0/0x97c [msm_drm]
drm_atomic_nonblocking_commit+0x74/0x90
drm_mode_atomic_ioctl+0xa68/0x19e0
drm_ioctl+0x2c0/0x68c
__arm64_sys_ioctl+0x35c/0x1af0
```

致命线程为 `CPU: 5 PID: 1173 Comm: crtc_commit:205`，ESR `0x96000006`，读访问的 level 2 translation fault：

```text
sde_encoder_phys_wb_prepare_for_kickoff+0xfc/0x1b8c [msm_drm]
sde_encoder_prepare_for_kickoff+0xa0c/0xcd4 [msm_drm]
sde_crtc_commit_kickoff+0x110/0x81c [msm_drm]
sde_kms_commit+0xd4/0x26c [msm_drm]
complete_commit+0x530/0x9d8 [msm_drm]
_msm_drm_commit_work_cb+0x24/0x144 [msm_drm]
kthread_worker_fn+0xf8/0x250
kthread+0xf4/0x1e8
ret_from_fork+0x10/0x20
```

本次前面的 KGSL `kobject_put` 警告也存在于正常退出的对照实验中，未作为本次致命栈处理。panic 后其他 CPU 的停止栈及 watchdog 收尾也不是第一故障点。独立 trace 实例的最后一次采样未成功拉取，主 ftrace dump 仅打印 `ftrace buffer empty`，因此不能用前几轮 trace 代替本次动态证据。

## 机器码对应与解释

当前设备 `/vendor_dlkm/lib/modules/msm_drm.ko` 与主机保存的模块 SHA-256 一致：

```text
ab1d2476a0dea09525bc8575a31e37cc53946b6928994af7480f019becedcd75
```

同版内核 `drm_atomic_helper_swap_state` 位于 `ffffffc00812fe28`。`+0x298` 的 WARN 条件是 `crtc->state != old_crtc_state`，`+0x320` 的 WARN 条件是 `plane->state != old_plane_state`；两处报警返回后仍继续写入新状态。因此本次能直接确认两类对象的旧状态假设已失效。

模块中的 `sde_encoder_phys_wb_prepare_for_kickoff` 位于 `.text+0x1126f4`，致命指令序列为：

```text
1127d8: f9447669  ldr x9,  [x19, #2280]
...
1127f0: f942ed38  ldr x24, [x9, #1496]
```

现场 `x19=ffffff8901bef000`、`x9=0`，`1496=0x5d8`，最后一条指令与 Oops 的 `Code: ... (f942ed38)` 完全对应。`0x5d8` 也与同版 helper 读取 `drm_crtc->state` 的偏移一致。

官方近版 [writeback 源码](https://github.com/realme-kernel-opensource/realme_GT5pro-AndroidU-vendor-source/blob/a9a0e354a255c217c221530da1688b08a38f1e05/vendor/qcom/opensource/display-drivers/msm/sde/sde_encoder_phys_wb.c) 中，prepare 调用的 setup 包含 `crtc_state = wb_enc->crtc->state`，与机器码中的内联代码吻合；enable 缓存该 crtc，reset 清空它。该源码属于 .239，设备为 .222，字段语义仅作对应解释，不能把近版源码或 reset 清零路径当成本次动态执行证明。

此前已核验同一厂商模块的 `msm_atomic_commit`：`+0x2d4` 调用 `drm_modeset_backoff`，随后只重取 `connection_mutex` 并继续原 atomic state，`+0x49c` 调用 swap_state；本次 LR `+0x4a0` 精确对应。释放 modeset 锁期间，其他提交可以替换当前状态；原 state 未重建便继续交换，能够解释本次两个 WARN。

connector 放首位使原生解析先取得 `connection_mutex`，再取得 plane/CRTC 状态；解析阶段的 EDEADLK 由外层清理并重新解析。省略 connector 恢复了进入厂商 commit 才补取连接锁的条件。本次实验回归与旧案前置报警一致，证据强烈支持这条锁顺序解释；尚不能证明所有失效字段、最终 writeback 路由及清零者。仅凭 writeback 栈也不能断言 LS 主动配置了 writeback connector。

## 已完成处置

- [drm_atomic_state_manager.h](../../android/jni/android_drm/drm_atomic_state_manager.h) 已恢复 connector 优先，包含首次提交、稳态提交和同步撤层；删除跳过首对象的分支。
- [drm_completion_test.cpp](../../lsdriver/arm64_tests/drm_overlay/drm_completion_test.cpp) 要求首对象为 connector、关联 CRTC 正确，非阻塞提交必须为三对象；首次和稳态提交都有断言。不上屏 mock 通过归属 2 项、配置 3 项、完成与资源保活 12 项。
- [drm_automation_test.h](../../android/jni/include/test/drm_automation_test.h) 已移除本轮无收益的 vblank 相位等待；单在途实验也已恢复为既有策略，高通默认 2、MTK 特定路径 1。
- 没有增加内核显示协调逻辑，没有重载模块、修改厂商模块、重跑真实显示实验或再次重启设备。恢复后的主程序仅在主机编译，未推送运行。

故障二进制 SHA-256 为 `c1a8605958f4f9d22101676b29e5daf4a1857a8acb312d5e403c6257b582f795`。清理实验后 NDK 编译通过，主产物 SHA-256 恢复为 `9f21b4f9b7de80bb0d81f7062891be845b205e0d14d5d57a02c9852f91537486`，与本轮实验前通过 8 场景、37 轮、84 次旋转检查的基线一致。该历史回归不等于重启后重新实测，也不证明所有厂商并发风险已消失。

## 本轮性能实验结果

以下均为死机前已经完成的独立对照，每组约 10 秒，trace overrun/dropped 为 0；不包含失败的两对象实验。

| 用户态策略 | LS 完成 FPS | HWC 工作提交/s | WR_PTR/s |
| --- | ---: | ---: | ---: |
| 基线 | 22.655 | 49.217 | 72.185 |
| vblank 后 0 us | 21.688 | 50.224 | 72.203 |
| vblank 后 2000 us | 21.532 | 50.399 | 72.225 |
| vblank 后 4500 us | 21.414 | 50.472 | 72.231 |
| 单在途 | 30.760 | 41.296 | 72.243 |

相位等待没有提高吞吐；单在途增加 LS 份额的同时降低 HWC 份额，未达到同时保持系统画面吞吐并提高 LS 帧率的目标。两对象实验没有取得有效性能结果。不得再通过删除 connector 顺序约束继续这类优化。