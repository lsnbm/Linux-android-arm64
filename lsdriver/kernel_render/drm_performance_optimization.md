# DRM 上屏性能优化说明

## 1. 比较基准与结论

- 记录日期：2026-12-29；前置翻页队列及结构精简更新于 2026-12-30。
- 比较基准：Git 提交 `66f125b81827a45088722cff78d1abfdb26d7403`，提交时间为 `2026-12-29T18:20:55+08:00`。

第一阶段通过协调 LS 与 HWC 提交，将完成帧率从约 34 FPS 提升至约 59 FPS；随后修复高通显示时钟预算遗漏和用户态流水线排空问题，将普通绘制提高到约 127–130 FPS。2026-12-29 普通绘制三轮合计为 **127.707 FPS**。

2026-12-30 参考 Google GKI 后加入前置翻页队列和真实完成驱动的后备调度，该版本全套普通绘制为 **143.905 FPS**，12 轮生命周期为 **143.757 FPS**，已在当时负载下接近 144 Hz 屏幕刷新率。具体实现及同模块历史对照见第 9 节；随后进行的结构精简见第 10 节。

测试期间 HWC 负载由约 123 次/秒降到约 64 次/秒，两个阶段的 FPS 含负载差异。同负载前置队列对照中，atomic ioctl 平均耗时从 2.734 ms 降至 0.058 ms。

## 2. 实测环境与计数口径

| 项目 | 本次测试环境 |
| --- | --- |
| 设备 | realme RMX3888 |
| 系统 | Android 14 |
| 内核 | `6.1.25-android14-11-o-gb65c8cff8958` |
| 物理显示模式 | 1264 × 2780，约 144 Hz |
| 测试时常见逻辑横屏尺寸 | 2376 × 1080 |
| 显示路径 | Vulkan 正常绘制、线性 framebuffer、DRM atomic overlay |
| 测试入口 | Android native 主程序的 `--drm-test`，不是独立测试程序 |

FPS 为输出 fence 成功确认的完成帧数除以实际测试时长。

`compare` 在同一进程内交替开启、关闭协调标记，对照协调提交与原生独立提交。

### 2.1 第一阶段结果（2026-12-29）

| 阶段或场景 | 实测结果 | 含义 |
| --- | --- | --- |
| 初期协调提交 A/B | 原生约 34.19 FPS，协调后约 59.07 FPS | 协调提交约提升 73%，但仍存在硬件隔帧更新 |
| 干净预算对照：只补带宽 | 64.614、61.666 FPS | 增加带宽预算不能解决主要限制 |
| 干净预算对照：只补时钟，旧用户态等待策略 | 89.545、88.302 FPS | 硬件限制解除后，用户态仍在过度等待 |
| 只补时钟，加入用户态流水改进 | 129.625 FPS | 不需要同时提高 IB 带宽投票 |
| 最终普通绘制，3 轮 × 10 秒 | 126.970、128.069、128.083 FPS | 合计 127.707 FPS |
| 最终同进程 `compare`，6 轮交替 | 原生路径 34.855 FPS，协调路径 127.007 FPS | 按各组总帧数/总时长计算，约 3.64 倍 |
| 最终生命周期，12 轮 × 5 秒 | 合计 126.957 FPS | 反复创建、排空、撤层、退出后保持吞吐 |

### 2.2 第一阶段硬件时序证据

以下为两次约 8 秒、相同采样方式的 trace 窗口，均包含采样开销。

| 指标 | 仅协调提交、未修复高刷限制 | 最终组合 |
| --- | --- | --- |
| 面板 TE | 约 144 次/秒 | 约 144 次/秒 |
| CRTC `complete_commit` | 578 次，约 72.1 次/秒 | 1155 次，约 144.1 次/秒 |
| `sde_kms_wait_for_commit_done` 平均耗时 | 约 12.81 ms | 约 6.18 ms |
| HWC 成功 atomic ioctl | 559 次，约 69.7 次/秒 | 1002 次，约 125.0 次/秒 |
| LS 测试完成帧率 | 59.774 FPS | 123.511 FPS |
| trace overrun / dropped | 均为 0 | 均为 0 |

优化前 `rd_ptr_irq` 约每 6.94 ms 到达，`wr_ptr_irq`、`ctl_done_irq` 和 CRTC 完成约每 13.89 ms 到达，显示更新隔一个 TE。

## 3. 性能问题与对应修改

### 3.1 LS 与 HWC 独立提交争用同一 CRTC

基准实现只帮助所属 LS 地址空间绕过 atomic ioctl 的 `DRM_MASTER` 权限要求，随后完整进入原生 DRM 提交。HWC 与 LS 因而各自提交，同一 CRTC 的高通 pending 等待和连接锁让两者相互阻塞。`NONBLOCK` 不代表 ioctl 内部绝不等待。

本次在 [drm_atomic_overlay.h](drm_atomic_overlay.h) 增加协调路径：

1. 用户态使用 `request.user_data = 0x4c5344524d434f31ULL` 明确选择协调模式；未标记的请求保持原生路径。
2. 首次挂层、几何或其他属性变化仍原生提交。只有确认仍归 LS 所有、且仅变更 `FB_ID` / `IN_FENCE_FD` 的稳定翻页进入队列。
3. 队列最多保存四帧，通过配置保活 file，每帧持有 framebuffer、输入 fence 和独立 sync_file。
4. 新增 `drm_atomic_nonblocking_commit` 和 `drm_atomic_commit` hook，在同设备、同 CRTC 的合适系统提交中合入队首 LS 更新；系统已修改 LS plane、发生模式切换等情况不强行合并。
5. 合入后执行原生 atomic check 和设备 `atomic_commit`，输出 fence 跟随真实完成。
6. 第一阶段按 `msecs_to_jiffies(8)` 安排独立提交后备工作；当前只保留真实完成时刻驱动的 hrtimer 和普通 work，旧 8 ms 分支已删除。

关键实现包括统一权限检查后的 `overlay_handle_ioctl`、请求快照 `overlay_capture_request`、唯一入队路径 `overlay_fast_ioctl`、候选配置准备 `overlay_prepare_native`，以及 `overlay_coordinate_atomic`、`overlay_commit_frame` 和 `overlay_submit_pending`。

### 3.2 高通显示核心时钟预算没有覆盖额外 LS 层

对照高通 `sde_core_perf.c` 后确认：该路径使用 HWC 写入的 `core_clk`、`core_ab`、`core_ib` 等性能属性，不会自动替独立合入的 LS 层重新计算完整预算。

本机原始 `core_clk` 预算约为 `296827968` Hz，而 144 Hz 显示模式的 `adjusted_mode.clock` 为 `546980` kHz。额外全屏层接入后，更新周期由一 TE 变为两 TE。干净对照证明：只补时钟即可解除这个限制，只补带宽不行。这里的数值是请求预算，不是对实际硬件运行频率的直接采样。

新增 `overlay_update_clock` 和 `overlay_clock_vote`：

- 通过原生属性 getter/setter 读写 `core_clk` 范围属性。
- LS plane 在 active CRTC 上存在时，以 `adjusted_mode.clock * 1000` Hz 为补偿下限。
- 对补偿下限应用属性声明上限，并取它与记录的上游预算的较大值，不降低上游更高的预算。
- 记录上游值与已应用值，避免把自己的补偿误作新的基线；检测到不同的上游值时更新记录。
- 撤层时通过原生属性设置恢复上游预算。最终 43 轮挂层前均重新读到 `296827968`，没有把上一轮补偿遗留给下一轮。

`overlay_clock_budget` 默认开启，可在加载模块时关闭。更换模块前通过主程序模式 0 停止旧模块并确认 hook 已移除。

### 3.3 用户态每轮绘制都等待队列排空

基准 [../../android/jni/android_draw/vulkan_drm_backend.h](../../android/jni/android_draw/vulkan_drm_backend.h) 的 `CollectPresented(timeout)` 会对每一张 pending 帧连续阻塞等待，直到全部完成才回到供帧流程。时钟预算修复后，这种等待成为明显限制。

现在区分两种语义：

- 正常绘制：`CollectPresented(timeout, false)` 最多对首帧阻塞等待，成功后将后续检查改为零超时，只回收已经完成的帧。
- 重建和停止：`Configure`、`Stop` 调用 `CollectPresented(3000, true)`，仍必须排空全部在途帧后才撤层或释放资源。

### 3.4 atomic ioctl 与 fence 等待共用 mutex

[../../android/jni/android_drm/drm_atomic_state_manager.h](../../android/jni/android_drm/drm_atomic_state_manager.h) 原来持有同一把锁执行 atomic ioctl 和阻塞 fence poll。提交等待会阻止回收，完成等待也会阻止登记下一帧。

本次修改：

- `commit_lock_` 串行化提交、撤层和重置，`pending_.lock` 保护完成队列。
- 执行 ioctl 时释放队列锁，返回后再登记完成 fence；提交顺序和重复 framebuffer 检查保留。
- 阻塞完成等待先用 `F_DUPFD_CLOEXEC` 复制 fence，再在队列锁外 poll；零超时检查仍使用 `try_lock`，不会等待另一线程。
- `pending_.generation` 标识回收、撤层和重置，锁外等待返回后核对代次。
- fence 成功后推进 `pending_.active`，释放上一显示 buffer。

`pending_` 同时保存 active 帧、提交标志、队首、数量、代次和帧数组。撤层与重置调用同一状态清理方法。

### 3.5 EBUSY 不应触发无必要的撤层换 plane

[../../android/jni/android_draw/vulkan_imgui_renderer.h](../../android/jni/android_draw/vulkan_imgui_renderer.h) 原先将所有非零错误都作为强制重配理由。旋转后注入 `EBUSY` 时，会不必要地 detach 并换 plane；测试中曾触发新 plane 的高通 scaler 状态校验失败。

现在 `-EBUSY`、`-EAGAIN` 不再单独触发强制重配。真实尺寸变化、失效 CRTC 等仍由正常查询和配置路径处理。最终旋转忙恢复两轮各注入 14 次忙错误，均成功恢复，且每轮 `blocking_atomics=1`，只保留最终同步撤层。

## 4. 提交与释放

提交先取得 connector 锁，再复核配置和 plane 归属。`EDEADLK` 清空旧 atomic state 后 backoff 重建。系统没有输出事件时转交 LS 事件，否则跟随系统已有 fence。

fence 回调记录完成时刻和在途计数，work 读取结果并释放资源。停止依次摘除入口、取消后备工作及未提交帧、等待在途引用、释放配置与会话。用户态撤层后再释放扫描 buffer。

## 5. 文件变更清单

| 文件 | 相对基准提交的变化 |
| --- | --- |
| [drm_atomic_overlay.h](drm_atomic_overlay.h) | 从单纯 ioctl 转发扩展为可选协调队列、HWC 合并、超时后备、事件完成转发、时钟预算补偿及对应清理 |
| [../../android/jni/android_drm/drm_atomic_state_manager.h](../../android/jni/android_drm/drm_atomic_state_manager.h) | 协调标记、提交/队列锁拆分、锁外 fence 等待、代次校验、局部测试提交入口 |
| [../../android/jni/android_draw/vulkan_drm_backend.h](../../android/jni/android_draw/vulkan_drm_backend.h) | 正常回收最多等待一帧，重建/停止显式完整排空 |
| [../../android/jni/android_draw/vulkan_imgui_renderer.h](../../android/jni/android_draw/vulkan_imgui_renderer.h) | EBUSY/EAGAIN 不再无条件触发强制重配 |
| [../../android/jni/src/main.cpp](../../android/jni/src/main.cpp) | 模式 7、命令行解析、自动化后台执行、启动目录 log.txt 输出与自动退出 |
| [../../android/jni/include/test/drm_automation_test.h](../../android/jni/include/test/drm_automation_test.h) | 新增统一测试执行器、性能统计、旋转与忙注入、预算只读快照、设置恢复及汇总 |
| [../arm64_tests/drm_overlay/drm_overlay_test.c](../arm64_tests/drm_overlay/drm_overlay_test.c) | 在原 7 项基础上新增队列取消、完成转发、事件归属、时钟预算、请求快照和前置队列测试 |
| [../arm64_tests/drm_overlay/run_qemu.sh](../arm64_tests/drm_overlay/run_qemu.sh) | 通过条件由 7 项更新为 13 项 |

## 6. 验证结果与复现

### 6.1 主程序九项完整自动化

交互菜单选择 **7：drm自动化测试**，直接运行固定九项全套，无二级选择和停止按钮。也可在具备 root、设备匹配模块及显示访问权限的 Android shell 中执行：

```sh
./LS_KTool --drm-test all
./LS_KTool --drm-test run 10 3
./LS_KTool --drm-test compare 10 6
./LS_KTool --drm-test rotate 2 3 0123021320310
./LS_KTool --drm-test rotate-fast
./LS_KTool --drm-test rotate-busy
./LS_KTool --drm-test --help
```

CLI 形式为 `--drm-test [场景 [秒数 [轮数 [旋转序列]]]]`。无场景时等同 `all`；`all` 不接受覆盖参数。单项秒数范围 1–120，轮数范围 1–12，旋转序列只允许 0–3，长度 1–64。`baseline` 可单独运行，但不作为第十项加入默认全套。

| 场景 | 默认覆盖 | 最终结果 |
| --- | --- | --- |
| `run` | 10 秒 × 3 轮正常绘制 | 通过 |
| `compare` | 10 秒 × 6 轮，原生/协调交替 | 通过 |
| `rotate-four` | `01230` 四方向及回到起点 | 通过 |
| `rotate` | 3 轮方向矩阵，覆盖全部 12 种有向转换 | 通过 |
| `rotate-fast` | 6 轮，共 312 次快速旋转请求 | 通过 |
| `startup` | 四方向分别创建渲染器，每方向 2 轮 | 通过 |
| `busy` | 2 轮，每轮注入一次 EBUSY | 通过 |
| `rotate-busy` | 2 轮，每轮注入 14 次 EBUSY | 通过 |
| `lifecycle` | 5 秒 × 12 轮创建、运行、排空、撤层 | 通过 |

全套共 43 轮，所有结果均为 `status=0 detach=0`，最终汇总为：

```text
DRM_SUITE_RESULT cases=9 failed=0 restore=0 status=0
```

旋转策略由套件保存和恢复一次。快速旋转验证末方向稳定并继续产生完成帧，系统可合并中间请求。

本次恢复结果为 `accelerometer_rotation=0`、`user_rotation=0`、`fixed-to-user-rotation=default`。所有轮次挂层前时钟预算恢复一致；没有新出现的 DRM timeout、panic 或提交失败。此前已有的 KGSL `kobject_put` 告警仍存在，本次没有修复或隐藏它。

### 6.2 内核与构建验证

- Android native 主程序通过 NDK 编译，Linux 6.1 外部模块通过构建并在目标设备实际加载。
- 第一阶段 QEMU 用例由 7 项扩展为 11 项，后续新增 `request_snapshot`、`fast_queue`，当前 **13 项全部通过**，模块加载和卸载成功。
- 第一阶段新增四项为 `queued_cancel`、`completion_forwarding`、`commit_event_ownership`、`clock_budget`。本轮同时修正 framebuffer 替身：设置 `free_cb` 后，Google DRM 才真正执行对象引用计数，避免原替身 get/put 为空操作。
- QEMU 的部分 DRM/安装边界使用替身，日志明确标记 `hardware=not_tested`，不能替代上述真机显示验证。
- 本轮设备验证使用临时部署路径，没有覆盖正式安装路径；旧模块 hook 停用并确认清理后才加载下一版。

原始记录保存在测试主机的 `%TEMP%`：`drm144_final_all.log`、`drm144_final_qemu.log`、`drm144_final.trace`、`drm144_final.stats`、`drm144_clean_clock.log`、`drm144_clean_bandwidth.log`。它们不是仓库内的长期归档，关键结果已在本文记录。

## 7. 对照观察

优先等显示 fence、延后收提交结果曾使约 127 FPS 降至 91 FPS，最终采用正常回收最多等待一帧的顺序。单独拆锁或增加带宽没有明显改善吞吐。

当前结果覆盖本机 Android 14 / Linux 6.1、144 Hz 模式。其他设备、长时间热稳定性和功耗尚未测量。

## 8. 开源实现参考

- [Google GKI android14-6.1 的 drm_atomic_uapi.c](https://android.googlesource.com/kernel/common/+/refs/heads/android14-6.1/drivers/gpu/drm/drm_atomic_uapi.c)：本轮直接核对属性解析、`IN_FENCE_FD`、`OUT_FENCE_PTR`、sync_file fd 安装和失败清理顺序。
- [Google GKI android14-6.1 的 drm_crtc.c](https://android.googlesource.com/kernel/common/+/refs/heads/android14-6.1/drivers/gpu/drm/drm_crtc.c)：核对 `drm_crtc_create_fence` 使用 CRTC 序号的方式；前置路径使用自己的 fence context，不在原生锁外修改 CRTC fence 序号。
- [高通显示性能预算实现 sde_core_perf.c](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8650/blob/oneplus/sm8650_v_15.0.0_oneplus12/vendor/qcom/opensource/display-drivers/msm/sde/sde_core_perf.c)：确认性能投票来自 CRTC 属性。
- [高通 atomic 提交实现 msm_atomic.c](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8650/blob/oneplus/sm8650_v_15.0.0_oneplus12/vendor/qcom/opensource/display-drivers/msm/msm_atomic.c)：核对 pending、连接锁、swap state 与完成等待顺序。
- [高通命令模式 encoder 实现](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8650/blob/oneplus/sm8650_v_15.0.0_oneplus12/vendor/qcom/opensource/display-drivers/msm/sde/sde_encoder_phys_cmd.c)：核对 WR_PTR、TE 和 commit done 等待。
- [AOSP 衍生 drm-hwcomposer 的 DrmAtomicStateManager](https://github.com/projectceladon/drm-hwcomposer/blob/main/drm/DrmAtomicStateManager.cpp)：参考输出 fence 保活、锁外等待和完成后回收思路。

## 9. Google GKI 对照后的前置队列优化（2026-12-30）

### 9.1 先入队，实际提交时再持锁复核

Google 的 `drm_mode_atomic_ioctl` 先解析对象属性并取得 modeset 锁，再建立输出 fence，最后调用 atomic commit。旧协调 hook 位于 commit 入口，因此即使最终只是入队，LS 仍先等待 HWC 持有的 connector 锁。

1. `overlay_capture_request` 完整快照 connector、plane、CRTC 的属性与输出指针，并拒绝非零 reserved。
2. 首次挂层仍经过原生解析和提交。`overlay_prepare_native` 创建候选配置，原生 ioctl 成功后由 `overlay_set_owned` 发布；变化的几何、属性顺序、对象或 buffer 布局不走前置路径。
3. `drm_ioctl_kernel` 只检查一次权限，随后 `overlay_handle_ioctl` 选择入队或原生提交。稳定翻页由 `overlay_fast_ioctl` 在原生 modeset 属性锁之前查找 framebuffer、校验布局、取得输入 fence，并创建独立 `dma_fence`/`sync_file`。
4. 使用独立 fence context，持有模块引用直到 fence 销毁；fd 采用 CLOEXEC，并在错误时归还 fd、sync_file 和帧引用。队列满返回 EBUSY，非法指针或输入 fence 返回真实错误。
5. 合并或后备提交时，在原生锁保护下重新核对 plane 归属与缓存属性，再做完整 atomic check。已接收但实际提交失败的帧通过输出 fence 报错，不因入队成功伪造上屏。
6. 原生事件无冲突时转交输出事件；有系统事件时跟随其真实完成。两种方式均跟踪在途提交，最终由真实显示完成信号确认 LS 帧。

本节历史对照版本曾提供 `overlay_fast_queue` 加载参数。第 10 节重构已删除该参数及旧锁内入队路径，当前模块不能再用它切换。`overlay_clock_budget` 仍保留；主程序 `compare` 通过协调标记对照原生/协调提交，与历史快队列开关 A/B 的含义不同。

### 9.2 后备调度按真实完成时刻工作

前置队列能连续供帧后，原来的固定延迟加立即重排 worker 会频繁独立提交。初次实验虽然 LS 约 139 FPS，但 HWC 从启动前约 123 次/秒降到约 88 次/秒，因此没有保留该调度方式。

当前用 `overlay_submit_deadline`、`overlay_arm_submission` 和 `overlay_submit.inflight` 配合 hrtimer：

- 从已校验的 `adjusted_mode` 计算周期，实际提交时更新；真实完成回调记录时间。
- 完成后等待 `min(period / 8, 1 ms)`，再检查是否需要独立补帧，为原生 prepare/kickoff 留出时间。144 Hz 下该间隔约 0.87 ms，是本机验证的调度选择，并非 Google 规定的通用常数。
- 已有合并提交在途时让出；worker 获取连接锁后再次检查，避免锁等待期间 HWC 已接管仍重复补帧。
- hrtimer 回调只唤醒工作线程，不在计时器上下文内执行 modeset 操作。系统有及时提交时合并，没有时使用独立 atomic 补帧。
- 停止时取消计时器和工作，排空在途引用后再清理一次，覆盖完成回调与停止交错的情况。

“等两个周期没有系统提交才接管”和“到下一刷新前 1 ms 才补帧”都曾使 LS 跟随 HWC 停在约 123–124 FPS，已撤回。最终没有修改 HWC 的 `expected_present_time`、扫描寄存器或完成语义。

### 9.3 同模块历史开关对照与回归

以下两组使用结构重构前的相同候选模块、相同主程序，通过当时的加载参数分别关闭和默认开启前置队列。采样期间面板维持 144 Hz，HWC 约 64 次/秒；这与第一阶段的较重前台负载不同。

| 8 秒 trace 指标 | `overlay_fast_queue=0` | 默认开启 |
| --- | --- | --- |
| LS 完成 FPS | 143.333 | 144.095 |
| LS atomic ioctl 平均耗时 | 2.7336 ms | 0.0582 ms |
| LS connector 锁睡眠 | 518 次，累计 2820.815 ms | 未观察到该等待栈 |
| HWC 成功 atomic ioctl | 510 次 | 507 次 |
| HWC ioctl 平均耗时 | 3.9836 ms | 1.9432 ms |
| CRTC 完成次数 | 1152 | 1153 |
| overrun / dropped | 均为 0 | 均为 0 |

该对照的主要收益是消除稳定翻页的入队阻塞。

默认开启后的九项全套再次完成，43 轮 `status=0 detach=0`，312 次快速旋转请求、四方向及完整转换、EBUSY 恢复、12 轮生命周期均通过。普通绘制三轮分别为 143.790、143.914、144.011 FPS，合计 **143.905 FPS**；生命周期合计 **143.757 FPS**。旋转设置恢复成功，43 轮首帧均读到原始时钟预算 296827968 Hz。

本轮 QEMU 新覆盖请求快照、独立 sync_file 的未完成/成功/错误状态、满队列、非法输入、取消、引用释放及补帧时点边界。修正模拟 framebuffer 引用计数期间曾出现 QEMU 测试失败，修复后 13 项全部通过；失败版本没有加载到手机。

本轮未新增 DRM 超时或内核崩溃；原有 KGSL `kobject_put` 告警继续存在。功耗、多显示器、异常热拔插以及其他内核/刷新模式仍未覆盖。

主机 `%TEMP%` 中的本轮记录：`drm_fast_disabled.log`、`drm_fast_disabled.trace`、`drm_fast_final_all.log`、`drm_fast_final_trace_run.log`、`drm_fast_final.trace`、`drm_fast_final.stats`、`drm_fast_final_qemu.log`。本节记录前置队列优化版本，后续结构重构沿用同一用户态程序，正式安装路径没有覆盖。

## 10. 结构与归属精简（2026-12-30）

### 10.1 数据归属

| 对象 | 保存内容与生命周期 |
| --- | --- |
| `overlay_request` | 纯属性快照。固定 connector、plane、CRTC 顺序，属性 ID 和值各一个数组；配置缓存清除逐帧 FB、输入 fence 和输出指针。 |
| `overlay_request_context` | ioctl 栈对象，保存当前 task、借用的 file、原始请求和候选配置。只在原生 ioctl 期间加入上下文链表，不再整份复制进长期配置。 |
| `overlay_configuration` | 不可变配置，持有 file 和布局基准 framebuffer 引用；plane/CRTC 借用该设备固定对象。当前归属和使用它的帧分别持有配置引用。 |
| `overlay_frame` | 每帧的配置引用、扫描 framebuffer、输入 fence、输出事件及完成回调。删除重复的 file、plane、CRTC 和 `submitted/status`。 |
| `overlay_queue` | 一把锁保护待提交帧、ioctl 上下文、当前配置和最后接受的 framebuffer；维护容量及停止门禁。 |
| `overlay_submit` | hrtimer、普通 work、显示周期、完成时刻和在途计数。时序/在途字段以原子操作跨提交线程与回调发布。 |
| `overlay_current` / `overlay_control_lock` | 会话 mm/PID 身份、在途访问引用和串行启停；不代替 DRM 对象引用。 |
| `overlay_clock_vote` | CRTC 原生锁下的上游/已应用时钟预算，撤层时恢复；不与队列或逐帧状态混放。 |

```mermaid
flowchart TD
	Context[ioctl 栈上下文] -->|持有候选| Config[不可变配置]
	Queue[队列当前归属] -->|成功后发布并持有| Config
	Queue -->|持有待提交帧| Frame[帧]
	Queue -->|单独保活| Active[最后接受的 framebuffer]
	Frame -->|持有| Config
	Config --> File[file 与布局基准 framebuffer]
	Frame --> Buffer[本帧 framebuffer 与同步对象]
	Submit[调度器] -->|取得临时帧引用| Frame
```

配置替换只释放队列持有的旧配置引用，旧帧继续保活自身配置。提交时比较配置身份与当前 framebuffer，过期帧通过输出 fence 返回错误；不会覆盖别人的 plane。完成 work 从 source fence 读取结果，最终资源释放统一进入 `overlay_frame_put`。

### 10.2 用户态归属

`VulkanDrmBackend::Open` 依次打开 DRM、创建 Vulkan 设备和渲染资源；`Configure` 统一执行排空、撤层、显示重配和必要的尺寸重建。`VulkanImGuiRenderer` 在绘制入口查询方向、更新输入坐标，再交给后端绘制。

扫描 buffer 从方向归一化后的逻辑尺寸出发，宽高分别限制在当前 CRTC 模式尺寸内；plane 的源、目标矩形保持 1:1。界面布局和触摸仍使用逻辑尺寸，绘制数据经缩放和旋转映射到扫描 buffer，实际扫描尺寸变化时才重建资源。高通显示端缩放开启时，内部合成区域可能小于 CRTC 模式，须保留低分辨率逻辑尺寸；超采样逻辑尺寸则不能直接作为超出 CRTC 的目标矩形提交。

接管空闲 plane 时显式清除可选的 `scaler_v1/v2`、`h_decimate/v_decimate` 和 `src_config`。高通 plane 的旧 scaler 状态会随 atomic state 复制，空闲并不表示配置已复位；残留的 pixel extension 尺寸与新帧不匹配会使原生校验返回 `-EINVAL`。

atomic 管理器的 `pending_` 保存帧队列及同步状态。测试执行器的 `commit_test` 保存提交计数和忙注入状态，`progress` 保存轮次、方向、帧数及显示统计；旋转设置归套件所有。

单调用的 fence 创建、属性匹配、上下文查找和停止等待直接写在调用点。错误处理使用函数内的 `status`；资源回收和全套测试汇总保留首个错误，继续完成清理或剩余场景。

### 10.3 实际尺寸与验证口径

以下为前一轮结构精简的 Linux 6.1 / ARM64 DWARF 类型尺寸：

| 结构 | 重构前 | 重构后 | 原因 |
| --- | --- | --- | --- |
| `overlay_frame` | 168 字节、14 个成员 | 136 字节、9 个成员 | 移除重复对象指针及派生状态。 |
| `overlay_configuration` | 480 字节 | 440 字节 | 只保存配置与资源，不复制整个请求上下文。 |
| `overlay_request_context` | 472 字节 | 496 字节 | 统一入口后包含原始 atomic 请求头；仅是结构尺寸，不代表函数总栈用量。 |

同一用户态程序、各三轮 5 秒的近期对照：旧模块 2159 帧 / 15.012299 秒 = **143.815 FPS**，重构模块 2155 帧 / 15.010534 秒 = **143.566 FPS**，均 `status=0 detach=0 restore=0`。这组短测未观察到明显吞吐退化，也不足以宣称帧率提升。

前一轮 13 项 QEMU 回归及 Linux 6.1 构建通过，覆盖配置替换后旧帧保活、错误 fence、停止排空和引用归还。

前一轮结构重构完成九项、43 轮真机全套，312 次快速旋转请求及忙恢复均通过：

| 场景 | 总完成帧数 / 实测秒数 | 完成 FPS |
| --- | --- | --- |
| 普通绘制 3 轮 | 4318 / 30.011201 | 143.880 |
| compare 原生 3 轮 | 1044 / 30.002330 | 34.797 |
| compare 协调 3 轮 | 4312 / 30.010787 | 143.682 |
| 生命周期 12 轮 | 8635 / 60.058394 | 143.777 |

43 轮均 `status=0 detach=0`，43 次挂层前 `core_clk` 均为 296827968 Hz，最终 `DRM_SUITE_RESULT cases=9 failed=0 restore=0 status=0`。设备旋转恢复为 `accelerometer_rotation=0`、`user_rotation=0`、`lock 0`、`fixed-to-user-rotation=default`。本轮内核日志未发现新增 DRM 超时或崩溃，原有 KGSL `kobject_put` 告警仍存在。

原始记录位于主机 `%TEMP%`：`drm_structure_before.log`、`drm_structure_after.log`、`drm_structure_all.log`、`drm_structure_qemu.log`、`drm_structure_kernel_build.log`、`drm_structure_dmesg.log`。设备使用临时部署的重构模块；本轮没有覆盖正式模块安装文件，也没有提交 Git。

## 11. 内核与用户态整理验证

本轮按调用顺序集中定义，内联 11 个单调用辅助函数，将初始化、显示重配和测试场景分发写入实际入口。atomic 队列和测试统计各自集中保存状态。

每批修改先执行 `-fsyntax-only`，全部代码修改完成后统一编译。Android NDK 主程序、Linux 6.1 模块编译通过，13 项 QEMU 回归通过。新程序的帮助和非法参数返回检查通过；三轮 5 秒短测为 144.007、143.984、143.085 FPS，均正常撤层和退出。

九项、43 轮真机全套通过，所有轮次 `status=0 detach=0`，43 次挂层前 `core_clk=296827968`。普通绘制为 **143.806 FPS**，compare 原生/协调分别为 **34.786 / 143.961 FPS**，12 轮生命周期为 **143.662 FPS**。

快速旋转、四方向启动及忙恢复通过；旋转忙恢复两轮各注入 14 次 EBUSY，均只发生一次同步撤层。最终 `failed=0 restore=0 status=0`，旋转设置恢复为 `0 / 0 / lock 0 / default`。未发现新增 DRM 超时或崩溃，原有 KGSL `kobject_put` 告警仍存在。

主机日志使用 `%TEMP%/drm_cleanup_` 前缀，设备临时产物为 `LS_KTool_drm_cleanup` 和 `lsdriver_drm_cleanup.ko`。

## 12. 失败完成帧回收

用户日志中的 `vrefresh=60`、`clock_khz=227908` 对应当前 60 Hz 显示模式，约 60 FPS 与该模式一致。套件返回 `-116` 为 `ESTALE`，终端退出码 140 是 `-116` 的低 8 位；失败场景需要分别核对，不能用最后几轮正常运行代替全套结果。

原回收路径遇到已结束的错误 fence 便返回，未移出队首；重配置和停止会反复读取同一错误。现在同步文件查询单独报告是否已结束：超时、未完成和查询失败继续保留队首，终止错误则消费对应帧，并同步移出渲染队列。只有成功完成才替换当前显示 buffer 和增加上屏计数。

[drm_completion_test.cpp](../arm64_tests/drm_overlay/drm_completion_test.cpp) 使用生产代码的 atomic 管理器和帧序列，只替换 `poll/ioctl` 查询边界。覆盖非阻塞、阻塞等待下的 ESTALE、ECANCELED、EIO，以及超时、查询失败、引用释放和后续成功帧。相同用例对修复前版本失败，对修复版六组全部通过。

使用 NDK 的 `clang++`，从仓库根目录编译该回归：

```sh
clang++ --target=aarch64-none-linux-android26 -std=c++26 -O2 -static-libstdc++ \
	-Wl,--wrap=ioctl -Wl,--wrap=poll -Iandroid/jni -Iandroid/jni/include \
	lsdriver/arm64_tests/drm_overlay/drm_completion_test.cpp -llog -o drm_completion_test
```

在 Android 运行后应输出 `DRM_COMPLETION_PASS cases=6 hardware=not_tested`。本轮日志使用主机 `%TEMP%/drm_estale_` 和 `%TEMP%/drm_completion_` 前缀。

修复版九项、43 轮真机全套通过，均为 `status=0 detach=0`，最终 `failed=0 restore=0 status=0`。普通绘制合计 1810 帧 / 30.016024 秒，即 **60.301 FPS**。43 次初始模式快照中 40 次为 60 Hz、3 次为 120 Hz；120 Hz 出现在生命周期测试后段，未修改系统刷新率设置。

43 次挂层前 `core_clk` 均恢复为 296827968，旋转恢复为 `0 / 0 / lock 0 / default`。本轮未发现新增 DRM 超时或崩溃，原有 KGSL `kobject_put` 告警仍存在。原始日志的两项失败未在旧版短场景中直接复现；失败 fence 阻塞队首的问题由上述旧新版确定性对照确认。