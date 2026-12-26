# 25091RP04C 触摸采样与驱动适配依据

本报告记录设备 `99999999`（机型 `25091RP04C`）的真实触摸采样、此前的内核触摸失败日志，以及供维护者验证的适配步骤。所有时间均为 **2026-12-26，UTC+08:00**。

**结论：本次手指事件来自 `event11 / NVTCapacitiveTouchScreen`。它有完整的 Type B 多指能力，采样观察到 8 个同时活跃的触点。此前 `lsdriver` 反复报告“未找到触摸屏设备”。本 PR 提交的是证据与适配方案，尚未修改、装载或验证修复后的驱动。**

## 文件与采样范围

| 文件 | 内容 |
| --- | --- |
| [logs/getevent-event11.log](logs/getevent-event11.log) | 06:36:51–06:44:03，主触屏的设备详情和全部原始事件，4,440,545 字节 |
| [logs/getevent-event9.log](logs/getevent-event9.log) | 06:39:05–06:44:03，`Xiaomi Touch` 对照节点的设备详情；该时段没有事件，74,924 字节 |
| [logs/kernel-dmesg-060039.log](logs/kernel-dmesg-060039.log) | 约 06:00 导出的完整 `dmesg -r` 缓冲区，13,005 行，2,162,485 字节 |
| [logs/touch-failure-context-original.log](logs/touch-failure-context-original.log) | 上述缓冲区内 5 次触摸失败前后各 200 行，保留区间内所有日志，共 2,005 条原始记录，附区间标记 |
| [logs/touch-failure-context-readable.txt](logs/touch-failure-context-readable.txt) | 同一上下文的可读副本，仅将合法 UTF-8 字节转义还原为文字 |
| [sample-summary.json](sample-summary.json) | 事件数量、槽位、坐标观测范围、停止状态及样本 SHA-256 |
| [manifest.json](manifest.json) | 原始文件大小、校验值、采集方式、源码基线与验证边界 |
| [collector.sh](collector.sh) | 本次使用的只读采集脚本，含设备详情采集和独立 `info` 命令 |
| [summarize.py](summarize.py) | 从日志重新生成统计结果，运行 `python summarize.py` |

采集通过系统 `getevent -lt` 直接写文件，没有采样过滤或事件注入。主采集器带悬浮退出控件；对照采集使用独立状态目录。两路在用户确认完成后停止，停止标记均为 `forced=0`。文件传回电脑后与设备端 SHA-256 核对一致。

此前内核缓冲区与此次事件采样属于不同时间窗口。前者的单调时间约为 2767–2908 秒，后者事件时间约为 783–926 秒，**不得跨文件将这些单调时间当作同一条启动时间线**。内核快照只包含当时仍保留在环形缓冲区中的记录，不包含已覆盖的历史。

## 设备详情

内核：`6.6.77-android15-8-g561b227c0e7d-abogki425270610-4k`。

| 项目 | 主触屏 event11 | 对照 event9 |
| --- | --- | --- |
| 名称 | NVTCapacitiveTouchScreen | Xiaomi Touch |
| 总线 ID | `0x001c`（SPI） | `0x0006`（Virtual） |
| 输入属性 | `INPUT_PROP_DIRECT` | `INPUT_PROP_POINTER` |
| X 轴声明范围 | 0–213599 | 0–3199 |
| Y 轴声明范围 | 0–319999 | 0–2135 |
| SLOT 声明范围 | 0–9（10 槽位） | 0–7（8 槽位） |
| TRACKING_ID 声明范围 | 0–65535 | 0–65535 |
| sysfs 路径 | `/sys/devices/virtual/input/input11` | `/sys/devices/0006:15D9:00A1.0003/input/input9` |
| 采集器找到父链 driver 关联 | 否 | 是 |
| 本次原始事件 | 59,809 | 0 |

输入轴范围与显示屏像素尺寸不能混用。节点编号仅描述本次启动的枚举结果；适配不能固定依赖 `event11` 编号。sysfs 路径中含 `virtual` 也不能单独证明节点由 uinput 创建，需结合总线、能力与运行时设备关系核对。

日志头包含完整输入设备清单、`/proc/bus/input/devices`、模块列表，以及每个候选的 `getevent -ilp`、权限、SELinux 标签、sysfs 属性、能力位图和父设备关联。缺失字段有明确标记。

## 动态采样结果与限制

- 主触屏记录了 **59,809 条事件、7,939 个 SYN_REPORT**，事件跨度约 **143.327 秒**。
- 观察到槽位 **0–7**，最大同时活跃触点为 **8**。这不能替代 10 指实测，也不能证明所有声明槽位都已覆盖。
- TRACKING_ID 新建记录 **865** 次、结束记录 **862** 次；未发现同一槽位在缺少结束记录时被新 ID 替换。
- 未观察到 `SYN_DROPPED`，全部非注释事件行均被统计脚本识别。
- **窗口结束时，槽位 0、1、2 仍处于根据已记录事件推导的活跃状态。** 用户确认完成后采集正常停止，但最后 3 个触点的抬起没有进入该日志，不能据此宣称抬起流程验证通过，也不能单凭它认定硬件卡指。
- 观测到的 X 范围为 **1500–174430**，Y 范围为 **7710–319830**；屏幕边界与所有旋转方向尚未覆盖。
- `event9` 同期没有事件，仅能说明该采样窗口中未观察到它的事件；不能据此证明节点永远无效。

## 内核失败与源码对应

此前缓冲区内有 5 次相同错误，间隔约 30 秒：

```text
lsdriver: vtouch: 未找到触摸屏设备
```

原文件行号为 **547、3258、6045、8850、11667**，对应上下文均完整保留。用户态诊断曾报告 `kernel_touch_device_unavailable`、`status=-19`、`kernel_size=0x0`，并识别到主触屏候选。

本次源码检查基于 `main` 提交 **`3fed1a63265d223d3803957756339342181f4c5c`**。相关实现见 [lsdriver/virtual_input.h](../../../lsdriver/virtual_input.h)：

- `v_touch_init()` 调用 `class_for_each_device(..., match_touchscreen)`；没有找到候选时打印上述错误并返回 `-ENODEV`。
- `match_touchscreen()` 在检查 Type B 能力前，首先用 `!dev->parent` 排除节点，同时检查 `mt`、槽位数量和 `absinfo`。
- 主触屏能力与 DIRECT 属性均可从样本确认；它的 sysfs 路径位于 `/sys/devices/virtual/input/`，未找到父链 driver 关联。因此，**无父设备即排除的条件是优先核对的兼容性疑点**。

采样没有直接读取内核 `dev->parent` 或 `mt->num_slots`，也没有证明设备运行的驱动二进制与上述提交完全一致。因此，这仍是需要运行时诊断验证的原因假设，不能直接当成已确认根因。

## 建议的适配步骤

1. **先对齐驱动版本。** 记录实际驱动构建提交、二进制校验值、内核版本和用户态接口版本；使用匹配的源码与构建环境。先确认当前实际实现是否包含上述父设备筛选条件。
2. **补充候选排除原因。** 在 `match_touchscreen()` 每个退出分支记录具体原因，并记录设备名、总线、父设备是否存在、Type B 能力、DIRECT/POINTER、`mt` 是否存在、真实分配的槽位数及轴范围。避免在未验证指针有效前读取成员；日志按枚举/初始化轮次输出，不在每个触摸帧刷屏。
3. **验证并修正设备发现规则。** 若运行时确认有效的 NVT 触屏仅因 `dev->parent == NULL` 被排除，应调整这一条件，依据明确的设备来源、完整触摸能力和属性选择。保留 POINTER、SEMI_MT、仅笔节点与工具自身虚拟节点的排除；不要把“无父设备”当成通用的 uinput 判据，也不要改成固定选择 event11 或只匹配名称。
4. **核对坐标与槽位。** 使用实际轴范围并明确旋转、缩放与边界约定；计算使用足够宽的中间类型。当前 `v_touch_event()` 对 `x >= max_x`、`y >= max_y` 的输入会拒绝，调用方须与此约定一致。SLOT 声明值不能替代内核实际分配容量验证。
5. **单独审查触摸状态修改。** 当前实现固定总槽池为 10，并在 `hijack_init_slots()` 中改变 `mt->num_slots` 和 flags。样本实际出现 8 个物理触点，不能未经验证就假设收缩后的物理槽数仍满足使用需求。适配需保存并恢复修改前的真实状态，确认物理槽、工具使用槽、TRACKING_ID、BTN_TOUCH 与 SYN_REPORT 的生命周期和并发访问都正确。
6. **按下列清单实机验证后再宣称完成。** 本 PR 不提供未经验证的内核二进制，也没有在设备上加载候选修复。

## 完成适配的验证标准

- 枚举日志明确选中正确触屏，初始化返回成功，返回轴范围与实际设备一致。
- 单指四角、边缘、横竖屏与旋转测试位置正确。
- 逐个增加至设备支持的触点数，交叉移动、逐个抬起、全部抬起；采样窗口内必须看到完整结束记录。
- 手动触摸与工具使用同时进行时，槽位不串扰、TRACKING_ID 不冲突，不出现卡指或 SYN_DROPPED。
- 工具停止、异常退出与驱动卸载后，槽位能力、flags 和手动触摸恢复到测试前状态。
- 验证只读采集器保持原始事件完整，并将修复前后的日志、驱动版本与测试结果一起留档。

## 参考

- [Linux 内核多点触摸协议](https://docs.kernel.org/input/multi-touch-protocol.html)：Type B 槽位、TRACKING_ID 结束值和同步帧。
- [Linux 输入事件代码与属性](https://docs.kernel.org/input/event-codes.html)：DIRECT、POINTER 与绝对轴语义。
