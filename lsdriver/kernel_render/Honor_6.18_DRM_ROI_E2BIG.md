# Honor 6.18 设备 DRM 测试 `-E2BIG(-7)`（SDE 局部刷新 ROI 校验）问题说明

- 日期：2027-01-01
- 仓库：`E:\1.CodeRepository\Android\Kernel`
- 相关模块：用户态 `LS_KTool`（`android/jni`）、内核 `lsdriver`（`lsdriver/kernel_render/drm_atomic_overlay.h`）
- 结论状态：**已定位根因，尚未修复**

---

## 1. 现象概要

在 Honor 设备（BRM-AN00 / SM8975 / 6.18.21-android17）上运行 `LS_KTool --drm-test ...`：

- 驱动加载成功（`6.18-Android17.ko`）；
- 测试提交失败，日志出现 `DRM_ATOMIC_FAILURE ... status=-7`（`-7 = -E2BIG`）；
- 短测 `--drm-test run 1 1` 可直接复现：
  - 用户态 `stage=ioctl status=-7`，逐个 plane 重试全部失败；
  - 最终 `DRM_INIT_FAILURE stage=drm_configure/backend_open status=-28`（ENOSPC），套件 `status=-28`；
- 之前的 `completion_fence status=-7` 也是同一原因，只是错误通过代理 fence 返回。

真机（realme RMX3888 / 6.1）上同一套代码运行正常，Honor 上才出现。

---

## 2. 设备与环境（Honor）

| 项目 | 值 |
| --- | --- |
| 型号 | Honor BRM-AN00 |
| SoC / 平台 | Qualcomm SM8975（`ro.board.platform=art`） |
| 系统 / 内核 | Android 17 / `6.18.21-android17-5-g928d1bb4f1d7-abogki542339678-4k` |
| 面板模式 | `1440x3104@120`，clock 596880 kHz，vtotal 3316 |
| 显示驱动 | 厂商 `msm_drm`（`/vendor_dlkm/lib/modules/msm_drm.ko`，SDE/DPU） |
| CRTC / connector | crtc207 / conn73（随当前配置可能变化） |
| 特征 | CRTC 无 `core_clk` 属性（debugfs state 中搜不到 `core_clk`） |

---

## 3. 复现步骤

```sh
adb -s adb-AHNM6R6A12002077-gv3i2N._adb-tls-connect._tcp shell su
cd /data/adb/akernel
./LS_KTool_2027_01_01_10_39 --drm-test run 1 1
sleep 4
cat log.txt
dmesg | grep -i -E "sde error|roi|E2BIG" | tail -30
```

### 3.1 用户态日志（节选）

```text
DRM_ATOMIC_FAILURE stage=ioctl domain=errno status=-7 flags=0x100 fb=383 connector=73 plane=146 crtc=207 mode_width=1440 mode_height=3104
DRM_ATOMIC_FAILURE stage=ioctl domain=errno status=-7 flags=0x100 fb=383 connector=73 plane=150 crtc=207 mode_width=1440 mode_height=3104
DRM_ATOMIC_FAILURE stage=ioctl domain=errno status=-7 flags=0x100 fb=383 connector=73 plane=154 crtc=207 mode_width=1440 mode_height=3104
DRM_INIT_FAILURE stage=backend_open status=-28
DRM_TEST_INIT round=0 status=-28
DRM_TEST_RESULT round=0 frames=0 seconds=0.000418 fps=0.000 drawn=0 loops=0 max_draw_us=0 status=-28 detach=0
DRM_SUITE_RESULT cases=1 failed=1 restore=0 status=-28
[DRM] 测试结束: status=-28
```

LS plane 提交的关键属性（每次尝试一致）：

```text
SRC_W=70778880 (1080.0), SRC_H=152567808 (2328.0)
CRTC_W=1080, CRTC_H=2328, CRTC_X=0, CRTC_Y=0
zpos=10, alpha=65535, rotation=1, blend_op=2
```

### 3.2 内核 dmesg（决定性的错误）

```text
[drm:_sde_crtc_check_planes_within_crtc_roi:1929] [sde error]crtc207: plane103 crtc roi (0,0,1080,2328) outside crtc roi (0,286,1080,1024)
[drm:_sde_crtc_atomic_check:8068] [sde error]crtc207 failed roi check -7
[drm:_sde_crtc_check_planes_within_crtc_roi:1929] [sde error]crtc207: plane130 crtc roi (0,0,1080,2328) outside crtc roi (0,286,1080,1024)
[drm:_sde_crtc_atomic_check:8068] [sde error]crtc207 failed roi check -7
... plane134/138/142/146/150/154 同样错误 ...
```

即：Honor 厂商 SDE 的 ROI 检查发现 LS plane 的 CRTC 覆盖区域 `(0,0,1080,2328)` 超出了当前 CRTC 允许的 ROI `(0,286,1080,1024)`，直接返回 `-E2BIG(-7)`。

---

## 4. 代码链路与错误传播

### 4.1 用户态

- `android/jni/android_drm/drm_atomic_state_manager.h`
  - `CommitFrame()`：调 `DRM_IOCTL_MODE_ATOMIC`（TEST_ONLY 用于 ValidatePlane；正常帧带 `DRM_MODE_ATOMIC_NONBLOCK` + `OUT_FENCE_PTR`）。
    ioctl 直接失败时打印 `DRM_ATOMIC_FAILURE stage=ioctl ... status=%d`。
  - `Complete()`（约 138–155 行）：轮询代理完成 fence，读取 `sync_file_info.status`，为负时打印
    `DRM_ATOMIC_FAILURE stage=completion_fence domain=errno status=%d ...`。
- `android/jni/android_draw/vulkan_drm_backend.h`
  - `ValidatePlane()`（约 101–119 行）：用 `atomic_.Test(fb)` 做 TEST_ONLY；遇到 `-EINVAL/-ENOSPC/-E2BIG/-ERANGE` 时把当前 plane 加入 `excluded`，重新 `display_.Configure()` 换 plane 再试。
  - `Open()`（约 165–185 行）：`display_.Configure()` 失败打印 `DRM_INIT_FAILURE stage=drm_configure`；后续失败打印 `stage=backend_open`。
- `android/jni/android_drm/drm_display_pipeline.h`
  - `SelectPlane()`（约 74–108 行）：遍历 `type=0/1`、`ARGB8888`、`crtc_id==0 && fb_id==0`、`possible_crtcs` 匹配的 plane；所有候选都被 `excluded` 或配置失败后返回 `-ENOSPC(-28)`。

### 4.2 内核驱动 `lsdriver/kernel_render/drm_atomic_overlay.h`

- `overlay_stage()`（约 235–372 行）：LS（本 mm）的 atomic 请求暂存为 `overlay_frame`，分配代理完成 fence `frame->done` 并通过 `OUT_FENCE_PTR` 返回 fd，不真正提交硬件。
  - 此处若 `overlay_request_read()`/校验失败返回 `-E2BIG` 等，ioctl 直接失败（用户态会打印 `stage=ioctl`），**不会**出现 `completion_fence` 错误。
- `overlay_merge()`（约 417–574 行）：系统（承载方，如 HWC）发起 atomic 时，把 LS 暂存帧合并进承载方请求：
  - `merged->arg = *arg;`（约 486 行）——**原样继承承载方 `drm_mode_atomic`，包括 `user_data`**；
  - 复制承载方全部属性、追加 LS plane 属性、补 `core_clk`（该设备无此属性，`overlay_clock()` 为空操作）；
  - `overlay_commit()` → 原生 `drm_mode_atomic_ioctl()`（约 522 行）；
  - 原生提交失败时：
    ```c
    overlay_pop_pending(index);
    overlay_frame_put(frame, status);   // 把失败 status 写入代理 fence
    ```
  - `overlay_frame_put()`（132–148 行）：
    ```c
    if (status) dma_fence_set_error(frame->done, status);
    dma_fence_signal(frame->done);
    ```
    于是 LS 用户态在代理完成 fence 上收到 `-7` → `completion_fence status=-7`。
- `overlay_reap()`（158–177 行）：若合并提交成功、但原生 `submitted` fence 后来以错误码结束，也会把该错误传给代理 fence。

### 4.3 本次短测的完整失败链

1. 用户态为 LS 帧选 plane（103）→ 合并提交/或 TEST_ONLY 时 Honor SDE 的 ROI 检查返回 `-7`；
2. `ValidatePlane` 把该 plane 加入 `excluded`，依次尝试 130/134/138/142/146/150/154，全部 ROI 检查失败；
3. 候选耗尽 → `SelectPlane` 返回 `-ENOSPC(-28)` → `drm_configure`/`backend_open` 失败；
4. 套件 `status=-28` 退出。

---

## 5. 根因分析

### 5.1 直接原因

Honor 6.18 厂商 `msm_drm`（SDE）包含**局部刷新/部分更新 ROI** 机制（模块中存在 `_sde_crtc_check_planes_within_crtc_roi`、`_sde_crtc_set_roi_v1`、`sde_drm_roi_v1`、`_sde_crtc_check_rois`、`partial_update_num_roi` 等符号与日志）：

- 承载方（系统 HWC/SurfaceFlinger 侧）的这次提交带有部分更新 ROI，当前 CRTC ROI 只有 `(0,286,1080,1024)`；
- 该检查要求 CRTC 上所有 plane 的 CRTC 区域都必须落在 CRTC ROI 内；
- 合并请求加入了 LS 的整块 plane `(0,0,1080,2328)`（1080x2328），明显超出 `(0,286,1080,1024)`；
- SDE atomic check 失败，返回 `-7(-E2BIG)`（日志 `crtc207 failed roi check -7`）。

### 5.2 ROI 是怎么带进合并请求的

Qualcomm SDE 的 ROI（`sde_drm_roi_v1`）由提交方通过 `drm_mode_atomic.user_data` 传入（厂商私有扩展，非标准 DRM 属性）。

- `overlay_merge()` 里 `merged->arg = *arg;` 直接沿用了承载方（HWC）请求的 `user_data`；
- 合并请求在承载方进程上下文里以承载方的 `drm_file` 调用原生 `drm_mode_atomic_ioctl()`，所以该 `user_data`（指向承载方用户态 ROI 结构）依然有效并被厂商 SDE 解析；
- 结果：**LS 的整屏 plane 被迫满足系统这次局部刷新帧的 ROI 约束**，只要系统走局部刷新（ROI 小于 LS plane 覆盖区域）就必然 `-E2BIG`。

### 5.3 为什么（realme 6.1）没问题

- realme 的 6.1 厂商驱动没有这条 ROI 约束（或该场景没有启用/不校验 LS plane）；
- 两机共性对比：
  - realme：1264x2780@144，LS plane 1080x2376，运行正常；
  - Honor：1440x3104@120，LS plane 1080x2328，ROI 校验失败。
- 与带宽/时钟无关：Honor 上没有 `core_clk` 属性，`overlay_clock()` 不生效；且失败信息明确是 ROI 越界，不是 `exceeds bandwidth` / `max core clk`。

