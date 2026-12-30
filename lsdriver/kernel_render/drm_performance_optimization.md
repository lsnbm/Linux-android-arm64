# DRM 上屏实现与性能验证

更新日期：2026-12-30。本文说明当前实现、已验证的效果、尚未解决的问题及复现方法。历史数据集中在第 7 节，不能作为当前产物的全套通过证明。

## 1. 当前状态

> 2026-12-30 晚针对用户反馈的“上屏帧率卡、滑动卡屏闪屏”又完成了一轮优化（详见第 8 节：轻量恢复、ESTALE 策略、内核 `WQ_HIGHPRI` 补帧队列与最近 fb 归属集合）。第 1~4 节及第 7 节的数据来自该轮之前的修复候选产物，不是第 8 节的通过证明；第 8.3 节给出本轮真机结果。

当前正式程序统一使用协调提交路径，自动化入口为菜单 **8：drm自动化测试** 或 `--drm-test`。默认套件为 **8 项、完整执行 37 轮**；原生对照模式 `baseline`、`compare` 及其切换逻辑已删除。

| 项目 | 当前结论 |
| --- | --- |
| 普通忙注入恢复 | 已验证消除约 250ms 的额外恢复停顿，高通两轮约 136 FPS 提升至约 143 FPS |
| 高通旋转忙 | 本轮 USB RMX3888 两轮完整旋转忙通过，均 `blocking_atomics=1`；两台 TB321FU 的历史失败尚待恢复 RPC 后复测 |
| 联发科高刷 | 支持 120Hz，但连续采样仍观察到 60/120Hz 切换，尚无固定 120Hz 下的性能结论 |
| 用户态回归 | 2 组归属、3 组 plane 配置、6 组完成队列用例通过；覆盖预检不发布状态、已接管 plane 不撤层、查询失败保留资源 |
| 内核回归 | 13 项 GKI QEMU 用例通过；扩展 atomic_check 错误、锁内撤层归属、真实两对象撤层布局和 TEST_ONLY 不修改归属检查；标记为 `hardware=not_tested` |
| 构建范围 | 本轮修复候选的 NDK 正式程序、Android14 / Linux6.1 和 Android16 / Linux6.12 模块构建通过 |
| 最新产物验收 | USB RMX3888 八项、37 轮通过；五台 RPC 入口失效，SM8850 的模块加载请求后断线且结果未知，多设备验收未完成 |

本轮完整记录见 [修复候选验证](../arm64_tests/drm_overlay/results/20261230_fix/README.md)。USB 全套采样为 60Hz，有 5 次已恢复的归属变化 ESTALE、无 EINVAL，设置恢复、正常退出；不能用该设备结果替代 TB321FU 或 6.12 设备的验收。

## 2. 当前实现

### 2.1 用户态绘制与扫描资源

[../../android/jni/android_draw/vulkan_imgui_renderer.h](../../android/jni/android_draw/vulkan_imgui_renderer.h) 负责界面、输入和显示方向；[../../android/jni/android_draw/vulkan_drm_backend.h](../../android/jni/android_draw/vulkan_drm_backend.h) 负责 Vulkan 资源、提交线程和完成队列。

扫描 buffer 从方向归一化后的逻辑尺寸出发，宽高分别限制在 CRTC 模式尺寸内，plane 源、目标矩形保持 1:1。界面布局和触摸使用逻辑尺寸，绘制数据经缩放和旋转映射到扫描 buffer，实际扫描尺寸变化时才重建资源。高通显示端缩放时，内部合成区域可能小于 CRTC 模式，不能一律改用物理分辨率；超采样逻辑尺寸也不能直接作为超出 CRTC 的目标矩形。

外部内存依据实际 Vulkan 能力选择，不按 GPU 名称强制切换：

| 能力 | 扫描路径 |
| --- | --- |
| 支持线性颜色附件图像导出 | Vulkan 图像导出内存，经 DRM 导入 framebuffer 后直接扫描 |
| 不支持图像导出，但支持所需 DMA_BUF buffer 导入与图像复制 | DRM 创建并导出 dumb buffer，Vulkan 导入为 VkBuffer，将 optimal 渲染图像复制到扫描 buffer |

复制路径已用于 PGZ110 / Mali-G610。使用 DRM 返回的真实 pitch、size；成功导入的 fd 所有权交给 Vulkan。渲染与复制共用一次提交及 SYNC_FD，buffer 再利用遵守 GPU 完成和显示引用约束，没有 CPU 复制或伪造完成 fence。

资源实现见 [../../android/jni/android_draw/vulkan_scanout_image.h](../../android/jni/android_draw/vulkan_scanout_image.h) 与 [../../android/jni/android_drm/drm_fb_importer.h](../../android/jni/android_drm/drm_fb_importer.h)。DRM dumb handle 使用 DESTROY_DUMB 释放，PRIME 导入 handle 使用 GEM_CLOSE 释放。

### 2.2 提交、回收与错误恢复

[../../android/jni/android_drm/drm_atomic_state_manager.h](../../android/jni/android_drm/drm_atomic_state_manager.h) 将提交锁与队列锁分开：`commit_lock_` 串行化提交和撤层，`pending_.lock` 保护完成队列。执行 ioctl 时释放队列锁；阻塞等待先复制 fence fd，再在锁外 poll，返回后核对 `pending_.generation`。零超时查询使用 `try_lock`。

正常绘制时，`CollectPresented(timeout, false)` 最多对首帧阻塞等待，随后只回收已完成帧。重建和停止使用 `CollectPresented(3000, true)` 排空全部在途帧。提交被接受与上屏完成是两个阶段，只有成功完成才增加呈现计数并替换当前显示 buffer。

创建实际 framebuffer 后对候选 plane 执行原生 `TEST_ONLY`，驱动拒绝配置时排除该候选并有限重选。预检不发布 active/pending 状态、不消耗渲染 fence、不计入自动化的阻塞提交次数。恢复排空遇到错误终止帧仍继续回收其余已终止帧，保留首个错误；只有队列排空后才能进行 ESTALE 恢复。

撤层先查询当前 plane framebuffer 是否属于 active 或 pending 集合。系统已经接管或关闭 plane 时仅清理本会话状态。内核在原生 modeset 锁下再次核对 file、plane、CRTC 与 framebuffer，处理查询和提交之间的接管竞态。真实撤层请求是两个对象、三个总属性，与带输出 fence 的三对象帧提交分别解析。

错误处理保持以下区别：

| 状态 | 处理方式 |
| --- | --- |
| EBUSY / EAGAIN | 视为提交背压，不单独触发强制重配；背压解除后恢复绘制，不再等待最长 250ms 的显示查询周期 |
| EINTR | atomic ioctl 与通用 `DrmCall` 一致，重试被中断的请求 |
| EINVAL 等其他 ioctl 错误 | 原样返回，未接受的帧不入完成队列 |
| fence 未完成、超时或查询失败 | 保留队首和资源引用，不提前回收 |
| fence 已以负状态结束 | 消费错误帧并同步移出渲染队列，但不增加成功帧数、不替换仍显示的上一帧 |
| 真实显示失效或尺寸变化 | 仍走查询、排空、撤层和重配置流程；目前旋转压力下仍有未解决问题 |

[../../android/jni/android_drm/drm_sync_fence.h](../../android/jni/android_drm/drm_sync_fence.h) 单独报告 fence 是否已结束，避免错误完成永久堵住队首。相关帧序列约束见 [../../android/jni/android_draw/render_model.h](../../android/jni/android_draw/render_model.h)。

### 2.3 内核协调队列与后备调度

[drm_atomic_overlay.h](drm_atomic_overlay.h) 在所属 LS 地址空间的 atomic 请求上识别 `user_data = 0x4c5344524d434f31ULL`。普通未标记请求仍保留原生语义；用户态已不提供原生对照测试入口。

1. `overlay_capture_request` 快照 connector、plane、CRTC 属性与输出指针，拒绝非零 reserved。
2. 首次挂层或配置变化经过原生解析和提交；`overlay_prepare_native` 创建候选配置，成功后由 `overlay_set_owned` 发布。
3. 稳定翻页由 `overlay_fast_ioctl` 在原生 modeset 属性锁之前校验 framebuffer 布局、取得输入 fence，并创建独立输出 sync_file。配置缓存中逐帧变化的 `FB_ID`、输入 fence 和输出指针不参与固定值比较。
4. 队列容量为四帧。合并或后备提交取得原生锁后，再核对配置身份、plane 归属和属性；系统已修改该 plane、发生模式切换等情况不强行合并。
5. 合入同设备、同 CRTC 的合适 HWC 提交后，仍执行 atomic check 和设备 `atomic_commit`。没有系统事件时转交 LS 事件，否则跟随系统已有 fence；已接受但后续失败的帧通过输出 fence 报错。

属性校验允许值为 `0` 的空 BLOB；非空 BLOB 和实际属性变化仍返回 ESTALE。这个边界修正已有 QEMU 覆盖，但未消除最新高通旋转忙失败。

后备调度依据已校验 `adjusted_mode` 的显示周期和真实完成时刻工作。完成后预留 `min(period / 8, 1ms)` 给系统提交，144Hz 下约 0.87ms；这是实测后的策略，不是 Google 规定的通用常数。已有提交在途时让出，worker 取得连接锁后再次复核，避免重复补帧。hrtimer 只唤醒 work，不在计时器上下文执行 modeset 操作。

旧固定 8ms 后备分支、旧锁内入队路径及 `overlay_fast_queue` 开关均已删除。没有修改 HWC 的 `expected_present_time`、扫描寄存器或完成语义。

### 2.4 高通与联发科约束

**高通时钟预算。** `overlay_update_clock` 通过原生 getter/setter 补偿 `core_clk`。LS plane 在 active CRTC 上存在时，以 `adjusted_mode.clock * 1000` 为补偿下限，受属性上限约束，并且不降低更高的上游预算。`overlay_clock_vote` 区分上游值与自身补偿，撤层时恢复上游预算。`overlay_clock_budget` 默认开启，仍支持加载时关闭。

RMX3888 历史测试中，上游预算约为 296827968Hz，144Hz 模式的像素时钟为 546980kHz。这里是请求预算，不是硬件频率实测。只补时钟即可解除当时的隔 TE 更新限制，仅增加带宽不足以解决。

**高通 plane 初始状态。** [../../android/jni/android_drm/drm_plane.h](../../android/jni/android_drm/drm_plane.h) 接管空闲 plane 时清除可选 `scaler_v1/v2`、`h_decimate/v_decimate`、`src_config`。空闲不代表旧 scaler 已复位，残留 pixel extension 尺寸可能导致 EINVAL。

**联发科在途限制。** [../../android/jni/android_drm/drm_display_pipeline.h](../../android/jni/android_drm/drm_display_pipeline.h) 通过 `PRESENT_FENCE` 与 `LAYERING_IDX` 属性组合识别需限制单个未完成提交的路径。已测设备的原生驱动仅保存一个 page-flip 事件，连续提交四帧时只最后一个输出 fence 完成。用户态保留提前绘制下一帧的能力，但必须等上一提交真实完成后再提交；其他设备保留原有流水线。

## 3. 资源归属与停止顺序

| 对象 | 职责与生命周期 |
| --- | --- |
| `overlay_request` | 纯属性快照，固定 connector、plane、CRTC 顺序 |
| `overlay_request_context` | ioctl 栈上下文，保存当前 task、借用的 file、原始请求和候选配置 |
| `overlay_configuration` | 不可变配置，持有 file 和布局基准 framebuffer 引用；借用固定 plane/CRTC 对象 |
| `overlay_frame` | 持有配置、本帧 framebuffer、输入 fence、输出事件及完成回调 |
| `overlay_queue` | 锁保护待提交帧、上下文、当前配置和最后接受的 framebuffer，并维护停止门禁 |
| `overlay_submit` | hrtimer、work、周期、完成时刻与在途计数；跨线程字段以原子操作发布 |
| `overlay_current` / `overlay_control_lock` | 会话身份、访问引用与串行启停，不代替 DRM 对象引用 |
| `overlay_clock_vote` | 在 CRTC 原生锁下维护上游及已应用预算 |
| 用户态 `pending_` / `FrameSequence` | 分别维护 atomic 资源引用和可绘制、待提交、在途、显示帧状态 |
| 测试 `commit_test` / `progress` | 分别维护提交采样和场景进度；旋转设置由套件保存、恢复 |

```mermaid
flowchart TD
    Context[ioctl 栈上下文] -->|持有候选| Config[不可变配置]
    Queue[队列当前归属] -->|成功后发布并持有| Config
    Queue -->|持有| Frame[待提交帧]
    Queue -->|单独保活| Active[最后接受的 framebuffer]
    Frame -->|持有| Config
    Config --> File[file 与布局基准 framebuffer]
    Frame --> Buffer[本帧 framebuffer 与同步对象]
    Submit[调度器] -->|临时引用| Frame
```

配置替换只释放队列的旧配置引用，旧帧继续保活自身配置。提交使用原生锁复核归属；遇到 EDEADLK，清空 atomic state 后 backoff 重建。完成回调记录时刻与在途数量，work 读取 source fence 状态，最终通过 `overlay_frame_put` 归还资源。

后备 worker 的 EDEADLK 重试覆盖 `atomic_check` 和提交阶段，已从队列取出的帧在退避后继续保有所有权，不因重试再次出队。失败日志区分 plane 归属变化、具体属性读回差异及驱动 atomic_check 拒绝。该诊断用于真机定位，模拟回归不能证明厂商驱动拒绝配置的原因已消除。

内核停止依次关闭入口、取消计时器与工作、取消未提交帧、等待在途引用、清理配置与会话，并处理停止期间到达的完成回调。用户态停止提交线程，排空已接受帧、等待 GPU、撤层，再释放渲染和扫描资源。

## 4. 最新验证结果与限制

### 4.1 设备与统计口径

| 项目 | 高通设备 | 联发科设备 |
| --- | --- | --- |
| 型号 | realme RMX3888 | PGZ110，MT6895 / Mali-G610 MC6 |
| 系统 / 内核 | Android 14 / Linux6.1 | Android 15 / Linux5.10 |
| 物理分辨率 | 1264x2780 | 1080x2412 |
| 测试逻辑分辨率 | 覆盖尺寸 1080x2376，横屏 2376x1080 | 随显示方向交换宽高 |
| 刷新率条件 | 已测 144Hz 模式 | 支持 120Hz，测试中实际出现 60/120Hz 切换 |
| 扫描内存路径 | Vulkan 图像直接扫描 | DRM dumb buffer 与 Vulkan GPU 复制 |

完成 FPS 使用成功输出 fence 对应的帧数除以实际耗时；多轮汇总使用总帧数除以总时间。它不是绘制调用次数，也不是直接采样的面板刷新率。首帧的 `vrefresh` 不能证明整轮保持同一模式。

`DRM_TEST_MODE` 每 250ms 查询模式并在变化时输出。`DRM_TEST_PACING` 记录用户态回收批次间隔的 P50/P95/P99/最大值，以及最后回收帧的记录、提交和完成耗时样本均值；`max_batch` 标明是否一次回收多帧。这些是用户态观察值，不能冒充面板逐帧扫描间隔或 GPU 实际执行耗时。

### 4.2 已验证的背压恢复改进

以下为高通同场景两轮忙注入对照，验证的是用户态背压恢复修改，早于后续空 BLOB 内核修改：

| 指标 | 修正前 | 修正后 |
| --- | --- | --- |
| 第 1 轮 FPS | 136.152 | 143.136 |
| 第 2 轮 FPS | 136.582 | 142.937 |
| 第 1 轮最大回收间隔 | 257.828ms | 20.684ms |
| 第 2 轮最大回收间隔 | 258.523ms | 19.702ms |

该结果证明额外约 250ms 的恢复停顿已经消退，不代表普通帧间抖动、旋转稳定性或功耗问题都已解决。

### 4.3 最新产物仍存在的失败

高通最新联合产物的旋转忙专项结果如下，首轮失败后结束该场景：

| 指标 | 实测 |
| --- | --- |
| 完成 FPS | 110.818 |
| EBUSY 注入次数 | 14 |
| 同步 atomic 次数 | 26，原断言要求 1 |
| 最大回收间隔 | 270.512ms |
| 退出 / 撤层 / 设置恢复 | `status=-71 detach=0 restore=0` |
| 伴随事件 | ESTALE 完成事件 |

空 BLOB 边界修正未消除此失败。仍需区分系统重配 plane 与恢复流程中的重复撤层，保留现有断言，不能仅凭平均 FPS 判定通过。

联发科此前八项全套中，旋转忙第二轮、生命周期第十轮曾在 atomic ioctl 返回 EINVAL(-22)，撤层成功；该错误根因仍未确认。后续标准首选 120Hz 与最小刷新率请求也未阻止实际 CRTC 切回 60Hz，三轮为 62.064 / 59.675 / 59.661 FPS。固定模式调试入口已按 AOSP 源码核对，但后续请求未取得设备执行结果，固定 120Hz 性能仍待验证。

长期热稳定性、功耗、多显示器、异常热拔插以及其他内核版本仍缺少覆盖。历史运行中的 KGSL `kobject_put` 告警未在本任务中修复；“某轮未新增告警”不等于该告警已消失。

### 4.4 本地回归与构建

用户态完成回归覆盖非阻塞和阻塞等待下的 ESTALE、ECANCELED、EIO，以及超时、查询失败、引用释放、后续成功帧、连续 EINTR 重试、撤层中断和 EINVAL 不重试。3 组 plane 配置与 6 组完成用例通过。

13 项 GKI QEMU 回归覆盖身份与安装回滚、权限转发、用户指针、停止排空、队列取消、完成转发、事件归属、时钟预算、请求快照和前置队列。新增空 BLOB、非空 BLOB、属性变化检查通过，guest 无内核告警且模块正常卸载。夹具按 GKI 要求初始化、释放 `acquire_ctx`，framebuffer 引用使用真实的最终释放回调。

NDK 正式程序和 Linux6.1 模块构建通过。上述替身回归明确标记 `hardware=not_tested`，验证的是边界与生命周期，不能替代真机显示和性能验收。

## 5. 测试与复现

### 5.1 正式程序入口

使用具备 root、匹配模块和显示访问权限的 Android 环境。菜单选择 **8**，或执行：

```sh
./LS_KTool --drm-test all
./LS_KTool --drm-test run 10 3
./LS_KTool --drm-test busy 5 2
./LS_KTool --drm-test rotate 2 3 0123021320310
./LS_KTool --drm-test rotate-fast
./LS_KTool --drm-test rotate-busy
./LS_KTool --drm-test --help
```

参数形式为 `--drm-test [场景 [秒数 [轮数 [旋转序列]]]]`。无场景等同 `all`；`all` 不接受覆盖参数。秒数为 1..120，轮数为 1..12；仅旋转场景接受 1..64 位的 0..3 方向序列。

| 场景 | 默认覆盖 | 默认轮数 |
| --- | --- | --- |
| `run` | 每轮 10 秒正常绘制 | 3 |
| `rotate-four` | `01230`，四方向并回到起点，每方向保持 2 秒 | 1 |
| `rotate` | `0123021320310`，覆盖全部 12 种有向转换，每步保持 2 秒 | 3 |
| `rotate-fast` | 共 312 次快速旋转请求，验证末方向稳定并继续完成帧 | 6 |
| `startup` | 四方向分别创建渲染器，每方向 2 轮、每轮 3 秒 | 8 |
| `busy` | 每轮 5 秒，注入一次 EBUSY | 2 |
| `rotate-busy` | 方向矩阵与忙注入，每轮预期 14 次 EBUSY | 2 |
| `lifecycle` | 每轮 5 秒，创建、运行、排空、撤层 | 12 |

默认完整执行共 37 轮。单个场景失败可能提前结束其剩余轮次，套件继续执行其他场景；汇总时必须报告实际轮数。

主程序后台化后在启动工作目录写入 `log.txt`，再次启动会覆盖该日志。父进程返回 0 只说明后台启动成功，最终验收必须读取完整日志中的场景结果、每轮结果和套件汇总。通过条件为各轮 `status=0 detach=0`、设置恢复成功，且最终汇总为：

```text
DRM_SUITE_RESULT cases=8 failed=0 restore=0 status=0
```

以上是通过条件示例，不是最新产物的实测结果。旋转设置由套件统一保存、恢复；快速旋转期间系统可以合并中间请求。

### 5.2 构建与局部回归

从仓库根目录构建正式程序时指定目标，避免默认 `all` 触发自动推送：

```sh
ndk-build -C android ./libs/arm64-v8a/LS_KTool -j12
```

Linux6.1 模块沿用 [../../build_all.sh](../../build_all.sh)，执行 `bash build_all.sh 6.1-Android14`。脚本会询问是否剥离符号、递增驱动版本并打包；构建一个内核版本不代表其他内核模块也已更新。更新设备模块前先通过主程序模式 0 停止旧模块，并确认 hook 已移除。

内核回归入口为 [../arm64_tests/drm_overlay/run_qemu.sh](../arm64_tests/drm_overlay/run_qemu.sh)，调用现有 GKI 构建环境并检查 13 项用例、guest 告警和模块卸载。用户态回归使用 [../arm64_tests/drm_overlay/drm_completion_test.cpp](../arm64_tests/drm_overlay/drm_completion_test.cpp)，以 NDK `clang++` 编译：

```sh
clang++ --target=aarch64-none-linux-android26 -std=c++26 -O2 -static-libstdc++ \
    -Wl,--wrap=ioctl -Wl,--wrap=poll -Iandroid/jni -Iandroid/jni/include \
    lsdriver/arm64_tests/drm_overlay/drm_completion_test.cpp -llog -o drm_completion_test
```

在 Android 上运行后应输出 `DRM_PLANE_CONFIG_PASS cases=3 hardware=not_tested` 和 `DRM_COMPLETION_PASS cases=6 hardware=not_tested`。

### 5.3 刷新率与日志核验

测试前记录逻辑与物理尺寸、旋转设置、实际显示模式及刷新率偏好。测试中结合 `DRM_TEST_MODE` 变化记录与 `DRM_TEST_PACING` 分布判断节奏；250ms 模式采样不是连续硬件跟踪，必要时结合显示完成或 TE trace。分析 trace 前确认各 CPU 的 overrun / dropped 为 0，并同时统计 LS 与 HWC 负载。

临时刷新率设置应按测试前快照恢复。以下命令对应本次联发科保存的原值，不能作为其他设备的通用默认值：

```sh
settings delete system min_refresh_rate
settings put system peak_refresh_rate 120.00001
cmd display clear-user-preferred-display-mode 0
```

最新高通证据包括设备测试目录中的 `pacing-before-run.log`、`pacing-before-busy.log`、`pacing-after-busy.log`、`pacing-after-rotate-busy.log` 和 `pacing-final-rotate-busy.log`；最后一次联合产物结果也已归档到本机 `%TEMP%/drm_qualcomm_pacing_final_rotate_busy.log`。不同产物和场景的日志分别保留，不能将早期通过日志归到最新产物。

## 6. 代码入口与源码依据

### 6.1 本仓库入口

| 文件 | 主要职责 |
| --- | --- |
| [drm_atomic_overlay.h](drm_atomic_overlay.h) | 协调入口、请求快照、HWC 合并、后备调度、时钟补偿和引用清理 |
| [../../android/jni/android_draw/vulkan_imgui_renderer.h](../../android/jni/android_draw/vulkan_imgui_renderer.h) | 绘制编排、方向与输入、错误恢复 |
| [../../android/jni/android_draw/vulkan_drm_backend.h](../../android/jni/android_draw/vulkan_drm_backend.h) | Vulkan 资源、提交线程、帧序列、排空与撤层 |
| [../../android/jni/android_draw/vulkan_scanout_image.h](../../android/jni/android_draw/vulkan_scanout_image.h) | 图像导出、DMA_BUF 导入、GPU 复制及同步 |
| [../../android/jni/android_drm/drm_atomic_state_manager.h](../../android/jni/android_drm/drm_atomic_state_manager.h) | atomic 请求、EINTR 重试、fence 队列和完成回收 |
| [../../android/jni/android_drm/drm_display_pipeline.h](../../android/jni/android_drm/drm_display_pipeline.h) | 显示查询、plane 选择、尺寸限制与单在途识别 |
| [../../android/jni/include/test/drm_automation_test.h](../../android/jni/include/test/drm_automation_test.h) | 八项套件、忙注入、模式与性能采样、设置恢复 |
| [../../android/jni/src/main.cpp](../../android/jni/src/main.cpp) | 菜单 8、命令行入口、后台化与日志输出 |
| [../arm64_tests/drm_overlay/drm_overlay_test.c](../arm64_tests/drm_overlay/drm_overlay_test.c) | 内核协调边界与生命周期回归 |

### 6.2 AOSP、GKI 与厂商实现

| 来源 | 核对内容 |
| --- | --- |
| [AOSP DrmAtomicStateManager](https://android.googlesource.com/platform/external/drm_hwcomposer/+/refs/heads/main/drm/DrmAtomicStateManager.cpp) | 提交前等待上一帧 present fence、保活新旧 framebuffer、完成后回收 |
| [GKI android14-6.1 atomic helper](https://android.googlesource.com/kernel/common/+/refs/heads/android14-6.1/drivers/gpu/drm/drm_atomic_helper.c) | `hw_done`、`flip_done`、`cleanup_done` 的区别；提交背压、可中断等待与资源生命周期 |
| [GKI android14-6.1 atomic UAPI](https://android.googlesource.com/kernel/common/+/refs/heads/android14-6.1/drivers/gpu/drm/drm_atomic_uapi.c) | 属性解析、IN_FENCE_FD / OUT_FENCE_PTR、fd 安装与失败清理 |
| [GKI android14-6.1 CRTC](https://android.googlesource.com/kernel/common/+/refs/heads/android14-6.1/drivers/gpu/drm/drm_crtc.c) | CRTC fence 创建与序号；协调路径使用独立 fence context |
| [AOSP Android15 SurfaceFlinger](https://android.googlesource.com/platform/frameworks/native/+/refs/heads/android15-release/services/surfaceflinger/SurfaceFlinger.cpp) | 首选模式与固定模式调试覆盖的区别，不能仅凭偏好设置认定实际刷新率 |
| [高通 sde_core_perf](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8650/blob/oneplus/sm8650_v_15.0.0_oneplus12/vendor/qcom/opensource/display-drivers/msm/sde/sde_core_perf.c) | HWC 性能属性与显示时钟预算 |
| [高通 msm_atomic](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8650/blob/oneplus/sm8650_v_15.0.0_oneplus12/vendor/qcom/opensource/display-drivers/msm/msm_atomic.c) | pending、连接锁、状态交换与完成等待 |
| [高通命令模式 encoder](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8650/blob/oneplus/sm8650_v_15.0.0_oneplus12/vendor/qcom/opensource/display-drivers/msm/sde/sde_encoder_phys_cmd.c) | TE、WR_PTR 与 commit done 时序 |

AOSP/GKI 用于核对通用契约，厂商实现用于解释平台差异。NONBLOCK 不保证 ioctl 内部完全不等待，提交返回成功也不代表已经上屏；不能用盲目增加队列深度代替正确的完成同步。

## 7. 历史优化证据

本节记录旧版本和特定负载下的结果。历史比较基准为 `66f125b81827a45088722cff78d1abfdb26d7403`，提交时间 `2026-12-29T18:20:55+08:00`，不是当前版本标识。旧九项套件含原生对照，共 43 轮；当前八项套件不再包含它。

### 7.1 时钟预算与用户态流水线

2026-12-29 的阶段性测量：

| 修改或场景 | 结果 |
| --- | --- |
| 初期协调提交 | 原生约 34.19 FPS，协调后约 59.07 FPS |
| 仅补带宽 | 64.614 / 61.666 FPS |
| 仅补时钟，仍使用旧等待策略 | 89.545 / 88.302 FPS |
| 补时钟并改进用户态流水线 | 129.625 FPS |
| 普通绘制三轮 | 126.970 / 128.069 / 128.083 FPS，合计 127.707 FPS |
| 同进程旧对照模式 | 原生 34.855 FPS、协调 127.007 FPS，约 3.64 倍 |
| 生命周期十二轮 | 合计 126.957 FPS |

两次约 8 秒 trace 记录解释了隔 TE 更新限制，均确认 overrun / dropped 为 0：

| 指标 | 仅协调提交 | 时钟与流水线优化后 |
| --- | --- | --- |
| 面板 TE | 约 144 次/秒 | 约 144 次/秒 |
| CRTC 完成 | 578 次，约 72.1 次/秒 | 1155 次，约 144.1 次/秒 |
| SDE 完成等待均值 | 12.81ms | 6.18ms |
| HWC 成功 ioctl | 559 次 | 1002 次 |
| LS 完成 FPS | 59.774 | 123.511 |

优化前 `rd_ptr_irq` 约每 6.94ms 到达，而 `wr_ptr_irq`、`ctl_done_irq` 和 CRTC 完成约每 13.89ms 到达。该证据区分了面板 TE 与实际更新频率。

### 7.2 前置队列的同模块对照

2026-12-30 使用结构重构前的同一候选模块和主程序，通过当时的 `overlay_fast_queue` 参数对照。面板为 144Hz，HWC 约 64 次/秒；与前一阶段约 123 次/秒的 HWC 负载不同，不能将跨阶段 FPS 差值全归因于代码。

| 8 秒 trace 指标 | 前置队列关闭 | 前置队列开启 |
| --- | --- | --- |
| LS 完成 FPS | 143.333 | 144.095 |
| LS atomic ioctl 均值 | 2.7336ms | 0.0582ms |
| LS connector 锁睡眠 | 518 次，累计 2820.815ms | 未观察到该等待栈 |
| HWC 成功 ioctl | 510 次 | 507 次 |
| HWC ioctl 均值 | 3.9836ms | 1.9432ms |
| CRTC 完成次数 | 1152 | 1153 |
| overrun / dropped | 均为 0 | 均为 0 |

主要收益是消除稳定翻页的入队阻塞。该阶段旧九项套件通过，普通绘制合计 143.905 FPS，生命周期 143.757 FPS。后续已删除该开关，不能用当前模块复现旧命令。

未保留的方案也有实测依据：固定延迟后立即重排 worker 曾使 HWC 从约 123 降到约 88 次/秒；等两个周期或接近下一刷新才补帧，LS 又降至约 123..124 FPS；优先等待显示 fence、延后收提交结果曾使约 127 降至 91 FPS。单独拆锁或增加带宽也未带来明显改善。

### 7.3 结构整理与完成帧修复

历史 Linux6.1 / ARM64 DWARF 尺寸记录：

| 结构 | 整理前 | 整理后 |
| --- | --- | --- |
| `overlay_frame` | 168 字节、14 个成员 | 136 字节、9 个成员 |
| `overlay_configuration` | 480 字节 | 440 字节 |
| `overlay_request_context` | 472 字节 | 496 字节 |

最后一项因包含原始 atomic 请求头而增大；这是结构尺寸，不等于函数栈用量。同一用户态、各三轮 5 秒的旧/重构模块结果为 143.815 / 143.566 FPS，均正常退出；该短测未观察到明显退化，也不足以证明性能提升。

以下各行是不同历史阶段，均曾完成当时的九项、43 轮套件：

| 阶段 | 普通绘制 FPS | 生命周期 FPS | 说明 |
| --- | --- | --- | --- |
| 前置队列优化 | 143.905 | 143.757 | 当时原始时钟预算恢复一致 |
| 结构归属重构 | 143.880 | 143.777 | 旧原生/协调对照为 34.797 / 143.682 FPS |
| 调用顺序与封装整理 | 143.806 | 143.662 | 旧原生/协调对照为 34.786 / 143.961 FPS |
| 失败完成帧回收修复 | 60.301 | 未单列 | 43 次首帧快照中 40 次为 60Hz、3 次为 120Hz，不与上述 144Hz 结果直接比较 |

失败完成帧修复的确定性依据是：旧代码遇到已结束的错误 fence 后未出队，同一完成回归在旧版失败、修复版六组通过。历史某次未复现其他失败，不等于所有错误都已修复；例如 ESTALE(-116) 作为进程退出码时会显示低 8 位值 140，仍应以完整场景日志判断。

历史主机日志按 `%TEMP%/drm144_*`、`drm_fast_*`、`drm_structure_*`、`drm_cleanup_*`、`drm_estale_*`、`drm_completion_*` 归档。这些临时文件不是仓库内的长期证据库，本文保留关键数值、测试条件与适用范围。

## 8. 本轮卡顿与闪屏针对性优化（2026-12-30 晚）

### 8.1 定位依据

用户反馈上屏帧率卡、滑动时卡屏闪屏。结合当前源码路径与真机只读诊断（RMX3888，144Hz，设备正在运行其他重负载业务，未重启/推送产物）：

- `dmesg` 出现 `drm_overlay: stage=ownership plane=97 owned=0 current_fb=0 current_crtc=0 expected_crtc=205`，与第 4.3 节的 ESTALE 恢复现象一致。
- `VulkanImGuiRenderer::DrawFrame` 以 250ms 周期查询显示方向，期间用旧方向继续绘制并提交，旋转/滑动后最长约 250ms 的滞后与拉伸窗口。
- `VulkanDrmBackend::Configure` 对任何方向/归属变化都无条件先执行阻塞 `atomic_.Detach()`，再 `vkDeviceWaitIdle` 与重建 4 组 Vulkan/DRM 扫描资源；既是第 4.3 节 blocking atomic 计数偏高的来源，也在撤层与重建之间留下无 LS 画面的空洞。
- `DrmAtomicStateManager::Complete` 在 `timeout == 0` 时使用 `try_lock`，与提交线程临界区重叠时会误报 `-EINPROGRESS`，跳过一次完成回收。
- 内核补帧 work 挂在普通 `system_wq`，游戏/GPU 高负载下容易被延后，放大帧间隔抖动（对应第 4.3 节 270ms 级停顿风险）。

### 8.2 改动

| 位置 | 改动 | 依据 |
| --- | --- | --- |
| `android_draw/vulkan_imgui_renderer.h` | 显示几何查询周期 250ms → 32ms；ESTALE 不再强制完整重配（优先走轻量恢复） | 缩短方向切换的错误绘制窗口，减少误触发的阻塞撤层 |
| `android_drm/drm_atomic_state_manager.h` | 新增 `IsOwned()`；非阻塞 `Complete` 改为普通 `lock()`；提交成功但无输出 fence 时回滚入队并报 `-EPROTO` | 归属可判定才复用资源；AOSP `DrmAtomicStateManager` 由互斥锁保护队列与完成事件 |
| `android_draw/vulkan_drm_backend.h` | `Configure()` 分级恢复：排空在途后，若扫描尺寸未变且 plane 仍归本会话、`display_.Query()` 与 `TEST_ONLY` 通过，则只丢弃待提交帧并保留 displayed 引用，跳过撤层与资源重建；补充完成不匹配/序列拒绝诊断 | 对齐 AOSP 先排空、能复用即复用的恢复顺序；避免阻塞撤层与 `vkDeviceWaitIdle` 空洞 |
| `lsdriver/kernel_render/drm_atomic_overlay.h` | 补帧 work 改由会话级 `WQ_HIGHPRI \| WQ_UNBOUND` 专用队列调度，停止时销毁；plane 归属判定改为“当前 fb 或最近接受的 fb 集合”（`overlay_queue.recent`），不再要求与最后一次提交的 fb 严格相等 | 降低高负载下的补帧排队延迟；高通异步 `commit_tail` 期间 `plane->state` 会滞后于 `overlay_queue.framebuffer`，严格相等会把正常帧误判成 ESTALE |

轻量恢复不调用 `sequence_.Detach()`，因此仍显示的 framebuffer 引用不会被提前释放；`TEST_ONLY` 也不会改动当前 plane 配置，失败时仍能安全回退到完整撤层重配路径。

### 8.3 真机验证结果（RMX3888，Android14 / Linux6.1，144Hz）

使用仓库脚本在 WSL 中编译 `bash build_all.sh 6.1-Android14`，NDK 编译 `LS_KTool`，均通过；推送新模块与新程序到设备验证后已恢复原常驻服务与刷新率设置。测试日志见 `arm64_tests/drm_overlay/last_device_test.log`。

| 项目 | 结果 |
| --- | --- |
| 完整八项 37 轮套件 | `DRM_SUITE_RESULT cases=8 failed=0 restore=0 status=0`，全部轮次 `status=0 detach=0` |
| `rotate-busy`（修复前 110.818 FPS、blocking_atomics=26、270ms 停顿） | 两轮 142.399 / 142.005 FPS，均 `count=14 blocking_atomics=1`，无断言失败 |
| `rotate` 三轮 | 142.2 / 142.4 / 142.3 FPS |
| `rotate-fast` 六轮 | 137.7 ~ 141.2 FPS |
| `startup` 八轮 | 140.6 ~ 143.6 FPS |
| `busy` 两轮 / `lifecycle` 十二轮 | 142.7 / 141.8 FPS；142.0 ~ 143.2 FPS |
| 144Hz 固定复跑 `run 10 3` | 143.118 / 143.008 / 142.821 FPS，全程 144Hz，0 次 ESTALE |
| 套件期间 `gap_max_us` | 最大 41.6ms（旋转切换点），无 270ms 级停顿 |

说明：完整套件中 `run` 首轮为 71.264 FPS，日志显示测量期间 SurfaceFlinger 把显示模式从 144Hz 切到 120Hz（全日志出现 8 次 120Hz、1 次 60Hz 的 `DRM_TEST_MODE` 记录），属于系统动态刷新率干扰而非程序错误；在恢复 144Hz 后复跑 `run 10 3` 即得到上表 143 FPS 且零 ESTALE。旋转四个方向仍会有少量 ESTALE 完成事件（该轮 15 次、`run` 首轮 174 次），均被轻量恢复处理，不再触发完整撤层重建。

### 8.4 验证范围与后续

- 已验证：`build_all.sh 6.1-Android14` 模块编译通过并完成真机加载（dmesg hook original 均为原始指令）；完整八项 37 轮通过；固定 144Hz 复跑 `run` 通过。
- 未覆盖：其他内核版本（6.12/6.6/5.10 等）未重新编译；联发科设备（Mali 复制路径、`single_pending_commit` 单事件槽）未复测；长期热稳定性与功耗未测。
- 下一步深度优化方向：扫描尺寸变化时先准备新资源并保留最后显示 framebuffer 引用，再通过原生 NONBLOCK 配置提交替换 plane geometry，省去阻塞撤层；该方案涉及双份扫描资源生命周期，需在可真机回归时单独实施。