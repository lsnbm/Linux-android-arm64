# 2026-12-29 DRM atomic 连续死机分析

## 结论

两次死机都对应本轮新增的 `present-only` 测试。LS 发起非阻塞 atomic 时，先出现 `drm_atomic_helper_swap_state+0x298/0x394` 报警；随后 `crtc_commit:205` 在线程内发送显示完成事件，释放事件对象时触发 SLUB 重复释放或空闲链表损坏保护，最终 kernel panic。

直接崩溃位置和报警条件已确认：目标固件 `+0x298` 对应 `WARN_ON(crtc->state != old_crtc_state)`，这笔提交保存的旧 CRTC 状态已经过期。进一步反汇编目标机的厂商模块，确认 `msm_atomic_commit` 在 `-EDEADLK` 后执行 `drm_modeset_backoff`，随后只重新获取连接锁，继续使用原 atomic state 进入状态交换。这是能解释过期状态报警的具体锁重试缺陷；尚未取得故障当次该分支的动态记录，因此仍需修复验证，不能声称事件对象的全部破坏过程已经还原。单入口原生转发不等于保证厂商栈支持第二个独立并发提交者。

最初诊断阶段暂停实测并移除危险探针。后续已实施用户态 connector 优先的锁顺序修复，并验证正常呈现、错误注入和旋转；内核单 hook 和厂商模块未修改。此前预录制优化不是 panic 栈中的直接崩溃位置，短时成功也不等于已证明所有并发场景安全。当前共享图像、分层与回归结果见下方修复记录。

## 证据来源

按 [Oplus 日志指南](oplus_crash_log_guide.md) 定位。设备 `2912b4a6` / RMX3888，内核 `6.1.25-android14-11-o-gb65c8cff8958`。

设备目录 `/mnt/vendor/oplusreserve/media/log/minidump/`：

- `SYSTEM_LAST_KMSG@361837de2f588a92ebe84c587f0336ea@RMX3888_11.A.13_0130_202311261502@2026_12_29_06_39_23.dat.gz`
- `SYSTEM_LAST_KMSG@16ff698f1054feef6ac65ad94255905c@RMX3888_11.A.13_0130_202311261502@2026_12_29_06_43_42.dat.gz`

包内 `olc_get_log.txt` 分别记录 06:39:22、06:43:42 采集 minidump；`device.info` 序列号均为 `0x2912b4a6`。这些是采集时间，不能直接当作精确故障时刻。此次 `critical.log` 尾部仍是旧记录，未用其推断新故障；当前启动的 pstore 为空。

两包 gzip/tar 均尾部截断，但可恢复有效前缀约 106.8 MB / 69.3 MB。内部 `Raw_Dmp!` 有 170 段，`md_KLOGBUF.BIN`、`md_LOG_DESC.BIN`、`md_LOG_INFO.BIN` 均完整。按描述符状态、data block owner ID、长度边界校验并按 seq 排序，分别恢复 17065 / 17211 条有效记录。原包副本保存在主机 `%TEMP%/drm_panic_063923.dat.gz` 和 `%TEMP%/drm_panic_064342.dat.gz`。

## 两次相同故障链

| 项目 | 06:39 采集包 | 06:43 采集包 |
| --- | --- | --- |
| 发起进程 | PID 32621，`drm_present_test present-only` | PID 18458，`drm_profile_test present-only` |
| swap_state 报警 uptime | 64239.578908 | 297.528573 |
| SLUB BUG uptime | 64239.620359 | 297.611636 |
| panic uptime | 64239.625984 | 297.616796 |
| 致命线程 | PID 1167，`crtc_commit:205` | PID 1216，`crtc_commit:205` |

两次状态交换报警均指向目标固件 `source/drivers/gpu/drm/drm_atomic_helper.c:2971`：

```text
drm_atomic_helper_swap_state+0x298/0x394
msm_atomic_commit+0x4a0/0x97c [msm_drm]
drm_atomic_nonblocking_commit+0x74/0x90
drm_mode_atomic_ioctl+0xa68/0x19e0
drm_ioctl_kernel+0xc4/0x188
overlay_ioctl_hook+0x1a0/0x344 [lsdriver]
```

两次致命栈相同：

```text
kernel BUG at source/mm/slub.c:403!
__slab_free+0x1e8/0x254
__kmem_cache_free+0x420/0x4c0
kfree+0x68/0x138
drm_send_event_helper+0xd4/0x180
drm_send_event_timestamp_locked+0x10/0x1c
send_vblank_event+0x84/0x120
drm_crtc_send_vblank_event+0x64/0xa8
sde_crtc_complete_flip+0xac/0xd4 [msm_drm]
sde_kms_wait_for_commit_done+0xac/0x420 [msm_drm]
complete_commit+0x778/0x9d8 [msm_drm]
_msm_drm_commit_work_cb+0x24/0x144 [msm_drm]
kthread_worker_fn
Kernel panic - not syncing: Oops - BUG: Fatal exception
```

本地 Linux 6.1 对应 SLUB 检查为 `BUG_ON(object == fp)`，用于检测 double free 或 freelist corruption；`drm_send_event_helper` 的无 `file_priv` 事件分支执行 `kfree(e)`。当前使用 `OUT_FENCE_PTR`，这一事件释放路径与现场一致，但仍需匹配固件进一步确认对象的完整所有权历史。

本地 DRM helper 源码行号与目标固件不同，未用本地行号机械定位。后续通过下述目标固件机器码确认了具体条件。

## 目标固件核验

仅只读导出当前 boot_a 和 `/vendor_dlkm/lib/modules/msm_drm.ko`，没有加载模块或重跑显示。启动镜像版本与两次 panic 均为 `6.1.25-android14-11-o-gb65c8cff8958`；主机副本为 `%TEMP%/drm_active_boot.img` 和 `%TEMP%/drm-target-msm_drm.ko`。

从内核导出符号表解析得到 `drm_atomic_helper_swap_state` 位于 Image 偏移 `0x12fe28`。确切指令为：

```text
+0x0cc ldr x12, [x22, #0x5d8]       ; crtc->state
+0x0d0 ldp x8, x20, [x11, #0x10]   ; old_crtc_state, new_crtc_state
+0x0d4 cmp x12, x8
+0x0d8 b.ne <function+0x298>
+0x298 brk #0x800                   ; WARN
+0x29c b <function+0x0dc>           ; 报警后继续交换
```

厂商模块用 ELF 重定位表解析外部调用，`msm_atomic_commit` 位于 `.text+0x1f59ac`：

```text
+0x2d0 ldr x0, [x20, #0x48]        ; 原 state->acquire_ctx
+0x2d4 bl drm_modeset_backoff
+0x2d8 ldr x8, [x20, #8]           ; 仍使用原 state
+0x2dc add x0, x8, #0x1d8          ; connection_mutex
+0x2e0 ldr x1, [x20, #0x48]
+0x2e4 bl drm_modeset_lock
+0x2e8 cmn w0, #0x23               ; -EDEADLK = -35
+0x2ec b.eq <function+0x2d0>
...
+0x494 mov x0, x20                 ; 原 atomic state
+0x498 mov w1, wzr
+0x49c bl drm_atomic_helper_swap_state
```

`drm_modeset_backoff` 会释放本次 acquire context 已持有的 modeset 锁，再处理冲突锁。该分支没有向外层 atomic ioctl 返回 `-EDEADLK` 以清理、重建状态，也没有在这里重建已缓存的 CRTC 状态。在第二个提交者存在时，解锁期间当前状态可被其他提交替换；继续交换原 state 与现场报警吻合。两次 panic 中调用方返回地址都是 `msm_atomic_commit+0x4a0`，与此 `+0x49c` 调用精确对应。

故障版本的用户态请求先加入 plane，再加入 CRTC 的 OUT_FENCE_PTR，未先涉及 connector；因此不能假定进入厂商提交前已持有 connection_mutex。后续修复将 connector 属性放到最前面，见下节。尚未记录故障当次的 backoff 事件，也未证明这是唯一可触发过期状态的路径。

## 修复与验证

[drm_atomic_state_manager.h](../../android/jni/android_drm/drm_atomic_state_manager.h) 现在按 connector CRTC_ID、plane、CRTC OUT_FENCE_PTR 组装请求。原生 drm_atomic_get_connector_state 先取得 connection_mutex，再取 CRTC/plane 状态；解析/校验期间若遇 EDEADLK，外层 ioctl 先清理状态再 backoff 并重新解析。因此已知的厂商 commit 补拿连接锁时丢失旧状态保护的路径不再由 LS 这样触发。同步撤层也保持同一顺序。

这是用户态请求路径修复，不是改写目标 msm_drm.ko，也不保证其他 client 或其他路径没有厂商缺陷。单 hook 仍只转发一次，无吞错、失败重提、自动撤层或 fence 删除。

同轮按 AOSP 分层和命名重构：设备、属性/plane、display pipeline、framebuffer importer、atomic state manager 分离。Vulkan 导出线性图像经目标机实测 PRIME 导入，GPU sync_file 交 IN_FENCE_FD；删除了生产回读、dumb buffer 和 CPU memcpy。active/pending framebuffer 由 atomic 管理器保活，只有成功完成下一帧才释放前一帧，按序回收；导入资源持有共享 DRM fd。

2026-12-29 最终版 07:32:33-07:33:31：13 次 atomic 截获请求回归通过；真机 run 10 秒341帧、EBUSY注入333次尝试/332帧、旋转30秒1017帧且五方向阶段全部通过，均正常撤层。所查内核日志未出现 swap_state/SLUB/DRM BUG，连续系统日志仅有预期的注入 EBUSY；KGSL kobject_put 既有警告仍存在。退出后停止 hook，SF/HWC PID1982/1715 未重启。

未恢复 present-only，未完成长时并发压力验证或故障当次 backoff 动态因果链验证，不能将这些结果写成唯一根因已完全证明或风险已归零。实际显示仍约34FPS；消除应用像素搬运不等于消除厂商提交等待。

## 触发范围与处置

- 首次故障没有启用本轮新增的 ftrace；第二次故障启用了独立 trace 实例。两者相同的致命栈不支持把问题单独归因于 ftrace。
- 第二次故障前，PID 16786 的正常 `run` 测试在 uptime 208.596277 以 exit 0 退出，完成 409 帧，随后移除 drm_ioctl hook。PID 18458 在 uptime 297.090787 重新握手，日志明确记录 `code_image=/data/local/tmp/drm_profile_test`。
- 新探针预先生成四张图，绕过每帧渲染与 CPU 复制，连续进行独立 atomic 提交。这改变了提交间隔和排队方式，暴露了此前正常路径没有触发的故障；没有取得有效的纯提交 FPS 结果。
- 第二个包还包含较早的 KGSL `kobject_put` 未初始化警告，属于另一条已有线索；本次终止系统的是后续 DRM 事件释放 BUG。panic 后的 watchdog bite 是 panic 收尾动作，不能倒推为最初原因。
- `present-only` 源码和模式入口已删除；没有继续运行该探针。重启后的诊断阶段没有加载模块，后续仅在完成修复和不上屏回归后恢复受控正常渲染测试。
- 后续长时验证仍需观察 atomic state、page-flip/out-fence 事件和 KGSL 警告；不能以去掉 fence、跳过释放或吞掉 WARN 来换取表面稳定。