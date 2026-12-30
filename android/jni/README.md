# 跨项目通用基础代码

基础代码按职责直接放在 `Android/Kernel/android/jni/` 下的 `containers/`、`math/`、`process/`、`text/` 四个同级目录，供各项目共用。

## 目录层级

```text
Android/Kernel/android/jni/
|-- README.md
|-- containers/
|   |-- atomic_value_map.h
|   |-- buffer_pool.h
|   |-- byte_pattern.h
|   |-- intervals.h
|   `-- value_window.h
|-- math/
|   |-- decimal_range.h
|   |-- geometry2d.h
|   |-- signed_offset.h
|   |-- vector.h
|   |-- transform.h
|   `-- projection.h
|-- process/
|   `-- arm64_remote_call.h
`-- text/
	|-- number.h
    `-- utf.h
```

## 存放规则

| 目录 | 存放内容 | 当前实现 |
| --- | --- | --- |
| `containers/` | 通用数据结构、容器及其算法，以及内部同步与内存回收实现；不包含业务采集或驱动控制 | 原子值容器、固定缓冲池、字节掩码模式、区间合并查询、跨块值遍历窗口 |
| `math/` | 数学类型及算法；只接收计算参数，不读取游戏内存或依赖绘图库 | 向量、四元数、TRS、投影、二维仿射变换、浮点区间、符号幅值偏移 |
| `process/` | 不依赖具体项目的进程与线程操作机制；目标选择、地址和业务策略由调用方提供 | `arm64_remote_call.h`：ARM64 `call` 远程调用、线程选择及调用栈保护 |
| `text/` | 通用文本、数值解析与字符编码处理；不包含项目文案、名称数据库或业务解析规则 | `number.h`：无符号 64/128 位数值解析；`utf.h`：UTF-16 转 UTF-8，支持代理对，孤立代理项替换为 U+FFFD |

- 公共基础代码按职责放入 `jni/` 下对应的同级目录；目录说明集中在 `jni/README.md`，业务代码留在项目侧。
- 新增实现优先归入已有类别；确有新的通用职责时，再新增同级目录并更新本说明。紧密相关的类型与算法放在一起，不为每个小函数单独建目录或文件。
- 项目 SDK 的内存布局、偏移、业务数据读取、目标线程选择、业务断点位置及绘制逻辑留在项目侧。不依赖业务的通用进程调用机制可放入 `process/`。比如包含业务填充和偏移的 `MinimalViewInfo` 留在项目 SDK，通用投影只接收位置、旋转和水平 FOV。
- 公共代码不反向包含项目头文件；各项目直接引用公共实现，不保留重复副本或仅转发包含的包装头文件。

当前工具的业务基础代码位于 `include/business_base/`：配置、扫描类型、比较规则以及驱动和断点相关的内存辅助函数均保留在这里。`include/architecture/` 的反汇编封装保留在业务层。日志读取集中到 `logger/system_log.h`，保留现有 `lsdriver:` 与监控标签过滤行为。

`text/number.h` 提供 `MemUtils::ParseUInt64` 和 `MemUtils::ParseUInt128`，仅依赖标准库；业务内存辅助头文件直接包含它，现有调用接口和解析规则保持一致。

数学实现保留必要的尺寸、偏移和对齐断言。投影的矩阵排列、坐标轴、角度单位和裁剪约定见函数注释；AArch64 使用 NEON，其他平台使用标量融合乘加。

`Intervals::Merge` 原地整理 `std::vector<std::pair<T, T>>` 中的半开区间 `[begin, end)`，删除空区间和倒置区间，合并重叠或相邻区间。整理后的集合用 `Intervals::Contains` 二分查询。

`ValueWindow<T>::process` 接收块起始位置、字节缓冲区、长度、正对齐步长和回调，按绝对位置对齐并回调完整的值。连续块衔接，间断位置清除尾部，空块不推进；窗口只保留 `sizeof(T) - 1` 个尾部字节。`T` 可平凡复制且可默认构造，值按本机字节序读取。

`BufferPool(count, bufferSize)` 预分配固定数量的字节缓冲区。`acquire()` 在池空时等待，返回的 `Lease` 离开作用域后自动归还；池在全部借用和等待结束后销毁。

`BytePattern` 将字节和匹配标志存储在同一个元素中。`Parse` 接受十六进制字节、可选的 `h` 后缀和 `?`/`??` 通配符；`find` 返回缓冲区内的匹配偏移，`retainMatching` 将样本中变化的字节变为通配符并返回变化数量，`format` 输出统一文本。

`DecimalStep` 从已校验的数值文本取得十进制步长；`MakeFloatRange<float/double>` 将中心、步长和舍入方式转换为可直接比较的闭区间。Rounded 使用半步区间，Truncated 向零截断，Extreme 使用两端包含的整步区间，Exact 不启用区间。十六进制浮点文本不扩展为十进制区间。

二维坐标使用左上角原点、向右的 X 轴和向下的 Y 轴。`RotateUnitSquare` 的正数表示顺时针四分之一圈，`NormalizedToScreen` 旋转归一化坐标后缩放到屏幕，`FitRotatedRect` 对正尺寸矩形等比缩放并居中，返回 `Affine2D`。触摸方向换算传入反向圈数，镜像变换传入源和目标的方向差。

`SignedOffset` 分开保存符号和 `uint64_t` 幅值；`Difference` 计算两个无符号数之差，`FromSigned` 拆分有符号整数，均覆盖完整输入范围。

## ARM64 远程调用

`process/arm64_remote_call.h` 提供 ARM64 远程函数调用。调用方只需提供目标进程 TGID、被调用函数地址、可选的安全触发函数地址和寄存器参数。

### 在项目中引用

将共享 JNI 根目录 `Android/Kernel/android/jni` 加入项目 include path。`ndk-build` 项目在 `Android.mk` 中配置该目录，然后在源码中引用头文件：

```make
LOCAL_C_INCLUDES += $(COMMON_JNI_ROOT)
```

```cpp
#include "process/arm64_remote_call.h"
```

`COMMON_JNI_ROOT` 指向共享 JNI 根目录；新项目按自身目录结构设置该路径即可。

### 唯一调用接口

`call` 接收目标进程 TGID、目标函数地址、安全触发函数地址和可变数量的寄存器参数。触发地址为 `0` 时，共享层选择线程并立即调用，优先用硬件断点捕获返回，硬件断点不可用时才回退零地址异常；非零时，共享层只用硬件断点等待目标进程中的线程命中该地址后再调用。

```cpp
const uint64_t result = remote_call::call(
	tgid, functionAddress, 0, argument0, argument1);
```

指定安全触发函数时，共享层只使用硬件断点等待入口：

```cpp
const uint64_t result = remote_call::call(
	tgid, functionAddress, triggerAddress, argument0, argument1, argument2);
```

调用参数为最多八个整数、枚举或指针；调用方负责解析函数/触发地址、准备目标进程中的业务缓冲区，并提供符合目标函数 ABI 的参数。共享层只通过 `call` 执行指定函数，内部负责选择线程、附加与暂停、触发/返回捕获、寄存器和调用栈恢复以及分离。共享层不提供地址解析或业务数据缓冲接口。
## 引用方式

项目将共享 JNI 根目录加入包含路径，按职责直接引用，例如：

```cpp
#include "containers/atomic_value_map.h"
#include "containers/buffer_pool.h"
#include "containers/byte_pattern.h"
#include "containers/intervals.h"
#include "containers/value_window.h"
#include "math/decimal_range.h"
#include "math/geometry2d.h"
#include "math/projection.h"
#include "math/signed_offset.h"
#include "process/arm64_remote_call.h"
#include "text/number.h"
#include "text/utf.h"
```