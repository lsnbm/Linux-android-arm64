#ifndef DRM_ATOMIC_OVERLAY_H
#define DRM_ATOMIC_OVERLAY_H

/*
众所周知用户态以 O_RDWR | O_CLOEXEC 打开 DRM primary 节点 /dev/dri/card0，
持有该设备 fd，通过对应的 drm_file 管理显示 buffer 与 framebuffer。
Vulkan 完成绘制后，用户态将图像写入 scanout buffer，再调用
ioctl(fd, DRM_IOCTL_MODE_ATOMIC, &request) 提交 framebuffer、plane 和 CRTC 属性。
完成上屏
测试了下不在ksu环境下，u:r:ksu:s0域外能打开情况
在 UID 0、SELinux Enforcing 下，读写打开 /dev/dri/card0：
SELinux 域	     结果
shell	         拒绝，EACCES
system_server	 拒绝，EACCES
surfaceflinger	 成功
hal_graphics_composer_default（HWC）	成功


打开 card0 得到 fd 并没有成为当前 DRM master，root 也不行
高通设备 DRM master 由
高通 HWC 显示服务 vendor.qti.hardware.display.composer-service持有
vendor.qti.hardware.display.composer-service 既是 Composer HAL 的服务端，也是承载高通 HWC 实现的进程，不是两个独立服务。
SurfaceFlinger 通过 Composer HAL 调用图层配置、合成校验和呈现等接口；
SurfaceFlinger 把显示任务交给它，由它持有 DRM master 并向内核提交显示

高通 HWC 实现这些接口，安排硬件图层并通过 DRM 提交显示。

Composer HAL 是 Android 为硬件合成器定义的标准接口；
HWC（Hardware Composer）指硬件合成器及其厂商实现。 

原生 atomic ioctl 带有 DRM_MASTER 权限要求：drm_ioctl -> drm_ioctl_kernel
-> drm_ioctl_permit 检查该文件是否属于当前 master。LS 不满足时返回 -EACCES，
不会进入 drm_mode_atomic_ioctl；用户态 ioctl 返回 -1，errno 为 EACCES。

这里只接管所属 LS 地址空间的 atomic ioctl，调用 drm_ioctl_kernel 时
从权限 flags 中去掉 DRM_MASTER，帮助非 master 的 LS 进入原生提交路径。
LS 不会因此取得或替换系统的 master；渲染仍由 Vulkan 完成，hook 不负责绘制。
原生 drm_mode_atomic_ioctl 负责属性解析、fence、校验和提交，仍可因参数或资源问题失败。
不改请求中的 plane、CRTC、属性、request.flags 或 fence；其他 client 继续原 drm_ioctl。
正常撤层由用户态负责，framebuffer 的文件关闭清理由原生 DRM 管理；停止 hook 只停止转发。

资源与启停：
mmgrab/mmdrop 与 get_task_pid/put_pid 成对管理身份引用；mm 引用不保活用户映射。
refs 只保护在途回调，不管 DRM 对象引用，也不管 GPU 或显示完成。
control_lock 串行启停；同会话启动幂等，切换会话先停止旧会话。
安装：解析接口 -> 取得 mm/PID 引用并发布 mm -> 安装 drm_ioctl；失败统一走停止路径回收。
卸载：摘入口 -> mm 置空 -> 等 refs 归零 -> 释放 mm/PID -> 清空状态和接口表。
stop(task) 只处理所属 TGID，stop(NULL) 停止当前会话；不额外撤层或关闭 fd。
*/

#include <linux/mutex.h>
#include <linux/sched/signal.h>
#include <linux/uaccess.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_mode.h>
#include "../inline_hook_frame.h"

static struct
{
    struct mm_struct *mm; // 持有 LS 地址空间身份，不按进程名匹配。
    struct pid *pid;      // 持有会话 TGID，退出清理时核对所属进程。
    int refs;             // 只保护本功能在途访问，不代替 DRM 对象引用。
} overlay_current;

static DEFINE_MUTEX(overlay_control_lock);

static struct
{
    long (*ioctl_kernel)(struct file *, drm_ioctl_t *, void *, uint32_t);
    bool (*ioctl_flags)(unsigned int, unsigned int *);
    int (*mode_atomic_ioctl)(struct drm_device *, void *, struct drm_file *);
} overlay_drm_api;

static inline void overlay_get_ref(void)
{
    __atomic_add_fetch(&overlay_current.refs, 1, __ATOMIC_SEQ_CST);
}

static inline void overlay_put_ref(void)
{
    __atomic_sub_fetch(&overlay_current.refs, 1, __ATOMIC_SEQ_CST);
}

// 摘除入口后等待在途访问退出，再释放身份和接口表。
static void overlay_wait_refs(void)
{
    while (__atomic_load_n(&overlay_current.refs, __ATOMIC_SEQ_CST))
    {
        cpu_relax();
        cond_resched();
    }
}

static int overlay_ioctl_hook(struct pt_regs *regs)
{
    overlay_get_ref();
    int handled = 0;
    if ((uint32_t)regs->regs[1] != DRM_IOCTL_MODE_ATOMIC) goto out;
    struct mm_struct *mm = __atomic_load_n(&overlay_current.mm, __ATOMIC_ACQUIRE);
    if (!mm || current->mm != mm) goto out;
    unsigned int flags;
    if (!overlay_drm_api.ioctl_flags(DRM_IOCTL_NR(DRM_IOCTL_MODE_ATOMIC), &flags)) goto out;

    // 原生 handler 接收内核请求头；属性数组仍由它从用户地址读取。
    struct drm_mode_atomic request;
    void __user *argument = (void __user *)regs->regs[2];
    long status = -EFAULT;
    if (!copy_from_user(&request, argument, sizeof(request)))
    {
        // 仅 LS 免除 DRM_MASTER 要求，其余权限、设备检查与原错误保留。
        status = overlay_drm_api.ioctl_kernel((struct file *)regs->regs[0], overlay_drm_api.mode_atomic_ioctl, &request, flags & ~DRM_MASTER);
        if (copy_to_user(argument, &request, sizeof(request))) status = -EFAULT;
    }
    regs->regs[0] = (uint64_t)status;
    handled = 1;
out:
    overlay_put_ref();
    return handled;
}

static struct hook_entry overlay_hooks[] = {
    HOOK_ENTRY("drm_ioctl", overlay_ioctl_hook),
};

// 调用方持有 control_lock；停止转发不接管显示资源的释放。
static void overlay_stop_locked(void)
{
    inline_hook_remove(overlay_hooks);
    struct mm_struct *mm = __atomic_exchange_n(&overlay_current.mm, NULL, __ATOMIC_ACQ_REL);
    overlay_wait_refs();
    if (mm) mmdrop(mm);
    if (overlay_current.pid) put_pid(overlay_current.pid);
    __builtin_memset(&overlay_current, 0, sizeof(overlay_current));
    __builtin_memset(&overlay_drm_api, 0, sizeof(overlay_drm_api));
}

static int start_drm_overlay(struct task_struct *task, struct mm_struct *mm)
{
    if (!task || !mm) return -EINVAL;
    mutex_lock(&overlay_control_lock);
    int status = 0;
    if (overlay_current.mm == mm && overlay_current.pid == task_tgid(task)) goto out;
    overlay_stop_locked();

    overlay_drm_api.ioctl_kernel = (typeof(overlay_drm_api.ioctl_kernel))generic_kallsyms_lookup_name("drm_ioctl_kernel");
    overlay_drm_api.ioctl_flags = (typeof(overlay_drm_api.ioctl_flags))generic_kallsyms_lookup_name("drm_ioctl_flags");
    overlay_drm_api.mode_atomic_ioctl = (typeof(overlay_drm_api.mode_atomic_ioctl))generic_kallsyms_lookup_name("drm_mode_atomic_ioctl");
    if (!overlay_drm_api.ioctl_kernel || !overlay_drm_api.ioctl_flags || !overlay_drm_api.mode_atomic_ioctl)
    {
        status = -ENOENT;
        goto rollback;
    }

    // 接口和身份先准备，最后安装唯一入口。
    mmgrab(mm);
    overlay_current.pid = get_task_pid(task, PIDTYPE_TGID);
    __atomic_store_n(&overlay_current.mm, mm, __ATOMIC_RELEASE);
    status = inline_hook_install(overlay_hooks);
rollback:
    if (status) overlay_stop_locked();
out:
    mutex_unlock(&overlay_control_lock);
    return status;
}

static int stop_drm_overlay(struct task_struct *task)
{
    mutex_lock(&overlay_control_lock);
    if (!task || overlay_current.pid == task_tgid(task)) overlay_stop_locked();
    mutex_unlock(&overlay_control_lock);
    return 0;
}

#endif