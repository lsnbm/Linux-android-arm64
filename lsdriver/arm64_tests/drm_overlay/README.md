# DRM 共享图像与单入口转发

[drm_atomic_overlay.h](../../kernel_render/drm_atomic_overlay.h) 只识别所属 LS 地址空间并转发 atomic ioctl。请求内容交给原生 drm_mode_atomic_ioctl，由它完成属性解析、fence、state、锁重试、校验和提交。LS 主动提交，不等待 SurfaceFlinger 产生新帧。

## 提交边界

- 唯一显示入口是 `drm_ioctl`，按会话 mm 识别 LS；非 LS、非 atomic 请求继续原函数。没有 commit/check hook、HWC 提交包装或等待系统帧的 pending。
- 用户态每个请求仍只执行一次 `DRM_IOCTL_MODE_ATOMIC`。内核复制请求头，保留属性数组地址、数量、flags、reserved 和 user_data；不再限制为单 plane 或 flags=0。
- 通过 `drm_ioctl_kernel` 调用原生 handler，只为所属 LS 去除 `DRM_MASTER` 权限要求，保留该 helper 的其他检查。这是权限例外，不能称为完全未改变权限的转发。
- 不修改 plane、CRTC、zpos、scaler、ROI 或 fence，不构建 atomic state；原生 EDEADLK 重建属于 DRM handler。没有失败重提、自动撤层或错误转换；请求头复制失败按原生约定返回 EFAULT。
- 接口表只有 `drm_ioctl_kernel`、`drm_ioctl_flags`、`drm_mode_atomic_ioctl`。不维护 active framebuffer、submitted state 或 commit_task，也不持有显示对象引用。
- 身份和接口先准备，最后安装入口。停止先摘入口并等待本功能在途 refs，再释放 mm/PID 和接口表；不发撤层提交。正常撤层由用户态负责，文件关闭时 framebuffer 清理由原生 DRM 完成。

LS 持有 `/dev/dri/card0` 的 fd，为标准 ioctl 和 framebuffer 提供文件上下文，并未取得 DRM master。提交工作仍在内核完成；完全取消这个 fd 会变成另一种自定义数据接口。

## 用户态请求

- [drm_display_pipeline.h](../../../android/jni/android_drm/drm_display_pipeline.h) 查询 active connector/CRTC 和空闲物理 plane；[drm_plane.h](../../../android/jni/android_drm/drm_plane.h) 配置几何、最高 zpos、alpha 和混合方式。尺寸使用逻辑合成区域，不依赖易过期的已用层级快照。
- [drm_atomic_state_manager.h](../../../android/jni/android_drm/drm_atomic_state_manager.h) 每个请求执行一次 atomic，顺序为 connector CRTC_ID、plane 属性、CRTC OUT_FENCE_PTR。首先取得原生 connection_mutex，解析阶段的 EDEADLK 由 ioctl 清空并重建状态，避免厂商提交阶段放锁后沿用旧状态的已知路径；正常同步撤层也保持 connector 优先。详见 [panic 分析](../../../panic/docs/drm_atomic_panic_20261229.md)。
- 呈现采用 NONBLOCK、GPU sync_file 的 IN_FENCE_FD 和显示 OUT_FENCE_PTR。接口不支持直接报错，不降级重提；ioctl 接收成功不计完成帧。首次失败不发送空撤层，失败不清除此前成功记录。
- 查询快照不等于预留。现在没有内核锁内的占用复核，也没有系统接管后的撤层保护；HWC 可在查询、呈现、撤层之间改变 plane。CRTC 和带宽仍共享，不能保证全场景可见或无竞争。
- 已移除的 SDE scaler/ROI 适配不会在内核恢复；厂商旧属性、局部刷新和其他显示配置仍需额外实机覆盖。

## AOSP 分层与命名

对齐 drm_hwcomposer 的职责和所有权，不复制整个 Composer HAL。文件名统一采用小写 snake_case，include 和本地文档链接使用完全一致的拼写，减少跨平台大小写差异；类型和方法保留 PascalCase，成员采用 snake_case，私有成员保留尾随下划线。第三方代码、其他功能模块及上游源码 URL 不参与迁移。

| 文件 | 职责与所有权 |
| --- | --- |
| [drm_device.h](../../../android/jni/android_drm/drm_device.h) | 打开 primary 节点、启用 atomic；共享同一个 DRM 文件上下文，未成为 master。 |
| [drm_property.h](../../../android/jni/android_drm/drm_property.h) | 属性查询、范围和枚举解析。 |
| [drm_plane.h](../../../android/jni/android_drm/drm_plane.h) | plane 能力、格式、可用性和属性配置。 |
| [drm_display_pipeline.h](../../../android/jni/android_drm/drm_display_pipeline.h) | 组合 connector、CRTC、plane；不发提交、不持有显示 fence。 |
| [drm_fb_importer.h](../../../android/jni/android_drm/drm_fb_importer.h) | GetOrCreateFbId 导入 PRIME，按 GEM handle 缓存弱引用；DrmFbIdHandle 持有设备 fd、DMA-BUF、GEM、FB。相同 handle 的布局冲突直接报错。 |
| [drm_atomic_state_manager.h](../../../android/jni/android_drm/drm_atomic_state_manager.h) | ExecuteAtomicCommit、单次 ioctl、显示 fence、有界 pending 队列和 active framebuffer。成功完成下一帧才释放上一帧引用。 |
| [vulkan_scanout_image.h](../../../android/jni/android_draw/vulkan_scanout_image.h) | Vulkan 图像、导出内存、GPU fence/semaphore 和外部队列所有权；不再包含 DRM framebuffer。 |
| [vulkan_drm_backend.h](../../../android/jni/android_draw/vulkan_drm_backend.h) | 组合图像与导入资源、GPU 命令、四 buffer 轮转和提交 worker。 |
| [vulkan_imgui_renderer.h](../../../android/jni/android_draw/vulkan_imgui_renderer.h) | 业务绘制、输入、显示方向和重配置编排。 |
| [render_model.h](../../../android/jni/android_draw/render_model.h)、[imgui_draw_data.h](../../../android/jni/android_draw/imgui_draw_data.h) | 不访问 DRM/Vulkan 的尺寸、轮转和绘制变换行为。 |
| [sync_fence.h](../../../android/jni/include/base/sync_fence.h) | 通用 sync_file 状态检查，不依赖 DRM 显示管线。 |

旧的混合职责 DrmDisplay 和 DrmScanoutBuffer 已删除，没有旧命名兼容包装。导入层共享设备引用，framebuffer 不依赖借用的裸 fd；atomic 层独立保活 active/pending framebuffer，Vulkan 层只负责 GPU 资源。停止仍为排空提交、等待显示 fence、GPU idle、同步撤层、销毁 ImGui、释放资源和设备。

## 异步呈现

worker 直接把共享 framebuffer 和 GPU acquire fence 交给 atomic，不在 CPU 等 GPU 或复制像素。atomic 管理器按提交顺序 poll 完成 fd 并检查 SYNC_IOC_FILE_INFO；只有成功完成才转 active，随后通知 buffer 模型允许复用旧图像。错误/未完成不释放上一帧；队列固定四项，不无限排队。

AOSP DrmAtomicStateManager 的单 staged 调度曾实测 10 秒 271 帧，低于这里的有界流水线，因此没有照搬其调度策略。这里依然是 LS/HWC 两个提交者，并非统一 Composer；尚无 VSync 预测或 plane 预留。NONBLOCK 仍可能等待厂商 pending CRTC/plane。

## 共享扫描图像

每张图像只分配一次：Vulkan BGRA8888 线性颜色附件、dedicated 可导出内存；通过 vkGetImageSubresourceLayout 获取真实 offset/rowPitch，将导出 fd 经 PRIME_FD_TO_HANDLE 和 ADDFB2 注册为 ARGB8888 framebuffer。初始化查询线性颜色/混合、外部图像和 sync_file 导出能力，失败直接返回。

逐帧只提交绘制命令，将颜色附件转换为 GENERAL 并释放给 FOREIGN 队列。导出 SYNC_FD semaphore 给 IN_FENCE_FD；复用前确认 GPU 完成且显示端已不再扫描该图像，再获取外部队列所有权。应用路径没有 vkCmdCopyImageToBuffer、HOST readback、dumb buffer 或逐行 memcpy；像素检查只存在于不上屏测试中。

目标 Adreno 750 没有 VK_EXT_external_memory_dma_buf，本实现使用经该固件实测可被 PRIME 导入的 OPAQUE_FD 导出。OPAQUE_FD 不是跨驱动通用 DMA-BUF 承诺，不能把任意 dumb fd 反向当作 OPAQUE_FD 导入。未证明其他 GPU/固件兼容；仍无 Surface，也未恢复 Composer/AHB 路线。这里的零复制指应用不再执行像素搬运，不宣称硬件内部完全没有布局处理。

## 可复用组件

- [libdrm](https://android.googlesource.com/platform/external/libdrm/) 提供 DRM/KMS 查询、atomic 请求和事件封装，本身不管理 GPU 绘制或应用 buffer 流水线。
- [AOSP libsync](https://android.googlesource.com/platform/system/core/+/refs/heads/android16-release/libsync/sync.c) 提供 fence 等待、合并和查询。本版沿用现有 raw ioctl 层，通过同一 poll/sync_file UAPI 确认完成，不新增私有系统库依赖。
- [drm_hwcomposer](https://android.googlesource.com/platform/external/drm_hwcomposer/+/refs/heads/main/README.md) 是完整 Composer HAL 实现和参考，不是能直接并行挂在现有高通 HWC 旁边的附加覆盖层库；替换现有 HWC 属于另一项系统集成工作。

## QEMU 回归

测试直接包含正式实现，使用真实 kernel mutex、completion、kthread 和用户内存访问。DRM handler、符号解析和 hook 安装使用受控替身；不再复制 plane/state 管理或模拟 DRM 属性解析。

当前 7 组：`start_rollback`、`identity`、`forwarding`、`native_errors`、`uaccess`、`install_ready`、`drain_refs`。

覆盖三符号缺失、安装失败与幂等、mm 身份和 TGID 停止边界、非 atomic/非 LS 不改寄存器、多对象及全部请求字段原样传递、权限只去 DRM_MASTER、原生 handler 单次调用、原错误保留、真实 copy_from/to_user 故障、安装期间入口可用、停止排空后释放引用。原生 EDEADLK 的内部重试不属于转发层测试范围。

```powershell
wsl -e bash -lc 'bash /mnt/e/1.CodeRepository/Android/Kernel/lsdriver/arm64_tests/drm_overlay/run_qemu.sh'
```

脚本构建 module、生成临时 initramfs，并检查 QEMU 中的全部用例、模块加载和卸载。可通过 KERNEL_DIR、KERNEL_BUILD、KERNEL_IMAGE、CLANG_ROOT、NDK_ROOT 指定环境；缺少 Module.symvers 时仅放宽 modpost，仍验证实际加载。

2026-12-29：单入口版 7 组全部通过，guest `loaded=1 unloaded=1`。主模块、正式 LS_KTool 和独立 NDK 集成测试构建通过。构建环境仍有既有告警及 Module.symvers 缺失；IDE 缺少内核 include 路径不代表上述实际构建失败。

QEMU 不验证真实 inline hook 指令回放、厂商 ABI、物理 plane 分配或实体屏像素，输出保留 `hardware=not_tested`。

## 真机验证

[drm_overlay_test.cpp](../../../android/tests/drm_overlay/drm_overlay_test.cpp) 使用正式 Driver 与 VulkanImGuiRenderer；[Android.mk](../../../android/tests/drm_overlay/Android.mk) 独立构建，不触发主工程默认部署。NDK_OUT、NDK_LIBS_OUT 使用临时目录。

- `display`：仅查显示配置及可用 plane，不连接驱动或提交。
- `resources`：只读打印全部 plane 的 CRTC/FB 占用、格式、multirect 与空闲条件；不连接 Driver，atomic_calls=0。
- `probe`：握手；`stop`：通过 ExitKernel 停止旧线程和 hook。
- `run`：运行 10 秒，报告呈现数、UI 循环数、实际绘制回调数、最长 drawFrame 及分阶段耗时，最后撤层。
- `busy`：仅测试链接的 ioctl wrapper 在第 2 次呈现注入 EBUSY，覆盖 250 ms 显示重查间隔内的恢复；不修改正式程序。
- `rotate`：30 秒内检查 0/90/180/270/0 五阶段并恢复原 user-rotation；OEM 固定方向设置需要外部保存和恢复。
- `geometry`：不连接驱动，验证四方向顶点、裁剪、UV/颜色、触摸逆变换及 buffer 模型。包含乱序/重复完成、失败保留旧帧、全部 buffer 忙时拒绝复用，以及 fence 未完成/成功/错误/无效 fd 的边界检查；受控 fence 替身不代表真实显示完成。
- `atomic-request`：完全截获 atomic、不连接 Driver。13 次请求验证 connector 优先、输入 fence、错误不重提、正常撤层、满队列背压、乱序完成以及 active/pending 引用释放；不转发真实 atomic。
- `atomic-contention`：完全合成管线与 ioctl，不打开 DRM、不需要 root 或空闲 plane。后台 atomic 挂起时检查 Complete(0) 立即返回 EINPROGRESS；1 秒保护超时用于识别旧阻塞行为，同时验证 framebuffer 保活、完成后回收及正常撤层。
- `interop`：查询实际 Vulkan 外部能力、导入共享图像，并验证重复导入缓存和设备 fd 生命周期；不提交显示。
- `render-only`：绘制共享图像并导出真实 GPU sync_file，四 buffer 重复两轮验证同画面逐字节一致、变化画面不同。预热 1 秒、测量 10 秒，排空 GPU 后计数；计时外读取实际 DMA-BUF 检查像素，atomic_calls=0。
- 旧 `render-dynamic` 与危险 `present-only` 均已移除。

目标设备为 realme RMX3888、ADB serial `2912b4a6`、Android 14 / Linux 6.1，运行 Qualcomm HWC。测试使用临时程序和模块，不覆盖设备正式 LS_KTool。替换模块前通过 ExitKernel 停旧；停止隐藏模块不等于 rmmod，不重复加载同一版本。

```powershell
adb -s 2912b4a6 shell "su -c 'chmod 755 /data/local/tmp/drm_overlay_test && /data/local/tmp/drm_overlay_test run'"
```

验证必须同时观察 LS、HWC 和 SurfaceFlinger：呈现帧数不等于实体像素正确，也不能单独证明系统流畅。旧合入版曾出现 HWC EBUSY/flush 与 SF Invalid present fence 循环，不能把旧版完成帧数作为当前主动提交版的性能结论。

用户态 Android log tag 为 `ls`，RenderVK/DRM 是消息前缀。当前报告 record_us、submit_us、present_us、completion_us；旧 gpu_us/copy_us 字段已随 CPU 等待/复制步骤删除。completion_us 从 atomic 管理器开始提交到观察 fence 成功，包含调用、排队和调度，不是硬件 timestamp。present_us 还包括管理器互斥等待，不保证小于 completion_us。

## 分层版验证

2026-12-29，目标设备 `2912b4a6`，最终命名/分层版 `/data/local/tmp/drm_layers_test`：

- 正式及独立 NDK 构建通过；正式 LS_KTool 为 48746520 字节，未覆盖设备正式程序。代码诊断及请求/fence/模型/四方向测试通过，第三方和内核 hook 未改。
- 共享离屏基准两次约 3144 / 3180 FPS，GPU 约 0.295-0.297 ms；433440 个非透明像素，八组重复/变化像素检查通过，atomic_calls=0。不是实际上屏 FPS，也不是完整业务负载。
- 最终窗口 07:32:33-07:33:31：run PID27862，10 秒 341 帧、372 次 UI 循环；busy PID27970，333 次尝试/332 帧；rotate PID28119，30 秒 1017 帧，五阶段分别 210/192/192/191/194 帧。均 status=0、detach=0。
- 默认方向策略被前台固定横屏覆盖时，旋转测试正确返回 ENODATA；受控验证临时启用 fixed-to-user-rotation，最后恢复 default / lock 0。不能把未切换方向的连续运行当作旋转通过。
- 连续系统日志 `/data/local/tmp/drm_layers_validation.log` 共 9920 行，唯一匹配提交错误是测试注入 EBUSY；未匹配 HWC/SF 提交失败或 Invalid present fence。内核所查窗口无 swap_state/DRM BUG/IOMMU fault，仍有已有 KGSL kobject_put 警告。
- 最后 PID28604 ExitKernel，uptime3009.742082 移除 drm_ioctl、3009.744140 移除 taskstats_exit；SF/HWC 保持 PID1982/1715。没有运行危险纯提交探针，也没有做长时稳定性或实体屏像素观测。
- 实际上屏仍约 34 FPS，atomic 常见约 27 ms。共享图像解决了应用像素搬运，尚未解决 LS/HWC 竞争和厂商显示等待，不能宣称已达到 60/144 FPS 或完全消除了 panic 风险。

## 等待定位与修复

2026-12-29 08:03-08:10 后续采集使用独立 trace 实例 ls_drm_waits，仅运行正常 run，不使用 present-only。记录 raw syscall、LS 调度睡眠栈、SDE 阶段标记和 fence 事件。两轮每 CPU 的 overrun、commit overrun、dropped events 均为零，只统计完整配对。

采样前当前应用占用了全部 10 个物理 plane，其他 10 个是 multirect；初始化返回 ENOSPC，未发 atomic。用户批准临时切桌面，采集后按原任务 ID 恢复。不能删除占用检查或抢用虚拟 plane 绕过资源限制。

| 指标 | 修复前桌面样本 | 修复后桌面样本 |
| --- | --- | --- |
| LS 进程 / 提交线程 | 27561 / 27568 | 31982 / 31998 |
| 正常 10 秒完成帧 / UI 循环 | 410 / 487 | 595 / 1214 |
| 完整 LS atomic 均值 | 22.753 ms | 15.757 ms |
| 同窗口 HWC atomic 数 | 198 | 10 |
| LS+HWC 总提交速率 | 约 60.4 次/秒 | 约 60.4 次/秒 |
| LS 厂商 atomic_commit 阶段均值 | 15.405 ms | 15.129 ms |
| LS 连接锁睡眠累计 | 2789.5 ms / 175 次 | 140.3 ms / 9 次 |
| CRTC complete_commit 均值 | 16.323 ms | 16.320 ms |
| 其中 sde_kms_wait_for_commit_done | 14.892 ms | 14.980 ms |
| 最长 DrawFrame | 52.459 ms | 24.665 ms |

LS 提交线程直接睡眠栈为 schedule -> do_wait_intr -> msm_atomic_commit；另一类为 ww_mutex -> drm_modeset_lock -> drm_atomic_get_connector_state。结合厂商 pending_crtcs/pending_planes 的提交互斥和 CRTC worker 标记，主要等待是前序显示提交完成以及连接锁竞争，而非图像复制。两轮 LS/CRTC 线程未记录 dma_fence_wait_start/end；这不保证所有驱动自定义等待均有该 tracepoint，但已观测的约 15 ms 阶段明确在显示完成路径。

采样中的连续 vblank timestamp 间隔约 16.57 ms，CRTC 总吞吐约 60 次/秒；此前系统报告 144 Hz 的活动模式不能直接当作本次实际提交节奏，更不能据此推导硬件上限。也不能用这两个样本断言刷新模式完全固定。

生产修复只改 [drm_atomic_state_manager.h](../../../android/jni/android_drm/drm_atomic_state_manager.h) 的 Complete(0)：取不到用户态互斥锁时直接返回 EINPROGRESS，不再等待提交线程持锁执行 ioctl；非零 timeout 的正常排空行为不变。atomic-contention 实测 query_us=0（微秒粒度）、timed_out=0、forwarded=0。主线程 futex 睡眠中位数从15.43 ms变为7.93 ms，符合原有8 ms有界等待；仅凭内核futex栈不能把累计睡眠全部归为mutex，受控并发回归才直接验证了此修复。

595 帧不能全部记为代码收益：两轮 HWC 提交次数不同，LS 获得的显示时隙也不同。该结果证明静态桌面低 HWC 负载时可接近60FPS，未证明游戏中稳定60/144FPS。LS/HWC 仍是独立提交者，共享 CRTC 串行完成；继续提高 GPU 吞吐或扩大队列不解决这个竞争。

原始记录保存在主机临时目录 drm_waits.trace/stats/run 与 drm_waits_after.trace/stats/run；临时采集脚本 drm_profile_waits.sh、分析器 analyze_drm_waits.py。trace 行首可能显示 `<...>`，线程身份须结合 sched_switch 的 comm 字段；采集结束删除专用实例，不触碰系统其他实例。

修复后 status=0、detach=0，最后 PID32045 ExitKernel，uptime5199.628153/5199.633157 摘除 drm_ioctl/taskstats_exit，SF/HWC1982/1715未重启、原前台任务已恢复。所查内核尾部无同类 DRM BUG，已有 KGSL kobject_put 警告仍存在；本轮不替代长时稳定性验证。

## 历史验证

以下记录对应旧同步/回读实现，保留作性能对照，不代表当前资源通路。

2026-12-29 单入口同步提交基线：

- 临时模块 `/data/local/tmp/lsdriver_drm_forward.ko` 仅加载一次；临时程序 `/data/local/tmp/drm_forward_test`。日志确认显示路径只安装和移除 drm_ioctl。
- 原用户态请求先被原生校验以 E2BIG 拒绝：目标 1264x2780 超出 CRTC 合成区域 1080x2376。修正尺寸后，固定 zpos=0 又触发 `> 2 planes @ stage 0` / EINVAL。两项均在用户态请求生成处修正，没有恢复内核适配。
- 正常运行 PID 12103：横屏 2376x1080、orientation=1，10 秒呈现 229 帧，738 次循环、230 次绘制，最长 drawFrame 57.063 ms，status=0、detach=0。
- EBUSY 注入 PID 13394：第 2 次请求失败后恢复，219 次尝试、218 帧、736 次循环、221 次绘制，status=0、detach=0。用户日志恰有对应的一条注入错误。
- 03:36:48-03:36:59 与 03:37:38-03:37:49 两窗口未采集到 HWC 提交/flush 错误或 SF Invalid present fence。SF/HWC 保持 PID 2014/1744；成功提交不等于实体像素正确或全场景无竞争。
- 吞吐仍约 22-23 FPS，不据单次样本宣称性能提升。旋转、厂商旧 scaler/ROI、plane 被系统接管以及主程序完整业务负载未在本轮覆盖。
- 最后 PID 14744 执行 ExitKernel，日志确认 drm_ioctl 和 taskstats_exit 均移除。正式 LS_KTool 与 Linux 6.1 模块、本地 byte_stream 产物已生成，设备正式程序未覆盖。

2026-12-29 异步流水线实测：

- 内核代码未修改，复用单 hook 模块；本轮确认旧控制会话停止后只加载一次。临时异步测试为 `/data/local/tmp/drm_async_test`，同步基线仍为 `/data/local/tmp/drm_forward_test`。
- 同场景顺序对照：同步 PID 31890，10 秒 229 帧；异步 PID 32027，10 秒真实 fence 完成 327 帧、716 次循环、328 次绘制，status=0、detach=0。约 22.9 -> 32.7 FPS，单次对照提升约 43%，不作为所有业务负载的保证。
- 异步 ioctl 样本仍多为 20-27 ms，completion_us 常见 32-57 ms；完成观测与后续帧准备可以重叠。未达到 60/120/144 FPS，后续仍需分解厂商提交等待与回读/CPU 复制成本。
- 最终错误注入 PID 2901，第 2 次提交 EBUSY 后恢复，319 次尝试、318 帧、321 次绘制，status=0、detach=0。测试同时确认失败请求不覆盖最后完成帧的计时。
- 旋转首次因旧 zpos 快照触发 `> 2 planes @ stage 2` / EINVAL；改为 plane 支持的最高层级后，PID 7354 在 30 秒内完成 990 帧。五阶段 0/1/2/3/0 均有完成帧，status=0、detach=0，原 lock 0/default 设置已恢复。
- 同步/异步对照与成功旋转时间窗未采集到 HWC/SF 提交错误。最终错误注入窗口的 logcat 已部分轮转，不能用剩余 14 行无错误证明该窗口系统日志完整。实体像素、全部 plane 竞争和主程序完整业务负载仍未覆盖。
- fence、状态模型、四方向变换及独立/正式 NDK 构建通过。正式 LS_KTool 为 48737856 字节，未部署覆盖设备正式程序；内核未改，本轮未重复运行 QEMU 或重编内核。
- 最后 PID 9420 ExitKernel，日志确认 drm_ioctl、taskstats_exit 均移除；SF/HWC 仍为 PID 2014/1744。第三方源码未修改。

2026-12-29 不上屏基准（1080x2376、Adreno 750、4 buffers）：

| 阶段 | 三轮测量范围 | 最后一轮 |
| --- | --- | --- |
| 纯 Vulkan 绘制 | 6773-7666 FPS | 7501 FPS |
| 绘制 + GPU 回读 | 164-167 FPS | 165.85 FPS |
| 绘制 + 回读 + CPU 复制 | 142-148 FPS | 142.49 FPS |

最后一轮 05:19:19-05:19:53，三组均 status=0、atomic_calls=0，Driver 未连接；无模块加载或显示提交。实际画面约 100 个顶点、204 个索引，回读确认 433440 个非透明像素。纯绘制组不读回像素，GPU 完成由真实 fence 和时间戳确认；高离屏吞吐不代表实际可显示同等帧率。

纯绘制 GPU 时间约 0.068 ms；加入回读后约 1.49 ms。CPU 命令录制从约 0.024 ms 上升至 5.97-6.29 ms，其中 vkCmdCopyImageToBuffer 调用墙钟约 4.80-4.97 ms，host barrier 约 0.4 us；CPU scanout 复制（含同步）约 0.67 ms。这里的 CPU 计时包含驱动调用和线程调度，不是纯 CPU 指令执行时间。

该基准使用与上屏测试相同的轻量画面和资源配置，但单独驱动 GPU 队列，不包含生产流程的 TouchInput、Driver 连接及显示 worker 调度。因此它可用于隔离渲染/回读/复制成本，不是主程序完整业务 UI 性能，也不是仅删除一个 ioctl 的严格 A/B。此旧逐帧录制路径现已移除。

2026-12-29 固定传输命令优化（同尺寸、画面、设备）：

| 指标 | 动态录制 | 预录制传输 |
| --- | --- | --- |
| 绘制 + GPU 回读 | 178.45 FPS | 1178.41 FPS |
| 绘制 + 回读 + CPU 复制 | 170.75 FPS | 665.69 FPS |
| 回读两组 CPU 每帧录制均值 | 5.12-5.54 ms | 0.063-0.105 ms |

以上为最终同一二进制 `/data/local/tmp/drm_cached_test` 的顺序对照；另外两轮预录制分别约 1180-1183 FPS 和 664-667 FPS。各组真实 GPU fence 完成后计数，atomic_calls=0，回读确认 433440 个非透明像素；四个 buffer 共八次动态/预录制像素逐字节对比一致。预录制的 transfer_record_us=0 表示帧循环中没有调用该录制函数，不表示 GPU 未执行复制。GPU 绘制加回读时间约 0.79-1.06 ms，CPU scanout 复制均值约 1.37 ms，仍不是零拷贝。

行距由 4320 对齐到 4352 的先行实验没有稳定消除录制开销，因此未保留。当前证据支持复用固定传输命令，尚未确定厂商 vkCmdCopyImageToBuffer 内部耗时的具体实现原因；不能据此说所有设备或所有调用必需耗时数毫秒。

- 实际上屏 06:29:37-06:30:01：原异步版 PID 24393，10 秒 328 帧；预录制版 PID 24677，10 秒 332 帧，均 status=0、detach=0。32.8 -> 33.2 FPS 不构成明显帧率改善；录制样本从约 5-16 ms 降至 0.2-1 ms，主要等待仍在约 20-26 ms 的 atomic 调用。
- EBUSY 注入 PID 25397：第 2 次请求失败后恢复，323 次尝试、322 帧，status=0、detach=0。旋转 PID 25896：30 秒 1007 帧，0/1/2/3/0 五阶段均有完成帧，正常撤层并恢复 lock 0/default。
- 对照、错误注入和旋转全程持续保存 HWC/SF 日志，未发现提交失败或 Invalid present fence。实体屏像素、所有 plane 竞争及完整业务 UI 仍不由这些测试保证。
- 独立及正式 NDK 构建、fence/模型/四方向变换检查通过。正式 LS_KTool 为 48737984 字节，未覆盖设备正式程序。IDE 仍缺 NDK include 配置；本轮内核和第三方源码未改，未重复 Kbuild/QEMU。
- 本轮确认旧会话停止后只加载一次既有单 hook 模块。最后 PID 26984 ExitKernel，uptime 63909.384029 移除 drm_ioctl，63909.388266 移除 taskstats_exit；SF/HWC 保持 PID 2014/1744。

## 参考

- [AOSP DrmFbImporter](https://android.googlesource.com/platform/external/drm_hwcomposer/+/refs/heads/main/drm/DrmFbImporter.cpp)：PRIME 导入、布局、缓存和 FB/GEM 引用释放。
- [AOSP DrmAtomicStateManager](https://android.googlesource.com/platform/external/drm_hwcomposer/+/refs/heads/main/drm/DrmAtomicStateManager.h)：active/staged framebuffer 与 fence 所有权；本实现采用有界队列适配双提交者，不照搬其单 staged 调度或错误自动撤层。
- [AOSP DrmDisplayPipeline](https://android.googlesource.com/platform/external/drm_hwcomposer/+/refs/heads/main/drm/DrmDisplayPipeline.h)、[DrmPlane](https://android.googlesource.com/platform/external/drm_hwcomposer/+/refs/heads/main/drm/DrmPlane.cpp)：资源职责、plane 属性与 acquire fence。
- [Android 14 drm_atomic.c](https://android.googlesource.com/kernel/common/+/refs/heads/android14-6.1/drivers/gpu/drm/drm_atomic.c)：同步提交先完整校验，再进入驱动 atomic_commit。
- [drm_atomic_uapi.c](https://android.googlesource.com/kernel/common/+/refs/heads/android14-6.1/drivers/gpu/drm/drm_atomic_uapi.c)：原生 modeset 锁、state 和 EDEADLK 重建语义。
- [同 SoC msm_atomic.c](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8650/blob/oneplus/sm8650_v_15.0.0_oneplus12/vendor/qcom/opensource/display-drivers/msm/msm_atomic.c)：同步提交等待 commit 工作完成；NONBLOCK 也可能先等待 pending CRTC/plane。该参考不是目标设备的精确 build。
- [DrmKmsPlan.cpp](https://android.googlesource.com/platform/external/drm_hwcomposer/+/refs/heads/main/compositor/DrmKmsPlan.cpp)：HWC 会持续重新分配 plane，初始化时查询空闲不构成预留。
- [SurfaceFlinger Output.cpp](https://android.googlesource.com/platform/frameworks/native/+/refs/heads/android14-release/services/surfaceflinger/CompositionEngine/src/Output.cpp)：标准路径在 HWC 规划前组织 layer 与 buffer，和当前独立 plane 提交有不同的资源边界。
- [Android 16 Output.cpp](https://android.googlesource.com/platform/frameworks/native/+/refs/heads/android16-release/services/surfaceflinger/CompositionEngine/src/Output.cpp)：共享 buffer、GPU ready fence、呈现及 release fence 的生命周期。
- [Android 16 FrameTargeter.cpp](https://android.googlesource.com/platform/frameworks/native/+/refs/heads/android16-release/services/surfaceflinger/Scheduler/src/FrameTargeter.cpp)：按目标呈现时间与历史 fence 管理调度和背压；本版尚未实现该调度层。