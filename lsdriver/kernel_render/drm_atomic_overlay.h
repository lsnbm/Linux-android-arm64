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
高通（骁龙）设备 DRM master 由
高通 HWC 显示服务 vendor.qti.hardware.display.composer-service持有
vendor.qti.hardware.display.composer-service 既是 Composer HAL 的服务端，也是承载高通 HWC 实现的进程，不是两个独立服务。
SurfaceFlinger 通过 Composer HAL 调用图层配置、合成校验和呈现等接口；
SurfaceFlinger 把显示任务交给它，由它持有 DRM master 并向内核提交显示

高通 HWC 实现这些接口，安排硬件图层并通过 DRM 提交显示。

联发科（天玑）平台的 HWC 同样运行在独立于 SurfaceFlinger 之外的厂商进程里：
init 服务 vendor.hwcomposer-2-1 / vendor.hwcomposer-3-2 加载厂商 HWC 库，
打开 /dev/dri/card0（mediatek-drm）并以 DRM master 身份通过 drmModeAtomicCommit
提交；HWC 内部由 Dispatcher、OverlayEngine 等线程完成图层合成与送显。
内核 drivers/gpu/drm/mediatek 基于标准 KMS atomic，commit_tail 使用
drm_atomic_helper_commit_tail_rpm（支持非阻塞异步提交），DDP 寄存器经 GCE/CMDQ 成批写入；
每个 CRTC 只有一个 pending 的 mtk_crtc->event，在 ddp_cmdq_cb 完成后上报 page-flip。
因此联发科上连续多个原子提交会覆盖唯一的事件槽，用户态通过 PRESENT_FENCE 与
LAYERING_IDX 属性识别该路径后限制为单在途提交。

Composer HAL 是 Android 为硬件合成器定义的标准接口；
HWC（Hardware Composer）指硬件合成器及其厂商实现；


可能有疑问：按理来说我kernel hook只为了给LS进程开放DRM权限，转发调用
为何我内核处理代码要写这么多这么复杂,全部交给用户态处理不行吗?

代码多的原因是: 内核还承担了 LS 与 HWC 的提交协调。
    两者操作同一个 CRTC，开放权限解决了“LS 能提交”，
    但提交之间仍会争用锁、等待前一帧完成，HWC 也可能重新配置 plane。
为了改善这些问题，内核增加了合并提交、定时补帧、真实完成 fence 转发和显示时钟预算补偿。
这些机制又需要队列、锁、引用计数以及退出时的排空清理，所以量和复杂度提升非常多

*/

/*
 * LS 会话内的 DRM atomic ioctl 协调层。
 *
 * LS 用 /dev/dri/card0 提交自己的 plane 扫描帧；设备由厂商 HWC 持有 DRM master，
 * 本模块只在 LS 所属 mm 的 atomic ioctl 上放行非 master 权限，并协调它与 HWC 的提交：
 * 首次挂层、配置变化和撤层走原生 atomic；配置稳定后的翻页在属性校验通过后直接进入
 * 四帧队列，由系统提交合入或 hrtimer/work 补帧，输出 fence 跟随真实 commit 完成。
 * 提交取 connection_mutex、复核归属并执行 atomic_check；停止时先撤 hook、取消排队帧，
 * 等待在途引用释放后再清理配置。锁序与测试数据见同目录 drm_performance_optimization.md。
 */

#include <linux/mutex.h>
#include <linux/sched/signal.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <linux/dma-fence.h>
#include <linux/file.h>
#include <linux/moduleparam.h>
#include <linux/module.h>
#include <linux/sync_file.h>
#include <linux/hrtimer.h>
#include <linux/version.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_device.h>
#include <drm/drm_file.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_mode.h>
#include <drm/drm_vblank.h>
#include "../inline_hook_frame.h"
#include "../klog/lsdriver_log.h"

#define DRM_OVERLAY_COORDINATED 0x4c5344524d434f31ULL

// 请求保存用户属性；缓存时清除 FB、输入 fence 和输出指针这三个逐帧值。
// 对象顺序为 connector/plane/CRTC；属性为连接 CRTC、FB、plane CRTC、输入 fence、其余 plane 属性、输出指针。
struct overlay_request
{
    uint32_t count;
    uint32_t objects[3];
    uint32_t properties[32];
    uint64_t values[32];
};

// 配置持有 file 和格式基准 framebuffer；plane/CRTC 借用该设备的固定对象。
struct overlay_configuration
{
    refcount_t refs;
    struct file *file;
    struct drm_framebuffer *layout;

    struct drm_plane *plane;
    struct drm_crtc *crtc;
    struct overlay_request binding;
};

// 每帧持有配置、扫描 buffer 与同步对象；队列与提交者共享 refs。
struct overlay_frame
{
    refcount_t refs;
    struct list_head link;

    struct overlay_configuration *configuration;
    struct drm_framebuffer *framebuffer;
    struct dma_fence *acquire;

    struct dma_fence *source;
    struct dma_fence_cb callback;
    struct drm_pending_vblank_event *event;
    struct work_struct complete_work;
};

// 仅原生 ioctl 调用栈有效；成功后发布配置，失败或重试时释放候选配置。
struct overlay_request_context
{
    struct list_head link;
    struct task_struct *task;
    struct file *file;
    struct drm_mode_atomic atomic;
    struct overlay_request binding;
    struct overlay_configuration *configuration;
};

struct overlay_completion_fence
{
    struct dma_fence base;
    spinlock_t lock;
};

static struct
{
    struct mm_struct *mm; // 持有 LS 地址空间身份，mm 匹配。
    struct pid *pid;      // 持有会话 TGID，退出清理时核对所属进程。
    int refs;             // 只保护本功能在途访问，不代替 DRM 对象引用。
} overlay_current;

static DEFINE_MUTEX(overlay_control_lock);

static struct
{
    long (*ioctl_kernel)(struct file *, drm_ioctl_t *, void *, uint32_t);
    bool (*ioctl_flags)(unsigned int, unsigned int *);
    int (*mode_atomic_ioctl)(struct drm_device *, void *, struct drm_file *);
    int (*atomic_get_property)(struct drm_mode_object *, struct drm_property *, uint64_t *);
    int (*atomic_check_only)(struct drm_atomic_state *);
} overlay_drm_api;

// lock 保护链表、计数、当前配置与最近接受的 FB。
// 厂商驱动异步刷新 plane->state，已提交但 plane 尚未切换到的前一帧 FB 也属于本会话；
// recent 保留最近接受的 FB 集合，避免误判所有权丢失。
static struct
{
    spinlock_t lock;
    uint32_t count;
    struct list_head frames;
    struct list_head contexts;
    uint32_t recent_next;
    struct drm_framebuffer *recent[4];
    struct drm_framebuffer *framebuffer;
    struct overlay_configuration *configuration;
    bool stopping;
} overlay_queue = {
    .lock = __SPIN_LOCK_UNLOCKED(overlay_queue.lock),
    .frames = LIST_HEAD_INIT(overlay_queue.frames),
    .contexts = LIST_HEAD_INIT(overlay_queue.contexts),
};

// 调度时间与在途计数跨 fence 回调、worker 和提交线程，以原子操作发布。
static struct
{
    struct hrtimer timer;
    struct work_struct work;
    uint64_t period_ns;
    uint64_t completed_ns;
    uint32_t inflight;
} overlay_submit = {.period_ns = NSEC_PER_SEC / 60};

// 补帧 work 独立高优先级队列，避免重负载下被 system_wq 延迟。
static struct workqueue_struct *overlay_submit_wq;

static bool overlay_clock_budget = true;
module_param(overlay_clock_budget, bool, 0600);
static struct
{
    struct drm_crtc *crtc;
    struct drm_property *property;
    uint64_t base;
    uint64_t applied;
} overlay_clock_vote;

static const char *overlay_fence_name(struct dma_fence *fence)
{
    return "ls-drm-present";
}

static void overlay_fence_release(struct dma_fence *fence)
{
    kfree(container_of(fence, struct overlay_completion_fence, base));
    module_put(THIS_MODULE);
}

static const struct dma_fence_ops overlay_fence_ops = {
    .get_driver_name = overlay_fence_name,
    .get_timeline_name = overlay_fence_name,
    .release = overlay_fence_release,
};

static void overlay_configuration_put(struct overlay_configuration *configuration)
{
    if (!configuration || !refcount_dec_and_test(&configuration->refs)) return;
    drm_framebuffer_put(configuration->layout);
    fput(configuration->file);
    kfree(configuration);
}

static void overlay_arm_submission(void)
{
    if (__atomic_load_n(&overlay_queue.stopping, __ATOMIC_ACQUIRE) || __atomic_load_n(&overlay_submit.inflight, __ATOMIC_ACQUIRE)) return;
    uint64_t period = __atomic_load_n(&overlay_submit.period_ns, __ATOMIC_RELAXED);
    uint64_t completed = __atomic_load_n(&overlay_submit.completed_ns, __ATOMIC_ACQUIRE);
    uint64_t deadline = max(completed + min_t(uint64_t, period / 8, NSEC_PER_MSEC), ktime_get_ns());
    hrtimer_start(&overlay_submit.timer, ns_to_ktime(deadline), HRTIMER_MODE_ABS);
}

static enum hrtimer_restart overlay_submit_timeout(struct hrtimer *timer)
{
    if (!__atomic_load_n(&overlay_queue.stopping, __ATOMIC_ACQUIRE))
    {
        struct workqueue_struct *wq = overlay_submit_wq;
        if (wq) queue_work(wq, &overlay_submit.work);
    }
    return HRTIMER_NORESTART;
}

static int overlay_update_clock(struct drm_atomic_state *state, struct drm_plane *plane)
{
    int status = 0;
    bool enabled = __atomic_load_n(&overlay_clock_budget, __ATOMIC_RELAXED);
    if ((!enabled && !overlay_clock_vote.crtc) || !plane || plane->dev != state->dev) return status;
    struct drm_crtc *crtc;
    struct drm_crtc_state *crtc_state;
    int crtc_index;
    for_each_new_crtc_in_state(state, crtc, crtc_state, crtc_index)
    {
        const struct drm_display_mode *mode = &crtc_state->adjusted_mode;
        bool attached = crtc_state->active && (crtc_state->plane_mask & drm_plane_mask(plane));
        if ((!attached && crtc != overlay_clock_vote.crtc) || !crtc->funcs->atomic_get_property || !crtc->funcs->atomic_set_property) continue;
        if (overlay_clock_vote.crtc && crtc != overlay_clock_vote.crtc) return -EOPNOTSUPP;
        uint64_t clock = mode->clock > 0 ? (uint64_t)mode->clock * 1000 : 0;
        for (int property_index = 0; property_index < crtc->base.properties->count; ++property_index)
        {
            struct drm_property *property = crtc->base.properties->properties[property_index];
            if (__builtin_strcmp(property->name, "core_clk") || !(property->flags & DRM_MODE_PROP_RANGE) || property->num_values != 2) continue;
            uint64_t value;
            status = crtc->funcs->atomic_get_property(crtc, crtc_state, property, &value);
            if (status) return status;
            overlay_clock_vote.crtc = crtc;
            if (overlay_clock_vote.property != property || value != overlay_clock_vote.applied) overlay_clock_vote.base = value;
            overlay_clock_vote.property = property;
            overlay_clock_vote.applied = value;
            uint64_t target = max(overlay_clock_vote.base, min(attached && enabled ? clock : 0, property->values[1]));
            if (value == target) continue;
            status = crtc->funcs->atomic_set_property(crtc, crtc_state, property, target);
            if (status) return status;
            overlay_clock_vote.applied = target;
        }
    }
    return status;
}

static inline void overlay_get_ref(void)
{
    __atomic_add_fetch(&overlay_current.refs, 1, __ATOMIC_SEQ_CST);
}

static inline void overlay_put_ref(void)
{
    __atomic_sub_fetch(&overlay_current.refs, 1, __ATOMIC_SEQ_CST);
}

static void overlay_frame_put(struct overlay_frame *frame)
{
    if (!refcount_dec_and_test(&frame->refs)) return;
    dma_fence_put(frame->source);
    dma_fence_put(frame->acquire);
    if (frame->event) drm_event_cancel_free(frame->configuration->crtc->dev, &frame->event->base);
    drm_framebuffer_put(frame->framebuffer);
    overlay_configuration_put(frame->configuration);
    kfree(frame);
    overlay_put_ref();
}

static void overlay_finish_frame(struct overlay_frame *frame, int status)
{
    if (frame->event)
    {
        if (status < 0) dma_fence_set_error(frame->event->base.fence, status);
        drm_send_event(frame->configuration->crtc->dev, &frame->event->base);
        frame->event = NULL;
    }
    overlay_frame_put(frame);
}

static void overlay_complete_work(struct work_struct *work)
{
    struct overlay_frame *frame = container_of(work, struct overlay_frame, complete_work);
    overlay_finish_frame(frame, dma_fence_get_status(frame->source));
}

static void overlay_frame_completed(struct dma_fence *fence, struct dma_fence_cb *callback)
{
    struct overlay_frame *frame = container_of(callback, struct overlay_frame, callback);
    __atomic_store_n(&overlay_submit.completed_ns, ktime_get_ns(), __ATOMIC_RELEASE);
    __atomic_sub_fetch(&overlay_submit.inflight, 1, __ATOMIC_ACQ_REL);
    overlay_arm_submission();
    schedule_work(&frame->complete_work);
}

// 判断 plane 当前是否仍归本配置所有（调用方须持有 overlay_queue.lock）。
// 异步 commit_tail 期间 plane->state->fb 可能落后于最后提交的 framebuffer，
// 因此最近接受的 fb 集合也视为本会话；外部/HWC 换上的 fb 不在集合内，仍会被拒绝。
static bool overlay_plane_owned_locked(const struct overlay_configuration *configuration, struct drm_plane *plane)
{
    if (!configuration || overlay_queue.configuration != configuration) return false;
    if (!configuration->crtc || plane->state->crtc != configuration->crtc) return false;
    struct drm_framebuffer *fb = plane->state->fb;
    if (!fb) return false;
    if (fb == overlay_queue.framebuffer) return true;
    for (uint32_t index = 0; index < ARRAY_SIZE(overlay_queue.recent); ++index)
        if (overlay_queue.recent[index] == fb) return true;
    return false;
}

// 判断 plane 当前是否仍显示本会话提交过的帧（调用方须持有 overlay_queue.lock）。
// 配置记录可能因归属失效被提前清除，撤层与释放仍以 plane 实际扫描的 fb 为准。
static bool overlay_plane_shows_ours_locked(struct drm_plane *plane)
{
    struct drm_framebuffer *fb = plane->state->fb;
    if (!fb) return false;
    if (fb == overlay_queue.framebuffer) return true;
    for (uint32_t index = 0; index < ARRAY_SIZE(overlay_queue.recent); ++index)
        if (overlay_queue.recent[index] == fb) return true;
    return false;
}

// 只丢弃配置指针，保留 recent/current framebuffer 引用供撤层判定，避免提前释放扫描内存。
static void overlay_clear_configuration(void)
{
    struct overlay_configuration *previous;
    spin_lock(&overlay_queue.lock);
    previous = overlay_queue.configuration;
    overlay_queue.configuration = NULL;
    spin_unlock(&overlay_queue.lock);
    overlay_configuration_put(previous);
}

// 发布/替换当前配置与所属 framebuffer，并维护最近接受的 fb 集合。
// 非空 fb 时旧 framebuffer 转入 recent 环形缓冲；NULL（撤层/停止）时清空 recent 与当前 fb。
// 释放统一放到锁外执行。
static void overlay_set_owned(struct overlay_configuration *configuration, struct drm_framebuffer *framebuffer)
{
    if (configuration) refcount_inc(&configuration->refs);
    if (framebuffer) drm_framebuffer_get(framebuffer);
    struct drm_framebuffer *released[ARRAY_SIZE(overlay_queue.recent) + 2] = {};
    uint32_t released_count = 0;
    spin_lock(&overlay_queue.lock);
    struct overlay_configuration *previous_configuration = overlay_queue.configuration;
    if (framebuffer)
    {
        struct drm_framebuffer *previous = overlay_queue.framebuffer;
        if (previous)
        {
            if (overlay_queue.recent[overlay_queue.recent_next]) released[released_count++] = overlay_queue.recent[overlay_queue.recent_next];
            overlay_queue.recent[overlay_queue.recent_next] = previous;
            overlay_queue.recent_next = (overlay_queue.recent_next + 1) % ARRAY_SIZE(overlay_queue.recent);
        }
    }
    else
    {
        for (uint32_t index = 0; index < ARRAY_SIZE(overlay_queue.recent); ++index)
        {
            if (overlay_queue.recent[index]) released[released_count++] = overlay_queue.recent[index];
            overlay_queue.recent[index] = NULL;
        }
        if (overlay_queue.framebuffer) released[released_count++] = overlay_queue.framebuffer;
    }
    overlay_queue.configuration = configuration;
    overlay_queue.framebuffer = framebuffer;
    spin_unlock(&overlay_queue.lock);
    for (uint32_t index = 0; index < released_count; ++index) drm_framebuffer_put(released[index]);
    overlay_configuration_put(previous_configuration);
}

static void overlay_update_period(const struct drm_display_mode *mode)
{
    if (mode->clock > 0 && mode->htotal && mode->vtotal) __atomic_store_n(&overlay_submit.period_ns, div64_u64((uint64_t)mode->htotal * mode->vtotal * NSEC_PER_SEC, (uint64_t)mode->clock * 1000), __ATOMIC_RELAXED);
}

static struct overlay_frame *overlay_peek_frame(void)
{
    spin_lock(&overlay_queue.lock);
    struct overlay_frame *frame = overlay_queue.stopping ? NULL : list_first_entry_or_null(&overlay_queue.frames, struct overlay_frame, link);
    if (frame) refcount_inc(&frame->refs);
    spin_unlock(&overlay_queue.lock);
    return frame;
}

static bool overlay_take_frame(struct overlay_frame *frame)
{
    spin_lock(&overlay_queue.lock);
    bool taken = !overlay_queue.stopping && overlay_queue.frames.next == &frame->link;
    if (taken)
    {
        list_del_init(&frame->link);
        --overlay_queue.count;
    }
    spin_unlock(&overlay_queue.lock);
    return taken;
}

static int overlay_apply_frame(struct drm_atomic_state *state, struct overlay_frame *frame)
{
    int status = 0;
    struct overlay_configuration *configuration = frame->configuration;
    struct drm_plane *plane = configuration->plane;
    struct drm_plane_state *plane_state = drm_atomic_get_plane_state(state, plane);
    if (IS_ERR(plane_state)) return PTR_ERR(plane_state);
    spin_lock(&overlay_queue.lock);
    bool owned = overlay_plane_owned_locked(configuration, plane);
    spin_unlock(&overlay_queue.lock);
    if (!owned)
    {
        ls_log_always_tag("drm_overlay", "stage=ownership plane=%u owned=%u current_fb=%u current_crtc=%u expected_crtc=%u\n", plane->base.id, owned, plane->state->fb ? plane->state->fb->base.id : 0, plane->state->crtc ? plane->state->crtc->base.id : 0, configuration->crtc->base.id);
        return -ESTALE;
    }
    const struct overlay_request *request = &configuration->binding;
    for (uint32_t index = 2; index + 1 < request->count; ++index)
    {
        if (index == 3) continue;
        struct drm_property *property = NULL;
        for (int property_index = 0; property_index < plane->base.properties->count; ++property_index)
        {
            if (plane->base.properties->properties[property_index]->base.id != request->properties[index]) continue;
            property = plane->base.properties->properties[property_index];
            break;
        }
        // 空 BLOB 不持有对象引用，可按当前值校验；非空 BLOB 仍交回原生路径。
        if (!property || ((property->flags & DRM_MODE_PROP_BLOB) && request->values[index]))
        {
            ls_log_always_tag("drm_overlay", "stage=property_binding plane=%u property=%u value=%llu\n", plane->base.id, request->properties[index], request->values[index]);
            return -ESTALE;
        }
        uint64_t value = 0;
        status = overlay_drm_api.atomic_get_property(&plane->base, property, &value);
        if (status || value != request->values[index])
        {
            ls_log_always_tag("drm_overlay", "stage=property_changed plane=%u property=%u name=%s expected=%llu actual=%llu status=%d\n", plane->base.id, property->base.id, property->name, request->values[index], value, status);
            return -ESTALE;
        }
    }
    drm_atomic_set_fb_for_plane(plane_state, frame->framebuffer);
    dma_fence_put(plane_state->fence);
    plane_state->fence = dma_fence_get(frame->acquire);
    return status;
}

static int overlay_commit_frame(struct drm_atomic_state *state, struct overlay_frame *frame, bool nonblock)
{
    int status = 0;
    struct overlay_configuration *configuration = frame->configuration;
    struct drm_crtc_state *crtc_state = drm_atomic_get_new_crtc_state(state, configuration->crtc);
    status = overlay_update_clock(state, configuration->plane);
    if (status) return status;
    status = overlay_drm_api.atomic_check_only(state);
    if (status)
    {
        if (status != -EDEADLK) ls_log_always_tag("drm_overlay", "stage=atomic_check plane=%u fb=%u status=%d\n", configuration->plane->base.id, frame->framebuffer->base.id, status);
        // 缓存配置与当前显示状态不符时按归属失效处理，交回用户态重新挂层。
        if (status == -EINVAL || status == -ENOSPC) status = -ESTALE;
        return status;
    }
    if (!crtc_state || !crtc_state->active || crtc_state->mode_changed || crtc_state->active_changed) return -ESTALE;
    overlay_update_period(&crtc_state->adjusted_mode);
    bool transferred = !crtc_state->event;
    if (transferred) crtc_state->event = frame->event;
    else if (!crtc_state->event->base.fence) return -EOPNOTSUPP;
    frame->source = dma_fence_get(crtc_state->event->base.fence);
    __atomic_add_fetch(&overlay_submit.inflight, 1, __ATOMIC_ACQ_REL);
    status = state->dev->mode_config.funcs->atomic_commit(state->dev, state, nonblock);
    if (status)
    {
        __atomic_sub_fetch(&overlay_submit.inflight, 1, __ATOMIC_ACQ_REL);
        if (transferred) crtc_state->event = NULL;
        dma_fence_put(frame->source);
        frame->source = NULL;
        return status;
    }
    overlay_set_owned(configuration, frame->framebuffer);
    if (transferred) frame->event = NULL;
    if (dma_fence_add_callback(frame->source, &frame->callback, overlay_frame_completed)) overlay_frame_completed(frame->source, &frame->callback);
    return status;
}

static void overlay_delay_pending(void)
{
    spin_lock(&overlay_queue.lock);
    if (!list_empty(&overlay_queue.frames)) overlay_arm_submission();
    spin_unlock(&overlay_queue.lock);
}

static void overlay_submit_pending(struct work_struct *work)
{
    int status = 0;
    if (__atomic_load_n(&overlay_submit.inflight, __ATOMIC_ACQUIRE)) return;
    struct overlay_frame *frame = overlay_peek_frame();
    if (!frame) return;
    struct drm_atomic_state *state = drm_atomic_state_alloc(frame->configuration->crtc->dev);
    if (!state)
    {
        if (overlay_take_frame(frame)) overlay_finish_frame(frame, -ENOMEM);
        goto put;
    }
    struct drm_modeset_acquire_ctx context;
    drm_modeset_acquire_init(&context, 0);
    state->acquire_ctx = &context;
    state->allow_modeset = false;
    bool taken = false;
retry:
    status = drm_modeset_lock(&state->dev->mode_config.connection_mutex, &context);
    if (!status && !taken && __atomic_load_n(&overlay_submit.inflight, __ATOMIC_ACQUIRE)) goto unlock;
    if (!status) status = overlay_apply_frame(state, frame);
    if (!status && !taken) taken = overlay_take_frame(frame);
    if (!status && taken) status = overlay_commit_frame(state, frame, true);
    // 归属或 plane 属性已被系统改动：丢弃配置让下一帧回原生提交重新挂层，保留 fb 引用供撤层判定。
    if (status == -ESTALE) overlay_clear_configuration();
    // atomic_check 也可能申请更多 modeset 锁；退避后必须重新取得并校验整份状态。
    if (status == -EDEADLK)
    {
        drm_atomic_state_clear(state);
        status = drm_modeset_backoff(&context);
        if (!status) goto retry;
    }
    if (status && (taken || overlay_take_frame(frame))) overlay_finish_frame(frame, status);
unlock:
    drm_atomic_state_put(state);
    drm_modeset_drop_locks(&context);
    drm_modeset_acquire_fini(&context);
put:
    overlay_frame_put(frame);
    overlay_delay_pending();
}

static int overlay_coordinate_atomic(struct pt_regs *regs, bool nonblock)
{
    int status = 0;
    int handled = 0;
    overlay_get_ref();
    struct drm_atomic_state *state = (struct drm_atomic_state *)regs->regs[0];
    struct overlay_request_context *context = NULL;
    struct overlay_request_context *candidate;
    spin_lock(&overlay_queue.lock);
    list_for_each_entry(candidate, &overlay_queue.contexts, link)
    {
        if (candidate->task != current) continue;
        context = candidate;
        break;
    }
    spin_unlock(&overlay_queue.lock);
    if (context)
    {
        // 原生 atomic 调用栈：校验请求并生成本次配置，成功后由调用方发布。
        overlay_configuration_put(context->configuration);
        context->configuration = NULL;
        struct drm_plane *plane;
        struct drm_plane_state *plane_state;
        int plane_index;
        for_each_new_plane_in_state(state, plane, plane_state, plane_index)
        {
            const struct overlay_request *request = &context->binding;
            if (plane->base.id != request->objects[1]) continue;
            if (!context->atomic.flags)
            {
                if (plane_state->fb || plane_state->crtc)
                {
                    status = -EINVAL;
                    break;
                }
                spin_lock(&overlay_queue.lock);
                const struct overlay_configuration *owned = overlay_queue.configuration;
                bool attached = owned && owned->file == context->file && owned->plane == plane && overlay_plane_owned_locked(owned, plane);
                bool ours = overlay_plane_shows_ours_locked(plane);
                spin_unlock(&overlay_queue.lock);
                // 配置记录可能已被清理，但 plane 实际仍扫描本会话的帧时必须继续执行原生撤层，
                // 否则用户态释放 framebuffer 后显示硬件会访问已释放内存。
                if (!attached && !ours)
                {
                    ls_log_always_tag("drm_overlay", "stage=detach_reject owned=%d plane=%u plane_fb=%u plane_crtc=%u owned_plane=%u owned_fb=%u expected_crtc=%u\n", owned != NULL, plane->base.id, plane->state->fb ? plane->state->fb->base.id : 0, plane->state->crtc ? plane->state->crtc->base.id : 0, owned ? owned->plane->base.id : 0, overlay_queue.framebuffer ? overlay_queue.framebuffer->base.id : 0, owned ? owned->crtc->base.id : 0);
                    overlay_clear_configuration();
                    status = -ESTALE;
                    break;
                }
                if (!attached) ls_log_always_tag("drm_overlay", "stage=detach_force plane=%u plane_fb=%u owned=%d\n", plane->base.id, plane->state->fb ? plane->state->fb->base.id : 0, owned != NULL);
            }
            status = overlay_update_clock(state, plane);
            if (status || !plane_state->fb || !plane_state->crtc) break;
            struct drm_mode_config *mode = &state->dev->mode_config;
            bool valid = request->properties[0] == mode->prop_crtc_id->base.id && request->properties[1] == mode->prop_fb_id->base.id && request->properties[2] == mode->prop_crtc_id->base.id && request->properties[3] == mode->prop_in_fence_fd->base.id && request->properties[request->count - 1] == mode->prop_out_fence_ptr->base.id && request->values[0] == plane_state->crtc->base.id && request->objects[2] == plane_state->crtc->base.id;
            for (uint32_t property = 1; valid && property + 1 < request->count; ++property)
                for (uint32_t previous = 1; previous < property; ++previous)
                    if (request->properties[property] == request->properties[previous]) valid = false;
            if (!valid) break;
            struct overlay_configuration *configuration = kzalloc(sizeof(*configuration), GFP_KERNEL);
            if (!configuration)
            {
                status = -ENOMEM;
                break;
            }
            refcount_set(&configuration->refs, 1);
            configuration->file = get_file(context->file);
            configuration->plane = plane;
            configuration->crtc = plane_state->crtc;
            configuration->layout = plane_state->fb;
            drm_framebuffer_get(configuration->layout);
            configuration->binding = *request;
            configuration->binding.values[1] = configuration->binding.values[3] = configuration->binding.values[request->count - 1] = 0;
            context->configuration = configuration;
            struct drm_crtc_state *crtc_state = drm_atomic_get_new_crtc_state(state, plane_state->crtc);
            if (crtc_state) overlay_update_period(&crtc_state->adjusted_mode);
            break;
        }
        if (!status) goto out;
        regs->regs[0] = status;
        handled = 1;
        goto out;
    }
    spin_lock(&overlay_queue.lock);
    struct drm_plane *owned_plane = overlay_queue.configuration ? overlay_queue.configuration->plane : NULL;
    spin_unlock(&overlay_queue.lock);
    status = overlay_update_clock(state, owned_plane);
    if (status)
    {
        regs->regs[0] = status;
        handled = 1;
        goto out;
    }
    // HWC 提交：若当前配置仍有待翻页帧且该 plane 未被本次提交占用，则把队首帧合入。
    if (!current->mm || current->mm == __atomic_load_n(&overlay_current.mm, __ATOMIC_ACQUIRE)) goto out;
    struct overlay_frame *frame = overlay_peek_frame();
    if (!frame) goto out;
    struct overlay_configuration *configuration = frame->configuration;
    struct drm_crtc_state *crtc_state = state->dev == configuration->crtc->dev ? drm_atomic_get_new_crtc_state(state, configuration->crtc) : NULL;
    if (!crtc_state || !crtc_state->active || crtc_state->mode_changed || crtc_state->active_changed || drm_atomic_get_new_plane_state(state, configuration->plane) || (crtc_state->event && !crtc_state->event->base.fence)) goto put;
    status = drm_modeset_lock(&state->dev->mode_config.connection_mutex, state->acquire_ctx);
    if (!status) status = overlay_apply_frame(state, frame);
    // 归属或属性已变：只丢弃配置记录，保留 framebuffer 引用供后续撤层判定。
    if (status == -ESTALE) overlay_clear_configuration();
    if (status == -EDEADLK)
    {
        regs->regs[0] = status;
        handled = 1;
        goto put;
    }
    if (status)
    {
        if (overlay_take_frame(frame)) overlay_finish_frame(frame, status);
        goto put;
    }
    if (!overlay_take_frame(frame))
    {
        struct drm_plane_state *plane_state = drm_atomic_get_new_plane_state(state, configuration->plane);
        drm_atomic_set_fb_for_plane(plane_state, configuration->plane->state->fb);
        dma_fence_put(plane_state->fence);
        plane_state->fence = NULL;
        goto put;
    }
    status = overlay_commit_frame(state, frame, nonblock);
    // 提交校验按归属失效处理后同样只清配置，fb 引用留给原生撤层释放。
    if (status == -ESTALE) overlay_clear_configuration();
    if (status) overlay_finish_frame(frame, status);
    else overlay_delay_pending();
    regs->regs[0] = status;
    handled = 1;
put:
    overlay_frame_put(frame);
out:
    overlay_put_ref();
    return handled;
}

static int overlay_nonblocking_hook(struct pt_regs *regs)
{
    return overlay_coordinate_atomic(regs, true);
}

static int overlay_blocking_hook(struct pt_regs *regs)
{
    return overlay_coordinate_atomic(regs, false);
}

static int overlay_handle_ioctl(struct drm_device *device, void *data, struct drm_file *client)
{
    int status = 0;
    struct overlay_request_context *context = data;
    struct drm_mode_atomic *request = &context->atomic;
    struct overlay_request *binding = &context->binding;
    if (request->user_data != DRM_OVERLAY_COORDINATED || (request->flags && request->flags != DRM_MODE_ATOMIC_NONBLOCK))
    {
        status = overlay_drm_api.mode_atomic_ioctl(device, request, client);
        if (!status && request->user_data == DRM_OVERLAY_COORDINATED && !request->flags) overlay_set_owned(NULL, NULL);
        return status;
    }
    uint32_t counts[3] = {};
    const bool detach = !request->flags;
    if (request->count_objs != (detach ? 2 : 3) || request->reserved) return -EINVAL;
    if (copy_from_user(binding->objects, (void __user *)request->objs_ptr, request->count_objs * sizeof(uint32_t)) || copy_from_user(counts, (void __user *)request->count_props_ptr, request->count_objs * sizeof(uint32_t))) return -EFAULT;
    if (counts[0] != 1) return -EINVAL;
    if (detach)
    {
        if (counts[1] != 2) return -EINVAL;
        binding->objects[2] = 0;
    }
    else if (counts[1] < 11 || counts[1] > ARRAY_SIZE(binding->properties) - 2 || counts[2] != 1) return -EINVAL;
    binding->count = counts[1] + (detach ? 1 : 2);
    if (copy_from_user(binding->properties, (void __user *)request->props_ptr, binding->count * sizeof(uint32_t)) || copy_from_user(binding->values, (void __user *)request->prop_values_ptr, binding->count * sizeof(uint64_t))) return -EFAULT;
    if (detach && (binding->values[1] || binding->values[2])) return -EINVAL;

    // 稳定翻页：属性与当前配置一致时直接入队，由系统提交合入或后继补帧完成。
    if (request->flags == DRM_MODE_ATOMIC_NONBLOCK)
    {
        struct overlay_configuration *configuration = NULL;
        spin_lock(&overlay_queue.lock);
        if (!overlay_queue.stopping) configuration = overlay_queue.configuration;
        if (configuration) refcount_inc(&configuration->refs);
        spin_unlock(&overlay_queue.lock);
        if (!configuration) goto native;

        bool match = configuration->plane->dev == device && context->file == configuration->file && client->atomic && binding->count == configuration->binding.count && binding->values[binding->count - 1] && !__builtin_memcmp(binding->objects, configuration->binding.objects, sizeof(binding->objects)) && !__builtin_memcmp(binding->properties, configuration->binding.properties, binding->count * sizeof(uint32_t));
        for (uint32_t index = 0; match && index + 1 < binding->count; ++index)
            if (index != 1 && index != 3 && binding->values[index] != configuration->binding.values[index]) match = false;
        const uint64_t identifier = binding->values[1];
        const int64_t acquire = (int64_t)binding->values[3];
        if (match && (!identifier || identifier > UINT_MAX || acquire < -1 || acquire > INT_MAX)) match = false;
        if (!match)
        {
            overlay_configuration_put(configuration);
            goto native;
        }
        struct drm_framebuffer *framebuffer = drm_framebuffer_lookup(device, client, identifier);
        if (!framebuffer)
        {
            overlay_configuration_put(configuration);
            return -ENOENT;
        }
        struct drm_framebuffer *layout = configuration->layout;
        if (framebuffer->width != layout->width || framebuffer->height != layout->height || framebuffer->format != layout->format || framebuffer->modifier != layout->modifier || framebuffer->flags != layout->flags || __builtin_memcmp(framebuffer->pitches, layout->pitches, sizeof(layout->pitches)) || __builtin_memcmp(framebuffer->offsets, layout->offsets, sizeof(layout->offsets)))
        {
            drm_framebuffer_put(framebuffer);
            overlay_configuration_put(configuration);
            goto native;
        }

        struct overlay_frame *frame = kzalloc(sizeof(*frame), GFP_KERNEL);
        if (!frame)
        {
            drm_framebuffer_put(framebuffer);
            overlay_configuration_put(configuration);
            return -ENOMEM;
        }
        INIT_LIST_HEAD(&frame->link);
        INIT_WORK(&frame->complete_work, overlay_complete_work);
        refcount_set(&frame->refs, 1);
        frame->configuration = configuration;
        frame->framebuffer = framebuffer;
        overlay_get_ref();
        status = -EINVAL;
        if (acquire >= 0)
        {
            frame->acquire = sync_file_get_fence(acquire);
            if (!frame->acquire) goto put_frame;
        }
        int __user *output = (int __user *)binding->values[binding->count - 1];
        status = -EFAULT;
        if (put_user(-1, output)) goto put_frame;
        status = -ENOMEM;
        frame->event = kzalloc(sizeof(*frame->event), GFP_KERNEL);
        if (!frame->event) goto put_frame;
        frame->event->event.base.type = DRM_EVENT_FLIP_COMPLETE;
        frame->event->event.base.length = sizeof(frame->event->event);
        frame->event->event.vbl.crtc_id = configuration->crtc->base.id;
        struct overlay_completion_fence *completion = kzalloc(sizeof(*completion), GFP_KERNEL);
        if (!completion) goto put_frame;
        if (!try_module_get(THIS_MODULE))
        {
            kfree(completion);
            goto put_frame;
        }
        spin_lock_init(&completion->lock);
        dma_fence_init(&completion->base, &overlay_fence_ops, &completion->lock, dma_fence_context_alloc(1), 1);
        frame->event->base.fence = &completion->base;
        struct sync_file *sync = sync_file_create(frame->event->base.fence);
        if (!sync) goto put_frame;
        int descriptor = get_unused_fd_flags(O_CLOEXEC);
        if (descriptor < 0)
        {
            status = descriptor;
            goto put_sync;
        }
        status = -EFAULT;
        if (put_user(descriptor, output)) goto put_descriptor;
        spin_lock(&overlay_queue.lock);
        status = overlay_queue.stopping || configuration != overlay_queue.configuration ? -ESTALE : overlay_queue.count >= 4 ? -EBUSY : 0;
        if (!status)
        {
            list_add_tail(&frame->link, &overlay_queue.frames);
            ++overlay_queue.count;
            overlay_arm_submission();
        }
        spin_unlock(&overlay_queue.lock);
        if (!status)
        {
            fd_install(descriptor, sync->file);
            return status;
        }
    put_descriptor:
        put_unused_fd(descriptor);
        if (put_user(-1, output)) status = -EFAULT;
    put_sync:
        fput(sync->file);
    put_frame:
        overlay_frame_put(frame);
        return status;
    }

native:
    spin_lock(&overlay_queue.lock);
    list_add(&context->link, &overlay_queue.contexts);
    spin_unlock(&overlay_queue.lock);
    status = overlay_drm_api.mode_atomic_ioctl(device, request, client);
    spin_lock(&overlay_queue.lock);
    list_del(&context->link);
    spin_unlock(&overlay_queue.lock);
    if (!status) overlay_set_owned(context->configuration, context->configuration ? context->configuration->layout : NULL);
    if (request->flags == 0) ls_log_always_tag("drm_overlay", "stage=detach_native status=%d config=%d\n", status, context->configuration != NULL);
    overlay_configuration_put(context->configuration);
    return status;
}

static int overlay_ioctl_hook(struct pt_regs *regs)
{
    int status = 0;
    int handled = 0;
    overlay_get_ref();
    if ((uint32_t)regs->regs[1] != DRM_IOCTL_MODE_ATOMIC) goto out;
    struct mm_struct *mm = __atomic_load_n(&overlay_current.mm, __ATOMIC_ACQUIRE);
    if (!mm || current->mm != mm) goto out;
    unsigned int flags;
    if (!overlay_drm_api.ioctl_flags(DRM_IOCTL_NR(DRM_IOCTL_MODE_ATOMIC), &flags)) goto out;

    struct overlay_request_context context = {.task = current, .file = (struct file *)regs->regs[0]};
    void __user *argument = (void __user *)regs->regs[2];
    if (copy_from_user(&context.atomic, argument, sizeof(context.atomic)))
    {
        status = -EFAULT;
        goto handled;
    }
    if (context.atomic.user_data == DRM_OVERLAY_COORDINATED && context.atomic.flags == DRM_MODE_ATOMIC_NONBLOCK && copy_to_user(argument, &context.atomic, sizeof(context.atomic)))
    {
        status = -EFAULT;
        goto handled;
    }
    status = overlay_drm_api.ioctl_kernel(context.file, overlay_handle_ioctl, &context, flags & ~DRM_MASTER);
    if (copy_to_user(argument, &context.atomic, sizeof(context.atomic))) status = -EFAULT;
handled:
    regs->regs[0] = (uint64_t)status;
    handled = 1;
out:
    overlay_put_ref();
    return handled;
}

static struct hook_entry overlay_hooks[] = {
    HOOK_ENTRY("drm_ioctl", overlay_ioctl_hook),
    HOOK_ENTRY("drm_atomic_nonblocking_commit", overlay_nonblocking_hook),
    HOOK_ENTRY("drm_atomic_commit", overlay_blocking_hook),
};

// 调用方持有 control_lock；停止转发不接管显示资源的释放。
static void overlay_stop_locked(void)
{
    spin_lock(&overlay_queue.lock);
    __atomic_store_n(&overlay_queue.stopping, true, __ATOMIC_RELEASE);
    spin_unlock(&overlay_queue.lock);
    inline_hook_remove(overlay_hooks);
    if (overlay_submit.timer.function) hrtimer_cancel(&overlay_submit.timer);
    if (overlay_submit.work.func) cancel_work_sync(&overlay_submit.work);
    for (;;)
    {
        spin_lock(&overlay_queue.lock);
        struct overlay_frame *frame = list_first_entry_or_null(&overlay_queue.frames, struct overlay_frame, link);
        if (frame)
        {
            list_del_init(&frame->link);
            --overlay_queue.count;
        }
        spin_unlock(&overlay_queue.lock);
        if (!frame) break;
        overlay_finish_frame(frame, -ECANCELED);
    }
    struct mm_struct *mm = __atomic_exchange_n(&overlay_current.mm, NULL, __ATOMIC_ACQ_REL);
    while (__atomic_load_n(&overlay_current.refs, __ATOMIC_SEQ_CST))
    {
        cpu_relax();
        cond_resched();
    }
    if (overlay_submit_wq)
    {
        destroy_workqueue(overlay_submit_wq);
        overlay_submit_wq = NULL;
    }
    overlay_set_owned(NULL, NULL);
    __builtin_memset(&overlay_clock_vote, 0, sizeof(overlay_clock_vote));
    if (mm) mmdrop(mm);
    if (overlay_current.pid) put_pid(overlay_current.pid);
    __builtin_memset(&overlay_current, 0, sizeof(overlay_current));
    __builtin_memset(&overlay_drm_api, 0, sizeof(overlay_drm_api));
}

static int start_drm_overlay(struct task_struct *task, struct mm_struct *mm)
{
    int status = 0;
    if (!task || !mm) return -EINVAL;
    mutex_lock(&overlay_control_lock);
    if (overlay_current.mm == mm && overlay_current.pid == task_tgid(task)) goto out;
    overlay_stop_locked();
    INIT_WORK(&overlay_submit.work, overlay_submit_pending);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 13, 0)
    hrtimer_setup(&overlay_submit.timer, overlay_submit_timeout, CLOCK_MONOTONIC, HRTIMER_MODE_ABS);
#else
    hrtimer_init(&overlay_submit.timer, CLOCK_MONOTONIC, HRTIMER_MODE_ABS);
    overlay_submit.timer.function = overlay_submit_timeout;
#endif
    __atomic_store_n(&overlay_submit.inflight, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&overlay_submit.completed_ns, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&overlay_queue.stopping, false, __ATOMIC_RELEASE);

    overlay_drm_api.ioctl_kernel = (typeof(overlay_drm_api.ioctl_kernel))generic_kallsyms_lookup_name("drm_ioctl_kernel");
    overlay_drm_api.ioctl_flags = (typeof(overlay_drm_api.ioctl_flags))generic_kallsyms_lookup_name("drm_ioctl_flags");
    overlay_drm_api.mode_atomic_ioctl = (typeof(overlay_drm_api.mode_atomic_ioctl))generic_kallsyms_lookup_name("drm_mode_atomic_ioctl");
    overlay_drm_api.atomic_get_property = (typeof(overlay_drm_api.atomic_get_property))generic_kallsyms_lookup_name("drm_atomic_get_property");
    overlay_drm_api.atomic_check_only = (typeof(overlay_drm_api.atomic_check_only))generic_kallsyms_lookup_name("drm_atomic_check_only");
    if (!overlay_drm_api.ioctl_kernel || !overlay_drm_api.ioctl_flags || !overlay_drm_api.mode_atomic_ioctl || !overlay_drm_api.atomic_get_property || !overlay_drm_api.atomic_check_only)
    {
        status = -ENOENT;
        goto rollback;
    }

    overlay_submit_wq = alloc_workqueue("ls_drm_submit", WQ_HIGHPRI | WQ_UNBOUND, 1);
    if (!overlay_submit_wq)
    {
        status = -ENOMEM;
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
    int status = 0;
    mutex_lock(&overlay_control_lock);
    if (!task || overlay_current.pid == task_tgid(task)) overlay_stop_locked();
    mutex_unlock(&overlay_control_lock);
    return status;
}

#endif
